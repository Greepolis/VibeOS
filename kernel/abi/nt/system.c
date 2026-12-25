/* SPDX-License-Identifier: GPL-3.0-or-later */
/* NT personality: the system services of W1 (docs/abi/windows.md).
 *
 * The time, the performance counter, and SystemBasicInformation - what a
 * process's start and a C runtime ask before main. Every one is read from the
 * kernel's own clock and memory accounting, the same numbers Linux's
 * clock_gettime and sysinfo report, so a program on either personality sees one
 * machine. */

#include "nt_internal.h"
#include "vibeos/mm_stats.h"
#include "vibeos/random.h"

/* The clock in 100-ns units, the unit of every NT time. It advances a tick at a
 * time, as Linux's clocks do here: a resolution the timer has, not one it
 * pretends to. */
static uint64_t nt_now_100ns(void) {
    return ks_ticks() * (VIBEOS_NT_PERF_FREQUENCY / (uint64_t)ks_hz());
}

/* A tick since boot as a FILETIME: 100 ns since 1601, by the wall clock. */
uint64_t nt_ticks_to_filetime(uint64_t ticks) {
    return VIBEOS_NT_EPOCH_DELTA +
           (ticks + ks_wall_base_ticks()) * (VIBEOS_NT_PERF_FREQUENCY / (uint64_t)ks_hz());
}

uint64_t nt_ticks_to_100ns(uint64_t ticks) {
    return ticks * (VIBEOS_NT_PERF_FREQUENCY / (uint64_t)ks_hz());
}

static long nt_put64(uint64_t uptr, uint64_t v) {
    return nt_copy_out(uptr, &v, sizeof(v)) == 0
               ? NT_STATUS(VIBEOS_STATUS_SUCCESS)
               : NT_STATUS(VIBEOS_STATUS_ACCESS_VIOLATION);
}

/* NtQuerySystemTime(SystemTime): 100-ns intervals since 1601. The kernel's
 * realtime clock - the CMOS clock read at boot plus the ticks since (E4-029) -
 * moved to Windows' epoch, so the two personalities agree to the tick about
 * what time it is. The performance counter below stays time since boot. */
static long nt_query_system_time(uint64_t out) {
    return nt_put64(out, nt_ticks_to_filetime(ks_ticks()));
}

/* NtQueryPerformanceCounter(Counter, Frequency): a counter that never goes
 * backwards and the rate it runs at, 10 MHz - Windows' own rate on current
 * machines, and this clock's unit. The frequency pointer may be null. */
static long nt_query_performance_counter(uint64_t counter, uint64_t freq) {
    long st = nt_put64(counter, nt_now_100ns());

    if (st == NT_STATUS(VIBEOS_STATUS_SUCCESS) && freq != 0u) {
        st = nt_put64(freq, VIBEOS_NT_PERF_FREQUENCY);
    }
    return st;
}

/* The private random class: Length bytes from the pool, a chunk at a time so
 * that nothing large sits on the kernel stack. The pool never makes a caller
 * wait - ProcessPrng cannot fail and has no way to say "not yet" - which is
 * /dev/urandom's contract, not /dev/random's. */
static long nt_random(uint64_t buf, uint32_t len, uint64_t ret_len) {
    uint8_t chunk[256];
    uint32_t done = 0;

    if (len > VIBEOS_NT_RANDOM_MAX) {
        return NT_STATUS(VIBEOS_STATUS_INVALID_PARAMETER);
    }
    while (done < len) {
        uint32_t n = len - done < sizeof(chunk) ? len - done : (uint32_t)sizeof(chunk);

        vibeos_random_read(chunk, n);
        if (nt_copy_out(buf + done, chunk, n) != 0) {
            return NT_STATUS(VIBEOS_STATUS_ACCESS_VIOLATION);
        }
        done += n;
        ks_breathe();
    }
    if (ret_len != 0u && nt_copy_out(ret_len, &done, sizeof(done)) != 0) {
        return NT_STATUS(VIBEOS_STATUS_ACCESS_VIOLATION);
    }
    return NT_STATUS(VIBEOS_STATUS_SUCCESS);
}

/* SystemPerformanceInformation: the pages free and the pages in use. The I/O,
 * cache and pool counters after them are zero - nothing here counts them. */
