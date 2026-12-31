/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Which of several correct choices to make. Phase S-P5 of docs/sched/.
 *
 * A pure function of state the caller supplies. No task table, no lock, no
 * clock - so every rule here is decided by a host test rather than by watching
 * a boot and forming an impression, which is the only way a policy can be
 * argued about at all.
 */

#include "vibeos/mbz.h"
#include "vibeos/sched_policy.h"

typedef struct {
    uint64_t vruntime;
    uint64_t picked;        /* g_picks when it was last picked, 0 for never */
    uint32_t cpu_mask;      /* 0 means anywhere */
    uint16_t weight;
    uint8_t cls;
    uint8_t present;
    int8_t nice;
    uint8_t rt_prio;        /* REALTIME's order inside the class; 0 elsewhere */
} policy_task_t;

/* quota: none - one entry per task slot, which the task table bounds. */
static policy_task_t g_task[VIBEOS_SCHED_MAX_SLOTS];
static uint64_t g_charged;
static uint64_t g_picks;
static uint32_t g_slots;

/* Each class's floor: the virtual time of the last task picked in it, never
 * moving back - Linux's min_vruntime (M-162).
 *
 * The floor used to be the smallest virtual time of any task *present*, and a
 * task blocked for a minute is present with a minute-old time. So under a
 * stream of forks every child was admitted at the shell's or init's ancient
 * time, the waiters rejoining behind it (vibeos_sched_policy_rejoin) were
 * pulled down to it, and a worker that had run was left above the whole pack
 * for as long as the forks went on: the Windows build's tokio threads READY
 * for five seconds at 0x10800 while four waiters cycled at 0xc000 (STARVED,
 * .boot-evidence/par-group-mttcg). Present is not runnable; picked is. */
static uint64_t g_floor[VIBEOS_SCHED_CLASS_COUNT];

/* nice -> weight, as a table rather than a formula.
 *
 * A formula would have to be commented with an example anyway, and the property
 * that matters - each step of nice is about 25% more or less CPU, so the range
 * spans roughly a factor of a thousand - is readable here and is not readable
 * in an expression. The numbers are Linux's, because the shape is well
 * understood and inventing a different curve would mean inventing the argument
 * for it too.
 */
static const uint16_t g_weight[40] = {
    /* -20 */ 8875, 7100, 5680, 4544, 3635,
    /* -15 */ 2908, 2326, 1861, 1489, 1191,
    /* -10 */  953,  762,  610,  488,  390,
    /*  -5 */  312,  250,  200,  160,  128,
    /*   0 */  102,   82,   66,   52,   42,
    /*   5 */   33,   27,   21,   17,   14,
    /*  10 */   11,    9,    7,    6,    5,
    /*  15 */    4,    3,    2,    2,    1,
};

/* The reference: nice 0. A tick charged to a nice-0 task advances its virtual
 * time by exactly one tick, which keeps the units readable. */
#define WEIGHT_BASE 102u

/* Virtual time is fixed point, and it has to be.
 *
 * The first version advanced it by (ticks * WEIGHT_BASE) / weight in whole
 * units. For any task more favoured than nice 0 the weight exceeds the base, so
 * that division truncates to zero: a nice -5 task accumulated no virtual time
 * at all, always held the smallest, and ran forever. Not a rounding error - a
 * total starvation of everything else, and the host test found it on its first
 * run.
 *
 * Ten bits of fraction makes the smallest step (nice -20, weight 8875) come out
 * at 11 rather than 0, and the largest (nice 19, weight 1) at 104448 - so a
 * hundred thousand ticks stays four orders of magnitude clear of a 64-bit
 * overflow. */
#define VRUNTIME_SCALE 1024ull

/* Moves with every change should_preempt could see - a class, a priority,
 * an affinity, a slot admitted or forgotten (#90). */
static uint64_t g_policy_gen;

uint64_t vibeos_sched_policy_generation(void) {
    return __atomic_load_n(&g_policy_gen, __ATOMIC_ACQUIRE);
}

static void policy_moved(void) {
    (void)__atomic_add_fetch(&g_policy_gen, 1ull, __ATOMIC_ACQ_REL);
}

