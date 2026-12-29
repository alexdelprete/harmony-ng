/* Pictures from the Hub, full screen: remote_picture.h */
#include "remote_picture.h"
#include "remote_blob.h"
#include "remote_fb.h"
#include "remote_link.h"
#include "remote_power.h"
#include "remote_state.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>

/* MPEG-1 video: integers only, and a third of a JPEG's bytes and decoding time for the same picture */
#pragma GCC push_options
#pragma GCC optimize("O2")
#define PLM_NO_STDIO
#define PLM_MALLOC(sz) malloc((sz) + 1024) /* a damaged stream's half pixels read a row past a plane */
#define PLM_FREE(p) free(p)
#define PLM_REALLOC(p, sz) realloc(p, sz)
#define PL_MPEG_IMPLEMENTATION
#include "pl_mpeg.h"

#define PIC_PART      "/tmp/.picture.part"
#define PIC_DECODE    "/tmp/.picture.new"
#define MPEG_PAD      136   /* zeros after the data: pl_mpeg wants this much behind a sequence header */
#define PIC_SHOW_MS   15000 /* without a new picture the view closes */
#define PIC_CLOSED_MS 5000  /* the Hub's stream, still going, is refused this long after a close */

static pthread_mutex_t s_lock = PTHREAD_MUTEX_INITIALIZER;
static uint16_t *s_pixels;          /* the decoded picture, FB_WIDTH x FB_HEIGHT; NULL without a view */
static uint64_t s_shown_ms, s_closed_ms;
static pthread_cond_t s_changed = PTHREAD_COND_INITIALIZER; /* s_decoding, one waiter on either side */
static bool s_decoding, s_failed;
static uint64_t s_failed_ms;

/* under s_lock: the user closed the view, and the Hub's stream may still go on */
static bool closed_lately(uint64_t now) {
    return s_closed_ms && ms_since(now, s_closed_ms) < PIC_CLOSED_MS;
}

static uint8_t accept_picture(uint8_t fmt, uint32_t size, uint32_t crc) {
    (void)crc;
    if (fmt != RF_BLOB_FMT_RAW) return RF_BLOB_BAD_KIND;
    if (size > RF_PICTURE_MAX_BYTES) return RF_BLOB_TOO_LARGE;
    uint64_t now = get_monotonic_ms();
    pthread_mutex_lock(&s_lock);
    bool closed = closed_lately(now);
    if (closed) s_closed_ms = now; /* until the Hub stops */
    pthread_mutex_unlock(&s_lock);
    return closed ? RF_BLOB_CLOSED : RF_BLOB_OK;
}

/* The colour that a sum of Y and its colour differences gives, clamped, at its place in RGB565: no
 * multiplication for a pixel. BT.601. */
#define LUT_ZERO 384
static uint16_t s_red[1024], s_green[1024], s_blue[1024];

static int clamp8(int v) {
    return v < 0 ? 0 : v > 255 ? 255 : v;
}

static void lut_init(void) {
    for (int i = 0; i < 1024; i++) {
        int c = clamp8((i - LUT_ZERO - 16) * 298 / 256);
        s_red[i] = (uint16_t)(c >> 3 << 11);
        s_green[i] = (uint16_t)(c >> 2 << 5);
        s_blue[i] = (uint16_t)(c >> 3);
    }
}

