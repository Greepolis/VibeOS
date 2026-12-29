/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Linux ABI: futex - the table of waiters, waiting and waking.
 *
 * The wait lived with the process syscalls and the table and the wake in the
 * architecture's task code, because exit wakes a joiner. None of it is x86-64:
 * it is a table, a lock, and a task made BLOCKED and READY again. Together here
 * since A2 (docs/abi/), and exit calls linux_futex_wake like any caller.
 *
 * Since docs/abi/ L6 it is the whole of Linux's futex but priority inheritance:
 * the bitset forms, requeue, WAKE_OP, the futex2 calls, and robust lists. */

#include "linux_internal.h"

/* The operation in the op word's low bits, below FUTEX_PRIVATE_FLAG (128).
 * Not Linux's FUTEX_CMD_MASK, which is ~(PRIVATE | CLOCK_REALTIME): the two
 * agree on every operation this file answers. */
#define VIBEOS_FUTEX_OP_BITS 0x7F

/* futex: the primitive every thread library builds its waiting on.
 *
 * The contract is deliberately odd and the oddity is the point. WAIT says
 * "sleep, but only if this word still holds the value I last saw"; the check
 * and the sleep happen together, under a lock, so a wake that arrives between
 * a thread reading the word and deciding to sleep cannot be lost. Without
 * that, a mutex hands out a lock to a thread that will never be told, which is
 * a hang and not a slowdown.
 *
 * Uncontended locks never come here at all - a library takes those with an
 * atomic instruction - so this is the path for contention and for joins.
 *
 * Waiters are matched on a key: the process and the address for a private
 * word, and the frame and the offset for a word on a MAP_SHARED page that the
 * caller did not mark private (linux_futex_key). This said, until L2 step 6,
 * that shared futexes were not implemented because there were no shared
 * mappings - true when written, false since L3, and every LTP test that waits
 * on its checkpoint (a futex on a MAP_SHARED page, between a parent and its
 * child) waited out its timeout instead.
 *
 * A sleeper is one task waiting on one word, or on several at once
 * (futex_waitv): an entry per word, all pointing at the first, the `leader`,
 * which is where "woken" and "by which word" are kept. A wake that matches any
 * of them wakes the sleeper once and counts once.
 */
typedef struct {
    /* `used` and `addr` are not the same question, and conflating them was a
     * bug worth keeping the distinction for. A woken waiter still owns its
     * slot until it returns - it is reading `woken` out of it - so the waker
     * clears `addr`, which stops further wakes from matching, and leaves
     * `used` alone. Freeing on the waker's side let a new waiter take the slot
     * while the old one was still in it: the old one then cleared the new
     * one's registration on its way out, and that thread slept forever with
     * every wake passing it by. */
    uint8_t used;
    uint64_t addr;     /* 0 once woken: no further wake should match */
    /* Whose address: its address space (M-128). A futex word is named by a user
     * virtual address, and that means nothing without its address space: every Linux program
     * here links at 0x400000, and a forked child has its parent's layout
     * exactly. The table was keyed by address alone, so a wake in one process
     * ended a wait in another - THREADS_C5_FUTEX_XPROC, red first. Null for a
     * shared word, whose `addr` is then the frame's and is nobody's address. */
    const void *ps;
    int task;
    /* Which tenancy of `task` enqueued. The slot index alone is an ABA: a
     * blocked waiter can be reaped and its slot handed to a new task, and a wake
     * matching by address would then set the wrong tenant READY - once, a task
     * that had already exited, scheduled onto a kernel stack being freed under
     * it (ready_by=futex_wake, the four-worker crash). A wake requires this to
     * still equal ks_seq(task), the same tenancy check H-007 uses. */
    uint32_t seq;
    uint32_t uid;      /* whose share it is of (M-266) */
    uint32_t bitset;   /* WAIT_BITSET's; every bit for a plain WAIT */
    uint32_t leader;   /* the slot that holds this sleeper's state */
    uint32_t index;    /* which of a waitv's words this entry is */
    /* A shared word's frame, held for as long as the entry names it (#256):
     * the key is the frame's address, and a frame freed by munmap and given to
     * another shared page would let a wake there end this wait. 0 for none. */
    uint64_t pin;
    int woken;               /* the leader's: woken at all. Polled without the lock, so atomic (#253) */
    volatile int woken_by;   /* the leader's: which entry's word woke it */
} linux_futex_waiter_t;

/* quota: LINUX_FUTEX_PER_PROCESS words a process, enforced where a wait is entered. */
static linux_futex_waiter_t g_futex_waiters[LINUX_FUTEX_TABLE];
/* One past the highest slot in use: nothing at or above it is held, so a wake,
 * a requeue and a count stop there instead of at the 512th (#100). A slot is
 * taken lowest-free first, so this stays near the number of sleepers. Raised
 * when a slot above it is taken and lowered when the top one is released;
 * under g_futex_lock. */
static uint32_t g_futex_hi;

/* The most entries one process may hold: a quarter of the table (M-110). */
#define LINUX_FUTEX_PER_PROCESS (LINUX_FUTEX_TABLE / 4u)

static vibeos_lock_t g_futex_lock;

/* Under g_futex_lock: a slot nobody holds - free, or held by an enqueuer
 * whose task slot has since been reused. The wake's tenancy check will never
 * match such an entry again, so it is only holding a table slot; taking it
 * back is what bounds the table against a thread reaped while blocked, which
 * never runs futex_sleep's cleanup. */
static int futex_slot_free(uint32_t i) {
    return !g_futex_waiters[i].used || ks_seq(g_futex_waiters[i].task) != g_futex_waiters[i].seq;
}

/* Under g_futex_lock: wake the sleeper `e` belongs to, unless it was woken
 * already - by another of its words, or because its tenancy is gone. 1 if this
 * call woke it. */
