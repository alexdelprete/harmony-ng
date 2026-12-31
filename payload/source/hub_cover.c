/*
 * hub_cover: short-lived helper process that decodes a fetched cover image (JPEG or PNG),
 * rejects images larger than 1024x1024 pixels before decoding, center-crops and resizes to
 * at most 120x120, quantizes to 64/32/16 colors as a palette PNG <= 8192 bytes, and writes
 * it atomically (docs/NOW_PLAYING_DESIGN.md section 6.4-6.5).
 *
 * Usage: hub_cover <input_image> <output_png>
 * Stdout on success: "<16-hex-hash> <bytes> <colors>\n"
 * Never accepts or logs any URL.
 */

#define _GNU_SOURCE
#include "cover_png.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>

#define STB_IMAGE_IMPLEMENTATION
#define STB_IMAGE_STATIC
#define STBI_ONLY_JPEG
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

static void apply_limits(void) {
    (void)nice(10);

    struct rlimit cpu;
    cpu.rlim_cur = 10;
    cpu.rlim_max = 10;
    (void)setrlimit(RLIMIT_CPU, &cpu);

#if defined(__linux__) && !defined(__SANITIZE_ADDRESS__)
    long mb = 16;
    const char *env = getenv("HARMONY_COVER_RLIMIT_AS_MB");
    if (env && env[0]) {
        long v = strtol(env, NULL, 10);
        if (v >= 0 && v <= 512) mb = v;
    }
    if (mb > 0) {
        struct rlimit mem;
        mem.rlim_cur = (rlim_t)mb * 1024u * 1024u;
        mem.rlim_max = mem.rlim_cur;
        (void)setrlimit(RLIMIT_AS, &mem);
    }
#endif
}

static uint8_t *read_file_capped(const char *path, size_t max_bytes, size_t *out_len) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return NULL;
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 ||
        (size_t)st.st_size > max_bytes) {
        close(fd);
        return NULL;
    }
    size_t sz = (size_t)st.st_size;
    uint8_t *buf = (uint8_t *)malloc(sz);
    if (!buf) { close(fd); return NULL; }
    size_t off = 0;
    while (off < sz) {
        ssize_t n = read(fd, buf + off, sz - off);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            free(buf);
            close(fd);
            return NULL;
        }
        off += (size_t)n;
    }
    close(fd);
    *out_len = sz;
    return buf;
}

static int write_file_atomic(const char *out_path, const uint8_t *data, size_t len) {
    char tmp[512];
    int n = snprintf(tmp, sizeof(tmp), "%s.tmp.%ld", out_path, (long)getpid());
    if (n < 0 || (size_t)n >= sizeof(tmp)) return -1;
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return -1;
    size_t off = 0;
    while (off < len) {
        ssize_t w = write(fd, data + off, len - off);
        if (w <= 0) {
            if (w < 0 && errno == EINTR) continue;
            close(fd);
            unlink(tmp);
            return -1;
        }
        off += (size_t)w;
    }
    if (close(fd) != 0) {
        unlink(tmp);
        return -1;
    }
    if (rename(tmp, out_path) != 0) {
        unlink(tmp);
        return -1;
    }
    return 0;
}

int main(int argc, char **argv) {
    if (argc != 3 || !argv[1][0] || !argv[2][0]) {
        fprintf(stderr, "usage: hub_cover <input_image> <output_png>\n");
        return 2;
    }
    apply_limits();

    size_t in_len = 0;
    uint8_t *in_buf = read_file_capped(argv[1], COVER_PNG_MAX_INPUT_BYTES, &in_len);
    if (!in_buf) {
        fprintf(stderr, "hub_cover: unreadable or oversized input\n");
        return 1;
    }

    int w = 0, h = 0, comp = 0;
    if (!stbi_info_from_memory(in_buf, (int)in_len, &w, &h, &comp) ||
        w <= 0 || h <= 0 || w > COVER_PNG_MAX_INPUT_DIM || h > COVER_PNG_MAX_INPUT_DIM) {
        free(in_buf);
        fprintf(stderr, "hub_cover: unsupported image or dimensions exceed %dx%d\n",
                COVER_PNG_MAX_INPUT_DIM, COVER_PNG_MAX_INPUT_DIM);
        return 1;
    }

    unsigned char *rgb = stbi_load_from_memory(in_buf, (int)in_len, &w, &h, &comp, 3);
    free(in_buf); /* release encoded bytes immediately to cut peak RAM */
    if (!rgb) {
        fprintf(stderr, "hub_cover: decode failed\n");
        return 1;
    }

    uint8_t *png = NULL;
    size_t png_len = 0;
    int colors = 0;
    int rc = cover_png_encode(rgb, w, h, COVER_PNG_DEFAULT_MAX_SIDE,
                              COVER_PNG_DEFAULT_MAX_BYTES, &png, &png_len, &colors);
    stbi_image_free(rgb);
    if (rc != 0) {
        fprintf(stderr, "hub_cover: encode exceeded %d bytes\n", COVER_PNG_DEFAULT_MAX_BYTES);
        return 1;
    }

    if (write_file_atomic(argv[2], png, png_len) != 0) {
        free(png);
        fprintf(stderr, "hub_cover: write failed\n");
        return 1;
    }

    char hash[COVER_PNG_HASH_HEX_LEN + 1];
    cover_png_hash16(png, png_len, hash);
    free(png);

    printf("%s %zu %d\n", hash, png_len, colors);
    return 0;
}
