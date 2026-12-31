/* Outbound TCP and TLS connections (BearSSL). See tls_client.h.
 * Built with -DNET_NO_TLS (hub_daemon): plain TCP only, without BearSSL; a TLS connection
 * fails with an error, and the caller runs hub_fetch for it instead. */
#include "tls_client.h"

#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <arpa/inet.h>
#include <time.h>
#include <unistd.h>

#ifndef NET_NO_TLS
#include "bearssl.h"
#endif

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

#ifndef NET_NO_TLS
/* ---- Trust anchors (PEM bundle, loaded once per path) ---- */

typedef struct {
    unsigned char *buf;
    size_t len, cap;
    int oom;
} bvec;

static void bvec_append(void *ctx, const void *data, size_t len)
{
    bvec *v = ctx;
    if (v->oom) return;
    if (v->len + len > v->cap) {
        size_t cap = v->cap ? v->cap * 2 : 1024;
        while (cap < v->len + len) cap *= 2;
        unsigned char *n = realloc(v->buf, cap);
        if (!n) { v->oom = 1; return; }
        v->buf = n;
        v->cap = cap;
    }
    memcpy(v->buf + v->len, data, len);
    v->len += len;
}

static unsigned char *dup_bytes(const unsigned char *p, size_t n)
{
    unsigned char *d = malloc(n ? n : 1);
    if (d && n) memcpy(d, p, n);
    return d;
}

/* ---- What a later run can use again: files in a private folder in RAM ----
 * hub_fetch runs once per request, so the parsed CA bundle and the TLS sessions are kept between
 * runs here. Everything works without them: a file that is missing or does not fit is ignored. */

#define CACHE_DIR "/tmp/hub_tls"
#define CACHE_FILE_MAX 65536

/* 0 with the path of a cache file; -1 when the folder is not ours alone (TLS secrets are in it) */
static int cache_path(char *out, size_t cap, const char *name)
{
    const char *dir = getenv("HUB_TLS_CACHE_DIR"); /* the tests' own folder */
    if (!dir || !dir[0]) dir = CACHE_DIR;
    struct stat st;
    mkdir(dir, 0700);
    if (lstat(dir, &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != geteuid() || (st.st_mode & 077)) return -1;
    return (size_t)snprintf(out, cap, "%s/%s", dir, name) < cap ? 0 : -1;
}

/* The whole file (the caller frees it), or NULL */
static unsigned char *cache_read(const char *name, size_t *len)
{
    char path[256];
    if (cache_path(path, sizeof path, name) != 0) return NULL;
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    unsigned char *buf = malloc(CACHE_FILE_MAX);
    *len = buf ? fread(buf, 1, CACHE_FILE_MAX, f) : 0;
    fclose(f);
    return buf;
}

/* In one step (rename): another hub_fetch may read the file now */
static void cache_write(const char *name, const void *data, size_t len)
{
    char path[256], tmp[280];
    if (len > CACHE_FILE_MAX || cache_path(path, sizeof path, name) != 0) return;
    snprintf(tmp, sizeof tmp, "%s.%ld", path, (long)getpid());
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) return;
    int ok = write(fd, data, len) == (ssize_t)len;
    if (close(fd) != 0 || !ok || rename(tmp, path) != 0) unlink(tmp);
}

static void cache_drop(const char *name)
{
    char path[256];
    if (cache_path(path, sizeof path, name) == 0) unlink(path);
}

static br_x509_trust_anchor *g_tas;
static size_t g_ta_count;
static char g_ta_path[256];
static int g_ta_loaded;

static void free_anchor(br_x509_trust_anchor *ta)
{
    free(ta->dn.data);
    if (ta->pkey.key_type == BR_KEYTYPE_RSA) {
        free(ta->pkey.key.rsa.n);
        free(ta->pkey.key.rsa.e);
    } else {
        free(ta->pkey.key.ec.q);
    }
}

static void add_anchor(const unsigned char *der, size_t len, br_x509_trust_anchor **tas,
                       size_t *count, size_t *cap)
{
    br_x509_decoder_context dc;
    bvec dn = {0};
    br_x509_decoder_init(&dc, bvec_append, &dn);
    br_x509_decoder_push(&dc, der, len);
    const br_x509_pkey *pk = br_x509_decoder_get_pkey(&dc);
    if (!pk || dn.oom || br_x509_decoder_last_error(&dc) != 0) {
        free(dn.buf);
        return;
    }
    br_x509_trust_anchor ta;
    memset(&ta, 0, sizeof ta);
    ta.dn.data = dn.buf;
    ta.dn.len = dn.len;
    ta.flags = br_x509_decoder_isCA(&dc) ? BR_X509_TA_CA : 0;
    ta.pkey.key_type = pk->key_type;
    if (pk->key_type == BR_KEYTYPE_RSA) {
        ta.pkey.key.rsa.n = dup_bytes(pk->key.rsa.n, pk->key.rsa.nlen);
        ta.pkey.key.rsa.nlen = pk->key.rsa.nlen;
        ta.pkey.key.rsa.e = dup_bytes(pk->key.rsa.e, pk->key.rsa.elen);
        ta.pkey.key.rsa.elen = pk->key.rsa.elen;
        if (!ta.pkey.key.rsa.n || !ta.pkey.key.rsa.e) { free_anchor(&ta); return; }
    } else if (pk->key_type == BR_KEYTYPE_EC) {
        ta.pkey.key.ec.curve = pk->key.ec.curve;
        ta.pkey.key.ec.q = dup_bytes(pk->key.ec.q, pk->key.ec.qlen);
        ta.pkey.key.ec.qlen = pk->key.ec.qlen;
        if (!ta.pkey.key.ec.q) { free_anchor(&ta); return; }
    } else {
        free(dn.buf);
        return;
    }
    if (*count == *cap) {
        size_t ncap = *cap ? *cap * 2 : 64;
        br_x509_trust_anchor *n = realloc(*tas, ncap * sizeof *n);
        if (!n) { free_anchor(&ta); return; }
        *tas = n;
        *cap = ncap;
    }
    (*tas)[(*count)++] = ta;
}

/* The parsed bundle, file "ca": parsing the PEM takes 0.3 s on the Hub. CA_MAGIC, the SHA-256 of the
 * PEM file, then for each anchor: flags, key type, curve, the lengths of the name and of the two
 * key parts (RSA n and e; EC q and nothing) in 2 bytes each, and these three. */
