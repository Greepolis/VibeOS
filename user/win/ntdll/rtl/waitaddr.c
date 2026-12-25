/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Waiting on an address, and what is built on it: slim reader/writer locks,
 * condition variables and one-time initialisation (docs/abi/windows.md W5).
 *
 * RtlWaitOnAddress sleeps while the bytes at an address are what the caller
 * last saw. A waiter puts itself on a list under a lock, having compared under
 * that lock, and a waker takes it off under the same lock and then alerts its
 * thread: so a change made before the wake is either seen by the comparison or
 * followed by an alert, and an alert is never sent to a thread that is not, or
 * is not about to be, waiting for one (vibeos_rtl_alert_wait).
 *
 * The rest is Windows' arrangement of the same call. All of them are words a
 * program zeroes and may copy into place before use, with nothing to delete, so
 * the state is in the word and the waiters are here. */

#include "rtl_internal.h"

#define ST_TIMEOUT ((vibeos_ntstatus_t)VIBEOS_STATUS_TIMEOUT)

typedef struct waiter {
    const void *addr;
    void *thread;
    struct waiter *next;
    int queued;
    int used;      /* somebody's: from before it is queued until it has looked at `queued` */
} waiter_t;

/* Not on the waiters' stacks, where one ended from outside (TerminateThread)
 * would leave the list pointing into a stack that is gone. With all of them
 * taken a wait returns at once, for no reason, and its caller asks again. */
#define WAITERS 256u
static waiter_t g_waiter[WAITERS];

static waiter_t *waiter_new(void) {
    uint32_t i;

    for (i = 0; i < WAITERS; i++) {
        if (__atomic_exchange_n(&g_waiter[i].used, 1, __ATOMIC_ACQUIRE) == 0) {
            return &g_waiter[i];
        }
    }
    return 0;
}

static void waiter_done(waiter_t *w) {
    __atomic_store_n(&w->used, 0, __ATOMIC_RELEASE);
}

#define BUCKETS 64u

/* First come, first woken: the list keeps its tail. */
static struct {
    volatile int lock;
    waiter_t *head, *tail;
} g_bucket[BUCKETS];

static uint32_t bucket_of(const void *addr) {
    uintptr_t a = (uintptr_t)addr;

    return (uint32_t)((a >> 2) ^ (a >> 8)) % BUCKETS;
}

static void enter(uint32_t b) {
    while (__atomic_exchange_n(&g_bucket[b].lock, 1, __ATOMIC_ACQUIRE) != 0) {
        vibeos_rtl_yield();
    }
}

static void leave(uint32_t b) {
    __atomic_store_n(&g_bucket[b].lock, 0, __ATOMIC_RELEASE);
}

/* Take `w`, whose predecessor is `before`, off its bucket's list. */
static void take(uint32_t b, waiter_t *w, waiter_t *before) {
    if (before) {
        before->next = w->next;
    } else {
        g_bucket[b].head = w->next;
    }
    if (g_bucket[b].tail == w) {
        g_bucket[b].tail = before;
    }
    w->queued = 0;
}

/* RtlWaitOnAddress(Address, CompareAddress, AddressSize, Timeout): SUCCESS once
 * woken - or for no reason, which a caller has to expect of Windows' too - and
 * TIMEOUT. */
