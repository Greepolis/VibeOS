/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Native Giano OS init: the first ring-3 process, and the supervisor of
 * everything after it.
 *
 * It starts the services in the manifest below, waits for whatever exits, and
 * decides what happens next from that service's own policy. Three things it is
 * careful about, because each is a way "services work" can be true from a
 * distance and false up close:
 *
 *  - a clean stop is not a failure. A service that exits zero has finished;
 *    restarting it is an infinite loop wearing the word "recovery".
 *  - a failure is not fatal to init. The supervisor observes it, applies the
 *    policy, and is still there afterwards - which is the entire reason for
 *    having a process whose job is to outlive the others.
 *  - restarting is bounded. A service that fails instantly and is restarted
 *    without a limit is the same infinite loop, only busier. Past its limit it
 *    is marked FAILED and left alone.
 *
 * The bring-up workload is one of the services rather than something init
 * becomes. It used to *be* PID 1, which is why there had been no process left
 * over to supervise anything.
 *
 * Freestanding: no libc, syscalls by hand, and every string written whole so
 * that two writers on two cores cannot split a line another program is
 * matching on.
 */

#include <stdint.h>

#define SYS_read   0
#define SYS_write  1
#define SYS_open   2
#define SYS_close  3
#define SYS_fork   57
#define SYS_execve 59
#define SYS_exit   60
#define SYS_wait4  61
#define SYS_nanosleep 35
#define SYS_sigaction 13
#define SYS_kill   62
#define SYS_sync   162
#define SYS_getpid 39
#define SYS_reboot 169
#define SYS_sethostname 170

#ifdef INIT_TEST    /* tests/kernel/init_tests.c, which answers for the kernel */
int64_t init_test_call(int64_t nr, uint64_t a1, uint64_t a2, uint64_t a3);
#define sys3 init_test_call
#else
static int64_t sys3(int64_t nr, uint64_t a1, uint64_t a2, uint64_t a3) {
    int64_t ret;
    /* r10, r8 and r9 are zero, not whatever the compiler left in them: a call
     * that has a fourth argument reads it whether or not the caller meant one.
     * wait4 has filled its rusage since docs/abi/ L2 step 5, and clang kept
     * this file's pointer to the service table in r10 - so every reap wrote
     * 144 bytes over the services, and init read a name that was the number 1
     * (L2 step 7; gcc's registers happened to hold nothing that mattered). */
    register uint64_t r10 __asm__("r10") = 0;
    register uint64_t r8 __asm__("r8") = 0;
    register uint64_t r9 __asm__("r9") = 0;
    __asm__ __volatile__("syscall"
                         : "=a"(ret)
                         : "a"(nr), "D"(a1), "S"(a2), "d"(a3),
                           "r"(r10), "r"(r8), "r"(r9)
                         : "rcx", "r11", "memory");
    return ret;
}
#endif

/* ---- writing without a library ------------------------------------------ */

/* Stops at `end`: a service name is a manifest token as long as its line,
 * and say() built one into PID 1's stack with no bound (M-303). */
static unsigned put_str(char *dst, unsigned at, const char *s, unsigned end) {
    while (*s && at < end) {
        dst[at++] = *s++;
    }
    return at;
}

static unsigned put_dec(char *dst, unsigned at, int64_t value) {
    char digits[20];
    unsigned d = 0;
    uint64_t v;

    if (value < 0) {
        dst[at++] = '-';
        v = (uint64_t)(-value);
    } else {
        v = (uint64_t)value;
    }
    if (v == 0ul) {
        digits[d++] = '0';
    }
    while (v != 0ul && d < sizeof(digits)) {
        digits[d++] = (char)('0' + (v % 10ul));
        v /= 10ul;
    }
    while (d > 0u) {
        dst[at++] = digits[--d];
    }
    return at;
}

/* One line, one write. Anything a gate matches on has to arrive whole. */
static void say(const char *a, const char *b, int64_t n1, int64_t n2) {
    char line[128];
    unsigned at = 0;
    /* Room kept for two numbers of up to 20 digits and a sign, their
     * spaces, and the newline: 2 * 22 + 1. */
    const unsigned end = (unsigned)sizeof(line) - 45u;

    at = put_str(line, at, a, end);
    if (b && at < end) {
        line[at++] = ' ';
        at = put_str(line, at, b, end);
    }
    if (n1 >= 0) {
        line[at++] = ' ';
        at = put_dec(line, at, n1);
    }
    if (n2 >= 0) {
        line[at++] = ' ';
        at = put_dec(line, at, n2);
    }
    line[at++] = '\n';
    sys3(SYS_write, 1, (uint64_t)(uintptr_t)line, (uint64_t)at);
}

