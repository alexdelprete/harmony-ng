import { cleanup, render, screen, waitFor, within } from '@testing-library/svelte';
import userEvent from '@testing-library/user-event';
import { afterEach, describe, expect, it, vi } from 'vitest';
import { appSnackbar } from '../../../lib/components/snackbar.svelte.js';
import { routerContext } from '../../../lib/router/context';
import { createRouter } from '../../../lib/router/router.svelte';
import { HubError } from '../../../lib/services/http';
import type { SessionStatus } from '../../../lib/services/session.svelte';
import { LocalStorageStore } from '../../../lib/services/storage';
import type {
  HubSnapshot,
  HubUpdateStatus,
  InstalledPlugin,
  MarketplacePlugin,
  RfSlot,
  RfStatusEvent,
} from '../../../lib/services/types';
import { marketplaceFixture, runningPlugin } from '../../../test/fixtures/plugins';
import { rfStatusFixture } from '../../../test/fixtures/rfStatus';
import { hubSettingsFixture } from '../../../test/fixtures/settings';
import { mockHubHttp } from '../../../test/mock-hub-http';
import { HubUpdate } from '../../update/hub-update.svelte';
import { Updates } from '../../update/updates.svelte';
import UpdatesScreen from './UpdatesScreen.svelte';

const [ultimate, companion] = rfStatusFixture.slots as [RfSlot, RfSlot];
const remoteOffered: RfStatusEvent = {
  ...rfStatusFixture,
  slots: [{ ...ultimate, sw_version: '4.0.0', ota_available: true }, companion],
};
const current = (version: string, extra: Partial<HubUpdateStatus> = {}): HubUpdateStatus => ({
  current_version: version,
  remote_version: version,
  update_available: false,
  update_state: 'idle',
  channel: 'stable',
  ...extra,
});
const hubOffers = current('4.0.0', { update_available: true, remote_version: '4.1.0' });

const remoteNone: RfStatusEvent = {
  ...rfStatusFixture,
  slots: [{ ...ultimate, sw_version: '4.1.0', ota_available: false }, companion],
};

const remoteUsb: RfStatusEvent = {
  ...rfStatusFixture,
  slots: [{ ...ultimate, sw_version: '4.0.0', needs_usb: true }, companion],
};
const [tvOffer] = marketplaceFixture as [MarketplacePlugin, ...MarketplacePlugin[]];
const twoOffers: MarketplacePlugin[] = [tvOffer, { ...tvOffer, id: 'demo-tv-2' }];
const twoInstalled: InstalledPlugin[] = [runningPlugin, { ...runningPlugin, id: 'demo-tv-2' }];

async function setup(
  status: HubUpdateStatus,
  {
    rfStatus = remoteOffered,
    catalog = marketplaceFixture,
    checkResult,
    checkFailure,
    catalogFailure,
    session = 'signed-in',
    installed = [runningPlugin],
  }: {
    rfStatus?: RfStatusEvent;
    catalog?: readonly MarketplacePlugin[];
    checkResult?: { ok: boolean; update_available: boolean; remote_version: string };
    checkFailure?: Error;
    /** The catalog's downloads (`?refresh=1`) fail; the Hub's own copy answers. */
    catalogFailure?: Error;
    session?: SessionStatus;
    installed?: InstalledPlugin[];
  } = {},
) {
  const http = mockHubHttp(
    async (path: string): Promise<unknown> => {
      if (path === '/api/update-status') return status;
      if (path === '/api/settings') return hubSettingsFixture;
      if (path === '/api/plugins') return { ok: true, plugins: installed };
      if (path.startsWith('/api/plugins/marketplace')) {
        if (catalogFailure && path.endsWith('?refresh=1')) throw catalogFailure;
        return { marketplace: catalog };
      }
      throw new Error(`unexpected GET ${path}`);
    },
    async (path: string): Promise<unknown> => {
      if (path !== '/api/update-check') return { ok: true };
      if (checkFailure) throw checkFailure;
      return (
        checkResult ?? {
          ok: true,
          update_available: false,
          remote_version: status.current_version,
        }
      );
    },
  );
  const update = new HubUpdate(http, new LocalStorageStore(null), { show: vi.fn() });
  await update.read();
  const hub = {
    rfStatus,
    snapshot: { hub: { hub_name: 'Living room', version: status.current_version } } as HubSnapshot,
  };
  const updates = new Updates(http, update, hub, { status: session }, new LocalStorageStore(null));
  render(UpdatesScreen, {
    props: { http, hub, update, updates },
    context: routerContext(createRouter()),
  });
  await screen.findByRole('list', { name: '3 · Plugins' });
  await waitFor(() => expect(updates.plugins).not.toBeNull());
  return { http, update, updates };
}