static long nt_system_performance(uint64_t buf, uint32_t len, uint64_t ret_len) {
    uint8_t b[VIBEOS_NT_SYSTEM_PERFORMANCE_SIZE];
    const vibeos_mm_stats_t *st = vibeos_mm_stats();
    uint32_t i, got = sizeof(b);

    if (len < sizeof(b)) {
        return NT_STATUS(VIBEOS_STATUS_INFO_LENGTH_MISMATCH);
    }
    for (i = 0; i < sizeof(b); i++) {
        b[i] = 0;
    }
    *(uint32_t *)(void *)(b + VIBEOS_NT_SPI_AVAILABLE_PAGES) = (uint32_t)st->frames_free;
    *(uint32_t *)(void *)(b + VIBEOS_NT_SPI_COMMITTED_PAGES) = (uint32_t)(st->frames_total - st->frames_free);
    *(uint32_t *)(void *)(b + VIBEOS_NT_SPI_COMMIT_LIMIT) = (uint32_t)st->frames_total;
    if (nt_copy_out(buf, b, sizeof(b)) != 0 || (ret_len != 0u && nt_copy_out(ret_len, &got, sizeof(got)) != 0)) {
        return NT_STATUS(VIBEOS_STATUS_ACCESS_VIOLATION);
    }
    return NT_STATUS(VIBEOS_STATUS_SUCCESS);
}

/* The live user task with the smallest id above `after` - of the process `tgid`,
 * or of any when that is 0, and then `after` is a process's id - or -1. Slots
 * are used again, so their order is no order: a program is told the threads in
 * the order they were made. Under the scheduler's lock. */
static int next_task(uint32_t tgid, uint32_t after) {
    uint32_t i, best = 0xFFFFFFFFu;
    int found = -1;

    for (i = 0; i < ks_slots(); i++) {
        const vibeos_task_t *t = ks_id((int)i);
        const vibeos_task_state_t s = vibeos_task_state(i);
        const uint32_t id = tgid ? t->pid : t->tgid;

        if (!t->is_user || s == VIBEOS_TASK_FREE || s == VIBEOS_TASK_SETUP || s == VIBEOS_TASK_ZOMBIE ||
            (tgid != 0u && t->tgid != tgid) || id <= after) {
            continue;
        }
        /* Of a process, the thread it began with if that is still there: it
         * is the one that keeps the process's whole time. */
        if (id < best || (id == best && t->pid == t->tgid)) {
            best = id;
            found = (int)i;
        }
    }
    return found;
}

static void si_put(uint8_t *b, uint32_t at, uint64_t v, uint32_t n) {
    uint32_t i;

    for (i = 0; i < n; i++) {
        b[at + i] = (uint8_t)(v >> (8u * i));
    }
}

static void si_zero(uint8_t *b, uint32_t n) {
    while (n--) {
        *b++ = 0;
    }
}

/* One thread of process `pid`, the next after `*tid`: its record in `b`, and
 * its id. 0 when there is none. */
static int system_thread(uint32_t pid, uint32_t *tid, uint8_t *b) {
    uint64_t all, user = 0;
    int s;

    si_zero(b, VIBEOS_NT_STHREAD_SIZE);
    ks_lock(ks_sched_lock(), __func__);
    s = next_task(pid, *tid);
    if (s >= 0) {
        *tid = ks_id(s)->pid;
        all = vibeos_linux_cpu(s, 0, &user);
        si_put(b, VIBEOS_NT_STHREAD_KERNEL_TIME, nt_ticks_to_100ns(all - user), 8u);
        si_put(b, VIBEOS_NT_STHREAD_USER_TIME, nt_ticks_to_100ns(user), 8u);
        si_put(b, VIBEOS_NT_STHREAD_CREATED, nt_ticks_to_filetime(ks_id(s)->start_tick), 8u);
        si_put(b, VIBEOS_NT_STHREAD_PID, pid, 8u);
        si_put(b, VIBEOS_NT_STHREAD_TID, *tid, 8u);
        si_put(b, VIBEOS_NT_STHREAD_PRIORITY, 8u, 4u);
        si_put(b, VIBEOS_NT_STHREAD_BASE_PRIORITY, 8u, 4u);
        si_put(b, VIBEOS_NT_STHREAD_STATE, ks_id(s)->sleeping ? 5u : 2u, 4u);
    }
    ks_unlock(ks_sched_lock());
    return s >= 0;
}

