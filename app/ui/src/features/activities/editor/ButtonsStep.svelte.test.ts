import { render, screen } from '@testing-library/svelte';
import userEvent from '@testing-library/user-event';
import { beforeEach, describe, expect, it, vi } from 'vitest';
import { setLocale } from '../../../lib/i18n/index.svelte';
import type { HubHttpClient } from '../../../lib/services/http';
import type { RemoteSlotMap, RfSlot, RfStatus } from '../../../lib/services/types';
import { movieActivity, remoteDevicesFixture, streamer, tv } from '../../../test/fixtures/remote';
import { draftFromActivity } from '../draft';
import ButtonsStep from './ButtonsStep.svelte';
import { ActivityButtons } from './activity-buttons.svelte';

const elite: RfSlot = { slot: 1, active: true, model_name: 'Harmony Elite' };
const rfStatus: RfStatus = { ok: true, running: true, slots: [elite] };

function setup(map: RemoteSlotMap) {
  const saved: Array<{ path: string; body: RemoteSlotMap }> = [];
  const http = {
    get: vi.fn(async () => structuredClone(map)),
    post: vi.fn(async (path: string, body: RemoteSlotMap) => {
      saved.push({ path, body });
      return { ok: true };
    }),
  };
  const buttons = new ActivityButtons(http as unknown as HubHttpClient);
  return { saved, buttons };
}

beforeEach(() => setLocale('en'));

describe('ButtonsStep mediaDevice', () => {
  it('stays hidden when the Hub lacks the now_playing capability', () => {
    const { buttons } = setup({ activities: {} });
    const draft = draftFromActivity(movieActivity);
    render(ButtonsStep, { buttons, draft, devices: remoteDevicesFixture, rfStatus });
    expect(screen.queryByLabelText('Media device')).toBeNull();
  });

  it('lists bound playback keys (never volume), hints fallback keys, and clears only on click', async () => {
    const user = userEvent.setup();
    const { buttons, saved } = setup({
      activities: {
        '-1': {
          Stop: { deviceId: tv.id, command: 'Stop' },
          VolumeUp: { deviceId: tv.id, command: 'VolumeUp' },
        },
        [movieActivity.id]: {
          Play: { deviceId: streamer.id, command: 'Play' },
          VolumeDown: { deviceId: tv.id, command: 'VolumeDown' },
        },
      },
    });
    const draft = { ...draftFromActivity(movieActivity), mediaDevice: streamer.id };
    render(ButtonsStep, {
      buttons,
      draft,
      devices: remoteDevicesFixture,
      rfStatus,
      hasNowPlaying: true,
    });

    expect(screen.getByLabelText('Media device')).toBeInTheDocument();
    expect(await screen.findByText(/Fallback bindings stay: Stop/)).toBeInTheDocument();
    expect(await screen.findByText(/Bound keys override media control: Play/)).toBeInTheDocument();
    expect(screen.queryByText(/VolumeUp|VolumeDown/)).toBeNull();
    expect(saved).toHaveLength(0);

    await user.click(screen.getByRole('button', { name: 'Clear keys' }));
    expect(saved).toHaveLength(1);
    expect(saved[0]!.body.activities?.[movieActivity.id]?.['Play']).toBeUndefined();
    expect(saved[0]!.body.activities?.[movieActivity.id]?.['VolumeDown']).toBeDefined();
    expect(saved[0]!.body.activities?.['-1']?.['Stop']).toBeDefined();
  });
});
