#define _GNU_SOURCE
#include "sequence_store.h"
#include "atomic_file.h"
#include "net_device.h"
#include "remote_slots.h"

#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>

static pthread_mutex_t s_seq_lock = PTHREAD_MUTEX_INITIALIZER;
static cJSON *s_seq_cache = NULL;
static char s_seq_path_override[256] = {0};
static void (*s_change_listener)(void) = NULL;
static struct stat s_seq_stat;
static int s_seq_stat_valid = 0;

static const char *seq_file_path(void) {
    return s_seq_path_override[0] ? s_seq_path_override : HARMONY_SEQUENCES_FILE;
}

void sequence_store_set_path(const char *path) {
    pthread_mutex_lock(&s_seq_lock);
    if (path && path[0]) snprintf(s_seq_path_override, sizeof(s_seq_path_override), "%s", path);
    else s_seq_path_override[0] = '\0';
    if (s_seq_cache) {
        cJSON_Delete(s_seq_cache);
        s_seq_cache = NULL;
    }
    s_seq_stat_valid = 0;
    pthread_mutex_unlock(&s_seq_lock);
}

void sequence_store_set_change_listener(void (*fn)(void)) {
    pthread_mutex_lock(&s_seq_lock);
    s_change_listener = fn;
    pthread_mutex_unlock(&s_seq_lock);
}

void sequence_store_invalidate_cache(void) {
    pthread_mutex_lock(&s_seq_lock);
    if (s_seq_cache) {
        cJSON_Delete(s_seq_cache);
        s_seq_cache = NULL;
    }
    s_seq_stat_valid = 0;
    pthread_mutex_unlock(&s_seq_lock);
}

void sequence_store_file_replaced(void) {
    sequence_store_invalidate_cache();
    if (s_change_listener) s_change_listener();
}

static void set_err(char *buf, size_t sz, const char *msg) {
    if (buf && sz > 0) snprintf(buf, sz, "%s", msg ? msg : "error");
}

static int id_chars_ok(const char *id) {
    if (!id || !id[0]) return 0;
    size_t n = strlen(id);
    if (n >= SEQUENCE_ID_MAX) return 0;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)id[i];
        if (!isalnum(c) && c != '_' && c != '-') return 0;
    }
    return 1;
}

static int json_id_text(const cJSON *j, char *out, size_t out_sz) {
    if (!out || !out_sz) return 0;
    out[0] = '\0';
    if (cJSON_IsString(j) && j->valuestring && j->valuestring[0]) {
        snprintf(out, out_sz, "%s", j->valuestring);
        return 1;
    }
    if (cJSON_IsNumber(j) && isfinite(j->valuedouble)) {
        snprintf(out, out_sz, "%ld", (long)j->valuedouble);
        return 1;
    }
    return 0;
}

static cJSON *empty_doc(void) {
    cJSON *root = cJSON_CreateObject();
    if (!root) return NULL;
    cJSON_AddNumberToObject(root, "version", 1);
    cJSON_AddItemToObject(root, "sequences", cJSON_CreateArray());
    return root;
}

/* A file that is there but holds no sequence list (cut by a full flash, too large) is moved aside, so
 * that the next save does not replace it and a person can still repair it. -1: it is still there. */
static int keep_damaged(const char *path, long size) {
    char aside[320];
    snprintf(aside, sizeof(aside), "%s.corrupt-%ld", path, (long)time(NULL));
    if (rename(path, aside) != 0) {
        fprintf(stderr, "[!] %s could not be read (%ld bytes) and not be moved aside\n", path, size);
        return -1;
    }
    fprintf(stderr, "[!] %s could not be read (%ld bytes): kept as %s, starting with an empty list\n",
            path, size, aside);
    return 0;
}

