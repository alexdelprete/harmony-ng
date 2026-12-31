import { defineConfig, devices } from '@playwright/test';

const previewPort = 4173;
// CI runs on the Google Chrome of the GitHub runner image (app-ui.yml sets E2E_BROWSER_CHANNEL):
// no browser download and no apt step. Unset: Playwright's own Chromium.
const channel = process.env.E2E_BROWSER_CHANNEL || undefined;

export default defineConfig({
  testDir: './tests/e2e',
  fullyParallel: true,
  forbidOnly: Boolean(process.env.CI),
  retries: process.env.CI ? 2 : 0,
  // The CI runner does nothing else meanwhile; the default is half its CPUs.
  workers: process.env.CI ? '100%' : undefined,
  reporter: process.env.CI ? 'github' : 'list',
  // The app asks the Hub again every 3 s while it follows something: the default 5 s leaves a
  // loaded machine too little after the next answer. A test has room for several such waits.
  timeout: 60_000,
  expect: { timeout: 10_000 },
  use: {
    baseURL: `http://127.0.0.1:${previewPort}`,
    trace: 'on-first-retry',
  },
  projects: [{ name: 'chromium', use: { ...devices['Desktop Chrome'], channel } }],
  webServer: {
    command: `npm run preview -- --port ${previewPort} --strictPort --host 127.0.0.1`,
    url: `http://127.0.0.1:${previewPort}`,
    reuseExistingServer: !process.env.CI,
    timeout: 120_000,
  },
});
