/* The remote plugin gateway (remote_plugin_gateway.c): each service with and without its
 * permission, an app the Hub does not know, an unknown service, the fields that reach
 * hub_cmd_execute, MQTT topics (the Hub's own always refused), the rate limit, storage and its
 * limit, the caller's own slot for rf.*, event subscriptions, and an answer too large for the
 * radio. plugin.call goes over the real plugin sockets (plugin_ipc.c) to a stand-in for a plugin.
 * The Hub around it is stubbed below; handle() runs without the worker thread, but for the last test. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

static char g_storage_dir[128];
#define GW_STORAGE_DIR g_storage_dir

#include "../payload/source/remote_plugin_gateway.c"
#include "../payload/source/hub_mqtt_topics.h"

static int failures;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)

/* ---------------------------------------------------------------- stubs */

char g_mqtt_base_topic[128] = "harmony/hub"; /* the default (hub_mqtt.c) */
int g_dry_run; /* mqtt_client.c (its subscription list is real) */
static cJSON *s_entry;          /* the Hub's record of the app, NULL: unknown */
static char s_sent[8192];       /* the last answer sent to the app */
static int s_sent_slot;
static char s_out[GW_SLOTS + 1][512]; /* and to each remote */
static pthread_mutex_t s_out_lock = PTHREAD_MUTEX_INITIALIZER;
static cJSON *s_last_req;       /* the last request given to hub_cmd_execute */
static char s_ds_want[64];      /* the last device passed to device_state_entries */
static int s_ds_had_arg;
static char s_published[256];
static cJSON *s_bt_in;

static bool s_rf_busy; /* hub_rf does not answer */
static int s_rf_asked;
bool remote_plugins_slot_key(int slot, char *out, size_t sz) {
    s_rf_asked++;
    if (s_rf_busy) return false;
    snprintf(out, sz, "unit%d", slot);
    return true;
}

cJSON *remote_plugins_record_entry(const char *key, const char *id) {
    (void)key; (void)id;
    return s_entry ? cJSON_Duplicate(s_entry, 1) : NULL;
}

int remote_plugins_send_to_app(int slot, const char *id, const char *msg) {
    (void)id;
    s_sent_slot = slot;
    snprintf(s_sent, sizeof(s_sent), "%s", msg);
    pthread_mutex_lock(&s_out_lock);
    snprintf(s_out[slot], sizeof(s_out[slot]), "%s", msg);
    pthread_mutex_unlock(&s_out_lock);
    return 0;
}

cJSON *hub_cmd_execute(const cJSON *req, int role) {
    (void)role;
    cJSON_Delete(s_last_req);
    s_last_req = cJSON_Duplicate(req, 1);
    cJSON *r = cJSON_CreateObject();
    cJSON_AddStringToObject(r, "type", "ack");
    cJSON_AddBoolToObject(r, "ok", 1);
    cJSON_AddNumberToObject(r, "code", 200);
    cJSON_AddStringToObject(r, "state", "starting");
    const cJSON *big = cJSON_GetObjectItemCaseSensitive(req, "deviceId");
    if (cJSON_IsString(big) && strcmp(big->valuestring, "huge") == 0) {
        char *pad = malloc(5000);
        memset(pad, 'x', 4999);
        pad[4999] = '\0';
        cJSON_AddStringToObject(r, "pad", pad);
        free(pad);
    }
    return r;
}

cJSON *device_state_entries(const char *device) {
    s_ds_had_arg = device != NULL;
    snprintf(s_ds_want, sizeof(s_ds_want), "%s", device ? device : "");
    cJSON *arr = cJSON_CreateArray();
    cJSON *e = cJSON_CreateObject();
    cJSON_AddStringToObject(e, "device", device ? device : "5");
    cJSON_AddStringToObject(e, "power", "on");
    cJSON_AddItemToArray(arr, e);
    return arr;
}

static cJSON *s_devices;
const cJSON *config_store_devices_acquire(cfg_snap_t **snap) { *snap = NULL; return s_devices; }
const cJSON *config_store_activities_acquire(cfg_snap_t **snap) { *snap = NULL; return NULL; }
void config_store_release(cfg_snap_t **snap) { *snap = NULL; }

/* bt_route.c: no hub_btstack status here */
cJSON *bt_route_status_merged(int *missing) {
    if (missing) *missing = 1;
    return NULL;
}

int bt_pairing_request(const cJSON *in, cJSON **out) {
    cJSON_Delete(s_bt_in);
    s_bt_in = cJSON_Duplicate(in, 1);
    *out = cJSON_CreateObject();
    cJSON_AddBoolToObject(*out, "ok", 1);
    cJSON_AddBoolToObject(*out, "pairing", cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(in, "enable")));
    return 200;
}