/* Caller holds s_seq_lock. NULL when the file cannot be read now: nothing may be saved over it. */
static cJSON *load_unlocked(void) {
    const char *path = seq_file_path();
    struct stat st;
    int exists = (stat(path, &st) == 0);
    if (!exists && errno != ENOENT) return NULL;
    if (s_seq_cache) {
        if (!exists && !s_seq_stat_valid) return s_seq_cache;
        if (exists && s_seq_stat_valid &&
            st.st_ino == s_seq_stat.st_ino &&
            st.st_mtime == s_seq_stat.st_mtime &&
            st.st_size == s_seq_stat.st_size) {
            return s_seq_cache;
        }
        cJSON_Delete(s_seq_cache);
        s_seq_cache = NULL;
        s_seq_stat_valid = 0;
    }

    if (!exists) {
        s_seq_cache = empty_doc();
        return s_seq_cache;
    }

    if (st.st_size <= 0 || st.st_size > SEQUENCE_FILE_MAX_BYTES) {
        if (keep_damaged(path, (long)st.st_size) != 0) return NULL;
        s_seq_cache = empty_doc();
        return s_seq_cache;
    }

    FILE *f = fopen(path, "r");
    if (!f) return NULL;
    char *buf = (char *)malloc((size_t)st.st_size + 1);
    if (!buf) {
        fclose(f);
        return NULL;
    }
    size_t n = fread(buf, 1, (size_t)st.st_size, f);
    int failed = ferror(f);
    buf[n] = '\0';
    fclose(f);
    if (failed) {
        free(buf);
        return NULL;
    }

    cJSON *parsed = cJSON_Parse(buf);
    free(buf);
    if (!parsed || !cJSON_IsObject(parsed) ||
        !cJSON_IsArray(cJSON_GetObjectItemCaseSensitive(parsed, "sequences"))) {
        cJSON_Delete(parsed);
        if (keep_damaged(path, (long)st.st_size) != 0) return NULL;
        s_seq_cache = empty_doc();
        return s_seq_cache;
    }
    if (!cJSON_IsNumber(cJSON_GetObjectItemCaseSensitive(parsed, "version"))) {
        cJSON_AddNumberToObject(parsed, "version", 1);
    }
    s_seq_cache = parsed;
    s_seq_stat = st;
    s_seq_stat_valid = 1;
    return s_seq_cache;
}

/* Caller holds s_seq_lock. Writes doc to disk and replaces cache on success.
 * -2: larger than the file may be. */
static int persist_unlocked(cJSON *doc) {
    char *txt = cJSON_PrintUnformatted(doc);
    if (!txt) return -1;
    size_t len = strlen(txt);
    if (len >= SEQUENCE_FILE_MAX_BYTES) {
        free(txt);
        return -2;
    }
    const char *path = seq_file_path();
    int rc = atomic_file_write_str(path, txt);
    free(txt);
    if (rc != 0) return -1;

    if (s_seq_cache) cJSON_Delete(s_seq_cache);
    s_seq_cache = doc;
    if (stat(path, &s_seq_stat) == 0) s_seq_stat_valid = 1;
    else s_seq_stat_valid = 0;
    return 0;
}

int sequence_store_init(void) {
    pthread_mutex_lock(&s_seq_lock);
    cJSON *doc = load_unlocked();
    pthread_mutex_unlock(&s_seq_lock);
    return doc ? 0 : -1;
}

cJSON *sequence_store_list_copy(void) {
    pthread_mutex_lock(&s_seq_lock);
    cJSON *doc = load_unlocked();
    cJSON *copy = doc ? cJSON_Duplicate(doc, 1) : NULL;
    pthread_mutex_unlock(&s_seq_lock);
    return copy;
}

cJSON *sequence_store_get_copy(const char *id) {
    if (!id || !id[0]) return NULL;
    pthread_mutex_lock(&s_seq_lock);
    cJSON *doc = load_unlocked();
    cJSON *copy = NULL;
    const cJSON *arr = doc ? cJSON_GetObjectItemCaseSensitive(doc, "sequences") : NULL;
    const cJSON *item;
    cJSON_ArrayForEach(item, arr) {
        const cJSON *jid = cJSON_GetObjectItemCaseSensitive(item, "id");
        if (cJSON_IsString(jid) && jid->valuestring && strcmp(jid->valuestring, id) == 0) {
            copy = cJSON_Duplicate(item, 1);
            break;
        }
    }
    pthread_mutex_unlock(&s_seq_lock);
    return copy;
}

static const cJSON *find_device_by_id(const cJSON *devices_root, const char *dev_id) {
    if (!devices_root || !dev_id || !dev_id[0]) return NULL;
    const cJSON *devs = cJSON_IsArray(devices_root)
                        ? devices_root
                        : cJSON_GetObjectItemCaseSensitive(devices_root, "devices");
    if (!cJSON_IsArray(devs)) return NULL;
    const cJSON *d;
    cJSON_ArrayForEach(d, devs) {
        char id[64];
        if (json_id_text(cJSON_GetObjectItemCaseSensitive(d, "id"), id, sizeof(id)) &&
            strcmp(id, dev_id) == 0) {
            return d;
        }
    }
    return NULL;
}

