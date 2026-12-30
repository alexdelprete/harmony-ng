/* The sliders and selects of plugin devices in hub_rf. See rf_plugin_controls.h. */
#include "rf_plugin_controls.h"
#include "cmd_control.h"
#include "plugin_command.h"
#include "plugin_mgr.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#define MANIFEST_MAX_BYTES 32768 /* an install takes no larger one (plugin_mgr.c) */

struct rf_plugin_manifest {
    struct rf_plugin_manifest *next;
    char id[64];
    struct stat file; /* all 0 while there is no manifest */
    cJSON *controls;  /* cmd_controls_of_manifest(), only while the devices are completed */
};

static void manifest_path(const char *id, char *path, size_t size) {
    snprintf(path, size, "%s/%s/manifest.json", HARMONY_PLUGINS_DIR, id);
}

/* An install puts a new file in place, an edit by hand changes its time or size */
static bool same_file(const struct stat *a, const struct stat *b) {
    return a->st_ino == b->st_ino && a->st_size == b->st_size && a->st_mtime == b->st_mtime &&
           a->st_mtim.tv_nsec == b->st_mtim.tv_nsec;
}

/* The parsed manifest, NULL when it is missing or no JSON. *file tells which file was read */
static cJSON *read_manifest(const char *id, struct stat *file) {
    char path[256];
    manifest_path(id, path, sizeof(path));
    memset(file, 0, sizeof(*file));
    FILE *f = fopen(path, "r");
    if (!f) return NULL;
    if (fstat(fileno(f), file) != 0) memset(file, 0, sizeof(*file));
    cJSON *manifest = NULL;
    char *text = file->st_size > 0 && file->st_size <= MANIFEST_MAX_BYTES ? malloc((size_t)file->st_size + 1) : NULL;
    if (text) {
        size_t length = fread(text, 1, (size_t)file->st_size, f);
        text[length] = '\0';
        manifest = cJSON_Parse(text);
        free(text);
    }
    fclose(f);
    return manifest;
}

/* The plugin's manifest in the list, read and added when it is not there yet. NULL: out of memory */
static rf_plugin_manifest_t *manifest_of(rf_plugin_manifest_t **list, const char *id) {
    for (rf_plugin_manifest_t *m = *list; m; m = m->next) {
        if (strcmp(m->id, id) == 0) return m;
    }
    rf_plugin_manifest_t *added = calloc(1, sizeof(*added));
    if (!added) return NULL;
    snprintf(added->id, sizeof(added->id), "%s", id);
    cJSON *manifest = read_manifest(id, &added->file);
    added->controls = cmd_controls_of_manifest(manifest, id);
    cJSON_Delete(manifest);
    added->next = *list;
    *list = added;
    return added;
}

/* Gives the command the fields of its control. Fields devices.json has of its own do not count: the
 * manifest is their only source. A plain command keeps its range. */
static void put_fields(cJSON *cmd, const cJSON *control) {
    if (!control) {
        cmd_control_strip_clone(cmd);
        return;
    }
    cmd_control_remove_fields(cmd);
    for (size_t f = 0; cmd_control_field_name(f); f++) {
        const cJSON *field = cmd_control_field(control, cmd_control_field_name(f));
        if (field) cJSON_AddItemToObject(cmd, cmd_control_field_name(f), cJSON_Duplicate(field, 1));
    }
}

static void complete_device(cJSON *dev, rf_plugin_manifest_t **list) {
    cJSON *cmd = NULL;
    cJSON_ArrayForEach(cmd, cJSON_GetObjectItemCaseSensitive(dev, "commands")) {
        char plugin_id[64], code[256];
        if (!cJSON_IsObject(cmd) || !plugin_command_code(dev, cmd, plugin_id, sizeof(plugin_id), code, sizeof(code)))
            continue;
        const rf_plugin_manifest_t *manifest = manifest_of(list, plugin_id);
        put_fields(cmd, manifest ? cmd_controls_find(manifest->controls, code) : NULL);
    }
}

rf_plugin_manifest_t *rf_plugin_controls_add(cJSON *devices) {
    rf_plugin_manifest_t *list = NULL;
    cJSON *array = cJSON_IsArray(devices) ? devices : cJSON_GetObjectItemCaseSensitive(devices, "devices");
    cJSON *dev = NULL;
    cJSON_ArrayForEach(dev, array) complete_device(dev, &list);
    /* the commands have their own copies: only what tells a change is kept */
    for (rf_plugin_manifest_t *m = list; m; m = m->next) {
        cJSON_Delete(m->controls);
        m->controls = NULL;
    }
    return list;
}

bool rf_plugin_is_control(const cJSON *dev, const cJSON *cmd) {
    return cJSON_IsObject(cmd) && !device_is_home_assistant(dev) && !device_command_is_macro(cmd) &&
           plugin_command_is(dev, cmd) && cmd_control_has_kind(cmd);
}

bool rf_plugin_has_controls(const cJSON *dev) {
    const cJSON *cmd = NULL;
    cJSON_ArrayForEach(cmd, cJSON_GetObjectItemCaseSensitive(dev, "commands")) {
        if (rf_plugin_is_control(dev, cmd)) return true;
    }
    return false;
}

bool rf_plugin_manifests_changed(const rf_plugin_manifest_t *manifests) {
    for (const rf_plugin_manifest_t *m = manifests; m; m = m->next) {
        char path[256];
        struct stat now;
        manifest_path(m->id, path, sizeof(path));
        if (stat(path, &now) != 0) memset(&now, 0, sizeof(now));
        if (!same_file(&m->file, &now)) return true;
    }
    return false;
}

void rf_plugin_manifests_free(rf_plugin_manifest_t *manifests) {
    while (manifests) {
        rf_plugin_manifest_t *next = manifests->next;
        cJSON_Delete(manifests->controls);
        free(manifests);
        manifests = next;
    }
}
