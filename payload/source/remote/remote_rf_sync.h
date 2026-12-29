#ifndef HARMONY_REMOTE_RF_SYNC_H
#define HARMONY_REMOTE_RF_SYNC_H

#include "remote_state.h"
#include "remote_blob.h"

#ifdef __cplusplus
extern "C" {
#endif

void handle_hub_frame_remote(const rf_frame_t *f);
extern const remote_blob_kind_t g_config_blob_kind; /* a config push as a blob */
/* Main loop: ends a streamed config push that went quiet (radio back to RF_PM_ACTIVE) */
bool remote_stream_active(void);
void remote_stream_tick(uint64_t now_ms);
void rf_handle_pairing_event(const uint8_t pkt[7]);
void rf_handle_link_status(const uint8_t pkt[7]);
void *rf_rx_worker(void *arg);

#ifdef __cplusplus
}
#endif

#endif /* HARMONY_REMOTE_RF_SYNC_H */
