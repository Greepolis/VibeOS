/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Linux ABI: uname, clock_gettime, time, sysinfo, getrandom.
 *
 * Lifted out of arch_hw.c (C4 stage 3), the handlers and the helpers only they
 * use moved as they were; getrandom arrived with the random pool (L2 step 6). */

#include "linux_internal.h"
#include "vibeos/random.h"
#include "vibeos/vt.h"

/* The computer's name and its NIS domain's: init gives the first at boot, from
 * /etc/hostname (M-366). Changed and read whole, under one lock. */
static vibeos_lock_t g_names_lock;
static char g_node[65] = "giano", g_domain[65] = "(none)";

void linux_node_name(char out[65], int domain) {
    const char *from = domain ? g_domain : g_node;
    uint32_t i;

    ks_lock(&g_names_lock, __func__);
    for (i = 0; i < 65u; i++) {
        out[i] = from[i];
    }
    ks_unlock(&g_names_lock);
}

/* sethostname() and setdomainname(): `len` bytes, no end among them needed. */
static long linux_set_name(char *to, uint64_t uptr, uint64_t len_raw) {
    const int32_t len = (int32_t)len_raw;
    char name[65] = {0};
    vibeos_cred_t c;
    uint32_t i;

    linux_cred(&c);
    if (c.euid != 0u) {
        return -VIBEOS_EPERM;
    }
    if (len < 0 || len > 64) {
        return -VIBEOS_EINVAL;
    }
    if (len > 0 && (!linux_user_ok(uptr, (uint64_t)len, 0) ||
                    vibeos_uaccess_copy(name, (const void *)(uintptr_t)uptr, (uint64_t)len) != 0)) {
        return -VIBEOS_EFAULT;
    }
    ks_lock(&g_names_lock, __func__);
    for (i = 0; i < 65u; i++) {
        to[i] = name[i];
    }
    ks_unlock(&g_names_lock);
    return 0;
}

void linux_keymap_text(void (*put)(void *o, const char *s, uint32_t n), void *o) {
    const char *name = vibeos_kbd_layout_name(ks_keyboard_layout(-1));
    uint32_t n = 0;

    while (name && name[n]) {
        n++;
    }
    put(o, name, n);
    put(o, "\n", 1u);
}

int linux_keymap_write(const char *buf, uint32_t len) {
    int layout = vibeos_kbd_layout_of(buf, len > 0u && buf[len - 1u] == '\n' ? len - 1u : len);

    if (layout < 0) {
        return -VIBEOS_EINVAL;
    }
    (void)ks_keyboard_layout(layout);
    return 0;
}

/* uname(): six fixed 65-byte fields, in order. Programs branch on the release
 * string, so it carries a real version number rather than a placeholder. */
static long linux_sys_uname(uint64_t buf) {
    static const char *const fields[6] = {
        "Linux",            /* sysname: the ABI implemented here, which is    */
                            /* what the question is actually about            */
        0,                    /* nodename: linux_node_name */
        VIBEOS_LINUX_RELEASE, /* release  */
        "Giano OS",           /* version    */
        "x86_64",           /* machine    */
        0                     /* domainname, the same */
    };
    /* Built in the kernel and copied out once (M-052): the fields were written
     * into the user's buffer directly, which faults in ring 0 if a sibling
     * unmaps it after the dispatcher's range check. */
    linux_utsname_t out;
    char *const dsts[6] = { out.sysname, out.nodename, out.release,
                            out.version, out.machine, out.domainname };
    uint32_t f, i;

    for (f = 0; f < 6u; f++) {
        char *dst = dsts[f];
        const char *src = fields[f];

        if (!src) {
            linux_node_name(dst, f == 5u);
            continue;
        }
        for (i = 0; i < 65u; i++) {
            dst[i] = (i < 64u) ? src[i] : 0;
            if (!dst[i]) {
                break;
            }
        }
        for (; i < 65u; i++) {
            dst[i] = 0;
        }
    }
    return vibeos_uaccess_copy((void *)(uintptr_t)buf, &out, sizeof(out)) == 0
               ? 0 : -VIBEOS_EFAULT;
}

