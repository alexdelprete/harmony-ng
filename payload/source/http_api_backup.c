#include "http_api_backup.h"
#include "harmony_limits.h"
#include "hub_info.h"
#include "media_control.h"
#include "backup_secrets.h"
#include "stock_migrate.h"
#include "http_util.h"
#include "http_auth.h"
#include "wifi_config.h"
#include "ha_bridge.h"
#include "ha_catalog.h"
#include "config_store.h"
#include "config_sanitize.h"
#include "resource_cache.h"
#include "bt_common.h"
#include "bt_route.h"
#include "bt_settings.h"
#include "hub_cmd.h"
#include "cJSON.h"
#include "rf_slot_table.h"
#include "http_api_ota.h"
#include "http_api_system.h"
#include "hub_mqtt.h"
#include "remote_slots.h"
#include "sequence_store.h"
#include "state_watch.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>
#include <pthread.h>
#include <sys/socket.h>

#define BT_KEYS_TLV "/data/harmony/btstack_keys.tlv"
#define BT_KEYS_BIN "/data/harmony/btstack_keys.bin"
/* BT_KEYS_MAX baseline lives in harmony_limits.h; large-storage uses harmony_limits_compute(). */

static void backup_get_limits(struct harmony_effective_limits *lim) {
    harmony_limits_compute(lim, 0, 0, 0, hub_info_ram_mb());
}

static void warn(cJSON *warnings, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void warn(cJSON *warnings, const char *fmt, ...) {
    char text[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(text, sizeof(text), fmt, ap);
    va_end(ap);
    cJSON_AddItemToArray(warnings, cJSON_CreateString(text));
}

/* What this Hub does not use of a section, for the answer. Nothing is left out of the restore: a
 * Hub that is over a limit has to be able to restore its own backup, and the entries past it stay
 * in the files for the user to sort out. */
static void import_limit_warnings(const char *key, const cJSON *tree, cJSON *warnings) {
    if (strcmp(key, "activities") == 0) {
        const cJSON *a, *acts = cJSON_GetObjectItemCaseSensitive(tree, "activities");
        int n = cJSON_GetArraySize(acts);
        if (n > MAX_ACTIVITIES)
            warn(warnings, "%d activities: the Hub runs the steps of the first %d", n, MAX_ACTIVITIES);
        if (n > RF_MAX_ACTIVITIES)
            warn(warnings, "%d activities: a remote lists at most %d", n, RF_MAX_ACTIVITIES);
        cJSON_ArrayForEach(a, acts) {
            static const char *const seqs[] = { "startSequence", "stopSequence" };
            const char *name = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(a, "name"));
            for (int i = 0; i < 2; i++) {
                int steps = cJSON_GetArraySize(cJSON_GetObjectItemCaseSensitive(a, seqs[i]));
                if (steps > MAX_ACTIVITY_STEPS)
                    warn(warnings, "%.60s: %s has %d steps, the first %d are sent", name ? name : "", seqs[i],
                         steps, MAX_ACTIVITY_STEPS);
            }
        }
    } else if (strcmp(key, "devices") == 0) {
        const cJSON *d, *devs = cJSON_GetObjectItemCaseSensitive(tree, "devices");
        int n = cJSON_GetArraySize(devs);
        if (n > MAX_IR_DEVICES)
            warn(warnings, "%d devices: the ones after the first %d are not switched on or off by an activity", n,
                 MAX_IR_DEVICES);
        cJSON_ArrayForEach(d, devs) {
            if (cJSON_GetArraySize(cJSON_GetObjectItemCaseSensitive(d, "commands")) <= HARMONY_HARD_RF_CMD_MAX) continue;
            const char *name = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(d, "name"));
            warn(warnings, "%.60s: a remote lists the first %d commands", name ? name : "", HARMONY_HARD_RF_CMD_MAX);
        }
    } else if (strcmp(key, "users") == 0) {
        int n = cJSON_GetArraySize(cJSON_GetObjectItemCaseSensitive(tree, "users"));
        if (n > MAX_HTTP_USERS) warn(warnings, "%d accounts: the Hub keeps the first %d", n, MAX_HTTP_USERS);
    } else if (strcmp(key, "settings") == 0) {
        static const char *const keys[] = { "custom_icon_max_bytes", "custom_icon_max_count",
                                            "custom_icon_max_total_bytes" };
        int v[3];
        for (int i = 0; i < 3; i++) {
            const cJSON *j = cJSON_GetObjectItemCaseSensitive(tree, keys[i]);
            v[i] = cJSON_IsNumber(j) ? j->valueint : 0;
        }
        struct harmony_effective_limits lim;
        harmony_limits_compute(&lim, v[0], v[1], v[2], hub_info_ram_mb());
        const size_t used[3] = { lim.custom_icon_max_bytes, lim.custom_icon_max_count, lim.custom_icon_max_total };
        for (int i = 0; i < 3; i++)
            if (v[i] > 0 && (size_t)v[i] > used[i])
                warn(warnings, "%s is %d: this Hub uses %zu", keys[i], v[i], used[i]);
    }
}

/* The Wi-Fi settings; one import or export runs at a time, so one buffer does */
static const char *wifi_conf(void) {
    static char path[300];
    return wifi_config_path(WIFI_CONF_PATH, path, sizeof(path));
}

/* --- Import: every part is checked before the first file is written --- */

/* One file of an import, ready to be written */
struct import_file {
    const char *path;
    char *text; /* NULL: the file is removed */
    size_t len;
    /* devices: the file's tree, checked and sanitized; its Home Assistant devices are settled
     * and the text printed under the write lock (import_finish_devices) */
    cJSON *devices_tree;
};

/* Sections that hold a JSON object; the others (network, wifi, auth, hub_id) are text files */
static int import_is_json_section(const char *key) {
    static const char *const json_keys[] = { "devices", "activities", "sequences", "settings", "mqtt", "bluetooth",
                                             "bt_remote_map", "bt_settings", "remote_slot1_map", "remote_slot2_map",
                                             "remote_slot3_map", "remote_slot4_map", "remote_slot5_map",
                                             "remote_slot6_map",
                                             "ui_remote_layout", "users", "ha_icons", NULL };
    for (int i = 0; json_keys[i]; i++) {
        if (strcmp(key, json_keys[i]) == 0) return 1;
    }
    return 0;
}

/* The sections that hold a remote's button map or the web remote layouts: their readers load
 * less than REMOTE_MAP_FILE_MAX, the limit of their saves */
static int import_is_map_section(const char *key) {
    return strcmp(key, "bt_remote_map") == 0 || strcmp(key, "ui_remote_layout") == 0 ||
           (strncmp(key, "remote_slot", 11) == 0 && strcmp(key + 12, "_map") == 0);
}

/* Why an import was refused when that is not the section's form (a Home Assistant device's name) */
static char g_import_refusal[256];
/* The limit in bytes that a section reached (-2 of import_prepare() and import_finish_devices()) */
static size_t g_import_max_bytes;

/* The secrets of an import (9.2 "Secrets"): what the file says it leaves out (NULL: it was not
 * exported without secrets) and what became of each */
struct import_secrets {
    cJSON *left_out;
    struct backup_secrets_report report;
};

/* Takes the list of what was left out from the root of a file (never written to the Hub) */
static void import_take_left_out(struct import_secrets *secrets, cJSON *root) {
    cJSON *list = cJSON_DetachItemFromObjectCaseSensitive(root, BACKUP_LEFT_OUT_KEY);
    if (cJSON_IsArray(list) && !secrets->left_out) secrets->left_out = list;
    else cJSON_Delete(list);
}

/* An activity with a step this Hub cannot run (docs/API.md 4.6c) refuses the import: it could not be started */
static int import_activities_ok(const cJSON *tree) {
    const cJSON *a;
    char why[160];
    cJSON_ArrayForEach(a, cJSON_GetObjectItemCaseSensitive(tree, "activities")) {
        if (config_activity_problem(a, why, sizeof(why)) == 0) continue;
        const char *name = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(a, "name"));
        snprintf(g_import_refusal, sizeof(g_import_refusal), "'activities': %.60s: %s", name ? name : "", why);
        return 0;
    }
    return 1;
}

/* The text for one section's file. A JSON section must be an object, sent as an object or as a
 * string that parses completely to one; devices needs a "devices" array and activities an
 * "activities" array. Returns 1 when out is ready, 0 when there is nothing to write (the empty
 * list an export puts in for a file it could not read), -1 when the section is not valid, -2 when
 * devices or activities would be CONFIG_FILE_MAX_BYTES or more, or a map section
 * REMOTE_MAP_FILE_MAX or more, or settings, mqtt or users more than its reader takes
 * (g_import_max_bytes). */
