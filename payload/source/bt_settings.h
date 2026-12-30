#ifndef HARMONY_BT_SETTINGS_H
#define HARMONY_BT_SETTINGS_H

/*
 * Hub-wide Classic Bluetooth settings (/data/harmony/bt_settings.json), shared across all
 * hub_btstack adapter instances and hub_daemon (docs/API.md 6.11).
 *
 * Header-only so hub_daemon, hub_btstack and host tests share the exact same format, defaults,
 * atomic write path and link policy computation without extra build-list entries.
 */

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "atomic_file.h"
#include "cJSON.h"

#ifdef __cplusplus
extern "C" {
#endif

#ifndef BT_SETTINGS_FILE
#define BT_SETTINGS_FILE "/data/harmony/bt_settings.json"
#endif

#define BT_SETTINGS_FILE_MAX 4096

/* Matches Bluetooth Core Spec / BTstack LM_LINK_POLICY_ENABLE_* bits (bluetooth.h). */
#define BT_LINK_POLICY_ROLE_SWITCH 0x0001u
#define BT_LINK_POLICY_SNIFF_MODE  0x0004u

typedef struct {
    bool disable_sniff;
} bt_settings_t;

static inline void bt_settings_defaults(bt_settings_t *out) {
    if (!out) return;
    out->disable_sniff = false;
}

static inline uint16_t bt_settings_link_policy(const bt_settings_t *s) {
    if (s && s->disable_sniff) return (uint16_t)BT_LINK_POLICY_ROLE_SWITCH;
    return (uint16_t)(BT_LINK_POLICY_ROLE_SWITCH | BT_LINK_POLICY_SNIFF_MODE);
}

/* The settings of a parsed file, defaults for fields it leaves out. 0, or -1 when it is not an
 * object or a field has the wrong type (defaults applied). */
static inline int bt_settings_from_json(const cJSON *root, bt_settings_t *out) {
    bt_settings_defaults(out);
    if (!cJSON_IsObject(root)) return -1;
    const cJSON *ds = cJSON_GetObjectItemCaseSensitive(root, "disable_sniff");
    if (!ds) return 0;
    if (!cJSON_IsBool(ds)) return -1;
    out->disable_sniff = cJSON_IsTrue(ds);
    return 0;
}

/* The text of the file */
static inline const char *bt_settings_text(const bt_settings_t *s) {
    return s->disable_sniff ? "{\"disable_sniff\": true}\n" : "{\"disable_sniff\": false}\n";
}

/*
 * Loads bt_settings.json into *out (initialized to defaults first).
 * Returns:
 *   0  file read and parsed (missing optional fields keep defaults)
 *   1  file does not exist (defaults applied)
 *  -1  file unreadable, too large, or invalid JSON/schema (defaults applied)
 */
static inline int bt_settings_load(const char *path, bt_settings_t *out) {
    bt_settings_defaults(out);
    if (!path || !out) return -1;

    FILE *f = fopen(path, "r");
    if (!f) return errno == ENOENT ? 1 : -1;

    char buf[BT_SETTINGS_FILE_MAX + 1];
    size_t n = fread(buf, 1, BT_SETTINGS_FILE_MAX, f);
    int err = ferror(f);
    int eof = feof(f);
    fclose(f);
    if (err || (!eof && n == BT_SETTINGS_FILE_MAX)) return -1;
    buf[n] = '\0';

    cJSON *root = cJSON_Parse(buf);
    int rc = bt_settings_from_json(root, out);
    cJSON_Delete(root);
    return rc;
}

/* Atomically saves *in as {"disable_sniff": true|false}\n. Returns 0 on success, -1 on error. */
static inline int bt_settings_save(const char *path, const bt_settings_t *in) {
    if (!path || !in) return -1;
    const char *text = bt_settings_text(in);
    return atomic_file_write(path, text, strlen(text));
}

#ifdef __cplusplus
}
#endif

#endif /* HARMONY_BT_SETTINGS_H */
