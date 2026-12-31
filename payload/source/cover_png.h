#ifndef HARMONY_COVER_PNG_H
#define HARMONY_COVER_PNG_H

/*
 * Album-cover resize, median-cut palette quantization, and palette PNG encoder
 * (docs/NOW_PLAYING_DESIGN.md section 6).
 *
 * Used by the short-lived hub_cover helper binary, not hub_daemon, so decoding
 * and quantization memory is released as soon as the helper exits.
 */

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define COVER_PNG_DEFAULT_MAX_SIDE  120
#define COVER_PNG_DEFAULT_MAX_BYTES 8192
#define COVER_PNG_MAX_INPUT_DIM     1024
#define COVER_PNG_MAX_INPUT_BYTES   (512 * 1024)
#define COVER_PNG_HASH_HEX_LEN      16

/*
 * Center-crop rgb (w x h, 3 bytes/pixel RGB) to a square, resize to at most
 * max_side x max_side, and encode as an indexed-color PNG trying 64, then 32,
 * then 16 palette entries until the output is at most max_bytes.
 *
 * On success returns 0, stores a heap-allocated PNG in *out_png (caller frees),
 * its length in *out_len, and the chosen palette cap in *out_colors (64/32/16).
 * Returns -1 on invalid input, allocation failure, or if even 16 colors exceeds
 * max_bytes.
 */
int cover_png_encode(const uint8_t *rgb, int w, int h, int max_side, size_t max_bytes,
                     uint8_t **out_png, size_t *out_len, int *out_colors);

/* Same as cover_png_encode(), but encodes with a single requested palette size
 * (2..64) without falling back or enforcing a byte cap. */
int cover_png_encode_colors(const uint8_t *rgb, int w, int h, int max_side, int max_colors,
                            uint8_t **out_png, size_t *out_len);

/* First 8 bytes of SHA-256(png, len) formatted as 16 lowercase hex chars. */
void cover_png_hash16(const uint8_t *png, size_t len, char out_hex[COVER_PNG_HASH_HEX_LEN + 1]);

#ifdef __cplusplus
}
#endif

#endif /* HARMONY_COVER_PNG_H */
