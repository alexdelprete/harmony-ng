/*
 * What the receiver on a remote's volume keys reports, sent to the remote
 * (payload/source/rf_receiver.c): the device comes from each slot's own VolumeUp key, only remotes
 * that report RF_CAP9_RECEIVER get it, a change of the volume alone is one frame, a device that
 * reports nothing shows the activity's only linked device that reports a volume, or nothing, and
 * what a remote did not acknowledge goes again, whole, when it is heard. The maps, the
 * configuration and the radio are stubs.
 */
#include "rf_receiver.h"
#include "rf_keymap.h"
#include "rf_spi.h"
#include "workers.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

uint8_t g_tx_seq;
volatile bool g_config_push_running;
rf_ota_state_t g_rf_ota;
static bool s_ota_busy, s_plugin_busy, s_blob_busy, s_push_active;
bool is_ota_busy(void) { return s_ota_busy; }
bool rf_plugin_busy(void) { return s_plugin_busy; }
bool rf_blob_busy(void) { return s_blob_busy; }
bool rf_config_push_active(void) { return s_push_active || g_config_push_running; }
paired_remote_t g_paired_remotes[MAX_PAIRED_REMOTES];
remote_version_t g_remote_versions[MAX_PAIRED_REMOTES];

static int failures;
#define CHECK(cond, ...) do { if (cond) { printf("  [PASS] "); } else { printf("  [FAIL] "); failures++; } printf(__VA_ARGS__); printf("\n"); } while (0)

static const char *s_act = "1";
static const char *s_vol_dev[MAX_PAIRED_REMOTES + 1];
void get_current_activity(char *out, size_t outlen) { snprintf(out, outlen, "%s", s_act); }
bool rf_keymap_volume_device(uint8_t slot, const char *act_id, char *out, size_t out_len) {
    (void)act_id;
    if (!s_vol_dev[slot]) return false;
    snprintf(out, out_len, "%s", s_vol_dev[slot]);
    return true;
}
static const char *s_reported = " 1 7 8 30 "; /* the devices whose stateSource is ha or plugin */
static const char *s_act_devs = "";   /* the running activity's devices: " 4 7 " */
static const char *s_links = "";      /* the devices linked to 4 */
bool rf_device_reports_state(const char *dev_id) {
    char id[80];
    snprintf(id, sizeof(id), " %s ", dev_id);
    return strstr(s_reported, id) != NULL;
}
bool rf_activity_has_device(const char *act_id, const char *dev_id) {
    char id[80];
    snprintf(id, sizeof(id), " %s ", dev_id);
    return strcmp(act_id, s_act) == 0 && strstr(s_act_devs, id) != NULL;
}
bool rf_devices_linked(const char *a, const char *b) {
    char id[80];
    snprintf(id, sizeof(id), " %s ", strcmp(a, "4") == 0 ? b : a);
    return (strcmp(a, "4") == 0 || strcmp(b, "4") == 0) && strstr(s_links, id) != NULL;
}
/* The files are read before rf_receiver.c takes its lock: a frame of a remote can come in meanwhile */
static int s_config_reads;
static atomic_bool s_heard_done;
static void *heard_thread(void *arg) {
    (void)arg;
    rf_receiver_remote_heard(1, 0); /* slot 1 is not paired: nothing goes to it */
    s_heard_done = true;
    return NULL;
}
static bool s_heard_during_read = true;
void rf_keymap_read_config(void) {
    pthread_t th;
    s_config_reads++;
    if (!s_heard_during_read) return; /* it waited once: the test fails already */
    s_heard_done = false;
    if (pthread_create(&th, NULL, heard_thread, NULL) != 0) exit(2);
    for (int i = 0; i < 400 && !s_heard_done; i++) usleep(5000);
    if (s_heard_done) {
        pthread_join(th, NULL);
    } else {
        s_heard_during_read = false;
        pthread_detach(th);
    }
}