static const cJSON *find_device_command(const cJSON *dev, const char *cmd_id, const char *cmd_name,
                                        const char *transport, const char *plugin) {
    const cJSON *cmds = cJSON_GetObjectItemCaseSensitive(dev, "commands");
    if (!cJSON_IsArray(cmds)) return NULL;

    /* Match by commandId first if given */
    if (cmd_id && cmd_id[0]) {
        const cJSON *c;
        cJSON_ArrayForEach(c, cmds) {
            if (!cJSON_IsObject(c)) continue;
            char cid[64];
            if (json_id_text(cJSON_GetObjectItemCaseSensitive(c, "id"), cid, sizeof(cid)) &&
                strcmp(cid, cmd_id) == 0) {
                return c;
            }
        }
    }

    if (!cmd_name || !cmd_name[0]) return NULL;

    /* Match by name (and optional transport/plugin) */
    const cJSON *fallback = NULL;
    const cJSON *c;
    cJSON_ArrayForEach(c, cmds) {
        if (cJSON_IsString(c) && c->valuestring) {
            if ((!transport || !transport[0]) && (!plugin || !plugin[0]) &&
                strcmp(c->valuestring, cmd_name) == 0) {
                return c;
            }
            continue;
        }
        if (!cJSON_IsObject(c)) continue;
        const char *nm = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(c, "name"));
        if (!nm || strcmp(nm, cmd_name) != 0) continue;
        const char *ctr = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(c, "transport"));
        const char *cplug = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(c, "plugin"));
        if (transport && transport[0]) {
            if (!ctr || strcasecmp(ctr, transport) != 0) continue;
        }
        if (plugin && plugin[0]) {
            if (!cplug || strcmp(cplug, plugin) != 0) continue;
        }
        if (!fallback) fallback = c;
        return c;
    }
    return fallback;
}

static int step_is_macro_cmd(const cJSON *cmd_obj) {
    if (!cJSON_IsObject(cmd_obj)) return 0;
    return device_command_is_macro(cmd_obj) ? 1 : 0;
}

