/* Infrared from a screen remote, hub_rf's side (rf_ir_push.c): RF_MSG_IR_PLAY names a code by its
 * index in the IR config the remote holds. The real sources; the blob transfer and the radio are
 * replaced, so the test keeps what each slot holds and looks up what an index means there.
 *
 *   - Two remotes, one asleep during the push of a changed command list: the index of the new
 *     list was sent with the old config version, and the remote sent another command. The remote
 *     with the current list is asked now, and the other one when it is named: no_remote.
 *   - One remote: the same while the new config was on its way to it.
 *   - A press goes out, the list changes, the release: it goes to the same remote with the index
 *     of the press (the remote repeats the code until then, 60 s at most).
 *   - A push that changes no command leaves the remote that missed it usable.
 *   - The activities read for a config stay in memory while they are read: another push or
 *     POST /api/rf/push-config, which drops them, waits.
 */
#undef main
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <pthread.h>
#include "rf_state.h"
#include "rf_spi.h"
#include "rf_blob.h"
#include "rf_ir_push.h"
#include "rf_keymap.h"
#include "hw_action.h"
#include "ir_remote_config.h"

static int s_failures;
#define CHECK(cond, ...) do { \
    bool ok_ = (cond); \
    if (!ok_) s_failures++; \
    printf(ok_ ? "  [ok] " : "  [FAIL] "); \
    printf(__VA_ARGS__); \
    printf("\n"); \
} while (0)

/* what each slot holds, and the last RF_MSG_IR_PLAY */
static uint8_t *s_held[MAX_PAIRED_REMOTES + 1];
static size_t s_held_len[MAX_PAIRED_REMOTES + 1];
static uint8_t s_play[5];
static int s_play_slot;
static void (*s_during_send)(void);
static rf_blob_result_t s_proto_result = RF_BLOB_SENT;
static int s_cfg_sends;

rf_blob_result_t __wrap_rf_blob_send_buf(const uint8_t *data, size_t len, uint8_t slot, uint8_t kind, uint8_t format,
                                         const char *label, uint8_t *status, char *err, size_t err_sz) {
    (void)format; (void)label; (void)status; (void)err; (void)err_sz;
    if (kind == RF_BLOB_KIND_IR_PROTOCOLS) return s_proto_result;
    if (kind != RF_BLOB_KIND_IR_CONFIG) return RF_BLOB_SENT;
    s_cfg_sends++;
    if (s_during_send) s_during_send();
    free(s_held[slot]);
    s_held[slot] = malloc(len);
    memcpy(s_held[slot], data, len);
    s_held_len[slot] = len;
    return RF_BLOB_SENT;
}

int __wrap_rf_send_frame_acked(rf_frame_t *f, int timeout_ms) {
    (void)timeout_ms;
    memcpy(s_play, f->payload, sizeof(s_play));
    s_play_slot = f->dev_slot;
    g_ack_status = RF_IR_ST_PLAYING;
    return 0;
}

static unsigned play_idx(void) { return (unsigned)(s_play[1] | (s_play[2] << 8)); }

/* The code the asked remote sends for the frame, "" when it refuses it (remote_ir.c) */
static const char *sent_code(void) {
    static char code[64];
    code[0] = '\0';
    ir_rcfg_t c;
    if (!s_play_slot || ir_rcfg_parse(s_held[s_play_slot], s_held_len[s_play_slot], &c) != 0) return code;
    if (c.version != s_play[0] || play_idx() >= c.code_count) return code;
    const uint8_t *p = ir_rcfg_nth(&c, c.code_off, play_idx(), 1);
    snprintf(code, sizeof(code), "%.*s", (int)ir_rcfg_u16(p + 5), (const char *)p + 7);
    return code;
}

static int play(int slot, const char *cmd, int action) {
    s_play_slot = 0;
    return rf_ir_play(slot, "1001", cmd, "", action, -1, NULL);
}

#define CMD(name, key) "{\"name\":\"" name "\",\"keyCode\":\"" key "\"}"
#define OLD_LIST CMD("PowerOff", "G:TOSHIBA:1") "," CMD("VolumeUp", "G:TOSHIBA:2") "," CMD("Mute", "G:TOSHIBA:3")
#define NEW_LIST CMD("InputHdmi1", "G:TOSHIBA:9") "," OLD_LIST

static void set_devices(const char *cmds) {
    const char *path = "/data/harmony/config/devices.json", *tmp = "/data/harmony/config/devices.json.tmp";
    FILE *f = fopen(tmp, "w");
    if (!f) { perror(tmp); exit(2); }
    fprintf(f, "{\"devices\":[{\"id\":\"1001\",\"name\":\"TV\",\"controlPort\":%d,\"commands\":[%s]}]}", IR_PORT_REMOTE, cmds);
    fclose(f);
    if (rename(tmp, path) != 0) { perror(path); exit(2); }
}