/* clock_gettime(): derived from the timer tick, so it advances at the
 * resolution the timer really has rather than pretending to a nanosecond
 * accuracy it does not possess. The machine's clocks are one clock here,
 * uptime; the CPU-time clocks are what the scheduler charged (timer.c). A
 * clock it does not know is EINVAL - it used to answer every number with
 * uptime, so a program asking for a process's CPU time got the wall clock. */
static long linux_sys_clock_gettime(uint64_t clk, uint64_t ts_uptr) {
    int64_t read = linux_clock_read(clk);
    uint64_t ticks = (uint64_t)read;
    linux_timespec_t kts;

    if (read < 0) {
        return -VIBEOS_EINVAL;
    }
    kts.tv_sec = (int64_t)(ticks / ks_hz());
    kts.tv_nsec = (int64_t)((ticks % ks_hz()) * (1000000000ull / ks_hz()));
    /* Built in the kernel and copied out: a sibling munmap between the check
     * and the write would fault in ring 0 (H-026). */
    if (vibeos_uaccess_copy((void *)(uintptr_t)ts_uptr, &kts, sizeof(kts)) != 0) {
        return -VIBEOS_EFAULT;
    }
    return 0;
}

/* ---- sleeping -------------------------------------------------------------------------
 *
 * nanosleep and clock_nanosleep (docs/abi/ L3 step 3; they are L2's, and were
 * taken early because nothing that waits for anything can be tested without
 * them). Until they existed every sleep returned ENOSYS at once, and a C
 * library's usleep and sleep hid that: they return nothing a caller checks, so
 * a program that slept simply did not.
 *
 * The clock is the timer's: a sleep ends on a tick, and never before the time
 * asked for - the tick in progress is not counted, so the wait is the request
 * rounded up to whole ticks plus the rest of the current one. A signal that
 * needs acting on ends it early with EINTR and, for a relative sleep, the time
 * that was left. That EINTR is the program's whatever SA_RESTART says, as on
 * Linux: run again from the start it would sleep the whole time over.
 *
 * A stop is different: no handler runs and the program never knows. Ctrl+Z on
 * a `sleep 30` and a `bg` used to end the sleep there and then, because the
 * stop was an EINTR like any other (M-147). The call is issued again once the
 * process is continued, and a relative one finds the deadline it had. */

/* A timespec as ticks, rounded up. -1 if it is not a time. */
int64_t linux_ticks_of(const linux_timespec_t *ts) {
    const uint64_t per = 1000000000ull / ks_hz();

    if (ts->tv_sec < 0 || ts->tv_nsec < 0 || ts->tv_nsec >= 1000000000ll) {
        return -1;
    }
    if ((uint64_t)ts->tv_sec > (~0ull >> 2) / ks_hz()) {
        return (int64_t)(~0ull >> 2);   /* longer than the machine will be up */
    }
    return (int64_t)((uint64_t)ts->tv_sec * ks_hz() + ((uint64_t)ts->tv_nsec + per - 1u) / per);
}

/* Wait until clock `clk` reads `deadline`. 0, or -EINTR with the ticks left. */
static long linux_sleep_until(uint64_t clk, uint64_t deadline, uint64_t *left) {
    for (;;) {
        uint64_t now = (uint64_t)linux_clock_read(clk);

        if (now >= deadline) {
            return 0;
        }
        if (ks_current() >= 0 && ks_signal_interrupts(ks_current())) {
            *left = deadline - now;
            return -VIBEOS_EINTR;
        }
        /* Off every core until then: it was given one at every tick, to look at
         * the clock, and sixteen sleepers made a pipe twenty times slower
         * (M-346). */
        ks_wait_until(ks_ticks() + (deadline - now + 1000000000ull / ks_hz() - 1u) / (1000000000ull / ks_hz()));
    }
}

/* 1 if what cut the sleep short is a stop and nothing with a handler: the
 * program will not be told, so it must not see EINTR. */
