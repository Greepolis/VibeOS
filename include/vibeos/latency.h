/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Where the kernel's time goes when it waits for itself (issue #85): locks
 * waited for and held, other cores told to forget a translation, blocks found
 * in memory or fetched. Shown in /proc/vibeos/counters, read by the benchmarks
 * beside their times. Diagnostic: nothing decides by it. */
#ifndef VIBEOS_LATENCY_H
#define VIBEOS_LATENCY_H

#include <stdint.h>

typedef struct {
    uint64_t n, ns, max_ns;
} vibeos_lat_t;

/* A wait is counted only when the lock was taken: one that is free costs
 * nothing here. A hold is timed for the two whose holder may wait for a
 * device, the network's and the block caches'. */
typedef enum {
    VIBEOS_LAT_WAIT_SCHED = 0,
    VIBEOS_LAT_WAIT_MM,
    VIBEOS_LAT_WAIT_NET,
    VIBEOS_LAT_WAIT_SPIN,      /* every other spin lock */
    VIBEOS_LAT_WAIT_DISK,      /* a block cache's */
    VIBEOS_LAT_WAIT_MOUNT,
    VIBEOS_LAT_WAIT_LONG,      /* the rest of those a waiter halts for: exec's */
    VIBEOS_LAT_HOLD_NET,
    VIBEOS_LAT_HOLD_DISK,      /* by a task, from its first to its last */
    VIBEOS_LAT_SHOOTDOWN_1,    /* cores told, and waited for */
    VIBEOS_LAT_SHOOTDOWN_2,
    VIBEOS_LAT_SHOOTDOWN_3,
    VIBEOS_LAT_SHOOTDOWN_4,    /* four or more */
    VIBEOS_LAT_LOG_SERIAL,     /* one log line to the serial port and the screen */
    VIBEOS_LAT_LOG_DISK,       /* one to the log kept on disk */
    VIBEOS_LAT_LOG_ATTACH,     /* finding that log's end, at boot */
    VIBEOS_LAT_SCREEN_SCROLL,  /* the text console's */
    VIBEOS_LAT_BOOT_LEASE,     /* what the boot stood waiting for an address */
    VIBEOS_LAT_BOOT_KEYBOARD,  /* and for the keyboard's interrupt */
    VIBEOS_LAT_COUNT
} vibeos_lat_kind_t;

void vibeos_lat_add(vibeos_lat_kind_t kind, uint64_t ns);
void vibeos_lat_shootdown(uint32_t cores, uint64_t ns);

/* The `i`th line of the counters: 0, or -1 past the last. `timed` is 0 for a
 * plain count; otherwise the line is a time's three numbers. */
typedef struct {
    const char *name;
    uint64_t value;
    int timed;
    vibeos_lat_t time;
} vibeos_lat_line_t;
int vibeos_lat_line(uint32_t i, vibeos_lat_line_t *out);

#endif