static void pair(int slot, bool on) {
    g_paired_remotes[slot - 1].slot = (uint8_t)slot;
    g_paired_remotes[slot - 1].active = on;
    if (on) g_remote_versions[slot - 1].caps |= RF_CAP_IR_TX;
}

static void two_remotes(void) {
    printf("[-] Two remotes, slot 1 asleep while a changed list is pushed\n");
    pair(1, true);
    pair(2, true);
    set_devices(OLD_LIST);
    rf_ir_push_after_config(1, 5);
    rf_ir_push_after_config(2, 5);
    rf_ir_note_activity_slot(1);
    CHECK(play(0, "PowerOff", RF_IR_ACT_TAP) == RF_IR_PLAY_OK && s_play_slot == 1 && !strcmp(sent_code(), "G:TOSHIBA:1"),
          "both current: slot 1, which started the activity, sends PowerOff (slot %d, %s)", s_play_slot, sent_code());

    set_devices(OLD_LIST);
    rf_ir_push_after_config(2, 6);
    CHECK(play(0, "PowerOff", RF_IR_ACT_TAP) == RF_IR_PLAY_OK && s_play_slot == 1 && !strcmp(sent_code(), "G:TOSHIBA:1"),
          "a push that changed no command: still slot 1 (slot %d, %s)", s_play_slot, sent_code());

    set_devices(NEW_LIST);
    rf_ir_push_after_config(2, 7);
    CHECK(play(0, "PowerOff", RF_IR_ACT_TAP) == RF_IR_PLAY_OK && !strcmp(sent_code(), "G:TOSHIBA:1"),
          "slot 1 missed the new list: PowerOff goes out as PowerOff (slot %d, %s)", s_play_slot, sent_code());
    int rc = play(1, "PowerOff", RF_IR_ACT_TAP);
    CHECK(rc == RF_IR_PLAY_NO_REMOTE && s_play_slot == 0, "slot 1 itself is not asked (%d, %s)", rc, sent_code());
    rf_ir_push_after_config(1, 7);
    CHECK(play(1, "PowerOff", RF_IR_ACT_TAP) == RF_IR_PLAY_OK && !strcmp(sent_code(), "G:TOSHIBA:1"),
          "slot 1 took the new list: it sends PowerOff again (%s)", sent_code());
    pair(2, false);
}

static void play_during_send(void) {
    int rc = play(0, "PowerOff", RF_IR_ACT_TAP);
    CHECK(s_play_slot == 0 || !strcmp(sent_code(), "G:TOSHIBA:1"), "no other command goes out (%d, %s)", rc, sent_code());
}

static unsigned s_pressed;
static void release_during_send(void) {
    int rc = play(0, "VolumeUp", RF_IR_ACT_RELEASE);
    CHECK(rc == RF_IR_PLAY_OK && s_play_slot == 1 && play_idx() == s_pressed && s_play[3] == RF_IR_ACT_RELEASE,
          "the release names the index of the press (%d, slot %d, index %u, pressed %u)", rc, s_play_slot, play_idx(), s_pressed);
}

static void one_remote(void) {
    printf("[-] One remote, while the changed list is on its way to it\n");
    set_devices(OLD_LIST);
    rf_ir_push_after_config(1, 8);
    set_devices(NEW_LIST);
    s_during_send = play_during_send;
    rf_ir_push_after_config(1, 9);
    s_during_send = NULL;
    CHECK(play(0, "PowerOff", RF_IR_ACT_TAP) == RF_IR_PLAY_OK && !strcmp(sent_code(), "G:TOSHIBA:1"), "then PowerOff (%s)", sent_code());

    printf("[-] A key held while the list changes\n");
    set_devices(OLD_LIST);
    rf_ir_push_after_config(1, 10);
    CHECK(play(0, "VolumeUp", RF_IR_ACT_PRESS) == RF_IR_PLAY_OK && !strcmp(sent_code(), "G:TOSHIBA:2"), "pressed (%s)", sent_code());
    s_pressed = play_idx();
    play(0, "Mute", RF_IR_ACT_TAP); /* another command in between does not lose it */
    set_devices(NEW_LIST);
    s_during_send = release_during_send;
    rf_ir_push_after_config(1, 11);
    s_during_send = NULL;
}

/* rf_get_activities_cache() as rf_ir_push.c calls it: another thread drops the activities at once */
cJSON *__real_rf_get_activities_cache(void);
static bool s_drop;
static volatile bool s_dropped;
static pthread_t s_dropper;

