/* SPDX-License-Identifier: GPL-3.0-or-later */
/* How long the kernel's ordinary work takes (issue #85). An ordinary Linux
 * program, so the same binary measures this kernel and Linux:
 *
 *     bench <suite>            sched, vm, tmpfs, root, fat, net or event
 *     bench_<suite>            the same, by the name it is started under
 *
 * One line a measurement. A sample is the time of `ops` operations divided by
 * them; the first `warm` samples are thrown away, and the rest give the median
 * and the tails. Time is the processor's counter, measured against the
 * monotonic clock at the start: that clock moves a tick at a time here, which
 * is longer than most of what is timed.
 *
 * Every operation's result is checked, and a wrong one is ok=0 and a failed
 * run. No time is ever a failure: what is slow is for scripts/dev/bench-compare.py
 * to say, against another run made the same way. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/futex.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/ipc.h>
#include <sys/mman.h>
#include <sys/msg.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define SAMPLES 400
#define PAGE 4096u

typedef int (*work_t)(uint32_t ops);   /* 0: every operation did what it should */

static double g_ns_per_tick;
static const char *g_suite;
static int g_bad;
static double g_t[SAMPLES];
static uint8_t g_buf[1u << 20];
static uint32_t g_seed = 12345u;   /* fixed: every run asks for the same things */

static uint32_t rnd(void) {
    g_seed = g_seed * 1103515245u + 12345u;
    return (g_seed >> 8) & 0xFFFFFFu;
}