static int import_prepare(const char *key, const char *path, const cJSON *sec, struct import_file *out,
                          struct import_secrets *secrets, cJSON *warnings) {
    out->path = path;
    out->text = NULL;
    out->len = 0;
    out->devices_tree = NULL;
    if (strcmp(key, "rf_slot_map") == 0) {
        /* six different pipes 1..6, the check hub_rf makes at its start: anything else became
         * the file, and hub_rf then dropped the table (slots and pipes the same), moving the
         * remotes of swapped slots */
        uint8_t pipes[RF_SLOT_TABLE_SLOTS];
        char table[32];
        if (!cJSON_IsString(sec) || !rf_slot_table_parse(sec->valuestring, pipes)) return -1;
        rf_slot_table_format(pipes, table, sizeof(table));
        out->text = strdup(table);
        if (!out->text) return -1;
        out->len = strlen(out->text);
        return 1;
    }
    if (!import_is_json_section(key)) {
        if (cJSON_IsString(sec)) out->text = strdup(sec->valuestring ? sec->valuestring : "");
        else out->text = cJSON_PrintUnformatted(sec);
        if (!out->text) return -1;
        out->len = strlen(out->text);
        return 1;
    }
    cJSON *parsed = NULL;
    const cJSON *obj = sec;
    if (cJSON_IsString(sec)) {
        parsed = sec->valuestring ? cJSON_ParseWithOpts(sec->valuestring, NULL, 1) : NULL;
        obj = parsed;
    }
    int rc = -1;
    const char *list = strcmp(key, "devices") == 0 ? "devices" : strcmp(key, "activities") == 0 ? "activities" : NULL;
    if (list && obj && cJSON_IsArray(obj) && cJSON_GetArraySize(obj) == 0) {
        rc = 0;
    } else if (list && obj && cJSON_IsObject(obj) && cJSON_IsArray(cJSON_GetObjectItemCaseSensitive(obj, list))) {
        /* sanitized and written as config_store_save() writes it, under the same limit: the
         * sanitizer adds fields (every code as keyCode and raw), so a section measured as sent
         * could pass and the next save then write a file over the limit; a later save compares
         * with this layout, and the readers load less than CONFIG_FILE_MAX_BYTES */
        cJSON *tree = parsed ? parsed : cJSON_Duplicate(obj, 1);
        if (tree && strcmp(key, "devices") == 0) {
            /* sanitized here, without the lock; the Home Assistant devices (API.md 12.3) and the
             * text come under it (import_finish_devices) */
            import_take_left_out(secrets, tree);
            sanitize_devices_json_for_import(tree);
            import_limit_warnings("devices", tree, warnings);
            out->devices_tree = tree;
            if (tree == parsed) parsed = NULL;
            return 1;
        }
        if (tree) {
            sanitize_activities_json(tree);
            import_limit_warnings("activities", tree, warnings);
            if (import_activities_ok(tree)) out->text = cJSON_Print(tree);
            if (tree != parsed) cJSON_Delete(tree);
        }
        g_import_max_bytes = harmony_effective_config_max();
        if (out->text && strlen(out->text) >= g_import_max_bytes) {
            free(out->text);
            out->text = NULL;
            rc = -2;
        } else if (out->text) {
            out->len = strlen(out->text);
            rc = 1;
        }
    } else if (strcmp(key, "sequences") == 0) {
        if (!obj || !cJSON_IsObject(obj)) {
            rc = -1;
        } else {
            char why[160] = {0};
            if (!sequence_store_backup_shape_ok(obj, why, sizeof(why))) {
                snprintf(g_import_refusal, sizeof(g_import_refusal), "'sequences': %s", why);
                rc = -1;
            } else {
                out->text = cJSON_PrintUnformatted(obj); /* as the store saves it */
                g_import_max_bytes = SEQUENCE_FILE_MAX_BYTES;
                if (out->text && strlen(out->text) >= g_import_max_bytes) {
                    free(out->text);
                    out->text = NULL;
                    rc = -2;
                } else if (out->text) {
                    out->len = strlen(out->text);
                    rc = 1;
                }
            }
        }
    } else if (strcmp(key, "users") == 0 && cJSON_IsObject(obj) && http_auth_accounts_lock_out(obj)) {
        snprintf(g_import_refusal, sizeof(g_import_refusal),
                 "'users' turns authentication on without an admin account that can sign in");
    } else if (strcmp(key, "bt_settings") == 0) {
        /* the check of POST /api/bt/settings, stored in the Hub's own form: a wrong value or a file
         * over the readers' limit would read as "Sniff mode on" */
        bt_settings_t bt;
        if (obj && bt_settings_from_json(obj, &bt) == 0) out->text = strdup(bt_settings_text(&bt));
        else snprintf(g_import_refusal, sizeof(g_import_refusal), "'bt_settings': disable_sniff must be a boolean");
        if (out->text) {
            out->len = strlen(out->text);
            rc = 1;
        }
    } else if (obj && cJSON_IsObject(obj) && strcmp(key, "mqtt") == 0) {
        cJSON *tree = parsed ? parsed : cJSON_Duplicate(obj, 1);
        cJSON *stored = config_store_get_mqtt_json();
        import_take_left_out(secrets, tree);
        if (tree) backup_secrets_merge_mqtt(tree, stored, secrets->left_out, &secrets->report);
        cJSON_Delete(stored);
        out->text = cJSON_Print(tree);
        if (tree != parsed) cJSON_Delete(tree);
        g_import_max_bytes = CONFIG_MQTT_READ_MAX_BYTES;
        if (out->text && strlen(out->text) >= g_import_max_bytes) {
            free(out->text);
            out->text = NULL;
            rc = -2;
        } else if (out->text) {
            out->len = strlen(out->text);
            rc = 1;
        }
    } else if (obj && cJSON_IsObject(obj) && !list) {
        /* a map section is written compact, also one sent as (indented) text: the limit counts
         * the bytes of the file */
        if (strcmp(key, "settings") == 0 || strcmp(key, "users") == 0) {
            cJSON *tree = parsed ? parsed : cJSON_Duplicate(obj, 1);
            if (tree) {
                import_limit_warnings(key, tree, warnings);
                out->text = cJSON_Print(tree);
                if (tree != parsed) cJSON_Delete(tree);
            }
        } else if (cJSON_IsString(sec) && !import_is_map_section(key)) {
            out->text = strdup(sec->valuestring);
        } else {
            out->text = cJSON_PrintUnformatted(obj);
        }
        size_t max_bytes = 0;
        if (import_is_map_section(key)) max_bytes = REMOTE_MAP_FILE_MAX;
        else if (strcmp(key, "settings") == 0) max_bytes = CONFIG_SETTINGS_READ_MAX_BYTES;
        else if (strcmp(key, "users") == 0) max_bytes = CONFIG_USERS_READ_MAX_BYTES;
        g_import_max_bytes = max_bytes;
        if (out->text && max_bytes > 0 && strlen(out->text) >= max_bytes) {
            free(out->text);
            out->text = NULL;
            rc = -2;
        } else if (out->text) {
            out->len = strlen(out->text);
            rc = 1;
        }
    }
    cJSON_Delete(parsed);
    return rc;
}

/* An imported slot table (prepared text) that is not the one hub_rf uses now: a missing file, or
 * one that is no table, means slots and pipes the same, as hub_rf reads it. Only then does
 * hub_rf restart after the import (the restart takes the remotes off the air for seconds). */
static int slot_table_changes(const struct import_file *f) {
    uint8_t live[RF_SLOT_TABLE_SLOTS], imported[RF_SLOT_TABLE_SLOTS];
    rf_slot_table_read(f->path, live);
    rf_slot_table_parse(f->text, imported);
    return memcmp(live, imported, sizeof(live)) != 0;
}

/* Writes every prepared file under a temporary name first (flushed to flash), then renames them
 * into place: when a write fails, every live file is left as it was. 0 when all are in place. */
static int import_commit(const struct import_file *files, int n) {
    char tmp[300];
    int written = 0;
    for (; written < n; written++) {
        if (!files[written].text) continue;
        snprintf(tmp, sizeof(tmp), "%s.import", files[written].path);
        if (write_file_atomic_sized(tmp, files[written].text, files[written].len) != 0) break;
    }
    if (written < n) {
        for (int i = 0; i <= written && i < n; i++) {
            snprintf(tmp, sizeof(tmp), "%s.import", files[i].path);
            unlink(tmp);
        }
        return -1;
    }
    int rc = 0;
    for (int i = 0; i < n; i++) {
        if (!files[i].text) {
            unlink(files[i].path);
            continue;
        }
        snprintf(tmp, sizeof(tmp), "%s.import", files[i].path);
        if (rename(tmp, files[i].path) != 0) {
            unlink(tmp);
            rc = -1;
        }
    }
    return rc;
}

static int import_has(const struct import_file *files, int n, const char *path) {
    for (int i = 0; i < n; i++)
        if (strcmp(files[i].path, path) == 0) return 1;
    return 0;
}

/* The restored settings and MQTT connection run from now on, as after their own saves (1.9, 8.1).
 * Without the config store's lock: the settings have one of their own. */
static void import_apply(int settings_in, int mqtt_in) {
    if (settings_in) {
        struct hub_settings s;
        config_store_settings_lock();
        config_store_get_settings(&s);
        apply_hub_settings(&s);
        config_store_settings_unlock();
    }
    if (mqtt_in) daemon_sync_mqtt();
}

static void import_free(struct import_file *files, int n) {
    for (int i = 0; i < n; i++) {
        free(files[i].text);
        cJSON_Delete(files[i].devices_tree);
    }
}

/* Under the config store's write lock: the stored Home Assistant devices against the file's
 * (ha_import_merge, 12.3 "Import"), then the text, under the same limit as a save. 1 ready, -1
 * refused (the reason in g_import_refusal), -2 too large. A dry run writes nothing. *took: the import takes Home Assistant
 * devices (a Hub without them); haNextId is raised above their ids before anything is written. */
static int import_finish_devices(struct import_file *f, int *took, struct import_secrets *secrets, int dry_run) {
    cfg_snap_t *snap = NULL;
    const cJSON *stored = config_store_devices_acquire(&snap);
    cJSON *retired = ha_bridge_retired_copy();
    long taken_max = 0;
    int have_instance = ha_bridge_have_instance();
    int stored_ha = 0;
    ha_counts(stored, &stored_ha, NULL);
    int hrc = ha_import_merge(f->devices_tree, stored, retired, have_instance, &taken_max,
                              g_import_refusal, sizeof(g_import_refusal));
    cJSON_Delete(retired);
    if (hrc == 0) backup_secrets_merge_devices(f->devices_tree, stored, secrets->left_out, &secrets->report);
    config_store_release(&snap);
    if (hrc != 0) return -1;
    /* the merge kept the Hub's own Home Assistant devices, whose links may name a device the import
     * removed, or another one that has its id now, and left out some of the file's (3.12) */
    cJSON *devs = cJSON_GetObjectItemCaseSensitive(f->devices_tree, "devices"), *d = NULL;
    cJSON_ArrayForEach(d, devs) {
        if (stored_ha > 0 && ha_is_device(d)) device_links_agreed(devs, d);
    }
    device_links_clean(devs);
    /* the devices' inputs (3.2), on the devices the import writes (after the merge, which leaves
     * out the file's devices it ignores): a list that a save would refuse refuses the import,
     * naming the device and the entry; the others are stored in their checked form */
    if (config_devices_check_inputs(f->devices_tree, g_import_refusal, sizeof(g_import_refusal)) != 0) return -1;
    /* taken: the Hub had none and no instance, and the merged tree has some. Not from taken_max,
     * which only counts numeric ids: a file's "ha_a" is taken too. */
    int n_ha = 0;
    ha_counts(f->devices_tree, &n_ha, NULL);
    *took = n_ha > 0 && stored_ha == 0 && !have_instance;
    f->text = cJSON_Print(f->devices_tree);
    cJSON_Delete(f->devices_tree);
    f->devices_tree = NULL;
    if (!f->text) return -1;
    g_import_max_bytes = harmony_effective_config_max();
    if (strlen(f->text) >= g_import_max_bytes) {
        free(f->text);
        f->text = NULL;
        return -2;
    }
    f->len = strlen(f->text);
    /* written before the commit; when the commit then fails, haImportPending and the raised
     * haNextId stay: harmless, the next catalog or a forget ends the wait, and an id skipped by
     * haNextId is only an unused number */
    if (*took && !dry_run && ha_bridge_import_took(taken_max) != 0) {
        snprintf(g_import_refusal, sizeof(g_import_refusal), "ha_bridge.json could not be written");
        return -3;
    }
    return 1;
}

