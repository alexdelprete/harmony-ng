<script lang="ts">
  import moreIcon from '@phosphor-icons/core/assets/regular/dots-three-vertical.svg?raw';
  import Banner from '../../lib/components/Banner.svelte';
  import Button from '../../lib/components/Button.svelte';
  import Dialog from '../../lib/components/Dialog.svelte';
  import EmptyState from '../../lib/components/EmptyState.svelte';
  import HubImage from '../../lib/components/HubImage.svelte';
  import Icon from '../../lib/components/Icon.svelte';
  import ListGroup from '../../lib/components/ListGroup.svelte';
  import ListRow from '../../lib/components/ListRow.svelte';
  import Menu from '../../lib/components/Menu.svelte';
  import Progress from '../../lib/components/Progress.svelte';
  import SectionLabel from '../../lib/components/SectionLabel.svelte';
  import SwitchRow from '../../lib/components/SwitchRow.svelte';
  import TextField from '../../lib/components/TextField.svelte';
  import { formatNumber, t } from '../../lib/i18n/index.svelte';
  import {
    clearCatalogCache,
    getCatalogCacheInfo,
    loadOnlineCatalog,
    type CatalogCacheInfo,
  } from '../../lib/icons/onlineCatalog';
  import { phosphorPaths } from '../../lib/icons/phosphor';
  import { appHubHttp, appSession } from '../../lib/services/app-hub';
  import {
    DEFAULT_CUSTOM_ICON_LIMITS,
    USB_ICON_LIMIT_BOUNDS,
    deleteCustomIcon,
    getCustomIconLimits,
    getUsbStorageStatus,
    listCustomIcons,
    pushIconToRemotes,
    saveCustomIconLimits,
  } from '../../lib/services/customIcons';
  import { getHubSettings, saveHubSettings } from '../../lib/services/hubSettings';
  import type {
    CustomIconEntry,
    CustomIconLimits,
    HubSettings,
    UsbStorageStatus,
  } from '../../lib/services/types';
  import IconPickerSheet from './IconPickerSheet.svelte';

  const morePaths = phosphorPaths(moreIcon);

  let icons = $state<CustomIconEntry[]>([]);
  let limits = $state<CustomIconLimits>(DEFAULT_CUSTOM_ICON_LIMITS);
  let usbStatus = $state<UsbStorageStatus | null>(null);
  let cacheInfo = $state<CatalogCacheInfo | null>(null);
  /** The Logitech archive's state; null on a Hub that does not report it. */
  let archive = $state<Pick<
    HubSettings,
    'icon_archive_installed' | 'icon_archive_bytes' | 'icon_archive_keep'
  > | null>(null);
  let savingArchive = $state(false);

  let loading = $state(true);
  let error = $state('');
  let errorAction = $state<'load' | 'catalog'>('load');
  let notice = $state('');
  let pickerOpen = $state(false);
  let pendingDelete = $state<CustomIconEntry | null>(null);

  // Editable USB-mode limit fields (KB / count / KB)
  let maxIconKb = $state(String(DEFAULT_CUSTOM_ICON_LIMITS.max_icon_bytes / 1024));
  let maxCount = $state(String(DEFAULT_CUSTOM_ICON_LIMITS.max_count));
  let maxTotalKb = $state(String(DEFAULT_CUSTOM_ICON_LIMITS.max_total_bytes / 1024));
  let savingLimits = $state(false);
  let refreshingCache = $state(false);

  const isAdmin = $derived(
    appSession().status === 'open' ||
      (appSession().status === 'signed-in' && appSession().role === 'admin'),
  );
  const isUsbStorage = $derived(usbStatus?.mode === 'usb');
  const usedBytes = $derived(icons.reduce((sum, item) => sum + (item.size || 0), 0));
  const usedKb = $derived(oneDecimal(usedBytes / 1024));
  const maxKb = $derived(wholeNumber(limits.max_total_bytes / 1024));
  const freeUsbMb = $derived(wholeNumber((usbStatus?.free_kb ?? 0) / 1024));

  function oneDecimal(value: number): string {
    return formatNumber(value, { minimumFractionDigits: 1, maximumFractionDigits: 1 });
  }

  function wholeNumber(value: number): string {
    return formatNumber(value, { maximumFractionDigits: 0 });
  }

  $effect(() => {
    void loadAll();
  });

  async function loadAll(): Promise<void> {
    loading = true;
    error = '';
    errorAction = 'load';
    try {
      const [iconsRes, activeLimits, usbRes, cache, settings] = await Promise.all([
        listCustomIcons(appHubHttp),
        getCustomIconLimits(appHubHttp),
        getUsbStorageStatus(appHubHttp).catch(() => null),
        getCatalogCacheInfo(),
        getHubSettings(appHubHttp).catch(() => null),
      ]);
      archive = settings?.icon_archive_installed === undefined ? null : settings;
      icons = iconsRes.icons ?? [];
      limits = activeLimits;
      maxIconKb = String(Math.round(limits.max_icon_bytes / 1024));
      maxCount = String(limits.max_count);
      maxTotalKb = String(Math.round(limits.max_total_bytes / 1024));
      usbStatus = usbRes;
      cacheInfo = cache;
    } catch (err) {
      error = err instanceof Error ? err.message : String(err);
    } finally {
      loading = false;
    }
  }

  async function handleSaveLimits(): Promise<void> {
    if (!isUsbStorage || !isAdmin) return;
    savingLimits = true;
    notice = '';
    error = '';
    errorAction = 'load';
    try {
      const next: CustomIconLimits = {
        max_icon_bytes:
          Math.min(
            USB_ICON_LIMIT_BOUNDS.maxIconKb,
            Math.max(USB_ICON_LIMIT_BOUNDS.minIconKb, Number(maxIconKb) || 16),
          ) * 1024,
        max_count: Math.min(
          USB_ICON_LIMIT_BOUNDS.maxCount,
          Math.max(USB_ICON_LIMIT_BOUNDS.minCount, Number(maxCount) || 128),
        ),
        max_total_bytes:
          Math.min(
            USB_ICON_LIMIT_BOUNDS.maxTotalKb,
            Math.max(USB_ICON_LIMIT_BOUNDS.minTotalKb, Number(maxTotalKb) || 512),
          ) * 1024,
      };
      await saveCustomIconLimits(appHubHttp, next);
      limits = next;
      maxIconKb = String(Math.round(next.max_icon_bytes / 1024));
      maxCount = String(next.max_count);
      maxTotalKb = String(Math.round(next.max_total_bytes / 1024));
      notice = t('icons.limits_saved');
    } catch (err) {
      const message = err instanceof Error ? err.message : String(err);
      error = t('icons.limits_save_error', { error: message });
    } finally {
      savingLimits = false;
    }
  }

  function act(icon: CustomIconEntry, action: string): void {
    if (action === 'delete') pendingDelete = icon;
    else void handlePush(icon);
  }

  async function handlePush(icon: CustomIconEntry): Promise<void> {
    notice = '';
    error = '';
    errorAction = 'load';
    try {
      const id = icon.id || icon.filename.replace(/\.[^/.]+$/, '').replace(/^custom_/, '');
      await pushIconToRemotes(appHubHttp, id, icon.type || 'activity', 0);
      notice = t('icons.pushed');
    } catch (err) {
      error = err instanceof Error ? err.message : String(err);
    }
  }

  async function confirmDelete(): Promise<void> {
    if (!pendingDelete) return;
    const target = pendingDelete;
    pendingDelete = null;
    notice = '';
    error = '';
    errorAction = 'load';
    try {
      await deleteCustomIcon(appHubHttp, target.filename);
      notice = t('icons.deleted', { name: target.filename });
      await loadAll();
    } catch (err) {
      error = err instanceof Error ? err.message : String(err);
    }
  }

  async function handleRefreshCatalog(): Promise<void> {
    refreshingCache = true;
    error = '';
    errorAction = 'catalog';
    notice = '';
    try {
      await loadOnlineCatalog({ forceRefresh: true });
      cacheInfo = await getCatalogCacheInfo();
    } catch (err) {
      const message = err instanceof Error ? err.message : String(err);
      error = t('icons.online_error', { error: message });
      errorAction = 'catalog';
    } finally {
      refreshingCache = false;
    }
  }

  function retryError(): void {
    if (errorAction === 'catalog') void handleRefreshCatalog();
    else void loadAll();
  }

  /**
   * Keeps the Logitech archive, or lets the Hub keep only the icons in use as files and remove
   * it (docs/API.md 1.9). Removed, it comes back only from a PC (`deploy_hub.py --icon-archive`).
   */
  async function setArchiveKeep(keep: boolean): Promise<void> {
    savingArchive = true;
    error = '';
    errorAction = 'load';
    try {
      archive = await saveHubSettings(appHubHttp, { icon_archive_keep: keep });
    } catch (err) {
      error = err instanceof Error ? err.message : String(err);
    } finally {
      savingArchive = false;
    }
  }

  async function handleClearCache(): Promise<void> {
    await clearCatalogCache();
    cacheInfo = null;
    notice = t('icons.cache_cleared');
  }
