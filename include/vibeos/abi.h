/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef VIBEOS_ABI_H
#define VIBEOS_ABI_H

#include <stdint.h>

/* The kernel's own operations, and the ABIs that translate onto them.
 *
 * Named "op", not "syscall", because the word already belonged to the dispatcher
 * C3 deleted: its vocabulary (syscall.h, syscall_abi.h, syscall_policy.h) outlived
 * it as 1,000 lines nobody used, and was removed with C3's last increment. There
 * is one vocabulary now, and this is it.
 *
 * docs/core/phases.md, C4. Until now the only vocabulary was Linux's numbers:
 * the dispatcher switched on them, and *which checks a call performs* was a
 * property of whatever its handler happened to do - visible only by reading the
 * handler. A syscall that quietly stopped validating its pointer was a hole
 * that nothing else in the tree would notice.
 *
 * Here a syscall is declared once, in the list below, with the checks that
 * apply to it. The list is an X-macro so the enum, the name table and the
 * check table cannot drift apart, and so a line without its checks does not
 * compile. scripts/dev/check-syscall-checks.py then holds the declaration
 * against the code in both directions: a check declared and not run, or run and
 * not declared, fails the build's check rather than a review.
 *
 * The ABI is bound to a process when it is created, not looked up per call
 * (C0's [PERF] syscall histogram is what shows that claim is true).
 */

/* What a syscall must do before it trusts its arguments. These name the
 * kernel's choke points (scripts/dev/check-chokepoints.py), not a wish list:
 * a declaration is verified against the handler's call graph. */
#define VIBEOS_CHECK_NONE          0u
#define VIBEOS_CHECK_USER_MEMORY   (1u << 0)   /* reaches hw_user_range_ok / _why / hw_user_addr_ok */
#define VIBEOS_CHECK_SIGNAL_PERMIT (1u << 1)   /* reaches hw_signal_permitted: who may signal whom  */
#define VIBEOS_CHECK_TASK_GUARD    (1u << 2)   /* reaches hw_task_alloc_guarded: the fork guard     */

/* X(ID, "name", checks). The order is the enum order; ids are not ABI.
 * A call that takes the address-space lock declares USER_MEMORY: a fatal
 * signal ends its wait by ending the process (M-316), and exit writes the
 * thread-id word in user memory. */