/* ---- the manifest -------------------------------------------------------- */

enum svc_state {
    SVC_STOPPED = 0,   /* finished cleanly, nothing more to do */
    SVC_RUNNING,
    SVC_WAITING,       /* no process could be made for it: tried again (#303) */
    SVC_FAILED         /* exhausted its restarts */
};

typedef struct {
    const char *name;
    const char *path;
    /* One optional argument, or null. It exists so a service that prints a
     * replay seed can be handed one back: without it the seed from a failing
     * boot can be read and never used, which is a reproduction recipe nobody
     * can follow. */
    const char *arg;
    int restart_limit;   /* how many times a failure may be retried */
    /* A session rather than a daemon: it runs until the user is finished with
     * it, and whatever status it leaves with is the end of the session and not
     * a fault. Without this distinction the shell exiting on `halt` is
     * reported as the main workload having failed, which is both wrong and the
     * kind of wrong that trains people to ignore the word. */
    int oneshot;
    int restarts;
    int64_t pid;
    int state;
    /* Does a bounded amount of work and its exit status is a result, so the
     * end of the session waits for it. The nightly's 12000-round stress run
     * was killed with the session whenever the self-test finished first, and
     * the soak then had no verdict. A daemon must not have this: it would
     * keep the machine from ever stopping. */
    int bounded;
    /* Started again whenever it ends cleanly, as getty is (M-153): login
     * exits zero at end of file - Ctrl+D at its prompt - and a clean stop was
     * the end of it, leaving the console with no login and, with nothing
     * else alive, PID 1 with nothing to do. The manifest's fourth field 2.
     * Last, because the table above fills these by position: placed after
     * oneshot it moved every field behind it by one. */
    int respawn;
    /* Started once everything before it has been up for a while (F4 step 3): what
     * tells the loader that this system works. The fourth field 3. */
    int settled;
    int unmade;          /* times in a row fork refused it */
    int unmade_ever;
} service_t;

/* Each service is exec'd under its own name. argv[0] is chosen by whoever
 * calls exec, not by the filesystem - the same reason one BusyBox binary is
 * twenty commands - and a supervisor that gives every service the same name
 * makes its own logs useless. */
static char *svc_argv[] = {(char *)"svc", 0, 0};
static char *const svc_envp[] = {(char *)"PATH=/usr/bin", (char *)"TERM=dumb", 0};

static service_t services[] = {
    /* The bring-up workload: everything the boot gate checks runs inside this
     * one, and it ends by exec'ing the shell. A session - when the shell is
     * done, so is the machine. */
    {"selftest", "/usr/lib/giano/test/SELFTEST.ELF", 0, 0, 1, 0, -1, SVC_STOPPED, 0, 0, 0, 0, 0},
    /* Exits zero: a clean stop, which must not be restarted. */
    {"svc-ok", "/usr/lib/giano/test/SVC_OK.ELF", 0, 2, 0, 0, -1, SVC_STOPPED, 0, 0, 0, 0, 0},
    /* Fails every time: restarted twice, then marked FAILED and left alone. */
    {"svc-flap", "/usr/lib/giano/test/SVC_FLAP.ELF", 0, 2, 0, 0, -1, SVC_STOPPED, 0, 0, 0, 0, 0},
    /* Faults instead of exiting. Not restarted: the point is not recovery but
     * that the supervisor is still running to report it, which is only true
     * because the kernel now kills the faulting task instead of halting. */
    {"svc-crash", "/usr/lib/giano/test/SVC_CRSH.ELF", 0, 0, 0, 0, -1, SVC_STOPPED, 0, 0, 0, 0, 0},
    /* Randomised churn with a printed seed. A session, not a daemon: it runs a
     * bounded number of rounds and its exit status is the verdict. */
    {"svc-stress", "/usr/lib/giano/test/SVC_STRS.ELF", 0, 0, 0, 0, -1, SVC_STOPPED, 1, 0, 0, 0, 0},
    /* A fork storm, on purpose. What it proves is not its own output but that
     * everything after it still works: init can still start something and the
     * shell can still run a command once a program has taken everything it is
     * allowed to. Last in the manifest so that "after" means something. */
    /* 64 MiB, 256 KiB at a time, every page touched, checked and given back.
     *
     * It was built long before it could be started: the first 28 MiB of
     * allocation on this machine reached the kernel's own image, because the
     * loader handed over a memory map taken before it loaded the kernel
     * (M-060), and unmapping the 64 MiB afterwards leaked 2,486 frames through
     * the TLB quarantine (M-061). Both are what a boot now gates by running it.
     * It does not reach the watermarks; svc-reclaim does, run last in the
     * boot's self-test rather than from here so that nothing runs beside it. */
    {"svc-press", "/usr/lib/giano/test/SVC_PRES.ELF", 0, 0, 0, 0, -1, SVC_STOPPED, 0, 0, 0, 0, 0},
    {"svc-bomb", "/usr/lib/giano/test/SVC_BOMB.ELF", 0, 0, 0, 0, -1, SVC_STOPPED, 0, 0, 0, 0, 0},
};