/* In the middle of the screen; at twice the size when that fits */
static void draw_yuv(const plm_frame_t *f, uint16_t *out) {
    int w = (int)f->width, h = (int)f->height;
    int k = w * 2 <= FB_WIDTH && h * 2 <= FB_HEIGHT ? 2 : 1;
    if (w * k < FB_WIDTH || h * k < FB_HEIGHT) memset(out, 0, sizeof(uint16_t) * FB_WIDTH * FB_HEIGHT);
    uint16_t *row = out + (FB_HEIGHT - h * k) / 2 * FB_WIDTH + (FB_WIDTH - w * k) / 2;
    for (int y = 0; y < h; y++, row += FB_WIDTH * k) {
        const uint8_t *l = f->y.data + y * (int)f->y.width;
        const uint8_t *u = f->cb.data + y / 2 * (int)f->cb.width, *v = f->cr.data + y / 2 * (int)f->cr.width;
        uint16_t *p = row;
        for (int x = 0; x < w; x += 2, l += 2) {
            int cb = *u++ - 128, cr = *v++ - 128;
            const uint16_t *red = s_red + LUT_ZERO + (cr * 351 >> 8);
            const uint16_t *green = s_green + LUT_ZERO - ((cb * 86 + cr * 179) >> 8);
            const uint16_t *blue = s_blue + LUT_ZERO + (cb * 444 >> 8);
            uint16_t a = red[l[0]] | green[l[0]] | blue[l[0]], b = red[l[1]] | green[l[1]] | blue[l[1]];
            *p++ = a;
            if (k == 2) *p++ = a, *p++ = b;
            *p++ = b;
        }
        if (k == 2) memcpy(row + FB_WIDTH, row, sizeof(uint16_t) * (size_t)w * 2);
    }
}
#pragma GCC pop_options

static uint16_t *s_next; /* the decoder's: the next picture is drawn here */

static void show_next(void) {
    uint64_t now = get_monotonic_ms();
    pthread_mutex_lock(&s_lock);
    if (!closed_lately(now)) {
        if (!s_pixels) g_wake_requested = 1; /* the power manager turns the screen on */
        g_last_activity_time = time(NULL); /* video playback keeps the screen on */
        uint16_t *old = s_pixels;
        s_pixels = s_next;
        s_next = old;
        s_shown_ms = now;
        s_closed_ms = 0;
        g_screen_dirty = true;
    }
    pthread_mutex_unlock(&s_lock);
    link_tx_wake();
}

static plm_video_t *s_video; /* the decoder's while s_decoding, else under s_lock */

static void video_drop(void) {
    if (s_video) plm_video_destroy(s_video);
    s_video = NULL;
}

static bool next_ready(void) {
    return s_next || (s_next = malloc(sizeof(uint16_t) * FB_WIDTH * FB_HEIGHT));
}

/* One or more whole pictures of an MPEG-1 video without B pictures. A stream starts with a sequence
 * header; what comes without one builds on the picture before. */
static bool decode_mpeg(uint8_t *data, size_t len) {
    static uint8_t s_head[12 + 2 * 64]; /* the sequence header: size, rate, quantiser tables */
    if (data[3] == PLM_START_SEQUENCE) {
        int w = data[4] << 4 | data[5] >> 4, h = (data[5] & 15) << 8 | data[6];
        if (!w || !h || w > FB_WIDTH || h > FB_HEIGHT || (w | h) & 1) return false;
        /* pl_mpeg reads the first one only: another size, or another source's tables, start over */
        size_t n = 12 + (data[11] & 2 ? 64 : 0);
        if (data[n - 1] & 1) n += 64;
        if (memcmp(s_head, data, n) != 0) video_drop();
        memcpy(s_head, data, n);
    } else if (!s_video) {
        return false;
    }
    plm_buffer_t *b = plm_buffer_create_with_memory(data, len, 0);
    b->has_ended = 1; /* all bytes of the blob are in memory: decode the last picture too */
    if (!s_video) {
        s_video = plm_video_create_with_buffer(b, 0);
        plm_video_set_no_delay(s_video, 1);
    } else {
        s_video->buffer = b;
        s_video->start_code = -1;
    }
    bool ok = false;
    plm_frame_t *f;
    int pics = 0;
    while (pics < 128 && (f = plm_video_decode(s_video)) && (ok = next_ready())) {
        pics++;
        draw_yuv(f, s_next);
        show_next();
    }
    plm_buffer_destroy(b);
    if (!ok) video_drop();
    return ok;
}