#define VIBEOS_OP_LIST(X) \
    /* processes */ \
    X(FORK,            "fork",            VIBEOS_CHECK_TASK_GUARD | VIBEOS_CHECK_USER_MEMORY) \
    X(THREAD_CREATE,   "thread_create",   VIBEOS_CHECK_TASK_GUARD | VIBEOS_CHECK_USER_MEMORY) \
    X(EXEC,            "exec",            VIBEOS_CHECK_USER_MEMORY) \
    X(EXIT,            "exit",            VIBEOS_CHECK_USER_MEMORY) \
    X(EXIT_GROUP,      "exit_group",      VIBEOS_CHECK_USER_MEMORY) \
    X(WAIT,            "wait",            VIBEOS_CHECK_USER_MEMORY) \
    X(WAITID,          "waitid",          VIBEOS_CHECK_USER_MEMORY) \
    X(EXECVEAT,        "execveat",        VIBEOS_CHECK_USER_MEMORY) \
    X(CLONE3,          "clone3",          VIBEOS_CHECK_TASK_GUARD | VIBEOS_CHECK_USER_MEMORY) \
    X(PIDFD_OPEN,      "pidfd_open",      VIBEOS_CHECK_NONE) \
    X(PIDFD_SEND_SIGNAL,"pidfd_send_signal",VIBEOS_CHECK_SIGNAL_PERMIT | VIBEOS_CHECK_USER_MEMORY) \
    X(GETPID,          "getpid",          VIBEOS_CHECK_NONE) \
    X(GETTID,          "gettid",          VIBEOS_CHECK_NONE) \
    X(GETPPID,         "getppid",         VIBEOS_CHECK_NONE) \
    X(SETPGID,         "setpgid",         VIBEOS_CHECK_NONE) \
    X(GETPGRP,         "getpgrp",         VIBEOS_CHECK_NONE) \
    X(SETSID,          "setsid",          VIBEOS_CHECK_NONE) \
    X(GETSID,          "getsid",          VIBEOS_CHECK_NONE) \
    X(GETPGID,         "getpgid",         VIBEOS_CHECK_NONE) \
    X(YIELD,           "yield",           VIBEOS_CHECK_NONE) \
    X(SET_TID_ADDRESS, "set_tid_address", VIBEOS_CHECK_NONE) \
    X(ARCH_PRCTL,      "arch_prctl",      VIBEOS_CHECK_USER_MEMORY) \
    X(PRCTL,           "prctl",           VIBEOS_CHECK_USER_MEMORY) \
    X(PRLIMIT,         "prlimit",         VIBEOS_CHECK_USER_MEMORY) \
    X(GETRLIMIT,       "getrlimit",       VIBEOS_CHECK_USER_MEMORY) \
    X(SETRLIMIT,       "setrlimit",       VIBEOS_CHECK_USER_MEMORY) \
    X(GETRUSAGE,       "getrusage",       VIBEOS_CHECK_USER_MEMORY) \
    X(GETPRIORITY,     "getpriority",     VIBEOS_CHECK_NONE) \
    X(SETPRIORITY,     "setpriority",     VIBEOS_CHECK_NONE) \
    X(SCHED_SET,       "sched_set",       VIBEOS_CHECK_USER_MEMORY) \
    X(SCHED_GET,       "sched_get",       VIBEOS_CHECK_USER_MEMORY) \
    X(SCHED_POLICY,    "sched_policy",    VIBEOS_CHECK_NONE) \
    X(AFFINITY,        "affinity",        VIBEOS_CHECK_USER_MEMORY) \
    X(GETCPU,          "getcpu",          VIBEOS_CHECK_USER_MEMORY) \
    X(IOPRIO,          "ioprio",          VIBEOS_CHECK_NONE) \
    X(MEMBARRIER,      "membarrier",      VIBEOS_CHECK_NONE) \
    X(IPC_GET,         "ipc_get",         VIBEOS_CHECK_USER_MEMORY) \
    X(IPC_SEND,        "ipc_send",        VIBEOS_CHECK_USER_MEMORY) \
    X(IPC_RECV,        "ipc_recv",        VIBEOS_CHECK_USER_MEMORY) \
    X(IPC_CTL,         "ipc_ctl",         VIBEOS_CHECK_USER_MEMORY) \
    X(SHM_MAP,         "shm_map",         VIBEOS_CHECK_USER_MEMORY) \
    X(MQ_OPEN,         "mq_open",         VIBEOS_CHECK_USER_MEMORY) \
    X(MQ_IO,           "mq_io",           VIBEOS_CHECK_USER_MEMORY) \
    X(SPLICE,          "splice",          VIBEOS_CHECK_USER_MEMORY) \
    X(PERSONALITY,     "personality",     VIBEOS_CHECK_NONE) \
    X(IDENTITY_GET,    "identity_get",    VIBEOS_CHECK_USER_MEMORY) \
    X(IDENTITY_SET,    "identity_set",    VIBEOS_CHECK_USER_MEMORY) \
    /* files and descriptors */ \
    X(OPEN,            "open",            VIBEOS_CHECK_USER_MEMORY) \
    X(OPEN_AT,         "open_at",         VIBEOS_CHECK_USER_MEMORY) \
    X(CLOSE,           "close",           VIBEOS_CHECK_NONE) \
    X(READ,            "read",            VIBEOS_CHECK_USER_MEMORY) \
    X(WRITE,           "write",           VIBEOS_CHECK_USER_MEMORY) \
    X(READV,           "readv",           VIBEOS_CHECK_USER_MEMORY) \
    X(WRITEV,          "writev",          VIBEOS_CHECK_USER_MEMORY) \
    X(LSEEK,           "lseek",           VIBEOS_CHECK_NONE) \
    X(GETDENTS,        "getdents",        VIBEOS_CHECK_USER_MEMORY) \
    X(GETDENTS_OLD,    "getdents_old",    VIBEOS_CHECK_USER_MEMORY) \
    X(POLL,            "poll",            VIBEOS_CHECK_USER_MEMORY) \
    X(EVENTFD,         "eventfd",         VIBEOS_CHECK_NONE) \
    X(TIMERFD,         "timerfd",         VIBEOS_CHECK_USER_MEMORY) \
    X(SIGNALFD,        "signalfd",        VIBEOS_CHECK_USER_MEMORY) \
    X(EPOLL,           "epoll",           VIBEOS_CHECK_USER_MEMORY) \
    X(INOTIFY,         "inotify",         VIBEOS_CHECK_USER_MEMORY) \
    X(FLOCK,           "flock",           VIBEOS_CHECK_NONE) \
    X(XATTR_SET,       "xattr_set",       VIBEOS_CHECK_USER_MEMORY) \
    X(XATTR_GET,       "xattr_get",       VIBEOS_CHECK_USER_MEMORY) \
    X(XATTR_LIST,      "xattr_list",      VIBEOS_CHECK_USER_MEMORY) \
    X(XATTR_REMOVE,    "xattr_remove",    VIBEOS_CHECK_USER_MEMORY) \
    X(UNLINK,          "unlink",          VIBEOS_CHECK_USER_MEMORY) \
    X(MKDIR,           "mkdir",           VIBEOS_CHECK_USER_MEMORY) \
    X(FSTAT,           "fstat",           VIBEOS_CHECK_USER_MEMORY) \
    X(STAT_AT,         "stat_at",         VIBEOS_CHECK_USER_MEMORY) \
    X(STAT,            "stat",            VIBEOS_CHECK_USER_MEMORY) \
    X(LSTAT,           "lstat",           VIBEOS_CHECK_USER_MEMORY) \
    X(STATX,           "statx",           VIBEOS_CHECK_USER_MEMORY) \
    X(READLINK,        "readlink",        VIBEOS_CHECK_USER_MEMORY) \
    X(ACCESS,          "access",          VIBEOS_CHECK_USER_MEMORY) \
    X(RENAME,          "rename",          VIBEOS_CHECK_USER_MEMORY) \
    X(RMDIR,           "rmdir",           VIBEOS_CHECK_USER_MEMORY) \
    X(LINK,            "link",            VIBEOS_CHECK_USER_MEMORY) \
    X(SYMLINK,         "symlink",         VIBEOS_CHECK_USER_MEMORY) \
    X(MKNOD,           "mknod",           VIBEOS_CHECK_USER_MEMORY) \
    X(OPEN_AT2,        "open_at2",        VIBEOS_CHECK_USER_MEMORY) \
    X(CHMOD,           "chmod",           VIBEOS_CHECK_USER_MEMORY) \
    X(FCHMOD,          "fchmod",          VIBEOS_CHECK_NONE) \
    X(CHOWN,           "chown",           VIBEOS_CHECK_USER_MEMORY) \
    X(FCHOWN,          "fchown",          VIBEOS_CHECK_NONE) \
    X(UTIME,           "utime",           VIBEOS_CHECK_USER_MEMORY) \
    X(STATFS,          "statfs",          VIBEOS_CHECK_USER_MEMORY) \
    X(FSTATFS,         "fstatfs",         VIBEOS_CHECK_USER_MEMORY) \
    X(READLINK_AT,     "readlink_at",     VIBEOS_CHECK_USER_MEMORY) \
    X(GETCWD,          "getcwd",          VIBEOS_CHECK_USER_MEMORY) \
    X(CHDIR,           "chdir",           VIBEOS_CHECK_USER_MEMORY) \
    X(FCHDIR,          "fchdir",          VIBEOS_CHECK_NONE) \
    X(MKDIR_AT,        "mkdir_at",        VIBEOS_CHECK_USER_MEMORY) \
    X(UNLINK_AT,       "unlink_at",       VIBEOS_CHECK_USER_MEMORY) \
    X(IOCTL,           "ioctl",           VIBEOS_CHECK_USER_MEMORY) \
    X(DUP,             "dup",             VIBEOS_CHECK_NONE) \
    X(DUP2,            "dup2",            VIBEOS_CHECK_NONE) \
    X(DUP3,            "dup3",            VIBEOS_CHECK_NONE) \
    X(FCNTL,           "fcntl",           VIBEOS_CHECK_USER_MEMORY) \
    X(CLOSE_RANGE,     "close_range",     VIBEOS_CHECK_NONE) \
    X(PIPE,            "pipe",            VIBEOS_CHECK_USER_MEMORY) \
    X(PIPE2,           "pipe2",           VIBEOS_CHECK_USER_MEMORY) \
    X(SENDFILE,        "sendfile",        VIBEOS_CHECK_USER_MEMORY) \
    X(PREAD,           "pread",           VIBEOS_CHECK_USER_MEMORY) \
    X(PWRITE,          "pwrite",          VIBEOS_CHECK_USER_MEMORY) \
    X(PREADV,          "preadv",          VIBEOS_CHECK_USER_MEMORY) \
    X(PWRITEV,         "pwritev",         VIBEOS_CHECK_USER_MEMORY) \
    X(PREADV2,         "preadv2",         VIBEOS_CHECK_USER_MEMORY) \
    X(PWRITEV2,        "pwritev2",        VIBEOS_CHECK_USER_MEMORY) \
    X(COPY_RANGE,      "copy_range",      VIBEOS_CHECK_USER_MEMORY) \
    X(TRUNCATE,        "truncate",        VIBEOS_CHECK_USER_MEMORY) \
    X(FTRUNCATE,       "ftruncate",       VIBEOS_CHECK_NONE) \
    X(FSYNC,           "fsync",           VIBEOS_CHECK_NONE) \
    X(FDATASYNC,       "fdatasync",       VIBEOS_CHECK_NONE) \
    X(SYNC,            "sync",            VIBEOS_CHECK_NONE) \
    X(MOUNT,           "mount",           VIBEOS_CHECK_USER_MEMORY) \
    X(UMOUNT2,         "umount2",         VIBEOS_CHECK_USER_MEMORY) \
    X(SYNCFS,          "syncfs",          VIBEOS_CHECK_NONE) \
    X(SYNC_RANGE,      "sync_range",      VIBEOS_CHECK_NONE) \
    X(FALLOCATE,       "fallocate",       VIBEOS_CHECK_NONE) \
    X(FADVISE,         "fadvise",         VIBEOS_CHECK_NONE) \
    X(READAHEAD,       "readahead",       VIBEOS_CHECK_NONE) \
    X(CREAT,           "creat",           VIBEOS_CHECK_USER_MEMORY) \
    X(UMASK,           "umask",           VIBEOS_CHECK_NONE) \
    /* memory */ \
    X(BRK,             "brk",             VIBEOS_CHECK_USER_MEMORY) \
    X(MAP,             "map",             VIBEOS_CHECK_USER_MEMORY) \
    X(PROTECT,         "protect",         VIBEOS_CHECK_USER_MEMORY) \
    X(UNMAP,           "unmap",           VIBEOS_CHECK_USER_MEMORY) \
    X(MSYNC,           "msync",           VIBEOS_CHECK_USER_MEMORY) \
    X(MREMAP,          "mremap",          VIBEOS_CHECK_USER_MEMORY) \
    X(MINCORE,         "mincore",         VIBEOS_CHECK_USER_MEMORY) \
    X(MADVISE,         "madvise",         VIBEOS_CHECK_USER_MEMORY) \
    X(MLOCK,           "mlock",           VIBEOS_CHECK_USER_MEMORY) \
    X(MUNLOCK,         "munlock",         VIBEOS_CHECK_USER_MEMORY) \
    X(MLOCKALL,        "mlockall",        VIBEOS_CHECK_USER_MEMORY) \
    X(MUNLOCKALL,      "munlockall",      VIBEOS_CHECK_USER_MEMORY) \
    X(MLOCK2,          "mlock2",          VIBEOS_CHECK_USER_MEMORY) \
    X(MEMFD_CREATE,    "memfd_create",    VIBEOS_CHECK_USER_MEMORY) \
    X(PAGEINFO,        "pageinfo",        VIBEOS_CHECK_USER_MEMORY) \
    /* signals */ \
    X(SIG_ACTION,      "sig_action",      VIBEOS_CHECK_USER_MEMORY) \
    X(SIG_PROCMASK,    "sig_procmask",    VIBEOS_CHECK_USER_MEMORY) \
    X(SIG_RETURN,      "sig_return",      VIBEOS_CHECK_USER_MEMORY) \
    X(KILL,            "kill",            VIBEOS_CHECK_SIGNAL_PERMIT) \
    X(TKILL,           "tkill",           VIBEOS_CHECK_SIGNAL_PERMIT) \
    X(TGKILL,          "tgkill",          VIBEOS_CHECK_SIGNAL_PERMIT) \
    X(SIG_ALTSTACK,    "sig_altstack",    VIBEOS_CHECK_USER_MEMORY) \
    X(SIG_PENDING,     "sig_pending",     VIBEOS_CHECK_USER_MEMORY) \
    X(SIG_SUSPEND,     "sig_suspend",     VIBEOS_CHECK_USER_MEMORY) \
    X(SIG_PAUSE,       "sig_pause",       VIBEOS_CHECK_NONE) \
    X(SIG_TIMEDWAIT,   "sig_timedwait",   VIBEOS_CHECK_USER_MEMORY) \
    X(SIG_QUEUE,       "sig_queue",       VIBEOS_CHECK_SIGNAL_PERMIT | VIBEOS_CHECK_USER_MEMORY) \
    X(SIG_TGQUEUE,     "sig_tgqueue",     VIBEOS_CHECK_SIGNAL_PERMIT | VIBEOS_CHECK_USER_MEMORY) \
    /* synchronisation and time */ \
    X(FUTEX,           "futex",           VIBEOS_CHECK_USER_MEMORY) \
    X(SET_ROBUST_LIST, "set_robust_list", VIBEOS_CHECK_NONE) \
    X(GET_ROBUST_LIST, "get_robust_list", VIBEOS_CHECK_USER_MEMORY) \
    X(RSEQ,            "rseq",            VIBEOS_CHECK_NONE) \
    X(CLOCK_GETTIME,   "clock_gettime",   VIBEOS_CHECK_USER_MEMORY) \
    X(TIME,            "time",            VIBEOS_CHECK_USER_MEMORY) \
    X(NANOSLEEP,       "nanosleep",       VIBEOS_CHECK_USER_MEMORY) \
    X(CLOCK_NANOSLEEP, "clock_nanosleep", VIBEOS_CHECK_USER_MEMORY) \
    X(ALARM,           "alarm",           VIBEOS_CHECK_NONE) \
    X(ITIMER_SET,      "itimer_set",      VIBEOS_CHECK_USER_MEMORY) \
    X(ITIMER_GET,      "itimer_get",      VIBEOS_CHECK_USER_MEMORY) \
    X(TIMER_CREATE,    "timer_create",    VIBEOS_CHECK_USER_MEMORY) \
    X(TIMER_SET,       "timer_set",       VIBEOS_CHECK_USER_MEMORY) \
    X(TIMER_GET,       "timer_get",       VIBEOS_CHECK_USER_MEMORY) \
    X(TIMER_OVERRUN,   "timer_overrun",   VIBEOS_CHECK_NONE) \
    X(TIMER_DELETE,    "timer_delete",    VIBEOS_CHECK_NONE) \
    X(CLOCK_GETRES,    "clock_getres",    VIBEOS_CHECK_USER_MEMORY) \
    X(GETTIMEOFDAY,    "gettimeofday",    VIBEOS_CHECK_USER_MEMORY)     X(SETTIMEOFDAY,    "settimeofday",    VIBEOS_CHECK_USER_MEMORY)     X(ADJTIMEX,        "adjtimex",        VIBEOS_CHECK_USER_MEMORY)     X(RESTART,         "restart_syscall", VIBEOS_CHECK_NONE) \
    X(TIMES,           "times",           VIBEOS_CHECK_USER_MEMORY) \
    X(UNAME,           "uname",           VIBEOS_CHECK_USER_MEMORY) \
    X(SETNAME,         "setname",         VIBEOS_CHECK_USER_MEMORY) \
    X(SYSINFO,         "sysinfo",         VIBEOS_CHECK_USER_MEMORY) \
    X(GETRANDOM,       "getrandom",       VIBEOS_CHECK_USER_MEMORY) \
    X(REBOOT,          "reboot",          VIBEOS_CHECK_NONE) \
    /* network */ \
    X(SOCKET,          "socket",          VIBEOS_CHECK_NONE) \
    X(CONNECT,         "connect",         VIBEOS_CHECK_USER_MEMORY) \
    X(ACCEPT,          "accept",          VIBEOS_CHECK_USER_MEMORY) \
    X(SENDTO,          "sendto",          VIBEOS_CHECK_USER_MEMORY) \
    X(RECVFROM,        "recvfrom",        VIBEOS_CHECK_USER_MEMORY) \
    X(BIND,            "bind",            VIBEOS_CHECK_USER_MEMORY) \
    X(LISTEN,          "listen",          VIBEOS_CHECK_NONE) \
    X(SHUTDOWN,        "shutdown",        VIBEOS_CHECK_NONE) \
    X(SETSOCKOPT,      "setsockopt",      VIBEOS_CHECK_USER_MEMORY) \
    X(SOCKETPAIR,      "socketpair",      VIBEOS_CHECK_USER_MEMORY) \
    X(SENDMSG,         "sendmsg",         VIBEOS_CHECK_USER_MEMORY) \
    X(RECVMSG,         "recvmsg",         VIBEOS_CHECK_USER_MEMORY) \
    X(SOCKNAME,        "sockname",        VIBEOS_CHECK_USER_MEMORY) \
    X(NETCTL,          "netctl",          VIBEOS_CHECK_USER_MEMORY)

