/* SPDX-License-Identifier: GPL-3.0-or-later */
/* kernel32's thread pool: work items (QueueUserWorkItem and the CreateThreadpool
 * family's work objects), and waits registered with a callback.
 *
 * One pool for the process, whichever a program names: a pool of its own bounds
 * how many threads run its callbacks, which nothing here is asked about. A
 * worker is started when something is queued and nobody is idle, up to
 * WORKERS_MAX, and goes after IDLE_MS with nothing to do. A registered wait has
 * a thread to itself, where Windows puts sixty-three on one: the callbacks that
 * ask to run on the wait thread run one at a time, as they would there.
 *
 * Timer queues are timer_api.c. Threadpool timers and cleanup groups are not here; an environment that names a group is
 * refused rather than ignored. */

#pragma GCC optimize("no-tree-loop-distribute-patterns")

#include "vibeos_ntdll.h"

typedef int32_t BOOL32;

#define INVALID_H     ((uint64_t)-1)
#define FOREVER       0xFFFFFFFFu
#define WORKERS_MAX   16u
#define IDLE_MS       5000u
#define ONLY_ONCE     0x08u   /* WT_EXECUTEONLYONCE */
#define IN_WAIT       0x04u   /* WT_EXECUTEINWAITTHREAD */
#define WAIT_MAGIC    0x74696157u   /* "Wait" */

#define E_HANDLE      6u
#define E_MEMORY      8u
#define E_PARAMETER   87u
#define E_NOT_HERE    120u    /* ERROR_CALL_NOT_IMPLEMENTED */
#define E_PENDING     997u    /* ERROR_IO_PENDING */

void SetLastError(uint32_t e);
uint32_t GetCurrentThreadId(void);
uint64_t GetStdHandle(uint32_t which);
BOOL32 CloseHandle(uint64_t h);
BOOL32 SetEvent(uint64_t h);
uint64_t CreateEventW(const void *sa, BOOL32 manual, BOOL32 set, const uint16_t *name);
uint64_t CreateThread(const void *sa, size_t stack, void *start, void *param, uint32_t flags, uint32_t *tid);
uint32_t WaitForSingleObject(uint64_t h, uint32_t ms);
uint32_t WaitForMultipleObjects(uint32_t n, const uint64_t *h, BOOL32 all, uint32_t ms);
BOOL32 SleepConditionVariableSRW(uint32_t *cv, uint32_t *lock, uint32_t ms, uint32_t flags);

static BOOL32 refuse(uint32_t e) {
    SetLastError(e);
    return 0;
}

static void *heap(void) {
    return (void *)(uintptr_t)vibeos_nt_rd64(vibeos_nt_rd64(vibeos_nt_teb() + VIBEOS_TEB_PEB) + VIBEOS_PEB_PROCESS_HEAP);
}

/* ---- work ------------------------------------------------------------------------------ */

typedef struct work {
    struct work *next;   /* the queue; it is on it while waiting != 0 */
    void *routine;
    void *context;
    uint32_t waiting;    /* callbacks asked for and not begun */
    uint32_t running;
    uint8_t item;        /* QueueUserWorkItem's: one call, then freed */
    uint8_t closed;      /* freed by the last callback */
} work_t;

static uint32_t g_lock;      /* an SRW lock: everything in this section */
static uint32_t g_more;      /* a condition: something was queued */
static uint32_t g_done;      /* a condition: a callback ended */
static work_t *g_first, *g_last;
static uint32_t g_workers, g_idle, g_queued;

static void enqueue(work_t *w) {
    w->next = 0;
    if (g_last) {
        g_last->next = w;
    } else {
        g_first = w;
    }
    g_last = w;
}

/* The first of the queue, or `only` wherever it is, taken off it. */
static work_t *dequeue(const work_t *only) {
    work_t *w = g_first, *before = 0;

    while (w && only && w != only) {
        before = w;
        w = w->next;
    }
    if (w) {
        if (before) {
            before->next = w->next;
        } else {
            g_first = w->next;
        }
        if (g_last == w) {
            g_last = before;
        }
        w->next = 0;
    }
    return w;
}