#define CA_MAGIC "HNGCA01"
#define CA_HEAD (sizeof CA_MAGIC + 32)

static void ca_cache_save(const unsigned char *hash, const br_x509_trust_anchor *tas, size_t count)
{
    bvec v = {0};
    bvec_append(&v, CA_MAGIC, sizeof CA_MAGIC);
    bvec_append(&v, hash, 32);
    for (size_t i = 0; i < count; i++) {
        const br_x509_trust_anchor *t = &tas[i];
        int rsa = t->pkey.key_type == BR_KEYTYPE_RSA;
        const unsigned char *part[3] = { t->dn.data, rsa ? t->pkey.key.rsa.n : t->pkey.key.ec.q, t->pkey.key.rsa.e };
        size_t len[3] = { t->dn.len, rsa ? t->pkey.key.rsa.nlen : t->pkey.key.ec.qlen, rsa ? t->pkey.key.rsa.elen : 0 };
        unsigned char h[9] = { (unsigned char)t->flags, t->pkey.key_type, rsa ? 0 : (unsigned char)t->pkey.key.ec.curve };
        for (int k = 0; k < 3; k++) {
            if (len[k] > 0xffff) { free(v.buf); return; }
            h[3 + 2 * k] = (unsigned char)(len[k] >> 8);
            h[4 + 2 * k] = (unsigned char)len[k];
        }
        bvec_append(&v, h, sizeof h);
        for (int k = 0; k < 3; k++) if (len[k]) bvec_append(&v, part[k], len[k]);
    }
    if (!v.oom) cache_write("ca", v.buf, v.len);
    free(v.buf);
}

/* The anchors of the PEM file with this hash; 0 when they are not kept */
static size_t ca_cache_load(const unsigned char *hash, br_x509_trust_anchor **out)
{
    size_t len = 0, count = 0, cap = 0;
    unsigned char *buf = cache_read("ca", &len);
    br_x509_trust_anchor *tas = NULL;
    int bad = !buf || len < CA_HEAD || memcmp(buf, CA_MAGIC, sizeof CA_MAGIC) != 0 ||
              memcmp(buf + sizeof CA_MAGIC, hash, 32) != 0;
    for (size_t off = CA_HEAD; !bad && off < len; ) {
        const unsigned char *h = buf + off;
        if (len - off < 9) { bad = 1; break; }
        size_t n[3];
        for (int k = 0; k < 3; k++) n[k] = (size_t)h[3 + 2 * k] << 8 | h[4 + 2 * k];
        off += 9;
        if (n[0] + n[1] + n[2] > len - off || (h[1] != BR_KEYTYPE_RSA && h[1] != BR_KEYTYPE_EC)) { bad = 1; break; }
        if (count == cap) {
            cap = cap ? cap * 2 : 64;
            br_x509_trust_anchor *more = realloc(tas, cap * sizeof *more);
            if (!more) { bad = 1; break; }
            tas = more;
        }
        br_x509_trust_anchor *t = &tas[count];
        memset(t, 0, sizeof *t);
        t->flags = h[0];
        t->pkey.key_type = h[1];
        t->dn.data = dup_bytes(buf + off, n[0]);
        t->dn.len = n[0];
        unsigned char *a = dup_bytes(buf + off + n[0], n[1]);
        if (h[1] == BR_KEYTYPE_RSA) {
            t->pkey.key.rsa.n = a;
            t->pkey.key.rsa.nlen = n[1];
            t->pkey.key.rsa.e = dup_bytes(buf + off + n[0] + n[1], n[2]);
            t->pkey.key.rsa.elen = n[2];
        } else {
            t->pkey.key.ec.curve = h[2];
            t->pkey.key.ec.q = a;
            t->pkey.key.ec.qlen = n[1];
        }
        off += n[0] + n[1] + n[2];
        count++;
        if (!t->dn.data || !a || (h[1] == BR_KEYTYPE_RSA && !t->pkey.key.rsa.e)) bad = 1;
    }
    free(buf);
    if (bad) {
        while (count > 0) free_anchor(&tas[--count]);
        free(tas);
        return 0;
    }
    *out = tas;
    return count;
}

static int load_anchors(const char *path)
{
    if (!path) path = TLS_DEFAULT_CA_BUNDLE;
    if (g_ta_loaded && strcmp(path, g_ta_path) == 0) return 0;

    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    br_x509_trust_anchor *tas = NULL;
    size_t count = 0, cap = 0;
    unsigned char hash[32];
    br_sha256_context hc;
    br_sha256_init(&hc);
    unsigned char buf[2048];
    for (size_t n; (n = fread(buf, 1, sizeof buf, f)) > 0; ) br_sha256_update(&hc, buf, n);
    br_sha256_out(&hc, hash);
    count = ca_cache_load(hash, &tas);
    int cached = count > 0;
    rewind(f);
    br_pem_decoder_context pc;
    br_pem_decoder_init(&pc);
    bvec der = {0};
    int in_cert = 0, bad = 0, done = cached;
    while (!bad && !done) {
        size_t n = fread(buf, 1, sizeof buf, f);
        const unsigned char *p = buf;
        if (n == 0) {
            /* a last line without a newline still ends the object */
            buf[0] = '\n';
            n = 1;
            done = 1;
        }
        /* BearSSL's PEM decoder fails on CR: a bundle copied from a Windows checkout has CRLF */
        size_t k = 0;
        for (size_t j = 0; j < n; j++) {
            if (buf[j] != '\r') buf[k++] = buf[j];
        }
        n = k;
        while (n > 0 && !bad) {
            size_t used = br_pem_decoder_push(&pc, p, n);
            p += used;
            n -= used;
            switch (br_pem_decoder_event(&pc)) {
            case BR_PEM_BEGIN_OBJ: {
                const char *name = br_pem_decoder_name(&pc);
                in_cert = strcmp(name, "CERTIFICATE") == 0 || strcmp(name, "X509 CERTIFICATE") == 0;
                der.len = 0;
                br_pem_decoder_setdest(&pc, in_cert ? bvec_append : NULL, &der);
                break;
            }
            case BR_PEM_END_OBJ:
                if (in_cert && !der.oom) add_anchor(der.buf, der.len, &tas, &count, &cap);
                in_cert = 0;
                break;
            case BR_PEM_ERROR:
                bad = 1;
                break;
            default:
                break;
            }
        }
    }
    fclose(f);
    free(der.buf);
    if (count == 0) {
        free(tas);
        return -1;
    }
    if (!cached) ca_cache_save(hash, tas, count);
    for (size_t i = 0; i < g_ta_count; i++) free_anchor(&g_tas[i]);
    free(g_tas);
    g_tas = tas;
    g_ta_count = count;
    snprintf(g_ta_path, sizeof g_ta_path, "%s", path);
    g_ta_loaded = 1;
    return 0;
}