typedef enum vibeos_op_id {
    VIBEOS_OP_NONE = 0,   /* the ABI has no such call: the caller gets ENOSYS */
#define VIBEOS_OP_ENUM(id, name, checks) VIBEOS_OP_##id,
    VIBEOS_OP_LIST(VIBEOS_OP_ENUM)
#undef VIBEOS_OP_ENUM
    VIBEOS_OP_COUNT
} vibeos_op_id_t;

typedef struct vibeos_op_entry {
    vibeos_op_id_t id;
    const char *name;
    uint32_t checks;   /* VIBEOS_CHECK_* */
} vibeos_op_entry_t;

/* The declaration for an id, or NULL for NONE / out of range. */
const vibeos_op_entry_t *vibeos_op_entry(vibeos_op_id_t id);

/* What an ABI hands a handler: the six arguments in the order the ABI passes them,
 * and the trapframe for the few calls that need the whole register state (fork
 * copies it, execve rewrites it, sigreturn restores it). The frame is opaque here
 * - this header is portable - and the architecture's handlers cast it back. */
/* Sixteen since docs/abi/windows.md W1: Linux passes six, an NT service takes up
 * to fourteen - four in registers, the rest on the caller's stack, gathered by
 * that personality's dispatcher before the row runs. A Linux call leaves the
 * rest zero. */
