#define _GNU_SOURCE
#include "http_api_sequences.h"
#include "sequence_store.h"
#include "config_store.h"
#include "http_util.h"
#include "ha_command.h"
#include "http_api_devices.h" /* remote_maps_lock */
#include "utf8_cut.h"
#include "bt_route.h"
#include "cJSON.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void send_seq_error(int client_fd, int code, const char *msg) {
    send_json_error(client_fd, code, msg);
    close(client_fd);
}

static int parse_delete_id(const char *query, const char *body, char *out, size_t out_sz) {
    out[0] = '\0';
    if (query && query[0]) {
        http_query_param(query, "id", out, out_sz);
        if (out[0]) return 1;
    }
    if (body && body[0]) {
        cJSON *p = cJSON_Parse(body);
        if (p) {
            const char *id = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(p, "id"));
            if (id && id[0]) snprintf(out, out_sz, "%s", id);
            cJSON_Delete(p);
            if (out[0]) return 1;
        }
    }
    return 0;
}

int http_api_sequences_handle(int client_fd, const char *method, const char *clean_path,
                              const char *query, const char *body, const char *req) {
    (void)req;

    /* GET /api/sequences (optional ?id=<id>) */
    if (strcmp(clean_path, "/api/sequences") == 0 && strcmp(method, "GET") == 0) {
        char id[SEQUENCE_ID_MAX] = {0};
        if (query && query[0]) http_query_param(query, "id", id, sizeof(id));

        if (id[0]) {
            cJSON *seq = sequence_store_get_copy(id);
            if (!seq) {
                if (sequence_store_init() != 0) send_seq_error(client_fd, 500, "sequences.json could not be read");
                else send_seq_error(client_fd, 404, "sequence not found");
                return 1;
            }
            cJSON *resp = cJSON_CreateObject();
            cJSON_AddBoolToObject(resp, "ok", 1);
            cJSON_AddItemToObject(resp, "sequence", seq);
            send_cjson_resp(client_fd, 200, resp);
            cJSON_Delete(resp);
            close(client_fd);
            return 1;
        }

        cJSON *doc = sequence_store_list_copy();
        if (!doc) {
            send_seq_error(client_fd, 500, "failed to read sequences");
            return 1;
        }
        cJSON_AddBoolToObject(doc, "ok", 1);
        send_cjson_resp(client_fd, 200, doc);
        cJSON_Delete(doc);
        close(client_fd);
        return 1;
    }

    /* POST /api/sequences (create or update) */
    if (strcmp(clean_path, "/api/sequences") == 0 && strcmp(method, "POST") == 0) {
        cJSON *in = (body && body[0]) ? cJSON_Parse(body) : NULL;
        if (!in || !cJSON_IsObject(in)) {
            cJSON_Delete(in);
            send_seq_error(client_fd, 400, "invalid JSON body");
            return 1;
        }

        /* a combine (3.11) moves the sequences to the new device under this lock */
        if (remote_maps_lock() != 0) {
            cJSON_Delete(in);
            send_seq_error(client_fd, 409, "the remote maps are being changed: try again");
            return 1;
        }
        cfg_snap_t *snap = NULL;
        const cJSON *devices_root = config_store_devices_acquire(&snap);
        char saved_id[SEQUENCE_ID_MAX] = {0};
        char err[192] = {0};
        cJSON *saved = NULL;
        int rc = sequence_store_save(in, devices_root, saved_id, sizeof(saved_id),
                                     &saved, err, sizeof(err));
        config_store_release(&snap);
        remote_maps_unlock();
        cJSON_Delete(in);

        if (rc != 0) {
            cJSON_Delete(saved);
            int code = (rc == -2) ? 409 : (rc == -1) ? 400 : 500;
            send_seq_error(client_fd, code, err[0] ? err : "failed to save sequence");
            return 1;
        }

        cJSON *resp = cJSON_CreateObject();
        cJSON_AddBoolToObject(resp, "ok", 1);
        cJSON_AddStringToObject(resp, "id", saved_id);
        if (saved) cJSON_AddItemToObject(resp, "sequence", saved);
        send_cjson_resp(client_fd, 200, resp);
        cJSON_Delete(resp);
        close(client_fd);
        return 1;
    }

    /* DELETE /api/sequences?id=<id> or POST /api/sequences/delete */
    if ((strcmp(clean_path, "/api/sequences") == 0 && strcmp(method, "DELETE") == 0) ||
        (strcmp(clean_path, "/api/sequences/delete") == 0 && strcmp(method, "POST") == 0)) {
        char id[SEQUENCE_ID_MAX] = {0};
        if (!parse_delete_id(query, body, id, sizeof(id))) {
            send_seq_error(client_fd, 400, "missing sequence id");
            return 1;
        }
        int found = 0;
        if (remote_maps_lock() != 0) {
            send_seq_error(client_fd, 409, "the remote maps are being changed: try again");
            return 1;
        }
        /* the map saves hold this one: none may land between the read and the write of a map here */
        if (config_store_lock_for_write() != 0) {
            remote_maps_unlock();
            send_seq_error(client_fd, 409, CATALOG_APPLYING_MSG);
            return 1;
        }
        int drc = sequence_store_delete(id, &found);
        int removed_refs = drc == 0 && found ? sequence_store_clean_map_refs(id, HARMONY_DIR) : 0;
        config_store_unlock();
        remote_maps_unlock();
        if (drc != 0) {
            send_seq_error(client_fd, 500, "failed to delete sequence");
            return 1;
        }
        if (!found) {
            send_seq_error(client_fd, 404, "sequence not found");
            return 1;
        }
        if (removed_refs > 0) {
            notify_rf_push_config();
            bt_route_send_all("reload_map");
        }
        cJSON *resp = cJSON_CreateObject();
        cJSON_AddBoolToObject(resp, "ok", 1);
        cJSON_AddStringToObject(resp, "id", id);
        cJSON_AddNumberToObject(resp, "removedBindings", removed_refs);
        send_cjson_resp(client_fd, 200, resp);
        cJSON_Delete(resp);
        close(client_fd);
        return 1;
    }

    /* POST /api/sequences/run */
    if (strcmp(clean_path, "/api/sequences/run") == 0 && strcmp(method, "POST") == 0) {
        cJSON *in = (body && body[0]) ? cJSON_Parse(body) : NULL;
        const char *id = in ? cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(in, "id")) : NULL;
        char seq_id[SEQUENCE_ID_MAX] = {0};
        if (id && id[0]) snprintf(seq_id, sizeof(seq_id), "%s", id);
        /* a remote's key or button that hub_rf or hub_btstack runs over this route: its Home Assistant
         * steps keep the origin (12.4), which only a Hub process on loopback names, as for /api/ir-send */
        ha_send_ctx_t hctx;
        char button[64] = "", peer[64] = "";
        const char *jorig = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(in, "origin"));
        int local = jorig && get_client_ip(client_fd, peer, sizeof(peer)) == 0 &&
                    (strcmp(peer, "127.0.0.1") == 0 || strcmp(peer, "::1") == 0);
        ha_ctx_init(&hctx, local ? ha_origin_from_name(jorig) : HA_ORIGIN_API);
        if (local) {
            const cJSON *jslot = cJSON_GetObjectItemCaseSensitive(in, "slot");
            if (hctx.origin == HA_ORIGIN_REMOTE && cJSON_IsNumber(jslot) && jslot->valueint > 0) hctx.slot = jslot->valueint;
            utf8_copy(button, sizeof(button), cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(in, "button")));
            hctx.button = button;
        }
        cJSON_Delete(in);
        if (!seq_id[0]) {
            send_seq_error(client_fd, 400, "missing sequence id");
            return 1;
        }

        char err[160] = {0};
        ha_send_ctx_t *hprev = ha_ctx_push(&hctx);
        int rc = sequence_store_run(seq_id, err, sizeof(err));
        ha_ctx_pop(hprev);
        if (rc != 0) {
            int code = sequence_store_run_status(rc);
            send_seq_error(client_fd, code, err[0] ? err : "failed to run sequence");
            return 1;
        }

        cJSON *resp = cJSON_CreateObject();
        cJSON_AddBoolToObject(resp, "ok", 1);
        cJSON_AddStringToObject(resp, "id", seq_id);
        send_cjson_resp(client_fd, 200, resp);
        cJSON_Delete(resp);
        close(client_fd);
        return 1;
    }

    return 0;
}
