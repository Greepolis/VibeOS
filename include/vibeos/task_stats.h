/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef VIBEOS_TASK_STATS_H
#define VIBEOS_TASK_STATS_H

#include <stdint.h>

/* What the task subsystem has done, and what a task currently is.
 *
 * Phase S-P0 of docs/sched/. This lands before anything is restructured, for
 * the reason the memory manager's equivalent did: its counters were what turned
 * "something is wrong with memory" into "this frame, this process, this
 * operation", and every hour saved afterwards was bought by the two spent
 * building them first.
 *
 * The task subsystem has none of that today. It has three provenance fields -
 * cr3_set_by, ready_by, aspace_killed_by - each added after a defect had
 * already cost a session, and no way at all to see the task table on a running
 * machine.
 */

typedef struct vibeos_task_stats {
    /* Lifetime, counted where it happens. */
    uint64_t created;            /* slots handed out                          */
    uint64_t exited;             /* tasks that reached exit                   */
    uint64_t reaped;             /* zombies collected by a parent             */
    uint64_t forks;
    uint64_t threads;            /* clone sharing an address space            */
    uint64_t execs;

    /* Refusals. A number that grows without bound is a question somebody
     * should ask, and a refusal that is invisible is a hang somebody will
     * investigate from the wrong end. */
    uint64_t slot_refused;       /* no free task slot                         */
    /* Kernel stacks handed over by an exiting core and freed once that core
     * was running on another one. Not a MUSTBEZERO field: it must be non-zero
     * on any boot that exited a task, because a deferred free that silently
     * never happens is a leak that looks exactly like a fix. */
    uint64_t dead_kstacks_freed;
    /* The deepest any of those stacks was ever used, in bytes (M-178): the
     * largest call chain a boot really made, indirect calls and interrupts
     * included. The gate holds it to a margin short of the guard page. */
    uint64_t kstack_deepest;
    /* Slices ended because the task was asleep in a wait (WO-116), and ticks
     * a mount lock's holder kept its core (M-146). Not must-be-zero: each says
     * its mechanism ran, and the gate asserts the first moved. */
    uint64_t slice_ended_asleep;
    /* Ticks a task kept its core because its slice was not over: what the
     * quantum is for, and 0 if nothing reads it (S-P6). */
    uint64_t slice_went_on;
    /* Waits the scheduler held until something happened (#122). */
    uint64_t waits_held;
    uint64_t waits_named;   /* ended by the one object they were for (M-272) */
    uint64_t sleeps_held;        /* times the scheduler passed over a sleeper (M-346) */
    /* A slice over with nothing else for the core to run: the task goes on
     * rather than losing a tick to the idle task (M-327). */
    uint64_t slice_kept_alone;
    uint64_t kept_for_mount_lock;
    /* Waits for a lock held across a disk's answer that gave the core away
     * (M-241). Load decides it, so it is reported and not asserted. */
    uint64_t lock_sleeps;
    /* Exits that finished on another core than they began on: preempted in
     * one of the windows exit runs with interrupts open, and resumed
     * elsewhere. Legal, and why exit asks which core it is on again before it
     * picks a successor: keeping the first answer would run the first core's
     * idle task, already running there, and park its own stack on a core that
     * would free it from under it (2026-10-07). Reported, not must-be-zero:
     * it says whether the window is ever used - twelve boots said no. */
    uint64_t exit_migrated;

    /* An exit that slept and was resumed by another exit, and found that one's
     * stack and tables still parked on the core (M-337). Says how often the
     * window is used; needs load, so not asserted. */
    uint64_t exit_drained_late;

    /* A pid looked up while a thread of it - not its leader - had exited and
     * not yet been released, and that slot passed over: a dead thread is not
     * the process. kill(pid, 0) used to answer 0 for a process whose leader
     * had been reaped, found once by THREADS.ELF's C6_ABORT. Reported, not
     * must-be-zero: it says whether the window is ever reached. */
    uint64_t pid_dead_thread_skipped;

    /* A process's leader exited while another of its threads had not, and the
     * parent was told only when the last of them did. waitpid used to reap the
     * leader in that window, and kill(pid, 0) answered 0 for a process already
     * reaped (M-117). Reported, not must-be-zero: the first says whether the
     * window is reached, the second that the late notice was given - a first
     * that moves without the second is a parent left waiting. */
    uint64_t exit_leader_before_threads;
    uint64_t exit_parent_told_late;

    /* The three that must be zero, and are asserted by the boot gate.
     *
     * Each names a defect this subsystem has actually produced: a slot written
     * to after being published as reusable, a stale reference used as if it
     * still named its task, and a task scheduled onto page tables somebody
     * else had freed. They are counters rather than panics because a count can
     * be asserted across a whole boot, and a panic can only be met once. */
    uint64_t illegal_transition; /* a state change the table does not allow  */
    uint64_t use_after_publish;  /* a write to a slot already published FREE  */
    uint64_t tenancy_mismatch;   /* a reference whose generation had moved on */
    uint64_t cr3_without_owner;
  /* a task about to run on unowned tables     */
    uint64_t exit_switch_irq_on; /* exit chose the next task, interrupts on   */
    uint64_t procstate_double_put; /* a process reference given back unheld  */
    uint64_t files_double_leave; /* a thread leaving a descriptor table it was
                                  * never counted in                         */
    uint64_t exit_park_lost;     /* a parked stack or tables written over    */
    uint64_t tables_in_use;      /* page tables freed with another core on them (H-054) */
} vibeos_task_stats_t;

