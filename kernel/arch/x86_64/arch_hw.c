/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Real x86_64 hardware bring-up: GDT, IDT and CPU exception handling.
 *
 * This is the on-metal counterpart to the host-modeled idt.c. It is compiled
 * only into the freestanding kernel image (vibeos_kernel), never into the
 * host test build, so the portable subsystem model stays testable while the
 * actual descriptor tables run under QEMU/hardware.
 *
 * Milestone 1 scope: install a minimal flat GDT (kernel CS=0x08, DS=0x10),
 * install a full 256-entry IDT wired to assembly stubs, and route CPU
 * exceptions 0-31 into a C handler that reports over the serial console.
 * Hardware IRQ delivery (PIC/APIC) is intentionally not enabled yet.
 */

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
#include "vibeos/account.h"
#include "vibeos/forkguard.h"
#include "vibeos/sched_policy.h"
#include "vibeos/pageinfo.h"
#include "vibeos/rmap.h"
#include "vibeos/reclaim.h"
#include "vibeos/mbz.h"
#include "vibeos/random.h"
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
#include "vibeos/fat.h"
#include "vibeos/ntfs.h"
#include "vibeos/logsink.h"
#include "vibeos/storage.h"
#include "vibeos/swapmap.h"
#include "vibeos/anon.h"
#include "vibeos/swaparea.h"
#define VIBEOS_HW_IDT_GATES 256u
#define VIBEOS_HW_GATE_INTERRUPT 0x8Eu /* present, DPL=0, 64-bit interrupt gate */
/* 0-31 CPU exceptions, 32-47 the legacy lines, 48-63 the vectors the device
 * registry hands out (C7). One stub each in isr.S. */
#define VIBEOS_HW_WIRED_VECTORS 64u

/* 8259 PIC and 8253/8254 PIT ports. */
#define PIC1_CMD 0x20u
#define PIC1_DATA 0x21u
#define PIC2_CMD 0xA0u
#define PIC2_DATA 0xA1u
#define PIC_EOI 0x20u
#define PIT_CH0 0x40u
#define PIT_CMD 0x43u
#define PIT_BASE_HZ 1193182u
#define VIBEOS_HW_IRQ_BASE 32u
/* ---- GDT + TSS ---------------------------------------------------------- */

#define VIBEOS_HW_TSS_SEL 0x28u         /* GDT index 5 */

/* null, kcode, kdata, ucode, udata, then one 16-byte (two-slot) TSS descriptor
 * per CPU: every core needs its own task state segment for RSP0. */
static uint64_t g_gdt[5u + 2u * VIBEOS_HW_MAX_CPUS];

#define VIBEOS_HW_TSS_SEL_FOR(cpu) ((uint16_t)((5u + 2u * (cpu)) * 8u))
/* ---- per-CPU state ------------------------------------------------------- */


/* Vectors 33..47, as delivered. See the dispatcher. */
static volatile uint64_t g_ioapic_irqs[15];

/* Readers of the console woken because an input device's interrupt said so.
 * Asserted non-zero by the gate: nobody types in CI, so until the keyboard's
 * probe raised IRQ1 on purpose this path - routing, dispatch, wake - ran in no
 * boot at all, and breaking it was invisible (C7). */
volatile uint64_t g_input_irq_wakes;

/* An interrupt on a registry vector that no device owns. Must be zero: a
 * device raising one would be a driver routing its line to a vector it was not
 * given, and it would otherwise be acknowledged and forgotten. */
volatile uint64_t g_device_stray_irqs;

uint64_t vibeos_x86_64_ioapic_irq_count(uint32_t vector) {
    return (vector >= 33u && vector < 48u) ? g_ioapic_irqs[vector - 33u] : 0ull;
}

/* quota: none - the machine's own hardware; no program adds one. */
hw_cpu_t g_cpus[VIBEOS_HW_MAX_CPUS];
uint32_t g_cpu_online_count = 1u;

/* Outstanding acknowledgements for a TLB shootdown, so the core that changed a
 * mapping can wait until every other core has stopped believing the old one. */
/* How many flush requests are outstanding on the whole machine, so a spin loop
 * can ask "is anybody waiting on me?" with one read and no per-CPU lookup. */
volatile uint32_t g_tlb_flush_live;
/* Counted, because a shootdown that never fires and one that is not needed
 * look identical from outside - and the first would leave the bug this exists
 * to fix exactly as it was, with the boot still green. */



/* Ring-0 stacks: one per CPU for the syscall/interrupt entry paths, plus a
 * separate boot stack each application processor starts on. */
static uint8_t g_kernel_syscall_stack[VIBEOS_HW_MAX_CPUS][VIBEOS_HW_KSTACK_PAGES * 4096u] __attribute__((aligned(16)));
uint8_t g_ap_boot_stack[VIBEOS_HW_MAX_CPUS][16384] __attribute__((aligned(16)));

/* Dedicated per-CPU stack for the timer interrupt, installed as IST slot 1.
 *
 * The timer is where task switching happens, and a switch must not run on the
 * outgoing task's kernel stack: the moment that task is marked runnable another
 * core can resume it and start writing to the very stack this core is still
 * popping the interrupt frame from. Landing the timer on a stack that belongs
 * to the CPU rather than to a task closes that window. Interrupt gates mask
 * interrupts, so this stack can never be re-entered on the same core. */
static uint8_t g_timer_ist_stack[VIBEOS_HW_MAX_CPUS][16384] __attribute__((aligned(16)));

/* The double fault's own stack on each CPU, IST slot 2 (M-108). A kernel stack
 * run into its guard page cannot take the page fault that follows - the CPU has
 * nowhere to push it - and a double fault on that same stack would be a triple
 * fault and a reset with nothing said. Here it lands somewhere that exists, and
 * the panic names the task. The page fault itself is not given an IST stack:
 * its handler can wait and be switched away from, and a second fault on the
 * same core would land on the stack the first is still using. */
static uint8_t g_df_ist_stack[VIBEOS_HW_MAX_CPUS][8192] __attribute__((aligned(16)));
/* The look-again IPI's (0xFD), which switches tasks as the timer does and so
 * may not stand on the stack of the one it takes off the core: another core
 * could be running on it before this one had left (the first boots that lent a
 * core stopped dead, 2026-12-27). Not the timer's either: a task the timer's
 * signal ended may be waiting there. */
static uint8_t g_wake_ist_stack[VIBEOS_HW_MAX_CPUS][16384] __attribute__((aligned(16)));

hw_cpu_t *hw_this_cpu(void) {
    hw_cpu_t *p;
    __asm__ __volatile__("movq %%gs:16, %0" : "=r"(p));
    return p;
}

/* The same value, for the files lifted out of here; see arch_hw_internal.h. */
int hw_current_task(void);

/* Console-lock ownership (overrides the weak default in serial.c). Reads the
 * GS base MSR directly so it is safe to call before the per-CPU block is
 * installed, which happens after the first boot messages. */
/* Who am I, for a lock that has to tell cores apart.
 *
 * This used to read the per-CPU pointer out of KERNEL_GS_BASE and return 0
 * when that MSR was still zero - which it is on every core until its per-CPU
 * area is installed. So more than one core answered "I am cpu 0" at once, and
 * the console lock believed them: its recursion check is `depth > 0 && owner
 * == me`, so while cpu 0 genuinely held the lock, any core still reporting 0
 * took the already-mine branch and walked into the critical section without
 * it. Lines from two cores then interleaved mid-word, splitting the very
 * markers the boot gate matches on - and the gate reported a failure that had
 * not happened, which is the worst kind, because it sends you looking for a
 * bug in whatever the split line was about.
 *
 * The initial APIC id from CPUID leaf 1 is unique per core and valid from the
 * first instruction, with no MSR to set up first.
 *
 * Asked once a core, though. Every lock taken asks, and under a hypervisor CPUID
 * leaves the guest each time: tens of microseconds, and in VirtualBox over
 * Hyper-V a good part of the cores' time (M-423). The task register is a core's
 * own too - each has its TSS - and reading it never leaves the guest. Until a
 * core has loaded one it is zero, or the firmware's, and CPUID answers. */
static volatile uint32_t g_tr_cpu[VIBEOS_HW_MAX_CPUS];   /* the id + 1, by TSS */

uint32_t vibeos_x86_64_cpu_id(void) {
    uint32_t eax, ebx, ecx, edx;
    uint16_t tr;

    __asm__ __volatile__("str %0" : "=r"(tr));
    if (tr >= VIBEOS_HW_TSS_SEL_FOR(0u) && tr <= VIBEOS_HW_TSS_SEL_FOR(VIBEOS_HW_MAX_CPUS - 1u)) {
        const uint32_t known = g_tr_cpu[(tr / 8u - 5u) / 2u];

        if (known != 0u) {
            return known - 1u;
        }
    }
    __asm__ __volatile__("cpuid"
                         : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx)
                         : "a"(1u), "c"(0u));
    (void)eax;
    (void)ecx;
    (void)edx;
    return ebx >> 24;
}

/* This core's place in g_cpus and in every table with one entry a processor.
 *
 * Not the number above, which the hardware gives: firmware numbers as it likes, and
 * VMware's four are 0, 2, 4 and 6. Ten places took the one for the other, and nothing
 * here or on VirtualBox could show it, where the two are equal. On VMware the second
 * core wrote its CR3 and its flushes in the third one's entry, so a shootdown asked a
 * core that had nothing to flush and waited for an entry nobody moved: the machine
 * stopped at the first boot. Where a number is past the table nothing was written at
 * all, and a core that had to flush would not have been asked (M-432).
 *
 * The task register says it: each core has loaded the TSS of its place. Before that
 * only the first runs code that asks. */
uint32_t hw_cpu_slot(void) {
    uint16_t tr;

    __asm__ __volatile__("str %0" : "=r"(tr));
    if (tr >= VIBEOS_HW_TSS_SEL_FOR(0u) && tr <= VIBEOS_HW_TSS_SEL_FOR(VIBEOS_HW_MAX_CPUS - 1u)) {
        const uint32_t slot = (tr / 8u - 5u) / 2u;

        if (g_tr_cpu[slot] != 0u) {
            return slot;
        }
    }
    return 0u;
}

/* Strong versions
 of the console lock's interrupt hooks (weak no-ops in
 * serial.c so host tests still link). */
uint64_t vibeos_x86_64_irq_save(void) {
    uint64_t flags;
    __asm__ __volatile__("pushfq\n\tpopq %0\n\tcli" : "=r"(flags) : : "memory");
    return flags;
}

void vibeos_x86_64_irq_restore(uint64_t flags) {
    if (flags & 0x200ull) {
        __asm__ __volatile__("sti" ::: "memory");
    }
}

/* ---- SMP locking ---------------------------------------------------------
 *
 * Interrupts are masked for the whole critical section. Most takers already run
 * with IF clear (interrupt gates clear it, and SFMASK clears it on `syscall`),
 * but bring-up code calls into the task table from an ordinary kernel task with
 * interrupts on: if the timer preempted such a holder, the scheduler would spin
 * on a lock its own CPU owns and never make progress. */

/* hw_lock_t now lives in arch_hw_internal.h, so the files lifted out
 * of here can see it. */

hw_lock_t g_sched_lock;
hw_lock_t g_mm_lock;

/* The TCP/IP stack is entered both from syscalls and from the timer interrupt
 * that pumps the device, so it lives behind its own lock. Declared here because
 * the socket syscalls appear before the network bring-up code below. */
vibeos_inet_t g_net;
hw_lock_t g_net_lock;
static uint64_t g_net_since;   /* when its holder took it, for the counters */
int g_net_up;

/* Acquire a lock without masking interrupts.
 *
 * The ordinary hw_spin_lock disables interrupts for the whole critical
 * section, which is right for short sections and wrong for long ones: while it
 * is held, this core takes no timer tick, runs no scheduler and pumps no
 * network - and the other cores get nothing either, because the work they are
 * waiting on is here.
 *
 * execve is the long one. It loads a two-megabyte image, allocates and maps
 * six hundred pages, and tears down an address space. Doing that with the
 * timer off stops the whole machine for the duration, which under emulation is
 * long enough to be indistinguishable from a hang - and was reported as one,
 * with five minutes of complete silence.
 *
 * Safe only for a lock no interrupt handler ever takes: with interrupts left
 * enabled, a handler wanting this lock would spin forever against the code it
 * interrupted. An exec's lane qualifies. */
void hw_spin_lock_preemptible(hw_lock_t *lock) {
    const uint64_t since = hw_tsc();

    int waited = 0;

    while (!hw_lock_try((volatile uint32_t *)&lock->locked, since)) {
        waited = 1;
        hw_lock_wait((volatile uint32_t *)&lock->locked, since);
    }
    lock->flags = 0;
    if (waited) {
        vibeos_lat_add(VIBEOS_LAT_WAIT_LONG, hw_ns_since(since));
    }
}

/* Not a wait: whoever has been waiting for it goes first. */
int hw_spin_try_preemptible(hw_lock_t *lock) {
    if (!hw_lock_try((volatile uint32_t *)&lock->locked, hw_tsc())) {
        return 0;
    }
    lock->flags = 0;
    return 1;
}

void hw_spin_unlock_preemptible(hw_lock_t *lock) {
    hw_lock_give((volatile uint32_t *)&lock->locked);
}

int hw_current_task(void) {
    return g_current_task;
}

/* Read by the spinlocks below, so it is defined above them: this is one
 * translation unit and a use before the definition compiles as an implicit
 * declaration and then fails confusingly. */
volatile int g_sched_running;

/* How long a wait for a lock is allowed to be before it is called a deadlock.
 *
 * Not a timeout in any real sense: no critical section in this kernel is
 * anywhere near this long, and under TCG the slowest one - execve reading two
 * megabytes - is orders of magnitude below it. It is the line between "slow"
 * and "never", and it exists because the alternative to crossing it is
 * silence.
 *
 * That alternative has been paid for repeatedly. A machine that deadlocks stops
 * with no output, no panic and no trap dump, and what is left is a wedge report
 * naming whichever static function precedes the spin address - which in this
 * one-translation-unit kernel is frequently the wrong one. Both of the wedges
 * examined this week reported `hw_task_slots`, a function that returns a
 * constant.
 *
 * Crossing it panics, which parks every core and prints a backtrace. A machine
 * that says "cpu 2 waited on the lock cpu 0 took in hw_mmap_anon" is a machine
 * somebody can fix. */

/* Declared here and defined beside hw_panic, which it calls. This is one
 * translation unit and a helper used above its definition compiles as an
 * implicit declaration and then fails with a confusing "static declaration
 * follows non-static declaration" - a trap CLAUDE.md names outright. */

/* Answer a TLB flush request addressed to this core, if there is one.
 *
 * A shootdown waits for each target's CR3 generation to move, and a core
 * spinning with interrupts off cannot take the IPI that would move it. Two such
 * cores waiting on each other is a machine that stops: that is what the first
 * load to force reclaim did (a swap-out waiting on a core that was waiting for
 * the swap-out's claim), and the family of timeouts CLAUDE.md records from the
 * broadcast days. So every spin that can wait with interrupts off asks here,
 * and reloads its own CR3 if somebody is waiting on it. Reloading the CR3 that
 * is already loaded is safe anywhere: the kernel is mapped the same way in
 * every address space. */
void hw_tlb_service_flush(void) {
    hw_cpu_t *me;

    if (__atomic_load_n(&g_tlb_flush_live, __ATOMIC_ACQUIRE) == 0u) {
        return;
    }
    me = hw_this_cpu();
    if (!me || __atomic_exchange_n(&me->flush_req, 0u, __ATOMIC_ACQ_REL) == 0u) {
        return;
    }
    __atomic_sub_fetch(&g_tlb_flush_live, 1u, __ATOMIC_ACQ_REL);
    hw_write_cr3(hw_read_cr3());
    __atomic_fetch_add(&vibeos_mm_stats()->tlb_acks, 1ull, __ATOMIC_RELAXED);
}