/* ---- the manifest on the root ------------------------------------------- */

/* A system that is not the boot gate's says what it runs in
 * /etc/giano/services, one service a line:
 *
 *     <name> <path> <restart_limit> <oneshot> [<arg>]
 *
 * '#' starts a comment. Without the file - the gate's disk, a bare ESP - init
 * runs the table above, which is the self-test (E4-023: the test workload was
 * the only thing any image could run, so an image for people booted the
 * gate's two minutes of stress before it reached a prompt). The file is read
 * whole into one buffer and the table points into it. */
#define MANIFEST_MAX 16
static char manifest_text[2048];
static service_t manifest[MANIFEST_MAX];
static service_t *svcs = services;
static int nsvcs = (int)(sizeof(services) / sizeof(services[0]));

/* What runs when the root says nothing usable about what to run (M-303): the
 * console's login, so whoever has root's password can repair it. PID 1 with
 * no service has nothing to wait for and ends, and the machine with it. */
static service_t recovery[] = {
    {"login", "/usr/bin/login", 0, 8, 0, 0, -1, SVC_STOPPED, 0, 1, 0, 0, 0},
};

static void run_recovery(void) {
    say("NATIVE_INIT_MANIFEST recovery", 0, -1, -1);
    svcs = recovery;
    nsvcs = 1;
}

static int is_space(char c) {
    return c == ' ' || c == '\t' || c == '\r';
}

/* A non-negative decimal, or -1. */
static int parse_num(const char *t) {
    int v = 0;

    if (!t || !*t) {
        return -1;
    }
    for (; *t; t++) {
        if (*t < '0' || *t > '9' || v > 1000) {
            return -1;
        }
        v = v * 10 + (*t - '0');
    }
    return v;
}

/* The computer's name, from the first line of /etc/hostname (M-366). Without one
 * it keeps the kernel's. */
static void name_the_computer(void) {
    char name[65];
    int64_t fd = sys3(SYS_open, (uint64_t)(uintptr_t)"/etc/hostname", 0, 0), got;
    int64_t n = 0;

    if (fd < 0) {
        return;
    }
    got = sys3(SYS_read, (uint64_t)fd, (uint64_t)(uintptr_t)name, 64);
    sys3(SYS_close, (uint64_t)fd, 0, 0);
    while (n < got && name[n] > ' ' && name[n] != 127) {
        n++;
    }
    if (n > 0) {
        sys3(SYS_sethostname, (uint64_t)(uintptr_t)name, (uint64_t)n, 0);
    }
}

/* The console's keyboard, from KEYMAP= in /etc/vconsole.conf (M-364), where the
 * desktop reads it too. Without one, or with one the kernel has not, it stays. */
