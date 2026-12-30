/* Pictures from the Hub (remote_picture.c): shown and drawn, too large or no JPEG refused, a close by
 * the user refuses the stream's next pictures until it stops, a view without new pictures ends. Every
 * picture of a blob is shown; another size starts over; damaged headers and slices neither hang the
 * decoder nor write outside its memory (built with ASan). */
#include "remote_picture.c"
#include "remote_blob.h"
#include "remote_fb.h"

#include <assert.h>
#include <signal.h>
#include <stdio.h>
#include <unistd.h>
#include <string.h>

uint16_t g_backbuffer[FB_WIDTH * FB_HEIGHT];
volatile bool g_screen_dirty;
volatile sig_atomic_t g_wake_requested;
time_t g_last_activity_time;
static uint64_t s_now = 100000;
static bool s_good = true;
static const remote_blob_kind_t *s_registered;

uint64_t get_monotonic_ms(void) { return s_now; }
void link_tx_wake(void) {}
void remote_blob_register(const remote_blob_kind_t *k) { s_registered = k; }
bool fb_decode_jpeg(const char *path, uint16_t *out) {
    (void)path;
    for (int i = 0; s_good && i < FB_WIDTH * FB_HEIGHT; i++) out[i] = 0x1234;
    return s_good;
}

/* 48x32, red for two pictures and then blue: ffmpeg -c:v mpeg1video -bf 0 -g 3 -q:v 2. The first picture, the rest */
static const uint8_t k_mpeg_first[] = {
    0x00, 0x00, 0x01, 0xb3, 0x03, 0x00, 0x20, 0x13, 0xff, 0xff, 0xe0, 0x18, 0x00, 0x00, 0x01, 0xb8, 0x00,
    0x08, 0x00, 0x40, 0x00, 0x00, 0x01, 0x00, 0x00, 0x0f, 0xff, 0xf8, 0x00, 0x00, 0x01, 0x01, 0x13, 0xf2,
    0x14, 0xa5, 0x2f, 0x99, 0xbf, 0x70, 0xb9, 0x4a, 0x52, 0x22, 0xe5, 0x29, 0x48, 0x88, 0x00, 0x00, 0x01,
    0x02, 0x13, 0xf2, 0x14, 0xa5, 0x2f, 0x99, 0xbf, 0x70, 0xb9, 0x4a, 0x52, 0x22, 0xe5, 0x29, 0x48, 0x88
};
static const uint8_t k_mpeg_rest[] = {
    0x00, 0x00, 0x01, 0x00, 0x00, 0x57, 0xff, 0xf8, 0x80, 0x00, 0x00, 0x01, 0x01, 0x12, 0x76, 0x70, 0x00,
    0x00, 0x01, 0x02, 0x12, 0x76, 0x70, 0x00, 0x00, 0x01, 0xb3, 0x03, 0x00, 0x20, 0x13, 0xff, 0xff, 0xe0,
    0x18, 0x00, 0x00, 0x01, 0xb8, 0x00, 0x08, 0x01, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x0f, 0xff, 0xf8,
    0x00, 0x00, 0x01, 0x01, 0x13, 0xf9, 0x45, 0x29, 0x4b, 0xf7, 0x0b, 0xcd, 0xb9, 0x4a, 0x52, 0x22, 0xe5,
    0x29, 0x48, 0x88, 0x00, 0x00, 0x01, 0x02, 0x13, 0xf9, 0x45, 0x29, 0x4b, 0xf7, 0x0b, 0xcd, 0xb9, 0x4a,
    0x52, 0x22, 0xe5, 0x29, 0x48, 0x88, 0x00, 0x00, 0x01, 0x00, 0x00, 0x57, 0xff, 0xf8, 0x80, 0x00, 0x00,
    0x01, 0x01, 0x12, 0x76, 0x70, 0x00, 0x00, 0x01, 0x02, 0x12, 0x76, 0x70
};

/* decoded on a thread of its own */
#define WAIT(cond) do { for (int i_ = 0; !(cond) && i_ < 2000; i_++) usleep(1000); assert(cond); } while (0)
static void decoded(void) {
    pthread_mutex_lock(&s_lock);
    while (s_decoding) pthread_cond_wait(&s_changed, &s_lock);
    pthread_mutex_unlock(&s_lock);
}
static uint8_t put_data(const void *data, size_t len) {
    uint8_t detail = 0;
    FILE *f = fopen("/tmp/test_remote_picture.jpg", "w");
    assert(f);
    fwrite(data, 1, len, f);
    fclose(f);
    return s_registered->install("/tmp/test_remote_picture.jpg", &detail);
}
static uint8_t put(void) { return put_data("a JPEG", 6); }

static uint16_t shown(int x, int y) {
    remote_picture_draw();
    return g_backbuffer[y * FB_WIDTH + x];
}

