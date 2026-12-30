#include "remote/remote_fb.h"
#include "remote/remote_i18n.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "remote/remote_ui.h"
#include "remote/remote_state.h"
time_t __wrap_ui_wall_time(void) { return 1700000000; }

static void check_english_layout(void) {
    g_fb_mem = calloc(1, FB_SIZE);
    unsigned char *english = malloc(FB_SIZE);
    assert(g_fb_mem && english);
    g_fb_size = FB_SIZE;
    g_rf_fd = -1;
    g_screen_on = true;
    const settings_subview_t pages[] = {
        SETTINGS_VIEW_CATEGORIES, SETTINGS_VIEW_DISPLAY, SETTINGS_VIEW_TOUCH
    };
    for (int size = 0; size < 3; size++) {
        theme_apply_font_size(size);
        for (unsigned i = 0; i < sizeof(pages) / sizeof(pages[0]); i++) {
            g_settings_subview = pages[i];
            g_language = REMOTE_LANG_EN;
            memset(g_fb_mem, 0, FB_SIZE);
            render_settings_screen();
            memcpy(english, g_fb_mem, FB_SIZE);
            g_language = REMOTE_LANG_HE;
            memset(g_fb_mem, 0, FB_SIZE);
            render_settings_screen();
            assert(memcmp(english, g_fb_mem, FB_SIZE) == 0);
        }
        header_layout_t en, he;
        g_language = REMOTE_LANG_EN;
        header_layout(&en);
        memset(g_fb_mem, 0, FB_SIZE);
        render_header();
        memcpy(english, g_fb_mem, FB_SIZE);
        g_language = REMOTE_LANG_HE;
        header_layout(&he);
        memset(g_fb_mem, 0, FB_SIZE);
        render_header();
        assert(en.link_x == he.link_x && en.link_w == he.link_w);
        assert(memcmp(english, g_fb_mem, FB_SIZE) == 0);
    }
    free(english);
    free(g_fb_mem);
    g_fb_mem = NULL;
}

static void draw_text(uint16_t *out, const char *text) {
    memset(g_backbuffer, 0, sizeof(g_backbuffer));
    fb_draw_text_aa(10, 20, text, 0xffff, &g_font_main);
    memcpy(out, g_backbuffer, sizeof(g_backbuffer));
    memset(g_backbuffer, 0, sizeof(g_backbuffer));
}

typedef struct { int x0, y0, x1, y1; } ink_t;

/* The box around what is drawn in the rows from y0 up to y1 */
static ink_t ink_box(const uint16_t *pic, int y0, int y1) {
    ink_t b = {FB_WIDTH, FB_HEIGHT, -1, -1};
    for (int y = y0; y < y1; y++)
        for (int x = 0; x < FB_WIDTH; x++) {
            if (!pic[y * FB_WIDTH + x]) continue;
            if (x < b.x0) b.x0 = x;
            if (x > b.x1) b.x1 = x;
            if (y < b.y0) b.y0 = y;
            if (y > b.y1) b.y1 = y;
        }
    return b;
}

static bool same_picture(const char *a, const char *b) {
    static uint16_t one[FB_WIDTH * FB_HEIGHT], other[FB_WIDTH * FB_HEIGHT];
    draw_text(one, a);
    draw_text(other, b);
    return memcmp(one, other, sizeof(one)) == 0;
}

/* The accented letter is the plain one from the row `top` down, and above it the font's own mark:
 * one row of space, centred, within the letter's cell. A diaeresis is two marks with a gap. */
static void check_mark(const char *accented, const char *plain, const char *mark, bool mirror, int top) {
    static uint16_t a[FB_WIDTH * FB_HEIGHT], p[FB_WIDTH * FB_HEIGHT], m[FB_WIDTH * FB_HEIGHT];
    draw_text(a, accented);
    draw_text(p, plain);
    draw_text(m, mark);
    size_t below = (size_t)top * FB_WIDTH;
    assert(memcmp(a + below, p + below, sizeof(a) - below * sizeof(a[0])) == 0);
    ink_t at = ink_box(a, 0, top), own = ink_box(m, 0, FB_HEIGHT), letter = ink_box(p, top, FB_HEIGHT);
    int w = own.x1 - own.x0 + 1, h = own.y1 - own.y0 + 1, dots = mark[0] == '.' ? 2 : 1;
    assert(at.x1 >= 0 && at.y1 - at.y0 + 1 == h);
    assert(top - at.y1 >= 2 && top - at.y1 <= 3);
    assert(abs((at.x0 + at.x1) - (letter.x0 + letter.x1)) <= 2);
    assert(at.x0 >= 10 - 1 && at.x1 <= 10 + fb_text_width_aa(plain, &g_font_main));
    assert(at.x1 - at.x0 + 1 >= dots * w + (dots - 1) && at.x1 - at.x0 + 1 <= dots * w + 2 * (dots - 1));
    for (int d = 0; d < dots; d++) {
        int left = d ? at.x1 - w + 1 : at.x0;
        for (int y = 0; y < h; y++)
            for (int x = 0; x < w; x++)
                assert(a[(at.y0 + y) * FB_WIDTH + left + x] ==
                       m[(own.y0 + y) * FB_WIDTH + (mirror ? own.x1 - x : own.x0 + x)]);
    }
    if (dots == 2)
        for (int y = at.y0; y <= at.y1; y++) assert(a[y * FB_WIDTH + at.x0 + w] == 0);
    assert(fb_text_width_aa(accented, &g_font_main) == fb_text_width_aa(plain, &g_font_main));
}

