<script lang="ts">
  import Banner from '../../../lib/components/Banner.svelte';
  import Button from '../../../lib/components/Button.svelte';
  import Dialog from '../../../lib/components/Dialog.svelte';
  import SectionLabel from '../../../lib/components/SectionLabel.svelte';
  import SegmentedTabs from '../../../lib/components/SegmentedTabs.svelte';
  import { t } from '../../../lib/i18n/index.svelte';
  import type { HubHttpClient } from '../../../lib/services/http';
  import {
    classifyStockFile,
    importStockBackup,
    type StockFileEntry,
    type StockFileKind,
    type StockImportMode,
    type StockImportResponse,
  } from '../../../lib/services/stock-import';
  import { errorMessage } from '../../../lib/util/errors';

  interface Props {
    http: HubHttpClient;
  }

  let { http }: Props = $props();

  const fileOrder: readonly StockFileKind[] = [
    'device_list',
    'activity_list',
    'map_list',
    'context',
  ];

  let files = $state<Partial<Record<StockFileKind, StockFileEntry>>>({});
  let mode = $state<StockImportMode>('replace');
  let rejected = $state<string[]>([]);
  let duplicates = $state<string[]>([]);
  let busy = $state(false);
  let confirming = $state(false);
  let result = $state<StockImportResponse | null>(null);
  let error = $state<string | null>(null);
  let fileInput = $state<HTMLInputElement>();

  const entries = $derived(
    fileOrder.map((kind) => files[kind]).filter((entry): entry is StockFileEntry => Boolean(entry)),
  );
  const canImport = $derived(Boolean(files.device_list) && !busy);

  function kindLabel(kind: StockFileKind): string {
    switch (kind) {
      case 'device_list':
        return t('stock_import.kind_devices');
      case 'activity_list':
        return t('stock_import.kind_activities');
      case 'map_list':
        return t('stock_import.kind_maps');
      case 'context':
        return t('stock_import.kind_context');
    }
  }

  function entryDetail(entry: StockFileEntry): string {
    if (entry.kind === 'context') return entry.summary || t('stock_import.no_timezone');
    return entry.summary;
  }

  async function onPick(list: FileList): Promise<void> {
    error = null;
    result = null;
    const next: Partial<Record<StockFileKind, StockFileEntry>> = { ...files };
    const bad: string[] = [];
    const picked: StockFileKind[] = [];
    const twice: string[] = [];
    for (const file of Array.from(list)) {
      const text = await file.text();
      const parsed = classifyStockFile(file.name, text);
      if (parsed.ok) {
        // The first of a kind counts: two device lists cannot be one import
        if (picked.includes(parsed.entry.kind)) {
          twice.push(file.name);
          continue;
        }
        picked.push(parsed.entry.kind);
        next[parsed.entry.kind] = parsed.entry;
      } else {
        bad.push(file.name);
      }
    }
    files = next;
    rejected = bad;
    duplicates = twice;
  }

  function remove(kind: StockFileKind): void {
    const next = { ...files };
    delete next[kind];
    files = next;
  }

  function clearAll(): void {
    files = {};
    rejected = [];
    duplicates = [];
    result = null;
    error = null;
  }

  async function runImport(): Promise<void> {
    confirming = false;
    if (!files.device_list) return;
    busy = true;
    error = null;
    result = null;
    try {
      result = await importStockBackup(http, mode, files);
    } catch (err) {
      error = errorMessage(err);
    } finally {
      busy = false;
    }
  }
</script>

<SectionLabel label={t('stock_import.title')} />
<p class="note">{t('stock_import.hint')}</p>

