/*
 * test_remote_redraw_request.c - g_screen_dirty is how the RF and power threads ask the main
 * loop for a redraw. A request made while render_screen() draws a frame must survive the frame:
 * the frame on screen was drawn from the state before the change. render_screen() cleared the
 * flag after presenting, so the remote kept showing the old screen (for example a frozen
 * activity progress overlay after the Hub confirmed the switch).
 *
 * Linked with -Wl,--wrap=fb_present: the request is made while the frame is being presented,
 * as the RF thread would make it. The same wrap sees which frames wait for the refresh: those of
 * a picture or video from the Hub do, a page that only changes does not.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "remote/remote_state.h"
#include "remote/remote_ui.h"
#include "remote/remote_fb.h"
#include "remote/remote_blob.h"
#include "remote/remote_picture.h"

static int s_presents;
static bool s_waited; /* the last frame waited for the refresh */

bool __wrap_fb_present(const uint16_t *frame, bool wait_vsync) {
    (void)frame;
    s_waited = wait_vsync;
    s_presents++;
    if (s_presents == 1) g_screen_dirty = true; /* state changed by another thread during the frame */
    return true;
}

/* A picture as remote_blob.c hands it over, with no JPEG to decode */
static const remote_blob_kind_t *s_picture;
void __wrap_remote_blob_register(const remote_blob_kind_t *k) { s_picture = k; }
bool __wrap_fb_decode_jpeg(const char *path, uint16_t *out) {
    (void)path;
    memset(out, 0x55, FB_SIZE);
    return true;
}

static bool open_picture(void) {
    const char *path = "/tmp/test_remote_redraw_picture.jpg";
    FILE *f = fopen(path, "w");
    if (!f) return false;
    fputs("a JPEG", f);
    fclose(f);
    remote_picture_init();
    uint8_t detail = 0;
    if (!s_picture || s_picture->install(path, &detail) != RF_BLOB_OK) return false;
    for (int i = 0; !remote_picture_active() && i < 2000; i++) usleep(1000); /* decoded on a thread */
    return remote_picture_active();
}

int main(void) {
    g_fb_size = FB_SIZE;
    g_fb_mem = (uint16_t *)calloc(1, FB_SIZE);
    if (!g_fb_mem) return 1;
    g_activity_count = 1;
    snprintf(g_activities[0].id, sizeof(g_activities[0].id), "%s", "1001");
    snprintf(g_activities[0].name, sizeof(g_activities[0].name), "%s", "Watch TV");
    g_current_view = VIEW_ACTIVITIES;
    g_screen_on = true;
    g_key_hint_pending = false;

    g_screen_dirty = true;
    render_screen();
    if (s_presents != 1) {
        printf("[-] test_remote_redraw_request: %d frames presented, expected 1\n", s_presents);
        return 1;
    }
    if (!g_screen_dirty) {
        printf("[-] test_remote_redraw_request: a redraw requested during the frame was lost\n");
        return 1;
    }
    /* The next frame draws the new state; with no new request the flag is clear afterwards */
    render_screen();
    if (g_screen_dirty) {
        printf("[-] test_remote_redraw_request: the flag stays set after a frame without a request\n");
        return 1;
    }
    if (s_waited) {
        printf("[-] test_remote_redraw_request: a page that changes waited for the refresh\n");
        return 1;
    }
    if (!open_picture()) {
        printf("[-] test_remote_redraw_request: the picture did not open\n");
        return 1;
    }
    g_screen_dirty = true;
    render_screen();
    if (!s_waited) {
        printf("[-] test_remote_redraw_request: a picture did not wait for the refresh\n");
        return 1;
    }
    printf("[+] test_remote_redraw_request: a redraw requested during a frame gets its own frame\n");
    return 0;
}
