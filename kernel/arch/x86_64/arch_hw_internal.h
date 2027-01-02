/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef VIBEOS_ARCH_HW_INTERNAL_H
#define VIBEOS_ARCH_HW_INTERNAL_H

/* The seam between arch_hw.c and the pieces being lifted out of it.
 *
 * arch_hw.c grew to nine thousand lines because everything in it is `static`
 * and shares file-scope globals, so nothing could be moved without first
 * deciding what the rest of the file is allowed to see. This header is that
 * decision, made once and written down: what crosses the line is here, and
 * everything else stays private to whichever file holds it.
 *
 * It is deliberately not a public API. Nothing outside kernel/arch/x86_64/
 * includes it, and a declaration reaching this file should be read as a cost -
 * a thing two files must now agree about - rather than as progress. The measure
 * of a good cut is that this header grows by a little and arch_hw.c shrinks by
 * a lot.
 */


#include "vibeos/arch_x86_64.h"
#include "vibeos/task_ident.h"
#include "vibeos/fdtable.h"
#include "vibeos/pipe.h"
#include "vibeos/trap.h"
#include "vibeos/boot.h"
#include "vibeos/mm.h"
#include "vibeos/elf.h"
#include "vibeos/path.h"
#include "vibeos/services.h"
#include "vibeos/exec_stats.h"
#include "vibeos/siginfo.h"
#include "vibeos/ptimer.h"
#include "vibeos/account.h"
#include "vibeos/latency.h"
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
#include "vibeos/frame.h"
#include "vibeos/vmspace.h"
#include "vibeos/backing.h"
#include "vibeos/task_stats.h"
#include "vibeos/runq.h"
#include "vibeos/lifetime.h"
#include "vibeos/vfs.h"
#include <stdint.h>

#include "vibeos/inet.h"
#include "vibeos/fs.h"
#include "vibeos/vma.h"
#include "vibeos/log.h"
#include "vibeos/task.h"
#include "vibeos/mm_model.h"
#include "vibeos/procstate.h"
#include "vibeos/ksvc.h"
#include "vibeos/linux_exports.h"

/* The Linux errno values are in include/vibeos/abi_linux.h. */

#define VIBEOS_HW_WBUF VIBEOS_FD_WBUF

/* vibeos_hw_aspace_t is in include/vibeos/procstate.h. */

/* The sizes the structs below are built from, and the two types they embed.
 * They arrive here because hw_task_t does - a task holds a saved register
 * frame, an address space and a descriptor table, so moving the task moves
 * them. That is the honest cost of this first cut, and it is worth saying out
 * loud: the seam is wider than the socket code alone needed.
 */
/* The tick rate the network timeout is expressed in, and the timeout itself. */
#define VIBEOS_HW_TIMER_HZ 100u

