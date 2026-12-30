import { isRecord } from '../util/guards';
import type { HubHttpClient } from './http';

export type StockImportMode = 'replace' | 'merge';

export type StockFileKind = 'device_list' | 'activity_list' | 'map_list' | 'context';

export interface StockFileEntry {
  readonly kind: StockFileKind;
  readonly name: string;
  readonly data: Record<string, unknown>;
  /** Human-friendly count (devices, activities, button maps) or timezone string. */
  readonly summary: string;
}

export interface StockImportResponse {
  readonly ok: boolean;
  readonly mode: StockImportMode;
  readonly devices: number;
  readonly activities: number;
  readonly added_devices: number;
  readonly added_activities: number;
  readonly skipped_devices: number;
  readonly skipped_activities: number;
  readonly remote_maps: number;
  readonly timezone: string;
  readonly dropped_commands: number;
  readonly warnings: string[];
}

const IMPORT_STOCK_TIMEOUT_MS = 30_000;

export function classifyStockFile(
  fileName: string,
  text: string,
): { ok: true; entry: StockFileEntry } | { ok: false; reason: 'not_json' | 'unknown' } {
  let parsed: unknown;
  try {
    parsed = JSON.parse(text);
  } catch {
    return { ok: false, reason: 'not_json' };
  }
  if (!isRecord(parsed)) return { ok: false, reason: 'unknown' };

  const base = fileName.replace(/^.*[\\/]/, '').toLowerCase();

  if (base === 'devicelist.json' || Array.isArray(parsed.DevicesWithFeatures)) {
    if (!Array.isArray(parsed.DevicesWithFeatures)) return { ok: false, reason: 'unknown' };
    return {
      ok: true,
      entry: {
        kind: 'device_list',
        name: fileName,
        data: parsed,
        summary: String(parsed.DevicesWithFeatures.length),
      },
    };
  }

  if (base === 'activitylist.json' || Array.isArray(parsed.Activities)) {
    if (!Array.isArray(parsed.Activities)) return { ok: false, reason: 'unknown' };
    return {
      ok: true,
      entry: {
        kind: 'activity_list',
        name: fileName,
        data: parsed,
        summary: String(parsed.Activities.length),
      },
    };
  }

  if (base === 'maplist.json' || Array.isArray(parsed.ButtonMaps)) {
    if (!Array.isArray(parsed.ButtonMaps)) return { ok: false, reason: 'unknown' };
    return {
      ok: true,
      entry: {
        kind: 'map_list',
        name: fileName,
        data: parsed,
        summary: String(parsed.ButtonMaps.length),
      },
    };
  }

  if (base === 'context.json' || isRecord(parsed.Locale)) {
    const locale = isRecord(parsed.Locale) ? parsed.Locale : null;
    const tz =
      (locale && typeof locale.UserTimeZone === 'string' && locale.UserTimeZone.trim()) ||
      (locale && typeof locale.TimeZone === 'string' && locale.TimeZone.trim()) ||
      '';
    return {
      ok: true,
      entry: {
        kind: 'context',
        name: fileName,
        data: parsed,
        summary: tz,
      },
    };
  }

  return { ok: false, reason: 'unknown' };
}

export function importStockBackup(
  http: Pick<HubHttpClient, 'post'>,
  mode: StockImportMode,
  files: Partial<Record<StockFileKind, StockFileEntry>>,
): Promise<StockImportResponse> {
  const body: Record<string, unknown> = {
    mode,
    device_list: files.device_list?.data,
  };
  if (files.activity_list) body.activity_list = files.activity_list.data;
  if (files.map_list) body.map_list = files.map_list.data;
  if (files.context) body.context = files.context.data;

  return http.post<StockImportResponse>('/api/backup/import-stock', body, {
    timeoutMs: IMPORT_STOCK_TIMEOUT_MS,
  });
}