/* The checked files, before the commit: takes the write lock (0 when a catalog is applied: the
 * 409 is the caller's) and settles the devices file under it. Leaves *refused, *refused_large
 * or *write_failed set when that went wrong; the lock is held whenever 1 is returned. */
static int import_lock(struct import_file *files, int n, const char **refused, int *refused_large,
                       int *write_failed, int *devices_in, int *ha_taken,
                       struct import_secrets *secrets, int dry_run) {
    if (config_store_lock_for_write() != 0) return 0;
    for (int i = 0; i < n; i++) {
        if (!files[i].devices_tree) continue;
        *devices_in = 1;
        int took = 0;
        int r = import_finish_devices(&files[i], &took, secrets, dry_run);
        *ha_taken = took;
        if (r == -3) {
            *write_failed = 1;
        } else if (r < 0) {
            *refused = "devices";
            *refused_large = r == -2;
        }
        break;
    }
#if HARMONY_NOW_PLAYING_V2
    /* After the final devices list is settled, drop any activity mediaDevice that does not exist
     * (neither "none" nor an id in the final devices list), per docs/NOW_PLAYING_DESIGN.md 4. */
    if (!*refused && !*write_failed) {
        cJSON *final_devs = NULL;
        cfg_snap_t *dsnap = NULL;
        const cJSON *dev_src = NULL;
        for (int i = 0; i < n; i++) {
            if (files[i].path && strcmp(files[i].path, config_store_path("config/devices.json")) == 0 && files[i].text) {
                final_devs = cJSON_Parse(files[i].text);
                dev_src = final_devs;
                break;
            }
        }
        if (!dev_src) dev_src = config_store_devices_acquire(&dsnap);
        const cJSON *dlist = dev_src ? cJSON_GetObjectItemCaseSensitive(dev_src, "devices") : NULL;
        for (int i = 0; i < n; i++) {
            if (!files[i].path || strcmp(files[i].path, config_store_path("config/activities.json")) != 0 || !files[i].text)
                continue;
            cJSON *atree = cJSON_Parse(files[i].text);
            cJSON *acts = atree ? cJSON_GetObjectItemCaseSensitive(atree, "activities") : NULL;
            int changed = 0;
            cJSON *a = NULL;
            cJSON_ArrayForEach(a, acts) {
                cJSON *md = cJSON_GetObjectItemCaseSensitive(a, "mediaDevice");
                const char *mv = cJSON_IsString(md) ? md->valuestring : NULL;
                if (!mv || !mv[0] || strcmp(mv, "none") == 0) continue;
                int found = 0;
                const cJSON *di = NULL;
                cJSON_ArrayForEach(di, dlist) {
                    const cJSON *jid = cJSON_GetObjectItemCaseSensitive(di, "id");
                    char did[64] = {0};
                    if (cJSON_IsString(jid) && jid->valuestring) snprintf(did, sizeof(did), "%s", jid->valuestring);
                    else if (cJSON_IsNumber(jid)) snprintf(did, sizeof(did), "%ld", (long)jid->valuedouble);
                    if (strcmp(did, mv) == 0) { found = 1; break; }
                }
                if (!found) {
                    const char *an = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(a, "name"));
                    printf("[!] Import: activity '%s' mediaDevice '%s' not found; cleared\n", an ? an : "", mv);
                    cJSON_DeleteItemFromObjectCaseSensitive(a, "mediaDevice");
                    changed = 1;
                }
            }
            if (changed) {
                char *nt = cJSON_Print(atree);
                if (nt) {
                    free(files[i].text);
                    files[i].text = nt;
                    files[i].len = strlen(nt);
                }
            }
            cJSON_Delete(atree);
        }
        if (dsnap) config_store_release(&dsnap);
        cJSON_Delete(final_devs);
    }
#endif
    return 1;
}

/* The Bluetooth devices that have a host, in the shape of the retired bt-devices.json:
 * config/devices.json is the only device-to-host mapping now, so the "bluetooth" export is
 * built from it. Importing such a file writes bt-devices.json, which config_store_init(),
 * called right after the restore, folds into devices.json (bt_migrate.c). */
static char *bt_links_export_json(size_t *out_len) {
    cJSON *out = cJSON_CreateObject();
    if (!out) return NULL;
    cJSON_AddNumberToObject(out, "version", 1);
    cJSON *list = cJSON_AddArrayToObject(out, "devices");

    struct harmony_effective_limits lim;
    backup_get_limits(&lim);
    size_t dlen = 0;
    char *raw = read_file_text_alloc(config_store_path("config/devices.json"), lim.backup_export_devices_max, &dlen);
    cJSON *root = raw ? cJSON_Parse(raw) : NULL;
    free(raw);
    cJSON *devs = root ? cJSON_GetObjectItemCaseSensitive(root, "devices") : NULL;
    if (list && devs && cJSON_IsArray(devs)) {
        const cJSON *d = NULL;
        cJSON_ArrayForEach(d, devs) {
            const cJSON *ja = cJSON_GetObjectItemCaseSensitive(d, "bdaddr");
            if (!ja) ja = cJSON_GetObjectItemCaseSensitive(d, "btHost");
            if (!ja || !cJSON_IsString(ja) || !ja->valuestring || !ja->valuestring[0]) continue;
            cJSON *e = cJSON_CreateObject();
            if (!e) break;
            const char *keys[] = {"id", "name", "type", NULL};
            for (int k = 0; keys[k]; k++) {
                const cJSON *v = cJSON_GetObjectItemCaseSensitive(d, keys[k]);
                if (v) cJSON_AddItemToObject(e, keys[k], cJSON_Duplicate(v, 1));
            }
            cJSON_AddStringToObject(e, "bdaddr", ja->valuestring);
            cJSON_AddItemToArray(list, e);
        }
    }
    cJSON_Delete(root);

    char *txt = cJSON_Print(out);
    cJSON_Delete(out);
    if (txt && out_len) *out_len = strlen(txt);
    return txt;
}

/* --- Export: the secrets --- */

/* The Bluetooth key file (base64, NULL without one); *paired: it holds the keys of a device */
static char *bt_keys_export(int *paired) {
    *paired = 0;
    struct harmony_effective_limits lim;
    backup_get_limits(&lim);
    size_t len = 0;
    /* hub_btstack's own file first: the copy under the other name is only written by an import */
    char *raw = read_file_text_alloc(BT_KEYS_TLV, lim.bt_keys_max - 1, &len);
    if (!raw) raw = read_file_text_alloc(BT_KEYS_BIN, lim.bt_keys_max - 1, &len);
    char *b64 = raw && len > 0 ? b64_encode((const unsigned char *)raw, len) : NULL;
    if (b64) *paired = backup_secrets_bt_paired((const unsigned char *)raw, len);
    free(raw);
    return b64;
}

/* The sections that are secrets as a whole. A bundle without secrets never has them, also on a
 * Hub with nothing in them: a restore would then clear what another Hub has. What each Bluetooth
 * host paired the Hub as (bt_host_profiles) goes with the keys. */
static int is_secret_section(const char *key) {
    static const char *const keys[] = { "wifi", "auth", "users", "bt_host_profiles", "btstack_keys", NULL };
    for (int i = 0; keys[i]; i++) {
        if (strcmp(key, keys[i]) == 0) return 1;
    }
    return 0;
}

/* Whether this Hub has something in a section that is a secret as a whole; the accounts count
 * once, as "users" (webui_auth.conf holds the same ones) */
static int hub_has_section(const char *key) {
    if (strcmp(key, "wifi") == 0) {
        char *conf = read_file_text(wifi_conf(), 64 * 1024);
        int has = conf && strstr(conf, "network=") != NULL;
        free(conf);
        return has;
    }
    if (strcmp(key, "users") == 0) return load_user_accounts(NULL, 0, NULL) > 0;
    int paired = 0;
    if (strcmp(key, "btstack_keys") == 0) free(bt_keys_export(&paired));
    return paired;
}
static const char *const secret_sections[] = { "wifi", "users", "btstack_keys", NULL };

/* The sections with secrets among other settings */
static int section_has_secrets(const char *key) {
    return strcmp(key, "devices") == 0 || strcmp(key, "mqtt") == 0;
}

/* devices or mqtt without its secrets, each added to left_out */
static void export_strip(const char *key, cJSON *root, cJSON *left_out) {
    if (strcmp(key, "devices") == 0) {
        /* the form the checks know: an old file may hold a plugin's settings as text */
        sanitize_devices_json(root);
        backup_secrets_strip_devices(root, left_out);
    } else if (strcmp(key, "mqtt") == 0) {
        backup_secrets_strip_mqtt(root, left_out);
    }
}

/* --- Import: the secrets --- */

/* The sections the file says it left out as a whole: the Hub keeps its own, or has none. The
 * Bluetooth pairings of another Hub are not this one's. */