static void set_the_keyboard(void) {
    static const char key[] = "KEYMAP=";
    char text[512];
    int64_t fd = sys3(SYS_open, (uint64_t)(uintptr_t)"/etc/vconsole.conf", 0, 0), got;
    int64_t at = 0, n = 0, k;

    if (fd < 0) {
        return;
    }
    got = sys3(SYS_read, (uint64_t)fd, (uint64_t)(uintptr_t)text, sizeof(text));
    sys3(SYS_close, (uint64_t)fd, 0, 0);
    while (at < got) {
        for (k = 0; key[k] && at + k < got && text[at + k] == key[k]; k++) {
        }
        if (!key[k]) {
            at += k;
            at += at < got && text[at] == '"';
            while (at + n < got && text[at + n] > ' ' && text[at + n] != '"') {
                n++;
            }
            break;
        }
        while (at < got && text[at++] != '\n') {
        }
    }
    fd = n > 0 ? sys3(SYS_open, (uint64_t)(uintptr_t)"/proc/giano/keymap", 1, 0) : -1;
    if (fd >= 0) {
        if (sys3(SYS_write, (uint64_t)fd, (uint64_t)(uintptr_t)(text + at), (uint64_t)n) < 0) {
            say("NATIVE_INIT_KEYMAP unknown", 0, -1, -1);
        }
        sys3(SYS_close, (uint64_t)fd, 0, 0);
    }
}

static void load_manifest(void) {
    int64_t fd = sys3(SYS_open, (uint64_t)(uintptr_t)"/etc/giano/services", 0, 0);
    int64_t got = 0, n;
    int count = 0, bad = 0;
    char *at, *end;

    if (fd < 0) {
        /* The table above is the self-test, so it is only for a root that
         * carries it. A system for people that lost its manifest started
         * thirteen programs it does not have and stopped (M-303). The kernel
         * decides what to type by the same rule (hw_production_root). */
        fd = sys3(SYS_open, (uint64_t)(uintptr_t)services[0].path, 0, 0);
        if (fd < 0) {
            run_recovery();
            return;
        }
        sys3(SYS_close, (uint64_t)fd, 0, 0);
        say("NATIVE_INIT_MANIFEST builtin", 0, -1, -1);
        return;
    }
    while (got < (int64_t)sizeof(manifest_text) - 1 &&
           (n = sys3(SYS_read, (uint64_t)fd, (uint64_t)(uintptr_t)(manifest_text + got),
                     (uint64_t)(sizeof(manifest_text) - 1u - (uint64_t)got))) > 0) {
        got += n;
    }
    /* A manifest longer than the buffer used to be cut silently, its last
     * line read as whatever part of it fitted (M-303). Said, and the cut
     * line dropped: a service half-named is not started. */
    if (got == (int64_t)sizeof(manifest_text) - 1) {
        char more;

        if (sys3(SYS_read, (uint64_t)fd, (uint64_t)(uintptr_t)&more, 1) > 0) {
            say("NATIVE_INIT_MANIFEST truncated", 0, got, -1);
            while (got > 0 && manifest_text[got - 1] != '\n') {
                got--;
            }
        }
    }
    sys3(SYS_close, (uint64_t)fd, 0, 0);
    manifest_text[got] = 0;

    at = manifest_text;
    end = manifest_text + got;
    while (at < end) {
        char *line = at, *tok[5];
        int k = 0;

        while (at < end && *at != '\n') {
            at++;
        }
        *at++ = 0;
        /* Comments end the line; then split on blanks, in place. */
        {
            char *c = line;
            while (*c && *c != '#') {
                c++;
            }
            *c = 0;
        }
        while (*line && k < 5) {
            while (is_space(*line)) {
                *line++ = 0;
            }
            if (!*line) {
                break;
            }
            tok[k++] = line;
            while (*line && !is_space(*line)) {
                line++;
            }
        }
        while (is_space(*line)) {
            *line++ = 0;    /* what follows the fifth word is not its end (#327) */
        }
        if (*line) {
            k = 0;          /* a sixth word: one argument is all a service has */
            bad++;
        }
        if (k == 0) {
            continue;
        }
        if (k < 4 || count >= MANIFEST_MAX || parse_num(tok[2]) < 0 || parse_num(tok[3]) < 0) {
            bad++;
            continue;
        }
        manifest[count].name = tok[0];
        manifest[count].path = tok[1];
        manifest[count].restart_limit = parse_num(tok[2]);
        manifest[count].oneshot = parse_num(tok[3]) == 1;
        manifest[count].respawn = parse_num(tok[3]) == 2;
        manifest[count].settled = parse_num(tok[3]) == 3;
        manifest[count].arg = k == 5 ? tok[4] : 0;
        manifest[count].restarts = 0;
        manifest[count].pid = -1;
        manifest[count].state = SVC_STOPPED;
        manifest[count].bounded = 0;
        count++;
    }
    /* A file that names nothing usable is a broken system, not a reason to run
     * the self-test on somebody's machine: say so, and run login alone. */
    say("NATIVE_INIT_MANIFEST file", 0, count, bad);
    if (count == 0) {
        run_recovery();
        return;
    }
    svcs = manifest;
    nsvcs = count;
}

