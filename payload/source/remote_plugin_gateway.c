#include "remote_plugin_gateway.h"

/*
 * The gateway between apps on the remotes and the Hub (docs/REMOTE_PLUGINS.md "Gateway").
 *
 * app --socket--> remote_ui --RF_MSG_PLUGIN_DATA--> hub_rf --loopback--> here --> service
 *
 * A request {"id":7,"call":"activity.start","args":{...}} gets {"id":7,"ok":true,"result":{...}}
 * or {"id":7,"ok":false,"code":403,"error":"..."}; an event is {"event":"activity_state",
 * "data":{...}}. remote_ui puts the app's id in front of every message, so an app cannot pose as
 * another one, and every call is checked against the Hub's own record of the app on that remote
 * (remote_plugins_record_entry): installed through the Hub, permissions accepted by an admin,
 * the call's permission among them. There is no REST passthrough: each service is a row below,
 * built on the code the WebSocket and MQTT actions use (hub_cmd_execute).
 *
 * hub_rf waits for the post that brings a message, so the work and the answers run on the
 * gateway's own thread.
 */

#include <ctype.h>
#include <errno.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include "atomic_file.h"
#include "bt_route.h"
#include "cJSON.h"
#include "config_store.h"
#include "device_state.h"
#include "harmony_version.h"
#include "http_api_remote_plugins.h"
#include "http_api_remotes.h"
#include "http_auth.h"
#include "http_util.h"
#include "mqtt_client.h"
#include "hub_cmd.h"
#include "hub_events.h"
#include "hub_mqtt.h"
#include "plugin_ipc.h"
#include "plugin_mgr.h"
#include "rf_proto.h"

#define GW_SLOTS        6
#define GW_QUEUE        16
#define GW_SUBS         8
#define GW_BUCKETS      8
#define GW_BURST        10      /* calls at once */
#define GW_REFILL_MS    250     /* then one call every 250 ms */
#define GW_SUB_TTL_S    600     /* a subscription ends unless renewed */
#define GW_KEY_CACHE_S  10
#ifndef GW_STORAGE_DIR /* the unit test puts it elsewhere */
#define GW_STORAGE_DIR  "/data/harmony/remote_plugin_storage"
#endif
#define GW_STORAGE_MAX  16384
#define GW_LATER        0       /* a service's code: the answer comes when it is there */
#define GW_ANSWER_MAX   (RF_PLUGIN_MSG_MAX - RF_PLUGIN_ID_MAX - 1)

typedef struct {
    int slot;
    char plugin[RF_PLUGIN_ID_MAX + 1];
    char *msg;
} gw_job_t;

typedef struct {
    int slot;
    char plugin[RF_PLUGIN_ID_MAX + 1];
    uint32_t mask;               /* 1 << hub_event_type_t */
    time_t expires;
    char *pending[HUB_EV_COUNT]; /* the latest event of each type not yet sent */
} gw_sub_t;

typedef struct {
    int slot;
    char plugin[RF_PLUGIN_ID_MAX + 1];
    int tokens;
    uint64_t last_ms;
} gw_bucket_t;

static pthread_mutex_t s_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t s_cond = PTHREAD_COND_INITIALIZER;
static gw_job_t s_queue[GW_QUEUE];
static int s_head, s_count;
static gw_sub_t s_subs[GW_SUBS];
static gw_bucket_t s_buckets[GW_BUCKETS];
static bool s_started;

static struct {
    char key[48];
    time_t at;
} s_keys[GW_SLOTS + 1];

static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

/* ---------------------------------------------------------------- the caller */

typedef struct {
    int slot;
    const char *plugin;
    char key[48];       /* the remote's record key */
    cJSON *entry;       /* the Hub's record of the app, NULL when it has none */
    const cJSON *id;    /* the app's id for the call */
} gw_ctx_t;

static bool record_key_for(int slot, char *out, size_t sz) {
    time_t now = time(NULL);
    pthread_mutex_lock(&s_lock);
    bool fresh = s_keys[slot].key[0] && now - s_keys[slot].at < GW_KEY_CACHE_S;
    if (fresh) snprintf(out, sz, "%s", s_keys[slot].key);
    pthread_mutex_unlock(&s_lock);
    if (fresh) return true;
    if (!remote_plugins_slot_key(slot, out, sz)) return false;
    pthread_mutex_lock(&s_lock);
    snprintf(s_keys[slot].key, sizeof(s_keys[slot].key), "%s", out);
    s_keys[slot].at = now;
    pthread_mutex_unlock(&s_lock);
    return true;
}

/* True when the Hub installed this app on this remote, an admin accepted its permissions and
 * perm is one of them (NULL: any caller) */
static bool permitted(const gw_ctx_t *c, const char *perm) {
    if (!perm) return true;
    if (!c->entry) return false;
    const cJSON *type = cJSON_GetObjectItemCaseSensitive(c->entry, "type");
    if (!cJSON_IsString(type) || strcmp(type->valuestring, "app") != 0) return false;
    if (!cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(c->entry, "accepted"))) return false;
    const cJSON *p;
    cJSON_ArrayForEach(p, cJSON_GetObjectItemCaseSensitive(c->entry, "permissions")) {
        if (cJSON_IsString(p) && strcmp(p->valuestring, perm) == 0) return true;
    }
    return false;
}

static bool rate_ok(int slot, const char *plugin) {
    uint64_t now = now_ms();
    pthread_mutex_lock(&s_lock);
    gw_bucket_t *b = NULL, *oldest = &s_buckets[0];
    for (int i = 0; i < GW_BUCKETS; i++) {
        if (s_buckets[i].slot == slot && strcmp(s_buckets[i].plugin, plugin) == 0) b = &s_buckets[i];
        if (s_buckets[i].last_ms < oldest->last_ms) oldest = &s_buckets[i];
    }
    if (!b) {
        b = oldest;
        b->slot = slot;
        snprintf(b->plugin, sizeof(b->plugin), "%s", plugin);
        b->tokens = GW_BURST;
        b->last_ms = now;
    }
    int refill = (int)((now - b->last_ms) / GW_REFILL_MS);
    if (refill > 0) {
        b->tokens = b->tokens + refill > GW_BURST ? GW_BURST : b->tokens + refill;
        b->last_ms += (uint64_t)refill * GW_REFILL_MS;
    }
    if (b->tokens == GW_BURST) b->last_ms = now;
    bool ok = b->tokens > 0;
    if (ok) b->tokens--;
    pthread_mutex_unlock(&s_lock);
    return ok;
}