/* Refused by the decoder: the fault is the answer to the next one */
static void bad(const uint8_t *data, size_t len) {
    assert(put_data(data, len) == RF_BLOB_OK && put_data(k_mpeg_first, sizeof(k_mpeg_first)) == RF_BLOB_INSTALL_FAILED);
}

static void test_mpeg_more(void) {
    const int x = FB_WIDTH / 2, y = FB_HEIGHT / 2;
    uint8_t d[sizeof(k_mpeg_first) + 8];
#define RED(c) ((c) >> 11 > 28 && ((c) & 31) < 3)
#define BLUE_AT  23 /* the third picture, with a sequence header */
#define BLUE_LEN 68
#define FIRST() memcpy(d, k_mpeg_first, sizeof(k_mpeg_first))
    /* sizes that do not fit or are odd (bytes 4 to 6: 12 bits each) */
    static const uint8_t sizes[][3] = { { 0x02, 0xf0, 0x20 }, { 0x03, 0x00, 0x1f }, { 0x03, 0x01, 0x42 }, { 0, 0, 0x20 }, { 0x03, 0, 0 } };
    for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
        FIRST();
        memcpy(&d[4], sizes[i], 3);
        bad(d, sizeof(k_mpeg_first));
    }
    assert(!remote_picture_active());

    /* blue and then red in one blob: the last one is shown, and it keeps the screen on */
    uint8_t two[sizeof(k_mpeg_rest) + sizeof(k_mpeg_first)];
    memcpy(two, &k_mpeg_rest[BLUE_AT], sizeof(k_mpeg_rest) - BLUE_AT);
    memcpy(&two[sizeof(k_mpeg_rest) - BLUE_AT], k_mpeg_first, sizeof(k_mpeg_first));
    g_last_activity_time = 0;
    assert(put_data(&k_mpeg_rest[BLUE_AT], BLUE_LEN) == RF_BLOB_OK);
    WAIT(remote_picture_active() && !RED(shown(x, y)));
    assert(g_last_activity_time != 0);
    assert(put_data(two, sizeof(k_mpeg_rest) - BLUE_AT + sizeof(k_mpeg_first)) == RF_BLOB_OK);
    WAIT(RED(shown(x, y)));

    /* 32x32 after 48x32 */
    FIRST();
    d[4] = 0x02;
    assert(shown(x - 48, y) != 0 && put_data(d, sizeof(k_mpeg_first)) == RF_BLOB_OK);
    WAIT(shown(x - 48, y) == 0);
    assert(RED(shown(x - 32, y)) && shown(x - 33, y) == 0);

    /* a picture of type 0, one cut after its start code, a P picture with f_code 0: each ends */
    static const uint8_t type0[] = { 0, 0, 1, 0, 0, 0x47, 0xff, 0xf8, 0x80, 0, 0, 1, 1, 0x12, 0x76, 0x70 };
    static const uint8_t cut[] = { 0, 0, 1, 0, 0, 0, 0, 0, 0, 0 };
    static const uint8_t fcode0[] = { 0, 0, 1, 0, 0, 0x57, 0xff, 0xf8, 0x00, 0, 0, 1, 1, 0x12, 0x76, 0x70 };
    assert(put_data(k_mpeg_first, sizeof(k_mpeg_first)) == RF_BLOB_OK);
    const struct { const uint8_t *p; size_t n; } hdr[] = { { type0, sizeof(type0) }, { cut, sizeof(cut) }, { fcode0, sizeof(fcode0) } };
    for (int i = 0; i < 3; i++) {
        alarm(20); /* the next one waits for it */
        assert(put_data(hdr[i].p, hdr[i].n) == RF_BLOB_OK);
        put_data(k_mpeg_first, sizeof(k_mpeg_first));
        put_data(k_mpeg_first, sizeof(k_mpeg_first));
        alarm(0);
    }

    /* a slice whose first macroblock has no valid address: it was written in front of the planes */
    FIRST();
    d[32] = 0x10;
    d[33] = 0x03;
    for (int i = 0; i < 3; i++) put_data(d, sizeof(k_mpeg_first)); /* into each of the decoder's frames */
    put_data(k_mpeg_first, sizeof(k_mpeg_first));
    put_data(k_mpeg_first, sizeof(k_mpeg_first));
    WAIT(RED(shown(x, y)));

    /* 128 pictures of a blob at most: the red one after them is not shown, and the next blob, an I picture
     * without a sequence header, is read from its start */
    static uint8_t many[BLUE_LEN + 128 * 32 + sizeof(k_mpeg_first)];
    size_t n = BLUE_LEN;
    memcpy(many, &k_mpeg_rest[BLUE_AT], BLUE_LEN);
    for (int i = 0; i < 128; i++, n += BLUE_AT) memcpy(&many[n], k_mpeg_rest, BLUE_AT);
    memcpy(&many[n], k_mpeg_first, sizeof(k_mpeg_first));
    assert(put_data(many, n + sizeof(k_mpeg_first)) == RF_BLOB_OK);
    WAIT(!RED(shown(x, y)));
    usleep(200000);
    assert(!RED(shown(x, y)));
    assert(put_data(&k_mpeg_first[20], sizeof(k_mpeg_first) - 20) == RF_BLOB_OK);
    WAIT(RED(shown(x, y)));

    /* the stream goes on after the user closed the view and it stopped for a while: it begins again */
    decoded();
    assert(remote_picture_close());
    s_now += 6000;
    assert(put_data(k_mpeg_rest, BLUE_AT) == RF_BLOB_OK && put_data(k_mpeg_first, sizeof(k_mpeg_first)) == RF_BLOB_INSTALL_FAILED);
    assert(put_data(k_mpeg_first, sizeof(k_mpeg_first)) == RF_BLOB_OK);
    WAIT(remote_picture_active());
}