#define VIBEOS_CALL_ARGS 16u

typedef struct vibeos_call {
    uint64_t a[VIBEOS_CALL_ARGS];
    void *frame;
} vibeos_call_t;

typedef long (*vibeos_handler_t)(const vibeos_call_t *call);

/* One syscall of an ABI: its number, the kernel operation it is, and the function
 * that runs it. The row is the whole registration - there is no second place that
 * has to be told a syscall exists - and it lives beside the handler it names. */
/* A pointer argument, declared by the row that owns it. The dispatcher validates it
 * before the handler runs; a range that is not valid is -EFAULT and the handler is
 * never entered. Which argument, how long, in which direction:
 *
 *   arg       0-based index of the pointer argument
 *   len       the length in bytes - or, with len_arg, the scale applied to it
 *   len_arg   1-based index of the argument holding the length (0: `len` is fixed).
 *             A length that is zero is not checked (nothing is touched), and a
 *             count above `cap` is not checked either: the handler refuses it with
 *             its own error, which is not EFAULT.
 *   when_arg  1-based index of an argument that must equal when_val for this
 *             descriptor to apply (0: always) - a request code that decides
 *             whether arg is a pointer at all (ioctl, prctl, netctl). When when_mask
 *             is non-zero the argument is masked first: futex's operation carries
 *             flag bits beside the command.
 *   err       the error a refused range answers, as a positive errno; 0 is EFAULT.
 *             futex(WAIT) answers EINVAL for a bad address, and a descriptor that
 *             could only say EFAULT would have changed what a program is told.
 *
 * What a descriptor cannot say stays in the handler and asks linux_user_ok: a
 * range whose length is read out of user memory (an iovec's own base), one that
 * depends on data the handler has only just fetched, and the kernel's reads of
 * user memory that no syscall argument names. */