static bool decode_file(const char *path) {
    struct stat st;
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    uint8_t *data = fstat(fileno(f), &st) == 0 && st.st_size > 0 && st.st_size <= (off_t)RF_PICTURE_MAX_BYTES
                        ? calloc(1, (size_t)st.st_size + MPEG_PAD) : NULL;
    size_t len = data ? fread(data, 1, (size_t)st.st_size, f) : 0;
    fclose(f);
    bool ok;
    if (len > 8 && data[0] == 0 && data[1] == 0 && data[2] == 1) {
        ok = decode_mpeg(data, len + MPEG_PAD);
    } else {
        ok = next_ready() && fb_decode_jpeg(path, s_next);
        if (ok) show_next();
    }
    free(data);
    return ok;
}

/* Decoding takes a third of a picture's time: here, while the next one comes in */
static void *decoder(void *arg) {
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&s_lock);
        while (!s_decoding) pthread_cond_wait(&s_changed, &s_lock);
        pthread_mutex_unlock(&s_lock);
        bool ok = decode_file(PIC_DECODE);
        unlink(PIC_DECODE);
        pthread_mutex_lock(&s_lock);
        s_failed_ms = get_monotonic_ms();
        s_failed = !ok && !closed_lately(s_failed_ms);
        if (!s_pixels) { /* closed */
            free(s_next);
            s_next = NULL;
            video_drop();
        }
        s_decoding = false;
        pthread_cond_signal(&s_changed);
        pthread_mutex_unlock(&s_lock);
    }
    return NULL;
}

/* Waits for the picture before this one, and reports that one's fault: a stream does not run ahead. A
 * fault from before the view ended is of another stream. */
static uint8_t show_picture(const char *path, uint8_t *detail) {
    (void)detail;
    pthread_mutex_lock(&s_lock);
    while (s_decoding) pthread_cond_wait(&s_changed, &s_lock);
    bool ok = !(s_failed && ms_since(get_monotonic_ms(), s_failed_ms) <= PIC_SHOW_MS) && rename(path, PIC_DECODE) == 0;
    s_failed = false;
    if (ok) {
        s_decoding = true;
        pthread_cond_signal(&s_changed);
    }
    pthread_mutex_unlock(&s_lock);
    return ok ? RF_BLOB_OK : RF_BLOB_INSTALL_FAILED;
}

static const remote_blob_kind_t s_kind = { RF_BLOB_KIND_PICTURE, PIC_PART, accept_picture, show_picture, true };

void remote_picture_init(void) {
    pthread_t t;
    lut_init();
    if (pthread_create(&t, NULL, decoder, NULL) != 0) return;
    pthread_detach(t);
    remote_blob_register(&s_kind);
}

bool remote_picture_active(void) {
    pthread_mutex_lock(&s_lock);
    bool on = s_pixels != NULL;
    pthread_mutex_unlock(&s_lock);
    return on;
}

void remote_picture_draw(void) {
    pthread_mutex_lock(&s_lock);
    if (s_pixels) memcpy(g_backbuffer, s_pixels, sizeof(uint16_t) * FB_WIDTH * FB_HEIGHT);
    pthread_mutex_unlock(&s_lock);
}

static bool end_view(bool by_user) {
    pthread_mutex_lock(&s_lock);
    uint64_t now = get_monotonic_ms();
    bool on = s_pixels && (by_user || ms_since(now, s_shown_ms) > PIC_SHOW_MS);
    if (on) {
        free(s_pixels);
        s_pixels = NULL;
        if (!s_decoding) { /* else the decoder does it */
            free(s_next);
            s_next = NULL;
            video_drop();
        }
        if (by_user) s_closed_ms = now, s_failed = false;
    }
    pthread_mutex_unlock(&s_lock);
    if (on) g_screen_dirty = true;
    return on;
}

bool remote_picture_close(void) {
    return end_view(true);
}

void remote_picture_tick(void) {
    end_view(false);
}