static void import_check_sections(const cJSON *bundle, struct import_secrets *secrets) {
    const char *file_id = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(bundle, "hub_id"));
    char *hub_id = read_file_text(config_store_path("hub_id"), 256);
    int other_hub = file_id && hub_id && strcmp(file_id, hub_id) != 0;
    free(hub_id);
    const cJSON *e = NULL;
    cJSON_ArrayForEach(e, secrets->left_out) {
        const char *key = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(e, "section"));
        for (int i = 0; key && secret_sections[i]; i++) {
            if (strcmp(key, secret_sections[i]) != 0 || cJSON_GetObjectItemCaseSensitive(bundle, key)) continue;
            int kept = hub_has_section(key) && !(other_hub && strcmp(key, "btstack_keys") == 0);
            backup_secrets_add_section(kept ? secrets->report.kept : secrets->report.missing, key);
        }
    }
}

/* "secrets" of the answer: {"kept": [...], "missing": [...], "removed": [...]}, when any is known */
static void import_secrets_answer(struct import_secrets *secrets, cJSON *resp) {
    struct backup_secrets_report *r = &secrets->report;
    if (!cJSON_GetArraySize(r->kept) && !cJSON_GetArraySize(r->missing) && !cJSON_GetArraySize(r->removed)) return;
    cJSON *o = cJSON_AddObjectToObject(resp, "secrets");
    if (!o) return;
    cJSON_AddItemToObject(o, "kept", r->kept);
    cJSON_AddItemToObject(o, "missing", r->missing);
    cJSON_AddItemToObject(o, "removed", r->removed);
    memset(r, 0, sizeof(*r));
}

static void import_secrets_free(struct import_secrets *secrets) {
    cJSON_Delete(secrets->left_out);
    cJSON_Delete(secrets->report.kept);
    cJSON_Delete(secrets->report.missing);
    cJSON_Delete(secrets->report.removed);
}

/* The bundle of GET /export/bundle: every stored file as a section. with_secrets 0: the passwords
 * and keys are left out and listed in secrets_left_out (9.1 "Secrets"). Also the gist backups'
 * (backup_gist_daemon.c), which always take the secrets: their file is sealed. */
cJSON *backup_bundle_build(int with_secrets) {
    cJSON *left_out = with_secrets ? NULL : cJSON_CreateArray();
    cJSON *bundle = cJSON_CreateObject();
    cJSON_AddNumberToObject(bundle, "version", 1);
    cJSON_AddNumberToObject(bundle, "timestamp", (double)time(NULL));

    static const struct { const char *key; const char *path; } b_files[] = {
        { "devices", "/data/harmony/config/devices.json" },
        { "activities", "/data/harmony/config/activities.json" },
        { "sequences", HARMONY_SEQUENCES_FILE },
        { "settings", "/data/harmony/config/settings.json" },
        { "mqtt", "/data/harmony/mqtt.json" },
        { "network", "/data/harmony/ethernet.conf" },
        { "wifi", NULL }, /* wifi_conf() */
        /* Legacy file, only there until hub_daemon has migrated it into devices.json
         * (which the bundle carries anyway); skipped when absent like any other file */
        { "bluetooth", "/data/harmony/bt-devices.json" },
        { "bt_remote_map", "/data/harmony/bt_remote_map.json" },
        { "remote_slot1_map", "/data/harmony/remote_slot1_map.json" },
        { "remote_slot2_map", "/data/harmony/remote_slot2_map.json" },
        { "remote_slot3_map", "/data/harmony/remote_slot3_map.json" },
        { "remote_slot4_map", "/data/harmony/remote_slot4_map.json" },
        { "remote_slot5_map", "/data/harmony/remote_slot5_map.json" },
        { "remote_slot6_map", "/data/harmony/remote_slot6_map.json" },
        /* which CC2544 pipe each slot is (pairing into a chosen slot): without it a
         * restored Hub has the maps but its remotes in other slots */
        { "rf_slot_map", "/data/harmony/rf_slot_map.txt" },
        { "ui_remote_layout", "/data/harmony/web_remote_layouts.json" },
        { "auth", "/data/harmony/webui_auth.conf" },
        { "users", HARMONY_USERS_JSON },
        { "hub_id", "/data/harmony/hub_id" },
        /* what each Bluetooth host paired the Hub as (a PS3: the BD Remote), with the keys */
        { "bt_host_profiles", "/data/harmony/bt_host_profiles" },
        /* Hub-wide Classic Bluetooth settings (disable sniff mode, docs/API.md 6.11) */
        { "bt_settings", "/data/harmony/bt_settings.json" },
        /* the icons chosen for the remotes' Home Assistant levels (API.md 12.6) */
        { "ha_icons", "/data/harmony/config/ha_icons.json" },
        { NULL, NULL }
    };

    struct harmony_effective_limits lim;
    backup_get_limits(&lim);
    for (int i = 0; b_files[i].key; i++) {
        if (left_out && is_secret_section(b_files[i].key)) continue;
        const char *use_path = b_files[i].path ? b_files[i].path : wifi_conf();
        size_t flen = 0;
        char *txt = read_file_text_alloc(use_path, lim.backup_file_read_max, &flen);
        uint8_t pipes[RF_SLOT_TABLE_SLOTS];
        if (txt && strcmp(b_files[i].key, "rf_slot_map") == 0 && !rf_slot_table_parse(txt, pipes)) {
            /* hub_rf ignores such a file (slots and pipes the same, as with none), and the
             * import refuses it: the bundle leaves it out like a missing file */
            free(txt);
            txt = NULL;
        }
        if (txt) {
            /* text files stay text: cJSON_Parse read "1 2 3 4 5 6" (rf_slot_map) or a
             * hub_id like "20130507121425-002126" as just their first number */
            cJSON *parsed = import_is_json_section(b_files[i].key) ? cJSON_Parse(txt) : NULL;
            if (parsed && left_out) export_strip(b_files[i].key, parsed, left_out);
            if (!parsed && left_out && section_has_secrets(b_files[i].key)) {
                /* not readable, so its secrets cannot be taken out: like a missing file */
                cJSON_AddItemToObject(bundle, b_files[i].key, strcmp(b_files[i].key, "devices") == 0
                                      ? cJSON_CreateArray() : cJSON_CreateObject());
            } else if (parsed) {
                cJSON_AddItemToObject(bundle, b_files[i].key, parsed);
            } else {
                cJSON_AddStringToObject(bundle, b_files[i].key, txt);
            }
            free(txt);
        } else {
            if (strcmp(b_files[i].key, "devices") == 0 || strcmp(b_files[i].key, "activities") == 0) {
                cJSON_AddItemToObject(bundle, b_files[i].key, cJSON_CreateArray());
            } else if (strcmp(b_files[i].key, "settings") == 0 || strcmp(b_files[i].key, "mqtt") == 0) {
                cJSON_AddItemToObject(bundle, b_files[i].key, cJSON_CreateObject());
            }
        }
    }

    if (left_out) {
        for (int i = 0; secret_sections[i]; i++) {
            if (hub_has_section(secret_sections[i])) backup_secrets_add_section(left_out, secret_sections[i]);
        }
        cJSON_AddItemToObject(bundle, BACKUP_LEFT_OUT_KEY, left_out);
        left_out = NULL;
    } else {
        int paired;
        char *keys = bt_keys_export(&paired);
        if (keys) cJSON_AddStringToObject(bundle, "btstack_keys", keys);
        free(keys);
    }
    return bundle;
}

/* --- Import: the JSON files of a stock Logitech Hub (docs/API.md 9.4) --- */

static const char *const slot_map_files[REMOTE_SLOT_MAX] = {
    "/data/harmony/remote_slot1_map.json", "/data/harmony/remote_slot2_map.json", "/data/harmony/remote_slot3_map.json",
    "/data/harmony/remote_slot4_map.json", "/data/harmony/remote_slot5_map.json", "/data/harmony/remote_slot6_map.json",
};

/* The settings with the stock time zone, NULL when they keep their own (merge) or on no memory */
static char *stock_settings_text(const char *zone, int merge) {
    char *text = read_file_text_alloc(HARMONY_SETTINGS_FILE, 65536, NULL);
    cJSON *settings = text ? cJSON_Parse(text) : NULL;
    free(text);
    if (!cJSON_IsObject(settings)) {
        cJSON_Delete(settings);
        settings = cJSON_CreateObject();
    }
    const char *have = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(settings, "timezone"));
    char *out = NULL;
    if (!merge || !have || !have[0]) {
        cJSON_DeleteItemFromObjectCaseSensitive(settings, "timezone");
        if (cJSON_AddStringToObject(settings, "timezone", zone)) out = cJSON_Print(settings);
    }
    cJSON_Delete(settings);
    return out;
}

/* The files of a converted setup, under the write lock. 0 ready, else the HTTP status with the
 * reason in err. */
