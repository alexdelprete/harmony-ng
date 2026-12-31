import { describe, expect, it, vi } from 'vitest';
import { HubHttpClient } from '../services/http';
import {
  ICON_CATALOG_BASE_URL,
  ICON_CATALOG_FALLBACK_URL,
  ICON_CATALOG_MANIFEST_URL,
  fetchIconAssetBlob,
  listCatalogCountries,
  loadOnlineCatalog,
  searchOnlineIcons,
  type OnlineIconItem,
} from './onlineCatalog';

function stubIndexedDb(initial?: Record<string, unknown>) {
  const store = new Map<string, unknown>(Object.entries(initial ?? {}));
  const put = vi.fn((value: unknown, key: string) => {
    store.set(key, value);
  });
  const get = vi.fn((key: string) => {
    const req = { result: store.get(key), onsuccess: () => {}, onerror: () => {} };
    queueMicrotask(() => req.onsuccess());
    return req;
  });
  const del = vi.fn((key: string) => {
    store.delete(key);
  });
  const db = {
    transaction: () => {
      const tx = {
        objectStore: () => ({ get, put, delete: del }),
        oncomplete: () => {},
        onerror: () => {},
      };
      queueMicrotask(() => tx.oncomplete());
      return tx;
    },
  };
  vi.stubGlobal('indexedDB', {
    open: () => {
      const req = { result: db, onsuccess: () => {}, onerror: () => {} };
      queueMicrotask(() => req.onsuccess());
      return req;
    },
  });
  return { store, get, put, del };
}

const sampleItems: OnlineIconItem[] = [
  {
    source: 'simple-icons',
    id: 'netflix',
    name: 'Netflix',
    url: 'https://example.com/n.svg',
    hex: 'E50914',
  },
  {
    source: 'simple-icons',
    id: 'sony',
    name: 'Sony',
    url: 'https://example.com/s.svg',
    hex: '000000',
  },
  {
    source: 'tv-logos',
    id: 'gb/bbc-one',
    name: 'BBC One',
    url: 'https://example.com/bbc1.png',
    country: 'gb',
    aliases: ['bbc1'],
  },
  {
    source: 'picons',
    id: 'hbo',
    name: 'HBO',
    url: 'https://example.com/hbo.png',
    country: 'us',
  },
];

