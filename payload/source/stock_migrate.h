#ifndef STOCK_MIGRATE_H
#define STOCK_MIGRATE_H

#include <stddef.h>
#include "cJSON.h"
#include "remote_slots.h"

#ifdef __cplusplus
extern "C" {
#endif

/* The stock files, parsed, and what the Hub has now. Only device_list is required. */
typedef struct {
    const cJSON *device_list;    /* DeviceList.json */
    const cJSON *activity_list;  /* ActivityList.json: without it no activities and no remote maps */
    const cJSON *map_list;       /* MapList.json */
    const cJSON *context;        /* Context.json, for the time zone */
    const cJSON *hub_devices;    /* the Hub's devices.json: in replace mode only its Home Assistant
                                    devices count, whose names and ids stay theirs */
    const cJSON *hub_activities; /* the Hub's activities.json, for merge */
    const cJSON *retired_ids;    /* ids that named a Home Assistant device: never given out */
    int merge;                   /* keep the Hub's devices, activities and maps, add what is new */
} stock_migrate_in_t;

typedef struct {
    cJSON *devices;                       /* {"devices": [...]} */
    cJSON *activities;                    /* {"activities": [...]} */
    cJSON *remote_maps[REMOTE_SLOT_MAX];  /* NULL if none for that slot (0-based index = slot-1) */
    int remote_map_count;
    char timezone[64];                    /* canonical Hub IANA name, or "" if none/unknown */
    cJSON *warnings;                      /* array of warning strings */
    int dropped_commands;
    int device_count;                     /* devices in the result, without those of Home Assistant */
    int activity_count;                   /* total activities in result */
    int added_devices;
    int added_activities;
    int skipped_devices;
    int skipped_activities;
} stock_migrate_result_t;

/*
 * Convert stock Logitech JSON files into the Hub's own (docs/API.md 9.4). In merge mode the result
 * holds the Hub's devices and activities too. One call at a time.
 *
 * 0 on success (free out with stock_migrate_result_free()), -1 when the files are not valid (the
 * reason in err), -2 out of memory.
 */
int stock_migrate_run(const stock_migrate_in_t *in, stock_migrate_result_t *out, char *err, size_t err_sz);

/*
 * Merge a migrated remote map (src) into an existing remote map (existing).
 * Existing activity/device entries are kept; only missing activity/device ids from src
 * are added. Returns a newly allocated cJSON object (caller frees), or NULL on error.
 */
cJSON *stock_migrate_merge_remote_map(const cJSON *existing, const cJSON *src);

void stock_migrate_result_free(stock_migrate_result_t *res);

#ifdef __cplusplus
}
#endif

#endif /* STOCK_MIGRATE_H */
