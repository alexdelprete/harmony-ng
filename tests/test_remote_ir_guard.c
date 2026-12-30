/*
 * Unit test for remote_ir.c guards (issue #1329):
 *   - bound_action() returns 0 when s_tables == NULL (no protocol table loaded yet).
 *   - Once tables and config are loaded, press returns RF_FLAG_IR_SENT, first release returns
 *     RF_FLAG_IR_SENT and clears s_last_key/s_last_toggle, and a second release returns 0.
 *   - Hold (value == 2) with PER_HOLD does not queue a repeat if s_tables is cleared to NULL.
 */
#define _GNU_SOURCE
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../payload/source/remote/remote_ir.c"

/* Minimal stubs for symbols remote_ir.c references */
volatile bool g_running = true;
volatile bool g_is_ota_updating = false;
volatile bool g_is_switching_activity = false;
uint8_t g_config_version = 5;
uint8_t g_remote_slot = 1;
ui_view_t g_current_view = 0;
char g_active_activity_id[32] = "100";

static int s_tx_avail = 1;
int remote_ir_tx_available(void) { return s_tx_avail; }
bool remote_ir_rx_available(void) { return false; }
int remote_ir_bits_make(const uint8_t *blob, size_t blob_len, remote_ir_bits_t *out) {
    (void)blob; (void)blob_len;
    memset(out, 0, sizeof(*out));
    return 0;
}
void remote_ir_bits_free(remote_ir_bits_t *b) { (void)b; }
int remote_ir_tx_press(const remote_ir_bits_t *b, int min_parts, volatile int *held) {
    (void)b; (void)min_parts; (void)held;
    return 0;
}
void remote_blob_register(const remote_blob_kind_t *kind) { (void)kind; }
int remote_blob_send(uint8_t kind, uint8_t fmt, const uint8_t *data, size_t len, uint8_t *status) {
    (void)kind; (void)fmt; (void)data; (void)len; (void)status;
    return -1;
}
bool remote_blob_streaming(void) { return false; }
int rf_send_frame(rf_frame_t *f) { (void)f; return 0; }
void remote_rf_set_power_mode(uint8_t mode) { (void)mode; }
uint64_t get_monotonic_ms(void) { return 1000; }

/* ir_tables / ir_encoder stubs */
int ir_tables_load(const uint8_t *blob, size_t len, ir_tables_t *out) {
    (void)blob; (void)len;
    memset(out, 0, sizeof(*out));
    return 0;
}
void ir_tables_free(ir_tables_t *t) { (void)t; }
const ir_tables_t *ir_encoder_set_tables(const ir_tables_t *t) { (void)t; return NULL; }
int ir_encode_harmony_keycode(const char *keycode, uint8_t min_repeats, uint8_t **out_buf, size_t *out_len) {
    (void)keycode; (void)min_repeats; (void)out_buf; (void)out_len;
    return -1;
}
int ir_encode_harmony_keycode_toggle(const char *keycode, uint8_t min_repeats, int toggle,
                                     uint8_t **out_buf, size_t *out_len) {
    (void)keycode; (void)min_repeats; (void)toggle; (void)out_buf; (void)out_len;
    return -1;
}
int ir_press_repeat_parts(const char *keycode, const uint8_t *blob, size_t blob_len, int dev_pmr) {
    (void)keycode; (void)blob; (void)blob_len; (void)dev_pmr;
    return 0;
}
void ir_free_encoded(uint8_t *buf) { free(buf); }
int ir_keycode_has_toggle(const char *keycode) { (void)keycode; return 0; }

static int s_failures;
#define CHECK(cond, ...) do { \
    bool ok_ = (cond); \
    if (!ok_) s_failures++; \
    printf(ok_ ? "  [ok] " : "  [FAIL] "); \
    printf(__VA_ARGS__); \
    printf("\n"); \
} while (0)

