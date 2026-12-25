/* SPDX-License-Identifier: GPL-3.0-or-later */
/* kernel32's timer queues: CreateTimerQueueTimer and its family.
 *
 * One thread of the process keeps every timer, whichever queue it is in, and
 * hands what is due to the thread pool (pool_api.c); a queue is what its timers
 * are deleted by, together. The thread begins with the first timer and ends
 * after IDLE_MS without one.
 *
 * As on Windows a periodic timer's callback may run beside the one before it,
 * if that is still going. One that has been handed over and not begun is not
 * handed over again, though: a program slower than its timer would otherwise
 * queue calls without end. */

#pragma GCC optimize("no-tree-loop-distribute-patterns")

#include "vibeos_ntdll.h"

typedef int32_t BOOL32;

#define INVALID_H     ((uint64_t)-1)
#define FOREVER       0xFFFFFFFFu
#define NEVER         (~0ull)
#define IDLE_MS       5000u
#define RETRY_MS      10u
#define IN_TIMER      0x20u   /* WT_EXECUTEINTIMERTHREAD */
#define ONLY_ONCE     0x08u   /* WT_EXECUTEONLYONCE */
#define TIMER_MAGIC   0x656D6954u   /* "Time" */
#define QUEUE_MAGIC   0x75655551u   /* "QUeu" */

#define E_HANDLE      6u
#define E_MEMORY      8u
#define E_PARAMETER   87u
#define E_PENDING     997u    /* ERROR_IO_PENDING */

void SetLastError(uint32_t e);
uint32_t GetLastError(void);
uint32_t GetCurrentThreadId(void);
uint64_t GetTickCount64(void);
BOOL32 CloseHandle(uint64_t h);
BOOL32 SetEvent(uint64_t h);
uint64_t CreateThread(const void *sa, size_t stack, void *start, void *param, uint32_t flags, uint32_t *tid);
BOOL32 QueueUserWorkItem(void *routine, void *context, uint32_t flags);
BOOL32 SleepConditionVariableSRW(uint32_t *cv, uint32_t *lock, uint32_t ms, uint32_t flags);

typedef struct {
    uint32_t magic;
    uint32_t timers;     /* those not freed yet, the deleted ones a callback still runs of too */
    uint64_t told;       /* the caller's event, set when none is left; 0 */
    uint8_t dead;        /* freed with its last timer */
    uint8_t held;        /* by the thread waiting for that, which frees it */
} queue_t;

typedef struct timer {
    struct timer *next;  /* g_timers, until deleted */
    uint32_t magic;
    queue_t *queue;
    void (*routine)(void *, uint8_t);
    void *context;
    uint64_t due;        /* in milliseconds of the tick count */
    uint32_t period, flags;
    uint32_t runs;       /* callbacks handed over and not ended */
    uint32_t caller;     /* the thread that last began one, while it is in it */
    uint64_t told;
    uint8_t waiting;     /* one of them has not begun... */
    uint8_t at_once;     /* ...and was due when the timer was made */
    uint8_t dropped;     /* ...and is not to */
    uint8_t spent;       /* it was to fire once, and has */
    uint8_t dead, held;
} timer_t_;

static uint32_t g_lock;      /* an SRW lock: everything here */
static uint32_t g_changed;   /* a condition: the timer thread should look again */
static uint32_t g_ended;     /* a condition: a deleted timer's last callback ended */
static timer_t_ *g_timers;
static uint8_t g_thread;
static queue_t g_default = { QUEUE_MAGIC, 0, 0, 0, 0 };

static BOOL32 refuse(uint32_t e) {
    SetLastError(e);
    return 0;
}

static void *heap(void) {
    return (void *)(uintptr_t)vibeos_nt_rd64(vibeos_nt_rd64(vibeos_nt_teb() + VIBEOS_TEB_PEB) + VIBEOS_PEB_PROCESS_HEAP);
}

static uint64_t from_now(uint32_t ms) {
    return ms == FOREVER ? NEVER : GetTickCount64() + ms;
}

/* The rest is called with the lock held. */

static void queue_ended(queue_t *q) {
    if (q->dead && q->timers == 0u && !q->held) {
        if (q->told) {
            (void)SetEvent(q->told);
        }
        q->magic = 0;
        (void)RtlFreeHeap(heap(), 0, q);
    }
}

/* A deleted timer goes with its last callback, or with who waits for that. */
static void timer_ended(timer_t_ *t) {
    if (t->dead && t->runs == 0u && !t->held) {
        queue_t *q = t->queue;

        if (t->told) {
            (void)SetEvent(t->told);
        }
        t->magic = 0;
        (void)RtlFreeHeap(heap(), 0, t);
        q->timers--;
        queue_ended(q);
        RtlWakeAllConditionVariable(&g_ended);
    }
}

