/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The context switch: the task table, the scheduler's pick, and loading a task
 * onto a CPU.
 *
 * Kernel stacks and their parking on exit, slot allocation and the transition
 * table's arch half, the pick (policy first, run queue as the fallback), the
 * x87/SSE register file, hw_task_load_cpu_state with the CR3 guard, the context
 * check, and hw_schedule itself.
 *
 * Lifted out of arch_hw.c whole (2026-09-28), like task_life.c before it and
 * mm_bridge.c the same day. Nothing changed in the move. Four of the five
 * functions check-task-identity.py allows to name a task's identity live here,
 * so that check reads this file as well as arch_hw.c - moving them out of its
 * sight would have been a check that stopped looking without saying so. What
 * crosses to arch_hw.c is declared in arch_hw_internal.h under "the context
 * switch". */

#include <stdint.h>
#include "vibeos/arch_x86_64.h"
#include "vibeos/trap.h"
#include "vibeos/boot.h"
#include "vibeos/mm.h"
#include "vibeos/inet.h"
#include "vibeos/elf.h"
#include "vibeos/services.h"
#include "vibeos/exec_stats.h"
#include "arch_hw_internal.h"
#include "vibeos/sigqueue.h"
#include "vibeos/account.h"
#include "vibeos/forkguard.h"
#include "vibeos/sched_policy.h"
#include "vibeos/pageinfo.h"
#include "vibeos/rmap.h"
#include "vibeos/reclaim.h"
#include "vibeos/mbz.h"
#include "vibeos/abi.h"
#include "vibeos/abi_linux.h"
#include "vibeos/ceildiv.h"
#include "vibeos/blkdev.h"
#include "vibeos/io_stats.h"
#include "vibeos/blockdev.h"
#include "vibeos/partition.h"
#include "vibeos/parttab.h"
#include "vibeos/ext2.h"
#include "vibeos/iso9660.h"
#include "vibeos/exfat.h"
#include "vibeos/ntfs.h"
#include "vibeos/logsink.h"
#include "vibeos/storage.h"
#include "vibeos/swapmap.h"
#include "vibeos/anon.h"
#include "vibeos/swaparea.h"
#include "vibeos/log.h"
#include "vibeos/klog.h"
#include "vibeos/crash.h"
#include "vibeos/device.h"
#include "vibeos/mm_model.h"
#include "vibeos/frame.h"
#include "vibeos/vmspace.h"
#include "vibeos/vma.h"
#include "vibeos/backing.h"
#include "vibeos/task_stats.h"
#include "vibeos/task.h"
#include "vibeos/runq.h"
#include "vibeos/lifetime.h"
#include "vibeos/vfs.h"

/* Point the CPU at a task's ring-0 stack: the TSS one is used when ring 3 is
 * interrupted, the syscall one when it issues `syscall`. */
void hw_set_kernel_stack(uint64_t top) {
    hw_cpu_t *cpu = hw_this_cpu();
    uint32_t i;

    cpu->tss.rsp0 = top;
    cpu->syscall_kstack_top = top;
    /* A stack's window may have held another stack, whose translation this
     * core can still have cached if it never reloaded CR3 since - threads of
     * one process switch without one. Four invalidations per switch are the
     * price of never running on a page somebody else now owns (M-108). */
    if (top > VIBEOS_HW_KSTACK_REGION) {
        for (i = 1; i <= VIBEOS_HW_KSTACK_PAGES; i++) {
            __asm__ __volatile__("invlpg (%0)" : : "r"(top - (uint64_t)i * 4096ull) : "memory");
        }
    }
}

/* Which windows of the kernel stacks' region are taken. */
static volatile uint8_t g_kstack_window[VIBEOS_HW_KSTACK_WINDOWS];


static void hw_kstack_unmap(uint64_t base, uint32_t pages, int free_frames) {
    uint32_t i;

    for (i = 0; i < pages; i++) {
        uint64_t va = base + (uint64_t)i * 4096ull;
        uint64_t *pte = hw_kstack_pte(va);
        uint64_t phys = pte ? (*pte & 0x000FFFFFFFFFF000ull) : 0u;

        if (pte) {
            (void)hw_kstack_set(va, 0u);
            __asm__ __volatile__("invlpg (%0)" : : "r"(va) : "memory");
        }
        if (free_frames && phys) {
            hw_free_page((void *)(uintptr_t)phys);
        }
    }
}

/* A window of the kernel stacks' region with sixteen kilobytes mapped at its
 * top and its guard pages left empty below (M-108). The frames need not be
 * contiguous, which the two-frame stacks of the identity map had to be. Reports
 * the base and page count so the stack can be reclaimed when the task exits. */
uint64_t hw_alloc_kstack(uint64_t *out_base, uint32_t *out_pages) {
    uint32_t w, i;

    for (w = 0; w < VIBEOS_HW_KSTACK_WINDOWS; w++) {
        uint8_t zero = 0;

        if (!__atomic_compare_exchange_n(&g_kstack_window[w], &zero, 1u, 0, __ATOMIC_ACQ_REL,
                                         __ATOMIC_RELAXED)) {
            continue;
        }
        {
            const uint64_t base = VIBEOS_HW_KSTACK_REGION + (uint64_t)w * VIBEOS_HW_KSTACK_STRIDE +
                                  (uint64_t)VIBEOS_HW_KSTACK_GUARD * 4096ull;

            for (i = 0; i < VIBEOS_HW_KSTACK_PAGES; i++) {
                /* From the frame layer, not the bump allocator under it, which
                 * is closed once the layer is up. */
                void *frame = hw_alloc_page();
                uint64_t va = base + (uint64_t)i * 4096ull;

                if (!frame) {
                    hw_kstack_unmap(base, i, 1);
                    __atomic_store_n(&g_kstack_window[w], 0u, __ATOMIC_RELEASE);
                    return 0;
                }
                (void)hw_kstack_set(va, (uint64_t)(uintptr_t)frame | PTE_PRESENT | PTE_WRITE | PTE_NX);
                __asm__ __volatile__("invlpg (%0)" : : "r"(va) : "memory");
            }
            *(volatile uint64_t *)(uintptr_t)base = VIBEOS_HW_KSTACK_CANARY;
            if (out_base) {
                *out_base = base;
            }
            if (out_pages) {
                *out_pages = VIBEOS_HW_KSTACK_PAGES;
            }
            return base + (uint64_t)VIBEOS_HW_KSTACK_PAGES * 4096ull;
        }
    }
    return 0;   /* every window taken: as many as tasks and parked stacks */
}

/* Eight kilobytes and no guard page: the exec of a Windows program went past
 * the base in the gcc Debug build, whose frames are unoptimised - two PE image
 * descriptions on the stack of hw_pe_map_images, under hw_proc_create's and
 * execve's - and the overflow wrote into the next frame. CI saw a description
 * table read back as poison, a jump into .bss and lost frames: three symptoms,
 * one cause, none of them near it. Checked every tick for the task the core is
 * running, so an overflow is named within a tick of happening and by the task
 * that did it. */
void hw_kstack_check(int slot) {
    uint64_t base;

    if (slot < 0 || slot >= VIBEOS_HW_MAX_TASKS) {
        return;
    }
    base = g_tasks[slot].kstack_base;
    if (base == 0u || *(volatile const uint64_t *)(uintptr_t)base == VIBEOS_HW_KSTACK_CANARY) {
        return;
    }
    vibeos_x86_64_serial_lock();
    vibeos_x86_64_serial_puts("[KSTACK] overflow slot=0x");
    vibeos_x86_64_serial_print_hex((uint64_t)slot);
    vibeos_x86_64_serial_puts(" pid=0x");
    vibeos_x86_64_serial_print_hex(hw_task_pid_of(&g_tasks[slot]));
    vibeos_x86_64_serial_puts(" base=0x");
    vibeos_x86_64_serial_print_hex(base);
    vibeos_x86_64_serial_puts("\n");
    vibeos_x86_64_serial_unlock();
    hw_panic("kernel stack overflow: a task ran past the base of its kernel stack");
}