/* ---------------------------------------------------------------- helpers of the services */

static const char *arg_str(const cJSON *args, const char *k) {
    const cJSON *j = cJSON_GetObjectItemCaseSensitive(args, k);
    return cJSON_IsString(j) ? j->valuestring : NULL;
}

/* An action of hub_cmd_execute with only the listed fields of args (no internal field gets
 * through), plus the fields of extra (taken). Returns the HTTP-style code; *result the reply
 * without the transport's fields. */
static int run_action(const char *action, const cJSON *args, const char *const *fields, cJSON *extra,
                      cJSON **result, char *err, size_t err_sz) {
    cJSON *req = cJSON_CreateObject();
    if (!req) {
        cJSON_Delete(extra);
        return 500;
    }
    cJSON_AddStringToObject(req, "action", action);
    for (int i = 0; fields && fields[i]; i++) {
        const cJSON *v = cJSON_GetObjectItemCaseSensitive(args, fields[i]);
        if (v) cJSON_AddItemToObject(req, fields[i], cJSON_Duplicate(v, 1));
    }
    if (extra) {
        cJSON *it = extra->child;
        while (it) {
            cJSON *next = it->next;
            cJSON_DetachItemViaPointer(extra, it);
            cJSON_DeleteItemFromObjectCaseSensitive(req, it->string);
            cJSON_AddItemToObject(req, it->string, it);
            it = next;
        }
        cJSON_Delete(extra);
    }
    /* the gateway's own permission check stands in for the role: an admin accepted it */
    cJSON *r = hub_cmd_execute(req, (int)ROLE_ADMIN);
    cJSON_Delete(req);
    if (!r) return 500;
    const cJSON *ok = cJSON_GetObjectItemCaseSensitive(r, "ok");
    const cJSON *jc = cJSON_GetObjectItemCaseSensitive(r, "code");
    if (cJSON_IsFalse(ok)) {
        int code = cJSON_IsNumber(jc) ? jc->valueint : 500;
        const char *e = arg_str(r, "error");
        snprintf(err, err_sz, "%s", e ? e : "refused");
        cJSON_Delete(r);
        return code >= 400 ? code : 500;
    }
    static const char *const drop[] = { "type", "action", "ok", "code", "msgId", "id", NULL };
    for (int i = 0; drop[i]; i++) cJSON_DeleteItemFromObjectCaseSensitive(r, drop[i]);
    *result = r;
    return 200;
}

static cJSON *read_json_file(const char *path, size_t max) {
    size_t len = 0;
    char *txt = read_file_text_alloc(path, max, &len);
    cJSON *o = txt ? cJSON_Parse(txt) : NULL;
    free(txt);
    return o;
}

/* ---------------------------------------------------------------- services */

typedef int (*gw_fn)(gw_ctx_t *c, const cJSON *args, cJSON **result, char *err, size_t err_sz);

typedef struct {
    const char *name;
    int version;
    const char *permission; /* NULL: any app, also one the Hub does not know */
    gw_fn fn;
} gw_service_t;

static const gw_service_t SERVICES[];

static int svc_hub_info(gw_ctx_t *c, const cJSON *a, cJSON **r, char *e, size_t es) {
    (void)a; (void)e; (void)es;
    *r = cJSON_CreateObject();
    cJSON_AddStringToObject(*r, "version", HARMONY_VERSION);
    cJSON_AddNumberToObject(*r, "gateway", REMOTE_PLUGIN_GATEWAY_VERSION);
    cJSON_AddNumberToObject(*r, "slot", c->slot);
    cJSON_AddBoolToObject(*r, "known", c->entry != NULL);
    cJSON_AddBoolToObject(*r, "accepted", c->entry && cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(c->entry, "accepted")));
    return 200;
}

static int svc_hub_services(gw_ctx_t *c, const cJSON *a, cJSON **r, char *e, size_t es) {
    (void)a; (void)e; (void)es;
    *r = cJSON_CreateObject();
    cJSON *list = cJSON_AddArrayToObject(*r, "services");
    for (const gw_service_t *s = SERVICES; s->name; s++) {
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "name", s->name);
        cJSON_AddNumberToObject(o, "version", s->version);
        cJSON_AddBoolToObject(o, "allowed", permitted(c, s->permission));
        cJSON_AddItemToArray(list, o);
    }
    return 200;
}

static void add_id(cJSON *o, const cJSON *jid) {
    if (cJSON_IsString(jid)) {
        cJSON_AddStringToObject(o, "id", jid->valuestring);
    } else if (cJSON_IsNumber(jid)) {
        char b[24];
        snprintf(b, sizeof(b), "%ld", (long)jid->valuedouble);
        cJSON_AddStringToObject(o, "id", b);
    }
}

static int svc_activity_list(gw_ctx_t *c, const cJSON *a, cJSON **r, char *e, size_t es) {
    (void)c; (void)a; (void)e; (void)es;
    cfg_snap_t *snap = NULL;
    const cJSON *root = config_store_activities_acquire(&snap);
    *r = cJSON_CreateObject();
    cJSON *list = cJSON_AddArrayToObject(*r, "activities");
    const cJSON *act, *acts = root ? cJSON_GetObjectItemCaseSensitive(root, "activities") : NULL;
    cJSON_ArrayForEach(act, acts) {
        cJSON *o = cJSON_CreateObject();
        add_id(o, cJSON_GetObjectItemCaseSensitive(act, "id"));
        const char *n = arg_str(act, "name");
        cJSON_AddStringToObject(o, "name", n ? n : "");
        cJSON_AddItemToArray(list, o);
    }
    config_store_release(&snap);
    return 200;
}

