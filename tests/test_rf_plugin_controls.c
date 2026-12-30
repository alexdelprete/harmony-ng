/*
 * test_rf_plugin_controls.c - hub_rf adds the sliders and selects of the plugins' manifests to its
 * device list (rf_plugin_controls.c), and notices a manifest that was changed, broken, removed or
 * installed since. Built with -DHARMONY_PLUGIN_ROOT, a folder of its own.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "cJSON.h"
#include "plugin_mgr.h"
#include "rf_plugin_controls.h"

static int s_failures;

static void check(int ok, const char *what) {
    printf("  [%s] %s\n", ok ? "ok" : "FAIL", what);
    if (!ok) s_failures++;
}

/* Puts the manifest in place with a rename, as an install does */
static void install(const char *id, const char *manifest) {
    char dir[200], path[256], new_path[256];
    snprintf(dir, sizeof(dir), "%s/%s", HARMONY_PLUGINS_DIR, id);
    mkdir(dir, 0755);
    snprintf(path, sizeof(path), "%s/manifest.json", dir);
    snprintf(new_path, sizeof(new_path), "%s/manifest.new", dir);
    FILE *f = fopen(new_path, "w");
    if (!f || fputs(manifest, f) < 0 || fclose(f) != 0 || rename(new_path, path) != 0) {
        perror(path);
        exit(1);
    }
}

static void uninstall(const char *id) {
    char path[256];
    snprintf(path, sizeof(path), "%s/%s/manifest.json", HARMONY_PLUGINS_DIR, id);
    if (unlink(path) != 0) perror(path);
}

#define MANIFEST(commands) "{\"id\": \"ac\", \"version\": \"1\", \"device_definition\": {\"default_commands\": [" commands "]}}"
#define TEMPERATURE "{\"name\": \"Temperature\", \"kind\": \"slider\", \"range\": [16, 30], \"step\": 0.5, \"unit\": \"\\u00b0C\"}"
#define MODE "{\"name\": \"Mode\", \"kind\": \"select\", \"stateField\": \"mode\", \"options\": [\"Auto\", \"Cool\"]}"
#define VOLUME "{\"name\": \"Volume\", \"range\": [0, 40]}"

/* The device 1 has a renamed slider, a select without a keyCode, a plain command with a range, and
 * one whose kind and options only devices.json claims. 2 is an infrared device with a "kind" of its
 * own, 3 a Combined one, 4 a HomeAssistant one, 5 of a plugin that is not installed. */
static const char k_devices[] =
    "{\"devices\": ["
    "{\"id\": \"1\", \"name\": \"AC\", \"type\": \"plugin:ac\", \"commands\": ["
    "{\"name\": \"Warmth\", \"keyCode\": \"PLUGIN:ac:Temperature\", \"range\": [0, 5]},"
    "{\"name\": \"Mode\"},"
    "{\"name\": \"Volume\", \"keyCode\": \"PLUGIN:ac:Volume\", \"range\": [0, 40]},"
    "{\"name\": \"Old\", \"keyCode\": \"PLUGIN:ac:Old\", \"kind\": \"select\", \"options\": [\"a\"]},"
    "{\"name\": \"Mode\", \"macroSteps\": []}]},"
    "{\"id\": \"2\", \"name\": \"TV\", \"type\": \"IR\", \"commands\": [{\"name\": \"Mode\", \"kind\": \"x\"}, \"text\"]},"
    "{\"id\": \"3\", \"name\": \"Both\", \"type\": \"Combined\", \"transports\": [\"ir\", \"plugin\"], \"plugins\": [\"ac\"],"
    " \"commands\": [{\"name\": \"Mode\", \"transport\": \"ir\"},"
    "{\"name\": \"Mode\", \"transport\": \"plugin\", \"keyCode\": \"PLUGIN:ac:Mode\"}]},"
    "{\"id\": \"4\", \"name\": \"Lamp\", \"type\": \"HomeAssistant\", \"ha\": {\"key\": \"light.x\"},"
    " \"commands\": [{\"name\": \"Level\", \"kind\": \"slider\", \"stateField\": \"level\"}]},"
    "{\"id\": \"5\", \"name\": \"Gone\", \"type\": \"plugin:gone\", \"commands\": [{\"name\": \"Level\"}]}]}";

static const cJSON *command(const cJSON *root, int dev, int cmd) {
    const cJSON *devices = cJSON_IsArray(root) ? root : cJSON_GetObjectItem(root, "devices");
    return cJSON_GetArrayItem(cJSON_GetObjectItem(cJSON_GetArrayItem(devices, dev), "commands"), cmd);
}

/* 1 when the command is exactly the JSON text, whatever the order of its fields */
static int is(const cJSON *cmd, const char *text) {
    cJSON *want = cJSON_Parse(text);
    int same = want && cJSON_Compare(cmd, want, 1);
    cJSON_Delete(want);
    return same;
}

#define SLIDER_ADDED "{\"name\": \"Warmth\", \"keyCode\": \"PLUGIN:ac:Temperature\", \"kind\": \"slider\", " \
                     "\"range\": [16, 30], \"step\": 0.5, \"unit\": \"\\u00b0C\"}"
#define SELECT_ADDED "{\"name\": \"Mode\", \"kind\": \"select\", \"stateField\": \"mode\", \"options\": [\"Auto\", \"Cool\"]}"

