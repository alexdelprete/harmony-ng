// The DOM matchers (toBeInTheDocument...), typed for this app's Vitest.
import '@testing-library/jest-dom/vitest';
import { configure } from '@testing-library/svelte';
import { vi } from 'vitest';
import { setLocale } from '@ui/lib/i18n/index.svelte';

// The limits of the web app's tests (app/ui/src/test/setup.ts): the default 1 s is too short on a
// loaded machine.
configure({ asyncUtilTimeout: 5000 });
const { waitFor } = vi;
vi.waitFor = (callback, options) =>
  waitFor(callback, typeof options === 'number' ? options : { timeout: 5000, ...options });

// The window loads a language before it mounts (src/main.ts): the tests read English.
await setLocale('en');
localStorage.clear();
