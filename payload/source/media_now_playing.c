#include "media_now_playing.h"

#if HARMONY_NOW_PLAYING_V2

#include <stdio.h>
#include <string.h>

static int valid_action(const char *a) {
    if (!a || !a[0]) return 0;
    return strcmp(a, "tap") == 0 || strcmp(a, "press") == 0 ||
           strcmp(a, "hold") == 0 || strcmp(a, "release") == 0;
}

void np_route_control(const np_route_ctx_t *ctx, int control, int has_value, int value,
                      const char *action, np_route_result_t *out) {
    memset(out, 0, sizeof(*out));
    if (!ctx || control < 0 || control >= MC_COUNT) {
        out->http_status = 400;
        out->error = "unknown control";
        return;
    }
    const char *act = (action && action[0]) ? action : "tap";
    if (!valid_action(act)) {
        out->http_status = 400;
        out->error = "invalid action";
        return;
    }
    int holdable = media_control_holdable(control);
    int no_op_action = !holdable && (strcmp(act, "hold") == 0 || strcmp(act, "release") == 0);
    if (!holdable && strcmp(act, "press") == 0) {
        act = "tap";
    }
    out->action = act;

    /* Validate value requirements */
    if (media_control_requires_value(control) && !has_value) {
        out->http_status = 400;
        out->error = "value required";
        return;
    }
    if (!media_control_allows_value(control) && has_value) {
        out->http_status = 400;
        out->error = "control does not accept a value";
        return;
    }
    int norm_val = has_value ? value : -1;
    if (control == MC_SEEK_TO) {
        if (norm_val < 0) {
            out->http_status = 400;
            out->error = "SeekTo value must be >= 0";
            return;
        }
        if (ctx->has_duration && ctx->duration > 0 && norm_val > ctx->duration) norm_val = ctx->duration;
    } else if (control == MC_SET_VOLUME) {
        if (norm_val < 0 || norm_val > 100) {
            out->http_status = 400;
            out->error = "SetVolume value must be 0..100";
            return;
        }
    } else if (control == MC_MUTE || control == MC_SHUFFLE) {
        if (norm_val != -1 && norm_val != 0 && norm_val != 1) {
            out->http_status = 400;
            out->error = "value must be -1, 0 or 1";
            return;
        }
    } else if (control == MC_REPEAT) {
        if (norm_val != -1 && norm_val < 0) {
            out->http_status = 400;
            out->error = "Repeat value must be -1, 0, 1 or 2";
            return;
        }
        if (norm_val > 2) {
            out->http_status = 400;
            out->error = "Repeat value must be -1, 0, 1 or 2";
            return;
        }
    }
    out->value = norm_val;
    out->has_value = media_control_allows_value(control);

    /* Check device's reported controls mask first (Section 3) */
    if (ctx->controls_known && !(ctx->controls_mask & MC_BIT(control))) {
        out->http_status = 404;
        out->error = "control not supported right now";
        return;
    }

    /* Route by stateSource */
    if (no_op_action) {
        /* Non-holdable controls fire once on press/tap; hold/release send nothing (no double fire). */
        out->http_status = 200;
        out->kind = NP_ROUTE_NONE;
        return;
    }
    if (ctx->state_source_plugin && ctx->plugin_is_media_source) {
        out->http_status = 200;
        out->kind = NP_ROUTE_PLUGIN_CONTROL;
        return;
    }
    if (ctx->is_ha_device) {
        if (!ctx->ha_has_control) {
            out->http_status = 404;
            out->error = "Home Assistant device does not export this control";
            return;
        }
        if (control == MC_MUTE && (norm_val == 0 || norm_val == 1)) {
            out->http_status = 400;
            out->error = "Home Assistant Mute switch only supports toggle";
            return;
        }
        if (control == MC_SEEK_TO && (!ctx->has_duration || ctx->duration <= 0)) {
            out->http_status = 404;
            out->error = "SeekTo requires a known duration";
            return;
        }
        out->http_status = 200;
        out->kind = NP_ROUTE_HA_CONTROL;
        return;
    }
    /* Plain command fallback (IR, BT, HTTP/TCP, non-media_source plugin) */
    if (control == MC_SEEK_TO || control == MC_SET_VOLUME ||
        ((control == MC_MUTE || control == MC_SHUFFLE || control == MC_REPEAT) && norm_val != -1)) {
        out->http_status = 404;
        out->error = "control with value requires a media_source plugin or Home Assistant";
        return;
    }
    if (!ctx->plain_has_cmd) {
        out->http_status = 404;
        out->error = "device has no command for this control";
        return;
    }
    out->http_status = 200;
    out->kind = NP_ROUTE_PLAIN_CMD;
}