#define VIBEOS_PTR_MAX   3u
#define VIBEOS_PTR_LIVE  1u    /* the slot is used (an all-zero slot is not) */
#define VIBEOS_PTR_WRITE 2u    /* the kernel writes it; otherwise it only reads */
#define VIBEOS_PTR_OPT   4u    /* a null pointer is allowed and is not checked */
/* The count of a vector is a C int: read as the handler reads it, the low 32
 * bits signed. Read at 64 bits, 0x1_0000_0001 was over the cap - so the range
 * went unjudged - while epoll_wait's handler saw 1 and wrote an event to a
 * pointer nobody had checked (external review, 2026-10-07). */
#define VIBEOS_PTR_LEN32 8u

typedef struct vibeos_ptr {
    uint8_t arg;
    uint8_t flags;
    uint8_t len_arg;
    uint8_t when_arg;
    uint32_t len;
    uint32_t cap;
    uint64_t when_val;
    uint64_t when_mask;
    uint32_t err;
} vibeos_ptr_t;

typedef struct vibeos_row {
    uint32_t nr;
    const char *name;
    vibeos_op_id_t op;
    vibeos_handler_t handler;
    vibeos_ptr_t ptr[VIBEOS_PTR_MAX];
} vibeos_row_t;

/* The pointer checks a row declares, run before its handler; any personality's
 * dispatcher calls this with its own range check and its own bad-address error.
 * 0, or the negated error of the first range refused. */
