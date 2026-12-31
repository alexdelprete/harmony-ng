import '@testing-library/jest-dom/vitest';
import { configure } from '@testing-library/svelte';
import { vi } from 'vitest';
import { setLocale } from '../lib/i18n/index.svelte';

// How long findBy... and waitFor wait before they fail: the default 1 s is too short when the whole
// suite runs on a loaded machine. What is there already is found as fast as before.
configure({ asyncUtilTimeout: 5000 });

// vi.waitFor has a 1 s default of its own, which configure() above does not reach.
const { waitFor } = vi;
vi.waitFor = (callback, options) =>
  waitFor(callback, typeof options === 'number' ? options : { timeout: 5000, ...options });

// Svelte's size bindings (bind:offsetWidth) observe with ResizeObserver, which jsdom lacks. jsdom
// lays nothing out either, so an observer that never reports keeps the sizes at 0.
globalThis.ResizeObserver ??= class {
  observe(): void {}
  unobserve(): void {}
  disconnect(): void {}
};

// Nor does it scroll: only a browser test can tell where a page ends up.
if (typeof Element !== 'undefined') Element.prototype.scrollIntoView ??= () => undefined;

// The app loads a language before it mounts (src/main.ts): the components under test read English.
if (typeof window !== 'undefined') {
  await setLocale('en');
  localStorage.clear();
}