uint32_t vibeos_sched_policy_quantum(vibeos_sched_class_t cls) {
    switch (cls) {
        /* Short: a kernel task is expected to finish or block quickly, and
         * holding a core while it does not is worse than switching. */
        case VIBEOS_SCHED_KERNEL: return 2u;
        /* Linux's SCHED_RR slice is 100 ms; sched_rr_get_interval reports
         * this one, so it is Linux's number at 100 Hz. */
        case VIBEOS_SCHED_REALTIME: return 10u;
        /* Long enough that the switch is not most of the work. At 100 Hz this
         * is 50 ms, which is a scheduling decision and now says so. */
        case VIBEOS_SCHED_NORMAL: return 5u;
        /* An idle task is preempted the moment anything else is runnable, so
         * its quantum only bounds how long a core stays idle when work has
         * appeared but no timer has fired. */
        case VIBEOS_SCHED_IDLE:   return 1u;
        default:                  return 5u;
    }
}

static int slot_ok(uint32_t slot) {
    return slot < g_slots && g_task[slot].present;
}

int vibeos_sched_policy_init(uint32_t slots) {
    policy_moved();
    uint32_t i;

    if (slots == 0u || slots > VIBEOS_SCHED_MAX_SLOTS) {
        return -1;
    }
    for (i = 0; i < VIBEOS_SCHED_MAX_SLOTS; i++) {
        g_task[i].vruntime = 0;
        g_task[i].picked = 0;
        g_task[i].cpu_mask = 0;
        g_task[i].weight = WEIGHT_BASE;
        g_task[i].cls = (uint8_t)VIBEOS_SCHED_NORMAL;
        g_task[i].present = 0;
        g_task[i].nice = 0;
    }
    for (i = 0; i < (uint32_t)VIBEOS_SCHED_CLASS_COUNT; i++) {
        g_floor[i] = 0;
    }
    g_slots = slots;
    return 0;
}

/* A new task starts at the smallest virtual time in its class, not at zero.
 *
 * Starting at zero would hand every newly created task the whole machine until
 * it caught up with everybody else - which is not a subtle unfairness, it is a
 * fork bomb that needs no malice. Starting level is the standard answer and it
 * is the one property of admission worth testing. */
static uint64_t class_floor(uint8_t cls) {
    uint64_t lowest = 0;
    int found = 0;
    uint32_t i;

    for (i = 0; i < g_slots; i++) {
        if (!g_task[i].present || g_task[i].cls != cls) {
            continue;
        }
        if (!found || g_task[i].vruntime < lowest) {
            lowest = g_task[i].vruntime;
            found = 1;
        }
    }
    /* Never below what has already been picked: a long-blocked task is
     * present and holds the minimum, and is not where a new task belongs. */
    if (cls < (uint8_t)VIBEOS_SCHED_CLASS_COUNT && lowest < g_floor[cls]) {
        lowest = g_floor[cls];
    }
    return lowest;
}

int vibeos_sched_policy_admit(uint32_t slot, vibeos_sched_class_t cls, int nice,
                        uint32_t cpu_mask) {
    policy_moved();
    uint64_t floor;

    /* A slot past the table is a policy nobody sized - or never initialised,
     * which is what the machine ran with from the day this layer was written
     * until docs/abi/ L2 step 4: every admission refused, every refusal
     * ignored, and the picker falling back to round robin on every tick. A
     * refusal of this kind is counted, must be zero, so it cannot be quiet
     * again. */
    if (slot >= g_slots) {
        vibeos_mbz_hit(VIBEOS_MBZ_SCHED_ADMIT_REFUSED, slot);
        return -1;
    }
    if ((uint32_t)cls >= (uint32_t)VIBEOS_SCHED_CLASS_COUNT) {
        return -1;
    }
    if (nice < VIBEOS_NICE_MIN || nice > VIBEOS_NICE_MAX) {
        return -1;
    }
    floor = class_floor((uint8_t)cls);
    g_task[slot].cls = (uint8_t)cls;
    g_task[slot].nice = (int8_t)nice;
    g_task[slot].weight = g_weight[nice - VIBEOS_NICE_MIN];
    g_task[slot].cpu_mask = cpu_mask;
    g_task[slot].vruntime = floor;
    g_task[slot].picked = 0;
    g_task[slot].rt_prio = 0;
    g_task[slot].present = 1;
    return 0;
}

