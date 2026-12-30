/* test_stock_migrate.c - payload/source/stock_migrate.c on files, for test_stock_migrate.py
 *
 * test_stock_migrate <in.json>: the members of stock_migrate_in_t as one object, or an array of
 * {"map": ..., "into": ...} for stock_migrate_merge_remote_map(). Prints the result as JSON. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "stock_migrate.h"

static void show(cJSON *j) {
    char *text = cJSON_PrintUnformatted(j);
    puts(text);
    free(text);
    cJSON_Delete(j);
}

int main(int argc, char **argv) {
    FILE *f = argc > 1 ? fopen(argv[1], "rb") : NULL;
    if (!f) return 2;
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    rewind(f);
    char *text = calloc(1, (size_t)size + 1);
    if (fread(text, 1, (size_t)size, f) != (size_t)size) return 2;
    fclose(f);
    cJSON *in_j = cJSON_Parse(text);
    free(text);
    if (!in_j) return 2;
#define MEMBER(name) .name = cJSON_GetObjectItemCaseSensitive(in_j, #name)
    if (cJSON_HasObjectItem(in_j, "map")) {
        show(stock_migrate_merge_remote_map(cJSON_GetObjectItemCaseSensitive(in_j, "into"), cJSON_GetObjectItemCaseSensitive(in_j, "map")));
        cJSON_Delete(in_j);
        return 0;
    }
    stock_migrate_in_t in = { MEMBER(device_list), MEMBER(activity_list), MEMBER(map_list), MEMBER(context),
                              MEMBER(hub_devices), MEMBER(hub_activities), MEMBER(retired_ids),
                              .merge = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(in_j, "merge")) };
    stock_migrate_result_t res;
    char err[256] = "";
    int rc = stock_migrate_run(&in, &res, err, sizeof(err));
    cJSON *out = cJSON_CreateObject();
    cJSON_AddNumberToObject(out, "rc", rc);
    cJSON_AddStringToObject(out, "error", err);
    if (rc == 0) {
        cJSON *maps = cJSON_AddArrayToObject(out, "maps");
        for (int i = 0; i < REMOTE_SLOT_MAX; i++) {
            if (res.remote_maps[i]) cJSON_AddItemToArray(maps, res.remote_maps[i]);
            res.remote_maps[i] = NULL;
        }
        cJSON_AddItemToObject(out, "devices", res.devices);
        cJSON_AddItemToObject(out, "activities", res.activities);
        cJSON_AddItemToObject(out, "warnings", res.warnings);
        res.devices = res.activities = res.warnings = NULL;
        cJSON_AddStringToObject(out, "timezone", res.timezone);
        cJSON_AddNumberToObject(out, "added_devices", res.added_devices);
        cJSON_AddNumberToObject(out, "added_activities", res.added_activities);
        cJSON_AddNumberToObject(out, "skipped_devices", res.skipped_devices);
        cJSON_AddNumberToObject(out, "skipped_activities", res.skipped_activities);
        cJSON_AddNumberToObject(out, "dropped_commands", res.dropped_commands);
        stock_migrate_result_free(&res);
    }
    cJSON_Delete(in_j);
    show(out);
    return 0;
}
