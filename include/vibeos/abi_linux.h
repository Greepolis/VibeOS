/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef VIBEOS_ABI_LINUX_H
#define VIBEOS_ABI_LINUX_H

/* What the Linux ABI needs to name that is not a syscall row.
 *
 * Each implemented number is in the row that also names its handler (the files
 * under kernel/abi/linux, via LINUX_DEFINE_SYSCALLS). Every number, implemented
 * or not, is in the registry below. The two at 1000 and above are VibeOS's own
 * and deliberately outside the Linux number space, so they can never collide
 * with a real syscall implemented later. */

/* Linux errno values, returned to user space negated. */
#define VIBEOS_EPERM   1
#define VIBEOS_ENOENT  2
#define VIBEOS_ESRCH   3
#define VIBEOS_EINTR   4
#define VIBEOS_EIO     5
#define VIBEOS_ENXIO   6
#define VIBEOS_E2BIG   7
#define VIBEOS_ENOEXEC 8
#define VIBEOS_EBADF   9
#define VIBEOS_ECHILD 10
#define VIBEOS_EAGAIN 11
#define VIBEOS_ENOMEM 12
#define VIBEOS_EACCES 13
#define VIBEOS_EFAULT 14
#define VIBEOS_EBUSY  16
#define VIBEOS_EEXIST 17
#define VIBEOS_EXDEV  18
#define VIBEOS_ENODEV 19
#define VIBEOS_ENOTDIR 20
#define VIBEOS_EISDIR 21
#define VIBEOS_EINVAL 22
#define VIBEOS_ENFILE 23
#define VIBEOS_EMFILE 24
#define VIBEOS_ENOTTY 25
#define VIBEOS_ETXTBSY 26
#define VIBEOS_EFBIG  27
#define VIBEOS_ENOSPC 28
#define VIBEOS_ESPIPE 29
#define VIBEOS_EROFS  30
#define VIBEOS_EMLINK 31
#define VIBEOS_EPIPE  32
#define VIBEOS_EDOM   33
#define VIBEOS_ERANGE 34
#define VIBEOS_EDEADLK 35
#define VIBEOS_ENAMETOOLONG 36
#define VIBEOS_ENOLCK 37
#define VIBEOS_ENOSYS 38
#define VIBEOS_ENOTEMPTY 39
#define VIBEOS_ELOOP  40
#define VIBEOS_ENOMSG 42
#define VIBEOS_EIDRM  43
#define VIBEOS_EOVERFLOW 75
#define VIBEOS_ENOTSOCK 88
#define VIBEOS_EDESTADDRREQ 89
#define VIBEOS_EMSGSIZE 90
#define VIBEOS_EPROTOTYPE 91
#define VIBEOS_ENOPROTOOPT 92
#define VIBEOS_EPROTONOSUPPORT 93
#define VIBEOS_ESOCKTNOSUPPORT 94
#define VIBEOS_EOPNOTSUPP 95
#define VIBEOS_ENODATA 61
#define VIBEOS_EAFNOSUPPORT 97
#define VIBEOS_EADDRINUSE 98
#define VIBEOS_EADDRNOTAVAIL 99
#define VIBEOS_ENETUNREACH 101
#define VIBEOS_ECONNABORTED 103
#define VIBEOS_ECONNRESET 104
#define VIBEOS_ENOBUFS 105
#define VIBEOS_EISCONN 106
#define VIBEOS_ENOTCONN 107
#define VIBEOS_ECONNREFUSED 111
#define VIBEOS_EALREADY 114
#define VIBEOS_EINPROGRESS 115
#define VIBEOS_ETIMEDOUT 110
#define VIBEOS_ESTALE 116

/* Linux signal numbers. The pending and blocked masks are uint64_t keyed by
 * signal number, so bit 63 is the highest that exists and 64 is refused rather
 * than shifted into a bit that cannot hold it (M-017). */
#define VIBEOS_SIG_MAX 63u
#define VIBEOS_SIGHUP   1u
#define VIBEOS_SIGINT   2u
#define VIBEOS_SIGQUIT  3u
#define VIBEOS_SIGILL   4u
#define VIBEOS_SIGABRT  6u
#define VIBEOS_SIGBUS   7u
#define VIBEOS_SIGFPE   8u
#define VIBEOS_SIGKILL  9u
#define VIBEOS_SIGUSR1 10u
#define VIBEOS_SIGSEGV 11u
#define VIBEOS_SIGUSR2 12u
#define VIBEOS_SIGPIPE 13u
#define VIBEOS_SIGALRM 14u
#define VIBEOS_SIGTERM 15u
#define VIBEOS_SIGCHLD 17u
#define VIBEOS_SIGCONT 18u
#define VIBEOS_SIGSTOP 19u
/* The job-control stops (docs/shell/s1.md step 1): catchable, default stop. */
#define VIBEOS_SIGTSTP 20u
#define VIBEOS_SIGTTIN 21u
#define VIBEOS_SIGTTOU 22u
#define VIBEOS_SIGXCPU 24u
#define VIBEOS_SIGXFSZ 25u
#define VIBEOS_SIGVTALRM 26u
#define VIBEOS_SIGPROF 27u
#define VIBEOS_SIGWINCH 28u

