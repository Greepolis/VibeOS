/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef VIBEOS_KSVC_FAKE_H
#define VIBEOS_KSVC_FAKE_H

/* A kernel for syscall handlers to run on in a host test.
 *
 * The other implementation of include/vibeos/ksvc.h: the architecture's is
 * kernel/arch/x86_64/ksvc.c. Written for the Linux handlers (docs/abi/ A2) and
 * for whichever personality comes next - nothing in it knows Linux except that
 * a syscall is entered through a function the personality names.
 *
 * What it models, and how a test drives it:
 *
 *   - a task table (the portable task layer's, really) with user tasks made by
 *     kf_spawn, each with its own process state and image; kf_set_current picks
 *     which one is "running";
 *   - user memory: a host arena whose addresses are user addresses. A range
 *     outside it is refused by ks_user_ok, and kf_fault makes part of it fault
 *     in vibeos_uaccess_copy - which is a sibling thread's munmap arriving
 *     between the check and the copy;
 *   - anything that would not return - a wait with nobody to wake it, an exit,
 *     a panic - returns to the test instead, through kf_call's result;
 *   - a filesystem of a few files in memory, a network stack whose frames are
 *     captured, and the console captured as text.
 *
 * Every call into a handler goes through kf_call, which sets up the escape. */

#include <stdint.h>
#include "vibeos/ksvc.h"

#define KF_SLOTS 32u
#define KF_USER_BYTES (256u * 1024u)

/* How kf_call ended, beside the handler's own return value. */
typedef enum {
    KF_RETURNED = 0,
    KF_BLOCKED,        /* waited with nothing that could ever wake it */
    KF_EXITED,         /* ks_task_exit / ks_task_exit_group */
    KF_PANICKED
} kf_outcome_t;

/* What a handler saw of its registers: enough for the calls that read or write
 * them (fork, execve, the signal frame). */
struct ks_regs {
    uint64_t ip, sp, ret, arg0, arg1, arg2, flags;
    uint64_t other[10];   /* r8-r15, rbp, rbx: carried, never looked at */
    uint64_t rcx;         /* the first argument of the Windows convention: what
                           * an NT entry into ntdll is marked by (W5 step 4) */
};

/* The fake's vector registers: what ks_fpu_save writes out and ks_fpu_restore
 * reads back. */
extern unsigned char g_kf_fpu[832];
extern uint64_t g_kf_xstate;   /* how much of it this processor has: 512, or 832 with AVX */
extern uint8_t g_kf_palette[48];   /* the screen's colours */
extern int g_kf_no_screen;
#define KF_SCREEN_W 100u
#define KF_SCREEN_H 60u
extern uint32_t g_kf_screen[KF_SCREEN_H][KF_SCREEN_W];   /* what a program drew */
extern int g_kf_lent;   /* the console is off the screen */
extern int g_kf_power;   /* what ks_power was last asked, -1 for nothing */
struct ks_regs *kf_task_regs(int slot);   /* a suspended task's user registers */
/* Why a pending signal was raised, as the fake keeps it. */
const vibeos_siginfo_t *kf_siginfo(int slot, uint32_t sig);

typedef long (*kf_entry_t)(struct ks_regs *frame, uint64_t nr, const uint64_t a[6]);

void kf_reset(void);
/* The fake's two disks (ks_disk_*): vda busy, as the boot disk is, vdb free;
 * KF_DISK_SECTORS each. Their bytes, for a test to arrange and to read back,
 * and how many flushes each has had. */
int kf_disk_read_cb(void *ctx, uint64_t lba, void *buf);
int kf_disk_write_cb(void *ctx, uint64_t lba, const void *buf);
#define KF_DISK_SECTORS 160u   /* room for a GPT and two partitions (F4 step 2) */
uint8_t *kf_disk(uint32_t i);
void kf_disk_set_busy(int busy);   /* the kernel takes a disk into use */
void kf_disk_range_reset(void);
uint32_t kf_disk_flushes(uint32_t i);
uint32_t kf_disk_cut_armed(uint32_t i);
/* Kernel stacks allocated and not freed (#141). */
int kf_kstacks(void);
int kf_spawn(uint32_t pid, uint32_t sid);           /* a user task; its slot   */
/* The page at `va` in `slot`'s space is frame `frame`, mapped MAP_SHARED: what
 * ks_pageinfo reports for it. A negative slot forgets them all. */
void kf_share_page(int slot, uint64_t va, uint64_t frame);
/* A page at `va` that is present and not the program's - the kernel's identity
 * map under a Linux program's low window - with a first word to leak (M-265);
 * 0 for none. */
