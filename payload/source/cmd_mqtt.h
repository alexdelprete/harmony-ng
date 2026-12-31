#ifndef CMD_MQTT_H
#define CMD_MQTT_H

/*
 * Per-command arbitrary MQTT options (docs/API.md 3.5, 3.8, 8.1) and device-plugin IPC
 * mqtt_publish options (docs/PLUGINS.md).
 *
 * All fields on a command object are optional and default to the legacy pulse behaviour:
 *   mqttTopic:      topic template override (1..255 B, no control chars, no '+' or '#');
 *                   null or "" clears it back to the device's mqttTopic.
 *   mqttPayload:    payload template (0..2048 B, allows \t \r \n); "" is a valid zero-byte
 *                   payload; null clears it back to the default ("1" in pulse, "" in publish).
 *   mqttMode:       "publish" | "pulse"; absent/null means auto ("publish" when mqttPayload is
 *                   present, else "pulse").
 *   mqttOffPayload: release payload for pulse mode (0..2048 B, allows \t \r \n); "" is valid;
 *                   null clears it back to "0".
 *   mqttPulseMs:    pulse duration in ms (1..60000); null or 0 clears it back to the device's
 *                   mqttPulseMs (default 1000).
 *   mqttQos:        0 or 1 (matches mqtt_client.c); null clears it back to 0.
 *   mqttRetain:     boolean; null clears it back to false.
 */

#include "cJSON.h"
#include "json_number.h"
#include <stdio.h>
#include <string.h>
#include <strings.h>

#define CMD_MQTT_TOPIC_MAX     255
#define CMD_MQTT_PAYLOAD_MAX   2048
#define CMD_MQTT_PULSE_MIN_MS  1
#define CMD_MQTT_PULSE_MAX_MS  60000

enum {
    CMD_MQTT_MODE_AUTO    = 0,
    CMD_MQTT_MODE_PUBLISH = 1,
    CMD_MQTT_MODE_PULSE   = 2
};

typedef struct {
    const char *topic;       /* NULL -> device mqttTopic -> default template */
    const char *payload;     /* NULL -> default ("1" pulse, "" publish) */
    const char *off_payload; /* NULL -> "0" (pulse mode) */
    int mode;                /* CMD_MQTT_MODE_* */
    int pulse_ms;            /* <= 0 -> device mqttPulseMs -> 1000 */
    int qos;                 /* 0 or 1 */
    int retain;              /* 0 or 1 */
    int expand;              /* 1: expand {base_topic}/{device}/{command}; 0: literal (IPC) */
} cmd_mqtt_opts_t;

static inline int cmd_mqtt_mode_from_name(const char *s) {
    if (!s || !s[0]) return -1;
    if (strcasecmp(s, "publish") == 0) return CMD_MQTT_MODE_PUBLISH;
    if (strcasecmp(s, "pulse") == 0) return CMD_MQTT_MODE_PULSE;
    return -1;
}

static inline const char *cmd_mqtt_mode_name(int mode) {
    if (mode == CMD_MQTT_MODE_PUBLISH) return "publish";
    if (mode == CMD_MQTT_MODE_PULSE) return "pulse";
    return "";
}

static inline int cmd_mqtt_topic_str_ok(const char *s) {
    if (!s || !s[0]) return 0;
    size_t n = 0;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++, n++) {
        if (n >= CMD_MQTT_TOPIC_MAX) return 0;
        if (*p < 0x20 || *p == 0x7f) return 0;
        if (*p == '+' || *p == '#') return 0;
    }
    return n >= 1 && n <= CMD_MQTT_TOPIC_MAX;
}

static inline int cmd_mqtt_payload_str_ok(const char *s) {
    if (!s) return 0;
    size_t n = 0;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++, n++) {
        if (n >= CMD_MQTT_PAYLOAD_MAX) return 0;
        if (*p == 0x7f) return 0;
        if (*p < 0x20 && *p != '\t' && *p != '\n' && *p != '\r') return 0;
    }
    return n <= CMD_MQTT_PAYLOAD_MAX;
}