int sequence_store_validate(const cJSON *seq_in, const cJSON *devices_root,
                            cJSON **out_normalized, char *err_buf, size_t err_sz) {
    if (out_normalized) *out_normalized = NULL;
    if (!seq_in || !cJSON_IsObject(seq_in)) {
        set_err(err_buf, err_sz, "sequence must be a JSON object");
        return -1;
    }

    const cJSON *jid = cJSON_GetObjectItemCaseSensitive(seq_in, "id");
    char id[SEQUENCE_ID_MAX] = {0};
    if (jid && !cJSON_IsNull(jid)) {
        if (!cJSON_IsString(jid) || !jid->valuestring) {
            set_err(err_buf, err_sz, "id must be a string");
            return -1;
        }
        if (jid->valuestring[0]) {
            if (!id_chars_ok(jid->valuestring)) {
                set_err(err_buf, err_sz, "id must match [a-zA-Z0-9_-]{1,63}");
                return -1;
            }
            snprintf(id, sizeof(id), "%s", jid->valuestring);
        }
    }

    const char *name = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(seq_in, "name"));
    if (!name) {
        set_err(err_buf, err_sz, "name is required");
        return -1;
    }
    while (*name == ' ' || *name == '\t' || *name == '\r' || *name == '\n') name++;
    size_t nlen = strlen(name);
    while (nlen > 0 && (name[nlen - 1] == ' ' || name[nlen - 1] == '\t' ||
                        name[nlen - 1] == '\r' || name[nlen - 1] == '\n')) {
        nlen--;
    }
    if (nlen == 0 || nlen >= SEQUENCE_NAME_MAX) {
        set_err(err_buf, err_sz, "name must be 1..127 characters");
        return -1;
    }
    char name_clean[SEQUENCE_NAME_MAX];
    memcpy(name_clean, name, nlen);
    name_clean[nlen] = '\0';

    const cJSON *steps = cJSON_GetObjectItemCaseSensitive(seq_in, "steps");
    if (!cJSON_IsArray(steps)) {
        set_err(err_buf, err_sz, "steps must be an array");
        return -1;
    }
    int step_count = cJSON_GetArraySize(steps);
    if (step_count <= 0) {
        set_err(err_buf, err_sz, "sequence must have at least 1 step");
        return -1;
    }
    if (step_count > SEQUENCE_MAX_STEPS) {
        set_err(err_buf, err_sz, "sequence exceeds maximum of 32 steps");
        return -1;
    }

    cJSON *norm = NULL;
    cJSON *norm_steps = NULL;
    if (out_normalized) {
        norm = cJSON_CreateObject();
        norm_steps = cJSON_CreateArray();
        if (!norm || !norm_steps) {
            cJSON_Delete(norm);
            cJSON_Delete(norm_steps);
            set_err(err_buf, err_sz, "out of memory");
            return -1;
        }
        if (id[0]) cJSON_AddStringToObject(norm, "id", id);
        cJSON_AddStringToObject(norm, "name", name_clean);
        cJSON_AddItemToObject(norm, "steps", norm_steps);
    }

    int idx = 0;
    const cJSON *s;
    cJSON_ArrayForEach(s, steps) {
        idx++;
        char msg[160];
        if (!cJSON_IsObject(s)) {
            snprintf(msg, sizeof(msg), "step %d must be an object", idx);
            goto fail;
        }
        const char *type = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(s, "type"));
        int is_delay = (type && strcasecmp(type, "delay") == 0);
        if (is_delay) {
            const cJSON *jd = cJSON_GetObjectItemCaseSensitive(s, "delay");
            if (!cJSON_IsNumber(jd) || !isfinite(jd->valuedouble) ||
                jd->valuedouble < 0.0 || jd->valuedouble > (double)SEQUENCE_DELAY_MAX_MS) {
                snprintf(msg, sizeof(msg), "step %d: delay must be 0..%d ms", idx, SEQUENCE_DELAY_MAX_MS);
                goto fail;
            }
            int dms = (int)llround(jd->valuedouble);
            if (norm_steps) {
                cJSON *ns = cJSON_CreateObject();
                cJSON_AddStringToObject(ns, "type", "delay");
                cJSON_AddNumberToObject(ns, "delay", dms);
                cJSON_AddItemToArray(norm_steps, ns);
            }
            continue;
        }

        if (type && strcasecmp(type, "command") != 0) {
            snprintf(msg, sizeof(msg), "step %d: type must be 'command' or 'delay'", idx);
            goto fail;
        }

        char dev_id[64] = {0};
        if (!json_id_text(cJSON_GetObjectItemCaseSensitive(s, "deviceId"), dev_id, sizeof(dev_id))) {
            snprintf(msg, sizeof(msg), "step %d: deviceId is required", idx);
            goto fail;
        }

        const char *tr = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(s, "transport"));
        if (tr && strcasecmp(tr, "macro") == 0) {
            snprintf(msg, sizeof(msg), "step %d: nested macros are not allowed", idx);
            goto fail;
        }
        const char *plug = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(s, "plugin"));
        const char *cid = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(s, "commandId"));
        const char *cmd = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(s, "command"));
        if ((!cid || !cid[0]) && (!cmd || !cmd[0])) {
            snprintf(msg, sizeof(msg), "step %d: command is required", idx);
            goto fail;
        }

        const cJSON *dev = find_device_by_id(devices_root, dev_id);
        if (!dev) {
            snprintf(msg, sizeof(msg), "step %d: device '%s' not found", idx, dev_id);
            goto fail;
        }
        const cJSON *matched = find_device_command(dev, cid, cmd, tr, plug);
        if (!matched) {
            snprintf(msg, sizeof(msg), "step %d: command '%s' not found on device '%s'",
                     idx, (cmd && cmd[0]) ? cmd : cid, dev_id);
            goto fail;
        }
        if (step_is_macro_cmd(matched)) {
            snprintf(msg, sizeof(msg), "step %d: command '%s' is a macro (nesting not allowed)",
                     idx, (cmd && cmd[0]) ? cmd : cid);
            goto fail;
        }

        const cJSON *jh = cJSON_GetObjectItemCaseSensitive(s, "holdMs");
        if (!jh) jh = cJSON_GetObjectItemCaseSensitive(s, "hold");
        int hold_ms = 0;
        if (jh && !cJSON_IsNull(jh)) {
            if (!cJSON_IsNumber(jh) || !isfinite(jh->valuedouble) ||
                jh->valuedouble < 0.0 || jh->valuedouble > (double)SEQUENCE_HOLD_MAX_MS) {
                snprintf(msg, sizeof(msg), "step %d: holdMs must be 0..%d ms", idx, SEQUENCE_HOLD_MAX_MS);
                goto fail;
            }
            hold_ms = (int)llround(jh->valuedouble);
        }

        const cJSON *jstop = cJSON_GetObjectItemCaseSensitive(s, "stopOnError");
        int stop_on_error = 0;
        if (jstop && !cJSON_IsNull(jstop)) {
            if (!cJSON_IsBool(jstop)) {
                snprintf(msg, sizeof(msg), "step %d: stopOnError must be boolean", idx);
                goto fail;
            }
            stop_on_error = cJSON_IsTrue(jstop) ? 1 : 0;
        }

        if (norm_steps) {
            cJSON *ns = cJSON_CreateObject();
            cJSON_AddStringToObject(ns, "type", "command");
            cJSON_AddStringToObject(ns, "deviceId", dev_id);
            const char *m_name = cJSON_IsString(matched)
                                 ? matched->valuestring
                                 : cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(matched, "name"));
            cJSON_AddStringToObject(ns, "command", (m_name && m_name[0]) ? m_name : cmd);
            char m_cid[64];
            if (cid && cid[0]) {
                cJSON_AddStringToObject(ns, "commandId", cid);
            } else if (cJSON_IsObject(matched) &&
                       json_id_text(cJSON_GetObjectItemCaseSensitive(matched, "id"), m_cid, sizeof(m_cid))) {
                cJSON_AddStringToObject(ns, "commandId", m_cid);
            }
            if (tr && tr[0]) cJSON_AddStringToObject(ns, "transport", tr);
            if (plug && plug[0]) cJSON_AddStringToObject(ns, "plugin", plug);
            cJSON_AddNumberToObject(ns, "holdMs", hold_ms);
            cJSON_AddBoolToObject(ns, "stopOnError", stop_on_error);
            cJSON_AddItemToArray(norm_steps, ns);
        }
        continue;

    fail:
        cJSON_Delete(norm);
        set_err(err_buf, err_sz, msg);
        return -1;
    }

    if (out_normalized) *out_normalized = norm;
    return 0;
}

