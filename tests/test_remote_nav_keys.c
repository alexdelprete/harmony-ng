/*
 * test_remote_nav_keys.c - The physical navigation keys of the touch remotes, per activity: the
 * Hub sends each context's keys in RF_MSG_ACT_FLAGS (RF_ACT_FLAG_NAV_KEYS, context "-1" with no
 * activity running), and a key with a role drives the screen in that context only. Without touch,
 * and in Settings and Pairing, a role without a key takes its old Physical Button Nav key, or one of
 * the D-pad, OK and Back: no configuration leaves a model without a key for a role. The old
 * switch (RF_NAV_KEYS_LEGACY) gives the old keys everywhere. A switch armed by the Select key names
 * that key in its prompt; one armed by a tap asks for another tap.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <linux/input.h>

#include "remote/remote_state.h"
#include "remote/remote_ui.h"
#include "remote/remote_i18n.h"
#include "remote/remote_input.h"
#include "remote/remote_rf.h"
#include "remote/remote_rf_sync.h"
#include "rf_proto.h"

static int s_failures = 0;

#define CHECK(cond, msg) do { \
    if (cond) printf("  [ok] %s\n", msg); \
    else { printf("  [FAIL] %s\n", msg); s_failures++; } \
} while (0)

/* RF_MSG_ACT_FLAGS for a context, with its six keys (RF_NAV_ROLE_* order), or none */
static void hub_act_flags(const char *ctx, const uint16_t *keys) {
    static uint8_t seq = 1;
    uint8_t p[25] = {0};
    strncpy((char *)p, ctx, 11);
    if (keys) {
        p[12] = RF_ACT_FLAG_NAV_KEYS;
        for (int r = 0; r < RF_NAV_ROLE_COUNT; r++) {
            p[13 + 2 * r] = (uint8_t)(keys[r] >> 8);
            p[14 + 2 * r] = (uint8_t)(keys[r] & 0xFF);
        }
    }
    rf_frame_t f;
    rf_build_frame(&f, 1, RF_MSG_ACT_FLAGS, seq++, RF_FLAG_ACK_REQ, p, 25);
    handle_hub_frame_remote(&f);
    g_is_syncing_config = false; /* a chunk outside a push marks a sync; the test has no CONFIG_END */
}

static void add_activity(int i, const char *id, const char *name) {
    memset(&g_rf_activities[i], 0, sizeof(g_rf_activities[i]));
    snprintf(g_rf_activities[i].id, sizeof(g_rf_activities[i].id), "%s", id);
    snprintf(g_rf_activities[i].name, sizeof(g_rf_activities[i].name), "%s", name);
    memset(&g_activities[i], 0, sizeof(g_activities[i]));
    snprintf(g_activities[i].id, sizeof(g_activities[i].id), "%s", id);
    snprintf(g_activities[i].name, sizeof(g_activities[i].name), "%s", name);
}

static void run(const char *id) {
    snprintf(g_active_activity_id, sizeof(g_active_activity_id), "%s", id);
}

/* The keys of the keypad (msp430_keymap in build/kernel6_remote/drivers/harmony_msp430.c) */
static const int s_keypad[] = {
    KEY_POWER, KEY_REWIND, KEY_RECORD, KEY_LEFT, KEY_OK, KEY_RIGHT, KEY_PLAY, KEY_PAUSE,
    KEY_VOLUMEDOWN, KEY_DOWN, KEY_CHANNELDOWN, KEY_FORWARD, KEY_STOP, KEY_RED, KEY_GREEN,
    KEY_YELLOW, KEY_VOLUMEUP, KEY_EXIT, KEY_UP, KEY_MENU, KEY_CHANNELUP, KEY_DVD, KEY_MUTE,
    KEY_LIST, KEY_PREVIOUS, KEY_INFO, KEY_BLUE, KEY_PROG1, KEY_PROG2, KEY_PROG3, KEY_PROG4,
    KEY_KPPLUS, KEY_KPMINUS,
};