static void *drop_activities(void *arg) {
    (void)arg;
    rf_keymap_invalidate_activities_cache();
    s_dropped = true;
    return NULL;
}

cJSON *__wrap_rf_get_activities_cache(void) {
    cJSON *root = __real_rf_get_activities_cache();
    if (!s_drop) return root;
    s_drop = false;
    pthread_create(&s_dropper, NULL, drop_activities, NULL);
    for (int i = 0; i < 30 && !s_dropped; i++) usleep(10000);
    CHECK(!s_dropped, "the activities are not freed while the config reads them");
    return s_dropped ? __real_rf_get_activities_cache() : root;
}

static void activities_dropped(void) {
    printf("[-] The activities dropped while an IR config is built\n");
    FILE *f = fopen("/data/harmony/config/activities.json", "w");
    if (!f) { perror("activities.json"); exit(2); }
    fprintf(f, "{\"activities\":[{\"id\":\"100\",\"name\":\"TV\"},{\"id\":\"101\",\"name\":\"Music\"}]}");
    fclose(f);
    s_drop = true;
    rf_ir_push_after_config(1, 12);
    CHECK(!s_drop, "the config read them");
    pthread_join(s_dropper, NULL);
    CHECK(s_dropped, "they are dropped once it is done");
}

static void combined_device_with_plugin(void) {
    printf("[-] Combined device with plugin: only IR command is pushed\n");
    const char *path = "/data/harmony/config/devices.json", *tmp = "/data/harmony/config/devices.json.tmp";
    FILE *f = fopen(tmp, "w");
    if (!f) { perror(tmp); exit(2); }
    fprintf(f,
        "{\"devices\":[{\"id\":\"1001\",\"name\":\"TV\",\"type\":\"Combined\","
        "\"transports\":[\"ir\",\"plugin\"],\"plugin\":\"demo\",\"controlPort\":%d,"
        "\"commands\":["
        "{\"name\":\"PowerOff\",\"transport\":\"ir\",\"keyCode\":\"G:TOSHIBA:1\"},"
        "{\"name\":\"PlugCmd\",\"transport\":\"plugin\",\"keyCode\":\"G:TOSHIBA:2\"}"
        "]}]}",
        IR_PORT_REMOTE);
    fclose(f);
    if (rename(tmp, path) != 0) { perror(path); exit(2); }

    rf_ir_push_after_config(1, 13);
    ir_rcfg_t c;
    CHECK(ir_rcfg_parse(s_held[1], s_held_len[1], &c) == 0 && c.code_count == 1,
          "only the IR command is pushed (code_count=%u)", (unsigned)c.code_count);
    CHECK(play(1, "PowerOff", RF_IR_ACT_TAP) == RF_IR_PLAY_OK && !strcmp(sent_code(), "G:TOSHIBA:1"),
          "the IR command plays (%s)", sent_code());
    CHECK(play(1, "PlugCmd", RF_IR_ACT_TAP) != RF_IR_PLAY_OK,
          "the plugin command is not in the IR config");

    /* Duplicate name across IR and plugin: only the IR command ID binds on the device page */
    f = fopen(tmp, "w");
    if (!f) { perror(tmp); exit(2); }
    fprintf(f,
        "{\"devices\":[{\"id\":\"1001\",\"name\":\"TV\",\"type\":\"Combined\","
        "\"transports\":[\"ir\",\"plugin\"],\"plugin\":\"demo\",\"controlPort\":%d,"
        "\"commands\":["
        "{\"id\":\"c_1\",\"name\":\"PowerToggle\",\"transport\":\"ir\",\"keyCode\":\"G:TOSHIBA:1\"},"
        "{\"id\":\"c_2\",\"name\":\"PowerToggle\",\"transport\":\"plugin\",\"keyCode\":\"G:TOSHIBA:2\"}"
        "]}]}",
        IR_PORT_REMOTE);
    fclose(f);
    if (rename(tmp, path) != 0) { perror(path); exit(2); }
    rf_ir_push_after_config(1, 14);
    CHECK(ir_rcfg_parse(s_held[1], s_held_len[1], &c) == 0 && c.code_count == 1 && c.bind_count == 1,
          "duplicate name binds only the IR command id (codes=%u binds=%u)", (unsigned)c.code_count, (unsigned)c.bind_count);

    /* 'ir' removed from transports: kept IR command must NOT be pushed */
    f = fopen(tmp, "w");
    if (!f) { perror(tmp); exit(2); }
    fprintf(f,
        "{\"devices\":[{\"id\":\"1001\",\"name\":\"TV\",\"type\":\"Combined\","
        "\"transports\":[\"plugin\"],\"plugin\":\"demo\",\"controlPort\":%d,"
        "\"commands\":["
        "{\"id\":\"c_1\",\"name\":\"PowerOff\",\"transport\":\"ir\",\"keyCode\":\"G:TOSHIBA:1\"}"
        "]}]}",
        IR_PORT_REMOTE);
    fclose(f);
    if (rename(tmp, path) != 0) { perror(path); exit(2); }
    rf_ir_push_after_config(1, 15);
    CHECK(ir_rcfg_parse(s_held[1], s_held_len[1], &c) == 0 && c.code_count == 0,
          "ir removed from transports: kept IR command is not pushed (codes=%u)", (unsigned)c.code_count);
}