#define SERVICE_COUNT nsvcs
#define SPAWN_TRIES 30

static int start_service(service_t *svc) {
    int64_t child = sys3(SYS_fork, 0, 0, 0);

    if (child == 0) {
        svc_argv[0] = (char *)svc->name;
        /* One optional argument, so a service that prints a replay seed can be
         * given one back. Without this the seed in a failing boot could be read
         * and never used - a reproduction recipe nobody can follow. */
        svc_argv[1] = (char *)svc->arg;
        sys3(SYS_execve, (uint64_t)(uintptr_t)svc->path,
             (uint64_t)(uintptr_t)svc_argv, (uint64_t)(uintptr_t)svc_envp);
        /* execve only returns when it failed, and there is nothing else this
         * process can usefully become. */
        sys3(SYS_exit, 127, 0, 0);
    }
    if (child < 0) {
        svc->unmade++;
        svc->unmade_ever++;
        if (svc->unmade == 1) {
            say("SVC_SPAWN_FAILED", svc->name, -child, -1);
        }
        /* Nothing ends when nothing was started, so no exit will bring this one
         * back: the loop below looks again each second. A login for ever. */
        svc->state = SVC_WAITING;
        if (svc->unmade > SPAWN_TRIES && !svc->respawn) {
            svc->state = SVC_FAILED;
            say("SVC_FAILED", svc->name, svc->restarts, -1);
        }
        return -1;
    }
    svc->unmade = 0;
    svc->pid = child;
    svc->state = SVC_RUNNING;
    if (!svc->settled) {
        say("SVC_START", svc->name, child, -1);
    }
    return 0;
}

static void pause_s(int64_t seconds);

/* A child that only sleeps. wait4 is all this loop waits in, so the end of a
 * while has to arrive as somebody's death; an alarm between looking and waiting
 * would be lost. */
#define SETTLE_SECONDS 10

static int64_t start_timer(void) {
    int64_t child = sys3(SYS_fork, 0, 0, 0);

    if (child == 0) {
        pause_s(SETTLE_SECONDS);
        sys3(SYS_exit, 0, 0, 0);
    }
    return child;
}

/* The restarts so far, or -1 once a service was given up - or would have been:
 * a login past its limit is started for ever, and its count stands still. */
static int troubles(void) {
    int i, n = 0;

    for (i = 0; i < nsvcs; i++) {
        if (svcs[i].state == SVC_FAILED ||
            (svcs[i].respawn && svcs[i].restarts > 0 && svcs[i].restarts >= svcs[i].restart_limit)) {
            return -1;
        }
        n += svcs[i].restarts + svcs[i].unmade_ever;
    }
    return n;
}

static void pause_s(int64_t seconds) {
    struct {
        int64_t sec;
        int64_t nsec;
    } t;

    t.sec = seconds;
    t.nsec = 0;
    sys3(SYS_nanosleep, (uint64_t)(uintptr_t)&t, 0, 0);
}

static int count_waiting(void) {
    int i, n = 0;

    for (i = 0; i < nsvcs; i++) {
        n += svcs[i].state == SVC_WAITING;
    }
    return n;
}

static service_t *service_by_pid(int64_t pid) {
    int i;

    for (i = 0; i < SERVICE_COUNT; i++) {
        if (svcs[i].state == SVC_RUNNING && svcs[i].pid == pid) {
            return &svcs[i];
        }
    }
    return 0;
}

/* ---- the machine's end -------------------------------------------------------- */

/* BusyBox's poweroff, reboot and halt ask init, by the signals its own init
 * takes: USR2, TERM and USR1. The work is done in the handler, which does not
 * come back: a flag for the loop below to find would be lost by a signal that
 * lands between looking at it and waiting. */
#define SIG_HALT 10
#define SIG_KILL 9
#define SIG_OFF  12
#define SIG_TERM 15

