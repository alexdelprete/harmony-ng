#ifndef HARMONY_MEDIA_COVER_H
#define HARMONY_MEDIA_COVER_H

/*
 * Album-cover fetcher, single-helper serializer, and RAM cache manager
 * (docs/NOW_PLAYING_DESIGN.md section 6).
 *
 * Compiled active only when HARMONY_NOW_PLAYING_V2 == 1 (Section 10).
 */

#include "media_control.h"
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#if HARMONY_NOW_PLAYING_V2

#define MEDIA_COVER_CACHE_DIR_DEFAULT "/tmp/media_covers"
#define MEDIA_COVER_HELPER_BIN_DEFAULT "/data/harmony/bin/hub_cover"
#define MEDIA_COVER_HASH_LEN 16

typedef struct {
    int tls;        /* 1 for https, 0 for http */
    int port;       /* 1..65535 */
    char host[256]; /* hostname or bare IPv4/IPv6 literal */
} mc_url_t;

/* Validates http:// or https:// URL (1..512 bytes, no control chars or whitespace)
 * and extracts scheme, host, and port. Returns 0 on success, -1 on invalid URL. */
int media_cover_parse_url(const char *url, mc_url_t *out);

/* Resolves host once, rejects loopback and unspecified addresses (incl. IPv4-mapped),
 * formats comma-separated numeric addresses for hub_fetch --connect-to, and sets
 * *all_private to 1 iff every resolved address is RFC1918 / link-local / IPv6 ULA.
 * Returns 0 on success, -1 DNS failure, -2 refused local/unspecified address. */
int media_cover_resolve_checked(const char *host, int port, char *out_addrs, size_t out_sz,
                                int *all_private);

/* Returns 1 iff hash is exactly 16 lowercase hex chars ([0-9a-f]{16}). */
int media_cover_is_valid_hash(const char *hash);

/* Cache limit for unreferenced covers: 4 on <= 48 MiB RAM Hubs, else 8. */
int media_cover_cache_limit_from_meminfo(const char *meminfo_path);

/* Tests: override cache dir / helper path / meminfo path (NULL restores default). */
void media_cover_set_cache_dir(const char *dir);
void media_cover_set_helper_path(const char *path);
void media_cover_set_meminfo_path(const char *path);

/* Looks up a cached cover PNG by 16-hex hash, refreshes its LRU timestamp, writes
 * its path into out_path, and returns 0. Returns -1 if invalid or not cached. */
int media_cover_open_path(const char *hash, char *out_path, size_t out_sz);

/* Ensures cache eviction preserves all hashes in preserve_hashes[0..n_preserve-1]
 * plus at most limit unreferenced entries (oldest unreferenced removed first). */
void media_cover_evict_except(const char hashes[][MEDIA_COVER_HASH_LEN + 1], int n_hashes, int limit);

/* Main-loop tick: kicks off cover fetches for watched devices (max 2 fetches total,
 * 1 per device, 1 helper at a time), applies completed hashes, and runs LRU eviction
 * keeping device_state and held-session hashes. */
void media_cover_tick(int watch_active, const char *const *watch_devs, int n_watch_devs,
                      const char *hold_hash);

#else /* HARMONY_NOW_PLAYING_V2 == 0 */

static inline void media_cover_tick(int watch_active, const char *const *watch_devs,
                                    int n_watch_devs, const char *hold_hash) {
    (void)watch_active; (void)watch_devs; (void)n_watch_devs; (void)hold_hash;
}

#endif /* HARMONY_NOW_PLAYING_V2 */

#ifdef __cplusplus
}
#endif

#endif /* HARMONY_MEDIA_COVER_H */