int bt_pairing_pin_request(const cJSON *in, cJSON **out) {
    (void)in;
    *out = cJSON_CreateObject();
    cJSON_AddBoolToObject(*out, "ok", 0);
    cJSON_AddStringToObject(*out, "error", "No PIN request is waiting");
    return 409;
}

int hub_mqtt_publish_plain(const char *topic, const char *payload) {
    snprintf(s_published, sizeof(s_published), "%s=%s", topic, payload);
    return 0;
}

int hub_events_subscribe(hub_event_sink_fn fn, void *user) { (void)fn; (void)user; return 0; }

const char *hub_event_type_name(hub_event_type_t type) {
    static const char *const n[HUB_EV_COUNT] = { [HUB_EV_ACTIVITY_STATE] = "activity_state",
                                                 [HUB_EV_ACTIVITY_PROGRESS] = "activity_progress",
                                                 [HUB_EV_BT_STATUS] = "bt_status",
                                                 [HUB_EV_RF_STATUS] = "rf_status",
                                                 [HUB_EV_IR_RECEIVED] = "ir_received",
                                                 [HUB_EV_SLEEP_TIMER] = "sleep_timer",
                                                 [HUB_EV_HA_BRIDGE] = "ha_bridge",
                                                 [HUB_EV_DEVICE_STATE] = "device_state" };
    return (type < HUB_EV_COUNT && n[type]) ? n[type] : "other";
}

static bool s_takes_apps = true;
int plugin_mgr_is_running(const char *plugin_id) { return strcmp(plugin_id, "lamp") == 0 || strcmp(plugin_id, "quiet") == 0; }
int plugin_mgr_takes_apps(const char *plugin_id) { (void)plugin_id; return s_takes_apps; }
int device_state_report(const cJSON *body, int sender, cJSON **answer) { (void)body; (void)sender; (void)answer; return 200; }

char *read_file_text_alloc(const char *path, size_t max_sz, size_t *out_len) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    char *buf = malloc(max_sz + 1);
    size_t n = fread(buf, 1, max_sz, f);
    fclose(f);
    buf[n] = '\0';
    if (out_len) *out_len = n;
    return buf;
}

/* ---------------------------------------------------------------- helpers */

static void app(bool accepted, const char *perms) {
    cJSON_Delete(s_entry);
    s_entry = cJSON_CreateObject();
    cJSON_AddStringToObject(s_entry, "type", "app");
    cJSON_AddBoolToObject(s_entry, "accepted", accepted);
    cJSON *p = cJSON_AddArrayToObject(s_entry, "permissions");
    char buf[256];
    snprintf(buf, sizeof(buf), "%s", perms);
    for (char *t = strtok(buf, ","); t; t = strtok(NULL, ",")) cJSON_AddItemToArray(p, cJSON_CreateString(t));
    memset(s_buckets, 0, sizeof(s_buckets)); /* a fresh rate limit for each case */
}

static void unknown_app(void) {
    cJSON_Delete(s_entry);
    s_entry = NULL;
    memset(s_buckets, 0, sizeof(s_buckets));
}

/* Runs a request; returns the answer's code (200 when ok) */
static int call(const char *msg) {
    s_sent[0] = '\0';
    handle(2, "demo", msg);
    cJSON *a = cJSON_Parse(s_sent);
    int code = -1;
    if (cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(a, "ok"))) code = 200;
    else if (cJSON_IsNumber(cJSON_GetObjectItemCaseSensitive(a, "code"))) code = cJSON_GetObjectItemCaseSensitive(a, "code")->valueint;
    cJSON_Delete(a);
    return code;
}

static const char *req_str(const char *k) {
    const cJSON *j = cJSON_GetObjectItemCaseSensitive(s_last_req, k);
    return cJSON_IsString(j) ? j->valuestring : NULL;
}

/* ---------------------------------------------------------------- cases */

static void test_unknown_app(void) {
    unknown_app();
    CHECK(call("{\"id\":1,\"call\":\"hub.info\"}") == 200);
    CHECK(strstr(s_sent, "\"id\":1") && strstr(s_sent, "\"known\":false"));
    CHECK(call("{\"id\":2,\"call\":\"activity.start\",\"args\":{\"activity\":\"1\"}}") == 403);
    CHECK(strstr(s_sent, "install the app through the Hub"));
    CHECK(call("{\"id\":3,\"call\":\"no.such\"}") == 404);
    s_sent[0] = '\0';
    handle(2, "demo", "{\"id\":4}"); /* no call: not a request, no answer */
    CHECK(s_sent[0] == '\0');
}