/* Reaps what has ended for at most `tenths` of a second: 1 once nobody is left. */
static int wait_for_all(int tenths) {
    struct {
        int64_t sec;
        int64_t nsec;
    } t = {0, 100000000};

    for (;;) {
        int64_t gone = sys3(SYS_wait4, (uint64_t)-1, 0, 1 /* WNOHANG */);

        if (gone < 0) {
            return 1;
        }
        if (gone == 0) {
            if (tenths-- <= 0) {
                return 0;
            }
            sys3(SYS_nanosleep, (uint64_t)(uintptr_t)&t, 0, 0);
        }
    }
}

/* Who takes these signals. A child has init's handlers until it execs, and the
 * one that counts the ten seconds never does: asked to end by a poweroff in
 * its first ten seconds, it read SIGTERM as `reboot` and restarted the machine. */
static int64_t g_init_pid;

static void end_machine(int sig) {
    const uint64_t cmd = sig == SIG_OFF ? 0x4321FEDCu : sig == SIG_TERM ? 0x01234567u : 0xCDEF0123u;

    if (sys3(SYS_getpid, 0, 0, 0) != g_init_pid) {
        sys3(SYS_exit, 128 + (uint64_t)sig, 0, 0);
    }
    say("NATIVE_INIT_SHUTDOWN", sig == SIG_OFF ? "poweroff" : sig == SIG_TERM ? "reboot" : "halt", -1, -1);
    /* Everybody is asked to end, and given two seconds; then made to. */
    sys3(SYS_kill, (uint64_t)-1, SIG_TERM, 0);
    if (!wait_for_all(20)) {
        sys3(SYS_kill, (uint64_t)-1, SIG_KILL, 0);
        (void)wait_for_all(20);
    }
    sys3(SYS_sync, 0, 0, 0);
    say("NATIVE_INIT_SHUTDOWN_FAILED", 0, -sys3(SYS_reboot, 0xFEE1DEADu, 0x28121969u, cmd), -1);
}

#ifdef INIT_TEST
const char *init_test_service(int i, const char **arg);

const char *init_test_service(int i, const char **arg) {
    *arg = i < nsvcs ? svcs[i].arg : 0;
    return i < nsvcs ? svcs[i].name : 0;
}

static void take_end_signals(void) {
    (void)end_machine;
}
#else
__asm__(".text\nend_restorer:\n    movl $15, %eax\n    syscall\n");
extern void end_restorer(void);

static void take_end_signals(void) {
    struct {
        uint64_t handler, flags, restorer, mask;
    } act;
    static const int sigs[] = {SIG_HALT, SIG_OFF, SIG_TERM};
    unsigned i;

    act.handler = (uint64_t)(uintptr_t)end_machine;
    act.flags = 0x04000000u;   /* SA_RESTORER */
    act.restorer = (uint64_t)(uintptr_t)end_restorer;
    act.mask = ~0ul;           /* one end at a time */
    for (i = 0; i < sizeof(sigs) / sizeof(sigs[0]); i++) {
        register uint64_t r10 __asm__("r10") = 8;
        int64_t ret;

        __asm__ __volatile__("syscall" : "=a"(ret) : "a"(SYS_sigaction), "D"((uint64_t)sigs[i]), "S"(&act), "d"(0ul),
                             "r"(r10) : "rcx", "r11", "memory");
        if (ret != 0) {
            say("NATIVE_INIT_SIGACTION_FAILED", 0, sigs[i], -ret);
        }
    }
}

#endif

