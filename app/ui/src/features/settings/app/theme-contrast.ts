import type { AppTheme } from '../../../lib/design/app-theme';

/** What is hard to read: `app_settings.theme_part_<part>` names it. */
export type ContrastPart =
  | 'text'
  | 'secondary'
  | 'links'
  | 'status'
  | 'buttons'
  | 'power'
  | 'messages'
  | 'borders'
  | 'equipment';

export interface LowContrast {
  part: ContrastPart;
  /** The lowest ratio of the part, below `target`. */
  ratio: number;
  target: number;
}

/** Red, green and blue from 0 to 255, then the opacity from 0 to 1. */
export type Colour = readonly [number, number, number, number];

interface Pair {
  part: ContrastPart;
  colours: string[];
  /** The backgrounds the app puts the colours on. */
  on: string[];
  /** What shows through a translucent background. */
  under?: string;
  target?: number;
}

/** The targets of docs/UI_DESIGN.md 3.1. */
const TEXT = 4.5;
const SHAPE = 3;

/** The page: the shell's background is the canvas, unless the theme sets its own. */
const PAGE = ['--canvas', '--shell-background'];
const SURFACES = [...PAGE, '--nav', '--card', '--key', '--key-raised', '--running'];
const PANEL = ['--equipment-bg-glow', '--equipment-bg-start', '--equipment-bg-end'];

/** The colours the app draws on each other (docs/UI_DESIGN.md 3.1). */
const PAIRS: Pair[] = [
  { part: 'text', colours: ['--text'], on: SURFACES },
  { part: 'secondary', colours: ['--text-variant'], on: SURFACES },
  // Also the focus ring, whose own target is lower
  { part: 'links', colours: ['--primary'], on: SURFACES },
  { part: 'status', colours: ['--live', '--error'], on: [...PAGE, '--card'] },
  { part: 'status', colours: ['--warning'], on: [...PAGE, '--card'], target: SHAPE },
  { part: 'buttons', colours: ['--on-primary'], on: ['--primary'] },
  { part: 'buttons', colours: ['--on-primary-container'], on: ['--primary-container'] },
  { part: 'power', colours: ['--on-power-container'], on: ['--power-container'] },
  { part: 'power', colours: ['--on-inverse'], on: ['--error'] }, // under the pointer
  { part: 'messages', colours: ['--on-inverse'], on: ['--inverse'] },
  { part: 'borders', colours: ['--outline'], on: [...PAGE, '--card', '--key'], target: SHAPE },
  { part: 'equipment', colours: ['--equipment-ink', '--equipment-kicker'], on: PANEL },
  ...PANEL.map((under): Pair => ({
    part: 'equipment',
    colours: ['--equipment-ink'],
    on: ['--equipment-key-bg'],
    under,
  })),
  {
    part: 'equipment',
    colours: ['--equipment-key-pressed-ink'],
    on: ['--equipment-key-pressed-bg'],
  },
];

function over(top: Colour, bottom: Colour): Colour {
  const mix = (at: 0 | 1 | 2): number => top[at] * top[3] + bottom[at] * (1 - top[3]);
  return [mix(0), mix(1), mix(2), 1];
}

/** WCAG 2 relative luminance. */
function luminance(colour: Colour): number {
  const linear = (at: 0 | 1 | 2): number => {
    const channel = colour[at] / 255;
    return channel <= 0.04045 ? channel / 12.92 : ((channel + 0.055) / 1.055) ** 2.4;
  };
  return 0.2126 * linear(0) + 0.7152 * linear(1) + 0.0722 * linear(2);
}

function contrast(a: Colour, b: Colour): number {
  const [dark, light] = [luminance(a), luminance(b)].sort((x, y) => x - y) as [number, number];
  return (light + 0.05) / (dark + 0.05);
}

/** The parts of the app below their target, each with its lowest ratio. */
export function lowContrast(colourOf: (token: string) => Colour): LowContrast[] {
  const low = new Map<ContrastPart, LowContrast>();
  for (const { part, colours, on, under = '--canvas', target = TEXT } of PAIRS) {
    const bottom = over(colourOf(under), colourOf('--canvas'));
    for (const token of on) {
      const background = over(colourOf(token), bottom);
      for (const colour of colours) {
        const ratio = contrast(over(colourOf(colour), background), background);
        if (ratio < target && ratio < (low.get(part)?.ratio ?? Infinity))
          low.set(part, { part, ratio, target });
      }
    }
  }
  return [...low.values()];
}

/**
 * Checks a theme before it is applied. The browser reads the colours, on a hidden element that has
 * the theme: any notation works, and a token the theme leaves out has its base theme's value.
 */
export function checkContrast(theme: AppTheme): LowContrast[] {
  const probe = document.createElement('div');
  probe.hidden = true;
  probe.dataset.theme = theme.base;
  // Not among Light's tokens: the probe would inherit the page's
  probe.style.setProperty('--shell-background', 'var(--canvas)');
  for (const [name, value] of Object.entries(theme.tokens)) probe.style.setProperty(name, value);
  document.body.append(probe);
  try {
    return lowContrast((token) => {
      probe.style.color = `var(${token})`;
      return parseColour(getComputedStyle(probe).color);
    });
  } finally {
    probe.remove();
  }
}

/** A computed colour: `rgb(1, 2, 3)`, `rgba(1, 2, 3, 0.5)`, or `color(srgb 0 0.5 1 / 0.5)`. */
export function parseColour(text: string): Colour {
  const [r = 0, g = 0, b = 0, opacity = 1] = (text.match(/[\d.]+/g) ?? []).map(Number);
  const scale = text.startsWith('color(') ? 255 : 1;
  return [r * scale, g * scale, b * scale, opacity];
}
