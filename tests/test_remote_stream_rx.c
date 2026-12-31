/* The remote's side of a streamed config push (remote_rf_sync.c): after CONFIG_END clear with
 * the stream flag, a frame is taken only when it is the next in order; stream frames outside a
 * push, or after it went quiet, are dropped. */
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <pthread.h>
#include <sys/socket.h>

#include "remote/remote_state.h"
#include "remote/remote_rf_sync.h"
#include "remote/remote_rf.h"
#include "remote/remote_rf_ota.h"
#include "remote/remote_blob.h"
#include "sha256.h"

static int s_fail;
#define CHECK(cond, msg) do { if (!(cond)) { printf("[-] %s\n", msg); s_fail = 1; } else printf("[+] %s\n", msg); } while (0)

static void hub_frame(uint8_t type, uint8_t seq, uint8_t flags, uint8_t p0, uint8_t p4) {
    rf_frame_t f;
    memset(&f, 0, sizeof(f));
    f.dev_slot = 1;
    f.msg_type = type;
    f.seq = seq;
    f.hdr_flag = 0x40 | (seq & 0x0F);
    f.flags = flags;
    f.payload[0] = p0;
    f.payload[1] = 8;   /* activity list: total */
    f.payload[3] = '1'; /* id */
    f.payload[4] = p4;
    handle_hub_frame_remote(&f);
}

static int s_hub; /* the Hub's end of the radio */

static void blob_start(uint8_t kind, const uint8_t *d, uint32_t size) {
    uint8_t p[10] = { kind, RF_BLOB_FMT_RAW, (uint8_t)size, (uint8_t)(size >> 8) };
    uint32_t crc = rf_crc32(d, size);
    for (int i = 0; i < 4; i++) p[6 + i] = (uint8_t)(crc >> (8 * i));
    rf_frame_t f;
    rf_build_frame(&f, 1, RF_MSG_BLOB_START, 1, RF_FLAG_ACK_REQ, p, sizeof(p));
    handle_hub_frame_remote(&f);
}

static void blob_end(const uint8_t *d, uint32_t size) {
    uint8_t p[21] = { 1 }, dg[32];
    sha256_ctx_t c;
    sha256_init(&c);
    sha256_update(&c, d, size);
    sha256_final(dg, &c);
    memcpy(&p[1], dg, 20);
    rf_frame_t f;
    rf_build_frame(&f, 1, RF_MSG_BLOB_END, 2, RF_FLAG_ACK_REQ, p, sizeof(p));
    handle_hub_frame_remote(&f);
}

