/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef VIBEOS_ABI_NT_H
#define VIBEOS_ABI_NT_H

/* The NT personality's registry (docs/abi/windows.md W1): every service in
 * kernel/abi/nt_services.def, and the rows that implement some of them.
 *
 * The counterpart of abi_linux.h, with one difference that matters: the
 * numbers are ours (the .def's order), so there is no foreign numbering to
 * honour and no number without a service. A number past the table is not a
 * service at all - Windows answers STATUS_INVALID_SYSTEM_SERVICE for that. */

#include <stdint.h>

#include "vibeos/abi.h"

typedef enum {
    VIBEOS_NT_DONE = 0,
    VIBEOS_NT_PARTIAL = 1,
    VIBEOS_NT_MISSING = 2,
    VIBEOS_NT_REFUSED = 3
} vibeos_nt_state_t;

typedef struct {
    uint32_t nr;
    const char *name;
    uint32_t args;            /* how many: four in registers, the rest on the stack */
    vibeos_nt_state_t state;
    const char *step;         /* W1..W7, REG, SEC, NO */
} vibeos_nt_service_t;

/* The numbers, by name: VIBEOS_NT_NR_NtWriteFile and so on. */
enum {
#define NT(nr, name, args, state, step) VIBEOS_NT_NR_##name = (nr),
#include "../../kernel/abi/nt_services.def"
#undef NT
    VIBEOS_NT_SERVICES
};

/* The most arguments any service takes; vibeos_call_t holds this many. */
#define VIBEOS_NT_MAX_ARGS 16u

/* Windows' answer for a number that names no service. */
#define VIBEOS_STATUS_INVALID_SYSTEM_SERVICE 0xC000001Cu

const vibeos_nt_service_t *vibeos_nt_service(uint64_t nr);   /* 0 past the table */

/* The personality: bound to a task by exec of a PE image. */
const vibeos_abi_t *vibeos_abi_nt(void);

/* Rows, registered once at boot as the Linux tables are. A number claimed
 * twice, past the table, or a pointer descriptor naming an argument the service
 * does not take is refused. */
int vibeos_abi_nt_register(const vibeos_row_t *rows, uint32_t count);
void vibeos_abi_nt_reset(void);   /* boot and tests */

/* Every DONE or PARTIAL service has a row and no other does: the first number
 * for which that is false, or VIBEOS_NT_SERVICES when the two agree. */
uint32_t vibeos_abi_nt_disagreement(void);

/* The services: the architecture's entry hands over the number, the four
 * register arguments in a[0..3] (r10, rdx, r8, r9 on x86-64) and the frame,
 * whose stack pointer is where the rest are. NTSTATUS, zero-extended. */
struct ks_regs;
long nt_syscall(struct ks_regs *frame, uint64_t nr, const uint64_t a[6]);
void vibeos_nt_abi_init(void);

/* ---- what a process finds in its own memory when it starts -------------------
 *
 * Pages the loader maps read-write at a fixed address: the PEB, the first
 * thread's TEB, and the process parameters with their strings and the
 * environment, as many pages as those take. Built here,
 * portably, into pages the caller has zeroed and will map; every pointer stored
 * in them is the user address the program will see. */
#define VIBEOS_NT_BLOCK_PEB 0x0000u      /* one page                         */
#define VIBEOS_NT_BLOCK_TEB 0x1000u      /* two pages: x64's TEB is 0x1838   */
#define VIBEOS_NT_BLOCK_PARAMS 0x3000u   /* the rest: fields, then strings   */
/* At most: an exec's arguments and environment, 64 KiB each, in UTF-16. */
#define VIBEOS_NT_BLOCK_PAGES 80u

/* What a Windows program that starts another hands it, and an exec has no
 * place for, crosses as entries at the head of the environment. The first says
 * which process it is meant for: a Linux program in between hands its
 * environment on to whatever it starts. None of them reaches the program. */
#define VIBEOS_NT_CARRY "=VibeOS:"
#define VIBEOS_NT_CARRY_FOR 'f'          /* the pid, eight hex digits        */
#define VIBEOS_NT_CARRY_LINE 'c'         /* the command line as written      */
#define VIBEOS_NT_CARRY_DIR 'p'          /* the current directory            */
#define VIBEOS_NT_CARRY_TITLE 't'
#define VIBEOS_NT_CARRY_DESKTOP 'd'
#define VIBEOS_NT_CARRY_SHELL 's'
#define VIBEOS_NT_CARRY_WINDOW 'w'       /* StartingX to ShowWindowFlags     */

typedef struct {
    uint64_t image_base;      /* the program, as PEB.ImageBaseAddress          */
    uint64_t stack_base;      /* the top of the first thread's stack           */
    uint64_t stack_limit;     /* the lowest address of it committed            */
    uint64_t stack_low;       /* and the lowest it may grow to                 */
    uint32_t pid, tid;
    uint32_t processors;
    uint64_t std_handle[3];   /* input, output, error                          */
    const char *image_path;   /* as exec was given it                          */
    const char *const *argv;  /* joined into the command line, if none came    */
    const char *const *envp;  /* may be null; the environment, when a Windows
                               * program made this process (VIBEOS_NT_CARRY)   */
} vibeos_nt_start_t;

/* How many pages the blocks take for `s`, or 0 if more than there are. */
uint32_t vibeos_nt_block_pages(const vibeos_nt_start_t *s);

/* 0, or -1 if the strings do not fit in the `n` pages. `pages` are the kernel's
 * pointers to them, in order; `base` is where the first will be mapped. */
int vibeos_nt_build_blocks(uint8_t *const *pages, uint32_t n, uint64_t base, const vibeos_nt_start_t *s);

/* The counts the boot reports: services asked for that are not written yet,
 * services refused by decision, and the last of the first kind. */
extern volatile uint64_t g_nt_unimplemented;
extern volatile uint64_t g_nt_refused;
extern volatile uint64_t g_nt_last_nr;

/* A fault in ring 3 of an NT task (docs/abi/windows.md W5 step 5): the
 * exception's record and context on the thread's stack and the thread sent
 * into ntdll's dispatcher. 1 if it was, 0 if the stack would not take it -
 * the caller then ends the process. */
struct ks_regs;
struct vibeos_siginfo;
int vibeos_nt_fault(struct ks_regs *frame, const struct vibeos_siginfo *why);

/* Beside the protection an allocation was made with, above every PAGE_* bit:
 * the allocation is an image's. Its .bss has no file behind it and is a view
 * all the same. */
#define VIBEOS_NT_ALLOC_IMAGE 0x10000000u
/* A view of a section with no file under it, which may be committed again. */
#define VIBEOS_NT_ALLOC_MEMORY_VIEW 0x08000000u

/* A thread of an NT task is ending, by whatever path: every mutant it owns
 * is abandoned, so the next waiter gets it with STATUS_ABANDONED (#147). */
void vibeos_nt_thread_exit(int slot);

/* The command line's and environment's conversion to UTF-8 in process
 * creation, alone: bytes written to `out`, the NUL included, or -1. For the
 * host tests (#144). */
long vibeos_nt_spawn_utf8(uint64_t u, uint32_t n, uint8_t *out, uint32_t cap);

/* A command line split into arguments, in place. */
uint32_t vibeos_nt_spawn_split(uint8_t *b, uint32_t from, uint32_t *args, uint32_t max);

#endif
