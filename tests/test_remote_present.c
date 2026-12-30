/* Exercise the real /dev/fb0 presenter with no physical LCD or wall clock. */
#include "remote/remote_present.h"
#include "remote/remote_state.h"
#include "remote/remote_power.h"
#include <assert.h>
#include <errno.h>
#include <linux/fb.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

static uint16_t display[3 * FB_WIDTH * FB_HEIGHT];
static uint16_t frame[FB_WIDTH * FB_HEIGHT];
static uint64_t clock_us = 1000000;
static int pages, pans, shown, wakes, vsyncs;
/* as the 6.18 kernel counts: fb_info's yoffset, and the line the display really starts at */
static int info_y, mode_y;
static bool fail_pan, have_vsync, drm;
int g_fb_fd = 7;
uint16_t *g_fb_mem = display;
size_t g_fb_size = sizeof(display);
pthread_mutex_t g_render_mutex = PTHREAD_MUTEX_INITIALIZER;

uint64_t get_monotonic_us(void) { return clock_us; }
uint64_t get_monotonic_ms(void) { return clock_us / 1000; }
void backlight_frame_shown(void) { wakes++; }
int __wrap_usleep(useconds_t us) {
    assert(us <= 25000);
    clock_us += us;
    return 0;
}
static int copies;             /* whole frames copied since the last refresh */
static const void *first_copy; /* where the first of them went */
void *__real_memcpy(void *to, const void *from, size_t n);
void *__wrap_memcpy(void *to, const void *from, size_t n);
void *__wrap_memcpy(void *to, const void *from, size_t n) {
    if (n == FB_SIZE && copies++ == 0) first_copy = to;
    return __real_memcpy(to, from, n);
}
int __wrap_ioctl(int fd, unsigned long op, ...) {
    assert(fd == g_fb_fd);
    if (op == FBIO_WAITFORVSYNC) {
        if (!have_vsync) return -1;
        vsyncs++;
        copies = 0;
        clock_us += 13889;
        return 0;
    }
    va_list args;
    va_start(args, op);
    struct fb_var_screeninfo *v = va_arg(args, struct fb_var_screeninfo *);
    va_end(args);
    if (op == FBIOGET_FSCREENINFO) {
        struct fb_fix_screeninfo *fix = (struct fb_fix_screeninfo *)v;
        memset(fix, 0, sizeof(*fix));
        /* 16 bytes, and not always ended by a zero */
        memcpy(fix->id, drm ? "tilcdcdrmfb" : "DA8xx FB Drv\0\0\0", drm ? 11 : 15);
        return 0;
    }
    if (op == FBIOGET_VSCREENINFO) {
        memset(v, 0, sizeof(*v));
        v->yres_virtual = FB_HEIGHT * pages;
        v->yoffset = info_y;
        return 0;
    }
    if (op == FBIOPUT_VSCREENINFO) {
        info_y = v->yoffset;
        return 0;
    }
    assert(op == FBIOPAN_DISPLAY && v->yoffset < pages * FB_HEIGHT);
    pans++;
    if (fail_pan) return -1;
    int y = mode_y + (int)v->yoffset - info_y; /* a pan moves both by the same amount */
    if (y < 0 || y >= pages * FB_HEIGHT) {
        errno = ENOSPC;
        return -1;
    }
    mode_y = y;
    info_y = v->yoffset;
    shown = mode_y / FB_HEIGHT;
    return 0;
}

static void present(int colour, bool flip) {
    uint64_t start = clock_us;
    int count = wakes;
    memset(frame, colour, FB_SIZE);
    assert(fb_can_animate());
    assert(fb_present(frame, true) == flip);
    assert(wakes == count + 1);
    assert(!memcmp(display + shown * FB_WIDTH * FB_HEIGHT, frame, FB_SIZE));
    if (count) assert(clock_us - start >= 25000 && clock_us - start < 42000);
}