static int futex_wake_entry(uint32_t e) {
    linux_futex_waiter_t *w = &g_futex_waiters[e];
    linux_futex_waiter_t *l = &g_futex_waiters[w->leader];

    /* The slot must still hold the very task that enqueued: a reaped-and-
     * reused slot is a different tenant, and waking it by a stale entry is
     * the ABA that scheduled an exited thread onto a stack being freed
     * (H-007, here in the futex table). alloc_seq is stable for the life of
     * a tenancy and changes on every reuse. */
    if (ks_seq(w->task) != w->seq || __atomic_load_n(&l->woken, __ATOMIC_RELAXED)) {
        return 0;
    }
    w->addr = 0;   /* no second wake for this waiter */
    l->woken_by = (int)w->index;
    __atomic_store_n(&l->woken, 1, __ATOMIC_RELEASE);
    ks_lock(ks_sched_lock(), __func__);
    if (vibeos_task_state((uint32_t)w->task) == VIBEOS_TASK_BLOCKED &&
        ks_seq(w->task) == w->seq) {
        (void)ks_set_state(w->task, VIBEOS_TASK_READY, __func__);
        ks_mark_ready(w->task, "futex_wake");
    }
    /* One with a timeout is runnable already and held (ks_wait_event): this
     * wake is for it alone, so it is let go of and nobody else is told. */
    if (ks_seq(w->task) == w->seq) {
        __atomic_store_n(&ks_id(w->task)->wait_held, (uint8_t)VIBEOS_WAIT_LET_GO, __ATOMIC_SEQ_CST);
    }
    ks_unlock(ks_sched_lock());
    return 1;
}

/* Under g_futex_lock: wake up to `count` sleepers on the word, whose bitset
 * shares a bit with `mask`. */
static long futex_wake_locked(const void *ps, uint64_t key, uint32_t count,
                              uint32_t mask) {
    long woke = 0;
    uint32_t i;

    for (i = 0; i < g_futex_hi && (uint32_t)woke < count; i++) {
        linux_futex_waiter_t *w = &g_futex_waiters[i];

        if (!w->used || w->addr != key || w->ps != ps || (w->bitset & mask) == 0u) {
            continue;
        }
        woke += futex_wake_entry(i);
    }
    return woke;
}

/* Wake up to `count` waiters on `addr`. Returns how many were woken, which is
 * what the caller is told: a library uses it to decide whether it needs to
 * wake anybody else. */
/* The last futex events, every process's, for /proc/<pid>/futexlog (M-162).
 * Under g_futex_lock, written where the events happen. */
#define FLOG_SLOTS 512u
/* quota: none - a ring: the oldest event goes, nothing is held. */
static vibeos_procfs_futex_t g_flog[FLOG_SLOTS];
static uint32_t g_flog_tgid[FLOG_SLOTS];
static uint32_t g_flog_next;

static void flog(char op, uint64_t addr, uint32_t val) {
    int me = ks_current();
    uint32_t at = g_flog_next++ % FLOG_SLOTS;

    g_flog[at].tick = ks_ticks();
    g_flog[at].addr = addr;
    g_flog[at].val = val;
    g_flog[at].op = op;
    g_flog[at].tid = me >= 0 ? ks_id(me)->pid : 0u;
    /* The frame this thread's tables give the word: two threads of one
     * process naming different frames for it is memory they stopped sharing,
     * which a wake that never came would look like (M-162). */
    g_flog[at].frame = 0;
    if (me >= 0) {
        vibeos_pageinfo_t pi;

        ks_pageinfo(me, addr & ~0xFFFull, &pi);
        g_flog[at].frame = (pi.flags & VIBEOS_PAGE_PRESENT) ? pi.frame : 0u;
    }
    g_flog_tgid[at] = me >= 0 ? ks_id(me)->tgid : 0u;
}

/* An event of another layer into the same ring, for the same reader (M-162):
 * epoll's suppressed edges (S). */
void linux_futex_note(char op, uint64_t addr, uint32_t val) {
    ks_lock(&g_futex_lock, __func__);
    flog(op, addr, val);
    ks_unlock(&g_futex_lock);
}

uint32_t linux_futex_events(uint32_t tgid, vibeos_procfs_futex_t *out, uint32_t max) {
    uint32_t n = 0, have = 0, i, start, total;

    ks_lock(&g_futex_lock, __func__);
    total = g_flog_next < FLOG_SLOTS ? g_flog_next : FLOG_SLOTS;
    start = g_flog_next - total;
    for (i = 0; i < total; i++) {
        have += g_flog_tgid[(start + i) % FLOG_SLOTS] == tgid;
    }
    for (i = 0; i < total && n < max; i++) {
        uint32_t at = (start + i) % FLOG_SLOTS;

        if (g_flog_tgid[at] != tgid) {
            continue;
        }
        if (have > max) {   /* the newest `max` of them */
            have--;
            continue;
        }
        out[n++] = g_flog[at];
    }
    ks_unlock(&g_futex_lock);
    return n;
}

static long futex_wake_mask(const void *ps, uint64_t addr, uint32_t count,
                            uint32_t mask) {
    long woke;

    if (addr == 0u) {
        return 0;
    }
    ks_lock(&g_futex_lock, __func__);
    woke = futex_wake_locked(ps, addr, count, mask);
    flog('K', addr, (uint32_t)woke);
    ks_unlock(&g_futex_lock);
    ks_log(VIBEOS_LOG_DEBUG, 20u, addr, (uint64_t)woke, "futex wake");
    return woke;
}

/* What a private word belongs to: the address space, which two processes
 * share under CLONE_VM without CLONE_THREAD - keyed by the process, the
 * two never met on a private futex (M-128). A process state with no
 * address space yet stands for itself. */
static const void *futex_space(const vibeos_procstate_t *ps) {
    return ps && ps->mm ? (const void *)ps->mm : (const void *)ps;
}

long linux_futex_wake(const vibeos_procstate_t *ps, uint64_t addr, uint32_t count) {
    return futex_wake_mask(futex_space(ps), addr, count, LINUX_FUTEX_BITSET_MATCH_ANY);
}

/* Which word a futex names: its process and its address, or - for a word the
 * caller did not mark private, on a page mapped MAP_SHARED - the page's frame
 * and the offset in it, with no process. The same word in every process that
 * maps it, wherever each maps it: how a parent and a child wait for each other
 * through shared memory, as LTP's checkpoints do. A word on a private page is
 * its process's whatever the flag says, as in Linux. The word is read first,
 * so that its page is in: a frame that is not there has no identity yet.
 * Linux refuses a word that is not four-byte aligned with EINVAL, before
 * anything else. */