/* ---- held session ---- */

void np_hold_clear(np_hold_t *h) {
    if (h) memset(h, 0, sizeof(*h));
}

static void copy_str(char *dst, size_t sz, const char *src) {
    if (!src) { dst[0] = '\0'; return; }
    snprintf(dst, sz, "%s", src);
}

void np_hold_save(np_hold_t *h, const char *device, int playing,
                  const char *title, const char *artist, const char *album, const char *app,
                  int has_elapsed, int elapsed, long long elapsed_ms, long long elapsed_wall_ms,
                  int has_duration, int duration,
                  int has_shuffle, int shuffle,
                  int has_repeat, int repeat,
                  int has_controls, uint32_t controls,
                  const char *cover_hash) {
    if (!h || !device || !device[0] || (playing != 1 && playing != 2)) return;
    memset(h, 0, sizeof(*h));
    h->active = 1;
    copy_str(h->device, sizeof(h->device), device);
    h->playing = playing;
    copy_str(h->title, sizeof(h->title), title);
    copy_str(h->artist, sizeof(h->artist), artist);
    copy_str(h->album, sizeof(h->album), album);
    copy_str(h->app, sizeof(h->app), app);
    h->has_elapsed = has_elapsed;
    h->elapsed = elapsed;
    h->elapsed_ms = elapsed_ms;
    h->elapsed_wall_ms = elapsed_wall_ms;
    h->has_duration = has_duration;
    h->duration = duration;
    h->has_shuffle = has_shuffle;
    h->shuffle = shuffle;
    h->has_repeat = has_repeat;
    h->repeat = repeat;
    h->has_controls = has_controls;
    h->controls = controls;
    copy_str(h->cover_hash, sizeof(h->cover_hash), cover_hash);
}

int np_hold_on_report(np_hold_t *h, const char *device, int available, int playing,
                      int watched, long long now_ms) {
    (void)now_ms;
    if (!h || !h->active || !device || strcmp(h->device, device) != 0) return 0;
    if (!available || playing == 3 /* idle */) {
        np_hold_clear(h);
        return 1;
    }
    if (playing == 1 || playing == 2) {
        np_hold_clear(h);
        return 1;
    }
    /* playing == 0 (null): keep while unwatched, or while inside the 5 s resume window. */
    if (!watched || h->awaiting_report) return 0;
    np_hold_clear(h);
    return 1;
}

void np_hold_on_watch_change(np_hold_t *h, int watched, long long now_ms) {
    if (!h || !h->active) return;
    if (watched) {
        if (!h->awaiting_report) {
            h->awaiting_report = 1;
            h->resume_deadline_ms = now_ms + NP_HOLD_RESUME_MS;
        }
    } else {
        h->awaiting_report = 0;
        h->resume_deadline_ms = 0;
    }
}

int np_hold_tick(np_hold_t *h, long long now_ms) {
    if (!h || !h->active || !h->awaiting_report) return 0;
    if (now_ms >= h->resume_deadline_ms) {
        np_hold_clear(h);
        return 1;
    }
    return 0;
}

/* ---- watch tracker ---- */

void np_watch_init(np_watch_t *w) {
    if (!w) return;
    memset(w, 0, sizeof(*w));
    for (int i = 0; i < NP_MAX_WS_WATCHERS; i++) w->ws[i].fd = -1;
}

void np_watch_set_slots(np_watch_t *w, const int *slots, int n_slots) {
    if (!w) return;
    int n = 0;
    for (int i = 0; slots && i < n_slots && n < NP_MAX_SLOTS; i++) {
        if (slots[i] > 0) w->slots[n++] = slots[i];
    }
    w->n_slots = n;
}

void np_watch_key_press(np_watch_t *w, long long now_ms) {
    if (!w || !w->activity_running || w->activity_disabled) return;
    w->key_until_ms = now_ms + NP_WATCH_KEY_MS;
}