/* SystemProcessInformation: every user process - Linux's too, there is one
 * table - with its threads after it and its name after those. Each record is
 * read under the lock and written without it, so what comes back is one
 * process at a time and not one instant of the whole machine, as on Windows.
 * The length needed is always told, and nothing is written past the one given.
 * Memory, handle and I/O counts are zero: nothing here counts them. */
static long nt_system_processes(uint64_t buf, uint32_t len, uint64_t ret_len) {
    uint8_t b[VIBEOS_NT_SPROC_SIZE], name[2u * 64u + 2u];
    uint32_t need = 0, pid = 0, last = 0xFFFFFFFFu, tid;
    int s, bad = 0;

    for (;;) {
        char exe[VIBEOS_PATH_MAX];
        uint32_t i, from = 0, threads = 0, units, at = need;
        uint64_t all, user = 0;

        si_zero(b, sizeof(b));
        ks_lock(ks_sched_lock(), __func__);
        s = next_task(0, pid);
        if (s >= 0) {
            const char *path = ks_image(s)->exe_path;

            pid = ks_id(s)->tgid;
            all = vibeos_linux_cpu(s, 1, &user);
            si_put(b, VIBEOS_NT_SPROC_CREATED, nt_ticks_to_filetime(ks_id(s)->start_tick), 8u);
            si_put(b, VIBEOS_NT_SPROC_USER_TIME, nt_ticks_to_100ns(user), 8u);
            si_put(b, VIBEOS_NT_SPROC_KERNEL_TIME, nt_ticks_to_100ns(all - user), 8u);
            si_put(b, VIBEOS_NT_SPROC_PRIORITY, 8u, 4u);
            si_put(b, VIBEOS_NT_SPROC_PID, pid, 8u);
            si_put(b, VIBEOS_NT_SPROC_PARENT, ks_id(s)->ppid, 8u);
            for (i = 0; i + 1u < sizeof(exe) && path[i]; i++) {
                from = path[i] == '/' ? i + 1u : from;
                exe[i] = path[i];
            }
            exe[i] = 0;
        }
        ks_unlock(ks_sched_lock());
        if (s < 0) {
            break;
        }
        need += VIBEOS_NT_SPROC_SIZE;
        for (tid = 0;; threads++) {
            uint8_t t[VIBEOS_NT_STHREAD_SIZE];

            if (!system_thread(pid, &tid, t)) {
                break;
            }
            bad |= need + sizeof(t) <= len && nt_copy_out(buf + need, t, sizeof(t)) != 0;
            need += (uint32_t)sizeof(t);
        }
        si_zero(name, sizeof(name));
        units = nt_utf16_put(exe + from, name, 0, sizeof(name) - 2u);
        units = units < 64u ? units : 64u;
        if (units != 0u) {
            si_put(b, VIBEOS_NT_SPROC_NAME, units * 2u, 2u);
            si_put(b, VIBEOS_NT_SPROC_NAME + 2u, units * 2u + 2u, 2u);
            si_put(b, VIBEOS_NT_SPROC_NAME + 8u, buf + need, 8u);
        }
        i = (units * 2u + 2u + 7u) & ~7u;
        bad |= need + i <= len && nt_copy_out(buf + need, name, units * 2u + 2u) != 0;
        need += i;
        si_put(b, VIBEOS_NT_SPROC_THREADS, threads, 4u);
        bad |= need <= len && nt_copy_out(buf + at, b, sizeof(b)) != 0;
        if (last != 0xFFFFFFFFu && need <= len) {
            const uint32_t next = at - last;

            bad |= nt_copy_out(buf + last + VIBEOS_NT_SPROC_NEXT, &next, sizeof(next)) != 0;
        }
        last = at;
        ks_breathe();
    }
    if (ret_len != 0u && nt_copy_out(ret_len, &need, sizeof(need)) != 0) {
        bad = 1;
    }
    return NT_STATUS(bad ? VIBEOS_STATUS_ACCESS_VIOLATION :
                     need > len ? VIBEOS_STATUS_INFO_LENGTH_MISMATCH : VIBEOS_STATUS_SUCCESS);
}