<div class="form">
  <SegmentedTabs
    label={t('stock_import.mode_label')}
    segments={[
      { id: 'replace', label: t('stock_import.mode_replace') },
      { id: 'merge', label: t('stock_import.mode_merge') },
    ]}
    selected={mode}
    onselect={(next) => (mode = next as StockImportMode)}
  />

  <p class="note">
    {t(mode === 'replace' ? 'stock_import.mode_replace_hint' : 'stock_import.mode_merge_hint')}
  </p>

  <div class="actions">
    <Button variant="tonal" disabled={busy} onclick={() => fileInput?.click()}>
      {t('stock_import.choose_files')}
    </Button>
    {#if entries.length > 0}
      <Button variant="text" size="small" disabled={busy} onclick={clearAll}>
        {t('backup.clear_file')}
      </Button>
    {/if}
    <input
      bind:this={fileInput}
      class="hidden"
      type="file"
      accept=".json,application/json"
      multiple
      aria-label={t('stock_import.choose_files')}
      onchange={(event) => {
        const list = event.currentTarget.files;
        if (list && list.length > 0) void onPick(list);
        event.currentTarget.value = '';
      }}
    />
  </div>

  {#if rejected.length > 0}
    <Banner
      tone="warning"
      message={t('stock_import.ignored_files', { files: rejected.join(', ') })}
    />
  {/if}

  {#if duplicates.length > 0}
    <Banner
      tone="warning"
      message={t('stock_import.duplicate_files', { files: duplicates.join(', ') })}
    />
  {/if}

  {#if entries.length > 0}
    <ul class="files" aria-label={t('stock_import.selected_files')}>
      {#each entries as entry (entry.kind)}
        <li class="file-row">
          <span class="kind">{kindLabel(entry.kind)}</span>
          <span class="name">{entry.name}</span>
          <span class="detail">{entryDetail(entry)}</span>
          <Button variant="text" size="small" disabled={busy} onclick={() => remove(entry.kind)}>
            {t('backup.clear_file')}
          </Button>
        </li>
      {/each}
    </ul>
    {#if !files.device_list}
      <p class="problem" role="alert">{t('stock_import.need_devices')}</p>
    {/if}
  {/if}

  <div>
    <Button disabled={!canImport} loading={busy} onclick={() => (confirming = true)}>
      {t('stock_import.import_button')}
    </Button>
  </div>

  {#if error}
    <Banner tone="error" message={error} />
  {/if}

  {#if result}
    <Banner
      tone="info"
      message={t('stock_import.done', {
        added_devices: result.added_devices,
        added_activities: result.added_activities,
        remote_maps: result.remote_maps,
      })}
    />
    {#if result.skipped_devices > 0 || result.skipped_activities > 0}
      <p class="note">
        {t('stock_import.skipped', {
          devices: result.skipped_devices,
          activities: result.skipped_activities,
        })}
      </p>
    {/if}
    {#if result.timezone}
      <p class="note">{t('stock_import.timezone_applied', { timezone: result.timezone })}</p>
    {/if}
    {#if result.warnings.length > 0}
      <details class="warnings">
        <summary>{t('stock_import.warnings_title', { count: result.warnings.length })}</summary>
        <ul>
          {#each result.warnings as warning, i (i)}
            <li>{warning}</li>
          {/each}
        </ul>
      </details>
    {/if}
  {/if}
</div>

<Dialog
  open={confirming}
  destructive={mode === 'replace'}
  title={t('stock_import.confirm_title')}
  message={t(mode === 'replace' ? 'stock_import.confirm_replace' : 'stock_import.confirm_merge')}
  confirmLabel={t('stock_import.import_button')}
  cancelLabel={t('actions.cancel')}
  onconfirm={() => void runImport()}
  oncancel={() => (confirming = false)}
/>

<style>
  .form {
    display: flex;
    flex-direction: column;
    gap: var(--space-3);
  }

  .actions {
    display: flex;
    flex-wrap: wrap;
    align-items: center;
    gap: var(--space-2);
  }

  .hidden {
    display: none;
  }

  .files {
    list-style: none;
    margin: 0;
    padding: 0;
    display: flex;
    flex-direction: column;
    gap: var(--space-2);
  }

  .file-row {
    display: flex;
    flex-wrap: wrap;
    align-items: center;
    gap: var(--space-2);
    padding: var(--space-2) var(--space-3);
    border: 1px solid var(--outline);
    border-radius: var(--radius-chip);
    background: var(--card);
    font-size: var(--size-caption);
  }

  .kind {
    font-weight: 600;
  }

  .name {
    font-family: var(--font-mono);
    color: var(--text-variant);
    overflow-wrap: anywhere;
  }

  .detail {
    margin-inline-start: auto;
    color: var(--text-variant);
  }

  .note,
  .problem {
    margin: 0;
    font-size: var(--size-caption);
  }

  .note {
    color: var(--text-variant);
  }

  .problem {
    color: var(--error);
  }

  .warnings {
    font-size: var(--size-caption);
    color: var(--text-variant);
  }

  .warnings ul {
    margin: var(--space-2) 0 0;
    padding-inline-start: var(--space-4);
  }
</style>