static inline uint64_t hw_tsc(void) {
    uint32_t lo, hi;
    __asm__ __volatile__("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}

/* A device wait's bound that does not depend on the clock (2026-11-30). A
 * driver waits inside a system call with interrupts off, and core 0 alone
 * advances g_timer_ticks: a request that never completed on core 0 stopped the
 * machine's clock with it, so a deadline counted in ticks never came, and the
 * other bound - a hundred million pauses - is minutes under TCG. About five
 * seconds of TSC on any machine this runs on, as the mount lock's patience
 * is a second (HW_MNT_WAIT_TSC). */
#define HW_DEV_WAIT_TSC (5u * g_tsc_hz)
/* Times that for a flush (M-363): a read is one transfer, a flush is everything
 * the device - or the host behind it - has kept back until now. Thirty seconds,
 * as Linux gives a disk. At five a busy host failed the first fsync of the first
 * boot, and the password just chosen was not kept. */
#define HW_DEV_FLUSH_TIMES 6u
/* TSC cycles a second, measured on the ACPI PM timer at bring-up, or by the
 * clock owner's ticks without one (hw_tsc_calibrate); 2 GHz until then. A bound written as a
 * cycle count was two seconds on a 5 GHz machine and ten on a 1 GHz one
 * (M-171). */
extern volatile uint64_t g_tsc_hz;
void hw_tsc_calibrate(uint64_t ticks);
/* From a reading of the counter to now. */
static inline uint64_t hw_ns_since(uint64_t then) {
    const uint64_t mhz = g_tsc_hz / 1000000u;

    return mhz != 0u ? (hw_tsc() - then) * 1000u / mhz : 0u;
}
#define VIBEOS_HW_NET_TIMEOUT_TICKS (VIBEOS_HW_TIMER_HZ * 10u)   /* 10 seconds */

/* A task's vector registers in XSAVE's standard format: FXSAVE's 512 bytes, a
 * header of 64, and the upper halves of ymm0 to ymm15 (task_switch.c). */
#define HW_FPU_LEGACY 512u
#define HW_FPU_YMM    576u
#define HW_FPU_AREA   832u

#define VIBEOS_HW_MAX_CPUS 32u   /* a bit each in an affinity mask, which is 32 wide */

/* The kernel task and the programs', 64 since docs/abi/ L6 step 3, and one idle
 * task for each processor there can be: out of the same 64 those took 32 on a
 * machine of 32, and a shell could not start its commands (M-201). The sum is
 * at most VIBEOS_SCHED_MAX_SLOTS, a bit each in the runnable sets. */
#define VIBEOS_HW_MAX_TASKS (64 + (int)VIBEOS_HW_MAX_CPUS)
#define VIBEOS_HW_MAX_FDS ((int)VIBEOS_FD_SLOTS)
#define VIBEOS_HW_NSIG VIBEOS_NSIG
/* The pending/blocked masks are uint64_t keyed by signal number, so bit 63
 * (signal 63) is the highest that exists - bit 64 does not, and 1ull << 64
 * is undefined. The kernel therefore supports signals 1..63 and refuses 64
 * rather than accept it into a bit that cannot hold it (M-017). The arrays
 * above stay sized NSIG; only signal-number validation uses this. */
#define VIBEOS_HW_SIG_MAX VIBEOS_SIG_MAX

/* Frame pushed by the ISR stubs, in ascending memory order. */
typedef struct vibeos_x86_64_isr_frame {
    uint64_t r15, r14, r13, r12, r11, r10, r9, r8;
    uint64_t rbp, rdi, rsi, rdx, rcx, rbx, rax;
    uint64_t vector;
    uint64_t error_code;
    uint64_t rip;
    uint64_t cs;
    uint64_t rflags;
    uint64_t rsp;
    uint64_t ss;
} vibeos_x86_64_isr_frame_t;

/* A loaded program; include/vibeos/procstate.h (docs/abi/ A2). */
typedef vibeos_image_t hw_proc_t;

/* The lock's layout is include/vibeos/procstate.h; taking it is ours. */
typedef vibeos_lock_t hw_lock_t;

/* What belongs to a process rather than to one of its threads.
 *
 * Referenced, never copied: fork and exec create one, a thread takes a
 * reference, and exit gives it back. See g_procstate in arch_hw.c for the
 * five defects that copying produced. */
typedef vibeos_procstate_t hw_procstate_t;


/* A descriptor names an open file description (include/vibeos/fdtable.h, file.h);
 * hw_fd_t, the entry-as-the-file it replaced, went with docs/abi/ A3. */
#include "vibeos/fileops.h"

typedef struct {
    vibeos_x86_64_isr_frame_t ctx;
    hw_proc_t proc;
    hw_procstate_t *ps;   /* shared by every thread of this process; 0 = none */
    uint64_t cr3;
    const char *cr3_set_by;      /* diagnostics only; see HW_TASK_MARK */
    const char *ready_by;
    const char *aspace_killed_by;
    uint32_t alloc_seq;          /* which tenancy of this slot this is */
    uint64_t kstack_top;  /* private ring-0 stack: lets a task block in a syscall */
    /* Who this task is - ids, parentage, how it ended, its name, its pending signals:
     * the portable half (include/vibeos/task_ident.h), cleared in one place by
     * vibeos_task_identity_reset. What is left in this structure is what a context
     * switch, an address space and a descriptor table need. */
    vibeos_task_t id;

    /* The syscall ABI this task speaks, bound when the slot is allocated and
     * never looked up per call (C4). Set in hw_task_alloc, which every way of
     * making a task passes through, so a fork or a thread inherits nothing by
     * accident and gets exactly what a new process gets. */
    const struct vibeos_abi *abi;
    /* Set while some CPU is executing this task, cleared only once its
     * context has been saved. A waker on another core can flip state to
     * READY while the task is still running here; without this flag a
     * third core would pick it up and two CPUs would run one task,
     * sharing its kernel stack. */
    volatile int on_cpu;
    /* The promised page its last fault found no memory for, plus one: it is
     * killed for that and not told of a bad address (M-264). */
    uint64_t no_memory_at;
    /* The same for one whose file has nothing there, or not any more: SIGBUS. */
    uint64_t no_file_at;
    /* When it stops waiting for the memory of a process ended for it; 0 while
     * it waits for none (hw_oom_wait). */
    uint64_t oom_until;
    uint32_t disk_locks;   /* block caches' locks it holds (hw_disk_lock) */
    uint64_t disk_since;   /* and since when, in the TSC's cycles */
    /* The handlers, flags, restorers and per-signal masks are the process's and
     * live in hw_procstate_t. Pending and blocked stay here because they are the
     * thread's, which is the Linux model. */
    /* %fs base for this task, set by arch_prctl(ARCH_SET_FS). Restored on
     * every switch: leaving the previous task's value loaded would let one
     * program read and write another's thread-local state. */
    uint64_t fs_base;
    /* %gs base the same way (docs/abi/windows.md W1): a Windows program reaches
     * its TEB through %gs, and Linux's ARCH_SET_GS sets it. Lives in
     * MSR_KERNEL_GS_BASE while the kernel runs, and swapgs puts it in place on
     * the way back to ring 3. */
    uint64_t gs_base;
    uint64_t kstack_base;  /* for reclamation on exit */
    uint32_t kstack_pages;
    /* Open files are the process's: ps->files (hw_procstate_t). */
    /* The x87/SSE register file, saved and restored across a context switch.
     *
     * Until this existed the kernel set CR4.OSFXSR, compiled thousands of XMM
     * instructions of its own, and contained no fxsave anywhere - so a task's
     * vector registers survived a syscall or an interrupt only by luck. clang
     * stores 16-byte stack buffers with movdqa, which is why a corrupted user
     * buffer in this system lost exactly sixteen bytes, one register wide.
     *
     * 64-byte aligned because xsave requires it, and it and fxsave fault on a
     * misaligned destination rather than fixing it up. Per task, never
     * shared: a single global area would restore the previous task's registers
     * into this one, which is worse than not saving at all and quieter. */
    unsigned char fpu[HW_FPU_AREA] __attribute__((aligned(64)));
    /* Why each pending signal was raised (docs/abi/ L2), and the lock that
     * makes raising and taking one each a single step: a sender on another core
     * and the delivery on this one would otherwise meet in the middle of a
     * record. Interrupts are off under it, because ^C raises from one. */
    vibeos_siginfo_t sig_info[VIBEOS_HW_NSIG];
    hw_lock_t sig_lock;
} hw_task_t;

/* ---- what the lifted files may reach back for ---------------------------- */

extern hw_task_t g_tasks[];

/* A task's state is the task layer's (include/vibeos/task.h), not a field of this
 * structure: there used to be a copy here and a second opinion is how two cores once
 * ran one task. These are the two ways to ask - by slot, and by the pointer most
 * callers hold. */
static inline vibeos_task_state_t hw_slot_state(int slot) {
    return vibeos_task_state((uint32_t)slot);
}

static inline vibeos_task_state_t hw_task_state(const hw_task_t *t) {
    return vibeos_task_state((uint32_t)(t - g_tasks));
}
extern vibeos_inet_t g_net;
extern hw_lock_t g_net_lock;
extern int g_net_up;
extern volatile uint64_t g_timer_ticks;

/* Which task this core is running, or negative if none.
 *
 * An accessor and not the macro arch_hw.c uses, because that macro reaches
 * through per-CPU state: exporting it would put hw_cpu_t on this header for the
 * sake of one integer. A file that has been lifted out has no business knowing
 * how this kernel finds the current core. */
int hw_current_task(void);
int hw_task_holds_mount_lock(int slot);
void hw_sched_starvation_check(uint64_t now);   /* WO-116, task_life.c */
int hw_task_asleep(int slot);                     /* WO-116, task_life.c */
int hw_core_waits(uint32_t cpu);                  /* M-346, task_life.c */
int hw_wait_holds(const vibeos_task_t *t);        /* task_switch.c */
int hw_work_for(uint32_t cpu);
void hw_tell_self(void);
extern uint64_t g_cores_lent;
void hw_task_count(int slot, uint32_t event);     /* VIBEOS_EV_*, task_life.c */
void hw_task_set_asleep(int slot, int asleep);   /* WO-116, task_life.c */

void hw_spin_lock(hw_lock_t *l);
void hw_spin_unlock(hw_lock_t *l);
int hw_user_range_ok(uint64_t base, uint64_t len, int write);
/* linux_user_ok, linux_fds_copy and linux_files_leave: vibeos/linux_exports.h. */
int hw_copy_user_string(uint64_t uptr, char *dst, int max);



/* The signal numbers are in arch_hw_internal.h: two files name them now. */

/* Where a task was last handled, for the guard in hw_task_load_cpu_state.
 *
 * Three readings of this code have already been wrong about how an exited task
 * gets scheduled again, so the code stops being the source: each task records
 * the last place its cr3 was written, the last place it was made runnable, and
 * the last place its address space was destroyed. Static strings, one store
 * each - the cost is a pointer write on paths that already do far more, and
 * what it buys is the difference between a theory and a name. */
#define HW_TASK_MARK(idx, field, where) (g_tasks[idx].field = (where))

/* The architecture's names for the portable states, so one transition table
 * governs both and there is no second enum to drift. RESERVED was this file's
 * word for what the plan calls SETUP; the name stays because forty call sites
 * use it and the value is what matters. */
#define HW_TASK_FREE     VIBEOS_TASK_FREE
#define HW_TASK_READY    VIBEOS_TASK_READY
#define HW_TASK_RUNNING  VIBEOS_TASK_RUNNING
#define HW_TASK_ZOMBIE   VIBEOS_TASK_ZOMBIE
#define HW_TASK_BLOCKED  VIBEOS_TASK_BLOCKED
#define HW_TASK_RESERVED VIBEOS_TASK_SETUP

/* The Linux signal numbers are in include/vibeos/abi_linux.h. */

/* SA_RESTORER: the handler entry carries the address the handler returns to. */

/* Signal delivery is the Linux layer's: linux_signal_deliver. */

/* What it reaches back for. hw_task_exit is here because a signal whose default
 * action is death ends the task from inside the delivery path. */
void hw_log(vibeos_log_level_t level, uint32_t code, uint64_t a0, uint64_t a1,
            const char *msg);
void hw_task_exit(uint64_t code);
/* Copy `len` bytes where one side is user memory. 0, or -1 if the user side
 * faulted - which a sibling thread's munmap can cause at any moment after the
 * range was validated (H-003, H-010). */
int vibeos_uaccess_copy(void *dst, const void *src, uint64_t len);
int vibeos_uaccess_cmpxchg32(uint32_t *uaddr, uint32_t *expected, uint32_t desired);
/* membarrier's barrier: the shootdown IPI to the cores running this address
 * space, or to every core running a user one (mm_bridge.c). */
void hw_membarrier(int global);

/* ---- the seam with io_bringup.c ------------------------------------------
 *
 * Eight names it needs from arch_hw.c, and seven it provides. Kept together
 * and named as a seam so that a future cut can see what this one cost: every
 * line below is a static that had to stop being one, which is the real price
 * of splitting a file where everything could reach everything.
 */
extern vibeos_fsmount_t *g_rootfs;   /* the mount itself, never a copy (M-174) */
extern vibeos_fsmount_t g_bootfs;   /* the ESP: INIT.ELF, swap, loop images */
extern uint64_t g_boot_fat_lba;   /* where the boot volume starts on its disk */
/* Moved out of arch_hw.c with the bitmap it sizes: a constant that describes a
 * shared object belongs beside the declaration of that object, or the two
 * files disagree about how big it is and only the linker notices. */
#define VIBEOS_HW_SWAP_SLOTS 8192u
extern uint8_t g_swap_bitmap[(VIBEOS_HW_SWAP_SLOTS + 7u) / 8u];
void *hw_alloc_page(void);
void hw_free_page_why(void *p, const char *why);
void *hw_frame_identity_map(uint64_t phys);

void hw_swap_bringup(void);
void hw_write_proof(void);
void hw_logsink_bringup(void);
int hw_logsink_device(void);
void hw_fsimages_bringup(void);
void hw_scratch_bringup(void);
void hw_volumes_bringup(void);
#include "vibeos/mounttab.h"
int hw_mount_one(const vibeos_mounttab_entry_t *e);
int hw_umount_one(const char *path);
int hw_boot_range_busy(uint64_t first, uint64_t sectors);
int hw_boot_range_take(uint64_t first, uint64_t sectors);
void hw_mount_report(void);
int hw_task_set_state(int slot, vibeos_task_state_t to, const char *why);
int hw_signal_default_kills(uint32_t sig);
int hw_signal_default_stops(uint32_t sig);
int hw_group_stop(int slot, uint32_t sig);
int hw_stop_self(int slot, int alone);
void hw_thread_unsuspend(int slot);
int hw_pgrp_is_orphaned(uint32_t pgid);

/* ---- shared with the Linux ABI layer (kernel/abi/linux) ---------------------
 *
 * Things arch_hw.c owns that the syscall handlers need. They used to be file-scope
 * statics in one 12,000-line file; lifting the handlers out made each of these a
 * named dependency, which is the honest size of the seam. */

/* VIBEOS_HW_TIMER_HZ is in arch_hw_internal.h. */



/* SYSRET requires user data (SS) to precede user code (CS) in the GDT, so the
 * user segments are ordered data-then-code: index 3 = data, index 4 = code. */
#define VIBEOS_HW_USER_DATA_SEL 0x1Bu   /* GDT index 3, RPL 3 */
#define VIBEOS_HW_USER_CODE_SEL 0x23u   /* GDT index 4, RPL 3 */
struct tss64 {
    uint32_t reserved0;
    uint64_t rsp0;
    uint64_t rsp1;
    uint64_t rsp2;
    uint64_t reserved1;
    uint64_t ist[7];
    uint64_t reserved2;
    uint16_t reserved3;
    uint16_t iomap_base;
} __attribute__((packed));
/* One of these per core, reached through GS.base. The first two fields are read
 * and written by the `syscall` trampoline in isr.S at fixed offsets 0 and 8 -
 * do not reorder them.
 *
 * GS.base holds this block whenever the kernel runs, and the task's own %gs
 * base whenever ring 3 does: every path into the kernel swapgs's when GS.base
 * is not inside the kernel image, and every path back to ring 3 swapgs's
 * before iretq (isr.S). It used to be programmed once and never swapped, which
 * held for as long as no program needed %gs - and a Windows program reaches its
 * TEB through it (docs/abi/windows.md W1). */
typedef struct hw_cpu {
    uint64_t syscall_kstack_top;  /* offset 0  - isr.S loads rsp from here */
    uint64_t user_saved_rsp;      /* offset 8  - isr.S stashes the user rsp */
    struct hw_cpu *self;          /* offset 16 - so C can find its own block */
    uint32_t lapic_id;
    uint32_t index;
    int current_task;             /* index into g_tasks, -1 before bring-up */
    int idle_task;                /* this core's idle task, -1 on the BSP */
    volatile int online;
    /* 1 while the task here waits in a hlt for something to change, and the
     * next hw_wake_parked is to end it; 2 while it is the idle task's hlt, which
     * hw_wait_note ends when a held task has something to look at. */
    uint32_t parked;
    /* The lock's word that hlt waits for, while it is one (hw_word_wait). */
    const volatile uint32_t *parked_on;
    /* How often this core has told itself to look in the tick told_tick
     * (hw_tell_self). */
    uint32_t told;
    uint64_t told_tick;
    /* 1 while a hardware interrupt's handler runs here: the timer, a device.
     * What it stopped may hold any lock that leaves interrupts on. */
    uint32_t in_irq;
    /* Ticks left in the current task's slice. See hw_schedule. */
    uint32_t slice_left;
    /* The last "nothing of a higher class is runnable" this core worked out,
     * for which task and against which generations of the task table and the
     * policy: while neither moved, the answer stands, and a tick costs no
     * walk of every slot (#90). Only a "no" is kept - a "yes" ends the slice. */
    uint64_t hc_task_gen;
    uint64_t hc_policy_gen;
    int hc_current;     /* -1: nothing kept */
    /* A kernel stack whose task has exited but whose core has not yet left it.
     *
     * The stack a task exits on is the one it is standing on. It cannot be
     * freed by the exiting task - there is nothing to run on afterwards - and
     * it must not be freed by anybody else either, which is the defect this
     * exists to close: the reaper on another core used to free it the instant
     * it saw the zombie, while the dying core was still executing the handful
     * of instructions between publishing the zombie and switching away. Those
     * instructions push. So the frame was written after it had been freed and
     * poisoned, and later handed out again - to a page table, in the run this
     * was caught on, which is how a core ends up executing 0xdead0000dead0000.
     *
     * The stack is parked here instead, and freed by this core after it is
     * demonstrably running on a different one. */
    uint64_t dead_kstack_base;
    uint32_t dead_kstack_pages;
    /* 1 + the pin a thread that exited on this core took on the tables it
     * shared, 0 for none: it was still running on them when it decided it
     * was not the last, so they cannot go until this core has left it
     * (hw_drain_dead_kstack). Without it, two threads exiting at once each
     * counted the other's cr3 and neither freed them (H-054's leak). */
    int dead_as_pin;
    /* How many times this core has loaded CR3.
     *
     * With neither PCID nor global pages - and this kernel enables neither -
     * writing CR3 flushes this core's entire TLB. So a core whose count has
     * moved since some moment cannot still hold any translation from before it,
     * which is the whole quiescence argument the unmap quarantine rests on.
     * Both of those facts are load-bearing; see hw_tlb_quarantine_put. */
    volatile uint64_t cr3_generation;
    /* Which top-level table this core is about to load, and which it has
     * loaded - the hardware's CR3, not the current task's, which is not the
     * same thing while a switch is half done.
     *
     * The unmap quarantine asks these whether any other core can hold a
     * translation from an address space at all (M-061). Two fields because the
     * answer has to be conservative in both directions: `loading` is published
     * before the write, so a core switching *to* the space is seen before it
     * can walk the tables; `loaded` changes only after the write, so a core
     * switching *away* is seen until its flush is done. See hw_write_cr3. */
    volatile uint64_t loading_cr3;
    volatile uint64_t loaded_cr3;
    /* Somebody has asked this core to flush its TLB and is waiting for
     * cr3_generation to move. Answered by the 0xFE IPI - or, when this core is
     * spinning with interrupts off and cannot take one, by the spin itself
     * (hw_tlb_service_flush). */
    volatile uint32_t flush_req;
    /* Where the last system call on this core returned to, until a tick has
     * asked: see hw_tick_was_user. */
    uint64_t syscall_rip;
    struct tss64 tss;
} hw_cpu_t;
/* The scheduler state below is shared by every core; `g_current_task` is not.
 * Making it a macro over the per-CPU block keeps every existing use site
 * (syscalls, exit, fork) correct on SMP without threading a CPU argument
 * through the whole syscall layer. */
#define g_current_task (hw_this_cpu()->current_task)
/* Both defined further down, and both needed above their definitions: this is
 * one 5000-line file, and a helper used before it is declared compiles as an
 * implicit declaration and then fails confusingly at the definition. */
/* Reasons a range is refused, so a caller can say which one it hit. */
#define HW_RANGE_OK          0u
#define HW_RANGE_NO_TASK     1u   /* no current task, or not a user one */
#define HW_RANGE_WRAP        2u
#define HW_RANGE_LEVEL0      3u   /* PML4 entry absent or not user */
#define HW_RANGE_LEAF        6u   /* the 4 KiB entry itself */
#define HW_RANGE_READONLY    7u
/* The last few copy-on-write faults, kept so a corrupted user buffer can be
 * reported together with the faults on its own page. Power of two: the slot is
 * a masked atomic increment, so several cores record without a lock. */
#define HW_COW_RING 16u
typedef struct {
    uint64_t va, rip, err, pid, handled, cpu;
} hw_cow_rec_t;
#define PTE_PRESENT 0x001ull
#define PTE_WRITE   0x002ull
#define PTE_USER    0x004ull            /* ring-3 accessible */
/* Bits 9 through 11 are ignored by the hardware and belong to the OS. This one
 * marks a page that is shared after fork and must be duplicated before it is
 * written. Without it a read-only page is indistinguishable from a page the
 * program was never allowed to write, and a genuine protection fault would be
 * silently turned into a successful write. */
#define PTE_NX      (1ull << 63)       /* no-execute; needs EFER.NXE (hw_enable_syscall) */
#define PTE_COW     0x200ull
/* User virtual layout: PML4 slot 1 (512 GiB). Giano OS programs are linked at
 * VIBEOS_HW_USER_BASE (user/prog/user.ld); their stack sits above the image. */
#define VIBEOS_HW_USER_BASE 0x8000000000ull
/* Programs no longer start on a bare stack: hw_proc_create builds the System V
 * startup block (argc, argv, envp, auxv) in the topmost stack page and reports
 * the stack pointer to enter on, which is 16-byte aligned as the ABI requires.
 * `_start` is written in assembly (user/prog/crt0.S) precisely so that state is
 * consumed correctly instead of being reinterpreted as a function frame.
 *
 * The stack grows (docs/abi/ L3). Four pages are mapped at exec - the startup
 * block lives in the top one - and the rest of a two-megabyte region below
 * VIBEOS_HW_USER_STACK_TOP is the stack's to grow into: a touch of a page in
 * it that nothing maps is given a zeroed page (hw_stack_grow, in the page
 * fault), and the region's lowest page is never mapped, so running off the
 * end is a fault and not a walk into whatever lies below.
 *
 * It was four pages and no growth until L1 step 8 ran the corpus: BusyBox's
 * sed has a function with an 18 KiB frame and every workload printed through
 * it. That step mapped sixty-four pages at exec instead, which worked and had
 * a cost nobody had measured: sixty pages per process that nothing ever
 * touched, read-only and copy-on-write after any fork - exactly what reclaim
 * takes first - and the swap map's open defect (M-070) went from unseen in
 * ninety boots to one boot in twenty. A page nobody touched is not mapped
 * now. */
#define VIBEOS_HW_USER_STACK_TOP (VIBEOS_HW_USER_BASE + 0x00400000ull) /* +4 MiB */
#define VIBEOS_HW_USER_STACK_PAGES 4u         /* mapped at exec              */
#define VIBEOS_HW_USER_STACK_MAX_PAGES 512u   /* how far it may grow: 2 MiB  */
/* The lowest address the stack may grow down to; the page below is the guard. */
#define VIBEOS_HW_USER_STACK_FLOOR \
    (VIBEOS_HW_USER_STACK_TOP - (uint64_t)(VIBEOS_HW_USER_STACK_MAX_PAGES - 1u) * 4096ull)
#define hw_aspace_destroy(as) hw_aspace_destroy_why((as), __func__)
/* Thread-local storage base. A C runtime reaches its own thread state through
 * %fs on x86-64 - errno, the stack guard, locale - so this MSR is per task,
 * not per CPU, and has to be reloaded on every context switch. */
#define MSR_FS_BASE 0xC0000100u
/* The task's %gs base while the kernel runs; swapgs exchanges it with GS.base,
 * which holds this core's hw_cpu_t in ring 0 (isr.S). */
#define MSR_KERNEL_GS_BASE 0xC0000102u
/* User address-space layout (all inside the process's own PML4 slot):
 *   [USER_BASE ..]            program image (linked address)
 *   [.. USER_STACK_TOP]       stack (grows down)
 *   [USER_HEAP_BASE ..]       brk heap (grows up)
 *   [USER_MMAP_BASE ..]       anonymous mmap arena (grows up)
 */
#define VIBEOS_HW_USER_HEAP_BASE (VIBEOS_HW_USER_BASE + 0x00800000ull) /* +8 MiB  */
#define VIBEOS_HW_USER_MMAP_BASE (VIBEOS_HW_USER_BASE + 0x04000000ull) /* +64 MiB */
/* VIBEOS_HW_WBUF is in arch_hw_internal.h. */

/* Pipes.
 *
 * A pipe is a ring buffer with two ends, and what makes it a pipe rather than
 * a buffer is what happens at the edges: a reader with nothing to read waits
 * for a writer, a writer with no room waits for a reader, and a reader whose
 * writers have all closed gets end of file rather than waiting forever. Those
 * three rules are the entire difference between `ls | wc -l` printing a number
 * and hanging.
 *
 * The ends are counted, not flagged, because a descriptor can be duplicated
 * and inherited: `ls | wc` gives the write end to a child, and the parent must
 * close its own copy or the reader never sees end of file. That is the classic
 * way a shell pipeline hangs, and it is a refcount bug, not a pipe bug. */
/* Pipes are include/vibeos/pipe.h; the architecture supplies its lock. */
/* The futex table is the Linux layer's (kernel/abi/linux/futex.c). */


hw_cpu_t *hw_this_cpu(void);
int hw_in_irq(void);   /* a hardware interrupt's handler is running on this core */
uint32_t vibeos_x86_64_cpu_id(void);   /* the hardware's number: to tell cores apart, never an index */
uint32_t hw_cpu_slot(void);            /* this core's place in g_cpus: the index */
extern hw_lock_t g_sched_lock;
void hw_spin_lock_preemptible(hw_lock_t *lock);
void hw_spin_unlock_preemptible(hw_lock_t *lock);
void hw_spin_lock_named(hw_lock_t *lock, const char *fn);
extern hw_cow_rec_t g_cow_ring[HW_COW_RING];
void hw_sched_point(const char *where);
void hw_panic(const char *why);
void hw_cr4_harden(void);        /* this core's */
void hw_hardening_report(void);  /* one line, once every core is up */
int hw_page_put(uint64_t phys);
uint64_t hw_read_cr3(void);
void hw_write_cr3(uint64_t pml4_phys);
void hw_tlb_service_flush(void);
void hw_tlbq_drain(void);
void hw_tlbq_drain_tick(void);   /* one batch: the timer's share (v7 review) */
void *hw_alloc_user_page(void);
int hw_spin_depth(void);   /* spin locks this core holds */
/* The locks held across a disk's answer (M-241); `since` is when the wait began. */
int hw_lock_try(volatile uint32_t *word, uint64_t since);
int hw_spin_try_preemptible(hw_lock_t *lock);
void hw_lock_wait(volatile uint32_t *word, uint64_t since);
void hw_lock_give(volatile uint32_t *word);
void hw_word_wait(volatile uint32_t *word, uint32_t held, uint64_t since);
void hw_word_give(volatile uint32_t *word, uint32_t held);
void hw_disk_lock(volatile uint32_t *word);
void hw_disk_unlock(volatile uint32_t *word);
uint32_t hw_end_parks(void);   /* end the hlt of every other core a waiting task is on: how many */
void hw_mm_share(hw_procstate_t *child, hw_procstate_t *parent);
long hw_read_file_cached(const char *path, void *buf, uint32_t cap,
                                uint32_t *out_id);
/* The same, for a file already resolved: its mount and node, which are what
 * is read - the path only keys the cache's identity table (M-106). */
long hw_read_file_node(vibeos_fsmount_t *m, const char *path, const vibeos_fs_node_t *node,
                       void *buf, uint32_t cap, uint32_t *out_id);
vibeos_vmspace_t hw_vm(const vibeos_hw_aspace_t *as);
int hw_map_page(vibeos_hw_aspace_t *as, uint64_t va, uint64_t pa,
                       uint64_t leaf_flags);
int hw_aspace_create(vibeos_hw_aspace_t *as);
void hw_aspace_destroy_why(vibeos_hw_aspace_t *as, const char *why);
void hw_wrmsr(uint32_t msr, uint64_t value);
int hw_exec_refuse(vibeos_exec_fail_t why, const char *path,
                          const char *detail);
int hw_proc_create(hw_proc_t *p, hw_procstate_t *ps,
                          const unsigned char *elf, uint64_t len,
                          uint64_t staged,
                          const char *const *argv, const char *const *envp,
                          const char *path, uint32_t file_id, int lane);
int hw_map_user_pages(vibeos_hw_aspace_t *as, uint64_t va, uint64_t pages);
uint64_t hw_proc_cr3(const hw_proc_t *p);
void hw_pipe_init(void);
void hw_mount_table_init(void);
/* The kind of lock a mount has: its holder may do disk I/O and sleep in it,
 * and the scheduler knows it (M-146). A second user is mount(2)'s own. */
void hw_vfs_mount_lock(volatile uint32_t *word);
void hw_vfs_mount_unlock(volatile uint32_t *word);
uint64_t hw_alloc_kstack(uint64_t *out_base, uint32_t *out_pages);
/* The word at the base of every kernel stack, and the check that it is still
 * there (task_switch.c): a stack has no guard page below it, so running past
 * its base writes into whatever frame is next - a description table, a page
 * table, another task's stack - and the damage surfaces far away. */
#define VIBEOS_HW_KSTACK_CANARY 0x4B53544B43414E59ull   /* "YNACKTSK" */
void hw_kstack_check(int slot);
hw_procstate_t *hw_procstate_new(void);
void hw_procstate_put(hw_procstate_t *ps);
extern uint32_t g_next_pid;
extern uint32_t g_init_pid;
extern uint32_t g_userland_retired;   /* every user task had ended (hw_task_exit) */
extern uint32_t g_console_foreground_pgid;
int hw_task_alloc_for_user(const char *what);
void hw_task_release(int i);
void hw_keyboard_wake(void);
void hw_wake_parked(void);
int hw_ready_note(int slot);   /* a task may run again: the core that can take it is told */
extern uint64_t g_ready_wakes;
/* How many times something a task may be waiting for has happened (#122). */
extern volatile uint32_t g_wait_events;
void hw_wake_named(uint64_t name);   /* ks_wake_name */
void hw_wait_note(void);   /* one more, and a core for each task held for it */
extern uint64_t g_core_wakes;
int hw_console_getc(void);          /* next console byte, or -1 if none yet */
void hw_console_echo(char c);        /* echo one byte to the screen */
void hw_fpu_init_area(unsigned char *area);
void hw_fpu_enable(int first);
void hw_fpu_save(unsigned char *area);
uint32_t hw_fpu_bytes(void);   /* 512, or HW_FPU_AREA with AVX */
int hw_aspace_shared_by_other(const uint64_t *pml4, int except);

/* A personality other than Linux, as the architecture reaches it (W8 step 1,
 * personality.c): the core names none of them, each registers its hooks from
 * glue of its own at boot. */
struct ks_regs;
struct vibeos_siginfo;
typedef struct hw_personality {
    const vibeos_abi_t *abi;
    /* A syscall of a task bound to `abi`, with its registers as they arrived. */
    long (*syscall)(vibeos_x86_64_isr_frame_t *frame);
    /* A fault the task took: 0 if the personality made it the program's to
     * handle (a signal, an exception), as linux_signal_fault answers. */
    int (*fault)(struct ks_regs *frame, const struct vibeos_siginfo *why);
    /* Is the staged header an image of this personality's, and its exec's
     * two halves: map the images, then build the start blocks on the stack. */
    int (*is_image)(const void *hdr, uint64_t len);
    int (*map_images)(hw_proc_t *p, hw_procstate_t *ps, const unsigned char *hdr, uint64_t len,
                      uint64_t staged, const char *path, uint32_t file_id, uint64_t *exe_base, int lane);
    int (*start_blocks)(hw_proc_t *p, hw_procstate_t *ps, uint64_t exe_base,
                        const char *const *argv, const char *const *envp, const char *path);
    /* A task of this personality is ending, by any path, while its address
     * space is still loaded: what it owned is let go (an NT mutant is
     * abandoned, #147). May be null. */
    void (*exit)(int slot);
    /* A page of one of this personality's images, left to the fault at exec
     * (hw_reloc_t.lazy): fill `page` for `page_va` of the image of file `tag`
     * placed at `base`. 0 when filled, 1 to fault again, -1 when it cannot be.
     * May be null for a personality whose images are never left so. */
    int (*fill_image_page)(uint32_t tag, uint64_t base, uint64_t page_va, uint8_t *page);
} hw_personality_t;
void hw_personality_register(const hw_personality_t *p);
const hw_personality_t *hw_personality_of_abi(const vibeos_abi_t *abi);
const hw_personality_t *hw_personality_of_image(const unsigned char *hdr, uint64_t len);
uint32_t hw_personality_count(void);
/* Generated by the build from the personalities it was configured with
 * (personalities.c): each one's init, in a fixed order. */
void hw_personalities_init(void);
int hw_aspace_pin(uint64_t *pml4);
uint64_t *hw_aspace_unpin(int pin);
int hw_user_range_why(uint64_t va, uint64_t len, int need_write,
                             uint32_t *why);
uint64_t *hw_pte_lookup(vibeos_hw_aspace_t *as, uint64_t va);
void hw_invlpg(uint64_t va);
int hw_aspace_copy_user(vibeos_hw_aspace_t *dst, vibeos_hw_aspace_t *src);
int hw_signal_interrupts(int task);
/* The signal that will end `task`'s process when it is acted on - SIGKILL, or
 * one left at a default that kills - or 0 (M-316). */
uint32_t hw_signal_fatal(int task);
int hw_signal_raise(int task_index, uint32_t sig);
int hw_signal_send(int task_index, uint32_t sig, const vibeos_siginfo_t *info);
/* A stop taken on a system call's way out holds the task there (task_life.c);
 * 1 if it waited, and the caller delivers what came meanwhile. */
int hw_task_hold_while_stopped(void);
int hw_signal_take(int task_index, uint32_t sig, vibeos_siginfo_t *out);
void hw_task_exit_group(uint64_t code);
int hw_task_live(int i);   /* a user task, neither being built nor ended */
void hw_task_kill_group(uint32_t sig);   /* the process, killed by `sig` */
int hw_task_by_pid(uint32_t pid);
int hw_task_by_tid(uint32_t tid);
int hw_user_addr_ok(uint64_t va);
long vibeos_x86_64_linux_syscall(vibeos_x86_64_isr_frame_t *frame,
                                 uint64_t nr, uint64_t a1, uint64_t a2, uint64_t a3);
/* A system call from ring 3, to whichever personality the task speaks (ksvc.c). */
long vibeos_x86_64_syscall_any(vibeos_x86_64_isr_frame_t *frame);

/* ---- NT program images (pe_load.c, docs/abi/windows.md W1) -------------------
 *
 * hw_proc_create's two halves for a PE image: the program and our ntdll mapped,
 * then the PEB, the parameters and the TEB built and mapped once the stack is
 * there. Each returns 0, or hw_exec_refuse's -1 having said why; the caller's
 * unwinding takes down whatever was mapped. */
int hw_pe_fill_page(uint32_t tag, uint64_t base, uint64_t page_va, uint8_t *page);
int hw_pe_map_images(hw_proc_t *p, hw_procstate_t *ps, const unsigned char *hdr,
                     uint64_t len, uint64_t staged, const char *path, uint32_t file_id,
                     uint64_t *exe_base, int lane);
int hw_pe_start_blocks(hw_proc_t *p, hw_procstate_t *ps, uint64_t exe_base,
                       const char *const *argv, const char *const *envp, const char *path);
/* An image probed, and one mapped into a running process (W2): ks_pe_probe and
 * ks_map_pe_image's work. */
struct vibeos_file;
int hw_pe_probe(const struct vibeos_file *f, uint64_t *image_size);
int hw_map_pe_image(vibeos_vmspace_t *v, hw_procstate_t *ps, const struct vibeos_file *f, uint64_t want,
                    uint64_t lo, uint64_t hi, uint64_t *base, uint64_t *size);
/* Where a PE program may be placed: below the stack's guard page. */
#define VIBEOS_HW_PE_EXE_END (VIBEOS_HW_USER_STACK_FLOOR - 4096ull)
/* Where our ntdll may be: above the heap's start, below the mapping area. */
#define VIBEOS_HW_PE_DLL_BASE (VIBEOS_HW_USER_BASE + 0x02000000ull)
/* Where a program that cannot be where it asks is moved to (W2): above where a
 * Linux process's heap would start - an NT process has no brk - and below our
 * ntdll, twenty-four megabytes. Wine's test programs ask for 0x140000000, which
 * is not a user address here, and are eight and thirteen megabytes. */
#define VIBEOS_HW_PE_EXE_MOVED (VIBEOS_HW_USER_BASE + 0x00800000ull)
/* The PEB, the TEB and the parameters: up to VIBEOS_NT_BLOCK_PAGES just below
 * the mapping area. */
#define VIBEOS_HW_NT_BLOCK (VIBEOS_HW_USER_MMAP_BASE - 0x00060000ull)
/* Where the NT personality's DLL is: C:\Windows\System32, which is
 * /usr/lib/windows/system32 (docs/filesystems/hierarchy/hierarchy.md, E4-023). */
#define VIBEOS_HW_NTDLL_PATH "/usr/lib/windows/system32/ntdll.dll"

/* The wall clock (rtc.c, E4-029): the CMOS clock read once at boot, as the
 * ticks the wall clock is ahead of ks_ticks(). 0: no reading. */
extern uint64_t g_wall_base_ticks;
void hw_rtc_bringup(void);
void hw_rtc_resync(void);
void hw_boot_stack_check(void);   /* M-206: the boot stack's guard page is still zero */   /* M-204: core 0's idle loop, at most every ten minutes */
void hw_file_id_init(void);       /* M-209: register the VFS write hook */

/* ---- shared with the task lifecycle (task_life.c) ---------------------------
 *
 * The lifecycle - creating, describing, signalling and ending tasks - used to sit in
 * this file beside the context switch. These are what each still needs of the other, and
 * the list is the honest size of that seam. */

#define VIBEOS_HW_KERNEL_CS 0x08u

/* Kernel stacks (M-108, docs/abi/windows.md W3 step 8): a region of their own
 * at 256 GiB - PML4 slot 0, PDPT entry 256, above the identity map and below
 * the high user window - whose page directory and tables are built with the
 * kernel's and shared by every address space. Each stack is a window: four
 * pages unmapped, then thirty-two kilobytes mapped a page at a time (sixteen
 * until paths of 1,024 bytes, M-262: a system call holds four of them). Running off
 * the bottom of a stack is a fault on a page nobody maps, not a write into the
 * frame the allocator put below it. One window per task slot and one per core
 * for the dead stack each may have parked. */
#define VIBEOS_HW_KSTACK_REGION  0x0000004000000000ull
#define VIBEOS_HW_KSTACK_GIB     256u
#define VIBEOS_HW_KSTACK_PAGES   8u
#define VIBEOS_HW_KSTACK_GUARD   4u
#define VIBEOS_HW_KSTACK_STRIDE  ((uint64_t)(VIBEOS_HW_KSTACK_PAGES + VIBEOS_HW_KSTACK_GUARD) * 4096ull)
#define VIBEOS_HW_KSTACK_WINDOWS (VIBEOS_HW_MAX_TASKS + VIBEOS_HW_MAX_CPUS)
#define VIBEOS_HW_KSTACK_PTS     ((VIBEOS_HW_KSTACK_WINDOWS * (VIBEOS_HW_KSTACK_PAGES + VIBEOS_HW_KSTACK_GUARD) + 511u) / 512u)
/* The entry that maps `va` in the region, or null outside it, and the one
 * place that writes it (mm_bridge.c): the kernel's own tables, written beside
 * the identity map's - check-mm-layering.sh says why that is not a process's
 * page table being written outside kernel/mm/. 0 if `va` is in the region. */
uint64_t *hw_kstack_pte(uint64_t va);
int hw_kstack_set(uint64_t va, uint64_t entry);
/* Is `va` in a guard of the region - below a stack, where nothing is mapped? */
int hw_kstack_guard_hit(uint64_t va);
#define VIBEOS_HW_IDENTITY_LIMIT 0x100000000ull
/* A path's identity, as a number the cache can key on.
 *
 * Small and fixed: the alternative is hashing the path, and two paths that
 * collide would serve each other's contents with nothing reporting an error -
 * the one failure in a cache that is completely silent. A table compares the
 * whole path and simply runs out instead.
 *
 * And running out is not harmless any more (M-081). A file with no identity is
 * read whole into the exec staging buffer, which was four megabytes when this
 * was written and is 64 KiB now - so with thirty-two identities, the
 * thirty-third program a boot ran did not start if it was larger than that,
 * and execve said "not found" about a file that was on the disk. A boot runs
 * about twenty programs; a run of LTP tests is a different program every few
 * seconds. Five hundred and twelve is room; since then the least recently
 * used identity is also given back (hw_file_id in task_life.c says why that
 * is safe). */
#define VIBEOS_HW_CACHE_FILES 512u
typedef struct {
    char path[64];
    vibeos_fs_node_t node;
    uint64_t used;      /* when it was last looked up, on hw_file_id's clock */
    uint16_t gen;       /* moves each time the identity is given to another
                         * file, so a region holding an older one can tell
                         * (M-151) */
} hw_cached_file_t;

/* An identity with its generation, for a region that faults its pages in
 * through it later (S7 step 2): the identity in the low 16 bits, the
 * generation above. And the identity such a tag still names, or 0 if it has
 * been given to another file since. */
uint32_t hw_file_id_tag(uint32_t id);
uint32_t hw_file_id_untag(uint32_t tag);
/* A second, much smaller user window down in the first GiB.
 *
 * This exists for one reason: a Linux executable is linked at 0x400000 and
 * cannot be asked to move. That address is inside the region the kernel
 * identity-maps for itself, so mapping user pages there means shadowing the
 * kernel's own view of those physical addresses while that process is current.
 * The window is therefore kept small and, crucially, the same physical range
 * is reserved out of the page allocator at boot (vibeos_pmm_reserve), so no
 * kernel object can ever live at an address a process is able to shadow.
 *
 * Only the program image goes here. Its stack, heap and mmap arena stay in the
 * high window, where there is no such interaction - nothing in the Linux ABI
 * requires those to be at any particular address. */
#define VIBEOS_HW_LOW_USER_BASE  0x00400000ull
#define VIBEOS_HW_LOW_USER_LIMIT 0x00C00000ull   /* 8 MiB */
/* Where a position-independent Linux program too large for the low window is
 * placed: in the high window, far above the stack (+0), the break (+8 MiB) and
 * the mmap area (+64 MiB, growing up), and below its end at +512 GiB. A PIE
 * runs wherever it is put; the low window is preferred only because it is where
 * an ET_EXEC links itself. FinalCommander is 25 MiB (docs/shell/s7.md). */
#define VIBEOS_HW_BIG_PIE_BASE  (VIBEOS_HW_USER_BASE + 0x4000000000ull)   /* +256 GiB */
#define VIBEOS_HW_BIG_PIE_SPAN  0x1000000000ull                           /* 64 GiB   */
/* Place one parsed image into an address space, a page at a time.
 *
 * A page at a time is what makes a page shared between two segments come out
 * right: allocated once, carrying the permissions of both and holding the
 * bytes of both. Separated from process creation because a dynamic program
 * needs this done twice - once for the program and once for the interpreter
 * it names - into the same address space. */
/* Phase X-P2 of docs/exec/, and memory plan P4 step 3.
 *
 * `file_id` is the page cache's name for the file this image came from, or 0
 * when there is none - an embedded image, or a file the cache declined. When it
 * is non-zero, a page that is read-only and comes wholly from the file is
 * mapped *from the cache* rather than copied into a fresh frame.
 *
 * The copy it replaces was a copy of a copy: the cache already holds the file's
 * page, and the loader was allocating a second frame to memcpy it into. For
 * BusyBox that is two megabytes of text per exec, and BusyBox execs twenty
 * times in a boot.
 *
 * This is safe under the frame layer's ownership contract, and the contract is
 * the whole reason it is safe. Eviction releases only *the cache's* reference
 * (`vibeos_frame_put` in cache_evict), so a frame a process still maps survives
 * being evicted; the cache then re-reads the file into a different frame, and
 * the process keeps the one it was given, whose contents are identical because
 * nothing may write it. The mapping is read-only, and that is load-bearing
 * rather than incidental: a writable shared mapping of a cache page would let
 * one process edit another's text.
 *
 * Writable pages, pages with a .bss tail, and pages shared by two segments
 * still get a private frame. `vibeos_elf_page_file_offset` is what draws that
 * line, and it refuses every case it is not certain about.
 */
/* Serve an arbitrary file range out of the page cache.
 *
 * This is what makes the staging buffer unnecessary for the pages exec has to
 * *copy*. The cache is already holding the file - X-P2 maps most image pages
 * straight out of it - so the bytes a writable page needs are a lookup away
 * rather than a four-megabyte read away.
 *
 * A range can straddle two cache pages, so the loop is not decoration: a
 * segment's file offset has no reason to be page-aligned, and a version that
 * assumed one lookup per read would corrupt every page whose data crossed a
 * boundary - which is most of them, and only for some programs. */
typedef struct hw_elf_cache_reader {
    uint32_t file_id;
    uint64_t file_len;
    uint32_t tag;   /* nonzero: the identity checked again after each page is
                     * held (#236); a reader for a load in progress needs none,
                     * an identity being loaded is never reused */
} hw_elf_cache_reader_t;

/* Signals 1..64; index 0 is unused so the numbering matches Linux. */
/* VIBEOS_HW_NSIG is in arch_hw_internal.h. */

/* SIG_DFL_ADDR is in arch_hw_internal.h. */
/* SIG_IGN_ADDR, HW_TASK_MARK and the HW_TASK_* names are in arch_hw_internal.h. */

extern void vibeos_x86_64_task_enter(vibeos_x86_64_isr_frame_t *task);

/* The crash ring's lock, registered at boot (kernel/diag/crash.c keeps the
 * records; the capture is task_life.c's). */
void hw_crash_init(void);
extern uint64_t g_pml4[512] __attribute__((aligned(4096)));
/* ks_exec_interp_resolved's record (M-163). */
typedef struct {
    int set;
    char path[VIBEOS_PATH_MAX];
    uint64_t node_id;
    const void *mnt;
} hw_exec_interp_t;
/* What one exec works in on this side of ks_exec_enter: the header windows of the
 * program and of its interpreter, and the startup block before it is in its
 * pages. A program the kernel starts takes a lane like any other. */
#define VIBEOS_HW_EXEC_STAGE_BYTES (64u * 1024u)
#define VIBEOS_HW_INTERP_STAGE_BYTES (64u * 1024u)
typedef struct {
    hw_lock_t lock;
    hw_exec_interp_t interp;
    vibeos_path_t interp_walk;
    uint8_t elf[VIBEOS_HW_EXEC_STAGE_BYTES] __attribute__((aligned(16)));
    uint8_t interp_elf[VIBEOS_HW_INTERP_STAGE_BYTES] __attribute__((aligned(16)));
    uint8_t stack_block[(VIBEOS_EXEC_STACK_BLOCK + 4095u) & ~4095u] __attribute__((aligned(16)));
} hw_exec_lane_t;
extern hw_exec_lane_t g_exec_lanes[VIBEOS_EXEC_LANES];
int hw_exec_enter(void);
void hw_exec_leave(int lane);
extern hw_cached_file_t g_cached_files[VIBEOS_HW_CACHE_FILES];
extern uint32_t g_cached_file_count;
int hw_elf_read_cached(void *ctx, uint64_t off, uint32_t len, void *buf);
/* An image placed away from its base (docs/abi/windows.md W2): what each page
 * needs moving by, applied as it is filled. Null, or `moved` zero, for every
 * image that is where it asked to be. The format's own code answers both
 * questions - a PE image's today (pe_load.c) - so the mapper names no format
 * but ELF, its own (W8 step 1). */
typedef struct hw_reloc {
    int moved;
    /* Does the page at `va` have relocations to apply? A page with none and
     * nothing in the file may be left to the fault; one with some may not. */
    int (*page_has)(const struct hw_reloc *r, uint64_t va);
    /* Apply them to the page just filled, reading the image through `read`. */
    int (*fix_page)(const struct hw_reloc *r, vibeos_elf_read_fn read, void *rctx, uint64_t va,
                     uint8_t *page);
    const void *image;
    const uint8_t *relocs;
    uint32_t len;
    /* Pages left to the fault rather than filled here: the personality's
     * fill_image_page makes them, from the file and the image's placement
     * (2026-12-05). The region records the page's place in the image as
     * HW_IMAGE_RVA_TAG | rva in backing_offset - positional, so a split or a
     * merge of regions keeps it right - and image_base is what rva counts from. */
    int lazy;
    uint64_t image_base;
} hw_reloc_t;
#define HW_IMAGE_RVA_TAG (1ull << 62)
int hw_map_elf_image(vibeos_hw_aspace_t *as, vibeos_vma_list_t *vmas,
                            const vibeos_elf_image_t *img, const void *elf,
                            uint32_t file_id, uint64_t file_len, const hw_reloc_t *reloc);
void hw_seed_at_random(uint8_t out[16]);
void hw_drain_dead_kstack(void);
void hw_release_kstack(uint64_t base, uint32_t pages);
extern vibeos_service_supervisor_t g_runtime_supervisor;
extern uint8_t g_runtime_supervisor_ready;
const char *hw_task_state_name(int state);
int hw_task_alloc_guarded(int guarded, int privileged, uint32_t parent_pid,
                                 vibeos_fork_verdict_t *out_verdict);
int hw_task_alloc(void);
extern vibeos_runq_t g_runq;
uint32_t hw_slice_for(int slot);
int hw_pick_next(hw_cpu_t *cpu);
void hw_fpu_restore(const unsigned char *area);
void hw_task_load_cpu_state(int idx, int on_tables);   /* on_tables: its cr3 is loaded already */
void hw_ctx_check(int slot, const char *where);
int hw_on_task_stack(int slot, uint64_t rsp);
int hw_may_switch_here(void);
int hw_aspace_still_shared(int me);
void hw_dump_vanished(uint64_t va);
int hw_task_adopt_kernel(void);
int hw_task_create_idle(hw_cpu_t *cpu);
int hw_task_spawn_user(const unsigned char *elf, uint64_t len,
                              const char *const *argv);
int hw_task_describe(uint32_t slot, vibeos_task_desc_t *out);
uint32_t hw_fault_signal(uint64_t vector);
int hw_ptimer_fire(const vibeos_ptimer_fire_t *f);
void hw_power_button_tick(void);
void hw_ptimer_charge_current(int slot, int user);
int hw_fault_to_handler(vibeos_x86_64_isr_frame_t *frame, uint64_t fault_address);
void hw_fault_kill_current_user(const vibeos_x86_64_isr_frame_t *frame,
                                       uint64_t fault_address);

/* Who a task is, for the code that is not the context switch (defined in task_life.c). */
uint32_t hw_task_pid_of(const hw_task_t *t);
uint32_t hw_task_pgid_of(const hw_task_t *t);
int hw_task_is_user_of(const hw_task_t *t);
void hw_task_set_service(int slot, uint32_t service_id);

/* ---- the memory bridge (mm_bridge.c) ----------------------------------------
 * What crosses between it and arch_hw.c. Everything else in it is its own. */
/* The counters live in one structure now (plan phase P0), so the console, the
 * boot gate and a panic all read the same numbers. The names below keep the
 * call sites unchanged - there are about forty - while there is exactly one
 * place holding the values. */
#define g_cow_shared      (vibeos_mm_stats()->cow_shared)
#define g_cow_copied      (vibeos_mm_stats()->cow_copied)
#define g_tlb_shootdowns  (vibeos_mm_stats()->tlb_shootdowns)
#define g_tlb_acks        (vibeos_mm_stats()->tlb_acks)
#define g_untracked_frees (vibeos_mm_stats()->frames_leaked)
extern int g_apic_mode;
extern uint32_t g_cpu_online_count;
extern volatile uint32_t g_tlb_flush_live;
extern uint64_t g_cow_copy_changed;
extern uint64_t g_cow_resolved;
int hw_handle_cow_fault(uint64_t fault_va, uint64_t error_code, uint64_t rip, int *major);
int hw_demand_file_fill(const vibeos_abi_t *abi, const vibeos_mm_t *mm, vibeos_hw_aspace_t *as,
                        const vibeos_vma_t *region, uint64_t page_va);
/* The page at `va` back from swap: 0, or -1 with the entry as it was. */
int hw_swap_bring_in(vibeos_vmspace_t *sv, uint64_t va);
#define PTE_PS      0x080ull            /* 2 MiB page at PD level */
#define hw_free_page(p) hw_free_page_why((p), __func__)
#define VIBEOS_HW_LOCK_SPIN_LIMIT 400000000ull
void *hw_alloc_pages_contig(uint32_t count);
/* The PCI functions on the machine, read once by the first driver to ask
 * (pci.c, #163): where each is, its vendor and device (`id`, offset 0) and
 * its class word (offset 8). */
#define HW_PCI_MAX 64u
typedef struct {
    uint8_t bus, dev, fn;
    uint32_t id, cls;
} hw_pci_fn_t;
uint32_t hw_pci_count(void);
const hw_pci_fn_t *hw_pci_at(uint32_t i);
/* Configuration space: in memory where the firmware's MCFG says it is and it
 * answers as the ports do (M-205); otherwise through 0xCF8/0xCFC, which is two
 * port accesses with one shared address register between them, so every driver
 * goes through these, under one lock, or two cores interleave and one reads
 * the other's register. */
uint32_t hw_pci_cfg_read(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t off);
void hw_pci_cfg_write(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t off, uint32_t val);
void *hw_alloc_pages_contig_unzeroed(uint32_t count);   /* every byte written first (#164) */
void hw_enable_paging(void);
void hw_enable_nx(void);            /* EFER.NXE, before any table that says no-execute */
void hw_trampoline_open(void);      /* around starting the other cores (M-207) */
void hw_trampoline_close(int all_up);
void hw_kernel_map_report(void);    /* one line, the gate's */
void hw_pmm_bringup(const vibeos_boot_info_t *boot_info);
void hw_firmware_memory_give(const vibeos_boot_info_t *boot_info);
void hw_tlbq_help_quiesce(void);
void hw_random_tick(void);   /* every core's timer interrupt: jitter into the random pool */
void hw_tlbq_selftest(void);
extern int g_frame_layer_ready;
extern vibeos_pmm_t g_hw_pmm;
extern uint32_t g_last_destroy_cpu;
extern uint64_t g_last_destroy_pml4;
extern const char *g_last_destroy_why;
extern hw_cpu_t g_cpus[VIBEOS_HW_MAX_CPUS];
extern hw_lock_t g_mm_lock;

/* ---- the context switch (task_switch.c) -----------------------------------
 * What crosses between it and arch_hw.c. */
/* One hot path's count, cycles and fastest traversal (core plan C0). */
typedef struct {
    uint64_t count;
    uint64_t cycles;
    /* The fastest traversal seen, and the only one of these three that is a
     * baseline.
     *
     * The mean is not: a syscall that blocks is timed across the block, so on
     * the first measured boot it read 46 million cycles per syscall and was
     * reporting how long waitpid waited rather than what dispatch costs. That
     * number would have moved with anything that changed scheduling, which is
     * the opposite of what a performance ratchet is for.
     *
     * The minimum cannot be inflated by a blocked task, and an added lookup or
     * lock on the path moves it. Both are kept: the mean is still worth reading
     * next to the minimum, because the two diverging is itself information. */
    uint64_t min;
} hw_perf_t;
void hw_schedule(vibeos_x86_64_isr_frame_t *frame);
void hw_set_kernel_stack(uint64_t top);
int hw_task_runnable(void *ctx, uint32_t slot, uint32_t cpu);
int hw_task_may_run_on(void *ctx, uint32_t slot, uint32_t cpu);
uint32_t hw_task_slots(void);
extern volatile uint64_t g_relrace_rip;
extern volatile int g_relrace_curcpu;
extern volatile int g_relrace_relcpu;
extern volatile int g_relrace_slot;
extern hw_perf_t g_perf_switch;
extern volatile int g_sched_running;

/* ---- application processors (smp.c) ------------------------------------------
 * What crosses between it and arch_hw.c. */
#define VIBEOS_HW_IRQ_TIMER 32u
void hw_apic_bringup(const vibeos_boot_info_t *boot_info);
int hw_smp_bringup(void);
extern uint8_t g_ap_boot_stack[VIBEOS_HW_MAX_CPUS][16384] __attribute__((aligned(16)));
void hw_enable_syscall(void);
void hw_cr0_setup(void);
void hw_load_gdt(uint32_t cpu_index);
void hw_load_idt_only(void);

/* ---- starting userland (userland.c) ------------------------------------------
 * What crosses between it and arch_hw.c. */
extern const vibeos_boot_info_t *g_saved_boot_info;
extern int g_boot_slot;
/* The keyboard's layout (keyboard.c), made `set` first unless that is negative. */
uint32_t hw_keyboard_layout(int set);
extern volatile uint64_t g_device_stray_irqs;
extern uint8_t g_disk_init_elf[65536] __attribute__((aligned(16)));
extern long g_disk_init_len;
extern uint64_t g_gui_back_base;
extern uint64_t g_gui_back_end;
extern uint64_t g_gui_back_lost;
extern uint64_t g_gui_back_shared;
extern volatile uint64_t g_input_irq_wakes;
extern hw_perf_t g_perf_fault;
extern hw_perf_t g_perf_syscall;

/* ---- the machine's diagnostics (diagnostics.c) -------------------------------
 * What crosses between it and arch_hw.c. */
extern volatile int g_panicked;
void hw_backtrace(uint64_t rbp, uint64_t rip);
void hw_klog_init(void);
void hw_lock_deadlock(hw_lock_t *lock, const char *waiter, const char *holder, int holder_cpu);
void hw_panic_cpu_summary(void);

/* ---- the network bring-up (net_bringup.c) ------------------------------------
 * What crosses between it and arch_hw.c. */
void hw_net_bringup(void);
void hw_net_pump(void);
/* Say the lease, once there is one: 1 when it has been said, now or before. Not
 * from an interrupt. */
int hw_net_report_lease(void);

#endif
