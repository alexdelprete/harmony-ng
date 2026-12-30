#ifndef RF_LABEL_H
#define RF_LABEL_H
#include "harmony_limits.h"
#include <stddef.h>
#include <string.h>
/* Copy complete UTF-8 sequences only. Inputs originate from JSON UTF-8 strings. */
static inline void rf_label_copy(char *dst, size_t size, const char *src) {
    if (!size) return;
    size_t n = strlen(src), take = n < size - 1 ? n : size - 1;
    if (take < n) {
        while (take && ((unsigned char)src[take] & 0xc0) == 0x80)
            --take;
    }
    memcpy(dst, src, take);
    dst[take] = 0;
}
#endif