int main(void) {
    pages = 1;
    g_fb_size = FB_SIZE;
    fb_present_init();
    int old = pans;
    present(1, false);
    present(2, false); /* no vsync: still paced */
    assert(pans == old && display[FB_WIDTH * FB_HEIGHT] == 0);

    pages = 3;
    g_fb_size = sizeof(display);
    have_vsync = true;
    wakes = 0;
    fb_present_init();
    present(3, true);
    present(4, true);
    /* A frame that took longer than the pace to draw is shown at once; a quick one still waits */
    int waits = vsyncs;
    clock_us += 30000;
    memset(frame, 7, FB_SIZE);
    assert(fb_present(frame, true) && vsyncs == waits);
    uint64_t start = clock_us;
    clock_us += 5000;
    memset(frame, 8, FB_SIZE);
    assert(fb_present(frame, true) && vsyncs > waits && clock_us - start >= 25000);
    assert(!memcmp(display + shown * FB_WIDTH * FB_HEIGHT, frame, FB_SIZE));
    /* One of the two offsets is reset while page p is shown (#982): the frames go on being flipped,
       and the page on the screen holds each new one once a pan has failed */
    for (int which = 0; which < 2; which++) {
        for (int p = 0; p < 3; p++) {
            for (int i = 0; shown != p; i++) {
                assert(i < 3);
                present(20 + i, true);
            }
            *(which ? &info_y : &mode_y) = 0;
            shown = mode_y / FB_HEIGHT;
            memset(frame, 30, FB_SIZE);
            for (int i = 0; i < 3; i++) assert(fb_present(frame, true)); /* a full round reaches the pan that fails */
            assert(info_y == mode_y);
            for (int i = 0; i < 4; i++) present(40 + i, true);
        }
    }
    /* A restarted remote_ui that finds them apart */
    info_y = 2 * FB_HEIGHT;
    mode_y = FB_HEIGHT;
    fb_present_init();
    assert(info_y == 0 && mode_y == 0);
    wakes = 0;
    present(50, true);
    fail_pan = true;
    present(5, false);
    old = pans;
    present(6, false);
    assert(pans == old); /* no repeated attempts to pan a failed display */
    /* A display that copies into the page being shown waits for a refresh even after a slow frame */
    fail_pan = false;
    info_y = mode_y = shown = 0;
    pages = 1;
    g_fb_size = FB_SIZE;
    wakes = 0;
    fb_present_init();
    present(9, false);
    waits = vsyncs;
    clock_us += 30000;
    memset(frame, 10, FB_SIZE);
    assert(!fb_present(frame, true) && vsyncs == waits + 1);
    assert(!memcmp(display, frame, FB_SIZE));
    /* The 6.18 kernel: whatever page an earlier run left, page 0 is shown and never panned away
       from, also when the two offsets come apart at a wake, so every frame is the one on the screen */
    drm = true;
    pages = 3;
    g_fb_size = sizeof(display);
    for (int info = 0; info < 3; info++) {
        for (int mode = 0; mode < 3; mode++) {
            info_y = info * FB_HEIGHT;
            mode_y = mode * FB_HEIGHT;
            shown = mode;
            wakes = 0;
            fb_present_init();
            assert(info_y == 0 && mode_y == 0 && shown == 0);
            old = pans;
            for (int i = 0; i < 5; i++) {
                if (i == 3) info_y = FB_HEIGHT;
                present(100 + i, false);
                /* one copy, into page 0, and only after the refresh: the line of #982 otherwise */
                assert(copies == 1 && first_copy == display);
            }
            display[FB_WIDTH * FB_HEIGHT + 7] = 0;
            frame[7] = 0x1234;
            fb_present_rect(frame, 7, 0, 1, 1);
            assert(display[7] == 0x1234 && display[FB_WIDTH * FB_HEIGHT + 7] == 0);
            assert(pans == old);
        }
    }
    /* A pan that does not work there: every page holds the frame, so the one on the screen does */
    fail_pan = true;
    mode_y = 2 * FB_HEIGHT;
    shown = 2;
    wakes = 0;
    fb_present_init();
    present(120, false);
    assert(copies == 3 && first_copy == display);
    frame[7] = 0x1234;
    fb_present_rect(frame, 7, 0, 1, 1);
    for (int p = 0; p < 3; p++) assert(display[p * FB_WIDTH * FB_HEIGHT + 7] == 0x1234);
    fail_pan = false;
    g_fb_mem = NULL;
    assert(!fb_can_animate());
    puts("[+] Display: one page, clock fallback, vsync, slow flipped frames at once, pan loss and paced copy");
    return 0;
}
