import { appStorage, type KeyValueStorage } from '../services/storage';
import {
  IMPORTED_THEME,
  THEME_IMPORTED_STORAGE_KEY,
  THEME_PLUGIN_STORAGE_KEY,
  pluginThemeId,
  sanitizeAppTheme,
  type AppTheme,
} from './app-theme';

export type BuiltInTheme = 'system' | 'dark' | 'light' | 'signature' | 'signature-glass';
/** A built-in theme, an app theme plugin of the Hub (`plugin:<id>`, app-theme.ts), or the imported one. */
export type ThemePreference = BuiltInTheme | `plugin:${string}` | typeof IMPORTED_THEME;
export type ResolvedTheme = 'dark' | 'light';

/** Key within the app storage prefix. */
export const THEME_STORAGE_KEY = 'theme';

type ThemeStorage = Pick<KeyValueStorage, 'get' | 'set'>;

export interface ThemeEnvironment {
  /** The element that receives data-theme; <html> by default. */
  root: HTMLElement | null;
  /** The app storage by default; null keeps the preference in memory only. */
  storage: ThemeStorage | null;
  /** window.matchMedia by default; null disables system theme tracking. */
  matchMedia: ((query: string) => MediaQueryList) | null;
}

export interface ThemeStore {
  readonly preference: ThemePreference;
  readonly resolved: ResolvedTheme;
  /** The saved plugin theme while the Hub does not list it (System shows meanwhile), else null. */
  readonly missing: ThemePreference | null;
  /** The Hub's app themes the user can pick, once `setAppThemes` has been called. */
  readonly appThemes: readonly AppTheme[];
  /** The theme imported from a file, kept on this device until it is replaced or removed. */
  readonly imported: AppTheme | null;
  /** Applies a preference and saves it, unless `persist` is false (a preview, as in the gallery). */
  setPreference(preference: ThemePreference, options?: { persist?: boolean }): void;
  /**
   * The Hub's app themes (GET /api/plugins/app-themes). A chosen plugin theme takes the Hub's
   * current colours. One the Hub does not list shows System, but stays the saved choice: a theme
   * missing only while it is updated, or from another Hub's late list, comes back with the next.
   * Its saved colours go, so the next start does not paint a theme that is gone.
   */
  setAppThemes(themes: readonly AppTheme[]): void;
  /** Keeps a theme read from a file, in place of the one imported before, and chooses it. */
  importTheme(theme: AppTheme): void;
  /** Forgets the imported theme; System takes over when it was the chosen one. */
  removeImported(): void;
  destroy(): void;
}

const DARK_QUERY = '(prefers-color-scheme: dark)';
const FIXED: readonly string[] = [
  'system',
  'dark',
  'light',
  'signature',
  'signature-glass',
  IMPORTED_THEME,
];

export function isThemePreference(value: unknown): value is ThemePreference {
  return typeof value === 'string' && (FIXED.includes(value) || pluginThemeId(value) !== null);
}

export function resolveTheme(
  preference: ThemePreference,
  systemPrefersDark: boolean | null,
  customBase?: ResolvedTheme,
): ResolvedTheme {
  if (preference === 'system') {
    return systemPrefersDark === false ? 'light' : 'dark';
  }

  return customBase ?? (preference === 'light' ? 'light' : 'dark');
}

function defaultRoot(): HTMLElement | null {
  return typeof document === 'undefined' ? null : document.documentElement;
}

function defaultMatchMedia(): ((query: string) => MediaQueryList) | null {
  if (typeof window === 'undefined' || typeof window.matchMedia !== 'function') {
    return null;
  }

  return window.matchMedia.bind(window);
}

function readPreference(storage: ThemeStorage | null): ThemePreference {
  const stored = storage?.get(THEME_STORAGE_KEY);
  return isThemePreference(stored) ? stored : 'system';
}

/** The theme saved under `key`, checked again. */
function readSavedTheme(storage: ThemeStorage | null, key: string): AppTheme | null {
  const text = storage?.get(key);
  if (!text) return null;
  try {
    return sanitizeAppTheme(JSON.parse(text));
  } catch {
    return null;
  }
}

/** The custom property names in the theme saved under `key`, whatever else it holds. */
function savedTokenNames(storage: ThemeStorage | null, key: string): string[] {
  const text = storage?.get(key);
  if (!text) return [];
  try {
    const tokens = (JSON.parse(text) as { tokens?: unknown } | null)?.tokens;
    if (typeof tokens !== 'object' || tokens === null) return [];
    return Object.keys(tokens).filter((name) => name.startsWith('--'));
  } catch {
    return [];
  }
}

/**
 * Creates a theme store. The options exist so tests can supply their own root,
 * storage and media query; the application uses the defaults.
 */
