import { describe, expect, it, vi } from 'vitest';
import {
  deleteSequence,
  getSequences,
  normalizeSequenceStep,
  runSequence,
  saveSequence,
  sequenceCommandStep,
  sequenceTargets,
} from './sequences';
import type { HubHttpClient } from './http';
import type { DeviceCommand } from './types';

describe('sequences service', () => {
  it('filters out macro commands so sequences cannot nest', () => {
    const cmds: DeviceCommand[] = [
      { id: 'c1', name: 'Mute', transport: 'ir' },
      { id: 'm1', name: 'OldMacro', transport: 'macro', macroSteps: [] },
      { id: 'b1', name: 'BtMacro', isMacro: true },
    ];
    expect(sequenceTargets(cmds).map((c) => c.name)).toEqual(['Mute']);
  });

  it('normalizes delay and command steps within limits', () => {
    expect(normalizeSequenceStep({ type: 'delay', delay: 999999 })).toEqual({
      type: 'delay',
      delay: 60000,
    });
    expect(normalizeSequenceStep({ type: 'delay', delay: -10 })).toEqual({
      type: 'delay',
      delay: 0,
    });
    const step = sequenceCommandStep('tv', { id: 'c1', name: 'Mute', transport: 'ir' });
    expect(normalizeSequenceStep({ ...step, holdMs: 50000, stopOnError: true })).toEqual({
      type: 'command',
      deviceId: 'tv',
      command: 'Mute',
      commandId: 'c1',
      transport: 'ir',
      holdMs: 10000,
      stopOnError: true,
    });
  });

  it('lists, saves, runs, and deletes sequences via the Hub API', async () => {
    const get = vi.fn().mockResolvedValue({
      ok: true,
      sequences: [{ id: 'seq_1', name: 'Movie', steps: [{ type: 'delay', delay: 100 }] }],
    });
    const post = vi.fn(async (path: string) => {
      if (path === '/api/sequences') {
        return { ok: true, id: 'seq_1', sequence: { id: 'seq_1', name: 'Movie', steps: [] } };
      }
      if (path === '/api/sequences/delete') {
        return { ok: true, removedBindings: 2 };
      }
      return { ok: true };
    });
    const http = { get, post } as unknown as Pick<HubHttpClient, 'get' | 'post'>;

    const list = await getSequences(http);
    expect(list).toHaveLength(1);
    expect(get).toHaveBeenCalledWith('/api/sequences');

    const saved = await saveSequence(http, {
      name: ' Movie ',
      steps: [{ type: 'delay', delay: 100 }],
    });
    expect(saved.id).toBe('seq_1');
    expect(post).toHaveBeenCalledWith('/api/sequences', {
      name: 'Movie',
      steps: [{ type: 'delay', delay: 100 }],
    });

    await runSequence(http, 'seq_1');
    expect(post).toHaveBeenCalledWith('/api/sequences/run', { id: 'seq_1' });

    const del = await deleteSequence(http, 'seq_1');
    expect(del.removedBindings).toBe(2);
    expect(post).toHaveBeenCalledWith('/api/sequences/delete', { id: 'seq_1' });
  });
});
