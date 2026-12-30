#ifndef SEQUENCE_STORE_H
#define SEQUENCE_STORE_H

#include "cJSON.h"
#include "hw_macro.h"
#include <stddef.h>

#define HARMONY_SEQUENCES_FILE "/data/harmony/sequences.json"
#define SEQUENCE_MAX_COUNT     64
#define SEQUENCE_MAX_STEPS     HW_MACRO_MAX_STEPS /* 32 */
#define SEQUENCE_DELAY_MAX_MS  60000
#define SEQUENCE_HOLD_MAX_MS   10000
#define SEQUENCE_ID_MAX        64
#define SEQUENCE_NAME_MAX      128
#define SEQUENCE_FILE_MAX_BYTES 262144

#ifdef __cplusplus
extern "C" {
#endif

/* Override file path (for host unit tests). Pass NULL to reset to default. */
void sequence_store_set_path(const char *path);

/* Register a callback invoked (outside lock) whenever sequences.json changes. */
void sequence_store_set_change_listener(void (*fn)(void));

/* Drop the in-memory cache so the next read reloads from disk. */
void sequence_store_invalidate_cache(void);

/* The file was rewritten by the Hub itself (a combine): read again, and the listener told. */
void sequence_store_file_replaced(void);

/* Load sequences from disk if not cached. Returns 0 on success (missing file = empty list; a damaged
 * one is kept as sequences.json.corrupt-<time>), -1 when the file cannot be read. */
int sequence_store_init(void);

/* Deep copy of the full {"version":1,"sequences":[...]} document. Caller frees with cJSON_Delete. */
cJSON *sequence_store_list_copy(void);

/* Deep copy of a single sequence object by id, or NULL if not found. Caller frees. */
cJSON *sequence_store_get_copy(const char *id);

/* Validate a sequence object against devices_root (may be NULL only if caller skips device checks?
 * No: devices_root is required so missing devices/commands and macro nesting are always rejected).
 * Also checks normalized steps into optional out_normalized (caller frees if non-NULL).
 * Returns 0 if valid, -1 on validation error (message written to err_buf). */
int sequence_store_validate(const cJSON *seq_in, const cJSON *devices_root,
                            cJSON **out_normalized, char *err_buf, size_t err_sz);

/* Create or update a sequence atomically.
 * Returns:
 *   0 = saved (assigned/kept id written to out_id if provided, canonical object to *out_saved if non-NULL)
 *  -1 = validation error (message in err_buf)
 *  -2 = no room: SEQUENCE_MAX_COUNT sequences, or a file of SEQUENCE_FILE_MAX_BYTES
 *  -3 = I/O or memory error, or a file that cannot be read now (nothing is saved over it) */
int sequence_store_save(const cJSON *seq_in, const cJSON *devices_root,
                        char *out_id, size_t out_id_sz,
                        cJSON **out_saved, char *err_buf, size_t err_sz);

/* Delete a sequence by id atomically.
 * Sets *found = 1 if deleted, 0 if not found. Returns 0 on success (including not-found), -1 on I/O error. */
int sequence_store_delete(const char *id, int *found);

/* Convert a stored sequence JSON object into hw_macro_step_t array.
 * Returns number of steps parsed (>0), or 0 on error/empty/recursive step. */
int sequence_store_parse_steps(const cJSON *seq_obj, hw_macro_step_t *out, int max);

/* Start running a stored sequence by id via hw_macro_start_global().
 * Returns: 0 started, -1 not found, -2 invalid/empty steps, -3 runner queue full, -4 the file cannot be read. */
int sequence_store_run(const char *id, char *err_buf, size_t err_sz);

/* The HTTP status of what sequence_store_run() returned */
int sequence_store_run_status(int rc);

/* Append {"type":"sequence","id":"...","name":"..."} to users for each sequence referencing dev_id.
 * Returns count appended. */
int sequence_store_device_users(const char *dev_id, cJSON *users);

/* Check whether a JSON object (e.g. a sequences.json backup payload) has a valid top-level shape.
 * Does not require every device to exist (backup restore may run alongside devices.json restore). */
int sequence_store_backup_shape_ok(const cJSON *root, char *err_buf, size_t err_sz);

/* Remove dangling references to seq_id from remote slot maps and bt_remote_map.
 * Returns total number of bindings removed. The caller holds config_store_lock_for_write(), as the map
 * saves do. */
int sequence_store_clean_map_refs(const char *seq_id, const char *harmony_dir);

#ifdef __cplusplus
}
#endif

#endif /* SEQUENCE_STORE_H */