vibeos_task_stats_t *vibeos_task_stats(void);
void vibeos_task_stats_reset(void);

/* One task, as something outside the architecture layer can print.
 *
 * Deliberately a copy rather than a pointer into the table: the console prints
 * this while other cores are creating and destroying tasks, and a pointer would
 * be a reference to a slot that can be recycled mid-line. */
typedef struct vibeos_task_desc {
    uint32_t slot;
    uint32_t generation;         /* alloc_seq: the slot's tenancy             */
    uint32_t state;
    uint32_t pid;
    uint32_t tgid;
    uint32_t ppid;
    int      is_user;
    int      is_thread;
    int      on_cpu;
    uint64_t cr3;
    const char *state_name;
    /* Provenance. Each of these exists because a defect was diagnosed by not
     * having it. */
    const char *cr3_set_by;
    const char *ready_by;
    const char *aspace_killed_by;
    char exe[64];
} vibeos_task_desc_t;

/* Where the view gets its data. Registered by the architecture at bring-up.
 *
 * A registration rather than a weak symbol, and the difference is not taste.
 * The first version made these weak defaults in kernel/sched/stats.c and the
 * real ones in arch_hw.c, which links on ELF and fails on PE/COFF: mingw would
 * not resolve a weak definition living in a *different* object from its caller.
 * The weak stubs elsewhere in this kernel all sit in the same translation unit
 * as the code that calls them, which is why they work and why the pattern
 * looked safe.
 *
 * `describe` returns 0 on success; a free slot is described rather than
 * skipped, because "which slots are free" is part of what somebody reading
 * this wants to know. Before anything registers, the view reports no table
 * rather than inventing one. */
typedef uint32_t (*vibeos_task_slots_fn)(void);
typedef int (*vibeos_task_describe_fn)(uint32_t slot, vibeos_task_desc_t *out);

void vibeos_task_view_set_source(vibeos_task_slots_fn slots,
                                 vibeos_task_describe_fn describe);

uint32_t vibeos_task_slots(void);
int vibeos_task_describe(uint32_t slot, vibeos_task_desc_t *out);

/* Printed by kernel/sched/view.c. Deciding what to say about a task is
 * portable; only reading the machine's table is not. */
void vibeos_task_print_table(void);
void vibeos_task_print_stats(void);

#endif /* VIBEOS_TASK_STATS_H */
