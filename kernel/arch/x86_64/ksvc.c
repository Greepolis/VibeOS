/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Kernel services (include/vibeos/ksvc.h) as this machine provides them.
 *
 * Everything a syscall personality asks of the kernel, answered from the task
 * table, the locks, the page tables and the trap frame that live here. Most of
 * it is one line over a function that already existed; the header is the point,
 * not this file. What is more than a line is what used to sit inside the Linux
 * handlers and is really about the machine: the per-process mm lock's interrupt
 * window, the leaf bits of a fresh page, reading an entry for pageinfo, a fork's
 * or a thread's saved registers, an exec's entry, a signal frame, the TLS MSR.
 *
 * docs/abi/phases.md, A2. */

#include "vibeos/device.h"
#include "vibeos/sched_policy.h"
#include "arch_hw_internal.h"

_Static_assert(VIBEOS_HW_MAX_TASKS <= LINUX_FUTEX_TABLE,
               "the futex table holds one waiter per task");

static vibeos_x86_64_isr_frame_t *hw_regs(ks_regs_t *r) {
    return (vibeos_x86_64_isr_frame_t *)(void *)r;
}

static const vibeos_x86_64_isr_frame_t *hw_regs_c(const ks_regs_t *r) {
    return (const vibeos_x86_64_isr_frame_t *)(const void *)r;
}

/* ---- the entry --------------------------------------------------------------
 *
 * The Linux ABI on x86-64: nr in rax, arguments in rdi, rsi, rdx, r10, r8, r9.
 * Reached from both the native `syscall` trampoline and the int 0x80 gate. */
long vibeos_x86_64_linux_syscall(vibeos_x86_64_isr_frame_t *frame,
                                 uint64_t nr, uint64_t a1, uint64_t a2, uint64_t a3) {
    uint64_t a[6];

    a[0] = a1;
    a[1] = a2;
    a[2] = a3;
    a[3] = frame->r10;
    a[4] = frame->r8;
    a[5] = frame->r9;
    return linux_syscall((struct ks_regs *)(void *)frame, nr, a);
}

/* Bound at exec, read here: a task speaks one personality at a time, and the
 * one it was given decides how its registers are read. Both entries - the
 * `syscall` instruction and int 0x80 - ask, so neither is a way into the other
 * personality's table. */
long vibeos_x86_64_syscall_any(vibeos_x86_64_isr_frame_t *frame) {
    int cur = hw_current_task();
    const hw_personality_t *p = cur >= 0 ? hw_personality_of_abi(g_tasks[cur].abi) : 0;

    if (p) {
        return p->syscall(frame);
    }
    return vibeos_x86_64_linux_syscall(frame, frame->rax, frame->rdi, frame->rsi, frame->rdx);
}

/* ---- tasks ------------------------------------------------------------------ */

int ks_current(void) { return hw_current_task(); }
uint32_t ks_slots(void) { return (uint32_t)VIBEOS_HW_MAX_TASKS; }
vibeos_task_t *ks_id(int slot) { return &g_tasks[slot].id; }
vibeos_procstate_t *ks_ps(int slot) { return g_tasks[slot].ps; }
void ks_set_ps(int slot, vibeos_procstate_t *ps) { g_tasks[slot].ps = ps; }
vibeos_image_t *ks_image(int slot) { return &g_tasks[slot].proc; }
uint32_t ks_seq(int slot) { return g_tasks[slot].alloc_seq; }
const vibeos_abi_t *ks_abi(int slot) { return g_tasks[slot].abi; }
uint64_t ks_cr3(int slot) { return g_tasks[slot].cr3; }
void ks_mark_ready(int slot, const char *where) { HW_TASK_MARK(slot, ready_by, where); }
void ks_mark_aspace(int slot, const char *where) { HW_TASK_MARK(slot, aspace_killed_by, where); }

vibeos_lock_t *ks_sched_lock(void) { return &g_sched_lock; }
int ks_set_state(int slot, vibeos_task_state_t to, const char *why) {
    return hw_task_set_state(slot, to, why);
}
int ks_task_by_pid(uint32_t pid) { return hw_task_by_pid(pid); }
int ks_task_by_tid(uint32_t tid) { return hw_task_by_tid(tid); }
int ks_task_alloc_for_user(const char *what) { return hw_task_alloc_for_user(what); }
void ks_task_release(int slot) { hw_task_release(slot); }
uint32_t ks_next_pid(void) { return (uint32_t)__sync_fetch_and_add(&g_next_pid, 1u); }
void ks_task_exit(uint64_t code) { hw_task_exit(code); }
void ks_task_exit_group(uint64_t code) { hw_task_exit_group(code); }
void ks_task_kill_group(uint32_t sig) { hw_task_kill_group(sig); }

/* ---- locks and waiting ---------------------------------------------------------- */

void ks_lock(vibeos_lock_t *l, const char *fn) { hw_spin_lock_named(l, fn); }
void ks_unlock(vibeos_lock_t *l) { hw_spin_unlock(l); }
void ks_lock_preemptible(vibeos_lock_t *l) { hw_spin_lock_preemptible(l); }
void ks_unlock_preemptible(vibeos_lock_t *l) { hw_spin_unlock_preemptible(l); }
void ks_irq_off(void) { __asm__ __volatile__("cli"); }
void ks_irq_on(void) { __asm__ __volatile__("sti"); }
void ks_idle(void) { __asm__ __volatile__("sti; hlt" ::: "memory"); }
/* `held`: a wait for an event, which may have come since it was asked: it is
 * looked for after the mark that lets the waker end the hlt, or it would be
 * found at the next tick. */
static void hw_block_point(const vibeos_task_t *held) {
    int cur = hw_this_cpu()->current_task;

    /* Waiting, for /proc's S; the dispatcher clears it when the call returns. */
    if (cur >= 0 && cur < VIBEOS_HW_MAX_TASKS) {
        g_tasks[cur].id.sleeping = 1;
    }
    hw_sched_point("block");
    /* Parked until the next tick, or until something changes on another core
     * (hw_wake_parked). The task may come back on another core, and then the
     * mark is left on this one: it costs one needless wake. */
    __asm__ __volatile__("cli" ::: "memory");
    __atomic_store_n(&hw_this_cpu()->parked, 1u, __ATOMIC_SEQ_CST);
    if (held && (__atomic_load_n(&held->wait_held, __ATOMIC_SEQ_CST) == VIBEOS_WAIT_LET_GO ||
                 __atomic_load_n(&g_wait_events, __ATOMIC_SEQ_CST) != held->wait_mark)) {
        __asm__ __volatile__("sti" ::: "memory");
    } else {
        hw_tell_self();
        __asm__ __volatile__("sti; hlt" ::: "memory");
    }
    __atomic_store_n(&hw_this_cpu()->parked, 0u, __ATOMIC_RELEASE);
}
void ks_block_point(void) { hw_block_point(0); }
void ks_wait_tick(void) { hw_block_point(0); }

