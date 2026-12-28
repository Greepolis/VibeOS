/* SPDX-License-Identifier: GPL-3.0-or-later */
/* See include/vibeos/latency.h. No lock: it counts inside other locks. */
#include "vibeos/latency.h"

#include "vibeos/blockdev.h"
#include "vibeos/mm_stats.h"

/* quota: none - one entry a kind of wait, whoever waits */
static vibeos_lat_t g_lat[VIBEOS_LAT_COUNT];

static const char *const g_lat_names[VIBEOS_LAT_COUNT] = {
    [VIBEOS_LAT_WAIT_SCHED] = "wait_sched",   [VIBEOS_LAT_WAIT_MM] = "wait_mm",
    [VIBEOS_LAT_WAIT_NET] = "wait_net",       [VIBEOS_LAT_WAIT_SPIN] = "wait_spin",
    [VIBEOS_LAT_WAIT_DISK] = "wait_disk",     [VIBEOS_LAT_WAIT_MOUNT] = "wait_mount",
    [VIBEOS_LAT_WAIT_LONG] = "wait_long",     [VIBEOS_LAT_HOLD_NET] = "hold_net",
    [VIBEOS_LAT_HOLD_DISK] = "hold_disk",     [VIBEOS_LAT_SHOOTDOWN_1] = "shootdown_1",
    [VIBEOS_LAT_SHOOTDOWN_2] = "shootdown_2", [VIBEOS_LAT_SHOOTDOWN_3] = "shootdown_3",
    [VIBEOS_LAT_SHOOTDOWN_4] = "shootdown_4", [VIBEOS_LAT_LOG_SERIAL] = "log_serial",
    [VIBEOS_LAT_LOG_DISK] = "log_disk",       [VIBEOS_LAT_LOG_ATTACH] = "log_attach",
    [VIBEOS_LAT_SCREEN_SCROLL] = "screen_scroll",
    [VIBEOS_LAT_BOOT_LEASE] = "boot_lease",   [VIBEOS_LAT_BOOT_KEYBOARD] = "boot_keyboard",
};

void vibeos_lat_add(vibeos_lat_kind_t kind, uint64_t ns) {
    vibeos_lat_t *t = &g_lat[kind];
    uint64_t max = __atomic_load_n(&t->max_ns, __ATOMIC_RELAXED);

    __atomic_add_fetch(&t->n, 1u, __ATOMIC_RELAXED);
    __atomic_add_fetch(&t->ns, ns, __ATOMIC_RELAXED);
    while (ns > max && !__atomic_compare_exchange_n(&t->max_ns, &max, ns, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
    }
}

void vibeos_lat_shootdown(uint32_t cores, uint64_t ns) {
    if (cores != 0u) {
        vibeos_lat_add((vibeos_lat_kind_t)(VIBEOS_LAT_SHOOTDOWN_1 + (cores > 4u ? 3u : cores - 1u)), ns);
    }
}

int vibeos_lat_line(uint32_t i, vibeos_lat_line_t *out) {
    static const char *const counts[] = {"block_hits", "block_misses", "page_hits", "page_misses"};
    uint64_t hits, misses;

    *out = (vibeos_lat_line_t){0};
    if (i < (uint32_t)VIBEOS_LAT_COUNT) {
        out->name = g_lat_names[i];
        out->timed = 1;
        out->time.n = __atomic_load_n(&g_lat[i].n, __ATOMIC_RELAXED);
        out->time.ns = __atomic_load_n(&g_lat[i].ns, __ATOMIC_RELAXED);
        out->time.max_ns = __atomic_load_n(&g_lat[i].max_ns, __ATOMIC_RELAXED);
        return 0;
    }
    i -= (uint32_t)VIBEOS_LAT_COUNT;
    if (i >= sizeof(counts) / sizeof(counts[0])) {
        return -1;
    }
    vibeos_blockcache_totals(&hits, &misses);
    out->name = counts[i];
    out->value = i == 0u   ? hits
                 : i == 1u ? misses
                 : i == 2u ? vibeos_mm_stats()->cache_hits
                           : vibeos_mm_stats()->cache_misses;
    return 0;
}
