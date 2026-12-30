/*
 * Unit tests for Now Playing v2 device_state extensions (docs/NOW_PLAYING_DESIGN.md 2 & 4).
 * Compiled with -DHARMONY_NOW_PLAYING_V2=1 (see tests/suite.d/18-device-state.sh).
 */
#ifndef HARMONY_NOW_PLAYING_V2
#define HARMONY_NOW_PLAYING_V2 1
#endif
#define TEST_HARNESS 1
#define TEST_DEVICE_STATE 1
#include <assert.h>
#include "../payload/source/device_state.c"

int g_log_level = LOG_LVL_DEFAULT;

/* ---- minimal stubs ---- */
static cJSON *s_root;
const cJSON *config_store_devices_acquire(cfg_snap_t **snap) { (void)snap; return s_root; }
void config_store_release(cfg_snap_t **snap) { (void)snap; }
void config_store_set_devices_listener(void (*fn)(void)) { (void)fn; }
void hub_events_emit(hub_event_type_t type, cJSON *payload) { (void)type; cJSON_Delete(payload); }
int net_ipv4_on_hub(uint32_t addr_be, int port) { (void)addr_be; (void)port; return 0; }
int plugin_mgr_device_plugin_id(const cJSON *dev, char *out, size_t out_len) {
    (void)dev;
    if (out && out_len) out[0] = '\0';
    return 0;
}
int plugin_mgr_is_safe_id(const char *id) { return id && id[0]; }
int ha_bridge_is_bridge(int fd, unsigned int gen) { (void)fd; (void)gen; return 1; }
int ha_bridge_have_instance(void) { return 0; }
unsigned int ws_client_gen(int fd) { (void)fd; return 0; }

static int s_fail;
#define CHECK(cond, ...) do { if (!(cond)) { printf("[-] FAIL: " __VA_ARGS__); printf("\n"); s_fail = 1; } \
                              else { printf("  ok  " __VA_ARGS__); printf("\n"); } } while (0)

static void load(const char *json, long long now) {
    cJSON_Delete(s_root);
    s_root = cJSON_Parse(json);
    assert(s_root != NULL);
    pthread_mutex_lock(&g_lock);
    ds_reload_locked(s_root, now);
    pthread_mutex_unlock(&g_lock);
}

static int report(const char *reporter, int sender, long long sess, long long seq,
                  const char *states_json, long long now, cJSON **ans_out) {
    char buf[4096];
    snprintf(buf, sizeof(buf), "{\"reporter\":\"%s\",\"session\":%lld,\"seq\":%lld,\"states\":%s}",
             reporter, sess, seq, states_json);
    cJSON *obj = cJSON_Parse(buf);
    assert(obj != NULL);
    ds_report_t *r = (ds_report_t *)calloc(1, sizeof(ds_report_t));
    char err[160] = "";
    int rc = ds_parse_report(obj, sender, r, err, sizeof(err));
    cJSON_Delete(obj);
    if (rc != 0) {
        ds_report_free(r);
        *ans_out = answer_error(err);
        return rc;
    }
    pthread_mutex_lock(&g_lock);
    rc = ds_report_locked(r, sender == DEVICE_STATE_SENDER_PLUGIN, now, ans_out);
    pthread_mutex_unlock(&g_lock);
    ds_report_free(r);
    return rc;
}

static cJSON *entry_of(const char *id, long long now) {
    pthread_mutex_lock(&g_lock);
    cJSON *arr = ds_entries_locked(id, now, 1764770000000LL);
    pthread_mutex_unlock(&g_lock);
    cJSON *item = arr && cJSON_GetArraySize(arr) > 0 ? cJSON_DetachItemFromArray(arr, 0) : NULL;
    cJSON_Delete(arr);
    return item;
}

