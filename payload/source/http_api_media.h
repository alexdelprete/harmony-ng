#ifndef HARMONY_HTTP_API_MEDIA_H
#define HARMONY_HTTP_API_MEDIA_H

/*
 * Now Playing v2 REST, WebSocket, MQTT, and daemon glue (docs/NOW_PLAYING_DESIGN.md sections 3-5):
 *   - GET /api/media/now-playing
 *   - POST /api/media/control
 *   - POST /api/rf/media-watch (loopback only)
 *   - WebSocket actions: media_control, media_watch
 *   - MQTT action: media_control
 *
 * Compiled as zero-overhead no-ops when HARMONY_NOW_PLAYING_V2 == 0 (Section 10).
 */
#include "media_control.h"
#include "cJSON.h"
#include "ha_command.h"

#ifdef __cplusplus
extern "C" {
#endif

#define MEDIA_KEY_UNBOUND 0
#define MEDIA_KEY_SENT    1
#define MEDIA_KEY_DROPPED 2
#define MEDIA_KEY_WAITING 3

typedef void (*media_wait_done_fn)(void *arg, int result, const char *device, const char *control);

#if HARMONY_NOW_PLAYING_V2

typedef struct {
    int origin;                 /* HA_ORIGIN_* */
    int route;                  /* HA_ORIGIN_API, HA_ORIGIN_MQTT, HA_ORIGIN_LEGACY */
    int mqtt_login;             /* route == HA_ORIGIN_MQTT and broker has login */
    int slot;                   /* HA_ORIGIN_REMOTE slot (1..), else 0 */
    const char *button;         /* HA_ORIGIN_REMOTE / _BT_REMOTE key name */
    const char *request_id;     /* text "id" */
    int action_from_cmd_action; /* 1 for WS/MQTT (read "cmdAction"), 0 for REST/internal (read "action") */
    int ignore_controls;        /* 1 for release of a remembered held key: bypass current controls check */
    int wait;                   /* HA_WAIT_NONE, HA_WAIT_REST, HA_WAIT_CALLBACK */
    ha_done_fn done;            /* HA_WAIT_CALLBACK */
    void *done_arg;
    char *done_device;          /* optional: written BEFORE callback-armed send */
    size_t done_device_sz;
    char *done_control;         /* optional: written BEFORE callback-armed send */
    size_t done_control_sz;
    int waiting;                /* out: 1 when HA_WAIT_CALLBACK was armed */
    char resolved_device[64];   /* out: target device id */
    char resolved_control[32];  /* out: control name */
} media_control_ctx_t;

int http_api_media_handle(int client_fd, const char *method, const char *clean_path,
                          const char *query, const char *body, const char *req);
int http_api_media_control_exec_ctx(const cJSON *params, media_control_ctx_t *mctx, cJSON **out_resp);
int http_api_media_control_exec(const cJSON *params, cJSON **out_resp);
void http_api_media_ws_watch(int fd, int active, const char *device);
void http_api_media_ws_close(int fd);
void http_api_media_on_key_press(void);
void http_api_media_on_activity_change(int running, int disabled);
void http_api_media_tick(void);

/* Attempt to route an unbound remote activity key (Play, Pause, Stop, SkipForward, SkipBackward,
 * FastForward, Rewind, VolumeUp, VolumeDown, VolumeMute, Mute) to the running activity's selected
 * media device. Returns MEDIA_KEY_SENT (sets *out_device and *out_control), MEDIA_KEY_DROPPED
 * (superseded or activity ended while waiting), or MEDIA_KEY_UNBOUND. */
int http_api_media_try_unbound_key_ex(const char *button, const char *action_str,
                                      int origin, int mqtt_login, int slot, int wait_for_hold,
                                      char *out_device, size_t dev_sz,
                                      const char **out_control);
/* Async variant for WS/MQTT on the shared clients' thread: if the held session is waiting for a
 * report, returns MEDIA_KEY_WAITING immediately and invokes done() from http_api_media_tick() (or
 * on supersession / activity change) instead of blocking the caller's thread. */
int http_api_media_try_unbound_key_async(const char *button, const char *action_str,
                                         int origin, int mqtt_login, int slot,
                                         media_wait_done_fn done, void *done_arg,
                                         char *out_device, size_t dev_sz,
                                         const char **out_control);
int http_api_media_try_unbound_key(const char *button, const char *action_str,
                                   char *out_device, size_t dev_sz,
                                   const char **out_control);

/* Continue a hold or release for a (slot, button) whose press was routed to a media control. */
int http_api_media_continue_held_key(int slot, const char *button, const char *action_str,
                                     int origin, int mqtt_login,
                                     char *out_device, size_t dev_sz,
                                     const char **out_control);

/* Append unbound media-control keys for the running activity to GET /api/activity-keys. */
void http_api_media_augment_activity_keys(cJSON *res, const char *activity, int detail);

#else /* HARMONY_NOW_PLAYING_V2 == 0 */

static inline int http_api_media_handle(int client_fd, const char *method, const char *clean_path,
                                        const char *query, const char *body, const char *req) {
    (void)client_fd; (void)method; (void)clean_path; (void)query; (void)body; (void)req;
    return 0;
}
static inline int http_api_media_control_exec(const cJSON *params, cJSON **out_resp) {
    (void)params; (void)out_resp;
    return 404;
}
static inline void http_api_media_ws_watch(int fd, int active, const char *device) {
    (void)fd; (void)active; (void)device;
}
static inline void http_api_media_ws_close(int fd) { (void)fd; }
static inline void http_api_media_on_key_press(void) {}
static inline void http_api_media_on_activity_change(int running, int disabled) {
    (void)running; (void)disabled;
}
static inline void http_api_media_tick(void) {}
static inline int http_api_media_try_unbound_key_ex(const char *button, const char *action_str,
                                                    int origin, int mqtt_login, int slot, int wait_for_hold,
                                                    char *out_device, size_t dev_sz,
                                                    const char **out_control) {
    (void)button; (void)action_str; (void)origin; (void)mqtt_login; (void)slot; (void)wait_for_hold;
    (void)out_device; (void)dev_sz; (void)out_control;
    return MEDIA_KEY_UNBOUND;
}
static inline int http_api_media_try_unbound_key_async(const char *button, const char *action_str,
                                                       int origin, int mqtt_login, int slot,
                                                       media_wait_done_fn done, void *done_arg,
                                                       char *out_device, size_t dev_sz,
                                                       const char **out_control) {
    (void)button; (void)action_str; (void)origin; (void)mqtt_login; (void)slot;
    (void)done; (void)done_arg; (void)out_device; (void)dev_sz; (void)out_control;
    return MEDIA_KEY_UNBOUND;
}
static inline int http_api_media_try_unbound_key(const char *button, const char *action_str,
                                                 char *out_device, size_t dev_sz,
                                                 const char **out_control) {
    (void)button; (void)action_str; (void)out_device; (void)dev_sz; (void)out_control;
    return MEDIA_KEY_UNBOUND;
}
static inline int http_api_media_continue_held_key(int slot, const char *button, const char *action_str,
                                                   int origin, int mqtt_login,
                                                   char *out_device, size_t dev_sz,
                                                   const char **out_control) {
    (void)slot; (void)button; (void)action_str; (void)origin; (void)mqtt_login;
    (void)out_device; (void)dev_sz; (void)out_control;
    return MEDIA_KEY_UNBOUND;
}
static inline void http_api_media_augment_activity_keys(cJSON *res, const char *activity, int detail) {
    (void)res; (void)activity; (void)detail;
}

#endif /* HARMONY_NOW_PLAYING_V2 */

#ifdef __cplusplus
}
#endif

#endif /* HARMONY_HTTP_API_MEDIA_H */
