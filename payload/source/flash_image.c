#include "flash_image.h"

#include <mtd/mtd-user.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define UIMAGE_MAGIC 0x27051956u
#define UIMAGE_HDR 64u

uint32_t flash_crc32(uint32_t crc, const uint8_t *p, size_t len) {
    crc = ~crc;
    while (len--) {
        crc ^= *p++;
        for (int k = 0; k < 8; k++)
            crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
    }
    return ~crc;
}

static uint32_t be32(const uint8_t *p) {
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

struct buf_read_ctx {
    const uint8_t *img;
    size_t len;
};

static long buf_read_at(void *ctx, void *buf, uint32_t len, uint32_t off) {
    const struct buf_read_ctx *b = (const struct buf_read_ctx *)ctx;
    if (off >= b->len) return 0;
    size_t avail = b->len - off;
    size_t take = len < avail ? len : avail;
    memcpy(buf, b->img + off, take);
    return (long)take;
}

int uimage_check_stream(flash_read_fn read_fn, void *ctx, size_t len, char *err, size_t errlen) {
    uint8_t hdr[UIMAGE_HDR];
    if (len < UIMAGE_HDR || read_fn(ctx, hdr, UIMAGE_HDR, 0) != (long)UIMAGE_HDR ||
        be32(hdr) != UIMAGE_MAGIC) {
        snprintf(err, errlen, "not a uImage");
        return -1;
    }
    uint8_t hzero[UIMAGE_HDR];
    memcpy(hzero, hdr, UIMAGE_HDR);
    memset(hzero + 4, 0, 4);  /* the header CRC is computed with its own field zeroed */
    if (flash_crc32(0, hzero, UIMAGE_HDR) != be32(hdr + 4)) {
        snprintf(err, errlen, "uImage header CRC mismatch");
        return -1;
    }
    uint32_t size = be32(hdr + 12);
    if (size > len - UIMAGE_HDR) {
        snprintf(err, errlen, "uImage is cut: header says %u data bytes, file has %u",
                 (unsigned)size, (unsigned)(len - UIMAGE_HDR));
        return -1;
    }
    uint8_t chunk[4096];
    uint32_t crc = 0, off = UIMAGE_HDR, rem = size;
    while (rem > 0) {
        uint32_t take = rem < sizeof(chunk) ? rem : (uint32_t)sizeof(chunk);
        if (read_fn(ctx, chunk, take, off) != (long)take) {
            snprintf(err, errlen, "uImage read failed at 0x%x", (unsigned)off);
            return -1;
        }
        crc = flash_crc32(crc, chunk, take);
        off += take;
        rem -= take;
    }
    if (crc != be32(hdr + 24)) {
        snprintf(err, errlen, "uImage data CRC mismatch");
        return -1;
    }
    return 0;
}

int uimage_check(const uint8_t *img, size_t len, char *err, size_t errlen) {
    struct buf_read_ctx ctx = { img, len };
    return uimage_check_stream(buf_read_at, &ctx, len, err, errlen);
}

static uint32_t le32(const uint8_t *p) {
    return (uint32_t)p[3] << 24 | (uint32_t)p[2] << 16 | (uint32_t)p[1] << 8 | p[0];
}

int squashfs_check_stream(flash_read_fn read_fn, void *ctx, size_t len, int comp, char *err, size_t errlen) {
    uint8_t sb[96];
    if (len < sizeof(sb) || read_fn(ctx, sb, sizeof(sb), 0) != (long)sizeof(sb) ||
        memcmp(sb, "hsqs", 4) != 0) {
        snprintf(err, errlen, "not a squashfs image");
        return -1;
    }
    unsigned int c = sb[20] | sb[21] << 8;
    unsigned int major = sb[28] | sb[29] << 8;
    if (major != 4) {
        snprintf(err, errlen, "squashfs version %u, not 4", major);
        return -1;
    }
    if (c != (unsigned int)comp) {
        snprintf(err, errlen, "squashfs compression %u, not %d", c, comp);
        return -1;
    }
    /* bytes_used, 64-bit little endian at 40: the image must not be cut */
    if (le32(sb + 44) != 0 || le32(sb + 40) > len) {
        snprintf(err, errlen, "squashfs is cut: %u bytes used, file has %u", le32(sb + 40),
                 (unsigned)len);
        return -1;
    }
    /* all of it once: the write reads it again block by block, after block 0 is erased, and a
     * file that cannot be read must be found before that */
    uint8_t chunk[4096];
    for (size_t off = 0; off < len; ) {
        uint32_t take = len - off < sizeof(chunk) ? (uint32_t)(len - off) : (uint32_t)sizeof(chunk);
        if (read_fn(ctx, chunk, take, (uint32_t)off) != (long)take) {
            snprintf(err, errlen, "squashfs read failed at 0x%x", (unsigned)off);
            return -1;
        }
        off += take;
    }
    return 0;
}

int squashfs_check(const uint8_t *img, size_t len, int comp, char *err, size_t errlen) {
    struct buf_read_ctx ctx = { img, len };
    return squashfs_check_stream(buf_read_at, &ctx, len, comp, err, errlen);
}

static int mtd_erase(int fd, uint32_t off, uint32_t len) {
    struct erase_info_user ei = { .start = off, .length = len };
    return ioctl(fd, MEMERASE, &ei);
}

static long mtd_pread(int fd, void *buf, uint32_t len, uint32_t off) {
    return pread(fd, buf, len, off);
}

static long mtd_pwrite(int fd, const void *buf, uint32_t len, uint32_t off) {
    return pwrite(fd, buf, len, off);
}

const struct flash_ops flash_mtd_ops = { mtd_erase, mtd_pread, mtd_pwrite };

/* one erase block: content wanted at (part, off) */
static int write_block(const struct flash_part *part, const struct flash_ops *ops, uint32_t off,
                       const uint8_t *want, uint8_t *buf, int pre_erased, int *written, int *touched,
                       char *err, size_t errlen) {
    uint32_t bs = part->erasesize;
    if (ops->pread(part->fd, buf, bs, off) != (long)bs) {
        snprintf(err, errlen, "read failed at 0x%x", (unsigned)off);
        return -1;
    }
    if (memcmp(buf, want, bs) == 0)
        return 0;
    /* block 0, erased by this very call (flash_write_image): not again. Any other block that
     * reads blank is erased anyway: a cut erase can read 0xFF and still be partly erased */
    size_t i = 0;
    if (pre_erased)
        while (i < bs && buf[i] == 0xFF) i++;
    *touched = 1;
    if ((!pre_erased || i < bs) && ops->erase(part->fd, off, bs) != 0) {
        snprintf(err, errlen, "erase failed at 0x%x", (unsigned)off);
        return -1;
    }
    if (ops->pwrite(part->fd, want, bs, off) != (long)bs) {
        snprintf(err, errlen, "write failed at 0x%x", (unsigned)off);
        return -1;
    }
    if (ops->pread(part->fd, buf, bs, off) != (long)bs || memcmp(buf, want, bs) != 0) {
        snprintf(err, errlen, "verify failed at 0x%x", (unsigned)off);
        return -1;
    }
    (*written)++;
    return 0;
}

int flash_exit_code(int rc) {
    return rc == 0 ? 0 : rc == -2 ? 3 : 1;
}

int flash_write_image_stream(const struct flash_part *parts, int nparts, const struct flash_ops *ops,
                             flash_read_fn read_fn, void *ctx, size_t len, int *written,
                             char *err, size_t errlen) {
    *written = 0;
    uint64_t total = 0;
    uint32_t bs = nparts > 0 ? parts[0].erasesize : 0;
    for (int i = 0; i < nparts; i++) {
        if (parts[i].erasesize != bs || bs == 0 || parts[i].size % bs) {
            snprintf(err, errlen, "partitions have different or odd erase sizes");
            return -2;   /* the checks before the first erase: nothing written */
        }
        total += parts[i].size;
    }
    if (nparts == 0 || len == 0 || len > total) {
        snprintf(err, errlen, "image (%u bytes) does not fit the partitions (%llu bytes)",
                 (unsigned)len, (unsigned long long)total);
        return -2;
    }

    uint8_t *want = malloc(bs), *buf = malloc(bs);
    if (!want || !buf) {
        free(want);
        free(buf);
        snprintf(err, errlen, "out of memory");
        return -2;
    }
    int rc = 0, b0_erased = 0, touched = 0;
    size_t nblocks = (len + bs - 1) / bs;
    /* Block 0 (the uImage header, the squashfs superblock) is erased first when it changes and
     * written last: a write cut short leaves no header and no magic, so U-Boot does not boot a
     * kernel of two versions and init does not mount a root of two (it boots the fallback and
     * retries the staged image), instead of the old header over partly new blocks. */
    if (nblocks > 1) {
        size_t n0 = len < bs ? len : bs;
        if (read_fn(ctx, want, (uint32_t)n0, 0) != (long)n0) {
            snprintf(err, errlen, "image read failed at 0x0");
            rc = -1;
        } else {
            memset(want + n0, 0xFF, bs - n0);
            if (ops->pread(parts[0].fd, buf, bs, 0) != (long)bs) {
                snprintf(err, errlen, "read failed at 0x0");
                rc = -1;
            } else if (memcmp(buf, want, bs) != 0) {
                touched = 1;
                if (ops->erase(parts[0].fd, 0, bs) != 0) {
                    snprintf(err, errlen, "erase failed at 0x0");
                    rc = -1;
                } else {
                    b0_erased = 1;
                }
            }
        }
    }
    for (size_t step = 1; step <= nblocks && rc == 0; step++) {
        size_t b = step % nblocks;
        size_t pos = b * bs;
        size_t n = len - pos < bs ? len - pos : bs;
        if (read_fn(ctx, want, (uint32_t)n, (uint32_t)pos) != (long)n) {
            snprintf(err, errlen, "image read failed at 0x%x", (unsigned)pos);
            rc = -1;
            break;
        }
        memset(want + n, 0xFF, bs - n);  /* the tail of the last block stays erased */
        int p = 0;
        uint64_t start = 0;
        while (pos >= start + parts[p].size) {
            start += parts[p].size;
            p++;
        }
        rc = write_block(&parts[p], ops, (uint32_t)(pos - start), want, buf, b == 0 && b0_erased, written,
                         &touched, err, errlen);
    }
    free(want);
    free(buf);
    return rc == 0 ? 0 : touched ? -1 : -2;
}

int flash_write_image(const struct flash_part *parts, int nparts, const struct flash_ops *ops,
                      const uint8_t *img, size_t len, int *written, char *err, size_t errlen) {
    struct buf_read_ctx ctx = { img, len };
    return flash_write_image_stream(parts, nparts, ops, buf_read_at, &ctx, len, written, err, errlen);
}