static uint64_t ticks(void) {
    uint32_t lo, hi;

    __asm__ __volatile__("lfence; rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}

static uint64_t mono(void) {
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

/* From one change of the clock to another half a second on. */
static void calibrate(void) {
    uint64_t a = mono(), b, ta, tb;

    while ((b = mono()) == a) {
    }
    a = b;
    ta = ticks();
    while ((b = mono()) - a < 500000000ull) {
    }
    tb = ticks();
    g_ns_per_tick = (double)(b - a) / (double)(tb - ta);
}

static int by_time(const void *a, const void *b) {
    double x = *(const double *)a, y = *(const double *)b;

    return (x > y) - (x < y);
}

/* `bytes`: moved by one operation, for a rate; 0 for none. */
static void measure(const char *name, uint32_t param, uint32_t ops, uint32_t bytes, work_t work) {
    struct rusage r0, r1;
    uint64_t began = 0;
    int n = 0, warm = 0, ok = 1;

    /* An eighth of a second of warming, one second and a half of samples; at
     * least ten however slow they are. */
    began = ticks();
    do {
        ok = work(ops) == 0;
        warm++;
    } while (ok && (double)(ticks() - began) * g_ns_per_tick < 125e6 && warm < 50);
    getrusage(RUSAGE_SELF, &r0);
    began = ticks();
    while (ok && n < SAMPLES && (n < 10 || (double)(ticks() - began) * g_ns_per_tick < 1500e6)) {
        uint64_t t = ticks();

        ok = work(ops) == 0;
        g_t[n++] = (double)(ticks() - t) * g_ns_per_tick / ops;
    }
    getrusage(RUSAGE_SELF, &r1);
    if (!ok || n == 0) {
        g_bad = 1;
        printf("BENCH suite=%s name=%s param=%u ok=0 errno=%d\n", g_suite, name, param, errno);
        fflush(stdout);
        return;
    }
    qsort(g_t, (size_t)n, sizeof(g_t[0]), by_time);
    printf("BENCH suite=%s name=%s param=%u ok=1 warm=%d n=%d ops=%u min=%.0f p50=%.0f p95=%.0f p99=%.0f "
           "mbps=%.1f faults=%ld switches=%ld\n",
           g_suite, name, param, warm, n, ops, g_t[0], g_t[n / 2], g_t[n * 95 / 100], g_t[n * 99 / 100],
           bytes ? (double)bytes * 1000.0 / g_t[n / 2] : 0.0, r1.ru_minflt - r0.ru_minflt,
           (r1.ru_nvcsw - r0.ru_nvcsw) + (r1.ru_nivcsw - r0.ru_nivcsw));
    fflush(stdout);
}

/* ---- calls, switches and wakes -------------------------------------------- */

static int g_ab[2], g_ba[2];
static uint32_t g_word[2];

static int w_getppid(uint32_t ops) {
    while (ops--) {
        if (syscall(SYS_getppid) <= 0) {
            return -1;
        }
    }
    return 0;
}

static int w_yield(uint32_t ops) {
    while (ops--) {
        if (sched_yield() != 0) {
            return -1;
        }
    }
    return 0;
}

/* There and back: two wakes and two switches. */
static int w_pipe(uint32_t ops) {
    char c;

    while (ops--) {
        if (write(g_ab[1], "p", 1) != 1 || read(g_ba[0], &c, 1) != 1 || c != 'q') {
            return -1;
        }
    }
    return 0;
}

static pid_t pipe_partner(void) {
    pid_t p;

    if (pipe(g_ab) != 0 || pipe(g_ba) != 0) {
        return -1;
    }
    p = fork();
    if (p == 0) {
        char c;

        close(g_ab[1]);
        close(g_ba[0]);
        while (read(g_ab[0], &c, 1) == 1 && write(g_ba[1], "q", 1) == 1) {
        }
        _exit(0);
    }
    close(g_ab[0]);
    close(g_ba[1]);
    return p;
}

static void pipe_done(pid_t p) {
    close(g_ab[1]);
    close(g_ba[0]);
    waitpid(p, 0, 0);
}

static void flip(uint32_t *w, uint32_t to) {
    __atomic_store_n(w, to, __ATOMIC_SEQ_CST);
    syscall(SYS_futex, w, FUTEX_WAKE, 1, 0, 0, 0);
}

static uint32_t until_not(uint32_t *w, uint32_t was) {
    uint32_t v;

    while ((v = __atomic_load_n(w, __ATOMIC_SEQ_CST)) == was) {
        syscall(SYS_futex, w, FUTEX_WAIT, was, 0, 0, 0);
    }
    return v;
}

static void *futex_partner(void *arg) {
    uint32_t seen = 0;

    (void)arg;
    for (;;) {
        seen = until_not(&g_word[0], seen);
        flip(&g_word[1], seen);
        if (seen == 0xFFFFFFFFu) {
            return 0;
        }
    }
}

static int w_futex(uint32_t ops) {
    while (ops--) {
        uint32_t next = g_word[0] + 1u;

        flip(&g_word[0], next);
        if (until_not(&g_word[1], next - 1u) != next) {
            return -1;
        }
    }
    return 0;
}

static int w_sleep(uint32_t ops) {
    struct timespec t = {0, 1000000};

    while (ops--) {
        if (nanosleep(&t, 0) != 0) {
            return -1;
        }
    }
    return 0;
}

static int g_q = -1;

static int w_msg(uint32_t ops) {
    struct { long type; char text[64]; } m;

    while (ops--) {
        m.type = 1;
        if (msgsnd(g_q, &m, sizeof(m.text), IPC_NOWAIT) != 0 ||
            msgrcv(g_q, &m, sizeof(m.text), 1, IPC_NOWAIT) != (ssize_t)sizeof(m.text)) {
            return -1;
        }
    }
    return 0;
}

/* `n` processes that wait: in poll, for a pipe nobody writes to, or asleep. */
static void waiters(pid_t *p, int n, int polling) {
    int i;

    for (i = 0; i < n; i++) {
        p[i] = fork();
        if (p[i] == 0) {
            struct pollfd f = {-1, POLLIN, 0};
            struct timespec t = {1, 0};
            int e[2];

            if (pipe(e) == 0) {
                f.fd = e[0];
            }
            for (;;) {
                if (polling) {
                    poll(&f, 1, 1000);
                } else {
                    nanosleep(&t, 0);
                }
            }
        }
    }
}

static void waiters_done(const pid_t *p, int n) {
    int i;

    for (i = 0; i < n; i++) {
        kill(p[i], SIGKILL);
        waitpid(p[i], 0, 0);
    }
}

static void suite_sched(void) {
    pid_t p, idle[16];
    pthread_t th;
    int i;

    measure("syscall", 0, 1000, 0, w_getppid);
    measure("yield", 0, 200, 0, w_yield);
    p = pipe_partner();
    measure("pipe_round_trip", 0, 20, 0, w_pipe);
    waiters(idle, 16, 0);
    measure("pipe_round_trip_with_sleepers", 16, 20, 0, w_pipe);
    waiters_done(idle, 16);
    waiters(idle, 16, 1);
    measure("pipe_round_trip_with_pollers", 16, 20, 0, w_pipe);
    waiters_done(idle, 16);
    pipe_done(p);
    if (pthread_create(&th, 0, futex_partner, 0) == 0) {
        measure("futex_round_trip", 0, 20, 0, w_futex);
        flip(&g_word[0], 0xFFFFFFFFu);
        pthread_join(th, 0);
    }
    measure("nanosleep_1ms", 1, 1, 0, w_sleep);
    g_q = msgget(IPC_PRIVATE, 0600);
    measure("msg_send_receive", 0, 100, 0, w_msg);
    for (i = 0; i < 64; i++) {
        struct { long type; char text[64]; } m = {2, {0}};   /* another type: looked past */

        if (msgsnd(g_q, &m, sizeof(m.text), IPC_NOWAIT) != 0) {
            break;
        }
    }
    measure("msg_receive_behind", (uint32_t)i, 100, 0, w_msg);
    msgctl(g_q, IPC_RMID, 0);
}

/* ---- memory --------------------------------------------------------------- */

static uint8_t *map(size_t n) {
    void *p = mmap(0, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

    return p == MAP_FAILED ? 0 : p;
}

static int w_touch(uint32_t ops) {
    uint8_t *p = map((size_t)ops * PAGE);
    uint32_t i, sum = 0;

    if (!p) {
        return -1;
    }
    for (i = 0; i < ops; i++) {
        sum += p[(size_t)i * PAGE];
        p[(size_t)i * PAGE] = 1;
    }
    return munmap(p, (size_t)ops * PAGE) != 0 || sum != 0u ? -1 : 0;
}

static int w_map(uint32_t ops) {
    while (ops--) {
        uint8_t *p = map(PAGE);

        if (!p || munmap(p, PAGE) != 0) {
            return -1;
        }
    }
    return 0;
}

static uint8_t *g_mem;
static uint32_t g_pages;

static int w_fork(uint32_t ops) {
    while (ops--) {
        int st = -1;
        pid_t p = fork();

        if (p == 0) {
            _exit(7);
        }
        if (p < 0 || waitpid(p, &st, 0) != p || !WIFEXITED(st) || WEXITSTATUS(st) != 7) {
            return -1;
        }
    }
    return 0;
}

/* The parent writes to every page a fork has left shared. */
static int w_cow(uint32_t ops) {
    char c;
    int hold[2], st, r = 0;
    uint32_t i;
    pid_t p;

    if (pipe(hold) != 0) {
        return -1;
    }
    p = fork();
    if (p == 0) {
        close(hold[1]);
        _exit(read(hold[0], &c, 1) == 0 && g_mem[0] == 1 ? 0 : 1);
    }
    for (i = 0; i < ops; i++) {
        g_mem[(size_t)(i % g_pages) * PAGE]++;
    }
    close(hold[0]);
    close(hold[1]);
    if (p < 0 || waitpid(p, &st, 0) != p || st != 0) {
        r = -1;
    }
    for (i = 0; i < ops; i++) {
        g_mem[(size_t)(i % g_pages) * PAGE] = 1;
    }
    return r;
}

static volatile int g_spin;

static void *spinner(void *arg) {
    (void)arg;
    while (g_spin) {
    }
    return 0;
}

static int w_protect(uint32_t ops) {
    while (ops--) {
        if (mprotect(g_mem, PAGE, PROT_READ) != 0 || mprotect(g_mem, PAGE, PROT_READ | PROT_WRITE) != 0) {
            return -1;
        }
        g_mem[0] = 1;
    }
    return 0;
}

static void suite_vm(void) {
    uint8_t *many;
    pthread_t th[3];
    uint32_t i;
    int n;

    measure("fault_anonymous", 256, 256, 0, w_touch);
    measure("mmap_munmap", 0, 50, 0, w_map);
    many = map((size_t)200 * PAGE);
    for (i = 0; many && i < 200u; i += 2u) {
        (void)mprotect(many + (size_t)i * PAGE, PAGE, PROT_READ);   /* every other one: two hundred regions */
    }
    measure("mmap_munmap_among_regions", 200, 50, 0, w_map);
    if (many) {
        munmap(many, (size_t)200 * PAGE);
    }
    measure("fork_exit_wait", 0, 1, 0, w_fork);
    g_pages = 1024;
    g_mem = map((size_t)g_pages * PAGE);
    if (!g_mem) {
        g_bad = 1;
        return;
    }
    memset(g_mem, 1, (size_t)g_pages * PAGE);
    measure("fork_exit_wait_resident", g_pages, 1, 0, w_fork);
    measure("fork_and_copy_pages", 256, 256, PAGE, w_cow);
    measure("mprotect_pair", 1, 20, 0, w_protect);
    g_spin = 1;
    for (n = 0; n < 3 && pthread_create(&th[n], 0, spinner, 0) == 0; n++) {
    }
    measure("mprotect_pair_with_threads", (uint32_t)n + 1u, 20, 0, w_protect);
    g_spin = 0;
    while (n > 0) {
        pthread_join(th[--n], 0);
    }
    munmap(g_mem, (size_t)g_pages * PAGE);
}

/* ---- files ------------------------------------------------------------------ */

#define FILE_BYTES (1u << 20)
static char g_dir[64];
static int g_fd = -1;
static uint32_t g_entries;

static const char *in_dir(const char *name) {
    static char p[128];

    snprintf(p, sizeof(p), "%s/%s", g_dir, name);
    return p;
}

static int w_write(uint32_t ops) {
    uint32_t i;

    for (i = 0; i < ops; i++) {
        if (pwrite(g_fd, g_buf, 65536, (off_t)(i % 16u) * 65536) != 65536) {
            return -1;
        }
    }
    return fsync(g_fd);
}

static int w_read(uint32_t ops) {
    uint32_t i;

    for (i = 0; i < ops; i++) {
        if (pread(g_fd, g_buf, 65536, (off_t)(i % 16u) * 65536) != 65536 || g_buf[0] != (uint8_t)(i % 16u)) {
            return -1;
        }
    }
    return 0;
}

static int w_read_random(uint32_t ops) {
    while (ops--) {
        uint32_t at = rnd() % (FILE_BYTES / PAGE);

        if (pread(g_fd, g_buf, PAGE, (off_t)at * PAGE) != (ssize_t)PAGE || g_buf[0] != (uint8_t)(at / 16u)) {
            return -1;
        }
    }
    return 0;
}

static int w_create(uint32_t ops) {
    while (ops--) {
        int fd = open(in_dir("made"), O_CREAT | O_EXCL | O_WRONLY, 0600);

        if (fd < 0 || close(fd) != 0 || unlink(in_dir("made")) != 0) {
            return -1;
        }
    }
    return 0;
}

static int w_stat(uint32_t ops) {
    struct stat st;
    char name[32];

    while (ops--) {
        snprintf(name, sizeof(name), "entry%04u", rnd() % g_entries);
        if (stat(in_dir(name), &st) != 0) {
            return -1;
        }
    }
    return 0;
}

static int w_list(uint32_t ops) {
    while (ops--) {
        DIR *d = opendir(g_dir);
        const struct dirent *e;
        uint32_t n = 0;

        if (!d) {
            return -1;
        }
        while ((e = readdir(d)) != 0) {
            n += strncmp(e->d_name, "entry", 5) == 0;
        }
        closedir(d);
        if (n != g_entries) {
            return -1;
        }
    }
    return 0;
}

static void files_in(const char *kind, const char *where) {
    char name[48], label[64];
    uint32_t i, upto;
    int k;

    snprintf(g_dir, sizeof(g_dir), "%s/bench.d", where);
    if (mkdir(g_dir, 0700) != 0) {
        printf("BENCH suite=%s name=%s_files param=0 ok=skip errno=%d\n", g_suite, kind, errno);
        return;
    }
#define NAME(what) (snprintf(label, sizeof(label), "%s_%s", kind, what), label)
    g_fd = open(in_dir("data"), O_CREAT | O_RDWR, 0600);
    for (i = 0; i < 16u; i++) {
        memset(g_buf + (size_t)i * 65536u, (int)i, 65536);
    }
    if (g_fd < 0 || pwrite(g_fd, g_buf, FILE_BYTES, 0) != (ssize_t)FILE_BYTES) {
        g_bad = 1;
        printf("BENCH suite=%s name=%s_files param=0 ok=0 errno=%d\n", g_suite, kind, errno);
    } else {
        measure(NAME("read_64k"), 65536, 16, 65536, w_read);
        measure(NAME("read_random_4k"), PAGE, 64, PAGE, w_read_random);
        measure(NAME("write_64k_and_fsync"), 65536, 16, 65536, w_write);
    }
    close(g_fd);
    unlink(in_dir("data"));
    g_entries = 0;
    for (k = 0, upto = 10; k < 2; k++, upto = 300) {
        for (; g_entries < upto; g_entries++) {
            int fd;

            snprintf(name, sizeof(name), "entry%04u", g_entries);
            fd = open(in_dir(name), O_CREAT | O_WRONLY, 0600);
            if (fd < 0) {
                g_bad = 1;
                break;
            }
            close(fd);
        }
        measure(NAME("create_unlink"), g_entries, 5, 0, w_create);
        measure(NAME("stat"), g_entries, 50, 0, w_stat);
        measure(NAME("list"), g_entries, 1, 0, w_list);
    }
    for (i = 0; i < g_entries; i++) {
        snprintf(name, sizeof(name), "entry%04u", i);
        unlink(in_dir(name));
    }
    rmdir(g_dir);
#undef NAME
}

/* A suite each: what a program prints here is seen when it ends, and a boot
 * that says nothing for three quarters of a minute is taken for a dead one. */
static void suite_tmpfs(void) {
    files_in("tmpfs", "/tmp");
}

static void suite_root(void) {
    files_in("root", "/var/tmp");
}

static void suite_fat(void) {
    files_in("fat", "/boot/efi");
}

/* ---- the network, to itself ------------------------------------------------- */

static int g_s = -1, g_peer = -1;

static int w_tcp_round_trip(uint32_t ops) {
    char c;

    while (ops--) {
        if (write(g_s, "p", 1) != 1 || read(g_peer, &c, 1) != 1 || write(g_peer, "q", 1) != 1 ||
            read(g_s, &c, 1) != 1 || c != 'q') {
            return -1;
        }
    }
    return 0;
}

/* Eight kilobytes, less than either end's buffer: sent whole, then read. */
static int w_tcp_bulk(uint32_t ops) {
    while (ops--) {
        uint32_t got = 0, sent = 0;

        while (got < 8192u) {
            ssize_t n = sent < 8192u ? send(g_s, g_buf, 8192u - sent, MSG_DONTWAIT) : 0;

            if (n > 0) {
                sent += (uint32_t)n;
            } else if (n < 0 && errno != EAGAIN) {
                return -1;
            }
            n = recv(g_peer, g_buf + 65536, sizeof(g_buf) - 65536u, sent == 8192u ? 0 : MSG_DONTWAIT);
            if (n > 0) {
                got += (uint32_t)n;
            } else if (n == 0 || errno != EAGAIN) {
                return -1;
            }
        }
    }
    return 0;
}

static int w_udp(uint32_t ops) {
    char b[64];

    while (ops--) {
        if (write(g_s, g_buf, sizeof(b)) != (ssize_t)sizeof(b) || read(g_peer, b, sizeof(b)) != (ssize_t)sizeof(b)) {
            return -1;
        }
    }
    return 0;
}

static int bound(int type, struct sockaddr_in *a) {
    socklen_t n = sizeof(*a);
    int s = socket(AF_INET, type, 0);

    memset(a, 0, sizeof(*a));
    a->sin_family = AF_INET;
    a->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (s < 0 || bind(s, (struct sockaddr *)a, sizeof(*a)) != 0 || getsockname(s, (struct sockaddr *)a, &n) != 0) {
        return -1;
    }
    return s;
}

static void suite_net(void) {
    struct sockaddr_in a, other;
    int l = bound(SOCK_STREAM, &a), more[8], i, one = 1;

    g_s = socket(AF_INET, SOCK_STREAM, 0);
    if (l < 0 || listen(l, 1) != 0 || connect(g_s, (struct sockaddr *)&a, sizeof(a)) != 0 ||
        (g_peer = accept(l, 0, 0)) < 0) {
        g_bad = 1;
        printf("BENCH suite=net name=tcp param=0 ok=0 errno=%d\n", errno);
        return;
    }
    (void)setsockopt(g_s, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    (void)setsockopt(g_peer, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    measure("tcp_round_trip", 1, 2, 0, w_tcp_round_trip);
    measure("tcp_bulk_8k", 8192, 2, 8192, w_tcp_bulk);
    close(g_s);
    close(g_peer);
    close(l);
    g_peer = bound(SOCK_DGRAM, &a);
    g_s = socket(AF_INET, SOCK_DGRAM, 0);
    if (g_peer < 0 || connect(g_s, (struct sockaddr *)&a, sizeof(a)) != 0) {
        g_bad = 1;
        return;
    }
    measure("udp_send_receive", 64, 2, 64, w_udp);
    for (i = 0; i < 8; i++) {
        more[i] = bound(SOCK_DGRAM, &other);
    }
    measure("udp_send_receive_among_sockets", 8, 2, 64, w_udp);
    for (i = 0; i < 8; i++) {
        close(more[i]);
    }
    close(g_s);
    close(g_peer);
}

/* ---- waiting for many ------------------------------------------------------- */

#define FDS 48
static struct pollfd g_pf[FDS];
static int g_in[FDS], g_out[FDS], g_ep = -1, g_n, g_ready;

static int w_poll(uint32_t ops) {
    while (ops--) {
        if (poll(g_pf, (nfds_t)g_n, 0) != g_ready) {
            return -1;
        }
    }
    return 0;
}

static int w_epoll(uint32_t ops) {
    struct epoll_event ev[FDS];

    while (ops--) {
        if (epoll_wait(g_ep, ev, FDS, 0) != g_ready) {
            return -1;
        }
    }
    return 0;
}

static void suite_event(void) {
    char c;
    int i;

    g_ep = epoll_create1(0);
    for (i = 0; i < FDS; i++) {
        struct epoll_event e = {.events = EPOLLIN, .data.fd = i};
        int p[2];

        if (pipe(p) != 0) {
            break;
        }
        g_in[i] = p[0];
        g_out[i] = p[1];
        g_pf[i].fd = p[0];
        g_pf[i].events = POLLIN;
        if (epoll_ctl(g_ep, EPOLL_CTL_ADD, p[0], &e) != 0) {
            break;
        }
    }
    if (i < FDS) {
        g_bad = 1;
        printf("BENCH suite=event name=descriptors param=%d ok=0 errno=%d\n", i, errno);
        return;
    }
    if (write(g_out[0], "x", 1) != 1) {
        g_bad = 1;
    }
    g_ready = 1;
    g_n = 1;
    measure("poll_one_ready_of", 1, 200, 0, w_poll);
    g_n = FDS;
    measure("poll_one_ready_of", FDS, 50, 0, w_poll);
    measure("epoll_one_ready_of", FDS, 50, 0, w_epoll);
    for (i = 1; i < FDS; i++) {
        if (write(g_out[i], "x", 1) != 1) {
            g_bad = 1;
        }
    }
    g_ready = FDS;
    measure("poll_all_ready_of", FDS, 50, 0, w_poll);
    measure("epoll_all_ready_of", FDS, 50, 0, w_epoll);
    for (i = 0; i < FDS; i++) {
        if (read(g_in[i], &c, 1) != 1 || c != 'x') {
            g_bad = 1;
        }
        close(g_in[i]);
        close(g_out[i]);
    }
    close(g_ep);
}

int main(int argc, char **argv) {
    static const struct {
        const char *name;
        void (*run)(void);
    } suites[] = {
        {"sched", suite_sched}, {"vm", suite_vm}, {"tmpfs", suite_tmpfs}, {"root", suite_root},
        {"fat", suite_fat}, {"net", suite_net}, {"event", suite_event},
    };
    const char *self = argc > 0 ? strrchr(argv[0], '_') : 0;
    size_t i;

    g_suite = argc > 1 ? argv[1] : self ? self + 1 : "";
    signal(SIGPIPE, SIG_IGN);
    calibrate();
    for (i = 0; i < sizeof(suites) / sizeof(suites[0]); i++) {
        if (strcmp(suites[i].name, g_suite) == 0) {
            suites[i].run();
            printf("BENCH_DONE suite=%s ok=%d\n", g_suite, !g_bad);
            return g_bad;
        }
    }
    fprintf(stderr, "usage: bench sched|vm|tmpfs|root|fat|net|event\n");
    return 2;
}