static long linux_futex_key(uint64_t addr, int private_word, const void **ps,
                            uint64_t *key) {
    int me = ks_current();
    uint32_t word;

    if (addr & 3u) {
        return -VIBEOS_EINVAL;
    }
    *ps = me >= 0 ? futex_space(ks_ps(me)) : 0;
    *key = addr;
    if (me < 0 || private_word) {
        return 0;
    }
    if (!linux_user_ok(addr, 4u, 0) ||
        vibeos_uaccess_copy(&word, (const void *)(uintptr_t)addr, 4u) != 0) {
        return -VIBEOS_EFAULT;
    }
    {
        vibeos_pageinfo_t pi;

        ks_pageinfo(me, addr & ~0xFFFull, &pi);
        if ((pi.flags & VIBEOS_PAGE_PRESENT) && (pi.flags & VIBEOS_PAGE_SHARED)) {
            *ps = 0;
            *key = (pi.frame << 12) | (addr & 0xFFFull);
        }
    }
    return 0;
}

/* One word of a wait: where it is, what it must still hold, how it is named. */
typedef struct {
    uint64_t addr;
    uint64_t key;
    const void *ps;
    uint32_t expected;
} futex_word_t;

/* A shared key names a frame; hold it, so that the frame cannot be freed and
 * handed to another shared page while a waiter's key still names it (#256).
 * A frame the frame layer does not own is not held, and needs not be. */
static uint64_t futex_pin(const void *ps, uint64_t key) {
    uint64_t frame = key & ~0xFFFull;

    if (ps != 0 || frame == 0u || vibeos_frame_try_get(frame) != 1) {
        return 0;
    }
    return frame;
}

static void futex_unpin(linux_futex_waiter_t *w) {
    if (w->pin != 0u) {
        (void)vibeos_frame_put(w->pin);
        w->pin = 0;
    }
}

/* Compare `n` words and enqueue a sleeper on all of them, under one hold of the
 * lock, so a wake on any of them between the compare and the sleep is not
 * lost; a word that has already moved is EAGAIN, as for one. 0 with the
 * sleeper's leader slot, or a negated errno. `words` is not needed after. */
static long futex_enqueue(const futex_word_t *words, uint32_t n, uint32_t bitset,
                          uint64_t deadline, uint32_t *out_leader) {
    uint32_t i, k, leader = 0, uid;
    int me = ks_current();

    if (me < 0 || n == 0u || n > LINUX_FUTEX_WAITV_MAX) {
        return -VIBEOS_EINVAL;
    }
    ks_lock(&g_futex_lock, __func__);
    /* The compare and the enqueue are one step. Reading the word first and
     * enqueuing after would leave a window in which a waker sees no waiter and
     * the waiter then sleeps on a value that has already changed - the lost
     * wakeup, which presents as a program that stops for no reason. Through the
     * fault-tolerant copy: g_futex_lock can spin between a check and this read
     * (H-003). */
    for (i = 0; i < n; i++) {
        uint32_t cur = 0;

        /* Judged before it is read. The copy survives a page that went away;
         * it does not ask whose the page is, and a Linux program's null page
         * is the kernel's, present - so a word at 0 was read, and a vector
         * naming it waited out its timeout where Linux says EFAULT (LTP's
         * futex_waitv01). */
        if (!linux_user_ok(words[i].addr, 4u, 0) ||
            vibeos_uaccess_copy(&cur, (const void *)(uintptr_t)words[i].addr, 4u) != 0) {
            ks_unlock(&g_futex_lock);
            return -VIBEOS_EFAULT;
        }
        if (cur != words[i].expected) {
            flog('A', words[i].addr, cur);
            ks_unlock(&g_futex_lock);
            ks_log(VIBEOS_LOG_DEBUG, 21u, words[i].addr, (uint64_t)words[i].expected,
                   "futex wait: value already moved");
            return -VIBEOS_EAGAIN;
        }
    }
    /* Counted first, so that a vector that does not fit takes nothing. */
    /* Every slot from g_futex_hi up is free. */
    for (i = 0, k = LINUX_FUTEX_TABLE - g_futex_hi; i < g_futex_hi && k < n; i++) {
        k += futex_slot_free(i) ? 1u : 0u;
    }
    if (k < n) {
        ks_unlock(&g_futex_lock);
        return -VIBEOS_ENOMEM;
    }
    /* And no process past a quarter of the table: one process's threads in
     * futex_waitv - 128 words a wait - used to be able to take every entry,
     * and every other process's futex wait failed (M-110, as M-092). A waiter
     * is its task's process's while the task is still the one that enqueued. */
    {
        uint32_t tgid = ks_id(me)->tgid, mine = 0, his = 0, users = 0;

        uid = vibeos_files_charge();
        for (i = 0; i < g_futex_hi; i++) {
            if (!futex_slot_free(i)) {
                mine += ks_id(g_futex_waiters[i].task)->tgid == tgid;
                his += g_futex_waiters[i].uid == uid;
                users += g_futex_waiters[i].uid != 0u;
            }
        }
        if (mine + n > LINUX_FUTEX_PER_PROCESS ||
            vibeos_share_refused(uid, his, users, n, LINUX_FUTEX_TABLE)) {
            ks_unlock(&g_futex_lock);
            return -VIBEOS_ENOMEM;
        }
    }
    for (i = 0, k = 0; i < LINUX_FUTEX_TABLE && k < n; i++) {
        linux_futex_waiter_t *w = &g_futex_waiters[i];

        if (!futex_slot_free(i)) {
            continue;
        }
        if (k == 0u) {
            leader = i;
        }
        w->used = 1;
        w->addr = words[k].key;
        w->ps = words[k].ps;
        w->pin = futex_pin(words[k].ps, words[k].key);
        w->task = me;
        w->seq = ks_seq(me);
        w->uid = uid;
        w->bitset = bitset;
        w->leader = leader;
        w->index = k;
        __atomic_store_n(&w->woken, 0, __ATOMIC_RELAXED);
        w->woken_by = -1;
        if (i + 1u > g_futex_hi) {
            g_futex_hi = i + 1u;
        }
        k++;
    }

    flog('W', words[0].addr, words[0].expected);
    /* A wait with a timeout stays runnable and looks at the clock each tick,
     * as a pipe's wait does: BLOCKED is left only by a wake or a signal, and
     * nothing would come to say the time was up. */
    if (deadline == 0u) {
        ks_lock(ks_sched_lock(), __func__);
        (void)ks_set_state(me, VIBEOS_TASK_BLOCKED, __func__);
        ks_unlock(ks_sched_lock());
    }
    ks_unlock(&g_futex_lock);
    ks_log(VIBEOS_LOG_DEBUG, 22u, words[0].addr,
           (uint64_t)words[0].expected | ((uint64_t)ks_id(me)->pid << 32),
           "futex wait: sleeping (a1 = value | tid<<32)");
    *out_leader = leader;
    return 0;
}