static void test_mpeg(void) {
    assert(put_data(k_mpeg_rest, sizeof(k_mpeg_rest)) == RF_BLOB_OK); /* no beginning: refused */
    assert(put_data(k_mpeg_first, sizeof(k_mpeg_first)) == RF_BLOB_INSTALL_FAILED);
    assert(put_data(k_mpeg_first, sizeof(k_mpeg_first)) == RF_BLOB_OK);
    WAIT(remote_picture_active());
    int x = FB_WIDTH / 2, y = FB_HEIGHT / 2; /* twice the size, in the middle */
    uint16_t c = shown(x, y);
    assert(c >> 11 > 28 && (c & 31) < 3 && shown(x - 48, y - 32) == c && shown(x + 47, y + 31) == c);
    assert(shown(x - 49, y) == 0 && shown(x, y + 32) == 0);
    assert(put_data(k_mpeg_rest, sizeof(k_mpeg_rest)) == RF_BLOB_OK);
    WAIT((shown(x, y) & 31) > 28 && shown(x, y) >> 11 < 3);
    uint8_t wide[sizeof(k_mpeg_first)];
    memcpy(wide, k_mpeg_first, sizeof(wide));
    wide[4] = 0xff; /* 4083 pixels wide */
    assert(put_data(wide, sizeof(wide)) == RF_BLOB_OK && put() == RF_BLOB_INSTALL_FAILED);
    s_now += 16000;
    remote_picture_tick();
    assert(!remote_picture_active());
}

int main(void) {
    remote_picture_init();
    assert(s_registered && s_registered->kind == RF_BLOB_KIND_PICTURE && !remote_picture_active() && !remote_picture_close());
    assert(s_registered->accept(RF_BLOB_FMT_TAR, 100, 1) == RF_BLOB_BAD_KIND);
    assert(s_registered->accept(RF_BLOB_FMT_RAW, RF_PICTURE_MAX_BYTES + 1, 1) == RF_BLOB_TOO_LARGE);
    assert(s_registered->accept(RF_BLOB_FMT_RAW, 9000, 1) == RF_BLOB_OK);
    s_good = false;
    assert(put() == RF_BLOB_OK); /* its fault is the next one's answer */
    assert(put() == RF_BLOB_INSTALL_FAILED && !remote_picture_active() && !g_wake_requested);
    assert(put() == RF_BLOB_OK); /* the last one of its stream is damaged */
    decoded();
    s_now += 16000;
    s_good = true;
    assert(put() == RF_BLOB_OK); /* the first one of the next stream is not refused for it */
    WAIT(remote_picture_active() && g_wake_requested);
    remote_picture_draw();
    assert(g_backbuffer[0] == 0x1234 && g_backbuffer[FB_WIDTH * FB_HEIGHT - 1] == 0x1234);
    g_wake_requested = 0;
    s_now += 14000;
    remote_picture_tick();
    assert(remote_picture_active() && put() == RF_BLOB_OK && put() == RF_BLOB_OK && !g_wake_requested);
    decoded();
    s_now += 14000;
    remote_picture_tick();
    assert(remote_picture_active());

    assert(remote_picture_close() && !remote_picture_active());
    for (int i = 0; i < 5; i++) {
        s_now += 3000; /* the Hub goes on: refused as long as it does */
        assert(s_registered->accept(RF_BLOB_FMT_RAW, 9000, 1) == RF_BLOB_CLOSED);
    }
    s_good = false;
    assert(put() == RF_BLOB_OK); /* one that was on its way does not open the view again, also a damaged one */
    decoded();
    s_good = true;
    assert(!remote_picture_active());
    s_now += 6000;
    assert(s_registered->accept(RF_BLOB_FMT_RAW, 9000, 1) == RF_BLOB_OK);

    assert(put() == RF_BLOB_OK);
    WAIT(remote_picture_active());
    s_now += 16000;
    remote_picture_tick();
    assert(!remote_picture_active());
    assert(s_registered->accept(RF_BLOB_FMT_RAW, 9000, 1) == RF_BLOB_OK); /* a view that ended by itself refuses nothing */
    test_mpeg();
    test_mpeg_more();
    printf("[+] test_remote_picture: all passed\n");
    return 0;
}
