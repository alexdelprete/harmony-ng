import { describe, expect, it } from 'vitest';
import { sha256Hex } from './sha256';

describe('sha256Hex', () => {
  it('gives what Web Crypto gives, around every padding edge', async () => {
    for (const length of [0, 1, 3, 55, 56, 63, 64, 65, 119, 120, 1000, 70_000]) {
      const data = Uint8Array.from({ length }, (_, i) => (i * 31 + length) & 0xff);
      const digest = new Uint8Array(await crypto.subtle.digest('SHA-256', data));
      const hex = [...digest].map((b) => b.toString(16).padStart(2, '0')).join('');
      expect(sha256Hex(data)).toBe(hex);
    }
  });
});
