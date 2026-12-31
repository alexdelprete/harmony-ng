/* Unpairing on the remote: the pairing goes only once the Hub confirmed. The real remote_rf.c,
 * receive thread and pairing screen; the test is the CC2544 on a socket pair, with a Hub behind it
 * or none. */
#define _GNU_SOURCE
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

#include "remote_state.h"
#include "remote_rf.h"
#include "remote_rf_sync.h"
#include "remote_power.h"
#include "remote_ui.h"
#include "remote_i18n.h"
#include "wait_until.h"

static int s_fail;
#define CHECK(cond, ...) do { \
    if (!(cond)) { printf("FAIL (line %d): ", __LINE__); printf(__VA_ARGS__); printf("\n"); s_fail = 1; } \
} while (0)

static const uint8_t HUB_A[4] = {0x11, 0x22, 0x33, 0x44}, HUB_B[4] = {0x55, 0x66, 0x77, 0x88}, NO_HUB[4];
static int s_radio; /* the CC2544's side */

typedef struct {
    int notices;          /* unpair notices the remote sent */
    int clears;           /* writes that zero a pipe record */
    int clears_at_ack;    /* clears seen before the Hub answered */
    bool same_seq;
    uint8_t seq;
    uint64_t at_ms[64];
} seen_t;

static void hub_frame(uint8_t type, uint8_t seq, const uint8_t *payload, size_t len) {
    uint8_t p[32] = {0x20, 0x01, 0x12, 0x01, (uint8_t)(0x40 | (seq & 0x0F)), type};
    if (payload) memcpy(&p[7], payload, len);
    if (write(s_radio, p, sizeof(p)) != (ssize_t)sizeof(p)) perror("write");
}

/* Reads what the remote sends for ms, and on until done() holds (NULL: ms only; 10 s more at most) and
 * nothing came for 100 ms; the Hub ACKs the notice number ack_nr with ack_status (0: never) */
static seen_t listen_until(bool (*done)(void), int ms, int ack_nr, uint8_t seq_xor, uint8_t ack_status) {
    seen_t s = {.same_seq = true, .clears_at_ack = -1};
    uint64_t end = get_monotonic_ms() + (uint64_t)ms;
    for (;;) {
        uint64_t now = get_monotonic_ms();
        bool over = now >= end, was_done = over && done && done();
        struct pollfd pfd = {.fd = s_radio, .events = POLLIN};
        if (over && (!done || now >= end + 10000)) return s;
        if (poll(&pfd, 1, over ? 100 : (int)(end - now)) <= 0) {
            if (was_done) return s;
            continue;
        }
        uint8_t b[64];
        ssize_t n = read(s_radio, b, sizeof(b));
        if (n == 20 && b[0] == 0x11 && b[2] == 0x82 && b[3] == 0xB5) s.clears++;
        if (n != 32 || b[5] != RF_MSG_UNPAIR_NOTIFY) continue;
        if (s.notices == 0) s.seq = b[4] & 0x0F;
        else if ((b[4] & 0x0F) != s.seq) s.same_seq = false;
        if (s.notices < 64) s.at_ms[s.notices] = get_monotonic_ms();
        if (++s.notices == ack_nr) {
            s.clears_at_ack = s.clears;
            uint8_t ack[2] = {(uint8_t)(s.seq ^ seq_xor), ack_status};
            hub_frame(RF_MSG_ACK, s.seq, ack, sizeof(ack));
        }
    }
}

static seen_t listen_radio(int ms, int ack_nr, uint8_t seq_xor, uint8_t ack_status) {
    return listen_until(NULL, ms, ack_nr, seq_xor, ack_status);
}

static void pair_with(const uint8_t hub[4]) {
    g_unpair_step = UNPAIR_OFF;
    rf_forget_unpaired_hub();
    g_pairing_state = 2;
    g_rf_link_connected = true;
    g_is_syncing_config = g_is_ota_updating = false;
    g_notice_msg[0] = '\0';
    uint8_t pkt[20] = {0x11, 0xFF, 0x83, 0xB5, 0x20};
    memcpy(&pkt[12], hub, 4);
    if (write(s_radio, pkt, sizeof(pkt)) != (ssize_t)sizeof(pkt) || write(s_radio, "", 1) != 1) perror("write");
    /* the receive thread takes the byte after it only once it is through with the packet */
    int pending = 1;
    CHECK(WAIT_UNTIL(ioctl(g_rf_fd, FIONREAD, &pending) == 0 && pending == 0, 10000), "the address packet was not read");
    FILE *f = fopen(RF_CONFIG_FILE, "w");
    if (f) { fputs("{}", f); fclose(f); }
    ui_open_pairing_screen();
    listen_radio(20, 0, 0, 0); /* its queries */
}

static bool still_paired(void) {
    return is_remote_paired() && access(RF_CONFIG_FILE, F_OK) == 0 && memcmp(g_paired_hub_addr, NO_HUB, 4) != 0;
}

static bool unpaired(void) {
    return !is_remote_paired() && access(RF_CONFIG_FILE, F_OK) != 0 && g_current_view == VIEW_NOT_PAIRED &&
           g_unpair_step == UNPAIR_OFF;
}