/* ---- An IPv4 address in a certificate ---- */

/* The next DER element of *p: its tag and value, and *p behind it. 0 at the end or when it does
 * not fit. */
static int der_next(const unsigned char **p, const unsigned char *end, int *tag,
                    const unsigned char **val, size_t *len)
{
    const unsigned char *q = *p;
    if (end - q < 2) return 0;
    *tag = *q++;
    size_t n = *q++;
    if (n & 0x80) {
        int k = n & 0x7f;
        if (k < 1 || k > 3 || end - q < k) return 0;
        for (n = 0; k > 0; k--) n = n << 8 | *q++;
    }
    if (n > (size_t)(end - q)) return 0;
    *val = q;
    *len = n;
    *p = q + n;
    return 1;
}

/* Whether the subject alternative names of a certificate hold the address ip, as an iPAddress or
 * (some home certificates) as text in a dNSName. BearSSL compares names only. */
static int cert_has_ipv4(const unsigned char *der, size_t der_len, const char *ip)
{
    static const unsigned char san_oid[] = { 0x55, 0x1d, 0x11 };
    struct in_addr want;
    if (!der || inet_pton(AF_INET, ip, &want) != 1) return 0;
    const unsigned char *p = der, *end = der + der_len, *v;
    size_t n;
    int tag;
    /* Certificate, TBSCertificate, then its [3] (extensions) and the list in it */
    for (int depth = 0; depth < 2; depth++) {
        if (!der_next(&p, end, &tag, &v, &n) || tag != 0x30) return 0;
        p = v;
        end = v + n;
    }
    do {
        if (!der_next(&p, end, &tag, &v, &n)) return 0;
    } while (tag != 0xa3);
    p = v;
    end = v + n;
    if (!der_next(&p, end, &tag, &v, &n) || tag != 0x30) return 0;
    p = v;
    end = v + n;
    while (der_next(&p, end, &tag, &v, &n)) {
        const unsigned char *e = v, *e_end = v + n;
        if (!der_next(&e, e_end, &tag, &v, &n) || tag != 0x06) return 0;
        if (n != sizeof san_oid || memcmp(v, san_oid, n) != 0) continue;
        do { /* over the optional "critical" */
            if (!der_next(&e, e_end, &tag, &v, &n)) return 0;
        } while (tag != 0x04);
        e = v;
        e_end = v + n;
        if (!der_next(&e, e_end, &tag, &v, &n) || tag != 0x30) return 0;
        e = v;
        e_end = v + n;
        while (der_next(&e, e_end, &tag, &v, &n)) {
            if (tag == 0x87 && n == 4 && memcmp(v, &want, 4) == 0) return 1;
            if (tag == 0x82 && n == strlen(ip) && memcmp(v, ip, n) == 0) return 1;
        }
        return 0;
    }
    return 0;
}

/* ---- Certificate check: CA chain, pinned key, or none ---- */

typedef struct {
    const br_x509_class *vtable;
    br_x509_minimal_context mini;
    br_x509_decoder_context dec;
    br_x509_pkey pkey;
    int mode;
    int first;
    int have_key;
    int pin_mismatch;
    const char *expect;
    const char *ca;     /* NET_TLS_VERIFY: the CA bundle */
    char pin_hex[NET_PIN_HEX_LEN + 1];
    /* NET_TLS_VERIFY of an IPv4 address: BearSSL checks the chain without a name, end_chain the
     * address against the first certificate (der) and its common name */
    const char *ip;
    bvec der;
    br_name_element cn;
    char cn_buf[64];
} cert_check;

static void set_validation_time(br_x509_minimal_context *mini);

#define CERT_MAX_DER 16384 /* a longer one is not searched for the address */

static void cc_start_chain(const br_x509_class **ctx, const char *server_name)
{
    cert_check *c = (cert_check *)(void *)ctx;
    c->first = 1;
    c->have_key = 0;
    c->pin_mismatch = 0;
    c->pin_hex[0] = '\0';
    if (c->mode != NET_TLS_VERIFY) return;
    /* read only now: a resumed session has no certificate. start_tls has read it already for a
     * connection that cannot resume, to name a missing bundle in its error */
    int have = load_anchors(c->ca) == 0;
    br_x509_minimal_init_full(&c->mini, g_tas, have ? g_ta_count : 0);
    set_validation_time(&c->mini);
    if (c->ip) {
        static const unsigned char cn_oid[] = { 3, 0x55, 0x04, 0x03 };
        c->cn.oid = cn_oid;
        c->cn.buf = c->cn_buf;
        c->cn.len = sizeof c->cn_buf;
        br_x509_minimal_set_name_elements(&c->mini, &c->cn, 1);
    }
    c->mini.vtable->start_chain(&c->mini.vtable, server_name);
}

static void cc_start_cert(const br_x509_class **ctx, uint32_t length)
{
    cert_check *c = (cert_check *)(void *)ctx;
    if (c->first) br_x509_decoder_init(&c->dec, NULL, NULL);
    if (c->mode == NET_TLS_VERIFY) c->mini.vtable->start_cert(&c->mini.vtable, length);
}

static void cc_append(const br_x509_class **ctx, const unsigned char *buf, size_t len)
{
    cert_check *c = (cert_check *)(void *)ctx;
    if (c->first) br_x509_decoder_push(&c->dec, buf, len);
    if (c->first && c->ip) {
        if (c->der.len + len > CERT_MAX_DER) c->der.oom = 1;
        bvec_append(&c->der, buf, len);
    }
    if (c->mode == NET_TLS_VERIFY) c->mini.vtable->append(&c->mini.vtable, buf, len);
}

