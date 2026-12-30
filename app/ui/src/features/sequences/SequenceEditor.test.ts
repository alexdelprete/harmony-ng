import { render, screen, within } from '@testing-library/svelte';
import userEvent from '@testing-library/user-event';
import { describe, expect, it, vi } from 'vitest';
import type { HubHttpClient } from '../../lib/services/http';
import type { Device, GlobalSequence } from '../../lib/services/types';
import SequenceEditor from './SequenceEditor.svelte';

const tv: Device = {
  id: '1',
  name: 'TV',
  type: 'Television',
  commands: [{ id: 'c_1', name: 'Mute', transport: 'ir' }],
};
const quiet: GlobalSequence = {
  id: 'seq_1',
  name: 'Quiet',
  steps: [
    { type: 'command', deviceId: '1', command: 'Mute', commandId: 'c_1', transport: 'ir' },
    { type: 'command', deviceId: '9', command: 'VolumeDown', commandId: 'c_4' },
  ],
};

function renderEditor() {
  const post = vi.fn(async (): Promise<unknown> => ({ ok: true, removedBindings: 1 }));
  const props = {
    open: true,
    sequence: quiet,
    devices: [tv],
    onclose: vi.fn(),
    onsaved: vi.fn(),
    ondeleted: vi.fn(),
    http: { post } as unknown as Pick<HubHttpClient, 'post'>,
    snackbar: { show: vi.fn() },
  };
  render(SequenceEditor, { props });
  return { post, props };
}

describe('SequenceEditor', () => {
  it('asks before it deletes', async () => {
    const { post, props } = renderEditor();
    await userEvent.click(screen.getByRole('button', { name: 'Delete' }));
    const question = screen.getByRole('alertdialog', { name: 'Delete Quiet?' });
    expect(post).not.toHaveBeenCalled();
    await userEvent.click(within(question).getByRole('button', { name: 'Delete' }));
    expect(post).toHaveBeenCalledWith('/api/sequences/delete', { id: 'seq_1' });
    expect(props.ondeleted).toHaveBeenCalledWith('seq_1');
  });

  it('asks before it drops changes, and only then', async () => {
    const { props } = renderEditor();
    const name = screen.getByRole('textbox', { name: 'Sequence name' });
    const close = () => screen.getAllByRole('button', { name: 'Close' }).at(-1)!;
    await userEvent.type(name, '!');
    await userEvent.click(close());
    expect(props.onclose).not.toHaveBeenCalled();
    await userEvent.click(screen.getByRole('button', { name: 'Keep editing' }));
    await userEvent.type(name, '{Backspace}');
    await userEvent.click(close());
    expect(props.onclose).toHaveBeenCalledOnce();
  });

  it('shows the device and command a step had when the Hub no longer has them', () => {
    renderEditor();
    expect(screen.getAllByRole('combobox', { name: 'Device' })[1]).toHaveDisplayValue(
      '9 (deleted)',
    );
    expect(screen.getAllByRole('combobox', { name: 'Command' })[1]).toHaveDisplayValue(
      'VolumeDown (deleted)',
    );
  });
});