static void generate_next_id(const cJSON *arr, char *out, size_t out_sz) {
    for (int n = 1; n <= 100000; n++) {
        char cand[32];
        snprintf(cand, sizeof(cand), "seq_%d", n);
        int taken = 0;
        const cJSON *item;
        cJSON_ArrayForEach(item, arr) {
            const char *iid = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(item, "id"));
            if (iid && strcmp(iid, cand) == 0) {
                taken = 1;
                break;
            }
        }
        if (!taken) {
            snprintf(out, out_sz, "%s", cand);
            return;
        }
    }
    snprintf(out, out_sz, "seq_1");
}

int sequence_store_save(const cJSON *seq_in, const cJSON *devices_root,
                        char *out_id, size_t out_id_sz,
                        cJSON **out_saved, char *err_buf, size_t err_sz) {
    if (out_saved) *out_saved = NULL;
    if (out_id && out_id_sz) out_id[0] = '\0';

    cJSON *norm = NULL;
    if (sequence_store_validate(seq_in, devices_root, &norm, err_buf, err_sz) != 0) {
        return -1;
    }

    void (*listener)(void) = NULL;
    int rc = 0;

    pthread_mutex_lock(&s_seq_lock);
    cJSON *cur = load_unlocked();
    cJSON *doc = cur ? cJSON_Duplicate(cur, 1) : NULL;
    cJSON *arr = doc ? cJSON_GetObjectItemCaseSensitive(doc, "sequences") : NULL;
    if (!doc || !arr) {
        cJSON_Delete(doc);
        cJSON_Delete(norm);
        pthread_mutex_unlock(&s_seq_lock);
        set_err(err_buf, err_sz, cur ? "out of memory" : "sequences.json could not be read: nothing was saved");
        return -3;
    }

    char seq_id[SEQUENCE_ID_MAX] = {0};
    const char *given = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(norm, "id"));
    if (given && given[0]) {
        snprintf(seq_id, sizeof(seq_id), "%s", given);
    } else {
        generate_next_id(arr, seq_id, sizeof(seq_id));
        cJSON_AddStringToObject(norm, "id", seq_id);
    }

    int existing_idx = -1;
    int count = cJSON_GetArraySize(arr);
    for (int i = 0; i < count; i++) {
        cJSON *item = cJSON_GetArrayItem(arr, i);
        const char *iid = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(item, "id"));
        if (iid && strcmp(iid, seq_id) == 0) {
            existing_idx = i;
            break;
        }
    }

    if (existing_idx < 0 && count >= SEQUENCE_MAX_COUNT) {
        cJSON_Delete(doc);
        cJSON_Delete(norm);
        pthread_mutex_unlock(&s_seq_lock);
        set_err(err_buf, err_sz, "maximum of 64 global sequences reached");
        return -2;
    }

    cJSON *saved_copy = out_saved ? cJSON_Duplicate(norm, 1) : NULL;
    if (existing_idx >= 0) {
        cJSON_ReplaceItemInArray(arr, existing_idx, norm);
    } else {
        cJSON_AddItemToArray(arr, norm);
    }
    norm = NULL;

    int prc = persist_unlocked(doc);
    if (prc != 0) {
        cJSON_Delete(doc);
        cJSON_Delete(saved_copy);
        pthread_mutex_unlock(&s_seq_lock);
        set_err(err_buf, err_sz, prc == -2 ? "the sequences take more than 256 KB together: shorten or delete one"
                                           : "failed to write sequences.json");
        return prc == -2 ? -2 : -3;
    }

    if (out_id && out_id_sz) snprintf(out_id, out_id_sz, "%s", seq_id);
    if (out_saved) *out_saved = saved_copy;
    listener = s_change_listener;
    pthread_mutex_unlock(&s_seq_lock);

    if (listener) listener();
    return rc;
}

