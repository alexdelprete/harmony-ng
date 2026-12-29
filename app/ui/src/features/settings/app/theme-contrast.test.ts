// @vitest-environment node
/// <reference types="node" />
import { readFileSync } from 'node:fs';
import { describe, expect, it } from 'vitest';
import { lowContrast, parseColour } from './theme-contrast';

const css = readFileSync(new URL('../../../lib/design/tokens.css', import.meta.url), 'utf8');

/** The colours of the block that opens with `selector {`. The browser reads them in the e2e tests. */
function colours(selector: string): Map<string, string> {
  const start = css.indexOf(`${selector} {`);
  const block = css.slice(start, css.indexOf('}', start));
  return new Map(
    [...block.matchAll(/(--[\w-]+): (#\w{6}|rgb\([^)]+\));/g)].map(([, name, value]) => [
      name!,
      value!
        .replace(
          /#(..)(..)(..)/,
          (_, r: string, g: string, b: string) =>
            `rgb(${[r, g, b].map((hex) => parseInt(hex, 16)).join(', ')})`,
        )
        .replace(/(\d+)%/, (_, percent: string) => String(Number(percent) / 100)),
    ]),
  );
}

const dark = colours(':root');
const light = new Map([...dark, ...colours("[data-theme='light']")]);
const check = (base: Map<string, string>, tokens: Record<string, string> = {}) => {
  const all = new Map([...base, ...Object.entries(tokens)]);
  if (!all.has('--shell-background')) all.set('--shell-background', all.get('--canvas')!);
  return lowContrast((token) => parseColour(all.get(token)!));
};

describe('lowContrast', () => {
  it('has nothing to say about Dark and Light', () => {
    expect(check(dark)).toEqual([]);
    expect(check(light)).toEqual([]);
  });

  it('gives the lowest ratio of each part, the base theme’s colours included', () => {
    expect(
      check(new Map([...dark.keys()].map((name) => [name, 'rgb(0, 0, 0)'])), {
        '--text': 'rgb(255, 255, 255)',
        '--card': 'rgb(255, 255, 255)',
      }).find(({ part }) => part === 'text'),
    ).toEqual({ part: 'text', ratio: 1, target: 4.5 });
    // Only the text changes: it is read against Dark's own backgrounds
    expect(check(dark, { '--text': 'rgb(40, 50, 70)' }).map(({ part }) => part)).toEqual(['text']);
    expect(check(dark, { '--outline': 'rgb(40, 50, 70)' })).toMatchObject([
      { part: 'borders', target: 3 },
    ]);
  });

  it("reads the shell's own background, when the theme sets one", () => {
    expect(check(dark, { '--shell-background': 'rgb(255, 255, 255)' })).not.toEqual([]);
  });

  it('counts what shows through a translucent colour', () => {
    // White at 20 % on black is a dark grey
    const [low] = check(dark, { '--text': 'rgba(255, 255, 255, 0.2)' });
    expect(low?.part).toBe('text');
    // A card that is nearly transparent has the canvas's contrast, not its own colour's
    expect(check(dark, { '--card': 'rgba(255, 255, 255, 0.02)' })).toEqual([]);
    expect(check(dark, { '--card': 'rgb(255, 255, 255)' })).not.toEqual([]);
  });
});

describe('parseColour', () => {
  it('reads what a browser computes', () => {
    expect(parseColour('rgb(1, 2, 3)')).toEqual([1, 2, 3, 1]);
    expect(parseColour('rgba(1, 2, 3, 0.5)')).toEqual([1, 2, 3, 0.5]);
    expect(parseColour('color(srgb 1 0 0.2 / 0.5)')).toEqual([255, 0, 51, 0.5]);
  });
});