RTL_API vibeos_ntstatus_t RtlWaitOnAddress(const volatile void *address, const void *compare, size_t size,
                                           const int64_t *timeout) {
    const void *addr = (const void *)(uintptr_t)address;
    uint32_t b = bucket_of(addr);
    waiter_t *me, *w, *before = 0;
    int how, woken;

    if (size != 1u && size != 2u && size != 4u && size != 8u) {
        return (vibeos_ntstatus_t)VIBEOS_STATUS_INVALID_PARAMETER;
    }
    me = waiter_new();
    if (!me) {
        vibeos_rtl_yield();
        return 0;
    }
    me->addr = addr;
    me->thread = vibeos_rtl_current_thread();
    me->next = 0;
    me->queued = 1;
    enter(b);
    if (memcmp(addr, compare, size) != 0) {
        leave(b);
        waiter_done(me);
        return 0;
    }
    if (g_bucket[b].tail) {
        g_bucket[b].tail->next = me;
    } else {
        g_bucket[b].head = me;
    }
    g_bucket[b].tail = me;
    leave(b);
    how = vibeos_rtl_alert_wait(timeout);
    enter(b);
    woken = !me->queued;
    if (!woken) {
        for (w = g_bucket[b].head; w && w != me; w = w->next) {
            before = w;
        }
        take(b, me, before);
    }
    leave(b);
    waiter_done(me);
    /* Taken off as the time ran out: the alert is on its way, and left alone it
     * would end this thread's next wait. */
    for (; woken && how != 1; how = vibeos_rtl_alert_wait(0)) {
    }
    return how == 0 && !woken ? ST_TIMEOUT : 0;
}

/* Take up to `most` waiters for the address off and alert them, longest wait
 * first. A thread's id is copied while it is still held on the list: once off
 * it, its record may be gone. */
static uint32_t wake(const void *addr, uint32_t most) {
    uint32_t b = bucket_of(addr), n = 0, i;
    waiter_t *w, *before = 0, *next;
    void *threads[32];

    if (most > 32u) {
        most = 32u;
    }
    enter(b);
    for (w = g_bucket[b].head; w && n < most; w = next) {
        next = w->next;
        if (w->addr == addr) {
            threads[n++] = w->thread;
            take(b, w, before);
        } else {
            before = w;
        }
    }
    leave(b);
    for (i = 0; i < n; i++) {
        vibeos_rtl_alert(threads[i]);
    }
    return n;
}

RTL_API void RtlWakeAddressSingle(const void *address) {
    (void)wake(address, 1u);
}

RTL_API void RtlWakeAddressAll(const void *address) {
    while (wake(address, 32u) == 32u) {
    }
}

/* ---- slim reader/writer locks -----------------------------------------------------------
 * The low half: bit 0 while a writer has it, and two for each writer waiting.
 * The high half: how many have it. A reader waits while the low half is not
 * zero, so writers are not starved, and on the whole word; a writer waits for
 * the high half to be zero, and on that - two addresses, so that each kind can
 * be woken without the other. The rest of the eight bytes is not used. */

#define SRW_HELD   1u
#define SRW_WAITER 2u
#define SRW_WRITER 0xFFFFu
#define SRW_OWNER  0x10000u

RTL_API void RtlInitializeSRWLock(uint32_t *lock) {
    ((volatile uint32_t *)lock)[0] = 0;
    ((volatile uint32_t *)lock)[1] = 0;
}

/* The half that counts the owners, which a writer waits on. */
static const void *owners_at(const uint32_t *lock) {
    return (const uint8_t *)lock + 2;
}