/* One callback of the queue's first, called and left with the lock held. */
static void run_one(void) {
    work_t *w = dequeue(0);
    const int item = w->item;
    void *const routine = w->routine, *const context = w->context;

    g_queued--;
    w->running++;
    if (--w->waiting != 0u) {
        enqueue(w);
    }
    RtlReleaseSRWLockExclusive(&g_lock);
    if (item) {
        (void)((uint32_t (*)(void *))(uintptr_t)routine)(context);
    } else {
        uint64_t instance[2] = { 0, 0 };   /* a TP_CALLBACK_INSTANCE: nothing to ask of it yet */

        ((void (*)(void *, void *, void *))(uintptr_t)routine)(instance, context, w);
    }
    RtlAcquireSRWLockExclusive(&g_lock);
    w->running--;
    if ((item || w->closed) && w->running == 0u && w->waiting == 0u) {
        (void)RtlFreeHeap(heap(), 0, w);
    }
    RtlWakeAllConditionVariable(&g_done);
}

static uint32_t worker(void *unused) {
    (void)unused;
    RtlAcquireSRWLockExclusive(&g_lock);
    for (;;) {
        BOOL32 woken = 1;

        while (g_first) {
            run_one();
        }
        g_idle++;
        while (!g_first && woken) {
            woken = SleepConditionVariableSRW(&g_more, &g_lock, IDLE_MS, 0);
        }
        g_idle--;
        if (!g_first) {
            break;
        }
    }
    g_workers--;
    RtlReleaseSRWLockExclusive(&g_lock);
    return 0;
}

/* One more callback of `w`. 0 when there is nobody to run it. */
static BOOL32 submit(work_t *w) {
    BOOL32 start, somebody = 1;

    RtlAcquireSRWLockExclusive(&g_lock);
    if (w->waiting++ == 0u) {
        enqueue(w);
    }
    g_queued++;
    start = g_queued > g_idle && g_workers < WORKERS_MAX;
    g_workers += start != 0;
    RtlReleaseSRWLockExclusive(&g_lock);
    if (start) {
        const uint64_t th = CreateThread(0, 0, (void *)(uintptr_t)worker, 0, 0, 0);

        if (th) {
            (void)CloseHandle(th);
        } else {
            RtlAcquireSRWLockExclusive(&g_lock);
            somebody = --g_workers != 0u;
            if (!somebody && w->waiting != 0u) {
                g_queued--;
                if (--w->waiting == 0u) {
                    (void)dequeue(w);
                }
            } else {
                somebody = 1;
            }
            RtlReleaseSRWLockExclusive(&g_lock);
        }
    }
    RtlWakeConditionVariable(&g_more);
    return somebody;
}

static work_t *work_new(void *routine, void *context, int item) {
    work_t *w = (work_t *)RtlAllocateHeap(heap(), 0, sizeof(*w));

    if (!w) {
        SetLastError(E_MEMORY);
        return 0;
    }
    w->next = 0;
    w->routine = routine;
    w->context = context;
    w->waiting = w->running = 0;
    w->item = item != 0;
    w->closed = 0;
    return w;
}

BOOL32 QueueUserWorkItem(void *routine, void *context, uint32_t flags) {
    work_t *w;

    (void)flags;   /* which thread, and for how long: any, and as long as it takes */
    if (!routine) {
        return refuse(E_PARAMETER);
    }
    w = work_new(routine, context, 1);
    if (!w) {
        return 0;
    }
    if (!submit(w)) {
        (void)RtlFreeHeap(heap(), 0, w);
        return refuse(E_MEMORY);
    }
    return 1;
}

