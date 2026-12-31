import type { MessageKey } from '../../../lib/i18n/index.svelte';
import type { Device } from '../../../lib/services/types';

/** The Hub's default template (hub_mqtt.c, `mqtt_dispatch_command`). */
const DEFAULT_TEMPLATE = '{root}/button/{device}/{command}';
const BASE = ['{base_topic}', '{baseTopic}', '{base}', '{root}'];
const DEVICE = ['{device_id}', '{deviceId}', '{device}', '{deviceName}'];
const COMMAND = ['{command}', '{button}'];
/** The pulse the Hub gives a device without `mqttPulseMs` (docs/API.md 8.1). */
export const MQTT_PULSE_MS = 1000;
/** The Hub's bounds (payload/source/cmd_mqtt.h). */
export const MQTT_MAX_BYTES = { topic: 255, payload: 2048 } as const;
export const MQTT_PULSE_LIMITS = { min: 1, max: 60000 } as const;

export type MqttMode = 'auto' | 'publish' | 'pulse';

const utf8Bytes = (text: string): number => new TextEncoder().encode(text).length;

/** Puts the value in place of the first spelling the template holds, once, as the Hub's `replace_token`. */
function replaceToken(text: string, names: readonly string[], value: string): string {
  const name = names.find((spelling) => text.includes(spelling));
  if (name === undefined) return text;
  const at = text.indexOf(name);
  return text.slice(0, at) + value + text.slice(at + name.length);
}

/**
 * Expands `{base_topic}`, `{device}`, and `{command}` placeholders matching `hub_mqtt.c`.
 * Only topics prepend `baseTopic` when the template starts with `/`.
 */
export function expandMqttTemplate(
  template: string,
  baseTopic: string,
  deviceName: string,
  command: string,
  isTopic: boolean,
): string {
  let out = template;
  if (BASE.some((name) => out.includes(name))) out = replaceToken(out, BASE, baseTopic);
  else if (isTopic && out.startsWith('/')) out = baseTopic + out;
  out = replaceToken(out, DEVICE, deviceName);
  return replaceToken(out, COMMAND, command);
}

/**
 * The topic a command of an MQTT device publishes on (docs/API.md 8.1): the command's override,
 * else the device's template, else the default.
 */
export function mqttTopic(
  device: Device,
  baseTopic: string,
  command: string,
  override?: string,
): string {
  const pattern =
    override || (typeof device.mqttTopic === 'string' && device.mqttTopic) || DEFAULT_TEMPLATE;
  return expandMqttTemplate(pattern, baseTopic, device.name || device.id, command, true);
}

/** Validation message for an optional per-command MQTT topic override. */
export function mqttTopicProblem(topic: string): MessageKey | null {
  if (topic === '') return null;
  if (utf8Bytes(topic) > MQTT_MAX_BYTES.topic) return 'command_add.mqtt_topic_too_long';
  if (/[+#]/.test(topic)) return 'command_add.mqtt_topic_wildcard';
  if (
    [...topic].some((ch) => {
      const c = ch.charCodeAt(0);
      return c < 0x20 || c === 0x7f;
    })
  ) {
    return 'command_add.mqtt_bad_chars';
  }
  return null;
}

/** Validation message for an optional MQTT payload or off-payload. */
export function mqttPayloadProblem(payload: string): MessageKey | null {
  if (utf8Bytes(payload) > MQTT_MAX_BYTES.payload) return 'command_add.mqtt_payload_too_long';
  if (
    [...payload].some((ch) => {
      const c = ch.charCodeAt(0);
      return c === 0x7f || (c < 0x20 && c !== 0x09 && c !== 0x0a && c !== 0x0d);
    })
  ) {
    return 'command_add.mqtt_bad_chars';
  }
  return null;
}

/** Validation message for an optional per-command MQTT pulse duration (blank uses device default). */
export function mqttPulseProblem(pulseMs: string | number): MessageKey | null {
  const raw = String(pulseMs).trim();
  if (raw === '') return null;
  const n = Number(raw);
  if (!Number.isInteger(n) || n < MQTT_PULSE_LIMITS.min || n > MQTT_PULSE_LIMITS.max) {
    return 'command_add.mqtt_pulse_range';
  }
  return null;
}

/** Resolves effective publish/pulse mode matching `hub_mqtt.c`. */
export function effectiveMqttMode(mode: MqttMode, hasPayload: boolean): 'publish' | 'pulse' {
  if (mode === 'publish' || mode === 'pulse') return mode;
  return hasPayload ? 'publish' : 'pulse';
}

/** The pulse of the device's commands, in milliseconds. */
export function mqttPulseMs(device: Device): number {
  const pulse = Number(device.mqttPulseMs);
  return Number.isInteger(pulse) && pulse > 0 ? pulse : MQTT_PULSE_MS;
}

/** Common commands of an MQTT device (legacy `#addModeMqtt`), as names to start from. */
export const MQTT_ACTIONS: readonly string[] = [
  'PowerToggle',
  'PowerOn',
  'PowerOff',
  'VolumeUp',
  'VolumeDown',
  'Mute',
  'Play',
  'Pause',
  'ChannelUp',
  'ChannelDown',
  'Select',
  'LightOn',
  'LightOff',
];
