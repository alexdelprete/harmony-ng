/* Showing frames on the remote's framebuffer, and the frame timing log.
 *
 * Every remote copies its frames today: this remote_ui only runs on the 6.18 kernel, a DRM driver
 * ("tilcdcdrmfb"). There most pans end in a "Sync lost" of the LCD controller, and after a wake the
 * page on the screen is often another one than the page the kernel says it shows, so an old frame
 * stays. A second pan after a wake can also leave the screen lit with no picture until the next
 * blank (#1313). So the display stays at page 0, and frames are copied into it. The frames of a
 * scroll, a swipe, a video or an app wait for the refresh: a copy takes less time than the display
 * needs to read a page, so it stays ahead of it.
 *
 * Page flipping stays for a kernel where a pan works. The framebuffer has up to three pages of
 * 240x320. A frame is copied into a page the display isn't showing, and FBIOPAN_DISPLAY points the
 * LCD controller at it, so the shown page is never written to. */
#include "remote_present.h"
#include "remote_state.h"
#include "remote_power.h"
#include <linux/fb.h>
#include <sys/ioctl.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#ifndef FBIO_WAITFORVSYNC
#define FBIO_WAITFORVSYNC _IOW('F', 0x20, uint32_t)
#endif

#define FRAME_TIMING_FLAG "/tmp/remote_frame_timing"
#define FRAME_TIMING_LOG  "/tmp/frame_timing.log"

static struct fb_var_screeninfo s_vinfo;
static int s_pages = 1;  /* pages to flip between; 1 = copy */
static int s_copies = 3; /* pages a copied frame goes into: 1 when page 0 is surely the one shown */
static int s_shown = 0;  /* page the display shows */
static uint64_t s_last_paced_us = 0;

/* Animation frames are shown on every second refresh of the 72 Hz display, 36 per second:
   wait for refreshes until 25 ms have passed since the last paced frame. With page flipping, a
   frame that took longer than that to draw is shown at once, without waiting for another
   refresh: it was drawn into a hidden page. A copy goes into the page being shown, so it always
   starts right after a refresh. */
#define PACED_FRAME_MIN_US 25000

static void wait_for_paced_refresh(void) {
    if (s_pages >= 2 && s_last_paced_us && get_monotonic_us() - s_last_paced_us >= PACED_FRAME_MIN_US) {
        s_last_paced_us = get_monotonic_us();
        return;
    }
    for (int i = 0; i < 3; i++) {
        uint32_t crtc = 0;
        if (ioctl(g_fb_fd, FBIO_WAITFORVSYNC, &crtc) != 0) {
            uint64_t since = get_monotonic_us() - s_last_paced_us;
            if (since < PACED_FRAME_MIN_US) usleep((useconds_t)(PACED_FRAME_MIN_US - since));
            break;
        }
        if (get_monotonic_us() - s_last_paced_us >= PACED_FRAME_MIN_US) break;
    }
    s_last_paced_us = get_monotonic_us();
}

/* Pages of the framebuffer that s_vinfo describes, at most 3 */
static int page_count(void) {
    int pages = (int)(g_fb_size / FB_SIZE);
    if ((int)(s_vinfo.yres_virtual / FB_HEIGHT) < pages) pages = (int)(s_vinfo.yres_virtual / FB_HEIGHT);
    return pages > 3 ? 3 : pages;
}

/* The 6.18 kernel pans by the difference to its own yoffset, which can stop matching the page on
 * the screen (#982: ENOSPC after a wake). FBIOPUT_VSCREENINFO sets that yoffset and leaves the
 * screen. Set it to each page, last first: the pan to 0 then only works for the page that is
 * really shown, and both agree again. Returns that page, -1 when no pan worked. */
static int pan_to_first_page(void) {
    if (ioctl(g_fb_fd, FBIOGET_VSCREENINFO, &s_vinfo) != 0) return -1;
    s_vinfo.xoffset = 0;
    for (int page = page_count() - 1; page >= 0; page--) {
        s_vinfo.yoffset = (uint32_t)(page * FB_HEIGHT);
        if (ioctl(g_fb_fd, FBIOPUT_VSCREENINFO, &s_vinfo) != 0) return -1;
        s_vinfo.yoffset = 0;
        if (ioctl(g_fb_fd, FBIOPAN_DISPLAY, &s_vinfo) == 0) return page;
    }
    return -1;
}

/* The kernel's display driver is a DRM driver (6.18), not the stock 2.6 one */
static bool drm_display(void) {
    struct fb_fix_screeninfo fix;
    memset(&fix, 0, sizeof(fix));
    if (ioctl(g_fb_fd, FBIOGET_FSCREENINFO, &fix) != 0) return false;
    char id[sizeof(fix.id) + 1] = {0}; /* a full id has no zero at its end */
    memcpy(id, fix.id, sizeof(fix.id));
    return strstr(id, "drm") != NULL;
}

