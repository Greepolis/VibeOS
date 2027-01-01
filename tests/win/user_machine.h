/* SPDX-License-Identifier: GPL-3.0-or-later */
/* What user32's window.c asks of Windows, from the host: memory, one lock, threads, a clock
 * and events. Both of its tests have this and a main of their own. */
#ifndef VIBEOS_TEST_USER_MACHINE_H
#define VIBEOS_TEST_USER_MACHINE_H

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "../../user/win/include/vibeos_screen.h"
#include "../../user/win/include/vibeos_window.h"

typedef struct { pthread_mutex_t m; pthread_cond_t c; int set; } event_t;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static __thread uint32_t g_tid;
static __thread int g_held;
static uint32_t g_tids, g_skew, g_err, g_events;
static int g_fail, g_checks, g_alloc_left = -1;
static int64_t g_blocks;

void *uh_alloc(size_t n) {
    if (g_alloc_left == 0) {
        return NULL;
    }
    g_alloc_left -= g_alloc_left > 0;
    __sync_fetch_and_add(&g_blocks, 1);
    return calloc(1, n);
}
void uh_free(void *p) {
    if (p) {
        __sync_fetch_and_sub(&g_blocks, 1);
    }
    free(p);
}
void uh_lock(void) { pthread_mutex_lock(&g_lock); g_held = 1; }   /* not recursive, on purpose */
void uh_unlock(void) { g_held = 0; pthread_mutex_unlock(&g_lock); }
uint32_t uh_tid(void) { return g_tid ? g_tid : (g_tid = __sync_add_and_fetch(&g_tids, 1)); }
uint32_t uh_pid(void) { return 77; }
uint32_t uh_now(void) {
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint32_t)(t.tv_sec * 1000 + t.tv_nsec / 1000000) + g_skew;
}
uint64_t uh_event(void) {
    event_t *e = calloc(1, sizeof(*e));

    pthread_mutex_init(&e->m, NULL);
    pthread_cond_init(&e->c, NULL);
    __sync_fetch_and_add(&g_events, 1);
    return (uint64_t)(uintptr_t)e;
}
void uh_event_close(uint64_t ev) { __sync_fetch_and_sub(&g_events, 1); free((void *)(uintptr_t)ev); }
void uh_wake(uint64_t ev) {
    event_t *e = (event_t *)(uintptr_t)ev;

    pthread_mutex_lock(&e->m);
    e->set = 1;
    pthread_cond_signal(&e->c);
    pthread_mutex_unlock(&e->m);
}
void uh_wait(uint64_t ev, uint32_t ms) {
    event_t *e = (event_t *)(uintptr_t)ev;
    struct timespec t;
    int r = 0;

    clock_gettime(CLOCK_REALTIME, &t);
    ms = ms > 5000u ? 5000u : ms;      /* a wait for ever that is a defect ends, and says so */
    t.tv_sec += ms / 1000u;
    t.tv_nsec += (long)(ms % 1000u) * 1000000;
    t.tv_sec += t.tv_nsec / 1000000000;
    t.tv_nsec %= 1000000000;
    pthread_mutex_lock(&e->m);
    while (!e->set && !r) {
        r = pthread_cond_timedwait(&e->c, &e->m, &t);
    }
    e->set = 0;
    pthread_mutex_unlock(&e->m);
    if (r && ms == 5000u) {
        printf("FAIL: a wait nobody ended\n");
        exit(1);
    }
}
void uh_error(uint32_t e) { g_err = e; }
#endif
