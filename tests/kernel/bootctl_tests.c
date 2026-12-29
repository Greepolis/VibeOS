/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Which system starts (docs/filesystems/hierarchy/f4.md step 3): the record after
 * a write cut at any byte, what is chosen from every record there can be, and
 * whole lives of a disk - updates that work, updates that do not, and the power
 * going at any moment. */

#include <stdio.h>
#include <string.h>

#include "vibeos/bootctl.h"

int test_bootctl(void);

static int expect(int ok, const char *what) {
    if (!ok) {
        printf("FAIL:bootctl %s\n", what);
    }
    return ok;
}

#define E VIBEOS_SLOT_EMPTY
#define T VIBEOS_SLOT_TRIAL
#define G VIBEOS_SLOT_GOOD
#define B VIBEOS_SLOT_BAD

static vibeos_bootctl_t rec(uint32_t seq, uint8_t active, int a, uint8_t at, int b, uint8_t bt) {
    vibeos_bootctl_t r = {seq, active, {(uint8_t)a, (uint8_t)b}, {at, bt}};

    return r;
}

static int same(const vibeos_bootctl_t *a, const vibeos_bootctl_t *b) {
    return a->seq == b->seq && a->active == b->active && memcmp(a->state, b->state, 2) == 0 &&
           memcmp(a->tries, b->tries, 2) == 0;
}

static int test_copies(void) {
    vibeos_bootctl_t old = rec(7, 0, G, 0, E, 0), new = rec(8, 1, G, 0, T, 3), r;
    uint8_t a[VIBEOS_BOOTCTL_SIZE], b[VIBEOS_BOOTCTL_SIZE], was[VIBEOS_BOOTCTL_SIZE];
    uint32_t spare = 9, cut;
    int ok = 1, torn = 1;

    /* The bytes, with a CRC that zlib made. */
    r = rec(0x01020304u, 1, G, 0, T, 3);
    vibeos_bootctl_encode(&r, a);
    ok &= expect(memcmp(a, "GIANOBC\0\1\1\2\0\1\3\0\0\4\3\2\1", 20) == 0 &&
                     (a[508] | (uint32_t)a[509] << 8 | (uint32_t)a[510] << 16 | (uint32_t)a[511] << 24) == 0x5becbeb0u,
                 "the bytes are the ones written down");
    ok &= expect(vibeos_bootctl_pick(0, 0, &r, &spare) == -1, "neither copy can be read");
    ok &= expect(vibeos_bootctl_pick(0, a, &r, &spare) == 0 && spare == 0u && r.active == 1u,
                 "one copy is enough, and the other is the one to write");

    vibeos_bootctl_encode(&old, a);
    memset(was, 0xE7, sizeof(was));
    for (cut = 0; cut <= VIBEOS_BOOTCTL_SIZE; cut++) {
        vibeos_bootctl_encode(&new, b);
        memcpy(b + cut, was + cut, VIBEOS_BOOTCTL_SIZE - cut);
        torn &= vibeos_bootctl_pick(a, b, &r, &spare) == 0 && same(&r, cut == VIBEOS_BOOTCTL_SIZE ? &new : &old) &&
                spare == (cut == VIBEOS_BOOTCTL_SIZE ? 0u : 1u);
        torn &= vibeos_bootctl_pick(b, a, &r, &spare) == 0 && same(&r, cut == VIBEOS_BOOTCTL_SIZE ? &new : &old);
    }
    ok &= expect(torn, "a write cut at any byte leaves the old record or the new one");

    old = rec(0xFFFFFFFFu, 0, G, 0, E, 0);
    new = rec(0, 1, G, 0, T, 3);
    vibeos_bootctl_encode(&old, a);
    vibeos_bootctl_encode(&new, b);
    ok &= expect(vibeos_bootctl_pick(a, b, &r, &spare) == 0 && r.active == 1u, "the sequence wraps");

    new = rec(1, 2, G, 0, G, 0);
    vibeos_bootctl_encode(&new, a);
    ok &= expect(vibeos_bootctl_decode(a, &r) == -1, "a third slot is no record");
    new = rec(1, 0, 4, 0, G, 0);
    vibeos_bootctl_encode(&new, a);
    ok &= expect(vibeos_bootctl_decode(a, &r) == -1, "nor a state nobody defined");
    return ok;
}

static int test_choice(void) {
    int active, a, b, at, bt, ok = 1, right = 1;

    for (active = 0; active < 2; active++) {
        for (a = E; a <= B; a++) {
            for (b = E; b <= B; b++) {
                for (at = 0; at < 3; at++) {
                    for (bt = 0; bt < 3; bt++) {
                        vibeos_bootctl_t was = rec(5, (uint8_t)active, a, (uint8_t)at, b, (uint8_t)bt), r = was;
                        int st[2] = {a, b}, tr[2] = {at, bt}, changed = 9, want = -1, got, k;

                        /* The active one if it can start, or the other if that can. */
                        for (k = 1; k >= 0; k--) {
                            int s = k ? 1 - active : active;

                            want = st[s] == G || (st[s] == T && tr[s] > 0) ? s : want;
                        }
                        got = vibeos_bootctl_choose(&r, &changed);
                        right &= got == want;
                        if (got < 0) {
                            continue;
                        }
                        right &= changed == !same(&r, &was) && r.seq == 5u + (uint32_t)changed && r.active == got;
                        right &= st[got] == G ? r.tries[got] == tr[got] : r.tries[got] == tr[got] - 1;
                        right &= got == active || st[active] != T || r.state[active] == B;
                    }
                }
            }
        }
    }
    ok &= expect(right, "every record there can be starts the slot it should");
    return ok;
}