/* The next ACK of the remote; its payload */
static const uint8_t *remote_ack(void) {
    static uint8_t b[64];
    struct timeval tv = { .tv_sec = 2 };
    setsockopt(s_hub, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    while (recv(s_hub, b, sizeof(b), 0) > 0)
        if (b[0] == 0x20 && b[5] == RF_MSG_ACK) return &b[7];
    memset(b, 0xEE, sizeof(b));
    return b;
}

int main(void) {
    printf("[-] rf_is_valid_frame accepts OPEN_PAGE/TOUCH_KEY_BIND and rejects FETCH\n");
    uint8_t raw32[32] = { RF_REPORT_ID, 0x21, RF_SUBID_HUB, 1, 0x50, RF_MSG_OPEN_PAGE };
    CHECK(rf_is_valid_frame(raw32, sizeof(raw32)) == 1, "RF_MSG_OPEN_PAGE (32B) valid");
    raw32[5] = RF_MSG_TOUCH_KEY_BIND;
    CHECK(rf_is_valid_frame(raw32, sizeof(raw32)) == 1, "RF_MSG_TOUCH_KEY_BIND (32B) valid");
    raw32[5] = RF_MSG_FETCH;
    CHECK(rf_is_valid_frame(raw32, sizeof(raw32)) == 0, "RF_MSG_FETCH (32B) rejected");
    uint8_t raw30[30] = { 0x12, 1, 0x50, RF_MSG_TOUCH_KEY_BIND };
    CHECK(rf_is_valid_frame(raw30, sizeof(raw30)) == 1, "RF_MSG_TOUCH_KEY_BIND (30B) valid");
    raw30[3] = RF_MSG_FETCH;
    CHECK(rf_is_valid_frame(raw30, sizeof(raw30)) == 0, "RF_MSG_FETCH (30B) rejected");

    printf("[-] stream frame without a streamed push\n");
    hub_frame(RF_MSG_ACTIVITY_LIST_CHUNK, 0, RF_FLAG_STREAM, 0, 0);
    CHECK(g_sync_chunk_count == 0, "dropped");

    printf("[-] streamed push\n");
    rf_frame_t clr;
    memset(&clr, 0, sizeof(clr));
    clr.dev_slot = 1;
    clr.msg_type = RF_MSG_CONFIG_END;
    clr.flags = RF_FLAG_ACK_REQ;
    clr.payload[0] = 0x00; /* clear */
    clr.payload[1] = 3;
    clr.payload[2] = 4;    /* total */
    clr.payload[4] = 1;    /* streamed */
    handle_hub_frame_remote(&clr);
    CHECK(g_is_syncing_config, "the clear starts a sync");

    hub_frame(RF_MSG_ACTIVITY_LIST_CHUNK, 0, RF_FLAG_STREAM, 0, 0);
    CHECK(g_sync_chunk_count == 1, "frame 0 taken");
    hub_frame(RF_MSG_ACTIVITY_LIST_CHUNK, 2, RF_FLAG_STREAM | RF_FLAG_ACK_REQ, 2, 0);
    CHECK(g_sync_chunk_count == 1, "frame 2 before frame 1 dropped");
    hub_frame(RF_MSG_ACTIVITY_LIST_CHUNK, 0, RF_FLAG_STREAM, 0, 0);
    CHECK(g_sync_chunk_count == 1, "frame 0 again (a resend) dropped");
    hub_frame(RF_MSG_ACTIVITY_LIST_CHUNK, 1, RF_FLAG_STREAM, 1, 0);
    hub_frame(RF_MSG_ACTIVITY_LIST_CHUNK, 2, RF_FLAG_STREAM, 2, 0);
    CHECK(g_sync_chunk_count == 3, "frames 1 and 2 taken in order");

    printf("[-] after the push went quiet\n");
    remote_stream_tick(get_monotonic_ms() + 4000);
    hub_frame(RF_MSG_ACTIVITY_LIST_CHUNK, 3, RF_FLAG_STREAM, 3, 0);
    CHECK(g_sync_chunk_count == 3, "stream frames dropped");

    printf("[-] a push as a blob\n");
    char path[64];
    snprintf(path, sizeof(path), "/tmp/hng_config_blob.%d", (int)getpid());
    const uint8_t act[] = { RF_MSG_ACTIVITY_LIST_CHUNK, 9, 0, 1, 0, '7', 0, 0, 'T', 'V', '1' };
    const uint8_t end[] = { RF_MSG_CONFIG_END, 2, 1, 9 };
    uint8_t detail = 0;
    g_is_syncing_config = false;
    CHECK(g_config_blob_kind.accept(RF_BLOB_FMT_RAW, 100, 0) != RF_BLOB_OK, "refused without a CONFIG_END clear");
    handle_hub_frame_remote(&clr);
    CHECK(g_config_blob_kind.accept(RF_BLOB_FMT_RAW, 100, 0) == RF_BLOB_OK, "taken after one");
    FILE *f = fopen(path, "wb");
    fwrite(act, 1, sizeof(act), f);
    fclose(f);
    CHECK(g_config_blob_kind.install(path, &detail) != RF_BLOB_OK, "without its CONFIG_END complete: failed");
    CHECK(g_is_syncing_config && g_config_version != 9, "and no new version");
    f = fopen(path, "wb");
    fwrite(act, 1, sizeof(act), f);
    fwrite(end, 1, sizeof(end), f);
    fclose(f);
    CHECK(g_config_blob_kind.install(path, &detail) == RF_BLOB_OK, "complete: installed");
    CHECK(!g_is_syncing_config && g_config_version == 9 && g_rf_activity_count == 1 && !strcmp(g_rf_activities[0].id, "7") &&
          !strcmp(g_rf_activities[0].name, "TV1") && !g_rf_mute_acks, "the activity and the version are there");
    printf("[-] the main loop gave up on the sync while the blob came\n");
    handle_hub_frame_remote(&clr);
    g_is_syncing_config = false;
    g_rf_activity_count = 5; /* the saved config, loaded again */
    g_config_version = 3;
    CHECK(g_config_blob_kind.install(path, &detail) != RF_BLOB_OK && g_rf_activity_count == 5 && g_config_version == 3 &&
          !g_is_syncing_config, "not put on top of the old config");
    unlink(path);

    int sv[2];
    if (socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sv) != 0) return 1;
    g_rf_fd = sv[0];
    s_hub = sv[1];
    printf("[-] a new push while the last one is still on\n");
    handle_hub_frame_remote(&clr);
    CHECK(remote_stream_active() && g_rf_pm == RF_PM_TRANSFER, "the clear puts the radio in the transfer mode");
    remote_rf_set_power_mode(RF_PM_ACTIVE); /* the end of a blob in between */
    handle_hub_frame_remote(&clr);
    CHECK(g_rf_pm == RF_PM_TRANSFER, "and a second one again");

    printf("[-] large frames from the radio, plain and mixed with the pattern\n");
    remote_blob_register(&g_config_blob_kind);
    remote_blob_register(&g_icon_blob_kind);
    pthread_t rx;
    pthread_create(&rx, NULL, rf_rx_worker, NULL);
    uint8_t push[sizeof(act) * 7 + sizeof(end)];
    for (int i = 0; i < 7; i++) memcpy(&push[i * sizeof(act)], act, sizeof(act));
    memcpy(&push[7 * sizeof(act)], end, sizeof(end));
    while (recv(s_hub, path, sizeof(path), MSG_DONTWAIT) > 0) {}
    blob_start(RF_BLOB_KIND_CONFIG, push, sizeof(push));
    CHECK(remote_ack()[1] == RF_BLOB_OK && remote_blob_active(), "the blob is open");
    for (uint32_t i = 0; i * RF_LARGE_DATA_BYTES < sizeof(push); i++) {
        uint8_t b[4 + RF_LARGE_DATA_BYTES] = { RF_LARGE_FRAME_ID, (uint8_t)(i & 1 ? RF_LARGE_MIXED : 0),
                                               (uint8_t)(RF_OTA_HDR_DATA | i), 0 };
        size_t off = i * RF_LARGE_DATA_BYTES, n = sizeof(push) - off;
        memcpy(&b[4], &push[off], n < RF_LARGE_DATA_BYTES ? n : RF_LARGE_DATA_BYTES);
        if (i & 1) rf_large_unmix(&b[2], 2 + RF_LARGE_DATA_BYTES); /* XOR: the same both ways */
        send(s_hub, b, sizeof(b), 0);
    }
    CHECK(rf_get_contig(remote_ack()) == 2, "both chunks taken");
    blob_end(push, sizeof(push));
    CHECK(remote_ack()[1] == RF_BLOB_OK && g_config_version == 9 && g_rf_activity_count == 1, "and their config installed");

    printf("[-] an icon: its START asks for a blob\n");
    uint8_t png[50] = { 0x89, 'P', 'N', 'G' }, st[25] = { 0, sizeof(png), 0, 3, 0, 't', 'v' };
    rf_frame_t is;
    rf_build_frame(&is, 1, RF_MSG_ICON_START, 3, RF_FLAG_ACK_REQ, st, sizeof(st));
    handle_hub_frame_remote(&is);
    const uint8_t *a = remote_ack();
    CHECK(a[1] == RF_ICON_STATUS_OK && a[2] == RF_ICON_BY_BLOB, "answered with RF_ICON_BY_BLOB");
    blob_start(RF_BLOB_KIND_ICON, png, sizeof(png));
    CHECK(remote_ack()[1] == RF_BLOB_OK, "the blob is taken");
    uint8_t ld[2 + RF_LARGE_DATA_BYTES] = { RF_OTA_HDR_DATA | RF_OTA_HDR_ACK };
    memcpy(&ld[2], png, sizeof(png));
    remote_blob_data(ld, RF_LARGE_DATA_BYTES);
    remote_ack();
    blob_end(png, sizeof(png));
    CHECK(remote_ack()[1] == RF_BLOB_OK, "and stored");
    uint8_t got[64];
    FILE *ic = fopen("/data/assets/custom/tv.png", "rb");
    CHECK(ic && fread(got, 1, sizeof(got), ic) == sizeof(png) && !memcmp(got, png, sizeof(png)), "the PNG as it was sent");
    if (ic) fclose(ic);
    g_running = false;
    shutdown(s_hub, SHUT_RDWR);
    pthread_join(rx, NULL);


    if (s_fail) {
        printf("[-] test_remote_stream_rx: FAILED\n");
        return 1;
    }
    printf("[+] test_remote_stream_rx: all checks passed\n");
    return 0;
}
