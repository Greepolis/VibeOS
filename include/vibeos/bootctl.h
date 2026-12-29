/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef VIBEOS_BOOTCTL_H
#define VIBEOS_BOOTCTL_H

/* Which of an installed disk's two systems starts (docs/filesystems/hierarchy/f4.md
 * step 3).
 *
 * The record is kept twice on the ESP, one sector each. A change is written over
 * the older copy, so a power cut in the middle of it leaves the newer one: what
 * is read back is the record as it was or as it was to be. The loader decides by
 * it and counts a try before it starts a system on trial; the system, once its
 * services are up, says it is good. */

#include <stdint.h>

#define VIBEOS_BOOTCTL_SIZE 512u     /* a copy: one sector, in place */
#define VIBEOS_BOOTCTL_SLOTS 2u
#define VIBEOS_BOOTCTL_TRIES 3u

typedef enum {
    VIBEOS_SLOT_EMPTY = 0,       /* never written, or an update to it has begun */
    VIBEOS_SLOT_TRIAL = 1,       /* written; has not said it is good */
    VIBEOS_SLOT_GOOD = 2,
    VIBEOS_SLOT_BAD = 3          /* its tries ran out */
} vibeos_slot_state_t;

typedef struct {
    uint32_t seq;
    uint8_t active;              /* the slot to start */
    uint8_t state[VIBEOS_BOOTCTL_SLOTS];
    uint8_t tries[VIBEOS_BOOTCTL_SLOTS];     /* left, while on trial */
} vibeos_bootctl_t;

void vibeos_bootctl_encode(const vibeos_bootctl_t *r, uint8_t out[VIBEOS_BOOTCTL_SIZE]);
/* 0, or -1 for a copy that is not one: torn, never written, or senseless. */
int vibeos_bootctl_decode(const uint8_t in[VIBEOS_BOOTCTL_SIZE], vibeos_bootctl_t *r);

/* The record of the two copies (either may be null: a file that could not be
 * read), and in `*spare` the copy a change is to be written over. -1: neither. */
int vibeos_bootctl_pick(const uint8_t *a, const uint8_t *b, vibeos_bootctl_t *r, uint32_t *spare);

/* The slot to start now, and in `*changed` whether `r` has to be stored before it
 * is. -1: no slot can start. A slot whose try could not be stored may still be
 * started, but then nothing counts it. */
int vibeos_bootctl_choose(vibeos_bootctl_t *r, int *changed);

/* What the running system does to it; each returns 0, or -1 and changes nothing. */
int vibeos_bootctl_good(vibeos_bootctl_t *r, uint32_t running);
/* An update to the slot that is not running: begun, then written and checked. */
int vibeos_bootctl_begin(vibeos_bootctl_t *r, uint32_t running);
int vibeos_bootctl_try(vibeos_bootctl_t *r, uint32_t running);
/* Back to the other slot, asked for by hand. */
int vibeos_bootctl_back(vibeos_bootctl_t *r, uint32_t running);

#endif