/* While hub_rf does not answer, the Hub cannot tell which remote asks: no call goes through, and none is
 * told that the app is not installed or not permitted */
static void test_rf_busy(void) {
    app(true, "activity");
    memset(s_keys, 0, sizeof(s_keys));
    s_rf_busy = true;
    cJSON_Delete(s_last_req);
    s_last_req = NULL;
    CHECK(call("{\"id\":1,\"call\":\"activity.start\",\"args\":{\"activity\":\"7\"}}") == 503);
    CHECK(strstr(s_sent, "busy") && !strstr(s_sent, "install") && !strstr(s_sent, "permission"));
    CHECK(!s_last_req);
    CHECK(call("{\"id\":2,\"call\":\"hub.info\"}") == 503);
    CHECK(!strstr(s_sent, "\"known\""));
    CHECK(call("{\"id\":3,\"call\":\"no.such\"}") == 404);
    s_rf_busy = false;
    CHECK(call("{\"id\":4,\"call\":\"activity.start\",\"args\":{\"activity\":\"7\"}}") == 200);
    s_rf_busy = true; /* the key is kept for a while */
    CHECK(call("{\"id\":5,\"call\":\"activity.start\",\"args\":{\"activity\":\"7\"}}") == 200);
    s_keys[2].at -= GW_KEY_CACHE_S;
    CHECK(call("{\"id\":6,\"call\":\"activity.start\",\"args\":{\"activity\":\"7\"}}") == 503);
    s_rf_busy = false;
    unknown_app();
    CHECK(call("{\"id\":7,\"call\":\"activity.start\",\"args\":{\"activity\":\"7\"}}") == 403);
}

static void test_permissions(void) {
    app(false, "activity");
    CHECK(call("{\"id\":1,\"call\":\"activity.start\",\"args\":{\"activity\":\"1\"}}") == 403);
    app(true, "devices.read");
    CHECK(call("{\"id\":1,\"call\":\"activity.start\",\"args\":{\"activity\":\"1\"}}") == 403);
    CHECK(strstr(s_sent, "needs the permission activity"));
    app(true, "activity");
    CHECK(call("{\"id\":1,\"call\":\"activity.start\",\"args\":{\"activity\":\"7\",\"_ackAction\":\"x\",\"msgId\":9}}") == 200);
    CHECK(req_str("action") && strcmp(req_str("action"), "start_activity") == 0);
    CHECK(req_str("activity") && strcmp(req_str("activity"), "7") == 0);
    CHECK(!cJSON_GetObjectItemCaseSensitive(s_last_req, "_ackAction"));
    CHECK(!cJSON_GetObjectItemCaseSensitive(s_last_req, "msgId"));
    CHECK(strstr(s_sent, "\"result\":{\"state\":\"starting\"}"));
    CHECK(call("{\"id\":1,\"call\":\"activity.start\",\"args\":{}}") == 400);
    /* a theme record never grants anything */
    app(true, "activity");
    cJSON_ReplaceItemInObjectCaseSensitive(s_entry, "type", cJSON_CreateString("theme"));
    CHECK(call("{\"id\":1,\"call\":\"activity.stop\"}") == 403);
    /* hub.services marks what this app may call */
    app(true, "bt");
    CHECK(call("{\"id\":1,\"call\":\"hub.services\"}") == 200);
    CHECK(strstr(s_sent, "{\"name\":\"bt.key\",\"version\":1,\"allowed\":true}"));
    CHECK(strstr(s_sent, "{\"name\":\"ir.raw\",\"version\":1,\"allowed\":false}"));
}