int vibeos_sched_policy_set_class(uint32_t slot, vibeos_sched_class_t cls, uint32_t rt_prio) {
    policy_moved();
    if (!slot_ok(slot) || cls == VIBEOS_SCHED_KERNEL ||
        (uint32_t)cls >= (uint32_t)VIBEOS_SCHED_CLASS_COUNT) {
        return -1;
    }
    if (cls == VIBEOS_SCHED_REALTIME ? (rt_prio < 1u || rt_prio > VIBEOS_SCHED_RT_PRIO_MAX)
                                     : rt_prio != 0u) {
        return -1;
    }
    if (g_task[slot].cls != (uint8_t)cls) {
        /* Taken out of the old class before the floor of the new one is
         * read, so that the floor is the others'. */
        g_task[slot].present = 0;
        g_task[slot].vruntime = class_floor((uint8_t)cls);
        g_task[slot].cls = (uint8_t)cls;
        g_task[slot].present = 1;
    }
    g_task[slot].rt_prio = (uint8_t)rt_prio;
    return 0;
}

uint32_t vibeos_sched_policy_rt_prio(uint32_t slot) {
    return slot_ok(slot) ? g_task[slot].rt_prio : 0u;
}

void vibeos_sched_policy_forget(uint32_t slot) {
    policy_moved();
    if (slot < g_slots) {
        g_task[slot].present = 0;
    }
}

int vibeos_sched_policy_set_nice(uint32_t slot, int nice) {
    if (!slot_ok(slot) || nice < VIBEOS_NICE_MIN || nice > VIBEOS_NICE_MAX) {
        return -1;
    }
    /* The weight changes; the virtual time does not. Re-basing it would let a
     * task reset its own history by renicing, which is a way to get the machine
     * for free. */
    g_task[slot].nice = (int8_t)nice;
    g_task[slot].weight = g_weight[nice - VIBEOS_NICE_MIN];
    return 0;
}

vibeos_sched_class_t vibeos_sched_policy_class(uint32_t slot) {
    /* No `!g_task` here. It is an array, so its address is never null, and gcc
     * says so under -Waddress in the Debug build: a guard that cannot fail
     * reads as a check and is not one. slot_ok is what every other accessor in
     * this file uses, and it checks the thing that can actually be wrong. */
    if (!slot_ok(slot)) {
        return VIBEOS_SCHED_NORMAL;
    }
    return (vibeos_sched_class_t)g_task[slot].cls;
}

int vibeos_sched_policy_nice(uint32_t slot) {
    return slot_ok(slot) ? (int)g_task[slot].nice : 0;
}

int vibeos_sched_policy_set_affinity(uint32_t slot, uint32_t cpu_mask) {
    policy_moved();
    if (!slot_ok(slot)) {
        return -1;
    }
    g_task[slot].cpu_mask = cpu_mask;
    return 0;
}

void vibeos_sched_policy_place(uint32_t slot, uint32_t cpu_mask, vibeos_slot_set_t runnable) {
    uint64_t lowest = 0, mine;
    uint32_t i;
    int found = 0;

    if (!slot_ok(slot) || cpu_mask == 0u) {
        return;
    }
    for (i = 0; i < g_slots; i++) {
        uint32_t theirs = g_task[i].cpu_mask;

        if (i == slot || (runnable & VIBEOS_SLOT_BIT(i)) == 0u || !g_task[i].present ||
            g_task[i].cls != g_task[slot].cls || (theirs != 0u && (theirs & cpu_mask) == 0u)) {
            continue;
        }
        if (!found || g_task[i].vruntime < lowest) {
            lowest = g_task[i].vruntime;
            found = 1;
        }
    }
    mine = __atomic_load_n(&g_task[slot].vruntime, __ATOMIC_RELAXED);
    if (found && mine > lowest) {
        __atomic_store_n(&g_task[slot].vruntime, lowest, __ATOMIC_RELAXED);
    }
}

