#ifndef TLS_CLIENT_H
#define TLS_CLIENT_H

#include <stddef.h>
#include <sys/types.h>

/* Outbound TCP connection, plain or TLS (BearSSL), with one API for both.
 *
 * Not thread safe: the trust anchors are loaded once into a process-wide cache without a
 * lock (hub_fetch is single threaded). hub_daemon builds it with -DNET_NO_TLS: plain TCP only,
 * TLS goes through hub_fetch, so BearSSL is on flash once (libbearssl.so.0). */

#define TLS_DEFAULT_CA_BUNDLE "/data/harmony/cacert.pem"

enum {
    NET_TLS_VERIFY = 0,   /* chain to a CA in the bundle + host name (or IPv4 address) check */
    NET_TLS_PIN = 1,      /* the server key must match the pin (empty pin: any key, reported) */
    NET_TLS_INSECURE = 2  /* encryption only, any certificate */
};

/* SHA-256 of the server public key, as 64 hex characters */
#define NET_PIN_HEX_LEN 64

typedef struct net_conn net_conn;

/* Why a TLS handshake failed, for a program (the messages in err are for a person) */
#define NET_ERR_TLS "tls"                    /* anything not below */
#define NET_ERR_NOT_TLS "not_tls"            /* the server ended the handshake or never answered it:
                                              * most often a port without TLS */
#define NET_ERR_TLS_VERSION "tls_version"
#define NET_ERR_CERT_UNTRUSTED "cert_untrusted"
#define NET_ERR_CERT_EXPIRED "cert_expired"  /* or not yet valid */
#define NET_ERR_CERT_NAME "cert_name"        /* it names another host */
#define NET_ERR_CLOCK "clock"                /* the certificate's dates cannot be checked yet */
#define NET_ERR_CA_FILE "ca_file"            /* no certificate in the CA file */

typedef struct {
    int tls;                 /* 0 = plain TCP */
    int verify;              /* NET_TLS_* (TLS only) */
    const char *pin;         /* NET_TLS_PIN: expected key hash (hex), NULL or "" = accept any */
    const char *ca_bundle;   /* NET_TLS_VERIFY: PEM file, NULL = TLS_DEFAULT_CA_BUNDLE */
    int timeout_ms;          /* connect timeout, then the timeout of each read and write */
    const char **code;       /* may be NULL: receives a NET_ERR_* name when TLS fails */
    const char *connect_addrs; /* NULL: resolve host. Else numeric addresses, comma separated,
                                * tried in order without a lookup (the caller resolved and
                                * checked them); host still names the server: SNI, certificate */
} net_conn_opts;

/* Connects (and completes the TLS handshake). NULL on failure with a message in err.
 * pin_out (NET_PIN_HEX_LEN + 1 bytes, may be NULL) receives the server key hash on TLS. */
net_conn *net_conn_open(const char *host, int port, const net_conn_opts *opts,
                        char *pin_out, char *err, size_t err_sz);
/* TLS over fd, a TCP connection made by the caller; host names the server. As net_conn_open(),
 * which uses it (opts->connect_addrs is not used). fd is closed on failure and by net_conn_close(). */
net_conn *net_conn_start_tls(int fd, const char *host, const net_conn_opts *opts,
                             char *pin_out, char *err, size_t err_sz);
/* Carries the bytes of fd, a stream socket, over the TLS connection c and back, until either side
 * ends. What came from fd before its end is still sent. */
void net_conn_relay(net_conn *c, int fd);
/* Writes everything (and flushes TLS). 0 or -1. */
int net_conn_write(net_conn *c, const void *buf, size_t len);
/* Up to len bytes: > 0, 0 at the end of the stream, -1 on error or timeout. */
ssize_t net_conn_read(net_conn *c, void *buf, size_t len);
/* Plain TCP: waits up to ms for the peer to send something or close. 1 when it did (a read then
 * returns at once), 0 after ms, -1 on a TLS connection or an error. */
int net_conn_wait_readable(net_conn *c, int ms);
void net_conn_close(net_conn *c);
/* Message of the last error on c (TLS alert, timeout ...). */
const char *net_conn_error(const net_conn *c);

#endif