uint32_t ks_wait_mark(void) {
    int cur = hw_current_task();

    if (cur >= 0) {
        g_tasks[cur].id.wait_no_later = 0;
        g_tasks[cur].id.wait_names = 0;
        __atomic_store_n(&g_tasks[cur].id.wait_held, (uint8_t)VIBEOS_WAIT_ARMED, __ATOMIC_SEQ_CST);
    }
    return __atomic_load_n(&g_wait_events, __ATOMIC_SEQ_CST);
}
void ks_wait_name(uint64_t names) {
    int cur = hw_current_task();

    if (cur >= 0) {
        g_tasks[cur].id.wait_names |= names;
    }
}
void ks_wait_no_later(uint64_t tick) {
    int cur = hw_current_task();

    if (cur >= 0 && (g_tasks[cur].id.wait_no_later == 0u || tick < g_tasks[cur].id.wait_no_later)) {
        g_tasks[cur].id.wait_no_later = tick;
    }
}
void ks_wait_event(uint32_t mark, uint64_t until) {
    int cur = hw_current_task();
    uint64_t end = g_timer_ticks + VIBEOS_HW_TIMER_HZ / 10u;
    uint8_t armed = (uint8_t)VIBEOS_WAIT_ARMED, how;
    vibeos_task_t *t;

    if (cur < 0) {
        ks_block_point();
        return;
    }
    t = &g_tasks[cur].id;
    if (until != 0u && until < end) {
        end = until;
    }
    if (t->wait_no_later != 0u && t->wait_no_later < end) {
        end = t->wait_no_later;
    }
    if (__atomic_load_n(&g_wait_events, __ATOMIC_SEQ_CST) != mark) {
        ks_breathe();   /* something has happened already; a tick may still get in */
        return;
    }
    t->wait_mark = mark;
    t->wait_until = end;
    /* Only the ordinary class. "Nothing of a higher class is runnable" is an
     * answer a core keeps until a task changes state (hc_task_gen), and the end
     * of a hold is not one: a real-time waiter would wait out a slice. */
    how = vibeos_sched_policy_class((uint32_t)cur) == VIBEOS_SCHED_NORMAL ? (uint8_t)VIBEOS_WAIT_HELD
                                                                         : (uint8_t)VIBEOS_WAIT_UNHELD;
    if (!__atomic_compare_exchange_n(&t->wait_held, &armed, how, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {
        return;   /* let go of since the mark */
    }
    if (how == VIBEOS_WAIT_HELD) {
        __atomic_add_fetch(&vibeos_task_stats()->waits_held, 1u, __ATOMIC_RELAXED);
    }
    do {
        hw_block_point(t);
    } while (__atomic_load_n(&g_wait_events, __ATOMIC_SEQ_CST) == mark && g_timer_ticks < end &&
             !hw_signal_interrupts(cur) && __atomic_load_n(&t->wait_held, __ATOMIC_ACQUIRE) != VIBEOS_WAIT_LET_GO);
    __atomic_store_n(&t->wait_held, (uint8_t)VIBEOS_WAIT_LET_GO, __ATOMIC_RELEASE);
}
void ks_wait_until(uint64_t tick) {
    int cur = hw_current_task();
    uint64_t end = g_timer_ticks + VIBEOS_HW_TIMER_HZ / 10u;
    vibeos_task_t *t;

    if (cur < 0 || vibeos_sched_policy_class((uint32_t)cur) != VIBEOS_SCHED_NORMAL) {
        ks_block_point();   /* as ks_wait_event, and for its reason */
        return;
    }
    t = &g_tasks[cur].id;
    t->wait_until = tick < end ? tick : end;
    __atomic_store_n(&t->wait_held, (uint8_t)VIBEOS_WAIT_ASLEEP, __ATOMIC_SEQ_CST);
    do {
        ks_block_point();
    } while (g_timer_ticks < t->wait_until && !hw_signal_interrupts(cur));
    __atomic_store_n(&t->wait_held, (uint8_t)VIBEOS_WAIT_LET_GO, __ATOMIC_RELEASE);
}
void ks_breathe(void) {
    uint64_t rflags;

    hw_tlb_service_flush();   /* asked for already, and answered without waiting */
    if (!hw_may_switch_here()) {
        return;
    }
    hw_sched_point("breathe");
    /* Two instructions with interrupts on: the first after sti is still
     * shadowed. The state comes back as it was, since a call that has waited
     * already runs with them on. */
    __asm__ __volatile__("pushfq; popq %0; sti; nop; nop; cli" : "=r"(rflags)::"memory");
    hw_tlb_service_flush();
    if (rflags & 0x200ull) {
        __asm__ __volatile__("sti" ::: "memory");
    }
}
int ks_others_runnable(void) {
    uint32_t i;

    for (i = 0; i < (uint32_t)VIBEOS_HW_MAX_TASKS; i++) {
        if (hw_task_runnable(0, i, 0)) {
            return 1;   /* ready, not idle, on no core: so not the caller either */
        }
    }
    return 0;
}
void ks_wake_waiters(void) { hw_wake_parked(); }
void ks_wake_name(uint64_t name) { hw_wake_named(name); }
int ks_signal_interrupts(int slot) { return hw_signal_interrupts(slot); }
int ks_signal_raise(int slot, uint32_t sig) { return hw_signal_raise(slot, sig); }
int ks_task_nice(int slot) { return vibeos_sched_policy_nice((uint32_t)slot); }
int ks_task_set_nice(int slot, int nice) { return vibeos_sched_policy_set_nice((uint32_t)slot, nice); }
int ks_task_set_class(int slot, vibeos_sched_class_t cls, uint32_t rt_prio) {
    return vibeos_sched_policy_set_class((uint32_t)slot, cls, rt_prio);
}
vibeos_sched_class_t ks_task_class(int slot) { return vibeos_sched_policy_class((uint32_t)slot); }
uint32_t ks_task_rt_prio(int slot) { return vibeos_sched_policy_rt_prio((uint32_t)slot); }
uint32_t ks_class_quantum(vibeos_sched_class_t cls) { return vibeos_sched_policy_quantum(cls); }
uint32_t ks_task_affinity(int slot) { return vibeos_sched_policy_affinity((uint32_t)slot); }
int ks_task_set_affinity(int slot, uint32_t mask) {
    uint64_t runnable = 0;
    uint32_t i;
    int r = vibeos_sched_policy_set_affinity((uint32_t)slot, mask);

    /* Not on a core it may now use: placed with the tasks those cores run, as
     * Linux places a migrated task (vibeos_sched_policy_place). A task already
     * on an allowed core is left alone, so a program cannot buy priority by
     * setting its affinity in a loop. Under the scheduler's lock, as the
     * caller holds it. */
    if (r != 0 || mask == 0u) {
        return r;
    }
    for (i = 0; i < VIBEOS_HW_MAX_CPUS; i++) {
        if (g_cpus[i].online && g_cpus[i].current_task == slot && (mask & (1u << i))) {
            return r;
        }
    }
    for (i = 0; i < (uint32_t)VIBEOS_HW_MAX_TASKS; i++) {
        if (hw_task_runnable(0, i, 0u)) {
            runnable |= 1ull << i;
        }
    }
    /* And whatever those cores are running now: it is what the task will meet
     * when their slices end. Left out, the placement was against the waiting
     * tasks only, and a busy task on core 1 with less run than any of them
     * kept beating it there - the first version of this, on a loaded host. */
    for (i = 0; i < VIBEOS_HW_MAX_CPUS; i++) {
        int c = g_cpus[i].current_task;

        if (g_cpus[i].online && (mask & (1u << i)) && c >= 0 && c != slot &&
            !g_tasks[c].id.is_idle) {
            runnable |= 1ull << (uint32_t)c;
        }
    }
    vibeos_sched_policy_place((uint32_t)slot, mask, runnable);
    return r;
}
int ks_cpu_running(uint32_t cpu) {
    return cpu < VIBEOS_HW_MAX_CPUS && g_cpus[cpu].online ? g_cpus[cpu].current_task : -1;
}
uint32_t ks_cpus_online_mask(void) {
    uint32_t i, m = 0;

    for (i = 0; i < VIBEOS_HW_MAX_CPUS; i++) {
        if (g_cpus[i].online) {
            m |= 1u << i;
        }
    }
    return m;
}
void ks_membarrier(int global) { hw_membarrier(global); }
int ks_signal_send(int slot, uint32_t sig, const vibeos_siginfo_t *info) { return hw_signal_send(slot, sig, info); }
int ks_signal_take(int slot, uint32_t sig, vibeos_siginfo_t *out) { return hw_signal_take(slot, sig, out); }
int ks_signal_default_kills(uint32_t sig) { return hw_signal_default_kills(sig); }
int ks_signal_default_stops(uint32_t sig) { return hw_signal_default_stops(sig); }
int ks_group_stop(int slot, uint32_t sig) { return hw_group_stop(slot, sig); }
int ks_stop_self(int slot, int alone) { return hw_stop_self(slot, alone); }
void ks_thread_unsuspend(int slot) { hw_thread_unsuspend(slot); }

/* ---- time ------------------------------------------------------------------------- */

uint64_t ks_ticks(void) { return g_timer_ticks; }
int ks_boot_slot(void) { return g_boot_slot; }
uint32_t ks_keyboard_layout(int set) { return hw_keyboard_layout(set); }
uint32_t ks_hz(void) { return VIBEOS_HW_TIMER_HZ; }
uint64_t ks_wall_base_ticks(void) { return g_wall_base_ticks; }

_Static_assert(KS_POWER_OFF == VIBEOS_POWER_OFF && KS_POWER_RESTART == VIBEOS_POWER_RESTART &&
               KS_POWER_HALT == VIBEOS_POWER_HALT, "one numbering for the machine's end");
void ks_power(int how) { vibeos_x86_64_power(how); }
int ks_console_palette(const uint8_t *set, uint8_t *get) { return vibeos_display_palette(set, get); }
int ks_screen_size(uint32_t *w, uint32_t *h) { return vibeos_display_pixels(w, h); }
void ks_screen_lend(int on) { vibeos_display_lend(on); }
void ks_screen_draw(uint32_t x, uint32_t y, const uint32_t *px, uint32_t n) { vibeos_display_draw(x, y, px, n); }

/* ---- user memory -------------------------------------------------------------------- */

int ks_user_ok(uint64_t base, uint64_t len, int write) { return hw_user_range_ok(base, len, write); }
int ks_user_addr_ok(uint64_t va) { return hw_user_addr_ok(va); }
int ks_user_range_why(uint64_t va, uint64_t len, int write, uint32_t *why) {
    return hw_user_range_why(va, len, write, why);
}
int ks_copy_user_string(uint64_t uptr, char *dst, int max) { return hw_copy_user_string(uptr, dst, max); }
int ks_mount(const vibeos_mounttab_entry_t *e) { return hw_mount_one(e); }
int ks_umount(const char *path) { return hw_umount_one(path); }

/* ---- whole disks (F3 step 4) --------------------------------------------------------- */

/* Disk i is adapter i (blk.c), named by its driver and its place among that
 * driver's disks: Linux's vd for virtio-blk and sd for a SATA disk, with the
 * majors Linux gives them (254 is where virtio-blk's dynamic major lands). */
int ks_disk_get(uint32_t i, ks_disk_t *out) {
    vibeos_blk_driver_t info;
    const char *drv;
    uint32_t k, nth = 0, virtio;
    int dev;

    if (i >= vibeos_x86_64_blk_adapter_count()) {
        return -1;
    }
    drv = vibeos_x86_64_blk_adapter_name(i);
    virtio = drv[0] == 'v';
    for (k = 0; k < i; k++) {
        if ((vibeos_x86_64_blk_adapter_name(k)[0] == 'v') == (virtio != 0u)) {
            nth++;
        }
    }
    dev = vibeos_x86_64_blk_adapter_device(i);
    if (dev < 0 || nth >= 16u || vibeos_blk_info((uint32_t)dev, &info) != 0) {
        return -1;
    }
    out->name[0] = virtio ? 'v' : 's';
    out->name[1] = 'd';
    out->name[2] = (char)('a' + nth);
    out->name[3] = 0;
    out->rdev = ((virtio ? 254u : 8u) << 8) | (nth * 16u);
    out->sectors = info.sectors;
    /* The boot disk holds every mounted volume this kernel has on a disk -
     * the root and the system partition are its partitions - and the log
     * disk is written by the kernel without a filesystem. A mount on any
     * other disk is F4's, and adds itself here. */
    out->busy = i == vibeos_x86_64_blk_boot_adapter() || dev == hw_logsink_device();
    return 0;
}

int ks_disk_range_busy(uint32_t i, uint64_t first, uint64_t sectors) {
    ks_disk_t d;

    if (ks_disk_get(i, &d) != 0) {
        return 1;
    }
    if (!d.busy) {
        return 0;
    }
    return i != vibeos_x86_64_blk_boot_adapter() ||
           vibeos_x86_64_blk_adapter_device(i) == hw_logsink_device() || hw_boot_range_busy(first, sectors);
}

int ks_disk_range_take(uint32_t i, uint64_t first, uint64_t sectors) {
    if (i != vibeos_x86_64_blk_boot_adapter() || vibeos_x86_64_blk_adapter_device(i) == hw_logsink_device()) {
        return -1;
    }
    return hw_boot_range_take(first, sectors);
}

uint32_t ks_disk_count(void) { return vibeos_x86_64_blk_adapter_count(); }

int ks_disk_rw(uint32_t i, uint64_t lba, uint32_t n, void *buf, int write) {
    int dev = vibeos_x86_64_blk_adapter_device(i);

    if (dev < 0) {
        return -VIBEOS_EIO;
    }
    if (write) {
        return vibeos_blk_write((uint32_t)dev, lba, n, buf) == 0 ? 0 : -VIBEOS_EIO;
    }
    return vibeos_blk_read((uint32_t)dev, lba, n, buf) == 0 ? 0 : -VIBEOS_EIO;
}

int ks_disk_flush(uint32_t i) {
    int dev = vibeos_x86_64_blk_adapter_device(i);

    return (dev >= 0 && vibeos_blk_barrier((uint32_t)dev) == 0) ? 0 : -VIBEOS_EIO;
}

uint32_t ks_disk_cut(uint32_t i, uint32_t n) { return vibeos_x86_64_blk_cut(i, n); }

#define HW_RANGE_LEVEL1      4u
#define HW_RANGE_LEVEL2      5u

/* The codes as words, because a number in a log has to be looked up and a
 * reason that has to be looked up is one people stop reading. Which level of
 * the walk failed is the whole diagnostic here: an absent PML4 entry and a leaf
 * that is present but not user-accessible are completely different bugs. */
const char *ks_user_range_why_name(uint32_t why) {
    switch (why) {
        case HW_RANGE_OK:       return "ok";
        case HW_RANGE_NO_TASK:  return "no_current_user_task";
        case HW_RANGE_WRAP:     return "address_wrapped";
        case HW_RANGE_LEVEL0:   return "pml4_absent_or_not_user";
        case HW_RANGE_LEVEL1:   return "pdpt_absent_or_not_user";
        case HW_RANGE_LEVEL2:   return "pd_absent_or_not_user";
        case HW_RANGE_LEAF:     return "leaf_absent_or_not_user";
        case HW_RANGE_READONLY: return "leaf_not_writable";
        default:                return "?";
    }
}

/* ---- the address space ---------------------------------------------------------------
 *
 * One address-space mutation at a time per process. A compare-exchange flag,
 * not a spinlock: the work under it can be many pages, and a spinlock would
 * hold them all with the timer off. Every thread of a process shares the ps,
 * so this serialises brk against fork's read of the same tables and list -
 * and mmap, munmap and mprotect as each is converted to take it.
 *
 * Not bounded by a panic any more (H-052): the wait is preemptible, so a long
 * one is this thread's problem, and a bound that rebooted the machine made any
 * long operation under the lock an unprivileged way to do it. A wait past the
 * old bound says so once in the log. */
/* `other`, MM_OTHER: the lock is another process's, taken only to read it. Its
 * holder is not this caller's to wait out for ever (M-316): a path that
 * never releases would leave `ps` reading /proc spinning with no way out,
 * so a signal ends the wait instead and the caller says EINTR. */
enum { MM_OWN = 0, MM_OTHER = 1, MM_EXITING = 2 };

static int mm_lock_wait(vibeos_procstate_t *ps, int other) {
    const uint64_t since = hw_tsc();
    uint64_t rflags, spins = 0;
    int said = 0;

    /* The caller's interrupt state, restored on acquire. Callers are syscalls,
     * so this is masked - but the spin below must unmask, so it is captured. */
    __asm__ __volatile__("pushfq; popq %0" : "=r"(rflags));
    for (;;) {
        uint32_t zero = 0;
        /* The holder's slot plus one, not just "busy": a fault that finds the
         * lock held by the very task that faulted is a store to user memory
         * made under it, which no amount of retrying ends (hw_stack_grow). */
        uint32_t me = (uint32_t)(hw_current_task() + 1);
        if (__atomic_compare_exchange_n(&ps->mm->mm_busy, &zero, me ? me : 1u, 0,
                                        __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
            if (rflags & 0x200ull) {
                __asm__ __volatile__("sti" ::: "memory");
            }
            return 0;
        }
        /* Open a window for interrupts before trying again, because a core
         * spinning here must be able to acknowledge a TLB shootdown IPI. The
         * lock holder can be inside a shootdown that targets this very core: a
         * fork holds this lock across clone_cow, which revokes the parent's
         * write permission and shoots down every core running the address
         * space, and mmap/munmap/mprotect of a sibling thread contend the same
         * lock on such a core. A syscall runs with interrupts masked, so
         * without this window that core could not answer until it left the
         * spin, and it would not leave until the holder released - the
         * shootdown's timeout panic, a deadlock. The spin holds no lock, so a
         * timer taken here is a safe preemption, and g_current_task is per-CPU
         * so identity survives it. Masked again before the next attempt, so
         * acquisition and the mutation run with interrupts as the caller had
         * them. */
        __asm__ __volatile__("sti; pause; cli" ::: "memory");
        /* And answer the flush without the interrupt, as the spin locks do
         * (hw_spin_lock_named). A one-instruction window is not one the
         * interrupt is sure to land in: under QEMU's TCG an interrupt is taken
         * between translated blocks, and the window opens and closes inside
         * one. Two threads of a process that ran madvise into the TLB
         * quarantine's shootdown spun here for ever while the holder waited
         * for exactly their flush (docs/abi/ L6 step 4). */
        hw_tlb_service_flush();
        /* Said once, then kept waiting (H-052). It was a panic, and a program
         * that held the lock across a long but finite operation - a huge
         * munmap, before H-049 - with a second thread calling any mm syscall
         * rebooted the machine. The wait is preemptible (the window above), so
         * a long one costs this thread and nobody else; a holder that truly
         * never releases leaves its own process stuck and the line in the log
         * naming it. */
        if (!said && hw_tsc() - since > 60u * g_tsc_hz) {
            said = 1;
            ks_log(VIBEOS_LOG_WARN, 7u, (uint64_t)__atomic_load_n(&ps->mm->mm_busy, __ATOMIC_RELAXED),
                   (uint64_t)hw_current_task(),
                   "mm lock held long (a0 = holder slot + 1, a1 = waiter slot); still waiting");
        }
        /* Past a tenth of a millisecond the core is given away until the lock
         * is let go of: its holder may be reading a file (M-424). */
        hw_word_wait(&ps->mm->mm_busy, ~0u, since);
        /* And, where that may not halt, a moment in which one is sure to land.
         * Four cores spun here in step with their timers never taken, and the
         * holder was a fifth thread, preempted and waiting for any of them
         * (WO-120): halted with interrupts on, a core takes its next tick and
         * lets it run. */
        if ((++spins & 0xFFFFu) == 0u) {
            __asm__ __volatile__("sti; hlt; cli" ::: "memory");
        }
        if (other == MM_OTHER && hw_current_task() >= 0 && hw_signal_interrupts(hw_current_task())) {
            if (rflags & 0x200ull) {
                __asm__ __volatile__("sti" ::: "memory");
            }
            return -1;
        }
        /* Its own process's lock cannot be given up - every caller assumes it
         * holds it on return - but a signal that kills the process ends the
         * wait by ending the process (M-316), as Linux's killable wait does.
         * A holder that never releases used to leave its siblings waiting
         * here past kill -9 for ever. Nothing is held at this point. Exit
         * itself waits as MM_EXITING: it is what this would start again. */
        if (other == MM_OWN && hw_current_task() >= 0) {
            uint32_t sig = hw_signal_fatal(hw_current_task());

            if (sig != 0u) {
                __asm__ __volatile__("sti" ::: "memory");
                hw_task_kill_group(sig);
            }
        }
    }
}

void ks_mm_lock(vibeos_procstate_t *ps) {
    (void)mm_lock_wait(ps, MM_OWN);
}

int ks_mm_lock_other(vibeos_procstate_t *ps) {
    return mm_lock_wait(ps, MM_OTHER) == 0 ? 0 : -VIBEOS_EINTR;
}

/* A thread's own exit. It comes from wherever the thread was - a wait it was
 * killed out of has interrupts on - and a holder that can be preempted leaves
 * its siblings spinning for a lock nobody is running to release. */
uint64_t ks_mm_lock_exiting(vibeos_procstate_t *ps) {
    uint64_t rflags;

    __asm__ __volatile__("pushfq; popq %0; cli" : "=r"(rflags) : : "memory");
    (void)mm_lock_wait(ps, MM_EXITING);
    return rflags;
}

void ks_mm_unlock_exiting(vibeos_procstate_t *ps, uint64_t was) {
    ks_mm_unlock(ps);
    if (was & 0x200ull) {
        __asm__ __volatile__("sti" ::: "memory");
    }
}

void ks_mm_unlock(vibeos_procstate_t *ps) {
    hw_word_give(&ps->mm->mm_busy, ~0u);
}

vibeos_vmspace_t ks_vm(int slot) { return hw_vm(&g_tasks[slot].proc.as); }

/* One fresh page. A guard (no access) is present and nothing else, so ring 3
 * faults on it; anything else is user-reachable, writable when asked, and
 * no-execute unless asked (M-036). The map takes its own reference on the
 * frame, so the allocation's is given back either way (D9). */
static uint64_t ks_leaf_of(vibeos_prot_t prot) {
    uint64_t leaf = PTE_PRESENT;

    /* The two marks that are not access rights say nothing about whether the
     * page is reachable: a PROT_NONE region with the NOWRITE ceiling is still
     * a guard. */
    if ((prot & ~(VIBEOS_PROT_SHARED | VIBEOS_PROT_NOWRITE)) != VIBEOS_PROT_NONE) {
        leaf |= PTE_USER;
        if (prot & VIBEOS_PROT_WRITE) {
            leaf |= PTE_WRITE;
        }
        if (!(prot & VIBEOS_PROT_EXEC)) {
            leaf |= PTE_NX;
        }
    }
    if (prot & VIBEOS_PROT_SHARED) {
        leaf |= VIBEOS_PTE_SHARED;   /* a fork hands it on as it is (L3) */
    }
    return leaf;
}

int ks_map_anon(int slot, uint64_t va, vibeos_prot_t prot) {
    void *page = hw_alloc_user_page();
    int r;

    if (!page) {
        return -1;
    }
    r = hw_map_page(&g_tasks[slot].proc.as, va, (uint64_t)(uintptr_t)page, ks_leaf_of(prot));
    hw_page_put((uint64_t)(uintptr_t)page);
    return r != 0 ? -1 : 0;
}

int ks_demand_fill(int slot, uint64_t va) {
    hw_task_t *t = &g_tasks[slot];
    const vibeos_vma_t *r;
    uint32_t tries;

    if (!t->ps) {
        return -1;
    }
    r = vibeos_vma_find(&t->ps->mm->vmas, va);
    if (!r || r->backing != VIBEOS_BACKING_FILE || r->state != VIBEOS_VMA_DEMAND) {
        return -1;
    }
    /* "Fault again" is a record being built by another core: bounded, as a
     * retried fault is not. */
    for (tries = 0; tries < 1000u; tries++) {
        vibeos_vmspace_t v = hw_vm(&t->proc.as);
        const uint64_t *e = vibeos_vmspace_entry(&v, va & ~0xFFFull);

        if (e && *e != 0u) {
            return 0;
        }
        if (hw_demand_file_fill(t->proc.abi, t->ps->mm, &t->proc.as, r, va & ~0xFFFull) <= 0) {
            return -1;
        }
    }
    return -1;
}

/* A page somebody else owns too. The kernel reaches memory by identity, so the
 * pointer a filesystem holds its page by is the frame's address. */
int ks_map_page_vm(vibeos_vmspace_t *v, uint64_t va, void *page, vibeos_prot_t prot) {
    return vibeos_vmspace_map_raw(v, va, (uint64_t)(uintptr_t)page, ks_leaf_of(prot)) != 0 ? -1 : 0;
}

int ks_map_page(int slot, uint64_t va, void *page, vibeos_prot_t prot) {
    vibeos_vmspace_t v = ks_vm(slot);

    return ks_map_page_vm(&v, va, page, prot);
}

void ks_page_unhold(void *page) {
    hw_page_put((uint64_t)(uintptr_t)page);
}

void *ks_shared_page(void) {
    uint64_t *page = (uint64_t *)hw_alloc_user_page();
    uint32_t i;

    for (i = 0; page && i < 512u; i++) {
        page[i] = 0;
    }
    return page;
}

void ks_page_hold(void *page) {
    vibeos_frame_get((uint64_t)(uintptr_t)page);
}

/* A mapping at an address the program chose goes in the high user window -
 * the 512 GiB of PML4 slot 1 - and nowhere else. The low window, where Linux
 * programs are linked, is carved out of the kernel's identity map a page at a
 * time, over physical memory reserved for exactly the image that lives there;
 * it is not somewhere to put an arbitrary mapping - but for a Windows program,
 * which has no image there and asks for memory below four gigabytes, it is the
 * one place there is (ks_low_arena, WO-001). */
int ks_user_fixed_ok(uint64_t base, uint64_t len) {
    const uint64_t lo = VIBEOS_HW_USER_BASE, hi = VIBEOS_HW_USER_BASE + (512ull << 30);

    return base >= lo && len <= hi - lo && base <= hi - len;
}

void ks_low_arena(uint64_t *lo, uint64_t *hi) {
    *lo = VIBEOS_HW_LOW_USER_BASE;
    *hi = VIBEOS_HW_LOW_USER_LIMIT;
}

int ks_map_user_pages(int slot, uint64_t va, uint64_t pages) {
    return hw_map_user_pages(&g_tasks[slot].proc.as, va, pages);
}
void ks_tlb_drain(void) { hw_tlbq_drain(); }
void ks_tlb_flush_page(uint64_t va) { hw_invlpg(va); }
void *ks_page_alloc(void) { return hw_alloc_page(); }
void ks_page_free(void *page, const char *why) { hw_free_page_why(page, why); }
uint64_t ks_heap_base(void) { return VIBEOS_HW_USER_HEAP_BASE; }
uint64_t ks_mmap_base(void) { return VIBEOS_HW_USER_MMAP_BASE; }
/* The high window's end, as hw_user_addr_ok draws it. */
uint64_t ks_user_top(void) { return VIBEOS_HW_USER_BASE + 0x8000000000ull; }
/* How large the stack may become, which is what RLIMIT_STACK reports. */
uint64_t ks_stack_bytes(void) { return (uint64_t)(VIBEOS_HW_USER_STACK_MAX_PAGES - 1u) * 4096ull; }

/* Describe the page behind one address of a task's own address space: the bits
 * of its entry, and - read from one pinned instant - the frame's identity, its
 * owners and its first word. */
void ks_pageinfo(int slot, uint64_t va, vibeos_pageinfo_t *out) {
    uint64_t *pte;
    uint64_t entry;

    out->frame = 0;
    out->flags = 0;
    out->owners = 0;
    out->first_word = 0;

    pte = hw_pte_lookup(&g_tasks[slot].proc.as, va);
    if (!pte) {
        return;
    }
    entry = __atomic_load_n(pte, __ATOMIC_ACQUIRE);
    if (entry & PTE_PRESENT) {
        uint64_t phys = entry & 0x000FFFFFFFFFF000ull;
        uint32_t id = vibeos_frame_id(phys);

        out->flags |= VIBEOS_PAGE_PRESENT;
        if (entry & PTE_WRITE)         { out->flags |= VIBEOS_PAGE_WRITE; }
        if (entry & PTE_USER)          { out->flags |= VIBEOS_PAGE_USER; }
        if (entry & PTE_COW)           { out->flags |= VIBEOS_PAGE_COW; }
        if (entry & VIBEOS_PTE_OWNED)  { out->flags |= VIBEOS_PAGE_OWNED; }
        if (entry & PTE_NX)            { out->flags |= VIBEOS_PAGE_NX; }
        if (entry & VIBEOS_PTE_SHARED) { out->flags |= VIBEOS_PAGE_SHARED; }
        /* Everything below describes one frame, so it is all read from the
         * same pinned instant (M-038). A sibling thread can munmap the page,
         * the frame can be released and handed to another process, and a
         * bare read through the address taken from an entry this function
         * does not own returns that process's first eight bytes - and an
         * identity and an owner count taken at different moments describe
         * different frames.
         *
         * Pin the frame first - try_get refuses one nobody owns - and then
         * confirm the entry still names it: had the frame been freed and
         * reused before the pin, the entry would have changed. Only then are
         * the identity, the count and the word this caller's own page's.
         * If the page is gone, the flags from the entry stay and the rest
         * reports nothing, which is the truth.
         *
         * A frame the allocator does not describe - the reserved low
         * identity window - reports no identity rather than a wrong one, and
         * has no owner to race with, so it is read as before. The word is
         * read through the kernel's identity map deliberately, not through
         * the caller's translation: the value of this field is that it does
         * not use the mapping under suspicion. */
        if (id == 0xFFFFFFFFu) {
            out->first_word = *(const volatile uint64_t *)(uintptr_t)phys;
        } else if (vibeos_frame_try_get(phys)) {
            if (__atomic_load_n(pte, __ATOMIC_ACQUIRE) == entry) {
                out->frame = (uint64_t)id + 1ull;   /* 0 stays "nothing" */
                /* Our own pin is one of the owners; the caller asked about
                 * the mappings that were there. */
                out->owners = vibeos_frame_owners(phys) - 1u;
                out->first_word = *(const volatile uint64_t *)(uintptr_t)phys;
            }
            (void)vibeos_frame_put(phys);
        }
    }
}

/* ---- processes ------------------------------------------------------------------------ */

vibeos_procstate_t *ks_procstate_new(void) { return hw_procstate_new(); }
void ks_procstate_put(vibeos_procstate_t *ps) { hw_procstate_put(ps); }

int ks_fork_aspace(int child, int parent) {
    if (hw_aspace_create(&g_tasks[child].proc.as) != 0 ||
        hw_aspace_copy_user(&g_tasks[child].proc.as, &g_tasks[parent].proc.as) != 0) {
        return -1;
    }
    return 0;
}

void ks_mm_share(vibeos_procstate_t *child, vibeos_procstate_t *parent) {
    hw_mm_share(child, parent);
}

void ks_share_aspace(int child, int parent) {
    g_tasks[child].proc.as = g_tasks[parent].proc.as;
}

void ks_unshare_aspace(int slot) {
    g_tasks[slot].proc.as.pml4 = 0;   /* not freed: it is the parent's */
}

void ks_set_user_sp(int slot, uint64_t sp) {
    g_tasks[slot].ctx.rsp = sp;
}

/* The child has not run yet and nothing else uses its tables, so its view of
 * the page is resolved here - a copy-on-write page becomes its own copy, as
 * the child's first store would make it - and the word is stored through the
 * identity map into the frame that view now names. */
int ks_poke_u32(int slot, uint64_t va, uint32_t val) {
    vibeos_vmspace_t v = ks_vm(slot);
    uint64_t *e;

    /* The address is the caller's to have judged (linux_user_ok, against the
     * parent's identical view): the range check has one call site. What is
     * asked here is only the child's own entry, and that it is the user's -
     * a Linux program's low window lies over the kernel's identity map. */
    if ((va & 3u) != 0u) {
        return -1;
    }
    e = vibeos_vmspace_entry(&v, va);
    if (!e || !(*e & PTE_PRESENT) || !(*e & PTE_WRITE) || !(*e & PTE_USER)) {
        if (vibeos_vmspace_fault(&v, va, 1) != 1 || !(e = vibeos_vmspace_entry(&v, va)) ||
            !(*e & PTE_PRESENT) || !(*e & PTE_WRITE) || !(*e & PTE_USER)) {
            return -1;
        }
    }
    *(volatile uint32_t *)(uintptr_t)((*e & 0x000FFFFFFFFFF000ull) | (va & 0xFFFull)) = val;
    return 0;
}

/* Another process's address space, held for one call (W7 step 1). The slot's
 * tenancy is asked under the scheduler's lock, which is where exit and exec
 * decide to free tables; see hw_aspace_pin. */
int ks_aspace_pin(int slot, uint32_t seq, vibeos_vmspace_t *out) {
    int pin = -1;

    ks_irq_off();
    hw_spin_lock_named(&g_sched_lock, __func__);
    if (g_tasks[slot].alloc_seq == seq && hw_slot_state(slot) != HW_TASK_FREE &&
        hw_slot_state(slot) != HW_TASK_ZOMBIE && g_tasks[slot].proc.as.pml4 != 0) {
        pin = hw_aspace_pin(g_tasks[slot].proc.as.pml4);
        if (pin >= 0) {
            *out = hw_vm(&g_tasks[slot].proc.as);
        }
    }
    hw_spin_unlock(&g_sched_lock);
    ks_irq_on();
    return pin;
}

void ks_aspace_unpin(int pin) {
    vibeos_hw_aspace_t gone;

    ks_irq_off();
    hw_spin_lock_named(&g_sched_lock, __func__);
    gone.pml4 = hw_aspace_unpin(pin);
    hw_spin_unlock(&g_sched_lock);
    ks_irq_on();
    if (gone.pml4) {
        hw_aspace_destroy_why(&gone, "aspace_pin_orphan");
    }
}

/* Part of one page of another address space, to or from `buf`: present and
 * the user's, and for a store writable - a copy-on-write page is copied, as
 * the fault would. 0, or -1 with nothing moved. The caller judged the address
 * against the process's regions under its mm lock. */
int ks_vm_copy(vibeos_vmspace_t *v, uint64_t va, void *buf, uint32_t len, int write) {
    uint64_t *e = vibeos_vmspace_entry(v, va & ~0xFFFull);
    uint64_t need = PTE_PRESENT | PTE_USER | (write ? PTE_WRITE : 0u);
    uint8_t *page;

    if (len == 0u || (va & 0xFFFull) + len > 4096u) {
        return -1;
    }
    if (!e || (*e & need) != need) {
        if (!write || vibeos_vmspace_fault(v, va & ~0xFFFull, 1) != 1 ||
            !(e = vibeos_vmspace_entry(v, va & ~0xFFFull)) || (*e & need) != need) {
            return -1;
        }
    }
    page = (uint8_t *)(uintptr_t)(*e & 0x000FFFFFFFFFF000ull);
    if (write) {
        __atomic_fetch_or(e, 1ull << 6, __ATOMIC_ACQ_REL);   /* the CPU's mark of a store (vibeos_vmspace_written) */
        __builtin_memcpy(page + (va & 0xFFFull), buf, len);
    } else {
        __builtin_memcpy(buf, page + (va & 0xFFFull), len);
    }
    return 0;
}

/* The owner's fault, taken for it: its page tables are held and its mm lock is
 * the caller's, which is what the fault path has too. A page-in lost to the
 * owner's own is a page that is there. */
int ks_vm_bring_in(vibeos_vmspace_t *v, const vibeos_mm_t *mm, const vibeos_vma_t *r, uint64_t va) {
    const uint64_t page = va & ~0xFFFull;
    vibeos_hw_aspace_t as;
    uint32_t tries;

    as.pml4 = v->root;
    for (tries = 0; tries < 1000u; tries++) {   /* "fault again", bounded: ks_demand_fill */
        const uint64_t *e = vibeos_vmspace_entry(v, page);

        if (vibeos_vmspace_swap_slot(v, page) >= 0) {
            if (hw_swap_bring_in(v, page) != 0 && vibeos_vmspace_swap_slot(v, page) >= 0) {
                return -1;
            }
            continue;
        }
        if ((e && *e != 0u) || !r || r->backing != VIBEOS_BACKING_FILE || r->state != VIBEOS_VMA_DEMAND) {
            return 0;
        }
        if (hw_demand_file_fill(g_tasks[ks_current()].proc.abi, mm, &as, r, page) <= 0) {
            return -1;
        }
    }
    return -1;
}

/* ks_map_anon, into a held address space rather than a slot's. */
int ks_vm_map_anon(vibeos_vmspace_t *v, uint64_t va, vibeos_prot_t prot) {
    vibeos_hw_aspace_t as;
    void *page = hw_alloc_user_page();
    int r;

    if (!page) {
        return -1;
    }
    as.pml4 = v->root;
    r = hw_map_page(&as, va, (uint64_t)(uintptr_t)page, ks_leaf_of(prot));
    hw_page_put((uint64_t)(uintptr_t)page);
    return r != 0 ? -1 : 0;
}

void ks_drop_aspace(int slot) {
    hw_aspace_destroy_why(&g_tasks[slot].proc.as, "fork_failed");
}

int ks_alloc_kstack(int slot) {
    hw_task_t *t = &g_tasks[slot];

    t->kstack_top = hw_alloc_kstack(&t->kstack_base, &t->kstack_pages);
    return t->kstack_top ? 0 : -1;
}

void ks_free_kstack(int slot) {
    hw_task_t *t = &g_tasks[slot];

    if (t->kstack_base != 0u) {
        hw_release_kstack(t->kstack_base, t->kstack_pages);
    }
    t->kstack_base = 0;
    t->kstack_pages = 0;
    t->kstack_top = 0;
}

void ks_fork_regs(int child, int parent, const ks_regs_t *frame) {
    hw_task_t *c = &g_tasks[child];
    hw_task_t *p = &g_tasks[parent];
    uint32_t fi;

    /* The parent's image, whole, on the child's own address space. Only the
     * entry point was copied here, so every other field of the child's image -
     * the path it was started from above all - was whatever the slot's last
     * tenant had left: a forked child that asked who it was (readlink of
     * /proc/self/exe) was told the name of a program that had exited. Nothing
     * showed it until docs/abi/ L1 step 8 made execve answer for the same name,
     * and BusyBox's shell - which runs each applet by executing "the program I
     * am" from a forked child - started the thread tests instead of sort.
     * CLAUDE.md, "a field written on one path and read on all of them". */
    {
        vibeos_hw_aspace_t own = c->proc.as;
        c->proc = p->proc;
        c->proc.as = own;
    }
    c->cr3 = hw_proc_cr3(&c->proc);
    c->cr3_set_by = "fork";
    c->ctx = *hw_regs_c(frame);   /* resume exactly where the parent is */
    /* Including the vector registers. "Exactly where the parent is" was only
     * ever true of the integer ones, and a child that resumes mid-expression
     * with somebody else's xmm is the same defect as not saving them at all. */
    if (parent == hw_current_task()) {
        /* As they are now, and not as the last switch left them: a rounding
         * mode set since was not the child's (M-358). */
        hw_fpu_save(p->fpu);
    }
    for (fi = 0; fi < HW_FPU_AREA; fi++) {
        c->fpu[fi] = p->fpu[fi];
    }
    c->ctx.rax = 0;               /* ... but fork() returns 0 in the child */
    c->fs_base = p->fs_base;      /* the copied image expects its TLS */
    c->gs_base = p->gs_base;      /* and its %gs                      */
    c->abi = p->abi;              /* and speaks as the parent does    */
}

void ks_thread_regs(int child, int parent, const ks_regs_t *frame,
                    uint64_t stack, uint64_t tls) {
    hw_task_t *c = &g_tasks[child];
    const hw_task_t *p = &g_tasks[parent];

    /* The same address space, by sharing the description rather than copying
     * the tables. hw_aspace_create is deliberately not called: two sets of
     * page tables would be two processes wearing one name. */
    c->proc = p->proc;
    c->cr3 = p->cr3;
    c->cr3_set_by = "clone_thread";
    /* And the same program, so the same personality: the slot was bound to
     * Linux when it was claimed, and an NT thread's first NtTerminateThread
     * arrived as Linux's syscall 214 and came back ENOSYS (W5 step 1). */
    c->abi = p->abi;
    c->ctx = *hw_regs_c(frame);
    c->ctx.rax = 0;            /* the child's return from clone() */
    c->ctx.rsp = stack;        /* on the stack the library gave it */
    c->ctx.rbp = 0;            /* no caller frame: this is a stack top */
    /* A clean FP environment, not the creator's. A new thread begins at a
     * function entry, so there is no partly-built vector value to inherit -
     * and inheriting one would mean two threads sharing a register file they
     * each believe is theirs. */
    hw_fpu_init_area(c->fpu);
    c->fs_base = tls;
    /* Linux's clone sets only %fs; %gs is the creator's, as on Linux. An NT
     * thread gets its own TEB from the NT side (W5). */
    c->gs_base = p->gs_base;
}

int ks_thread_regs_of(int child, int slot, uint32_t seq, const ks_regs_t *frame, uint64_t stack) {
    int ok;

    ks_irq_off();
    hw_spin_lock_named(&g_sched_lock, __func__);
    ok = g_tasks[slot].alloc_seq == seq && hw_slot_state(slot) != HW_TASK_FREE &&
         hw_slot_state(slot) != HW_TASK_ZOMBIE && g_tasks[slot].proc.as.pml4 != 0;
    if (ok) {
        /* Under the lock the child holds the tables before anyone decides
         * they are unheld: a task in SETUP counts (hw_aspace_shared_by_other). */
        ks_thread_regs(child, slot, frame, stack, 0u);
    }
    hw_spin_unlock(&g_sched_lock);
    ks_irq_on();
    return ok ? 0 : -1;
}

int ks_task_start_win64(int slot, uint64_t ip, uint64_t sp, uint64_t a0, uint64_t a1, uint64_t a2) {
    hw_task_t *c = &g_tasks[slot];

    if (!hw_user_addr_ok(ip) || !hw_user_addr_ok(sp)) {
        return -1;   /* iretq to a kernel or non-canonical rip faults in ring 0 */
    }
    c->ctx.rip = ip;
    c->ctx.rsp = sp;
    c->ctx.rcx = a0;
    c->ctx.rdx = a1;
    c->ctx.r8 = a2;
    c->ctx.rax = 0;
    /* A function entry: no direction flag, no single-step of the creator's. */
    c->ctx.rflags &= ~((1ull << 10) | (1ull << 8));
    return 0;
}

/* quota: none - one a lane; an exec waits for a lane. */
hw_exec_lane_t g_exec_lanes[VIBEOS_EXEC_LANES];

/* The first lane that is free: one shell's programs then follow one another in
 * the same, whose window still holds what it ran last. With none free, one to
 * wait for, by who is asking so that not all wait for the same. */
int hw_exec_enter(void) {
    int i;

    for (i = 0; i < VIBEOS_EXEC_LANES; i++) {
        if (hw_spin_try_preemptible(&g_exec_lanes[i].lock)) {
            break;
        }
    }
    if (i == VIBEOS_EXEC_LANES) {
        i = hw_current_task() < 0 ? 0 : hw_current_task() % VIBEOS_EXEC_LANES;
        __atomic_add_fetch(&vibeos_exec_stats()->lane_waits, 1ull, __ATOMIC_RELAXED);
        hw_spin_lock_preemptible(&g_exec_lanes[i].lock);
    }
    if (i != 0) {
        __atomic_add_fetch(&vibeos_exec_stats()->beside, 1ull, __ATOMIC_RELAXED);
    }
    return i;
}
void hw_exec_leave(int lane) { hw_spin_unlock_preemptible(&g_exec_lanes[lane].lock); }
int ks_exec_enter(void) { return hw_exec_enter(); }
void ks_exec_leave(int lane) { hw_exec_leave(lane); }
uint8_t *ks_exec_buffer(int lane, uint32_t *cap) {
    *cap = (uint32_t)sizeof(g_exec_lanes[lane].elf);
    return g_exec_lanes[lane].elf;
}
void ks_exec_interp_resolved(int lane, const char *path, uint64_t node_id, const void *mnt) {
    hw_exec_interp_t *r = &g_exec_lanes[lane].interp;
    uint32_t i = 0;

    r->set = 0;
    if (!path) {
        return;
    }
    while (path[i] && i + 1u < sizeof(r->path)) {
        r->path[i] = path[i];
        i++;
    }
    if (path[i]) {
        return;   /* longer than a path may be: nothing recorded, so refused */
    }
    r->path[i] = 0;
    r->node_id = node_id;
    r->mnt = mnt;
    r->set = 1;
}
long ks_read_file_cached(const char *path, void *buf, uint32_t cap, uint32_t *out_id) {
    return hw_read_file_cached(path, buf, cap, out_id);
}
long ks_read_file_node(vibeos_fsmount_t *mnt, const char *path, const vibeos_fs_node_t *node, void *buf,
                       uint32_t cap, uint32_t *out_id) {
    return hw_read_file_node(mnt, path, node, buf, cap, out_id);
}
int ks_exec_refuse(vibeos_exec_fail_t why, const char *path, const char *detail) {
    return hw_exec_refuse(why, path, detail);
}
int ks_image_create(vibeos_image_t *img, vibeos_procstate_t *ps,
                    const unsigned char *elf, uint64_t len, uint64_t staged,
                    const char *const *argv, const char *const *envp,
                    const char *path, uint32_t file_id, int lane) {
    return hw_proc_create(img, ps, elf, len, staged, argv, envp, path, file_id, lane);
}
void ks_image_drop(vibeos_image_t *img, const char *why) { hw_aspace_destroy_why(&img->as, why); }

void ks_exec_switch(int slot, const vibeos_image_t *img) {
    hw_task_t *t = &g_tasks[slot];
    vibeos_hw_aspace_t old_as = t->proc.as;   /* reclaim after switching CR3 */
    int shared;

    t->proc = *img;
    /* The personality goes with the image: a PE program speaks NT from its
     * first instruction, and an ELF one exec'd from it Linux again. */
    t->abi = img->abi ? img->abi : vibeos_abi_linux();
    t->cr3 = hw_proc_cr3(&t->proc);
    t->cr3_set_by = "execve";
    hw_write_cr3(t->cr3);

    hw_spin_lock_named(&g_sched_lock, __func__);
    shared = hw_aspace_shared_by_other(old_as.pml4, slot);
    hw_spin_unlock(&g_sched_lock);
    if (shared) {
        HW_TASK_MARK(slot, aspace_killed_by, "execve_kept_shared");
    } else {
        hw_aspace_destroy_why(&old_as, "execve");   /* old CR3 no longer active */
    }
}

void ks_exec_regs(int slot, ks_regs_t *regs, uint64_t entry, uint64_t sp) {
    unsigned char fresh[HW_FPU_AREA] __attribute__((aligned(64)));
    vibeos_x86_64_isr_frame_t *frame = hw_regs(regs);
    uint32_t k;

    for (k = 0; k < (uint32_t)sizeof(*frame); k++) {
        ((uint8_t *)(void *)frame)[k] = 0;
    }
    /* The vector registers too: they are live while the kernel runs, so the
     * next image began with the last one's - its data, its rounding and its
     * exception flags (WO-020; kernel32:thread found the flags). */
    hw_fpu_init_area(fresh);
    hw_fpu_restore(fresh);
    /* The old image is gone and its thread-local storage with it. Clear the
     * base here and in the register, because exec returns straight to user
     * space without passing through the scheduler's restore. */
    g_tasks[slot].fs_base = 0;
    hw_wrmsr(MSR_FS_BASE, 0);
    /* %gs is the image's: zero for an ELF one, the TEB for an NT one. */
    g_tasks[slot].gs_base = g_tasks[slot].proc.gs_base;
    hw_wrmsr(MSR_KERNEL_GS_BASE, g_tasks[slot].gs_base);   /* the task's, while the kernel runs */
    frame->rip = entry;
    frame->cs = VIBEOS_HW_USER_CODE_SEL;
    frame->rflags = 0x202;
    frame->rsp = sp;
    frame->ss = VIBEOS_HW_USER_DATA_SEL;
    /* An NT image's first thread starts in our ntdll with the PEB in its first
     * argument; an ELF one finds everything on its stack and this is zero. */
    frame->rcx = g_tasks[slot].proc.start_arg;
}

/* ---- registers ------------------------------------------------------------------------ */

uint64_t ks_regs_sp(const ks_regs_t *frame) { return hw_regs_c(frame)->rsp; }
uint64_t ks_regs_ret(const ks_regs_t *frame) { return hw_regs_c(frame)->rax; }

/* `syscall` and `int $0x80` are both two bytes, so stepping back two lands on
 * whichever the program used. */
void ks_regs_restart(ks_regs_t *regs, uint64_t nr) {
    vibeos_x86_64_isr_frame_t *frame = hw_regs(regs);

    frame->rax = nr;
    frame->rip -= 2u;
}
/* The registers by name, for a personality's signal frame (docs/abi/ L2). */
void ks_regs_get(const ks_regs_t *regs, vibeos_uregs_t *out) {
    const vibeos_x86_64_isr_frame_t *f = hw_regs_c(regs);

    out->r8 = f->r8;   out->r9 = f->r9;   out->r10 = f->r10; out->r11 = f->r11;
    out->r12 = f->r12; out->r13 = f->r13; out->r14 = f->r14; out->r15 = f->r15;
    out->rdi = f->rdi; out->rsi = f->rsi; out->rbp = f->rbp; out->rbx = f->rbx;
    out->rdx = f->rdx; out->rax = f->rax; out->rcx = f->rcx; out->rsp = f->rsp;
    out->rip = f->rip; out->rflags = f->rflags;
    out->cs = (uint16_t)f->cs;
    out->ss = (uint16_t)f->ss;
}

int ks_regs_set(ks_regs_t *regs, const vibeos_uregs_t *in) {
    vibeos_x86_64_isr_frame_t *f = hw_regs(regs);

    /* rip comes from memory the program can write; a non-canonical rip reaches
     * iretq and #GPs in ring 0 (H-018). The selectors and flags are forced
     * below, so this is the remaining ring-0 fault vector. rsp is left
     * unchecked - a bad rsp faults in ring 3 on the next push, killing the
     * task safely, which is true since hw_ctx_check stopped judging a user
     * context's rsp (H-046). Refused before anything is written. */
    if (!hw_user_addr_ok(in->rip)) {
        return -1;
    }
    f->r8 = in->r8;   f->r9 = in->r9;   f->r10 = in->r10; f->r11 = in->r11;
    f->r12 = in->r12; f->r13 = in->r13; f->r14 = in->r14; f->r15 = in->r15;
    f->rdi = in->rdi; f->rsi = in->rsi; f->rbp = in->rbp; f->rbx = in->rbx;
    f->rdx = in->rdx; f->rax = in->rax; f->rcx = in->rcx; f->rsp = in->rsp;
    f->rip = in->rip;
    /* Only user state, and the selectors are the user ones whatever the frame
     * said: nothing read out of user memory may decide privilege. The flags
     * keep the arithmetic ones, DF, OF and TF - which a program sets for itself
     * with popf, and which a debugger or a handler that steps sets here (WO-010);
     * every way into the kernel clears it. IF is always on, IOPL zero. */
    f->cs = VIBEOS_HW_USER_CODE_SEL;
    f->ss = VIBEOS_HW_USER_DATA_SEL;
    f->rflags = (in->rflags & 0x0000000000000DD5ull) | 0x202ull;
    return 0;
}

/* Where a task's user registers are while it is on no core: in its context, if
 * it was switched away from in ring 3, or - when that was inside the kernel -
 * in the frame that took it there. Every way in from ring 3 builds the
 * same frame at the very top of the task's own kernel stack (isr.S), and it is
 * what the way out returns through. */
static vibeos_x86_64_isr_frame_t *hw_user_frame(hw_task_t *t) {
    if ((t->ctx.cs & 3u) != 0u) {
        return &t->ctx;
    }
    return t->kstack_top == 0u ? 0
        : (vibeos_x86_64_isr_frame_t *)(uintptr_t)(t->kstack_top - sizeof(vibeos_x86_64_isr_frame_t));
}

int ks_suspended_regs(int slot, uint32_t seq, int set, vibeos_uregs_t *r, uint8_t *fpu) {
    hw_task_t *t = &g_tasks[slot];
    vibeos_x86_64_isr_frame_t *f;
    int out = -1;
    uint32_t k;

    ks_irq_off();
    hw_spin_lock_named(&g_sched_lock, __func__);
    if (t->alloc_seq == seq && hw_slot_state(slot) != HW_TASK_FREE &&
        hw_slot_state(slot) != HW_TASK_ZOMBIE && t->proc.as.pml4 != 0) {
        out = 0;
        /* Stopped, or never started, or on its way: one preempted in ring 3
         * runs on until its next entry finds the stop, while one inside the
         * kernel meets it before it returns. Off its core, or what is saved is
         * the time before. */
        if (t->id.nt_suspend != 0u && !__atomic_load_n(&t->on_cpu, __ATOMIC_ACQUIRE) &&
            (t->id.signal_stopped || hw_slot_state(slot) == (int)VIBEOS_TASK_SETUP || (t->ctx.cs & 3u) == 0u) &&
            (f = hw_user_frame(t)) != 0 && (f->cs & 3u) != 0u) {
            out = 1;
            if (!set) {
                ks_regs_get((const ks_regs_t *)(const void *)f, r);
            } else if (ks_regs_set((ks_regs_t *)(void *)f, r) != 0) {
                out = -2;
            }
            for (k = 0; k < 512u && out == 1; k++) {
                if (set) {
                    t->fpu[k] = k == 26u || k == 27u ? 0u : fpu[k];   /* MXCSR's reserved half: ks_fpu_restore */
                } else {
                    fpu[k] = t->fpu[k];
                }
            }
            if (set && out == 1) {
                t->fpu[HW_FPU_LEGACY] |= 3u;   /* the x87 and SSE state are what was written */
            }
        }
    }
    hw_spin_unlock(&g_sched_lock);
    ks_irq_on();
    return out;
}

/* The kernel is built without SSE (CMakeLists.txt), so while it runs on a
 * task's behalf the vector registers are still the task's: the context switch
 * restores them on the way in. What is live is what the program had. */
uint64_t ks_fpu_size(void) { return 512u; }

int ks_fpu_save(uint64_t uaddr) {
    unsigned char area[512] __attribute__((aligned(16)));
    uint32_t k;

    /* FXSAVE leaves bytes 464-511 (software's) and the reserved ones it does
     * not define as it found them, and here they are this kernel stack's old
     * contents - pointers among them - copied into every signal frame a
     * program can read (external review, 2026-10-07). Cleared first. */
    for (k = 0; k < sizeof(area); k++) {
        ((volatile unsigned char *)area)[k] = 0;
    }
    __asm__ __volatile__("fxsave (%0)" :: "r"(area) : "memory");
    return vibeos_uaccess_copy((void *)(uintptr_t)uaddr, area, sizeof(area)) == 0 ? 0 : -1;
}

uint64_t ks_xstate_size(void) { return hw_fpu_bytes(); }

int ks_xstate_save(uint64_t uaddr) {
    unsigned char area[HW_FPU_AREA] __attribute__((aligned(64)));
    uint32_t k;

    for (k = 0; k < sizeof(area); k++) {   /* as in ks_fpu_save */
        ((volatile unsigned char *)area)[k] = 0;
    }
    hw_fpu_save(area);
    return vibeos_uaccess_copy((void *)(uintptr_t)uaddr, area, hw_fpu_bytes()) == 0 ? 0 : -1;
}

int ks_xstate_restore(uint64_t uaddr, uint64_t bytes) {
    unsigned char area[HW_FPU_AREA] __attribute__((aligned(64)));
    uint32_t k;

    hw_fpu_init_area(area);
    if (bytes != HW_FPU_LEGACY && bytes != hw_fpu_bytes()) {
        return -1;
    }
    if (vibeos_uaccess_copy(area, (const void *)(uintptr_t)uaddr, bytes) != 0) {
        return -1;
    }
    /* The program wrote this, and xrstor faults - in ring 0 - on a component
     * it was not told to keep, on any other bit of the header, and on
     * MXCSR's reserved half. */
    area[26] = 0;
    area[27] = 0;
    area[HW_FPU_LEGACY] &= 7u;
    for (k = HW_FPU_LEGACY + 1u; k < HW_FPU_YMM; k++) {
        area[k] = 0;
    }
    hw_fpu_restore(area);
    return 0;
}

/* The word is the caller's to have judged, through linux_user_ok, as for the
 * copy: the range check has one call site (check-chokepoints.py). What this
 * adds is surviving the word going away between that and the exchange. */
int ks_user_cmpxchg32(uint64_t uaddr, uint32_t *expected, uint32_t desired) {
    if ((uaddr & 3u) != 0u) {
        return -1;
    }
    return vibeos_uaccess_cmpxchg32((uint32_t *)(uintptr_t)uaddr, expected, desired);
}

int ks_fpu_restore(uint64_t uaddr) {
    unsigned char area[512] __attribute__((aligned(16)));
    uint32_t mxcsr;

    if (vibeos_uaccess_copy(area, (const void *)(uintptr_t)uaddr, sizeof(area)) != 0) {
        return -1;
    }
    /* MXCSR's upper half is reserved and fxrstor raises #GP - in ring 0 - on a
     * set bit there. The program wrote this; it is cleared, as Linux does. */
    mxcsr = (uint32_t)area[24] | ((uint32_t)area[25] << 8) |
            ((uint32_t)area[26] << 16) | ((uint32_t)area[27] << 24);
    mxcsr &= 0x0000FFFFu;
    area[24] = (unsigned char)mxcsr;
    area[25] = (unsigned char)(mxcsr >> 8);
    area[26] = 0;
    area[27] = 0;
    __asm__ __volatile__("fxrstor (%0)" :: "r"(area) : "memory");
    return 0;
}

void ks_regs_enter_handler(ks_regs_t *regs, uint64_t handler, uint64_t sp,
                           uint64_t a0, uint64_t a1, uint64_t a2) {
    vibeos_x86_64_isr_frame_t *frame = hw_regs(regs);

    frame->rip = handler;
    frame->rsp = sp;
    frame->rdi = a0;
    frame->rsi = a1;
    frame->rdx = a2;
    frame->rax = 0;
    /* The System V ABI enters a function with the direction flag clear, and a
     * handler that inherited a set one would copy backwards. Trap off too:
     * single-stepping is not the handler's. */
    frame->rflags &= ~((1ull << 10) | (1ull << 8));
}

uint64_t ks_tls_get(int slot) { return g_tasks[slot].fs_base; }

/* %fs base, set by arch_prctl(ARCH_SET_FS) for the calling task: the field the
 * context switch restores, and the MSR now. */
int ks_tls_set(int slot, uint64_t base) {
    /* Refused here, as ks_gs_set refuses: a non-canonical base faults on the
     * wrmsr, in ring 0 - at once for the caller, at the first switch for a new
     * thread. clone's CLONE_SETTLS reached this with nobody checking (H-047). */
    if (base != 0u && !hw_user_addr_ok(base)) {
        return -1;
    }
    g_tasks[slot].fs_base = base;
    /* The MSR is this core's: a fork-type clone setting its child's TLS wrote
     * the running parent's %fs until its next switch (H-047). */
    if (slot == hw_this_cpu()->current_task) {
        hw_wrmsr(MSR_FS_BASE, base);
    }
    return 0;
}

uint64_t ks_gs_get(int slot) { return g_tasks[slot].gs_base; }

/* ks_pe_probe and ks_map_pe_image are the NT personality's, in nt_glue.c. */

/* %gs base for the calling task (ARCH_SET_GS; the NT loader's TEB). Into the
 * MSR that holds it while the kernel runs - GS.base is this core's block until
 * the swapgs on the way out.
 *
 * Refused here, not only by the callers, for anything but a user address: the
 * kernel's entry decides whose %gs is loaded by whether GS.base points into the
 * kernel image (isr.S), so a base inside it would make an entry from ring 3
 * skip its swapgs and take the program's choice of address for this core's
 * block. A non-canonical one would fault on the wrmsr, in ring 0. */
int ks_gs_set(int slot, uint64_t base) {
    if (base != 0u && !hw_user_addr_ok(base)) {
        return -1;
    }
    g_tasks[slot].gs_base = base;
    /* The MSR is this core's, so only for the task running on it: setting a
     * new NT thread's TEB wrote its creator's %gs, and both threads then read
     * the child's TEB (W5 step 1). Another task's is loaded when it is
     * switched to. */
    if (slot == hw_this_cpu()->current_task) {
        hw_wrmsr(MSR_KERNEL_GS_BASE, base);
    }
    return 0;
}

/* ---- devices ------------------------------------------------------------------------- */

vibeos_inet_t *ks_net(void) { return g_net_up ? &g_net : 0; }
vibeos_lock_t *ks_net_lock(void) { return &g_net_lock; }
int ks_console_getc(void) { return hw_console_getc(); }
void ks_console_echo(char c) { hw_console_echo(c); }
uint32_t ks_foreground_pgid(void) { return g_console_foreground_pgid; }
void ks_set_foreground_pgid(uint32_t pgid) { g_console_foreground_pgid = pgid; }
int ks_pgrp_orphaned(uint32_t pgid) { return hw_pgrp_is_orphaned(pgid); }

void ks_con_lock(void) { vibeos_x86_64_serial_lock(); }
void ks_con_unlock(void) { vibeos_x86_64_serial_unlock(); }
void ks_con_puts(const char *s) { vibeos_x86_64_serial_puts(s); }
void ks_con_puts_name(const char *s) { vibeos_x86_64_serial_puts_name(s); }
void ks_con_log_only(const char *s) { vibeos_x86_64_serial_log_only(s); }
void ks_con_screen_users(void) { vibeos_x86_64_console_screen_users(1); }
void ks_con_user_bytes(int on) { vibeos_x86_64_console_user_bytes(on); }
void ks_con_putc(char c) { vibeos_x86_64_serial_putc(c); }
void ks_con_hex(uint64_t v) { vibeos_x86_64_serial_print_hex(v); }
void ks_log(vibeos_log_level_t level, uint32_t code, uint64_t a0, uint64_t a1,
            const char *msg) {
    hw_log(level, code, a0, a1, msg);
}
void ks_panic(const char *why) { hw_panic(why); }
uint32_t ks_cpu_id(void) { return hw_cpu_slot(); }   /* what an affinity mask counts in */
uint64_t ks_cr3_now(void) { return hw_read_cr3(); }

void ks_con_cow_faults(uint64_t page) {
    uint32_t k2;

    for (k2 = 0; k2 < HW_COW_RING; k2++) {
        if (g_cow_ring[k2].va == 0ull ||
            (g_cow_ring[k2].va & ~0xFFFull) != page) {
            continue;
        }
        vibeos_x86_64_serial_puts(" | fault err=0x");
        vibeos_x86_64_serial_print_hex(g_cow_ring[k2].err);
        vibeos_x86_64_serial_puts(" rip=0x");
        vibeos_x86_64_serial_print_hex(g_cow_ring[k2].rip);
        vibeos_x86_64_serial_puts(" pid=0x");
        vibeos_x86_64_serial_print_hex(g_cow_ring[k2].pid);
        vibeos_x86_64_serial_puts(" ok=0x");
        vibeos_x86_64_serial_print_hex(g_cow_ring[k2].handled);
        vibeos_x86_64_serial_puts(" cpu=0x");
        vibeos_x86_64_serial_print_hex(g_cow_ring[k2].cpu);
    }
}
