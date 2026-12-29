/* The thread of the clients' commands, see cmd_worker.h */
#define _GNU_SOURCE
#include "cmd_worker.h"
#include "mono_cond.h"

#include <pthread.h>
#include <stdlib.h>

typedef struct item {
    int fd;
    unsigned int gen;
    int kind;
    cmd_work_fn fn;
    void *arg;
    struct item *next;
} item_t;

static pthread_mutex_t s_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t s_cond; /* CLOCK_MONOTONIC (mono_cond.h) */
static int s_cond_ready;
static pthread_t s_thread;
static int s_on;
static int s_stop;
static int s_wake;
static item_t *s_head, *s_tail;
static item_t *s_now; /* the item that runs */
static int s_now_cancel; /* a cancel came for it while it ran */
static void (*s_tick)(void);
static int (*s_next)(void);
static void (*s_cancelled)(int switches);

/* call with s_lock held; ms -1: until something comes */
static void wait_work(int ms) {
    if (ms < 0) {
        pthread_cond_wait(&s_cond, &s_lock);
        return;
    }
    struct timespec ts = mono_deadline(ms);
    pthread_cond_timedwait(&s_cond, &s_lock, &ts);
}

static void *worker(void *arg) {
    (void)arg;
    pthread_mutex_lock(&s_lock);
    while (!s_stop) {
        s_wake = 0;
        item_t *it = s_head;
        if (it) {
            s_head = it->next;
            if (!s_head) s_tail = NULL;
            s_now = it;
            s_now_cancel = 0;
        }
        pthread_mutex_unlock(&s_lock);
        if (it) {
            it->fn(it->arg, 0);
            pthread_mutex_lock(&s_lock);
            int again = s_now_cancel;
            s_now = NULL;
            pthread_mutex_unlock(&s_lock);
            if (again && s_cancelled) s_cancelled(it->kind == CMD_WORK_SWITCH);
            free(it);
        }
        /* one item, then one step of a job: neither holds up the other for long */
        if (s_tick) s_tick();
        int ms = s_next ? s_next() : -1;
        pthread_mutex_lock(&s_lock);
        if (!s_head && !s_wake && !s_stop && ms != 0) wait_work(ms);
    }
    pthread_mutex_unlock(&s_lock);
    return NULL;
}

int cmd_worker_start(void (*tick)(void), int (*next)(void), void (*cancelled)(int switches)) {
    if (s_on) return 0;
    if (!s_cond_ready) {
        mono_cond_init(&s_cond);
        s_cond_ready = 1;
    }
    s_tick = tick;
    s_next = next;
    s_cancelled = cancelled;
    s_stop = 0;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 512 * 1024); /* the send path of an HTTP worker */
    int rc = pthread_create(&s_thread, &attr, worker, NULL);
    pthread_attr_destroy(&attr);
    if (rc != 0) return -1;
    pthread_mutex_lock(&s_lock);
    s_on = 1;
    pthread_mutex_unlock(&s_lock);
    return 0;
}

int cmd_worker_running(void) {
    pthread_mutex_lock(&s_lock);
    int on = s_on;
    pthread_mutex_unlock(&s_lock);
    return on;
}

void cmd_worker_stop(void) {
    pthread_mutex_lock(&s_lock);
    int on = s_on;
    s_on = 0; /* nothing more is taken */
    s_stop = 1;
    if (on) pthread_cond_signal(&s_cond);
    pthread_mutex_unlock(&s_lock);
    if (!on) return;
    pthread_join(s_thread, NULL);
    cmd_worker_cancel(~0);
}

static int waiting_locked(int fd, unsigned int gen) {
    int n = s_now && s_now->fd == fd && s_now->gen == gen;
    for (const item_t *it = s_head; it; it = it->next) n += it->fd == fd && it->gen == gen;
    return n;
}

int cmd_worker_waiting(int fd, unsigned int gen) {
    pthread_mutex_lock(&s_lock);
    int n = waiting_locked(fd, gen);
    pthread_mutex_unlock(&s_lock);
    return n;
}

int cmd_worker_submit(int fd, unsigned int gen, int kind, cmd_work_fn fn, void *arg) {
    item_t *it = (item_t *)calloc(1, sizeof(*it));
    if (!it) return -1;
    it->fd = fd;
    it->gen = gen;
    it->kind = kind;
    it->fn = fn;
    it->arg = arg;
    int rc = 0;
    pthread_mutex_lock(&s_lock);
    if (!s_on) rc = -1;
    if (rc == 0) {
        if (s_tail) s_tail->next = it;
        else s_head = it;
        s_tail = it;
        pthread_cond_signal(&s_cond);
    }
    pthread_mutex_unlock(&s_lock);
    if (rc != 0) free(it);
    return rc;
}

int cmd_worker_cancel(int kinds) {
    item_t *out = NULL, **end = &out;
    pthread_mutex_lock(&s_lock);
    if (s_now && (s_now->kind & kinds)) s_now_cancel = 1;
    s_tail = NULL;
    for (item_t **p = &s_head; *p;) {
        item_t *it = *p;
        if ((it->kind & kinds) || kinds == ~0) {
            *p = it->next;
            it->next = NULL;
            *end = it;
            end = &it->next;
        } else {
            s_tail = it;
            p = &it->next;
        }
    }
    pthread_mutex_unlock(&s_lock);
    int n = 0;
    while (out) {
        item_t *it = out;
        out = it->next;
        it->fn(it->arg, 1);
        free(it);
        n++;
    }
    return n;
}

void cmd_worker_wake(void) {
    pthread_mutex_lock(&s_lock);
    if (s_on) {
        s_wake = 1;
        pthread_cond_signal(&s_cond);
    }
    pthread_mutex_unlock(&s_lock);
}