static int svc_activity_state(gw_ctx_t *c, const cJSON *a, cJSON **r, char *e, size_t es) {
    (void)c;
    return run_action("get_state", a, NULL, NULL, r, e, es);
}

static int svc_activity_start(gw_ctx_t *c, const cJSON *a, cJSON **r, char *e, size_t es) {
    (void)c;
    static const char *const f[] = { "activity", NULL };
    if (!arg_str(a, "activity")) {
        snprintf(e, es, "args.activity required");
        return 400;
    }
    return run_action("start_activity", a, f, NULL, r, e, es);
}

static int svc_activity_stop(gw_ctx_t *c, const cJSON *a, cJSON **r, char *e, size_t es) {
    (void)c;
    return run_action("stop_activity", a, NULL, NULL, r, e, es);
}

/* devices.list: id and name of each device; {"device": id} gives that one with its commands */
static int svc_devices_list(gw_ctx_t *c, const cJSON *a, cJSON **r, char *e, size_t es) {
    (void)c;
    const char *want = arg_str(a, "device");
    cfg_snap_t *snap = NULL;
    const cJSON *root = config_store_devices_acquire(&snap);
    *r = cJSON_CreateObject();
    cJSON *list = cJSON_AddArrayToObject(*r, "devices");
    const cJSON *d, *devs = root ? cJSON_GetObjectItemCaseSensitive(root, "devices") : NULL;
    int found = 0;
    cJSON_ArrayForEach(d, devs) {
        cJSON *o = cJSON_CreateObject();
        add_id(o, cJSON_GetObjectItemCaseSensitive(d, "id"));
        const char *id = arg_str(o, "id");
        if (want && (!id || strcmp(id, want) != 0)) {
            cJSON_Delete(o);
            continue;
        }
        found = 1;
        const char *n = arg_str(d, "name");
        cJSON_AddStringToObject(o, "name", n ? n : "");
        if (want) {
            cJSON *cmds = cJSON_AddArrayToObject(o, "commands");
            const cJSON *cmd;
            cJSON_ArrayForEach(cmd, cJSON_GetObjectItemCaseSensitive(d, "commands")) {
                const char *cn = arg_str(cmd, "name");
                if (cn) cJSON_AddItemToArray(cmds, cJSON_CreateString(cn));
            }
        }
        cJSON_AddItemToArray(list, o);
    }
    config_store_release(&snap);
    if (want && !found) {
        cJSON_Delete(*r);
        *r = NULL;
        snprintf(e, es, "no such device");
        return 404;
    }
    return 200;
}

static int svc_devices_command(gw_ctx_t *c, const cJSON *a, cJSON **r, char *e, size_t es) {
    (void)c;
    /* cmdAction: tap (default), press, hold, release, as the WebSocket send_command */
    static const char *const f[] = { "deviceId", "command", "cmdAction", "repeat", "hold", "value", "by", NULL };
    if (!cJSON_GetObjectItemCaseSensitive(a, "deviceId") || !arg_str(a, "command")) {
        snprintf(e, es, "args.deviceId and args.command required");
        return 400;
    }
    return run_action("send_command", a, f, NULL, r, e, es);
}

static int svc_devices_state(gw_ctx_t *c, const cJSON *a, cJSON **r, char *e, size_t es) {
    (void)c;
    const cJSON *jid = cJSON_GetObjectItemCaseSensitive(a, "deviceId");
    char idbuf[64] = "";
    const char *want = NULL;
    if (cJSON_IsString(jid) && jid->valuestring && jid->valuestring[0]) {
        want = jid->valuestring;
    } else if (cJSON_IsNumber(jid)) {
        snprintf(idbuf, sizeof(idbuf), "%ld", (long)jid->valuedouble);
        want = idbuf;
    } else if (jid) {
        snprintf(e, es, "args.deviceId: a device id");
        return 400;
    }
    cJSON *arr = device_state_entries(want);
    *r = cJSON_CreateObject();
    if (!*r || !arr) {
        cJSON_Delete(*r);
        *r = NULL;
        cJSON_Delete(arr);
        snprintf(e, es, "Out of memory");
        return 500;
    }
    cJSON_AddItemToObject(*r, "devices", arr);
    return 200;
}

static int svc_ir_raw(gw_ctx_t *c, const cJSON *a, cJSON **r, char *e, size_t es) {
    (void)c;
    static const char *const f[] = { "timings", "frequency", "port", "repeats", NULL };
    return run_action("ir_raw", a, f, NULL, r, e, es);
}

static int svc_bt_key(gw_ctx_t *c, const cJSON *a, cJSON **r, char *e, size_t es) {
    (void)c;
    static const char *const f[] = { "key", "keyAction", "target", NULL };
    return run_action("bt_key", a, f, NULL, r, e, es);
}

static int svc_bt_text(gw_ctx_t *c, const cJSON *a, cJSON **r, char *e, size_t es) {
    (void)c;
    static const char *const f[] = { "text", "target", NULL };
    return run_action("bt_text", a, f, NULL, r, e, es);
}

static int svc_bt_mouse(gw_ctx_t *c, const cJSON *a, cJSON **r, char *e, size_t es) {
    (void)c;
    static const char *const f[] = { "dx", "dy", "buttons", "wheel", "mouseAction", "button", "target", NULL };
    return run_action("bt_mouse", a, f, NULL, r, e, es);
}

/* hub_btstack's status (GET /api/bt-status: every adapter's, bt_route_status_merged), the parts
 * an app needs within its 4 KB */
static int svc_bt_status(gw_ctx_t *c, const cJSON *a, cJSON **r, char *e, size_t es) {
    (void)c; (void)a;
    cJSON *st = bt_route_status_merged(NULL);
    if (!cJSON_IsObject(st)) {
        cJSON_Delete(st);
        snprintf(e, es, "Bluetooth is off");
        return 503;
    }
    static const char *const keep[] = { "pairing", "profile", "pin", "hosts", "connected", "powered", NULL };
    *r = cJSON_CreateObject();
    for (int i = 0; keep[i]; i++) {
        cJSON *v = cJSON_DetachItemFromObjectCaseSensitive(st, keep[i]);
        if (v) cJSON_AddItemToObject(*r, keep[i], v);
    }
    cJSON_Delete(st);
    return 200;
}