void np_watch_ws_set(np_watch_t *w, int fd, int active, const char *device, long long now_ms) {
    if (!w || fd < 0) return;
    int slot = -1;
    for (int i = 0; i < NP_MAX_WS_WATCHERS; i++) {
        if (w->ws[i].fd == fd) { slot = i; break; }
        if (w->ws[i].fd < 0 && slot < 0) slot = i;
    }
    if (!active) {
        np_watch_ws_close(w, fd);
        return;
    }
    if (slot < 0) return;
    w->ws[slot].fd = fd;
    copy_str(w->ws[slot].device, sizeof(w->ws[slot].device), device);
    w->ws[slot].expires_ms = now_ms + NP_WATCH_WS_TTL_MS;
}

void np_watch_ws_close(np_watch_t *w, int fd) {
    if (!w || fd < 0) return;
    for (int i = 0; i < NP_MAX_WS_WATCHERS; i++) {
        if (w->ws[i].fd == fd) {
            w->ws[i].fd = -1;
            w->ws[i].device[0] = '\0';
            w->ws[i].expires_ms = 0;
        }
    }
}

void np_watch_set_activity(np_watch_t *w, int running, int disabled) {
    if (!w) return;
    w->activity_running = running ? 1 : 0;
    w->activity_disabled = disabled ? 1 : 0;
    if (!w->activity_running || w->activity_disabled) w->key_until_ms = 0;
}

static int someone_looking(np_watch_t *w, long long now_ms) {
    for (int i = 0; i < NP_MAX_WS_WATCHERS; i++) {
        if (w->ws[i].fd >= 0 && now_ms >= w->ws[i].expires_ms) {
            w->ws[i].fd = -1;
            w->ws[i].device[0] = '\0';
            w->ws[i].expires_ms = 0;
        }
    }
    if (w->activity_running && !w->activity_disabled) {
        if (w->n_slots > 0) return 1;
        if (w->key_until_ms > now_ms) return 1;
    }
    for (int i = 0; i < NP_MAX_WS_WATCHERS; i++) {
        if (w->ws[i].fd >= 0) {
            if (w->ws[i].device[0] || (w->activity_running && !w->activity_disabled)) return 1;
        }
    }
    return 0;
}

int np_watch_tick(np_watch_t *w, long long now_ms, int *out_active) {
    if (!w) return 0;
    int looking = someone_looking(w, now_ms);
    int send = 0;

    if (looking) {
        w->tail_until_ms = 0;
        if (!w->active) {
            w->active = 1;
            send = 1;
        } else if (now_ms - w->last_send_ms >= NP_WATCH_REPEAT_MS) {
            send = 1;
        }
    } else if (w->active) {
        if (!w->tail_until_ms) w->tail_until_ms = now_ms + NP_WATCH_TAIL_MS;
        if (now_ms >= w->tail_until_ms) {
            w->tail_until_ms = 0;
            w->active = 0;
            send = 1;
        } else if (now_ms - w->last_send_ms >= NP_WATCH_REPEAT_MS) {
            send = 1;
        }
    }
    if (send) w->last_send_ms = now_ms;
    if (out_active) *out_active = w->active;
    return send;
}

/* ---- waiting unbound media key ---- */

unsigned np_wait_key_set(np_wait_key_t *k, int control, const char *device, long long now_ms) {
    if (!k) return 0;
    unsigned next = k->seq + 1;
    if (next == 0) next = 1;
    k->pending = 1;
    k->seq = next;
    k->control = control;
    copy_str(k->device, sizeof(k->device), device);
    k->deadline_ms = now_ms + NP_KEY_WAIT_MS;
    return next;
}

void np_wait_key_cancel(np_wait_key_t *k) {
    if (!k) return;
    k->pending = 0;
    k->control = -1;
    k->device[0] = '\0';
    k->deadline_ms = 0;
}

np_key_status_t np_wait_key_check(np_wait_key_t *k, int got_report, int controls_known,
                                  uint32_t controls_mask, long long now_ms, int *out_control) {
    if (!k || !k->pending) return NP_KEY_IDLE;
    if (got_report) {
        int ctl = k->control;
        np_wait_key_cancel(k);
        if (out_control) *out_control = ctl;
        if (controls_known && (controls_mask & MC_BIT(ctl))) return NP_KEY_SEND;
        return NP_KEY_UNBOUND;
    }
    if (now_ms >= k->deadline_ms) {
        int ctl = k->control;
        np_wait_key_cancel(k);
        if (out_control) *out_control = ctl;
        return NP_KEY_UNBOUND;
    }
    return NP_KEY_PENDING;
}

#endif /* HARMONY_NOW_PLAYING_V2 */