describe('onlineCatalog', () => {
  it('ranks exact, prefix, substring and alias matches and filters by source/country', () => {
    expect(searchOnlineIcons(sampleItems, 'sony').map((i) => i.id)).toEqual(['sony']);
    expect(searchOnlineIcons(sampleItems, 'bbc1').map((i) => i.id)).toEqual(['gb/bbc-one']);
    expect(searchOnlineIcons(sampleItems, '', { source: 'tv-logos' }).map((i) => i.id)).toEqual([
      'gb/bbc-one',
    ]);
    expect(searchOnlineIcons(sampleItems, '', { source: 'brands' }).map((i) => i.id)).toEqual([
      'netflix',
      'sony',
    ]);
    expect(searchOnlineIcons(sampleItems, '', { country: 'us' }).map((i) => i.id)).toEqual(['hbo']);
    expect(listCatalogCountries(sampleItems)).toEqual(['gb', 'us']);
  });

  it('loads manifest and source indexes from the fixed Harmony-NG/icon-catalog URL', async () => {
    const fetchMock = vi.fn(async (url: string) => {
      if (url === ICON_CATALOG_MANIFEST_URL) {
        return new Response(
          JSON.stringify({
            version: '2026-12-20',
            generatedAt: '2026-12-20T00:00:00Z',
            sources: {
              'simple-icons': {
                count: 1,
                indexUrl: 'simple-icons.json',
                license: 'CC0-1.0',
                attributionUrl: 'https://simpleicons.org',
              },
              extra: {
                count: 1,
                indexUrl: 'extra.json',
                license: 'Upstream trademarks',
                attributionUrl: '',
              },
            },
          }),
          { status: 200, headers: { 'content-type': 'application/json' } },
        );
      }
      if (url.endsWith('/extra.json')) {
        return Response.json([
          { id: 'nintendo', name: 'Nintendo', url: 'https://example.com/nintendo.svg' },
        ]);
      }
      if (url.endsWith('/simple-icons.json')) {
        return new Response(
          JSON.stringify([
            { slug: 'netflix', title: 'Netflix', hex: 'E50914', url: 'https://example.com/n.svg' },
          ]),
          { status: 200, headers: { 'content-type': 'application/json' } },
        );
      }
      return new Response('missing', { status: 404 });
    });

    const result = await loadOnlineCatalog({
      forceRefresh: true,
      fetchImpl: fetchMock as typeof fetch,
    });
    expect(result.manifest.version).toBe('2026-12-20');
    expect(result.items).toEqual([
      {
        source: 'extra',
        id: 'nintendo',
        name: 'Nintendo',
        url: 'https://example.com/nintendo.svg',
        hex: undefined,
        country: undefined,
        aliases: undefined,
      },
      {
        source: 'simple-icons',
        id: 'netflix',
        name: 'Netflix',
        url: 'https://example.com/n.svg',
        hex: 'E50914',
        country: undefined,
        aliases: undefined,
      },
    ]);
  });

  it('reads the catalog from GitHub when the CDN does not answer', async () => {
    const asked: string[] = [];
    const fetchMock = vi.fn(async (url: string) => {
      asked.push(url);
      if (url === ICON_CATALOG_MANIFEST_URL) throw new TypeError('Failed to fetch');
      if (url === `${ICON_CATALOG_FALLBACK_URL}/manifest.json`) {
        return Response.json({
          version: '2026-12-24',
          generatedAt: '2026-12-24T00:00:00Z',
          sources: {
            'tv-logos': { count: 1, indexUrl: 'tv-logos.json', license: 'MIT', attributionUrl: '' },
          },
        });
      }
      if (url === `${ICON_CATALOG_FALLBACK_URL}/tv-logos.json`) {
        return Response.json([{ id: 'gb/bbc-one', name: 'BBC One', url: 'logos/bbc-one.png' }]);
      }
      return new Response('missing', { status: 404 });
    });

    const result = await loadOnlineCatalog({
      forceRefresh: true,
      fetchImpl: fetchMock as typeof fetch,
    });
    expect(asked[0]).toBe(ICON_CATALOG_MANIFEST_URL);
    expect(ICON_CATALOG_MANIFEST_URL).toMatch(/^https:\/\/cdn\.jsdelivr\.net\//);
    expect(result.items.map((item) => item.url)).toEqual([
      `${ICON_CATALOG_FALLBACK_URL}/logos/bbc-one.png`,
    ]);
  });

  it("fills an entry's id or file into the address pattern of its source", async () => {
    const source = (indexUrl: string, urlPattern: string) => ({
      count: 1,
      indexUrl,
      urlPattern,
      license: '',
      attributionUrl: '',
    });
    const fetchMock = vi.fn(async (url: string) => {
      if (url === ICON_CATALOG_MANIFEST_URL) {
        return Response.json({
          version: '2026-12-24',
          generatedAt: '2026-12-24T00:00:00Z',
          sources: {
            'tv-logos': source('tv-logos.json', 'https://tv.example.com/countries/{id}.png'),
            picons: source('picons-snp.json', 'https://picons.example.com/{file}'),
          },
        });
      }
      return url.endsWith('/tv-logos.json')
        ? Response.json([{ id: 'ukraine/100%-news-ua', name: '100% News' }])
        : Response.json([{ id: 'hbo', name: 'Hbo', file: 'hbo.default.svg' }]);
    });

    const result = await loadOnlineCatalog({
      forceRefresh: true,
      fetchImpl: fetchMock as typeof fetch,
    });
    expect(result.items.map((item) => item.url)).toEqual([
      'https://tv.example.com/countries/ukraine/100%25-news-ua.png',
      'https://picons.example.com/hbo.default.svg',
    ]);
  });

  it('leaves out a source it cannot read, does not cache that, and fails when none is left', async () => {
    const put = vi.fn();
    const db = {
      transaction: () => {
        const tx = { objectStore: () => ({ put }), oncomplete: () => {} };
        queueMicrotask(() => tx.oncomplete());
        return tx;
      },
    };
    vi.stubGlobal('indexedDB', {
      open: () => {
        const req = { result: db, onsuccess: () => {} };
        queueMicrotask(() => req.onsuccess());
        return req;
      },
    });
    const good = () =>
      Response.json([{ id: 'sony', name: 'Sony', url: 'https://example.com/s.png' }]);
    const load = (extra: () => Response, brands: () => Response) =>
      loadOnlineCatalog({
        forceRefresh: true,
        fetchImpl: (async (url: string) => {
          if (url.endsWith('/extra.json')) return extra();
          if (url.endsWith('/simple-icons.json')) return brands();
          return Response.json({
            sources: {
              extra: { indexUrl: 'extra.json' },
              'simple-icons': { indexUrl: 'simple-icons.json' },
            },
          });
        }) as typeof fetch,
      });
    const failures: Array<() => Response> = [
      () => new Response('[{"id": "a"} {"id": "b"}]'),
      () => new Response('missing', { status: 404 }),
      () => Response.json([{ id: 'a', name: 'A' }]),
      () => {
        throw new TypeError('Failed to fetch');
      },
    ];
    try {
      for (const bad of failures) {
        const { items } = await load(bad, good);
        expect(items.map((item) => item.id)).toEqual(['sony']);
        await expect(load(bad, bad)).rejects.toThrow();
      }
      expect(put).not.toHaveBeenCalled();
      await load(good, good);
      expect(put).toHaveBeenCalledTimes(1);
    } finally {
      vi.unstubAllGlobals();
    }
  });

  it('falls back to Hub proxy only when allowed and throws clear error otherwise', async () => {
    const corsFail = vi.fn(async () => {
      throw new TypeError('Failed to fetch');
    });
    const proxyFetch = vi.fn(
      async () =>
        new Response(new Uint8Array([1, 2, 3]), {
          status: 200,
          headers: { 'content-type': 'image/png' },
        }),
    );
    const http = new HubHttpClient({ fetch: proxyFetch });

    await expect(
      fetchIconAssetBlob('https://example.com/a.png', http, {
        allowProxy: false,
        fetchImpl: corsFail as typeof fetch,
      }),
    ).rejects.toThrow('CORS_BLOCKED_ADMIN_REQUIRED');

    const blob = await fetchIconAssetBlob('https://example.com/a.png', http, {
      allowProxy: true,
      fetchImpl: corsFail as typeof fetch,
    });
    expect(blob.size).toBe(3);
    expect(proxyFetch).toHaveBeenCalledTimes(1);
  });

  it('reports all host failures when both CDN and GitHub fail', async () => {
    vi.resetModules();
    const { loadOnlineCatalog: loadFresh, ICON_CATALOG_MANIFEST_URL: manifestUrl } =
      await import('./onlineCatalog');
    const fetchMock = vi.fn(async (url: string) => {
      if (url === manifestUrl) return new Response('forbidden', { status: 403 });
      return new Response('rate limited', { status: 429, headers: { 'Retry-After': '10' } });
    });

    await expect(
      loadFresh({ forceRefresh: true, fetchImpl: fetchMock as typeof fetch }),
    ).rejects.toThrow(/jsDelivr: HTTP 403; GitHub: HTTP 429/);
  });

  it('sends If-None-Match and reuses cached manifest and items on 304, refreshing fetchedAt', async () => {
    vi.useFakeTimers();
    const initialTime = Date.UTC(2026, 11, 20, 12, 0, 0);
    vi.setSystemTime(initialTime);
    const idb = stubIndexedDb();
    try {
      const manifestBody = {
        version: '2026-12-20',
        generatedAt: '2026-12-20T00:00:00Z',
        sources: {
          extra: { count: 1, indexUrl: 'extra.json', license: '', attributionUrl: '' },
        },
      };
      const firstFetch = vi.fn(async (url: string) => {
        if (url === ICON_CATALOG_MANIFEST_URL) {
          return new Response(JSON.stringify(manifestBody), {
            status: 200,
            headers: { 'content-type': 'application/json', ETag: '"manifest-v1"' },
          });
        }
        return new Response(
          JSON.stringify([{ id: 'nintendo', name: 'Nintendo', url: 'https://example.com/n.svg' }]),
          {
            status: 200,
            headers: { 'content-type': 'application/json', ETag: '"extra-v1"' },
          },
        );
      });

      await loadOnlineCatalog({ forceRefresh: true, fetchImpl: firstFetch as typeof fetch });
      const storedAfterFirst = idb.store.get('index_v2') as {
        fetchedAt: number;
        manifestBase?: string;
        manifestEtag?: string;
        etags?: Record<string, string>;
      };
      expect(storedAfterFirst.manifestBase).toBe(ICON_CATALOG_BASE_URL);
      expect(storedAfterFirst.manifestEtag).toBe('"manifest-v1"');
      expect(storedAfterFirst.etags?.[`${ICON_CATALOG_BASE_URL}/extra.json`]).toBe('"extra-v1"');

      // Advance time and revalidate: manifest returns 304.
      const laterTime = initialTime + 10 * 24 * 60 * 60 * 1000;
      vi.setSystemTime(laterTime);
      const seenHeaders: Array<string | null> = [];
      const revalidateFetch = vi.fn(async (url: string, init?: RequestInit) => {
        const etag = new Headers(init?.headers).get('If-None-Match');
        seenHeaders.push(etag);
        expect(etag).toBe(url === ICON_CATALOG_MANIFEST_URL ? '"manifest-v1"' : '"extra-v1"');
        return new Response(null, { status: 304 });
      });

      const cachedResult = await loadOnlineCatalog({
        forceRefresh: true,
        fetchImpl: revalidateFetch as typeof fetch,
      });
      expect(seenHeaders).toEqual(['"manifest-v1"', '"extra-v1"']);
      expect(cachedResult.fromCache).toBe(true);
      expect(cachedResult.items.map((i) => i.id)).toEqual(['nintendo']);
      expect((idb.store.get('index_v2') as { fetchedAt: number }).fetchedAt).toBe(laterTime);
    } finally {
      vi.unstubAllGlobals();
      vi.useRealTimers();
    }
  });

  it('does not send a CDN ETag to the GitHub fallback host', async () => {
    const idb = stubIndexedDb({
      index_v2: {
        fetchedAt: Date.UTC(2026, 11, 1, 0, 0, 0),
        manifestBase: ICON_CATALOG_BASE_URL,
        manifestEtag: '"cdn-etag"',
        etags: { [`${ICON_CATALOG_BASE_URL}/extra.json`]: '"cdn-extra-etag"' },
        manifest: { version: 'old', generatedAt: '', sources: {} },
        items: [{ source: 'extra', id: 'old', name: 'Old', url: 'https://example.com/old.svg' }],
      },
    });
    try {
      const seen: Array<{ url: string; ifNoneMatch: string | null }> = [];
      const fetchMock = vi.fn(async (url: string, init?: RequestInit) => {
        seen.push({ url, ifNoneMatch: new Headers(init?.headers).get('If-None-Match') });
        if (url === ICON_CATALOG_MANIFEST_URL) return new Response('nope', { status: 502 });
        if (url === `${ICON_CATALOG_FALLBACK_URL}/manifest.json`) {
          return new Response(
            JSON.stringify({
              version: '2026-12-25',
              generatedAt: '2026-12-25T00:00:00Z',
              sources: {
                extra: { count: 1, indexUrl: 'extra.json', license: '', attributionUrl: '' },
              },
            }),
            { status: 200, headers: { ETag: '"gh-etag"' } },
          );
        }
        return Response.json([{ id: 'new', name: 'New', url: 'https://example.com/new.svg' }]);
      });

      const result = await loadOnlineCatalog({
        forceRefresh: true,
        fetchImpl: fetchMock as typeof fetch,
      });
      expect(seen).toEqual([
        { url: ICON_CATALOG_MANIFEST_URL, ifNoneMatch: '"cdn-etag"' },
        { url: `${ICON_CATALOG_FALLBACK_URL}/manifest.json`, ifNoneMatch: null },
        { url: `${ICON_CATALOG_FALLBACK_URL}/extra.json`, ifNoneMatch: null },
      ]);
      expect(result.items.map((i) => i.id)).toEqual(['new']);
      expect((idb.store.get('index_v2') as { manifestBase?: string }).manifestBase).toBe(
        ICON_CATALOG_FALLBACK_URL,
      );
    } finally {
      vi.unstubAllGlobals();
    }
  });

  it('reuses cached per-source items on 304 when manifest changed', async () => {
    stubIndexedDb({
      index_v2: {
        fetchedAt: Date.UTC(2026, 11, 20, 0, 0, 0),
        manifestBase: ICON_CATALOG_BASE_URL,
        manifestEtag: '"manifest-v1"',
        etags: { [`${ICON_CATALOG_BASE_URL}/extra.json`]: '"extra-v1"' },
        manifest: { version: 'v1', generatedAt: '', sources: {} },
        items: [{ source: 'extra', id: 'old', name: 'Old', url: 'https://example.com/old.svg' }],
      },
    });
    try {
      const fetchMock = vi.fn(async (url: string, init?: RequestInit) => {
        if (url === ICON_CATALOG_MANIFEST_URL) {
          return new Response(
            JSON.stringify({
              version: 'v2',
              generatedAt: '2026-12-26T00:00:00Z',
              sources: {
                extra: { count: 1, indexUrl: 'extra.json', license: '', attributionUrl: '' },
                'simple-icons': {
                  count: 1,
                  indexUrl: 'simple-icons.json',
                  license: '',
                  attributionUrl: '',
                },
              },
            }),
            { status: 200, headers: { ETag: '"manifest-v2"' } },
          );
        }
        if (url.endsWith('/extra.json')) {
          expect(new Headers(init?.headers).get('If-None-Match')).toBe('"extra-v1"');
          return new Response(null, { status: 304 });
        }
        return Response.json([{ id: 'sony', name: 'Sony', url: 'https://example.com/sony.svg' }]);
      });

      const result = await loadOnlineCatalog({
        forceRefresh: true,
        fetchImpl: fetchMock as typeof fetch,
      });
      expect(result.manifest.version).toBe('v2');
      expect(result.items.map((i) => i.id)).toEqual(['old', 'sony']);
    } finally {
      vi.unstubAllGlobals();
    }
  });

  /** A cached catalog of one source, with ETags, whose image addresses come from `urlPattern`. */
  const cachedPicons = (urlPattern: string) => ({
    index_v2: {
      fetchedAt: Date.UTC(2026, 11, 20, 0, 0, 0),
      manifestBase: ICON_CATALOG_BASE_URL,
      manifestEtag: '"manifest-v1"',
      etags: { [`${ICON_CATALOG_BASE_URL}/picons.json`]: '"picons-v1"' },
      manifest: {
        version: 'v1',
        generatedAt: '',
        sources: {
          picons: {
            count: 1,
            indexUrl: 'picons.json',
            urlPattern,
            license: '',
            attributionUrl: '',
          },
        },
      },
      items: [{ source: 'picons', id: 'old', name: 'Old', url: 'https://old.example.com/old.png' }],
    },
  });

  it('reads a changed index when the manifest is unchanged', async () => {
    stubIndexedDb(cachedPicons('https://old.example.com/{id}.png'));
    try {
      const result = await loadOnlineCatalog({
        forceRefresh: true,
        fetchImpl: (async (url: string) =>
          url === ICON_CATALOG_MANIFEST_URL
            ? new Response(null, { status: 304 })
            : Response.json([{ id: 'new', name: 'New' }])) as typeof fetch,
      });
      expect(result.items.map((i) => i.url)).toEqual(['https://old.example.com/new.png']);
      expect(result.fromCache).toBe(false);
    } finally {
      vi.unstubAllGlobals();
    }
  });

  it('builds the image addresses again when the address pattern changed', async () => {
    const stored = cachedPicons('https://old.example.com/{id}.png');
    stubIndexedDb(stored);
    const { manifest } = cachedPicons('https://new.example.com/{id}.png').index_v2;
    try {
      const result = await loadOnlineCatalog({
        forceRefresh: true,
        fetchImpl: (async (url: string, init?: RequestInit) => {
          if (url === ICON_CATALOG_MANIFEST_URL) return Response.json(manifest);
          return new Headers(init?.headers).has('If-None-Match')
            ? new Response(null, { status: 304 })
            : Response.json([{ id: 'old', name: 'Old' }]);
        }) as typeof fetch,
      });
      expect(result.items.map((i) => i.url)).toEqual(['https://new.example.com/old.png']);
    } finally {
      vi.unstubAllGlobals();
    }
  });

  it('goes on showing the other sources when one of them is limited', async () => {
    vi.resetModules();
    const { loadOnlineCatalog: loadFresh } = await import('./onlineCatalog');
    const fetchImpl = (async (url: string) => {
      if (url.endsWith('/manifest.json')) {
        return Response.json({
          sources: { extra: { indexUrl: 'extra.json' }, picons: { indexUrl: 'picons.json' } },
        });
      }
      return url.endsWith('/extra.json')
        ? new Response('too many', { status: 429 })
        : Response.json([{ id: 'hbo', name: 'HBO', url: 'https://example.com/hbo.png' }]);
    }) as typeof fetch;
    for (let opened = 0; opened < 2; opened++) {
      const { items } = await loadFresh({ fetchImpl });
      expect(items.map((i) => i.id)).toEqual(['hbo']);
    }
  });

  it('enforces a short 429 cooldown with Retry-After even on forceRefresh', async () => {
    vi.resetModules();
    vi.useFakeTimers();
    const start = Date.UTC(2026, 11, 26, 12, 0, 0);
    vi.setSystemTime(start);
    const idb = stubIndexedDb();
    try {
      const { loadOnlineCatalog: loadFresh } = await import('./onlineCatalog');
      const fetch429 = vi.fn(
        async () => new Response('too many', { status: 429, headers: { 'Retry-After': '45' } }),
      );
      await expect(
        loadFresh({ forceRefresh: true, fetchImpl: fetch429 as typeof fetch }),
      ).rejects.toThrow(/HTTP 429/);
      expect(fetch429).toHaveBeenCalledTimes(2);

      // Immediate forceRefresh is blocked by cooldown without calling fetch.
      const fetchBlocked = vi.fn(async () => new Response('should not run', { status: 200 }));
      await expect(
        loadFresh({ forceRefresh: true, fetchImpl: fetchBlocked as typeof fetch }),
      ).rejects.toThrow('Rate limited (HTTP 429). Try again in 45s.');
      expect(fetchBlocked).not.toHaveBeenCalled();

      // HTTP-date Retry-After and clamping: advance past 45s and return HTTP-date 600s away (clamped to 300s).
      vi.advanceTimersByTime(46_000);
      const futureDate = new Date(Date.now() + 600_000).toUTCString();
      const fetchDate429 = vi.fn(
        async () =>
          new Response('too many', { status: 429, headers: { 'Retry-After': futureDate } }),
      );
      await expect(
        loadFresh({ forceRefresh: true, fetchImpl: fetchDate429 as typeof fetch }),
      ).rejects.toThrow(/HTTP 429/);
      await expect(
        loadFresh({ forceRefresh: true, fetchImpl: fetchBlocked as typeof fetch }),
      ).rejects.toThrow('Rate limited (HTTP 429). Try again in 300s.');

      // Persisted cooldown record is not written when there is no cache entry yet.
      expect(idb.store.has('index_v2')).toBe(false);
    } finally {
      vi.unstubAllGlobals();
      vi.useRealTimers();
    }
  });

  it('does not trigger a 429 cooldown when the fallback host succeeds', async () => {
    const fetchMock = vi.fn(async (url: string) => {
      if (url === ICON_CATALOG_MANIFEST_URL) {
        return new Response('too many', { status: 429, headers: { 'Retry-After': '60' } });
      }
      if (url === `${ICON_CATALOG_FALLBACK_URL}/manifest.json`) {
        return Response.json({
          version: '2026-12-26',
          generatedAt: '2026-12-26T00:00:00Z',
          sources: { extra: { count: 1, indexUrl: 'extra.json', license: '', attributionUrl: '' } },
        });
      }
      return Response.json([{ id: 'ok', name: 'Ok', url: 'https://example.com/ok.svg' }]);
    });

    const first = await loadOnlineCatalog({
      forceRefresh: true,
      fetchImpl: fetchMock as typeof fetch,
    });
    expect(first.items.map((i) => i.id)).toEqual(['ok']);

    const second = await loadOnlineCatalog({
      forceRefresh: true,
      fetchImpl: fetchMock as typeof fetch,
    });
    expect(second.items.map((i) => i.id)).toEqual(['ok']);
  });
});