static inline int cmd_mqtt_topic_ok(const cJSON *j) {
    return cJSON_IsString(j) && cmd_mqtt_topic_str_ok(j->valuestring);
}

static inline int cmd_mqtt_payload_ok(const cJSON *j) {
    return cJSON_IsString(j) && cmd_mqtt_payload_str_ok(j->valuestring);
}

static inline int cmd_mqtt_qos_ok(const cJSON *j, int *out) {
    if (!cJSON_IsNumber(j)) return 0;
    double d = j->valuedouble;
    if (d != 0.0 && d != 1.0) return 0;
    if (out) *out = (int)d;
    return 1;
}

static inline int cmd_mqtt_pulse_ok(const cJSON *j, int *out) {
    if (!cJSON_IsNumber(j)) return 0;
    double d = j->valuedouble;
    if (d < (double)CMD_MQTT_PULSE_MIN_MS || d > (double)CMD_MQTT_PULSE_MAX_MS) return 0;
    int v = (int)d;
    if ((double)v != d) return 0;
    if (out) *out = v;
    return 1;
}

/* Validates any mqtt* fields present on a command/request/manifest object.
 * Returns 1 if valid (or none present), 0 with a message in err otherwise. */
static inline int cmd_mqtt_request_ok(const cJSON *src, char *err, size_t err_sz) {
    if (!src || !cJSON_IsObject(src)) return 1;
    const cJSON *jt = cJSON_GetObjectItemCaseSensitive(src, "mqttTopic");
    if (jt && !cJSON_IsNull(jt) && !(cJSON_IsString(jt) && jt->valuestring && !jt->valuestring[0])) {
        if (!cmd_mqtt_topic_ok(jt)) {
            if (err && err_sz)
                snprintf(err, err_sz, "mqttTopic must be 1..%d bytes without control characters or MQTT wildcards (+, #)", CMD_MQTT_TOPIC_MAX);
            return 0;
        }
    }
    static const char *const pkeys[2] = { "mqttPayload", "mqttOffPayload" };
    for (int i = 0; i < 2; i++) {
        const cJSON *jp = cJSON_GetObjectItemCaseSensitive(src, pkeys[i]);
        if (jp && !cJSON_IsNull(jp) && !cmd_mqtt_payload_ok(jp)) {
            if (err && err_sz)
                snprintf(err, err_sz, "%s must be a string up to %d bytes without control characters", pkeys[i], CMD_MQTT_PAYLOAD_MAX);
            return 0;
        }
    }
    const cJSON *jm = cJSON_GetObjectItemCaseSensitive(src, "mqttMode");
    if (jm && !cJSON_IsNull(jm) && !(cJSON_IsString(jm) && jm->valuestring && !jm->valuestring[0])) {
        if (!cJSON_IsString(jm) || cmd_mqtt_mode_from_name(jm->valuestring) < 0) {
            if (err && err_sz) snprintf(err, err_sz, "mqttMode must be publish or pulse");
            return 0;
        }
    }
    const cJSON *jpms = cJSON_GetObjectItemCaseSensitive(src, "mqttPulseMs");
    if (jpms && !cJSON_IsNull(jpms)) {
        int v = 0;
        if (cJSON_IsNumber(jpms) && jpms->valuedouble == 0) {
            /* 0 clears the per-command override back to the device setting */
        } else if (!cmd_mqtt_pulse_ok(jpms, &v)) {
            if (err && err_sz)
                snprintf(err, err_sz, "mqttPulseMs must be an integer between %d and %d (or 0/null to clear)", CMD_MQTT_PULSE_MIN_MS, CMD_MQTT_PULSE_MAX_MS);
            return 0;
        }
    }
    const cJSON *jq = cJSON_GetObjectItemCaseSensitive(src, "mqttQos");
    if (jq && !cJSON_IsNull(jq)) {
        if (!cmd_mqtt_qos_ok(jq, NULL)) {
            if (err && err_sz) snprintf(err, err_sz, "mqttQos must be 0 or 1");
            return 0;
        }
    }
    const cJSON *jr = cJSON_GetObjectItemCaseSensitive(src, "mqttRetain");
    if (jr && !cJSON_IsNull(jr) && !cJSON_IsBool(jr)) {
        if (err && err_sz) snprintf(err, err_sz, "mqttRetain must be a boolean");
        return 0;
    }
    return 1;
}

