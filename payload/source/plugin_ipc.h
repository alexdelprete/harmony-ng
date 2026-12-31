#ifndef HARMONY_PLUGIN_IPC_H
#define HARMONY_PLUGIN_IPC_H

#include <stddef.h>

#include "cJSON.h"
#include "cmd_mqtt.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Bidirectional plugin datagram IPC (roadmap 1.4 & 1.5, docs/ACTIVITY_FSM_DESIGN.md 5.4).
 *
 * hub_daemon binds HARMONY_HUB_SOCKET (<run_dir>/hub.sock, AF_UNIX SOCK_DGRAM, non-blocking)
 * and exports its path to every plugin process. Plugins send:
 *   1. Reply datagrams (1.4): {"id": "<req_id>", "ok": true|false, "reason": "..."}
 *   2. State datagrams (1.5): {"reporter": "<plugin_id>", "session": N, "seq": N, "states": [...]}
 *   3. MQTT publish datagrams: {"action": "mqtt_publish", "reporter": "<plugin_id>",
 *      "topic": "...", "payload": "...", "mode": "publish"|"pulse",
 *      "offPayload": "...", "pulseMs": N, "qos": 0|1, "retain": true|false}
 */

#define PLUGIN_IPC_SOCK_NAME "hub.sock"
#define PLUGIN_IPC_MAX_DGRAM 8192 /* the longest datagram either side reads */
#define PLUGIN_IPC_REQ_ID_MAX 32
#define PLUGIN_IPC_REASON_MAX 128

int plugin_ipc_init(void);
int plugin_ipc_fd(void);
void plugin_ipc_poll(void);
void plugin_ipc_tick(void);
void plugin_ipc_shutdown(void);

/* Mark/unmark the calling thread as waiting for the next plugin command reply so only
 * callers that use "wait" consume a tracking slot in s_reqs[]. */
void plugin_ipc_track_begin(void);
void plugin_ipc_track_begin_data(void);
void plugin_ipc_track_end(void);
/* As plugin_ipc_track_begin(), for a reply that is only good to know: the request is tracked when a
 * slot is free, and never takes the slot of somebody who waits (plugin_ipc_on_reply() is -1 then) */
void plugin_ipc_track_spare(void);

/* Allocates a unique request id for an outbound plugin command datagram.
 * Returns 0 on success, -1 on invalid arguments. */
int plugin_ipc_alloc_req(const char *plugin_id, const char *device_id, const char *command,
                         char *out_id, size_t out_sz);

/* Waits up to timeout_ms for a reply datagram matching req_id.
 * Returns 0 if a reply arrived (*out_ok set to 1/0, out_reason filled if non-NULL),
 * -1 on timeout or invalid req_id. */
int plugin_ipc_wait_reply(const char *req_id, int timeout_ms, int *out_ok,
                          char *out_reason, size_t reason_sz);

/* Same as plugin_ipc_wait_reply, but allows up to 15 s and returns the serialized JSON "data"
 * field (if present in the reply and tracking started with plugin_ipc_track_begin_data()).
 * Caller must free *out_data_json when non-NULL. */
int plugin_ipc_wait_reply_data(const char *req_id, int timeout_ms, int *out_ok,
                               char *out_reason, size_t reason_sz, char **out_data_json);

/* The same without waiting, for the thread that runs plugin_ipc_poll() (the main loop): a wait
 * there would keep out the reply it waits for. Returns 0 if the reply arrived (as above, the
 * request is done with), 1 while it is outstanding, -1 for an unknown req_id. */
int plugin_ipc_check_reply(const char *req_id, int *out_ok, char *out_reason, size_t reason_sz);

/* fn(arg, ok, reason, data) once when the tracked request is over, on another thread than the sender's:
 * ok 1 or 0 with the plugin's reply, -1 when none came within PLUGIN_IPC_REPLY_MAX_MS (or its slot
 * was needed, or the hub stops). data is the reply's "data", NULL without one; fn copies
 * what it keeps. Set before the request is sent. Returns -1 when the request is not
 * tracked (fn is not called). fn runs without a lock of this file. */
#ifndef PLUGIN_IPC_REPLY_MAX_MS
#define PLUGIN_IPC_REPLY_MAX_MS 5000
#endif
typedef void (*plugin_ipc_reply_fn)(void *arg, int ok, const char *reason, const cJSON *data);

/* Ends a request whose command never reached the plugin, as a reply with "ok": false would. A
 * request that is not tracked or is over does nothing. */
void plugin_ipc_fail(const char *req_id, const char *reason);

int plugin_ipc_on_reply(const char *req_id, plugin_ipc_reply_fn fn, void *arg);

/* The request with a listener was not sent: 1 when fn was still to be called (it is not: arg is the
 * caller's again) */
int plugin_ipc_take_back(const char *req_id);

/* Decoupled handler for "mqtt_publish" datagrams (registered by hub_mqtt_init so unit tests
 * that do not link hub_mqtt.c continue to build). Returns 0 on success, negative on error. */
typedef int (*plugin_ipc_mqtt_handler_t)(const char *reporter, const cmd_mqtt_opts_t *opts);
void plugin_ipc_set_mqtt_handler(plugin_ipc_mqtt_handler_t handler);

/* Gives up on a tracked request: its slot is free again, a later reply is ignored. */
void plugin_ipc_forget(const char *req_id);

#ifdef __cplusplus
}
#endif

#endif /* HARMONY_PLUGIN_IPC_H */
