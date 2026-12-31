#define _GNU_SOURCE
#ifndef HARMONY_NOW_PLAYING_V2
#define HARMONY_NOW_PLAYING_V2 1
#endif

#include "device_state.h"
#include "http_util.h"
#include "media_cover.h"

#include <assert.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int g_pass;
static int g_copy_url_calls;
static const char *g_stub_dev;
static const char *g_stub_url;

/* Minimal standalone stubs so test_media_cover links directly with media_cover.c. */
int device_state_copy_cover_url(const char *d, char *o, size_t sz) {
    g_copy_url_calls++;
    if (g_stub_dev && g_stub_url && d && strcmp(d, g_stub_dev) == 0 && o && sz > 0) {
        snprintf(o, sz, "%s", g_stub_url);
        return 0;
    }
    return -1;
}
int device_state_cover_hashes_in_use(char h[][DS_COVER_HASH_LEN + 1], int m) { (void)h; (void)m; return 0; }
int device_state_set_cover_hash(const char *d, const char *u, const char *h) { (void)d; (void)u; (void)h; return -1; }
const char *hub_fetch_path(void) { return "/nonexistent/hub_fetch"; }
int hub_fetch_available(void) { return 0; }
int run_argv_limited(char *const argv[], const char *w, long mb, unsigned int ms) { (void)argv; (void)w; (void)mb; (void)ms; return -1; }
int run_argv_capture(char *const argv[], char *buf, size_t sz, unsigned int ms) { (void)argv; (void)buf; (void)sz; (void)ms; return -1; }

static void check(int cond, const char *name) {
    if (!cond) {
        fprintf(stderr, "FAIL: %s\n", name);
        exit(1);
    }
    g_pass++;
}