/* Copies valid mqtt* fields from src to dst; null (or "" for mqttTopic/mqttMode, 0 for
 * mqttPulseMs) removes the field from dst; missing fields leave dst untouched. */
static inline void cmd_mqtt_copy(cJSON *dst, const cJSON *src) {
    if (!dst || !src) return;
    const cJSON *jt = cJSON_GetObjectItemCaseSensitive(src, "mqttTopic");
    if (jt) {
        if (cJSON_IsNull(jt) || (cJSON_IsString(jt) && jt->valuestring && !jt->valuestring[0])) {
            cJSON_DeleteItemFromObjectCaseSensitive(dst, "mqttTopic");
        } else if (cmd_mqtt_topic_ok(jt)) {
            cJSON_DeleteItemFromObjectCaseSensitive(dst, "mqttTopic");
            cJSON_AddStringToObject(dst, "mqttTopic", jt->valuestring);
        }
    }
    static const char *const pkeys[2] = { "mqttPayload", "mqttOffPayload" };
    for (int i = 0; i < 2; i++) {
        const cJSON *jp = cJSON_GetObjectItemCaseSensitive(src, pkeys[i]);
        if (!jp) continue;
        if (cJSON_IsNull(jp)) {
            cJSON_DeleteItemFromObjectCaseSensitive(dst, pkeys[i]);
        } else if (cmd_mqtt_payload_ok(jp)) {
            cJSON_DeleteItemFromObjectCaseSensitive(dst, pkeys[i]);
            cJSON_AddStringToObject(dst, pkeys[i], jp->valuestring);
        }
    }
    const cJSON *jm = cJSON_GetObjectItemCaseSensitive(src, "mqttMode");
    if (jm) {
        if (cJSON_IsNull(jm) || (cJSON_IsString(jm) && jm->valuestring && !jm->valuestring[0])) {
            cJSON_DeleteItemFromObjectCaseSensitive(dst, "mqttMode");
        } else if (cJSON_IsString(jm)) {
            int mode = cmd_mqtt_mode_from_name(jm->valuestring);
            if (mode > 0) {
                cJSON_DeleteItemFromObjectCaseSensitive(dst, "mqttMode");
                cJSON_AddStringToObject(dst, "mqttMode", cmd_mqtt_mode_name(mode));
            }
        }
    }
    const cJSON *jpms = cJSON_GetObjectItemCaseSensitive(src, "mqttPulseMs");
    if (jpms) {
        int v = 0;
        if (cJSON_IsNull(jpms) || (cJSON_IsNumber(jpms) && jpms->valuedouble == 0)) {
            cJSON_DeleteItemFromObjectCaseSensitive(dst, "mqttPulseMs");
        } else if (cmd_mqtt_pulse_ok(jpms, &v)) {
            cJSON_DeleteItemFromObjectCaseSensitive(dst, "mqttPulseMs");
            cJSON_AddNumberToObject(dst, "mqttPulseMs", v);
        }
    }
    const cJSON *jq = cJSON_GetObjectItemCaseSensitive(src, "mqttQos");
    if (jq) {
        int v = 0;
        if (cJSON_IsNull(jq)) {
            cJSON_DeleteItemFromObjectCaseSensitive(dst, "mqttQos");
        } else if (cmd_mqtt_qos_ok(jq, &v)) {
            cJSON_DeleteItemFromObjectCaseSensitive(dst, "mqttQos");
            cJSON_AddNumberToObject(dst, "mqttQos", v);
        }
    }
    const cJSON *jr = cJSON_GetObjectItemCaseSensitive(src, "mqttRetain");
    if (jr) {
        if (cJSON_IsNull(jr)) {
            cJSON_DeleteItemFromObjectCaseSensitive(dst, "mqttRetain");
        } else if (cJSON_IsBool(jr)) {
            cJSON_DeleteItemFromObjectCaseSensitive(dst, "mqttRetain");
            cJSON_AddBoolToObject(dst, "mqttRetain", cJSON_IsTrue(jr) ? 1 : 0);
        }
    }
}

