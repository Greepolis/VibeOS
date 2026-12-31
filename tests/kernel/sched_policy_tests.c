/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Host tests for the scheduling policy. Phase S-P5 of docs/sched/.
 *
 * The plan asks for weights that are *measured* rather than asserted by
 * inspection, and that is what most of this file does: it runs the picker for
 * thousands of ticks and counts who got what. A policy checked by reading it is
 * a policy nobody can change safely.
 */

#include "vibeos/mbz.h"
#include <stdio.h>

#include "vibeos/sched_policy.h"

int test_sched_policy(void);

static int g_fail;

static int expect(int cond, const char *what) {
    if (!cond) {
        printf("FAIL:policy %s\n", what);
        g_fail = 1;
    }
    return cond;
}

#define SLOTS 8u

/* Run the picker for `ticks`, charging one tick to whoever it picks, and count
 * how often each slot ran. This is the whole scheduler loop in four lines,
 * which is the point of the layer being pure. */
static void run(uint64_t runnable, uint32_t ticks, uint32_t cpu,
                uint32_t out_runs[SLOTS]) {
    uint32_t t, i;

    for (i = 0; i < SLOTS; i++) {
        out_runs[i] = 0;
    }
    for (t = 0; t < ticks; t++) {
        int who = vibeos_sched_policy_pick(cpu, runnable);
        if (who < 0) {
            continue;
        }
        out_runs[who]++;
        vibeos_sched_policy_charge((uint32_t)who, 1);
    }
}

