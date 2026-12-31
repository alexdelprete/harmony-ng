/*
 * bt_hold_fields.h — per-device Bluetooth HID tap hold duration (docs/API.md 3.2):
 * btKeyHoldMs (10 to 1000 ms, default 40 ms). Shared by hub_daemon (device-save,
 * config sanitize) and hub_btstack (bt_identity.c) as static inline so each gets its own copy.
 */
#ifndef HUB_BT_HOLD_FIELDS_H
#define HUB_BT_HOLD_FIELDS_H

#include <ctype.h>
#include <stdint.h>
#include <string.h>

#include "cJSON.h"

#define HUB_BT_KEY_HOLD_MS_DEFAULT 40
#define HUB_BT_KEY_HOLD_MS_MIN     10
#define HUB_BT_KEY_HOLD_MS_MAX     1000

/* A btKeyHoldMs field: 1 and the value in [MIN, MAX], 0 when absent, null or "" (remove, default
 * applies), -1 when it cannot be used (wrong type, fraction, or out of range). */
static inline int hub_bt_key_hold_json(const cJSON *j, uint16_t *out) {
    if (!j || cJSON_IsNull(j)) return 0;
    if (cJSON_IsNumber(j)) {
        double d = j->valuedouble;
        if (!(d >= HUB_BT_KEY_HOLD_MS_MIN && d <= HUB_BT_KEY_HOLD_MS_MAX) || d != (double)(int)d) return -1;
        if (out) *out = (uint16_t)d;
        return 1;
    }
    if (cJSON_IsString(j)) {
        const char *s = j->valuestring;
        if (!s) return -1;
        while (*s == ' ' || *s == '\t') s++;
        const char *e = s + strlen(s);
        while (e > s && (e[-1] == ' ' || e[-1] == '\t')) e--;
        if (e == s) return 0;
        unsigned long v = 0;
        for (const char *p = s; p < e; p++) {
            if (!isdigit((unsigned char)*p)) return -1;
            v = v * 10u + (unsigned)(*p - '0');
            if (v > HUB_BT_KEY_HOLD_MS_MAX) return -1;
        }
        if (v < HUB_BT_KEY_HOLD_MS_MIN) return -1;
        if (out) *out = (uint16_t)v;
        return 1;
    }
    return -1;
}

#endif /* HUB_BT_HOLD_FIELDS_H */