int vibeos_main(int argc, char **argv, char **envp) {
    int i;
    int live;

    (void)argc;
    (void)argv;
    (void)envp;

    say("NATIVE_INIT_READY", 0, -1, -1);
    name_the_computer();
    set_the_keyboard();
    load_manifest();
    g_init_pid = sys3(SYS_getpid, 0, 0, 0);
    take_end_signals();

    int waiting = 0, before;
    int64_t timer = -1;

    for (i = 0; i < SERVICE_COUNT; i++) {
        if (svcs[i].settled) {
            waiting = 1;
        } else {
            (void)start_service(&svcs[i]);
        }
    }
    before = troubles();
    if (waiting) {
        timer = start_timer();
    }
    /* Kept for the gate that predates the manifest: it says init is a parent
     * rather than the workload wearing init's name. */
    say("NATIVE_INIT_CHILD_PID=", 0, nsvcs > 0 ? svcs[0].pid : -1, -1);

    int session_over = 0;

    for (;;) {
        int64_t status = 0;
        /* Something fork refused, the ten seconds' own child among them. */
        const int again = count_waiting() != 0 || (waiting && timer < 0);
        int64_t gone = sys3(SYS_wait4, (uint64_t)-1,
                            (uint64_t)(uintptr_t)&status, again ? 1 /* WNOHANG */ : 0);
        service_t *svc;
        int code;
        int killed;

        if (gone == -4) {
            continue;   /* EINTR: a signal, and an end that failed */
        }
        if (again && gone <= 0) {
            pause_s(1);
            for (i = 0; i < SERVICE_COUNT; i++) {
                if (svcs[i].state == SVC_WAITING) {
                    (void)start_service(&svcs[i]);
                }
            }
            if (waiting && timer < 0) {
                timer = start_timer();
            }
            continue;
        }
        if (gone < 0) {
            break;   /* nothing left to wait for */
        }
        if (gone == timer) {
            int now = troubles();

            timer = -1;
            waiting = 0;
            if (now < 0) {
                say("NATIVE_INIT_NOT_SETTLED", 0, -1, -1);
            } else if (now != before || count_waiting() != 0) {
                before = now;           /* not yet: from the start again */
                waiting = 1;
                timer = start_timer();
            } else {
                for (i = 0; i < SERVICE_COUNT; i++) {
                    if (svcs[i].settled) {
                        (void)start_service(&svcs[i]);
                    }
                }
            }
            continue;
        }
        svc = service_by_pid(gone);
        if (!svc) {
            continue;   /* not one of ours: an orphan we adopted */
        }

        /* The exit code lives in the high byte; the low seven bits are a
         * signal number, and the two mean different things. A service killed
         * by a signal carries the signal there and leaves the code byte zero -
         * so reading only the code byte reports a segfault as a clean exit,
         * which is how svc-crash first came back STOPPED. */
        code = (int)((status >> 8) & 0xff);
        killed = (int)(status & 0x7f);
        if (svc->settled && killed == 0 && code == 0) {
            svc->state = SVC_STOPPED;   /* unsaid: somebody is typing at the console by now */
            continue;
        }
        if (killed != 0) {
            say("SVC_KILLED", svc->name, gone, killed);
        } else {
            say("SVC_EXIT", svc->name, gone, code);
        }

        if (killed == 0 && code == 0 && svc->respawn) {
            /* A second first, so that one which ends at once - a terminal
             * that answers nothing but end of file - is not a fork loop. */
            pause_s(1);
            svc->restarts = 0;   /* the limit counts failures in a row */
            say("SVC_RESPAWN", svc->name, -1, -1);
            (void)start_service(svc);
        } else if (killed == 0 && (code == 0 || svc->oneshot)) {
            svc->state = SVC_STOPPED;
            say("SVC_STOPPED", svc->name, -1, -1);
        } else if (svc->restarts < svc->restart_limit) {
            svc->restarts++;
            say("SVC_RESTART", svc->name, svc->restarts, -1);
            (void)start_service(svc);
        } else if (svc->respawn) {
            /* Past its limit a login is slowed, not given up (M-303): eight
             * abnormal ends left the console without one until a reboot. */
            pause_s(10);
            say("SVC_RESPAWN_SLOW", svc->name, -1, -1);
            (void)start_service(svc);
        } else {
            svc->state = SVC_FAILED;
            say("SVC_FAILED", svc->name, svc->restarts, -1);
        }

        if (svc->oneshot) {
            session_over = 1;
        }
        /* Once the session is over only a bounded service is worth waiting
         * for; anything else goes down with the machine. */
        live = 0;
        for (i = 0; i < SERVICE_COUNT; i++) {
            if ((svcs[i].state == SVC_RUNNING || svcs[i].state == SVC_WAITING) &&
                (!session_over || svcs[i].bounded)) {
                live++;
            }
        }
        if (live == 0) {
            break;
        }
    }

    /* A summary the CLI and the gate can both read, and proof that init is
     * still here after a service failed. */
    for (i = 0; i < SERVICE_COUNT; i++) {
        const char *state = svcs[i].state == SVC_RUNNING ? "RUNNING"
                          : svcs[i].state == SVC_FAILED ? "FAILED"
                          : "STOPPED";
        say("SVC_STATUS", svcs[i].name, svcs[i].restarts, -1);
        say(state, svcs[i].name, -1, -1);
    }
    say("NATIVE_INIT_CHILD_EXITED", 0, -1, -1);
    return 0;
}
