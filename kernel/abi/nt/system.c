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

/* NtQuerySystemInformation(Class, Buffer, Length, ReturnLength). W1 answers
 * SystemBasicInformation, and the class above; any other class is STATUS_INVALID_INFO_CLASS, and a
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