int sequence_store_delete(const char *id, int *found) {
    if (found) *found = 0;
    if (!id || !id[0]) return 0;

    void (*listener)(void) = NULL;
    pthread_mutex_lock(&s_seq_lock);
    cJSON *cur = load_unlocked();
    cJSON *doc = cur ? cJSON_Duplicate(cur, 1) : NULL;
    cJSON *arr = doc ? cJSON_GetObjectItemCaseSensitive(doc, "sequences") : NULL;
    if (!doc || !arr) {
        cJSON_Delete(doc);
        pthread_mutex_unlock(&s_seq_lock);
        return -1;
    }

    int idx = -1;
    int count = cJSON_GetArraySize(arr);
    for (int i = 0; i < count; i++) {
        cJSON *item = cJSON_GetArrayItem(arr, i);
        const char *iid = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(item, "id"));
        if (iid && strcmp(iid, id) == 0) {
            idx = i;
            break;
        }
    }

    if (idx < 0) {
        cJSON_Delete(doc);
        pthread_mutex_unlock(&s_seq_lock);
        return 0;
    }

    cJSON_DeleteItemFromArray(arr, idx);
    if (persist_unlocked(doc) != 0) {
        cJSON_Delete(doc);
        pthread_mutex_unlock(&s_seq_lock);
        return -1;
    }
    if (found) *found = 1;
    listener = s_change_listener;
    pthread_mutex_unlock(&s_seq_lock);

    if (listener) listener();
    return 0;
}

int sequence_store_parse_steps(const cJSON *seq_obj, hw_macro_step_t *out, int max) {
    if (!seq_obj || !out || max <= 0) return 0;
    const cJSON *steps = cJSON_GetObjectItemCaseSensitive(seq_obj, "steps");
    if (!cJSON_IsArray(steps)) return 0;

    int count = 0;
    const cJSON *s;
    cJSON_ArrayForEach(s, steps) {
        if (!cJSON_IsObject(s)) continue;
        if (count >= max) break;
        hw_macro_step_t *st = &out[count];
        memset(st, 0, sizeof(*st));

        const char *tstr = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(s, "type"));
        if (tstr && strcasecmp(tstr, "delay") == 0) {
            const cJSON *jd = cJSON_GetObjectItemCaseSensitive(s, "delay");
            int dms = 0;
            if (cJSON_IsNumber(jd) && isfinite(jd->valuedouble)) {
                if (jd->valuedouble >= (double)SEQUENCE_DELAY_MAX_MS) dms = SEQUENCE_DELAY_MAX_MS;
                else if (jd->valuedouble > 0.0) dms = (int)llround(jd->valuedouble);
            }
            st->is_delay = 1;
            st->delay_ms = (uint32_t)dms;
            count++;
            continue;
        }

        if (!json_id_text(cJSON_GetObjectItemCaseSensitive(s, "deviceId"),
                          st->device_id, sizeof(st->device_id))) {
            return 0;
        }
        const char *tr = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(s, "transport"));
        if (tr && strcasecmp(tr, "macro") == 0) return 0; /* never nest */
        if (tr && tr[0]) snprintf(st->transport, sizeof(st->transport), "%s", tr);
        const char *plug = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(s, "plugin"));
        if (plug && plug[0]) snprintf(st->plugin, sizeof(st->plugin), "%s", plug);
        const char *cid = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(s, "commandId"));
        if (cid && cid[0]) snprintf(st->command_id, sizeof(st->command_id), "%s", cid);
        const char *cmd = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(s, "command"));
        if (cmd && cmd[0]) snprintf(st->command, sizeof(st->command), "%s", cmd);
        if (!st->command_id[0] && !st->command[0]) return 0;

        const cJSON *jh = cJSON_GetObjectItemCaseSensitive(s, "holdMs");
        if (!jh) jh = cJSON_GetObjectItemCaseSensitive(s, "hold");
        int hms = 0;
        if (cJSON_IsNumber(jh) && isfinite(jh->valuedouble)) {
            if (jh->valuedouble >= (double)SEQUENCE_HOLD_MAX_MS) hms = SEQUENCE_HOLD_MAX_MS;
            else if (jh->valuedouble > 0.0) hms = (int)llround(jh->valuedouble);
        }
        st->hold_ms = (uint32_t)hms;
        st->stop_on_error = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(s, "stopOnError")) ? 1 : 0;
        count++;
    }
    return count;
}

