/*
 * test_rf_keymap_sleep.c - The "sleep_timer" action of a remote key and of an activity's screen
 * button (issue #338): the press asks hub_daemon for POST /api/sleep-timer {"minutes": N}, the
 * holds and the release ask for nothing more, 0 cancels, no minutes is the remote's menu, a key bound to a device
 * command still sends that command, and a screen button bound to a device command is left to
 * get_remote_screen_button().
 *
 * Also what rf_receiver.c asks about the devices: the one VolumeUp reaches, whether its state is
 * reported, which devices the activity has and which are linked, also after hub_daemon saved the
 * files again.
 *
 * The map, the current activity and the configuration are private files: fopen() and stat() are
 * wrapped (-Wl,--wrap=fopen,--wrap=stat) and redirected for the paths rf_keymap.c reads. No key
 * channel listens on the test's socket path, so requests go out over http_post_local(), which the
 * test records.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include <stdbool.h>

#include "rf_keymap.h"

int g_log_level = 3; /* hub_log.h: every line, as rf_keymap.c logs with RF_LOG */

volatile bool g_running = true;
static uint64_t s_now_ms;
uint64_t get_monotonic_ms(void) { return s_now_ms; }
void mark_remote_slot_active(uint8_t slot) { (void)slot; }
bool is_companion_slot(uint8_t slot) { (void)slot; return false; }
/* a paired screen remote: the map stays cached until the test invalidates it */
bool rf_slot_keeps_pushed_map(uint8_t slot) { (void)slot; return true; }
bool is_smart_keyboard_slot(uint8_t slot) { (void)slot; return false; }
void rf_note_slot_family(uint8_t slot, remote_model_t family) { (void)slot; (void)family; }

static char s_dir[64];
static char s_map_path[128];
static char s_act_path[128];
static char s_sock_path[128];
static char s_devs_path[128];
static char s_acts_path[128];
static int s_devs_opened, s_acts_opened;

FILE *__real_fopen(const char *path, const char *mode);
FILE *__wrap_fopen(const char *path, const char *mode) {
    if (path && strcmp(path, "/data/harmony/remote_slot1_map.json") == 0) return __real_fopen(s_map_path, mode);
    if (path && (strcmp(path, "/tmp/current_activity") == 0 ||
                 strcmp(path, "/data/harmony/current_activity") == 0)) return __real_fopen(s_act_path, mode);
    if (path && strcmp(path, "/data/harmony/config/devices.json") == 0) {
        s_devs_opened++;
        return __real_fopen(s_devs_path, mode);
    }
    if (path && strcmp(path, "/data/harmony/config/activities.json") == 0) {
        s_acts_opened++;
        return __real_fopen(s_acts_path, mode);
    }
    if (path && strncmp(path, "/data/", 6) == 0) return NULL;
    return __real_fopen(path, mode);
}

static char s_sleep_body[128];
static int s_sleep_posts;
static int s_cmd_posts;   /* device commands (/api/ir-send); key events are not counted */

int __real_stat(const char *path, struct stat *st);
int __wrap_stat(const char *path, struct stat *st) {
    if (path && strcmp(path, "/data/harmony/config/devices.json") == 0) path = s_devs_path;
    if (path && strcmp(path, "/data/harmony/config/activities.json") == 0) path = s_acts_path;
    return __real_stat(path, st);
}

int http_post_local(int port, const char *path, const char *body) {
    (void)port;
    if (path && strcmp(path, "/api/sleep-timer") == 0) {
        snprintf(s_sleep_body, sizeof(s_sleep_body), "%s", body ? body : "");
        s_sleep_posts++;
    } else if (path && strcmp(path, "/api/ir-send") == 0) {
        s_cmd_posts++;
    }
    return 200;
}

static void write_file(const char *path, const char *text) {
    FILE *f = __real_fopen(path, "w");
    if (!f) { perror(path); exit(1); }
    fputs(text, f);
    fclose(f);
}

static int failures;

/* A screen button posts from a short-lived thread: wait for it */
static void wait_posts(int n) {
    for (int i = 0; i < 200 && __atomic_load_n(&s_sleep_posts, __ATOMIC_SEQ_CST) < n; i++) usleep(5000);
    usleep(20000);
}