const group = (name: string) => within(screen.getByRole('list', { name }));

afterEach(() => appSnackbar().clear());

describe('UpdatesScreen', () => {
  it('offers the Hub first and holds the remotes and plugins, saying why', async () => {
    const { update } = await setup(hubOffers);

    expect(group('1 · Hub').getByText('4.0.0 → 4.1.0 · Update available')).toBeInTheDocument();
    expect(screen.getByText(/Remotes update once the Hub is up to date/)).toBeInTheDocument();
    expect(screen.getByText(/Plugins update once the Hub is up to date/)).toBeInTheDocument();
    expect(group('2 · Remotes').getByText('4.0.0 → 4.1.0 · after the Hub')).toBeInTheDocument();
    expect(group('3 · Plugins').getByText('1.2.0 → 1.3.0 · after the Hub')).toBeInTheDocument();
    expect(group('2 · Remotes').queryByRole('button')).toBeNull();
    expect(group('3 · Plugins').queryByRole('button')).toBeNull();
    expect(screen.getByText('To install: the Hub, in this order.')).toBeInTheDocument();

    // The Hub's own Update asks the app's question, with the token of a private source.
    await userEvent.type(screen.getByLabelText('GitHub token'), 'ghp_x');
    await userEvent.click(group('1 · Hub').getByRole('button', { name: 'Update' }));
    expect(update.pendingInstall).toEqual({ token: 'ghp_x' });
  });

  it('asks before Update all, then runs it with the token', async () => {
    const { updates } = await setup(hubOffers);
    const all = vi.spyOn(updates, 'updateAll').mockResolvedValue();
    await userEvent.type(screen.getByLabelText('GitHub token'), 'ghp_x');
    await userEvent.click(screen.getByRole('button', { name: 'Update all' }));
    const dialog = screen.getByRole('dialog', { name: 'Update everything?' });
    expect(dialog).toHaveTextContent(/restarts its services first/);
    await userEvent.click(within(dialog).getByRole('button', { name: 'Update all' }));
    expect(all).toHaveBeenCalledWith('ghp_x');
  });

  it('turns Update all and Check off for a token the Hub would ignore', async () => {
    await setup(hubOffers);
    await userEvent.type(screen.getByLabelText('GitHub token'), 'ghp x');
    expect(screen.getByRole('button', { name: 'Update all' })).toBeDisabled();
    expect(screen.getByRole('button', { name: 'Check' })).toBeDisabled();
  });

  it('with the Hub current, updates a remote after its question and a plugin at once', async () => {
    const { updates } = await setup(current('4.1.0'));
    const one = vi.spyOn(updates, 'updateOne').mockResolvedValue();
    expect(
      screen.getByText('To install: 1 remote and 1 plugin, in this order.'),
    ).toBeInTheDocument();
    expect(screen.queryByText(/update once the Hub is up to date/)).toBeNull();

    await userEvent.click(group('2 · Remotes').getByRole('button', { name: 'Update' }));
    const dialog = screen.getByRole('dialog', { name: 'Update Harmony Ultimate?' });
    await userEvent.click(within(dialog).getByRole('button', { name: 'Start the update' }));
    expect(one).toHaveBeenLastCalledWith(expect.objectContaining({ key: 'remote:1' }));

    await userEvent.click(group('3 · Plugins').getByRole('button', { name: 'Update' }));
    expect(one).toHaveBeenLastCalledWith(expect.objectContaining({ key: 'plugin:demo-tv' }));
  });

  it('does not call a remote newer than the Hub up to date', async () => {
    const newer = { ...ultimate, sw_version: '4.2.0', ota_available: false };
    await setup(current('4.1.3'), {
      rfStatus: { ...rfStatusFixture, slots: [newer, companion] },
    });

    const remotes = group('2 · Remotes');
    expect(remotes.getByText('Harmony Ultimate · slot 1')).toBeInTheDocument();
    expect(remotes.getByText(/update the Hub to 4\.2\.0 or later/)).toBeInTheDocument();
    expect(remotes.queryByText('All remotes are up to date.')).toBeNull();
    expect(screen.queryByText('Everything is up to date.')).toBeNull();
  });

  it('shows where Update all stopped and offers to carry on', async () => {
    const { updates } = await setup(current('4.1.0'));
    updates.finished = {
      'remote:1': {
        item: updates.remotes[0]!,
        result: { kind: 'failed', message: 'The remote did not answer.' },
      },
    };
    expect(await screen.findByText('Stopped at Harmony Ultimate')).toBeInTheDocument();
    expect(screen.getAllByText(/The remote did not answer\./)).toHaveLength(2);
    expect(screen.getByRole('button', { name: 'Carry on' })).toBeEnabled();
    expect(group('2 · Remotes').getByRole('button', { name: 'Retry' })).toBeEnabled();
  });

  it('names the development build installed, and checks the Hub and the catalog again', async () => {
    const { http } = await setup(
      current('4.0.0.24', {
        build: {
          kind: 'pr',
          dev: true,
          pr: 317,
          branch: null,
          commit: 'abc1234',
          version: '4.0.0.24',
        },
      }),
    );
    expect(
      group('1 · Hub').getByText(/Development build: pull request #317, commit abc1234/),
    ).toBeInTheDocument();
    await userEvent.click(screen.getByRole('button', { name: 'Check' }));
    expect(http.post).toHaveBeenCalledWith('/api/update-check', {}, expect.anything());
    expect(http.get).toHaveBeenCalledWith('/api/plugins/marketplace?refresh=1', expect.anything());
    await waitFor(() =>
      expect(appSnackbar().current?.message).toBe('Updates available: 1 remote and 1 plugin.'),
    );
  });

  it('says on Check what was found and what could not be checked', async () => {
    const cases: Array<{
      name: string;
      options: Parameters<typeof setup>[1];
      expected: string;
    }> = [
      {
        name: 'zero updates',
        options: { rfStatus: remoteNone, catalog: [] },
        expected: 'No update found.',
      },
      {
        name: 'Hub-only update',
        options: {
          rfStatus: remoteNone,
          catalog: [],
          checkResult: { ok: true, update_available: true, remote_version: 'v4.1.0' },
        },
        expected: 'Version 4.1.0 is available.',
      },
      {
        name: 'plugin-only update',
        options: { rfStatus: remoteNone, catalog: marketplaceFixture },
        expected: 'Update available: 1 plugin.',
      },
      {
        name: 'remote and plugin updates',
        options: { rfStatus: remoteOffered, catalog: marketplaceFixture },
        expected: 'Updates available: 1 remote and 1 plugin.',
      },
      {
        name: 'Hub, remote, and plugin updates',
        options: {
          rfStatus: remoteOffered,
          catalog: marketplaceFixture,
          checkResult: { ok: true, update_available: true, remote_version: '4.1.0' },
        },
        expected: 'Updates available: Hub 4.1.0, 1 remote, and 1 plugin.',
      },
      {
        name: 'Hub and plugin updates',
        options: {
          rfStatus: remoteNone,
          checkResult: { ok: true, update_available: true, remote_version: '4.1.0' },
        },
        expected: 'Updates available: Hub 4.1.0 and 1 plugin.',
      },
      {
        name: 'two plugin updates: the plural is the total’s',
        options: { rfStatus: remoteNone, catalog: twoOffers, installed: twoInstalled },
        expected: 'Updates available: 2 plugins.',
      },
      {
        name: 'updates that cannot be done from here (USB, sign-in off) do not count',
        options: { rfStatus: remoteUsb, session: 'open' },
        expected: 'No update found.',
      },
      {
        name: 'a catalog that could not be downloaded',
        options: { rfStatus: remoteNone, catalogFailure: new HubError('http', 'no route') },
        expected: 'The catalogue could not be downloaded: no route',
      },
      {
        name: 'a remote, and a catalog that could not be downloaded',
        options: { catalogFailure: new HubError('http', 'no route') },
        expected: 'Update available: 1 remote. The catalogue could not be downloaded: no route',
      },
      {
        name: 'a failed Hub check, with the plugins found',
        options: { rfStatus: remoteNone, checkFailure: new HubError('http', 'no answer') },
        expected: 'Update available: 1 plugin. The Hub could not check for updates: no answer',
      },
    ];

    for (const testCase of cases) {
      appSnackbar().clear();
      await setup(current('4.0.0'), testCase.options);
      await userEvent.click(screen.getByRole('button', { name: 'Check' }));
      await waitFor(() => expect(appSnackbar().current?.message).toBe(testCase.expected));
      cleanup();
    }
  });

  it('checks with the token of a private source', async () => {
    const { http } = await setup(current('4.1.0'), { rfStatus: remoteNone, catalog: [] });
    await userEvent.type(screen.getByLabelText('GitHub token'), ' ghp_x ');
    await userEvent.click(screen.getByRole('button', { name: 'Check' }));
    expect(http.post).toHaveBeenCalledWith(
      '/api/update-check',
      { token: 'ghp_x' },
      expect.anything(),
    );
    await waitFor(() => expect(appSnackbar().current?.message).toBe('No update found.'));
  });

  it('says that the check failed when the Hub could not read its update source', async () => {
    const failed = 'The Hub could not check for updates: The update source could not be read.';
    const { http } = await setup(current('4.1.0', { last_check: 1_000 }), {
      rfStatus: remoteNone,
      catalog: [],
    });
    await userEvent.click(screen.getByRole('button', { name: 'Check' }));
    await waitFor(() => expect(appSnackbar().current?.message).toBe(failed));

    // A Hub that says so itself, in English: its reason is shown for a development channel only.
    for (const [channel, reason, shown] of [
      ['stable', 'Could not fetch remote version from https://example.invalid/ota', failed],
      ['beta', 'Could not fetch remote version from https://example.invalid/ota', failed],
      [
        'pr',
        'No build published for the pr:317 channel',
        'The Hub could not check for updates: No build published for the pr:317 channel',
      ],
    ]) {
      appSnackbar().clear();
      vi.mocked(http.post).mockRejectedValueOnce(
        new HubError('http', reason, {
          status: 502,
          data: { ok: false, status: 'source_unread', channel },
        }),
      );
      await userEvent.click(screen.getByRole('button', { name: 'Check' }));
      await waitFor(() => expect(appSnackbar().current?.message).toBe(shown));
    }
  });

  it('carries on a run kept over the reload once the state it plans from is read', async () => {
    const resume = vi.spyOn(Updates.prototype, 'resume').mockResolvedValue();
    const { updates } = await setup(current('4.1.0'));
    expect(updates.plugins).not.toBeNull();
    await waitFor(() => expect(resume).toHaveBeenCalledOnce());
    resume.mockRestore();
  });

  it('says that a Hub has no USB recovery, also with nothing to update', async () => {
    await setup(current('4.1.0', { uboot_ng: false }));
    expect(
      await screen.findByRole('heading', { name: 'This Hub has no USB recovery (U-Boot-NG)' }),
    ).toBeInTheDocument();
    cleanup();
    await setup(current('4.1.0', { uboot_ng: null }));
    expect(await screen.findByRole('button', { name: 'Update all' })).toBeInTheDocument();
    expect(screen.queryByRole('heading', { name: /no USB recovery/ })).not.toBeInTheDocument();
  });

  it('warns a Hub that tests development builds, and links the installer app of their release', async () => {
    const link = { name: 'Get the installer app' };
    await setup(current('4.9.0.61', { uboot_ng: false, channel: 'nightly' }));
    expect(await screen.findByText(/they install all the same/)).toBeInTheDocument();
    expect(screen.getByRole('link', link)).toHaveAttribute(
      'href',
      'https://github.com/Harmony-NG/harmony-ng/releases/tag/v4.9.0',
    );
    cleanup();
    await setup(current('4.1.0', { uboot_ng: false }));
    expect(await screen.findByText(/do not install online/)).toBeInTheDocument();
  });

  it('says why the Hub went back from an update and what was lost, and lets it be tried again', async () => {
    const back = { version: '4.1.0', to: '4.0.0', reason: 'hub_rf' };
    const { update } = await setup({ ...hubOffers, update_rolled_back: back });
    const notice = screen.getByRole('region', {
      name: 'Version 4.1.0 did not work: back to 4.0.0.',
    });
    expect(notice).toHaveTextContent('talks to the Harmony remotes did not work.');
    expect(notice).toHaveTextContent(/Settings, accounts and passwords .* Pair again/);

    const hub = group('1 · Hub');
    expect(hub.getByText('4.0.0 → 4.1.0 · Did not work last time')).toBeInTheDocument();
    // The remotes and the plugins follow the version that runs.
    expect(group('2 · Remotes').getByRole('button', { name: 'Update' })).toBeEnabled();
    await userEvent.click(hub.getByRole('button', { name: 'Retry' }));
    expect(update.pendingInstall).toEqual({ token: '' });
  });

  it('does not say that settings were lost when the new version never ran', async () => {
    const back = { version: '4.1.0', to: '4.0.0', reason: 'files' };
    await setup({ ...hubOffers, update_rolled_back: back });
    const notice = screen.getByRole('region', {
      name: 'Version 4.1.0 did not work: back to 4.0.0.',
    });
    expect(notice).toHaveTextContent('Not every file of the new version could be installed.');
    expect(notice).not.toHaveTextContent('Settings, accounts and passwords');
  });

  it('still offers Retry when Update all failed with the version the Hub went back from', async () => {
    const back = { version: '4.1.0', to: '4.0.0', reason: 'hub_rf' };
    const { updates } = await setup({ ...hubOffers, update_rolled_back: back });
    updates.finished = {
      hub: { item: updates.hubEntry!, result: { kind: 'failed', message: 'It went back.' } },
    };
    const hub = group('1 · Hub');
    expect(await hub.findByText('4.0.0 → 4.1.0 · It went back.')).toBeInTheDocument();
    expect(hub.getByRole('button', { name: 'Retry' })).toBeEnabled();
  });

  it('points a version for the release bundle to its release page, without Update', async () => {
    const open = vi.spyOn(window, 'open').mockReturnValue(null);
    await setup(current('4.0.0', { update_available: true, remote_version: '5.0.0' }));
    const hub = group('1 · Hub');
    expect(hub.getByText(/Installs with the release bundle only/)).toBeInTheDocument();
    expect(hub.queryByRole('button', { name: 'Update' })).toBeNull();
    await userEvent.click(hub.getByRole('button', { name: 'Release page' }));
    expect(open).toHaveBeenCalledWith(
      'https://github.com/Harmony-NG/harmony-ng/releases/tag/v5.0.0',
      '_blank',
      'noopener',
    );
    open.mockRestore();
  });
});