static int stock_files(stock_migrate_result_t *res, int merge, struct import_file *files, int *nfiles, int *settings_in,
                       char *err, size_t err_sz) {
    struct import_secrets secrets = { NULL, { cJSON_CreateArray(), cJSON_CreateArray(), cJSON_CreateArray() } };
    int took = 0;
    files[0] = (struct import_file){ HARMONY_DEVICES_FILE, NULL, 0, res->devices };
    res->devices = NULL;
    *nfiles = 1;
    g_import_refusal[0] = '\0';
    sanitize_devices_json(files[0].devices_tree);
    /* keeps the Hub's Home Assistant devices, as POST /import */
    int rc = import_finish_devices(&files[0], &took, &secrets, 0);
    import_secrets_free(&secrets);
    if (rc == -1) snprintf(err, err_sz, "%s", g_import_refusal[0] ? g_import_refusal : "'devices' is not valid");
    if (rc == -1) return 400;
    const char *large = rc == -2 ? "devices" : NULL;

    sanitize_activities_json(res->activities);
    char *text = cJSON_Print(res->activities);
    if (rc == -3 || !text) {
        free(text);
        snprintf(err, err_sz, "the files could not be prepared");
        return 500;
    }
    files[(*nfiles)++] = (struct import_file){ HARMONY_ACTIVITIES_FILE, text, strlen(text), NULL };
    size_t max_bytes = harmony_effective_config_max();
    if (!large && strlen(text) >= max_bytes) large = "activities";
    if (large) {
        snprintf(err, err_sz, "'%s' would take %zu MB or more, more than the Hub can read back", large,
                 max_bytes / 1000000);
        return 413;
    }

    for (int i = 0; i < REMOTE_SLOT_MAX; i++) {
        cJSON *map = res->remote_maps[i], *merged = NULL;
        if (merge) {
            if (!map) continue;
            char *own = read_file_text_alloc(slot_map_files[i], REMOTE_MAP_FILE_MAX, NULL);
            cJSON *hub_map = own ? cJSON_Parse(own) : NULL;
            free(own);
            if (!hub_map && !cJSON_GetArraySize(cJSON_GetObjectItemCaseSensitive(map, "activities")) &&
                !cJSON_GetArraySize(cJSON_GetObjectItemCaseSensitive(map, "devices"))) continue; /* nothing new */
            map = merged = stock_migrate_merge_remote_map(hub_map, map);
            cJSON_Delete(hub_map);
        }
        /* a replaced setup leaves no map behind: its ids would now name other devices */
        text = map ? cJSON_PrintUnformatted(map) : NULL;
        cJSON_Delete(merged);
        if (!text && (map || merge)) {
            snprintf(err, err_sz, "out of memory");
            return 500;
        }
        files[(*nfiles)++] = (struct import_file){ slot_map_files[i], text, text ? strlen(text) : 0, NULL };
        if (text && strlen(text) >= REMOTE_MAP_FILE_MAX) {
            snprintf(err, err_sz, "'remote_slot%d_map' would take 256 KB or more, more than the Hub can read back", i + 1);
            return 413;
        }
    }
    if (!merge) {
        files[(*nfiles)++] = (struct import_file){ "/data/harmony/bt_remote_map.json", NULL, 0, NULL };
        files[(*nfiles)++] = (struct import_file){ "/data/harmony/web_remote_layouts.json", NULL, 0, NULL };
        files[(*nfiles)++] = (struct import_file){ HARMONY_SEQUENCES_FILE, NULL, 0, NULL };
    }
    if (res->timezone[0] && (text = stock_settings_text(res->timezone, merge)) != NULL) {
        files[(*nfiles)++] = (struct import_file){ HARMONY_SETTINGS_FILE, text, strlen(text), NULL };
        *settings_in = 1;
    }
    return 0;
}

static void import_stock_refuse(int client_fd, int code, const char *why) {
    char msg[sizeof(g_import_refusal) + 64];
    snprintf(msg, sizeof(msg), "Import refused, nothing was changed: %s", why);
    send_json_error(client_fd, code, msg);
}

static void import_stock(int client_fd, const char *body) {
    cJSON *params = parse_request_params(body);
    const cJSON *mode_j = cJSON_GetObjectItemCaseSensitive(params, "mode");
    const char *mode = mode_j ? cJSON_GetStringValue(mode_j) : "replace";
    if (!cJSON_IsObject(params) || !mode || (strcmp(mode, "replace") != 0 && strcmp(mode, "merge") != 0)) {
        send_json_error(client_fd, 400, cJSON_IsObject(params) ? "mode must be 'replace' or 'merge'" : "Invalid JSON request body");
        cJSON_Delete(params);
        return;
    }
    int merge = strcmp(mode, "merge") == 0;
    if (config_store_lock_for_write() != 0) {
        cJSON_Delete(params);
        send_json_error(client_fd, 409, CATALOG_APPLYING_MSG);
        return;
    }

    char err[sizeof(g_import_refusal)] = "";
    stock_migrate_result_t res;
    struct import_file files[REMOTE_SLOT_MAX + 6]; /* devices, activities, settings, sequences, two other maps */
    memset(files, 0, sizeof(files));
    int nfiles = 0, settings_in = 0, code = 0;
    cfg_snap_t *dev_snap = NULL, *act_snap = NULL;
    cJSON *retired = ha_bridge_retired_copy();
    stock_migrate_in_t in = {
        .device_list = cJSON_GetObjectItemCaseSensitive(params, "device_list"),
        .activity_list = cJSON_GetObjectItemCaseSensitive(params, "activity_list"),
        .map_list = cJSON_GetObjectItemCaseSensitive(params, "map_list"),
        .context = cJSON_GetObjectItemCaseSensitive(params, "context"),
        .hub_devices = config_store_devices_acquire(&dev_snap),
        .hub_activities = config_store_activities_acquire(&act_snap),
        .retired_ids = retired,
        .merge = merge,
    };
    /* NULL: out of memory. A merge without the Hub's own would remove it. */
    int rc = in.hub_devices && in.hub_activities ? stock_migrate_run(&in, &res, err, sizeof(err)) : -2;
    config_store_release(&dev_snap);
    config_store_release(&act_snap);
    cJSON_Delete(retired);
    cJSON_Delete(params);
    if (rc != 0) {
        config_store_unlock();
        import_stock_refuse(client_fd, rc == -1 ? 400 : 500, err[0] ? err : "out of memory");
        return;
    }

    code = stock_files(&res, merge, files, &nfiles, &settings_in, err, sizeof(err));
    int maps = 0, committed = code == 0 && import_commit(files, nfiles) == 0;
    for (int i = 0; i < nfiles; i++) maps += files[i].text && strstr(files[i].path, "remote_slot") != NULL;
    import_free(files, nfiles);
    int pruned = 0;
    if (committed) {
        sync();
        invalidate_device_list_cache();
        config_store_init();
        if (!merge) sequence_store_invalidate_cache();
        notify_rf_push_config();
        bt_route_send_all("reload_map");
        pruned = ha_bridge_prune_after_save() > 0;
    }
    config_store_unlock();
    if (!committed) {
        stock_migrate_result_free(&res);
        if (code) import_stock_refuse(client_fd, code, err);
        else send_json_error(client_fd, 500, "Import failed: could not write the files");
        return;
    }
    import_apply(settings_in, 0);
    state_watch_notify_config_changed("devices");
    state_watch_notify_config_changed("activities");
    if (!merge) state_watch_notify_config_changed("sequences");
    if (settings_in) state_watch_notify_config_changed("settings");
    ha_bridge_drop_pages();
    if (!pruned) ha_bridge_changed();

    cJSON *resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "ok", 1);
    cJSON_AddStringToObject(resp, "mode", merge ? "merge" : "replace");
    cJSON_AddNumberToObject(resp, "devices", res.device_count);
    cJSON_AddNumberToObject(resp, "activities", res.activity_count);
    cJSON_AddNumberToObject(resp, "added_devices", res.added_devices);
    cJSON_AddNumberToObject(resp, "added_activities", res.added_activities);
    cJSON_AddNumberToObject(resp, "skipped_devices", res.skipped_devices);
    cJSON_AddNumberToObject(resp, "skipped_activities", res.skipped_activities);
    cJSON_AddNumberToObject(resp, "remote_maps", maps);
    cJSON_AddStringToObject(resp, "timezone", settings_in ? res.timezone : "");
    cJSON_AddNumberToObject(resp, "dropped_commands", res.dropped_commands);
    cJSON_AddItemToObject(resp, "warnings", res.warnings);
    res.warnings = NULL;
    stock_migrate_result_free(&res);
    send_cjson_resp(client_fd, 200, resp);
    cJSON_Delete(resp);
}