int main(void) {
    printf("[*] test_remote_nav_keys\n");
    int p[2];
    if (pipe(p) != 0) { perror("pipe"); return 1; }
    fcntl(p[0], F_SETFL, O_NONBLOCK);
    fcntl(p[1], F_SETFL, O_NONBLOCK);
    g_rf_fd = p[1];
    g_remote_slot = 1;
    g_screen_on = true;
    g_touch_enabled = true;
    g_physical_nav_enabled = false;
    g_key_hint_pending = false;
    g_rf_link_connected = true;
    g_has_hub_config = true;

    add_activity(0, "40001", "Watch TV");
    add_activity(1, "40002", "Music");
    add_activity(2, "40003", "Game");
    g_rf_activity_count = g_activity_count = 3;
    g_nav_keys_per_activity = true;

    /* Watch TV: the D-pad, OK and Back; no activity: the old keys; Music: none; Game: Select on Light Off */
    static const uint16_t dpad[RF_NAV_ROLE_COUNT] = { 0x0052, 0x0051, 0x0050, 0x004F, 0x0058, 0x0225 };
    uint16_t legacy[RF_NAV_ROLE_COUNT], game[RF_NAV_ROLE_COUNT] = { 0, 0, 0, 0, 0x0FF3, 0 };
    for (int r = 0; r < RF_NAV_ROLE_COUNT; r++) legacy[r] = rf_nav_legacy_key(r);
    hub_act_flags("40001", dpad);
    hub_act_flags("-1", legacy);
    hub_act_flags("40002", NULL);
    hub_act_flags("40003", game);
    CHECK(g_rf_activities[0].nav_keys[RF_NAV_ROLE_SELECT] == 0x0058 && g_off_nav_keys[RF_NAV_ROLE_SELECT] == 0x0FF2 &&
          g_rf_activities[1].nav_keys[RF_NAV_ROLE_UP] == 0 && (g_rf_activities[0].ui_flags & RF_ACT_FLAG_NAV_KEYS),
          "RF_MSG_ACT_FLAGS stores each context's keys, \"-1\" as the no-activity keys");

    g_current_view = VIEW_DEVICES;
    run("40001");
    CHECK(nav_role_of_key(0x0058) == RF_NAV_ROLE_SELECT && nav_role_of_key(0x0050) == RF_NAV_ROLE_LEFT &&
          nav_role_of_key(0x0225) == RF_NAV_ROLE_BACK && nav_role_of_key(0x0FF2) == -1 && nav_keys_active(),
          "Watch TV: the D-pad, OK and Back drive the screen, Light On goes to the Hub");
    CHECK(nav_role_of_key(linux_to_harmony_rf_key(KEY_PREVIOUS)) == RF_NAV_ROLE_BACK,
          "Watch TV: the remotes' own Back button (412) has the role the map gives \"Back\"");
    run("-1");
    g_current_view = VIEW_ACTIVITIES;
    CHECK(nav_role_of_key(0x0FF2) == RF_NAV_ROLE_SELECT && nav_role_of_key(0x0FF4) == RF_NAV_ROLE_BACK &&
          nav_role_of_key(0x0058) == -1, "no activity: the old keys drive the screen, OK goes to the Hub");
    run("40002");
    g_current_view = VIEW_DEVICES;
    CHECK(!nav_keys_active() && nav_role_of_key(0x0FF2) == -1 && nav_role_of_key(0x0058) == -1 && !ui_key_focus(),
          "Music: no navigation keys, every key goes to the Hub and no selection is shown");

    g_touch_enabled = false;
    CHECK(nav_role_of_key(0x0FF2) == RF_NAV_ROLE_SELECT && nav_role_of_key(0x0FF0) == RF_NAV_ROLE_UP &&
          nav_role_of_key(0x0225) == RF_NAV_ROLE_BACK && ui_key_focus(),
          "touch off: an activity without keys takes the old keys, and Back goes back");
    run("40003");
    CHECK(nav_role_key(RF_NAV_ROLE_SELECT) == 0x0FF3 && nav_role_key(RF_NAV_ROLE_LEFT) == 0x0050 &&
          nav_role_key(RF_NAV_ROLE_RIGHT) == 0x0FF5 && nav_role_of_key(0x0FF3) == RF_NAV_ROLE_SELECT,
          "touch off: a role whose old key another role has gets its D-pad key, the others their old key");
    g_touch_enabled = true;
    CHECK(nav_role_key(RF_NAV_ROLE_RIGHT) == 0 && nav_role_of_key(0x0FF5) == -1, "touch on: no fallback outside Settings");
    g_current_view = VIEW_SETTINGS;
    CHECK(nav_role_key(RF_NAV_ROLE_RIGHT) == 0x0FF5 && nav_role_of_key(0x0225) == RF_NAV_ROLE_BACK,
          "Settings: the old keys and Back fill the roles left without a key");
    CHECK(nav_role_of_key(0x0052) == RF_NAV_ROLE_UP && nav_role_of_key(0x0058) == RF_NAV_ROLE_SELECT,
          "Settings: the D-pad and OK work beside them");

    /* Every model, every kind of map: with touch off, and in the local views, each role has a key of
     * its own that the model has */
    {
        static const uint8_t skins[] = { 0, RF_SKIN_ELITE, RF_SKIN_950, RF_SKIN_PRO_2400, RF_SKIN_ULTIMATE,
                                         RF_SKIN_ULTIMATE_ONE, RF_SKIN_ULTIMATE_HOME_A, 0x01 };
        static const uint16_t maps[][RF_NAV_ROLE_COUNT] = {
            { 0, 0, 0, 0, 0, 0 },
            { 0x0FF0, 0x0FF1, 0x0FF3, 0x0FF5, 0x0FF2, 0x0FF4 }, /* an Elite's */
            { 0x0052, 0x0051, 0x0050, 0x004F, 0x0058, 0x0225 },
            { 0x0058, 0x0058, 0x0058, 0x0058, 0x0058, 0x0058 }, /* one key for all */
            { 0x0058, 0x0225, 0x0052, 0x0051, 0x0050, 0 },      /* five D-pad keys, shifted */
            { 0x1234, 0x0FF6, 0x01EC, 0xFFFF, 0x0001, 0x0FFA }, /* no such keys, gestures, Off */
        };
        static const ui_view_t views[] = { VIEW_ACTIVITIES, VIEW_DEVICES, VIEW_SETTINGS, VIEW_PAIRING, VIEW_NOT_PAIRED };
        int bad = 0;
        run("40001");
        for (size_t k = 0; k < sizeof(skins); k++) {
            for (size_t m = 0; m < sizeof(maps) / sizeof(maps[0]); m++) {
                for (int v = 0; v < 5; v++) {
                    for (int touch = v < 2 ? 0 : 1; touch >= 0; touch--) {
                        for (int mode = 0; mode < 3; mode++) {
                            g_remote_skin_id = skins[k];
                            memcpy(g_rf_activities[0].nav_keys, maps[m], sizeof(maps[m]));
                            g_current_view = views[v];
                            g_touch_enabled = touch;
                            g_physical_nav_enabled = mode == 1;
                            g_nav_keys_per_activity = mode == 2;
                            for (int role = 0; role < RF_NAV_ROLE_COUNT; role++) {
                                uint16_t key = nav_role_key(role);
                                bool real = false;
                                for (size_t c = 0; c < sizeof(s_keypad) / sizeof(s_keypad[0]); c++)
                                    real |= key && linux_to_harmony_rf_key(s_keypad[c]) == key;
                                bool ha = key >= 0x0FF0 && key <= 0x0FF5;
                                if (!real || key == 0x01EC || (ha && !remote_keys_activities_devices()) ||
                                    nav_role_of_key(key) != role) bad++;
                            }
                        }
                    }
                }
            }
        }
        CHECK(bad == 0, "no model and no map leaves a role without a key where only keys drive the screen");
        g_remote_skin_id = RF_SKIN_ULTIMATE;
        g_touch_enabled = false;
        g_physical_nav_enabled = false;
        g_nav_keys_per_activity = true;
        g_current_view = VIEW_DEVICES;
        run("40002");
        CHECK(nav_role_of_key(0x0052) == RF_NAV_ROLE_UP && nav_role_of_key(0x0058) == RF_NAV_ROLE_SELECT &&
              nav_role_of_key(0x0FF2) == -1, "Ultimate, touch off, no navigation keys: the D-pad and OK drive the screen");
        g_touch_enabled = true;
        CHECK(nav_role_of_key(0x0052) == -1, "with touch on the D-pad goes to the Hub");
        CHECK(nav_role_of_key(0x0224) == -1, "with touch on Back goes to the Hub");
        g_current_view = VIEW_SETTINGS;
        CHECK(nav_role_of_key(0x0224) == RF_NAV_ROLE_BACK, "Settings: the Back button goes back, touch on");
        g_settings_subview = SETTINGS_VIEW_TOUCH;
        g_selected_sub_item = 0;
        execute_settings_action(0);
        CHECK(!g_touch_enabled && strcmp(g_notice_msg, tr(STR_NOTICE_NAV_DPAD)) == 0,
              "Ultimate: touch turned off names the D-pad, not the Elite's keys");
        g_settings_subview = SETTINGS_VIEW_CATEGORIES;

        /* Settings from there with keys only: Back to the first page, once more to Settings, then
         * the system page and the pairing page */
        g_touch_enabled = false;
        run("-1");
        memset(g_off_nav_keys, 0, sizeof(g_off_nav_keys));
        g_current_view = VIEW_ACTIVITIES;
        handle_navigation_key(158, 1);
        CHECK(g_current_view == VIEW_SETTINGS && nav_role_of_key(0x0058) == RF_NAV_ROLE_SELECT,
              "Ultimate, touch off: Back on the activity list opens Settings, OK selects there");
        g_remote_skin_id = 0;
        g_touch_enabled = true;
        hub_act_flags("40001", dpad);
        hub_act_flags("-1", legacy);
    }

    /* "Remote not paired" with touch on: OK opens the pairing page */
    g_current_view = VIEW_NOT_PAIRED;
    CHECK(nav_role_of_key(0x0058) == RF_NAV_ROLE_SELECT, "not paired: OK is Select");
    handle_navigation_key(148, 1);
    CHECK(g_current_view == VIEW_PAIRING, "not paired: Select opens the pairing page");
    g_current_view = VIEW_NOT_PAIRED;
    memset(g_off_nav_keys, 0, sizeof(g_off_nav_keys));
    g_nav_keys_per_activity = false;
    handle_navigation_key(148, 1);
    CHECK(g_touch_enabled && !nav_keys_active() && g_current_view == VIEW_PAIRING,
          "not paired, touch on, no navigation keys at all: Select opens it too");
    g_nav_keys_per_activity = true;
    hub_act_flags("-1", legacy);

    g_physical_nav_enabled = true;
    g_current_view = VIEW_DEVICES;
    run("40001");
    CHECK(nav_role_of_key(0x0FF2) == RF_NAV_ROLE_SELECT && nav_role_of_key(0x0058) == -1,
          "the old switch (an older Hub): the old keys in every activity");
    g_physical_nav_enabled = false;

    /* The prompt: armed by the Select key it names the key, armed by a tap it asks for a tap */
    g_confirm_activity = true;
    g_current_view = VIEW_ACTIVITIES;
    run("-1");
    hub_act_flags("-1", dpad);
    g_selected_activity = 1;
    handle_navigation_key(148, 1); /* the Select role's step */
    CHECK(g_confirm_pending_idx == 1 && g_confirm_by_key && strcmp(activity_confirm_prompt(), "Press OK to confirm") == 0,
          "Select arms the switch, the prompt names OK");
    ui_clear_activity_confirm();
    hub_act_flags("-1", legacy);
    handle_navigation_key(148, 1);
    CHECK(strcmp(activity_confirm_prompt(), "Press Light On to confirm") == 0, "with the old keys the prompt names Light On");
    ui_clear_activity_confirm();
    request_activity_switch_with_confirm(2); /* as a tap does */
    CHECK(g_confirm_pending_idx == 2 && !g_confirm_by_key && strcmp(activity_confirm_prompt(), "Tap again to confirm") == 0,
          "a tap arms the switch, the prompt asks for another tap");
    ui_clear_activity_confirm();

    /* A real RF_MSG_SETTINGS_PUSH: payload[23] sets the mode, and the backup reports it back */
    {
        static uint8_t seq = 0x40;
        uint8_t sp[25] = {0};
        sp[0] = 2;   /* brightness */
        sp[1] = 1;   /* touch on */
        sp[3] = 0; sp[4] = 30;
        sp[20] = (uint8_t)g_language;
        sp[22] = 3;  /* the grid layout (rf_layout_id("grid")) */
        sp[23] = RF_NAV_KEYS_PER_ACTIVITY;
        g_nav_keys_per_activity = false;
        g_physical_nav_enabled = true;
        rf_frame_t f;
        rf_build_frame(&f, 1, RF_MSG_SETTINGS_PUSH, seq++, RF_FLAG_ACK_REQ, sp, 25);
        handle_hub_frame_remote(&f);
        CHECK(g_nav_keys_per_activity && !g_physical_nav_enabled, "SETTINGS_PUSH payload[23] 2: per-activity keys");
        CHECK(g_home_layout == HOME_LAYOUT_GRID && home_layout() == HOME_LAYOUT_GRID,
              "SETTINGS_PUSH keeps grid layout with per-activity keys");
        sp[22] = 4;  /* the carousel layout (rf_layout_id("carousel")) */
        rf_build_frame(&f, 1, RF_MSG_SETTINGS_PUSH, seq++, RF_FLAG_ACK_REQ, sp, 25);
        handle_hub_frame_remote(&f);
        CHECK(g_home_layout == HOME_LAYOUT_CAROUSEL && home_layout() == HOME_LAYOUT_CAROUSEL,
              "SETTINGS_PUSH keeps carousel layout with per-activity keys");
        uint8_t r[64];
        while (read(p[0], r, sizeof(r)) > 0) {}
        send_remote_config_backup_rf();
        int got = -1;
        ssize_t n;
        while ((n = read(p[0], r, sizeof(r))) > 0) {
            rf_frame_t *b = (rf_frame_t *)r;
            if (n >= (ssize_t)sizeof(rf_frame_t) && b->msg_type == RF_MSG_REMOTE_CONFIG_BACKUP) got = b->payload[22];
        }
        CHECK(got == RF_NAV_KEYS_PER_ACTIVITY, "the settings backup reports mode 2");
        /* payload[23] against a fixed number, so a wrong mask or shift in rf_proto.h fails here */
        g_font_size = RF_FONT_LARGE;
        g_numpad_enabled = false;
        g_key_ack_enabled = true;
        g_btn_backlight_level = 3;
        send_remote_config_backup_rf();
        got = -1;
        while ((n = read(p[0], r, sizeof(r))) > 0) {
            rf_frame_t *b = (rf_frame_t *)r;
            if (n >= (ssize_t)sizeof(rf_frame_t) && b->msg_type == RF_MSG_REMOTE_CONFIG_BACKUP) got = b->payload[23];
        }
        CHECK(got == 0x3D, "the settings backup's payload[23]: Large, number pad off, Key ACK on, key level 3");
        g_font_size = RF_FONT_NORMAL;
        g_numpad_enabled = true;
        g_key_ack_enabled = false;
        sp[23] = RF_NAV_KEYS_NONE;
        rf_build_frame(&f, 1, RF_MSG_SETTINGS_PUSH, seq++, RF_FLAG_ACK_REQ, sp, 25);
        handle_hub_frame_remote(&f);
        CHECK(!g_nav_keys_per_activity && !g_physical_nav_enabled, "SETTINGS_PUSH payload[23] 0: no navigation keys");
        while (read(p[0], r, sizeof(r)) > 0) {}
    }

    /* A switch armed by a key whose context has no Select key asks to press again */
    g_nav_keys_per_activity = true;
    g_physical_nav_enabled = false;
    {
        static const uint16_t no_select[RF_NAV_ROLE_COUNT] = { 0x0052, 0x0051, 0, 0, 0, 0x0225 };
        g_current_view = VIEW_ACTIVITIES;
        run("-1");
        hub_act_flags("-1", no_select);
        g_confirm_pending_idx = 1;
        g_confirm_by_key = true;
        CHECK(strcmp(activity_confirm_prompt(), "Press again to confirm") == 0,
              "armed by a key with no Select key: the prompt asks to press again");
        ui_clear_activity_confirm();
    }

    /* Keys of an earlier config do not stay: flags without RF_ACT_FLAG_NAV_KEYS, an activity sent
     * again, and the start of a push each clear them */
    {
        hub_act_flags("40001", dpad);
        hub_act_flags("40001", NULL);
        CHECK(g_rf_activities[0].nav_keys[RF_NAV_ROLE_SELECT] == 0 && g_rf_activities[0].nav_keys[RF_NAV_ROLE_UP] == 0,
              "flags without the nav-keys bit clear the activity's keys");
        hub_act_flags("40001", dpad);
        static uint8_t seq = 0x60;
        uint8_t ap[25] = {0};
        ap[0] = 0;
        memcpy(&ap[2], "40001", 5);
        memcpy(&ap[12], "Watch TV", 8);
        rf_frame_t f;
        rf_build_frame(&f, 1, RF_MSG_ACTIVITY_LIST_CHUNK, seq++, RF_FLAG_ACK_REQ, ap, 25);
        handle_hub_frame_remote(&f);
        g_is_syncing_config = false;
        CHECK(strcmp(g_rf_activities[0].id, "40001") == 0 && g_rf_activities[0].nav_keys[RF_NAV_ROLE_SELECT] == 0,
              "an activity sent again starts without keys until its flags come");
        hub_act_flags("-1", dpad);
        uint8_t cp[25] = {0}; /* CONFIG_END phase 0: a push starts */
        rf_build_frame(&f, 1, RF_MSG_CONFIG_END, seq++, RF_FLAG_ACK_REQ, cp, 25);
        handle_hub_frame_remote(&f);
        CHECK(g_off_nav_keys[RF_NAV_ROLE_SELECT] == 0 && g_off_nav_keys[RF_NAV_ROLE_UP] == 0,
              "a new push clears the no-activity keys");
        g_is_syncing_config = false;
    }

    if (s_failures) {
        printf("[-] test_remote_nav_keys: %d failed\n", s_failures);
        return 1;
    }
    printf("[+] test_remote_nav_keys passed\n");
    return 0;
}