/* A device page with a button of another device: the config is built (hub_rf waited for its own
 * devices lock for good) and the button is bound to the other device's code */
static void device_page_with_other_device(void) {
    printf("[-] A device page with a button of another device\n");
    const char *path = "/data/harmony/config/devices.json", *tmp = "/data/harmony/config/devices.json.tmp";
    FILE *f = fopen(tmp, "w");
    if (!f) { perror(tmp); exit(2); }
    fprintf(f, "{\"devices\":[{\"id\":\"1001\",\"name\":\"TV\",\"controlPort\":%d,\"commands\":[" CMD("PowerOff", "G:TOSHIBA:1") "]},"
               "{\"id\":\"1002\",\"name\":\"Amp\",\"controlPort\":%d,\"commands\":[" CMD("Mute", "G:TOSHIBA:3") "]}]}",
            IR_PORT_REMOTE, IR_PORT_REMOTE);
    fclose(f);
    if (rename(tmp, path) != 0) { perror(path); exit(2); }
    const char *map = "/data/harmony/remote_slot1_map.json";
    f = fopen(map, "w");
    if (!f) { perror(map); exit(2); }
    fprintf(f, "{\"devices\":{\"1001\":{\"screen_buttons\":[{\"deviceId\":\"1002\",\"command\":\"Mute\"}]}}}");
    fclose(f);
    rf_keymap_invalidate_map(1);

    alarm(10); /* a deadlock ends the test */
    rf_ir_push_after_config(1, 16);
    alarm(0);
    ir_rcfg_t c;
    bool ok = ir_rcfg_parse(s_held[1], s_held_len[1], &c) == 0;
    int bound = 0;
    for (unsigned i = 0; ok && i < c.bind_count; i++) {
        const uint8_t *b = c.blob + c.bind_off + i * 6;
        const uint8_t *x = ir_rcfg_nth(&c, c.ctx_off, b[1], 0);
        const uint8_t *k = ir_rcfg_nth(&c, c.code_off, ir_rcfg_u16(b + 4), 1);
        if (b[0] == IR_RBIND_DEVCMD && x[0] == IR_RCTX_DEVICE && x[1] == 4 && !memcmp(x + 2, "1001", 4) &&
            ir_rcfg_u16(b + 2) == 0 && ir_rcfg_u16(k + 5) == 11 && !memcmp(k + 7, "G:TOSHIBA:3", 11))
            bound++;
    }
    CHECK(bound == 1, "the button on the page of 1001 is bound to the code of 1002 (%d)", bound);
    unlink(map);
    rf_keymap_invalidate_map(1);
}

static void protocols_refused(void) {
    printf("[-] IR_PROTOCOLS refused: IR_CONFIG is not pushed and slot is not ready\n");
    set_devices(OLD_LIST);
    s_proto_result = RF_BLOB_SENT;
    CHECK(rf_ir_push_after_config(1, 17) == 0, "baseline push succeeds");
    CHECK(play(1, "PowerOff", RF_IR_ACT_TAP) == RF_IR_PLAY_OK, "baseline slot 1 is ready");

    s_proto_result = RF_BLOB_REFUSED;
    s_cfg_sends = 0;
    int rc = rf_ir_push_after_config(1, 18);
    s_proto_result = RF_BLOB_SENT;
    CHECK(rc == -1, "push returns -1 when IR_PROTOCOLS is refused (got %d)", rc);
    CHECK(s_cfg_sends == 0, "IR_CONFIG is not sent after IR_PROTOCOLS refusal (%d)", s_cfg_sends);
    CHECK(play(1, "PowerOff", RF_IR_ACT_TAP) == RF_IR_PLAY_NO_REMOTE,
          "slot 1 is not left marked ready after IR_PROTOCOLS refusal");
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    two_remotes();
    one_remote();
    activities_dropped();
    combined_device_with_plugin();
    device_page_with_other_device();
    protocols_refused();
    if (s_failures) {
        printf("[!] test_rf_ir_push: %d failure(s)\n", s_failures);
        return 1;
    }
    printf("[+] test_rf_ir_push passed\n");
    return 0;
}