static int backup_handle(int client_fd, const char *method, const char *clean_path,
                         const char *query, const char *body, const char *req) {
    (void)req;

    /* Route: GET /export/<target> */
    if (strncmp(clean_path, "/export/", 8) == 0 && strcmp(method, "GET") == 0) {
        const char *tgt = clean_path + 8;
        /* the secrets only when the request asks for them (9.1 "Secrets") */
        char ask[8];
        http_query_param(query, "secrets", ask, sizeof(ask));
        cJSON *left_out = strcmp(ask, "1") == 0 ? NULL : cJSON_CreateArray();
        if (strcmp(tgt, "bundle") == 0) {
            cJSON_Delete(left_out);
            left_out = NULL;
            cJSON *bundle = backup_bundle_build(strcmp(ask, "1") == 0);
            char *json_out = cJSON_Print(bundle);
            cJSON_Delete(bundle);
            if (json_out) {
                size_t jlen = strlen(json_out);
                uint32_t crc = crc32_simple((const unsigned char *)json_out, jlen);
                char header[512];
                int hlen = snprintf(header, sizeof(header),
                    "HTTP/1.1 200 OK\r\n"
                    "Content-Type: application/json; charset=utf-8\r\n"
                    "Content-Disposition: attachment; filename=\"harmony_backup_bundle.json\"\r\n"
                    "X-Checksum-CRC32: %08x\r\n"
                    "Content-Length: %zu\r\n"
                    "Access-Control-Allow-Origin: *\r\n"
                    "Connection: close\r\n\r\n",
                    crc, jlen);
                if (http_send_all(client_fd, header, (size_t)hlen) == 0) http_send_all(client_fd, json_out, jlen);
                free(json_out);
                close(client_fd);
                return 1;
            }
        }

        const char *file_to_send = NULL;
        const char *download_name = "backup.json";
        const char *ctype = "application/json; charset=utf-8";
        const char *fallback_content = NULL;
        int bt_export = 0;

        if (strcmp(tgt, "devices") == 0) {
            file_to_send = config_store_path("config/devices.json");
            download_name = "devices.json";
            fallback_content = "[]\n";
        } else if (strcmp(tgt, "activities") == 0) {
            file_to_send = config_store_path("config/activities.json");
            download_name = "activities.json";
            fallback_content = "[]\n";
        } else if (strcmp(tgt, "sequences") == 0) {
            file_to_send = config_store_path("sequences.json");
            download_name = "sequences.json";
            fallback_content = "{\"version\":1,\"sequences\":[]}\n";
        } else if (strcmp(tgt, "settings") == 0) {
            file_to_send = config_store_path("config/settings.json");
            download_name = "settings.json";
            fallback_content = "{}\n";
        } else if (strcmp(tgt, "mqtt") == 0) {
            file_to_send = config_store_path("mqtt.json");
            download_name = "mqtt.json";
            fallback_content = "{}\n";
        } else if (strcmp(tgt, "network") == 0 || strcmp(tgt, "ethernet") == 0) {
            file_to_send = config_store_path("ethernet.conf");
            download_name = "ethernet.conf";
            ctype = "text/plain; charset=utf-8";
            fallback_content = "# No static ethernet configured (DHCP active)\n";
        } else if (strcmp(tgt, "wifi") == 0) {
            file_to_send = wifi_conf();
            download_name = "wpa_supplicant.conf";
            ctype = "text/plain; charset=utf-8";
            fallback_content = "# No custom Wi-Fi configured\n";
        } else if (strcmp(tgt, "bluetooth") == 0) {
            bt_export = 1;
            download_name = "bt-devices.json";
            fallback_content = "{\"devices\":[]}\n";
        } else if (strcmp(tgt, "remote-mapping") == 0 || strcmp(tgt, "bt_remote_map") == 0) {
            file_to_send = config_store_path("bt_remote_map.json");
            download_name = "bt_remote_map.json";
            fallback_content = "{\"remote\":{\"name\":\"Homatics B25\"},\"activities\":{}}\n";
        } else if (strcmp(tgt, "remote_slot1_map") == 0) {
            file_to_send = config_store_path("remote_slot1_map.json");
            download_name = "remote_slot1_map.json";
            fallback_content = "{\"remote\":{\"name\":\"Harmony Slot 1\"},\"activities\":{},\"devices\":{}}\n";
        } else if (strcmp(tgt, "remote_slot2_map") == 0) {
            file_to_send = config_store_path("remote_slot2_map.json");
            download_name = "remote_slot2_map.json";
            fallback_content = "{\"remote\":{\"name\":\"Harmony Slot 2\"},\"activities\":{},\"devices\":{}}\n";
        } else if (strcmp(tgt, "remote_slot3_map") == 0) {
            file_to_send = config_store_path("remote_slot3_map.json");
            download_name = "remote_slot3_map.json";
            fallback_content = "{\"remote\":{\"name\":\"Harmony Slot 3\"},\"activities\":{},\"devices\":{}}\n";
        } else if (strcmp(tgt, "remote_slot4_map") == 0) {
            file_to_send = config_store_path("remote_slot4_map.json");
            download_name = "remote_slot4_map.json";
            fallback_content = "{\"remote\":{\"name\":\"Harmony Slot 4\"},\"activities\":{},\"devices\":{}}\n";
        } else if (strcmp(tgt, "remote_slot5_map") == 0) {
            file_to_send = config_store_path("remote_slot5_map.json");
            download_name = "remote_slot5_map.json";
            fallback_content = "{\"remote\":{\"name\":\"Harmony Slot 5\"},\"activities\":{},\"devices\":{}}\n";
        } else if (strcmp(tgt, "remote_slot6_map") == 0) {
            file_to_send = config_store_path("remote_slot6_map.json");
            download_name = "remote_slot6_map.json";
            fallback_content = "{\"remote\":{\"name\":\"Harmony Slot 6\"},\"activities\":{},\"devices\":{}}\n";
        } else if (strcmp(tgt, "rf_slot_map") == 0) {
            file_to_send = config_store_path("rf_slot_map.txt");
            download_name = "rf_slot_map.txt";
            ctype = "text/plain; charset=utf-8";
            fallback_content = "1 2 3 4 5 6\n"; /* no file: slots and pipes the same */
        } else if (strcmp(tgt, "ui-remote-layout") == 0 || strcmp(tgt, "ui_remote_layout") == 0) {
            file_to_send = config_store_path("web_remote_layouts.json");
            download_name = "web_remote_layouts.json";
            fallback_content = "{}\n";
        } else if (strcmp(tgt, "auth") == 0) {
            file_to_send = config_store_path("webui_auth.conf");
            download_name = "webui_auth.conf";
            ctype = "text/plain; charset=utf-8";
            fallback_content = "# WebUI authentication disabled (default)\n";
        } else if (strcmp(tgt, "users") == 0) {
            file_to_send = HARMONY_USERS_JSON;
            download_name = "users.json";
            fallback_content = "{\"auth_enabled\":false,\"users\":[]}\n"; /* restorable */
        }

        if (file_to_send || bt_export) {
            struct harmony_effective_limits lim;
            backup_get_limits(&lim);
            size_t flen = 0;
            char *buf = bt_export ? bt_links_export_json(&flen) : read_file_text_alloc(file_to_send, lim.backup_file_read_max, &flen);
            if (buf && left_out && section_has_secrets(tgt)) {
                cJSON *root = cJSON_Parse(buf);
                free(buf);
                buf = NULL;
                if (cJSON_IsObject(root)) {
                    export_strip(tgt, root, left_out);
                    cJSON_AddItemToObject(root, BACKUP_LEFT_OUT_KEY, left_out);
                    left_out = NULL;
                    buf = cJSON_Print(root);
                }
                cJSON_Delete(root);
                if (!buf) {
                    cJSON_Delete(left_out);
                    send_json_error(client_fd, 500, "The file cannot be read, so its secrets cannot be left out");
                    close(client_fd);
                    return 1;
                }
                flen = strlen(buf);
            }
            const char *content_ptr = buf;
            if (!content_ptr && fallback_content) {
                content_ptr = fallback_content;
                flen = strlen(fallback_content);
            }
            if (content_ptr) {
                char header[512];
                int hlen = snprintf(header, sizeof(header),
                    "HTTP/1.1 200 OK\r\n"
                    "Content-Type: %s\r\n"
                    "Content-Disposition: attachment; filename=\"%s\"\r\n"
                    "Content-Length: %zu\r\n"
                    "Access-Control-Allow-Origin: *\r\n"
                    "Connection: close\r\n\r\n",
                    ctype, download_name, flen);
                if (http_send_all(client_fd, header, (size_t)hlen) == 0) http_send_all(client_fd, content_ptr, flen);
                if (buf) free(buf);
                cJSON_Delete(left_out);
                close(client_fd);
                return 1;
            }
        }
        cJSON_Delete(left_out);
        send_json_error(client_fd, 404, "Export target not found");
        close(client_fd);
        return 1;
    }

    /* Route: POST /import */
    if (strcmp(clean_path, "/import") == 0 && strcmp(method, "POST") == 0) {
        /* The body is parsed and checked first, without the lock. The write lock is taken only
         * for the check of the Home Assistant devices, the commit and the reload: no other writer
         * between them; refused at once while a catalog is applied (API.md 12.1). */
        int locked = 0, gate_refused = 0, devices_in = 0;
        int ha_taken = 0; /* the import took Home Assistant devices (12.3 "Import on a Hub without them") */
        int settings_in = 0, mqtt_in = 0, activities_in = 0, sequences_in = 0, bt_in = 0; /* these files were restored: applied before the answer */
        g_import_refusal[0] = '\0';
        cJSON *params = parse_request_params(body);
        int success = 0;
        /* Every section is checked and turned into its file's text before anything is written:
         * a cut or wrong file used to replace the live configuration and the Hub still answered
         * "Restored successfully" */
        /* every file section of the bundle plus the two Bluetooth key files, with room; a section
         * is refused rather than written past the end (it was 16 for 21 possible files) */
        struct import_file files[28];
        memset(files, 0, sizeof(files));
        const int files_max = (int)(sizeof(files) / sizeof(files[0]));
        int slot_map_restored = 0; /* the import changes the slot table: hub_rf restarts after it */
        int nfiles = 0;
        const char *refused = NULL; /* the section that is not valid */
        int refused_large = 0;      /* refused is over its size limit (413) */
        int write_failed = 0;
        int auth_before = 0; /* an import that turns authentication on answers what to check */
        /* the accounts before: an imported name that is new must not get the tokens a deleted
         * account of that name left in the token file */
        struct user_account users_before[MAX_HTTP_USERS];
        int count_before = load_user_accounts(users_before, MAX_HTTP_USERS, &auth_before);
        int tokens_left = 0;
        cJSON *import_check = NULL;
        struct harmony_effective_limits lim;
        backup_get_limits(&lim);
        char dry_run_q[8] = "";
        http_query_param(query, "dry_run", dry_run_q, sizeof(dry_run_q));
        /* every check of a real import, the devices' under the write lock included, then no write */
        int dry_run = (strcmp(dry_run_q, "1") == 0 || strcmp(dry_run_q, "true") == 0);
        cJSON *warnings = cJSON_CreateArray();
        struct import_secrets secrets = {
            NULL, { cJSON_CreateArray(), cJSON_CreateArray(), cJSON_CreateArray() }
        };
        if (params) {
            cJSON *p_tgt = cJSON_GetObjectItemCaseSensitive(params, "target");
            cJSON *p_pay = cJSON_GetObjectItemCaseSensitive(params, "payload");
            const char *tgt = p_tgt ? (cJSON_IsString(p_tgt) ? p_tgt->valuestring : "") : "";

            cJSON *p_net = cJSON_GetObjectItemCaseSensitive(params, "restore_network");
            int allow_network = (p_net && (cJSON_IsTrue(p_net) || (cJSON_IsNumber(p_net) && p_net->valueint > 0)));

            /* "all": an alias of "bundle", kept for older clients */
            if (strcmp(tgt, "bundle") == 0 || strcmp(tgt, "all") == 0) {
                cJSON *bundle = NULL;
                if (p_pay && cJSON_IsString(p_pay)) bundle = cJSON_ParseWithOpts(p_pay->valuestring, NULL, 1);
                else if (p_pay && cJSON_IsObject(p_pay)) bundle = p_pay;
                else bundle = params;
                if (!bundle || !cJSON_IsObject(bundle)) refused = "bundle";

                if (!refused) {
                    import_take_left_out(&secrets, bundle);
                    import_check_sections(bundle, &secrets);
                    static const struct { const char *key; const char *path; int is_net; } b_files[] = {
                        { "devices", "/data/harmony/config/devices.json", 0 },
                        { "activities", "/data/harmony/config/activities.json", 0 },
                        { "sequences", HARMONY_SEQUENCES_FILE, 0 },
                        { "settings", "/data/harmony/config/settings.json", 0 },
                        { "mqtt", "/data/harmony/mqtt.json", 0 },
                        { "network", "/data/harmony/ethernet.conf", 1 },
                        { "wifi", NULL, 1 }, /* wifi_conf() */
                        /* An old backup's bt-devices.json: config_store_init() below folds it
                         * into devices.json (only devices without a host) */
                        { "bluetooth", "/data/harmony/bt-devices.json", 0 },
                        { "bt_remote_map", "/data/harmony/bt_remote_map.json", 0 },
                        { "remote_slot1_map", "/data/harmony/remote_slot1_map.json", 0 },
                        { "remote_slot2_map", "/data/harmony/remote_slot2_map.json", 0 },
                        { "remote_slot3_map", "/data/harmony/remote_slot3_map.json", 0 },
                        { "remote_slot4_map", "/data/harmony/remote_slot4_map.json", 0 },
                        { "remote_slot5_map", "/data/harmony/remote_slot5_map.json", 0 },
                        { "remote_slot6_map", "/data/harmony/remote_slot6_map.json", 0 },
                        { "rf_slot_map", "/data/harmony/rf_slot_map.txt", 0 },
                        { "ui_remote_layout", "/data/harmony/web_remote_layouts.json", 0 },
                        { "auth", "/data/harmony/webui_auth.conf", 0 },
                        { "users", HARMONY_USERS_JSON, 0 },
                        { "hub_id", "/data/harmony/hub_id", 0 },
                        { "bt_host_profiles", "/data/harmony/bt_host_profiles", 0 },
                        { "bt_settings", "/data/harmony/bt_settings.json", 0 },
                        { "ha_icons", "/data/harmony/config/ha_icons.json", 0 },
                        { NULL, NULL, 0 }
                    };

                    for (int i = 0; b_files[i].key && !refused; i++) {
                        if (b_files[i].is_net && !allow_network) {
                            continue;
                        }
                        cJSON *sec = cJSON_GetObjectItemCaseSensitive(bundle, b_files[i].key);
                        if (sec) {
                            if (strcmp(b_files[i].key, "mqtt") == 0 && cJSON_IsObject(sec)) {
                                if (!cJSON_GetObjectItemCaseSensitive(sec, "enabled")) {
                                    cJSON *h = cJSON_GetObjectItemCaseSensitive(sec, "host");
                                    if (!h) {
                                        cJSON *bk = cJSON_GetObjectItemCaseSensitive(sec, "broker");
                                        if (bk) h = cJSON_GetObjectItemCaseSensitive(bk, "host");
                                    }
                                    if (h && cJSON_IsString(h) && h->valuestring && h->valuestring[0]) {
                                        cJSON_AddBoolToObject(sec, "enabled", 1);
                                    }
                                }
                            }
                            if (nfiles >= files_max - 2) { refused = b_files[i].key; break; }
                            /* a bundle exported before text sections stayed text has hub_id as a
                             * number, cut to its first digits: skipped, not restored cut */
                            if (strcmp(b_files[i].key, "hub_id") == 0 && !cJSON_IsString(sec)) continue;
                            int pr = import_prepare(b_files[i].key, b_files[i].path ? b_files[i].path : wifi_conf(), sec,
                                                    &files[nfiles], &secrets, warnings);
                            if (pr < 0) {
                                refused = b_files[i].key;
                                refused_large = pr == -2;
                            }
                            else if (pr > 0) {
                                nfiles++;
                                if (strcmp(b_files[i].key, "rf_slot_map") == 0)
                                    slot_map_restored = slot_table_changes(&files[nfiles - 1]);
                            }
                        }
                    }

                    cJSON *j_keys = cJSON_GetObjectItemCaseSensitive(bundle, "btstack_keys");
                    if (!refused && j_keys && cJSON_IsString(j_keys) && j_keys->valuestring[0]) {
                        size_t klen = 0;
                        unsigned char *raw_keys = b64_decode(j_keys->valuestring, &klen);
                        /* a bundle exported before b64_encode() padded with '=' (http_util.h) */
                        if (raw_keys) klen = btstack_tlv_unpad(raw_keys, klen);
                        if (!raw_keys || klen == 0 || klen >= lim.bt_keys_max) {
                            free(raw_keys);
                            refused = "btstack_keys";
                        } else {
                            /* the same keys under both names; the second copy owns its buffer */
                            files[nfiles++] = (struct import_file){ BT_KEYS_TLV, (char *)raw_keys, klen, NULL };
                            char *copy = (char *)malloc(klen);
                            if (copy) {
                                memcpy(copy, raw_keys, klen);
                                files[nfiles++] = (struct import_file){ BT_KEYS_BIN, copy, klen, NULL };
                            } else {
                                refused = "btstack_keys";
                            }
                        }
                    }

                    if (!refused) {
                        locked = import_lock(files, nfiles, &refused, &refused_large, &write_failed, &devices_in, &ha_taken, &secrets, dry_run);
                        gate_refused = !locked;
                    }
                    if (locked && !refused && !write_failed && !dry_run) {
                        if (import_commit(files, nfiles) != 0) {
                            /* haImportPending, when set above, stays: harmless (import_finish_devices) */
                            write_failed = 1;
                        } else {
                            sync();
                            invalidate_device_list_cache();
                            config_store_init();
                            notify_rf_push_config();
                            hub_rf_request("POST", "/api/rf/ha-icons", "{}"); /* reads the chosen icons again */
                            bt_route_send_all("reload_map");
                            bt_route_send_all("reload_settings");
                            /* hub_rf reads the slot table at its start: it restarts once idle */
                            if (slot_map_restored && hub_rf_request("POST", "/api/rf/restart", "{}") != 202)
                                printf("[-] Import: hub_rf not reached, the slot table applies at its next start\n");
                            struct user_account tmp_u[MAX_HTTP_USERS];
                            int tmp_en = 0;
                            int tmp_c = load_user_accounts(tmp_u, MAX_HTTP_USERS, &tmp_en);
                            if (tmp_c > 0) save_user_accounts(tmp_u, tmp_c, tmp_en);
                            ota_channel_drop_dev_if_auth_off();
                            if (http_tokens_remove_new_names(users_before, count_before, tmp_u, tmp_c) != 0) tokens_left = 1;
                            if (!auth_before && tmp_en && tmp_c > 0) {
                                import_check = cJSON_CreateObject();
                                http_auth_add_switch_check(import_check, tmp_u, tmp_c, NULL);
                            }
                            http_auth_drop_all_sessions(); /* accounts replaced: end every session */
                            success = 1;
                        }
                    }
                }
                if (bundle && bundle != p_pay && bundle != params) cJSON_Delete(bundle);
            } else if (tgt[0] && p_pay) {
                const char *file_to_write = NULL;
                const char *key = tgt; /* section name of the target, for the check */
                if (strcmp(tgt, "devices") == 0) { file_to_write = "/data/harmony/config/devices.json"; }
                else if (strcmp(tgt, "activities") == 0) { file_to_write = "/data/harmony/config/activities.json"; }
                else if (strcmp(tgt, "sequences") == 0) { file_to_write = HARMONY_SEQUENCES_FILE; }
                else if (strcmp(tgt, "settings") == 0) { file_to_write = "/data/harmony/config/settings.json"; }
                else if (strcmp(tgt, "mqtt") == 0) { file_to_write = "/data/harmony/mqtt.json"; }
                else if (strcmp(tgt, "network") == 0 || strcmp(tgt, "ethernet") == 0) { file_to_write = "/data/harmony/ethernet.conf"; key = "network"; }
                else if (strcmp(tgt, "wifi") == 0) { file_to_write = wifi_conf(); }
                /* Folded into devices.json by config_store_init() below (bt_migrate.c) */
                else if (strcmp(tgt, "bluetooth") == 0) { file_to_write = "/data/harmony/bt-devices.json"; }
                else if (strcmp(tgt, "remote-mapping") == 0 || strcmp(tgt, "bt_remote_map") == 0) { file_to_write = "/data/harmony/bt_remote_map.json"; key = "bt_remote_map"; }
                else if (strcmp(tgt, "remote_slot1_map") == 0) { file_to_write = "/data/harmony/remote_slot1_map.json"; }
                else if (strcmp(tgt, "remote_slot2_map") == 0) { file_to_write = "/data/harmony/remote_slot2_map.json"; }
                else if (strcmp(tgt, "remote_slot3_map") == 0) { file_to_write = "/data/harmony/remote_slot3_map.json"; }
                else if (strcmp(tgt, "remote_slot4_map") == 0) { file_to_write = "/data/harmony/remote_slot4_map.json"; }
                else if (strcmp(tgt, "remote_slot5_map") == 0) { file_to_write = "/data/harmony/remote_slot5_map.json"; }
                else if (strcmp(tgt, "remote_slot6_map") == 0) { file_to_write = "/data/harmony/remote_slot6_map.json"; }
                else if (strcmp(tgt, "ui-remote-layout") == 0 || strcmp(tgt, "ui_remote_layout") == 0) { file_to_write = "/data/harmony/web_remote_layouts.json"; key = "ui_remote_layout"; }
                else if (strcmp(tgt, "rf_slot_map") == 0) { file_to_write = "/data/harmony/rf_slot_map.txt"; }
                else if (strcmp(tgt, "auth") == 0) { file_to_write = "/data/harmony/webui_auth.conf"; }
                else if (strcmp(tgt, "users") == 0) { file_to_write = HARMONY_USERS_JSON; }

                if (file_to_write) {
                    /* the empty list counts as not valid here: there is nothing else to restore */
                    int pr = import_prepare(key, file_to_write, p_pay, &files[0], &secrets, warnings);
                    if (pr <= 0) {
                        refused = tgt;
                        refused_large = pr == -2;
                    } else {
                        nfiles = 1;
                        if (strcmp(tgt, "rf_slot_map") == 0) slot_map_restored = slot_table_changes(&files[0]);
                        locked = import_lock(files, nfiles, &refused, &refused_large, &write_failed, &devices_in, &ha_taken, &secrets, dry_run);
                        gate_refused = !locked;
                        if (locked && !refused && !write_failed && !dry_run) {
                            if (import_commit(files, nfiles) != 0) write_failed = 1;
                            else success = 1;
                        }
                    }
                    if (success) {
                        invalidate_device_list_cache();
                        config_store_init();
                        if (strcmp(tgt, "devices") == 0 || strcmp(tgt, "activities") == 0 ||
                                (strncmp(tgt, "remote_slot", 11) == 0 && strcmp(tgt + 12, "_map") == 0)) {
                            notify_rf_push_config();
                        }
                        if (strcmp(tgt, "remote-mapping") == 0 || strcmp(tgt, "bt_remote_map") == 0) {
                            bt_route_send_all("reload_map");
                        }
                        /* as for a bundle: hub_rf reads the table at its start */
                        if (slot_map_restored && hub_rf_request("POST", "/api/rf/restart", "{}") != 202)
                            printf("[-] Import: hub_rf not reached, the slot table applies at its next start\n");
                        if (strcmp(tgt, "auth") == 0 || strcmp(tgt, "users") == 0) {
                            struct user_account tmp_u[MAX_HTTP_USERS];
                            int tmp_en = 0;
                            int tmp_c = load_user_accounts(tmp_u, MAX_HTTP_USERS, &tmp_en);
                            if (tmp_c > 0) save_user_accounts(tmp_u, tmp_c, tmp_en);
                            ota_channel_drop_dev_if_auth_off();
                            if (http_tokens_remove_new_names(users_before, count_before, tmp_u, tmp_c) != 0) tokens_left = 1;
                            if (!auth_before && tmp_en && tmp_c > 0) {
                                import_check = cJSON_CreateObject();
                                http_auth_add_switch_check(import_check, tmp_u, tmp_c, NULL);
                            }
                            http_auth_drop_all_sessions(); /* accounts replaced: end every session */
                        }
                    }
                }
            }
            settings_in = success && import_has(files, nfiles, HARMONY_SETTINGS_FILE);
            activities_in = success && import_has(files, nfiles, HARMONY_ACTIVITIES_FILE);
            sequences_in = success && import_has(files, nfiles, HARMONY_SEQUENCES_FILE);
            bt_in = success && import_has(files, nfiles, "/data/harmony/bt-devices.json"); /* folded into devices.json */
            mqtt_in = success && import_has(files, nfiles, HARMONY_MQTT_FILE);
            import_free(files, nfiles);
            if (gate_refused) {
                cJSON_Delete(warnings);
                cJSON_Delete(params);
                import_secrets_free(&secrets);
                send_json_error(client_fd, 409, CATALOG_APPLYING_MSG);
                close(client_fd);
                return 1;
            }
            if (refused) {
                char msg[sizeof(g_import_refusal) + 64];
                if (refused_large) {
                    int mb = g_import_max_bytes >= 1000000;
                    snprintf(msg, sizeof(msg), "Import refused, nothing was changed: '%s' would take %zu %s or more, "
                             "more than the Hub can read back", refused,
                             mb ? g_import_max_bytes / 1000000 : g_import_max_bytes / 1024, mb ? "MB" : "KB");
                }
                else if (g_import_refusal[0])
                    snprintf(msg, sizeof(msg), "Import refused, nothing was changed: %s", g_import_refusal);
                else
                    snprintf(msg, sizeof(msg), "Import refused, nothing was changed: '%s' is not valid", refused);
                cJSON_Delete(warnings);
                cJSON_Delete(params);
                if (locked) config_store_unlock();
                import_secrets_free(&secrets);
                if (dry_run) {
                    cJSON *resp = cJSON_CreateObject();
                    cJSON_AddBoolToObject(resp, "ok", 1);
                    cJSON_AddBoolToObject(resp, "dry_run", 1);
                    cJSON_AddBoolToObject(resp, "fit", 0);
                    cJSON_AddStringToObject(resp, "error", msg);
                    send_cjson_resp(client_fd, 200, resp);
                    cJSON_Delete(resp);
                } else {
                    send_json_error(client_fd, refused_large ? 413 : 400, msg);
                }
                close(client_fd);
                return 1;
            }
            if (write_failed) {
                cJSON_Delete(warnings);
                cJSON_Delete(params);
                if (locked) config_store_unlock();
                import_secrets_free(&secrets);
                send_json_error(client_fd, 500, "Import failed: could not write the files");
                close(client_fd);
                return 1;
            }
            cJSON_Delete(params);
            if (dry_run && locked) { /* every section passed; locked: the target was known */
                config_store_unlock();
                cJSON *resp = cJSON_CreateObject();
                cJSON_AddBoolToObject(resp, "ok", 1);
                cJSON_AddBoolToObject(resp, "dry_run", 1);
                cJSON_AddBoolToObject(resp, "fit", 1);
                cJSON_AddItemToObject(resp, "warnings", warnings);
                import_secrets_free(&secrets);
                send_cjson_resp(client_fd, 200, resp);
                cJSON_Delete(resp);
                close(client_fd);
                return 1;
            }
        }

        /* a Home Assistant device or command the imported files no longer name goes (12.3) */
        /* not after an import that took Home Assistant devices: they are kept, out of the export,
         * until the first catalog finds them by key (12.3 "Import on a Hub without them") */
        int pruned = 0;
        if (success && !ha_taken) pruned = ha_bridge_prune_after_save() > 0;
        if (locked) config_store_unlock();
        import_apply(settings_in, mqtt_in);
        if (success && (devices_in || bt_in)) state_watch_notify_config_changed("devices");
        if (activities_in) state_watch_notify_config_changed("activities");
        if (sequences_in) {
            sequence_store_invalidate_cache();
            state_watch_notify_config_changed("sequences");
        }
        if (settings_in) state_watch_notify_config_changed("settings");
        ha_bridge_drop_pages();
        if (success && devices_in && !pruned) ha_bridge_changed(); /* devices, notExported (12.6) */
        cJSON *resp = cJSON_CreateObject();
        cJSON_AddBoolToObject(resp, "ok", success);
        cJSON_AddStringToObject(resp, "message", success ? "Restored successfully" : "Import failed");
        if (tokens_left) {
            /* they stay refused while the token file cannot be changed (see tokens-reset) */
            cJSON_AddStringToObject(resp, "warning", "Old access tokens of a restored account name could not be removed from the token file");
        }
        if (import_check) {
            /* the import turned authentication on: what to check, as the other switches answer */
            cJSON_AddBoolToObject(resp, "auth_enabled", 1);
            cJSON_AddItemToObject(resp, "to_check", cJSON_DetachItemFromObjectCaseSensitive(import_check, "to_check"));
            cJSON_Delete(import_check);
        }
        if (success) import_secrets_answer(&secrets, resp);
        if (success && cJSON_GetArraySize(warnings) > 0) cJSON_AddItemToObject(resp, "warnings", warnings);
        else cJSON_Delete(warnings);
        import_secrets_free(&secrets);
        send_cjson_resp(client_fd, success ? 200 : 400, resp);
        cJSON_Delete(resp);
        close(client_fd);
        return 1;
    }

    /* Route: POST /api/backup/import-stock */
    if (strcmp(clean_path, "/api/backup/import-stock") == 0 && strcmp(method, "POST") == 0) {
        import_stock(client_fd, body);
        close(client_fd);
        return 1;
    }

    return 0;
}