/* The remote makes most accented letters from the letter and the accent of the font in use, without
 * the font asset. The others come from the asset, and are the plain letter without it. */
static void check_accents(bool have_font) {
    static const struct { const char *accented, *plain, *mark; bool mirror; } made[] = {
        {"à", "a", "`", false}, {"è", "e", "`", false}, {"ò", "o", "`", false}, {"ù", "u", "`", false},
        {"À", "A", "`", false}, {"È", "E", "`", false}, {"é", "e", "`", true}, {"ú", "u", "`", true},
        {"É", "E", "`", true}, {"ñ", "n", "~", false}, {"Ñ", "N", "~", false}, {"ä", "a", ".", false},
        {"ö", "o", ".", false}, {"ü", "u", ".", false}, {"Ü", "U", ".", false}};
    for (size_t i = 0; i < sizeof(made) / sizeof(made[0]); i++)
        check_mark(made[i].accented, made[i].plain, made[i].mark, made[i].mirror,
                   20 + g_font_main.glyphs[made[i].plain[0] - 32].oy);

    /* the i without its dot: from the row below the gap on it is the stem of the i */
    static uint16_t pic[FB_WIDTH * FB_HEIGHT];
    draw_text(pic, "i");
    ink_t i_box = ink_box(pic, 0, FB_HEIGHT);
    int gap = i_box.y0 + 1;
    while (gap < i_box.y1 && ink_box(pic, gap, gap + 1).x1 >= 0) gap++;
    assert(gap < (i_box.y0 + i_box.y1) / 2 + 1); /* this font has an empty row there */
    while (ink_box(pic, gap + 1, gap + 2).x1 < 0) gap++;
    check_mark("ì", "i", "`", false, gap + 1);
    check_mark("í", "i", "`", true, gap + 1);

    /* not made: no accent in the font, or one too wide for the letter */
    static const char *const others[][2] = {{"ç", "c"}, {"Ø", "O"}, {"å", "a"}, {"ï", "i"}, {"î", "i"}, {"â", "a"}};
    for (size_t i = 0; i < sizeof(others) / sizeof(others[0]); i++)
        assert(same_picture(others[i][0], others[i][1]) == !have_font);

    /* an i of one row, at the end of the font's data, has no dot to look for */
    font_aa_t small = g_font_main;
    static glyph_aa_t glyphs[95];
    memcpy(glyphs, g_font_main.glyphs, sizeof(glyphs));
    const glyph_aa_t *grave = &g_font_main.glyphs['`' - 32];
    size_t mark_size = (size_t)grave->w * grave->h;
    uint8_t *data = malloc(mark_size + 2);
    assert(data);
    memcpy(data, g_font_main.alpha_data + grave->offset, mark_size);
    data[mark_size] = data[mark_size + 1] = 255;
    glyphs['`' - 32].offset = 0;
    glyphs['i' - 32].w = 2;
    glyphs['i' - 32].h = 1;
    glyphs['i' - 32].offset = mark_size;
    small.glyphs = glyphs;
    small.alpha_data = data;
    static uint16_t plain[FB_WIDTH * FB_HEIGHT];
    fb_draw_text_aa(10, 20, "i", 0xffff, &small);
    memcpy(plain, g_backbuffer, sizeof(plain));
    memset(g_backbuffer, 0, sizeof(g_backbuffer));
    fb_draw_text_aa(10, 20, "ì", 0xffff, &small);
    assert((memcmp(plain, g_backbuffer, sizeof(plain)) == 0) == !have_font);
    memset(g_backbuffer, 0, sizeof(g_backbuffer));
    free(data);
}

int main(int argc, char **argv) {
    int fails_after_start = argc > 1 && !strcmp(argv[1], "fails-after-start");
    int expected = argc > 1 && (!strcmp(argv[1], "ready") || fails_after_start);
    assert(fb_text_support_available() == expected);
    check_accents(!(argc > 1 && !strcmp(argv[1], "no-font")));
    g_language = REMOTE_LANG_HE;
    if (fails_after_start) {
        uint32_t out[512];
        fb_text_visual("שלום", out, 512);
        assert(!fb_text_support_available());
        expected = 0;
    }
    assert(remote_lang_is_rtl() == (bool)expected);
    g_language = REMOTE_LANG_EN;
    assert(!remote_lang_is_rtl());
    g_language = REMOTE_LANG_HE;
    if (!expected) {
        check_english_layout();
        assert(!strcmp(tr(STR_LANGUAGE), "Language"));
        assert(g_language == REMOTE_LANG_HE); /* no settings loss on fallback */
        for (int i = 0; i < 1000; i++) {
            uint32_t out[512];
            fb_text_visual("שלום 123", out, 512);
            fb_draw_text_aa(0, 0, "שלום", 0xffff, &g_font_main);
        }
    } else {
        assert(strcmp(tr(STR_LANGUAGE), "Language"));
        for (int i = 0; i < 1000; i++) {
            uint32_t out[512];
            assert(fb_text_visual("שלום", out, 512) == 4);
            assert(out[0] == 0x5dd && out[3] == 0x5e9);
        }
    }
    puts("PASS: external text support and bounded fallback");
    return 0;
}