long vibeos_abi_check_pointers(const vibeos_row_t *row, const vibeos_call_t *call,
                               int (*user_ok)(uint64_t base, uint64_t len, int write),
                               long efault);

/* An ABI: how a foreign syscall number becomes a kernel operation and a handler.
 * Bound to a task when it is created (never looked up per call), and read-only
 * after boot. */
typedef struct vibeos_abi {
    const char *name;
    const vibeos_row_t *(*lookup)(uint64_t nr);
    int no_sigpipe;      /* a write nobody will read is an error and no more, as on Windows */
} vibeos_abi_t;

/* The Linux x86-64 ABI, the first and today only translator. */
const vibeos_abi_t *vibeos_abi_linux(void);

/* The Linux registry. Tables of rows are registered once at boot, before any user
 * task exists. Registration refuses what would make the ABI ambiguous: a number
 * claimed twice. `vibeos_abi_linux_missing` then names the first kernel operation
 * that has no row at all - an operation declared in abi.h that no handler
 * implements - or VIBEOS_OP_NONE when every operation is reachable.
 *
 * Both are also run by the host suite against the real tables, so a declared
 * operation with no handler fails a test rather than a boot.
 *
 * The registry keeps the pointer, not a copy: `rows` must live as long as the
 * registry does - a static table. Code scanning flagged the host test for handing
 * it arrays on the stack, which left the registry pointing at a dead frame until
 * the next reset; nothing read it in that window, and the next test to do so
 * would have read whatever the stack held by then. */
int vibeos_abi_linux_register(const vibeos_row_t *rows, uint32_t count);
vibeos_op_id_t vibeos_abi_linux_missing(void);
uint32_t vibeos_abi_linux_row_count(void);
const vibeos_row_t *vibeos_abi_linux_row(uint32_t index);
void vibeos_abi_linux_reset(void);   /* tests only */

#endif
