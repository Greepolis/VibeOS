/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The Rtl core's hooks, answered on the Linux host (docs/abi/windows.md W2).
 *
 * user/win/ntdll/rtl/platform_win.c answers the same five from the TEB, the PEB and
 * the kernel. Here the answers are variables the test sets: the process
 * parameters are a byte block laid out by include/vibeos/nt_layout.h's offsets
 * (so a wrong offset in the core is a wrong read in a test, not a coincidence),
 * the calling thread is a number, contention is counted instead of ending the
 * process, and what DbgPrint writes is kept. */

#include <stdint.h>
#include <string.h>

#include "rtl_internal.h"

uint8_t  g_host_params[VIBEOS_RUPP_SIZE];
int      g_host_params_present = 1;
void    *g_host_thread = (void *)(uintptr_t)0x1234;
int      g_host_contention;
char     g_host_dbg[4096];
size_t   g_host_dbg_len;
int      g_host_dbg_writes;

uint8_t *vibeos_rtl_process_params(void) {
    return g_host_params_present ? g_host_params : 0;
}

void *vibeos_rtl_current_thread(void) {
    return g_host_thread;
}

/* A sleep on a section lasts as long as what the test puts in its place. */
void (*g_host_section_sleep)(void *cs);
int g_host_section_wakes;

void vibeos_rtl_section_wait(void *cs) {
    g_host_contention++;
    if (g_host_section_sleep) {
        g_host_section_sleep(cs);
    }
}

void vibeos_rtl_section_wake(void *cs) {
    (void)cs;
    g_host_section_wakes++;
}

void vibeos_rtl_dbg_write(const char *buf, size_t len) {
    g_host_dbg_writes++;
    if (len > sizeof(g_host_dbg) - g_host_dbg_len - 1u) {
        len = sizeof(g_host_dbg) - g_host_dbg_len - 1u;
    }
    memcpy(g_host_dbg + g_host_dbg_len, buf, len);
    g_host_dbg_len += len;
    g_host_dbg[g_host_dbg_len] = 0;
}

/* The heap's memory: a pool handed out upwards from its middle, with what a
 * test can change about it - a gap left before each segment, so that two
 * segments are not adjacent and an address between them is nobody's; `below`,
 * so that the next segment comes from under every other one, as nothing
 * promises it will not; and a budget, so that the machine can run out. */
#define HOST_POOL (128u << 20)
static uint8_t g_host_pool[HOST_POOL] __attribute__((aligned(16)));
static size_t g_host_pool_hi = HOST_POOL / 2u, g_host_pool_lo = HOST_POOL / 2u;
size_t g_host_pages_gap;
int g_host_pages_below;
size_t g_host_pages_budget = (size_t)-1;
int g_host_pages_calls;
uint8_t *g_host_pages_last;

/* The host tests run one thread: a lock is never contended, so never waited on. */
void vibeos_rtl_yield(void) {
}

/* One thread: a wait runs what the test says another would do meanwhile, and
 * times out if that alerted nobody. */
void (*g_host_meanwhile)(void);
void *g_host_alerted[4];
unsigned g_host_alerts, g_host_waits;

int vibeos_rtl_alert_wait(const int64_t *timeout) {
    unsigned before = g_host_alerts;
    void (*fn)(void) = g_host_meanwhile;

    (void)timeout;
    g_host_waits++;
    g_host_meanwhile = 0;
    if (fn) {
        fn();
    }
    return g_host_alerts != before;
}

void vibeos_rtl_alert(void *thread) {
    g_host_alerted[g_host_alerts++ % 4u] = thread;
}

size_t g_host_pages_freed;

/* The pool is not reused: what was given back is spoilt, so that a heap that
 * reads its own segments after freeing them is seen. */
void vibeos_rtl_pages_free(void *base, size_t bytes) {
    g_host_pages_freed += bytes;
    memset(base, 0xDD, bytes);
}

uint32_t g_host_zero_bits;   /* what the last pages were asked under */

void *vibeos_rtl_pages_under(size_t bytes, uint32_t zero_bits) {
    g_host_zero_bits = zero_bits;
    return vibeos_rtl_pages(bytes);
}

void *vibeos_rtl_pages(size_t bytes) {
    size_t at;

    g_host_pages_calls++;
    if (bytes > g_host_pages_budget) {
        return 0;
    }
    if (g_host_pages_below) {
        if (bytes + g_host_pages_gap > g_host_pool_lo) {
            return 0;
        }
        at = g_host_pool_lo - bytes;
        g_host_pool_lo = at - g_host_pages_gap;
    } else {
        at = g_host_pool_hi + g_host_pages_gap;
        if (at > HOST_POOL || bytes > HOST_POOL - at) {
            return 0;
        }
        g_host_pool_hi = at + bytes;
        /* What was there before is the heap's to overwrite, as on Windows. A
         * gap is filled with something that looks like an allocated block's
         * header, so that only knowing which memory is a segment tells it
         * apart. */
        memset(g_host_pool + at - g_host_pages_gap, 0, g_host_pages_gap);
        if (g_host_pages_gap >= 32u) {
            uint64_t fake[2] = { 64u, 0x41425255524C4F00ull };
            memcpy(g_host_pool + at - 32u, fake, sizeof(fake));
        }
    }
    g_host_pages_budget -= g_host_pages_budget == (size_t)-1 ? 0 : bytes;
    g_host_pages_last = g_host_pool + at;
    return g_host_pages_last;
}

uint8_t *g_host_guarded, *g_host_image;
void *g_host_fls;   /* the TEB's FlsSlots: a test switches fibers by changing it */

void vibeos_rtl_page_guard(void *base) {
    g_host_guarded = (uint8_t *)base;
}

void *vibeos_rtl_image_base(void) {
    return g_host_image;
}

void **vibeos_rtl_fls_slot(void) {
    return &g_host_fls;
}
