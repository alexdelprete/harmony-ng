import { describe, expect, it } from 'vitest';
import { readThemeFile } from './theme-file';

const read = (content: unknown) =>
  readThemeFile(
    new File([typeof content === 'string' ? content : JSON.stringify(content)], 'theme.json'),
  );
const lagoon = { name: 'Lagoon', base: 'dark', tokens: { '--canvas': '#06141f' } };
const many = (count: number) =>
  Object.fromEntries(Array.from({ length: count }, (_, at) => [`--x${at}`, '#000']));

describe('readThemeFile', () => {
  it("takes a theme plugin's app_theme with a name, or its whole manifest", async () => {
    const theme = { id: 'imported', ...lagoon };
    expect(await read(lagoon)).toEqual(theme);
    expect(
      await read({
        id: 'lagoon',
        name: 'Lagoon',
        version: '1.0.0',
        platform: 'any',
        app_theme: { base: 'dark', tokens: lagoon.tokens },
      }),
    ).toEqual(theme);
  });

  it('leaves out what is not a token of the app, whatever its value', async () => {
    const tokens = {
      ...lagoon.tokens,
      '--font-sans': 'url(https://example.com/x)',
      '--focus-ring': 'none',
      background: 'url(x)',
      __proto__x: '#000',
    };
    expect(await read({ ...lagoon, tokens })).toMatchObject({ tokens: lagoon.tokens });
  });

  it('cuts a very long name', async () => {
    expect(await read({ ...lagoon, name: 'x'.repeat(5000) })).toMatchObject({
      name: 'x'.repeat(64),
    });
  });

  it.each([
    ['an image address', 'url(https://example.com/x.png)'],
    ['a way out of the value', '#000; background: red'],
    ['a very long value', `#${'0'.repeat(5000)}`],
    ['another type', 5],
    ['an object', { r: 1 }],
    ['nothing', null],
  ])('names the token that has %s', async (_case, value) => {
    expect(await read({ ...lagoon, tokens: { '--text': '#fff', '--card': value } })).toEqual({
      token: '--card',
    });
  });

  it.each([
    ['not_json', ''],
    ['not_json', '<svg onload="alert(1)">'],
    ['not_json', "{ name: 'Lagoon' }"],
    ['not_theme', 'null'],
    ['not_theme', 5],
    ['not_theme', [lagoon]],
    ['not_theme', { ...lagoon, name: ' ' }],
    ['not_theme', { ...lagoon, name: 5 }],
    ['not_theme', { ...lagoon, base: 'sepia' }],
    ['not_theme', { ...lagoon, tokens: ['#000'] }],
    ['not_theme', { name: 'Roku', version: '1.0.0', entrypoint: 'bin/roku' }],
    ['not_theme', { ...lagoon, app_theme: 'dark' }],
    ['no_colour', { ...lagoon, tokens: {} }],
    ['no_colour', { ...lagoon, tokens: many(96) }],
    ['too_large', { ...lagoon, tokens: many(97) }],
    ['too_large', { ...lagoon, tokens: many(5000) }],
    ['too_large', ' '.repeat(64 * 1024 + 1)],
  ])('answers %s for %j', async (problem, content) => {
    expect(await read(content)).toBe(problem);
  });
});