/* A TP_CALLBACK_ENVIRON names its cleanup group at 16. */
void *CreateThreadpoolWork(void *routine, void *context, const void *environment) {
    if (!routine || (environment && ((const uint64_t *)environment)[2] != 0u)) {
        SetLastError(routine ? E_NOT_HERE : E_PARAMETER);
        return 0;
    }
    return work_new(routine, context, 0);
}

void SubmitThreadpoolWork(work_t *w) {
    if (w && !submit(w)) {
        /* No worker and no thread to be had: it cannot fail, so it is run here. */
        RtlAcquireSRWLockExclusive(&g_lock);
        if (w->waiting++ == 0u) {
            enqueue(w);
        }
        g_queued++;
        run_one();
        RtlReleaseSRWLockExclusive(&g_lock);
    }
}

void WaitForThreadpoolWorkCallbacks(work_t *w, BOOL32 cancel) {
    if (!w) {
        return;
    }
    RtlAcquireSRWLockExclusive(&g_lock);
    if (cancel && w->waiting != 0u) {
        g_queued -= w->waiting;
        w->waiting = 0;
        (void)dequeue(w);
    }
    while (w->waiting != 0u || w->running != 0u) {
        (void)SleepConditionVariableSRW(&g_done, &g_lock, FOREVER, 0);
    }
    RtlReleaseSRWLockExclusive(&g_lock);
}

void CloseThreadpoolWork(work_t *w) {
    if (!w) {
        return;
    }
    RtlAcquireSRWLockExclusive(&g_lock);
    w->closed = 1;
    if (w->waiting == 0u && w->running == 0u) {
        (void)RtlFreeHeap(heap(), 0, w);
    }
    RtlReleaseSRWLockExclusive(&g_lock);
}

/* A pool is a name for the one there is. */
void *CreateThreadpool(void *reserved) {
    void *p = reserved ? 0 : RtlAllocateHeap(heap(), 0, 16u);

    if (!p) {
        SetLastError(reserved ? E_PARAMETER : E_MEMORY);
    }
    return p;
}

void CloseThreadpool(void *pool) {
    (void)RtlFreeHeap(heap(), 0, pool);
}

/* ---- waits ----------------------------------------------------------------------------- */

typedef struct {
    uint32_t magic;
    uint32_t lock;       /* an SRW lock: the rest */
    uint64_t object;
    void (*routine)(void *, uint8_t);
    void *context;
    uint32_t ms, flags;
    uint64_t cancel;     /* an event: stop waiting */
    uint64_t told;       /* the caller's event, set when no callback runs any more; 0 */
    uint64_t ended;      /* an event of ours, for one who waits for that; 0 */
    uint32_t caller;     /* the thread in the callback, 0 none */
    uint8_t cancelled, over;
} wait_t;

static uint32_t g_in_wait;   /* an SRW lock: the wait thread's callbacks, one at a time */

static void wait_free(wait_t *w) {
    if (w->told) {
        (void)SetEvent(w->told);
    }
    if (w->ended) {
        (void)SetEvent(w->ended);   /* closed by the one that waits for it */
    }
    w->magic = 0;
    (void)CloseHandle(w->cancel);
    (void)RtlFreeHeap(heap(), 0, w);
}

static uint32_t waiter(void *p) {
    wait_t *w = (wait_t *)p;
    int last = 0;

    while (!last) {
        const uint64_t both[2] = { w->cancel, w->object };
        const uint32_t r = WaitForMultipleObjects(2, both, 0, w->ms);
        const int serial = (w->flags & IN_WAIT) != 0u;

        if (r != 1u && r != 258u /* WAIT_TIMEOUT */) {
            break;   /* cancelled, or the object is gone */
        }
        if (serial) {
            RtlAcquireSRWLockExclusive(&g_in_wait);
        }
        RtlAcquireSRWLockExclusive(&w->lock);
        last = w->cancelled || (w->flags & ONLY_ONCE);
        w->caller = w->cancelled ? 0u : GetCurrentThreadId();
        RtlReleaseSRWLockExclusive(&w->lock);
        if (w->caller) {
            w->routine(w->context, r == 258u);
            RtlAcquireSRWLockExclusive(&w->lock);
            w->caller = 0;
            last |= w->cancelled;
            RtlReleaseSRWLockExclusive(&w->lock);
        }
        if (serial) {
            RtlReleaseSRWLockExclusive(&g_in_wait);
        }
    }
    RtlAcquireSRWLockExclusive(&w->lock);
    w->over = 1;
    last = w->cancelled;
    RtlReleaseSRWLockExclusive(&w->lock);
    if (last) {
        wait_free(w);   /* else whoever unregisters it does */
    }
    return 0;
}