static int linux_only_a_stop(void) {
    int me = ks_current();
    const vibeos_task_t *t = ks_id(me);
    vibeos_procstate_t *ps = ks_ps(me);
    uint64_t ready = t->sig_pending & ~t->sig_blocked;
    uint32_t sig;
    int stops = 0;

    if (t->sig_pending & (1ull << VIBEOS_SIGSTOP)) {
        ready |= 1ull << VIBEOS_SIGSTOP;
    }
    if (!ps || (t->sig_pending & (1ull << VIBEOS_SIGKILL))) {
        return 0;
    }
    for (sig = 1; sig < 64u; sig++) {
        uint64_t handler;

        if (!(ready & (1ull << sig))) {
            continue;
        }
        if (sig == VIBEOS_SIGSTOP) {
            stops = 1;
            continue;
        }
        ks_lock(&ps->files_lock, __func__);
        handler = ps->sig_handler[sig];
        ks_unlock(&ps->files_lock);
        if (handler == SIG_IGN_ADDR) {
            continue;
        }
        if (handler != SIG_DFL_ADDR || !ks_signal_default_stops(sig)) {
            return 0;
        }
        stops = 1;
    }
    return stops;
}

static long linux_sleep(uint64_t clk, uint64_t flags, uint64_t req_uptr, uint64_t rem_uptr) {
    linux_timespec_t req, rem;
    uint64_t deadline, left = 0;
    int64_t ticks;
    long r;

    /* Linux sleeps on the clocks that have a sleep: the ones that count time
     * passing - one clock here - TAI and the alarm clocks among them, and the
     * process's own CPU time, which ends the sleep when its other threads have
     * run that long. A thread's CPU time and the raw and coarse clocks have no
     * sleep: EOPNOTSUPP, which a C library turns into EINVAL and LTP's
     * clock_nanosleep01 asks for raw. This answered EINVAL for everything but
     * the first three, under a registry row that said done (L2 step 7). */
    switch ((int32_t)(uint32_t)clk) {
        case LINUX_CLOCK_THREAD_CPUTIME_ID:
        case LINUX_CLOCK_MONOTONIC_RAW:
        case LINUX_CLOCK_REALTIME_COARSE:
        case LINUX_CLOCK_MONOTONIC_COARSE:
            return -VIBEOS_EOPNOTSUPP;
        case LINUX_CLOCK_REALTIME_ALARM:
        case LINUX_CLOCK_BOOTTIME_ALARM: {
            vibeos_cred_t me;

            linux_cred(&me);
            if (me.euid != 0u) {
                return -VIBEOS_EPERM;   /* CAP_WAKE_ALARM, which only root has here */
            }
            break;
        }
        default:
            if (linux_clock_read(clk) < 0) {
                return -VIBEOS_EINVAL;
            }
            break;
    }
    if (flags & ~(uint64_t)LINUX_TIMER_ABSTIME) {
        return -VIBEOS_EINVAL;
    }
    if (vibeos_uaccess_copy(&req, (const void *)(uintptr_t)req_uptr, sizeof(req)) != 0) {
        return -VIBEOS_EFAULT;
    }
    if ((ticks = linux_ticks_of(&req)) < 0) {
        return -VIBEOS_EINVAL;
    }
    if (flags & LINUX_TIMER_ABSTIME) {
        deadline = (uint64_t)ticks;          /* a reading of the clock, not a length */
    } else if (ticks == 0) {
        return 0;
    } else {
        deadline = (uint64_t)linux_clock_read(clk) + (uint64_t)ticks + 1u;
        if (ks_current() >= 0) {
            vibeos_task_t *t = ks_id(ks_current());

            if (t->sleep_req == req_uptr) {
                deadline = t->sleep_deadline;    /* the same sleep, continued */
            }
            t->sleep_req = 0;
        }
    }
    r = linux_sleep_until(clk, deadline, &left);
    if (r == -VIBEOS_EINTR && linux_only_a_stop()) {
        if (!(flags & LINUX_TIMER_ABSTIME)) {
            ks_id(ks_current())->sleep_req = req_uptr;
            ks_id(ks_current())->sleep_deadline = deadline;
        }
        return -VIBEOS_RESTART_CALL;
    }
    if (r == -VIBEOS_EINTR && rem_uptr != 0u && !(flags & LINUX_TIMER_ABSTIME)) {
        rem.tv_sec = (int64_t)(left / ks_hz());
        rem.tv_nsec = (int64_t)((left % ks_hz()) * (1000000000ull / ks_hz()));
        if (vibeos_uaccess_copy((void *)(uintptr_t)rem_uptr, &rem, sizeof(rem)) != 0) {
            return -VIBEOS_EFAULT;
        }
    }
    return r;
}

