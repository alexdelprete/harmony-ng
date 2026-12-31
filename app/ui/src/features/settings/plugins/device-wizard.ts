import { fillPattern } from '../../../lib/router/match';
import type { InstalledPlugin } from '../../../lib/services/types';
import { isRecord } from '../../../lib/util/guards';
import { configFields, type ConfigValue } from '../../devices/plugin-config';

/**
 * "Add device" from a plugin card (docs/UI_INVENTORY.md 15.03): the device wizard on the plugin's
 * device type (`device-new-plugin` in routes.ts).
 */
export function addDeviceHref(pluginId: string): string {
  return `#${fillPattern('/devices/new/plugin/:plugin', { plugin: pluginId })}`;
}

/** The plugin's own setup page (`settings-plugin-setup` in routes.ts). */
export function pluginSetupHref(pluginId: string): string {
  return `#${fillPattern('/settings/plugins/:plugin/setup', { plugin: pluginId })}`;
}

/** What setup pages found for a new device, by plugin: only in memory, as it can hold a key. */
const offered = new Map<string, Record<string, ConfigValue>>();

/**
 * Keeps the settings a plugin's setup page answered with (docs/PLUGINS.md, `device_config`) for the
 * device wizard. Only fields the plugin declares count; false when there is none.
 */
export function offerDeviceConfig(plugin: InstalledPlugin, raw: unknown): boolean {
  if (!isRecord(raw)) return false;
  const config: Record<string, ConfigValue> = {};
  for (const { key } of configFields(plugin)) {
    const value = raw[key];
    if (typeof value === 'boolean') config[key] = value;
    else if (typeof value === 'string' || typeof value === 'number') config[key] = String(value);
  }
  if (Object.keys(config).length === 0) return false;
  offered.set(plugin.id, config);
  return true;
}

/** The settings kept for the plugin's next device, once. */
export function takeDeviceConfig(pluginId: string): Record<string, ConfigValue> | undefined {
  const config = offered.get(pluginId);
  offered.delete(pluginId);
  return config;
}
