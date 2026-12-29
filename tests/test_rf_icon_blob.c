/* An icon push (rf_push_custom_icon_file) to a remote whose ICON_START ACK asks for a blob
 * (RF_ICON_BY_BLOB): one blob with the PNG and no ICON_CHUNK. When the remote refuses the blob, as one
 * that does not know the kind (0x05) or has another one open (0x01), the icon goes as chunks. Runs the
 * real hub_rf sources (main renamed), /dev/rfspi is a socket pair. */
#undef main
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>
#include "rf_state.h"
#include "rf_spi.h"
#include "rf_sync.h"

#define ICON_BYTES 2000
static int s_fd;
static volatile uint8_t s_blob_status;
static volatile int s_starts, s_chunks, s_ends, s_blob_ends;
static volatile uint32_t s_contig;
static uint8_t s_icon[ICON_BYTES], s_blob[ICON_BYTES + RF_OTA_DATA_BYTES], s_kind;
static int s_failures;
#define CHECK(cond, ...) do { if (!(cond)) { printf("  [FAIL] " __VA_ARGS__); printf("\n"); s_failures++; } } while (0)

static void *remote(void *arg) {
    (void)arg;
    uint8_t b[64];
    ssize_t n;
    while ((n = recv(s_fd, b, sizeof(b), 0)) > 0) {
        if (n < 30 || b[0] != 0x12) continue;
        uint8_t done[32] = {0x20, 1, 0x42}, p[25] = {0};
        send(s_fd, done, sizeof(done), 0);
        bool data = (b[2] & 0xE0) == RF_OTA_HDR_DATA;
        p[0] = b[2] & 0x0F;
        if (data) {
            uint32_t idx = (uint32_t)(b[2] & 0x0F) | (uint32_t)b[3] << 4;
            if (idx == s_contig && (idx + 1) * RF_OTA_DATA_BYTES <= sizeof(s_blob))
                memcpy(&s_blob[s_contig++ * RF_OTA_DATA_BYTES], &b[4], RF_OTA_DATA_BYTES);
            if (!(b[2] & RF_OTA_HDR_ACK)) continue;
            rf_put_contig(p, s_contig);
            p[4] = RF_OTA_WINDOWED;
            rf_mark_data_ack(p, RF_OTA_DATA_BYTES);
        } else {
            if (!(b[4] & RF_FLAG_ACK_REQ)) { if (b[3] == RF_MSG_ICON_CHUNK) s_chunks++; continue; }
            if (b[3] == RF_MSG_ICON_START) p[2] = RF_ICON_BY_BLOB;
            else if (b[3] == RF_MSG_ICON_CHUNK) s_chunks++;
            else if (b[3] == RF_MSG_ICON_END) s_ends++;
            else if (b[3] == RF_MSG_BLOB_START) {
                s_starts++;
                s_kind = b[5];
                p[1] = s_blob_status;
                if (!p[1]) p[4] = RF_OTA_WINDOWED;
            } else if (b[3] == RF_MSG_BLOB_END) s_blob_ends++;
        }
        uint8_t a[32] = {0x20, 1, 0x12, 1, (uint8_t)(0x40 | (b[2] & 0x0F)), RF_MSG_ACK, RF_FLAG_IS_ACK};
        memcpy(&a[7], p, sizeof(p));
        send(s_fd, a, sizeof(a), 0);
    }
    return NULL;
}

static int push(const char *path, uint8_t blob_status) {
    s_blob_status = blob_status;
    s_starts = s_chunks = s_ends = s_blob_ends = 0;
    s_contig = 0;
    return rf_push_custom_icon_file(1, path, "tv");
}

int main(void) {
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sv)) return 1;
    g_rf_fd = sv[0];
    s_fd = sv[1];
    g_paired_remotes[0].slot = 1;
    g_paired_remotes[0].active = true;
    char path[] = "/tmp/test_rf_icon.XXXXXX";
    int fd = mkstemp(path);
    for (int i = 0; i < ICON_BYTES; i++) s_icon[i] = (uint8_t)(i * 7 + (i >> 8));
    memcpy(s_icon, "\x89PNG\r\n\x1a\n", 8);
    if (write(fd, s_icon, sizeof(s_icon)) != (ssize_t)sizeof(s_icon)) return 1;
    close(fd);
    pthread_t a, b;
    pthread_create(&a, NULL, remote, NULL);
    pthread_create(&b, NULL, rx_worker, NULL);
    const int chunks = (ICON_BYTES + 21) / 22;

    CHECK(push(path, RF_BLOB_OK) == 0, "as a blob: failed");
    CHECK(s_starts == 1 && s_kind == RF_BLOB_KIND_ICON && s_blob_ends == 1 && !s_chunks && !s_ends &&
          memcmp(s_blob, s_icon, ICON_BYTES) == 0, "as a blob: %d START, kind %u, %d END, %d chunks", s_starts, s_kind,
          s_blob_ends, s_chunks);
    CHECK(push(path, RF_BLOB_BAD_KIND) == 0 && s_starts == 1 && s_chunks == chunks && s_ends == 1,
          "the kind refused: %d of %d chunks, %d END", s_chunks, chunks, s_ends);
    CHECK(push(path, RF_BLOB_BUSY) == 0 && s_starts == 1 && s_chunks == chunks && s_ends == 1,
          "another blob open: %d of %d chunks, %d END", s_chunks, chunks, s_ends);
    CHECK(push(path, RF_BLOB_TOO_LARGE) != 0 && !s_chunks, "too large: chunks sent");

    unlink(path);
    printf(s_failures ? "test_rf_icon_blob: %d FAILED\n" : "test_rf_icon_blob: OK\n", s_failures);
    fflush(stdout);
    _exit(s_failures != 0);
}
