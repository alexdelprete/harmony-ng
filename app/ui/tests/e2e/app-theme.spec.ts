import { expect, test, type Page } from '@playwright/test';
import { a11yHub } from './support/a11y-hub.ts';

const upload = (page: Page, content: unknown) =>
  page.locator('input[type=file]').setInputFiles({
    name: 'theme.json',
    mimeType: 'application/json',
    buffer: Buffer.from(JSON.stringify(content)),
  });
const token = (page: Page, name: string) =>
  page.evaluate(
    (property) => getComputedStyle(document.documentElement).getPropertyValue(property),
    name,
  );

test.use({ colorScheme: 'light' });

test.beforeEach(async ({ page }) => {
  await a11yHub(page);
  await page.goto('/#/settings/app');
  await expect(page.getByRole('radio', { name: 'System' }).first()).toBeChecked();
});

test('a theme from a file is applied, and painted before the app loads', async ({ page }) => {
  // Over Dark while the page shows Light: the check reads the tokens left out from Dark
  await upload(page, {
    name: 'Lagoon',
    base: 'dark',
    tokens: { '--canvas': 'hsl(202 68% 7%)', '--nav': 'rgb(13 36 51 / 80%)', '--primary': 'cyan' },
  });
  await expect(page.getByRole('radio', { name: 'Lagoon' })).toBeChecked();
  await expect(page.locator('html')).toHaveAttribute('data-theme', 'dark');
  expect(await token(page, '--primary')).toBe('cyan');

  await page.route('**/*.js', (route) =>
    route.request().url().endsWith('/theme-boot.js') ? route.continue() : route.abort(),
  );
  await page.reload();
  await expect(page.locator('html')).toHaveAttribute('data-theme', 'dark');
  expect(await token(page, '--primary')).toBe('cyan');
});

test('a light theme is not checked against the background of the dark page', async ({ page }) => {
  await page.getByRole('radio', { name: 'Dark' }).check();
  await upload(page, { name: 'Sand', base: 'light', tokens: { '--canvas': '#faf6ee' } });
  await expect(page.getByRole('radio', { name: 'Sand' })).toBeChecked();
  await expect(page.locator('html')).toHaveAttribute('data-theme', 'light');
});

test('a theme that is hard to read waits for a yes', async ({ page }) => {
  const faint = {
    name: 'Faint',
    base: 'light',
    tokens: { '--text': 'hsl(210 20% 70%)', '--on-primary': 'rgb(255 255 255 / 40%)' },
  };
  await upload(page, faint);
  const dialog = page.getByRole('dialog', { name: 'This theme may be hard to read' });
  await expect(dialog.getByRole('listitem')).toHaveText([/^Text: 1\.\d:1/, /^Buttons/]);
  expect(await token(page, '--text')).toBe('#0f172a');
  await dialog.getByRole('button', { name: 'Cancel' }).click();
  await expect(page.getByRole('radio', { name: 'Faint' })).toHaveCount(0);

  await upload(page, faint);
  await dialog.getByRole('button', { name: 'Use it anyway' }).click();
  await expect(page.getByRole('radio', { name: 'Faint' })).toBeChecked();
  expect(await token(page, '--text')).toBe('hsl(210 20% 70%)');

  await page.getByRole('button', { name: 'Remove the imported theme' }).click();
  await expect(page.getByRole('radio', { name: 'System' }).first()).toBeChecked();
  expect(await token(page, '--text')).toBe('#0f172a');
});

test('a theme of the Hub that is hard to read waits for a yes, once', async ({ page }) => {
  const themes = [
    { id: 'faint', name: 'Faint', base: 'light', tokens: { '--text': 'hsl(210 20% 70%)' } },
    { id: 'sand', name: 'Sand', base: 'light', tokens: { '--canvas': '#faf6ee' } },
  ];
  await page.route('**/api/plugins/app-themes', (route) =>
    route.fulfill({ json: { ok: true, themes } }),
  );
  await page.reload();
  const group = page.getByRole('radiogroup', { name: 'Theme' });
  const faint = group.getByRole('radio', { name: 'Faint' });
  const dialog = page.getByRole('dialog', { name: 'This theme may be hard to read' });

  await group.getByRole('radio', { name: 'Signature Glass' }).check();
  await page.keyboard.press('ArrowDown');
  await expect(dialog.getByRole('listitem')).toHaveText([/^Text: 1\.\d:1/]);
  await expect(dialog.getByRole('button', { name: 'Cancel' })).toBeFocused();
  await expect(page.locator('html')).toHaveAttribute('data-theme', 'signature-glass');
  await page.keyboard.press('Escape');
  await expect(group.getByRole('radio', { name: 'Signature Glass' })).toBeChecked();
  await expect(faint).toBeFocused();

  // A readable one is applied at once, and the arrows still reach it
  await page.keyboard.press('ArrowDown');
  await expect(group.getByRole('radio', { name: 'Sand' })).toBeChecked();
  expect(await token(page, '--canvas')).toBe('#faf6ee');

  await faint.click();
  await dialog.getByRole('button', { name: 'Use it anyway' }).click();
  await expect(faint).toBeChecked();
  expect(await token(page, '--text')).toBe('hsl(210 20% 70%)');

  // Chosen: the next start applies it, with the Hub's new colours, without a question
  themes[0]!.tokens = { '--text': 'hsl(210 20% 75%)' };
  await page.reload();
  await expect(faint).toBeChecked();
  await expect.poll(() => token(page, '--text')).toBe('hsl(210 20% 75%)');
  await expect(dialog).toHaveCount(0);
});

test('a value the browser cannot use refuses the file', async ({ page }) => {
  const requests: string[] = [];
  page.on('request', (request) => requests.push(request.url()));
  for (const value of ['url(https://example.com/x.png)', 'notacolour', 'inherit', 'rgb(1 2 3']) {
    await upload(page, { name: 'Bad', base: 'dark', tokens: { '--card': value } });
    await expect(page.getByRole('alert')).toContainText('--card');
    await expect(page.getByRole('radio', { name: 'Bad' })).toHaveCount(0);
  }
  expect(requests.filter((url) => url.includes('example.com'))).toEqual([]);
});
