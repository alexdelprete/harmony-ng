import { render, screen } from '@testing-library/svelte';
import userEvent from '@testing-library/user-event';
import { tick } from 'svelte';
import { describe, expect, it } from 'vitest';
import type { AppTheme } from '../../../lib/design/app-theme';
import {
  createThemeStore,
  THEME_STORAGE_KEY,
  type ThemePreference,
} from '../../../lib/design/theme.svelte';
import ThemeField from './ThemeField.svelte';

function store(preference: ThemePreference = 'system') {
  const root = document.createElement('div');
  const saved = new Map<string, string>([[THEME_STORAGE_KEY, preference]]);
  const storage = {
    get: (key: string) => saved.get(key) ?? null,
    set: (key: string, value: string) => void saved.set(key, value),
  };
  return { root, storage, theme: createThemeStore({ root, storage, matchMedia: null }) };
}

const themeFile = (content: unknown) =>
  new File([JSON.stringify(content)], 'theme.json', { type: 'application/json' });
const lagoon = { name: 'Lagoon', base: 'light', tokens: { '--canvas': '#e0f4f4' } };

describe('ThemeField', () => {
  it('offers System, Dark, Light, Signature and Signature Glass, on the saved choice', () => {
    render(ThemeField, { theme: store('light').theme, load: async () => {} });

    const group = screen.getByRole('radiogroup', { name: 'Theme' });
    expect([...group.querySelectorAll('input')].map((input) => input.value)).toEqual([
      'system',
      'dark',
      'light',
      'signature',
      'signature-glass',
    ]);
    expect(screen.getByRole('radio', { name: /^System/ })).toHaveAccessibleDescription(
      'Follows the device’s light or dark setting.',
    );
    expect(screen.getByRole('radio', { name: 'Light' })).toBeChecked();
  });

  it('applies a theme at once and saves it', async () => {
    const { root, storage, theme } = store('system');
    render(ThemeField, { theme, load: async () => {} });

    await userEvent.click(screen.getByRole('radio', { name: 'Light' }));

    expect(root.dataset.theme).toBe('light');
    expect(storage.get(THEME_STORAGE_KEY)).toBe('light');
    expect(screen.getByRole('radio', { name: 'Light' })).toBeChecked();

    await userEvent.click(screen.getByRole('radio', { name: 'Signature' }));
    expect(root.dataset.theme).toBe('signature');
    expect(root.style.colorScheme).toBe('dark');
    expect(storage.get(THEME_STORAGE_KEY)).toBe('signature');
    expect(store('signature').root.dataset.theme).toBe('signature');

    await userEvent.click(screen.getByRole('radio', { name: 'Signature Glass' }));
    expect(root.dataset.theme).toBe('signature-glass');
    expect(root.style.colorScheme).toBe('dark');
    expect(storage.get(THEME_STORAGE_KEY)).toBe('signature-glass');
    expect(store('signature-glass').root.dataset.theme).toBe('signature-glass');

    await userEvent.click(screen.getByRole('radio', { name: /^System/ }));
    // No media query in the test: the system theme is the dark default.
    expect(root.dataset.theme).toBe('dark');
    expect(storage.get(THEME_STORAGE_KEY)).toBe('system');
  });

  it("adds the Hub's app themes, loaded when the field opens", async () => {
    const { root, storage, theme } = store('system');
    const load = async (): Promise<void> => {
      theme.setAppThemes([
        { id: 'ocean', name: 'Ocean', base: 'light', tokens: { '--canvas': '#101820' } },
      ]);
    };
    render(ThemeField, { theme, load, check: () => [] });

    const ocean = await screen.findByRole('radio', { name: 'Ocean' });
    expect(ocean).toHaveAccessibleDescription('A theme plugin of this Hub.');
    await userEvent.click(ocean);

    expect(root.dataset.theme).toBe('light');
    expect(root.style.getPropertyValue('--canvas')).toBe('#101820');
    expect(storage.get(THEME_STORAGE_KEY)).toBe('plugin:ocean');
    expect(ocean).toBeChecked();
  });

  it('shows a chosen theme the Hub does not list as not available, and System can end it', async () => {
    const { storage, theme } = store('plugin:ocean');
    render(ThemeField, { theme, load: async () => theme.setAppThemes([]) });

    const gone = await screen.findByRole('radio', { name: 'ocean' });
    expect(gone).toBeChecked();
    expect(gone).toBeDisabled();
    const system = screen.getByRole('radio', { name: /^System/ });
    expect(system).not.toBeChecked();

    await userEvent.click(system);
    expect(storage.get(THEME_STORAGE_KEY)).toBe('system');
    expect(system).toBeChecked();
    expect(screen.queryByRole('radio', { name: 'ocean' })).toBeNull();
  });

  it('imports a theme from a file, replaces it, and removes it', async () => {
    const { root, storage, theme } = store('dark');
    render(ThemeField, { theme, load: async () => {}, check: () => [] });
    expect(screen.queryByRole('button', { name: 'Remove the imported theme' })).toBeNull();
    const input = screen.getByLabelText('Import a theme', { selector: 'input' });

    await userEvent.upload(input, themeFile(lagoon));
    const option = await screen.findByRole('radio', { name: 'Lagoon' });
    expect(option).toBeChecked();
    expect(option).toHaveAccessibleDescription('Imported from a file, on this device only.');
    expect(root.style.getPropertyValue('--canvas')).toBe('#e0f4f4');
    expect(storage.get(THEME_STORAGE_KEY)).toBe('imported');

    await userEvent.upload(input, themeFile({ ...lagoon, name: 'Dusk' }));
    expect(await screen.findByRole('radio', { name: 'Dusk' })).toBeChecked();
    expect(screen.queryByRole('radio', { name: 'Lagoon' })).toBeNull();

    await userEvent.click(screen.getByRole('button', { name: 'Remove the imported theme' }));
    expect(screen.queryByRole('radio', { name: 'Dusk' })).toBeNull();
    expect(screen.getByRole('radio', { name: /^System/ })).toBeChecked();
    expect(screen.getByRole('button', { name: 'Import a theme' })).toHaveFocus();
  });

  it('says what is wrong with a file, and changes nothing', async () => {
    const { root, theme } = store('dark');
    render(ThemeField, { theme, load: async () => {}, check: () => [] });
    const input = screen.getByLabelText('Import a theme', { selector: 'input' });

    await userEvent.upload(input, themeFile({ ...lagoon, tokens: { '--card': 'url(x)' } }));
    expect(await screen.findByRole('alert')).toHaveTextContent('its value for --card');
    expect(theme.preference).toBe('dark');
    expect(root.getAttribute('style')).not.toContain('--card');

    await userEvent.upload(input, themeFile(lagoon));
    expect(await screen.findByRole('radio', { name: 'Lagoon' })).toBeChecked();
    expect(screen.queryByRole('alert')).toBeNull();
  });

  it('asks before it applies a theme that is hard to read', async () => {
    const { storage, theme } = store('dark');
    const check = () => [{ part: 'text' as const, ratio: 4.49, target: 4.5 }];
    render(ThemeField, { theme, load: async () => {}, check });
    const input = screen.getByLabelText('Import a theme', { selector: 'input' });

    await userEvent.upload(input, themeFile(lagoon));
    const dialog = await screen.findByRole('dialog', { name: 'This theme may be hard to read' });
    expect(dialog).toHaveTextContent('Text: 4.4:1, at least 4.5:1 is needed');
    expect(theme.preference).toBe('dark');
    await userEvent.click(screen.getByRole('button', { name: 'Cancel' }));
    expect(theme.imported).toBeNull();
    expect(storage.get(THEME_STORAGE_KEY)).toBe('dark');

    await userEvent.upload(input, themeFile(lagoon));
    await userEvent.click(await screen.findByRole('button', { name: 'Use it anyway' }));
    expect(screen.getByRole('radio', { name: 'Lagoon' })).toBeChecked();
    expect(screen.queryByRole('dialog')).toBeNull();
  });

  describe("with a Hub's theme that is hard to read", () => {
    const faint = {
      id: 'faint',
      name: 'Faint',
      base: 'dark' as const,
      tokens: { '--text': '#333' },
    };
    const ocean = { id: 'ocean', name: 'Ocean', base: 'dark' as const, tokens: {} };
    const low = [{ part: 'text' as const, ratio: 1.4, target: 4.5 }];
    const check = ({ id }: AppTheme) => (id === 'faint' ? low : []);

    async function open(preference: ThemePreference) {
      const field = store(preference);
      const load = async () => field.theme.setAppThemes([faint, ocean]);
      render(ThemeField, { theme: field.theme, load, check });
      return { ...field, option: await screen.findByRole('radio', { name: 'Faint' }) };
    }

    it('asks before it applies it, and a cancel keeps the theme in use', async () => {
      const { root, storage, theme, option } = await open('light');

      await userEvent.click(option);
      const dialog = screen.getByRole('dialog', { name: 'This theme may be hard to read' });
      expect(dialog).toHaveTextContent('Text: 1.4:1, at least 4.5:1 is needed');
      expect(theme.preference).toBe('light');
      expect(root.style.getPropertyValue('--text')).toBe('');

      await userEvent.click(screen.getByRole('button', { name: 'Cancel' }));
      expect(screen.queryByRole('dialog')).toBeNull();
      expect(screen.getByRole('radio', { name: 'Light' })).toBeChecked();
      expect(option).not.toBeChecked();
      expect(option).toHaveFocus();
      expect(root.dataset.theme).toBe('light');
      expect(storage.get(THEME_STORAGE_KEY)).toBe('light');
    });

    it('applies it after a yes', async () => {
      const { root, storage, option } = await open('light');

      await userEvent.click(option);
      await userEvent.click(screen.getByRole('button', { name: 'Use it anyway' }));

      expect(screen.queryByRole('dialog')).toBeNull();
      expect(option).toBeChecked();
      expect(option).toHaveFocus();
      expect(root.style.getPropertyValue('--text')).toBe('#333');
      expect(storage.get(THEME_STORAGE_KEY)).toBe('plugin:faint');
    });

    it('lets the arrow keys go past it', async () => {
      const { theme, option } = await open('signature-glass');

      screen.getByRole('radio', { name: 'Signature Glass' }).focus();
      await userEvent.keyboard('{ArrowDown}');
      expect(screen.getByRole('button', { name: 'Cancel' })).toHaveFocus();
      await userEvent.keyboard('{Escape}');
      expect(option).toHaveFocus();
      expect(screen.getByRole('radio', { name: 'Signature Glass' })).toBeChecked();

      await userEvent.keyboard('{ArrowDown}');
      expect(screen.queryByRole('dialog')).toBeNull();
      expect(theme.preference).toBe('plugin:ocean');
    });

    it('does not ask again for the theme already chosen, nor when its colours change', async () => {
      const { root, theme, option } = await open('plugin:faint');
      expect(option).toBeChecked();
      expect(root.style.getPropertyValue('--text')).toBe('#333');

      theme.setAppThemes([{ ...faint, tokens: { '--text': '#222' } }]);
      await tick();
      expect(root.style.getPropertyValue('--text')).toBe('#222');
      expect(screen.queryByRole('dialog')).toBeNull();
    });
  });
});