/* Dispositions that are not addresses, and SA_RESTORER: the handler entry
 * carries the address the handler returns to. */
#define SIG_DFL_ADDR 0ull
#define SIG_IGN_ADDR 1ull
#define VIBEOS_SA_RESTORER 0x04000000u
/* On SIGCHLD: the parent is not told when a child stops or continues. */
#define VIBEOS_SA_NOCLDSTOP 0x00000001u
/* The handler asks that a call it interrupted be run again when it returns. */
#define VIBEOS_SA_RESTART 0x10000000u

/* Not an errno, and not Linux's to define: no program ever sees it. (Linux has
 * the same thing inside its kernel, as ERESTARTSYS, 512; the number is borrowed
 * and nothing depends on it being that one - only on it being no errno.)
 *
 * A handler returns it instead of EINTR when the wait a signal cut short is
 * one that may simply be started again: waiting for a child, reading a
 * terminal or a pipe, waiting for a lock. The dispatcher turns it into EINTR
 * and remembers the call; whoever delivers the signal decides whether the
 * program sees that EINTR or the call again (linux_signal_deliver). A wait
 * with a time limit returns plain EINTR: started again it would wait the whole
 * time over. */
#define VIBEOS_RESTART_CALL 512

/* A number no Linux kernel has: the boot asks for it on purpose, so the count of
 * unimplemented calls is seen moving (see [ABI] MUSTBEZERO). */
#define VIBEOS_ABI_PROBE_NR 1999u

/* The registry: every Linux x86-64 syscall and the answer this kernel gives it,
 * one line each in kernel/abi/linux_syscalls.def (docs/abi/, phase A1). A row
 * answers a DONE or PARTIAL number; a number without a row is answered from its
 * line - REFUSED with its errno, DEFERRED and MISSING with ENOSYS - and counted
 * by which of the three it is. */
#include <stdint.h>

typedef enum {
    VIBEOS_SYS_DONE = 0,
    VIBEOS_SYS_PARTIAL,
    VIBEOS_SYS_MISSING,
    VIBEOS_SYS_DEFERRED,
    VIBEOS_SYS_REFUSED
} vibeos_sys_state_t;

typedef struct {
    uint32_t nr;
    const char *name;
    vibeos_sys_state_t state;
    const char *phase;   /* NONE, NATIVE, L1..L9, D or R */
    int err;             /* the errno a row-less number returns; 0 with a row */
    const char *why;     /* the gap, the reason, or "" */
} vibeos_sys_entry_t;

/* What another personality borrows from this one's process calls (docs/abi/
 * windows.md W6): NtCreateUserProcess is a fork whose child execs, because
 * that is what the kernel underneath knows how to make. A fork of the caller
 * whose child starts at `ip` on `sp` with three arguments in rcx, rdx and r8
 * (ks_task_start_win64), stopped by SIGSTOP before it can run if `stopped` -
 * the child's pid, or a negative errno; an execve with
 * the strings and vectors in the calling task's memory; and the reap of a
 * child that has ended, which a Windows parent never asks for. */
struct ks_regs;
long vibeos_linux_fork_win64(const struct ks_regs *frame, uint64_t ip, uint64_t sp, uint64_t a0,
                             uint64_t a1, uint64_t a2, int stopped);
long vibeos_linux_execve(struct ks_regs *frame, uint64_t path, uint64_t argv, uint64_t envp);
void vibeos_linux_reap(uint32_t pid);

/* The CPU ticks of the task in `slot`, or of its whole process, and of them
 * those in ring 3: the account times() answers from, for the other
 * personality's own question. */
uint64_t vibeos_linux_cpu(int slot, int whole, uint64_t *user);
/* May the calling process have one more task? RLIMIT_NPROC as fork and clone
 * ask it - every task the user has, threads included, the superuser exempt -
 * for NtCreateThreadEx, which made threads past it (v8 review, M-134). 0, or
 * -EAGAIN. */
/* RLIMIT_NPROC for a creation: 0 with a place held in *ticket, or a
 * negative errno. The place is given back once the new task is visible or
 * the creation failed (issue #188). */
long vibeos_linux_nproc_take(uint32_t *ticket);
void vibeos_linux_nproc_give(uint32_t ticket);

/* The line for a number, or NULL for a number Linux does not have. */
const vibeos_sys_entry_t *vibeos_linux_syscall(uint64_t nr);
uint32_t vibeos_linux_syscall_count(void);
const vibeos_sys_entry_t *vibeos_linux_syscall_at(uint32_t index);

#endif
