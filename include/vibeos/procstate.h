/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef VIBEOS_PROCSTATE_H
#define VIBEOS_PROCSTATE_H

/* What a process is, as distinct from the machine that runs it.
 *
 * These three structures lived in kernel/arch/x86_64/arch_hw_internal.h, and that
 * was the reason the Linux syscall handlers had to include the architecture's
 * private header: a handler that reads a signal disposition or claims a
 * descriptor holds one of these. None of them is x86-64. A lock is a word and an
 * owner; a process's state is its program break, its regions, its dispositions
 * and its descriptor table; an image is where a program was loaded and where it
 * starts. What *is* x86-64 - taking the lock with interrupts masked, walking the
 * tables `root` names - stays behind the functions that act on them
 * (kernel/abi/linux/linux_kernel.h, docs/abi/ phase A2).
 *
 * The architecture keeps its old names for them (hw_lock_t, hw_procstate_t,
 * hw_proc_t) as typedefs, so the move changed no line of arch code. */

#include <stdint.h>
#include "vibeos/fdtable.h"
#include "vibeos/vma.h"
#include "vibeos/path.h"
#include "vibeos/cred.h"

/* Signals 1..64; index 0 is unused so the numbering matches Linux. */
#define VIBEOS_NSIG 65

/* Resource limits (docs/abi/ L2 step 4): what a process may use, soft and
 * hard. Numbered as Linux numbers them, which is the first personality's and
 * is compared with its headers (linux_layout_tests.c); the ones the kernel
 * enforces are named, the rest are kept and reported. */
#define VIBEOS_RLIM_CPU     0u    /* CPU seconds: SIGXCPU at soft, SIGKILL at hard */
#define VIBEOS_RLIM_FSIZE   1u    /* largest file a write may make: SIGXFSZ, EFBIG */
#define VIBEOS_RLIM_DATA    2u    /* the heap brk may grow                          */
#define VIBEOS_RLIM_STACK   3u    /* how far the stack may grow from its top        */
#define VIBEOS_RLIM_RSS     5u    /* kept and reported: /proc's rsslim              */
#define VIBEOS_RLIM_NPROC   6u    /* tasks one user may have                         */
#define VIBEOS_RLIM_NOFILE  7u    /* descriptors: the table's own limit             */
#define VIBEOS_RLIM_MEMLOCK 8u    /* bytes a process may lock, unless it is root   */
#define VIBEOS_RLIM_AS      9u    /* bytes of address space it may describe         */
#define VIBEOS_RLIM_NICE    13u   /* how far an unprivileged process may lower nice */
#define VIBEOS_RLIM_COUNT   16u
#define VIBEOS_RLIM_INFINITY 0xFFFFFFFFFFFFFFFFull

typedef struct vibeos_lock {
    volatile int locked;
    uint64_t flags;   /* caller's RFLAGS, restored on release */
    /* Who holds it, for when nobody lets go.
     *
     * A spin loop that never gives up turns a deadlock into silence, and
     * silence is the most expensive failure this project has: the machine
     * stops, the log stops, and the evidence is a wedge report naming whatever
     * static function happened to precede the address. Two of those cost days.
     *
     * These are written after the lock is taken and cleared before it is
     * released, so the bound below can say which lock, whose it is, and what
     * they were doing - which turns a wedge into a panic with a name. */
    volatile int owner_cpu;
    const char *volatile owner_fn;
} vibeos_lock_t;

/* The root of an address space's page tables. Opaque above the architecture:
 * portable code passes it to the functions that walk it and never reads it. */
typedef struct vibeos_hw_aspace {
    uint64_t *pml4;
} vibeos_hw_aspace_t;