static int bt_answer(int code, cJSON *out, cJSON **r, char *e, size_t es) {
    if (code != 200) {
        const char *m = arg_str(out, "error");
        snprintf(e, es, "%s", m ? m : "refused");
        cJSON_Delete(out);
        return code;
    }
    cJSON_DeleteItemFromObjectCaseSensitive(out, "ok");
    *r = out;
    return 200;
}

static int svc_bt_pair_start(gw_ctx_t *c, const cJSON *a, cJSON **r, char *e, size_t es) {
    (void)c;
    cJSON *in = cJSON_CreateObject(), *out = NULL;
    static const char *const f[] = { "name", "deviceId", "profile", "pages", NULL };
    for (int i = 0; f[i]; i++) {
        const cJSON *v = cJSON_GetObjectItemCaseSensitive(a, f[i]);
        if (v) cJSON_AddItemToObject(in, f[i], cJSON_Duplicate(v, 1));
    }
    cJSON_AddBoolToObject(in, "enable", 1);
    int code = bt_pairing_request(in, &out);
    cJSON_Delete(in);
    return bt_answer(code, out, r, e, es);
}

static int svc_bt_pair_stop(gw_ctx_t *c, const cJSON *a, cJSON **r, char *e, size_t es) {
    (void)c; (void)a;
    cJSON *in = cJSON_CreateObject(), *out = NULL;
    cJSON_AddBoolToObject(in, "enable", 0);
    int code = bt_pairing_request(in, &out);
    cJSON_Delete(in);
    return bt_answer(code, out, r, e, es);
}

static int svc_bt_pair_pin(gw_ctx_t *c, const cJSON *a, cJSON **r, char *e, size_t es) {
    (void)c;
    cJSON *in = cJSON_CreateObject(), *out = NULL;
    const char *pin = arg_str(a, "pin");
    if (pin) cJSON_AddStringToObject(in, "pin", pin);
    if (cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(a, "cancel"))) cJSON_AddBoolToObject(in, "cancel", 1);
    int code = bt_pairing_pin_request(in, &out);
    cJSON_Delete(in);
    return bt_answer(code, out, r, e, es);
}

/* Wake or sleep: only the caller's own remote */
static int svc_rf_wake(gw_ctx_t *c, const cJSON *a, cJSON **r, char *e, size_t es) {
    cJSON *x = cJSON_CreateObject();
    cJSON_AddNumberToObject(x, "slot", c->slot);
    return run_action("rf_wake", a, NULL, x, r, e, es);
}

static int svc_rf_sleep(gw_ctx_t *c, const cJSON *a, cJSON **r, char *e, size_t es) {
    cJSON *x = cJSON_CreateObject();
    cJSON_AddNumberToObject(x, "slot", c->slot);
    return run_action("rf_sleep", a, NULL, x, r, e, es);
}

/* A topic an app may publish on: <base>/remote_plugins/<id>/... always; with "mqtt.any" also any
 * topic outside the Hub's own <base>/ tree. The Hub's command topics stay refused for every app. */
static bool topic_ok(const gw_ctx_t *c, const char *topic, char *e, size_t es) {
    if (!topic || !topic[0] || strlen(topic) > 200 || strchr(topic, '+') || strchr(topic, '#')) {
        snprintf(e, es, "args.topic: a topic without wildcards");
        return false;
    }
    char own[200];
    snprintf(own, sizeof(own), "%s/remote_plugins/%s/", g_mqtt_base_topic, c->plugin);
    if (strncmp(topic, own, strlen(own)) == 0) return true;
    size_t bl = strlen(g_mqtt_base_topic);
    bool in_base = bl && strncmp(topic, g_mqtt_base_topic, bl) == 0 && (topic[bl] == '/' || topic[bl] == '\0');
    /* under the base, and every topic the Hub takes commands on (harmony/ir/pronto sends any IR
     * code, <discovery prefix>/status makes the Hub announce itself again) */
    if (in_base || mqtt_topic_subscribed(topic)) {
        snprintf(e, es, "the Hub's own topics are refused; use %.120s", own);
        return false;
    }
    if (!permitted(c, "mqtt.any")) {
        snprintf(e, es, "topics outside %.120s need the permission mqtt.any", own);
        return false;
    }
    return true;
}

static int svc_mqtt_publish(gw_ctx_t *c, const cJSON *a, cJSON **r, char *e, size_t es) {
    const char *topic = arg_str(a, "topic"), *payload = arg_str(a, "payload");
    if (!topic_ok(c, topic, e, es)) return 403;
    if (hub_mqtt_publish_plain(topic, payload ? payload : "") != 0) {
        snprintf(e, es, "MQTT is not connected");
        return 503;
    }
    *r = cJSON_CreateObject();
    return 200;
}

/* The bus events an app may follow, each with the permission that gates the same data as a
 * call (NULL: "events" alone): bt_status carries the paired hosts and the pairing state */
static const struct { hub_event_type_t type; const char *perm; } EVENTS_ALLOWED[] = {
    { HUB_EV_ACTIVITY_STATE, "activity.read" }, { HUB_EV_ACTIVITY_PROGRESS, "activity.read" },
    { HUB_EV_BT_STATUS, "bt" },                 { HUB_EV_DEVICE_STATE, "devices.read" },
    { HUB_EV_RF_STATUS, NULL },                 { HUB_EV_SLEEP_TIMER, NULL },
    { HUB_EV_HA_BRIDGE, NULL },
};

static void sub_clear(gw_sub_t *s) {
    for (int i = 0; i < HUB_EV_COUNT; i++) free(s->pending[i]);
    memset(s, 0, sizeof(*s));
}

/* events.subscribe {"events": ["activity_state", ...]}: replaces the app's list; an empty list
 * ends it. A subscription lasts 10 minutes unless renewed, and ends with the app. */