/* Sleep until the sleeper `leader` heads is woken, a signal, or - with a
 * deadline - until `deadline` ticks, 0 for none. The index of the word that
 * woke it, or a negated errno. */
static long futex_sleep(uint32_t leader, uint64_t deadline, uint64_t addr) {
    int me = ks_current();
    uint32_t seq = ks_seq(me), i;
    long r;

    /* Yield until somebody wakes us. The scheduler runs from the timer, so
     * this is a wait and not a spin: the core is given away on the first
     * interrupt and this task is not runnable again until a wake says so.
     *
     * Or until a signal that must be acted on is pending. The task was made
     * BLOCKED before this loop, so a signal raised after that finds it BLOCKED
     * and makes it runnable, and a signal raised before it is seen by the check
     * on the first pass. Checking before blocking would leave a window in which
     * neither happens. */
    for (;;) {
        uint32_t mark = ks_wait_mark();

        if (__atomic_load_n(&g_futex_waiters[leader].woken, __ATOMIC_ACQUIRE)) {
            break;
        }
        if (ks_signal_interrupts(me)) {
            break;
        }
        if (deadline != 0u) {
            if (ks_ticks() >= deadline) {
                break;
            }
            ks_wait_name(KS_WAIT_UNNAMED);
            ks_wait_event(mark, deadline);   /* futex_wake_one lets go of it */
        } else {
            ks_block_point();
        }
    }

    /* Woken or interrupted is decided under the lock a waker takes. Read
     * outside it, a FUTEX_WAKE landing between the loop and here would count
     * this waiter as woken while it returned EINTR - and the thread that wake
     * was meant for would never be told. A wake that got in first wins: the
     * call returns and the signal is delivered on the way out all the same. */
    ks_lock(&g_futex_lock, __func__);
    r = __atomic_load_n(&g_futex_waiters[leader].woken, __ATOMIC_RELAXED) ? (long)g_futex_waiters[leader].woken_by : -1;
    flog('R', addr, (uint32_t)r);
    for (i = 0; i < g_futex_hi; i++) {
        linux_futex_waiter_t *w = &g_futex_waiters[i];

        if (w->used && w->leader == leader && w->task == me && w->seq == seq) {
            w->addr = 0;
            futex_unpin(w);
            w->used = 0;   /* released by its owner, and only here */
        }
    }
    while (g_futex_hi > 0u && !g_futex_waiters[g_futex_hi - 1u].used) {
        g_futex_hi--;
    }
    ks_unlock(&g_futex_lock);
    if (r < 0) {
        /* The signal may have been raised before this task was BLOCKED, in
         * which case nothing made it runnable again. It is running now; say
         * so, the same transition raising a signal uses. */
        ks_lock(ks_sched_lock(), __func__);
        if (vibeos_task_state((uint32_t)me) == VIBEOS_TASK_BLOCKED) {
            (void)ks_set_state(me, VIBEOS_TASK_READY, __func__);
            ks_mark_ready(me, "futex_wait_interrupted");
        }
        ks_unlock(ks_sched_lock());
        if (!ks_signal_interrupts(me) && deadline != 0u && ks_ticks() >= deadline) {
            return -VIBEOS_ETIMEDOUT;
        }
        ks_log(VIBEOS_LOG_DEBUG, 23u, addr, (uint64_t)ks_id(me)->pid,
               "futex wait: interrupted by a signal");
        return -VIBEOS_EINTR;
    }
    ks_log(VIBEOS_LOG_DEBUG, 23u, addr, (uint64_t)ks_id(me)->pid, "futex wait: woken");
    return r;
}

/* A timeout as a deadline in ticks: 0 for none, 1 for a time already past
 * (still a deadline, so the wait ends at once), or a negated errno. Relative
 * for FUTEX_WAIT, absolute for WAIT_BITSET and the futex2 calls - on any clock,
 * since every clock here counts the ticks since boot (timer.c). */
static long futex_deadline(uint64_t utimeout, int absolute, uint64_t clk, uint64_t *deadline) {
    linux_timespec_t ts;
    int64_t t;

    *deadline = 0;
    if (utimeout == 0u) {
        return 0;
    }
    if (!linux_user_ok(utimeout, sizeof(ts), 0) ||
        vibeos_uaccess_copy(&ts, (const void *)(uintptr_t)utimeout, sizeof(ts)) != 0) {
        return -VIBEOS_EFAULT;
    }
    /* Through the one conversion that saturates: tv_sec * hz in 64 bits
     * wrapped for a huge timeout, which then ended almost at once instead of
     * all but never (external review, 2026-10-07). */
    if ((t = linux_ticks_of(&ts)) < 0) {
        return -VIBEOS_EINVAL;
    }
    if (absolute) {
        /* On CLOCK_REALTIME the time is the time of day, which glibc's timed
         * waits pass: taken back to ticks since boot, or every such wait would
         * have been decades long once the wall clock was read (E4-029). */
        t = (int64_t)linux_abs_to_boot_ticks(clk, (uint64_t)t);
        *deadline = (uint64_t)t > ks_ticks() ? (uint64_t)t : 1u;
    } else {
        *deadline = ks_ticks() + (t ? (uint64_t)t : 1u);
    }
    return 0;
}