static uint8_t *make_cfg(uint8_t ver, uint8_t flags, size_t *out_len) {
    const char *dev = "1001";
    const char *kc = "G:TOSHIBA:1";
    const char *ctx = "100";
    size_t dl = strlen(dev), kl = strlen(kc), cl = strlen(ctx);
    size_t len = IR_RCFG_HDR_BYTES + (1 + dl) + (7 + kl) + (2 + cl) + 6;
    uint8_t *b = calloc(1, len);
    if (!b) return NULL;
    size_t p = 0;
    b[p++] = IR_RCFG_FORMAT;
    b[p++] = ver;
    b[p++] = 1; b[p++] = 0; /* 1 device */
    b[p++] = 1; b[p++] = 0; /* 1 code */
    b[p++] = 1; b[p++] = 0; /* 1 context */
    b[p++] = 1; b[p++] = 0; /* 1 binding */
    b[p++] = (uint8_t)dl; memcpy(b + p, dev, dl); p += dl;
    b[p++] = 0; b[p++] = 0; /* dev 0 */
    b[p++] = IR_RPMR_UNSET;
    b[p++] = 3;
    b[p++] = flags;
    b[p++] = (uint8_t)kl; b[p++] = (uint8_t)(kl >> 8);
    memcpy(b + p, kc, kl); p += kl;
    b[p++] = IR_RCTX_ACTIVITY;
    b[p++] = (uint8_t)cl; memcpy(b + p, ctx, cl); p += cl;
    b[p++] = IR_RBIND_KEY;
    b[p++] = 0; /* ctx 0 */
    b[p++] = 0xE9; b[p++] = 0x00; /* key 0x00E9 */
    b[p++] = 0; b[p++] = 0; /* code 0 */
    *out_len = p;
    return b;
}

int main(void) {
    mono_cond_init(&s_job_cv);
    size_t len = 0;
    uint8_t *cfg = make_cfg(5, IR_RCODE_PER_HOLD, &len);
    CHECK(cfg && config_take(cfg, len) == 0, "config loaded (no tables yet)");

    /* Press with s_tables == NULL must return 0 and not queue anything */
    uint8_t f = remote_ir_key(0x00E9, 1);
    CHECK(f == 0 && !s_has_pending, "press without s_tables returns 0 and queues nothing (flags=0x%02x)", f);

    /* Load tables */
    uint8_t *tb = malloc(16);
    memset(tb, 0, 16);
    CHECK(tables_take(tb, 16) == 0, "tables loaded");

    /* Press succeeds */
    f = remote_ir_key(0x00E9, 1);
    CHECK((f & RF_FLAG_IR_SENT) != 0 && s_has_pending, "press with s_tables returns RF_FLAG_IR_SENT (flags=0x%02x)", f);

    /* First release returns RF_FLAG_IR_SENT and clears s_last_key; second release returns 0 */
    f = remote_ir_key(0x00E9, 0);
    CHECK((f & RF_FLAG_IR_SENT) != 0, "first release returns RF_FLAG_IR_SENT (flags=0x%02x)", f);
    f = remote_ir_key(0x00E9, 0);
    CHECK(f == 0, "second release returns 0 after s_last_key cleared (flags=0x%02x)", f);

    /* Hold with PER_HOLD does not queue a repeat when s_tables is NULL */
    s_has_pending = 0;
    f = remote_ir_key(0x00E9, 1);
    CHECK((f & RF_FLAG_IR_SENT) != 0 && s_has_pending, "press before hold test succeeded");
    s_has_pending = 0;
    s_running = 0;
    pthread_mutex_lock(&s_codec_lock);
    ir_tables_t *saved = s_tables;
    s_tables = NULL;
    pthread_mutex_unlock(&s_codec_lock);
    remote_ir_key(0x00E9, 2);
    CHECK(!s_has_pending, "PER_HOLD repeat not queued when s_tables == NULL");
    pthread_mutex_lock(&s_codec_lock);
    s_tables = saved;
    pthread_mutex_unlock(&s_codec_lock);
    f = remote_ir_key(0x00E9, 0);
    CHECK((f & RF_FLAG_IR_SENT) != 0, "release after hold returns RF_FLAG_IR_SENT");
    f = remote_ir_key(0x00E9, 0);
    CHECK(f == 0, "duplicate release after hold returns 0");

    if (s_failures) {
        printf("[!] test_remote_ir_guard: %d failure(s)\n", s_failures);
        return 1;
    }
    printf("[+] test_remote_ir_guard passed\n");
    return 0;
}