int sequence_store_run(const char *id, char *err_buf, size_t err_sz) {
    cJSON *seq = sequence_store_get_copy(id);
    if (!seq) {
        if (sequence_store_init() != 0) {
            set_err(err_buf, err_sz, "sequences.json could not be read");
            return -4;
        }
        set_err(err_buf, err_sz, "sequence not found");
        return -1;
    }
    hw_macro_step_t steps[SEQUENCE_MAX_STEPS];
    int n = sequence_store_parse_steps(seq, steps, SEQUENCE_MAX_STEPS);
    cJSON_Delete(seq);
    if (n <= 0) {
        set_err(err_buf, err_sz, "sequence has no runnable steps");
        return -2;
    }
    if (hw_macro_start_global(id, steps, n) != 0) {
        set_err(err_buf, err_sz, "sequence runner queue is full");
        return -3;
    }
    return 0;
}

int sequence_store_run_status(int rc) {
    return rc == 0 ? 200 : rc == -1 ? 404 : rc == -2 ? 400 : rc == -3 ? 409 : 500;
}

int sequence_store_device_users(const char *dev_id, cJSON *users) {
    if (!dev_id || !dev_id[0] || !users) return 0;
    int added = 0;
    pthread_mutex_lock(&s_seq_lock);
    cJSON *doc = load_unlocked();
    const cJSON *arr = doc ? cJSON_GetObjectItemCaseSensitive(doc, "sequences") : NULL;
    const cJSON *seq;
    cJSON_ArrayForEach(seq, arr) {
        const cJSON *steps = cJSON_GetObjectItemCaseSensitive(seq, "steps");
        int used = 0;
        const cJSON *s;
        cJSON_ArrayForEach(s, steps) {
            char sdev[64];
            if (json_id_text(cJSON_GetObjectItemCaseSensitive(s, "deviceId"), sdev, sizeof(sdev)) &&
                strcmp(sdev, dev_id) == 0) {
                used = 1;
                break;
            }
        }
        if (used) {
            cJSON *u = cJSON_CreateObject();
            cJSON_AddStringToObject(u, "type", "sequence");
            const char *sid = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(seq, "id"));
            const char *sname = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(seq, "name"));
            cJSON_AddStringToObject(u, "id", sid ? sid : "");
            cJSON_AddStringToObject(u, "name", sname ? sname : "");
            cJSON_AddItemToArray(users, u);
            added++;
        }
    }
    pthread_mutex_unlock(&s_seq_lock);
    return added;
}

int sequence_store_backup_shape_ok(const cJSON *root, char *err_buf, size_t err_sz) {
    if (!root || !cJSON_IsObject(root)) {
        set_err(err_buf, err_sz, "sequences must be a JSON object");
        return 0;
    }
    const cJSON *arr = cJSON_GetObjectItemCaseSensitive(root, "sequences");
    if (!cJSON_IsArray(arr)) {
        set_err(err_buf, err_sz, "sequences.sequences must be an array");
        return 0;
    }
    if (cJSON_GetArraySize(arr) > SEQUENCE_MAX_COUNT) {
        set_err(err_buf, err_sz, "too many sequences (max 64)");
        return 0;
    }
    const cJSON *seq;
    cJSON_ArrayForEach(seq, arr) {
        if (!cJSON_IsObject(seq)) {
            set_err(err_buf, err_sz, "each sequence must be an object");
            return 0;
        }
        const char *id = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(seq, "id"));
        const char *name = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(seq, "name"));
        if (!id_chars_ok(id) || !name || !name[0]) {
            set_err(err_buf, err_sz, "each sequence needs an id ([a-zA-Z0-9_-]{1,63}) and a name");
            return 0;
        }
        for (const cJSON *other = arr->child; other != seq; other = other->next) {
            const char *oid = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(other, "id"));
            if (oid && strcmp(oid, id) == 0) {
                set_err(err_buf, err_sz, "two sequences have the same id");
                return 0;
            }
        }
        const cJSON *steps = cJSON_GetObjectItemCaseSensitive(seq, "steps");
        int n = cJSON_IsArray(steps) ? cJSON_GetArraySize(steps) : 0;
        if (n < 1 || n > SEQUENCE_MAX_STEPS) {
            set_err(err_buf, err_sz, "sequence steps must be an array of 1 to 32 items");
            return 0;
        }
        hw_macro_step_t parsed[SEQUENCE_MAX_STEPS];
        if (sequence_store_parse_steps(seq, parsed, SEQUENCE_MAX_STEPS) != n) {
            set_err(err_buf, err_sz, "a sequence step is neither a wait nor a device command");
            return 0;
        }
    }
    return 1;
}

