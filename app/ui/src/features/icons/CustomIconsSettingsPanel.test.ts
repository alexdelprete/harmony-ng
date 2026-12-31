import { fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { beforeEach, describe, expect, it, vi } from 'vitest';
import CustomIconsSettingsPanel from './CustomIconsSettingsPanel.svelte';

const mocks = vi.hoisted(() => ({
  listCustomIcons: vi.fn(),
  getCustomIconLimits: vi.fn(),
  getUsbStorageStatus: vi.fn(),
  getHubSettings: vi.fn(),
  loadOnlineCatalog: vi.fn(),
  getCatalogCacheInfo: vi.fn(),
  clearCatalogCache: vi.fn(),
}));

vi.mock('../../lib/services/customIcons', async (actual) => ({
  ...(await actual<typeof import('../../lib/services/customIcons')>()),
  listCustomIcons: mocks.listCustomIcons,
  getCustomIconLimits: mocks.getCustomIconLimits,
  getUsbStorageStatus: mocks.getUsbStorageStatus,
}));
vi.mock('../../lib/services/hubSettings', async (actual) => ({
  ...(await actual<typeof import('../../lib/services/hubSettings')>()),
  getHubSettings: mocks.getHubSettings,
}));
vi.mock('../../lib/icons/onlineCatalog', async (actual) => ({
  ...(await actual<typeof import('../../lib/icons/onlineCatalog')>()),
  loadOnlineCatalog: mocks.loadOnlineCatalog,
  getCatalogCacheInfo: mocks.getCatalogCacheInfo,
  clearCatalogCache: mocks.clearCatalogCache,
}));

beforeEach(() => {
  mocks.listCustomIcons.mockReset().mockResolvedValue({ icons: [] });
  mocks.getCustomIconLimits
    .mockReset()
    .mockResolvedValue({ max_icon_bytes: 16384, max_count: 128, max_total_bytes: 524288 });
  mocks.getUsbStorageStatus.mockReset().mockResolvedValue(null);
  mocks.getHubSettings.mockReset().mockResolvedValue(null);
  mocks.getCatalogCacheInfo.mockReset().mockResolvedValue(null);
  mocks.clearCatalogCache.mockReset().mockResolvedValue(undefined);
  mocks.loadOnlineCatalog.mockReset();
});

describe('CustomIconsSettingsPanel', () => {
  it('retries catalog refresh instead of loadAll when refreshing the catalog fails', async () => {
    mocks.loadOnlineCatalog.mockRejectedValueOnce(
      new Error('Catalog manifest request failed (jsDelivr: HTTP 403; GitHub: HTTP 429)'),
    );
    mocks.loadOnlineCatalog.mockResolvedValueOnce({ manifest: {}, items: [], fromCache: false });

    render(CustomIconsSettingsPanel);

    const refresh = await screen.findByRole('button', { name: 'Refresh catalogue' });
    expect(mocks.listCustomIcons).toHaveBeenCalledTimes(1);

    await fireEvent.click(refresh);
    expect(await screen.findByText(/jsDelivr: HTTP 403; GitHub: HTTP 429/)).toBeInTheDocument();
    expect(mocks.loadOnlineCatalog).toHaveBeenCalledTimes(1);

    await fireEvent.click(screen.getByRole('button', { name: 'Retry' }));
    await waitFor(() => expect(mocks.loadOnlineCatalog).toHaveBeenCalledTimes(2));
    expect(mocks.listCustomIcons).toHaveBeenCalledTimes(1);
  });

  it('retries loadAll when the initial load fails', async () => {
    mocks.listCustomIcons.mockRejectedValueOnce(new Error('Hub offline'));
    mocks.listCustomIcons.mockResolvedValueOnce({ icons: [] });

    render(CustomIconsSettingsPanel);

    expect(await screen.findByText('Hub offline')).toBeInTheDocument();
    expect(mocks.listCustomIcons).toHaveBeenCalledTimes(1);

    await fireEvent.click(screen.getByRole('button', { name: 'Retry' }));
    await waitFor(() => expect(mocks.listCustomIcons).toHaveBeenCalledTimes(2));
    expect(mocks.loadOnlineCatalog).not.toHaveBeenCalled();
  });
});