/* Wake `nwake` on one word and move up to `nmove` of the rest onto another, so
 * they are woken by the second word's wakes: how a condition variable hands
 * its waiters to the mutex without waking them all to fight over it. With
 * `check`, only if the first word still holds `expected` - CMP_REQUEUE's
 * guard against a waiter that arrived after the caller looked. Linux counts the
 * moved with the woken in what it returns, for both forms. */
static long futex_requeue(uint64_t a1, int priv1, uint64_t a2, int priv2, uint32_t nwake,
                          uint32_t nmove, int check, uint32_t expected) {
    const void *ps1, *ps2;
    uint64_t k1, k2;
    long r, done;
    uint32_t i;

    if ((int32_t)nwake < 0 || (int32_t)nmove < 0) {
        return -VIBEOS_EINVAL;
    }
    if ((r = linux_futex_key(a1, priv1, &ps1, &k1)) != 0 ||
        (r = linux_futex_key(a2, priv2, &ps2, &k2)) != 0) {
        return r;
    }
    ks_lock(&g_futex_lock, __func__);
    if (check) {
        uint32_t cur = 0;

        if (!linux_user_ok(a1, 4u, 0) ||
            vibeos_uaccess_copy(&cur, (const void *)(uintptr_t)a1, 4u) != 0) {
            ks_unlock(&g_futex_lock);
            return -VIBEOS_EFAULT;
        }
        if (cur != expected) {
            ks_unlock(&g_futex_lock);
            return -VIBEOS_EAGAIN;
        }
    }
    done = futex_wake_locked(ps1, k1, nwake, LINUX_FUTEX_BITSET_MATCH_ANY);
    for (i = 0; i < g_futex_hi && nmove > 0u; i++) {
        linux_futex_waiter_t *w = &g_futex_waiters[i];

        if (!w->used || w->addr != k1 || w->ps != ps1 || ks_seq(w->task) != w->seq ||
            __atomic_load_n(&g_futex_waiters[w->leader].woken, __ATOMIC_RELAXED)) {
            continue;
        }
        w->addr = k2;
        w->ps = ps2;
        futex_unpin(w);
        w->pin = futex_pin(ps2, k2);   /* the frame it names now (#256) */
        nmove--;
        done++;
    }
    ks_unlock(&g_futex_lock);
    return done;
}

/* WAKE_OP: change a second word atomically, wake waiters on the first, and on
 * the second as well if its old value passes a comparison - all in one call,
 * so the change and the wakes cannot be told apart from outside. The change is
 * a compare-exchange on the user's word: other threads change it with their
 * own atomics, and a read followed by a write would lose theirs. */
static long futex_wake_op(uint64_t a1, int priv, uint64_t a2, uint32_t nwake1, uint32_t nwake2,
                          uint32_t encoded) {
    uint32_t op = (encoded >> 28) & 0xFu, cmp = (encoded >> 24) & 0xFu;
    int32_t oparg = (int32_t)(encoded << 8) >> 20, cmparg = (int32_t)(encoded << 20) >> 20;
    const void *ps1, *ps2;
    uint64_t k1, k2;
    uint32_t old, want;
    long r, done;
    int pass;

    if (op & LINUX_FUTEX_OP_OPARG_SHIFT) {
        oparg = (int32_t)(1u << ((uint32_t)oparg & 31u));   /* Linux masks a shift past 31 */
        op &= ~(uint32_t)LINUX_FUTEX_OP_OPARG_SHIFT;
    }
    if (op > LINUX_FUTEX_OP_XOR || cmp > LINUX_FUTEX_OP_CMP_GE) {
        return -VIBEOS_ENOSYS;
    }
    if ((r = linux_futex_key(a1, priv, &ps1, &k1)) != 0 ||
        (r = linux_futex_key(a2, priv, &ps2, &k2)) != 0) {
        return r;
    }
    if (!linux_user_ok(a2, 4u, 1)) {
        return -VIBEOS_EFAULT;
    }
    ks_lock(&g_futex_lock, __func__);
    if (vibeos_uaccess_copy(&old, (const void *)(uintptr_t)a2, 4u) != 0) {
        ks_unlock(&g_futex_lock);
        return -VIBEOS_EFAULT;
    }
    for (;;) {
        uint32_t seen = old;

        switch (op) {
            case LINUX_FUTEX_OP_SET:  want = (uint32_t)oparg; break;
            case LINUX_FUTEX_OP_ADD:  want = old + (uint32_t)oparg; break;
            case LINUX_FUTEX_OP_OR:   want = old | (uint32_t)oparg; break;
            case LINUX_FUTEX_OP_ANDN: want = old & ~(uint32_t)oparg; break;
            default:                  want = old ^ (uint32_t)oparg; break;
        }
        if (ks_user_cmpxchg32(a2, &seen, want) != 0) {
            ks_unlock(&g_futex_lock);
            return -VIBEOS_EFAULT;
        }
        if (seen == old) {
            break;
        }
        old = seen;   /* another thread changed it: again, from what it holds now */
    }
    switch (cmp) {
        case LINUX_FUTEX_OP_CMP_EQ: pass = (int32_t)old == cmparg; break;
        case LINUX_FUTEX_OP_CMP_NE: pass = (int32_t)old != cmparg; break;
        case LINUX_FUTEX_OP_CMP_LT: pass = (int32_t)old < cmparg; break;
        case LINUX_FUTEX_OP_CMP_LE: pass = (int32_t)old <= cmparg; break;
        case LINUX_FUTEX_OP_CMP_GT: pass = (int32_t)old > cmparg; break;
        default:                    pass = (int32_t)old >= cmparg; break;
    }
    done = futex_wake_locked(ps1, k1, nwake1, LINUX_FUTEX_BITSET_MATCH_ANY);
    if (pass) {
        done += futex_wake_locked(ps2, k2, nwake2, LINUX_FUTEX_BITSET_MATCH_ANY);
    }
    ks_unlock(&g_futex_lock);
    return done;
}