/* NtQuerySystemInformation(Class, Buffer, Length, ReturnLength). W1 answers
 * SystemBasicInformation, and the classes above; any other class is STATUS_INVALID_INFO_CLASS, and a
 * length other than the structure's STATUS_INFO_LENGTH_MISMATCH with nothing
 * written. The user address range is Windows' own until W3 decides where an NT
 * process's allocations go. */
static long nt_query_system_information(uint64_t cls, uint64_t buf, uint64_t len,
                                        uint64_t ret_len) {
    vibeos_nt_system_basic_t sbi;
    const vibeos_mm_stats_t *st = vibeos_mm_stats();
    uint32_t got = (uint32_t)sizeof(sbi);
    uint32_t mask = ks_cpus_online_mask();
    uint32_t i, n = 0;

    if ((uint32_t)cls == VIBEOS_NT_SYSTEM_VIBEOS_RANDOM) {
        return nt_random(buf, (uint32_t)len, ret_len);
    }
    if ((uint32_t)cls == VIBEOS_NT_SYSTEM_PERFORMANCE_INFORMATION) {
        return nt_system_performance(buf, (uint32_t)len, ret_len);
    }
    if ((uint32_t)cls == VIBEOS_NT_SYSTEM_PROCESS_INFORMATION) {
        return nt_system_processes(buf, (uint32_t)len, ret_len);
    }
    if ((uint32_t)cls != VIBEOS_NT_SYSTEM_BASIC_INFORMATION) {
        return NT_STATUS(VIBEOS_STATUS_INVALID_INFO_CLASS);
    }
    if ((uint32_t)len != sizeof(sbi)) {
        return NT_STATUS(VIBEOS_STATUS_INFO_LENGTH_MISMATCH);
    }
    for (i = 0; i < sizeof(sbi); i++) {
        ((uint8_t *)&sbi)[i] = 0;
    }
    for (i = 0; i < 32u; i++) {
        n += (mask >> i) & 1u;
    }
    sbi.timer_resolution = (uint32_t)(VIBEOS_NT_PERF_FREQUENCY / (uint64_t)ks_hz());
    sbi.page_size = 4096u;
    sbi.physical_pages = (uint32_t)st->frames_total;
    sbi.lowest_physical_page = 1u;
    sbi.highest_physical_page = (uint32_t)st->frames_total;
    sbi.allocation_granularity = 0x10000u;
    sbi.minimum_user_address = 0x10000u;
    sbi.maximum_user_address = VIBEOS_NT_MAX_USER_ADDRESS;
    sbi.active_processors_mask = mask;
    sbi.processors = (uint8_t)n;
    if (nt_copy_out(buf, &sbi, sizeof(sbi)) != 0) {
        return NT_STATUS(VIBEOS_STATUS_ACCESS_VIOLATION);
    }
    if (ret_len != 0u &&
        nt_copy_out(ret_len, &got, sizeof(got)) != 0) {
        return NT_STATUS(VIBEOS_STATUS_ACCESS_VIOLATION);
    }
    return NT_STATUS(VIBEOS_STATUS_SUCCESS);
}

#define NT_SYSTEM_SERVICES(X) \
    X(VIBEOS_NT_NR_NtQuerySystemTime, NtQuerySystemTime, CLOCK_GETTIME, \
      PTRS(OUT(0, 8)), nt_query_system_time(ARG(0))) \
    X(VIBEOS_NT_NR_NtQueryPerformanceCounter, NtQueryPerformanceCounter, CLOCK_GETTIME, \
      PTRS(OUT(0, 8), OUT_OPT(1, 8)), nt_query_performance_counter(ARG(0), ARG(1))) \
    X(VIBEOS_NT_NR_NtQuerySystemInformation, NtQuerySystemInformation, SYSINFO, \
      PTRS(NT_OUT_BUF(1, 2), OUT_OPT(3, 4)), \
      nt_query_system_information(NT_ARG32(0), ARG(1), NT_ARG32(2), ARG(3)))

NT_DEFINE_SERVICES(system, NT_SYSTEM_SERVICES)