static void test_devices_and_bt(void) {
    s_devices = cJSON_Parse("{\"devices\":[{\"id\":5,\"name\":\"TV\",\"commands\":[{\"name\":\"PowerOn\"}],\"ip\":\"10.0.0.2\"}]}");
    app(true, "devices.read,devices,bt.pair");
    CHECK(call("{\"id\":1,\"call\":\"devices.list\"}") == 200);
    CHECK(strstr(s_sent, "{\"id\":\"5\",\"name\":\"TV\"}") && !strstr(s_sent, "10.0.0.2") && !strstr(s_sent, "PowerOn"));
    CHECK(call("{\"id\":1,\"call\":\"devices.list\",\"args\":{\"device\":\"5\"}}") == 200);
    CHECK(strstr(s_sent, "\"commands\":[\"PowerOn\"]"));
    CHECK(call("{\"id\":1,\"call\":\"devices.list\",\"args\":{\"device\":\"9\"}}") == 404);
    CHECK(call("{\"id\":1,\"call\":\"devices.command\",\"args\":{\"deviceId\":\"5\",\"command\":\"PowerOn\",\"transport\":\"ip\"}}") == 200);
    CHECK(!cJSON_GetObjectItemCaseSensitive(s_last_req, "transport"));
    CHECK(call("{\"id\":1,\"call\":\"devices.command\",\"args\":{\"deviceId\":\"5\",\"command\":\"Level\",\"by\":-5}}") == 200);
    CHECK(cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(s_last_req, "by")) == -5);
    CHECK(call("{\"id\":1,\"call\":\"devices.command\",\"args\":{\"deviceId\":\"huge\",\"command\":\"x\"}}") == 413);
    CHECK(call("{\"id\":1,\"call\":\"bt.pair.start\",\"args\":{\"deviceId\":\"5\",\"enable\":false}}") == 200);
    CHECK(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(s_bt_in, "enable")));
    CHECK(call("{\"id\":1,\"call\":\"bt.pair.pin\",\"args\":{\"pin\":\"1234\"}}") == 409);
    CHECK(strstr(s_sent, "No PIN request is waiting"));
    cJSON_Delete(s_devices);
    s_devices = NULL;
}

static void test_devices_state(void) {
    app(true, "devices.read");
    CHECK(call("{\"id\":1,\"call\":\"devices.state\",\"args\":{\"deviceId\":\"5\"}}") == 200);
    CHECK(s_ds_had_arg && strcmp(s_ds_want, "5") == 0);
    CHECK(strstr(s_sent, "\"devices\":[{\"device\":\"5\",\"power\":\"on\"}]"));
    CHECK(call("{\"id\":1,\"call\":\"devices.state\",\"args\":{\"deviceId\":7}}") == 200);
    CHECK(s_ds_had_arg && strcmp(s_ds_want, "7") == 0);
    CHECK(call("{\"id\":1,\"call\":\"devices.state\"}") == 200);
    CHECK(!s_ds_had_arg);
    CHECK(call("{\"id\":1,\"call\":\"devices.state\",\"args\":{\"deviceId\":\"\"}}") == 400);
    CHECK(call("{\"id\":1,\"call\":\"devices.state\",\"args\":{\"deviceId\":[\"5\"]}}") == 400);
    app(true, "devices");
    CHECK(call("{\"id\":1,\"call\":\"devices.state\",\"args\":{\"deviceId\":\"5\"}}") == 403);
}

static void test_rf_own_slot(void) {
    app(true, "rf.sleep");
    CHECK(call("{\"id\":1,\"call\":\"rf.sleep\",\"args\":{\"slot\":5}}") == 200);
    const cJSON *slot = cJSON_GetObjectItemCaseSensitive(s_last_req, "slot");
    CHECK(cJSON_IsNumber(slot) && slot->valueint == 2);
}

static void test_mqtt(void) {
    /* the topics the Hub takes commands on, registered as hub_mqtt.c registers them */
    hub_mqtt_subscribe_own_topics(g_mqtt_base_topic, "homeassistant", NULL, NULL, NULL);
    app(true, "mqtt");
    CHECK(call("{\"id\":1,\"call\":\"mqtt.publish\",\"args\":{\"topic\":\"harmony/hub/remote_plugins/demo/score\",\"payload\":\"7\"}}") == 200);
    CHECK(strcmp(s_published, "harmony/hub/remote_plugins/demo/score=7") == 0);
    CHECK(call("{\"id\":1,\"call\":\"mqtt.publish\",\"args\":{\"topic\":\"harmony/hub/remote_plugins/other/x\"}}") == 403);
    CHECK(call("{\"id\":1,\"call\":\"mqtt.publish\",\"args\":{\"topic\":\"home/lamp\"}}") == 403);
    CHECK(call("{\"id\":1,\"call\":\"mqtt.publish\",\"args\":{\"topic\":\"home/#\"}}") == 403);
    app(true, "mqtt,mqtt.any");
    CHECK(call("{\"id\":1,\"call\":\"mqtt.publish\",\"args\":{\"topic\":\"home/lamp\",\"payload\":\"on\"}}") == 200);
    s_published[0] = '\0';
    CHECK(call("{\"id\":1,\"call\":\"mqtt.publish\",\"args\":{\"topic\":\"harmony/hub/cmd\",\"payload\":\"{}\"}}") == 403);
    CHECK(call("{\"id\":1,\"call\":\"mqtt.publish\",\"args\":{\"topic\":\"harmony/hub\"}}") == 403);
    /* outside the base, yet the Hub's: any IR code, and its discovery announcement */
    CHECK(call("{\"id\":1,\"call\":\"mqtt.publish\",\"args\":{\"topic\":\"harmony/ir/pronto\",\"payload\":\"0000 006D\"}}") == 403);
    CHECK(call("{\"id\":1,\"call\":\"mqtt.publish\",\"args\":{\"topic\":\"homeassistant/status\",\"payload\":\"online\"}}") == 403);
    CHECK(s_published[0] == '\0');
    /* another tree that only starts with the base's letters is not the Hub's */
    CHECK(call("{\"id\":1,\"call\":\"mqtt.publish\",\"args\":{\"topic\":\"harmony/hubx/a\"}}") == 200);
    CHECK(call("{\"id\":1,\"call\":\"mqtt.publish\",\"args\":{\"topic\":\"homeassistant/light/x/set\"}}") == 200);
}