static long linux_sys_nanosleep(uint64_t req_uptr, uint64_t rem_uptr) {
    return linux_sleep(LINUX_CLOCK_MONOTONIC, 0, req_uptr, rem_uptr);
}

static long linux_sys_clock_nanosleep(uint64_t clk, uint64_t flags, uint64_t req_uptr,
                                      uint64_t rem_uptr) {
    return linux_sleep(clk, flags, req_uptr, rem_uptr);
}

static long linux_sys_time(uint64_t tptr) {
    uint64_t secs = (ks_ticks() + ks_wall_base_ticks()) / ks_hz();   /* the wall clock (E4-029) */

    if (tptr != 0u) {
        if (vibeos_uaccess_copy((void *)(uintptr_t)tptr, &secs, sizeof(secs)) != 0) {
            return -VIBEOS_EFAULT;
        }
    }
    return (long)secs;
}

/* sysinfo(): how much memory there is and how much is free, in Linux's layout.
 *
 * Added for svc-reclaim, which has to know where the low watermark is to reach
 * it without running the machine into its minimum; BusyBox's `free` asks the
 * same question the same way. Free is the frame layer's free count: the page
 * cache is not counted as free, as Linux counts it in bufferram instead. */
static long linux_sys_sysinfo(uint64_t buf) {
    linux_sysinfo_t si;
    uint8_t *raw = (uint8_t *)&si;
    const vibeos_mm_stats_t *st = vibeos_mm_stats();
    uint64_t slots = (uint64_t)vibeos_swap_slots();
    uint64_t used = vibeos_swap_stats()->allocated;
    uint32_t i;

    for (i = 0; i < sizeof(si); i++) {
        raw[i] = 0;   /* padding included: it is copied out */
    }
    si.uptime = (int64_t)(ks_ticks() / ks_hz());
    si.totalram = st->frames_total * 4096ull;
    si.freeram = st->frames_free * 4096ull;
    si.totalswap = slots * 4096ull;
    si.freeswap = (used < slots ? slots - used : 0ull) * 4096ull;
    si.mem_unit = 1u;                                   /* bytes */
    return vibeos_uaccess_copy((void *)(uintptr_t)buf, &si, sizeof(si)) == 0
               ? 0 : -VIBEOS_EFAULT;
}

/* getrandom(): bytes from the kernel's pool (kernel/core/random.c). Until the
 * pool has been credited with enough to be unpredictable a caller waits, or is
 * told EAGAIN with GRND_NONBLOCK; GRND_INSECURE takes what there is, which is
 * what it asks for. GRND_RANDOM changes nothing, as it changes nothing in Linux
 * since 5.6. A long request is handed out a chunk at a time and a signal can
 * end it early, with the count so far - Linux's answer for a request past 256
 * bytes. */
#define LINUX_RANDOM_CHUNK 256u

static long linux_sys_getrandom(uint64_t ubuf, uint64_t len, uint64_t flags) {
    uint8_t chunk[LINUX_RANDOM_CHUNK];
    uint64_t done = 0;
    uint32_t i;
    long r = 0;

    if (flags & ~(uint64_t)(LINUX_GRND_NONBLOCK | LINUX_GRND_RANDOM | LINUX_GRND_INSECURE)) {
        return -VIBEOS_EINVAL;
    }
    if ((flags & LINUX_GRND_INSECURE) && (flags & LINUX_GRND_RANDOM)) {
        return -VIBEOS_EINVAL;
    }
    if (!(flags & LINUX_GRND_INSECURE)) {
        while (!vibeos_random_ready()) {
            if (flags & LINUX_GRND_NONBLOCK) {
                return -VIBEOS_EAGAIN;
            }
            if (ks_current() >= 0 && ks_signal_interrupts(ks_current())) {
                return -VIBEOS_EINTR;
            }
            ks_wait_tick();
        }
    }
    while (done < len) {
        uint32_t n = len - done > LINUX_RANDOM_CHUNK ? LINUX_RANDOM_CHUNK : (uint32_t)(len - done);

        if (done > 0u && ks_current() >= 0 && ks_signal_interrupts(ks_current())) {
            break;
        }
        vibeos_random_read(chunk, n);
        if (vibeos_uaccess_copy((void *)(uintptr_t)(ubuf + done), chunk, n) != 0) {
            r = -VIBEOS_EFAULT;
            break;
        }
        done += n;
        ks_breathe();
    }
    for (i = 0; i < LINUX_RANDOM_CHUNK; i++) {
        ((volatile uint8_t *)chunk)[i] = 0;   /* what a caller asked for is theirs alone */
    }
    return done > 0u ? (long)done : r;
}

