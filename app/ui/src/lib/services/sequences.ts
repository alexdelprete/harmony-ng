import { isMacro } from './commands';
import { commandSlot } from './devices';
import { HubError, type HubHttpClient } from './http';
import type { DeviceCommand, GlobalSequence, GlobalSequenceStep, SequencesResponse } from './types';

export type SequencesHttp = Pick<HubHttpClient, 'get' | 'post'>;

export interface SequenceDraft {
  readonly id?: string;
  readonly name: string;
  readonly steps: readonly GlobalSequenceStep[];
}

/** Limits enforced by the Hub for /data/harmony/sequences.json. */
export const SEQUENCE_LIMITS = {
  count: 64,
  steps: 32,
  delay: [0, 60000],
  hold: [0, 10000],
  nameMax: 127,
} as const;

const clamp = (value: number, [min, max]: readonly [number, number]): number =>
  Math.max(min, Math.min(max, Math.round(value)));

/** Non-macro device commands usable inside global sequences (no nesting). */
export function sequenceTargets(commands: readonly DeviceCommand[]): DeviceCommand[] {
  return commands.filter((command) => !isMacro(command) && command.isMacro !== true);
}

/** A command step targeting a specific device command. */
export function sequenceCommandStep(deviceId: string, command: DeviceCommand): GlobalSequenceStep {
  return {
    type: 'command',
    deviceId,
    command: command.name,
    ...commandSlot(command),
    holdMs: 0,
    stopOnError: false,
  };
}

/** Normalize a step draft to the Hub's validated wire shape. */
export function normalizeSequenceStep(step: GlobalSequenceStep): GlobalSequenceStep {
  if (step.type === 'delay') {
    return { type: 'delay', delay: clamp(step.delay ?? 0, SEQUENCE_LIMITS.delay) };
  }
  return {
    type: 'command',
    deviceId: step.deviceId ?? '',
    command: step.command ?? '',
    ...(step.commandId && { commandId: step.commandId }),
    ...(step.transport && { transport: step.transport }),
    ...(step.plugin && { plugin: step.plugin }),
    holdMs: clamp(step.holdMs ?? 0, SEQUENCE_LIMITS.hold),
    stopOnError: Boolean(step.stopOnError),
  };
}

export async function getSequences(http: Pick<HubHttpClient, 'get'>): Promise<GlobalSequence[]> {
  const reply = await http.get<SequencesResponse | null>('/api/sequences');
  return Array.isArray(reply?.sequences) ? reply.sequences : [];
}

export async function saveSequence(
  http: Pick<HubHttpClient, 'post'>,
  draft: SequenceDraft,
): Promise<GlobalSequence> {
  const reply = await http.post<{
    ok?: boolean;
    id?: string;
    sequence?: GlobalSequence;
    error?: string;
  } | null>('/api/sequences', {
    ...(draft.id ? { id: draft.id } : {}),
    name: draft.name.trim(),
    steps: draft.steps.map(normalizeSequenceStep),
  });
  if (reply?.ok === false || !reply?.id) {
    throw new HubError('http', reply?.error ?? 'The Hub did not save the sequence', {
      status: 200,
      data: reply,
    });
  }
  return (
    reply.sequence ?? {
      id: reply.id,
      name: draft.name.trim(),
      steps: draft.steps.map(normalizeSequenceStep),
    }
  );
}

export async function deleteSequence(
  http: Pick<HubHttpClient, 'post'>,
  id: string,
): Promise<{ removedBindings: number }> {
  const reply = await http.post<{
    ok?: boolean;
    removedBindings?: number;
    error?: string;
  } | null>('/api/sequences/delete', { id });
  if (reply?.ok === false) {
    throw new HubError('http', reply?.error ?? 'The Hub did not delete the sequence', {
      status: 200,
      data: reply,
    });
  }
  return { removedBindings: reply?.removedBindings ?? 0 };
}

export async function runSequence(http: Pick<HubHttpClient, 'post'>, id: string): Promise<void> {
  const reply = await http.post<{ ok?: boolean; error?: string } | null>('/api/sequences/run', {
    id,
  });
  if (reply?.ok === false) {
    throw new HubError('http', reply?.error ?? 'The Hub did not run the sequence', {
      status: 200,
      data: reply,
    });
  }
}