/* How many spin locks each core holds: a wait that would open a window for the
 * scheduler asks that it is none (hw_stack_grow). Only its own core touches an
 * entry, with interrupts off. */
static uint32_t g_spin_depth[VIBEOS_HW_MAX_CPUS];   /* quota: none - one a processor */

int hw_spin_depth(void) {
    return (int)g_spin_depth[hw_cpu_slot()];
}

/* The locks that are held across a disk's answer: a mount's, the FAT driver's,
 * a block cache's, exec's (M-241). A word: HELD, and OWED when somebody has
 * waited for more than a millisecond.
 *
 * Whoever waits halts, and a halted core takes far longer to come back than the
 * task that let go takes to ask again: with only HELD, one that went from
 * operation to operation kept everybody else out for as long as it had work.
 * So a word that is owed is left alone by whoever has not waited as long. That
 * is a millisecond at most, after which the newcomer is owed it too - never a
 * wait for one particular task, which may be on no core at all. OWED is set
 * only by a task that goes on waiting until it has the lock, and taking the
 * lock clears it, so it cannot be left behind. */
#define HW_LOCK_HELD 1u
#define HW_LOCK_OWED 2u

static uint32_t g_lock_sleepers;

static int hw_lock_owed_to(uint64_t since) {
    return hw_tsc() - since > g_tsc_hz / 1000u;
}

