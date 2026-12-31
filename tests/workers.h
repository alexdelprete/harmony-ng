/*
 * The threads that the code under test has started and that still run, for a test that has to know
 * when it is through: once they have ended, nothing more comes, however slow the machine is.
 *
 * Build with -Wl,--wrap=pthread_create. A thread of the test's own, and one that runs until the test
 * stops it, is started with test_thread() and not counted.
 *
 *   workers_done(deadline_ms)   1 once no counted thread runs, 0 at the deadline
 */
#ifndef TESTS_WORKERS_H
#define TESTS_WORKERS_H

#include "wait_until.h"

#include <errno.h>
#include <pthread.h>
#include <stdlib.h>

static int s_workers;
int __real_pthread_create(pthread_t *th, const pthread_attr_t *attr, void *(*fn)(void *), void *arg);
#define test_thread __real_pthread_create

typedef struct { void *(*fn)(void *); void *arg; } worker_t;
static void *worker_run(void *p) {
    worker_t w = *(worker_t *)p;
    free(p);
    void *ret = w.fn(w.arg);
    __atomic_sub_fetch(&s_workers, 1, __ATOMIC_SEQ_CST);
    return ret;
}
int __wrap_pthread_create(pthread_t *th, const pthread_attr_t *attr, void *(*fn)(void *), void *arg) {
    worker_t *w = malloc(sizeof(*w));
    if (!w) return ENOMEM;
    *w = (worker_t){ fn, arg };
    __atomic_add_fetch(&s_workers, 1, __ATOMIC_SEQ_CST);
    int err = __real_pthread_create(th, attr, worker_run, w);
    if (err) {
        __atomic_sub_fetch(&s_workers, 1, __ATOMIC_SEQ_CST);
        free(w);
    }
    return err;
}

static inline int workers_done(int deadline_ms) {
    return WAIT_UNTIL(__atomic_load_n(&s_workers, __ATOMIC_SEQ_CST) == 0, deadline_ms);
}

#endif
