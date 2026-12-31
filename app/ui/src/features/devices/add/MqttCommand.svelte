<script lang="ts">
  import Button from '../../../lib/components/Button.svelte';
  import CodeBlock from '../../../lib/components/CodeBlock.svelte';
  import SelectField from '../../../lib/components/SelectField.svelte';
  import TextField from '../../../lib/components/TextField.svelte';
  import { formatNumber, t, type MessageKey } from '../../../lib/i18n/index.svelte';
  import { getRouter, guardUnsavedChanges } from '../../../lib/router/router.svelte';
  import type { CommandFields } from '../../../lib/services/commands';
  import type { MqttPulse } from '../../../lib/services/mqtt';
  import type { Device } from '../../../lib/services/types';
  import { nameKey, type TransportChoice } from '../devices';
  import { nameInSlot } from './add-command';
  import CreatorStatus from './CreatorStatus.svelte';
  import {
    effectiveMqttMode,
    expandMqttTemplate,
    MQTT_ACTIONS,
    mqttPayloadProblem,
    mqttPulseMs,
    mqttPulseProblem,
    mqttTopic,
    mqttTopicProblem,
    type MqttMode,
  } from './mqtt-topic';
  import { CreatorRequest } from './request.svelte';
  import Suggestions from './Suggestions.svelte';

  /**
   * An MQTT command (UI_INVENTORY 7.4.07, legacy `#addModeMqtt`): a name, optional topic override,
   * delivery mode (auto / publish once / pulse), optional custom payload, off payload, pulse
   * duration, QoS (0 or 1), and retain flag, with a live preview, test publish and save.
   */
  interface Props {
    device: Device;
    choice: TransportChoice;
    /** The Hub's base topic, while it is known. */
    baseTopic: string | null;
    /** Publishes one test message/pulse; resolves to what the status line says. */
    test: (pulse: Omit<MqttPulse, 'deviceId' | 'device'>) => Promise<string>;
    add: (fields: CommandFields) => Promise<string>;
  }

  let { device, choice, baseTopic, test, add }: Props = $props();

  let name = $state('');
  let topicOverride = $state('');
  let mode = $state<MqttMode>('auto');
  let customPayload = $state(false);
  let payload = $state('');
  let offPayload = $state('');
  let pulseMsText = $state<string | number>('');
  let qos = $state<'0' | '1'>('0');
  let retain = $state(false);
  let checked = $state(false);
  const request = new CreatorRequest();
  const router = getRouter();

  const resolvedBase = $derived(baseTopic ?? '{base_topic}');
  const resolvedCmd = $derived(name.trim() || '{command}');
  const resolvedDev = $derived(device.name || device.id);
  const resolvedMode = $derived(effectiveMqttMode(mode, customPayload));
  const resolvedPulseMs = $derived.by(() => {
    const raw = String(pulseMsText ?? '').trim();
    const n = raw ? Number(raw) : NaN;
    return Number.isInteger(n) && n > 0 ? n : mqttPulseMs(device);
  });
  const topic = $derived(
    mqttTopic(device, resolvedBase, resolvedCmd, topicOverride.trim() || undefined),
  );
  const previewPayload = $derived(
    customPayload
      ? expandMqttTemplate(payload, resolvedBase, resolvedDev, resolvedCmd, false)
      : resolvedMode === 'pulse'
        ? '1'
        : '',
  );
  const previewOffPayload = $derived(
    offPayload !== ''
      ? expandMqttTemplate(offPayload, resolvedBase, resolvedDev, resolvedCmd, false)
      : '0',
  );
  const previewRetain = $derived(retain ? t('command_add.mqtt_preview_retain') : '');

  const nameProblem = $derived.by((): MessageKey | null => {
    if (!checked) return null;
    if (nameKey(name) === '') return 'commands.name_required';
    return nameInSlot(device, choice, name) ? 'commands.name_taken' : null;
  });
  const topicIssue = $derived(checked ? mqttTopicProblem(topicOverride.trim()) : null);
  const payloadIssue = $derived(checked && customPayload ? mqttPayloadProblem(payload) : null);
  const offIssue = $derived(
    checked && resolvedMode === 'pulse' ? mqttPayloadProblem(offPayload) : null,
  );
  const pulseIssue = $derived(
    checked && resolvedMode === 'pulse' ? mqttPulseProblem(pulseMsText) : null,
  );
  const hasProblems = $derived(
    Boolean(nameProblem || topicIssue || payloadIssue || offIssue || pulseIssue),
  );

  guardUnsavedChanges(
    () =>
      name.trim() !== '' ||
      topicOverride.trim() !== '' ||
      customPayload ||
      mode !== 'auto' ||
      offPayload !== '' ||
      String(pulseMsText ?? '').trim() !== '' ||
      qos !== '0' ||
      retain,
  );

  function buildTestPulse(): Omit<MqttPulse, 'deviceId' | 'device'> {
    const trimmedTopic = topicOverride.trim();
    const rawPulse = String(pulseMsText ?? '').trim();
    return {
      command: name.trim(),
      ...(trimmedTopic && { topic: trimmedTopic }),
      ...(mode !== 'auto' && { mode }),
      ...(customPayload && { payload }),
      ...(resolvedMode === 'pulse' && offPayload !== '' && { offPayload }),
      pulseMs:
        rawPulse !== '' && Number.isInteger(Number(rawPulse))
          ? Number(rawPulse)
          : mqttPulseMs(device),
      ...(qos === '1' && { qos: 1 as const }),
      ...(retain && { retain: true }),
    };
  }

  function publish(): void {
    checked = true;
    if (
      nameKey(name) === '' ||
      mqttTopicProblem(topicOverride.trim()) ||
      (customPayload && mqttPayloadProblem(payload)) ||
      (resolvedMode === 'pulse' && mqttPayloadProblem(offPayload)) ||
      (resolvedMode === 'pulse' && mqttPulseProblem(pulseMsText))
    ) {
      return;
    }
    void request.run(() => test(buildTestPulse()));
  }

  async function save(): Promise<void> {
    checked = true;
    if (hasProblems) return;
    const trimmed = name.trim();
    const trimmedTopic = topicOverride.trim();
    const rawPulse = String(pulseMsText ?? '').trim();
    const fields: CommandFields = {
      name: trimmed,
      raw: `G:MQTT:${trimmed}`,
      ...(trimmedTopic && { mqttTopic: trimmedTopic }),
      ...(mode !== 'auto' && { mqttMode: mode }),
      ...(customPayload && { mqttPayload: payload }),
      ...(resolvedMode === 'pulse' && offPayload !== '' && { mqttOffPayload: offPayload }),
      ...(resolvedMode === 'pulse' && rawPulse !== '' && { mqttPulseMs: Number(rawPulse) }),
      ...(qos === '1' && { mqttQos: 1 as const }),
      ...(retain && { mqttRetain: true }),
    };
    if (await request.run(() => add(fields))) {
      name = '';
      topicOverride = '';
      mode = 'auto';
      customPayload = false;
      payload = '';
      offPayload = '';
      pulseMsText = '';
      qos = '0';
      retain = false;
      checked = false;
      // Leaving was asked for while the save ran: nothing is unsaved any more.
      if (router.leavePending) router.confirmLeave();
    }
  }