static bool gave_up(void) { return g_unpair_step != UNPAIR_ASKING; }

int main(void) {
    g_screen_on = true;
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sv) != 0) return 1;
    g_rf_fd = sv[0];
    s_radio = sv[1];
    pthread_t rx;
    if (pthread_create(&rx, NULL, rf_rx_worker, NULL) != 0) return 1;

    /* 1. The Hub confirms the first notice: only then the pairing goes */
    pair_with(HUB_A);
    execute_pairing_menu_opt(0);
    CHECK(g_unpair_step == UNPAIR_CONFIRM && g_selected_pair_opt == 1, "the screen asks first, Cancel selected");
    execute_pairing_menu_opt(1);
    seen_t s = listen_radio(100, 0, 0, 0);
    CHECK(g_unpair_step == UNPAIR_OFF && s.notices == 0 && still_paired(), "Cancel sends nothing");
    execute_pairing_menu_opt(0);
    execute_pairing_menu_opt(0);
    CHECK(g_unpair_step == UNPAIR_ASKING && still_paired(), "the Hub is asked, nothing deleted yet");
    CHECK(remote_suspend_blocked(), "no suspend while the Hub is asked");
    CHECK(pair_opt_count() == 1, "one option at least: the keys count with it");
    execute_pairing_menu_opt(0);
    CHECK(g_unpair_step == UNPAIR_ASKING, "OK does nothing while the Hub is asked");
    s = listen_until(unpaired, 700, 1, 0, 0);
    CHECK(s.notices >= 1 && s.clears_at_ack == 0 && s.clears == 2, "cleared after the ACK: %d notices, clears %d then %d",
          s.notices, s.clears_at_ack, s.clears);
    CHECK(unpaired(), "unpaired once the Hub confirmed");
    CHECK(!remote_suspend_blocked(), "suspend allowed again");

    /* 2. The first notices are lost. The first repeats come within the Hub's 30 ms. Up to 15 goes: the
     * times are real ones, a busy machine is late now and then */
    for (int go = 0; go < 15; go++) {
        pair_with(HUB_A);
        rf_unpair_ask_hub();
        s = listen_until(unpaired, 1500, 5, 0, 0);
        if (s.notices == 5 && s.at_ms[2] - s.at_ms[0] < 30 && s.at_ms[4] - s.at_ms[3] >= 280 &&
            s.at_ms[4] - s.at_ms[3] < 450) break;
    }
    CHECK(s.notices == 5 && s.same_seq && s.clears_at_ack == 0, "repeated with one number until the ACK: %d", s.notices);
    CHECK(s.at_ms[2] - s.at_ms[0] < 30, "the third notice after %d ms", (int)(s.at_ms[2] - s.at_ms[0]));
    CHECK(s.at_ms[4] - s.at_ms[3] >= 280 && s.at_ms[4] - s.at_ms[3] < 450, "then every 300 ms: %d ms",
          (int)(s.at_ms[4] - s.at_ms[3]));
    CHECK(unpaired(), "unpaired after a late ACK");

    /* 3. ACKs that are not the Hub's yes, then no answer: nothing is deleted. Try again, and the
     * user leaves the screen: the same, told by a notice */
    pair_with(HUB_A);
    uint64_t asked = get_monotonic_ms();
    rf_unpair_ask_hub();
    s = listen_radio(700, 1, 0x05, 0);
    CHECK(g_unpair_step == UNPAIR_ASKING && still_paired(), "the ACK of another frame confirms nothing");
    s = listen_radio(700, 1, 0, 1);
    CHECK(g_unpair_step == UNPAIR_ASKING && still_paired(), "a refusal confirms nothing");
    seen_t rest = listen_until(gave_up, 3000, 0, 0, 0);
    asked = get_monotonic_ms() - asked;
    CHECK(g_unpair_step == UNPAIR_NO_ANSWER && g_selected_pair_opt == 1, "no answer: step %d", (int)g_unpair_step);
    CHECK(still_paired() && s.clears == 0 && rest.clears == 0, "no answer deletes nothing");
    CHECK(rest.notices >= 5 && rest.notices <= 14 && asked >= 5000 && asked < 10000,
          "asked for about 5 s: %d more notices, %d ms", rest.notices, (int)asked);
    execute_pairing_menu_opt(1);
    CHECK(g_unpair_step == UNPAIR_ASKING, "Try again asks again");
    ui_go_back();
    CHECK(g_current_view == VIEW_SETTINGS && g_unpair_step == UNPAIR_ASKING, "Back leaves, the question goes on");
    ui_open_pairing_screen();
    CHECK(g_unpair_step == UNPAIR_ASKING, "and is there when the screen opens again");
    ui_go_back();
    s = listen_until(gave_up, 4500, 0, 0, 0);
    CHECK(g_unpair_step == UNPAIR_OFF && still_paired() && s.clears == 0, "still paired after the second try");
    CHECK(s.notices >= 8 && s.notices <= 20, "%d notices in 5 s", s.notices);
    CHECK(strcmp(g_notice_msg, tr(STR_UNPAIR_NO_ANSWER)) == 0, "the notice says so: \"%s\"", g_notice_msg);

    /* 4. Unpair anyway asks once more, with Cancel under it; then it does not wait for the Hub */
    pair_with(HUB_A);
    g_unpair_step = UNPAIR_NO_ANSWER;
    int anyway_y = pair_opt_y(0);
    execute_pairing_menu_opt(0);
    CHECK(g_unpair_step == UNPAIR_FORCE && g_selected_pair_opt == 0 && pair_opt_y(0) == anyway_y, "asked once more");
    execute_pairing_menu_opt(0);
    CHECK(g_unpair_step == UNPAIR_OFF && still_paired(), "a second tap at the same place cancels");
    g_unpair_step = UNPAIR_FORCE;
    execute_pairing_menu_opt(1);
    s = listen_until(unpaired, 100, 0, 0, 0);
    CHECK(unpaired() && s.notices == 1 && s.clears == 2, "unpaired without the Hub: %d notices, %d clears", s.notices, s.clears);

    /* 5. Not during a config sync or an update, nor without a radio */
    for (int i = 0; i < 6; i++) {
        pair_with(HUB_A);
        if (i / 2 == 0) g_is_syncing_config = true;
        if (i / 2 == 1) g_is_ota_updating = true;
        if (i / 2 == 2) g_rf_fd = -1;
        g_unpair_step = i % 2 ? UNPAIR_FORCE : UNPAIR_CONFIRM;
        execute_pairing_menu_opt(i % 2);
        s = listen_radio(60, 0, 0, 0);
        CHECK(g_unpair_step == UNPAIR_OFF && still_paired() && s.notices == 0 && g_notice_msg[0], "refused with a notice (%d)", i);
        g_rf_fd = sv[0];
    }

    /* 6. The Hub's own notice: taken from this remote's Hub and from an older one that names none,
     * not from another Hub */
    pair_with(HUB_B);
    hub_frame(RF_MSG_UNPAIR_NOTIFY, 1, HUB_A, 4);
    s = listen_radio(300, 0, 0, 0);
    CHECK(still_paired() && s.clears == 0, "the notice of another Hub is ignored");
    hub_frame(RF_MSG_UNPAIR_NOTIFY, 2, HUB_B, 4);
    listen_until(unpaired, 300, 0, 0, 0);
    CHECK(unpaired(), "the notice of its own Hub unpairs");
    pair_with(HUB_B);
    hub_frame(RF_MSG_UNPAIR_NOTIFY, 3, NO_HUB, 4);
    listen_until(unpaired, 300, 0, 0, 0);
    CHECK(unpaired(), "a notice without an address unpairs");
    pair_with(HUB_A);
    memcpy(g_paired_hub_addr, HUB_B, 4); /* a time sync of an old Hub that did not know its address */
    hub_frame(RF_MSG_UNPAIR_NOTIFY, 4, HUB_A, 4);
    listen_until(unpaired, 300, 0, 0, 0);
    CHECK(unpaired(), "the address the radio holds counts");
    pair_with(HUB_A);
    memset(g_paired_hub_addr, 0, 4);
    rf_forget_bonded_hub();
    hub_frame(RF_MSG_UNPAIR_NOTIFY, 5, HUB_B, 4);
    listen_until(unpaired, 300, 0, 0, 0);
    CHECK(unpaired(), "taken while the remote knows no Hub address");

    /* a pairing with another Hub: the bond of the old one no longer counts */
    pair_with(HUB_A);
    const uint8_t pair_ok[7] = {0x10, 0x01, 0x4A, 0x00, 0x00, 0x00, 0x00};
    rf_handle_pairing_event(pair_ok);
    memcpy(g_paired_hub_addr, HUB_B, 4);
    CHECK(rf_unpair_is_from_our_hub(HUB_B) && !rf_unpair_is_from_our_hub(HUB_A), "the new Hub, not the old one");

    /* 7. The Hub unpairs this remote while it is asked: done, and no "did not answer" after it */
    pair_with(HUB_A);
    rf_unpair_ask_hub();
    listen_radio(100, 0, 0, 0);
    hub_frame(RF_MSG_UNPAIR_NOTIFY, 6, HUB_A, 4);
    listen_until(unpaired, 900, 0, 0, 0);
    s = listen_radio(500, 0, 0, 0);
    CHECK(unpaired() && s.notices == 0, "the Hub's unpair ends the question");
    CHECK(strcmp(g_notice_msg, tr(STR_NOTICE_HUB_UNPAIRED)) == 0, "the notice says who did it: \"%s\"", g_notice_msg);

    g_running = false;
    hub_frame(RF_MSG_ACK, 0, NULL, 0); /* ends the read */
    pthread_join(rx, NULL);
    g_rf_fd = -1;
    close(sv[0]);
    close(sv[1]);
    printf(s_fail ? "[-] test_remote_unpair: FAILED\n" : "[+] test_remote_unpair: the pairing goes only with the Hub's yes, or the user's\n");
    return s_fail;
}