static int svc_events_subscribe(gw_ctx_t *c, const cJSON *a, cJSON **r, char *e, size_t es) {
    uint32_t mask = 0;
    const cJSON *n;
    cJSON_ArrayForEach(n, cJSON_GetObjectItemCaseSensitive(a, "events")) {
        bool ok = false;
        for (size_t i = 0; cJSON_IsString(n) && i < sizeof(EVENTS_ALLOWED) / sizeof(EVENTS_ALLOWED[0]); i++) {
            if (strcmp(n->valuestring, hub_event_type_name(EVENTS_ALLOWED[i].type)) != 0) continue;
            if (EVENTS_ALLOWED[i].perm && !permitted(c, EVENTS_ALLOWED[i].perm)) {
                snprintf(e, es, "events: %.32s needs the permission %s", n->valuestring, EVENTS_ALLOWED[i].perm);
                return 403;
            }
            mask |= 1u << EVENTS_ALLOWED[i].type;
            ok = true;
        }
        if (!ok) {
            snprintf(e, es, "events: unknown or not allowed: %.64s", cJSON_IsString(n) ? n->valuestring : "?");
            return 400;
        }
    }
    pthread_mutex_lock(&s_lock);
    gw_sub_t *s = NULL, *free_s = NULL;
    for (int i = 0; i < GW_SUBS; i++) {
        if (s_subs[i].mask && s_subs[i].slot == c->slot && strcmp(s_subs[i].plugin, c->plugin) == 0) s = &s_subs[i];
        else if (!s_subs[i].mask && !free_s) free_s = &s_subs[i];
    }
    bool full = false;
    if (!mask) {
        if (s) sub_clear(s);
    } else {
        if (!s && free_s) {
            s = free_s;
            s->slot = c->slot;
            snprintf(s->plugin, sizeof(s->plugin), "%s", c->plugin);
        }
        if (s) {
            s->mask = mask;
            s->expires = time(NULL) + GW_SUB_TTL_S;
        } else {
            full = true;
        }
    }
    pthread_mutex_unlock(&s_lock);
    if (full) {
        snprintf(e, es, "too many subscriptions on this Hub");
        return 503;
    }
    *r = cJSON_CreateObject();
    cJSON_AddNumberToObject(*r, "expires_in", mask ? GW_SUB_TTL_S : 0);
    return 200;
}

/* storage.*: a small JSON object the Hub keeps for each app on each remote */
static void storage_path_of(const char *remote_key, const char *plugin, char *out, size_t sz) {
    char key[48];
    size_t j = 0;
    for (size_t i = 0; remote_key[i] && j + 1 < sizeof(key); i++) {
        char ch = remote_key[i];
        key[j++] = (isalnum((unsigned char)ch) || ch == '-' || ch == '_') ? ch : '_';
    }
    key[j] = '\0';
    snprintf(out, sz, "%s/%s_%s.json", GW_STORAGE_DIR, key, plugin);
}

static void storage_path(const gw_ctx_t *c, char *out, size_t sz) { storage_path_of(c->key, c->plugin, out, sz); }

static cJSON *storage_load(const char *path) {
    cJSON *all = read_json_file(path, GW_STORAGE_MAX + 1);
    if (!cJSON_IsObject(all)) {
        cJSON_Delete(all);
        all = cJSON_CreateObject();
    }
    return all;
}

static int svc_storage_get(gw_ctx_t *c, const cJSON *a, cJSON **r, char *e, size_t es) {
    (void)e; (void)es;
    char path[256];
    storage_path(c, path, sizeof(path));
    cJSON *all = storage_load(path);
    const char *k = arg_str(a, "key");
    *r = cJSON_CreateObject();
    if (k) {
        cJSON *v = cJSON_DetachItemFromObjectCaseSensitive(all, k);
        cJSON_AddItemToObject(*r, "value", v ? v : cJSON_CreateNull());
        cJSON_Delete(all);
    } else {
        cJSON_AddItemToObject(*r, "values", all);
    }
    return 200;
}

static pthread_mutex_t s_storage_lock = PTHREAD_MUTEX_INITIALIZER;

void remote_plugin_gateway_storage_drop(const char *remote_key, const char *plugin) {
    if (!remote_key || !plugin || !rf_plugin_id_valid(plugin)) return;
    char path[256];
    storage_path_of(remote_key, plugin, path, sizeof(path));
    pthread_mutex_lock(&s_storage_lock);
    unlink(path);
    pthread_mutex_unlock(&s_storage_lock);
}

static int storage_change(gw_ctx_t *c, const cJSON *a, bool set, cJSON **r, char *e, size_t es) {
    const char *k = arg_str(a, "key");
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(a, "value");
    if (!k || !k[0] || strlen(k) > 64 || (set && !v)) {
        snprintf(e, es, set ? "args.key (at most 64 characters) and args.value required" : "args.key required");
        return 400;
    }
    char path[256];
    storage_path(c, path, sizeof(path));
    pthread_mutex_lock(&s_storage_lock);
    mkdir(GW_STORAGE_DIR, 0700);
    cJSON *all = storage_load(path);
    cJSON_DeleteItemFromObjectCaseSensitive(all, k);
    if (set) cJSON_AddItemToObject(all, k, cJSON_Duplicate(v, 1));
    char *txt = cJSON_PrintUnformatted(all);
    cJSON_Delete(all);
    int code = 200;
    if (!txt) {
        code = 500;
    } else if (strlen(txt) > GW_STORAGE_MAX) {
        snprintf(e, es, "storage is limited to %d bytes for each app", GW_STORAGE_MAX);
        code = 413;
    } else if (atomic_file_write_str(path, txt) != 0) {
        snprintf(e, es, "not saved");
        code = 500;
    }
    pthread_mutex_unlock(&s_storage_lock);
    free(txt);
    if (code == 200) *r = cJSON_CreateObject();
    return code;
}

static int svc_storage_set(gw_ctx_t *c, const cJSON *a, cJSON **r, char *e, size_t es) {
    return storage_change(c, a, true, r, e, es);
}