export function createThemeStore(environment: Partial<ThemeEnvironment> = {}): ThemeStore {
  const root = 'root' in environment ? environment.root : defaultRoot();
  const storage = 'storage' in environment ? (environment.storage ?? null) : appStorage();
  const matchMedia =
    'matchMedia' in environment ? (environment.matchMedia ?? null) : defaultMatchMedia();

  const media = matchMedia?.(DARK_QUERY) ?? null;
  const saved = readPreference(storage);
  const savedId = pluginThemeId(saved);
  const savedPlugin = savedId !== null;
  // The plugin theme applied last time, kept for the first paint (public/theme-boot.js)
  const copy = savedPlugin ? readSavedTheme(storage, THEME_PLUGIN_STORAGE_KEY) : null;
  const cached = copy?.id === savedId ? copy : null;
  const savedImport = readSavedTheme(storage, THEME_IMPORTED_STORAGE_KEY);
  // A plugin theme without its saved colours starts as System, until the Hub lists it
  let preference = $state<ThemePreference>(
    (savedPlugin && !cached) || (saved === IMPORTED_THEME && !savedImport) ? 'system' : saved,
  );
  let systemPrefersDark = $state<boolean | null>(media ? media.matches : null);
  let appThemes = $state<readonly AppTheme[]>([]);
  let imported = $state<AppTheme | null>(savedImport);
  // The plugin theme in use: the Hub's copy once known, until then the one saved last time.
  let plugin = $state<AppTheme | null>(cached);
  // The custom properties set on root, to take them off again: at first those public/theme-boot.js
  // may have set from the saved copy, which the app may since have found unusable.
  let applied: string[] = [THEME_PLUGIN_STORAGE_KEY, THEME_IMPORTED_STORAGE_KEY].flatMap((key) =>
    savedTokenNames(storage, key),
  );
  // The plugin theme the user chose, kept while the Hub does not list it
  let wanted = $state<ThemePreference | null>(savedPlugin ? saved : null);

  // Plain functions, not $derived: the app-wide store can be created inside a component (the
  // gallery), and a derived owned by that component would go stale once it unmounts.
  /** The theme that is not built in, when one is in use: the imported one or a plugin's. */
  const custom = (): AppTheme | null => (preference === IMPORTED_THEME ? imported : plugin);
  const resolved = (): ResolvedTheme => resolveTheme(preference, systemPrefersDark, custom()?.base);

  function apply(): void {
    if (!root) return;
    for (const name of applied) root.style.removeProperty(name);
    applied = [];
    const theme = resolved();
    const own = custom();
    if (own) {
      root.dataset.theme = theme;
      for (const [name, value] of Object.entries(own.tokens)) {
        root.style.setProperty(name, value);
        applied.push(name);
      }
    } else {
      root.dataset.theme = preference === 'system' ? theme : preference;
    }
    root.style.colorScheme = theme;
  }

  function choose(next: ThemePreference, persist: boolean): void {
    const id = pluginThemeId(next);
    const theme = id === null ? null : (appThemes.find((t) => t.id === id) ?? null);
    if (id !== null && !theme) return; // not a theme of this Hub (any more)
    if (next === IMPORTED_THEME && !imported) return;
    preference = next;
    plugin = theme;
    if (persist) {
      wanted = id === null ? null : next;
      storage?.set(THEME_STORAGE_KEY, next);
      storage?.set(THEME_PLUGIN_STORAGE_KEY, theme ? JSON.stringify(theme) : '');
    }
    apply();
  }

  function onSystemChange(event: MediaQueryListEvent): void {
    systemPrefersDark = event.matches;
    if (preference === 'system') apply();
  }

  media?.addEventListener('change', onSystemChange);
  apply();

  return {
    get preference() {
      return preference;
    },
    get resolved() {
      return resolved();
    },
    get missing() {
      return preference === 'system' ? wanted : null;
    },
    get appThemes() {
      return appThemes;
    },
    get imported() {
      return imported;
    },
    setPreference(next: ThemePreference, { persist = true }: { persist?: boolean } = {}): void {
      choose(next, persist);
    },
    setAppThemes(themes: readonly AppTheme[]): void {
      appThemes = themes;
      const target = wanted ?? (pluginThemeId(preference) !== null ? preference : null);
      if (target === null) return;
      const id = pluginThemeId(target);
      if (themes.some((t) => t.id === id)) {
        choose(target, true); // the Hub's current colours
      } else {
        // not listed (uninstalled, disabled, or only now being updated): shown as System, the
        // saved choice stays, but not its colours: the next start must not paint them
        storage?.set(THEME_PLUGIN_STORAGE_KEY, '');
        preference = 'system';
        plugin = null;
        apply();
      }
    },
    importTheme(theme: AppTheme): void {
      imported = theme;
      storage?.set(THEME_IMPORTED_STORAGE_KEY, JSON.stringify(theme));
      choose(IMPORTED_THEME, true);
    },
    removeImported(): void {
      if (preference === IMPORTED_THEME) choose('system', true);
      imported = null;
      storage?.set(THEME_IMPORTED_STORAGE_KEY, '');
    },
    destroy(): void {
      media?.removeEventListener('change', onSystemChange);
    },
  };
}

let instance: ThemeStore | null = null;

/** The application-wide store, created on first call and following the system until the user picks. */
export function initTheme(): ThemeStore {
  instance ??= createThemeStore();
  return instance;
}
