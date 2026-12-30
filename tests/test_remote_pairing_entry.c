/* Pairing entry fixes (issue #432): device info query on VIEW_PAIRING entry,
 * error notice when /dev/rfspi is unavailable, and the Exit + Menu hold: pairing when unpaired, the
 * rescue when paired. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include "remote_state.h"
#include "remote_config.h"
#include "remote_rf.h"
#include "remote_rf_sync.h"
#include "remote_ui.h"
#include "remote_input.h"
#include "remote_plugin_app.h"

static int s_fail = 0;
#define CHECK(cond, msg) do { \
    if (!(cond)) { \
        printf("FAIL: %s\n", msg); \
        s_fail = 1; \
    } \
} while (0)

static int drain_info_queries(int rfd, int *saw_own, int *saw_hub) {
    uint8_t buf[64];
    int total = 0;
    *saw_own = 0;
    *saw_hub = 0;
    for (;;) {
        ssize_t n = read(rfd, buf, sizeof(buf));
        if (n <= 0) break;
        for (ssize_t i = 0; i + 7 <= n; i++) {
            if (buf[i] == 0x10 && buf[i + 1] == 0xFF && buf[i + 2] == 0x83 && buf[i + 3] == 0xB5) {
                if (buf[i + 4] == 0x03) (*saw_own)++;
                if (buf[i + 4] == 0x20) (*saw_hub)++;
                total++;
            }
        }
    }
    return total;
}

/* The CC2544's reply to the query of pipe 0x20: the paired Hub's address is in bytes 12..15 */
static void send_hub_addr(int fd, const uint8_t addr[4]) {
    uint8_t pkt[20] = {0x11, 0xFF, 0x83, 0xB5, 0x20};
    memcpy(&pkt[12], addr, 4);
    if (write(fd, pkt, sizeof(pkt)) != (ssize_t)sizeof(pkt)) perror("write");
    usleep(100000);
}

static void *late_device(void *path) {
    usleep(250000);
    int fd = open((const char *)path, O_RDWR | O_CREAT, 0600);
    if (fd >= 0) close(fd);
    return NULL;
}

