/*
 * Unit tests for media_now_playing.{h,c} (docs/NOW_PLAYING_DESIGN.md sections 3, 4 & 5).
 */
#ifndef HARMONY_NOW_PLAYING_V2
#define HARMONY_NOW_PLAYING_V2 1
#endif
#include "../payload/source/media_now_playing.h"
#include <stdio.h>
#include <string.h>

static int s_fail;
#define CHECK(cond, ...) do { if (!(cond)) { printf("[-] FAIL: " __VA_ARGS__); printf("\n"); s_fail = 1; } \
                              else { printf("  ok  " __VA_ARGS__); printf("\n"); } } while (0)

static void test_routing(void) {
    np_route_result_t r;

    /* Plugin with media_source: SeekTo clamped to duration */
    np_route_ctx_t p = {
        .state_source_plugin = 1, .plugin_is_media_source = 1,
        .controls_known = 1, .controls_mask = MC_BIT(MC_SEEK_TO) | MC_BIT(MC_MUTE) | MC_BIT(MC_VOLUME_UP),
        .has_duration = 1, .duration = 180
    };
    np_route_control(&p, MC_SEEK_TO, 1, 250, "tap", &r);
    CHECK(r.http_status == 200 && r.kind == NP_ROUTE_PLUGIN_CONTROL && r.value == 180,
          "plugin SeekTo clamped to duration (180)");

    np_route_control(&p, MC_PAUSE, 0, 0, "tap", &r);
    CHECK(r.http_status == 404, "missing control from known mask returns 404");

    np_route_control(&p, MC_MUTE, 0, 0, "tap", &r);
    CHECK(r.http_status == 200 && r.value == -1, "omitted Mute value normalized to -1");

    np_route_control(&p, MC_VOLUME_UP, 0, 0, "hold", &r);
    CHECK(r.http_status == 200 && r.kind == NP_ROUTE_PLUGIN_CONTROL && strcmp(r.action, "hold") == 0,
          "VolumeUp keeps hold action");
    np_route_control(&p, MC_VOLUME_UP, 0, 0, "press", &r);
    CHECK(r.http_status == 200 && r.kind == NP_ROUTE_PLUGIN_CONTROL && strcmp(r.action, "press") == 0,
          "VolumeUp keeps press action");
    np_route_control(&p, MC_VOLUME_UP, 0, 0, "release", &r);
    CHECK(r.http_status == 200 && r.kind == NP_ROUTE_PLUGIN_CONTROL && strcmp(r.action, "release") == 0,
          "VolumeUp keeps release action");

    /* Non-holdable control: press -> tap once, hold/release -> NP_ROUTE_NONE (no double fire) */
    np_route_ctx_t pp = {
        .state_source_plugin = 1, .plugin_is_media_source = 1,
        .controls_known = 1, .controls_mask = MC_BIT(MC_PLAY_PAUSE)
    };
    np_route_control(&pp, MC_PLAY_PAUSE, 0, 0, "press", &r);
    CHECK(r.http_status == 200 && r.kind == NP_ROUTE_PLUGIN_CONTROL && strcmp(r.action, "tap") == 0,
          "PlayPause press maps to single tap");
    np_route_control(&pp, MC_PLAY_PAUSE, 0, 0, "release", &r);
    CHECK(r.http_status == 200 && r.kind == NP_ROUTE_NONE,
          "PlayPause release is no-op (NP_ROUTE_NONE)");
    np_route_control(&pp, MC_PLAY_PAUSE, 0, 0, "hold", &r);
    CHECK(r.http_status == 200 && r.kind == NP_ROUTE_NONE,
          "PlayPause hold is no-op (NP_ROUTE_NONE)");

    /* Home Assistant device */
    np_route_ctx_t ha = {
        .is_ha_device = 1, .ha_has_control = 1, .has_duration = 0
    };
    np_route_control(&ha, MC_MUTE, 1, 1, "tap", &r);
    CHECK(r.http_status == 400, "HA Mute value=1 refused 400 until switch supports value");
    np_route_control(&ha, MC_MUTE, 0, 0, "tap", &r);
    CHECK(r.http_status == 200 && r.kind == NP_ROUTE_HA_CONTROL && r.value == -1, "HA Mute toggle OK");
    np_route_control(&ha, MC_SEEK_TO, 1, 10, "tap", &r);
    CHECK(r.http_status == 404, "HA SeekTo without duration returns 404");
    ha.has_duration = 1;
    ha.duration = 0;
    np_route_control(&ha, MC_SEEK_TO, 1, 10, "tap", &r);
    CHECK(r.http_status == 404, "HA SeekTo with duration=0 returns 404");

    /* Plain command device */
    np_route_ctx_t plain = { .plain_has_cmd = 1 };
    np_route_control(&plain, MC_PLAY, 0, 0, "tap", &r);
    CHECK(r.http_status == 200 && r.kind == NP_ROUTE_PLAIN_CMD, "plain command routes Play");
    np_route_control(&plain, MC_SHUFFLE, 1, 1, "tap", &r);
    CHECK(r.http_status == 404, "plain command refuses Shuffle with value 1");
}