static pthread_mutex_t s_lock = PTHREAD_MUTEX_INITIALIZER;
static rf_frame_t s_sent[64];
static int s_n;
static int s_fail_from = -1; /* frames from this one on are not acknowledged */
static int s_blob_from = -1; /* after this many frames a blob transfer starts */
static int s_report_on = -1; /* on this frame index, the remote reports its version */
static int s_heard_on = -1;  /* on this frame index, the remote is heard (no report) */
int rf_send_frame_acked(rf_frame_t *frame, int timeout_ms) {
    (void)timeout_ms;
    pthread_mutex_lock(&s_lock);
    int idx = s_n;
    int rc = s_fail_from >= 0 && s_n >= s_fail_from ? -1 : 0;
    if (s_n < 64) s_sent[s_n++] = *frame;
    if (s_blob_from >= 0 && s_n >= s_blob_from) s_blob_busy = true;
    int do_report = (s_report_on >= 0 && idx == s_report_on);
    int do_heard = (s_heard_on >= 0 && idx == s_heard_on);
    uint8_t slot = frame->dev_slot & 0x0F;
    if (do_report) s_report_on = -1;
    if (do_heard) s_heard_on = -1;
    pthread_mutex_unlock(&s_lock);
    if (do_report) rf_receiver_remote_heard(slot, 1);
    if (do_heard) rf_receiver_remote_heard(slot, 0);
    return rc;
}

/* The frames one poll sent */
static int poll_sent(void) {
    pthread_mutex_lock(&s_lock);
    s_n = 0;
    pthread_mutex_unlock(&s_lock);
    rf_receiver_poll();
    if (!workers_done(10000)) return -1;
    pthread_mutex_lock(&s_lock);
    int n = s_n;
    pthread_mutex_unlock(&s_lock);
    return n;
}

static char s_path[64], s_tmp[72];
static void state(const char *text) {
    FILE *f = fopen(s_tmp, "w");
    if (!f) exit(2);
    fputs(text, f);
    fclose(f);
    rename(s_tmp, s_path);
}

static int part(int i) { return s_sent[i].payload[0]; }
static int flags(int i) { return s_sent[i].payload[2]; }
static const char *text(int i) {
    static char t[32];
    snprintf(t, sizeof(t), "%.23s", (const char *)&s_sent[i].payload[2]);
    return t;
}

