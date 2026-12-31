#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cover_png.h"

#define STB_IMAGE_IMPLEMENTATION
#define STB_IMAGE_STATIC
#define STBI_ONLY_PNG
#define STBI_NO_STDIO
#define STBI_NO_LINEAR
#define STBI_NO_HDR
#define STBI_NO_FAILURE_STRINGS
#define STBI_NO_SIMD
#define STBI_ASSERT(x) ((void)0)
#if defined(__GNUC__)
#pragma GCC diagnostic ignored "-Wunused-function"
#endif
#include "stb_image.h"

static int g_pass;

static void check(int cond, const char *name) {
    if (!cond) {
        fprintf(stderr, "FAIL: %s\n", name);
        exit(1);
    }
    g_pass++;
}

static void fill_album_gradient(uint8_t *rgb, int w, int h) {
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            uint8_t *p = rgb + ((size_t)y * (size_t)w + (size_t)x) * 3u;
            int band = (x * 4 / w) + (y * 3 / h);
            p[0] = (uint8_t)((x * 200 / w) + (band & 1) * 40);
            p[1] = (uint8_t)((y * 180 / h) + (band % 3) * 20);
            p[2] = (uint8_t)(255 - ((x + y) * 180 / (w + h)));
        }
    }
}

static void fill_noisy_cover(uint8_t *rgb, int w, int h) {
    uint32_t s = 0x12345678u;
    for (int i = 0; i < w * h * 3; i++) {
        s = s * 1664525u + 1013904223u;
        rgb[i] = (uint8_t)(s >> 24);
    }
}

static int is_lower_hex16(const char *h) {
    if (strlen(h) != 16) return 0;
    for (int i = 0; i < 16; i++) {
        char c = h[i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return 0;
    }
    return 1;
}

int main(void) {
    /* 1. Gradient wide image (600x400) -> center-cropped & resized to 120x120 indexed PNG <= 8192 B. */
    uint8_t *grad = (uint8_t *)malloc(600u * 400u * 3u);
    assert(grad);
    fill_album_gradient(grad, 600, 400);

    uint8_t *png = NULL;
    size_t png_len = 0;
    int colors = 0;
    check(cover_png_encode(grad, 600, 400, 120, 8192, &png, &png_len, &colors) == 0,
          "gradient encodes <= 8192 bytes");
    check(png != NULL && png_len > 33 && png_len <= 8192, "gradient PNG size within limit");
    check(colors == 64 || colors == 32 || colors == 16, "gradient chose valid palette step");
    check(png[0] == 137 && png[1] == 80 && png[2] == 78 && png[3] == 71, "PNG signature valid");
    /* IHDR color type is at offset 8 (sig) + 4 (len) + 4 (type) + 9 = 25 */
    check(png[25] == 3, "PNG color type is indexed (3)");

    int dw = 0, dh = 0, dc = 0;
    unsigned char *dec = stbi_load_from_memory(png, (int)png_len, &dw, &dh, &dc, 3);
    check(dec != NULL, "stb_image decodes encoded gradient PNG");
    check(dw == 120 && dh == 120, "decoded dimensions are 120x120");
    stbi_image_free(dec);

    char h1[17], h2[17];
    cover_png_hash16(png, png_len, h1);
    cover_png_hash16(png, png_len, h2);
    check(is_lower_hex16(h1), "hash16 is 16 lowercase hex chars");
    check(strcmp(h1, h2) == 0, "hash16 is deterministic");
    free(png);

    /* 2. Small image (48x32) keeps square 32x32 without upscaling. */
    uint8_t *small = (uint8_t *)malloc(48u * 32u * 3u);
    assert(small);
    fill_album_gradient(small, 48, 32);
    check(cover_png_encode(small, 48, 32, 120, 8192, &png, &png_len, &colors) == 0,
          "small image encodes");
    dec = stbi_load_from_memory(png, (int)png_len, &dw, &dh, &dc, 3);
    check(dec != NULL && dw == 32 && dh == 32, "small image center-cropped to 32x32");
    stbi_image_free(dec);
    free(png);
    free(small);

    /* 3. Explicit 16-color encode uses 4-bit depth and round-trips through stb_image. */
    check(cover_png_encode_colors(grad, 600, 400, 120, 16, &png, &png_len) == 0,
          "16-color encode succeeds");
    check(png[24] == 4, "16-color PNG uses 4-bit depth");
    dec = stbi_load_from_memory(png, (int)png_len, &dw, &dh, &dc, 3);
    check(dec != NULL && dw == 120 && dh == 120, "16-color PNG decodes cleanly");
    stbi_image_free(dec);
    free(png);

    /* 4. Uncompressible pure-noise image exceeding a tight byte cap even at 16 colors is rejected. */
    uint8_t *noise = (uint8_t *)malloc(120u * 120u * 3u);
    assert(noise);
    fill_noisy_cover(noise, 120, 120);
    check(cover_png_encode(noise, 120, 120, 120, 8192, &png, &png_len, &colors) == 0 &&
          png_len <= 8192 && colors == 16,
          "pure noise drops to 16 colors to fit <= 8192 bytes");
    free(png);
    check(cover_png_encode(noise, 120, 120, 120, 2000, &png, &png_len, &colors) == -1,
          "pure noise exceeding tight byte cap rejected");
    free(noise);

    /* 5. Invalid args rejected. */
    check(cover_png_encode(NULL, 10, 10, 120, 8192, &png, &png_len, &colors) == -1,
          "NULL rgb rejected");
    check(cover_png_encode(grad, 0, 10, 120, 8192, &png, &png_len, &colors) == -1,
          "zero width rejected");
    free(grad);

    printf("test_cover_png: %d/%d checks passed\n", g_pass, g_pass);
    return 0;
}
