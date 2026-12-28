import { render, screen, waitFor, within } from '@testing-library/svelte';
import userEvent from '@testing-library/user-event';
import { describe, expect, it, vi } from 'vitest';
import type { BtAdaptersConfig, BtAdaptersInfo, KernelPackage } from '../../../lib/services/types';
import { mockHubHttp } from '../../../test/mock-hub-http';
import BtAdaptersSection from './BtAdaptersSection.svelte';

const internal = {
  hci: 'hci0',
  addr: '00:1A:7D:00:00:01',
  bus: 'uart',
  up: true,
  adapter: 'default',
};
const dongle = { hci: 'hci1', addr: '00:1B:DC:00:00:02', bus: 'usb', up: false, adapter: null };

const single: BtAdaptersInfo = {
  ok: true,
  multi: false,
  configured: false,
  adapters: [
    {
      id: 'default',
      hci: 'hci0',
      roles: ['ble_remote', 'hid_host', 'page', 'adv'],
      running: true,
      manufacturer: 10,
    },
  ],
  roles: { ble_remote: 'default', hid_host: 'default', page: 'default', adv: 'default' },
  present: [internal],
};

const bluetoothPackage = { name: 'usb-bluetooth', installed: false, needed: false, used: false };

function setup(info: BtAdaptersInfo, packages: KernelPackage[] = []) {
  const post = vi.fn(async (path: string, body: unknown) => {
    // the Hub stores what it is sent
    if (path === '/api/bt/adapters') {
      const { adapters, roles } = body as BtAdaptersConfig;
      info = {
        ...info,
        multi: adapters.length > 1,
        adapters: adapters.map((each) => ({ ...each, roles: [], running: false })),
        roles,
      };
    }
    return { ok: true };
  });
  const http = mockHubHttp(
    async (path: string): Promise<unknown> =>
      path === '/api/kernel-packages'
        ? { ok: true, build: packages.length ? 'abc' : '', packages, busy: false, message: '' }
        : info,
    post,
  );
  const snackbar = { show: vi.fn(() => 0) };
  render(BtAdaptersSection, { http, snackbar });
  return { http, post, snackbar };
}

describe('BtAdaptersSection', () => {
  it('stays hidden with one adapter', async () => {
    const { http } = setup(single);
    await waitFor(() => expect(http.get).toHaveBeenCalledWith('/api/bt/adapters'));
    expect(screen.queryByRole('heading', { name: 'Bluetooth adapters' })).toBeNull();
  });

  it('stays hidden on a Hub that answers something else', async () => {
    const { http } = setup({ ok: true, running: true } as unknown as BtAdaptersInfo);
    await waitFor(() => expect(http.get).toHaveBeenCalled());
    expect(screen.queryByRole('heading', { name: 'Bluetooth adapters' })).toBeNull();
  });

  it('adds a plugged-in dongle, gives it jobs and saves', async () => {
    const { post, snackbar } = setup({ ...single, present: [internal, dongle] });
    await screen.findByRole('heading', { name: 'Bluetooth adapters' });
    const save = screen.getByRole('button', { name: 'Save adapters' });
    expect(save).toBeDisabled();

    await userEvent.click(screen.getByRole('button', { name: 'Add' }));
    expect(screen.queryByRole('button', { name: 'Add' })).toBeNull();
    await userEvent.selectOptions(screen.getByLabelText('Keyboard and mouse for hosts'), 'usb1');
    await userEvent.selectOptions(screen.getByLabelText('Console wake'), 'usb1');
    await userEvent.click(save);

    await waitFor(() =>
      expect(post).toHaveBeenCalledWith('/api/bt/adapters', {
        adapters: [
          { id: 'default', hci: 'hci0' },
          { id: 'usb1', addr: '00:1B:DC:00:00:02' },
        ],
        roles: { ble_remote: 'default', hid_host: 'usb1', page: 'usb1', adv: 'default' },
      }),
    );
    expect(snackbar.show).toHaveBeenCalledWith('Adapters saved: Bluetooth restarts.');
  });

  it('sets up the first USB adapter on a Hub that cannot see it yet', async () => {
    const own = { ...single.adapters[0]!, hci: undefined };
    const { post, snackbar } = setup({ ...single, adapters: [own] }, [bluetoothPackage]);
    await screen.findByRole('heading', { name: 'Bluetooth adapters' });
    expect(screen.queryByLabelText('Console wake')).toBeNull();

    await userEvent.click(screen.getByRole('button', { name: 'Add' }));
    expect(screen.getByText(/restart the Hub with the adapter plugged in/)).toBeInTheDocument();
    await userEvent.click(screen.getByRole('button', { name: 'Save adapters' }));

    await waitFor(() =>
      expect(post.mock.calls).toEqual([
        [
          '/api/bt/adapters',
          {
            adapters: [{ id: 'default' }, { id: 'usb1', addr: 'FF:FF:FF:FF:FF:FF' }],
            roles: single.roles,
          },
        ],
        ['/api/kernel-packages', { action: 'install', name: 'usb-bluetooth' }],
      ]),
    );
    await waitFor(() =>
      expect(snackbar.show).toHaveBeenCalledWith(expect.stringMatching(/Restart the Hub/), {
        duration: 10000,
      }),
    );
    // no job can go to an adapter that is not there yet
    const wake = screen.getByLabelText('Console wake');
    expect(within(wake).getAllByRole('option')).toHaveLength(1);
  });

  it('says that hosts pair again when their job moves', async () => {
    setup({ ...single, present: [internal, dongle] });
    await userEvent.click(await screen.findByRole('button', { name: 'Add' }));
    expect(screen.queryByText(/pair them again/)).toBeNull();
    await userEvent.selectOptions(screen.getByLabelText('Keyboard and mouse for hosts'), 'usb1');
    expect(screen.getByText(/pair them again/)).toBeInTheDocument();
  });

  it('removes an adapter and gives its jobs back to the built-in one', async () => {
    const two: BtAdaptersInfo = {
      ...single,
      multi: true,
      configured: true,
      adapters: [
        { ...single.adapters[0]!, roles: ['ble_remote', 'adv'] },
        {
          id: 'usb1',
          addr: dongle.addr,
          label: 'Dongle',
          roles: ['hid_host', 'page'],
          running: true,
        },
      ],
      roles: { ble_remote: 'default', hid_host: 'usb1', page: 'usb1', adv: 'default' },
      present: [internal, { ...dongle, adapter: 'usb1' }],
    };
    const { post } = setup(two);
    await screen.findByRole('heading', { name: 'Bluetooth adapters' });
    expect(screen.getByLabelText('Console wake')).toHaveValue('usb1');

    await userEvent.click(screen.getByRole('button', { name: 'Remove' }));
    expect(screen.getByLabelText('Console wake')).toHaveValue('default');
    await userEvent.click(screen.getByRole('button', { name: 'Save adapters' }));
    await waitFor(() =>
      expect(post).toHaveBeenCalledWith('/api/bt/adapters', {
        adapters: [{ id: 'default', hci: 'hci0' }],
        roles: { ble_remote: 'default', hid_host: 'default', page: 'default', adv: 'default' },
      }),
    );
  });
});
