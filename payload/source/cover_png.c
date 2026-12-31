#include "cover_png.h"
#include "sha256.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- Byte buffer ---- */

typedef struct {
    uint8_t *data;
    size_t len;
    size_t cap;
    int oom;
} buf_t;

static int buf_reserve(buf_t *b, size_t add) {
    if (b->oom) return 0;
    if (add > SIZE_MAX - b->len) { b->oom = 1; return 0; }
    size_t need = b->len + add;
    if (need <= b->cap) return 1;
    size_t ncap = b->cap ? b->cap : 1024;
    while (ncap < need) {
        if (ncap > SIZE_MAX / 2) { ncap = need; break; }
        ncap *= 2;
    }
    uint8_t *p = (uint8_t *)realloc(b->data, ncap);
    if (!p) { b->oom = 1; return 0; }
    b->data = p;
    b->cap = ncap;
    return 1;
}

static void buf_put_u8(buf_t *b, uint8_t v) {
    if (buf_reserve(b, 1)) b->data[b->len++] = v;
}

static void buf_put_bytes(buf_t *b, const void *src, size_t n) {
    if (n == 0) return;
    if (buf_reserve(b, n)) {
        memcpy(b->data + b->len, src, n);
        b->len += n;
    }
}

static void buf_put_be32(buf_t *b, uint32_t v) {
    uint8_t t[4] = {
        (uint8_t)((v >> 24) & 0xFFu),
        (uint8_t)((v >> 16) & 0xFFu),
        (uint8_t)((v >> 8) & 0xFFu),
        (uint8_t)(v & 0xFFu)
    };
    buf_put_bytes(b, t, 4);
}

/* ---- CRC-32 (IEEE 802.3) & Adler-32 ---- */

static uint32_t g_crc_tab[256];
static int g_crc_ready;

static void crc_init(void) {
    if (g_crc_ready) return;
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i;
        for (int k = 0; k < 8; k++) c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
        g_crc_tab[i] = c;
    }
    g_crc_ready = 1;
}

