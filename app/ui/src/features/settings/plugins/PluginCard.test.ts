import { render, screen, waitFor } from '@testing-library/svelte';
import userEvent from '@testing-library/user-event';
import { afterEach, describe, expect, it, vi } from 'vitest';
import { appSnackbar } from '../../../lib/components/snackbar.svelte.js';
import { runningPlugin, stoppedPlugin } from '../../../test/fixtures/plugins';
import { mockHubHttp } from '../../../test/mock-hub-http';
import PluginCard from './PluginCard.svelte';

afterEach(() => appSnackbar().clear());

describe('PluginCard', () => {
  it('is usable again when reading the list back fails after an action', async () => {
    const http = mockHubHttp(
      async () => ({}),
      async () => ({ ok: true }),
    );
    const onchanged = vi.fn(async () => {
      throw new Error('list unreadable');
    });
    render(PluginCard, { http, plugin: runningPlugin, canInstall: true, onchanged });

    await userEvent.click(screen.getByRole('button', { name: 'Restart Demo TV' }));

    await waitFor(() => expect(onchanged).toHaveBeenCalled());
    await waitFor(() =>
      expect(screen.getByRole('button', { name: 'Restart Demo TV' })).toBeEnabled(),
    );
  });

  it('shows the documentation link when the manifest has an http(s) homepage', () => {
    const http = mockHubHttp(
      async () => ({}),
      async () => ({ ok: true }),
    );
    render(PluginCard, {
      http,
      plugin: {
        ...runningPlugin,
        manifest: { ...runningPlugin.manifest, homepage: 'https://example.com/plugins/demo-tv' },
      },
      canInstall: true,
      onchanged: vi.fn(async () => undefined),
    });

    const link = screen.getByRole('link', { name: 'Documentation' });
    expect(link).toHaveAttribute('href', 'https://example.com/plugins/demo-tv');
    expect(link).toHaveAttribute('target', '_blank');
    expect(link).toHaveAttribute('rel', 'noopener noreferrer');
  });

  it('hides the documentation link when homepage is not http(s)', () => {
    const http = mockHubHttp(
      async () => ({}),
      async () => ({ ok: true }),
    );
    render(PluginCard, {
      http,
      plugin: {
        ...runningPlugin,
        manifest: { ...runningPlugin.manifest, homepage: 'javascript:alert(1)' },
      },
      canInstall: true,
      onchanged: vi.fn(async () => undefined),
    });

    expect(screen.queryByRole('link', { name: 'Documentation' })).not.toBeInTheDocument();
  });

  it('offers no start or restart while an on-demand plugin is idle', async () => {
    const http = mockHubHttp(
      async () => ({}),
      async () => ({ ok: true }),
    );
    const props = { http, canInstall: true, onchanged: async () => undefined };
    const idle = { ...stoppedPlugin, on_demand: true };
    const { rerender } = render(PluginCard, { ...props, plugin: idle });

    expect(screen.getByText('On demand')).toBeInTheDocument();
    expect(screen.queryByRole('button', { name: 'Start Demo Wake' })).toBeNull();
    expect(screen.queryByRole('button', { name: 'Restart Demo Wake' })).toBeNull();

    await rerender({ ...props, plugin: { ...idle, running: true } });
    expect(screen.getByRole('button', { name: 'Stop Demo Wake' })).toBeInTheDocument();
    expect(screen.getByRole('button', { name: 'Restart Demo Wake' })).toBeInTheDocument();
  });

  it('shows a Setup link only when the plugin declares manifest.setup', () => {
    const http = mockHubHttp(
      async () => ({}),
      async () => ({ ok: true }),
    );
    const onchanged = vi.fn(async () => {});
    const { unmount } = render(PluginCard, {
      http,
      plugin: runningPlugin,
      canInstall: true,
      onchanged,
    });
    expect(screen.queryByRole('link', { name: 'Setup' })).not.toBeInTheDocument();
    unmount();

    render(PluginCard, {
      http,
      plugin: {
        ...runningPlugin,
        manifest: {
          ...runningPlugin.manifest,
          setup: { schema: { sections: [] } },
        },
      },
      canInstall: true,
      onchanged,
    });
    expect(screen.getByRole('link', { name: 'Setup' })).toHaveAttribute(
      'href',
      '#/settings/plugins/demo-tv/setup',
    );
  });

  it('shows an update badge and link to Updates when an update is available', async () => {
    const http = mockHubHttp(
      async () => ({}),
      async () => ({ ok: true }),
    );
    const props = {
      http,
      plugin: runningPlugin,
      canInstall: true,
      onchanged: async () => undefined,
    };
    const { rerender } = render(PluginCard, { ...props, updateAvailable: null });

    expect(screen.queryByText('Update available')).toBeNull();
    expect(screen.queryByRole('link', { name: /in Updates/ })).toBeNull();

    await rerender({ ...props, updateAvailable: { version: '1.3.0', rebuild: false } });
    expect(screen.getByText('Update available')).toBeInTheDocument();
    expect(
      screen.getByRole('link', { name: 'Update to v1.3.0 in Updates Demo TV' }),
    ).toHaveAttribute('href', '#/settings/updates');

    await rerender({ ...props, updateAvailable: { version: '1.2.0', rebuild: true } });
    expect(screen.getByText('Rebuild for this Hub')).toBeInTheDocument();
    expect(
      screen.getByRole('link', { name: 'Update to v1.2.0 in Updates Demo TV' }),
    ).toHaveAttribute('href', '#/settings/updates');
  });
});