static int svc_storage_delete(gw_ctx_t *c, const cJSON *a, cJSON **r, char *e, size_t es) {
    return storage_change(c, a, false, r, e, es);
}

/* A question an app asked a Hub plugin (plugin.call), one for each remote, which runs one app at a
 * time. The worker does not wait for the reply: plugin_replied() leaves the answer here, and the
 * worker sends it. */
typedef struct {
    unsigned seq;                       /* 0: none */
    char plugin[RF_PLUGIN_ID_MAX + 1];  /* the app */
    cJSON *id;                          /* its id for the call */
    cJSON *answer;                      /* what is to be sent, NULL while the plugin thinks */
} gw_ask_t;
static gw_ask_t s_asks[GW_SLOTS];       /* under s_lock */
static unsigned s_ask_seq;

static void ask_clear(gw_ask_t *q) {
    cJSON_Delete(q->id);
    cJSON_Delete(q->answer);
    memset(q, 0, sizeof(*q));
}

/* The answer to the call with this id; takes result */
static cJSON *answer_of(const cJSON *id, int code, cJSON *result, const char *err) {
    cJSON *ans = cJSON_CreateObject();
    if (cJSON_IsNumber(id) || cJSON_IsString(id)) cJSON_AddItemToObject(ans, "id", cJSON_Duplicate(id, 1));
    cJSON_AddBoolToObject(ans, "ok", code == 200);
    if (code == 200) {
        cJSON_AddItemToObject(ans, "result", result ? result : cJSON_CreateObject());
    } else {
        cJSON_Delete(result);
        cJSON_AddNumberToObject(ans, "code", code);
        cJSON_AddStringToObject(ans, "error", err[0] ? err : "refused");
    }
    return ans;
}

/* The plugin replied, or did not in time (plugin_ipc_reply_fn, on the main loop) */
static void plugin_replied(void *arg, int ok, const char *reason, const cJSON *data) {
    pthread_mutex_lock(&s_lock);
    for (int i = 0; i < GW_SLOTS; i++) {
        gw_ask_t *q = &s_asks[i];
        if (!q->seq || q->seq != (unsigned)(uintptr_t)arg || q->answer) continue;
        q->answer = ok > 0 ? answer_of(q->id, 200, data ? cJSON_Duplicate(data, 1) : NULL, "")
                           : answer_of(q->id, ok == 0 ? 400 : 504, NULL, ok == 0 ? reason : "no reply from the plugin");
        pthread_cond_signal(&s_cond);
    }
    pthread_mutex_unlock(&s_lock);
}

/* The app's manifest names the Hub plugins it asks, and the admin accepted them */
static bool may_ask(const gw_ctx_t *c, const char *plugin) {
    const cJSON *p, *named = cJSON_GetObjectItemCaseSensitive(c->entry, "plugins");
    cJSON_ArrayForEach(p, named) {
        if (cJSON_IsString(p) && strcmp(p->valuestring, plugin) == 0) return true;
    }
    return false;
}

/* plugin.call {"plugin": "roon", "action": "zones", "params": {...}}: a question for a running Hub
 * plugin whose manifest has "apps": true. It gets the datagram {"command":"app"}, where the app's
 * word is "ask": "action" says what the Hub wants of a plugin (start_pair, finish_pair), and stays
 * the Hub's. Plugins look for a key by its text in the whole datagram, so the Hub's own come before
 * the app's params. The reply's "data" is the result. */
static int svc_plugin_call(gw_ctx_t *c, const cJSON *a, cJSON **r, char *e, size_t es) {
    (void)r;
    const char *plugin = arg_str(a, "plugin"), *action = arg_str(a, "action");
    if (!plugin || !plugin_mgr_is_safe_id(plugin) || !action || !action[0] || strlen(action) > 63) {
        snprintf(e, es, "args.plugin and args.action (at most 63 characters) required");
        return 400;
    }
    if (!may_ask(c, plugin)) {
        snprintf(e, es, "the app's manifest does not name the plugin %.64s", plugin);
        return 403;
    }
    struct sockaddr_un to = { .sun_family = AF_UNIX };
    int n = snprintf(to.sun_path, sizeof(to.sun_path), "%s/%s.sock", HARMONY_PLUGINS_RUN_DIR, plugin);
    if (!plugin_mgr_is_running(plugin) || n >= (int)sizeof(to.sun_path)) {
        snprintf(e, es, "the plugin %.64s is not running", plugin);
        return 503;
    }
    if (!plugin_mgr_takes_apps(plugin)) {
        snprintf(e, es, "the plugin %.64s takes no questions from apps", plugin);
        return 403;
    }

    pthread_mutex_lock(&s_lock);
    gw_ask_t *q = &s_asks[c->slot - 1];
    if (q->seq && strcmp(q->plugin, c->plugin) == 0) {
        pthread_mutex_unlock(&s_lock);
        snprintf(e, es, "one question at a time: the last one has no answer yet");
        return 429;
    }
    ask_clear(q); /* of an app that ran before this one */
    if (++s_ask_seq == 0) s_ask_seq = 1;
    unsigned seq = q->seq = s_ask_seq;
    snprintf(q->plugin, sizeof(q->plugin), "%s", c->plugin);
    q->id = cJSON_Duplicate(c->id, 1);
    pthread_mutex_unlock(&s_lock);

    char id[PLUGIN_IPC_REQ_ID_MAX] = "";
    plugin_ipc_track_begin();
    plugin_ipc_alloc_req(plugin, "", "app", id, sizeof(id));
    plugin_ipc_track_end();
    bool sent = plugin_ipc_on_reply(id, plugin_replied, (void *)(uintptr_t)seq) == 0;
    if (sent) {
        cJSON *m = cJSON_CreateObject();
        cJSON_AddStringToObject(m, "id", id);
        cJSON_AddStringToObject(m, "request_id", id);
        cJSON_AddStringToObject(m, "plugin_id", plugin);
        cJSON_AddStringToObject(m, "command", "app");
        cJSON_AddStringToObject(m, "action", "ask");
        cJSON_AddStringToObject(m, "ask", action);
        cJSON_AddStringToObject(m, "app", c->plugin);
        cJSON_AddNumberToObject(m, "slot", c->slot);
        const cJSON *params = cJSON_GetObjectItemCaseSensitive(a, "params");
        if (params) cJSON_AddItemToObject(m, "params", cJSON_Duplicate(params, 1));
        char *txt = cJSON_PrintUnformatted(m);
        cJSON_Delete(m);
        int s = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
        sent = txt && s >= 0 && sendto(s, txt, strlen(txt), MSG_DONTWAIT, (struct sockaddr *)&to, sizeof(to)) >= 0;
        if (s >= 0) close(s);
        free(txt);
    }
    if (sent) return GW_LATER;
    plugin_ipc_forget(id);
    pthread_mutex_lock(&s_lock);
    if (q->seq == seq) ask_clear(q);
    pthread_mutex_unlock(&s_lock);
    snprintf(e, es, "the plugin %.64s takes no messages now", plugin);
    return 503;
}