/* One import or export at a time: each holds the whole configuration in memory several times
 * (request body, parsed tree, printed sections), and several at once could run the Hub out of
 * memory. The slot is held until the answer is sent. A request that finds it taken tries again
 * for up to BACKUP_BUSY_WAIT_MS, then gets 409: a client that sends its next import or export as
 * soon as it has an answer must not be refused because the request it was answered by has not
 * freed the slot yet. The wait is timed on the monotonic clock (a clock step cannot stretch it)
 * and never blocks in the lock. */
#define BACKUP_BUSY_WAIT_MS 1000
#define BACKUP_BUSY_RETRY_MS 20
static pthread_mutex_t g_backup_busy = PTHREAD_MUTEX_INITIALIZER;

static long long backup_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int backup_take_slot(void) {
    long long until = backup_now_ms() + BACKUP_BUSY_WAIT_MS;
    for (;;) {
        if (pthread_mutex_trylock(&g_backup_busy) == 0) return 1;
        if (backup_now_ms() >= until) return 0;
        usleep(BACKUP_BUSY_RETRY_MS * 1000);
    }
}

cJSON *backup_bundle_build_locked(int with_secrets) {
    if (!backup_take_slot()) return NULL;
    cJSON *bundle = backup_bundle_build(with_secrets);
    pthread_mutex_unlock(&g_backup_busy);
    return bundle;
}

int http_api_backup_handle(int client_fd, const char *method, const char *clean_path,
                           const char *query, const char *body, const char *req) {
    int is_backup = (strncmp(clean_path, "/export/", 8) == 0 && strcmp(method, "GET") == 0) ||
                    (strcmp(clean_path, "/import") == 0 && strcmp(method, "POST") == 0) ||
                    (strcmp(clean_path, "/api/backup/import-stock") == 0 && strcmp(method, "POST") == 0);
    if (!is_backup) return 0;
    if (!backup_take_slot()) {
        send_json_error(client_fd, 409, "Another import or export is running");
        close(client_fd);
        return 1;
    }
    int handled = backup_handle(client_fd, method, clean_path, query, body, req);
#ifdef TEST_HARNESS
    /* widens the window between the answer and the end of the request, so the test can send its
     * next import or export inside it */
    const char *d = getenv("HARMONY_TEST_BACKUP_DONE_DELAY_MS");
    if (d && *d) usleep((useconds_t)strtoul(d, NULL, 10) * 1000);
#endif
    pthread_mutex_unlock(&g_backup_busy);
    return handled;
}
