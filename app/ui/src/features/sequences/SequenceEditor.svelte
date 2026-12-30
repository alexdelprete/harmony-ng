<script lang="ts">
  import { untrack } from 'svelte';
  import Banner from '../../lib/components/Banner.svelte';
  import Button from '../../lib/components/Button.svelte';
  import Dialog from '../../lib/components/Dialog.svelte';
  import SectionLabel from '../../lib/components/SectionLabel.svelte';
  import SelectField from '../../lib/components/SelectField.svelte';
  import Sheet from '../../lib/components/Sheet.svelte';
  import { appSnackbar, type SnackbarService } from '../../lib/components/snackbar.svelte.js';
  import SwitchRow from '../../lib/components/SwitchRow.svelte';
  import TextField from '../../lib/components/TextField.svelte';
  import { t } from '../../lib/i18n/index.svelte';
  import { appHubHttp } from '../../lib/services/app-hub';
  import type { HubHttpClient } from '../../lib/services/http';
  import {
    deleteSequence,
    runSequence,
    SEQUENCE_LIMITS,
    saveSequence,
    sequenceCommandStep,
    sequenceTargets,
  } from '../../lib/services/sequences';
  import type { Device, GlobalSequence, GlobalSequenceStep } from '../../lib/services/types';
  import { errorMessage } from '../../lib/util/errors';
  import { deviceCommands } from '../devices/devices';

  /**
   * Editor sheet for a global multi-device sequence stored in /data/harmony/sequences.json.
   * Each command step picks its own device and non-macro command; delays are 0..60000 ms.
   */
  interface Props {
    open: boolean;
    sequence: GlobalSequence | null;
    devices: readonly Device[];
    onclose: () => void;
    onsaved: (seq: GlobalSequence) => void;
    ondeleted: (id: string) => void;
    http?: Pick<HubHttpClient, 'post'>;
    snackbar?: Pick<SnackbarService, 'show'>;
  }

  let {
    open,
    sequence,
    devices,
    onclose,
    onsaved,
    ondeleted,
    http = appHubHttp,
    snackbar = appSnackbar(),
  }: Props = $props();

  /** A device or command the Hub no longer has stays visible, so that the user sees what was there. */
  function deviceOptionsFor(devId: string) {
    const options = devices.map((device) => ({ value: String(device.id), label: device.name }));
    return devId === '' || options.some(({ value }) => value === devId)
      ? options
      : [{ value: devId, label: t('b25.missing', { id: devId }) }, ...options];
  }

  function targetsFor(devId: string) {
    const dev = devices.find((d) => String(d.id) === String(devId));
    return dev ? sequenceTargets(deviceCommands(dev).map(({ command }) => command)) : [];
  }

  const GONE = 'gone';

  function commandOptionsFor(step: GlobalSequenceStep) {
    const options = targetsFor(step.deviceId ?? '').map((target, index) => ({
      value: String(index),
      label: target.transport ? `[${target.transport.toUpperCase()}] ${target.name}` : target.name,
    }));
    const gone = step.command || step.commandId;
    return targetOf(step) === GONE && gone
      ? [{ value: GONE, label: t('b25.missing', { id: gone }) }, ...options]
      : options;
  }

  function firstCommandStep(): GlobalSequenceStep | null {
    for (const dev of devices) {
      const targets = targetsFor(String(dev.id));
      if (targets.length > 0) return sequenceCommandStep(String(dev.id), targets[0]!);
    }
    return null;
  }

  let seqId = $state('');
  let name = $state('');
  let steps = $state<GlobalSequenceStep[]>([]);
  let error = $state('');
  let saving = $state(false);
  let asking = $state<'discard' | 'delete' | null>(null);
  let stored = $state('');

  const content = (): string => JSON.stringify([name.trim(), steps]);

  $effect.pre(() => {
    if (!open) return;
    const saved = sequence;
    untrack(() => {
      seqId = saved?.id ?? '';
      name = saved?.name ?? '';
      steps = saved?.steps?.map((step) => ({ ...step })) ?? [];
      if (steps.length === 0) {
        const first = firstCommandStep();
        if (first) steps = [first];
      }
      error = '';
      asking = null;
      stored = content();
    });
  });

  function requestClose(): void {
    if (saving) return;
    if (content() === stored) onclose();
    else asking = 'discard';
  }

  const full = $derived(steps.length >= SEQUENCE_LIMITS.steps);

  function addCommand(): void {
    const first = firstCommandStep();
    if (!first) error = t('sequences.no_commands');
    else steps = [...steps, first];
  }

  function move(index: number, by: number): void {
    const next = [...steps];
    [next[index], next[index + by]] = [next[index + by]!, next[index]!];
    steps = next;
  }

  function update(index: number, change: Partial<GlobalSequenceStep>): void {
    steps = steps.map((step, i) => (i === index ? { ...step, ...change } : step));
  }

  function targetOf(step: GlobalSequenceStep): string {
    const targets = targetsFor(step.deviceId ?? '');
    const index = targets.findIndex((target) =>
      step.commandId
        ? String(target.id) === step.commandId
        : step.command === target.name && (!step.transport || step.transport === target.transport),
    );
    return index >= 0 ? String(index) : step.command || step.commandId ? GONE : '';
  }

  function changeDevice(index: number, deviceId: string): void {
    const targets = targetsFor(deviceId);
    const current = steps[index];
    if (!current) return;
    if (targets.length === 0) {
      update(index, {
        deviceId,
        command: '',
        commandId: undefined,
        transport: undefined,
        plugin: undefined,
      });
      return;
    }
    const base = sequenceCommandStep(deviceId, targets[0]!);
    update(index, {
      ...base,
      holdMs: current.holdMs ?? 0,
      stopOnError: Boolean(current.stopOnError),
    });
  }

  function retargetCommand(index: number, value: string): void {
    const current = steps[index];
    if (!current) return;
    const targets = targetsFor(current.deviceId ?? '');
    const target = targets[Number(value)];
    if (!target) return;
    update(index, {
      ...sequenceCommandStep(current.deviceId ?? '', target),
      holdMs: current.holdMs ?? 0,
      stopOnError: Boolean(current.stopOnError),
    });
  }

  function whole(event: Event, [min, max]: readonly [number, number]): number | undefined {
    const raw = (event.currentTarget as HTMLInputElement).value.trim();
    const value = Number(raw);
    return raw === '' || !Number.isFinite(value)
      ? undefined
      : Math.max(min, Math.min(max, Math.round(value)));
  }

  async function save(andTest: boolean): Promise<void> {
    const trimmed = name.trim();
    if (trimmed === '' || steps.length === 0) {
      error = t('sequences.need_name_and_step');
      return;
    }
    saving = true;
    error = '';
    try {
      const saved = await saveSequence(http, {
        ...(seqId ? { id: seqId } : {}),
        name: trimmed,
        steps,
      });
      seqId = saved.id;
      name = saved.name;
      steps = saved.steps.map((s) => ({ ...s }));
      stored = content();
      onsaved(saved);
      if (andTest) {
        await runSequence(http, saved.id);
        snackbar.show(t('sequences.run_started'));
      } else {
        onclose();
        snackbar.show(t('sequences.saved'));
      }
    } catch (failure) {
      error = errorMessage(failure);
    } finally {
      saving = false;
    }
  }

  async function remove(): Promise<void> {
    asking = null;
    if (!seqId) return;
    saving = true;
    error = '';
    try {
      await deleteSequence(http, seqId);
      const removedId = seqId;
      ondeleted(removedId);
      onclose();
      snackbar.show(t('sequences.deleted'));
    } catch (failure) {
      error = errorMessage(failure);
    } finally {
      saving = false;
    }
  }