static void key_hash_hex(const br_x509_pkey *pk, char *out)
{
    unsigned char h[32];
    br_sha256_context sc;
    br_sha256_init(&sc);
    if (pk->key_type == BR_KEYTYPE_RSA) {
        br_sha256_update(&sc, pk->key.rsa.n, pk->key.rsa.nlen);
        br_sha256_update(&sc, pk->key.rsa.e, pk->key.rsa.elen);
    } else {
        br_sha256_update(&sc, pk->key.ec.q, pk->key.ec.qlen);
    }
    br_sha256_out(&sc, h);
    for (int i = 0; i < 32; i++) sprintf(out + i * 2, "%02x", h[i]);
    out[NET_PIN_HEX_LEN] = '\0';
}

static void cc_end_cert(const br_x509_class **ctx)
{
    cert_check *c = (cert_check *)(void *)ctx;
    if (c->first) {
        const br_x509_pkey *pk = br_x509_decoder_get_pkey(&c->dec);
        if (pk && br_x509_decoder_last_error(&c->dec) == 0 &&
                (pk->key_type == BR_KEYTYPE_RSA || pk->key_type == BR_KEYTYPE_EC)) {
            /* the key points into dec, which is not reset before the next chain */
            c->pkey = *pk;
            c->have_key = 1;
            key_hash_hex(pk, c->pin_hex);
        }
        c->first = 0;
    }
    if (c->mode == NET_TLS_VERIFY) c->mini.vtable->end_cert(&c->mini.vtable);
}

static unsigned cc_end_chain(const br_x509_class **ctx)
{
    cert_check *c = (cert_check *)(void *)ctx;
    if (c->mode == NET_TLS_VERIFY) {
        unsigned e = c->mini.vtable->end_chain(&c->mini.vtable);
        if (e != 0 || !c->ip) return e;
        int named = c->cn.status == 1 && strcmp(c->cn_buf, c->ip) == 0;
        return named || (!c->der.oom && cert_has_ipv4(c->der.buf, c->der.len, c->ip)) ? 0 : BR_ERR_X509_BAD_SERVER_NAME;
    }
    if (!c->have_key) return BR_ERR_X509_NOT_TRUSTED;
    if (c->mode == NET_TLS_PIN && c->expect && c->expect[0] &&
            strcasecmp(c->expect, c->pin_hex) != 0) {
        c->pin_mismatch = 1;
        return BR_ERR_X509_NOT_TRUSTED;
    }
    return 0;
}

static const br_x509_pkey *cc_get_pkey(const br_x509_class *const *ctx, unsigned *usages)
{
    const cert_check *c = (const cert_check *)(const void *)ctx;
    if (c->mode == NET_TLS_VERIFY) return c->mini.vtable->get_pkey(&c->mini.vtable, usages);
    if (usages) *usages = BR_KEYTYPE_KEYX | BR_KEYTYPE_SIGN;
    return &c->pkey;
}

static const br_x509_class cert_check_vtable = {
    sizeof(cert_check),
    cc_start_chain,
    cc_start_cert,
    cc_append,
    cc_end_cert,
    cc_end_chain,
    cc_get_pkey
};
#endif /* NET_NO_TLS */

/* ---- Connection ---- */

struct net_conn {
    int fd;
    int tls;
    int eof;
    int timed_out;
#ifndef NET_NO_TLS
    br_ssl_client_context sc;
    cert_check xc;
    br_sslio_context io;
    unsigned char iobuf[BR_SSL_BUFSIZE_BIDI];
#endif
    int resumed;      /* TLS: no full handshake was needed */
    const char *code; /* NET_ERR_* of a failed handshake */
    char err[160];
};

static int sock_read(void *ctx, unsigned char *buf, size_t len)
{
    net_conn *c = ctx;
    for (;;) {
        ssize_t r = recv(c->fd, buf, len, 0);
        if (r > 0) return (int)r;
        if (r == 0) { c->eof = 1; return -1; }
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) c->timed_out = 1;
        return -1;
    }
}

static int sock_write(void *ctx, const unsigned char *buf, size_t len)
{
    net_conn *c = ctx;
    for (;;) {
        ssize_t w = send(c->fd, buf, len, MSG_NOSIGNAL);
        if (w > 0) return (int)w;
        if (w < 0 && errno == EINTR) continue;
        if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) c->timed_out = 1;
        return -1;
    }
}

#ifndef NET_NO_TLS
static int clock_is_set(void);

static void set_tls_error(net_conn *c)
{
    int e = br_ssl_engine_last_error(&c->sc.eng);
    const char *m = NULL;
    c->code = NET_ERR_TLS;
    if (c->xc.pin_mismatch) { m = "server key does not match the pinned key"; c->code = NET_ERR_CERT_UNTRUSTED; }
    else if (c->timed_out) { m = "timed out"; c->code = NET_ERR_NOT_TLS; }
    else switch (e) {
    case BR_ERR_X509_NOT_TRUSTED: m = "certificate not trusted (no CA in the bundle)"; c->code = NET_ERR_CERT_UNTRUSTED; break;
    case BR_ERR_X509_BAD_SERVER_NAME: m = "certificate does not match the host name"; c->code = NET_ERR_CERT_NAME; break;
    case BR_ERR_X509_EXPIRED:
        if (clock_is_set()) { m = "certificate expired or not yet valid"; c->code = NET_ERR_CERT_EXPIRED; }
        else { m = "the Hub's clock is not set yet, the certificate's dates cannot be checked"; c->code = NET_ERR_CLOCK; }
        break;
    case BR_ERR_X509_FORBIDDEN_KEY_USAGE: m = "certificate key usage forbids TLS"; break;
    case BR_ERR_BAD_VERSION:
    case BR_ERR_UNSUPPORTED_VERSION:
        /* no version yet: the first bytes that came are no TLS record */
        c->code = c->sc.eng.version_in ? NET_ERR_TLS_VERSION : NET_ERR_NOT_TLS;
        m = c->sc.eng.version_in ? "server needs an unsupported TLS version (TLS 1.2 is needed to check its certificate)"
                                 : "the server does not speak TLS on this port";
        break;
    case BR_ERR_BAD_CIPHER_SUITE: m = "no common cipher suite"; break;
    case BR_ERR_OK: /* run_handshake closed the engine after a failed read or write */
    case BR_ERR_IO: m = c->eof ? "connection closed by the server" : "network error"; c->code = NET_ERR_NOT_TLS; break;
    default: break;
    }
    if (m) {
        snprintf(c->err, sizeof c->err, "TLS: %s", m);
    } else if (e >= BR_ERR_RECV_FATAL_ALERT && e < BR_ERR_RECV_FATAL_ALERT + 256) {
        int alert = e - BR_ERR_RECV_FATAL_ALERT;
        if (alert == 70 /* protocol_version */) c->code = NET_ERR_TLS_VERSION;
        snprintf(c->err, sizeof c->err, "TLS: server sent alert %d", alert);
    } else if (e >= BR_ERR_SEND_FATAL_ALERT && e < BR_ERR_SEND_FATAL_ALERT + 256) {
        snprintf(c->err, sizeof c->err, "TLS: handshake refused (alert %d)", e - BR_ERR_SEND_FATAL_ALERT);
    } else {
        snprintf(c->err, sizeof c->err, "TLS error %d", e);
    }
}
#endif

