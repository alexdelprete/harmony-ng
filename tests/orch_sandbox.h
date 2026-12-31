/* For the C tests that include orchestrator.c: a simulated clock, and a folder of the test's own for
 * the files the orchestrator writes. Include it before orchestrator.c.
 *
 * The clock: s_now_ms is CLOCK_MONOTONIC in ms and moves only when the test moves it, so a check of a
 * time is exact however loaded the machine is. Build with -Wl,--wrap=clock_gettime (hw_hold.c reads
 * the clock too). While s_real_clock is set, it is the steady clock: for the machine on its own thread.
 *
 * The steady clock: the real one without the time this process stood still, as on a busy CI machine. A
 * thread moves it on, by STEADY_STEP_MS at most each time it runs. The sleeps and the timed waits of
 * the test and of orchestrator.c follow it. A test with s_steady_own set moves it itself, with
 * steady_ns(1, NULL) from a thread that sleeps with (usleep)(): the time stops while that one is late.
 *
 * The files: orchestrator.c writes /tmp/activity_target, /tmp/current_activity and others, and
 * /data/harmony/current_activity: names that other tests and a Hub simulator on this machine use too.
 * sandbox_path() says where they are here: <folder>/<the last part of the name>, with "data_" before
 * it for /data. */
#ifndef ORCH_SANDBOX_H
#define ORCH_SANDBOX_H

#include "../payload/source/atomic_file.h"

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static uint64_t s_now_ms = 1000000;
static int s_real_clock;

int __real_clock_gettime(clockid_t clk, struct timespec *ts);

#define STEADY_STEP_MS 5
static pthread_mutex_t s_steady_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_once_t s_steady_once = PTHREAD_ONCE_INIT;
static int s_steady_own;
static uint64_t s_steady_ns, s_steady_seen_ns; /* its time, and the real time when it was moved on */

/* The time now; lag: how far it is behind the real one */
static uint64_t steady_ns(int move, uint64_t *lag) {
    struct timespec ts;
    pthread_mutex_lock(&s_steady_lock);
    __real_clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t real = (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
    if (!s_steady_seen_ns) s_steady_ns = s_steady_seen_ns = real;
    uint64_t step = real - s_steady_seen_ns;
    if (step > STEADY_STEP_MS * 1000000ULL) step = STEADY_STEP_MS * 1000000ULL;
    uint64_t now = s_steady_ns + step;
    if (move) {
        s_steady_ns = now;
        s_steady_seen_ns = real;
    }
    pthread_mutex_unlock(&s_steady_lock);
    if (lag) *lag = real - now;
    return now;
}
static void *steady_run(void *arg) {
    (void)arg;
    for (;;) {
        usleep(1000);
        steady_ns(1, NULL);
    }
    return NULL;
}
static void steady_start(void) {
    pthread_t t;
    if (s_steady_own) return;
    if (pthread_create(&t, NULL, steady_run, NULL) != 0) {
        perror("steady clock");
        exit(2);
    }
    pthread_detach(t);
}
static inline int steady_usleep(useconds_t us) {
    if (!s_real_clock) return usleep(us);
    pthread_once(&s_steady_once, steady_start);
    for (uint64_t now = steady_ns(0, NULL), end = now + us * 1000ULL; now < end; now = steady_ns(0, NULL))
        usleep((useconds_t)((end - now) / 1000 + 1));
    return 0;
}
/* It may end early when the process stood still during it: its caller looks at the clock again */
static inline int steady_timedwait(pthread_cond_t *c, pthread_mutex_t *m, const struct timespec *until) {
    uint64_t lag = 0;
    if (s_real_clock) steady_ns(0, &lag);
    uint64_t ns = (uint64_t)until->tv_nsec + lag;
    struct timespec real = {until->tv_sec + (time_t)(ns / 1000000000ULL), (long)(ns % 1000000000ULL)};
    return pthread_cond_timedwait(c, m, &real);
}

int __wrap_clock_gettime(clockid_t clk, struct timespec *ts) {
    if (clk != CLOCK_MONOTONIC) return __real_clock_gettime(clk, ts);
    if (s_real_clock) {
        pthread_once(&s_steady_once, steady_start);
        uint64_t now = steady_ns(0, NULL);
        ts->tv_sec = (time_t)(now / 1000000000ULL);
        ts->tv_nsec = (long)(now % 1000000000ULL);
        return 0;
    }
    ts->tv_sec = (time_t)(s_now_ms / 1000);
    ts->tv_nsec = (long)(s_now_ms % 1000) * 1000000L;
    return 0;
}

#define usleep(us) steady_usleep(us)
#define pthread_cond_timedwait steady_timedwait

static char s_sandbox[] = "/tmp/orch_test.XXXXXX";

static void sandbox_make(void) {
    if (!mkdtemp(s_sandbox)) {
        perror(s_sandbox);
        exit(2);
    }
}

static const char *sandbox_path(const char *path) {
    static __thread char out[128];
    const char *name = strrchr(path, '/');
    snprintf(out, sizeof(out), "%s/%s%s", s_sandbox, strncmp(path, "/data/", 6) == 0 ? "data_" : "", name ? name + 1 : path);
    return out;
}

/* A file the orchestrator writes that is not named here stays, and so does the folder: 0 then */
static int sandbox_remove(void) {
    static const char *const names[] = {"/tmp/activity_target", "/tmp/activity_state", "/tmp/current_activity",
                                        "/tmp/activity_switches", "/data/harmony/current_activity"};
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) unlink(sandbox_path(names[i]));
    return rmdir(s_sandbox) == 0;
}

/* what orchestrator.c calls, from here on */
#define fopen(path, mode) fopen(sandbox_path(path), mode)
#define unlink(path) unlink(sandbox_path(path))
#define access(path, mode) access(sandbox_path(path), mode)
#define atomic_file_write_str(path, text) atomic_file_write_str(sandbox_path(path), text)

#endif