/* One word, waited on: FUTEX_WAIT and WAIT_BITSET, and futex_wait. */
static long futex_wait_one(uint64_t addr, int priv, uint32_t expected, uint32_t bitset,
                           uint64_t deadline) {
    futex_word_t w;
    uint32_t leader;
    long r;

    if (addr == 0u) {
        return -VIBEOS_EINVAL;   /* the address is the row's: IN_IFM_ERR, EINVAL */
    }
    if ((r = linux_futex_key(addr, priv, &w.ps, &w.key)) != 0) {
        return r;
    }
    w.addr = addr;
    w.expected = expected;
    if ((r = futex_enqueue(&w, 1u, bitset, deadline, &leader)) != 0) {
        return r;
    }
    r = futex_sleep(leader, deadline, addr);
    return r < 0 ? r : 0;
}

static long linux_sys_futex(uint64_t addr, uint64_t op, uint64_t val, uint64_t utimeout,
                            uint64_t addr2, uint64_t val3) {
    int priv = (op & LINUX_FUTEX_PRIVATE_FLAG) != 0u;
    uint32_t cmd = (uint32_t)op & VIBEOS_FUTEX_OP_BITS;
    uint64_t deadline = 0;
    const void *kps;
    uint64_t key;
    long r;

    /* CLOCK_REALTIME is accepted only where a timeout can be absolute - and on
     * FUTEX_WAIT, since Linux 4.5. Every clock here is the same count, so it
     * changes nothing but what is refused. */
    if ((op & LINUX_FUTEX_CLOCK_REALTIME) &&
        cmd != LINUX_FUTEX_WAIT && cmd != LINUX_FUTEX_WAIT_BITSET) {
        return -VIBEOS_ENOSYS;
    }
    switch (cmd) {
        case LINUX_FUTEX_WAKE:
            if ((r = linux_futex_key(addr, priv, &kps, &key)) != 0) {
                return r;
            }
            return futex_wake_mask(kps, key, (uint32_t)val, LINUX_FUTEX_BITSET_MATCH_ANY);
        case LINUX_FUTEX_WAKE_BITSET:
            if ((uint32_t)val3 == 0u) {
                return -VIBEOS_EINVAL;
            }
            if ((r = linux_futex_key(addr, priv, &kps, &key)) != 0) {
                return r;
            }
            return futex_wake_mask(kps, key, (uint32_t)val, (uint32_t)val3);
        case LINUX_FUTEX_WAIT:
            /* A relative timeout, which every C library's timed wait passes
             * and which used to be ignored: a timed wait that nobody ended
             * waited for ever. */
            if ((r = futex_deadline(utimeout, 0, LINUX_CLOCK_MONOTONIC, &deadline)) != 0) {
                return r;
            }
            return futex_wait_one(addr, priv, (uint32_t)val, LINUX_FUTEX_BITSET_MATCH_ANY, deadline);
        case LINUX_FUTEX_WAIT_BITSET:
            /* Absolute, which is what lets a condition variable wait until a
             * time rather than for a length it would have to recompute. */
            if ((uint32_t)val3 == 0u) {
                return -VIBEOS_EINVAL;
            }
            if ((r = futex_deadline(utimeout, 1,
                                    (op & LINUX_FUTEX_CLOCK_REALTIME) ? LINUX_CLOCK_REALTIME
                                                                      : LINUX_CLOCK_MONOTONIC,
                                    &deadline)) != 0) {
                return r;
            }
            return futex_wait_one(addr, priv, (uint32_t)val, (uint32_t)val3, deadline);
        case LINUX_FUTEX_REQUEUE:
            return futex_requeue(addr, priv, addr2, priv, (uint32_t)val, (uint32_t)utimeout, 0, 0);
        case LINUX_FUTEX_CMP_REQUEUE:
            return futex_requeue(addr, priv, addr2, priv, (uint32_t)val, (uint32_t)utimeout, 1,
                                 (uint32_t)val3);
        case LINUX_FUTEX_WAKE_OP:
            return futex_wake_op(addr, priv, addr2, (uint32_t)val, (uint32_t)utimeout, (uint32_t)val3);
        default:
            /* Loudly, because this is how a thread library silently stops
             * working: it asks for an operation, is told it does not exist,
             * and carries on believing the wakeup it requested happened. The
             * priority-inheritance operations land here: no program this
             * kernel runs has asked for them. */
            ks_log(VIBEOS_LOG_WARN, 25u, addr, op, "futex: unsupported operation");
            return -VIBEOS_ENOSYS;
    }
}

/* ---- futex2 (Linux 6.7): the same operations, a flags word per futex ---------
 *
 * The flags say the word's size and whether it is private. Only 32-bit words
 * exist here, as on Linux today; any other size, NUMA, or a bit Linux does not
 * define is EINVAL. */
static int futex2_flags_ok(uint64_t flags) {
    return (flags & ~(uint64_t)(LINUX_FUTEX2_SIZE_MASK | LINUX_FUTEX2_PRIVATE)) == 0u &&
           (flags & LINUX_FUTEX2_SIZE_MASK) == LINUX_FUTEX2_SIZE_U32;
}

/* A futex2 timeout: absolute, on CLOCK_MONOTONIC or CLOCK_REALTIME only. */
static long futex2_deadline(uint64_t utimeout, uint64_t clk, uint64_t *deadline) {
    if (utimeout != 0u && VIBEOS_ARG_INT(clk) != LINUX_CLOCK_MONOTONIC &&
        VIBEOS_ARG_INT(clk) != LINUX_CLOCK_REALTIME) {
        return -VIBEOS_EINVAL;
    }
    return futex_deadline(utimeout, 1, clk, deadline);
}

static long linux_sys_futex_wake(uint64_t addr, uint64_t mask, uint64_t nr, uint64_t flags) {
    const void *ps;
    uint64_t key;
    long r;

    if (!futex2_flags_ok(flags) || (uint32_t)mask == 0u) {
        return -VIBEOS_EINVAL;
    }
    if ((r = linux_futex_key(addr, (flags & LINUX_FUTEX2_PRIVATE) != 0u, &ps, &key)) != 0) {
        return r;
    }
    return futex_wake_mask(ps, key, (uint32_t)(nr > 0x7FFFFFFFu ? 0x7FFFFFFFu : nr), (uint32_t)mask);
}