/* One callback, on a thread of the pool or the timers' own. */
static uint32_t run(void *p) {
    timer_t_ *t = (timer_t_ *)p;
    const uint32_t me = GetCurrentThreadId();
    int go;

    RtlAcquireSRWLockExclusive(&g_lock);
    go = !t->dropped;
    t->waiting = t->at_once = t->dropped = 0;
    if (go) {
        t->caller = me;
        RtlReleaseSRWLockExclusive(&g_lock);
        t->routine(t->context, 1);
        RtlAcquireSRWLockExclusive(&g_lock);
        if (t->caller == me) {
            t->caller = 0;
        }
    }
    if (--t->runs == 0u) {
        RtlWakeAllConditionVariable(&g_ended);
    }
    timer_ended(t);
    RtlReleaseSRWLockExclusive(&g_lock);
    return 0;
}

/* It is due: hand it over and set it for the next time. */
static void fire(timer_t_ *t) {
    const uint64_t now = GetTickCount64();
    int here = 0;

    if (t->waiting) {
        t->dropped = 0;
    } else {
        t->waiting = 1;
        t->runs++;
        here = (t->flags & IN_TIMER) != 0u;
        if (!here && !QueueUserWorkItem((void *)(uintptr_t)run, t, 0)) {
            t->waiting = 0;   /* nobody to run it: later, then */
            t->runs--;
            t->due = now + RETRY_MS;
            return;
        }
    }
    if (t->period != 0u) {
        t->due = t->due + t->period > now ? t->due + t->period : now + t->period;
    } else {
        t->due = NEVER;
        t->spent = 1;
    }
    if (here) {
        RtlReleaseSRWLockExclusive(&g_lock);
        (void)run(t);
        RtlAcquireSRWLockExclusive(&g_lock);
    }
}

static uint32_t keeper(void *unused) {
    BOOL32 woken = 1;

    (void)unused;
    RtlAcquireSRWLockExclusive(&g_lock);
    while (g_timers || woken) {
        const uint64_t now = GetTickCount64();
        uint64_t wait = g_timers ? NEVER : IDLE_MS;
        timer_t_ *t = g_timers;

        while (t && t->due > now) {
            if (t->due != NEVER && t->due - now < wait) {
                wait = t->due - now;
            }
            t = t->next;
        }
        if (t) {
            fire(t);   /* and look again from the start: the lock may have been away */
        } else {
            woken = SleepConditionVariableSRW(&g_changed, &g_lock,
                                              wait == NEVER ? FOREVER : wait < 0x7FFFFFFFu ? (uint32_t)wait
                                                                                            : 0x7FFFFFFFu, 0);
        }
    }
    g_thread = 0;
    RtlReleaseSRWLockExclusive(&g_lock);
    return 0;
}

static void unlink_timer(timer_t_ *t) {
    timer_t_ **at = &g_timers;

    while (*at && *at != t) {
        at = &(*at)->next;
    }
    if (*at) {
        *at = t->next;
    }
}

/* No callback begins after this, but one that was due as the timer was made:
 * Windows has started that one by then. */
static void kill_timer(timer_t_ *t) {
    unlink_timer(t);
    t->dead = 1;
    t->dropped = t->waiting && !t->at_once;
}

static int is_queue(const queue_t *q) {
    return q && (uint64_t)(uintptr_t)q != INVALID_H && ((uintptr_t)q & 7u) == 0u && q->magic == QUEUE_MAGIC && !q->dead;
}

static int is_timer(const timer_t_ *t) {
    return t && (uint64_t)(uintptr_t)t != INVALID_H && ((uintptr_t)t & 7u) == 0u && t->magic == TIMER_MAGIC && !t->dead;
}

/* ---- the calls ------------------------------------------------------------------------- */

void *CreateTimerQueue(void) {
    queue_t *q = (queue_t *)RtlAllocateHeap(heap(), 8u /* HEAP_ZERO_MEMORY */, sizeof(*q));

    if (!q) {
        SetLastError(E_MEMORY);
        return 0;
    }
    q->magic = QUEUE_MAGIC;
    return q;
}