/* The contract: a name never changes meaning; a later version only adds (hub.services). A new
 * service is one row here, its permission in docs/REMOTE_PLUGINS.md and, when it is sensitive,
 * in sensitive_permission() of http_api_remote_plugins.c. */
static const gw_service_t SERVICES[] = {
    { "hub.info", 1, NULL, svc_hub_info },
    { "hub.services", 1, NULL, svc_hub_services },
    { "activity.list", 1, "activity.read", svc_activity_list },
    { "activity.state", 1, "activity.read", svc_activity_state },
    { "activity.start", 1, "activity", svc_activity_start },
    { "activity.stop", 1, "activity", svc_activity_stop },
    { "devices.list", 1, "devices.read", svc_devices_list },
    { "devices.state", 1, "devices.read", svc_devices_state },
    { "devices.command", 1, "devices", svc_devices_command },
    { "ir.raw", 1, "ir.raw", svc_ir_raw },
    { "bt.status", 1, "bt", svc_bt_status },
    { "bt.key", 1, "bt", svc_bt_key },
    { "bt.text", 1, "bt", svc_bt_text },
    { "bt.mouse", 1, "bt", svc_bt_mouse },
    { "bt.pair.status", 1, "bt.pair", svc_bt_status },
    { "bt.pair.start", 1, "bt.pair", svc_bt_pair_start },
    { "bt.pair.stop", 1, "bt.pair", svc_bt_pair_stop },
    { "bt.pair.pin", 1, "bt.pair", svc_bt_pair_pin },
    { "rf.wake", 1, "rf.sleep", svc_rf_wake },
    { "rf.sleep", 1, "rf.sleep", svc_rf_sleep },
    { "mqtt.publish", 1, "mqtt", svc_mqtt_publish },
    { "plugin.call", 1, "plugin.call", svc_plugin_call },
    { "events.subscribe", 1, "events", svc_events_subscribe },
    { "storage.get", 1, "storage", svc_storage_get },
    { "storage.set", 1, "storage", svc_storage_set },
    { "storage.delete", 1, "storage", svc_storage_delete },
    { NULL, 0, NULL, NULL },
};

/* ---------------------------------------------------------------- the worker */

static void send_answer(int slot, const char *plugin, cJSON *ans) {
    char *txt = cJSON_PrintUnformatted(ans);
    if (txt && strlen(txt) > GW_ANSWER_MAX) {
        const cJSON *id = cJSON_GetObjectItemCaseSensitive(ans, "id");
        cJSON *small = cJSON_CreateObject();
        if (id) cJSON_AddItemToObject(small, "id", cJSON_Duplicate(id, 1));
        cJSON_AddBoolToObject(small, "ok", 0);
        cJSON_AddNumberToObject(small, "code", 413);
        cJSON_AddStringToObject(small, "error", "the answer is larger than 4 KB: ask for less");
        free(txt);
        txt = cJSON_PrintUnformatted(small);
        cJSON_Delete(small);
    }
    if (txt && remote_plugins_send_to_app(slot, plugin, txt) != 0)
        fprintf(stderr, "[-] Remote plugin gateway: answer to %s on slot %d not delivered\n", plugin, slot);
    free(txt);
}

static void handle(int slot, const char *plugin, const char *msg) {
    cJSON *req = cJSON_Parse(msg);
    const char *call = arg_str(req, "call");
    if (!cJSON_IsObject(req) || !call) {
        cJSON_Delete(req);
        return;
    }
    const cJSON *id = cJSON_GetObjectItemCaseSensitive(req, "id");
    const cJSON *args = cJSON_GetObjectItemCaseSensitive(req, "args");
    gw_ctx_t c = { .slot = slot, .plugin = plugin, .id = id };
    char err[200] = "";
    int code;
    cJSON *result = NULL;
    const gw_service_t *s = SERVICES;
    while (s->name && strcmp(s->name, call) != 0) s++;
    if (!s->name) {
        code = 404;
        snprintf(err, sizeof(err), "no service %.64s on this Hub (hub.services lists them)", call);
    } else if (!rate_ok(slot, plugin)) {
        code = 429;
        snprintf(err, sizeof(err), "too many calls: slow down");
    } else if (!record_key_for(slot, c.key, sizeof(c.key))) {
        code = 503; /* not a refusal: nothing is known about the app until hub_rf says which remote this is */
        snprintf(err, sizeof(err), "the Hub is busy with the remote: try again");
    } else {
        c.entry = remote_plugins_record_entry(c.key, plugin);
        if (!permitted(&c, s->permission)) {
            code = 403;
            if (!c.entry) snprintf(err, sizeof(err), "install the app through the Hub to use %s", s->name);
            else snprintf(err, sizeof(err), "%s needs the permission %s", s->name, s->permission);
        } else {
            code = s->fn(&c, cJSON_IsObject(args) ? args : NULL, &result, err, sizeof(err));
        }
        cJSON_Delete(c.entry);
    }
    if (code != GW_LATER) {
        cJSON *ans = answer_of(id, code, result, err);
        send_answer(slot, plugin, ans);
        cJSON_Delete(ans);
    }
    cJSON_Delete(req);
}

