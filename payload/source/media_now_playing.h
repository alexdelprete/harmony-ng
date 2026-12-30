#ifndef HARMONY_MEDIA_NOW_PLAYING_H
#define HARMONY_MEDIA_NOW_PLAYING_H

/*
 * Now Playing v2 rules (docs/NOW_PLAYING_DESIGN.md sections 3, 4 & 5):
 *   - standard control routing decision
 *   - media_watch tracking (remote slots, keys, WS clients, 30 s tail, 60 s repeat)
 *   - held session copy across null reports while unwatched (5 s window after watch resumes)
 *   - single 3 s waiting unbound media key
 *
 * Pure state/rule functions on a caller-supplied monotonic clock (no threads, sockets, or flash).
 * Compiled active only when HARMONY_NOW_PLAYING_V2 == 1 (Section 10).
 */
#include "media_control.h"
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#if HARMONY_NOW_PLAYING_V2

#define NP_MAX_SLOTS 16
#define NP_MAX_WS_WATCHERS 16
#ifndef NP_WATCH_KEY_MS
#define NP_WATCH_KEY_MS 30000LL
#endif
#define NP_WATCH_WS_TTL_MS 90000LL
#ifndef NP_WATCH_TAIL_MS
#define NP_WATCH_TAIL_MS 30000LL
#endif
#define NP_WATCH_REPEAT_MS 60000LL
#define NP_HOLD_RESUME_MS 5000LL
#define NP_KEY_WAIT_MS 3000LL

/* Control routing outcome (Section 3) */
typedef enum {
    NP_ROUTE_NONE = 0,
    NP_ROUTE_PLUGIN_CONTROL,
    NP_ROUTE_HA_CONTROL,
    NP_ROUTE_PLAIN_CMD
} np_route_kind_t;

typedef struct {
    int state_source_plugin;      /* 1 if stateSource == "plugin" */
    int plugin_is_media_source;   /* 1 if plugin declares capabilities: ["media_source"] */
    int is_ha_device;             /* 1 if device is a HomeAssistant device */
    int controls_known;           /* 1 if device_state.controls is non-null */
    uint32_t controls_mask;       /* MC_BIT(c) mask when controls_known */
    int ha_has_control;           /* 1 if HA catalog has exported cmd with this control */
    int plain_has_cmd;            /* 1 if device has command of this name (incl. Mute/VolumeMute alias) */
    int has_duration;             /* 1 if device_state.duration is known */
    int duration;                 /* seconds */
} np_route_ctx_t;

typedef struct {
    int http_status;              /* 200, 400, or 404 */
    np_route_kind_t kind;
    int value;                    /* clamped/normalized value (-1 for toggle) */
    int has_value;
    const char *action;           /* "tap", "press", "hold", "release" */
    const char *error;            /* NULL when 200 */
} np_route_result_t;

void np_route_control(const np_route_ctx_t *ctx, int control, int has_value, int value,
                      const char *action, np_route_result_t *out);

/* Held session copy (Section 5) */
typedef struct {
    int active;
    int awaiting_report;          /* 1 after watch resumed until first non-null playing or 5 s */
    long long resume_deadline_ms;
    char device[64];
    int playing;                  /* 1 playing, 2 paused */
    char title[128];
    char artist[128];
    char album[128];
    char app[33];
    int has_elapsed;
    int elapsed;
    long long elapsed_ms;
    long long elapsed_wall_ms;
    int has_duration;
    int duration;
    int has_shuffle;
    int shuffle;
    int has_repeat;
    int repeat;
    int has_controls;
    uint32_t controls;
    char cover_hash[17];
} np_hold_t;

void np_hold_clear(np_hold_t *h);
void np_hold_save(np_hold_t *h, const char *device, int playing,
                  const char *title, const char *artist, const char *album, const char *app,
                  int has_elapsed, int elapsed, long long elapsed_ms, long long elapsed_wall_ms,
                  int has_duration, int duration,
                  int has_shuffle, int shuffle,
                  int has_repeat, int repeat,
                  int has_controls, uint32_t controls,
                  const char *cover_hash);
/* Returns 1 if hold ended (expired or invalidated), 0 otherwise. */
int np_hold_on_report(np_hold_t *h, const char *device, int available, int playing,
                      int watched, long long now_ms);
void np_hold_on_watch_change(np_hold_t *h, int watched, long long now_ms);
int np_hold_tick(np_hold_t *h, long long now_ms);

/* Watch tracker (Section 5) */
typedef struct {
    int fd;
    char device[64];              /* "" means watching the active activity's media device */
    long long expires_ms;
} np_ws_watch_t;

typedef struct {
    int slots[NP_MAX_SLOTS];
    int n_slots;
    long long key_until_ms;
    np_ws_watch_t ws[NP_MAX_WS_WATCHERS];
    int activity_running;
    int activity_disabled;        /* mediaDevice == "none" */
    int active;                   /* current effective media_watch state */
    long long tail_until_ms;      /* >0 while waiting 30 s tail before switching false */
    long long last_send_ms;       /* last notice timestamp (for 60 s repeat) */
} np_watch_t;

void np_watch_init(np_watch_t *w);
void np_watch_set_slots(np_watch_t *w, const int *slots, int n_slots);
void np_watch_key_press(np_watch_t *w, long long now_ms);
void np_watch_ws_set(np_watch_t *w, int fd, int active, const char *device, long long now_ms);
void np_watch_ws_close(np_watch_t *w, int fd);
void np_watch_set_activity(np_watch_t *w, int running, int disabled);
/* Advances tail/expiry. Returns 1 when a media_watch notice should be sent to plugins. */
int np_watch_tick(np_watch_t *w, long long now_ms, int *out_active);

/* Single waiting unbound media key (Section 5) */
typedef enum {
    NP_KEY_IDLE = 0,
    NP_KEY_PENDING,
    NP_KEY_SEND,
    NP_KEY_UNBOUND,
    NP_KEY_DROPPED
} np_key_status_t;

typedef struct {
    int pending;
    unsigned seq;
    int control;
    char device[64];
    long long deadline_ms;
} np_wait_key_t;

/* Queues a key, returning non-zero seq; replaces any previously waiting key. */
unsigned np_wait_key_set(np_wait_key_t *k, int control, const char *device, long long now_ms);
void np_wait_key_cancel(np_wait_key_t *k);
/* Resolve on report arrival (got_report=1) or tick (got_report=0). */
np_key_status_t np_wait_key_check(np_wait_key_t *k, int got_report, int controls_known,
                                  uint32_t controls_mask, long long now_ms, int *out_control);

#endif /* HARMONY_NOW_PLAYING_V2 */

#ifdef __cplusplus
}
#endif

#endif /* HARMONY_MEDIA_NOW_PLAYING_H */