static void test_rate_limit(void) {
    app(true, "");
    int ok = 0, limited = 0;
    for (int i = 0; i < GW_BURST + 3; i++) {
        int c = call("{\"id\":1,\"call\":\"hub.info\"}");
        if (c == 200) ok++;
        if (c == 429) limited++;
    }
    CHECK(ok == GW_BURST);
    CHECK(limited == 3);
    /* the limit counts before hub_rf is asked: an app that tries again while the radio is busy cannot
     * hold the gateway's thread for each try */
    app(true, "");
    memset(s_keys, 0, sizeof(s_keys));
    s_rf_busy = true;
    for (int i = 0; i < GW_BURST; i++) CHECK(call("{\"id\":1,\"call\":\"hub.info\"}") == 503);
    int asked = s_rf_asked;
    CHECK(call("{\"id\":1,\"call\":\"hub.info\"}") == 429);
    CHECK(s_rf_asked == asked);
    s_rf_busy = false;
}

static void test_storage(void) {
    app(true, "storage");
    CHECK(call("{\"id\":1,\"call\":\"storage.set\",\"args\":{\"key\":\"best\",\"value\":42}}") == 200);
    CHECK(call("{\"id\":1,\"call\":\"storage.get\",\"args\":{\"key\":\"best\"}}") == 200);
    CHECK(strstr(s_sent, "\"value\":42"));
    CHECK(call("{\"id\":1,\"call\":\"storage.get\",\"args\":{\"key\":\"none\"}}") == 200);
    CHECK(strstr(s_sent, "\"value\":null"));
    CHECK(call("{\"id\":1,\"call\":\"storage.delete\",\"args\":{\"key\":\"best\"}}") == 200);
    CHECK(call("{\"id\":1,\"call\":\"storage.get\"}") == 200);
    CHECK(strstr(s_sent, "\"values\":{}"));
    char big[GW_STORAGE_MAX + 200];
    char *pad = malloc(GW_STORAGE_MAX);
    memset(pad, 'y', GW_STORAGE_MAX - 1);
    pad[GW_STORAGE_MAX - 1] = '\0';
    snprintf(big, sizeof(big), "{\"id\":1,\"call\":\"storage.set\",\"args\":{\"key\":\"k\",\"value\":\"%s\"}}", pad);
    free(pad);
    memset(s_buckets, 0, sizeof(s_buckets));
    CHECK(call(big) == 413);
    CHECK(call("{\"id\":1,\"call\":\"storage.set\",\"args\":{\"key\":\"k\"}}") == 400);
    /* the app removed from that remote: its storage goes, another remote's stays */
    memset(s_buckets, 0, sizeof(s_buckets));
    CHECK(call("{\"id\":1,\"call\":\"storage.set\",\"args\":{\"key\":\"best\",\"value\":7}}") == 200);
    remote_plugin_gateway_storage_drop("unit3", "demo");
    CHECK(call("{\"id\":1,\"call\":\"storage.get\",\"args\":{\"key\":\"best\"}}") == 200 && strstr(s_sent, "\"value\":7"));
    remote_plugin_gateway_storage_drop("unit2", "demo");
    CHECK(call("{\"id\":1,\"call\":\"storage.get\",\"args\":{\"key\":\"best\"}}") == 200 && strstr(s_sent, "\"value\":null"));
}