void vibeos_sched_policy_rejoin(uint32_t slot, vibeos_slot_set_t runnable, uint64_t allowance_ticks) {
    uint64_t lowest = 0, cap;
    uint32_t i;
    int found = 0;

    if (!slot_ok(slot)) {
        return;
    }
    for (i = 0; i < g_slots; i++) {
        if (i == slot || (runnable & VIBEOS_SLOT_BIT(i)) == 0u || !g_task[i].present ||
            g_task[i].cls != g_task[slot].cls) {
            continue;
        }
        if (!found || g_task[i].vruntime < lowest) {
            lowest = g_task[i].vruntime;
            found = 1;
        }
    }
    if (!found) {
        return;
    }
    /* Or above the floor, where that is higher. A waiter back from a hold is a
     * quantum below the floor, and one allowance above it is the floor exactly:
     * with some of those about, two waiters that look again all the time were put
     * back to the floor at each rejoin, no pick was above it, it stopped, and a
     * task a few ticks ahead of it never ran again. It held another process's
     * memory, and `pidof` waited for that with /proc and a core of its own
     * (M-426). */
    if (g_task[slot].cls < (uint8_t)VIBEOS_SCHED_CLASS_COUNT && lowest < g_floor[g_task[slot].cls]) {
        lowest = g_floor[g_task[slot].cls];
    }
    /* In the task's own ticks, weighted as its charge is: what a waiter may
     * stay ahead by is a bound on how long it waits to look again, and a nice
     * 19 task's tick counts for more than a nice 0 one's. Counted in nice-0
     * ticks, a nice 19 hog that slept one tick came back level with everybody
     * at every rejoin, and nice stopped meaning anything for it (M-168). */
    cap = lowest + (allowance_ticks * (uint64_t)WEIGHT_BASE * VRUNTIME_SCALE) / (uint64_t)g_task[slot].weight;
    if (__atomic_load_n(&g_task[slot].vruntime, __ATOMIC_RELAXED) > cap) {
        __atomic_store_n(&g_task[slot].vruntime, cap, __ATOMIC_RELAXED);
    }
}

uint32_t vibeos_sched_policy_affinity(uint32_t slot) {
    return slot_ok(slot) ? g_task[slot].cpu_mask : 0u;
}

void vibeos_sched_policy_charge(uint32_t slot, uint64_t ticks) {
    if (!slot_ok(slot) || ticks == 0ull) {
        return;
    }
    /* Weighted: a favourable nice makes a tick count for less, so a favoured
     * task's virtual time advances more slowly and the picker returns to it
     * sooner. That is the whole of the fairness rule; everything else is
     * bookkeeping around it.
     *
     * Atomic, because the machine charges from every core's tick without the
     * scheduler's lock - the tick's fast path takes no lock - while the picker
     * reads under it. A reader sees the virtual time before or after a tick,
     * never a torn one. */
    __atomic_add_fetch(&g_task[slot].vruntime,
                       (ticks * (uint64_t)WEIGHT_BASE * VRUNTIME_SCALE) / (uint64_t)g_task[slot].weight,
                       __ATOMIC_RELAXED);
    __atomic_add_fetch(&g_charged, ticks, __ATOMIC_RELAXED);
}

/* Ticks charged, ever: the boot gate asserts it moved, because a policy that
 * is never charged picks by slot number (L2 step 4). */
uint64_t vibeos_sched_policy_charged(void) {
    return __atomic_load_n(&g_charged, __ATOMIC_RELAXED);
}

static int may_run_here(uint32_t slot, uint32_t cpu) {
    uint32_t mask = g_task[slot].cpu_mask;
    return mask == 0u || (mask & (1u << (cpu & 31u))) != 0u;
}

int vibeos_sched_policy_allows(uint32_t slot, uint32_t cpu) {
    return !slot_ok(slot) || may_run_here(slot, cpu);
}

int vibeos_sched_policy_pick(uint32_t cpu, vibeos_slot_set_t runnable) {
    uint32_t i;
    int best = -1;

    for (; runnable != 0u; runnable &= runnable - 1u) {
        i = vibeos_slot_first(runnable);
        if (i >= g_slots) {
            break;
        }
        /* A slot the policy has never been told about is skipped even though
         * the caller says it is runnable. Scheduling something it knows nothing
         * about would mean charging it nothing and preferring it forever. */
        if (!g_task[i].present || !may_run_here(i, cpu)) {
            continue;
        }
        /* Back from a long wait: no more than one quantum behind the floor.
         * Without it a task that slept a minute owns the class for a minute
         * when it wakes, which is the starvation the floor exists to stop,
         * arriving from the other side (M-162). */
        if (g_task[i].cls < (uint8_t)VIBEOS_SCHED_CLASS_COUNT) {
            uint64_t lag = (uint64_t)vibeos_sched_policy_quantum((vibeos_sched_class_t)g_task[i].cls) *
                           VRUNTIME_SCALE;
            uint64_t fl = g_floor[g_task[i].cls];
            uint64_t v = __atomic_load_n(&g_task[i].vruntime, __ATOMIC_RELAXED);

            if (fl > lag && v < fl - lag) {
                __atomic_store_n(&g_task[i].vruntime, fl - lag, __ATOMIC_RELAXED);
            }
        }
        if (best < 0) {
            best = (int)i;
            continue;
        }
        /* Class first, and absolutely: a runnable kernel task runs before any
         * normal one, however long the normal one has waited. That is what
         * separates a class from a large weight, and it is why the starvation
         * bound below is stated per class rather than across the machine. */
        if (g_task[i].cls != g_task[best].cls) {
            if (g_task[i].cls < g_task[best].cls) {
                best = (int)i;
            }
            continue;
        }
        /* Inside REALTIME a higher priority runs first, as absolutely as a
         * class does; virtual time only orders equals. */
        if (g_task[i].rt_prio != g_task[best].rt_prio) {
            if (g_task[i].rt_prio > g_task[best].rt_prio) {
                best = (int)i;
            }
            continue;
        }
        /* Of two that are level, the one that has waited longer. Level is not
         * rare: tasks that share a core while the others move the floor on are
         * all brought up to it above, at every pick, and the lowest slot then
         * won each time - the others never ran (M-352). */
        if (g_task[i].vruntime < g_task[best].vruntime ||
            (g_task[i].vruntime == g_task[best].vruntime && g_task[i].picked < g_task[best].picked)) {
            best = (int)i;
        }
    }
    if (best >= 0) {
        g_task[best].picked = ++g_picks;
    }
    if (best >= 0 && g_task[best].cls < (uint8_t)VIBEOS_SCHED_CLASS_COUNT &&
        g_task[best].vruntime > g_floor[g_task[best].cls]) {
        g_floor[g_task[best].cls] = g_task[best].vruntime;
    }
    return best;
}