static void test_media_fields_and_cover(void) {
    load("{\"devices\":["
         "{\"id\":\"sonos\",\"stateSource\":\"plugin\",\"plugin\":\"sonos-upnp\"},"
         "{\"id\":\"ha1\",\"type\":\"HomeAssistant\",\"stateSource\":\"ha\"}"
         "]}", 1000);

    cJSON *ans = NULL;
    int rc = report("sonos-upnp", DEVICE_STATE_SENDER_PLUGIN, 1, 1,
                    "[{\"device\":\"sonos\",\"available\":true,\"power\":\"on\","
                    "\"playing\":\"playing\",\"title\":\"Song A\",\"artist\":\"Artist A\","
                    "\"shuffle\":true,\"repeat\":\"all\","
                    "\"cover\":\"https://example.com/art.jpg?token=SECRET\","
                    "\"controls\":[\"Play\",\"Pause\",\"Pause\",\"UnknownFutureControl\",\"Mute\"]}]",
                    2000, &ans);
    CHECK(rc == 200 && cJSON_IsTrue(cJSON_GetObjectItem(ans, "ok")), "accepted report with new media fields");
    CHECK(cJSON_GetObjectItem(ans, "covers_dropped") == NULL, "valid cover leaves covers_dropped omitted");
    cJSON_Delete(ans);

    cJSON *e = entry_of("sonos", 2000);
    CHECK(cJSON_IsTrue(cJSON_GetObjectItem(e, "shuffle")), "shuffle emitted as true");
    CHECK(strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(e, "repeat")), "all") == 0, "repeat emitted as all");
    CHECK(cJSON_GetObjectItem(e, "cover") == NULL, "cover URL is NEVER emitted");
    CHECK(cJSON_IsNull(cJSON_GetObjectItem(e, "coverHash")), "coverHash null before hash set");
    cJSON *ctrls = cJSON_GetObjectItem(e, "controls");
    CHECK(cJSON_GetArraySize(ctrls) == 3, "unknown & duplicate controls ignored (Play, Pause, Mute)");
    cJSON_Delete(e);

    /* Set coverHash via PR 2 hook and confirm emit + clear on URL change */
    CHECK(device_state_set_cover_hash("sonos", "https://example.com/other.jpg", "0123456789abcdef") == -1,
          "set_cover_hash rejects mismatched URL");
    CHECK(device_state_set_cover_hash("sonos", "https://example.com/art.jpg?token=SECRET", "0123456789abcdef") == 0,
          "set_cover_hash stores valid 16-hex hash");
    e = entry_of("sonos", 2500);
    CHECK(strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(e, "coverHash")), "0123456789abcdef") == 0,
          "coverHash emitted once set");
    cJSON_Delete(e);

    /* Changing cover URL clears coverHash immediately */
    rc = report("sonos-upnp", DEVICE_STATE_SENDER_PLUGIN, 1, 2,
                "[{\"device\":\"sonos\",\"available\":true,\"power\":\"on\","
                "\"playing\":\"playing\",\"title\":\"Song B\","
                "\"cover\":\"https://example.com/art2.jpg\"}]",
                4000, &ans);
    CHECK(rc == 200, "second report accepted");
    cJSON_Delete(ans);
    e = entry_of("sonos", 4000);
    CHECK(cJSON_IsNull(cJSON_GetObjectItem(e, "coverHash")), "coverHash cleared when cover URL changes");
    cJSON_Delete(e);

    /* Bad cover URL drops only cover, never power/title, and reports covers_dropped */
    rc = report("sonos-upnp", DEVICE_STATE_SENDER_PLUGIN, 1, 3,
                "[{\"device\":\"sonos\",\"available\":true,\"power\":\"on\","
                "\"playing\":\"playing\",\"title\":\"Song C\","
                "\"cover\":\"file:///etc/passwd\"}]",
                6000, &ans);
    CHECK(rc == 200 && cJSON_GetObjectItem(ans, "accepted")->valueint == 1, "bad cover does not reject entry");
    cJSON *cd = cJSON_GetObjectItem(ans, "covers_dropped");
    CHECK(cJSON_IsArray(cd) && cJSON_GetArraySize(cd) == 1, "covers_dropped names device");
    cJSON_Delete(ans);
    e = entry_of("sonos", 6000);
    CHECK(strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(e, "title")), "Song C") == 0, "title kept despite bad cover");
    CHECK(cJSON_IsNull(cJSON_GetObjectItem(e, "coverHash")), "coverHash null on dropped cover");
    cJSON_Delete(e);

    /* Wrong types reject entry */
    rc = report("sonos-upnp", DEVICE_STATE_SENDER_PLUGIN, 1, 4,
                "[{\"device\":\"sonos\",\"available\":true,\"power\":\"on\",\"shuffle\":\"yes\"}]",
                8000, &ans);
    CHECK(cJSON_GetArraySize(cJSON_GetObjectItem(ans, "rejected")) == 1, "wrong shuffle type rejected");
    cJSON_Delete(ans);

    rc = report("sonos-upnp", DEVICE_STATE_SENDER_PLUGIN, 1, 5,
                "[{\"device\":\"sonos\",\"available\":true,\"power\":\"on\",\"repeat\":\"twice\"}]",
                10000, &ans);
    CHECK(cJSON_GetArraySize(cJSON_GetObjectItem(ans, "rejected")) == 1, "invalid repeat value rejected");
    cJSON_Delete(ans);

    rc = report("sonos-upnp", DEVICE_STATE_SENDER_PLUGIN, 1, 6,
                "[{\"device\":\"sonos\",\"available\":true,\"power\":\"on\",\"controls\":[123]}]",
                12000, &ans);
    CHECK(cJSON_GetArraySize(cJSON_GetObjectItem(ans, "rejected")) == 1, "non-string controls entry rejected");
    cJSON_Delete(ans);
}