static void test_events(void) {
    /* each event needs the permission that gates the same data as a call */
    app(true, "events");
    CHECK(call("{\"id\":1,\"call\":\"events.subscribe\",\"args\":{\"events\":[\"ir_received\"]}}") == 400);
    CHECK(call("{\"id\":1,\"call\":\"events.subscribe\",\"args\":{\"events\":[\"activity_state\"]}}") == 403);
    CHECK(call("{\"id\":1,\"call\":\"events.subscribe\",\"args\":{\"events\":[\"bt_status\"]}}") == 403);
    CHECK(call("{\"id\":1,\"call\":\"events.subscribe\",\"args\":{\"events\":[\"device_state\"]}}") == 403);
    CHECK(call("{\"id\":1,\"call\":\"events.subscribe\",\"args\":{\"events\":[\"sleep_timer\",\"rf_status\"]}}") == 200);
    app(true, "events,devices.read,bt");
    CHECK(call("{\"id\":1,\"call\":\"events.subscribe\",\"args\":{\"events\":[\"device_state\",\"bt_status\"]}}") == 200);
    CHECK(call("{\"id\":1,\"call\":\"events.subscribe\",\"args\":{\"events\":[\"activity_progress\"]}}") == 403);
    CHECK(call("{\"id\":1,\"call\":\"events.subscribe\",\"args\":{\"events\":[]}}") == 200);
    app(true, "events,activity.read");
    CHECK(call("{\"id\":1,\"call\":\"events.subscribe\",\"args\":{\"events\":[\"activity_state\"]}}") == 200);
    hub_event_t ev = { .type = HUB_EV_ACTIVITY_STATE, .seq = 1, .payload = cJSON_Parse("{\"activity\":\"7\"}") };
    s_started = true; /* no worker in the test: the sink only queues */
    event_sink(&ev, NULL);
    hub_event_t other = { .type = HUB_EV_BT_STATUS, .seq = 2, .payload = NULL };
    event_sink(&other, NULL);
    int slot = 0;
    char plugin[RF_PLUGIN_ID_MAX + 1], *msg = NULL;
    CHECK(next_event(&slot, plugin, &msg));
    CHECK(slot == 2 && strcmp(plugin, "demo") == 0 && msg && strstr(msg, "\"event\":\"activity_state\""));
    free(msg);
    msg = NULL;
    CHECK(!next_event(&slot, plugin, &msg)); /* bt_status: not subscribed */
    event_sink(&ev, NULL);
    remote_plugin_gateway_app_ended(2, "demo");
    CHECK(!next_event(&slot, plugin, &msg));
    cJSON_Delete(ev.payload);
    /* without the permission, no subscription */
    app(true, "");
    CHECK(call("{\"id\":1,\"call\":\"events.subscribe\",\"args\":{\"events\":[\"activity_state\"]}}") == 403);
}

/* The plugin "lamp" hears a question on its socket and replies as the Hub's main loop reads it */
static int s_lamp = -1;
static char s_asked[8192];

static cJSON *lamp_hears(void) {
    ssize_t n = recv(s_lamp, s_asked, sizeof(s_asked) - 1, MSG_DONTWAIT);
    s_asked[n > 0 ? n : 0] = '\0';
    return cJSON_Parse(s_asked);
}

static void lamp_replies(const cJSON *q, const char *answer) {
    static char msg[9000];
    snprintf(msg, sizeof(msg), "{\"id\":\"%s\",%s}", arg_str(q, "id"), answer);
    struct sockaddr_un to = { .sun_family = AF_UNIX };
    snprintf(to.sun_path, sizeof(to.sun_path), "%s/%s", HARMONY_PLUGINS_RUN_DIR, PLUGIN_IPC_SOCK_NAME);
    CHECK(sendto(s_lamp, msg, strlen(msg), 0, (struct sockaddr *)&to, sizeof(to)) == (ssize_t)strlen(msg));
    plugin_ipc_poll();
}

/* What the worker does with an answer that is there; false: none is */
static bool deliver(void) {
    int slot;
    char plugin[RF_PLUGIN_ID_MAX + 1];
    cJSON *ans = next_answer(&slot, plugin);
    if (!ans) return false;
    send_answer(slot, plugin, ans);
    cJSON_Delete(ans);
    return true;
}

static int call_lamp(const char *msg, const char *answer) {
    CHECK(call(msg) == -1 && !s_sent[0]); /* nothing to tell yet */
    cJSON *q = lamp_hears();
    CHECK(q != NULL);
    if (!q) return -1;
    lamp_replies(q, answer);
    cJSON_Delete(q);
    CHECK(deliver() && s_sent_slot == 2);
    cJSON *a = cJSON_Parse(s_sent);
    const cJSON *code = cJSON_GetObjectItemCaseSensitive(a, "code");
    int c = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(a, "ok")) ? 200 : cJSON_IsNumber(code) ? code->valueint : -1;
    cJSON_Delete(a);
    return c;
}

/* An app that may ask, and names lamp, quiet and other */
static void asking_app(void) {
    app(true, "plugin.call");
    cJSON_AddItemToObject(s_entry, "plugins", cJSON_Parse("[\"lamp\",\"quiet\",\"other\"]"));
}