static long linux_sys_futex_wait(uint64_t addr, uint64_t val, uint64_t mask, uint64_t flags,
                                 uint64_t utimeout, uint64_t clk) {
    uint64_t deadline;
    long r;

    if (!futex2_flags_ok(flags) || (uint32_t)mask == 0u || val > 0xFFFFFFFFull) {
        return -VIBEOS_EINVAL;
    }
    if ((r = futex2_deadline(utimeout, clk, &deadline)) != 0) {
        return r;
    }
    return futex_wait_one(addr, (flags & LINUX_FUTEX2_PRIVATE) != 0u, (uint32_t)val,
                          (uint32_t)mask, deadline);
}

/* Read and judge a vector of futex2 words: each one's flags, no reserved bits,
 * a value that fits its size. */
static long futex2_read_vector(uint64_t uptr, uint32_t n, linux_futex_waitv_t *v) {
    uint32_t i;

    if (!linux_user_ok(uptr, (uint64_t)n * sizeof(*v), 0) ||
        vibeos_uaccess_copy(v, (const void *)(uintptr_t)uptr, (uint64_t)n * sizeof(*v)) != 0) {
        return -VIBEOS_EFAULT;
    }
    for (i = 0; i < n; i++) {
        if (!futex2_flags_ok(v[i].flags) || v[i].__reserved != 0u || v[i].val > 0xFFFFFFFFull) {
            return -VIBEOS_EINVAL;
        }
    }
    return 0;
}

static long linux_sys_futex_requeue(uint64_t uwaiters, uint64_t flags, uint64_t nwake,
                                    uint64_t nmove) {
    linux_futex_waitv_t v[2];
    long r;

    if (flags != 0u) {
        return -VIBEOS_EINVAL;
    }
    if ((r = futex2_read_vector(uwaiters, 2u, v)) != 0) {
        return r;
    }
    return futex_requeue(v[0].uaddr, (v[0].flags & LINUX_FUTEX2_PRIVATE) != 0u,
                         v[1].uaddr, (v[1].flags & LINUX_FUTEX2_PRIVATE) != 0u,
                         (uint32_t)nwake, (uint32_t)nmove, 1, (uint32_t)v[0].val);
}

/* futex_waitv: sleep on up to 128 words at once, and say which one woke us. */
static long linux_sys_futex_waitv(uint64_t uwaiters, uint64_t n, uint64_t flags,
                                  uint64_t utimeout, uint64_t clk) {
    static linux_futex_waitv_t v[LINUX_FUTEX_WAITV_MAX];     /* under g_waitv_lock */
    static futex_word_t words[LINUX_FUTEX_WAITV_MAX];
    static vibeos_lock_t g_waitv_lock;
    uint64_t deadline, first;
    uint32_t i, leader = 0;
    long r;

    if (flags != 0u || n == 0u || n > LINUX_FUTEX_WAITV_MAX || uwaiters == 0u) {
        return -VIBEOS_EINVAL;
    }
    if ((r = futex2_deadline(utimeout, clk, &deadline)) != 0) {
        return r;
    }
    /* The vector is read and keyed into static arrays - 128 words of each
     * would not fit a kernel stack - under a lock of their own, held only
     * until the sleeper is enqueued: what the sleep needs is in the table. */
    ks_lock_preemptible(&g_waitv_lock);
    if ((r = futex2_read_vector(uwaiters, (uint32_t)n, v)) == 0) {
        for (i = 0; i < (uint32_t)n && r == 0; i++) {
            words[i].addr = v[i].uaddr;
            words[i].expected = (uint32_t)v[i].val;
            r = linux_futex_key(v[i].uaddr, (v[i].flags & LINUX_FUTEX2_PRIVATE) != 0u,
                                &words[i].ps, &words[i].key);
        }
    }
    if (r == 0) {
        r = futex_enqueue(words, (uint32_t)n, LINUX_FUTEX_BITSET_MATCH_ANY, deadline, &leader);
    }
    first = words[0].addr;
    ks_unlock_preemptible(&g_waitv_lock);
    return r != 0 ? r : futex_sleep(leader, deadline, first);
}

/* ---- robust lists -------------------------------------------------------------
 *
 * A thread that dies holding a lock leaves every other thread waiting on it for
 * ever, unless the kernel knows which locks it held. A C library keeps a list of
 * them in user memory and tells the kernel where (set_robust_list); at exit the
 * kernel walks it and, for each lock word still naming the thread, marks it
 * OWNER_DIED and wakes one waiter - who takes the lock and is told by EOWNERDEAD
 * that what it protects may be half-changed. Bounded by Linux's limit, so a
 * list a program corrupted into a cycle ends. */

static long linux_sys_set_robust_list(uint64_t head, uint64_t len) {
    int me = ks_current();

    if (len != sizeof(linux_robust_list_head_t)) {
        return -VIBEOS_EINVAL;
    }
    if (me >= 0) {
        __atomic_store_n(&ks_id(me)->robust_head, head, __ATOMIC_RELAXED);   /* read by get_robust_list on another core (#254) */
    }
    return 0;
}

/* Another thread's list only for whoever could read its memory: the same
 * question /proc asks (Linux: ptrace read access). */