/* A loaded program: where it lives and where it starts. */
typedef struct vibeos_image {
    vibeos_hw_aspace_t as;
    uint64_t entry;
    /* Where the interpreter was mapped, or 0 for a program that has none.
     * The interpreter relocates itself from this, so it is not a diagnostic:
     * without it a dynamic program faults on its first relocation. */
    uint64_t interp_base;
    /* The program break, the mapping cursor and the region list used to live
     * here, and clone copied them along with the rest of this struct - so every
     * thread had its own. They belong to the process and live in
     * vibeos_procstate_t now. */
    uint64_t user_sp;   /* entry rsp, atop the startup block */
    /* What execve was given. A program that wants to find itself reads
     * /proc/self/exe, and answering from the real path is the difference
     * between a correct answer and a plausible one. */
    char exe_path[VIBEOS_PATH_MAX];
    /* What execve was given as arguments, each ended by a NUL, cut at the
     * size of this field: /proc/<pid>/cmdline (L2 step 6). Linux reads it out
     * of the process's own memory; a copy is enough for ps, and a program
     * cannot reach into it to change what it says. */
    char cmdline[256];
    uint32_t cmdline_len;
    /* The personality the image speaks, which exec binds to the task: 0 is
     * Linux, the ABI every ELF program here is built for; a PE image is NT's
     * (docs/abi/windows.md W1). And what an NT image's first thread starts
     * with: the PEB in its first argument register, the TEB as its %gs base.
     * All three are zero for an ELF image - cleared by the function that builds
     * an image, as interp_base is, because a field written on one path and read
     * on all of them leaks whatever was there. */
    const struct vibeos_abi *abi;
    uint64_t start_arg;
    uint64_t gs_base;
} vibeos_image_t;

/* What belongs to a process rather than to one of its threads.
 *
 * Referenced, never copied: fork and exec create one, a thread takes a
 * reference, and exit gives it back. See g_procstate in the architecture for
 * the five defects that copying produced. */
/* The bookkeeping of one address space: its regions, the lock that orders
 * changes to them, the break and the mapping cursor (M-100, docs/abi/
 * windows.md W3 step 7).
 *
 * Its own object, counted, because more than one process can run on one
 * address space: clone(CLONE_VM) without CLONE_THREAD - vfork, posix_spawn -
 * gives the child a process state of its own on its parent's page tables.
 * These fields used to live in the process state, so such a child had a copy
 * of the region list and a lock of its own: a mapping one made was not in the
 * other's list, which could then map over it, under a different lock.
 * Threads share the process state and so this; a CLONE_VM child shares this
 * alone; fork and exec make a new one. */
/* Distinct files one address space has private mappings of at once: a
 * program with many shared libraries maps one each, and 64 was reachable
 * (M-324). A slot is given back when no region names its file any more. */
#define VIBEOS_MM_MAPPED_FILES 256u
/* Positional, as an image's HW_IMAGE_RVA_TAG (bit 62) is: a split or a merge
 * adds to the offset and keeps the bit. */
#define VIBEOS_MM_MAPPED_TAG (1ull << 61)

typedef struct vibeos_mm {
    volatile uint32_t refs;      /* process states pointing here; 0 = free   */
    volatile uint32_t mm_busy;   /* one address-space mutation at a time; the */
                                 /* holder's task slot plus one, 0 when free:  */
                                 /* brk, and fork's walk of this process      */
    uint64_t brk_cur;            /* current program break                    */
    volatile uint64_t mmap_cur;  /* next anonymous address, claimed by CAS   */
    /* What this process asked for, as opposed to what happens to be mapped.
     * munmap and mprotect consult this; the page tables are the consequence,
     * not the record. See kernel/mm/vma.c. */
    vibeos_vma_list_t vmas;
    /* mlockall(MCL_FUTURE) (M-104): every mapping made from now on is locked
     * as it is made. Not inherited by a child and forgotten by exec, as on
     * Linux - both make a new address space. Under the mm lock. */
    uint32_t mlock_future;
    /* The files private file mappings were made from (#74), each held while
     * a region may still name it: MADV_DONTNEED reads a discarded page back
     * from its file, as Linux does, so the region has to say which file and
     * where. A region names one by slot plus one in backing_id, with
     * VIBEOS_MM_MAPPED_TAG in its backing_offset. A slot no region names is
     * given back when the table is full; all are given back with the address
     * space, and fork takes a reference to each for the child. Under the mm
     * lock. */
    vibeos_file_t *mapped[VIBEOS_MM_MAPPED_FILES];
} vibeos_mm_t;