static void test_media_ms_and_selection(void) {
    load("{\"devices\":["
         "{\"id\":\"a\",\"stateSource\":\"plugin\",\"plugin\":\"p1\"},"
         "{\"id\":\"b\",\"stateSource\":\"plugin\",\"plugin\":\"p2\"},"
         "{\"id\":\"c\",\"stateSource\":\"assumed\"}"
         "]}", 1000);

    cJSON *ans = NULL;
    /* a starts playing with title at t=2000 */
    report("p1", DEVICE_STATE_SENDER_PLUGIN, 1, 1,
           "[{\"device\":\"a\",\"available\":true,\"power\":\"on\",\"playing\":\"playing\",\"title\":\"A1\"}]",
           2000, &ans);
    cJSON_Delete(ans);
    /* b starts playing with title at t=4000 (newer media_ms) */
    report("p2", DEVICE_STATE_SENDER_PLUGIN, 1, 1,
           "[{\"device\":\"b\",\"available\":true,\"power\":\"on\",\"playing\":\"playing\",\"title\":\"B1\"}]",
           4000, &ans);
    cJSON_Delete(ans);

    const char *devs[] = { "a", "b", "c" };
    ds_np_sel_t sel;
    CHECK(device_state_select_now_playing(NULL, devs, 3, NULL, &sel) == 1 && strcmp(sel.device, "b") == 0,
          "newest media_ms wins tie between two playing titled devices");

    /* Heartbeat for a with identical track must NOT move a's media_ms */
    report("p1", DEVICE_STATE_SENDER_PLUGIN, 1, 2,
           "[{\"device\":\"a\",\"available\":true,\"power\":\"on\",\"playing\":\"playing\",\"title\":\"A1\",\"volume\":0.5}]",
           6000, &ans);
    cJSON_Delete(ans);
    CHECK(device_state_select_now_playing(NULL, devs, 3, NULL, &sel) == 1 && strcmp(sel.device, "b") == 0,
          "heartbeat/volume change does not bump media_ms");

    /* Null poll for a followed by same track must NOT move a's media_ms */
    report("p1", DEVICE_STATE_SENDER_PLUGIN, 1, 3,
           "[{\"device\":\"a\",\"available\":true,\"power\":\"on\",\"playing\":null,\"title\":null}]",
           8000, &ans);
    cJSON_Delete(ans);
    report("p1", DEVICE_STATE_SENDER_PLUGIN, 1, 4,
           "[{\"device\":\"a\",\"available\":true,\"power\":\"on\",\"playing\":\"playing\",\"title\":\"A1\"}]",
           10000, &ans);
    cJSON_Delete(ans);
    CHECK(device_state_select_now_playing(NULL, devs, 3, NULL, &sel) == 1 && strcmp(sel.device, "b") == 0,
          "null poll + identical restore does not bump media_ms");

    /* mediaDevice="none" disables selection */
    CHECK(device_state_select_now_playing("none", devs, 3, NULL, &sel) == 0,
          "mediaDevice='none' disables selection");

    /* Explicit mediaDevice selects only that device */
    CHECK(device_state_select_now_playing("a", devs, 3, NULL, &sel) == 1 && strcmp(sel.device, "a") == 0,
          "explicit mediaDevice selects a even though b is newer");
    CHECK(device_state_select_now_playing("c", devs, 3, NULL, &sel) == 0,
          "assumed device is never selected");

    /* Held session overlays null report without losing selection */
    report("p1", DEVICE_STATE_SENDER_PLUGIN, 1, 5,
           "[{\"device\":\"a\",\"available\":true,\"power\":\"on\",\"playing\":null,\"title\":null}]",
           12000, &ans);
    cJSON_Delete(ans);
    ds_np_hold_t hold;
    memset(&hold, 0, sizeof(hold));
    snprintf(hold.device, sizeof(hold.device), "a");
    hold.playing = DS_PLAY_PLAYING;
    hold.has_title = 1;
    CHECK(device_state_select_now_playing("a", devs, 3, &hold, &sel) == 1 && sel.from_hold == 1 &&
          strcmp(sel.device, "a") == 0,
          "held session keeps explicit mediaDevice selected over stored null");

    /* Playing beats paused */
    report("p2", DEVICE_STATE_SENDER_PLUGIN, 1, 2,
           "[{\"device\":\"b\",\"available\":true,\"power\":\"on\",\"playing\":\"paused\",\"title\":\"B1\"}]",
           14000, &ans);
    cJSON_Delete(ans);
    report("p1", DEVICE_STATE_SENDER_PLUGIN, 1, 6,
           "[{\"device\":\"a\",\"available\":true,\"power\":\"on\",\"playing\":\"playing\",\"title\":\"A1\"}]",
           16000, &ans);
    cJSON_Delete(ans);
    CHECK(device_state_select_now_playing(NULL, devs, 3, NULL, &sel) == 1 && strcmp(sel.device, "a") == 0,
          "playing beats paused");
}

int main(void) {
    test_media_fields_and_cover();
    test_media_ms_and_selection();
    cJSON_Delete(s_root);
    if (s_fail) return 1;
    printf("[+] test_device_state_np: all checks passed\n");
    return 0;
}