int main(void) {
    printf("hub_rf: the receiver on the volume keys\n");
    uint8_t raw[32] = {0};
    raw[0] = 0x12; raw[2] = 0x40; raw[3] = RF_MSG_RECEIVER_INFO;
    CHECK(rf_is_valid_frame(raw, 30), "RF_MSG_RECEIVER_INFO passes the short frame check");
    memset(raw, 0, sizeof(raw));
    raw[0] = RF_REPORT_ID; raw[2] = RF_SUBID_HUB; raw[4] = 0x40; raw[5] = RF_MSG_RECEIVER_INFO;
    CHECK(rf_is_valid_frame(raw, 32), "and the long one");

    snprintf(s_path, sizeof(s_path), "/tmp/test_rf_receiver.%d", (int)getpid());
    snprintf(s_tmp, sizeof(s_tmp), "%s.tmp", s_path);
    unlink(s_path);
    rf_receiver_set_state_file(s_path);
    g_paired_remotes[1].active = true;  /* slot 2 shows it */
    g_remote_versions[1].caps9 = RF_CAP9_RECEIVER;
    g_paired_remotes[2].active = true;  /* slot 3: older firmware */
    g_remote_versions[2].caps9 = RF_CAP9_DEVICE_ICONS;
    s_vol_dev[2] = s_vol_dev[3] = "61234567";

    CHECK(poll_sent() == 1 && (s_sent[0].dev_slot & 0x0F) == 2 && flags(0) == 0, "at the start the remote is told once that there is nothing");
    CHECK(poll_sent() == 0, "and only once");

    state("[{\"device\":\"61234567\",\"volume\":0.454,\"muted\":false,\"volumeText\":\"45.5\",\"soundMode\":\"A.F.D. Multi\",\"signal\":\"Dolby D+ 5.1\"},"
          "{\"device\":\"9\",\"volume\":0.1}]");
    int n = poll_sent();
    CHECK(n == 3 && part(0) == RF_RCV_PART_LEVEL && part(1) == RF_RCV_PART_MODE && part(2) == RF_RCV_PART_SIGNAL, "the level, the mode and the signal (%d frames)", n);
    CHECK(flags(0) == (RF_RCV_SHOWN | RF_RCV_HAS_MODE | RF_RCV_HAS_SIGNAL) && s_sent[0].payload[3] == 45 &&
          memcmp(&s_sent[0].payload[4], "6123", 4) == 0 && strcmp((char *)&s_sent[0].payload[8], "45.5") == 0, "the first carries 45, the device and 45.5");
    CHECK(strcmp(text(1), "A.F.D. Multi") == 0, "mode %s", text(1));
    CHECK(strcmp(text(2), "Dolby D+ 5.1") == 0, "signal %s", text(2));
    CHECK(s_sent[1].payload[1] == s_sent[0].payload[1] && (s_sent[0].flags & RF_FLAG_ACK_REQ), "one sequence number, ACK requested");
    CHECK(poll_sent() == 0, "nothing new: nothing sent");

    state("[{\"device\":\"61234567\",\"volume\":0.46,\"muted\":true,\"volumeText\":\"46\",\"soundMode\":\"A.F.D. Multi\",\"signal\":\"Dolby D+ 5.1\"}]");
    CHECK(poll_sent() == 1 && flags(0) == (RF_RCV_SHOWN | RF_RCV_MUTED | RF_RCV_SAME_TEXTS), "volume and mute alone are one frame");

    state("[{\"device\":\"61234567\",\"input\":\"TV\",\"volume\":0.46,\"muted\":true,\"volumeText\":\"46\",\"soundMode\":\"A.F.D. Multi\",\"signal\":\"Dolby D+ 5.1\"}]");
    n = poll_sent();
    CHECK(n == 4 && (flags(0) & RF_RCV_HAS_INPUT) && part(3) == RF_RCV_PART_INPUT && strcmp(text(3), "TV") == 0, "another input: its name goes too (%d frames)", n);

    s_fail_from = 1;
    state("[{\"device\":\"61234567\",\"volume\":0.46,\"soundMode\":\"Stereo\"}]");
    n = poll_sent();
    CHECK(n == 4, "a part without an ACK is tried 3 times (%d frames)", n);
    s_fail_from = -1;
    CHECK(poll_sent() == 0, "then not again until the remote is heard");
    rf_receiver_remote_heard(2, 0);
    CHECK(poll_sent() == 2 && flags(0) == (RF_RCV_SHOWN | RF_RCV_HAS_MODE) && strcmp(text(1), "Stereo") == 0, "heard: the whole state goes");
    rf_receiver_remote_heard(2, 0);
    CHECK(poll_sent() == 0, "heard again: nothing new");
    rf_receiver_remote_heard(2, 1);
    CHECK(poll_sent() == 2 && !(flags(0) & RF_RCV_SAME_TEXTS), "a remote that restarted gets everything");

    /* A volume that moves while the remote sleeps: 3 tries in all, then the latest state, whole */
    s_fail_from = 0;
    n = 0;
    for (int i = 0; i < 10; i++) {
        char t[96];
        snprintf(t, sizeof(t), "[{\"device\":\"61234567\",\"volume\":0.%d,\"soundMode\":\"Stereo\"}]", 30 + i);
        state(t);
        n += poll_sent();
    }
    CHECK(n == 3, "10 steps while the remote sleeps: only the first is tried (%d frames)", n);
    s_fail_from = -1;
    rf_receiver_remote_heard(2, 0);
    CHECK(poll_sent() == 2 && s_sent[0].payload[3] == 39 && !(flags(0) & RF_RCV_SAME_TEXTS) && strcmp(text(1), "Stereo") == 0,
          "heard: the last step goes, with its texts");

    /* Each user of the radio comes first, also between two tries */
    volatile bool *const busy[] = { &s_ota_busy, &s_plugin_busy, &s_blob_busy, &s_push_active };
    for (int i = 0; i < 5; i++) {
        char t[96];
        snprintf(t, sizeof(t), "[{\"device\":\"61234567\",\"volume\":0.%d,\"soundMode\":\"Stereo\"}]", 50 + i);
        state(t);
        if (i < 4) *busy[i] = true;
        else g_rf_ota.status_code = 3;
        n = poll_sent();
        if (i < 4) *busy[i] = false;
        else g_rf_ota.status_code = 0;
        int after = poll_sent();
        CHECK(n == 0 && after == 1, "busy radio %d: nothing goes out, one frame after it (%d, %d)", i, n, after);
    }
    s_fail_from = 0;
    s_blob_from = 1;
    state("[{\"device\":\"61234567\",\"volume\":0.6,\"soundMode\":\"Stereo\"}]");
    n = poll_sent();
    s_fail_from = s_blob_from = -1;
    s_blob_busy = false;
    CHECK(n == 1, "a transfer that starts after the first try stops the next ones (%d frames)", n);
    CHECK(poll_sent() == 2 && s_sent[0].payload[3] == 60, "and the whole state goes after it");

    /* Another device whose texts are the same is not "the same texts" */
    state("[{\"device\":\"61234567\",\"volume\":0.6,\"soundMode\":\"Stereo\"},{\"device\":\"9\",\"volume\":0.6,\"soundMode\":\"Stereo\"}]");
    CHECK(poll_sent() == 0, "a second device in the file changes nothing");
    s_vol_dev[2] = "9";
    CHECK(poll_sent() == 2 && !(flags(0) & RF_RCV_SAME_TEXTS) && s_sent[0].payload[4] == '9', "another device, the same texts: all of it goes");

    /* The remote reports its version once a day and before each full sync request, and then still
     * shows what it had: "nothing" has to be said too */
    rf_receiver_remote_heard(2, 1);
    g_config_push_running = true;
    s_vol_dev[2] = "5"; /* the user moved VolumeUp to a device that reports nothing, and saved */
    CHECK(poll_sent() == 0, "the push goes first");
    g_config_push_running = false;
    CHECK(poll_sent() == 1 && flags(0) == 0, "after the push the old receiver goes from the screen");
    s_vol_dev[2] = "9";
    CHECK(poll_sent() == 2, "shown again");
    s_act = "-1"; /* ends while the remote sleeps: its daily report comes with the wake */
    rf_receiver_remote_heard(2, 1);
    CHECK(poll_sent() == 1 && flags(0) == 0, "the activity ended before the report: nothing to show is sent");
    s_act = "1";
    s_vol_dev[2] = "61234567";
    CHECK(poll_sent() == 2, "and the next activity shows it again");
    state("[{\"device\":\"61234567\",\"volume\":0.46,\"soundMode\":\"Stereo\"}]");
    CHECK(poll_sent() == 1, "its volume moves");

    /* A version report during a send makes the state unknown again, so the next poll sends it whole */
    s_report_on = 0;
    state("[{\"device\":\"61234567\",\"volume\":0.47,\"soundMode\":\"Stereo\"}]");
    CHECK(poll_sent() == 1 && (flags(0) & RF_RCV_SAME_TEXTS), "mid-send report: the volume step completes");
    CHECK(poll_sent() == 2 && !(flags(0) & RF_RCV_SAME_TEXTS) && strcmp(text(1), "Stereo") == 0,
          "mid-send report: next poll sends the whole state again");

    /* A remote heard while the last try waits is not marked silent */
    s_fail_from = 0;
    s_heard_on = 2; /* third and last try */
    state("[{\"device\":\"61234567\",\"volume\":0.48,\"soundMode\":\"Stereo\"}]");
    CHECK(poll_sent() == 3, "last-try heard: all 3 tries go out");
    s_fail_from = -1;
    CHECK(poll_sent() == 2 && s_sent[0].payload[3] == 48 && !(flags(0) & RF_RCV_SAME_TEXTS) &&
          strcmp(text(1), "Stereo") == 0,
          "last-try heard: next poll sends without another remote_heard()");

    g_config_push_running = true;
    s_act = "-1";
    CHECK(poll_sent() == 0, "nothing goes out during a config push");
    g_config_push_running = false;
    CHECK(poll_sent() == 1 && flags(0) == 0, "no activity: nothing to show");
    s_act = "1";
    CHECK(poll_sent() == 2, "the activity runs: shown again");
    s_vol_dev[2] = "9";
    CHECK(poll_sent() == 1 && flags(0) == 0, "VolumeUp reaches a device that reports nothing: nothing to show");
    state("[{\"device\":\"9\",\"soundMode\":\"abcdefghijklmnopqrstuv\\u00e9\"}]");
    CHECK(poll_sent() == 2 && s_sent[0].payload[3] == RF_RCV_NO_VOLUME && strcmp(text(1), "abcdefghijklmnopqrstuv") == 0,
          "no volume, and a long text ends on a whole character (%s)", text(1));

    /* VolumeUp reaches a device whose state nothing reports, such as a TV on infrared that passes
     * the volume on to a soundbar */
    s_vol_dev[2] = "4";
    s_act_devs = " 4 1 7 8 ";
    state("[{\"device\":\"1\",\"input\":\"HDMI1\",\"volume\":0.05,\"muted\":false},{\"device\":\"8\",\"volume\":1},{\"device\":\"30\",\"volume\":0.3}]");
    CHECK(poll_sent() == 1 && flags(0) == 0, "no device is linked to it, such as an infrared receiver beside a TV that reports its own volume: nothing to show");
    s_links = " 1 7 30 ";
    n = poll_sent();
    CHECK(n == 2 && s_sent[0].payload[3] == 5 && s_sent[0].payload[4] == '1' && !s_sent[0].payload[5] && strcmp(text(1), "HDMI1") == 0,
          "the only linked device of the activity that reports a volume is shown: not a media box without a link, nor a linked device of another activity (%d frames)", n);
    state("[{\"device\":\"1\",\"input\":\"HDMI1\",\"volume\":0.06,\"muted\":false},{\"device\":\"7\",\"muted\":false}]");
    CHECK(poll_sent() == 1 && s_sent[0].payload[3] == 6 && (flags(0) & RF_RCV_SAME_TEXTS), "a device that reports no volume does not count");
    state("[]");
    CHECK(poll_sent() == 1 && flags(0) == 0, "it is off: nothing to show");
    state("[{\"device\":\"8\",\"volume\":1}]");
    CHECK(poll_sent() == 0, "it is off and the media box reports: still nothing");
    state("[{\"device\":\"1\",\"volume\":0.06},{\"device\":\"7\",\"volumeText\":\"-34 dB\"}]");
    CHECK(poll_sent() == 0, "two linked devices report a volume: still nothing");
    state("[{\"device\":\"7\",\"volumeText\":\"-34 dB\"}]");
    CHECK(poll_sent() == 0, "one of the two is off: the other one's volume does not stand in for it");
    s_act_devs = " 4 7 ";
    CHECK(poll_sent() == 1 && s_sent[0].payload[4] == '7' && memcmp(&s_sent[0].payload[8], "-34 dB", 7) == 0, "it left the activity: the other one is shown");
    s_act_devs = " 4 1 7 8 ";
    CHECK(poll_sent() == 1 && flags(0) == 0, "it is back: nothing again");
    s_links = " 7 ";
    CHECK(poll_sent() == 1 && s_sent[0].payload[4] == '7', "its link is gone: the other one is shown");
    s_links = " 1 7 30 ";
    CHECK(poll_sent() == 1 && flags(0) == 0, "linked again: nothing again");
    s_reported = " 1 30 ";
    state("[{\"device\":\"1\",\"volume\":0.06}]");
    CHECK(poll_sent() == 1 && s_sent[0].payload[4] == '1', "the other one's state is no longer reported: it does not count");
    s_reported = " 1 4 30 ";
    CHECK(poll_sent() == 1 && flags(0) == 0, "VolumeUp's own device gets a state source and reports no volume yet: nothing to show");
    state("[{\"device\":\"4\",\"volume\":0.2},{\"device\":\"1\",\"volume\":0.06}]");
    CHECK(poll_sent() == 1 && s_sent[0].payload[4] == '4' && s_sent[0].payload[3] == 20, "the device VolumeUp reaches comes first");
    state("[{\"device\":\"1\",\"volume\":0.06}]");
    CHECK(poll_sent() == 1 && flags(0) == 0, "its state is reported and it is off: no other device takes its place");
    state("[{\"device\":\"4\",\"muted\":true},{\"device\":\"1\",\"volume\":0.06}]");
    CHECK(poll_sent() == 1 && flags(0) == (RF_RCV_SHOWN | RF_RCV_MUTED) && s_sent[0].payload[3] == RF_RCV_NO_VOLUME && s_sent[0].payload[4] == '4',
          "it reports only that it is muted: shown without a level");
    state("[{\"device\":\"1\",\"volume\":0.06}]");
    CHECK(poll_sent() == 1 && flags(0) == 0, "and off again");
    s_reported = " 1 30 ";
    CHECK(poll_sent() == 1 && s_sent[0].payload[4] == '1', "no longer reported: the other device is shown");
    s_vol_dev[2] = NULL;
    CHECK(poll_sent() == 1 && flags(0) == 0, "VolumeUp sends no device command: nothing to show");
    s_vol_dev[2] = "4";
    CHECK(poll_sent() == 1 && s_sent[0].payload[4] == '1', "it does again: shown again");
    state("not json");
    CHECK(poll_sent() == 1 && flags(0) == 0, "a file that is not JSON: nothing to show");
    unlink(s_path);
    CHECK(poll_sent() == 0, "no file: still nothing");

    CHECK(s_config_reads > 0 && s_heard_during_read, "a remote is heard while a poll reads the configuration (%d reads)", s_config_reads);
    s_config_reads = 0;
    s_blob_busy = true;
    CHECK(poll_sent() == 0 && s_config_reads == 0, "a poll that waits for the radio reads nothing");
    s_blob_busy = false;
    g_remote_versions[1].caps9 = RF_CAP9_DEVICE_ICONS;
    CHECK(poll_sent() == 0 && s_config_reads == 0, "nor does a Hub whose remotes do not show it");

    rf_receiver_set_state_file(NULL);
    printf(failures ? "test_rf_receiver: %d FAILED\n" : "test_rf_receiver: all passed\n", failures);
    return failures ? 1 : 0;
}