static int test_calls(void) {
    vibeos_bootctl_t r = rec(1, 0, G, 0, G, 0), was = r;
    int ok = 1;

    ok &= expect(vibeos_bootctl_good(&r, 0) == -1 && same(&r, &was), "a good system has nothing to say");
    ok &= expect(vibeos_bootctl_begin(&r, 1) == -1 && vibeos_bootctl_try(&r, 0) == -1 && same(&r, &was),
                 "no update from the slot that is not active, and none tried before it is begun");
    ok &= expect(vibeos_bootctl_begin(&r, 0) == 0 && r.state[1] == E && r.active == 0, "an update empties the other slot");
    ok &= expect(vibeos_bootctl_back(&r, 0) == -1, "nobody goes back to an empty slot");
    ok &= expect(vibeos_bootctl_try(&r, 0) == 0 && r.active == 1 && r.state[1] == T && r.tries[1] == VIBEOS_BOOTCTL_TRIES,
                 "a written slot is tried");
    ok &= expect(vibeos_bootctl_begin(&r, 1) == -1 && r.state[0] == G,
                 "a system on trial does not overwrite the one it would fall back on");
    ok &= expect(vibeos_bootctl_good(&r, 0) == -1 && r.state[1] == T, "the other slot cannot vouch for it");
    ok &= expect(vibeos_bootctl_good(&r, 1) == 0 && r.state[1] == G, "it says so itself");
    ok &= expect(vibeos_bootctl_back(&r, 1) == 0 && r.active == 0, "and back by hand");
    ok &= expect(vibeos_bootctl_good(&r, 2) == -1 && vibeos_bootctl_back(&r, 7) == -1, "a slot that is not");
    return ok;
}

/* ---- lives ------------------------------------------------------------------- */

static uint32_t g_rng;

static uint32_t below(uint32_t n) {
    g_rng ^= g_rng << 13;
    g_rng ^= g_rng >> 17;
    g_rng ^= g_rng << 5;
    return g_rng % n;
}

static uint8_t g_copy[2][VIBEOS_BOOTCTL_SIZE];

/* Writes the record, or as much of it as the power allows. 1: all of it. */
static int store(const vibeos_bootctl_t *r, uint32_t spare) {
    uint8_t b[VIBEOS_BOOTCTL_SIZE];
    uint32_t n = below(4u) ? VIBEOS_BOOTCTL_SIZE : below(VIBEOS_BOOTCTL_SIZE);

    vibeos_bootctl_encode(r, b);
    memcpy(g_copy[spare], b, n);
    return n == VIBEOS_BOOTCTL_SIZE;
}

static int test_lives(void) {
    uint32_t seed;

    for (seed = 1; seed <= 400u; seed++) {
        int works[2] = {1, 0};          /* what is in each slot: the test's own knowledge */
        int failed_in_a_row = 0, boots;
        vibeos_bootctl_t r = rec(seed * 0x10000001u, 0, G, 0, E, 0);
        char what[80];

        g_rng = seed;
        memset(g_copy, 0xE7, sizeof(g_copy));
        vibeos_bootctl_encode(&r, g_copy[0]);
        snprintf(what, sizeof(what), "seed %u: ", seed);
        for (boots = 0; boots < 200; boots++) {
            uint32_t spare;
            int changed, slot;

            if (!expect(vibeos_bootctl_pick(g_copy[0], g_copy[1], &r, &spare) == 0, what)) {
                return expect(0, "no record after a cut");
            }
            slot = vibeos_bootctl_choose(&r, &changed);
            if (slot < 0) {
                printf("%s", what);
                return expect(0, "nothing to start");
            }
            if (changed && !store(&r, spare)) {
                continue;               /* the power went in the loader */
            }
            if (!works[slot]) {
                if (++failed_in_a_row > (int)VIBEOS_BOOTCTL_TRIES) {
                    printf("%s", what);
                    return expect(0, "a system that does not start is started for ever");
                }
                continue;
            }
            failed_in_a_row = 0;
            (void)vibeos_bootctl_pick(g_copy[0], g_copy[1], &r, &spare);
            if (vibeos_bootctl_good(&r, (uint32_t)slot) == 0 && !store(&r, spare)) {
                continue;
            }
            if (below(2u) == 0u) {
                (void)vibeos_bootctl_pick(g_copy[0], g_copy[1], &r, &spare);
                if (vibeos_bootctl_begin(&r, (uint32_t)slot) != 0) {
                    continue;
                }
                if (!store(&r, spare)) {
                    continue;
                }
                works[1 - slot] = 0;    /* half written from here */
                if (below(4u) == 0u) {
                    continue;
                }
                works[1 - slot] = below(3u) != 0u;
                (void)vibeos_bootctl_pick(g_copy[0], g_copy[1], &r, &spare);
                if (vibeos_bootctl_try(&r, (uint32_t)slot) == 0) {
                    (void)store(&r, spare);
                }
            }
        }
    }
    return 1;
}

int test_bootctl(void) {
    int ok = test_copies();

    ok &= test_choice();
    ok &= test_calls();
    ok &= test_lives();
    return ok ? 0 : -1;
}