static int srw_swap(uint32_t *lock, uint32_t *seen, uint32_t to) {
    return __atomic_compare_exchange_n(lock, seen, to, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

RTL_API vibeos_boolean_t RtlTryAcquireSRWLockExclusive(uint32_t *lock) {
    uint32_t seen = __atomic_load_n(lock, __ATOMIC_RELAXED);

    while (seen / SRW_OWNER == 0u) {
        if (srw_swap(lock, &seen, (seen | SRW_HELD) + SRW_OWNER)) {
            return 1;
        }
    }
    return 0;
}

RTL_API void RtlAcquireSRWLockExclusive(uint32_t *lock) {
    uint32_t seen = __atomic_add_fetch(lock, SRW_WAITER, __ATOMIC_ACQ_REL);

    for (;;) {
        uint16_t owners = (uint16_t)(seen / SRW_OWNER);

        if (owners == 0u) {
            if (srw_swap(lock, &seen, ((seen - SRW_WAITER) | SRW_HELD) + SRW_OWNER)) {
                return;
            }
            continue;
        }
        (void)RtlWaitOnAddress(owners_at(lock), &owners, sizeof(owners), 0);
        seen = __atomic_load_n(lock, __ATOMIC_ACQUIRE);
    }
}

RTL_API void RtlReleaseSRWLockExclusive(uint32_t *lock) {
    uint32_t one = SRW_HELD, left;

    /* One alone is a held lock on Windows and never one here; there are programs
     * that write it and release it, and look for zero (kernel32:sync). */
    if (srw_swap(lock, &one, 0u)) {
        return;
    }
    left = __atomic_sub_fetch(lock, SRW_OWNER + SRW_HELD, __ATOMIC_ACQ_REL);

    if (left & SRW_WRITER) {
        RtlWakeAddressSingle(owners_at(lock));
    } else {
        RtlWakeAddressAll(lock);
    }
}

RTL_API vibeos_boolean_t RtlTryAcquireSRWLockShared(uint32_t *lock) {
    uint32_t seen = __atomic_load_n(lock, __ATOMIC_RELAXED);

    while ((seen & SRW_WRITER) == 0u) {
        if (srw_swap(lock, &seen, seen + SRW_OWNER)) {
            return 1;
        }
    }
    return 0;
}

RTL_API void RtlAcquireSRWLockShared(uint32_t *lock) {
    uint32_t seen = __atomic_load_n(lock, __ATOMIC_RELAXED);

    for (;;) {
        if ((seen & SRW_WRITER) == 0u) {
            if (srw_swap(lock, &seen, seen + SRW_OWNER)) {
                return;
            }
            continue;
        }
        (void)RtlWaitOnAddress(lock, &seen, sizeof(seen), 0);
        seen = __atomic_load_n(lock, __ATOMIC_ACQUIRE);
    }
}

RTL_API void RtlReleaseSRWLockShared(uint32_t *lock) {
    if (__atomic_sub_fetch(lock, SRW_OWNER, __ATOMIC_ACQ_REL) / SRW_OWNER == 0u) {
        RtlWakeAddressSingle(owners_at(lock));
    }
}

/* ---- condition variables ------------------------------------------------------------------
 * A count of the wakes. A sleeper reads it with the caller's lock still held
 * and waits for it to move, so a wake between the unlock and the wait is not
 * lost. */

RTL_API void RtlInitializeConditionVariable(uint32_t *cv) {
    ((volatile uint32_t *)cv)[0] = 0;
    ((volatile uint32_t *)cv)[1] = 0;
}

RTL_API void RtlWakeConditionVariable(uint32_t *cv) {
    (void)__atomic_add_fetch(cv, 1u, __ATOMIC_ACQ_REL);
    RtlWakeAddressSingle(cv);
}

RTL_API void RtlWakeAllConditionVariable(uint32_t *cv) {
    (void)__atomic_add_fetch(cv, 1u, __ATOMIC_ACQ_REL);
    RtlWakeAddressAll(cv);
}

RTL_API vibeos_ntstatus_t RtlSleepConditionVariableCS(uint32_t *cv, void *cs, const int64_t *timeout) {
    uint32_t seen = __atomic_load_n(cv, __ATOMIC_ACQUIRE);
    vibeos_ntstatus_t st;

    (void)RtlLeaveCriticalSection(cs);
    st = RtlWaitOnAddress(cv, &seen, sizeof(seen), timeout);
    (void)RtlEnterCriticalSection(cs);
    return st;
}

/* CONDITION_VARIABLE_LOCKMODE_SHARED (1): the lock is held, and taken again, as
 * a reader. */
RTL_API vibeos_ntstatus_t RtlSleepConditionVariableSRW(uint32_t *cv, uint32_t *lock, const int64_t *timeout,
                                                       uint32_t flags) {
    uint32_t seen = __atomic_load_n(cv, __ATOMIC_ACQUIRE);
    vibeos_ntstatus_t st;

    if (flags & 1u) {
        RtlReleaseSRWLockShared(lock);
    } else {
        RtlReleaseSRWLockExclusive(lock);
    }
    st = RtlWaitOnAddress(cv, &seen, sizeof(seen), timeout);
    if (flags & 1u) {
        RtlAcquireSRWLockShared(lock);
    } else {
        RtlAcquireSRWLockExclusive(lock);
    }
    return st;
}

/* ---- one-time initialisation ------------------------------------------------------------
 * The low two bits: not begun, one thread at it and the others waiting, done,
 * any number at it and the first to finish counts (ASYNC). Done, the rest of
 * the word is the caller's context. */

#define ONCE_NONE  0u
#define ONCE_SYNC  1u
#define ONCE_DONE  2u
#define ONCE_ASYNC 3u
#define ONCE_CHECK_ONLY  1u
#define ONCE_FLAG_ASYNC  2u
#define ONCE_INIT_FAILED 4u

RTL_API void RtlRunOnceInitialize(uint64_t *once) {
    *(volatile uint64_t *)once = 0;
}

RTL_API vibeos_ntstatus_t RtlRunOnceBeginInitialize(uint64_t *once, uint32_t flags, void **context) {
    uint64_t seen = __atomic_load_n(once, __ATOMIC_ACQUIRE);
    uint32_t mine = (flags & ONCE_FLAG_ASYNC) ? ONCE_ASYNC : ONCE_SYNC;

    if ((flags & ONCE_CHECK_ONLY) && (flags & ONCE_FLAG_ASYNC)) {
        return (vibeos_ntstatus_t)VIBEOS_STATUS_INVALID_PARAMETER;
    }
    for (;;) {
        uint32_t state = (uint32_t)(seen & 3u);

        if (state == ONCE_DONE) {
            if (context) {
                *context = (void *)(uintptr_t)(seen & ~3ull);
            }
            return 0;
        }
        if (flags & ONCE_CHECK_ONLY) {
            return (vibeos_ntstatus_t)VIBEOS_STATUS_UNSUCCESSFUL;
        }
        if (state == ONCE_NONE) {
            if (__atomic_compare_exchange_n(once, &seen, mine, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                return (vibeos_ntstatus_t)VIBEOS_STATUS_PENDING;
            }
            continue;
        }
        if (state != mine) {
            return (vibeos_ntstatus_t)VIBEOS_STATUS_INVALID_PARAMETER;
        }
        if (state == ONCE_ASYNC) {
            return (vibeos_ntstatus_t)VIBEOS_STATUS_PENDING;
        }
        (void)RtlWaitOnAddress(once, &seen, sizeof(seen), 0);
        seen = __atomic_load_n(once, __ATOMIC_ACQUIRE);
    }
}

RTL_API vibeos_ntstatus_t RtlRunOnceComplete(uint64_t *once, uint32_t flags, void *context) {
    uint64_t seen = __atomic_load_n(once, __ATOMIC_ACQUIRE), to = (uint64_t)(uintptr_t)context | ONCE_DONE;

    if (((uintptr_t)context & 3u) != 0u ||
        ((flags & ONCE_INIT_FAILED) && (context || (flags & ONCE_FLAG_ASYNC)))) {
        return (vibeos_ntstatus_t)VIBEOS_STATUS_INVALID_PARAMETER;
    }
    if (flags & ONCE_INIT_FAILED) {
        to = ONCE_NONE;
    }
    switch (seen & 3u) {
        case ONCE_SYNC:
            if (flags & ONCE_FLAG_ASYNC) {
                return (vibeos_ntstatus_t)VIBEOS_STATUS_INVALID_PARAMETER;
            }
            break;
        case ONCE_ASYNC:
            if (!(flags & ONCE_FLAG_ASYNC)) {
                return (vibeos_ntstatus_t)VIBEOS_STATUS_INVALID_PARAMETER;
            }
            break;
        default:
            return (vibeos_ntstatus_t)VIBEOS_STATUS_UNSUCCESSFUL;
    }
    if (!__atomic_compare_exchange_n(once, &seen, to, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        return (vibeos_ntstatus_t)VIBEOS_STATUS_UNSUCCESSFUL;   /* another async one finished first */
    }
    RtlWakeAddressAll(once);
    return 0;
}

/* RtlRunOnceExecuteOnce(Once, Function, Parameter, Context): the function's
 * failure is the caller's, and leaves the initialisation not begun. */
RTL_API vibeos_ntstatus_t RtlRunOnceExecuteOnce(uint64_t *once, vibeos_run_once_fn_t *fn, void *parameter,
                                                void **context) {
    void *own = 0;
    vibeos_ntstatus_t st;

    if (!context) {
        context = &own;
    }
    st = RtlRunOnceBeginInitialize(once, 0, context);
    if (st != (vibeos_ntstatus_t)VIBEOS_STATUS_PENDING) {
        return st;
    }
    if (!fn(once, parameter, context)) {
        (void)RtlRunOnceComplete(once, ONCE_INIT_FAILED, 0);
        return (vibeos_ntstatus_t)VIBEOS_STATUS_UNSUCCESSFUL;
    }
    return RtlRunOnceComplete(once, 0, *context);
}

/* ---- RTL_RESOURCE ------------------------------------------------------------------------
 * A reader is let in beside others even while a writer waits, as Windows does. */

_Static_assert(sizeof(vibeos_rtl_resource_t) == 96u, "RTL_RESOURCE is 96 bytes on x64");

RTL_API void RtlInitializeResource(vibeos_rtl_resource_t *r) {
    memset(r, 0, sizeof(*r));
}

RTL_API void RtlDeleteResource(vibeos_rtl_resource_t *r) {
    (void)r;
}

/* Only the writer finds itself the owner, so what it reads of `owner` and
 * writes to `active` needs no exchange. */
static vibeos_boolean_t resource_take(vibeos_rtl_resource_t *r, int writer, int wait) {
    void *me = vibeos_rtl_current_thread();
    int32_t seen = __atomic_load_n(&r->active, __ATOMIC_ACQUIRE);

    for (;;) {
        if (seen < 0 && __atomic_load_n(&r->owner, __ATOMIC_RELAXED) == me) {
            __atomic_store_n(&r->active, seen - 1, __ATOMIC_RELEASE);
            return 1;
        }
        if (seen == 0 || (seen > 0 && !writer)) {
            if (__atomic_compare_exchange_n(&r->active, &seen, writer ? -1 : seen + 1, 0, __ATOMIC_ACQ_REL,
                                            __ATOMIC_ACQUIRE)) {
                if (writer) {
                    __atomic_store_n(&r->owner, me, __ATOMIC_RELAXED);
                }
                return 1;
            }
            continue;
        }
        if (!wait) {
            return 0;
        }
        (void)RtlWaitOnAddress(&r->active, &seen, sizeof(seen), 0);
        seen = __atomic_load_n(&r->active, __ATOMIC_ACQUIRE);
    }
}

RTL_API vibeos_boolean_t RtlAcquireResourceExclusive(vibeos_rtl_resource_t *r, vibeos_boolean_t wait) {
    return resource_take(r, 1, wait != 0);
}

RTL_API vibeos_boolean_t RtlAcquireResourceShared(vibeos_rtl_resource_t *r, vibeos_boolean_t wait) {
    return resource_take(r, 0, wait != 0);
}

RTL_API void RtlReleaseResource(vibeos_rtl_resource_t *r) {
    int32_t seen = __atomic_load_n(&r->active, __ATOMIC_ACQUIRE);

    if (seen == 0) {
        return;
    }
    if (seen == -1) {
        __atomic_store_n(&r->owner, 0, __ATOMIC_RELAXED);   /* before anyone else can be it */
    }
    if (seen < 0 ? __atomic_add_fetch(&r->active, 1, __ATOMIC_ACQ_REL) == 0
                 : __atomic_sub_fetch(&r->active, 1, __ATOMIC_ACQ_REL) == 0) {
        RtlWakeAddressAll(&r->active);
    }
}