int main(void) {
    /* 1. rf_start_pairing() with g_rf_fd < 0 sets a visible notice instead of failing silently */
    g_rf_fd = -1;
    g_pairing_state = 0;
    g_notice_msg[0] = '\0';
    rf_start_pairing();
    CHECK(g_pairing_state == 0, "rf_start_pairing with g_rf_fd < 0 does not enter pairing state");
    CHECK(g_notice_msg[0] != '\0', "rf_start_pairing with g_rf_fd < 0 sets a notice");

    /* The radio's device: a late one is opened, one that never comes says why */
    char dev[64];
    snprintf(dev, sizeof(dev), "/tmp/test_pairing_entry_%d", (int)getpid());
    unlink(dev);
    CHECK(rf_open_device(dev, 2) == -1 && g_rf_open_errno == ENOENT, "a missing radio device gives its error");
    pthread_t late;
    if (pthread_create(&late, NULL, late_device, dev) != 0) return 1;
    int fd = rf_open_device(dev, 30);
    pthread_join(late, NULL);
    CHECK(fd >= 0 && g_rf_open_errno == 0, "a radio device that comes late is opened");
    if (fd >= 0) close(fd);
    unlink(dev);

    /* 2. ui_open_pairing_screen() queries both pipe 0x03 (own addr) and pipe 0x20 (paired hub) */
    int p[2];
    if (pipe2(p, O_NONBLOCK) != 0) return 1;
    g_rf_fd = p[1];
    g_current_view = VIEW_NOT_PAIRED;
    ui_open_pairing_screen();
    int saw_own = 0, saw_hub = 0;
    drain_info_queries(p[0], &saw_own, &saw_hub);
    CHECK(g_current_view == VIEW_PAIRING, "ui_open_pairing_screen switches to VIEW_PAIRING");
    CHECK(saw_own == 1 && saw_hub == 1, "ui_open_pairing_screen queries own RF addr and paired hub");

    /* The retry while the own address is not known: not right after the query above, then every 2 s */
    uint64_t now = get_monotonic_ms();
    rf_retry_device_info(now);
    CHECK(drain_info_queries(p[0], &saw_own, &saw_hub) == 0, "opening the screen does not query twice");
    rf_retry_device_info(now + 2100);
    drain_info_queries(p[0], &saw_own, &saw_hub);
    CHECK(saw_own == 1 && saw_hub == 1, "the query is sent again after 2 s");
    g_remote_own_addr[0] = 0x12;
    rf_retry_device_info(now + 9000);
    CHECK(drain_info_queries(p[0], &saw_own, &saw_hub) == 0, "no query once the address is known");
    g_remote_own_addr[0] = 0;

    /* 3. Exit (174) + Menu (139) hold when unpaired enters pairing mode after PAIR_COMBO_HOLD_MS */
    g_running = true;
    g_pairing_state = 0;
    g_current_view = VIEW_NOT_PAIRED;
    memset(g_paired_hub_addr, 0, sizeof(g_paired_hub_addr));
    g_has_hub_config = false;

    uint64_t t0 = get_monotonic_ms();
    pair_combo_key_event(174, 1);
    pair_combo_key_event(139, 1);
    CHECK(pair_combo_active(), "Exit + Menu held while unpaired activates combo timer");
    CHECK(!pair_combo_check(t0 + PAIR_COMBO_HOLD_MS - 100), "combo does not fire before hold duration");

    /* Releasing one key cancels the combo */
    pair_combo_key_event(139, 0);
    CHECK(!pair_combo_active(), "releasing Menu cancels combo timer");
    CHECK(!pair_combo_check(t0 + PAIR_COMBO_HOLD_MS + 500), "cancelled combo does not fire");
    pair_combo_key_event(174, 0);

    /* Holding both for full duration triggers pairing */
    t0 = get_monotonic_ms();
    pair_combo_key_event(174, 1);
    pair_combo_key_event(139, 1);
    CHECK(pair_combo_check(t0 + PAIR_COMBO_HOLD_MS + 50), "holding Exit + Menu for hold duration triggers pairing");
    CHECK(g_current_view == VIEW_PAIRING, "Exit + Menu hold switches to VIEW_PAIRING");
    CHECK(g_pairing_state == 1, "Exit + Menu hold starts RF pairing");
    drain_info_queries(p[0], &saw_own, &saw_hub);
    CHECK(saw_own == 1 && saw_hub == 1, "Exit + Menu hold queries RF device info");
    rf_stop_pairing();
    pair_combo_key_event(174, 0);
    pair_combo_key_event(139, 0);

    /* 4. Exit + Menu on a paired remote: nothing at the pairing time, Settings after the rescue time,
     * whatever the configuration and what is open */
    g_pairing_state = 2;
    g_current_view = VIEW_ACTIVITIES;
    g_touch_enabled = false;
    g_cap_buttons_enabled = false;
    g_no_screen_mode = false;
    snprintf(g_active_activity_id, sizeof(g_active_activity_id), "40001"); /* Help and the timer need one */
    ui_help_start();
    ui_sleep_open();
    ui_apps_open();
    CHECK(ui_help_active() && ui_sleep_active() && ui_apps_active(), "Help, the Sleep Timer and the Apps picker are open");
    g_menu_open = true;
    g_is_switching_activity = true;
    g_factory_reset_stage = 1;
    g_screen_on = false;
    t0 = get_monotonic_ms();
    pair_combo_key_event(174, 1);
    pair_combo_key_event(139, 1);
    CHECK(!pair_combo_check(t0 + PAIR_COMBO_HOLD_MS + 500) && g_pairing_state == 2 && g_current_view == VIEW_ACTIVITIES,
          "Exit + Menu does not pair a paired remote");
    g_is_ota_updating = true;
    CHECK(!pair_combo_check(t0 + RESCUE_COMBO_HOLD_MS + 500), "the rescue waits for a running update");
    g_is_ota_updating = false;
    { uint8_t drop[64]; while (read(p[0], drop, sizeof(drop)) > 0) {} }
    CHECK(pair_combo_check(t0 + RESCUE_COMBO_HOLD_MS + 500), "Exit + Menu held long is the rescue");
    CHECK(g_current_view == VIEW_SETTINGS && g_settings_subview == SETTINGS_VIEW_CATEGORIES && !g_menu_open,
          "the rescue opens Settings");
    CHECK(g_touch_enabled && g_cap_buttons_enabled && !g_is_switching_activity, "the rescue turns touch and the touch keys on");
    CHECK(!ui_help_active() && !ui_sleep_active() && !ui_apps_active(), "the rescue closes Help, the Sleep Timer and the Apps picker");
    CHECK(g_factory_reset_stage == 0, "the rescue ends a factory reset that was being confirmed");
    CHECK(g_screen_on, "the rescue lights the screen");
    CHECK(g_pairing_state == 2, "the rescue keeps the pairing");
    snprintf(g_active_activity_id, sizeof(g_active_activity_id), "-1");
    {
        int up = 0;
        uint8_t b[1024]; /* the pipe joins the frames */
        ssize_t n = read(p[0], b, sizeof(b));
        for (ssize_t i = 0; i + (ssize_t)sizeof(rf_frame_t) <= n; i++) {
            rf_frame_t f;
            memcpy(&f, &b[i], sizeof(f));
            if (f.report_id != 0x20 || f.msg_type != RF_MSG_BUTTON_PRESS || f.payload[2] != 0) continue;
            if (f.payload[0] == 0 && f.payload[1] == 0x94) up |= 1;
            if (f.payload[0] == 0 && f.payload[1] == 0x65) up |= 2;
        }
        CHECK(up == 3, "the rescue sends the release of both keys");
    }
    CHECK(!pair_combo_check(t0 + 3 * RESCUE_COMBO_HOLD_MS), "one hold is one rescue");
    pair_combo_key_event(174, 0);
    pair_combo_key_event(139, 0);

    /* Started without a screen: the mode is stored as off and remote_ui starts again */
    fflush(stdout);
    pid_t pid = fork();
    if (pid == 0) {
        g_no_screen_mode = true;
        g_gyro_enabled = true;
        g_fb_mem = NULL;
        t0 = get_monotonic_ms();
        pair_combo_key_event(174, 1);
        pair_combo_key_event(139, 1);
        pair_combo_check(t0 + RESCUE_COMBO_HOLD_MS + 500);
        _exit(9); /* it did not restart */
    }
    int st = -1;
    waitpid(pid, &st, 0);
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0, "the rescue restarts a remote that started without a screen");
    g_no_screen_mode = true;
    g_touch_enabled = false;
    g_gyro_enabled = false;
    load_settings_conf();
    CHECK(!g_no_screen_mode && g_touch_enabled, "after that start the screen and touch are on");
    CHECK(g_gyro_enabled, "and motion wake is as it was");

    /* Not paired and without a screen: 3 s pair, held on to 10 s the screen comes back */
    fflush(stdout);
    pid = fork();
    if (pid == 0) {
        g_no_screen_mode = true;
        g_fb_mem = NULL;
        g_pairing_state = 0;
        g_rf_link_connected = false;
        memset(g_paired_hub_addr, 0, sizeof(g_paired_hub_addr));
        g_current_view = VIEW_NOT_PAIRED;
        t0 = get_monotonic_ms();
        pair_combo_key_event(174, 1);
        pair_combo_key_event(139, 1);
        if (!pair_combo_check(t0 + PAIR_COMBO_HOLD_MS + 50) || g_pairing_state != 1) _exit(8); /* no pairing */
        if (pair_combo_check(t0 + RESCUE_COMBO_HOLD_MS - 500)) _exit(7);
        pair_combo_check(t0 + RESCUE_COMBO_HOLD_MS + 500);
        _exit(9); /* it did not restart */
    }
    st = -1;
    waitpid(pid, &st, 0);
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0, "not paired, no screen: the hold pairs, then turns the screen on");
    g_no_screen_mode = true;
    load_settings_conf();
    CHECK(!g_no_screen_mode, "and that is stored");

    /* 5. The "Remote not paired" screen offers the combo: it works there whatever the link says */
    g_pairing_state = 0;
    g_rf_link_connected = true;
    g_current_view = VIEW_NOT_PAIRED;
    t0 = get_monotonic_ms();
    pair_combo_key_event(174, 1);
    pair_combo_key_event(139, 1);
    CHECK(pair_combo_check(t0 + PAIR_COMBO_HOLD_MS + 50), "Exit + Menu pairs from the not-paired screen with the link flag set");
    rf_stop_pairing();
    pair_combo_key_event(174, 0);
    pair_combo_key_event(139, 0);

    usleep(1100000);
    g_rf_fd = -1;
    close(p[0]);
    close(p[1]);

    /* 6. After an unpair the radio can go on reporting the old Hub: that is no pairing */
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sv) != 0) return 1;
    const uint8_t old_hub[4] = {0x11, 0x22, 0x33, 0x44}, new_hub[4] = {0x55, 0x66, 0x77, 0x88};
    g_rf_link_connected = false;
    g_pairing_state = 0;
    memset(g_paired_hub_addr, 0, sizeof(g_paired_hub_addr));
    g_rf_fd = sv[0];
    pthread_t rx;
    if (pthread_create(&rx, NULL, rf_rx_worker, NULL) != 0) return 1;
    send_hub_addr(sv[1], old_hub);
    CHECK(is_remote_paired() && memcmp(g_paired_hub_addr, old_hub, 4) == 0, "a saved pairing counts before an unpair");
    rf_unpair();
    CHECK(!is_remote_paired(), "unpaired after rf_unpair()");
    send_hub_addr(sv[1], old_hub);
    CHECK(!is_remote_paired(), "the unpaired Hub's address does not make the remote paired again");
    send_hub_addr(sv[1], new_hub);
    CHECK(memcmp(g_paired_hub_addr, new_hub, 4) == 0, "another Hub's address is taken");
    memset(g_paired_hub_addr, 0, sizeof(g_paired_hub_addr));
    g_pairing_state = 2; /* paired with the same Hub again */
    send_hub_addr(sv[1], old_hub);
    CHECK(memcmp(g_paired_hub_addr, old_hub, 4) == 0, "the same Hub's address is taken once paired again");
    /* a pairing the radio accepted forgets the unpaired Hub: a later report while unlinked still counts */
    const uint8_t pair_ok[7] = {0x10, 0x01, 0x4A, 0x00, 0x00, 0x00, 0x00};
    rf_handle_pairing_event(pair_ok);
    g_rf_link_connected = false;
    g_pairing_state = 0;
    memset(g_paired_hub_addr, 0, sizeof(g_paired_hub_addr));
    send_hub_addr(sv[1], old_hub);
    CHECK(memcmp(g_paired_hub_addr, old_hub, 4) == 0, "the same Hub's address counts after a pairing, link down or not");
    g_running = false;
    send_hub_addr(sv[1], old_hub); /* ends the read */
    pthread_join(rx, NULL);
    g_rf_fd = -1;
    close(sv[0]);
    close(sv[1]);

    if (s_fail) {
        printf("[-] test_remote_pairing_entry: FAILED\n");
        return 1;
    }
    printf("[+] test_remote_pairing_entry: all checks passed\n");
    return 0;
}