void fb_present_init(void) {
    s_pages = 1;
    s_shown = 0;
    s_copies = 3;
    s_last_paced_us = 0;
    if (g_fb_fd < 0 || !g_fb_mem) return;
    if (ioctl(g_fb_fd, FBIOGET_VSCREENINFO, &s_vinfo) != 0) return;
    int pages = page_count();
    if (drm_display()) {
        /* An earlier run may have left another page on the screen */
        if (pages < 2 || pan_to_first_page() >= 0) s_copies = 1;
        printf("[+] Display: %d framebuffer pages, DRM driver, %s\n", pages,
               s_copies == 1 ? "copying into page 0" : "no pan to page 0 worked, copying into every page");
        return;
    }
    s_vinfo.xoffset = 0;
    s_vinfo.yoffset = 0;
    if (ioctl(g_fb_fd, FBIOPAN_DISPLAY, &s_vinfo) != 0 && pan_to_first_page() < 0) return;
    if (pages >= 2) s_pages = pages;
    printf("[+] Display: %d framebuffer pages, %s\n", pages, s_pages > 1 ? "page flipping" : "copying into every page");
}

bool fb_can_animate(void) {
    /* A single mapped page can still follow a finger. The presentation
     * path below also paces copies, even when vsync is unavailable. */
    return g_fb_fd >= 0 && g_fb_mem && g_fb_size >= FB_SIZE;
}

/* Page 0 first: it is the one most likely on the screen */
static void copy_frame(const uint16_t *frame) {
    for (size_t off = 0; off + FB_SIZE <= g_fb_size && off < FB_SIZE * (size_t)s_copies; off += FB_SIZE) {
        memcpy((uint8_t *)g_fb_mem + off, frame, FB_SIZE);
    }
}

static bool present_frame(const uint16_t *frame, bool wait_vsync) {
    if (s_pages < 2) {
        if (wait_vsync) wait_for_paced_refresh();
        copy_frame(frame);
        return false;
    }
    int next = (s_shown + 1) % s_pages;
    memcpy((uint8_t *)g_fb_mem + (size_t)next * FB_SIZE, frame, FB_SIZE);
    if (wait_vsync) wait_for_paced_refresh();
    s_vinfo.yoffset = (uint32_t)(next * FB_HEIGHT);
    if (ioctl(g_fb_fd, FBIOPAN_DISPLAY, &s_vinfo) != 0) {
        int err = errno;
        memcpy(g_fb_mem, frame, FB_SIZE);
        int was = pan_to_first_page();
        if (was >= 0) {
            static bool s_logged;
            if (!s_logged)
                printf("[!] FBIOPAN_DISPLAY to page %d: %s; page %d was shown, page flipping goes on\n", next,
                       strerror(err), was);
            s_logged = true;
            s_shown = 0;
            return true;
        }
        errno = err;
        perror("[-] FBIOPAN_DISPLAY; copying frames into every page from now on");
        s_pages = 1;
        copy_frame(frame);
        return false;
    }
    s_shown = next;
    return true;
}

bool fb_present(const uint16_t *frame, bool wait_vsync) {
    bool flipped = present_frame(frame, wait_vsync);
    backlight_frame_shown(); /* a wake's backlight stays dark until this first frame */
    return flipped;
}

void fb_present_rect(const uint16_t *frame, int x, int y, int w, int h) {
    if (g_fb_fd < 0 || !g_fb_mem || !frame) return;
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > FB_WIDTH) w = FB_WIDTH - x;
    if (y + h > FB_HEIGHT) h = FB_HEIGHT - y;
    if (w <= 0 || h <= 0) return;
    for (size_t off = 0; off + FB_SIZE <= g_fb_size && off < FB_SIZE * (size_t)s_copies; off += FB_SIZE) {
        /* page flipping: only the page shown; the next frame is copied whole into another */
        if (s_pages >= 2 && off != (size_t)s_shown * FB_SIZE) continue;
        uint16_t *page = (uint16_t *)((uint8_t *)g_fb_mem + off);
        for (int r = y; r < y + h; r++)
            memcpy(&page[r * FB_WIDTH + x], &frame[r * FB_WIDTH + x], (size_t)w * sizeof(uint16_t));
    }
}

static FILE *s_timing_log = NULL;
static uint64_t s_timing_checked_ms = 0;

void frame_timing_poll(void) {
    uint64_t now = get_monotonic_ms();
    if (s_timing_checked_ms && now - s_timing_checked_ms < 1000) return;
    s_timing_checked_ms = now;
    bool want = access(FRAME_TIMING_FLAG, F_OK) == 0;
    /* Frames are recorded while g_render_mutex is held, from any thread that draws */
    pthread_mutex_lock(&g_render_mutex);
    if (want && !s_timing_log) {
        s_timing_log = fopen(FRAME_TIMING_LOG, "a");
        if (s_timing_log) fprintf(s_timing_log, "# ms screen theme layout render_us present_us flipped decodes scales\n");
    } else if (!want && s_timing_log) {
        fclose(s_timing_log);
        s_timing_log = NULL;
    }
    pthread_mutex_unlock(&g_render_mutex);
}

bool frame_timing_enabled(void) {
    return s_timing_log != NULL;
}

void frame_timing_record(const frame_timing_t *t) {
    if (!s_timing_log) return;
    fprintf(s_timing_log, "%llu %s %s %s %u %u %d %d %d\n", (unsigned long long)get_monotonic_ms(),
            t->screen, t->theme, t->layout, t->render_us, t->present_us, t->flipped ? 1 : 0,
            t->decodes, t->scales);
    fflush(s_timing_log);
}
