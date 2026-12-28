/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Linux ABI: timers and the clocks they count (docs/abi/ L2 step 3).
 *
 * alarm, setitimer and getitimer; the POSIX timer_* calls; clock_getres,
 * gettimeofday and times. The timers themselves are a portable table
 * (kernel/sched/ptimer.c) that the architecture's tick counts down and fires;
 * what is here is Linux's arithmetic and Linux's structures around it.
 *
 * Every clock is the timer's: a tick is the resolution, and clock_getres says
 * so rather than pretending to nanoseconds. CPU time is what the scheduler's
 * accounting charged - by the tick, all of it as user time, and only for the
 * threads a process has now: a thread that has exited takes its time with it.
 * Setting the clock is refused (the registry's REFUSED, EPERM): clock_settime
 * has no row, and adjtimex, clock_adjtime and settimeofday read and refuse. */

#include "linux_internal.h"
#include "vibeos/ptimer.h"
#include "vibeos/account.h"

static uint32_t linux_my_tgid(void) { return ks_id(ks_current())->tgid; }

static void linux_ts_of(uint64_t ticks, linux_timespec_t *ts) {
    ts->tv_sec = (int64_t)(ticks / ks_hz());
    ts->tv_nsec = (int64_t)((ticks % ks_hz()) * (1000000000ull / ks_hz()));
}

static void linux_tv_of(uint64_t ticks, linux_timeval_t *tv) {
    tv->tv_sec = (int64_t)(ticks / ks_hz());
    tv->tv_usec = (int64_t)((ticks % ks_hz()) * (1000000ull / ks_hz()));
}

/* A timeval as ticks, rounded up; -1 if it is not a time. */
static int64_t linux_ticks_of_tv(const linux_timeval_t *tv) {
    const uint64_t per = 1000000ull / ks_hz();

    if (tv->tv_sec < 0 || tv->tv_usec < 0 || tv->tv_usec >= 1000000ll) {
        return -1;
    }
    if ((uint64_t)tv->tv_sec > (~0ull >> 2) / ks_hz()) {
        return (int64_t)(~0ull >> 2);
    }
    return (int64_t)((uint64_t)tv->tv_sec * ks_hz() + ((uint64_t)tv->tv_usec + per - 1u) / per);
}

/* CPU ticks of a process: the threads it has, and those it had. */
uint64_t linux_cpu_of_process(uint32_t tgid) {
    uint64_t sum = 0;
    uint32_t i;

    for (i = 0; i < ks_slots(); i++) {
        const vibeos_task_account_t *a;

        if (vibeos_task_state(i) == VIBEOS_TASK_FREE || !ks_id((int)i)->is_user ||
            ks_id((int)i)->tgid != tgid) {
            continue;
        }
        sum += ks_id((int)i)->gone_cpu;
        a = vibeos_account_task(i);
        if (a && a->ticks > ks_id((int)i)->cpu_base) {
            sum += a->ticks - ks_id((int)i)->cpu_base;
        }
    }
    return sum;
}

uint64_t linux_cpu_of_thread(int slot) {
    uint64_t now = linux_cpu_slot(slot);
    return now > ks_id(slot)->cpu_base ? now - ks_id(slot)->cpu_base : 0u;
}

uint64_t linux_ucpu_of_thread(int slot, uint64_t total) {
    const vibeos_task_account_t *a = vibeos_account_task((uint32_t)slot);
    uint64_t base = ks_id(slot)->ucpu_base;
    uint64_t user = a && a->user > base ? a->user - base : 0u;

    return user < total ? user : total;
}

uint64_t linux_ucpu_of_process(uint32_t tgid, uint64_t total) {
    uint64_t sum = 0;
    uint32_t i;

    for (i = 0; i < ks_slots(); i++) {
        if (vibeos_task_state(i) != VIBEOS_TASK_FREE && ks_id((int)i)->is_user && ks_id((int)i)->tgid == tgid) {
            sum += linux_ucpu_of_thread((int)i, ~0ull) + ks_id((int)i)->gone_ucpu;
        }
    }
    return sum < total ? sum : total;
}

uint64_t vibeos_linux_cpu(int slot, int whole, uint64_t *user) {
    uint32_t tgid = ks_id(slot)->tgid;
    uint64_t all = whole ? linux_cpu_of_process(tgid) : linux_cpu_of_thread(slot);

    *user = whole ? linux_ucpu_of_process(tgid, all) : linux_ucpu_of_thread(slot, all);
    return all;
}

/* The reaped children's, and of it the user part. */
uint64_t linux_cpu_of_children(const vibeos_procstate_t *ps, uint64_t *user) {
    uint64_t cpu = ps ? __atomic_load_n(&ps->cpu_children, __ATOMIC_RELAXED) : 0u;

    *user = ps ? __atomic_load_n(&ps->ucpu_children, __ATOMIC_RELAXED) : 0u;
    if (*user > cpu) {
        *user = cpu;   /* a sibling thread is reaping between the two */
    }
    return cpu;
}

void linux_events_of_thread(int slot, uint64_t ev[4]) {
    uint32_t k;

    for (k = 0; k < VIBEOS_EV_COUNT; k++) {
        ev[k] = __atomic_load_n(&ks_id(slot)->ev[k], __ATOMIC_RELAXED);
    }
}

void linux_events_of_process(uint32_t tgid, uint64_t ev[4]) {
    uint32_t i, k;

    for (k = 0; k < VIBEOS_EV_COUNT; k++) {
        ev[k] = 0;
    }
    for (i = 0; i < ks_slots(); i++) {
        if (vibeos_task_state(i) != VIBEOS_TASK_FREE && ks_id((int)i)->is_user && ks_id((int)i)->tgid == tgid) {
            for (k = 0; k < VIBEOS_EV_COUNT; k++) {
                ev[k] += __atomic_load_n(&ks_id((int)i)->ev[k], __ATOMIC_RELAXED) + ks_id((int)i)->gone_ev[k];
            }
        }
    }
}

void linux_events_of_children(const vibeos_procstate_t *ps, uint64_t ev[4]) {
    uint32_t k;

    for (k = 0; k < VIBEOS_EV_COUNT; k++) {
        ev[k] = ps ? __atomic_load_n(&ps->ev_children[k], __ATOMIC_RELAXED) : 0u;
    }
}

void linux_rusage_events(linux_rusage_t *ru, const uint64_t ev[4]) {
    ru->ru_minflt = (int64_t)ev[VIBEOS_EV_MINFLT];
    ru->ru_majflt = (int64_t)ev[VIBEOS_EV_MAJFLT];
    ru->ru_nvcsw = (int64_t)ev[VIBEOS_EV_NVCSW];
    ru->ru_nivcsw = (int64_t)ev[VIBEOS_EV_NIVCSW];
}

/* A new task's own CPU time starts now. */
void linux_cpu_begin(int slot) {
    const vibeos_task_account_t *a = vibeos_account_task((uint32_t)slot);
    uint32_t k;

    ks_id(slot)->cpu_base = linux_cpu_slot(slot);
    ks_id(slot)->ucpu_base = a ? a->user : 0u;
    ks_id(slot)->gone_cpu = ks_id(slot)->gone_ucpu = 0u;
    for (k = 0; k < VIBEOS_EV_COUNT; k++) {
        ks_id(slot)->ev[k] = ks_id(slot)->gone_ev[k] = 0u;
    }
}

/* A thread's time used to leave with its slot, and a process whose workers had
 * all finished reported next to nothing. It goes to the leader's slot, which
 * outlives every thread. A leader an exec has demoted (is_thread) hands its own
 * and what it held to a thread still running, which is the one that called
 * exec or passes it on in turn. */
void linux_cpu_leave(int slot) {
    vibeos_task_t *t = ks_id(slot);
    uint64_t cpu, user;
    uint32_t k;
    int i, to = -1;

    if (!t->is_thread) {
        return;
    }
    for (i = 0; i < (int)ks_slots(); i++) {
        vibeos_task_state_t st = vibeos_task_state((uint32_t)i);

        if (i == slot || !ks_id(i)->is_user || ks_id(i)->tgid != t->tgid || st == VIBEOS_TASK_FREE ||
            st == VIBEOS_TASK_SETUP) {
            continue;
        }
        if (!ks_id(i)->is_thread) {
            to = i;
            break;
        }
        if (st != VIBEOS_TASK_ZOMBIE) {
            to = i;
        }
    }
    if (to < 0) {
        return;
    }
    cpu = linux_cpu_of_thread(slot);
    user = linux_ucpu_of_thread(slot, cpu);
    ks_id(to)->gone_cpu += cpu + t->gone_cpu;
    ks_id(to)->gone_ucpu += user + t->gone_ucpu;
    for (k = 0; k < VIBEOS_EV_COUNT; k++) {
        ks_id(to)->gone_ev[k] += t->ev[k] + t->gone_ev[k];
    }
    linux_cpu_begin(slot);   /* and it is not counted twice while it goes */
}

void linux_cpu_children_leave(int slot, const vibeos_procstate_t *ps) {
    uint32_t tgid = ks_id(slot)->tgid;
    uint64_t cpu, user;
    int i;

    cpu = linux_cpu_of_children(ps, &user);
    for (i = 0; i < (int)ks_slots(); i++) {
        if (ks_id(i)->is_user && ks_id(i)->tgid == tgid && !ks_id(i)->is_thread &&
            vibeos_task_state((uint32_t)i) != VIBEOS_TASK_FREE) {
            ks_id(i)->kids_cpu = cpu;
            ks_id(i)->kids_ucpu = user;
            linux_events_of_children(ps, ks_id(i)->kids_ev);
            return;
        }
    }
}

/* The slot's count, every tenant's: what a new task's cpu_base is taken from. */
uint64_t linux_cpu_slot(int slot) {
    const vibeos_task_account_t *a = vibeos_account_task((uint32_t)slot);
    return a ? a->ticks : 0u;
}

/* The clocks this kernel answers for, and which of the timer table's kinds a
 * timer on each counts with; -1 for a clock it does not know. A negative id is
 * Linux's encoding of another process's CPU clock, not supported. */
static int linux_clock_kind(uint64_t clk) {
    switch ((int64_t)(int32_t)(uint32_t)clk) {
        case LINUX_CLOCK_REALTIME:
        case LINUX_CLOCK_MONOTONIC:
        case LINUX_CLOCK_BOOTTIME:
        case LINUX_CLOCK_MONOTONIC_RAW:
        case LINUX_CLOCK_REALTIME_COARSE:
        case LINUX_CLOCK_MONOTONIC_COARSE:
        case LINUX_CLOCK_REALTIME_ALARM:
        case LINUX_CLOCK_BOOTTIME_ALARM:
        case LINUX_CLOCK_TAI:
            return VIBEOS_PCLOCK_REAL;
        case LINUX_CLOCK_PROCESS_CPUTIME_ID:
            return VIBEOS_PCLOCK_PROCESS_CPU;
        case LINUX_CLOCK_THREAD_CPUTIME_ID:
            return VIBEOS_PCLOCK_THREAD_CPU;
        default:
            return -1;
    }
}

/* The clocks that tell the time of day rather than the time since boot
 * (E4-029): their readings, and absolute times given on them, are offset by
 * ks_wall_base_ticks(). TAI is not UTC on Linux either, but without a leap
 * second table it reads the same here. */
int linux_clock_is_wall(uint64_t clk) {
    switch ((int64_t)(int32_t)(uint32_t)clk) {
        case LINUX_CLOCK_REALTIME:
        case LINUX_CLOCK_REALTIME_COARSE:
        case LINUX_CLOCK_REALTIME_ALARM:
        case LINUX_CLOCK_TAI:
            return 1;
        default:
            return 0;
    }
}

/* An absolute time on clock `clk`, in that clock's ticks, as ticks since boot:
 * what every deadline here is kept in. A time before the boot is the boot. */
uint64_t linux_abs_to_boot_ticks(uint64_t clk, uint64_t t) {
    uint64_t base = linux_clock_is_wall(clk) ? ks_wall_base_ticks() : 0u;

    return t > base ? t - base : 0u;
}

/* What a clock reads now, in ticks; -1 for one it does not know. */
int64_t linux_clock_read(uint64_t clk) {
    switch (linux_clock_kind(clk)) {
        case VIBEOS_PCLOCK_REAL:
            return (int64_t)(ks_ticks() + (linux_clock_is_wall(clk) ? ks_wall_base_ticks() : 0u));
        case VIBEOS_PCLOCK_PROCESS_CPU: return (int64_t)linux_cpu_of_process(linux_my_tgid());
        case VIBEOS_PCLOCK_THREAD_CPU:  return (int64_t)linux_cpu_of_thread(ks_current());
        default:                        return -1;
    }
}

/* ---- alarm, setitimer, getitimer -------------------------------------------- */

/* alarm(): the real interval timer, in seconds, and what was left of it -
 * rounded to the nearest second and never 0 for a timer that was still armed,
 * because 0 means "there was none". */
static long linux_sys_alarm(uint64_t secs) {
    uint64_t left = 0, interval = 0, r;

    if (vibeos_ptimer_set(linux_my_tgid(), VIBEOS_PTIMER_ITIMER(LINUX_ITIMER_REAL),
                          (uint64_t)(uint32_t)secs * ks_hz(), 0, 0, ks_ticks(),
                          &left, &interval) != 0) {
        return 0;   /* the table is full; alarm cannot fail on Linux either */
    }
    r = left / ks_hz();
    if ((left % ks_hz()) * 2u >= ks_hz()) {
        r++;
    }
    return (long)(r == 0u && left != 0u ? 1u : r);
}

static long linux_sys_setitimer(uint64_t which, uint64_t new_uptr, uint64_t old_uptr) {
    linux_itimerval_t in, out;
    uint64_t left = 0, interval = 0;
    int64_t value = 0, every = 0;

    if (ks_current() < 0 || (uint32_t)which > LINUX_ITIMER_PROF) {
        return -VIBEOS_EINVAL;
    }
    if (new_uptr != 0u) {
        if (vibeos_uaccess_copy(&in, (const void *)(uintptr_t)new_uptr, sizeof(in)) != 0) {
            return -VIBEOS_EFAULT;
        }
        value = linux_ticks_of_tv(&in.it_value);
        every = linux_ticks_of_tv(&in.it_interval);
        if (value < 0 || every < 0) {
            return -VIBEOS_EINVAL;
        }
    }
    /* No new value is a disarm, as Linux has always read it. */
    if (vibeos_ptimer_set(linux_my_tgid(), VIBEOS_PTIMER_ITIMER((uint32_t)which),
                          (uint64_t)value, (uint64_t)every, 0, ks_ticks(), &left, &interval) != 0) {
        return -VIBEOS_EAGAIN;
    }
    if (old_uptr != 0u) {
        linux_tv_of(left, &out.it_value);
        linux_tv_of(interval, &out.it_interval);
        if (vibeos_uaccess_copy((void *)(uintptr_t)old_uptr, &out, sizeof(out)) != 0) {
            return -VIBEOS_EFAULT;
        }
    }
    return 0;
}

static long linux_sys_getitimer(uint64_t which, uint64_t cur_uptr) {
    linux_itimerval_t out;
    uint64_t left = 0, interval = 0;

    if (ks_current() < 0 || (uint32_t)which > LINUX_ITIMER_PROF) {
        return -VIBEOS_EINVAL;
    }
    (void)vibeos_ptimer_get(linux_my_tgid(), VIBEOS_PTIMER_ITIMER((uint32_t)which), ks_ticks(),
                            &left, &interval);
    linux_tv_of(left, &out.it_value);
    linux_tv_of(interval, &out.it_interval);
    return vibeos_uaccess_copy((void *)(uintptr_t)cur_uptr, &out, sizeof(out)) == 0 ? 0 : -VIBEOS_EFAULT;
}

/* ---- POSIX timers ------------------------------------------------------------- */

static long linux_sys_timer_create(uint64_t clk, uint64_t sev_uptr, uint64_t id_uptr) {
    linux_sigevent_t sev;
    uint32_t notify = VIBEOS_PTIMER_SIGNAL, tid = 0, signo = VIBEOS_SIGALRM;
    uint64_t value = VIBEOS_PTIMER_VALUE_IS_ID;
    int kind = linux_clock_kind(clk);
    int32_t id;

    if (ks_current() < 0 || kind < 0) {
        return -VIBEOS_EINVAL;
    }
    /* Clocks Linux keeps no timers on. */
    if ((int32_t)(uint32_t)clk == LINUX_CLOCK_MONOTONIC_RAW ||
        (int32_t)(uint32_t)clk == LINUX_CLOCK_REALTIME_COARSE ||
        (int32_t)(uint32_t)clk == LINUX_CLOCK_MONOTONIC_COARSE) {
        return -VIBEOS_EINVAL;
    }
    if (sev_uptr != 0u) {
        if (vibeos_uaccess_copy(&sev, (const void *)(uintptr_t)sev_uptr, sizeof(sev)) != 0) {
            return -VIBEOS_EFAULT;
        }
        value = sev.sigev_value;
        signo = (uint32_t)sev.sigev_signo;
        switch (sev.sigev_notify) {
            case LINUX_SIGEV_NONE:
                notify = VIBEOS_PTIMER_NONE;
                break;
            case LINUX_SIGEV_SIGNAL:
            case LINUX_SIGEV_THREAD:   /* the C library's thread; to the kernel, a signal */
                notify = VIBEOS_PTIMER_SIGNAL;
                break;
            case LINUX_SIGEV_THREAD_ID: {
                /* To one thread, which has to be one of this process's. */
                int t;
                ks_lock(ks_sched_lock(), __func__);
                t = ks_task_by_tid((uint32_t)sev.notify_tid);
                if (t >= 0 && ks_id(t)->tgid != linux_my_tgid()) {
                    t = -1;
                }
                ks_unlock(ks_sched_lock());
                if (t < 0) {
                    return -VIBEOS_EINVAL;
                }
                notify = VIBEOS_PTIMER_THREAD;
                tid = (uint32_t)sev.notify_tid;
                break;
            }
            default:
                return -VIBEOS_EINVAL;
        }
        if (notify != VIBEOS_PTIMER_NONE && (signo == 0u || signo > VIBEOS_SIG_MAX)) {
            return -VIBEOS_EINVAL;
        }
    }
    if (vibeos_ptimer_create(linux_my_tgid(), (uint32_t)kind, notify, tid,
                             ks_id(ks_current())->pid, signo, value, &id) != 0) {
        return -VIBEOS_EAGAIN;
    }
    if (linux_clock_is_wall(clk)) {
        (void)vibeos_ptimer_set_wall(linux_my_tgid(), id);
    }
    if (vibeos_uaccess_copy((void *)(uintptr_t)id_uptr, &id, sizeof(id)) != 0) {
        (void)vibeos_ptimer_delete(linux_my_tgid(), id);
        return -VIBEOS_EFAULT;
    }
    return 0;
}

static long linux_sys_timer_settime(uint64_t idarg, uint64_t flags, uint64_t new_uptr,
                                    uint64_t old_uptr) {
    int32_t id = (int32_t)(uint32_t)idarg;
    linux_itimerspec_t in, out;
    int64_t value, every;
    uint64_t left = 0, interval = 0;
    int kind;

    flags = (uint32_t)flags;   /* an int to Linux (#70) */
    if (ks_current() < 0 || id < 0 || (flags & ~(uint64_t)LINUX_TIMER_ABSTIME)) {
        return -VIBEOS_EINVAL;
    }
    if (vibeos_uaccess_copy(&in, (const void *)(uintptr_t)new_uptr, sizeof(in)) != 0) {
        return -VIBEOS_EFAULT;
    }
    value = linux_ticks_of(&in.it_value);
    every = linux_ticks_of(&in.it_interval);
    if (value < 0 || every < 0 || (kind = vibeos_ptimer_clock(linux_my_tgid(), id)) < 0) {
        return -VIBEOS_EINVAL;
    }
    /* An absolute time on a CPU clock is turned into what is left of it: those
     * timers count down what they are charged. One already past fires on the
     * next tick charged. */
    /* An absolute time on a wall clock, in boot ticks as the table keeps it. */
    if ((flags & LINUX_TIMER_ABSTIME) && kind == VIBEOS_PCLOCK_REAL && value != 0 &&
        vibeos_ptimer_wall(linux_my_tgid(), id) == 1) {
        value = (int64_t)linux_abs_to_boot_ticks(LINUX_CLOCK_REALTIME, (uint64_t)value);
        if (value == 0) {
            value = 1;   /* already past: fires on the next tick, not never */
        }
    }
    if ((flags & LINUX_TIMER_ABSTIME) && kind != VIBEOS_PCLOCK_REAL && value != 0) {
        int64_t now = kind == VIBEOS_PCLOCK_THREAD_CPU ? (int64_t)linux_cpu_of_thread(ks_current())
                                                       : (int64_t)linux_cpu_of_process(linux_my_tgid());
        value = value > now ? value - now : 1;
    }
    if (vibeos_ptimer_set(linux_my_tgid(), id, (uint64_t)value, (uint64_t)every,
                          (flags & LINUX_TIMER_ABSTIME) != 0u, ks_ticks(), &left, &interval) != 0) {
        return -VIBEOS_EINVAL;
    }
    if (old_uptr != 0u) {
        linux_ts_of(left, &out.it_value);
        linux_ts_of(interval, &out.it_interval);
        if (vibeos_uaccess_copy((void *)(uintptr_t)old_uptr, &out, sizeof(out)) != 0) {
            return -VIBEOS_EFAULT;
        }
    }
    return 0;
}

static long linux_sys_timer_gettime(uint64_t idarg, uint64_t cur_uptr) {
    int32_t id = (int32_t)(uint32_t)idarg;
    linux_itimerspec_t out;
    uint64_t left = 0, interval = 0;

    if (ks_current() < 0 || id < 0 ||
        vibeos_ptimer_get(linux_my_tgid(), id, ks_ticks(), &left, &interval) != 0) {
        return -VIBEOS_EINVAL;
    }
    linux_ts_of(left, &out.it_value);
    linux_ts_of(interval, &out.it_interval);
    return vibeos_uaccess_copy((void *)(uintptr_t)cur_uptr, &out, sizeof(out)) == 0 ? 0 : -VIBEOS_EFAULT;
}

static long linux_sys_timer_getoverrun(uint64_t idarg) {
    int32_t id = (int32_t)(uint32_t)idarg;
    int r;

    if (ks_current() < 0 || id < 0 || (r = vibeos_ptimer_overrun(linux_my_tgid(), id)) < 0) {
        return -VIBEOS_EINVAL;
    }
    return r;
}

static long linux_sys_timer_delete(uint64_t idarg) {
    int32_t id = (int32_t)(uint32_t)idarg;

    if (ks_current() < 0 || id < 0 || vibeos_ptimer_delete(linux_my_tgid(), id) != 0) {
        return -VIBEOS_EINVAL;
    }
    return 0;
}

/* ---- the clocks -------------------------------------------------------------- */

static long linux_sys_clock_getres(uint64_t clk, uint64_t res_uptr) {
    linux_timespec_t res;

    if (linux_clock_kind(clk) < 0) {
        return -VIBEOS_EINVAL;
    }
    if (res_uptr == 0u) {
        return 0;
    }
    res.tv_sec = 0;
    res.tv_nsec = (int64_t)(1000000000ull / ks_hz());   /* one tick: what the clock can tell */
    return vibeos_uaccess_copy((void *)(uintptr_t)res_uptr, &res, sizeof(res)) == 0 ? 0 : -VIBEOS_EFAULT;
}

static long linux_sys_gettimeofday(uint64_t tv_uptr, uint64_t tz_uptr) {
    linux_timeval_t tv;
    linux_timezone_t tz;

    if (tv_uptr != 0u) {
        linux_tv_of(ks_ticks() + ks_wall_base_ticks(), &tv);   /* the time of day, as time() and CLOCK_REALTIME (M-157) */
        if (vibeos_uaccess_copy((void *)(uintptr_t)tv_uptr, &tv, sizeof(tv)) != 0) {
            return -VIBEOS_EFAULT;
        }
    }
    if (tz_uptr != 0u) {
        tz.tz_minuteswest = 0;
        tz.tz_dsttime = 0;
        if (vibeos_uaccess_copy((void *)(uintptr_t)tz_uptr, &tz, sizeof(tz)) != 0) {
            return -VIBEOS_EFAULT;
        }
    }
    return 0;
}

/* times(): in USER_HZ, which is 100 on every Linux - a program divides by
 * sysconf(_SC_CLK_TCK), and the C library answers 100 without asking. */
static uint64_t linux_user_hz(uint64_t ticks) {
    return ticks * 100u / ks_hz();
}

static long linux_sys_times(uint64_t buf_uptr) {
    linux_tms_t t;
    const vibeos_procstate_t *ps;
    uint64_t cpu, user;

    if (ks_current() < 0) {
        return -VIBEOS_EINVAL;
    }
    if (buf_uptr != 0u) {
        ps = ks_ps(ks_current());
        cpu = linux_cpu_of_process(linux_my_tgid());
        user = linux_ucpu_of_process(linux_my_tgid(), cpu);
        t.tms_utime = (int64_t)linux_user_hz(user);
        t.tms_stime = (int64_t)linux_user_hz(cpu - user);
        cpu = linux_cpu_of_children(ps, &user);
        t.tms_cutime = (int64_t)linux_user_hz(user);
        t.tms_cstime = (int64_t)linux_user_hz(cpu - user);
        if (vibeos_uaccess_copy((void *)(uintptr_t)buf_uptr, &t, sizeof(t)) != 0) {
            return -VIBEOS_EFAULT;
        }
    }
    return (long)linux_user_hz(ks_ticks());
}

/* ---- the clock's discipline: read, never set ----------------------------------- */

/* adjtimex's answer for a clock nothing disciplines: no offset, no frequency
 * correction, the largest error Linux reports (NTP_PHASE_LIMIT) and
 * STA_UNSYNC, which makes the call's return TIME_ERROR - what a Linux machine
 * with no NTP daemon says too. The time is the realtime clock's. */
static void linux_timex_now(linux_timex_t *tx) {
    uint32_t i;

    for (i = 0; i < sizeof(*tx); i++) {
        ((unsigned char *)tx)[i] = 0;
    }
    tx->maxerror = 16000000;
    tx->esterror = 16000000;
    tx->status = LINUX_STA_UNSYNC;
    tx->constant = 2;
    tx->precision = 1;
    tx->tolerance = 32768000;   /* 500 ppm, scaled by 2^16: Linux's MAXFREQ_SCALED >> 16 */
    linux_tv_of(ks_ticks() + ks_wall_base_ticks(), &tx->time);   /* the realtime clock's, as it says (M-157) */
    tx->tick = 1000000 / 100;   /* microseconds per USER_HZ tick */
}

/* adjtimex(tx), and clock_adjtime on the realtime clock: modes 0 - or
 * ADJ_OFFSET_SS_READ, also a read - hand back the state; anything else sets,
 * and setting the clock is refused here as clock_settime is (the registry's
 * EPERM: the clock is the timer's uptime and there is nothing to set it
 * from). */
static long linux_sys_adjtimex(uint64_t tx_uptr) {
    linux_timex_t tx;

    if (vibeos_uaccess_copy(&tx, (const void *)(uintptr_t)tx_uptr, sizeof(tx)) != 0) {
        return -VIBEOS_EFAULT;
    }
    /* adjtime()'s form is the adjtime bit with ADJ_OFFSET (uapi's
     * ADJ_OFFSET_SINGLESHOT is the two together), and Linux refuses the bit
     * without ADJ_OFFSET as EINVAL before it asks who is asking (LTP's
     * adjtimex03 sends 0x8000 alone). */
    {
        const uint32_t adjtime_bit = LINUX_ADJ_OFFSET_SINGLESHOT & ~LINUX_ADJ_OFFSET;

        if ((tx.modes & adjtime_bit) && !(tx.modes & LINUX_ADJ_OFFSET)) {
            return -VIBEOS_EINVAL;
        }
    }
    if (tx.modes != 0u && tx.modes != LINUX_ADJ_OFFSET_SS_READ) {
        return -VIBEOS_EPERM;
    }
    linux_timex_now(&tx);
    if (vibeos_uaccess_copy((void *)(uintptr_t)tx_uptr, &tx, sizeof(tx)) != 0) {
        return -VIBEOS_EFAULT;
    }
    return LINUX_TIME_ERROR;
}

/* clock_adjtime(clk, tx): the realtime clock is adjtimex's; a clock that
 * exists and cannot be adjusted is EOPNOTSUPP, one that does not EINVAL. */
static long linux_sys_clock_adjtime(uint64_t clk, uint64_t tx_uptr) {
    if (VIBEOS_ARG_INT(clk) == LINUX_CLOCK_REALTIME) {
        return linux_sys_adjtimex(tx_uptr);
    }
    return linux_clock_read(clk) >= 0 ? -VIBEOS_EOPNOTSUPP : -VIBEOS_EINVAL;
}

/* settimeofday(tv, tz): what it was given is read and judged as Linux judges
 * it - EFAULT, then EINVAL for a time that is not one - and the setting is
 * refused, as clock_settime's is. Nothing to set is nothing refused, for the
 * superuser; anybody else may not ask (CAP_SYS_TIME). */
static long linux_sys_settimeofday(uint64_t tv_uptr, uint64_t tz_uptr) {
    linux_timeval_t tv;
    linux_timezone_t tz;
    vibeos_cred_t me;

    if (tv_uptr != 0u) {
        if (vibeos_uaccess_copy(&tv, (const void *)(uintptr_t)tv_uptr, sizeof(tv)) != 0) {
            return -VIBEOS_EFAULT;
        }
        if (tv.tv_sec < 0 || tv.tv_usec < 0 || tv.tv_usec >= 1000000) {
            return -VIBEOS_EINVAL;
        }
    }
    if (tz_uptr != 0u && vibeos_uaccess_copy(&tz, (const void *)(uintptr_t)tz_uptr, sizeof(tz)) != 0) {
        return -VIBEOS_EFAULT;
    }
    linux_cred(&me);
    if (me.euid != 0u || tv_uptr != 0u || tz_uptr != 0u) {
        return -VIBEOS_EPERM;
    }
    return 0;
}

/* restart_syscall(): Linux's way back into a call a signal cut short when the
 * call left a restart block behind (nanosleep, futex, poll). Nothing here leaves
 * one - a cut-short call is started again from its own arguments, or ends in
 * EINTR - so this is Linux's answer when there is no block: EINTR. */
static long linux_sys_restart_syscall(void) {
    return -VIBEOS_EINTR;
}

/* ---- the syscalls this file implements ----------------------------------------- */
#define LINUX_TIMER_SYSCALLS(X) \
    X(159, adjtimex,         ADJTIMEX,      PTRS(OUT(0, sizeof(linux_timex_t))), linux_sys_adjtimex(ARG(0))) \
    X(305, clock_adjtime,    ADJTIMEX,      PTRS(OUT(1, sizeof(linux_timex_t))), linux_sys_clock_adjtime(ARG(0), ARG(1))) \
    X(164, settimeofday,     SETTIMEOFDAY,  PTRS(IN_OPT(0, sizeof(linux_timeval_t)), IN_OPT(1, sizeof(linux_timezone_t))), linux_sys_settimeofday(ARG(0), ARG(1))) \
    X(219, restart_syscall,  RESTART,       NOPTR, linux_sys_restart_syscall()) \
    X(37,  alarm,            ALARM,         NOPTR, linux_sys_alarm(ARG(0))) \
    X(38,  setitimer,        ITIMER_SET,    PTRS(IN_OPT(1, sizeof(linux_itimerval_t)), OUT_OPT(2, sizeof(linux_itimerval_t))), linux_sys_setitimer(ARG(0), ARG(1), ARG(2))) \
    X(36,  getitimer,        ITIMER_GET,    PTRS(OUT(1, sizeof(linux_itimerval_t))), linux_sys_getitimer(ARG(0), ARG(1))) \
    X(222, timer_create,     TIMER_CREATE,  PTRS(IN_OPT(1, sizeof(linux_sigevent_t)), OUT(2, 4)), linux_sys_timer_create(ARG(0), ARG(1), ARG(2))) \
    X(223, timer_settime,    TIMER_SET,     PTRS(IN(2, sizeof(linux_itimerspec_t)), OUT_OPT(3, sizeof(linux_itimerspec_t))), linux_sys_timer_settime(ARG(0), ARG(1), ARG(2), ARG(3))) \
    X(224, timer_gettime,    TIMER_GET,     PTRS(OUT(1, sizeof(linux_itimerspec_t))), linux_sys_timer_gettime(ARG(0), ARG(1))) \
    X(225, timer_getoverrun, TIMER_OVERRUN, NOPTR, linux_sys_timer_getoverrun(ARG(0))) \
    X(226, timer_delete,     TIMER_DELETE,  NOPTR, linux_sys_timer_delete(ARG(0))) \
    X(229, clock_getres,     CLOCK_GETRES,  PTRS(OUT_OPT(1, sizeof(linux_timespec_t))), linux_sys_clock_getres(ARG(0), ARG(1))) \
    X(96,  gettimeofday,     GETTIMEOFDAY,  PTRS(OUT_OPT(0, sizeof(linux_timeval_t)), OUT_OPT(1, sizeof(linux_timezone_t))), linux_sys_gettimeofday(ARG(0), ARG(1))) \
    X(100, times,            TIMES,         PTRS(OUT_OPT(0, sizeof(linux_tms_t))), linux_sys_times(ARG(0)))

LINUX_DEFINE_SYSCALLS(timer, LINUX_TIMER_SYSCALLS)
