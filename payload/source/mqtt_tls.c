/* TLS for the MQTT connection, through hub_fetch --tunnel. See mqtt_tls.h. */
#include "mqtt_tls.h"

#include "cJSON.h"
#include "http_util.h"
#include "tls_client.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define CA_FILE "/tmp/harmony_mqtt_ca.pem"
/* longer than hub_fetch gives the handshake (TUNNEL_HANDSHAKE_S) */
#define TUNNEL_WAIT_MS 25000

static long long now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* Starts argv with tcp on its fd 0 and pipe_fd on its fd 1. It is left to init (a second fork), as
 * nobody here waits for it: it runs as long as the connection. */
static int spawn_tunnel(char *const argv[], int tcp, int pipe_fd) {
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        /* only async-signal-safe calls until exec: the daemon has other threads */
        pid_t child = fork();
        if (child != 0) _exit(child < 0 ? 1 : 0);
        int in = fcntl(tcp, F_DUPFD, 3), out = fcntl(pipe_fd, F_DUPFD, 3), nul = open("/dev/null", O_WRONLY);
        if (in < 0 || out < 0 || dup2(in, 0) < 0 || dup2(out, 1) < 0) _exit(127);
        if (nul >= 0) dup2(nul, 2);
        for (int fd = 3; fd < 1024; fd++) close(fd);
        execv(argv[0], argv);
        _exit(127);
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
    return WIFEXITED(status) && WEXITSTATUS(status) == 0 ? 0 : -1;
}

/* The tunnel's first line, without its end; -1 when it ended or took too long before that */
static int read_line(int fd, char *line, size_t size) {
    long long end = now_ms() + TUNNEL_WAIT_MS;
    size_t n = 0;
    while (n < size - 1) {
        long long left = end - now_ms();
        struct pollfd p = { .fd = fd, .events = POLLIN };
        int r = left > 0 ? poll(&p, 1, (int)left) : 0;
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0 || recv(fd, line + n, 1, 0) != 1) return -1;
        if (line[n] == '\n') {
            line[n] = '\0';
            return 0;
        }
        n++;
    }
    return -1;
}

/* mqtt_secure_fn with the certificate check that opt (and arg) give hub_fetch */
static int tunnel(int sock, const char *host, char *opt, char *arg, char *code, size_t code_sz, char *err,
                  size_t err_sz) {
    char *argv[] = { (char *)hub_fetch_path(), "--tunnel", opt, arg ? arg : (char *)host, arg ? (char *)host : NULL, NULL };
    int sv[2] = { -1, -1 };
    int started = hub_fetch_available() && socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) == 0 &&
                  spawn_tunnel(argv, sock, sv[1]) == 0;
    close(sock);
    if (sv[1] >= 0) close(sv[1]);
    char line[MQTT_ERR_TEXT_LEN] = "";
    if (!started) {
        snprintf(err, err_sz, "TLS needs hub_fetch and libbearssl.so.0 (update the Hub software)");
    } else if (read_line(sv[0], line, sizeof(line)) != 0) {
        snprintf(err, err_sz, "TLS: the handshake did not finish");
    } else if (strcmp(line, "ok") == 0) {
        return sv[0];
    } else {
        size_t len = strcspn(line, " ");
        snprintf(code, code_sz, "%.*s", (int)len, line);
        snprintf(err, err_sz, "%s", line + len + (line[len] ? 1 : 0));
    }
    if (!code[0]) snprintf(code, code_sz, "%s", NET_ERR_TLS);
    if (sv[0] >= 0) close(sv[0]);
    return -1;
}

static int secure_verify(int sock, const char *host, char *code, size_t code_sz, char *err, size_t err_sz) {
    return tunnel(sock, host, "--ca", TLS_DEFAULT_CA_BUNDLE, code, code_sz, err, err_sz);
}

static int secure_own_ca(int sock, const char *host, char *code, size_t code_sz, char *err, size_t err_sz) {
    return tunnel(sock, host, "--ca", CA_FILE, code, code_sz, err, err_sz);
}

static int secure_insecure(int sock, const char *host, char *code, size_t code_sz, char *err, size_t err_sz) {
    return tunnel(sock, host, "--insecure", NULL, code, code_sz, err, err_sz);
}

static const char *text(const cJSON *cfg, const char *key) {
    const char *s = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(cfg, key));
    return s ? s : "";
}

/* Only a clear "no" means plain TCP: a value of another type, in a file made elsewhere, must not
 * send the password in clear */
static int tls_wanted(const cJSON *cfg) {
    const cJSON *t = cJSON_GetObjectItemCaseSensitive(cfg, "tls");
    return t && !cJSON_IsFalse(t) && !cJSON_IsNull(t) && !(cJSON_IsNumber(t) && t->valuedouble == 0);
}

mqtt_secure_fn mqtt_tls_from_config(const cJSON *cfg) {
    if (!tls_wanted(cfg)) return NULL;
    const char *verify = text(cfg, "tlsVerify");
    if (strcmp(verify, "insecure") == 0) return secure_insecure;
    if (strcmp(verify, "ca") != 0) return secure_verify;
    /* never an older certificate: without the file hub_fetch refuses every server */
    const char *pem = text(cfg, "tlsCa");
    if (write_file_atomic_sized(CA_FILE, pem, strlen(pem)) != 0) unlink(CA_FILE);
    return secure_own_ca;
}

const char *mqtt_tls_config_error(const cJSON *cfg) {
    const char *verify = text(cfg, "tlsVerify"), *pem = text(cfg, "tlsCa");
    if (verify[0] && strcmp(verify, "verify") != 0 && strcmp(verify, "ca") != 0 && strcmp(verify, "insecure") != 0)
        return "tlsVerify must be verify, ca or insecure";
    if (strstr(pem, "PRIVATE KEY-----")) return "tlsCa holds a private key: send the certificate only";
    if (strlen(pem) > MQTT_TLS_CA_MAX) return "tlsCa is too long (16 KB at most)";
    const char *begin = strstr(pem, "-----BEGIN CERTIFICATE-----");
    if (pem[0] && (!begin || !strstr(begin, "-----END CERTIFICATE-----")))
        return "tlsCa must be a certificate in PEM form (-----BEGIN CERTIFICATE-----)";
    if (tls_wanted(cfg) && strcmp(verify, "ca") == 0 && !pem[0]) return "tlsVerify ca needs a certificate in tlsCa";
    return NULL;
}
