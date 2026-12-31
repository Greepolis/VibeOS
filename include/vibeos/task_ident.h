/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef VIBEOS_TASK_IDENT_H
#define VIBEOS_TASK_IDENT_H

#include <stdint.h>

/* C5: what a task *is*, apart from what a CPU needs to run it.
 *
 * `hw_task_t` used to be one 200-line structure holding both, so every question
 * about identity - who is the parent, is this the group leader, what is it called,
 * is a signal pending - was answered by code that could equally have reached the
 * saved registers, and the fields were reset by whichever of nine paths remembered
 * to. This is the identity half: portable, host-testable, and cleared in one
 * function that every way of making a task passes through. The architecture keeps
 * the register file, the kernel stack, the address space and the descriptors, and
 * embeds one of these.
 *
 * `pid` is the thread id (Linux's tid) and `tgid` the thread group - the number a
 * program calls its process id. For a single-threaded process they are equal.
 * getpid() returns tgid and gettid() returns pid; getting that backwards makes a C
 * library signal itself instead of another thread. */
#define VIBEOS_STOP_REPORT_NONE 0u
#define VIBEOS_STOP_REPORT_STOPPED 1u
#define VIBEOS_STOP_REPORT_CONTINUED 2u

typedef struct vibeos_task {
    uint32_t pid;
    uint32_t tgid;
    uint32_t ppid;
    uint32_t pgid;
    uint32_t sid;
    uint32_t service_id;

    uint8_t is_thread;   /* shares its creator's address space */
    int is_user;
    int is_idle;         /* per-CPU idle task: only run when nothing else is ready */
    int wait_input;      /* blocked in read() on stdin */
    uint8_t signal_stopped;   /* stopped by SIGSTOP until SIGCONT */
    /* A relative sleep cut short by a stop: the request it was, and when it
     * ends. The call is issued again once continued and finds its deadline
     * here (M-147). 0: none. */
    uint64_t sleep_req;
    uint64_t sleep_deadline;
    /* On a process's leader (docs/shell/s1.md step 1): the signal that
     * stopped the process, 0 while it runs, and what its parent has yet to
     * be told by wait - VIBEOS_STOP_REPORT_*, each told once. */
    uint8_t stop_sig;
    uint8_t stop_report;
    /* This thread took a stop off its pending set and has not stopped yet. A
     * SIGCONT clears it as it clears a pending one, under the same lock: with
     * neither to be found, a continue sent in between was lost and the
     * process stopped for good (M-345). */
    uint8_t stop_taken;
    /* A stop was taken on this way out, whether or not it still holds: what
     * came with the SIGCONT that ended it is owed before the program (M-359). */
    uint8_t stop_passed;

    /* How it ended. A task killed by a signal carries the signal here and leaves
     * the code byte zero, which is what wait() encodes: a parent that cannot tell
     * the two apart reads a crash as a clean exit. */
    uint64_t exit_code;
    uint32_t exit_signal;
    uint64_t clear_child_tid;   /* CLONE_CHILD_CLEARTID: zeroed and woken at exit */
    /* set_robust_list's head (docs/abi/ L6): walked at exit, every lock the
     * thread still holds marked OWNER_DIED. A thread's own; nobody inherits
     * it, and an exec forgets it - fork, clone and exec all set it. */
    uint64_t robust_head;
    /* What a program asked of the scheduler (docs/abi/ L6 step 2), in its
     * personality's words: the policy as Linux numbers it, whether a child
     * gets it, and the I/O priority. The class and the real-time priority
     * the policy maps to are the scheduler's (sched_policy.c). */
    /* A CLONE_VFORK child that has not yet exec'd: its parent waits while
     * this is set (docs/abi/ L6 step 3). Cleared by exec; an exit ends the
     * wait by itself. */
    uint8_t in_vfork;
    /* This process has exec'd since it was forked: its parent may no longer
     * move it to another group (setpgid's EACCES, #40). Cleared by fork, set
     * by exec; a new tenancy clears it with the rest. */
    uint8_t did_exec;
    /* Killed by a sibling's exec (docs/abi/ L6 step 4): its SIGKILL ends this
     * thread alone. Any other fatal signal ends the whole process, and the
     * exec'ing thread is part of it. */
    uint8_t exec_killed;
    /* The signal this thread is to have when its parent process ends
     * (PR_SET_PDEATHSIG); 0 for none. Not a child's, and gone when the ids
     * change: it would be a stranger's way to signal a set-user-ID program. */
    uint8_t pdeath_sig;
    uint8_t sched_policy;
    uint8_t sched_reset_on_fork;
    uint16_t ioprio;

    char comm[16];   /* prctl(PR_SET_NAME); always NUL-terminated */

    /* Raised-but-undelivered and deferred signals. The thread's, not the
     * process's: the dispositions live with the process. */
    uint64_t sig_pending;
    uint64_t sig_blocked;

    /* The syscall this thread just had cut short by a signal and could run
     * again, as its number plus one; 0 for none. Written by the dispatcher on
     * the way out of the call and taken - cleared - by the signal delivery
     * that follows it on the same way out. */
    uint64_t sys_restart;

    /* The mask a handler is to return to instead of the current one: set by a
     * call that waits under a temporary mask (sigsuspend) and taken by the
     * delivery that ends the wait, so the handler runs under the temporary mask
     * and the program resumes under its own. */
    uint64_t sig_saved;
    uint8_t sig_saved_valid;

    /* The alternate signal stack (sigaltstack): a thread's, kept across fork,
     * gone with exec and with a new thread. Size zero is "none". */
    uint64_t sas_sp;
    uint64_t sas_size;
    uint32_t sas_flags;     /* only SS_AUTODISARM is remembered */

    /* The slot's CPU ticks when this task began (docs/abi/ L2 step 3). The
     * scheduler's accounting counts by slot across tenants - its balance
     * against the clock needs that - so a task's own CPU time is the count
     * now minus this. Without it every process in a recycled slot was born
     * with the time of everybody who had held the slot before. */
    uint64_t cpu_base;
    uint64_t ucpu_base;     /* and of those, the ones in user code */
    /* What threads of this process had run when they ended: kept in the slot
     * that outlives them (linux_cpu_leave). */
    uint64_t gone_cpu, gone_ucpu;
    /* What happened to it, by VIBEOS_EV_*: its own, its ended threads' and, in
     * kids_ev, its reaped children's - kept as the times beside them are. */
    uint64_t ev[4], gone_ev[4], kids_ev[4];
    /* And what the children this process waited for had, left here by its last
     * thread: the process state that counted them goes before the parent reaps. */
    uint64_t kids_cpu, kids_ucpu;

    /* Its real user when it ended, for waitid's si_uid: the process state
     * that holds the credentials is let go of before the parent reaps. */
    uint32_t exit_uid;

    /* The signal its parent is sent when it ends, when that is not SIGCHLD:
     * clone's and clone3's exit signal. Kept the other way round so that an
     * identity cleared to zero - every new tenancy - means SIGCHLD;
     * VIBEOS_EXIT_SIG_NONE is no signal at all. */
    uint8_t exit_sig_other;

    /* Waiting in the kernel: set at every wait's block point and cleared when
     * the call returns. What /proc reports as S rather than R (L2 step 6) - a
     * wait here keeps the task runnable, so its state cannot say. */
    volatile uint8_t sleeping;

    /* A wait for an event (ks_wait_event, #122): while it is held, nothing has
     * happened since the count was `wait_mark` and `wait_until` is not here,
     * the scheduler leaves the task alone - there is nothing for it to see.
     * Armed before the look, so that a waker that writes 0 between the look and
     * the wait is not missed: the wait finds it no longer armed. */
#define VIBEOS_WAIT_LET_GO 0u    /* by a waker that names this task (futex) */
#define VIBEOS_WAIT_HELD 1u
#define VIBEOS_WAIT_UNHELD 2u    /* waiting, and scheduled at every tick */
#define VIBEOS_WAIT_ARMED 3u
#define VIBEOS_WAIT_ASLEEP 4u    /* only for `wait_until` or a signal: no event is for it */
    volatile uint8_t wait_held;
    uint32_t wait_mark;
    uint64_t wait_names;     /* what its look asked (ks_wait_name); 0: it did not say */
    uint64_t wait_until;
    uint64_t wait_no_later;  /* the soonest a look found time itself would change its answer; 0 none */

    /* The call it is in and its arguments, for /proc/<tid>/syscall: which
     * wait a parked thread is in, when a wake never comes (fcmd's F7 job). Set
     * by the dispatcher before the handler runs; read only while `sleeping`,
     * since nothing clears it on the paths that do not return through it. */
    uint64_t sys_nr;
    uint64_t sys_args[6];

    /* The tick it was created on, for /proc's start time. */
    uint64_t start_tick;

    /* An NT thread's suspend count (docs/abi/windows.md W5 step 3): while it is
     * above zero the thread does not run - not yet started, if it was created
     * suspended, or stopped by the machinery SIGSTOP uses otherwise. And its
     * alert, which an alertable wait takes (step 4). */
    uint32_t nt_suspend;
    /* Made by NtCreateUserProcess and not yet its own image: cleared by the
     * child once the exec is done, which is what its creator waits for. */
    uint8_t nt_spawning;
    uint8_t nt_alerted;
    /* The Windows process that made this one, 0 for none: its parent still
     * once it has ended, when ppid is init's. */
    uint32_t nt_creator;
    int8_t nt_priority;   /* the increment SetThreadPriority gave; reported, not scheduled by */

    /* Built whole and kept in SETUP by its creator until it says go - a
     * thread created suspended. SETUP alone also means "a creator is still
     * filling this in", which nobody may touch; this says which. exit_group
     * reads it: a held sibling cannot run to take its SIGKILL, so it is made
     * runnable to take it, and it no longer keeps its process alive past the
     * end (v8 review, M-134). */
    uint8_t held;
} vibeos_task_t;

#define VIBEOS_EXIT_SIG_NONE 0xFFu

/* Put every identity field into a defined state. The one place that does it, so no
 * way of making a task can forget a field - the shape of every recycled-slot bug
 * here (a field written on one path and read on all of them). */
void vibeos_task_identity_reset(vibeos_task_t *t);

/* pid == tgid: the thread that names the process. */
int vibeos_task_is_group_leader(const vibeos_task_t *t);

/* Does `parent_pid` answer for this task? It does when the task is its child, or
 * when it is one of its threads. A thread inherits its creator's *parent* rather
 * than becoming its child, so counting by ppid alone bounds fork and does not
 * bound threads at all (the fork guard's ceiling once did nothing for them). Nor
 * does that parent answer for them (M-428). */
int vibeos_task_accountable_to(const vibeos_task_t *t, uint32_t parent_pid);

/* Set the name from `src` (at most 16 bytes, not necessarily terminated): copies up
 * to the first NUL or 15 bytes and always terminates. */
void vibeos_task_set_comm(vibeos_task_t *t, const char *src, uint32_t n);

#endif
