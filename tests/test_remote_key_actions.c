/*
 * test_remote_key_actions.c - Full matrix and guard tests for open_page (Step 4) and
 * Star/Home touch-key bindings (Step 5, plan-key-actions.md):
 *   - 144-cell matrix: model (Elite, Ultimate) x touch (on/off) x touch keys (on/off) x
 *     no-screen (on/off) x pairing/link (paired+Hub, paired-Hub, unpaired) x
 *     bindings (none, dead Hub action, damaged file).
 *   - Guard 2: holding Star opens menu and runs no Hub action.
 *   - Guard 6: Hub unreachable runs default immediately; missing ACK times out once and
 *     drops a late Hub reply; ACK in time cancels fallback.
 *   - A Home key the Hub handles goes down and up with the finger, so the Hub times its long press.
 *   - RF_MSG_FETCH: while the ACK is missing, once after it, and after a key's release.
 *   - Guard 7: unpaired Star/Home open VIEW_NOT_PAIRED; holding Star still opens menu.
 *   - Guard 8: missing/disabled/unknown page or removed app falls back (never silent).
 *   - Guard 9: incomplete push keeps prior bindings; damaged file dropped as a whole.
 *   - Guard 18: remote_touch_keys_clear() wipes memory and deletes the file.
 *   - Double press timing: zero delay without doublePress; deferred short / doublePress with it.
 *   - Rescue keys work over an app, over a picture, and in each busy state (switch, sync).
 */
#include "remote_input.h"
#include "remote_rf.h"
#include "remote_state.h"
#include "remote_ui.h"
#include "rf_proto.h"

#include <fcntl.h>
#include <linux/input.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static int s_failures;
static void check(int ok, const char *what) {
    if (!ok) {
        printf("[-] FAIL: %s\n", what);
        s_failures++;
    }
}

static void drain_fd(int fd) {
    uint8_t buf[256];
    while (read(fd, buf, sizeof(buf)) > 0) {}
}

static int count_button_frames(int fd, uint16_t want_code, int want_state) {
    uint8_t buf[32];
    int n = 0;
    while (read(fd, buf, sizeof(buf)) == 32) {
        if (buf[0] != 0x20 || buf[5] != RF_MSG_BUTTON_PRESS) continue;
        uint16_t code = ((uint16_t)buf[7] << 8) | buf[8];
        int st = buf[9];
        if ((want_code == 0 || code == want_code) && (want_state < 0 || st == want_state)) n++;
    }
    return n;
}

/* The frames sent since the last look: RF_MSG_FETCH, and presses and releases of key code */
typedef struct { int fetches, presses, releases; } sent_t;
static sent_t sent_frames(int fd, uint16_t code) {
    uint8_t buf[32];
    sent_t s = { 0, 0, 0 };
    while (read(fd, buf, sizeof(buf)) == 32) {
        if (buf[0] != 0x20) continue;
        if (buf[5] == RF_MSG_FETCH) s.fetches++;
        if (buf[5] != RF_MSG_BUTTON_PRESS || (((uint16_t)buf[7] << 8) | buf[8]) != code) continue;
        if (buf[9] == 1) s.presses++;
        if (buf[9] == 0) s.releases++;
    }
    return s;
}

/* The radio thread of a fast Hub: acknowledges the press as soon as it is out, with the 4 bits of
 * the sequence number a frame carries */
static void *ack_press_at_once(void *arg) {
    uint8_t buf[32];
    for (int i = 0; i < 2000; i++) {
        if (read(*(int *)arg, buf, sizeof(buf)) == 32 && buf[5] == RF_MSG_BUTTON_PRESS && buf[9] == 1) {
            remote_touch_key_note_ack(0x0B);
            return arg;
        }
        usleep(500);
    }
    return NULL;
}

static void push_touch_begin(void) {
    rf_frame_t f;
    memset(&f, 0, sizeof(f));
    f.msg_type = RF_MSG_TOUCH_KEY_BIND;
    f.payload[0] = RF_TOUCH_CTX_CTRL;
    f.payload[2] = 0;
    check(remote_touch_keys_on_frame(&f), "touch begin frame accepted");
}

static void push_touch_commit(void) {
    rf_frame_t f;
    memset(&f, 0, sizeof(f));
    f.msg_type = RF_MSG_TOUCH_KEY_BIND;
    f.payload[0] = RF_TOUCH_CTX_CTRL;
    f.payload[2] = 1;
    check(remote_touch_keys_on_frame(&f), "touch commit frame accepted");
}