/* Reads cmd_mqtt_opts_t from a stored command object (expand = 1). */
static inline void cmd_mqtt_read_opts(const cJSON *cmd, cmd_mqtt_opts_t *out) {
    memset(out, 0, sizeof(*out));
    out->expand = 1;
    if (!cmd || !cJSON_IsObject(cmd)) return;
    const cJSON *jt = cJSON_GetObjectItemCaseSensitive(cmd, "mqttTopic");
    if (cmd_mqtt_topic_ok(jt)) out->topic = jt->valuestring;
    const cJSON *jp = cJSON_GetObjectItemCaseSensitive(cmd, "mqttPayload");
    if (cmd_mqtt_payload_ok(jp)) out->payload = jp->valuestring;
    const cJSON *joff = cJSON_GetObjectItemCaseSensitive(cmd, "mqttOffPayload");
    if (cmd_mqtt_payload_ok(joff)) out->off_payload = joff->valuestring;
    const cJSON *jm = cJSON_GetObjectItemCaseSensitive(cmd, "mqttMode");
    if (cJSON_IsString(jm)) {
        int m = cmd_mqtt_mode_from_name(jm->valuestring);
        if (m > 0) out->mode = m;
    }
    const cJSON *jpms = cJSON_GetObjectItemCaseSensitive(cmd, "mqttPulseMs");
    int pms = 0;
    if (cmd_mqtt_pulse_ok(jpms, &pms)) out->pulse_ms = pms;
    const cJSON *jq = cJSON_GetObjectItemCaseSensitive(cmd, "mqttQos");
    int qos = 0;
    if (cmd_mqtt_qos_ok(jq, &qos)) out->qos = qos;
    const cJSON *jr = cJSON_GetObjectItemCaseSensitive(cmd, "mqttRetain");
    if (cJSON_IsBool(jr)) out->retain = cJSON_IsTrue(jr) ? 1 : 0;
}

/* Preserves omitted mqtt* fields from stored commands during a full device-save replacement.
 * Matches by id first, else by (name, transport). */
static inline void cmd_mqtt_keep_stored(cJSON *cmds, const cJSON *stored) {
    static const char *const keys[] = {
        "mqttTopic", "mqttPayload", "mqttOffPayload", "mqttMode",
        "mqttPulseMs", "mqttQos", "mqttRetain"
    };
    cJSON *c = NULL;
    cJSON_ArrayForEach(c, (cJSON_IsArray(cmds) && cJSON_IsArray(stored) ? cmds : NULL)) {
        if (!cJSON_IsObject(c)) continue;
        const char *cid = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(c, "id"));
        const char *cn = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(c, "name"));
        const char *ct = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(c, "transport"));
        const cJSON *match = NULL;
        const cJSON *s = NULL;
        cJSON_ArrayForEach(s, stored) {
            const char *sid = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(s, "id"));
            if (cid && cid[0] && sid && strcmp(cid, sid) == 0) { match = s; break; }
        }
        if (!match && cn && cn[0]) {
            cJSON_ArrayForEach(s, stored) {
                const char *sn = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(s, "name"));
                const char *st = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(s, "transport"));
                if (!sn || strcasecmp(sn, cn) != 0) continue;
                if (ct && st && strcasecmp(ct, st) != 0) continue;
                match = s;
                break;
            }
        }
        if (!match) continue;
        for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
            if (cJSON_GetObjectItemCaseSensitive(c, keys[i])) continue;
            const cJSON *v = cJSON_GetObjectItemCaseSensitive(match, keys[i]);
            if (v) cJSON_AddItemToObject(c, keys[i], cJSON_Duplicate(v, 1));
        }
    }
}

#endif /* CMD_MQTT_H */
