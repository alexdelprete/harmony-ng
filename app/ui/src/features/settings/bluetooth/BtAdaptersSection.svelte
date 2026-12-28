<script lang="ts">
  import { onMount } from 'svelte';
  import Button from '../../../lib/components/Button.svelte';
  import ListGroup from '../../../lib/components/ListGroup.svelte';
  import ListRow from '../../../lib/components/ListRow.svelte';
  import SectionLabel from '../../../lib/components/SectionLabel.svelte';
  import SelectField from '../../../lib/components/SelectField.svelte';
  import { showFailure, type SnackbarService } from '../../../lib/components/snackbar.svelte.js';
  import TextField from '../../../lib/components/TextField.svelte';
  import { t } from '../../../lib/i18n/index.svelte';
  import {
    getBtAdapters,
    saveBtAdapters,
    type BluetoothHttp,
  } from '../../../lib/services/bluetooth';
  import { getKernelPackages, kernelPackageAction } from '../../../lib/services/kernelPackages';
  import {
    BT_ROLES,
    type BtAdaptersConfig,
    type BtAdaptersInfo,
    type BtRole,
    type KernelPackage,
  } from '../../../lib/services/types';
  import { errorMessage } from '../../../lib/util/errors';
  import KernelPackagesPanel from '../KernelPackagesPanel.svelte';
  import {
    adapterName,
    adaptersConfig,
    adaptersShown,
    addAdapter,
    addWaiting,
    canAdd,
    canPage,
    isAdaptersInfo,
    isWaiting,
    removeAdapter,
    sameAdapters,
    setLabel,
    setRole,
    unlistedAdapters,
  } from './bt-adapters';

  /**
   * Settings, Bluetooth, adapters (docs/API.md 6.10): with a second adapter plugged in or
   * configured, which adapter does which job. Saving restarts Bluetooth. A Hub that needs the
   * `usb-bluetooth` package sees no USB adapter before one is set up and the Hub restarted: there
   * the section also shows with one adapter, to set up the first.
   */
  interface Props {
    http: BluetoothHttp;
    snackbar: Pick<SnackbarService, 'show'>;
  }

  let { http, snackbar }: Props = $props();

  let info = $state.raw<BtAdaptersInfo | null>(null);
  let config = $state.raw<BtAdaptersConfig | null>(null);
  let saving = $state(false);
  /** The Hub's USB Bluetooth drivers; undefined on a system that does not take them as a package. */
  let drivers = $state.raw<KernelPackage | undefined>();
  let saves = $state(0);

  const stored = $derived(info ? adaptersConfig(info) : null);
  const dirty = $derived(Boolean(config && stored && !sameAdapters(config, stored)));
  const unlisted = $derived(config && info ? unlistedAdapters(config, info.present) : []);
  const options = $derived(
    (config?.adapters ?? [])
      .filter((each) => !isWaiting(each))
      .map((each) => ({ value: each.id, label: adapterName(each) })),
  );

  const shown = $derived(adaptersShown(info));
  const waiting = $derived(Boolean(config?.adapters.some(isWaiting)));

  function roleHint(role: BtRole): string | undefined {
    if (role === 'page' && canPage(info, config!.roles.page) === false) {
      return t('bt_adapters.page_unsupported');
    }
    // the link keys stay with the old adapter
    if (role === 'hid_host' && config!.roles.hid_host !== stored?.roles.hid_host) {
      return t('bt_adapters.hid_host_moved');
    }
    return undefined;
  }

  async function readDrivers(): Promise<void> {
    const status = await getKernelPackages(http).catch(() => null); // an older Hub: no packages
    drivers = status?.packages?.find((each) => each.name === 'usb-bluetooth');
  }

  async function load(): Promise<void> {
    try {
      const next = await getBtAdapters(http);
      if (!isAdaptersInfo(next)) return;
      info = next;
      config = adaptersConfig(next);
    } catch {
      // an older Hub without the route: nothing to show
      info = null;
    }
  }

  /** What the row says of an adapter: its address or hciN, and whether its Bluetooth runs. */
  function detail(id: string): string {
    const live = info?.adapters.find((each) => each.id === id);
    const own = config?.adapters.find((each) => each.id === id);
    if (own && isWaiting(own)) return t('bt_adapters.waiting');
    const where = [own?.addr ?? live?.local_addr, own?.hci].filter(Boolean).join(' · ');
    const state = live ? t(live.running ? 'bt_adapters.running' : 'bt_adapters.stopped') : '';
    return [where, state].filter(Boolean).join(' · ');
  }

  async function save(): Promise<void> {
    if (!config) return;
    saving = true;
    try {
      await saveBtAdapters(http, config);
      await Promise.all([load(), readDrivers()]);
      const restart = Boolean(
        info?.multi && drivers && (!drivers.installed || drivers.restart_needed),
      );
      if (restart && !drivers?.installed) {
        // else the next boot installs it, and the adapter works only after one more restart;
        // the drivers row shows a failed install
        await kernelPackageAction(http, 'install', 'usb-bluetooth').catch(() => undefined);
      }
      saves += 1;
      if (restart) snackbar.show(t('bt_adapters.saved_restart'), { duration: 10000 });
      else snackbar.show(t('bt_adapters.saved'));
    } catch (error) {
      showFailure(snackbar, t('bt_adapters.failed', { error: errorMessage(error) }));
    } finally {
      saving = false;
    }
  }

  onMount(() => {
    void load();
    void readDrivers();
  });
