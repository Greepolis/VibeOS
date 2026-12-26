/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef VIBEOS_OOM_H
#define VIBEOS_OOM_H

#include <stdint.h>

/* Which process ends when a promised page finds no memory (M-264).
 *
 * It was the one that touched: whoever asked last, however little it had, while
 * the one that had taken the machine went on. It is the one with the most pages
 * now, and the one that touched waits for them - unless it has the most itself.
 */
typedef struct vibeos_oom_candidate {
    uint64_t root;      /* the address space, which threads share */
    uint32_t pages;     /* how many it has in memory */
    uint8_t spared;     /* init, which nothing outlives */
} vibeos_oom_candidate_t;

/* The candidate to end so that `self` gets its page, or -1: nobody has more
 * than `self` has. */
int vibeos_oom_pick(const vibeos_oom_candidate_t *c, uint32_t n, uint64_t self);

#endif
