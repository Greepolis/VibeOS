/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Real-time signals in line. See include/vibeos/sigqueue.h. */

#include "vibeos/sigqueue.h"
#include "vibeos/mbz.h"

typedef struct {
    int32_t slot;            /* -1: free */
    uint32_t sig;
    uint64_t seq;            /* the order they came in */
    vibeos_siginfo_t info;
} sq_t;

/* quota: VIBEOS_SIGQ_PER_TASK a task, enforced in vibeos_sigq_add. */
static sq_t g_sq[VIBEOS_SIGQ_MAX];
static uint64_t g_seq;
/* Entries in use, read without the lock: nearly always none, and then taking a
 * signal or ending a task looks at nothing else. A sender adds under the
 * task's signal lock, which whoever takes from that task holds too. */
static uint32_t g_used;
static void (*g_lock)(void);
static void (*g_unlock)(void);

static void lock(void) {
    if (g_lock) {
        g_lock();
    } else {
        vibeos_mbz_hit(VIBEOS_MBZ_SIGQ_UNLOCKED, 0);
    }
}

static void unlock(void) {
    if (g_unlock) {
        g_unlock();
    }
}

void vibeos_sigq_set_lock(void (*l)(void), void (*u)(void)) {
    g_lock = l;
    g_unlock = u;
}

void vibeos_sigq_reset(void) {
    uint32_t i;

    for (i = 0; i < VIBEOS_SIGQ_MAX; i++) {
        g_sq[i].slot = -1;
    }
    g_seq = 0;
    g_used = 0;
}

static int none(void) { return __atomic_load_n(&g_used, __ATOMIC_ACQUIRE) == 0u; }

static void put_back(sq_t *q) {
    q->slot = -1;
    __atomic_sub_fetch(&g_used, 1u, __ATOMIC_RELEASE);
}

int vibeos_sigq_add(int slot, uint32_t sig, const vibeos_siginfo_t *info) {
    sq_t *room = 0;
    uint32_t i, mine = 0;
    int r = -1;

    if (slot < 0 || sig < VIBEOS_SIG_RT_FIRST || sig > 63u || !info) {
        return -1;
    }
    lock();
    for (i = 0; i < VIBEOS_SIGQ_MAX; i++) {
        sq_t *q = &g_sq[i];

        if (q->slot < 0) {
            room = room ? room : q;
        } else if (q->slot == slot) {
            mine++;
            if (q->sig == sig && info->from == VIBEOS_SIG_FROM_TIMER &&
                q->info.from == VIBEOS_SIG_FROM_TIMER && q->info.code == info->code) {
                q->info.status += 1 + info->status;
                unlock();
                return 0;
            }
        }
    }
    if (room && mine < VIBEOS_SIGQ_PER_TASK) {
        room->slot = slot;
        room->sig = sig;
        room->seq = ++g_seq;
        room->info = *info;
        __atomic_add_fetch(&g_used, 1u, __ATOMIC_RELEASE);
        r = 0;
    }
    unlock();
    return r;
}

int vibeos_sigq_take(int slot, uint32_t sig, vibeos_siginfo_t *out) {
    sq_t *first = 0;
    uint32_t i;

    if (sig < VIBEOS_SIG_RT_FIRST || none()) {
        return 0;
    }
    lock();
    for (i = 0; i < VIBEOS_SIGQ_MAX; i++) {
        if (g_sq[i].slot == slot && slot >= 0 && g_sq[i].sig == sig && (!first || g_sq[i].seq < first->seq)) {
            first = &g_sq[i];
        }
    }
    if (first) {
        *out = first->info;
        put_back(first);
    }
    unlock();
    return first != 0;
}

void vibeos_sigq_drop(int slot, uint64_t mask) {
    uint32_t i;

    if (slot < 0 || none()) {
        return;
    }
    lock();
    for (i = 0; i < VIBEOS_SIGQ_MAX; i++) {
        if (g_sq[i].slot == slot && (mask & (1ull << g_sq[i].sig))) {
            put_back(&g_sq[i]);
        }
    }
    unlock();
}

uint32_t vibeos_sigq_count(int slot) {
    uint32_t i, n = 0;

    if (slot < 0 || none()) {
        return 0;
    }
    lock();
    for (i = 0; i < VIBEOS_SIGQ_MAX; i++) {
        n += g_sq[i].slot == slot;
    }
    unlock();
    return n;
}