void kf_kernel_page(uint64_t va);
void kf_set_current(int slot);
/* How many membarrier barriers the Linux layer asked for, private or global. */
uint32_t kf_membarriers(int global);
/* The user stack a new task was told to start on (clone's stack argument). */
uint64_t kf_user_sp(int slot);
/* Whether the last exit was ks_task_exit_group - a process - or a thread's. */
int kf_exit_was_group(void);
/* Where ks_task_start_win64 started `slot`: ip, sp, rcx, rdx, r8. */
const uint64_t *kf_task_start(int slot);
/* The signal the last whole-process kill carried, and forget it (0: none). */
uint32_t kf_kill_group_signal(void);

/* User memory. kf_ualloc hands out user addresses in the arena (zeroed). */
uint64_t kf_ualloc(uint64_t len);
void *kf_uptr(uint64_t uaddr);
void kf_fault(uint64_t uaddr, uint64_t len);        /* this range now faults   */
void kf_fault_later(uint32_t copies);               /* after so many it lets by */

/* The user stack pointer the next call arrives with (then back to 0). */
void kf_next_sp(uint64_t sp);

/* How many times the kernel has told the waiting cores to look again. */
uint32_t kf_marks(void);   /* looks taken by waits for an event */
uint32_t kf_wakes(void);
uint64_t kf_last_name(void);   /* of the last object said to have changed by name */
/* Once: something changes after a wait's look, as it asks about signals. */
void kf_wake_after_look(void);
uint32_t kf_waits_cut(void);   /* waits that ended before they began, for a change since the mark */

/* Call `entry` as the current task. `out` receives the outcome. */
long kf_call(kf_entry_t entry, uint64_t nr, uint64_t a0, uint64_t a1, uint64_t a2,
             uint64_t a3, uint64_t a4, uint64_t a5, kf_outcome_t *out);

/* The filesystem: files and directories by absolute path. */
void kf_fs_add(const char *path, const void *data, uint32_t len, int is_dir);
/* The mode the root filesystem was last asked to create a file with: the
 * fake keeps no modes, and M-288's test needs to see the umask applied. */
uint32_t kf_fs_last_create_mode(void);
/* The next create of `path` finds it made by somebody else first (M-257):
 * the file appears, and that create answers EEXIST. */
void kf_fs_race_create(const char *path);

/* The network: up, with this address, and a peer whose ARP entry is known.
 * Frames the stack transmits are counted and the last one kept. */
void kf_net_up(uint32_t ip, uint32_t peer_ip);
void kf_net_deliver_udp(uint32_t src_ip, uint16_t sport, uint16_t dport,
                        const void *payload, uint32_t len);
void kf_after_take(void (*fn)(int slot));   /* run once, when a signal has just been taken */
void kf_net_refuse(uint32_t frames);   /* the card is full for so many */
uint32_t kf_net_tx_count(void);
uint32_t kf_page_allocs(void);
uint32_t kf_net_udp_sent(uint32_t *last_payload_len);

/* What was written to the console, and how many lock/unlock calls did not pair. */
const char *kf_console(void);
/* Read and write memory a handler mapped (mmap, brk) - through the current
 * task's page tables, as a program would reach it. 0, or -1 if the address is
 * not mapped, or not writable for a poke. */
int kf_peek(uint64_t va, void *out, uint64_t n);
int kf_poke(uint64_t va, const void *in, uint64_t n);

/* Type at the console: the bytes wait in the keyboard's queue until read. */
void kf_type(const char *s);
void kf_set_orphaned_pgid(uint32_t pgid);
/* Added to /proc/meminfo's total, so a test can change a file's length. */
void kf_set_mem_extra(uint64_t kb);
int kf_lock_imbalance(void);
/* Copies to or from user memory made under the caller's mm lock: must be 0. */
uint32_t kf_uaccess_under_mm(void);
uint32_t kf_breaths(void);   /* how often a long walk stopped for the machine (ks_breathe) */
/* Run `fn` once, right after the next release of an address-space lock. */
void kf_on_mm_unlock(void (*fn)(vibeos_procstate_t *ps));
/* Run `fn` once, right after the next release of the scheduler's lock: the
 * moment a slot found under that lock can change hands on the machine. */
void kf_on_sched_unlock(void (*fn)(void));
void kf_on_wait(void (*fn)(void));
/* A slot's tenancy moves on: what an exit and a reuse do to its sequence. */
void kf_retire(int slot);
void kf_abi(const vibeos_abi_t *abi);   /* what every task is, 0 for Linux */
uint64_t kf_exit_code(void);
/* The current task runs for `ticks`, in user mode (user != 0) or in the kernel. */
void kf_cpu(uint32_t ticks, int user);
/* The frame the last call returned with: where it resumes (rt_sigreturn). */
const struct ks_regs *kf_last_frame(void);
struct ks_regs *kf_last_frame_mut(void);   /* to hand to a fault, as the machine would */
const char *kf_panic_reason(void);
uint32_t kf_illegal_transitions(void);

#endif
