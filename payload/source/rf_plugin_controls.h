/* The sliders and selects of plugin devices in hub_rf (docs/PLUGINS.md "Sliders and selects"). Their
 * fields are only in the plugins' manifests, not in devices.json: this adds them to a device list
 * hub_rf has read, so a device's page finds them where it finds those of a HomeAssistant device. */
#ifndef RF_PLUGIN_CONTROLS_H
#define RF_PLUGIN_CONTROLS_H

#include <stdbool.h>
#include "cJSON.h"

/* The manifests a device list was completed from, to notice that one changed */
typedef struct rf_plugin_manifest rf_plugin_manifest_t;

/* Adds kind, stateField, range, step, unit and options to the commands in devices (the array, or the
 * object with "devices") that are a slider or select in their plugin's manifest. The list belongs to
 * the caller, so nothing here needs a lock. Returns the manifests looked at, also those that are
 * missing; NULL for none. The caller frees them with rf_plugin_manifests_free(). */
rf_plugin_manifest_t *rf_plugin_controls_add(cJSON *devices);

/* In a list rf_plugin_controls_add() completed: whether the command is a plugin's slider or select,
 * and whether the device has one. No for a HomeAssistant device: those are not a plugin's. */
bool rf_plugin_is_control(const cJSON *dev, const cJSON *cmd);
bool rf_plugin_has_controls(const cJSON *dev);

/* Whether one of the manifests was changed, removed or installed since: read the devices again */
bool rf_plugin_manifests_changed(const rf_plugin_manifest_t *manifests);
void rf_plugin_manifests_free(rf_plugin_manifest_t *manifests);

#endif
