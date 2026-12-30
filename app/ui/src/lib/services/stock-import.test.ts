import { describe, expect, it, vi } from 'vitest';
import { classifyStockFile, importStockBackup } from './stock-import';

describe('classifyStockFile', () => {
  it('detects DeviceList.json by name and shape', () => {
    const res = classifyStockFile(
      'custom-name.json',
      JSON.stringify({ DevicesWithFeatures: [{}, {}] }),
    );
    expect(res.ok).toBe(true);
    if (res.ok) {
      expect(res.entry.kind).toBe('device_list');
      expect(res.entry.summary).toBe('2');
    }
  });

  it('detects ActivityList.json, MapList.json and Context.json', () => {
    const act = classifyStockFile('ActivityList.json', JSON.stringify({ Activities: [{}] }));
    const map = classifyStockFile('MapList.json', JSON.stringify({ ButtonMaps: [{}, {}, {}] }));
    const ctx = classifyStockFile(
      'Context.json',
      JSON.stringify({ Locale: { UserTimeZone: 'europe/rome' } }),
    );
    expect(act.ok && act.entry.kind).toBe('activity_list');
    expect(map.ok && map.entry.kind).toBe('map_list');
    expect(ctx.ok && ctx.entry.kind).toBe('context');
    if (ctx.ok) expect(ctx.entry.summary).toBe('europe/rome');
  });

  it('rejects non-JSON and unrecognized objects', () => {
    expect(classifyStockFile('bad.json', '{oops')).toEqual({ ok: false, reason: 'not_json' });
    expect(classifyStockFile('other.json', JSON.stringify({ foo: 1 }))).toEqual({
      ok: false,
      reason: 'unknown',
    });
  });
});

describe('importStockBackup', () => {
  it('posts selected stock files and mode to /api/backup/import-stock', async () => {
    const post = vi.fn().mockResolvedValue({
      ok: true,
      mode: 'merge',
      devices: 2,
      activities: 1,
      added_devices: 1,
      added_activities: 1,
      skipped_devices: 1,
      skipped_activities: 0,
      remote_maps: 1,
      timezone: 'Europe/Rome',
      dropped_commands: 0,
      warnings: [],
    });

    await importStockBackup({ post }, 'merge', {
      device_list: {
        kind: 'device_list',
        name: 'DeviceList.json',
        data: { DevicesWithFeatures: [] },
        summary: '0',
      },
      context: {
        kind: 'context',
        name: 'Context.json',
        data: { Locale: { UserTimeZone: 'europe/rome' } },
        summary: 'europe/rome',
      },
    });

    expect(post).toHaveBeenCalledWith(
      '/api/backup/import-stock',
      {
        mode: 'merge',
        device_list: { DevicesWithFeatures: [] },
        context: { Locale: { UserTimeZone: 'europe/rome' } },
      },
      { timeoutMs: 30_000 },
    );
  });
});