/* Tries each address of res in turn; the connected socket, or -1 with err */
static int connect_any(const struct addrinfo *res, const char *host, int port, int timeout_ms,
                       char *err, size_t err_sz)
{
    int fd = -1;
    for (const struct addrinfo *ai = res; ai; ai = ai->ai_next) {
        fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0) continue;
        fcntl(fd, F_SETFD, FD_CLOEXEC);
        int fl = fcntl(fd, F_GETFL, 0);
        fcntl(fd, F_SETFL, fl | O_NONBLOCK);
        int rc = connect(fd, ai->ai_addr, ai->ai_addrlen);
        if (rc != 0 && errno == EINPROGRESS) {
            struct pollfd pfd = { fd, POLLOUT, 0 };
            int soerr = 0;
            socklen_t sl = sizeof soerr;
            rc = poll(&pfd, 1, timeout_ms);
            if (rc == 1 && getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &sl) == 0 && soerr == 0) {
                rc = 0;
            } else {
                if (rc == 0) snprintf(err, err_sz, "connection to %s:%d timed out", host, port);
                else if (soerr == ECONNREFUSED) snprintf(err, err_sz, "connection to %s:%d refused", host, port);
                rc = -1;
            }
        }
        if (rc == 0) {
            fcntl(fd, F_SETFL, fl);
            return fd;
        }
        close(fd);
        fd = -1;
    }
    return -1;
}

static void set_timeouts(int fd, int timeout_ms)
{
    struct timeval tv = { .tv_sec = timeout_ms / 1000, .tv_usec = (timeout_ms % 1000) * 1000 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
}

static int tcp_connect(const char *host, const char *addrs, int port, int timeout_ms, char *err, size_t err_sz)
{
    struct addrinfo hints, *res = NULL;
    char ps[8];
    memset(&hints, 0, sizeof hints);
    /* IPv4 only: IPv6 is off unless a plugin needs it, and where it is on, a network with broken
     * IPv6 must not stall an update. AF_UNSPEC also asked the resolver for AAAA records and
     * waited for them (a plugin manifest fetch took 10 s, 0.2 s by address) */
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    snprintf(ps, sizeof ps, "%d", port);
    int fd = -1;
    if (addrs && addrs[0]) {
        /* addresses the caller resolved and checked: numeric only, never a second lookup */
        char list[512];
        snprintf(list, sizeof list, "%s", addrs);
        hints.ai_flags = AI_NUMERICHOST;
        int parsed = 0;
        snprintf(err, err_sz, "cannot connect to %s:%d", host, port);
        for (char *save = NULL, *a = strtok_r(list, ",", &save); a && fd < 0; a = strtok_r(NULL, ",", &save)) {
            if (getaddrinfo(a, ps, &hints, &res) != 0 || !res) continue;
            parsed = 1;
            fd = connect_any(res, host, port, timeout_ms, err, err_sz);
            freeaddrinfo(res);
            res = NULL;
        }
        if (!parsed) snprintf(err, err_sz, "bad address for %s", host);
    } else {
        int gai = getaddrinfo(host, ps, &hints, &res);
        if (gai != 0 || !res) {
            snprintf(err, err_sz, "cannot resolve %s", host);
            return -1;
        }
        snprintf(err, err_sz, "cannot connect to %s:%d", host, port);
        fd = connect_any(res, host, port, timeout_ms, err, err_sz);
        freeaddrinfo(res);
    }
    if (fd < 0) return -1;
    err[0] = '\0'; /* a failed earlier address left its message: the connection is up */
    set_timeouts(fd, timeout_ms);
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    return fd;
}

#ifndef NET_NO_TLS
/* Days from 0000-01-01 (BearSSL's epoch) for a Gregorian date */
static uint32_t days_from_civil(int y, int m, int d)
{
    y -= m <= 2;
    int era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400);
    unsigned doy = (153 * (unsigned)(m + (m > 2 ? -3 : 9)) + 2) / 5 + (unsigned)d - 1;
    unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    /* days since 1970-01-01, then + 719528 (days from year 0 to 1970) */
    return (uint32_t)(era * 146097 + (int)doe - 719468 + 719528);
}

/* The first day the clock can show: before the build date it is not set yet (no SNTP answer) */
static uint32_t build_days(void)
{
#ifdef HUB_BUILD_DATE_UTC
    return days_from_civil(HUB_BUILD_DATE_UTC / 10000, (HUB_BUILD_DATE_UTC / 100) % 100, HUB_BUILD_DATE_UTC % 100);
#else
    return days_from_civil(2020, 1, 1);
#endif
}

static uint32_t clock_days(void)
{
    return (uint32_t)(time(NULL) / 86400) + 719528;
}

static int clock_is_set(void)
{
    return clock_days() >= build_days();
}

static void set_validation_time(br_x509_minimal_context *mini)
{
    /* a clock that is not set yet: the build date */
    if (clock_is_set()) br_x509_minimal_set_time(mini, clock_days(), (uint32_t)(time(NULL) % 86400));
    else br_x509_minimal_set_time(mini, build_days(), 0);
}

static int is_ip_literal(const char *host)
{
    struct in6_addr a6;
    struct in_addr a4;
    return inet_pton(AF_INET, host, &a4) == 1 || inet_pton(AF_INET6, host, &a6) == 1;
}