/* A key, screen button or favorite that does nothing any more: only its label and icon are left */
static int button_is_dead(const cJSON *btn) {
    static const char *const does[] = { "action", "type", "command", "commandId", "sequenceId", "longPress", "doublePress" };
    for (size_t i = 0; i < sizeof(does) / sizeof(does[0]); i++) {
        if (cJSON_GetObjectItemCaseSensitive(btn, does[i])) return 0;
    }
    return 1;
}

static int runs_sequence(const cJSON *binding, const char *seq_id) {
    const char *ref = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(binding, "sequenceId"));
    return ref && strcmp(ref, seq_id) == 0;
}

/* Every binding of the sequence under node, wherever the map keeps it (older maps have no
 * "activities" object): unbound, and gone altogether when it did nothing else. A key left as {}
 * would no longer fall through to the Off and idle bindings. */
static int clean_node(cJSON *node, const char *seq_id) {
    int removed = 0;
    if (runs_sequence(node, seq_id)) {
        cJSON_DeleteItemFromObjectCaseSensitive(node, "sequenceId");
        cJSON_DeleteItemFromObjectCaseSensitive(node, "action");
        cJSON_DeleteItemFromObjectCaseSensitive(node, "type");
        removed++;
    }
    for (cJSON *c = node->child, *next; c; c = next) {
        next = c->next;
        if (!cJSON_IsObject(c) && !cJSON_IsArray(c)) continue;
        /* not an activity or a layer that is empty now: that one stays */
        int binding = runs_sequence(c, seq_id) ||
                      runs_sequence(cJSON_GetObjectItemCaseSensitive(c, "longPress"), seq_id) ||
                      runs_sequence(cJSON_GetObjectItemCaseSensitive(c, "doublePress"), seq_id);
        removed += clean_node(c, seq_id);
        if (binding && button_is_dead(c))
            cJSON_Delete(cJSON_DetachItemViaPointer(node, c));
    }
    return removed;
}

static int clean_map_file(const char *path, const char *seq_id) {
    /* The map saves hold the configuration lock, as the caller does; a file replaced by anything
     * else meanwhile is read again */
    for (int attempt = 0; attempt < 3; attempt++) {
        struct stat st, now;
        if (stat(path, &st) != 0 || st.st_size <= 0 || st.st_size > 512 * 1024) return 0;
        FILE *f = fopen(path, "r");
        if (!f) return 0;
        char *buf = (char *)malloc((size_t)st.st_size + 1);
        if (!buf) {
            fclose(f);
            return 0;
        }
        size_t n = fread(buf, 1, (size_t)st.st_size, f);
        buf[n] = '\0';
        fclose(f);

        cJSON *map = cJSON_Parse(buf);
        free(buf);
        int removed = cJSON_IsObject(map) ? clean_node(map, seq_id) : 0;
        char *out = removed > 0 ? cJSON_PrintUnformatted(map) : NULL;
        cJSON_Delete(map);
        if (!out) return 0;
        if (stat(path, &now) != 0 || now.st_mtime != st.st_mtime || now.st_size != st.st_size ||
            now.st_ino != st.st_ino) {
            free(out);
            continue;
        }
        int rc = atomic_file_write_str(path, out);
        free(out);
        if (rc != 0) {
            printf("[-] Could not remove sequence %s from %s\n", seq_id, path);
            return 0;
        }
        return removed;
    }
    return 0;
}

int sequence_store_clean_map_refs(const char *seq_id, const char *harmony_dir) {
    if (!seq_id || !seq_id[0]) return 0;
    const char *dir = (harmony_dir && harmony_dir[0]) ? harmony_dir : "/data/harmony";
    int total = 0;
    char path[320];
    for (int slot = 1; slot <= REMOTE_SLOT_MAX; slot++) {
        snprintf(path, sizeof(path), "%s/remote_slot%d_map.json", dir, slot);
        total += clean_map_file(path, seq_id);
    }
    snprintf(path, sizeof(path), "%s/bt_remote_map.json", dir);
    total += clean_map_file(path, seq_id);
    return total;
}