int test_sched_policy(void) {
    uint32_t runs[SLOTS];

    g_fail = 0;

    expect(vibeos_sched_policy_init(0) != 0, "zero slots accepted");
    {
        uint64_t before = vibeos_mbz_count(VIBEOS_MBZ_SCHED_ADMIT_REFUSED);
        (void)vibeos_sched_policy_init(4);
        expect(vibeos_sched_policy_admit(9, VIBEOS_SCHED_NORMAL, 0, 0u) != 0 &&
               vibeos_mbz_count(VIBEOS_MBZ_SCHED_ADMIT_REFUSED) == before + 1u,
               "a slot past the table is refused, and counted as sched_admit_refused");
    }
    expect(vibeos_sched_policy_init(VIBEOS_SCHED_MAX_SLOTS + 1u) != 0, "too many slots accepted");
    if (!expect(vibeos_sched_policy_init(SLOTS) == 0, "init refused a sane size")) {
        return -1;
    }

    /* ---- the quantum is a number somebody chose ------------------------- */
    expect(vibeos_sched_policy_quantum(VIBEOS_SCHED_KERNEL) <
           vibeos_sched_policy_quantum(VIBEOS_SCHED_NORMAL),
           "a kernel task does not get a shorter slice than a normal one");
    expect(vibeos_sched_policy_quantum(VIBEOS_SCHED_NORMAL) > 0u, "the normal quantum is zero");

    /* ---- nothing runnable, nothing admitted ----------------------------- */
    expect(vibeos_sched_policy_pick(0, 0ull) < 0, "something was picked from an empty set");
    expect(vibeos_sched_policy_pick(0, 0xFFull) < 0,
           "a slot the policy was never told about was scheduled");

    /* ---- class beats everything ----------------------------------------- *
     *
     * Absolutely, not by a large weight: a runnable kernel task runs before any
     * normal one however long the normal one has waited. That is what makes it
     * a class, and it is the property the kernel's own work depends on. */
    if (!expect(vibeos_sched_policy_admit(0, VIBEOS_SCHED_NORMAL, 0, 0) == 0, "admit 0")) { return -1; }
    if (!expect(vibeos_sched_policy_admit(1, VIBEOS_SCHED_KERNEL, 19, 0) == 0, "admit 1")) { return -1; }
    run(0x3ull, 500, 0, runs);
    expect(runs[1] == 500u, "a kernel task did not take every tick");
    expect(runs[0] == 0u, "a normal task ran while a kernel task was runnable");

    /* And the idle class is genuinely last. */
    if (!expect(vibeos_sched_policy_init(SLOTS) == 0, "re-init")) { return -1; }
    (void)vibeos_sched_policy_admit(0, VIBEOS_SCHED_IDLE, -20, 0);
    (void)vibeos_sched_policy_admit(1, VIBEOS_SCHED_NORMAL, 19, 0);
    run(0x3ull, 300, 0, runs);
    expect(runs[0] == 0u, "an idle task ran while normal work was runnable");
    expect(runs[1] == 300u, "the normal task did not run");
    /* Alone, it runs: idle is a class, not a refusal. */
    run(0x1ull, 10, 0, runs);
    expect(runs[0] == 10u, "an idle task did not run when it was the only one");

    /* ---- equal tasks share equally --------------------------------------- */
    if (!expect(vibeos_sched_policy_init(SLOTS) == 0, "re-init")) { return -1; }
    (void)vibeos_sched_policy_admit(0, VIBEOS_SCHED_NORMAL, 0, 0);
    (void)vibeos_sched_policy_admit(1, VIBEOS_SCHED_NORMAL, 0, 0);
    (void)vibeos_sched_policy_admit(2, VIBEOS_SCHED_NORMAL, 0, 0);
    run(0x7ull, 3000, 0, runs);
    {
        uint32_t lo = runs[0], hi = runs[0], i;
        for (i = 1; i < 3u; i++) {
            if (runs[i] < lo) { lo = runs[i]; }
            if (runs[i] > hi) { hi = runs[i]; }
        }
        expect(hi - lo <= 1u, "three equal tasks did not share within one tick");
    }

    /* ---- weights produce the ratio they promise -------------------------- *
     *
     * Measured, not asserted by inspection. nice 0 against nice 5 is a weight
     * ratio of 102:33, near enough three to one, and what is checked is that
     * the observed ratio lands in a band around it rather than an exact figure
     * - the picker deals in whole ticks. */
    if (!expect(vibeos_sched_policy_init(SLOTS) == 0, "re-init")) { return -1; }
    (void)vibeos_sched_policy_admit(0, VIBEOS_SCHED_NORMAL, 0, 0);
    (void)vibeos_sched_policy_admit(1, VIBEOS_SCHED_NORMAL, 5, 0);
    run(0x3ull, 40000, 0, runs);
    if (expect(runs[1] > 0u, "the less favoured task never ran")) {
        uint32_t ratio_x100 = (runs[0] * 100u) / runs[1];
        /* 102/33 = 3.09. Anything between 2.7 and 3.5 is the weight working;
         * outside that band it is not. */
        expect(ratio_x100 > 270u && ratio_x100 < 350u,
               "nice 0 against nice 5 did not produce roughly a 3:1 share");
    }

    /* The favourable direction, too: nice -5 against nice 0 is 312:102. */
    if (!expect(vibeos_sched_policy_init(SLOTS) == 0, "re-init")) { return -1; }
    (void)vibeos_sched_policy_admit(0, VIBEOS_SCHED_NORMAL, -5, 0);
    (void)vibeos_sched_policy_admit(1, VIBEOS_SCHED_NORMAL, 0, 0);
    run(0x3ull, 40000, 0, runs);
    if (expect(runs[1] > 0u, "the nice-0 task never ran against a favoured one")) {
        uint32_t ratio_x100 = (runs[0] * 100u) / runs[1];
        expect(ratio_x100 > 260u && ratio_x100 < 350u,
               "nice -5 against nice 0 did not produce roughly a 3:1 share");
    }

    /* ---- nobody starves --------------------------------------------------- *
     *
     * The strong version: even at the extremes of the range, the least
     * favoured task must run. A weighted queue promises nothing about equality,
     * only that nobody is left behind indefinitely, so this is the property
     * worth asserting and the ratio above is the one worth measuring. */
    if (!expect(vibeos_sched_policy_init(SLOTS) == 0, "re-init")) { return -1; }
    (void)vibeos_sched_policy_admit(0, VIBEOS_SCHED_NORMAL, -20, 0);
    (void)vibeos_sched_policy_admit(1, VIBEOS_SCHED_NORMAL, 19, 0);
    run(0x3ull, 100000, 0, runs);
    expect(runs[1] > 0u, "the most-niced task starved against the least");
    expect(vibeos_sched_policy_max_lag(0x3ull) < 100000ull,
           "virtual time diverged without bound");

    /* ---- a new task starts level, not at zero ---------------------------- *
     *
     * Admitting at zero would hand every newly created task the whole machine
     * until it caught up - not a subtle unfairness but a fork bomb that needs
     * no malice. */
    if (!expect(vibeos_sched_policy_init(SLOTS) == 0, "re-init")) { return -1; }
    (void)vibeos_sched_policy_admit(0, VIBEOS_SCHED_NORMAL, 0, 0);
    run(0x1ull, 5000, 0, runs);
    (void)vibeos_sched_policy_admit(1, VIBEOS_SCHED_NORMAL, 0, 0);
    expect(vibeos_sched_policy_vruntime(1) == vibeos_sched_policy_vruntime(0),
           "a new task was admitted behind the others rather than level");
    run(0x3ull, 1000, 0, runs);
    expect(runs[0] > 400u && runs[1] > 400u,
           "a newly admitted task took the machine from the incumbent");

    /* ---- renicing does not reset history --------------------------------- */
    if (!expect(vibeos_sched_policy_init(SLOTS) == 0, "re-init")) { return -1; }
    (void)vibeos_sched_policy_admit(0, VIBEOS_SCHED_NORMAL, 0, 0);
    vibeos_sched_policy_charge(0, 1000);
    {
        uint64_t before = vibeos_sched_policy_vruntime(0);
        expect(vibeos_sched_policy_set_nice(0, -20) == 0, "renice refused");
        expect(vibeos_sched_policy_vruntime(0) == before,
               "renicing reset the task's history, which is the machine for free");
        expect(vibeos_sched_policy_nice(0) == -20, "the new nice was not recorded");
    }
    expect(vibeos_sched_policy_set_nice(0, 20) != 0, "a nice past the maximum was accepted");
    expect(vibeos_sched_policy_set_nice(0, -21) != 0, "a nice past the minimum was accepted");

    /* ---- affinity: a pinned task never appears elsewhere ------------------ */
    if (!expect(vibeos_sched_policy_init(SLOTS) == 0, "re-init")) { return -1; }
    (void)vibeos_sched_policy_admit(0, VIBEOS_SCHED_NORMAL, 0, 1u << 2);  /* cpu 2 only */
    (void)vibeos_sched_policy_admit(1, VIBEOS_SCHED_NORMAL, 0, 0);        /* anywhere   */
    {
        uint32_t cpu;
        for (cpu = 0; cpu < 4u; cpu++) {
            run(0x3ull, 200, cpu, runs);
            if (cpu != 2u) {
                expect(runs[0] == 0u, "a pinned task ran on a core it was not pinned to");
            }
        }
        run(0x1ull, 5, 1, runs);
        expect(runs[0] == 0u, "a pinned task ran on the wrong core when alone");
        expect(vibeos_sched_policy_pick(1, 0x1ull) < 0,
               "the picker returned a task that may not run here");
        expect(vibeos_sched_policy_pick(2, 0x1ull) == 0,
               "the picker refused a task on the core it is pinned to");
    }

    /* ---- forgetting a slot removes it ------------------------------------ */
    vibeos_sched_policy_forget(0);
    expect(vibeos_sched_policy_pick(2, 0x1ull) < 0, "a forgotten slot was still scheduled");
    expect(vibeos_sched_policy_set_nice(0, 0) != 0, "a forgotten slot accepted a renice");

    /* ---- a higher class preempts a lower one (M-035) --------------------- */
    if (!expect(vibeos_sched_policy_init(SLOTS) == 0, "re-init for preemption")) { return -1; }
    (void)vibeos_sched_policy_admit(0, VIBEOS_SCHED_NORMAL, 0, 0);
    (void)vibeos_sched_policy_admit(1, VIBEOS_SCHED_KERNEL, 0, 0);
    (void)vibeos_sched_policy_admit(2, VIBEOS_SCHED_IDLE, 0, 0);
    (void)vibeos_sched_policy_admit(3, VIBEOS_SCHED_NORMAL, -10, 0);
    expect(vibeos_sched_policy_should_preempt(0, 0, 1ull << 1) == 1,
           "a KERNEL task did not preempt a running NORMAL one");   /* the defect */
    expect(vibeos_sched_policy_should_preempt(0, 2, 1ull << 0) == 1,
           "a NORMAL task did not preempt IDLE");
    expect(vibeos_sched_policy_should_preempt(0, 2, 1ull << 1) == 1,
           "a KERNEL task did not preempt IDLE");
    expect(vibeos_sched_policy_should_preempt(0, 1, (1ull << 0) | (1ull << 2)) == 0,
           "something preempted the top class");
    expect(vibeos_sched_policy_should_preempt(0, 0, 1ull << 2) == 0,
           "IDLE preempted NORMAL");
    expect(vibeos_sched_policy_should_preempt(0, 0, 1ull << 3) == 0,
           "a better-weighted task in the SAME class preempted mid-slice");
    expect(vibeos_sched_policy_should_preempt(0, 0, 0ull) == 0,
           "preempted with nothing else runnable");
    /* The adopted kernel task is never admitted to the policy. It is NORMAL, as
     * policy_class says - not "unknown, so preempt it", which made it lose the
     * core every tick and broke the quantum. */
    expect(vibeos_sched_policy_should_preempt(0, 6, 1ull << 2) == 0,
           "an unadmitted slot was preempted by IDLE");
    expect(vibeos_sched_policy_should_preempt(0, 6, 1ull << 1) == 1,
           "an unadmitted slot (NORMAL) was not preempted by KERNEL");

    /* ---- REALTIME (docs/abi/ L6 step 2) ------------------------------------ *
     *
     * Linux's SCHED_FIFO and SCHED_RR: above every NORMAL task, below the
     * kernel's, and inside the class ordered by a priority before anything
     * else. */
    if (!expect(vibeos_sched_policy_init(SLOTS) == 0, "re-init for REALTIME")) { return -1; }
    (void)vibeos_sched_policy_admit(0, VIBEOS_SCHED_NORMAL, -20, 0);
    (void)vibeos_sched_policy_admit(1, VIBEOS_SCHED_NORMAL, 19, 0);
    (void)vibeos_sched_policy_admit(2, VIBEOS_SCHED_NORMAL, 0, 0);
    (void)vibeos_sched_policy_admit(3, VIBEOS_SCHED_KERNEL, 0, 0);
    expect(vibeos_sched_policy_set_class(1, VIBEOS_SCHED_REALTIME, 0) != 0 &&
           vibeos_sched_policy_set_class(1, VIBEOS_SCHED_REALTIME, 100) != 0 &&
           vibeos_sched_policy_set_class(1, VIBEOS_SCHED_NORMAL, 5) != 0,
           "a priority outside 1-99 for REALTIME, or any for another class, is refused");
    expect(vibeos_sched_policy_set_class(1, VIBEOS_SCHED_KERNEL, 0) != 0,
           "a program cannot ask for the kernel's class");
    expect(vibeos_sched_policy_set_class(9, VIBEOS_SCHED_REALTIME, 5) != 0,
           "a slot the policy does not know is refused");
    expect(vibeos_sched_policy_set_class(1, VIBEOS_SCHED_REALTIME, 5) == 0 &&
           vibeos_sched_policy_class(1) == VIBEOS_SCHED_REALTIME && vibeos_sched_policy_rt_prio(1) == 5u,
           "a slot moves to REALTIME with its priority");
    expect(vibeos_sched_policy_pick(0, 0x7ull) == 1,
           "a REALTIME task runs before NORMAL ones, whatever their nice");
    expect(vibeos_sched_policy_pick(0, 0xFull) == 3, "and after the kernel's");
    expect(vibeos_sched_policy_set_class(2, VIBEOS_SCHED_REALTIME, 50) == 0 &&
           vibeos_sched_policy_pick(0, 0x7ull) == 2,
           "a higher real-time priority runs first");
    vibeos_sched_policy_charge(2, 100000ull);
    expect(vibeos_sched_policy_pick(0, 0x7ull) == 2,
           "however much it has run: a priority is not a weight");
    expect(vibeos_sched_policy_should_preempt(0, 1, 1ull << 2) == 1,
           "a higher real-time priority preempts a lower one");
    expect(vibeos_sched_policy_should_preempt(0, 2, 1ull << 1) == 0,
           "a lower one does not preempt a higher one");
    expect(vibeos_sched_policy_should_preempt(0, 0, 1ull << 1) == 1,
           "REALTIME preempts NORMAL");
    expect(vibeos_sched_policy_quantum(VIBEOS_SCHED_REALTIME) == 10u,
           "the REALTIME slice is SCHED_RR's 100 ms");
    {
        /* Back to NORMAL: its virtual time starts at the class's floor - slot
         * 0's, the one NORMAL slot left - not at whatever it carried, so it
         * neither owns the class nor is shut out of it. */
        vibeos_sched_policy_charge(0, 500ull);
        expect(vibeos_sched_policy_set_class(2, VIBEOS_SCHED_NORMAL, 0) == 0 &&
               vibeos_sched_policy_rt_prio(2) == 0u &&
               vibeos_sched_policy_vruntime(2) == vibeos_sched_policy_vruntime(0),
               "a slot leaving REALTIME starts at NORMAL's floor, not at what it ran up");
    }
    expect(vibeos_sched_policy_set_affinity(1, 0x4u) == 0 && vibeos_sched_policy_allows(1, 2) &&
           !vibeos_sched_policy_allows(1, 0) && vibeos_sched_policy_allows(~0u, 0),
           "a pinned slot is allowed on its own core alone, and one nobody admitted anywhere");
    expect(vibeos_sched_policy_set_affinity(1, 0x4u) == 0 && vibeos_sched_policy_affinity(1) == 0x4u,
           "the affinity set is the affinity read back");

    /* ---- a task moved to new cores is placed with them -------------------- */
    if (!expect(vibeos_sched_policy_init(SLOTS) == 0, "re-init for placement")) { return -1; }
    (void)vibeos_sched_policy_admit(0, VIBEOS_SCHED_NORMAL, 0, 0);
    (void)vibeos_sched_policy_admit(1, VIBEOS_SCHED_NORMAL, 0, 0);
    (void)vibeos_sched_policy_admit(2, VIBEOS_SCHED_NORMAL, 0, 1u << 3);   /* elsewhere */
    vibeos_sched_policy_charge(0, 900ull);   /* the one being moved: it has run a lot */
    vibeos_sched_policy_charge(1, 100ull);
    (void)vibeos_sched_policy_set_affinity(0, 1u << 1);
    expect(vibeos_sched_policy_pick(1, 0x3ull) == 1,
           "pinned to core 1 with more run than the others, it waits behind them there");
    vibeos_sched_policy_place(0, 1u << 1, 0x7ull);
    expect(vibeos_sched_policy_vruntime(0) == vibeos_sched_policy_vruntime(1) &&
               vibeos_sched_policy_pick(1, 0x3ull) == 0,
           "placed, it starts at the lowest of what core 1 may run, and is picked there");
    vibeos_sched_policy_charge(0, 10ull);
    {
        uint64_t before = vibeos_sched_policy_vruntime(0);

        vibeos_sched_policy_place(0, 1u << 1, 0x1ull);
        expect(vibeos_sched_policy_vruntime(0) == before,
               "with nobody else runnable there, nothing to be placed against: unchanged");
        vibeos_sched_policy_charge(1, 1000ull);
        vibeos_sched_policy_place(0, 1u << 1, 0x3ull);
        expect(vibeos_sched_policy_vruntime(0) == before,
               "and a placement never raises a task's time");
    }

    /* ---- a waiter rejoins near the others, not behind its own history ----- */
    if (!expect(vibeos_sched_policy_init(SLOTS) == 0, "re-init for rejoin")) { return -1; }
    (void)vibeos_sched_policy_admit(0, VIBEOS_SCHED_NORMAL, 0, 0);
    (void)vibeos_sched_policy_admit(1, VIBEOS_SCHED_NORMAL, 0, 0);
    (void)vibeos_sched_policy_admit(2, VIBEOS_SCHED_NORMAL, 0, 0);
    (void)vibeos_sched_policy_admit(3, VIBEOS_SCHED_IDLE, 19, 0);
    vibeos_sched_policy_charge(0, 1363ull);   /* FCMDT's history in WO-116 */
    vibeos_sched_policy_charge(1, 10ull);
    vibeos_sched_policy_charge(2, 20ull);
    expect(vibeos_sched_policy_pick(0, 0x7ull) == 1, "with its history, the waiter is picked last");
    vibeos_sched_policy_charge(1, 3ull);      /* above the floor, or the floor would answer (M-426) */
    vibeos_sched_policy_charge(2, 3ull);
    vibeos_sched_policy_rejoin(0, 0xFull, 5ull);
    expect(vibeos_sched_policy_vruntime(0) == vibeos_sched_policy_vruntime(1) + 5ull * 1024ull,
           "rejoining, it is the lowest of its class plus the allowance - another class is not counted");
    vibeos_sched_policy_charge(1, 10ull);
    vibeos_sched_policy_charge(2, 10ull);
    expect(vibeos_sched_policy_pick(0, 0x7ull) == 0,
           "and once the others have run their allowance, it is picked");
    {
        uint64_t before = vibeos_sched_policy_vruntime(1);

        vibeos_sched_policy_rejoin(1, 0x7ull, 5ull);
        expect(vibeos_sched_policy_vruntime(1) == before, "a rejoin never raises a task's time");
        vibeos_sched_policy_rejoin(1, 0x2ull, 0ull);
        expect(vibeos_sched_policy_vruntime(1) == before,
               "with nobody else runnable, nothing to rejoin against: unchanged");
    }
    /* At its own weight (M-168): a nice 19 waiter rejoins further ahead than a
     * nice 0 one, so a hog that sleeps a tick does not come back level. */
    if (!expect(vibeos_sched_policy_init(SLOTS) == 0, "re-init for a weighted rejoin")) { return -1; }
    (void)vibeos_sched_policy_admit(0, VIBEOS_SCHED_NORMAL, 0, 0);
    (void)vibeos_sched_policy_admit(1, VIBEOS_SCHED_NORMAL, 19, 0);
    (void)vibeos_sched_policy_admit(2, VIBEOS_SCHED_NORMAL, 0, 0);
    vibeos_sched_policy_charge(0, 5000ull);
    vibeos_sched_policy_charge(1, 5000ull);
    vibeos_sched_policy_rejoin(0, 0x7ull, 5ull);
    vibeos_sched_policy_rejoin(1, 0x7ull, 5ull);
    expect(vibeos_sched_policy_vruntime(1) > vibeos_sched_policy_vruntime(0) &&
               vibeos_sched_policy_pick(0, 0x3ull) == 0,
           "a nice 19 waiter rejoins behind a nice 0 one, and is picked after it");

    /* M-162: a task blocked since the start is present with virtual time 0.
     * It must not be where a new task is admitted, nor own the class when it
     * wakes. Slot 0 blocks (never runnable), slot 1 runs 200 ticks. */
    if (!expect(vibeos_sched_policy_init(SLOTS) == 0, "re-init for the floor")) { return -1; }
    (void)vibeos_sched_policy_admit(0, VIBEOS_SCHED_NORMAL, 0, 0);
    (void)vibeos_sched_policy_admit(1, VIBEOS_SCHED_NORMAL, 0, 0);
    run(0x2ull, 200u, 0u, runs);
    (void)vibeos_sched_policy_admit(2, VIBEOS_SCHED_NORMAL, 0, 0);
    expect(vibeos_sched_policy_vruntime(2) + 2ull * 1024ull >= vibeos_sched_policy_vruntime(1),
           "a new task is admitted at the floor of what ran, not at a blocked task's time");
    /* Slot 0 wakes: it may run first, but for no more than about a quantum
     * before slot 1 gets the core again. */
    run(0x7ull, 30u, 0u, runs);
    expect(runs[1] >= 5u,
           "a task back from a long block does not own the class until it catches up");

    /* M-352: three tasks held to core 1 while core 0's one runs alone. Core 0
     * moves the floor on faster than three can share a core, so each pick finds
     * all of them a slice behind it and brings them level: the lowest slot won
     * every time, and the others never ran. */
    if (!expect(vibeos_sched_policy_init(SLOTS) == 0, "re-init for the shared core")) { return -1; }
    {
        uint32_t i, round, got[3] = {0, 0, 0};

        for (i = 0; i < 3u; i++) {
            (void)vibeos_sched_policy_admit(i, VIBEOS_SCHED_NORMAL, 0, 0x2u);
        }
        (void)vibeos_sched_policy_admit(3, VIBEOS_SCHED_NORMAL, 0, 0x1u);
        vibeos_sched_policy_charge(3, 100u);
        for (round = 0; round < 60u; round++) {
            int who = vibeos_sched_policy_pick(1, 0xFull);

            vibeos_sched_policy_charge(3, 5u);
            (void)vibeos_sched_policy_pick(0, 0xFull);
            if (who >= 0 && who < 3) {
                got[who]++;
                vibeos_sched_policy_charge((uint32_t)who, 5u);
            }
        }
        expect(got[0] >= 15u && got[1] >= 15u && got[2] >= 15u,
               "tasks sharing a core behind the floor do not take turns");
    }

    /* M-426: two waiters that look again at every tick, two whose holds end now
     * and then and that look for no time at all, and a task nine ticks ahead of
     * them. It is behind them, not shut out. */
    if (!expect(vibeos_sched_policy_init(SLOTS) == 0, "re-init for the waiters")) { return -1; }
    {
        uint32_t i, t, ran = 0;

        for (i = 0; i < 5u; i++) {
            (void)vibeos_sched_policy_admit(i, VIBEOS_SCHED_NORMAL, 0, 0);
        }
        for (i = 0; i < 5u; i++) {
            vibeos_sched_policy_charge(i, i == 4u ? 114u : 105u);
        }
        (void)vibeos_sched_policy_pick(0, 0x1ull);   /* the floor, where the waiters are */
        for (t = 0; t < 1000u; t++) {
            uint64_t held = t % 5u == 0u ? 0xCull : 0ull;
            int who;

            while (held != 0u && (who = vibeos_sched_policy_pick(0, held)) >= 0) {
                held &= ~(1ull << who);
                vibeos_sched_policy_rejoin((uint32_t)who, 0x1Full & ~(1ull << who), 5u);
            }
            who = vibeos_sched_policy_pick(0, 0x13ull);
            if (who < 0) {
                break;
            }
            vibeos_sched_policy_charge((uint32_t)who, 1u);
            if (who == 4) {
                ran++;
            } else {
                vibeos_sched_policy_rejoin((uint32_t)who, 0x1Full & ~(1ull << who), 5u);
            }
        }
        expect(ran >= 200u, "waiters that look again all the time shut a working task out");
    }

    /* A slot past the sixty-fourth is one like any other (M-201). */
    if (!expect(vibeos_sched_policy_init(VIBEOS_SCHED_MAX_SLOTS) == 0, "every slot there is")) { return -1; }
    (void)vibeos_sched_policy_admit(3, VIBEOS_SCHED_NORMAL, 0, 0);
    (void)vibeos_sched_policy_admit(67, VIBEOS_SCHED_KERNEL, 0, 0);
    (void)vibeos_sched_policy_admit(VIBEOS_SCHED_MAX_SLOTS - 1u, VIBEOS_SCHED_NORMAL, 0, 0);
    vibeos_sched_policy_charge(3, 100u);
    expect(vibeos_sched_policy_pick(0, VIBEOS_SLOT_BIT(3) | VIBEOS_SLOT_BIT(67)) == 67 &&
               vibeos_sched_policy_pick(0, VIBEOS_SLOT_BIT(3) | VIBEOS_SLOT_BIT(127)) == 127 &&
               vibeos_sched_policy_pick(0, VIBEOS_SLOT_BIT(3)) == 3 &&
               vibeos_sched_policy_should_preempt(0, 3, VIBEOS_SLOT_BIT(67)) == 1,
           "a slot past the sixty-fourth is picked, and is not the one sixty-four before it");

    return g_fail ? -1 : 0;
}