static void engine_setup(br_ssl_client_context *sc)
{
    static const uint16_t suites[] = {
        BR_TLS_ECDHE_ECDSA_WITH_AES_128_GCM_SHA256,
        BR_TLS_ECDHE_RSA_WITH_AES_128_GCM_SHA256,
        BR_TLS_ECDHE_ECDSA_WITH_CHACHA20_POLY1305_SHA256,
        BR_TLS_ECDHE_RSA_WITH_CHACHA20_POLY1305_SHA256,
        BR_TLS_ECDHE_ECDSA_WITH_AES_256_GCM_SHA384,
        BR_TLS_ECDHE_RSA_WITH_AES_256_GCM_SHA384,
        BR_TLS_ECDHE_ECDSA_WITH_AES_128_CBC_SHA256,
        BR_TLS_ECDHE_RSA_WITH_AES_128_CBC_SHA256,
        BR_TLS_ECDHE_ECDSA_WITH_AES_128_CBC_SHA,
        BR_TLS_ECDHE_RSA_WITH_AES_128_CBC_SHA,
        BR_TLS_ECDHE_RSA_WITH_AES_256_CBC_SHA,
        BR_TLS_RSA_WITH_AES_128_GCM_SHA256,
        BR_TLS_RSA_WITH_AES_256_GCM_SHA384,
        BR_TLS_RSA_WITH_AES_128_CBC_SHA256,
        BR_TLS_RSA_WITH_AES_128_CBC_SHA,
        BR_TLS_RSA_WITH_AES_256_CBC_SHA
    };
    br_ssl_client_zero(sc);
    /* TLS 1.0 and 1.1 only for old LAN devices (pin and insecure modes; verify mode raises the
     * minimum to 1.2 in net_conn_open) */
    br_ssl_engine_set_versions(&sc->eng, BR_TLS10, BR_TLS12);
    br_ssl_engine_set_suites(&sc->eng, suites, sizeof suites / sizeof suites[0]);
    br_ssl_client_set_default_rsapub(sc);
    br_ssl_engine_set_default_rsavrfy(&sc->eng);
    br_ssl_engine_set_default_ecdsa(&sc->eng);
    br_ssl_engine_set_hash(&sc->eng, br_md5_ID, &br_md5_vtable);
    br_ssl_engine_set_hash(&sc->eng, br_sha1_ID, &br_sha1_vtable);
    br_ssl_engine_set_hash(&sc->eng, br_sha224_ID, &br_sha224_vtable);
    br_ssl_engine_set_hash(&sc->eng, br_sha256_ID, &br_sha256_vtable);
    br_ssl_engine_set_hash(&sc->eng, br_sha384_ID, &br_sha384_vtable);
    br_ssl_engine_set_hash(&sc->eng, br_sha512_ID, &br_sha512_vtable);
    br_ssl_engine_set_prf10(&sc->eng, &br_tls10_prf);
    br_ssl_engine_set_prf_sha256(&sc->eng, &br_tls12_sha256_prf);
    br_ssl_engine_set_prf_sha384(&sc->eng, &br_tls12_sha384_prf);
    br_ssl_engine_set_default_aes_gcm(&sc->eng);
    br_ssl_engine_set_default_aes_cbc(&sc->eng);
    br_ssl_engine_set_default_chapol(&sc->eng);
}

/* Runs the engine until the handshake is done (application data can be sent). */
static int run_handshake(net_conn *c)
{
    br_ssl_engine_context *eng = &c->sc.eng;
    for (;;) {
        unsigned st = br_ssl_engine_current_state(eng);
        size_t len;
        if (st & BR_SSL_CLOSED) return -1;
        if (st & BR_SSL_SENDREC) {
            unsigned char *buf = br_ssl_engine_sendrec_buf(eng, &len);
            int w = sock_write(c, buf, len);
            if (w < 0) {
                br_ssl_engine_close(eng);
                return -1;
            }
            br_ssl_engine_sendrec_ack(eng, (size_t)w);
            continue;
        }
        if (st & BR_SSL_SENDAPP) return 0;
        if (st & BR_SSL_RECVREC) {
            unsigned char *buf = br_ssl_engine_recvrec_buf(eng, &len);
            int r = sock_read(c, buf, len);
            if (r < 0) {
                br_ssl_engine_close(eng);
                return -1;
            }
            br_ssl_engine_recvrec_ack(eng, (size_t)r);
            continue;
        }
        return -1;
    }
}
#endif /* NET_NO_TLS */

#ifndef NET_NO_TLS
/* ---- TLS sessions, kept for the next run ----
 * A server that still knows the session skips the certificate and the key exchange: about 12 ms
 * instead of 75 to 120 on the Hub. The certificate is not checked again then, so a session is used
 * for SESSION_MAX_S after its full handshake and no longer. */

#define SESSION_MAGIC "HNGSES1"
#define SESSION_MAX_S 3600
#define SESSION_SLOTS 16 /* files s0 to sf; two servers in one slot take turns */

typedef struct {
    char magic[8];
    int64_t made;                    /* CLOCK_MONOTONIC s: SNTP may still move the clock */
    unsigned char key[32];           /* SHA-256 of the mode, the port, the host and the CA bundle */
    char pin[NET_PIN_HEX_LEN + 1];   /* the server key the full handshake showed */
    br_ssl_session_parameters params;
} tls_session;

static int64_t mono_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec;
}

/* The slot and key for this server in s; 1 when it also holds a session to resume */
static int session_load(tls_session *s, char slot[4], const char *host, int port, const net_conn_opts *opts)
{
    char id[32];
    const char *ca = opts->verify != NET_TLS_VERIFY ? "" : opts->ca_bundle ? opts->ca_bundle : TLS_DEFAULT_CA_BUNDLE;
    br_sha256_context hc;
    snprintf(id, sizeof id, "%d %d ", opts->verify, port);
    br_sha256_init(&hc);
    br_sha256_update(&hc, id, strlen(id));
    br_sha256_update(&hc, host, strlen(host) + 1);
    br_sha256_update(&hc, ca, strlen(ca));
    memset(s, 0, sizeof *s);
    br_sha256_out(&hc, s->key);
    snprintf(slot, 4, "s%x", s->key[0] % SESSION_SLOTS);

    /* a key to be reported for the first time comes from a full handshake */
    if (opts->verify == NET_TLS_PIN && (!opts->pin || !opts->pin[0])) return 0;
    size_t len = 0;
    tls_session *f = (tls_session *)(void *)cache_read(slot, &len);
    int64_t age = f && len == sizeof *f ? mono_s() - f->made : -1;
    int ok = age >= 0 && age < SESSION_MAX_S && memcmp(f->magic, SESSION_MAGIC, sizeof f->magic) == 0 &&
             memcmp(f->key, s->key, sizeof f->key) == 0 && f->pin[NET_PIN_HEX_LEN] == '\0' &&
             f->params.session_id_len > 0 && f->params.session_id_len <= sizeof f->params.session_id &&
             (opts->verify != NET_TLS_PIN || strcasecmp(f->pin, opts->pin) == 0);
    if (ok) *s = *f;
    free(f);
    return ok;
}