static void test_watch(void) {
    np_watch_t w;
    np_watch_init(&w);
    int act = -1;

    np_watch_set_activity(&w, 1, 0);
    CHECK(np_watch_tick(&w, 1000, &act) == 0 && act == 0, "idle initially");

    int slots[] = { 1 };
    np_watch_set_slots(&w, slots, 1);
    CHECK(np_watch_tick(&w, 2000, &act) == 1 && act == 1, "remote slot triggers active immediately");
    CHECK(np_watch_tick(&w, 30000, &act) == 0 && act == 1, "no duplicate send before 60 s");
    CHECK(np_watch_tick(&w, 62000, &act) == 1 && act == 1, "60 s repeat notice sent");

    np_watch_set_slots(&w, NULL, 0);
    CHECK(np_watch_tick(&w, 70000, &act) == 0 && act == 1, "30 s tail holds active=1");
    CHECK(np_watch_tick(&w, 99999, &act) == 0 && act == 1, "tail still active at 29.999 s");
    CHECK(np_watch_tick(&w, 100000, &act) == 1 && act == 0, "tail ends at 30 s and sends false");

    np_watch_key_press(&w, 110000);
    CHECK(np_watch_tick(&w, 110000, &act) == 1 && act == 1, "key press triggers active");
    np_watch_set_activity(&w, 1, 1 /* mediaDevice=none */);
    CHECK(np_watch_tick(&w, 110000, &act) == 0 && act == 1, "disabled activity begins 30 s tail");
    CHECK(np_watch_tick(&w, 140000, &act) == 1 && act == 0, "disabled activity stops watching after tail");
}

static void test_hold_and_wait_key(void) {
    np_hold_t h;
    np_hold_clear(&h);
    np_hold_save(&h, "sp", 1, "Track", "Artist", "Album", "Spotify", 1, 42, 1000, 1700000000000LL, 1, 200,
                 1, 1, 1, 2, 1, MC_BIT(MC_PAUSE), "0123456789abcdef");
    CHECK(h.active == 1 && strcmp(h.title, "Track") == 0 && h.elapsed_wall_ms == 1700000000000LL,
          "held session saved with elapsed_wall_ms");

    /* Null report while unwatched preserves hold */
    CHECK(np_hold_on_report(&h, "sp", 1, 0, 0, 2000) == 0 && h.active == 1, "null while unwatched keeps hold");

    /* Watch resumes: 5 s grace window tolerates crossing null report */
    np_hold_on_watch_change(&h, 1, 5000);
    CHECK(np_hold_on_report(&h, "sp", 1, 0, 1, 6000) == 0 && h.active == 1, "null inside 5 s resume keeps hold");
    CHECK(np_hold_tick(&h, 10000) == 1 && h.active == 0, "hold expires at 5 s without non-null report");

    /* Idle ends hold immediately */
    np_hold_save(&h, "sp", 1, "Track", "Artist", "Album", "Spotify", 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, "");
    CHECK(np_hold_on_report(&h, "sp", 1, 3 /* idle */, 0, 12000) == 1 && h.active == 0, "idle ends hold");

    /* Waiting key (3 s window) */
    np_wait_key_t k = {0};
    int ctl = -1;
    np_wait_key_set(&k, MC_PAUSE, "sp", 1000);
    CHECK(np_wait_key_check(&k, 0, 0, 0, 3999, &ctl) == NP_KEY_PENDING, "key still waiting at 2.999 s");
    CHECK(np_wait_key_check(&k, 1, 1, MC_BIT(MC_PAUSE), 4000, &ctl) == NP_KEY_SEND && ctl == MC_PAUSE,
          "report with control sends waiting key");
    np_wait_key_set(&k, MC_NEXT, "sp", 5000);
    CHECK(np_wait_key_check(&k, 0, 0, 0, 8000, &ctl) == NP_KEY_UNBOUND, "3 s timeout returns unbound");
}

int main(void) {
    test_routing();
    test_watch();
    test_hold_and_wait_key();
    if (s_fail) return 1;
    printf("[+] test_media_now_playing: all checks passed\n");
    return 0;
}