</script>

<section class="icons-settings">
  <div class="header-row">
    <SectionLabel label={t('icons.title')} id="icons-label" />
    <Button variant="filled" onclick={() => (pickerOpen = true)}>
      {t('icons.add_icon')}
    </Button>
  </div>

  {#if loading}
    <Progress label={t('app.loading')} />
  {:else}
    {#if error}
      <Banner
        tone="error"
        message={error}
        action={{ label: t('actions.retry'), onclick: retryError }}
      />
    {/if}
    {#if notice}
      <Banner tone="info" message={notice} />
    {/if}

    <div class="card">
      <p class="quota-text">
        {t('icons.quota', {
          count: icons.length,
          maxCount: limits.max_count,
          usedKb,
          maxKb,
        })}
      </p>
      <Progress
        variant="stepped"
        label={t('icons.title')}
        value={Math.min(limits.max_total_bytes, usedBytes)}
        max={limits.max_total_bytes}
      />
    </div>

    <div class="card">
      <SectionLabel label={t('icons.limits_title')} />
      {#if isUsbStorage && isAdmin}
        <p class="muted">{t('icons.limits_usb_free', { freeMb: freeUsbMb })}</p>
        <div class="limits-grid">
          <TextField
            label={t('icons.limits_max_icon_kb')}
            type="number"
            min={USB_ICON_LIMIT_BOUNDS.minIconKb}
            max={USB_ICON_LIMIT_BOUNDS.maxIconKb}
            bind:value={maxIconKb}
          />
          <TextField
            label={t('icons.limits_max_count')}
            type="number"
            min={USB_ICON_LIMIT_BOUNDS.minCount}
            max={USB_ICON_LIMIT_BOUNDS.maxCount}
            bind:value={maxCount}
          />
          <TextField
            label={t('icons.limits_max_total_kb')}
            type="number"
            min={USB_ICON_LIMIT_BOUNDS.minTotalKb}
            max={USB_ICON_LIMIT_BOUNDS.maxTotalKb}
            bind:value={maxTotalKb}
          />
        </div>
        {#if Number(maxIconKb) > 16}
          <p class="muted">{t('icons.limits_rf_note')}</p>
        {/if}
        <div class="actions-end">
          <Button variant="tonal" loading={savingLimits} onclick={handleSaveLimits}>
            {t('actions.save')}
          </Button>
        </div>
      {:else}
        <p class="muted">{t('icons.limits_flash_note')}</p>
      {/if}
    </div>

    <div class="card">
      <SectionLabel label={t('icons.cache_title')} />
      <p class="muted">
        {#if cacheInfo}
          {t('icons.cache_info', { count: cacheInfo.itemCount })}
        {:else}
          {t('icons.cache_empty')}
        {/if}
      </p>
      <div class="cache-actions">
        <Button variant="tonal" loading={refreshingCache} onclick={handleRefreshCatalog}>
          {t('icons.cache_refresh')}
        </Button>
        <Button variant="text" disabled={!cacheInfo} onclick={handleClearCache}>
          {t('icons.cache_clear')}
        </Button>
      </div>
    </div>

    {#if archive && isAdmin}
      <div class="card">
        <SectionLabel label={t('icons.archive_title')} />
        <p class="muted">
          {archive.icon_archive_installed
            ? t('icons.archive_installed', {
                size: oneDecimal((archive.icon_archive_bytes ?? 0) / (1024 * 1024)),
              })
            : t('icons.archive_absent')}
        </p>
        <SwitchRow
          label={t('icons.archive_keep')}
          description={t('icons.archive_keep_hint')}
          checked={archive.icon_archive_keep === true}
          disabled={savingArchive}
          onchange={(keep) => void setArchiveKeep(keep)}
        />
      </div>
    {/if}

    {#if icons.length === 0}
      <EmptyState message={t('icons.empty_hub')}>
        {#snippet action()}
          <Button variant="filled" onclick={() => (pickerOpen = true)}>
            {t('icons.add_icon')}
          </Button>
        {/snippet}
      </EmptyState>
    {:else}
      <ListGroup labelledby="icons-label">
        {#each icons as icon (icon.filename)}
          <ListRow
            title={icon.filename}
            subtitle={t('backup_gist.size_kb', { size: oneDecimal(icon.size / 1024) })}
          >
            {#snippet leading()}
              <HubImage src={icon.url} alt="" size={40} />
            {/snippet}
            {#snippet trailing()}
              <Menu
                label={t('devices.more', { name: icon.filename })}
                items={[
                  { id: 'push', label: t('icons.push_remote') },
                  { id: 'delete', label: t('actions.delete') },
                ]}
                onselect={(action) => act(icon, action)}
              >
                {#snippet trigger()}<Icon paths={morePaths} />{/snippet}
              </Menu>
            {/snippet}
          </ListRow>
        {/each}
      </ListGroup>
    {/if}
  {/if}
</section>

<IconPickerSheet
  open={pickerOpen}
  onclose={() => (pickerOpen = false)}
  onselect={async (filename) => {
    pickerOpen = false;
    notice = t('icons.saved', { filename });
    await loadAll();
  }}
/>

<Dialog
  open={pendingDelete !== null}
  title={t('actions.delete')}
  message={pendingDelete ? t('icons.delete_confirm', { name: pendingDelete.filename }) : ''}
  destructive
  confirmLabel={t('actions.delete')}
  cancelLabel={t('actions.cancel')}
  onconfirm={confirmDelete}
  oncancel={() => (pendingDelete = null)}
/>

<style>
  .icons-settings {
    display: flex;
    flex-direction: column;
    gap: 16px;
  }

  .header-row {
    display: flex;
    flex-wrap: wrap;
    align-items: center;
    justify-content: space-between;
    gap: 12px;
  }

  .card {
    display: flex;
    flex-direction: column;
    gap: 12px;
    padding: 16px;
    border: 1px solid var(--outline);
    border-radius: var(--radius-card, 20px);
    background: var(--surface-container, var(--key));
  }

  .quota-text {
    margin: 0;
    font-weight: 500;
  }

  .muted {
    margin: 0;
    color: var(--text-variant);
    font-size: 13px;
  }

  .limits-grid {
    display: grid;
    grid-template-columns: repeat(auto-fit, minmax(160px, 1fr));
    gap: 12px;
  }

  .actions-end {
    display: flex;
    justify-content: flex-end;
  }

  .cache-actions {
    display: flex;
    flex-wrap: wrap;
    gap: 8px;
  }
</style>