</script>

<Sheet
  {open}
  title={seqId ? t('sequences.edit_title') : t('sequences.new_title')}
  closeLabel={t('actions.close')}
  onclose={requestClose}
>
  <div class="stack">
    {#if error}<Banner tone="error" message={error} />{/if}
    <TextField
      label={t('sequences.name_label')}
      placeholder={t('sequences.name_placeholder')}
      maxlength={SEQUENCE_LIMITS.nameMax}
      bind:value={name}
    />
    <p class="hint">{t('sequences.steps_hint')}</p>
    <div class="row">
      <Button size="small" variant="tonal" disabled={full} onclick={addCommand}>
        {t('commands.add_cmd_step')}
      </Button>
      <Button
        size="small"
        variant="outlined"
        disabled={full}
        onclick={() => (steps = [...steps, { type: 'delay', delay: 500 }])}
      >
        {t('commands.add_delay_step')}
      </Button>
    </div>

    <ol class="steps">
      {#each steps as step, index (index)}
        <li class="step">
          <div class="step-head">
            <SectionLabel level={3} label={`#${index + 1}`} />
            <div class="row">
              <Button
                size="small"
                variant="text"
                disabled={index === 0}
                onclick={() => move(index, -1)}
              >
                {t('commands.move_up')}
              </Button>
              <Button
                size="small"
                variant="text"
                disabled={index === steps.length - 1}
                onclick={() => move(index, 1)}
              >
                {t('commands.move_down')}
              </Button>
              <Button
                size="small"
                variant="text"
                onclick={() => (steps = steps.filter((_, i) => i !== index))}
              >
                {t('commands.remove_step')}
              </Button>
            </div>
          </div>
          {#if step.type === 'delay'}
            <TextField
              type="number"
              label={t('commands.delay_ms_label')}
              min={SEQUENCE_LIMITS.delay[0]}
              max={SEQUENCE_LIMITS.delay[1]}
              step={50}
              value={String(step.delay ?? 500)}
              oninput={(event) => {
                const delay = whole(event, SEQUENCE_LIMITS.delay);
                if (delay !== undefined) update(index, { delay });
              }}
            />
          {:else}
            <SelectField
              label={t('sequences.step_device_label')}
              options={deviceOptionsFor(step.deviceId ?? '')}
              value={step.deviceId ?? ''}
              onchange={(value) => changeDevice(index, value)}
            />
            <SelectField
              label={t('commands.step_command_label')}
              options={commandOptionsFor(step)}
              value={targetOf(step)}
              onchange={(value) => retargetCommand(index, value)}
            />
            <TextField
              type="number"
              label={t('commands.hold_ms_label')}
              min={SEQUENCE_LIMITS.hold[0]}
              max={SEQUENCE_LIMITS.hold[1]}
              step={50}
              value={String(step.holdMs ?? 0)}
              oninput={(event) => {
                const holdMs = whole(event, SEQUENCE_LIMITS.hold);
                if (holdMs !== undefined) update(index, { holdMs });
              }}
            />
            <SwitchRow
              label={t('sequences.stop_on_error')}
              checked={Boolean(step.stopOnError)}
              onchange={(checked) => update(index, { stopOnError: checked })}
            />
          {/if}
        </li>
      {/each}
    </ol>

    <div class="row footer">
      {#if seqId}
        <Button variant="text" loading={saving} onclick={() => (asking = 'delete')}>
          {t('commands.remove')}
        </Button>
      {/if}
      <Button variant="outlined" loading={saving} onclick={() => void save(true)}>
        {t('commands.save_and_test')}
      </Button>
      <Button loading={saving} onclick={() => void save(false)}>{t('actions.save')}</Button>
    </div>
  </div>
</Sheet>

<Dialog
  open={open && asking === 'discard'}
  destructive
  title={t('unsaved.title')}
  message={t('sequences.discard_message')}
  confirmLabel={t('unsaved.discard')}
  cancelLabel={t('unsaved.keep_editing')}
  onconfirm={() => {
    asking = null;
    onclose();
  }}
  oncancel={() => (asking = null)}
/>
<Dialog
  open={open && asking === 'delete'}
  destructive
  title={t('sequences.delete_title', { name: sequence?.name ?? name })}
  message={t('sequences.delete_message')}
  confirmLabel={t('actions.delete')}
  cancelLabel={t('actions.cancel')}
  onconfirm={() => void remove()}
  oncancel={() => (asking = null)}
/>

<style>
  .stack,
  .steps {
    display: flex;
    flex-direction: column;
    gap: var(--space-4);
  }

  .steps {
    gap: var(--space-3);
    margin: 0;
    padding: 0;
    list-style: none;
  }

  .step {
    display: flex;
    flex-direction: column;
    gap: var(--space-2);
    padding: var(--space-3);
    border: 1px solid var(--divider);
    border-radius: var(--radius-md);
    background: var(--surface);
  }

  .row,
  .step-head {
    display: flex;
    flex-wrap: wrap;
    align-items: center;
    gap: var(--space-1);
  }

  .step-head {
    justify-content: space-between;
  }

  .footer {
    justify-content: flex-end;
  }

  .hint {
    margin: 0;
    color: var(--text-variant);
    font-size: var(--size-body-sm);
  }
</style>