/* The TLS part of a connection: c->fd is connected. NULL (c is gone) with err on failure.
 * resume: a session to try, or NULL. */
static net_conn *start_tls(net_conn *c, const char *host, const net_conn_opts *opts, const tls_session *resume,
                           char *pin_out, char *err, size_t err_sz)
{
    int mode = opts->verify;
    if (opts->code) *opts->code = NET_ERR_TLS;
    if (mode == NET_TLS_VERIFY && !resume && load_anchors(opts->ca_bundle) != 0) {
        if (opts->code) *opts->code = NET_ERR_CA_FILE;
        snprintf(err, err_sz, "TLS: cannot read the CA bundle %s",
                 opts->ca_bundle ? opts->ca_bundle : TLS_DEFAULT_CA_BUNDLE);
        net_conn_close(c);
        return NULL;
    }
    c->tls = 1;
    engine_setup(&c->sc);
    c->xc.vtable = &cert_check_vtable;
    c->xc.mode = mode;
    c->xc.expect = opts->pin;
    c->xc.ca = opts->ca_bundle;
    if (mode == NET_TLS_VERIFY) {
        /* a checked certificate means a current server: no TLS 1.0 / 1.1 (pin and insecure
         * modes are for old LAN devices) */
        br_ssl_engine_set_versions(&c->sc.eng, BR_TLS12, BR_TLS12);
        struct in_addr a4;
        if (inet_pton(AF_INET, host, &a4) == 1) c->xc.ip = host;
    }
    br_ssl_engine_set_x509(&c->sc.eng, &c->xc.vtable);
    br_ssl_engine_set_buffer(&c->sc.eng, c->iobuf, sizeof c->iobuf, 1);
    /* No SNI for an IP address: cert_check compares an IPv4 address itself. Any other host is
     * always passed in verify mode: without a name BearSSL skips the name check. */
    const char *sni = c->xc.ip || (mode != NET_TLS_VERIFY && is_ip_literal(host)) ? NULL : host;
    if (resume) br_ssl_engine_set_session_parameters(&c->sc.eng, &resume->params);
    if (!br_ssl_client_reset(&c->sc, sni, resume != NULL)) {
        snprintf(err, err_sz, "TLS: engine reset failed");
        net_conn_close(c);
        return NULL;
    }
    br_sslio_init(&c->io, &c->sc.eng, sock_read, c, sock_write, c);
    int hs = run_handshake(c);
    free(c->xc.der.buf);
    memset(&c->xc.der, 0, sizeof c->xc.der);
    /* no certificate came: the session was resumed, with the key of its full handshake */
    if (hs == 0 && resume && !c->xc.pin_hex[0]) {
        c->resumed = 1;
        snprintf(c->xc.pin_hex, sizeof c->xc.pin_hex, "%s", resume->pin);
    }
    if (pin_out && c->xc.pin_hex[0]) snprintf(pin_out, NET_PIN_HEX_LEN + 1, "%s", c->xc.pin_hex);
    if (hs != 0) {
        set_tls_error(c);
        if (opts->code) *opts->code = c->code;
        snprintf(err, err_sz, "%s", c->err);
        net_conn_close(c);
        return NULL;
    }
    return c;
}

net_conn *net_conn_start_tls(int fd, const char *host, const net_conn_opts *opts,
                             char *pin_out, char *err, size_t err_sz)
{
    if (pin_out) pin_out[0] = '\0';
    net_conn *c = calloc(1, sizeof *c);
    if (!c) {
        snprintf(err, err_sz, "out of memory");
        close(fd);
        return NULL;
    }
    c->fd = fd;
    set_timeouts(fd, opts->timeout_ms > 0 ? opts->timeout_ms : 5000);
    return start_tls(c, host, opts, NULL, pin_out, err, err_sz);
}

/* A short read or write of a non-blocking socket: more than 0, 0 to try again later, -1 the end */
static ssize_t io_result(ssize_t n)
{
    if (n > 0) return n;
    return n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) ? 0 : -1;
}

void net_conn_relay(net_conn *c, int fd)
{
    br_ssl_engine_context *eng = &c->sc.eng;
    int closing = 0; /* fd ended: the last records and close_notify go out, nothing comes in */
    fcntl(c->fd, F_SETFL, fcntl(c->fd, F_GETFL, 0) | O_NONBLOCK);
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
    for (;;) {
        unsigned st = br_ssl_engine_current_state(eng);
        if (st & BR_SSL_CLOSED) return;
        if (closing && !(st & BR_SSL_SENDREC)) return;
        struct pollfd p[2] = { { .fd = c->fd }, { .fd = fd } };
        if (st & BR_SSL_SENDREC) p[0].events |= POLLOUT;
        if (!closing) {
            if (st & BR_SSL_RECVREC) p[0].events |= POLLIN;
            if (st & BR_SSL_SENDAPP) p[1].events |= POLLIN;
            if (st & BR_SSL_RECVAPP) p[1].events |= POLLOUT;
        }
        /* a side with nothing to do is left out: poll() reports its end at once, again and again */
        for (int i = 0; i < 2; i++) if (!p[i].events) p[i].fd = -1;
        int n = poll(p, 2, closing ? 2000 : -1);
        if (n == 0) return; /* closing, and the server takes nothing */
        if (n < 0) {
            if (errno == EINTR) continue;
            return;
        }
        size_t len;
        ssize_t k;
        /* one step each time round: every one changes what the engine can do next */
        if (p[0].revents && (st & BR_SSL_SENDREC)) {
            unsigned char *b = br_ssl_engine_sendrec_buf(eng, &len);
            if ((k = io_result(send(c->fd, b, len, MSG_NOSIGNAL))) < 0) return;
            if (k > 0) {
                br_ssl_engine_sendrec_ack(eng, (size_t)k);
                continue;
            }
        }
        if (p[1].revents && (st & BR_SSL_RECVAPP)) {
            unsigned char *b = br_ssl_engine_recvapp_buf(eng, &len);
            k = io_result(send(fd, b, len, MSG_NOSIGNAL));
            if (k != 0) {
                /* fd ended: its last bytes may still wait to be read below, these go nowhere */
                br_ssl_engine_recvapp_ack(eng, k > 0 ? (size_t)k : len);
                continue;
            }
        }
        if (p[1].revents && !closing && (st & BR_SSL_SENDAPP)) {
            unsigned char *b = br_ssl_engine_sendapp_buf(eng, &len);
            k = io_result(recv(fd, b, len, 0));
            if (k > 0) {
                br_ssl_engine_sendapp_ack(eng, (size_t)k);
                br_ssl_engine_flush(eng, 0);
                continue;
            }
            if (k < 0) {
                closing = 1;
                br_ssl_engine_close(eng);
                continue;
            }
        }
        if (p[0].revents && !closing && (st & BR_SSL_RECVREC)) {
            unsigned char *b = br_ssl_engine_recvrec_buf(eng, &len);
            if ((k = io_result(recv(c->fd, b, len, 0))) < 0) return;
            if (k > 0) br_ssl_engine_recvrec_ack(eng, (size_t)k);
        }
    }
}
#endif /* NET_NO_TLS */