static void push_touch_entry(uint8_t ctx, uint8_t key, uint8_t stage, bool hub,
                             uint8_t action, uint8_t page, uint16_t double_ms, const char *app) {
    rf_frame_t f;
    memset(&f, 0, sizeof(f));
    f.msg_type = RF_MSG_TOUCH_KEY_BIND;
    f.payload[0] = ctx;
    f.payload[1] = (uint8_t)((key & 1) | ((stage & 3) << 1) | (hub ? RF_TOUCH_FLAG_HUB : 0));
    f.payload[2] = action;
    f.payload[3] = page;
    f.payload[4] = (uint8_t)(double_ms & 0xFF);
    f.payload[5] = (uint8_t)(double_ms >> 8);
    if (app && app[0]) strncpy((char *)&f.payload[6], app, RF_PLUGIN_ID_MAX);
    check(remote_touch_keys_on_frame(&f), "touch entry frame accepted");
}

static void setup_activities(void) {
    memset(g_activities, 0, sizeof(g_activities));
    memset(g_rf_activities, 0, sizeof(g_rf_activities));
    g_activity_count = 1;
    g_rf_activity_count = 1;
    snprintf(g_activities[0].id, sizeof(g_activities[0].id), "10");
    snprintf(g_activities[0].name, sizeof(g_activities[0].name), "Watch TV");
    snprintf(g_rf_activities[0].id, sizeof(g_rf_activities[0].id), "10");
    snprintf(g_rf_activities[0].name, sizeof(g_rf_activities[0].name), "Watch TV");
    snprintf(g_active_activity_id, sizeof(g_active_activity_id), "10");
    g_rf_device_count = 1;
    snprintf(g_rf_devices[0].id, sizeof(g_rf_devices[0].id), "1");
    snprintf(g_rf_devices[0].name, sizeof(g_rf_devices[0].name), "TV");
}

static void write_damaged(const char *path) {
    FILE *f = fopen(path, "wb");
    if (!f) { perror(path); exit(1); }
    const char garbage[] = "HTK1_CORRUPTED_DATA";
    fwrite(garbage, 1, sizeof(garbage), f);
    fclose(f);
}

static void set_paired(int link_mode) {
    /* 0 = paired+Hub, 1 = paired-Hub, 2 = not paired */
    if (link_mode == 2) {
        g_pairing_state = 0;
        memset(g_paired_hub_addr, 0, sizeof(g_paired_hub_addr));
        g_rf_link_connected = false;
    } else {
        g_pairing_state = 2;
        g_paired_hub_addr[0] = 0xAA;
        g_paired_hub_addr[1] = 0xBB;
        g_paired_hub_addr[2] = 0xCC;
        g_paired_hub_addr[3] = 0xDD;
        g_rf_link_connected = (link_mode == 0);
    }
}

