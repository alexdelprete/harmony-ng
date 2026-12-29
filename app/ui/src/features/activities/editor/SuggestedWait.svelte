<script lang="ts">
  import Button from '../../../lib/components/Button.svelte';
  import { formatNumber, t } from '../../../lib/i18n/index.svelte';
  import type { ActivityStep, Device, DeviceStateEntry } from '../../../lib/services/types';
  import { conditionLabel, fixedWait, suggestedWait } from '../step-rules';

  /**
   * Offers a command step with a fixed wait after it to wait for its device's state too, where the
   * state can show what the command did (docs/UI_DESIGN.md 7.4); nothing elsewhere.
   */
  interface Props {
    step: ActivityStep;
    device: Device | undefined;
    /** The device's state now; without one, nothing is offered. */
    state: DeviceStateEntry | undefined;
    /** The steps after it in its list. */
    later: readonly ActivityStep[];
    /** The step is one of the device's own turn-on or turn-off steps. */
    powerSteps: boolean;
    turnsOff: boolean;
    ontake: (step: ActivityStep) => void;
  }

  let { step, device, state, later, powerSteps, turnsOff, ontake }: Props = $props();

  const suggested = $derived(suggestedWait(step, device, { later, state, powerSteps, turnsOff }));
  const textId = $props.id();
  const seconds = (ms: number): string => formatNumber(ms / 1000);
</script>

{#if suggested}
  <div class="suggestion">
    <p id={textId}>
      {t('activity_editor.suggest_wait', {
        wait: seconds(fixedWait(step, later)),
        state: conditionLabel(suggested.verify.condition),
        limit: seconds(suggested.verify.timeout_ms),
      })}
    </p>
    <Button
      variant="tonal"
      size="small"
      aria-describedby={textId}
      onclick={() => ontake(suggested)}
    >
      {t('activity_editor.suggest_wait_take')}
    </Button>
  </div>
{/if}

<style>
  /* The padding of the folded line below it. */
  .suggestion {
    display: flex;
    flex-direction: column;
    align-items: flex-start;
    gap: var(--space-2);
    padding: var(--space-3) var(--space-4) 0;
  }

  p {
    margin: 0;
    font-size: var(--size-subtitle);
    color: var(--text-variant);
  }
</style>