uint64_t vibeos_sched_policy_vruntime(uint32_t slot) {
    return slot_ok(slot) ? g_task[slot].vruntime : 0ull;
}

uint64_t vibeos_sched_policy_max_lag(vibeos_slot_set_t runnable) {
    uint64_t worst = 0;
    uint32_t cls;

    for (cls = 0; cls < (uint32_t)VIBEOS_SCHED_CLASS_COUNT; cls++) {
        uint64_t lowest = 0, highest = 0;
        int found = 0;
        uint32_t i;

        for (i = 0; i < g_slots; i++) {
            if ((runnable & VIBEOS_SLOT_BIT(i)) == 0u || !g_task[i].present ||
                g_task[i].cls != (uint8_t)cls) {
                continue;
            }
            if (!found || g_task[i].vruntime < lowest) { lowest = g_task[i].vruntime; }
            if (!found || g_task[i].vruntime > highest) { highest = g_task[i].vruntime; }
            found = 1;
        }
        if (found && highest - lowest > worst) {
            worst = highest - lowest;
        }
    }
    return worst;
}

/* Would the picker, asked right now, take a core away from `current`?
 *
 * Only a class comparison, on purpose: preempting for a better-*weighted* task
 * in the same class would make the slice meaningless, and weights are honoured
 * when the next task is chosen. A class is a promise that higher work runs
 * first, and one that waits for a slice boundary is a promise with an asterisk.
 *
 * This is the whole rule, so the arch layer cannot half-implement it - it used
 * to test only "current is IDLE", which left a KERNEL task waiting behind a
 * NORMAL one for the rest of its slice (M-035) while the picker's own ordering
 * said KERNEL wins. Written as candidate < mine, a class added later is handled
 * without another special case. */
int vibeos_sched_policy_should_preempt(uint32_t cpu, int current, vibeos_slot_set_t runnable) {
    uint32_t i;
    uint8_t mine;

    if (current < 0) {
        return 1;   /* no task to protect: let the picker decide */
    }
    /* A slot the policy was never told about is NORMAL, as vibeos_sched_policy_class
     * says. The adopted kernel task is one: it is never admitted, and treating
     * "unknown" as "preempt me" made it lose the core every tick. */
    mine = (uint8_t)vibeos_sched_policy_class((uint32_t)current);
    for (i = 0; i < g_slots; i++) {
        if ((int)i == current || (runnable & VIBEOS_SLOT_BIT(i)) == 0u) {
            continue;
        }
        if (!g_task[i].present || !may_run_here(i, cpu)) {
            continue;
        }
        if (g_task[i].cls < mine) {
            return 1;
        }
        /* And a real-time task of a higher priority, for the same reason: a
         * priority that waits for a slice boundary is not one. */
        if (g_task[i].cls == mine && mine == (uint8_t)VIBEOS_SCHED_REALTIME &&
            slot_ok((uint32_t)current) && g_task[i].rt_prio > g_task[current].rt_prio) {
            return 1;
        }
    }
    return 0;
}
