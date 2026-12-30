import { afterEach, describe, expect, it, vi } from 'vitest';
import { HubError } from '../../lib/services/http';
import { LocalStorageStore } from '../../lib/services/storage';
import type {
  HubUpdateStatus,
  InstalledPlugin,
  MarketplacePlugin,
  RfOtaState,
  RfSlot,
  RfStatus,
} from '../../lib/services/types';
import { marketplaceFixture, runningPlugin } from '../../test/fixtures/plugins';
import { rfStatusFixture } from '../../test/fixtures/rfStatus';
import { holdNextCall, mockHubHttp } from '../../test/mock-hub-http';
import { HubUpdate } from './hub-update.svelte';
import { Updates } from './updates.svelte';

const [ultimate, companion] = rfStatusFixture.slots as [RfSlot, RfSlot];
const idleOta = rfStatusFixture.ota as RfOtaState;

const rf = (ota: Partial<RfOtaState>, slot: Partial<RfSlot>): RfStatus => ({
  ...rfStatusFixture,
  ota: { ...idleOta, ...ota },
  slots: [{ ...ultimate, ...slot }, companion],
});
const offered = rf({}, { sw_version: '4.0.0', ota_available: true });
const sending = rf(
  { in_progress: true, slot: 1, status: 1, sent_chunks: 50, total_chunks: 100 },
  { sw_version: '4.0.0', ota_available: true },
);
const installed = rf({ slot: 1, status: 2 }, { sw_version: '4.1.0', ota_available: false });
const current = (version: string): HubUpdateStatus => ({
  current_version: version,
  remote_version: version,
  update_available: false,
  update_state: 'idle',
});

interface HubState {
  status: HubUpdateStatus;
  /** The answers of `GET /api/rf/status`, in order; the last one stays. */
  rf: RfStatus[];
  installed: InstalledPlugin[];
  catalog: MarketplacePlugin[];
  pluginFailure?: Error;
}

/** A Hub that answers the Updates screen's calls as `state` says; posts are logged. */
function setup(initial: Partial<HubState> = {}, stored = new LocalStorageStore(null)) {
  const state: HubState = {
    status: current('4.1.0'),
    rf: [offered],
    installed: [runningPlugin],
    catalog: marketplaceFixture,
    ...initial,
  };
  const posts: string[] = [];
  const http = mockHubHttp(
    async (path: string): Promise<unknown> => {
      if (path === '/api/update-status') return state.status;
      if (path === '/api/plugins') return { ok: true, plugins: state.installed };
      if (path.startsWith('/api/plugins/marketplace')) return { marketplace: state.catalog };
      if (path === '/api/rf/status') return state.rf.length > 1 ? state.rf.shift() : state.rf[0];
      throw new Error(`unexpected GET ${path}`);
    },
    async (path: string, body?: { url?: string }): Promise<unknown> => {
      posts.push(body?.url ? `${path} ${body.url}` : path);
      if (path === '/api/plugins/install') {
        if (state.pluginFailure) throw state.pluginFailure;
        state.installed = state.installed.map((plugin) =>
          plugin.id === 'demo-tv' ? { ...plugin, version: '1.3.0' } : plugin,
        );
      }
      if (path === '/api/update-apply') return { update_run: 'run-1' };
      return { ok: true };
    },
  );
  let now = 1_000_000;
  const update = new HubUpdate(http, new LocalStorageStore(null), { show: vi.fn() }, () => now);
  const hub = { rfStatus: state.rf[0] ?? null };
  const reload = vi.fn();
  const updates = new Updates(http, update, hub, { status: 'signed-in' }, stored, {
    now: () => now,
    wait: async () => {
      now += 2000;
    },
    reload,
  });
  return {
    http,
    state,
    posts,
    update,
    updates,
    reload,
    stored,
    advance: (ms: number) => (now += ms),
  };
}

async function ready(hub: ReturnType<typeof setup>): Promise<void> {
  await hub.update.read();
  await hub.updates.load();
}

afterEach(() => localStorage.clear());

