<script lang="ts">
  import { onMount } from 'svelte';
  import Button from '../../../lib/components/Button.svelte';
  import Dialog from '../../../lib/components/Dialog.svelte';
  import RadioGroup from '../../../lib/components/RadioGroup.svelte';
  import SectionLabel from '../../../lib/components/SectionLabel.svelte';
  import {
    IMPORTED_THEME,
    PLUGIN_THEME_PREFIX,
    pluginThemeId,
    type AppTheme,
  } from '../../../lib/design/app-theme';
  import {
    initTheme,
    isThemePreference,
    type ThemePreference,
    type ThemeStore,
  } from '../../../lib/design/theme.svelte';
  import { formatNumber, t } from '../../../lib/i18n/index.svelte';
  import { appHubHttp } from '../../../lib/services/app-hub';
  import { refreshAppThemes } from '../../../lib/services/app-themes';
  import { checkContrast, type LowContrast } from './theme-contrast';
  import { readThemeFile, type ThemeFileProblem } from './theme-file';

  /**
   * The app's theme (UI_DESIGN.md 7.6 App), applied at once and kept on this device: the built-in
   * themes, the Hub's app theme plugins (docs/PLUGINS.md, App themes), then one imported from a
   * file. The contrast of a plugin's theme is checked when the user picks it, of an imported one
   * when its file is read: the store applies the saved choice at start-up without a question.
   */
  interface Props {
    theme?: Pick<
      ThemeStore,
      | 'preference'
      | 'setPreference'
      | 'missing'
      | 'appThemes'
      | 'setAppThemes'
      | 'imported'
      | 'importTheme'
      | 'removeImported'
    >;
    /** Reads the Hub's app themes into the store: a theme installed since start-up shows. */
    load?: () => Promise<void>;
    check?: (theme: AppTheme) => LowContrast[];
  }

  let { theme = initTheme(), load, check = checkContrast }: Props = $props();

  let fileInput = $state<HTMLInputElement>();
  let importButton = $state<HTMLButtonElement>();
  let problem = $state<ThemeFileProblem | null>(null);
  /** A theme that is hard to read, until the user decides. */
  let doubtful = $state<{
    low: LowContrast[];
    apply: () => void;
    /** Its option in the list, if it has one: marked while the question is open. */
    option?: ThemePreference;
  } | null>(null);

  onMount(() => {
    void (load ? load() : refreshAppThemes(appHubHttp, theme));
  });

  const options = $derived([
    {
      value: 'system',
      label: t('app_settings.theme_system'),
      description: t('app_settings.theme_system_hint'),
    },
    { value: 'dark', label: t('status.theme_dark') },
    { value: 'light', label: t('status.theme_light') },
    { value: 'signature', label: t('status.theme_signature') },
    { value: 'signature-glass', label: t('status.theme_signature_glass') },
    ...theme.appThemes.map((plugin) => ({
      value: `${PLUGIN_THEME_PREFIX}${plugin.id}`,
      label: plugin.name,
      description: t('app_settings.theme_plugin_hint'),
    })),
    // The chosen theme while the Hub does not list it: System can then be picked instead
    ...(theme.missing
      ? [
          {
            value: theme.missing,
            label: theme.missing.slice(PLUGIN_THEME_PREFIX.length),
            description: t('app_settings.theme_plugin_missing'),
            disabled: true,
          },
        ]
      : []),
    ...(theme.imported
      ? [
          {
            value: IMPORTED_THEME,
            label: theme.imported.name,
            description: t('app_settings.theme_imported_hint'),
          },
        ]
      : []),
  ]);

  /** Applies a theme, after a question when it is hard to read. */
  function applyChecked(candidate: AppTheme, apply: () => void, option?: ThemePreference): void {
    const low = check(candidate);
    if (low.length > 0) doubtful = { low, apply, option };
    else apply();
  }

  function choose(value: string | number): void {
    if (!isThemePreference(value)) return;
    const apply = (): void => theme.setPreference(value);
    const plugin = theme.appThemes.find(({ id }) => id === pluginThemeId(value));
    if (plugin) applyChecked(plugin, apply, value);
    else apply();
  }

  async function importFile(file: File): Promise<void> {
    problem = null;
    const result = await readThemeFile(file);
    if (typeof result === 'string' || 'token' in result) {
      problem = result;
      return;
    }
    applyChecked(result, () => theme.importTheme(result));
  }

  function useDoubtful(): void {
    doubtful?.apply();
    doubtful = null;
  }

  function remove(): void {
    theme.removeImported();
    importButton?.focus(); // the button pressed is gone
  }

  // Rounded down: 4.48 is not shown as the 4.5 it misses
  const ratioText = (ratio: number): string => formatNumber(Math.floor(ratio * 10) / 10);
</script>

<SectionLabel label={t('app_settings.theme')} />
<RadioGroup
  label={t('app_settings.theme')}
  {options}
  value={doubtful?.option ?? theme.missing ?? theme.preference}
  onchange={choose}
/>
<div class="import">
  <Button variant="outlined" bind:element={importButton} onclick={() => fileInput?.click()}>
    {t(theme.imported ? 'app_settings.theme_import_replace' : 'app_settings.theme_import')}
  </Button>
  {#if theme.imported}
    <Button variant="text" onclick={remove}>{t('app_settings.theme_import_remove')}</Button>
  {/if}
  <input
    bind:this={fileInput}
    class="file"
    type="file"
    accept=".json,application/json"
    aria-label={t('app_settings.theme_import')}
    onchange={(event) => {
      const file = event.currentTarget.files?.[0];
      event.currentTarget.value = '';
      if (file) void importFile(file);
    }}
  />
</div>
{#if problem}
  <p class="problem" role="alert">
    {typeof problem === 'string'
      ? t(`app_settings.theme_file_${problem}`)
      : t('app_settings.theme_file_bad_value', problem)}
  </p>
{/if}

<Dialog
  open={doubtful !== null}
  title={t('app_settings.theme_contrast_title')}
  message={t('app_settings.theme_contrast_message')}
  confirmLabel={t('app_settings.theme_contrast_use')}
  cancelLabel={t('actions.cancel')}
  onconfirm={useDoubtful}
  oncancel={() => (doubtful = null)}
>
  <ul>
    {#each doubtful?.low ?? [] as { part, ratio, target } (part)}
      <li>
        {t('app_settings.theme_contrast_ratio', {
          part: t(`app_settings.theme_part_${part}`),
          ratio: ratioText(ratio),
          target: formatNumber(target),
        })}
      </li>
    {/each}
  </ul>
</Dialog>

<style>
  .import {
    display: flex;
    flex-wrap: wrap;
    gap: var(--space-2);
    padding: var(--space-2) var(--space-3);
  }

  .file {
    display: none;
  }

  .problem {
    margin: 0;
    padding: 0 var(--space-3) var(--space-2);
    color: var(--error);
    font-size: var(--size-subtitle);
  }

  ul {
    margin: 0;
    padding-inline-start: var(--space-5);
  }
</style>