BOOL32 RegisterWaitForSingleObject(uint64_t *out, uint64_t object, void *routine, void *context, uint32_t ms,
                                   uint32_t flags) {
    wait_t *w;
    uint64_t th;

    if (!out || !routine) {
        return refuse(E_PARAMETER);
    }
    if (object >= 0xFFFFFFF4u && object <= 0xFFFFFFF6u) {
        object = GetStdHandle((uint32_t)object);
    }
    w = (wait_t *)RtlAllocateHeap(heap(), 8u /* HEAP_ZERO_MEMORY */, sizeof(*w));
    if (!w) {
        return refuse(E_MEMORY);
    }
    w->magic = WAIT_MAGIC;
    w->object = object;
    w->routine = (void (*)(void *, uint8_t))(uintptr_t)routine;
    w->context = context;
    w->ms = ms;
    w->flags = flags;
    w->cancel = CreateEventW(0, 1, 0, 0);
    *out = (uint64_t)(uintptr_t)w;   /* before the callback, which may unregister it */
    th = w->cancel ? CreateThread(0, 0, (void *)(uintptr_t)waiter, w, 0, 0) : 0u;
    if (!th) {
        *out = 0;
        if (w->cancel) {
            (void)CloseHandle(w->cancel);
        }
        (void)RtlFreeHeap(heap(), 0, w);
        return refuse(E_MEMORY);
    }
    (void)CloseHandle(th);
    return 1;
}

/* With INVALID_HANDLE_VALUE this returns once no callback runs; with an event,
 * or none, at once: ERROR_IO_PENDING when one still does. No callback begins
 * after it, and one that unregisters its own wait is not waited for. */
BOOL32 UnregisterWaitEx(uint64_t h, uint64_t event) {
    wait_t *w = (wait_t *)(uintptr_t)h;
    uint64_t ended = 0;
    int own, busy, over;

    if (h == 0u || h == INVALID_H || (h & 7u) || w->magic != WAIT_MAGIC) {
        return refuse(E_HANDLE);
    }
    if (event == INVALID_H) {
        ended = CreateEventW(0, 1, 0, 0);
        if (!ended) {
            return refuse(E_MEMORY);
        }
    }
    RtlAcquireSRWLockExclusive(&w->lock);
    if (w->cancelled) {
        RtlReleaseSRWLockExclusive(&w->lock);
        if (ended) {
            (void)CloseHandle(ended);
        }
        return refuse(E_HANDLE);
    }
    own = w->caller == GetCurrentThreadId();
    busy = w->caller != 0u && !(own && (w->flags & IN_WAIT));
    over = w->over;
    w->cancelled = 1;
    w->told = event != INVALID_H ? event : 0u;
    w->ended = own ? 0u : ended;
    (void)SetEvent(w->cancel);   /* under the lock: the waiter frees `w` after it */
    RtlReleaseSRWLockExclusive(&w->lock);
    if (over) {
        wait_free(w);
    }
    if (ended) {
        if (!own) {
            (void)WaitForSingleObject(ended, FOREVER);
        }
        (void)CloseHandle(ended);
        return 1;
    }
    return busy ? refuse(E_PENDING) : 1;
}

BOOL32 UnregisterWait(uint64_t h) {
    return UnregisterWaitEx(h, 0);
}