describe('Updates', () => {
  it('counts the Hub and the remotes at once, the plugins once their catalog is read', async () => {
    const hub = setup({
      status: { ...current('4.0.0'), update_available: true, remote_version: '4.1.0' },
    });
    await hub.update.read();
    expect(hub.updates.plugins).toBeNull();
    // The Hub, and the remote that waits for it.
    expect(hub.updates.count).toBe(2);
    await hub.updates.load();
    expect(hub.updates.count).toBe(3);
    expect(hub.updates.steps.map((step) => step.key)).toEqual(['hub']);
  });

  it('updates the remotes, then the plugins, and ends each on its new version', async () => {
    const hub = setup({ rf: [offered, sending, installed] });
    await ready(hub);
    expect(hub.updates.steps.map((step) => step.key)).toEqual(['remote:1', 'plugin:demo-tv']);

    await hub.updates.updateAll();

    expect(hub.posts).toEqual([
      '/api/rf/ota-start?slot=1',
      `/api/plugins/install ${marketplaceFixture[0].download_url}`,
    ]);
    expect(hub.updates.run).toBeNull();
    expect(hub.updates.progress('remote:1')).toEqual({
      kind: 'done',
      version: '4.1.0',
      at: expect.any(Number),
    });
    expect(hub.updates.progress('plugin:demo-tv')).toEqual({
      kind: 'done',
      version: '1.3.0',
      at: expect.any(Number),
    });
    // Both stay listed with their result once nothing is offered any more.
    expect(hub.updates.groups.plugin.map((item) => item.key)).toEqual(['plugin:demo-tv']);
  });

  it('stops at the first failure: the plugins wait, the remote says what to do', async () => {
    const lowBattery = rf(
      { slot: 1, status: -1, error: 'Remote rejected OTA: Low battery (<40%)' },
      { ota_available: true },
    );
    const hub = setup({ rf: [offered, sending, lowBattery] });
    await ready(hub);

    await hub.updates.updateAll();

    expect(hub.posts).toEqual(['/api/rf/ota-start?slot=1']);
    expect(hub.updates.progress('remote:1')).toEqual({
      kind: 'failed',
      message:
        'The remote refused the update: its battery is below 40%. Charge it, then try again.',
    });
    expect(hub.updates.progress('plugin:demo-tv')).toBeNull();
  });

  it('ends as done when the remote reports its new version, even if no read saw the transfer', async () => {
    const back = rf({}, { sw_version: '4.1.0', ota_available: false });
    const hub = setup({ rf: [offered, back] });
    await ready(hub);
    await hub.updates.updateOne(hub.updates.remotes[0]!);
    expect(hub.updates.progress('remote:1')).toMatchObject({ kind: 'done', version: '4.1.0' });
  });

  it('calls a transfer that ends with the update still offered stopped, not done', async () => {
    const hub = setup({ rf: [offered, sending, offered] });
    await ready(hub);
    await hub.updates.updateOne(hub.updates.remotes[0]!);
    expect(hub.updates.progress('remote:1')).toEqual({
      kind: 'failed',
      message: 'The transfer stopped before the end. Try again to resume it.',
    });
  });

  it('says a remote that never starts is asleep or out of range', async () => {
    const hub = setup({ rf: [offered] });
    await ready(hub);
    await hub.updates.updateOne(hub.updates.remotes[0]!);
    expect(hub.updates.progress('remote:1')).toMatchObject({
      kind: 'failed',
      message: expect.stringMatching(/asleep or out of range/),
    });
  });

  it('stops a plugin that fails, with the Hub’s reason', async () => {
    const hub = setup({
      rf: [rf({}, { ota_available: false })],
      pluginFailure: new HubError('http', 'checksum mismatch', { status: 400 }),
    });
    await ready(hub);
    await hub.updates.updateAll();
    expect(hub.updates.progress('plugin:demo-tv')).toEqual({
      kind: 'failed',
      message: 'Installation failed: checksum mismatch',
    });
  });

  it('stops after the step under way when asked', async () => {
    const hub = setup({ rf: [offered, sending, installed] });
    await ready(hub);
    const running = hub.updates.updateAll();
    hub.updates.stopAfterStep();
    expect(hub.updates.progress('plugin:demo-tv')).toBeNull();
    await running;
    expect(hub.posts).toEqual(['/api/rf/ota-start?slot=1']);
    expect(hub.updates.progress('remote:1')).toMatchObject({ kind: 'done' });
  });

  it('updates the Hub first, reloads the app, then carries on with the rest', async () => {
    const stored = new LocalStorageStore(globalThis.localStorage, 'test.');
    const before = setup(
      { status: { ...current('4.0.0'), update_available: true, remote_version: '4.1.0' } },
      stored,
    );
    await ready(before);
    expect(before.updates.remotes[0]!.state).toEqual({ kind: 'locked' });
    expect(before.updates.steps.map((step) => step.key)).toEqual(['hub']);

    const running = before.updates.updateAll('ghp_x');
    await vi.waitFor(() => expect(before.update.following).toBe(true));
    expect(before.http.post).toHaveBeenCalledWith('/api/update-apply', { token: 'ghp_x' });
    // The Hub restarted on its new version: the app reloads to get its new web app.
    before.state.status = current('4.1.0');
    await before.update.read();
    await running;
    expect(before.reload).toHaveBeenCalledOnce();
    expect(before.posts).toEqual(['/api/update-apply']);

    // The reloaded app: the Hub is current, the remote goes next.
    const after = setup({ rf: [offered, sending, installed] }, stored);
    await ready(after);
    await after.updates.resume();
    expect(after.posts).toEqual([
      '/api/rf/ota-start?slot=1',
      `/api/plugins/install ${marketplaceFixture[0].download_url}`,
    ]);
    expect(after.updates.progress('hub')).toEqual({
      kind: 'done',
      version: '4.1.0',
      at: expect.any(Number),
    });
    expect(after.updates.groups.hub.map((item) => item.key)).toEqual(['hub']);
    expect(stored.get('updates.run')).toBeNull();
  });

  it('does not carry on a kept run that is old, or with the Hub still offering an update', async () => {
    const stored = new LocalStorageStore(globalThis.localStorage, 'test.');
    stored.set('updates.run', JSON.stringify({ at: 1_000_000 - 2 * 3_600_000, finished: {} }));
    const late = setup({}, stored);
    await ready(late);
    await late.updates.resume();
    expect(late.posts).toEqual([]);

    stored.set('updates.run', JSON.stringify({ at: 1_000_000, finished: {} }));
    const pending = setup(
      { status: { ...current('4.0.0'), update_available: true, remote_version: '4.1.0' } },
      stored,
    );
    await ready(pending);
    await pending.updates.resume();
    expect(pending.posts).toEqual([]);
  });

  it('needs no reload when nothing waits for the Hub', async () => {
    const hub = setup({
      status: { ...current('4.0.0'), update_available: true, remote_version: '4.1.0' },
      rf: [rf({}, { ota_available: false })],
      catalog: [],
    });
    await ready(hub);
    const running = hub.updates.updateAll();
    await vi.waitFor(() => expect(hub.update.following).toBe(true));
    hub.state.status = current('4.1.0');
    await hub.update.read();
    await running;
    expect(hub.reload).not.toHaveBeenCalled();
    expect(hub.updates.progress('hub')).toMatchObject({ kind: 'done', version: '4.1.0' });
  });

  it('ends a Hub update the Hub refused at once, with its reason', async () => {
    const hub = setup({
      status: { ...current('4.0.0'), update_available: true, remote_version: '4.1.0' },
    });
    await ready(hub);
    hub.http.post.mockRejectedValueOnce(
      new HubError('http', 'switching', { status: 409, data: { status: 'activity_switch' } }),
    );
    await hub.updates.updateAll();
    expect(hub.updates.progress('hub')).toEqual({
      kind: 'failed',
      message: 'An activity is switching: install again once it has finished.',
    });
    expect(hub.reload).not.toHaveBeenCalled();
  });

  it('asks the Hub at each read, shares a read under way, and retries after a failure', async () => {
    const hub = setup();
    const marketCalls = () =>
      hub.http.get.mock.calls.filter(([path]) => path.startsWith('/api/plugins/marketplace'));

    await Promise.all([hub.updates.loadCatalog(false), hub.updates.loadCatalog(false)]);
    expect(marketCalls()).toHaveLength(1);

    // A release published since: the next plain read shows it, the old entries stay until then.
    hub.state.catalog = [];
    const release = holdNextCall(hub.http.get);
    const read = hub.updates.loadCatalog(false);
    expect(hub.updates.catalog).toEqual(marketplaceFixture);
    release();
    await read;
    expect(marketCalls()).toHaveLength(2);
    expect(hub.updates.catalog).toEqual([]);

    await hub.updates.loadCatalog(true);
    expect(marketCalls()).toHaveLength(3);
    expect(marketCalls()[2]?.[0]).toBe('/api/plugins/marketplace?refresh=1');

    // A refresh failure keeps catalogError set so the next non-refresh load retries.
    const original = hub.http.get.getMockImplementation()!;
    hub.http.get.mockImplementation(async (path: string, ...rest: unknown[]) => {
      if (path.startsWith('/api/plugins/marketplace')) {
        throw new HubError('http', 'no route', { status: 502 });
      }
      return original(path, ...(rest as []));
    });
    await hub.updates.loadCatalog(true);
    expect(hub.updates.catalogError).toBe('no route');

    hub.http.get.mockImplementation(original);
    await hub.updates.loadCatalog(false);
    expect(hub.updates.catalogError).toBe('');
    expect(marketCalls()).toHaveLength(5);
  });

  it('refreshes after a plain read under way, once for two refreshes at a time', async () => {
    const hub = setup();
    const marketCalls = () =>
      hub.http.get.mock.calls
        .map(([path]) => path)
        .filter((path) => path.startsWith('/api/plugins/marketplace'));
    const release = holdNextCall(hub.http.get);
    const plain = hub.updates.loadCatalog(false);
    expect(hub.updates.catalogLoading).toBe(true);
    const refreshes = [hub.updates.loadCatalog(true), hub.updates.loadCatalog(true)];
    await Promise.resolve();
    expect(marketCalls()).toEqual(['/api/plugins/marketplace']);

    const releaseRefresh = holdNextCall(hub.http.get);
    release();
    await plain;
    await vi.waitFor(() =>
      expect(marketCalls()).toEqual([
        '/api/plugins/marketplace',
        '/api/plugins/marketplace?refresh=1',
      ]),
    );
    expect(hub.updates.catalogLoading).toBe(true);
    releaseRefresh();
    await Promise.all(refreshes);
    expect(marketCalls()).toHaveLength(2);
    expect(hub.updates.catalogLoading).toBe(false);
  });
});