#define PCALL(args) "{\"id\":5,\"call\":\"plugin.call\",\"args\":{" args "}}"
static const char ASK[] = PCALL("\"plugin\":\"lamp\",\"action\":\"zones\",\"params\":{\"at\":3},"
                                "\"command\":\"setup\",\"app\":\"admin\",\"slot\":5");

static void lamp_open(void) {
    struct sockaddr_un at = { .sun_family = AF_UNIX };
    snprintf(at.sun_path, sizeof(at.sun_path), "%s/lamp.sock", HARMONY_PLUGINS_RUN_DIR);
    unlink(at.sun_path);
    s_lamp = socket(AF_UNIX, SOCK_DGRAM, 0);
    CHECK(bind(s_lamp, (struct sockaddr *)&at, sizeof(at)) == 0);
}

static void test_plugin_call(void) {
    CHECK(plugin_ipc_init() == 0);
    lamp_open();

    /* who may ask whom; the plugin hears nothing of a refused one */
    app(true, "devices,activity");
    CHECK(call(ASK) == 403);
    CHECK(strstr(s_sent, "needs the permission plugin.call"));
    app(true, "plugin.call");
    CHECK(call(ASK) == 403);
    CHECK(strstr(s_sent, "does not name the plugin lamp"));
    asking_app();
    s_takes_apps = false;
    CHECK(call(ASK) == 403);
    CHECK(strstr(s_sent, "lamp takes no questions from apps"));
    s_takes_apps = true;
    CHECK(lamp_hears() == NULL);

    /* the app chooses its word and the params; who asks and what kind of datagram it is, the Hub says */
    CHECK(call_lamp(ASK, "\"ok\":true,\"data\":{\"zones\":[\"Attic\"]}") == 200);
    CHECK(strstr(s_sent, "\"id\":5") && strstr(s_sent, "\"result\":{\"zones\":[\"Attic\"]}"));
    cJSON *q = cJSON_Parse(s_asked);
    CHECK(q && strcmp(arg_str(q, "plugin_id"), "lamp") == 0 && strcmp(arg_str(q, "command"), "app") == 0);
    CHECK(q && strcmp(arg_str(q, "ask"), "zones") == 0 && strcmp(arg_str(q, "app"), "demo") == 0);
    CHECK(q && strcmp(arg_str(q, "request_id"), arg_str(q, "id")) == 0);
    CHECK(q && cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(q, "slot")) == 2);
    CHECK(q && cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(q, "params"), "at")) == 3);
    cJSON_Delete(q);

    /* a plugin finds "action" by its text in the whole datagram: never the app's word */
    CHECK(call_lamp(PCALL("\"plugin\":\"lamp\",\"action\":\"start_pair\",\"params\":{\"action\":\"start_pair\",\"command\":\"setup\"}"),
                    "\"ok\":true") == 200);
    CHECK(strncmp(strstr(s_asked, "\"action\"") ? strstr(s_asked, "\"action\"") : "", "\"action\":\"ask\"", 14) == 0);
    CHECK(strncmp(strstr(s_asked, "\"command\"") ? strstr(s_asked, "\"command\"") : "", "\"command\":\"app\"", 15) == 0);
    CHECK(strstr(s_sent, "\"result\":{}")); /* the reply had no data */

    CHECK(call_lamp(ASK, "\"ok\":false,\"reason\":\"no such zone\"") == 400);
    CHECK(strstr(s_sent, "no such zone"));

    /* what fits the plugin's datagram and not the radio */
    static char big[6000];
    int n = snprintf(big, sizeof(big), "\"ok\":true,\"data\":\"");
    memset(big + n, 'x', 5000);
    strcpy(big + n + 5000, "\"");
    CHECK(call_lamp(ASK, big) == 413);

    asking_app();
    CHECK(call(PCALL("\"plugin\":\"../lamp\",\"action\":\"x\"")) == 400);
    CHECK(call(PCALL("\"plugin\":\"lamp\"")) == 400);
    CHECK(call(PCALL("\"plugin\":\"lamp\",\"action\":\"\"")) == 400);
