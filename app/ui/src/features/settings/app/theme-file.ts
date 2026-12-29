import {
  APP_THEME_TOKENS,
  IMPORTED_THEME,
  sanitizeAppTheme,
  type AppTheme,
} from '../../../lib/design/app-theme';

/** Why a file cannot be imported: `app_settings.theme_file_<problem>` says it. */
export type ThemeFileProblem =
  'too_large' | 'not_json' | 'not_theme' | 'no_colour' | { token: string };

/** Far above a theme with every token. */
const MAX_BYTES = 64 * 1024;
/** The Hub's limits for a theme plugin (plugin_defs.h), and a name that fits its row. */
const MAX_TOKENS = 96;
const MAX_NAME = 64;

const isObject = (value: unknown): value is Record<string, unknown> =>
  typeof value === 'object' && value !== null && !Array.isArray(value);

/**
 * Reads an app theme from a file: a theme plugin's `app_theme` (docs/PLUGINS.md, App themes) with a
 * `name`, or a plugin's whole `manifest.json`. Unknown tokens are left out, as for a plugin; a value
 * the app cannot use refuses the file, so its author sees the mistake.
 */
export async function readThemeFile(file: File): Promise<AppTheme | ThemeFileProblem> {
  if (file.size > MAX_BYTES) return 'too_large';
  let content: unknown;
  try {
    content = JSON.parse(await file.text());
  } catch {
    return 'not_json';
  }
  if (!isObject(content)) return 'not_theme';
  const name = typeof content.name === 'string' ? content.name.trim().slice(0, MAX_NAME) : '';
  const source = content.app_theme ?? content;
  if (!name || !isObject(source) || !isObject(source.tokens)) return 'not_theme';
  const { base, tokens } = source;
  if (Object.keys(tokens).length > MAX_TOKENS) return 'too_large';

  const theme = sanitizeAppTheme({ id: IMPORTED_THEME, name, base, tokens });
  if (!theme) return 'not_theme';
  const refused = APP_THEME_TOKENS.find(
    (token) => Object.hasOwn(tokens, token) && !Object.hasOwn(theme.tokens, token),
  );
  if (refused) return { token: refused };
  return Object.keys(theme.tokens).length > 0 ? theme : 'no_colour';
}