static void write_dummy(const char *dir, const char *hash) {
    char p[512];
    snprintf(p, sizeof(p), "%s/%s.png", dir, hash);
    int fd = open(p, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    assert(fd >= 0);
    const char *b = "PNG";
    assert(write(fd, b, 3) == 3);
    close(fd);
}

static int file_exists(const char *dir, const char *hash) {
    char p[512];
    snprintf(p, sizeof(p), "%s/%s.png", dir, hash);
    struct stat st;
    return stat(p, &st) == 0;
}

int main(void) {
    /* 1. URL parser validation */
    mc_url_t u;
    check(media_cover_parse_url("https://img.example.com/art.jpg", &u) == 0 &&
          u.tls == 1 && u.port == 443 && strcmp(u.host, "img.example.com") == 0,
          "https default port");
    check(media_cover_parse_url("http://192.168.1.50:8123/api/media_player_proxy/x", &u) == 0 &&
          u.tls == 0 && u.port == 8123 && strcmp(u.host, "192.168.1.50") == 0,
          "http private IPv4 with port");
    check(media_cover_parse_url("http://[fe80::1]:8095/cover.png", &u) == 0 &&
          u.tls == 0 && u.port == 8095 && strcmp(u.host, "fe80::1") == 0,
          "http bracketed IPv6 with port");
    check(media_cover_parse_url("ftp://example.com/a.png", &u) == -1, "ftp rejected");
    check(media_cover_parse_url("https://user:pass@example.com/a.png", &u) == -1, "userinfo rejected");
    check(media_cover_parse_url("https://example.com/a b.png", &u) == -1, "space rejected");
    check(media_cover_parse_url("https://example.com/a\n.png", &u) == -1, "control char rejected");
    check(media_cover_parse_url("http://example.com:99999/a.png", &u) == -1, "port out of range rejected");

    /* 2. Address validation: loopback & unspecified refused; private vs public TLS flag */
    char addrs[256];
    int priv = -1;
    check(media_cover_resolve_checked("127.0.0.1", 80, addrs, sizeof(addrs), &priv) == -2,
          "127.0.0.1 refused");
    check(media_cover_resolve_checked("0.0.0.0", 80, addrs, sizeof(addrs), &priv) == -2,
          "0.0.0.0 refused");
    check(media_cover_resolve_checked("::1", 80, addrs, sizeof(addrs), &priv) == -2,
          "::1 refused");
    check(media_cover_resolve_checked("::ffff:127.0.0.1", 80, addrs, sizeof(addrs), &priv) == -2,
          "::ffff:127.0.0.1 refused");
    check(media_cover_resolve_checked("192.168.1.20", 8123, addrs, sizeof(addrs), &priv) == 0 &&
          priv == 1 && strcmp(addrs, "192.168.1.20") == 0,
          "RFC1918 marked private");
    check(media_cover_resolve_checked("10.0.0.5", 443, addrs, sizeof(addrs), &priv) == 0 && priv == 1,
          "10/8 marked private");
    check(media_cover_resolve_checked("172.16.5.4", 443, addrs, sizeof(addrs), &priv) == 0 && priv == 1,
          "172.16/12 marked private");
    check(media_cover_resolve_checked("fd00::1234", 443, addrs, sizeof(addrs), &priv) == 0 && priv == 1,
          "IPv6 ULA marked private");
    check(media_cover_resolve_checked("8.8.8.8", 443, addrs, sizeof(addrs), &priv) == 0 && priv == 0,
          "public IPv4 requires cert check");

    /* 3. Hash validation (prevents path traversal) */
    check(media_cover_is_valid_hash("0123456789abcdef") == 1, "valid 16-hex hash");
    check(media_cover_is_valid_hash("0123456789ABCDEf") == 0, "uppercase rejected");
    check(media_cover_is_valid_hash("../0123456789abc") == 0, "traversal rejected");
    check(media_cover_is_valid_hash("0123456789abcde") == 0, "short hash rejected");

    /* 4. Meminfo RAM limit: 32 MB -> 4, 64 MB -> 8 */
    char mdir[] = "/tmp/test_cov_mem.XXXXXX";
    assert(mkdtemp(mdir));
    char m32[512], m64[512];
    snprintf(m32, sizeof(m32), "%s/m32", mdir);
    snprintf(m64, sizeof(m64), "%s/m64", mdir);
    FILE *f = fopen(m32, "w"); assert(f); fprintf(f, "MemTotal:       29696 kB\n"); fclose(f);
    f = fopen(m64, "w"); assert(f); fprintf(f, "MemTotal:       65536 kB\n"); fclose(f);
    check(media_cover_cache_limit_from_meminfo(m32) == 4, "32 MB Hub keeps 4 unreferenced covers");
    check(media_cover_cache_limit_from_meminfo(m64) == 8, "64 MB Hub keeps 8 unreferenced covers");
    unlink(m32); unlink(m64); rmdir(mdir);

    /* 5. Cache LRU eviction preserves referenced hashes + limit unreferenced */
    char cdir[] = "/tmp/test_cov_cache.XXXXXX";
    assert(mkdtemp(cdir));
    media_cover_set_cache_dir(cdir);
    static const char *hashes[6] = {
        "0000000000000001", "0000000000000002", "0000000000000003",
        "0000000000000004", "0000000000000005", "0000000000000006"
    };
    char outp[320];
    for (int i = 0; i < 6; i++) {
        write_dummy(cdir, hashes[i]);
        check(media_cover_open_path(hashes[i], outp, sizeof(outp)) == 0, "open cached cover");
        usleep(2000);
    }
    /* Refresh oldest (hashes[0]) via touch and pin hashes[1] as active. */
    check(media_cover_open_path(hashes[0], outp, sizeof(outp)) == 0, "touch oldest cover");
    char keep[1][17];
    snprintf(keep[0], sizeof(keep[0]), "%s", hashes[1]);
    media_cover_evict_except(keep, 1, 2);
    check(file_exists(cdir, hashes[1]), "pinned active hash preserved");
    check(file_exists(cdir, hashes[0]), "recently touched hash preserved");
    check(file_exists(cdir, hashes[5]), "newest hash preserved");
    check(!file_exists(cdir, hashes[2]), "evicted oldest unreferenced (2)");
    check(!file_exists(cdir, hashes[3]), "evicted oldest unreferenced (3)");
    check(!file_exists(cdir, hashes[4]), "evicted oldest unreferenced (4)");

    /* Traversal lookup fails cleanly. */
    check(media_cover_open_path("../etc/passwd", outp, sizeof(outp)) == -1, "traversal open refused");

    /* 6. media_cover_tick skips unwatched devices and handles loopback rejection off-loop. */
    const char *wdevs[1] = { "dev1" };
    g_stub_dev = "dev1";
    g_stub_url = "https://img.example.com/cover.jpg";
    g_copy_url_calls = 0;
    media_cover_tick(0, wdevs, 1, NULL);
    check(g_copy_url_calls == 0, "unwatched device does not trigger cover lookup");
    g_stub_url = "http://127.0.0.1:8080/local.jpg";
    media_cover_tick(1, wdevs, 1, NULL);
    check(g_copy_url_calls == 1, "watched device dispatches cover worker for URL");
    /* Wait briefly for detached worker thread to finish before exit/cleanup. */
    usleep(50000);

    /* 7. Orphan cache files are deleted on first tick after set_cache_dir, and non-matching files stay. */
    char odir[] = "/tmp/test_cov_orphan.XXXXXX";
    assert(mkdtemp(odir));
    const char *orphan = "abcdef0123456789";
    write_dummy(odir, orphan);
    char keep_txt[512];
    snprintf(keep_txt, sizeof(keep_txt), "%s/keep.txt", odir);
    int kfd = open(keep_txt, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    assert(kfd >= 0);
    assert(write(kfd, "ok", 2) == 2);
    close(kfd);
    media_cover_set_cache_dir(odir);
    media_cover_tick(0, NULL, 0, NULL);
    check(!file_exists(odir, orphan), "orphan 16-hex PNG deleted on first tick");
    struct stat kst;
    check(stat(keep_txt, &kst) == 0, "non-cover file untouched by orphan cleanup");
    unlink(keep_txt);
    rmdir(odir);

    /* 8. Device slot table reuses oldest unwatched idle slots beyond 32 devices. */
    media_cover_set_cache_dir(cdir);
    char devname[32];
    for (int i = 0; i < 40; i++) {
        snprintf(devname, sizeof(devname), "slotdev%d", i);
        g_stub_dev = devname;
        g_stub_url = "ftp://invalid.example/x";
        const char *one[1] = { devname };
        int before = g_copy_url_calls;
        media_cover_tick(1, one, 1, NULL);
        check(g_copy_url_calls == before + 1, "slot table accepts >32 sequential devices");
        usleep(10000);
    }
    usleep(50000);

    /* 9. Meminfo limit is cached after first read until set_meminfo_path resets it. */
    char cmem[] = "/tmp/test_cov_cmem.XXXXXX";
    assert(mkdtemp(cmem));
    char mf[512];
    snprintf(mf, sizeof(mf), "%s/meminfo", cmem);
    f = fopen(mf, "w"); assert(f); fprintf(f, "MemTotal:       65536 kB\n"); fclose(f);
    media_cover_set_meminfo_path(mf);
    for (int i = 0; i < 4; i++) {
        char h[17];
        snprintf(h, sizeof(h), "100000000000000%d", i);
        write_dummy(cdir, h);
        check(media_cover_open_path(h, outp, sizeof(outp)) == 0, "seed 64 MB cached file");
        usleep(2000);
    }
    write_dummy(cdir, "1000000000000004");
    check(media_cover_open_path("1000000000000004", outp, sizeof(outp)) == 0, "seed 5th 64 MB file");
    usleep(2000);
    media_cover_tick(0, NULL, 0, NULL);
    /* Now shrink meminfo on disk to 32 MB WITHOUT resetting path: cached 64 MB limit stays (keeps 5 files). */
    f = fopen(mf, "w"); assert(f); fprintf(f, "MemTotal:       29696 kB\n"); fclose(f);
    media_cover_tick(0, NULL, 0, NULL);
    check(file_exists(cdir, "1000000000000000"), "cached 64 MB meminfo limit retains 5 files");
    /* Resetting path forces re-read -> 32 MB limit (4) evicts oldest 1 file. */
    media_cover_set_meminfo_path(mf);
    media_cover_tick(0, NULL, 0, NULL);
    check(!file_exists(cdir, "1000000000000000"), "meminfo re-read after path reset evicts to 4");
    for (int i = 0; i < 5; i++) {
        char p[512];
        snprintf(p, sizeof(p), "%s/100000000000000%d.png", cdir, i);
        unlink(p);
    }
    unlink(mf);
    rmdir(cmem);

    g_stub_dev = NULL;
    g_stub_url = NULL;

    for (int i = 0; i < 6; i++) {
        char p[512];
        snprintf(p, sizeof(p), "%s/%s.png", cdir, hashes[i]);
        unlink(p);
    }
    rmdir(cdir);

    printf("test_media_cover: %d/%d checks passed\n", g_pass, g_pass);
    return 0;
}