int hw_lock_try(volatile uint32_t *word, uint64_t since) {
    uint32_t v = __atomic_load_n(word, __ATOMIC_RELAXED);

    if (v & HW_LOCK_HELD) {
        if (!(v & HW_LOCK_OWED) && hw_lock_owed_to(since)) {
            __atomic_or_fetch(word, HW_LOCK_OWED, __ATOMIC_RELAXED);
        }
        return 0;
    }
    if ((v & HW_LOCK_OWED) && !hw_lock_owed_to(since)) {
        return 0;
    }
    return __atomic_compare_exchange_n(word, &v, HW_LOCK_HELD, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
}

/* One look's worth of waiting. A tenth of a millisecond of spinning, which is
 * more than a lookup in memory takes, and then the core is given away: halted
 * with interrupts on, so the timer can hand it to another task, until the lock
 * is released or a tick has passed. Every one of these used to spin through the
 * holder's journal commit, a system call with its interrupts masked.
 *
 * Only a task on its own stack can wait like this (hw_may_switch_here); anybody
 * else goes on spinning. */
void hw_lock_wait(volatile uint32_t *word, uint64_t since) {
    hw_word_wait(word, HW_LOCK_HELD, since);
}

/* The same, for a word that is taken while any bit of `held` is in it: an
 * address space's lock names its holder rather than a flag. */
void hw_word_wait(volatile uint32_t *word, uint32_t held, uint64_t since) {
    uint64_t rflags;

    hw_tlb_service_flush();   /* the holder may be waiting for this core's */
    __asm__ __volatile__("pause" ::: "memory");
    if (hw_tsc() - since < g_tsc_hz / 10000u || !hw_may_switch_here()) {
        return;
    }
    __asm__ __volatile__("pushfq; popq %0; cli" : "=r"(rflags) : : "memory");
    __atomic_add_fetch(&g_lock_sleepers, 1u, __ATOMIC_SEQ_CST);
    __atomic_store_n(&hw_this_cpu()->parked_on, word, __ATOMIC_RELAXED);
    __atomic_store_n(&hw_this_cpu()->parked, 1u, __ATOMIC_SEQ_CST);
    if (*word & held) {
        __atomic_add_fetch(&vibeos_task_stats()->lock_sleeps, 1u, __ATOMIC_RELAXED);
        __asm__ __volatile__("sti; hlt; cli" ::: "memory");
    }
    __atomic_store_n(&hw_this_cpu()->parked, 0u, __ATOMIC_RELEASE);
    __atomic_sub_fetch(&g_lock_sleepers, 1u, __ATOMIC_RELAXED);
    if (rflags & 0x200ull) {
        __asm__ __volatile__("sti" ::: "memory");
    }
}

/* The exchange is a full fence, which is what makes one of the two see the
 * other: a sleeper that counted itself reads the word, this reads the count.
 *
 * Only the cores in hlt for this word are told. Every parked core was, whatever
 * it waited for, and a lock that goes from hand to hand while a desktop starts
 * was most of what VirtualBox left the guest for: an interrupt sent, one taken,
 * its end and the next hlt, some sixty microseconds each (M-425). A waiter that
 * has lost its core is READY, and picked like any other. */
void hw_lock_give(volatile uint32_t *word) {
    hw_word_give(word, HW_LOCK_HELD);
}

void hw_word_give(volatile uint32_t *word, uint32_t held) {
    __atomic_and_fetch(word, ~held, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&g_lock_sleepers, __ATOMIC_RELAXED) != 0u) {
        const uint64_t flags = vibeos_x86_64_irq_save();
        const hw_cpu_t *me = hw_this_cpu();
        uint32_t i;

        for (i = 0; i < VIBEOS_HW_MAX_CPUS; i++) {
            hw_cpu_t *c = &g_cpus[i];
            uint32_t one = 1u;

            if (c != me && c->online && __atomic_load_n(&c->parked, __ATOMIC_ACQUIRE) == 1u &&
                __atomic_load_n(&c->parked_on, __ATOMIC_RELAXED) == word &&
                __atomic_compare_exchange_n(&c->parked, &one, 0u, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
                vibeos_x86_64_lapic_ipi_one(c->lapic_id, 0xFDu);
            }
        }
        vibeos_x86_64_irq_restore(flags);
    }
}

/* A block cache's lock (M-230): held while the device answers, with interrupts
 * as they were, and waited for as above. Taken and counted in one step, so the
 * scheduler never finds a holder it does not know of and leaves it its core
 * (M-146, M-167): a mount's lock does the same and also remembers who has it,
 * which is a table to search and too much for every block read. */
void hw_disk_lock(volatile uint32_t *word) {
    const uint64_t since = hw_tsc();
    int waited = 0;

    for (;;) {
        uint64_t flags = vibeos_x86_64_irq_save();

        if (hw_lock_try(word, since)) {
            if (hw_current_task() >= 0 && g_tasks[hw_current_task()].disk_locks++ == 0u) {
                g_tasks[hw_current_task()].disk_since = hw_tsc();
            }
            vibeos_x86_64_irq_restore(flags);
            if (waited) {
                vibeos_lat_add(VIBEOS_LAT_WAIT_DISK, hw_ns_since(since));
            }
            return;
        }
        waited = 1;
        vibeos_x86_64_irq_restore(flags);
        hw_lock_wait(word, since);
    }
}

void hw_disk_unlock(volatile uint32_t *word) {
    uint64_t flags = vibeos_x86_64_irq_save();

    if (hw_current_task() >= 0 && g_tasks[hw_current_task()].disk_locks != 0u) {
        if (--g_tasks[hw_current_task()].disk_locks == 0u) {
            vibeos_lat_add(VIBEOS_LAT_HOLD_DISK, hw_ns_since(g_tasks[hw_current_task()].disk_since));
        }
    }
    hw_lock_give(word);
    vibeos_x86_64_irq_restore(flags);
}

void hw_spin_lock_named(hw_lock_t *lock, const char *fn) {
    uint64_t flags;
    uint64_t spins = 0;
    uint64_t since = 0;   /* when it was found taken */

    __asm__ __volatile__("pushfq\n\tpopq %0\n\tcli" : "=r"(flags) : : "memory");
    while (__sync_lock_test_and_set(&lock->locked, 1)) {
        since = since != 0u ? since : hw_tsc();
        while (lock->locked) {
            if (++spins > VIBEOS_HW_LOCK_SPIN_LIMIT) {
                /* Read before panicking: hw_panic parks the other cores, and
                 * the holder's identity is the whole point of the message. */
                const char *held_by = lock->owner_fn;
                int held_cpu = lock->owner_cpu;

                hw_lock_deadlock(lock, fn, held_by, held_cpu);
                spins = 0;   /* reached only if the panic ever returns */
            }
            /* The holder may be waiting for this core to flush. */
            hw_tlb_service_flush();
            __asm__ __volatile__("pause" ::: "memory");
        }
    }
    lock->flags = flags;
    lock->owner_cpu = (int)hw_cpu_slot();
    lock->owner_fn = fn;
    if ((uint32_t)lock->owner_cpu < VIBEOS_HW_MAX_CPUS) {
        g_spin_depth[lock->owner_cpu]++;
    }
    if (since != 0u) {
        vibeos_lat_add(lock == &g_sched_lock ? VIBEOS_LAT_WAIT_SCHED
                       : lock == &g_mm_lock  ? VIBEOS_LAT_WAIT_MM
                       : lock == &g_net_lock ? VIBEOS_LAT_WAIT_NET
                                             : VIBEOS_LAT_WAIT_SPIN,
                       hw_ns_since(since));
    }
    if (lock == &g_net_lock) {
        g_net_since = hw_tsc();
    }
}

void hw_spin_lock(hw_lock_t *lock) {
    hw_spin_lock_named(lock, "unnamed");
}

void hw_spin_unlock(hw_lock_t *lock) {
    uint64_t flags = lock->flags;

    if (lock == &g_net_lock) {
        vibeos_lat_add(VIBEOS_LAT_HOLD_NET, hw_ns_since(g_net_since));
    }
    /* Cleared before the release, not after: a core that takes the lock the
     * instant it is freed would otherwise have its owner overwritten by the
     * previous holder's tidying, and the deadlock report would name the wrong
     * one. Same shape as the exit ordering this kernel already carries a long
     * comment about. */
    lock->owner_fn = 0;
    if ((uint32_t)lock->owner_cpu < VIBEOS_HW_MAX_CPUS && g_spin_depth[lock->owner_cpu] != 0u) {
        g_spin_depth[lock->owner_cpu]--;
    }
    lock->owner_cpu = -1;
    __sync_lock_release(&lock->locked);
    if (flags & 0x200ull) {   /* only re-enable if the caller had them on */
        __asm__ __volatile__("sti" ::: "memory");
    }
}

struct gdt_pointer {
    uint16_t limit;
    uint64_t base;
} __attribute__((packed));

static void hw_setup_tss_descriptor(uint32_t index, uint64_t base, uint32_t limit) {
    g_gdt[index] = (uint64_t)(limit & 0xFFFFu)
                 | ((base & 0xFFFFull) << 16)
                 | (((base >> 16) & 0xFFull) << 32)
                 | (0x89ull << 40)                      /* present, 64-bit TSS (available) */
                 | (((uint64_t)(limit >> 16) & 0xFull) << 48)
                 | (((base >> 24) & 0xFFull) << 56);
    g_gdt[index + 1] = (base >> 32) & 0xFFFFFFFFull;
}

/* ---- IDT ---------------------------------------------------------------- */

struct idt_entry {
    uint16_t offset_low;
    uint16_t selector;
    uint8_t  ist;
    uint8_t  type_attr;
    uint16_t offset_mid;
    uint32_t offset_high;
    uint32_t reserved;
} __attribute__((packed));

struct idt_pointer {
    uint16_t limit;
    uint64_t base;
} __attribute__((packed));

/* quota: none - the machine's own hardware; no program adds one. */
static struct idt_entry g_idt[VIBEOS_HW_IDT_GATES];

/* Populated by isr.S: one assembly stub entry point per wired vector. */
extern uint64_t vibeos_isr_stub_table[VIBEOS_HW_WIRED_VECTORS];

/* Ring-3 support implemented in isr.S. */
extern void vibeos_x86_64_ring3_enter(uint64_t user_rip, uint64_t user_rsp);
extern void vibeos_x86_64_ring3_resume(void);


/* vibeos_x86_64_isr_frame_t now lives in arch_hw_internal.h. */

/* The two disk interrupt handlers, declared where the dispatcher can see
 * them. They were being called implicitly: gcc accepts that with a warning,
 * clang refuses it, and code scanning reported both call sites. */


int hw_user_range_ok(uint64_t va, uint64_t len, int need_write);
/* The fault-tolerant copy's faulting range and recovery point (uaccess.S). */
extern const char vibeos_uaccess_copy_begin[];
extern const char vibeos_uaccess_copy_end[];
extern void vibeos_uaccess_copy_fixup(void);
extern const char vibeos_uaccess_atomic_begin[];
extern const char vibeos_uaccess_atomic_end[];
static uint64_t g_uaccess_recovered;

/* Load the shared GDT on this CPU, install its private TSS, and point GS.base
 * at its per-CPU block. Every core runs this; the shared descriptors are
 * rewritten identically, which is harmless. */
void hw_load_gdt(uint32_t cpu_index) {
    struct gdt_pointer gdtr;
    hw_cpu_t *cpu = &g_cpus[cpu_index];
    uint64_t kstack_top =
        (uint64_t)(uintptr_t)&g_kernel_syscall_stack[cpu_index][sizeof(g_kernel_syscall_stack[0])];
    uint32_t i;

    g_gdt[0] = 0x0000000000000000ull;        /* null                        */
    g_gdt[1] = 0x00AF9A000000FFFFull;        /* kernel code (0x08, DPL=0)   */
    g_gdt[2] = 0x00CF92000000FFFFull;        /* kernel data (0x10, DPL=0)   */
    g_gdt[3] = 0x00CFF2000000FFFFull;        /* user data   (0x18, DPL=3)   */
    g_gdt[4] = 0x00AFFA000000FFFFull;        /* user code   (0x20, DPL=3)   */

    for (i = 0; i < (uint32_t)sizeof(cpu->tss); i++) {
        ((uint8_t *)(void *)&cpu->tss)[i] = 0;
    }
    cpu->tss.rsp0 = kstack_top;
    /* IST slot 1: the timer interrupt's own stack on this CPU (see above). */
    cpu->tss.ist[0] =
        (uint64_t)(uintptr_t)&g_timer_ist_stack[cpu_index][sizeof(g_timer_ist_stack[0])];
    /* IST slot 2: the double fault's (see above). */
    cpu->tss.ist[1] =
        (uint64_t)(uintptr_t)&g_df_ist_stack[cpu_index][sizeof(g_df_ist_stack[0])];
    cpu->tss.ist[2] =
        (uint64_t)(uintptr_t)&g_wake_ist_stack[cpu_index][sizeof(g_wake_ist_stack[0])];
    cpu->tss.iomap_base = (uint16_t)sizeof(cpu->tss);
    cpu->syscall_kstack_top = kstack_top;
    cpu->self = cpu;
    cpu->index = cpu_index;
    cpu->current_task = -1;
    cpu->hc_current = -1;
    cpu->idle_task = -1;
    hw_setup_tss_descriptor(5u + 2u * cpu_index, (uint64_t)(uintptr_t)&cpu->tss,
                            (uint32_t)(sizeof(cpu->tss) - 1u));

    gdtr.limit = (uint16_t)(sizeof(g_gdt) - 1u);
    gdtr.base = (uint64_t)(uintptr_t)&g_gdt[0];

    __asm__ __volatile__(
        "lgdt %0\n\t"
        "mov $0x10, %%ax\n\t"
        "mov %%ax, %%ds\n\t"
        "mov %%ax, %%es\n\t"
        "mov %%ax, %%ss\n\t"
        "mov %%ax, %%fs\n\t"
        "mov %%ax, %%gs\n\t"
        "pushq $0x08\n\t"           /* new CS */
        "leaq 1f(%%rip), %%rax\n\t"
        "pushq %%rax\n\t"
        "lretq\n\t"                 /* far return reloads CS */
        "1:\n\t"
        :
        : "m"(gdtr)
        : "rax", "memory");

    __asm__ __volatile__("ltr %0" : : "r"(VIBEOS_HW_TSS_SEL_FOR(cpu_index)));
    g_tr_cpu[cpu_index] = vibeos_x86_64_cpu_id() + 1u;   /* the last time CPUID is asked here */

    /* GS.base -> this CPU's block. Must come after the %gs selector load above,
     * which resets the base to zero. IA32_KERNEL_GS_BASE is what ring 3 will
     * get at its first swapgs: nothing, until a task's own base is loaded by the
     * context switch. It used to hold this block too, "so a stray swapgs cannot
     * desynchronize the two" - there was no swapgs then; now every entry swaps
     * by GS.base and every exit by the frame (isr.S). */
    {
        uint64_t v = (uint64_t)(uintptr_t)cpu;
        __asm__ __volatile__("wrmsr" : : "c"(0xC0000101u), "a"((uint32_t)v),
                             "d"((uint32_t)(v >> 32)));
        __asm__ __volatile__("wrmsr" : : "c"(0xC0000102u), "a"(0u), "d"(0u));
    }
}

static void hw_set_gate_attr(uint32_t vector, uint64_t handler, uint8_t type_attr) {
    struct idt_entry *e = &g_idt[vector];
    e->offset_low = (uint16_t)(handler & 0xFFFFull);
    e->selector = (uint16_t)VIBEOS_HW_KERNEL_CS;
    e->ist = 0;
    e->type_attr = type_attr;
    e->offset_mid = (uint16_t)((handler >> 16) & 0xFFFFull);
    e->offset_high = (uint32_t)((handler >> 32) & 0xFFFFFFFFull);
    e->reserved = 0;
}

static void hw_set_gate(uint32_t vector, uint64_t handler) {
    hw_set_gate_attr(vector, handler, (uint8_t)VIBEOS_HW_GATE_INTERRUPT);
}

extern char vibeos_isr_128[];   /* isr.S: stub for the 0x80 syscall gate      */
extern char vibeos_isr_255[];   /* isr.S: stub for the LAPIC spurious vector  */
extern char vibeos_isr_253[];   /* isr.S: stub for the look-again IPI        */
extern char vibeos_isr_254[];   /* isr.S: stub for the TLB shootdown IPI      */

/* The local APIC's end-of-interrupt (apic.c); the rest of the APIC and SMP
 * interface is smp.c's. */
extern void vibeos_x86_64_lapic_eoi(void);

/* The network interface is whichever device registered one (C7,
 * include/vibeos/device.h); see hw_net_bringup. */

#include "vibeos/log.h"
#include "vibeos/klog.h"
#include "vibeos/crash.h"
#include "vibeos/device.h"

_Static_assert(VIBEOS_DEVICE_VECTOR_BASE + VIBEOS_DEVICE_VECTORS <= VIBEOS_HW_WIRED_VECTORS,
               "every vector the registry hands out needs a stub in isr.S");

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

/* The root: what "/" is, and what exec, the page cache and every relative
 * path read. The boot volume until the storage scan finds the native root
 * (docs/filesystems/ext4/design.md step 4), then that ext4 partition.
 *
 * A pointer to the one mount, never a copy of it. It was a struct assigned
 * from the volume's, lock word and all: exec and the page cache entered the
 * volume under one lock and every system call under another, two cores
 * captured a block into the same slot of ext4's log - a read writes there
 * too, for atime - and inodes read back as another block's (M-174). */
vibeos_fsmount_t *g_rootfs = &g_bootfs;
/* The boot volume, the ESP, always FAT: what the kernel itself reads from it
 * - INIT.ELF, the swap file, the loop images, the write proof - stays here
 * whatever "/" becomes. They were one mount until the root moved off it. */
vibeos_fsmount_t g_bootfs;
/* Whether any disk carried a mountable boot volume. A flag rather than a longer
 * condition at the use site, because the loop that sets it already has to break
 * out of itself. */
static int g_boot_disk_mounted;

/* The desktop's back buffer, kept so the end-of-boot report can ask who else
 * owns its frames. The canary that used to sit here, written and checked by
 * this file, belongs to the GUI since C7 (kernel/io/gui.c): it writes it
 * directly after the pixels it composes into and checks it on every repaint. */
static void *g_gui_back;
static uint64_t g_gui_back_bytes;
uint64_t g_gui_back_base;
uint64_t g_gui_back_end;
uint64_t g_gui_back_shared;
uint64_t g_gui_back_lost;
/* g_ring3_write_nul and the g_abi_* counters are the Linux layer's now
 * (vibeos/linux_exports.h); this file prints them. */
extern int vibeos_x86_64_fb_init(uint64_t base, uint32_t width, uint32_t height);
extern int vibeos_x86_64_fb_ready(void);
extern void vibeos_x86_64_fb_size(uint32_t *rows, uint32_t *cols);
extern void vibeos_x86_64_fb_puts(const char *s);

/* Init program read from the on-disk filesystem, if present. */
uint8_t g_disk_init_elf[65536] __attribute__((aligned(16)));
long g_disk_init_len = -1;

static void hw_load_idt(void) {
    struct idt_pointer idtr;
    uint32_t i;
    for (i = 0; i < VIBEOS_HW_IDT_GATES; i++) {
        g_idt[i].offset_low = 0;
        g_idt[i].selector = 0;
        g_idt[i].ist = 0;
        g_idt[i].type_attr = 0;
        g_idt[i].offset_mid = 0;
        g_idt[i].offset_high = 0;
        g_idt[i].reserved = 0;
    }
    for (i = 0; i < VIBEOS_HW_WIRED_VECTORS; i++) {
        hw_set_gate(i, vibeos_isr_stub_table[i]);
    }
    /* Syscall gate: DPL=3 so ring-3 `int 0x80` is permitted (0xEE). */
    /* Not ring 3's (DPL 0): a 64-bit program's `int $0x80` is a general
     * protection fault and SIGSEGV, as on a Linux built without IA32
     * emulation. It was open to ring 3 and dispatched with the 64-bit
     * registers, where Linux's int $0x80 is the i386 ABI - another table and
     * EBX, ECX, EDX, ESI, EDI, EBP - so a 32-bit call ran as some other call
     * (issue #145). Every program here enters through `syscall`. */
    hw_set_gate_attr(0x80u, (uint64_t)(uintptr_t)vibeos_isr_128, 0x8Eu);
    /* Local-APIC spurious interrupt: must be handled, and must not be EOI'd. */
    hw_set_gate(0xFFu, (uint64_t)(uintptr_t)vibeos_isr_255);
    /* TLB shootdown. See hw_tlb_shootdown for why a kernel with more than one
     * core cannot do without it. */
    hw_set_gate(0xFDu, (uint64_t)(uintptr_t)vibeos_isr_253);
    hw_set_gate(0xFEu, (uint64_t)(uintptr_t)vibeos_isr_254);
    /* The timer runs the scheduler, so it takes IST slot 1 - a stack owned by
     * the CPU rather than by whichever task happened to be interrupted. */
    g_idt[VIBEOS_HW_IRQ_TIMER].ist = 1;
    g_idt[8].ist = 2;   /* the double fault, on a stack that cannot have overflowed */
    g_idt[0xFD].ist = 3;   /* switches tasks too (g_wake_ist_stack) */
    idtr.limit = (uint16_t)(sizeof(g_idt) - 1u);
    idtr.base = (uint64_t)(uintptr_t)&g_idt[0];
    __asm__ __volatile__("lidt %0" : : "m"(idtr) : "memory");
}

/* Application processors share the BSP's IDT; they only need to point at it. */
void hw_load_idt_only(void) {
    struct idt_pointer idtr;
    idtr.limit = (uint16_t)(sizeof(g_idt) - 1u);
    idtr.base = (uint64_t)(uintptr_t)&g_idt[0];
    __asm__ __volatile__("lidt %0" : : "m"(idtr) : "memory");
}

static uint64_t hw_read_cr2(void) {
    uint64_t v;
    __asm__ __volatile__("mov %%cr2, %0" : "=r"(v));
    return v;
}

static void hw_outb(uint16_t port, uint8_t value) {
    __asm__ __volatile__("outb %0, %1" : : "a"(value), "Nd"(port));
}

static void hw_io_wait(void) {
    /* Write to an unused port to give the PIC time to settle between commands. */
    __asm__ __volatile__("outb %%al, $0x80" : : "a"((uint8_t)0));
}

/* Timer tick counter, incremented from the IRQ0 handler. */
volatile uint64_t g_timer_ticks;

/* Remap the 8259 PIC so IRQ 0-15 arrive as vectors 0x20-0x2F, then mask
 * everything except the timer (IRQ0). */
static void hw_pic_remap(void) {
    hw_outb(PIC1_CMD, 0x11); hw_io_wait();   /* ICW1: init + expect ICW4 */
    hw_outb(PIC2_CMD, 0x11); hw_io_wait();
    hw_outb(PIC1_DATA, 0x20); hw_io_wait();  /* ICW2: master vector offset */
    hw_outb(PIC2_DATA, 0x28); hw_io_wait();  /* ICW2: slave vector offset  */
    hw_outb(PIC1_DATA, 0x04); hw_io_wait();  /* ICW3: slave on IRQ2         */
    hw_outb(PIC2_DATA, 0x02); hw_io_wait();  /* ICW3: slave cascade id      */
    hw_outb(PIC1_DATA, 0x01); hw_io_wait();  /* ICW4: 8086 mode             */
    hw_outb(PIC2_DATA, 0x01); hw_io_wait();
    hw_outb(PIC1_DATA, 0xF8);   /* IRQ0 timer, IRQ1 keyboard, IRQ2 cascade */
    hw_outb(PIC2_DATA, 0xEF);   /* IRQ12 mouse, on the slave controller */
    hw_outb(PIC2_DATA, 0xFF);                /* mask all slave IRQs          */
}

/* Program PIT channel 0 to a periodic square wave at VIBEOS_HW_TIMER_HZ. */
static void hw_pit_init(void) {
    uint32_t divisor = PIT_BASE_HZ / VIBEOS_HW_TIMER_HZ;
    hw_outb(PIT_CMD, 0x36);                       /* ch0, lo/hi byte, mode 3 */
    hw_outb(PIT_CH0, (uint8_t)(divisor & 0xFF));
    hw_outb(PIT_CH0, (uint8_t)((divisor >> 8) & 0xFF));
}

/* Set once the APIC pair has taken over from the 8259s. */
int g_apic_mode;

static void hw_pic_send_eoi(uint32_t vector) {
    if (g_apic_mode) {
        vibeos_x86_64_lapic_eoi();
        return;
    }
    if (vector >= 40u) {          /* IRQ came via the slave PIC */
        hw_outb(PIC2_CMD, PIC_EOI);
    }
    hw_outb(PIC1_CMD, PIC_EOI);
}
/* Defined with the task code, because it needs the signal numbers that are
 * #defined a thousand lines below here and C only reads the file once. */
/* Defined with the task table: answers whether a frame about to be freed
 * is still mapped by a live process. */
/* How many owned mappings the last walk found. One is a lost reference; more
 * than one says how many were lost, which is the difference between "somebody
 * forgot a get" and "a whole fork's worth went missing". */
/* The mapper count was a global, written by whichever core happened to be
 * inside this walk. Two cores checking a free at the same moment overwrote each
 * other's count, so the report printed numbers that were not the ones it
 * decided on - a line reading "mappers=0 owners=0" from a check that only fires
 * when mappers exceeds owners. Rare while the check sampled one free in
 * sixteen, and immediate once it looked at every one, which is how it was
 * found. It is a local now, returned to the caller. */

static void hw_log_field(const char *name, uint64_t value) {
    vibeos_x86_64_serial_puts(name);
    vibeos_x86_64_serial_puts("=0x");
    vibeos_x86_64_serial_print_hex(value);
}

/* Bring-up-local trap sink. On-metal CPU exceptions are routed through the
 * portable decision model (vibeos_trap_dispatch_ex) so the same classify /
 * action logic that host tests cover also governs real faults. A later
 * milestone will point this at the live kernel trap_state and current PID
 * once user processes exist. */
static vibeos_trap_state_t g_arch_trap_state;
static int g_arch_trap_ready;

static const char *hw_action_name(vibeos_trap_action_t action) {
    switch (action) {
        case VIBEOS_TRAP_ACTION_CONTINUE: return "CONTINUE";
        case VIBEOS_TRAP_ACTION_KILL_CURRENT: return "KILL_CURRENT";
        case VIBEOS_TRAP_ACTION_PANIC: return "PANIC";
        default: return "UNKNOWN";
    }
}

/* ---- the three hot paths, counted and timed (core plan C0) -----------------
 *
 * This kernel had no performance measurement of any kind. Not a benchmark, not
 * a timing, not a budget - so every statement anybody could make about its
 * speed, including a reassuring one, was invented. The core refactor adds
 * indirect calls to paths that run thousands of times a boot, and without a
 * baseline it could not be shown *not* to have cost anything.
 *
 * What the first two measured boots actually showed, which is not what this
 * comment said before they were taken:
 *
 *   syscalls 1416 / 1381   faults 396 / 378   switches 516 / 497
 *
 * The counts were going to be described here as deterministic, and ratcheted on
 * that basis. They are not - they move three to four per cent boot to boot,
 * because what the machine does depends on how the services interleave. So
 * neither the counts nor the cycles can be ratcheted from a single sample, and
 * the gate asserts only that they are non-zero until the spread is known. That
 * is the same mistake the memory manager's P2 made, caught this time by taking
 * a second measurement before writing the criterion rather than after.
 *
 * The **cycles** are noisier still, and the mean is not a baseline at all: a
 * syscall that blocks is timed across the block, so the first boot read 46
 * million cycles per syscall and was reporting how long waitpid waited. The
 * minimum is the usable one - 728 cycles for a syscall, against a mean sixty
 * thousand times larger. A blocked task cannot lower a minimum, and an added
 * lookup or lock on the path raises it.
 *
 * The fault minimum came out at 808,000 cycles, which is large enough to be
 * worth a note rather than an explanation: the copy-on-write fault sends a TLB
 * shootdown IPI and waits for the acknowledgements, so most of that is likely
 * the round trip. Likely, not measured - under TCG the emulated cost of an IPI
 * bears no fixed relation to a real one, and this is exactly the kind of number
 * this project has a rule against reasoning about without a second source.
 *
 * Cost of the instrumentation itself: two rdtsc and one atomic add per event.
 * Under TCG that is far below the cost of the event being measured. On metal it
 * would be worth revisiting, and this comment is the note saying so. */
/* hw_perf_t is in arch_hw_internal.h: the context switch counts into one. */

hw_perf_t g_perf_syscall;
hw_perf_t g_perf_fault;
hw_perf_t g_perf_switch;

/* hw_tsc is in arch_hw_internal.h: the disk drivers bound their waits by it. */

volatile uint64_t g_tsc_hz = 2000000000ull;

static int g_tsc_measured;

/* Once; a measurement far from anything a machine runs at is refused and the
 * default kept. `ref` is the clock it was measured on. */
void vibeos_x86_64_tsc_hz_set(uint64_t hz, const char *ref) {
    g_tsc_measured = 1;
    if (hz >= 100000000ull && hz <= 20000000000ull) {
        g_tsc_hz = hz;
    }
    vibeos_x86_64_serial_lock();
    vibeos_x86_64_serial_puts("[HW] TSC_HZ measured=0x");
    vibeos_x86_64_serial_print_hex(hz);
    vibeos_x86_64_serial_puts(" used=0x");
    vibeos_x86_64_serial_print_hex(g_tsc_hz);
    vibeos_x86_64_serial_puts(" ref=");
    vibeos_x86_64_serial_puts(ref);
    vibeos_x86_64_serial_puts("\n");
    vibeos_x86_64_serial_unlock();
}

/* By the clock owner on its ticks, for a machine with no ACPI PM timer: the
 * TSC across a hundred of them is a second's worth of cycles (M-171), if the
 * ticks arrive on time. The PM timer measures it at bring-up (apic.c). */
void hw_tsc_calibrate(uint64_t ticks) {
    static uint64_t from;

    if (g_tsc_measured) {
        return;
    }

    if (ticks == VIBEOS_HW_TIMER_HZ) {
        from = hw_tsc();
    } else if (ticks == 2u * VIBEOS_HW_TIMER_HZ && from != 0u) {
        vibeos_x86_64_tsc_hz_set(hw_tsc() - from, "ticks");
    }
}

/* Atomic because all four cores take syscalls and faults. A lost increment here
 * would be the same defect the copy-on-write refcounts had, with a much smaller
 * blast radius - but a counter that is wrong is worse than no counter, because
 * this project's whole method is believing them. */
static inline void hw_perf_add(hw_perf_t *p, uint64_t started) {
    uint64_t took = hw_tsc() - started;
    uint64_t seen;

    __sync_fetch_and_add(&p->count, 1ull);
    __sync_fetch_and_add(&p->cycles, took);
    /* Compare-exchange rather than a read and a store: four cores are in here,
     * and a lost minimum is a number that silently reports somebody else's
     * sample. The loop retries only when another core lowered it in between,
     * which by construction cannot spin for long - each iteration means the
     * value strictly decreased. */
    for (;;) {
        seen = p->min;
        if (seen != 0ull && took >= seen) {
            break;
        }
        if (__sync_bool_compare_and_swap(&p->min, seen, took)) {
            break;
        }
    }
}
void vibeos_x86_64_syscall_dispatch(vibeos_x86_64_isr_frame_t *frame);

/* Did this tick find the task in its own code? The privilege level says so but
 * for one case: a system call runs with interrupts off, so a tick that falls
 * in one waits for the iretq and arrives before a single instruction of the
 * program has run. Such a tick is the kernel's, and what tells it is that the
 * program stands exactly where the call returned to. Without this a program
 * that only made system calls had no system time at all (M-273). */
static int hw_tick_was_user(hw_cpu_t *cpu, const vibeos_x86_64_isr_frame_t *frame) {
    uint64_t back = cpu->syscall_rip;

    cpu->syscall_rip = 0;
    return (frame->cs & 3u) == 3u && frame->rip != back;
}

/* Whether the tick found the core stopped: hlt is one byte, and the interrupt
 * returns to the one after it. Whoever's hlt it was - a call that waits, a lock,
 * the kernel task until userland ends - the core did nothing, and charging the
 * task had /proc/stat show a quarter of an idle machine busy (M-349). */
static int hw_tick_was_hlt(const vibeos_x86_64_isr_frame_t *frame) {
    return (frame->cs & 3u) == 0u && ((const uint8_t *)frame->rip)[-1] == 0xF4u;
}

/* Asked with interrupts off: a task moved to another core between finding its
 * block and reading it would answer for the core it left. */
int hw_in_irq(void) {
    uint64_t flags;
    int in;

    __asm__ __volatile__("pushfq; popq %0; cli" : "=r"(flags) : : "memory");
    in = hw_this_cpu()->in_irq != 0u;
    if (flags & 0x200u) {
        __asm__ __volatile__("sti" ::: "memory");
    }
    return in;
}

/* Called from the assembly common stub with a pointer to the saved frame. */
void vibeos_x86_64_isr_handler(vibeos_x86_64_isr_frame_t *frame) {
    vibeos_trap_frame_t tf;
    vibeos_trap_decision_t decision;
    uint64_t fault_address;

    /* Software syscall gate (int 0x80), Linux argument order. */
    if (frame->vector == 0x80u) {
        frame->rax = (uint64_t)vibeos_x86_64_syscall_any(frame);
        return;
    }

    /* Hardware IRQs (post-remap vectors 0x20-0x2F): acknowledge to the PIC. The
     * timer (IRQ0) additionally drives the preemptive scheduler. */
    /* Local-APIC spurious interrupt: by architecture it must NOT be EOI'd. */
    if (frame->vector == 0xFFu) {
        return;
    }

    /* TLB shootdown: another core changed a mapping in an address space this
     * one may be running, and a stale entry here would let it keep writing
     * through permissions that no longer exist. Reloading CR3 drops every
     * non-global entry, which is heavier than invalidating one page and is
     * what makes it correct without the sender having to say which page. */
    if (frame->vector == 0xFEu) {
        /* The request may already have been answered by a spin loop on this
         * core before the IPI landed; then there is nothing left to do. */
        hw_tlb_service_flush();
        vibeos_x86_64_lapic_eoi();
        return;
    }

    /* Something a waiting task may be waiting for has happened on another core
     * (hw_wake_parked). Arriving is all of it: the hlt is over, and the task
     * looks again. An idle core was told because a task that waited off its
     * core may run again (hw_wait_note): it picks it now, as a tick would. So
     * does a core whose task still has nothing to look at, when another could
     * run: it stood in hlt for a sleeper to the end of the tick while the task
     * the event was for waited for a core (M-346). */
    if (frame->vector == 0xFDu) {
        int lend = hw_core_waits(hw_this_cpu()->index) && hw_work_for(hw_this_cpu()->index) &&
                   hw_on_task_stack(hw_this_cpu()->current_task, frame->rsp);

        vibeos_x86_64_lapic_eoi();
        if (lend) {
            __atomic_add_fetch(&g_cores_lent, 1u, __ATOMIC_RELAXED);
        }
        if (lend ||
            (hw_this_cpu()->current_task >= 0 && hw_this_cpu()->current_task == hw_this_cpu()->idle_task)) {
            hw_this_cpu()->in_irq = 1u;
            hw_schedule(frame);
            hw_this_cpu()->in_irq = 0u;
        }
        return;
    }

    if (frame->vector >= VIBEOS_HW_IRQ_BASE && frame->vector < VIBEOS_HW_WIRED_VECTORS) {
        /* Somebody has panicked. Stop being a running machine.
         *
         * Checked here rather than only in the scheduler because a core that is
         * idle still takes this interrupt, and a half-stopped machine is what
         * made the original failure so hard to read. */
        if (g_panicked) {
            vibeos_x86_64_serial_lock();
            vibeos_x86_64_serial_puts("[PANIC] parked cpu 0x");
            vibeos_x86_64_serial_print_hex((uint64_t)vibeos_x86_64_cpu_id());
            vibeos_x86_64_serial_puts("\n");
            vibeos_x86_64_serial_unlock();
            for (;;) {
                __asm__ __volatile__("cli; hlt");
            }
        }
        hw_this_cpu()->in_irq = 1u;
        if (frame->vector == VIBEOS_HW_IRQ_TIMER) {
            /* Every core, before the clock-owner test: a core that keeps
             * running the same task never reloads CR3 on its own, and that is
             * the core most likely to be holding the stale translation. */
            hw_tlbq_help_quiesce();
            hw_random_tick();
            /* Every core's LAPIC timer lands here; only one may own the clock. */
            if (!g_apic_mode || hw_this_cpu()->index == 0u) {
                g_timer_ticks++;
                /* The process timers that are due (L2 step 3): on the clock
                 * owner, against the clock it has just advanced. */
                vibeos_ptimer_tick(g_timer_ticks, hw_ptimer_fire);
                /* Give back the frames whose stale translations have expired.
                 *
                 * On the clock owner only, and deliberately: this walks 512
                 * slots, and doing it on four cores buys nothing - the frames
                 * become releasable when *other* cores advance, which they do
                 * whether or not anybody is looking. munmap drains too, so a
                 * machine that is unmapping hard does not wait for a tick.
                 * One batch a tick: this runs with interrupts off. */
                hw_tlbq_drain_tick();
                if (g_timer_ticks % (VIBEOS_HW_TIMER_HZ / 10u) == 0u) {
                    hw_power_button_tick();
                }
                if (g_timer_ticks % VIBEOS_HW_TIMER_HZ == 0u) {
                    hw_sched_starvation_check(g_timer_ticks);   /* WO-116 */
                    hw_tsc_calibrate(g_timer_ticks);             /* M-171 */
                }
            }
            /* Accounting is charged by *every* core, unlike the clock above.
             *
             * The distinction matters and is easy to get backwards: the clock
             * owner counts wall time, and accounting counts CPU time. On four
             * cores those differ by a factor of four, and charging only the
             * owner would report a machine as three quarters idle no matter
             * what it was doing. */
            {
                hw_cpu_t *acpu = hw_this_cpu();
                int cur = acpu->current_task;
                int idle = 0;
                int user = hw_tick_was_user(acpu, frame);

                /* Bounded before it indexes the table, not after. This runs on
                 * every timer interrupt on every core, including before the
                 * task table means anything, and an interrupt handler that
                 * indexes an array with a value it has not checked is how a
                 * boot goes quiet somewhere unrelated. */
                if (cur < 0 || cur >= VIBEOS_HW_MAX_TASKS) {
                    cur = -1;
                } else {
                    idle = g_tasks[cur].id.is_idle;
                }
                vibeos_account_tick(acpu->index, cur, idle || hw_tick_was_hlt(frame), user);
                /* And the policy's virtual time, which is what it picks by.
                 * Never charged before L2 step 4 either: with every task at
                 * the same virtual time, the policy would pick the lowest slot
                 * number for ever. */
                if (cur >= 0 && !idle) {
                    vibeos_sched_policy_charge((uint32_t)cur, 1u);
                }
                /* And to the CPU-time timers of whatever it was running. */
                if (cur >= 0 && !idle) {
                    hw_ptimer_charge_current(cur, user);
                }
            }
            hw_pic_send_eoi((uint32_t)frame->vector);
            /* One core owns the network clock: draining the device from every
             * core would just contend on the same lock. */
            if (!g_apic_mode || hw_this_cpu()->index == 0u) {
                hw_net_pump();
                /* Repaint the display, whichever one is registered. Cheap by
                 * construction: the pointer's two small rectangles, and the
                 * text window when its contents changed. */
                vibeos_display_tick();
            }
            hw_schedule(frame); /* may rewrite the frame to switch tasks */
            hw_this_cpu()->in_irq = 0u;
            /* Only when returning to ring 3: a signal frame goes on the user
             * stack, and there is not one to build on if the interrupt hit
             * kernel code. */
            if ((frame->cs & 3u) == 3u) {
                (void)linux_signal_deliver((struct ks_regs *)frame);
            }
            return;
        }
        /* Every IOAPIC-delivered vector, counted once. The discriminating
         * measurement for "the device raises no interrupt": if nothing above
         * 32 but the timer ever arrives, delivery is broken for everything;
         * if the keyboard's arrives, delivery works and the fault is the
         * device's. */
        if (frame->vector > 32u && frame->vector < 48u) {
            g_ioapic_irqs[frame->vector - 33u]++;
        }
        /* A vector the device registry handed out: to the device in that slot.
         * The disks used to route their PCI lines to 42 and 43, chosen by hand
         * inside the legacy range, and each had its own branch here (C7). */
        if (frame->vector >= VIBEOS_DEVICE_VECTOR_BASE &&
            frame->vector < VIBEOS_DEVICE_VECTOR_BASE + VIBEOS_DEVICE_VECTORS) {
            if (vibeos_device_irq_vector((uint32_t)frame->vector) < 0) {
                g_device_stray_irqs++;
            }
            hw_this_cpu()->in_irq = 0u;
            hw_pic_send_eoi((uint32_t)frame->vector);
            return;
        }
        /* A legacy line, to every device registered on it (C7). This used to
         * be one branch per driver, each naming it - the mouse on 44, the
         * keyboard on 33 - so a new input device meant editing this handler. */
        if (frame->vector >= 32u && frame->vector < 48u &&
            (vibeos_device_irq((int)frame->vector - 32) & VIBEOS_DEV_IRQ_INPUT)) {
            g_input_irq_wakes++;
            hw_keyboard_wake();
        }
        hw_this_cpu()->in_irq = 0u;
        hw_pic_send_eoi((uint32_t)frame->vector);
        return;
    }

    fault_address = (frame->vector == 14u) ? hw_read_cr2() : 0u;

    /* A write to a shared page is not an error, it is the mechanism: fork
     * leaves both processes pointing at the same read-only frame, and this is
     * where the copy actually happens. Resolved faults must be handled before
     * anything is reported, or every fork would look like a crash. */
    if (frame->vector == 14u) {
        /* Timed and counted here rather than inside hw_handle_cow_fault, which
         * has five returns: at the call site the measurement is one pair of
         * reads and cannot miss an exit path. Counted only when the fault was
         * *resolved* - an unresolved one ends in a kill or a panic, and folding
         * those into the same number would make the mean drift with how often
         * the machine crashed rather than with how fast it faults. */
        uint64_t t0 = hw_tsc();
        /* Major for a page read back from swap. A file's page may come from
         * the disk too, and the cache does not say which it did: minor. */
        int major = 0;
        int resolved = hw_handle_cow_fault(fault_address, frame->error_code,
                                           frame->rip, &major);
        if (resolved) {
            hw_task_count(hw_current_task(), major ? VIBEOS_EV_MAJFLT : VIBEOS_EV_MINFLT);
            hw_perf_add(&g_perf_fault, t0);
            return;
        }
        /* A user copy that faulted (H-003, H-010): the range was valid when it
         * was checked and is not now. Resume at the copy's recovery point, which
         * returns -1 to its caller. Only for the one instruction that copies,
         * only from ring 0, and only on a user address - a kernel address
         * faulting there is a kernel bug and still panics below. */
        if ((frame->cs & 3u) == 0u &&
            ((frame->rip >= (uint64_t)(uintptr_t)vibeos_uaccess_copy_begin &&
              frame->rip < (uint64_t)(uintptr_t)vibeos_uaccess_copy_end) ||
             (frame->rip >= (uint64_t)(uintptr_t)vibeos_uaccess_atomic_begin &&
              frame->rip < (uint64_t)(uintptr_t)vibeos_uaccess_atomic_end)) &&
            hw_user_addr_ok(fault_address)) {
            g_uaccess_recovered++;
            frame->rip = (uint64_t)(uintptr_t)&vibeos_uaccess_copy_fixup;
            return;
        }
    }

    /* A program that handles its own faults (docs/abi/ L2) is asked first:
     * for such a program this is not a crash. See hw_fault_to_handler. */
    if ((frame->cs & 3u) == 3u && hw_fault_to_handler(frame, fault_address)) {
        return;
    }

    /* A kernel stack run off its bottom (M-108): a page fault in a guard page,
     * or the double fault that follows one the CPU could not push. Said by
     * name, with the task, before anything else is attempted on a machine
     * whose current stack may be the broken one. */
    if ((frame->vector == 14u && (frame->cs & 3u) == 0u && hw_kstack_guard_hit(fault_address)) ||
        (frame->vector == 8u && hw_kstack_guard_hit(frame->rsp))) {
        int slot = hw_this_cpu()->current_task;

        vibeos_x86_64_serial_lock();
        vibeos_x86_64_serial_puts("[KSTACK] guard page hit vector=0x");
        vibeos_x86_64_serial_print_hex(frame->vector);
        vibeos_x86_64_serial_puts(" slot=0x");
        vibeos_x86_64_serial_print_hex((uint64_t)(int64_t)slot);
        vibeos_x86_64_serial_puts(" pid=0x");
        vibeos_x86_64_serial_print_hex(slot >= 0 ? hw_task_pid_of(&g_tasks[slot]) : 0u);
        vibeos_x86_64_serial_puts(" rip=0x");
        vibeos_x86_64_serial_print_hex(frame->rip);
        vibeos_x86_64_serial_puts(" rsp=0x");
        vibeos_x86_64_serial_print_hex(frame->rsp);
        vibeos_x86_64_serial_puts(" cr2=0x");
        vibeos_x86_64_serial_print_hex(frame->vector == 14u ? fault_address : hw_read_cr2());
        vibeos_x86_64_serial_puts("\n");
        vibeos_x86_64_serial_unlock();
        hw_panic("kernel stack overflow: a task ran into the guard page below its kernel stack");
    }

    /* A fault report is many small writes; keep another core from splitting it. */
    vibeos_x86_64_serial_lock();
    vibeos_x86_64_serial_puts("[HW][TRAP] ");
    hw_log_field("cpu", hw_this_cpu()->index);
    vibeos_x86_64_serial_puts(" ");
    hw_log_field("task", (uint64_t)(int64_t)hw_this_cpu()->current_task);
    vibeos_x86_64_serial_puts(" ");
    hw_log_field("vector", frame->vector);
    vibeos_x86_64_serial_puts(" ");
    hw_log_field("err", frame->error_code);
    vibeos_x86_64_serial_puts(" ");
    hw_log_field("rip", frame->rip);
    vibeos_x86_64_serial_puts(" ");
    hw_log_field("cs", frame->cs);
    vibeos_x86_64_serial_puts(" ");
    hw_log_field("rsp", frame->rsp);
    vibeos_x86_64_serial_puts(" ");
    hw_log_field("ss", frame->ss);
    vibeos_x86_64_serial_puts(" ");
    hw_log_field("rflags", frame->rflags);
    if (frame->vector == 14u) {
        vibeos_x86_64_serial_puts(" ");
        hw_log_field("cr2", fault_address);
    }

    if (!g_arch_trap_ready) {
        /* Handler ran before the trap model was initialized. Fail safe. */
        hw_panic("trap before model init");
    }

    tf.rip = frame->rip;
    tf.rsp = frame->rsp;
    tf.rflags = frame->rflags;
    tf.error_code = frame->error_code;
    tf.cs = frame->cs;
    tf.fault_address = fault_address;
    tf.vector = (uint32_t)frame->vector;

    /* No log is handed to the model. It used to write into the ring directly,
     * which bypassed the ring's lock and every sink, and - because it is asked
     * with pid 0 and knows nothing of privilege - recorded `kernel_fault_panic`
     * at FATAL for every ring-3 fault the branch below then correctly survives.
     * One false FATAL per svc-crash, every boot, in the ring a panic dumps. What
     * the machine actually does is logged below, when it does it. */
    if (vibeos_trap_dispatch_ex(&g_arch_trap_state, &tf, 0,
                                0, &decision) != 0) {
        hw_panic("trap dispatch failed");
    }

    /* What is about to happen, not what the model proposed.
     *
     * These are not the same, and for a while this line said so without anyone
     * reading it. The trap model has no notion of privilege level, so it
     * answers PANIC for a page fault; the branch below then overrides that for
     * a ring-3 fault and kills the task instead. The dump printed the model's
     * answer, so a boot that correctly killed one program logged
     * `action=PANIC` and then, on the next line, `killing task, not the
     * machine`. Two statements, one of them false, and the false one is the
     * one a reader reaches first.
     *
     * That mattered: chasing the svc-press failure, `action=PANIC` was read as
     * "the machine died here" for a whole investigation, when the machine had
     * done exactly the right thing and the wedge came later and elsewhere.
     *
     * The override is decided here, before the line is written, so the line is
     * true when it is printed rather than corrected afterwards. */
    {
        int ring3 = ((frame->cs & 3u) == 3u);
        const char *acted =
            (decision.action == VIBEOS_TRAP_ACTION_CONTINUE) ? "CONTINUE"
            : ring3 ? "KILL_CURRENT" : "PANIC";

        vibeos_x86_64_serial_puts(" -> action=");
        vibeos_x86_64_serial_puts(acted);
        if (ring3 && decision.action != VIBEOS_TRAP_ACTION_CONTINUE) {
            /* The model's answer is kept too. A fault the model would have
             * panicked on and a fault it would not are different situations,
             * and collapsing them would lose the distinction the override
             * exists to make. */
            vibeos_x86_64_serial_puts(" model=");
            vibeos_x86_64_serial_puts(hw_action_name(decision.action));
        }
        vibeos_x86_64_serial_puts(" count=0x");
        vibeos_x86_64_serial_print_hex(g_arch_trap_state.trap_count);
        vibeos_x86_64_serial_puts("\n");
    }
    vibeos_x86_64_serial_unlock();

    if (decision.action == VIBEOS_TRAP_ACTION_CONTINUE) {
        /* Resumable trap (e.g. #BP): iretq returns to the saved RIP. */
        return;
    }

    /* The trace comes from the interrupted frame's own base pointer, not from
     * this handler's: what is wanted is the path that reached the fault, and
     * the handler's own frames are noise on top of it. */
    hw_backtrace(frame->rbp, frame->rip);

    /* A fault in ring 3 is the program's fault, not the machine's.
     *
     * This used to panic unconditionally, under a comment saying KILL_CURRENT
     * had no meaning because there were no user processes on metal. That
     * stopped being true when init started supervising services, and nothing
     * noticed, because the services in the manifest all died by exiting - a
     * cooperative death that never reaches this code. So "the kernel stays up
     * after a service crashes" was gated, green, and false.
     *
     * It was found from the other end: musl's stack-check stub is a `hlt`, a
     * spurious canary failure in a ring-3 test binary executed it, and one
     * privileged instruction from an unprivileged program halted the whole
     * machine with no output. Any null dereference would have done the same.
     *
     * A kernel-mode fault is still fatal - there is nothing to kill but
     * itself, and continuing would be guessing. */
    if ((frame->cs & 3u) == 3u) {
        hw_fault_kill_current_user(frame, fault_address);  /* no return, if it can */
    }
    /* The code is the one the trap model used ('TTFK'), so a dump reads the
     * same as it always has; a1 is the faulting rip, which is where the gate
     * looks for the free-page poison executed. */
    hw_log(VIBEOS_LOG_FATAL, 0x5454464bu, frame->vector, frame->rip,
           "kernel_fault_panic");
    hw_panic("unrecoverable CPU exception");
}
/* setjmp-style kernel context saved by ring3_enter (see isr.S). Global so the
 * assembly can reference it by name. Layout: rbx,rbp,r12,r13,r14,r15,rsp. */
uint64_t g_ring3_kctx[8];

/* Remap the PIC, start the PIT, enable interrupts, and confirm the timer IRQ
 * actually fires by watching the tick counter advance (bounded so we never
 * hang if delivery is broken). */
static void hw_enable_timer_irq(void) {
    uint64_t start;
    uint32_t spins;

    vibeos_x86_64_serial_puts("[HW] enabling timer IRQ (PIC remap + PIT @100Hz)\n");
    g_timer_ticks = 0;
    hw_pic_remap();
    hw_pit_init();
    __asm__ __volatile__("sti");

    start = g_timer_ticks;
    for (spins = 0; spins < 1000000000u; spins++) {
        if (g_timer_ticks - start >= 3u) {
            break;
        }
    }

    if (g_timer_ticks >= 3u) {
        vibeos_x86_64_serial_puts("[HW] TIMER_IRQ_OK ticks=0x");
        vibeos_x86_64_serial_print_hex(g_timer_ticks);
        vibeos_x86_64_serial_puts("\n");
    } else {
        vibeos_x86_64_serial_puts("[HW] TIMER_IRQ_FAIL (no ticks observed)\n");
    }
}

/* ---- SYSCALL/SYSRET (native Linux ABI) ---------------------------------- */

#define MSR_EFER   0xC0000080u
#define MSR_STAR   0xC0000081u
#define MSR_LSTAR  0xC0000082u
#define MSR_SFMASK 0xC0000084u

extern void vibeos_x86_64_syscall_entry(void); /* trampoline in isr.S */

static uint64_t hw_rdmsr(uint32_t msr) {
    uint32_t lo, hi;
    __asm__ __volatile__("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
    return ((uint64_t)hi << 32) | lo;
}

void hw_wrmsr(uint32_t msr, uint64_t value) {
    __asm__ __volatile__("wrmsr"
                         : : "c"(msr), "a"((uint32_t)value), "d"((uint32_t)(value >> 32)));
}

/* The bits of CR0 the kernel depends on, set by every core for itself (H-048).
 *
 * WP: a kernel store to a read-only page faults, which is how copy-on-write
 * works for a buffer the kernel fills. The boot processor had it from the
 * firmware. A core released from INIT does not, and nothing set it: on every
 * other core a read() into a page shared by fork wrote the frame both
 * processes were reading.
 *
 * CD and NW, which INIT sets: the core ran with its caches off. An emulator
 * does not notice and real hardware is many times slower.
 *
 * NE: an x87 error is the #MF the trap handler knows, not an interrupt from
 * an external chip.
 *
 * What was found is printed beside what was left, so the gate can ask every
 * core rather than believe this comment. */
void hw_cr0_setup(void) {
    uint64_t found, now;

    __asm__ __volatile__("movq %%cr0, %0" : "=r"(found));
    now = (found | (1ull << 16) | (1ull << 5)) & ~((1ull << 30) | (1ull << 29));
    __asm__ __volatile__("movq %0, %%cr0" :: "r"(now) : "memory");
    __asm__ __volatile__("movq %%cr0, %0" : "=r"(now));
    vibeos_x86_64_serial_lock();
    vibeos_x86_64_serial_puts("[CPU] cr0 found=0x");
    vibeos_x86_64_serial_print_hex(found);
    vibeos_x86_64_serial_puts(" now=0x");
    vibeos_x86_64_serial_print_hex(now);
    vibeos_x86_64_serial_puts("\n");
    vibeos_x86_64_serial_unlock();
}

/* EFER.NXE (M-036). PTE_NX is a reserved bit - a page fault on first touch -
 * unless the core has it enabled, and the kernel's own map carries it (M-207):
 * the first core comes through here before it loads that map, the others have it
 * from the trampoline, which found out that they can by this core having it. */
void hw_enable_nx(void) {
    uint32_t eax = 0x80000001u, ebx = 0, ecx = 0, edx = 0;

    __asm__ __volatile__("cpuid" : "+a"(eax), "=b"(ebx), "+c"(ecx), "=d"(edx));
    if ((edx & (1u << 20)) == 0u) {
        hw_panic("cpu has no NX: cannot enforce PROT_EXEC");
    }
    hw_wrmsr(MSR_EFER, hw_rdmsr(MSR_EFER) | (1ull << 11));
}

/* Enable the `syscall`/`sysret` fast path. STAR selects the CS/SS pairs:
 * SYSCALL loads kernel CS=0x08 (SS=0x10); SYSRET loads user CS=0x20|3 and
 * SS=0x18|3 from base 0x10 - which matches the data-then-code user GDT order. */
void hw_enable_syscall(void) {
    hw_enable_nx();
    hw_wrmsr(MSR_EFER, hw_rdmsr(MSR_EFER) | 1ull);     /* SCE */
    hw_wrmsr(MSR_STAR, ((uint64_t)0x10 << 48) | ((uint64_t)0x08 << 32));
    hw_wrmsr(MSR_LSTAR, (uint64_t)(uintptr_t)vibeos_x86_64_syscall_entry);
    /* The flags `syscall` clears: IF, and every one the program could set to
     * change what the kernel's first instructions do - Linux's own mask. It was
     * IF alone: a program's DF ran the kernel's copies backwards over memory
     * before their buffers (issue #183), and its TF raised #DB on the
     * program's stack before the entry had switched off it (#184). TF 0x100,
     * IF 0x200, DF 0x400, IOPL 0x3000, NT 0x4000, AC 0x40000. */
    hw_wrmsr(MSR_SFMASK, 0x47700ull);
    if (hw_this_cpu()->index == 0u) {
        vibeos_x86_64_serial_puts("[HW] syscall/sysret enabled (LSTAR set)\n");
    }
}
/* ---- Process creation (ELF -> private address space) --------------------- */


/* hw_proc_t now lives in arch_hw_internal.h. */

typedef struct {
    vibeos_hw_aspace_t *as;
} hw_load_ctx_t;


/* Sixteen bytes of timestamp counter, mixed: what seeds the pool on a machine
 * with no RDRAND, and nothing better than that. Not from the pool, which it
 * feeds. */
static void hw_tsc_mix(uint8_t out[16]) {
    uint32_t i;
    uint64_t mix = 0x9E3779B97F4A7C15ull;

    for (i = 0; i < 16u; i++) {
        uint32_t lo, hi;
        __asm__ __volatile__("rdtsc" : "=a"(lo), "=d"(hi));
        mix ^= ((uint64_t)hi << 32) | lo;
        mix *= 0xFF51AFD7ED558CCDull;
        mix ^= mix >> 33;
        out[i] = (uint8_t)(mix >> 24);
    }
}

/* Sixteen bytes for AT_RANDOM: a C runtime's stack-protector canary, and what
 * it hides its saved pointers with. From the pool getrandom reads (M-223): the
 * timestamp mix alone could be guessed by a program that knew roughly when
 * another had started. An exec does not wait for the pool to be ready - a
 * program that never starts is worse - so the mix is folded in. */
void hw_seed_at_random(uint8_t out[16]) {
    uint8_t mix[16];
    uint32_t i;

    vibeos_random_read(out, 16u);
    hw_tsc_mix(mix);
    for (i = 0; i < 16u; i++) {
        out[i] ^= mix[i];
    }
}

/* Build a process: private address space, the ELF image loaded into it, and a
 * user stack mapped just below VIBEOS_HW_USER_STACK_TOP. */

/* Map `pages` fresh zeroed user pages at `va` in an address space. */
int hw_map_user_pages(vibeos_hw_aspace_t *as, uint64_t va, uint64_t pages) {
    uint64_t i;
    for (i = 0; i < pages; i++) {
        void *page = hw_alloc_page();
        if (!page || hw_map_page(as, va + i * 4096ull, (uint64_t)(uintptr_t)page,
                                 PTE_PRESENT | PTE_WRITE | PTE_USER | PTE_NX) != 0) {
            /* The same two leaks mmap had, in the function brk grows through.
             * A frame allocated and not mapped had no owner to release it, and
             * a partial mapping was left for a caller just told the whole
             * operation failed. */
            uint64_t j;
            vibeos_vmspace_t v = hw_vm(as);

            if (page) {
                hw_page_put((uint64_t)(uintptr_t)page);
            }
            for (j = 0; j < i; j++) {
                (void)vibeos_vmspace_unmap(&v, va + j * 4096ull);
            }
            hw_tlbq_drain();
            return -1;
        }
        hw_page_put((uint64_t)(uintptr_t)page);   /* D9: the mapping owns it now */
    }
    return 0;
}
/* ---- pipes and the console, as the task code sees them ---------------------
 * The task table, the scheduler and the context switch moved to task_switch.c
 * (2026-09-28). */


static hw_lock_t g_pipe_lock;

/* The pipe module serialises itself with this lock (vibeos_pipe_set_lock, registered
 * at boot). It is the architecture's because a spin lock that masks interrupts is. */
static void hw_pipe_lock(void) {
    hw_spin_lock_named(&g_pipe_lock, "vibeos_pipe");
}

static void hw_pipe_unlock(void) {
    hw_spin_unlock(&g_pipe_lock);
}

/* A pipe's ring is pages (docs/abi/ L7: 64 KiB, as Linux's). */
static void *hw_pipe_page(void) {
    return hw_alloc_page();
}

static void hw_pipe_page_free(void *page) {
    hw_free_page_why(page, "pipe ring");
}

/* Open file descriptions (docs/abi/ A3) lock themselves with their own lock:
 * a release that runs a pipe end's give-back takes the pipes' lock, so sharing
 * one would deadlock on the first close of a pipe. */
static hw_lock_t g_file_lock;

static void hw_file_lock(void) {
    hw_spin_lock_named(&g_file_lock, "vibeos_file");
}

static void hw_file_unlock(void) {
    hw_spin_unlock(&g_file_lock);
}

/* The file-lock table (docs/abi/ L1 step 6), with a lock of its own: it is
 * reached from a description's release, which runs outside the lock above. */
static hw_lock_t g_flk_lock;
#include "vibeos/filelock.h"
#include "vibeos/tty.h"


static void hw_flk_lock(void) {
    hw_spin_lock_named(&g_flk_lock, "vibeos_flk");
}

static void hw_flk_unlock(void) {
    hw_spin_unlock(&g_flk_lock);
}

/* A descriptor table grows a page at a time. */
static void *hw_fdtable_page(void) {
    return hw_alloc_page();
}

/* The process timers' own lock (docs/abi/ L2 step 3): they are armed from every
 * core's syscalls and counted down by every core's tick, so the table locks
 * itself - with interrupts off, since the tick is an interrupt. Its own lock,
 * not the scheduler's: firing a timer takes that one. */
static hw_lock_t g_ptimer_lock;

static void hw_ptimer_lock(void) {
    hw_spin_lock_named(&g_ptimer_lock, "vibeos_ptimer");
}

static void hw_ptimer_unlock(void) {
    hw_spin_unlock(&g_ptimer_lock);
}

static hw_lock_t g_sigq_lock;

static void hw_sigq_lock(void) {
    hw_spin_lock_named(&g_sigq_lock, "vibeos_sigq");
}

static void hw_sigq_unlock(void) {
    hw_spin_unlock(&g_sigq_lock);
}

static void hw_fdtable_page_free(void *p) {
    hw_free_page_why(p, "fdtable page");
}

/* The random pool's own lock (docs/abi/ L2 step 6): read from every core's
 * syscalls and mixed into from every core's tick, so with interrupts off. A
 * leaf: nothing is called while it is held but ChaCha20. */
static hw_lock_t g_random_lock;
static volatile int g_random_live;
static uint64_t g_random_acc[VIBEOS_HW_MAX_CPUS];
static uint32_t g_random_ticks[VIBEOS_HW_MAX_CPUS];

static void hw_random_lock(void) {
    hw_spin_lock_named(&g_random_lock, "vibeos_random");
}

static void hw_random_unlock(void) {
    hw_spin_unlock(&g_random_lock);
}

/* Every core's timer interrupt: the timestamp it arrived at, folded into this
 * core's own word, and every sixteenth tick the word into the pool. A quarter
 * of a bit believed per tick: a periodic timer arrives nearly on time, and only
 * the last bits of when are unknown. A whole bit was believed, which a regular
 * clock does not give (M-223). Four cores make the pool ready in under three
 * seconds, one in ten. Only this core touches its word, from its own
 * interrupt, so the word needs no lock. */
void hw_random_tick(void) {
    uint32_t c = hw_this_cpu()->index, lo, hi;

    if (!g_random_live || c >= VIBEOS_HW_MAX_CPUS) {
        return;
    }
    __asm__ __volatile__("rdtsc" : "=a"(lo), "=d"(hi));
    g_random_acc[c] = ((g_random_acc[c] << 7) | (g_random_acc[c] >> 57)) ^ (((uint64_t)hi << 32) | lo);
    if (++g_random_ticks[c] % 16u == 0u) {
        uint64_t v = g_random_acc[c];
        vibeos_random_add(&v, (uint32_t)sizeof(v), 4u);
    }
}

/* RDRAND, when the processor has it, is believed in full: 256 bits at once.
 * QEMU's default TCG processor does not, so under the gate the pool is made
 * ready by the ticks alone - and the line says which, because a source whose
 * quality is not stated is one somebody will later assume is good. */
static void hw_random_init(void) {
    uint32_t eax, ebx, ecx, edx, i;
    uint64_t seed[4] = {0, 0, 0, 0};
    uint8_t mix[16];
    int from_rdrand = 0;

    vibeos_random_set_lock(hw_random_lock, hw_random_unlock);
    vibeos_random_reset();
    __asm__ __volatile__("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : "a"(1u), "c"(0u));
    if (ecx & (1u << 30)) {
        from_rdrand = 1;
        for (i = 0; i < 4u && from_rdrand; i++) {
            uint64_t v = 0, ok = 0;
            int tries;
            for (tries = 0; tries < 10 && !ok; tries++) {
                __asm__ __volatile__("xorl %%edx, %%edx; rdrand %%rax; setc %%dl" : "=a"(v), "=d"(ok));
            }
            from_rdrand = ok != 0u;   /* a failing RDRAND is not a source */
            seed[i] = v;
        }
    }
    hw_tsc_mix(mix);
    vibeos_random_add(mix, (uint32_t)sizeof(mix), 0);
    if (from_rdrand) {
        vibeos_random_add(seed, (uint32_t)sizeof(seed), 256u);
    }
    g_random_live = 1;
    vibeos_x86_64_serial_lock();
    vibeos_x86_64_serial_puts(from_rdrand ? "[RNG] seeded from rdrand\n"
                                          : "[RNG] no rdrand: ready once the timer ticks have been mixed in\n");
    vibeos_x86_64_serial_unlock();
}

void hw_pipe_init(void) {
    vibeos_pipe_set_lock(hw_pipe_lock, hw_pipe_unlock);
    vibeos_pipe_set_pages(hw_pipe_page, hw_pipe_page_free);
    vibeos_pipe_reset();
    vibeos_file_set_lock(hw_file_lock, hw_file_unlock);
    vibeos_file_set_charge(vibeos_files_charge);
    vibeos_file_reset();
    vibeos_flk_set_lock(hw_flk_lock, hw_flk_unlock);
    vibeos_flk_reset();
    vibeos_ptimer_set_lock(hw_ptimer_lock, hw_ptimer_unlock);
    vibeos_ptimer_reset();
    vibeos_sigq_set_lock(hw_sigq_lock, hw_sigq_unlock);
    vibeos_sigq_reset();
    hw_random_init();
    vibeos_tty_reset();
    vibeos_fdtable_set_pages(hw_fdtable_page, hw_fdtable_page_free);
}

/* The mount table's own lock (vibeos_fs_set_lock). Its own, not the pipes' or the
 * scheduler's: resolving a path must not wait on either, and nothing is called
 * while it is held. Registered before the first attach, which is the storage
 * bring-up; a call before this counts as mount_unlocked. */
static hw_lock_t g_mount_lock;

static void hw_mount_lock(void) {
    hw_spin_lock_named(&g_mount_lock, "vibeos_mounts");
}

static void hw_mount_unlock(void) {
    hw_spin_unlock(&g_mount_lock);
}

void hw_mount_table_init(void) {
    vibeos_fs_set_lock(hw_mount_lock, hw_mount_unlock);
}

/* hw_task_t now lives in arch_hw_internal.h, so the files lifted out
 * of here can see it. */

/* Wake every task blocked in read() on stdin (called from the keyboard IRQ). */
/* The console as the syscall layer sees it: a byte in, a byte echoed. The Linux ABI
 * layer used to name the keyboard and the framebuffer directly, which was invisible
 * inside one 12,000-line file and became a dependency of its own the moment the
 * handlers moved out (check-blast-radius counted an "input device" edit in fs.c).
 * What a read() from the console needs is these two, and which device supplies
 * them is the architecture layer's business. */
extern void vibeos_x86_64_fb_putc(char c);

int hw_console_getc(void) {
    return vibeos_input_getc();
}

void hw_console_echo(char c) {
    vibeos_x86_64_fb_putc(c);
}

/* ---- the syscall entry, into the Linux ABI layer (kernel/abi/linux) ---------
 *
 * The syscall handlers moved to kernel/abi/linux (C4 stage 3); the page-table
 * primitives and the copy-on-write fault to mm_bridge.c and the crash dumper to
 * diagnostics.c (2026-09-28/29). What is left here is the one call the
 * trampoline makes. */

/* Entry point for the `syscall` trampoline (isr.S): pull the Linux ABI
 * arguments out of the trapframe and store the result back into rax. */
void vibeos_x86_64_syscall_dispatch(vibeos_x86_64_isr_frame_t *frame) {
    /* Timed here rather than inside vibeos_x86_64_linux_syscall, because what
     * the refactor will change is the *dispatch* - the classify/marshal step an
     * ABI translator adds - and measuring only the handler would miss it. */
    uint64_t t0 = hw_tsc();
    long result = vibeos_x86_64_syscall_any(frame);
    hw_perf_add(&g_perf_syscall, t0);
    /* rt_sigreturn has already rewritten the whole frame, including rax, to
     * the state the handler interrupted. Overwriting it with a return value
     * would discard exactly what the call exists to restore. */
    if (frame->rip != 0u && (uint64_t)result != frame->rax) {
        frame->rax = (uint64_t)result;
    }
    /* A signal raised while this process was in the kernel is delivered here,
     * on the way out, where its own stack is available and the register state
     * to save is the one sitting in the trapframe. */
    (void)linux_signal_deliver((struct ks_regs *)frame);
    /* A stop taken on the way out is held here (hw_task_hold_while_stopped),
     * and what came while it was stopped is taken after it - another stop
     * among it. */
    while (hw_task_hold_while_stopped()) {
        (void)linux_signal_deliver((struct ks_regs *)frame);
    }
    hw_this_cpu()->syscall_rip = frame->rip;
}

/* Bring the scheduler up: spawn the initial user tasks, adopt the kernel as a
 * task, and let the timer preempt from here on. */
/* Entry point invoked from entry.s before vibeos_kmain. */
/* The storage and I/O bring-ups used to be here - about twelve hundred
 * lines of them, all added in the last few days while this file was
 * supposed to be shrinking. They are in io_bringup.c now.
 *
 * The seam turned out to be eight names in and seven out, which is a
 * remarkably clean cut for a monolith; it is clean because the code is
 * new, and new code has not yet grown the incidental couplings that make
 * the older sections hard to separate. That is the argument for cutting
 * recent additions early rather than letting them settle.
 */

/* Boot stages, in one format, on the serial line and in the kernel log.
 *
 * Every stage of the boot says its own name as it completes. This is not
 * decoration: the boundary between "the kernel is up" and "userland is
 * running" was nowhere in the output, and its absence cost a full session -
 * every userland hang was reported against the last bootloader marker anyone
 * had seen, so a firmware bug was hunted that did not exist.
 *
 * The names are asserted, in order, by the boot gate. A stage that disappears
 * or moves fails the boot rather than quietly changing what the log means. */
static void hw_boot_stage(const char *name) {
    vibeos_x86_64_serial_lock();
    vibeos_x86_64_serial_puts("[BOOT] STAGE ");
    vibeos_x86_64_serial_puts(name);
    vibeos_x86_64_serial_puts("\n");
    vibeos_x86_64_serial_unlock();
    /* The ring only exists from the "log" stage onwards; before that the
     * serial line is the only record there is, which is why both are used. */
    if (vibeos_klog_ready()) {
        hw_log(VIBEOS_LOG_INFO, 200u, 0, 0, name);
    }
}

/* ---- devices (C7) ----------------------------------------------------------
 *
 * The drivers' descriptors, collected by kernel.ld from every object that used
 * VIBEOS_DEVICE(). Nothing here names a driver: a new one is a file and its
 * line in the build. */
extern const vibeos_device_t *const __start_vibeos_devices[];
extern const vibeos_device_t *const __stop_vibeos_devices[];

static hw_lock_t g_device_lock;

static void hw_device_lock(void) {
    hw_spin_lock_named(&g_device_lock, "vibeos_device");
}

static void hw_device_unlock(void) {
    hw_spin_unlock(&g_device_lock);
}

/* The filesystem drivers, the same way (VIBEOS_FS_DRIVER). Registered once, at
 * boot, before any volume is mounted or scanned - single-threaded, so the
 * storage table needs no lock for as long as this is its only writer. */
extern const vibeos_fs_driver_t *const __start_vibeos_fs_drivers[];
extern const vibeos_fs_driver_t *const __stop_vibeos_fs_drivers[];

static void hw_fs_drivers(void) {
    const vibeos_fs_driver_t *const *d;

    for (d = __start_vibeos_fs_drivers; d < __stop_vibeos_fs_drivers; d++) {
        if (vibeos_storage_register(*d) != 0) {
            hw_panic("filesystem driver refused: incomplete, or too many");
        }
    }
}

/* Locks for drivers (C7): the storage is the driver's, the operations are
 * these, registered once for all of them. hw spinlocks mask interrupts, which
 * a driver's lock has to - a display's repaint runs from the timer - and they
 * name their holder when a wait is too long, which is why the lock carries a
 * name. Before this, each driver that wanted a lock had it
 * registered here by name, which put the driver back in this file. */
_Static_assert(sizeof(hw_lock_t) <= sizeof(((vibeos_dev_lock_t *)0)->opaque),
               "a driver's lock storage must hold an hw_lock_t");

static int hw_dev_lock(vibeos_dev_lock_t *l) {
    hw_lock_t *h = (hw_lock_t *)(void *)l->opaque;

    /* The one wait that cannot end: this CPU holds it already. owner_cpu is
     * written only by the holder, after taking the lock, and cleared before it
     * lets go, so only the holder can find its own number there - except in a
     * lock nobody has taken yet, which is zeroed storage and so says "cpu 0".
     * owner_fn is written after owner_cpu and cleared before it, and starts
     * null, so a non-null one means the owner_cpu beside it is a holder's. */
    if (h->locked && h->owner_fn && h->owner_cpu == (int)hw_cpu_slot()) {
        return -1;
    }
    hw_spin_lock_named(h, l->name ? l->name : "driver");
    return 0;
}

static void hw_dev_unlock(vibeos_dev_lock_t *l) {
    hw_spin_unlock((hw_lock_t *)(void *)l->opaque);
}

static void hw_device_table(void) {
    uint32_t n = (uint32_t)(__stop_vibeos_devices - __start_vibeos_devices);

    vibeos_device_set_lock(hw_device_lock, hw_device_unlock);
    vibeos_device_set_lock_ops(hw_dev_lock, hw_dev_unlock);
    if (vibeos_device_set_table(__start_vibeos_devices, n) != 0) {
        hw_panic("device table refused: too many drivers, or an empty entry");
    }
    vibeos_x86_64_serial_lock();
    vibeos_x86_64_serial_puts("[DEV] registered=0x");
    vibeos_x86_64_serial_print_hex((uint64_t)n);
    vibeos_x86_64_serial_puts("\n");
    vibeos_x86_64_serial_unlock();
}

/* ---- what the FAT driver takes from this machine (vibeos/fat.h) ------------------
 *
 * The driver is portable since docs/abi/ L1 step 4; these three were written
 * inside it while it lived here. The lock does not mask interrupts, because a
 * two-megabyte read under one that did was indistinguishable from a hang
 * (CLAUDE.md). It is waited for as a mount's is, and its holder is known to the
 * scheduler in the same way: until M-241 it was a spin of its own, which a
 * holder taken off its core could leave with nobody to end it (M-146). */
static volatile uint32_t g_fat_lock;

static void hw_fat_lock(void) {
    hw_vfs_mount_lock(&g_fat_lock);
}

static void hw_fat_unlock(void) {
    hw_vfs_mount_unlock(&g_fat_lock);
}

/* A mount's lock, for the drivers that ask the VFS to serialise them
 * (vibeos_fs_ops_t.serialize): the same spin, on the mount's own word, so two
 * volumes are entered at once. */
/* Who holds a mount's lock (M-146). A boot wedged with a core spinning here and
 * nobody visibly holding it, and the lock could not say who had it: a holder
 * that blocked in a driver, or ended, inside a filesystem operation looks
 * exactly like that. Each lock word remembers its holder's task slot, core and
 * the tick it was taken at, and a waiter past a second says so, once, in one
 * line. A few slots, by the word's address; one beyond them goes unnamed and
 * is counted. */
/* One for every mount the table can hold: sixteen left the seventeenth
 * mount's lock unnamed and so unguarded by the scheduler (M-167). */
/* And two words to a mount since #195: its driver's and its names'. */
/* And the FAT driver's own, and the one mounting takes. */
#define HW_MNT_HOLDERS (2u * VIBEOS_FS_MOUNTS_MAX + 2u)
typedef struct {
    volatile uint32_t *word;
    int32_t slot;
    uint32_t cpu;
    uint64_t since;
} hw_mnt_holder_t;
static hw_mnt_holder_t g_mnt_holders[HW_MNT_HOLDERS];   /* quota: none - one per mount's lock, a diagnostic */
static uint64_t g_mnt_holders_full;

static hw_mnt_holder_t *hw_mnt_holder(volatile uint32_t *word, int take) {
    uint32_t i;

    for (i = 0; i < HW_MNT_HOLDERS; i++) {
        if (g_mnt_holders[i].word == word) {
            return &g_mnt_holders[i];
        }
    }
    if (!take) {
        return 0;
    }
    for (i = 0; i < HW_MNT_HOLDERS; i++) {
        volatile uint32_t *none = 0;

        if (__atomic_compare_exchange_n(&g_mnt_holders[i].word, &none, word, 0, __ATOMIC_ACQ_REL,
                                        __ATOMIC_ACQUIRE)) {
            return &g_mnt_holders[i];
        }
    }
    __atomic_add_fetch(&g_mnt_holders_full, 1u, __ATOMIC_RELAXED);
    return 0;
}

/* A waiter's patience, in TSC cycles: about a second on any machine this runs
 * on. Not in timer ticks - the first version waited for ticks, and a holder
 * with interrupts off stops the tick, so the line never came in exactly the
 * case it is for (found by holding the lock on purpose: the boot went silent
 * with nothing printed). */
#define HW_MNT_WAIT_TSC g_tsc_hz

void hw_vfs_mount_lock(volatile uint32_t *word) {
    uint64_t start = hw_tsc();
    int said = 0, waited = 0;
    hw_mnt_holder_t *h;

    /* Taken and named in one step with interrupts off, and waited for with
     * them as they were. The holder was named a few instructions after the
     * lock was taken, so a tick between the two found a holder the scheduler
     * did not know of, and could take its core from it (M-167). */
    for (;;) {
        uint64_t flags = vibeos_x86_64_irq_save();

        if (hw_lock_try(word, start)) {
            if ((h = hw_mnt_holder(word, 1)) != 0) {
                h->slot = hw_current_task();
                h->cpu = vibeos_x86_64_cpu_id();
                h->since = g_timer_ticks;
            }
            vibeos_x86_64_irq_restore(flags);
            if (waited) {
                vibeos_lat_add(VIBEOS_LAT_WAIT_MOUNT, hw_ns_since(start));
            }
            return;
        }
        vibeos_x86_64_irq_restore(flags);
        waited = 1;
        hw_lock_wait(word, start);
        if (!said && hw_tsc() - start > HW_MNT_WAIT_TSC) {
            const hw_mnt_holder_t *o = hw_mnt_holder(word, 0);
            int32_t slot = o ? o->slot : -1;

            said = 1;
            vibeos_x86_64_serial_lock();
            vibeos_x86_64_serial_puts("[VFS] MOUNT_LOCK_WAIT cpu=0x");
            vibeos_x86_64_serial_print_hex((uint64_t)vibeos_x86_64_cpu_id());
            vibeos_x86_64_serial_puts(" holder_slot=0x");
            vibeos_x86_64_serial_print_hex((uint64_t)(int64_t)slot);
            vibeos_x86_64_serial_puts(" holder_pid=0x");
            vibeos_x86_64_serial_print_hex(slot >= 0 ? hw_task_pid_of(&g_tasks[slot]) : 0u);
            vibeos_x86_64_serial_puts(" holder_state=");
            vibeos_x86_64_serial_puts(slot >= 0 ? vibeos_task_state_name(vibeos_task_state((uint32_t)slot))
                                                : "unknown");
            vibeos_x86_64_serial_puts(" holder_cpu=0x");
            vibeos_x86_64_serial_print_hex(o ? o->cpu : 0u);
            vibeos_x86_64_serial_puts(" held_ticks=0x");
            vibeos_x86_64_serial_print_hex(o ? g_timer_ticks - o->since : 0u);
            vibeos_x86_64_serial_puts("\n");
            vibeos_x86_64_serial_unlock();
        }
    }
}

void hw_vfs_mount_unlock(volatile uint32_t *word) {
    hw_mnt_holder_t *h = hw_mnt_holder(word, 0);
    uint64_t flags = vibeos_x86_64_irq_save();   /* unnamed and released in one step (M-167) */

    if (h) {
        h->slot = -1;
    }
    hw_lock_give(word);
    vibeos_x86_64_irq_restore(flags);
}

/* Whether a task holds a mount's lock, for the scheduler: it does not take the
 * core from one that does (M-146). The lock spins with interrupts as they are,
 * so its holder can be preempted - at a slice's end, or asleep in a driver's
 * wait since WO-116 - and a waiter inside a system call spins with interrupts
 * off, so a waiter on the holder's own core never gives it back: the wedge of
 * 2026-11-30, `holder_state=ready holder_cpu=0` beside a waiter on core 0. */
int hw_task_holds_mount_lock(int slot) {
    uint32_t i;

    if (g_tasks[slot].disk_locks != 0u) {
        return 1;   /* a block cache's: hw_disk_lock */
    }
    for (i = 0; i < HW_MNT_HOLDERS; i++) {
        if (g_mnt_holders[i].word != 0 && g_mnt_holders[i].slot == slot) {
            return 1;
        }
    }
    return 0;
}

/* One line per mounted volume, bracketed: six console calls are six critical
 * sections otherwise. */
/* Where the boot volume starts on its disk: the first FAT mounted, which is
 * the boot mount below. Sector 0 on a bare ESP, its partition's first sector
 * on a partitioned disk - and then the storage scan finds the same volume
 * again, which must not become a second mount of it (io_bringup.c). */
uint64_t g_boot_fat_lba = ~0ull;

static void hw_fat_mounted(int is_fat32, uint32_t part_lba, uint32_t data_lba) {
    if (g_boot_fat_lba == ~0ull) {
        g_boot_fat_lba = part_lba;
    }
    vibeos_x86_64_serial_lock();
    vibeos_x86_64_serial_puts("[FAT] mounted ");
    vibeos_x86_64_serial_puts(is_fat32 ? "FAT32" : "FAT16");
    vibeos_x86_64_serial_puts(" part_lba=0x");
    vibeos_x86_64_serial_print_hex(part_lba);
    vibeos_x86_64_serial_puts(" data_lba=0x");
    vibeos_x86_64_serial_print_hex(data_lba);
    vibeos_x86_64_serial_puts("\n");
    vibeos_x86_64_serial_unlock();
}

/* Which of an installed disk's systems the loader started (hierarchy F4 step 3):
 * 0 or 1, or -1 on a disk with one. A copy, because the loader's memory is given
 * back once userland starts. */
int g_boot_slot = -1;

void vibeos_x86_64_hw_early_init(const vibeos_boot_info_t *boot_info) {
    if (boot_info && (boot_info->flags & (VIBEOS_BOOT_FLAG_SLOT_A | VIBEOS_BOOT_FLAG_SLOT_B)) != 0u) {
        g_boot_slot = (boot_info->flags & VIBEOS_BOOT_FLAG_SLOT_B) != 0u;
    }
    /* The Linux syscall registry, before anything that could make a syscall. It
     * refuses a number claimed twice and an operation with no handler, so a
     * malformed table stops the boot with the reason instead of answering some
     * call wrongly for the life of the machine. */
    hw_pipe_init();
    hw_mount_table_init();
    vibeos_linux_abi_init();
    /* And every other personality the kernel was built with (W8 step 1): NT's
     * registry by the same rules, and its hooks into the architecture. */
    hw_personalities_init();

    /* SSE on, explicitly, on this core too.
     *
     * ap_boot.S sets OSFXSR and OSXMMEXCPT for every application processor and
     * nothing ever set them for the boot processor - which has worked only
     * because UEFI leaves them on, EDK2 using SSE itself. This kernel compiles
     * thousands of XMM instructions and now runs fxsave on every context
     * switch, and fxsave without OSFXSR is #UD. Inheriting that from firmware
     * is not a decision, it is a coincidence that has held. */
    {
        uint64_t cr4;
        __asm__ __volatile__("movq %%cr4, %0" : "=r"(cr4));
        cr4 |= 0x600ull;                 /* OSFXSR | OSXMMEXCPT */
        __asm__ __volatile__("movq %0, %%cr4" :: "r"(cr4));
    }
    hw_cr0_setup();
    hw_cr4_harden();
    hw_fpu_enable(1);
    vibeos_x86_64_serial_puts("[HW] early init: loading GDT\n");
    hw_load_gdt(0);
    vibeos_x86_64_serial_puts("[HW] GDT loaded (CS=0x08 DS=0x10)\n");
    hw_boot_stage("gdt");

    hw_load_idt();
    vibeos_x86_64_serial_puts("[HW] IDT loaded (256 gates, 48 vectors wired: 32 exceptions + 16 IRQs)\n");
    hw_boot_stage("idt");

    (void)vibeos_trap_state_init(&g_arch_trap_state);
    g_arch_trap_ready = 1;
    vibeos_x86_64_serial_puts("[HW] trap model armed (routing faults via vibeos_trap_dispatch_ex)\n");
    hw_boot_stage("traps");

    hw_enable_paging();

    vibeos_x86_64_serial_puts("[HW] self-test: raising int3\n");
    __asm__ __volatile__("int3");
    vibeos_x86_64_serial_puts("[HW] resumed after int3 (trap routed through model)\n");
    hw_boot_stage("trap_selftest");

    hw_enable_syscall();
    hw_boot_stage("syscall");

    hw_enable_timer_irq();
    hw_boot_stage("timer");
    hw_rtc_bringup();   /* before any filesystem stamps a time on anything */

    /* Move off the legacy PIC/PIT onto the local + IO APIC pair (per-CPU timer,
     * IO-APIC interrupt routing) now that basic IRQ delivery is proven. */
    hw_device_table();
    hw_fs_drivers();
    hw_apic_bringup(boot_info);
    hw_boot_stage("apic_smp");

    /* From here the system is scheduled: the kernel itself becomes a task and
     * user tasks are preempted alongside it. */
    /* The task table's state machine, before anything can claim a slot. */
    (void)vibeos_task_table_init((uint32_t)VIBEOS_HW_MAX_TASKS);
    vibeos_task_view_set_source(hw_task_slots, hw_task_describe);
    (void)vibeos_runq_init(&g_runq, (uint32_t)VIBEOS_HW_MAX_TASKS,
                           (uint32_t)VIBEOS_HW_MAX_CPUS, hw_task_may_run_on, 0);
    /* The policy that chooses among the runnable - classes, nice-weighted
     * fairness, affinity. It was never initialised, from the day it was
     * written (2026-09-02) to L2 step 4: every admission into a table of zero
     * slots was refused and ignored, and the picker fell back to round robin
     * on every tick. Found because setpriority changed nothing. */
    if (vibeos_sched_policy_init((uint32_t)VIBEOS_HW_MAX_TASKS) != 0) {
        hw_panic("scheduler policy refused the task table's size");
    }
    hw_pmm_bringup(boot_info);
    hw_boot_stage("physical_memory");

    /* Display console: render text into the firmware framebuffer, if any. */
    if (boot_info && boot_info->framebuffer_base != 0u) {
        /* The graphical shell needs a screen-sized back buffer. Taken from the
         * page allocator, since a static one would put several megabytes of
         * .bss into every kernel image including the ones that never see a
         * framebuffer. */
        uint64_t px = (uint64_t)boot_info->framebuffer_width *
                      boot_info->framebuffer_height;
        uint64_t pages = (px * 4ull + 4095ull) / 4096ull;
        /* From the frame layer, not from the bump allocator underneath it.
         *
         * This line is why the first attempt at wiring the layer in broke the
         * dynamic loader. hw_pmm_bringup hands the whole region over to the
         * frame layer and reserves the prefix already consumed; this call ran
         * *afterwards* and took several megabytes straight from the bump
         * allocator, which the frame table still described as free. The layer
         * then handed the same frames to a process, and the desktop rendered
         * over its memory.
         *
         * There was no poison hit and no free-while-mapped report, because
         * nothing was freed early - the frames were simply given out twice.
         * That is the failure mode of having two allocators, and it is why the
         * bump allocator is closed below rather than left available. */
        /* One page more than the desktop needs, filled with a pattern nothing
         * else writes, and checked at the end of the boot.
         *
         * The open defect is that a process's argv reads as two white pixels -
         * COL_TITLETXT, twice - with every memory counter at zero. Zero is
         * correct for all of them: nothing was freed early and nothing was
         * double-allocated, so no detector in the memory manager can see this.
         * The remaining explanations are that the desktop writes somewhere it
         * was not given, or that something else writes into what it was.
         *
         * A canary distinguishes those two, which four sessions of reading did
         * not. If it is damaged, the desktop overran its buffer; if it is
         * intact while argv still reads white, the desktop is writing to an
         * address it computed rather than past the end of one it owns - and
         * those need completely different fixes. */
        /* Not zeroed (#164): the GUI paints the whole surface and writes the
         * canary over the whole extra page before the buffer is published. */
        void *back = hw_alloc_pages_contig_unzeroed((uint32_t)pages + 1u);

        /* Handed to the display's probe (C7). The extra page holds the GUI's
         * canary, which it writes itself directly after the pixels. The
         * identity-map limit is this file's to check: the GUI writes through
         * the pointer it is given and cannot know what is mapped. */
        if (back && ((uint64_t)(uintptr_t)back + (pages + 1ull) * 4096ull) <=
                        VIBEOS_HW_IDENTITY_LIMIT) {
            g_gui_back = back;
            g_gui_back_bytes = (pages + 1ull) * 4096ull;
            g_gui_back_base = (uint64_t)(uintptr_t)back;
            g_gui_back_end = g_gui_back_base + pages * 4096ull;
        }

        /* Where the back buffer actually landed, against the window a Linux
         * program is identity-mapped into.
         *
         * The comment above says the frames were once given out twice and
         * blames the bump allocator, which was closed. This line exists to
         * check the successor of that claim: the frame layer is initialised
         * over the whole PMM region and reserves exactly two things - the
         * prefix the bump allocator already consumed, and everything above the
         * identity limit. The low user window is reserved in the *PMM* and the
         * frame layer is never told, so a first-fit run can land in it.
         *
         * One call, because a line assembled from a dozen is a dozen critical
         * sections and this one has to be read as one fact. */
        {
            uint64_t lo = (uint64_t)(uintptr_t)back;
            uint64_t hi = lo + pages * 4096ull;
            int overlaps = back && lo < VIBEOS_HW_LOW_USER_LIMIT &&
                           hi > VIBEOS_HW_LOW_USER_BASE;
            vibeos_x86_64_serial_lock();
            vibeos_x86_64_serial_puts("[GUI] backbuf=0x");
            vibeos_x86_64_serial_print_hex(lo);
            vibeos_x86_64_serial_puts("..0x");
            vibeos_x86_64_serial_print_hex(hi);
            vibeos_x86_64_serial_puts(" pages=0x");
            vibeos_x86_64_serial_print_hex(pages);
            vibeos_x86_64_serial_puts(" lowuser=0x");
            vibeos_x86_64_serial_print_hex(VIBEOS_HW_LOW_USER_BASE);
            vibeos_x86_64_serial_puts("..0x");
            vibeos_x86_64_serial_print_hex(VIBEOS_HW_LOW_USER_LIMIT);
            vibeos_x86_64_serial_puts(" pmm_base=0x");
            vibeos_x86_64_serial_print_hex((uint64_t)g_hw_pmm.base);
            vibeos_x86_64_serial_puts(" pmm_prefix=0x");
            vibeos_x86_64_serial_print_hex((uint64_t)g_hw_pmm.offset_bytes);
            vibeos_x86_64_serial_puts(" SHADOWS_USER=0x");
            vibeos_x86_64_serial_print_hex((uint64_t)overlaps);
            /* And the front buffer, which is firmware-provided and was never
             * checked against the region the allocator hands out of. If a GOP
             * framebuffer sits inside RAM the frame layer manages, every blit
             * writes over somebody's frames - which would produce exactly white
             * pixels in a process's memory with every allocator counter at
             * zero, because nothing was allocated twice or freed early. */
            vibeos_x86_64_serial_puts(" fb=0x");
            vibeos_x86_64_serial_print_hex(boot_info->framebuffer_base);
            vibeos_x86_64_serial_puts("..0x");
            vibeos_x86_64_serial_print_hex(boot_info->framebuffer_base +
                                           px * 4ull);
            vibeos_x86_64_serial_puts(" pmm_end=0x");
            vibeos_x86_64_serial_print_hex((uint64_t)g_hw_pmm.base +
                                           (uint64_t)g_hw_pmm.size_bytes);
            vibeos_x86_64_serial_puts(" FB_IN_RAM=0x");
            vibeos_x86_64_serial_print_hex(
                (uint64_t)(boot_info->framebuffer_base <
                               (uint64_t)g_hw_pmm.base +
                               (uint64_t)g_hw_pmm.size_bytes &&
                           boot_info->framebuffer_base + px * 4ull >
                               (uint64_t)g_hw_pmm.base));
            vibeos_x86_64_serial_puts("\n");
            vibeos_x86_64_serial_unlock();
        }

    }

    hw_klog_init();
    hw_crash_init();
    hw_log(VIBEOS_LOG_INFO, 0, 0, 0, "kernel log ready");
    hw_boot_stage("log");

    /* Every registered device, once the screen's size is known (a pointer
     * clamps to it) and the kernel log exists (the disk drivers log). The mouse
     * used to be initialised by name inside the framebuffer setup above and the
     * disks just below; their probes keep the same conditions. */
    {
        vibeos_dev_env_t env = { 0 };
        if (boot_info && boot_info->framebuffer_base != 0u) {
            env.fb_base = boot_info->framebuffer_base;
            env.fb_width = boot_info->framebuffer_width;
            env.fb_height = boot_info->framebuffer_height;
            env.fb_back = g_gui_back;
            env.fb_back_bytes = g_gui_back_bytes;
        }
        (void)vibeos_device_probe_all(&env);
    }

    /* The text console, only on a framebuffer no display took. It used to be
     * decided before the display existed, and its "else" said "no
     * framebuffer; console is serial-only" on every boot that had a desktop -
     * the one line about the screen, wrong whenever there was one. Three
     * cases, three lines. */
    if (vibeos_display_present()) {
        vibeos_x86_64_serial_puts("[GUI] desktop up: 0x");
        vibeos_x86_64_serial_print_hex(boot_info->framebuffer_width);
        vibeos_x86_64_serial_puts("x0x");
        vibeos_x86_64_serial_print_hex(boot_info->framebuffer_height);
        vibeos_x86_64_serial_puts("\n");
    } else if (boot_info && boot_info->framebuffer_base != 0u &&
               vibeos_x86_64_fb_init(boot_info->framebuffer_base,
                                     boot_info->framebuffer_width,
                                     boot_info->framebuffer_height) == 0) {
        vibeos_x86_64_serial_puts("[FB] framebuffer console ready: 0x");
        vibeos_x86_64_serial_print_hex(boot_info->framebuffer_width);
        vibeos_x86_64_serial_puts(" x 0x");
        vibeos_x86_64_serial_print_hex(boot_info->framebuffer_height);
        vibeos_x86_64_serial_puts("\n");
        vibeos_x86_64_fb_puts("Giano OS console\n");
    } else {
        vibeos_x86_64_serial_puts("[FB] no framebuffer; console is serial-only\n");
    }
    /* What the console answers TIOCGWINSZ with. It said 80 by 25 on a 71-column
     * window, and a line editor counts its wrapped rows from that. */
    {
        uint32_t rows = 0, cols = 0;

        if (vibeos_display_size(&rows, &cols) != 0 && vibeos_x86_64_fb_ready()) {
            vibeos_x86_64_fb_size(&rows, &cols);
        }
        if (rows != 0u && cols != 0u) {
            vibeos_tty_size_t size;

            vibeos_tty_get_size(&size);
            size.rows = (uint16_t)rows;
            size.cols = (uint16_t)cols;
            vibeos_tty_set_size(&size);
        }
    }

    /* Real storage: find a disk, mount the FAT filesystem, and load the init
     * program straight from it (EFI/BOOT/INIT.ELF -> INIT.ELF at root).
     *
     * Two drivers, tried in this order, and the order is the whole point:
     * virtio-blk is what QEMU offers and is faster, AHCI is what VirtualBox,
     * VMware and real machines offer. Only virtio existed until now, so the
     * appliances booted and then could not read their own disk - the
     * bootloader hid it, because UEFI does the reading up to ExitBootServices
     * and after that there was simply no device. */
    /* Every disk the device registry found, bound in table order (C7). The
     * drivers used to be initialised and bound here by name - virtio-blk, then
     * AHCI, each with seven of its functions spelled out - so a third disk
     * driver meant editing this function. Which disk is the boot disk is
     * decided by mounting, just below, not by this order; see there for why
     * bind order stopped deciding it. */
    {
        uint32_t i;
        for (i = 0; i < vibeos_device_count(); i++) {
            const vibeos_device_t *d = vibeos_device_at(i);
            const vibeos_block_ops_t *op;
            if (d->cls != VIBEOS_DEV_BLOCK || !vibeos_device_present(i) || !d->ops) {
                continue;
            }
            op = (const vibeos_block_ops_t *)d->ops;
            {
                uint32_t u, n = op->units ? op->units() : 0u;

                /* Every disk the driver found, not only its first (F3
                 * step 4); the boot disk is still chosen by mounting. */
                for (u = 0; u < n; u++) {
                    vibeos_x86_64_blk_bind(d->name, op, u, op->sectors(u));
                }
            }
        }
    }
    {
        uint32_t d;
        vibeos_x86_64_serial_lock();
        vibeos_x86_64_serial_puts("[BLK] disks=0x");
        vibeos_x86_64_serial_print_hex(vibeos_x86_64_blk_adapter_count());
        for (d = 0; d < vibeos_x86_64_blk_adapter_count(); d++) {
            vibeos_x86_64_serial_puts(" disk=");
            vibeos_x86_64_serial_puts(vibeos_x86_64_blk_adapter_name(d));
            vibeos_x86_64_serial_puts(":0x");
            vibeos_x86_64_serial_print_hex(
                (uint64_t)vibeos_x86_64_blk_adapter_device(d));
        }
        vibeos_x86_64_serial_puts("\n");
        vibeos_x86_64_serial_unlock();
    }
    hw_boot_stage("block_device");

    /* Which of the disks is the boot disk, decided by mounting rather than by
     * bind order.
     *
     * The order used to decide, and the comment above says so as a deliberate
     * choice. It was right with one disk. With the ESP on AHCI and I5b's log
     * disk on virtio-blk - which is exactly the AHCI CI configuration, and what
     * every desktop hypervisor offers - adapter 0 is a blank 4 MiB file: the
     * mount read its sector 0, found no signature, and every exec for the rest
     * of the boot returned not-found. The whole boot did one read. Nothing in
     * the block layer had anything to report, correctly - reading the wrong
     * disk succeeds.
     *
     * So each adapter is tried until one carries a mountable volume. The cost
     * is one sector read per rejected disk, once. */
    vibeos_fat_set_lock(hw_fat_lock, hw_fat_unlock);
    vibeos_fs_set_mount_lock(hw_vfs_mount_lock, hw_vfs_mount_unlock);
    vibeos_fat_set_mount_hook(hw_fat_mounted);
    vibeos_fat_set_boot_device(vibeos_x86_64_blk_read, vibeos_x86_64_blk_write,
                               vibeos_x86_64_blk_read_many);
    vibeos_fat_set_boot_write_many(vibeos_x86_64_blk_write_many);
    vibeos_fat_set_boot_flush(vibeos_x86_64_blk_flush);
    {
        uint32_t d, n = vibeos_x86_64_blk_adapter_count();
        for (d = 0; d < n; d++) {
            if (vibeos_x86_64_blk_set_boot(d) != 0) {
                continue;
            }
            /* By name, and not by scanning: the machine boots from the EFI
             * system partition, which UEFI requires to be FAT. A first_lba of
             * zero is that driver's "the boot volume" (C7). */
            const vibeos_fs_driver_t *fat = vibeos_storage_driver("fat");
            if (fat && fat->mount(&g_bootfs, 0, 0ull, 0ull, 0) == 0) {
                g_rootfs = &g_bootfs;   /* the root, until the scan finds the native one */
                g_boot_disk_mounted = 1;
                break;
            }
        }
        vibeos_x86_64_serial_lock();
        vibeos_x86_64_serial_puts("[BLK] boot volume on ");
        vibeos_x86_64_serial_puts(g_boot_disk_mounted
                                  ? vibeos_x86_64_blk_name() : "none");
        vibeos_x86_64_serial_puts(" rejected=0x");
        vibeos_x86_64_serial_print_hex(vibeos_x86_64_blk_boot_rejected());
        vibeos_x86_64_serial_puts(" disks=0x");
        vibeos_x86_64_serial_print_hex((uint64_t)n);
        /* Kept, and moved: the boot disk by name is what several existing
         * checks read. It used to be printed before anything was mounted, so
         * it named whichever driver bound first - which is the very thing that
         * was wrong, announced in the line people read to check it. Bracketed
         * into this critical section rather than three of its own, for the
         * reason the console lock exists. */
        vibeos_x86_64_serial_puts("\n[BLK] disk driver: ");
        vibeos_x86_64_serial_puts(g_boot_disk_mounted
                                  ? vibeos_x86_64_blk_name() : "none");
        vibeos_x86_64_serial_puts("\n");
        /* A boot with no volume carries on - the built-in init and the kernel
         * console still work, and that is worth having on a machine whose disk
         * this kernel cannot read. But it runs none of the machine's programs,
         * and "boot volume on none" alone was read by nobody: the boot gate
         * waited for a self-test that lived on the missing disk and called the
         * idle prompt a wedge. Said as a stage failure, so it is a failure by
         * name. `tried`, not `rejected`: rejected counts the disks passed over
         * on the way to one that mounted, so with none it is one short. */
        if (!g_boot_disk_mounted) {
            vibeos_x86_64_serial_puts("[BLK] BOOT_VOLUME_FAIL: no disk carries a "
                                      "mountable volume tried=0x");
            vibeos_x86_64_serial_print_hex((uint64_t)n);
            vibeos_x86_64_serial_puts("; userland runs from the built-in image only\n");
        }
        vibeos_x86_64_serial_unlock();
    }
    if (g_boot_disk_mounted) {
        hw_volumes_bringup();
        /* After the real volume is mounted, so the scratch device can never be
         * confused with it: it is registered second and named separately. */
        hw_scratch_bringup();
        hw_logsink_bringup();
        hw_fsimages_bringup();
        hw_mount_report();
        hw_swap_bringup();
        /* After the volume is mounted and before anything else uses it. The
         * file it leaves behind is small and is overwritten every boot. */
        if (!vibeos_x86_64_production_root()) {
            hw_write_proof();   /* a self-test's file, not for somebody's ESP (M-214) */
        }
        /* init is a program like the others, so it comes from /usr/bin on the
         * root (E4-024). The ESP's copy is only for a disk with no native
         * root - a bare ESP, or the .iso - where the root *is* the ESP. */
        int from_root = g_rootfs->fs != g_bootfs.fs;
        /* With no native root the init program is the ESP's INIT.ELF, which
         * the bootloader has already read and handed over as the initrd (#124).
         * Reading it again was a FAT walk and 64 KiB for a copy of bytes in
         * memory. hw_sched_bringup takes the initrd when this leaves the disk
         * copy empty; a direct-loader boot, or an initrd that does not look
         * like an ELF below 4 GiB, still reads the disk. */
        int have_initrd = !from_root && boot_info && boot_info->initrd_base != 0 &&
                          boot_info->initrd_size >= 4u &&
                          boot_info->initrd_size <= 0x100000000ull &&
                          boot_info->initrd_base + boot_info->initrd_size <= 0x100000000ull &&
                          *(const uint32_t *)(uintptr_t)boot_info->initrd_base == 0x464C457Fu;
        long n = have_initrd ? 0 : from_root ? vibeos_fs_read_file(g_rootfs, "/usr/lib/giano/init",
                                                  g_disk_init_elf, sizeof(g_disk_init_elf))
                           : vibeos_fs_read_file(&g_bootfs, "EFI/BOOT/INIT.ELF",
                                                  g_disk_init_elf, sizeof(g_disk_init_elf));
        if (n > 0) {
            g_disk_init_len = n;
            hw_log(VIBEOS_LOG_INFO, 1u, (uint64_t)n, 0,
                   "init program read from disk");
            vibeos_x86_64_serial_lock();
            vibeos_x86_64_serial_puts(from_root ? "[IO] read /usr/lib/giano/init from the root, size=0x"
                                                : "[FAT] read INIT.ELF from the ESP (no native root), size=0x");
            vibeos_x86_64_serial_print_hex((uint64_t)n);
            vibeos_x86_64_serial_puts("\n");
            vibeos_x86_64_serial_unlock();
        } else if (have_initrd) {
            vibeos_x86_64_serial_lock();
            vibeos_x86_64_serial_puts("[FAT] INIT.ELF not read again: the bootloader's initrd, size=0x");
            vibeos_x86_64_serial_print_hex(boot_info->initrd_size);
            vibeos_x86_64_serial_puts("\n");
            vibeos_x86_64_serial_unlock();
        } else {
            hw_log(VIBEOS_LOG_ERROR, 2u, 0, 0,
                   "init program missing from the boot volume");
            vibeos_x86_64_serial_puts("[FAT] INIT.ELF not found on disk\n");
        }
    }

    /* Network interface: virtio-net + the TCP/IP stack, addressed by DHCP. */
    hw_net_bringup();
    hw_boot_stage("network");

    /* Userland does *not* start here any more.
     *
     * It used to, and the name of this function is what hid it: everything
     * below the hardware - init, every service, the self-test, BusyBox, the
     * shell - ran to completion inside something called "early init", and
     * vibeos_kmain was only entered afterwards, to bring up portable
     * subsystems nothing would ever use and print BOOT_OK.
     *
     * That made BOOT_OK mean "the machine has already finished" rather than
     * "the kernel is up", so the boot gate attributed every userland hang to
     * the last bootloader marker it had seen. A full session went into looking
     * for a firmware bug that did not exist.
     *
     * The kernel now announces itself before it runs anything: entry.s calls
     * this, then vibeos_kmain, and vibeos_kmain calls
     * vibeos_x86_64_hw_start_userland once it has said BOOT_OK. */
    g_saved_boot_info = boot_info;

    hw_boot_stage("hardware_ready");
    vibeos_x86_64_serial_puts("[HW] HW_INIT_OK\n");
}