static void reset_counts(void) {
    s_sleep_posts = s_cmd_posts = 0;
    s_sleep_body[0] = '\0';
}

static void expect(int ok, const char *what) {
    printf("[%s] %s (sleep posts=%d body=%s, command sends=%d)\n", ok ? "+" : "-", what,
           s_sleep_posts, s_sleep_body, s_cmd_posts);
    if (!ok) failures++;
}

/* As hub_daemon saves: a new file renamed over the old one */
static void save_file(const char *path, const char *text) {
    char tmp[160];
    snprintf(tmp, sizeof(tmp), "%s.new", path);
    write_file(tmp, text);
    if (rename(tmp, path) != 0) { perror(path); exit(1); }
}

static void use_map(const char *map) {
    write_file(s_map_path, map);
    write_file(s_act_path, "10\n");
    rf_keymap_invalidate_map(1);
}

static int s_open_app_calls;
static uint8_t s_open_app_slot;
static char s_open_app_id[32];
static void note_open_app(uint8_t slot, const char *app) {
    s_open_app_calls++;
    s_open_app_slot = slot;
    snprintf(s_open_app_id, sizeof(s_open_app_id), "%s", app);
}

static int s_open_page_calls;
static uint8_t s_open_page_slot;
static uint8_t s_open_page_id;
static void note_open_page(uint8_t slot, uint8_t page) {
    s_open_page_calls++;
    s_open_page_slot = slot;
    s_open_page_id = page;
}

