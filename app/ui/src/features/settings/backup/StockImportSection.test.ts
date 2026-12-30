import { render, screen, waitFor, within } from '@testing-library/svelte';
import userEvent from '@testing-library/user-event';
import { describe, expect, it, vi } from 'vitest';
import { mockHubHttp } from '../../../test/mock-hub-http';
import StockImportSection from './StockImportSection.svelte';

describe('StockImportSection', () => {
  it('uploads stock JSON files in merge mode and displays summary and warnings', async () => {
    const post = vi.fn().mockResolvedValue({
      ok: true,
      mode: 'merge',
      devices: 3,
      activities: 2,
      added_devices: 2,
      added_activities: 1,
      skipped_devices: 1,
      skipped_activities: 1,
      remote_maps: 1,
      timezone: 'Europe/Rome',
      dropped_commands: 0,
      warnings: ['classic BT command skipped'],
    });
    const http = mockHubHttp(async () => ({}), post);

    render(StockImportSection, { http });

    const importBtn = screen.getByRole('button', { name: 'Import stock backup' });
    expect(importBtn).toBeDisabled();

    await userEvent.click(screen.getByRole('tab', { name: 'Merge' }));

    const input = screen.getByLabelText('Choose stock JSON files');
    const devFile = new File(
      [JSON.stringify({ DevicesWithFeatures: [{}, {}] })],
      'DeviceList.json',
      { type: 'application/json' },
    );
    const actFile = new File([JSON.stringify({ Activities: [{}] })], 'ActivityList.json', {
      type: 'application/json',
    });
    await userEvent.upload(input, [devFile, actFile]);

    await waitFor(() => expect(importBtn).toBeEnabled());
    await userEvent.click(importBtn);
    await userEvent.click(
      within(screen.getByRole('dialog')).getByRole('button', { name: 'Import stock backup' }),
    );

    await waitFor(() =>
      expect(post).toHaveBeenCalledWith(
        '/api/backup/import-stock',
        {
          mode: 'merge',
          device_list: { DevicesWithFeatures: [{}, {}] },
          activity_list: { Activities: [{}] },
        },
        { timeoutMs: 30_000 },
      ),
    );

    expect(
      await screen.findByText('Imported 2 devices, 1 activities and 1 remote map(s).'),
    ).toBeInTheDocument();
    expect(screen.getByText('Kept existing entries: 1 devices, 1 activities.')).toBeInTheDocument();
    expect(screen.getByText('Time zone set to Europe/Rome.')).toBeInTheDocument();
    expect(screen.getByText('1 warning(s)')).toBeInTheDocument();
  });

  it('requires DeviceList.json before enabling import', async () => {
    const http = mockHubHttp(async () => ({}), vi.fn());
    render(StockImportSection, { http });

    const input = screen.getByLabelText('Choose stock JSON files');
    const actOnly = new File([JSON.stringify({ Activities: [{}] })], 'ActivityList.json', {
      type: 'application/json',
    });
    await userEvent.upload(input, actOnly);

    expect(await screen.findByText('DeviceList.json is required to import.')).toBeInTheDocument();
    expect(screen.getByRole('button', { name: 'Import stock backup' })).toBeDisabled();
  });

  it('names a second file of the same kind, which is not used', async () => {
    render(StockImportSection, { http: mockHubHttp(async () => ({}), vi.fn()) });
    const list = (name: string, count: number): File =>
      new File([JSON.stringify({ DevicesWithFeatures: Array(count).fill({}) })], name);
    await userEvent.upload(screen.getByLabelText('Choose stock JSON files'), [
      list('DeviceList.json', 2),
      list('OtherList.json', 1),
    ]);

    expect(
      await screen.findByText('Only one file of each kind is used. Not used: OtherList.json'),
    ).toBeInTheDocument();
    expect(screen.getByText('DeviceList.json')).toBeInTheDocument();
  });
});