static long linux_sys_get_robust_list(uint64_t tid, uint64_t uhead, uint64_t ulen) {
    uint64_t head, len = sizeof(linux_robust_list_head_t);
    int t;

    if (VIBEOS_ARG_INT(tid) == 0) {
        t = ks_current();
        if (t < 0 || !ks_id(t)->is_user) {
            return -VIBEOS_ESRCH;
        }
        head = __atomic_load_n(&ks_id(t)->robust_head, __ATOMIC_RELAXED);
    } else {
        vibeos_cred_t me, them;
        vibeos_procstate_t *ps;

        /* The thread, its list head and a reference to its state, all taken
         * while the slot cannot change hands; the credentials read under
         * the lock they are written under. Taken apart, an exit between the
         * lookup and the reads let the slot's next tenant answer for the
         * thread that was asked about (issue #192). */
        ks_lock(ks_sched_lock(), __func__);
        t = ks_task_by_tid((uint32_t)tid);
        if (t < 0 || !ks_id(t)->is_user) {
            ks_unlock(ks_sched_lock());
            return -VIBEOS_ESRCH;
        }
        head = __atomic_load_n(&ks_id(t)->robust_head, __ATOMIC_RELAXED);
        ps = t != ks_current() ? linux_ps_hold(t) : 0;
        ks_unlock(ks_sched_lock());
        if (t != ks_current()) {
            if (!ps) {
                return -VIBEOS_ESRCH;
            }
            linux_cred(&me);
            ks_lock(&ps->files_lock, __func__);
            them = ps->cred;
            ks_unlock(&ps->files_lock);
            ks_procstate_put(ps);
            /* Linux's PTRACE_MODE_READ_REALCREDS: the shared rule with the
             * real ids, user and group. It compared the user's alone and
             * asked nothing of the groups (issue #193). */
            if (vibeos_cred_may_inspect(&me, me.uid, me.gid, &them) != 0) {
                return -VIBEOS_EPERM;
            }
        }
    }
    if (vibeos_uaccess_copy((void *)(uintptr_t)ulen, &len, sizeof(len)) != 0 ||
        vibeos_uaccess_copy((void *)(uintptr_t)uhead, &head, sizeof(head)) != 0) {
        return -VIBEOS_EFAULT;
    }
    return 0;
}

/* One lock word of a dying thread: if it still names the thread, mark it
 * OWNER_DIED, keep the waiters bit, and wake one waiter if there is one. A
 * word changed under us is read again; a word that cannot be reached ends the
 * walk, as Linux's does. */
static int futex_owner_died(uint64_t addr, uint32_t tid, int pending) {
    uint32_t seen, want;
    int guard;

    if ((addr & 3u) != 0u || !linux_user_ok(addr, 4u, 1) ||
        vibeos_uaccess_copy(&seen, (const void *)(uintptr_t)addr, 4u) != 0) {
        return -1;
    }
    for (guard = 0; guard < 64; guard++) {
        uint32_t old = seen;

        /* A pending entry whose word is 0: the thread died after taking the
         * lock's slot and before naming itself in it. Linux wakes a waiter so
         * the lock is not left with sleepers and no owner. */
        if (pending && seen == 0u) {
            (void)linux_futex_wake(ks_current() >= 0 ? ks_ps(ks_current()) : 0, addr, 1u);
            return 0;
        }
        if ((seen & LINUX_FUTEX_TID_MASK) != tid) {
            return 0;   /* not this thread's: leave it alone */
        }
        want = (seen & LINUX_FUTEX_WAITERS) | LINUX_FUTEX_OWNER_DIED;
        if (ks_user_cmpxchg32(addr, &seen, want) != 0) {
            return -1;
        }
        if (seen == old) {
            if (old & LINUX_FUTEX_WAITERS) {
                const void *ps;
                uint64_t key;

                /* Shared or private: a robust mutex is often process-shared,
                 * and its waiters are in other processes. */
                if (linux_futex_key(addr, 0, &ps, &key) == 0) {
                    (void)futex_wake_mask(ps, key, 1u, LINUX_FUTEX_BITSET_MATCH_ANY);
                }
            }
            return 0;
        }
    }
    return 0;
}

void linux_futex_exit_robust(int slot) {
    linux_robust_list_head_t h;
    uint64_t entry, head;
    uint32_t tid, n;

    if (slot < 0 || (head = __atomic_exchange_n(&ks_id(slot)->robust_head, 0, __ATOMIC_RELAXED)) == 0u) {
        return;
    }
    tid = ks_id(slot)->pid;
    if (!linux_user_ok(head, sizeof(h), 0) ||
        vibeos_uaccess_copy(&h, (const void *)(uintptr_t)head, sizeof(h)) != 0) {
        return;
    }
    /* The low bit of an entry pointer says the lock is a PI one; the word is
     * found the same way. */
    entry = h.next;
    for (n = 0; n < LINUX_ROBUST_LIST_LIMIT && entry != head && entry != 0u; n++) {
        uint64_t next;
        uint64_t at = entry & ~1ull;

        if (!linux_user_ok(at, 8u, 0) ||
            vibeos_uaccess_copy(&next, (const void *)(uintptr_t)at, 8u) != 0) {
            return;
        }
        /* The entry being added or removed when the thread died is handled
         * after the walk, not twice. */
        if (at != (h.list_op_pending & ~1ull) &&
            futex_owner_died(at + (uint64_t)h.futex_offset, tid, 0) != 0) {
            return;
        }
        entry = next;
    }
    if (h.list_op_pending != 0u) {
        (void)futex_owner_died((h.list_op_pending & ~1ull) + (uint64_t)h.futex_offset, tid, 1);
    }
}

/* ---- the syscalls this file implements --------------------------------------- */
#define LINUX_FUTEX_SYSCALLS(X) \
    X(202, futex,            FUTEX,           PTRS(IN_IFM_ERR(1, VIBEOS_FUTEX_OP_BITS, LINUX_FUTEX_WAIT, 0, 4, VIBEOS_EINVAL)), linux_sys_futex(ARG(0), ARG(1), ARG(2), ARG(3), ARG(4), ARG(5))) \
    X(273, set_robust_list,  SET_ROBUST_LIST, NOPTR, linux_sys_set_robust_list(ARG(0), ARG(1))) \
    X(274, get_robust_list,  GET_ROBUST_LIST, PTRS(OUT(1, 8), OUT(2, 8)), linux_sys_get_robust_list(ARG(0), ARG(1), ARG(2))) \
    X(454, futex_wake,       FUTEX,           NOPTR, linux_sys_futex_wake(ARG(0), ARG(1), ARG(2), ARG(3))) \
    X(455, futex_wait,       FUTEX,           NOPTR, linux_sys_futex_wait(ARG(0), ARG(1), ARG(2), ARG(3), ARG(4), ARG(5))) \
    X(456, futex_requeue,    FUTEX,           NOPTR, linux_sys_futex_requeue(ARG(0), ARG(1), ARG(2), ARG(3))) \
    X(449, futex_waitv,      FUTEX,           NOPTR, linux_sys_futex_waitv(ARG(0), ARG(1), ARG(2), ARG(3), ARG(4)))

LINUX_DEFINE_SYSCALLS(futex, LINUX_FUTEX_SYSCALLS)