int main(void) {
    printf("[*] test_rf_keymap_sleep\n");
    snprintf(s_dir, sizeof(s_dir), "/tmp/hng_keymap_sleep.XXXXXX");
    if (!mkdtemp(s_dir)) { perror("mkdtemp"); return 1; }
    snprintf(s_map_path, sizeof(s_map_path), "%s/map.json", s_dir);
    snprintf(s_act_path, sizeof(s_act_path), "%s/current_activity", s_dir);
    snprintf(s_sock_path, sizeof(s_sock_path), "%s/no_key_channel.sock", s_dir);
    snprintf(s_devs_path, sizeof(s_devs_path), "%s/devices.json", s_dir);
    snprintf(s_acts_path, sizeof(s_acts_path), "%s/activities.json", s_dir);
    g_rf_key_sock_path = s_sock_path;

    use_map("{\"activities\":{\"10\":{"
            "\"Red\":{\"action\":\"sleep_timer\",\"minutes\":30},"
            "\"Green\":{\"action\":\"sleep_timer\"},"
            "\"Blue\":{\"action\":\"sleep_timer\",\"minutes\":0},"
            "\"Menu\":{\"action\":\"sleep_timer\",\"minutes\":\"45\"},"
            "\"Record\":{\"action\":\"sleep_timer\",\"minutes\":30.5},"
            "\"Info\":{\"action\":\"sleep_timer\",\"minutes\":null},"
            "\"Guide\":{\"action\":\"sleep_timer\",\"minutes\":\"abc\"},"
            "\"Exit\":{\"action\":\"sleep_timer\",\"minutes\":500},"
            "\"Back\":{\"action\":\"sleep_timer\",\"minutes\":\"30.0\"},"
            "\"Yellow\":{\"type\":\"command\",\"action\":\"device_cmd\",\"deviceId\":\"1\",\"command\":\"Up\"},"
            "\"screen_buttons\":["
            "{\"label\":\"Sleep 60\",\"icon\":\"footermenu_sleeptimer.png\",\"action\":\"sleep_timer\",\"minutes\":60},"
            "{\"label\":\"TV\",\"deviceId\":\"1\",\"command\":\"LiveTV\"},"
            "{\"label\":\"Sleep Timer\",\"action\":\"sleep_timer\"},"
            "{\"label\":\"Sleep bad\",\"action\":\"sleep_timer\",\"minutes\":null}"
            "]}}}");

    reset_counts();
    dispatch_remote_button(1, "Red", "press", NULL);
    expect(s_sleep_posts == 1 && strcmp(s_sleep_body, "{\"minutes\":30}") == 0, "a key bound to 30 minutes starts it on the press");
    reset_counts();
    dispatch_remote_button(1, "Red", "hold", NULL);
    dispatch_remote_button(1, "Red", "release", NULL);
    expect(s_sleep_posts == 0 && s_cmd_posts == 0, "its holds and its release ask for nothing more");

    reset_counts();
    dispatch_remote_button(1, "Green", "press", NULL);
    expect(s_sleep_posts == 0 && s_cmd_posts == 0, "without minutes the key is the remote's menu: nothing on the Hub");
    reset_counts();
    dispatch_remote_button(1, "Blue", "press", NULL);
    expect(s_sleep_posts == 1 && strcmp(s_sleep_body, "{\"minutes\":0}") == 0, "minutes 0 cancel");

    reset_counts();
    dispatch_remote_button(1, "Menu", "press", NULL);
    expect(s_sleep_posts == 1 && strcmp(s_sleep_body, "{\"minutes\":45}") == 0, "minutes as a string \"45\" start 45, as the HTTP API takes them");
    reset_counts();
    dispatch_remote_button(1, "Record", "press", NULL);
    expect(s_sleep_posts == 0, "30.5, which the HTTP API refuses (400): the menu, not 30 and not a cancel");
    reset_counts();
    dispatch_remote_button(1, "Info", "press", NULL);
    dispatch_remote_button(1, "Guide", "press", NULL);
    dispatch_remote_button(1, "Exit", "press", NULL);
    dispatch_remote_button(1, "Back", "press", NULL);
    expect(s_sleep_posts == 0, "minutes null, \"abc\", 500 or \"30.0\" (all refused by the HTTP API): the menu, never a cancel");

    reset_counts();
    dispatch_remote_button(1, "Yellow", "press", NULL);
    expect(s_sleep_posts == 0 && s_cmd_posts == 1, "a device command key still sends its command");

    reset_counts();
    bool handled = rf_keymap_screen_button_action(1, "10", 0);
    wait_posts(1);
    expect(handled && s_sleep_posts == 1 && strcmp(s_sleep_body, "{\"minutes\":60}") == 0, "a screen button bound to 60 minutes starts it");
    reset_counts();
    handled = rf_keymap_screen_button_action(1, "10", 1);
    wait_posts(1);
    expect(!handled && s_sleep_posts == 0, "a device command screen button is not an action");
    char dev[64], cmd[64];
    expect(get_remote_screen_button(1, "10", 1, dev, sizeof(dev), cmd, sizeof(cmd)) &&
           strcmp(dev, "1") == 0 && strcmp(cmd, "LiveTV") == 0, "and get_remote_screen_button() still finds its command");
    reset_counts();
    handled = rf_keymap_screen_button_action(1, "10", 2);
    wait_posts(1);
    expect(handled && s_sleep_posts == 0, "a menu screen button pressed on an older remote: handled, nothing sent");
    reset_counts();
    handled = rf_keymap_screen_button_action(1, "10", 3);
    wait_posts(1);
    expect(handled && s_sleep_posts == 0, "a screen button with minutes null is the menu: nothing sent, no cancel");
    reset_counts();
    handled = rf_keymap_screen_button_action(1, "10", 7);
    expect(!handled && s_sleep_posts == 0, "a button index the map does not have");
    handled = rf_keymap_screen_button_action(1, "99", 0);
    expect(!handled && s_sleep_posts == 0, "an activity the map does not have");

    /* a key bound to open an app: its remote opens it, once a press */
    use_map("{\"activities\":{\"10\":{"
            "\"Red\":{\"action\":\"open_app\",\"app\":\"weather\"},"
            "\"Green\":{\"action\":\"open_app\",\"app\":\"Bad/Id\"},"
            "\"Blue\":{\"action\":\"open_app\"},"
            "\"Menu\":{\"type\":\"open_app\",\"app\":\"roon\"}},"
            "\"-1\":{\"Info\":{\"action\":\"open_app\",\"app\":\"lyrion\"}}}}");
    reset_counts();
    dispatch_remote_button(1, "Red", "press", NULL);
    expect(s_open_app_calls == 0, "no callback set: nothing happens");
    rf_keymap_on_open_app(note_open_app);
    dispatch_remote_button(1, "Red", "press", NULL);
    dispatch_remote_button(1, "Red", "hold", NULL);
    dispatch_remote_button(1, "Red", "release", NULL);
    wait_posts(1);
    expect(s_open_app_calls == 1 && s_open_app_slot == 1 && strcmp(s_open_app_id, "weather") == 0,
           "a key opens its app once, not again while it is held");
    expect(s_cmd_posts == 0 && s_sleep_posts == 0, "and sends no command");
    dispatch_remote_button(1, "Red", "release", NULL);
    expect(s_open_app_calls == 1, "a release whose press was lost opens nothing");
    dispatch_remote_button(1, "Menu", "press", NULL);
    expect(s_open_app_calls == 2 && strcmp(s_open_app_id, "roon") == 0, "the action named by its type");
    dispatch_remote_button(1, "Info", "press", NULL);
    expect(s_open_app_calls == 3 && strcmp(s_open_app_id, "lyrion") == 0, "a key of Off, in an activity that does not bind it");
    write_file(s_act_path, "-1\n");
    dispatch_remote_button(1, "Info", "press", NULL);
    expect(s_open_app_calls == 4 && strcmp(s_open_app_id, "lyrion") == 0, "and with everything off");
    write_file(s_act_path, "10\n");
    dispatch_remote_button(1, "Green", "press", NULL);
    dispatch_remote_button(1, "Blue", "press", NULL);
    expect(s_open_app_calls == 4, "an invalid or missing app id opens nothing");
    rf_key_result_t pressed;
    rf_api_reason_t reason = rf_keymap_api_key(1, "Red", "tap", &pressed);
    expect(reason == RF_API_UNBOUND && s_open_app_calls == 4, "a client's press opens nothing on the remote and says so");
    use_map("{\"activities\":{\"10\":{"
            "\"Red\":{\"action\":\"open_app\",\"app\":\"weather\","
            "\"longPress\":{\"action\":\"open_app\",\"app\":\"roon\"},"
            "\"doublePress\":{\"action\":\"open_app\",\"app\":\"lyrion\"}},"
            "\"Green\":{\"action\":\"open_app\",\"app\":\"weather\"}}},"
            "\"layers\":{\"10\":{\"Green\":{\"action\":\"open_app\",\"app\":\"doom\"}}}}");
    s_open_app_calls = 0;
    s_now_ms = 100000;
    dispatch_remote_button(1, "Red", "press", NULL);
    s_now_ms += 600;
    rf_keymap_tick_disambig();
    expect(s_open_app_calls == 1 && strcmp(s_open_app_id, "roon") == 0, "a long press opens its own app");
    dispatch_remote_button(1, "Red", "release", NULL);
    s_now_ms += 1000;
    rf_keymap_tick_disambig();
    expect(s_open_app_calls == 1, "once, and not the short press's too");
    for (int i = 0; i < 2; i++) {
        dispatch_remote_button(1, "Red", "press", NULL);
        s_now_ms += 60;
        dispatch_remote_button(1, "Red", "release", NULL);
        s_now_ms += 60;
    }
    s_now_ms += 1000;
    rf_keymap_tick_disambig();
    expect(s_open_app_calls == 2 && strcmp(s_open_app_id, "lyrion") == 0, "a double press too");
    dispatch_remote_button(1, "Red", "press", NULL);
    s_now_ms += 60;
    dispatch_remote_button(1, "Red", "release", NULL);
    s_now_ms += 1000;
    rf_keymap_tick_disambig();
    expect(s_open_app_calls == 3 && strcmp(s_open_app_id, "weather") == 0, "and the short press of such a key");
    expect(rf_keymap_layer_set(1, 1, NULL) == RF_API_OK, "a key layer on");
    dispatch_remote_button(1, "Green", "press", NULL);
    expect(s_open_app_calls == 4 && strcmp(s_open_app_id, "doom") == 0, "its key opens the layer's app");
    rf_keymap_layer_set(1, 0, NULL);
    dispatch_remote_button(1, "Green", "release", NULL);
    s_now_ms = 0;

    /* the device whose state the remote shows (rf_receiver.c) */
    char vol[64];
    expect(!rf_keymap_volume_device(1, "10", vol, sizeof(vol)) && !vol[0], "VolumeUp not bound: no volume device");
    use_map("{\"activities\":{\"10\":{\"VolumeUp\":{\"deviceId\":\"4\",\"command\":\"VolumeUp\"}},"
            "\"11\":{\"VolumeUp\":{\"action\":\"sleep_timer\",\"minutes\":5}},"
            "\"12\":{\"Red\":{\"deviceId\":\"4\",\"command\":\"Red\"}},"
            "\"13\":{\"VolumeUp\":{\"action\":\"activity_start\",\"deviceId\":\"4\",\"command\":\"VolumeUp\"}},"
            "\"-1\":{\"VolumeUp\":{\"action\":\"device_cmd\",\"deviceId\":\"7\",\"command\":\"VolumeUp\"}}},"
            "\"layers\":{\"10\":{\"VolumeUp\":{\"deviceId\":\"6\",\"command\":\"VolumeUp\"}}}}");
    expect(rf_keymap_volume_device(1, "10", vol, sizeof(vol)) && strcmp(vol, "4") == 0, "the volume device is the activity's own binding");
    expect(!rf_keymap_volume_device(1, "11", vol, sizeof(vol)), "VolumeUp bound to something else than a device command: none");
    expect(rf_keymap_volume_device(1, "12", vol, sizeof(vol)) && strcmp(vol, "7") == 0, "an activity without the key: the fallback's");
    expect(!rf_keymap_volume_device(1, "13", vol, sizeof(vol)), "another action that names a device: none");
    expect(rf_keymap_layer_set(1, 1, NULL) == RF_API_OK && rf_keymap_volume_device(1, "10", vol, sizeof(vol)) && strcmp(vol, "6") == 0,
           "the key layer comes first");
    expect(rf_keymap_layer_set(1, 0, NULL) == RF_API_OK && rf_keymap_volume_device(1, "10", vol, sizeof(vol)) && strcmp(vol, "4") == 0,
           "and with the layer off the activity's own binding is back");

    /* open_page on hard keys: activity, layer, Off, long/double press, unknown page, client API */
    use_map("{\"activities\":{\"10\":{"
            "\"Red\":{\"action\":\"open_page\",\"page\":\"favorites\"},"
            "\"Green\":{\"action\":\"open_page\",\"page\":\"unknown\"},"
            "\"Blue\":{\"action\":\"open_page\",\"page\":\"numpad\","
            "\"longPress\":{\"action\":\"open_page\",\"page\":\"menu\"},"
            "\"doublePress\":{\"action\":\"open_page\",\"page\":\"devices\"}},"
            "\"Menu\":{\"type\":\"open_page\",\"page\":\"activities\"}},"
            "\"-1\":{\"Info\":{\"action\":\"open_page\",\"page\":\"devices\"}}},"
            "\"layers\":{\"10\":{\"Red\":{\"action\":\"open_page\",\"page\":\"menu\"}}}}");
    s_open_page_calls = 0;
    s_open_page_slot = 0;
    s_open_page_id = 0xFF;
    reset_counts();
    dispatch_remote_button(1, "Red", "press", NULL);
    expect(s_open_page_calls == 0, "open_page with no callback set: nothing happens");
    rf_keymap_on_open_page(note_open_page);
    dispatch_remote_button(1, "Red", "press", NULL);
    dispatch_remote_button(1, "Red", "hold", NULL);
    dispatch_remote_button(1, "Red", "release", NULL);
    expect(s_open_page_calls == 1 && s_open_page_slot == 1 && s_open_page_id == RF_PAGE_FAVORITES && s_cmd_posts == 0,
           "open_page fires once on press and sends no command");
    dispatch_remote_button(1, "Green", "press", NULL);
    expect(s_open_page_calls == 1, "unknown page sends no request");
    dispatch_remote_button(1, "Menu", "press", NULL);
    expect(s_open_page_calls == 2 && s_open_page_id == RF_PAGE_ACTIVITIES, "open_page named by type works");
    dispatch_remote_button(1, "Info", "press", NULL);
    expect(s_open_page_calls == 3 && s_open_page_id == RF_PAGE_DEVICES, "open_page from Off works in an activity");
    write_file(s_act_path, "-1\n");
    dispatch_remote_button(1, "Info", "press", NULL);
    expect(s_open_page_calls == 4 && s_open_page_id == RF_PAGE_DEVICES, "open_page works while Off");
    write_file(s_act_path, "10\n");
    expect(rf_keymap_layer_set(1, 1, NULL) == RF_API_OK, "layer on for open_page");
    dispatch_remote_button(1, "Red", "press", NULL);
    expect(s_open_page_calls == 5 && s_open_page_id == RF_PAGE_MENU, "open_page works in a key layer");
    rf_keymap_layer_set(1, 0, NULL);
    dispatch_remote_button(1, "Red", "release", NULL);
    reason = rf_keymap_api_key(1, "Red", "press", &pressed);
    expect(reason == RF_API_UNBOUND && s_open_page_calls == 5, "a client's API press opens no page and returns unbound");
    /* long/double press */
    s_now_ms = 1000;
    dispatch_remote_button(1, "Blue", "press", NULL);
    s_now_ms += 600;
    rf_keymap_tick_disambig();
    expect(s_open_page_calls == 6 && s_open_page_id == RF_PAGE_MENU, "open_page long press works");
    dispatch_remote_button(1, "Blue", "release", NULL);
    s_now_ms += 1000;
    rf_keymap_tick_disambig();
    expect(s_open_page_calls == 6, "long press did not also fire short press");
    for (int i = 0; i < 2; i++) {
        dispatch_remote_button(1, "Blue", "press", NULL);
        s_now_ms += 60;
        dispatch_remote_button(1, "Blue", "release", NULL);
        s_now_ms += 60;
    }
    s_now_ms += 1000;
    rf_keymap_tick_disambig();
    expect(s_open_page_calls == 7 && s_open_page_id == RF_PAGE_DEVICES, "open_page double press works");
    dispatch_remote_button(1, "Blue", "press", NULL);
    s_now_ms += 60;
    dispatch_remote_button(1, "Blue", "release", NULL);
    s_now_ms += 1000;
    rf_keymap_tick_disambig();
    expect(s_open_page_calls == 8 && s_open_page_id == RF_PAGE_NUMPAD, "open_page short press works on multi-press key");
    s_now_ms = 0;

    /* A touch key bound only in a layer: with the layer off the remote is told to run the key's default */
    use_map("{\"activities\":{\"10\":{\"Home\":{},\"Red\":{\"action\":\"open_page\",\"page\":\"menu\"}}},"
            "\"layers\":{\"10\":{\"Star\":{\"action\":\"open_page\",\"page\":\"numpad\"}}}}");
    s_open_page_calls = 0;
    dispatch_remote_button(1, "Star", "press", NULL);
    dispatch_remote_button(1, "Star", "release", NULL);
    expect(s_open_page_calls == 1 && s_open_page_id == RF_PAGE_STAR_DEFAULT, "layer off: Star runs its default, once");
    dispatch_remote_button(1, "Home", "press", NULL);
    dispatch_remote_button(1, "Home", "release", NULL);
    dispatch_remote_button(1, "Green", "press", NULL);
    dispatch_remote_button(1, "Green", "release", NULL);
    expect(s_open_page_calls == 1, "a touch key bound to {} and another key without a binding do nothing");
    expect(rf_keymap_layer_set(1, 1, NULL) == RF_API_OK, "layer on for Star");
    dispatch_remote_button(1, "Star", "press", NULL);
    dispatch_remote_button(1, "Star", "release", NULL);
    expect(s_open_page_calls == 2 && s_open_page_id == RF_PAGE_NUMPAD, "layer on: Star runs the layer's binding");
    rf_keymap_layer_set(1, 0, NULL);

    /* activity screen buttons with open_app (#1380) */
    use_map("{\"activities\":{\"10\":{\"screen_buttons\":["
            "{\"label\":\"Sonos\",\"action\":\"open_app\",\"app\":\"sonos\"},"
            "{\"label\":\"Bad\",\"action\":\"open_app\",\"app\":\"Bad/Id\",\"deviceId\":\"1\",\"command\":\"Mute\"},"
            "{\"label\":\"Missing\",\"action\":\"open_app\",\"deviceId\":\"1\",\"command\":\"Mute\"},"
            "{\"label\":\"Type\",\"type\":\"open_app\",\"app\":\"roon\"}"
            "],\"favorites\":[{\"label\":\"FavApp\",\"action\":\"open_app\",\"app\":\"weather\"}]}}}");
    s_open_app_calls = 0;
    s_open_app_slot = 0;
    s_open_app_id[0] = '\0';
    reset_counts();
    expect(rf_keymap_screen_button_action(1, "10", 0) && s_open_app_calls == 1 &&
           s_open_app_slot == 1 && strcmp(s_open_app_id, "sonos") == 0,
           "activity screen button open_app opens the app on the tapped remote");
    expect(rf_keymap_screen_button_action(1, "10", 1) && s_open_app_calls == 1 && s_cmd_posts == 0,
           "invalid open_app on screen button is handled and never runs an AV command");
    expect(rf_keymap_screen_button_action(1, "10", 2) && s_open_app_calls == 1 && s_cmd_posts == 0,
           "missing app id on screen button is handled and never runs an AV command");
    expect(rf_keymap_screen_button_action(1, "10", 3) && s_open_app_calls == 2 &&
           strcmp(s_open_app_id, "roon") == 0,
           "open_app named by type also works on screen button");
    expect(!rf_keymap_favorite_button_action(1, "10", 0) && s_open_app_calls == 2,
           "favorites do not run open_app");

    /* press + hold + release via the keymap worker opens once and never repeats on hold */
    s_open_app_calls = 0;
    reset_counts();
    pthread_t th;
    g_running = true;
    expect(pthread_create(&th, NULL, dispatch_worker, NULL) == 0, "start dispatch_worker");
    enqueue_remote_screen_button(1, "10", 0, 0, "press");
    usleep(20000);
    enqueue_remote_screen_button(1, "10", 0, 0, "hold");
    usleep(20000);
    enqueue_remote_screen_button(1, "10", 0, 0, "hold");
    usleep(20000);
    enqueue_remote_screen_button(1, "10", 0, 0, "release");
    for (int i = 0; i < 100 && s_open_app_calls < 1; i++) usleep(5000);
    usleep(30000);
    expect(s_open_app_calls == 1 && strcmp(s_open_app_id, "sonos") == 0 && s_cmd_posts == 0,
           "holding an open_app screen button opens the app once and does not repeat");
    /* favorite open_app through worker does nothing */
    enqueue_remote_screen_button(1, "10", 0, 1, "tap");
    usleep(30000);
    expect(s_open_app_calls == 1 && s_cmd_posts == 0,
           "favorite tap with open_app opens nothing via worker");
    g_running = false;
    pthread_detach(th);

    /* and what decides when another device of the activity takes its place */
    expect(!rf_device_reports_state("4") && !rf_activity_has_device("10", "4"), "no configuration: no reported state, no devices");
    write_file(s_devs_path, "{\"devices\":[{\"id\":\"4\"},{\"id\":\"1\",\"stateSource\":\"plugin\",\"plugin\":\"soundbar\"},{\"id\":\"30\",\"stateSource\":\"ha\"},"
                            "{\"id\":\"7\",\"stateSource\":\"bt_link\"},{\"id\":\"8\",\"stateSource\":\"probe\"},{\"id\":\"9\",\"stateSource\":5},"
                            "{\"id\":\"5\",\"stateSource\":\"plugin\"},{\"id\":\"6\",\"stateSource\":\"plugin\",\"plugin\":\"\"}]}");
    write_file(s_acts_path, "{\"activities\":[{\"id\":\"10\",\"deviceIds\":[\"4\",1]},{\"id\":11,\"deviceIds\":[\"30\"]},{\"id\":\"12\"}]}");
    expect(rf_device_reports_state("1") && rf_device_reports_state("30"), "stateSource plugin and ha: reported");
    expect(!rf_device_reports_state("4") && !rf_device_reports_state("7") && !rf_device_reports_state("8") &&
           !rf_device_reports_state("9") && !rf_device_reports_state("3"), "none, bt_link, probe, not a text, an unknown device: not reported");
    expect(!rf_device_reports_state("5") && !rf_device_reports_state("6"), "stateSource plugin without a plugin, or with an empty one: not reported, as in hub_daemon");
    expect(rf_activity_has_device("10", "4") && rf_activity_has_device("10", "1") && rf_activity_has_device("11", "30"),
           "the activity's devices, ids as text or number");
    expect(!rf_activity_has_device("10", "30") && !rf_activity_has_device("12", "4") && !rf_activity_has_device("13", "4"),
           "another activity's device, an activity without devices, an unknown one: no");

    save_file(s_devs_path, "{\"devices\":[{\"id\":\"4\",\"stateSource\":\"ha\"},{\"id\":\"1\"}]}");
    save_file(s_acts_path, "{\"activities\":[{\"id\":\"10\",\"deviceIds\":[\"4\",\"30\"]}]}");
    expect(rf_device_reports_state("4") && !rf_device_reports_state("1"), "the devices saved again: read again");
    expect(rf_activity_has_device("10", "30") && !rf_activity_has_device("10", "1"), "the activities saved again: read again, without a push");
    unlink(s_acts_path);
    expect(rf_activity_has_device("10", "30"), "the file is gone: the last one read stays");

    save_file(s_devs_path, "{\"devices\":[{\"id\":\"4\",\"linkedDevices\":[\"1\",30]},{\"id\":\"1\",\"linkedDevices\":[\"4\",\"9\"]},{\"id\":\"30\"},"
                           "{\"id\":\"9\"},{\"id\":\"7\",\"linkedDevices\":\"4\"},{\"id\":\"40\",\"linkedDevices\":[]}]}");
    expect(rf_devices_linked("4", "1") && rf_devices_linked("1", "4"), "linked devices, both ways");
    expect(rf_devices_linked("4", "30") && rf_devices_linked("30", "4"), "a link that only one of them names, its id a number: counts both ways");
    expect(!rf_devices_linked("4", "9") && !rf_devices_linked("30", "1"), "4 to 1 and 1 to 9 do not link 4 and 9");
    expect(!rf_devices_linked("4", "7") && !rf_devices_linked("4", "40") && !rf_devices_linked("4", "3") && !rf_devices_linked("4", "4"),
           "not a list, no links, an unknown device, the device itself: not linked");

    /* rf_receiver.c asks several times a second */
    save_file(s_acts_path, "{\"activities\":[{\"id\":\"10\",\"deviceIds\":[\"4\"]}]}");
    rf_keymap_read_config();
    s_devs_opened = s_acts_opened = 0;
    for (int i = 0; i < 25; i++) rf_keymap_read_config();
    expect(rf_devices_linked("4", "1") && rf_activity_has_device("10", "4") && s_devs_opened == 0 && s_acts_opened == 0,
           "files that did not change are not opened again");
    save_file(s_devs_path, "{\"devices\":[");
    save_file(s_acts_path, "not json");
    for (int i = 0; i < 25; i++) rf_keymap_read_config();
    expect(!rf_devices_linked("4", "1") && !rf_activity_has_device("10", "4") && s_devs_opened == 1 && s_acts_opened == 1,
           "files that are not JSON are opened once");
    save_file(s_devs_path, "{\"devices\":[{\"id\":\"4\",\"linkedDevices\":[\"1\"]}]}");
    save_file(s_acts_path, "{\"activities\":[{\"id\":\"10\",\"deviceIds\":[\"4\"]}]}");
    expect(rf_devices_linked("4", "1") && rf_activity_has_device("10", "4"), "saved whole: read at once");
    save_file(s_acts_path, "not json");
    expect(!rf_activity_has_device("10", "4"), "not JSON again");
    s_acts_opened = 0;
    s_now_ms += 1999;
    rf_keymap_read_config();
    expect(s_acts_opened == 0, "the same file is not tried again within two seconds");
    s_now_ms += 1;
    for (int i = 0; i < 25; i++) rf_keymap_read_config();
    expect(s_acts_opened == 1, "after them it is, once: a lack of memory passes");

    unlink(s_devs_path);
    unlink(s_acts_path);
    unlink(s_map_path);
    unlink(s_act_path);
    rmdir(s_dir);
    if (failures) {
        printf("[-] test_rf_keymap_sleep: %d failure(s)\n", failures);
        return 1;
    }
    printf("[+] test_rf_keymap_sleep: all passed\n");
    return 0;
}
