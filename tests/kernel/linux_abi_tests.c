/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Host tests for the Linux syscall handlers (docs/abi/ phase A2).
 *
 * The handlers in kernel/abi/linux run here as they run in the kernel, entered
 * through linux_syscall with the six arguments a program passes, on the kernel
 * services of tests/kernel/ksvc_fake.c. Until A2 none of this could run anywhere
 * but a booted guest.
 *
 * Two kinds of test:
 *
 *   - handlers: what works, asserted the way a program would see it;
 *   - gaps: every row the registry calls PARTIAL, written as what Linux does.
 *     Each fails today for the reason the registry names, and that failure is
 *     the expectation - a gap that starts passing is a gap somebody closed, and
 *     this test then fails until the registry line says DONE and the gap
 *     leaves this file. The phase that owns it (L1..L9) turns it green. A row
 *     whose phase is R is partial by decision; its test asserts the decision.
 *
 * Every PARTIAL line in kernel/abi/linux_syscalls.def must have one, which is
 * checked against the registry itself at the end. */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "ksvc_fake.h"
#include "vibeos/account.h"
#include "vibeos/parttab.h"
#include "vibeos/devfs.h"
#include "vibeos/sysfs.h"
#include "vibeos/evdev.h"
#include "vibeos/fileops.h"
#include "vibeos/tty.h"
#include "vibeos/abi_linux.h"
#include "vibeos/linux_exports.h"
#include "vibeos/linux_layout.h"
#include "vibeos/umem.h"
#include "vibeos/vfs.h"
#include "vibeos/ksvc.h"
#include "vibeos/mm_stats.h"
#include "vibeos/swapmap.h"
#include "vibeos/frame.h"
#include "vibeos/vmspace.h"
#include "vibeos/mbz.h"
#include "vibeos/random.h"
#include "vibeos/ptimer.h"
#include "vibeos/pipe.h"

int test_linux_handlers(void);
int test_linux_gaps(void);
/* Entries in use in epoll's pool (kernel/abi/linux/epoll.c). */
uint32_t linux_epoll_entries(void);

static int g_fail;

/* linux_internal.h, which this file does not include (M-164's case). */
extern vibeos_file_t *linux_file_get(uint64_t fd);

static void expect(int cond, const char *what) {
    if (!cond) {
        printf("FAIL:linux_abi %s\n", what);
        g_fail = 1;
    }
}

static long sys(uint64_t nr, uint64_t a0, uint64_t a1, uint64_t a2,
                uint64_t a3, uint64_t a4, uint64_t a5, kf_outcome_t *out) {
    return kf_call(linux_syscall, nr, a0, a1, a2, a3, a4, a5, out);
}

#define SYS0(nr)             sys((nr), 0, 0, 0, 0, 0, 0, 0)
#define SYS1(nr, a)          sys((nr), (a), 0, 0, 0, 0, 0, 0)
#define SYS2(nr, a, b)       sys((nr), (a), (b), 0, 0, 0, 0, 0)
#define SYS3(nr, a, b, c)    sys((nr), (a), (b), (c), 0, 0, 0, 0)
#define SYS4(nr, a, b, c, d) sys((nr), (a), (b), (c), (d), 0, 0, 0)

static uint64_t ustr(const char *s) {
    uint64_t u = kf_ualloc(strlen(s) + 1u);
    memcpy(kf_uptr(u), s, strlen(s) + 1u);
    return u;
}

static int fresh(uint32_t pid) {
    int slot;
    kf_reset();
    vibeos_linux_abi_init();
    slot = kf_spawn(pid, pid);
    kf_set_current(slot);
    return slot;
}

/* ---- handlers ------------------------------------------------------------------ */

static void t_identity(void) {
    fresh(42);
    expect(SYS0(39) == 42, "getpid is the thread group");
    expect(SYS0(186) == 42, "gettid of a single-threaded process is its pid");
    expect(SYS0(102) == 0 && SYS0(104) == 0, "one identity, root");
}

/* arch_prctl's %gs (docs/abi/windows.md W1). Refused for as long as %gs held the
 * core's block for good; the kernel swaps it now, so a program may set its own -
 * and only to a user address, because the kernel's entry tells its own %gs from
 * a program's by whether it points into the kernel. */
static void t_arch_prctl_gs(void) {
    int me = fresh(43);
    uint64_t tcb = kf_ualloc(64);
    uint64_t out = kf_ualloc(8);

    expect(SYS2(158, LINUX_ARCH_SET_GS, tcb) == 0, "ARCH_SET_GS takes a user address");
    expect(ks_gs_get(me) == tcb, "and it is the task's %gs");
    expect(SYS2(158, LINUX_ARCH_GET_GS, out) == 0 &&
           *(uint64_t *)kf_uptr(out) == tcb, "ARCH_GET_GS reads it back");
    expect(SYS2(158, LINUX_ARCH_SET_GS, 0x1000u) == -VIBEOS_EPERM &&
           ks_gs_get(me) == tcb, "a base outside user memory is refused and changes nothing");
    expect(SYS2(158, LINUX_ARCH_GET_GS, 0x1000u) == -VIBEOS_EFAULT,
           "ARCH_GET_GS to a bad pointer is EFAULT");
    expect(SYS2(158, LINUX_ARCH_SET_GS, 0) == 0 && ks_gs_get(me) == 0,
           "zero is a base a program may ask for");
}

static void t_pipe_round_trip(void) {
    uint64_t fds, buf, in;
    int32_t *f;
    kf_outcome_t how;

    fresh(10);
    fds = kf_ualloc(8);
    buf = kf_ualloc(16);
    in = ustr("pipe!");
    f = (int32_t *)kf_uptr(fds);
    expect(SYS2(293, fds, 0) == 0, "pipe2 succeeds");
    expect(f[0] >= 3 && f[1] >= 3 && f[0] != f[1], "pipe2 hands out two descriptors");
    expect(SYS3(1, (uint64_t)f[1], in, 5) == 5, "a pipe takes a write");
    expect(SYS3(0, (uint64_t)f[0], buf, 16) == 5 &&
           memcmp(kf_uptr(buf), "pipe!", 5) == 0, "and gives it back to a read");
    /* Empty with a writer: the read waits, and nothing here would wake it. */
    (void)sys(0, (uint64_t)f[0], buf, 16, 0, 0, 0, &how);
    expect(how == KF_BLOCKED, "an empty pipe with a writer waits");
    expect(SYS1(3, (uint64_t)f[1]) == 0, "close the write end");
    expect(SYS3(0, (uint64_t)f[0], buf, 16) == 0, "then the reader sees end of file");
    expect(SYS1(3, (uint64_t)f[1]) == -VIBEOS_EBADF, "a closed descriptor is EBADF");
    expect(kf_lock_imbalance() == 0, "every lock taken was released");
}

static void t_dup2_redirects_stdout(void) {
    uint64_t fds, buf, in;
    int32_t *f;

    fresh(11);
    fds = kf_ualloc(8);
    buf = kf_ualloc(16);
    in = ustr("to pipe");
    f = (int32_t *)kf_uptr(fds);
    (void)SYS2(293, fds, 0);
    expect(SYS2(33, (uint64_t)f[1], 1) == 1, "dup2 onto stdout");
    expect(SYS3(1, 1, in, 7) == 7, "stdout now writes into the pipe");
    expect(SYS3(0, (uint64_t)f[0], buf, 16) == 7 &&
           memcmp(kf_uptr(buf), "to pipe", 7) == 0, "and the pipe has it");
    expect(strstr(kf_console(), "to pipe") == 0, "not the console");
}

static void t_write_console(void) {
    uint64_t in;
    fresh(12);
    in = ustr("hello\n");
    expect(SYS3(1, 1, in, 6) == 6, "write to the console");
    expect(strstr(kf_console(), "hello") != 0, "the console has it");
}

static void t_pointer_engine(void) {
    uint64_t fds;

    fresh(13);
    expect(SYS3(1, 1, 0x1000, 4) == -VIBEOS_EFAULT, "a buffer outside user memory is EFAULT");
    expect(SYS2(293, 0x1000, 0) == -VIBEOS_EFAULT, "so is pipe's result array");
    /* The range was fine when checked and went away before the copy - a
     * sibling's munmap. The copy fails; the kernel does not. */
    fds = kf_ualloc(8);
    kf_fault(fds, 8);
    expect(SYS2(293, fds, 0) == -VIBEOS_EFAULT, "a copy-out that faults is EFAULT");
    kf_fault(0, 0);
    expect(kf_lock_imbalance() == 0, "and leaves no lock held");
}

static void t_sigprocmask_numbering(void) {
    int me = fresh(14);
    uint64_t set = kf_ualloc(8), old = kf_ualloc(8);

    /* Linux numbers a sigset from bit 0 for signal 1; SIGUSR2 is 12, bit 11. */
    *(uint64_t *)kf_uptr(set) = 1ull << 11;
    expect(SYS4(14, 0, set, 0, 8) == 0, "block SIGUSR2");
    expect(ks_id(me)->sig_blocked == (1ull << 12), "the kernel holds it by signal number");
    expect(SYS4(14, 0, 0, old, 8) == 0 && *(uint64_t *)kf_uptr(old) == (1ull << 11),
           "and reports it back in Linux numbering");
    *(uint64_t *)kf_uptr(set) = (1ull << 8) | (1ull << 18);   /* SIGKILL, SIGSTOP */
    (void)SYS4(14, 2, set, 0, 8);
    expect(ks_id(me)->sig_blocked == 0, "SIGKILL and SIGSTOP cannot be blocked");
}

static void t_sigaction_round_trip(void) {
    uint64_t act, old, handler;
    uint64_t *a, *o;

    fresh(15);
    act = kf_ualloc(32);
    old = kf_ualloc(32);
    handler = kf_ualloc(16);
    a = (uint64_t *)kf_uptr(act);
    o = (uint64_t *)kf_uptr(old);
    a[0] = handler;
    a[1] = VIBEOS_SA_RESTORER;
    a[2] = handler + 8u;
    a[3] = 1ull << 1;   /* SIGINT blocked while it runs */
    expect(SYS4(13, 10, act, 0, 8) == 0, "install a SIGUSR1 handler");
    expect(SYS4(13, 10, 0, old, 8) == 0 && o[0] == handler && o[3] == (1ull << 1),
           "and read it back as installed");
    expect(SYS4(13, 9, act, 0, 8) == -VIBEOS_EINVAL, "SIGKILL cannot be caught");
    a[0] = 0x1000;
    expect(SYS4(13, 10, act, 0, 8) == -VIBEOS_EINVAL, "a handler outside user memory is refused (H-017)");
}

/* A frame rt_sigreturn cannot trust ends the task with SIGSEGV rather than
 * resuming from whatever is on the stack (H-018). */
static void t_sigreturn_forged(void) {
    kf_outcome_t how;
    uint64_t junk;

    fresh(21);
    junk = kf_ualloc(256);
    memset(kf_uptr(junk), 0x41, 256);
    kf_next_sp(junk);
    (void)kf_kill_group_signal();
    (void)sys(15, 0, 0, 0, 0, 0, 0, &how);
    expect(how == KF_EXITED && kf_exit_code() == 128u + 11u,
           "a forged signal frame ends the task with SIGSEGV");
    expect(kf_kill_group_signal() == 11u,
           "and the whole process, not the thread: a fatal signal ends every thread (L6 step 4)");
    kf_next_sp(0x1000);
    (void)sys(15, 0, 0, 0, 0, 0, 0, &how);
    expect(how == KF_EXITED && kf_exit_code() == 128u + 11u,
           "so does a frame outside user memory");
}

static void t_kill_permission(void) {
    int a, b;

    kf_reset();
    vibeos_linux_abi_init();
    a = kf_spawn(20, 20);
    b = kf_spawn(30, 30);   /* another session */
    kf_set_current(a);
    /* A session is not a wall (L2 step 7): BusyBox's timeout probes its program
     * with kill(pid, 0) from a session of its own, and was refused. */
    expect(SYS2(62, 30, 0) == 0 && SYS2(62, 30, 15) == 0 && (ks_id(b)->sig_pending & (1ull << 15)) != 0,
           "the superuser signals a process of another session");
    expect(SYS2(62, 20, 0) == 0, "a process may probe itself");
    expect(SYS2(62, 999, 0) == -VIBEOS_ESRCH, "no such process");
    /* Signal 0 to a group asks about the group (#41), and the pid is an int
     * (#36): INT_MIN is ESRCH, and INT64_MIN's low half is 0 - the caller's
     * group, as Linux reads it. */
    expect(SYS2(62, 0, 0) == 0 && SYS2(62, (uint64_t)-999, 0) == -VIBEOS_ESRCH &&
               SYS2(62, 0xFFFFFFFF80000000ull, 0) == -VIBEOS_ESRCH &&
               SYS2(62, 0x80000000ull, 0) == -VIBEOS_ESRCH &&
               SYS2(62, 0x8000000000000000ull, 0) == 0,
           "kill(0, 0), a group nobody is in, INT_MIN, and INT64_MIN read as an int");
    ks_id(b)->sig_pending = ks_id(a)->sig_pending = 0;
    expect(SYS2(62, (uint64_t)-1, 15) == 0 && (ks_id(b)->sig_pending & (1ull << 15)) != 0 &&
               ks_id(a)->sig_pending == 0,
           "kill(-1) is every process but the caller, not group 1");
    ks_id(b)->tgid = 1;
    ks_id(b)->sig_pending = 0;
    expect(SYS2(62, (uint64_t)-1, 15) == -VIBEOS_ESRCH && ks_id(b)->sig_pending == 0, "nor is init one of them");
    ks_id(b)->tgid = 30;
    /* The machine's end. */
    g_kf_power = -1;
    expect(SYS3(169, 0xFEE1DEADu, 1, 0x4321FEDCu) == -VIBEOS_EINVAL && SYS3(169, 0xFEE1DEADu, 0x28121969u, 7) == -VIBEOS_EINVAL &&
               SYS3(169, 0xFEE1DEAEu, 0x28121969u, 0x4321FEDCu) == -VIBEOS_EINVAL &&
               g_kf_power == -1, "reboot wants its magic numbers and a command it knows");
    expect(SYS3(169, 0xFFFFFFFFFEE1DEADull, 0x28121969u, 0x4321FEDCu) == 0 && g_kf_power == KS_POWER_OFF, "power off");
    expect(SYS3(169, 0xFEE1DEADu, 0x20112000u, 0x01234567u) == 0 && g_kf_power == KS_POWER_RESTART, "restart");
    expect(SYS3(169, 0xFEE1DEADu, 0x28121969u, 0xCDEF0123u) == 0 && g_kf_power == KS_POWER_HALT, "halt");
    g_kf_power = -1;
    ks_id(b)->sig_pending = 0;
    expect(SYS1(105, 1000) == 0, "the sender gives up root");
    expect(SYS3(169, 0xFEE1DEADu, 0x28121969u, 0x4321FEDCu) == -VIBEOS_EPERM && g_kf_power == -1,
           "and the machine is not a user's to turn off");
    expect(SYS2(62, 30, 15) == -VIBEOS_EPERM && SYS2(62, 30, 18) == -VIBEOS_EPERM &&
           ks_id(b)->sig_pending == 0, "a user's signal to root's process in another session is refused, SIGCONT too");
    expect(SYS2(62, -30, 15) == -VIBEOS_EPERM && SYS2(62, -999, 15) == -VIBEOS_ESRCH,
           "so is one to its group: EPERM for a group nobody may be sent to, ESRCH for none");
    ks_id(b)->sid = 20;
    expect(SYS2(62, 30, 15) == -VIBEOS_EPERM, "within a session, owners still decide");
    expect(SYS2(62, 30, 18) == 0 && (ks_id(b)->sig_pending & (1ull << 18)) != 0,
           "except for SIGCONT, which a session allows");
}

/* An mremap that grows in place and cannot lock the growth under MCL_FUTURE
 * gives the growth back - pages and region both (#78 said the region stayed). */
static void t_mremap_lock_rollback(void) {
    uint64_t rl, vec;
    long m, r;

    (void)fresh(85);
    rl = kf_ualloc(16);
    vec = kf_ualloc(8);
    m = sys(9, 0, 4096, 3, 0x22, (uint64_t)-1, 0, 0);
    ((uint64_t *)kf_uptr(rl))[0] = 4096;
    ((uint64_t *)kf_uptr(rl))[1] = 4096;
    expect(m > 0 && SYS1(105, 1000) == 0 && SYS2(160, 8 /* RLIMIT_MEMLOCK */, rl) == 0 &&
               SYS1(151, 2 /* MCL_FUTURE */) == 0,
           "a mapping, a user, a lock limit of one page, MCL_FUTURE");
    r = SYS4(25, (uint64_t)m, 4096, 3u * 4096u, 0);
    expect(r == -VIBEOS_EAGAIN && SYS3(27, (uint64_t)m + 4096u, 4096, vec) == -VIBEOS_ENOMEM &&
               SYS3(27, (uint64_t)m, 4096, vec) == 0,
           "growth that cannot be locked is EAGAIN, and leaves no region past the old end");
}

/* A process-directed signal reaches a process once, on a thread that takes it
 * (#52, #53); a thread's id names its process to kill(tid, 0) (#54); tgkill
 * judges the pair before the permission (#55). */
static void t_kill_threads(void) {
    int a, lead, th;

    kf_reset();
    vibeos_linux_abi_init();
    a = kf_spawn(20, 20);
    lead = kf_spawn(40, 40);
    th = kf_spawn(41, 40);
    ks_id(th)->tgid = 40;
    ks_id(th)->pgid = 40;
    kf_set_current(a);
    expect(SYS2(62, 41, 0) == 0, "kill(tid, 0) finds a non-leader thread");
    expect(SYS2(62, -40, 10) == 0 && (ks_id(lead)->sig_pending & (1ull << 10)) != 0 &&
               (ks_id(th)->sig_pending & (1ull << 10)) == 0,
           "a group's signal reaches a process once, not once per thread");
    ks_id(lead)->sig_pending = 0;
    ks_id(lead)->sig_blocked = 1ull << 12;
    expect(SYS2(62, 40, 12) == 0 && (ks_id(lead)->sig_pending & (1ull << 12)) == 0 &&
               (ks_id(th)->sig_pending & (1ull << 12)) != 0,
           "kill(pid) goes to a thread that does not block the signal");
    ks_id(th)->sig_pending = 0;
    /* M-129: a leader that has exited - pthread_exit in main - is a zombie
     * while its thread runs, and a signal raised on it was lost. */
    ks_id(lead)->sig_blocked = 0;
    (void)vibeos_task_transition((uint32_t)lead, VIBEOS_TASK_ZOMBIE, "test");
    expect(SYS2(62, 40, 10) == 0 && (ks_id(lead)->sig_pending & (1ull << 10)) == 0 &&
               (ks_id(th)->sig_pending & (1ull << 10)) != 0,
           "kill(pid) of a process whose leader has exited goes to a live thread");
    ks_id(th)->sig_pending = 0;
    expect(SYS1(105, 1000) == 0, "the sender gives up root");
    expect(SYS3(234, 20, 41, 0) == -VIBEOS_ESRCH && SYS3(234, 40, 41, 0) == -VIBEOS_EPERM,
           "tgkill: a thread outside the group named is ESRCH before it is EPERM");
}

/* M-257: open(O_CREAT) whose name another task makes between the walk and the
 * create opens that file, as Linux retries; with O_EXCL it is still EEXIST. */
static void t_open_creat_race(void) {
    long fd;

    fresh(85);
    kf_fs_race_create("/r");
    fd = SYS3(2, ustr("r"), 0x42 /* O_CREAT|O_RDWR */, 0644);
    expect(fd >= 3, "O_CREAT that loses the race to another creator opens the file it made (M-257)");
    expect(fd >= 3 && SYS3(0, (uint64_t)fd, kf_ualloc(8), 8) == 6,
           "and the file opened is the other task's, with its contents");
    kf_fs_race_create("/x");
    expect(SYS3(2, ustr("x"), 0xC2 /* O_CREAT|O_EXCL|O_RDWR */, 0644) == -VIBEOS_EEXIST,
           "O_EXCL that loses the same race is still EEXIST");
}

/* A lock range whose start is before the file is EINVAL before its length is
 * applied: INT64_MIN and a negative length overflowed on the way (#25). */
static void t_flock_range_overflow(void) {
    uint64_t fl;
    linux_flock_t *l;
    long fd;

    fresh(84);
    kf_fs_add("/lk", "xxxx", 4, 0);
    fd = SYS2(2, ustr("lk"), 2);
    fl = kf_ualloc(sizeof(linux_flock_t));
    l = (linux_flock_t *)kf_uptr(fl);
    memset(l, 0, sizeof(*l));
    l->l_type = 1;   /* F_WRLCK */
    l->l_start = INT64_MIN;
    l->l_len = -1;
    expect(fd >= 0 && SYS3(72, (uint64_t)fd, 6 /* F_SETLK */, fl) == -VIBEOS_EINVAL,
           "a lock starting at INT64_MIN with a negative length is EINVAL (#25)");
    l->l_start = 2;
    l->l_len = -2;
    expect(SYS3(72, (uint64_t)fd, 6, fl) == 0, "a negative length from a real start locks before it");
}

static void t_registry_answers(void) {
    uint64_t before;

    fresh(16);
    before = g_abi_refused;
    expect(SYS3(172, 3, 0, 0) == -VIBEOS_EPERM, "iopl is refused with its registry errno");
    expect(g_abi_refused == before + 1u, "and counted as a refusal");
    before = g_abi_deferred;
    expect(SYS0(101) == -VIBEOS_ENOSYS && g_abi_deferred == before + 1u &&
           g_abi_deferred_nr == 101u, "ptrace is deferred, counted and named");
    before = g_abi_unimplemented;
    expect(SYS0(161) == -VIBEOS_ENOSYS && g_abi_unimplemented == before + 1u &&
           g_abi_last_nr == 161u, "chroot is missing, counted and named");
}

static long read_whole(const char *path, char *text, long cap);

static void t_uname_and_clock(void) {
    uint64_t u, ts;
    const char *p;

    fresh(17);
    u = kf_ualloc(6u * 65u);
    ts = kf_ualloc(16);
    expect(SYS1(63, u) == 0, "uname");
    p = (const char *)kf_uptr(u);
    expect(strcmp(p, "Linux") == 0 && strcmp(p + 4 * 65, "x86_64") == 0,
           "uname says Linux on x86_64");
    expect(strcmp(p + 65, "giano") == 0 && strcmp(p + 5 * 65, "(none)") == 0, "and the names nobody has set");
    /* The console's keyboard (M-364). */
    {
        char text[16];
        long fd, n;

        n = read_whole("/proc/giano/keymap", text, sizeof(text));
        expect(n == 3 && memcmp(text, "it\n", 3) == 0, "/proc/giano/keymap names the layout");
        fd = SYS3(2, ustr("/proc/giano/keymap"), 1, 0);
        expect(fd >= 0 && SYS3(1, (uint64_t)fd, ustr("us\n"), 3) == 3 && ks_keyboard_layout(-1) == 0, "and takes another");
        expect(SYS3(1, (uint64_t)fd, ustr("zz"), 2) == -VIBEOS_EINVAL && SYS3(1, (uint64_t)fd, ustr("u"), 1) == -VIBEOS_EINVAL &&
                   SYS3(1, (uint64_t)fd, ustr("usa"), 3) == -VIBEOS_EINVAL && ks_keyboard_layout(-1) == 0,
               "but not one there is no table for");
        expect(SYS3(1, (uint64_t)fd, ustr("it"), 2) == 2 && ks_keyboard_layout(-1) == 1 && SYS1(3, (uint64_t)fd) == 0,
               "with or without the end of the line");
    }
    /* The computer's name (M-366). */
    {
        static const char longest[] = "0123456789012345678901234567890123456789012345678901234567890123";
        char text[80];
        long n;

        expect(SYS2(170, ustr("box-and-more"), 3) == 0 && SYS2(171, ustr("home.lan"), 8) == 0 && SYS1(63, u) == 0 &&
                   strcmp(p + 65, "box") == 0 && strcmp(p + 5 * 65, "home.lan") == 0,
               "sethostname and setdomainname are what uname reports, as long as they said");
        n = read_whole("/proc/sys/kernel/hostname", text, sizeof(text));
        expect(n == 4 && memcmp(text, "box\n", 4) == 0, "/proc/sys/kernel/hostname agrees");
        n = read_whole("/proc/sys/kernel/domainname", text, sizeof(text));
        expect(n == 9 && memcmp(text, "home.lan\n", 9) == 0, "and domainname");
        expect(SYS2(170, ustr(longest), 64) == 0 && SYS1(63, u) == 0 && strcmp(p + 65, longest) == 0,
               "a name of sixty-four is the longest");
        expect(SYS2(170, ustr(longest), 65) == -VIBEOS_EINVAL && SYS2(170, ustr("x"), 0xFFFFFFFFu) == -VIBEOS_EINVAL,
               "one more, or less than none, is EINVAL");
        expect(SYS2(170, 0xFFFF800000000000ull, 4) == -VIBEOS_EFAULT, "a name in the kernel's memory is EFAULT");
        expect(SYS2(170, 0, 0) == 0 && SYS1(63, u) == 0 && p[65] == 0, "no name at all is one");
        expect(SYS2(170, ustr("giano"), 5) == 0 && SYS2(171, ustr("(none)"), 6) == 0 && SYS1(105, 1000) == 0 &&
                   SYS2(170, ustr("mine"), 4) == -VIBEOS_EPERM && SYS2(171, ustr("mine"), 4) == -VIBEOS_EPERM &&
                   SYS1(63, u) == 0 && strcmp(p + 65, "giano") == 0,
               "and only root gives one");
    }
    expect(SYS2(228, 1, ts) == 0, "clock_gettime");
}

/* The wall clock (E4-029). The fake's is 2026-11-10T00:00:00Z at tick 0
 * (ks_wall_base_ticks), so a realtime reading that forgot it is off by
 * decades, and an absolute deadline on CLOCK_REALTIME that was not taken back
 * to ticks since boot never comes - the fake reports that wait as blocked. */
static void t_wall_clock(void) {
    const int64_t wall0 = 1762732800;   /* the fake's base, in seconds */
    uint64_t ts = 0, t = 0, word = 0, until = 0;
    int64_t *v;
    kf_outcome_t how;
    long r;

    fresh(16);
    ts = kf_ualloc(16);
    t = kf_ualloc(8);
    v = (int64_t *)kf_uptr(ts);
    expect(SYS2(228, 0, ts) == 0 && v[0] >= wall0 && v[0] < wall0 + 86400,
           "CLOCK_REALTIME reads the time of day");
    expect(SYS2(228, 1, ts) == 0 && v[0] >= 0 && v[0] < 86400,
           "CLOCK_MONOTONIC still counts from boot");
    expect(SYS1(201, t) >= wall0 && *(int64_t *)kf_uptr(t) >= wall0, "time() is the time of day");

    /* glibc's timed waits: FUTEX_WAIT_BITSET with an absolute CLOCK_REALTIME
     * time. Thirty milliseconds from now must end in thirty milliseconds. */
    word = kf_ualloc(4);
    until = kf_ualloc(16);
    *(uint32_t *)kf_uptr(word) = 0u;
    (void)SYS2(228, 0, ts);
    ((int64_t *)kf_uptr(until))[0] = v[0];
    ((int64_t *)kf_uptr(until))[1] = v[1] + 30000000;
    if (((int64_t *)kf_uptr(until))[1] >= 1000000000) {
        ((int64_t *)kf_uptr(until))[0] += 1;
        ((int64_t *)kf_uptr(until))[1] -= 1000000000;
    }
    r = sys(202, word, LINUX_FUTEX_WAIT_BITSET | LINUX_FUTEX_CLOCK_REALTIME | 128u, 0, until, 0,
            0xFFFFFFFFu, &how);
    expect(how == KF_RETURNED && r == -VIBEOS_ETIMEDOUT,
           "an absolute CLOCK_REALTIME futex deadline ends when the wall clock reaches it");
}

static void t_exit_and_wait(void) {
    kf_outcome_t how;
    uint64_t st;

    fresh(18);
    (void)sys(60, 7, 0, 0, 0, 0, 0, &how);
    expect(how == KF_EXITED && kf_exit_code() == 7, "exit ends the task with its code");
    fresh(19);
    st = kf_ualloc(4);
    expect(SYS3(61, (uint64_t)-1, st, 1) == -VIBEOS_ECHILD, "wait with no children is ECHILD");
}

static void t_fork_publishes_a_child(void) {
    int parent = fresh(50), child = -1;
    uint32_t i;
    long pid;

    (void)SYS2(157, 15 /* PR_SET_NAME */, ustr("parent"));
    pid = SYS0(57);

    expect(pid > 0 && pid != 50, "fork returns the child's pid");
    for (i = 0; i < KF_SLOTS; i++) {
        if ((int)i != parent && ks_id((int)i)->pid == (uint32_t)pid) {
            child = (int)i;
        }
    }
    expect(child >= 0 && vibeos_task_state((uint32_t)child) == VIBEOS_TASK_READY,
           "a runnable child");
    expect(child >= 0 && ks_id(child)->ppid == 50 && ks_ps(child) != ks_ps(parent),
           "whose parent is the caller, with a process of its own");
    expect(child >= 0 && strcmp(ks_id(child)->comm, "parent") == 0, "called as its parent is");
    pid = sys(56, LINUX_CLONE_VM | LINUX_CLONE_SIGHAND | LINUX_CLONE_THREAD, kf_ualloc(4096) + 4096u, 0, 0, 0, 0, 0);
    child = pid > 0 ? ks_task_by_tid((uint32_t)pid) : -1;
    expect(child >= 0 && ks_id(child)->is_thread && strcmp(ks_id(child)->comm, "parent") == 0, "and so is a thread");
    expect(kf_illegal_transitions() == 0, "through legal transitions only");
}


/* ---- descriptors as Linux has them (A3) -------------------------------------------- */

/* Two descriptors dup made share one offset - which is what a shell's `2>&1`
 * and every `exec 3<file` rely on. The table held entries by value until A3, so
 * the second read started from the beginning again. */
static void t_dup_shares_offset(void) {
    uint64_t buf;
    long a, b;

    fresh(80);
    kf_fs_add("/f", "abcdef", 6, 0);
    buf = kf_ualloc(8);
    a = SYS2(2, ustr("f"), 0);
    b = SYS1(32, (uint64_t)a);
    expect(a >= 3 && b > a, "dup gives a second descriptor");
    expect(SYS3(0, (uint64_t)a, buf, 2) == 2 && memcmp(kf_uptr(buf), "ab", 2) == 0, "read two bytes");
    expect(SYS3(0, (uint64_t)b, buf, 2) == 2 && memcmp(kf_uptr(buf), "cd", 2) == 0,
           "the duplicate continues where the original stopped");
    expect(SYS3(8, (uint64_t)b, 0, 1) == 4, "and reports the shared position");
    expect(SYS1(3, (uint64_t)a) == 0 && SYS3(0, (uint64_t)b, buf, 8) == 2,
           "closing one leaves the other open, with the offset");
    {
        /* A call using the shared offset takes it in turn: while another holds
         * it, a read, a write and a seek wait (external review, 2026-10-07). */
        vibeos_file_t *f = vibeos_fdtable_get(&ks_ps(ks_current())->files, (int)b);
        kf_outcome_t r1 = KF_RETURNED, r2 = KF_RETURNED;

        expect(f != 0, "the description behind the descriptor");
        if (f) {
            f->pos_busy = 1u;
            (void)sys(0, (uint64_t)b, buf, 1, 0, 0, 0, &r1);
            (void)sys(8, (uint64_t)b, 0, 0, 0, 0, 0, &r2);
            f->pos_busy = 0u;
            expect(r1 == KF_BLOCKED && r2 == KF_BLOCKED && SYS3(8, (uint64_t)b, 0, 0) == 0,
                   "a read and a seek wait while another call holds the offset, and go when it is given back");
        }
    }
}

/* A program opens two hundred files. The table held four. */
static void t_many_descriptors(void) {
    uint32_t i;
    int ok = 1;
    uint64_t path;

    fresh(81);
    kf_fs_add("/f", "x", 1, 0);
    path = ustr("f");
    for (i = 0; i < 200u; i++) {
        if (SYS2(2, path, 0) != (long)(3u + i)) {
            ok = 0;
        }
    }
    expect(ok, "two hundred files open at once, each at the next number");
    expect(SYS1(3, 50) == 0 && SYS2(2, path, 0) == 50, "a closed number is the next one handed out");
    expect(SYS1(3, 1) == 0 && SYS2(2, path, 0) == 1,
           "closing stdout and opening a file gives the file 1 - a shell's redirection");
}

/* A pipe is a FIFO, has no position, and O_NONBLOCK makes an empty read say so
 * instead of waiting. */
static void t_pipe_is_a_fifo(void) {
    uint64_t fds, st, buf;
    int32_t *f;
    kf_outcome_t how;

    fresh(82);
    fds = kf_ualloc(8);
    st = kf_ualloc(144);
    buf = kf_ualloc(8);
    f = (int32_t *)kf_uptr(fds);
    expect(SYS2(293, fds, 0x800 /* O_NONBLOCK */) == 0, "a non-blocking pipe");
    expect(SYS2(5, (uint64_t)f[0], st) == 0 &&
           (*(uint32_t *)((uint8_t *)kf_uptr(st) + 24) & 0170000u) == 0010000u,
           "fstat says FIFO, not a regular file");
    expect(SYS3(8, (uint64_t)f[0], 0, 1) == -VIBEOS_ESPIPE, "lseek on a pipe is ESPIPE");
    (void)sys(0, (uint64_t)f[0], buf, 8, 0, 0, 0, &how);
    expect(how == KF_RETURNED && sys(0, (uint64_t)f[0], buf, 8, 0, 0, 0, 0) == -VIBEOS_EAGAIN,
           "an empty non-blocking pipe answers EAGAIN instead of waiting");
    expect(SYS3(72, (uint64_t)f[0], 3 /* F_GETFL */, 0) & 0x800, "F_GETFL reports O_NONBLOCK");
    expect(SYS3(72, (uint64_t)f[0], 4 /* F_SETFL */, 0) == 0 &&
           !(SYS3(72, (uint64_t)f[0], 3, 0) & 0x800), "and F_SETFL clears it");
}

/* Close-on-exec belongs to the number, not the file. */
static void t_cloexec(void) {
    uint64_t path;
    long a, b;

    fresh(83);
    kf_fs_add("/f", "x", 1, 0);
    path = ustr("f");
    a = SYS2(2, path, 0x80000 /* O_CLOEXEC */);
    expect(SYS3(72, (uint64_t)a, 1 /* F_GETFD */, 0) == 1, "O_CLOEXEC sets FD_CLOEXEC");
    b = SYS3(292, (uint64_t)a, 40, 0);
    expect(b == 40 && SYS3(72, 40, 1, 0) == 0, "dup3 without O_CLOEXEC gives a number without it");
    expect(SYS3(292, (uint64_t)a, (uint64_t)a, 0) == -VIBEOS_EINVAL, "dup3 onto itself is EINVAL");
    expect(SYS3(72, (uint64_t)a, 1030 /* F_DUPFD_CLOEXEC */, 100) == 100 && SYS3(72, 100, 1, 0) == 1,
           "F_DUPFD_CLOEXEC honours its minimum and the flag");
    expect(SYS3(436, 40, 100, 4 /* CLOSE_RANGE_CLOEXEC */) == 0 && SYS3(72, 40, 1, 0) == 1,
           "close_range can mark a range close-on-exec");
    expect(SYS3(436, 40, ~0ull, 0) == 0 && SYS1(3, 40) == -VIBEOS_EBADF && SYS1(3, 100) == -VIBEOS_EBADF,
           "and close it");
    expect(SYS2(33, (uint64_t)a, (uint64_t)a) == a, "dup2 onto itself answers the number");
    /* A descriptor is an int: what is above it in the register is not (#70). */
    expect(SYS2(33, (uint64_t)a, (uint64_t)a | (1ull << 32)) == a &&
               SYS3(72, (uint64_t)a | (1ull << 32), 1, 0) == 1 &&
               SYS3(8, (uint64_t)a | (1ull << 32), 0, 0) == 0,
           "dup2, fcntl and lseek read only the low 32 bits of a descriptor");
    expect(SYS3(292, (uint64_t)a, 41, 0) == 41 && SYS3(292, (uint64_t)a, 42, 0) == 42 &&
               SYS3(436, 41ull | (1ull << 32), 41ull | (1ull << 32), 1ull << 32) == 0 &&
               SYS1(3, 41) == -VIBEOS_EBADF && SYS1(3, 42ull | (1ull << 32)) == 0 &&
               SYS1(3, 42) == -VIBEOS_EBADF,
           "close_range and close do too");
}

/* A forked child shares its parent's descriptions: one offset between them. */
static void t_fork_shares_offsets(void) {
    uint64_t buf;
    long fd, pid;
    int parent, child = -1;
    uint32_t i;

    parent = fresh(84);
    kf_fs_add("/f", "0123456789", 10, 0);
    buf = kf_ualloc(8);
    fd = SYS2(2, ustr("f"), 0);
    pid = SYS0(57);
    for (i = 0; i < KF_SLOTS; i++) {
        if ((int)i != parent && ks_id((int)i)->pid == (uint32_t)pid) {
            child = (int)i;
        }
    }
    expect(child >= 0, "a child");
    if (child < 0) {
        return;
    }
    (void)SYS3(0, (uint64_t)fd, buf, 3);
    kf_set_current(child);
    expect(SYS3(0, (uint64_t)fd, buf, 3) == 3 && memcmp(kf_uptr(buf), "345", 3) == 0,
           "the child reads on from where the parent stopped");
    kf_set_current(parent);
}

/* ---- paths (A4) --------------------------------------------------------------------- */

/* The working directory is where relative paths start, and getcwd says where it
 * is. Until A4 there was none: getcwd answered "/" and chdir was ENOSYS. */
static void t_working_directory(void) {
    uint64_t buf;

    fresh(90);
    kf_fs_add("/usr", 0, 0, 1);
    kf_fs_add("/usr/share", 0, 0, 1);
    kf_fs_add("/usr/share/note", "hi", 2, 0);
    buf = kf_ualloc(64);
    expect(SYS1(80, ustr("/usr/share")) == 0, "chdir into a directory");
    expect(SYS2(79, buf, 64) == 11 && strcmp((const char *)kf_uptr(buf), "/usr/share") == 0,
           "getcwd answers it, with the terminator counted");
    expect(SYS2(79, buf, 5) == -VIBEOS_ERANGE, "a buffer too small is ERANGE");
    expect(SYS2(2, ustr("note"), 0) >= 3, "a relative open starts there");
    expect(SYS2(2, ustr("../share/./note"), 0) >= 3, "'..' and '.' are walked");
    expect(SYS1(80, ustr("..")) == 0 && SYS2(79, buf, 64) == 5 &&
           strcmp((const char *)kf_uptr(buf), "/usr") == 0, "chdir .. goes up one");
    expect(SYS1(80, ustr("../../../..")) == 0 && SYS2(79, buf, 64) == 2,
           "and never above the root");
    expect(SYS1(80, ustr("/usr/share/note")) == -VIBEOS_ENOTDIR, "chdir onto a file is ENOTDIR");
    expect(SYS1(80, ustr("/nowhere")) == -VIBEOS_ENOENT, "chdir onto nothing is ENOENT");
}

/* The errors a walk reports, as Linux reports them. */
static void t_path_errors(void) {
    char longname[1100];
    uint32_t i;

    fresh(91);
    kf_fs_add("/f", "x", 1, 0);
    expect(SYS2(2, ustr("/f/x"), 0) == -VIBEOS_ENOTDIR, "a file used as a directory is ENOTDIR");
    expect(SYS2(2, ustr("/no/x"), 0) == -VIBEOS_ENOENT, "a missing directory is ENOENT");
    expect(SYS2(2, ustr(""), 0) == -VIBEOS_ENOENT, "an empty path is ENOENT");
    for (i = 0; i < sizeof(longname) - 1u; i++) {
        longname[i] = 'a';
    }
    longname[299] = 0;
    expect(SYS2(2, ustr(longname), 0) == -VIBEOS_ENAMETOOLONG, "a name over NAME_MAX is ENAMETOOLONG");
    longname[299] = 'a';
    for (i = 0; i < sizeof(longname) - 1u; i += 100u) {
        longname[i] = '/';
    }
    longname[sizeof(longname) - 1u] = 0;
    expect(SYS2(2, ustr(longname), 0) == -VIBEOS_ENAMETOOLONG, "a path over PATH_MAX is ENAMETOOLONG");
    /* One that fits is made, stood in and told, whole (M-262). */
    {
        char at[1000];
        uint64_t cwd = kf_ualloc(1024);

        strcpy(at, "/tmp");
        for (i = 0; i < 9u; i++) {
            uint32_t n = (uint32_t)strlen(at);

            memset(at + n, 'a' + (int)i, 101);
            at[n] = '/';
            at[n + 101u] = 0;
            expect(SYS2(83, ustr(at), 0755) == 0, "a directory at the end of a long path");
        }
        expect(SYS1(80, ustr(at)) == 0 && SYS2(79, cwd, 1024) == (long)strlen(at) + 1 &&
                   strcmp((const char *)kf_uptr(cwd), at) == 0,
               "a path of 913 bytes is a working directory like any other");
        (void)SYS1(80, ustr("/"));
        for (i = 0; i < 9u; i++) {
            expect(SYS1(84, ustr(at)) == 0, "and its directories go");
            *strrchr(at, '/') = 0;
        }
    }
}

/* The *at calls resolve against a directory descriptor, and fchdir moves there. */
static void t_at_calls(void) {
    uint64_t buf, st;
    long dfd, ffd;

    fresh(92);
    kf_fs_add("/etc", 0, 0, 1);
    kf_fs_add("/etc/motd", "hello", 5, 0);
    buf = kf_ualloc(64);
    st = kf_ualloc(144);
    dfd = SYS2(2, ustr("/etc"), 0);
    ffd = SYS2(2, ustr("/etc/motd"), 0);
    expect(SYS3(257, (uint64_t)dfd, ustr("motd"), 0) >= 3, "openat relative to a directory descriptor");
    expect(sys(262, (uint64_t)dfd, ustr("motd"), st, 0, 0, 0, 0) == 0 &&
           *(uint64_t *)((uint8_t *)kf_uptr(st) + 48) == 5u, "newfstatat relative to it");
    expect(SYS3(257, (uint64_t)ffd, ustr("motd"), 0) == -VIBEOS_ENOTDIR,
           "a file descriptor as dirfd is ENOTDIR");
    expect(SYS3(257, 77, ustr("motd"), 0) == -VIBEOS_EBADF, "a closed one is EBADF");
    expect(SYS3(257, 77, ustr("/etc/motd"), 0) >= 3, "an absolute path ignores dirfd");
    expect(SYS2(258, (uint64_t)dfd, ustr("new.d")) == 0, "mkdirat relative to a directory");
    expect(SYS2(258, (uint64_t)dfd, ustr("new.d")) == -VIBEOS_EEXIST, "twice is EEXIST");
    expect(SYS3(263, (uint64_t)dfd, ustr("new.d"), 0) == -VIBEOS_EISDIR, "unlink of a directory is EISDIR");
    expect(SYS1(81, (uint64_t)dfd) == 0 && SYS2(79, buf, 64) == 5 &&
           strcmp((const char *)kf_uptr(buf), "/etc") == 0, "fchdir moves to the descriptor's directory");
    expect(SYS1(81, (uint64_t)ffd) == -VIBEOS_ENOTDIR, "fchdir on a file is ENOTDIR");
    expect(SYS3(263, (uint64_t)(uint32_t)-100, ustr("motd"), 0) == 0 &&
           SYS2(2, ustr("motd"), 0) == -VIBEOS_ENOENT, "unlinkat from the working directory");
}

/* ---- L1 step 3: writing through a descriptor, on /tmp ------------------------------ */


static long tmp_open(const char *path, uint64_t flags, uint64_t mode) {
    return SYS3(2, ustr(path), flags, mode);
}

/* The size and mode a path's stat reports. */
static uint64_t tmp_size(const char *path) {
    uint64_t st = kf_ualloc(144);
    if (sys(262, (uint64_t)(uint32_t)-100, ustr(path), st, 0, 0, 0, 0) != 0) {
        return ~0ull;
    }
    return *(uint64_t *)((uint8_t *)kf_uptr(st) + 48);
}

static uint32_t tmp_mode(const char *path) {
    uint64_t st = kf_ualloc(144);
    if (sys(262, (uint64_t)(uint32_t)-100, ustr(path), st, 0, 0, 0, 0) != 0) {
        return ~0u;
    }
    return *(uint32_t *)((uint8_t *)kf_uptr(st) + 24);
}

/* open's flags mean what Linux means by them. */
static void t_open_flags(void) {
    uint64_t buf = 0, big = 0;
    long fd, fd2;
    uint32_t i;

    fresh(93);
    buf = kf_ualloc(64);
    big = kf_ualloc(5000);
    expect(tmp_open("/tmp/a", 0, 0) == -VIBEOS_ENOENT, "opening a missing file is ENOENT");
    expect(tmp_open("/tmp/a", 1, 0) == -VIBEOS_ENOENT,
           "O_WRONLY without O_CREAT does not make one - it used to, on release");
    fd = tmp_open("/tmp/a", 0x41 /* O_CREAT|O_WRONLY */, 0644);
    expect(fd >= 3 && tmp_size("/tmp/a") == 0u, "O_CREAT makes the file now, not when it is closed");
    expect(tmp_open("/tmp/a", 0xC1 /* O_CREAT|O_EXCL|O_WRONLY */, 0644) == -VIBEOS_EEXIST,
           "O_EXCL refuses an existing file");
    memcpy(kf_uptr(buf), "hello", 5);
    expect(SYS3(1, (uint64_t)fd, buf, 5) == 5 && tmp_size("/tmp/a") == 5u,
           "a write is in the file when write returns");
    for (i = 0; i < 5000u; i++) {
        ((uint8_t *)kf_uptr(big))[i] = (uint8_t)(i * 13u + 1u);
    }
    expect(SYS3(1, (uint64_t)fd, big, 5000) == 5000 && tmp_size("/tmp/a") == 5005u,
           "a write longer than 512 bytes is whole - the old buffer's ceiling is gone");
    fd2 = tmp_open("/tmp/a", 0, 0);
    expect(SYS3(8, (uint64_t)fd2, 5, 0) == 5 && SYS3(0, (uint64_t)fd2, big, 5000) == 5000 &&
           ((uint8_t *)kf_uptr(big))[4999] == (uint8_t)(4999u * 13u + 1u),
           "and reads back through another descriptor");
    /* O_RDWR reads what it wrote. */
    fd = tmp_open("/tmp/a", 2 /* O_RDWR */, 0);
    memcpy(kf_uptr(buf), "HE", 2);
    expect(fd >= 3 && SYS3(1, (uint64_t)fd, buf, 2) == 2 && SYS3(8, (uint64_t)fd, 0, 0) == 0 &&
           SYS3(0, (uint64_t)fd, buf, 5) == 5 && memcmp(kf_uptr(buf), "HEllo", 5) == 0 &&
           tmp_size("/tmp/a") == 5005u,
           "O_RDWR writes into the middle of a file and leaves the rest");
    /* O_APPEND goes to the end as it is now. */
    fd = tmp_open("/tmp/a", 0x401 /* O_APPEND|O_WRONLY */, 0);
    memcpy(kf_uptr(buf), "!", 1);
    expect(SYS3(1, (uint64_t)fd, buf, 1) == 1 && tmp_size("/tmp/a") == 5006u, "O_APPEND writes at the end");
    expect(SYS3(1, (uint64_t)fd2, buf, 1) == -VIBEOS_EBADF, "a read-only descriptor cannot write");
    fd2 = tmp_open("/tmp/a", 0x401, 0);
    expect(SYS3(1, (uint64_t)fd2, buf, 1) == 1 && SYS3(1, (uint64_t)fd, buf, 1) == 1 &&
           tmp_size("/tmp/a") == 5008u,
           "two appenders interleave: each write finds the end where the other left it");
    expect(tmp_open("/tmp/a", 0x201 /* O_TRUNC|O_WRONLY */, 0) >= 3 && tmp_size("/tmp/a") == 0u,
           "O_TRUNC empties the file at open");
    expect(tmp_open("/tmp/a", 0x10000 /* O_DIRECTORY */, 0) == -VIBEOS_ENOTDIR,
           "O_DIRECTORY on a file is ENOTDIR");
    expect(tmp_open("/tmp", 1, 0) == -VIBEOS_EISDIR, "a directory opened to write is EISDIR");
    expect(tmp_open("/tmp/a", 3, 0) == -VIBEOS_EINVAL, "access mode 3 is EINVAL");
    /* umask and creat. */
    expect(SYS1(95, 077) == 022 && SYS1(95, 07777) == 077 && SYS1(95, 077) == 0777,
           "umask returns the one before, and keeps permission bits only");
    expect(SYS2(85, ustr("/tmp/m"), 0666) >= 3 && tmp_mode("/tmp/m") == 0100600u,
           "a created file has the mode asked for, less the umask");
    expect(tmp_mode("/tmp/a") == 0100644u, "and the earlier one kept its own");
}

/* pread, pwrite and the vector forms: at an offset, the position untouched. */
static void t_positional(void) {
    uint64_t buf = 0, iov = 0, fds = 0;
    uint64_t *v;
    long fd;

    fresh(94);
    buf = kf_ualloc(64);
    iov = kf_ualloc(32);
    fds = kf_ualloc(8);
    fd = tmp_open("/tmp/p", 0x42 /* O_CREAT|O_RDWR */, 0644);
    memcpy(kf_uptr(buf), "0123456789", 10);
    {
        uint32_t pages = kf_page_allocs();

        expect(SYS3(1, (uint64_t)fd, buf, 10) == 10, "ten bytes");
        expect(kf_page_allocs() == pages, "a short read or write takes no page (M-262)");
    }
    memcpy(kf_uptr(buf), "XY", 2);
    expect(SYS4(18, (uint64_t)fd, buf, 2, 3) == 2 && SYS3(8, (uint64_t)fd, 0, 1) == 10,
           "pwrite64 writes at its offset and leaves the position alone");
    expect(SYS4(17, (uint64_t)fd, buf, 5, 2) == 5 && memcmp(kf_uptr(buf), "2XY56", 5) == 0 &&
           SYS3(8, (uint64_t)fd, 0, 1) == 10, "pread64 reads there, and does the same");
    expect(SYS4(18, (uint64_t)fd, buf, 1, 5000) == 1 && tmp_size("/tmp/p") == 5001u &&
           SYS4(17, (uint64_t)fd, buf, 4, 4000) == 4 && ((char *)kf_uptr(buf))[0] == 0,
           "a write past the end leaves a hole that reads as zeros");
    expect(SYS4(17, (uint64_t)fd, buf, 4, (uint64_t)-5) == -VIBEOS_EINVAL, "a negative offset is EINVAL");
    {
        long afd = tmp_open("/tmp/p", 0x401 /* O_WRONLY|O_APPEND */, 0);

        expect(afd >= 0 && SYS4(18, (uint64_t)afd, buf, 2, 0) == 2 && tmp_size("/tmp/p") == 5003u,
               "under O_APPEND pwrite64 writes at the end whatever its offset, as Linux does (pwrite04)");
        (void)SYS1(3, (uint64_t)afd);
    }
    expect(SYS1(22, fds) == 0 &&
           SYS4(17, (uint64_t)((int *)kf_uptr(fds))[0], buf, 4, 0) == -VIBEOS_ESPIPE,
           "pread64 on a pipe is ESPIPE");
    /* The vector forms. */
    v = (uint64_t *)kf_uptr(iov);
    v[0] = buf; v[1] = 3; v[2] = buf + 8; v[3] = 2;
    expect(sys(295, (uint64_t)fd, iov, 2, 0, 0, 0, 0) == 5 &&
           memcmp(kf_uptr(buf), "012", 3) == 0 && memcmp((char *)kf_uptr(buf) + 8, "XY", 2) == 0,
           "preadv fills each buffer in turn from the offset");
    memcpy(kf_uptr(buf), "abc", 3);
    memcpy((char *)kf_uptr(buf) + 8, "de", 2);
    expect(sys(296, (uint64_t)fd, iov, 2, 20, 0, 0, 0) == 5 &&
           SYS4(17, (uint64_t)fd, buf + 16, 5, 20) == 5 &&
           memcmp((char *)kf_uptr(buf) + 16, "abcde", 5) == 0, "pwritev gathers them at the offset");
    expect(sys(327, (uint64_t)fd, iov, 2, 0, 0, 2 /* RWF_DSYNC */, 0) == -VIBEOS_EOPNOTSUPP,
           "preadv2 refuses a flag rather than ignoring what it promises");
    expect(SYS3(8, (uint64_t)fd, 0, 0) == 0 && sys(327, (uint64_t)fd, iov, 2, (uint64_t)-1, 0, 0, 0) == 5 &&
           SYS3(8, (uint64_t)fd, 0, 1) == 5, "preadv2 at -1 uses and moves the position");
}

/* Sizes, durability, and the advice calls. */
static void t_truncate_and_sync(void) {
    uint64_t buf = 0, fds = 0;
    long fd, ro, dfd;
    int pr;

    fresh(95);
    buf = kf_ualloc(64);
    fds = kf_ualloc(8);
    fd = tmp_open("/tmp/t", 0x42, 0644);
    memcpy(kf_uptr(buf), "0123456789", 10);
    expect(SYS3(1, (uint64_t)fd, buf, 10) == 10, "ten bytes");
    expect(SYS2(77, (uint64_t)fd, 4) == 0 && tmp_size("/tmp/t") == 4u, "ftruncate shrinks");
    expect(SYS2(77, (uint64_t)fd, 8) == 0 && tmp_size("/tmp/t") == 8u &&
           SYS4(17, (uint64_t)fd, buf, 8, 0) == 8 && memcmp(kf_uptr(buf), "0123\0\0\0\0", 8) == 0,
           "and grows with zeros, not with what was cut off");
    expect(SYS2(77, (uint64_t)fd, (uint64_t)-1) == -VIBEOS_EINVAL, "a negative length is EINVAL");
    ro = tmp_open("/tmp/t", 0, 0);
    expect(SYS2(77, (uint64_t)ro, 1) == -VIBEOS_EINVAL && tmp_size("/tmp/t") == 8u,
           "ftruncate on a read-only descriptor is EINVAL");
    {
        /* A reader sees the file as it is now, not as it was when it opened. */
        uint64_t st = kf_ualloc(144);
        expect(SYS2(77, (uint64_t)fd, 300) == 0 && SYS2(5, (uint64_t)ro, st) == 0 &&
               *(uint64_t *)((uint8_t *)kf_uptr(st) + 48) == 300u &&
               SYS3(8, (uint64_t)ro, 0, 2) == 300,
               "fstat and SEEK_END through a read-only descriptor follow the file as it grows");
        expect(SYS2(77, (uint64_t)fd, 8) == 0, "back to eight");
    }
    expect(SYS2(76, ustr("/tmp/t"), 2) == 0 && tmp_size("/tmp/t") == 2u, "truncate by path");
    expect(SYS2(76, ustr("/tmp"), 0) == -VIBEOS_EISDIR, "truncate of a directory is EISDIR");
    expect(SYS2(76, ustr("/tmp/none"), 0) == -VIBEOS_ENOENT, "truncate of nothing is ENOENT");
    /* durability */
    dfd = tmp_open("/tmp", 0, 0);
    expect(SYS1(74, (uint64_t)fd) == 0 && SYS1(75, (uint64_t)fd) == 0 && SYS1(74, (uint64_t)dfd) == 0,
           "fsync and fdatasync succeed on a file and on a directory");
    expect(SYS1(22, fds) == 0, "a pipe");
    pr = ((int *)kf_uptr(fds))[0];
    expect(SYS1(74, (uint64_t)pr) == -VIBEOS_EINVAL, "fsync on a pipe is EINVAL");
    expect(SYS1(74, 99) == -VIBEOS_EBADF, "on nothing, EBADF");
    /* sync_file_range judges its arguments as Linux does (#26). */
    expect(SYS4(277, (uint64_t)fd, 0, 0, 2) == 0 && SYS4(277, (uint64_t)fd, 0, 0, 8) == -VIBEOS_EINVAL &&
               SYS4(277, (uint64_t)fd, (uint64_t)-1, 1, 2) == -VIBEOS_EINVAL &&
               SYS4(277, (uint64_t)fd, 0x7FFFFFFFFFFFFFFFull, 2, 2) == -VIBEOS_EINVAL &&
               SYS4(277, (uint64_t)pr, 0, 0, 2) == -VIBEOS_ESPIPE && SYS4(277, 99, 0, 0, 2) == -VIBEOS_EBADF,
           "sync_file_range: an unknown flag, a negative offset, a wrapping range, a pipe, nothing");
    expect(SYS0(162) == 0 && SYS1(306, (uint64_t)fd) == 0, "sync and syncfs");
    /* fallocate and the advice calls */
    expect(SYS4(285, (uint64_t)fd, 0, 0, 100) == 0 && tmp_size("/tmp/t") == 100u,
           "fallocate makes the file at least that long");
    expect(SYS4(285, (uint64_t)fd, 0, 0, 10) == 0 && tmp_size("/tmp/t") == 100u, "and never shorter");
    expect(SYS4(285, (uint64_t)fd, 1 /* KEEP_SIZE */, 0, 500) == 0 && tmp_size("/tmp/t") == 100u,
           "KEEP_SIZE leaves the size");
    expect(SYS4(285, (uint64_t)fd, 0, 0, 0) == -VIBEOS_EINVAL, "a zero length is EINVAL");
    expect(SYS4(285, (uint64_t)pr, 0, 0, 10) == -VIBEOS_ESPIPE, "fallocate on a pipe is ESPIPE");
    expect(SYS4(221, (uint64_t)fd, 0, 0, 2) == 0 && SYS4(221, (uint64_t)fd, 0, 0, 9) == -VIBEOS_EINVAL &&
           SYS4(221, (uint64_t)pr, 0, 0, 0) == -VIBEOS_ESPIPE,
           "fadvise accepts Linux's advice, refuses a number it does not have, and a pipe");
    expect(SYS3(187, (uint64_t)fd, 0, 10) == 0 && SYS3(187, (uint64_t)pr, 0, 10) == -VIBEOS_EINVAL,
           "readahead on a file, and not on a pipe");
}

/* sendfile and copy_file_range: the kernel does the copying. */
static void t_kernel_copies(void) {
    uint64_t buf = 0, off = 0, off2 = 0, fds = 0;
    long in, out;
    int pr, pw;
    uint32_t i;

    fresh(96);
    buf = kf_ualloc(6000);
    off = kf_ualloc(8);
    off2 = kf_ualloc(8);
    fds = kf_ualloc(8);
    in = tmp_open("/tmp/src", 0x42, 0644);
    for (i = 0; i < 6000u; i++) {
        ((uint8_t *)kf_uptr(buf))[i] = (uint8_t)(i * 7u + 5u);
    }
    expect(SYS3(1, (uint64_t)in, buf, 6000) == 6000, "a source of 6000 bytes");
    out = tmp_open("/tmp/dst", 0x42, 0644);
    *(uint64_t *)kf_uptr(off) = 100;
    expect(SYS4(40, (uint64_t)out, (uint64_t)in, off, 5000) == 5000 &&
           *(uint64_t *)kf_uptr(off) == 5100u && tmp_size("/tmp/dst") == 5000u,
           "sendfile copies from the offset given and moves it, across a page boundary");
    memset(kf_uptr(buf), 0, 6000);
    expect(SYS4(17, (uint64_t)out, buf, 5000, 0) == 5000 &&
           ((uint8_t *)kf_uptr(buf))[0] == (uint8_t)(100u * 7u + 5u) &&
           ((uint8_t *)kf_uptr(buf))[4999] == (uint8_t)(5099u * 7u + 5u),
           "and the bytes are the source's");
    expect(SYS3(8, (uint64_t)in, 0, 1) == 6000, "the source's position did not move: an offset was given");
    expect(SYS3(8, (uint64_t)in, 5990, 0) == 5990 && SYS4(40, (uint64_t)out, (uint64_t)in, 0, 100) == 10 &&
           SYS3(8, (uint64_t)in, 0, 1) == 6000,
           "without one it reads from the position, moves it, and stops at the end");
    expect(SYS4(40, (uint64_t)out, (uint64_t)in, 0, 0) == 0, "a count of zero copies nothing");
    expect(SYS1(22, fds) == 0, "a pipe");
    pr = ((int *)kf_uptr(fds))[0];
    pw = ((int *)kf_uptr(fds))[1];
    *(uint64_t *)kf_uptr(off) = 0;
    expect(SYS4(40, (uint64_t)pw, (uint64_t)in, off, 64) == 64 &&
           SYS3(0, (uint64_t)pr, buf, 64) == 64 && ((uint8_t *)kf_uptr(buf))[63] == (uint8_t)(63u * 7u + 5u),
           "sendfile into a pipe: any file that can be written");
    expect(SYS4(40, (uint64_t)out, (uint64_t)pr, 0, 10) == -VIBEOS_EINVAL,
           "but not out of one: the source needs positions");
    expect(SYS4(40, 99, (uint64_t)in, 0, 10) == -VIBEOS_EBADF, "a closed descriptor is EBADF");
    /* copy_file_range */
    *(uint64_t *)kf_uptr(off) = 10;
    *(uint64_t *)kf_uptr(off2) = 7000;
    expect(sys(326, (uint64_t)in, off, (uint64_t)out, off2, 20, 0, 0) == 20 &&
           *(uint64_t *)kf_uptr(off) == 30u && *(uint64_t *)kf_uptr(off2) == 7020u &&
           tmp_size("/tmp/dst") == 7020u, "copy_file_range between two offsets, both moved");
    expect(SYS4(17, (uint64_t)out, buf, 20, 7000) == 20 &&
           ((uint8_t *)kf_uptr(buf))[0] == (uint8_t)(10u * 7u + 5u), "the bytes arrived");
    *(uint64_t *)kf_uptr(off) = 0;
    *(uint64_t *)kf_uptr(off2) = 10;
    expect(sys(326, (uint64_t)in, off, (uint64_t)in, off2, 20, 0, 0) == -VIBEOS_EINVAL,
           "a range copied onto itself is EINVAL");
    *(uint64_t *)kf_uptr(off) = 100;   /* off_out + len wraps below this */
    *(uint64_t *)kf_uptr(off2) = 10;
    expect(sys(326, (uint64_t)in, off, (uint64_t)in, off2, ~0ull - 5u, 0, 0) == -VIBEOS_EINVAL &&
               tmp_size("/tmp/src") == 6000u,
           "an overlap is EINVAL however long the length: its end does not wrap (M-102)");
    expect(sys(326, (uint64_t)in, off, (uint64_t)out, off2, 20, 1, 0) == -VIBEOS_EINVAL,
           "a flag is EINVAL");
    expect(sys(326, (uint64_t)in, off, (uint64_t)pw, 0, 20, 0, 0) == -VIBEOS_EINVAL,
           "copy_file_range is between regular files");
}

/* The root filesystem, beside /tmp: the fake's own, a second implementation of
 * the same operations, as FAT is beside tmpfs. */
static void t_root_filesystem_writes(void) {
    uint64_t buf = 0;
    long fd;

    fresh(97);
    buf = kf_ualloc(64);
    fd = SYS3(2, ustr("/w"), 0x41, 0644);
    memcpy(kf_uptr(buf), "whole", 5);
    expect(fd >= 3 && SYS3(1, (uint64_t)fd, buf, 5) == 5 && SYS1(3, (uint64_t)fd) == 0,
           "a file written on the root filesystem");
    fd = SYS2(2, ustr("/w"), 0);
    expect(fd >= 3 && SYS3(0, (uint64_t)fd, buf + 16, 16) == 5 &&
           memcmp((char *)kf_uptr(buf) + 16, "whole", 5) == 0, "is there");
    expect(SYS4(17, (uint64_t)fd, buf, 3, 1) == 3 && memcmp(kf_uptr(buf), "hol", 3) == 0,
           "and pread64 works on it too");
    /* An existing one, written into: the open that finds the file, where a
     * new file takes the create path. O_WRONLY without O_TRUNC keeps what the
     * write does not cover - it used to replace the whole file. */
    fd = SYS2(2, ustr("/w"), 1);
    memcpy(kf_uptr(buf), "WH", 2);
    expect(fd >= 3 && SYS3(1, (uint64_t)fd, buf, 2) == 2 && SYS1(3, (uint64_t)fd) == 0,
           "an existing file on the root filesystem opens to be written");
    fd = SYS2(2, ustr("/w"), 0);
    expect(fd >= 3 && SYS3(0, (uint64_t)fd, buf + 32, 16) == 5 &&
           memcmp((char *)kf_uptr(buf) + 32, "WHole", 5) == 0,
           "and a write without O_TRUNC changes the bytes it covers and keeps the rest");
    {
        uint64_t iov = kf_ualloc(16);
        uint64_t *v = (uint64_t *)kf_uptr(iov);
        fd = SYS2(2, ustr("/w"), 2);
        memcpy(kf_uptr(buf), "XY", 2);
        v[0] = buf; v[1] = 2;
        expect(SYS4(18, (uint64_t)fd, buf, 2, 3) == 2 && sys(296, (uint64_t)fd, iov, 1, 0, 0, 0, 0) == 2 &&
               SYS4(17, (uint64_t)fd, buf + 48, 5, 0) == 5 &&
               memcmp((char *)kf_uptr(buf) + 48, "XYoXY", 5) == 0,
               "pwrite64 and pwritev write at their offsets there too");
        expect(SYS2(77, (uint64_t)fd, 100) == 0 && SYS2(76, ustr("/w"), 3) == 0 &&
               SYS3(8, (uint64_t)fd, 0, 2) == 3, "ftruncate grows it and truncate cuts it");
    }
}

/* A forked child starts where its parent is. */
static void t_fork_inherits_cwd(void) {
    uint64_t buf;
    long pid;
    int parent, child = -1;
    uint32_t i;

    parent = fresh(93);
    kf_fs_add("/w", 0, 0, 1);
    buf = kf_ualloc(16);
    (void)SYS1(80, ustr("/w"));
    pid = SYS0(57);
    for (i = 0; i < KF_SLOTS; i++) {
        if ((int)i != parent && ks_id((int)i)->pid == (uint32_t)pid) {
            child = (int)i;
        }
    }
    if (child < 0) {
        expect(0, "fork made a child");
        return;
    }
    kf_set_current(child);
    expect(SYS2(79, buf, 16) == 3 && strcmp((const char *)kf_uptr(buf), "/w") == 0,
           "the child's working directory is the parent's");
    (void)SYS1(80, ustr("/"));
    kf_set_current(parent);
    expect(SYS2(79, buf, 16) == 3, "and a chdir in the child does not move the parent");
}

/* ---- L1 step 5: names and metadata -------------------------------------------------- */

#define SYS5(nr, a, b, c, d, e) sys((nr), (a), (b), (c), (d), (e), 0, 0)
#define SYS6(nr, a, b, c, d, e, g) sys((nr), (a), (b), (c), (d), (e), (g), 0)
#define CWD ((uint64_t)(uint32_t)-100)
#define NOID ((uint64_t)(uint32_t)-1)

static long tmp_stat(const char *path, int follow, linux_stat_t *out) {
    uint64_t st = kf_ualloc(sizeof(*out));
    long r = SYS2(follow ? 4 : 6, ustr(path), st);
    memcpy(out, kf_uptr(st), sizeof(*out));
    return r;
}

static void tmp_put(const char *path, const char *text) {
    long fd = tmp_open(path, 0x241 /* O_CREAT|O_WRONLY|O_TRUNC */, 0644);
    (void)SYS3(1, (uint64_t)fd, ustr(text), strlen(text));
    (void)SYS1(3, (uint64_t)fd);
}

static int tmp_is(const char *path, const char *text) {
    uint64_t buf = kf_ualloc(64);
    long fd = tmp_open(path, 0, 0);
    long n = fd < 0 ? -1 : SYS3(0, (uint64_t)fd, buf, 64);
    if (fd >= 0) {
        (void)SYS1(3, (uint64_t)fd);
    }
    return n == (long)strlen(text) && memcmp(kf_uptr(buf), text, strlen(text)) == 0;
}

static int tmp_gone(const char *path) {
    linux_stat_t st;
    return tmp_stat(path, 0, &st) == -VIBEOS_ENOENT;
}

/* A filesystem that writes nothing, mounted at /ro: one empty directory. What
 * every call here answers from it is EROFS, and none of them was asked which
 * filesystem it was talking to. */
static int ro_lookup(void *fs, const char *path, vibeos_fs_node_t *out) {
    (void)fs;
    if (path[0] != 0 && !(path[0] == '/' && path[1] == 0)) {
        return -1;
    }
    out->id = 1;
    out->is_dir = 1;
    return 0;
}

static long ro_read_at(void *fs, const vibeos_fs_node_t *node, uint64_t offset, void *buf,
                       uint32_t len) {
    (void)fs; (void)node; (void)offset; (void)buf; (void)len;
    return 0;
}

static const vibeos_fs_ops_t g_ro_ops = { .lookup = ro_lookup, .read_at = ro_read_at };
static vibeos_fsmount_t g_ro;

static void mount_ro(void) {
    (void)vibeos_fs_mount(&g_ro, &g_ro_ops, 0, "ro");
    (void)vibeos_fs_attach("/ro", &g_ro);
}

/* Mount options (hierarchy F2 step 4), on /tmp - a filesystem that could do
 * everything asked, so each refusal is the option's and not the driver's. */
static void t_mount_options(void) {
    vibeos_fsmount_t *m = 0, *d = 0;
    const char *tail = 0;
    uint64_t ufs = kf_ualloc(sizeof(linux_statfs_t));
    linux_statfs_t *sf = (linux_statfs_t *)kf_uptr(ufs);
    long fd, r;

    fresh(100);
    tmp_put("/tmp/keep", "kept");
    (void)SYS2(83, ustr("/tmp/od"), 0755);
    tmp_put("/tmp/prog", "not an ELF");
    (void)SYS2(90, ustr("/tmp/prog"), 0755);
    expect(vibeos_fs_resolve("/tmp/keep", &m, &tail) == 0 && m, "/tmp resolves to its mount");
    if (!m) {
        return;
    }

    vibeos_fs_set_flags(m, VIBEOS_MNT_RO);
    expect(tmp_open("/tmp/new", 0x41, 0644) == -VIBEOS_EROFS, "ro: creating a file is EROFS");
    expect(tmp_open("/tmp/keep", 1, 0) == -VIBEOS_EROFS, "ro: opening one to write is EROFS");
    r = SYS2(83, ustr("/tmp/d2"), 0755);
    expect(r == -VIBEOS_EROFS, "ro: mkdir is EROFS");
    r = SYS1(87, ustr("/tmp/keep"));
    expect(r == -VIBEOS_EROFS, "ro: unlink is EROFS");
    r = SYS1(84, ustr("/tmp/od"));
    expect(r == -VIBEOS_EROFS, "ro: rmdir is EROFS");
    r = SYS2(82, ustr("/tmp/keep"), ustr("/tmp/k2"));
    expect(r == -VIBEOS_EROFS, "ro: rename is EROFS");
    expect(SYS2(90, ustr("/tmp/keep"), 0600) == -VIBEOS_EROFS && SYS2(76, ustr("/tmp/keep"), 0) == -VIBEOS_EROFS,
           "ro: chmod and truncate are EROFS");
    expect(SYS2(88, ustr("/tmp/keep"), ustr("/tmp/l")) == -VIBEOS_EROFS && SYS2(86, ustr("/tmp/keep"), ustr("/tmp/h")) == -VIBEOS_EROFS,
           "ro: symlink and link are EROFS");
    expect(tmp_is("/tmp/keep", "kept"), "ro: reading is not refused");
    expect(SYS2(137, ustr("/tmp/keep"), ufs) == 0 && sf->f_flags == 1, "ro: statfs says ST_RDONLY and nothing else");
    expect(SYS2(21, ustr("/tmp/keep"), 2) == -VIBEOS_EROFS, "ro: access(W_OK) is EROFS");

    vibeos_fs_set_flags(m, 0);

    /* nodev on /dev itself: no filesystem here can make a device node, so the
     * one place a node exists is where the option is tried. */
    expect(vibeos_fs_resolve("/dev/null", &d, &tail) == 0 && d, "/dev resolves to its mount");
    if (d) {
        vibeos_fs_set_flags(d, VIBEOS_MNT_NODEV);
        expect(tmp_open("/dev/null", 2, 0) == -VIBEOS_EACCES, "nodev: a device node does not open");
        vibeos_fs_set_flags(d, 0);
        fd = tmp_open("/dev/null", 2, 0);
        expect(fd >= 3, "without nodev the same node opens");
        if (fd >= 3) {
            (void)SYS1(3, (uint64_t)fd);
        }
    }
    vibeos_fs_set_flags(m, VIBEOS_MNT_NODEV);
    expect(tmp_is("/tmp/keep", "kept"), "nodev: a regular file still opens");

    vibeos_fs_set_flags(m, VIBEOS_MNT_NOEXEC);
    expect(SYS3(59, ustr("/tmp/prog"), 0, 0) == -VIBEOS_EACCES, "noexec: execve is EACCES, the superuser included");
    vibeos_fs_set_flags(m, 0);
    expect(SYS3(59, ustr("/tmp/prog"), 0, 0) != -VIBEOS_EACCES, "without noexec it is refused for what the file is");
    {
        /* M-225: a name with a line in it is logged as one line. */
        size_t mark = strlen(kf_console());
        tmp_put("/tmp/p\n[SCHED] forged", "MZxx");   /* reaches the image, which the fake refuses */
        (void)SYS2(90, ustr("/tmp/p\n[SCHED] forged"), 0755);
        expect(SYS3(59, ustr("/tmp/p\n[SCHED] forged"), 0, 0) == -VIBEOS_ENOMEM &&
               strstr(kf_console() + mark, "image rejected: /tmp/p\\x0a[SCHED] forged") != 0,
               "execve reached the image and logged the path escaped (M-225)");
        {
            /* M-268: what fits, one too many, and one string too long. */
            uint64_t vec = kf_ualloc(8u * 1026u), word = ustr("x"), big = kf_ualloc(70000u);
            uint64_t *v = (uint64_t *)kf_uptr(vec);
            uint32_t i;

            for (i = 0; i < 1025u; i++) {
                v[i] = word;
            }
            v[1024] = v[1025] = 0;
            expect(SYS3(59, ustr("/tmp/p\n[SCHED] forged"), vec, vec) == -VIBEOS_ENOMEM,
                   "1024 arguments and as many variables reach the image");
            v[1024] = word;
            expect(SYS3(59, ustr("/tmp/p\n[SCHED] forged"), vec, 0) == -VIBEOS_E2BIG, "one more is E2BIG");
            memset(kf_uptr(big), 'a', 69999u);
            v[0] = big;
            v[1] = 0;
            expect(SYS3(59, ustr("/tmp/p\n[SCHED] forged"), 0, vec) == -VIBEOS_E2BIG,
                   "and so is a variable past 64 KiB, not a shorter one");
        }
        expect(strstr(kf_console() + mark, "\n[SCHED] forged") == 0,
               "a path with a newline in it cannot write a kernel line of its own (M-225)");
    }

    vibeos_fs_set_flags(m, VIBEOS_MNT_NOSUID | VIBEOS_MNT_NODEV | VIBEOS_MNT_NOEXEC);
    expect(SYS2(137, ustr("/tmp/keep"), ufs) == 0 && sf->f_flags == (2 | 4 | 8), "statfs says ST_NOSUID|ST_NODEV|ST_NOEXEC");
    vibeos_fs_set_flags(m, 0);

    /* umask= on a mount (M-152): every node it reports loses those bits, so
     * the ESP's swap file stops being readable by everyone. */
    {
        linux_stat_t ks;

        (void)SYS2(90, ustr("/tmp/keep"), 0644);
        vibeos_fs_set_umask(m, 077u);
        expect(tmp_stat("/tmp/keep", 1, &ks) == 0 && (ks.st_mode & 0777u) == 0600u,
               "a mount's umask takes its bits off what stat says");
        vibeos_fs_set_umask(m, 0u);
        expect(tmp_stat("/tmp/keep", 1, &ks) == 0 && (ks.st_mode & 0777u) == 0644u, "and only while it is set");
    }
    expect(SYS2(137, ustr("/tmp/keep"), ufs) == 0 && sf->f_flags == 0, "and nothing once they are gone");
}

/* Unmount with a descriptor open (hierarchy F2 step 5): EBUSY while it is,
 * nothing changed by the refusal, and the unmount goes once it is closed. */
static void t_umount_busy(void) {
    uint64_t buf = kf_ualloc(512);
    long fd;

    fresh(100);
    mount_ro();
    fd = SYS2(2, ustr("/ro"), 0x10000 /* O_DIRECTORY */);
    expect(fd >= 3, "a directory on /ro opens");
    expect(vibeos_fs_umount("/ro") == -VIBEOS_EBUSY, "unmounting it while open is EBUSY");
    expect(SYS3(217, (uint64_t)fd, buf, 512) >= 0, "and the descriptor that kept it still reads");
    expect(vibeos_fs_umount("/") == -VIBEOS_EBUSY, "a mount with others beneath it is EBUSY");
    expect(vibeos_fs_umount("/r") == -VIBEOS_EINVAL && vibeos_fs_umount("/ro/x") == -VIBEOS_EINVAL,
           "a path that is not a mount point is EINVAL");
    (void)SYS1(3, (uint64_t)fd);
    expect(vibeos_fs_umount("/ro") == 0, "closed, it unmounts");
    expect(vibeos_fs_umount("/ro") == -VIBEOS_EINVAL, "and is not there to unmount twice");
    mount_ro();
}

/* mount(2) and umount2(2) (hierarchy F2 step 6). */
static void t_mount_syscalls(void) {
    uint64_t ufs = kf_ualloc(sizeof(linux_statfs_t));
    linux_statfs_t *sf = (linux_statfs_t *)kf_uptr(ufs);
    linux_stat_t st;
    long fd;

    fresh(100);
    (void)SYS2(83, ustr("/tmp/m"), 0755);
    tmp_put("/tmp/file", "x");
    expect(SYS5(165, ustr("none"), ustr("/tmp/m"), ustr("tmpfs"), 0, ustr("size=64k,mode=0700")) == 0,
           "mount puts a tmpfs on a directory");
    expect(tmp_stat("/tmp/m", 1, &st) == 0 && (st.st_mode & 07777u) == 0700u, "with the mode its data asked for");
    expect(SYS2(137, ustr("/tmp/m"), ufs) == 0 && sf->f_type == 0x01021994 && sf->f_flags == 0,
           "statfs says tmpfs, with no options");
    tmp_put("/tmp/m/x", "on the new mount");
    expect(tmp_is("/tmp/m/x", "on the new mount"), "a file written there reads back");
    fd = tmp_open("/tmp/m/x", 0, 0);
    expect(SYS2(166, ustr("/tmp/m"), 0) == -VIBEOS_EBUSY, "umount2 with it open is EBUSY");
    (void)SYS1(3, (uint64_t)fd);
    expect(SYS2(166, ustr("/tmp/m"), 0) == 0, "closed, umount2 takes it out");
    expect(tmp_gone("/tmp/m/x"), "and what it held is no longer there");
    expect(SYS2(166, ustr("/tmp/m"), 0) == -VIBEOS_EINVAL, "a directory nothing is mounted on is EINVAL");

    expect(SYS5(165, ustr("none"), ustr("/tmp/m"), ustr("tmpfs"), 1 | 8, 0) == 0 &&
           SYS2(137, ustr("/tmp/m"), ufs) == 0 && sf->f_flags == (1 | 8),
           "MS_RDONLY|MS_NOEXEC are the mount's options");
    expect(tmp_open("/tmp/m/y", 0x41, 0644) == -VIBEOS_EROFS, "and a read-only mount refuses a file");
    expect(SYS2(166, ustr("/tmp/m"), 2 /* MNT_DETACH */) == -VIBEOS_EINVAL, "MNT_DETACH is refused, not pretended");
    expect(SYS2(166, ustr("/tmp/m"), 0) == 0, "umount2 again");
    expect(SYS5(165, ustr("none"), ustr("/tmp/m"), ustr("tmpfs"), 0xC0ED0000u, 0) == 0 &&
           SYS2(166, ustr("/tmp/m"), 0) == 0, "the old magic number in the flags means nothing");

    expect(SYS5(165, ustr("none"), ustr("/tmp/m"), ustr("tmpfs"), 32 /* MS_REMOUNT */, 0) == -VIBEOS_EINVAL,
           "MS_REMOUNT is EINVAL");
    expect(SYS5(165, ustr("none"), ustr("/tmp/m"), ustr("tmpfs"), 0, ustr("noexce")) == -VIBEOS_EINVAL,
           "an option nobody knows is EINVAL");
    expect(SYS5(165, ustr("/dev/sda1"), ustr("/tmp/m"), ustr("ext4"), 0, 0) == -VIBEOS_ENODEV,
           "a device path names no volume: ENODEV");
    expect(SYS5(165, ustr("UUID=0b3e9c4a"), ustr("/tmp/m"), ustr("ext4"), 0, 0) == -VIBEOS_ENOENT,
           "a UUID no volume carries is ENOENT");
    expect(SYS5(165, ustr("none"), ustr("/tmp/file"), ustr("tmpfs"), 0, 0) == -VIBEOS_ENOTDIR,
           "a file is not a mount point");
    expect(SYS5(165, ustr("none"), ustr("/tmp/nope"), ustr("tmpfs"), 0, 0) == -VIBEOS_ENOENT,
           "nor is nothing");
    expect(SYS5(165, ustr("proc"), ustr("/tmp/m"), ustr("proc"), 0, 0) == -VIBEOS_EBUSY,
           "/proc's one instance is in use");

    (void)SYS1(105, 1000);   /* setuid: nobody special */
    expect(SYS5(165, ustr("none"), ustr("/tmp/m"), ustr("tmpfs"), 0, 0) == -VIBEOS_EPERM &&
           SYS2(166, ustr("/tmp"), 0) == -VIBEOS_EPERM, "mount and umount2 are the superuser's");
}

/* The file or directory `path` names: its inode and its device. */
static uint64_t named_by(const char *path) {
    linux_stat_t st;

    return tmp_stat(path, 1, &st) == 0 ? st.st_ino * 65536u + st.st_dev : 0u;
}

/* And the one open gives for it. */
static uint64_t opened_by(const char *path) {
    uint64_t u = kf_ualloc(sizeof(linux_stat_t));
    const linux_stat_t *st = (const linux_stat_t *)kf_uptr(u);
    long fd = tmp_open(path, 0, 0), r;

    if (fd < 0) {
        return 0;
    }
    r = SYS2(5, (uint64_t)fd, u);
    (void)SYS1(3, (uint64_t)fd);
    return r == 0 ? st->st_ino * 65536u + st->st_dev : 0u;
}

/* One name, one answer (M-172): whatever way a name is written, open and mount
 * act on the file stat says it is, and never on one of the same name where
 * another call would have looked. exec has its own (M-163). */
static void t_same_name(void) {
    static const char *const ways[] = { "n", "./n", "../w/n", "/tmp/w/n", "/tmp/l/n", "ln", "m/../n" };
    static const char *const at[] = { "m", "./m", "../w/m", "/tmp/l/m", "lm" };
    uint64_t want, buf = kf_ualloc(4096);
    uint32_t i;
    long fd, n;

    fresh(100);
    (void)SYS2(83, ustr("/tmp/w"), 0755);
    (void)SYS2(83, ustr("/tmp/w/m"), 0755);
    (void)SYS2(83, ustr("/tmp/m"), 0755);        /* the decoys */
    tmp_put("/tmp/n", "decoy");
    tmp_put("/tmp/w/n", "the one");
    (void)SYS2(88, ustr("w"), ustr("/tmp/l"));
    (void)SYS2(88, ustr("n"), ustr("/tmp/w/ln"));
    (void)SYS2(88, ustr("m"), ustr("/tmp/w/lm"));
    want = named_by("/tmp/w/n");
    expect(SYS1(80, ustr("/tmp/w")) == 0 && want != 0u && want != named_by("/tmp/n"), "two files of one name");
    for (i = 0; i < sizeof(ways) / sizeof(ways[0]); i++) {
        expect(named_by(ways[i]) == want && opened_by(ways[i]) == want && tmp_is(ways[i], "the one"), ways[i]);
    }
    for (i = 0; i < sizeof(at) / sizeof(at[0]); i++) {
        const uint64_t before = named_by(at[i]);

        expect(SYS5(165, ustr("none"), ustr(at[i]), ustr("tmpfs"), 0, 0) == 0 && named_by(at[i]) != before &&
                   named_by("/tmp/w/m") == named_by(at[i]) && named_by("/tmp/m") != named_by(at[i]), at[i]);
        expect(SYS2(166, ustr(at[i]), 0) == 0 && named_by(at[i]) == before, "and umount2 by the same name");
    }
    /* A directory's name may have in it what a line of text is cut at. */
    (void)SYS2(83, ustr("/tmp/w/a b\n"), 0755);
    want = named_by("a b\n");
    expect(SYS5(165, ustr("none"), ustr("a b\n"), ustr("tmpfs"), 4 /* MS_NODEV */, 0) == 0 && named_by("a b\n") != want,
           "a directory with a space in its name is mounted on");
    fd = tmp_open("/proc/mounts", 0, 0);
    n = SYS3(0, (uint64_t)fd, buf, 4095);
    ((char *)kf_uptr(buf))[n > 0 ? n : 0] = 0;
    (void)SYS1(3, (uint64_t)fd);
    expect(strstr((const char *)kf_uptr(buf), "tmpfs /tmp/w/a\\040b\\012 tmpfs rw,nodev 0 0\n") != 0, "and listed as Linux writes it");
    expect(SYS2(166, ustr("a b\n"), 0) == 0, "and unmounted");
    expect(SYS5(165, ustr("none"), ustr("/"), ustr("tmpfs"), 0, 0) == -VIBEOS_EBUSY, "the root is taken");
}

static void t_rename(void) {
    long dfd;

    fresh(100);
    tmp_put("/tmp/a", "one");
    expect(SYS2(82, ustr("/tmp/a"), ustr("/tmp/b")) == 0 && tmp_gone("/tmp/a") && tmp_is("/tmp/b", "one"),
           "rename moves a name");
    tmp_put("/tmp/c", "two");
    expect(SYS2(82, ustr("/tmp/b"), ustr("/tmp/c")) == 0 && tmp_gone("/tmp/b") && tmp_is("/tmp/c", "one"),
           "rename over a file replaces it");
    tmp_put("/tmp/b", "x");
    expect(SYS5(316, CWD, ustr("/tmp/b"), CWD, ustr("/tmp/c"), 1) == -VIBEOS_EEXIST &&
           tmp_is("/tmp/b", "x") && tmp_is("/tmp/c", "one"),
           "RENAME_NOREPLACE refuses an existing name and changes nothing");
    expect(SYS5(316, CWD, ustr("/tmp/b"), CWD, ustr("/tmp/z"), 1) == 0 && tmp_is("/tmp/z", "x"),
           "and moves onto a free one");
    expect(SYS5(316, CWD, ustr("/tmp/z"), CWD, ustr("/tmp/y"), 8) == -VIBEOS_EINVAL,
           "a rename flag Linux does not have is EINVAL");
    expect(SYS2(82, ustr("/tmp/c"), ustr("/tmp/c")) == 0 && tmp_is("/tmp/c", "one"),
           "a name renamed onto itself is left alone");
    expect(SYS2(82, ustr("/tmp/nope"), ustr("/tmp/y")) == -VIBEOS_ENOENT, "renaming nothing is ENOENT");
    expect(SYS2(83, ustr("/tmp/d"), 0755) == 0, "a directory to rename against");
    expect(SYS2(82, ustr("/tmp/c"), ustr("/tmp/d")) == -VIBEOS_EISDIR, "a file over a directory is EISDIR");
    expect(SYS2(82, ustr("/tmp/d"), ustr("/tmp/c")) == -VIBEOS_ENOTDIR, "a directory over a file is ENOTDIR");
    expect(SYS2(82, ustr("/tmp/d"), ustr("/tmp/d/sub")) == -VIBEOS_EINVAL,
           "a directory into itself is EINVAL");
    expect(SYS2(82, ustr("/tmp/c"), ustr("/moved")) == -VIBEOS_EXDEV && tmp_is("/tmp/c", "one"),
           "a rename across two mounts is EXDEV");
    expect(SYS2(82, ustr("/tmp"), ustr("/tmp/x")) == -VIBEOS_EBUSY, "a mount's root is EBUSY");
    tmp_put("/tmp/d/in", "in");
    dfd = tmp_open("/tmp/d", 0x10000 /* O_DIRECTORY */, 0);
    expect(dfd >= 3 && SYS4(264, (uint64_t)dfd, ustr("in"), CWD, ustr("/tmp/out")) == 0 &&
           tmp_is("/tmp/out", "in") && tmp_gone("/tmp/d/in"), "renameat resolves against its directory");
    tmp_put("/tmp/d/kept", "kept");
    expect(SYS2(82, ustr("/tmp/d"), ustr("/tmp/e")) == 0 && tmp_is("/tmp/e/kept", "kept") &&
           tmp_gone("/tmp/d"), "a directory moves with what is in it");
    /* A filesystem that writes and cannot rename: the fake's root. */
    kf_fs_add("/f", "x", 1, 0);
    expect(SYS2(82, ustr("/f"), ustr("/g")) == -VIBEOS_EPERM,
           "a filesystem that cannot rename says EPERM, not ENOSYS");
    /* And there too an existing name is what NOREPLACE finds first: tmpfs
     * honours the flag itself, so it could not say whether the handler does. */
    kf_fs_add("/g2", "y", 1, 0);
    expect(SYS5(316, CWD, ustr("/f"), CWD, ustr("/g2"), 1) == -VIBEOS_EEXIST,
           "RENAME_NOREPLACE finds the existing name before the filesystem is asked");
    mount_ro();
    expect(SYS2(82, ustr("/ro"), ustr("/ro/x")) == -VIBEOS_EBUSY, "and a read-only mount's root is EBUSY too");
    expect(kf_lock_imbalance() == 0, "rename released every lock it took");
}

static void t_rmdir_and_links(void) {
    linux_stat_t a, b;
    uint64_t buf;
    long dfd;

    fresh(101);
    buf = kf_ualloc(64);
    expect(SYS2(83, ustr("/tmp/d"), 0700) == 0 && tmp_stat("/tmp/d", 1, &a) == 0 &&
           a.st_mode == (VIBEOS_S_IFDIR | 0700u), "mkdir keeps the mode it was given");
    expect(SYS2(83, ustr("/tmp/open"), 0777) == 0 && tmp_stat("/tmp/open", 1, &a) == 0 &&
           a.st_mode == (VIBEOS_S_IFDIR | 0755u), "less the umask");
    tmp_put("/tmp/d/f", "f");
    expect(SYS1(84, ustr("/tmp/d")) == -VIBEOS_ENOTEMPTY, "rmdir of a directory with something in it is ENOTEMPTY");
    expect(SYS1(84, ustr("/tmp/d/f")) == -VIBEOS_ENOTDIR, "rmdir of a file is ENOTDIR");
    expect(SYS1(87, ustr("/tmp/d/f")) == 0, "empty it");
    expect(SYS1(84, ustr("/tmp/d/.")) == -VIBEOS_EINVAL, "rmdir of '.' is EINVAL");
    expect(SYS1(84, ustr("/tmp/d/..")) == -VIBEOS_ENOTEMPTY, "rmdir of '..' is ENOTEMPTY");
    expect(SYS1(84, ustr("/tmp")) == -VIBEOS_EBUSY && SYS1(84, ustr("/")) == -VIBEOS_EBUSY,
           "rmdir of a mount's root is EBUSY");
    expect(SYS1(84, ustr("/tmp/nope")) == -VIBEOS_ENOENT, "rmdir of nothing is ENOENT");
    expect(SYS1(84, ustr("/tmp/d/")) == 0 && tmp_gone("/tmp/d"), "rmdir removes an empty directory");
    expect(SYS3(263, CWD, ustr("/tmp/open"), 0x200) == 0 && tmp_gone("/tmp/open"),
           "and unlinkat(AT_REMOVEDIR) is rmdir");
    expect(SYS3(263, CWD, ustr("/tmp/open"), 0x400) == -VIBEOS_EINVAL, "an unlinkat flag Linux lacks is EINVAL");

    /* A second name for one file. */
    tmp_put("/tmp/a", "shared");
    expect(SYS2(86, ustr("/tmp/a"), ustr("/tmp/l")) == 0 && tmp_stat("/tmp/a", 1, &a) == 0 &&
           tmp_stat("/tmp/l", 1, &b) == 0 && a.st_nlink == 2u && b.st_nlink == 2u &&
           a.st_ino == b.st_ino && a.st_dev == b.st_dev, "link makes a second name: one inode, two links");
    expect(SYS2(86, ustr("/tmp/a"), ustr("/tmp/l")) == -VIBEOS_EEXIST, "link onto an existing name is EEXIST");
    expect(SYS1(87, ustr("/tmp/a")) == 0 && tmp_is("/tmp/l", "shared") &&
           tmp_stat("/tmp/l", 1, &b) == 0 && b.st_nlink == 1u, "the file outlives its first name");
    expect(SYS2(83, ustr("/tmp/dir"), 0755) == 0 &&
           SYS2(86, ustr("/tmp/dir"), ustr("/tmp/dir2")) == -VIBEOS_EPERM, "a hard link to a directory is EPERM");
    expect(SYS2(86, ustr("/tmp/l"), ustr("/elsewhere")) == -VIBEOS_EXDEV, "a link across two mounts is EXDEV");
    kf_fs_add("/f", "x", 1, 0);
    expect(SYS2(86, ustr("/f"), ustr("/g")) == -VIBEOS_EPERM, "a filesystem without links says EPERM");

    /* A name whose contents are a path. */
    expect(SYS2(88, ustr("a-target"), ustr("/tmp/s")) == 0 && tmp_stat("/tmp/s", 0, &a) == 0 &&
           (a.st_mode & VIBEOS_S_IFMT) == VIBEOS_S_IFLNK && a.st_size == 8,
           "symlink makes a link, as long as its target's name");
    expect(tmp_stat("/tmp/s", 1, &a) == -VIBEOS_ENOENT, "whose target need not exist");
    memset(kf_uptr(buf), '#', 64);
    expect(SYS3(89, ustr("/tmp/s"), buf, 64) == 8 && memcmp(kf_uptr(buf), "a-target#", 9) == 0,
           "readlink gives its contents, not terminated");
    expect(SYS3(89, ustr("/tmp/s"), buf, 3) == 3 && memcmp(kf_uptr(buf), "a-ta", 4) == 0,
           "and cuts them to the buffer without complaint");
    expect(SYS3(89, ustr("/tmp/l"), buf, 64) == -VIBEOS_EINVAL, "readlink of what is not a link is EINVAL");
    expect(SYS2(88, ustr("l"), ustr("/tmp/s2")) == 0 && tmp_is("/tmp/s2", "shared"),
           "a relative target is resolved from the link's directory");
    expect(SYS2(88, ustr("x"), ustr("/tmp/s2")) == -VIBEOS_EEXIST, "symlink onto an existing name is EEXIST");
    /* Asked of the fake's root, which has no symbolic links: tmpfs refuses an
     * empty target itself, and so could not tell whether the handler does. */
    expect(SYS2(88, ustr(""), ustr("/s3")) == -VIBEOS_ENOENT,
           "an empty target is ENOENT, whatever the filesystem would have said");
    dfd = tmp_open("/tmp/dir", 0x10000, 0);
    expect(SYS3(266, ustr("../l"), (uint64_t)dfd, ustr("up")) == 0 && tmp_is("/tmp/dir/up", "shared"),
           "symlinkat resolves the new name against its directory");
    kf_fs_add("/h", "x", 1, 0);
    expect(SYS2(88, ustr("h"), ustr("/hs")) == -VIBEOS_EPERM, "a filesystem without symbolic links says EPERM");
    /* linkat links the link itself unless told to follow it. */
    expect(SYS5(265, CWD, ustr("/tmp/s2"), CWD, ustr("/tmp/h1"), 0) == 0 && tmp_stat("/tmp/h1", 0, &a) == 0 &&
           (a.st_mode & VIBEOS_S_IFMT) == VIBEOS_S_IFLNK, "linkat links a symbolic link itself");
    expect(SYS5(265, CWD, ustr("/tmp/s2"), CWD, ustr("/tmp/h2"), 0x400) == 0 &&
           tmp_stat("/tmp/h2", 0, &a) == 0 && (a.st_mode & VIBEOS_S_IFMT) == VIBEOS_S_IFREG,
           "and what it points at with AT_SYMLINK_FOLLOW");
    expect(SYS5(265, CWD, ustr("/tmp/l"), CWD, ustr("/tmp/h3"), 0x100) == -VIBEOS_EINVAL,
           "a linkat flag that is not linkat's is EINVAL");
    mount_ro();
    expect(SYS2(83, ustr("/ro/d"), 0755) == -VIBEOS_EROFS && SYS2(88, ustr("t"), ustr("/ro/s")) == -VIBEOS_EROFS &&
           SYS3(133, ustr("/ro/n"), 0100644, 0) == -VIBEOS_EROFS,
           "making anything on a filesystem that writes nothing is EROFS");
    expect(kf_lock_imbalance() == 0, "the name calls released every lock they took");
}

static void t_metadata(void) {
    linux_stat_t st, st2;
    linux_statx_t *sx;
    linux_statfs_t *sf;
    linux_timespec_t *ts;
    linux_timeval_t *tv;
    linux_utimbuf_t *ut;
    uint64_t ubuf, ufs, uts, fds;
    long fd, dfd;

    fresh(102);
    ubuf = kf_ualloc(sizeof(linux_statx_t));
    ufs = kf_ualloc(sizeof(linux_statfs_t));
    uts = kf_ualloc(32);
    fds = kf_ualloc(8);
    sx = (linux_statx_t *)kf_uptr(ubuf);
    sf = (linux_statfs_t *)kf_uptr(ufs);
    ts = (linux_timespec_t *)kf_uptr(uts);
    tv = (linux_timeval_t *)kf_uptr(uts);
    ut = (linux_utimbuf_t *)kf_uptr(uts);
    tmp_put("/tmp/m", "12345");
    kf_fs_add("/f", "x", 1, 0);
    (void)SYS2(88, ustr("m"), ustr("/tmp/s"));
    (void)SYS2(83, ustr("/tmp/d"), 0755);

    /* stat, lstat, statx. */
    expect(tmp_stat("/tmp/m", 1, &st) == 0 && st.st_mode == (VIBEOS_S_IFREG | 0644u) && st.st_size == 5,
           "stat reports a file");
    expect(st.st_blksize == 4096 && st.st_blocks == 1, "in pages to read by, in sectors to count by (M-262)");
    expect(tmp_stat("/tmp/s", 1, &st2) == 0 && st2.st_ino == st.st_ino &&
           tmp_stat("/tmp/s", 0, &st2) == 0 && (st2.st_mode & VIBEOS_S_IFMT) == VIBEOS_S_IFLNK,
           "stat follows a link and lstat does not");
    expect(tmp_stat("/f", 1, &st2) == 0 && st.st_dev != 0u && st2.st_dev != 0u && st.st_dev != st2.st_dev,
           "two filesystems are two devices");
    expect(SYS5(332, CWD, ustr("/tmp/m"), 0, 0x7ff, ubuf) == 0 && sx->stx_mask == 0x7ffu &&
           sx->stx_mode == (VIBEOS_S_IFREG | 0644u) && sx->stx_size == 5u && sx->stx_ino == st.st_ino &&
           sx->stx_dev_minor == st.st_dev && sx->stx_nlink == 1u && sx->stx_blksize == 4096u,
           "statx reports what stat does");
    expect(SYS5(332, CWD, ustr("/tmp/s"), 0x100, 0x7ff, ubuf) == 0 &&
           (sx->stx_mode & VIBEOS_S_IFMT) == VIBEOS_S_IFLNK, "and the link itself with AT_SYMLINK_NOFOLLOW");
    expect(SYS5(332, CWD, ustr("/tmp/m"), 0x6000, 0x7ff, ubuf) == -VIBEOS_EINVAL &&
           SYS5(332, CWD, ustr("/tmp/m"), 0, 0x80000000u, ubuf) == -VIBEOS_EINVAL &&
           SYS5(332, CWD, ustr("/tmp/m"), 0x10, 0x7ff, ubuf) == -VIBEOS_EINVAL,
           "both sync types at once, the reserved mask bit and an unknown flag are EINVAL");
    fd = tmp_open("/tmp/m", 2, 0);
    expect(SYS5(332, (uint64_t)fd, ustr(""), 0x1000, 0x7ff, ubuf) == 0 && sx->stx_size == 5u,
           "statx of a descriptor with AT_EMPTY_PATH");
    expect(SYS5(332, (uint64_t)fd, ustr(""), 0, 0x7ff, ubuf) == -VIBEOS_ENOENT,
           "and ENOENT for an empty path without it");
    (void)SYS2(293, fds, 0);
    expect(SYS5(332, (uint64_t)((int32_t *)kf_uptr(fds))[0], ustr(""), 0x1000, 0x7ff, ubuf) == 0 &&
           (sx->stx_mode & VIBEOS_S_IFMT) == VIBEOS_S_IFIFO && sx->stx_dev_minor == 0u,
           "a pipe is a FIFO to statx too, on no device");

    /* access. */
    expect(SYS2(21, ustr("/tmp/m"), 0) == 0 && SYS2(21, ustr("/tmp/m"), 6) == 0, "access: it exists, root reads and writes");
    expect(SYS2(21, ustr("/tmp/nope"), 0) == -VIBEOS_ENOENT, "access of nothing is ENOENT");
    expect(SYS2(21, ustr("/tmp/m"), 8) == -VIBEOS_EINVAL, "a mode bit access does not have is EINVAL");
    expect(SYS2(21, ustr("/tmp/m"), 1) == -VIBEOS_EACCES, "a file nobody may run is EACCES even for root");
    expect(SYS2(21, ustr("/tmp/d"), 1) == 0, "a directory may be searched");
    expect(SYS4(439, CWD, ustr("/tmp/m"), 4, 0x200) == 0 && SYS4(439, CWD, ustr("/tmp/m"), 4, 0x8000) == -VIBEOS_EINVAL &&
           SYS3(269, CWD, ustr("/tmp/m"), 4) == 0, "faccessat2 takes AT_EACCESS and refuses a flag it lacks");

    /* chmod. */
    expect(SYS2(90, ustr("/tmp/m"), 0755) == 0 && tmp_stat("/tmp/m", 1, &st) == 0 &&
           st.st_mode == (VIBEOS_S_IFREG | 0755u) && SYS2(21, ustr("/tmp/m"), 1) == 0,
           "chmod changes the permission bits, and the file may now be run");
    expect(SYS2(90, ustr("/tmp/s"), 0700) == 0 && tmp_stat("/tmp/m", 1, &st) == 0 &&
           (st.st_mode & 0777u) == 0700u, "chmod through a link changes what it points at");
    expect(SYS2(91, (uint64_t)fd, 0600) == 0 && tmp_stat("/tmp/m", 1, &st) == 0 && (st.st_mode & 0777u) == 0600u,
           "fchmod changes the file a descriptor names");
    expect(SYS2(91, (uint64_t)((int32_t *)kf_uptr(fds))[0], 0600) == -VIBEOS_EINVAL && SYS2(91, 99, 0600) == -VIBEOS_EBADF,
           "fchmod of a pipe is EINVAL and of nothing EBADF");
    expect(SYS4(452, CWD, ustr("/tmp/s"), 0777, 0x100) == -VIBEOS_EOPNOTSUPP,
           "a symbolic link has no mode of its own to change");
    expect(SYS4(452, CWD, ustr("/tmp/m"), 0640, 0x100) == 0 && SYS3(268, CWD, ustr("/tmp/m"), 0644) == 0 &&
           tmp_stat("/tmp/m", 1, &st) == 0 && (st.st_mode & 0777u) == 0644u, "fchmodat and fchmodat2 on a file");
    expect(SYS2(90, ustr("/tmp/nope"), 0644) == -VIBEOS_ENOENT, "chmod of nothing is ENOENT");

    /* chown. */
    expect(SYS2(90, ustr("/tmp/m"), 06755) == 0 && SYS3(92, ustr("/tmp/m"), 1000, 1001) == 0 &&
           tmp_stat("/tmp/m", 1, &st) == 0 && st.st_uid == 1000u && st.st_gid == 1001u,
           "chown changes owner and group");
    expect((st.st_mode & 07777u) == 0755u, "and takes set-user-id and set-group-id off the file");
    expect(SYS3(92, ustr("/tmp/m"), NOID, 5) == 0 && tmp_stat("/tmp/m", 1, &st) == 0 &&
           st.st_uid == 1000u && st.st_gid == 5u, "an id of -1 is left alone");
    expect(SYS3(94, ustr("/tmp/s"), 7, 7) == 0 && tmp_stat("/tmp/s", 0, &st2) == 0 && st2.st_uid == 7u &&
           tmp_stat("/tmp/m", 1, &st) == 0 && st.st_uid == 1000u, "lchown changes the link and not its target");
    expect(SYS3(93, (uint64_t)fd, 8, 9) == 0 && tmp_stat("/tmp/m", 1, &st) == 0 && st.st_uid == 8u && st.st_gid == 9u,
           "fchown changes the file a descriptor names");
    expect(SYS5(260, (uint64_t)fd, ustr(""), 10, 11, 0x1000) == 0 && tmp_stat("/tmp/m", 1, &st) == 0 &&
           st.st_uid == 10u, "fchownat with AT_EMPTY_PATH is fchown");
    expect(SYS5(260, CWD, ustr("/tmp/m"), 1, 1, 0x200) == -VIBEOS_EINVAL, "a fchownat flag it lacks is EINVAL");
    expect(SYS3(92, ustr("/f"), 1, 1) == -VIBEOS_EPERM, "a filesystem with no owners says EPERM");

    /* Times. */
    ts[0].tv_sec = 100; ts[0].tv_nsec = 5;
    ts[1].tv_sec = 200; ts[1].tv_nsec = 7;
    expect(SYS4(280, CWD, ustr("/tmp/m"), uts, 0) == 0 && tmp_stat("/tmp/m", 1, &st) == 0 &&
           st.st_atime == 100u && st.st_atime_nsec == 5u && st.st_mtime == 200u && st.st_mtime_nsec == 7u,
           "utimensat sets both times to the nanosecond");
    ts[0].tv_nsec = LINUX_UTIME_OMIT;
    ts[1].tv_sec = 300; ts[1].tv_nsec = 0;
    expect(SYS4(280, CWD, ustr("/tmp/m"), uts, 0) == 0 && tmp_stat("/tmp/m", 1, &st) == 0 &&
           st.st_atime == 100u && st.st_atime_nsec == 5u && st.st_mtime == 300u, "UTIME_OMIT leaves a time alone");
    ts[0].tv_nsec = LINUX_UTIME_OMIT; ts[1].tv_nsec = LINUX_UTIME_OMIT;
    expect(SYS4(280, CWD, ustr("/tmp/m"), uts, 0) == 0 && tmp_stat("/tmp/m", 1, &st) == 0 && st.st_mtime == 300u,
           "both omitted changes nothing");
    ts[0].tv_nsec = LINUX_UTIME_OMIT;
    ts[1].tv_sec = 0x4000000000000000ll; ts[1].tv_nsec = 0;
    expect(SYS4(280, CWD, ustr("/tmp/m"), uts, 0) == 0 && tmp_stat("/tmp/m", 1, &st) == 0 &&
           st.st_mtime == (int64_t)(~0ull / 1000000000ull),
           "a time past what is stored is held at the last one, not wrapped to an earlier one");
    ts[0].tv_sec = 1; ts[0].tv_nsec = 1000000000;
    expect(SYS4(280, CWD, ustr("/tmp/m"), uts, 0) == -VIBEOS_EINVAL, "a nanosecond field out of range is EINVAL");
    ts[0].tv_sec = 11; ts[0].tv_nsec = 0; ts[1].tv_sec = 12; ts[1].tv_nsec = 0;
    expect(SYS4(280, (uint64_t)fd, 0, uts, 0) == 0 && tmp_stat("/tmp/m", 1, &st) == 0 &&
           st.st_atime == 11u && st.st_mtime == 12u, "no path at all is the descriptor: futimens");
    expect(SYS4(280, CWD, ustr("/tmp/m"), 0, 0) == 0 && SYS4(280, CWD, ustr("/tmp/m"), uts, 0x200) == -VIBEOS_EINVAL,
           "no times at all is now, and a flag it lacks is EINVAL");
    ut->actime = 400; ut->modtime = 500;
    expect(SYS2(132, ustr("/tmp/m"), uts) == 0 && tmp_stat("/tmp/m", 1, &st) == 0 &&
           st.st_atime == 400u && st.st_mtime == 500u && st.st_mtime_nsec == 0u, "utime sets them to the second");
    ut->modtime = 0x4000000000000000ll;
    expect(SYS2(132, ustr("/tmp/m"), uts) == 0 && tmp_stat("/tmp/m", 1, &st) == 0 &&
               st.st_mtime == (int64_t)(~0ull / 1000000000ull),
           "utime holds a time past what is stored at the last one too (M-095)");
    tv[0].tv_sec = 1; tv[0].tv_usec = 999999; tv[1].tv_sec = 2; tv[1].tv_usec = 0;
    expect(SYS2(235, ustr("/tmp/m"), uts) == 0 && tmp_stat("/tmp/m", 1, &st) == 0 &&
           st.st_atime == 1u && st.st_atime_nsec == 999999000u && st.st_mtime == 2u,
           "utimes sets them to the microsecond");
    tv[0].tv_usec = 1000000;
    expect(SYS2(235, ustr("/tmp/m"), uts) == -VIBEOS_EINVAL, "a microsecond field out of range is EINVAL");
    tv[0].tv_sec = 21; tv[0].tv_usec = 0; tv[1].tv_sec = 22;
    dfd = tmp_open("/tmp", 0x10000, 0);
    expect(SYS3(261, (uint64_t)dfd, ustr("m"), uts) == 0 && tmp_stat("/tmp/m", 1, &st) == 0 &&
           st.st_atime == 21u && st.st_mtime == 22u, "futimesat resolves against its directory");

    /* statfs. */
    expect(SYS2(137, ustr("/tmp/m"), ufs) == 0 && sf->f_type == 0x01021994 && sf->f_bsize == 4096 &&
           sf->f_blocks > 0 && sf->f_bfree > 0 && sf->f_bfree <= sf->f_blocks && sf->f_namelen == 255 &&
           sf->f_flags == 0 && sf->f_fsid[0] == (int32_t)st.st_dev, "statfs describes the filesystem a file is on");
    memset(sf, 0xFF, sizeof(*sf));
    expect(SYS2(138, (uint64_t)fd, ufs) == 0 && sf->f_type == 0x01021994, "fstatfs the one a descriptor is on");
    expect(SYS2(138, (uint64_t)((int32_t *)kf_uptr(fds))[0], ufs) == -VIBEOS_ENOSYS && SYS2(138, 99, ufs) == -VIBEOS_EBADF,
           "a pipe is on none");
    expect(SYS2(137, ustr("/tmp/nope"), ufs) == -VIBEOS_ENOENT, "statfs of nothing is ENOENT");
    mount_ro();
    expect(SYS2(137, ustr("/ro"), ufs) == 0 && (sf->f_flags & 1) != 0, "a filesystem that writes nothing is ST_RDONLY");
    expect(SYS2(21, ustr("/ro"), 2) == -VIBEOS_EROFS && SYS2(21, ustr("/ro"), 4) == 0,
           "and writing there is EROFS to access, reading is not");
    expect(SYS2(90, ustr("/ro"), 0700) == -VIBEOS_EROFS && SYS3(92, ustr("/ro"), 1, 1) == -VIBEOS_EROFS &&
           SYS4(280, CWD, ustr("/ro"), 0, 0) == -VIBEOS_EROFS, "chmod, chown and utimensat there are EROFS");
    expect(kf_lock_imbalance() == 0, "the metadata calls released every lock they took");
}

static void t_mknod_and_openat2(void) {
    linux_stat_t st;
    linux_open_how_t *how;
    uint64_t uhow;
    long fd, dfd;

    fresh(103);
    uhow = kf_ualloc(64);
    how = (linux_open_how_t *)kf_uptr(uhow);
    expect(SYS3(133, ustr("/tmp/n"), 0100640, 0) == 0 && tmp_stat("/tmp/n", 1, &st) == 0 &&
           st.st_mode == (VIBEOS_S_IFREG | 0640u) && st.st_size == 0, "mknod makes a regular file");
    expect(SYS3(133, ustr("/tmp/n"), 0100640, 0) == -VIBEOS_EEXIST, "and refuses an existing name");
    expect(SYS3(133, ustr("/tmp/n0"), 0666, 0) == 0 && tmp_stat("/tmp/n0", 1, &st) == 0 &&
           st.st_mode == (VIBEOS_S_IFREG | 0644u), "no type at all is a regular file, less the umask");
    expect(SYS3(133, ustr("/tmp/nd"), 0040755, 0) == -VIBEOS_EPERM, "mknod does not make directories");
    expect(SYS3(133, ustr("/tmp/nx"), 0150644, 0) == -VIBEOS_EINVAL, "a type that is not one is EINVAL");
    (void)SYS2(83, ustr("/tmp/d"), 0755);
    dfd = tmp_open("/tmp/d", 0x10000, 0);
    expect(SYS4(259, (uint64_t)dfd, ustr("x"), 0100600, 0) == 0 && tmp_stat("/tmp/d/x", 1, &st) == 0,
           "mknodat resolves against its directory");

    memset(how, 0, 64);
    how->flags = 2;   /* O_RDWR */
    fd = SYS4(437, CWD, ustr("/tmp/n"), uhow, 24);
    expect(fd >= 3 && SYS3(1, (uint64_t)fd, ustr("ok"), 2) == 2 && tmp_is("/tmp/n", "ok"), "openat2 opens");
    expect(SYS4(437, CWD, ustr("/tmp/n"), uhow, 16) == -VIBEOS_EINVAL, "a structure shorter than the first is EINVAL");
    expect(SYS4(437, CWD, ustr("/tmp/n"), uhow, 40) >= 3, "a longer one whose extra is zero is accepted");
    ((uint8_t *)how)[33] = 1;
    expect(SYS4(437, CWD, ustr("/tmp/n"), uhow, 40) == -VIBEOS_E2BIG, "and E2BIG when the extra says something");
    ((uint8_t *)how)[33] = 0;
    how->flags = 2 | 0x8000;   /* O_LARGEFILE, which every 64-bit open carries */
    expect(SYS4(437, CWD, ustr("/tmp/n"), uhow, 24) >= 3, "a flag Linux has is accepted");
    how->flags = 2 | 0x4;
    expect(SYS4(437, CWD, ustr("/tmp/n"), uhow, 24) == -VIBEOS_EINVAL, "a flag Linux lacks is EINVAL - open would ignore it");
    how->flags = 2; how->mode = 0644;
    expect(SYS4(437, CWD, ustr("/tmp/n"), uhow, 24) == -VIBEOS_EINVAL, "a mode without O_CREAT is EINVAL");
    how->flags = 0x42; how->mode = 0600;
    expect(SYS4(437, CWD, ustr("/tmp/made"), uhow, 24) >= 3 && tmp_stat("/tmp/made", 1, &st) == 0 &&
           (st.st_mode & 0777u) == 0600u, "with O_CREAT the mode is the file's");
    how->flags = 0; how->mode = 0; how->resolve = 2;   /* RESOLVE_NO_MAGICLINKS */
    expect(SYS4(437, CWD, ustr("/tmp/n"), uhow, 24) >= 3, "RESOLVE_NO_MAGICLINKS is honoured: there are none");
    how->resolve = 0x40;
    expect(SYS4(437, CWD, ustr("/tmp/n"), uhow, 24) == -VIBEOS_EINVAL, "a resolve flag Linux lacks is EINVAL");
    how->resolve = 0x18;
    expect(SYS4(437, CWD, ustr("/tmp/n"), uhow, 24) == -VIBEOS_EINVAL, "BENEATH with IN_ROOT is EINVAL");
    how->resolve = 0x20;
    expect(SYS4(437, CWD, ustr("/tmp/n"), uhow, 24) == -VIBEOS_EAGAIN, "RESOLVE_CACHED is EAGAIN: ask again without it");
    expect(SYS4(437, CWD, ustr("/tmp/n"), 0x1000, 24) == -VIBEOS_EFAULT, "a structure outside user memory is EFAULT");
    expect(kf_lock_imbalance() == 0, "mknod and openat2 released every lock they took");
}

/* ---- L1 step 6: locks, directories, extended attributes ----------------------------- */

static long lock_op(long fd, int cmd, int type, int64_t start, int64_t len, linux_flock_t *out) {
    uint64_t u = kf_ualloc(sizeof(linux_flock_t));
    linux_flock_t *fl = (linux_flock_t *)kf_uptr(u);
    long r;

    memset(fl, 0, sizeof(*fl));
    fl->l_type = (int16_t)type;
    fl->l_start = start;
    fl->l_len = len;
    r = SYS3(72, (uint64_t)fd, (uint64_t)cmd, u);
    if (out) {
        *out = *fl;
    }
    return r;
}

static int slot_of_pid(long pid) {
    uint32_t i;
    for (i = 0; i < KF_SLOTS; i++) {
        if (ks_id((int)i)->pid == (uint32_t)pid) {
            return (int)i;
        }
    }
    return -1;
}

static void t_record_locks(void) {
    linux_flock_t fl;
    kf_outcome_t how;
    int parent, child;
    long fd, fd2, cfd, pid;
    uint64_t u;

    parent = fresh(110);
    tmp_put("/tmp/db", "0123456789");
    fd = tmp_open("/tmp/db", 2, 0);
    expect(lock_op(fd, 6 /* F_SETLK */, 1 /* F_WRLCK */, 0, 4, 0) == 0, "F_SETLK takes a write lock");
    expect(lock_op(fd, 5 /* F_GETLK */, 1, 0, 10, &fl) == 0 && fl.l_type == 2 /* F_UNLCK */,
           "the holder's own lock is not in its way");
    pid = SYS0(57);
    expect(pid > 0, "fork");
    child = slot_of_pid(pid);
    kf_set_current(child);
    cfd = tmp_open("/tmp/db", 2, 0);
    expect(lock_op(cfd, 6, 0 /* F_RDLCK */, 2, 2, 0) == -VIBEOS_EAGAIN, "another process is refused the range");
    expect(lock_op(fd, 6, 0, 2, 2, 0) == -VIBEOS_EAGAIN,
           "through the inherited descriptor too: the lock is the process's, not the descriptor's");
    expect(lock_op(cfd, 5, 0, 0, 0, &fl) == 0 && fl.l_type == 1 && fl.l_whence == 0 && fl.l_start == 0 &&
           fl.l_len == 4 && fl.l_pid == 110, "F_GETLK names the lock in the way and who holds it");
    expect(lock_op(cfd, 6, 1, 4, 0, 0) == 0, "the rest of the file, to its end, is free");
    kf_set_current(parent);
    expect(lock_op(fd, 5, 0, 100, 1, &fl) == 0 && fl.l_type == 1 && fl.l_start == 4 && fl.l_len == 0 &&
           fl.l_pid == (int32_t)pid, "a lock to the end of the file is reported with length 0");
    /* Waiting: the child holds [4, end); the parent asks and waits. */
    u = kf_ualloc(sizeof(fl));
    memset(kf_uptr(u), 0, sizeof(fl));
    ((linux_flock_t *)kf_uptr(u))->l_type = 1;
    ((linux_flock_t *)kf_uptr(u))->l_start = 6;
    ((linux_flock_t *)kf_uptr(u))->l_len = 1;
    (void)sys(72, (uint64_t)fd, 7 /* F_SETLKW */, u, 0, 0, 0, &how);
    expect(how == KF_BLOCKED, "F_SETLKW waits for a lock it cannot have");
    kf_set_current(child);
    ((linux_flock_t *)kf_uptr(u))->l_start = 1;
    expect(SYS3(72, (uint64_t)cfd, 7, u) == -VIBEOS_EDEADLK,
           "and the holder waiting for the waiter is EDEADLK, not two waits for ever");
    /* Unlocking the middle of a range. */
    expect(lock_op(cfd, 6, 2 /* F_UNLCK */, 6, 2, 0) == 0, "the child gives back two bytes of its range");
    kf_set_current(parent);
    expect(lock_op(fd, 6, 1, 6, 2, 0) == 0 && lock_op(fd, 6, 1, 8, 1, 0) == -VIBEOS_EAGAIN &&
           lock_op(fd, 6, 1, 5, 1, 0) == -VIBEOS_EAGAIN, "exactly those two are free");
    /* POSIX's rule: closing any descriptor for the file drops the process's locks on it. */
    fd2 = tmp_open("/tmp/db", 0, 0);
    expect(SYS1(3, (uint64_t)fd2) == 0, "the parent closes another descriptor for the file");
    kf_set_current(child);
    expect(lock_op(cfd, 6, 1, 0, 4, 0) == 0, "and its locks on the file are gone, whichever descriptor took them");
    /* Access modes, ranges and bad requests - on a second file, where nobody
     * holds anything yet. */
    {
        long p2, r2, c2;
        uint64_t w = kf_ualloc(sizeof(fl));
        linux_flock_t *p = (linux_flock_t *)kf_uptr(w);

        kf_set_current(parent);
        tmp_put("/tmp/db2", "0123456789");
        p2 = tmp_open("/tmp/db2", 2, 0);
        r2 = tmp_open("/tmp/db2", 0, 0);
        expect(lock_op(r2, 6, 1, 20, 1, 0) == -VIBEOS_EBADF, "a write lock needs a descriptor open for writing");
        expect(lock_op(r2, 6, 0, 20, 1, 0) == 0, "a read lock does not");
        expect(lock_op(p2, 6, 1, -1, 1, 0) == -VIBEOS_EINVAL, "a range that starts before the file is EINVAL");
        expect(lock_op(p2, 6, 1, 30, -5, 0) == 0, "a negative length is the bytes before the start");
        kf_set_current(child);
        c2 = tmp_open("/tmp/db2", 2, 0);
        expect(lock_op(c2, 5, 1, 22, 20, &fl) == 0 && fl.l_type == 1 && fl.l_start == 25 && fl.l_len == 5,
               "exactly those");
        expect(lock_op(c2, 6, 3, 0, 1, 0) == -VIBEOS_EINVAL && lock_op(c2, 5, 2, 0, 1, 0) == -VIBEOS_EINVAL,
               "a lock type that is none, and F_GETLK asked about an unlock, are EINVAL");
        expect(SYS3(72, 99, 6, kf_ualloc(32)) == -VIBEOS_EBADF && SYS3(72, (uint64_t)c2, 6, 0x1000) == -VIBEOS_EFAULT,
               "no descriptor is EBADF, no structure EFAULT");
        /* A lock at SEEK_END is where the file ends now. */
        memset(p, 0, sizeof(*p));
        p->l_type = 1; p->l_whence = 2 /* SEEK_END */; p->l_start = 0; p->l_len = 5;
        expect(SYS3(72, (uint64_t)c2, 6, w) == 0, "a lock from the end of the file");
        kf_set_current(parent);
        expect(lock_op(p2, 5, 1, 0, 20, &fl) == 0 && fl.l_type == 1 && fl.l_start == 10 && fl.l_len == 5 &&
               fl.l_pid == (int32_t)pid, "is at the file's size");
    }
    /* Exit gives everything back: what the architecture's exit path calls
     * when the last thread of a process has left. */
    linux_locks_exit((uint32_t)pid);
    expect(lock_op(fd, 6, 1, 0, 0, 0) == 0, "a process that exits leaves no locks behind");
    expect(kf_lock_imbalance() == 0, "the lock calls released every kernel lock they took");
}

static void t_description_locks(void) {
    linux_flock_t fl;
    kf_outcome_t how;
    long a, b, c;

    fresh(111);
    tmp_put("/tmp/f", "x");
    a = tmp_open("/tmp/f", 2, 0);
    b = tmp_open("/tmp/f", 2, 0);
    /* flock: the description's, whole-file. */
    expect(SYS2(73, (uint64_t)a, 2 /* LOCK_EX */) == 0, "flock takes the file");
    expect(SYS2(73, (uint64_t)b, 2 | 4 /* LOCK_NB */) == -VIBEOS_EAGAIN &&
           SYS2(73, (uint64_t)b, 1 | 4) == -VIBEOS_EAGAIN,
           "another description of the same process is refused: the lock is the description's");
    (void)sys(73, (uint64_t)b, 1, 0, 0, 0, 0, &how);
    expect(how == KF_BLOCKED, "and waits without LOCK_NB");
    c = SYS1(32, (uint64_t)a);
    expect(SYS2(73, (uint64_t)c, 2 | 4) == 0, "a dup is the same description and already holds it");
    expect(SYS2(73, (uint64_t)a, 1) == 0 && SYS2(73, (uint64_t)b, 1 | 4) == 0,
           "converted to shared, another description shares it");
    expect(SYS2(73, (uint64_t)a, 2 | 4) == -VIBEOS_EAGAIN, "and it cannot go back to exclusive while shared");
    expect(SYS2(73, (uint64_t)b, 8 /* LOCK_UN */) == 0 && SYS2(73, (uint64_t)a, 2 | 4) == 0,
           "until the other lets go");
    expect(SYS1(3, (uint64_t)a) == 0 && SYS2(73, (uint64_t)b, 2 | 4) == -VIBEOS_EAGAIN,
           "closing one of two descriptors for a description keeps its lock");
    expect(SYS1(3, (uint64_t)c) == 0 && SYS2(73, (uint64_t)b, 2 | 4) == 0,
           "closing the last gives it back");
    expect(SYS2(73, (uint64_t)b, 3) == -VIBEOS_EINVAL && SYS2(73, (uint64_t)b, 0) == -VIBEOS_EINVAL &&
           SYS2(73, 99, 1) == -VIBEOS_EBADF, "two operations at once or none are EINVAL, no descriptor EBADF");
    /* flock and fcntl do not see each other. */
    expect(lock_op(a = tmp_open("/tmp/f", 2, 0), 6, 1, 0, 0, 0) == 0,
           "a record lock on a file somebody has flocked is granted");
    /* OFD locks: record locks a description owns. */
    c = tmp_open("/tmp/f", 2, 0);
    expect(lock_op(c, 37 /* F_OFD_SETLK */, 1, 0, 1, 0) == -VIBEOS_EAGAIN,
           "an OFD lock conflicts with the process's own record lock: one space, two owners");
    expect(lock_op(a, 6, 2, 0, 0, 0) == 0 && lock_op(c, 37, 1, 0, 1, 0) == 0, "and is granted once that is gone");
    expect(lock_op(a, 6, 1, 0, 1, 0) == -VIBEOS_EAGAIN && lock_op(a, 5, 1, 0, 1, &fl) == 0 && fl.l_pid == -1,
           "the process is refused in turn, by a lock with no process: pid -1");
    {
        uint64_t u = kf_ualloc(sizeof(fl));
        linux_flock_t *p = (linux_flock_t *)kf_uptr(u);
        memset(p, 0, sizeof(*p));
        p->l_type = 1; p->l_pid = 5;
        expect(SYS3(72, (uint64_t)c, 37, u) == -VIBEOS_EINVAL, "an OFD lock with l_pid set is EINVAL");
    }
    b = tmp_open("/tmp/f", 0, 0);
    expect(SYS1(3, (uint64_t)b) == 0 && lock_op(a, 6, 1, 0, 1, 0) == -VIBEOS_EAGAIN,
           "closing another descriptor for the file does not drop an OFD lock");
    expect(SYS1(3, (uint64_t)c) == 0 && lock_op(a, 6, 1, 0, 1, 0) == 0, "closing its description does");
    /* A pipe can be locked too. */
    {
        uint64_t fds = kf_ualloc(8), fds2 = kf_ualloc(8);
        (void)SYS2(293, fds, 0);
        (void)SYS2(293, fds2, 0);
        expect(SYS2(73, (uint64_t)((int32_t *)kf_uptr(fds))[0], 2 | 4) == 0, "flock on a pipe");
        expect(SYS2(73, (uint64_t)((int32_t *)kf_uptr(fds))[1], 2 | 4) == -VIBEOS_EAGAIN,
               "its other end is the same pipe, another description: refused");
        expect(SYS2(73, (uint64_t)((int32_t *)kf_uptr(fds2))[0], 2 | 4) == 0,
               "and another pipe is another file");
    }
    expect(kf_lock_imbalance() == 0, "the description locks released every kernel lock they took");
}

/* One getdents64 record at `off` in a buffer. */
static const linux_dirent64_t *dent(uint64_t buf, long off) {
    return (const linux_dirent64_t *)(const void *)((const uint8_t *)kf_uptr(buf) + off);
}

/* The entry called `name` among `n` bytes of records, or null. */
static const linux_dirent64_t *dent_named(uint64_t buf, long n, const char *name) {
    long off = 0;
    while (off < n) {
        const linux_dirent64_t *d = dent(buf, off);
        if (strcmp(d->d_name, name) == 0) {
            return d;
        }
        off += d->d_reclen;
    }
    return 0;
}

/* A process that ends while /proc is read takes nobody else out of the listing
 * (M-334): `ps` left out a shell that was running, one boot in many. */
static void t_proc_listing(void) {
    uint64_t buf;
    int slot[4], k;
    uint32_t seen[4] = {0, 0, 0, 0};
    long fd, n, off;
    int64_t at = 0;

    fresh(120);
    buf = kf_ualloc(4096);
    for (k = 0; k < 4; k++) {
        slot[k] = kf_spawn(601u + (uint32_t)k, 120);
    }
    fd = SYS4(257, (uint64_t)-100, ustr("/proc"), 0x10000u /* O_DIRECTORY */, 0);
    expect(fd >= 0, "/proc opens");
    /* One entry at a time; the first two processes end once they are read. */
    while ((n = SYS3(217, (uint64_t)fd, buf, 32)) > 0) {
        for (off = 0; off < n; off += dent(buf, off)->d_reclen) {
            const linux_dirent64_t *d = dent(buf, off);

            expect(d->d_off > at, "and every position is past the one before");
            at = d->d_off;
            for (k = 0; k < 4; k++) {
                if (atoi(d->d_name) != 601 + k) {
                    continue;
                }
                seen[k]++;
                if (k < 2) {
                    (void)vibeos_task_transition((uint32_t)slot[k], VIBEOS_TASK_ZOMBIE, "test");
                    (void)vibeos_task_transition((uint32_t)slot[k], VIBEOS_TASK_FREE, "test");
                }
            }
        }
    }
    expect(n == 0 && seen[0] == 1u && seen[1] == 1u && seen[2] == 1u && seen[3] == 1u,
           "each process is listed once, those after one that ended too");
    expect(SYS1(3, (uint64_t)fd) == 0, "closed");
    /* fd/ keeps its places the same way: rm of what is listed, for a closer. */
    {
        long a = SYS4(257, (uint64_t)-100, ustr("/proc"), 0, 0), b = SYS4(257, (uint64_t)-100, ustr("/proc"), 0, 0);
        int saw_b = 0;

        fd = SYS4(257, (uint64_t)-100, ustr("/proc/self/fd"), 0x10000u, 0);
        expect(a >= 0 && b > a && fd >= 0, "two descriptors and their directory");
        while ((n = SYS3(217, (uint64_t)fd, buf, 32)) > 0) {
            int num = atoi(dent(buf, 0)->d_name);

            if (dent(buf, 0)->d_name[0] != '.' && num == (int)a) {
                (void)SYS1(3, (uint64_t)a);
            }
            saw_b += dent(buf, 0)->d_name[0] != '.' && num == (int)b;
        }
        expect(saw_b == 1, "a descriptor closed while they are listed hides no other");
        (void)SYS1(3, (uint64_t)b);
        (void)SYS1(3, (uint64_t)fd);
    }
}

/* rm -r: every entry removed as it is read, and none is stepped over (M-258). */
static void t_listing_removes(void) {
    char path[64];
    uint64_t buf;
    long fd, n, off, removed = 0;
    int i;

    fresh(121);
    buf = kf_ualloc(4096);
    (void)SYS2(83, ustr("/tmp/rmr"), 0755);
    for (i = 0; i < 60; i++) {
        snprintf(path, sizeof(path), "/tmp/rmr/f%02d", i);
        tmp_put(path, "x");
    }
    fd = SYS4(257, (uint64_t)-100, ustr("/tmp/rmr"), 0x10000u /* O_DIRECTORY */, 0);
    while ((n = SYS3(217, (uint64_t)fd, buf, 256)) > 0) {
        for (off = 0; off < n; off += dent(buf, off)->d_reclen) {
            if (dent(buf, off)->d_name[0] != '.') {
                snprintf(path, sizeof(path), "/tmp/rmr/%s", dent(buf, off)->d_name);
                removed += SYS1(87, ustr(path)) == 0;
            }
        }
    }
    expect(removed == 60 && SYS1(3, (uint64_t)fd) == 0 && SYS1(84 /* rmdir */, ustr("/tmp/rmr")) == 0,
           "a directory emptied while it is listed is empty at the end");
}

static void t_directories(void) {
    static const char longname[] = "a name far longer than fifteen bytes, with spaces.txt";
    char path[96];
    linux_stat_t st;
    const linux_dirent64_t *d;
    uint64_t buf;
    long fd, n, n2, off, count;

    fresh(112);
    buf = kf_ualloc(4096);
    (void)SYS2(83, ustr("/tmp/d"), 0755);
    (void)SYS2(83, ustr("/tmp/d/sub"), 0755);
    snprintf(path, sizeof(path), "/tmp/d/%s", longname);
    tmp_put(path, "x");
    tmp_put("/tmp/d/f", "y");
    (void)SYS2(88, ustr("f"), ustr("/tmp/d/link"));
    fd = tmp_open("/tmp/d", 0x10000, 0);
    n = SYS3(217, (uint64_t)fd, buf, 4096);
    expect(n > 0, "getdents64 lists a directory");
    d = dent_named(buf, n, longname);
    expect(d != 0 && d->d_type == 8, "a long name is listed whole - it was cut at fifteen bytes");
    expect(d != 0 && tmp_stat(path, 0, &st) == 0 && d->d_ino == st.st_ino && d->d_ino != 0u,
           "with the inode number stat reports");
    d = dent_named(buf, n, "link");
    expect(d != 0 && d->d_type == 10, "a symbolic link is listed as one, not as a file");
    d = dent_named(buf, n, "sub");
    expect(d != 0 && d->d_type == 4, "a directory as a directory");
    d = dent_named(buf, n, ".");
    expect(d != 0 && d->d_type == 4 && tmp_stat("/tmp/d", 1, &st) == 0 && d->d_ino == st.st_ino,
           "'.' is there, and is the directory");
    d = dent_named(buf, n, "..");
    expect(d != 0 && d->d_type == 4 && tmp_stat("/tmp", 1, &st) == 0 && d->d_ino == st.st_ino,
           "'..' is there, and is its parent");
    for (off = 0, count = 0, n2 = 0; off < n; off += dent(buf, off)->d_reclen) {
        count++;
        /* Not consecutive: a position where the filesystem stores its own "."
         * has no record. Increasing is what a program may rely on. */
        expect((dent(buf, off)->d_reclen & 7u) == 0u && dent(buf, off)->d_off > n2,
               "every record is a multiple of 8 long and carries a later position than the one before");
        n2 = (long)dent(buf, off)->d_off;
    }
    expect(count == 6, "six entries: the two dots and the four made");
    expect(SYS3(217, (uint64_t)fd, buf, 4096) == 0, "and then the end, which is 0");
    /* The position is the description's, and lseek moves it. */
    expect(SYS3(8, (uint64_t)fd, 0, 0) == 0 && SYS3(217, (uint64_t)fd, buf, 4096) == n,
           "lseek to 0 starts the directory again");
    d = dent_named(buf, n, "..");
    off = d ? (long)d->d_off : 0;
    expect(SYS3(8, (uint64_t)fd, (uint64_t)off, 0) == off && (n2 = SYS3(217, (uint64_t)fd, buf, 4096)) > 0 &&
           dent_named(buf, n2, ".") == 0 && dent_named(buf, n2, "..") == 0 && dent_named(buf, n2, "sub") != 0 &&
           dent_named(buf, n2, "link") != 0,
           "and to the position a record named resumes after that record");
    /* A buffer that holds one record at a time lists the same entries. */
    (void)SYS3(8, (uint64_t)fd, 0, 0);
    for (count = 0; (n2 = SYS3(217, (uint64_t)fd, buf, 80)) > 0; ) {
        for (off = 0; off < n2; off += dent(buf, off)->d_reclen) {
            count++;
        }
    }
    expect(count == 6 && n2 == 0, "a small buffer gets the same six, a few at a time");
    (void)SYS3(8, (uint64_t)fd, 0, 0);
    expect(SYS3(217, (uint64_t)fd, buf, 16) == -VIBEOS_EINVAL, "a buffer too small for one record is EINVAL");
    /* The call before getdents64: the type is the record's last byte. */
    (void)SYS3(8, (uint64_t)fd, 0, 0);
    n = SYS3(78, (uint64_t)fd, buf, 4096);
    for (off = 0, count = 0; off < n; ) {
        const linux_dirent_t *o = (const linux_dirent_t *)(const void *)((const uint8_t *)kf_uptr(buf) + off);
        uint8_t type = ((const uint8_t *)kf_uptr(buf))[off + o->d_reclen - 1];
        count++;
        if (strcmp(o->d_name, longname) == 0) {
            expect(type == 8 && o->d_ino != 0u && o->d_off > 2u, "getdents: the long name, a file");
            count += 100;
        }
        if (strcmp(o->d_name, "link") == 0) {
            expect(type == 10, "getdents: the link's type is in the record's last byte");
            count += 100;
        }
        off += o->d_reclen;
    }
    expect(n > 0 && count == 206, "getdents lists the same six entries in its own record");
    expect(SYS3(78, (uint64_t)fd, buf, 4096) == 0, "and then the end");
    /* Not a directory. */
    fd = tmp_open("/tmp/d/f", 0, 0);
    expect(SYS3(217, (uint64_t)fd, buf, 4096) == -VIBEOS_ENOTDIR && SYS3(78, (uint64_t)fd, buf, 4096) == -VIBEOS_ENOTDIR &&
           SYS3(217, 99, buf, 4096) == -VIBEOS_EBADF, "a file is ENOTDIR, no descriptor EBADF");
    /* The fake's root lists '.' itself, as FAT does in every directory but its
     * root: it must come out once. */
    kf_fs_add("/r", 0, 0, 1);
    kf_fs_add("/r/.", 0, 0, 1);
    kf_fs_add("/r/..", 0, 0, 1);
    kf_fs_add("/r/x", "1", 1, 0);
    fd = SYS2(2, ustr("/r"), 0x10000);
    n = SYS3(217, (uint64_t)fd, buf, 4096);
    for (off = 0, count = 0; off < n; off += dent(buf, off)->d_reclen) {
        count++;
    }
    expect(count == 3 && dent_named(buf, n, "x") != 0,
           "a filesystem that stores '.' and '..' does not get them listed twice");
    expect(kf_lock_imbalance() == 0, "getdents released every lock it took");
}

static void t_xattr_and_unshare(void) {
    uint64_t buf, big;
    long fd;
    int me;

    me = fresh(113);
    buf = kf_ualloc(64);
    big = kf_ualloc(300);
    memset(kf_uptr(big), 'n', 299);
    ((char *)kf_uptr(big))[299] = 0;
    tmp_put("/tmp/x", "x");
    fd = tmp_open("/tmp/x", 2, 0);
    /* /tmp keeps them (WO-005), as Linux's tmpfs does; what no filesystem here
     * keeps is an access list on it. */
    memcpy(kf_uptr(buf), "one2", 4);
    expect(SYS4(191, ustr("/tmp/x"), ustr("user.k"), buf, 64) == -VIBEOS_ENODATA &&
           SYS2(197, ustr("/tmp/x"), ustr("user.k")) == -VIBEOS_ENODATA &&
           SYS3(194, ustr("/tmp/x"), buf, 64) == 0, "a file with no attributes: none to get, remove or list");
    expect(sys(188, ustr("/tmp/x"), ustr("user.k"), buf, 3, 0, 0, 0) == 0 &&
           sys(189, ustr("/tmp/x"), ustr("user.l"), buf, 4, 1 /* XATTR_CREATE */, 0, 0) == 0 &&
           sys(190, (uint64_t)fd, ustr("user.l"), buf, 4, 1, 0, 0) == -VIBEOS_EEXIST, "set by path and by descriptor");
    memset(kf_uptr(buf), 0, 64);
    expect(SYS4(191, ustr("/tmp/x"), ustr("user.k"), buf, 64) == 3 && memcmp(kf_uptr(buf), "one", 4) == 0 &&
           SYS4(192, ustr("/tmp/x"), ustr("user.l"), buf, 64) == 4 &&
           SYS4(193, (uint64_t)fd, ustr("user.k"), 0, 0) == 3, "and got, or their length alone");
    expect(SYS3(194, ustr("/tmp/x"), buf, 64) == 14 && memcmp(kf_uptr(buf), "user.k\0user.l", 14) == 0 &&
           SYS3(195, ustr("/tmp/x"), 0, 0) == 14 && SYS3(196, (uint64_t)fd, buf, 13) == -VIBEOS_ERANGE,
           "listed with their prefixes");
    expect(SYS2(197, ustr("/tmp/x"), ustr("user.k")) == 0 && SYS2(199, (uint64_t)fd, ustr("user.l")) == 0 &&
           SYS2(198, ustr("/tmp/x"), ustr("user.l")) == -VIBEOS_ENODATA &&
           SYS3(196, (uint64_t)fd, buf, 64) == 0, "and removed");
    expect(sys(188, ustr("/tmp/nope"), ustr("user.k"), buf, 4, 0, 0, 0) == -VIBEOS_ENOENT &&
           SYS4(191, ustr("/tmp/nope"), ustr("user.k"), buf, 64) == -VIBEOS_ENOENT &&
           SYS3(194, ustr("/tmp/nope"), buf, 64) == -VIBEOS_ENOENT &&
           SYS2(199, 99, ustr("user.k")) == -VIBEOS_EBADF && SYS3(196, 99, buf, 64) == -VIBEOS_EBADF,
           "a file that is not there is said first: ENOENT, EBADF");
    expect(sys(188, ustr("/tmp/x"), ustr("user.k"), buf, 4, 4, 0, 0) == -VIBEOS_EINVAL,
           "a setxattr flag Linux lacks is EINVAL");
    expect(sys(188, ustr("/tmp/x"), ustr(""), buf, 4, 0, 0, 0) == -VIBEOS_ERANGE &&
           SYS4(191, ustr("/tmp/x"), big, buf, 64) == -VIBEOS_ERANGE, "an empty or over-long name is ERANGE");
    expect(sys(188, ustr("/tmp/x"), ustr("user.k"), buf, 65537, 0, 0, 0) == -VIBEOS_E2BIG,
           "a value over 64 KiB is E2BIG");
    expect(SYS4(191, ustr("/tmp/x"), 0x1000, buf, 64) == -VIBEOS_EFAULT, "a name outside user memory is EFAULT");
    (void)SYS2(88, ustr("nowhere"), ustr("/tmp/dangling"));
    /* Linux asks the namespace first: user.* on a link does not exist (ENODATA). */
    expect(SYS4(192, ustr("/tmp/dangling"), ustr("user.k"), buf, 64) == -VIBEOS_ENODATA &&
           SYS4(191, ustr("/tmp/dangling"), ustr("user.k"), buf, 64) == -VIBEOS_ENOENT,
           "the l forms ask about the link, the others about what it points at");
    /* chattr's ioctls (E4-030): a filesystem with no flags says ENOTTY, as
     * Linux does, and a bad pointer is EFAULT before the filesystem is asked. */
    expect(SYS3(16, (uint64_t)fd, LINUX_FS_IOC_GETFLAGS, buf) == -VIBEOS_ENOTTY &&
           SYS3(16, (uint64_t)fd, LINUX_FS_IOC32_SETFLAGS, buf) == -VIBEOS_ENOTTY &&
           SYS3(16, (uint64_t)fd, LINUX_FS_IOC_GETFLAGS, 0x1000) == -VIBEOS_EFAULT,
           "FS_IOC_GETFLAGS and SETFLAGS on a filesystem without flags");

    /* close_range's UNSHARE: nothing to do for a process of one thread. */
    expect(SYS1(32, (uint64_t)fd) > fd &&
           SYS3(436, (uint64_t)fd, ~0ull, 2 /* CLOSE_RANGE_UNSHARE */) == 0 &&
           SYS1(3, (uint64_t)fd) == -VIBEOS_EBADF,
           "CLOSE_RANGE_UNSHARE in a single-threaded process closes the range");
    ks_ps(me)->files_users = 2u;
    fd = tmp_open("/tmp/x", 0, 0);
    expect(SYS3(436, (uint64_t)fd, ~0ull, 2) == -VIBEOS_EINVAL && SYS1(3, (uint64_t)fd) == 0,
           "and is refused, closing nothing, when other threads share the table");
    ks_ps(me)->files_users = 1u;
}

/* ---- L1 step 7: the console as a terminal ---------------------------------------------- */

static long tty_get(linux_termios_t *out) {
    uint64_t u = kf_ualloc(sizeof(*out));
    long r = SYS3(16, 0, 0x5401 /* TCGETS */, u);
    memcpy(out, kf_uptr(u), sizeof(*out));
    return r;
}

static long tty_set(const linux_termios_t *in, uint64_t req) {
    uint64_t u = kf_ualloc(sizeof(*in));
    memcpy(kf_uptr(u), in, sizeof(*in));
    return SYS3(16, 0, req, u);
}

/* Read from the console: the bytes, or the outcome of a call that did not return. */
static long tty_read(char *out, uint64_t cap, kf_outcome_t *how) {
    uint64_t u = kf_ualloc(cap);
    long r = sys(0, 0, u, cap, 0, 0, 0, how);
    if (r > 0) {
        memcpy(out, kf_uptr(u), (size_t)r);
        out[r] = 0;
    }
    return r;
}

static void t_terminal_modes(void) {
    linux_termios_t t, raw;
    linux_winsize_t *ws;
    kf_outcome_t how;
    char got[80];
    uint64_t u, fds;
    size_t mark;
    long fd;

    fresh(120);
    u = kf_ualloc(64);
    fds = kf_ualloc(8);
    ws = (linux_winsize_t *)kf_uptr(u);
    expect(tty_get(&t) == 0 && (t.c_lflag & 0xBu) == 0xBu && (t.c_iflag & 0x100u) && (t.c_oflag & 5u) == 5u &&
           t.c_cc[6] == 1 && t.c_cc[2] == 127 && t.c_cc[4] == 4,
           "TCGETS: a terminal, canonical and echoing, as one starts");
    expect(SYS3(16, 0, 0x5413 /* TIOCGWINSZ */, u) == 0 && ws->ws_row == 25 && ws->ws_col == 80,
           "TIOCGWINSZ: 25 by 80");
    ws->ws_row = 50; ws->ws_col = 132;
    expect(SYS3(16, 0, 0x5414 /* TIOCSWINSZ */, u) == 0 && (ws->ws_row = 0, SYS3(16, 0, 0x5413, u) == 0) &&
           ws->ws_row == 50 && ws->ws_col == 132, "and TIOCSWINSZ changes it");
    {
        uint8_t *map = kf_uptr(u);
        vibeos_procstate_t *ps = ks_ps(ks_current());

        expect(ps != 0, "the caller has a process state");
        if (!ps) {
            return;
        }
        memset(g_kf_palette, 7, sizeof(g_kf_palette));
        expect(SYS3(16, 0, LINUX_GIO_CMAP, u) == 0 && map[0] == 7u && map[47] == 7u, "GIO_CMAP: the screen's colours");
        memset(map, 9, 48);
        expect(SYS3(16, 0, LINUX_PIO_CMAP, u) == 0 && g_kf_palette[0] == 9u && g_kf_palette[47] == 9u,
               "PIO_CMAP sets them");
        ps->cred.euid = 1000u;
        memset(map, 3, 48);
        expect(SYS3(16, 0, LINUX_PIO_CMAP, u) == -VIBEOS_EPERM && g_kf_palette[0] == 9u, "for root alone");
        ps->cred.euid = 0u;
        expect(SYS3(16, 0, LINUX_PIO_CMAP, 0x1000) == -VIBEOS_EFAULT &&
               SYS3(16, 0, LINUX_GIO_CMAP, 0x1000) == -VIBEOS_EFAULT && g_kf_palette[0] == 9u,
               "a map outside user memory is EFAULT");
        g_kf_no_screen = 1;
        expect(SYS3(16, 0, LINUX_GIO_CMAP, u) == -VIBEOS_ENOTTY && SYS3(16, 0, LINUX_PIO_CMAP, u) == -VIBEOS_ENOTTY,
               "and ENOTTY without a screen");
        g_kf_no_screen = 0;
    }
    expect(SYS3(16, 0, 0x5401, 0x1000) == -VIBEOS_EFAULT && SYS3(16, 0, 0x5402, 0x1000) == -VIBEOS_EFAULT &&
           SYS3(16, 0, 0x5413, 0x1000) == -VIBEOS_EFAULT, "a structure outside user memory is EFAULT");
    tmp_put("/tmp/f", "abcdef");
    fd = tmp_open("/tmp/f", 0, 0);
    (void)SYS2(293, fds, 0);
    expect(SYS3(16, (uint64_t)fd, 0x5401, u) == -VIBEOS_ENOTTY &&
           SYS3(16, (uint64_t)((int32_t *)kf_uptr(fds))[0], 0x5413, u) == -VIBEOS_ENOTTY &&
           SYS3(16, 99, 0x5401, u) == -VIBEOS_EBADF,
           "a file and a pipe are not terminals: ENOTTY, which is how a C library finds out");

    /* Canonical: a line at a time, erasable until Enter. */
    kf_type("ab\bc\nrest");
    expect(tty_read(got, 64, 0) == 3 && strcmp(got, "ac\n") == 0, "a read returns the line, the erased character gone");
    expect(strstr(kf_console(), "ab\b \bc") != 0, "what was typed was echoed, and the erase rubbed it out");
    (void)tty_read(got, 64, &how);
    expect(how == KF_BLOCKED, "half a line is not something to read: the read waits - it used to return it");
    kf_type("\n");
    expect(tty_read(got, 64, 0) == 5 && strcmp(got, "rest\n") == 0, "and returns the whole line once it is finished");
    kf_type("abcdef\n");
    expect(tty_read(got, 4, 0) == 4 && strcmp(got, "abcd") == 0 && tty_read(got, 64, 0) == 3 &&
           strcmp(got, "ef\n") == 0, "a line longer than the buffer is read in pieces");
    kf_type("one\ntwo\n");
    expect(tty_read(got, 64, 0) == 4 && strcmp(got, "one\n") == 0 && tty_read(got, 64, 0) == 4 &&
           strcmp(got, "two\n") == 0, "two lines typed ahead are two reads");
    kf_type("abc\025xy\n");
    expect(tty_read(got, 64, 0) == 3 && strcmp(got, "xy\n") == 0, "the kill character erases the line so far");
    kf_type("ok\r");
    expect(tty_read(got, 64, 0) == 3 && strcmp(got, "ok\n") == 0, "a carriage return typed is a newline read");
    kf_type("\004");
    expect(tty_read(got, 64, &how) == 0 && how == KF_RETURNED, "end-of-file on an empty line is a read of nothing");
    kf_type("ab\004");
    expect(tty_read(got, 64, 0) == 2 && strcmp(got, "ab") == 0, "and after some bytes it hands those over as they are");

    /* ECHO off. */
    t.c_lflag &= ~0x8u;
    expect(tty_set(&t, 0x5402 /* TCSETS */) == 0, "TCSETS");
    mark = strlen(kf_console());
    kf_type("secret\n");
    expect(tty_read(got, 64, 0) == 7 && strcmp(got, "secret\n") == 0 && strstr(kf_console() + mark, "secret") == 0,
           "with ECHO off what is typed is read and not shown");
    t.c_lflag |= 0x8u;

    /* Raw: a byte at a time, as typed. */
    raw = t;
    raw.c_lflag &= ~0xAu;   /* ICANON and ECHO off */
    raw.c_cc[6] = 1;        /* VMIN */
    expect(tty_set(&raw, 0x5402) == 0 && tty_get(&t) == 0 && (t.c_lflag & 0xAu) == 0u && (t.c_lflag & 1u),
           "the modes set are the modes got back, the ones not honoured too");
    mark = strlen(kf_console());
    kf_type("x");
    expect(tty_read(got, 64, 0) == 1 && got[0] == 'x', "raw: one key is one read, with no Enter");
    kf_type("\b\n");
    expect(tty_read(got, 64, 0) == 2 && got[0] == '\b' && got[1] == '\n', "an erase is a byte like any other");
    kf_type("pq");
    expect(tty_read(got, 1, 0) == 1 && got[0] == 'p' && tty_read(got, 1, 0) == 1 && got[0] == 'q',
           "a read for one byte takes one and leaves the next");
    expect(kf_console()[mark] == 0, "and nothing was echoed");
    (void)tty_read(got, 64, &how);
    expect(how == KF_BLOCKED, "with MIN 1 and nothing typed, the read waits");
    raw.c_cc[6] = 0;
    expect(tty_set(&raw, 0x5403 /* TCSETSW */) == 0 && tty_read(got, 64, &how) == 0 && how == KF_RETURNED,
           "with MIN 0 it returns at once, with nothing");

    /* Changing modes with a line half typed, and flushing. */
    raw.c_cc[6] = 1;
    t.c_lflag |= 0xAu;
    (void)tty_set(&t, 0x5402);
    kf_type("par");
    (void)tty_read(got, 64, &how);
    expect(how == KF_BLOCKED, "canonical again: half a line waits");
    expect(tty_set(&raw, 0x5402) == 0 && tty_read(got, 64, 0) == 3 && strncmp(got, "par", 3) == 0,
           "leaving canonical mode hands over what was typed so far");
    (void)tty_set(&t, 0x5402);
    kf_type("junk");
    (void)tty_read(got, 64, &how);
    expect(tty_set(&t, 0x5404 /* TCSETSF */) == 0, "TCSETSF");
    kf_type("\n");
    expect(tty_read(got, 64, 0) == 1 && got[0] == '\n', "TCSETSF throws away what was typed and not read");

    /* Two lines that reached the terminal while it was raw - counted by
     * FIONREAD, which takes what was typed - are still two reads once it is
     * canonical again. */
    {
        uint64_t n = kf_ualloc(4);
        (void)tty_set(&raw, 0x5402);
        kf_type("a\nb\n");
        expect(SYS3(16, 0, 0x541B, n) == 0 && *(int32_t *)kf_uptr(n) == 4, "four bytes typed ahead in raw mode");
        (void)tty_set(&t, 0x5402);
        expect(tty_read(got, 64, 0) == 2 && strcmp(got, "a\n") == 0 && tty_read(got, 64, 0) == 2 &&
               strcmp(got, "b\n") == 0, "canonical again, they are read a line at a time");
    }

    /* Output: a newline goes out as CR LF until the program says otherwise. */
    mark = strlen(kf_console());
    (void)SYS3(1, 1, ustr("a\n"), 2);
    expect(strstr(kf_console() + mark, "a\r\n") != 0, "a newline written goes out as CR LF");
    t.c_oflag &= ~1u;   /* OPOST off */
    (void)tty_set(&t, 0x5402);
    mark = strlen(kf_console());
    (void)SYS3(1, 1, ustr("b\n"), 2);
    expect(strstr(kf_console() + mark, "b\n") != 0 && strstr(kf_console() + mark, "b\r\n") == 0,
           "and as it is with output processing off");
    expect(kf_lock_imbalance() == 0, "the terminal released every lock it took");
}

static void t_descriptor_requests_and_poll(void) {
    linux_pollfd_t *p;
    kf_outcome_t how;
    char got[16];
    uint64_t u, up, fds, iov;
    int32_t *v, *f;
    long fd;

    fresh(121);
    u = kf_ualloc(16);
    up = kf_ualloc(4 * sizeof(linux_pollfd_t));
    fds = kf_ualloc(8);
    iov = kf_ualloc(32);
    v = (int32_t *)kf_uptr(u);
    p = (linux_pollfd_t *)kf_uptr(up);
    f = (int32_t *)kf_uptr(fds);
    tmp_put("/tmp/f", "abcdef");
    fd = tmp_open("/tmp/f", 0, 0);
    (void)SYS2(293, fds, 0);

    /* The four requests any descriptor answers. */
    expect(SYS3(16, (uint64_t)fd, 0x5451 /* FIOCLEX */, 0) == 0 && SYS3(72, (uint64_t)fd, 1, 0) == 1 &&
           SYS3(16, (uint64_t)fd, 0x5450 /* FIONCLEX */, 0) == 0 && SYS3(72, (uint64_t)fd, 1, 0) == 0,
           "FIOCLEX and FIONCLEX set and clear close-on-exec");
    (void)SYS3(0, (uint64_t)fd, kf_ualloc(2), 2);
    expect(SYS3(16, (uint64_t)fd, 0x541B /* FIONREAD */, u) == 0 && *v == 4, "FIONREAD on a file: what is left to read");
    (void)SYS3(1, (uint64_t)f[1], ustr("xyz"), 3);
    expect(SYS3(16, (uint64_t)f[0], 0x541B, u) == 0 && *v == 3, "on a pipe: what is in it");
    kf_type("abc\n");
    expect(SYS3(16, 0, 0x541B, u) == 0 && *v == 4, "on the terminal: the finished line, read or not yet looked at");
    expect(tty_read(got, 16, 0) == 4, "which a read then gets");
    *v = 1;
    expect(SYS3(16, 0, 0x5421 /* FIONBIO */, u) == 0 && tty_read(got, 16, &how) == -VIBEOS_EAGAIN && how == KF_RETURNED,
           "FIONBIO makes a read with nothing typed EAGAIN where it waited");
    *v = 0;
    (void)SYS3(16, 0, 0x5421, u);
    (void)tty_read(got, 16, &how);
    expect(how == KF_BLOCKED, "and back");
    expect(SYS3(16, (uint64_t)fd, 0x541B, 0x1000) == -VIBEOS_EFAULT && SYS3(16, 0, 0x5421, 0x1000) == -VIBEOS_EFAULT,
           "their pointers are judged too");

    /* poll. */
    p[0].fd = 0; p[0].events = 1 /* POLLIN */; p[0].revents = 0x7fff;
    /* "Returned 0" and "did not return" are told apart on purpose: a call that
     * waits leaves 0 behind too, and a timeout of 0 that waited was NOT RED. */
    expect(sys(7, up, 1, 0, 0, 0, 0, &how) == 0 && how == KF_RETURNED && p[0].revents == 0,
           "poll: nothing typed, nothing to read, and revents says so - at once, with a timeout of 0");
    kf_type("li");
    expect(sys(7, up, 1, 0, 0, 0, 0, &how) == 0 && how == KF_RETURNED,
           "half a line is not readable in canonical mode");
    kf_type("ne\n");
    expect(SYS3(7, up, 1, 0) == 1 && p[0].revents == 1, "a finished line is");
    p[0].events = 4 /* POLLOUT */;
    expect(SYS3(7, up, 1, 0) == 1 && p[0].revents == 4,
           "asked only whether it can be written, it is not told that it can be read");
    expect(tty_read(got, 16, 0) == 5 && strncmp(got, "line\n", 5) == 0, "and poll took none of it");
    p[0].fd = 1; p[0].events = 4 /* POLLOUT */;
    p[1].fd = f[0]; p[1].events = 1;
    p[2].fd = -1; p[2].events = 1; p[2].revents = 0x7fff;
    p[3].fd = 99; p[3].events = 1;
    expect(SYS3(7, up, 4, 0) == 3 && p[0].revents == 4 && p[1].revents == 1 && p[2].revents == 0 &&
           p[3].revents == 0x20, "the console can be written, the pipe read; a negative fd is skipped, a closed one is POLLNVAL");
    (void)SYS3(0, (uint64_t)f[0], kf_ualloc(8), 8);
    p[0].fd = f[0]; p[0].events = 1;
    p[1].fd = f[1]; p[1].events = 4;
    expect(SYS3(7, up, 2, 0) == 1 && p[0].revents == 0 && p[1].revents == 4,
           "an empty pipe: nothing to read, room to write");
    (void)sys(7, up, 1, (uint64_t)-1, 0, 0, 0, &how);
    expect(how == KF_BLOCKED, "with no timeout poll waits for one of them");
    (void)SYS1(3, (uint64_t)f[1]);
    expect(SYS3(7, up, 1, 0) == 1 && p[0].revents == 0x10,
           "an empty pipe nobody can write any more is hung up, and only that (Linux's pipe_poll, LTP's poll03)");
    expect(SYS3(7, up, 2000, 0) == -VIBEOS_EINVAL && SYS3(7, 0x1000, 1, 0) == -VIBEOS_EFAULT,
           "more descriptors than a process may have is EINVAL, an array outside user memory EFAULT");

    /* A writev of two pieces is one write: one line on the console. */
    {
        uint64_t *q = (uint64_t *)kf_uptr(iov);
        q[0] = ustr("TOGE"); q[1] = 4;
        q[2] = ustr("THER\n"); q[3] = 5;
        expect(SYS3(20, 1, iov, 2) == 9 && strstr(kf_console(), "write(ring3): TOGETHER") != 0,
               "a writev of two pieces reaches the console as one write");
    }
    expect(kf_lock_imbalance() == 0, "poll and the descriptor requests released every lock they took");
}

/* ---- L3 step 1: mmap by the rules -------------------------------------------------------
 *
 * The fake kernel has real page tables since this step (ksvc_fake.c): a mapped
 * address is read and written through them with kf_peek and kf_poke. */

#define MAP_PRIV_ANON 0x22u
#define MMAP(addr, len, prot, flags, fd, off) \
    sys(9, (uint64_t)(addr), (uint64_t)(len), (uint64_t)(prot), (uint64_t)(flags), (uint64_t)(fd), (uint64_t)(off), 0)

static int mem_is(uint64_t va, uint8_t byte, uint64_t n) {
    uint8_t b = 0;
    uint64_t i;
    for (i = 0; i < n; i++) {
        if (kf_peek(va + i, &b, 1) != 0 || b != byte) {
            return 0;
        }
    }
    return 1;
}

static void t_mmap_placement(void) {
    long a, b, c, h;
    uint8_t x = 'A', y = 0;

    fresh(130);
    a = MMAP(0, 8192, 3, MAP_PRIV_ANON, -1, 0);
    expect(a >= 0x20000000l && (a & 0xFFF) == 0 && mem_is((uint64_t)a, 0, 8192),
           "an anonymous mapping: page aligned, in the arena, zeroed");
    expect(kf_poke((uint64_t)a + 8191u, &x, 1) == 0 && kf_peek((uint64_t)a + 8191u, &y, 1) == 0 && y == 'A',
           "and writable to its last byte");
    expect(kf_poke((uint64_t)a + 8192u, &x, 1) != 0, "and not one byte past it");
    b = MMAP(0, 4096, 3, MAP_PRIV_ANON, -1, 0);
    expect(b >= a + 8192 || b + 4096 <= a, "a second mapping does not overlap the first");
    expect(MMAP(0, 4096, 3, 0x20u, -1, 0) == -VIBEOS_EINVAL, "neither private nor shared is EINVAL");
    expect(MMAP(0, 0, 3, MAP_PRIV_ANON, -1, 0) == -VIBEOS_EINVAL, "no length is EINVAL");
    expect(MMAP(0, ~0ull, 3, MAP_PRIV_ANON, -1, 0) == -VIBEOS_ENOMEM, "a length that wraps is ENOMEM");
    expect(MMAP(0, 4096, 3, MAP_PRIV_ANON, 0, 0) > 0, "MAP_ANONYMOUS ignores the descriptor, whatever it is");

    /* At an address the program names. */
    c = MMAP(0x30000000ull, 3 * 4096, 3, MAP_PRIV_ANON | 0x10u, -1, 0);
    expect(c == 0x30000000l, "MAP_FIXED maps at the address asked for");
    (void)kf_poke(0x30000000ull, &x, 1);
    (void)kf_poke(0x30001000ull, &x, 1);
    (void)kf_poke(0x30002000ull, &x, 1);
    {
        /* What was there is given back, not buried: replacing a page with a
         * page leaves the machine with as many free frames as before. Reading
         * zeros is not enough to know - mapping over the old page without
         * releasing it reads zeros too, and went NOT RED. */
        uint64_t free_before = vibeos_mm_stats()->frames_free;
        expect(MMAP(0x30001000ull, 4096, 3, MAP_PRIV_ANON | 0x10u, -1, 0) == 0x30001000l &&
               mem_is(0x30001000ull, 0, 4096) && mem_is(0x30000000ull, 'A', 1) && mem_is(0x30002000ull, 'A', 1),
               "MAP_FIXED over the middle of a mapping replaces that page and leaves its neighbours");
        expect(vibeos_mm_stats()->frames_free == free_before,
               "and the page that was there went back to the allocator");
    }
    expect(MMAP(0x30000800ull, 4096, 3, MAP_PRIV_ANON | 0x10u, -1, 0) == -VIBEOS_EINVAL,
           "a fixed address that is not page aligned is EINVAL");
    expect(MMAP(0x1000ull, 4096, 3, MAP_PRIV_ANON | 0x10u, -1, 0) == -VIBEOS_ENOMEM,
           "a fixed address where no mapping may go is ENOMEM");
    expect(MMAP(0x30002000ull, 4096, 3, MAP_PRIV_ANON | 0x100000u, -1, 0) == -VIBEOS_EEXIST &&
           mem_is(0x30002000ull, 'A', 1), "MAP_FIXED_NOREPLACE refuses a range in use and touches nothing");
    expect(MMAP(0x30003000ull, 4096, 3, MAP_PRIV_ANON | 0x100000u, -1, 0) == 0x30003000l,
           "and maps a free one where it was asked");
    /* A fixed mapping that covers a mapped page and a free one is one region
     * afterwards, described as it was asked for. The pages take care of
     * themselves - mapping over a page releases it - so what removing the old
     * region first is for is the *list*: left alone, it refuses the new region
     * as an overlap, and the page past the old one is mapped and described by
     * nothing, which mprotect then refuses. */
    expect(MMAP(0x30003000ull, 8192, 3, MAP_PRIV_ANON | 0x10u, -1, 0) == 0x30003000l &&
           SYS3(10, 0x30004000ull, 4096, 1) == 0 && kf_poke(0x30004000ull, &x, 1) != 0,
           "MAP_FIXED over a mapped page and a free one: both described, and mprotect knows the second");

    /* A hint is honoured when it is free, and is only a hint when it is not. */
    h = MMAP(0x50000000ull, 4096, 3, MAP_PRIV_ANON, -1, 0);
    expect(h == 0x50000000l, "a free address hinted is the address given");
    h = MMAP(0x50000000ull, 8192, 3, MAP_PRIV_ANON, -1, 0);
    expect(h > 0 && h != 0x50000000l && (h + 8192 <= 0x50000000l || h >= 0x50001000l) &&
           mem_is(0x50000000ull, 0, 1), "one in use is placed elsewhere, and what was there is untouched");

    /* The arena steps over what a fixed mapping took. */
    a = MMAP(0, 4096, 3, MAP_PRIV_ANON, -1, 0);
    expect(MMAP((uint64_t)a + 4096u, 4096, 3, MAP_PRIV_ANON | 0x10u, -1, 0) == a + 4096 &&
           kf_poke((uint64_t)a + 4096u, &x, 1) == 0, "a fixed mapping exactly where the arena would go next");
    b = MMAP(0, 8192, 3, MAP_PRIV_ANON, -1, 0);
    expect(b > 0 && (b >= a + 8192 || b + 8192 <= a + 4096) && mem_is((uint64_t)a + 4096u, 'A', 1),
           "the next mapping goes around it - it used to be handed the same pages");

    /* munmap and mprotect on what mmap made. */
    expect(SYS2(11, 0x30000000ull, 4096) == 0 && kf_peek(0x30000000ull, &y, 1) != 0 &&
           mem_is(0x30002000ull, 'A', 1), "munmap takes a page out and leaves the rest");
    expect(SYS3(10, 0x30002000ull, 4096, 1) == 0 && kf_poke(0x30002000ull, &x, 1) != 0 &&
           mem_is(0x30002000ull, 'A', 1), "mprotect to read-only: readable, not writable");
    /* H-049: munmap stepped a page at a time over its whole range, so this one
     * call was 2^33 steps under the mm lock with interrupts masked. It costs
     * what is mapped now. The old loop does finish - it took twenty seconds
     * here, which a pass/fail cannot see - so the test times it: milliseconds
     * now, forty seconds of CPU for the old loop over this range. */
    {
        clock_t t0 = clock();
        expect(SYS2(11, 0x100000000000ull, 1ull << 46) == 0 && mem_is(0x30002000ull, 'A', 1),
               "a munmap over 64 TiB of nothing returns, and leaves what is outside it");
        expect((double)(clock() - t0) / CLOCKS_PER_SEC < 4.0,
               "and costs what is mapped, not what the range spans");
    }
    expect(kf_lock_imbalance() == 0, "mmap released every lock it took");
}

/* What byte i of the test file holds. Not i * 7 + 3 alone: that repeats every
 * 256 bytes, so byte 4096 was byte 0 and a mapping that ignored its offset read
 * the right value - which is how that sabotage went NOT RED. */
#define PAT(i) ((uint8_t)((i) * 7u + ((i) >> 8) * 13u + 3u))

static void t_mmap_files(void) {
    uint64_t buf, fds;
    uint8_t x = 'Z', y = 0;
    long fd, wfd, m, m2, pid;
    int parent, child;
    uint32_t i;

    parent = fresh(131);
    buf = kf_ualloc(5000);
    fds = kf_ualloc(8);
    for (i = 0; i < 5000u; i++) {
        ((uint8_t *)kf_uptr(buf))[i] = PAT(i);
    }
    fd = tmp_open("/tmp/m", 0x42 /* O_CREAT|O_RDWR */, 0644);
    expect(SYS3(1, (uint64_t)fd, buf, 5000) == 5000, "a file of 5000 bytes");

    m = MMAP(0, 8192, 1 /* PROT_READ */, 2 /* MAP_PRIVATE */, fd, 0);
    {
        /* Read as it is touched (M-264): nothing is there before, so what the
         * file holds by then is what is seen, and past its last page nothing. */
        vibeos_vmspace_t v = ks_vm(parent);
        const long three = MMAP(0, 12288, 3, 2, fd, 0);
        uint8_t was = PAT(4500u), now = 'n';
        uint64_t one = kf_ualloc(1);
        long kid;

        expect(m > 0 && !vibeos_vmspace_mapped(&v, (uint64_t)m) && !vibeos_vmspace_mapped(&v, (uint64_t)m + 4096u),
               "a private mapping of a file has no page before one is touched");
        *(uint8_t *)kf_uptr(one) = now;
        (void)SYS4(18 /* pwrite64 */, (uint64_t)fd, one, 1, 4500);
        expect(kf_peek((uint64_t)three + 4500u, &y, 1) == 0 && y == 'n' &&
                   !vibeos_vmspace_mapped(&v, (uint64_t)three),
               "one touched is what the file holds then, and it alone");
        *(uint8_t *)kf_uptr(one) = was;
        (void)SYS4(18, (uint64_t)fd, one, 1, 4500);
        expect(kf_peek((uint64_t)three + 4500u, &y, 1) == 0 && y == 'n', "and stays what it was read as");
        expect(kf_peek((uint64_t)three + 8192u, &y, 1) != 0 && SYS3(1, (uint64_t)fd, (uint64_t)three + 8192u, 1) ==
                                                                  -VIBEOS_EFAULT,
               "a page past the file's last is nobody's to touch, the kernel's no more than the program's");
        expect(kf_poke((uint64_t)three + 1u, &x, 1) == 0 && kf_peek((uint64_t)three, &y, 1) == 0 && y == PAT(0u) &&
                   kf_peek((uint64_t)three + 1u, &y, 1) == 0 && y == 'Z',
               "a store into an untouched page has the file's bytes around it");
        expect(SYS3(28 /* madvise */, (uint64_t)three, 4096, 22 /* POPULATE_READ */) == 0 &&
                   SYS3(28, (uint64_t)m, 4096, 22) == 0 && vibeos_vmspace_mapped(&v, (uint64_t)m) &&
                   SYS3(28, (uint64_t)three + 8192u, 4096, 22) == -VIBEOS_EFAULT,
               "populated, a page is there; one the file has not cannot be");
        (void)SYS2(11, (uint64_t)m, 8192);
        m = MMAP(0, 8192, 1, 2, fd, 0);
        kid = SYS0(57);
        expect(kid > 0, "a fork with the mapping untouched");
        if (kid > 0) {
            kf_set_current(slot_of_pid(kid));
            expect(kf_peek((uint64_t)m + 4999u, &y, 1) == 0 && y == PAT(4999u), "the child reads the file too");
            kf_set_current(parent);
        }
    }
    expect(m > 0, "a private mapping of a file");
    for (i = 0; i < 5000u && m > 0; i += 613u) {
        (void)kf_peek((uint64_t)m + i, &y, 1);
        if (y != PAT(i)) {
            break;
        }
    }
    expect(i >= 5000u && kf_peek((uint64_t)m + 4999u, &y, 1) == 0 && y == PAT(4999u),
           "holds the file's bytes, across a page boundary");
    expect(mem_is((uint64_t)m + 5000u, 0, 8192 - 5000), "and zeros after the file's end");
    expect(kf_poke((uint64_t)m, &x, 1) != 0, "mapped read-only, it cannot be written");
    m2 = MMAP(0, 4096, 1, 2, fd, 4096);
    expect(m2 > 0 && kf_peek((uint64_t)m2, &y, 1) == 0 && y == PAT(4096u),
           "an offset starts the mapping that far into the file");

    /* Private means private: a store stays in the process. */
    m2 = MMAP(0, 4096, 3, 2, fd, 0);
    expect(m2 > 0 && kf_poke((uint64_t)m2, &x, 1) == 0 && mem_is((uint64_t)m2, 'Z', 1) &&
           SYS4(17, (uint64_t)fd, buf, 1, 0) == 1 && ((uint8_t *)kf_uptr(buf))[0] == PAT(0u),
           "a store into a private mapping does not reach the file");
    expect(SYS1(3, (uint64_t)fd) == 0 && kf_peek((uint64_t)m + 100u, &y, 1) == 0 &&
           y == PAT(100u), "the mapping outlives the descriptor it was made from");

    /* What cannot be mapped, and how it is said. */
    fd = tmp_open("/tmp/m", 0, 0);
    wfd = tmp_open("/tmp/m", 1, 0);
    (void)SYS2(293, fds, 0);
    expect(MMAP(0, 4096, 1, 2, fd, 100) == -VIBEOS_EINVAL, "an offset that is not a page multiple is EINVAL");
    expect(MMAP(0, 4096, 1, 2, 99, 0) == -VIBEOS_EBADF, "no descriptor is EBADF");
    expect(MMAP(0, 0, 2, 1, -1, 0) == -VIBEOS_EBADF && MMAP(0, 0, 1, 2, fd, 0) == -VIBEOS_EINVAL &&
           MMAP(0, 0, 3, MAP_PRIV_ANON, -1, 0) == -VIBEOS_EINVAL,
           "a length of zero is EINVAL, but a descriptor that is not open is EBADF first");
    expect(MMAP(0, 4096, 1, 2, wfd, 0) == -VIBEOS_EACCES, "a descriptor that cannot be read is EACCES");
    expect(MMAP(0, 4096, 1, 2, ((int32_t *)kf_uptr(fds))[0], 0) == -VIBEOS_ENODEV &&
           MMAP(0, 4096, 1, 2, tmp_open("/tmp", 0x10000, 0), 0) == -VIBEOS_ENODEV &&
           MMAP(0, 4096, 1, 2, 0, 0) == -VIBEOS_ENODEV, "a pipe, a directory and the console are ENODEV");
    /* The fake's own root filesystem: another implementation under the same call. */
    kf_fs_add("/f", "root file", 9, 0);
    m2 = MMAP(0, 4096, 1, 2, SYS2(2, ustr("/f"), 0), 0);
    expect(m2 > 0 && kf_peek((uint64_t)m2 + 5u, &y, 1) == 0 && y == 'f' && mem_is((uint64_t)m2 + 9u, 0, 16),
           "a file on another filesystem maps the same way");

    /* Fork: the child has the mapping, and each side's writes are its own. */
    m2 = MMAP(0, 4096, 3, MAP_PRIV_ANON, -1, 0);
    (void)kf_poke((uint64_t)m2, &x, 1);
    pid = SYS0(57);
    child = slot_of_pid(pid);
    expect(pid > 0 && child >= 0, "fork");
    kf_set_current(child);
    expect(mem_is((uint64_t)m2, 'Z', 1) && kf_peek((uint64_t)m + 100u, &y, 1) == 0 &&
           y == PAT(100u), "the child sees what the parent mapped");
    y = 'c';
    expect(kf_poke((uint64_t)m2, &y, 1) == 0 && mem_is((uint64_t)m2, 'c', 1), "the child writes its copy");
    kf_set_current(parent);
    expect(mem_is((uint64_t)m2, 'Z', 1), "and the parent's is as it was");

    /* brk, which could not run here before either. */
    expect(SYS1(12, 0) == 0x10000000l && SYS1(12, 0x10000000ull + 5000u) == 0x10002000l &&
           kf_poke(0x10001fffull, &x, 1) == 0 && mem_is(0x10000000ull, 0, 16),
           "brk grows the heap by whole zeroed pages");
    expect(SYS1(12, 0x10001000ull) == 0x10001000l && kf_peek(0x10001000ull, &y, 1) != 0,
           "and gives them back");
    expect(kf_lock_imbalance() == 0, "file mappings released every lock they took");
}

/* ---- /proc (L3 step 3) --------------------------------------------------------------- */

/* The kibibytes on the line of /proc/meminfo that starts with `name`, or -1. */
static long meminfo_kb(const char *text, const char *name) {
    const char *p = strstr(text, name);
    long v = 0;

    if (!p || (p != text && p[-1] != '\n')) {
        return -1;
    }
    p += strlen(name);
    if (*p++ != ':') {
        return -1;
    }
    while (*p == ' ') {
        p++;
    }
    if (*p < '0' || *p > '9') {
        return -1;
    }
    while (*p >= '0' && *p <= '9') {
        v = v * 10 + (*p++ - '0');
    }
    return strncmp(p, " kB\n", 4) == 0 ? v : -1;
}

static void t_procfs(void) {
    uint64_t buf, st = 0;
    char text[600];
    linux_stat_t sb;
    long fd, n, total, avail;

    fresh(161);
    buf = kf_ualloc(600);
    fd = SYS2(2, ustr("/proc/meminfo"), 0);
    n = fd >= 0 ? SYS3(0, (uint64_t)fd, buf, 599) : -1;
    expect(fd >= 0 && n > 0 && n < 599, "/proc/meminfo opens and reads");
    memset(text, 0, sizeof(text));
    if (n > 0) {
        memcpy(text, kf_uptr(buf), (size_t)n);
    }
    total = meminfo_kb(text, "MemTotal");
    avail = meminfo_kb(text, "MemAvailable");
    expect(total == (long)(vibeos_frame_total() * 4ull) && total > 0,
           "MemTotal is the memory there is, in kB, on a line laid out as Linux lays it");
    expect(avail > 0 && avail <= total && meminfo_kb(text, "MemFree") == avail &&
           meminfo_kb(text, "Cached") == 0 && meminfo_kb(text, "SwapTotal") == 0 &&
           meminfo_kb(text, "SwapFree") == 0, "and the other lines a harness reads are there");
    expect(SYS3(0, (uint64_t)fd, buf, 599) == 0, "the file ends");
    expect(sys(262, (uint64_t)(uint32_t)-100, ustr("/proc/meminfo"), (st = kf_ualloc(144)), 0, 0, 0, 0) == 0 &&
           (memcpy(&sb, kf_uptr(st), sizeof(sb)), sb.st_size == n) &&
           sb.st_mode == (VIBEOS_S_IFREG | 0444u), "its size is what a read returns, and it is read-only");
    {
        /* As Linux for the superuser: the file opens for writing and the write
         * is refused (EIO); a new name is not there (ENOENT). Only a tunable
         * takes a write (docs/abi/ L7). */
        long wfd = SYS3(2, ustr("/proc/meminfo"), 1, 0);

        expect(wfd >= 0 && SYS3(1, (uint64_t)wfd, ustr("1"), 1) == -VIBEOS_EIO &&
               SYS3(2, ustr("/proc/new"), 0x41, 0644) == -VIBEOS_ENOENT,
               "nothing under /proc is written or made");
        if (wfd >= 0) {
            (void)SYS1(3, (uint64_t)wfd);
        }
    }
    {
        /* M-145: the text changes length between two reads of one description. */
        char whole[600], parts[600];
        long a, b, c, again;
        long rfd;

        memset(whole, 0, sizeof(whole));
        memset(parts, 0, sizeof(parts));
        rfd = SYS2(2, ustr("/proc/meminfo"), 0);
        a = SYS3(0, (uint64_t)rfd, buf, 599);
        if (a > 0) {
            memcpy(whole, kf_uptr(buf), (size_t)a);
        }
        /* pread does not go through the kept text: it asks the filesystem for
         * that offset, so this is what holds the filesystem to it. */
        expect(a > 5 && sys(17, (uint64_t)rfd, buf, 5, 5, 0, 0, 0) == 5 &&
               memcmp(kf_uptr(buf), whole + 5, 5) == 0, "pread answers from the offset it names");
        (void)SYS3(8, (uint64_t)rfd, 0, 0);
        b = SYS3(0, (uint64_t)rfd, buf, 10);
        if (b > 0) {
            memcpy(parts, kf_uptr(buf), (size_t)b);
        }
        kf_set_mem_extra(900000000ull);
        c = b > 0 ? SYS3(0, (uint64_t)rfd, buf, 589) : -1;
        if (c > 0) {
            memcpy(parts + b, kf_uptr(buf), (size_t)c);
        }
        expect(a > 10 && b == 10 && b + c == a && memcmp(whole, parts, (size_t)a) == 0,
               "a file that changes between two reads is still the text the first one began");
        expect(SYS3(0, (uint64_t)rfd, buf, 599) == 0, "and it ends where that text ends");
        (void)SYS3(8, (uint64_t)rfd, 0, 0);
        again = SYS3(0, (uint64_t)rfd, buf, 599);
        expect(again > a, "a read from the start sees the file as it is now");
        (void)SYS1(3, (uint64_t)rfd);
        kf_set_mem_extra(0);
    }
    expect(SYS2(2, ustr("/proc/nothing"), 0) == -VIBEOS_ENOENT, "a name it does not have is ENOENT");
    fd = SYS2(2, ustr("/proc/sys/kernel/pid_max"), 0);
    n = fd >= 0 ? SYS3(0, (uint64_t)fd, buf, 599) : -1;
    expect(n == 8 && memcmp(kf_uptr(buf), "4194304\n", 8) == 0, "/proc/sys/kernel/pid_max is a number and a newline");
    {
        static const char want[] = "#PROTO: DHCP\nnameserver 8.9.10.11\n";
        uint32_t was;

        kf_net_up(0x0A00020Fu, 0x0A000202u);
        was = ks_net()->dns;
        ks_net()->dns = 0x08090A0Bu;
        fd = SYS2(2, ustr("/proc/net/pnp"), 0);
        n = fd >= 0 ? SYS3(0, (uint64_t)fd, buf, 599) : -1;
        expect(n == (long)sizeof(want) - 1 && memcmp(kf_uptr(buf), want, sizeof(want) - 1u) == 0,
               "/proc/net/pnp is the name server the network gave, as resolv.conf writes one");
        ks_net()->dns = 0;
        fd = SYS2(2, ustr("/proc/net/pnp"), 0);
        expect(fd >= 0 && SYS3(0, (uint64_t)fd, buf, 599) == 0, "and empty while none is known");
        ks_net()->dns = was;
    }
    fd = SYS2(2, ustr("/proc/sys/kernel/tainted"), 0);
    n = fd >= 0 ? SYS3(0, (uint64_t)fd, buf, 599) : -1;
    expect(n == 2 && memcmp(kf_uptr(buf), "0\n", 2) == 0, "/proc/sys/kernel/tainted: nothing taints this kernel");
    expect(sys(262, (uint64_t)(uint32_t)-100, ustr("/proc/sys/kernel"), st, 0, 0, 0, 0) == 0 &&
           (memcpy(&sb, kf_uptr(st), sizeof(sb)), (sb.st_mode & VIBEOS_S_IFMT) == VIBEOS_S_IFDIR) &&
           sys(262, (uint64_t)(uint32_t)-100, ustr("/proc/sys/ker"), st, 0, 0, 0, 0) == -VIBEOS_ENOENT,
           "the directories on the way to a file exist, and half a name does not");
    {
        /* /proc lists meminfo and sys, once each; /proc/sys lists kernel. */
        long d = SYS2(2, ustr("/proc"), 0x10000 /* O_DIRECTORY */);
        long got = d >= 0 ? SYS3(217, (uint64_t)d, buf, 599) : -1;
        const uint8_t *b = (const uint8_t *)kf_uptr(buf);
        int meminfo = 0, sysdir = 0, others = 0;
        long at = 0;

        while (got > 0 && at < got) {
            const char *nm = (const char *)b + at + 19;
            uint16_t rl = 0;
            memcpy(&rl, b + at + 16, 2);
            if (strcmp(nm, "meminfo") == 0) {
                meminfo += b[at + 18] == 8 /* DT_REG */;
            } else if (strcmp(nm, "sys") == 0) {
                sysdir += b[at + 18] == 4 /* DT_DIR */;
            } else if (strcmp(nm, ".") != 0 && strcmp(nm, "..") != 0) {
                others++;
            }
            at += rl;
        }
        expect(meminfo == 1 && sysdir == 1 && others > 0, "/proc lists a file and a directory, each once");
    }
}

/* ---- /proc and /dev (L2 step 6) ---------------------------------------------------------- */

/* A whole file, through open and read; the bytes read, or the open's error. */
static long read_whole(const char *path, char *out, long cap) {
    uint64_t b = kf_ualloc(4096);
    long fd = SYS2(2, ustr(path), 0), n, total = 0;

    if (fd < 0) {
        return fd;
    }
    while (total < cap - 1 &&
           (n = SYS3(0, (uint64_t)fd, b, (uint64_t)(cap - 1 - total > 4096 ? 4096 : cap - 1 - total))) > 0) {
        memcpy(out + total, kf_uptr(b), (size_t)n);
        total += n;
    }
    out[total] = 0;
    (void)SYS1(3, (uint64_t)fd);
    return total;
}

static long link_of(const char *path, char *out) {
    uint64_t b = kf_ualloc(256);
    long n = SYS3(89, ustr(path), b, 255);

    out[0] = 0;
    if (n >= 0) {
        memcpy(out, kf_uptr(b), (size_t)n);
        out[n] = 0;
    }
    return n;
}

/* Does the directory list `name`, and with which getdents64 type; -1 if not. */
static int dir_type(const char *path, const char *name) {
    uint64_t b = kf_ualloc(4096);
    long d = SYS2(2, ustr(path), 0x10000 /* O_DIRECTORY */), got;
    int type = -1;

    while (d >= 0 && (got = SYS3(217, (uint64_t)d, b, 4096)) > 0) {
        const uint8_t *p = (const uint8_t *)kf_uptr(b);
        long at = 0;

        while (at < got) {
            uint16_t rl = 0;
            memcpy(&rl, p + at + 16, 2);
            if (strcmp((const char *)p + at + 19, name) == 0) {
                type = p[at + 18];
            }
            at += rl;
        }
    }
    if (d >= 0) {
        (void)SYS1(3, (uint64_t)d);
    }
    return type;
}

static void press_a(void) {
    (void)vibeos_evdev_scancode(0x1E, ks_ticks());
}

/* /dev/input (DE0): the keyboard and the mouse as libevdev reads them. What an
 * event is made of is evdev_tests.c's. */
static void t_evdev(void) {
    linux_input_event_t e[4];
    linux_input_id_t id;
    linux_stat_t sb;
    vibeos_evdev_stats_t before, after;
    uint64_t b, st;
    uint8_t *u;
    long k, m, other;
    int i;

    fresh(173);
    vibeos_evdev_reset();
    b = kf_ualloc(4096);
    st = kf_ualloc(sizeof(sb));
    u = (uint8_t *)kf_uptr(b);
    expect(dir_type("/dev", "input") == 4 && SYS2(2, ustr("/dev/input/event0"), 0) == -VIBEOS_ENOENT,
           "evdev: /dev/input is there, and a device that is not has no node");
    vibeos_evdev_attach(VIBEOS_EVDEV_KEYBOARD);
    vibeos_evdev_attach(VIBEOS_EVDEV_MOUSE);
    expect(dir_type("/dev/input", "event0") == 2 && dir_type("/dev/input", "event1") == 2 &&
               dir_type("/dev/input", "event2") == -1 && SYS2(2, ustr("/dev/input/event10"), 0) == -VIBEOS_ENOENT,
           "evdev: two devices, two nodes");
    k = SYS2(2, ustr("/dev/input/event0"), VIBEOS_O_RDWR | VIBEOS_O_NONBLOCK);
    m = SYS2(2, ustr("/dev/input/event1"), VIBEOS_O_NONBLOCK);
    other = SYS2(2, ustr("/dev/input/event0"), VIBEOS_O_NONBLOCK);
    expect(k >= 0 && m >= 0 && other >= 0, "evdev: both open");
    expect(SYS2(5, (uint64_t)k, st) == 0 && (memcpy(&sb, kf_uptr(st), sizeof(sb)), sb.st_rdev == VIBEOS_MKDEV(13, 64)) &&
               sb.st_mode == (VIBEOS_S_IFCHR | 0660u) && sb.st_gid == 23u,
           "evdev: event0 is 13:64, root's and group input's");

    expect(SYS3(0, (uint64_t)k, b, 24) == -VIBEOS_EAGAIN && SYS3(0, (uint64_t)k, b, 23) == -VIBEOS_EINVAL,
           "evdev: nothing typed is EAGAIN, and room for less than an event EINVAL");
    press_a();
    expect(SYS3(0, (uint64_t)k, b, 95) == 48 && (memcpy(e, u, 48), e[0].type == 1 && e[0].code == 30 && e[0].value == 1) &&
               e[1].type == 0 && e[1].code == 0, "evdev: a key is an event and a report, 24 bytes each");
    expect(SYS3(0, (uint64_t)m, b, 96) == -VIBEOS_EAGAIN, "evdev: the mouse says nothing of a key");

    /* What libevdev asks before it reads. */
    expect(SYS3(16, (uint64_t)k, 0x80044501u, b) == 0 && *(uint32_t *)(void *)u == 0x010001u, "evdev: EVIOCGVERSION");
    expect(SYS3(16, (uint64_t)k, 0x80084502u, b) == 0 && (memcpy(&id, u, sizeof(id)), id.bustype == 0x11 && id.vendor == 1),
           "evdev: EVIOCGID, a keyboard on the i8042");
    memset(u, 0xEE, 64);
    expect(SYS3(16, (uint64_t)k, 0x81004506u, b) == 29 && strcmp((char *)u, "AT Translated Set 2 keyboard") == 0,
           "evdev: EVIOCGNAME answers with the name's length");
    memset(u, 0xEE, 64);
    expect(SYS3(16, (uint64_t)k, 0x80044506u, b) == 4 && memcmp(u, "AT T\xEE", 5) == 0,
           "evdev: and writes no more than the caller has room for");
    expect(SYS3(16, (uint64_t)k, 0x80044520u, b) == 4 && *(uint32_t *)(void *)u == 0x100003u &&
               SYS3(16, (uint64_t)m, 0x80044520u, b) == 4 && *(uint32_t *)(void *)u == 0x7u,
           "evdev: EVIOCGBIT(0): a keyboard has keys and repeats, a mouse buttons and movement");
    expect(SYS3(16, (uint64_t)m, 0x80084522u, b) == 8 && u[0] == 3u && SYS3(16, (uint64_t)m, 0x80084509u, b) == 8 &&
               u[0] == 1u && SYS3(16, (uint64_t)m, 0x80604521u, b) == 96 && u[0x110 / 8] == 7u,
           "evdev: a mouse moves in x and y, is a pointer and has three buttons");
    expect(SYS3(16, (uint64_t)k, 0x80604518u, b) == 96 && u[30 / 8] == 1u << (30 % 8),
           "evdev: EVIOCGKEY says that A is still down");
    expect(SYS3(16, (uint64_t)k, 0x80604518u, 0x10) == -VIBEOS_EFAULT, "evdev: a request's pointer is judged");
    expect(SYS3(16, (uint64_t)k, 0x5401u, b) != 0, "evdev: a keyboard is not a terminal");

    /* The clock: what is queued under the old one goes. */
    press_a();
    *(uint32_t *)(void *)u = 1;
    expect(SYS3(16, (uint64_t)k, 0x400445A0u, b) == 0 && SYS3(0, (uint64_t)k, b, 96) == -VIBEOS_EAGAIN,
           "evdev: EVIOCSCLOCKID empties the queue");
    press_a();
    expect(SYS3(0, (uint64_t)k, b, 96) == 48 && (memcpy(e, u, 48), e[0].sec == (int64_t)(ks_ticks() / ks_hz())) &&
               e[0].value == 2, "evdev: and what follows is on the clock that was asked for");
    *(uint32_t *)(void *)u = 9;
    expect(SYS3(16, (uint64_t)k, 0x400445A0u, b) == -VIBEOS_EINVAL, "evdev: not every clock will do");

    /* A read that waits, and a poll. */
    expect(SYS3(72, (uint64_t)k, 4 /* F_SETFL */, 0) == 0, "evdev: may wait");
    {
        kf_outcome_t how = KF_RETURNED;
        uint32_t cut = kf_waits_cut();

        kf_wake_after_look();
        (void)sys(0, (uint64_t)k, b, 24, 0, 0, 0, &how);
        expect(how == KF_BLOCKED && kf_waits_cut() - cut == 1u,
               "evdev: a read waits for a key, and one that comes between its look and its wait is seen");
        press_a();
        expect(SYS3(0, (uint64_t)k, b, 24) == 24, "evdev: and with a key there it does not wait");
    }
    {
        int32_t *pf = (int32_t *)(void *)u;

        pf[0] = (int32_t)k;
        pf[1] = 1;
        pf[2] = (int32_t)m;
        pf[3] = 1;
        expect(SYS3(7, b, 2, 0) == 1 && pf[1] >> 16 == 1 && pf[3] >> 16 == 0, "evdev: poll says which of them has events");
    }

    /* A compositor takes it, and loses it. The argument is a number. */
    expect(SYS3(16, (uint64_t)k, VIBEOS_IOCTL_EVIOCGRAB, 1) == 0 &&
               SYS3(16, (uint64_t)other, VIBEOS_IOCTL_EVIOCGRAB, 1) == -VIBEOS_EBUSY &&
               SYS3(16, (uint64_t)other, VIBEOS_IOCTL_EVIOCGRAB, 0) == -VIBEOS_EINVAL &&
               vibeos_evdev_scancode(0x9E, ks_ticks()) == 1, "evdev: EVIOCGRAB is one client's");
    expect(SYS3(16, (uint64_t)k, VIBEOS_IOCTL_EVIOCREVOKE, 0) == 0 && SYS3(0, (uint64_t)k, b, 96) == -VIBEOS_ENODEV &&
               SYS3(16, (uint64_t)k, 0x80044501u, b) == -VIBEOS_ENODEV && vibeos_evdev_scancode(0x1E, ks_ticks()) == 0,
           "evdev: EVIOCREVOKE leaves a descriptor that is good for nothing, and the keyboard free");
    vibeos_evdev_stats(&before);
    for (i = 0; i < 40; i++) {
        long fd = SYS2(2, ustr("/dev/input/event0"), 0);

        expect(fd >= 0 && SYS1(3, (uint64_t)fd) == 0, "evdev: a closed descriptor gives its place back");
    }
    (void)SYS1(3, (uint64_t)k);
    (void)SYS1(3, (uint64_t)m);
    (void)SYS1(3, (uint64_t)other);
    vibeos_evdev_stats(&after);
    expect(after.bad_client == 0u && before.bad_client == 0u, "evdev: each client closed once");
    vibeos_evdev_reset();
}

/* What a file holds, through open and read. */
static const char *file_says(const char *path) {
    static char text[4097];
    uint64_t u = kf_ualloc(4096);
    long fd = SYS2(2, ustr(path), 0), n;

    if (fd < 0) {
        return "(it does not open)";
    }
    n = SYS3(0, (uint64_t)fd, u, 4096);
    (void)SYS1(3, (uint64_t)fd);
    if (n < 0) {
        return "(it is not read)";
    }
    memcpy(text, kf_uptr(u), (size_t)n);
    text[n] = 0;
    return text;
}

/* Every node below `dir`: a link's target is there, a file says something, and a name
 * is listed once. How many, or -1. */
static int sys_tree(const char *dir) {
    const vibeos_fs_ops_t *op = vibeos_sysfs_ops();
    char name[64], path[256], to[256], link[256];
    vibeos_fs_node_t n;
    int seen = 0, below;
    uint32_t i;

    for (i = 0; op->list(0, dir, i, name, sizeof(name), 0, 0) == 0; i++) {
        snprintf(path, sizeof(path), "%s%s%s", dir, *dir ? "/" : "", name);
        memset(&n, 0, sizeof(n));
        if (op->lookup(0, path, &n) != 0) {
            printf("sysfs: %s is listed and not there\n", path);
            return -1;
        }
        seen++;
        if ((n.mode & 0170000u) == 0120000u) {
            char *at = to, *t;
            long len = op->readlink(0, path, link, sizeof(link) - 1u);

            link[len > 0 ? len : 0] = 0;
            snprintf(to, sizeof(to), "%s", dir);
            at = to + strlen(to);
            for (t = strtok(link, "/"); t; t = strtok(0, "/")) {
                if (strcmp(t, "..") == 0) {
                    while (at > to && *--at != '/') {
                    }
                    *at = 0;
                } else {
                    snprintf(at, sizeof(to) - (size_t)(at - to), "%s%s", at > to ? "/" : "", t);
                    at += strlen(at);
                }
            }
            if (len <= 0 || op->lookup(0, to, &n) != 0 || !n.is_dir) {
                printf("sysfs: %s goes to %s, which is no directory\n", path, to);
                return -1;
            }
        } else if (n.is_dir) {
            if ((below = sys_tree(path)) < 0) {
                return -1;
            }
            seen += below;
        } else if (op->read_at(0, &n, 0, to, sizeof(to)) <= 0) {
            printf("sysfs: %s says nothing\n", path);
            return -1;
        }
    }
    return seen;
}

/* /sys as libudev and libdrm walk it (DE1), against what a Linux 6.8 machine with an
 * i8042 says at the same paths. */
static void t_sysfs(void) {
    const char *key;
    char buf[8];
    vibeos_fs_node_t n;
    int all;

    fresh(174);
    vibeos_evdev_reset();
    all = sys_tree("");
    expect(all > 10 && dir_type("/sys/class/input", "event0") == -1 && dir_type("/sys/class/drm", "card0") == 10,
           "sysfs: a machine with no keyboard lists none");
    vibeos_evdev_attach(VIBEOS_EVDEV_KEYBOARD);
    vibeos_evdev_attach(VIBEOS_EVDEV_MOUSE);
    expect(sys_tree("") > all + 60, "sysfs: every link goes to a directory, every file says something");
    expect(dir_type("/sys/class/input", "event0") == 10 && dir_type("/sys/dev/char", "13:65") == 10 &&
               dir_type("/sys/class/input/event0/", "uevent") == 8 && dir_type("/sys/devices/platform", "i8042") == 4,
           "sysfs: a class's entries are links, and a device is a directory");
    expect(strcmp(file_says("/sys/class/input/event0/uevent"), "MAJOR=13\nMINOR=64\nDEVNAME=input/event0\n") == 0 &&
               strcmp(file_says("/sys/dev/char/13:65/dev"), "13:65\n") == 0 &&
               strcmp(file_says("/sys/dev/char/226:0/uevent"),
                      "MAJOR=226\nMINOR=0\nDEVNAME=dri/card0\nDEVTYPE=drm_minor\n") == 0,
           "sysfs: a device says its number and its name under /dev");
    expect(strcmp(file_says("/sys/class/input/event1/device/capabilities/key"), "70000 0 0 0 0\n") == 0 &&
               strcmp(file_says("/sys/class/input/event1/device/capabilities/rel"), "3\n") == 0 &&
               strcmp(file_says("/sys/class/input/event1/device/capabilities/ev"), "7\n") == 0 &&
               strcmp(file_says("/sys/class/input/event0/device/capabilities/rel"), "0\n") == 0 &&
               strcmp(file_says("/sys/class/input/event0/device/capabilities/ev"), "100003\n") == 0,
           "sysfs: what a device can report, in Linux's words of 64 bits");
    key = file_says("/sys/class/input/event0/device/capabilities/key");
    expect(strstr(key, " fffffffffffffffe\n") != 0, "sysfs: every plain key is there, and key 0 is none");
    expect(strcmp(file_says("/sys/class/input/event0/device/id/version"), "ab41\n") == 0 &&
               strcmp(file_says("/sys/class/input/event1/device/uevent"),
                      "PRODUCT=11/2/1/0\nNAME=\"PS/2 Generic Mouse\"\nPHYS=\"isa0060/serio1/input0\"\n"
                      "PROP=1\nEV=7\nKEY=70000 0 0 0 0\nREL=3\n") == 0,
           "sysfs: and what it is");
    expect(strcmp(file_says("/sys/class/drm/card0-Virtual-1/modes"), "100x60\n") == 0 &&
               dir_type("/sys/dev/char/226:0/device", "drm") == 4, "sysfs: the screen, its mode, and libdrm's sign of a card");
    expect(vibeos_sysfs_ops()->lookup(0, "class/drm/card0", &n) == 0 && (n.mode & 0777u) == 0777u &&
               vibeos_sysfs_ops()->lookup(0, "bus/serio/", &n) == 0 && n.is_dir &&
               vibeos_sysfs_ops()->lookup(0, "devices/platform/i8042/serio0/input/input0/name/x", &n) == -VIBEOS_ENOTDIR &&
               vibeos_sysfs_ops()->lookup(0, "clas", &n) == -VIBEOS_ENOENT, "sysfs: a file is not a directory");
    expect(vibeos_sysfs_ops()->lookup(0, "devices/platform/i8042/serio0/input/input0/event0/uevent", &n) == 0 &&
               vibeos_sysfs_ops()->read_at(0, &n, 9, buf, 4) == 4 && memcmp(buf, "MINO", 4) == 0 &&
               vibeos_sysfs_ops()->read_at(0, &n, 4000, buf, 4) == 0, "sysfs: read from the middle, and past the end");
    expect(SYS2(2, ustr("/sys/class/input/event0/uevent"), 1) == -VIBEOS_EROFS, "sysfs: nobody writes it");
    g_kf_no_screen = 1;
    expect(dir_type("/sys/class/drm", "card0") == -1 && dir_type("/sys/dev/char", "226:0") == -1,
           "sysfs: no screen, no card");
    g_kf_no_screen = 0;
}

/* One request of a card's, its argument through user memory and back. */
static long drm_req(long fd, uint32_t req, void *arg) {
    static uint64_t at;
    const uint32_t n = (req >> 16) & 0x3FFFu;
    long r;

    at = kf_ualloc(256);
    memcpy(kf_uptr(at), arg, n);
    r = SYS3(16, (uint64_t)fd, req, at);
    memcpy(arg, kf_uptr(at), n);
    return r;
}

static uint32_t drm_buffer(long fd, uint32_t w, uint32_t h, uint64_t *va, uint32_t *pitch, uint32_t *handle) {
    linux_drm_create_dumb_t c = {.width = w, .height = h, .bpp = 32};
    linux_drm_map_dumb_t m = {0};
    linux_drm_fb_cmd_t f = {.width = w, .height = h, .bpp = 32, .depth = 24};

    if (drm_req(fd, LINUX_DRM_IOCTL_MODE_CREATE_DUMB, &c) != 0) {
        return 0;
    }
    m.handle = f.handle = *handle = c.handle;
    f.pitch = *pitch = c.pitch;
    if (drm_req(fd, LINUX_DRM_IOCTL_MODE_MAP_DUMB, &m) != 0 || drm_req(fd, LINUX_DRM_IOCTL_MODE_ADDFB, &f) != 0) {
        return 0;
    }
    *va = (uint64_t)sys(9, 0, c.size, 3, 1 /* MAP_SHARED */, (uint64_t)fd, m.offset, 0);
    return (int64_t)*va > 0 ? f.fb_id : 0;
}

static int drm_paint(uint64_t va, uint32_t pitch, uint32_t w, uint32_t h, uint32_t base) {
    uint32_t row[256], x, y;
    int ok = 1;

    for (y = 0; y < h; y++) {
        for (x = 0; x < w; x++) {
            row[x] = base + y * 256u + x;
        }
        /* A row may cross into another page, and a poke is one page's. */
        for (x = 0; x < w; x++) {
            ok &= kf_poke(va + (uint64_t)y * pitch + x * 4u, &row[x], 4) == 0;
        }
    }
    return ok;
}

static int drm_shows(uint32_t base) {
    uint32_t x, y;

    for (y = 0; y < KF_SCREEN_H; y++) {
        for (x = 0; x < KF_SCREEN_W; x++) {
            if (g_kf_screen[y][x] != base + y * 256u + x) {
                return 0;
            }
        }
    }
    return 1;
}

/* What wlroots asks of a card besides (DE1): a buffer made at one open of it, handed
 * to another as a descriptor and shown there; and the screen put to sleep. */
static void t_drm_prime(void) {
    const uint32_t w = KF_SCREEN_W, h = KF_SCREEN_H;
    linux_drm_prime_handle_t p = {0}, q = {0};
    linux_drm_fb_cmd_t f = {.width = w, .height = h, .bpp = 32, .depth = 24};
    linux_drm_crtc_t crtc = {.crtc_id = 31u, .mode_valid = 1, .count_connectors = 1};
    linux_drm_connector_set_property_t set = {.connector_id = 33u, .prop_id = 36u, .value = 3};
    linux_drm_obj_get_properties_t props = {.obj_id = 33u, .obj_type = LINUX_DRM_MODE_OBJECT_CONNECTOR, .count_props = 1};
    linux_drm_get_property_t prop = {.prop_id = 36u};
    linux_drm_get_connector_t con = {.connector_id = 33u, .count_modes = 1};
    linux_drm_get_cap_t cap = {.capability = LINUX_DRM_CAP_PRIME};
    uint64_t va = 0, u, sync = 5u;
    uint32_t pitch = 0, handle = 0, both[2] = {0, 0}, px = 0;
    long screen, maker, map;

    fresh(174);
    screen = SYS2(2, ustr("/dev/dri/card0"), VIBEOS_O_RDWR);
    maker = SYS2(2, ustr("/dev/dri/card0"), VIBEOS_O_RDWR);
    u = kf_ualloc(4096);
    expect(drm_req(maker, LINUX_DRM_IOCTL_GET_CAP, &cap) == 0 && cap.value == 3u, "prime: a card says it can");
    expect(drm_buffer(maker, w, h, &va, &pitch, &handle) != 0u && drm_paint(va, pitch, w, h, 0x330000u),
           "prime: a buffer, drawn in");
    p.handle = handle;
    p.flags = LINUX_DRM_CLOEXEC | LINUX_DRM_RDWR;
    expect(drm_req(maker, LINUX_DRM_IOCTL_PRIME_HANDLE_TO_FD, &p) == 0 && p.fd > maker &&
               SYS3(72, (uint64_t)p.fd, 1 /* F_GETFD */, 0) == 1, "prime: is a descriptor, closed at exec when asked");
    q.handle = handle + 1u;
    expect(drm_req(maker, LINUX_DRM_IOCTL_PRIME_HANDLE_TO_FD, &q) == -VIBEOS_ENOENT &&
               (q.handle = handle, q.flags = 4u, drm_req(maker, LINUX_DRM_IOCTL_PRIME_HANDLE_TO_FD, &q)) == -VIBEOS_EINVAL &&
               (q.flags = 0, drm_req(screen, LINUX_DRM_IOCTL_PRIME_HANDLE_TO_FD, &q)) == -VIBEOS_ENOENT,
           "prime: no such buffer, no such flag, not this client's");
    expect(SYS3(8, (uint64_t)p.fd, 0, 2) == (long)((uint64_t)((pitch * h + 4095u) & ~4095u)) &&
               SYS3(8, (uint64_t)p.fd, 0, 0) == 0 && SYS3(8, (uint64_t)p.fd, 4, 0) == -VIBEOS_EINVAL,
           "prime: that says how large it is");
    map = sys(9, 0, 4096, 3, 1, (uint64_t)p.fd, 0, 0);
    expect(map > 0 && kf_peek((uint64_t)map + 4u, &px, 4) == 0 && px == 0x330001u &&
               sys(9, 0, 4096, 3, 1, (uint64_t)p.fd, 1ull << 24, 0) == -VIBEOS_EINVAL, "prime: maps, and ends");
    expect(drm_req(p.fd, LINUX_DMA_BUF_IOCTL_SYNC, &sync) == 0 &&
               (sync = 8u, drm_req(p.fd, LINUX_DMA_BUF_IOCTL_SYNC, &sync)) == -VIBEOS_EINVAL, "prime: and is synchronised");

    /* The other client: nothing by that name until it is handed the buffer. */
    f.pitch = pitch;
    f.handle = handle;
    expect(drm_req(screen, LINUX_DRM_IOCTL_MODE_ADDFB, &f) == -VIBEOS_ENOENT, "prime: a number is not a buffer");
    q = (linux_drm_prime_handle_t){.fd = (int32_t)screen};
    expect(drm_req(screen, LINUX_DRM_IOCTL_PRIME_FD_TO_HANDLE, &q) == -VIBEOS_EINVAL &&
               (q.fd = 999, drm_req(screen, LINUX_DRM_IOCTL_PRIME_FD_TO_HANDLE, &q)) == -VIBEOS_EBADF &&
               (q.fd = p.fd, drm_req(p.fd, LINUX_DRM_IOCTL_PRIME_FD_TO_HANDLE, &q)) == -VIBEOS_ENOTTY,
           "prime: only a buffer's descriptor, and only a card takes one");
    /* The argument read, and gone when the answer is written (#285): the number
     * nobody was told is free again, and nothing holds the buffer by a name nobody
     * was told either - the last lines here count what is held. */
    *(linux_drm_prime_handle_t *)kf_uptr(u) = (linux_drm_prime_handle_t){.handle = handle};
    kf_fault(u, sizeof(p));
    kf_fault_later(1);
    expect(SYS3(16, (uint64_t)maker, LINUX_DRM_IOCTL_PRIME_HANDLE_TO_FD, u) == -VIBEOS_EFAULT &&
               SYS3(72, (uint64_t)p.fd + 1u, 1 /* F_GETFD */, 0) == -VIBEOS_EBADF,
           "prime: a descriptor nobody was told of is taken back");
    kf_fault(0, 0);
    *(linux_drm_prime_handle_t *)kf_uptr(u) = (linux_drm_prime_handle_t){.fd = p.fd};
    kf_fault(u, sizeof(p));
    kf_fault_later(1);
    expect(SYS3(16, (uint64_t)screen, LINUX_DRM_IOCTL_PRIME_FD_TO_HANDLE, u) == -VIBEOS_EFAULT &&
               drm_req(screen, LINUX_DRM_IOCTL_MODE_ADDFB, &f) == -VIBEOS_ENOENT,
           "prime: nor a handle given to who was not told");
    kf_fault(0, 0);
    expect(drm_req(screen, LINUX_DRM_IOCTL_PRIME_FD_TO_HANDLE, &q) == 0 && (both[0] = q.handle) != 0u &&
               drm_req(screen, LINUX_DRM_IOCTL_PRIME_FD_TO_HANDLE, &q) == 0 && q.handle == both[0],
           "prime: handed over, it has one name however often");
    f.handle = q.handle;
    both[0] = q.handle;
    expect(drm_req(screen, LINUX_DRM_IOCTL_MODE_ADDFB, &f) == 0 && drm_req(screen, LINUX_DRM_IOCTL_GEM_CLOSE, both) == 0 &&
               drm_req(screen, LINUX_DRM_IOCTL_GEM_CLOSE, both) == -VIBEOS_EINVAL, "prime: a framebuffer on it, the name closed");
    (void)SYS1(3, (uint64_t)maker);
    (void)SYS1(3, (uint64_t)p.fd);
    con.modes_ptr = u;
    expect(drm_req(screen, LINUX_DRM_IOCTL_MODE_GETCONNECTOR, &con) == 0 && con.count_props == 1u, "dpms: a connector has it");
    memcpy(&crtc.mode, kf_uptr(u), sizeof(crtc.mode));
    *(uint32_t *)kf_uptr(u) = 33u;
    crtc.set_connectors_ptr = u;
    crtc.fb_id = f.fb_id;
    expect(drm_req(screen, LINUX_DRM_IOCTL_MODE_SETCRTC, &crtc) == 0 && drm_shows(0x330000u),
           "prime: shown after its maker is gone");

    {   /* No cursor: none is shown, and hiding it is done. */
        linux_drm_mode_cursor_t c = {.flags = LINUX_DRM_MODE_CURSOR_BO, .crtc_id = 31u};

        expect(drm_req(screen, LINUX_DRM_IOCTL_MODE_CURSOR, &c) == 0 &&
                   (c.handle = 1u, drm_req(screen, LINUX_DRM_IOCTL_MODE_CURSOR, &c)) == -VIBEOS_ENXIO &&
                   (c.handle = 0, c.flags = LINUX_DRM_MODE_CURSOR_MOVE,
                    drm_req(screen, LINUX_DRM_IOCTL_MODE_CURSOR, &c)) == -VIBEOS_ENXIO &&
                   (c.flags = 0, drm_req(screen, LINUX_DRM_IOCTL_MODE_CURSOR, &c)) == -VIBEOS_EINVAL &&
                   (c.flags = 1, c.crtc_id = 32u, drm_req(screen, LINUX_DRM_IOCTL_MODE_CURSOR, &c)) == -VIBEOS_ENOENT,
               "cursor: a card without one hides it and shows none");
    }

    /* Asleep is black, and what is drawn meanwhile waits. */
    expect(drm_req(screen, LINUX_DRM_IOCTL_MODE_GETPROPERTY, &prop) == 0 && strcmp(prop.name, "DPMS") == 0 &&
               prop.count_values == 4u && prop.flags == LINUX_DRM_MODE_PROP_ENUM, "dpms: a property a program may set");
    expect(drm_req(screen, LINUX_DRM_IOCTL_MODE_SETPROPERTY, &set) == 0 && g_kf_screen[0][0] == 0u &&
               g_kf_screen[KF_SCREEN_H - 1u][KF_SCREEN_W - 1u] == 0u && g_kf_lent == 1, "dpms: off is black");
    {
        linux_drm_dirty_cmd_t dirty = {.fb_id = f.fb_id};

        props.props_ptr = u + 16;          /* not over the connectors at u */
        props.prop_values_ptr = u + 8;
        expect(drm_req(screen, LINUX_DRM_IOCTL_MODE_DIRTYFB, &dirty) == 0 && g_kf_screen[0][1] == 0u &&
                   drm_req(screen, LINUX_DRM_IOCTL_MODE_OBJ_GETPROPERTIES, &props) == 0 &&
                   *(uint64_t *)kf_uptr(u + 8) == 3u, "dpms: stays black, and says so");
    }
    set.value = 0;
    expect(drm_req(screen, LINUX_DRM_IOCTL_MODE_SETPROPERTY, &set) == 0 && drm_shows(0x330000u), "dpms: on is what was there");
    set.value = 4;
    expect(drm_req(screen, LINUX_DRM_IOCTL_MODE_SETPROPERTY, &set) == -VIBEOS_EINVAL, "dpms: there are four");
    set.value = 3;
    expect(drm_req(screen, LINUX_DRM_IOCTL_MODE_SETPROPERTY, &set) == 0 && g_kf_screen[0][1] == 0u &&
               drm_req(screen, LINUX_DRM_IOCTL_MODE_SETCRTC, &crtc) == 0 && drm_shows(0x330000u), "dpms: a mode set wakes it");
    expect(drm_req(screen, LINUX_DRM_IOCTL_MODE_SETPROPERTY, &set) == 0 && SYS1(3, (uint64_t)screen) == 0 &&
               g_kf_lent == 0 && vibeos_drm_pages() == 0u, "prime: every hold is given back, from a sleeping screen too");
    screen = SYS2(2, ustr("/dev/dri/card0"), VIBEOS_O_RDWR);
    expect(drm_req(screen, LINUX_DRM_IOCTL_MODE_OBJ_GETPROPERTIES, &props) == 0 && *(uint64_t *)kf_uptr(u + 8) == 0u,
           "dpms: the next finds it awake");
    (void)SYS1(3, (uint64_t)screen);
}

/* /dev/dri/card0 (DE0): what a program that draws does, in the order it does it. */
static void t_drm(void) {
    const uint32_t w = KF_SCREEN_W, h = KF_SCREEN_H;
    linux_drm_version_t v = {0};
    linux_drm_card_res_t res = {0};
    linux_drm_get_connector_t con = {0};
    linux_drm_crtc_t crtc = {0};
    linux_drm_modeinfo_t mode;
    linux_drm_page_flip_t flip = {0};
    linux_drm_event_vblank_t ev;
    linux_drm_get_cap_t cap = {.capability = LINUX_DRM_CAP_DUMB_BUFFER};
    linux_drm_set_client_cap_t ccap = {.capability = LINUX_DRM_CLIENT_CAP_UNIVERSAL_PLANES, .value = 1};
    linux_drm_get_plane_res_t planes = {0};
    linux_drm_obj_get_properties_t props = {.obj_type = LINUX_DRM_MODE_OBJECT_PLANE};
    linux_drm_get_property_t prop = {0};
    linux_drm_create_dumb_t big = {.width = 4096, .height = 4097, .bpp = 32};
    linux_drm_dirty_cmd_t dirty = {0};
    linux_drm_clip_rect_t clip = {.x1 = 10, .y1 = 5, .x2 = 12, .y2 = 6};
    uint64_t va1 = 0, va2 = 0, u, at;
    uint32_t p1 = 0, p2 = 0, h1 = 0, h2 = 0, fb1, fb2, small, px = 0, none = 0;
    long fd, other;

    fresh(174);
    expect(dir_type("/dev/dri", "card0") == 2, "drm: a machine with a screen has a card");
    g_kf_no_screen = 1;
    expect(SYS2(2, ustr("/dev/dri/card0"), 2) == -VIBEOS_ENOENT, "drm: and one without has none");
    g_kf_no_screen = 0;
    fd = SYS2(2, ustr("/dev/dri/card0"), VIBEOS_O_RDWR | VIBEOS_O_NONBLOCK);
    other = SYS2(2, ustr("/dev/dri/card0"), VIBEOS_O_RDWR);
    u = kf_ualloc(4096);
    expect(fd >= 0 && other >= 0, "drm: it opens, twice");

    /* Who it is, asked twice as libdrm does: how long, then what. */
    expect(drm_req(fd, LINUX_DRM_IOCTL_VERSION, &v) == 0 && v.version_major == 1 && v.name_len == 5, "drm: VERSION");
    v.name = u;
    v.name_len = 3;
    v.date_len = v.desc_len = 0;
    memset(kf_uptr(u), 'z', 8);
    expect(drm_req(fd, LINUX_DRM_IOCTL_VERSION, &v) == 0 && v.name_len == 5 && memcmp(kf_uptr(u), "giazz", 5) == 0,
           "drm: a name is cut to the room for it");
    v.name = 0x10;
    v.name_len = 5;
    expect(drm_req(fd, LINUX_DRM_IOCTL_VERSION, &v) == -VIBEOS_EFAULT, "drm: a pointer inside a request is judged");
    expect(drm_req(fd, LINUX_DRM_IOCTL_GET_CAP, &cap) == 0 && cap.value == 1, "drm: it has dumb buffers");
    cap.capability = 0x99;
    expect(drm_req(fd, LINUX_DRM_IOCTL_GET_CAP, &cap) == -VIBEOS_EINVAL, "drm: and not what nobody has heard of");

    /* What there is to draw on. */
    expect(drm_req(fd, LINUX_DRM_IOCTL_MODE_GETRESOURCES, &res) == 0 && res.count_crtcs == 1 &&
               res.count_connectors == 1 && res.count_encoders == 1 && res.count_fbs == 0, "drm: one of each");
    res.crtc_id_ptr = u;
    res.connector_id_ptr = u + 4;
    res.encoder_id_ptr = u + 8;
    expect(drm_req(fd, LINUX_DRM_IOCTL_MODE_GETRESOURCES, &res) == 0, "drm: and their numbers");
    crtc.crtc_id = ((uint32_t *)kf_uptr(u))[0];
    con.connector_id = ((uint32_t *)kf_uptr(u))[1];
    con.count_modes = 1;
    con.modes_ptr = u + 64;
    expect(drm_req(fd, LINUX_DRM_IOCTL_MODE_GETCONNECTOR, &con) == 0 && con.connection == 1 && con.count_modes == 1 &&
               (memcpy(&mode, kf_uptr(u + 64), sizeof(mode)), mode.hdisplay == w && mode.vdisplay == h) &&
               strcmp(mode.name, "100x60") == 0, "drm: a connected screen of the size there is");
    expect(drm_req(fd, LINUX_DRM_IOCTL_MODE_GETPLANERESOURCES, &planes) == 0 && planes.count_planes == 0 &&
               drm_req(fd, LINUX_DRM_IOCTL_SET_CLIENT_CAP, &ccap) == 0, "drm: the plane shows only to who asks");
    planes.count_planes = 1;
    planes.plane_id_ptr = u;
    expect(drm_req(fd, LINUX_DRM_IOCTL_MODE_GETPLANERESOURCES, &planes) == 0 && planes.count_planes == 1, "drm: one");
    props.obj_id = *(uint32_t *)kf_uptr(u);
    props.count_props = 1;
    props.props_ptr = u;
    props.prop_values_ptr = u + 8;
    expect(drm_req(fd, LINUX_DRM_IOCTL_MODE_OBJ_GETPROPERTIES, &props) == 0 && props.count_props == 1 &&
               *(uint64_t *)kf_uptr(u + 8) == 1u, "drm: it is a primary plane");
    prop.prop_id = *(uint32_t *)kf_uptr(u);
    expect(drm_req(fd, LINUX_DRM_IOCTL_MODE_GETPROPERTY, &prop) == 0 && strcmp(prop.name, "type") == 0 &&
               prop.count_enum_blobs == 3, "drm: by a property called type");
    ccap.capability = LINUX_DRM_CLIENT_CAP_ATOMIC;
    expect(drm_req(fd, LINUX_DRM_IOCTL_SET_CLIENT_CAP, &ccap) == -VIBEOS_EOPNOTSUPP, "drm: no atomic mode setting");

    /* Two buffers, drawn in and shown. */
    fb1 = drm_buffer(fd, w, h, &va1, &p1, &h1);
    fb2 = drm_buffer(fd, w, h, &va2, &p2, &h2);
    expect(fb1 != 0 && fb2 != 0 && fb1 != fb2 && p1 >= w * 4u, "drm: two buffers, mapped, and a framebuffer on each");
    if (fb1 == 0u || fb2 == 0u) {
        return;
    }
    expect(kf_peek(va1, &px, 4) == 0 && px == 0, "drm: a buffer starts black, not with somebody's memory");
    expect(drm_paint(va1, p1, w, h, 0x110000u) && drm_paint(va2, p2, w, h, 0x220000u), "drm: drawn in");
    crtc.mode_valid = 1;
    crtc.mode = mode;
    crtc.fb_id = fb1;
    crtc.count_connectors = 1;
    crtc.set_connectors_ptr = u;
    *(uint32_t *)kf_uptr(u) = con.connector_id;
    expect(drm_req(other, LINUX_DRM_IOCTL_MODE_SETCRTC, &crtc) == -VIBEOS_EACCES && g_kf_lent == 0,
           "drm: only the master sets the mode");
    expect(drm_req(other, LINUX_DRM_IOCTL_SET_MASTER, &none) == -VIBEOS_EBUSY, "drm: and there is one");
    expect(drm_req(fd, LINUX_DRM_IOCTL_MODE_SETCRTC, &crtc) == 0 && g_kf_lent == 1 && drm_shows(0x110000u),
           "drm: the first buffer is on the screen, and the console is off it");
    small = drm_buffer(fd, w, h - 1u, &va2, &p2, &h2);
    flip.crtc_id = crtc.crtc_id;
    flip.fb_id = small;
    expect(small != 0 && drm_req(fd, LINUX_DRM_IOCTL_MODE_PAGE_FLIP, &flip) == -VIBEOS_ENOSPC,
           "drm: a framebuffer smaller than the screen is refused");
    flip.fb_id = fb2;
    flip.flags = 1;
    flip.user_data = 0xABCDEF0123456789ull;
    expect(SYS3(0, (uint64_t)fd, u, 1024) == -VIBEOS_EAGAIN && drm_req(fd, LINUX_DRM_IOCTL_MODE_PAGE_FLIP, &flip) == 0 &&
               drm_shows(0x220000u), "drm: a flip shows the second");
    expect(drm_req(fd, LINUX_DRM_IOCTL_MODE_PAGE_FLIP, &flip) == -VIBEOS_EBUSY &&
               SYS3(0, (uint64_t)fd, u, 1024) == -VIBEOS_EAGAIN, "drm: not again within a frame, which is not over");
    {
        int32_t *pf = (int32_t *)kf_uptr(u);

        pf[0] = (int32_t)fd;
        pf[1] = 1;
        at = ks_ticks();
        expect(SYS3(7, u, 1, 1000) == 1 && pf[1] >> 16 == 1 && ks_ticks() - at <= 3u,
               "drm: poll waits for the end of the frame, and no longer");
    }
    expect(SYS3(0, (uint64_t)fd, u, 31) == 0 && SYS3(0, (uint64_t)fd, u, 1024) == 32 &&
               (memcpy(&ev, kf_uptr(u), 32), ev.type == 2 && ev.length == 32 && ev.user_data == flip.user_data) &&
               ev.crtc_id == crtc.crtc_id, "drm: and the flip's event says whose it was");

    /* A store shows when the program says where it drew. */
    fb2 = 0xFFFFFFu;
    expect(kf_poke(va1 + 5u * p1 + 10u * 4u, &fb2, 4) == 0 && kf_poke(va1 + 5u * p1 + 12u * 4u, &fb2, 4) == 0,
           "drm: two pixels");
    flip.fb_id = fb1;
    flip.flags = 0;
    expect(drm_req(fd, LINUX_DRM_IOCTL_MODE_PAGE_FLIP, &flip) == 0 && g_kf_screen[5][10] == 0xFFFFFFu, "drm: back");
    fb2 = 0x123456u;
    (void)kf_poke(va1 + 5u * p1 + 10u * 4u, &fb2, 4);
    (void)kf_poke(va1 + 5u * p1 + 12u * 4u, &fb2, 4);
    dirty.fb_id = fb1;
    dirty.num_clips = 1;
    dirty.clips_ptr = u;
    memcpy(kf_uptr(u), &clip, sizeof(clip));
    expect(g_kf_screen[5][10] == 0xFFFFFFu && drm_req(fd, LINUX_DRM_IOCTL_MODE_DIRTYFB, &dirty) == 0 &&
               g_kf_screen[5][10] == 0x123456u && g_kf_screen[5][12] == 0xFFFFFFu,
           "drm: DIRTYFB copies the rectangle and no more");

    /* A framebuffer that would reach past its buffer; a buffer too large; one that is not ours. */
    {
        linux_drm_fb_cmd_t f = {.width = w, .height = h * 4u, .bpp = 32, .depth = 24, .pitch = p1, .handle = h1};
        linux_drm_map_dumb_t m = {.handle = h1};

        expect(drm_req(fd, LINUX_DRM_IOCTL_MODE_ADDFB, &f) == -VIBEOS_EINVAL, "drm: a framebuffer stays in its buffer");
        expect(drm_req(fd, LINUX_DRM_IOCTL_MODE_CREATE_DUMB, &big) == -VIBEOS_EINVAL, "drm: a buffer has a largest size");
        expect(drm_req(other, LINUX_DRM_IOCTL_MODE_MAP_DUMB, &m) == -VIBEOS_ENOENT &&
                   sys(9, 0, 4096, 3, 1, (uint64_t)other, (uint64_t)h1 << 28, 0) == -VIBEOS_EINVAL,
               "drm: another program's buffer has no name here, nor an offset");
        expect(sys(9, 0, 4096, 3, 1, (uint64_t)fd, ((uint64_t)h1 << 28) + 1048576u, 0) == -VIBEOS_EINVAL,
               "drm: and there is nothing past a buffer's end");
    }

    /* The buffer's handle goes; its framebuffer keeps the memory. Then the program ends. */
    expect(drm_req(fd, LINUX_DRM_IOCTL_MODE_DESTROY_DUMB, &h1) == 0 &&
               drm_req(fd, LINUX_DRM_IOCTL_MODE_DESTROY_DUMB, &h1) == -VIBEOS_EINVAL &&
               drm_req(fd, LINUX_DRM_IOCTL_MODE_DIRTYFB, &dirty) == 0 && g_kf_lent == 1, "drm: a handle closes once");
    expect(vibeos_drm_pages() != 0u && SYS1(3, (uint64_t)fd) == 0 && g_kf_lent == 0 && vibeos_drm_pages() == 0u,
           "drm: the last close gives the console its screen and every buffer back");
    expect(kf_peek(va1, &px, 4) == 0 && px == 0x110000u, "drm: and a mapping outlives it");
    expect(drm_req(other, LINUX_DRM_IOCTL_SET_MASTER, &none) == 0 &&
               drm_req(other, LINUX_DRM_IOCTL_DROP_MASTER, &none) == 0 &&
               drm_req(other, LINUX_DRM_IOCTL_DROP_MASTER, &none) == -VIBEOS_EINVAL, "drm: the next may be the master");
    (void)SYS1(3, (uint64_t)other);
}

static void t_procdev(void) {
    static const uint8_t seed[32] = {9, 8, 7};
    char text[4096], want[64];
    uint64_t b, b2, st;
    linux_stat_t sb, sb2;
    vibeos_image_t *img;
    long fd, n, fields = 0;
    int slot, other;

    slot = fresh(170);
    other = kf_spawn(171, 171);
    kf_set_current(slot);
    img = ks_image(slot);
    if (!img) {
        expect(0, "procdev: the process has an image");   /* as every other caller asks */
        return;
    }
    memcpy(img->exe_path, "/bin/prog", 10);
    memcpy(img->cmdline, "prog\0-x\0", 8);
    img->cmdline_len = 8;
    (void)SYS2(157, 15 /* PR_SET_NAME */, ustr("prog"));
    b = kf_ualloc(64);
    b2 = kf_ualloc(64);
    st = kf_ualloc(144);

    /* The asking process, by the link that names it. */
    expect(link_of("/proc/self", text) == 3 && strcmp(text, "170") == 0,
           "/proc/self is a link to the asking process's directory");
    expect(link_of("/proc/self/exe", text) == 9 && strcmp(text, "/bin/prog") == 0,
           "/proc/self/exe is the program, read through the links like any other path");
    n = read_whole("/proc/self/cmdline", text, sizeof(text));
    expect(n == 8 && memcmp(text, "prog\0-x\0", 8) == 0, "cmdline is the arguments, each ended by a NUL");
    n = read_whole("/proc/170/stat", text, sizeof(text));
    for (fields = 0; n > 0 && text[0]; ) {
        const char *s;
        fields = 1;
        for (s = strchr(text, ')'); s && *s; s++) {
            fields += *s == ' ';
        }
        break;
    }
    expect(n > 0 && strncmp(text, "170 (prog) R ", 13) == 0 && fields == 51 && text[n - 1] == '\n',
           "stat is Linux's line: pid, (comm), state, and fifty more fields");
    n = read_whole("/proc/self/status", text, sizeof(text));
    expect(n > 0 && strstr(text, "Name:\tprog\n") && strstr(text, "Pid:\t170\n") &&
           strstr(text, "Uid:\t0\t0\t0\t0\n") && strstr(text, "State:\tR (running)\n") &&
           strstr(text, "SigBlk:\t0000000000000000\n"),
           "status names the process, its ids and its state as Linux lays them out");
    expect(read_whole("/proc/171/stat", text, sizeof(text)) > 0 && strncmp(text, "171 (", 5) == 0,
           "another process has a directory of its own");
    expect(read_whole("/proc/172/stat", text, sizeof(text)) == -VIBEOS_ENOENT &&
           read_whole("/proc/170/nothing", text, sizeof(text)) == -VIBEOS_ENOENT,
           "a pid that is nobody, and a name a process does not have, are ENOENT");
    expect(dir_type("/proc", "170") == 4 && dir_type("/proc", "171") == 4 && dir_type("/proc", "self") == 10 &&
           dir_type("/proc", "cpuinfo") == 8,
           "/proc lists every process as a directory, self as a link, and its files");
    expect(sys(262, (uint64_t)(uint32_t)-100, ustr("/proc/170"), st, 0, 0, 0, 0) == 0 &&
           (memcpy(&sb, kf_uptr(st), sizeof(sb)), (sb.st_mode & VIBEOS_S_IFMT) == VIBEOS_S_IFDIR),
           "a process's directory is a directory");

    /* Threads (L2 step 7). The main thread waits; another reads, as LTP's
     * futex_wait03 does to see its main thread asleep - and the process is
     * the leader's state, not "running because somebody is". */
    {
        int th = kf_spawn(175, 170);

        ks_id(th)->tgid = 170;
        ks_id(th)->is_thread = 1;
        ks_id(th)->ppid = ks_id(slot)->ppid;
        ks_id(slot)->sleeping = 1;
        kf_set_current(th);
        expect(read_whole("/proc/170/stat", text, sizeof(text)) > 0 && strncmp(text, "170 (prog) S ", 13) == 0,
               "a process whose leader waits is S, while another of its threads runs");
        /* A waiter with a signal it will take has been woken, and Linux says R
         * until it sleeps again: LTP's shmctl01 signals children in pause() and
         * waits for each to show S before it counts (docs/abi/ L7). A blocked
         * signal wakes nobody. */
        ks_id(slot)->sig_pending |= 1ull << VIBEOS_SIGUSR1;
        expect(read_whole("/proc/170/stat", text, sizeof(text)) > 0 && strncmp(text, "170 (prog) R ", 13) == 0,
               "a waiter with a signal pending that it will take is R");
        ks_id(slot)->sig_blocked |= 1ull << VIBEOS_SIGUSR1;
        expect(read_whole("/proc/170/stat", text, sizeof(text)) > 0 && strncmp(text, "170 (prog) S ", 13) == 0,
               "and with that signal blocked it is still S");
        ks_id(slot)->sig_pending = ks_id(slot)->sig_blocked = 0;
        /* BLOCKED is S before the block point marks it sleeping (M-118):
         * wait4 blocks itself first, and a shell that had just forked `ps`
         * was read as R in between. */
        {
            vibeos_task_state_t was = vibeos_task_state((uint32_t)slot);

            ks_id(slot)->sleeping = 0;
            (void)ks_set_state(slot, VIBEOS_TASK_BLOCKED, __func__);
            expect(read_whole("/proc/170/stat", text, sizeof(text)) > 0 && strncmp(text, "170 (prog) S ", 13) == 0,
                   "a task blocked in a wait is S before its block point marks it sleeping");
            (void)ks_set_state(slot, was, __func__);
            ks_id(slot)->sleeping = 1;
        }
        /* Which call a waiter is in, for the thread nobody woke (fcmd's F7
         * job, 2026-11-30): Linux's line, number first, and "running" for a
         * thread in none. */
        ks_id(slot)->sys_nr = 202;
        ks_id(slot)->sys_args[0] = 0x1234;
        expect(read_whole("/proc/170/task/170/syscall", text, sizeof(text)) > 0 &&
                   strncmp(text, "202 0x1234 0x", 13) == 0,
               "/proc/<tid>/syscall names the call a waiting thread is in");
        expect(read_whole("/proc/170/task/175/syscall", text, sizeof(text)) > 0 &&
                   strcmp(text, "running\n") == 0,
               "and says running for a thread in none");
        /* And what its futexes did (M-162): a wake is a K line on its word. */
        {
            uint64_t word = kf_ualloc(8);
            char want_w[40];

            *(uint32_t *)kf_uptr(word) = 0;
            (void)sys(202, word, 1 | 128 /* FUTEX_WAKE_PRIVATE */, 1, 0, 0, 0, 0);
            snprintf(want_w, sizeof(want_w), " K 0x%llx 0x0", (unsigned long long)word);
            expect(read_whole("/proc/170/futexlog", text, sizeof(text)) > 0 && strstr(text, want_w) != 0,
                   "/proc/<pid>/futexlog shows a wake on its word, and whom it woke");
        }
        expect(read_whole("/proc/170/task/175/stat", text, sizeof(text)) > 0 && strncmp(text, "175 (", 5) == 0 &&
               strstr(text, ") R ") && read_whole("/proc/170/task/170/stat", text, sizeof(text)) > 0 &&
               strncmp(text, "170 (prog) S ", 13) == 0,
               "task/<tid>/stat is each thread's own: its id and its state");
        expect(read_whole("/proc/self/task/175/status", text, sizeof(text)) > 0 && strstr(text, "Pid:\t175\n") &&
               strstr(text, "Tgid:\t170\n"), "a thread's status names it and its process");
        expect(dir_type("/proc/170/task", "170") == 4 && dir_type("/proc/170/task", "175") == 4 &&
               dir_type("/proc/170", "task") == 4,
               "task lists the process's threads, each a directory");
        expect(read_whole("/proc/175/stat", text, sizeof(text)) > 0 && strncmp(text, "175 (", 5) == 0 &&
               dir_type("/proc", "175") == -1,
               "/proc/<tid> exists for a thread, and is not listed");
        expect(read_whole("/proc/171/task/175/stat", text, sizeof(text)) == -VIBEOS_ENOENT &&
               read_whole("/proc/170/task/171/stat", text, sizeof(text)) == -VIBEOS_ENOENT,
               "a thread is under its own process's task/ and nobody else's");
        expect(link_of("/proc/170/task/175/exe", text) == 9 && strcmp(text, "/bin/prog") == 0,
               "and its program is its process's");
        ks_id(slot)->sleeping = 0;
        kf_set_current(slot);
    }

    /* A process's directory is a pidfd to pidfd_send_signal, as on Linux. */
    fd = SYS2(2, ustr("/proc/171"), 0x10000 /* O_DIRECTORY */);
    expect(fd >= 0 && SYS4(424, (uint64_t)fd, 10, 0, 0) == 0 &&
           (ks_id(other)->sig_pending & (1ull << 10)) != 0,
           "pidfd_send_signal takes an open /proc/<pid> for the process");
    (void)SYS1(3, (uint64_t)fd);
    fd = SYS2(2, ustr("/proc/171/stat"), 0);
    expect(fd >= 0 && SYS4(424, (uint64_t)fd, 10, 0, 0) == -VIBEOS_EBADF, "and a file under it for nothing");
    (void)SYS1(3, (uint64_t)fd);

    /* Its descriptors, as links to what each was opened as. */
    fd = SYS3(2, ustr("/tmp/pf"), 0x42 /* O_CREAT|O_RDWR */, 0644);
    snprintf(want, sizeof(want), "/proc/self/fd/%ld", fd);
    expect(fd >= 0 && link_of(want, text) == 7 && strcmp(text, "/tmp/pf") == 0,
           "/proc/self/fd/N is a link to the file descriptor N was opened on");
    snprintf(want, sizeof(want), "%ld", fd);
    expect(dir_type("/proc/self/fd", want) == 10, "and fd lists it");
    expect(dir_type("/proc/self/fdinfo", want) == 8, "and fdinfo lists a file for it");
    expect(SYS3(8 /* lseek */, (uint64_t)fd, 5, 0) == 5 && SYS3(72, (uint64_t)fd, 2 /* F_SETFD */, 1) == 0,
           "a position and FD_CLOEXEC to see there");
    snprintf(want, sizeof(want), "/proc/self/fdinfo/%ld", fd);
    expect(read_whole(want, text, sizeof(text)) > 0 && strcmp(text, "pos:\t5\nflags:\t02000002\n") == 0,
           "/proc/self/fdinfo/N: the position and the flags, in octal");
    {
        long pidfd = SYS2(434 /* pidfd_open */, 171, 0);

        snprintf(want, sizeof(want), "/proc/self/fdinfo/%ld", pidfd);
        expect(pidfd >= 0 && read_whole(want, text, sizeof(text)) > 0 && strstr(text, "\nPid:\t171\nNSpid:\t171\n"),
               "a pidfd's names its process");
        (void)SYS1(3, (uint64_t)pidfd);
    }
    (void)SYS1(3, (uint64_t)fd);
    snprintf(want, sizeof(want), "/proc/self/fd/%ld", fd);
    expect(link_of(want, text) == -VIBEOS_ENOENT, "a descriptor closed is gone from fd");

    /* The machine's files. */
    n = read_whole("/proc/mounts", text, sizeof(text));
    expect(n > 0 && strstr(text, "tmpfs /tmp tmpfs rw 0 0\n") && strstr(text, "proc /proc proc rw 0 0\n") &&
           strstr(text, "devtmpfs /dev devtmpfs ro 0 0\n"),
           "/proc/mounts (a link to self/mounts) lists every mount as Linux does");
    n = read_whole("/proc/cpuinfo", text, sizeof(text));
    expect(n > 0 && strstr(text, "processor\t: 0\n") && strstr(text, "vendor_id\t: FakeIntel\n") &&
           strstr(text, "flags\t\t: fpu tsc lm\n") && strstr(text, "model name\t: Fake CPU\n"),
           "/proc/cpuinfo describes the processor in Linux's layout");
    {
        /* The machine's time, split as the ticks were, and Linux's columns. */
        unsigned long long was[10], now[10], sw = 0, made = 0, run = 0;
        const char *fmt = "cpu  %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu\ncpu0 ";

        kf_cpu(1, 1);   /* the first of a run clears the accounts */
        n = read_whole("/proc/stat", text, sizeof(text));
        expect(n > 0 && sscanf(text, fmt, &was[0], &was[1], &was[2], &was[3], &was[4], &was[5], &was[6], &was[7], &was[8], &was[9]) == 10,
               "/proc/stat gives the ten columns, then a line a core");
        kf_cpu(4, 1);
        kf_cpu(2, 0);
        vibeos_task_stats()->forks += 3;
        n = read_whole("/proc/stat", text, sizeof(text));
        expect(n > 0 && sscanf(text, fmt, &now[0], &now[1], &now[2], &now[3], &now[4], &now[5], &now[6], &now[7], &now[8], &now[9]) == 10 &&
                   now[0] - was[0] == 4 && now[2] - was[2] == 2 && now[3] == was[3],
               "a program's time and the kernel's are apart in it");
        expect(strstr(text, "\nprocesses ") && sscanf(strstr(text, "\nctxt "), "\nctxt %llu", &sw) == 1 &&
                   sscanf(strstr(text, "\nprocesses "), "\nprocesses %llu", &made) == 1 &&
                   made == vibeos_task_stats()->forks + vibeos_task_stats()->threads &&
                   sscanf(strstr(text, "\nprocs_running "), "\nprocs_running %llu", &run) == 1 && run >= 1,
               "with the switches, the processes made and those running");
        vibeos_task_stats()->forks -= 3;
        {
            uint32_t s;

            for (s = 0; s < 12u; s++) {
                vibeos_account_load_sample(2);
            }
            n = read_whole("/proc/loadavg", text, sizeof(text));
            expect(n > 0 && strncmp(text, "1.27 0.37 0.13 ", 15) == 0, "/proc/loadavg says the averages in hundredths");
        }
    }
    {
        static char big[4096];
        const char *at;
        unsigned long long v[3];

        n = read_whole("/proc/giano/counters", big, sizeof(big));
        at = n > 0 ? strstr(big, "shootdown_4_n ") : 0;
        expect(at && sscanf(at, "shootdown_4_n %llu\nshootdown_4_ns %llu\nshootdown_4_max_ns %llu\n", &v[0], &v[1], &v[2]) == 3,
               "/proc/giano/counters gives a time as three numbers");
        vibeos_lat_shootdown(9, 70);
        vibeos_lat_shootdown(4, 50);
        n = read_whole("/proc/giano/counters", big, sizeof(big));
        at = n > 0 ? strstr(big, "shootdown_4_n ") : 0;
        if (at) {
            unsigned long long w[3];

            expect(sscanf(at, "shootdown_4_n %llu\nshootdown_4_ns %llu\nshootdown_4_max_ns %llu\n", &w[0], &w[1], &w[2]) == 3 &&
                       w[0] == v[0] + 2 && w[1] == v[1] + 120 && w[2] == (v[2] > 70 ? v[2] : 70),
                   "how many, how long together and the longest");
        }
        expect(n > 0 && strstr(big, "\nblock_hits ") && strstr(big, "\npage_misses "),
               "and the caches' hits and misses");
    }
    n = read_whole("/proc/cmdline", text, sizeof(text));
    expect(n == 13 && memcmp(text, "giano.slot=b\n", 13) == 0, "/proc/cmdline names the slot");
    n = read_whole("/proc/version", text, sizeof(text));
    expect(n > 0 && strncmp(text, "Linux version 6.1.0-giano ", 26) == 0, "/proc/version agrees with uname");

    /* /dev. */
    fd = SYS2(2, ustr("/dev/null"), 2 /* O_RDWR */);
    expect(fd >= 0 && SYS3(0, (uint64_t)fd, b, 64) == 0 && SYS3(1, (uint64_t)fd, b, 10) == 10,
           "/dev/null reads nothing and takes everything");
    expect(SYS2(5, (uint64_t)fd, st) == 0 && (memcpy(&sb, kf_uptr(st), sizeof(sb)), 1) &&
           sb.st_mode == (VIBEOS_S_IFCHR | 0666u) && sb.st_rdev == 0x103u &&
           sys(262, (uint64_t)(uint32_t)-100, ustr("/dev/null"), st, 0, 0, 0, 0) == 0 &&
           (memcpy(&sb2, kf_uptr(st), sizeof(sb2)), sb2.st_ino == sb.st_ino && sb2.st_dev == sb.st_dev),
           "it is character device 1:3, and fstat of it is stat of its name");
    expect(SYS3(16, (uint64_t)fd, 0x80045200u /* RNDGETENTCNT */, b) == -VIBEOS_ENOTTY,
           "it has no entropy to report");
    (void)SYS1(3, (uint64_t)fd);
    /* The pool's entropy, by the random devices' ioctl and by /proc, the same
     * number - LTP's ioctl07 compares the two (L2 step 7). */
    fd = SYS2(2, ustr("/dev/urandom"), 0);
    {
        int32_t cnt = -1;

        expect(fd >= 0 && SYS3(16, (uint64_t)fd, 0x80045200u, b) == 0 &&
               (memcpy(&cnt, kf_uptr(b), sizeof(cnt)), cnt >= 0 && cnt <= 256) &&
               read_whole("/proc/sys/kernel/random/entropy_avail", text, sizeof(text)) > 0 &&
               strtol(text, 0, 10) == cnt,
               "RNDGETENTCNT on /dev/urandom is what /proc/sys/kernel/random/entropy_avail says");
    }
    (void)SYS1(3, (uint64_t)fd);
    fd = SYS2(2, ustr("/dev/zero"), 0);
    memset(kf_uptr(b), 0xAA, 16);
    expect(fd >= 0 && SYS3(0, (uint64_t)fd, b, 16) == 16 && memcmp(kf_uptr(b), "\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0", 16) == 0,
           "/dev/zero reads zeros");
    (void)SYS1(3, (uint64_t)fd);
    fd = SYS2(2, ustr("/dev/full"), 1 /* O_WRONLY */);
    expect(fd >= 0 && SYS3(1, (uint64_t)fd, b, 4) == -VIBEOS_ENOSPC, "/dev/full is always full");
    (void)SYS1(3, (uint64_t)fd);
    fd = SYS2(2, ustr("/dev/urandom"), 0);
    expect(fd >= 0 && SYS3(0, (uint64_t)fd, b, 32) == 32 && SYS3(0, (uint64_t)fd, b2, 32) == 32 &&
           memcmp(kf_uptr(b), kf_uptr(b2), 32) != 0, "/dev/urandom gives different bytes each read");
    (void)SYS1(3, (uint64_t)fd);
    expect(SYS2(2, ustr("/dev/nothing"), 0) == -VIBEOS_ENOENT, "a device /dev does not have is ENOENT");
    expect(dir_type("/dev", "null") == 2 && dir_type("/dev", "fd") == 10, "/dev lists its devices and links");
    expect(link_of("/dev/fd", text) == 13 && strcmp(text, "/proc/self/fd") == 0, "/dev/fd is /proc/self/fd");
    expect(SYS2(2, ustr("/dev/tty"), 2) == -VIBEOS_ENXIO, "/dev/tty with no controlling terminal is ENXIO");
    vibeos_tty_set_session(ks_id(ks_current())->sid);
    fd = SYS2(2, ustr("/dev/tty"), 2);
    expect(fd >= 0 && SYS2(5, (uint64_t)fd, st) == 0 && (memcpy(&sb, kf_uptr(st), sizeof(sb)), 1) &&
           sb.st_rdev == 0x500u && SYS3(16, (uint64_t)fd, 0x5401 /* TCGETS */, kf_ualloc(64)) == 0,
           "/dev/tty is the terminal: the console, which answers as one");
    (void)SYS1(3, (uint64_t)fd);

    /* Whole disks (F3 step 4): the fake's vda is busy, as a boot disk is, and
     * vdb is free. A program sees bytes; the disk moves sectors. */
    {
        uint8_t *disk = kf_disk(1u);
        uint32_t flushes = kf_disk_flushes(1u);
        uint64_t size = 0;
        int32_t ssz = 0;

        memset(disk, 0x11, KF_DISK_SECTORS * 512u);
        expect(SYS2(4, ustr("/dev/vdb"), st) == 0 && (memcpy(&sb, kf_uptr(st), sizeof(sb)), 1) &&
               sb.st_mode == (VIBEOS_S_IFBLK | 0660u) && sb.st_rdev == ((254u << 8) | 16u) &&
               sb.st_gid == 6u && dir_type("/dev", "vdb") == 6,
               "/dev/vdb is block device 254:16, root's and group disk's, and /dev lists it");
        fd = SYS2(2, ustr("/dev/vdb"), 2 /* O_RDWR */);
        memcpy(kf_uptr(b), "HELLO", 5);
        expect(fd >= 0 && SYS4(18, (uint64_t)fd, b, 5, 510) == 5 &&
               memcmp(disk + 510, "HELLO", 5) == 0 && disk[509] == 0x11 && disk[515] == 0x11,
               "a write across a sector boundary lands on its bytes and leaves its neighbours");
        memset(kf_uptr(b2), 0, 16);
        expect(SYS4(17, (uint64_t)fd, b2, 7, 509) == 7 && memcmp(kf_uptr(b2), "\x11HELLO\x11", 7) == 0,
               "and reads back across it");
        expect(SYS3(8, (uint64_t)fd, 0, 2 /* SEEK_END */) == (long)(KF_DISK_SECTORS * 512u),
               "SEEK_END is the disk's size");
        expect(SYS3(0, (uint64_t)fd, b, 16) == 0 && SYS3(1, (uint64_t)fd, b, 16) == -VIBEOS_ENOSPC &&
               SYS4(18, (uint64_t)fd, b, 16, KF_DISK_SECTORS * 512u - 4u) == 4,
               "at the end a read is empty, a write is ENOSPC, and one across it is short");
        expect(SYS3(16, (uint64_t)fd, VIBEOS_IOCTL_BLKGETSIZE64, b) == 0 &&
               (memcpy(&size, kf_uptr(b), sizeof(size)), size == KF_DISK_SECTORS * 512u) &&
               SYS3(16, (uint64_t)fd, VIBEOS_IOCTL_BLKSSZGET, b) == 0 &&
               (memcpy(&ssz, kf_uptr(b), sizeof(ssz)), ssz == 512),
               "BLKGETSIZE64 and BLKSSZGET say what e2fsprogs asks");
        expect(SYS1(74, (uint64_t)fd) == 0 && kf_disk_flushes(1u) == flushes + 1u,
               "fsync of a disk asks the device to make its writes durable");
        (void)SYS1(3, (uint64_t)fd);
        expect(SYS2(2, ustr("/dev/vda"), 2) == -VIBEOS_EBUSY,
               "a disk the kernel is using refuses a writer");
        /* And one that the kernel takes into use after a writer opened it
         * refuses the writes that writer goes on making (M-298). */
        {
            long wfd = SYS2(2, ustr("/dev/vdb"), 2);

            kf_disk_set_busy(1);
            expect(wfd >= 0 && SYS4(18, (uint64_t)wfd, b, 1, 0) == -VIBEOS_EBUSY,
                   "a disk taken into use after the open refuses the writer's next write (M-298)");
            kf_disk_set_busy(0);
            if (wfd >= 0) {
                (void)SYS1(3, (uint64_t)wfd);
            }
        }
        fd = SYS2(2, ustr("/dev/vda"), 0);
        expect(fd >= 0, "and takes a reader");
        {
            /* F3 step 5's power cut: armed through the disk, by root only. */
            uint32_t cut_after = 33u, seen = 0;
            int me_slot = ks_current();

            memcpy(kf_uptr(b), &cut_after, sizeof(cut_after));
            expect(SYS3(16, (uint64_t)fd, VIBEOS_BLKCUT, b) == 0 &&
                   (memcpy(&seen, kf_uptr(b), sizeof(seen)), seen == 7u) && kf_disk_cut_armed(0u) == 33u,
                   "BLKCUT arms the cut on its own disk and says what the last arming counted");
            ks_ps(me_slot)->cred.euid = 1000u;
            cut_after = 5u;
            memcpy(kf_uptr(b), &cut_after, sizeof(cut_after));
            expect(SYS3(16, (uint64_t)fd, VIBEOS_BLKCUT, b) == -VIBEOS_EPERM &&
                   kf_disk_cut_armed(0u) == 33u, "and only root may cut the power");
            ks_ps(me_slot)->cred.euid = 0u;
        }
        expect(SYS3(1, (uint64_t)fd, b, 16) == -VIBEOS_EBADF && SYS4(18, (uint64_t)fd, b, 16, 0) == -VIBEOS_EBADF,
               "a disk opened for reading refuses write and pwrite (#222)");
        (void)SYS1(3, (uint64_t)fd);
        expect(SYS2(2, ustr("/dev/vdc"), 0) == -VIBEOS_ENOENT, "a disk there is not is ENOENT");
    }

    /* Partitions (hierarchy F4 step 2): vdb's GPT, written by the kernel's own
     * writer, read on the next question - /dev lists vdb1 and vdb2, and each
     * is its range of the disk and nothing beyond it. */
    {
        static uint8_t slot_data[8][512];
        static vibeos_block_slot_t slots[8];
        vibeos_blockdev_t dev;
        vibeos_blockcache_t bc;
        vibeos_parttable_t t;
        vibeos_parttab_guard_t guard;
        const uint8_t guid[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
        uint8_t *disk = kf_disk(1u);
        uint32_t sum = 0, k;

        memset(disk, 0x22, KF_DISK_SECTORS * 512u);
        memset(&dev, 0, sizeof(dev));
        dev.read = kf_disk_read_cb;
        dev.write = kf_disk_write_cb;
        dev.sectors = KF_DISK_SECTORS;
        for (k = 0; k < 8u; k++) {
            slots[k].data = slot_data[k];
        }
        memset(&t, 0, sizeof(t));
        memset(&guard, 0, sizeof(guard));
        t.count = 2;
        t.entry[0].first_lba = 40;
        t.entry[0].sector_count = 20;
        t.entry[1].first_lba = 70;
        t.entry[1].sector_count = 30;
        expect(vibeos_blockcache_init(&bc, &dev, slots, 8u) == 0 &&
               vibeos_parttab_checksum(&bc, KF_DISK_SECTORS, &sum) == 0 &&
               vibeos_parttab_write_gpt(&bc, KF_DISK_SECTORS, &t, &guard, guid, sum) == VIBEOS_PARTTAB_OK &&
               vibeos_blockcache_flush(&bc) == 0, "a GPT with two partitions goes onto vdb");
        /* Written by the kernel's writer, not through /dev/vdb: the table /dev
         * keeps is forgotten by whoever writes this way (M-294). */
        vibeos_blkdev_forget_tables();
        expect(SYS2(4, ustr("/dev/vdb2"), st) == 0 && (memcpy(&sb, kf_uptr(st), sizeof(sb)), 1) &&
               sb.st_rdev == ((254u << 8) | 18u) && dir_type("/dev", "vdb1") == 6 &&
               dir_type("/dev", "vdb2") == 6 && SYS2(4, ustr("/dev/vdb3"), st) == -VIBEOS_ENOENT,
               "/dev lists vdb1 and vdb2, numbered after their disk, and no vdb3");
        /* M-297: the second entry's unique GUID is the disk's with its first
         * byte xor 2 (parttab.c), so 03 02 03 04 05 06 ... 10, which reads
         * as 04030203-0605-0807-090a-0b0c0d0e0f10 - the first three fields
         * little-endian, as the specification stores them. */
        {
            long ln = SYS3(89, ustr("/dev/disk/by-partuuid/04030203-0605-0807-090a-0b0c0d0e0f10"), b, 64);

            expect(ln == 10 && memcmp(kf_uptr(b), "../../vdb2", 10) == 0 &&
                   dir_type("/dev/disk/by-partuuid", "04030203-0605-0807-090a-0b0c0d0e0f10") == 10 &&
                   dir_type("/dev/disk", "by-partuuid") == 4 && dir_type("/dev", "disk") == 4,
                   "/dev/disk/by-partuuid names a GPT partition by its unique GUID, a link to ../../vdb2 (M-297)");
            {
                uint32_t dk = 9u, dk2 = 9u;
                uint64_t whole = 9u, part = 0u;

                expect(vibeos_blkdev_find("vdb", &dk, &whole) == 0 && dk == 1u && whole == 0u &&
                       vibeos_blkdev_find("vdb2", &dk2, &part) == 0 && dk2 == 1u && part == 70u &&
                       vibeos_blkdev_find("vdb9", &dk, &whole) == -1 && vibeos_blkdev_find("vd", &dk, &whole) == -1 &&
                       vibeos_blkdev_find("vdb22", &dk, &whole) == -1,
                       "a device's path is its disk and first sector, and a name no device has is none (M-261)");
            }
            expect(SYS3(89, ustr("/dev/disk/by-partuuid/04030203-0605-0807-090a-0b0c0d0e0f11"), b, 64) == -VIBEOS_ENOENT,
                   "a PARTUUID nobody has is ENOENT (M-297)");
        }
        /* A disk in use, one of whose partitions is nobody's: the system an
         * update replaces (hierarchy F4 step 6). */
        {
            long spare, reader;

            kf_disk_range_reset();
            kf_disk_set_busy(1);
            memcpy(kf_uptr(b), "SPARE", 5);
            reader = SYS2(2, ustr("/dev/vdb2"), 0);
            expect(reader >= 0 && ks_disk_range_busy(1u, 70u, 30u) == 1, "a reader does not take a partition from the kernel");
            (void)SYS1(3, (uint64_t)reader);
            spare = SYS2(2, ustr("/dev/vdb2"), 2);
            expect(spare >= 0 && SYS4(18, (uint64_t)spare, b, 5, 0) == 5 && memcmp(disk + 70 * 512, "SPARE", 5) == 0,
                   "on a disk in use, a partition nobody mounted takes a writer");
            expect(SYS2(2, ustr("/dev/vdb1"), 2) == -VIBEOS_EBUSY && SYS2(2, ustr("/dev/vdb"), 2) == -VIBEOS_EBUSY,
                   "and the one in use does not, nor the whole disk");
            kf_disk_range_reset();
            expect(SYS4(18, (uint64_t)spare, b, 5, 0) == -VIBEOS_EBUSY,
                   "a partition the kernel takes into use refuses the writer it had");
            (void)SYS1(3, (uint64_t)spare);
            kf_disk_set_busy(0);
        }
        fd = SYS2(2, ustr("/dev/vdb2"), 2 /* O_RDWR */);
        memcpy(kf_uptr(b), "PART2", 5);
        expect(fd >= 0 && SYS3(8, (uint64_t)fd, 0, 2 /* SEEK_END */) == 30 * 512 &&
               SYS4(18, (uint64_t)fd, b, 5, 0) == 5 && memcmp(disk + 70 * 512, "PART2", 5) == 0,
               "vdb2 is thirty sectors, and its byte 0 is the disk's sector 70");
        expect(SYS4(18, (uint64_t)fd, b, 16, 30 * 512 - 4) == 4 && disk[100 * 512] == 0x22 &&
               SYS4(18, (uint64_t)fd, b, 1, 30 * 512) == -VIBEOS_ENOSPC,
               "a write at its end is short, and nothing lands past it");
        (void)SYS1(3, (uint64_t)fd);
        /* Kept, the table is not read again for every name looked up
         * (M-294): two lookups of a name that is not there read nothing. */
        {
            extern uint32_t vibeos_blkdev_table_reads;
            uint32_t before;

            (void)SYS2(4, ustr("/dev/vdb9"), st);
            before = vibeos_blkdev_table_reads;
            expect(SYS2(4, ustr("/dev/vdb9"), st) == -VIBEOS_ENOENT &&
                   SYS2(4, ustr("/dev/nothing"), st) == -VIBEOS_ENOENT &&
                   vibeos_blkdev_table_reads == before,
                   "a /dev lookup reads no partition table it has already read (M-294)");
        }
        /* The disk changed under the kernel from here on, as no program can
         * change it - so the tables are forgotten by hand after each. */
        disk[2 * 512 + 40] ^= 1u;   /* the first entry's start, in the primary array */
        vibeos_blkdev_forget_tables();
        /* The backup at the disk's end still checks, and is read instead
         * (M-296): a torn primary used to read as no partitions at all. */
        expect(SYS2(4, ustr("/dev/vdb1"), st) == 0,
               "a primary entry array that fails its CRC falls back to the backup GPT (M-296)");
        /* The backup array torn as well - the sector before its header, the
         * disk's last 33 - and neither copy checks. */
        disk[(KF_DISK_SECTORS - 33u) * 512u + 40u] ^= 1u;
        vibeos_blkdev_forget_tables();
        expect(SYS2(4, ustr("/dev/vdb1"), st) == -VIBEOS_ENOENT,
               "an entry array that fails its CRC in both copies names no partition");
        memset(disk, 0x22, 2 * 512);
        vibeos_blkdev_forget_tables();
        expect(SYS2(4, ustr("/dev/vdb1"), st) == -VIBEOS_ENOENT,
               "a table that is gone takes its partitions with it");

        /* M-297: an MBR with slots 1 and 3 used and an extended entry in
         * slot 2. Linux names them by slot - vdb1 and vdb3 - and gives the
         * extended container no device to write through. */
        memset(disk, 0, 512);
        disk[446 + 0 * 16 + 4] = 0x83;
        disk[446 + 0 * 16 + 8] = 10;
        disk[446 + 0 * 16 + 12] = 10;
        disk[446 + 1 * 16 + 4] = 0x05;
        disk[446 + 1 * 16 + 8] = 40;
        disk[446 + 1 * 16 + 12] = 10;
        disk[446 + 2 * 16 + 4] = 0x83;
        disk[446 + 2 * 16 + 8] = 70;
        disk[446 + 2 * 16 + 12] = 20;
        disk[510] = 0x55;
        disk[511] = 0xAA;
        disk[440] = 0xcd;   /* the disk signature, 1234abcd */
        disk[441] = 0xab;
        disk[442] = 0x34;
        disk[443] = 0x12;
        /* Asked the way a partitioning tool asks after writing a table
         * (M-298): BLKRRPART on the disk, and the kept table is read again. */
        {
            long rfd = SYS2(2, ustr("/dev/vdb"), 0 /* O_RDONLY */);

            expect(rfd >= 0 && SYS3(16, (uint64_t)rfd, 0x125Fu, 0) == 0,
                   "BLKRRPART asks for the partition table to be read again (M-298)");
            if (rfd >= 0) {
                (void)SYS1(3, (uint64_t)rfd);
            }
        }
        expect(SYS3(89, ustr("/dev/disk/by-partuuid/1234abcd-03"), b, 64) == 10 &&
               memcmp(kf_uptr(b), "../../vdb3", 10) == 0 &&
               SYS3(89, ustr("/dev/disk/by-partuuid/1234abcd-02"), b, 64) == -VIBEOS_ENOENT,
               "an MBR partition's PARTUUID is the disk signature and its slot; the extended one has none (M-297)");
        expect(SYS2(4, ustr("/dev/vdb3"), st) == 0 && (memcpy(&sb, kf_uptr(st), sizeof(sb)), 1) &&
               sb.st_rdev == ((254u << 8) | 19u) && dir_type("/dev", "vdb3") == 6,
               "an MBR's third slot is vdb3, 254:19, after an extended second (M-297)");
        expect(SYS2(4, ustr("/dev/vdb2"), st) == -VIBEOS_ENOENT && dir_type("/dev", "vdb2") != 6 &&
               dir_type("/dev", "vdb1") == 6,
               "the extended entry is no device, and the first slot is still vdb1");
        fd = SYS2(2, ustr("/dev/vdb3"), 0);
        expect(fd >= 0 && SYS3(8, (uint64_t)fd, 0, 2 /* SEEK_END */) == 20 * 512,
               "and vdb3 is the third slot's twenty sectors, not the extended entry's ten");
        (void)SYS1(3, (uint64_t)fd);
        memset(disk, 0x22, 512);
    }

    /* getrandom and the pool behind it. */
    expect(SYS3(318, b, 32, 0) == 32 && SYS3(318, b2, 32, 0) == 32 && memcmp(kf_uptr(b), kf_uptr(b2), 32) != 0,
           "getrandom fills the buffer, differently each time");
    expect(SYS3(318, b, 32, 8) == -VIBEOS_EINVAL && SYS3(318, b, 32, 6) == -VIBEOS_EINVAL,
           "an unknown flag, and GRND_INSECURE with GRND_RANDOM, are EINVAL");
    vibeos_random_reset();
    expect(SYS3(318, b, 16, 1 /* GRND_NONBLOCK */) == -VIBEOS_EAGAIN && SYS3(318, b, 16, 4 /* GRND_INSECURE */) == 16,
           "before the pool is ready a caller is told EAGAIN, or given what there is if it asked for that");
    fd = SYS2(2, ustr("/dev/random"), 04000 /* O_NONBLOCK */);
    expect(fd >= 0 && SYS3(0, (uint64_t)fd, b, 8) == -VIBEOS_EAGAIN, "and /dev/random waits for it, /dev/urandom does not");
    (void)SYS1(3, (uint64_t)fd);
    {
        kf_outcome_t out = KF_RETURNED;
        (void)sys(318, b, 16, 0, 0, 0, 0, &out);
        expect(out == KF_BLOCKED, "a getrandom that may wait, waits");
    }
    vibeos_random_add(seed, (uint32_t)sizeof(seed), 256u);
    expect(SYS3(318, b, 16, 1) == 16, "and is answered once the pool is ready");

    /* Read seven bytes at a time, a file is the same file. */
    {
        char whole[2048], pieces[2048];
        long total = 0, got;

        n = read_whole("/proc/self/status", whole, sizeof(whole));
        fd = SYS2(2, ustr("/proc/self/status"), 0);
        while (fd >= 0 && total < (long)sizeof(pieces) - 8 && (got = SYS3(0, (uint64_t)fd, b, 7)) > 0) {
            memcpy(pieces + total, kf_uptr(b), (size_t)got);
            total += got;
        }
        (void)SYS1(3, (uint64_t)fd);
        expect(n > 7 && total == n && memcmp(whole, pieces, (size_t)n) == 0,
               "a /proc file read a few bytes at a time is the file read whole");
    }
    {
        /* Another user's process is not looked inside: its maps and where
         * its links point are EACCES, as Linux's ptrace check answers; the
         * caller's own are not (external review, 2026-10-07). */
        vibeos_cred_t saved = ks_ps(slot)->cred;
        vibeos_cred_t *c = &ks_ps(slot)->cred;

        c->uid = c->euid = c->suid = c->fsuid = 1000u;
        c->gid = c->egid = c->sgid = c->fsgid = 1000u;
        fd = SYS2(2, ustr("/proc/171/maps"), 0);
        expect(fd >= 0 && SYS3(0, (uint64_t)fd, b, 64) == -VIBEOS_EACCES &&
               link_of("/proc/171/cwd", text) == -VIBEOS_EACCES &&
               link_of("/proc/171/exe", text) == -VIBEOS_EACCES,
               "another user's maps, cwd and exe are EACCES");
        (void)SYS1(3, (uint64_t)fd);
        expect(link_of("/proc/self/exe", text) == 9 && read_whole("/proc/171/status", text, sizeof(text)) > 0,
               "while its own exe is read, and anyone's status");
        *c = saved;
    }
    /* A process whose address-space lock is held is not waited on by a
     * reader of its /proc entry: the wait ends (M-316). */
    ks_ps(other)->mm->mm_busy = 1u;
    expect(read_whole("/proc/171/stat", text, sizeof(text)) < 0, "a held mm lock ends a /proc reader's wait (M-316)");
    ks_ps(other)->mm->mm_busy = 0u;
    expect(read_whole("/proc/171/stat", text, sizeof(text)) > 0, "and a released one is read again");
    (void)other;
}

/* ---- L4 step 1: poll, ppoll, select and pselect6 on one engine --------------------------- */
static void t_event_loops(void) {
    uint64_t up = kf_ualloc(4 * sizeof(linux_pollfd_t)), fdsu = kf_ualloc(8), sets = kf_ualloc(3 * 128);
    uint64_t tv = kf_ualloc(16), mask = kf_ualloc(8), pack = kf_ualloc(16), sa = kf_ualloc(16);
    linux_pollfd_t *p = (linux_pollfd_t *)kf_uptr(up);
    int32_t *f = (int32_t *)kf_uptr(fdsu);
    uint64_t *rs = (uint64_t *)kf_uptr(sets), *ws = rs + 16, *es = rs + 32;
    int64_t *t = (int64_t *)kf_uptr(tv);
    uint64_t *m = (uint64_t *)kf_uptr(mask), *pk = (uint64_t *)kf_uptr(pack);
    kf_outcome_t how = KF_RETURNED;
    long udp, tcp, lis;
    int me;

    me = fresh(81);
    kf_net_up(0x0A00020Fu, 0x0A000202u);
    expect(SYS2(293, fdsu, 0) == 0, "a pipe to wait on");

    /* select: the sets say which, and only of what was asked. */
    memset(rs, 0, 3 * 128);
    rs[0] = 1ull << f[0];
    ws[0] = 1ull << f[1];
    t[0] = 0; t[1] = 0;
    expect(SYS5(23, (uint64_t)f[1] + 1u, sets, sets + 128, sets + 256, tv) == 1 && rs[0] == 0 &&
           ws[0] == (1ull << f[1]) && es[0] == 0,
           "select: an empty pipe can be written and not read, and the sets say so");
    (void)SYS3(1, (uint64_t)f[1], ustr("x"), 1);
    rs[0] = 1ull << f[0];
    ws[0] = 0;
    t[0] = 1; t[1] = 0;
    expect(SYS5(23, (uint64_t)f[1] + 1u, sets, sets + 128, 0, tv) == 1 && rs[0] == (1ull << f[0]) &&
           t[0] * 1000000 + t[1] == 1000000,
           "a byte in it is readable at once, and what was left of the time - all of it - is written back");
    rs[0] = 1ull << 20;
    expect(SYS5(23, 21, sets, 0, 0, tv) == -VIBEOS_EBADF, "a descriptor that is not open is EBADF");
    t[0] = 0; t[1] = 1000000;
    expect(SYS5(23, 1, 0, 0, 0, tv) == -VIBEOS_EINVAL && SYS5(23, (uint64_t)-1, 0, 0, 0, 0) == -VIBEOS_EINVAL,
           "a microsecond count of a second or more, and a negative nfds, are EINVAL");
    (void)SYS3(0, (uint64_t)f[0], kf_ualloc(8), 8);
    rs[0] = 1ull << f[0];
    t[0] = 0; t[1] = 30000;
    {
        uint64_t t0 = ks_ticks();

        expect(sys(23, (uint64_t)f[0] + 1u, sets, 0, 0, tv, 0, &how) == 0 && how == KF_RETURNED && rs[0] == 0 &&
               t[0] == 0 && t[1] == 0,
               "a time that runs out returns 0, the set cleared and the time used up");
        expect(ks_ticks() - t0 >= 3u * ks_hz() / 100u + 1u,
               "and it is never shorter than asked: the tick it began in is not counted, as a sleep's is not");
    }
    {
        int64_t none = MMAP(0, 4096, 0 /* PROT_NONE */, MAP_PRIV_ANON, -1, 0);

        /* A set's size follows from nfds, so the handler judges it - and the
         * machine's copy would read this page, as the fake's does (M-082). */
        t[0] = 0; t[1] = 0;
        expect(none > 0 && SYS5(23, 1, (uint64_t)none, 0, 0, tv) == -VIBEOS_EFAULT,
               "a set in memory the program may not read is EFAULT");
        pk[0] = (uint64_t)none; pk[1] = 8;
        expect(sys(270, 1, 0, 0, 0, tv, pack, 0) == -VIBEOS_EFAULT, "and so is pselect6's mask there");
    }
    rs[0] = 1ull << f[0];
    (void)sys(23, (uint64_t)f[0] + 1u, sets, 0, 0, 0, 0, &how);
    expect(how == KF_BLOCKED, "and with no time it waits");

    /* Sockets say what they can do (socket.c, from the stack): a socket used to
     * be always ready, and nc - which waits in poll on its socket - spun. */
    udp = SYS3(41, 2, 2, 0);
    tcp = SYS3(41, 2, 1, 0);
    lis = SYS3(41, 2, 1, 0);
    ((uint8_t *)kf_uptr(sa))[0] = 2;
    ((uint8_t *)kf_uptr(sa))[2] = 0x1F; ((uint8_t *)kf_uptr(sa))[3] = 0x90;   /* 8080 */
    expect(udp >= 0 && tcp >= 0 && lis >= 0 && SYS3(49, (uint64_t)lis, sa, 16) == 0 && SYS2(50, (uint64_t)lis, 4) == 0,
           "three sockets, one of them listening");
    p[0].fd = (int32_t)udp; p[0].events = 1 | 4; p[0].revents = 0;
    p[1].fd = (int32_t)tcp; p[1].events = 1 | 4; p[1].revents = 0;
    p[2].fd = (int32_t)lis; p[2].events = 1; p[2].revents = 0;
    p[3].fd = f[1]; p[3].events = 4; p[3].revents = 0;
    expect(SYS3(7, up, 3, 0) == 2 && p[0].revents == 4 && p[1].revents == (4 | 0x10) && p[2].revents == 0,
           "poll: a datagram socket can send, a stream socket nobody connected is writable and hung up, "
           "and a listener with nobody waiting is nothing");
    (void)SYS1(3, (uint64_t)f[0]);
    expect(SYS3(7, up + 3u * sizeof(linux_pollfd_t), 1, 0) == 1 && p[3].revents == (4 | 0x8),
           "a pipe nobody reads any more is writable - the write fails at once - and an error, not a hangup");

    /* ppoll and pselect6: a mask for the wait, as rt_sigsuspend has. */
    expect(SYS2(293, fdsu, 0) == 0, "another pipe");
    p[0].fd = f[0]; p[0].events = 1; p[0].revents = 0;
    t[0] = 0; t[1] = 0;
    expect(SYS5(271, up, 1, tv, 0, 8) == 0 && t[0] == 0 && t[1] == 0, "ppoll with a zero timespec looks once");
    ks_id(me)->sig_blocked = 1ull << 10;
    (void)ks_signal_send(me, 10, 0);
    *m = 0;   /* nothing blocked during the wait */
    expect(SYS5(271, up, 1, 0, mask, 8) == -VIBEOS_EINTR && ks_id(me)->sig_saved_valid &&
           ks_id(me)->sig_saved == (1ull << 10) && ks_id(me)->sig_blocked == 0,
           "a signal the program blocks and ppoll's mask lets through ends the wait, the program's mask kept "
           "aside for the handler's frame");
    ks_id(me)->sig_blocked = 1ull << 10;
    ks_id(me)->sig_saved_valid = 0;
    *m = 1ull << 9;   /* Linux's numbering: SIGUSR1 is bit 9 */
    t[0] = 0; t[1] = 0;
    expect(SYS5(271, up, 1, tv, mask, 8) == 0 && ks_id(me)->sig_blocked == (1ull << 10) && !ks_id(me)->sig_saved_valid,
           "one ppoll's mask keeps out does not, and the program's mask is back before the call returns");
    expect(SYS5(271, up, 1, tv, mask, 4) == -VIBEOS_EINVAL, "a mask of any size but eight bytes is EINVAL");
    rs[0] = 1ull << f[0];
    *m = 0;
    pk[0] = mask; pk[1] = 8;
    expect(sys(270, (uint64_t)f[0] + 1u, sets, 0, 0, 0, pack, &how) == -VIBEOS_EINTR && how == KF_RETURNED &&
           ks_id(me)->sig_saved_valid,
           "pselect6 takes its mask in a pair, and waits under it");
    ks_id(me)->sig_saved_valid = 0;
    ks_id(me)->sig_pending = 0;
    pk[1] = 4;
    expect(sys(270, (uint64_t)f[0] + 1u, sets, 0, 0, tv, pack, 0) == -VIBEOS_EINVAL, "and refuses a mask of another size");
    pk[0] = 0;
    t[0] = 0; t[1] = 0;
    rs[0] = 1ull << f[0];
    expect(sys(270, (uint64_t)f[0] + 1u, sets, 0, 0, tv, pack, 0) == 0 && rs[0] == 0, "with no mask it is select on a timespec");
    expect(kf_lock_imbalance() == 0, "the event loops released every lock they took");
}

/* ---- L4 steps 2 to 4: eventfd, timerfd, signalfd ------------------------------------ */
static uint64_t g_say_name;
static void say_name(void) { ks_wake_name(g_say_name); }

static void t_event_fds(void) {
    int me = fresh(83);   /* first: it empties the user arena the allocations below come from */
    uint64_t v8 = kf_ualloc(8), its = kf_ualloc(32), old = kf_ualloc(32), mask = kf_ualloc(8);
    uint64_t pf = kf_ualloc(sizeof(linux_pollfd_t)), rec = kf_ualloc(256), ts = kf_ualloc(16);
    uint64_t *v = (uint64_t *)kf_uptr(v8), *m = (uint64_t *)kf_uptr(mask);
    int64_t *it = (int64_t *)kf_uptr(its), *ot = (int64_t *)kf_uptr(old), *t = (int64_t *)kf_uptr(ts);
    linux_pollfd_t *p = (linux_pollfd_t *)kf_uptr(pf);
    linux_signalfd_siginfo_t *r = (linux_signalfd_siginfo_t *)kf_uptr(rec);
    kf_outcome_t how = KF_RETURNED;
    long efd, sem, dup, tfd, tb, sfd;
    uint64_t t0;

    /* eventfd: a counter, read whole or one at a time. */
    efd = SYS2(290, 3, 0);
    expect(efd >= 0 && SYS3(0, (uint64_t)efd, v8, 8) == 8 && *v == 3, "eventfd: a read takes the whole count");
    (void)sys(0, (uint64_t)efd, v8, 8, 0, 0, 0, &how);
    expect(how == KF_BLOCKED, "and waits at zero");
    sem = SYS2(290, 0, 0x800 | 1 /* EFD_NONBLOCK|EFD_SEMAPHORE */);
    *v = 2;
    expect(sem >= 0 && SYS3(0, (uint64_t)sem, v8, 8) == -VIBEOS_EAGAIN && SYS3(1, (uint64_t)sem, v8, 8) == 8,
           "non-blocking at zero is EAGAIN; a write adds");
    expect(SYS3(0, (uint64_t)sem, v8, 8) == 8 && *v == 1 && SYS3(0, (uint64_t)sem, v8, 8) == 8 && *v == 1 &&
           SYS3(0, (uint64_t)sem, v8, 8) == -VIBEOS_EAGAIN, "a semaphore gives one at a time");
    *v = ~0ull;
    expect(SYS3(1, (uint64_t)sem, v8, 8) == -VIBEOS_EINVAL && SYS3(0, (uint64_t)sem, v8, 4) == -VIBEOS_EINVAL &&
           SYS2(290, 0, 4) == -VIBEOS_EINVAL, "the value past the largest count, a short buffer, an unknown flag: EINVAL");
    *v = 0xfffffffffffffffeull;
    expect(SYS3(1, (uint64_t)sem, v8, 8) == 8, "the largest count fits");
    *v = 1;
    p->fd = (int32_t)sem; p->events = 1 | 4; p->revents = 0;
    expect(SYS3(1, (uint64_t)sem, v8, 8) == -VIBEOS_EAGAIN && SYS3(7, pf, 1, 0) == 1 && p->revents == 1,
           "one more does not: no room, readable and not writable");
    dup = SYS1(32, (uint64_t)efd);
    *v = 5;
    expect(SYS3(1, (uint64_t)efd, v8, 8) == 8 && SYS3(0, (uint64_t)dup, v8, 8) == 8 && *v == 5,
           "a duplicate shares the count: it is the description's");
    expect(SYS2(290, 0, 0x80000 /* EFD_CLOEXEC */) >= 0, "EFD_CLOEXEC");

    /* timerfd: expiries counted by whoever looks. */
    tfd = SYS2(283, 1 /* MONOTONIC */, 0x800 /* TFD_NONBLOCK */);
    expect(tfd >= 0 && SYS3(0, (uint64_t)tfd, v8, 8) == -VIBEOS_EAGAIN, "timerfd: disarmed, nothing to read");
    memset(kf_uptr(its), 0, 32);
    it[2] = 0; it[3] = 30000000;   /* it_value: 30 ms */
    it[0] = 0; it[1] = 10000000;   /* it_interval: 10 ms */
    p->fd = (int32_t)tfd; p->events = 1; p->revents = 0;
    expect(SYS4(286, (uint64_t)tfd, 0, its, 0) == 0 && SYS3(7, pf, 1, 0) == 0,
           "armed for 30 ms: not yet");
    expect(SYS2(287, (uint64_t)tfd, old) == 0 && ot[0] == 0 && ot[1] == 10000000 && ot[2] == 0 &&
           ot[3] > 0 && ot[3] <= 40000000, "gettime: the period, and what is left");
    t[0] = 0; t[1] = 100000000;
    (void)SYS2(35, ts, 0);   /* 100 ms go by */
    expect(SYS3(7, pf, 1, 0) == 1 && SYS3(0, (uint64_t)tfd, v8, 8) == 8 && *v >= 5 && *v <= 9,
           "after 100 ms it has expired once and every 10 ms since, and a read takes the count");
    expect(SYS3(0, (uint64_t)tfd, v8, 8) == -VIBEOS_EAGAIN, "which it then has none of");
    memset(kf_uptr(its), 0, 32);
    expect(SYS4(286, (uint64_t)tfd, 0, its, old) == 0 && ot[1] == 10000000 &&
           SYS2(287, (uint64_t)tfd, old) == 0 && ot[0] == 0 && ot[1] == 0 && ot[2] == 0 && ot[3] == 0,
           "a zero value disarms, and the old setting is handed back");
    it[2] = 0;
    it[3] = 1;   /* a nanosecond after the clock started: long past, and not zero, which disarms */
    expect(SYS4(286, (uint64_t)tfd, 1 /* TFD_TIMER_ABSTIME */, its, 0) == 0 && SYS3(0, (uint64_t)tfd, v8, 8) == 8 && *v == 1,
           "an absolute time already past has expired once");
    tb = SYS2(283, 1, 0);
    memset(kf_uptr(its), 0, 32);
    it[3] = 20000000;
    t0 = ks_ticks();
    expect(tb >= 0 && SYS4(286, (uint64_t)tb, 0, its, 0) == 0 && SYS3(0, (uint64_t)tb, v8, 8) == 8 && *v == 1 &&
           ks_ticks() - t0 >= 2u * ks_hz() / 100u + 1u,
           "a blocking read waits for the expiry, and never less than asked");
    /* A wait looks when something has happened, not at every tick (#122). */
    {
        uint32_t looks;
        uint64_t took;

        memset(kf_uptr(its), 0, 32);
        it[3] = 330000000;   /* 330 ms: not where a bounded look falls */
        p->fd = (int32_t)tb; p->events = 1; p->revents = 0;
        (void)SYS4(286, (uint64_t)tb, 0, its, 0);
        t0 = ks_ticks();
        looks = kf_marks();
        expect(SYS3(7, pf, 1, 5000) == 1 && p->revents == 1, "a poll waits for a timer");
        took = ks_ticks() - t0;
        looks = kf_marks() - looks;
        expect(took >= 33u && took <= 35u, "and hears of it when it expires, not at some later look");
        expect(looks <= 6u, "having looked a few times, not once a tick");
        (void)SYS3(0, (uint64_t)tb, v8, 8);
        p->fd = (int32_t)efd; p->revents = 0;
        t0 = ks_ticks();
        looks = kf_marks();
        expect(SYS3(7, pf, 1, 1000) == 0 && ks_ticks() - t0 >= 100u && ks_ticks() - t0 <= 102u,
               "a poll with nothing to report ends when its time is up");
        expect(kf_marks() - looks <= 13u, "looking ten times a second at most");
    }
    /* And only when it has happened to what it looks at (M-272). */
    {
        uint64_t mine, other;
        long e2 = SYS2(290, 0, 2048), ep = SYS1(291, 0);
        linux_epoll_event_t *ev = (linux_epoll_event_t *)kf_uptr(its);
        uint32_t k, looks[4];

        *v = 1;
        (void)SYS3(1, (uint64_t)e2, v8, 8);
        other = kf_last_name();
        *v = 1;
        (void)SYS3(1, (uint64_t)efd, v8, 8);
        mine = kf_last_name();
        (void)SYS3(0, (uint64_t)efd, v8, 8);
        ev->events = 1;
        ev->data = 0;
        expect(e2 >= 0 && ep >= 0 && mine != other && SYS4(233, (uint64_t)ep, 1, (uint64_t)efd, its) == 0,
               "two objects, two names");
        p->fd = (int32_t)efd;
        p->events = 1;
        for (k = 0; k < 4u; k++) {
            g_say_name = (k & 1u) ? mine : other;
            looks[k] = kf_marks();
            kf_on_wait(say_name);
            expect((k < 2u ? SYS3(7, pf, 1, 40) : SYS4(232, (uint64_t)ep, its, 1, 40)) == 0, "neither is ready");
            looks[k] = kf_marks() - looks[k];
        }
        expect(looks[0] == 2u && looks[1] == 3u, "a poll looks again for its own, not for another's");
        expect(looks[2] == 2u && looks[3] == 3u, "and so does an epoll");
        (void)SYS1(3, (uint64_t)ep);
        (void)SYS1(3, (uint64_t)e2);
    }
    memset(kf_uptr(its), 0, 32);
    it[3] = 1000000000;
    expect(SYS2(283, 99, 0) == -VIBEOS_EINVAL && SYS2(283, 2 /* PROCESS_CPUTIME */, 0) == -VIBEOS_EINVAL &&
           SYS2(283, 1, 4) == -VIBEOS_EINVAL && SYS4(286, (uint64_t)tfd, 0, its, 0) == -VIBEOS_EINVAL &&
           SYS4(286, (uint64_t)efd, 0, its, 0) == -VIBEOS_EINVAL && SYS2(287, 99, old) == -VIBEOS_EBADF,
           "an unknown or CPU-time clock, an unknown flag, a bad time, a descriptor that is not a timer, none at all");
    expect(SYS2(287, 99, 0x10) == -VIBEOS_EBADF && SYS2(287, (uint64_t)tfd, 0x10) == -VIBEOS_EFAULT,
           "gettime looks at the descriptor before the pointer (LTP's timerfd_gettime01)");

    /* signalfd: pending signals read as records. */
    ks_id(me)->sig_blocked = (1ull << 10) | (1ull << 12);
    *m = (1ull << 9) | (1ull << 11);   /* Linux's numbering: SIGUSR1, SIGUSR2 */
    sfd = sys(289, (uint64_t)-1, mask, 8, 0x800 /* SFD_NONBLOCK */, 0, 0, 0);
    p->fd = (int32_t)sfd; p->events = 1; p->revents = 0;
    expect(sfd >= 0 && SYS3(0, (uint64_t)sfd, rec, 128) == -VIBEOS_EAGAIN && SYS3(7, pf, 1, 0) == 0,
           "signalfd: nothing pending, nothing to read");
    {
        vibeos_siginfo_t why;

        memset(&why, 0, sizeof(why));
        why.from = VIBEOS_SIG_FROM_PROCESS;
        why.pid = 77;
        why.uid = 5;
        (void)ks_signal_send(me, 12, &why);
        (void)ks_signal_send(me, 10, &why);
    }
    expect(SYS3(7, pf, 1, 0) == 1 && SYS3(0, (uint64_t)sfd, rec, 256) == 256 && r[0].ssi_signo == 10 &&
           r[0].ssi_pid == 77 && r[0].ssi_uid == 5 && r[0].ssi_code == 0 && r[1].ssi_signo == 12 &&
           (ks_id(me)->sig_pending & ((1ull << 10) | (1ull << 12))) == 0,
           "two pending are two records, lowest first, with who sent them - taken, not delivered");
    expect(SYS3(0, (uint64_t)sfd, rec, 64) == -VIBEOS_EINVAL && sys(289, (uint64_t)-1, mask, 4, 0, 0, 0, 0) == -VIBEOS_EINVAL &&
           sys(289, (uint64_t)efd, mask, 8, 0, 0, 0, 0) == -VIBEOS_EINVAL,
           "a buffer shorter than a record, a mask of another size, a descriptor that is not a signalfd: EINVAL");
    *m = 1ull << 9;
    expect(sys(289, (uint64_t)sfd, mask, 8, 0, 0, 0, 0) == sfd, "a second call on it changes its mask");
    (void)ks_signal_send(me, 12, 0);
    expect(SYS3(0, (uint64_t)sfd, rec, 128) == -VIBEOS_EAGAIN, "and SIGUSR2 is not in it any more");
    ks_id(me)->sig_pending = 0;
    expect(kf_lock_imbalance() == 0, "the event descriptors released every lock they took");
}

/* ---- L4 step 5: epoll -------------------------------------------------------------- */
static void t_epoll(void) {
    int me = fresh(84);   /* first: it empties the user arena the allocations below come from */
    uint64_t fdsu = kf_ualloc(8), fdsv = kf_ualloc(8), evu = kf_ualloc(8 * 12), ctlu = kf_ualloc(12);
    uint64_t pf = kf_ualloc(sizeof(linux_pollfd_t)), mask = kf_ualloc(8), ts = kf_ualloc(16);
    int32_t *f = (int32_t *)kf_uptr(fdsu), *g = (int32_t *)kf_uptr(fdsv);
    linux_epoll_event_t *ev = (linux_epoll_event_t *)kf_uptr(evu), *ctl = (linux_epoll_event_t *)kf_uptr(ctlu);
    linux_pollfd_t *p = (linux_pollfd_t *)kf_uptr(pf);
    int64_t *t = (int64_t *)kf_uptr(ts);
    kf_outcome_t how = KF_RETURNED;
    long ep, ep2, efd, dup, reg;
    uint64_t t0;

    kf_fs_add("/f", "abc", 3, 0);
    ep = SYS1(291, 0);
    expect(ep >= 0 && SYS2(293, fdsu, 0) == 0 && SYS2(293, fdsv, 0) == 0, "epoll: an instance and two pipes");
#define CTL(op, fd, evs, d) (ctl->events = (evs), ctl->data = (d), SYS4(233, (uint64_t)ep, (op), (uint64_t)(fd), ctlu))
    expect(CTL(1, f[0], 1 /* EPOLLIN */, 0xabc) == 0 && CTL(1, g[1], 4 /* EPOLLOUT */, 0xdef) == 0,
           "two entries: a pipe's reader for input, another's writer for output");
    expect(SYS4(232, (uint64_t)ep, evu, 8, 0) == 1 && ev[0].events == 4 && ev[0].data == 0xdef,
           "a look reports only the writable one, with the program's word");
    (void)SYS3(1, (uint64_t)f[1], ustr("x"), 1);
    expect(SYS4(232, (uint64_t)ep, evu, 8, 0) == 2 && SYS4(232, (uint64_t)ep, evu, 1, 0) == 1,
           "a byte in the first makes two, and maxevents bounds the count");
    expect(CTL(1, f[0], 1, 0) == -VIBEOS_EEXIST && CTL(3, f[1], 1, 0) == -VIBEOS_ENOENT &&
           CTL(2, f[1], 0, 0) == -VIBEOS_ENOENT && CTL(9, f[0], 1, 0) == -VIBEOS_EINVAL,
           "added twice is EEXIST; modified or removed and never added, ENOENT; an unknown op EINVAL");
    reg = SYS2(2, ustr("f"), 0);
    expect(CTL(1, reg, 1, 0) == -VIBEOS_EPERM && CTL(1, ep, 1, 0) == -VIBEOS_EINVAL &&
           CTL(1, 99, 1, 0) == -VIBEOS_EBADF && SYS4(233, (uint64_t)reg, 1, (uint64_t)f[0], ctlu) == -VIBEOS_EINVAL,
           "a regular file is EPERM, the epoll itself EINVAL, a closed number EBADF, a non-epoll EINVAL");
    {
        /* maxevents is an int: 0x1_0000_0001 is 1 to the handler, and must be 1
         * to the row's check too. Read at 64 bits it was over the cap, the
         * array went unjudged, and an event was written into kernel memory -
         * a static of this test stands for it: the fake's copy writes it as
         * the machine's would, and its range check refuses it (review,
         * 2026-10-07). */
        static uint8_t kernel_mem[64];

        memset(kernel_mem, 0x5A, sizeof(kernel_mem));
        expect(SYS4(232, (uint64_t)ep, (uint64_t)(uintptr_t)kernel_mem, 0x100000001ull, 0) == -VIBEOS_EFAULT &&
               kernel_mem[0] == 0x5A && kernel_mem[11] == 0x5A,
               "epoll_wait: a maxevents with high bits set is the int it is, and its array is judged");
    }
    expect(SYS4(232, (uint64_t)ep, evu, 0, 0) == -VIBEOS_EINVAL && SYS4(232, (uint64_t)reg, evu, 1, 0) == -VIBEOS_EINVAL &&
           SYS1(213, 0) == -VIBEOS_EINVAL && SYS1(291, 1) == -VIBEOS_EINVAL && SYS1(213, 1) >= 0,
           "maxevents 0, waiting on a non-epoll, a size of 0, an unknown flag: EINVAL");

    /* Level against edge against one-shot, on the pipe with a byte in it. */
    expect(CTL(2, g[1], 0, 0) == 0 && CTL(3, f[0], 1u | 0x80000000u /* EPOLLET */, 1) == 0,
           "the writer removed; the reader made edge-triggered");
    expect(SYS4(232, (uint64_t)ep, evu, 8, 0) == 1 && SYS4(232, (uint64_t)ep, evu, 8, 0) == 0,
           "edge-triggered: reported once, then not while nothing changes");
    (void)SYS3(0, (uint64_t)f[0], kf_ualloc(8), 8);
    expect(SYS4(232, (uint64_t)ep, evu, 8, 0) == 0, "emptied: nothing");
    (void)SYS3(1, (uint64_t)f[1], ustr("y"), 1);
    expect(SYS4(232, (uint64_t)ep, evu, 8, 0) == 1, "and a new byte is a new edge");
    /* Drained with no look between, then written again: the entry last saw
     * it readable, so only the pipe's own count of arrivals tells the edge
     * (`arrivals`, M-162). A rise alone was the only edge there was. */
    (void)SYS3(0, (uint64_t)f[0], kf_ualloc(8), 8);
    (void)SYS3(1, (uint64_t)f[1], ustr("z"), 1);
    expect(SYS4(232, (uint64_t)ep, evu, 8, 0) == 1,
           "a byte written after a drain nobody looked between is a new edge too");
    expect(CTL(3, f[0], 1u | 0x40000000u /* EPOLLONESHOT */, 2) == 0 && SYS4(232, (uint64_t)ep, evu, 8, 0) == 1 &&
           SYS4(232, (uint64_t)ep, evu, 8, 0) == 0,
           "one-shot: reported once although still readable");
    expect(CTL(3, f[0], 1, 3) == 0 && SYS4(232, (uint64_t)ep, evu, 8, 0) == 1 && SYS4(232, (uint64_t)ep, evu, 8, 0) == 1 &&
           ev[0].data == 3, "MOD arms it again, level-triggered: reported every look");
    expect(CTL(1, g[0], 1u | 0x10000000u | 0x40000000u, 0) == -VIBEOS_EINVAL &&
           CTL(1, g[0], 1u | 0x10000000u /* EPOLLEXCLUSIVE */, 0) == 0 &&
           CTL(3, g[0], 1, 0) == -VIBEOS_EINVAL,
           "EPOLLEXCLUSIVE with ONESHOT is EINVAL; an exclusive entry cannot be modified");
    (void)CTL(2, g[0], 0, 0);

    /* The entry is the description's. */
    dup = SYS1(32, (uint64_t)f[0]);
    expect(SYS1(3, (uint64_t)f[0]) == 0 && SYS4(232, (uint64_t)ep, evu, 8, 0) == 1,
           "closing one of two descriptors of a description leaves the entry");
    {
        uint32_t before = linux_epoll_entries();

        expect(SYS1(3, (uint64_t)dup) == 0 && SYS4(232, (uint64_t)ep, evu, 8, 0) == 0,
               "closing the last takes it away");
        expect(linux_epoll_entries() + 1u == before,
               "and its entry with it, whichever slot the next description lands in");
    }
    /* What a left-behind entry would do: the slot goes to the next description
     * made, and the entry watches that instead. */
    expect(SYS2(290, 1, 0) >= 0 && SYS4(232, (uint64_t)ep, evu, 8, 0) == 0,
           "a readable description made in the freed slot is not reported");
    {
        /* After the freed-slot check, which counts on which slot comes next.
         * Edge-triggered is "something happened", not only a rise: a write
         * into an eventfd that is already readable is reported again. A
         * runtime that wakes its workers this way and never reads the count -
         * tokio's, FinalCommander's - left them asleep for good, with the
         * panel on "reading" (docs/shell/s7.md). */
        long efd_r = SYS2(290, 0, 0);
        uint64_t one = kf_ualloc(8);
        uint64_t add = 1;

        memcpy((void *)(uintptr_t)one, &add, sizeof(add));
        expect(efd_r >= 0 && CTL(1, efd_r, 1u | 0x80000000u /* EPOLLET */, 7) == 0 &&
                   SYS3(1, (uint64_t)efd_r, one, 8) == 8,
               "an eventfd added edge-triggered, and written");
        expect(SYS4(232, (uint64_t)ep, evu, 8, 0) >= 1 && SYS4(232, (uint64_t)ep, evu, 8, 0) == 0,
               "eventfd: reported once, then not while nothing happens");
        expect(SYS3(1, (uint64_t)efd_r, one, 8) == 8 && SYS4(232, (uint64_t)ep, evu, 8, 0) == 1 && ev[0].data == 7,
               "a second write into the readable eventfd is reported again");
        expect(SYS4(232, (uint64_t)ep, evu, 8, 0) == 0, "and only once");
        (void)CTL(2, efd_r, 0, 0);
        (void)SYS1(3, (uint64_t)efd_r);
    }
    {
        /* A timer that expires is no arrival anybody counts: its next expiry
         * is an edge only because a look saw it quiet in between. */
        long tfd = SYS2(283, 1, 0);
        uint64_t its = kf_ualloc(32), got = kf_ualloc(8);
        uint64_t *every = (uint64_t *)kf_uptr(its);

        every[0] = every[2] = 0;
        every[1] = every[3] = 50000000u;
        expect(tfd >= 0 && CTL(1, tfd, 1u | 0x80000000u, 9) == 0 && SYS4(286, (uint64_t)tfd, 0, its, 0) == 0 &&
                   SYS4(232, (uint64_t)ep, evu, 8, 200) == 1 && SYS3(0, (uint64_t)tfd, got, 8) == 8 &&
                   SYS4(232, (uint64_t)ep, evu, 8, 0) == 0,
               "a timer edge-triggered: expired, read, quiet");
        expect(SYS4(232, (uint64_t)ep, evu, 8, 200) == 1 && ev[0].data == 9, "and its next expiry is a new edge");
        (void)SYS1(3, (uint64_t)tfd);
    }

    /* Waiting. */
    t0 = ks_ticks();
    expect(SYS4(232, (uint64_t)ep, evu, 8, 30) == 0 && ks_ticks() - t0 >= 3u * ks_hz() / 100u + 1u,
           "a wait of 30 ms with nothing ready returns 0, and not early");
    {
        /* On an epoll of its own: the fake abandons a call at its block point, so
         * the reference this one took to its epoll is never put back. */
        long lone = SYS1(291, 0);

        (void)sys(232, (uint64_t)lone, evu, 8, (uint64_t)-1, 0, 0, &how);
    }
    expect(how == KF_BLOCKED, "a wait without a timeout waits");
    t[0] = 0; t[1] = 20000000;
    t0 = ks_ticks();
    expect(sys(441, (uint64_t)ep, evu, 8, ts, 0, 8, 0) == 0 && ks_ticks() - t0 >= 2u * ks_hz() / 100u + 1u,
           "epoll_pwait2: a timespec");
    *(uint64_t *)kf_uptr(mask) = 0;
    expect(sys(281, (uint64_t)ep, evu, 8, 0, mask, 4, 0) == -VIBEOS_EINVAL, "a mask of another size is EINVAL");
    ks_id(me)->sig_blocked = 1ull << 10;
    (void)ks_signal_send(me, 10, 0);
    t[0] = 1; t[1] = 0;
    expect(sys(441, (uint64_t)ep, evu, 8, ts, mask, 8, 0) == -VIBEOS_EINTR && (ks_id(me)->sig_blocked & (1ull << 10)) == 0,
           "a mask that lets a pending signal through ends the wait, delivered under it");
    ks_id(me)->sig_pending = 0;
    ks_id(me)->sig_blocked = 0;
    ks_id(me)->sig_saved_valid = 0;

    /* An epoll is a description like another: in poll, in another epoll, not in itself. */
    efd = SYS2(290, 0, 0);
    ep2 = SYS1(291, 0x80000 /* EPOLL_CLOEXEC */);
    expect(CTL(1, efd, 1, 7) == 0 && SYS4(233, (uint64_t)ep2, 1, (uint64_t)ep, ctlu) == 0,
           "an eventfd in the first, the first in a second");
    expect(SYS4(233, (uint64_t)ep, 1, (uint64_t)ep2, ctlu) == -VIBEOS_ELOOP, "and the second in the first is a loop");
    {
        /* Five epolls in one chain, as LTP's epoll_ctl04 builds them; a sixth
         * is refused whether it goes on top or underneath. */
        long chain[5], top, under;
        uint32_t i;
        int built = 1;

        chain[0] = SYS1(291, 0);
        for (i = 1; i < 5u; i++) {
            chain[i] = SYS1(291, 0);
            built &= SYS4(233, (uint64_t)chain[i], 1, (uint64_t)chain[i - 1u], ctlu) == 0;
        }
        top = SYS1(291, 0);
        under = SYS1(291, 0);
        expect(built && SYS4(233, (uint64_t)top, 1, (uint64_t)chain[4], ctlu) == -VIBEOS_ELOOP &&
               SYS4(233, (uint64_t)chain[0], 1, (uint64_t)under, ctlu) == -VIBEOS_ELOOP,
               "a chain of five epolls is built; a sixth, above or below, is ELOOP");
        {
            /* The bottom of the chain watches six pipes and only the last has
             * a byte: readiness has to climb five levels, each asking its
             * entries a few at a time (EP_READY_LOOK), past five that say no.
             * Six because the test's descriptors have nearly filled the fake's
             * table by now (EMFILE at the seventh pipe). */
            uint64_t pp = kf_ualloc(8);
            int32_t *q = (int32_t *)kf_uptr(pp);
            uint32_t k;
            int ok = 1;

            for (k = 0; k < 6u; k++) {
                ok &= SYS2(293, pp, 0) == 0;
                ctl->events = 1;   /* EPOLLIN */
                ok &= SYS4(233, (uint64_t)chain[0], 1, (uint64_t)q[0], ctlu) == 0;
            }
            expect(ok && SYS4(232, (uint64_t)chain[4], evu, 8, 0) == 0,
                   "six pipes at the bottom of the chain, and nothing ready five levels up");
            (void)SYS3(1, (uint64_t)q[1], ustr("x"), 1);   /* the sixth pipe's writer */
            expect(SYS4(232, (uint64_t)chain[4], evu, 8, 0) == 1,
                   "a byte in the sixth pipe - past the first look's four - makes the top ready");
        }
        for (i = 0; i < 5u; i++) {
            (void)SYS1(3, (uint64_t)chain[i]);
        }
        (void)SYS1(3, (uint64_t)top);
        (void)SYS1(3, (uint64_t)under);
    }
    p->fd = (int32_t)ep; p->events = 1; p->revents = 0;
    expect(SYS3(7, pf, 1, 0) == 0 && SYS4(232, (uint64_t)ep2, evu, 8, 0) == 0, "nothing ready: neither says so");
    *(uint64_t *)kf_uptr(mask) = 1;
    (void)SYS3(1, (uint64_t)efd, mask, 8);
    expect(SYS3(7, pf, 1, 0) == 1 && p->revents == 1 && SYS4(232, (uint64_t)ep2, evu, 8, 0) == 1 && ev[0].events == 1,
           "the eventfd counted: poll sees the epoll readable, and so does the epoll around it");
    expect(SYS1(3, (uint64_t)ep) == 0 && SYS4(232, (uint64_t)ep2, evu, 8, 0) == 0,
           "an epoll closed leaves the one it was in");
    expect(kf_lock_imbalance() == 0, "epoll released every lock it took");
#undef CTL
}

/* ---- L4 step 6: inotify ------------------------------------------------------------ */

/* The records an inotify read returned, one line each: "wd mask cookie name". */
static uint32_t in_records(uint64_t buf, long n, char out[][48], uint32_t cap, uint32_t *cookies) {
    uint32_t at = 0, i = 0;

    while (n > 0 && at + 16u <= (uint64_t)n && i < cap) {
        linux_inotify_event_t *e = (linux_inotify_event_t *)((uint8_t *)kf_uptr(buf) + at);
        const char *name = e->len ? (const char *)(e + 1) : "";

        snprintf(out[i], 48, "%d %x %s", e->wd, e->mask, name);
        cookies[i] = e->cookie;
        at += 16u + e->len;
        i++;
    }
    return i;
}

static void t_inotify(void) {
    int me = fresh(85);   /* first: it empties the user arena the allocations below come from */
    uint64_t buf = kf_ualloc(4096), nr = kf_ualloc(4);
    char rec[40][48];
    uint32_t ck[40], n;
    long in, wd_dir, wd_file, fd, got;

    (void)me;
    in = SYS1(294, 0x800 /* IN_NONBLOCK */);
    expect(in >= 0 && SYS3(0, (uint64_t)in, buf, 4096) == -VIBEOS_EAGAIN, "inotify: nothing yet");
    expect(SYS2(83, ustr("/tmp/d"), 0755) == 0, "a directory to watch");
    wd_dir = SYS3(254, (uint64_t)in, ustr("/tmp/d"), 0x100 | 0x200 | 0x40 | 0x80 | 0x2 | 0x20 | 0x8 | 0x10);
    expect(wd_dir == 1, "watch descriptors start at 1");

    /* Made, written, closed: the directory hears each, named. */
    fd = tmp_open("/tmp/d/f", 0x41 /* O_CREAT|O_WRONLY */, 0644);
    (void)SYS3(1, (uint64_t)fd, ustr("hello"), 5);
    (void)SYS1(3, (uint64_t)fd);
    got = SYS3(0, (uint64_t)in, buf, 4096);
    n = in_records(buf, got, rec, 40, ck);
    expect(n == 4 && strcmp(rec[0], "1 100 f") == 0 && strcmp(rec[1], "1 20 f") == 0 &&
           strcmp(rec[2], "1 2 f") == 0 && strcmp(rec[3], "1 8 f") == 0,
           "create, open, modify, close-write - in order, each named");
    expect(got > 0 && (got % 16) == 0, "a record's name is padded to a multiple of the header");

    /* The file itself, watched too: its own records have no name. */
    wd_file = SYS3(254, (uint64_t)in, ustr("/tmp/d/f"), 0x4 /* IN_ATTRIB */ | 0x400 /* DELETE_SELF */ | 0x800 /* MOVE_SELF */ | 0x40 | 0x80 /* MOVED_* */);
    expect(wd_file == 2 && SYS3(254, (uint64_t)in, ustr("/tmp/d/f"), 0x4 | 0x10000000 /* IN_MASK_CREATE */) == -VIBEOS_EEXIST &&
           SYS3(254, (uint64_t)in, ustr("/tmp/d/f"), 0x4 | 0x400 | 0x800 | 0x40 | 0x80) == 2,
           "a second watch on the same file is the same wd, or EEXIST under IN_MASK_CREATE");
    expect(SYS2(90, ustr("/tmp/d/f"), 0600) == 0, "chmod");
    got = SYS3(0, (uint64_t)in, buf, 4096);
    n = in_records(buf, got, rec, 40, ck);
    expect(n == 1 && strcmp(rec[0], "2 4 ") == 0,
           "the file's own watch hears ATTRIB without a name; the directory did not ask for it");

    /* Renamed within the directory: a pair with one cookie. */
    expect(SYS2(82, ustr("/tmp/d/f"), ustr("/tmp/d/g")) == 0, "rename");
    got = SYS3(0, (uint64_t)in, buf, 4096);
    n = in_records(buf, got, rec, 40, ck);
    expect(n == 3 && strcmp(rec[0], "1 40 f") == 0 && strcmp(rec[1], "1 80 g") == 0 && ck[0] != 0 && ck[0] == ck[1] &&
           strcmp(rec[2], "2 800 ") == 0,
           "MOVED_FROM and MOVED_TO to the directory with one cookie; the file itself hears MOVE_SELF and only that");

    /* Removed: the directory hears DELETE, the file DELETE_SELF and then its
     * watch is gone - IN_IGNORED. */
    expect(SYS1(87, ustr("/tmp/d/g")) == 0, "unlink");
    got = SYS3(0, (uint64_t)in, buf, 4096);
    n = in_records(buf, got, rec, 40, ck);
    expect(n == 4 && strcmp(rec[0], "2 4 ") == 0 && strcmp(rec[1], "1 200 g") == 0 &&
           strcmp(rec[2], "2 400 ") == 0 && strcmp(rec[3], "2 8000 ") == 0,
           "unlink: ATTRIB to the file, DELETE to the directory, DELETE_SELF and IGNORED");
    expect(SYS2(255, (uint64_t)in, 2) == -VIBEOS_EINVAL, "and its wd is gone");

    /* A directory made inside: ISDIR. A read too short for a record: EINVAL. */
    expect(SYS2(83, ustr("/tmp/d/sub"), 0755) == 0, "mkdir inside");
    expect(SYS3(0, (uint64_t)in, buf, 8) == -VIBEOS_EINVAL, "a buffer shorter than the next record is EINVAL");
    expect(SYS3(16, (uint64_t)in, 0x541B /* FIONREAD */, nr) == 0 && *(uint32_t *)kf_uptr(nr) == 32u,
           "FIONREAD says how many bytes are waiting");
    got = SYS3(0, (uint64_t)in, buf, 4096);
    n = in_records(buf, got, rec, 40, ck);
    expect(n == 1 && strcmp(rec[0], "1 40000100 sub") == 0, "CREATE with IN_ISDIR");

    /* rm_watch: IN_IGNORED, then silence. */
    expect(SYS2(255, (uint64_t)in, (uint64_t)wd_dir) == 0, "rm_watch");
    (void)SYS2(83, ustr("/tmp/d/sub2"), 0755);
    got = SYS3(0, (uint64_t)in, buf, 4096);
    n = in_records(buf, got, rec, 40, ck);
    expect(n == 1 && strcmp(rec[0], "1 8000 ") == 0, "rm_watch queues IN_IGNORED, and nothing after it");

    /* What the calls refuse. */
    expect(SYS3(254, (uint64_t)in, ustr("/tmp/none"), 0x100) == -VIBEOS_ENOENT &&
           SYS3(254, (uint64_t)in, ustr("/tmp/d"), 0) == -VIBEOS_EINVAL &&
           SYS3(254, 99, ustr("/tmp/d"), 0) == -VIBEOS_EBADF &&
           SYS3(254, (uint64_t)in, ustr("/tmp/d/sub/../../d"), 0x100 | 0x01000000 /* IN_ONLYDIR */) >= 1 &&
           SYS1(294, 4) == -VIBEOS_EINVAL,
           "a missing path ENOENT, no events EINVAL, a closed descriptor EBADF, an unknown flag EINVAL");

    /* An overflow is one record and then nothing until it is read. */
    {
        uint32_t i;

        for (i = 0; i < 40u; i++) {
            char name[32];

            snprintf(name, sizeof(name), "/tmp/d/o%u", i);
            (void)SYS2(83, ustr(name), 0755);
        }
        got = SYS3(0, (uint64_t)in, buf, 4096);
        n = in_records(buf, got, rec, 40, ck);
        (void)n;
        {
            char last[48];
            long more;

            /* The queue held 31 and the overflow; read the rest. */
            more = got;
            while (more > 0) {
                n = in_records(buf, more, rec, 40, ck);
                snprintf(last, sizeof(last), "%s", rec[n - 1u]);
                more = SYS3(0, (uint64_t)in, buf, 4096);
            }
            expect(strcmp(last, "-1 4000 ") == 0, "an overflow ends the queue with IN_Q_OVERFLOW, wd -1");
        }
    }
    expect(SYS1(3, (uint64_t)in) == 0, "closing the instance");
    expect(kf_lock_imbalance() == 0, "inotify released every lock it took");
}

/* A place a rename would make too long to keep (M-262). */
static void t_rename_too_deep(void) {
    char deep[1024], longer[80];
    uint64_t cwd;
    uint32_t i;
    int made;

    (void)fresh(88);
    cwd = kf_ualloc(1024);
    memset(deep, 0, sizeof(deep));
    strcpy(deep, "/tmp/w");
    made = SYS2(83, ustr(deep), 0755) == 0;
    for (i = 0; i < 5u; i++) {
        deep[6u + i * 200u] = '/';
        memset(deep + 7u + i * 200u, 'a', 199);
        made &= SYS2(83, ustr(deep), 0755) == 0;
    }
    memset(longer, 0, sizeof(longer));
    strcpy(longer, "/tmp/");
    memset(longer + 5, 'b', 60);
    expect(made && SYS1(80, ustr(deep)) == 0,
           "a process stands deep in a directory");
    expect(SYS2(82, ustr("/tmp/w"), ustr(longer)) == -VIBEOS_ENAMETOOLONG && SYS2(79, cwd, 1024) > 0 &&
               strcmp((const char *)kf_uptr(cwd), deep) == 0,
           "a rename after which its place would not fit is refused, and it stands where it stood");
    expect(SYS2(82, ustr("/tmp/w"), ustr("/tmp/v")) == 0 && SYS2(79, cwd, 1024) > 0 &&
               strncmp((const char *)kf_uptr(cwd), "/tmp/v/aaa", 10) == 0,
           "one that fits is made, and it follows");
    (void)SYS1(80, ustr("/"));
    deep[5] = 'v';
    for (i = 0; i < 6u; i++) {
        (void)SYS1(84, ustr(deep));
        *strrchr(deep, '/') = 0;
    }
}

/* What L4 step 6's LTP run found. A process whose working directory is renamed
 * stands in it still (inotify02); a directory's own DELETE_SELF and MOVE_SELF
 * carry no IN_ISDIR, its other events do (inotify02, 04); /proc says inotify's
 * limits (inotify05, 06). */
static void t_inotify_ltp(void) {
    int me = fresh(87);   /* first: it empties the user arena the allocations below come from */
    uint64_t buf = kf_ualloc(4096), cwd = kf_ualloc(256);
    char rec[8][48], text[64];
    uint32_t ck[8], n;
    long in, got, fd;

    (void)me;
    expect(SYS2(83, ustr("/tmp/w"), 0755) == 0 && SYS1(80, ustr("/tmp/w")) == 0 &&
           SYS2(82, ustr("/tmp/w"), ustr("/tmp/w2")) == 0, "a process renames its own working directory");
    fd = tmp_open("x", 0x41, 0644);
    expect(fd >= 0 && tmp_size("/tmp/w2/x") == 0u && SYS2(79, cwd, 256) > 0 &&
           strcmp((const char *)kf_uptr(cwd), "/tmp/w2") == 0,
           "and stands in it still: a relative name is made there, and getcwd says the new name");
    (void)SYS1(3, (uint64_t)fd);

    in = SYS1(294, 0x800);
    expect(SYS3(254, (uint64_t)in, ustr("/tmp/w2"), 0x4 | 0x400 | 0x800) == 1, "a watch on the directory itself");
    (void)SYS2(90, ustr("/tmp/w2"), 0700);
    (void)SYS2(82, ustr("/tmp/w2"), ustr("/tmp/w3"));
    (void)SYS1(80, ustr("/"));
    (void)SYS1(87, ustr("/tmp/w3/x"));
    (void)SYS1(84, ustr("/tmp/w3"));
    got = SYS3(0, (uint64_t)in, buf, 4096);
    n = in_records(buf, got, rec, 8, ck);
    expect(n == 4 && strcmp(rec[0], "1 40000004 ") == 0 && strcmp(rec[1], "1 800 ") == 0 &&
           strcmp(rec[2], "1 400 ") == 0 && strcmp(rec[3], "1 8000 ") == 0,
           "ATTRIB with IN_ISDIR; MOVE_SELF and DELETE_SELF bare; then IGNORED");
    /* A directory and the directory inside it, watched by one instance: the
     * parent's record comes first (LTP's inotify10). */
    expect(SYS2(83, ustr("/tmp/p"), 0755) == 0 && SYS2(83, ustr("/tmp/p/c"), 0755) == 0 &&
           SYS3(254, (uint64_t)in, ustr("/tmp/p"), 0x4) == 2 && SYS3(254, (uint64_t)in, ustr("/tmp/p/c"), 0x4) == 3 &&
           SYS2(90, ustr("/tmp/p/c"), 0700) == 0, "a directory and its child, both watched");
    got = SYS3(0, (uint64_t)in, buf, 4096);
    n = in_records(buf, got, rec, 8, ck);
    expect(n == 2 && strcmp(rec[0], "2 40000004 c") == 0 && strcmp(rec[1], "3 40000004 ") == 0,
           "the parent's record, named, before the child's own");
    expect(read_whole("/proc/sys/fs/inotify/max_queued_events", text, sizeof(text)) > 0 &&
           strcmp(text, "31\n") == 0,
           "/proc/sys/fs/inotify/max_queued_events: what a queue holds before its overflow record");
    (void)SYS1(3, (uint64_t)in);
    {
        /* A process's share of instances and of watches (external review,
         * 2026-10-07): past it EMFILE and ENOSPC, as Linux's per-user limits
         * answer, and another process still gets its own. */
        long i1 = SYS1(294, 0), i2 = 0, w = 0, other_in;
        char p[32];
        uint32_t k, made = 0;
        int other = kf_spawn(407, 407);

        for (k = 1; k < 20u && i2 >= 0; k++) {
            i2 = SYS1(294, 0);
        }
        expect(i1 >= 0 && k == 9u && i2 == -VIBEOS_EMFILE, "a ninth instance is past one process's share: EMFILE");
        (void)SYS2(83, ustr("/tmp/iw"), 0755);
        for (k = 0; k < 300u && w >= 0; k++) {
            snprintf(p, sizeof(p), "/tmp/iw/%u", k);
            (void)SYS1(3, (uint64_t)tmp_open(p, 0x41, 0644));
            w = SYS3(254, (uint64_t)i1, ustr(p), 0x4);
            made += w >= 0;
        }
        expect(w == -VIBEOS_ENOSPC && made == 256u, "and watches stop at its share: ENOSPC");
        kf_set_current(other);
        other_in = SYS1(294, 0);
        expect(other_in >= 0 && SYS3(254, (uint64_t)other_in, ustr("/tmp/iw/0"), 0x4) >= 0,
               "while another process makes an instance and a watch of its own");
        (void)SYS1(3, (uint64_t)other_in);
        kf_set_current(me);
        (void)SYS1(3, (uint64_t)i1);
        (void)SYS1(3, (uint64_t)i2);
    }
}

/* ---- L4 step 7: setsockopt and shutdown, as far as httpd and nc go -------------- */
/* ---- L5 step 1: the BSD calls on IP sockets -------------------------------------- */

/* A struct sockaddr_in at `u` for `ip`:`port`, host order in, network order out. */
static void put_sin(uint64_t u, uint32_t ip, uint16_t port) {
    uint8_t *s = (uint8_t *)kf_uptr(u);

    memset(s, 0, 16);
    s[0] = 2;
    s[2] = (uint8_t)(port >> 8); s[3] = (uint8_t)port;
    s[4] = (uint8_t)(ip >> 24); s[5] = (uint8_t)(ip >> 16); s[6] = (uint8_t)(ip >> 8); s[7] = (uint8_t)ip;
}

static uint16_t sin_port(uint64_t u) {
    const uint8_t *s = (const uint8_t *)kf_uptr(u);
    return (uint16_t)((s[2] << 8) | s[3]);
}

/* A raw ICMP socket, as BusyBox's ping uses one, and what ifconfig asks (M-331). */
static void t_sock_icmp(void) {
    int me = fresh(88);
    uint64_t sa = kf_ualloc(16), out = kf_ualloc(16), lenp = kf_ualloc(4), buf = kf_ualloc(128), ifr = kf_ualloc(80),
             ifc = kf_ualloc(16);
    uint8_t *b = (uint8_t *)kf_uptr(buf);
    linux_sockaddr_in_t *a = (linux_sockaddr_in_t *)kf_uptr(sa);
    linux_ifreq_t *q = (linux_ifreq_t *)kf_uptr(ifr);
    linux_ifconf_t *c = (linux_ifconf_t *)kf_uptr(ifc);
    /* An echo request, id 7 seq 1, with its checksum. */
    static const uint8_t echo[8] = {8, 0, 0xF7, 0xF7, 0, 7, 0, 1};
    long s;

    kf_net_up(0x0A00020Fu, 0x0A000202u);
    ks_ps(me)->cred.euid = 1000u;
    expect(SYS3(41, 2, 3, 1) == -VIBEOS_EPERM, "a raw socket is the superuser's");
    ks_ps(me)->cred.euid = 0u;
    expect(SYS3(41, 2, 3, 17) == -VIBEOS_EPROTONOSUPPORT, "and ICMP's only");
    s = SYS3(41, 2, 3 | 0x800, 1);
    *(int32_t *)kf_uptr(lenp) = 4;
    expect(s >= 0 && SYS5(55, (uint64_t)s, 1, 3 /* SO_TYPE */, out, lenp) == 0 && *(int32_t *)kf_uptr(out) == 3 &&
           SYS5(55, (uint64_t)s, 1, 38 /* SO_PROTOCOL */, out, lenp) == 0 && *(int32_t *)kf_uptr(out) == 1,
           "its type is SOCK_RAW and its protocol ICMP");
    memset(a, 0, sizeof(*a));
    a->sin_family = 2;
    a->sin_addr = 0x0100007Fu;
    memcpy(b, echo, sizeof(echo));
    expect(SYS6(44, (uint64_t)s, buf, 8, 0, sa, 16) == 8, "an echo request goes as it was written");
    vibeos_inet_poll(ks_net(), 1);
    vibeos_inet_poll(ks_net(), 2);
    *(int32_t *)kf_uptr(lenp) = 16;
    memset(a, 0, sizeof(*a));
    expect(SYS6(45, (uint64_t)s, buf, 128, 0, sa, lenp) == 28 && b[0] == 0x45 && b[9] == 1 && b[20] == 8,
           "the socket hears the request, the IP header first");
    expect(SYS6(45, (uint64_t)s, buf, 128, 0, sa, lenp) == 28 && b[20] == 0 && b[25] == 7 && b[27] == 1 &&
           a->sin_addr == 0x0100007Fu && a->sin_port == 0u, "and the answer to it, from whom it was");
    expect(SYS6(45, (uint64_t)s, buf, 128, 0, sa, lenp) == -VIBEOS_EAGAIN, "and nothing twice");
    a->sin_family = 2;
    a->sin_addr = 0x0202000Au;
    memcpy(b, echo, sizeof(echo));
    expect(SYS3(42, (uint64_t)s, sa, 16) == 0, "it connects to a peer");
    a->sin_addr = 0x0100007Fu;
    expect(SYS6(44, (uint64_t)s, buf, 8, 0, sa, 16) == 8, "and sends to another");
    vibeos_inet_poll(ks_net(), 3);
    vibeos_inet_poll(ks_net(), 4);
    expect(SYS6(45, (uint64_t)s, buf, 128, 0, 0, 0) == -VIBEOS_EAGAIN, "whose answers it does not hear");

    c->len = 80;
    c->req = ifr;
    expect(SYS3(16, (uint64_t)s, 0x8912, ifc) == 0 && c->len == 80 && !strcmp(q[0].name, "lo") &&
           q[0].u.addr.sin_addr == 0x0100007Fu && !strcmp(q[1].name, "eth0") &&
           q[1].u.addr.sin_addr == 0x0F02000Au, "SIOCGIFCONF: both interfaces and their addresses");
    c->len = 79;
    expect(SYS3(16, (uint64_t)s, 0x8912, ifc) == 0 && c->len == 40, "only the records that fit whole");
    c->req = 0;
    expect(SYS3(16, (uint64_t)s, 0x8912, ifc) == 0 && c->len == 80, "with no buffer, the room they need");
    strcpy(q->name, "eth0");
    expect(SYS3(16, (uint64_t)s, 0x8913, ifr) == 0 && q->u.flags == (1 | 2 | 0x40), "eth0 is up, running, and has a broadcast");
    expect(SYS3(16, (uint64_t)s, 0x891B, ifr) == 0 && q->u.addr.sin_addr == 0x00FFFFFFu, "its mask");
    expect(SYS3(16, (uint64_t)s, 0x8919, ifr) == 0 && q->u.addr.sin_addr == 0xFF02000Au, "its broadcast address");
    expect(SYS3(16, (uint64_t)s, 0x8921, ifr) == 0 && q->u.value == 1500, "its mtu");
    expect(SYS3(16, (uint64_t)s, 0x8927, ifr) == 0 && q->u.hw.family == 1 && q->u.hw.data[0] == 0x52 &&
           q->u.hw.data[5] == 0x56, "its hardware address");
    expect(SYS3(16, (uint64_t)s, 0x8933, ifr) == 0 && q->u.value == 2 &&
           SYS3(16, (uint64_t)s, 0x8910, ifr) == 0 && !strcmp(q->name, "eth0"), "its number, and its name by it");
    strcpy(q->name, "eth");
    expect(SYS3(16, (uint64_t)s, 0x8913, ifr) == -VIBEOS_ENODEV, "no such interface");
    expect(SYS3(16, (uint64_t)s, 0x8913, 0x1000) == -VIBEOS_EFAULT, "nor an address outside the program");
    kf_net_up(0, 0x0A000202u);
    strcpy(q->name, "eth0");
    expect(SYS3(16, (uint64_t)s, 0x8915, ifr) == -VIBEOS_EADDRNOTAVAIL, "before a lease it has no address");
}

static void t_sock_bsd(void) {
    int me = fresh(88);   /* first: it empties the user arena the allocations below come from */
    uint64_t sa = kf_ualloc(16), out = kf_ualloc(32), lenp = kf_ualloc(4), val = kf_ualloc(16), buf = kf_ualloc(64);
    uint64_t mh = kf_ualloc(sizeof(linux_msghdr_t)), iov = kf_ualloc(32), vec = kf_ualloc(2 * sizeof(linux_mmsghdr_t));
    int32_t *len = (int32_t *)kf_uptr(lenp), *v = (int32_t *)kf_uptr(val);
    long u1, u2, t1, t2, l;

    (void)me;
    kf_net_up(0x0A00020Fu, 0x0A000202u);
    expect(SYS3(41, 2, 2 | 0x800 | 0x80000 /* SOCK_NONBLOCK|SOCK_CLOEXEC */, 0) >= 0 &&
           SYS3(41, 2, 1, 17 /* UDP for a stream */) == -VIBEOS_EPROTONOSUPPORT &&
           SYS3(41, 2, 1 | 0x10000, 0) == -VIBEOS_EINVAL && SYS3(41, 2, 5 /* SEQPACKET */, 0) == -VIBEOS_ESOCKTNOSUPPORT,
           "socket: the type's flags; a protocol of the wrong kind; an unknown flag; a type IP has not");

    /* bind: the length, the family, a port nobody else holds, once. */
    u1 = SYS3(41, 2, 2, 0);
    u2 = SYS3(41, 2, 2, 0);
    put_sin(sa, 0, 5000);
    expect(SYS3(49, (uint64_t)u1, sa, 8) == -VIBEOS_EINVAL && SYS3(49, (uint64_t)u1, sa, 16) == 0 &&
           SYS3(49, (uint64_t)u1, sa, 16) == -VIBEOS_EINVAL && SYS3(49, (uint64_t)u2, sa, 16) == -VIBEOS_EADDRINUSE,
           "bind: a short address EINVAL; bound once; again EINVAL; another on the port EADDRINUSE");
    put_sin(sa, 0x01020304u, 5001);
    expect(SYS3(49, (uint64_t)u2, sa, 16) == -VIBEOS_EADDRNOTAVAIL, "an address this machine does not have");
    put_sin(sa, 0, 0);
    *len = 16;
    expect(SYS3(49, (uint64_t)u2, sa, 16) == 0 && SYS3(51, (uint64_t)u2, out, lenp) == 0 && *len == 16 &&
           sin_port(out) >= 49152u, "port 0 is one of the stack's own, and getsockname says which");
    *len = 4;
    expect(SYS3(51, (uint64_t)u1, out, lenp) == 0 && *len == 16, "a short length gets what fits, and the real one");
    expect(SYS3(52, (uint64_t)u1, out, lenp) == -VIBEOS_ENOTCONN, "getpeername of a socket with no peer");

    /* listen binds what nobody bound (L4's epoll_wait05). */
    l = SYS3(41, 2, 1, 0);
    *len = 16;
    expect(SYS2(50, (uint64_t)l, 4) == 0 && SYS3(51, (uint64_t)l, out, lenp) == 0 && sin_port(out) >= 49152u &&
           SYS2(50, (uint64_t)u1, 4) == -VIBEOS_EOPNOTSUPP,
           "listen on an unbound stream picks a port; a datagram socket does not listen");
    expect(SYS4(288, (uint64_t)l, 0, 0, 1) == -VIBEOS_EINVAL, "accept4: an unknown flag EINVAL");

    /* Options, as Linux reports them. */
    *len = 4;
    expect(SYS5(55, (uint64_t)u1, 1, 3 /* SO_TYPE */, val, lenp) == 0 && *v == 2 && *len == 4,
           "SO_TYPE of a datagram socket is SOCK_DGRAM");
    *len = 4;
    expect(SYS5(55, (uint64_t)l, 1, 30 /* SO_ACCEPTCONN */, val, lenp) == 0 && *v == 1, "a listener says so");
    *v = 1000;
    *len = 4;
    expect(SYS5(54, (uint64_t)u1, 1, 8 /* SO_RCVBUF */, val, 4) == 0 && SYS5(55, (uint64_t)u1, 1, 8, val, lenp) == 0 &&
           *v == 2304, "SO_RCVBUF is never below its floor");
    *v = 5000;
    *len = 4;
    expect(SYS5(54, (uint64_t)u1, 1, 7 /* SO_SNDBUF */, val, 4) == 0 && SYS5(55, (uint64_t)u1, 1, 7, val, lenp) == 0 &&
           *v == 10000, "SO_SNDBUF is doubled, for the kernel's bookkeeping, as Linux reports it");
    *len = 4;
    expect(SYS5(55, (uint64_t)u1, 1, 39 /* SO_DOMAIN */, val, lenp) == 0 && *v == 2 &&
           SYS5(55, (uint64_t)u1, 1, 38 /* SO_PROTOCOL */, val, lenp) == 0 && *v == 17, "SO_DOMAIN and SO_PROTOCOL");
    v[0] = 1; v[1] = 7;
    *len = 8;
    expect(SYS5(54, (uint64_t)u1, 1, 13 /* SO_LINGER */, val, 8) == 0 && SYS5(55, (uint64_t)u1, 1, 13, val, lenp) == 0 &&
           v[0] == 1 && v[1] == 7 && *len == 8, "SO_LINGER round trip");
    *len = -1;
    expect(SYS5(55, (uint64_t)u1, 1, 3, val, lenp) == -VIBEOS_EINVAL && SYS5(54, (uint64_t)u1, 1, 3, val, 4) == -VIBEOS_ENOPROTOOPT &&
           SYS5(54, (uint64_t)u1, 1, 2, val, 2) == -VIBEOS_EINVAL && SYS5(55, (uint64_t)u1, 6, 1, val, lenp) == -VIBEOS_EINVAL,
           "a negative length EINVAL; SO_TYPE cannot be set; a short value EINVAL");
    *len = 4;
    expect(SYS5(55, (uint64_t)u1, 6, 1 /* TCP_NODELAY */, val, lenp) == -VIBEOS_EOPNOTSUPP &&
           SYS5(54, (uint64_t)u1, 6, 1, val, 4) == -VIBEOS_ENOPROTOOPT,
           "TCP_NODELAY is not a datagram socket's: IP asked for a level it has not - EOPNOTSUPP to get, ENOPROTOOPT to set");
    {
        int64_t *tv = (int64_t *)kf_uptr(val);

        tv[0] = 0; tv[1] = 2000000;   /* 2 s, past the microsecond count */
        expect(SYS5(54, (uint64_t)u1, 1, 20 /* SO_RCVTIMEO */, val, 16) == -VIBEOS_EDOM, "a timeout's usec past a second is EDOM");
        tv[0] = 0; tv[1] = 50000;     /* 50 ms */
        expect(SYS5(54, (uint64_t)u1, 1, 20, val, 16) == 0, "SO_RCVTIMEO 50 ms");
        {
            uint64_t t0 = ks_ticks();
            kf_outcome_t how = KF_RETURNED;
            long n = sys(45, (uint64_t)u1, buf, 64, 0, 0, 0, &how);

            expect(how == KF_RETURNED && n == -VIBEOS_EAGAIN && ks_ticks() - t0 >= 5u * ks_hz() / 100u,
                   "a receive with nothing to read gives up after the timeout with EAGAIN");
        }
    }

    /* A datagram: PEEK leaves it, TRUNC says its length, the sender is named. */
    kf_net_deliver_udp(0x0A000202u, 9999, 5000, "datagram!", 9);
    *len = 16;
    expect(SYS6(45, (uint64_t)u1, buf, 4, 2 /* MSG_PEEK */, out, lenp) == 4 && sin_port(out) == 9999 &&
           SYS6(45, (uint64_t)u1, buf, 4, 0x20 /* MSG_TRUNC */, 0, 0) == 9 &&
           SYS6(45, (uint64_t)u1, buf, 4, 0x40, 0, 0) == -VIBEOS_EAGAIN,
           "MSG_PEEK reads and leaves; MSG_TRUNC says the whole length; then it is gone");
    /* The queue read from its head (#83): thirty datagrams, twenty read, fifteen
     * more - which no longer fit past the end, so what is left moves down -
     * and every one of the twenty-five left comes out in order, intact. */
    {
        char d[100];
        int k, good = 1;

        for (k = 0; k < 45; k++) {
            if (k == 30) {
                int r;

                for (r = 0; r < 20; r++) {
                    good &= SYS6(45, (uint64_t)u1, buf, 100, 0, 0, 0) == 100 &&
                            ((uint8_t *)kf_uptr(buf))[0] == (uint8_t)r && ((uint8_t *)kf_uptr(buf))[99] == (uint8_t)r;
                }
            }
            memset(d, k, sizeof(d));
            kf_net_deliver_udp(0x0A000202u, 9999, 5000, d, sizeof(d));
        }
        for (k = 20; k < 45; k++) {
            good &= SYS6(45, (uint64_t)u1, buf, 100, 0, 0, 0) == 100 &&
                    ((uint8_t *)kf_uptr(buf))[0] == (uint8_t)k && ((uint8_t *)kf_uptr(buf))[99] == (uint8_t)k;
        }
        expect(good && SYS6(45, (uint64_t)u1, buf, 100, 0x40, 0, 0) == -VIBEOS_EAGAIN,
               "a queue read from its head and moved down when full gives every datagram back in order");
    }
    kf_net_deliver_udp(0x0A000202u, 9999, 5000, "two parts", 9);
    {
        linux_msghdr_t *h = (linux_msghdr_t *)kf_uptr(mh);
        uint64_t *io = (uint64_t *)kf_uptr(iov);

        memset(h, 0, sizeof(*h));
        io[0] = buf; io[1] = 3; io[2] = buf + 32; io[3] = 3;
        h->msg_name = out;
        h->msg_namelen = 16;
        h->msg_iov = iov;
        h->msg_iovlen = 2;
        expect(SYS3(47, (uint64_t)u1, mh, 0) == 6 && memcmp(kf_uptr(buf), "two", 3) == 0 &&
               memcmp(kf_uptr(buf + 32), " pa", 3) == 0 && (h->msg_flags & 0x20 /* MSG_TRUNC */) &&
               h->msg_namelen == 16 && sin_port(out) == 9999,
               "recvmsg scatters, says MSG_TRUNC, and names the sender");
        put_sin(out, 0x0A000202u, 7);
        memcpy(kf_uptr(buf), "abcdef", 6);
        h->msg_flags = 0;
        {
            uint32_t before = kf_net_udp_sent(0), last = 0;

            expect(SYS3(46, (uint64_t)u1, mh, 0) == 6 && kf_net_udp_sent(&last) == before + 1u && last == 6u,
                   "sendmsg gathers two iovecs into one datagram to the address it names");
        }
        /* sendmmsg: two messages, each length written beside it. */
        {
            linux_mmsghdr_t *mm = (linux_mmsghdr_t *)kf_uptr(vec);
            uint32_t before = kf_net_udp_sent(0);

            memset(mm, 0, 2 * sizeof(*mm));
            mm[0].msg_hdr = *h;
            mm[1].msg_hdr = *h;
            mm[1].msg_hdr.msg_iovlen = 1;
            expect(SYS4(307, (uint64_t)u1, vec, 2, 0) == 2 && mm[0].msg_len == 6u && mm[1].msg_len == 3u &&
                   kf_net_udp_sent(0) == before + 2u, "sendmmsg sends both and says each one's length");
        }
    }
    t1 = SYS3(41, 2, 1, 0);
    t2 = SYS3(41, 2, 1, 0);
    ks_id(me)->sig_pending = 0;
    expect(SYS3(44, (uint64_t)t1, buf, 1) == -VIBEOS_EPIPE && (ks_id(me)->sig_pending & (1ull << 13)),
           "a send on a stream nobody connected is EPIPE, with SIGPIPE");
    ks_id(me)->sig_pending = 0;
    expect(sys(44, (uint64_t)t2, buf, 1, 0x4000 /* MSG_NOSIGNAL */, 0, 0, 0) == -VIBEOS_EPIPE &&
           (ks_id(me)->sig_pending & (1ull << 13)) == 0,
           "a send on a stream nobody connected is EPIPE, and MSG_NOSIGNAL raises nothing");
    /* The orders LTP's run found, each checked against Linux first. */
    expect(SYS3(51, (uint64_t)u1, out, 0) == -VIBEOS_EFAULT, "getsockname with no length is EFAULT");
    *len = 16;
    expect(SYS3(43, (uint64_t)t1, 0x10, lenp) == -VIBEOS_EINVAL && SYS3(43, (uint64_t)u1, 0, 0) == -VIBEOS_EOPNOTSUPP,
           "accept on a stream that does not listen is EINVAL before its bad buffer; on a datagram socket EOPNOTSUPP");
    {
        uint64_t *io = (uint64_t *)kf_uptr(iov);

        io[0] = buf; io[1] = ~0ull;
        expect(SYS3(19, (uint64_t)t1, iov, 1) == -VIBEOS_EINVAL && SYS3(20, (uint64_t)t1, iov, 1) == -VIBEOS_EINVAL,
               "readv and writev: a length negative as a size is EINVAL");
    }
    *v = 4096;
    *len = 4;
    expect(SYS5(54, (uint64_t)u1, 1, 32 /* SO_SNDBUFFORCE */, val, 4) == 0 &&
           SYS5(55, (uint64_t)u1, 1, 32, val, lenp) == -VIBEOS_ENOPROTOOPT,
           "SO_SNDBUFFORCE: the superuser sets it, nobody reads it");
    expect(kf_lock_imbalance() == 0, "the BSD calls released every lock they took");
}

/* Socket options the review found answering otherwise than Linux 5.15, each
 * measured there first (#47, #56, #58, #61, #68). */
static void t_sockopt_linux(void) {
    uint64_t sa = 0, val = 0, lenp = 0;
    int32_t *v, *len;
    int64_t *tv;
    long u, d;

    (void)fresh(91);
    sa = kf_ualloc(16);
    val = kf_ualloc(16);
    lenp = kf_ualloc(4);
    v = (int32_t *)kf_uptr(val);
    tv = (int64_t *)kf_uptr(val);
    len = (int32_t *)kf_uptr(lenp);
    kf_net_up(0x0A00020Fu, 0x0A000202u);
    u = SYS3(41, 2, 2, 0);
    put_sin(sa, 0xFFFFFFFFu, 9);
    *v = 1;
    expect(SYS3(42, (uint64_t)u, sa, 16) == -VIBEOS_EACCES &&
               SYS5(54, (uint64_t)u, 1, 6 /* SO_BROADCAST */, val, 4) == 0 && SYS3(42, (uint64_t)u, sa, 16) == 0,
           "connect to the broadcast address asks for SO_BROADCAST (#61)");
    /* The card full (#121): waited for, or EAGAIN for who may not wait. */
    {
        uint32_t sent = kf_net_udp_sent(0);
        uint64_t t0 = ks_ticks();

        kf_net_refuse(3);
        expect(SYS3(1, (uint64_t)u, val, 4) == 4 && kf_net_udp_sent(0) == sent + 1u && ks_ticks() - t0 >= 3u,
               "a datagram waits for the card to have room, and goes once");
        kf_net_refuse(1);
        expect(SYS6(44, (uint64_t)u, val, 4, 0x40 /* MSG_DONTWAIT */, 0, 0) == -VIBEOS_EAGAIN &&
                   kf_net_udp_sent(0) == sent + 1u,
               "or is EAGAIN");
        kf_net_refuse(0);
    }
    d = SYS3(41, 1 /* AF_UNIX */, 2, 0);
    *v = 1;
    *len = 4;
    expect(SYS5(54, (uint64_t)u, 0, 11 /* IP_RECVERR */, val, 4) == 0 && (*v = 0) == 0 &&
               SYS5(55, (uint64_t)u, 0, 11, val, lenp) == 0 && *v == 1 &&
               SYS5(54, (uint64_t)d, 0, 11, val, 4) == -VIBEOS_EOPNOTSUPP,
           "IP_RECVERR, which glibc's resolver will not ask a server without (M-331)");
    d = SYS3(41, 2, 2, 0);
    *v = 1;
    put_sin(sa, 0x08080808u, 9);
    expect(SYS5(54, (uint64_t)d, 1, 5 /* SO_DONTROUTE */, val, 4) == 0 &&
               SYS6(44, (uint64_t)d, ustr("x"), 1, 0, sa, 16) == -VIBEOS_ENETUNREACH &&
               SYS3(42, (uint64_t)d, sa, 16) == -VIBEOS_ENETUNREACH,
           "SO_DONTROUTE: a peer past the gateway is unreachable (#68)");
    put_sin(sa, 0x0A000202u, 9);
    expect(SYS6(44, (uint64_t)d, ustr("x"), 1, 0, sa, 16) == 1, "and one on the network is not");
    *v = 1 << 30;
    *len = 4;
    expect(SYS5(54, (uint64_t)d, 1, 33 /* SO_RCVBUFFORCE */, val, 4) == 0 &&
               SYS5(55, (uint64_t)d, 1, 8 /* SO_RCVBUF */, val, lenp) == 0 && *v == 2147483646,
           "SO_RCVBUFFORCE goes past the cap, doubled to INT_MAX - 1 as on Linux (#56)");
    tv[0] = 184467440738ll;   /* times a million times 100 Hz, just past 2^64 */
    tv[1] = 0;
    *len = 16;
    expect(SYS5(54, (uint64_t)d, 1, 20 /* SO_RCVTIMEO */, val, 16) == 0 &&
               SYS5(55, (uint64_t)d, 1, 20, val, lenp) == 0 && tv[0] > 1000000000ll,
           "a timeout too long to count in ticks stays long, not whatever it wrapped to (#47)");
    expect(SYS2(1000, 1, 0) == -VIBEOS_EINVAL,
           "netctl: a ping that cannot start says so, not the last one's answer (#51)");
    *v = 1;
    expect(SYS1(105, 1000) == 0 && SYS5(54, (uint64_t)d, 1, 1 /* SO_DEBUG */, val, 4) == -VIBEOS_EACCES,
           "SO_DEBUG on is the superuser's (#58)");
    *v = 0;
    expect(SYS5(54, (uint64_t)d, 1, 1, val, 4) == 0, "and off is anybody's");
    expect(kf_lock_imbalance() == 0, "the option calls released every lock they took");
}

/* ---- L5: loopback -------------------------------------------------------------------- */

/* A process talking to itself over TCP and UDP through 127.0.0.1, as every
 * LTP socket test does. The packets are delivered as each call lets go of the
 * stack. */
static void t_loopback(void) {
    int me = fresh(90);   /* first: it empties the user arena the allocations below come from */
    uint64_t sa = kf_ualloc(16), out = kf_ualloc(16), lenp = kf_ualloc(4), buf = kf_ualloc(64);
    int32_t *len = (int32_t *)kf_uptr(lenp);
    const uint8_t *o = (const uint8_t *)kf_uptr(out);
    long l, c, a, u1, u2;
    uint64_t began;
    uint32_t wakes;

    (void)me;
    kf_net_up(0x0A00020Fu, 0x0A000202u);
    began = ks_ticks();
    l = SYS3(41, 2, 1, 0);
    put_sin(sa, 0x7F000001u, 6000);
    expect(SYS3(49, (uint64_t)l, sa, 16) == 0 && SYS2(50, (uint64_t)l, 4) == 0, "a listener on 127.0.0.1");
    c = SYS3(41, 2, 1, 0);
    expect(SYS3(42, (uint64_t)c, sa, 16) == 0, "connect to it completes the handshake over loopback");
    *len = 16;
    a = SYS3(43, (uint64_t)l, out, lenp);
    expect(a >= 0 && *len == 16 && o[4] == 127 && o[5] == 0 && o[6] == 0 && o[7] == 1,
           "accept takes it, from 127.0.0.1");
    expect(SYS3(1, (uint64_t)c, ustr("loop"), 4) == 4 && SYS3(0, (uint64_t)a, buf, 64) == 4 &&
           memcmp(kf_uptr(buf), "loop", 4) == 0, "bytes cross a loopback connection");
    expect(ks_ticks() == began, "connected, accepted and read without waiting for a tick (M-346)");
    *len = 16;
    expect(SYS3(51, (uint64_t)c, out, lenp) == 0 && o[4] == 127 && o[7] == 1,
           "the client's own name is 127.0.0.1, where its packets leave from");
    /* A stream: written in pieces faster than it is read, so the transmit
     * buffer is acknowledged part by part and appended to past its end, and
     * the receive buffer read in pieces (#81, #140) - every byte across, in
     * order. Neither side blocks: MSG_DONTWAIT both ways. */
    {
        uint64_t wb = kf_ualloc(1500), rb = kf_ualloc(700);
        uint32_t sent = 0, got = 0, rounds = 0, k;
        int good = 1;

        while (got < 12000u && rounds++ < 2000u && good) {
            if (sent < 12000u) {
                uint32_t want = 12000u - sent < 1500u ? 12000u - sent : 1500u;
                long w;

                for (k = 0; k < want; k++) {
                    ((uint8_t *)kf_uptr(wb))[k] = (uint8_t)((sent + k) * 7u);
                }
                w = SYS6(44, (uint64_t)c, wb, want, 0x40, 0, 0);
                if (w > 0) {
                    sent += (uint32_t)w;
                }
            }
            {
                long r = SYS6(45, (uint64_t)a, rb, 700, 0x40, 0, 0);

                for (k = 0; r > 0 && k < (uint32_t)r; k++) {
                    good &= ((uint8_t *)kf_uptr(rb))[k] == (uint8_t)((got + k) * 7u);
                }
                if (r > 0) {
                    got += (uint32_t)r;
                } else {
                    /* Let the clock move, as a blocking read would. */
                    uint64_t ts = kf_ualloc(16);

                    ((int64_t *)kf_uptr(ts))[0] = 0;
                    ((int64_t *)kf_uptr(ts))[1] = 10000000;
                    (void)SYS2(35, ts, 0);
                }
            }
        }
        expect(good && got == 12000u, "a stream written faster than read crosses in order, every byte");
    }
    put_sin(sa, 0x7F000001u, 6001);
    {
        /* At once, not after the SYN's retries ran out - which also ends as
         * ECONNREFUSED, so the time is what tells a reset from a timeout. */
        uint64_t t0 = ks_ticks();

        expect(SYS3(42, (uint64_t)SYS3(41, 2, 1, 0), sa, 16) == -VIBEOS_ECONNREFUSED && ks_ticks() - t0 < 10u,
               "a port nobody listens on answers with a reset: ECONNREFUSED, at once");
    }
    put_sin(sa, 0, 6000);
    expect(SYS3(42, (uint64_t)SYS3(41, 2, 1, 0), sa, 16) == 0, "0.0.0.0 as a destination is this machine");

    u1 = SYS3(41, 2, 2, 0);
    u2 = SYS3(41, 2, 2, 0);
    put_sin(sa, 0x7F000001u, 6002);
    wakes = kf_wakes();
    expect(SYS3(49, (uint64_t)u1, sa, 16) == 0 && SYS6(44, (uint64_t)u2, ustr("dgram"), 5, 0, sa, 16) == 5,
           "a datagram to 127.0.0.1");
    expect(kf_wakes() != wakes, "whoever waits for it is woken (M-346)");
    *len = 16;
    expect(SYS6(45, (uint64_t)u1, buf, 64, 0, out, lenp) == 5 && o[4] == 127 && o[7] == 1,
           "arrives, from 127.0.0.1");
    /* A half-closed connection keeps its slot until its owner closes it: nc -l
     * shuts its side at once and reads what the peer sends, and if that came
     * to TIME_WAIT more than four seconds before the read, the stack used to
     * reclaim the slot under the open descriptor (sock_fd_aba, data lost). */
    {
        uint64_t ts = kf_ualloc(16);
        int64_t *t = (int64_t *)kf_uptr(ts);
        uint64_t aba = ks_net()->sock_fd_aba;

        expect(SYS2(48, (uint64_t)c, 1 /* SHUT_WR */) == 0 && SYS3(0, (uint64_t)a, buf, 64) == 0,
               "the client's SHUT_WR is the server's end of the stream");
        expect(SYS3(1, (uint64_t)a, ustr("late"), 4) == 4 && SYS1(3, (uint64_t)a) == 0,
               "the server answers and closes");
        t[0] = 6; t[1] = 0;
        (void)SYS2(35, ts, 0);   /* six seconds: past the reclaim deadline */
        expect(SYS3(0, (uint64_t)c, buf, 64) == 4 && memcmp(kf_uptr(buf), "late", 4) == 0 &&
               SYS3(0, (uint64_t)c, buf, 64) == 0 && ks_net()->sock_fd_aba == aba,
               "and the half-closed client still reads it long after TIME_WAIT: the slot waits for close");
        expect(SYS1(3, (uint64_t)c) == 0, "whose close lets it go");
    }
    expect(kf_lock_imbalance() == 0, "loopback released every lock it took");
}

/* ---- L5 steps 2 and 3: local sockets ------------------------------------------------ */

static void put_sun(uint64_t u, const char *path, uint32_t n) {
    uint8_t *s = (uint8_t *)kf_uptr(u);

    memset(s, 0, 110);
    s[0] = 1;
    memcpy(s + 2, path, n);
}

/* A read with nothing there, and a change that comes between its look and its
 * wait: it looks again at once, and only then waits (M-346). A mark taken
 * after the look would have slept through the change. */
static int looks_twice(long fd, uint64_t buf) {
    kf_outcome_t how = KF_RETURNED;
    uint32_t cut = kf_waits_cut();

    kf_wake_after_look();
    (void)sys(0, (uint64_t)fd, buf, 8, 0, 0, 0, &how);
    return how == KF_BLOCKED && kf_waits_cut() - cut == 1u;
}

static void t_wait_for_change(void) {
    uint64_t fds, buf, sa;
    int32_t *p;
    kf_outcome_t how = KF_RETURNED;
    long srv, c1, c2, m;
    uint32_t wakes;

    (void)fresh(88);
    fds = kf_ualloc(8);
    buf = kf_ualloc(64);
    sa = kf_ualloc(110);
    p = (int32_t *)kf_uptr(fds);

    expect(SYS2(293, fds, 0) == 0 && looks_twice(p[0], buf), "a pipe's reader does not sleep through a write");
    expect(looks_twice(SYS2(290, 0, 0), buf), "nor an eventfd's");
    expect(SYS4(53, 1, 1, 0, fds) == 0 && looks_twice(p[1], buf), "nor a local stream's");
    expect(SYS4(53, 1, 2, 0, fds) == 0 && looks_twice(p[1], buf), "nor a local datagram's");
    m = SYS2(2, ustr("/dev/ptmx"), 2);
    expect(m >= 0 && looks_twice(m, buf), "nor a terminal's master");
    srv = SYS3(41, 1, 1, 0);
    c1 = SYS3(41, 1, 1, 0);
    c2 = SYS3(41, 1, 1, 0);
    put_sun(sa, "\0wait", 5);
    expect(SYS3(49, (uint64_t)srv, sa, 7) == 0 && SYS2(50, (uint64_t)srv, 1) == 0 &&
           SYS3(42, (uint64_t)c1, sa, 7) == 0, "a backlog of one, and one in it");
    (void)sys(42, (uint64_t)c2, sa, 7, 0, 0, 0, &how);
    wakes = kf_wakes();
    expect(how == KF_BLOCKED && SYS3(43, (uint64_t)srv, 0, 0) >= 0 && kf_wakes() != wakes,
           "a connect waits for a place, and accept says there is one");
    expect(SYS3(436, 3, ~0ull, 0) == 0 && kf_lock_imbalance() == 0, "all closed, and every lock released");
}

static void t_unix(void) {
    int me = fresh(89);   /* first: it empties the user arena the allocations below come from */
    uint64_t sv = kf_ualloc(8), buf = kf_ualloc(64), sa = kf_ualloc(110), out = kf_ualloc(110), lenp = kf_ualloc(4);
    uint64_t pf = kf_ualloc(sizeof(linux_pollfd_t)), val = kf_ualloc(16), mh = kf_ualloc(sizeof(linux_msghdr_t));
    uint64_t iov = kf_ualloc(16), ctl = kf_ualloc(64), pipe = kf_ualloc(8);
    int32_t *p = (int32_t *)kf_uptr(sv), *len = (int32_t *)kf_uptr(lenp);
    linux_pollfd_t *q = (linux_pollfd_t *)kf_uptr(pf);
    long srv, cli, acc, d1, d2, r;
    kf_outcome_t how = KF_RETURNED;

    /* A stream pair: bytes each way, the end, poll. */
    expect(SYS4(53, 1, 1, 0, sv) == 0 && SYS3(1, (uint64_t)p[0], ustr("ping"), 4) == 4 &&
           SYS3(0, (uint64_t)p[1], buf, 64) == 4 && memcmp(kf_uptr(buf), "ping", 4) == 0,
           "socketpair: what one end writes the other reads");
    *len = 16;
    expect(SYS3(1, (uint64_t)p[0], ustr("y"), 1) == 1 && SYS6(45, (uint64_t)p[1], buf, 64, 0x2000 /* MSG_ERRQUEUE */, 0, 0) == -VIBEOS_EAGAIN &&
           SYS6(45, (uint64_t)p[1], buf, 64, 0, 0x10, lenp) == 1 && *len == 0,
           "MSG_ERRQUEUE finds nothing; a stream's recvfrom writes no source, so a bad one is no error");
    *len = -1;
    expect(SYS3(1, (uint64_t)p[0], ustr("z"), 1) == 1 && SYS6(45, (uint64_t)p[1], buf, 64, 0, out, lenp) == -VIBEOS_EINVAL,
           "but a negative length is EINVAL, a stream's too (LTP's recvfrom01)");
    (void)SYS3(0, (uint64_t)p[1], buf, 64);
    q->fd = p[1]; q->events = 1 | 4; q->revents = 0;
    expect(SYS3(7, pf, 1, 0) == 1 && q->revents == 4, "nothing to read, room to write");
    (void)sys(0, (uint64_t)p[1], buf, 64, 0, 0, 0, &how);
    expect(how == KF_BLOCKED, "a read with nothing there waits");
    /* The outcome too: an abandoned wait comes back as 0, which is also what
     * the end of a stream reads as (the first version of this check passed with
     * the peer never told). */
    expect(SYS2(48, (uint64_t)p[0], 1 /* SHUT_WR */) == 0 && sys(0, (uint64_t)p[1], buf, 64, 0, 0, 0, &how) == 0 &&
           how == KF_RETURNED, "the writer's SHUT_WR is the reader's end of the stream");
    *len = 110;
    expect(SYS3(52, (uint64_t)p[0], out, lenp) == 0 && *len == 2, "a pair's peer is unnamed: the family alone");
    {
        int32_t *c = (int32_t *)kf_uptr(val);

        *len = 12;
        expect(SYS5(55, (uint64_t)p[0], 1, 17 /* SO_PEERCRED */, val, lenp) == 0 && *len == 12 &&
               c[0] == 89 && c[1] == 0 && c[2] == 0, "SO_PEERCRED of a pair is the caller");
    }
    expect(SYS4(53, 2, 1, 0, sv) == -VIBEOS_EOPNOTSUPP, "an IP socket has no pair");
    *len = 4;
    expect(SYS5(55, (uint64_t)p[0], 6, 1, val, lenp) == -VIBEOS_EOPNOTSUPP &&
           SYS5(54, (uint64_t)p[0], 6, 1, val, 4) == -VIBEOS_EOPNOTSUPP,
           "a local socket has no level but SOL_SOCKET: EOPNOTSUPP both ways");

    /* A datagram pair keeps messages whole. */
    expect(SYS4(53, 1, 2, 0, sv) == 0 && SYS3(1, (uint64_t)p[0], ustr("one"), 3) == 3 &&
           SYS3(1, (uint64_t)p[0], ustr("three"), 5) == 5 && SYS3(0, (uint64_t)p[1], buf, 64) == 3 &&
           SYS6(45, (uint64_t)p[1], buf, 2, 0x20 /* MSG_TRUNC */, 0, 0) == 5 &&
           SYS6(45, (uint64_t)p[1], buf, 64, 0x40, 0, 0) == -VIBEOS_EAGAIN,
           "datagrams: one read is one message, a short buffer cuts it, MSG_TRUNC says its length");

    /* A named listener in /tmp: bind makes the node, connect and accept. */
    srv = SYS3(41, 1, 1, 0);
    put_sun(sa, "/tmp/ux.sock", 12);
    expect(SYS3(49, (uint64_t)srv, sa, 2 + 12 + 1) == 0 && tmp_mode("/tmp/ux.sock") >> 12 == 0xCu,
           "bind on a path makes a socket node");
    expect(SYS2(2, ustr("/tmp/ux.sock"), 0) == -VIBEOS_ENXIO, "which is connected to, not opened");
    d1 = SYS3(41, 1, 1, 0);
    expect(SYS3(49, (uint64_t)d1, sa, 15) == -VIBEOS_EADDRINUSE && SYS3(49, (uint64_t)srv, sa, 15) == -VIBEOS_EINVAL,
           "the name taken is EADDRINUSE; a bound socket binds no more");
    cli = SYS3(41, 1, 1, 0);
    expect(SYS3(42, (uint64_t)cli, sa, 15) == -VIBEOS_ECONNREFUSED, "nobody listening is ECONNREFUSED");
    expect(SYS2(50, (uint64_t)srv, 2) == 0 && SYS3(42, (uint64_t)cli, sa, 15) == 0, "listen, then connect");
    *len = 110;
    acc = SYS4(288, (uint64_t)srv, out, lenp, 0x800);
    expect(acc >= 0 && *len == 2 && SYS3(1, (uint64_t)cli, ustr("hi"), 2) == 2 && SYS3(0, (uint64_t)acc, buf, 64) == 2,
           "accept4 takes the connection, the client unnamed, and bytes cross");
    *len = 110;
    expect(SYS3(52, (uint64_t)cli, out, lenp) == 0 && *len == 15 && memcmp((char *)kf_uptr(out) + 2, "/tmp/ux.sock", 12) == 0,
           "the client's peer is the listener's path");
    expect(SYS3(0, (uint64_t)acc, buf, 64) == -VIBEOS_EAGAIN, "accept4's SOCK_NONBLOCK");
    put_sun(sa, "/tmp/none.sock", 14);
    expect(SYS3(42, (uint64_t)d1, sa, 17) == -VIBEOS_ENOENT, "a path that is not there is ENOENT");

    /* The abstract namespace. */
    d1 = SYS3(41, 1, 2, 0);
    d2 = SYS3(41, 1, 2, 0);
    put_sun(sa, "\0abstract", 9);
    expect(SYS3(49, (uint64_t)d1, sa, 11) == 0 && SYS6(44, (uint64_t)d2, ustr("hey"), 3, 0, sa, 11) == 3,
           "an abstract name is bound and sent to");
    *len = 110;
    r = SYS6(45, (uint64_t)d1, buf, 64, 0, out, lenp);
    expect(r == 3 && *len == 0, "and the datagram arrives, from an unnamed sender: a name of length 0");
    put_sun(sa, "", 0);
    *len = 110;
    expect(SYS3(49, (uint64_t)d2, sa, 2) == 0 && SYS3(51, (uint64_t)d2, out, lenp) == 0 && *len == 8 &&
           ((uint8_t *)kf_uptr(out))[2] == 0, "binding no name autobinds five hex digits in the abstract namespace");

    /* SCM_RIGHTS: a pipe's read end passed, and read through. */
    expect(SYS4(53, 1, 1, 0, sv) == 0 && SYS2(293, pipe, 0) == 0, "a pair and a pipe");
    {
        linux_msghdr_t *h = (linux_msghdr_t *)kf_uptr(mh);
        uint64_t *io = (uint64_t *)kf_uptr(iov);
        linux_cmsghdr_t *c = (linux_cmsghdr_t *)kf_uptr(ctl);
        int32_t *pp = (int32_t *)kf_uptr(pipe);
        long got;

        memset(h, 0, sizeof(*h));
        memcpy(kf_uptr(buf), "x", 1);
        io[0] = buf; io[1] = 1;
        h->msg_iov = iov;
        h->msg_iovlen = 1;
        c->cmsg_len = sizeof(*c) + 4;
        c->cmsg_level = 1;
        c->cmsg_type = 1;
        *(int32_t *)((uint8_t *)kf_uptr(ctl) + sizeof(*c)) = pp[0];
        h->msg_control = ctl;
        h->msg_controllen = 24;
        expect(SYS3(46, (uint64_t)p[0], mh, 0) == 1, "sendmsg with SCM_RIGHTS");
        (void)SYS1(3, (uint64_t)pp[0]);   /* the sender's descriptor goes; the description travels */
        memset(kf_uptr(ctl), 0, 64);
        h->msg_controllen = 64;
        h->msg_flags = 0;
        got = SYS3(47, (uint64_t)p[1], mh, 0x40000000 /* MSG_CMSG_CLOEXEC */);
        {
            int32_t fd = *(int32_t *)((uint8_t *)kf_uptr(ctl) + sizeof(*c));

            /* The number is the lowest free - the sender's own, which it closed. */
            expect(got == 1 && c->cmsg_level == 1 && c->cmsg_type == 1 && c->cmsg_len == sizeof(*c) + 4 &&
                   h->msg_controllen == 24 && fd >= 0,
                   "recvmsg installs the passed description in the receiver's table");
            expect(SYS3(1, (uint64_t)pp[1], ustr("through"), 7) == 7 && SYS3(0, (uint64_t)fd, buf, 64) == 7 &&
                   memcmp(kf_uptr(buf), "through", 7) == 0, "and reading it reads the pipe");
        }
        /* Rights with no room for them: given back, MSG_CTRUNC. */
        h->msg_control = ctl;
        h->msg_controllen = 24;
        c->cmsg_len = sizeof(*c) + 4;
        c->cmsg_level = 1;
        c->cmsg_type = 1;
        *(int32_t *)((uint8_t *)kf_uptr(ctl) + sizeof(*c)) = pp[1];
        expect(SYS3(46, (uint64_t)p[0], mh, 0) == 1, "rights again");
        h->msg_control = 0;
        h->msg_controllen = 0;
        h->msg_flags = 0;
        expect(SYS3(47, (uint64_t)p[1], mh, 0) == 1 && (h->msg_flags & 0x8 /* MSG_CTRUNC */),
               "a receiver with no control buffer: MSG_CTRUNC");
        /* M-099: a control buffer that is not there. The rights were installed
         * and the copy failed after, so they sat in the table under numbers
         * nobody was told. EFAULT now, and the lowest free number is the one it
         * was: nothing was left behind. */
        {
            long lowest = SYS1(32, 0);   /* dup: the lowest free number */

            (void)SYS1(3, (uint64_t)lowest);
            c->cmsg_len = sizeof(*c) + 4;
            c->cmsg_level = 1;
            c->cmsg_type = 1;
            *(int32_t *)((uint8_t *)kf_uptr(ctl) + sizeof(*c)) = pp[1];
            h->msg_control = ctl;
            h->msg_controllen = 24;
            expect(SYS3(46, (uint64_t)p[0], mh, 0) == 1, "rights once more");
            h->msg_control = 8;   /* no user memory there */
            h->msg_controllen = 24;
            expect(SYS3(47, (uint64_t)p[1], mh, 0) == -VIBEOS_EFAULT && SYS1(32, 0) == lowest,
                   "a control buffer that is not there: EFAULT, and no descriptor left in the table");
            (void)SYS1(3, (uint64_t)lowest);
            /* And one that was there when it was judged and is not when it is
             * written - a sibling's munmap in between (kf_fault): the
             * descriptors already installed are taken back. */
            h->msg_control = ctl;
            c->cmsg_len = sizeof(*c) + 4;
            c->cmsg_level = 1;
            c->cmsg_type = 1;
            *(int32_t *)((uint8_t *)kf_uptr(ctl) + sizeof(*c)) = pp[1];
            expect(SYS3(46, (uint64_t)p[0], mh, 0) == 1, "rights a last time");
            kf_fault(ctl, 64);
            expect(SYS3(47, (uint64_t)p[1], mh, 0) == -VIBEOS_EFAULT && SYS1(32, 0) == lowest,
                   "a control buffer gone between the judgement and the copy: the installed descriptors are taken back");
            kf_fault(0, 0);
            (void)SYS1(3, (uint64_t)lowest);
        }
        c->cmsg_level = 1;
        c->cmsg_type = 1;
        *(int32_t *)((uint8_t *)kf_uptr(ctl) + sizeof(*c)) = 77;
        h->msg_control = ctl;
        h->msg_controllen = 24;
        expect(SYS3(46, (uint64_t)p[0], mh, 0) == -VIBEOS_EBADF, "a descriptor that is not open is EBADF");
    }
    (void)me;
    expect(kf_lock_imbalance() == 0, "the local sockets released every lock they took");
}

static void t_sock_halfclose(void) {
    int me = fresh(86);   /* first: it empties the user arena the allocations below come from */
    uint64_t one = kf_ualloc(4);
    long s;

    (void)me;
    kf_net_up(0x0A00020Fu, 0x0A000202u);
    *(int32_t *)kf_uptr(one) = 1;
    s = SYS2(41, 2 /* AF_INET */, 1 /* SOCK_STREAM */);
    expect(s >= 0 && sys(54, (uint64_t)s, 1, 2 /* SO_REUSEADDR */, one, 4, 0, 0) == 0 &&
           sys(54, (uint64_t)s, 1, 9 /* SO_KEEPALIVE */, one, 4, 0, 0) == 0,
           "setsockopt: SO_REUSEADDR and SO_KEEPALIVE, as httpd and nc set them");
    expect(sys(54, (uint64_t)s, 1, 2, one, 2, 0, 0) == -VIBEOS_EINVAL &&
           sys(54, (uint64_t)s, 1, 2, 0x10, 4, 0, 0) == -VIBEOS_EFAULT &&
           sys(54, 99, 1, 2, one, 4, 0, 0) == -VIBEOS_EBADF &&
           sys(54, (uint64_t)SYS2(290, 0, 0), 1, 2, one, 4, 0, 0) == -VIBEOS_ENOTSOCK &&
           sys(54, (uint64_t)s, 1, 1234, one, 4, 0, 0) == -VIBEOS_ENOPROTOOPT,
           "a short value EINVAL, a bad one EFAULT, no descriptor EBADF, not a socket ENOTSOCK, another option ENOPROTOOPT");
    expect(SYS2(48, (uint64_t)s, 1 /* SHUT_WR */) == -VIBEOS_ENOTCONN && SYS2(48, (uint64_t)s, 3) == -VIBEOS_EINVAL &&
           SYS2(48, 99, 1) == -VIBEOS_EBADF,
           "shutdown: an unconnected socket ENOTCONN, a direction that is none EINVAL, no descriptor EBADF");
    /* A wait on a socket hears a signal, and a socket that may not block does
     * not wait: an httpd parked in accept could not be killed until this. */
    {
        uint64_t sa = kf_ualloc(16);
        uint8_t *a = (uint8_t *)kf_uptr(sa);
        long l = SYS2(41, 2, 1);

        memset(a, 0, 16);
        a[0] = 2;            /* AF_INET */
        a[2] = 0x1f; a[3] = 0x91;   /* port 8081 */
        expect(l >= 0 && SYS3(49, (uint64_t)l, sa, 16) == 0 && SYS2(50, (uint64_t)l, 1) == 0,
               "a listener with nobody waiting");
        (void)ks_signal_send(me, 15, 0);   /* SIGTERM, not blocked */
        expect(SYS3(43, (uint64_t)l, 0, 0) == -VIBEOS_EINTR, "accept ends for a signal");
        ks_id(me)->sig_pending = 0;
        expect(SYS3(72, (uint64_t)l, 4 /* F_SETFL */, 0x800 /* O_NONBLOCK */) == 0 &&
               SYS3(43, (uint64_t)l, 0, 0) == -VIBEOS_EAGAIN,
               "and a non-blocking one does not wait at all");
    }
    expect(kf_lock_imbalance() == 0, "the socket options released every lock they took");
}

/* clone3's argument rules (L2 step 6, from step 5's LTP run: clone302). */
static void t_clone3_checks(void) {
    uint64_t a, big;
    linux_clone_args_t *ca;

    (void)fresh(190);
    a = kf_ualloc(sizeof(linux_clone_args_t));
    ca = (linux_clone_args_t *)kf_uptr(a);
    memset(ca, 0, sizeof(*ca));
    ca->exit_signal = 17;
    ca->flags = LINUX_CLONE_SIGHAND;
    expect(SYS2(435, a, sizeof(*ca)) == -VIBEOS_EINVAL, "handlers shared without the memory they point into are EINVAL");
    ca->flags = LINUX_CLONE_FS | LINUX_CLONE_NEWNS;
    expect(SYS2(435, a, sizeof(*ca)) == -VIBEOS_EINVAL, "a filesystem view both shared and new is EINVAL");
    {
        /* M-270: no namespaces exist, so asking for one is refused - each flag,
         * alone and with a thread, as clone3 (NEWTIME included) and clone. */
        static const uint64_t ns[] = {LINUX_CLONE_NEWNS, LINUX_CLONE_NEWCGROUP, LINUX_CLONE_NEWUTS,
                                      LINUX_CLONE_NEWIPC, LINUX_CLONE_NEWUSER, LINUX_CLONE_NEWPID,
                                      LINUX_CLONE_NEWNET, LINUX_CLONE_NEWTIME};
        unsigned k;

        for (k = 0; k < sizeof(ns) / sizeof(ns[0]); k++) {
            ca->flags = ns[k];
            expect(SYS2(435, a, sizeof(*ca)) == -VIBEOS_EINVAL, "clone3 refuses a namespace flag instead of ignoring it");
            ca->flags = ns[k] | LINUX_CLONE_VM | LINUX_CLONE_SIGHAND | LINUX_CLONE_THREAD;
            expect(SYS2(435, a, sizeof(*ca)) == -VIBEOS_EINVAL, "and a thread that asks for one");
            if (ns[k] != LINUX_CLONE_NEWTIME) {
                expect(sys(56, ns[k] | 17u, 0, 0, 0, 0, 0, 0) == -VIBEOS_EINVAL, "and so does clone");
            }
        }
        ca->flags = 0;
    }
    /* M-270: a process cannot share a descriptor table or a working directory
     * here; asking is refused, by either call. A thread has both already. */
    ca->flags = LINUX_CLONE_FILES;
    expect(SYS2(435, a, sizeof(*ca)) == -VIBEOS_EINVAL, "clone3 refuses CLONE_FILES for a process");
    ca->flags = LINUX_CLONE_FS;
    expect(SYS2(435, a, sizeof(*ca)) == -VIBEOS_EINVAL, "and CLONE_FS");
    ca->flags = 0;
    expect(sys(56, LINUX_CLONE_FILES | 17u, 0, 0, 0, 0, 0, 0) == -VIBEOS_EINVAL &&
               sys(56, LINUX_CLONE_FS | 17u, 0, 0, 0, 0, 0, 0) == -VIBEOS_EINVAL,
           "and so does clone");
    ca->flags = LINUX_CLONE_PIDFD | LINUX_CLONE_PARENT_SETTID;
    ca->pidfd = ca->parent_tid = kf_ualloc(8);
    expect(SYS2(435, a, sizeof(*ca)) == -VIBEOS_EINVAL, "a pidfd and a tid written to one place are EINVAL");
    ca->flags = LINUX_CLONE_PIDFD;
    /* Unmapped, inside the fake's address-space window: outside it the fake
     * takes an address for a host pointer, so without the check the late
     * write crashed the suite instead of failing this line, where the
     * machine's copy refuses it. */
    ca->pidfd = 0x20000000ull;
    ca->parent_tid = 0;
    expect(SYS2(435, a, sizeof(*ca)) == -VIBEOS_EFAULT,
           "a pidfd to be written outside user memory is EFAULT, before there is a child (L2 step 7)");
    ca->flags = 0;
    ca->pidfd = ca->parent_tid = 0;
    expect(SYS2(435, a, 4097) == -VIBEOS_E2BIG, "a structure larger than a page is E2BIG");
    big = kf_ualloc(sizeof(*ca) + 8u);
    memset(kf_uptr(big), 0, sizeof(*ca) + 8u);
    memcpy(kf_uptr(big), ca, sizeof(*ca));
    ((uint8_t *)kf_uptr(big))[sizeof(*ca) + 3u] = 1;
    expect(SYS2(435, big, sizeof(*ca) + 8u) == -VIBEOS_E2BIG,
           "a newer structure is E2BIG if what this kernel does not know is not zero");
    expect(SYS1(56, 65 /* CSIGNAL past the last signal */) == -VIBEOS_EINVAL,
           "clone's exit signal must be a signal");
    /* H-047: a TLS base FS_BASE cannot hold was written to the MSR in ring 0,
     * at once for a process, at the first switch for a thread. Both refused
     * before anything is made. Args: flags, stack, ptid, ctid, tls. */
    expect(sys(56, LINUX_CLONE_SETTLS | 17u, 0, 0, 0, 0x8000000000000000ull, 0, 0) == -VIBEOS_EPERM,
           "a process clone with a non-canonical TLS base is EPERM");
    expect(sys(56, LINUX_CLONE_VM | LINUX_CLONE_SIGHAND | LINUX_CLONE_THREAD | LINUX_CLONE_SETTLS,
               kf_ualloc(64) + 64u, 0, 0, 0xFFFF800000000000ull, 0, 0) == -VIBEOS_EPERM,
           "a thread clone with a kernel TLS base is EPERM");
}

/* A futex on a page mapped MAP_SHARED is the same word in every process that
 * maps it, wherever each maps it (L2 step 6): LTP's checkpoints. */
static uint64_t g_wake_word;
static void wake_meanwhile(void) {
    (void)sys(202, g_wake_word, 1 | 128 /* FUTEX_WAKE_PRIVATE */, 64 /* and those left by waits above */, 0, 0, 0, 0);
}

static void t_futex_shared(void) {
    uint64_t wa, wb, ts;
    kf_outcome_t out = KF_RETURNED;
    int a, b;

    a = fresh(180);
    b = kf_spawn(181, 181);
    wa = (kf_ualloc(8192) + 4095u) & ~4095ull;
    wb = (kf_ualloc(8192) + 4095u) & ~4095ull;
    kf_share_page(a, wa, 77u);
    kf_share_page(b, wb, 77u);
    *(uint32_t *)kf_uptr(wa + 8u) = 5u;
    *(uint32_t *)kf_uptr(wb + 8u) = 5u;
    kf_set_current(a);
    (void)sys(202, wa + 8u, 0 /* FUTEX_WAIT */, 5, 0, 0, 0, &out);
    expect(out == KF_BLOCKED, "a waits on the shared word");
    kf_set_current(b);
    expect(SYS3(202, wb + 8u, 1 /* FUTEX_WAKE */, 1) == 1,
           "and b, waking the same word at its own address, wakes it");
    kf_set_current(a);
    out = KF_RETURNED;
    (void)sys(202, wa + 8u, 128 /* FUTEX_WAIT|PRIVATE */, 5, 0, 0, 0, &out);
    kf_set_current(b);
    expect(SYS3(202, wb + 8u, 1 | 128, 1) == 0, "a private wait is its own process's, whatever the page");
    /* A timed wait ends. */
    kf_set_current(a);
    ts = kf_ualloc(16);
    ((int64_t *)kf_uptr(ts))[0] = 0;
    ((int64_t *)kf_uptr(ts))[1] = 50000000;   /* 50 ms */
    expect(sys(202, wa + 8u, 128, 5, ts, 0, 0, 0) == -VIBEOS_ETIMEDOUT, "a wait with a timeout nobody ends is ETIMEDOUT");
    {
        uint64_t t0 = ks_ticks();

        /* Its wake is told to it alone, and ends it there and then: not at the
         * next event of somebody else's, nor a tenth of a second on (#122). */
        g_wake_word = wa + 8u;
        kf_on_wait(wake_meanwhile);
        expect(sys(202, wa + 8u, 128, 5, ts, 0, 0, 0) == 0 && ks_ticks() - t0 <= 2u,
               "a wake ends a timed wait at once");
        kf_on_wait(0);
    }
    {
        /* 2^62 seconds times the tick rate wrapped in 64 bits to a deadline
         * already passed: the wait ended at once (external review). */
        kf_outcome_t how = KF_RETURNED;

        ((int64_t *)kf_uptr(ts))[0] = 0x4000000000000000ll;
        ((int64_t *)kf_uptr(ts))[1] = 0;
        (void)sys(202, wa + 8u, 128, 5, ts, 0, 0, &how);
        expect(how == KF_BLOCKED, "a timeout of 2^62 seconds waits, and does not wrap to none");
    }
    ((int64_t *)kf_uptr(ts))[0] = 0;
    ((int64_t *)kf_uptr(ts))[1] = 1000000000;
    expect(sys(202, wa + 8u, 128, 5, ts, 0, 0, 0) == -VIBEOS_EINVAL, "and a timeout that is not one is EINVAL");
    kf_share_page(-1, 0, 0);
}

/* pageinfo describes a page that is not the program's by its bits only: the
 * low window of a Linux program lies over the kernel's identity map, and the
 * call read eight bytes of it out to anybody (M-265). Asked as root, so the
 * frame index's own rule (M-177) is not what hides anything. */
static void t_pageinfo_kernel(void) {
    uint64_t out;
    const vibeos_pageinfo_t *pi;

    (void)fresh(182);
    out = kf_ualloc(sizeof(vibeos_pageinfo_t));
    pi = (const vibeos_pageinfo_t *)kf_uptr(out);
    kf_kernel_page(0x200000ull);
    expect(SYS2(1001, 0x200000ull, out) == 0 && (pi->flags & VIBEOS_PAGE_PRESENT) &&
               !(pi->flags & VIBEOS_PAGE_USER) && pi->first_word == 0u && pi->owners == 0u && pi->frame == 0u,
           "pageinfo of a kernel page says present and nothing of its contents");
    kf_kernel_page(0);
}

/* The rest of futex (docs/abi/ L6 step 1). Two processes on one shared page,
 * as t_futex_shared, so that a word is the same word to both: a blocked wait
 * stays in the table here, and the other process's calls act on it. */
/* No process waits on more than a quarter of the futex table (M-110): two
 * threads of one process, each in a futex_waitv of 100 words, would hold 200
 * of the 512 entries - the second is refused, and another process's wait of
 * the same size is not. */
static void t_futex_share(void) {
    uint64_t w = (kf_ualloc(8192) + 4095u) & ~4095ull, vec = kf_ualloc(100u * sizeof(linux_futex_waitv_t));
    linux_futex_waitv_t *v = (linux_futex_waitv_t *)kf_uptr(vec);
    kf_outcome_t out = KF_RETURNED;
    int a, b, c;
    uint32_t i;

    a = fresh(930);
    b = kf_spawn(931, 931);
    ks_id(b)->tgid = 930u;   /* a thread of a's process, as far as the share asks */
    c = kf_spawn(940, 940);
    *(uint32_t *)kf_uptr(w) = 3u;
    for (i = 0; i < 100u; i++) {
        v[i].val = 3u;
        v[i].uaddr = w;
        v[i].flags = 0x02;   /* FUTEX2_SIZE_U32 */
        v[i].__reserved = 0;
    }
    (void)sys(449, vec, 100, 0, 0, 1, 0, &out);
    expect(out == KF_BLOCKED, "a thread waits on 100 words");
    kf_set_current(b);
    expect(sys(449, vec, 100, 0, 0, 1, 0, 0) == -VIBEOS_ENOMEM,
           "a second thread of its process cannot wait on 100 more: past a quarter of the table");
    kf_set_current(c);
    out = KF_RETURNED;
    (void)sys(449, vec, 100, 0, 0, 1, 0, &out);
    expect(out == KF_BLOCKED, "another process can");
    kf_set_current(a);
}

/* A process's share is no bound on one that forks: a user's processes have
 * half a pool together, and the next user still gets theirs (M-266). */
static void t_user_pool_shares(void) {
    int me = fresh(410), i, k, p[5];
    long ep[4], ev, s, r = 0, sock[280];
    uint32_t added = 0, n;
    uint64_t arg = kf_ualloc(sizeof(linux_epoll_event_t)), vec, op;
    uint64_t word;
    linux_futex_waitv_t *v;
    kf_outcome_t out;

    /* epoll: four processes with a hundred entries each to add */
    ks_ps(me)->cred.uid = 1000u;
    ((linux_epoll_event_t *)kf_uptr(arg))->events = 1;
    for (k = 0; k < 4; k++) {
        ep[k] = SYS1(291, 0);
    }
    for (i = 0; i < 100 && r == 0; i++) {
        ev = SYS2(290, 0, 0);
        for (k = 0; k < 4 && r == 0; k++) {
            ks_id(me)->tgid = 411u + (uint32_t)k;
            r = SYS4(233, (uint64_t)ep[k], 1, (uint64_t)ev, arg);
            added += r == 0;
        }
    }
    expect(added == 256u && r == -VIBEOS_ENOSPC, "a user's processes hold half of epoll's entries together");
    ks_ps(me)->cred.uid = 1001u;
    ev = SYS2(290, 0, 0);
    expect(SYS4(233, (uint64_t)ep[0], 1, (uint64_t)ev, arg) == 0, "and another user still adds one");

    /* inotify, futex and SEM_UNDO: four processes of one user, one of another */
    me = fresh(420);
    p[0] = me;
    for (i = 1; i < 5; i++) {
        p[i] = kf_spawn(420u + (uint32_t)i, 420u + (uint32_t)i);
    }
    for (i = 0; i < 5; i++) {
        ks_ps(p[i])->cred.uid = i < 4 ? 1000u : 1001u;
    }
    for (i = 0, added = 0; i < 4; i++) {
        kf_set_current(p[i]);
        for (n = 0; n < 5u; n++) {
            added += SYS1(294, 0) >= 0;
        }
    }
    kf_set_current(p[4]);
    expect(added == 16u && SYS1(294, 0) >= 0, "a user has half of inotify's instances, and another still gets one");

    /* Not a long: that is 32 bits on Windows, where the suite runs too. */
    word = (kf_ualloc(8192) + 4095u) & ~4095ull;
    vec = kf_ualloc(100u * sizeof(linux_futex_waitv_t));
    v = (linux_futex_waitv_t *)kf_uptr(vec);
    *(uint32_t *)kf_uptr(word) = 3u;
    for (i = 0; i < 100; i++) {
        v[i].val = 3u;
        v[i].uaddr = word;
        v[i].flags = 0x02;
        v[i].__reserved = 0;
    }
    for (i = 0; i < 2; i++) {
        kf_set_current(p[i]);
        out = KF_RETURNED;
        (void)sys(449, vec, 100, 0, 0, 1, 0, &out);
        expect(out == KF_BLOCKED, "a user's first two processes wait on 100 words each");
    }
    kf_set_current(p[2]);
    expect(sys(449, vec, 100, 0, 0, 1, 0, 0) == -VIBEOS_ENOMEM, "the third is past half of the futex table");
    kf_set_current(p[4]);
    out = KF_RETURNED;
    (void)sys(449, vec, 100, 0, 0, 1, 0, &out);
    expect(out == KF_BLOCKED, "and another user's waits");

    op = kf_ualloc(6);
    kf_set_current(p[0]);
    s = SYS3(64, LINUX_IPC_PRIVATE, 200u, 0666);
    for (k = 0, added = 0; k < 5; k++) {
        kf_set_current(p[k]);
        if (k == 4) {
            expect(added == 256u, "a user's processes hold half of the SEM_UNDO table together");
        }
        for (i = 0; i < 100; i++) {
            ((int16_t *)kf_uptr(op))[0] = (int16_t)i;
            ((int16_t *)kf_uptr(op))[1] = 1;
            ((int16_t *)kf_uptr(op))[2] = LINUX_SEM_UNDO;
            r = SYS3(65, (uint64_t)s, op, 1);
            added += r == 0;
        }
    }
    expect(added == 356u, "and another user still makes a hundred");

    /* Sockets (M-278): local ones, then the network's sixteen. */
    kf_net_up(0x0A00020Fu, 0x0A000202u);
    for (i = 1; i < 3; i++) {
        const uint32_t want = i == 1 ? 256u : 8u, each = i == 1 ? 70u : 5u;

        for (k = 0, added = 0; k < 4; k++) {
            kf_set_current(p[k]);
            for (n = 0; n < each; n++) {
                sock[(uint32_t)k * each + n] = SYS3(41, i, 1, 0);
                added += sock[(uint32_t)k * each + n] >= 0;
            }
        }
        kf_set_current(p[4]);
        s = SYS3(41, i, 1, 0);
        expect(added == want && s >= 0, i == 1 ? "a user's processes hold half of the local sockets together"
                                               : "and half of the network's, and another user still gets one");
        (void)SYS1(3, (uint64_t)s);
        for (k = 0; k < (int)(4u * each); k++) {
            kf_set_current(p[(uint32_t)k / each]);
            if (sock[k] >= 0) {
                (void)SYS1(3, (uint64_t)sock[k]);
            }
        }
    }
    kf_set_current(me);
}

static void t_futex_l6(void) {
    uint64_t wa, wb, ts, vec, rh, rl;
    kf_outcome_t out;
    int a, b;

    a = fresh(190);
    b = kf_spawn(191, 191);
    wa = (kf_ualloc(8192) + 4095u) & ~4095ull;
    wb = (kf_ualloc(8192) + 4095u) & ~4095ull;
    kf_share_page(a, wa, 78u);
    kf_share_page(b, wb, 78u);
    /* The fake keys a shared page by its frame, and each process still has
     * its own copy of the bytes: a word is set in both views, and read in
     * the view of whoever last changed it. */
#define SETW(off, v) (*(uint32_t *)kf_uptr(wa + (off)) = *(uint32_t *)kf_uptr(wb + (off)) = (v))
#define WA(off) (*(uint32_t *)kf_uptr(wa + (off)))
#define WB(off) (*(uint32_t *)kf_uptr(wb + (off)))

    /* Bitsets: a wake reaches only waiters whose bits it shares. */
    SETW(0, 1u);
    kf_set_current(a);
    out = KF_RETURNED;
    (void)sys(202, wa, 9 /* WAIT_BITSET */, 1, 0, 0, 0x2, &out);
    expect(out == KF_BLOCKED, "a waits on bit 1");
    kf_set_current(b);
    expect(sys(202, wb, 10 /* WAKE_BITSET */, 1, 0, 0, 0x4, 0) == 0,
           "a wake for bit 2 does not wake a waiter on bit 1");
    expect(sys(202, wb, 10, 1, 0, 0, 0x6, 0) == 1, "one that shares a bit does");
    expect(sys(202, wb, 10, 1, 0, 0, 0, 0) == -VIBEOS_EINVAL, "an empty bitset is EINVAL");
    kf_set_current(a);
    expect(sys(202, wa, 9, 1, 0, 0, 0, 0) == -VIBEOS_EINVAL, "for a wait too");
    ts = kf_ualloc(16);
    ((int64_t *)kf_uptr(ts))[0] = 0;
    ((int64_t *)kf_uptr(ts))[1] = 0;
    expect(sys(202, wa, 9, 1, ts, 0, 0xFFFFFFFFu, 0) == -VIBEOS_ETIMEDOUT,
           "WAIT_BITSET's timeout is absolute: a time already past ends the wait at once");
    expect(sys(202, wa, 3 /* REQUEUE */ | 256 /* CLOCK_REALTIME */, 0, 0, wa + 4u, 0, 0) == -VIBEOS_ENOSYS,
           "CLOCK_REALTIME on an operation with no timeout is ENOSYS");
    expect(sys(202, wa + 1u, 1, 1, 0, 0, 0, 0) == -VIBEOS_EINVAL, "a word that is not aligned is EINVAL");

    /* Requeue: one woken, the other moved, and the moved one is woken by the
     * second word. */
    SETW(0, 7u);
    kf_set_current(a);
    out = KF_RETURNED;
    (void)sys(202, wa, 0, 7, 0, 0, 0, &out);
    kf_set_current(b);
    out = KF_RETURNED;
    (void)sys(202, wb, 0, 7, 0, 0, 0, &out);
    expect(sys(202, wb, 4 /* CMP_REQUEUE */, 1, 1, wb + 4u, 8, 0) == -VIBEOS_EAGAIN,
           "CMP_REQUEUE on a word that moved is EAGAIN, and nothing moves");
    expect(sys(202, wb, 4, 1, 1, wb + 4u, 7, 0) == 2, "CMP_REQUEUE wakes one and moves one, and counts both");
    expect(SYS3(202, wb, 1, 1) == 0, "the moved waiter is no longer on the first word");
    expect(SYS3(202, wb + 4u, 1, 1) == 1, "it is on the second");
    expect(sys(202, wb, 3, (uint64_t)-1, 0, wb + 4u, 0, 0) == -VIBEOS_EINVAL,
           "a negative count is EINVAL");

    /* WAKE_OP: the second word changed atomically, and its old value decides
     * whether its waiters are woken too. */
    SETW(0, 3u);
    SETW(4, 5u);
    kf_set_current(a);
    out = KF_RETURNED;
    (void)sys(202, wa + 4u, 0, 5, 0, 0, 0, &out);
    kf_set_current(b);
    /* op ADD 2, compare old == 5 */
    expect(sys(202, wb, 5 /* WAKE_OP */, 1, 1, wb + 4u,
               (1u << 28) | (0u << 24) | (2u << 12) | 5u, 0) == 1 && WB(4) == 7u,
           "WAKE_OP adds to the second word and wakes its waiter when the old value passes");
    /* With somebody waiting on the second word this time: a failed comparison
     * that woke nobody because nobody was there would prove nothing (the
     * first version of this test, which a sabotage walked through). */
    SETW(4, 7u);
    kf_set_current(a);
    out = KF_RETURNED;
    (void)sys(202, wa + 4u, 0, 7, 0, 0, 0, &out);
    kf_set_current(b);
    expect(out == KF_BLOCKED &&
           sys(202, wb, 5, 1, 1, wb + 4u, (0u << 28) | (1u << 24) | (9u << 12) | 7u, 0) == 0 &&
           WB(4) == 9u, "and sets it, waking nobody, when the comparison fails");
    expect(SYS3(202, wb + 4u, 1, 1) == 1, "the waiter on the second word was left waiting");
    expect(sys(202, wb, 5, 1, 1, wb + 4u, (8u << 28) | (0u << 24) | (3u << 12), 0) == 0 &&
           WB(4) == 8u, "OPARG_SHIFT makes the argument a bit");
    expect(sys(202, wb, 5, 1, 1, wb + 4u, (5u << 28), 0) == -VIBEOS_ENOSYS, "an operation past XOR is ENOSYS");

    /* futex2: flags per word, absolute timeouts, a vector. */
    SETW(0, 1u);
    kf_set_current(a);
    expect(sys(454, wa, 1, 1, 0x02 | 0x04, 0, 0, 0) == -VIBEOS_EINVAL, "FUTEX2_NUMA is EINVAL");
    expect(sys(454, wa, 1, 1, 0x01, 0, 0, 0) == -VIBEOS_EINVAL, "a size other than 32 bits is EINVAL");
    expect(sys(455, wa, 2, 1, 0x02, 0, 1, 0) == -VIBEOS_EAGAIN, "futex_wait on a moved word is EAGAIN");
    expect(sys(455, wa, 1, 1, 0x02, ts, 9, 0) == -VIBEOS_EINVAL,
           "futex_wait's clock is MONOTONIC or REALTIME");
    expect(sys(455, wa, 1, 1, 0x02, ts, 1, 0) == -VIBEOS_ETIMEDOUT, "with an absolute timeout");
    vec = kf_ualloc(2 * sizeof(linux_futex_waitv_t));
    {
        linux_futex_waitv_t *v = (linux_futex_waitv_t *)kf_uptr(vec);

        SETW(8, 4u);
        v[0].val = 1; v[0].uaddr = wa; v[0].flags = 0x02;
        v[1].val = 4; v[1].uaddr = wa + 8u; v[1].flags = 0x02;
        out = KF_RETURNED;
        (void)sys(449, vec, 2, 0, 0, 1, 0, &out);
        expect(out == KF_BLOCKED, "futex_waitv waits on two words");
        kf_set_current(b);
        expect(sys(454, wb + 8u, 0xFFFFFFFFu, 8, 0x02, 0, 0, 0) == 1,
               "a wake on the second word wakes it");
        expect(sys(454, wb, 0xFFFFFFFFu, 8, 0x02, 0, 0, 0) == 0,
               "and the first word has no waiter left: it counts once");
        kf_set_current(a);
        v[1].val = 5;
        expect(sys(449, vec, 2, 0, 0, 1, 0, 0) == -VIBEOS_EAGAIN, "a moved word in the vector is EAGAIN");
        v[1].__reserved = 1;
        expect(sys(449, vec, 2, 0, 0, 1, 0, 0) == -VIBEOS_EINVAL, "a reserved field set is EINVAL");
        expect(sys(449, vec, 129, 0, 0, 1, 0, 0) == -VIBEOS_EINVAL, "more than 128 words is EINVAL");
        {
            /* A word the program may not read - on the machine, its null page,
             * which is the kernel's and present (LTP's futex_waitv01). A static
             * of this test stands for it: the fake's copy reads it as the
             * machine's would, and only the range check refuses it. */
            static uint32_t kernel_word = 4u;

            v[1].__reserved = 0;
            v[1].uaddr = (uint64_t)(uintptr_t)&kernel_word;
            v[1].flags = 0x02 | 128;   /* private: the key asks nothing of the address */
            expect(sys(449, vec, 2, 0, 0, 1, 0, 0) == -VIBEOS_EFAULT,
                   "a word at address 0 is EFAULT, not read: judged before it is compared");
            v[1].uaddr = wa + 8u;
            v[1].flags = 0x02;
        }
        v[1].__reserved = 0;
        v[1].val = 4;
        SETW(0, 1u);
        expect(sys(456, vec, 0, 0, 1, 0, 0, 0) == 0, "futex_requeue with nobody waiting moves nobody");
    }

    /* Robust lists: the length is the structure's; a dying thread's lock
     * word is marked OWNER_DIED and a waiter woken. */
    kf_set_current(a);
    rh = wa + 64u;
    expect(SYS2(273, rh, 16) == -VIBEOS_EINVAL, "set_robust_list with a wrong length is EINVAL");
    expect(SYS2(273, rh, sizeof(linux_robust_list_head_t)) == 0, "and with its own, accepted");
    rl = kf_ualloc(16);
    expect(SYS3(274, 0, rl, rl + 8u) == 0 && *(uint64_t *)kf_uptr(rl) == rh &&
           *(uint64_t *)kf_uptr(rl + 8u) == sizeof(linux_robust_list_head_t),
           "get_robust_list hands it back with its length");
    expect(SYS3(274, 999, rl, rl + 8u) == -VIBEOS_ESRCH, "a thread that does not exist is ESRCH");
    {
        linux_robust_list_head_t *h = (linux_robust_list_head_t *)kf_uptr(rh);
        uint64_t entry = wa + 128u;

        h->next = entry;
        h->futex_offset = 8;
        h->list_op_pending = 0;
        *(uint64_t *)kf_uptr(entry) = rh;   /* the list ends at its head */
        SETW(136, 190u | LINUX_FUTEX_WAITERS);
        kf_set_current(b);
        out = KF_RETURNED;
        (void)sys(202, wb + 136u, 0, 190u | LINUX_FUTEX_WAITERS, 0, 0, 0, &out);
        expect(out == KF_BLOCKED, "b waits on a lock a holds");
        kf_set_current(a);
        linux_futex_exit_robust(a);
        expect(WA(136) == (LINUX_FUTEX_WAITERS | LINUX_FUTEX_OWNER_DIED),
               "a's exit marks its lock OWNER_DIED and keeps the waiters bit");
        expect(vibeos_task_state((uint32_t)b) == VIBEOS_TASK_READY, "and wakes the waiter");
        expect(ks_id(a)->robust_head == 0u, "the list is walked once");
        SETW(136, 555u);
        h->next = entry;
        ks_id(a)->robust_head = rh;
        linux_futex_exit_robust(a);
        expect(WA(136) == 555u, "a lock another thread holds is left alone");
    }
#undef SETW
#undef WA
#undef WB
    kf_share_page(-1, 0, 0);
}

/* Scheduling (docs/abi/ L6 step 2): policies over the scheduler's classes,
 * affinity, getcpu, I/O priorities and membarrier. */
/* ---- System V message queues (docs/abi/ L7 step 1) ---------------------------------- */

/* A message for msgsnd: its type, then its text. */
static uint64_t msg_of(int64_t type, const char *text) {
    uint64_t m = kf_ualloc(8u + 64u);

    memcpy(kf_uptr(m), &type, 8u);
    memcpy((char *)kf_uptr(m) + 8, text, strlen(text));
    return m;
}

/* Write `text` to a file under /proc: the bytes written, or the error. */
/* The stack below this frame, filled with a byte no handler writes on its own:
 * a structure a handler leaves partly uninitialised then copies it out, where a
 * stack that happened to be zero would have shown nothing. */
static __attribute__((noinline)) void dirty_stack(void) {
    volatile uint8_t junk[16384];
    uint32_t i;

    for (i = 0; i < sizeof(junk); i++) {
        junk[i] = 0xA5;
    }
}

/* /proc/self/maps over more regions than one batch of the source (#105):
 * every region, once, in address order. */
static void t_proc_maps_batches(void) {
    static char text[8192];
    uint64_t prev = 0;
    long n, i, lines = 0;
    int sorted = 1;

    (void)fresh(92);
    for (i = 0; i < 40; i++) {
        /* Alternate protections, so that neighbours are not one region. */
        (void)SYS6(9, 0, 4096, (i & 1) ? 1 : 3, 0x22, (uint64_t)-1, 0);
    }
    n = read_whole("/proc/self/maps", text, (long)sizeof(text) - 1);
    for (i = 0; n > 0 && i < n; i++) {
        if (i == 0 || text[i - 1] == '\n') {
            uint64_t start = strtoull(text + i, 0, 16);

            sorted = sorted && (lines == 0 || start >= prev);
            prev = start;
            lines++;
        }
    }
    expect(n > 0 && lines >= 40 && sorted, "maps lists every region, past a batch, in order");
}

static long proc_write(const char *path, const char *text) {
    long fd = SYS2(2, ustr(path), 1), n;

    if (fd < 0) {
        return fd;
    }
    n = SYS3(1, (uint64_t)fd, ustr(text), strlen(text));
    (void)SYS1(3, (uint64_t)fd);
    return n;
}

static void t_ipc_msg(void) {
    uint64_t rb = kf_ualloc(8u + 64u), ds = kf_ualloc(sizeof(linux_msqid64_ds_t));
    uint64_t mi = kf_ualloc(sizeof(linux_msginfo_t));
    const linux_msqid64_ds_t *st = (const linux_msqid64_ds_t *)kf_uptr(ds);
    const linux_msginfo_t *info = (const linux_msginfo_t *)kf_uptr(mi);
    const int64_t *rtype = (const int64_t *)kf_uptr(rb);
    const char *rtext = (const char *)kf_uptr(rb) + 8;
    char text[512];
    long a, b, c, q, k;
    int me;

    me = fresh(300);
    /* Numbers are handed out cyclically, as Linux's since 5.4: a queue removed
     * and made again gets the next number, not its old one. */
    a = SYS2(68, LINUX_IPC_PRIVATE, 0600);
    b = SYS2(68, LINUX_IPC_PRIVATE, 0600);
    expect(a == 0 && b == 1, "the first two queues are 0 and 1");
    expect(SYS3(71, (uint64_t)a, LINUX_IPC_RMID, 0) == 0, "IPC_RMID removes one");
    c = SYS2(68, LINUX_IPC_PRIVATE, 0600);
    expect(c == 2, "the next is 2, not the 0 that was given back");
    expect(SYS3(71, (uint64_t)a, LINUX_IPC_STAT, ds) == -VIBEOS_EINVAL,
           "a removed queue's number names nothing");

    /* By key: made, found, refused when it must be new, ENOENT when not there. */
    q = SYS2(68, 1234, LINUX_IPC_CREAT | 0640);
    expect(q >= 0 && SYS2(68, 1234, 0) == q && SYS2(68, 1234, LINUX_IPC_CREAT) == q,
           "a key finds its queue");
    expect(SYS2(68, 1234, LINUX_IPC_CREAT | LINUX_IPC_EXCL) == -VIBEOS_EEXIST &&
           SYS2(68, 999, 0) == -VIBEOS_ENOENT, "IPC_EXCL refuses one that exists, and a missing key is ENOENT");

    /* Selection by type: the first of a type, anything but a type, the lowest
     * at or below a bound. */
    expect(SYS4(69, (uint64_t)q, msg_of(5, "hello"), 5, 0) == 0 &&
           SYS4(69, (uint64_t)q, msg_of(3, "abc"), 3, 0) == 0 &&
           SYS4(69, (uint64_t)q, msg_of(7, "x"), 1, 0) == 0, "three messages go in");
    expect(SYS3(71, (uint64_t)q, LINUX_IPC_STAT, ds) == 0 && st->msg_qnum == 3u && st->msg_cbytes == 9u &&
           st->msg_lspid == 300 && st->msg_qbytes == 16384u && st->msg_perm.key == 1234 &&
           st->msg_perm.mode == 0640u && st->msg_perm.uid == 0u, "IPC_STAT counts them and says who sent last");
    expect(SYS5(70, (uint64_t)q, rb, 64, (uint64_t)(int64_t)-6, 0) == 3 && *rtype == 3 &&
           memcmp(rtext, "abc", 3) == 0, "a negative type takes the lowest type at or below it");
    expect(SYS5(70, (uint64_t)q, rb, 64, 7, LINUX_MSG_EXCEPT) == 5 && *rtype == 5 &&
           memcmp(rtext, "hello", 5) == 0, "MSG_EXCEPT takes the first of any other type");
    expect(SYS4(69, (uint64_t)q, msg_of(2, "z"), 1, 0) == 0 &&
           SYS5(70, (uint64_t)q, rb, 64, 0x8000000000000000ull, LINUX_IPC_NOWAIT) == 1 && *rtype == 2,
           "LONG_MIN is a bound of LONG_MAX, as Linux reads it (#31)");
    expect(SYS5(70, (uint64_t)q, rb, 0, 0, 0) == -VIBEOS_E2BIG &&
           SYS3(71, (uint64_t)q, LINUX_IPC_STAT, ds) == 0 && st->msg_qnum == 1u,
           "a message longer than the buffer is E2BIG, and it stays");
    expect(SYS5(70, (uint64_t)q, rb, 0, 0, LINUX_MSG_NOERROR) == 0 && *rtype == 7 &&
           SYS3(71, (uint64_t)q, LINUX_IPC_STAT, ds) == 0 && st->msg_qnum == 0u && st->msg_lrpid == 300,
           "MSG_NOERROR cuts it and takes it");
    expect(SYS5(70, (uint64_t)q, rb, 64, 0, LINUX_IPC_NOWAIT) == -VIBEOS_ENOMSG,
           "nothing there and IPC_NOWAIT: ENOMSG");
    /* A queue taken from its head (#113): eight at a time in and out, for far
     * more than the text and the record arrays hold, so both run off their
     * end and move down - every message still out in order and intact, and a
     * typed take from the middle on the way closes its gap. */
    {
        int good = 1;
        uint32_t kk, sent = 0, got = 0;

        while (got < 600u && good) {
            while (sent < got + 12u) {   /* four always queued: the heads never reset */
                char t[48];

                memset(t, 'a' + (int)(sent % 26u), sizeof(t));
                t[47] = 0;
                good &= SYS4(69, (uint64_t)q, msg_of(1 + (int64_t)(sent % 3u), t), 47, 0) == 0;
                sent++;
            }
            for (kk = 0; kk < 8u && good; kk++, got++) {
                good &= SYS5(70, (uint64_t)q, rb, 64, 0, LINUX_IPC_NOWAIT) == 47 &&
                        rtext[0] == 'a' + (int)(got % 26u) && rtext[46] == 'a' + (int)(got % 26u);
            }
        }
        for (; got < sent && good; got++) {
            good &= SYS5(70, (uint64_t)q, rb, 64, 0, LINUX_IPC_NOWAIT) == 47 && rtext[0] == 'a' + (int)(got % 26u);
        }
        expect(good, "a queue taken from its head over many trips gives every message back in order");
        good = SYS4(69, (uint64_t)q, msg_of(1, "first"), 5, 0) == 0 &&
               SYS4(69, (uint64_t)q, msg_of(2, "middle"), 6, 0) == 0 &&
               SYS4(69, (uint64_t)q, msg_of(1, "last"), 4, 0) == 0 &&
               SYS5(70, (uint64_t)q, rb, 64, 2, LINUX_IPC_NOWAIT) == 6 && memcmp(rtext, "middle", 6) == 0 &&
               SYS5(70, (uint64_t)q, rb, 64, 0, LINUX_IPC_NOWAIT) == 5 && memcmp(rtext, "first", 5) == 0 &&
               SYS5(70, (uint64_t)q, rb, 64, 0, LINUX_IPC_NOWAIT) == 4 && memcmp(rtext, "last", 4) == 0;
        expect(good, "one taken from the middle leaves the others in order");
    }

    /* MSG_COPY: by position, without taking it, and only without waiting. */
    (void)SYS4(69, (uint64_t)q, msg_of(9, "one"), 3, 0);
    (void)SYS4(69, (uint64_t)q, msg_of(9, "two"), 3, 0);
    expect(SYS5(70, (uint64_t)q, rb, 64, 1, LINUX_MSG_COPY | LINUX_IPC_NOWAIT) == 3 &&
           memcmp(rtext, "two", 3) == 0 && SYS3(71, (uint64_t)q, LINUX_IPC_STAT, ds) == 0 && st->msg_qnum == 2u,
           "MSG_COPY copies the message at a position and leaves it");
    expect(SYS5(70, (uint64_t)q, rb, 64, 2, LINUX_MSG_COPY | LINUX_IPC_NOWAIT) == -VIBEOS_ENOMSG &&
           SYS5(70, (uint64_t)q, rb, 64, 0, LINUX_MSG_COPY) == -VIBEOS_EINVAL,
           "MSG_COPY past the last is ENOMSG, and without IPC_NOWAIT EINVAL");
    (void)SYS5(70, (uint64_t)q, rb, 64, 0, 0);
    (void)SYS5(70, (uint64_t)q, rb, 64, 0, 0);

    /* A full queue: msg_qbytes lowered, then a message that does not fit. */
    ((linux_msqid64_ds_t *)kf_uptr(ds))->msg_qbytes = 10u;
    expect(SYS3(71, (uint64_t)q, LINUX_IPC_SET, ds) == 0 && SYS3(71, (uint64_t)q, LINUX_IPC_STAT, ds) == 0 &&
           st->msg_qbytes == 10u, "IPC_SET lowers msg_qbytes");
    expect(SYS4(69, (uint64_t)q, msg_of(1, "12345678"), 8, LINUX_IPC_NOWAIT) == 0 &&
           SYS4(69, (uint64_t)q, msg_of(1, "12345678"), 8, LINUX_IPC_NOWAIT) == -VIBEOS_EAGAIN,
           "a message that does not fit, with IPC_NOWAIT: EAGAIN");

    /* What msgsnd refuses before it looks for the queue, and a buffer that is
     * not there. A message taken off for a buffer that faults is lost, as on
     * Linux, which copies after the unlink too. */
    expect(SYS4(69, (uint64_t)q, msg_of(0, "x"), 1, 0) == -VIBEOS_EINVAL &&
           SYS4(69, (uint64_t)q, msg_of(1, "x"), 8192u + 1u, 0) == -VIBEOS_EINVAL &&
           SYS4(69, 77777, msg_of(1, "x"), 1, 0) == -VIBEOS_EINVAL,
           "a type below 1, a size over msgmax, a number that names nothing: EINVAL");
    expect(SYS4(69, (uint64_t)q, 8, 1, 0) == -VIBEOS_EFAULT, "msgsnd from a bad address: EFAULT");
    expect(SYS5(70, (uint64_t)q, 8, 64, 0, 0) == -VIBEOS_EFAULT &&
           SYS3(71, (uint64_t)q, LINUX_IPC_STAT, ds) == 0 && st->msg_qnum == 0u,
           "msgrcv into a bad address: EFAULT, and the message is gone");

    /* Somebody else: no permission bits for others, not the owner. */
    ks_ps(me)->cred.euid = 1000u;
    ks_ps(me)->cred.egid = ks_ps(me)->cred.fsgid = 1000u;
    expect(SYS4(69, (uint64_t)q, msg_of(1, "x"), 1, 0) == -VIBEOS_EACCES &&
           SYS3(71, (uint64_t)q, LINUX_IPC_STAT, ds) == -VIBEOS_EACCES &&
           SYS3(71, (uint64_t)q, LINUX_IPC_RMID, 0) == -VIBEOS_EPERM &&
           SYS2(68, 1234, 0400) == -VIBEOS_EACCES,
           "another user: no access is EACCES, removing is EPERM");
    ks_ps(me)->cred.egid = 0u;
    ks_ps(me)->cred.fsgid = 0u;
    expect(SYS3(71, (uint64_t)q, LINUX_IPC_STAT, ds) == 0 &&
           SYS4(69, (uint64_t)q, msg_of(1, "x"), 1, 0) == -VIBEOS_EACCES,
           "in the group: the group's bits, read and not write");
    ks_ps(me)->cred.euid = 0u;

    /* The *_STAT forms take an index and answer with the number; the INFO
     * forms answer with the highest index in use. */
    expect(SYS3(71, (uint64_t)(q & 32767), LINUX_MSG_STAT, ds) == q && st->msg_perm.key == 1234,
           "MSG_STAT by index answers with the queue's number");
    expect(SYS3(71, 0, LINUX_MSG_INFO, mi) == (q & 32767) && info->msgpool == 3 && info->msgmax == 8192u,
           "MSG_INFO: the highest index, and the queues in use");
    expect(SYS3(71, 0, LINUX_IPC_INFO, mi) >= 0 && info->msgmni == 32 &&
           info->msgmnb == 16384u, "IPC_INFO: the limits");
    {
        /* The two bytes after msgseg are padding, and they are the kernel's
         * to fill with zeros, not with what its stack held (M-109). */
        const uint8_t *raw = (const uint8_t *)info;

        memset((void *)info, 0xA5, sizeof(*info));
        /* The host's stack is often zero where the handler's struct lands,
         * which forgives a missing memset: fill it first. */
        dirty_stack();
        expect(SYS3(71, 0, LINUX_IPC_INFO, mi) >= 0 &&
                   raw[offsetof(linux_msginfo_t, msgseg) + 2u] == 0u &&
                   raw[offsetof(linux_msginfo_t, msgseg) + 3u] == 0u,
               "IPC_INFO writes its padding as zeros");
    }
    expect(SYS3(71, (uint64_t)q, 42, ds) == -VIBEOS_EINVAL &&
           SYS3(71, (uint64_t)q, LINUX_IPC_STAT | LINUX_IPC_64, ds) == -VIBEOS_EINVAL,
           "an unknown command, IPC_64 included: EINVAL, as Linux on x86-64");

    /* /proc: one line a queue under a header, and the two tunables a program
     * writes - the limit, and the number the next queue is to have. */
    k = read_whole("/proc/sysvipc/msg", text, sizeof(text));
    expect(k > 0 && strncmp(text, "       key      msqid perms", 27) == 0 && strstr(text, "      1234") &&
           strstr(text, "  640 "), "/proc/sysvipc/msg lists the queues in Linux's columns");
    expect(proc_write("/proc/sys/kernel/msg_next_id", "4097\n") == 5 && SYS2(68, LINUX_IPC_PRIVATE, 0600) == 4097,
           "msg_next_id: the next queue has that number");
    k = read_whole("/proc/sys/kernel/msg_next_id", text, sizeof(text));
    expect(k == 3 && memcmp(text, "-1\n", 3) == 0, "and the setting is used up");
    expect(proc_write("/proc/sys/kernel/msgmni", "5\n") == 2 && SYS2(68, LINUX_IPC_PRIVATE, 0600) >= 0 &&
           SYS2(68, LINUX_IPC_PRIVATE, 0600) == -VIBEOS_ENOSPC, "msgmni lowered: the next one past it is ENOSPC");
    expect(proc_write("/proc/sys/kernel/msgmni", "x") == -VIBEOS_EINVAL &&
           proc_write("/proc/sys/kernel/msgmax", "1") == -VIBEOS_EIO,
           "a value that is not a number is EINVAL; a file that is not a tunable refuses with EIO");
    k = read_whole("/proc/sys/kernel/msgmni", text, sizeof(text));
    expect(k == 2 && memcmp(text, "5\n", 2) == 0, "msgmni reads back what was written");
    expect(SYS3(2, ustr("/proc/newfile"), 0x41, 0644) == -VIBEOS_ENOENT, "nothing is made in /proc: ENOENT");
}

/* ---- System V semaphores (docs/abi/ L7 step 2) ---------------------------------------- */

/* A list of operations for semop: (num, op, flags) triples. */
static uint64_t sops_of(uint32_t n, const int16_t *triples) {
    uint64_t u = kf_ualloc(6u * n);
    linux_sembuf_t *b = (linux_sembuf_t *)kf_uptr(u);
    uint32_t i;

    for (i = 0; i < n; i++) {
        b[i].sem_num = (uint16_t)triples[3 * i];
        b[i].sem_op = triples[3 * i + 1];
        b[i].sem_flg = triples[3 * i + 2];
    }
    return u;
}

/* No process holds more than a quarter of the SEM_UNDO table (M-110): 128
 * adjustments, then ENOSPC for it and not for the next process. */
static void t_sem_undo_share(void) {
    long s;
    uint32_t i;
    int a, b;
    long r = 0;
    int16_t op[3];

    a = fresh(410);
    s = SYS3(64, LINUX_IPC_PRIVATE, 200u, 0666);
    for (i = 0; i < 128u && r == 0; i++) {
        op[0] = (int16_t)i;
        op[1] = 1;
        op[2] = LINUX_SEM_UNDO;
        r = SYS3(65, (uint64_t)s, sops_of(1, op), 1);
    }
    expect(s >= 0 && r == 0, "a process keeps 128 undo adjustments");
    op[0] = 128;
    expect(SYS3(65, (uint64_t)s, sops_of(1, op), 1) == -VIBEOS_ENOSPC,
           "a 129th is ENOSPC: a quarter of the table is its share");
    b = kf_spawn(411, 411);
    kf_set_current(b);
    expect(SYS3(65, (uint64_t)s, sops_of(1, op), 1) == 0, "another process still has room");
    kf_set_current(a);
}

static void t_ipc_sem(void) {
    uint64_t ds = kf_ualloc(sizeof(linux_semid64_ds_t)), vals = kf_ualloc(64), si = kf_ualloc(sizeof(linux_seminfo_t));
    const linux_semid64_ds_t *st = (const linux_semid64_ds_t *)kf_uptr(ds);
    uint16_t *v = (uint16_t *)kf_uptr(vals);
    char text[512];
    long s, k;
    int me;

    me = fresh(400);
    expect(SYS3(64, LINUX_IPC_PRIVATE, 251u, 0600) == -VIBEOS_EINVAL &&
           SYS3(64, LINUX_IPC_PRIVATE, (uint64_t)-1, 0600) == -VIBEOS_EINVAL &&
           SYS3(64, LINUX_IPC_PRIVATE, 0, 0600) == -VIBEOS_EINVAL,
           "a set of more than SEMMSL, of a negative count, or a new one of none: EINVAL");
    s = SYS3(64, 77, 3, LINUX_IPC_CREAT | 0600);
    expect(s >= 0 && SYS3(64, 77, 2, 0) == s && SYS3(64, 77, 4, 0) == -VIBEOS_EINVAL,
           "found by key with as many or fewer, EINVAL for more than it has");
    expect(SYS4(66, (uint64_t)s, 0, LINUX_IPC_STAT, ds) == 0 && st->sem_nsems == 3u && st->sem_otime == 0,
           "IPC_STAT: three semaphores, never operated on");

    /* All or nothing: the second operation would wait, so the first does not happen. */
    {
        static const int16_t up0[] = {0, 2, 0};
        static const int16_t both[] = {0, -1, 0, 1, -1, LINUX_IPC_NOWAIT};

        expect(SYS3(65, (uint64_t)s, sops_of(1, up0), 1) == 0 && SYS4(66, (uint64_t)s, 0, LINUX_GETVAL, 0) == 2 &&
               SYS4(66, (uint64_t)s, 0, LINUX_GETPID, 0) == 400, "semop adds, and says who did it");
        expect(SYS3(65, (uint64_t)s, sops_of(2, both), 2) == -VIBEOS_EAGAIN &&
               SYS4(66, (uint64_t)s, 0, LINUX_GETVAL, 0) == 2, "a list that would wait does none of itself");
    }
    {
        static const int16_t zero[] = {1, 0, LINUX_IPC_NOWAIT};
        static const int16_t big[] = {0, 32767, 0};
        static const int16_t far[] = {9, 1, 0};
        static const int16_t undo[] = {2, 5, LINUX_SEM_UNDO};

        expect(SYS3(65, (uint64_t)s, sops_of(1, zero), 1) == 0, "waiting for zero on a zero passes at once");
        expect(SYS3(65, (uint64_t)s, sops_of(1, big), 1) == -VIBEOS_ERANGE, "past SEMVMX: ERANGE");
        expect(SYS3(65, (uint64_t)s, sops_of(1, far), 1) == -VIBEOS_EFBIG, "a semaphore the set does not have: EFBIG");
        expect(SYS3(65, (uint64_t)s, sops_of(1, zero), 0) == -VIBEOS_EINVAL &&
               SYS3(65, (uint64_t)s, sops_of(1, zero), 501u) == -VIBEOS_E2BIG &&
               SYS3(65, (uint64_t)s, 8, 1) == -VIBEOS_EFAULT, "no operations EINVAL, too many E2BIG, a bad list EFAULT");
        {
            /* Two adjustments of 20000 in one call are 40000, past SEMAEM,
             * though each alone is not (#30). */
            static const int16_t twice[] = {1, -20000, LINUX_SEM_UNDO | LINUX_IPC_NOWAIT,
                                            1, 20000, LINUX_IPC_NOWAIT,
                                            1, -20000, LINUX_SEM_UNDO | LINUX_IPC_NOWAIT};

            expect(SYS4(66, (uint64_t)s, 1, LINUX_SETVAL, 20000) == 0 &&
                       SYS3(65, (uint64_t)s, sops_of(3, twice), 3) == -VIBEOS_ERANGE &&
                       SYS4(66, (uint64_t)s, 1, LINUX_GETVAL, 0) == 20000 &&
                       SYS4(66, (uint64_t)s, 1, LINUX_SETVAL, 0) == 0,
                   "SEM_UNDO is judged on the sum of one call's adjustments");
        }

        /* SEM_UNDO: what the process changed comes back off when it ends. */
        expect(SYS3(65, (uint64_t)s, sops_of(1, undo), 1) == 0 && SYS4(66, (uint64_t)s, 2, LINUX_GETVAL, 0) == 5,
               "an undoable increase");
        linux_ipc_exit(400);
        expect(SYS4(66, (uint64_t)s, 2, LINUX_GETVAL, 0) == 0, "and the process's end takes it back");
    }

    /* SETVAL, SETALL, GETALL, and what they refuse. */
    expect(SYS4(66, (uint64_t)s, 1, LINUX_SETVAL, 7) == 0 && SYS4(66, (uint64_t)s, 1, LINUX_GETVAL, 0) == 7,
           "SETVAL sets one");
    expect(SYS4(66, (uint64_t)s, 1, LINUX_SETVAL, 40000) == -VIBEOS_ERANGE &&
           SYS4(66, (uint64_t)s, 5, LINUX_SETVAL, 1) == -VIBEOS_EINVAL &&
           SYS4(66, (uint64_t)s, 5, LINUX_GETVAL, 0) == -VIBEOS_EINVAL,
           "a value past SEMVMX is ERANGE, a semaphore past the set EINVAL");
    v[0] = 1;
    v[1] = 2;
    v[2] = 3;
    expect(SYS4(66, (uint64_t)s, 0, LINUX_SETALL, vals) == 0, "SETALL");
    v[0] = v[1] = v[2] = 0;
    expect(SYS4(66, (uint64_t)s, 0, LINUX_GETALL, vals) == 0 && v[0] == 1 && v[1] == 2 && v[2] == 3,
           "GETALL reads them back");
    expect(SYS4(66, (uint64_t)s, 0, LINUX_GETNCNT, 0) == 0 && SYS4(66, (uint64_t)s, 0, LINUX_GETZCNT, 0) == 0,
           "nobody waits");
    expect(SYS4(66, 0, 0, LINUX_SEM_INFO, si) >= 0 && ((linux_seminfo_t *)kf_uptr(si))->semusz == 1 &&
           ((linux_seminfo_t *)kf_uptr(si))->semaem == 3, "SEM_INFO: one set, three semaphores");
    expect(SYS4(66, 0, 0, LINUX_IPC_INFO, si) >= 0 && ((linux_seminfo_t *)kf_uptr(si))->semmsl == 250,
           "IPC_INFO: the limits");

    /* Another user, and removal. */
    ks_ps(me)->cred.euid = 1000u;
    ks_ps(me)->cred.egid = ks_ps(me)->cred.fsgid = 1000u;
    expect(SYS4(66, (uint64_t)s, 0, LINUX_GETVAL, 0) == -VIBEOS_EACCES &&
           SYS4(66, (uint64_t)s, 0, LINUX_IPC_RMID, 0) == -VIBEOS_EPERM, "another user: EACCES, and EPERM to remove");
    ks_ps(me)->cred.euid = 0u;
    k = read_whole("/proc/sysvipc/sem", text, sizeof(text));
    expect(k > 0 && strstr(text, "        77") && strstr(text, "  600 "), "/proc/sysvipc/sem lists the set");
    k = read_whole("/proc/sys/kernel/sem", text, sizeof(text));
    expect(k > 0 && strncmp(text, "250\t8000\t500\t32\n", 16) == 0, "/proc/sys/kernel/sem: SEMMSL SEMMNS SEMOPM SEMMNI");
    expect(SYS4(66, (uint64_t)s, 0, LINUX_IPC_RMID, 0) == 0 && SYS4(66, (uint64_t)s, 0, LINUX_GETVAL, 0) == -VIBEOS_EINVAL,
           "removed, its number names nothing");
}

/* ---- System V shared memory (docs/abi/ L7 step 3) ---------------------------------------- */

static void t_ipc_shm(void) {
    uint64_t ds = kf_ualloc(sizeof(linux_shmid64_ds_t)), info = kf_ualloc(sizeof(linux_shm_info_t));
    const linux_shmid64_ds_t *st = (const linux_shmid64_ds_t *)kf_uptr(ds);
    long m, a, b, k;
    char text[1024];
    int me;

    me = fresh(500);
    expect(SYS3(29, LINUX_IPC_PRIVATE, 0, 0600) == -VIBEOS_EINVAL, "a segment of nothing: EINVAL");
    m = SYS3(29, 88, 6000, LINUX_IPC_CREAT | 0600);
    expect(m >= 0 && SYS3(29, 88, 7000, 0) == -VIBEOS_EINVAL && SYS3(29, 88, 100, 0) == m,
           "by key: more than it has is EINVAL, less finds it");
    ks_ps(me)->cred.euid = ks_ps(me)->cred.fsuid = 1000u;
    expect(SYS3(29, 88, 100, 0400) == -VIBEOS_EACCES,
           "by key, root's 0600 segment is not another user's to read (M-113)");
    ks_ps(me)->cred.euid = ks_ps(me)->cred.fsuid = 0u;
    a = SYS3(30, (uint64_t)m, 0, 0);
    b = SYS3(30, (uint64_t)m, 0, 0);
    expect(a > 0 && b > 0 && a != b, "two attachments, at two addresses");
    {
        uint32_t w = 0x5eedf00du, got = 0;

        (void)kf_poke((uint64_t)a + 5000u, &w, 4u);
        (void)kf_peek((uint64_t)b + 5000u, &got, 4u);
        expect(got == 0x5eedf00du,
               "a store through one is seen through the other: one segment, two mappings");
    }
    expect(SYS3(31, (uint64_t)m, LINUX_IPC_STAT, ds) == 0 && st->shm_nattch == 2u && st->shm_segsz == 6000u &&
           st->shm_cpid == 500 && st->shm_lpid == 500, "IPC_STAT: two attached, the size asked for");
    expect(SYS1(67, (uint64_t)b) == 0 && SYS3(31, (uint64_t)m, LINUX_IPC_STAT, ds) == 0 && st->shm_nattch == 1u,
           "shmdt takes one away");
    expect(SYS1(67, (uint64_t)b) == -VIBEOS_EINVAL && SYS1(67, (uint64_t)a + 4096u) == -VIBEOS_EINVAL,
           "shmdt where no attachment starts: EINVAL");
    expect(SYS3(30, (uint64_t)m, (uint64_t)a + 1u, 0) == -VIBEOS_EINVAL &&
           SYS3(30, (uint64_t)m, (uint64_t)a, 0) == -VIBEOS_EINVAL,
           "an unaligned address without SHM_RND, and one that is taken, without SHM_REMAP: EINVAL");
    expect(SYS3(30, (uint64_t)m, 0, LINUX_SHM_REMAP) == -VIBEOS_EINVAL, "SHM_REMAP with no address: EINVAL");

    /* An attachment whose head is unmapped is still one (M-114): the rest
     * starts further into the segment, and counting only regions at offset 0
     * reaped a removed segment that was still mapped. */
    {
        long m2 = SYS3(29, LINUX_IPC_PRIVATE, 8192, LINUX_IPC_CREAT | 0600);
        long c2 = m2 >= 0 ? SYS3(30, (uint64_t)m2, 0, 0) : -1;

        expect(c2 > 0 && SYS2(11, (uint64_t)c2, 4096) == 0 &&
                   SYS3(31, (uint64_t)m2, LINUX_IPC_STAT, ds) == 0 && st->shm_nattch == 1u,
               "an attachment with its first page unmapped is still counted");
        expect(SYS3(31, (uint64_t)m2, LINUX_IPC_RMID, 0) == 0 &&
                   SYS3(29, 777, 4096, 0) == -VIBEOS_ENOENT &&   /* shmget reaps first */
                   SYS3(31, (uint64_t)m2, LINUX_IPC_STAT, ds) == 0,
               "and a segment removed while so attached is kept, past the next shmget's reaping");
        (void)SYS2(11, (uint64_t)c2 + 4096u, 4096);
        expect(SYS3(29, 777, 4096, 0) == -VIBEOS_ENOENT &&
                   SYS3(31, (uint64_t)m2, LINUX_IPC_STAT, ds) == -VIBEOS_EINVAL,
               "unmapped at last, it goes at the next reaping");
    }

    /* A fork's child has the attachment too. */
    {
        long pid = SYS0(57);

        expect(pid > 0 && SYS3(31, (uint64_t)m, LINUX_IPC_STAT, ds) == 0 && st->shm_nattch == 2u,
               "a forked child's copy of the attachment is counted");
        kf_set_current(me);
    }

    /* IPC_RMID while attached: marked, private, kept until nobody has it. */
    expect(SYS3(31, (uint64_t)m, LINUX_IPC_RMID, 0) == 0 && SYS3(31, (uint64_t)m, LINUX_IPC_STAT, ds) == 0 &&
           (st->shm_perm.mode & LINUX_SHM_DEST) && st->shm_perm.key == LINUX_IPC_PRIVATE,
           "removed while attached: SHM_DEST, and its key is gone");
    expect(SYS3(29, 88, 100, 0) == -VIBEOS_ENOENT, "its key finds nothing");
    k = read_whole("/proc/sysvipc/shm", text, sizeof(text));
    expect(k > 0 && strstr(text, "  1600 ") && strstr(text, "                  6000"),
           "/proc/sysvipc/shm shows it with SHM_DEST in its mode");
    expect(SYS3(31, 0, LINUX_SHM_INFO, info) >= 0 && ((linux_shm_info_t *)kf_uptr(info))->used_ids == 1 &&
           ((linux_shm_info_t *)kf_uptr(info))->shm_tot == 2u, "SHM_INFO: one segment, two pages");

    /* The limits a program writes. */
    expect(proc_write("/proc/sys/kernel/shmmax", "8192\n") == 5 &&
           SYS3(29, LINUX_IPC_PRIVATE, 8193, 0600) == -VIBEOS_EINVAL && SYS3(29, LINUX_IPC_PRIVATE, 8192, 0600) >= 0,
           "shmmax lowered: one byte past it is EINVAL");
    expect(SYS3(29, LINUX_IPC_PRIVATE, 4096, LINUX_SHM_HUGETLB | LINUX_IPC_CREAT | 0600) == -VIBEOS_ENOMEM,
           "SHM_HUGETLB: no huge pages to give");
    ks_ps(me)->cred.euid = 1000u;
    expect(SYS3(29, LINUX_IPC_PRIVATE, 4096, LINUX_SHM_HUGETLB | LINUX_IPC_CREAT | 0600) == -VIBEOS_EPERM,
           "and not the superuser's to ask: EPERM");
    ks_ps(me)->cred.euid = 0u;
}

/* ---- POSIX message queues (docs/abi/ L7 step 4) ---------------------------------------- */

static void t_mqueue(void) {
    uint64_t at = kf_ualloc(sizeof(linux_mq_attr_t)), buf = kf_ualloc(8192), prio = kf_ualloc(4);
    linux_mq_attr_t *a = (linux_mq_attr_t *)kf_uptr(at);
    char text[128];
    long q, r, n;
    int me;

    me = fresh(600);
    expect(SYS4(240, ustr(""), 0x42, 0600, 0) == -VIBEOS_ENOENT &&
           SYS4(240, ustr("a/b"), 0x42, 0600, 0) == -VIBEOS_EACCES &&
           SYS4(240, ustr("none"), 0, 0, 0) == -VIBEOS_ENOENT, "names as Linux judges them in mqueue's directory");
    q = SYS4(240, ustr("vq"), 0x42, 0600, 0);
    expect(q >= 0 && SYS3(245, (uint64_t)q, 0, at) == 0 && a->mq_maxmsg == 10 && a->mq_msgsize == 8192 &&
           a->mq_curmsgs == 0, "a queue with the defaults");
    expect(SYS4(240, ustr("vq"), 0xC2, 0600, 0) == -VIBEOS_EEXIST, "O_CREAT | O_EXCL on one that exists: EEXIST");

    /* By priority, highest first; in order of arrival within one. */
    expect(SYS5(242, (uint64_t)q, ustr("low"), 3, 1, 0) == 0 && SYS5(242, (uint64_t)q, ustr("high"), 4, 9, 0) == 0 &&
           SYS5(242, (uint64_t)q, ustr("low2"), 4, 1, 0) == 0, "three sent");
    r = SYS5(243, (uint64_t)q, buf, 8192, prio, 0);
    expect(r == 4 && memcmp(kf_uptr(buf), "high", 4) == 0 && *(uint32_t *)kf_uptr(prio) == 9u, "the highest first");
    r = SYS5(243, (uint64_t)q, buf, 8192, prio, 0);
    n = SYS5(243, (uint64_t)q, kf_ualloc(8192), 8192, 0, 0);
    expect(r == 3 && memcmp(kf_uptr(buf), "low", 3) == 0 && n == 4, "then the rest in order of arrival");
    expect(SYS5(243, (uint64_t)q, buf, 100, 0, 0) == -VIBEOS_EMSGSIZE &&
           SYS5(242, (uint64_t)q, buf, 9000, 0, 0) == -VIBEOS_EMSGSIZE &&
           SYS5(242, (uint64_t)q, buf, 1, 40000, 0) == -VIBEOS_EINVAL,
           "a buffer smaller than mq_msgsize, a message larger: EMSGSIZE; a priority past MQ_PRIO_MAX: EINVAL");
    a->mq_flags = VIBEOS_O_NONBLOCK;
    expect(SYS3(245, (uint64_t)q, at, 0) == 0 && SYS5(243, (uint64_t)q, buf, 8192, 0, 0) == -VIBEOS_EAGAIN,
           "O_NONBLOCK by mq_setattr: an empty queue is EAGAIN");
    r = SYS3(0, (uint64_t)q, buf, 80);
    memcpy(text, kf_uptr(buf), 80);
    text[r > 0 ? r : 0] = 0;
    expect(r > 0 && strncmp(text, "QSIZE:0          NOTIFY:0     SIGNO:0     NOTIFY_PID:0", 52) == 0,
           "reading the queue says what /dev/mqueue would");

    /* A notification, once, and only one process's. */
    {
        uint64_t ev = kf_ualloc(sizeof(linux_sigevent_t));
        linux_sigevent_t *e = (linux_sigevent_t *)kf_uptr(ev);

        memset(e, 0, sizeof(*e));
        e->sigev_notify = LINUX_SIGEV_SIGNAL;
        e->sigev_signo = 10;
        expect(SYS2(244, (uint64_t)q, ev) == 0 && SYS2(244, (uint64_t)q, ev) == -VIBEOS_EBUSY,
               "mq_notify registers once; a second is EBUSY");
        {
            long d = SYS1(32, (uint64_t)q);   /* dup */

            expect(d >= 0 && SYS1(3, (uint64_t)d) == 0 && SYS2(244, (uint64_t)q, ev) == 0,
                   "closing a dup takes the notification back, as Linux's flush does (#35)");
        }
        {
            long d = SYS3(72, (uint64_t)q, 1030 /* F_DUPFD_CLOEXEC */, 0);

            (void)vibeos_fdtable_drop_cloexec(&ks_ps(ks_current())->files);
            expect(d >= 0 && SYS2(244, (uint64_t)q, ev) == 0,
                   "a descriptor exec closes takes the notification back too (#260)");
            linux_locks_exit(ks_id(ks_current())->tgid);
            expect(SYS2(244, (uint64_t)q, ev) == 0,
                   "and a process that ended holds none (#259)");
        }
        e->sigev_notify = LINUX_SIGEV_THREAD;
        expect(SYS2(244, (uint64_t)q, 0) == 0 && SYS2(244, (uint64_t)q, ev) == -VIBEOS_EINVAL,
               "taken back with null; SIGEV_THREAD needs netlink, which is not here");
    }

    /* A message holds at most 500 pages, so no limit may promise more (H-035):
     * a tunable of 16 MiB let a send write page pointers past the header. */
    expect(proc_write("/proc/sys/fs/mqueue/msgsize_max", "16777216\n") == -VIBEOS_EINVAL &&
               proc_write("/proc/sys/fs/mqueue/msgsize_default", "2048001\n") == -VIBEOS_EINVAL &&
               proc_write("/proc/sys/fs/mqueue/msgsize_max", "2048000\n") == 8,
           "msgsize_max and _default stop at what a message can hold");
    (void)proc_write("/proc/sys/fs/mqueue/msgsize_max", "8192\n");

    /* The limit on queues, for anybody but the superuser. */
    expect(proc_write("/proc/sys/fs/mqueue/queues_max", "1\n") == 2, "queues_max lowered to 1");
    ks_ps(me)->cred.euid = ks_ps(me)->cred.fsuid = 1000u;
    expect(SYS4(240, ustr("vq2"), 0x42, 0600, 0) == -VIBEOS_ENOSPC, "another queue past it: ENOSPC");
    expect(SYS4(240, ustr("vq"), 0x2, 0, 0) == -VIBEOS_EACCES && SYS1(241, ustr("vq")) == -VIBEOS_EACCES,
           "root's 0600 queue: no access, and not ours to unlink");
    ks_ps(me)->cred.euid = ks_ps(me)->cred.fsuid = 0u;
    expect(SYS1(241, ustr("vq")) == 0 && SYS1(241, ustr("vq")) == -VIBEOS_ENOENT &&
           SYS5(242, (uint64_t)q, ustr("x"), 1, 0, 0) == 0, "unlinked: the name goes, the open queue stays");
}

/* ---- splice, tee, vmsplice (docs/abi/ L7 step 5) ---------------------------------------- */

static void t_splice(void) {
    uint64_t fds = kf_ualloc(8), fds2 = kf_ualloc(8), buf = kf_ualloc(64), off = kf_ualloc(8), iov = kf_ualloc(32);
    int32_t *p = (int32_t *)kf_uptr(fds), *p2 = (int32_t *)kf_uptr(fds2);
    long file, n;

    (void)fresh(700);
    expect(SYS2(22, fds, 0) == 0 && SYS2(22, fds2, 0) == 0, "two pipes");
    file = SYS3(2, ustr("/tmp/spl"), 0x42, 0644);
    expect(SYS3(1, (uint64_t)file, ustr("0123456789"), 10) == 10, "a file of ten bytes");

    /* File to pipe, from an offset the call keeps. */
    *(uint64_t *)kf_uptr(off) = 2;
    n = SYS6(275, (uint64_t)file, off, (uint64_t)p[1], 0, 5, 0);
    expect(n == 5 && *(uint64_t *)kf_uptr(off) == 7u, "file to pipe: five bytes, and the offset moves");
    /* tee copies and leaves them. */
    n = SYS4(276, (uint64_t)p[0], (uint64_t)p2[1], 64, 0);
    expect(n == 5 && SYS3(0, (uint64_t)p2[0], buf, 64) == 5 && memcmp(kf_uptr(buf), "23456", 5) == 0,
           "tee: the other pipe has them");
    /* Pipe to file at an offset: the bytes the first pipe kept. */
    *(uint64_t *)kf_uptr(off) = 0;
    n = SYS6(275, (uint64_t)p[0], 0, (uint64_t)file, off, 64, 0);
    expect(n == 5 && SYS4(17, (uint64_t)file, buf, 10, 0) == 10 && memcmp(kf_uptr(buf), "2345656789", 10) == 0,
           "pipe to file: written at the offset, and the pipe is empty after");
    expect(SYS6(275, (uint64_t)p[0], 0, (uint64_t)file, 0, 64, LINUX_SPLICE_F_NONBLOCK) == -VIBEOS_EAGAIN,
           "an empty pipe with SPLICE_F_NONBLOCK: EAGAIN");
    expect(SYS6(275, (uint64_t)file, 0, (uint64_t)file, 0, 4, 0) == -VIBEOS_EINVAL &&
           SYS6(275, (uint64_t)p[0], off, (uint64_t)file, 0, 4, 0) == -VIBEOS_ESPIPE &&
           SYS6(275, (uint64_t)p[0], 0, (uint64_t)p2[1], 0, 4, 0x100) == -VIBEOS_EINVAL &&
           SYS4(276, (uint64_t)p[0], (uint64_t)p[1], 4, 0) == -VIBEOS_EINVAL,
           "no pipe, an offset on a pipe, an unknown flag, tee to itself: EINVAL, ESPIPE");

    /* vmsplice: memory into the pipe, and back out. */
    ((uint64_t *)kf_uptr(iov))[0] = ustr("abc");
    ((uint64_t *)kf_uptr(iov))[1] = 3;
    ((uint64_t *)kf_uptr(iov))[2] = ustr("def");
    ((uint64_t *)kf_uptr(iov))[3] = 3;
    expect(SYS4(278, (uint64_t)p[1], iov, 2, 0) == 6, "vmsplice into the pipe: both elements");
    ((uint64_t *)kf_uptr(iov))[0] = buf;
    ((uint64_t *)kf_uptr(iov))[1] = 64;
    expect(SYS4(278, (uint64_t)p[0], iov, 1, 0) == 6 && memcmp(kf_uptr(buf), "abcdef", 6) == 0,
           "vmsplice from the read end: into memory");
    expect(SYS4(278, (uint64_t)file, iov, 1, 0) == -VIBEOS_EBADF, "vmsplice on a file: EBADF");

    /* More than the pipe holds: what fits, and a short count, as Linux - not a
     * wait for the rest (LTP's vmsplice01). The capacity is what F_GETPIPE_SZ
     * says. */
    expect(SYS3(72, (uint64_t)p[1], LINUX_F_GETPIPE_SZ, 0) == (long)VIBEOS_PIPE_BYTES &&
           SYS3(72, (uint64_t)file, LINUX_F_GETPIPE_SZ, 0) == -VIBEOS_EBADF,
           "F_GETPIPE_SZ: a pipe's capacity; EBADF for anything else");
    ((uint64_t *)kf_uptr(iov))[0] = kf_ualloc(VIBEOS_PIPE_BYTES + 1000u);
    ((uint64_t *)kf_uptr(iov))[1] = VIBEOS_PIPE_BYTES + 1000u;
    expect(SYS4(278, (uint64_t)p[1], iov, 1, 0) == (long)VIBEOS_PIPE_BYTES &&
           SYS4(278, (uint64_t)p[1], iov, 1, LINUX_SPLICE_F_NONBLOCK) == -VIBEOS_EAGAIN,
           "vmsplice of more than fits: what fits; then, full, SPLICE_F_NONBLOCK is EAGAIN");
    expect(SYS3(72, (uint64_t)p[1], LINUX_F_SETPIPE_SZ, 4096) == -VIBEOS_EBUSY &&
           SYS3(72, (uint64_t)p[1], LINUX_F_SETPIPE_SZ, 100000) == 131072 &&
           SYS3(72, (uint64_t)p[0], LINUX_F_GETPIPE_SZ, 0) == 131072,
           "F_SETPIPE_SZ: smaller than it holds is EBUSY; a size rounds up to a power of two pages, for both ends");
    ks_ps(ks_current())->cred.euid = 1000u;
    expect(SYS3(72, (uint64_t)p[1], LINUX_F_SETPIPE_SZ, VIBEOS_PIPE_MAX_BYTES + 1u) == -VIBEOS_EPERM,
           "past pipe-max-size, somebody else: EPERM");
    ks_ps(ks_current())->cred.euid = 0u;

    /* More than a page, in one call each: Linux moves what the pipe holds up to
     * the length, and LTP's vmsplice01 splices exactly what it put in. The
     * bounce is one page, so this is the loop's. */
    {
        uint64_t big = kf_ualloc(9000), fds3 = kf_ualloc(8), fds4 = kf_ualloc(8);
        int32_t *p3 = (int32_t *)kf_uptr(fds3), *p4 = (int32_t *)kf_uptr(fds4);
        long f2 = SYS3(2, ustr("/tmp/spl2"), 0x42, 0644);

        memset(kf_uptr(big), 'z', 9000);
        expect(SYS2(22, fds3, 0) == 0 && SYS2(22, fds4, 0) == 0 &&
               SYS3(1, (uint64_t)p3[1], big, 9000) == 9000, "two more pipes, nine thousand bytes in one");
        *(uint64_t *)kf_uptr(off) = 0;
        expect(SYS4(276, (uint64_t)p3[0], (uint64_t)p4[1], 9000, 0) == 9000 &&
               SYS6(275, (uint64_t)p3[0], 0, (uint64_t)f2, off, 9000, 0) == 9000 &&
               *(uint64_t *)kf_uptr(off) == 9000u &&
               SYS6(275, (uint64_t)p3[0], 0, (uint64_t)f2, 0, 10, LINUX_SPLICE_F_NONBLOCK) == -VIBEOS_EAGAIN,
               "splice and tee of more than a page move all of it");
    }
}

static void t_sched_l6(void) {
    uint64_t prm = kf_ualloc(4), ts = kf_ualloc(16), at = kf_ualloc(64), mask = kf_ualloc(16);
    uint64_t c = kf_ualloc(8);
    linux_sched_attr_t *a = (linux_sched_attr_t *)kf_uptr(at);
    vibeos_procstate_t *ps;
    int me, child;
    long pid;

#define PRIO(v) (*(int32_t *)kf_uptr(prm) = (v), prm)
    me = fresh(200);
    ps = ks_ps(me);
    if (!ps) {
        expect(0, "a fresh task has a process");
        return;
    }
    expect(SYS1(146, LINUX_SCHED_FIFO) == 99 && SYS1(147, LINUX_SCHED_RR) == 1 &&
           SYS1(146, LINUX_SCHED_NORMAL) == 0 && SYS1(147, LINUX_SCHED_IDLE) == 0 &&
           SYS1(146, 42) == -VIBEOS_EINVAL, "the priority range per policy, and EINVAL for none");
    expect(SYS1(145, 0) == LINUX_SCHED_NORMAL, "a task starts SCHED_OTHER");
    expect(SYS3(144, 0, LINUX_SCHED_FIFO, PRIO(10)) == 0 && SYS1(145, 0) == LINUX_SCHED_FIFO &&
           ks_task_class(me) == VIBEOS_SCHED_REALTIME && ks_task_rt_prio(me) == 10u,
           "SCHED_FIFO 10 is the REALTIME class at priority 10");
    *(int32_t *)kf_uptr(prm) = 0;
    expect(SYS2(143, 0, prm) == 0 && *(int32_t *)kf_uptr(prm) == 10, "getparam reads it back");
    expect(SYS2(148, 0, ts) == 0 && ((int64_t *)kf_uptr(ts))[0] == 0 && ((int64_t *)kf_uptr(ts))[1] == 0,
           "a FIFO thread has no slice");
    expect(SYS3(144, 0, LINUX_SCHED_RR, PRIO(5)) == 0 && SYS2(148, 0, ts) == 0 &&
           ((int64_t *)kf_uptr(ts))[1] == 100000000, "an RR one has 100 ms");
    expect(SYS3(144, 0, LINUX_SCHED_FIFO, PRIO(0)) == -VIBEOS_EINVAL &&
           SYS3(144, 0, LINUX_SCHED_NORMAL, PRIO(5)) == -VIBEOS_EINVAL &&
           SYS3(144, 0, 42, PRIO(0)) == -VIBEOS_EINVAL && SYS3(144, 0, LINUX_SCHED_FIFO, 0) == -VIBEOS_EINVAL &&
           SYS3(144, (uint64_t)-1, LINUX_SCHED_FIFO, PRIO(5)) == -VIBEOS_EINVAL,
           "a priority outside the policy's range, no policy, no parameter, a negative id: EINVAL");
    expect(SYS3(144, 9999, LINUX_SCHED_FIFO, PRIO(5)) == -VIBEOS_ESRCH && SYS1(145, 9999) == -VIBEOS_ESRCH,
           "nobody by that id: ESRCH");
    expect(SYS2(142, 0, PRIO(7)) == 0 && SYS1(145, 0) == LINUX_SCHED_RR && ks_task_rt_prio(me) == 7u,
           "setparam keeps the policy and changes the priority");
    expect(SYS3(144, 0, LINUX_SCHED_IDLE, PRIO(0)) == 0 && SYS1(145, 0) == LINUX_SCHED_IDLE &&
           ks_task_class(me) == VIBEOS_SCHED_NORMAL, "SCHED_IDLE is reported, and scheduled as NORMAL");

    /* A child gets its parent's policy - unless the parent asked for
     * reset-on-fork, which makes a real-time child SCHED_OTHER. */
    (void)SYS3(144, 0, LINUX_SCHED_RR, PRIO(9));
    pid = SYS0(57);
    child = slot_of_pid(pid);
    expect(pid > 0 && child >= 0 && ks_id(child)->sched_policy == LINUX_SCHED_RR &&
           ks_task_class(child) == VIBEOS_SCHED_REALTIME && ks_task_rt_prio(child) == 9u,
           "a forked child is SCHED_RR 9, as its parent");
    kf_set_current(me);
    expect(SYS3(144, 0, LINUX_SCHED_RR | LINUX_SCHED_RESET_ON_FORK, PRIO(9)) == 0 &&
           SYS1(145, 0) == (long)(LINUX_SCHED_RR | LINUX_SCHED_RESET_ON_FORK),
           "reset-on-fork is kept and reported with the policy");
    pid = SYS0(57);
    child = slot_of_pid(pid);
    expect(pid > 0 && child >= 0 && ks_id(child)->sched_policy == LINUX_SCHED_NORMAL &&
           ks_task_class(child) == VIBEOS_SCHED_NORMAL && !ks_id(child)->sched_reset_on_fork,
           "with reset-on-fork the child is SCHED_OTHER, and the flag does not pass on");
    kf_set_current(me);

    /* Not the superuser: a real-time priority only up to RLIMIT_RTPRIO, and
     * reset-on-fork cannot be taken off. */
    ps->cred.euid = 1000u;
    expect(SYS3(144, 0, LINUX_SCHED_RR, PRIO(9)) == -VIBEOS_EPERM,
           "an unprivileged caller cannot take reset-on-fork off");
    (void)ks_task_set_class(me, VIBEOS_SCHED_NORMAL, 0);
    ks_id(me)->sched_policy = LINUX_SCHED_NORMAL;
    ks_id(me)->sched_reset_on_fork = 0;
    expect(SYS3(144, 0, LINUX_SCHED_FIFO, PRIO(1)) == -VIBEOS_EPERM,
           "an unprivileged caller with no RLIMIT_RTPRIO cannot go real-time");
    ps->rlim_cur[LINUX_RLIMIT_RTPRIO] = 20u;
    expect(SYS3(144, 0, LINUX_SCHED_FIFO, PRIO(20)) == 0 && SYS3(144, 0, LINUX_SCHED_FIFO, PRIO(21)) == -VIBEOS_EPERM,
           "up to its RLIMIT_RTPRIO and no further");
    {
        /* Linux judges the priority before it asks who may change whom, so
         * a priority that is no priority is EINVAL even for a task the caller
         * may not touch. The scheduler would refuse it as well, later: only
         * the order tells the handler's check apart. */
        int other = kf_spawn(201, 201);

        ks_ps(other)->cred.uid = ks_ps(other)->cred.euid = 2000u;
        expect(SYS3(144, 201, LINUX_SCHED_FIFO, PRIO(0)) == -VIBEOS_EINVAL &&
               SYS3(144, 201, LINUX_SCHED_FIFO, PRIO(5)) == -VIBEOS_EPERM,
               "another user's task: a bad priority is EINVAL first, a good one EPERM");
    }
    ps->cred.euid = 0u;

    /* sched_setattr and sched_getattr, and the sizes of a growing structure. */
    memset(a, 0, 64);
    a->size = 0;
    a->sched_policy = LINUX_SCHED_RR;
    a->sched_priority = 3;
    expect(SYS3(314, 0, at, 0) == 0 && ks_task_rt_prio(me) == 3u, "size 0 is the first version");
    a->size = 40;
    expect(SYS3(314, 0, at, 0) == -VIBEOS_E2BIG && a->size == sizeof(linux_sched_attr_t),
           "a size below the first version is E2BIG, with the size this kernel knows written back");
    a->size = 64;
    ((uint8_t *)a)[60] = 1;
    expect(SYS3(314, 0, at, 0) == -VIBEOS_E2BIG, "a larger structure with something set past what is known is E2BIG");
    ((uint8_t *)a)[60] = 0;
    a->size = 64;
    expect(SYS3(314, 0, at, 0) == 0, "and with only zeros past it, fine");
    a->sched_flags = LINUX_SCHED_FLAG_UTIL_CLAMP_MIN;
    expect(SYS3(314, 0, at, 0) == -VIBEOS_EOPNOTSUPP, "utilisation clamping is not supported");
    a->sched_flags = 0;
    expect(SYS3(314, 0, at, 1) == -VIBEOS_EINVAL, "flags are EINVAL");
    a->sched_policy = LINUX_SCHED_NORMAL;
    a->sched_priority = 0;
    a->sched_nice = 5;
    expect(SYS3(314, 0, at, 0) == 0 && ks_task_nice(me) == 5 && ks_task_class(me) == VIBEOS_SCHED_NORMAL,
           "SCHED_OTHER through setattr sets its nice");
    memset(a, 0xEE, 64);
    expect(SYS4(315, 0, at, 48, 0) == 0 && a->size == 48u && a->sched_policy == LINUX_SCHED_NORMAL &&
           a->sched_nice == 5 && ((uint8_t *)a)[48] == 0xEEu,
           "getattr writes as much as the caller asked for, and says how much");
    expect(SYS4(315, 0, at, 47, 0) == -VIBEOS_EINVAL && SYS4(315, 0, at, 64, 1) == -VIBEOS_EINVAL &&
           SYS4(315, 9999, at, 64, 0) == -VIBEOS_ESRCH, "a size below the first version, flags, nobody");

    /* Affinity: Linux's mask is eight bytes here, and a task allowed
     * everywhere reports every core online. */
    expect(SYS3(204, 0, 4, mask) == -VIBEOS_EINVAL, "a mask shorter than Linux's is EINVAL");
    expect(SYS3(204, 0, 16, mask) == 8 && *(uint64_t *)kf_uptr(mask) == 0xFull,
           "getaffinity answers eight bytes, every core online");
    *(uint64_t *)kf_uptr(mask) = 0x2u;
    expect(SYS3(203, 0, 8, mask) == 0 && ks_task_affinity(me) == 0x2u &&
           SYS3(204, 0, 8, mask) == 8 && *(uint64_t *)kf_uptr(mask) == 0x2ull,
           "a task pinned to core 1 says so");
    *(uint64_t *)kf_uptr(mask) = 0x30u;
    expect(SYS3(203, 0, 8, mask) == -VIBEOS_EINVAL, "a mask of cores that are not online is EINVAL");
    *(uint64_t *)kf_uptr(mask) = 0xFu;
    expect(SYS3(203, 0, 8, mask) == 0 && ks_task_affinity(me) == 0u, "all of them is anywhere");
    expect(SYS3(203, (uint64_t)-1, 8, mask) == -VIBEOS_ESRCH, "a negative id is ESRCH, as Linux looks it up");
    *(uint32_t *)kf_uptr(c) = 77u;
    expect(SYS2(309, c, 0) == 0 && *(uint32_t *)kf_uptr(c) == 0u, "getcpu says which core");

    /* I/O priorities: kept, reported, refused as Linux refuses them. */
    expect(SYS2(252, LINUX_IOPRIO_WHO_PROCESS, 0) == 0,
           "a task that set none reports NONE (LTP's ioprio_set02)");
    expect(SYS3(251, LINUX_IOPRIO_WHO_PROCESS, 0, (LINUX_IOPRIO_CLASS_BE << 13) | 3u) == 0 &&
           SYS2(252, LINUX_IOPRIO_WHO_PROCESS, 0) == (long)((LINUX_IOPRIO_CLASS_BE << 13) | 3u),
           "a best-effort level set is the level read back");
    expect(SYS3(251, LINUX_IOPRIO_WHO_PROCESS, 0, (LINUX_IOPRIO_CLASS_BE << 13) | 8u) == -VIBEOS_EINVAL &&
           SYS3(251, LINUX_IOPRIO_WHO_PROCESS, 0, 5u << 13) == -VIBEOS_EINVAL &&
           SYS3(251, 0, 0, LINUX_IOPRIO_CLASS_IDLE << 13) == -VIBEOS_EINVAL,
           "a level past seven, a class Linux does not have, a who it does not have: EINVAL");
    ps->cred.euid = 1000u;
    expect(SYS3(251, LINUX_IOPRIO_WHO_PROCESS, 0, LINUX_IOPRIO_CLASS_RT << 13) == -VIBEOS_EPERM,
           "the real-time class is the superuser's");
    ps->cred.euid = 0u;
    expect(SYS3(251, LINUX_IOPRIO_WHO_PROCESS, 9999, LINUX_IOPRIO_CLASS_IDLE << 13) == -VIBEOS_ESRCH,
           "nobody by that id: ESRCH");

    /* membarrier. */
    expect(SYS3(324, LINUX_MEMBARRIER_CMD_QUERY, 0, 0) == 0x7F, "QUERY says every command but RSEQ's");
    expect(SYS3(324, LINUX_MEMBARRIER_CMD_PRIVATE_EXPEDITED, 0, 0) == -VIBEOS_EPERM,
           "the private expedited barrier before registering is EPERM");
    expect(SYS3(324, LINUX_MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED, 0, 0) == 0 &&
           SYS3(324, LINUX_MEMBARRIER_CMD_PRIVATE_EXPEDITED, 0, 0) == 0 && kf_membarriers(0) == 1u,
           "after it, a barrier on the cores running this process");
    expect(SYS3(324, LINUX_MEMBARRIER_CMD_GLOBAL, 0, 0) == 0 && kf_membarriers(1) == 1u,
           "GLOBAL is a barrier on every core running a program");
    expect(SYS3(324, LINUX_MEMBARRIER_CMD_GET_REGISTRATIONS, 0, 0) ==
               (long)LINUX_MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED,
           "and the registrations are reported");
    expect(SYS3(324, LINUX_MEMBARRIER_CMD_QUERY, 1, 0) == -VIBEOS_EINVAL &&
           SYS3(324, 1u << 7, 0, 0) == -VIBEOS_EINVAL, "flags, and RSEQ's command, are EINVAL");
#undef PRIO
}

/* clone's process forms (docs/abi/ L6 step 3). CLONE_VFORK is the boot's to
 * prove: its parent waits for a child that runs, which the fake never does. */
static void t_clone_l6(void) {
    uint64_t ptid = kf_ualloc(4), ctid = kf_ualloc(4), word = kf_ualloc(4);
    int me, child;
    long pid;

    me = fresh(210);
    ks_id(me)->ppid = 1u;
    /* A mapped page, read and written through each task's own tables: the
     * arena kf_ualloc hands out is nobody's tables, and a store there is seen
     * by every task whether memory is shared or copied - the first version of
     * this test, which a sabotage walked through. */
    word = (uint64_t)MMAP(0, 4096, 3, MAP_PRIV_ANON, -1, 0);
    pid = sys(56, LINUX_CLONE_VM | 17u, 0x7000u, 0, 0, 0, 0, 0);
    child = slot_of_pid(pid);
    expect(pid > 0 && child >= 0 && ks_ps(child) != ks_ps(me) && ks_id(child)->tgid == (uint32_t)pid &&
           ks_id(child)->ppid == 210u,
           "CLONE_VM without CLONE_THREAD is a process of its own, the caller's child");
    expect(child >= 0 && kf_user_sp(child) == 0x7000u, "on the stack clone was given");
    {
        uint32_t seen = 0;

        (void)ks_poke_u32(child, word, 9u);   /* a store through the child's tables */
        (void)kf_peek(word, &seen, 4u);       /* read through the parent's */
        expect(child >= 0 && seen == 9u, "and on the parent's memory: what it stores, the parent reads");
    }
    /* One address space, as one object (M-100): what the child maps is in the
     * parent's list - so the parent can change it, and does not map over it -
     * and the break they move is one break. */
    if (child >= 0) {
        long cm, pm, b0, b1;

        expect(ks_ps(child)->mm == ks_ps(me)->mm && ks_ps(me)->mm->refs == 2u,
               "the child's address space is the parent's, counted twice");
        kf_set_current(child);
        cm = MMAP(0, 4096, 3, MAP_PRIV_ANON, -1, 0);
        b0 = SYS1(12, 0);
        b1 = SYS1(12, (uint64_t)b0 + 8192u);
        kf_set_current(me);
        expect(cm > 0 && SYS3(10, (uint64_t)cm, 4096, 1) == 0,
               "the parent changes the protection of a mapping its CLONE_VM child made");
        pm = MMAP(0, 4096, 3, MAP_PRIV_ANON, -1, 0);
        expect(pm > 0 && pm != cm, "and its own next mapping goes around it");
        expect(b1 == b0 + 8192 && SYS1(12, 0) == b1, "the break the child moved is the parent's");
        {
            /* M-128: a private futex is the address space's, not the
             * process's - keyed by process, these two never met. */
            kf_outcome_t out = KF_RETURNED;

            kf_set_current(child);
            (void)sys(202, word, 128 /* FUTEX_WAIT|PRIVATE */, 9, 0, 0, 0, &out);
            kf_set_current(me);
            expect(out == KF_BLOCKED && SYS3(202, word, 1 | 128 /* FUTEX_WAKE|PRIVATE */, 1) == 1,
                   "a private futex wakes across processes that share one address space");
        }
    }

    pid = sys(56, LINUX_CLONE_PARENT | 17u, 0, 0, 0, 0, 0, 0);
    child = slot_of_pid(pid);
    expect(pid > 0 && child >= 0 && ks_id(child)->ppid == 1u,
           "CLONE_PARENT makes the caller's parent the child's");

    /* The child's word on a mapped page, so that parent and child each have
     * their own copy of it after the fork: kf_ualloc's arena is nobody's
     * tables, and would show one store to both. */
    ctid = (uint64_t)MMAP(0, 4096, 3, MAP_PRIV_ANON, -1, 0);
    *(uint32_t *)kf_uptr(ptid) = 0;
    pid = sys(56, LINUX_CLONE_PARENT_SETTID | LINUX_CLONE_CHILD_SETTID | LINUX_CLONE_CHILD_CLEARTID | 17u,
              0, ptid, ctid, 0, 0, 0);
    child = slot_of_pid(pid);
    expect(pid > 0 && *(uint32_t *)kf_uptr(ptid) == (uint32_t)pid,
           "PARENT_SETTID writes the child's id where the parent said");
    {
        uint32_t mine = 77u;

        (void)kf_peek(ctid, &mine, 4u);
        expect((long)ctid > 0 && mine == 0u, "and CHILD_SETTID does not write it into the parent's copy");
    }
    if (child >= 0) {
        uint32_t seen = 0;

        kf_set_current(child);
        (void)kf_peek(ctid, &seen, 4u);
        kf_set_current(me);
        expect(seen == (uint32_t)pid && ks_id(child)->clear_child_tid == ctid,
               "but into the child's, and CHILD_CLEARTID is the child's join word");
    }
    expect(sys(56, LINUX_CLONE_SIGHAND | 17u, 0, 0, 0, 0, 0, 0) == -VIBEOS_EINVAL,
           "CLONE_SIGHAND without CLONE_VM is EINVAL");
}

/* ---- what LTP's L1 tests found (L3 step 3) --------------------------------------------- */

static void t_ltp_l1(void) {
    uint64_t buf, iov, stx, fds;
    uint64_t *v;
    linux_flock_t fl;
    long fd, dfd, none, i, last = 0;
    int parent, child;
    long pid;

    /* After fresh(): it gives the user arena back, and an address taken before
     * it is the next allocation's. */
    parent = fresh(191);
    buf = kf_ualloc(64);
    iov = kf_ualloc(32);
    stx = kf_ualloc(256);
    fds = kf_ualloc(8);
    v = (uint64_t *)kf_uptr(iov);

    /* M-082 (statx03): a path that is not the program's to read is EFAULT,
     * whatever its first byte is. A PROT_NONE page holds zeros. */
    none = MMAP(0, 4096, 0 /* PROT_NONE */, MAP_PRIV_ANON, -1, 0);
    expect(none > 0 && sys(332, (uint64_t)(uint32_t)-100, (uint64_t)none, 0, 0, stx, 0, 0) == -VIBEOS_EFAULT,
           "statx of a path in memory the program may not read is EFAULT, not ENOENT");
    expect(sys(262, (uint64_t)(uint32_t)-100, (uint64_t)none, stx, 0, 0, 0, 0) == -VIBEOS_EFAULT &&
           sys(262, (uint64_t)(uint32_t)-100, (uint64_t)none, stx, 0x1000 /* AT_EMPTY_PATH */, 0, 0, 0) == -VIBEOS_EFAULT,
           "nor is newfstatat's, with AT_EMPTY_PATH or without");
    expect(sys(268, (uint64_t)(uint32_t)-100, (uint64_t)none, 0600, 0, 0, 0, 0) == -VIBEOS_EFAULT,
           "nor fchmodat's");
    expect(sys(260, (uint64_t)(uint32_t)-100, (uint64_t)none, (uint64_t)(uint32_t)-1, (uint64_t)(uint32_t)-1,
               0x1000 /* AT_EMPTY_PATH */, 0, 0) == -VIBEOS_EFAULT,
           "nor fchownat's under AT_EMPTY_PATH, where an unreadable zero would have named the directory itself");

    /* fchmodat02: an empty path is ENOENT before the directory is looked at. */
    fd = tmp_open("/tmp/l1", 0x42, 0644);
    expect(sys(268, (uint64_t)fd, ustr(""), 0600, 0, 0, 0, 0) == -VIBEOS_ENOENT &&
           sys(268, 99, ustr(""), 0600, 0, 0, 0, 0) == -VIBEOS_ENOENT &&
           sys(268, (uint64_t)fd, ustr("x"), 0600, 0, 0, 0, 0) == -VIBEOS_ENOTDIR,
           "an empty path is ENOENT whatever the directory descriptor is");

    /* preadv02: a length that is not one, and a directory. */
    v[0] = buf;
    v[1] = (uint64_t)-1;
    expect(SYS4(295, (uint64_t)fd, iov, 1, 0) == -VIBEOS_EINVAL && SYS4(296, (uint64_t)fd, iov, 1, 0) == -VIBEOS_EINVAL,
           "preadv and pwritev with a negative length are EINVAL, not EFAULT");
    v[1] = 8;
    dfd = SYS2(2, ustr("/tmp"), 0x10000);
    expect(SYS4(295, (uint64_t)dfd, iov, 1, 0) == -VIBEOS_EISDIR && SYS4(17, (uint64_t)dfd, buf, 8, 0) == -VIBEOS_EISDIR,
           "reading a directory at an offset is EISDIR");
    (void)SYS2(293, fds, 0);
    expect(SYS4(17, (uint64_t)((int32_t *)kf_uptr(fds))[0], buf, 8, 0) == -VIBEOS_ESPIPE, "and a pipe is still ESPIPE");

    /* fallocate02: past the largest offset. */
    expect(SYS4(285, (uint64_t)fd, 1 /* KEEP_SIZE */, 0x7ffffffffffffc00ull, 1024) == -VIBEOS_EFBIG &&
           SYS4(285, (uint64_t)fd, 1, 1024, 0x7ffffffffffffc00ull) == -VIBEOS_EFBIG &&
           SYS4(285, (uint64_t)fd, 1, 0, 4096) == 0,
           "fallocate past the largest offset is EFBIG even when it keeps the size");

    /* A socket of a family there is none of. */
    expect(SYS3(41, 10 /* AF_INET6 */, 1, 0) == -VIBEOS_EAFNOSUPPORT, "an IPv6 socket is EAFNOSUPPORT");

    /* fcntl11: F_GETLK names the first lock in the way, by position. */
    expect(lock_op(fd, 6 /* F_SETLK */, 1 /* F_WRLCK */, 10, 5, 0) == 0 &&
           lock_op(fd, 6, 0 /* F_RDLCK */, 1, 5, 0) == 0, "a write lock at 10, then a read lock at 1");
    pid = SYS0(57);
    child = slot_of_pid(pid);
    kf_set_current(child);
    expect(lock_op(fd, 5 /* F_GETLK */, 1, 0, 0, &fl) == 0 && fl.l_type == 0 /* F_RDLCK */ &&
           fl.l_start == 1 && fl.l_len == 5 && fl.l_pid == 191,
           "another process asking about the whole file is told of the one that starts first");
    kf_set_current(parent);

    /* creat05, fcntl12: a process runs into its own limit, not the machine's. */
    for (i = 0; i < 1100; i++) {
        last = SYS2(2, ustr("/tmp/l1"), 0);
        if (last < 0) {
            break;
        }
    }
    expect(last == -VIBEOS_EMFILE && i > 1000, "opening until refused ends at EMFILE, a thousand files on");
    expect(SYS3(72, 1, 0 /* F_DUPFD */, 1) == -VIBEOS_EMFILE, "and a duplicate is refused the same way");
}

/* ---- sleeping (L3 step 3) ------------------------------------------------------------ */

static void t_sleep(void) {
    uint64_t req = kf_ualloc(16), rem = kf_ualloc(16);
    int64_t *q = (int64_t *)kf_uptr(req), *m = (int64_t *)kf_uptr(rem);
    uint64_t t0;
    int me = fresh(181);
    kf_outcome_t how;

    /* The fake's clock is 100 ticks a second and moves one tick a wait. */
    q[0] = 0;
    q[1] = 250000000;                 /* a quarter of a second: 25 ticks */
    t0 = ks_ticks();
    expect(SYS2(35, req, 0) == 0 && ks_ticks() - t0 >= 26u && ks_ticks() - t0 <= 27u,
           "nanosleep waits the time asked for, and the rest of the tick it began in");
    q[1] = 1;                         /* a nanosecond is still a wait */
    t0 = ks_ticks();
    expect(SYS2(35, req, 0) == 0 && ks_ticks() - t0 >= 2u, "a time shorter than a tick is rounded up, not away");
    q[1] = 0;
    t0 = ks_ticks();
    expect(SYS2(35, req, 0) == 0 && ks_ticks() == t0, "a sleep of nothing returns at once");
    q[1] = 1000000000;
    expect(SYS2(35, req, 0) == -VIBEOS_EINVAL, "a billion nanoseconds is not a timespec");
    q[0] = -1;
    q[1] = 0;
    expect(SYS2(35, req, 0) == -VIBEOS_EINVAL && SYS2(35, 0, 0) == -VIBEOS_EFAULT,
           "nor is a negative second; no request at all is EFAULT");

    /* A signal ends it, and says how much was left. */
    q[0] = 5;
    q[1] = 0;
    m[0] = m[1] = -1;
    (void)ks_signal_raise(me, 10);
    expect(SYS2(35, req, rem) == -VIBEOS_EINTR && ks_id(me)->sys_restart == 0u,
           "a signal ends a sleep with EINTR, and a sleep is not run again");
    expect(m[0] == 5 && m[1] >= 0 && m[1] < 1000000000ll, "and what was left of it is reported");
    ks_id(me)->sig_pending = 0;

    /* clock_nanosleep: until a time, not for one. */
    q[0] = (int64_t)(ks_ticks() / 100u) + 1;
    q[1] = 0;
    expect(sys(230, 1 /* MONOTONIC */, 1 /* TIMER_ABSTIME */, req, 0, 0, 0, 0) == 0 &&
           ks_ticks() >= (uint64_t)q[0] * 100u && ks_ticks() < (uint64_t)q[0] * 100u + 2u,
           "clock_nanosleep with TIMER_ABSTIME sleeps until the clock reads the time");
    t0 = ks_ticks();
    expect(sys(230, 1, 1, req, 0, 0, 0, 0) == 0 && ks_ticks() == t0, "a time already past is no wait");
    q[0] = 0;
    q[1] = 20000000;
    t0 = ks_ticks();
    expect(sys(230, 0 /* REALTIME */, 0, req, 0, 0, 0, 0) == 0 && ks_ticks() - t0 >= 3u,
           "without the flag it is nanosleep on the clock named");
    t0 = ks_ticks();
    expect(sys(230, 11 /* TAI */, 0, req, 0, 0, 0, 0) == 0 && ks_ticks() - t0 >= 3u,
           "and TAI is slept on like the others (L2 step 7)");
    expect(sys(230, 3 /* THREAD_CPUTIME_ID */, 0, req, 0, 0, 0, 0) == -VIBEOS_EOPNOTSUPP &&
           sys(230, 6 /* MONOTONIC_COARSE */, 0, req, 0, 0, 0, 0) == -VIBEOS_EOPNOTSUPP &&
           sys(230, 4 /* MONOTONIC_RAW */, 0, req, 0, 0, 0, 0) == -VIBEOS_EOPNOTSUPP,
           "a thread's CPU time and the raw and coarse clocks have no sleep: EOPNOTSUPP, as Linux");
    expect(sys(230, 1, 2, req, 0, 0, 0, 0) == -VIBEOS_EINVAL && sys(230, 99, 0, req, 0, 0, 0, 0) == -VIBEOS_EINVAL,
           "an unknown flag and an unknown clock are EINVAL");
    q[0] = 0;
    q[1] = 0;
    expect(sys(230, 2 /* PROCESS_CPUTIME_ID */, 1, req, 0, 0, 0, 0) == 0,
           "a CPU time the process has already had is no wait");
    q[1] = 20000000;
    {
        kf_outcome_t cpu_how = KF_RETURNED;

        (void)sys(230, 2, 0, req, 0, 0, 0, &cpu_how);
        expect(cpu_how == KF_BLOCKED,
               "a sleep on the process's own CPU time waits for CPU time, which waiting does not give it");
    }

    /* A sleep longer than anything will wait is a wait, not a wrap to zero. */
    q[0] = 0x7fffffffffffffffll;
    (void)sys(35, req, 0, 0, 0, 0, 0, &how);
    expect(how == KF_BLOCKED, "the longest sleep there is does not return");
}

/* ---- SA_RESTART (L3 step 3) ----------------------------------------------------------- */

/* The register a handler will return to, read out of Linux's frame as a
 * program would: the ucontext is eight bytes above where the handler's stack
 * starts (L2). 0 is the saved rip, 2 the saved rax. */
static uint64_t saved_reg(const struct ks_regs *fr, uint32_t which) {
    const linux_ucontext_t *uc = (const linux_ucontext_t *)kf_uptr(fr->sp + 8u);
    return which == 0u ? uc->uc_mcontext.rip : uc->uc_mcontext.rax;
}

static void t_sa_restart(void) {
    uint64_t act = kf_ualloc(32), stack = kf_ualloc(8192), handler = kf_ualloc(16), restorer = kf_ualloc(16);
    uint64_t *a = (uint64_t *)kf_uptr(act);
    struct ks_regs fr;
    int me = fresh(171);
    long pid;

    pid = SYS0(57);
    kf_set_current(me);
    a[0] = handler;
    a[1] = 0x04000000u | 0x10000000u;    /* SA_RESTORER | SA_RESTART */
    a[2] = restorer;
    a[3] = 0;
    expect(pid > 0 && SYS4(13, 10 /* SIGUSR1 */, act, 0, 8) == 0, "a handler installed with SA_RESTART");

    /* The wait is cut short: the program's answer is EINTR until delivery says
     * otherwise, and the call is remembered. */
    (void)ks_signal_raise(me, 10);
    expect(SYS3(61, (uint64_t)-1, 0, 0) == -VIBEOS_EINTR && ks_id(me)->sys_restart == 62u,
           "waitpid cut short by a signal is EINTR, and remembered as restartable");
    memset(&fr, 0, sizeof(fr));
    fr.ip = 0x1002;
    fr.sp = stack + 8000u;
    fr.ret = (uint64_t)-VIBEOS_EINTR;
    expect(linux_signal_deliver(&fr) == 1 && fr.ip == handler && ks_id(me)->sys_restart == 0u,
           "the handler is entered");
    expect(saved_reg(&fr, 0) == 0x1000 && saved_reg(&fr, 2) == 61u,
           "and returns to the call itself: SA_RESTART runs waitpid again");

    /* Without the flag the program gets its EINTR. */
    ks_id(me)->sig_blocked = 0;
    a[1] = 0x04000000u;
    (void)SYS4(13, 10, act, 0, 8);
    (void)ks_signal_raise(me, 10);
    expect(SYS3(61, (uint64_t)-1, 0, 0) == -VIBEOS_EINTR, "interrupted again");
    memset(&fr, 0, sizeof(fr));
    fr.ip = 0x1002;
    fr.sp = stack + 8000u;
    fr.ret = (uint64_t)-VIBEOS_EINTR;
    expect(linux_signal_deliver(&fr) == 1 && saved_reg(&fr, 0) == 0x1002 &&
           saved_reg(&fr, 2) == (uint64_t)-VIBEOS_EINTR,
           "without SA_RESTART the handler returns after the call, to EINTR");

    /* A signal nobody handles interrupts nothing the program can see. */
    ks_id(me)->sig_blocked = 0;
    (void)ks_signal_raise(me, 17 /* SIGCHLD, default: discarded */);
    expect(SYS3(61, (uint64_t)-1, 0, 0) == -VIBEOS_EINTR, "interrupted by a signal that will be discarded");
    memset(&fr, 0, sizeof(fr));
    fr.ip = 0x1002;
    fr.sp = stack + 8000u;
    fr.ret = (uint64_t)-VIBEOS_EINTR;
    expect(linux_signal_deliver(&fr) == 0 && fr.ip == 0x1000 && fr.ret == 61u,
           "with no handler to run, the call is simply issued again");

    /* And a call nothing interrupted is left alone. */
    memset(&fr, 0, sizeof(fr));
    fr.ip = 0x1002;
    fr.ret = 7;
    expect(SYS0(39) > 0 && ks_id(me)->sys_restart == 0u && linux_signal_deliver(&fr) == 0 &&
           fr.ip == 0x1002 && fr.ret == 7u, "a call that was not interrupted is not restarted");
}

/* ---- signals completed (docs/abi/ L2 step 2) ------------------------------------------ */

#define T_SA_RESTORER 0x04000000u
#define T_SA_SIGINFO  0x00000004u
#define T_SA_ONSTACK  0x08000000u
#define T_SA_NODEFER  0x40000000u
#define T_SA_RESETHAND 0x80000000u

/* Install a handler for `sig` with `flags` (plus SA_RESTORER) through
 * rt_sigaction, as a C library does. */
static void t_handler(uint32_t sig, uint64_t handler, uint64_t flags, uint64_t mask) {
    uint64_t act = kf_ualloc(32);
    uint64_t *a = (uint64_t *)kf_uptr(act);

    a[0] = handler;
    a[1] = flags | T_SA_RESTORER;
    a[2] = 0x3000;          /* the trampoline; never run here */
    a[3] = mask;
    expect(SYS4(13, sig, act, 0, 8) == 0, "a handler is installed");
}

/* Deliver on a frame that was at `ip` with stack `sp`; the handler's frame. */
static int t_deliver(struct ks_regs *fr, uint64_t ip, uint64_t sp) {
    memset(fr, 0, sizeof(*fr));
    fr->ip = ip;
    fr->sp = sp;
    fr->ret = 0x77;
    fr->other[9] = 0xB0B0;   /* rbx: a register nobody but the frame keeps */
    return linux_signal_deliver(fr);
}

static void t_signals_l2(void) {
    uint64_t stack, handler, alt, ss, old, set, info, ts, qi;
    linux_stack_t *ssp, *oldp;
    uint64_t *setp;
    linux_siginfo_t *ip, *qp;
    int64_t *tsp;
    struct ks_regs fr;
    const linux_ucontext_t *uc;
    const linux_siginfo_t *si;
    kf_outcome_t how;
    int me, other;
    uint32_t i;

    /* ---- the frame: what a handler with SA_SIGINFO is handed -------------- */
    me = fresh(301);
    handler = kf_ualloc(16);
    stack = kf_ualloc(16384);
    other = kf_spawn(302, 301);
    t_handler(10, handler, T_SA_SIGINFO, 0);
    ks_id(me)->sig_blocked = 1ull << 12;            /* the program's own mask */
    for (i = 0; i < 512u; i++) {
        g_kf_fpu[i] = (unsigned char)(i * 7u);
    }
    g_kf_fpu[26] = g_kf_fpu[27] = 0;
    kf_set_current(other);
    expect(SYS2(62, 301, 10) == 0, "another process of the session sends SIGUSR1");
    kf_set_current(me);
    expect(t_deliver(&fr, 0x1234, stack + 12000u) == 1 && fr.ip == handler,
           "the handler is entered");
    uc = (const linux_ucontext_t *)kf_uptr(fr.sp + 8u);
    si = (const linux_siginfo_t *)kf_uptr(fr.sp + 8u + sizeof(linux_ucontext_t));
    expect(fr.arg0 == 10u && fr.arg1 == fr.sp + 8u + sizeof(linux_ucontext_t) && fr.arg2 == fr.sp + 8u,
           "its arguments are the signal, the siginfo and the ucontext");
    expect((fr.sp & 15u) == 8u && fr.sp + 512u < stack + 12000u - 128u,
           "entered as if called, below the red zone");
    expect(*(const uint64_t *)kf_uptr(fr.sp) == 0x3000, "returning to the C library's trampoline");
    expect(si->si_signo == 10 && si->si_code == LINUX_SI_USER && si->pid == 302,
           "the siginfo says kill sent it, and who");
    expect(uc->uc_mcontext.rip == 0x1234 && uc->uc_mcontext.rax == 0x77 &&
           uc->uc_mcontext.rbx == 0xB0B0 && uc->uc_mcontext.rsp == stack + 12000u,
           "the ucontext holds the interrupted registers by Linux's names");
    expect(uc->uc_sigmask == (1ull << 11) && uc->uc_stack.ss_flags == LINUX_SS_DISABLE,
           "and the mask to return to - Linux's numbering - and no alternate stack");
    expect(uc->uc_mcontext.fpstate != 0u && (uc->uc_mcontext.fpstate & 63u) == 0u &&
           memcmp(kf_uptr(uc->uc_mcontext.fpstate), g_kf_fpu, LINUX_FPX_SW_OFFSET) == 0 &&
               memcmp(kf_uptr(uc->uc_mcontext.fpstate + 512u), g_kf_fpu + 512, 320) == 0,
           "and the vector registers, 64-aligned, where fpstate says");
    {
        const linux_fpx_sw_bytes_t *sw =
            (const linux_fpx_sw_bytes_t *)kf_uptr(uc->uc_mcontext.fpstate + LINUX_FPX_SW_OFFSET);

        expect((uc->uc_flags & LINUX_UC_FP_XSTATE) && sw->magic1 == LINUX_FP_XSTATE_MAGIC1 &&
                   sw->xstate_size == 832u && sw->extended_size == 836u && sw->xfeatures == 7u &&
                   *(const uint32_t *)kf_uptr(uc->uc_mcontext.fpstate + 832u) == LINUX_FP_XSTATE_MAGIC2,
               "AVX's halves with them, and the frame says so");
    }
    expect(ks_id(me)->sig_blocked == ((1ull << 12) | (1ull << 10)),
           "the signal itself is blocked while its handler runs");

    /* ---- rt_sigreturn reads the frame as the program left it -------------- */
    {
        linux_ucontext_t *w = (linux_ucontext_t *)kf_uptr(fr.sp + 8u);
        uint64_t base = fr.sp + 8u;

        w->uc_mcontext.rip = 0x1300;       /* what a recovering handler does */
        w->uc_mcontext.rax = 0x55;
        w->uc_sigmask = 1ull << 1;         /* SIGINT, in Linux's numbering */
        ((unsigned char *)kf_uptr(w->uc_mcontext.fpstate))[100] = 0xEE;
        ((unsigned char *)kf_uptr(w->uc_mcontext.fpstate))[600] = 0xDD;
        kf_next_sp(base);
        expect(sys(15, 0, 0, 0, 0, 0, 0, &how) == 0x55 && how == 0 &&
               kf_last_frame()->ip == 0x1300 && kf_last_frame()->other[9] == 0xB0B0,
               "rt_sigreturn resumes where the ucontext now says, with its registers");
        expect(ks_id(me)->sig_blocked == (1ull << 2) && g_kf_fpu[100] == 0xEE && g_kf_fpu[600] == 0xDD,
               "and puts back its mask and its vector registers");
        *(uint32_t *)kf_uptr(w->uc_mcontext.fpstate + 832u) = 0;
        kf_next_sp(base);
        expect(sys(15, 0, 0, 0, 0, 0, 0, &how) == 0x55 && how == 0 && g_kf_fpu[100] == 0xEE && g_kf_fpu[600] == 0,
               "a frame without the second mark has FXSAVE's part alone");
        w->uc_mcontext.rip = 0xdead000000000000ull;
        kf_next_sp(base);
        (void)sys(15, 0, 0, 0, 0, 0, 0, &how);
        expect(how == KF_EXITED && kf_exit_code() == 128u + 11u,
               "a resume address outside user memory ends the task with SIGSEGV (H-018)");
    }
    {
        uint64_t u;
        linux_ucontext_t *w;

        me = fresh(303);
        u = kf_ualloc(sizeof(linux_ucontext_t) + 64u);
        w = (linux_ucontext_t *)kf_uptr(u);
        w->uc_mcontext.rip = 0x1300;
        w->uc_mcontext.fpstate = u + 4u;
        kf_next_sp(u);
        (void)sys(15, 0, 0, 0, 0, 0, 0, &how);
        expect(how == KF_EXITED && kf_exit_code() == 128u + 11u, "so does a misaligned vector area");
        w->uc_mcontext.fpstate = 0;
        kf_next_sp(u);
        (void)sys(15, 0, 0, 0, 0, 0, 0, &how);
        expect(how == 0 && kf_last_frame()->ip == 0x1300, "and none at all is allowed, as on Linux");
    }

    /* ---- sigaltstack ------------------------------------------------------ */
    me = fresh(311);
    handler = kf_ualloc(16);
    stack = kf_ualloc(16384);
    alt = kf_ualloc(8192);
    ss = kf_ualloc(24); old = kf_ualloc(24);
    ssp = (linux_stack_t *)kf_uptr(ss);
    oldp = (linux_stack_t *)kf_uptr(old);
    expect(SYS2(131, 0, old) == 0 && oldp->ss_flags == LINUX_SS_DISABLE && oldp->ss_size == 0u,
           "a thread starts with no alternate stack");
    ssp->ss_sp = alt;
    ssp->ss_size = 1024;
    ssp->ss_flags = 0;
    expect(SYS2(131, ss, 0) == -VIBEOS_ENOMEM, "one smaller than MINSIGSTKSZ is refused");
    ssp->ss_size = 8192;
    ssp->ss_flags = 5;
    expect(SYS2(131, ss, 0) == -VIBEOS_EINVAL, "and flags that are not a mode");
    ssp->ss_flags = 0;
    expect(SYS2(131, ss, old) == 0 && SYS2(131, 0, old) == 0 &&
           oldp->ss_sp == alt && oldp->ss_size == 8192u && oldp->ss_flags == 0,
           "one set is reported back");
    t_handler(12, handler, T_SA_SIGINFO | T_SA_ONSTACK, 0);
    t_handler(10, handler, T_SA_SIGINFO, 0);
    (void)ks_signal_raise(me, 12);
    expect(t_deliver(&fr, 0x1234, stack + 12000u) == 1 && fr.sp > alt && fr.sp < alt + 8192u,
           "SA_ONSTACK delivers on it");
    uc = (const linux_ucontext_t *)kf_uptr(fr.sp + 8u);
    expect(uc->uc_stack.ss_sp == alt && uc->uc_stack.ss_flags == 0 && uc->uc_mcontext.rsp == stack + 12000u,
           "and the frame records the stack the program was on");
    kf_next_sp(fr.sp + 256u);
    expect(SYS2(131, ss, 0) == -VIBEOS_EPERM, "it cannot be changed from on it");
    ks_id(me)->sig_blocked = 0;
    (void)ks_signal_raise(me, 10);
    expect(t_deliver(&fr, 0x1234, stack + 12000u) == 1 && fr.sp < stack + 12000u && fr.sp > stack,
           "a handler without SA_ONSTACK runs on the program's own stack");
    ks_id(me)->sig_blocked = 0;
    {
        uint64_t inside = fr.sp;
        (void)ks_signal_raise(me, 12);
        expect(t_deliver(&fr, 0x1234, alt + 4000u) == 1 && fr.sp < alt + 4000u - 128u && fr.sp > alt,
               "already on it, the next frame goes below the one in use, not at its top");
        (void)inside;
    }
    ssp->ss_flags = (int32_t)LINUX_SS_AUTODISARM;
    ks_id(me)->sig_blocked = 0;
    expect(SYS2(131, ss, 0) == 0, "SS_AUTODISARM is accepted");
    (void)ks_signal_raise(me, 12);
    expect(t_deliver(&fr, 0x1234, stack + 12000u) == 1 && ks_id(me)->sas_size == 0u,
           "and disarms the stack while a handler is on it");
    kf_next_sp(fr.sp + 8u);
    (void)sys(15, 0, 0, 0, 0, 0, 0, &how);
    expect(how == 0 && ks_id(me)->sas_size == 8192u && ks_id(me)->sas_sp == alt,
           "rt_sigreturn arms it again from the frame");

    /* ---- SA_NODEFER, SA_RESETHAND ----------------------------------------- */
    me = fresh(321);
    handler = kf_ualloc(16);
    stack = kf_ualloc(16384);
    t_handler(10, handler, T_SA_NODEFER | T_SA_RESETHAND | T_SA_SIGINFO, 0);
    (void)ks_signal_raise(me, 10);
    expect(t_deliver(&fr, 0x1234, stack + 12000u) == 1 &&
           (ks_id(me)->sig_blocked & (1ull << 10)) == 0u && ks_ps(me)->sig_handler[10] == SIG_DFL_ADDR,
           "SA_NODEFER leaves the signal unblocked, SA_RESETHAND delivers once");
    expect((ks_ps(me)->sig_flags[10] & T_SA_SIGINFO) != 0u,
           "and SA_RESETHAND leaves SA_SIGINFO as it was (LTP's sigaction01)");

    /* ---- rt_sigpending, rt_sigsuspend, pause ------------------------------ */
    me = fresh(331);
    handler = kf_ualloc(16);
    stack = kf_ualloc(16384);
    set = kf_ualloc(8);
    setp = (uint64_t *)kf_uptr(set);
    t_handler(10, handler, 0, 0);
    ks_id(me)->sig_blocked = 1ull << 10;
    (void)ks_signal_raise(me, 10);
    (void)ks_signal_raise(me, 12);   /* pending and not blocked: not reported */
    expect(SYS2(127, set, 8) == 0 && *setp == (1ull << 9),
           "rt_sigpending reports a blocked one, Linux-numbered, and only the blocked ones");
    expect(SYS2(127, set, 4) == -VIBEOS_EINVAL, "for a sigset of eight bytes only");
    ks_id(me)->sig_pending &= ~(1ull << 12);
    *setp = 0;
    expect(SYS2(130, set, 8) == -VIBEOS_EINTR && ks_id(me)->sig_saved_valid &&
           ks_id(me)->sig_saved == (1ull << 10) && ks_id(me)->sig_blocked == 0u,
           "rt_sigsuspend waits under its mask, which lets the pending one in");
    expect(t_deliver(&fr, 0x1234, stack + 12000u) == 1 &&
           ((const linux_ucontext_t *)kf_uptr(fr.sp + 8u))->uc_sigmask == (1ull << 9) &&
           !ks_id(me)->sig_saved_valid,
           "and the handler returns to the program's own mask, not the temporary one");
    ks_id(me)->sig_blocked = 0;
    (void)sys(34, 0, 0, 0, 0, 0, 0, &how);
    expect(how == KF_BLOCKED, "pause waits while nothing is pending");
    (void)ks_signal_raise(me, 10);
    expect(SYS0(34) == -VIBEOS_EINTR, "and ends with EINTR when a signal needs handling");
    ks_id(me)->sig_pending = 0;

    /* ---- rt_sigtimedwait --------------------------------------------------- */
    me = fresh(341);
    handler = kf_ualloc(16);
    stack = kf_ualloc(16384);
    other = kf_spawn(342, 341);
    set = kf_ualloc(8); info = kf_ualloc(128); ts = kf_ualloc(16);
    setp = (uint64_t *)kf_uptr(set);
    ip = (linux_siginfo_t *)kf_uptr(info);
    tsp = (int64_t *)kf_uptr(ts);
    ks_id(me)->sig_blocked = (1ull << 10) | (1ull << 12);
    t_handler(12, SIG_IGN_ADDR, 0, 0);
    kf_set_current(other);
    expect(SYS2(62, 341, 12) == 0 && SYS2(62, 341, 10) == 0, "two blocked signals are sent");
    kf_set_current(me);
    *setp = (1ull << 9) | (1ull << 11);
    expect(sys(128, set, info, 0, 8, 0, 0, 0) == 10 && ip->si_signo == 10 && ip->pid == 342 &&
           (ks_id(me)->sig_pending & (1ull << 10)) == 0u,
           "rt_sigtimedwait takes the lowest of the set, with why it came");
    expect(sys(128, set, info, 0, 8, 0, 0, 0) == 12,
           "an ignored signal that is blocked was kept, and is taken");
    tsp[0] = 0;
    tsp[1] = 0;
    expect(sys(128, set, info, ts, 8, 0, 0, 0) == -VIBEOS_EAGAIN, "with nothing pending, a zero wait is EAGAIN");
    tsp[1] = 1000000000;
    expect(sys(128, set, info, ts, 8, 0, 0, 0) == -VIBEOS_EINVAL, "a timespec that is not one is EINVAL");
    (void)sys(128, set, info, 0, 8, 0, 0, &how);
    expect(how == KF_BLOCKED, "without a time it waits");

    /* ---- a pipe larger than one step under its lock (M-219) ---------------- */
    {
        uint64_t fds, from, to;
        const int32_t *p;
        uint32_t bad = 0;

        fresh(350);
        fds = kf_ualloc(8);
        from = kf_ualloc(60000);
        to = kf_ualloc(60000);
        p = (const int32_t *)kf_uptr(fds);
        for (i = 0; i < 60000u; i++) {
            ((uint8_t *)kf_uptr(from))[i] = (uint8_t)(i * 7u + i / 251u);
        }
        expect(SYS1(22, fds) == 0 && SYS3(1, (uint64_t)p[1], from, 60000) == 60000 &&
               SYS3(0, (uint64_t)p[0], to, 60000) == 60000, "one write and one read of 60000 bytes through a pipe");
        for (i = 0; i < 60000u; i++) {
            bad += ((uint8_t *)kf_uptr(to))[i] != (uint8_t)(i * 7u + i / 251u);
        }
        expect(bad == 0u, "and every byte of them in its place");
        expect(SYS3(1, (uint64_t)p[1], from, 16384) == 16384 && SYS3(0, (uint64_t)p[0], to, 60000) == 16384,
               "a read that ends on a step returns what there was");
    }

    /* ---- rt_sigqueueinfo, rt_tgsigqueueinfo -------------------------------- */
    me = fresh(351);
    handler = kf_ualloc(16);
    stack = kf_ualloc(16384);
    other = kf_spawn(352, 351);
    qi = kf_ualloc(128);
    qp = (linux_siginfo_t *)kf_uptr(qi);
    qp->si_code = LINUX_SI_QUEUE;
    qp->pid = 352;
    qp->value = 42;
    kf_set_current(other);
    expect(SYS3(129, 351, 10, qi) == 0 && kf_siginfo(me, 10)->from == VIBEOS_SIG_FROM_QUEUE &&
           kf_siginfo(me, 10)->addr == 42u,
           "rt_sigqueueinfo queues a signal with the sender's value");
    qp->si_code = LINUX_SI_USER;
    expect(SYS3(129, 351, 12, qi) == -VIBEOS_EPERM, "but may not claim kill sent it, to another process");
    expect(SYS3(129, 352, 12, qi) == 0, "to itself it may");
    qp->si_code = LINUX_SI_QUEUE;
    expect(SYS4(297, 999, 351, 12, qi) == -VIBEOS_ESRCH, "rt_tgsigqueueinfo checks the thread is in the group");
    expect(SYS4(297, 351, 351, 12, qi) == 0, "and queues to the thread named");
    kf_set_current(me);
    ks_id(me)->sig_pending = 0;

    /* ---- a fault, given to the program ------------------------------------- */
    me = fresh(361);
    handler = kf_ualloc(16);
    stack = kf_ualloc(16384);
    {
        vibeos_siginfo_t why;

        memset(&why, 0, sizeof(why));
        why.from = VIBEOS_SIG_FROM_FAULT;
        why.trapno = 14;
        why.fault_err = 0x6;          /* a write, from user, to a page not present */
        why.addr = 0x40;
        memset(&fr, 0, sizeof(fr));
        fr.ip = 0x1234;
        fr.sp = stack + 12000u;
        expect(linux_signal_fault(&fr, 11, &why) == 0, "a fault with no handler is the architecture's to kill");
        t_handler(11, handler, T_SA_SIGINFO, 0);
        ks_id(me)->sig_blocked = 1ull << 11;
        expect(linux_signal_fault(&fr, 11, &why) == 0 && (ks_id(me)->sig_pending & (1ull << 11)) == 0u,
               "and one the program blocks, as Linux forces it - nothing left pending behind it");
        ks_id(me)->sig_blocked = 0;
        expect(linux_signal_fault(&fr, 11, &why) == 1 && fr.ip == handler, "with a handler, the program takes it");
        si = (const linux_siginfo_t *)kf_uptr(fr.arg1);
        uc = (const linux_ucontext_t *)kf_uptr(fr.arg2);
        expect(si->si_signo == 11 && si->si_code == LINUX_SEGV_MAPERR && linux_si_addr(si) == 0x40,
               "told the address, and that nothing was mapped there");
        expect(uc->uc_mcontext.rip == 0x1234 && uc->uc_mcontext.trapno == 14u &&
               uc->uc_mcontext.err == 0x6u && uc->uc_mcontext.cr2 == 0x40u,
               "with the faulting rip, trap number, error code and cr2 in the ucontext");
        ks_id(me)->sig_blocked = 0;
        why.fault_err = 0x7;
        memset(&fr, 0, sizeof(fr));
        fr.ip = 0x1234;
        fr.sp = stack + 12000u;
        expect(linux_signal_fault(&fr, 11, &why) == 1 &&
               ((const linux_siginfo_t *)kf_uptr(fr.arg1))->si_code == LINUX_SEGV_ACCERR,
               "a present page refused is SEGV_ACCERR");
        ks_id(me)->sig_blocked = 0;
        why.trapno = 13;
        why.addr = 0x1234;
        memset(&fr, 0, sizeof(fr));
        fr.ip = 0x1234;
        fr.sp = stack + 12000u;
        expect(linux_signal_fault(&fr, 11, &why) == 1 &&
               ((const linux_siginfo_t *)kf_uptr(fr.arg1))->si_code == LINUX_SI_KERNEL &&
               linux_si_addr((const linux_siginfo_t *)kf_uptr(fr.arg1)) == 0u,
               "a general protection fault names no address");
    }

    /* Found by LTP once its timeout worked (L2 step 3). */
    me = fresh(371);
    other = kf_spawn(372, 371);
    ks_id(other)->tgid = 371;            /* a second thread of 371 */
    kf_set_current(me);
    {
        uint64_t q = kf_ualloc(128);
        linux_siginfo_t *qq = (linux_siginfo_t *)kf_uptr(q);

        qq->si_code = LINUX_SI_QUEUE;
        expect(SYS3(129, 372, 10, q) == 0 && SYS2(62, 372, 12) == 0,
               "rt_sigqueueinfo and kill find a process by one of its threads' ids");
    }
    ks_set_ps(other, 0);                 /* on its way out */
    expect(SYS2(62, 372, 15) == 0 && SYS2(200, 372, 15) == 0,
           "a signal to a process that is exiting is not the sender's error");
    expect(SYS3(234, (uint64_t)-1, 371, 10) == -VIBEOS_EINVAL && SYS3(234, 371, 0, 10) == -VIBEOS_EINVAL,
           "tgkill refuses an id that is not positive before looking it up");
    expect(SYS1(121, 0) == (long)ks_id(me)->pgid && SYS1(121, 372) == (long)ks_id(other)->pgid &&
           SYS1(121, 999) == -VIBEOS_ESRCH,
           "getpgid: the caller's group for 0, another's by pid, ESRCH for nobody");
    {
        uint64_t act = kf_ualloc(32);
        uint64_t *aa = (uint64_t *)kf_uptr(act);
        aa[0] = kf_ualloc(16);
        aa[1] = T_SA_RESTORER | T_SA_SIGINFO;
        aa[2] = 0x3000;
        expect(SYS4(13, 10, act, 0, 4) == -VIBEOS_EINVAL && SYS4(14, 0, 0, act, 16) == -VIBEOS_EINVAL,
               "rt_sigaction and rt_sigprocmask refuse a sigset that is not eight bytes");
    }
    expect(SYS3(61, 0x80000000u, 0, 0) == -VIBEOS_ESRCH, "waitpid(INT_MIN) is ESRCH, as Linux says");
}

/* ---- timers (docs/abi/ L2 step 3) --------------------------------------------------- */

static void t_timers(void) {
    uint64_t itv, old, ts, its, sev, idp, set, info, tv, tz, tms;
    linux_itimerval_t *ip, *op;
    linux_itimerspec_t *sp;
    linux_sigevent_t *ev;
    linux_timespec_t *tsp;
    linux_siginfo_t *si;
    int32_t *id;
    kf_outcome_t how;
    int me, other;
    long r;

    /* alarm: seconds, and what was left of the last one. */
    me = fresh(401);
    expect(SYS1(37, 2) == 0, "alarm with none before returns 0");
    expect(SYS1(37, 5) == 2, "a second alarm returns what was left of the first");
    kf_cpu(260, 1);
    expect(SYS1(37, 0) == 2 && (ks_id(me)->sig_pending & (1ull << 14)) == 0u,
           "2.4 seconds left reads as 2, and alarm(0) cancels it");
    expect(SYS1(37, 1) == 0, "nothing was left after a cancel");
    kf_cpu(99, 1);
    expect(SYS1(37, 1) == 1 && (ks_id(me)->sig_pending & (1ull << 14)) == 0u,
           "a hundredth of a second left is still 1, not 0 - 0 would mean none");
    r = sys(34, 0, 0, 0, 0, 0, 0, &how);
    expect(r == -VIBEOS_EINTR && how == 0, "pause is ended by the alarm");
    expect((ks_id(me)->sig_pending & (1ull << 14)) != 0u && kf_siginfo(me, 14)->from == VIBEOS_SIG_FROM_KERNEL,
           "SIGALRM is raised, from the kernel as Linux's alarm is");

    /* setitimer and getitimer. */
    me = fresh(402);
    itv = kf_ualloc(32);
    old = kf_ualloc(32);
    ip = (linux_itimerval_t *)kf_uptr(itv);
    op = (linux_itimerval_t *)kf_uptr(old);
    ip->it_value.tv_sec = 0;
    ip->it_value.tv_usec = 300000;
    ip->it_interval.tv_sec = 0;
    ip->it_interval.tv_usec = 100000;
    expect(SYS3(38, 0, itv, old) == 0 && op->it_value.tv_sec == 0 && op->it_value.tv_usec == 0,
           "setitimer arms ITIMER_REAL, and there was none");
    expect(SYS2(36, 0, old) == 0 && op->it_value.tv_usec == 300000 && op->it_interval.tv_usec == 100000,
           "getitimer reads it back");
    kf_cpu(31, 1);
    expect((ks_id(me)->sig_pending & (1ull << 14)) != 0u, "it fires after its 0.3 seconds");
    ks_id(me)->sig_pending = 0;
    kf_cpu(10, 1);
    expect((ks_id(me)->sig_pending & (1ull << 14)) != 0u, "and again after its period");
    ip->it_value.tv_usec = 1000000;
    expect(SYS3(38, 0, itv, 0) == -VIBEOS_EINVAL && SYS3(38, 3, itv, 0) == -VIBEOS_EINVAL,
           "a timeval that is not one, and a fourth timer, are EINVAL");
    expect(SYS3(38, 0, 0, old) == 0 && op->it_interval.tv_usec == 100000 && SYS2(36, 0, old) == 0 &&
           op->it_value.tv_usec == 0 && op->it_value.tv_sec == 0,
           "no new value disarms it, and says what it was");
    ip->it_value.tv_usec = 50000;
    ip->it_interval.tv_usec = 0;
    ks_id(me)->sig_pending = 0;
    expect(SYS3(38, 1, itv, 0) == 0, "ITIMER_VIRTUAL armed for 5 ticks of user time");
    kf_cpu(10, 0);
    expect((ks_id(me)->sig_pending & (1ull << 26)) == 0u, "time in the kernel does not count for it");
    kf_cpu(5, 1);
    expect((ks_id(me)->sig_pending & (1ull << 26)) != 0u, "user time does: SIGVTALRM");
    expect(SYS3(38, 2, itv, 0) == 0, "ITIMER_PROF armed for 5 ticks");
    kf_cpu(5, 0);
    expect((ks_id(me)->sig_pending & (1ull << 27)) != 0u, "kernel time counts for it: SIGPROF");

    /* POSIX timers. */
    me = fresh(403);
    other = kf_spawn(404, 403);
    its = kf_ualloc(32);
    sev = kf_ualloc(64);
    idp = kf_ualloc(4);
    set = kf_ualloc(8);
    info = kf_ualloc(128);
    sp = (linux_itimerspec_t *)kf_uptr(its);
    ev = (linux_sigevent_t *)kf_uptr(sev);
    id = (int32_t *)kf_uptr(idp);
    si = (linux_siginfo_t *)kf_uptr(info);
    expect(SYS3(222, LINUX_CLOCK_MONOTONIC, 0, idp) == 0 && *id == 0 &&
           SYS3(222, LINUX_CLOCK_MONOTONIC, 0, idp) == 0 && *id == 1,
           "timer_create numbers timers from zero");
    sp->it_value.tv_sec = 0;
    sp->it_value.tv_nsec = 20000000;
    expect(sys(223, 1, 0, its, 0, 0, 0, 0) == 0, "timer_settime arms the second one for 20ms");
    ks_id(me)->sig_blocked = 1ull << 14;
    kf_cpu(3, 1);
    *(uint64_t *)kf_uptr(set) = 1ull << 13;
    expect(sys(128, set, info, 0, 8, 0, 0, 0) == 14 && si->si_code == LINUX_SI_TIMER && si->pid == 1 &&
           si->value == 1u,
           "without a sigevent: SIGALRM, SI_TIMER, the timer's id as its value");
    ev->sigev_signo = 10;
    ev->sigev_notify = LINUX_SIGEV_SIGNAL;
    ev->sigev_value = 0x55;
    expect(SYS3(222, LINUX_CLOCK_REALTIME, sev, idp) == 0 && *id == 2, "one with a sigevent");
    sp->it_value.tv_nsec = 10000000;
    sp->it_interval.tv_nsec = 10000000;
    ks_id(me)->sig_blocked = 1ull << 10;
    expect(sys(223, 2, 0, its, 0, 0, 0, 0) == 0, "periodic, every tick, with its signal blocked");
    kf_cpu(12, 1);
    *(uint64_t *)kf_uptr(set) = 1ull << 9;
    r = sys(128, set, info, 0, 8, 0, 0, 0);
    expect(r == 10 && si->value == 0x55u && si->uid >= 8u && SYS1(225, 2) == (long)si->uid,
           "one signal for many expiries: the rest are its overrun, as timer_getoverrun says");
    expect(sys(224, 2, its, 0, 0, 0, 0, 0) == 0 && sp->it_interval.tv_nsec == 10000000 &&
           sp->it_value.tv_nsec > 0, "timer_gettime reads it");
    expect(SYS1(226, 2) == 0 && sys(224, 2, its, 0, 0, 0, 0, 0) == -VIBEOS_EINVAL &&
           SYS1(226, 2) == -VIBEOS_EINVAL && SYS1(225, 2) == -VIBEOS_EINVAL,
           "timer_delete, and a deleted timer is no timer");
    ev->sigev_notify = LINUX_SIGEV_NONE;
    expect(SYS3(222, LINUX_CLOCK_MONOTONIC, sev, idp) == 0, "SIGEV_NONE");
    sp->it_value.tv_nsec = 50000000;
    sp->it_interval.tv_nsec = 0;
    (void)sys(223, (uint64_t)*id, 0, its, 0, 0, 0, 0);
    kf_cpu(2, 1);
    expect(sys(224, (uint64_t)*id, its, 0, 0, 0, 0, 0) == 0 && sp->it_value.tv_nsec == 30000000,
           "a silent timer still counts down");
    ev->sigev_notify = LINUX_SIGEV_THREAD_ID;
    ev->notify_tid = 999;
    expect(SYS3(222, LINUX_CLOCK_MONOTONIC, sev, idp) == -VIBEOS_EINVAL, "SIGEV_THREAD_ID to no thread");
    ev->notify_tid = 404;
    expect(SYS3(222, LINUX_CLOCK_MONOTONIC, sev, idp) == -VIBEOS_EINVAL,
           "nor to a thread of another process");
    ev->notify_tid = 403;
    ev->sigev_signo = 12;
    expect(SYS3(222, LINUX_CLOCK_MONOTONIC, sev, idp) == 0, "to one of its own");
    ev->sigev_notify = 7;
    expect(SYS3(222, LINUX_CLOCK_MONOTONIC, sev, idp) == -VIBEOS_EINVAL, "an unknown notify is EINVAL");
    ev->sigev_notify = LINUX_SIGEV_SIGNAL;
    ev->sigev_signo = 65;
    expect(SYS3(222, LINUX_CLOCK_MONOTONIC, sev, idp) == -VIBEOS_EINVAL, "so is a signal that does not exist");
    {
        /* No process takes the whole table: past its share, timer_create is
         * EAGAIN for it and not for the next (external review, 2026-10-07). */
        uint32_t made = 0;
        int32_t ids[VIBEOS_PTIMER_MAX];
        int peer = kf_spawn(406, 406);

        while (made < VIBEOS_PTIMER_MAX && SYS3(222, LINUX_CLOCK_MONOTONIC, 0, idp) == 0) {
            ids[made++] = *id;
        }
        expect(SYS3(222, LINUX_CLOCK_MONOTONIC, 0, idp) == -VIBEOS_EAGAIN && made < VIBEOS_PTIMER_MAX,
               "one process's timers stop at its share of the table");
        kf_set_current(peer);
        expect(SYS3(222, LINUX_CLOCK_MONOTONIC, 0, idp) == 0, "and another process can still make one");
        (void)SYS1(226, (uint64_t)*id);
        kf_set_current(me);
        while (made > 0u) {
            (void)SYS1(226, (uint64_t)(uint32_t)ids[--made]);   /* only this block's: the rest are used below */
        }
    }
    expect(SYS3(222, 99, 0, idp) == -VIBEOS_EINVAL && SYS3(222, LINUX_CLOCK_MONOTONIC_RAW, 0, idp) == -VIBEOS_EINVAL,
           "a clock it does not know, and one Linux keeps no timers on, are EINVAL");
    sp->it_value.tv_nsec = 1000000000;
    expect(sys(223, 0, 0, its, 0, 0, 0, 0) == -VIBEOS_EINVAL, "timer_settime refuses a time that is not one");
    sp->it_value.tv_nsec = 0;   /* a valid time, so that only the flag or the id is wrong */
    expect(sys(223, 0, 2, its, 0, 0, 0, 0) == -VIBEOS_EINVAL && sys(223, 77, 0, its, 0, 0, 0, 0) == -VIBEOS_EINVAL,
           "and a bad flag, and a timer that is not there");
    /* Absolute, on the machine's clock. */
    ks_id(me)->sig_pending = 0;
    ks_id(me)->sig_blocked = 0;
    sp->it_value.tv_sec = (int64_t)(ks_ticks() / 100u);
    sp->it_value.tv_nsec = (int64_t)((ks_ticks() % 100u) + 5u) * 10000000;
    if (sp->it_value.tv_nsec >= 1000000000) {
        sp->it_value.tv_sec++;
        sp->it_value.tv_nsec -= 1000000000;
    }
    expect(sys(223, 0, 1, its, 0, 0, 0, 0) == 0, "TIMER_ABSTIME: five ticks from now, as a clock reading");
    kf_cpu(4, 1);
    expect((ks_id(me)->sig_pending & (1ull << 14)) == 0u, "not before the clock reads it");
    kf_cpu(1, 1);
    expect((ks_id(me)->sig_pending & (1ull << 14)) != 0u, "and when it does");
    /* On the process's CPU clock. */
    ks_id(me)->sig_pending = 0;
    expect(SYS3(222, LINUX_CLOCK_PROCESS_CPUTIME_ID, 0, idp) == 0, "a timer on the process's CPU clock");
    sp->it_value.tv_sec = 0;
    sp->it_value.tv_nsec = 30000000;
    (void)sys(223, (uint64_t)*id, 0, its, 0, 0, 0, 0);
    kf_set_current(other);
    kf_cpu(5, 1);
    kf_set_current(me);
    expect((ks_id(me)->sig_pending & (1ull << 14)) == 0u, "another process's time does not count for it");
    kf_cpu(3, 0);
    expect((ks_id(me)->sig_pending & (1ull << 14)) != 0u, "its own does");

    /* The clocks. */
    me = fresh(405);
    ts = kf_ualloc(16);
    tsp = (linux_timespec_t *)kf_uptr(ts);
    expect(SYS2(229, LINUX_CLOCK_REALTIME, ts) == 0 && tsp->tv_sec == 0 && tsp->tv_nsec == 10000000,
           "clock_getres says a tick");
    expect(SYS2(229, LINUX_CLOCK_THREAD_CPUTIME_ID, 0) == 0 && SYS2(229, 99, ts) == -VIBEOS_EINVAL,
           "with nowhere to put it too, and EINVAL for a clock it does not know");
    /* The wall clock moves while the process waits: the two clocks must
     * differ, or a CPU clock that read the wall clock would pass. */
    tsp->tv_sec = 0;
    tsp->tv_nsec = 300000000;
    (void)SYS2(35, ts, 0);
    kf_cpu(7, 1);
    expect(ks_ticks() > 30u && SYS2(228, LINUX_CLOCK_PROCESS_CPUTIME_ID, ts) == 0 && tsp->tv_sec == 0 && tsp->tv_nsec == 70000000,
           "clock_gettime on the process's CPU clock: what it ran");
    expect(SYS2(228, LINUX_CLOCK_THREAD_CPUTIME_ID, ts) == 0 && tsp->tv_nsec == 70000000 &&
           SYS2(228, 99, ts) == -VIBEOS_EINVAL,
           "and on the thread's; an unknown clock is EINVAL, not the wall clock");
    /* A child forked into a slot that has run before starts from nothing:
     * the accounting is the slot's, every tenant's. */
    {
        long cpid = SYS0(57);
        int cslot = -1;
        uint32_t k;

        for (k = 0; k < ks_slots(); k++) {
            if (ks_id((int)k)->pid == (uint32_t)cpid) {
                cslot = (int)k;
            }
        }
        if (cslot >= 0) {
            kf_set_current(cslot);
            kf_cpu(4, 1);
            expect(SYS2(228, LINUX_CLOCK_THREAD_CPUTIME_ID, ts) == 0 && tsp->tv_nsec == 40000000,
                   "a forked child's CPU clock counts its own time only");
            (void)vibeos_task_transition((uint32_t)cslot, VIBEOS_TASK_ZOMBIE, "test");
            (void)vibeos_task_transition((uint32_t)cslot, VIBEOS_TASK_FREE, "test");
            kf_set_current(me);
            cpid = SYS0(57);
            kf_set_current(cslot);
            expect(ks_id(cslot)->pid == (uint32_t)cpid && SYS2(228, LINUX_CLOCK_THREAD_CPUTIME_ID, ts) == 0 &&
                   tsp->tv_nsec == 0 && tsp->tv_sec == 0,
                   "and one forked into the same slot afterwards starts from zero, not from its predecessor's");
            kf_set_current(me);
        } else {
            expect(0, "fork made a child");
        }
    }
    tv = kf_ualloc(16);
    tz = kf_ualloc(8);
    memset(kf_uptr(tz), 0xFF, 8);
    /* The time of day, as time() and CLOCK_REALTIME give it - it gave the
     * uptime, and this test asserted that (M-157). */
    expect(SYS2(96, tv, tz) == 0 &&
               ((linux_timeval_t *)kf_uptr(tv))->tv_sec == (int64_t)((ks_ticks() + ks_wall_base_ticks()) / 100u) &&
               ((linux_timezone_t *)kf_uptr(tz))->tz_minuteswest == 0,
           "gettimeofday: the time of day, and a zone of nothing");
    tms = kf_ualloc(32);
    r = SYS1(100, tms);
    expect(r == (long)ks_ticks() && ((linux_tms_t *)kf_uptr(tms))->tms_utime == 7,
           "times: the clock in USER_HZ, and the CPU time the process ran");
    /* The kernel's part of it is told apart (M-273), the process's own and a
     * reaped child's. */
    {
        const linux_tms_t *t = (const linux_tms_t *)kf_uptr(tms);
        uint64_t ru = kf_ualloc(sizeof(linux_rusage_t));
        const linux_rusage_t *u = (const linux_rusage_t *)kf_uptr(ru);
        long cpid;
        int cslot;

        kf_cpu(3, 0);
        expect(SYS1(100, tms) >= 0 && t->tms_utime == 7 && t->tms_stime == 3 && t->tms_cstime == 0,
               "times: what the kernel spent on the process is stime, not utime");
        expect(SYS2(98, 0, ru) == 0 && u->ru_utime.tv_usec == 70000 && u->ru_stime.tv_usec == 30000,
               "getrusage: the same split");
        expect(SYS2(98, LINUX_RUSAGE_THREAD, ru) == 0 && u->ru_utime.tv_usec == 70000 && u->ru_stime.tv_usec == 30000,
               "and for the thread alone");
        cpid = SYS0(57);
        cslot = ks_task_by_pid((uint32_t)cpid);
        expect(cpid > 0 && cslot >= 0, "fork made a child");
        if (cpid > 0 && cslot >= 0) {
            kf_set_current(cslot);
            kf_cpu(4, 1);
            kf_cpu(6, 0);
            ks_id(cslot)->ev[VIBEOS_EV_MINFLT] = 11;
            ks_id(cslot)->ev[VIBEOS_EV_MAJFLT] = 12;
            ks_id(cslot)->ev[VIBEOS_EV_NVCSW] = 13;
            ks_id(cslot)->ev[VIBEOS_EV_NIVCSW] = 14;
            (void)vibeos_task_transition((uint32_t)cslot, VIBEOS_TASK_ZOMBIE, "test");
            kf_set_current(me);
            expect(SYS4(61, cpid, 0, 0, ru) == cpid && u->ru_utime.tv_usec == 40000 && u->ru_stime.tv_usec == 60000,
                   "wait4: a child's usage, split");
            expect(u->ru_minflt == 11 && u->ru_majflt == 12 && u->ru_nvcsw == 13 && u->ru_nivcsw == 14,
                   "with its page faults and its switches");
            expect(SYS1(100, tms) >= 0 && t->tms_cutime == 4 && t->tms_cstime == 6 && t->tms_stime == 3,
                   "times: the reaped child's, split too");
            expect(SYS2(98, LINUX_RUSAGE_CHILDREN, ru) == 0 && u->ru_utime.tv_usec == 40000 && u->ru_stime.tv_usec == 60000,
                   "and getrusage's children");
            expect(u->ru_minflt == 11 && u->ru_majflt == 12 && u->ru_nvcsw == 13 && u->ru_nivcsw == 14,
                   "and what happened to them");
        }
        /* Nowhere to write the status: said so, and the child is gone all the
         * same, as on Linux (#287). */
        cpid = SYS5(56, 17 /* SIGCHLD */, 0, 0, 0, 0);
        cslot = cpid > 0 ? ks_task_by_pid((uint32_t)cpid) : -1;
        if (cslot >= 0) {
            (void)vibeos_task_transition((uint32_t)cslot, VIBEOS_TASK_ZOMBIE, "test");
        }
        expect(cslot >= 0 && SYS4(61, cpid, 16, 0, 0) == -VIBEOS_EFAULT && SYS4(61, cpid, 0, 0, 0) == -VIBEOS_ECHILD,
               "wait4: a status pointer that takes nothing is EFAULT, the child consumed");
        /* A child that had waited for children of its own passes theirs on. */
        cpid = SYS0(57);
        cslot = ks_task_by_pid((uint32_t)cpid);
        if (cpid > 0 && cslot >= 0) {
            ks_ps(cslot)->cpu_children = 50;
            ks_ps(cslot)->ucpu_children = 20;
            ks_ps(cslot)->ev_children[VIBEOS_EV_MINFLT] = 5;
            ks_id(cslot)->ev[VIBEOS_EV_MINFLT] = 2;
            linux_cpu_children_leave(cslot, ks_ps(cslot));
            (void)vibeos_task_transition((uint32_t)cslot, VIBEOS_TASK_ZOMBIE, "test");
            expect(SYS4(61, cpid, 0, 0, ru) == cpid && u->ru_utime.tv_usec == 200000 && u->ru_stime.tv_usec == 300000 &&
                       SYS1(100, tms) >= 0 && t->tms_cutime == 24 && t->tms_cstime == 36,
                   "wait4 and times: a grandchild's time, waited for by the child");
            expect(u->ru_minflt == 7, "and its page faults");
        }
        /* A thread that ends leaves its time with the process, once. */
        cslot = kf_spawn(499, 1);
        ks_id(cslot)->tgid = ks_id(me)->tgid;
        ks_id(cslot)->is_thread = 1;
        ks_id(cslot)->ev[VIBEOS_EV_MINFLT] = 9;   /* the slot's last tenant's */
        linux_cpu_begin(cslot);
        kf_set_current(cslot);
        kf_cpu(2, 1);
        kf_cpu(1, 0);
        ks_id(cslot)->ev[VIBEOS_EV_MINFLT] += 4;
        ks_id(me)->ev[VIBEOS_EV_MINFLT] = 3;
        kf_set_current(me);
        expect(SYS1(100, tms) >= 0 && t->tms_utime == 9 && t->tms_stime == 4, "times: every thread's time");
        linux_cpu_leave(cslot);
        expect(SYS1(100, tms) >= 0 && t->tms_utime == 9 && t->tms_stime == 4, "and not twice while a thread is ending");
        (void)vibeos_task_transition((uint32_t)cslot, VIBEOS_TASK_ZOMBIE, "test");
        (void)vibeos_task_transition((uint32_t)cslot, VIBEOS_TASK_FREE, "test");
        expect(SYS1(100, tms) >= 0 && t->tms_utime == 9 && t->tms_stime == 4,
               "nor lost once it has ended");
        expect(SYS2(98, 0, ru) == 0 && u->ru_minflt == 7, "nor are its page faults");
        expect(SYS2(98, LINUX_RUSAGE_THREAD, ru) == 0 && u->ru_utime.tv_usec == 70000 && u->ru_minflt == 3,
               "and it is the process's, not the leader's own");
    }
    expect(SYS2(227, LINUX_CLOCK_REALTIME, ts) == -VIBEOS_EPERM, "setting the clock is refused");

    /* A timer that outlives its process is counted, and goes to nobody else:
     * the exit path is supposed to have taken it. */
    {
        uint64_t before = vibeos_mbz_count(VIBEOS_MBZ_PTIMER_ORPHAN);

        me = fresh(406);
        other = kf_spawn(407, 406);
        (void)SYS1(37, 1);
        (void)vibeos_task_transition((uint32_t)me, VIBEOS_TASK_ZOMBIE, "test");
        (void)vibeos_task_transition((uint32_t)me, VIBEOS_TASK_FREE, "test");
        kf_set_current(other);
        kf_cpu(102, 1);
        expect(vibeos_mbz_count(VIBEOS_MBZ_PTIMER_ORPHAN) == before + 1u &&
               (ks_id(other)->sig_pending & (1ull << 14)) == 0u,
               "a timer whose process is gone is ptimer_orphan, and nobody else's alarm");
    }
}

/* ---- limits, usage, priorities (docs/abi/ L2 step 4) ---------------------------------- */

static void t_limits(void) {
    uint64_t rl, rl2, buf, path, ru;
    uint64_t *rp, *rp2;
    int me, other;
    long r, fd, child;
    uint32_t i;

    me = fresh(501);
    rl = kf_ualloc(16);
    rl2 = kf_ualloc(16);
    rp = (uint64_t *)kf_uptr(rl);
    rp2 = (uint64_t *)kf_uptr(rl2);

    /* What a process starts with. */
    expect(SYS2(97, LINUX_RLIMIT_NOFILE, rl) == 0 && rp[0] == 1024u && rp[1] == 1024u,
           "RLIMIT_NOFILE starts at what the descriptor table holds");
    expect(SYS2(97, LINUX_RLIMIT_CORE, rl) == 0 && rp[0] == 0u && rp[1] == LINUX_RLIM64_INFINITY,
           "RLIMIT_CORE starts at 0, as Linux starts it");
    expect(SYS2(97, LINUX_RLIMIT_STACK, rl) == 0 && rp[0] == ks_stack_bytes(),
           "RLIMIT_STACK is the stack this machine gives");
    expect(SYS2(97, 16, rl) == -VIBEOS_EINVAL && SYS2(97, (uint64_t)-1, rl) == -VIBEOS_EINVAL,
           "a resource that does not exist is EINVAL");
    expect(SYS4(302, 0, LINUX_RLIMIT_NOFILE, 0, rl2) == 0 && rp2[0] == 1024u,
           "prlimit64 reads what getrlimit reads");

    /* The rules for changing one. */
    rp[0] = 20;
    rp[1] = 10;
    expect(SYS2(160, LINUX_RLIMIT_NOFILE, rl) == -VIBEOS_EINVAL, "a soft limit above the hard one is EINVAL");
    rp[0] = 2048;
    rp[1] = 2048;
    expect(SYS2(160, LINUX_RLIMIT_NOFILE, rl) == -VIBEOS_EPERM,
           "nobody raises NOFILE past what the table can hold");

    /* NOFILE is the descriptor table's limit. */
    rp[0] = 5;
    rp[1] = 1024;
    expect(SYS2(160, LINUX_RLIMIT_NOFILE, rl) == 0 && ks_ps(me)->files.limit == 5u,
           "setrlimit(RLIMIT_NOFILE) is the table's limit");
    for (i = 0, fd = 0; i < 10u && fd >= 0; i++) {
        fd = SYS1(32, 0);   /* dup */
    }
    expect(fd == -VIBEOS_EMFILE, "and a descriptor past it is EMFILE");

    /* Children inherit limits, nice and personality. */
    me = fresh(502);
    rl = kf_ualloc(16);
    rp = (uint64_t *)kf_uptr(rl);
    rp[0] = 50;
    rp[1] = 60;
    (void)SYS2(160, LINUX_RLIMIT_NOFILE, rl);
    (void)ks_task_set_nice(me, 7);
    expect(SYS1(135, 0x0008) == 0 && SYS1(135, 0xFFFFFFFFu) == 0x0008, "personality is kept and read back");
    child = SYS0(57);
    {
        int cs = -1;
        uint32_t k;
        for (k = 0; k < ks_slots(); k++) {
            if (ks_id((int)k)->pid == (uint32_t)child) {
                cs = (int)k;
            }
        }
        expect(cs >= 0 && ks_ps(cs)->rlim_cur[LINUX_RLIMIT_NOFILE] == 50u &&
               ks_ps(cs)->rlim_max[LINUX_RLIMIT_NOFILE] == 60u && ks_ps(cs)->files.limit == 50u &&
               ks_task_nice(cs) == 7 && ks_ps(cs)->personality == 0x0008u,
               "a forked child has its parent's limits, nice and personality");
    }

    /* FSIZE: a write is cut at the limit, and past it is SIGXFSZ and EFBIG. */
    me = fresh(503);
    rl = kf_ualloc(16);
    rp = (uint64_t *)kf_uptr(rl);
    buf = kf_ualloc(300);
    path = ustr("/tmp/big");
    fd = SYS3(2, path, 0x42, 0644);   /* O_CREAT | O_RDWR */
    rp[0] = 100;
    rp[1] = LINUX_RLIM64_INFINITY;
    expect(fd >= 0 && SYS2(160, LINUX_RLIMIT_FSIZE, rl) == 0, "RLIMIT_FSIZE set to 100 bytes");
    expect(SYS3(1, (uint64_t)fd, buf, 200) == 100, "a write that would pass it is cut at it");
    expect(SYS3(1, (uint64_t)fd, buf, 10) == -VIBEOS_EFBIG && (ks_id(me)->sig_pending & (1ull << VIBEOS_SIGXFSZ)),
           "one at it is EFBIG, with SIGXFSZ");
    ks_id(me)->sig_pending = 0;

    /* DATA: brk may not take the heap past it. */
    {
        uint64_t base = (uint64_t)SYS1(12, 0);
        rp[0] = (base - ks_heap_base()) + 8192u;
        rp[1] = LINUX_RLIM64_INFINITY;
        expect(SYS2(160, LINUX_RLIMIT_DATA, rl) == 0 && (uint64_t)SYS1(12, base + 4096u) == base + 4096u,
               "brk within RLIMIT_DATA moves");
        expect((uint64_t)SYS1(12, base + 65536u) == base + 4096u,
               "and past it stays where it was, as Linux refuses");
    }

    /* CPU: SIGXCPU at the soft limit, SIGKILL at the hard one. */
    me = fresh(504);
    rl = kf_ualloc(16);
    rp = (uint64_t *)kf_uptr(rl);
    rp[0] = 1;
    rp[1] = 2;
    expect(SYS2(160, LINUX_RLIMIT_CPU, rl) == 0, "RLIMIT_CPU of one second, two hard");
    kf_cpu(99, 1);
    expect((ks_id(me)->sig_pending & (1ull << VIBEOS_SIGXCPU)) == 0u, "not before a second has run");
    kf_cpu(1, 1);
    expect((ks_id(me)->sig_pending & (1ull << VIBEOS_SIGXCPU)) != 0u, "SIGXCPU when it has");
    kf_cpu(100, 1);
    expect((ks_id(me)->sig_pending & (1ull << VIBEOS_SIGKILL)) != 0u, "SIGKILL at the hard limit");
    ks_id(me)->sig_pending = 0;

    /* NPROC: counted for a user who is not root. */
    me = fresh(505);
    rl = kf_ualloc(16);
    rp = (uint64_t *)kf_uptr(rl);
    rp[0] = 1;
    rp[1] = 1;
    expect(SYS2(160, LINUX_RLIMIT_NPROC, rl) == 0 && SYS0(57) > 0, "the superuser is not held to RLIMIT_NPROC");
    kf_set_current(me);
    expect(SYS1(105, 1000) == 0 && SYS0(57) == -VIBEOS_EAGAIN,
           "a user at RLIMIT_NPROC cannot fork");
    rp[0] = 1;
    rp[1] = 2;
    expect(SYS2(160, LINUX_RLIMIT_NPROC, rl) == -VIBEOS_EPERM, "nor raise a hard limit");

    /* prlimit64 on another process. */
    me = fresh(506);
    other = kf_spawn(507, 506);
    rl = kf_ualloc(16);
    rp = (uint64_t *)kf_uptr(rl);
    rp[0] = 33;
    rp[1] = 1024;
    expect(SYS4(302, 507, LINUX_RLIMIT_NOFILE, rl, 0) == 0 && ks_ps(other)->rlim_cur[LINUX_RLIMIT_NOFILE] == 33u &&
           ks_ps(other)->files.limit == 33u,
           "prlimit64 changes another process's limit");
    expect(SYS4(302, 999, LINUX_RLIMIT_NOFILE, 0, rl) == -VIBEOS_ESRCH, "and refuses one that does not exist");
    kf_set_current(other);
    (void)SYS1(105, 1000);
    expect(SYS4(302, 506, LINUX_RLIMIT_NOFILE, 0, rl) == -VIBEOS_EPERM,
           "and a user may not reach the superuser's");
    kf_set_current(me);

    /* getrusage. */
    me = fresh(508);
    ru = kf_ualloc(sizeof(linux_rusage_t));
    kf_cpu(5, 1);
    expect(SYS2(98, LINUX_RUSAGE_SELF, ru) == 0 && ((linux_rusage_t *)kf_uptr(ru))->ru_utime.tv_usec == 50000,
           "getrusage(SELF): the CPU time run");
    expect(SYS2(98, LINUX_RUSAGE_THREAD, ru) == 0 && ((linux_rusage_t *)kf_uptr(ru))->ru_utime.tv_usec == 50000 &&
           SYS2(98, 5, ru) == -VIBEOS_EINVAL,
           "RUSAGE_THREAD too; an unknown who is EINVAL");

    /* Priorities: 20 - nice, raw, as Linux answers. */
    me = fresh(509);
    other = kf_spawn(510, 509);
    expect(SYS2(140, LINUX_PRIO_PROCESS, 0) == 20, "getpriority answers 20 - nice");
    expect(SYS3(141, LINUX_PRIO_PROCESS, 0, 5) == 0 && ks_task_nice(me) == 5 && SYS2(140, LINUX_PRIO_PROCESS, 0) == 15,
           "setpriority sets the caller's nice");
    expect(SYS3(141, LINUX_PRIO_PROCESS, 510, 3) == 0 && ks_task_nice(other) == 3,
           "and another's, by pid");
    expect(SYS2(140, LINUX_PRIO_PGRP, 0) == 15 && SYS2(140, LINUX_PRIO_USER, 0) == 17,
           "a group answers for its members only, a user for all its processes: the highest priority");
    expect(SYS3(141, 3, 0, 0) == -VIBEOS_EINVAL && SYS2(140, LINUX_PRIO_PROCESS, 999) == -VIBEOS_ESRCH,
           "an unknown which is EINVAL, nobody is ESRCH");
    expect(SYS3(141, LINUX_PRIO_PROCESS, 0, 40) == 0 && ks_task_nice(me) == 19, "a nice past 19 is 19");
    (void)SYS1(105, 1000);
    expect(SYS3(141, LINUX_PRIO_PROCESS, 0, 10) == -VIBEOS_EACCES,
           "a user may not lower its own nice without RLIMIT_NICE");
    expect(SYS3(141, LINUX_PRIO_PROCESS, 510, 15) == -VIBEOS_EPERM,
           "nor touch the superuser's");
    r = SYS3(141, LINUX_PRIO_PROCESS, 0, 19);
    expect(r == 0, "raising it is anybody's");
}

/* ---- processes (docs/abi/ L2 step 5) ------------------------------------------------- */

/* Fork a child of the current task and return its slot, or -1. */
static int t_fork_child(long *pid_out) {
    long pid = SYS0(57);
    uint32_t k;

    *pid_out = pid;
    for (k = 0; k < ks_slots(); k++) {
        if (pid > 0 && ks_id((int)k)->pid == (uint32_t)pid) {
            return (int)k;
        }
    }
    return -1;
}

/* A stop is the process's, and its parent hears of it once (docs/shell/s1.md
 * step 1): SIGTSTP at its default stops the child, wait4(WUNTRACED) reports
 * it as 0x7f | sig << 8, SIGCONT continues it and wait4(WCONTINUED) reports
 * 0xffff, and waitid says the same in a siginfo. */
static void t_continue_now(int slot) {
    (void)ks_signal_raise(slot, VIBEOS_SIGCONT);
}

static void t_job_stop(void) {
    uint64_t st = kf_ualloc(4), info = kf_ualloc(128);
    linux_siginfo_t *si = (linux_siginfo_t *)kf_uptr(info);
    struct ks_regs fr;
    long pid;
    int me = fresh(78), c;

    c = t_fork_child(&pid);
    expect(c >= 0, "a child to stop");
    if (c < 0) {
        return;
    }
    kf_set_current(c);
    (void)ks_signal_raise(c, VIBEOS_SIGTSTP);
    memset(&fr, 0, sizeof(fr));
    fr.ip = 0x1000;
    expect(linux_signal_deliver(&fr) == 0 && ks_id(c)->signal_stopped == 1u,
           "SIGTSTP at its default stops the child, as Ctrl+Z needs");
    expect(ks_id(c)->stop_sig == VIBEOS_SIGTSTP && ks_id(c)->stop_report == VIBEOS_STOP_REPORT_STOPPED,
           "and the stop is recorded for its parent");
    kf_set_current(me);
    expect(SYS3(61, (uint64_t)pid, st, 1 /* WNOHANG */) == 0, "wait4 without WUNTRACED does not report it");
    expect(SYS3(61, (uint64_t)pid, st, 2 /* WUNTRACED */) == pid && *(int *)kf_uptr(st) == 0x147f,
           "wait4(WUNTRACED) reports the stop: 0x7f | SIGTSTP << 8");
    expect(SYS3(61, (uint64_t)pid, st, 2 | 1) == 0, "once");

    (void)ks_signal_raise(c, VIBEOS_SIGTTIN);
    expect(SYS2(62, (uint64_t)pid, VIBEOS_SIGCONT) == 0 && ks_id(c)->signal_stopped == 0u,
           "SIGCONT continues it");
    expect((ks_id(c)->sig_pending & (1ull << VIBEOS_SIGTTIN)) == 0u, "and throws away a stop still pending");
    memset(si, 0, sizeof(*si));
    expect(sys(247, LINUX_P_PID, (uint64_t)pid, info, LINUX_WCONTINUED | LINUX_WNOWAIT, 0, 0, 0) == 0 &&
           si->pid == (int32_t)pid && si->si_code == LINUX_CLD_CONTINUED,
           "waitid(WCONTINUED|WNOWAIT) looks at the continue");
    expect(SYS3(61, (uint64_t)pid, st, 8 /* WCONTINUED */) == pid && *(int *)kf_uptr(st) == 0xffff,
           "and wait4(WCONTINUED) takes it: 0xffff");

    kf_set_current(c);
    (void)ks_signal_raise(c, VIBEOS_SIGTSTP);
    kf_after_take(t_continue_now);
    memset(&fr, 0, sizeof(fr));
    fr.ip = 0x1000;
    expect(linux_signal_deliver(&fr) == 0 && ks_id(c)->signal_stopped == 0u && ks_id(c)->stop_sig == 0u,
           "a SIGCONT that comes once the stop is taken still calls it off");
    (void)ks_signal_raise(c, VIBEOS_SIGSTOP);
    memset(&fr, 0, sizeof(fr));
    fr.ip = 0x1000;
    (void)linux_signal_deliver(&fr);
    kf_set_current(me);
    memset(si, 0, sizeof(*si));
    expect(sys(247, LINUX_P_PID, (uint64_t)pid, info, LINUX_WSTOPPED, 0, 0, 0) == 0 && si->pid == (int32_t)pid &&
           si->si_code == LINUX_CLD_STOPPED && (uint32_t)si->value == VIBEOS_SIGSTOP,
           "waitid(WSTOPPED) reports SIGSTOP's stop");
    expect(SYS2(62, (uint64_t)pid, VIBEOS_SIGKILL) == 0 && ks_id(c)->signal_stopped == 0u,
           "and SIGKILL ends a stop");
}

/* The terminal's own signals, and its background jobs (docs/shell/s1.md
 * step 2). */
static int t_took(int slot, uint32_t sig) {
    int had = (ks_id(slot)->sig_pending & (1ull << sig)) != 0u;

    ks_id(slot)->sig_pending &= ~(1ull << sig);
    ks_id(slot)->sys_restart = 0;
    return had;
}

static void t_tty_jobs(void) {
    uint64_t n = kf_ualloc(4), buf = kf_ualloc(16), term = kf_ualloc(sizeof(linux_termios_t)), sidp = kf_ualloc(4);
    vibeos_tty_modes_t m;
    int me = fresh(80);

    vibeos_tty_set_session(ks_id(me)->sid);
    ks_set_foreground_pgid(ks_id(me)->pgid);

    kf_type("abc\x03");
    (void)SYS3(16, 0, LINUX_FIONREAD, n);
    expect(t_took(me, VIBEOS_SIGINT) && *(int *)kf_uptr(n) == 0, "Ctrl+C is SIGINT, and what was typed goes");
    kf_type("\x1c");
    (void)SYS3(16, 0, LINUX_FIONREAD, n);
    expect(t_took(me, VIBEOS_SIGQUIT), "Ctrl+\\ is SIGQUIT");
    expect(vibeos_tty_control(26) == 1 && t_took(me, VIBEOS_SIGTSTP), "Ctrl+Z at the key is SIGTSTP, nobody reading");
    expect(vibeos_tty_control(1) == 0, "another control character is a byte");
    vibeos_tty_get(&m);
    m.cc[VIBEOS_TTY_VSUSP] = 0;
    vibeos_tty_set(&m, 0);
    expect(vibeos_tty_control(0) == 0 && !t_took(me, VIBEOS_SIGTSTP), "a character set to 0 is disabled, not NUL's signal");
    m.cc[VIBEOS_TTY_VSUSP] = 26;
    vibeos_tty_set(&m, 0);

    vibeos_tty_get(&m);
    m.lflag |= VIBEOS_TTY_NOFLSH;
    vibeos_tty_set(&m, 0);
    kf_type("x\x03");
    (void)SYS3(16, 0, LINUX_FIONREAD, n);
    m.lflag &= ~VIBEOS_TTY_ICANON;
    vibeos_tty_set(&m, 0);
    (void)SYS3(16, 0, LINUX_FIONREAD, n);
    expect(t_took(me, VIBEOS_SIGINT) && *(int *)kf_uptr(n) == 1, "NOFLSH keeps what was typed");
    (void)SYS3(0, 0, buf, 16);
    m.lflag &= ~(VIBEOS_TTY_ISIG | VIBEOS_TTY_NOFLSH);
    vibeos_tty_set(&m, 0);
    expect(vibeos_tty_control(3) == 0 && !t_took(me, VIBEOS_SIGINT), "with ISIG clear Ctrl+C is no signal");
    kf_type("\x03");
    expect(SYS3(0, 0, buf, 16) == 1 && *(uint8_t *)kf_uptr(buf) == 3u, "and is a byte a raw program reads");
    vibeos_tty_reset();
    vibeos_tty_set_session(ks_id(me)->sid);
    ks_set_foreground_pgid(ks_id(me)->pgid);

    expect(SYS3(16, 0, VIBEOS_IOCTL_GSID, sidp) == 0 && *(uint32_t *)kf_uptr(sidp) == ks_id(me)->sid,
           "TIOCGSID names the session");

    /* Now a background job of that session. */
    ks_set_foreground_pgid(ks_id(me)->pgid + 1000u);
    expect(SYS3(0, 0, buf, 1) == -VIBEOS_EINTR && t_took(me, VIBEOS_SIGTTIN), "a background read is SIGTTIN");
    expect(SYS3(1, 1, ustr("w"), 1) == 1 && !t_took(me, VIBEOS_SIGTTOU), "a background write goes, without TOSTOP");
    (void)SYS3(16, 0, LINUX_TCGETS, term);
    expect(SYS3(16, 0, LINUX_TCSETS, term) == -VIBEOS_EINTR && t_took(me, VIBEOS_SIGTTOU),
           "changing the modes from the background is SIGTTOU");
    ks_ps(me)->sig_handler[VIBEOS_SIGTTOU] = SIG_IGN_ADDR;
    expect(SYS3(16, 0, LINUX_TCSETS, term) == 0, "unless it ignores SIGTTOU, as a shell does");
    ks_ps(me)->sig_handler[VIBEOS_SIGTTOU] = SIG_DFL_ADDR;
    ks_ps(me)->sig_handler[VIBEOS_SIGTTIN] = SIG_IGN_ADDR;
    expect(SYS3(0, 0, buf, 1) == -VIBEOS_EIO, "a background read that ignores SIGTTIN is EIO");
    ks_ps(me)->sig_handler[VIBEOS_SIGTTIN] = SIG_DFL_ADDR;
    kf_set_orphaned_pgid(ks_id(me)->pgid);
    expect(SYS3(0, 0, buf, 1) == -VIBEOS_EIO && !t_took(me, VIBEOS_SIGTTIN), "so is one from an orphaned group");
    kf_set_orphaned_pgid(0);
    vibeos_tty_get(&m);
    m.lflag |= VIBEOS_TTY_TOSTOP;
    ks_set_foreground_pgid(ks_id(me)->pgid);
    vibeos_tty_set(&m, 0);
    ks_set_foreground_pgid(ks_id(me)->pgid + 1000u);
    expect(SYS3(1, 1, ustr("w"), 1) == -VIBEOS_EINTR && t_took(me, VIBEOS_SIGTTOU), "with TOSTOP a write is SIGTTOU");
    vibeos_tty_reset();

    /* Another session's terminal is not this one's. */
    vibeos_tty_set_session(ks_id(me)->sid + 1000u);
    expect(SYS3(16, 0, VIBEOS_IOCTL_GET_PGRP, n) == -VIBEOS_ENOTTY &&
           SYS3(16, 0, VIBEOS_IOCTL_GSID, sidp) == -VIBEOS_ENOTTY, "another session's terminal answers ENOTTY");
    expect(SYS3(0, 1, ustr("w"), 0) == 0, "and no job control applies to it");
    vibeos_tty_set_session(0);
    expect(SYS3(16, 0, VIBEOS_IOCTL_SCTTY, 0) == 0 && SYS3(16, 0, VIBEOS_IOCTL_GSID, sidp) == 0 &&
           *(uint32_t *)kf_uptr(sidp) == ks_id(me)->sid && ks_foreground_pgid() == ks_id(me)->pgid,
           "TIOCSCTTY takes a free terminal for the leader's session");
    {
        /* The console's keyboard, off while a graphic session has it. */
        const uint32_t euid = ks_ps(me)->cred.euid, sid = ks_id(me)->sid;
        uint32_t *mode = (uint32_t *)kf_uptr(n);

        ks_ps(me)->cred.euid = 1000u;
        expect(SYS3(16, 0, LINUX_KDGKBMODE, n) == 0 && *mode == LINUX_K_UNICODE &&
               SYS3(16, 0, LINUX_KDSKBMODE, LINUX_K_OFF) == 0 && SYS3(16, 0, LINUX_KDGKBMODE, n) == 0 &&
               *mode == LINUX_K_OFF && !vibeos_evdev_console(), "KDSKBMODE turns the console's keyboard off");
        expect(SYS3(16, 0, LINUX_KDSKBMODE, LINUX_K_RAW) == -VIBEOS_EINVAL &&
               SYS3(16, 0, LINUX_KDGKBMODE, 0) == -VIBEOS_EFAULT, "a mode there is not, and no room for the answer");
        ks_id(me)->sid = sid + 3000u;
        expect(SYS3(16, 0, LINUX_KDSKBMODE, LINUX_K_UNICODE) == -VIBEOS_EPERM, "another session may not");
        ks_ps(me)->cred.euid = 0;
        expect(SYS3(16, 0, LINUX_KDSKBMODE, LINUX_K_UNICODE) == 0, "but the superuser may");
        ks_id(me)->sid = sid;
        ks_ps(me)->cred.euid = euid;
        (void)SYS3(16, 0, LINUX_KDSKBMODE, LINUX_K_OFF);
        vibeos_term_set_session(vibeos_tty_console(), sid);
        expect(vibeos_evdev_console() == 1, "a new session finds the keyboard on");
        (void)SYS3(16, 0, LINUX_KDSKBMODE, LINUX_K_OFF);
    }
    {
        /* M-260: a group whose leader has exited is still a group - the rest
         * of a pipeline - and the shell puts it in the foreground. A number no
         * task of the session carries is not one. */
        int rest = kf_spawn(7001u, ks_id(me)->sid);

        ks_id(rest)->pgid = 7000u;   /* its leader, 7000, has gone */
        kf_set_current(me);
        *(uint32_t *)kf_uptr(n) = 7000u;
        expect(SYS3(16, 0, VIBEOS_IOCTL_SET_PGRP, n) == 0 && ks_foreground_pgid() == 7000u,
               "TIOCSPGRP takes a group whose leader has exited");
        ks_set_foreground_pgid(ks_id(me)->pgid);   /* else it asks from the background: SIGTTOU */
        *(uint32_t *)kf_uptr(n) = 7002u;
        expect(SYS3(16, 0, VIBEOS_IOCTL_SET_PGRP, n) == -VIBEOS_EPERM && ks_foreground_pgid() == ks_id(me)->pgid,
               "and refuses a number no task of the session carries");
        ks_id(rest)->sid = ks_id(me)->sid + 2000u;   /* out of this session for what follows */
        ks_set_foreground_pgid(ks_id(me)->pgid);
    }
    expect(SYS3(16, 0, VIBEOS_IOCTL_NOTTY, 0) == 0 && SYS3(16, 0, VIBEOS_IOCTL_GSID, sidp) == -VIBEOS_ENOTTY,
           "TIOCNOTTY gives it up");
    expect(vibeos_evdev_console() == 1, "and the console hears its keyboard again");
    (void)t_took(me, VIBEOS_SIGHUP);
    (void)t_took(me, VIBEOS_SIGCONT);

    /* H-045: the end of a session revokes the console descriptions it opened,
     * as Linux's vhangup does - and only those. A process left behind by a
     * logout read the next Password: prompt. */
    {
        long mine = SYS2(2, ustr("/dev/console"), 2);
        uint64_t b = kf_ualloc(4);

        expect(mine >= 0 && SYS3(1, (uint64_t)mine, ustr("x"), 1) == 1, "the session opens the console");
        vibeos_tty_set_session(ks_id(me)->sid);
        vibeos_tty_session_ended(ks_id(me)->sid);
        expect(SYS3(0, (uint64_t)mine, b, 1) == 0 && SYS3(1, (uint64_t)mine, ustr("x"), 1) == -VIBEOS_EIO &&
                   SYS3(16, (uint64_t)mine, LINUX_TCGETS, kf_ualloc(64)) == -VIBEOS_EIO,
               "its end revokes what it opened: end of file, EIO to a write and an ioctl");
        expect(SYS3(1, 1, ustr("y"), 1) == 1, "and leaves the description the kernel opened at boot alone");
        /* M-164: the same answer through every other way in. poll asked the
         * live terminal and reported the next user's keys; the terminal a
         * description is - what NT's console class asks - was the live one. */
        {
            uint64_t pfd = kf_ualloc(8);
            uint8_t *p = (uint8_t *)kf_uptr(pfd);
            vibeos_file_t *f;

            memset(p, 0, 8);
            p[0] = (uint8_t)mine;
            p[4] = 1;   /* POLLIN */
            expect(SYS3(7, pfd, 1, 0) == 1 && (p[6] & 0x10u) != 0u, "a revoked console polls as hung up");
            f = linux_file_get((uint64_t)mine);
            expect(f && vibeos_file_term(f) == 0 && vibeos_file_term(linux_file_get(1)) != 0,
                   "and has no terminal to give any personality; the kernel's own still does");
            if (f) {
                vibeos_file_put(f);
            }
            vibeos_file_put(linux_file_get(1));
        }
        (void)SYS1(3, (uint64_t)mine);
        (void)t_took(me, VIBEOS_SIGHUP);
        (void)t_took(me, VIBEOS_SIGCONT);
    }
    vibeos_tty_reset();
    ks_set_foreground_pgid(0);
}

/* A terminal is an instance (docs/shell/s1.md step 3): a second one, behind a
 * backend of the test's, shares nothing with the console - modes, typed line,
 * foreground group, session - and takes its bytes and shows its echo there. */
static const char *g_term_in;
static char g_term_shown[32];
static uint32_t g_term_n;

/* Bytes left to give by count rather than to the string's end, so that a NUL
 * can be typed; 0 for the string as it is. */
static uint32_t g_term_left;

static int term_getc(void *ctx) {
    (void)ctx;
    if (g_term_left > 0u) {
        g_term_left--;
        return (uint8_t)*g_term_in++;
    }
    return g_term_in && *g_term_in ? (uint8_t)*g_term_in++ : -1;
}

static void term_echo(void *ctx, char c) {
    (void)ctx;
    if (g_term_n + 1u < sizeof(g_term_shown)) {
        g_term_shown[g_term_n++] = c;
        g_term_shown[g_term_n] = 0;
    }
}

static void term_rub(void *ctx) {
    (void)ctx;
    if (g_term_n > 0u) {
        g_term_shown[--g_term_n] = 0;
    }
}

static void t_term_instances(void) {
    static const vibeos_term_ops_t ops = {.getc = term_getc, .echo = term_echo, .rub = term_rub};
    static vibeos_term_t a;
    uint64_t buf = kf_ualloc(16), pg = kf_ualloc(4);
    vibeos_tty_modes_t m, con;
    vibeos_tty_size_t sz = {.rows = 50, .cols = 132};
    vibeos_tty_size_t consz;
    int me = fresh(81);

    memset(&a, 0, sizeof(a));
    a.ops = &ops;
    g_term_n = 0;
    g_term_shown[0] = 0;
    vibeos_term_reset(&a);
    vibeos_tty_get(&con);
    vibeos_term_get(&a, &m);
    m.lflag &= ~VIBEOS_TTY_ECHOE;
    m.cc[VIBEOS_TTY_VINTR] = 7;
    vibeos_term_set(&a, &m, 0);
    vibeos_tty_get(&m);
    expect(m.cc[VIBEOS_TTY_VINTR] == con.cc[VIBEOS_TTY_VINTR] && m.lflag == con.lflag,
           "a terminal's modes are its own: the console's did not move");
    vibeos_term_set_size(&a, &sz);
    vibeos_tty_get_size(&consz);
    expect(consz.rows == 25u, "and so is its size");

    vibeos_term_reset(&a);
    g_term_in = "hix\x7fo\n";
    expect(vibeos_term_read(&a, buf, 16, 1) == 4 && memcmp(kf_uptr(buf), "hio\n", 4) == 0,
           "a line typed on it, edited, is read from it");
    expect(strcmp(g_term_shown, "hio\n") == 0, "and shown where its backend shows it");
    expect(vibeos_tty_pending() == 0u, "none of it reached the console");
    g_term_in = 0;

    /* M-160. IUTF8: an erase after "è" takes both of its bytes - it left 0xC3
     * in the line, and a password with an accent hashed differently. */
    vibeos_term_reset(&a);
    g_term_n = 0;
    g_term_shown[0] = 0;
    g_term_in = "p\xc3\xa8\x7fw\n";
    expect(vibeos_term_read(&a, buf, 16, 1) == 3 && memcmp(kf_uptr(buf), "pw\n", 3) == 0,
           "IUTF8: an erase takes a whole UTF-8 character");
    /* ECHOCTL: a control character typed is shown as ^X, not sent raw - an ESC
     * echoed as itself starts a sequence on the screen - and an erase takes
     * both cells back. */
    vibeos_term_reset(&a);
    g_term_n = 0;
    g_term_shown[0] = 0;
    g_term_in = "a\x1b\n";
    expect(vibeos_term_read(&a, buf, 16, 1) == 3 && strcmp(g_term_shown, "a^[\n") == 0,
           "ECHOCTL: an ESC typed is shown as ^[");
    vibeos_term_reset(&a);
    g_term_n = 0;
    g_term_shown[0] = 0;
    g_term_in = "a\x1b\x7f\n";
    expect(vibeos_term_read(&a, buf, 16, 1) == 2 && strcmp(g_term_shown, "a\n") == 0,
           "and an erase takes back both of its cells");
    /* A special character set to 0 is disabled: a NUL typed is a byte, not
     * the end of the file. */
    {
        vibeos_tty_modes_t mm;

        vibeos_term_reset(&a);
        vibeos_term_get(&a, &mm);
        mm.cc[VIBEOS_TTY_VEOF] = 0;
        vibeos_term_set(&a, &mm, 0);
        g_term_in = "x\0y\n";
        g_term_left = 4;   /* the NUL is a byte typed, not the string's end */
        expect(vibeos_term_read(&a, buf, 16, 1) == 4 && memcmp(kf_uptr(buf), "x\0y\n", 4) == 0,
               "VEOF set to 0 is disabled: a NUL typed is a byte of the line");
        g_term_left = 0;
        g_term_in = 0;
    }
    g_term_in = 0;

    vibeos_term_set_session(&a, ks_id(me)->sid);
    vibeos_tty_set_session(ks_id(me)->sid + 1000u);
    ks_set_foreground_pgid(4242u);
    expect(vibeos_term_ioctl(&a, VIBEOS_IOCTL_SCTTY, 0) == 0 && a.fg == 0u, "already this session's: nothing to do");
    a.fg = ks_id(me)->pgid;
    expect(vibeos_term_ioctl(&a, VIBEOS_IOCTL_GET_PGRP, pg) == 0 && *(uint32_t *)kf_uptr(pg) == ks_id(me)->pgid,
           "its foreground group is its own");
    expect(ks_foreground_pgid() == 4242u, "and not the console's");
    expect(vibeos_term_control(&a, 3) == 1 && (ks_id(me)->sig_pending & (1ull << VIBEOS_SIGINT)) != 0u,
           "Ctrl+C on it signals its foreground group");
    ks_id(me)->sig_pending = 0;
    a.fg = ks_id(me)->pgid + 1000u;
    expect(vibeos_term_job_check(&a, VIBEOS_SIGTTIN) == -VIBEOS_RESTART_CALL, "a job is background on it by its group");
    ks_id(me)->sig_pending = 0;
    vibeos_tty_reset();
    ks_set_foreground_pgid(0);
}

/* Pseudo-terminals (docs/shell/s1.md step 4). Every answer here was read off
 * the host's Linux first. Everything non-blocking: the fake has one thread. */
static void t_pty(void) {
    uint64_t np = kf_ualloc(4), buf = kf_ualloc(64), un = kf_ualloc(4), ws = kf_ualloc(8), st = kf_ualloc(sizeof(linux_stat_t));
    linux_stat_t sb;
    linux_winsize_t *w = (linux_winsize_t *)kf_uptr(ws);
    char name[24];
    long m, s, r;
    int me = fresh(82);
    const uint64_t RW_NB = 2u | VIBEOS_O_NONBLOCK | VIBEOS_O_NOCTTY;

    m = SYS2(2, ustr("/dev/ptmx"), RW_NB);
    expect(m >= 3 && SYS3(16, (uint64_t)m, (uint64_t)(int64_t)(int32_t)VIBEOS_IOCTL_GPTN, np) == 0,
           "/dev/ptmx makes a pair and names it, the request sign-extended as a C library's int is");
    snprintf(name, sizeof(name), "/dev/pts/%u", *(uint32_t *)kf_uptr(np));
    expect(SYS2(2, ustr(name), RW_NB) == -VIBEOS_EIO, "its slave is locked until the master says");
    expect(SYS3(0, (uint64_t)m, buf, 8) == -VIBEOS_EAGAIN, "no slave yet: the master waits, it is not a hangup");
    *(uint32_t *)kf_uptr(un) = 0;
    expect(SYS3(16, (uint64_t)m, VIBEOS_IOCTL_SPTLCK, un) == 0, "TIOCSPTLCK unlocks it");
    s = SYS2(2, ustr(name), RW_NB);
    expect(s >= 3 && SYS2(5, (uint64_t)s, st) == 0 && (memcpy(&sb, kf_uptr(st), sizeof(sb)), 1) &&
           sb.st_rdev == ((136u << 8) | *(uint32_t *)kf_uptr(np)) && (sb.st_mode & 0777u) == 0620u,
           "the slave is (136, N), 0620");
    {
        /* What musl's ttyname does: readlink /proc/self/fd/N, then stat that
         * path and keep it only if it is the descriptor's own file - st_dev
         * and st_ino equal to fstat's. login found no name for a pty this way
         * (H-045). */
        char link[48];
        uint64_t lb = kf_ualloc(64), st2 = kf_ualloc(sizeof(linux_stat_t));
        linux_stat_t byname;
        long ln;

        snprintf(link, sizeof(link), "/proc/self/fd/%ld", s);
        ln = SYS3(89, ustr(link), lb, 63);
        if (ln > 0) {
            ((char *)kf_uptr(lb))[ln] = 0;
        }
        expect(ln > 0 && strcmp((char *)kf_uptr(lb), name) == 0 && SYS2(4, ustr(name), st2) == 0 &&
                   (memcpy(&byname, kf_uptr(st2), sizeof(byname)), 1) && byname.st_dev == sb.st_dev &&
                   byname.st_ino == sb.st_ino,
               "ttyname's question: the descriptor's link names its pts, and stat of the name is the same file");
        if (!(ln > 0 && byname.st_dev == sb.st_dev && byname.st_ino == sb.st_ino)) {
            printf("  (link=%s dev %llx/%llx ino %llx/%llx)\n", ln > 0 ? (char *)kf_uptr(lb) : "?",
                   (unsigned long long)byname.st_dev, (unsigned long long)sb.st_dev,
                   (unsigned long long)byname.st_ino, (unsigned long long)sb.st_ino);
        }
    }
    expect(dir_type("/dev", "ptmx") == 2 && dir_type("/dev", "pts") == 4, "/dev lists ptmx and the pts directory");

    expect(SYS3(1, (uint64_t)m, ustr("hi\n"), 3) == 3, "the master types");
    r = SYS3(0, (uint64_t)m, buf, 16);
    expect(r == 4 && memcmp(kf_uptr(buf), "hi\r\n", 4) == 0, "and the echo comes back to it, nobody reading the slave");
    r = SYS3(0, (uint64_t)s, buf, 16);
    expect(r == 3 && memcmp(kf_uptr(buf), "hi\n", 3) == 0, "the slave reads the line");
    expect(SYS3(1, (uint64_t)s, ustr("a\nb"), 3) == 3, "the slave writes");
    r = SYS3(0, (uint64_t)m, buf, 16);
    expect(r == 4 && memcmp(kf_uptr(buf), "a\r\nb", 4) == 0, "and the master reads it, a newline as CR LF");
    expect(SYS3(1, (uint64_t)m, ustr("ab\x7f" "c\n"), 5) == 5 && SYS3(0, (uint64_t)s, buf, 16) == 3 &&
           memcmp(kf_uptr(buf), "ac\n", 3) == 0, "the slave's line discipline edits what the master types");
    (void)SYS3(0, (uint64_t)m, buf, 32);

    /* Packet mode, and the slave by its master: what a terminal window uses. */
    {
        uint64_t on = kf_ualloc(4);
        long peer, fl;

        *(uint32_t *)kf_uptr(on) = 1;
        expect(SYS3(16, (uint64_t)s, VIBEOS_IOCTL_PKT, on) == -VIBEOS_ENOTTY &&
               SYS3(16, (uint64_t)m, VIBEOS_IOCTL_PKT, 0x1000u) == -VIBEOS_EFAULT &&
               SYS3(16, (uint64_t)m, VIBEOS_IOCTL_PKT, on) == 0, "TIOCPKT is the master's, from the caller's own memory");
        *(uint32_t *)kf_uptr(on) = 7;
        expect(SYS3(16, (uint64_t)m, VIBEOS_IOCTL_GPKT, on) == 0 && *(uint32_t *)kf_uptr(on) == 1u, "and TIOCGPKT says so");
        expect(SYS3(0, (uint64_t)m, buf, 16) == -VIBEOS_EAGAIN, "nothing written is no packet");
        expect(SYS3(1, (uint64_t)s, ustr("abc"), 3) == 3, "the slave writes");
        memset(kf_uptr(buf), 'x', 16);
        expect(SYS3(0, (uint64_t)m, buf, 1) == 1 && *(char *)kf_uptr(buf) == 0, "a read of one byte has room for the kind alone");
        expect(SYS3(0, (uint64_t)m, buf, 3) == 3 && memcmp(kf_uptr(buf), "\0ab", 3) == 0 &&
               SYS3(0, (uint64_t)m, buf, 16) == 2 && memcmp(kf_uptr(buf), "\0c", 2) == 0,
               "each read of the master: a zero, then as much as fits");
        *(uint32_t *)kf_uptr(on) = 0;
        expect(SYS3(16, (uint64_t)m, VIBEOS_IOCTL_PKT, on) == 0 && SYS3(1, (uint64_t)s, ustr("d"), 1) == 1 &&
               SYS3(0, (uint64_t)m, buf, 16) == 1 && *(char *)kf_uptr(buf) == 'd', "and off, the bytes alone");
        peer = SYS3(16, (uint64_t)m, VIBEOS_IOCTL_GPTPEER, RW_NB | VIBEOS_O_CLOEXEC);
        fl = SYS3(72, (uint64_t)peer, 1 /* F_GETFD */, 0);
        expect(peer >= 3 && fl == 1 && SYS3(1, (uint64_t)peer, ustr("p"), 1) == 1 && SYS3(0, (uint64_t)m, buf, 16) == 1 &&
               *(char *)kf_uptr(buf) == 'p', "TIOCGPTPEER opens the slave, close-on-exec as asked");
        (void)SYS1(3, (uint64_t)peer);
        expect(SYS3(16, (uint64_t)s, VIBEOS_IOCTL_GPTPEER, RW_NB) == -VIBEOS_ENOTTY, "and only from its master");
    }

    /* The session's terminal, and what it is told. */
    vibeos_term_t *pt = (vibeos_term_t *)0;
    {
        long t2;
        expect(vibeos_term_of_session(ks_id(me)->sid) == pt, "a session holds no terminal until it takes one");
        expect(SYS2(2, ustr("/dev/tty"), 2) == -VIBEOS_ENXIO, "and /dev/tty is ENXIO");
        expect(SYS3(16, (uint64_t)s, VIBEOS_IOCTL_SCTTY, 0) == 0, "TIOCSCTTY on the slave takes it");
        t2 = SYS2(2, ustr("/dev/tty"), RW_NB);
        expect(t2 >= 3 && SYS3(1, (uint64_t)t2, ustr("z"), 1) == 1 && SYS3(0, (uint64_t)m, buf, 1) == 1 &&
               *(char *)kf_uptr(buf) == 'z', "/dev/tty is now the pseudo-terminal, not the console");
        (void)SYS1(3, (uint64_t)t2);
    }
    w->ws_row = 40;
    w->ws_col = 100;
    w->ws_xpixel = w->ws_ypixel = 0;
    expect(SYS3(16, (uint64_t)m, LINUX_TIOCSWINSZ, ws) == 0 && (ks_id(me)->sig_pending & (1ull << VIBEOS_SIGWINCH)) != 0u,
           "a new size from the master is SIGWINCH to the foreground");
    ks_id(me)->sig_pending = 0;
    expect(SYS3(16, (uint64_t)m, LINUX_TIOCSWINSZ, ws) == 0 && ks_id(me)->sig_pending == 0u, "the same size is not");
    memset(w, 0, sizeof(*w));
    expect(SYS3(16, (uint64_t)s, LINUX_TIOCGWINSZ, ws) == 0 && w->ws_row == 40u, "and the slave reads it");
    expect(SYS3(1, (uint64_t)m, ustr("\x03"), 1) == 1 && (ks_id(me)->sig_pending & (1ull << VIBEOS_SIGINT)) != 0u,
           "Ctrl+C from the master signals the foreground group");
    ks_id(me)->sig_pending = 0;
    (void)SYS3(0, (uint64_t)m, buf, 16);   /* its ^C */
    /* Behind a finished line nobody has read: taking input stops at the line,
     * so only acting on the byte as it is written reaches this one. */
    expect(SYS3(1, (uint64_t)m, ustr("x\n\x03"), 3) == 3 && (ks_id(me)->sig_pending & (1ull << VIBEOS_SIGINT)) != 0u,
           "Ctrl+C behind an unread line still signals at once");
    ks_id(me)->sig_pending = 0;
    (void)SYS3(0, (uint64_t)s, buf, 16);
    (void)SYS3(0, (uint64_t)m, buf, 16);

    *(uint32_t *)kf_uptr(un) = 1;
    (void)SYS3(16, (uint64_t)m, VIBEOS_IOCTL_PKT, un);   /* the next pair in its place must not have it */
    /* The master goes. */
    (void)SYS1(3, (uint64_t)m);
    expect((ks_id(me)->sig_pending & (1ull << VIBEOS_SIGHUP)) != 0u, "the master's close is SIGHUP to the session");
    ks_id(me)->sig_pending = 0;
    expect(SYS3(0, (uint64_t)s, buf, 8) == 0, "the slave then reads end of file");
    expect(SYS3(1, (uint64_t)s, ustr("x"), 1) == -VIBEOS_EIO, "and writes EIO");
    expect(SYS2(2, ustr(name), RW_NB) == -VIBEOS_ENOENT, "and its name has gone");
    expect(vibeos_term_of_session(ks_id(me)->sid) == pt, "the session has no terminal any more");
    (void)SYS1(3, (uint64_t)s);

    /* And the other way: every slave closed. */
    m = SYS2(2, ustr("/dev/ptmx"), RW_NB);
    (void)SYS3(16, (uint64_t)m, VIBEOS_IOCTL_GPTN, np);
    expect(*(uint32_t *)kf_uptr(np) == 0u || 1, "a number");
    snprintf(name, sizeof(name), "/dev/pts/%u", *(uint32_t *)kf_uptr(np));
    *(uint32_t *)kf_uptr(un) = 0;
    (void)SYS3(16, (uint64_t)m, VIBEOS_IOCTL_SPTLCK, un);
    s = SYS2(2, ustr(name), RW_NB);
    (void)SYS3(1, (uint64_t)s, ustr("left"), 4);
    (void)SYS1(3, (uint64_t)s);
    expect(SYS3(0, (uint64_t)m, buf, 16) == 4, "with its slave closed the master reads what is left");
    expect(SYS3(0, (uint64_t)m, buf, 16) == -VIBEOS_EIO, "then EIO");
    expect(SYS3(1, (uint64_t)m, ustr("x"), 1) == 1, "and may still write");
    (void)SYS1(3, (uint64_t)m);
    {
        long held[VIBEOS_PTY_MAX + 1u];
        uint32_t i, got = 0;

        for (i = 0; i < VIBEOS_PTY_MAX + 1u; i++) {
            held[i] = SYS2(2, ustr("/dev/ptmx"), RW_NB);
            got += held[i] >= 0;
        }
        expect(got == VIBEOS_PTY_MAX && held[VIBEOS_PTY_MAX] == -VIBEOS_ENOSPC,
               "every pair taken, and one more is ENOSPC");
        expect(vibeos_term_registered() >= VIBEOS_PTY_MAX,
               "and every one of them is a registered terminal (M-259)");
        for (i = 0; i < VIBEOS_PTY_MAX; i++) {
            (void)SYS1(3, (uint64_t)held[i]);
        }
        /* One user cannot take them all: what is left is everybody else's. */
        ks_ps(me)->cred.euid = 1000u;
        for (got = 0, i = 0; i < VIBEOS_PTY_PER_USER + 1u; i++) {
            held[i] = SYS2(2, ustr("/dev/ptmx"), RW_NB);
            got += held[i] >= 0;
        }
        expect(got == VIBEOS_PTY_PER_USER && held[VIBEOS_PTY_PER_USER] == -VIBEOS_ENOSPC,
               "a user holds its share of pairs at most");
        ks_ps(me)->cred.euid = 0u;
        held[VIBEOS_PTY_PER_USER + 1u] = SYS2(2, ustr("/dev/ptmx"), RW_NB);
        expect(held[VIBEOS_PTY_PER_USER + 1u] >= 0, "and root still gets one");
        (void)SYS1(3, (uint64_t)held[VIBEOS_PTY_PER_USER + 1u]);
        for (i = 0; i < VIBEOS_PTY_PER_USER; i++) {
            (void)SYS1(3, (uint64_t)held[i]);
        }
        held[0] = SYS2(2, ustr("/dev/ptmx"), RW_NB);
        expect(held[0] >= 0, "and a closed pair is free again");
        (void)SYS1(3, (uint64_t)held[0]);
    }
    expect(kf_lock_imbalance() == 0, "the terminal released every lock it took");
}

/* The child in `slot` ends with `code`, or killed by `sig`. */
static void t_child_ends(int slot, uint32_t code, uint32_t sig) {
    ks_id(slot)->exit_code = code;
    ks_id(slot)->exit_signal = sig;
    ks_id(slot)->exit_uid = 77;
    (void)vibeos_task_transition((uint32_t)slot, VIBEOS_TASK_ZOMBIE, "test");
}

static void t_processes(void) {
    uint64_t st, ru, info, idp, args, set;
    linux_siginfo_t *si;
    long pid, pid2, r;
    int me, c1, c2, fd;

    /* wait4 by group: 0 is the caller's, -pgid another's. */
    me = fresh(601);
    st = kf_ualloc(4);
    ru = kf_ualloc(sizeof(linux_rusage_t));
    c1 = t_fork_child(&pid);
    kf_set_current(me);
    c2 = t_fork_child(&pid2);
    kf_set_current(me);
    ks_id(c2)->pgid = 999;            /* the second child in a group of its own */
    t_child_ends(c1, 3, 0);
    t_child_ends(c2, 4, 0);
    expect(SYS3(61, (uint64_t)-999, st, 0) == pid2 && *(int *)kf_uptr(st) == (4 << 8),
           "waitpid(-pgid) reaps a child of that group");
    expect(sys(61, 0, st, 0, ru, 0, 0, 0) == pid && *(int *)kf_uptr(st) == (3 << 8),
           "waitpid(0) a child of the caller's group, with its rusage");
    expect(SYS3(61, 0, st, 0) == -VIBEOS_ECHILD, "and then there are none");
    /* Each probed on Linux 5.15 first (#72, #73, #76, #77). */
    c1 = t_fork_child(&pid);
    kf_set_current(me);
    t_child_ends(c1, 5, 0);
    expect(sys(61, (uint64_t)-1, st, 0, 0x20000000ull, 0, 0, 0) == -VIBEOS_EFAULT &&
               SYS3(61, (uint64_t)-1, st, 0) == -VIBEOS_ECHILD,
           "wait4 with a rusage it cannot write is EFAULT, the child reaped all the same (#72)");
    expect(SYS1(124, 1ull << 32) == (long)ks_id(me)->sid, "getsid reads its pid as 32 bits: 0 (#73)");
    {
        long m = SYS6(9, 0, 4096, 3, 0x22, (uint64_t)-1, 0);
        uint64_t rl = kf_ualloc(16), pf = kf_ualloc(32u * 8u);

        expect(m > 0 && SYS3(10, (uint64_t)m, 4096, 0x11) == -VIBEOS_EINVAL &&
                   SYS3(10, (uint64_t)m, 4096, 0x9 /* PROT_SEM */) == 0,
               "mprotect refuses a protection bit Linux does not know (#76)");
        ((uint64_t *)kf_uptr(rl))[0] = 16;
        ((uint64_t *)kf_uptr(rl))[1] = 16;
        memset(kf_uptr(pf), 0xFF, 32u * 8u);
        expect(SYS2(160, 7 /* RLIMIT_NOFILE */, rl) == 0 && SYS3(7, pf, 32, 0) == -VIBEOS_EINVAL &&
                   SYS3(7, pf, 16, 0) == 0,
               "poll's nfds is bounded by RLIMIT_NOFILE (#77)");
    }

    /* A leader is not reported while a thread of its process is still on its
     * way out (M-117): kill(pid, 0) answered 0 after the reap. */
    me = fresh(603);
    c1 = t_fork_child(&pid);
    kf_set_current(me);
    c2 = t_fork_child(&pid2);          /* made into a thread of the first */
    kf_set_current(me);
    ks_id(c2)->tgid = (uint32_t)pid;
    ks_id(c2)->is_thread = 1;
    t_child_ends(c1, 0, 6);
    expect(SYS3(61, (uint64_t)pid, st, 1u /* WNOHANG */) == 0,
           "a zombie leader with a thread still running is not reaped");
    expect(SYS3(61, (uint64_t)-1, st, 1u /* WNOHANG */) == 0,
           "nor by a wait for any child");
    (void)vibeos_task_transition((uint32_t)c2, VIBEOS_TASK_ZOMBIE, "test");
    (void)vibeos_task_transition((uint32_t)c2, VIBEOS_TASK_FREE, "test");
    expect(SYS3(61, (uint64_t)pid, st, 1u /* WNOHANG */) == pid &&
           *(int *)kf_uptr(st) == 6,
           "and is, killed by its signal, once the last thread is gone");

    /* waitid. */
    me = fresh(602);
    info = kf_ualloc(128);
    si = (linux_siginfo_t *)kf_uptr(info);
    c1 = t_fork_child(&pid);
    kf_set_current(me);
    expect(sys(247, LINUX_P_PID, (uint64_t)pid, info, LINUX_WEXITED | 1u /* WNOHANG */, 0, 0, 0) == 0 &&
           si->pid == 0 && si->si_signo == 0,
           "waitid with WNOHANG and nothing ended: 0, and a record of zeroes");
    t_child_ends(c1, 0, 9);
    expect(sys(247, LINUX_P_PID, (uint64_t)pid, info, LINUX_WEXITED | LINUX_WNOWAIT, 0, 0, 0) == 0 &&
           si->si_signo == 17 && si->si_code == LINUX_CLD_KILLED && si->pid == (int32_t)pid &&
           si->uid == 77u && (int32_t)si->value == 9 &&
           vibeos_task_state((uint32_t)c1) == VIBEOS_TASK_ZOMBIE,
           "waitid says who ended and how, and WNOWAIT leaves it to be reaped");
    expect(sys(247, LINUX_P_ALL, 0, info, LINUX_WEXITED, 0, 0, 0) == 0 && si->pid == (int32_t)pid &&
           vibeos_task_state((uint32_t)c1) == VIBEOS_TASK_FREE,
           "and without it, reaps");
    expect(sys(247, LINUX_P_ALL, 0, info, 0, 0, 0, 0) == -VIBEOS_EINVAL &&
           sys(247, 9, 0, info, LINUX_WEXITED, 0, 0, 0) == -VIBEOS_EINVAL &&
           sys(247, LINUX_P_PID, 0, info, LINUX_WEXITED, 0, 0, 0) == -VIBEOS_EINVAL,
           "no event asked for, an unknown idtype, a pid of 0: EINVAL");
    expect(sys(247, LINUX_P_ALL, 0, info, LINUX_WEXITED, 0, 0, 0) == -VIBEOS_ECHILD, "no children: ECHILD");

    /* pidfds. */
    me = fresh(603);
    info = kf_ualloc(128);
    si = (linux_siginfo_t *)kf_uptr(info);
    c1 = t_fork_child(&pid);
    kf_set_current(me);
    fd = (int)SYS2(434, (uint64_t)pid, 0);
    expect(fd >= 0, "pidfd_open names a child");
    expect(SYS2(434, 0, 0) == -VIBEOS_EINVAL && SYS2(434, 9999, 0) == -VIBEOS_ESRCH &&
           SYS2(434, (uint64_t)pid, 1) == -VIBEOS_EINVAL,
           "pid 0, nobody and an unknown flag are refused");
    expect(SYS4(424, (uint64_t)fd, 15, 0, 0) == 0 && (ks_id(c1)->sig_pending & (1ull << 15)) != 0u,
           "pidfd_send_signal reaches the process it names");
    expect(SYS4(424, (uint64_t)fd, 15, 0, 1) == -VIBEOS_EINVAL && SYS4(424, 0, 15, 0, 0) == -VIBEOS_EBADF,
           "a flag, or a descriptor that is not a pidfd, is refused");
    t_child_ends(c1, 5, 0);
    expect(sys(247, LINUX_P_PIDFD, (uint64_t)fd, info, LINUX_WEXITED, 0, 0, 0) == 0 && si->pid == (int32_t)pid,
           "waitid(P_PIDFD) waits for it");
    /* The slot is free now; a new child may take it and even its number. */
    c2 = t_fork_child(&pid2);
    kf_set_current(me);
    if (c2 == c1) {
        ks_id(c2)->pid = ks_id(c2)->tgid = (uint32_t)pid;   /* the number reused too */
    }
    expect(SYS4(424, (uint64_t)fd, 15, 0, 0) == -VIBEOS_ESRCH,
           "once reaped, a pidfd names nobody - not whoever has the slot or the number now");

    /* clone3. */
    me = fresh(604);
    args = kf_ualloc(sizeof(linux_clone_args_t));
    idp = kf_ualloc(4);
    {
        linux_clone_args_t *a = (linux_clone_args_t *)kf_uptr(args);
        a->flags = LINUX_CLONE_PIDFD;
        a->exit_signal = 17;
        a->pidfd = idp;
        *(int *)kf_uptr(idp) = -7;
        r = SYS2(435, args, sizeof(*a));
        expect(r > 0 && *(int *)kf_uptr(idp) >= 0, "clone3 forks, and CLONE_PIDFD hands back a pidfd");
        kf_set_current(me);
        expect(SYS2(435, args, 32) == -VIBEOS_EINVAL && SYS2(435, args, 200) == -VIBEOS_E2BIG,
               "a structure too small is EINVAL, a larger one than known E2BIG");
        a->flags = 0;
        a->set_tid = kf_ualloc(8);
        a->set_tid_size = 1;
        expect(SYS2(435, args, sizeof(*a)) == -VIBEOS_EINVAL, "a chosen pid is refused");
        a->set_tid = 0;
        a->set_tid_size = 0;
        a->stack_size = 4096;
        expect(SYS2(435, args, sizeof(*a)) == -VIBEOS_EINVAL, "a stack size with no stack is refused");
        a->stack = 0xFFFFFFFFFFFFF000ull;
        a->stack_size = 0x2000;
        expect(SYS2(435, args, sizeof(*a)) == -VIBEOS_EINVAL, "a stack whose top wraps is refused (#43)");
    }

    /* execveat's flags. */
    me = fresh(605);
    expect(sys(322, (uint64_t)(uint32_t)-100, ustr("/x"), 0, 0, 0x4, 0, 0) == -VIBEOS_EINVAL,
           "execveat refuses a flag it does not know");
    (void)set;
}

/* ---- M-078, M-079 ------------------------------------------------------------------- */

static void sibling_moves_the_break(vibeos_procstate_t *ps) {
    ps->mm->brk_cur += 0x5000u;
    ps->mm->mmap_cur += 0x9000u;
}

static void t_fork_snapshot_and_groups(void) {
    int parent, child, grand;
    uint64_t brk0, cur0;
    long pid, gpid;

    /* M-078: the child's break and cursor are the ones its regions were cloned
     * beside, whatever a sibling does the moment the lock is released. */
    parent = fresh(151);
    (void)SYS1(12, 0x10000000ull + 8192u);
    (void)MMAP(0, 4096, 3, MAP_PRIV_ANON, -1, 0);
    brk0 = ks_ps(parent)->mm->brk_cur;
    cur0 = ks_ps(parent)->mm->mmap_cur;
    kf_on_mm_unlock(sibling_moves_the_break);
    pid = SYS0(57);
    child = slot_of_pid(pid);
    expect(pid > 0 && child >= 0 && ks_ps(parent)->mm->brk_cur == brk0 + 0x5000u,
           "a sibling moved the break as fork let go of the lock");
    expect(ks_ps(child)->mm->brk_cur == brk0 && ks_ps(child)->mm->mmap_cur == cur0,
           "the child's break and cursor belong to the address space it was given");
    ks_ps(parent)->mm->brk_cur = brk0;
    ks_ps(parent)->mm->mmap_cur = cur0;

    /* M-080: a call on a descriptor acts on the descriptor's file, wherever
     * its name has gone - as Linux does - on a filesystem that can be asked by
     * node (tmpfs). It used to walk the name: fchmod changed a new file made
     * at the old path, and then refused it with ESTALE. */
    {
        linux_stat_t st;
        uint64_t sb = kf_ualloc(sizeof(linux_stat_t));
        uint64_t fsb = kf_ualloc(120);
        long fd = tmp_open("/tmp/id-a", 0x42, 0644);

        expect(fd >= 0 && SYS2(82, ustr("/tmp/id-a"), ustr("/tmp/id-b")) == 0 &&
               SYS2(91, (uint64_t)fd, 0600) == 0 &&
               tmp_stat("/tmp/id-b", 1, &st) == 0 && (st.st_mode & 0777u) == 0600u,
               "fchmod after the file was renamed changes it under its new name");
        expect(SYS1(3, (uint64_t)tmp_open("/tmp/id-a", 0x42, 0644)) == 0 &&
               SYS2(91, (uint64_t)fd, 0640) == 0 &&
               tmp_stat("/tmp/id-a", 1, &st) == 0 && (st.st_mode & 0777u) == 0644u &&
               tmp_stat("/tmp/id-b", 1, &st) == 0 && (st.st_mode & 0777u) == 0640u,
               "and a new file at the old name is left alone: the descriptor's file is the one changed");
        expect(SYS2(5, (uint64_t)fd, sb) == 0 &&
               (((linux_stat_t *)kf_uptr(sb))->st_mode & 0777u) == 0640u,
               "fstat reports the descriptor's file, not the one now at its old name");
        expect(SYS2(138, (uint64_t)fd, fsb) == 0, "fstatfs needs only the descriptor's mount");
        /* Linux keeps a file whose last name goes while it is open: the
         * descriptor still changes and stats it, and it says nlink 0
         * (E4-019; this asserted ENOENT before tmpfs kept such a file). */
        expect(SYS1(87, ustr("/tmp/id-b")) == 0 && SYS2(91, (uint64_t)fd, 0600) == 0 &&
               SYS2(5, (uint64_t)fd, sb) == 0 && ((linux_stat_t *)kf_uptr(sb))->st_nlink == 0u &&
               (((linux_stat_t *)kf_uptr(sb))->st_mode & 0777u) == 0600u,
               "a file whose last name is gone is still its descriptor's, with no links");
        (void)SYS1(3, (uint64_t)fd);
        (void)SYS1(87, ustr("/tmp/id-a"));
    }

    /* And a filesystem that cannot be asked by node - the fake's root, the
     * least capable one here - still walks the name, and refuses a different
     * file there with ESTALE rather than acting on it. The slot the first file
     * held is taken by another before the name is made again, so the new file
     * has another node. */
    {
        long fd = SYS3(2, ustr("/fid-x"), 0x42, 0644);

        expect(fd >= 0 && SYS1(87, ustr("/fid-x")) == 0 &&
               SYS1(3, (uint64_t)SYS3(2, ustr("/fid-y"), 0x42, 0644)) == 0 &&
               SYS1(3, (uint64_t)SYS3(2, ustr("/fid-x"), 0x42, 0644)) == 0 &&
               SYS2(91, (uint64_t)fd, 0600) == -VIBEOS_ESTALE,
               "without a node to ask, another file at the descriptor's name is ESTALE");
        (void)SYS1(3, (uint64_t)fd);
        (void)SYS1(87, ustr("/fid-x"));
        (void)SYS1(87, ustr("/fid-y"));
    }

    /* M-079: a group is joined only if somebody leads it. */
    kf_set_current(child);
    gpid = SYS0(57);
    grand = slot_of_pid(gpid);
    kf_set_current(parent);
    expect(gpid > 0 && grand >= 0 && ks_id(child)->pgid == 151u && ks_id(grand)->pgid == 151u,
           "children start in their parent's group");
    /* setpgid moves only the caller or its child (#40): the grandchild is
     * adopted for what follows, as the parent's own child. */
    ks_id(grand)->ppid = ks_id(parent)->tgid;
    expect(SYS2(109, (uint64_t)gpid, (uint64_t)pid) == -VIBEOS_EPERM && ks_id(grand)->pgid == 151u,
           "setpgid into a group nobody leads is EPERM");
    expect(SYS2(109, (uint64_t)pid, (uint64_t)pid) == 0 && ks_id(child)->pgid == (uint32_t)pid,
           "a process may lead a group of its own");
    expect(SYS2(109, (uint64_t)gpid, (uint64_t)pid) == 0 && ks_id(grand)->pgid == (uint32_t)pid,
           "and then it can be joined");
    expect(SYS2(109, (uint64_t)gpid, 0) == 0 && ks_id(grand)->pgid == (uint32_t)gpid,
           "setpgid(pid, 0) makes the target its own leader");

    /* M-083: the group is the process's - every thread of it moves - and it
     * exists while something is in it, whether or not its leader still does. */
    {
        int th = kf_spawn(990, ks_id(child)->sid);

        ks_id(th)->tgid = (uint32_t)pid;
        ks_id(th)->is_thread = 1;
        ks_id(th)->pgid = ks_id(child)->pgid;
        kf_set_current(parent);
        expect(SYS2(109, (uint64_t)pid, (uint64_t)gpid) == 0 && ks_id(child)->pgid == (uint32_t)gpid &&
               ks_id(th)->pgid == (uint32_t)gpid, "setpgid moves every thread of the process");
        expect(SYS2(109, (uint64_t)gpid, 990) == -VIBEOS_EPERM && ks_id(grand)->pgid == (uint32_t)gpid,
               "a thread's id is not a group");
        /* The group's leader leaves it; the group is still there, and joined. */
        expect(SYS2(109, (uint64_t)gpid, 151) == 0 && ks_id(grand)->pgid == 151u &&
               SYS2(109, (uint64_t)gpid, (uint64_t)gpid) == 0 &&
               SYS2(109, (uint64_t)gpid, (uint64_t)gpid) == 0, "a process moves between groups that exist");
        expect(SYS2(109, (uint64_t)pid, 151) == 0 && SYS2(109, (uint64_t)gpid, 151) == 0 &&
               SYS2(109, (uint64_t)pid, (uint64_t)gpid) == -VIBEOS_EPERM,
               "a group everybody has left is gone, though the process it was named after lives");
        expect(SYS2(109, (uint64_t)pid, (uint64_t)-1) == -VIBEOS_EINVAL, "a negative group is EINVAL");
    }

    /* #40: whom setpgid may move, and in Linux's order. */
    ks_id(grand)->ppid = (uint32_t)pid;
    expect(SYS2(109, (uint64_t)gpid, 151) == -VIBEOS_ESRCH && ks_id(grand)->pgid == 151u,
           "a process that is not the caller's child is ESRCH, a session in common or not");
    ks_id(grand)->ppid = ks_id(parent)->tgid;
    ks_id(grand)->did_exec = 1;
    expect(SYS2(109, (uint64_t)gpid, (uint64_t)gpid) == -VIBEOS_EACCES && ks_id(grand)->pgid == 151u,
           "a child that has exec'd is EACCES");
    ks_id(grand)->did_exec = 0;
    ks_id(grand)->sid = (uint32_t)gpid;
    expect(SYS2(109, (uint64_t)gpid, (uint64_t)gpid) == -VIBEOS_EPERM,
           "a child in another session is EPERM, and so is a session leader");
    expect(SYS2(109, 0, 0) == -VIBEOS_EPERM, "a session leader may not move itself either");
}

/* ---- L3 step 2: shared mappings ------------------------------------------------------- */

#define MAP_SH 0x01u
#define MAP_SH_ANON 0x21u

static void t_mmap_shared(void) {
    uint64_t buf;
    uint8_t x = 'Z', y = 0;
    long fd, rfd, m, m2, pid;
    int parent, child;
    uint32_t i;
    uint64_t free1, free2;

    parent = fresh(141);
    buf = kf_ualloc(8192);

    /* Anonymous: one page of memory in two processes. */
    m = MMAP(0, 8192, 3, MAP_SH_ANON, -1, 0);
    expect(m > 0 && mem_is((uint64_t)m, 0, 8192) && kf_poke((uint64_t)m, &x, 1) == 0,
           "a shared anonymous mapping is zeroed memory");
    {
        /* It stays resident: an entry in swap has no way to say "shared".
         * Asked before the fork, while this is the page's only holder - after
         * it the page has two, and a page with two is refused whatever it is. */
        vibeos_vmspace_t v = ks_vm(parent);
        uint64_t refused = vibeos_mm_stats()->swap_refused_shared;
        expect(vibeos_vmspace_swap_out(&v, (uint64_t)m, 3u) != 0 &&
               vibeos_mm_stats()->swap_refused_shared == refused + 1u && mem_is((uint64_t)m, 'Z', 1),
               "a shared page is not paged out");
    }
    pid = SYS0(57);
    child = slot_of_pid(pid);
    expect(pid > 0 && child >= 0, "fork");
    kf_set_current(child);
    y = 'c';
    expect(mem_is((uint64_t)m, 'Z', 1) && kf_poke((uint64_t)m + 1u, &y, 1) == 0,
           "the child sees it and stores into it");
    kf_set_current(parent);
    y = 'p';
    expect(mem_is((uint64_t)m + 1u, 'c', 1) && kf_poke((uint64_t)m + 4096u, &y, 1) == 0,
           "the parent sees the child's store");
    kf_set_current(child);
    expect(mem_is((uint64_t)m + 4096u, 'p', 1), "and the child the parent's, made after the fork");
    kf_set_current(parent);
    expect(vibeos_mm_stats()->fork_kept_shared == 2u, "the fork handed on two pages as they were");
    /* A change of protection is not a change of kind. */
    expect(SYS3(10, (uint64_t)m, 4096, 1) == 0 && kf_poke((uint64_t)m, &x, 1) != 0 &&
           SYS3(10, (uint64_t)m, 4096, 3) == 0,
           "read-only, a shared page refuses a store instead of copying");
    pid = SYS0(57);
    child = slot_of_pid(pid);
    kf_set_current(child);
    y = 'd';
    (void)kf_poke((uint64_t)m, &y, 1);
    kf_set_current(parent);
    expect(mem_is((uint64_t)m, 'd', 1), "and after mprotect it is still shared across a fork");

    /* A file: the mapping is the file. */
    for (i = 0; i < 5000u; i++) {
        ((uint8_t *)kf_uptr(buf))[i] = PAT(i);
    }
    fd = tmp_open("/tmp/s", 0x42 /* O_CREAT|O_RDWR */, 0644);
    expect(SYS3(1, (uint64_t)fd, buf, 5000) == 5000, "a file of 5000 bytes");
    m = MMAP(0, 12288, 3, MAP_SH, fd, 0);
    expect(m > 0 && kf_peek((uint64_t)m + 4999u, &y, 1) == 0 && y == PAT(4999u) &&
           kf_peek((uint64_t)m + 613u, &y, 1) == 0 && y == PAT(613u),
           "a shared mapping of a file holds the file's bytes");
    expect(mem_is((uint64_t)m + 5000u, 0, 8192 - 5000), "and zeros to the end of its last page");
    expect(kf_peek((uint64_t)m + 8192u, &y, 1) != 0, "a page past the file's last is not there");
    x = 'S';
    expect(kf_poke((uint64_t)m + 10u, &x, 1) == 0 && SYS4(17, (uint64_t)fd, buf, 1, 10) == 1 &&
           ((uint8_t *)kf_uptr(buf))[0] == 'S', "a store through the mapping is read from the file");
    ((uint8_t *)kf_uptr(buf))[0] = 'W';
    expect(SYS4(18, (uint64_t)fd, buf, 1, 4100) == 1 && mem_is((uint64_t)m + 4100u, 'W', 1),
           "a write to the file is seen through the mapping");
    m2 = MMAP(0, 4096, 1, MAP_SH, fd, 4096);
    expect(m2 > 0 && mem_is((uint64_t)m2 + 4u, 'W', 1) && kf_poke((uint64_t)m2, &x, 1) != 0,
           "a second mapping, at an offset and read-only, is the same page");
    pid = SYS0(57);
    child = slot_of_pid(pid);
    kf_set_current(child);
    y = 'k';
    expect(kf_poke((uint64_t)m + 20u, &y, 1) == 0, "a forked child stores through it");
    kf_set_current(parent);
    expect(mem_is((uint64_t)m + 20u, 'k', 1) && SYS4(17, (uint64_t)fd, buf, 1, 20) == 1 &&
           ((uint8_t *)kf_uptr(buf))[0] == 'k', "and the parent and the file both have it");
    expect(SYS3(26, (uint64_t)m, 8192, 4 /* MS_SYNC */) == 0 && SYS3(26, (uint64_t)m, 100, 1) == 0,
           "msync has nothing left to write");
    expect(SYS3(26, (uint64_t)m + 1u, 4096, 4) == -VIBEOS_EINVAL &&
           SYS3(26, (uint64_t)m, 4096, 5 /* ASYNC|SYNC */) == -VIBEOS_EINVAL &&
           SYS3(26, (uint64_t)m, 4096, 8) == -VIBEOS_EINVAL,
           "msync refuses an unaligned address and flags that make no sense");
    expect(SYS2(11, (uint64_t)m + 4096u, 4096) == 0 &&
           SYS3(26, (uint64_t)m, 8192, 4) == -VIBEOS_ENOMEM,
           "and a range with a hole in it is ENOMEM");
    expect(SYS1(3, (uint64_t)fd) == 0 && mem_is((uint64_t)m + 20u, 'k', 1),
           "the mapping outlives the descriptor");

    /* A hole is given a page; a truncate under a mapping does not fault it. */
    fd = tmp_open("/tmp/h", 0x42, 0644);
    expect(SYS2(77, (uint64_t)fd, 8192) == 0 && (m = MMAP(0, 8192, 3, MAP_SH, fd, 0)) > 0 &&
           kf_poke((uint64_t)m + 4096u, &x, 1) == 0 && SYS4(17, (uint64_t)fd, buf, 1, 4096) == 1 &&
           ((uint8_t *)kf_uptr(buf))[0] == 'S', "a hole in the file is given a page to share");
    expect(SYS2(77, (uint64_t)fd, 0) == 0 && mem_is((uint64_t)m + 4096u, 'S', 1),
           "a file cut short under a mapping leaves the mapping its page");
    expect(SYS2(11, (uint64_t)m, 8192) == 0, "unmapped");
    /* The same again, twice, and nothing is left behind the second time: the
     * page tables are in place after the first. */
    (void)SYS2(77, (uint64_t)fd, 8192);
    m = MMAP(0, 8192, 3, MAP_SH, fd, 0);
    (void)kf_poke((uint64_t)m, &x, 1);
    (void)SYS2(11, (uint64_t)m, 8192);
    (void)SYS2(77, (uint64_t)fd, 0);
    free1 = vibeos_frame_free_count();
    (void)SYS2(77, (uint64_t)fd, 8192);
    m2 = MMAP((uint64_t)m, 8192, 3, MAP_SH | 0x10 /* MAP_FIXED */, fd, 0);
    (void)kf_poke((uint64_t)m2, &x, 1);
    (void)SYS2(77, (uint64_t)fd, 0);         /* the file lets go first */
    (void)SYS2(11, (uint64_t)m2, 8192);      /* then the mapping */
    free2 = vibeos_frame_free_count();
    expect(m2 == m && free2 == free1, "a shared page is freed when its last holder lets go, once");

    /* What is refused. */
    rfd = tmp_open("/tmp/s", 0, 0);
    expect(MMAP(0, 4096, 3, MAP_SH, rfd, 0) == -VIBEOS_EACCES,
           "shared and writable needs a descriptor that can write");
    m = MMAP(0, 4096, 1, MAP_SH, rfd, 0);
    expect(m > 0 && mem_is((uint64_t)m + 10u, 'S', 1) && kf_poke((uint64_t)m, &x, 1) != 0,
           "shared and read-only does not");
    expect(MMAP(0, 4096, 3, 2 /* MAP_PRIVATE */, rfd, 0) > 0,
           "nor does private and writable: its stores stay in the process");
    kf_fs_add("/g", "root file", 9, 0);
    expect(MMAP(0, 4096, 1, MAP_SH, SYS2(2, ustr("/g"), 2), 0) == -VIBEOS_ENODEV,
           "a filesystem with no pages to share says ENODEV to who may write");
    m = MMAP(0, 4096, 1, MAP_SH, SYS2(2, ustr("/g"), 0), 0);
    expect(m > 0 && vibeos_umem_make(ks_current(), ks_ps(ks_current()), (uint64_t)m) == 0 &&
               mem_is((uint64_t)m, 'r', 1) && kf_poke((uint64_t)m, &x, 1) != 0,
           "and shows the file to who may not");
    expect(SYS3(10, (uint64_t)m, 4096, 3) == -VIBEOS_EACCES, "who cannot make it writable afterwards");
    expect(kf_lock_imbalance() == 0, "shared mappings released every lock they took");
}

/* ---- L3 step 4: madvise, mincore, mlock, mremap, memfd_create ------------------------ */

#define PTE_FRAME 0x000FFFFFFFFFF000ull

static uint64_t entry_of(int slot, uint64_t va) {
    vibeos_vmspace_t v = ks_vm(slot);
    uint64_t *e = vibeos_vmspace_entry(&v, va);
    return e ? *e : 0u;
}

/* MADV_POPULATE_READ and _WRITE (M-103), answered as Linux 5.15 answers them:
 * a page shared copy-on-write after a fork becomes the process's own and
 * writable, its contents kept; a region the access would be refused in is
 * EINVAL. A process of its own, because the fork shares every page it has. */
static void t_madvise_populate(void) {
    uint8_t x = 'A';
    long pm, ro, pn, pid;
    int parent, child2;

    parent = fresh(202);
    pm = MMAP(0, 8192, 3, MAP_PRIV_ANON, -1, 0);
    (void)kf_poke((uint64_t)pm, &x, 1);
    pid = SYS0(57);
    child2 = slot_of_pid(pid);
    kf_set_current(parent);
    expect(!(entry_of(parent, (uint64_t)pm) & 2u) &&
               (entry_of(parent, (uint64_t)pm) & PTE_FRAME) == (entry_of(child2, (uint64_t)pm) & PTE_FRAME),
           "after a fork the page is one frame, read-only to both");
    expect(SYS3(28, (uint64_t)pm, 8192, 22 /* MADV_POPULATE_READ */) == 0 &&
               !(entry_of(parent, (uint64_t)pm) & 2u),
           "MADV_POPULATE_READ leaves a shared page shared");
    expect(SYS3(28, (uint64_t)pm, 8192, 23 /* MADV_POPULATE_WRITE */) == 0 &&
               (entry_of(parent, (uint64_t)pm) & 2u) &&
               (entry_of(parent, (uint64_t)pm) & PTE_FRAME) != (entry_of(child2, (uint64_t)pm) & PTE_FRAME) &&
               mem_is((uint64_t)pm, 'A', 1),
           "MADV_POPULATE_WRITE makes it the process's own copy, writable, with what it held");
    ro = MMAP(0, 4096, 1, MAP_PRIV_ANON, -1, 0);
    pn = MMAP(0, 4096, 0, MAP_PRIV_ANON, -1, 0);
    expect(SYS3(28, (uint64_t)ro, 4096, 22) == 0 && SYS3(28, (uint64_t)ro, 4096, 23) == -VIBEOS_EINVAL &&
               SYS3(28, (uint64_t)pn, 4096, 22) == -VIBEOS_EINVAL &&
               SYS3(28, (uint64_t)pn, 4096, 23) == -VIBEOS_EINVAL,
           "populating for an access the region refuses is EINVAL");
}

/* An image's .bss is a region made on first touch since W3 step 4: the
 * loader leaves its pages to the page fault. A program sees mapped memory, so
 * mprotect takes an untouched page (its new protection is what the fault then
 * makes it with), and mlock makes it, as Linux faults a locked range in. */
static void t_untouched_bss(void) {
    const uint64_t bss = 0x38000000ull;
    const vibeos_prot_t rw = (vibeos_prot_t)(VIBEOS_PROT_READ | VIBEOS_PROT_WRITE | VIBEOS_PROT_USER);
    uint8_t x = 'B', y = 0;
    int me = fresh(203);

    expect(vibeos_vma_insert_alloc(&ks_ps(me)->mm->vmas, bss, 4u * 4096u, rw, 0u, VIBEOS_VMA_DEMAND,
                                   0u, 0u) == 0 && entry_of(me, bss) == 0u,
           "a .bss region as the loader leaves it: described, nothing made");
    expect(SYS3(10, bss, 4096, 1 /* PROT_READ */) == 0 && entry_of(me, bss) == 0u &&
               kf_peek(bss, &y, 1) == 0 && y == 0 && kf_poke(bss, &x, 1) != 0,
           "mprotect takes an untouched page; made afterwards, it is read-only and zero");
    expect(SYS3(10, bss + 4096u, 4096, 3) == 0 && kf_poke(bss + 4096u, &x, 1) == 0,
           "and one made read-write stays writable");
    expect(SYS2(149, bss + 2u * 4096u, 4096) == 0 &&
               (entry_of(me, bss + 2u * 4096u) & VIBEOS_PTE_LOCKED) &&
               kf_peek(bss + 2u * 4096u, &y, 1) == 0 && y == 0,
           "mlock makes an untouched page and locks it, zeroed");
    expect(SYS3(28, bss + 3u * 4096u, 4096, 23 /* MADV_POPULATE_WRITE */) == 0 &&
               (entry_of(me, bss + 3u * 4096u) & 2u),
           "MADV_POPULATE_WRITE makes one writable");
}

/* A description's node is the file that was opened, whatever its path names
 * later (M-106): what an image section is read by since W3 step 6. Renamed
 * away and replaced at its name, the file the descriptor holds is still the
 * one asked about - its node, its size - and never the new one at the path. */
static void t_description_node(void) {
    vibeos_fs_node_t n;
    vibeos_file_t *f;
    long fd, other;
    int me = fresh(204);

    fd = tmp_open("/tmp/img", 0x42 /* O_RDWR|O_CREAT */, 0644);
    expect(fd >= 0 && SYS3(1, (uint64_t)fd, ustr("abcde"), 5) == 5, "a five-byte file");
    f = vibeos_fdtable_get(&ks_ps(me)->files, (int)fd);
    expect(f && SYS2(82, ustr("/tmp/img"), ustr("/tmp/away")) == 0, "renamed away");
    other = tmp_open("/tmp/img", 0x42, 0644);
    expect(other >= 0 && SYS3(1, (uint64_t)other, ustr("0123456789"), 10) == 10,
           "and another file, ten bytes, at its old name");
    expect(f && vibeos_file_node(f, &n) == 0 && n.id == f->node && n.size == 5u,
           "the description's node is the file it opened: five bytes, not ten");
}

/* mlockall(MCL_FUTURE) (M-104): what is mapped afterwards is locked as it is
 * made - mmap, brk, mremap's growth - and a mapping RLIMIT_MEMLOCK cannot hold
 * is not made; munlockall ends it, and a child does not inherit it. */
static void t_mlockall_future(void) {
    long at, big, brk0, brk1, pid;
    uint32_t regions;
    int me = fresh(203), child;

    expect(SYS1(151, 2 /* MCL_FUTURE */) == 0, "mlockall(MCL_FUTURE) alone");
    at = MMAP(0, 4096, 3, MAP_PRIV_ANON, -1, 0);
    expect(at > 0 && (entry_of(me, (uint64_t)at) & VIBEOS_PTE_LOCKED),
           "a mapping made afterwards is locked");
    brk0 = SYS1(12, 0);
    brk1 = SYS1(12, (uint64_t)brk0 + 8192u);
    expect(brk1 == brk0 + 8192 && (entry_of(me, (uint64_t)brk0) & VIBEOS_PTE_LOCKED),
           "and so is the heap as it grows");
    expect(SYS5(25, (uint64_t)at, 4096, 8192, 0, 0) == at &&
               (entry_of(me, (uint64_t)at + 4096u) & VIBEOS_PTE_LOCKED),
           "and what mremap grows a mapping by");
    {
        /* The limit binds everybody but the superuser: a megabyte, then root
         * given up. */
        uint64_t rl = kf_ualloc(16);

        ((uint64_t *)kf_uptr(rl))[0] = 1ull << 20;
        ((uint64_t *)kf_uptr(rl))[1] = 1ull << 20;
        expect(SYS2(160, LINUX_RLIMIT_MEMLOCK, rl) == 0 && SYS1(105, 1000) == 0,
               "RLIMIT_MEMLOCK of a megabyte, and not root");
    }
    regions = ks_ps(me)->mm->vmas.count;
    big = MMAP(0, 2ull << 20, 3, MAP_PRIV_ANON, -1, 0);
    expect(big == -VIBEOS_EAGAIN && ks_ps(me)->mm->vmas.count == regions,
           "a mapping RLIMIT_MEMLOCK cannot hold is EAGAIN, and not made");
    pid = SYS0(57);
    child = slot_of_pid(pid);
    kf_set_current(child);
    at = MMAP(0, 4096, 3, MAP_PRIV_ANON, -1, 0);
    expect(at > 0 && !(entry_of(child, (uint64_t)at) & VIBEOS_PTE_LOCKED),
           "a child does not inherit MCL_FUTURE");
    kf_set_current(me);
    expect(SYS0(152) == 0, "munlockall");
    at = MMAP(0, 4096, 3, MAP_PRIV_ANON, -1, 0);
    expect(at > 0 && !(entry_of(me, (uint64_t)at) & VIBEOS_PTE_LOCKED),
           "and after munlockall a mapping is not locked");
}

/* M-264, M-310: private anonymous memory is a promise. No frame is taken for a
 * page until it is touched - by mmap, brk or mremap's growth - and what no
 * machine could hold is refused at once. */
static void t_promised_memory(void) {
    const uint64_t many = vibeos_mm_stats()->frames_total + (uint64_t)vibeos_swap_slots() + 1u;
    uint64_t free0;
    uint8_t x = 'A';
    long m, m2, b;
    int me = fresh(206);

    b = SYS1(12, 0);
    m = MMAP(0, 4096, 3, MAP_PRIV_ANON, -1, 0);
    (void)kf_poke((uint64_t)m, &x, 1);   /* the tables around here */
    free0 = vibeos_frame_free_count();
    m = MMAP(0, 64u * 4096u, 3, MAP_PRIV_ANON, -1, 0);
    expect(m > 0 && vibeos_frame_free_count() == free0 && entry_of(me, (uint64_t)m) == 0u,
           "mmap takes no frame for a page nobody has touched");
    expect(mem_is((uint64_t)m + 5u * 4096u, 0, 4096) && vibeos_frame_free_count() == free0 - 1u,
           "a page touched is zeros, and one frame");
    expect(SYS1(12, (uint64_t)b + 8u * 4096u) == b + 8 * 4096 && vibeos_frame_free_count() == free0 - 1u,
           "nor does the heap take one as it grows");
    expect(SYS5(25, (uint64_t)m, 64u * 4096u, 96u * 4096u, 0, 0) == m && vibeos_frame_free_count() == free0 - 1u &&
               kf_poke((uint64_t)m + 95u * 4096u, &x, 1) == 0,
           "nor a mapping mremap grows, whose new pages are there to touch");
    expect(SYS5(25, (uint64_t)m, 96u * 4096u, 128u * 4096u, 0, 0) == m,
           "which is one mapping still, and grows again");
    m2 = SYS5(25, (uint64_t)m, 128u * 4096u, 128u * 4096u, 3 /* MAYMOVE|FIXED */, 0x38000000ull);
    expect(m2 == 0x38000000l && mem_is((uint64_t)m2 + 95u * 4096u, 'A', 1) && mem_is((uint64_t)m2, 0, 1) &&
               kf_peek((uint64_t)m + 95u * 4096u, &x, 1) != 0,
           "moved, what was touched is where it should be and the rest is still promised");
    expect(SYS3(10, (uint64_t)m2, 128u * 4096u, 1) == 0 && kf_poke((uint64_t)m2 + 7u * 4096u, &x, 1) != 0 &&
               mem_is((uint64_t)m2 + 7u * 4096u, 0, 1) && SYS3(10, (uint64_t)m2, 129u * 4096u, 1) != 0,
           "mprotect changes pages nobody has touched, and still sees the hole after them");
    m = MMAP(0, 3u * 4096u, 3, MAP_PRIV_ANON, -1, 0);
    for (b = 0; b < 3 * 4096; b += 4096) {
        (void)kf_poke((uint64_t)m + (uint64_t)b, &x, 1);
    }
    expect(SYS3(10, (uint64_t)m + 4096u, 4096, 1) == 0 && kf_poke((uint64_t)m + 4096u, &x, 1) != 0 &&
               kf_poke((uint64_t)m, &x, 1) == 0 && kf_poke((uint64_t)m + 8192u, &x, 1) == 0,
           "mprotect of a page leaves the one before it and the one after");
    (void)SYS2(11, (uint64_t)m, 3u * 4096u);
    {
        /* M-317: what is unmapped is long, and the machine is not held for it. */
        uint32_t was;

        m = MMAP(0, 4ull << 20, 3, MAP_PRIV_ANON, -1, 0);
        for (b = 0; b < (4 << 20); b += 1 << 19) {
            (void)kf_poke((uint64_t)m + (uint64_t)b, &x, 1);
        }
        was = kf_breaths();
        expect(SYS3(10, (uint64_t)m, 4ull << 20, 1) == 0 && kf_breaths() > was, "a long mprotect breathes");
        was = kf_breaths();
        expect(SYS2(11, (uint64_t)m, 4ull << 20) == 0 && kf_breaths() > was, "and so does a long munmap");
    }
    free0 = vibeos_frame_free_count();
    m = MMAP(0, 4u * 4096u, 3, MAP_PRIV_ANON | 0x8000 /* MAP_POPULATE */, -1, 0);
    expect(m > 0 && entry_of(me, (uint64_t)m) != 0u && entry_of(me, (uint64_t)m + 3u * 4096u) != 0u &&
               vibeos_frame_free_count() <= free0 - 4u,
           "MAP_POPULATE makes them all now");
    expect(MMAP(0, many * 4096u, 3, MAP_PRIV_ANON, -1, 0) == -VIBEOS_ENOMEM,
           "more than the machine has, swap included, is not promised");
    expect((m = MMAP(0, many * 4096u, 0, MAP_PRIV_ANON, -1, 0)) > 0 && SYS2(11, (uint64_t)m, many * 4096u) == 0 &&
               (m = MMAP(0, many * 4096u, 3, MAP_PRIV_ANON | 0x4000 /* MAP_NORESERVE */, -1, 0)) > 0 &&
               SYS2(11, (uint64_t)m, many * 4096u) == 0,
           "but address space nobody may touch is, and what the program says it will not fill");
}

static void t_memory_calls(void) {
    uint64_t vec, name, buf;
    uint8_t x = 'A', y = 0, *vp;
    long m, m2, s, blk, fd, pid, r;
    int parent, child;
    uint64_t frame, free1, refused;
    vibeos_vmspace_t v;
    linux_stat_t st;
    char path[40];

    parent = fresh(201);
    vec = kf_ualloc(16);
    buf = kf_ualloc(64);
    vp = (uint8_t *)kf_uptr(vec);

    /* madvise */
    m = MMAP(0, 8192, 3, MAP_PRIV_ANON, -1, 0);
    (void)kf_poke((uint64_t)m, &x, 1);
    (void)kf_poke((uint64_t)m + 4096u, &x, 1);
    pid = SYS0(57);
    child = slot_of_pid(pid);
    kf_set_current(parent);
    expect(SYS3(28, (uint64_t)m, 4096, 4 /* MADV_DONTNEED */) == 0 && mem_is((uint64_t)m, 0, 4096) &&
           mem_is((uint64_t)m + 4096u, 'A', 1), "MADV_DONTNEED gives the page back: it reads zeros, its neighbour does not");
    expect(kf_poke((uint64_t)m, &x, 1) == 0 && mem_is((uint64_t)m, 'A', 1), "and it is still the program's to write");
    kf_set_current(child);
    expect(mem_is((uint64_t)m, 'A', 1), "a child that shared the page keeps what was in it");
    kf_set_current(parent);
    (void)SYS3(28, (uint64_t)m, 8192, 4);
    free1 = vibeos_frame_free_count();
    (void)kf_poke((uint64_t)m, &x, 1);
    expect(SYS3(28, (uint64_t)m, 8192, 8 /* MADV_FREE */) == 0 && vibeos_frame_free_count() == free1 &&
           mem_is((uint64_t)m, 0, 1), "MADV_FREE does the same, and a page is given back for each one taken");
    expect(SYS3(28, (uint64_t)m, 8192, 0) == 0 && SYS3(28, (uint64_t)m, 8192, 3) == 0 &&
           SYS3(28, (uint64_t)m, 8192, 21) == 0 && SYS3(28, (uint64_t)m, 0, 4) == 0,
           "advice about speed is taken by doing nothing");
    expect(SYS3(28, (uint64_t)m, 8192, 10 /* MADV_DONTFORK */) == -VIBEOS_EINVAL &&
           SYS3(28, (uint64_t)m, 8192, 99) == -VIBEOS_EINVAL && SYS3(28, (uint64_t)m + 1u, 4096, 4) == -VIBEOS_EINVAL,
           "advice this kernel cannot keep, advice nobody has, and an unaligned address are EINVAL");
    expect(SYS3(28, (uint64_t)m, 3 * 4096, 0) == -VIBEOS_ENOMEM, "a range with a hole in it is ENOMEM");
    s = MMAP(0, 4096, 3, MAP_SH_ANON, -1, 0);
    (void)kf_poke((uint64_t)s, &x, 1);
    expect(SYS3(28, (uint64_t)s, 4096, 4) == 0 && mem_is((uint64_t)s, 'A', 1) &&
           SYS3(28, (uint64_t)s, 4096, 8) == -VIBEOS_EINVAL,
           "a shared page is not this process's to discard, and MADV_FREE of one is EINVAL");

    /* mincore */
    vp[0] = vp[1] = vp[2] = 9;
    {
        uint32_t under = kf_uaccess_under_mm();

        expect(SYS3(27, (uint64_t)m, 8192, vec) == 0 && vp[0] == 1 && vp[1] == 0,
               "mincore: a page nobody has touched is not in memory");
        (void)kf_poke((uint64_t)m + 4096u, &x, 1);
        expect(SYS3(27, (uint64_t)m, 8192, vec) == 0 && vp[0] == 1 && vp[1] == 1 && vp[2] == 9 &&
               kf_uaccess_under_mm() == under,
               "mincore writes a byte a page, and no more - after letting go of the mm lock");
    }
    v = ks_vm(parent);
    expect(vibeos_vmspace_swap_out(&v, (uint64_t)m + 4096u, 7u) == 0 && SYS3(27, (uint64_t)m, 8192, vec) == 0 &&
           vp[0] == 1 && vp[1] == 0, "a page in swap is mapped and not in memory");
    expect(SYS3(27, (uint64_t)m + 1u, 4096, vec) == -VIBEOS_EINVAL &&
           SYS3(27, 0x30000000ull, 4096, vec) == -VIBEOS_ENOMEM &&
           SYS3(27, (uint64_t)m, 4096, 0x7000000000ull) == -VIBEOS_EFAULT,
           "mincore: an unaligned address, a hole, a vector that is nobody's");
    /* The fake has no swap to read back from: a locked page must be here, and
     * this one cannot be brought. */
    expect(SYS2(149, (uint64_t)m + 4096u, 1) == -VIBEOS_EAGAIN, "mlock of a page that cannot be brought back is EAGAIN");
    (void)SYS2(11, (uint64_t)m + 4096u, 4096);

    /* mlock */
    refused = vibeos_mm_stats()->swap_refused_locked;
    expect(SYS2(149, (uint64_t)m + 100u, 10) == 0 && (entry_of(parent, (uint64_t)m) & VIBEOS_PTE_LOCKED) &&
           vibeos_vmspace_swap_out(&v, (uint64_t)m, 8u) != 0 &&
           vibeos_mm_stats()->swap_refused_locked == refused + 1u,
           "mlock locks the pages its bytes fall in, and reclaim leaves them");
    expect(SYS3(28, (uint64_t)m, 4096, 4) == -VIBEOS_EINVAL, "a locked page is not discarded");
    pid = SYS0(57);
    child = slot_of_pid(pid);
    kf_set_current(parent);
    expect(!(entry_of(child, (uint64_t)m) & VIBEOS_PTE_LOCKED), "a lock is not inherited across fork");
    expect(kf_poke((uint64_t)m, &x, 1) == 0 && (entry_of(parent, (uint64_t)m) & VIBEOS_PTE_LOCKED),
           "the copy a write makes after the fork is still locked");
    expect(SYS3(10, (uint64_t)m, 4096, 1) == 0 && (entry_of(parent, (uint64_t)m) & VIBEOS_PTE_LOCKED),
           "and so is the page after mprotect");
    expect(SYS2(150, (uint64_t)m, 4096) == 0 && !(entry_of(parent, (uint64_t)m) & VIBEOS_PTE_LOCKED),
           "munlock lets it go");
    expect(SYS2(149, (uint64_t)m, 2 * 4096) == -VIBEOS_ENOMEM && SYS2(149, (uint64_t)m, 0) == 0 &&
           SYS3(325, (uint64_t)m, 4096, 2) == -VIBEOS_EINVAL && SYS3(325, (uint64_t)m, 4096, 1) == 0,
           "mlock: a hole is ENOMEM, nothing is nothing, mlock2 takes MLOCK_ONFAULT and no other flag");
    expect(SYS1(151, 1 /* MCL_CURRENT */) == 0 && (entry_of(parent, (uint64_t)s) & VIBEOS_PTE_LOCKED) &&
           SYS0(152) == 0 && !(entry_of(parent, (uint64_t)s) & VIBEOS_PTE_LOCKED) &&
           !(entry_of(parent, (uint64_t)m) & VIBEOS_PTE_LOCKED),
           "mlockall locks every mapping and munlockall lets them all go");
    expect(SYS2(149, (uint64_t)s, 4096) == 0 && SYS3(26, (uint64_t)s, 4096, 2 /* MS_INVALIDATE */) == -VIBEOS_EBUSY &&
           SYS2(150, (uint64_t)s, 4096) == 0 && SYS3(26, (uint64_t)s, 4096, 2) == 0,
           "msync(MS_INVALIDATE) of a locked page is EBUSY");
    expect(MMAP(0, 4096, 3, 0x23 /* SHARED_VALIDATE|ANONYMOUS */, -1, 0) > 0 &&
           MMAP(0, 4096, 3, 0x23 | 0x400, -1, 0) == -VIBEOS_EOPNOTSUPP &&
           MMAP(0, 4096, 3, 0x22 | 0x400, -1, 0) > 0,
           "MAP_SHARED_VALIDATE refuses a flag nobody knows, and the other kinds ignore it");
    m2 = MMAP(0, 4096, 3, MAP_PRIV_ANON | 0x2000 /* MAP_LOCKED */, -1, 0);
    expect(m2 > 0 && (entry_of(parent, (uint64_t)m2) & VIBEOS_PTE_LOCKED) &&
           !(entry_of(parent, (uint64_t)m) & VIBEOS_PTE_LOCKED), "MAP_LOCKED is mlock at the time of the mapping");
    expect(SYS1(151, 0) == -VIBEOS_EINVAL && SYS1(151, 8) == -VIBEOS_EINVAL && SYS1(151, 4) == -VIBEOS_EINVAL,
           "mlockall: no flags, an unknown one, and MCL_ONFAULT by itself are EINVAL");

    /* mremap */
    parent = fresh(202);
    m = MMAP(0, 8192, 3, MAP_PRIV_ANON, -1, 0);
    (void)kf_poke((uint64_t)m, &x, 1);
    y = 'B';
    (void)kf_poke((uint64_t)m + 4096u, &y, 1);
    expect(sys(25, (uint64_t)m, 8192, 4096, 0, 0, 0, 0) == m && mem_is((uint64_t)m, 'A', 1) &&
           kf_peek((uint64_t)m + 4096u, &y, 1) != 0, "mremap to a smaller size gives the tail back");
    expect(sys(25, (uint64_t)m, 4096, 8192, 0, 0, 0, 0) == m && mem_is((uint64_t)m, 'A', 1) &&
           mem_is((uint64_t)m + 4096u, 0, 4096), "to a larger one, with room after it, it grows where it stands");
    blk = MMAP((uint64_t)m + 8192u, 4096, 3, MAP_PRIV_ANON | 0x10 /* MAP_FIXED */, -1, 0);
    expect(blk == m + 8192 && sys(25, (uint64_t)m, 8192, 16384, 0, 0, 0, 0) == -VIBEOS_ENOMEM,
           "with something in the way and no leave to move, ENOMEM");
    (void)SYS2(149, (uint64_t)m, 4096);
    frame = entry_of(parent, (uint64_t)m) & PTE_FRAME;
    m2 = sys(25, (uint64_t)m, 8192, 16384, 1 /* MREMAP_MAYMOVE */, 0, 0, 0);
    expect(m2 > 0 && m2 != m && mem_is((uint64_t)m2, 'A', 1) && mem_is((uint64_t)m2 + 8192u, 0, 8192),
           "with leave to move, the mapping goes where there is room, contents first, zeros after");
    expect((entry_of(parent, (uint64_t)m2) & PTE_FRAME) == frame && (entry_of(parent, (uint64_t)m2) & VIBEOS_PTE_LOCKED),
           "the same frame at the new address, still locked: moved, not copied");
    expect(kf_peek((uint64_t)m, &y, 1) != 0 && SYS3(26, (uint64_t)m, 4096, 4) == -VIBEOS_ENOMEM &&
           SYS3(26, (uint64_t)m2, 16384, 4) == 0 && mem_is((uint64_t)blk, 0, 1),
           "the old range is unmapped and undescribed, the new one described, the neighbour untouched");
    expect(sys(25, (uint64_t)m2, 4096, 4096, 3 /* MAYMOVE|FIXED */, (uint64_t)blk, 0, 0) == blk &&
           mem_is((uint64_t)blk, 'A', 1) && kf_peek((uint64_t)m2, &y, 1) != 0,
           "MREMAP_FIXED moves it to the address named, over what was there");
    expect(sys(25, (uint64_t)blk, 4096, 8192, 3, (uint64_t)blk, 0, 0) == -VIBEOS_EINVAL &&
           sys(25, (uint64_t)blk, 4096, 4096, 2, (uint64_t)m, 0, 0) == -VIBEOS_EINVAL &&
           sys(25, (uint64_t)blk, 0, 4096, 1, 0, 0, 0) == -VIBEOS_EINVAL &&
           sys(25, (uint64_t)blk, 4096, 0, 1, 0, 0, 0) == -VIBEOS_EINVAL &&
           sys(25, (uint64_t)blk, 4096, 4096, 4, 0, 0, 0) == -VIBEOS_EINVAL &&
           sys(25, (uint64_t)blk + 1u, 4096, 4096, 1, 0, 0, 0) == -VIBEOS_EINVAL,
           "mremap refuses a target over its source, FIXED alone, a zero length, an unknown flag, an unaligned address");
    (void)SYS3(10, (uint64_t)m2 + 8192u, 4096, 1);
    expect(sys(25, (uint64_t)m2 + 4096u, 8192, 4096, 0, 0, 0, 0) == -VIBEOS_EFAULT &&
           sys(25, 0x30000000ull, 4096, 8192, 1, 0, 0, 0) == -VIBEOS_EFAULT,
           "a range across two mappings, or in none, is EFAULT");
    s = MMAP(0, 4096, 3, MAP_SH_ANON, -1, 0);
    (void)kf_poke((uint64_t)s, &x, 1);
    pid = SYS0(57);
    child = slot_of_pid(pid);
    kf_set_current(parent);
    expect(sys(25, (uint64_t)s, 4096, 8192, 1, 0, 0, 0) == -VIBEOS_ENOMEM, "a shared mapping does not grow");
    m = sys(25, (uint64_t)s, 4096, 4096, 3, (uint64_t)m2, 0, 0);
    kf_set_current(child);
    y = 'c';
    (void)kf_poke((uint64_t)s, &y, 1);
    kf_set_current(parent);
    expect(m == m2 && mem_is((uint64_t)m, 'c', 1), "moved, a shared page is still the one the child has");

    /* memfd_create */
    parent = fresh(203);
    buf = kf_ualloc(64);
    name = kf_ualloc(300);
    memset(kf_uptr(name), 'n', 250);
    fd = SYS2(319, ustr("results"), 1 /* MFD_CLOEXEC */);
    expect(fd >= 0 && SYS3(72, (uint64_t)fd, 1 /* F_GETFD */, 0) == 1 && SYS2(77, (uint64_t)fd, 4096) == 0,
           "memfd_create gives a descriptor, close-on-exec when asked, to a file that can be sized");
    /* Its name is a stem, a counter and eight random hex digits (M-291), so
     * it is read off the description, not guessed. And it has to be one
     * nobody could have made first: the random part is there. */
    {
        vibeos_file_t *mf = linux_file_get((uint64_t)fd);

        snprintf(path, sizeof(path), "%.39s", mf ? mf->path : "");
        if (mf) {
            vibeos_file_put(mf);
        }
        expect(strncmp(path, "/tmp/.memfd-", 12) == 0 && strchr(path + 12, '-') != 0 &&
               strlen(strchr(path + 12, '-')) == 9u,
               "a hidden file's name ends in eight hex digits nobody can predict (M-291)");
    }
    m = MMAP(0, 4096, 3, MAP_SH, fd, 0);
    expect(m > 0 && kf_poke((uint64_t)m + 5u, &x, 1) == 0 && SYS4(17, (uint64_t)fd, buf, 1, 5) == 1 &&
           ((uint8_t *)kf_uptr(buf))[0] == 'A', "mapped shared, it is memory with a file's interface");
    r = tmp_stat(path, 1, &st);
    expect(r == 0 && SYS1(3, (uint64_t)fd) == 0 && tmp_stat(path, 1, &st) == -VIBEOS_ENOENT &&
           mem_is((uint64_t)m + 5u, 'A', 1), "its name goes with the last descriptor, and the mapping keeps the page");
    expect(SYS2(319, ustr("x"), 4) == -VIBEOS_EINVAL && SYS2(319, name, 0) == -VIBEOS_EINVAL &&
           SYS2(319, 0x7000000000ull, 0) == -VIBEOS_EFAULT && SYS2(319, ustr(""), 2 /* ALLOW_SEALING */) >= 0,
           "memfd_create refuses an unknown flag, a name too long and a name that is nobody's");

    /* A shared mapping of a file opened read-only stays read-only: mmap refuses
     * PROT_WRITE for it, and mprotect must too, or the process writes a file it
     * could only read (external review, 2026-10-07). A private one may. */
    {
        long w = SYS3(2, ustr("/tmp/ro"), 0x42 /* O_CREAT|O_RDWR */, 0644), ro;
        uint64_t sh, pv;

        expect(w >= 0 && SYS2(77, (uint64_t)w, 8192) == 0 && SYS1(3, (uint64_t)w) == 0 &&
               (ro = SYS2(2, ustr("/tmp/ro"), 0 /* O_RDONLY */)) >= 0, "a file, opened read-only");
        sh = (uint64_t)MMAP(0, 8192, 1 /* PROT_READ */, MAP_SH, ro, 0);
        pv = (uint64_t)MMAP(0, 4096, 1, 2 /* MAP_PRIVATE */, ro, 0);
        expect((long)sh > 0 && (long)pv > 0 && MMAP(0, 4096, 3, MAP_SH, ro, 0) == -VIBEOS_EACCES,
               "mapped shared and private; shared and writable is refused");
        expect(SYS3(10, sh, 8192, 3 /* PROT_READ|PROT_WRITE */) == -VIBEOS_EACCES &&
               SYS3(10, sh + 4096u, 4096, 3) == -VIBEOS_EACCES &&
               SYS3(10, sh, 4096, 0 /* PROT_NONE */) == 0 && SYS3(10, sh, 4096, 3) == -VIBEOS_EACCES &&
               SYS3(10, sh, 4096, 1) == 0,
               "mprotect will not make the shared one writable, whole or in part, before or after a change");
        expect(SYS3(10, pv, 4096, 3) == 0, "and makes the private one writable: its stores stay in the process");
        (void)SYS1(3, (uint64_t)ro);
    }

    /* The pool of region descriptors runs out: mmap and munmap say ENOMEM and
     * leave the address space as it was, where they used to map pages no
     * region described or unmap pages a region went on describing (external
     * review, 2026-10-07). The pool is emptied by a list of this test's own,
     * one page every other page so nothing merges. */
    {
        /* Five lists: each holds a quarter of the pool at most (M-127). */
        static vibeos_vma_list_t hog[5];
        vibeos_vmspace_t vs;
        uint64_t three = (uint64_t)MMAP(0x31000000ull, 3u * 4096u, 3, 0x22 | 0x10 /* MAP_FIXED */, -1, 0), a;
        uint32_t k;

        memset(hog, 0, sizeof(hog));
        for (k = 0, a = 0x100000000ull; k < 5u; k++) {
            int full = 0;

            for (; !full; a += 8192u) {
                full = vibeos_vma_insert(&hog[k], a, 4096u, VIBEOS_PROT_READ, VIBEOS_BACKING_ANON, 0, 0) != 0;
            }
        }
        vs = ks_vm(ks_current());
        (void)kf_poke(three + 4096u, "x", 1);   /* a page there to be unmapped */
        expect(three == 0x31000000ull &&
               MMAP(0x30000000ull, 4096u, 1, 0x22 | 0x10, -1, 0) == -VIBEOS_ENOMEM &&
               !vibeos_vmspace_mapped(&vs, 0x30000000ull),
               "with no region descriptor left, mmap is ENOMEM and maps nothing");
        expect(MMAP(0x30000000ull, 4096u, 1, 0x21 | 0x10 /* shared */, -1, 0) == -VIBEOS_ENOMEM &&
               !vibeos_vmspace_mapped(&vs, 0x30000000ull), "nor of a mapping whose pages are made at once");
        expect(SYS2(11, three + 4096u, 4096) == -VIBEOS_ENOMEM && vibeos_vmspace_mapped(&vs, three + 4096u),
               "and munmap of a region's middle is ENOMEM and unmaps nothing");
        for (k = 0; k < 5u; k++) {
            vibeos_vma_clear(&hog[k]);
        }
        expect(SYS2(11, three + 4096u, 4096) == 0 && !vibeos_vmspace_mapped(&vs, three + 4096u),
               "with descriptors again, the same munmap goes through");
        (void)SYS2(11, three, 3u * 4096u);
    }

    /* RLIMIT_AS and RLIMIT_MEMLOCK are asked, not only kept (external review,
     * 2026-10-07). */
    {
        vibeos_procstate_t *ps = ks_ps(ks_current());
        const vibeos_vma_t *reg;
        uint64_t total = 0, one;
        vibeos_cred_t saved;

        if (!ps) {
            expect(0, "the RLIMIT test's process has a state");
            return;
        }
        saved = ps->cred;
        for (reg = ps->mm->vmas.head; reg; reg = reg->next) {
            total += reg->len;
        }
        ps->rlim_cur[VIBEOS_RLIM_AS] = total + 2u * 4096u;
        expect(MMAP(0, 4u * 4096u, 3, 0x22, -1, 0) == -VIBEOS_ENOMEM &&
               (long)(one = (uint64_t)MMAP(0, 4096u, 3, 0x22, -1, 0)) > 0,
               "RLIMIT_AS: a mapping past it is ENOMEM, one inside it is made");
        ps->rlim_cur[VIBEOS_RLIM_AS] = VIBEOS_RLIM_INFINITY;
        ps->cred.euid = 1000u;
        ps->rlim_cur[VIBEOS_RLIM_MEMLOCK] = 4096u;
        {
            uint64_t two = (uint64_t)MMAP(0, 2u * 4096u, 3, 0x22, -1, 0);

            expect((long)two > 0 && SYS2(149, two, 2u * 4096u) == -VIBEOS_ENOMEM && SYS2(149, two, 4096u) == 0,
                   "RLIMIT_MEMLOCK: two pages past a one-page limit is ENOMEM, one is locked");
            (void)SYS2(150, two, 2u * 4096u);
            (void)SYS2(11, two, 2u * 4096u);
        }
        ps->rlim_cur[VIBEOS_RLIM_MEMLOCK] = VIBEOS_RLIM_INFINITY;
        ps->cred = saved;
        (void)SYS2(11, one, 4096u);
    }
    expect(kf_lock_imbalance() == 0, "the memory calls released every lock they took");
}

/* ---- L2 step 1: credentials ------------------------------------------------------------ */

#define KEEP ((uint64_t)(uint32_t)-1)

/* Fork, and make the child the caller. */
static int become_child(void) {
    long pid = SYS0(57);
    int child = slot_of_pid(pid);
    kf_set_current(child);
    return child;
}

static uint32_t mode_of(const char *path) {
    linux_stat_t st;
    return tmp_stat(path, 1, &st) == 0 ? (st.st_mode & 07777u) : ~0u;
}

/* An ioctl whose number encodes a size has its argument judged before the
 * file type sees it (external PR #165): a driver's ioctl was handed the raw
 * pointer. A request the console does not know, _IOWR('d', 0x7f, 16): with a
 * kernel address it is refused before it reaches the console, with a buffer
 * of the program's it reaches it and is ENOTTY there. */
static void t_ioctl_judged(void) {
    static uint8_t not_users[64];
    const uint64_t req = (3ull << 30) | (16ull << 16) | ((uint64_t)'d' << 8) | 0x7Fu;

    fresh(74);
    expect(SYS3(16, 0, req, (uint64_t)(uintptr_t)not_users) == -VIBEOS_EFAULT,
           "an encoded ioctl's argument outside the program is EFAULT before the file type");
    expect(SYS3(16, 0, req, kf_ualloc(16)) == -VIBEOS_ENOTTY,
           "and one inside it reaches the type, which does not know the request");
}

/* A message length is a size_t, compared as one (issue #152): narrowed to
 * int64_t, UINT64_MAX was -1 and passed the "longer than the queue's messages"
 * test. */
static void t_mq_len_unsigned(void) {
    long q;
    uint64_t buf = kf_ualloc(64);

    fresh(81);
    q = SYS4(240 /* mq_open */, ustr("lenq"), 0x42u /* O_CREAT | O_RDWR */, 0600u, 0);
    expect(q >= 0, "a POSIX queue");
    expect(sys(242 /* mq_timedsend */, (uint64_t)q, buf, ~0ull, 0, 0, 0, 0) == -VIBEOS_EMSGSIZE,
           "a send of UINT64_MAX bytes is EMSGSIZE");
    expect(sys(242, (uint64_t)q, buf, 1ull << 63, 0, 0, 0, 0) == -VIBEOS_EMSGSIZE,
           "and one of 2^63, which int64_t made negative, too");
}

/* #188: RLIMIT_NPROC's check and the reservation are one step. With room for
 * one more task, a second creation that runs right after the first has
 * counted - before it has a task to be counted by - must not also get room. */
static uint32_t g_nproc_b;
static long g_nproc_b_r;

static void nproc_second_creation(void) {
    g_nproc_b_r = vibeos_linux_nproc_take(&g_nproc_b);
}

static void t_nproc_concurrent(void) {
    uint32_t a = 0;
    long ra;
    int me = fresh(85);

    ks_ps(me)->cred.uid = ks_ps(me)->cred.euid = ks_ps(me)->cred.suid = ks_ps(me)->cred.fsuid = 1000u;
    ks_ps(me)->rlim_cur[LINUX_RLIMIT_NPROC] = 2u;   /* itself, and one more */
    g_nproc_b = 0;
    g_nproc_b_r = 1;
    kf_on_sched_unlock(nproc_second_creation);
    ra = vibeos_linux_nproc_take(&a);
    kf_on_sched_unlock(0);
    expect(g_nproc_b_r != 1, "the second creation ran inside the first one's check");
    expect((ra == 0) + (g_nproc_b_r == 0) == 1,
           "of two creations with room for one, exactly one is let through");
    vibeos_linux_nproc_give(a);
    vibeos_linux_nproc_give(g_nproc_b);
    expect(vibeos_linux_nproc_take(&a) == 0, "and the place comes back when the creation is over");
    vibeos_linux_nproc_give(a);
}

/* #190: a thread created while its process is already ending is published
 * with the kill the sweep would have given it - not left to run past the end. */
static void t_clone_during_exit_group(void) {
    const uint64_t fl = LINUX_CLONE_VM | LINUX_CLONE_SIGHAND | LINUX_CLONE_THREAD;
    int me = fresh(86), t;
    uint64_t stack = kf_ualloc(4096) + 4096u;   /* its top, in the caller's memory */
    long tid;

    ks_ps(me)->exit_group = 1u;
    tid = sys(56, fl, stack, 0, 0, 0, 0, 0);
    expect(tid > 0, "a thread created while the process is ending");
    t = tid > 0 ? ks_task_by_tid((uint32_t)tid) : -1;
    expect(t >= 0 && (ks_id(t)->sig_pending & (1ull << VIBEOS_SIGKILL)) != 0u,
           "is published with SIGKILL pending, as exit_group's sweep gives a held one");
    ks_ps(me)->exit_group = 0u;
    tid = sys(56, fl, stack, 0, 0, 0, 0, 0);
    t = tid > 0 ? ks_task_by_tid((uint32_t)tid) : -1;
    expect(t >= 0 && (ks_id(t)->sig_pending & (1ull << VIBEOS_SIGKILL)) == 0u,
           "and one created otherwise is not");
}

/* #195: the parent of a name is found again to judge it; one that cannot be
 * found again - swapped out from under the walk - is not a parent that
 * allows. Both questions answered "yes" to that. */
long linux_may_add(const vibeos_path_t *w);
long linux_may_remove(const vibeos_path_t *w);

static void t_parent_gone(void) {
    vibeos_path_t w;
    int me = fresh(87);

    ks_ps(me)->cred.uid = ks_ps(me)->cred.euid = ks_ps(me)->cred.fsuid = 1000u;
    memset(&w, 0, sizeof(w));
    strcpy(w.path, "/no-such-directory/name");
    w.tail = w.path;
    expect(linux_may_add(&w) < 0, "a name whose parent cannot be found again is not one to create");
    expect(linux_may_remove(&w) < 0, "nor one to remove");
}

/* #194: a socketpair whose ends are each sent through themselves, then
 * closed, held its two endpoints for ever - sixteen of them filled the table
 * of 32 for everybody. Twenty rounds of it must leave room for a pair. */
static long send_self(long fd, uint64_t mh, uint64_t iov, uint64_t ctl, uint64_t buf) {
    linux_msghdr_t *h = (linux_msghdr_t *)kf_uptr(mh);
    uint64_t *io = (uint64_t *)kf_uptr(iov);
    linux_cmsghdr_t *c = (linux_cmsghdr_t *)kf_uptr(ctl);

    memset(h, 0, sizeof(*h));
    memcpy(kf_uptr(buf), "x", 1);
    io[0] = buf;
    io[1] = 1;
    h->msg_iov = iov;
    h->msg_iovlen = 1;
    c->cmsg_len = sizeof(*c) + 4;
    c->cmsg_level = 1;   /* SOL_SOCKET */
    c->cmsg_type = 1;    /* SCM_RIGHTS */
    *(int32_t *)((uint8_t *)kf_uptr(ctl) + sizeof(*c)) = (int32_t)fd;
    h->msg_control = ctl;
    h->msg_controllen = 24;
    return SYS3(46 /* sendmsg */, (uint64_t)fd, mh, 0);
}

/* A socket closed with all it can hold in flight gives all of it back, however
 * few it carries at a time (M-178): four messages of sixteen writing ends of a
 * pipe, whose reader sees the end only when the last of them has gone. */
static void t_scm_rights_dropped(void) {
    uint64_t sv = kf_ualloc(8), pv = kf_ualloc(8), mh = kf_ualloc(64), iov = kf_ualloc(16), ctl = kf_ualloc(96),
             buf = kf_ualloc(8);
    int32_t *s = (int32_t *)kf_uptr(sv), *p = (int32_t *)kf_uptr(pv);
    linux_msghdr_t *h = (linux_msghdr_t *)kf_uptr(mh);
    linux_cmsghdr_t *c = (linux_cmsghdr_t *)kf_uptr(ctl);
    uint32_t i, sent = 0;

    fresh(94);
    expect(SYS4(53, 1, 1, 0, sv) == 0 && SYS2(293, pv, 0x800u /* O_NONBLOCK */) == 0, "a pair and a pipe");
    memset(h, 0, sizeof(*h));
    ((uint64_t *)kf_uptr(iov))[0] = buf;
    ((uint64_t *)kf_uptr(iov))[1] = 1;
    h->msg_iov = iov;
    h->msg_iovlen = 1;
    c->cmsg_len = sizeof(*c) + 16u * 4u;
    c->cmsg_level = 1;
    c->cmsg_type = 1;
    for (i = 0; i < 16u; i++) {
        ((int32_t *)(void *)((uint8_t *)kf_uptr(ctl) + sizeof(*c)))[i] = p[1];
    }
    h->msg_control = ctl;
    h->msg_controllen = sizeof(*c) + 16u * 4u;
    for (i = 0; i < 4u; i++) {
        sent += SYS3(46, (uint64_t)s[0], mh, 0) == 1;
    }
    expect(sent == 4u, "sixty-four descriptors in flight");
    (void)SYS1(3, (uint64_t)p[1]);
    expect(SYS3(0, (uint64_t)p[0], buf, 1) == -VIBEOS_EAGAIN, "they hold the pipe open");
    (void)SYS1(3, (uint64_t)s[1]);
    expect(SYS3(0, (uint64_t)p[0], buf, 1) == 0, "and the close of their socket gives every one back");
    (void)SYS1(3, (uint64_t)s[0]);
    (void)SYS1(3, (uint64_t)p[0]);
}

static void t_scm_rights_cycle(void) {
    uint64_t sv = kf_ualloc(8), mh = kf_ualloc(64), iov = kf_ualloc(16), ctl = kf_ualloc(64),
             buf = kf_ualloc(8);
    int32_t *p = (int32_t *)kf_uptr(sv);
    uint32_t round;
    int ok = 1;

    fresh(93);
    for (round = 0; round < 20u && ok; round++) {
        ok = SYS4(53 /* socketpair */, 1 /* AF_UNIX */, 1 /* SOCK_STREAM */, 0, sv) == 0 &&
             send_self(p[0], mh, iov, ctl, buf) == 1 && send_self(p[1], mh, iov, ctl, buf) == 1 &&
             SYS1(3, (uint64_t)p[0]) == 0 && SYS1(3, (uint64_t)p[1]) == 0;
    }
    expect(ok, "twenty socketpairs, each end sent through itself and closed unread");
    expect(SYS4(53, 1, 1, 0, sv) == 0, "and the cycles were collected: a pair is still to be had");
    (void)SYS1(3, (uint64_t)p[0]);
    (void)SYS1(3, (uint64_t)p[1]);

    /* And nothing somebody can still read is collected. A's end a0 holds a
     * message; a0 is sent through B and closed, and B's other end is kept.
     * a0 is a candidate - every reference to it is in flight - but B's kept
     * end reaches it, so a pass of the collector (a new socket) must leave
     * a0's message to be read by whoever receives a0. */
    {
        uint64_t sb = kf_ualloc(8);
        int32_t *q = (int32_t *)kf_uptr(sb);
        linux_msghdr_t *h = (linux_msghdr_t *)kf_uptr(mh);
        linux_cmsghdr_t *c = (linux_cmsghdr_t *)kf_uptr(ctl);
        long a0, a1, b1, other, got, again;

        expect(SYS4(53, 1, 1, 0, sv) == 0 && SYS4(53, 1, 1, 0, sb) == 0, "two pairs, A and B");
        a0 = p[0];
        a1 = p[1];
        b1 = q[1];
        expect(send_self(a1, mh, iov, ctl, buf) == 1, "a message with a descriptor waiting at a0");
        *(int32_t *)((uint8_t *)kf_uptr(ctl) + sizeof(*c)) = (int32_t)a0;
        expect(SYS3(46, (uint64_t)q[0], mh, 0) == 1 && SYS1(3, (uint64_t)a0) == 0 &&
                   SYS1(3, (uint64_t)q[0]) == 0,
               "a0 sent through B, and a0 and B's sending end closed");
        other = SYS3(41 /* socket */, 1, 1, 0);
        expect(other >= 0, "a new socket, which runs the collector");
        memset(kf_uptr(ctl), 0, 64);
        h->msg_controllen = 64;
        h->msg_flags = 0;
        got = SYS3(47 /* recvmsg */, (uint64_t)b1, mh, 0);
        again = got == 1 ? *(int32_t *)((uint8_t *)kf_uptr(ctl) + sizeof(*c)) : -1;
        expect(again >= 0, "B's kept end receives a0");
        memset(kf_uptr(ctl), 0, 64);
        h->msg_controllen = 64;
        h->msg_flags = 0;
        expect(again >= 0 && SYS3(47, (uint64_t)again, mh, 0) == 1 && c->cmsg_type == 1,
               "and a0 still holds its message and the descriptor in it: nothing reachable was taken");
        (void)SYS1(3, (uint64_t)again);
        (void)SYS1(3, (uint64_t)a1);
        (void)SYS1(3, (uint64_t)b1);
        (void)SYS1(3, (uint64_t)other);
    }
}

/* #173: RLIMIT_MSGQUEUE is a user's, over all its queues, charged at their
 * full size when they are made - and another user's room is its own. */
static void t_mq_rlimit(void) {
    int me = fresh(92);
    long q1, q2, q3;

    ks_ps(me)->cred.uid = ks_ps(me)->cred.euid = ks_ps(me)->cred.suid = ks_ps(me)->cred.fsuid = 1000u;
    ks_ps(me)->rlim_cur[LINUX_RLIMIT_MSGQUEUE] = 100000u;   /* one default queue: 10 x 8192 and change */
    q1 = SYS4(240 /* mq_open */, ustr("rl-a"), 0x42u /* O_CREAT | O_RDWR */, 0600u, 0);
    expect(q1 >= 0, "a queue within the user's RLIMIT_MSGQUEUE");
    q2 = SYS4(240, ustr("rl-b"), 0x42u, 0600u, 0);
    expect(q2 == -VIBEOS_EMFILE, "a second that would take it past the limit is EMFILE, as Linux");
    ks_ps(me)->cred.uid = ks_ps(me)->cred.euid = ks_ps(me)->cred.suid = ks_ps(me)->cred.fsuid = 1001u;
    q3 = SYS4(240, ustr("rl-c"), 0x42u, 0600u, 0);
    expect(q3 >= 0, "while another user has its own room");
    ks_ps(me)->cred.uid = ks_ps(me)->cred.euid = ks_ps(me)->cred.suid = ks_ps(me)->cred.fsuid = 1000u;
    expect(SYS1(241 /* mq_unlink */, ustr("rl-a")) == 0 && SYS1(3 /* close */, (uint64_t)q1) == 0 &&
               (q2 = SYS4(240, ustr("rl-b"), 0x42u, 0600u, 0)) >= 0,
           "and a queue gone gives its charge back");
    (void)SYS1(3, (uint64_t)q2);
    (void)SYS1(241, ustr("rl-b"));
    (void)SYS1(3, (uint64_t)q3);
    ks_ps(me)->cred.uid = ks_ps(me)->cred.euid = ks_ps(me)->cred.suid = ks_ps(me)->cred.fsuid = 1001u;
    (void)SYS1(241, ustr("rl-c"));
}

/* #169: a connect walks to the socket as the caller. A root directory of 0700
 * holding a socket anybody may write to: the socket is not reachable by
 * somebody who may not enter the directory. */
/* The socket for news of devices (DE1): what libudev does with one, and that nothing
 * else of netlink is claimed. */
static void t_devnews(void) {
    linux_sockaddr_nl_t a = {.nl_family = LINUX_AF_NETLINK, .nl_groups = 2u}, got;
    uint64_t u, before;
    int32_t v = 0;
    long fd;

    fresh(175);
    u = kf_ualloc(4096);
    expect(SYS3(41, 16, 3, 0) == -VIBEOS_EPROTONOSUPPORT && SYS3(41, 16, 1, 15) == -VIBEOS_ESOCKTNOSUPPORT,
           "news: no routes, and no stream");
    fd = SYS3(41, 16, 3 | LINUX_SOCK_CLOEXEC, 15);
    expect(fd >= 0 && SYS3(72, (uint64_t)fd, 1 /* F_GETFD */, 0) == 1, "news: a socket, closed at exec when asked");
    memcpy(kf_uptr(u), &a, sizeof(a));
    expect(SYS3(49, (uint64_t)fd, u, 8) == -VIBEOS_EINVAL && SYS3(49, (uint64_t)fd, u, sizeof(a)) == 0,
           "news: bound to a group");
    *(int32_t *)kf_uptr(u + 64) = (int32_t)sizeof(got);
    expect(SYS3(51, (uint64_t)fd, u + 32, u + 64) == 0, "news: it has an address");
    memcpy(&got, kf_uptr(u + 32), sizeof(got));
    expect(got.nl_family == LINUX_AF_NETLINK && got.nl_groups == 2u && got.nl_pid == ks_id(ks_current())->tgid &&
               *(int32_t *)kf_uptr(u + 64) == (int32_t)sizeof(got), "news: the process's number and the group it asked for");
    *(int32_t *)kf_uptr(u + 64) = 4;
    expect(sys(55, (uint64_t)fd, 1, 39 /* SO_DOMAIN */, u + 32, u + 64, 0, 0) == 0 &&
               *(int32_t *)kf_uptr(u + 32) == 16, "news: it says its family");
    *(linux_pollfd_t *)kf_uptr(u) = (linux_pollfd_t){.fd = (int32_t)fd, .events = 1};
    before = ks_ticks();
    expect(SYS3(7, u, 1, 50) == 0 && ks_ticks() > before, "news: there is none, and poll waits for it");
    expect(sys(45, (uint64_t)fd, u, 64, 0x40 /* MSG_DONTWAIT */, 0, 0, 0) == -VIBEOS_EAGAIN &&
               sys(44, (uint64_t)fd, u, 4, 0, 0, 0, 0) == -VIBEOS_ECONNREFUSED, "news: none to read, nobody to tell");
    expect(SYS2(50, (uint64_t)fd, 1) == -VIBEOS_EOPNOTSUPP && SYS2(48, (uint64_t)fd, 0) == -VIBEOS_EOPNOTSUPP,
           "news: not a connection");
    expect(SYS3(16, (uint64_t)fd, LINUX_FIONREAD, u) == 0 && kf_peek(u, &v, 4) == 0 && v == 0, "news: nothing waits");
    (void)SYS1(3, (uint64_t)fd);
}

static void t_unix_connect_search(void) {
    static const char p[] = "/tmp/ux-priv/s";
    uint64_t sa = kf_ualloc(110);
    uint8_t *b = (uint8_t *)kf_uptr(sa);
    long srv, cli;
    int me = fresh(91);

    memset(b, 0, 110);
    b[0] = 1;   /* AF_UNIX */
    memcpy(b + 2, p, sizeof(p));
    expect(SYS2(83 /* mkdir */, ustr("/tmp/ux-priv"), 0700u) == 0, "a directory only root may enter");
    srv = SYS3(41 /* socket */, 1, 1 /* SOCK_STREAM */, 0);
    expect(srv >= 0 && SYS3(49 /* bind */, (uint64_t)srv, sa, 2u + sizeof(p)) == 0 &&
               SYS2(50 /* listen */, (uint64_t)srv, 4) == 0 && SYS2(90 /* chmod */, ustr(p), 0777u) == 0,
           "a socket in it that anybody may write to");
    ks_ps(me)->cred.uid = ks_ps(me)->cred.euid = ks_ps(me)->cred.suid = ks_ps(me)->cred.fsuid = 1000u;
    cli = SYS3(41, 1, 1, 0);
    expect(cli >= 0 && SYS3(42 /* connect */, (uint64_t)cli, sa, 2u + sizeof(p)) == -VIBEOS_EACCES,
           "a user who may not search the directory cannot connect to it: EACCES");
}

/* M-307: the endpoints are 512 and the epoll entries 512 for the whole machine,
 * and one program could hold them all. */
static void t_pool_shares(void) {
    int me = fresh(92);
    uint64_t sv = kf_ualloc(8), sa = kf_ualloc(110), ev, attr;   /* ev, attr: after the fresh() that empties the arena */
    char name[4] = "sh?";
    uint8_t *b = (uint8_t *)kf_uptr(sa);
    long fd[400], ep[20], r = 0, srv, cli;
    uint32_t n, i, k, added = 0;
    kf_outcome_t how = KF_RETURNED;

    for (n = 0; n < 399u && (fd[n] = SYS3(41, 1, 1, 0)) >= 0; n++) {
    }
    expect(n == 384u && fd[n] == -VIBEOS_ENOBUFS, "one process holds three quarters of the local sockets, then ENOBUFS");
    ks_id(me)->tgid = 93;
    expect(SYS4(53, 1, 1, 0, sv) == 0, "and another process still gets a pair");
    ks_id(me)->tgid = 92;
    (void)SYS1(3, (uint64_t)fd[0]);
    (void)SYS1(3, (uint64_t)fd[1]);
    srv = SYS3(41, 1, 1, 0);
    cli = SYS3(41, 1, 1, 0);
    memset(b, 0, 110);
    b[0] = 1;
    memcpy(b + 2, "\0share", 6);
    expect(srv >= 0 && cli >= 0 && SYS3(49, (uint64_t)srv, sa, 8) == 0 && SYS2(50, (uint64_t)srv, 4) == 0 &&
           sys(42, (uint64_t)cli, sa, 8, 0, 0, 0, &how) == -VIBEOS_ENOBUFS && how == KF_RETURNED,
           "a connect past the share is refused, not a wait nobody can end");

    me = fresh(94);
    ev = kf_ualloc(sizeof(linux_epoll_event_t));
    ((linux_epoll_event_t *)kf_uptr(ev))->events = 1;
    for (i = 0; i < 20u; i++) {
        ep[i] = SYS1(291, 0);
    }
    for (i = 0; i < 16u; i++) {
        fd[i] = SYS2(290, 0, 0);
    }
    for (i = 0; i < 20u && r == 0; i++) {
        for (k = 0; k < 16u && r == 0; k++) {
            r = SYS4(233, (uint64_t)ep[i], 1, (uint64_t)fd[k], ev);
            added += r == 0;
        }
    }
    expect(added == 256u && r == -VIBEOS_ENOSPC, "one process holds half of epoll's entries, then ENOSPC");
    ks_id(me)->tgid = 95;
    expect(SYS4(233, (uint64_t)ep[19], 1, (uint64_t)fd[0], ev) == 0, "and another process still adds one");
    {
        /* M-267: 1 + 8 + 8 + 8 epolls, each watching the whole level below. No
         * chain is longer than four. A look at the top asks 8 + 64 + 512
         * entries, and 64 more for each one the last level watches: six fit
         * in 1024 and the seventh does not. */
        long lv[4][8], v = 0;
        uint32_t l, before = 0;
        int built = 1;

        for (i = 0; i < 20u; i++) {
            (void)SYS1(3, (uint64_t)ep[i]);
        }
        me = fresh(94);
        ev = kf_ualloc(sizeof(linux_epoll_event_t));
        ((linux_epoll_event_t *)kf_uptr(ev))->events = 1;
        fd[0] = SYS2(290, 0, 0);
        for (l = 0; l < 4u; l++) {
            for (i = 0; i < (l == 0u ? 1u : 8u); i++) {
                built &= (lv[l][i] = SYS1(291, 0)) >= 0;
            }
        }
        for (l = 0; l < 3u; l++) {
            for (i = 0; i < (l == 0u ? 1u : 8u); i++) {
                for (k = 0; k < 8u; k++) {
                    built &= SYS4(233, (uint64_t)lv[l][i], 1, (uint64_t)lv[l + 1u][k], ev) == 0;
                }
            }
        }
        for (i = 0; i < 6u; i++) {
            built &= SYS4(233, (uint64_t)lv[3][i], 1, (uint64_t)fd[0], ev) == 0;
        }
        before = linux_epoll_entries();
        v = SYS4(233, (uint64_t)lv[3][6], 1, (uint64_t)fd[0], ev);
        expect(built && v == -VIBEOS_EINVAL && linux_epoll_entries() == before,
               "epolls that multiply a look past its bound: EINVAL, and nothing is added");
        expect(SYS4(233, (uint64_t)lv[0][0], 1, (uint64_t)fd[0], ev) == 0 &&
               SYS4(232, (uint64_t)lv[0][0], kf_ualloc(128), 8, 0) == 0,
               "one more at the top is one more, and the look ends");
        for (l = 0; l < 4u; l++) {
            for (i = 0; i < (l == 0u ? 1u : 8u); i++) {
                (void)SYS1(3, (uint64_t)lv[l][i]);
            }
        }
        for (i = 0; i < 20u; i++) {
            ep[i] = SYS1(291, 0);
        }
        for (i = 0; i < 16u; i++) {
            fd[i] = i == 0u ? fd[0] : SYS2(290, 0, 0);
        }
        for (i = 0, added = 0; i < 16u; i++) {
            for (k = 0; k < 16u; k++) {
                added += SYS4(233, (uint64_t)ep[i], 1, (uint64_t)fd[k], ev) == 0;
            }
        }
        expect(added == 256u, "and the share is whole again");
    }
    expect(SYS4(233, (uint64_t)ep[0], 2 /* DEL */, (uint64_t)fd[0], ev) == 0 &&
           SYS4(233, (uint64_t)ep[19], 1, (uint64_t)fd[1], ev) == 0, "and one taken away makes room for one");

    /* Small queues: a user's share runs out long before RLIMIT_MSGQUEUE. */
    me = fresh(96);
    attr = kf_ualloc(sizeof(linux_mq_attr_t));
    ks_ps(me)->cred.uid = ks_ps(me)->cred.euid = 1000u;
    ((linux_mq_attr_t *)kf_uptr(attr))->mq_maxmsg = ((linux_mq_attr_t *)kf_uptr(attr))->mq_msgsize = 1;
    for (n = 0; n < 40u; n++) {
        name[2] = (char)('A' + n);
        if ((r = SYS4(240, ustr(name), 0x42u, 0600u, attr)) < 0) {
            break;
        }
        (void)SYS1(3, (uint64_t)r);
    }
    expect(n == 24u && r == -VIBEOS_ENOSPC, "one user holds three quarters of the message queues, then ENOSPC");
    ks_ps(me)->cred.uid = ks_ps(me)->cred.euid = 1001u;
    expect(SYS4(240, ustr("sh-other"), 0x42u, 0600u, attr) >= 0, "and another user still makes one");
    ks_ps(me)->cred.uid = ks_ps(me)->cred.euid = 0;
    (void)SYS1(241, ustr("sh-other"));
    for (i = 0; i < n; i++) {
        name[2] = (char)('A' + i);
        (void)SYS1(241, ustr(name));
    }
}

/* #179: O_PATH names a file and does no I/O on it, whatever access mode came
 * with it. Opened O_PATH|O_RDWR by root and kept after the uid is dropped,
 * it read and wrote the file. */
static void t_o_path(void) {
    uint64_t buf = kf_ualloc(16), sb = kf_ualloc(sizeof(linux_stat_t));
    uint8_t *b = (uint8_t *)kf_uptr(buf);
    long fd, p;
    int me = fresh(90);

    fd = SYS4(257 /* openat */, (uint64_t)-100, ustr("/tmp/o-path"), 0x42u /* O_CREAT | O_RDWR */, 0600u);
    memcpy(b, "secret", 6);
    expect(fd >= 0 && SYS3(1 /* write */, (uint64_t)fd, buf, 6) == 6, "a root file, 0600, with six bytes");
    p = SYS4(257, (uint64_t)-100, ustr("/tmp/o-path"), VIBEOS_O_PATH | VIBEOS_O_RDWR, 0);
    expect(p >= 0, "opened O_PATH|O_RDWR");
    ks_ps(me)->cred.uid = ks_ps(me)->cred.euid = ks_ps(me)->cred.suid = ks_ps(me)->cred.fsuid = 1000u;
    memset(b, 0, 16);
    expect(SYS3(0 /* read */, (uint64_t)p, buf, 6) < 0 && b[0] == 0, "an O_PATH descriptor reads nothing");
    expect(SYS3(1, (uint64_t)p, buf, 1) < 0, "nor writes");
    expect(SYS4(17 /* pread64 */, (uint64_t)p, buf, 6, 0) < 0 && SYS4(18 /* pwrite64 */, (uint64_t)p, buf, 1, 0) < 0,
           "nor at an offset");
    expect(SYS2(77 /* ftruncate */, (uint64_t)p, 0) < 0, "nor cuts it");
    expect(SYS3(8 /* lseek */, (uint64_t)p, 0, 2) < 0, "nor seeks");
    expect(sys(9 /* mmap */, 0, 4096, 3 /* PROT_READ|WRITE */, 1 /* MAP_SHARED */, (uint64_t)p, 0, 0) < 0,
           "nor is mapped");
    expect(SYS2(5 /* fstat */, (uint64_t)p, sb) == 0 && ((linux_stat_t *)kf_uptr(sb))->st_size == 6u,
           "and fstat, which is what it is for, answers");
    expect(SYS4(257, (uint64_t)-100, ustr("/tmp/o-path"), VIBEOS_O_PATH, 0) >= 0,
           "an unprivileged O_PATH open of a 0600 file needs no permission on it, as Linux");
    expect(SYS4(257, (uint64_t)-100, ustr("/tmp/o-path"), VIBEOS_O_RDONLY, 0) == -VIBEOS_EACCES,
           "while a plain open of it is refused");
}

/* M-263: a directory and a symbolic link are made with their owner and mode.
 * They were given them afterwards, by name, and whoever could write in the
 * directory above could have put a root file there by then. The filesystem
 * here cannot change attributes at all, so only being born with them passes. */
static void t_made_owned(void) {
    static vibeos_fs_ops_t ops;
    const vibeos_fs_ops_t *was;
    vibeos_fsmount_t *m;
    const char *tail;
    linux_stat_t st;
    int me;

    fresh(101);
    me = ks_current();
    expect(vibeos_fs_resolve("/tmp", &m, &tail) == 0, "the tmpfs is there");
    was = m->ops;
    ops = *was;
    ops.setattr = 0;
    ops.setattr_node = 0;
    m->ops = &ops;
    ks_ps(me)->cred.uid = ks_ps(me)->cred.euid = ks_ps(me)->cred.suid = ks_ps(me)->cred.fsuid = 1000u;
    ks_ps(me)->cred.gid = ks_ps(me)->cred.egid = ks_ps(me)->cred.sgid = ks_ps(me)->cred.fsgid = 1001u;
    expect(SYS2(83 /* mkdir */, ustr("/tmp/mine"), 0700) == 0, "a directory of the caller's");
    expect(SYS2(88 /* symlink */, ustr("mine"), ustr("/tmp/lmine")) == 0, "and a link");
    m->ops = was;
    expect(tmp_stat("/tmp/mine", 1, &st) == 0 && st.st_uid == 1000u && st.st_gid == 1001u &&
           st.st_mode == (VIBEOS_S_IFDIR | 0700u), "a directory is born its maker's, with its mode");
    expect(tmp_stat("/tmp/lmine", 0, &st) == 0 && st.st_uid == 1000u && st.st_gid == 1001u,
           "a symbolic link is born its maker's");
}

/* #181: a directory descriptor whose directory was removed and another made
 * at its name. A relative walk through the descriptor used its path, and so
 * created in the newcomer. */
static void t_dirfd_replaced(void) {
    vibeos_fsmount_t *m = 0;
    const char *tail = 0;
    vibeos_fs_node_t n;
    long dfd;

    fresh(89);
    expect(SYS2(83 /* mkdir */, ustr("/tmp/dirfd-old"), 0755u) == 0, "a directory");
    dfd = SYS4(257 /* openat */, (uint64_t)-100, ustr("/tmp/dirfd-old"), 0x10000u /* O_DIRECTORY */, 0);
    expect(dfd >= 0, "and a descriptor for it");
    {
        /* ext4 hands a freed inode's number to the next file made, with
         * another generation; tmpfs never does, so it is said here. */
        vibeos_file_t *f = vibeos_fdtable_get(&ks_ps(ks_current())->files, (uint32_t)dfd);

        expect(f && !vibeos_file_dir_moved(f) && vibeos_file_still_at_path(f), "which is at its path");
        if (f) {
            f->node_gen++;
            expect(vibeos_file_dir_moved(f) && !vibeos_file_still_at_path(f),
                   "another life of the same inode is not the same directory");
            f->node_gen--;
        }
    }
    expect(SYS1(84 /* rmdir */, ustr("/tmp/dirfd-old")) == 0 &&
               SYS2(83, ustr("/tmp/dirfd-old"), 0755u) == 0,
           "removed, and another made at the name");
    expect(SYS4(257, (uint64_t)dfd, ustr("made-here"), 0x42u /* O_CREAT | O_RDWR */, 0600u) ==
               -VIBEOS_ENOENT,
           "a creation through the old descriptor is ENOENT, as Linux says of a removed directory");
    expect(vibeos_fs_resolve("/tmp/dirfd-old/made-here", &m, &tail) != 0 ||
               vibeos_fs_lookup(m, tail[0] == '/' ? tail + 1 : tail, &n) != 0,
           "and nothing was made in the new directory");
    expect(SYS1(81 /* fchdir */, (uint64_t)dfd) == -VIBEOS_ENOENT, "nor does fchdir go to the new one");
}

/* #181: the working directory, removed and made again by somebody else. The
 * path was all that was kept, so a relative name went into the newcomer. */
static void t_cwd_replaced(void) {
    vibeos_procstate_t *ps;
    vibeos_fsmount_t *m = 0;
    const char *tail = 0;
    vibeos_fs_node_t n;
    uint64_t b;
    long pid;

    (void)fresh(90);
    b = kf_ualloc(256);
    expect(SYS2(83 /* mkdir */, ustr("/tmp/cwd-old"), 0755u) == 0 &&
               SYS1(80 /* chdir */, ustr("/tmp/cwd-old")) == 0 &&
               SYS2(83, ustr("inside"), 0755u) == 0 && SYS1(84 /* rmdir */, ustr("inside")) == 0,
           "a working directory, used");
    expect(SYS2(82 /* rename */, ustr("/tmp/cwd-old"), ustr("/tmp/cwd-new")) == 0 &&
               SYS2(79 /* getcwd */, b, 256) == 13 && SYS2(83, ustr("after"), 0755u) == 0 &&
               SYS1(84, ustr("after")) == 0,
           "renamed, it is still where the process works");
    expect(SYS1(84, ustr("/tmp/cwd-new")) == 0, "removed");
    expect(SYS2(79, b, 256) == -VIBEOS_ENOENT, "getcwd is ENOENT");
    expect(SYS2(83, ustr("/tmp/cwd-new"), 0755u) == 0, "and another made at the name");
    expect(SYS4(257 /* openat */, (uint64_t)-100, ustr("made-here"), 0x42u /* O_CREAT | O_RDWR */, 0600u) ==
               -VIBEOS_ENOENT,
           "a relative name does not go into the new directory");
    expect(vibeos_fs_resolve("/tmp/cwd-new/made-here", &m, &tail) != 0 ||
               vibeos_fs_lookup(m, tail[0] == '/' ? tail + 1 : tail, &n) != 0,
           "and nothing was made there");
    pid = SYS0(57 /* fork */);
    ps = pid > 0 ? ks_ps(ks_current()) : 0;
    expect(ps != 0, "a child");
    if (ps) {
        vibeos_procstate_t *cps = 0;
        uint32_t s;

        for (s = 0; s < ks_slots(); s++) {
            if (ks_ps((int)s) && ks_ps((int)s) != ps && ks_ps((int)s)->cwd_node == ps->cwd_node) {
                cps = ks_ps((int)s);
            }
        }
        expect(cps && cps->cwd_mnt == ps->cwd_mnt && cps->cwd_gen == ps->cwd_gen,
               "starts in the same directory, not only at the same path");
    }
    expect(SYS1(80, ustr("/tmp/cwd-new")) == 0 && SYS2(83, ustr("inside"), 0755u) == 0,
           "entered again by name, it is the new one");
}

/* #195: the directory a name was judged in, swapped for another between the
 * walk and the change. The lookup below does the swap the moment the walk has
 * seen the victim, which is what another thread would have to win. */
/* #181: a description's path is copied under the lock a rename rewrites it
 * with. The lock here does the rename as it is taken, which is the latest a
 * rename can come before the copy: what is copied is one name or the other. */
static vibeos_file_t *g_moving;
static int g_file_locks;

static void moving_lock(void) {
    uint32_t i;
    static const char to[] = "/tmp/pc/longer-name";

    g_file_locks++;
    if (g_moving) {
        for (i = 0; i < sizeof(to); i++) {
            g_moving->path[i] = to[i];
        }
        g_moving = 0;
    }
}

static void moving_unlock(void) {
    g_file_locks--;
}

static void t_path_copied(void) {
    uint64_t buf;
    char path[VIBEOS_FILE_PATH];
    vibeos_file_t *f;
    long fd, n;

    fresh(106);
    buf = kf_ualloc(4096);
    expect(SYS2(83 /* mkdir */, ustr("/tmp/pc"), 0755u) == 0 &&
               SYS2(133 /* mknod */, ustr("/tmp/pc/aaaa"), 0100644u) == 0 &&
               SYS2(133, ustr("/tmp/pc/bbbb"), 0100644u) == 0 && SYS2(133, ustr("/tmp/pc/cccc"), 0100644u) == 0,
           "a directory of three files");
    fd = SYS4(257 /* openat */, (uint64_t)-100, ustr("/tmp/pc/aaaa"), 0, 0);
    f = fd >= 0 ? vibeos_fdtable_get(&ks_ps(ks_current())->files, (int)fd) : 0;
    expect(f != 0, "one of them opened");
    if (!f) {
        return;
    }
    vibeos_file_set_lock(moving_lock, moving_unlock);
    g_moving = f;
    expect(vibeos_file_path_copy(f, path) == 19u && strcmp(path, "/tmp/pc/longer-name") == 0 && g_file_locks == 0,
           "a path is read holding the lock it is rewritten under");
    g_moving = 0;
    vibeos_file_set_lock(0, 0);
    expect(SYS1(3, (uint64_t)fd) == 0, "closed");

    /* And a listing stays in its directory to the end, not only at the start. */
    fd = SYS4(257, (uint64_t)-100, ustr("/tmp/pc"), 0x10000u /* O_DIRECTORY */, 0);
    n = SYS3(217 /* getdents64 */, (uint64_t)fd, buf, 80);
    expect(fd >= 0 && n > 0, "a listing begun");
    expect(SYS1(87, ustr("/tmp/pc/aaaa")) == 0 && SYS1(87, ustr("/tmp/pc/bbbb")) == 0 &&
               SYS1(87, ustr("/tmp/pc/cccc")) == 0 && SYS1(84 /* rmdir */, ustr("/tmp/pc")) == 0 &&
               SYS2(83, ustr("/tmp/pc"), 0700u) == 0 && SYS2(133, ustr("/tmp/pc/dddd"), 0100600u) == 0 &&
               SYS2(133, ustr("/tmp/pc/eeee"), 0100600u) == 0 && SYS2(133, ustr("/tmp/pc/ffff"), 0100600u) == 0,
           "and the directory replaced");
    expect(SYS3(217, (uint64_t)fd, buf, 4096) == 0, "it ends there: the other's names are not read out");
}

static const vibeos_fs_ops_t *g_swap_was;
static const char *g_swap_on;
static int g_swap_skip;

static int swap_lookup(void *fs, const char *path, vibeos_fs_node_t *out) {
    int r = g_swap_was->lookup(fs, path, out);

    if (g_swap_on && strcmp(path, g_swap_on) == 0 && g_swap_skip-- == 0) {
        g_swap_on = 0;
        (void)g_swap_was->rename(fs, "sw", "sw-mine", 0);
        (void)g_swap_was->rename(fs, "sw-root", "sw", 0);
    }
    return r;
}

static void t_dir_swapped(void) {
    static vibeos_fs_ops_t ops;
    vibeos_fsmount_t *m;
    const char *tail;
    vibeos_fs_node_t n;
    vibeos_cred_t root;
    int me, k;

    fresh(104);
    me = ks_current();
    root = ks_ps(me)->cred;
    expect(vibeos_fs_resolve("/tmp", &m, &tail) == 0, "the tmpfs is there");
    for (k = 0; k < 6; k++) {
        static const char *const what[6] = { "unlink", "rmdir", "open", "mkdir", "rename", "symlink" };
        long r = 0;

        expect(SYS2(83 /* mkdir */, ustr("/tmp/sw"), 0755u) == 0 &&
                   SYS2(83, ustr("/tmp/sw/d"), 0755u) == 0 &&
                   SYS3(92 /* chown */, ustr("/tmp/sw"), 1000u, 1000u) == 0 &&
                   SYS2(133 /* mknod */, ustr("/tmp/sw/f"), 0100644u) == 0 &&
                   SYS3(92, ustr("/tmp/sw/f"), 1000u, 1000u) == 0 &&
                   SYS3(92, ustr("/tmp/sw/d"), 1000u, 1000u) == 0 &&
                   SYS2(133, ustr("/tmp/swsrc"), 0100644u) == 0 &&
                   SYS3(92, ustr("/tmp/swsrc"), 1000u, 1000u) == 0 &&
                   SYS2(83, ustr("/tmp/sw-root"), 0755u) == 0 &&
                   SYS2(83, ustr("/tmp/sw-root/d"), 0755u) == 0 &&
                   SYS2(133, ustr("/tmp/sw-root/f"), 0100644u) == 0,
               "the caller's directory, and one of root's with the same names in it");
        g_swap_was = m->ops;
        ops = *g_swap_was;
        ops.lookup = swap_lookup;
        m->ops = &ops;
        ks_ps(me)->cred.uid = ks_ps(me)->cred.euid = ks_ps(me)->cred.suid = ks_ps(me)->cred.fsuid = 1000u;
        g_swap_skip = 0;
        if (k == 0) {
            g_swap_on = "sw/f";
            r = SYS1(87 /* unlink */, ustr("/tmp/sw/f"));
        } else if (k == 1) {
            g_swap_on = "sw/d";
            r = SYS1(84 /* rmdir */, ustr("/tmp/sw/d"));
        } else if (k == 2) {
            g_swap_on = "sw/new";
            r = SYS4(257 /* openat */, (uint64_t)-100, ustr("/tmp/sw/new"), 0x41u /* O_CREAT | O_WRONLY */, 0600u);
        } else if (k == 3) {
            g_swap_on = "sw/new";
            r = SYS2(83, ustr("/tmp/sw/new"), 0700u);
        } else if (k == 4) {
            g_swap_on = "sw/new";
            /* From elsewhere, so that only where it goes was swapped. */
            r = SYS2(82 /* rename */, ustr("/tmp/swsrc"), ustr("/tmp/sw/new"));
        } else {
            g_swap_on = "sw/new";
            r = SYS2(88 /* symlink */, ustr("x"), ustr("/tmp/sw/new"));
        }
        expect(g_swap_on == 0, "the directory was swapped during the call");
        m->ops = g_swap_was;
        ks_ps(me)->cred = root;
        g_swap_on = 0;
        if (r != -VIBEOS_EACCES) {
            printf("  %s answered %ld\n", what[k], r);
        }
        expect(r == -VIBEOS_EACCES, "what is there now was asked, and refused");
        expect(vibeos_fs_lookup(m, "sw/f", &n) == 0 && vibeos_fs_lookup(m, "sw/d", &n) == 0 &&
                   vibeos_fs_lookup(m, "sw/new", &n) != 0,
               "and root's directory is as it was");
        expect(SYS1(87, ustr("/tmp/swsrc")) == 0, "the source did not move");
        (void)SYS1(87, ustr("/tmp/sw/f"));
        (void)SYS1(84, ustr("/tmp/sw/d"));
        (void)SYS1(84, ustr("/tmp/sw"));
        (void)SYS1(87, ustr("/tmp/sw-mine/f"));
        (void)SYS1(84, ustr("/tmp/sw-mine/d"));
        expect(SYS1(84, ustr("/tmp/sw-mine")) == 0, "cleared for the next");
    }
}

/* #195: a file whose name goes with its last descriptor, and another put at
 * the name between the question "is it still mine?" and the removal. */
static void t_release_swapped(void) {
    static vibeos_fs_ops_t ops;
    vibeos_fsmount_t *m;
    const char *tail;
    vibeos_fs_node_t was, now;
    vibeos_file_t *f;
    long fd;

    fresh(105);
    expect(vibeos_fs_resolve("/tmp", &m, &tail) == 0, "the tmpfs is there");
    fd = SYS4(257 /* openat */, (uint64_t)-100, ustr("/tmp/sw"), 0x42u /* O_CREAT | O_RDWR */, 0600u);
    expect(fd >= 0 && SYS2(133 /* mknod */, ustr("/tmp/sw-root"), 0100644u) == 0 &&
               vibeos_fs_lookup(m, "sw-root", &was) == 0, "a file, and another");
    f = vibeos_fdtable_get(&ks_ps(ks_current())->files, (int)fd);
    expect(f != 0, "its description");
    if (!f) {
        return;
    }
    f->unlink_on_release = 1;
    g_swap_was = m->ops;
    ops = *g_swap_was;
    ops.lookup = swap_lookup;
    m->ops = &ops;
    g_swap_skip = 0;
    g_swap_on = "sw";
    expect(SYS1(3 /* close */, (uint64_t)fd) == 0 && g_swap_on == 0, "closed, with the swap during it");
    m->ops = g_swap_was;
    g_swap_on = 0;
    expect(vibeos_fs_lookup(m, "sw", &now) == 0 && now.id == was.id && now.gen == was.gen,
           "the file put at the name is not the one removed");
    (void)SYS1(87, ustr("/tmp/sw"));
    (void)SYS1(87, ustr("/tmp/sw-mine"));
}

/* #182: a descriptor whose file moved where its path does not follow, with
 * another file put at the old name. linkat(AT_EMPTY_PATH) links by name, and
 * must refuse rather than link the stranger. The move is made below the
 * descriptors, as one too long for a description's path is. */
static void t_link_stale_name(void) {
    vibeos_fsmount_t *m = 0;
    const char *tail = 0;
    vibeos_fs_node_t n;
    long fd, other;

    fresh(88);
    fd = SYS4(257 /* openat */, (uint64_t)-100, ustr("/tmp/stale-a"), 0x42u /* O_CREAT | O_RDWR */, 0600u);
    expect(fd >= 0, "a file, and a descriptor for it");
    expect(vibeos_fs_resolve("/tmp/stale-a", &m, &tail) == 0, "its mount");
    while (*tail == '/') {
        tail++;
    }
    expect(vibeos_fs_rename(m, tail, "stale-moved", 0) == 0, "moved where the descriptor does not follow");
    other = SYS4(257, (uint64_t)-100, ustr("/tmp/stale-a"), 0x42u, 0600u);
    expect(other >= 0, "and somebody else's file at the old name");
    expect(SYS5(265 /* linkat */, (uint64_t)fd, ustr(""), (uint64_t)-100, ustr("/tmp/stale-link"),
                0x1000u /* AT_EMPTY_PATH */) == -VIBEOS_ENOENT,
           "linkat AT_EMPTY_PATH of that descriptor refuses, rather than linking the stranger");
    expect(vibeos_fs_lookup(m, "stale-link", &n) != 0, "and no link was made");
    {
        uint64_t sb = kf_ualloc(sizeof(linux_stat_t)), ob = kf_ualloc(sizeof(linux_stat_t));

        expect(SYS2(5 /* fstat */, (uint64_t)fd, sb) == 0 && SYS2(5, (uint64_t)other, ob) == 0 &&
                   ((linux_stat_t *)kf_uptr(sb))->st_ino != ((linux_stat_t *)kf_uptr(ob))->st_ino,
               "fstat of the descriptor reports its own file, not the one now at its old name");
    }
}

/* #192: get_robust_list answers for the thread that was found. Right after
 * the lookup lets the scheduler's lock go, the thread ends and its slot goes
 * to a root process with a list of its own; what comes back must be the
 * first thread's head, judged by the first thread's credentials. */
static int g_robust_slot, g_robust_root;

static void robust_recycle(void) {
    kf_retire(g_robust_slot);
    ks_id(g_robust_slot)->robust_head = 0xBADull;
    ks_set_ps(g_robust_slot, ks_ps(g_robust_root));
}

/* sched_yield with nothing else to run returns at once, as Linux's does: it
 * used to sleep a tick every time, and a program polling with it paid 10 ms a
 * look (the threads test's race rounds, 38 s of a boot). The fake kernel has
 * nothing else to run, and its clock moves only when the task waits. */
static void t_yield_alone(void) {
    uint64_t before = ks_ticks();
    int k;

    for (k = 0; k < 50; k++) {
        expect(SYS0(24) == 0, "sched_yield returns 0");
    }
    expect(ks_ticks() == before, "sched_yield with nothing else to run does not wait for the clock");
}

static void t_robust_list_recycled(void) {
    uint64_t head = kf_ualloc(8), len = kf_ualloc(8);
    int me = fresh(82), them = kf_spawn(83, 83);

    g_robust_root = kf_spawn(84, 84);   /* root's credentials: the fake's default */
    ks_ps(me)->cred.uid = ks_ps(me)->cred.euid = ks_ps(me)->cred.suid = ks_ps(me)->cred.fsuid = 1000u;
    ks_ps(me)->cred.gid = ks_ps(me)->cred.egid = ks_ps(me)->cred.sgid = ks_ps(me)->cred.fsgid = 1000u;
    ks_ps(them)->cred = ks_ps(me)->cred;
    ks_id(them)->robust_head = 0x1234ull;
    g_robust_slot = them;
    kf_on_sched_unlock(robust_recycle);
    expect(SYS3(274 /* get_robust_list */, 83, head, len) == 0 &&
               *(uint64_t *)kf_uptr(head) == 0x1234ull,
           "get_robust_list of a thread whose slot changed hands: that thread's head, its own judge");
    kf_on_sched_unlock(0);
}

/* Three credential checks from GitHub issues #171, #180 and #193. */
static void t_issue_creds(void) {
    int me, other, thread;
    uint64_t head = kf_ualloc(8), len = kf_ualloc(8);

    /* #180: a name for what a descriptor holds needs CAP_DAC_READ_SEARCH. */
    me = fresh(75);
    ks_ps(me)->cred.uid = ks_ps(me)->cred.euid = ks_ps(me)->cred.fsuid = 1000u;
    expect(SYS5(265 /* linkat */, 0, ustr(""), (uint64_t)-100, ustr("/linked"), 0x1000u /* AT_EMPTY_PATH */) ==
               -VIBEOS_ENOENT,
           "linkat AT_EMPTY_PATH is refused to an unprivileged caller, ENOENT as Linux");

    /* #193: get_robust_list asks the groups too. */
    other = kf_spawn(76, 76);
    ks_ps(other)->cred = ks_ps(me)->cred;
    ks_ps(other)->cred.gid = ks_ps(other)->cred.egid = ks_ps(other)->cred.sgid = 2000u;
    expect(SYS3(274 /* get_robust_list */, 76, head, len) == -VIBEOS_EPERM,
           "get_robust_list of a process of the same user and another group is EPERM");

    /* #171: a leader that has ended does not make its process anybody's. */
    other = kf_spawn(78, 78);
    thread = kf_spawn(79, 78);
    ks_id(thread)->tgid = 78u;
    ks_ps(other)->cred.uid = ks_ps(other)->cred.euid = ks_ps(other)->cred.suid = 2000u;
    ks_set_ps(thread, ks_ps(other));
    ks_set_ps(other, 0);
    (void)ks_set_state(other, VIBEOS_TASK_ZOMBIE, "test");
    expect(SYS2(62 /* kill */, 78, 9) == -VIBEOS_EPERM,
           "kill of another user's process whose leader has ended is EPERM");
}

/* execve and the set-id bits (M-262), as far as the loader: who the program
 * would run as, and that it is the file that was looked at. */
static void exec_swap(void) {
    vibeos_fsmount_t *m = 0;
    const char *tail = 0;

    /* Not a system call: this runs inside one. */
    expect(vibeos_fs_resolve("/tmp/x", &m, &tail) == 0 && m && vibeos_fs_rename(m, "/x/su", "/x/was", 0) == 0 &&
               vibeos_fs_rename(m, "/x/evil", "/x/su", 0) == 0,
           "the user's program takes the other's name");
}

extern char kf_exec_argv0[16];
extern void (*kf_exec_loading)(void);
extern int kf_exec_lanes_busy(void);

/* Another program started while one is being loaded (M-268). */
static uint64_t g_beside_argv;
static void exec_beside(void) {
    extern char kf_exec_image[16];

    expect(SYS3(59, ustr("/tmp/x/evil"), g_beside_argv, 0) == -VIBEOS_ENOMEM && kf_exec_image[8] == 'e' &&
               strcmp(kf_exec_argv0, "two") == 0, "a program loads while another is being loaded");
}

static void t_exec_setid(void) {
    extern vibeos_cred_t kf_exec_cred;
    extern char kf_exec_image[16];
    extern void (*kf_exec_between)(void);
    vibeos_cred_t *c = &kf_exec_cred;
    vibeos_fsmount_t *m = 0;
    const char *tail = 0;
    uint8_t elf[128];
    uint64_t u = kf_ualloc(sizeof(elf));
    int root = ks_current();
    long fd;
    int i;

    memset(elf, 0, sizeof(elf));
    memcpy(elf, "\x7f" "ELF\2\1\1", 7);
    elf[16] = 2; elf[18] = 62; elf[20] = 1; elf[26] = 0x40; elf[32] = 64; elf[52] = 64; elf[54] = 56; elf[56] = 1;
    elf[64] = 1; elf[68] = 5; elf[82] = 0x40; elf[90] = 0x40; elf[96] = 120; elf[104] = 120; elf[113] = 0x10;
    (void)SYS2(83, ustr("/tmp/x"), 0777);
    (void)SYS2(90, ustr("/tmp/x"), 0777);
    for (i = 0; i < 2; i++) {
        const char *name = i ? "/tmp/x/evil" : "/tmp/x/su";

        elf[8] = i ? 'e' : 's';   /* e_ident's padding: which of the two it is */
        memcpy(kf_uptr(u), elf, sizeof(elf));
        fd = tmp_open(name, 0x241, 0755);
        expect(fd >= 0 && SYS3(1, (uint64_t)fd, u, sizeof(elf)) == (long)sizeof(elf), "a program written");
        (void)SYS1(3, (uint64_t)fd);
    }
    expect(SYS3(92, ustr("/tmp/x/su"), 7, 8) == 0 && SYS2(90, ustr("/tmp/x/su"), 06755) == 0 &&
               SYS3(92, ustr("/tmp/x/evil"), 1000, 1000) == 0 && SYS2(90, ustr("/tmp/x/evil"), 0755) == 0,
           "one is somebody's, with both bits, and one the user's");
    (void)become_child();
    expect(SYS3(119, 1000, 1000, 1000) == 0 && SYS3(117, 1000, 1000, 1000) == 0, "a user");
    expect(SYS3(59, ustr("/tmp/x/evil"), 0, 0) == -VIBEOS_ENOMEM && c->euid == 1000 && c->egid == 1000,
           "a program without the bits reaches the loader as its caller");
    expect(SYS3(59, ustr("/tmp/x/su"), 0, 0) == -VIBEOS_ENOMEM && c->uid == 1000 && c->euid == 7 && c->suid == 7 &&
               c->fsuid == 7 && c->gid == 1000 && c->egid == 8 && c->sgid == 8 && c->fsgid == 8,
           "one with them as its owner and group, the real ids kept");
    expect(SYS0(107) == 1000 && SYS0(108) == 1000, "and an exec that fails changes nobody");
    if (vibeos_fs_resolve("/tmp/x/su", &m, &tail) == 0 && m) {
        uint32_t was = vibeos_fs_flags(m);

        vibeos_fs_set_flags(m, was | VIBEOS_MNT_NOSUID);
        expect(SYS3(59, ustr("/tmp/x/su"), 0, 0) == -VIBEOS_ENOMEM && c->euid == 1000 && c->egid == 1000,
               "on a nosuid mount the bits mean nothing");
        vibeos_fs_set_flags(m, was);
    }
    tmp_put("/tmp/x/script", "#!/tmp/x/evil\n");
    expect(SYS2(90, ustr("/tmp/x/script"), 06755) == 0 && SYS3(59, ustr("/tmp/x/script"), 0, 0) == -VIBEOS_ENOMEM &&
               kf_exec_image[8] == 'e' && c->euid == 1000, "a script's own bits are nobody's");
    tmp_put("/tmp/x/script2", "#!/tmp/x/su\n");
    expect(SYS2(90, ustr("/tmp/x/script2"), 0755) == 0 && SYS3(59, ustr("/tmp/x/script2"), 0, 0) == -VIBEOS_ENOMEM &&
               kf_exec_image[8] == 's' && c->euid == 7, "its interpreter's are honoured, as on Linux");
    expect(SYS2(157, 39, 0) == 0 && SYS2(157, 38, 0) == -VIBEOS_EINVAL && SYS3(157, 38, 1, 1) == -VIBEOS_EINVAL,
           "no_new_privs starts unset, and is asked for with 1 and zeros");
    (void)become_child();
    expect(SYS2(157, 38, 1) == 0 && SYS2(157, 39, 0) == 1 && SYS3(59, ustr("/tmp/x/su"), 0, 0) == -VIBEOS_ENOMEM &&
               c->euid == 1000 && c->egid == 1000 && c->no_new_privs == 1, "with it set the bits mean nothing");
    (void)become_child();
    expect(SYS2(157, 39, 0) == 1, "and a child has it");
    {
        /* PR_SET_PDEATHSIG; the signal itself is the machine's (SIGNAL.ELF). */
        const uint64_t at = kf_ualloc(4);
        int32_t *sig = (int32_t *)kf_uptr(at);

        *sig = -1;
        expect(SYS2(157, 2, at) == 0 && *sig == 0 && SYS2(157, 1, 65) == -VIBEOS_EINVAL &&
               SYS2(157, 1, 15) == 0 && SYS2(157, 2, at) == 0 && *sig == 15 && SYS2(157, 2, 0) == -VIBEOS_EFAULT,
               "PR_SET_PDEATHSIG is kept and told");
        expect(SYS1(105, 1000) == 0 && SYS2(157, 2, at) == 0 && *sig == 15, "ids that stay the same leave it");
        (void)become_child();
        expect(SYS2(157, 2, at) == 0 && *sig == 0, "a child starts without one");
        ks_ps(ks_current())->cred.euid = 0;
        expect(SYS2(157, 1, 15) == 0 && SYS1(105, 1000) == 0 && SYS2(157, 2, at) == 0 && *sig == 0,
               "and a change of ids takes it away");
    }
    {
        uint64_t av = kf_ualloc(32);
        uint64_t *p = (uint64_t *)kf_uptr(av);

        p[0] = ustr("one"); p[1] = 0; p[2] = ustr("two"); p[3] = 0;
        g_beside_argv = av + 16u;
        kf_exec_loading = exec_beside;
        expect(SYS3(59, ustr("/tmp/x/su"), av, 0) == -VIBEOS_ENOMEM && kf_exec_loading == 0 &&
                   kf_exec_image[8] == 's' && strcmp(kf_exec_argv0, "one") == 0,
               "and the first still has its own bytes and arguments (M-268)");
        expect(SYS3(59, ustr("/tmp/x"), 0, 0) < 0 && SYS3(59, ustr("/tmp/x/su"), 1, 0) == -VIBEOS_EFAULT &&
                   kf_exec_lanes_busy() == 0, "every exec gave its lane back");
    }

    /* The user's own file given the name between the look and the read. */
    kf_set_current(root);
    (void)become_child();
    expect(SYS3(119, 1000, 1000, 1000) == 0 && SYS3(117, 1000, 1000, 1000) == 0, "a user again");
    /* Another first, so that the one swapped is read and not staged still. */
    expect(SYS3(59, ustr("/tmp/x/evil"), 0, 0) == -VIBEOS_ENOMEM && kf_exec_image[8] == 'e', "the user's own runs");
    kf_exec_between = exec_swap;
    expect(SYS3(59, ustr("/tmp/x/su"), 0, 0) == -VIBEOS_ENOMEM && (kf_exec_image[8] == 's' || c->euid == 1000),
           "the file run is the file whose owner was taken");
    expect(kf_exec_between == 0 && SYS3(59, ustr("/tmp/x/su"), 0, 0) == -VIBEOS_ENOMEM && kf_exec_image[8] == 'e' &&
               c->euid == 1000, "and the next exec of the name is of the file it names now");
}

static void t_credentials(void) {
    uint64_t ids = kf_ualloc(16), list = kf_ualloc(16), buf = kf_ualloc(8);
    uint32_t *idp, *lp;
    linux_stat_t st;
    int root, user;
    long fd;

    root = fresh(211);
    ids = kf_ualloc(16);
    list = kf_ualloc(16);
    buf = kf_ualloc(8);
    idp = (uint32_t *)kf_uptr(ids);
    lp = (uint32_t *)kf_uptr(list);

    /* What root leaves for somebody else to meet. */
    (void)SYS2(83, ustr("/tmp/c"), 0755);
    (void)SYS2(83, ustr("/tmp/c/priv"), 0700);
    (void)SYS2(83, ustr("/tmp/c/open"), 0777);
    (void)SYS2(90, ustr("/tmp/c/open"), 0777);
    (void)SYS1(3, (uint64_t)tmp_open("/tmp/c/rootfile", 0x41, 0600));
    (void)SYS2(90, ustr("/tmp/c/rootfile"), 0600);
    fd = tmp_open("/tmp/c/pub", 0x41, 0644);
    memcpy(kf_uptr(buf), "data", 4);
    (void)SYS3(1, (uint64_t)fd, buf, 4);
    (void)SYS1(3, (uint64_t)fd);
    (void)SYS2(90, ustr("/tmp/c/pub"), 0644);
    (void)SYS1(3, (uint64_t)tmp_open("/tmp/c/priv/x", 0x41, 0644));
    (void)SYS1(3, (uint64_t)tmp_open("/tmp/rootsticky", 0x41, 0644));
    (void)SYS2(90, ustr("/tmp/rootsticky"), 0666);

    expect(SYS0(102) == 0 && SYS0(107) == 0 && SYS0(104) == 0 && SYS0(108) == 0, "a process starts as root");
    lp[0] = 100;
    lp[1] = 200;
    expect(SYS2(116, 2, list) == 0 && SYS2(115, 0, 0) == 2 && SYS2(115, 1, list) == -VIBEOS_EINVAL,
           "setgroups by root; getgroups(0) counts them, and a list too short is EINVAL");
    lp[0] = lp[1] = 0;
    expect(SYS2(115, 2, list) == 2 && lp[0] == 100 && lp[1] == 200, "getgroups reads them back");
    expect(SYS1(122, KEEP) == 0 && SYS1(122, KEEP) == 0 && SYS1(123, KEEP) == 0 && SYS1(123, KEEP) == 0,
           "setfsuid(-1) and setfsgid(-1) ask, even root's: -1 is never an id (L2 step 7, setfsuid02)");

    /* For good: root's setgid and setuid set every id, and there is no way back. */
    user = become_child();
    expect(SYS1(106, 100) == 0 && SYS1(105, 1000) == 0 && SYS0(102) == 1000 && SYS0(107) == 1000 &&
           SYS0(104) == 100 && SYS0(108) == 100, "root becomes user 1000, group 100");
    expect(SYS3(118, ids, ids + 4u, ids + 8u) == 0 && idp[0] == 1000 && idp[1] == 1000 && idp[2] == 1000 &&
           SYS3(120, ids, ids + 4u, ids + 8u) == 0 && idp[0] == 100 && idp[2] == 100,
           "getresuid and getresgid: real, effective and saved all changed");
    expect(SYS1(105, 0) == -VIBEOS_EPERM && SYS2(113, KEEP, 0) == -VIBEOS_EPERM &&
           SYS3(117, 0, KEEP, KEEP) == -VIBEOS_EPERM && SYS1(106, 0) == -VIBEOS_EPERM &&
           SYS2(116, 0, 0) == -VIBEOS_EPERM && SYS0(107) == 1000,
           "and cannot become root again by any of the calls");
    expect(SYS1(122, 0) == 1000 && SYS1(122, KEEP) == 1000 && SYS1(123, 200) == 100 && SYS1(123, KEEP) == 100,
           "setfsuid and setfsgid answer the old id and refuse one the process does not hold");

    /* Reading and writing, by the file's bits. */
    expect(tmp_open("/tmp/c/rootfile", 0, 0) == -VIBEOS_EACCES && (fd = tmp_open("/tmp/c/pub", 0, 0)) >= 0 &&
           tmp_open("/tmp/c/pub", 1, 0) == -VIBEOS_EACCES, "a file is opened as its bits allow this user");
    expect(tmp_open("/tmp/c/pub", 0x200 /* O_TRUNC, read-only */, 0) == -VIBEOS_EACCES && tmp_size("/tmp/c/pub") == 4,
           "an open that is refused has not truncated the file");
    expect(SYS2(76, ustr("/tmp/c/pub"), 0) == -VIBEOS_EACCES && tmp_size("/tmp/c/pub") == 4,
           "nor does truncate cut a file the user may not write");
    expect(tmp_open("/tmp/c/priv/x", 0, 0) == -VIBEOS_EACCES && tmp_stat("/tmp/c/priv/x", 1, &st) == -VIBEOS_EACCES &&
           SYS1(80, ustr("/tmp/c/priv")) == -VIBEOS_EACCES,
           "a directory the user may not search hides what is in it, and is not one to work in");
    expect(tmp_open("/tmp/c/priv/../pub", 0, 0) == -VIBEOS_EACCES && tmp_open("/tmp/c/priv/./x", 0, 0) == -VIBEOS_EACCES,
           "nor is it a way through: priv/.. and priv/. are lookups in priv (M-231)");

    /* Names: the directory's permission. */
    expect(tmp_open("/tmp/c/new", 0x41, 0644) == -VIBEOS_EACCES && SYS2(83, ustr("/tmp/c/d"), 0755) == -VIBEOS_EACCES &&
           SYS1(87, ustr("/tmp/c/pub")) == -VIBEOS_EACCES &&
           SYS2(82, ustr("/tmp/c/pub"), ustr("/tmp/c/open/pub")) == -VIBEOS_EACCES &&
           SYS2(88, ustr("x"), ustr("/tmp/c/l")) == -VIBEOS_EACCES &&
           SYS2(86, ustr("/tmp/c/pub"), ustr("/tmp/c/hard")) == -VIBEOS_EACCES,
           "a name is not made, taken away or moved in a directory the user may not write");
    fd = tmp_open("/tmp/c/open/mine", 0x42, 0640);
    expect(fd >= 0 && tmp_stat("/tmp/c/open/mine", 1, &st) == 0 && st.st_uid == 1000 && st.st_gid == 100 &&
           SYS2(83, ustr("/tmp/c/open/d"), 0755) == 0 && tmp_stat("/tmp/c/open/d", 1, &st) == 0 && st.st_uid == 1000,
           "what the user makes where it may is the user's");
    expect(SYS1(87, ustr("/tmp/rootsticky")) == -VIBEOS_EPERM &&
           SYS2(82, ustr("/tmp/rootsticky"), ustr("/tmp/stolen")) == -VIBEOS_EPERM &&
           SYS1(3, (uint64_t)tmp_open("/tmp/mine", 0x41, 0644)) == 0 && SYS1(87, ustr("/tmp/mine")) == 0,
           "in a sticky directory a name goes only for the file's owner");

    /* Attributes: the owner's. */
    expect(SYS2(90, ustr("/tmp/c/pub"), 0666) == -VIBEOS_EPERM && mode_of("/tmp/c/pub") == 0644u &&
           SYS2(90, ustr("/tmp/c/open/mine"), 0600) == 0 && mode_of("/tmp/c/open/mine") == 0600u,
           "chmod is the owner's");
    expect(SYS3(92, ustr("/tmp/c/open/mine"), 0, KEEP) == -VIBEOS_EPERM &&
           SYS3(92, ustr("/tmp/c/open/mine"), KEEP, 300) == -VIBEOS_EPERM &&
           SYS3(92, ustr("/tmp/c/open/mine"), KEEP, 200) == 0 &&
           tmp_stat("/tmp/c/open/mine", 1, &st) == 0 && st.st_gid == 200 && st.st_uid == 1000,
           "chown: a file is not given away, and its group only to one of the owner's own");
    ((int64_t *)kf_uptr(ids))[0] = 5;
    ((int64_t *)kf_uptr(ids))[1] = 0;
    expect(sys(280, (uint64_t)(uint32_t)-100, ustr("/tmp/c/pub"), 0, 0, 0, 0, 0) == -VIBEOS_EACCES &&
           sys(280, (uint64_t)(uint32_t)-100, ustr("/tmp/rootsticky"), 0, 0, 0, 0, 0) == 0 &&
           SYS2(132 /* utime */, ustr("/tmp/rootsticky"), ids) == -VIBEOS_EPERM,
           "a file's times: 'now' for whoever may write it, a chosen time for its owner alone");

    /* One class decides: the owner's bits for the owner, even where everybody
     * else would be let in. */
    expect(SYS2(90, ustr("/tmp/c/open/mine"), 0066) == 0 && tmp_open("/tmp/c/open/mine", 0, 0) == -VIBEOS_EACCES &&
           SYS2(90, ustr("/tmp/c/open/mine"), 0600) == 0 && SYS1(3, (uint64_t)tmp_open("/tmp/c/open/mine", 2, 0)) == 0,
           "an owner denied by the owner's bits is denied, whatever the others' say");

    /* access() answers for the real user. */
    expect(SYS2(21, ustr("/tmp/c/rootfile"), 4) == -VIBEOS_EACCES && SYS2(21, ustr("/tmp/c/pub"), 4) == 0 &&
           SYS2(21, ustr("/tmp/c/pub"), 2) == -VIBEOS_EACCES && SYS2(21, ustr("/tmp/c/pub"), 0) == 0,
           "access reports what this user may do");

    /* Signals: the superuser's process is not this user's to signal. */
    expect(SYS2(62, 211, 15) == -VIBEOS_EPERM, "a user may not signal root's process");
    kf_set_current(root);
    expect(SYS2(62, (uint64_t)ks_id(user)->pid, 0) == 0, "root may signal anybody");

    /* An ELF's own interpreter is asked what the program is (H-044): a
     * program anybody may run, naming as its interpreter a file only root may
     * run, does not run for a user. The loader reads the interpreter with the
     * kernel's authority, so before the fix this went on to load it. */
    {
        uint8_t elf[200];
        uint64_t uelf = kf_ualloc(sizeof(elf));
        long fd_e;

        memset(elf, 0, sizeof(elf));
        elf[0] = 0x7f; elf[1] = 'E'; elf[2] = 'L'; elf[3] = 'F';
        elf[4] = 2; elf[5] = 1; elf[6] = 1;
        elf[16] = 3;                      /* ET_DYN */
        elf[18] = 0x3E;                   /* x86-64 */
        elf[20] = 1;
        elf[24] = 0x10;                   /* entry 0x10, inside the one segment */
        elf[32] = 64;                     /* phoff */
        elf[52] = 64;                     /* ehsize */
        elf[54] = 56;                     /* phentsize */
        elf[56] = 2;                      /* phnum */
        /* PT_INTERP, at 176, "/tmp/c/ld" */
        elf[64] = 3; elf[68] = 4;
        elf[72] = 176; elf[80] = 176; elf[88] = 176;
        elf[96] = 10; elf[104] = 10; elf[112] = 1;
        /* PT_LOAD of the whole file */
        elf[120] = 1; elf[124] = 5;
        elf[152] = 200; elf[160] = 200; elf[169] = 0x10;
        memcpy(elf + 176, "/tmp/c/ld", 10);
        memcpy(kf_uptr(uelf), elf, sizeof(elf));
        kf_set_current(root);
        fd_e = tmp_open("/tmp/c/dyn", 0x241, 0755);
        expect(fd_e >= 0 && SYS3(1, (uint64_t)fd_e, uelf, sizeof(elf)) == (long)sizeof(elf), "a dynamic program written");
        (void)SYS1(3, (uint64_t)fd_e);
        (void)SYS2(90, ustr("/tmp/c/dyn"), 0755);
        tmp_put("/tmp/c/ld", "root's own loader");
        (void)SYS2(90, ustr("/tmp/c/ld"), 0700);
        user = become_child();
        expect(SYS3(117, 1000, 1000, 1000) == 0 && SYS3(59, ustr("/tmp/c/dyn"), 0, 0) == -VIBEOS_EACCES,
               "a program whose interpreter the user may not run is EACCES");
        /* security.* is changed by the superuser only (M-155), as Linux's
         * cap_inode_setxattr has it with no module; the question comes
         * before the filesystem, which keeps it for root. */
        expect(sys(188, ustr("/tmp/c/dyn"), ustr("security.selinux"), uelf, 4, 0, 0, 0) == -VIBEOS_EPERM,
               "a user may not set a security.* attribute");
        kf_set_current(root);
        expect(sys(188, ustr("/tmp/c/dyn"), ustr("security.selinux"), uelf, 4, 0, 0, 0) != -VIBEOS_EPERM,
               "the superuser is asked nothing more");

        /* The same name must not have two answers (M-163). A relative
         * PT_INTERP was checked from the caller's working directory - where
         * an executable decoy stood - and then read by the loader from "/".
         * The check now hands the loader the file it asked about: the
         * decoy's own path, which the loader reads and re-checks there. */
        {
            extern char kf_exec_interp_path[256];
            extern int kf_exec_interp_set;

            elf[96] = 3; elf[104] = 3;    /* PT_INTERP's sizes: "ld" */
            memcpy(elf + 176, "ld", 3);
            memcpy(kf_uptr(uelf), elf, sizeof(elf));
            kf_set_current(root);
            (void)SYS2(83, ustr("/tmp/d"), 0755);
            fd_e = tmp_open("/tmp/d/dyn", 0x241, 0755);
            expect(fd_e >= 0 && SYS3(1, (uint64_t)fd_e, uelf, sizeof(elf)) == (long)sizeof(elf),
                   "a program with a relative interpreter written");
            (void)SYS1(3, (uint64_t)fd_e);
            (void)SYS2(90, ustr("/tmp/d/dyn"), 0755);
            tmp_put("/tmp/d/ld", "a decoy anybody may run");
            (void)SYS2(90, ustr("/tmp/d/ld"), 0755);
            user = become_child();
            kf_exec_interp_set = 0;
            expect(SYS3(117, 1000, 1000, 1000) == 0 && SYS1(80, ustr("/tmp/d")) == 0, "a user in /tmp/d");
            (void)SYS3(59, ustr("/tmp/d/dyn"), 0, 0);
            expect(kf_exec_interp_set && strcmp(kf_exec_interp_path, "/tmp/d/ld") == 0,
                   "a relative interpreter is handed to the loader as the file the check found");
            kf_set_current(root);
        }
    }

    kf_set_current(root);
    t_exec_setid();
    kf_set_current(root);

    /* Borrowed privileges: real 1000, effective root, and the way back kept. */
    user = become_child();
    expect(SYS3(117, 1000, 1000, 0) == 0 && SYS0(102) == 1000 && SYS0(107) == 1000 &&
           tmp_open("/tmp/c/rootfile", 0, 0) == -VIBEOS_EACCES, "setresuid(1000, 1000, 0): a user, with root saved");
    expect(SYS3(117, KEEP, 0, KEEP) == 0 && SYS0(107) == 0 && tmp_open("/tmp/c/rootfile", 0, 0) >= 0,
           "the saved id is the way back: effective root opens the file");
    expect(SYS2(21, ustr("/tmp/c/rootfile"), 4) == -VIBEOS_EACCES &&
           sys(439, (uint64_t)(uint32_t)-100, ustr("/tmp/c/rootfile"), 4, 0x200 /* AT_EACCESS */, 0, 0, 0) == 0,
           "access still answers for the real user, and AT_EACCESS for the effective one");

    /* setreuid's rule for the saved id. */
    kf_set_current(root);
    user = become_child();
    expect(SYS2(113, 1000, 2000) == 0 && SYS3(118, ids, ids + 4u, ids + 8u) == 0 && idp[0] == 1000 &&
           idp[1] == 2000 && idp[2] == 2000, "setreuid(1000, 2000) by root: the saved id follows the effective one");
    expect(SYS2(113, KEEP, 1000) == 0 && SYS3(118, ids, ids + 4u, ids + 8u) == 0 && idp[1] == 1000 && idp[2] == 2000 &&
           SYS2(113, KEEP, 2000) == 0 && SYS0(107) == 2000 && SYS2(113, KEEP, 3000) == -VIBEOS_EPERM,
           "an effective id set to the real one keeps the saved one, which is the way back");
    kf_set_current(root);
    expect(kf_lock_imbalance() == 0, "the credential calls released every lock they took");
}

/* bash's `<(command)` is a path to one end of a pipe. */
static void t_open_own_pipe(void) {
    uint64_t pair, buf;
    int32_t *fds;
    char name[48];
    long a, b;

    fresh(162);
    pair = kf_ualloc(8);
    buf = kf_ualloc(8);
    fds = (int32_t *)kf_uptr(pair);
    expect(SYS1(22, pair) == 0, "a pipe for /dev/fd");
    snprintf(name, sizeof(name), "/dev/fd/%d", fds[0]);
    a = SYS2(2, ustr(name), 0);
    snprintf(name, sizeof(name), "/proc/self/fd/%d", fds[1]);
    b = SYS2(2, ustr(name), 1);
    expect(a >= 3 && b >= 3, "either end of a pipe opens through its descriptor's path");
    if (a >= 3 && b >= 3) {
        memcpy(kf_uptr(buf), "hi", 2);
        expect(SYS3(1, (uint64_t)b, buf, 2) == 2, "written through the opened end");
        memset(kf_uptr(buf), 0, 2);
        expect(SYS3(0, (uint64_t)a, buf, 2) == 2 && memcmp(kf_uptr(buf), "hi", 2) == 0,
               "and read through the other");
    }
    snprintf(name, sizeof(name), "/dev/fd/%d", fds[0]);
    expect(SYS2(2, ustr(name), 1) == -VIBEOS_EACCES, "the read end does not open for writing");
    expect(SYS2(2, ustr("/dev/fd/999"), 0) < 0, "a descriptor nobody has does not open");
}

static void (*const g_handler_groups[])(void) = {
    t_identity,
    t_arch_prctl_gs,
    t_pipe_round_trip,
    t_dup2_redirects_stdout,
    t_write_console,
    t_pointer_engine,
    t_sigprocmask_numbering,
    t_sigaction_round_trip,
    t_sigreturn_forged,
    t_kill_permission,
    t_kill_threads,
    t_mremap_lock_rollback,
    t_flock_range_overflow,
    t_open_creat_race,
    t_registry_answers,
    t_uname_and_clock,
    t_wall_clock,
    t_exit_and_wait,
    t_fork_publishes_a_child,
    t_dup_shares_offset,
    t_many_descriptors,
    t_pipe_is_a_fifo,
    t_cloexec,
    t_fork_shares_offsets,
    t_working_directory,
    t_path_errors,
    t_at_calls,
    t_fork_inherits_cwd,
    t_open_flags,
    t_positional,
    t_truncate_and_sync,
    t_kernel_copies,
    t_root_filesystem_writes,
    t_rename,
    t_mount_options,
    t_umount_busy,
    t_mount_syscalls,
    t_same_name,
    t_job_stop,
    t_tty_jobs,
    t_term_instances,
    t_pty,
    t_rmdir_and_links,
    t_made_owned,
    t_metadata,
    t_mknod_and_openat2,
    t_record_locks,
    t_description_locks,
    t_directories,
    t_proc_listing,
    t_listing_removes,
    t_xattr_and_unshare,
    t_terminal_modes,
    t_descriptor_requests_and_poll,
    t_mmap_placement,
    t_mmap_files,
    t_mmap_shared,
    t_promised_memory, t_memory_calls,
    t_madvise_populate,
    t_untouched_bss,
    t_description_node,
    t_mlockall_future,
    t_credentials,
    t_ioctl_judged,
    t_issue_creds,
    t_yield_alone,
    t_robust_list_recycled,
    t_link_stale_name,
    t_o_path,
    t_scm_rights_cycle,
    t_scm_rights_dropped,
    t_mq_rlimit,
    t_unix_connect_search,
    t_devnews,
    t_dirfd_replaced,
    t_cwd_replaced,
    t_dir_swapped,
    t_release_swapped,
    t_path_copied,
    t_parent_gone,
    t_clone_during_exit_group,
    t_nproc_concurrent,
    t_mq_len_unsigned,
    t_fork_snapshot_and_groups,
    t_procfs,
    t_open_own_pipe,
    t_sa_restart,
    t_signals_l2,
    t_timers,
    t_limits,
    t_processes,
    t_procdev,
    t_evdev,
    t_drm,
    t_drm_prime,
    t_sysfs,
    t_event_loops,
    t_event_fds,
    t_epoll,
    t_inotify,
    t_sock_halfclose,
    t_sock_icmp,
    t_sock_bsd,
    t_sockopt_linux,
    t_loopback,
    t_wait_for_change,
    t_unix,
    t_pool_shares,
    t_rename_too_deep,
    t_inotify_ltp,
    t_futex_shared,
    t_pageinfo_kernel,
    t_futex_l6,
    t_futex_share,
    t_sched_l6,
    t_ipc_msg,
    t_proc_maps_batches,
    t_ipc_sem,
    t_sem_undo_share,
    t_user_pool_shares,
    t_ipc_shm,
    t_mqueue,
    t_splice,
    t_clone_l6,
    t_clone3_checks,
    t_sleep,
    t_ltp_l1,
};

/* Every group of the Linux personality's host tests, in order, on the fake
 * kernel (tests/kernel/ksvc_fake.c): each t_* function runs one family of
 * handlers through the syscall table, as a program would reach them, and
 * records its failures in g_fail. The order matters only where a group leaves
 * state a later one reads - a file in /tmp, a credential - and each such
 * dependency is said in the group that has it. 0 when every group passed. */
int test_linux_handlers(void) {
    size_t i;

    g_fail = 0;
    for (i = 0; i < sizeof(g_handler_groups) / sizeof(g_handler_groups[0]); i++) {
        g_handler_groups[i]();
    }
    /* Over every handler the suite ran, not only mincore's. */
    expect(kf_uaccess_under_mm() == 0, "no handler copied to or from user memory under its mm lock");
    return g_fail ? -1 : 0;
}

/* ---- gaps ----------------------------------------------------------------------------- */

static uint32_t g_gap_nr[64];
static uint32_t g_gaps;

/* `linux_ok` is what Linux does, evaluated against this kernel. False is the gap
 * the registry describes, still open, which is expected. True is a gap closed:
 * the registry line should now say DONE, and this expectation should go. */
static void gap(uint32_t nr, int linux_ok, const char *what) {
    if (g_gaps < sizeof(g_gap_nr) / sizeof(g_gap_nr[0])) {
        g_gap_nr[g_gaps++] = nr;
    }
    if (linux_ok) {
        printf("FAIL:linux_gap %u closed - %s: mark the registry line DONE and "
               "remove this gap\n", nr, what);
        g_fail = 1;
    }
}

/* A row that is partial by decision (phase R): assert the decision itself. */
static void decided(uint32_t nr, int holds, const char *what) {
    if (g_gaps < sizeof(g_gap_nr) / sizeof(g_gap_nr[0])) {
        g_gap_nr[g_gaps++] = nr;
    }
    expect(holds, what);
}

static int gap_covered(uint32_t nr) {
    uint32_t i;
    for (i = 0; i < g_gaps; i++) {
        if (g_gap_nr[i] == nr) {
            return 1;
        }
    }
    return 0;
}

int test_linux_gaps(void) {
    uint32_t i;
    long r;
    kf_outcome_t how;

    g_fail = 0;
    g_gaps = 0;

    /* mknod (133) and mknodat (259), L1: a FIFO has a name. */
    fresh(77);
    gap(133, SYS3(133, ustr("/tmp/fifo"), 0010644, 0) == 0, "mknod makes a FIFO");
    gap(259, SYS4(259, (uint64_t)(uint32_t)-100, ustr("/tmp/fifo2"), 0010644, 0) == 0, "mknodat makes a FIFO");

    /* renameat2 (316), L1: RENAME_EXCHANGE swaps two names. */
    fresh(78);
    {
        long a = SYS3(2, ustr("/tmp/x1"), 0x41, 0644), b = SYS3(2, ustr("/tmp/x2"), 0x41, 0644);
        gap(316, a >= 0 && b >= 0 &&
                 sys(316, (uint64_t)(uint32_t)-100, ustr("/tmp/x1"), (uint64_t)(uint32_t)-100,
                     ustr("/tmp/x2"), 2 /* RENAME_EXCHANGE */, 0, 0) == 0,
            "renameat2(RENAME_EXCHANGE) swaps two names");
    }

    /* openat2 (437), L1: RESOLVE_BENEATH opens a path that stays beneath. */
    fresh(79);
    {
        uint64_t open_how = kf_ualloc(24);
        long made = SYS3(2, ustr("/tmp/b"), 0x41, 0644);
        memset(kf_uptr(open_how), 0, 24);
        ((uint64_t *)kf_uptr(open_how))[2] = 8;   /* RESOLVE_BENEATH */
        gap(437, made >= 0 && SYS4(437, (uint64_t)(uint32_t)-100, ustr("tmp/b"), open_how, 24) >= 0,
            "openat2 with RESOLVE_BENEATH");
    }

    /* close_range (436), L6: CLOSE_RANGE_UNSHARE gives a thread its own table. */
    {
        int me = fresh(76);
        ks_ps(me)->files_users = 2u;   /* another thread shares the table */
        gap(436, SYS3(436, 3, ~0ull, 2 /* CLOSE_RANGE_UNSHARE */) == 0,
            "close_range with CLOSE_RANGE_UNSHARE in a process with threads");
    }

    /* mremap (25), L3: a shared mapping grows. */
    fresh(62);
    {
        long at = sys(9, 0, 4096, 3, 0x21 /* SHARED|ANONYMOUS */, (uint64_t)-1, 0, 0);
        r = sys(25, (uint64_t)at, 4096, 8192, 1 /* MAYMOVE */, 0, 0, 0);
        gap(25, at > 0 && r > 0, "mremap growing a shared mapping");
    }

    /* madvise (28): MADV_DONTNEED on a private page of a file shows the
     * file's bytes again (#74) - a gap until then, an expectation since. */
    fresh(63);
    {
        long fd = SYS3(2, ustr("/tmp/dn"), 0x42, 0644);
        uint64_t b = kf_ualloc(8);
        uint8_t c = 0;
        long at;
        memcpy(kf_uptr(b), "file", 4);
        (void)SYS3(1, (uint64_t)fd, b, 4);
        at = sys(9, 0, 4096, 3, 2 /* PRIVATE */, (uint64_t)fd, 0, 0);
        c = 'X';
        (void)kf_poke((uint64_t)at, &c, 1);
        (void)SYS3(28, (uint64_t)at, 4096, 4);
        (void)kf_peek((uint64_t)at, &c, 1);
        expect(at > 0 && c == 'f', "MADV_DONTNEED on a private page of a file brings the file back (#74)");
        c = 'X';
        (void)kf_poke((uint64_t)at, &c, 1);
        expect(SYS2(11, (uint64_t)at, 4096) == 0 && sys(9, 0, 4096, 3, 2, (uint64_t)fd, 0, 0) > 0,
               "and a fresh mapping of it after an munmap is the file's too");
        {
            /* M-324: the table lets a file go when the last region naming it
             * is unmapped, not when it next fills. */
            const vibeos_mm_t *mm = ks_ps(ks_current())->mm;
            uint32_t k, held = 0;
            long again = sys(9, 0, 4096, 3, 2, (uint64_t)fd, 0, 0);

            (void)SYS2(11, (uint64_t)at, 4096);
            for (k = 0; k < VIBEOS_MM_MAPPED_FILES; k++) {
                held += mm->mapped[k] != 0;
            }
            expect(again > 0 && held == 1u, "two mappings of one file hold one slot");
            (void)SYS2(11, 0, 0x7fffffff000ull);
            for (held = 0, k = 0; k < VIBEOS_MM_MAPPED_FILES; k++) {
                held += mm->mapped[k] != 0;
            }
            expect(held == 0u, "and once nothing maps it, munmap lets the file go (M-324)");
        }
    }

    /* memfd_create (319), L3: seals. */
    fresh(65);
    {
        long fd = SYS2(319, ustr("s"), 2 /* MFD_ALLOW_SEALING */);
        gap(319, fd >= 0 && SYS3(72, (uint64_t)fd, 1033 /* F_ADD_SEALS */, 8) == 0, "sealing a memfd");
    }

    /* mmap (9), L3: a shared mapping of a file on a filesystem that keeps its
     * files somewhere other than in pages - here the fake's root, in the kernel
     * FAT. */
    fresh(61);
    {
        long fd;
        kf_fs_add("/shared", "on the root", 11, 0);
        fd = SYS2(2, ustr("/shared"), 2);
        r = sys(9, 0, 4096, 1, 1 /* MAP_SHARED */, (uint64_t)fd, 0, 0);
        gap(9, fd >= 0 && r > 0, "a shared mapping, by who may write it, of a file that is not kept in pages");
    }

    /* mount (165) and umount2 (166), hierarchy F2 step 6: no remount, and no
     * lazy detach - both refused rather than pretended. */
    fresh(73);
    (void)SYS2(83, ustr("/tmp/gm"), 0755);
    (void)SYS5(165, ustr("none"), ustr("/tmp/gm"), ustr("tmpfs"), 0, 0);
    gap(165, SYS5(165, ustr("none"), ustr("/tmp/gm"), ustr("tmpfs"), 32 /* MS_REMOUNT */ | 1, 0) == 0,
        "MS_REMOUNT to make a mount read-only");
    gap(166, SYS2(166, ustr("/tmp/gm"), 2 /* MNT_DETACH */) == 0, "MNT_DETACH");
    (void)SYS2(166, ustr("/tmp/gm"), 0);

    /* ioctl (16), L1: TCFLSH - throw away what was typed and not read - is
     * one of the terminal requests still unanswered. */
    fresh(72);
    gap(16, SYS3(16, 0, 0x540Bu /* TCFLSH */, 0) == 0, "TCFLSH on the console");

    /* readv (19) and writev (20), L5: a datagram is one read, scattered; a
     * gathered write is one datagram. */
    {
        uint64_t iov, b1, b2, sa;
        uint64_t *v;
        uint8_t *s;
        long fd;
        fresh(63);
        kf_net_up(0x0A00020Fu, 0x0A000202u);
        iov = kf_ualloc(32);
        b1 = kf_ualloc(5);
        b2 = kf_ualloc(5);
        sa = kf_ualloc(16);
        s = (uint8_t *)kf_uptr(sa);
        v = (uint64_t *)kf_uptr(iov);
        s[0] = 2; s[1] = 0; s[2] = 0x10; s[3] = 0x92;   /* AF_INET, port 4242 */
        fd = SYS2(41, 2, 2);                              /* UDP */
        expect(fd >= 3, "a UDP socket");
        expect(SYS3(49, (uint64_t)fd, sa, 16) == 0, "bound to 4242");
        kf_net_deliver_udp(0x0A000202u, 9999, 4242, "helloworld", 10);
        v[0] = b1; v[1] = 5; v[2] = b2; v[3] = 5;
        r = sys(19, (uint64_t)fd, iov, 2, 0, 0, 0, &how);
        expect(how == KF_RETURNED && r == 10 &&
               memcmp(kf_uptr(b1), "hello", 5) == 0 && memcmp(kf_uptr(b2), "world", 5) == 0,
               "readv scatters one datagram (L5: one receive over the vector)");

        s[2] = 0x27; s[3] = 0x0F;                          /* the peer's 9999 */
        s[4] = 10; s[5] = 0; s[6] = 2; s[7] = 2;
        {
            long c = sys(42, (uint64_t)fd, sa, 16, 0, 0, 0, &how);
            uint32_t sent_before = kf_net_udp_sent(0), last = 0;
            memcpy(kf_uptr(b1), "hello", 5);
            memcpy(kf_uptr(b2), "world", 5);
            r = (c == 0) ? sys(20, (uint64_t)fd, iov, 2, 0, 0, 0, &how) : c;
            expect(c == 0 && r == 10 && kf_net_udp_sent(&last) == sent_before + 1u && last == 10u,
                   "writev on a connected UDP socket sends one datagram");
        }
    }

    /* pwritev2 (328): RWF_HIPRI is advice Linux accepts. */
    fresh(64);
    kf_fs_add("/f", "abcdef", 6, 0);
    {
        uint64_t b = kf_ualloc(16), iov = kf_ualloc(16);
        long fd = SYS2(2, ustr("/f"), 1);
        uint64_t *v = (uint64_t *)kf_uptr(iov);
        memcpy(kf_uptr(b), "XY", 2);
        v[0] = b; v[1] = 2;
        gap(328, sys(328, (uint64_t)fd, iov, 1, 1, 0, 1 /* RWF_HIPRI */, 0) == 2,
            "pwritev2 with a flag Linux accepts");
    }
    /* preadv2 (327): RWF_HIPRI is advice Linux accepts. */
    fresh(65);
    {
        uint64_t b = kf_ualloc(16), iov = kf_ualloc(16);
        long fd = SYS3(2, ustr("/tmp/g"), 0x42, 0644);
        uint64_t *v = (uint64_t *)kf_uptr(iov);
        v[0] = b; v[1] = 2;
        (void)SYS3(1, (uint64_t)fd, b, 2);
        gap(327, sys(327, (uint64_t)fd, iov, 1, 0, 0, 1 /* RWF_HIPRI */, 0) == 2, "preadv2 with RWF_HIPRI");
        /* fallocate (285): punching a hole. */
        gap(285, sys(285, (uint64_t)fd, 3 /* PUNCH_HOLE|KEEP_SIZE */, 0, 1, 0, 0, 0) == 0,
            "fallocate punching a hole");
    }

    /* setgroups (116), L2: as many groups as Linux keeps. */
    fresh(68);
    {
        uint64_t many = kf_ualloc(40u * 4u);
        gap(116, SYS2(116, 40, many) == 0, "setgroups with forty groups");
    }

    /* rt_sigqueueinfo (129) and rt_tgsigqueueinfo (297), L2: a real-time
     * signal queued twice is there twice for sigtimedwait to take. */
    {
        uint32_t n;
        for (n = 129; n <= 297; n += 168) {
            int me = fresh(69);
            uint64_t qi = kf_ualloc(128), set = kf_ualloc(8), ts = kf_ualloc(16);
            linux_siginfo_t *q = (linux_siginfo_t *)kf_uptr(qi);
            long first, second;

            q->si_code = LINUX_SI_QUEUE;
            ks_id(me)->sig_blocked = 1ull << 34;
            *(uint64_t *)kf_uptr(set) = 1ull << 33;   /* SIGRTMIN, Linux-numbered */
            if (n == 129) {
                (void)SYS3(129, 69, 34, qi);
                (void)SYS3(129, 69, 34, qi);
            } else {
                (void)SYS4(297, 69, 69, 34, qi);
                (void)SYS4(297, 69, 69, 34, qi);
            }
            first = sys(128, set, 0, ts, 8, 0, 0, 0);
            second = sys(128, set, 0, ts, 8, 0, 0, 0);
            expect(first == 34 && second == 34, "a real-time signal queued twice is taken twice");
        }
    }

    /* futex (202), L6: priority inheritance. FUTEX_LOCK_PI on a free word takes
     * it, on Linux; here the PI operations are ENOSYS. (FUTEX_CMP_REQUEUE was
     * this gap until L6 step 1.) */
    {
        uint64_t w = 0;
        fresh(70);
        w = kf_ualloc(8);
        r = sys(202, w, 6 /* FUTEX_LOCK_PI */, 0, 0, 0, 0, 0);
        gap(202, r == 0, "FUTEX_LOCK_PI");
    }

    /* sched_setattr (314), L6: SCHED_DEADLINE, which Linux admits for the
     * superuser with a runtime, deadline and period that fit; here it is
     * EINVAL - there is no admission control to decide it by. */
    {
        uint64_t at = kf_ualloc(sizeof(linux_sched_attr_t));
        linux_sched_attr_t *a = (linux_sched_attr_t *)kf_uptr(at);

        fresh(71);
        memset(a, 0, sizeof(*a));
        a->size = sizeof(*a);
        a->sched_policy = LINUX_SCHED_DEADLINE;
        a->sched_runtime = 10000000ull;
        a->sched_deadline = 30000000ull;
        a->sched_period = 30000000ull;
        gap(314, SYS3(314, 0, at, 0) == 0, "SCHED_DEADLINE");
    }

    /* setrlimit (160) and prlimit64 (302), L2: a second queued signal past a
     * RLIMIT_SIGPENDING of one is EAGAIN (this gap until M-271; RLIMIT_AS was
     * it before). The gap now is RLIMIT_RTTIME: a real-time task that runs past
     * it without blocking gets SIGXCPU on Linux, and nothing here. */
    {
        uint64_t nl, qi;
        uint32_t n;
        int self;
        for (n = 160; n <= 302; n += 142) {
            self = fresh(73);
            nl = kf_ualloc(16);
            qi = kf_ualloc(128);
            ((uint64_t *)kf_uptr(nl))[0] = 1;
            ((uint64_t *)kf_uptr(nl))[1] = 1;
            if (n == 160) {
                (void)SYS2(160, LINUX_RLIMIT_SIGPENDING, nl);
            } else {
                (void)SYS4(302, 0, LINUX_RLIMIT_SIGPENDING, nl, 0);
            }
            ((linux_siginfo_t *)kf_uptr(qi))->si_code = LINUX_SI_QUEUE;
            ks_id(self)->sig_blocked = 1ull << 34;
            (void)SYS3(129, 73, 34, qi);
            r = SYS3(129, 73, 34, qi);
            expect(r == -VIBEOS_EAGAIN, "a queued signal past RLIMIT_SIGPENDING is EAGAIN");
            {
                uint64_t sp = kf_ualloc(8);

                ((uint64_t *)kf_uptr(nl))[0] = 1000;   /* microseconds */
                ((uint64_t *)kf_uptr(nl))[1] = VIBEOS_RLIM_INFINITY;
                if (n == 160) {
                    r = SYS2(160, LINUX_RLIMIT_RTTIME, nl);
                } else {
                    r = SYS4(302, 0, LINUX_RLIMIT_RTTIME, nl, 0);
                }
                *(int32_t *)kf_uptr(sp) = 1;
                r |= SYS3(144, 0, LINUX_SCHED_FIFO, sp);
                kf_cpu(100, 1);
                gap(n, r == 0 && (ks_id(self)->sig_pending & (1ull << VIBEOS_SIGXCPU)) != 0u,
                    "RLIMIT_RTTIME: a real-time task that never blocks gets SIGXCPU");
            }
        }
    }

    /* clone (56) and clone3 (435), L6: a process on its parent's memory
     * (CLONE_VM without CLONE_THREAD) has a descriptor table of its own even
     * with CLONE_FILES - and its own handlers whatever CLONE_SIGHAND says.
     * Linux shares them. A file the child opens is not the parent's. */
    {
        uint64_t args;
        long pid, fd;
        int parent, child;

        parent = fresh(78);
        pid = SYS1(56, LINUX_CLONE_VM | LINUX_CLONE_FILES | 17u);
        child = slot_of_pid(pid);
        kf_set_current(child);
        fd = tmp_open("/tmp/clone-files", 0x42, 0644);
        kf_set_current(parent);
        gap(56, pid > 0 && fd >= 0 && SYS2(72, (uint64_t)fd, 1 /* F_GETFD */) >= 0,
            "CLONE_FILES shares the descriptor table between two processes");
        args = kf_ualloc(sizeof(linux_clone_args_t));
        ((linux_clone_args_t *)kf_uptr(args))->flags = LINUX_CLONE_VM | LINUX_CLONE_FILES;
        ((linux_clone_args_t *)kf_uptr(args))->exit_signal = 17;
        pid = SYS2(435, args, sizeof(linux_clone_args_t));
        child = slot_of_pid(pid);
        kf_set_current(child);
        fd = tmp_open("/tmp/clone3-files", 0x42, 0644);
        kf_set_current(parent);
        gap(435, pid > 0 && fd >= 0 && SYS2(72, (uint64_t)fd, 1) >= 0,
            "clone3's CLONE_FILES shares the descriptor table between two processes");
    }

    /* getrusage (98), L2: no resident-set high-water mark. */
    {
        uint64_t ru;
        fresh(75);
        ru = kf_ualloc(sizeof(linux_rusage_t));
        (void)SYS2(98, LINUX_RUSAGE_SELF, ru);
        gap(98, ((linux_rusage_t *)kf_uptr(ru))->ru_maxrss > 0, "getrusage reports ru_maxrss");
    }

    /* personality (135), L2: kept, and changes nothing - PER_LINUX32 makes
     * Linux's uname say i686. */
    {
        uint64_t u;
        fresh(76);
        u = kf_ualloc(6u * 65u);
        (void)SYS1(135, 0x0008 /* PER_LINUX32 */);
        (void)SYS1(63, u);
        gap(135, strcmp((const char *)kf_uptr(u) + 4u * 65u, "i686") == 0,
            "PER_LINUX32 changes the machine uname reports");
    }

    /* The clock is read, never set (R, as clock_settime): adjtimex and
     * clock_adjtime hand back its state and refuse a change; settimeofday
     * judges what it is given and refuses the setting. */
    {
        uint64_t tx = kf_ualloc(sizeof(linux_timex_t)), tv = kf_ualloc(16);
        linux_timex_t *t = (linux_timex_t *)kf_uptr(tx);
        int64_t *v = (int64_t *)kf_uptr(tv);

        memset(t, 0, sizeof(*t));
        decided(159, SYS1(159, tx) == LINUX_TIME_ERROR && (t->status & LINUX_STA_UNSYNC) && t->tick == 10000 &&
                         t->time.tv_sec == (int64_t)((ks_ticks() + ks_wall_base_ticks()) / 100u),
                "adjtimex reads: unsynchronised, TIME_ERROR, a 100 Hz tick");
        t->modes = 0x0001u;   /* ADJ_OFFSET */
        decided(159, SYS1(159, tx) == -VIBEOS_EPERM, "and refuses to set, as clock_settime does");
        t->modes = 0x8000u;   /* ADJ_ADJTIME without ADJ_OFFSET_SINGLESHOT */
        decided(159, SYS1(159, tx) == -VIBEOS_EINVAL, "adjtime's form without its other half is EINVAL first");
        t->modes = 0;
        decided(305, SYS2(305, 0, tx) == LINUX_TIME_ERROR && SYS2(305, 1, tx) == -VIBEOS_EOPNOTSUPP &&
                         SYS2(305, 99, tx) == -VIBEOS_EINVAL,
                "clock_adjtime: the realtime clock is adjtimex's, another clock cannot be adjusted, none is EINVAL");
        v[0] = 0; v[1] = 1000000;
        decided(164, SYS2(164, tv, 0) == -VIBEOS_EINVAL, "settimeofday: a microsecond count of a second is EINVAL");
        v[1] = 0;
        decided(164, SYS2(164, tv, 0) == -VIBEOS_EPERM && SYS2(164, 0, 0) == 0,
                "a time to set is refused; nothing to set is nothing refused, for root");
        expect(SYS0(219) == -VIBEOS_EINTR, "restart_syscall with nothing to restart is EINTR, as Linux's");
    }

    /* setsockopt and getsockopt (54, 55), L5: SOL_SOCKET's options and
     * TCP_NODELAY, no IP-level one. */
    {
        uint64_t one = kf_ualloc(4), len = kf_ualloc(4);
        long s;

        *(int32_t *)kf_uptr(one) = 1;
        *(int32_t *)kf_uptr(len) = 4;
        kf_net_up(0x0A00020Fu, 0x0A000202u);
        s = SYS2(41, 2, 1);
        gap(54, s >= 0 && sys(54, (uint64_t)s, 0 /* IPPROTO_IP */, 2 /* IP_TTL */, one, 4, 0, 0) == 0,
            "setsockopt sets IP_TTL");
        gap(55, s >= 0 && sys(55, (uint64_t)s, 0, 2 /* IP_TTL */, one, len, 0, 0) == 0,
            "getsockopt reads IP_TTL");
    }

    /* sendmsg and recvmsg (46, 47), L5: more than a page of iovecs, which
     * Linux takes up to 1024 of. */
    {
        uint64_t sv = kf_ualloc(8), iov = kf_ualloc(300 * 16), mh = kf_ualloc(sizeof(linux_msghdr_t));
        linux_msghdr_t *h = (linux_msghdr_t *)kf_uptr(mh);
        int32_t *p = (int32_t *)kf_uptr(sv);

        memset(kf_uptr(iov), 0, 300 * 16);
        memset(h, 0, sizeof(*h));
        h->msg_iov = iov;
        h->msg_iovlen = 300;
        gap(46, SYS4(53, 1 /* AF_UNIX */, 1, 0, sv) == 0 && SYS3(46, (uint64_t)p[0], mh, 0) == 0,
            "sendmsg takes 300 iovecs");
        gap(47, SYS3(47, (uint64_t)p[1], mh, 0x40 /* MSG_DONTWAIT */) != -VIBEOS_EMSGSIZE,
            "recvmsg takes 300 iovecs");
    }

    /* rseq (334), R: ENOSYS by decision - the library takes its fallback. */
    fresh(74);
    decided(334, sys(334, kf_ualloc(32), 32, 0, 0x53053053u, 0, 0, 0) == -VIBEOS_ENOSYS,
            "rseq answers ENOSYS, by decision");

    /* Every PARTIAL line has an expectation here, and nothing here is for a
     * line that is not PARTIAL - the registry is the list, this file follows. */
    for (i = 0; i < vibeos_linux_syscall_count(); i++) {
        const vibeos_sys_entry_t *e = vibeos_linux_syscall_at(i);
        if (e->state == VIBEOS_SYS_PARTIAL && !gap_covered(e->nr)) {
            printf("FAIL:linux_gap %u (%s) is PARTIAL and has no expectation here\n", e->nr, e->name);
            g_fail = 1;
        }
    }
    for (i = 0; i < g_gaps; i++) {
        const vibeos_sys_entry_t *e = vibeos_linux_syscall(g_gap_nr[i]);
        if (!e || e->state != VIBEOS_SYS_PARTIAL) {
            printf("FAIL:linux_gap %u has an expectation and is not PARTIAL\n", g_gap_nr[i]);
            g_fail = 1;
        }
    }
    expect(kf_lock_imbalance() == 0, "the gap calls released every lock they took");
    return g_fail ? -1 : 0;
}