/* reboot(): the superuser's, as on Linux without CAP_SYS_BOOT for anybody
 * else. It writes nothing out for a caller that did not sync - on Linux - but
 * here every volume is let go of cleanly first (ks_power). There is no
 * Ctrl-Alt-Del to turn on or off, so both are accepted and change nothing;
 * RESTART2's string, a hint to the firmware, is not read. */
static long linux_sys_reboot(uint64_t magic1, uint64_t magic2, uint64_t cmd) {
    const uint32_t second = (uint32_t)magic2;
    vibeos_cred_t c;

    linux_cred(&c);
    if (c.euid != 0u) {
        return -VIBEOS_EPERM;
    }
    if ((uint32_t)magic1 != LINUX_RB_MAGIC1 ||
        (second != LINUX_RB_MAGIC2 && second != LINUX_RB_MAGIC2A && second != LINUX_RB_MAGIC2B &&
         second != LINUX_RB_MAGIC2C)) {
        return -VIBEOS_EINVAL;
    }
    switch ((uint32_t)cmd) {
        case LINUX_RB_POWER_OFF:
            ks_power(KS_POWER_OFF);
            return 0;
        case LINUX_RB_RESTART:
        case LINUX_RB_RESTART2:
            ks_power(KS_POWER_RESTART);
            return 0;
        case LINUX_RB_HALT:
            ks_power(KS_POWER_HALT);
            return 0;
        case LINUX_RB_CAD_ON:
        case LINUX_RB_CAD_OFF:
            return 0;
        default:
            return -VIBEOS_EINVAL;
    }
}

/* ---- the syscalls this file implements --------------------------------------- */
#define LINUX_MISC_SYSCALLS(X) \
    X(63,  uname,         UNAME,         PTRS(OUT(0, 6u * 65u)), linux_sys_uname(ARG(0))) \
    X(170, sethostname,   SETNAME,       NOPTR, linux_set_name(g_node, ARG(0), ARG(1))) \
    X(171, setdomainname, SETNAME,       NOPTR, linux_set_name(g_domain, ARG(0), ARG(1))) \
    X(99,  sysinfo,       SYSINFO,       PTRS(OUT(0, 112)), linux_sys_sysinfo(ARG(0))) \
    X(201, time,          TIME,          PTRS(OUT_OPT(0, 8)), linux_sys_time(ARG(0))) \
    X(318, getrandom,     GETRANDOM,     PTRS(OUT_BUF(0, 1)), linux_sys_getrandom(ARG(0), ARG(1), ARG(2))) \
    X(169, reboot,        REBOOT,        NOPTR, linux_sys_reboot(ARG(0), ARG(1), ARG(2))) \
    X(35,  nanosleep,     NANOSLEEP,     PTRS(IN(0, 16), OUT_OPT(1, 16)), linux_sys_nanosleep(ARG(0), ARG(1))) \
    X(228, clock_gettime, CLOCK_GETTIME, PTRS(OUT(1, 16)), linux_sys_clock_gettime(ARG(0), ARG(1))) \
    X(230, clock_nanosleep, CLOCK_NANOSLEEP, PTRS(IN(2, 16), OUT_OPT(3, 16)), linux_sys_clock_nanosleep(ARG(0), ARG(1), ARG(2), ARG(3)))

LINUX_DEFINE_SYSCALLS(misc, LINUX_MISC_SYSCALLS)
