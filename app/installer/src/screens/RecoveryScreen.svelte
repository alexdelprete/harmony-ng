<script lang="ts">
  import Banner from '@ui/lib/components/Banner.svelte';
  import Button from '@ui/lib/components/Button.svelte';
  import ListGroup from '@ui/lib/components/ListGroup.svelte';
  import ListRow from '@ui/lib/components/ListRow.svelte';
  import ScreenTitle from '@ui/lib/components/ScreenTitle.svelte';
  import SectionLabel from '@ui/lib/components/SectionLabel.svelte';
  import TextField from '@ui/lib/components/TextField.svelte';
  import { t } from '@ui/lib/i18n/index.svelte';
  import { isAddress } from '../lib/address';
  import { ti } from '../lib/i18n/index.svelte';
  import type { Install } from '../lib/install.svelte';
  import { actionErrorText, stepLabel } from '../lib/messages';
  import StoppedRun from './StoppedRun.svelte';

  interface Props {
    install: Install;
  }

  let { install }: Props = $props();

  /** What the repair does after it finds the Hub. */
  const STEPS = ['kernel6', 'verify'] as const;
  const beforeId = $props.id();
  const stepsId = `${beforeId}-steps`;

  /** The address last refused: the error shows until the field changes. */
  let refused = $state<string | null>(null);
  const addressError = $derived(
    refused !== null && refused === install.recoveryAddress
      ? ti('start.address_invalid')
      : undefined,
  );

  function start(): void {
    const typed = install.recoveryAddress.trim();
    if (typed && !isAddress(typed)) {
      refused = install.recoveryAddress;
      return;
    }
    refused = null;
    void install.startRecovery();
  }
</script>

<ScreenTitle title={ti('recovery.title')} />
<p class="intro">{ti('recovery.intro')}</p>

<StoppedRun {install} message={ti('recovery.stopped')} />
{#if install.startError}
  <Banner tone="error" message={actionErrorText(install.startError)} />
{/if}

<SectionLabel id={beforeId} label={ti('recovery.before')} />
<ListGroup labelledby={beforeId}>
  <ListRow title={ti('recovery.enter')} />
  <ListRow title={ti('recovery.auto')} />
  <ListRow title={ti('recovery.pro')} />
  <ListRow title={ti('recovery.remote')} />
</ListGroup>

<TextField
  label={ti('recovery.address')}
  hint={ti('recovery.address_hint')}
  error={addressError}
  bind:value={install.recoveryAddress}
  autocomplete="off"
  inputmode="url"
  code
/>

<SectionLabel id={stepsId} label={ti('recovery.steps')} />
<ListGroup labelledby={stepsId}>
  {#each STEPS as step (step)}
    <ListRow title={stepLabel(step, 'recovery')} subtitle={ti(`recovery.${step}_hint`)} />
  {/each}
</ListGroup>

<div class="actions">
  <Button variant="outlined" onclick={() => install.showStart()}>{t('actions.back')}</Button>
  <Button size="large" disabled={!install.canStart} loading={install.starting} onclick={start}>
    {ti('recovery.start')}
  </Button>
</div>

<style>
  .intro {
    margin: 0;
    color: var(--text-variant);
    font-size: var(--size-body);
    line-height: 1.5;
  }

  .actions {
    display: flex;
    flex-wrap: wrap;
    justify-content: flex-end;
    gap: var(--space-3);
  }
</style>