net_conn *net_conn_open(const char *host, int port, const net_conn_opts *opts,
                        char *pin_out, char *err, size_t err_sz)
{
    if (pin_out) pin_out[0] = '\0';
    if (!host || !host[0] || port <= 0 || port > 65535) {
        snprintf(err, err_sz, "bad host or port");
        return NULL;
    }
    int timeout_ms = opts && opts->timeout_ms > 0 ? opts->timeout_ms : 5000;
    int tls = opts && opts->tls;
#ifdef NET_NO_TLS
    if (tls) {
        snprintf(err, err_sz, "TLS is not built into this program (hub_fetch has it)");
        return NULL;
    }
#endif
    net_conn *c = calloc(1, sizeof *c);
    if (!c) {
        snprintf(err, err_sz, "out of memory");
        return NULL;
    }
    c->fd = tcp_connect(host, opts ? opts->connect_addrs : NULL, port, timeout_ms, err, err_sz);
    if (c->fd < 0) {
        free(c);
        return NULL;
    }
#ifndef NET_NO_TLS
    if (tls) {
        tls_session ses;
        char slot[4];
        int have = session_load(&ses, slot, host, port, opts);
        c = start_tls(c, host, opts, have ? &ses : NULL, pin_out, err, err_sz);
        if (!c && have) {
            /* a server may choke on an old session instead of refusing it. Nothing was sent yet:
             * once more without it (net_conn_open finds none now) */
            cache_drop(slot);
            return net_conn_open(host, port, opts, pin_out, err, err_sz);
        }
        if (c && !c->resumed) {
            br_ssl_engine_get_session_parameters(&c->sc.eng, &ses.params);
            memcpy(ses.magic, SESSION_MAGIC, sizeof ses.magic);
            memcpy(ses.pin, c->xc.pin_hex, sizeof ses.pin);
            ses.made = mono_s();
            if (ses.params.session_id_len > 0) cache_write(slot, &ses, sizeof ses);
        }
        memset(&ses, 0, sizeof ses);
    }
#endif
    return c;
}

int net_conn_write(net_conn *c, const void *buf, size_t len)
{
    if (!c->tls) {
        const unsigned char *p = buf;
        while (len > 0) {
            int w = sock_write(c, p, len);
            if (w < 0) {
                snprintf(c->err, sizeof c->err, c->timed_out ? "write timed out" : "write failed");
                return -1;
            }
            p += w;
            len -= (size_t)w;
        }
        return 0;
    }
#ifndef NET_NO_TLS
    if (br_sslio_write_all(&c->io, buf, len) != 0 || br_sslio_flush(&c->io) != 0) {
        set_tls_error(c);
        return -1;
    }
#endif
    return 0;
}

ssize_t net_conn_read(net_conn *c, void *buf, size_t len)
{
    if (!c->tls) {
        int r = sock_read(c, buf, len);
        if (r < 0) {
            if (c->eof) return 0;
            snprintf(c->err, sizeof c->err, c->timed_out ? "read timed out" : "read failed");
            return -1;
        }
        return r;
    }
#ifdef NET_NO_TLS
    return -1;
#else
    int r = br_sslio_read(&c->io, buf, len);
    if (r > 0) return r;
    int e = br_ssl_engine_last_error(&c->sc.eng);
    /* close_notify, or a server that just closed the socket (common with Connection: close;
     * the HTTP layer checks Content-Length) */
    if (e == BR_ERR_OK || (e == BR_ERR_IO && c->eof)) return 0;
    set_tls_error(c);
    return -1;
#endif
}

int net_conn_wait_readable(net_conn *c, int ms)
{
    if (c->tls || c->fd < 0) return -1;
    struct pollfd pfd = { .fd = c->fd, .events = POLLIN };
    for (;;) {
        int r = poll(&pfd, 1, ms);
        if (r > 0) return 1;
        if (r == 0) return 0;
        if (errno != EINTR) return -1;
        /* a signal: wait again (the full time: a signal is rare, and the wait is short) */
    }
}

void net_conn_close(net_conn *c)
{
    if (!c) return;
#ifndef NET_NO_TLS
    if (c->tls && !(br_ssl_engine_current_state(&c->sc.eng) & BR_SSL_CLOSED)) {
        /* close_notify, if it fits: many servers forget a session that ends without it */
        size_t len;
        br_ssl_engine_close(&c->sc.eng);
        unsigned char *b = br_ssl_engine_sendrec_buf(&c->sc.eng, &len);
        if (b) (void)!send(c->fd, b, len, MSG_NOSIGNAL | MSG_DONTWAIT);
    }
#endif
    if (c->fd >= 0) close(c->fd);
    free(c);
}

const char *net_conn_error(const net_conn *c)
{
    return c->err[0] ? c->err : "error";
}