static void test_fields(void) {
    printf("the fields come from the manifest\n");
    install("ac", MANIFEST(TEMPERATURE "," MODE "," VOLUME));
    cJSON *root = cJSON_Parse(k_devices);
    rf_plugin_manifest_t *manifests = rf_plugin_controls_add(root);
    check(is(command(root, 0, 0), SLIDER_ADDED), "a renamed slider, in place of the range devices.json had");
    check(is(command(root, 0, 1), SELECT_ADDED), "a select without a keyCode, found by its name");
    check(is(command(root, 0, 2), "{\"name\": \"Volume\", \"keyCode\": \"PLUGIN:ac:Volume\", \"range\": [0, 40]}"),
          "a plain command keeps its range");
    check(is(command(root, 0, 3), "{\"name\": \"Old\", \"keyCode\": \"PLUGIN:ac:Old\"}"),
          "a kind only devices.json claims is dropped");
    check(is(command(root, 0, 4), "{\"name\": \"Mode\", \"macroSteps\": []}"), "a sequence stays one");
    check(is(command(root, 1, 0), "{\"name\": \"Mode\", \"kind\": \"x\"}") && cJSON_IsString(command(root, 1, 1)),
          "an infrared device is left alone");
    check(is(command(root, 2, 0), "{\"name\": \"Mode\", \"transport\": \"ir\"}"), "so is a Combined device's infrared command");
    check(cJSON_GetObjectItem(command(root, 2, 1), "options") != NULL, "its plugin command gets the fields");
    check(is(command(root, 3, 0), "{\"name\": \"Level\", \"kind\": \"slider\", \"stateField\": \"level\"}"),
          "a HomeAssistant device keeps its own");
    check(is(command(root, 4, 0), "{\"name\": \"Level\"}"), "no fields without the plugin");
    check(!rf_plugin_manifests_changed(manifests), "nothing changed since");
    rf_plugin_manifests_free(manifests);
    cJSON_Delete(root);
}

/* The manifests of a new device list, whose fields are not looked at */
static rf_plugin_manifest_t *look(void) {
    cJSON *root = cJSON_Parse(k_devices);
    rf_plugin_manifest_t *manifests = rf_plugin_controls_add(root);
    cJSON_Delete(root);
    return manifests;
}

static int select_is_there(void) {
    cJSON *root = cJSON_Parse(k_devices);
    rf_plugin_manifests_free(rf_plugin_controls_add(root));
    int there = cJSON_GetObjectItem(command(root, 0, 1), "kind") != NULL;
    cJSON_Delete(root);
    return there;
}

static void test_changes(void) {
    printf("a manifest that changes\n");
    rf_plugin_manifest_t *manifests = look();
    install("ac", MANIFEST(TEMPERATURE "," MODE "," VOLUME));
    check(rf_plugin_manifests_changed(manifests), "the same text installed again is another file");
    rf_plugin_manifests_free(manifests);

    manifests = look();
    install("ac", "{\"id\": \"ac\", ");
    check(rf_plugin_manifests_changed(manifests) && !select_is_there(), "a broken one gives plain commands");
    rf_plugin_manifests_free(manifests);

    manifests = look();
    check(!rf_plugin_manifests_changed(manifests), "and is not read again and again");
    install("ac", MANIFEST(MODE));
    check(rf_plugin_manifests_changed(manifests) && select_is_there(), "a repaired one is read");
    rf_plugin_manifests_free(manifests);

    manifests = look();
    uninstall("ac");
    check(rf_plugin_manifests_changed(manifests) && !select_is_there(), "a removed plugin gives plain commands");
    rf_plugin_manifests_free(manifests);

    manifests = look();
    check(!rf_plugin_manifests_changed(manifests), "a missing one is no change");
    install("ac", MANIFEST(MODE));
    check(rf_plugin_manifests_changed(manifests) && select_is_there(), "a plugin installed later is read");
    rf_plugin_manifests_free(manifests);
}

static void test_refused_and_empty(void) {
    printf("entries that break a rule, lists without a plugin\n");
    install("ac", MANIFEST("{\"name\": \"Mode\", \"kind\": \"select\", \"options\": []}"));
    check(!select_is_there(), "a select without options is a plain command");

    /* larger than an install takes: not read */
    char *large = malloc(40001);
    memset(large, ' ', 40000);
    large[40000] = '\0';
    memcpy(large, MANIFEST(MODE), strlen(MANIFEST(MODE)));
    install("ac", large);
    free(large);
    check(!select_is_there(), "a manifest over 32 KB is not read");

    install("ac", MANIFEST(MODE));
    cJSON *array = cJSON_Parse("[{\"id\": \"1\", \"plugin\": \"ac\", \"commands\": [{\"name\": \"Mode\"}]}]");
    rf_plugin_manifests_free(rf_plugin_controls_add(array));
    check(is(command(array, 0, 0), SELECT_ADDED), "a list without the object around it");
    cJSON_Delete(array);

    cJSON *none = cJSON_Parse("{\"devices\": [{\"id\": \"2\", \"type\": \"IR\", \"commands\": [{\"name\": \"Mode\"}]}, {\"id\": \"6\"}]}");
    check(rf_plugin_controls_add(none) == NULL && rf_plugin_controls_add(NULL) == NULL, "no plugin device, no manifest");
    check(!rf_plugin_manifests_changed(NULL), "and nothing that could change");
    cJSON_Delete(none);
}

int main(void) {
    if (system("rm -rf '" HARMONY_PLUGIN_ROOT "' && mkdir -p '" HARMONY_PLUGINS_DIR "'") != 0) return 1;
    test_fields();
    test_changes();
    test_refused_and_empty();
    if (system("rm -rf '" HARMONY_PLUGIN_ROOT "'") != 0) return 1;
    if (s_failures) {
        printf("[-] test_rf_plugin_controls: %d failed\n", s_failures);
        return 1;
    }
    printf("[+] test_rf_plugin_controls: OK\n");
    return 0;
}