/* How deep a stack about to be freed was ever used. Its pages were handed out
 * zeroed, so the lowest word that is not zero is the deepest anything was
 * pushed - past the canary, which is the base's own. */
static void hw_kstack_measure(uint64_t base, uint32_t pages) {
    const volatile uint64_t *w = (const volatile uint64_t *)(uintptr_t)base;
    const uint64_t words = (uint64_t)pages * 512u;
    uint64_t *deepest = &vibeos_task_stats()->kstack_deepest;
    uint64_t i = 1u, used, seen;

    while (i < words && w[i] == 0u) {
        i++;
    }
    used = (words - i) * 8u;
    seen = __atomic_load_n(deepest, __ATOMIC_RELAXED);
    while (used > seen &&
           !__atomic_compare_exchange_n(deepest, &seen, used, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
    }
}

static void hw_free_kstack_pages(uint64_t base, uint32_t pages) {
    uint32_t i;

    if (base >= VIBEOS_HW_KSTACK_REGION) {
        /* A window of the region: its frames back, its entries empty, and the
         * window free once nothing in it is mapped. */
        hw_kstack_measure(base, pages);
        hw_kstack_unmap(base, pages, 1);
        __atomic_store_n(&g_kstack_window[(base - VIBEOS_HW_KSTACK_REGION) / VIBEOS_HW_KSTACK_STRIDE],
                         0u, __ATOMIC_RELEASE);
        return;
    }
    for (i = 0; i < pages; i++) {
        hw_free_page((void *)(uintptr_t)(base + (uint64_t)i * 4096ull));
    }
}

/* A stack that never ran: nobody can be standing on it. */
void hw_release_kstack(uint64_t base, uint32_t pages) {
    hw_free_kstack_pages(base, pages);
}

void hw_drain_dead_kstack(void) {
    hw_cpu_t *cpu = hw_this_cpu();
    uint64_t base;
    uint32_t pages;

    if (cpu != 0 && cpu->dead_as_pin != 0) {
        /* The tables an exited thread was standing on: this core has left
         * them now. Freed here if a sibling gave them to the pin. */
        vibeos_hw_aspace_t gone = {0};
        int pin = cpu->dead_as_pin - 1;

        cpu->dead_as_pin = 0;
        hw_spin_lock_named(&g_sched_lock, __func__);
        gone.pml4 = hw_aspace_unpin(pin);
        hw_spin_unlock(&g_sched_lock);
        if (gone.pml4) {
            hw_aspace_destroy_why(&gone, "thread_exit_pin");
        }
    }
    if (cpu == 0 || cpu->dead_kstack_base == 0 || cpu->dead_kstack_pages == 0) {
        return;
    }
    /* Taken out of the slot before the pages are freed. hw_free_page can
     * schedule nothing and takes only the memory lock, but a slot still
     * holding an address whose pages are on the freelist is a second chance to
     * free them, and this is the one place that would ever get. */
    base = cpu->dead_kstack_base;
    pages = cpu->dead_kstack_pages;
    cpu->dead_kstack_base = 0;
    cpu->dead_kstack_pages = 0;

    /* The one assertion worth making here: this core must not be standing on
     * the stack it is about to free. If it is, the parking is wrong somewhere
     * and the machine should say so rather than corrupt itself quietly. */
    {
        uint64_t rsp;
        __asm__ __volatile__("mov %%rsp, %0" : "=r"(rsp));
        if (rsp >= base && rsp < base + (uint64_t)pages * 4096ull) {
            hw_panic("draining the kernel stack this core is standing on");
        }
    }
    hw_free_kstack_pages(base, pages);
    vibeos_task_stats()->dead_kstacks_freed++;
}

/* quota: RLIMIT_NPROC tasks a user, enforced at fork and clone (limits.c); its
 * default is every slot, so it protects nobody until somebody lowers it. */
hw_task_t g_tasks[VIBEOS_HW_MAX_TASKS];

/* Recorded by hw_task_release when it finds a core still current on the slot it
 * is about to free, and printed by hw_panic_cpu_summary - which runs with the
 * cores quiesced, so the line comes out intact instead of interleaved with the
 * other cores' simultaneous panic the way the raw print did. */
volatile uint64_t g_relrace_rip;
volatile int g_relrace_curcpu = -1;
volatile int g_relrace_relcpu = -1;
volatile int g_relrace_slot = -1;
static uint32_t g_alloc_seq;
uint32_t g_console_foreground_pgid;
vibeos_service_supervisor_t g_runtime_supervisor;
uint8_t g_runtime_supervisor_ready;

/* Claim a free slot atomically: two cores can fork at the same time, so the
 * slot is marked RESERVED (never schedulable, never reapable) until the caller
 * has finished filling it in. */
/* Answer the portable task view. Phase S-P0 of docs/sched/.
 *
 * This is the whole of what the architecture layer owes the rest of the kernel
 * about a task: a copy of one slot. Deciding what to print is portable and
 * lives in kernel/sched/view.c; reading the table is not and lives here. The
 * split is the first piece of the scheduler rewrite, and it is deliberately the
 * cheapest one - a subsystem that cannot be looked at is a subsystem that gets
 * debugged by adding print statements to an eight-thousand-line file, which is
 * how every task defect in this project has actually been found.
 *
 * A copy, not a pointer: the console prints this while other cores create and
 * destroy tasks, and a pointer would name a slot that can be recycled between
 * one field and the next. */
const char *hw_task_state_name(int state) {
    switch (state) {
        case HW_TASK_FREE:     return "free";
        case HW_TASK_READY:    return "ready";
        case HW_TASK_RUNNING:  return "running";
        case HW_TASK_ZOMBIE:   return "zombie";
        case HW_TASK_BLOCKED:  return "blocked";
        case HW_TASK_RESERVED: return "reserved";
        default:               return "?";
    }
}

uint32_t hw_task_slots(void) {
    return (uint32_t)VIBEOS_HW_MAX_TASKS;
}

/* The only function that changes a task's state. Phase S-P1 of docs/sched/.
 *
 * It asks the portable transition table first, so an illegal change is refused
 * and counted rather than performed - and the two most expensive defects this
 * kernel has had were illegal changes that nothing refused: a slot released
 * while its task was still on a CPU, and a dying task announced before its
 * address space was gone.
 *
 * Both the layer's copy and this file's field are written here, in one place,
 * so they cannot disagree. The field stays because forty reads use it and
 * moving storage is S-P3's work; what has moved already is the decision about
 * whether the change is allowed at all.
 *
 * `why` is kept and printed by `tasks`. Three fields in this struct exist
 * because somebody once needed exactly that and did not have it. */
int hw_task_set_state(int slot, vibeos_task_state_t to, const char *why) {
    int from;

    if (slot < 0 || slot >= (int)VIBEOS_HW_MAX_TASKS) {
        return -1;
    }
    from = hw_slot_state(slot);
    if (vibeos_task_transition((uint32_t)slot, to, why) != 0) {
        vibeos_x86_64_serial_lock();
        vibeos_x86_64_serial_puts("[TASKS] ILLEGAL slot=0x");
        vibeos_x86_64_serial_print_hex((uint64_t)slot);
        vibeos_x86_64_serial_puts(" from=");
        vibeos_x86_64_serial_puts(vibeos_task_state_name(
            (vibeos_task_state_t)hw_slot_state(slot)));
        vibeos_x86_64_serial_puts(" to=");
        vibeos_x86_64_serial_puts(vibeos_task_state_name(to));
        vibeos_x86_64_serial_puts(" by=");
        vibeos_x86_64_serial_puts(why ? why : "-");
        vibeos_x86_64_serial_puts("\n");
        vibeos_x86_64_serial_unlock();
        return -1;
    }
    if (to == HW_TASK_READY && (from == HW_TASK_BLOCKED || from == (int)VIBEOS_TASK_SETUP)) {
        /* The gate asks for these alone: see sched-ready-any-core-boot.txt. An
         * object's own wake goes through the same call (hw_wake_named), and
         * counted with them it hid that these had stopped (M-272). */
        if (hw_ready_note(slot) == 2) {
            __atomic_add_fetch(&g_ready_wakes, 1u, __ATOMIC_RELAXED);
        }
    }
    return 0;
}

int hw_task_alloc_guarded(int guarded, int privileged, uint32_t parent_pid,
                                 vibeos_fork_verdict_t *out_verdict) {
    int i;
    if (out_verdict) {
        *out_verdict = VIBEOS_FORK_OK;
    }
    hw_spin_lock_named(&g_sched_lock, __func__);
    if (guarded) {
        uint32_t in_use = 0, kids = 0;
        vibeos_fork_verdict_t v;

        for (i = 0; i < VIBEOS_HW_MAX_TASKS; i++) {
            if (hw_slot_state(i) == HW_TASK_FREE) {
                continue;
            }
            in_use++;
            /* What this thread group is accountable for, which is *not* just
             * its children.
             *
             * A thread inherits its creator's parent rather than becoming its
             * child - `child->ppid = parent->ppid` in clone - so counting by
             * ppid alone bounds fork and does not bound threads at all. With
             * the ceiling set to two, a boot that creates four threads produced
             * no clone refusal whatsoever: the reserve stopped a thread bomb
             * from taking the machine, and the per-task ceiling did nothing.
             *
             * So both are counted: tasks whose parent is this group, and other
             * tasks in this group. Counted rather than tracked in a field,
             * because a counter has to be right on every exit path including
             * the ones that fail half way, and this table is twenty-four
             * entries long. Zombies count, because a zombie still holds a
             * slot. */
            if (vibeos_task_accountable_to(&g_tasks[i].id, parent_pid)) {
                kids++;
            }
        }
        v = vibeos_forkguard_check(in_use, kids, privileged);
        if (v != VIBEOS_FORK_OK) {
            hw_spin_unlock(&g_sched_lock);
            if (out_verdict) {
                *out_verdict = v;
            }
            return -1;
        }
    }
    for (i = 0; i < VIBEOS_HW_MAX_TASKS; i++) {
        if (hw_slot_state(i) == HW_TASK_FREE) {
            /* A recycled slot must not keep the previous tenant's address
             * space. Leaving cr3 behind is not a tidiness problem: the page it
             * names has been freed and handed back to the allocator, so a slot
             * scheduled before its creator finishes filling it in installs a
             * page table that belongs to somebody else now. Zeroing it makes
             * that a named panic on the next context switch instead of a
             * machine that stops without a word.
             *
             * The three markers go with it, or a diagnostic reads as the
             * history of whoever had the slot last. */
            g_tasks[i].cr3 = 0;
            g_tasks[i].cr3_set_by = 0;
            g_tasks[i].ready_by = 0;
            /* Marked, not cleared: this is the other way pml4 reaches zero,
             * and leaving it blank made the guard's report ambiguous between
             * "the space was destroyed" and "the slot was handed out again". */
            g_tasks[i].aspace_killed_by = "task_alloc_clear";
            /* A defined FPU state, not the previous tenant's. Same family as
             * interp_base: a field written on one path and read on all of them
             * hands out whatever was there. */
            hw_fpu_init_area(g_tasks[i].fpu);
            g_tasks[i].alloc_seq = (uint32_t)__sync_add_and_fetch(&g_alloc_seq, 1u);
            g_tasks[i].proc.as.pml4 = 0;
            g_tasks[i].ps = 0;
            /* Every identity field, not the three that happened to be remembered:
             * a recycled slot otherwise starts with the previous tenant's pending
             * signals, exit status and name. */
            vibeos_task_identity_reset(&g_tasks[i].id);
            g_tasks[i].abi = vibeos_abi_linux();   /* bound once, here (C4) */
            (void)hw_task_set_state(i, HW_TASK_RESERVED, __func__);
            /* Admitted here because this is the only place a slot is claimed,
             * so no way of making a task can forget to. The class is corrected
             * by the idle-task path, which is the only caller that knows it is
             * making one; everything else is a normal task at nice 0 until
             * something says otherwise. */
            (void)vibeos_sched_policy_admit((uint32_t)i, VIBEOS_SCHED_NORMAL, 0, 0u);
            vibeos_task_stats()->created++;
            hw_spin_unlock(&g_sched_lock);
            return i;
        }
    }
    vibeos_task_stats()->slot_refused++;
    hw_spin_unlock(&g_sched_lock);
    if (out_verdict) {
        *out_verdict = VIBEOS_FORK_NO_SLOTS;
    }
    return -1;
}

/* Unguarded, for the kernel's own tasks and the idle tasks. */
int hw_task_alloc(void) {
    return hw_task_alloc_guarded(0, 1, 0u, 0);
}

/* Give a reserved slot back after a failed creation. */
void hw_task_release(int i) {
    /* No core may still call this slot its current task. The releasing core has
     * already made `next` current (hw_schedule/the exit path set current_task
     * before this), so it never matches; a *different* core that does is running
     * on a slot about to go FREE and have its kernel stack reclaimed - the
     * four-worker use-after-free, named at its source rather than later at the
     * kstack free. */
    if (i >= 0 && i < VIBEOS_HW_MAX_TASKS) {
        uint32_t c;
        for (c = 0; c < VIBEOS_HW_MAX_CPUS; c++) {
            if (g_cpus[c].current_task != i) {
                continue;
            }
            /* hw_task_release runs under g_sched_lock, so the console lock would
             * deadlock here; record the culprit in globals instead and let
             * hw_panic_cpu_summary print them once the cores are quiesced -
             * intact, and with the caller of hw_task_release named. */
            g_relrace_rip = (uint64_t)(uintptr_t)__builtin_return_address(0);
            g_relrace_curcpu = (int)c;
            g_relrace_relcpu = (int)hw_this_cpu()->index;
            g_relrace_slot = i;
            hw_panic("releasing a slot a cpu is still current on");
        }
    }
    /* Forgotten before the slot is published, not after: a slot the policy
     * still knows about is one it will schedule the moment somebody else
     * claims it, charging the new tenant's time to the old one's history. */
    if (i >= 0 && i < VIBEOS_HW_MAX_TASKS) {
        vibeos_sched_policy_forget((uint32_t)i);
        /* And the signals nobody took, which would hold their places in the
         * line for a task that has ended (M-271). */
        vibeos_sigq_drop(i, ~0ull);
    }
    if (i >= 0) {
        (void)hw_task_set_state(i, HW_TASK_FREE, __func__);
    }
}

/* Next task to run on `cpu`, round robin. Only READY tasks are candidates: a
 * RUNNING one is owned by some core (possibly another), so on SMP it must never
 * be picked twice. Idle tasks are skipped unless nothing else is available.
 * Returns -1 when the caller should simply keep running what it has. */
/* Is this slot something `cpu` may run?
 *
 * The one thing the run queue cannot answer for itself, and deliberately so:
 * the state machine is the single source of truth about what READY means, and
 * a queue that kept its own opinion would be a second one. An idle task is
 * excluded because it is the fallback, not a candidate; a task already on a
 * CPU is excluded because two cores running one task is a defect this kernel
 * has had. */
/* Is it waiting for an event that has not happened, with nothing else to look
 * at (ks_wait_event)? A signal it does not block is something to look at,
 * however it was raised. */
int hw_wait_holds(const vibeos_task_t *t) {
    uint8_t how = __atomic_load_n(&t->wait_held, __ATOMIC_ACQUIRE);

    if (g_timer_ticks >= t->wait_until || (t->sig_pending & ~t->sig_blocked) != 0u) {
        return 0;
    }
    if (how == VIBEOS_WAIT_ASLEEP) {
        __atomic_add_fetch(&vibeos_task_stats()->sleeps_held, 1u, __ATOMIC_RELAXED);
        return 1;
    }
    return how == VIBEOS_WAIT_HELD && __atomic_load_n(&g_wait_events, __ATOMIC_SEQ_CST) == t->wait_mark;
}

int hw_task_runnable(void *ctx, uint32_t slot, uint32_t cpu) {
    (void)ctx;
    (void)cpu;
    if (slot >= (uint32_t)VIBEOS_HW_MAX_TASKS) {
        return 0;
    }
    return vibeos_task_state(slot) == VIBEOS_TASK_READY &&
           !g_tasks[slot].id.is_idle && !g_tasks[slot].on_cpu && !hw_wait_holds(&g_tasks[slot].id);
}

/* The run queue's question, which is not only "could it run": the queue is asked
 * when the policy picks nothing, and "nothing this core may run" is one of the
 * ways that happens. It used to ask hw_task_runnable, so an idle core took a
 * task pinned to another one and the mask held only while every core was busy
 * (M-326). The task keeps its turn on its own core. */
int hw_task_may_run_on(void *ctx, uint32_t slot, uint32_t cpu) {
    return hw_task_runnable(ctx, slot, cpu) && vibeos_sched_policy_allows(slot, cpu);
}

vibeos_runq_t g_runq;

/* Now a wrapper. The scan, the cursor and the idle fallback are in
 * kernel/sched/runq.c, where "two CPUs never pick the same slot" is a unit test
 * rather than a boot somebody hopes goes wrong.
 *
 * One behaviour changed in the move, and it is a fix: the old scan started from
 * the *current* task, which is fair while something is running and degenerates
 * when the current task is idle - the search then begins at the same place
 * every time and the high-numbered slots wait behind the low ones. The queue
 * keeps a cursor per CPU instead. */
/* How long this task may hold a core, in ticks. An idle task gets the
 * shortest slice there is: it must give the core back the moment anything else
 * wants it, and its slice only bounds how long a core stays idle when work has
 * appeared and no timer has fired yet. */
uint32_t hw_slice_for(int slot) {
    vibeos_sched_class_t cls;

    if (slot < 0 || slot >= VIBEOS_HW_MAX_TASKS) {
        return 1u;
    }
    /* Asked, not derived. Deriving it from is_idle was the same mistake in
     * two places: it cannot see a KERNEL task, so the top class got a NORMAL
     * slice. */
    cls = vibeos_sched_policy_class((uint32_t)slot);
    return vibeos_sched_policy_quantum(cls);
}

/* The slots hw_task_runnable says yes to, but for `except`. Only the READY are
 * asked: every slot was, ninety-six of them, at each switch and by each core
 * with nothing to do (M-203). */
static vibeos_slot_set_t hw_runnable_set(int except, uint32_t cpu) {
    vibeos_slot_set_t ready = vibeos_task_ready_set(), out = 0;

    for (; ready != 0u; ready &= ready - 1u) {
        uint32_t i = vibeos_slot_first(ready);

        if ((int)i != except && hw_task_runnable(0, i, cpu)) {
            out |= VIBEOS_SLOT_BIT(i);
        }
    }
    return out;
}

/* Is anything runnable that outranks what this core is running?
 *
 * Only a class comparison, deliberately. Preempting for a *better-weighted*
 * task in the same class would make the slice meaningless - the whole point of
 * a slice is that a task keeps the core for it - and weights are already
 * honoured when the next task is chosen. A class is different: it is a promise
 * that higher work runs first, and a promise that waits for a slice boundary is
 * a promise with an asterisk. */
static int hw_higher_class_runnable(hw_cpu_t *cpu, int current) {
    /* Read before the walk: a change during it moves them, and the next tick
     * then walks again. */
    uint64_t tg = vibeos_task_runnable_gen(), pg = vibeos_sched_policy_generation();
    int r;

    if (current < 0 || current >= VIBEOS_HW_MAX_TASKS) {
        return 1;
    }
    if (cpu->hc_current == current && cpu->hc_task_gen == tg && cpu->hc_policy_gen == pg) {
        return 0;
    }
    /* The rule itself lives with the policy, so this cannot half-implement it:
     * this function tested only "current is IDLE", and a KERNEL task waited
     * behind a NORMAL one for the rest of its slice (M-035). */
    r = vibeos_sched_policy_should_preempt((uint32_t)cpu->index, current,
                                           hw_runnable_set(current, (uint32_t)cpu->index));
    cpu->hc_current = r ? -1 : current;
    cpu->hc_task_gen = tg;
    cpu->hc_policy_gen = pg;
    return r;
}

int hw_pick_next(hw_cpu_t *cpu) {
    int chosen;

    /* The run queue decides *who may run*; the policy decides *which of them*.
     *
     * Keeping those two apart is the reason the policy could be written as a
     * pure function and tested exhaustively: it never asks about task state,
     * only about the set it is handed. hw_task_runnable stays the single
     * definition of runnable, so a task the scheduler would not have run
     * cannot become runnable by being favoured.
     */
    /* The set has so many bits, and the table must fit in it. This was a
     * runtime `i < 64u` that has never once been false, which is worse than no
     * check at all: it reads as a guard, it costs a comparison per slot, and
     * it would have silently dropped slots 64 and up rather than failing. A
     * static assertion cannot be true-by-accident. */
    _Static_assert((uint32_t)VIBEOS_HW_MAX_TASKS <= VIBEOS_SCHED_MAX_SLOTS,
                   "the runnable set has a bit for every slot");
    chosen = vibeos_sched_policy_pick((uint32_t)cpu->index, hw_runnable_set(-1, (uint32_t)cpu->index));
    if (chosen >= 0) {
        return chosen;
    }

    /* Nothing the policy knows about. Fall back rather than idle: a task the
     * policy was never told about is a bug in admission, and refusing to run it
     * would turn that bug into a hang instead of a slower machine. The run
     * queue also owns the "keep running the current task" answer, which the
     * policy has no way to express. */
    return vibeos_runq_pick(&g_runq, (uint32_t)cpu->index, cpu->current_task);
}


/* Is there a task that core could run now? */
int hw_work_for(uint32_t cpu) {
    vibeos_slot_set_t runnable = hw_runnable_set(-1, cpu);

    for (; runnable != 0u; runnable &= runnable - 1u) {
        if (vibeos_sched_policy_allows(vibeos_slot_first(runnable), cpu)) {
            return 1;
        }
    }
    return 0;
}

/* With interrupts off, just before a hlt. The cores that could have run a task
 * made ready are told when it is, and this one was not among them if it was
 * the one that made it: a writer woke a reader that had lost its core, found
 * nobody to tell, waited for the answer itself, and its core stood in hlt to
 * the end of the tick with the reader ready (M-346). The interrupt asked for
 * here ends the hlt as it begins, and its handler picks.
 *
 * So often a tick at most: a scheduler that will not switch - the task here
 * holds a mount's lock - would be asked for ever. */
void hw_tell_self(void) {
    hw_cpu_t *cpu = hw_this_cpu();

    if (!g_apic_mode || cpu->current_task < 0 ||
        (cpu->current_task != cpu->idle_task && !hw_core_waits(cpu->index)) || !hw_work_for(cpu->index)) {
        return;
    }
    if (cpu->told_tick != g_timer_ticks) {
        cpu->told_tick = g_timer_ticks;
        cpu->told = 0;
    }
    if (cpu->told < 32u) {
        cpu->told++;
        vibeos_x86_64_lapic_ipi_one(cpu->lapic_id, 0xFDu);
    }
}

/* Load the CPU state that belongs to a task rather than to the CPU: its page
 * tables, its kernel stack, and its thread-local storage base.
 *
 * This exists as one function because there is more than one way to resume a
 * task - the timer switch, the exit path, and the idle entry - and each of
 * them has to reload all of it. Missing the TLS base in one of them is not
 * visible at the point of the mistake: the task simply reads through whatever
 * base the previous occupant of the CPU left behind, which is a fault if that
 * was zero and someone else's thread state if it was not. */
/* ---- the x87/SSE register file across a context switch --------------------
 *
 * The kernel enabled SSE and never saved it. See
 * docs/implementation_progress/mm_no_fpu_context.md: a task's vector registers
 * survived a syscall or an interrupt by luck, and because clang stores 16-byte
 * stack buffers with movdqa, a user buffer that lost a store lost exactly
 * sixteen bytes - one register - which is the width that had no explanation
 * while the search was in the memory manager.
 *
 * Eager, not lazy. CR0.TS with a trap on first use is the classic optimisation
 * and it is deliberately not taken here: it needs a fault handler, a per-core
 * notion of who owns the registers, and cross-core invalidation when a task
 * migrates - three mechanisms, on the path this kernel has the most defects in.
 * fxsave and fxrstor are about a hundred cycles each on a switch that already
 * costs far more, and C0's histogram is there to say if that is wrong.
 *
 * With AVX too where the processor has it (M-203): the same 512 bytes, XSAVE's
 * header after them, and the upper halves of the ymm registers after that. A
 * program may use AVX only once the kernel has said it keeps it (CR4.OSXSAVE,
 * XCR0), so before this none did, and AVX-512's registers are not said yet.
 */
#define HW_XCR0 7u   /* x87, SSE, AVX */
static uint32_t g_fpu_bytes = 512u;

uint32_t hw_fpu_bytes(void) {
    return g_fpu_bytes;
}

/* This core's, before any program runs on it. The first core decides. */
void hw_fpu_enable(int first) {
    uint32_t a = 1u, b = 0, c = 0, d = 0;
    uint64_t cr4;

    if (first) {
        __asm__ __volatile__("cpuid" : "+a"(a), "=b"(b), "+c"(c), "=d"(d));
        if ((c & (1u << 26)) == 0u || (c & (1u << 28)) == 0u) {
            return;
        }
        a = 0xDu;
        c = 2u;
        __asm__ __volatile__("cpuid" : "+a"(a), "=b"(b), "+c"(c), "=d"(d));
        if (a != HW_FPU_AREA - HW_FPU_YMM || b != HW_FPU_YMM) {
            return;   /* not where every processor has had them */
        }
        g_fpu_bytes = HW_FPU_AREA;
    } else if (g_fpu_bytes == 512u) {
        return;
    }
    __asm__ __volatile__("movq %%cr4, %0" : "=r"(cr4));
    __asm__ __volatile__("movq %0, %%cr4" :: "r"(cr4 | (1ull << 18)));   /* OSXSAVE */
    __asm__ __volatile__("xsetbv" :: "a"(HW_XCR0), "d"(0u), "c"(0u));
}

void hw_fpu_save(unsigned char *area) {
    if (g_fpu_bytes != 512u) {
        __asm__ __volatile__("xsave (%0)" :: "r"(area), "a"(HW_XCR0), "d"(0u) : "memory");
    } else {
        __asm__ __volatile__("fxsave (%0)" :: "r"(area) : "memory");
    }
}

void hw_fpu_restore(const unsigned char *area) {
    if (g_fpu_bytes != 512u) {
        __asm__ __volatile__("xrstor (%0)" :: "r"(area), "a"(HW_XCR0), "d"(0u) : "memory");
    } else {
        __asm__ __volatile__("fxrstor (%0)" :: "r"(area) : "memory");
    }
}

/* The state a task starts with, built by hand rather than by fxsave.
 *
 * Zeroing the area is not enough and the reason is easy to miss: MXCSR lives at
 * offset 24, and zero there unmasks every SSE exception, so the first floating
 * point operation in a fresh program faults. 0x1F80 is the reset value - all
 * exceptions masked - and 0x037F at offset 0 is the x87 control word's.
 *
 * By hand rather than fxsave-ing a freshly initialised unit, because doing that
 * would mean disturbing the FPU of whatever task happens to be running when a
 * new one is created. */
void hw_fpu_init_area(unsigned char *area) {
    uint32_t i;

    for (i = 0; i < HW_FPU_AREA; i++) {
        area[i] = 0u;
    }
    area[HW_FPU_LEGACY] = 3u;   /* XSTATE_BV: x87 and SSE are here, AVX is as at reset */
    area[0] = 0x7Fu;  area[1] = 0x03u;   /* FCW  = 0x037F */
    area[24] = 0x80u; area[25] = 0x1Fu;  /* MXCSR = 0x1F80 */
    area[28] = 0xFFu; area[29] = 0xFFu;  /* MXCSR_MASK = 0xFFFF */
}

void hw_task_load_cpu_state(int idx, int on_tables) {
    /* Counted, not timed. This function *is* the switch - it ends by installing
     * cr3 and returning into the next task - so there is no second point at
     * which to stop a clock: the cycles after the cr3 write belong to whoever
     * runs next. A count is still the number that matters here, because what
     * the refactor could change is how often the machine switches, and that is
     * deterministic. */
    __sync_fetch_and_add(&g_perf_switch.count, 1ull);

    /* Refuse to install an address space that no longer maps the kernel.
     *
     * This is the check that turned the intermittent wedge from a mystery into
     * an event with a name. Asking the emulator where a stopped guest's cores
     * were put one of them, every time, on the CR3 write below - holding a
     * PML4 whose entry 0, the kernel's own mapping, was not present. After
     * that write the next instruction fetch has nowhere to come from, and the
     * machine cannot even report a fault, because reporting one means running
     * kernel code. Hence silence rather than a panic.
     *
     * Entry 0 goes missing because a freed page is where the allocator keeps
     * its freelist link: hw_free_page writes the next pointer into offset zero
     * of the page it is reclaiming, and offset zero of a PML4 is exactly the
     * kernel's entry. So an address space that has been destroyed does not
     * merely become stale, it becomes an address space with no kernel in it -
     * and the pointer stored there is page-aligned, so the present bit reads
     * as clear.
     *
     * Panicking here is not a fix; it converts an unexplainable silence into a
     * backtrace, a log dump and the identity of the task involved, which is
     * what the fix will be built from. */
    {
        const uint64_t *pml4 =
            (const uint64_t *)(uintptr_t)(g_tasks[idx].cr3 & ~0xFFFull);

        if (pml4 == 0 || (pml4[0] & PTE_PRESENT) == 0) {
            vibeos_x86_64_serial_puts("[SCHED] address space has no kernel:"
                                      " task=0x");
            vibeos_x86_64_serial_print_hex((uint64_t)idx);
            vibeos_x86_64_serial_puts(" pid=0x");
            vibeos_x86_64_serial_print_hex(g_tasks[idx].id.pid);
            vibeos_x86_64_serial_puts(" cr3=0x");
            vibeos_x86_64_serial_print_hex(g_tasks[idx].cr3);
            vibeos_x86_64_serial_puts(" pml4[0]=0x");
            vibeos_x86_64_serial_print_hex(pml4 ? pml4[0] : 0);
            /* What *kind* of task this is decides where to look. A cr3 of zero
             * and a cr3 pointing at a recycled page are different bugs wearing
             * the same symptom: the first is a task made runnable before its
             * address space was installed, the second one whose space was
             * taken away afterwards. Reading the code did not separate them,
             * so the guard says which it is holding. */
            vibeos_x86_64_serial_puts(" state=0x");
            vibeos_x86_64_serial_print_hex((uint64_t)hw_slot_state(idx));
            vibeos_x86_64_serial_puts(" user=0x");
            vibeos_x86_64_serial_print_hex((uint64_t)g_tasks[idx].id.is_user);
            vibeos_x86_64_serial_puts(" idle=0x");
            vibeos_x86_64_serial_print_hex((uint64_t)g_tasks[idx].id.is_idle);
            vibeos_x86_64_serial_puts(" on_cpu=0x");
            vibeos_x86_64_serial_print_hex((uint64_t)g_tasks[idx].on_cpu);
            vibeos_x86_64_serial_puts(" ppid=0x");
            vibeos_x86_64_serial_print_hex((uint64_t)g_tasks[idx].id.ppid);
            vibeos_x86_64_serial_puts(" pml4=0x");
            vibeos_x86_64_serial_print_hex(
                (uint64_t)(uintptr_t)g_tasks[idx].proc.as.pml4);
            vibeos_x86_64_serial_puts(" cr3_set_by=");
            vibeos_x86_64_serial_puts(g_tasks[idx].cr3_set_by
                                      ? g_tasks[idx].cr3_set_by : "never");
            vibeos_x86_64_serial_puts(" ready_by=");
            vibeos_x86_64_serial_puts(g_tasks[idx].ready_by
                                      ? g_tasks[idx].ready_by : "never");
            vibeos_x86_64_serial_puts(" aspace_killed_by=");
            vibeos_x86_64_serial_puts(g_tasks[idx].aspace_killed_by
                                      ? g_tasks[idx].aspace_killed_by : "never");
            vibeos_x86_64_serial_puts(" last_destroy=");
            vibeos_x86_64_serial_puts(g_last_destroy_why ? g_last_destroy_why
                                                         : "none");
            vibeos_x86_64_serial_puts(" of=0x");
            vibeos_x86_64_serial_print_hex(g_last_destroy_pml4);
            vibeos_x86_64_serial_puts(" on_cpu=0x");
            vibeos_x86_64_serial_print_hex((uint64_t)g_last_destroy_cpu);
            vibeos_x86_64_serial_puts("\n");
            hw_log(VIBEOS_LOG_FATAL, 5u, g_tasks[idx].cr3,
                   (uint64_t)g_tasks[idx].id.pid,
                   "scheduler asked to install a freed address space");
            hw_panic("address space freed while still schedulable");
        }
    }
    if (g_tasks[idx].id.is_thread && vibeos_task_first_run((uint32_t)idx)) {
        hw_log(VIBEOS_LOG_DEBUG, 24u, (uint64_t)g_tasks[idx].id.pid,
               g_tasks[idx].ctx.rip, "thread scheduled for the first time");
    }
    if (!on_tables) {
        hw_write_cr3(g_tasks[idx].cr3);
    }
    hw_set_kernel_stack(g_tasks[idx].kstack_top);
    if (g_tasks[idx].id.is_user) {
        hw_wrmsr(MSR_FS_BASE, g_tasks[idx].fs_base);
        /* The kernel's %gs is loaded now; the task's waits in the other MSR
         * for the swapgs on the way out (isr.S). Left unwritten, the next
         * program would run with the last one's TEB. */
        hw_wrmsr(MSR_KERNEL_GS_BASE, g_tasks[idx].gs_base);
    }
}

/* Timer-driven preemption: save the interrupted task, pick the next runnable
 * one, and resume it by rewriting the live IRQ frame and switching CR3. Runs
 * for the life of the system - there is no "demo over" exit.
 *
 * On SMP every core's local-APIC timer calls this independently; the run queue
 * is shared, so the pick-and-claim step is done under the scheduler lock. */
/* Refuse to enter a context that cannot be a context. Phase S-P1 of docs/sched/.
 *
 * The failure this exists for: a #GP inside vibeos_x86_64_task_enter, and then
 * a second #GP at rip=0xe4e4e4e4e4e4e4e4 - a saved register context holding a
 * repeated fill byte. iretq consumed it, so the machine died on the way into
 * ring 3 with the panic handler running on the same broken state, and every
 * boot it happened in reported nothing but silence.
 *
 * iretq is the wrong place to find out. It has no way to say which task, which
 * slot, or who filled it in; it just faults, and by then the state that would
 * have named the culprit is the state that caused the fault. Six comparisons
 * before the jump turn that into a sentence.
 *
 * What is checked is only what the hardware requires and this kernel controls:
 * the two selector pairs it ever uses, a canonical rip and rsp, and the two
 * rflags bits that are not negotiable (bit 1 is always set; IF must be on or
 * the task can never be preempted again). Anything else a task may legitimately
 * hold. */
/* Is `rsp` on the kernel stack that is this task's own? A task without one of
 * its own - the boot's - answers no. */
int hw_on_task_stack(int slot, uint64_t rsp) {
    uint64_t base;

    if (slot < 0 || slot >= VIBEOS_HW_MAX_TASKS || (base = g_tasks[slot].kstack_base) == 0u) {
        return 0;
    }
    return rsp > base && rsp <= base + (uint64_t)g_tasks[slot].kstack_pages * 4096ull;
}

/* May the caller open interrupts, and with them be switched away from? Only a
 * task, holding no spin lock, on its own stack. The last is not a formality.
 * An exit makes its successor current and then takes the old address space
 * down, on the old stack: a tick there saves the dying task's frame as the
 * successor's (three boots in nine stopped dead when a mount's lock was waited
 * for in that stretch). And a signal delivered from the timer may end the task
 * on the timer's own stack, which the next tick would overwrite. */
int hw_may_switch_here(void) {
    uint64_t rsp;

    __asm__ __volatile__("mov %%rsp, %0" : "=r"(rsp));
    return g_sched_running && hw_spin_depth() == 0 && !hw_in_irq() &&
           hw_on_task_stack(hw_current_task(), rsp);
}

void hw_ctx_check(int slot, const char *where) {
    const vibeos_x86_64_isr_frame_t *c;
    const char *bad = 0;

    if (slot < 0 || slot >= VIBEOS_HW_MAX_TASKS) {
        hw_panic("task_enter on a slot that does not exist");
    }
    c = &g_tasks[slot].ctx;

    if (c->cs == VIBEOS_HW_USER_CODE_SEL) {
        if (c->ss != VIBEOS_HW_USER_DATA_SEL) { bad = "user cs with a non-user ss"; }
    } else if (c->cs == VIBEOS_HW_KERNEL_CS) {
        /* 0 as well: it is what the CPU itself loads into ss when an interrupt
         * or a fault comes in from ring 3, so a task taken off its core while
         * its fault is being resolved (ks_breathe) is saved with it, and iretq
         * to 64-bit ring 0 accepts it. */
        if (c->ss != 0x10u && c->ss != 0u) { bad = "kernel cs with a non-kernel ss"; }
    } else {
        bad = "cs is not a selector this kernel issues";
    }
    /* Canonical: bits 63..47 all equal. A fill byte fails this, and so does a
     * pointer read out of a page that has been recycled. */
    if (!bad && ((c->rip >> 47) != 0ull && (c->rip >> 47) != 0x1FFFFull)) {
        bad = "rip is not canonical";
    }
    /* rsp only for a kernel context (H-046). A program may hold any rsp it
     * likes - `mov $0x8000000000000000,%rsp` then a jmp to itself never
     * touches the stack - and iretq loads it into ring 3 without complaint;
     * the first push faults there, against the program. Judging it here
     * turned one unprivileged program and a timer tick into a panic of the
     * whole machine. */
    if (!bad && c->cs == VIBEOS_HW_KERNEL_CS &&
        ((c->rsp >> 47) != 0ull && (c->rsp >> 47) != 0x1FFFFull)) {
        bad = "rsp is not canonical";
    }
    /* Somebody else's frame, saved as this task's: see hw_may_switch_here. */
    if (!bad && c->cs == VIBEOS_HW_KERNEL_CS && g_tasks[slot].kstack_base != 0u &&
        !hw_on_task_stack(slot, c->rsp)) {
        bad = "a kernel rsp that is not on the task's own stack";
    }
    if (!bad && (c->rflags & 0x2ull) == 0ull) { bad = "rflags bit 1 clear"; }
    if (!bad && (c->rflags & 0x200ull) == 0ull) { bad = "rflags has interrupts off"; }
    if (!bad) {
        return;
    }

    /* One call, because a report assembled from a dozen serial_puts is a dozen
     * critical sections and three other cores are writing their own. */
    vibeos_x86_64_serial_lock();
    vibeos_x86_64_serial_puts("[CTX] refusing to enter task: ");
    vibeos_x86_64_serial_puts(bad);
    vibeos_x86_64_serial_puts(" from=");
    vibeos_x86_64_serial_puts(where ? where : "-");
    vibeos_x86_64_serial_puts(" slot=0x");
    vibeos_x86_64_serial_print_hex((uint64_t)slot);
    vibeos_x86_64_serial_puts(" gen=0x");
    vibeos_x86_64_serial_print_hex((uint64_t)g_tasks[slot].alloc_seq);
    vibeos_x86_64_serial_puts(" state=");
    vibeos_x86_64_serial_puts(hw_task_state_name(hw_slot_state(slot)));
    vibeos_x86_64_serial_puts(" state_by=");
    vibeos_x86_64_serial_puts(vibeos_task_last_why((uint32_t)slot));
    vibeos_x86_64_serial_puts(" ready_by=");
    vibeos_x86_64_serial_puts(g_tasks[slot].ready_by ? g_tasks[slot].ready_by : "-");
    vibeos_x86_64_serial_puts(" on_cpu=0x");
    vibeos_x86_64_serial_print_hex((uint64_t)g_tasks[slot].on_cpu);
    vibeos_x86_64_serial_puts(" pid=0x");
    vibeos_x86_64_serial_print_hex((uint64_t)g_tasks[slot].id.pid);
    vibeos_x86_64_serial_puts(" cr3=0x");
    vibeos_x86_64_serial_print_hex(g_tasks[slot].cr3);
    vibeos_x86_64_serial_puts(" cr3_by=");
    vibeos_x86_64_serial_puts(g_tasks[slot].cr3_set_by ? g_tasks[slot].cr3_set_by : "-");
    vibeos_x86_64_serial_puts(" exe=");
    vibeos_x86_64_serial_puts(g_tasks[slot].proc.exe_path[0] ?
                              g_tasks[slot].proc.exe_path : "-");
    vibeos_x86_64_serial_puts(" rip=0x");
    vibeos_x86_64_serial_print_hex(c->rip);
    vibeos_x86_64_serial_puts(" cs=0x");
    vibeos_x86_64_serial_print_hex(c->cs);
    vibeos_x86_64_serial_puts(" rflags=0x");
    vibeos_x86_64_serial_print_hex(c->rflags);
    vibeos_x86_64_serial_puts(" rsp=0x");
    vibeos_x86_64_serial_print_hex(c->rsp);
    vibeos_x86_64_serial_puts(" ss=0x");
    vibeos_x86_64_serial_print_hex(c->ss);
    vibeos_x86_64_serial_puts(" rax=0x");
    vibeos_x86_64_serial_print_hex(c->rax);
    vibeos_x86_64_serial_puts(" rbp=0x");
    vibeos_x86_64_serial_print_hex(c->rbp);
    vibeos_x86_64_serial_puts("\n");
    vibeos_x86_64_serial_unlock();

    /* A panic, not a skip. The context is already unusable, and a task quietly
     * dropped from the run queue is the silence this was written to end. */
    hw_panic("a task context was not enterable");
}

void hw_schedule(vibeos_x86_64_isr_frame_t *frame) {
    hw_cpu_t *cpu = hw_this_cpu();
    int cur, next;
    int asleep, on_tables = 0;

    if (!g_sched_running) {
        return;
    }
    hw_kstack_check(cpu->current_task);

    /* A stack left behind by a task that exited on this core. Safe here for
     * the reason the whole mechanism exists: this core is running on the
     * current task's stack, which is never the parked one. */
    hw_drain_dead_kstack();

    /* A holder of a mount's lock keeps its core until it lets go: a waiter
     * spins with interrupts off and would never give the core back (M-146,
     * hw_task_holds_mount_lock). */
    if (cpu->current_task >= 0 && cpu->current_task < VIBEOS_HW_MAX_TASKS &&
        hw_task_holds_mount_lock(cpu->current_task)) {
        vibeos_task_stats()->kept_for_mount_lock++;
        return;
    }

    /* The quantum, finally consulted.
     *
     * Preemption used to happen on every timer tick, so the time slice was
     * "whatever the timer period is" - a number nobody chose, and the thing
     * step 1 of S-P5 exists to remove. The policy states a slice per class;
     * this is where it is spent.
     *
     * Two ways out of a slice before it is used up, and both are required
     * rather than convenient:
     *
     *   the task stopped being runnable - it blocked, exited, or was killed,
     *   and holding a core for the rest of a slice nobody is using is just a
     *   stall;
     *
     *   something in a higher class became runnable - a class is only absolute
     *   if it preempts, otherwise a kernel task waits behind a normal one for
     *   the rest of its slice and the guarantee is only true between slices.
     *
     * Checked before taking the scheduler lock, because the common case is
     * "keep running" and taking a lock to decide not to switch is the cost
     * this whole path is trying to avoid. */
    /* Asleep in a wait (ks_block_point): it ends a slice, and the task rejoins
     * the runnable set as a waiter, not with its history (WO-116). */
    asleep = hw_task_asleep(cpu->current_task);
    if (cpu->slice_left > 0u) {
        int c = cpu->current_task;

        /* A task whose affinity no longer includes this core gives it up at the
         * next tick rather than at the end of its slice: until this core lets
         * it go, no core it may run on can take it (THREADS' C6_SCHED, which
         * pins a thread to core 1 and waits for it there). */
        uint32_t aff = c >= 0 && c < VIBEOS_HW_MAX_TASKS ? vibeos_sched_policy_affinity((uint32_t)c) : 0u;

        /* A task waiting in ks_block_point is still RUNNING - it only says
         * it is asleep - so it held its core in hlt for the rest of its
         * slice, and the Windows build's ten waiting threads kept FCMDT off
         * every core (WO-116). Asleep ends the slice like blocked does. */
        int keep = c >= 0 && c < VIBEOS_HW_MAX_TASKS && !g_tasks[c].id.is_idle &&
                   vibeos_task_state((uint32_t)c) == VIBEOS_TASK_RUNNING &&
                   !hw_higher_class_runnable(cpu, c) &&
                   (aff == 0u || (aff & (1u << (uint32_t)cpu->index)));

        if (keep && !asleep) {
            cpu->slice_left--;
            __atomic_add_fetch(&vibeos_task_stats()->slice_went_on, 1u, __ATOMIC_RELAXED);
            return;
        }
        /* Counted only where being asleep is the whole reason, so the gate's
         * slice_ended_asleep says this branch decided something. */
        if (keep) {
            vibeos_task_stats()->slice_ended_asleep++;
        }
        cpu->slice_left = 0;   /* the slice is over, whatever is left of it */
    }

    hw_spin_lock_named(&g_sched_lock, __func__);
    cur = cpu->current_task;
    next = hw_pick_next(cpu);
    /* Only the idle task to switch to, and the one here could go on: it does.
     * The queue's own "keep the current one" asks whether it is READY, which
     * a running task is not, so a program alone on its core gave up a tick to
     * the idle task at the end of every slice (M-327). */
    if (next >= 0 && next != cur && next == cpu->idle_task && !asleep && cur >= 0 &&
        hw_slot_state(cur) == HW_TASK_RUNNING &&
        vibeos_sched_policy_allows((uint32_t)cur, (uint32_t)cpu->index)) {
        vibeos_task_stats()->slice_kept_alone++;
        next = cur;
    }
    if (next < 0 || next == cur) {
        hw_spin_unlock(&g_sched_lock);
        return; /* nothing else runnable: keep running the current task */
    }
    if (cur >= 0) {
        g_tasks[cur].ctx = *frame;
        /* Beside the integer context, and for the same reason it is here: after
         * on_cpu is cleared another core may take this task, and it must find
         * every register it left behind. */
        hw_fpu_save(g_tasks[cur].fpu);
        hw_task_count(cur, asleep || hw_slot_state(cur) != HW_TASK_RUNNING ? VIBEOS_EV_NVCSW : VIBEOS_EV_NIVCSW);
        if (hw_slot_state(cur) == HW_TASK_RUNNING) {
            (void)hw_task_set_state(cur, HW_TASK_READY, __func__);
            HW_TASK_MARK(cur, ready_by, "preempted");
        }
        /* Off its page tables before anybody else may have it (H-054). They
         * were left after the lock was, and a task woken in between could run
         * on another core, end there and free them: this core went on by what
         * its TLB remembered, and the first page it did not stopped the whole
         * machine with nothing said. A `next` with no kernel in its tables is
         * left to the guard in hw_task_load_cpu_state, which can say so. */
        if ((g_tasks[next].cr3 & ~0xFFFull) != 0u &&
            (*(const uint64_t *)(uintptr_t)(g_tasks[next].cr3 & ~0xFFFull) & PTE_PRESENT) != 0u) {
            on_tables = 1;
            hw_write_cr3(g_tasks[next].cr3);
        }
        /* Only now is it safe for another core to take it: its context is
         * saved and this core has stopped touching it. */
        g_tasks[cur].on_cpu = 0;
        /* A waiter, taken off its core in hlt: back among the runnable no
         * further ahead than one slice (vibeos_sched_policy_rejoin, WO-116). */
        if (asleep) {
            vibeos_sched_policy_rejoin((uint32_t)cur, hw_runnable_set(-1, 0), hw_slice_for(cur));
        }
        vibeos_task_touch();
    }
    cpu->current_task = next;
    (void)hw_task_set_state(next, HW_TASK_RUNNING, __func__);
    g_tasks[next].on_cpu = 1;
    vibeos_account_switch(hw_this_cpu()->index, next, vibeos_task_ready_at((uint32_t)next));
    hw_this_cpu()->slice_left = hw_slice_for(next);
    *frame = g_tasks[next].ctx;
    hw_fpu_restore(g_tasks[next].fpu);
    hw_spin_unlock(&g_sched_lock);

    /* The ordinary switch, and the one that matters most: this frame is about
     * to be consumed by the iretq at the end of the ISR, several returns away
     * from anything that could say which task it belonged to.
     *
     * Checked outside the scheduler lock deliberately - the report takes the
     * console lock, and taking that one inside this one is a lock order this
     * kernel does not otherwise use. `next` is marked on_cpu here, so no other
     * core can be writing the context being read. */
    hw_ctx_check(next, "preempt");

    hw_task_load_cpu_state(next, on_tables);
}

/* Does anyone else still hold this address space?
 *
 * Threads share page tables, so the space may only be destroyed by whoever
 * leaves last. The answer is derived from the task table rather than from a
 * reference count kept alongside it: the table is what the scheduler already
 * believes, and a second count of the same thing is a second thing that can
 * disagree with the first. Yesterday's silent wedge was exactly a teardown
 * acting on a belief the scheduler no longer shared.
 *
 * Must be called with g_sched_lock held: without it the answer can be stale by
 * the time it is acted on, which is the whole failure mode.
 */
/* Address spaces held by a task that does not run in them: NtReadVirtualMemory
 * and its family reaching into another process (docs/abi/windows.md W7 step
 * 1). Exit and exec free tables only when nobody else holds them, and both ask
 * that here under g_sched_lock - so a pin is one more holder, and the tables
 * it holds are given to it, "orphaned", instead of freed under its walk. The
 * last unpin frees what was orphaned. Small: a pin lasts one system call. */


/* Enough that it is never full (M-318): a task holds at most one pin at a
 * time - one NT call's, or its exit's - and an exit's outlives the task only
 * until its core drains it, one per core. At 16, a full table let a thread
 * exit without a pin, and the tables it left were never freed. */
#define HW_ASPACE_PINS ((int)(VIBEOS_HW_MAX_TASKS + VIBEOS_HW_MAX_CPUS))
static struct {
    uint64_t *pml4;
    uint32_t pins;
    uint32_t orphaned;
} g_aspace_pin[HW_ASPACE_PINS];

/* Under g_sched_lock. A slot index, or -1 when the table is full. */
int hw_aspace_pin(uint64_t *pml4) {
    int i, free_at = -1;

    for (i = 0; i < HW_ASPACE_PINS; i++) {
        if (g_aspace_pin[i].pins != 0u && g_aspace_pin[i].pml4 == pml4) {
            g_aspace_pin[i].pins++;
            return i;
        }
        if (g_aspace_pin[i].pins == 0u && free_at < 0) {
            free_at = i;
        }
    }
    if (free_at >= 0) {
        g_aspace_pin[free_at].pml4 = pml4;
        g_aspace_pin[free_at].pins = 1u;
        g_aspace_pin[free_at].orphaned = 0u;
    }
    return free_at;
}

/* Under g_sched_lock. The tables to free now, or null: they were orphaned
 * while pinned, and this was the last pin. */
uint64_t *hw_aspace_unpin(int pin) {
    uint64_t *gone = 0;

    if (pin < 0 || pin >= HW_ASPACE_PINS || g_aspace_pin[pin].pins == 0u) {
        hw_panic("aspace unpin of a pin nobody holds");
    }
    if (--g_aspace_pin[pin].pins == 0u && g_aspace_pin[pin].orphaned) {
        gone = g_aspace_pin[pin].pml4;
    }
    if (g_aspace_pin[pin].pins == 0u) {
        g_aspace_pin[pin].pml4 = 0;
    }
    /* A thread made into the process while it was pinned holds the tables
     * now (W7 step 2): its exit frees them, not this. */
    if (gone && hw_aspace_shared_by_other(gone, -1)) {
        gone = 0;
    }
    return gone;
}

/* Does any live task other than `except` run on these tables?
 *
 * Asked by address space rather than by task, because exec needs the same
 * question about tables it has *already* stopped using - and asking it through
 * the task would look at the new address space, which is not the one about to
 * be freed. Both callers share this so the two can never answer differently.
 *
 * The caller holds g_sched_lock. */
int hw_aspace_shared_by_other(const uint64_t *pml4, int except) {
    int i;

    if (pml4 == 0) {
        return 0;
    }
    for (i = 0; i < HW_ASPACE_PINS; i++) {
        if (g_aspace_pin[i].pins != 0u && g_aspace_pin[i].pml4 == pml4) {
            /* Every caller acts on "shared" by keeping the tables, so the pin
             * now owns them. */
            g_aspace_pin[i].orphaned = 1u;
            return 1;
        }
    }
    for (i = 0; i < VIBEOS_HW_MAX_TASKS; i++) {
        if (i == except || hw_slot_state(i) == HW_TASK_FREE) {
            continue;
        }
        /* A zombie is not running, but it has not been reaped either, and its
         * cr3 still names these tables - the guard in hw_task_load_cpu_state
         * would fire if they were freed under it. */
        if (g_tasks[i].proc.as.pml4 == pml4) {
            return 1;
        }
        /* The context switch loads cr3, not proc.as, so a task whose cr3
         * still names these tables holds them whatever proc.as says (H-054:
         * a PML4 freed between the switch's guard and its CR3 write, on
         * another core). The two should never disagree; when they do, keep
         * the tables and say who - which task, in what state, and who set
         * its cr3 - so the next occurrence names the path. */
        if ((g_tasks[i].cr3 & ~0xFFFull) == (uint64_t)(uintptr_t)pml4) {
            hw_log(VIBEOS_LOG_WARN, 0x5401u, (uint64_t)i,
                   ((uint64_t)hw_slot_state(i) << 32) | (uint64_t)hw_task_pid_of(&g_tasks[i]),
                   g_tasks[i].cr3_set_by ? g_tasks[i].cr3_set_by
                                         : "an address space held only through cr3 (H-054)");
            return 1;
        }
    }
    return 0;
}

int hw_aspace_still_shared(int me) {
    const uint64_t *pml4 = g_tasks[me].proc.as.pml4;
    int i;

    if (pml4 == 0) {
        return 0;
    }
    (void)i;
    return hw_aspace_shared_by_other(pml4, me);
}
