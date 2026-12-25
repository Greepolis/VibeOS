/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Fiber-local storage (docs/abi/windows.md W5; WO-009): a value for each index
 * in each fiber - a thread that is none counts as one - and a callback per index
 * that is given what a fiber still holds when the index or the fiber goes.
 *
 * The TEB points at the running fiber's values, made when it first sets one. All
 * of them are on a list, since freeing an index calls back for every fiber's.
 * Index 0 is never given, and an index in range works without being given, as
 * on Windows. A callback runs with no lock held: it may use these calls. */

#include "rtl_internal.h"

#define FLS_MAX 128u

typedef void (__attribute__((ms_abi)) *fls_callback_t)(void *);

typedef struct fls_data {
    struct fls_data *next, *prev;
    void *v[FLS_MAX];
} fls_data_t;

static fls_callback_t g_callback[FLS_MAX];
static uint8_t g_used[FLS_MAX];
static fls_data_t *g_all;
static uint32_t g_lock;

/* For PEB->FlsCallback. Windows keeps its table there until 10 1809 and nothing
 * from then on, and a program that finds nothing takes the newer structures to
 * be behind the TEB's pointer (Wine's kernel32:fiber does). */
void *vibeos_rtl_fls_table(void) {
    return g_callback;
}

/* This fiber's values, made the first time they are needed; 0 for no memory. */
static fls_data_t *own_data(void) {
    void **slot = vibeos_rtl_fls_slot();
    fls_data_t *d = (fls_data_t *)*slot;

    if (d) {
        return d;
    }
    d = (fls_data_t *)vibeos_rtl_alloc(sizeof(*d));
    if (!d) {
        return 0;
    }
    memset(d, 0, sizeof(*d));
    RtlAcquireSRWLockExclusive(&g_lock);
    d->next = g_all;
    if (g_all) {
        g_all->prev = d;
    }
    g_all = d;
    RtlReleaseSRWLockExclusive(&g_lock);
    *slot = d;
    return d;
}

RTL_API vibeos_ntstatus_t RtlFlsAlloc(void *callback, uint32_t *index) {
    fls_data_t *d;
    uint32_t i;

    /* The fiber that asks for an index has values from then on, each a null
     * until it is set (kernel32:thread, kernel32:fiber). */
    if (!own_data()) {
        return (vibeos_ntstatus_t)VIBEOS_STATUS_NO_MEMORY;
    }
    RtlAcquireSRWLockExclusive(&g_lock);
    for (i = 1; i < FLS_MAX && g_used[i]; i++) {
    }
    if (i < FLS_MAX) {
        g_used[i] = 1;
        g_callback[i] = (fls_callback_t)(uintptr_t)callback;
        for (d = g_all; d; d = d->next) {
            d->v[i] = 0;
        }
    }
    RtlReleaseSRWLockExclusive(&g_lock);
    if (i == FLS_MAX) {
        return (vibeos_ntstatus_t)VIBEOS_STATUS_NO_MEMORY;
    }
    *index = i;
    return 0;
}

RTL_API vibeos_ntstatus_t RtlFlsFree(uint32_t index) {
    fls_callback_t cb;
    fls_data_t *d;
    uint32_t left = 0;

    if (index == 0u || index >= FLS_MAX) {
        return (vibeos_ntstatus_t)VIBEOS_STATUS_INVALID_PARAMETER;
    }
    RtlAcquireSRWLockExclusive(&g_lock);
    if (!g_used[index]) {
        RtlReleaseSRWLockExclusive(&g_lock);
        return (vibeos_ntstatus_t)VIBEOS_STATUS_INVALID_PARAMETER;
    }
    cb = g_callback[index];
    g_callback[index] = 0;
    for (d = g_all; d; d = d->next) {
        left += d->v[index] != 0;
    }
    /* One value at a time, from the front each time: the list may have changed
     * while a callback ran. As many as there were, so that a callback that sets
     * the value again does not keep this here. The index is given out again
     * only after the last. */
    for (; left != 0u; left--) {
        void *v;

        for (d = g_all; d && !d->v[index]; d = d->next) {
        }
        if (!d) {
            break;
        }
        v = d->v[index];
        d->v[index] = 0;
        if (cb) {
            RtlReleaseSRWLockExclusive(&g_lock);
            cb(v);
            RtlAcquireSRWLockExclusive(&g_lock);
        }
    }
    for (d = g_all; d; d = d->next) {
        d->v[index] = 0;
    }
    g_used[index] = 0;
    RtlReleaseSRWLockExclusive(&g_lock);
    return 0;
}

RTL_API vibeos_ntstatus_t RtlFlsGetValue(uint32_t index, void **value) {
    fls_data_t *d = (fls_data_t *)*vibeos_rtl_fls_slot();

    if (index == 0u || index >= FLS_MAX || !d) {
        return (vibeos_ntstatus_t)VIBEOS_STATUS_INVALID_PARAMETER;
    }
    *value = d->v[index];
    return 0;
}

RTL_API vibeos_ntstatus_t RtlFlsSetValue(uint32_t index, void *value) {
    fls_data_t *d;

    if (index == 0u || index >= FLS_MAX) {
        return (vibeos_ntstatus_t)VIBEOS_STATUS_INVALID_PARAMETER;
    }
    d = own_data();
    if (!d) {
        return (vibeos_ntstatus_t)VIBEOS_STATUS_NO_MEMORY;
    }
    d->v[index] = value;
    return 0;
}

/* A fiber's values going: with bit 0 its callbacks run and it leaves the list,
 * with bit 1 the memory is given back. */
RTL_API void RtlProcessFlsData(void *data, uint32_t flags) {
    fls_data_t *d = (fls_data_t *)data;
    uint32_t i;

    if (!d) {
        return;
    }
    if (flags & 1u) {
        for (i = 1; i < FLS_MAX; i++) {
            fls_callback_t cb;
            void *v;

            RtlAcquireSRWLockExclusive(&g_lock);
            cb = g_callback[i];
            v = d->v[i];
            d->v[i] = 0;
            RtlReleaseSRWLockExclusive(&g_lock);
            if (v && cb) {
                cb(v);
            }
        }
        RtlAcquireSRWLockExclusive(&g_lock);
        if (d->prev) {
            d->prev->next = d->next;
        } else if (g_all == d) {
            g_all = d->next;
        }
        if (d->next) {
            d->next->prev = d->prev;
        }
        d->next = d->prev = 0;
        RtlReleaseSRWLockExclusive(&g_lock);
    }
    if (flags & 2u) {
        vibeos_rtl_free(d);
    }
}