#define A63 "aaaaaaaaabaaaaaaaaabaaaaaaaaabaaaaaaaaabaaaaaaaaabaaaaaaaaabaaa"
    CHECK(sizeof(A63) == 64);
    CHECK(call(PCALL("\"plugin\":\"lamp\",\"action\":\"" A63 "a\"")) == 400);
    CHECK(call(PCALL("\"plugin\":\"other\",\"action\":\"x\"")) == 503);
    CHECK(lamp_hears() == NULL);
    CHECK(call_lamp(PCALL("\"plugin\":\"lamp\",\"action\":\"" A63 "\""), "\"ok\":true") == 200);

    /* the app ends with a question open: its reply goes to nobody, and the next app may ask */
    asking_app();
    CHECK(call(ASK) == -1);
    q = lamp_hears();
    remote_plugin_gateway_app_ended(2, "demo");
    lamp_replies(q, "\"ok\":true");
    cJSON_Delete(q);
    CHECK(!deliver());
    CHECK(call_lamp(ASK, "\"ok\":true") == 200);

    /* it runs, but its socket is gone: refused at once, and nothing stays open */
    CHECK(call(PCALL("\"plugin\":\"quiet\",\"action\":\"x\"")) == 503);
    CHECK(call_lamp(ASK, "\"ok\":true") == 200);
}

static int sent_to(int slot, const char *what, int within_ms) {
    for (int t = 0; t <= within_ms; t += 10) {
        pthread_mutex_lock(&s_out_lock);
        bool there = strstr(s_out[slot], what) != NULL;
        pthread_mutex_unlock(&s_out_lock);
        if (there) return 1;
        usleep(10000);
    }
    return 0;
}

/* With the worker: a plugin that takes its time holds up nobody else, and has its whole time
 * (PLUGIN_IPC_REPLY_MAX_MS, 2.6 s here: a sequence step gives up after 2 s) */
static void test_plugin_call_worker(void) {
    asking_app();
    memset(s_out, 0, sizeof(s_out));
    s_started = false; /* test_events() said it runs */
    uint64_t start = now_ms();
    CHECK(remote_plugin_gateway_message(2, "demo", ASK) == 0);
    CHECK(remote_plugin_gateway_message(4, "demo", ASK) == 0);
    CHECK(remote_plugin_gateway_message(3, "demo", "{\"id\":8,\"call\":\"hub.info\"}") == 0);
    CHECK(sent_to(3, "\"id\":8,\"ok\":true", 1000)); /* another remote's app */
    CHECK(remote_plugin_gateway_message(2, "demo", "{\"id\":9,\"call\":\"hub.info\"}") == 0);
    CHECK(sent_to(2, "\"id\":9,\"ok\":true", 1000)); /* and the one that asked */
    CHECK(remote_plugin_gateway_message(2, "demo", ASK) == 0);
    CHECK(sent_to(2, "\"code\":429", 1000)); /* one question at a time */
    cJSON *q2 = lamp_hears(), *q4 = lamp_hears();
    CHECK(q2 && q4 && cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(q2, "slot")) == 2);
    CHECK(lamp_hears() == NULL);
    while (now_ms() - start < 2200) {
        plugin_ipc_tick();
        usleep(20000);
    }
    CHECK(!s_out[4][0]);
    if (q2) lamp_replies(q2, "\"ok\":true,\"data\":[7]");
    CHECK(sent_to(2, "\"result\":[7]", 1000));
    usleep((useconds_t)(PLUGIN_IPC_REPLY_MAX_MS + 50 - 2200) * 1000);
    plugin_ipc_tick();
    CHECK(sent_to(4, "\"code\":504", 1000));
    cJSON_Delete(q2);
    cJSON_Delete(q4);

    close(s_lamp);
    plugin_ipc_shutdown();
    char path[128];
    snprintf(path, sizeof(path), "%s/lamp.sock", HARMONY_PLUGINS_RUN_DIR);
    unlink(path);
    rmdir(HARMONY_PLUGINS_RUN_DIR);
}

int main(void) {
    const char *tmp = getenv("TMPDIR");
    snprintf(g_storage_dir, sizeof(g_storage_dir), "%s/test_gw_%d", tmp && tmp[0] ? tmp : "/tmp", (int)getpid());
    mkdir(g_storage_dir, 0700);
    test_unknown_app();
    test_rf_busy();
    test_permissions();
    test_devices_and_bt();
    test_devices_state();
    test_rf_own_slot();
    test_mqtt();
    test_rate_limit();
    test_storage();
    test_events();
    test_plugin_call();
    test_plugin_call_worker(); /* last: the worker runs from here on */
    char cmd[200];
    snprintf(cmd, sizeof(cmd), "rm -rf %s", g_storage_dir);
    if (system(cmd) != 0) fprintf(stderr, "could not remove %s\n", g_storage_dir);
    cJSON_Delete(s_entry);
    cJSON_Delete(s_last_req);
    cJSON_Delete(s_bt_in);
    if (failures) {
        fprintf(stderr, "test_remote_plugin_gateway: %d failure(s)\n", failures);
        return 1;
    }
    printf("test_remote_plugin_gateway: all passed\n");
    return 0;
}