typedef struct vibeos_procstate {
    volatile uint32_t refs;      /* tasks pointing here; 0 means free        */
    vibeos_mm_t *mm;             /* the address space's bookkeeping, above   */
    uint64_t sig_handler[VIBEOS_NSIG];
    uint64_t sig_restorer[VIBEOS_NSIG];
    uint64_t sig_flags[VIBEOS_NSIG];
    uint64_t sig_mask[VIBEOS_NSIG];
    /* exit_group: claimed by the first caller, whose code the leader reports. */
    volatile uint32_t exit_group_claimed;
    volatile uint32_t exit_group;
    uint64_t exit_group_code;
    /* The signal that ended the group, or 0 for exit_group: what every thread
     * leaves as its wait status (docs/abi/ L6 step 4). */
    uint32_t exit_group_signal;
    /* Open files: the table (fd 3 up) and what 0, 1 and 2 are redirected to.
     * The process's, like everything above: every thread of it sees one table,
     * which is what CLONE_FILES means and what a C library asks for. Each
     * thread used to get a copy at clone, so a descriptor one thread opened did
     * not exist in the others, and a close in one left the rest holding it.
     *
     * files_lock serialises the changes to *which* descriptors exist - claim,
     * close, dup2, and the copies fork and exec take - so two threads opening
     * at once cannot be handed one slot. It is not held across I/O: two threads
     * reading one descriptor at the same moment share its position without
     * ordering, which is a difference from Linux recorded here rather than
     * hidden.
     *
     * files_users counts the threads still using the table, apart from refs:
     * the table is closed by the thread that brings it to zero, before that
     * thread switches away, while refs outlives it (exit gives the process
     * reference back only after the switch). */
    vibeos_fdtable_t files;
    vibeos_lock_t files_lock;
    volatile uint32_t files_users;
    /* Where relative paths start, and above what ".." cannot climb (docs/abi/
     * A4). Absolute and normal, both "/" for a process nobody changed. The
     * process's, like the descriptors: every thread sees one working directory,
     * which is what CLONE_FS means - and fork and exec carry them over. Read
     * and written under files_lock, so a chdir in one thread cannot hand
     * another half a path. */
    char cwd[VIBEOS_PATH_MAX];
    /* Which directory that was when it was entered: another one made at its
     * path since is not where this process works (issue #181). Node 0 is not
     * known, and not asked about. Carried by fork and exec with the path. */
    vibeos_fsmount_t *cwd_mnt;
    uint64_t cwd_node;
    uint32_t cwd_gen;
    char root[VIBEOS_PATH_MAX];
    /* The permission bits a created file does not get (L1). Under files_lock,
     * inherited by fork and exec like the two paths above. */
    uint32_t umask;
    /* Who the process is (docs/abi/ L2). All zero - root - for a process nobody
     * changed, which is what a state cleared before use starts as. The
     * process's, under files_lock like the paths above; fork copies it and exec
     * keeps it. Linux keeps credentials per thread and its C libraries change
     * every thread's together; here there is one copy, which is what that
     * amounts to. */
    vibeos_cred_t cred;
    /* CPU ticks of the children this process has reaped: times()'s cutime
     * (docs/abi/ L2 step 3). Kept across exec, as Linux keeps it. */
    uint64_t cpu_children;
    uint64_t ucpu_children;   /* of those, in user code: cstime is the rest */
    uint64_t ev_children[4];  /* and what happened to them, by VIBEOS_EV_* */
    /* Limits, soft and hard (VIBEOS_RLIM_*), and the execution domain a
     * program asked for with personality(). A child has its parent's; exec
     * keeps them. Under files_lock. */
    uint64_t rlim_cur[VIBEOS_RLIM_COUNT];
    uint64_t rlim_max[VIBEOS_RLIM_COUNT];
    uint32_t personality;
    /* membarrier's registrations (docs/abi/ L6 step 2): the commands a
     * process said it will use, as Linux keeps them with its memory. A child
     * starts with none and an exec forgets them - both start a new state. */
    uint32_t membarrier_reg;
} vibeos_procstate_t;

/* The mapped-file table of an address space (#74): every reference given
 * back, for the last holder of the address space; and a copy for a forked
 * child's, each file referenced again. In kernel/fs/file.c. */
void vibeos_mm_files_clear(vibeos_mm_t *m);
void vibeos_mm_files_copy(vibeos_mm_t *dst, const vibeos_mm_t *src);

/* kernel/abi/files/moved.c. A slot's state held (0: none, or being let go);
 * under the scheduler's lock, given back with ks_procstate_put. */
vibeos_procstate_t *vibeos_ps_hold(int slot);

/* Before a rename: does every working directory, root and open description
 * inside `from` still fit under `to`? And after it: they follow. */
int vibeos_paths_fit(const char *from, const char *to);
void vibeos_paths_moved(const char *from, const char *to);

#endif