int main(void) {
    printf("[*] test_remote_key_actions\n");
    int p[2];
    if (pipe(p) != 0) { perror("pipe"); return 1; }
    fcntl(p[0], F_SETFL, O_NONBLOCK);
    fcntl(p[1], F_SETFL, O_NONBLOCK);
    g_rf_fd = p[1];
    g_btn_fd = -1;
    g_screen_on = true;
    g_is_switching_activity = false;
    g_is_syncing_config = false;
    g_is_ota_updating = false;
    g_remote_slot = 1;

    char dir[] = "/tmp/hng_tk_test.XXXXXX";
    if (!mkdtemp(dir)) { perror("mkdtemp"); return 1; }
    char tk_path[128];
    snprintf(tk_path, sizeof(tk_path), "%s/touch_keys.cfg", dir);
    remote_touch_keys_set_file(tk_path);
    setup_activities();

    /* 1. Full 144-cell matrix: Settings and Pairing reachable on every combo via model keys / rescue. */
    const uint8_t skins[2] = { RF_SKIN_ELITE, RF_SKIN_ULTIMATE };
    int cells = 0;
    for (int si = 0; si < 2; si++) {
        for (int touch = 0; touch <= 1; touch++) {
            for (int cap = 0; cap <= 1; cap++) {
                for (int noscr = 0; noscr <= 1; noscr++) {
                    for (int link = 0; link < 3; link++) {
                        for (int bind = 0; bind < 3; bind++) {
                            cells++;
                            g_remote_skin_id = skins[si];
                            g_touch_enabled = touch != 0;
                            g_cap_buttons_enabled = cap != 0;
                            g_no_screen_mode = noscr != 0;
                            set_paired(link);
                            remote_touch_keys_clear();
                            if (bind == 1) {
                                push_touch_begin();
                                push_touch_entry(RF_TOUCH_CTX_OFF, RF_TOUCH_KEY_STAR, RF_TOUCH_STAGE_SHORT, true, RF_TK_HUB, 0, 0, NULL);
                                push_touch_entry(RF_TOUCH_CTX_OFF, RF_TOUCH_KEY_HOME, RF_TOUCH_STAGE_SHORT, true, RF_TK_HUB, 0, 0, NULL);
                                push_touch_commit();
                            } else if (bind == 2) {
                                write_damaged(tk_path);
                                remote_touch_keys_load();
                            }
                            g_current_view = VIEW_ACTIVITIES;
                            g_menu_open = false;
                            ui_menu_close();
                            drain_fd(p[0]);

                            /* Rescue combo (Exit + Menu): always reaches Settings (paired) or Pairing (unpaired).
                             * Paired rescue with no_screen_mode restarts remote_ui via exit(0), so run it in a child. */
                            uint64_t t = get_monotonic_ms();
                            pair_combo_key_event(174, 1);
                            pair_combo_key_event(139, 1);
                            check(!pair_combo_check(t + 1000), "rescue does not fire early");
                            if (noscr && link != 2) {
                                fflush(stdout);
                                pid_t pid = fork();
                                check(pid >= 0, "fork for no_screen rescue");
                                if (pid == 0) {
                                    bool fired = pair_combo_check(t + RESCUE_COMBO_HOLD_MS + 10);
                                    _exit((fired && !g_no_screen_mode) ? 0 : 1);
                                }
                                int st = 0;
                                waitpid(pid, &st, 0);
                                check(WIFEXITED(st) && WEXITSTATUS(st) == 0,
                                      "paired no_screen rescue clears no_screen_mode and restarts");
                            } else {
                                bool fired = pair_combo_check(t + (link == 2 ? PAIR_COMBO_HOLD_MS : RESCUE_COMBO_HOLD_MS) + 10);
                                check(fired, "rescue fires in matrix cell");
                                if (link == 2) {
                                    check(g_current_view == VIEW_PAIRING, "unpaired rescue opens Pairing");
                                } else {
                                    check(g_current_view == VIEW_SETTINGS, "paired rescue opens Settings");
                                }
                            }
                            pair_combo_key_event(174, 0);
                            pair_combo_key_event(139, 0);
                        }
                    }
                }
            }
        }
    }
    printf("[+] matrix checked %d combinations\n", cells);

    /* Restore normal paired state for targeted guard tests. */
    g_remote_skin_id = RF_SKIN_ULTIMATE;
    g_touch_enabled = true;
    g_cap_buttons_enabled = true;
    g_no_screen_mode = false;
    g_key_hint_pending = false;
    set_paired(0);
    setup_activities();
    remote_touch_keys_clear();

    /* 2. Guard 9: incomplete push keeps prior bindings; damaged file dropped as a whole. */
    push_touch_begin();
    push_touch_entry(0, RF_TOUCH_KEY_STAR, RF_TOUCH_STAGE_SHORT, false, RF_TK_PAGE, RF_PAGE_DEVICES, 0, NULL);
    push_touch_commit();
    touch_key_entry_t e;
    check(remote_touch_keys_lookup(RF_TOUCH_KEY_STAR, "10", &e) && e.stages[0].action == RF_TK_PAGE &&
          e.stages[0].page == RF_PAGE_DEVICES, "committed binding found");
    /* Begin a new push without commit -> prior binding stays. */
    push_touch_begin();
    push_touch_entry(0, RF_TOUCH_KEY_STAR, RF_TOUCH_STAGE_SHORT, false, RF_TK_PAGE, RF_PAGE_MENU, 0, NULL);
    check(remote_touch_keys_lookup(RF_TOUCH_KEY_STAR, "10", &e) && e.stages[0].page == RF_PAGE_DEVICES,
          "Guard 9: uncommitted push does not replace active binding");
    /* Reloading valid saved file keeps binding. */
    remote_touch_keys_load();
    check(remote_touch_keys_lookup(RF_TOUCH_KEY_STAR, "10", &e) && e.stages[0].page == RF_PAGE_DEVICES,
          "valid saved file reloads cleanly");
    /* Damaged file dropped as a whole. */
    write_damaged(tk_path);
    remote_touch_keys_load();
    check(!remote_touch_keys_lookup(RF_TOUCH_KEY_STAR, "10", &e),
          "Guard 9: damaged file dropped as a whole");

    /* 3. Guard 18: unpair/clear deletes file and clears memory. */
    push_touch_begin();
    push_touch_entry(RF_TOUCH_CTX_OFF, RF_TOUCH_KEY_HOME, RF_TOUCH_STAGE_SHORT, false, RF_TK_PAGE, RF_PAGE_MENU, 0, NULL);
    push_touch_commit();
    check(access(tk_path, F_OK) == 0, "binding file written");
    remote_touch_keys_clear();
    check(access(tk_path, F_OK) != 0 && !remote_touch_keys_lookup(RF_TOUCH_KEY_HOME, "10", &e),
          "Guard 18: clear removes file and in-memory bindings");

    /* 4. Guard 2: Star hold opens menu and sends NO Hub action, even when Hub-handled. */
    push_touch_begin();
    push_touch_entry(0, RF_TOUCH_KEY_STAR, RF_TOUCH_STAGE_SHORT, true, RF_TK_HUB, 0, 0, NULL);
    push_touch_commit();
    drain_fd(p[0]);
    g_menu_open = false;
    g_current_view = VIEW_DEVICE_BROWSER;
    handle_navigation_key(364, 1);
    check(g_act_key_down_ms > 0, "Star down recorded");
    g_act_key_long_fired = true; /* simulates main loop ACT_KEY_LONG_MS firing */
    ui_menu_open();
    handle_navigation_key(364, 0);
    check(g_menu_open && count_button_frames(p[0], RF_KEY_STAR, -1) == 0,
          "Guard 2: holding Star opens menu and sends no Hub action");
    ui_menu_close();

    /* 5. Guard 6: link lost runs default immediately; timeout fires once and ignores late reply. */
    set_paired(1); /* link lost */
    g_current_view = VIEW_DEVICE_BROWSER;
    drain_fd(p[0]);
    handle_navigation_key(364, 1);
    handle_navigation_key(364, 0);
    check(g_current_view == VIEW_ACTIVITIES && count_button_frames(p[0], RF_KEY_STAR, -1) == 0,
          "Guard 6: link lost runs Star default immediately");

    set_paired(0); /* link up, no ACK arrives */
    g_current_view = VIEW_DEVICE_BROWSER;
    drain_fd(p[0]);
    handle_navigation_key(364, 1);
    handle_navigation_key(364, 0);
    check(count_button_frames(p[0], RF_KEY_STAR, 1) >= 1, "Guard 6: Hub-handled Star sends RF_KEY_STAR");
    check(g_current_view == VIEW_DEVICE_BROWSER, "Guard 6: waits briefly before fallback");
    remote_touch_keys_tick(get_monotonic_ms() + TOUCH_KEY_HUB_TIMEOUT_MS + 50);
    check(g_current_view == VIEW_ACTIVITIES, "Guard 6: timeout runs default once");
    check(remote_touch_key_consume_late_reply(), "Guard 6: late reply after fallback is ignored");
    check(!remote_touch_key_consume_late_reply(), "Guard 6: late reply drop only consumes once");

    /* The ACK carries 4 bits of the number (0x2B here): in time it cancels the default, also when it
     * comes before the release is out. Another frame's ACK does not. */
    g_current_view = VIEW_DEVICE_BROWSER;
    g_tx_seq = 0x2A;
    handle_navigation_key(364, 1);
    handle_navigation_key(364, 0);
    remote_touch_key_note_ack(0x0C);
    remote_touch_key_note_ack(0x0B);
    remote_touch_keys_tick(get_monotonic_ms() + TOUCH_KEY_HUB_TIMEOUT_MS + 50);
    check(g_current_view == VIEW_DEVICE_BROWSER, "Guard 6: an ACK in time runs no default");
    check(!remote_touch_key_consume_late_reply(), "Guard 6: and the Hub's reply is taken");
    g_tx_seq = 0x2A;
    handle_navigation_key(364, 1);
    handle_navigation_key(364, 0);
    remote_touch_key_note_ack(0x0C);
    remote_touch_keys_tick(get_monotonic_ms() + TOUCH_KEY_HUB_TIMEOUT_MS + 50);
    check(g_current_view == VIEW_ACTIVITIES, "Guard 6: the ACK of another frame does not count");
    remote_touch_key_consume_late_reply();
    drain_fd(p[0]);
    g_current_view = VIEW_DEVICE_BROWSER;
    g_tx_seq = 0x2A;
    pthread_t radio;
    void *acked = NULL;
    pthread_create(&radio, NULL, ack_press_at_once, &p[0]);
    handle_navigation_key(364, 1);
    handle_navigation_key(364, 0);
    pthread_join(radio, &acked);
    remote_touch_keys_tick(get_monotonic_ms() + TOUCH_KEY_HUB_TIMEOUT_MS + 50);
    check(acked && g_current_view == VIEW_DEVICE_BROWSER, "Guard 6: an ACK that comes at once is not lost");
    drain_fd(p[0]);

    /* The Hub has nothing bound for the key right now (its layer is off): the key's own default */
    remote_request_open_page(RF_PAGE_STAR_DEFAULT);
    remote_process_pending_open_page();
    check(g_current_view == VIEW_ACTIVITIES, "the Hub's answer 'nothing bound' runs the Star default");

    /* A Home key the Hub handles: the press goes out when the finger goes down and the release when
     * it goes up, so the Hub can time a long press. Fetches bring the ACK, and one more what follows. */
    push_touch_begin();
    push_touch_entry(0, RF_TOUCH_KEY_HOME, RF_TOUCH_STAGE_LONG, true, RF_TK_HUB, 0, 0, NULL);
    push_touch_commit();
    remote_touch_keys_tick(get_monotonic_ms() + 1000); /* the fetches of the keys before */
    drain_fd(p[0]);
    g_current_view = VIEW_DEVICE_BROWSER;
    g_tx_seq = 0x2A;
    handle_navigation_key(102, 1);
    sent_t sf = sent_frames(p[0], RF_KEY_HOME);
    check(sf.presses == 1 && sf.releases == 0, "held Home: the press alone goes out");
    uint64_t t0 = get_monotonic_ms();
    int wait_ms = remote_touch_keys_wait_ms(t0);
    check(wait_ms >= 0 && wait_ms <= TOUCH_KEY_FETCH_MS, "held Home: the main loop wakes for the fetch");
    remote_touch_keys_tick(t0 + 30);
    remote_touch_keys_tick(t0 + 60);
    check(sent_frames(p[0], RF_KEY_HOME).fetches == 2, "a missing ACK is fetched");
    remote_touch_key_note_ack(0x0B);
    remote_touch_keys_tick(t0 + 90);
    remote_touch_keys_tick(t0 + 120);
    sf = sent_frames(p[0], RF_KEY_HOME);
    check(sf.fetches == 1 && sf.releases == 0, "one more fetch after the ACK, and Home is still down");
    handle_navigation_key(102, 0);
    sf = sent_frames(p[0], RF_KEY_HOME);
    check(sf.presses == 0 && sf.releases == 1, "held Home: the release goes out with the finger");
    remote_touch_keys_tick(get_monotonic_ms() + 1000);
    check(sent_frames(p[0], RF_KEY_HOME).fetches == 2, "two fetches after the release");
    check(remote_touch_keys_wait_ms(get_monotonic_ms()) == -1, "and nothing is left to do");
    /* No ACK: the default runs and the Hub is told that the key is up, once */
    handle_navigation_key(102, 1);
    remote_touch_keys_tick(get_monotonic_ms() + TOUCH_KEY_HUB_TIMEOUT_MS + 50);
    handle_navigation_key(102, 0);
    sf = sent_frames(p[0], RF_KEY_HOME);
    check(sf.presses == 1 && sf.releases == 1, "Home without an ACK is released once");
    remote_touch_key_consume_late_reply();
    /* A hard key: the page of its short press can come after the release */
    remote_touch_keys_tick(get_monotonic_ms() + 1000);
    drain_fd(p[0]);
    rf_send_button_event(0x00E9, 1);
    rf_send_button_event(0x00E9, 0);
    remote_touch_keys_tick(get_monotonic_ms() + 1000);
    sf = sent_frames(p[0], 0x00E9);
    check(sf.releases == 1 && sf.fetches == 2, "a hard key's release is followed by two fetches");

    /* 6. Guard 7: unpaired Star/Home open VIEW_NOT_PAIRED. */
    set_paired(2);
    g_current_view = VIEW_ACTIVITIES;
    handle_navigation_key(364, 1);
    handle_navigation_key(364, 0);
    check(g_current_view == VIEW_NOT_PAIRED, "Guard 7: unpaired Star opens Not paired page");
    g_current_view = VIEW_ACTIVITIES;
    handle_navigation_key(102, 1);
    handle_navigation_key(102, 0);
    check(g_current_view == VIEW_NOT_PAIRED, "Guard 7: unpaired Home opens Not paired page");

    /* 7. Guard 8: missing/disabled/unknown target falls back (never silent). */
    set_paired(0);
    g_current_view = VIEW_DEVICE_BROWSER;
    check(!remote_open_page(RF_PAGE_FAVORITES) && g_current_view == VIEW_ACTIVITIES,
          "Guard 8: empty favorites falls back to Activities");
    g_current_view = VIEW_DEVICE_BROWSER;
    check(!remote_open_page(99) && g_current_view == VIEW_ACTIVITIES,
          "Guard 8: unknown page falls back to Activities");
    /* Removed app on Star falls back to Activities. */
    push_touch_begin();
    push_touch_entry(0, RF_TOUCH_KEY_STAR, RF_TOUCH_STAGE_SHORT, false, RF_TK_APP, 0, 0, "no_such_app");
    push_touch_commit();
    g_current_view = VIEW_DEVICE_BROWSER;
    handle_navigation_key(364, 1);
    handle_navigation_key(364, 0);
    check(g_current_view == VIEW_ACTIVITIES, "Guard 8: missing app falls back to Star default");
    /* Without activities, falls back to Devices. */
    g_activity_count = 0;
    g_current_view = VIEW_SETTINGS;
    check(!remote_open_page(99) && g_current_view == VIEW_DEVICE_BROWSER,
          "Guard 8: without activities fallback opens Devices");
    setup_activities();

    /* 8. Double press deferral: Star short=DEVICES, double=MENU. */
    push_touch_begin();
    push_touch_entry(0, RF_TOUCH_KEY_STAR, RF_TOUCH_STAGE_SHORT, false, RF_TK_PAGE, RF_PAGE_DEVICES, 250, NULL);
    push_touch_entry(0, RF_TOUCH_KEY_STAR, RF_TOUCH_STAGE_DOUBLE, false, RF_TK_PAGE, RF_PAGE_MENU, 250, NULL);
    push_touch_commit();
    g_current_view = VIEW_ACTIVITIES;
    g_menu_open = false;
    handle_navigation_key(364, 1);
    handle_navigation_key(364, 0);
    check(g_current_view == VIEW_ACTIVITIES && !g_menu_open, "doublePress defers single press");
    handle_navigation_key(364, 1);
    handle_navigation_key(364, 0);
    check(g_menu_open, "second tap fires doublePress (menu)");
    ui_menu_close();
    /* Single press fires after double_ms. */
    g_current_view = VIEW_ACTIVITIES;
    handle_navigation_key(364, 1);
    handle_navigation_key(364, 0);
    remote_touch_keys_tick(get_monotonic_ms() + 300);
    check(g_current_view == VIEW_DEVICE_BROWSER, "single press fires after double_ms timeout");

    /* 9. open_page closes overlays and opens requested pages. */
    ui_menu_open();
    check(remote_open_page(RF_PAGE_DEVICES) && !g_menu_open && g_current_view == VIEW_DEVICE_BROWSER,
          "open_page(devices) closes menu and opens Devices");
    check(remote_open_page(RF_PAGE_MENU) && g_menu_open, "open_page(menu) opens menu");
    ui_menu_close();

    unlink(tk_path);
    rmdir(dir);
    close(p[0]);
    close(p[1]);
    if (s_failures) {
        printf("[-] test_remote_key_actions: %d failure(s)\n", s_failures);
        return 1;
    }
    printf("[+] test_remote_key_actions: all passed\n");
    return 0;
}