/* A plugin's answer waiting for its app (under s_lock): taken out, sent without the lock */
static cJSON *next_answer(int *slot, char *plugin) {
    for (int i = 0; i < GW_SLOTS; i++) {
        gw_ask_t *q = &s_asks[i];
        if (!q->answer) continue;
        cJSON *ans = q->answer;
        q->answer = NULL;
        *slot = i + 1;
        snprintf(plugin, RF_PLUGIN_ID_MAX + 1, "%s", q->plugin);
        ask_clear(q);
        return ans;
    }
    return NULL;
}

/* An event waiting for a subscriber (under s_lock): taken out, sent without the lock */
static bool next_event(int *slot, char *plugin, char **msg) {
    time_t now = time(NULL);
    for (int i = 0; i < GW_SUBS; i++) {
        gw_sub_t *s = &s_subs[i];
        if (!s->mask) continue;
        if (now > s->expires) {
            sub_clear(s);
            continue;
        }
        for (int t = 0; t < HUB_EV_COUNT; t++) {
            if (!s->pending[t]) continue;
            *slot = s->slot;
            snprintf(plugin, RF_PLUGIN_ID_MAX + 1, "%s", s->plugin);
            *msg = s->pending[t];
            s->pending[t] = NULL;
            return true;
        }
    }
    return false;
}

static void drop_subs(int slot, const char *plugin) {
    for (int i = 0; i < GW_SUBS; i++)
        if (s_subs[i].mask && s_subs[i].slot == slot && (!plugin || strcmp(s_subs[i].plugin, plugin) == 0))
            sub_clear(&s_subs[i]);
}

static void *worker(void *arg) {
    (void)arg;
    for (;;) {
        gw_job_t job = { 0 };
        char *ev = NULL;
        cJSON *ans = NULL;
        int ev_slot = 0;
        char ev_plugin[RF_PLUGIN_ID_MAX + 1] = "";
        pthread_mutex_lock(&s_lock);
        /* answers and requests first: an answer is awaited, an event can wait */
        while (!(ans = next_answer(&ev_slot, ev_plugin)) && !s_count && !next_event(&ev_slot, ev_plugin, &ev))
            pthread_cond_wait(&s_cond, &s_lock);
        if (!ans && s_count && !ev) {
            job = s_queue[s_head];
            s_head = (s_head + 1) % GW_QUEUE;
            s_count--;
        }
        pthread_mutex_unlock(&s_lock);
        if (ans) {
            send_answer(ev_slot, ev_plugin, ans);
            cJSON_Delete(ans);
        }
        if (job.msg) {
            handle(job.slot, job.plugin, job.msg);
            free(job.msg);
        }
        if (ev) {
            if (remote_plugins_send_to_app(ev_slot, ev_plugin, ev) != 0) {
                /* the remote is away or the app ended: its subscription goes with it */
                pthread_mutex_lock(&s_lock);
                drop_subs(ev_slot, ev_plugin);
                pthread_mutex_unlock(&s_lock);
            }
            free(ev);
        }
    }
    return NULL;
}

/* Under s_lock */
static bool start_worker(void) {
    if (s_started) return true;
    pthread_t th;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&attr, 128 * 1024);
    s_started = pthread_create(&th, &attr, worker, NULL) == 0;
    pthread_attr_destroy(&attr);
    return s_started;
}

int remote_plugin_gateway_message(int slot, const char *plugin, const char *msg) {
    if (slot < 1 || slot > GW_SLOTS || !plugin || !msg || msg[0] != '{') return -1;
    pthread_mutex_lock(&s_lock);
    int rc = -1;
    if (start_worker() && s_count < GW_QUEUE) {
        gw_job_t *j = &s_queue[(s_head + s_count) % GW_QUEUE];
        j->slot = slot;
        snprintf(j->plugin, sizeof(j->plugin), "%s", plugin);
        j->msg = strdup(msg);
        if (j->msg) {
            s_count++;
            rc = 0;
            pthread_cond_signal(&s_cond);
        }
    } else {
        fprintf(stderr, "[-] Remote plugin gateway: queue full, a message of %s dropped\n", plugin);
    }
    pthread_mutex_unlock(&s_lock);
    return rc;
}

/* Bus sink (main loop): keeps the latest event of each type for each subscriber */
static void event_sink(const hub_event_t *ev, void *user) {
    (void)user;
    if ((int)ev->type < 0 || ev->type >= HUB_EV_COUNT) return;
    char *txt = NULL;
    bool any = false;
    pthread_mutex_lock(&s_lock);
    for (int i = 0; i < GW_SUBS; i++) {
        gw_sub_t *s = &s_subs[i];
        if (!(s->mask & (1u << ev->type))) continue;
        if (!txt) {
            cJSON *o = cJSON_CreateObject();
            cJSON_AddStringToObject(o, "event", hub_event_type_name(ev->type));
            cJSON_AddItemToObject(o, "data", ev->payload ? cJSON_Duplicate(ev->payload, 1) : cJSON_CreateObject());
            txt = cJSON_PrintUnformatted(o);
            cJSON_Delete(o);
            if (!txt || strlen(txt) > GW_ANSWER_MAX) break; /* too large for the radio: not sent */
        }
        free(s->pending[ev->type]);
        s->pending[ev->type] = strdup(txt);
        any = true;
    }
    if (any && start_worker()) pthread_cond_signal(&s_cond);
    pthread_mutex_unlock(&s_lock);
    free(txt);
}

void remote_plugin_gateway_init(void) {
    if (hub_events_subscribe(event_sink, NULL) != 0)
        fprintf(stderr, "[-] Remote plugin gateway: no event sink left, events.subscribe sends nothing\n");
}

void remote_plugin_gateway_app_ended(int slot, const char *plugin) {
    pthread_mutex_lock(&s_lock);
    drop_subs(slot, plugin);
    if (slot >= 1 && slot <= GW_SLOTS && (!plugin || strcmp(s_asks[slot - 1].plugin, plugin) == 0))
        ask_clear(&s_asks[slot - 1]);
    pthread_mutex_unlock(&s_lock);
}
