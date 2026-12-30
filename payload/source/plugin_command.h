#ifndef PLUGIN_COMMAND_H
#define PLUGIN_COMMAND_H

/* Which plugin a command of a device goes to, and its code there. hub_daemon asks it to send a
 * command, hub_rf to find the command's slider or select in the manifest (rf_plugin_controls.h). */

#include "cJSON.h"
#include "net_device.h"
#include "plugin_mgr.h"

#include <stdio.h>
#include <strings.h>

/* The command goes to a plugin: by its transport on a Combined device, else by the device or the keyCode */
static inline int plugin_command_is(const cJSON *dev, const cJSON *cmd) {
    if (device_is_combined(dev)) return device_command_transport(dev, cmd) == DEV_TR_PLUGIN;
    const cJSON *kc = cJSON_GetObjectItemCaseSensitive(cmd, "keyCode");
    if (!cJSON_IsString(kc)) kc = cJSON_GetObjectItemCaseSensitive(cmd, "raw");
    return plugin_mgr_device_plugin_id(dev, NULL, 0) ||
           (cJSON_IsString(kc) && strncasecmp(kc->valuestring, "PLUGIN:", 7) == 0);
}

/* Where a command of a plugin device goes: 1 with the plugin's id and the code its manifest entry
 * has (keyCode, else raw, else PLUGIN:<id>:<name>), 0 for a sequence and every other command */
static inline int plugin_command_code(const cJSON *dev, const cJSON *cmd, char *plugin_id, size_t id_size,
                                      char *code, size_t code_size) {
    if (!cmd || device_command_is_macro(cmd) || !plugin_command_is(dev, cmd)) return 0;
    if (!device_command_plugin_id(dev, cmd, plugin_id, id_size)) return 0;
    const char *stored = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(cmd, "keyCode"));
    if (!stored || !stored[0]) stored = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(cmd, "raw"));
    const char *name = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(cmd, "name"));
    if (stored && stored[0]) snprintf(code, code_size, "%s", stored);
    else snprintf(code, code_size, "PLUGIN:%s:%s", plugin_id, name ? name : "");
    return 1;
}

#endif