static uint32_t crc32_update(uint32_t crc, const uint8_t *p, size_t n) {
    crc_init();
    uint32_t c = crc ^ 0xFFFFFFFFu;
    for (size_t i = 0; i < n; i++) c = g_crc_tab[(c ^ p[i]) & 0xFFu] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

static uint32_t adler32_calc(const uint8_t *p, size_t n) {
    uint32_t a = 1, b = 0;
    for (size_t i = 0; i < n; i++) {
        a += p[i];
        if (a >= 65521u) a -= 65521u;
        b += a;
        if (b >= 65521u) b -= 65521u;
    }
    return (b << 16) | a;
}

/* ---- Minimal zlib deflate compressor (RFC 1951 fixed Huffman + LZ77) ---- */

typedef struct {
    buf_t *out;
    uint32_t bitbuf;
    int bitcnt;
} bw_t;

static void bw_put_bits(bw_t *bw, uint32_t val, int nbits) {
    bw->bitbuf |= (val << bw->bitcnt);
    bw->bitcnt += nbits;
    while (bw->bitcnt >= 8) {
        buf_put_u8(bw->out, (uint8_t)(bw->bitbuf & 0xFFu));
        bw->bitbuf >>= 8;
        bw->bitcnt -= 8;
    }
}

static void bw_put_huff(bw_t *bw, uint32_t code, int nbits) {
    uint32_t rev = 0;
    for (int i = 0; i < nbits; i++) {
        rev = (rev << 1) | ((code >> i) & 1u);
    }
    bw_put_bits(bw, rev, nbits);
}

static void bw_flush(bw_t *bw) {
    if (bw->bitcnt > 0) {
        buf_put_u8(bw->out, (uint8_t)(bw->bitbuf & 0xFFu));
        bw->bitbuf = 0;
        bw->bitcnt = 0;
    }
}

static void emit_litlen(bw_t *bw, int sym) {
    if (sym <= 143) {
        bw_put_huff(bw, (uint32_t)(0x30 + sym), 8);
    } else if (sym <= 255) {
        bw_put_huff(bw, (uint32_t)(0x190 + (sym - 144)), 9);
    } else if (sym <= 279) {
        bw_put_huff(bw, (uint32_t)(sym - 256), 7);
    } else {
        bw_put_huff(bw, (uint32_t)(0xC0 + (sym - 280)), 8);
    }
}

static void emit_match(bw_t *bw, int len, int dist) {
    static const int len_base[29] = {
        3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
        35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258
    };
    static const int len_extra[29] = {
        0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
        3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0
    };
    static const int dist_base[30] = {
        1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193,
        257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577
    };
    static const int dist_extra[30] = {
        0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6,
        7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13
    };

    int li = 0;
    for (int i = 28; i >= 0; i--) {
        if (len >= len_base[i]) { li = i; break; }
    }
    emit_litlen(bw, 257 + li);
    if (len_extra[li] > 0) bw_put_bits(bw, (uint32_t)(len - len_base[li]), len_extra[li]);

    int di = 0;
    for (int i = 29; i >= 0; i--) {
        if (dist >= dist_base[i]) { di = i; break; }
    }
    bw_put_huff(bw, (uint32_t)di, 5);
    if (dist_extra[di] > 0) bw_put_bits(bw, (uint32_t)(dist - dist_base[di]), dist_extra[di]);
}

#define Z_HASH_BITS 12
#define Z_HASH_SIZE (1 << Z_HASH_BITS)
#define Z_WINDOW    32768

static uint32_t hash3(const uint8_t *p) {
    uint32_t v = ((uint32_t)p[0] << 16) | ((uint32_t)p[1] << 8) | (uint32_t)p[2];
    return (v * 2654435761u) >> (32 - Z_HASH_BITS);
}

static int zlib_compress_fixed(const uint8_t *in, size_t n, buf_t *out) {
    int *head = (int *)malloc(sizeof(int) * Z_HASH_SIZE);
    int *prev = (int *)calloc((n > 0 ? n : 1), sizeof(int));
    if (!head || !prev) {
        free(head);
        free(prev);
        return -1;
    }
    for (int i = 0; i < Z_HASH_SIZE; i++) head[i] = -1;

    /* zlib header: CM=8, CINFO=7 (32K window), FLEVEL=0, FCHECK makes header % 31 == 0 */
    buf_put_u8(out, 0x78);
    buf_put_u8(out, 0x01);

    bw_t bw = { out, 0, 0 };
    bw_put_bits(&bw, 1u, 1); /* BFINAL = 1 */
    bw_put_bits(&bw, 1u, 2); /* BTYPE = 01 (fixed Huffman) */

    size_t pos = 0;
    while (pos < n) {
        int best_len = 0;
        int best_dist = 0;
        if (pos + 3 <= n) {
            uint32_t h = hash3(in + pos);
            int cur = head[h];
            int chain = 0;
            while (cur >= 0 && (pos - (size_t)cur) <= Z_WINDOW && chain < 32) {
                size_t max_l = n - pos;
                if (max_l > 258) max_l = 258;
                size_t ml = 0;
                while (ml < max_l && in[(size_t)cur + ml] == in[pos + ml]) ml++;
                if ((int)ml > best_len) {
                    best_len = (int)ml;
                    best_dist = (int)(pos - (size_t)cur);
                    if (best_len >= 258) break;
                }
                cur = prev[cur];
                chain++;
            }
            prev[pos] = head[h];
            head[h] = (int)pos;
        }

        if (best_len >= 3) {
            emit_match(&bw, best_len, best_dist);
            size_t end = pos + (size_t)best_len;
            for (size_t p = pos + 1; p < end && p + 3 <= n; p++) {
                uint32_t h = hash3(in + p);
                prev[p] = head[h];
                head[h] = (int)p;
            }
            pos = end;
        } else {
            emit_litlen(&bw, in[pos]);
            pos++;
        }
    }

    emit_litlen(&bw, 256); /* end of block */
    bw_flush(&bw);
    buf_put_be32(out, adler32_calc(in, n));

    free(head);
    free(prev);
    return out->oom ? -1 : 0;
}

/* ---- PNG chunk helper ---- */

static void png_write_chunk(buf_t *b, const char type[4], const uint8_t *data, size_t len) {
    buf_put_be32(b, (uint32_t)len);
    buf_put_bytes(b, type, 4);
    buf_put_bytes(b, data, len);
    uint32_t crc = crc32_update(0, (const uint8_t *)type, 4);
    if (len > 0) crc = crc32_update(crc, data, len);
    buf_put_be32(b, crc);
}

/* ---- Center-crop + area-average resize ---- */

static uint8_t *crop_resize_rgb(const uint8_t *src, int sw, int sh, int max_side, int *out_side) {
    int crop = sw < sh ? sw : sh;
    int ox = (sw - crop) / 2;
    int oy = (sh - crop) / 2;
    int dst_side = crop < max_side ? crop : max_side;
    if (dst_side < 1) dst_side = 1;

    uint8_t *dst = (uint8_t *)malloc((size_t)dst_side * (size_t)dst_side * 3u);
    if (!dst) return NULL;

    for (int y = 0; y < dst_side; y++) {
        int sy0 = oy + (y * crop) / dst_side;
        int sy1 = oy + ((y + 1) * crop) / dst_side;
        if (sy1 <= sy0) sy1 = sy0 + 1;
        if (sy1 > sh) sy1 = sh;
        for (int x = 0; x < dst_side; x++) {
            int sx0 = ox + (x * crop) / dst_side;
            int sx1 = ox + ((x + 1) * crop) / dst_side;
            if (sx1 <= sx0) sx1 = sx0 + 1;
            if (sx1 > sw) sx1 = sw;
            uint32_t r = 0, g = 0, b = 0, cnt = 0;
            for (int sy = sy0; sy < sy1; sy++) {
                const uint8_t *row = src + ((size_t)sy * (size_t)sw + (size_t)sx0) * 3u;
                for (int sx = sx0; sx < sx1; sx++, row += 3) {
                    r += row[0];
                    g += row[1];
                    b += row[2];
                    cnt++;
                }
            }
            uint8_t *dp = dst + ((size_t)y * (size_t)dst_side + (size_t)x) * 3u;
            dp[0] = (uint8_t)((r + cnt / 2u) / cnt);
            dp[1] = (uint8_t)((g + cnt / 2u) / cnt);
            dp[2] = (uint8_t)((b + cnt / 2u) / cnt);
        }
    }
    *out_side = dst_side;
    return dst;
}

/* ---- Median-cut palette quantizer (histogram split, no qsort_r needed) ---- */

typedef struct {
    int start;
    int count;
    int rmin, rmax;
    int gmin, gmax;
    int bmin, bmax;
    int max_span;
    int axis; /* 0=R, 1=G, 2=B */
} mbox_t;

static void box_update(mbox_t *box, const uint8_t *rgb, const int *idx) {
    int rmin = 255, rmax = 0, gmin = 255, gmax = 0, bmin = 255, bmax = 0;
    for (int i = 0; i < box->count; i++) {
        const uint8_t *p = rgb + (size_t)idx[box->start + i] * 3u;
        if (p[0] < rmin) rmin = p[0];
        if (p[0] > rmax) rmax = p[0];
        if (p[1] < gmin) gmin = p[1];
        if (p[1] > gmax) gmax = p[1];
        if (p[2] < bmin) bmin = p[2];
        if (p[2] > bmax) bmax = p[2];
    }
    box->rmin = rmin; box->rmax = rmax;
    box->gmin = gmin; box->gmax = gmax;
    box->bmin = bmin; box->bmax = bmax;
    int rs = rmax - rmin, gs = gmax - gmin, bs = bmax - bmin;
    if (rs >= gs && rs >= bs) { box->axis = 0; box->max_span = rs; }
    else if (gs >= bs) { box->axis = 1; box->max_span = gs; }
    else { box->axis = 2; box->max_span = bs; }
}

static int quantize_median_cut(const uint8_t *rgb, int npx, int max_colors,
                               uint8_t *pal_out, int *n_pal_out, uint8_t *idx_out) {
    int *order = (int *)malloc((size_t)npx * sizeof(int));
    int *tmp = (int *)malloc((size_t)npx * sizeof(int));
    mbox_t *boxes = (mbox_t *)calloc((size_t)max_colors, sizeof(mbox_t));
    if (!order || !tmp || !boxes) {
        free(order); free(tmp); free(boxes);
        return -1;
    }
    for (int i = 0; i < npx; i++) order[i] = i;
    boxes[0].start = 0;
    boxes[0].count = npx;
    box_update(&boxes[0], rgb, order);
    int nboxes = 1;

    while (nboxes < max_colors) {
        int best = -1;
        long best_score = -1;
        for (int i = 0; i < nboxes; i++) {
            if (boxes[i].count < 2 || boxes[i].max_span == 0) continue;
            long score = (long)boxes[i].max_span * (long)boxes[i].count;
            if (score > best_score) {
                best_score = score;
                best = i;
            }
        }
        if (best < 0) break;

        mbox_t *b = &boxes[best];
        int axis = b->axis;
        int hist[256] = {0};
        for (int i = 0; i < b->count; i++) {
            hist[rgb[(size_t)order[b->start + i] * 3u + (size_t)axis]]++;
        }
        /* Counting-sort order[b->start .. b->start + b->count) along axis. */
        int offs[256];
        int sum = 0;
        for (int v = 0; v < 256; v++) {
            offs[v] = sum;
            sum += hist[v];
        }
        for (int i = 0; i < b->count; i++) {
            int pi = order[b->start + i];
            int val = rgb[(size_t)pi * 3u + (size_t)axis];
            tmp[offs[val]++] = pi;
        }
        memcpy(order + b->start, tmp, (size_t)b->count * sizeof(int));

        /* Find median split keeping both halves non-empty and separated by value when possible. */
        int half = b->count / 2;
        int split = half;
        int val_at = rgb[(size_t)order[b->start + split - 1] * 3u + (size_t)axis];
        int right = split;
        while (right < b->count && rgb[(size_t)order[b->start + right] * 3u + (size_t)axis] == val_at) right++;
        if (right < b->count) split = right;

        mbox_t *nb = &boxes[nboxes++];
        nb->start = b->start + split;
        nb->count = b->count - split;
        b->count = split;
        box_update(b, rgb, order);
        box_update(nb, rgb, order);
    }

    for (int i = 0; i < nboxes; i++) {
        uint64_t r = 0, g = 0, b = 0;
        for (int j = 0; j < boxes[i].count; j++) {
            const uint8_t *p = rgb + (size_t)order[boxes[i].start + j] * 3u;
            r += p[0]; g += p[1]; b += p[2];
        }
        uint64_t cnt = (uint64_t)boxes[i].count;
        pal_out[i * 3 + 0] = (uint8_t)((r + cnt / 2u) / cnt);
        pal_out[i * 3 + 1] = (uint8_t)((g + cnt / 2u) / cnt);
        pal_out[i * 3 + 2] = (uint8_t)((b + cnt / 2u) / cnt);
    }

    for (int i = 0; i < npx; i++) {
        const uint8_t *p = rgb + (size_t)i * 3u;
        int best_c = 0;
        int best_d = INT_MAX;
        for (int c = 0; c < nboxes; c++) {
            int dr = (int)p[0] - (int)pal_out[c * 3 + 0];
            int dg = (int)p[1] - (int)pal_out[c * 3 + 1];
            int db = (int)p[2] - (int)pal_out[c * 3 + 2];
            int d = dr * dr + dg * dg + db * db;
            if (d < best_d) {
                best_d = d;
                best_c = c;
                if (d == 0) break;
            }
        }
        idx_out[i] = (uint8_t)best_c;
    }

    *n_pal_out = nboxes;
    free(order); free(tmp); free(boxes);
    return 0;
}

static int encode_indexed_png(const uint8_t *idx, int side, const uint8_t *pal, int n_pal,
                              uint8_t **out_png, size_t *out_len) {
    int bit_depth = (n_pal <= 16) ? 4 : 8;
    size_t row_bytes = (bit_depth == 4) ? (size_t)((side + 1) / 2) : (size_t)side;
    size_t raw_sz = (size_t)side * (1u + row_bytes);

    uint8_t *raw = (uint8_t *)malloc(raw_sz);
    uint8_t *row_none = (uint8_t *)malloc(row_bytes);
    uint8_t *row_sub = (uint8_t *)malloc(row_bytes);
    if (!raw || !row_none || !row_sub) {
        free(raw); free(row_none); free(row_sub);
        return -1;
    }

    for (int y = 0; y < side; y++) {
        const uint8_t *src = idx + (size_t)y * (size_t)side;
        if (bit_depth == 4) {
            for (size_t x = 0; x < row_bytes; x++) {
                uint8_t hi = (uint8_t)(src[x * 2] & 0x0Fu);
                uint8_t lo = (x * 2 + 1 < (size_t)side) ? (uint8_t)(src[x * 2 + 1] & 0x0Fu) : 0u;
                row_none[x] = (uint8_t)((hi << 4) | lo);
            }
        } else {
            memcpy(row_none, src, row_bytes);
        }
        int sum_none = 0, sum_sub = 0;
        for (size_t x = 0; x < row_bytes; x++) {
            uint8_t left = (x > 0) ? row_none[x - 1] : 0u;
            row_sub[x] = (uint8_t)(row_none[x] - left);
            int vn = (int8_t)row_none[x];
            int vs = (int8_t)row_sub[x];
            sum_none += (vn < 0 ? -vn : vn);
            sum_sub += (vs < 0 ? -vs : vs);
        }
        uint8_t *dst = raw + (size_t)y * (1u + row_bytes);
        if (sum_sub < sum_none) {
            dst[0] = 1; /* Sub */
            memcpy(dst + 1, row_sub, row_bytes);
        } else {
            dst[0] = 0; /* None */
            memcpy(dst + 1, row_none, row_bytes);
        }
    }
    free(row_none);
    free(row_sub);

    buf_t idat = {0};
    if (zlib_compress_fixed(raw, raw_sz, &idat) != 0) {
        free(raw);
        free(idat.data);
        return -1;
    }
    free(raw);

    static const uint8_t sig[8] = { 137, 80, 78, 71, 13, 10, 26, 10 };
    buf_t png = {0};
    buf_put_bytes(&png, sig, 8);

    uint8_t ihdr[13] = {
        (uint8_t)((side >> 24) & 0xFF), (uint8_t)((side >> 16) & 0xFF),
        (uint8_t)((side >> 8) & 0xFF), (uint8_t)(side & 0xFF),
        (uint8_t)((side >> 24) & 0xFF), (uint8_t)((side >> 16) & 0xFF),
        (uint8_t)((side >> 8) & 0xFF), (uint8_t)(side & 0xFF),
        (uint8_t)bit_depth,
        3, /* color type: indexed-color */
        0, /* compression: deflate */
        0, /* filter: adaptive */
        0  /* interlace: none */
    };
    png_write_chunk(&png, "IHDR", ihdr, 13);
    png_write_chunk(&png, "PLTE", pal, (size_t)n_pal * 3u);
    png_write_chunk(&png, "IDAT", idat.data, idat.len);
    png_write_chunk(&png, "IEND", NULL, 0);
    free(idat.data);

    if (png.oom) {
        free(png.data);
        return -1;
    }
    *out_png = png.data;
    *out_len = png.len;
    return 0;
}

int cover_png_encode_colors(const uint8_t *rgb, int w, int h, int max_side, int max_colors,
                            uint8_t **out_png, size_t *out_len) {
    if (!rgb || w <= 0 || h <= 0 || max_side <= 0 || max_colors < 2 || max_colors > 64 ||
        !out_png || !out_len) {
        return -1;
    }
    *out_png = NULL;
    *out_len = 0;

    int side = 0;
    uint8_t *sq = crop_resize_rgb(rgb, w, h, max_side, &side);
    if (!sq) return -1;

    int npx = side * side;
    uint8_t pal[64 * 3];
    uint8_t *idx = (uint8_t *)malloc((size_t)npx);
    if (!idx) { free(sq); return -1; }

    int n_pal = 0;
    int rc = quantize_median_cut(sq, npx, max_colors, pal, &n_pal, idx);
    free(sq);
    if (rc == 0) {
        rc = encode_indexed_png(idx, side, pal, n_pal, out_png, out_len);
    }
    free(idx);
    return rc;
}

int cover_png_encode(const uint8_t *rgb, int w, int h, int max_side, size_t max_bytes,
                     uint8_t **out_png, size_t *out_len, int *out_colors) {
    static const int steps[3] = { 64, 32, 16 };
    if (!rgb || w <= 0 || h <= 0 || !out_png || !out_len) return -1;
    if (max_side <= 0) max_side = COVER_PNG_DEFAULT_MAX_SIDE;
    if (max_bytes == 0) max_bytes = COVER_PNG_DEFAULT_MAX_BYTES;

    *out_png = NULL;
    *out_len = 0;
    if (out_colors) *out_colors = 0;

    for (int i = 0; i < 3; i++) {
        uint8_t *png = NULL;
        size_t len = 0;
        if (cover_png_encode_colors(rgb, w, h, max_side, steps[i], &png, &len) != 0) return -1;
        if (len <= max_bytes) {
            *out_png = png;
            *out_len = len;
            if (out_colors) *out_colors = steps[i];
            return 0;
        }
        free(png);
    }
    return -1;
}

void cover_png_hash16(const uint8_t *png, size_t len, char out_hex[COVER_PNG_HASH_HEX_LEN + 1]) {
    static const char hex[] = "0123456789abcdef";
    uint8_t d[32];
    sha256_ctx_t ctx;
    sha256_init(&ctx);
    if (png && len > 0) sha256_update(&ctx, png, len);
    sha256_final(d, &ctx);
    for (int i = 0; i < 8; i++) {
        out_hex[i * 2] = hex[(d[i] >> 4) & 0x0Fu];
        out_hex[i * 2 + 1] = hex[d[i] & 0x0Fu];
    }
    out_hex[16] = '\0';
}