BOOL32 CreateTimerQueueTimer(timer_t_ **out, queue_t *q, void *routine, void *context, uint32_t due, uint32_t period,
                             uint32_t flags) {
    timer_t_ *t;
    uint8_t start;

    if (!out || !routine) {
        return refuse(E_PARAMETER);
    }
    *out = 0;
    if (q && !is_queue(q)) {
        return refuse(E_HANDLE);
    }
    t = (timer_t_ *)RtlAllocateHeap(heap(), 8u, sizeof(*t));
    if (!t) {
        return refuse(E_MEMORY);
    }
    t->magic = TIMER_MAGIC;
    t->queue = q ? q : &g_default;
    t->routine = (void (*)(void *, uint8_t))(uintptr_t)routine;
    t->context = context;
    t->period = (flags & ONLY_ONCE) || period == FOREVER ? 0u : period;
    t->flags = flags;
    t->due = from_now(due);
    RtlAcquireSRWLockExclusive(&g_lock);
    start = !g_thread;
    if (start) {
        const uint64_t th = CreateThread(0, 0, (void *)(uintptr_t)keeper, 0, 0, 0);

        if (!th) {
            RtlReleaseSRWLockExclusive(&g_lock);
            (void)RtlFreeHeap(heap(), 0, t);
            return refuse(E_MEMORY);
        }
        (void)CloseHandle(th);
        g_thread = 1;
    }
    t->next = g_timers;
    g_timers = t;
    t->queue->timers++;
    *out = t;   /* before the callback, which may delete it */
    if (due == 0u && !(flags & IN_TIMER)) {
        fire(t);
        t->at_once = t->waiting;
    }
    RtlWakeConditionVariable(&g_changed);
    RtlReleaseSRWLockExclusive(&g_lock);
    return 1;
}

/* A timer that was to fire once and has cannot be set again, and is not
 * refused: Windows says nothing. The queue is not looked at, there or here. */
BOOL32 ChangeTimerQueueTimer(void *queue, timer_t_ *t, uint32_t due, uint32_t period) {
    int ok;

    (void)queue;
    RtlAcquireSRWLockExclusive(&g_lock);
    ok = is_timer(t);
    if (ok && !t->spent) {
        t->due = from_now(due);
        t->period = period == FOREVER ? 0u : period;
        t->dropped = t->waiting && !t->at_once;
        RtlWakeConditionVariable(&g_changed);
    }
    RtlReleaseSRWLockExclusive(&g_lock);
    return ok ? 1 : refuse(E_HANDLE);
}

/* With INVALID_HANDLE_VALUE it returns once no callback of the timer runs; with
 * an event, or none, at once, ERROR_IO_PENDING when one still does. A callback
 * that waits for its own end would wait for ever, and is told it is pending. */
BOOL32 DeleteTimerQueueTimer(void *queue, timer_t_ *t, uint64_t event) {
    BOOL32 busy;

    (void)queue;
    RtlAcquireSRWLockExclusive(&g_lock);
    if (!is_timer(t)) {
        RtlReleaseSRWLockExclusive(&g_lock);
        return refuse(E_HANDLE);
    }
    kill_timer(t);
    if (event == INVALID_H && t->caller != GetCurrentThreadId()) {
        t->held = 1;
        while (t->runs != 0u) {
            (void)SleepConditionVariableSRW(&g_ended, &g_lock, FOREVER, 0);
        }
        t->held = 0;
    } else {
        t->told = event == INVALID_H ? 0u : event;
    }
    busy = t->runs != 0u;
    timer_ended(t);
    RtlReleaseSRWLockExclusive(&g_lock);
    return busy ? refuse(E_PENDING) : 1;
}

/* The same for a queue and all its timers. The process's own is not deleted. */
BOOL32 DeleteTimerQueueEx(queue_t *q, uint64_t event) {
    timer_t_ *t, *next;
    BOOL32 busy;

    RtlAcquireSRWLockExclusive(&g_lock);
    if (!is_queue(q)) {
        RtlReleaseSRWLockExclusive(&g_lock);
        return refuse(E_HANDLE);
    }
    q->dead = q->held = 1;
    for (t = g_timers; t; t = next) {
        next = t->next;
        if (t->queue == q) {
            kill_timer(t);
            timer_ended(t);
        }
    }
    while (event == INVALID_H && q->timers != 0u) {
        (void)SleepConditionVariableSRW(&g_ended, &g_lock, FOREVER, 0);
    }
    q->told = event == INVALID_H ? 0u : event;
    q->held = 0;
    busy = q->timers != 0u;
    queue_ended(q);
    RtlReleaseSRWLockExclusive(&g_lock);
    return busy ? refuse(E_PENDING) : 1;
}

BOOL32 DeleteTimerQueue(queue_t *q) {
    return DeleteTimerQueueEx(q, 0);
}

BOOL32 CancelTimerQueueTimer(void *queue, timer_t_ *t) {
    return DeleteTimerQueueTimer(queue, t, 0);
}