</script>

<form
  onsubmit={(event) => {
    event.preventDefault();
    void save();
  }}
>
  <Suggestions
    label={t('command_add.mqtt_actions')}
    names={MQTT_ACTIONS}
    onpick={(picked) => (name = picked)}
  />
  <TextField
    label={t('commands.name_label')}
    error={nameProblem ? t(nameProblem) : undefined}
    autocomplete="off"
    bind:value={name}
  />
  <TextField
    label={t('command_add.mqtt_topic_override')}
    code
    autocomplete="off"
    hint={t('command_add.mqtt_topic_override_hint', {
      base_topic: '{base_topic}',
      device: '{device}',
      command: '{command}',
    })}
    error={topicIssue ? t(topicIssue) : undefined}
    bind:value={topicOverride}
  />
  <SelectField
    label={t('command_add.mqtt_mode')}
    options={[
      { value: 'auto', label: t('command_add.mqtt_mode_auto') },
      { value: 'publish', label: t('command_add.mqtt_mode_publish') },
      { value: 'pulse', label: t('command_add.mqtt_mode_pulse') },
    ]}
    bind:value={mode}
  />
  <label class="mqtt-check">
    <input type="checkbox" bind:checked={customPayload} />
    <span>{t('command_add.mqtt_payload_custom')}</span>
  </label>
  {#if customPayload}
    <TextField
      label={t('command_add.mqtt_payload_label')}
      rows={2}
      code
      hint={t('command_add.mqtt_payload_hint', {
        base_topic: '{base_topic}',
        device: '{device}',
        command: '{command}',
      })}
      error={payloadIssue ? t(payloadIssue) : undefined}
      bind:value={payload}
    />
  {/if}
  {#if resolvedMode === 'pulse'}
    <div class="mqtt-row">
      <TextField
        label={t('command_add.mqtt_off_payload_label')}
        code
        autocomplete="off"
        placeholder="0"
        hint={t('command_add.mqtt_off_payload_hint')}
        error={offIssue ? t(offIssue) : undefined}
        bind:value={offPayload}
      />
      <TextField
        label={t('command_add.mqtt_pulse_ms')}
        type="number"
        autocomplete="off"
        placeholder={String(mqttPulseMs(device))}
        hint={t('command_add.mqtt_pulse_ms_hint', { ms: mqttPulseMs(device) })}
        error={pulseIssue ? t(pulseIssue) : undefined}
        bind:value={pulseMsText}
      />
    </div>
  {/if}
  <div class="mqtt-row">
    <SelectField
      label={t('command_add.mqtt_qos')}
      options={[
        { value: '0', label: '0' },
        { value: '1', label: '1' },
      ]}
      bind:value={qos}
    />
    <label class="mqtt-check">
      <input type="checkbox" bind:checked={retain} />
      <span>{t('command_add.mqtt_retain')}</span>
    </label>
  </div>
  <div class="preview">
    <span class="label">{t('command_add.mqtt_topic')}</span>
    <CodeBlock label={t('command_add.mqtt_topic')} text={topic} />
    <span class="label">
      {#if !customPayload && mode === 'auto' && offPayload === '' && String(pulseMsText ?? '').trim() === '' && qos === '0' && !retain}
        {t('command_add.mqtt_payload', { ms: formatNumber(resolvedPulseMs) })}
      {:else if resolvedMode === 'publish'}
        {t('command_add.mqtt_preview_publish', {
          payload: previewPayload,
          qos,
          retain: previewRetain,
        })}
      {:else}
        {t('command_add.mqtt_preview_pulse', {
          payload: previewPayload,
          off: previewOffPayload,
          ms: formatNumber(resolvedPulseMs),
          qos,
          retain: previewRetain,
        })}
      {/if}
    </span>
  </div>
  <CreatorStatus {request} />
  <div class="actions">
    <Button variant="outlined" disabled={request.busy} onclick={publish}>
      {t('command_add.test_publish')}
    </Button>
    <Button type="submit" loading={request.busy}>{t('actions.save')}</Button>
  </div>
</form>

<style>
  form,
  .preview {
    display: flex;
    flex-direction: column;
  }

  form {
    gap: var(--space-3);
  }

  .preview {
    gap: var(--space-1);
  }

  .label {
    color: var(--text-variant);
    font-size: var(--size-subtitle);
  }

  .actions {
    display: flex;
    flex-wrap: wrap;
    justify-content: flex-end;
    gap: var(--space-2);
  }

  .mqtt-row {
    display: flex;
    flex-wrap: wrap;
    gap: var(--space-2);
  }

  .mqtt-row > :global(*) {
    flex: 1 1 10rem;
  }

  .mqtt-check {
    display: flex;
    align-items: center;
    gap: var(--space-2);
    font-size: var(--size-subtitle);
  }
</style>