</script>

{#if config && (shown || drivers)}
  <section aria-labelledby="bt-adapters">
    <SectionLabel label={t('bt_adapters.title')} id="bt-adapters" />
    <p class="help">{t('bt_adapters.intro')}</p>
    <ListGroup labelledby="bt-adapters">
      {#each config.adapters as adapter (adapter.id)}
        <ListRow title={adapterName(adapter)} subtitle={detail(adapter.id)}>
          {#snippet trailing()}
            {#if adapter.id !== 'default'}
              <Button
                size="small"
                variant="text"
                onclick={() => (config = removeAdapter(config!, adapter.id))}
              >
                {t('bt_adapters.remove')}
              </Button>
            {/if}
          {/snippet}
        </ListRow>
        <li class="field">
          <TextField
            label={t('bt_adapters.label')}
            maxlength={32}
            value={adapter.label ?? ''}
            placeholder={adapter.id === 'default' ? t('bt_adapters.default_label') : adapter.id}
            oninput={(event: Event) =>
              (config = setLabel(
                config!,
                adapter.id,
                (event.currentTarget as HTMLInputElement).value,
              ))}
          />
        </li>
      {/each}
      {#each unlisted as found (found.hci)}
        <ListRow
          title={t('bt_adapters.found', { hci: found.hci, bus: found.bus })}
          subtitle={found.addr}
        >
          {#snippet trailing()}
            <Button
              size="small"
              variant="tonal"
              disabled={!canAdd(config!)}
              onclick={() => (config = addAdapter(config!, found))}
            >
              {t('bt_adapters.add')}
            </Button>
          {/snippet}
        </ListRow>
      {/each}
      {#if drivers && config.adapters.length === 1 && !unlisted.length}
        <ListRow title={t('bt_adapters.usb')} subtitle={t('bt_adapters.usb_hint')}>
          {#snippet trailing()}
            <Button size="small" variant="tonal" onclick={() => (config = addWaiting(config!))}>
              {t('bt_adapters.add')}
            </Button>
          {/snippet}
        </ListRow>
      {/if}
    </ListGroup>
    {#if waiting}
      <p class="help">{t('bt_adapters.waiting_help')}</p>
    {/if}
    {#if info?.multi && drivers}
      {#key saves}
        <KernelPackagesPanel names={['usb-bluetooth']} {http} />
      {/key}
    {/if}

    {#if shown}
      <SectionLabel label={t('bt_adapters.roles')} id="bt-adapter-roles" level={3} />
      <ListGroup labelledby="bt-adapter-roles">
        {#each BT_ROLES as role (role)}
          <li class="field">
            <SelectField
              label={t(`bt_adapters.role_${role}`)}
              {options}
              value={config.roles[role]}
              hint={roleHint(role)}
              onchange={(id) => (config = setRole(config!, role, id))}
            />
          </li>
        {/each}
      </ListGroup>
    {/if}
    <div class="actions">
      <Button size="small" disabled={!dirty || saving} onclick={() => void save()}>
        {t('bt_adapters.save')}
      </Button>
      {#if dirty}
        <Button size="small" variant="text" onclick={() => (config = stored)}>
          {t('actions.cancel')}
        </Button>
      {/if}
    </div>
  </section>
{/if}

<style>
  li {
    list-style: none;
  }

  .field {
    padding: var(--space-2) var(--space-4) var(--space-3);
  }

  .help {
    margin: 0 0 var(--space-2);
    color: var(--text-variant);
    font-size: var(--size-label);
    line-height: 1.5;
  }

  .actions {
    display: flex;
    flex-wrap: wrap;
    gap: var(--space-2);
    margin-block: var(--space-3) var(--space-5);
  }
</style>
