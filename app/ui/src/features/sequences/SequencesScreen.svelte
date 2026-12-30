<script lang="ts">
  import plusIcon from '@phosphor-icons/core/assets/regular/plus.svg?raw';
  import { onMount } from 'svelte';
  import Banner from '../../lib/components/Banner.svelte';
  import Button from '../../lib/components/Button.svelte';
  import EmptyState from '../../lib/components/EmptyState.svelte';
  import Icon from '../../lib/components/Icon.svelte';
  import IconButton from '../../lib/components/IconButton.svelte';
  import ListGroup from '../../lib/components/ListGroup.svelte';
  import ListRow from '../../lib/components/ListRow.svelte';
  import ScreenTitle from '../../lib/components/ScreenTitle.svelte';
  import { appSnackbar, type SnackbarService } from '../../lib/components/snackbar.svelte.js';
  import { t } from '../../lib/i18n/index.svelte';
  import { phosphorPaths } from '../../lib/icons/phosphor';
  import { appHubHttp, appInventory, appSession } from '../../lib/services/app-hub';
  import { followConfigChanges } from '../../lib/services/config-changes.svelte';
  import type { HubHttpClient } from '../../lib/services/http';
  import { getHub, type HubStore } from '../../lib/services/hub.svelte';
  import type { InventoryStore } from '../../lib/services/inventory.svelte';
  import { getSequences, runSequence, SEQUENCE_LIMITS } from '../../lib/services/sequences';
  import type { SessionStore } from '../../lib/services/session.svelte';
  import type { GlobalSequence } from '../../lib/services/types';
  import { errorMessage } from '../../lib/util/errors';
  import SequenceEditor from './SequenceEditor.svelte';

  interface Props {
    http?: Pick<HubHttpClient, 'get' | 'post'>;
    hub?: Pick<HubStore, 'configChanged' | 'staleFiles' | 'markFresh'>;
    inventory?: Pick<InventoryStore, 'devices' | 'follow' | 'load'>;
    session?: Pick<SessionStore, 'role'>;
    snackbar?: Pick<SnackbarService, 'show'>;
  }

  let {
    http = appHubHttp,
    hub = getHub(),
    inventory = appInventory(),
    session = appSession(),
    snackbar = appSnackbar(),
  }: Props = $props();

  const paths = {
    plus: phosphorPaths(plusIcon),
  };

  let sequences = $state<GlobalSequence[] | null>(null);
  let error = $state('');
  let editingOpen = $state(false);
  let editingSeq = $state<GlobalSequence | null>(null);

  const devices = $derived(inventory.devices ?? []);
  const canEdit = $derived(session.role !== 'user');
  const atLimit = $derived((sequences?.length ?? 0) >= SEQUENCE_LIMITS.count);

  async function read(): Promise<GlobalSequence[]> {
    try {
      return await getSequences(http);
    } catch (failure) {
      error = errorMessage(failure);
      if (sequences === null) sequences = [];
      throw failure;
    }
  }

  function show(list: GlobalSequence[]): void {
    sequences = list;
    error = '';
  }

  async function load(): Promise<void> {
    try {
      show(await read());
    } catch {
      // error already shown
    }
  }

  function openNew(): void {
    editingSeq = null;
    editingOpen = true;
  }

  function openEdit(seq: GlobalSequence): void {
    if (!canEdit) return;
    editingSeq = seq;
    editingOpen = true;
  }

  async function run(seq: GlobalSequence): Promise<void> {
    error = '';
    try {
      await runSequence(http, seq.id);
      snackbar.show(t('sequences.run_started'));
    } catch (failure) {
      error = errorMessage(failure);
    }
  }

  // svelte-ignore state_referenced_locally
  followConfigChanges({ files: ['sequences'], dirty: () => false, read, show, hub });
  // svelte-ignore state_referenced_locally
  inventory.follow();
  onMount(() => {
    void load();
    void inventory.load();
  });
</script>

<div class="screen">
  <ScreenTitle title={t('sequences.title')}>
    {#snippet action()}
      {#if canEdit}
        <IconButton aria-label={t('sequences.new_title')} disabled={atLimit} onclick={openNew}>
          {#snippet icon()}<Icon paths={paths.plus} size={20} />{/snippet}
        </IconButton>
      {/if}
    {/snippet}
  </ScreenTitle>

  <p class="intro">{t('sequences.intro')}</p>
  {#if error}<Banner tone="error" message={error} />{/if}

  {#if sequences !== null && sequences.length === 0}
    <EmptyState message={t('sequences.empty')}>
      {#snippet action()}
        {#if canEdit}
          <Button onclick={openNew}>{t('sequences.new_title')}</Button>
        {/if}
      {/snippet}
    </EmptyState>
  {:else if sequences !== null}
    <ListGroup label={t('sequences.title')}>
      {#each sequences as seq (seq.id)}
        <ListRow
          title={seq.name}
          subtitle={t('sequences.step_count', { count: seq.steps.length })}
          onclick={canEdit ? () => openEdit(seq) : undefined}
          chevron={canEdit}
        >
          {#snippet trailing(titleId)}
            <Button
              size="small"
              variant="tonal"
              context={titleId}
              onclick={(event: MouseEvent) => {
                event.stopPropagation();
                void run(seq);
              }}
            >
              {t('sequences.run')}
            </Button>
          {/snippet}
        </ListRow>
      {/each}
    </ListGroup>
  {/if}
</div>

<SequenceEditor
  open={editingOpen}
  sequence={editingSeq}
  {devices}
  {http}
  {snackbar}
  onclose={() => (editingOpen = false)}
  onsaved={() => void load()}
  ondeleted={() => void load()}
/>

<style>
  .screen {
    display: flex;
    flex-direction: column;
    gap: var(--space-4);
  }

  .intro {
    margin: 0;
    color: var(--text-variant);
    font-size: var(--size-body-sm);
  }
</style>
