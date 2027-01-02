/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Host tests for the NT personality (docs/abi/windows.md W1).
 *
 * The registry against nt_services.def, the dispatcher's three kinds of no,
 * Windows' calling convention for the arguments past the fourth, the W1
 * services as a program sees them, and the blocks a process starts with - all
 * on tests/kernel/ksvc_fake.c, as the Linux handlers are tested. */

#include <stdio.h>
#include <string.h>

#include "ksvc_fake.h"
#include "vibeos/abi_nt.h"
#include "vibeos/abi_linux.h"
#include "vibeos/linux_exports.h"
#include "vibeos/nt_layout.h"
#include "vibeos/ksvc.h"
#include "vibeos/filelock.h"
#include "vibeos/fileops.h"
#include "vibeos/sockops.h"
#include "vibeos/pipe.h"
#include "vibeos/ntreg.h"
#include "vibeos/vfs.h"
#include "vibeos/umem.h"

int test_nt_abi(void);

int nt_apc_pending(int slot);   /* kernel/abi/nt/apc.c */

static int g_fail;

static void expect(int cond, const char *what) {
    if (!cond) {
        printf("FAIL:nt_abi %s\n", what);
        g_fail = 1;
    }
}

#define ST(s) ((long)(uint32_t)(s))

extern int g_kf_aspace_pins;   /* ksvc_fake.c: address spaces held for a call */
extern int g_kf_lock_reentry;  /* ksvc_fake.c: a preemptible lock taken again by its holder */

static long nt(uint64_t nr, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3,
               kf_outcome_t *out) {
    return kf_call(nt_syscall, nr, a0, a1, a2, a3, 0, 0, out);
}

static int fresh(uint32_t pid) {
    int slot;

    kf_reset();
    vibeos_linux_abi_init();
    vibeos_nt_abi_init();
    slot = kf_spawn(pid, pid);
    kf_set_current(slot);
    return slot;
}

/* The arguments past the fourth, where Windows' convention leaves them: a
 * stack whose pointer the call arrives with, the fifth at sp + 0x28. */
static uint64_t stack_args_(const uint64_t *rest, uint32_t n) {
    uint64_t sp = kf_ualloc(0x28u + 8u * 16u);
    uint32_t i;

    for (i = 0; i < n; i++) {
        *(uint64_t *)kf_uptr(sp + 0x28u + 8u * i) = rest[i];
    }
    return sp;
}

/* `rest` is always an array, and asking for more of it than it holds is a
 * compile error: two helpers declared six and passed seven, and only the CI's
 * sanitizer build saw the read past the end, for a week. */
#define stack_args(rest, n)                                                              \
    (stack_args_((rest), (n)) +                                                          \
     0u * sizeof(char[(n) <= sizeof(rest) / sizeof((rest)[0]) ? 1 : -1]))

static long valloc(uint64_t *base, uint64_t *size, uint64_t zero, uint32_t type, uint32_t prot);
static long vfree(uint64_t *base, uint64_t *size, uint32_t type);
static long vprotect(uint64_t base, uint64_t size, uint32_t protect, uint32_t *old);

/* NtGetWriteWatch of `size` at `base`: its status, the pages in `list` and
 * their number in `n`, which says how many are asked for. */
static long watch(uint32_t flags, uint64_t base, uint64_t size, uint64_t *list, uint64_t *n) {
    const uint64_t at = kf_ualloc(41u * 8u + 16u), cu = at + 41u * 8u, pu = cu + 8u;
    uint64_t rest[3];
    long st;

    memset(kf_uptr(at), 0, 41u * 8u + 16u);
    *(uint64_t *)kf_uptr(cu) = *n;
    rest[0] = at;
    rest[1] = cu;
    rest[2] = pu;
    kf_next_sp(stack_args(rest, 3));
    st = nt(VIBEOS_NT_NR_NtGetWriteWatch, VIBEOS_NT_CURRENT_PROCESS, flags, base, size, 0);
    memcpy(list, kf_uptr(at), 41u * 8u);
    *n = *(uint64_t *)kf_uptr(cu);
    return *(uint32_t *)kf_uptr(pu) == 0x1000u ? st : -1;
}

static void store(uint64_t va) {
    const uint8_t b = 7;

    expect(kf_poke(va, &b, 1) == 0, "a store into the watched memory");
}

/* The pages written since they were last asked about (WO-002). */
static void t_write_watch(void) {
    const uint32_t type = VIBEOS_NT_MEM_RESERVE | VIBEOS_NT_MEM_COMMIT | VIBEOS_NT_MEM_WRITE_WATCH;
    uint64_t b = 0, z = 0x40000u, list[41], n = 41, plain = 0, pz = 0x1000u, i;
    uint32_t old = 0;

    expect(valloc(&b, &z, 0, type, VIBEOS_NT_PAGE_READWRITE) == ST(VIBEOS_STATUS_SUCCESS) &&
               watch(0, b, z, list, &n) == ST(VIBEOS_STATUS_SUCCESS) && n == 0u, "nothing is written yet");
    store(b + 0x1001u);
    store(b + 0x4008u);
    n = 41;
    expect(watch(0, b, z, list, &n) == ST(VIBEOS_STATUS_SUCCESS) && n == 2u && list[0] == b + 0x1000u &&
               list[1] == b + 0x4000u, "the two pages stored into, in order");
    n = 41;
    expect(watch(0, b + 0x3000u, 0x1001u, list, &n) == ST(VIBEOS_STATUS_SUCCESS) && n == 1u && list[0] == b + 0x4000u,
           "of the pages asked about, a byte of one is the page");
    n = 1;
    expect(watch(1, b, z, list, &n) == ST(VIBEOS_STATUS_SUCCESS) && n == 1u && list[0] == b + 0x1000u &&
               (n = 41, watch(0, b, z, list, &n)) == ST(VIBEOS_STATUS_SUCCESS) && n == 1u && list[0] == b + 0x4000u,
           "told and forgotten: only the one there was room for");
    expect(vprotect(b, z, VIBEOS_NT_PAGE_READONLY, &old) == ST(VIBEOS_STATUS_SUCCESS) &&
               vprotect(b, z, VIBEOS_NT_PAGE_READWRITE, &old) == ST(VIBEOS_STATUS_SUCCESS) &&
               (n = 41, watch(0, b, z, list, &n)) == ST(VIBEOS_STATUS_SUCCESS) && n == 1u,
           "a protection changed is no store, and hides none");
    expect(nt(VIBEOS_NT_NR_NtResetWriteWatch, VIBEOS_NT_CURRENT_PROCESS, b, z, 0, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
               (n = 41, watch(0, b, z, list, &n)) == ST(VIBEOS_STATUS_SUCCESS) && n == 0u, "all forgotten");
    for (i = 0; i < 40u; i++) {
        store(b + i * 0x1000u);
    }
    n = 41;
    expect(watch(1, b, z, list, &n) == ST(VIBEOS_STATUS_SUCCESS) && n == 40u && list[0] == b &&
               list[39] == b + 0x27000u && (n = 41, watch(0, b, z, list, &n)) == ST(VIBEOS_STATUS_SUCCESS) && n == 0u,
           "more than are gathered at a time");
    n = 0;
    expect(watch(0, b, z, list, &n) == ST(VIBEOS_STATUS_INVALID_PARAMETER) &&
               (n = 9, watch(2, b, z, list, &n)) == ST(VIBEOS_STATUS_INVALID_PARAMETER) &&
               (n = 9, watch(0, b, 0, list, &n)) == ST(VIBEOS_STATUS_INVALID_PARAMETER) &&
               (n = 9, watch(0, b, z + 1u, list, &n)) == ST(VIBEOS_STATUS_INVALID_PARAMETER),
           "none asked for, a flag there is not, no page, one past the end");
    expect(valloc(&plain, &pz, 0, VIBEOS_NT_MEM_COMMIT, VIBEOS_NT_PAGE_READWRITE) == ST(VIBEOS_STATUS_SUCCESS) &&
               (n = 9, watch(0, plain, pz, list, &n)) == ST(VIBEOS_STATUS_INVALID_PARAMETER) &&
               nt(VIBEOS_NT_NR_NtResetWriteWatch, VIBEOS_NT_CURRENT_PROCESS, plain, pz, 0, 0) ==
                   ST(VIBEOS_STATUS_INVALID_PARAMETER), "memory nobody asked to watch");
    pz = 0;
    (void)vfree(&plain, &pz, VIBEOS_NT_MEM_RELEASE);
    z = 0;
    (void)vfree(&b, &z, VIBEOS_NT_MEM_RELEASE);
}

static long open_file(uint64_t *h, uint32_t access, const char *nt_path);
static long rw_file(int write, uint64_t h, uint64_t event, uint64_t buf, uint32_t len, const uint64_t *offset,
                    uint64_t *count);

/* A read's buffer is written as far as a watch is concerned, all of it. */
static void t_write_watch_read(void) {
    const uint32_t type = VIBEOS_NT_MEM_RESERVE | VIBEOS_NT_MEM_COMMIT | VIBEOS_NT_MEM_WRITE_WATCH;
    uint64_t b = 0, z = 0x5000u, list[41], n = 41, fh = 0, got = 0, i;

    fresh(44);
    kf_fs_add("/win", 0, 0, 1);
    kf_fs_add("/win/few.txt", "few", 3, 0);
    expect(valloc(&b, &z, 0, type, VIBEOS_NT_PAGE_READWRITE) == ST(VIBEOS_STATUS_SUCCESS) &&
               open_file(&fh, 0x00120089u, "\\??\\C:\\win\\few.txt") == ST(VIBEOS_STATUS_SUCCESS),
           "watched memory and a short file");
    for (i = 0; i < 5u; i++) {
        store(b + i * 0x1000u);
    }
    expect(watch(1, b, z, list, &n) == ST(VIBEOS_STATUS_SUCCESS) && n == 5u &&
               rw_file(0, fh, 0, b + 0x1800u, 0x2000u, 0, &got) == ST(VIBEOS_STATUS_SUCCESS) && got == 3u &&
               (n = 41, watch(1, b, z, list, &n)) == ST(VIBEOS_STATUS_SUCCESS) && n == 3u && list[0] == b + 0x1000u &&
               list[2] == b + 0x3000u,
           "three bytes read into a buffer of three pages: three pages");
    n = 41;
    expect(rw_file(0, fh, 0, b, 0x1000u, 0, &got) == ST(VIBEOS_STATUS_END_OF_FILE) &&
               watch(1, b, z, list, &n) == ST(VIBEOS_STATUS_SUCCESS) && n == 1u && list[0] == b,
           "nothing read, at the end: written all the same");
    n = 41;
    expect(rw_file(0, 0xDEACu, 0, b, 0x1000u, 0, &got) == ST(VIBEOS_STATUS_INVALID_HANDLE) &&
               watch(1, b, z, list, &n) == ST(VIBEOS_STATUS_SUCCESS) && n == 0u,
           "but of a file that is none, nothing");
}

static void t_registry(void) {
    static const vibeos_row_t past[] = {
        { VIBEOS_NT_SERVICES, "past", VIBEOS_OP_WRITE, (vibeos_handler_t)0 },
    };
    const vibeos_nt_service_t *w;

    fresh(30);
    expect(vibeos_abi_nt_disagreement() == (uint32_t)VIBEOS_NT_SERVICES,
           "every DONE and PARTIAL service has a row, and no other does");
    w = vibeos_nt_service(VIBEOS_NT_NR_NtWriteFile);
    expect(w && w->nr == (uint32_t)VIBEOS_NT_NR_NtWriteFile && w->args == 9u &&
           strcmp(w->name, "NtWriteFile") == 0, "NtWriteFile is its line: nine arguments");
    expect(VIBEOS_NT_SERVICES == 237, "237 services, as Wine 9.0 has them");
    expect(vibeos_nt_service(VIBEOS_NT_SERVICES) == 0, "past the table is no service");
    expect(vibeos_abi_nt_register(past, 1u) != 0, "a row past the table is refused");
    expect(vibeos_abi_nt()->lookup(VIBEOS_NT_NR_NtAddAtom) == 0, "a MISSING service has no row");
}

static void t_dispatch_refusals(void) {
    uint64_t un, ref;

    fresh(31);
    un = g_nt_unimplemented;
    ref = g_nt_refused;
    expect(nt(VIBEOS_NT_SERVICES + 5u, 0, 0, 0, 0, 0) == ST(VIBEOS_STATUS_INVALID_SYSTEM_SERVICE),
           "a number past the table names no service");
    expect(nt(VIBEOS_NT_NR_NtAddAtom, 4, 0, 0, 0, 0) == ST(VIBEOS_STATUS_NOT_IMPLEMENTED) &&
           g_nt_unimplemented == un + 1u && g_nt_last_nr == (uint64_t)VIBEOS_NT_NR_NtAddAtom &&
           strstr(kf_console(), "unimplemented NT service") &&
           strstr(kf_console(), "NtAddAtom"),
           "a service not written yet is NOT_IMPLEMENTED, counted and named");
    expect(nt(VIBEOS_NT_NR_NtLoadDriver, 0, 0, 0, 0, 0) == ST(VIBEOS_STATUS_NOT_IMPLEMENTED) &&
           g_nt_refused == ref + 1u && g_nt_unimplemented == un + 1u,
           "a refused service is counted apart, and not as news");
}

/* How many times `what` is on the console: the console's own framing (the
 * ring-3 write prefix) sits between writes, so a count is what can be compared. */
static int con_count(const char *what) {
    const char *p = kf_console();
    int n = 0;

    while ((p = strstr(p, what)) != 0) {
        n++;
        p++;
    }
    return n;
}

static void t_write_file(void) {
    uint64_t iosb = kf_ualloc(16), buf = kf_ualloc(16), off = kf_ualloc(8);
    uint64_t rest[5];
    const vibeos_nt_iosb_t *io = (const vibeos_nt_iosb_t *)kf_uptr(iosb);

    fresh(32);
    memcpy(kf_uptr(buf), "nt-hello", 8);
    /* The length's upper half is what a caller left in the register: a ULONG
     * is 32 bits, and reading 64 would be four billion bytes. */
    rest[0] = iosb;
    rest[1] = buf;
    rest[2] = 0xDEADBEEF00000005ull;
    rest[3] = 0;
    rest[4] = 0;
    kf_next_sp(stack_args(rest, 5));
    expect(nt(VIBEOS_NT_NR_NtWriteFile, 8, 0, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS),
           "NtWriteFile to standard output succeeds");
    expect(con_count("nt-he") == 1 && con_count("nt-hel") == 0,
           "five bytes reach the console: the length is read as 32 bits");
    expect(io->status == 0u && io->information == 5u, "the status block says success, five bytes");

    kf_next_sp(stack_args(rest, 5));
    expect(nt(VIBEOS_NT_NR_NtWriteFile, 3, 0, 0, 0, 0) == ST(VIBEOS_STATUS_INVALID_HANDLE),
           "the marks alone, without a number above them, are no handle");
    kf_next_sp(stack_args(rest, 5));
    expect(nt(VIBEOS_NT_NR_NtWriteFile, 4u * 300u, 0, 0, 0, 0) == ST(VIBEOS_STATUS_INVALID_HANDLE),
           "a handle naming no descriptor is INVALID_HANDLE");
    kf_next_sp(stack_args(rest, 5));
    expect(nt(VIBEOS_NT_NR_NtWriteFile, 8, 0x40, 0, 0, 0) == ST(VIBEOS_STATUS_INVALID_HANDLE),
           "an event that is no event's handle is refused before anything is written (W4)");
    rest[3] = off;
    kf_next_sp(stack_args(rest, 5));
    expect(nt(VIBEOS_NT_NR_NtWriteFile, 8, 0, 0, 0, 0) == ST(VIBEOS_STATUS_INVALID_PARAMETER) &&
           con_count("nt-he") == 1, "an offset on the console, which has none: refused, nothing written (W4)");
    rest[3] = 0;
    rest[0] = 0x10u;   /* the status block is nobody's memory */
    kf_next_sp(stack_args(rest, 5));
    expect(nt(VIBEOS_NT_NR_NtWriteFile, 8, 0, 0, 0, 0) == ST(VIBEOS_STATUS_ACCESS_VIOLATION) &&
           con_count("nt-he") == 1,
           "a bad status block is an access violation before anything is written");
    /* A stack pointer at the kernel's own memory, holding arguments that would
     * work: the copy here reads any address that does not fault, as the
     * machine's does, so only the judgement stops the kernel taking a
     * program's arguments out of itself (CLAUDE.md, M-082). */
    {
        static uint64_t kstack[16];

        rest[0] = iosb;
        memcpy(&kstack[5], rest, sizeof(rest));
        kf_next_sp((uint64_t)(uintptr_t)kstack);
        expect(nt(VIBEOS_NT_NR_NtWriteFile, 8, 0, 0, 0, 0) == ST(VIBEOS_STATUS_ACCESS_VIOLATION) &&
                   con_count("nt-he") == 1,
               "a stack pointer into the kernel is judged before anything is read through it");
    }
    {
        uint64_t sp = stack_args(rest, 5);
        kf_fault(sp + 0x28u, 40u);
        kf_next_sp(sp);
        expect(nt(VIBEOS_NT_NR_NtWriteFile, 8, 0, 0, 0, 0) == ST(VIBEOS_STATUS_ACCESS_VIOLATION),
               "arguments on a stack that faults are the caller's access violation");
    }
}

static void t_process(void) {
    uint64_t buf = kf_ualloc(64), got = kf_ualloc(4);
    const vibeos_nt_process_basic_t *pbi = (const vibeos_nt_process_basic_t *)kf_uptr(buf);
    int me = fresh(33);
    kf_outcome_t how;
    const uint64_t zero = 0;

    ks_image(me)->start_arg = 0x8003FF0000ull;
    kf_next_sp(stack_args_(&zero, 1));
    expect(nt(VIBEOS_NT_NR_NtQueryInformationProcess, VIBEOS_NT_CURRENT_PROCESS,
              0xFFFFFFFF00000000ull | VIBEOS_NT_PROCESS_BASIC_INFORMATION, buf,
              0xABCD000000000030ull, 0) == ST(VIBEOS_STATUS_SUCCESS),
           "ProcessBasicInformation for oneself, with garbage in the 32-bit arguments' upper halves");
    expect(pbi->peb == 0x8003FF0000ull && pbi->unique_process_id == 33u,
           "the PEB the image was started with, and the process id");
    kf_next_sp(stack_args_(&got, 1));
    expect(nt(VIBEOS_NT_NR_NtQueryInformationProcess, VIBEOS_NT_CURRENT_PROCESS, 0, buf, 48, 0) ==
               ST(VIBEOS_STATUS_SUCCESS) && *(uint32_t *)kf_uptr(got) == 48u,
           "the fifth argument, from the stack: the length written");
    kf_next_sp(stack_args_(&zero, 1));
    expect(nt(VIBEOS_NT_NR_NtQueryInformationProcess, VIBEOS_NT_CURRENT_PROCESS, 0, buf, 8, 0) ==
               ST(VIBEOS_STATUS_INFO_LENGTH_MISMATCH), "a short buffer is a length mismatch");
    kf_next_sp(stack_args_(&zero, 1));
    expect(nt(VIBEOS_NT_NR_NtQueryInformationProcess, VIBEOS_NT_CURRENT_PROCESS, 99, buf, 48, 0) ==
               ST(VIBEOS_STATUS_INVALID_INFO_CLASS), "a class W1 does not answer");
    kf_next_sp(stack_args_(&zero, 1));
    expect(nt(VIBEOS_NT_NR_NtQueryInformationProcess, 0x7FFC, 0, buf, 48, 0) ==
               ST(VIBEOS_STATUS_INVALID_HANDLE), "a process handle that names nothing");
    kf_next_sp(stack_args_(&zero, 1));
    expect(nt(VIBEOS_NT_NR_NtQueryInformationProcess, VIBEOS_NT_CURRENT_PROCESS, 0, 0x10, 48, 0) ==
               ST(VIBEOS_STATUS_ACCESS_VIOLATION), "a buffer that is nobody's memory");
    expect(nt(VIBEOS_NT_NR_NtTerminateProcess, 0x7FFC, 0, 0, 0, 0) == ST(VIBEOS_STATUS_INVALID_HANDLE),
           "terminating through a handle that names nothing");
    (void)nt(VIBEOS_NT_NR_NtTerminateProcess, VIBEOS_NT_CURRENT_PROCESS,
             0xFFFFFFFF00000103ull, 0, 0, &how);
    expect(how == KF_EXITED && kf_exit_code() == 0x103u,
           "NtTerminateProcess of oneself ends the process with its status");
}

/* An absolute time is the system time's: with the wall clock left out of one
 * of them, a wait until a moment from now ended decades later. */
static void t_absolute_wait(void) {
    uint64_t t = kf_ualloc(8), before;

    fresh(34);
    (void)nt(VIBEOS_NT_NR_NtQuerySystemTime, t, 0, 0, 0, 0);
    *(uint64_t *)kf_uptr(t) += 500000u;   /* 50 ms: five ticks */
    before = ks_ticks();
    expect(nt(VIBEOS_NT_NR_NtDelayExecution, 0, t, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
               ks_ticks() - before == 5u,
           "a wait until a system time ends at that time");
}

/* The processes and their threads (WO-059). The other process's second thread
 * has the lower slot of the two and the higher id: the order told is the ids'. */
static void t_system_processes(void) {
    const uint32_t pid = ks_id(ks_current())->tgid;
    int second = kf_spawn(303, 303), lead = kf_spawn(301, 301), dead = kf_spawn(302, 302);
    uint64_t lenp = kf_ualloc(4), out = kf_ualloc(4096);
    uint8_t *p = (uint8_t *)kf_uptr(out), *q = 0;
    uint32_t *need = (uint32_t *)kf_uptr(lenp), at = 0, seen = 0, len, mine = 0;
    static const char path[] = "/win/other.exe";

    ks_id(second)->tgid = 301;
    ks_id(second)->is_thread = 1;
    ks_id(lead)->ppid = 1;             /* init's, its creator having ended */
    ks_id(lead)->nt_creator = pid;
    memcpy(ks_image(lead)->exe_path, path, sizeof(path));
    (void)vibeos_task_transition((uint32_t)dead, VIBEOS_TASK_RUNNING, "test");
    (void)vibeos_task_transition((uint32_t)dead, VIBEOS_TASK_ZOMBIE, "test");
    memset(p, 0xA5, 4096);
    expect(nt(VIBEOS_NT_NR_NtQuerySystemInformation, VIBEOS_NT_SYSTEM_PROCESS_INFORMATION, 0, 0, lenp, 0) ==
                   ST(VIBEOS_STATUS_INFO_LENGTH_MISMATCH) && *need > 3u * VIBEOS_NT_STHREAD_SIZE,
           "SystemProcessInformation: no buffer, and the length it takes");
    len = *need;
    expect(nt(VIBEOS_NT_NR_NtQuerySystemInformation, VIBEOS_NT_SYSTEM_PROCESS_INFORMATION, out, len - 8u, lenp, 0) ==
                   ST(VIBEOS_STATUS_INFO_LENGTH_MISMATCH) && *need == len && p[len - 8u] == 0xA5u && p[len] == 0xA5u,
           "one too short is told so again, and written no further than it goes");
    expect(nt(VIBEOS_NT_NR_NtQuerySystemInformation, VIBEOS_NT_SYSTEM_PROCESS_INFORMATION, out, len, lenp, 0) ==
                   ST(VIBEOS_STATUS_SUCCESS) && *need == len && p[len] == 0xA5u,
           "the length it asked for is enough");
    for (;;) {
        const uint32_t next = *(uint32_t *)(void *)(p + at), id = *(uint32_t *)(void *)(p + at + VIBEOS_NT_SPROC_PID);

        seen++;
        mine += id == pid;
        q = id == 301u ? p + at : q;
        expect(id != 302u && id != 303u, "neither the dead nor a thread is a process");
        if (next == 0u || at + next >= len) {
            break;
        }
        at += next;
    }
    expect(seen >= 2u && mine == 1u && q != 0, "every process is there once, one after another");
    if (q) {
        const uint8_t *t = q + VIBEOS_NT_SPROC_SIZE;
        const uint64_t name = *(uint64_t *)(void *)(q + VIBEOS_NT_SPROC_NAME + 8u);

        expect(*(uint32_t *)(void *)(q + VIBEOS_NT_SPROC_THREADS) == 2u &&
                   *(uint64_t *)(void *)(q + VIBEOS_NT_SPROC_PARENT) == pid, "its threads counted, its parent named");
        expect(*(const uint64_t *)(const void *)(t + VIBEOS_NT_STHREAD_TID) == 301u &&
                   *(const uint64_t *)(const void *)(t + VIBEOS_NT_STHREAD_SIZE + VIBEOS_NT_STHREAD_TID) == 303u &&
                   *(const uint64_t *)(const void *)(t + VIBEOS_NT_STHREAD_SIZE + VIBEOS_NT_STHREAD_PID) == 301u,
               "in the order they were made, not of their slots, each saying whose it is");
        expect(*(uint16_t *)(void *)(q + VIBEOS_NT_SPROC_NAME) == 18u && name >= out && name + 20u <= out + len &&
                   memcmp(kf_uptr(name), "o\0t\0h\0e\0r\0.\0e\0x\0e\0\0", 20) == 0,
               "and its name, without the directory, inside the buffer");
    }
}

static void t_system(void) {
    uint64_t t = kf_ualloc(8), c = kf_ualloc(8), f = kf_ualloc(8), buf = kf_ualloc(64);
    const vibeos_nt_system_basic_t *sbi = (const vibeos_nt_system_basic_t *)kf_uptr(buf);
    uint64_t first;

    fresh(34);
    expect(nt(VIBEOS_NT_NR_NtQuerySystemTime, t, 0, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
           *(uint64_t *)kf_uptr(t) >= VIBEOS_NT_EPOCH_DELTA,
           "the system time is the kernel's clock moved to 1601");
    expect(nt(VIBEOS_NT_NR_NtQueryPerformanceCounter, c, f, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
           *(uint64_t *)kf_uptr(f) == VIBEOS_NT_PERF_FREQUENCY, "the counter runs at 10 MHz");
    first = *(uint64_t *)kf_uptr(c);
    kf_cpu(3, 1);
    expect(nt(VIBEOS_NT_NR_NtQueryPerformanceCounter, c, 0, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
           *(uint64_t *)kf_uptr(c) > first, "and moves with the clock; the frequency may be null");
    expect(nt(VIBEOS_NT_NR_NtQuerySystemTime, 0x10, 0, 0, 0, 0) == ST(VIBEOS_STATUS_ACCESS_VIOLATION),
           "a time to nobody's memory");
    expect(nt(VIBEOS_NT_NR_NtQuerySystemInformation, VIBEOS_NT_SYSTEM_BASIC_INFORMATION, buf, 64, 0, 0) ==
               ST(VIBEOS_STATUS_SUCCESS) && sbi->page_size == 4096u && sbi->processors == 4u &&
           sbi->active_processors_mask == 0xFu, "SystemBasicInformation: the page, the processors");
    expect(nt(VIBEOS_NT_NR_NtQuerySystemInformation, VIBEOS_NT_SYSTEM_BASIC_INFORMATION, buf, 60, 0, 0) ==
               ST(VIBEOS_STATUS_INFO_LENGTH_MISMATCH), "and a mismatched length");
    {
        uint64_t pb = kf_ualloc(VIBEOS_NT_SYSTEM_PERFORMANCE_SIZE);
        const uint32_t *pi = (const uint32_t *)kf_uptr(pb);

        expect(nt(VIBEOS_NT_NR_NtQuerySystemInformation, VIBEOS_NT_SYSTEM_PERFORMANCE_INFORMATION, pb,
                  VIBEOS_NT_SYSTEM_PERFORMANCE_SIZE, 0, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
                   pi[11] == (uint32_t)vibeos_mm_stats()->frames_free &&
                   pi[11] + pi[12] == pi[13] && pi[13] == sbi->physical_pages &&
                   nt(VIBEOS_NT_NR_NtQuerySystemInformation, VIBEOS_NT_SYSTEM_PERFORMANCE_INFORMATION, pb, 64, 0, 0) ==
                       ST(VIBEOS_STATUS_INFO_LENGTH_MISMATCH),
               "SystemPerformanceInformation: the pages free and in use add up to the machine's");
    }
    expect(nt(VIBEOS_NT_NR_NtQuerySystemInformation, 7, buf, 64, 0, 0) ==
               ST(VIBEOS_STATUS_INVALID_INFO_CLASS), "a class W1 does not answer");
    t_system_processes();
    {
        /* The random class fills every byte it is asked for and none past it:
         * 600 bytes is three chunks, the last one short. */
        uint64_t rb = kf_ualloc(640);
        uint8_t *r = (uint8_t *)kf_uptr(rb);
        uint32_t k, zeros = 0;

        for (k = 0; k < 640u; k++) {
            r[k] = 0;
        }
        r[600] = 0xA5u;
        expect(nt(VIBEOS_NT_NR_NtQuerySystemInformation, VIBEOS_NT_SYSTEM_VIBEOS_RANDOM, rb, 600, 0, 0) ==
                   ST(VIBEOS_STATUS_SUCCESS), "the random class answers");
        for (k = 0; k < 600u; k++) {
            zeros += r[k] == 0u;
        }
        expect(zeros < 16u && r[600] == 0xA5u, "with random bytes, to the length and not past it");
    }
}

/* ---- the object manager (W2) ---------------------------------------------------------- */

/* OBJECT_ATTRIBUTES in user memory naming `ascii`, or with no name for null. */
/* Set, oattr spells three characters beyond ASCII (W4 step 6): '#' is U+00E9,
 * '%' is U+1F600 as its surrogate pair, '!' is half a pair alone. */
static int g_oattr_wide;

static uint64_t oattr(const char *ascii, uint32_t attributes) {
    uint64_t oa = kf_ualloc(VIBEOS_OA_SIZE);
    uint8_t *p = (uint8_t *)kf_uptr(oa);

    memset(p, 0, VIBEOS_OA_SIZE);   /* what an earlier test left there was a root directory */
    *(uint32_t *)(p + VIBEOS_OA_LENGTH) = VIBEOS_OA_SIZE;
    *(uint32_t *)(p + VIBEOS_OA_ATTRIBUTES) = attributes;
    if (ascii) {
        uint32_t n = (uint32_t)strlen(ascii), i;
        uint64_t us = kf_ualloc(VIBEOS_USTR_SIZE), buf = kf_ualloc(2u * n + 2u);
        uint8_t *u = (uint8_t *)kf_uptr(us);
        uint16_t *w = (uint16_t *)kf_uptr(buf);

        for (i = 0; i < n; i++) {
            w[i] = (uint8_t)ascii[i];
        }
        if (g_oattr_wide) {
            uint32_t o = 0;

            buf = kf_ualloc(4u * n + 2u);
            w = (uint16_t *)kf_uptr(buf);
            for (i = 0; i < n; i++) {
                if (ascii[i] == '#') {
                    w[o++] = 0x00E9u;
                } else if (ascii[i] == '%') {
                    w[o++] = 0xD83Du;
                    w[o++] = 0xDE00u;
                } else if (ascii[i] == '!') {
                    w[o++] = 0xD800u;
                } else {
                    w[o++] = (uint8_t)ascii[i];
                }
            }
            n = o;
        }
        *(uint16_t *)(u + VIBEOS_USTR_LENGTH) = (uint16_t)(2u * n);
        *(uint16_t *)(u + VIBEOS_USTR_MAXIMUM) = (uint16_t)(2u * n + 2u);
        *(uint64_t *)(u + VIBEOS_USTR_BUFFER) = buf;
        *(uint64_t *)(p + VIBEOS_OA_OBJECT_NAME) = us;
    }
    return oa;
}

static const uint64_t g_zero5 = 0;

/* NtCreateEvent's fifth argument (InitialState) is on the stack. */
static long create_event(uint64_t *h, uint32_t access, uint64_t oa, uint32_t type, int initial) {
    uint64_t out = kf_ualloc(8), arg = (uint64_t)(initial ? 1u : 0u) | 0xAB00u;
    long r;

    kf_next_sp(stack_args_(&arg, 1));
    r = nt(VIBEOS_NT_NR_NtCreateEvent, out, 0xFFFFFFFF00000000ull | access, oa,
           0xFFFFFFFF00000000ull | type, 0);
    *h = *(uint64_t *)kf_uptr(out);
    return r;
}

static int32_t event_state(uint64_t h) {
    uint64_t buf = kf_ualloc(8);
    kf_next_sp(stack_args_(&g_zero5, 1));
    if (nt(VIBEOS_NT_NR_NtQueryEvent, h, 0, buf, 8, 0) != ST(VIBEOS_STATUS_SUCCESS)) {
        return -99;
    }
    return ((const vibeos_nt_event_basic_t *)kf_uptr(buf))->event_state;
}

static long wait1(uint64_t h, int64_t timeout) {
    uint64_t t = kf_ualloc(8);
    *(int64_t *)kf_uptr(t) = timeout;
    return nt(VIBEOS_NT_NR_NtWaitForSingleObject, h, 0, t, 0, 0);
}

static long waitn(const uint64_t *hs, uint32_t n, int all, int64_t timeout) {
    uint64_t arr = kf_ualloc(8u * n), t = kf_ualloc(8);
    uint64_t tptr = t;

    memcpy(kf_uptr(arr), hs, 8u * n);
    *(int64_t *)kf_uptr(t) = timeout;
    kf_next_sp(stack_args_(&tptr, 1));
    return nt(VIBEOS_NT_NR_NtWaitForMultipleObjects, n, arr, all ? 0 : 1, 0, 0);
}

static uint64_t g_to_set;

static void set_waited_for(void) {
    (void)nt(VIBEOS_NT_NR_NtSetEvent, g_to_set, 0, 0, 0, 0);
}

static void t_events(void) {
    uint64_t a, b, h[2];
    uint32_t woken;
    kf_outcome_t how;

    fresh(40);
    expect(create_event(&a, VIBEOS_EVENT_ALL_ACCESS, oattr(0, 0), VIBEOS_NT_SYNCHRONIZATION_EVENT,
                        0) == ST(VIBEOS_STATUS_SUCCESS) && a >= 16u && (a & 3u) == 0u,
           "an unnamed event: a handle past the standard ones, a multiple of four");
    expect(event_state(a) == 0, "it starts as asked: not signalled");
    expect(wait1(a, 0) == ST(VIBEOS_STATUS_TIMEOUT), "a zero timeout on an unsignalled event");
    expect(nt(VIBEOS_NT_NR_NtSetEvent, a, 0, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
           event_state(a) == 1, "set");
    expect(wait1(a, 0) == ST(VIBEOS_STATUS_WAIT_0) && event_state(a) == 0,
           "a synchronization event is taken by the wait it satisfies");
    expect(wait1(a, -10000000) == ST(VIBEOS_STATUS_TIMEOUT),
           "a relative timeout ends the wait when it runs out");

    expect(create_event(&b, VIBEOS_EVENT_ALL_ACCESS, 0, VIBEOS_NT_NOTIFICATION_EVENT, 1) ==
               ST(VIBEOS_STATUS_SUCCESS), "a notification event, signalled, without attributes");
    expect(wait1(b, 0) == ST(VIBEOS_STATUS_WAIT_0) && wait1(b, 0) == ST(VIBEOS_STATUS_WAIT_0),
           "a notification event satisfies every wait until reset");
    expect(wait1(VIBEOS_NT_CURRENT_PROCESS, -1000000) == ST(VIBEOS_STATUS_TIMEOUT) &&
               wait1(VIBEOS_NT_CURRENT_THREAD, 0) == ST(VIBEOS_STATUS_TIMEOUT),
           "one's own process or thread, by its pseudo-handle, has not ended");
    h[0] = b;
    h[1] = VIBEOS_NT_CURRENT_PROCESS;
    expect(waitn(h, 2, 0, 0) == ST(VIBEOS_STATUS_INVALID_HANDLE), "and among several is no handle");
    h[0] = a;
    h[1] = b;
    expect(waitn(h, 2, 0, 0) == ST(VIBEOS_STATUS_WAIT_0 + 1u), "any: the index of the one signalled");
    expect(waitn(h, 2, 1, 0) == ST(VIBEOS_STATUS_TIMEOUT), "all: one unsignalled is a timeout");
    h[0] = b;
    h[1] = a;
    expect(waitn(h, 2, 1, 0) == ST(VIBEOS_STATUS_TIMEOUT) && event_state(b) == 1,
           "all: the first signalled is not enough, and nothing is acquired");
    h[0] = a;
    h[1] = b;
    (void)nt(VIBEOS_NT_NR_NtSetEvent, a, 0, 0, 0, 0);
    expect(waitn(h, 2, 1, 0) == ST(VIBEOS_STATUS_WAIT_0) && event_state(a) == 0 &&
               event_state(b) == 1, "all: both acquired at once, each as its type says");
    h[1] = a;
    expect(waitn(h, 2, 1, 0) == ST(0xC0000030u), "all, naming one object twice, is refused");
    expect(nt(VIBEOS_NT_NR_NtResetEvent, b, 0, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
           nt(VIBEOS_NT_NR_NtPulseEvent, b, 0, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
           event_state(b) == 0, "a pulse with nobody waiting leaves the event reset");
    (void)wait1(a, -1);   /* reset again; nothing */
    g_to_set = a;
    kf_on_wait(set_waited_for);
    expect(wait1(a, -10000000) == ST(VIBEOS_STATUS_WAIT_0) && event_state(a) == 0,
           "an event set while it is waited for ends the wait");
    kf_on_wait(0);
    (void)nt(VIBEOS_NT_NR_NtWaitForSingleObject, a, 0, 0, 0, &how);
    expect(how == KF_BLOCKED, "no timeout on an event nobody will set waits for ever");
    /* The wait above never came back, so the event still has its waiter. */
    woken = kf_wakes();
    (void)nt(VIBEOS_NT_NR_NtResetEvent, a, 0, 0, 0, 0);
    (void)nt(VIBEOS_NT_NR_NtSetEvent, b, 0, 0, 0, 0);
    expect(kf_wakes() == woken, "an event nobody waits for disturbs no core, nor does a reset");
    (void)nt(VIBEOS_NT_NR_NtSetEvent, a, 0, 0, 0, 0);
    expect(kf_wakes() == woken + 1u, "one somebody waits for is heard at once, not at the next tick");
    (void)nt(VIBEOS_NT_NR_NtPulseEvent, a, 0, 0, 0, 0);
    expect(kf_wakes() == woken + 2u, "and so is a pulse");
}

static long create_mutant(uint64_t *h, uint64_t oa, int owned) {
    uint64_t out = kf_ualloc(8);
    long r = nt(VIBEOS_NT_NR_NtCreateMutant, out, 0xFFFFFFFF00000000ull | VIBEOS_MUTANT_ALL_ACCESS,
                oa, (owned ? 1u : 0u) | 0xAB00u, 0);   /* a BOOLEAN: the low byte */
    *h = *(uint64_t *)kf_uptr(out);
    return r;
}

/* MutantBasicInformation, or -99 if the query failed; *owned set from it. */
static int32_t mutant_count(uint64_t h, int *owned) {
    uint64_t buf = kf_ualloc(8);
    const vibeos_nt_mutant_basic_t *m = (const vibeos_nt_mutant_basic_t *)kf_uptr(buf);

    kf_next_sp(stack_args_(&g_zero5, 1));
    if (nt(VIBEOS_NT_NR_NtQueryMutant, h, 0, buf, 8, 0) != ST(VIBEOS_STATUS_SUCCESS)) {
        return -99;
    }
    *owned = m->owned_by_caller;
    return m->current_count;
}

static long release_mutant(uint64_t h, int32_t *prev) {
    uint64_t p = kf_ualloc(4);
    long r = nt(VIBEOS_NT_NR_NtReleaseMutant, h, p, 0, 0, 0);
    *prev = *(int32_t *)kf_uptr(p);
    return r;
}

static uint32_t fds_open(int slot) {
    uint32_t fd, n = 0;

    for (fd = 0; fd < VIBEOS_FD_MAX; fd++) {
        n += vibeos_fdtable_get(&ks_ps(slot)->files, fd) != 0;
    }
    return n;
}

/* #158: a duplicate into another process whose number cannot be told to the
 * caller is taken back out of that process's table, not left there. */
static void t_dup_other_fault(void) {
    uint64_t cid = kf_ualloc(16), out = kf_ualloc(8), bad = kf_ualloc(8), e = 0, ph;
    int me = fresh(62), other = kf_spawn(63, 63);
    uint32_t before;

    (void)me;
    ((uint64_t *)kf_uptr(cid))[0] = 63u;
    ((uint64_t *)kf_uptr(cid))[1] = 0u;
    expect(nt(VIBEOS_NT_NR_NtOpenProcess, out, 0x0040u /* DUP_HANDLE */, 0, cid, 0) ==
               ST(VIBEOS_STATUS_SUCCESS) &&
               create_event(&e, VIBEOS_EVENT_ALL_ACCESS, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS),
           "a process to duplicate into, and an event to duplicate");
    ph = *(uint64_t *)kf_uptr(out);
    before = fds_open(other);
    kf_next_sp(stack_args_((const uint64_t[3]){ 0, 0, VIBEOS_DUPLICATE_SAME_ACCESS }, 3));
    kf_fault(bad, 8);   /* a user address the dispatcher accepts and the copy does not */
    expect(nt(VIBEOS_NT_NR_NtDuplicateObject, VIBEOS_NT_CURRENT_PROCESS, e, ph, bad, 0) ==
               ST(VIBEOS_STATUS_ACCESS_VIOLATION),
           "TargetHandle that faults: ACCESS_VIOLATION");
    expect(fds_open(other) == before, "and the other process has no handle nobody knows of");
    kf_next_sp(stack_args_((const uint64_t[3]){ 0, 0, VIBEOS_DUPLICATE_SAME_ACCESS }, 3));
    expect(nt(VIBEOS_NT_NR_NtDuplicateObject, VIBEOS_NT_CURRENT_PROCESS, e, ph, out, 0) ==
               ST(VIBEOS_STATUS_SUCCESS) && fds_open(other) == before + 1u,
           "with somewhere to put the number, the handle goes into the other process");
}

/* A pseudo-handle duplicated is a handle to what it names. */
static void t_dup_self(void) {
    int me = fresh(64);
    uint64_t out = kf_ualloc(8), buf = kf_ualloc(64), h;
    const uint64_t *b = (const uint64_t *)kf_uptr(buf);
    uint32_t before = fds_open(me);

    kf_next_sp(stack_args_((const uint64_t[3]){ 0, 0, VIBEOS_DUPLICATE_SAME_ACCESS | VIBEOS_DUPLICATE_CLOSE_SOURCE }, 3));
    expect(nt(VIBEOS_NT_NR_NtDuplicateObject, VIBEOS_NT_CURRENT_PROCESS, VIBEOS_NT_CURRENT_THREAD,
              VIBEOS_NT_CURRENT_PROCESS, out, 0) == ST(VIBEOS_STATUS_SUCCESS) && fds_open(me) == before + 1u,
           "NtCurrentThread() duplicated is a handle of its own");
    h = *(uint64_t *)kf_uptr(out);
    kf_next_sp(stack_args_((const uint64_t[1]){ 0 }, 1));
    expect(nt(VIBEOS_NT_NR_NtQueryInformationThread, h, 0, buf, 48, 0) == ST(VIBEOS_STATUS_SUCCESS) && b[2] == 64u &&
               b[3] == 64u && nt(VIBEOS_NT_NR_NtClose, h, 0, 0, 0, 0) == 0,
           "to this thread");
    kf_next_sp(stack_args_((const uint64_t[3]){ 0x1000u, 0, 0 }, 3));
    expect(nt(VIBEOS_NT_NR_NtDuplicateObject, VIBEOS_NT_CURRENT_PROCESS, VIBEOS_NT_CURRENT_PROCESS,
              VIBEOS_NT_CURRENT_PROCESS, out, 0) == ST(VIBEOS_STATUS_SUCCESS),
           "NtCurrentProcess() too, with the rights asked for");
    h = *(uint64_t *)kf_uptr(out);
    kf_next_sp(stack_args_((const uint64_t[1]){ 0 }, 1));
    expect(nt(VIBEOS_NT_NR_NtQueryInformationProcess, h, 0, buf, 48, 0) == ST(VIBEOS_STATUS_SUCCESS) && b[4] == 64u &&
               nt(VIBEOS_NT_NR_NtTerminateProcess, h, 1, 0, 0, 0) == ST(VIBEOS_STATUS_ACCESS_DENIED) &&
               nt(VIBEOS_NT_NR_NtClose, h, 0, 0, 0, 0) == 0,
           "to this process, and no others");
    *(uint64_t *)kf_uptr(out) = 7u;
    kf_next_sp(stack_args_((const uint64_t[3]){ 0xFFFFFFFFu, 0, 0 }, 3));
    expect(nt(VIBEOS_NT_NR_NtDuplicateObject, VIBEOS_NT_CURRENT_PROCESS, VIBEOS_NT_CURRENT_PROCESS,
              VIBEOS_NT_CURRENT_PROCESS, out, 0) == ST(VIBEOS_STATUS_ACCESS_DENIED) &&
               *(uint64_t *)kf_uptr(out) == 0u && fds_open(me) == before,
           "rights there are none of: refused, and the handle reads 0");
    *(uint64_t *)kf_uptr(out) = 7u;
    kf_next_sp(stack_args_((const uint64_t[2]){ 2u, out }, 2));
    expect(nt(VIBEOS_NT_NR_NtGetNextThread, VIBEOS_NT_CURRENT_PROCESS, 0, 0x0800u, 0, 0) ==
                   ST(VIBEOS_STATUS_INVALID_PARAMETER) && *(uint64_t *)kf_uptr(out) == 0u,
           "NtGetNextThread knows no such flag");
}

/* A process that ended is there while somebody holds a handle to it. */
static void t_open_ended(void) {
    uint64_t cid = kf_ualloc(16), out = kf_ualloc(8), first;
    int other;
    vibeos_cred_t *cr;

    (void)fresh(68);
    cr = &ks_ps(ks_current())->cred;
    other = kf_spawn(69, 69);
    ((uint64_t *)kf_uptr(cid))[0] = 69u;
    ((uint64_t *)kf_uptr(cid))[1] = 0u;
    expect(nt(VIBEOS_NT_NR_NtOpenProcess, out, 0x1000u, 0, cid, 0) == ST(VIBEOS_STATUS_SUCCESS), "a process");
    first = *(uint64_t *)kf_uptr(out);
    ks_id(other)->pid = 0x7001u;   /* collected: nothing has its id any more */
    ks_id(other)->tgid = 0x7001u;
    expect(nt(VIBEOS_NT_NR_NtOpenProcess, out, 0x1000u, 0, cid, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
               *(uint64_t *)kf_uptr(out) != first, "ended and collected, and held: its id opens it still");
    cr->euid = 1000u;
    expect(nt(VIBEOS_NT_NR_NtOpenProcess, out, 0x1000u, 0, cid, 0) == ST(VIBEOS_STATUS_ACCESS_DENIED),
           "not for somebody else");
    cr->euid = 0;
    (void)nt(VIBEOS_NT_NR_NtClose, first, 0, 0, 0, 0);
    (void)nt(VIBEOS_NT_NR_NtClose, first + 4u, 0, 0, 0, 0);
    expect(nt(VIBEOS_NT_NR_NtOpenProcess, out, 0x1000u, 0, cid, 0) == ST(VIBEOS_STATUS_INVALID_CID),
           "and with the last handle closed it is gone");
}

/* WO-014: a handle out of another process, and out of its table with
 * CLOSE_SOURCE - never the caller's handle of the same number. */
static void t_dup_from_other(void) {
    uint64_t cid = kf_ualloc(16), out = kf_ualloc(8), e = 0, mine = 0, ph, weak, theirs;
    int me = fresh(66), other = kf_spawn(67, 67);
    uint32_t before, here;

    ((uint64_t *)kf_uptr(cid))[0] = 67u;
    ((uint64_t *)kf_uptr(cid))[1] = 0u;
    expect(nt(VIBEOS_NT_NR_NtOpenProcess, out, 0x0040u /* DUP_HANDLE */, 0, cid, 0) == ST(VIBEOS_STATUS_SUCCESS),
           "a process to take from");
    ph = *(uint64_t *)kf_uptr(out);
    expect(nt(VIBEOS_NT_NR_NtOpenProcess, out, 0x1000u /* QUERY_LIMITED */, 0, cid, 0) == ST(VIBEOS_STATUS_SUCCESS),
           "and a handle to it that may not");
    weak = *(uint64_t *)kf_uptr(out);
    expect(create_event(&e, VIBEOS_EVENT_ALL_ACCESS, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS), "an event");
    kf_next_sp(stack_args_((const uint64_t[3]){ 0x00100000u /* SYNCHRONIZE */, 0, 0 }, 3));
    expect(nt(VIBEOS_NT_NR_NtDuplicateObject, VIBEOS_NT_CURRENT_PROCESS, e, ph, out, 0) == ST(VIBEOS_STATUS_SUCCESS),
           "put into the other, to wait on only");
    theirs = *(uint64_t *)kf_uptr(out);
    before = fds_open(other);
    here = fds_open(me);
    kf_next_sp(stack_args_((const uint64_t[3]){ 0, 0, VIBEOS_DUPLICATE_SAME_ACCESS }, 3));
    expect(nt(VIBEOS_NT_NR_NtDuplicateObject, weak, theirs, VIBEOS_NT_CURRENT_PROCESS, out, 0) ==
               ST(VIBEOS_STATUS_ACCESS_DENIED), "a handle without PROCESS_DUP_HANDLE takes nothing");
    kf_next_sp(stack_args_((const uint64_t[3]){ VIBEOS_EVENT_ALL_ACCESS, 0, 0 }, 3));
    expect(nt(VIBEOS_NT_NR_NtDuplicateObject, ph, theirs, VIBEOS_NT_CURRENT_PROCESS, out, 0) ==
               ST(VIBEOS_STATUS_ACCESS_DENIED) && fds_open(me) == here,
           "nor more than the other process may do with it");
    kf_next_sp(stack_args_((const uint64_t[3]){ 0, 0, VIBEOS_DUPLICATE_SAME_ACCESS }, 3));
    expect(nt(VIBEOS_NT_NR_NtDuplicateObject, ph, 0x7F0u, VIBEOS_NT_CURRENT_PROCESS, out, 0) ==
               ST(VIBEOS_STATUS_INVALID_HANDLE), "nor what it does not have");
    kf_next_sp(stack_args_((const uint64_t[3]){ 0, 0, VIBEOS_DUPLICATE_SAME_ACCESS | VIBEOS_DUPLICATE_CLOSE_SOURCE }, 3));
    expect(nt(VIBEOS_NT_NR_NtDuplicateObject, ph, theirs, VIBEOS_NT_CURRENT_PROCESS, out, 0) ==
               ST(VIBEOS_STATUS_SUCCESS) && fds_open(me) == here + 1u && fds_open(other) == before - 1u,
           "taken: one more here, one fewer there, and nothing of the caller's closed");
    mine = *(uint64_t *)kf_uptr(out);
    expect(nt(VIBEOS_NT_NR_NtSetEvent, mine, 0, 0, 0, 0) == ST(VIBEOS_STATUS_ACCESS_DENIED) &&
               nt(VIBEOS_NT_NR_NtSetEvent, e, 0, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
               nt(VIBEOS_NT_NR_NtWaitForSingleObject, mine, 0, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS),
           "the same event, with the rights it had there");
}

static long query_process(uint64_t h, uint32_t cls, uint64_t buf, uint32_t len, uint64_t got) {
    kf_next_sp(stack_args_(&got, 1));
    return nt(VIBEOS_NT_NR_NtQueryInformationProcess, h, cls, buf, len, 0);
}

/* WO-015: the classes of NtQueryInformationProcess past the basic one. */
static void t_process_classes(void) {
    static const char exe[] = "/win/a.exe", dev[] = "\\Device\\HarddiskVolume1\\win\\a.exe";
    uint64_t buf = kf_ualloc(128), got = kf_ualloc(4), e = 0;
    const uint64_t self = VIBEOS_NT_CURRENT_PROCESS;
    uint64_t *q = (uint64_t *)kf_uptr(buf);
    uint8_t *b = (uint8_t *)q;
    int me = fresh(68);
    uint32_t n0, i;

    memcpy(ks_image(me)->exe_path, exe, sizeof(exe));
    kf_cpu(3, 1);
    kf_cpu(2, 0);
    expect(query_process(self, 4, buf, 32, got) == ST(VIBEOS_STATUS_SUCCESS) && q[1] == 0u &&
               q[3] == 3u * (10000000u / ks_hz()) && q[2] == 2u * (10000000u / ks_hz()) &&
               *(uint32_t *)kf_uptr(got) == 32u, "a process's times: kernel and user apart");
    expect(query_process(self, 4, buf, 24, got) == ST(VIBEOS_STATUS_INFO_LENGTH_MISMATCH) &&
               query_process(0x7F0u, 4, buf, 24, got) == ST(VIBEOS_STATUS_INFO_LENGTH_MISMATCH) &&
               query_process(0x7F0u, 4, buf, 32, got) == ST(VIBEOS_STATUS_INVALID_HANDLE),
           "the length is judged before the handle");
    q[0] = q[1] = ~0ull;
    expect(query_process(self, 7, buf, 8, got) == ST(VIBEOS_STATUS_SUCCESS) && q[0] == 0u && q[1] == ~0ull &&
               query_process(self, 26, buf, 8, got) == ST(VIBEOS_STATUS_SUCCESS) && q[0] == 0u,
           "no debugger, and not a 32-bit process");
    expect(query_process(self, 18, buf, 2, got) == ST(VIBEOS_STATUS_SUCCESS) && b[0] == 0u && b[1] == 2u &&
               query_process(self, 24, buf, 4, got) == ST(VIBEOS_STATUS_SUCCESS) && *(uint32_t *)b == 0u,
           "the normal priority class, and the one session");
    expect(query_process(self, 20, buf, 4, got) == ST(VIBEOS_STATUS_SUCCESS), "how many handles");
    n0 = *(uint32_t *)b;
    expect(n0 == fds_open(me) && create_event(&e, VIBEOS_EVENT_ALL_ACCESS, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
               query_process(self, 20, buf, 4, got) == ST(VIBEOS_STATUS_SUCCESS) && *(uint32_t *)b == n0 + 1u,
           "and one more after opening one");
    expect(query_process(self, 27, buf, 16, got) == ST(VIBEOS_STATUS_INFO_LENGTH_MISMATCH) &&
               *(uint32_t *)kf_uptr(got) == 16u + 2u * sizeof(dev), "a name says how long it is");
    expect(query_process(self, 27, buf, 128, got) == ST(VIBEOS_STATUS_SUCCESS) &&
               *(uint16_t *)b == 2u * (sizeof(dev) - 1u) && q[1] == buf + 16u, "and comes with its string");
    for (i = 0; i < sizeof(dev) && *(uint16_t *)(b + 16u + 2u * i) == (uint8_t)dev[i]; i++) {
    }
    expect(i == sizeof(dev), "the device's name, terminated");
    expect(query_process(self, 43, buf, 128, got) == ST(VIBEOS_STATUS_SUCCESS) && *(uint16_t *)b == 2u * 12u &&
               b[16] == 'C' && b[18] == ':' && b[20] == '\\', "or the drive's");
}

/* #144: a surrogate pair is one four-byte character; a lone half stays three. */
static void t_spawn_utf8(void) {
    uint64_t u = kf_ualloc(16);
    uint16_t *w = (uint16_t *)kf_uptr(u);
    uint8_t out[32];
    static const uint8_t pair[] = { 'a', 0xF0, 0x9F, 0x98, 0x80, 0 };
    static const uint8_t lone[] = { 0xED, 0xA0, 0xBD, 'b', 0 };

    fresh(52);
    w[0] = 'a';
    w[1] = 0xD83Du;
    w[2] = 0xDE00u;
    expect(vibeos_nt_spawn_utf8(u, 3, out, sizeof(out)) == 6 && memcmp(out, pair, 6) == 0,
           "U+1F600 as a pair: four bytes of UTF-8, not two halves of three");
    w[0] = 0xD83Du;
    w[1] = 'b';
    expect(vibeos_nt_spawn_utf8(u, 2, out, sizeof(out)) == 5 && memcmp(out, lone, 5) == 0,
           "a high half with no low one: kept as it was");
}

static void t_mutants(void) {
    uint64_t m, other;
    int32_t prev = 7;
    int owned = 0;
    int a, b;

    a = fresh(50);
    expect(create_mutant(&m, oattr("\\BaseNamedObjects\\mu", 0), 1) == ST(VIBEOS_STATUS_SUCCESS),
           "a named mutant, owned by its creator");
    expect(mutant_count(m, &owned) == 0 && owned == 1, "held once: count 0, owned by the caller");
    expect(wait1(m, 0) == ST(VIBEOS_STATUS_WAIT_0) && mutant_count(m, &owned) == -1,
           "the owner takes it again without waiting: count -1");
    expect(release_mutant(m, &prev) == ST(VIBEOS_STATUS_SUCCESS) && prev == -1,
           "a release reports the count before it");
    expect(release_mutant(m, &prev) == ST(VIBEOS_STATUS_SUCCESS) && prev == 0 &&
               mutant_count(m, &owned) == 1 && owned == 0, "released as often as taken: free");
    expect(release_mutant(m, &prev) == ST(VIBEOS_STATUS_MUTANT_NOT_OWNED),
           "a free mutant cannot be released");
    expect(wait1(m, 0) == ST(VIBEOS_STATUS_WAIT_0) && mutant_count(m, &owned) == 0 && owned == 1,
           "a wait on a free mutant takes it");

    /* Another process, the same name: a different owner. */
    b = kf_spawn(51, 51);
    kf_set_current(b);
    expect(nt(VIBEOS_NT_NR_NtOpenMutant, kf_ualloc(8), VIBEOS_MUTANT_ALL_ACCESS,
              oattr("\\BaseNamedObjects\\mu", 0), 0, 0) == ST(VIBEOS_STATUS_SUCCESS),
           "opened by name from another process");
    expect(nt(VIBEOS_NT_NR_NtOpenMutant, kf_ualloc(8), 0, oattr("\\BaseNamedObjects\\mu", 0), 0, 0) ==
                   ST(VIBEOS_STATUS_ACCESS_DENIED) &&
               nt(VIBEOS_NT_NR_NtOpenMutant, kf_ualloc(8), VIBEOS_SYNCHRONIZE | 2u,
                  oattr("\\BaseNamedObjects\\mu", 0), 0, 0) == ST(VIBEOS_STATUS_ACCESS_DENIED) &&
               nt(VIBEOS_NT_NR_NtOpenMutant, kf_ualloc(8), VIBEOS_ACCESS_SYSTEM_SECURITY,
                  oattr("\\BaseNamedObjects\\mu", 0), 0, 0) == ST(VIBEOS_STATUS_PRIVILEGE_NOT_HELD),
           "for nothing, or for a right a mutant has not, it is not opened");
    expect(create_mutant(&other, oattr("\\BaseNamedObjects\\mu", 0), 1) ==
               ST(VIBEOS_STATUS_OBJECT_NAME_COLLISION), "made again by name without OBJ_OPENIF: a collision");
    expect(create_mutant(&other, oattr("\\BaseNamedObjects\\mu", VIBEOS_OBJ_OPENIF), 1) ==
               ST(VIBEOS_STATUS_OBJECT_NAME_EXISTS) && mutant_count(other, &owned) == 0 &&
               owned == 0, "created again by name: the existing one, its owner unchanged");
    expect(wait1(other, 0) == ST(VIBEOS_STATUS_TIMEOUT), "held by somebody else: the wait times out");
    expect(release_mutant(other, &prev) == ST(VIBEOS_STATUS_MUTANT_NOT_OWNED),
           "only the owner releases");
    kf_set_current(a);
    expect(release_mutant(m, &prev) == ST(VIBEOS_STATUS_SUCCESS), "the owner releases it");

    /* #147: the owner ends holding it - the next waiter takes it, abandoned. */
    expect(wait1(m, 0) == ST(VIBEOS_STATUS_WAIT_0), "taken again by its creator");
    vibeos_nt_thread_exit(a);
    kf_set_current(b);
    expect(wait1(other, 0) == ST(VIBEOS_STATUS_ABANDONED_WAIT_0),
           "its owner ended: the waiter gets it, told it was abandoned");
    expect(mutant_count(other, &owned) == 0 && owned == 1, "and owns it");
    expect(release_mutant(other, &prev) == ST(VIBEOS_STATUS_SUCCESS), "and can release it");
    kf_set_current(a);
}

static long create_semaphore(uint64_t *h, int32_t initial, int32_t maximum) {
    uint64_t out = kf_ualloc(8), arg = 0xFFFFFFFF00000000ull | (uint32_t)maximum;
    long r;

    kf_next_sp(stack_args_(&arg, 1));
    r = nt(VIBEOS_NT_NR_NtCreateSemaphore, out, VIBEOS_SEMAPHORE_ALL_ACCESS, 0,
           0xFFFFFFFF00000000ull | (uint32_t)initial, 0);
    *h = *(uint64_t *)kf_uptr(out);
    return r;
}

static int32_t semaphore_count(uint64_t h) {
    uint64_t buf = kf_ualloc(8);

    kf_next_sp(stack_args_(&g_zero5, 1));
    if (nt(VIBEOS_NT_NR_NtQuerySemaphore, h, 0, buf, 8, 0) != ST(VIBEOS_STATUS_SUCCESS)) {
        return -99;
    }
    return ((const vibeos_nt_semaphore_basic_t *)kf_uptr(buf))->current_count;
}

static void t_semaphores(void) {
    uint64_t s, prev = kf_ualloc(4);
    uint32_t woken;
    kf_outcome_t how;

    fresh(52);
    expect(create_semaphore(&s, 3, 2) == ST(VIBEOS_STATUS_INVALID_PARAMETER),
           "an initial count above the maximum is refused");
    expect(create_semaphore(&s, 0, 0) == ST(VIBEOS_STATUS_INVALID_PARAMETER),
           "a maximum of zero is refused");
    expect(create_semaphore(&s, 1, 2) == ST(VIBEOS_STATUS_SUCCESS) && semaphore_count(s) == 1,
           "one of two");
    expect(wait1(s, 0) == ST(VIBEOS_STATUS_WAIT_0) && semaphore_count(s) == 0,
           "a wait takes one");
    expect(wait1(s, 0) == ST(VIBEOS_STATUS_TIMEOUT), "none left: the wait times out");
    expect(nt(VIBEOS_NT_NR_NtReleaseSemaphore, s, 0xFFFFFFFF00000003ull, prev, 0, 0) ==
               ST(VIBEOS_STATUS_SEMAPHORE_LIMIT_EXCEEDED) && semaphore_count(s) == 0,
           "a release past the maximum is refused and changes nothing");
    expect(nt(VIBEOS_NT_NR_NtReleaseSemaphore, s, 2, prev, 0, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
               *(int32_t *)kf_uptr(prev) == 0 && semaphore_count(s) == 2,
           "a release up to the maximum, reporting the count before it");
    expect(nt(VIBEOS_NT_NR_NtReleaseSemaphore, s, 0, prev, 0, 0) ==
               ST(VIBEOS_STATUS_INVALID_PARAMETER), "a release of none is refused");
    (void)wait1(s, 0);
    (void)wait1(s, 0);
    (void)nt(VIBEOS_NT_NR_NtWaitForSingleObject, s, 0, 0, 0, &how);
    woken = kf_wakes();
    (void)nt(VIBEOS_NT_NR_NtReleaseSemaphore, s, 1, 0, 0, 0);
    expect(how == KF_BLOCKED && kf_wakes() == woken + 1u, "a release is heard at once by who waits for it");
}

/* Sleep: a relative interval passes on the clock before the call returns. */
static void t_delay(void) {
    uint64_t t = kf_ualloc(8), before;

    fresh(53);
    *(int64_t *)kf_uptr(t) = -1500000;   /* 150 ms, 15 ticks at 100 Hz */
    before = ks_ticks();
    expect(nt(VIBEOS_NT_NR_NtDelayExecution, 0, t, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
               ks_ticks() - before >= 15u, "a delay of 150 ms lets 15 ticks pass");
    *(int64_t *)kf_uptr(t) = 0;
    before = ks_ticks();
    expect(nt(VIBEOS_NT_NR_NtDelayExecution, 0, t, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
               ks_ticks() - before <= 1u, "a delay of zero gives up a tick and no more");
    expect(nt(VIBEOS_NT_NR_NtDelayExecution, 0, 0, 0, 0, 0) == ST(VIBEOS_STATUS_ACCESS_VIOLATION),
           "no interval is a bad pointer");
}

static void t_handles_and_names(void) {
    uint64_t a, b, c, out = kf_ualloc(8), oa;
    long r;

    fresh(41);
    expect(create_event(&a, VIBEOS_EVENT_QUERY_STATE, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
           nt(VIBEOS_NT_NR_NtSetEvent, a, 0, 0, 0, 0) == ST(VIBEOS_STATUS_ACCESS_DENIED),
           "a handle without EVENT_MODIFY_STATE cannot set");
    expect(wait1(a, 0) == ST(VIBEOS_STATUS_ACCESS_DENIED), "nor wait, without SYNCHRONIZE");
    expect(event_state(a) == 0, "but can query: it was granted that");
    expect(nt(VIBEOS_NT_NR_NtSetEvent, 8, 0, 0, 0, 0) == ST(VIBEOS_STATUS_OBJECT_TYPE_MISMATCH),
           "the console's handle is not an event");

    /* Duplicating: the same object, the rights asked for or the same ones. */
    kf_next_sp(stack_args_((const uint64_t[3]){ VIBEOS_EVENT_ALL_ACCESS, 0, VIBEOS_DUPLICATE_SAME_ACCESS }, 3));
    expect(nt(VIBEOS_NT_NR_NtDuplicateObject, VIBEOS_NT_CURRENT_PROCESS, a,
              VIBEOS_NT_CURRENT_PROCESS, out, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
           *(uint64_t *)kf_uptr(out) != a &&
           nt(VIBEOS_NT_NR_NtSetEvent, *(uint64_t *)kf_uptr(out), 0, 0, 0, 0) ==
               ST(VIBEOS_STATUS_ACCESS_DENIED), "SAME_ACCESS copies the rights, not more");
    /* A handle limited to querying is not widened by duplicating it (#170). */
    kf_next_sp(stack_args_((const uint64_t[3]){ VIBEOS_GENERIC_ALL, 0, VIBEOS_DUPLICATE_CLOSE_SOURCE }, 3));
    expect(nt(VIBEOS_NT_NR_NtDuplicateObject, VIBEOS_NT_CURRENT_PROCESS, a,
              VIBEOS_NT_CURRENT_PROCESS, out, 0) == ST(VIBEOS_STATUS_ACCESS_DENIED),
           "a duplicate asking for more than its source had is ACCESS_DENIED (#170)");
    kf_next_sp(stack_args_((const uint64_t[3]){ VIBEOS_EVENT_QUERY_STATE, 0, VIBEOS_DUPLICATE_CLOSE_SOURCE }, 3));
    expect(nt(VIBEOS_NT_NR_NtDuplicateObject, VIBEOS_NT_CURRENT_PROCESS, a,
              VIBEOS_NT_CURRENT_PROCESS, out, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
           event_state(*(uint64_t *)kf_uptr(out)) == 0 && *(uint64_t *)kf_uptr(out) == a &&
           nt(VIBEOS_NT_NR_NtClose, a, 0, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
           nt(VIBEOS_NT_NR_NtClose, a, 0, 0, 0, 0) == ST(VIBEOS_STATUS_INVALID_HANDLE),
           "and one within them is given, in the place of the source CLOSE_SOURCE closed");
    expect(nt(VIBEOS_NT_NR_NtClose, VIBEOS_NT_CURRENT_PROCESS, 0, 0, 0, 0) ==
               ST(VIBEOS_STATUS_SUCCESS), "closing the process's pseudo-handle closes nothing");
    expect(create_event(&a, VIBEOS_EVENT_ALL_ACCESS, 0, VIBEOS_NT_NOTIFICATION_EVENT, 1) ==
                   ST(VIBEOS_STATUS_SUCCESS) &&
               wait1(a + 1u, 0) == ST(VIBEOS_STATUS_WAIT_0) && wait1(a + 3u, 0) == ST(VIBEOS_STATUS_WAIT_0) &&
               nt(VIBEOS_NT_NR_NtClose, a + 2u, 0, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
               wait1(a, 0) == ST(VIBEOS_STATUS_INVALID_HANDLE),
           "the low two bits of a handle are the program's own mark, and not looked at");

    /* Names. */
    oa = oattr("\\BaseNamedObjects\\vibe", VIBEOS_OBJ_CASE_INSENSITIVE);
    expect(create_event(&b, VIBEOS_EVENT_ALL_ACCESS, oa, VIBEOS_NT_NOTIFICATION_EVENT, 0) ==
               ST(VIBEOS_STATUS_SUCCESS), "a named event");
    {
        /* Another user finding it by name may wait on it and no more (#170). */
        vibeos_cred_t *cr = &ks_ps(ks_current())->cred;
        uint32_t saved = cr->euid;
        uint64_t d = 0;

        cr->euid = 1000u;
        expect(create_event(&d, VIBEOS_EVENT_ALL_ACCESS, oattr("\\BaseNamedObjects\\vibe",
                                                               VIBEOS_OBJ_CASE_INSENSITIVE | VIBEOS_OBJ_OPENIF),
                            VIBEOS_NT_NOTIFICATION_EVENT, 0) == ST(VIBEOS_STATUS_ACCESS_DENIED),
               "another user opening a named event for all access is ACCESS_DENIED (#170)");
        expect(create_event(&d, VIBEOS_SYNCHRONIZE, oattr("\\BaseNamedObjects\\vibe",
                                                          VIBEOS_OBJ_CASE_INSENSITIVE | VIBEOS_OBJ_OPENIF),
                            VIBEOS_NT_NOTIFICATION_EVENT, 0) == ST(VIBEOS_STATUS_OBJECT_NAME_EXISTS) &&
                   nt(VIBEOS_NT_NR_NtSetEvent, d, 0, 0, 0, 0) == ST(VIBEOS_STATUS_ACCESS_DENIED) &&
                   nt(VIBEOS_NT_NR_NtClose, d, 0, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS),
               "and may open it to wait on");
        cr->euid = saved;
        {
            /* A session's names are the user's; Global\ ones everybody's (M-282). */
            uint64_t g = 0, mine = 0, his = 0, own = oattr("\\Sessions\\1\\BaseNamedObjects\\app", 0),
                     all = oattr("\\Sessions\\1\\BaseNamedObjects\\Global\\app", VIBEOS_OBJ_OPENIF);

            expect(create_event(&mine, VIBEOS_EVENT_ALL_ACCESS, own, VIBEOS_NT_NOTIFICATION_EVENT, 0) ==
                           ST(VIBEOS_STATUS_SUCCESS) &&
                       create_event(&g, VIBEOS_EVENT_ALL_ACCESS, all, VIBEOS_NT_NOTIFICATION_EVENT, 0) ==
                           ST(VIBEOS_STATUS_SUCCESS), "a user's own name and a Global one");
            cr->euid = 1000u;
            expect(nt(VIBEOS_NT_NR_NtOpenEvent, out, VIBEOS_SYNCHRONIZE, own, 0, 0) ==
                       ST(VIBEOS_STATUS_OBJECT_NAME_NOT_FOUND), "another user does not find the first");
            expect(create_event(&his, VIBEOS_EVENT_ALL_ACCESS, own, VIBEOS_NT_NOTIFICATION_EVENT, 0) ==
                       ST(VIBEOS_STATUS_SUCCESS), "and makes one of the same name, for itself");
            expect(create_event(&d, VIBEOS_SYNCHRONIZE, all, VIBEOS_NT_NOTIFICATION_EVENT, 0) ==
                       ST(VIBEOS_STATUS_OBJECT_NAME_EXISTS), "the Global one is there for both");
            (void)nt(VIBEOS_NT_NR_NtClose, d, 0, 0, 0, 0);
            (void)nt(VIBEOS_NT_NR_NtClose, his, 0, 0, 0, 0);
            cr->euid = saved;
            (void)nt(VIBEOS_NT_NR_NtClose, mine, 0, 0, 0, 0);
            (void)nt(VIBEOS_NT_NR_NtClose, g, 0, 0, 0, 0);
        }
    }
    r = create_event(&c, VIBEOS_EVENT_ALL_ACCESS, oattr("\\BaseNamedObjects\\VIBE",
                                                        VIBEOS_OBJ_CASE_INSENSITIVE | VIBEOS_OBJ_OPENIF),
                     VIBEOS_NT_SYNCHRONIZATION_EVENT, 1);
    expect(r == ST(VIBEOS_STATUS_OBJECT_NAME_EXISTS) && c != b,
           "creating it again opens it, says it existed, and is another handle");
    (void)nt(VIBEOS_NT_NR_NtSetEvent, c, 0, 0, 0, 0);
    expect(event_state(b) == 1 && wait1(c, 0) == ST(VIBEOS_STATUS_WAIT_0) && event_state(b) == 1,
           "one object: set through one handle, seen through the other - still a notification event");
    expect(nt(VIBEOS_NT_NR_NtOpenEvent, out, VIBEOS_EVENT_ALL_ACCESS,
              oattr("\\BaseNamedObjects\\vibe", 0), 0, 0) == ST(VIBEOS_STATUS_SUCCESS),
           "opened by its name");
    expect(nt(VIBEOS_NT_NR_NtOpenEvent, out, VIBEOS_EVENT_ALL_ACCESS,
              oattr("\\BaseNamedObjects\\nobody", 0), 0, 0) ==
               ST(VIBEOS_STATUS_OBJECT_NAME_NOT_FOUND), "a name nothing has");
    expect(nt(VIBEOS_NT_NR_NtOpenEvent, out, VIBEOS_EVENT_ALL_ACCESS, oattr("relative", 0), 0, 0) ==
               ST(VIBEOS_STATUS_OBJECT_PATH_SYNTAX_BAD), "a name that is not a path");
    (void)nt(VIBEOS_NT_NR_NtClose, *(uint64_t *)kf_uptr(out), 0, 0, 0, 0);
    (void)nt(VIBEOS_NT_NR_NtClose, b, 0, 0, 0, 0);
    expect(nt(VIBEOS_NT_NR_NtOpenEvent, out, VIBEOS_EVENT_ALL_ACCESS,
              oattr("\\BaseNamedObjects\\vibe", 0), 0, 0) == ST(VIBEOS_STATUS_SUCCESS),
           "a name lives while any handle does");
    (void)nt(VIBEOS_NT_NR_NtClose, *(uint64_t *)kf_uptr(out), 0, 0, 0, 0);
    (void)nt(VIBEOS_NT_NR_NtClose, c, 0, 0, 0, 0);
    expect(nt(VIBEOS_NT_NR_NtOpenEvent, out, VIBEOS_EVENT_ALL_ACCESS,
              oattr("\\BaseNamedObjects\\vibe", 0), 0, 0) ==
               ST(VIBEOS_STATUS_OBJECT_NAME_NOT_FOUND), "and goes with the last");

    /* Case: a name made without OBJ_CASE_INSENSITIVE, asked for in another
     * case by a caller that did not ask for it either, is another name. */
    expect(create_event(&b, VIBEOS_EVENT_ALL_ACCESS, oattr("\\BaseNamedObjects\\Exact", 0),
                        0, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
           nt(VIBEOS_NT_NR_NtOpenEvent, out, VIBEOS_EVENT_ALL_ACCESS,
              oattr("\\BaseNamedObjects\\EXACT", 0), 0, 0) ==
               ST(VIBEOS_STATUS_OBJECT_NAME_NOT_FOUND) &&
           nt(VIBEOS_NT_NR_NtOpenEvent, out, VIBEOS_EVENT_ALL_ACCESS,
              oattr("\\BaseNamedObjects\\EXACT", VIBEOS_OBJ_CASE_INSENSITIVE), 0, 0) ==
               ST(VIBEOS_STATUS_SUCCESS),
           "case matters unless somebody asked for it not to");
}

/* An object's attributes in the directory held by `dir`. */
static uint64_t oattr_in(uint64_t dir, const char *name, uint32_t attributes) {
    uint64_t oa = oattr(name, attributes);

    *(uint64_t *)(void *)((uint8_t *)kf_uptr(oa) + VIBEOS_OA_ROOT_DIRECTORY) = dir;
    return oa;
}

static uint64_t name_str(const char *s) {
    return *(uint64_t *)(void *)((uint8_t *)kf_uptr(oattr(s, 0)) + VIBEOS_OA_OBJECT_NAME);
}

static uint32_t ob_make_(uint32_t nr, uint64_t *h, uint64_t oa, const char *target) {
    uint64_t out = kf_ualloc(8);
    long r = nt(nr, out, 1u, oa, target ? name_str(target) : 0, 0);

    *h = *(uint64_t *)kf_uptr(out);
    return (uint32_t)r;
}

#define MKDIR(h, oa) ob_make_(VIBEOS_NT_NR_NtCreateDirectoryObject, h, oa, 0)
#define OPENDIR(h, oa) ob_make_(VIBEOS_NT_NR_NtOpenDirectoryObject, h, oa, 0)
#define MKLINK(h, oa, t) ob_make_(VIBEOS_NT_NR_NtCreateSymbolicLinkObject, h, oa, t)
#define OPENLINK(h, oa) ob_make_(VIBEOS_NT_NR_NtOpenSymbolicLinkObject, h, oa, 0)

static uint32_t mkevent(uint64_t *h, uint64_t oa) {
    return (uint32_t)create_event(h, VIBEOS_EVENT_ALL_ACCESS, oa, VIBEOS_NT_NOTIFICATION_EVENT, 0);
}

static uint32_t openevent(uint64_t oa) {
    uint64_t out = kf_ualloc(8);
    long r = nt(VIBEOS_NT_NR_NtOpenEvent, out, VIBEOS_SYNCHRONIZE, oa, 0, 0);

    if (r == 0) {
        (void)nt(VIBEOS_NT_NR_NtClose, *(uint64_t *)kf_uptr(out), 0, 0, 0, 0);
    }
    return (uint32_t)r;
}

static uint32_t querydir(uint64_t dir, uint64_t buf, uint32_t len, uint64_t single, uint64_t restart, uint64_t ctx,
                         uint64_t ret) {
    kf_next_sp(stack_args_((const uint64_t[3]){ restart, ctx, ret }, 3));
    return (uint32_t)nt(VIBEOS_NT_NR_NtQueryDirectoryObject, dir, buf, len, single, 0);
}

/* Directories of objects and links to them (WO-013). */
static void t_namespace(void) {
    const uint64_t buf = kf_ualloc(1024), ctx = kf_ualloc(8), ret = kf_ualloc(8), us = kf_ualloc(VIBEOS_USTR_SIZE);
    uint8_t *b = (uint8_t *)kf_uptr(buf), *u = (uint8_t *)kf_uptr(us);
    uint32_t *c = (uint32_t *)kf_uptr(ctx), *n = (uint32_t *)kf_uptr(ret), all;
    uint64_t dir, sub, e, e2, link, h;
    vibeos_cred_t *cr;

    fresh(57);
    cr = &ks_ps(ks_current())->cred;
    expect(openevent(oattr("\\BaseNamedObjects\\d\\e", 0)) == VIBEOS_STATUS_OBJECT_PATH_NOT_FOUND &&
               openevent(oattr("\\BaseNamedObjects\\\\e", 0)) == VIBEOS_STATUS_OBJECT_NAME_INVALID &&
               openevent(oattr("\\BaseNamedObjects\\", 0)) == VIBEOS_STATUS_OBJECT_NAME_INVALID &&
               openevent(oattr("\\BASENAMEDOBJECTS\\e", 0)) == VIBEOS_STATUS_OBJECT_PATH_NOT_FOUND &&
               openevent(0) == VIBEOS_STATUS_INVALID_PARAMETER,
           "a name in no directory, with a part of nothing, in another case, and none");
    expect(MKDIR(&dir, oattr("\\BaseNamedObjects\\d", 0)) == 0 &&
               MKDIR(&h, oattr("\\BaseNamedObjects\\d", 0)) == VIBEOS_STATUS_OBJECT_NAME_COLLISION &&
               MKDIR(&h, oattr("\\", VIBEOS_OBJ_OPENIF)) == VIBEOS_STATUS_OBJECT_NAME_EXISTS &&
               mkevent(&e, oattr("\\BaseNamedObjects\\d", 0)) == VIBEOS_STATUS_OBJECT_TYPE_MISMATCH,
           "a directory, made once, and no event");
    expect(MKDIR(&sub, oattr_in(dir, "sub", 0)) == 0 && mkevent(&e, oattr_in(sub, "e", 0)) == 0 &&
               openevent(oattr("\\BaseNamedObjects\\d\\sub\\e", 0)) == 0 &&
               openevent(oattr_in(dir, "sub\\e", 0)) == 0 &&
               openevent(oattr_in(dir, "\\e", 0)) == VIBEOS_STATUS_OBJECT_PATH_SYNTAX_BAD &&
               openevent(oattr("\\BaseNamedObjects\\d\\sub\\e\\x", 0)) == VIBEOS_STATUS_OBJECT_TYPE_MISMATCH &&
               openevent(oattr_in(e, "x", 0)) == VIBEOS_STATUS_OBJECT_TYPE_MISMATCH,
           "names in a directory by its handle, and by the whole path; none in an event");
    expect(OPENDIR(&h, oattr_in(h, 0, 0)) == VIBEOS_STATUS_OBJECT_NAME_INVALID && OPENDIR(&h, oattr_in(dir, "", 0)) == 0 &&
               openevent(oattr_in(h, "sub\\e", 0)) == 0, "an empty name in a directory is the directory");
    (void)nt(VIBEOS_NT_NR_NtClose, h, 0, 0, 0, 0);
    expect(mkevent(&h, oattr_in(0xDEAD0u, "", 0)) == 0 && openevent(oattr_in(h, "", 0)) == VIBEOS_STATUS_OBJECT_TYPE_MISMATCH &&
               mkevent(&e2, oattr_in(0xDEAD0u, "x", 0)) == VIBEOS_STATUS_INVALID_HANDLE,
           "what has no name is made in no directory, and opened in one");
    (void)nt(VIBEOS_NT_NR_NtClose, h, 0, 0, 0, 0);
    /* Two names that are one to who does not mind case: the later. */
    expect(mkevent(&h, oattr("\\BaseNamedObjects\\d\\two", 0)) == 0 &&
               MKDIR(&e2, oattr("\\BaseNamedObjects\\d\\Two", 0)) == 0 &&
               openevent(oattr("\\BaseNamedObjects\\d\\TWO", VIBEOS_OBJ_CASE_INSENSITIVE)) ==
                   VIBEOS_STATUS_OBJECT_TYPE_MISMATCH &&
               openevent(oattr("\\BaseNamedObjects\\d\\two", 0)) == 0, "of two in different cases, the later");
    (void)nt(VIBEOS_NT_NR_NtClose, h, 0, 0, 0, 0);
    (void)nt(VIBEOS_NT_NR_NtClose, e2, 0, 0, 0, 0);
    /* Links. */
    expect(OPENLINK(&link, oattr("\\BaseNamedObjects\\Local", 0)) == 0 &&
               openevent(oattr_in(link, "d\\sub\\e", 0)) == VIBEOS_STATUS_OBJECT_TYPE_MISMATCH &&
               openevent(oattr("\\BaseNamedObjects\\Local\\d\\sub\\e", 0)) == 0 &&
               openevent(oattr("\\Sessions\\1\\BaseNamedObjects\\Global\\d\\sub\\e", 0)) == 0,
           "a link is walked through, and is not a directory");
    expect(mkevent(&h, oattr("\\BaseNamedObjects\\Session\\1\\far", 0)) == 0 &&
               openevent(oattr("\\Sessions\\1\\BaseNamedObjects\\far", 0)) == 0,
           "and one after another, to the session's own names");
    (void)nt(VIBEOS_NT_NR_NtClose, h, 0, 0, 0, 0);
    (void)nt(VIBEOS_NT_NR_NtClose, link, 0, 0, 0, 0);
    expect(MKLINK(&link, oattr("\\DosDevices\\l", 0), "\\BaseNamedObjects\\d") == 0 &&
               openevent(oattr("\\??\\l\\sub\\e", 0)) == 0 &&
               mkevent(&e2, oattr("\\??\\l\\sub\\e", 0)) == VIBEOS_STATUS_OBJECT_NAME_COLLISION &&
               MKLINK(&h, oattr("\\??\\l", 0), "\\x") == VIBEOS_STATUS_OBJECT_NAME_COLLISION &&
               MKLINK(&h, oattr("\\??\\l", VIBEOS_OBJ_OPENIF), "\\x") == 0 &&
               MKLINK(&h, oattr("\\??\\m", 0), "") == VIBEOS_STATUS_INVALID_PARAMETER,
           "one made here: what it points to is found through it");
    *(uint64_t *)(void *)(u + VIBEOS_USTR_BUFFER) = buf;
    *(uint16_t *)(void *)(u + VIBEOS_USTR_LENGTH) = 0x4444;
    *(uint16_t *)(void *)(u + VIBEOS_USTR_MAXIMUM) = 38;
    expect(nt(VIBEOS_NT_NR_NtQuerySymbolicLinkObject, link, us, ret, 0, 0) == ST(VIBEOS_STATUS_BUFFER_TOO_SMALL) &&
               *n == 40u && *(uint16_t *)(void *)(u + VIBEOS_USTR_LENGTH) == 0x4444,
           "a link's target in too little room: how much it takes, and the string as it was");
    *(uint16_t *)(void *)(u + VIBEOS_USTR_MAXIMUM) = 40;
    expect(nt(VIBEOS_NT_NR_NtQuerySymbolicLinkObject, link, us, ret, 0, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
               *(uint16_t *)(void *)(u + VIBEOS_USTR_LENGTH) == 38u && b[0] == '\\' && b[36] == 'd' && b[38] == 0,
           "and in enough");
    {
        uint64_t a = 0, z = 0;

        expect(MKLINK(&a, oattr("\\??\\a", 0), "\\??\\z") == 0 && MKLINK(&z, oattr("\\??\\z", 0), "\\??\\a") == 0 &&
                   openevent(oattr("\\??\\a\\e", 0)) == VIBEOS_STATUS_OBJECT_NAME_INVALID,
               "two links to each other are followed so many times and no more");
        (void)nt(VIBEOS_NT_NR_NtClose, a, 0, 0, 0, 0);
        (void)nt(VIBEOS_NT_NR_NtClose, z, 0, 0, 0, 0);
    }
    (void)nt(VIBEOS_NT_NR_NtClose, link, 0, 0, 0, 0);
    (void)nt(VIBEOS_NT_NR_NtClose, h, 0, 0, 0, 0);
    /* Listing one. */
    (void)mkevent(&e2, oattr_in(dir, "second", 0));
    *c = 7;
    memset(b, 0xCC, 1024);
    expect(querydir(dir, buf, 1024, 1, 1, ctx, ret) == 0 && *c == 1u && *(uint16_t *)(void *)b == 6u &&
               *(uint16_t *)(void *)(b + 16) == 18u && *(uint64_t *)(void *)(b + 32) == 0u &&
               *n == 64u + 8u + 20u && *(uint16_t *)(void *)((uint8_t *)kf_uptr(*(uint64_t *)(void *)(b + 8))) == 's',
           "the first name and its type, then an empty record");
    expect(querydir(dir, buf, 91, 1, 1, ctx, ret) == VIBEOS_STATUS_BUFFER_TOO_SMALL && *n == 92u && *c == 1u &&
               querydir(dir, buf, 1024, 1, 0, ctx, ret) == 0 && *c == 2u && *(uint16_t *)(void *)b == 12u &&
               querydir(dir, buf, 1024, 1, 0, ctx, ret) == VIBEOS_STATUS_NO_MORE_ENTRIES && *c == 2u && *n == 32u,
           "one byte short, the second, and then no more");
    expect(querydir(dir, buf, 1024, 0, 1, ctx, ret) == 0 && *c == 2u && *(uint16_t *)(void *)(b + 32) == 12u &&
               *(uint64_t *)(void *)(b + 64) == 0u, "both at once");
    all = *n;
    memset(b, 0xCC, 1024);
    expect(querydir(dir, buf, all - 1u, 0, 1, ctx, ret) == VIBEOS_STATUS_MORE_ENTRIES && *c == 1u && *n < all &&
               *(uint64_t *)(void *)(b + 32) == 0u && b[all - 1u] == 0xCC,
           "a byte short of both: the first, and that there are more");
    /* Whose they are. */
    expect(OPENDIR(&link, oattr("\\BaseNamedObjects", 0)) == 0, "one of the system's, held by root");
    cr->euid = 1000u;
    expect(mkevent(&h, oattr("\\BaseNamedObjects\\d\\mine", 0)) == VIBEOS_STATUS_ACCESS_DENIED &&
               mkevent(&h, oattr("\\mine", 0)) == VIBEOS_STATUS_ACCESS_DENIED &&
               mkevent(&h, oattr("\\BaseNamedObjects\\mine", 0)) == 0,
           "a user adds no name to another's directory, nor to the system's root");
    (void)nt(VIBEOS_NT_NR_NtClose, h, 0, 0, 0, 0);
    expect(OPENDIR(&h, oattr("\\BaseNamedObjects", 0)) == 0, "and may look in the ones that are everybody's");
    (void)nt(VIBEOS_NT_NR_NtClose, h, 0, 0, 0, 0);
    cr->euid = 0;
    (void)nt(VIBEOS_NT_NR_NtClose, link, 0, 0, 0, 0);
    /* A directory made again is another: what was left in the first is not in it. */
    (void)nt(VIBEOS_NT_NR_NtClose, dir, 0, 0, 0, 0);
    expect(MKDIR(&dir, oattr("\\BaseNamedObjects\\d", 0)) == 0 &&
               openevent(oattr_in(dir, "second", 0)) == VIBEOS_STATUS_OBJECT_NAME_NOT_FOUND,
           "a directory made again under its name starts empty");
    (void)nt(VIBEOS_NT_NR_NtClose, dir, 0, 0, 0, 0);
    (void)nt(VIBEOS_NT_NR_NtClose, sub, 0, 0, 0, 0);
    (void)nt(VIBEOS_NT_NR_NtClose, e, 0, 0, 0, 0);
    (void)nt(VIBEOS_NT_NR_NtClose, e2, 0, 0, 0, 0);
}

/* ---- files and image sections (W2) ----------------------------------------------- */

static long open_file(uint64_t *h, uint32_t access, const char *nt_path) {
    uint64_t out = kf_ualloc(8), iosb = kf_ualloc(16);
    uint64_t rest[2] = { 7u, 0x20u };   /* share access, open options */
    long r;

    kf_next_sp(stack_args(rest, 2));
    r = nt(VIBEOS_NT_NR_NtOpenFile, out, access, oattr(nt_path, VIBEOS_OBJ_CASE_INSENSITIVE),
           iosb, 0);
    *h = *(uint64_t *)kf_uptr(out);
    return r;
}

/* NtCreateFile: the handle, and what the status block's Information said. */
/* The ShareAccess create_file passes: everything, unless a test says. */
static uint32_t g_share = 7u;

static uint32_t g_attributes;   /* NtCreateFile's FileAttributes */

static long create_file(uint64_t *h, uint64_t *info, uint32_t access, const char *nt_path,
                        uint32_t disposition, uint32_t options) {
    uint64_t out = kf_ualloc(8), iosb = kf_ualloc(16);
    uint64_t rest[7] = { 0, g_attributes, g_share, disposition, options, 0, 0 };
    long r;

    kf_next_sp(stack_args(rest, 7));
    r = nt(VIBEOS_NT_NR_NtCreateFile, out, access, oattr(nt_path, VIBEOS_OBJ_CASE_INSENSITIVE), iosb, 0);
    *h = *(uint64_t *)kf_uptr(out);
    *info = ((uint64_t *)kf_uptr(iosb))[1];
    return r;
}

/* W4 step 1: the dispositions, the options, and what each says it did. */
static void t_create_file(void) {
    const uint32_t rw = VIBEOS_GENERIC_READ | VIBEOS_GENERIC_WRITE;
    uint64_t h = 0, info = 9;

    fresh(43);
    kf_fs_add("/w4", 0, 0, 1);
    expect(create_file(&h, &info, rw, "\\??\\C:\\w4\\a.txt", 2, 0x40) == ST(VIBEOS_STATUS_SUCCESS) &&
               info == 2u && nt(VIBEOS_NT_NR_NtClose, h, 0, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS),
           "FILE_CREATE makes a file, and says FILE_CREATED");
    expect(create_file(&h, &info, rw, "\\??\\C:\\w4\\a.txt", 2, 0) == ST(VIBEOS_STATUS_OBJECT_NAME_COLLISION),
           "FILE_CREATE of a name that exists is a collision");
    expect(create_file(&h, &info, rw, "\\??\\C:\\w4\\none.txt", 1, 0) ==
               ST(VIBEOS_STATUS_OBJECT_NAME_NOT_FOUND) &&
           create_file(&h, &info, rw, "\\??\\C:\\w4\\none.txt", 4, 0) ==
               ST(VIBEOS_STATUS_OBJECT_NAME_NOT_FOUND),
           "FILE_OPEN and FILE_OVERWRITE want the file to exist");
    expect(create_file(&h, &info, rw, "\\??\\C:\\w4\\a.txt", 3, 0) == ST(VIBEOS_STATUS_SUCCESS) && info == 1u &&
               nt(VIBEOS_NT_NR_NtClose, h, 0, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
           create_file(&h, &info, rw, "\\??\\C:\\w4\\a.txt", 5, 0) == ST(VIBEOS_STATUS_SUCCESS) && info == 3u &&
               nt(VIBEOS_NT_NR_NtClose, h, 0, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
           create_file(&h, &info, rw, "\\??\\C:\\w4\\a.txt", 0, 0) == ST(VIBEOS_STATUS_SUCCESS) && info == 0u &&
               nt(VIBEOS_NT_NR_NtClose, h, 0, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS),
           "FILE_OPEN_IF opens, FILE_OVERWRITE_IF overwrites, FILE_SUPERSEDE supersedes");
    expect(create_file(&h, &info, VIBEOS_GENERIC_READ, "\\??\\C:\\w4\\d", 2, 0x1) == ST(VIBEOS_STATUS_SUCCESS) &&
               info == 2u && nt(VIBEOS_NT_NR_NtClose, h, 0, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS),
           "FILE_DIRECTORY_FILE with FILE_CREATE makes a directory");
    expect(create_file(&h, &info, VIBEOS_GENERIC_READ, "\\??\\C:\\w4\\d", 1, 0x40) ==
               ST(VIBEOS_STATUS_FILE_IS_A_DIRECTORY) &&
           create_file(&h, &info, VIBEOS_GENERIC_READ, "\\??\\C:\\w4\\a.txt", 1, 0x1) ==
               ST(VIBEOS_STATUS_NOT_A_DIRECTORY),
           "a directory is not a non-directory file, and a file is not a directory");
    expect(create_file(&h, &info, rw, "\\??\\C:\\w4\\b.txt", 6, 0) == ST(VIBEOS_STATUS_INVALID_PARAMETER) &&
           create_file(&h, &info, rw, "\\??\\C:\\w4\\b.txt", 2, 0x41) == ST(VIBEOS_STATUS_INVALID_PARAMETER) &&
           create_file(&h, &info, rw, "\\??\\C:\\w4\\b.txt", 2, 0x1000) == ST(VIBEOS_STATUS_INVALID_PARAMETER),
           "an unknown disposition, both kinds asked, DELETE_ON_CLOSE without DELETE");
    ks_ps(ks_current())->umask = 077u;
    expect(create_file(&h, &info, rw, "\\??\\C:\\w4\\u.txt", 2, 0x40) == ST(VIBEOS_STATUS_SUCCESS) &&
               nt(VIBEOS_NT_NR_NtClose, h, 0, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
               (kf_fs_last_create_mode() & 0777u) == 0600u,
           "a file NT makes takes the process's umask (M-288)");
    ks_ps(ks_current())->umask = 022u;
}

/* NtReadFile or NtWriteFile of `len` bytes at `buf`, at *offset when `offset`
 * is not null, with `event` for completion. The status, and the count. */
static uint32_t g_rw_key;   /* the transfer's Key, 0 for none given */

static long rw_file(int write, uint64_t h, uint64_t event, uint64_t buf, uint32_t len,
                    const uint64_t *offset, uint64_t *count) {
    uint64_t iosb = kf_ualloc(16), off = 0;
    uint64_t rest[5];
    long r;

    if (offset) {
        off = kf_ualloc(8);
        *(uint64_t *)kf_uptr(off) = *offset;
    }
    rest[0] = iosb;
    rest[1] = buf;
    rest[2] = len;
    rest[3] = off;
    rest[4] = 0;
    if (g_rw_key != 0u) {
        rest[4] = kf_ualloc(4);
        *(uint32_t *)kf_uptr(rest[4]) = g_rw_key;
    }
    kf_next_sp(stack_args(rest, 5));
    r = nt(write ? VIBEOS_NT_NR_NtWriteFile : VIBEOS_NT_NR_NtReadFile, h, event, 0, 0, 0);
    *count = ((uint64_t *)kf_uptr(iosb))[1];
    return r;
}

/* W4 step 2: offsets, the two that are not, the end of the file, events. */
static void t_read_write_file(void) {
    const uint32_t rw = VIBEOS_GENERIC_READ | VIBEOS_GENERIC_WRITE;
    uint64_t h = 0, info = 0, n = 0, ev = 0, buf = kf_ualloc(32);
    const uint64_t at4 = 4, end = 0xFFFFFFFFFFFFFFFFull, cur = 0xFFFFFFFFFFFFFFFEull, past = 100;
    char *b = (char *)kf_uptr(buf);

    fresh(44);
    kf_fs_add("/w4", 0, 0, 1);
    expect(create_file(&h, &info, rw, "\\??\\C:\\w4\\rw.txt", 2, 0x40) == ST(VIBEOS_STATUS_SUCCESS),
           "a file to read and write");
    memcpy(b, "abcdefgh", 8);
    expect(rw_file(1, h, 0, buf, 8, 0, &n) == ST(VIBEOS_STATUS_SUCCESS) && n == 8u, "eight bytes at the position");
    memcpy(b, "XY", 2);
    expect(rw_file(1, h, 0, buf, 2, &at4, &n) == ST(VIBEOS_STATUS_SUCCESS) && n == 2u &&
               rw_file(1, h, 0, buf, 2, &end, &n) == ST(VIBEOS_STATUS_SUCCESS),
           "two at offset four, two at the end");
    memset(b, 0, 32);
    expect(rw_file(0, h, 0, buf, 32, &(uint64_t){0}, &n) == ST(VIBEOS_STATUS_SUCCESS) && n == 10u &&
               memcmp(b, "abcdXYghXY", 10) == 0,
           "read back from offset zero: the file is what the writes made it");
    expect(rw_file(0, h, 0, buf, 4, &cur, &n) == ST(VIBEOS_STATUS_END_OF_FILE) && n == 0u &&
               rw_file(0, h, 0, buf, 4, &past, &n) == ST(VIBEOS_STATUS_END_OF_FILE),
           "at the position, now the end, and past the end: STATUS_END_OF_FILE");
    expect(create_event(&ev, 0x1F0003u, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
               rw_file(0, h, ev, buf, 2, &at4, &n) == ST(VIBEOS_STATUS_SUCCESS) && event_state(ev) == 1 &&
               memcmp(b, "XY", 2) == 0,
           "the event is set when the read completes");
}

/* A seeded NT file sequence, with a model that owns both bytes and the
 * shared file position. NtDuplicateObject must create another handle to the
 * same open description; closing the first handle must not invalidate the
 * second. Explicit ByteOffsets and current-position operations are interleaved
 * so the model also checks how each operation changes the shared position. */
static uint32_t nt_model_next(uint32_t *state) {
    uint32_t x = *state;

    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *state = x;
    return x;
}

static void t_nt_file_sequence(void) {
    const uint32_t rw = VIBEOS_GENERIC_READ | VIBEOS_GENERIC_WRITE;
    uint8_t model[16384];
    uint64_t buf, info, h, duplicate, out;
    const uint64_t duplicate_args[3] = { 0, 0, VIBEOS_DUPLICATE_SAME_ACCESS };
    uint32_t seed;

    for (seed = 1; seed <= 8u; seed++) {
        uint32_t state = 0x9E3779B9u ^ (seed * 0x45D9F3Bu);
        uint64_t position = 0, size = 0;
        uint32_t step;
        char path[64];

        fresh(120u + seed);
        kf_fs_add("/w4", 0, 0, 1);
        /* After fresh(), not before the loop (#211): kf_reset() starts the
         * fake's user memory again from its first byte, so a buffer taken
         * before it is handed out a second time by the next allocations -
         * the status block and the ByteOffset rw_file() places for each
         * call. The harness then wrote the offset (or the status) into the
         * first byte of the data it was about to write, and the kernel wrote
         * what it found: it read as NtWriteFile changing its input buffer. */
        buf = kf_ualloc(16384);
        (void)snprintf(path, sizeof(path), "\\??\\C:\\w4\\model-%u.bin", seed);
        expect(create_file(&h, &info, rw, path, 2, 0x40) == ST(VIBEOS_STATUS_SUCCESS),
               "seeded file model: create");
        out = kf_ualloc(8);
        kf_next_sp(stack_args(duplicate_args, 3));
        expect(nt(VIBEOS_NT_NR_NtDuplicateObject, VIBEOS_NT_CURRENT_PROCESS, h,
                  VIBEOS_NT_CURRENT_PROCESS, out, 0) == ST(VIBEOS_STATUS_SUCCESS),
               "seeded file model: duplicate handle");
        duplicate = *(uint64_t *)kf_uptr(out);

        for (step = 0; step < 160u; step++) {
            uint32_t r = nt_model_next(&state);
            uint32_t len = 1u + ((r >> 8) & 7u);
            int write = (r & 3u) != 0u;
            int positional = (r & 0x10u) != 0u;
            uint64_t offset = positional ? (uint64_t)((r >> 16) % (uint32_t)(size + 9u)) : position;
            uint64_t count = 0;
            uint64_t handle = step < 80u && (r & 0x100u) ? h : duplicate;
            uint32_t i;
            long status;

            if (write) {
                uint8_t *bytes = (uint8_t *)kf_uptr(buf);

                uint8_t input[8];

                for (i = 0; i < len; i++) {
                    bytes[i] = (uint8_t)nt_model_next(&state);
                }
                /* Keep the oracle independent of the syscall's input buffer:
                 * the kernel must not be able to change the model's bytes. */
                memcpy(input, bytes, len);
                status = rw_file(1, handle, 0, buf, len, positional ? &offset : 0, &count);
                expect(status == ST(VIBEOS_STATUS_SUCCESS) && count == len,
                       "seeded file model: write result and byte count");
                if (memcmp(bytes, input, len) != 0) {
                    printf("NT model write changed input seed=%u step=%u offset=%llu len=%u handle=%llu positional=%d first=%02x->%02x\n",
                           seed, step, (unsigned long long)offset, len,
                           (unsigned long long)handle, positional, input[0], bytes[0]);
                    for (i = 0; i < len; i++) {
                        if (bytes[i] != input[i]) {
                            printf("NT model write changed byte +%u: %02x->%02x\n",
                                   i, input[i], bytes[i]);
                            break;
                        }
                    }
                }
                expect(memcmp(bytes, input, len) == 0,
                       "seeded file model: write leaves caller buffer unchanged");
                if (offset > size) {
                    memset(model + size, 0, (size_t)(offset - size));
                }
                memcpy(model + offset, input, len);
                if (offset + len > size) {
                    size = offset + len;
                }
                position = offset + len;
            } else {
                uint64_t available = offset < size ? size - offset : 0u;
                uint32_t expected = available < len ? (uint32_t)available : len;
                uint8_t *bytes = (uint8_t *)kf_uptr(buf);

                memset(bytes, 0xA5, len);
                status = rw_file(0, handle, 0, buf, len, positional ? &offset : 0, &count);
                expect(count == expected &&
                           status == ST(expected ? VIBEOS_STATUS_SUCCESS : VIBEOS_STATUS_END_OF_FILE),
                       "seeded file model: read result and byte count");
                if (expected != 0u && memcmp(bytes, model + offset, expected) != 0) {
                    printf("NT model mismatch seed=%u step=%u offset=%llu pos=%llu size=%llu len=%u expected=%u handle=%llu positional=%d\n",
                           seed, step, (unsigned long long)offset, (unsigned long long)position,
                           (unsigned long long)size, len, expected, (unsigned long long)handle, positional);
                    for (i = 0; i < expected; i++) {
                        if (bytes[i] != model[offset + i]) {
                            printf("NT model first byte mismatch at +%u: got=%02x expected=%02x\n",
                                   i, bytes[i], model[offset + i]);
                            break;
                        }
                    }
                    expect(0, "seeded file model: returned bytes");
                }
                if (positional) {
                    position = offset + expected;
                } else if (expected != 0u) {
                    position += expected;
                }
            }
            if (step == 79u) {
                expect(nt(VIBEOS_NT_NR_NtClose, h, 0, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS),
                       "seeded file model: close original while duplicate remains");
            }
        }

        /* A fresh open has its own position; read the whole file at offset
         * zero and compare every byte with the model before closing it. */
        expect(create_file(&h, &info, rw, path, 1, 0x40) == ST(VIBEOS_STATUS_SUCCESS),
               "seeded file model: reopen for final byte comparison");
        {
            uint64_t zero = 0, count = 0;
            long status = rw_file(0, h, 0, buf, (uint32_t)size, &zero, &count);

            expect(status == ST(VIBEOS_STATUS_SUCCESS) && count == size &&
                       memcmp(kf_uptr(buf), model, (size_t)size) == 0,
                   "seeded file model: final contents match independent bytes");
        }
        expect(nt(VIBEOS_NT_NR_NtClose, h, 0, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
                   nt(VIBEOS_NT_NR_NtClose, duplicate, 0, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
                   nt(VIBEOS_NT_NR_NtClose, duplicate, 0, 0, 0, 0) == ST(VIBEOS_STATUS_INVALID_HANDLE),
               "seeded file model: close both handles exactly once");
    }
}

/* NtQueryInformationFile or NtSetInformationFile with class `cls` on `len`
 * bytes at `buf`. The status, and the status block's count. */
static long file_info(int set, uint64_t h, uint64_t buf, uint32_t len, uint32_t cls, uint64_t *count) {
    uint64_t iosb = kf_ualloc(16), rest[1] = { cls };
    long r;

    kf_next_sp(stack_args(rest, 1));
    r = nt(set ? VIBEOS_NT_NR_NtSetInformationFile : VIBEOS_NT_NR_NtQueryInformationFile, h, iosb, buf, len, 0);
    *count = ((uint64_t *)kf_uptr(iosb))[1];
    return r;
}

/* W4 step 3: what a handle says of its file, and what may be set through it. */
static void t_file_information(void) {
    const uint32_t rw = VIBEOS_GENERIC_READ | VIBEOS_GENERIC_WRITE | VIBEOS_DELETE;
    uint64_t h = 0, h2 = 0, info = 0, n = 0, buf = kf_ualloc(256);
    uint8_t *b = (uint8_t *)kf_uptr(buf);
    static const char to[] = "\\??\\C:\\tmp\\moved.txt";
    uint32_t i;

    fresh(45);
    expect(create_file(&h, &info, rw, "\\??\\C:\\tmp\\info.txt", 2, 0x40) == ST(VIBEOS_STATUS_SUCCESS),
           "a file to ask about");
    memcpy(b, "0123456789", 10);
    (void)rw_file(1, h, 0, buf, 10, 0, &n);
    memset(b, 0xEE, 256);
    expect(file_info(0, h, buf, 24, 5, &n) == ST(VIBEOS_STATUS_SUCCESS) && n == 24u &&
               *(uint64_t *)(b + 8) == 10u && b[21] == 0u,
           "FileStandardInformation: ten bytes at the end of the file, not a directory");
    expect(file_info(0, h, buf, 8, 14, &n) == ST(VIBEOS_STATUS_SUCCESS) && *(uint64_t *)b == 10u,
           "FilePositionInformation: after the ten written");
    expect(file_info(0, h, buf, 23, 5, &n) == ST(VIBEOS_STATUS_INFO_LENGTH_MISMATCH) &&
               file_info(0, h, buf, 64, 99, &n) == ST(VIBEOS_STATUS_INVALID_INFO_CLASS),
           "a buffer short of the class is a length mismatch, an unknown class invalid");
    /* The fake's clock may stand at zero, which is no time: 0, as Windows has
     * it, or a time since 1601 - never a raw count of nanoseconds. */
    expect(file_info(0, h, buf, 40, 4, &n) == ST(VIBEOS_STATUS_SUCCESS) &&
               (*(uint32_t *)(b + 32) & ~1u) == 0x20u &&
               (*(uint64_t *)(b + 16) == 0u || *(uint64_t *)(b + 16) >= 116444736000000000ull),
           "FileBasicInformation: an archive file, its write time since 1601");
    /* #150: -1 and 0 leave a time alone; any other negative time is refused. */
    memset(b, 0, 40);
    *(int64_t *)(b + 16) = -1;
    expect(file_info(1, h, buf, 40, 4, &n) == ST(VIBEOS_STATUS_SUCCESS),
           "FileBasicInformation: -1 leaves the write time as it is");
    *(int64_t *)(b + 16) = -2;
    expect(file_info(1, h, buf, 40, 4, &n) == ST(VIBEOS_STATUS_INVALID_PARAMETER),
           "and a negative time is not a time");
    memset(b, 0xEE, 256);
    expect(file_info(0, h, buf, 8, 9, &n) == ST(VIBEOS_STATUS_BUFFER_OVERFLOW) && n == 8u &&
               *(uint32_t *)b == 2u * 13u,
           "FileNameInformation too small: the length, the start, and BUFFER_OVERFLOW");
    expect(file_info(0, h, buf, 64, 9, &n) == ST(VIBEOS_STATUS_SUCCESS) && n == 4u + 26u &&
               b[4] == '\\' && b[6] == 't' && b[12] == '\\',
           "and whole: \\tmp\\info.txt from the volume's root");
    *(uint64_t *)b = 4;
    expect(file_info(1, h, buf, 8, 20, &n) == ST(VIBEOS_STATUS_SUCCESS) &&
               file_info(0, h, buf, 24, 5, &n) == ST(VIBEOS_STATUS_SUCCESS) && *(uint64_t *)(b + 8) == 4u,
           "FileEndOfFileInformation cuts the file to four bytes");
    *(uint64_t *)b = 1;
    expect(file_info(1, h, buf, 8, 14, &n) == ST(VIBEOS_STATUS_SUCCESS) &&
               rw_file(0, h, 0, buf, 3, 0, &n) == ST(VIBEOS_STATUS_SUCCESS) && n == 3u && memcmp(b, "123", 3) == 0,
           "FilePositionInformation moves where the next read starts");
    memset(b, 0, 256);
    b[0] = 0;   /* ReplaceIfExists: no */
    *(uint32_t *)(b + 16) = (uint32_t)(2u * strlen(to));
    for (i = 0; to[i]; i++) {
        b[20u + 2u * i] = (uint8_t)to[i];
    }
    expect(file_info(1, h, buf, 20u + 2u * (uint32_t)strlen(to), 10, &n) == ST(VIBEOS_STATUS_SUCCESS) &&
               create_file(&h2, &info, rw, "\\??\\C:\\tmp\\moved.txt", 1, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
               nt(VIBEOS_NT_NR_NtClose, h2, 0, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
               create_file(&h2, &info, rw, "\\??\\C:\\tmp\\info.txt", 1, 0) ==
                   ST(VIBEOS_STATUS_OBJECT_NAME_NOT_FOUND),
           "FileRenameInformation moves the file to its new name");
    expect(file_info(1, h, buf, 20u + 2u * (uint32_t)strlen(to), 10, &n) == ST(VIBEOS_STATUS_SUCCESS),
           "a file moved onto its own name is where it was asked to be");
    expect(create_file(&h2, &info, rw, "\\??\\C:\\tmp\\nowhere\\a.txt", 1, 0) ==
                   ST(VIBEOS_STATUS_OBJECT_PATH_NOT_FOUND) &&
               create_file(&h2, &info, rw, "\\??\\C:\\tmp\\nowhere\\a.txt", 2, 0) ==
                   ST(VIBEOS_STATUS_OBJECT_PATH_NOT_FOUND),
           "a directory that is not there is the path not found, not the name");
    expect(create_file(&h2, &info, VIBEOS_GENERIC_WRITE, "\\??\\C:\\tmp", 1, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
               rw_file(1, h2, 0, buf, 3, 0, &n) != ST(VIBEOS_STATUS_SUCCESS) &&
               nt(VIBEOS_NT_NR_NtClose, h2, 0, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
               create_file(&h2, &info, VIBEOS_GENERIC_WRITE, "\\??\\C:\\tmp", 5, 0) ==
                   ST(VIBEOS_STATUS_FILE_IS_A_DIRECTORY),
           "a directory opens to be added to; it is not written through, nor overwritten");
    {
        vibeos_cred_t *cr = &ks_ps(ks_current())->cred, saved = *cr;
        uint64_t h3 = 0;
        long as_user;

        expect(create_file(&h2, &info, VIBEOS_GENERIC_READ, "\\??\\C:\\tmp\\roots", 2, 1) == ST(VIBEOS_STATUS_SUCCESS) &&
                   nt(VIBEOS_NT_NR_NtClose, h2, 0, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS), "a directory of root's");
        cr->euid = cr->fsuid = 1000u;
        as_user = create_file(&h2, &info, 2u /* FILE_ADD_FILE */, "\\??\\C:\\tmp\\roots", 1, 0);
        *cr = saved;
        expect(as_user == ST(VIBEOS_STATUS_ACCESS_DENIED), "is not opened by another user to be added to");
        g_share = 0;
        expect(create_file(&h2, &info, VIBEOS_GENERIC_WRITE, "\\??\\NUL", 5, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
                   create_file(&h3, &info, rw, "\\??\\nul", 5, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
                   rw_file(1, h2, 0, buf, 3, 0, &n) == ST(VIBEOS_STATUS_SUCCESS) && n == 3u &&
                   rw_file(0, h3, 0, buf, 3, 0, &n) == ST(VIBEOS_STATUS_END_OF_FILE) &&
                   nt(VIBEOS_NT_NR_NtClose, h2, 0, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
                   nt(VIBEOS_NT_NR_NtClose, h3, 0, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS),
               "NUL is opened by everybody at once, takes what is written and gives nothing");
        g_share = 7u;
    }
    /* WO-070: a second name for the same file. */
    {
        static const char second[] = "\\??\\C:\\tmp\\second.txt";
        const uint32_t bytes = 20u + 2u * (uint32_t)(sizeof(second) - 1u);

        memset(b, 0, 256);
        *(uint32_t *)(b + 16) = bytes - 20u;
        for (i = 0; second[i]; i++) {
            b[20u + 2u * i] = (uint8_t)second[i];
        }
        expect(file_info(1, h, buf, bytes, 11, &n) == ST(VIBEOS_STATUS_SUCCESS) &&
                   create_file(&h2, &info, rw, second, 1, 0) == ST(VIBEOS_STATUS_SUCCESS),
               "FileLinkInformation gives the file a second name");
        expect(file_info(1, h, buf, bytes, 11, &n) == ST(VIBEOS_STATUS_OBJECT_NAME_COLLISION),
               "and not one that is taken");
        expect(file_info(0, h2, buf, 24, 5, &n) == ST(VIBEOS_STATUS_SUCCESS) && *(uint64_t *)(b + 8) == 4u &&
                   *(uint32_t *)(b + 16) == 2u && nt(VIBEOS_NT_NR_NtClose, h2, 0, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS),
               "both name the four bytes, and there are two links");
    }
    /* WO-068: the read-only attribute is kept, and keeps the file. */
    memset(b, 0, 40);
    *(uint32_t *)(b + 32) = 0x01u;
    expect(file_info(1, h, buf, 40, 4, &n) == ST(VIBEOS_STATUS_SUCCESS) &&
               file_info(0, h, buf, 40, 4, &n) == ST(VIBEOS_STATUS_SUCCESS) && (*(uint32_t *)(b + 32) & 1u) == 1u,
           "FileBasicInformation: a file made read-only says so");
    b[0] = 1;
    expect(file_info(1, h, buf, 1, 13, &n) == ST(VIBEOS_STATUS_CANNOT_DELETE),
           "a read-only file is not given up for deletion");
    expect(create_file(&h2, &info, VIBEOS_DELETE, "\\??\\C:\\tmp\\moved.txt", 1, 0x1000u) ==
               ST(VIBEOS_STATUS_CANNOT_DELETE),
           "nor opened to be deleted on close");
    expect(create_file(&h2, &info, VIBEOS_GENERIC_WRITE, "\\??\\C:\\tmp\\moved.txt", 1, 0) ==
                   ST(VIBEOS_STATUS_ACCESS_DENIED) &&
               create_file(&h2, &info, VIBEOS_GENERIC_READ, "\\??\\C:\\tmp\\moved.txt", 5, 0) ==
                   ST(VIBEOS_STATUS_ACCESS_DENIED), "nor to be written or overwritten, by root neither");
    expect(create_file(&h2, &info, VIBEOS_GENERIC_READ,
                       "\\??\\volume{6F69622D-6f73-4943-8a3a-000000000001}\\tmp\\moved.txt", 1, 0) ==
                   ST(VIBEOS_STATUS_SUCCESS) && nt(VIBEOS_NT_NR_NtClose, h2, 0, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
               create_file(&h2, &info, VIBEOS_GENERIC_READ,
                           "\\??\\Volume{6f69622d-6f73-4943-8a3a-000000000002}\\tmp\\moved.txt", 1, 0) ==
                   ST(VIBEOS_STATUS_OBJECT_PATH_NOT_FOUND), "the volume by its own name, and no other one");
    expect(create_file(&h2, &info, rw, "\\??\\C:\\tmp\\wh?t.txt", 2, 0) == ST(VIBEOS_STATUS_OBJECT_NAME_INVALID),
           "no file is made whose name is a pattern");
    g_attributes = 0x01u;
    expect(create_file(&h2, &info, rw, "\\??\\C:\\tmp\\born.txt", 2, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
               file_info(0, h2, buf, 40, 4, &n) == ST(VIBEOS_STATUS_SUCCESS) && (*(uint32_t *)(b + 32) & 1u) == 1u,
           "a file may be made read-only, by a handle that writes it");
    g_attributes = 0;
    expect(nt(VIBEOS_NT_NR_NtClose, h2, 0, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
               create_file(&h2, &info, rw, "\\??\\C:\\tmp\\born.txt", 1, 0) == ST(VIBEOS_STATUS_ACCESS_DENIED),
           "and the next one does not");
    memset(b, 0, 40);
    expect(file_info(1, h, buf, 40, 4, &n) == ST(VIBEOS_STATUS_SUCCESS) &&
               file_info(0, h, buf, 40, 4, &n) == ST(VIBEOS_STATUS_SUCCESS) && (*(uint32_t *)(b + 32) & 1u) == 1u,
           "attributes of zero leave them as they are");
    memset(b, 0, 40);
    *(uint32_t *)(b + 32) = 0x80u;
    expect(file_info(1, h, buf, 40, 4, &n) == ST(VIBEOS_STATUS_SUCCESS) &&
               file_info(0, h, buf, 40, 4, &n) == ST(VIBEOS_STATUS_SUCCESS) && (*(uint32_t *)(b + 32) & 1u) == 0u,
           "FILE_ATTRIBUTE_NORMAL takes it off");
    /* Hidden and system, which no mode says (WO-005). */
    memset(b, 0, 40);
    *(uint32_t *)(b + 32) = 0x06u;
    expect(file_info(1, h, buf, 40, 4, &n) == ST(VIBEOS_STATUS_SUCCESS) &&
               file_info(0, h, buf, 40, 4, &n) == ST(VIBEOS_STATUS_SUCCESS) &&
               (*(uint32_t *)(b + 32) & 0x27u) == 0x26u, "hidden and system are kept, and said");
    expect(nt(VIBEOS_NT_NR_NtQueryAttributesFile, oattr("\\??\\C:\\tmp\\moved.txt", VIBEOS_OBJ_CASE_INSENSITIVE),
              buf, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS) && (*(uint32_t *)(b + 32) & 6u) == 6u,
           "by its name too");
    g_attributes = 0x02u;
    expect(create_file(&h2, &info, rw, "\\??\\C:\\tmp\\moved.txt", 5, 0) == ST(VIBEOS_STATUS_ACCESS_DENIED),
           "written over by one who calls it hidden and not a system file: refused");
    g_attributes = 0x06u;
    expect(create_file(&h2, &info, rw, "\\??\\C:\\tmp\\moved.txt", 5, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
               nt(VIBEOS_NT_NR_NtClose, h2, 0, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS),
           "by one who says both, it is");
    g_attributes = 0x02u;
    expect(create_file(&h2, &info, rw, "\\??\\C:\\tmp\\hid.txt", 2, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
               file_info(0, h2, buf, 40, 4, &n) == ST(VIBEOS_STATUS_SUCCESS) &&
               (*(uint32_t *)(b + 32) & 6u) == 2u &&
               nt(VIBEOS_NT_NR_NtClose, h2, 0, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS),
           "a file made hidden is");
    g_attributes = 0;
    memset(b, 0, 40);
    *(uint32_t *)(b + 32) = 0x80u;
    expect(file_info(1, h, buf, 40, 4, &n) == ST(VIBEOS_STATUS_SUCCESS) &&
               file_info(0, h, buf, 40, 4, &n) == ST(VIBEOS_STATUS_SUCCESS) &&
               (*(uint32_t *)(b + 32) & 6u) == 0u, "and FILE_ATTRIBUTE_NORMAL is neither");
    b[0] = 1;
    expect(file_info(1, h, buf, 1, 13, &n) == ST(VIBEOS_STATUS_SUCCESS) &&
               nt(VIBEOS_NT_NR_NtClose, h, 0, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
               create_file(&h2, &info, rw, "\\??\\C:\\tmp\\moved.txt", 1, 0) ==
                   ST(VIBEOS_STATUS_OBJECT_NAME_NOT_FOUND),
           "FileDispositionInformation: the file goes with its last handle");
}

/* W4 step 4: attributes by name, deletion by name, the volume, the cancels. */
static void t_small_file_services(void) {
    const uint32_t rw = VIBEOS_GENERIC_READ | VIBEOS_GENERIC_WRITE;
    uint64_t h = 0, info = 0, n = 0, buf = kf_ualloc(64), iosb = kf_ualloc(16), rest[1];
    uint8_t *b = (uint8_t *)kf_uptr(buf);

    fresh(46);
    expect(create_file(&h, &info, rw, "\\??\\C:\\tmp\\sv.txt", 2, 0x40) == ST(VIBEOS_STATUS_SUCCESS) &&
               rw_file(1, h, 0, buf, 5, 0, &n) == ST(VIBEOS_STATUS_SUCCESS),
           "a five-byte file");
    expect(nt(VIBEOS_NT_NR_NtQueryFullAttributesFile, oattr("\\??\\C:\\tmp\\sv.txt", VIBEOS_OBJ_CASE_INSENSITIVE),
              buf, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
               *(uint64_t *)(b + 40) == 5u && (*(uint32_t *)(b + 48) & 0x10u) == 0u,
           "NtQueryFullAttributesFile: its size, and not a directory");
    expect(nt(VIBEOS_NT_NR_NtQueryAttributesFile, oattr("\\??\\C:\\tmp", VIBEOS_OBJ_CASE_INSENSITIVE),
              buf, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS) && (*(uint32_t *)(b + 32) & 0x10u) != 0u,
           "NtQueryAttributesFile: a directory says so");
    expect(nt(VIBEOS_NT_NR_NtFlushBuffersFile, h, iosb, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
               nt(VIBEOS_NT_NR_NtCancelIoFile, h, iosb, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
               nt(VIBEOS_NT_NR_NtCancelIoFileEx, h, 0, iosb, 0, 0) == ST(VIBEOS_STATUS_NOT_FOUND),
           "a flush; a cancel finds nothing pending, one asked by request finds nothing");
    rest[0] = 4;   /* FileFsDeviceInformation */
    kf_next_sp(stack_args(rest, 1));
    expect(nt(VIBEOS_NT_NR_NtQueryVolumeInformationFile, h, iosb, buf, 8, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
               *(uint32_t *)b == 7u,
           "the volume is a disk");
    expect(nt(VIBEOS_NT_NR_NtClose, h, 0, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
               nt(VIBEOS_NT_NR_NtDeleteFile, oattr("\\??\\C:\\tmp\\sv.txt", VIBEOS_OBJ_CASE_INSENSITIVE),
                  0, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
               nt(VIBEOS_NT_NR_NtQueryAttributesFile, oattr("\\??\\C:\\tmp\\sv.txt", VIBEOS_OBJ_CASE_INSENSITIVE),
                  buf, 0, 0, 0) == ST(VIBEOS_STATUS_OBJECT_NAME_NOT_FOUND),
           "NtDeleteFile takes the name at once");
    expect(create_file(&h, &info, VIBEOS_GENERIC_READ, "\\??\\C:\\tmp\\dd", 2, 0x1) == ST(VIBEOS_STATUS_SUCCESS) &&
               nt(VIBEOS_NT_NR_NtClose, h, 0, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
               create_file(&h, &info, rw, "\\??\\C:\\tmp\\dd\\in", 2, 0x40) == ST(VIBEOS_STATUS_SUCCESS) &&
               nt(VIBEOS_NT_NR_NtClose, h, 0, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
               nt(VIBEOS_NT_NR_NtDeleteFile, oattr("\\??\\C:\\tmp\\dd", VIBEOS_OBJ_CASE_INSENSITIVE),
                  0, 0, 0, 0) == ST(VIBEOS_STATUS_DIRECTORY_NOT_EMPTY),
           "a directory with something in it is not deleted");
}

/* NtQueryDirectoryFile on `h` into `len` bytes at `buf`, class `cls`, with
 * `mask` (0: none). The status, and the status block's count. */
static long query_dir(uint64_t h, uint64_t buf, uint32_t len, uint32_t cls, int single, const char *mask,
                      int restart, uint64_t *count) {
    uint64_t iosb = kf_ualloc(16), us = 0, rest[7];
    long r;

    if (mask) {
        uint64_t chars = kf_ualloc(640);
        uint32_t i;

        us = kf_ualloc(16);
        for (i = 0; mask[i]; i++) {
            ((uint16_t *)kf_uptr(chars))[i] = (uint8_t)mask[i];
        }
        ((uint16_t *)kf_uptr(us))[0] = (uint16_t)(2u * i);
        ((uint16_t *)kf_uptr(us))[1] = (uint16_t)(2u * i);
        ((uint64_t *)kf_uptr(us))[1] = chars;
    }
    rest[0] = iosb;
    rest[1] = buf;
    rest[2] = len;
    rest[3] = cls;
    rest[4] = (uint64_t)single;
    rest[5] = us;
    rest[6] = (uint64_t)restart;
    kf_next_sp(stack_args(rest, 7));
    r = nt(VIBEOS_NT_NR_NtQueryDirectoryFile, h, 0, 0, 0, 0);
    *count = ((uint64_t *)kf_uptr(iosb))[1];
    return r;
}

/* The names in a buffer of FILE_NAMES_INFORMATION, joined by ','. */
static void dir_names(const uint8_t *b, char *out) {
    uint32_t at = 0, n = 0, k;

    for (;;) {
        uint32_t len = *(const uint32_t *)(b + at + 8);

        for (k = 0; k < len / 2u; k++) {
            out[n++] = (char)b[at + 12u + 2u * k];
        }
        out[n++] = ',';
        if (*(const uint32_t *)(b + at) == 0u) {
            break;
        }
        at += *(const uint32_t *)(b + at);
    }
    out[n] = 0;
}

/* v7 review: a file service does what its handle was granted, not what the
 * description underneath could. A handle opened for attributes reads nothing,
 * one opened to read writes nothing and sets no times, one that may only
 * traverse a directory lists nothing. */
static void t_handle_rights(void) {
    uint64_t h = 0, d = 0, info = 0, n = 0, buf = kf_ualloc(512);
    uint8_t *b = (uint8_t *)kf_uptr(buf);

    fresh(50);
    expect(create_file(&h, &info, VIBEOS_GENERIC_READ | VIBEOS_GENERIC_WRITE, "\\??\\C:\\tmp\\r.txt", 2, 0x40) ==
                   ST(VIBEOS_STATUS_SUCCESS) &&
               rw_file(1, h, 0, buf, 8, 0, &n) == ST(VIBEOS_STATUS_SUCCESS) &&
               nt(VIBEOS_NT_NR_NtClose, h, 0, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS),
           "a file with eight bytes");
    expect(create_file(&h, &info, 0x80u /* FILE_READ_ATTRIBUTES */, "\\??\\C:\\tmp\\r.txt", 1, 0x40) ==
                   ST(VIBEOS_STATUS_SUCCESS) &&
               rw_file(0, h, 0, buf, 8, 0, &n) == ST(VIBEOS_STATUS_ACCESS_DENIED) &&
               file_info(0, h, buf, 40, 4, &n) == ST(VIBEOS_STATUS_SUCCESS),
           "a handle for the attributes reads them, and not the data");
    (void)nt(VIBEOS_NT_NR_NtClose, h, 0, 0, 0, 0);
    expect(create_file(&h, &info, 0x1u /* FILE_READ_DATA */, "\\??\\C:\\tmp\\r.txt", 1, 0x40) ==
                   ST(VIBEOS_STATUS_SUCCESS) &&
               rw_file(1, h, 0, buf, 8, 0, &n) == ST(VIBEOS_STATUS_ACCESS_DENIED) &&
               (memset(b, 0, 40), file_info(1, h, buf, 40, 4, &n)) == ST(VIBEOS_STATUS_ACCESS_DENIED) &&
               (*(uint64_t *)b = 1, file_info(1, h, buf, 8, 20, &n)) == ST(VIBEOS_STATUS_ACCESS_DENIED) &&
               (b[0] = 1, file_info(1, h, buf, 1, 13, &n)) == ST(VIBEOS_STATUS_ACCESS_DENIED) &&
               file_info(0, h, buf, 40, 4, &n) == ST(VIBEOS_STATUS_ACCESS_DENIED),
           "one opened to read writes nothing, cuts nothing, deletes nothing, and asks no attributes");
    (void)nt(VIBEOS_NT_NR_NtClose, h, 0, 0, 0, 0);
    expect(create_file(&d, &info, 0x20u /* FILE_TRAVERSE */, "\\??\\C:\\tmp", 1, 0x1) == ST(VIBEOS_STATUS_SUCCESS) &&
               query_dir(d, buf, 512, 12, 0, 0, 1, &n) == ST(VIBEOS_STATUS_ACCESS_DENIED),
           "a directory handle that may only traverse lists nothing");
    (void)nt(VIBEOS_NT_NR_NtClose, d, 0, 0, 0, 0);
}

/* W4 step 5: listing a directory - masks, classes, restart, one at a time. */
static void t_query_directory(void) {
    const uint32_t rw = VIBEOS_GENERIC_READ | VIBEOS_GENERIC_WRITE;
    uint64_t h = 0, f = 0, info = 0, n = 0, buf = kf_ualloc(512);
    uint8_t *b = (uint8_t *)kf_uptr(buf);
    char names[256];
    vibeos_fsmount_t *tm;
    const char *tt;

    fresh(47);
    expect(create_file(&h, &info, VIBEOS_GENERIC_READ, "\\??\\C:\\tmp\\ls", 2, 0x1) == ST(VIBEOS_STATUS_SUCCESS),
           "a directory to list");
    (void)create_file(&f, &info, rw, "\\??\\C:\\tmp\\ls\\a.txt", 2, 0x40);
    (void)rw_file(1, f, 0, buf, 7, 0, &n);
    (void)nt(VIBEOS_NT_NR_NtClose, f, 0, 0, 0, 0);
    (void)create_file(&f, &info, rw, "\\??\\C:\\tmp\\ls\\b.log", 2, 0x40);
    (void)nt(VIBEOS_NT_NR_NtClose, f, 0, 0, 0, 0);
    (void)create_file(&f, &info, rw, "\\??\\C:\\tmp\\ls\\c.TXT", 2, 0x40);
    (void)nt(VIBEOS_NT_NR_NtClose, f, 0, 0, 0, 0);
    memset(b, 0xEE, 512);
    expect(query_dir(h, buf, 512, 12, 0, "*.txt", 0, &n) == ST(VIBEOS_STATUS_SUCCESS) &&
               (dir_names(b, names), strstr(names, "a.txt,") && strstr(names, "c.TXT,") && !strstr(names, "b.log")),
           "a mask matches without case, and only what it matches");
    expect(query_dir(h, buf, 512, 12, 0, "*.log", 0, &n) == ST(VIBEOS_STATUS_NO_MORE_FILES),
           "the mask is the first call's; after it, nothing more");
    expect(query_dir(h, buf, 512, 12, 1, "?.log", 1, &n) == ST(VIBEOS_STATUS_SUCCESS) &&
               *(uint32_t *)b == 0u && *(uint32_t *)(b + 8) == 10u && b[12] == 'b',
           "a restart takes the new mask; a single entry ends the chain");
    expect(query_dir(h, buf, 512, 1, 0, "a.txt", 1, &n) == ST(VIBEOS_STATUS_SUCCESS) &&
               *(uint64_t *)(b + 40) == 7u && *(uint32_t *)(b + 60) == 10u && b[64] == 'a' &&
               (*(uint32_t *)(b + 56) & 0x10u) == 0u,
           "FileDirectoryInformation: its size, its name at 64, a file");
    expect(query_dir(h, buf, 512, 12, 0, "zz*", 1, &n) == ST(VIBEOS_STATUS_NO_MORE_FILES) &&
               query_dir(h, buf, 512, 12, 0, 0, 1, &n) == ST(VIBEOS_STATUS_NO_MORE_FILES),
           "a mask nothing matches, and a restart without one keeps it");
    expect(create_file(&f, &info, VIBEOS_GENERIC_READ, "\\??\\C:\\tmp\\ls", 1, 0x1) == ST(VIBEOS_STATUS_SUCCESS) &&
               query_dir(f, buf, 512, 12, 0, "zz*", 1, &n) == ST(VIBEOS_STATUS_NO_SUCH_FILE) &&
               query_dir(f, buf, 512, 12, 0, 0, 0, &n) == ST(VIBEOS_STATUS_NO_MORE_FILES) &&
               nt(VIBEOS_NT_NR_NtClose, f, 0, 0, 0, 0) == 0,
           "on a handle's first call that is no such file");
    {
        /* DOS's wildcards, and "*.*" without kernel32's reading of it. */
        static const struct { const char *mask; int found; } w[] = {
            { "*.*", 1 }, { "a<", 0 }, { "a<txt", 1 }, { "a<t", 0 }, { "a>>.txt", 1 }, { "a??.txt", 0 },
            { "a\"txt>>", 1 }, { "a.txt\"", 1 }, { "a\"\"txt", 0 }, { "<\"", 0 }, { "a.t>", 0 },
        };
        uint32_t i;

        for (i = 0; i < sizeof(w) / sizeof(w[0]); i++) {
            const long r = query_dir(h, buf, 512, 12, 0, w[i].mask, 1, &n);

            names[0] = 0;
            if (r == ST(VIBEOS_STATUS_SUCCESS)) {
                dir_names(b, names);
            }
            if ((strstr(names, "a.txt,") != 0) != (w[i].found != 0)) {
                printf("FAIL:nt_abi the mask %s, over a.txt\n", w[i].mask);
                g_fail = 1;
            }
        }
    }
    {
        /* #161: a result the caller never received is not consumed. */
        uint64_t bad = kf_ualloc(512);

        kf_fault(bad, 512);
        expect(query_dir(h, buf, 512, 12, 1, "*.txt", 1, &n) == ST(VIBEOS_STATUS_SUCCESS) &&
                   b[12] == 'c', "one at a time from the start: c.TXT (tmpfs lists the newest first)");
        expect(query_dir(h, bad, 512, 12, 1, 0, 0, &n) == ST(VIBEOS_STATUS_ACCESS_VIOLATION),
               "the next into a buffer that faults: ACCESS_VIOLATION");
        expect(query_dir(h, buf, 512, 12, 1, 0, 0, &n) == ST(VIBEOS_STATUS_SUCCESS) &&
                   b[12] == 'a', "and the retry still gets a.txt");
    }
    {
        /* WO-107: entries deleted as they are listed, one at a time. */
        uint64_t many = 0;
        char name[40];
        uint32_t i, seen = 0;

        (void)create_file(&many, &info, VIBEOS_GENERIC_READ, "\\??\\C:\\tmp\\ls\\many", 2, 0x1);
        for (i = 0; i < 6u; i++) {
            (void)snprintf(name, sizeof(name), "\\??\\C:\\tmp\\ls\\many\\f%u", i);
            (void)create_file(&f, &info, rw, name, 2, 0x40);
            (void)nt(VIBEOS_NT_NR_NtClose, f, 0, 0, 0, 0);
        }
        while (query_dir(many, buf, 512, 12, 1, "f*", 0, &n) == ST(VIBEOS_STATUS_SUCCESS) && seen < 20u) {
            seen++;
            (void)snprintf(name, sizeof(name), "/tmp/ls/many/f%c", b[14]);
            expect(vibeos_fs_resolve(name, &tm, &tt) == 0 && vibeos_fs_unlink(tm, tt) == 0, "it is listed once, and goes");
        }
        expect(seen == 6u, "a listing goes on past an entry deleted meanwhile, and skips none");
        (void)nt(VIBEOS_NT_NR_NtClose, many, 0, 0, 0, 0);
    }
    {
        /* v7 review: a mask whose buffer is not the program's is not read -
         * the same "zz*" from the host's own memory, which matched nothing
         * above, must not filter the listing now. */
        static const uint16_t kmask[3] = { 'z', 'z', '*' };
        uint64_t iosb = kf_ualloc(16), us = kf_ualloc(16), rest[7];

        ((uint16_t *)kf_uptr(us))[0] = 6;
        ((uint16_t *)kf_uptr(us))[1] = 6;
        ((uint64_t *)kf_uptr(us))[1] = (uint64_t)(uintptr_t)kmask;
        rest[0] = iosb;
        rest[1] = buf;
        rest[2] = 512;
        rest[3] = 12;
        rest[4] = 0;
        rest[5] = us;
        rest[6] = 1;
        kf_next_sp(stack_args(rest, 7));
        expect(nt(VIBEOS_NT_NR_NtQueryDirectoryFile, h, 0, 0, 0, 0) == ST(VIBEOS_STATUS_ACCESS_VIOLATION),
               "a mask in memory that is not the program's is not read, and is an access violation, not every name (#162)");
    }
    expect(query_dir(h, buf, 512, 12, 1, "*.TXT", 1, &n) == ST(VIBEOS_STATUS_SUCCESS) && *(uint32_t *)b == 0u &&
               (names[0] = (char)b[12], query_dir(h, buf, 512, 12, 0, 0, 0, &n) == ST(VIBEOS_STATUS_SUCCESS)) &&
               *(uint32_t *)b == 0u && (b[12] == 'a' || b[12] == 'c') && b[12] != names[0],
           "one at a time: each call one entry, and the mask holds across them");
    expect(query_dir(h, buf, 512, 99, 0, 0, 1, &n) == ST(VIBEOS_STATUS_INVALID_INFO_CLASS) &&
               query_dir(h, buf, 20, 1, 0, 0, 1, &n) == ST(VIBEOS_STATUS_INFO_LENGTH_MISMATCH),
           "an unknown class, a buffer short of the header");
    expect(query_dir(h, buf, 71, 1, 0, "a.txt", 1, &n) == ST(VIBEOS_STATUS_INFO_LENGTH_MISMATCH) &&
               query_dir(h, buf, 71, 29, 0, "a.txt", 1, &n) == ST(VIBEOS_STATUS_INFO_LENGTH_MISMATCH) &&
               query_dir(h, buf, 72, 29, 0, "a.txt", 1, &n) == ST(VIBEOS_STATUS_INVALID_INFO_CLASS),
           "a buffer holds an entry of one character at least, whatever is asked");
    expect(query_dir(h, buf, 72, 1, 0, "a.txt", 1, &n) == ST(VIBEOS_STATUS_BUFFER_OVERFLOW) &&
               query_dir(h, buf, 512, 1, 0, 0, 0, &n) == ST(VIBEOS_STATUS_SUCCESS) && b[64] == 'a',
           "an entry that does not fit: the overflow, and the next call has it whole");
    /* v7 review: the gaps that align entries are zero, not the kernel's stack. */
    memset(b, 0xEE, 512);
    expect(query_dir(h, buf, 512, 12, 0, "*.txt", 1, &n) == ST(VIBEOS_STATUS_SUCCESS) &&
               *(uint32_t *)b == 24u && b[22] == 0u && b[23] == 0u,
           "the bytes that align an entry are zero");
    {
        /* v7 review: a mask of stars against a long name is linear, not
         * exponential - this one, recursive, would not have finished. */
        char mask[64], name[220];
        uint32_t i;
        uint64_t f2 = 0;

        for (i = 0; i < 31u; i++) {
            mask[2u * i] = '*';
            mask[2u * i + 1u] = 'a';
        }
        mask[62] = 'b';
        mask[63] = 0;
        memcpy(name, "\\??\\C:\\tmp\\ls\\", 14);
        for (i = 14; i < 114u; i++) {
            name[i] = 'a';
        }
        name[114] = 0;
        expect(create_file(&f2, &info, VIBEOS_GENERIC_READ | VIBEOS_GENERIC_WRITE, name, 2, 0x40) ==
                       ST(VIBEOS_STATUS_SUCCESS) &&
                   nt(VIBEOS_NT_NR_NtClose, f2, 0, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
                   query_dir(h, buf, 512, 12, 0, mask, 1, &n) == ST(VIBEOS_STATUS_NO_MORE_FILES) &&
                   query_dir(h, buf, 512, 12, 1, "*a*a*a*a*", 1, &n) == ST(VIBEOS_STATUS_SUCCESS),
               "thirty-one stars against a hundred letters end at once, and still match what they should");
        expect(query_dir(h, buf, 512, 12, 1, name + 14, 1, &n) == ST(VIBEOS_STATUS_SUCCESS) &&
                   *(uint32_t *)(b + 8) == 200u,
               "a mask of a hundred letters is not cut");
    }
}

/* W4 step 6: a name found without case on a filesystem that keeps it, and
 * names beyond ASCII there and back. */
static void t_names(void) {
    const uint32_t rw = VIBEOS_GENERIC_READ | VIBEOS_GENERIC_WRITE;
    uint64_t h = 0, h2 = 0, info = 0, n = 0, buf = kf_ualloc(512);
    uint8_t *b = (uint8_t *)kf_uptr(buf);
    const uint16_t *w = (const uint16_t *)(b + 4);

    fresh(48);
    expect(create_file(&h, &info, rw, "\\??\\C:\\tmp\\Mixed.TXT", 2, 0x40) == ST(VIBEOS_STATUS_SUCCESS) &&
               nt(VIBEOS_NT_NR_NtClose, h, 0, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS),
           "a file named with both cases, on tmpfs");
    expect(create_file(&h, &info, rw, "\\??\\C:\\TMP\\mixed.txt", 1, 0x40) == ST(VIBEOS_STATUS_SUCCESS) &&
               file_info(0, h, buf, 64, 9, &n) == ST(VIBEOS_STATUS_SUCCESS) &&
               w[1] == 't' && w[5] == 'M' && w[11] == 'T',
           "opened by another case, every component: it is the same file, named as it was made");
    expect(create_file(&h2, &info, rw, "\\??\\C:\\tmp\\MIXED.txt", 2, 0x40) ==
               ST(VIBEOS_STATUS_OBJECT_NAME_COLLISION),
           "and FILE_CREATE under a third case collides with it");
    (void)nt(VIBEOS_NT_NR_NtClose, h, 0, 0, 0, 0);
    g_oattr_wide = 1;
    expect(create_file(&h, &info, rw, "\\??\\C:\\tmp\\#%.txt", 2, 0x40) == ST(VIBEOS_STATUS_SUCCESS) &&
               file_info(0, h, buf, 64, 9, &n) == ST(VIBEOS_STATUS_SUCCESS) &&
               *(uint32_t *)b == 2u * 12u && w[5] == 0x00E9u && w[6] == 0xD83Du && w[7] == 0xDE00u && w[8] == '.',
           "a name beyond ASCII comes back as it was given, a surrogate pair included");
    expect(create_file(&h2, &info, rw, "\\??\\C:\\tmp\\!.txt", 2, 0x40) == ST(VIBEOS_STATUS_OBJECT_NAME_INVALID),
           "half a surrogate pair is not a name");
    g_oattr_wide = 0;
    expect(create_file(&h, &info, VIBEOS_GENERIC_READ, "\\??\\C:\\tmp", 1, 0x1) == ST(VIBEOS_STATUS_SUCCESS) &&
               query_dir(h, buf, 512, 12, 1, "*.txt", 1, &n) == ST(VIBEOS_STATUS_SUCCESS) &&
               file_info(0, h, buf + 256, 8, 14, &n) == ST(VIBEOS_STATUS_SUCCESS) && *(uint64_t *)(b + 256) == 0u,
           "the directory lists, and its file position stays where a program put it");
    expect(query_dir(h, buf, 512, 12, 1, "\xC9*", 1, &n) == ST(VIBEOS_STATUS_SUCCESS) &&
               ((const uint16_t *)(b + 12))[0] == 0x00E9u,
           "a mask beyond ASCII matches in either case");
    {
        int seen = 0;

        (void)query_dir(h, buf, 512, 12, 0, "*", 1, &n);
        for (;;) {
            uint32_t at = 0;

            for (;;) {
                const uint16_t *nm = (const uint16_t *)(b + at + 12);
                if (*(uint32_t *)(b + at + 8) == 14u && nm[0] == 0x00E9u && nm[1] == 0xD83Du && nm[2] == 0xDE00u) {
                    seen = 1;
                }
                if (*(uint32_t *)(b + at) == 0u) {
                    break;
                }
                at += *(uint32_t *)(b + at);
            }
            if (query_dir(h, buf, 512, 12, 0, 0, 0, &n) != ST(VIBEOS_STATUS_SUCCESS)) {
                break;
            }
        }
        expect(seen, "and its listing spells the name in UTF-16 too");
    }
}

/* NtLockFile (lock) or NtUnlockFile on [off, off + len) through `h`. */
static uint64_t g_lock_now = 1;   /* FailImmediately */
static uint64_t g_unlock_h;
static uint32_t g_lock_key;

static long lock_file(int lock, uint64_t h, uint64_t off, uint64_t len, int exclusive) {
    uint64_t iosb = kf_ualloc(16), o = kf_ualloc(8), l = kf_ualloc(8);

    *(uint64_t *)kf_uptr(o) = off;
    *(uint64_t *)kf_uptr(l) = len;
    if (lock) {
        uint64_t rest[6] = { iosb, o, l, g_lock_key, g_lock_now, (uint64_t)exclusive };

        kf_next_sp(stack_args(rest, 6));
        return nt(VIBEOS_NT_NR_NtLockFile, h, 0, 0, 0, 0);
    } else {
        uint64_t rest[1] = { g_lock_key };

        kf_next_sp(stack_args(rest, 1));
        return nt(VIBEOS_NT_NR_NtUnlockFile, h, iosb, o, l, 0);
    }
}

static void unlock_meanwhile(void) {
    (void)lock_file(0, g_unlock_h, 4, 4, 0);
}

/* W4 step 7: share modes at open, and locks that refuse. */
static void t_share_and_locks(void) {
    const uint32_t r = VIBEOS_GENERIC_READ, rw = VIBEOS_GENERIC_READ | VIBEOS_GENERIC_WRITE;
    uint64_t a = 0, b = 0, c = 0, info = 0, n = 0, off = 0, buf = kf_ualloc(64);

    fresh(49);
    g_share = 1u;   /* FILE_SHARE_READ */
    expect(create_file(&a, &info, rw, "\\??\\C:\\tmp\\sh.txt", 2, 0x40) == ST(VIBEOS_STATUS_SUCCESS) &&
               rw_file(1, a, 0, buf, 16, 0, &n) == ST(VIBEOS_STATUS_SUCCESS),
           "a writer that shares reading only");
    expect(create_file(&b, &info, r, "\\??\\C:\\tmp\\sh.txt", 1, 0x40) == ST(VIBEOS_STATUS_SHARING_VIOLATION),
           "a reader that does not share writing is refused: the writer writes");
    g_share = 3u;
    expect(create_file(&b, &info, r, "\\??\\C:\\tmp\\sh.txt", 1, 0x40) == ST(VIBEOS_STATUS_SUCCESS),
           "a reader that shares writing is let in");
    expect(create_file(&c, &info, rw, "\\??\\C:\\tmp\\sh.txt", 1, 0x40) == ST(VIBEOS_STATUS_SHARING_VIOLATION),
           "a second writer is refused: the first shares reading only");
    g_share = 7u;
    expect(create_file(&c, &info, rw, "\\??\\C:\\tmp\\sh.txt", 5, 0x40) == ST(VIBEOS_STATUS_SHARING_VIOLATION) &&
               (nt(VIBEOS_NT_NR_NtClose, b, 0, 0, 0, 0), g_share = 0u, create_file(&b, &info, 0x80u /* FILE_READ_ATTRIBUTES */,
                                                               "\\??\\C:\\tmp\\sh.txt", 1, 0x40)) ==
                   ST(VIBEOS_STATUS_SUCCESS) &&
               file_info(0, a, buf, 24, 5, &n) == ST(VIBEOS_STATUS_SUCCESS) && *(uint64_t *)((uint8_t *)kf_uptr(buf) + 8) == 16u,
           "a refused overwrite leaves the file as it was; an open for attributes takes no part");
    g_share = 7u;
    (void)nt(VIBEOS_NT_NR_NtClose, b, 0, 0, 0, 0);
    expect(nt(VIBEOS_NT_NR_NtClose, a, 0, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
               create_file(&a, &info, rw, "\\??\\C:\\tmp\\sh.txt", 1, 0x40) == ST(VIBEOS_STATUS_SUCCESS) &&
               create_file(&b, &info, rw, "\\??\\C:\\tmp\\sh.txt", 1, 0x40) == ST(VIBEOS_STATUS_SUCCESS),
           "the claim goes with the handle");
    expect(lock_file(1, a, 4, 4, 1) == ST(VIBEOS_STATUS_SUCCESS) &&
               lock_file(1, b, 6, 4, 0) == ST(VIBEOS_STATUS_LOCK_NOT_GRANTED),
           "an exclusive lock refuses another handle's overlapping lock");
    g_lock_now = 0;
    g_unlock_h = a;
    kf_on_wait(unlock_meanwhile);
    expect(lock_file(1, b, 6, 4, 0) == ST(VIBEOS_STATUS_SUCCESS), "or has it wait until the lock is given back (WO-006)");
    kf_on_wait(0);
    g_lock_now = 1;
    expect(lock_file(0, b, 6, 4, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
               lock_file(1, a, 4, 4, 1) == ST(VIBEOS_STATUS_SUCCESS), "and gives it back in its turn");
    {
        uint64_t ra = 0;

        expect(create_file(&ra, &info, 0x80u /* FILE_READ_ATTRIBUTES */, "\\??\\C:\\tmp\\sh.txt", 1, 0x40) ==
                       ST(VIBEOS_STATUS_SUCCESS) &&
                   lock_file(1, ra, 32, 4, 1) == ST(VIBEOS_STATUS_ACCESS_DENIED),
               "a handle that may neither read nor write locks nothing (v7 review)");
        /* v7 review: locks are counted by process, so one NT process at its
         * share leaves the table to another - with pid 0 for all, they had
         * one share between them. */
        {
            uint32_t k;
            long last = 0;
            int me = ks_current(), other = kf_spawn(52, 52);
            uint64_t ob = 0;

            for (k = 0; k < VIBEOS_FLK_PER_PROCESS && last != ST(VIBEOS_STATUS_LOCK_NOT_GRANTED); k++) {
                last = lock_file(1, a, 1000u + 2u * k, 1, 1);
            }
            expect(last == ST(VIBEOS_STATUS_LOCK_NOT_GRANTED), "one process reaches its share of the lock table");
            kf_set_current(other);
            expect(create_file(&ob, &info, VIBEOS_GENERIC_READ | VIBEOS_GENERIC_WRITE, "\\??\\C:\\tmp\\sh.txt", 1,
                               0x40) == ST(VIBEOS_STATUS_SUCCESS) &&
                       lock_file(1, ob, 5000, 1, 1) == ST(VIBEOS_STATUS_SUCCESS),
                   "and another process still locks");
            (void)nt(VIBEOS_NT_NR_NtClose, ob, 0, 0, 0, 0);
            kf_set_current(me);
            for (k = 0; k < VIBEOS_FLK_PER_PROCESS; k++) {
                (void)lock_file(0, a, 1000u + 2u * k, 1, 0);
            }
        }
        (void)nt(VIBEOS_NT_NR_NtClose, ra, 0, 0, 0, 0);
    }
    off = 5;
    expect(rw_file(0, b, 0, buf, 2, &off, &n) == ST(VIBEOS_STATUS_FILE_LOCK_CONFLICT) &&
               (off = 0, rw_file(0, b, 0, buf, 4, &off, &n)) == ST(VIBEOS_STATUS_SUCCESS) &&
               (off = 4, rw_file(0, a, 0, buf, 4, &off, &n)) == ST(VIBEOS_STATUS_SUCCESS),
           "and is mandatory: another handle cannot read it, its own can, and around it is free");
    expect(lock_file(0, b, 4, 4, 0) == ST(VIBEOS_STATUS_RANGE_NOT_LOCKED) &&
               lock_file(0, a, 4, 2, 0) == ST(VIBEOS_STATUS_RANGE_NOT_LOCKED) &&
               lock_file(0, a, 4, 4, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
               (off = 5, rw_file(1, b, 0, buf, 2, &off, &n)) == ST(VIBEOS_STATUS_SUCCESS),
           "only the holder unlocks, and only the range it locked; then the bytes are free");
    /* v7 review: two touching locks of one handle stay two, so each is given
     * back by its own range - the table had joined them into one. */
    expect(lock_file(1, a, 100, 4, 1) == ST(VIBEOS_STATUS_SUCCESS) &&
               lock_file(1, a, 104, 4, 1) == ST(VIBEOS_STATUS_SUCCESS) &&
               lock_file(0, a, 100, 4, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
               (off = 105, rw_file(1, b, 0, buf, 1, &off, &n)) == ST(VIBEOS_STATUS_FILE_LOCK_CONFLICT) &&
               lock_file(0, a, 104, 4, 0) == ST(VIBEOS_STATUS_SUCCESS),
           "two touching locks are given back one at a time, each by its own range");
    expect(lock_file(1, a, 0, 8, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
               (off = 0, rw_file(0, b, 0, buf, 4, &off, &n)) == ST(VIBEOS_STATUS_SUCCESS) &&
               (off = 0, rw_file(1, b, 0, buf, 4, &off, &n)) == ST(VIBEOS_STATUS_FILE_LOCK_CONFLICT),
           "a shared lock lets others read and not write");
    expect((off = 0, rw_file(1, a, 0, buf, 4, &off, &n)) == ST(VIBEOS_STATUS_FILE_LOCK_CONFLICT),
           "nor its own holder write (WO-006)");
    /* WO-006: locks stand as they were taken, each under its Key. */
    expect(lock_file(1, a, 200, 8, 1) == ST(VIBEOS_STATUS_SUCCESS) &&
               lock_file(1, a, 204, 2, 1) == ST(VIBEOS_STATUS_LOCK_NOT_GRANTED) &&
               lock_file(1, b, 204, 2, 0) == ST(VIBEOS_STATUS_LOCK_NOT_GRANTED) &&
               lock_file(1, a, 200, 8, 0) == ST(VIBEOS_STATUS_SUCCESS),
           "an exclusive lock is refused over the handle's own, a shared one is not");
    expect(lock_file(0, a, 200, 8, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
               lock_file(1, b, 200, 8, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
               lock_file(0, b, 200, 8, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
               lock_file(0, a, 200, 8, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
               lock_file(0, a, 200, 8, 0) == ST(VIBEOS_STATUS_RANGE_NOT_LOCKED),
           "with both on one range the exclusive one is given back first");
    g_lock_key = 7;
    expect(lock_file(1, a, 300, 4, 1) == ST(VIBEOS_STATUS_SUCCESS) &&
               (off = 300, rw_file(1, a, 0, buf, 4, &off, &n)) == ST(VIBEOS_STATUS_FILE_LOCK_CONFLICT) &&
               (g_rw_key = 7, rw_file(1, a, 0, buf, 4, &off, &n)) == ST(VIBEOS_STATUS_SUCCESS),
           "under a Key only a transfer that gives it gets through");
    g_rw_key = 0;
    g_lock_key = 0;
    expect(lock_file(0, a, 300, 4, 0) == ST(VIBEOS_STATUS_RANGE_NOT_LOCKED) &&
               (g_lock_key = 7, lock_file(0, a, 300, 4, 0)) == ST(VIBEOS_STATUS_SUCCESS),
           "and only an unlock that gives it takes it back");
    g_lock_key = 0;
    expect(lock_file(1, a, 400, 0, 1) == ST(VIBEOS_STATUS_SUCCESS) &&
               lock_file(1, a, 398, 4, 1) == ST(VIBEOS_STATUS_LOCK_NOT_GRANTED) &&
               lock_file(1, a, 390, 10, 1) == ST(VIBEOS_STATUS_SUCCESS) &&
               (off = 400, rw_file(1, b, 0, buf, 4, &off, &n)) == ST(VIBEOS_STATUS_SUCCESS) &&
               lock_file(0, a, 400, 0, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
               lock_file(0, a, 390, 10, 0) == ST(VIBEOS_STATUS_SUCCESS),
           "a lock of no bytes keeps its place from other locks, and stops no transfer");
    expect(nt(VIBEOS_NT_NR_NtClose, a, 0, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
               (off = 0, rw_file(1, b, 0, buf, 4, &off, &n)) == ST(VIBEOS_STATUS_SUCCESS),
           "and goes with its handle");
    (void)nt(VIBEOS_NT_NR_NtClose, b, 0, 0, 0, 0);
}

/* A Linux call, from the NT tests: to make files with owners and modes, which
 * NtCreateFile (W4) cannot yet. */
static long lsys(uint64_t nr, uint64_t a0, uint64_t a1, uint64_t a2) {
    return kf_call(linux_syscall, nr, a0, a1, a2, 0, 0, 0, 0);
}

static uint64_t lstr(const char *s) {
    uint64_t u = kf_ualloc((uint32_t)strlen(s) + 1u);
    memcpy(kf_uptr(u), s, strlen(s) + 1u);
    return u;
}

/* No process makes more than a quarter of the object table (M-110). */
static void t_object_share(void) {
    uint64_t h = 0, made[256];
    uint32_t i, k;
    long r = ST(VIBEOS_STATUS_SUCCESS);
    int me = fresh(45), other;

    for (i = 0; i < 256u && r == ST(VIBEOS_STATUS_SUCCESS); i++) {
        r = create_event(&made[i], VIBEOS_EVENT_ALL_ACCESS, 0, VIBEOS_NT_NOTIFICATION_EVENT, 0);
    }
    expect(r == ST(VIBEOS_STATUS_SUCCESS), "a process makes 256 events");
    expect(create_event(&h, VIBEOS_EVENT_ALL_ACCESS, 0, VIBEOS_NT_NOTIFICATION_EVENT, 0) ==
               ST(VIBEOS_STATUS_QUOTA_EXCEEDED),
           "a 257th is past its share: STATUS_QUOTA_EXCEEDED");
    other = kf_spawn(46, 46);
    kf_set_current(other);
    expect(create_event(&h, VIBEOS_EVENT_ALL_ACCESS, 0, VIBEOS_NT_NOTIFICATION_EVENT, 0) ==
               ST(VIBEOS_STATUS_SUCCESS), "and another process is not refused for it");
    kf_set_current(me);
    /* The slots it gives back are found again: the last ones, and one between. */
    for (i = 199u; i < 256u; i++) {
        (void)nt(VIBEOS_NT_NR_NtClose, made[i], 0, 0, 0, 0);
    }
    (void)nt(VIBEOS_NT_NR_NtClose, made[10], 0, 0, 0, 0);
    for (i = 199u, r = ST(VIBEOS_STATUS_SUCCESS); i < 257u && r == ST(VIBEOS_STATUS_SUCCESS); i++) {
        r = create_event(&h, VIBEOS_EVENT_ALL_ACCESS, 0, VIBEOS_NT_NOTIFICATION_EVENT, 0);
    }
    expect(r == ST(VIBEOS_STATUS_SUCCESS) && wait1(h, 0) == ST(VIBEOS_STATUS_TIMEOUT),
           "and what it closes it can make again");
    /* The whole table, and one place in the middle of it. */
    for (k = 0, r = ST(VIBEOS_STATUS_SUCCESS); k < 3u; k++) {
        kf_set_current(k == 0u ? other : kf_spawn(46 + (int)k, 46u + k));
        for (i = k == 0u; i < 256u && r == ST(VIBEOS_STATUS_SUCCESS); i++) {
            r = create_event(&h, VIBEOS_EVENT_ALL_ACCESS, 0, VIBEOS_NT_NOTIFICATION_EVENT, 0);
        }
    }
    kf_set_current(me);
    expect(r == ST(VIBEOS_STATUS_SUCCESS) &&
               nt(VIBEOS_NT_NR_NtClose, made[20], 0, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
               create_event(&h, VIBEOS_EVENT_ALL_ACCESS, 0, VIBEOS_NT_NOTIFICATION_EVENT, 0) ==
                   ST(VIBEOS_STATUS_SUCCESS), "the one place left in a full table is found");
    made[0] = VIBEOS_NT_CURRENT_PROCESS;
    made[1] = VIBEOS_NT_CURRENT_THREAD;
    expect(waitn(made, 1, 0, 0) == ST(VIBEOS_STATUS_INVALID_HANDLE) &&
               waitn(made + 1, 1, 1, 0) == ST(VIBEOS_STATUS_INVALID_HANDLE),
           "a wait on several does not know the names a program has for itself");
}

/* Nor do a user's processes together have more than half of the objects or of
 * the APCs, however many there are (M-284). */
static void t_user_share(void) {
    uint64_t h = 0, routine = kf_ualloc(16);
    uint32_t i, k, events = 0, apcs = 0;
    int me = fresh(500), p[10];

    p[0] = me;
    for (k = 1; k < 10u; k++) {
        p[k] = kf_spawn(500u + k, 500u + k);
    }
    for (k = 0; k < 10u; k++) {
        ks_ps(p[k])->cred.uid = k < 9u ? 1000u : 1001u;
        kf_set_current(p[k]);
        for (i = 0; i < 64u; i++) {
            events += create_event(&h, VIBEOS_EVENT_ALL_ACCESS, 0, VIBEOS_NT_NOTIFICATION_EVENT, 0) ==
                      ST(VIBEOS_STATUS_SUCCESS);
        }
        for (i = 0; i < 16u; i++) {
            kf_next_sp(stack_args_((const uint64_t[1]){ 0 }, 1));
            apcs += nt(VIBEOS_NT_NR_NtQueueApcThread, VIBEOS_NT_CURRENT_THREAD, routine, i, 0, 0) ==
                    ST(VIBEOS_STATUS_SUCCESS);
        }
        if (k == 8u) {
            expect(events == 512u, "nine processes of one user make 512 events");
            expect(apcs == 128u, "and queue 128 APCs");
        }
    }
    expect(events == 576u && apcs == 144u, "and another user's process is refused neither");
    kf_set_current(me);
}

/* NtOpenFile asks who is asking, as openat does (M-105). */
static void t_open_file_permissions(void) {
    uint64_t fh = 0;
    int me = fresh(44);

    expect(lsys(83 /* mkdir */, lstr("/tmp/sealed"), 0700, 0) == 0 &&
               lsys(85 /* creat */, lstr("/tmp/mine"), 0600, 0) >= 0 &&
               lsys(85, lstr("/tmp/open"), 0644, 0) >= 0,
           "root makes a closed directory, a private file and a readable one");
    ks_ps(me)->cred.euid = ks_ps(me)->cred.fsuid = 1000u;
    ks_ps(me)->cred.egid = ks_ps(me)->cred.fsgid = 1000u;
    expect(open_file(&fh, 0x00120089u, "\\??\\C:\\tmp\\open") == ST(VIBEOS_STATUS_SUCCESS),
           "another user opens what everybody may read");
    expect(open_file(&fh, 0x00120089u, "\\??\\C:\\tmp\\mine") == ST(VIBEOS_STATUS_ACCESS_DENIED),
           "but not root's 0600 file");
    expect(open_file(&fh, 0x00120089u, "\\??\\C:\\tmp\\sealed\\anything") ==
               ST(VIBEOS_STATUS_ACCESS_DENIED),
           "nor a path through a directory it may not search: not even whether it exists");
    expect(open_file(&fh, 0x001200A9u /* + FILE_EXECUTE */, "\\??\\C:\\tmp\\open") ==
               ST(VIBEOS_STATUS_ACCESS_DENIED),
           "and FILE_EXECUTE asks for execute permission, which 0644 does not give");
    ks_ps(me)->cred.euid = ks_ps(me)->cred.fsuid = 0u;
    expect(open_file(&fh, 0x001200A9u, "\\??\\C:\\tmp\\open") == ST(VIBEOS_STATUS_SUCCESS),
           "but not of the one whose file it is");
}

/* The paths that change the filesystem ask who is asking (v7 review): DELETE,
 * DELETE_ON_CLOSE, NtDeleteFile and a rename by the rule for taking a name
 * from a directory, sticky bit included; FILE_WRITE_ATTRIBUTES by ownership or
 * write permission; and a file made is its maker's. */
static void t_write_permissions(void) {
    const uint32_t del = VIBEOS_DELETE | 0x80u /* FILE_READ_ATTRIBUTES */;
    uint64_t h = 0, info = 0, n = 0, buf = kf_ualloc(256), st = kf_ualloc(144);
    uint8_t *b = (uint8_t *)kf_uptr(buf);
    static const char to[] = "\\??\\C:\\tmp\\st\\roots";
    uint32_t i;
    int me = fresh(51);

    expect(lsys(83 /* mkdir */, lstr("/tmp/st"), 0777, 0) == 0 &&
               lsys(90 /* chmod */, lstr("/tmp/st"), 01777, 0) == 0 &&
               lsys(85 /* creat */, lstr("/tmp/st/roots"), 0666, 0) >= 0 &&
               lsys(85, lstr("/tmp/st/ro"), 0644, 0) >= 0,
           "root makes a sticky directory and two of its own files in it");
    ks_ps(me)->cred.euid = ks_ps(me)->cred.fsuid = 1000u;
    ks_ps(me)->cred.egid = ks_ps(me)->cred.fsgid = 1000u;
    expect(create_file(&h, &info, del, "\\??\\C:\\tmp\\st\\roots", 1, 0x40) == ST(VIBEOS_STATUS_ACCESS_DENIED) &&
               create_file(&h, &info, del, "\\??\\C:\\tmp\\st\\roots", 1, 0x1040) ==
                   ST(VIBEOS_STATUS_ACCESS_DENIED) &&
               nt(VIBEOS_NT_NR_NtDeleteFile, oattr("\\??\\C:\\tmp\\st\\roots", VIBEOS_OBJ_CASE_INSENSITIVE),
                  0, 0, 0, 0) == ST(VIBEOS_STATUS_ACCESS_DENIED),
           "in a sticky directory, another user's file is not deleted: not by DELETE, on close, or by name");
    expect(lsys(88 /* symlink */, lstr("/tmp/st/nowhere"), lstr("/tmp/st/dangling"), 0) == 0 &&
               create_file(&h, &info, VIBEOS_GENERIC_WRITE, "\\??\\C:\\tmp\\st\\dangling", 2, 0x40) ==
                   ST(VIBEOS_STATUS_OBJECT_NAME_COLLISION) &&
               lsys(4, lstr("/tmp/st/nowhere"), st, 0) < 0,
           "FILE_CREATE on a dangling link takes the name as taken, and makes nothing where it points");
    expect(create_file(&h, &info, 0x100u /* FILE_WRITE_ATTRIBUTES */, "\\??\\C:\\tmp\\st\\ro", 1, 0x40) ==
               ST(VIBEOS_STATUS_ACCESS_DENIED),
           "nor are the times of a file that is neither its own nor writable");
    expect(create_file(&h, &info, VIBEOS_GENERIC_READ | VIBEOS_GENERIC_WRITE | VIBEOS_DELETE,
                       "\\??\\C:\\tmp\\st\\mine", 2, 0x40) == ST(VIBEOS_STATUS_SUCCESS) &&
               lsys(4 /* stat */, lstr("/tmp/st/mine"), st, 0) == 0 &&
               *(uint32_t *)((uint8_t *)kf_uptr(st) + 28) == 1000u,
           "a file it makes is its own");
    memset(b, 0, 256);
    b[0] = 1;   /* ReplaceIfExists */
    *(uint32_t *)(b + 16) = (uint32_t)(2u * strlen(to));
    for (i = 0; to[i]; i++) {
        b[20u + 2u * i] = (uint8_t)to[i];
    }
    expect(file_info(1, h, buf, 20u + 2u * (uint32_t)strlen(to), 10, &n) == ST(VIBEOS_STATUS_ACCESS_DENIED) &&
               lsys(4, lstr("/tmp/st/roots"), st, 0) == 0 && *(uint32_t *)((uint8_t *)kf_uptr(st) + 28) == 0u,
           "and a rename onto another user's file there replaces nothing");
    b[0] = 1;
    expect(file_info(1, h, buf, 1, 13, &n) == ST(VIBEOS_STATUS_SUCCESS) &&
               nt(VIBEOS_NT_NR_NtClose, h, 0, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
               lsys(4, lstr("/tmp/st/mine"), st, 0) < 0,
           "its own file it deletes");
}

/* #195 on this personality: a directory swapped for one of root's the moment
 * the walk has seen the name in it, and a handle whose name is somebody
 * else's file now. */
static const vibeos_fs_ops_t *g_swap_was;
static const char *g_swap_on;
static int g_swap_skip;   /* a name asked for without case is looked up once before the walk */

static int swap_lookup(void *fs, const char *path, vibeos_fs_node_t *out) {
    int r = g_swap_was->lookup(fs, path, out);

    if (g_swap_on && strcmp(path, g_swap_on) == 0 && g_swap_skip-- == 0) {
        g_swap_on = 0;
        (void)g_swap_was->rename(fs, "sw", "sw-mine", 0);
        (void)g_swap_was->rename(fs, "sw-root", "sw", 0);
    }
    return r;
}

static uint32_t rename_info(uint64_t buf, const char *to, int replace) {
    uint8_t *b = (uint8_t *)kf_uptr(buf);
    uint32_t i;

    memset(b, 0, 256);
    b[0] = (uint8_t)replace;
    *(uint32_t *)(b + 16) = (uint32_t)(2u * strlen(to));
    for (i = 0; to[i]; i++) {
        b[20u + 2u * i] = (uint8_t)to[i];
    }
    return 20u + 2u * (uint32_t)strlen(to);
}

static void t_names_swapped(void) {
    static vibeos_fs_ops_t ops;
    vibeos_fsmount_t *m;
    const char *tail;
    vibeos_fs_node_t n, r0;
    vibeos_cred_t root;
    uint64_t h = 0, info = 0, got = 0, buf = kf_ualloc(256);
    uint32_t len;
    int me = fresh(55), k;

    root = ks_ps(me)->cred;
    expect(vibeos_fs_resolve("/tmp", &m, &tail) == 0, "the tmpfs is there");
    for (k = 0; k < 4; k++) {
        static const char *const what[4] = { "delete", "directory", "file", "rename" };
        long r = 0;

        expect(lsys(83 /* mkdir */, lstr("/tmp/sw"), 0755, 0) == 0 &&
                   lsys(85 /* creat */, lstr("/tmp/sw/f"), 0644, 0) >= 0 &&
                   lsys(85, lstr("/tmp/swsrc"), 0644, 0) >= 0 &&
                   lsys(92 /* chown */, lstr("/tmp/sw"), 1000, 1000) == 0 &&
                   lsys(92, lstr("/tmp/sw/f"), 1000, 1000) == 0 &&
                   lsys(92, lstr("/tmp/swsrc"), 1000, 1000) == 0 &&
                   lsys(83, lstr("/tmp/sw-root"), 0755, 0) == 0 &&
                   lsys(85, lstr("/tmp/sw-root/f"), 0644, 0) >= 0,
               "the caller's directory, and one of root's with the same name in it");
        ks_ps(me)->cred.euid = ks_ps(me)->cred.fsuid = 1000u;
        ks_ps(me)->cred.egid = ks_ps(me)->cred.fsgid = 1000u;
        if (k == 3) {
            expect(create_file(&h, &info, VIBEOS_GENERIC_READ | VIBEOS_DELETE, "\\??\\C:\\tmp\\swsrc", 1, 0x40) ==
                       ST(VIBEOS_STATUS_SUCCESS), "a handle on the source");
        }
        len = rename_info(buf, "\\??\\C:\\tmp\\sw\\new", 1);
        g_swap_was = m->ops;
        ops = *g_swap_was;
        ops.lookup = swap_lookup;
        m->ops = &ops;
        g_swap_on = k == 0 ? "sw/f" : "sw/new";
        g_swap_skip = k == 0 ? 0 : 1;
        if (k == 0) {
            r = nt(VIBEOS_NT_NR_NtDeleteFile, oattr("\\??\\C:\\tmp\\sw\\f", 0), 0, 0, 0, 0);
        } else if (k < 3) {
            r = create_file(&h, &info, VIBEOS_GENERIC_READ, "\\??\\C:\\tmp\\sw\\new", 2, k == 1 ? 0x1 : 0x40);
        } else {
            r = file_info(1, h, buf, len, 10, &got);
        }
        expect(g_swap_on == 0, "the directory was swapped during the call");
        m->ops = g_swap_was;
        g_swap_on = 0;
        if (k == 3) {
            (void)nt(VIBEOS_NT_NR_NtClose, h, 0, 0, 0, 0);
        }
        ks_ps(me)->cred = root;
        if (r != ST(VIBEOS_STATUS_ACCESS_DENIED)) {
            printf("  %s answered %lx\n", what[k], r);
        }
        expect(r == ST(VIBEOS_STATUS_ACCESS_DENIED) && vibeos_fs_lookup(m, "sw/f", &n) == 0 &&
                   vibeos_fs_lookup(m, "sw/new", &n) != 0,
               "what is there now was asked and refused, and root's directory is as it was");
        (void)lsys(87 /* unlink */, lstr("/tmp/sw/f"), 0, 0);
        (void)lsys(84 /* rmdir */, lstr("/tmp/sw"), 0, 0);
        (void)lsys(87, lstr("/tmp/sw-mine/f"), 0, 0);
        (void)lsys(87, lstr("/tmp/swsrc"), 0, 0);
        expect(lsys(84, lstr("/tmp/sw-mine"), 0, 0) == 0, "cleared for the next");
    }

    /* The handle's own file, not the one that has its name. */
    expect(create_file(&h, &info, VIBEOS_GENERIC_READ | VIBEOS_DELETE | 0x100u, "\\??\\C:\\tmp\\held", 2, 0x40) ==
                   ST(VIBEOS_STATUS_SUCCESS) &&
               lsys(87, lstr("/tmp/held"), 0, 0) == 0 && lsys(85, lstr("/tmp/held"), 0644, 0) >= 0 &&
               vibeos_fs_lookup(m, "held", &r0) == 0,
           "a handle, and another file at its name");
    len = rename_info(buf, "\\??\\C:\\tmp\\taken", 1);
    expect(file_info(1, h, buf, len, 10, &got) != ST(VIBEOS_STATUS_SUCCESS) &&
               vibeos_fs_lookup(m, "held", &n) == 0 && n.id == r0.id && vibeos_fs_lookup(m, "taken", &n) != 0,
           "its rename does not move that other file");
    memset(kf_uptr(buf), 0, 256);
    *(uint64_t *)((uint8_t *)kf_uptr(buf) + 16) = 0x01D9000000000000ull;
    (void)file_info(1, h, buf, 40, 4, &got);
    expect(vibeos_fs_lookup(m, "held", &n) == 0 && n.mtime_ns == r0.mtime_ns, "nor do its times go to it");
    (void)nt(VIBEOS_NT_NR_NtClose, h, 0, 0, 0, 0);

    /* Every description of the file follows a rename made through one. */
    {
        uint64_t h1 = 0, h2 = 0;
        vibeos_file_t *f1, *f2;
        char p1[VIBEOS_FILE_PATH], p2[VIBEOS_FILE_PATH];

        (void)create_file(&h1, &info, VIBEOS_GENERIC_READ | VIBEOS_DELETE, "\\??\\C:\\tmp\\two", 2, 0x40);
        (void)create_file(&h2, &info, VIBEOS_GENERIC_READ | VIBEOS_DELETE, "\\??\\C:\\tmp\\two", 1, 0x40);
        f1 = vibeos_fdtable_get(&ks_ps(me)->files, (int)(h1 / 4u) - 1);
        f2 = vibeos_fdtable_get(&ks_ps(me)->files, (int)(h2 / 4u) - 1);
        expect(f1 && f2 && f1 != f2, "one file opened twice");
        len = rename_info(buf, "\\??\\C:\\tmp\\both", 0);
        if (f1 && f2) {
            expect(file_info(1, h1, buf, len, 10, &got) == ST(VIBEOS_STATUS_SUCCESS) &&
                       vibeos_file_path_copy(f1, p1) == 9u && vibeos_file_path_copy(f2, p2) == 9u &&
                       strcmp(p1, "/tmp/both") == 0 && strcmp(p2, "/tmp/both") == 0,
                   "renamed through one handle, the other's path follows");
        }
        (void)nt(VIBEOS_NT_NR_NtClose, h1, 0, 0, 0, 0);
        (void)nt(VIBEOS_NT_NR_NtClose, h2, 0, 0, 0, 0);
    }

    /* A directory renamed from here takes along who stands in it. */
    {
        uint64_t hd = 0;

        expect(lsys(83, lstr("/tmp/stood"), 0755, 0) == 0 && lsys(80, lstr("/tmp/stood"), 0, 0) == 0 &&
                   create_file(&hd, &info, VIBEOS_DELETE | VIBEOS_SYNCHRONIZE, "\\??\\C:\\tmp\\stood", 1, 0x21) ==
                       ST(VIBEOS_STATUS_SUCCESS),
               "a directory a process stands in, opened to be renamed");
        len = rename_info(buf, "\\??\\C:\\tmp\\moved", 0);
        expect(file_info(1, hd, buf, len, 10, &got) == ST(VIBEOS_STATUS_SUCCESS) &&
                   strcmp(ks_ps(me)->cwd, "/tmp/moved") == 0,
               "renamed, and the process stands in it still");
        (void)nt(VIBEOS_NT_NR_NtClose, hd, 0, 0, 0, 0);
        (void)lsys(80, lstr("/"), 0, 0);
        (void)lsys(84, lstr("/tmp/moved"), 0, 0);
    }

    /* Where a rename goes is where its path leads, a link in it included. */
    expect(lsys(83, lstr("/tmp/real"), 0755, 0) == 0 &&
               lsys(88 /* symlink */, lstr("/tmp/real"), lstr("/tmp/via"), 0) == 0 &&
               create_file(&h, &info, VIBEOS_GENERIC_READ | VIBEOS_DELETE, "\\??\\C:\\tmp\\goes", 2, 0x40) ==
                   ST(VIBEOS_STATUS_SUCCESS),
           "a directory, a link to it, and a file");
    len = rename_info(buf, "\\??\\C:\\tmp\\via\\there", 0);
    expect(file_info(1, h, buf, len, 10, &got) == ST(VIBEOS_STATUS_SUCCESS) &&
               vibeos_fs_lookup(m, "real/there", &n) == 0,
           "a rename through the link lands in the directory");
    (void)nt(VIBEOS_NT_NR_NtClose, h, 0, 0, 0, 0);
}

/* v7 review: a delete-on-close follows its file. Renamed away by a Linux
 * call, with another file made at the old name, the close takes the file it
 * was opened on and leaves the newcomer; and a directory marked for deletion
 * goes, which unlink alone could not do. */
static void t_delete_follows_file(void) {
    uint64_t h = 0, d = 0, info = 0, n = 0, buf = kf_ualloc(16), st = kf_ualloc(144);

    fresh(53);
    expect(create_file(&h, &info, VIBEOS_GENERIC_READ | VIBEOS_DELETE, "\\??\\C:\\tmp\\doc", 2, 0x1040) ==
               ST(VIBEOS_STATUS_SUCCESS),
           "a file that goes with its handle");
    expect(lsys(82 /* rename */, lstr("/tmp/doc"), lstr("/tmp/moved"), 0) == 0 &&
               lsys(85 /* creat */, lstr("/tmp/doc"), 0644, 0) >= 0 &&
               nt(VIBEOS_NT_NR_NtClose, h, 0, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS),
           "renamed by Linux, a newcomer made at its old name, and closed");
    expect(lsys(4 /* stat */, lstr("/tmp/doc"), st, 0) == 0 && lsys(4, lstr("/tmp/moved"), st, 0) < 0,
           "the close took the file it was opened on, not the newcomer");
    expect(create_file(&h, &info, VIBEOS_GENERIC_READ | VIBEOS_DELETE, "\\??\\C:\\tmp\\doc2", 2, 0x1040) ==
                   ST(VIBEOS_STATUS_SUCCESS) &&
               lsys(87 /* unlink */, lstr("/tmp/doc2"), 0, 0) == 0 &&
               lsys(85 /* creat */, lstr("/tmp/doc2"), 0644, 0) >= 0 &&
               nt(VIBEOS_NT_NR_NtClose, h, 0, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
               lsys(4, lstr("/tmp/doc2"), st, 0) == 0,
           "unlinked under it and replaced, the close removes nothing: the name is somebody else's now");
    expect(create_file(&d, &info, VIBEOS_GENERIC_READ | VIBEOS_DELETE, "\\??\\C:\\tmp\\gone", 2, 0x1) ==
                   ST(VIBEOS_STATUS_SUCCESS) &&
               (((uint8_t *)kf_uptr(buf))[0] = 1, file_info(1, d, buf, 1, 13, &n)) == ST(VIBEOS_STATUS_SUCCESS) &&
               nt(VIBEOS_NT_NR_NtClose, d, 0, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
               lsys(4, lstr("/tmp/gone"), st, 0) < 0,
           "and a directory marked for deletion is removed at its last close");
}

/* v7 review: C: is the process's root. Rooted elsewhere, an NT program finds
 * what is inside and nothing outside - by name, by "..", or by a case it
 * guessed. Latent until chroot exists (L8): every root is "/" today. */
static void t_nt_chroot(void) {
    uint64_t h = 0, info = 0;
    int me = fresh(54);

    expect(lsys(83 /* mkdir */, lstr("/tmp/jail"), 0755, 0) == 0 &&
               lsys(85 /* creat */, lstr("/tmp/jail/In.txt"), 0644, 0) >= 0 &&
               lsys(85, lstr("/tmp/out.txt"), 0644, 0) >= 0 &&
               (strcpy(ks_ps(me)->root, "/tmp/jail"), 1),
           "a process rooted in a directory with one file - chroot is L8's, so the root is set as it will -"
           " and another file outside");
    expect(create_file(&h, &info, VIBEOS_GENERIC_READ, "\\??\\C:\\in.TXT", 1, 0x40) == ST(VIBEOS_STATUS_SUCCESS) &&
               nt(VIBEOS_NT_NR_NtClose, h, 0, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS),
           "C:\\ is its root: the file inside opens, in another case");
    {
        long up = create_file(&h, &info, VIBEOS_GENERIC_READ, "\\??\\C:\\..\\out.txt", 1, 0x40);
        long abs = create_file(&h, &info, VIBEOS_GENERIC_READ, "\\??\\C:\\tmp\\out.txt", 1, 0x40);

        if (up != ST(VIBEOS_STATUS_OBJECT_NAME_NOT_FOUND) || (abs != ST(VIBEOS_STATUS_OBJECT_NAME_NOT_FOUND) &&
                                                               abs != ST(VIBEOS_STATUS_OBJECT_PATH_NOT_FOUND))) {
            printf("  chroot: .. %lx, machine path %lx\n", up, abs);
        }
        expect(up == ST(VIBEOS_STATUS_OBJECT_NAME_NOT_FOUND) &&
                   (abs == ST(VIBEOS_STATUS_OBJECT_NAME_NOT_FOUND) || abs == ST(VIBEOS_STATUS_OBJECT_PATH_NOT_FOUND)),
               "and nothing outside: not by .., not by the machine's path");
    }
    /* Nor is it told where it is, nor what a link out of it leads to (M-289). */
    {
        uint64_t buf = kf_ualloc(512), n = 0;
        const uint8_t *b = (const uint8_t *)kf_uptr(buf);
        static const char want[] = "\\In.txt";
        uint32_t k = 0;
        vibeos_cred_t was;
        long fd;

        expect(create_file(&h, &info, VIBEOS_GENERIC_READ, "\\??\\C:\\In.txt", 1, 0x40) == ST(VIBEOS_STATUS_SUCCESS) &&
                   file_info(0, h, buf, 200, 9 /* FileNameInformation */, &n) == ST(VIBEOS_STATUS_SUCCESS),
               "the file's name is asked for");
        while (want[k] && b[4u + 2u * k] == (uint8_t)want[k]) {
            k++;
        }
        expect(want[k] == 0 && *(const uint32_t *)b == 2u * k, "and starts at the process's root");
        (void)nt(VIBEOS_NT_NR_NtClose, h, 0, 0, 0, 0);

        strcpy(ks_ps(me)->root, "/");
        fd = lsys(85, lstr("/tmp/big.txt"), 0644, 0);
        expect(fd >= 0 && lsys(77 /* ftruncate */, (uint64_t)fd, 777, 0) == 0 &&
                   lsys(83, lstr("/tmp/shut"), 0700, 0) == 0 &&
                   lsys(82 /* rename */, lstr("/tmp/big.txt"), lstr("/tmp/shut/big.txt"), 0) == 0 &&
                   lsys(83, lstr("/tmp/open"), 0755, 0) == 0 &&
                   lsys(88 /* symlink */, lstr("/tmp/shut/big.txt"), lstr("/tmp/open/link"), 0) == 0,
               "a link in an open directory to a file in root's own");
        expect(create_file(&h, &info, VIBEOS_GENERIC_READ, "\\??\\C:\\tmp\\open", 1, 0x1) == ST(VIBEOS_STATUS_SUCCESS) &&
                   query_dir(h, buf, 512, 1, 1, "link", 1, &n) == ST(VIBEOS_STATUS_SUCCESS) &&
                   *(const uint64_t *)(b + 40) == 777u,
               "root is told its size");
        was = ks_ps(me)->cred;
        ks_ps(me)->cred.uid = ks_ps(me)->cred.euid = ks_ps(me)->cred.fsuid = 1000u;
        ks_ps(me)->cred.gid = ks_ps(me)->cred.egid = ks_ps(me)->cred.fsgid = 1000u;
        expect(query_dir(h, buf, 512, 1, 1, "link", 1, &n) == ST(VIBEOS_STATUS_SUCCESS) &&
                   *(const uint64_t *)(b + 40) != 777u,
               "somebody who cannot reach the file is told its name only");
        ks_ps(me)->cred = was;
        (void)nt(VIBEOS_NT_NR_NtClose, h, 0, 0, 0, 0);
    }
}

/* NtCreateThreadEx(handle, access, attributes, process, start, param, flags,
 * zero bits, stack size, maximum stack, attribute list). */
static uint64_t g_thread_zero_bits;

static long create_thread(uint64_t *h, uint64_t start, uint64_t param, uint64_t max_stack) {
    uint64_t out = kf_ualloc(8);
    uint64_t rest[7] = { start, param, 0, g_thread_zero_bits, 0, max_stack, 0 };
    long r;

    kf_next_sp(stack_args(rest, 7));
    r = nt(VIBEOS_NT_NR_NtCreateThreadEx, out, 0x001FFFFFu, 0, VIBEOS_NT_CURRENT_PROCESS, 0);
    *h = *(uint64_t *)kf_uptr(out);
    return r;
}

/* RLIMIT_NPROC holds for an NT thread as for a Linux clone (v8 review, M-134):
 * an unprivileged user at the limit gets no thread, the superuser does. */
static void t_thread_nproc(void) {
    uint64_t h = 0;
    int me = fresh(56);

    ks_image(me)->entry = kf_ualloc(16);
    ks_image(me)->start_arg = kf_ualloc(64);
    ks_ps(me)->cred.uid = ks_ps(me)->cred.euid = 1000u;
    ks_ps(me)->rlim_cur[VIBEOS_RLIM_NPROC] = 1u;   /* the caller itself is the one */
    expect(create_thread(&h, kf_ualloc(16), 0, 0) == ST(VIBEOS_STATUS_INSUFFICIENT_RESOURCES),
           "a user at RLIMIT_NPROC makes no NT thread");
    ks_ps(me)->cred.uid = ks_ps(me)->cred.euid = 0u;
    expect(create_thread(&h, kf_ualloc(16), 0, 0) == ST(VIBEOS_STATUS_SUCCESS),
           "and the superuser is not counted against it");
    g_thread_zero_bits = 25u;
    expect(create_thread(&h, kf_ualloc(16), 0, 0) == ST(VIBEOS_STATUS_INVALID_PARAMETER_3),
           "ZeroBits that are neither a count nor a mask");
    g_thread_zero_bits = 3u;
    expect(vibeos_vma_find(&ks_ps(me)->mm->vmas, 0x00400000u) == 0 &&
               create_thread(&h, kf_ualloc(16), 0, 0x100000u) == ST(VIBEOS_STATUS_SUCCESS) &&
               vibeos_vma_find(&ks_ps(me)->mm->vmas, 0x00400000u) != 0,
           "a thread whose stack is asked for below half a gigabyte has it there (WO-001)");
    g_thread_zero_bits = 0u;
}

/* W5 step 1: a thread is a task of the process, started at ntdll's entry with
 * (0, routine, parameter), on a stack and with a TEB of its own; its handle is
 * signalled when it ends; the last thread's end is the process's. */
static int g_recycle_slot;

static void recycle_slot(void) {
    kf_retire(g_recycle_slot);
    ks_id(g_recycle_slot)->pid = ks_id(g_recycle_slot)->tgid = 99u;
}

static long valloc(uint64_t *base, uint64_t *size, uint64_t zero, uint32_t type, uint32_t prot);   /* below */

static void t_create_thread(void) {
    uint64_t h = 0, routine = kf_ualloc(16), peb = kf_ualloc(64), ntdll_entry = kf_ualloc(16);
    uint64_t teb, sp, v = 0;
    const uint64_t *st = 0;
    int me = fresh(55), child = -1;
    uint32_t i;
    kf_outcome_t how = KF_RETURNED;

    ks_image(me)->entry = ntdll_entry;
    ks_image(me)->start_arg = peb;
    expect(create_thread(&h, routine, 0x1234u, 0) == ST(VIBEOS_STATUS_SUCCESS) && h != 0u,
           "NtCreateThreadEx makes a thread and a handle to it");
    for (i = 0; i < KF_SLOTS; i++) {
        if ((int)i != me && kf_task_start((int)i)[0] == ntdll_entry) {
            child = (int)i;
        }
    }
    expect(child >= 0 && vibeos_task_state((uint32_t)child) == VIBEOS_TASK_READY &&
               ks_id(child)->tgid == ks_id(me)->tgid && ks_id(child)->pid != ks_id(me)->pid &&
               ks_id(child)->is_thread && ks_ps(child) == ks_ps(me),
           "a ready task of the same process, with an id of its own");
    if (child < 0) {
        return;
    }
    st = kf_task_start(child);
    sp = st[1];
    expect(st[2] == 0u && st[3] == routine && st[4] == 0x1234u && (sp & 0xFu) == 8u,
           "started at ntdll's entry with rcx zero, the routine and its parameter, as after a call");
    teb = ks_gs_get(child);
    expect(teb != 0u && teb != ks_gs_get(me), "with a TEB of its own as %gs");
    expect(kf_peek(teb + VIBEOS_TEB_SELF, &v, 8) == 0 && v == teb &&
               kf_peek(teb + VIBEOS_TEB_PEB, &v, 8) == 0 && v == peb &&
               kf_peek(teb + VIBEOS_TEB_CLIENT_THREAD, &v, 8) == 0 && v == ks_id(child)->pid &&
               kf_peek(teb + VIBEOS_TEB_STACK_BASE, &v, 8) == 0 && v > sp &&
               kf_peek(teb + VIBEOS_TEB_STACK_LIMIT, &v, 8) == 0 && v < sp,
           "the TEB names itself, the PEB, the thread, and the stack around its sp");
    {
        uint64_t hi = 0, lo = 0;
        const vibeos_vma_t *guard, *below;

        (void)kf_peek(teb + VIBEOS_TEB_STACK_BASE, &hi, 8);
        (void)kf_peek(teb + VIBEOS_TEB_DEALLOCATION_STACK, &lo, 8);
        expect(v == hi - 0x2000u && lo == hi - 0x100000u, "two pages of a megabyte are the stack's yet");
        guard = vibeos_vma_find(&ks_ps(me)->mm->vmas, v - 1u);
        below = vibeos_vma_find(&ks_ps(me)->mm->vmas, v - 0x1001u);
        expect(guard && guard->len == 0x1000u &&
                   guard->user_prot == (VIBEOS_NT_PAGE_READWRITE | VIBEOS_NT_PAGE_GUARD) && below &&
                   below->state == VIBEOS_VMA_RESERVED && below->base == lo,
               "then a guard page, and the rest is reserved (WO-120)");
    }
    expect(wait1(h, 0) == ST(VIBEOS_STATUS_TIMEOUT), "a running thread's handle is not signalled");
    kf_set_current(child);
    (void)nt(VIBEOS_NT_NR_NtTerminateThread, VIBEOS_NT_CURRENT_THREAD, 77, 0, 0, &how);
    expect(how == KF_EXITED && kf_exit_code() == 77u && !kf_exit_was_group(),
           "NtTerminateThread ends the thread, not the process, with its status");
    {
        vibeos_vma_list_t *vm = &ks_ps(me)->mm->vmas;
        uint64_t lo = 0, up;

        (void)kf_peek(teb + VIBEOS_TEB_DEALLOCATION_STACK, &lo, 8);
        /* A base the program made up, inside its stack: that is no
         * allocation, and nothing of it goes. The TEB is one, and goes. */
        up = lo + 0x1000u;
        (void)kf_poke(teb + VIBEOS_TEB_DEALLOCATION_STACK, &up, 8);
        vibeos_nt_thread_exit(child);
        expect(vibeos_vma_find(vm, lo) && vibeos_vma_find(vm, up) && !vibeos_vma_find(vm, teb),
               "a thread's end frees its TEB, and no stack that is not an allocation's base");
        expect(valloc(&teb, &(uint64_t){ VIBEOS_TEB_PAGES * 4096u }, 0,
                      VIBEOS_NT_MEM_RESERVE | VIBEOS_NT_MEM_COMMIT, VIBEOS_NT_PAGE_READWRITE) ==
                       ST(VIBEOS_STATUS_SUCCESS) &&
                   kf_poke(teb + VIBEOS_TEB_DEALLOCATION_STACK, &lo, 8) == 0,
               "a TEB again, telling the truth");
        (void)ks_gs_set(child, teb);
        vibeos_nt_thread_exit(child);
        expect(!vibeos_vma_find(vm, lo) && !vibeos_vma_find(vm, sp) && !vibeos_vma_find(vm, teb),
               "and its whole stack, reserved pages and guard with it (WO-120)");
    }
    kf_set_current(me);
    (void)vibeos_task_transition((uint32_t)child, VIBEOS_TASK_ZOMBIE, "test");
    (void)vibeos_task_transition((uint32_t)child, VIBEOS_TASK_FREE, "test");
    expect(wait1(h, 0) == ST(VIBEOS_STATUS_SUCCESS), "and its handle is signalled, after its slot has gone");
    expect(create_thread(&h, 0x10u, 0, 0) == ST(VIBEOS_STATUS_ACCESS_VIOLATION),
           "a routine that is nobody's memory is refused");
    how = KF_RETURNED;
    (void)nt(VIBEOS_NT_NR_NtTerminateThread, 0, 5, 0, 0, &how);
    expect(how == KF_EXITED && kf_exit_code() == 5u && kf_exit_was_group(),
           "the last thread's end is the process's, with its status");
}

static long qthread(uint64_t h, uint32_t cls, uint64_t buf, uint32_t len);   /* below */

/* W7 step 2: a thread made in another process runs there - its address
 * space, its ntdll entry, its PEB - with a TEB and a stack made in that
 * process's memory, and only with PROCESS_CREATE_THREAD. */
static void t_remote_thread(void) {
    uint64_t cid = kf_ualloc(16), out = kf_ualloc(8);
    uint64_t rest[7] = { 0x12340000ull, 0x77u, 0, 0, 0, 0, 0 };
    uint64_t h, ro, teb, v = 0;
    int me = fresh(62), other = kf_spawn(63, 63), child = -1;
    uint32_t i;

    ks_image(me)->entry = kf_ualloc(16);
    ks_image(other)->entry = 0x10400000ull;   /* the other's ntdll, not ours */
    ks_image(other)->start_arg = 0x13FF0000ull;
    ((uint64_t *)kf_uptr(cid))[0] = 63u;
    ((uint64_t *)kf_uptr(cid))[1] = 0u;
    (void)nt(VIBEOS_NT_NR_NtOpenProcess, out, 0x0002u /* CREATE_THREAD */, 0, cid, 0);
    h = *(uint64_t *)kf_uptr(out);
    (void)nt(VIBEOS_NT_NR_NtOpenProcess, out, 0x0010u /* VM_READ */, 0, cid, 0);
    ro = *(uint64_t *)kf_uptr(out);

    kf_next_sp(stack_args(rest, 7));
    expect(nt(VIBEOS_NT_NR_NtCreateThreadEx, out, 0x001FFFFFu, 0, ro, 0) ==
               ST(VIBEOS_STATUS_ACCESS_DENIED),
           "a handle without PROCESS_CREATE_THREAD makes no thread there");
    kf_next_sp(stack_args(rest, 7));
    expect(nt(VIBEOS_NT_NR_NtCreateThreadEx, out, 0x001FFFFFu, 0, h, 0) == ST(VIBEOS_STATUS_SUCCESS),
           "NtCreateThreadEx with another process's handle");
    for (i = 0; i < KF_SLOTS; i++) {
        if ((int)i != other && kf_task_start((int)i)[0] == 0x10400000ull) {
            child = (int)i;
        }
    }
    expect(child >= 0 && ks_id(child)->tgid == 63u && ks_ps(child) == ks_ps(other) &&
               ks_vm(child).root == ks_vm(other).root && ks_vm(child).root != ks_vm(me).root,
           "the thread is the other's: its process, its address space, its ntdll's entry");
    if (child < 0) {
        return;
    }
    teb = ks_gs_get(child);
    expect(vibeos_vma_find(&ks_ps(other)->mm->vmas, teb) != 0 &&
               vibeos_vma_find(&ks_ps(me)->mm->vmas, teb) == 0,
           "its TEB is in the other's memory, not the caller's");
    kf_set_current(other);
    expect(kf_peek(teb + VIBEOS_TEB_SELF, &v, 8) == 0 && v == teb &&
               kf_peek(teb + VIBEOS_TEB_PEB, &v, 8) == 0 && v == 0x13FF0000ull &&
               kf_peek(teb + VIBEOS_TEB_CLIENT_PROCESS, &v, 8) == 0 && v == 63u,
           "and names itself, the other's PEB and the other's process id");
    kf_set_current(me);
    {
        uint64_t q = kf_ualloc(48), rest1[1] = { 0 };
        const uint64_t *tbi = (const uint64_t *)kf_uptr(q);

        kf_next_sp(stack_args(rest1, 1));
        expect(nt(VIBEOS_NT_NR_NtQueryInformationThread, *(uint64_t *)kf_uptr(out), 0, q, 48, 0) ==
                   ST(VIBEOS_STATUS_SUCCESS) && tbi[1] == teb && tbi[2] == 63u,
               "its handle reports the other's process id and the TEB made there");
    }
    {
        /* A routine that is not mapped anywhere is the thread's to fault on, as
         * Windows makes it (kernel32:process's test_TerminateProcess). */
        uint64_t bad[7] = { 0xDEADBEEFull, 0, 1u /* suspended */, 0, 0, 0, 0 };

        kf_next_sp(stack_args(bad, 7));
        expect(nt(VIBEOS_NT_NR_NtCreateThreadEx, out, 0x001FFFFFu, 0, h, 0) == ST(VIBEOS_STATUS_SUCCESS),
               "a thread at an address the other process has not mapped is still made there");
    }
    {
        /* ProcessBasicInformation answers PROCESS_QUERY_LIMITED_INFORMATION
         * (kernel32:process's test_process_info). */
        uint64_t q = kf_ualloc(48), z = 0, lim;

        (void)nt(VIBEOS_NT_NR_NtOpenProcess, out, 0x1000u, 0, cid, 0);
        lim = *(uint64_t *)kf_uptr(out);
        kf_next_sp(stack_args_(&z, 1));
        expect(nt(VIBEOS_NT_NR_NtQueryInformationProcess, lim, VIBEOS_NT_PROCESS_BASIC_INFORMATION, q, 48, 0) ==
                   ST(VIBEOS_STATUS_SUCCESS),
               "ProcessBasicInformation through a PROCESS_QUERY_LIMITED_INFORMATION handle");
    }
    expect(g_kf_aspace_pins == 0, "and the other's address space was let go");
    {
        /* THREAD_QUERY_LIMITED_INFORMATION answers the basic classes and not
         * the start address (kernel32:thread's test_thread_info). */
        uint64_t q = kf_ualloc(48), lim;

        ((uint64_t *)kf_uptr(cid))[0] = 0;
        ((uint64_t *)kf_uptr(cid))[1] = ks_id(me)->pid;
        expect(nt(VIBEOS_NT_NR_NtOpenThread, out, 0x0800u, 0, cid, 0) == ST(VIBEOS_STATUS_SUCCESS),
               "the caller's thread opened with THREAD_QUERY_LIMITED_INFORMATION");
        lim = *(uint64_t *)kf_uptr(out);
        expect(qthread(lim, 0, q, 48) == ST(VIBEOS_STATUS_SUCCESS) &&
                   qthread(lim, 1, q, 32) == ST(VIBEOS_STATUS_SUCCESS) &&
                   qthread(lim, 12, q, 4) == ST(VIBEOS_STATUS_SUCCESS),
               "answers ThreadBasicInformation, ThreadTimes, ThreadAmILastThread");
        expect(qthread(lim, 9, q, 8) == ST(VIBEOS_STATUS_ACCESS_DENIED),
               "but not the start address, which needs THREAD_QUERY_INFORMATION");
    }
}

static long create_thread_flags(uint64_t *h, uint64_t start, uint64_t flags) {
    uint64_t out = kf_ualloc(8);
    uint64_t rest[7] = { start, 0, flags, 0, 0, 0, 0 };
    long r;

    kf_next_sp(stack_args(rest, 7));
    r = nt(VIBEOS_NT_NR_NtCreateThreadEx, out, 0x001FFFFFu, 0, VIBEOS_NT_CURRENT_PROCESS, 0);
    *h = *(uint64_t *)kf_uptr(out);
    return r;
}

/* NtQueryInformationThread(h, class, buf, len, no return length): the fifth
 * argument is the stack's. */
static long qthread(uint64_t h, uint32_t cls, uint64_t buf, uint32_t len) {
    uint64_t rest[1] = { 0 };

    kf_next_sp(stack_args(rest, 1));
    return nt(VIBEOS_NT_NR_NtQueryInformationThread, h, cls, buf, len, 0);
}

/* NtCreateUserProcess's attribute list and create information (WO-016), as far
 * as the image, which is not there: a call that got that far says so. */
static long spawn_with(uint64_t params, uint32_t pflags, uint32_t tflags, uint64_t info, uint64_t list) {
    uint64_t rest[7] = { 0, 0, pflags, tflags, params, info, list };
    uint64_t ph = kf_ualloc(8);

    kf_next_sp(stack_args(rest, 7));
    return nt(VIBEOS_NT_NR_NtCreateUserProcess, ph, 0, 0, 0, 0);
}

static int killed(int slot);

static void t_spawn_extra(void) {
    static const char image[] = "\\??\\C:\\nowhere.exe";
    const uint32_t n = (uint32_t)sizeof(image) - 1u;
    uint64_t params = kf_ualloc(VIBEOS_RUPP_SIZE), name = kf_ualloc(2u * n), info = kf_ualloc(88), list = kf_ualloc(40);
    uint8_t *p;
    uint64_t *l = (uint64_t *)kf_uptr(list);
    const int me = fresh(59);
    long gone;
    uint32_t i;

    ks_image(me)->entry = kf_ualloc(16);
    p = (uint8_t *)kf_uptr(params);
    memset(p, 0, VIBEOS_RUPP_SIZE);
    p[VIBEOS_RUPP_FLAGS] = VIBEOS_RUPP_FLAG_NORMALIZED;
    for (i = 0; i < n; i++) {
        ((uint16_t *)kf_uptr(name))[i] = (uint16_t)(uint8_t)image[i];
    }
    p[VIBEOS_RUPP_IMAGE_PATH] = p[VIBEOS_RUPP_IMAGE_PATH + 2u] = (uint8_t)(2u * n);
    memcpy(&p[VIBEOS_RUPP_IMAGE_PATH + 8u], &name, 8u);
    *(uint64_t *)kf_uptr(info) = 88u;
    gone = spawn_with(params, 0, 0, info, 0);
    expect(gone != ST(VIBEOS_STATUS_INVALID_PARAMETER) && gone != ST(VIBEOS_STATUS_SUCCESS) &&
               gone != ST(VIBEOS_STATUS_ACCESS_VIOLATION),
           "an image that is not there is what is wrong with it");
    expect(spawn_with(params, 0, 5u, 0, 0) == ST(VIBEOS_STATUS_INVALID_PARAMETER),
           "a first thread is not hidden from a debugger");
    *(uint64_t *)kf_uptr(info) = 80u;
    expect(spawn_with(params, 0, 0, info, 0) == ST(VIBEOS_STATUS_INVALID_PARAMETER),
           "create information of another size");
    l[0] = 39u;
    expect(spawn_with(params, 0, 0, 0, list) == ST(VIBEOS_STATUS_INVALID_PARAMETER),
           "a list that is no whole number of attributes");
    l[0] = 40u;
    l[1] = 0x60000u;   /* the parent */
    l[2] = 8u;
    l[3] = 4u;
    l[4] = 0u;
    expect(spawn_with(params, 0, 0, 0, list) == ST(VIBEOS_STATUS_NOT_SUPPORTED), "somebody else's child is refused");
    l[1] = 0x2000Bu;   /* the handles to inherit */
    expect(spawn_with(params, 4u, 0, 0, list) == ST(VIBEOS_STATUS_NOT_SUPPORTED) &&
               spawn_with(params, 0, 0, 0, list) == gone,
           "a list of handles is not passed over when handles cross");
    /* The image from the list, with none in the parameters. */
    p[VIBEOS_RUPP_IMAGE_PATH] = 0;
    l[1] = 0x20005u;
    l[2] = 2u * n;
    l[3] = name;
    expect(spawn_with(params, 0, 0, 0, list) == gone &&
               spawn_with(params, 0, 0, 0, 0) == ST(VIBEOS_STATUS_INVALID_PARAMETER),
           "the image's name is the attribute's");
}

/* What the child does while its creator waits: becomes its own image and holds
 * itself (spawn_done), or could not. */
static uint32_t g_spawn_fails, g_spawn_waits;
static void spawn_execs(void) {
    uint32_t i;

    for (i = 0; i < ks_slots(); i++) {
        if (ks_id((int)i)->nt_spawning && vibeos_task_state(i) == VIBEOS_TASK_READY) {
            g_spawn_waits++;
            if (g_spawn_fails) {
                ks_id((int)i)->exit_code = g_spawn_fails;
                (void)ks_set_state((int)i, VIBEOS_TASK_ZOMBIE, "test");
            } else {
                ks_id((int)i)->nt_suspend = 1u;
                ks_id((int)i)->nt_spawning = 0u;
            }
        }
    }
}

/* The children of `me`, and one of them. */
static uint32_t spawned_of(int me, int *one) {
    uint32_t i, n = 0;

    for (i = 0; i < ks_slots(); i++) {
        if ((int)i != me && vibeos_task_state(i) != VIBEOS_TASK_FREE && ks_id((int)i)->ppid == ks_id(me)->pid) {
            *one = (int)i;
            n++;
        }
    }
    return n;
}

/* A child is started before its handles are made, and the caller may have no
 * room for them: it is told there is no process, and there is none (M-293). */
static void t_spawn_quota(void) {
    static const char image[] = "\\??\\C:\\win\\kid.exe";
    const uint32_t n = (uint32_t)sizeof(image) - 1u;
    uint64_t params, name, h = 0;
    const int me = fresh(59);
    uint32_t i, pid, kids = 0, left = 0;
    long r = ST(VIBEOS_STATUS_SUCCESS);
    uint8_t *p;

    kf_fs_add("/win", 0, 0, 1);
    kf_fs_add("/win/kid.exe", "MZ", 2, 0);
    params = kf_ualloc(VIBEOS_RUPP_SIZE);
    name = kf_ualloc(2u * n);
    ks_image(me)->entry = kf_ualloc(16);
    p = (uint8_t *)kf_uptr(params);
    memset(p, 0, VIBEOS_RUPP_SIZE);
    p[VIBEOS_RUPP_FLAGS] = VIBEOS_RUPP_FLAG_NORMALIZED;
    for (i = 0; i < n; i++) {
        ((uint16_t *)kf_uptr(name))[i] = (uint16_t)(uint8_t)image[i];
    }
    p[VIBEOS_RUPP_IMAGE_PATH] = p[VIBEOS_RUPP_IMAGE_PATH + 2u] = (uint8_t)(2u * n);
    memcpy(&p[VIBEOS_RUPP_IMAGE_PATH + 8u], &name, 8u);
    for (i = 0; i < 300u && r == ST(VIBEOS_STATUS_SUCCESS); i++) {
        r = create_event(&h, VIBEOS_EVENT_ALL_ACCESS, 0, VIBEOS_NT_NOTIFICATION_EVENT, 0);
    }
    g_spawn_waits = 0;
    kf_on_wait(spawn_execs);
    r = spawn_with(params, 0, 0, 0, 0);
    expect(r == ST(VIBEOS_STATUS_QUOTA_EXCEEDED), "no room for a handle to the child");
    for (pid = 1; pid < 65536u; pid++) {
        const int slot = ks_task_by_pid(pid);

        if (slot >= 0 && slot != me && ks_id(slot)->ppid == ks_id(me)->pid) {
            kids++;
            left += !killed(slot);
        }
    }
    expect(kids == 1u && left == 0u, "and the child that was started is ended");
}

/* The creator waits until its child is its own image (WO-017): what it does to
 * a suspended one before letting it go is done to that, and an image that
 * cannot run is a refusal. */
static void t_spawn_waits(void) {
    static const char image[] = "\\??\\C:\\win\\kid.exe";
    const uint32_t n = (uint32_t)sizeof(image) - 1u;
    uint64_t params, name;
    const int me = fresh(59);
    int kid = -1;
    uint32_t i;
    uint8_t *p;

    kf_fs_add("/win", 0, 0, 1);
    kf_fs_add("/win/kid.exe", "MZ", 2, 0);
    params = kf_ualloc(VIBEOS_RUPP_SIZE);
    name = kf_ualloc(2u * n);
    ks_image(me)->entry = kf_ualloc(16);
    p = (uint8_t *)kf_uptr(params);
    memset(p, 0, VIBEOS_RUPP_SIZE);
    p[VIBEOS_RUPP_FLAGS] = VIBEOS_RUPP_FLAG_NORMALIZED;
    for (i = 0; i < n; i++) {
        ((uint16_t *)kf_uptr(name))[i] = (uint16_t)(uint8_t)image[i];
    }
    p[VIBEOS_RUPP_IMAGE_PATH] = p[VIBEOS_RUPP_IMAGE_PATH + 2u] = (uint8_t)(2u * n);
    memcpy(&p[VIBEOS_RUPP_IMAGE_PATH + 8u], &name, 8u);

    g_spawn_waits = 0;
    kf_on_wait(spawn_execs);
    expect(spawn_with(params, 0, 1u /* suspended */, 0, 0) == ST(VIBEOS_STATUS_SUCCESS) && g_spawn_waits == 1u &&
               spawned_of(me, &kid) == 1u && !ks_id(kid)->nt_spawning && ks_id(kid)->nt_suspend == 1u,
           "a child made suspended is its own image already, and stays stopped");
    (void)ks_set_state(kid, VIBEOS_TASK_ZOMBIE, "test");
    vibeos_linux_reap(ks_id(kid)->pid);
    kf_on_wait(spawn_execs);
    expect(spawn_with(params, 0, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS) && g_spawn_waits == 2u &&
               spawned_of(me, &kid) == 1u && ks_id(kid)->nt_suspend == 0u,
           "one that was not is let go once it is");
    (void)ks_set_state(kid, VIBEOS_TASK_ZOMBIE, "test");
    vibeos_linux_reap(ks_id(kid)->pid);
    g_spawn_fails = VIBEOS_STATUS_INVALID_IMAGE_FORMAT;
    kf_on_wait(spawn_execs);
    expect(spawn_with(params, 0, 0, 0, 0) == ST(VIBEOS_STATUS_INVALID_IMAGE_FORMAT) && spawned_of(me, &kid) == 0u,
           "an image that cannot run is refused with why, and leaves no child");
    g_spawn_fails = 0;
}

/* ThreadNameInformation: what a thread is called (WO-020). */
static void t_thread_name(void) {
    uint64_t s = kf_ualloc(16), text = kf_ualloc(600), buf = kf_ualloc(300), ret = kf_ualloc(4), out = kf_ualloc(8);
    const uint64_t me = VIBEOS_NT_CURRENT_THREAD;
    uint64_t rest[1] = { ret }, cid, q, sl;
    uint16_t *w = (uint16_t *)kf_uptr(text), *u = (uint16_t *)kf_uptr(s);
    uint8_t *b = (uint8_t *)kf_uptr(buf);
    uint32_t i;

    fresh(58);
    for (i = 0; i < 300u; i++) {
        w[i] = (uint16_t)('a' + i % 26u);
    }
    kf_next_sp(stack_args(rest, 1));
    expect(nt(VIBEOS_NT_NR_NtQueryInformationThread, me, 38u, 0, 0, 0) == ST(VIBEOS_STATUS_BUFFER_TOO_SMALL) &&
               *(uint32_t *)kf_uptr(ret) == 16u,
           "a thread nobody named has an empty name, and says what it takes to hold it");
    u[0] = u[1] = 8u;
    ((uint64_t *)kf_uptr(s))[1] = text;
    expect(nt(VIBEOS_NT_NR_NtSetInformationThread, me, 38u, s, 15u, 0) == ST(VIBEOS_STATUS_INFO_LENGTH_MISMATCH) &&
               nt(VIBEOS_NT_NR_NtSetInformationThread, me, 38u, s, 16u, 0) == ST(VIBEOS_STATUS_SUCCESS),
           "a name is a UNICODE_STRING");
    expect(qthread(me, 38u, buf, 23u) == ST(VIBEOS_STATUS_BUFFER_TOO_SMALL) &&
               qthread(me, 38u, buf, 24u) == ST(VIBEOS_STATUS_SUCCESS) && b[0] == 8u && b[2] == 8u &&
               ((uint64_t *)(void *)b)[1] == buf + 16u && b[16] == 'a' && b[22] == 'd',
           "and comes back with its characters behind it");
    /* Through handles that may do no more than this. */
    cid = kf_ualloc(16);
    ((uint64_t *)kf_uptr(cid))[0] = 0u;
    ((uint64_t *)kf_uptr(cid))[1] = ks_id(ks_current())->pid;
    (void)nt(VIBEOS_NT_NR_NtOpenThread, out, 0x0800u, oattr(0, 0), cid, 0);
    q = *(uint64_t *)kf_uptr(out);
    (void)nt(VIBEOS_NT_NR_NtOpenThread, out, 0x0400u, oattr(0, 0), cid, 0);
    sl = *(uint64_t *)kf_uptr(out);
    u[0] = u[1] = 600u;
    expect(nt(VIBEOS_NT_NR_NtSetInformationThread, q, 38u, s, 16u, 0) == ST(VIBEOS_STATUS_ACCESS_DENIED) &&
               nt(VIBEOS_NT_NR_NtSetInformationThread, sl, 38u, s, 16u, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
               qthread(sl, 38u, buf, 300u) == ST(VIBEOS_STATUS_ACCESS_DENIED) &&
               qthread(q, 38u, buf, 300u) == ST(VIBEOS_STATUS_SUCCESS) && b[0] == 0u && b[1] == 1u,
           "the limited rights are enough, each for its own; a long name is cut");
    ((uint64_t *)kf_uptr(s))[1] = 0;
    expect(nt(VIBEOS_NT_NR_NtSetInformationThread, me, 38u, s, 16u, 0) == ST(VIBEOS_STATUS_ACCESS_VIOLATION),
           "characters that are nowhere");
    fresh(58);
    expect(qthread(me, 38u, buf, 300u) == ST(VIBEOS_STATUS_SUCCESS) && b[0] == 0u && b[1] == 0u,
           "the next thread of the slot has no name of the last one's");
}

/* The slot of the thread `h` names, through its basic information. */
static int thread_slot(uint64_t h) {
    uint64_t buf = kf_ualloc(48);
    uint32_t i;

    if (qthread(h, 0, buf, 48) != ST(VIBEOS_STATUS_SUCCESS)) {
        return -1;
    }
    for (i = 0; i < KF_SLOTS; i++) {
        if (vibeos_task_state(i) != VIBEOS_TASK_FREE && ks_id((int)i)->pid == ((uint64_t *)kf_uptr(buf))[3]) {
            return (int)i;
        }
    }
    return -1;
}

/* W5 steps 2 and 3: what a thread says of itself, the ways to name one, and
 * suspend, resume and alert. */
static void t_thread_info(void) {
    uint64_t h = 0, h2 = 0, buf = kf_ualloc(64), prev = kf_ualloc(4), cid = kf_ualloc(16);
    uint64_t routine = kf_ualloc(16), out = kf_ualloc(8);
    const uint8_t *b = (const uint8_t *)kf_uptr(buf);
    int me = fresh(56), child;
    kf_outcome_t how = KF_RETURNED;

    ks_image(me)->entry = kf_ualloc(16);
    ks_image(me)->start_arg = kf_ualloc(64);
    expect(create_thread_flags(&h, routine, 0x1u | 0x4u /* suspended, hidden */) == ST(VIBEOS_STATUS_SUCCESS),
           "a thread made suspended and hidden from a debugger");
    child = thread_slot(h);
    expect(child >= 0 && vibeos_task_state((uint32_t)child) == VIBEOS_TASK_SETUP,
           "a suspended thread is made and not started");
    ((uint64_t *)kf_uptr(cid))[0] = 0;
    ((uint64_t *)kf_uptr(cid))[1] = ks_id(child)->pid;
    expect(nt(VIBEOS_NT_NR_NtOpenThread, out, 0x001FFFFFu, 0, cid, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
               thread_slot(*(uint64_t *)kf_uptr(out)) == child,
           "and is found by its id all the same");
    expect(qthread(h, 0, buf, 48) == ST(VIBEOS_STATUS_SUCCESS) &&
               *(const uint32_t *)b == 0x103u && *(const uint64_t *)(b + 8) == ks_gs_get(child) &&
               *(const uint64_t *)(b + 16) == ks_id(me)->tgid,
           "ThreadBasicInformation: still active, its TEB, its process");
    memset((void *)b, 0xCC, 8);
    expect(qthread(h, 17, buf, 1) == ST(VIBEOS_STATUS_SUCCESS) &&
               b[0] == 1u,
           "ThreadHideFromDebugger says it was hidden");
    expect(qthread(h, 0, buf, 40) == ST(VIBEOS_STATUS_INFO_LENGTH_MISMATCH) &&
               qthread(h, 99, buf, 8) == ST(VIBEOS_STATUS_INVALID_INFO_CLASS),
           "a length short of the class, a class not answered");
    expect(nt(VIBEOS_NT_NR_NtSuspendThread, h, prev, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
               *(uint32_t *)kf_uptr(prev) == 1u,
           "a second suspension: the count was one");
    expect(nt(VIBEOS_NT_NR_NtResumeThread, h, prev, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
               *(uint32_t *)kf_uptr(prev) == 2u && vibeos_task_state((uint32_t)child) == VIBEOS_TASK_SETUP,
           "one resume takes it back to one, and it is not started");
    expect(nt(VIBEOS_NT_NR_NtResumeThread, h, prev, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
               *(uint32_t *)kf_uptr(prev) == 1u && vibeos_task_state((uint32_t)child) == VIBEOS_TASK_READY,
           "the last resume starts it");
    expect(nt(VIBEOS_NT_NR_NtResumeThread, h, prev, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
               *(uint32_t *)kf_uptr(prev) == 0u,
           "a resume of a running thread changes nothing and says zero");
    expect(nt(VIBEOS_NT_NR_NtAlertThread, h, 0, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS) && ks_id(child)->nt_alerted,
           "NtAlertThread alerts it");
    ((uint64_t *)kf_uptr(cid))[0] = 0;
    ((uint64_t *)kf_uptr(cid))[1] = ks_id(child)->pid;
    expect(nt(VIBEOS_NT_NR_NtOpenThread, out, 0x001FFFFFu, 0, cid, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
               thread_slot(*(uint64_t *)kf_uptr(out)) == child,
           "NtOpenThread finds it by its id");
    ((uint64_t *)kf_uptr(cid))[1] = 99999u;
    expect(nt(VIBEOS_NT_NR_NtOpenThread, out, 0x001FFFFFu, 0, cid, 0) == ST(VIBEOS_STATUS_INVALID_CID),
           "and an id nobody has is no thread");
    {
        int other = kf_spawn(58, 58);

        ((uint64_t *)kf_uptr(cid))[1] = ks_id(other)->pid;
        expect(nt(VIBEOS_NT_NR_NtOpenThread, out, 0x001FFFFFu, 0, cid, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
                   thread_slot(*(uint64_t *)kf_uptr(out)) == other, "another process's thread, by its id alone");
        ((uint64_t *)kf_uptr(cid))[0] = 57u;
        expect(nt(VIBEOS_NT_NR_NtOpenThread, out, 0x001FFFFFu, 0, cid, 0) == ST(VIBEOS_STATUS_INVALID_CID),
               "but not as another's");
        ((uint64_t *)kf_uptr(cid))[0] = 0;
        ks_ps(ks_current())->cred.euid = 1000u;
        expect(nt(VIBEOS_NT_NR_NtOpenThread, out, 0x001FFFFFu, 0, cid, 0) == ST(VIBEOS_STATUS_ACCESS_DENIED),
               "nor by somebody who may not have its process");
        ks_ps(ks_current())->cred.euid = 0;
    }
    {
        /* What a thread is told to be, it says it is. */
        uint64_t in = kf_ualloc(16);
        int32_t *prio = (int32_t *)kf_uptr(in);
        uint64_t *mask = (uint64_t *)kf_uptr(in);
        const uint64_t set = VIBEOS_NT_NR_NtSetInformationThread;

        *prio = -2;
        expect(nt(set, h, 3, in, 4, 0) == ST(VIBEOS_STATUS_SUCCESS) && qthread(h, 0, buf, 48) == 0 &&
                   *(const int32_t *)(b + 44) == -2 && *(const int32_t *)(b + 40) == 6,
               "a thread's priority is the one it was given");
        *prio = 3;
        expect(nt(set, h, 3, in, 4, 0) == ST(VIBEOS_STATUS_INVALID_PARAMETER) && qthread(h, 0, buf, 48) == 0 &&
                   *(const int32_t *)(b + 44) == -2, "one past the ends is refused, and changes nothing");
        mask[0] = 0x2u;
        expect(nt(set, h, 4, in, 8, 0) == ST(VIBEOS_STATUS_SUCCESS) && ks_task_affinity(child) == 0x2u &&
                   qthread(h, 0, buf, 48) == 0 && *(const uint64_t *)(b + 32) == 0x2u,
               "a thread is kept on the cores it was given");
        mask[0] = 0x10u;
        expect(nt(set, h, 4, in, 8, 0) == ST(VIBEOS_STATUS_INVALID_PARAMETER) && ks_task_affinity(child) == 0x2u,
               "a core the machine has not is refused");
        mask[0] = 0x4u;
        mask[1] = 1u;
        expect(nt(set, h, 30, in, 16, 0) == ST(VIBEOS_STATUS_INVALID_PARAMETER), "there is one group of them");
        mask[0] = ~0ull >> 3;
        expect(nt(set, h, 4, in, 8, 0) == ST(VIBEOS_STATUS_SUCCESS) && qthread(h, 30, buf, 16) == 0 &&
                   *(const uint64_t *)b == 0xFu, "all ones is every core");
    }
    {
        /* A thread that runs, suspended: it stops and its process does not,
         * SIGCONT is not for it, and a resume that comes before the stop was
         * taken leaves nothing pending (WO-020). */
        struct ks_regs fr;
        const uint64_t stop = 1ull << VIBEOS_SIGSTOP;

        memset(&fr, 0, sizeof(fr));
        ks_id(me)->stop_sig = 0;
        expect(nt(VIBEOS_NT_NR_NtSuspendThread, h, prev, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
                   nt(VIBEOS_NT_NR_NtResumeThread, h, prev, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
                   (ks_id(child)->sig_pending & stop) == 0u,
               "suspended and resumed before it ran: no stop left behind");
        (void)nt(VIBEOS_NT_NR_NtSuspendThread, h, prev, 0, 0, 0);
        kf_set_current(child);
        (void)linux_signal_deliver(&fr);
        kf_set_current(me);
        expect(ks_id(child)->signal_stopped == 1u && ks_id(me)->stop_sig == 0u &&
                   (ks_id(me)->sig_pending & stop) == 0u,
               "a suspended thread stops alone, not with its process");
        (void)ks_signal_send(me, VIBEOS_SIGCONT, 0);
        ks_id(me)->sig_pending = 0;
        expect(ks_id(child)->signal_stopped == 1u, "SIGCONT does not end a suspension");
        {
            /* WO-007: a stopped thread's registers, read and changed. */
            uint64_t ctx = (kf_ualloc(0x4E0) + 15u) & ~15ull;
            uint8_t *c = (uint8_t *)kf_uptr(ctx);

            kf_task_regs(child)->ip = 0x4321u;
            kf_task_regs(child)->other[9] = 0xBBu;   /* rbx */
            *(uint32_t *)(c + 0x30) = 0x0010000Bu;
            expect(nt(VIBEOS_NT_NR_NtGetContextThread, h, ctx, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
                       *(uint64_t *)(c + 0xF8) == 0x4321u && *(uint64_t *)(c + 0x90) == 0xBBu &&
                       ks_id(child)->nt_suspend == 1u && ks_id(child)->signal_stopped == 1u,
                   "NtGetContextThread reads a suspended thread's registers, and leaves it suspended");
            *(uint64_t *)(c + 0xF8) = 0x5678u;
            *(uint64_t *)(c + 0x90) = 0xCCu;
            *(uint32_t *)(c + 0x30) = 0x00100001u;   /* CONTEXT_CONTROL */
            expect(nt(VIBEOS_NT_NR_NtSetContextThread, h, ctx, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
                       kf_task_regs(child)->ip == 0x5678u && kf_task_regs(child)->other[9] == 0xBBu,
                   "NtSetContextThread changes the parts its flags name, and only those");
            *(uint64_t *)(c + 0xF8) = ~0ull;
            expect(nt(VIBEOS_NT_NR_NtSetContextThread, h, ctx, 0, 0, 0) == ST(VIBEOS_STATUS_INVALID_PARAMETER) &&
                       kf_task_regs(child)->ip == 0x5678u, "not to an address no program has");
        }
        expect(nt(VIBEOS_NT_NR_NtResumeThread, h, prev, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
                   ks_id(child)->signal_stopped == 0u &&
                   vibeos_task_state((uint32_t)child) == VIBEOS_TASK_READY,
               "a resume does");
    }
    {
        /* A suspension sends the stop SIGSTOP is; a thread waiting when it
         * comes keeps waiting, rather than ending its wait STATUS_USER_APC. */
        uint64_t ev = 0;

        (void)create_event(&ev, VIBEOS_EVENT_ALL_ACCESS, 0, VIBEOS_NT_NOTIFICATION_EVENT, 0);
        ks_id(me)->sig_pending |= 1ull << VIBEOS_SIGSTOP;
        expect(wait1(ev, -200000) == ST(VIBEOS_STATUS_TIMEOUT),
               "a pending stop does not end a wait: it waits out its time");
        ks_id(me)->sig_pending = 0;
    }
    {
        uint64_t rest[2] = { 0, out };

        kf_next_sp(stack_args(rest, 2));
        expect(nt(VIBEOS_NT_NR_NtGetNextThread, VIBEOS_NT_CURRENT_PROCESS, 0, 0x001FFFFFu, 0, 0) ==
                   ST(VIBEOS_STATUS_SUCCESS) && thread_slot(*(uint64_t *)kf_uptr(out)) >= 0,
               "NtGetNextThread walks the process's threads");
        h2 = *(uint64_t *)kf_uptr(out);
        kf_next_sp(stack_args(rest, 2));
        (void)nt(VIBEOS_NT_NR_NtGetNextThread, VIBEOS_NT_CURRENT_PROCESS, h2, 0x001FFFFFu, 0, 0);
        h2 = *(uint64_t *)kf_uptr(out);
        kf_next_sp(stack_args(rest, 2));
        expect(nt(VIBEOS_NT_NR_NtGetNextThread, VIBEOS_NT_CURRENT_PROCESS, h2, 0x001FFFFFu, 0, 0) ==
                   ST(VIBEOS_STATUS_NO_MORE_ENTRIES),
               "two threads, and then no more");
    }
    expect(nt(VIBEOS_NT_NR_NtTerminateThread, h, 9, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
               ks_id(child)->exec_killed && (ks_id(child)->sig_pending & (1ull << VIBEOS_SIGKILL)) != 0u,
           "NtTerminateThread of another thread kills that thread alone");
    expect(qthread(h, 0, buf, 48) == ST(VIBEOS_STATUS_SUCCESS) &&
               *(const uint32_t *)b == 9u,
           "and its handle reports the status it was given");
    (void)how;
}

/* W5 step 7: waitable timers and keyed events. */
static void t_timers(void) {
    uint64_t h = 0, out = kf_ualloc(8), due = kf_ualloc(8), cur = kf_ualloc(4), buf = kf_ualloc(16);

    fresh(57);
    expect(nt(VIBEOS_NT_NR_NtCreateTimer, out, 0x001F0003u, 0, 1 /* synchronization */, 0) ==
               ST(VIBEOS_STATUS_SUCCESS),
           "a synchronization timer");
    h = *(uint64_t *)kf_uptr(out);
    expect(wait1(h, 0) == ST(VIBEOS_STATUS_TIMEOUT), "not signalled before it is set");
    *(int64_t *)kf_uptr(due) = -500000;   /* 50 ms from now */
    {
        uint64_t rest[3] = { 0, 0, cur };

        kf_next_sp(stack_args(rest, 3));
        expect(nt(VIBEOS_NT_NR_NtSetTimer, h, due, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS),
               "set fifty milliseconds out");
    }
    expect(wait1(h, 0) == ST(VIBEOS_STATUS_TIMEOUT), "not yet due");
    expect(wait1(h, -10000000) == ST(VIBEOS_STATUS_SUCCESS), "a wait sees it fire");
    expect(wait1(h, 0) == ST(VIBEOS_STATUS_TIMEOUT), "and the waiter took it: a synchronization timer");
    {
        uint64_t rest[1] = { 0 };

        kf_next_sp(stack_args(rest, 1));
        expect(nt(VIBEOS_NT_NR_NtQueryTimer, h, 0, buf, 12, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
                   ((uint8_t *)kf_uptr(buf))[8] == 0u,
               "NtQueryTimer: not signalled now");
    }
    expect(nt(VIBEOS_NT_NR_NtCreateTimer, out, 0x001F0003u, 0, 0 /* notification */, 0) ==
               ST(VIBEOS_STATUS_SUCCESS),
           "a notification timer");
    h = *(uint64_t *)kf_uptr(out);
    *(int64_t *)kf_uptr(due) = -1;
    {
        uint64_t rest[3] = { 0, 0, 0 };

        kf_next_sp(stack_args(rest, 3));
        (void)nt(VIBEOS_NT_NR_NtSetTimer, h, due, 0, 0, 0);
    }
    expect(wait1(h, -10000000) == ST(VIBEOS_STATUS_SUCCESS) && wait1(h, 0) == ST(VIBEOS_STATUS_SUCCESS),
           "a notification timer stays signalled for every waiter");
    expect(nt(VIBEOS_NT_NR_NtCancelTimer, h, cur, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
               ((uint8_t *)kf_uptr(cur))[0] == 1u,
           "a cancel says it was signalled");
    /* #276: a periodic timer nobody looked at for a long time catches up in
     * one step, and is still periodic after it: due once now, and again a
     * period later. */
    expect(nt(VIBEOS_NT_NR_NtCreateTimer, out, 0x001F0003u, 0, 1 /* synchronization */, 0) ==
               ST(VIBEOS_STATUS_SUCCESS),
           "a periodic synchronization timer");
    h = *(uint64_t *)kf_uptr(out);
    *(int64_t *)kf_uptr(due) = -1;
    {
        uint64_t rest[3] = { 0, 10 /* Period, ms: one tick */, 0 };

        kf_next_sp(stack_args(rest, 3));
        expect(nt(VIBEOS_NT_NR_NtSetTimer, h, due, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS),
               "set with a ten-millisecond period");
    }
    kf_cpu(100000u, 0);
    expect(wait1(h, 0) == ST(VIBEOS_STATUS_SUCCESS), "after a hundred thousand missed periods it is due once");
    expect(wait1(h, 0) == ST(VIBEOS_STATUS_TIMEOUT), "only once: the missed periods are not each a signal");
    expect(wait1(h, -10000000) == ST(VIBEOS_STATUS_SUCCESS), "and it fires again a period later");
    (void)nt(VIBEOS_NT_NR_NtCancelTimer, h, 0, 0, 0, 0);
    {
        uint64_t t = kf_ualloc(8);

        *(int64_t *)kf_uptr(t) = -100000;
        expect(nt(VIBEOS_NT_NR_NtCreateKeyedEvent, out, 0x001F0003u, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
                   nt(VIBEOS_NT_NR_NtWaitForSingleObject, *(uint64_t *)kf_uptr(out), 0, t, 0, 0) ==
                       ST(VIBEOS_STATUS_SUCCESS),
               "a wait on a keyed event itself ends at once (WO-011)");
        expect(nt(VIBEOS_NT_NR_NtCreateKeyedEvent, out, 0x000F0003u, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS),
               "a keyed event");
        h = *(uint64_t *)kf_uptr(out);
        expect(nt(VIBEOS_NT_NR_NtWaitForKeyedEvent, h, 0x1000, 0, t, 0) == ST(VIBEOS_STATUS_TIMEOUT) &&
                   nt(VIBEOS_NT_NR_NtReleaseKeyedEvent, h, 0x1000, 0, t, 0) == ST(VIBEOS_STATUS_TIMEOUT),
               "a wait with no release, and a release with no waiter, each time out");
        expect(nt(VIBEOS_NT_NR_NtWaitForKeyedEvent, h, 0x1001, 0, t, 0) == ST(VIBEOS_STATUS_INVALID_PARAMETER_1),
               "an odd key is refused");
        expect(nt(VIBEOS_NT_NR_NtReleaseKeyedEvent, 0, 0x2000, 0, t, 0) == ST(VIBEOS_STATUS_TIMEOUT),
               "handle 0 is the process's keyed event");
        {
            /* M-283: twenty threads' worth of waits nobody ends, and a release
             * nobody takes, in one process; another has keys of its own. */
            kf_outcome_t how = KF_RETURNED;
            int first = ks_current(), blocked = 1;
            uint32_t i;

            for (i = 0; i < 20u; i++) {
                (void)nt(VIBEOS_NT_NR_NtWaitForKeyedEvent, 0, 0x3000u + 2u * i, 0, 0, &how);
                blocked &= how != KF_RETURNED;
            }
            (void)nt(VIBEOS_NT_NR_NtReleaseKeyedEvent, 0, 0x4000, 0, 0, &how);
            expect(blocked && how != KF_RETURNED, "twenty waits and a release wait on handle 0");
            kf_set_current(kf_spawn(77, 77));
            expect(nt(VIBEOS_NT_NR_NtWaitForKeyedEvent, 0, 0x5000, 0, t, 0) == ST(VIBEOS_STATUS_TIMEOUT),
                   "another process still has room to wait");
            expect(nt(VIBEOS_NT_NR_NtWaitForKeyedEvent, 0, 0x4000, 0, t, 0) == ST(VIBEOS_STATUS_TIMEOUT),
                   "and does not take the first one's release");
            kf_set_current(first);
            expect(nt(VIBEOS_NT_NR_NtWaitForKeyedEvent, 0, 0x4000, 0, t, 0) == ST(VIBEOS_STATUS_SUCCESS),
                   "which its own process does");
        }
    }
}

/* CONTEXT_FULL names FLOATING_POINT, so the x87/SSE state goes into an APC's
 * context and NtContinue puts it back (v8 review, M-139): an APC routine that
 * used an XMM register handed the interrupted code back one it never wrote.
 * The fake's CPU state is g_kf_fpu. */
extern unsigned char g_kf_fpu[832];

static void t_apc_fpu(void) {
    uint64_t routine = kf_ualloc(16), interval = kf_ualloc(8), stack = kf_ualloc(16384);
    uint64_t top = (stack + 16384u) & ~0xFull, ctx, entry = kf_ualloc(16);
    uint8_t area[512];
    uint32_t mx = 0, i;
    int me = fresh(57);

    ks_image(me)->entry = entry;
    *(int64_t *)kf_uptr(interval) = -100000;
    for (i = 0; i < 512u; i++) {
        g_kf_fpu[i] = (unsigned char)(i * 13u + 1u);
    }
    g_kf_fpu[24] = 0x80;   /* MXCSR 0x1F80, the default */
    g_kf_fpu[25] = 0x1F;
    g_kf_fpu[26] = g_kf_fpu[27] = 0;
    {
        uint64_t rest[1] = { 0 };

        kf_next_sp(stack_args(rest, 1));
        (void)nt(VIBEOS_NT_NR_NtQueueApcThread, VIBEOS_NT_CURRENT_THREAD, routine, 1, 2, 0);
    }
    kf_next_sp(top);
    (void)nt(VIBEOS_NT_NR_NtDelayExecution, 1, interval, 0, 0, 0);
    ctx = kf_last_frame()->arg2;
    expect(kf_peek(ctx + 0x100, area, sizeof(area)) == 0 && memcmp(area, g_kf_fpu, sizeof(area)) == 0 &&
               kf_peek(ctx + 0x34, &mx, 4) == 0 && mx == 0x1F80u,
           "an APC's context holds the x87/SSE state in FltSave, and MxCsr beside it");
    area[160] ^= 0xFFu;   /* xmm0's first byte, changed by the handler */
    expect(kf_poke(ctx + 0x100, area, sizeof(area)) == 0, "the context's FltSave changed");
    kf_next_sp(kf_last_frame()->sp);
    (void)nt(VIBEOS_NT_NR_NtContinue, ctx, 0, 0, 0, 0);
    expect(g_kf_fpu[160] == area[160], "and NtContinue puts it back into the CPU");
}

/* W5 step 4: an APC queued for a thread runs when it next waits alertably:
 * the wait ends STATUS_USER_APC and the thread enters ntdll with rcx 1, the
 * context to go back to in rdx and the APC in r8; NtContinue goes back. */
static void t_apcs(void) {
    uint64_t routine = kf_ualloc(16), interval = kf_ualloc(8), stack = kf_ualloc(16384);
    uint64_t top = (stack + 16384u) & ~0xFull, ctx, rec, v = 0, entry = kf_ualloc(16);
    const struct ks_regs *f;
    int me = fresh(59);
    long r;

    ks_image(me)->entry = entry;
    *(int64_t *)kf_uptr(interval) = -100000;
    {
        uint64_t rest[1] = { 33 };

        kf_next_sp(stack_args(rest, 1));
        expect(nt(VIBEOS_NT_NR_NtQueueApcThread, VIBEOS_NT_CURRENT_THREAD, routine, 11, 22, 0) ==
                   ST(VIBEOS_STATUS_SUCCESS),
               "NtQueueApcThread queues a call for the calling thread");
    }
    kf_next_sp(top);
    expect(nt(VIBEOS_NT_NR_NtDelayExecution, 0, interval, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS),
           "a wait that is not alertable runs no APC");
    kf_next_sp(top);
    r = nt(VIBEOS_NT_NR_NtDelayExecution, 1, interval, 0, 0, 0);
    f = kf_last_frame();
    ctx = f->arg2;          /* rdx */
    rec = f->other[0];      /* r8  */
    expect(r == ST(VIBEOS_STATUS_USER_APC) && f->ip == entry && f->rcx == 1u && ctx < top && rec < ctx &&
               (f->sp & 0xFu) == 8u,
           "an alertable wait ends USER_APC, into ntdll's entry with the APC's mark");
    expect(kf_peek(rec, &v, 8) == 0 && v == routine && kf_peek(rec + 8, &v, 8) == 0 && v == 11u &&
               kf_peek(rec + 24, &v, 8) == 0 && v == 33u,
           "the APC's record: the routine and its three arguments");
    expect(kf_peek(ctx + 0x78, &v, 8) == 0 && v == 0xC0u && kf_peek(ctx + 0x98, &v, 8) == 0 && v == top,
           "and the context to go back to: rax USER_APC, the stack it waited on");
    kf_next_sp(f->sp);
    expect(nt(VIBEOS_NT_NR_NtContinue, ctx, 0, 0, 0, 0) == ST(VIBEOS_STATUS_USER_APC) &&
               kf_last_frame()->sp == top && kf_last_frame()->rcx != 1u,
           "NtContinue goes back to the context, rax and stack and all");
    expect(nt(VIBEOS_NT_NR_NtTestAlert, 0, 0, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS),
           "NtTestAlert with nothing queued");
    {
        /* WO-008: a timer's completion routine is an APC of whoever set it. */
        uint64_t out = kf_ualloc(8), due = kf_ualloc(8), h, rest[3] = { 0, 0, 0 };
        int other = kf_spawn(61, 61);

        expect(nt(VIBEOS_NT_NR_NtCreateTimer, out, 0x001F0003u, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS),
               "a timer for a completion routine");
        h = *(uint64_t *)kf_uptr(out);
        *(int64_t *)kf_uptr(due) = -1;
        kf_next_sp(stack_args(rest, 3));
        expect(nt(VIBEOS_NT_NR_NtSetTimer, h, due, routine, 0x77, 0) == ST(VIBEOS_STATUS_SUCCESS),
               "NtSetTimer takes one");
        kf_cpu(5u, 0);
        kf_next_sp(top);
        expect(nt(VIBEOS_NT_NR_NtDelayExecution, 0, interval, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS),
               "due, it does not run in a wait that is not alertable");
        kf_set_current(other);
        kf_next_sp(top);
        expect(nt(VIBEOS_NT_NR_NtDelayExecution, 1, interval, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS),
               "nor in another thread's");
        kf_set_current(me);
        kf_next_sp(top);
        r = nt(VIBEOS_NT_NR_NtDelayExecution, 1, interval, 0, 0, 0);
        rec = kf_last_frame()->other[0];
        expect(r == ST(VIBEOS_STATUS_USER_APC) && kf_peek(rec, &v, 8) == 0 && v == routine &&
                   kf_peek(rec + 8, &v, 8) == 0 && v == 0x77u && kf_peek(rec + 24, &v, 8) == 0 &&
                   v > 0x01000000u && v < 0x02000000u,
               "it runs in the setter's alertable wait, with its context and the time it was due");
        kf_next_sp(top);
        expect(nt(VIBEOS_NT_NR_NtDelayExecution, 1, interval, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS),
               "and once");
        kf_next_sp(stack_args(rest, 3));
        (void)nt(VIBEOS_NT_NR_NtSetTimer, h, due, routine, 0x77, 0);
        kf_cpu(5u, 0);
        expect(wait1(h, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
                   nt(VIBEOS_NT_NR_NtCancelTimer, h, 0, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
                   (kf_next_sp(top), nt(VIBEOS_NT_NR_NtDelayExecution, 1, interval, 0, 0, 0)) ==
                       ST(VIBEOS_STATUS_SUCCESS),
               "a cancel takes back the call that had not been made");
    }
    ks_id(me)->nt_alerted = 1;
    kf_next_sp(top);
    expect(nt(VIBEOS_NT_NR_NtDelayExecution, 1, interval, 0, 0, 0) == ST(VIBEOS_STATUS_ALERTED) &&
               ks_id(me)->nt_alerted == 0u,
           "an alerted thread's alertable wait ends ALERTED, and takes the alert");
    {
        uint64_t rest[1] = { 0 };
        uint32_t i;

        for (i = 0; i < 16u; i++) {
            kf_next_sp(stack_args(rest, 1));
            (void)nt(VIBEOS_NT_NR_NtQueueApcThread, VIBEOS_NT_CURRENT_THREAD, routine, i, 0, 0);
        }
        kf_next_sp(stack_args(rest, 1));
        expect(nt(VIBEOS_NT_NR_NtQueueApcThread, VIBEOS_NT_CURRENT_THREAD, routine, 99, 0, 0) ==
                   ST(VIBEOS_STATUS_NO_MEMORY),
               "a thread holds sixteen APCs and no more");
        kf_next_sp(top);
        expect(nt(VIBEOS_NT_NR_NtTestAlert, 0, 0, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
                   kf_last_frame()->rcx == 1u && kf_peek(kf_last_frame()->other[0] + 8, &v, 8) == 0 && v == 0u,
               "NtTestAlert delivers the oldest");
    }
    {
        /* APCs left for a thread that ended (v8 review, M-134): they held
         * their entries for good, and a process's share filled up with
         * them. Three rounds of sixteen, the thread's tenancy moved on after
         * each, and every one is queued. */
        uint64_t rest[1] = { 0 };
        uint32_t i, ok = 0, round;

        for (round = 0; round < 3u; round++) {
            kf_retire(me);
            for (i = 0; i < 16u; i++) {
                kf_next_sp(stack_args(rest, 1));
                ok += nt(VIBEOS_NT_NR_NtQueueApcThread, VIBEOS_NT_CURRENT_THREAD, routine, i, 0, 0) ==
                      ST(VIBEOS_STATUS_SUCCESS);
            }
        }
        expect(ok == 48u, "an ended thread's APCs give their entries back");
        kf_retire(me);
    }
    {
        uint64_t rest[1] = { 0 };

        kf_next_sp(stack_args(rest, 1));
        expect(nt(VIBEOS_NT_NR_NtQueueApcThread, VIBEOS_NT_CURRENT_THREAD, 0x10, 0, 0, 0) ==
                   ST(VIBEOS_STATUS_INVALID_PARAMETER),
               "a routine that is nobody's memory is refused");
        kf_next_sp(stack_args(rest, 1));
        expect(nt(VIBEOS_NT_NR_NtQueueApcThread, VIBEOS_NT_CURRENT_THREAD, 0, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
                   !nt_apc_pending(ks_current()), "no routine: taken, and nothing to run");
    }
}

/* W5 step 5: NtRaiseException, first chance - the record and context on the
 * stack and the thread into ntdll's entry with rcx 2 - and second chance, the
 * process's end with the exception's code. */
static void t_raise_exception(void) {
    uint64_t rec = kf_ualloc(0x98), ctx = kf_ualloc(0x4D0), stack = kf_ualloc(16384);
    uint64_t top = (stack + 16384u) & ~0xFull, entry = kf_ualloc(16), v = 0;
    const struct ks_regs *f;
    int me = fresh(60);
    kf_outcome_t how = KF_RETURNED;

    ks_image(me)->entry = entry;
    memset(kf_uptr(rec), 0, 0x98);
    memset(kf_uptr(ctx), 0, 0x4D0);
    *(uint32_t *)kf_uptr(rec) = 0xE0000042u;
    *(uint64_t *)((uint8_t *)kf_uptr(ctx) + 0x98) = top;   /* the context's Rsp */
    kf_next_sp(top);
    expect(nt(VIBEOS_NT_NR_NtRaiseException, rec, ctx, 1, 0, 0) == ST(VIBEOS_STATUS_SUCCESS), "a first chance");
    f = kf_last_frame();
    expect(f->ip == entry && f->rcx == 2u && f->arg2 < top && f->other[0] < f->arg2 && (f->sp & 0xFu) == 8u,
           "into ntdll's entry with rcx 2, the context in rdx and the record below it in r8");
    expect(kf_peek(f->other[0], &v, 4) == 0 && (uint32_t)v == 0xE0000042u &&
               kf_peek(f->arg2 + 0x98, &v, 8) == 0 && v == top,
           "the record and context are the ones raised");
    *(uint32_t *)((uint8_t *)kf_uptr(rec) + 0x18) = 16;
    kf_next_sp(top);
    expect(nt(VIBEOS_NT_NR_NtRaiseException, rec, ctx, 1, 0, 0) == ST(VIBEOS_STATUS_INVALID_PARAMETER),
           "more than fifteen parameters is no record");
    *(uint32_t *)((uint8_t *)kf_uptr(rec) + 0x18) = 0;
    kf_next_sp(top);
    (void)nt(VIBEOS_NT_NR_NtRaiseException, rec, ctx, 0, 0, &how);
    expect(how == KF_EXITED && kf_exit_was_group() && kf_exit_code() == 0xE0000042u,
           "a second chance ends the process with the exception's code");
}

static uint32_t g_section_want = 0x000F001Fu;

static long create_section(uint64_t *h, uint32_t attributes, uint64_t file) {
    uint64_t out = kf_ualloc(8);
    uint64_t rest[3] = { 0x02u /* PAGE_READONLY */, attributes, file };
    long r;

    kf_next_sp(stack_args(rest, 3));
    r = nt(VIBEOS_NT_NR_NtCreateSection, out, g_section_want, 0, 0, 0);
    *h = *(uint64_t *)kf_uptr(out);
    return r;
}

#ifdef VIBEOS_PE_FIXTURE_DIR
/* Only the fixture's part of t_sections maps a view: without mingw-w64 there is
 * no image to map, and the helper would be defined for nothing. */
static uint32_t g_view_protect = 0x02u;
static uint64_t g_view_at, g_view_zero;   /* the address asked for, and ZeroBits */

static long map_view(uint64_t sec, uint64_t process, uint64_t *base, uint64_t *size) {
    uint64_t b = kf_ualloc(8), s = kf_ualloc(8);
    uint64_t rest[6] = { 0, 0, s, 1, 0, g_view_protect };

    *(uint64_t *)kf_uptr(b) = g_view_at;
    kf_next_sp(stack_args(rest, 6));
    {
        long r = nt(VIBEOS_NT_NR_NtMapViewOfSection, sec, process, b, g_view_zero, 0);
        *base = *(uint64_t *)kf_uptr(b);
        *size = *(uint64_t *)kf_uptr(s);
        return r;
    }
}
#endif

/* C:\Windows is /usr/lib/windows (E4-023), whatever the case it is asked in,
 * and only that component: C:\WindowsApps is a directory of its own name. */
static void t_windows_dir(void) {
    uint64_t fh;

    fresh(47);
    kf_fs_add("/usr", 0, 0, 1);
    kf_fs_add("/usr/lib", 0, 0, 1);
    kf_fs_add("/usr/lib/windows", 0, 0, 1);
    kf_fs_add("/usr/lib/windows/system32", 0, 0, 1);
    kf_fs_add("/usr/lib/windows/system32/kernel32.dll", "dll", 3, 0);
    kf_fs_add("/WindowsApps", 0, 0, 1);
    kf_fs_add("/WindowsApps/app.txt", "app", 3, 0);
    expect(open_file(&fh, 0x00120089u, "\\??\\C:\\Windows\\System32\\kernel32.dll") ==
               ST(VIBEOS_STATUS_SUCCESS) &&
               nt(VIBEOS_NT_NR_NtClose, fh, 0, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS),
           "C:\\Windows\\System32 is /usr/lib/windows/system32");
    expect(open_file(&fh, 0x00120089u, "\\??\\C:\\WINDOWS\\system32\\KERNEL32.DLL") ==
               ST(VIBEOS_STATUS_SUCCESS) &&
               nt(VIBEOS_NT_NR_NtClose, fh, 0, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS),
           "in any case");
    expect(open_file(&fh, 0x00120089u, "\\??\\C:\\WindowsApps\\app.txt") ==
               ST(VIBEOS_STATUS_SUCCESS) &&
               nt(VIBEOS_NT_NR_NtClose, fh, 0, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS),
           "C:\\WindowsApps is not C:\\Windows");
    expect(open_file(&fh, 0x00120089u, "\\??\\C:\\usr\\lib\\windows\\system32\\kernel32.dll") ==
               ST(VIBEOS_STATUS_SUCCESS) &&
               nt(VIBEOS_NT_NR_NtClose, fh, 0, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS),
           "and the directory keeps its own name too");
}

static long vfree(uint64_t *base, uint64_t *size, uint32_t type);
static long sec_unmap(uint64_t base);

static long vprotect(uint64_t base, uint64_t size, uint32_t protect, uint32_t *old);

static void t_sections(void) {
    uint64_t fh, sh, eh;

    fresh(42);
    kf_fs_add("/win", 0, 0, 1);
    kf_fs_add("/win/text.txt", "not an image", 12, 0);
    expect(open_file(&fh, 0x00120089u, "\\??\\C:\\win\\nothing.dll") ==
               ST(VIBEOS_STATUS_OBJECT_NAME_NOT_FOUND), "a file that is not there");
    expect(open_file(&fh, 0x00120089u, "\\??\\D:\\win\\text.txt") ==
               ST(VIBEOS_STATUS_OBJECT_PATH_NOT_FOUND), "a drive that is not there");
    expect(open_file(&fh, 0x00120089u, "C:\\win\\text.txt") ==
               ST(VIBEOS_STATUS_OBJECT_PATH_SYNTAX_BAD), "a DOS path is not an NT path");
    expect(open_file(&fh, 0x00120089u, "\\BaseNamedObjects\\text.txt") ==
               ST(VIBEOS_STATUS_OBJECT_PATH_SYNTAX_BAD),
           "an NT path outside \\??\\ names no file W2 can open");
    expect(open_file(&fh, VIBEOS_GENERIC_WRITE, "\\??\\C:\\win\\text.txt") == ST(VIBEOS_STATUS_SUCCESS) &&
               nt(VIBEOS_NT_NR_NtClose, fh, 0, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS),
           "a file opened to write (W4)");
    expect(open_file(&fh, 0x00120089u, "\\??\\C:\\win\\text.txt") == ST(VIBEOS_STATUS_SUCCESS) &&
           fh >= 16u, "a file opened to read, by its NT path");
    expect(create_section(&sh, 0x08000000u /* SEC_COMMIT */, fh) == ST(VIBEOS_STATUS_SUCCESS) &&
               nt(VIBEOS_NT_NR_NtClose, sh, 0, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS),
           "a data section of a file, read-only (W3; t_data_sections has the rest)");
    expect(create_section(&sh, 0x01000000u, fh) == ST(VIBEOS_STATUS_INVALID_IMAGE_NOT_MZ),
           "an image section of a file that is no image is refused at creation");
    kf_fs_add("/win/empty.txt", "", 0, 0);
    kf_fs_add("/win/nearly.exe", "MZ, and nothing else", 20, 0);
    expect(open_file(&eh, 0x00120089u, "\\??\\C:\\win\\empty.txt") == ST(VIBEOS_STATUS_SUCCESS) &&
               create_section(&sh, 0x01000000u, eh) == ST(VIBEOS_STATUS_INVALID_FILE_FOR_SECTION) &&
               open_file(&eh, 0x00120089u, "\\??\\C:\\win\\nearly.exe") == ST(VIBEOS_STATUS_SUCCESS) &&
               create_section(&sh, 0x01000000u, eh) == ST(VIBEOS_STATUS_INVALID_IMAGE_FORMAT),
           "nor one of an empty file, nor of one that only begins as an image");
    expect(create_section(&sh, 0x01000000u, 8) == ST(VIBEOS_STATUS_OBJECT_TYPE_MISMATCH),
           "the console is not a file to map");
#ifdef VIBEOS_PE_FIXTURE_DIR
    {
        uint64_t base = 0, size = 0;
        char path[512];
        FILE *f;
        static uint8_t img[1u << 17];
        size_t n;

        snprintf(path, sizeof(path), "%s/pe_fixture.exe", VIBEOS_PE_FIXTURE_DIR);
        f = fopen(path, "rb");
        n = f ? fread(img, 1, sizeof(img), f) : 0;
        if (f) {
            fclose(f);
        }
        expect(n > 0u, "the mingw fixture is there to map");
        kf_fs_add("/win/fx.dll", img, (uint32_t)n, 0);
        {
            long ro = open_file(&fh, 0x00120089u, "\\??\\C:\\win\\fx.dll");
            long rc = create_section(&sh, 0x01000000u, fh);
            if (ro != ST(VIBEOS_STATUS_SUCCESS) || rc != ST(VIBEOS_STATUS_SUCCESS)) {
                printf("nt_abi: open %lx section %lx (fixture %zu bytes)\n", ro, rc, n);
            }
            expect(ro == ST(VIBEOS_STATUS_SUCCESS) && rc == ST(VIBEOS_STATUS_SUCCESS),
                   "an image section over mingw's image");
        }
        {
            uint64_t reader = 0, b = 0, z = 0;

            g_section_want = 0x000F0005u;   /* SECTION_QUERY, SECTION_MAP_READ */
            g_view_protect = VIBEOS_NT_PAGE_READWRITE;
            expect(create_section(&reader, 0x01000000u, fh) == ST(VIBEOS_STATUS_SUCCESS) &&
                       map_view(reader, VIBEOS_NT_CURRENT_PROCESS, &b, &z) == ST(VIBEOS_STATUS_ACCESS_DENIED),
                   "an image through a handle that may only read, asked for writable");
            g_section_want = 0x000F001Fu;
            g_view_protect = 0x02u;
            (void)nt(VIBEOS_NT_NR_NtClose, reader, 0, 0, 0, 0);
        }
        expect(nt(VIBEOS_NT_NR_NtClose, fh, 0, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS),
               "the file's handle can go: the section holds the file");
        expect(map_view(sh, VIBEOS_NT_CURRENT_PROCESS, &base, &size) == ST(0x40000003u) &&
                   base >= 0x8003000000ull && size >= 0x6000u && (base & 0xFFFFu) == 0u,
               "mapped where it can be, said moved, at a 64 KiB boundary");
        {
            uint32_t old = 0;

            /* A writable page of an image is copied by a store, and says so
             * until there was one (hello.exe's image_check stores). */
            expect(vprotect(base, 0x1000u, VIBEOS_NT_PAGE_READWRITE, &old) == ST(VIBEOS_STATUS_SUCCESS) &&
                       old == VIBEOS_NT_PAGE_READONLY &&
                       vprotect(base, 0x1000u, VIBEOS_NT_PAGE_READWRITE, &old) == ST(VIBEOS_STATUS_SUCCESS) &&
                       old == VIBEOS_NT_PAGE_WRITECOPY,
                   "an image's page made writable is copy-on-write");
        }
        {
            const uint32_t regions = ks_ps(ks_current())->mm->vmas.count;
            uint64_t second = 0, x = base + 0x2000u, xs = 0;

            expect(vfree(&x, &xs, VIBEOS_NT_MEM_RELEASE) == ST(VIBEOS_STATUS_UNABLE_TO_DELETE_SECTION),
                   "an image's .bss is not private memory to release");
            expect(map_view(sh, VIBEOS_NT_CURRENT_PROCESS, &second, &size) == ST(0x40000003u) &&
                       second != base, "the image a second time, elsewhere");
            expect(sec_unmap(second + 0x2000u) == ST(VIBEOS_STATUS_SUCCESS) &&
                       ks_ps(ks_current())->mm->vmas.count == regions &&
                       sec_unmap(second) == ST(VIBEOS_STATUS_NOT_MAPPED_VIEW) &&
                       vibeos_vma_find(&ks_ps(ks_current())->mm->vmas, base + 0x2000u) != 0,
                   "an image is unmapped whole, over the hole between its sections, and no other");
        }
        expect(map_view(sh, 0xBAD0u, &base, &size) == ST(VIBEOS_STATUS_INVALID_HANDLE),
               "into a process no handle names");
        {
            uint64_t cid = kf_ualloc(16), ho = kf_ualloc(8), b = 0, z = 0;
            const int other = kf_spawn(63, 63);
            const uint32_t mine = ks_ps(ks_current())->mm->vmas.count;
            const vibeos_vma_t *in;

            ((uint64_t *)kf_uptr(cid))[0] = 63u;
            ((uint64_t *)kf_uptr(cid))[1] = 0u;
            expect(nt(VIBEOS_NT_NR_NtOpenProcess, ho, 0x0008u, 0, cid, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
                       map_view(sh, *(uint64_t *)kf_uptr(ho), &b, &z) == ST(0x40000003u) && b != 0u &&
                       (in = vibeos_vma_find(&ks_ps(other)->mm->vmas, b)) != 0 && in->alloc_base == b &&
                       ks_ps(ks_current())->mm->vmas.count == mine,
                   "an image into another process is mapped there, and not here");
        }
        {
            uint64_t b = 0, z = 0, at;

            /* An image where the caller says, and under a ceiling (WO-077). */
            g_view_zero = 0x00FFFFFFu;
            expect(map_view(sh, VIBEOS_NT_CURRENT_PROCESS, &b, &z) == ST(0x40000003u) && b >= 0x00400000u &&
                       b + z <= 0x00C00000u,
                   "ZeroBits bound an image as they bound a view");
            g_view_zero = 0;
            at = b;
            (void)sec_unmap(b);
            g_view_at = at;
            expect(map_view(sh, VIBEOS_NT_CURRENT_PROCESS, &b, &z) == ST(0x40000003u) && b == at,
                   "an image goes where the caller names");
            expect(map_view(sh, VIBEOS_NT_CURRENT_PROCESS, &b, &z) == ST(VIBEOS_STATUS_CONFLICTING_ADDRESSES),
                   "unless something is there");
            g_view_at = at + 0x1000u;
            expect(map_view(sh, VIBEOS_NT_CURRENT_PROCESS, &b, &z) == ST(VIBEOS_STATUS_MAPPED_ALIGNMENT),
                   "or it is no place an allocation begins");
            g_view_at = 0x10000u;
            expect(map_view(sh, VIBEOS_NT_CURRENT_PROCESS, &b, &z) == ST(VIBEOS_STATUS_INVALID_PARAMETER),
                   "or no program's memory");
            g_view_at = 0;
            (void)sec_unmap(at);
        }
        expect(nt(VIBEOS_NT_NR_NtClose, sh, 0, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS),
               "and the section closes");

        /* Another file at the name between the section and the map (M-106):
         * the kernel reads images by path, and must not read that one. The old
         * file goes, something else takes its slot, and a new file is put at
         * the name - a different node behind the same path. */
        {
            uint64_t fh2 = 0, sh2 = 0, fh3 = 0, sh3 = 0;

            expect(open_file(&fh2, 0x00120089u, "\\??\\C:\\win\\fx.dll") == ST(VIBEOS_STATUS_SUCCESS) &&
                       create_section(&sh2, 0x01000000u, fh2) == ST(VIBEOS_STATUS_SUCCESS) &&
                       open_file(&fh3, 0x00120089u, "\\??\\C:\\win\\fx.dll") == ST(VIBEOS_STATUS_SUCCESS),
                   "a section of the image, and a second handle to it");
            expect(lsys(87 /* unlink */, lstr("/win/fx.dll"), 0, 0) == 0, "the image is unlinked");
            kf_fs_add("/win/filler", "x", 1, 0);
            kf_fs_add("/win/fx.dll", img, (uint32_t)n, 0);
            expect(map_view(sh2, VIBEOS_NT_CURRENT_PROCESS, &base, &size) ==
                       ST(VIBEOS_STATUS_FILE_RENAMED),
                   "a section whose name now names another file is not mapped from it");
            expect(create_section(&sh3, 0x01000000u, fh3) == ST(VIBEOS_STATUS_FILE_RENAMED),
                   "nor is a section made of it through a handle to the old one");
        }
    }
#endif
}

static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static uint64_t rd64(const uint8_t *p) {
    uint64_t v = 0;
    int i;
    for (i = 7; i >= 0; i--) {
        v = (v << 8) | p[i];
    }
    return v;
}

/* The UNICODE_STRING at block offset `field`, compared with `ascii`. */
static int ustr_is(uint8_t *const *pages, uint64_t base, uint32_t field, const char *ascii) {
    uint8_t *blk = pages[field / 4096u] + field % 4096u;
    uint16_t len = rd16(blk + VIBEOS_USTR_LENGTH);
    uint64_t at = rd64(blk + VIBEOS_USTR_BUFFER) - base;
    uint32_t i;

    if (len != 2u * strlen(ascii) || rd16(blk + VIBEOS_USTR_MAXIMUM) != len + 2u) {
        return 0;
    }
    for (i = 0; i < len / 2u; i++) {
        uint32_t o = (uint32_t)at + 2u * i;
        if (rd16(pages[o / 4096u] + o % 4096u) != (uint8_t)ascii[i]) {
            return 0;
        }
    }
    return 1;
}

static void t_blocks(void) {
    static uint8_t mem[VIBEOS_NT_BLOCK_PAGES][4096];
    uint8_t *pages[VIBEOS_NT_BLOCK_PAGES];
    const char *argv[] = { "C:\\a b.exe", "x", 0 };
    /* Larger than the room the parameters' two pages leave, by less than a
     * page: a bound that is off by a page must not accept it. */
    static char longarg[4001];
    const char *big[] = { longarg, 0 };
    const uint64_t base = 0x8003FF0000ull;
    vibeos_nt_start_t s;
    uint8_t *teb, *peb, *rupp;
    uint32_t i;

    for (i = 0; i < VIBEOS_NT_BLOCK_PAGES; i++) {
        pages[i] = mem[i];
    }
    memset(mem, 0, sizeof(mem));
    memset(&s, 0, sizeof(s));
    s.image_base = 0x8000000000ull;
    s.stack_base = 0x8000400000ull;
    s.stack_limit = 0x80003FC000ull;
    s.stack_low = 0x8000201000ull;
    s.pid = 7;
    s.tid = 8;
    s.processors = 4;
    s.std_handle[0] = 4;
    s.std_handle[1] = 8;
    s.std_handle[2] = 12;
    s.image_path = "/win/hello.exe";
    s.argv = argv;
    expect(vibeos_nt_build_blocks(pages, 5u, base, &s) == 0, "the blocks are built");
    teb = mem[VIBEOS_NT_BLOCK_TEB / 4096u];
    peb = mem[VIBEOS_NT_BLOCK_PEB / 4096u];
    rupp = mem[VIBEOS_NT_BLOCK_PARAMS / 4096u];
    expect(rd64(teb + VIBEOS_TEB_SELF) == base + VIBEOS_NT_BLOCK_TEB &&
           rd64(teb + VIBEOS_TEB_PEB) == base + VIBEOS_NT_BLOCK_PEB &&
           rd64(teb + VIBEOS_TEB_STACK_BASE) == s.stack_base &&
           rd64(teb + VIBEOS_TEB_STACK_LIMIT) == s.stack_limit &&
           rd64(teb + VIBEOS_TEB_DEALLOCATION_STACK) == s.stack_low &&
           rd64(teb + VIBEOS_TEB_CLIENT_PROCESS) == 7u && rd64(teb + VIBEOS_TEB_CLIENT_THREAD) == 8u,
           "the TEB: itself, the PEB, the stack, who it is");
    expect(rd64(peb + VIBEOS_PEB_IMAGE_BASE) == s.image_base &&
           rd64(peb + VIBEOS_PEB_PROCESS_PARAMS) == base + VIBEOS_NT_BLOCK_PARAMS &&
           rd16(peb + VIBEOS_PEB_OS_BUILD) == 19045u &&
           rd16(peb + VIBEOS_PEB_SESSION_ID) == 1u && rd16(peb + VIBEOS_PEB_SESSION_ID + 2u) == 0u,
           "the PEB: the program, the parameters, Windows 10, session 1");
    expect(rd64(rupp + VIBEOS_RUPP_STD_INPUT) == 4u && rd64(rupp + VIBEOS_RUPP_STD_OUTPUT) == 8u &&
           rd64(rupp + VIBEOS_RUPP_STD_ERROR) == 12u, "the standard handles");
    expect(ustr_is(pages, base, VIBEOS_NT_BLOCK_PARAMS + VIBEOS_RUPP_IMAGE_PATH, "C:\\win\\hello.exe"),
           "the image path, as Windows spells it");
    expect(ustr_is(pages, base, VIBEOS_NT_BLOCK_PARAMS + VIBEOS_RUPP_COMMAND_LINE,
                   "\"C:\\a b.exe\" x"),
           "the command line: arguments joined, the one with a space quoted");
    s.image_path = "/usr/lib/windows/system32/cmd.exe";
    expect(vibeos_nt_build_blocks(pages, 5u, base, &s) == 0 &&
               ustr_is(pages, base, VIBEOS_NT_BLOCK_PARAMS + VIBEOS_RUPP_IMAGE_PATH,
                       "C:\\Windows\\system32\\cmd.exe"),
           "the system's directory has its Windows name");
    s.image_path = "/usr/lib/windowsapps/x.exe";
    expect(vibeos_nt_build_blocks(pages, 5u, base, &s) == 0 &&
               ustr_is(pages, base, VIBEOS_NT_BLOCK_PARAMS + VIBEOS_RUPP_IMAGE_PATH,
                       "C:\\usr\\lib\\windowsapps\\x.exe"),
           "and a directory whose name only begins like it keeps its own");
    memset(longarg, 'a', sizeof(longarg) - 1u);
    s.argv = big;
    expect(vibeos_nt_build_blocks(pages, 5u, base, &s) != 0,
           "arguments larger than the parameters' pages are refused");
    /* The room asked for is enough for them, and there is a most. */
    memset(mem, 0, sizeof(mem));
    i = vibeos_nt_block_pages(&s);
    expect(i > 5u && i <= VIBEOS_NT_BLOCK_PAGES && vibeos_nt_build_blocks(pages, i, base, &s) == 0,
           "and fit in as many pages as they are said to take");
    {
        static char huge[70000];
        const char *more[] = { huge, huge, huge, 0 };

        memset(huge, 'a', sizeof(huge) - 1u);
        s.argv = more;
        expect(vibeos_nt_block_pages(&s) == 0u, "more than there can be: none");
    }
    /* What a Windows program says of its child (WO-122). */
    {
        const char *env[] = { "=VibeOS:f=00000007", "=VibeOS:c=\"x\"  y\\\"", "=VibeOS:p=C:\\tmp\\",
                              "=VibeOS:t=T\xC3\xA9", "=VibeOS:w=0000000100000002",
                              "=C:=C:\\", "A=b", 0 };
        const char *none[] = { "=VibeOS:f=00000007", 0 };
        const uint32_t at = VIBEOS_NT_BLOCK_PARAMS;
        const uint16_t *w;
        uint64_t e;

        s.argv = argv;
        s.envp = env;
        memset(mem, 0, sizeof(mem));
        expect(vibeos_nt_build_blocks(pages, vibeos_nt_block_pages(&s), base, &s) == 0 &&
                   ustr_is(pages, base, at + VIBEOS_RUPP_COMMAND_LINE, "\"x\"  y\\\"") &&
                   ustr_is(pages, base, at + VIBEOS_RUPP_CURDIR_PATH, "C:\\tmp\\"),
               "the command line and the directory as its creator wrote them");
        expect(rd16(rupp + VIBEOS_RUPP_WINDOW_TITLE) == 4u && rd16(rupp + VIBEOS_RUPP_DESKTOP_INFO) == 0u &&
                   rd64(rupp + VIBEOS_RUPP_WINDOW) == 0x200000001ull && rd64(rupp + VIBEOS_RUPP_WINDOW + 8u) == 0u,
               "a title of two characters, no desktop, and where the window goes");
        e = rd64(rupp + VIBEOS_RUPP_ENVIRONMENT);
        w = (const uint16_t *)(const void *)((const uint8_t *)mem + (e - base));
        expect(e > base && w[0] == '=' && w[1] == 'C' && w[7] == 0u && w[8] == 'A' && w[10] == 'b' && w[11] == 0u &&
                   w[12] == 0u && rd64(rupp + VIBEOS_RUPP_ENVIRONMENT_SIZE) == 26u,
               "the environment, without what is the kernel's own");
        s.pid = 9;
        memset(mem, 0, sizeof(mem));
        expect(vibeos_nt_build_blocks(pages, vibeos_nt_block_pages(&s), base, &s) == 0 &&
                   ustr_is(pages, base, at + VIBEOS_RUPP_COMMAND_LINE, "\"C:\\a b.exe\" x") &&
                   rd64(rupp + VIBEOS_RUPP_ENVIRONMENT) == 0u && rd16(rupp + VIBEOS_RUPP_WINDOW_TITLE) == 0u,
               "said of another process, it is nothing to this one");
        {
            const char *linux_env[] = { "PATH=/usr/bin", "XDG_RUNTIME_DIR=/r", "HOME=/", "WAYLAND_DISPLAY=w", "WAYLAND_DISPLAYS=x", 0 };
            static const char want[] = "XDG_RUNTIME_DIR=/r\0WAYLAND_DISPLAY=w\0";   /* and the empty one */

            s.envp = linux_env;
            memset(mem, 0, sizeof(mem));
            expect(vibeos_nt_build_blocks(pages, vibeos_nt_block_pages(&s), base, &s) == 0 &&
                       rd64(rupp + VIBEOS_RUPP_ENVIRONMENT) > base && rd64(rupp + VIBEOS_RUPP_ENVIRONMENT_SIZE) == 2u * sizeof(want),
                   "started by a Linux program it is told where the desktop is");
            w = (const uint16_t *)(const void *)((const uint8_t *)mem + (rd64(rupp + VIBEOS_RUPP_ENVIRONMENT) - base));
            for (i = 0; i < sizeof(want) && w[i] == (uint8_t)want[i]; i++) {
            }
            expect(i == sizeof(want), "and nothing else of that one's environment");
            s.envp = env;
        }
        s.pid = 7;
        {
            static char wide[9000];
            const char *much[] = { "=VibeOS:f=00000007", wide, 0 };

            memset(wide, 'e', sizeof(wide) - 1u);
            wide[1] = '=';
            s.envp = much;
            memset(mem, 0, sizeof(mem));
            expect(vibeos_nt_block_pages(&s) >= 8u &&
                       vibeos_nt_build_blocks(pages, vibeos_nt_block_pages(&s), base, &s) == 0,
                   "room is asked for an environment of more than a page or two");
        }
        s.envp = none;
        memset(mem, 0xFF, sizeof(mem));
        expect(vibeos_nt_build_blocks(pages, vibeos_nt_block_pages(&s), base, &s) == 0 &&
                   *(const uint32_t *)(const void *)((const uint8_t *)mem + (rd64(rupp + VIBEOS_RUPP_ENVIRONMENT) -
                                                                              base)) == 0u,
               "an environment given empty is there, and empty");
    }
}

/* The rules a C runtime splits a command line by. */
static void t_spawn_split(void) {
    static const struct {
        const char *line;
        const char *want[5];
    } t[] = { { "a b\tc", { "a", "b", "c" } },
              { "\"C:\\a b\\\" x", { "C:\\a b\\", "x" } },
              { "p \"a b\" \"\" c\\d", { "p", "a b", "", "c\\d" } },
              { "p a\\\\\"b c\" d", { "p", "a\\b c", "d" } },
              { "p a\\\"b c", { "p", "a\"b", "c" } },
              { "p \"a\"\"b\" c", { "p", "a\"b", "c" } },
              { "p a\\\\", { "p", "a\\\\" } } };
    uint32_t i, k, n, args[5];

    for (i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        uint8_t b[40];
        int same = 1;

        memset(b, 0, sizeof(b));
        memcpy(b, t[i].line, strlen(t[i].line));
        n = vibeos_nt_spawn_split(b, 0, args, 5u);
        for (k = 0; k < 5u && t[i].want[k]; k++) {
            same = same && k < n && strcmp((const char *)b + args[k], t[i].want[k]) == 0;
        }
        expect(same && k == n, t[i].line);
    }
}

/* ---- virtual memory (W3 step 2) ------------------------------------------------ */

static long valloc(uint64_t *base, uint64_t *size, uint64_t zero_bits, uint32_t type,
                   uint32_t prot) {
    uint64_t b = kf_ualloc(8), s = kf_ualloc(8);
    uint64_t rest[2] = { type, prot };
    long r;

    *(uint64_t *)kf_uptr(b) = *base;
    *(uint64_t *)kf_uptr(s) = *size;
    kf_next_sp(stack_args(rest, 2));
    r = nt(VIBEOS_NT_NR_NtAllocateVirtualMemory, VIBEOS_NT_CURRENT_PROCESS, b, zero_bits, s, 0);
    *base = *(uint64_t *)kf_uptr(b);
    *size = *(uint64_t *)kf_uptr(s);
    return r;
}

static long vfree(uint64_t *base, uint64_t *size, uint32_t type) {
    uint64_t b = kf_ualloc(8), s = kf_ualloc(8);
    long r;

    *(uint64_t *)kf_uptr(b) = *base;
    *(uint64_t *)kf_uptr(s) = *size;
    r = nt(VIBEOS_NT_NR_NtFreeVirtualMemory, VIBEOS_NT_CURRENT_PROCESS, b, s, type, 0);
    *base = *(uint64_t *)kf_uptr(b);
    *size = *(uint64_t *)kf_uptr(s);
    return r;
}

static long vprotect(uint64_t base, uint64_t size, uint32_t prot, uint32_t *old) {
    uint64_t b = kf_ualloc(8), s = kf_ualloc(8), o = kf_ualloc(8);
    uint64_t rest[1] = { o };
    long r;

    *(uint64_t *)kf_uptr(b) = base;
    *(uint64_t *)kf_uptr(s) = size;
    *(uint32_t *)kf_uptr(o) = 0xEEEEu;
    kf_next_sp(stack_args(rest, 1));
    r = nt(VIBEOS_NT_NR_NtProtectVirtualMemory, VIBEOS_NT_CURRENT_PROCESS, b, s, prot, 0);
    *old = *(uint32_t *)kf_uptr(o);
    return r;
}

static long vquery(uint64_t va, uint32_t cls, uint64_t len, vibeos_nt_memory_basic_t *mbi) {
    uint64_t buf = kf_ualloc(64), got = kf_ualloc(8);
    uint64_t rest[2] = { len, got };
    long r;

    memset(kf_uptr(buf), 0xA5, 64);
    kf_next_sp(stack_args(rest, 2));
    r = nt(VIBEOS_NT_NR_NtQueryVirtualMemory, VIBEOS_NT_CURRENT_PROCESS, va, cls, buf, 0);
    memcpy(mbi, kf_uptr(buf), sizeof(*mbi));
    if (r == ST(VIBEOS_STATUS_SUCCESS) && *(uint64_t *)kf_uptr(got) != sizeof(*mbi)) {
        return -1;   /* the length written is the structure's */
    }
    return r;
}


/* NtRead/WriteVirtualMemory and NtWriteVirtualMemory(ProcessHandle, BaseAddress, Buffer, Size,
 * NumberOfBytes): `buf` is the caller's, `n` how many it says were moved. */
static long vm_rw(uint32_t nr, uint64_t h, uint64_t va, uint64_t buf, uint64_t size, uint64_t *n) {
    uint64_t got = kf_ualloc(8);
    uint64_t rest[1] = { got };
    long r;

    *(uint64_t *)kf_uptr(got) = 0xA5A5u;
    kf_next_sp(stack_args(rest, 1));
    r = nt(nr, h, va, buf, size, 0);
    *n = *(uint64_t *)kf_uptr(got);
    return r;
}

static long vm_advise(uint32_t cls, uint64_t count, uint64_t entries, uint64_t info, uint64_t len) {
    uint64_t rest[2] = { info, len };

    kf_next_sp(stack_args(rest, 2));
    return nt(VIBEOS_NT_NR_NtSetInformationVirtualMemory, VIBEOS_NT_CURRENT_PROCESS, cls, count, entries, 0);
}

/* NtSetInformationVirtualMemory: advice, and which argument is wrong. */
static void t_prefetch(void) {
    uint64_t e, f;

    fresh(59);
    e = kf_ualloc(32);
    f = kf_ualloc(4);
    ((uint64_t *)kf_uptr(e))[0] = 0u;
    ((uint64_t *)kf_uptr(e))[1] = 0x1000u;
    ((uint64_t *)kf_uptr(e))[2] = e;
    ((uint64_t *)kf_uptr(e))[3] = 0u;
    *(uint32_t *)kf_uptr(f) = 0u;
    expect(vm_advise(9u, 1, e, f, 4) == ST(VIBEOS_STATUS_INVALID_PARAMETER_2) &&
               vm_advise(0, 1, e, 0, 4) == ST(VIBEOS_STATUS_INVALID_PARAMETER_5) &&
               vm_advise(0, 1, e, f, 8) == ST(VIBEOS_STATUS_INVALID_PARAMETER_6) &&
               vm_advise(0, 0, e, f, 4) == ST(VIBEOS_STATUS_INVALID_PARAMETER_3) &&
               vm_advise(0, 1, 0, f, 4) == ST(VIBEOS_STATUS_ACCESS_VIOLATION),
           "NtSetInformationVirtualMemory names the argument that is wrong");
    expect(vm_advise(0, 1, e, f, 4) == ST(VIBEOS_STATUS_SUCCESS) &&
               vm_advise(0, 2, e, f, 4) == ST(VIBEOS_STATUS_INVALID_PARAMETER_4),
           "a range nobody mapped is fine to advise on, an empty one is not");
}

/* Another process's memory (docs/abi/windows.md W7 step 1): allocated,
 * written, read, protected and asked about through a process handle, each
 * with the right Windows asks for, and the other process sees what was
 * written in its own address space. */
static void t_remote_memory(void) {
    const uint32_t ops = 0x0008u | 0x0010u | 0x0020u | 0x0400u;   /* VM_OPERATION, _READ, _WRITE, QUERY */
    uint64_t cid = kf_ualloc(16), out = kf_ualloc(8), b = kf_ualloc(8), s = kf_ualloc(8);
    uint64_t buf = kf_ualloc(0x1800), h, ro, base, n = 0, rest[3];
    uint8_t *p = (uint8_t *)kf_uptr(buf), y = 0;
    vibeos_nt_memory_basic_t mbi;
    uint32_t i;
    int me = fresh(60), other = kf_spawn(61, 61);

    ((uint64_t *)kf_uptr(cid))[0] = 61u;
    ((uint64_t *)kf_uptr(cid))[1] = 0u;
    expect(nt(VIBEOS_NT_NR_NtOpenProcess, out, ops, 0, cid, 0) == ST(VIBEOS_STATUS_SUCCESS),
           "a handle to another process with the memory rights");
    h = *(uint64_t *)kf_uptr(out);
    expect(nt(VIBEOS_NT_NR_NtOpenProcess, out, 0x0010u, 0, cid, 0) == ST(VIBEOS_STATUS_SUCCESS),
           "and one that may only read");
    ro = *(uint64_t *)kf_uptr(out);

    *(uint64_t *)kf_uptr(b) = 0;
    *(uint64_t *)kf_uptr(s) = 0x3000;
    rest[0] = VIBEOS_NT_MEM_RESERVE | VIBEOS_NT_MEM_COMMIT;
    rest[1] = VIBEOS_NT_PAGE_READWRITE;
    kf_next_sp(stack_args(rest, 2));
    expect(nt(VIBEOS_NT_NR_NtAllocateVirtualMemory, h, b, 0, s, 0) == ST(VIBEOS_STATUS_SUCCESS),
           "NtAllocateVirtualMemory in the other process");
    base = *(uint64_t *)kf_uptr(b);
    expect(vibeos_vma_find(&ks_ps(other)->mm->vmas, base) != 0 &&
               vibeos_vma_find(&ks_ps(me)->mm->vmas, base) == 0,
           "the allocation is the other's, not the caller's");

    for (i = 0; i < 0x1800u; i++) {
        p[i] = (uint8_t)(i * 7u + 1u);
    }
    expect(vm_rw(VIBEOS_NT_NR_NtWriteVirtualMemory, h, base + 0x800u, buf, 0x1800u, &n) ==
               ST(VIBEOS_STATUS_SUCCESS) && n == 0x1800u,
           "NtWriteVirtualMemory across a page boundary, into pages nobody had touched");
    kf_set_current(other);
    expect(kf_peek(base + 0x800u + 0x1234u, &y, 1) == 0 && y == (uint8_t)(0x1234u * 7u + 1u),
           "the other process reads what was written, in its own address space");
    y = 0xEE;
    expect(kf_poke(base + 0x10u, &y, 1) == 0, "and stores a byte of its own");
    kf_set_current(me);
    /* A region its inserter mapped - exec's first stack pages - is PRESENT, not
     * DEMAND, and is committed all the same: refusing it refused a process's
     * own main stack (WO-099). The page is touched already, so making it
     * PRESENT is what exec leaves. */
    expect(vibeos_vma_change(&ks_ps(other)->mm->vmas, base, 0x1000u, VIBEOS_VMA_CHANGE_STATE, 0, 0,
                             VIBEOS_VMA_PRESENT) == 0 &&
               vm_rw(VIBEOS_NT_NR_NtWriteVirtualMemory, h, base + 0x40u, buf, 16u, &n) ==
                   ST(VIBEOS_STATUS_SUCCESS) && n == 16u,
           "NtWriteVirtualMemory into a PRESENT region, as a main stack is");
    memset(p, 0, 0x1800u);
    expect(vm_rw(VIBEOS_NT_NR_NtReadVirtualMemory, ro, base, buf, 0x1800u, &n) ==
               ST(VIBEOS_STATUS_SUCCESS) && n == 0x1800u && p[0x10] == 0xEE &&
               p[0x800 + 3] == (uint8_t)(3u * 7u + 1u),
           "NtReadVirtualMemory with a handle that may only read");
    expect(vm_rw(VIBEOS_NT_NR_NtWriteVirtualMemory, ro, base, buf, 16u, &n) ==
               ST(VIBEOS_STATUS_ACCESS_DENIED),
           "and NtWriteVirtualMemory through it is ACCESS_DENIED");

    {
        uint64_t old = kf_ualloc(4), q = kf_ualloc(8), qs = kf_ualloc(8);

        *(uint64_t *)kf_uptr(q) = base + 0x2000u;
        *(uint64_t *)kf_uptr(qs) = 0x1000u;
        rest[0] = old;
        kf_next_sp(stack_args(rest, 1));
        expect(nt(VIBEOS_NT_NR_NtProtectVirtualMemory, h, q, qs, VIBEOS_NT_PAGE_READONLY, 0) ==
                   ST(VIBEOS_STATUS_SUCCESS) && *(uint32_t *)kf_uptr(old) == VIBEOS_NT_PAGE_READWRITE,
               "NtProtectVirtualMemory in the other process");
    }
    expect(vm_rw(VIBEOS_NT_NR_NtWriteVirtualMemory, h, base + 0x1F00u, buf, 0x200u, &n) ==
               ST(VIBEOS_STATUS_PARTIAL_COPY) && n == 0x100u,
           "a write into its read-only page is a partial copy, the bytes before it counted");
    expect(vm_rw(VIBEOS_NT_NR_NtReadVirtualMemory, h, base + 0x2F00u, buf, 0x200u, &n) ==
               ST(VIBEOS_STATUS_PARTIAL_COPY) && n == 0x100u,
           "a read past the allocation is a partial copy too");
    {
        uint64_t mb = kf_ualloc(64), got = kf_ualloc(8);
        uint64_t qr[2] = { sizeof(mbi), got };

        kf_next_sp(stack_args(qr, 2));
        expect(nt(VIBEOS_NT_NR_NtQueryVirtualMemory, h, base + 0x2000u, 0, mb, 0) ==
                   ST(VIBEOS_STATUS_SUCCESS),
               "NtQueryVirtualMemory in the other process");
        memcpy(&mbi, kf_uptr(mb), sizeof(mbi));
        expect(mbi.allocation_base == base && mbi.protect == VIBEOS_NT_PAGE_READONLY &&
                   mbi.state == VIBEOS_NT_MEM_COMMIT,
               "and it describes the other's allocation, as it was changed");
        kf_next_sp(stack_args(qr, 2));
        expect(nt(VIBEOS_NT_NR_NtQueryVirtualMemory, ro, base, 0, mb, 0) ==
                   ST(VIBEOS_STATUS_ACCESS_DENIED),
               "but not through a handle without PROCESS_QUERY_INFORMATION");
    }
    *(uint64_t *)kf_uptr(b) = base;
    *(uint64_t *)kf_uptr(s) = 0;
    expect(nt(VIBEOS_NT_NR_NtFreeVirtualMemory, h, b, s, VIBEOS_NT_MEM_RELEASE, 0) ==
               ST(VIBEOS_STATUS_SUCCESS) && vibeos_vma_find(&ks_ps(other)->mm->vmas, base) == 0,
           "NtFreeVirtualMemory releases it there");
    expect(g_kf_aspace_pins == 0, "and every address space held for a call was let go");
}

/* ---- the registry (W8 step 3) ------------------------------------------------------- */

void nt_reg_restart(void);   /* key.c: the registry as a reboot leaves it */

/* A UNICODE_STRING of `ascii` in the program's memory. */
static uint64_t ustr(const char *ascii) {
    uint32_t n = (uint32_t)strlen(ascii), i;
    uint64_t us = kf_ualloc(VIBEOS_USTR_SIZE), buf = kf_ualloc(2u * n + 2u);
    uint8_t *u = (uint8_t *)kf_uptr(us);
    uint16_t *w = (uint16_t *)kf_uptr(buf);

    for (i = 0; i < n; i++) {
        w[i] = (uint8_t)ascii[i];
    }
    *(uint16_t *)(u + VIBEOS_USTR_LENGTH) = (uint16_t)(2u * n);
    *(uint16_t *)(u + VIBEOS_USTR_MAXIMUM) = (uint16_t)(2u * n + 2u);
    *(uint64_t *)(u + VIBEOS_USTR_BUFFER) = buf;
    return us;
}

/* NtCreateKey: the handle, and the disposition. */
static long create_key(uint64_t *h, uint32_t access, uint64_t root, const char *path, uint32_t options,
                       uint32_t *disp) {
    uint64_t out = kf_ualloc(8), d = kf_ualloc(4), oa = oattr(path, VIBEOS_OBJ_CASE_INSENSITIVE);
    uint64_t rest[3] = { 0, options, d };
    long r;

    *(uint64_t *)kf_uptr(oa + VIBEOS_OA_ROOT_DIRECTORY) = root;
    *(uint32_t *)kf_uptr(d) = 0xEEEEu;
    kf_next_sp(stack_args(rest, 3));
    r = nt(VIBEOS_NT_NR_NtCreateKey, out, access, oa, 0, 0);
    *h = *(uint64_t *)kf_uptr(out);
    if (disp) {
        *disp = *(uint32_t *)kf_uptr(d);
    }
    return r;
}

static long open_key(uint64_t *h, uint32_t access, uint64_t root, const char *path) {
    uint64_t out = kf_ualloc(8), oa = oattr(path, VIBEOS_OBJ_CASE_INSENSITIVE);
    long r;

    *(uint64_t *)kf_uptr(oa + VIBEOS_OA_ROOT_DIRECTORY) = root;
    r = nt(VIBEOS_NT_NR_NtOpenKey, out, access, oa, 0, 0);
    *h = *(uint64_t *)kf_uptr(out);
    return r;
}

static long set_value(uint64_t h, const char *name, uint32_t type, const void *data, uint32_t len) {
    uint64_t d = kf_ualloc(len ? len : 1u);
    uint64_t rest[2] = { d, len };

    memcpy(kf_uptr(d), data, len);
    kf_next_sp(stack_args(rest, 2));
    return nt(VIBEOS_NT_NR_NtSetValueKey, h, ustr(name), 0, type, 0);
}

/* NtQueryValueKey of class `cls` into `buf` (`len` bytes): the status, with
 * ResultLength in *got. */
static long query_value(uint64_t h, const char *name, uint32_t cls, uint64_t buf, uint32_t len,
                        uint32_t *got) {
    uint64_t rl = kf_ualloc(4);
    uint64_t rest[2] = { len, rl };
    long r;

    *(uint32_t *)kf_uptr(rl) = 0xEEEEu;
    kf_next_sp(stack_args(rest, 2));
    r = nt(VIBEOS_NT_NR_NtQueryValueKey, h, ustr(name), cls, buf, 0);
    *got = *(uint32_t *)kf_uptr(rl);
    return r;
}

static long query_key(uint64_t h, uint32_t cls, uint64_t buf, uint32_t len, uint32_t *got) {
    uint64_t rl = kf_ualloc(4);
    uint64_t rest[1] = { rl };
    long r;

    kf_next_sp(stack_args(rest, 1));
    r = nt(VIBEOS_NT_NR_NtQueryKey, h, cls, buf, len, 0);
    *got = *(uint32_t *)kf_uptr(rl);
    return r;
}

static int wide_is(const uint8_t *b, uint32_t bytes, const char *s) {
    uint32_t i;

    if (bytes != 2u * strlen(s)) {
        return 0;
    }
    for (i = 0; s[i]; i++) {
        if (b[2u * i] != (uint8_t)s[i] || b[2u * i + 1u] != 0) {
            return 0;
        }
    }
    return 1;
}

/* Who may open a process (v8 review, H-040): any mask was granted to any
 * caller, and a handle writes the process's memory and runs a thread in it.
 * Now Linux's ptrace rule: an unprivileged caller opens only a process all of
 * whose ids are its own; the superuser opens any. */
static long open_pid(uint32_t pid, uint64_t *h) {
    uint64_t cid = kf_ualloc(16), out = kf_ualloc(8);
    long r;

    ((uint64_t *)kf_uptr(cid))[0] = pid;
    ((uint64_t *)kf_uptr(cid))[1] = 0u;
    r = nt(VIBEOS_NT_NR_NtOpenProcess, out, 0x001FFFFFu /* PROCESS_ALL_ACCESS */, 0, cid, 0);
    *h = *(uint64_t *)kf_uptr(out);
    return r;
}

static void t_open_process_cred(void) {
    uint64_t h = 0;
    int me = fresh(70), root = kf_spawn(71, 71), mine = kf_spawn(72, 72), setuid = kf_spawn(73, 73);
    vibeos_cred_t user;

    vibeos_cred_root(&user);
    user.uid = user.euid = user.suid = user.fsuid = 1000u;
    user.gid = user.egid = user.sgid = user.fsgid = 1000u;
    ks_ps(me)->cred = user;
    ks_ps(mine)->cred = user;
    ks_ps(setuid)->cred = user;
    ks_ps(setuid)->cred.suid = 0u;   /* a setuid program that kept root in its saved id */
    (void)root;   /* root's credentials: the fake's default */
    expect(open_pid(71, &h) == ST(VIBEOS_STATUS_ACCESS_DENIED),
           "an unprivileged process cannot open a root process");
    expect(open_pid(73, &h) == ST(VIBEOS_STATUS_ACCESS_DENIED),
           "nor one of its own uid that keeps root as its saved id");
    expect(open_pid(72, &h) == ST(VIBEOS_STATUS_SUCCESS),
           "it opens a process whose ids are all its own");
    {
        uint64_t buf = kf_ualloc(8), n = kf_ualloc(8);

        ks_ps(mine)->cred.euid = ks_ps(mine)->cred.suid = 0u;   /* it has exec'd a set-user-ID program */
        expect(vm_rw(VIBEOS_NT_NR_NtReadVirtualMemory, h, 0x10000u, buf, 8u, &n) == ST(VIBEOS_STATUS_ACCESS_DENIED),
               "a handle from before the process gained ids reads nothing after (M-262)");
        ks_ps(mine)->cred = user;
    }
    kf_set_current(root);
    expect(open_pid(72, &h) == ST(VIBEOS_STATUS_SUCCESS), "and the superuser opens anybody's");
}

/* #189: the handle names the process that was judged. Between the check and
 * the handle the target ends and its slot goes to another process; the handle
 * must not name the newcomer. */
/* #189 for NtOpenThread: chosen as this process's thread, then its slot goes
 * to another process before the handle exists. The handle names the thread
 * that was chosen, not the one that came after. */
static void t_open_thread_recycled(void) {
    uint64_t cid = kf_ualloc(16), out = kf_ualloc(8), tb = kf_ualloc(48);
    int me = fresh(78), th = kf_spawn(79, 79);

    ks_id(th)->tgid = ks_id(me)->tgid;   /* a second thread of this process */
    ((uint64_t *)kf_uptr(cid))[0] = 0;
    ((uint64_t *)kf_uptr(cid))[1] = 79u;
    g_recycle_slot = th;
    kf_on_sched_unlock(recycle_slot);
    expect(nt(VIBEOS_NT_NR_NtOpenThread, out, 0x001FFFFFu, 0, cid, 0) == ST(VIBEOS_STATUS_SUCCESS),
           "a thread of this process, opened");
    kf_on_sched_unlock(0);
    {
        long r;

        kf_next_sp(stack_args_(&g_zero5, 1));   /* ReturnLength, the fifth: from the stack */
        r = nt(VIBEOS_NT_NR_NtQueryInformationThread, *(uint64_t *)kf_uptr(out), 0, tb, 48, 0);

        expect(r == ST(VIBEOS_STATUS_SUCCESS) && *(uint64_t *)((uint8_t *)kf_uptr(tb) + 16) == 78u,
               "its slot recycled meanwhile: the handle still names this process, not the newcomer's");
    }
}

static void t_open_process_recycled(void) {
    uint64_t h = 0, buf = kf_ualloc(48);
    const vibeos_nt_process_basic_t *pbi = (const vibeos_nt_process_basic_t *)kf_uptr(buf);
    int me = fresh(74), mine = kf_spawn(75, 75);
    vibeos_cred_t user;
    long r;

    vibeos_cred_root(&user);
    user.uid = user.euid = user.suid = user.fsuid = 1000u;
    user.gid = user.egid = user.sgid = user.fsgid = 1000u;
    ks_ps(me)->cred = user;
    ks_ps(mine)->cred = user;
    g_recycle_slot = mine;
    kf_on_sched_unlock(recycle_slot);
    expect(open_pid(75, &h) == ST(VIBEOS_STATUS_SUCCESS), "a process of one's own, opened");
    kf_on_sched_unlock(0);
    kf_next_sp(stack_args_(&g_zero5, 1));
    r = nt(VIBEOS_NT_NR_NtQueryInformationProcess, h, 0, buf, 48, 0);
    expect(r == ST(VIBEOS_STATUS_SUCCESS) && pbi->unique_process_id == 75u,
           "its slot recycled meanwhile: the handle still names 75, not 99");
}

/* Who may change a key (v8 review, M-137): a handle that names a parent must
 * hold KEY_CREATE_SUB_KEY for a key to be made under it, and machine keys are
 * the superuser's to change - anybody else reads them. */
static void t_reg_rights(void) {
    uint64_t ro, k, max;
    uint32_t disp = 0, one = 1u;
    int me = fresh(66);

    nt_reg_restart();
    expect(open_key(&ro, 0x00020019u /* KEY_READ */, 0, "\\Registry\\Machine\\SOFTWARE") ==
               ST(VIBEOS_STATUS_SUCCESS),
           "a key opened to read");
    expect(create_key(&k, 0x20019u, ro, "MadeThroughRead", 0, &disp) == ST(VIBEOS_STATUS_SUCCESS) &&
               nt(VIBEOS_NT_NR_NtClose, k, 0, 0, 0, 0) == 0,
           "the superuser makes a subkey through any handle");
    ks_ps(me)->cred.uid = ks_ps(me)->cred.euid = 1000u;
    expect(open_key(&ro, 0x00020019u, 0, "\\Registry\\User\\.Default\\Software") == ST(VIBEOS_STATUS_SUCCESS) &&
               create_key(&k, 0x20019u, ro, "MadeThroughRead", 0, &disp) == ST(VIBEOS_STATUS_ACCESS_DENIED),
           "a user makes none through a handle without KEY_CREATE_SUB_KEY");
    expect(open_key(&k, 0x000F003Fu, 0, "\\Registry\\Machine\\SOFTWARE") == ST(VIBEOS_STATUS_ACCESS_DENIED),
           "an unprivileged caller cannot open a machine key to change it");
    expect(open_key(&max, VIBEOS_MAXIMUM_ALLOWED, 0, "\\Registry\\Machine\\SOFTWARE") ==
               ST(VIBEOS_STATUS_SUCCESS) &&
               set_value(max, "x", 4u, &one, 4u) == ST(VIBEOS_STATUS_ACCESS_DENIED),
           "MAXIMUM_ALLOWED gives it a handle that reads and does not write");
    /* Asked to read, so the handle's own refusal cannot stand in for the
     * creation's: the key must not exist afterwards. */
    expect(create_key(&k, 0x00020019u, 0, "\\Registry\\Machine\\SOFTWARE\\UserMade", 0, &disp) ==
               ST(VIBEOS_STATUS_ACCESS_DENIED) &&
               open_key(&k, 0x00020019u, 0, "\\Registry\\Machine\\SOFTWARE\\UserMade") ==
                   ST(VIBEOS_STATUS_OBJECT_NAME_NOT_FOUND),
           "nor make a machine key");
    expect(create_key(&k, 0x000F003Fu, 0, "\\Registry\\User\\.Default\\UserMade", 0, &disp) ==
               ST(VIBEOS_STATUS_SUCCESS) && disp == 1u,
           "and makes its own under the user's hive");

    /* A user's hive is his (M-285): not the next user's to read or fill. */
    {
        uint64_t big = kf_ualloc(65536), other, rest[2];
        char name[8] = "v000";
        uint32_t sets = 0;
        vibeos_fsmount_t *tmp = 0;
        const char *tail;
        long r = ST(VIBEOS_STATUS_SUCCESS);

        memset(kf_uptr(big), 0x5A, 65536);
        while (sets < 200u && r == ST(VIBEOS_STATUS_SUCCESS)) {
            name[1] = (char)('0' + sets / 100u);
            name[2] = (char)('0' + sets / 10u % 10u);
            name[3] = (char)('0' + sets % 10u);
            rest[0] = big;
            rest[1] = 60000u;
            kf_next_sp(stack_args(rest, 2));
            r = nt(VIBEOS_NT_NR_NtSetValueKey, k, ustr(name), 0, 3u, 0);
            sets += r == ST(VIBEOS_STATUS_SUCCESS);
        }
        expect(sets == 69u && r == ST(VIBEOS_STATUS_QUOTA_EXCEEDED), "a user fills his share of the registry and no more");
        ks_ps(me)->cred.uid = ks_ps(me)->cred.euid = 1001u;
        expect(open_key(&other, 0x00020019u, 0, "\\Registry\\User\\.DEFAULT\\UserMade") ==
                       ST(VIBEOS_STATUS_OBJECT_NAME_NOT_FOUND) &&
                   open_key(&other, 0x00020019u, 0, "\\Registry\\User\\S-1-22-1-1000") ==
                       ST(VIBEOS_STATUS_ACCESS_DENIED),
               "another user's current user is his own, and the first one's key is refused");
        expect(open_key(&other, 0x000F003Fu, 0, "\\Registry\\User\\.DEFAULT\\Software") == ST(VIBEOS_STATUS_SUCCESS) &&
                   set_value(other, "x", 4u, &one, 4u) == ST(VIBEOS_STATUS_SUCCESS),
               "and he still writes");
        ks_ps(me)->cred.uid = ks_ps(me)->cred.euid = 0u;
        /* The fake root's files are a few kilobytes: the hives on its tmpfs. */
        expect(vibeos_fs_resolve("/tmp", &tmp, &tail) == 0 && vibeos_fs_attach("/var/lib/windows", tmp) == 0 &&
                   nt(VIBEOS_NT_NR_NtFlushKey, k, 0, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS),
               "four megabytes are saved");
        nt_reg_restart();
        expect(open_key(&other, 0x000F003Fu, 0, "\\Registry\\User\\S-1-22-1-1000\\UserMade") ==
                   ST(VIBEOS_STATUS_SUCCESS),
               "a hive larger than the staging buffer loads again");
        (void)vibeos_fs_detach("/var/lib/windows");
        (void)vibeos_fs_unlink(tmp, "/USER.HIV");
        (void)vibeos_fs_unlink(tmp, "/MACHINE.HIV");
    }
}

/* NtTerminateProcess of a process whose leader has ended while a thread runs
 * (v8 review, M-136): the kill went to the leader's slot, a zombie took it,
 * and the process went on reported terminated. It reaches the live thread. */
static uint64_t port_next(uint64_t port, uint64_t *key, uint32_t *status, uint32_t *moved);

static long job_make(uint64_t *h, const char *name) {
    uint64_t out = kf_ualloc(8);
    long r = nt(VIBEOS_NT_NR_NtCreateJobObject, out, 0x001F003Fu, name ? oattr(name, 0) : 0u, 0, 0);

    *h = *(uint64_t *)kf_uptr(out);
    return r;
}

static long job_ask(uint64_t h, uint32_t cls, uint64_t buf, uint32_t len) {
    uint64_t rest[1] = { 0 };

    kf_next_sp(stack_args(rest, 1));
    return nt(VIBEOS_NT_NR_NtQueryInformationJobObject, h, cls, buf, len, 0);
}

/* The extended limits, or the basic ones. */
static long job_limit(uint64_t h, uint32_t cls, uint32_t flags, uint32_t most) {
    uint64_t buf = kf_ualloc(144);

    memset(kf_uptr(buf), 0x5A, 144);
    ((uint32_t *)kf_uptr(buf))[4] = flags;
    ((uint32_t *)kf_uptr(buf))[10] = most;
    return nt(VIBEOS_NT_NR_NtSetInformationJobObject, h, cls, buf, cls == 9u ? 144u : 64u, 0);
}

#define ASSIGN(j, p) nt(VIBEOS_NT_NR_NtAssignProcessToJobObject, (j), (p), 0, 0, 0)
#define IN_JOB(p, j) (nt(VIBEOS_NT_NR_NtIsProcessInJob, (p), (j), 0, 0, 0) == ST(VIBEOS_STATUS_PROCESS_IN_JOB))
#define NOT_IN_JOB(p, j) (nt(VIBEOS_NT_NR_NtIsProcessInJob, (p), (j), 0, 0, 0) == ST(VIBEOS_STATUS_PROCESS_NOT_IN_JOB))

/* What the port was told next is `msg` of `pid`. */
static int job_said(uint64_t port, uint32_t msg, uint32_t pid) {
    uint64_t key = 0, who;
    uint32_t status = 0, what = 0;

    who = port_next(port, &key, &status, &what);
    return who == pid && what == msg && key == 0x4A0Bu;
}

static int killed(int slot) { return (ks_id(slot)->sig_pending & (1ull << VIBEOS_SIGKILL)) != 0u; }

/* Jobs: who is in one, who is told of it, and what ends with it. */
static void t_jobs(void) {
    uint64_t job, job2, job3, other, port, p[4], self = VIBEOS_NT_CURRENT_PROCESS;
    uint64_t buf = kf_ualloc(144), out = kf_ualloc(8), kp = kf_ualloc(16);
    uint32_t *w = (uint32_t *)kf_uptr(buf);
    uint64_t *q = (uint64_t *)kf_uptr(buf);
    int me = fresh(90), s[4], i, thread;

    for (i = 0; i < 4; i++) {
        s[i] = kf_spawn(91u + (uint32_t)i, 91);
        expect(open_pid(91u + (uint32_t)i, &p[i]) == ST(VIBEOS_STATUS_SUCCESS), "a process for a job");
    }
    expect(job_make(&job, "\\BaseNamedObjects\\work") == ST(VIBEOS_STATUS_SUCCESS) &&
               job_make(&job2, 0) == ST(VIBEOS_STATUS_SUCCESS) && job_make(&job3, 0) == ST(VIBEOS_STATUS_SUCCESS),
           "three jobs");
    expect(NOT_IN_JOB(p[1], job) && NOT_IN_JOB(p[1], 0), "a process starts in none");
    expect(ASSIGN(job, p[1]) == ST(VIBEOS_STATUS_SUCCESS) && IN_JOB(p[1], job) && NOT_IN_JOB(p[1], job2) &&
               IN_JOB(p[1], 0) && NOT_IN_JOB(p[0], job),
           "put in one, it is in that one and in some job");
    expect(nt(VIBEOS_NT_NR_NtOpenJobObject, out, 0x4u, oattr("\\BaseNamedObjects\\work", 0), 0, 0) ==
                   ST(VIBEOS_STATUS_SUCCESS) &&
               ASSIGN(*(uint64_t *)kf_uptr(out), p[2]) == ST(VIBEOS_STATUS_ACCESS_DENIED) && NOT_IN_JOB(p[2], job) &&
               nt(VIBEOS_NT_NR_NtClose, *(uint64_t *)kf_uptr(out), 0, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS),
           "a handle that may only ask puts nobody in it");
    /* The port. */
    expect(nt(VIBEOS_NT_NR_NtCreateIoCompletion, out, 0x001F0003u, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS), "a port");
    port = *(uint64_t *)kf_uptr(out);
    ((uint64_t *)kf_uptr(kp))[0] = 0x4A0Bu;
    ((uint64_t *)kf_uptr(kp))[1] = port;
    expect(nt(VIBEOS_NT_NR_NtSetInformationJobObject, job, 7u, kp, 16, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
               nt(VIBEOS_NT_NR_NtSetInformationJobObject, job, 7u, kp, 16, 0) == ST(VIBEOS_STATUS_INVALID_PARAMETER),
           "a job has one port");
    expect(ASSIGN(job, p[0]) == ST(VIBEOS_STATUS_SUCCESS) && job_said(port, 6u, 92u) && job_said(port, 6u, 91u),
           "which is told of who was there, and of who comes");
    /* The list, in the order they came, and what does not fit in it. */
    expect(job_ask(job, 3u, buf, 24u) == ST(VIBEOS_STATUS_SUCCESS) && w[0] == 2u && w[1] == 2u && q[1] == 92u &&
               q[2] == 91u, "its processes, in the order they came");
    expect(job_ask(job, 3u, buf, 4u) == ST(VIBEOS_STATUS_INFO_LENGTH_MISMATCH) &&
               job_ask(job, 3u, buf, 16u) == ST(VIBEOS_STATUS_BUFFER_OVERFLOW) && w[0] == 2u && w[1] == 1u,
           "as many as fit, and that there are more");
    expect(wait1(job, 0) == ST(VIBEOS_STATUS_TIMEOUT), "a job is not signalled for having processes");
    /* An end, as anybody's. */
    expect(ks_set_state(s[1], VIBEOS_TASK_ZOMBIE, "test") == 0 && job_said(port, 7u, 92u), "one ends, and the port hears");
    expect(job_ask(job, 1u, buf, 48u) == ST(VIBEOS_STATUS_SUCCESS) && w[9] == 2u && w[10] == 1u && IN_JOB(p[1], job),
           "counted still, no more active, and known to have been in it");
    expect(ASSIGN(job2, p[1]) == ST(VIBEOS_STATUS_PROCESS_IS_TERMINATING), "one that has ended joins nothing");
    /* One under another. */
    expect(ASSIGN(job2, p[0]) == ST(VIBEOS_STATUS_SUCCESS) && IN_JOB(p[0], job2) && IN_JOB(p[0], job),
           "a job with nobody goes under the one its first process is in");
    expect(ASSIGN(job2, p[2]) == ST(VIBEOS_STATUS_SUCCESS) && IN_JOB(p[2], job) && job_said(port, 6u, 93u),
           "and who joins it joins both");
    expect(ASSIGN(job3, p[3]) == ST(VIBEOS_STATUS_SUCCESS) && ASSIGN(job, p[3]) == ST(VIBEOS_STATUS_ACCESS_DENIED) &&
               ASSIGN(job3, p[0]) == ST(VIBEOS_STATUS_ACCESS_DENIED) && NOT_IN_JOB(p[3], job),
           "a job that has a place does not get another");
    /* Limits. */
    expect(job_limit(job, 9u, 0x100u, 0) == ST(VIBEOS_STATUS_NOT_SUPPORTED) &&
               job_limit(job, 2u, 0x2000u, 0) == ST(VIBEOS_STATUS_INVALID_PARAMETER) &&
               job_limit(job, 9u, 0x8000u, 0) == ST(VIBEOS_STATUS_INVALID_PARAMETER),
           "a limit nobody enforces is refused, and one of the other class");
    expect(job_limit(job3, 9u, 0x2008u, 1u) == ST(VIBEOS_STATUS_SUCCESS) &&
               job_ask(job3, 2u, buf, 64u) == ST(VIBEOS_STATUS_SUCCESS) && w[4] == 8u && w[10] == 1u &&
               job_ask(job3, 9u, buf, 144u) == ST(VIBEOS_STATUS_SUCCESS) && w[4] == 0x2008u &&
               job_ask(job3, 9u, buf, 143u) == ST(VIBEOS_STATUS_INFO_LENGTH_MISMATCH),
           "the limits are as they were set");
    expect(ASSIGN(job3, self) == ST(VIBEOS_STATUS_QUOTA_EXCEEDED) && killed(me), "one too many is ended");
    ks_id(me)->sig_pending = 0;
    /* Rights. */
    expect(nt(VIBEOS_NT_NR_NtOpenJobObject, out, 4u, oattr("\\BaseNamedObjects\\work", 0), 0, 0) ==
               ST(VIBEOS_STATUS_SUCCESS), "by its name, to look");
    other = *(uint64_t *)kf_uptr(out);
    expect(ASSIGN(other, p[3]) == ST(VIBEOS_STATUS_ACCESS_DENIED) && IN_JOB(p[0], other) &&
               nt(VIBEOS_NT_NR_NtTerminateJobObject, other, 1, 0, 0, 0) == ST(VIBEOS_STATUS_ACCESS_DENIED) &&
               nt(VIBEOS_NT_NR_NtSetInformationJobObject, other, 7u, kp, 16, 0) == ST(VIBEOS_STATUS_ACCESS_DENIED),
           "and only that");
    /* Ended together. */
    expect(nt(VIBEOS_NT_NR_NtTerminateJobObject, job, 123, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS) && killed(s[0]) &&
               killed(s[2]) && !killed(s[3]) && !killed(me), "all of it ends, and what is under it");
    expect(wait1(job, 0) == 0 && wait1(job2, 0) == ST(VIBEOS_STATUS_TIMEOUT), "and it is signalled for that");
    kf_next_sp(stack_args_((const uint64_t[1]){ 0 }, 1));
    expect(nt(VIBEOS_NT_NR_NtQueryInformationProcess, p[0], 0, buf, 48, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
               w[0] == 123u, "with the code it was given");
    expect(job_said(port, 7u, 91u) && job_said(port, 7u, 93u) && job_said(port, 4u, 0u), "the port hears the last go");
    /* The last handle. */
    (void)nt(VIBEOS_NT_NR_NtClose, job3, 0, 0, 0, 0);
    expect(killed(s[3]), "a job that says so takes its processes with it");
    /* Without, it is there while they are; a thread of this process's is in
     * what the process is in. */
    expect(job_make(&job3, 0) == ST(VIBEOS_STATUS_SUCCESS) && ASSIGN(job3, self) == ST(VIBEOS_STATUS_SUCCESS),
           "oneself");
    (void)nt(VIBEOS_NT_NR_NtClose, job3, 0, 0, 0, 0);
    thread = kf_spawn(98, 98);
    ks_id(thread)->tgid = 90;
    ks_procstate_put(ks_ps(thread));
    ks_set_ps(thread, ks_ps(me));
    __atomic_add_fetch(&ks_ps(me)->refs, 1u, __ATOMIC_RELAXED);
    kf_set_current(thread);
    expect(IN_JOB(self, 0) && job_ask(0, 3u, buf, 24u) == ST(VIBEOS_STATUS_SUCCESS) && w[0] == 1u && q[1] == 90u &&
               !killed(me), "closed, it is there while a process is in it");
    kf_set_current(me);
    /* And how many there may be: a process's share, given back. */
    (void)nt(VIBEOS_NT_NR_NtClose, job, 0, 0, 0, 0);
    (void)nt(VIBEOS_NT_NR_NtClose, job2, 0, 0, 0, 0);
    (void)nt(VIBEOS_NT_NR_NtClose, other, 0, 0, 0, 0);
    for (i = 0; i < 40 && job_make(&job, 0) == ST(VIBEOS_STATUS_SUCCESS); i++) {
        (void)nt(VIBEOS_NT_NR_NtClose, job, 0, 0, 0, 0);
    }
    expect(i == 40, "one closed is given back");
    for (i = 0; i < 40 && job_make(&job, 0) == ST(VIBEOS_STATUS_SUCCESS); i++) {
    }
    expect(i == 15, "a process has its share of them, and no more");
}

static void t_terminate_zombie_leader(void) {
    uint64_t h = 0;
    int me = fresh(80), leader = kf_spawn(81, 81), thread = kf_spawn(82, 81);

    (void)me;
    ks_id(thread)->tgid = 81u;
    ks_id(thread)->is_thread = 1;
    ks_set_ps(thread, ks_ps(leader));
    expect(open_pid(81, &h) == ST(VIBEOS_STATUS_SUCCESS), "a handle to the process");
    expect(ks_set_state(leader, VIBEOS_TASK_ZOMBIE, "test") == 0, "whose leader has ended");
    expect(nt(VIBEOS_NT_NR_NtTerminateProcess, h, 5, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
               (ks_id(thread)->sig_pending & (1ull << VIBEOS_SIGKILL)) != 0u,
           "NtTerminateProcess kills its live thread, not the leader's zombie slot");
}

static long query_object(uint64_t h, uint32_t cls, uint64_t buf, uint32_t len, uint32_t *got) {
    uint64_t ret = kf_ualloc(4);
    long r;

    kf_next_sp(stack_args_(&ret, 1));
    r = nt(VIBEOS_NT_NR_NtQueryObject, h, cls, buf, len, 0);
    *got = *(uint32_t *)kf_uptr(ret);
    return r;
}

/* A UNICODE_STRING at `buf` pointing at what follows it, saying `text`. */
static int says_at(uint64_t buf, uint32_t chars, const char *text) {
    const uint8_t *b = (const uint8_t *)kf_uptr(buf);
    uint32_t i, n = (uint32_t)strlen(text);

    if (*(const uint16_t *)b != 2u * n || *(const uint64_t *)(b + 8) != buf + chars) {
        return 0;
    }
    for (i = 0; i <= n; i++) {
        if (b[chars + 2u * i] != (uint8_t)text[i] || b[chars + 2u * i + 1u] != 0u) {
            return 0;
        }
    }
    return 1;
}

/* NtQueryObject (WO-090): of an event, a key and a file. */
static void t_query_object(void) {
    uint64_t ev = 0, plain = 0, key = 0, file = 0, info = 0, buf = kf_ualloc(512);
    uint8_t *b = (uint8_t *)kf_uptr(buf);
    uint32_t got = 0;

    fresh(66);
    nt_reg_restart();
    expect(create_event(&ev, VIBEOS_EVENT_QUERY_STATE, oattr("\\BaseNamedObjects\\asked", VIBEOS_OBJ_INHERIT), 0, 0) ==
                   ST(VIBEOS_STATUS_SUCCESS) &&
               create_event(&plain, VIBEOS_EVENT_ALL_ACCESS, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS),
           "an event with a name and one without");
    expect(query_object(ev, 1, buf, 512, &got) == ST(VIBEOS_STATUS_SUCCESS) &&
               says_at(buf, 16, "\\BaseNamedObjects\\asked") && got == 16u + 48u,
           "ObjectNameInformation: the name an event was made with");
    expect(query_object(ev, 1, buf, 16, &got) == ST(VIBEOS_STATUS_BUFFER_OVERFLOW) && got == 64u &&
               query_object(ev, 1, buf, 8, &got) == ST(VIBEOS_STATUS_INFO_LENGTH_MISMATCH),
           "no room for the name, and none for the string itself");
    memset(b, 0xEE, 16);
    expect(query_object(plain, 1, buf, 16, &got) == ST(VIBEOS_STATUS_SUCCESS) && *(uint16_t *)b == 0u &&
               *(uint64_t *)(b + 8) == 0u, "no name is an empty string, not a failure");
    expect(query_object(ev, 0, buf, 56, &got) == ST(VIBEOS_STATUS_SUCCESS) &&
               *(uint32_t *)(b + 4) == VIBEOS_EVENT_QUERY_STATE && *(uint32_t *)b == VIBEOS_OBJ_INHERIT &&
               *(uint32_t *)(b + 8) == 1u && *(uint32_t *)(b + 36) == 64u,
           "ObjectBasicInformation: what the handle was granted, and the object's one holder");
    expect(query_object(ev, 2, buf, 512, &got) == ST(VIBEOS_STATUS_SUCCESS) && says_at(buf, 104, "Event"),
           "ObjectTypeInformation: an Event");
    expect(query_object(ev, 4, buf, 2, &got) == ST(VIBEOS_STATUS_SUCCESS) && b[0] == 1u &&
               query_object(plain, 4, buf, 2, &got) == ST(VIBEOS_STATUS_SUCCESS) && b[0] == 0u,
           "ObjectHandleFlagInformation: inherited or not");
    b[0] = 0u;
    b[1] = 1u;
    expect(nt(VIBEOS_NT_NR_NtSetInformationObject, ev, 4, buf, 2, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
               query_object(ev, 4, buf, 2, &got) == ST(VIBEOS_STATUS_SUCCESS) && b[0] == 0u && b[1] == 1u &&
               nt(VIBEOS_NT_NR_NtClose, ev, 0, 0, 0, 0) == ST(VIBEOS_STATUS_HANDLE_NOT_CLOSABLE),
           "a handle no longer inherited, and one that is not to be closed");
    kf_next_sp(stack_args_((const uint64_t[3]){ 0, VIBEOS_OBJ_INHERIT,
                                                VIBEOS_DUPLICATE_SAME_ACCESS | VIBEOS_DUPLICATE_CLOSE_SOURCE }, 3));
    expect(nt(VIBEOS_NT_NR_NtDuplicateObject, VIBEOS_NT_CURRENT_PROCESS, ev, VIBEOS_NT_CURRENT_PROCESS, buf, 0) ==
                   ST(VIBEOS_STATUS_SUCCESS) && *(uint64_t *)b != ev && (key = *(uint64_t *)b) != 0u &&
               query_object(key, 4, buf, 2, &got) == ST(VIBEOS_STATUS_SUCCESS) && b[0] == 1u && b[1] == 0u &&
               query_object(ev, 4, buf, 2, &got) == ST(VIBEOS_STATUS_SUCCESS) && b[1] == 1u &&
               nt(VIBEOS_NT_NR_NtClose, key, 0, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS),
           "nor by a duplicate that closes its source, which is another handle and not protected");
    b[0] = 1u;
    b[1] = 0u;
    expect(nt(VIBEOS_NT_NR_NtSetInformationObject, ev, 4, buf, 1, 0) == ST(VIBEOS_STATUS_INFO_LENGTH_MISMATCH) &&
               nt(VIBEOS_NT_NR_NtSetInformationObject, ev, 0, buf, 2, 0) == ST(VIBEOS_STATUS_INVALID_INFO_CLASS) &&
               nt(VIBEOS_NT_NR_NtSetInformationObject, 0x7F0u, 4, buf, 2, 0) == ST(VIBEOS_STATUS_INVALID_HANDLE) &&
               nt(VIBEOS_NT_NR_NtSetInformationObject, ev, 4, buf, 2, 0) == ST(VIBEOS_STATUS_SUCCESS),
           "no other size, class or handle; and it may be closed again");
    expect(open_key(&key, 0x000F003Fu, 0, "\\Registry\\Machine\\SOFTWARE") == ST(VIBEOS_STATUS_SUCCESS) &&
               query_object(key, 1, buf, 512, &got) == ST(VIBEOS_STATUS_SUCCESS) && b[0] == 2u * 26u &&
               query_object(key, 2, buf, 512, &got) == ST(VIBEOS_STATUS_SUCCESS) && says_at(buf, 104, "Key"),
           "a key by its path from the top, and its type");
    expect(create_file(&file, &info, VIBEOS_GENERIC_READ | VIBEOS_GENERIC_WRITE, "\\??\\C:\\tmp\\named.txt", 2, 0x40) ==
                   ST(VIBEOS_STATUS_SUCCESS) &&
               query_object(file, 1, buf, 512, &got) == ST(VIBEOS_STATUS_SUCCESS) &&
               says_at(buf, 16, "\\Device\\HarddiskVolume1\\tmp\\named.txt") &&
               query_object(file, 2, buf, 512, &got) == ST(VIBEOS_STATUS_SUCCESS) && says_at(buf, 104, "File"),
           "a file by its volume's device, and its type");
    expect(query_object(ev, 9, buf, 512, &got) == ST(VIBEOS_STATUS_INVALID_INFO_CLASS) &&
               query_object(0x7F0u, 1, buf, 512, &got) == ST(VIBEOS_STATUS_INVALID_HANDLE),
           "no such class, no such handle");
}

static long signal_and_wait(uint64_t signal, uint64_t wait) {
    uint64_t t = kf_ualloc(8);

    *(int64_t *)kf_uptr(t) = 0;
    return nt(VIBEOS_NT_NR_NtSignalAndWaitForSingleObject, signal, wait, 0, t, 0);
}

/* NtSignalAndWaitForSingleObject (WO-012). */
static void t_signal_and_wait(void) {
    uint64_t a = 0, b = 0, m = 0;
    int owned = 0;

    fresh(67);
    expect(create_event(&a, VIBEOS_EVENT_ALL_ACCESS, 0, VIBEOS_NT_SYNCHRONIZATION_EVENT, 0) ==
                   ST(VIBEOS_STATUS_SUCCESS) &&
               create_event(&b, VIBEOS_EVENT_ALL_ACCESS, 0, VIBEOS_NT_SYNCHRONIZATION_EVENT, 1) ==
                   ST(VIBEOS_STATUS_SUCCESS) &&
               create_mutant(&m, 0, 1) == ST(VIBEOS_STATUS_SUCCESS),
           "two events and a mutant held");
    expect(signal_and_wait(a, b) == ST(VIBEOS_STATUS_WAIT_0) && event_state(a) == 1 && event_state(b) == 0,
           "one is signalled and the other taken");
    expect(signal_and_wait(m, b) == ST(VIBEOS_STATUS_TIMEOUT) && mutant_count(m, &owned) == 1,
           "a mutant is given up, and the wait may still run out");
    expect(signal_and_wait(m, b) == ST(VIBEOS_STATUS_MUTANT_NOT_OWNED), "one not held is not given up");
    (void)nt(VIBEOS_NT_NR_NtResetEvent, a, 0, 0, 0, 0);
    expect(signal_and_wait(a, 0x7F0u) == ST(VIBEOS_STATUS_INVALID_HANDLE) && event_state(a) == 0,
           "nothing is signalled for a wait that cannot be");
    expect(signal_and_wait(8, b) == ST(VIBEOS_STATUS_OBJECT_TYPE_MISMATCH), "a console is not signalled");
}

/* A key opened with the handle table full (v8 review, H-041): the install
 * fails, the description goes with the key's reference, and its release ran
 * under the registry lock key_open already held - a self-deadlock on the
 * machine, a re-entry counted here. Then the registry still answers. */
static void t_reg_full_table(void) {
    uint64_t h = 0, last = 0;
    long r = ST(VIBEOS_STATUS_SUCCESS);
    int me = fresh(65), before;
    uint32_t i;

    nt_reg_restart();
    ks_ps(me)->files.limit = 16u;   /* RLIMIT_NOFILE: the table is full sooner */
    before = g_kf_lock_reentry;
    for (i = 0; i < 64u && r == ST(VIBEOS_STATUS_SUCCESS); i++) {
        r = open_key(&h, 0x000F003Fu, 0, "\\Registry\\Machine\\SOFTWARE");
        if (r == ST(VIBEOS_STATUS_SUCCESS)) {
            last = h;
        }
    }
    expect(r != ST(VIBEOS_STATUS_SUCCESS) && i < 64u, "a key opened with the handle table full is refused");
    expect(g_kf_lock_reentry == before, "without its release taking the registry's lock a second time");
    (void)nt(VIBEOS_NT_NR_NtClose, last, 0, 0, 0, 0);
    expect(open_key(&h, 0x000F003Fu, 0, "\\Registry\\Machine\\SOFTWARE") == ST(VIBEOS_STATUS_SUCCESS),
           "and with a handle closed, the registry opens a key again");
}

/* Is `name` (ten bytes of UTF-16) in the machine's saved hive? */
static int hive_has(const char *name) {
    static uint8_t hive[8192];
    vibeos_fsmount_t *m;
    const char *tail;
    long n = -1, i;

    if (vibeos_fs_resolve("/var/lib/windows/MACHINE.HIV", &m, &tail) == 0) {
        n = vibeos_fs_read_file(m, tail, hive, sizeof(hive));
    }
    for (i = 0; n > 10 && i + 10 <= n; i++) {
        if (memcmp(hive + i, name, 10) == 0) {
            return 1;
        }
    }
    return 0;
}

/* WO-088: a change made within the second after a save waited for the next
 * registry call, which might never come. */
static void t_reg_settle(void) {
    const uint64_t me_h = VIBEOS_NT_CURRENT_PROCESS;
    uint32_t one = 1u;
    uint64_t k;
    kf_outcome_t how = 0;

    fresh(64);
    nt_reg_restart();
    (void)open_key(&k, 0x000F003Fu, 0, "\\Registry\\Machine\\SOFTWARE");
    (void)nt(VIBEOS_NT_NR_NtFlushKey, k, 0, 0, 0, 0);
    (void)set_value(k, "Later", VIBEOS_REG_DWORD, &one, 4);
    (void)nt(VIBEOS_NT_NR_NtYieldExecution, 0, 0, 0, 0, 0);
    expect(!hive_has("L\0a\0t\0e\0r\0"), "a change right after a save waits");
    kf_cpu(ks_hz() * 3u, 0);
    (void)nt(VIBEOS_NT_NR_NtYieldExecution, 0, 0, 0, 0, 0);
    expect(hive_has("L\0a\0t\0e\0r\0"), "and is written at the next service of any kind, its time come");
    (void)set_value(k, "Exits", VIBEOS_REG_DWORD, &one, 4);
    expect(!hive_has("E\0x\0i\0t\0s\0"), "another");
    (void)nt(VIBEOS_NT_NR_NtTerminateProcess, me_h, 0, 0, 0, &how);
    expect(how == KF_EXITED && hive_has("E\0x\0i\0t\0s\0"), "or when the process ends");
}

static long watch_key(uint64_t k, uint64_t event, uint32_t filter, int subtree, int async) {
    uint64_t rest[6] = { kf_ualloc(16), filter, (uint64_t)subtree, 0, 0, (uint64_t)async };

    kf_next_sp(stack_args(rest, 6));
    return nt(VIBEOS_NT_NR_NtNotifyChangeKey, k, event, 0, 0, 0);
}

static uint64_t g_watched;

static void set_meanwhile(void) {
    uint32_t v = 5u;

    kf_on_wait(0);
    (void)set_value(g_watched, "Now", VIBEOS_REG_DWORD, &v, 4);
}

/* NtNotifyChangeKey (WO-089); the first half is what ntdll:reg's test_notify
 * asks of Windows. */
static void t_reg_watch(void) {
    const long pending = ST(VIBEOS_STATUS_PENDING);
    uint64_t a, b, sub, deep, ro, e[3], rest[8];
    uint32_t i, disp, v = 1u;
    long r;

    fresh(64);
    nt_reg_restart();
    (void)create_key(&a, 0x000F003Fu, 0, "\\Registry\\Machine\\SOFTWARE\\Watch", 0, &disp);
    (void)open_key(&b, 0x000F003Fu, 0, "\\Registry\\Machine\\SOFTWARE\\Watch");
    for (i = 0; i < 3u; i++) {
        expect(create_event(&e[i], 0x001F0003u, 0, 0, 1) == ST(VIBEOS_STATUS_SUCCESS) && event_state(e[i]) == 1, "an event, set");
    }
    expect(watch_key(a, e[0], 1u, 0, 1) == pending && watch_key(a, e[1], 0u, 0, 1) == pending &&
               watch_key(b, e[2], 0u, 0, 1) == pending && watch_key(b, e[2], 1u, 0, 1) == pending,
           "a watch is PENDING");
    expect(!event_state(e[0]) && !event_state(e[1]) && !event_state(e[2]), "and resets its event");
    (void)create_key(&sub, 0x000F003Fu, a, "Sub", 0, &disp);
    expect(event_state(e[0]) && event_state(e[1]) && !event_state(e[2]),
           "a subkey made: told, with what the handle's first watch asked for, which on the other was nothing");
    expect(watch_key(a, e[0], 0u, 0, 1) == pending && set_value(a, "V", VIBEOS_REG_DWORD, &v, 4) == ST(VIBEOS_STATUS_SUCCESS) &&
               !event_state(e[0]),
           "a value is not a name");
    (void)create_key(&deep, 0x000F003Fu, sub, "Deep", 0, &disp);
    expect(!event_state(e[0]), "nor is a key further down this one's");
    (void)nt(VIBEOS_NT_NR_NtDeleteKey, deep, 0, 0, 0, 0);
    (void)nt(VIBEOS_NT_NR_NtClose, deep, 0, 0, 0, 0);
    expect(!event_state(e[0]) && nt(VIBEOS_NT_NR_NtDeleteKey, sub, 0, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
               event_state(e[0]),
           "one deleted is");
    (void)nt(VIBEOS_NT_NR_NtClose, sub, 0, 0, 0, 0);
    (void)watch_key(a, e[0], 0u, 0, 1);
    (void)nt(VIBEOS_NT_NR_NtClose, a, 0, 0, 0, 0);
    expect(event_state(e[0]) && !event_state(e[2]), "a handle closed tells its own");

    (void)open_key(&a, 0x000F003Fu, 0, "\\Registry\\Machine\\SOFTWARE\\Watch");
    (void)create_key(&sub, 0x000F003Fu, a, "Sub", 0, &disp);
    (void)watch_key(a, e[0], 5u, 1, 1);
    (void)set_value(sub, "V", VIBEOS_REG_DWORD, &v, 4);
    expect(event_state(e[0]), "with the subtree, a value set below");
    (void)watch_key(sub, e[1], 1u, 0, 1);
    (void)nt(VIBEOS_NT_NR_NtDeleteKey, sub, 0, 0, 0, 0);
    expect(event_state(e[1]), "a watched key deleted is told whatever it asked for");
    (void)nt(VIBEOS_NT_NR_NtClose, sub, 0, 0, 0, 0);
    g_watched = a;
    kf_on_wait(set_meanwhile);
    expect(watch_key(a, 0, 5u, 1, 0) == ST(VIBEOS_STATUS_SUCCESS), "not asynchronous: the call returns with the change");
    (void)open_key(&ro, 0x0001u, 0, "\\Registry\\Machine\\SOFTWARE\\Watch");
    expect(watch_key(ro, e[0], 1u, 0, 1) == ST(VIBEOS_STATUS_ACCESS_DENIED) &&
               watch_key(a, e[0], 0x20u, 0, 1) == ST(VIBEOS_STATUS_INVALID_PARAMETER),
           "KEY_NOTIFY is asked for, and a filter there is not refused");
    for (i = 0, r = pending; i < 64u && r == pending; i++) {
        r = watch_key(a, e[0], 5u, 1, 1);
    }
    expect(r == ST(VIBEOS_STATUS_INSUFFICIENT_RESOURCES) && i == 15u, "a process has a quarter of the table, with the two of the other handle");
    (void)nt(VIBEOS_NT_NR_NtClose, a, 0, 0, 0, 0);
    (void)open_key(&a, 0x000F003Fu, 0, "\\Registry\\Machine\\SOFTWARE\\Watch");
    for (i = 0; i < 8u; i++) {
        rest[i] = 0;
    }
    rest[2] = kf_ualloc(16);
    rest[3] = 1u;
    rest[7] = 1u;
    kf_next_sp(stack_args(rest, 8));
    expect(nt(VIBEOS_NT_NR_NtNotifyChangeMultipleKeys, a, 0, 0, e[1], 0) == pending, "NtNotifyChangeMultipleKeys of one key");
    (void)create_key(&sub, 0x000F003Fu, a, "Sub", 0, &disp);
    expect(event_state(e[1]), "is the same");
}

static void t_reg_keys(void) {
    uint64_t sw, k, k2, ro, buf = kf_ualloc(256);
    const uint8_t *b = (const uint8_t *)kf_uptr(buf);
    uint32_t disp = 0, got = 0, forty_two = 42u;
    static uint8_t hive[8192];   /* the whole file: read_file refuses a buffer shorter than it */

    fresh(64);
    nt_reg_restart();
    expect(open_key(&sw, 0x000F003Fu, 0, "\\Registry\\Machine\\SOFTWARE") == ST(VIBEOS_STATUS_SUCCESS),
           "the registry starts with HKLM\\SOFTWARE");
    expect(create_key(&k, 0x000F003Fu, 0, "\\REGISTRY\\machine\\Software\\VibeTest", 0, &disp) ==
               ST(VIBEOS_STATUS_SUCCESS) && disp == 1u,
           "NtCreateKey makes a key by its whole path, REG_CREATED_NEW_KEY");
    expect(create_key(&k2, 0x000F003Fu, sw, "vibetest", 0, &disp) == ST(VIBEOS_STATUS_SUCCESS) &&
               disp == 2u,
           "and made again under a root handle, in another case, REG_OPENED_EXISTING_KEY");
    (void)nt(VIBEOS_NT_NR_NtClose, k2, 0, 0, 0, 0);
    expect(open_key(&k2, 0x20019u, sw, "\\VibeTest") == ST(VIBEOS_STATUS_OBJECT_PATH_SYNTAX_BAD) &&
               open_key(&k2, 0x20019u, 0, "Machine") == ST(VIBEOS_STATUS_OBJECT_PATH_SYNTAX_BAD) &&
               open_key(&k2, 0x20019u, 0, "\\BaseNamedObjects\\x") == ST(VIBEOS_STATUS_OBJECT_TYPE_MISMATCH),
           "a rooted path under a root, a relative one without, another namespace: refused");
    expect(open_key(&k2, 0x20019u, 0, "\\Reg\\Machine") == ST(VIBEOS_STATUS_OBJECT_PATH_NOT_FOUND) &&
               open_key(&k2, 0x20019u, 0, "\\RegistryX") == ST(VIBEOS_STATUS_OBJECT_NAME_NOT_FOUND) &&
               open_key(&k2, 0x20019u, 0, "\\") == ST(VIBEOS_STATUS_OBJECT_TYPE_MISMATCH) &&
               open_key(&k2, 0x20019u, 0, "\\\\\\") == ST(VIBEOS_STATUS_OBJECT_NAME_INVALID) &&
               open_key(&k2, 0x20019u, 0, "") == ST(VIBEOS_STATUS_OBJECT_PATH_SYNTAX_BAD),
           "and a path that only begins like \\Registry is not the registry");
    expect(open_key(&k2, 0x20019u, 0, "\\Registry\\\\Machine\\\\Software\\\\") == ST(VIBEOS_STATUS_SUCCESS) &&
               nt(VIBEOS_NT_NR_NtClose, k2, 0, 0, 0, 0) == 0,
           "two backslashes in a path are one");
    expect(open_key(&k2, 0x100u, 0, "\\Registry\\Machine") == ST(VIBEOS_STATUS_ACCESS_DENIED) && k2 == 0u,
           "an open that asks for nothing is refused");
    k2 = oattr("\\Registry\\Machine", 0);
    *(uint32_t *)kf_uptr(k2) = 96u;
    expect(nt(VIBEOS_NT_NR_NtOpenKey, kf_ualloc(8), 0x20019u, k2, 0, 0) == ST(VIBEOS_STATUS_INVALID_PARAMETER),
           "attributes of another size are refused");
    expect(create_key(&k2, 0x20019u, 0, "\\Registry\\Machine\\Software\\Wow6432Node\\Classes\\Seen", 0, &disp) ==
                   ST(VIBEOS_STATUS_SUCCESS) &&
               nt(VIBEOS_NT_NR_NtClose, k2, 0, 0, 0, 0) == 0 &&
               open_key(&k2, 0x20019u, 0, "\\Registry\\Machine\\Software\\Classes\\Wow6432Node\\Seen") ==
                   ST(VIBEOS_STATUS_SUCCESS) &&
               nt(VIBEOS_NT_NR_NtClose, k2, 0, 0, 0, 0) == 0,
           "the 32-bit view has one Classes under two names");
    expect(open_key(&k2, 0xF003Fu, 0, "\\Registry\\Machine\\Software\\Classes\\Interface") ==
                   ST(VIBEOS_STATUS_SUCCESS) &&
               nt(VIBEOS_NT_NR_NtDeleteKey, k2, 0, 0, 0, 0) == ST(VIBEOS_STATUS_CANNOT_DELETE) &&
               nt(VIBEOS_NT_NR_NtClose, k2, 0, 0, 0, 0) == 0,
           "Classes\\Interface is not empty, and so not deleted");
    expect(set_value(k, "Answer", VIBEOS_REG_DWORD, &forty_two, 4) == ST(VIBEOS_STATUS_SUCCESS),
           "NtSetValueKey");
    expect(query_value(k, "ANSWER", 2, buf, 256, &got) == ST(VIBEOS_STATUS_SUCCESS) && got == 16u &&
               *(const uint32_t *)(b + 4) == VIBEOS_REG_DWORD && *(const uint32_t *)(b + 8) == 4u &&
               *(const uint32_t *)(b + 12) == 42u,
           "KeyValuePartialInformation: type, length, data, found without case");
    expect(query_value(k, "Answer", 1, buf, 256, &got) == ST(VIBEOS_STATUS_SUCCESS) && got == 36u &&
               *(const uint32_t *)(b + 8) == 32u && *(const uint32_t *)(b + 16) == 12u &&
               wide_is(b + 20, 12u, "Answer") && *(const uint32_t *)(b + 32) == 42u,
           "KeyValueFullInformation: the data right after the name, as Wine places it");
    expect(query_value(k, "Answer", 2, buf, 8, &got) == ST(VIBEOS_STATUS_BUFFER_TOO_SMALL) && got == 16u,
           "shorter than the fixed part: BUFFER_TOO_SMALL, with the length needed");
    expect(query_value(k, "Answer", 2, buf, 14, &got) == ST(VIBEOS_STATUS_BUFFER_OVERFLOW) && got == 16u,
           "the fixed part and not all the data: BUFFER_OVERFLOW");
    expect(query_value(k, "Nothing", 2, buf, 256, &got) == ST(VIBEOS_STATUS_OBJECT_NAME_NOT_FOUND),
           "a value nobody set");
    expect(query_key(k, 3, buf, 256, &got) == ST(VIBEOS_STATUS_SUCCESS) &&
               wide_is(b + 4, *(const uint32_t *)b, "\\REGISTRY\\MACHINE\\SOFTWARE\\VibeTest"),
           "KeyNameInformation is the whole path");
    expect(query_key(k, 2, buf, 256, &got) == ST(VIBEOS_STATUS_SUCCESS) && got == 44u &&
               *(const uint32_t *)(b + 32) == 1u && *(const uint32_t *)(b + 36) == 12u,
           "KeyFullInformation counts the value and its longest name");
    {
        uint64_t rl = kf_ualloc(4);
        uint64_t rest[2] = { 256, rl };
        int found = 0;
        uint32_t i;

        for (i = 0; i < 16u; i++) {
            kf_next_sp(stack_args(rest, 2));
            if (nt(VIBEOS_NT_NR_NtEnumerateKey, sw, i, 0, buf, 0) != ST(VIBEOS_STATUS_SUCCESS)) {
                break;
            }
            found |= wide_is(b + 16, *(const uint32_t *)(b + 12), "VibeTest");
        }
        expect(found, "NtEnumerateKey lists it under SOFTWARE");
    }
    expect(open_key(&ro, 0x20019u, 0, "\\Registry\\Machine\\Software\\VibeTest") == ST(VIBEOS_STATUS_SUCCESS) &&
               set_value(ro, "X", VIBEOS_REG_DWORD, &forty_two, 4) == ST(VIBEOS_STATUS_ACCESS_DENIED),
           "a handle opened for reading may not set a value");
    expect(nt(VIBEOS_NT_NR_NtDeleteKey, ro, 0, 0, 0, 0) == ST(VIBEOS_STATUS_ACCESS_DENIED),
           "nor delete the key");

    /* What survives a reboot: the hive written by NtFlushKey, then the
     * registry started again from it. */
    /* A value set inside the second after a save is only pending: what writes
     * it is NtFlushKey. The fake's clock does not move, so it stays pending. */
    (void)set_value(k, "Fresh", VIBEOS_REG_DWORD, &forty_two, 4);
    expect(nt(VIBEOS_NT_NR_NtFlushKey, k, 0, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS), "NtFlushKey");
    {
        vibeos_fsmount_t *m;
        const char *tail;
        long n = -1;
        int fresh_there = 0;

        if (vibeos_fs_resolve("/var/lib/windows/MACHINE.HIV", &m, &tail) == 0) {
            n = vibeos_fs_read_file(m, tail, hive, sizeof(hive));
        }
        for (long i = 0; n > 10 && i + 10 <= n; i++) {
            fresh_there |= memcmp(hive + i, "F\0r\0e\0s\0h\0", 10) == 0;
        }
        expect(n > 0 && memcmp(hive, "VREG", 4) == 0, "and the machine's hive is on the volume");
        expect(fresh_there, "with the value set just before the flush in it");
    }
    (void)nt(VIBEOS_NT_NR_NtClose, ro, 0, 0, 0, 0);
    (void)nt(VIBEOS_NT_NR_NtClose, k, 0, 0, 0, 0);
    (void)nt(VIBEOS_NT_NR_NtClose, sw, 0, 0, 0, 0);
    nt_reg_restart();
    expect(open_key(&k, 0x20019u, 0, "\\Registry\\Machine\\Software\\VibeTest") == ST(VIBEOS_STATUS_SUCCESS) &&
               query_value(k, "Answer", 2, buf, 256, &got) == ST(VIBEOS_STATUS_SUCCESS) &&
               *(const uint32_t *)(b + 12) == 42u,
           "after a restart the key and its value are read back from the hive");
    (void)nt(VIBEOS_NT_NR_NtClose, k, 0, 0, 0, 0);
    {
        /* The hive damaged: the backup is read instead. */
        vibeos_fsmount_t *m;
        const char *tail;
        static const uint8_t junk[40] = { 'V', 'R', 'E', 'G', 1 };

        (void)open_key(&k, 0x000F003Fu, 0, "\\Registry\\Machine\\Software\\VibeTest");
        (void)set_value(k, "Second", VIBEOS_REG_DWORD, &forty_two, 4);
        (void)nt(VIBEOS_NT_NR_NtFlushKey, k, 0, 0, 0, 0);   /* the first save is the backup now */
        (void)nt(VIBEOS_NT_NR_NtClose, k, 0, 0, 0, 0);
        if (vibeos_fs_resolve("/var/lib/windows/MACHINE.HIV", &m, &tail) == 0) {
            (void)vibeos_fs_write_file(m, tail, junk, sizeof(junk));
        }
        nt_reg_restart();
        expect(open_key(&k, 0x20019u, 0, "\\Registry\\Machine\\Software\\VibeTest") == ST(VIBEOS_STATUS_SUCCESS) &&
                   query_value(k, "Answer", 2, buf, 256, &got) == ST(VIBEOS_STATUS_SUCCESS),
               "a damaged hive is replaced by its backup");
        (void)nt(VIBEOS_NT_NR_NtClose, k, 0, 0, 0, 0);
    }
    (void)open_key(&k, 0x000F003Fu, 0, "\\Registry\\Machine\\Software\\VibeTest");
    expect(nt(VIBEOS_NT_NR_NtDeleteKey, k, 0, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
               query_value(k, "Answer", 2, buf, 256, &got) == ST(VIBEOS_STATUS_KEY_DELETED),
           "NtDeleteKey, and its handle answers STATUS_KEY_DELETED");
    (void)nt(VIBEOS_NT_NR_NtClose, k, 0, 0, 0, 0);
    nt_reg_restart();
}

static long set_link(uint64_t h, const char *name, uint32_t type, const char *target) {
    uint16_t w[256];
    uint32_t n = (uint32_t)strlen(target), i;

    for (i = 0; i < n; i++) {
        w[i] = (uint16_t)(unsigned char)target[i];
    }
    return set_value(h, name, type, w, n * 2u);
}

static long open_link(uint64_t *h, uint64_t root, const char *path) {
    uint64_t out = kf_ualloc(8);
    long r = nt(VIBEOS_NT_NR_NtOpenKey, out, 0x000F003Fu, oattr_in(root, path, VIBEOS_OBJ_OPENLINK), 0, 0);

    *h = *(uint64_t *)kf_uptr(out);
    return r;
}

/* Symbolic keys (WO-085). */
static void t_reg_links(void) {
    static const char target[] = "\\Registry\\Machine\\Software\\LinkTest\\Target";
    uint64_t root, link, k, out, buf = kf_ualloc(256);
    uint32_t disp = 0, got = 0, one = 1u;
    int me = fresh(66);

    nt_reg_restart();
    (void)create_key(&root, 0x000F003Fu, 0, "\\Registry\\Machine\\Software\\LinkTest", 0, &disp);
    expect(create_key(&link, 0x000F003Fu, root, "link", 2u /* REG_OPTION_CREATE_LINK */, &disp) ==
                   ST(VIBEOS_STATUS_SUCCESS) && disp == 1u,
           "REG_OPTION_CREATE_LINK makes a symbolic key");
    expect(open_key(&k, 0x20019u, root, "link") == ST(VIBEOS_STATUS_OBJECT_NAME_NOT_FOUND) && k == 0u,
           "one pointed nowhere leads nowhere, and the handle reads 0");
    expect(set_link(link, "SymbolicLinkValue", VIBEOS_REG_SZ, target) == ST(VIBEOS_STATUS_ACCESS_DENIED) &&
               set_link(link, "Other", VIBEOS_REG_LINK, target) == ST(VIBEOS_STATUS_ACCESS_DENIED) &&
               set_link(link, "symboliclinkvalue", VIBEOS_REG_LINK, target) == ST(VIBEOS_STATUS_SUCCESS),
           "it takes SymbolicLinkValue of type REG_LINK and nothing else");
    expect(open_key(&k, 0x20019u, root, "link") == ST(VIBEOS_STATUS_OBJECT_NAME_NOT_FOUND),
           "its target does not exist yet");
    expect(create_key(&k, 0x000F003Fu, root, "link", 0, &disp) == ST(VIBEOS_STATUS_SUCCESS) && disp == 1u &&
               set_value(k, "Value", VIBEOS_REG_DWORD, &one, 4) == ST(VIBEOS_STATUS_SUCCESS),
           "creating through the link creates the target");
    (void)nt(VIBEOS_NT_NR_NtClose, k, 0, 0, 0, 0);
    expect(open_key(&k, 0x000F003Fu, 0, target) == ST(VIBEOS_STATUS_SUCCESS) &&
               query_value(k, "Value", 2, buf, 256, &got) == ST(VIBEOS_STATUS_SUCCESS) &&
               query_value(k, "SymbolicLinkValue", 2, buf, 256, &got) == ST(VIBEOS_STATUS_OBJECT_NAME_NOT_FOUND),
           "and the target it is");
    (void)create_key(&k, 0x000F003Fu, k, "Below", 0, &disp);
    expect(open_key(&k, 0x20019u, root, "link\\Below") == ST(VIBEOS_STATUS_SUCCESS) &&
               query_key(k, 3, buf, 256, &got) == ST(VIBEOS_STATUS_SUCCESS) &&
               wide_is((const uint8_t *)kf_uptr(buf) + 4, *(const uint32_t *)kf_uptr(buf),
                       "\\REGISTRY\\MACHINE\\SOFTWARE\\LinkTest\\Target\\Below"),
           "a link in the middle of a path is followed, and what follows it kept");
    expect(open_link(&k, root, "link") == ST(VIBEOS_STATUS_SUCCESS) &&
               query_value(k, "SymbolicLinkValue", 2, buf, 256, &got) == ST(VIBEOS_STATUS_SUCCESS) &&
               *(const uint32_t *)((const uint8_t *)kf_uptr(buf) + 4) == VIBEOS_REG_LINK,
           "OBJ_OPENLINK opens the link itself");
    expect(open_link(&k, root, "link\\Below") == ST(VIBEOS_STATUS_SUCCESS), "and still goes through one on the way");
    expect(create_key(&k, 0x000F003Fu, root, "link", 2u, &disp) == ST(VIBEOS_STATUS_OBJECT_NAME_COLLISION) &&
               k == 0u,
           "a link is not made over a key");
    (void)set_link(link, "SymbolicLinkValue", VIBEOS_REG_LINK, "Target");
    expect(open_key(&k, 0x20019u, root, "link") == ST(VIBEOS_STATUS_OBJECT_NAME_NOT_FOUND),
           "a target that is no whole path leads nowhere");
    (void)set_link(link, "SymbolicLinkValue", VIBEOS_REG_LINK, "\\Registry\\Machine\\Software\\LinkTest\\link\\on");
    expect(open_key(&k, 0x20019u, root, "link") == ST(VIBEOS_STATUS_NAME_TOO_LONG), "a link through itself ends");
    /* And one straight to itself, whose path never grows. */
    (void)set_link(link, "SymbolicLinkValue", VIBEOS_REG_LINK, "\\Registry\\Machine\\Software\\LinkTest\\link");
    expect(open_key(&k, 0x20019u, root, "link") == ST(VIBEOS_STATUS_NAME_TOO_LONG), "a link to itself ends too");
    out = kf_ualloc(8);
    *(uint64_t *)kf_uptr(out) = 0xDEADBEEFu;
    expect(nt(VIBEOS_NT_NR_NtOpenKey, out, 0x20019u, oattr("\\Registry\\Machine\\None", 0), 0, 0) ==
                   ST(VIBEOS_STATUS_OBJECT_NAME_NOT_FOUND) && *(uint64_t *)kf_uptr(out) == 0u,
           "an open that is refused writes 0 where the handle goes");
    (void)set_link(link, "SymbolicLinkValue", VIBEOS_REG_LINK, target);

    /* Saved as what it is. */
    (void)nt(VIBEOS_NT_NR_NtFlushKey, link, 0, 0, 0, 0);
    nt_reg_restart();
    expect(open_key(&k, 0x000F003Fu, 0, "\\Registry\\Machine\\Software\\LinkTest\\link\\Below") ==
               ST(VIBEOS_STATUS_SUCCESS),
           "a link is still one after a reboot");

    /* What a link leads to is judged, not where the link is. */
    ks_ps(me)->cred.uid = ks_ps(me)->cred.euid = 1000u;
    expect(open_key(&k, 0x000F003Fu, 0, "\\Registry\\Machine\\Software\\LinkTest\\link") ==
                   ST(VIBEOS_STATUS_ACCESS_DENIED) &&
               create_key(&k, 0x20019u, 0, "\\Registry\\Machine\\Software\\LinkTest\\link\\Mine", 0, &disp) ==
                   ST(VIBEOS_STATUS_ACCESS_DENIED),
           "an unprivileged caller writes no machine key through a link");
    expect(create_key(&link, 0x000F003Fu, 0, "\\Registry\\User\\.Default\\Trap", 2u, &disp) ==
                   ST(VIBEOS_STATUS_SUCCESS) &&
               set_link(link, "SymbolicLinkValue", VIBEOS_REG_LINK, target) == ST(VIBEOS_STATUS_SUCCESS),
           "a user makes links in his own hive");
    ks_ps(me)->cred.uid = ks_ps(me)->cred.euid = 0u;
    expect(open_key(&k, 0x000F003Fu, 0, "\\Registry\\User\\S-1-22-1-1000\\Trap") ==
               ST(VIBEOS_STATUS_ACCESS_DENIED),
           "and the superuser does not follow one out of it");
    (void)set_link(link, "SymbolicLinkValue", VIBEOS_REG_LINK, "\\Registry\\User\\S-1-22-1-1000\\Software");
    expect(open_key(&k, 0x20019u, 0, "\\Registry\\User\\S-1-22-1-1000\\Trap") == ST(VIBEOS_STATUS_SUCCESS),
           "though within it he does");
    expect(open_link(&k, 0, "\\Registry\\User\\S-1-22-1-1000\\Trap") == ST(VIBEOS_STATUS_SUCCESS) &&
               nt(VIBEOS_NT_NR_NtDeleteKey, k, 0, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
               open_key(&k, 0x20019u, 0, "\\Registry\\User\\S-1-22-1-1000\\Software") ==
                   ST(VIBEOS_STATUS_SUCCESS),
           "deleting a link leaves what it led to");
    fresh(66);
    nt_reg_restart();
}

/* Hives in a program's files (WO-096). */
static long load_app(uint64_t *h, const char *key, const char *file, uint32_t access) {
    uint64_t out = kf_ualloc(8);
    uint64_t rest[4] = { 0, access, out, 0 };
    long r;

    kf_next_sp(stack_args(rest, 4));
    r = nt(VIBEOS_NT_NR_NtLoadKeyEx, oattr(key, 0), oattr(file, 0), 0x10u, 0, 0);
    *h = *(uint64_t *)kf_uptr(out);
    return r;
}

static void t_reg_hives(void) {
    static const char hive[] = "\\??\\C:\\tmp\\saved.hiv";
    uint64_t k, k2, sub, f, info = 0, buf = kf_ualloc(256);
    uint32_t disp = 0, got = 0, one = 1u;
    int me = fresh(66);

    nt_reg_restart();
    (void)create_key(&k, 0x000F003Fu, 0, "\\Registry\\Machine\\Software\\ToSave", 0, &disp);
    (void)set_value(k, "One", VIBEOS_REG_DWORD, &one, 4);
    (void)create_key(&sub, 0x000F003Fu, k, "Sub", 0, &disp);
    expect(create_file(&f, &info, 0xC0000000u, hive, 2u, 0x60u) == ST(VIBEOS_STATUS_SUCCESS) &&
               nt(VIBEOS_NT_NR_NtSaveKey, k, f, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS),
           "NtSaveKey writes a key to a file");
    expect(nt(VIBEOS_NT_NR_NtSaveKey, k, k, 0, 0, 0) == ST(VIBEOS_STATUS_OBJECT_TYPE_MISMATCH), "and to nothing else");
    (void)nt(VIBEOS_NT_NR_NtDeleteKey, sub, 0, 0, 0, 0);
    (void)nt(VIBEOS_NT_NR_NtClose, sub, 0, 0, 0, 0);
    expect(nt(VIBEOS_NT_NR_NtRestoreKey, k, f, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
               open_key(&sub, 0x20019u, k, "Sub") == ST(VIBEOS_STATUS_SUCCESS),
           "NtRestoreKey gives a key what the file holds");
    (void)nt(VIBEOS_NT_NR_NtClose, sub, 0, 0, 0, 0);
    (void)nt(VIBEOS_NT_NR_NtClose, f, 0, 0, 0, 0);

    expect(nt(VIBEOS_NT_NR_NtLoadKey, oattr("\\Registry\\Machine\\Software\\Deep", 0), oattr(hive, 0), 0, 0, 0) ==
               ST(VIBEOS_STATUS_INVALID_PARAMETER_1),
           "a hive goes right under Machine or User");
    expect(nt(VIBEOS_NT_NR_NtLoadKey, oattr("\\Registry\\Machine\\Loaded", 0), oattr(hive, 0), 0, 0, 0) ==
               ST(VIBEOS_STATUS_SUCCESS) &&
               open_key(&k2, 0x000F003Fu, 0, "\\Registry\\Machine\\Loaded") == ST(VIBEOS_STATUS_SUCCESS) &&
               query_value(k2, "One", 2, buf, 256, &got) == ST(VIBEOS_STATUS_SUCCESS),
           "NtLoadKey puts it there");
    expect(nt(VIBEOS_NT_NR_NtLoadKey, oattr("\\Registry\\Machine\\Loaded", 0), oattr(hive, 0), 0, 0, 0) !=
                   ST(VIBEOS_STATUS_SUCCESS) &&
               nt(VIBEOS_NT_NR_NtDeleteKey, k2, 0, 0, 0, 0) == ST(VIBEOS_STATUS_ACCESS_DENIED),
           "once, and it is not deleted as a key is");
    (void)set_value(k2, "Two", VIBEOS_REG_DWORD, &one, 4);
    expect(open_key(&sub, 0x20019u, k2, "Sub") == ST(VIBEOS_STATUS_SUCCESS), "with its subkeys");
    (void)nt(VIBEOS_NT_NR_NtClose, k2, 0, 0, 0, 0);
    expect(nt(VIBEOS_NT_NR_NtUnloadKey, oattr("\\Registry\\Machine\\Loaded", 0), 0, 0, 0, 0) ==
               ST(VIBEOS_STATUS_CANNOT_DELETE),
           "NtUnloadKey refuses while a key under it is open");
    (void)nt(VIBEOS_NT_NR_NtClose, sub, 0, 0, 0, 0);
    expect(nt(VIBEOS_NT_NR_NtUnloadKey, oattr("\\Registry\\Machine\\Software", 0), 0, 0, 0, 0) ==
               ST(VIBEOS_STATUS_INVALID_PARAMETER),
           "a key that is no hive's top is not unloaded");
    expect(nt(VIBEOS_NT_NR_NtUnloadKey, oattr("\\Registry\\Machine\\Loaded", 0), 0, 0, 0, 0) ==
                   ST(VIBEOS_STATUS_SUCCESS) &&
               open_key(&k2, 0x20019u, 0, "\\Registry\\Machine\\Loaded") == ST(VIBEOS_STATUS_OBJECT_NAME_NOT_FOUND),
           "and then takes it away");

    /* A program's own, and what the unload wrote. */
    expect(load_app(&k2, "\\Registry\\A\\Mine", hive, 0x000F003Fu) == ST(VIBEOS_STATUS_SUCCESS) &&
               query_value(k2, "Two", 2, buf, 256, &got) == ST(VIBEOS_STATUS_SUCCESS),
           "a change to a loaded hive is in its file, and REG_APP_HIVE loads it under A");
    expect(open_key(&sub, 0x20019u, 0, "\\Registry\\A\\Mine") == ST(VIBEOS_STATUS_ACCESS_DENIED),
           "where nobody opens it by name");
    (void)set_value(k2, "Three", VIBEOS_REG_DWORD, &one, 4);
    (void)nt(VIBEOS_NT_NR_NtClose, k2, 0, 0, 0, 0);
    expect(load_app(&k2, "\\Registry\\A\\Mine", hive, 0x20019u) == ST(VIBEOS_STATUS_SUCCESS) &&
               query_value(k2, "Three", 2, buf, 256, &got) == ST(VIBEOS_STATUS_SUCCESS),
           "it goes with its last handle, written");
    (void)nt(VIBEOS_NT_NR_NtClose, k2, 0, 0, 0, 0);

    /* The machine's own hive holds none of it. */
    (void)nt(VIBEOS_NT_NR_NtLoadKey, oattr("\\Registry\\Machine\\Loaded", 0), oattr(hive, 0), 0, 0, 0);
    (void)nt(VIBEOS_NT_NR_NtFlushKey, k, 0, 0, 0, 0);
    nt_reg_restart();
    expect(open_key(&k2, 0x20019u, 0, "\\Registry\\Machine\\Loaded") == ST(VIBEOS_STATUS_OBJECT_NAME_NOT_FOUND),
           "a loaded hive is not saved in the machine's");

    ks_ps(me)->cred.uid = ks_ps(me)->cred.euid = 1000u;
    expect(nt(VIBEOS_NT_NR_NtLoadKey, oattr("\\Registry\\Machine\\Loaded", 0), oattr(hive, 0), 0, 0, 0) ==
                   ST(VIBEOS_STATUS_PRIVILEGE_NOT_HELD) &&
               nt(VIBEOS_NT_NR_NtUnloadKey, oattr("\\Registry\\Machine\\Loaded", 0), 0, 0, 0, 0) ==
                   ST(VIBEOS_STATUS_PRIVILEGE_NOT_HELD) &&
               open_key(&k, 0x20019u, 0, "\\Registry\\Machine\\Software") == ST(VIBEOS_STATUS_SUCCESS) &&
               nt(VIBEOS_NT_NR_NtSaveKey, k, k, 0, 0, 0) == ST(VIBEOS_STATUS_PRIVILEGE_NOT_HELD),
           "loading, unloading and saving are the superuser's");
    ks_ps(me)->cred.fsuid = 1000u;
    expect(load_app(&k2, "\\Registry\\A\\Mine", hive, 0x20019u) == ST(VIBEOS_STATUS_ACCESS_DENIED),
           "and a program's own hive is a file it may write");
    fresh(66);
    nt_reg_restart();
}

static void t_virtual_memory(void) {
    vibeos_nt_memory_basic_t m;
    uint64_t a, as, b, bs, c, cs, x, xs;
    uint32_t old;
    uint8_t byte = 0x5A, y = 0;

    fresh(43);
    /* Reserved and committed at once, wherever there is room: at 64 KiB, the
     * size by the page, and nothing made until it is touched. */
    a = 0;
    as = 0x2800;
    expect(valloc(&a, &as, 0, VIBEOS_NT_MEM_RESERVE | VIBEOS_NT_MEM_COMMIT,
                  VIBEOS_NT_PAGE_READWRITE) == ST(VIBEOS_STATUS_SUCCESS) &&
               a != 0u && (a & 0xFFFFu) == 0u && as == 0x3000u,
           "reserve and commit: at 64 KiB, by the page");
    expect(kf_peek(a + 0x1000u, &y, 1) == 0 && y == 0 && kf_poke(a + 0x2FFFu, &byte, 1) == 0 &&
               kf_peek(a + 0x2FFFu, &y, 1) == 0 && y == byte,
           "committed memory reads as zeros and keeps what is written, made on first touch");
    expect(kf_poke(a + 0x3000u, &byte, 1) != 0, "and not a byte past it");
    expect(vquery(a + 0x123u, 0, sizeof(m), &m) == ST(VIBEOS_STATUS_SUCCESS) &&
               m.base_address == a && m.allocation_base == a &&
               m.allocation_protect == VIBEOS_NT_PAGE_READWRITE && m.region_size == 0x3000u &&
               m.state == VIBEOS_NT_MEM_COMMIT && m.protect == VIBEOS_NT_PAGE_READWRITE &&
               m.type == VIBEOS_NT_MEM_PRIVATE,
           "MEMORY_BASIC_INFORMATION of a committed allocation");
    x = a + 0x2000u;
    xs = 0x1000u;
    expect(valloc(&x, &xs, 0, VIBEOS_NT_MEM_COMMIT, VIBEOS_NT_PAGE_READONLY) ==
               ST(VIBEOS_STATUS_SUCCESS) && kf_poke(a + 0x2FFFu, &byte, 1) != 0 &&
               kf_peek(a + 0x2FFFu, &y, 1) == 0 && y == byte,
           "a commit over a page already made gives it the new protection, contents kept");

    /* The next one at the next 64 KiB, though the last ended three pages in. */
    b = 0;
    bs = 16u * 4096u;
    expect(valloc(&b, &bs, 0, VIBEOS_NT_MEM_RESERVE, VIBEOS_NT_PAGE_READWRITE) ==
               ST(VIBEOS_STATUS_SUCCESS) && b == a + 0x10000u && bs == 0x10000u,
           "a reservation starts at the next 64 KiB");
    expect(kf_peek(b, &y, 1) != 0, "reserved memory has no access");
    expect(vquery(b + 0x5000u, 0, sizeof(m), &m) == ST(VIBEOS_STATUS_SUCCESS) &&
               m.base_address == b + 0x5000u && m.allocation_base == b &&
               m.allocation_protect == VIBEOS_NT_PAGE_READWRITE && m.region_size == 0xB000u &&
               m.state == VIBEOS_NT_MEM_RESERVE && m.protect == 0u,
           "a reservation reports no protection, and its allocation's");

    /* Committed a piece at a time, inside the reservation. */
    c = b + 0x2100u;
    cs = 0x1000u;
    expect(valloc(&c, &cs, 0, VIBEOS_NT_MEM_COMMIT, VIBEOS_NT_PAGE_READONLY) ==
               ST(VIBEOS_STATUS_SUCCESS) && c == b + 0x2000u && cs == 0x2000u,
           "a commit inside a reservation, by the page: the range the bytes touch");
    expect(kf_peek(b + 0x2000u, &y, 1) == 0 && y == 0 && kf_poke(b + 0x2000u, &byte, 1) != 0 &&
               kf_peek(b + 0x1000u, &y, 1) != 0,
           "a read-only commit reads zeros and refuses a store; the rest stays reserved");
    expect(vquery(b, 0, sizeof(m), &m) == ST(VIBEOS_STATUS_SUCCESS) &&
               m.state == VIBEOS_NT_MEM_RESERVE && m.region_size == 0x2000u &&
               vquery(b + 0x3000u, 0, sizeof(m), &m) == ST(VIBEOS_STATUS_SUCCESS) &&
               m.base_address == b + 0x3000u && m.state == VIBEOS_NT_MEM_COMMIT &&
               m.protect == VIBEOS_NT_PAGE_READONLY && m.region_size == 0x1000u &&
               m.allocation_base == b,
           "a query stops where the state stops, and starts at the page asked about");
    x = b + 0x20000u;
    xs = 0x1000u;
    expect(valloc(&x, &xs, 0, VIBEOS_NT_MEM_COMMIT, VIBEOS_NT_PAGE_READWRITE) ==
               ST(VIBEOS_STATUS_CONFLICTING_ADDRESSES),
           "a commit where nothing is reserved is refused");
    x = b + 0xF000u;
    xs = 0x2000u;
    expect(valloc(&x, &xs, 0, VIBEOS_NT_MEM_COMMIT, VIBEOS_NT_PAGE_READWRITE) ==
               ST(VIBEOS_STATUS_CONFLICTING_ADDRESSES),
           "a commit running past its reservation is refused");
    x = b + 0x4321u;
    xs = 0x100u;
    expect(valloc(&x, &xs, 0, VIBEOS_NT_MEM_RESERVE, VIBEOS_NT_PAGE_READWRITE) ==
               ST(VIBEOS_STATUS_CONFLICTING_ADDRESSES),
           "a reservation over another is refused");
    x = b + 0x34567u;
    xs = 0x100u;
    expect(valloc(&x, &xs, 0, VIBEOS_NT_MEM_RESERVE, VIBEOS_NT_PAGE_READWRITE) ==
               ST(VIBEOS_STATUS_SUCCESS) && x == b + 0x30000u && xs == 0x5000u,
           "a reservation at an address: down to 64 KiB, and up to the page past the end");

    /* The requests Windows refuses before anything is looked at. */
    x = 0;
    xs = 0x1000u;
    expect(valloc(&x, &xs, 0, VIBEOS_NT_MEM_COMMIT, VIBEOS_NT_PAGE_WRITECOPY) ==
               ST(VIBEOS_STATUS_INVALID_PAGE_PROTECTION) &&
               valloc(&x, &xs, 0, VIBEOS_NT_MEM_COMMIT, 0x3u) ==
               ST(VIBEOS_STATUS_INVALID_PAGE_PROTECTION) &&
               valloc(&x, &xs, 0, VIBEOS_NT_MEM_COMMIT,
                      VIBEOS_NT_PAGE_NOACCESS | VIBEOS_NT_PAGE_GUARD) ==
               ST(VIBEOS_STATUS_INVALID_PAGE_PROTECTION),
           "copy-on-write private memory, two protections at once, a guarded no-access page");
    {
        uint32_t was = 0;
        uint64_t pb = 0, pz = 0x1000u;

        expect(valloc(&pb, &pz, 0, VIBEOS_NT_MEM_COMMIT, VIBEOS_NT_PAGE_READWRITE) == ST(VIBEOS_STATUS_SUCCESS) &&
                   vprotect(pb, 0x1000u, VIBEOS_NT_PAGE_WRITECOPY, &was) ==
                       ST(VIBEOS_STATUS_INVALID_PAGE_PROTECTION),
               "private memory is not made copy-on-write either");
        pz = 0;
        (void)vfree(&pb, &pz, VIBEOS_NT_MEM_RELEASE);
    }
    /* ZeroBits with an address the caller names: the address decides, and a
     * conflict there is a conflict (Wine's ntdll:virtual). */
    x = a;
    xs = 0x1000u;
    expect(valloc(&x, &xs, 12, VIBEOS_NT_MEM_RESERVE | VIBEOS_NT_MEM_COMMIT,
                  VIBEOS_NT_PAGE_READWRITE) == ST(VIBEOS_STATUS_CONFLICTING_ADDRESSES),
           "ZeroBits does not hide a conflict at a named address");
    x = 0;
    expect(valloc(&x, &xs, 0, 0u, VIBEOS_NT_PAGE_READWRITE) == ST(VIBEOS_STATUS_INVALID_PARAMETER) &&
               valloc(&x, &xs, 0, VIBEOS_NT_MEM_RESERVE | VIBEOS_NT_MEM_RESET,
                      VIBEOS_NT_PAGE_READWRITE) == ST(VIBEOS_STATUS_INVALID_PARAMETER) &&
               valloc(&x, &xs, 25, VIBEOS_NT_MEM_COMMIT, VIBEOS_NT_PAGE_READWRITE) ==
               ST(VIBEOS_STATUS_INVALID_PARAMETER_3) &&
               valloc(&x, &xs, 0, VIBEOS_NT_MEM_COMMIT | VIBEOS_NT_MEM_WRITE_WATCH,
                      VIBEOS_NT_PAGE_READWRITE) == ST(VIBEOS_STATUS_INVALID_PARAMETER),
           "no type, a reset in an allocation, ZeroBits past 21, a watch of what is not reserved with it");
    t_write_watch();
    {
        uint64_t rb = 0, rz = 0x4000u;

        expect(valloc(&rb, &rz, 0, VIBEOS_NT_MEM_RESERVE, VIBEOS_NT_PAGE_READWRITE) == ST(VIBEOS_STATUS_SUCCESS) &&
                   (rz = 0x2000u, valloc(&rb, &rz, 0, VIBEOS_NT_MEM_RESET, VIBEOS_NT_PAGE_NOACCESS)) ==
                       ST(VIBEOS_STATUS_SUCCESS) &&
                   (rz = 0x5000u, valloc(&rb, &rz, 0, VIBEOS_NT_MEM_RESET, VIBEOS_NT_PAGE_NOACCESS)) ==
                       ST(VIBEOS_STATUS_CONFLICTING_ADDRESSES),
               "a reset of reserved pages has nothing to do, one past them is refused");
        rz = 0x1000u;
        expect(valloc(&rb, &rz, 0, VIBEOS_NT_MEM_COMMIT, VIBEOS_NT_PAGE_WRITECOPY) ==
                   ST(VIBEOS_STATUS_INVALID_PAGE_PROTECTION),
               "nor is a reserved page committed copy-on-write");
        rz = 0;
        (void)vfree(&rb, &rz, VIBEOS_NT_MEM_RELEASE);
    }
    xs = 0;
    expect(valloc(&x, &xs, 0, VIBEOS_NT_MEM_COMMIT, VIBEOS_NT_PAGE_READWRITE) ==
               ST(VIBEOS_STATUS_INVALID_PARAMETER), "a size of zero");
    x = 0;
    xs = 0x1000u;
    expect(nt(VIBEOS_NT_NR_NtFreeVirtualMemory, 4, kf_ualloc(8), kf_ualloc(8),
              VIBEOS_NT_MEM_RELEASE, 0) == ST(VIBEOS_STATUS_OBJECT_TYPE_MISMATCH),
           "a handle that is not a process's (the console's) is refused for its type");

    {
        /* WO-019: address space released is room again once the cursor has been
         * to the top. Four times three tenths of the arena, one at a time. */
        const uint64_t big = (ks_user_top() - a) / 10u * 3u & ~0xFFFFull;
        uint64_t p, ps_;
        uint32_t k, got = 0;

        for (k = 0; k < 8u; k++) {
            p = 0;
            ps_ = big;
            if (valloc(&p, &ps_, 0, VIBEOS_NT_MEM_RESERVE, VIBEOS_NT_PAGE_READWRITE) == ST(VIBEOS_STATUS_SUCCESS)) {
                got++;
                ps_ = 0;
                (void)vfree(&p, &ps_, VIBEOS_NT_MEM_RELEASE);
            }
        }
        expect(got == 8u, "a reservation released is room for the next, however often");
    }

    /* Protection: of committed pages, the old one the first page's. */
    expect(vprotect(b + 0x2800u, 0x100u, VIBEOS_NT_PAGE_READWRITE, &old) ==
               ST(VIBEOS_STATUS_SUCCESS) && old == VIBEOS_NT_PAGE_READONLY &&
               kf_poke(b + 0x2000u, &byte, 1) == 0,
           "a protection change: the old one back, and a page touched before takes the new");
    expect(vprotect(b + 0x3000u, 0x1000u, VIBEOS_NT_PAGE_READWRITE | VIBEOS_NT_PAGE_GUARD, &old) ==
               ST(VIBEOS_STATUS_SUCCESS) && old == VIBEOS_NT_PAGE_READONLY &&
               vquery(b + 0x3000u, 0, sizeof(m), &m) == ST(VIBEOS_STATUS_SUCCESS) &&
               m.protect == (VIBEOS_NT_PAGE_READWRITE | VIBEOS_NT_PAGE_GUARD) &&
               m.region_size == 0x1000u,
           "PAGE_GUARD is recorded and reported as it was given");
    {
        /* WO-003: a guard page faults once, and is an ordinary page after. The
         * fault is the machine's to raise; here the personality is handed it. */
        uint64_t stack = kf_ualloc(16384), teb = kf_ualloc(8192), sp, rec, v = 0, was_gs = ks_gs_get(ks_current());
        vibeos_siginfo_t why;
        int me = ks_current();

        ks_image(me)->entry = kf_ualloc(16);
        (void)ks_gs_set(me, teb);
        sp = (stack + 16384u) & ~0xFull;
        memset(&why, 0, sizeof(why));
        why.trapno = 14u;
        why.fault_err = 6u;   /* a store, from the program */
        why.addr = b + 0x3010u;
        expect(kf_poke(b + 0x3010u, &byte, 1) != 0, "a guard page is not there to be touched");
        kf_next_sp(sp);
        (void)nt(VIBEOS_NT_NR_NtTestAlert, 0, 0, 0, 0, 0);
        expect(vibeos_nt_fault(kf_last_frame_mut(), &why) == 1, "the touch is the program's to hear of");
        rec = kf_last_frame()->other[0];
        expect(kf_peek(rec, &v, 4) == 0 && (uint32_t)v == 0x80000001u && kf_peek(rec + 0x20u, &v, 8) == 0 &&
                   v == 1u && kf_peek(rec + 0x28u, &v, 8) == 0 && v == b + 0x3010u,
               "STATUS_GUARD_PAGE_VIOLATION, a write, and where");
        expect(vquery(b + 0x3000u, 0, sizeof(m), &m) == ST(VIBEOS_STATUS_SUCCESS) &&
                   m.protect == VIBEOS_NT_PAGE_READWRITE,
               "and the guard is gone");
        /* The same page as the top of the thread's own stack: it grows, and
         * nobody hears of it - until the page above the last. */
        x = b + 0x4000u;
        xs = 0x4000u;
        *(uint64_t *)kf_uptr(teb + VIBEOS_TEB_STACK_BASE) = b + 0x8000u;
        *(uint64_t *)kf_uptr(teb + VIBEOS_TEB_DEALLOCATION_STACK) = b + 0x4000u;
        expect(valloc(&x, &xs, 0, VIBEOS_NT_MEM_COMMIT, VIBEOS_NT_PAGE_READWRITE) == ST(VIBEOS_STATUS_SUCCESS) &&
                   vprotect(b + 0x6000u, 0x1000u, VIBEOS_NT_PAGE_READWRITE | VIBEOS_NT_PAGE_GUARD, &old) ==
                       ST(VIBEOS_STATUS_SUCCESS),
               "a stack with a guard page in it");
        why.addr = b + 0x6ff8u;
        kf_next_sp(sp);
        (void)nt(VIBEOS_NT_NR_NtTestAlert, 0, 0, 0, 0, 0);
        expect(vibeos_nt_fault(kf_last_frame_mut(), &why) == 1 && kf_last_frame()->sp == sp &&
                   *(uint64_t *)kf_uptr(teb + VIBEOS_TEB_STACK_LIMIT) == b + 0x6000u &&
                   vquery(b + 0x5000u, 0, sizeof(m), &m) == ST(VIBEOS_STATUS_SUCCESS) &&
                   m.protect == (VIBEOS_NT_PAGE_READWRITE | VIBEOS_NT_PAGE_GUARD) && m.region_size == 0x1000u,
               "the stack grows by a page: the limit moves, the guard with it, and no exception");
        why.addr = b + 0x5ff8u;
        expect(vibeos_nt_fault(kf_last_frame_mut(), &why) == 1, "at its end");
        rec = kf_last_frame()->other[0];
        expect(kf_peek(rec, &v, 4) == 0 && (uint32_t)v == 0xC00000FDu, "it is a stack overflow");
        /* WO-120: a guard put into the stack is its end from then on, and a
         * service told to write there grows it as the program would. */
        expect(vprotect(b + 0x6000u, 0x1000u, VIBEOS_NT_PAGE_READWRITE | VIBEOS_NT_PAGE_GUARD, &old) ==
                       ST(VIBEOS_STATUS_SUCCESS) &&
                   *(uint64_t *)kf_uptr(teb + VIBEOS_TEB_STACK_LIMIT) == b + 0x7000u,
               "a guard page made in the stack is where it ends");
        expect(nt(VIBEOS_NT_NR_NtQuerySystemTime, b + 0x6ff0u, 0, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
                   *(uint64_t *)kf_uptr(teb + VIBEOS_TEB_STACK_LIMIT) == b + 0x6000u &&
                   kf_peek(b + 0x6ff0u, &v, 8) == 0,
               "a service writes to the stack's next page, and the stack grows");
        expect(nt(VIBEOS_NT_NR_NtQuerySystemTime, b + 0x3ff0u, 0, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
                   vprotect(b + 0x3000u, 0x1000u, VIBEOS_NT_PAGE_READWRITE | VIBEOS_NT_PAGE_GUARD, &old) ==
                       ST(VIBEOS_STATUS_SUCCESS) &&
                   nt(VIBEOS_NT_NR_NtQuerySystemTime, b + 0x3ff0u, 0, 0, 0, 0) ==
                       ST(VIBEOS_STATUS_ACCESS_VIOLATION),
               "a guard page that is not the stack's stops a service");
        (void)ks_gs_set(me, was_gs);
        x = b + 0x4000u;
        xs = 0x4000u;
        (void)vfree(&x, &xs, VIBEOS_NT_MEM_DECOMMIT);
        (void)vprotect(b + 0x3000u, 0x1000u, VIBEOS_NT_PAGE_READWRITE | VIBEOS_NT_PAGE_GUARD, &old);
        /* WO-010: a step's context has no trap flag left, and one put there is kept. */
        why.trapno = 1u;
        why.addr = 0;
        kf_next_sp(sp);
        (void)nt(VIBEOS_NT_NR_NtTestAlert, 0, 0, 0, 0, 0);
        kf_last_frame_mut()->flags |= 0x100u;
        expect(vibeos_nt_fault(kf_last_frame_mut(), &why) == 1 && (kf_last_frame()->flags & 0x100u) == 0u &&
                   kf_peek(kf_last_frame()->arg2 + 0x44u, &v, 4) == 0 && ((uint32_t)v & 0x100u) == 0u,
               "a single step is delivered with the trap flag taken off");
        v = (uint32_t)v | 0x100u;
        rec = kf_last_frame()->arg2;
        (void)kf_poke(rec + 0x44u, &v, 4);
        kf_next_sp(kf_last_frame()->sp);
        (void)nt(VIBEOS_NT_NR_NtContinue, rec, 0, 0, 0, 0);
        expect((kf_last_frame()->flags & 0x100u) != 0u, "and a handler that puts it back steps again");
    }
    expect(vprotect(b + 0x1000u, 0x2000u, VIBEOS_NT_PAGE_READWRITE, &old) ==
               ST(VIBEOS_STATUS_NOT_COMMITTED) && old == 0xEEEEu,
           "a range with a reserved page in it is not protected, and nothing is written");
    expect(vprotect(a + 0x20000000u, 0x1000u, VIBEOS_NT_PAGE_READWRITE, &old) ==
               ST(VIBEOS_STATUS_CONFLICTING_ADDRESSES) &&
               vprotect(a, 0x1000u, 0x6u, &old) == ST(VIBEOS_STATUS_INVALID_PAGE_PROTECTION),
           "free memory, and a protection that is two");
    expect(vprotect(a + 0x2000u, 0x10000u, VIBEOS_NT_PAGE_READONLY, &old) ==
               ST(VIBEOS_STATUS_CONFLICTING_ADDRESSES),
           "a range running out of its allocation is refused");

    /* A decommit to the end, said from inside the allocation, is refused;
     * one of two bytes takes the pages they fall in (Wine's ntdll:virtual). */
    x = b + 0x1001u;
    xs = 0;
    expect(vfree(&x, &xs, VIBEOS_NT_MEM_DECOMMIT) == ST(VIBEOS_STATUS_FREE_VM_NOT_AT_BASE) &&
               x == b + 0x1001u && xs == 0u,
           "a decommit of size zero not at the base's page, and nothing written back");
    x = b + 0xffeu;
    xs = 0;
    expect(vfree(&x, &xs, VIBEOS_NT_MEM_DECOMMIT) == ST(VIBEOS_STATUS_SUCCESS) && x == b &&
               xs == 0u && kf_peek(b + 0x3000u, &y, 1) != 0 &&
               vquery(b, 0, sizeof(m), &m) == ST(VIBEOS_STATUS_SUCCESS) &&
               m.state == VIBEOS_NT_MEM_RESERVE && m.region_size == 0x10000u,
           "one from the base's page decommits the whole allocation and says size zero");
    /* Decommit: the pages go, the range stays reserved, and a commit again is
     * fresh zeros. */
    x = b + 0x2000u;
    xs = 0x1000u;
    expect(vfree(&x, &xs, VIBEOS_NT_MEM_DECOMMIT) == ST(VIBEOS_STATUS_SUCCESS) &&
               x == b + 0x2000u && xs == 0x1000u && kf_peek(b + 0x2000u, &y, 1) != 0 &&
               vquery(b + 0x2000u, 0, sizeof(m), &m) == ST(VIBEOS_STATUS_SUCCESS) &&
               m.state == VIBEOS_NT_MEM_RESERVE,
           "a decommit leaves the range reserved, with no access");
    x = b + 0x2000u;
    xs = 0x1000u;
    expect(valloc(&x, &xs, 0, VIBEOS_NT_MEM_COMMIT, VIBEOS_NT_PAGE_READWRITE) ==
               ST(VIBEOS_STATUS_SUCCESS) && kf_peek(b + 0x2000u, &y, 1) == 0 && y == 0,
           "committed again, the page is zeros - not what was written before");

    /* Release: the whole allocation, by its base. */
    x = b + 0x1000u;
    xs = 0;
    expect(vfree(&x, &xs, VIBEOS_NT_MEM_RELEASE) == ST(VIBEOS_STATUS_FREE_VM_NOT_AT_BASE),
           "a release not at the allocation's base");
    x = b + 0xF000u;
    xs = 0x2000u;
    expect(vfree(&x, &xs, VIBEOS_NT_MEM_RELEASE) == ST(VIBEOS_STATUS_UNABLE_TO_FREE_VM) &&
               x == b + 0xF000u && xs == 0x2000u,
           "a release running past the allocation, and nothing written back");
    x = b;
    xs = 0;
    expect(vfree(&x, &xs, 0u) == ST(VIBEOS_STATUS_INVALID_PARAMETER_4) &&
               vfree(&x, &xs, VIBEOS_NT_MEM_RELEASE | VIBEOS_NT_MEM_DECOMMIT) ==
               ST(VIBEOS_STATUS_INVALID_PARAMETER_4),
           "a free type that is neither, or both");
    expect(vfree(&x, &xs, VIBEOS_NT_MEM_RELEASE) == ST(VIBEOS_STATUS_SUCCESS) && x == b &&
               xs == 0x10000u && kf_peek(b + 0x2000u, &y, 1) != 0,
           "released whole, by its base: the size is the allocation's");
    expect(vquery(b + 0x4000u, 0, sizeof(m), &m) == ST(VIBEOS_STATUS_SUCCESS) &&
               m.state == VIBEOS_NT_MEM_FREE && m.protect == VIBEOS_NT_PAGE_NOACCESS &&
               m.allocation_base == 0u && m.base_address == b + 0x4000u &&
               m.region_size == 0x2C000u,
           "free memory runs to the next region");
    x = b;
    xs = 0;
    expect(vfree(&x, &xs, VIBEOS_NT_MEM_RELEASE) == ST(VIBEOS_STATUS_MEMORY_NOT_ALLOCATED),
           "released twice: nothing is allocated there");

    expect(vquery(a, 1u, sizeof(m), &m) == ST(VIBEOS_STATUS_INVALID_INFO_CLASS) &&
               vquery(a, 0, sizeof(m) - 1u, &m) == ST(VIBEOS_STATUS_INFO_LENGTH_MISMATCH) &&
               vquery(ks_user_top(), 0, sizeof(m), &m) == ST(VIBEOS_STATUS_INVALID_PARAMETER),
           "a class not written, a short buffer, an address past user memory");
    expect(kf_uaccess_under_mm() == 0u,
           "no store into the program's memory under its own mm lock");
}

/* ---- NtAllocateVirtualMemoryEx and placeholders (W3 step 10) ------------------- */

/* The upper halves of the ULONGs on the stack are garbage, as a caller may
 * leave them: the service reads 32 bits of each. */
static long valloc_ex(uint64_t *base, uint64_t *size, uint32_t type, uint32_t prot,
                      uint64_t params, uint32_t count) {
    uint64_t b = kf_ualloc(8), s = kf_ualloc(8);
    uint64_t rest[3] = { 0xDEAD000000000000ull | prot, params,
                         0xBEEF000000000000ull | count };
    long r;

    *(uint64_t *)kf_uptr(b) = *base;
    *(uint64_t *)kf_uptr(s) = *size;
    kf_next_sp(stack_args(rest, 3));
    r = nt(VIBEOS_NT_NR_NtAllocateVirtualMemoryEx, VIBEOS_NT_CURRENT_PROCESS, b, s,
           0xFEED000000000000ull | type, 0);
    *base = *(uint64_t *)kf_uptr(b);
    *size = *(uint64_t *)kf_uptr(s);
    return r;
}

/* The size of the run NtQueryVirtualMemory reports from `va`, or 0. */
static uint64_t region_of(uint64_t va) {
    vibeos_nt_memory_basic_t m;

    return vquery(va, 0, sizeof(m), &m) == ST(VIBEOS_STATUS_SUCCESS) ? m.region_size : 0u;
}

/* One extended parameter of address requirements, in the program's memory. */
static uint64_t requirements(uint64_t lo, uint64_t hi, uint64_t align) {
    uint64_t p = kf_ualloc(sizeof(vibeos_nt_mem_ext_param_t));
    uint64_t a = kf_ualloc(sizeof(vibeos_nt_mem_address_requirements_t));
    vibeos_nt_mem_address_requirements_t *ar = kf_uptr(a);
    vibeos_nt_mem_ext_param_t *ep = kf_uptr(p);

    ar->lowest_starting_address = lo;
    ar->highest_ending_address = hi;
    ar->alignment = align;
    ep->type = VIBEOS_NT_MEM_EXT_ADDRESS_REQUIREMENTS | 0xAB00ull;   /* reserved bits ignored */
    ep->value = a;
    return p;
}

/* Wine 9.0's test_NtAllocateVirtualMemoryEx, the placeholder half, in its
 * order: what Windows 10 answers is what the test reads. */
static void t_placeholders(void) {
    const uint32_t rsv_ph = VIBEOS_NT_MEM_RESERVE | VIBEOS_NT_MEM_RESERVE_PLACEHOLDER;
    const uint32_t replace = VIBEOS_NT_MEM_RESERVE | VIBEOS_NT_MEM_REPLACE_PLACEHOLDER;
    const uint32_t preserve = VIBEOS_NT_MEM_RELEASE | VIBEOS_NT_MEM_PRESERVE_PLACEHOLDER;
    const uint32_t coalesce = VIBEOS_NT_MEM_RELEASE | VIBEOS_NT_MEM_COALESCE_PLACEHOLDERS;
    vibeos_nt_memory_basic_t m;
    uint64_t a, as, p1, p2, p3, s, x, xs, ep;
    uint8_t byte = 0xCC, y = 0;

    fresh(44);
    a = 0;
    as = 0x1000u;
    expect(valloc_ex(&a, &as, VIBEOS_NT_MEM_RESERVE | VIBEOS_NT_MEM_COMMIT,
                     VIBEOS_NT_PAGE_EXECUTE_READWRITE, 0, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
               a != 0u && as == 0x1000u,
           "Ex with no parameters is NtAllocateVirtualMemory");
    xs = 0;
    expect(vfree(&a, &xs, VIBEOS_NT_MEM_RELEASE) == ST(VIBEOS_STATUS_SUCCESS),
           "and gives back what that gives back");
    expect(valloc_ex(&a, &as, VIBEOS_NT_MEM_RESERVE | VIBEOS_NT_MEM_COMMIT,
                     VIBEOS_NT_PAGE_READWRITE, 0, 1) == ST(VIBEOS_STATUS_INVALID_PARAMETER),
           "a count with no parameters");
    {
        uint64_t bb = kf_ualloc(8), ss = kf_ualloc(8);
        uint64_t rest[3] = { VIBEOS_NT_PAGE_READWRITE, 0, 0 };

        *(uint64_t *)kf_uptr(ss) = 0x1000u;
        kf_next_sp(stack_args(rest, 3));
        expect(nt(VIBEOS_NT_NR_NtAllocateVirtualMemoryEx, 0, bb, ss,
                  VIBEOS_NT_MEM_RESERVE | VIBEOS_NT_MEM_COMMIT, 0) ==
                   ST(VIBEOS_STATUS_INVALID_HANDLE),
               "a null process handle");
    }

    /* A placeholder: only from Ex, only with no access. */
    a = 0;
    as = 0x10000u;
    expect(valloc(&a, &as, 0, rsv_ph, VIBEOS_NT_PAGE_NOACCESS) ==
               ST(VIBEOS_STATUS_INVALID_PARAMETER),
           "NtAllocateVirtualMemory knows no placeholders");
    expect(valloc_ex(&a, &as, rsv_ph, VIBEOS_NT_PAGE_READWRITE, 0, 0) ==
               ST(VIBEOS_STATUS_INVALID_PARAMETER),
           "a placeholder anybody may touch");
    expect(valloc_ex(&a, &as, rsv_ph, VIBEOS_NT_PAGE_NOACCESS, 0, 0) ==
               ST(VIBEOS_STATUS_SUCCESS) && a != 0u && (a & 0xFFFFu) == 0u && as == 0x10000u,
           "a placeholder reserved");
    expect(vquery(a, 0, sizeof(m), &m) == ST(VIBEOS_STATUS_SUCCESS) &&
               m.allocation_base == a && m.allocation_protect == VIBEOS_NT_PAGE_NOACCESS &&
               m.state == VIBEOS_NT_MEM_RESERVE && m.type == VIBEOS_NT_MEM_PRIVATE &&
               m.region_size == 0x10000u,
           "a placeholder is reserved private memory with no access, marks unreported");
    x = a;
    xs = 0x1000u;
    expect(valloc(&x, &xs, 0, VIBEOS_NT_MEM_COMMIT, VIBEOS_NT_PAGE_READWRITE) ==
               ST(VIBEOS_STATUS_CONFLICTING_ADDRESSES),
           "a placeholder is not committed by asking");

    /* Replaced, written, preserved, replaced again: zeros. */
    s = 0x10000u;
    expect(valloc_ex(&a, &s, replace | VIBEOS_NT_MEM_COMMIT, VIBEOS_NT_PAGE_READWRITE, 0, 0) ==
               ST(VIBEOS_STATUS_SUCCESS) && s == 0x10000u &&
               kf_poke(a + 0x5000u, &byte, 1) == 0,
           "a placeholder replaced by committed memory");
    expect(vfree(&a, &s, preserve) == ST(VIBEOS_STATUS_SUCCESS) && s == 0x10000u &&
               kf_peek(a + 0x5000u, &y, 1) != 0,
           "released into a placeholder: no access");
    s = 0x10000u;
    expect(valloc_ex(&a, &s, replace | VIBEOS_NT_MEM_COMMIT, VIBEOS_NT_PAGE_READONLY, 0, 0) ==
               ST(VIBEOS_STATUS_SUCCESS) && kf_peek(a + 0x5000u, &y, 1) == 0 && y == 0,
           "replaced again, the pages are fresh zeros");
    expect(vquery(a, 0, sizeof(m), &m) == ST(VIBEOS_STATUS_SUCCESS) &&
               m.allocation_protect == VIBEOS_NT_PAGE_READONLY &&
               m.state == VIBEOS_NT_MEM_COMMIT && m.type == VIBEOS_NT_MEM_PRIVATE &&
               m.region_size == 0x10000u,
           "a replaced placeholder is the allocation it was replaced by");
    expect(vfree(&a, &s, preserve) == ST(VIBEOS_STATUS_SUCCESS) &&
               vquery(a, 0, sizeof(m), &m) == ST(VIBEOS_STATUS_SUCCESS) &&
               m.allocation_protect == VIBEOS_NT_PAGE_NOACCESS &&
               m.state == VIBEOS_NT_MEM_RESERVE && m.region_size == 0x10000u,
           "and a placeholder again");
    expect(valloc_ex(&a, &s, rsv_ph, VIBEOS_NT_PAGE_NOACCESS, 0, 0) ==
               ST(VIBEOS_STATUS_CONFLICTING_ADDRESSES) &&
               valloc_ex(&a, &s, VIBEOS_NT_MEM_RESERVE, VIBEOS_NT_PAGE_NOACCESS, 0, 0) ==
               ST(VIBEOS_STATUS_CONFLICTING_ADDRESSES),
           "a reservation over a placeholder");
    xs = 0x1000u;
    expect(valloc_ex(&a, &xs, replace, VIBEOS_NT_PAGE_NOACCESS, 0, 0) ==
               ST(VIBEOS_STATUS_CONFLICTING_ADDRESSES),
           "a placeholder is replaced whole or not at all");
    xs = 0x10000u;
    expect(valloc_ex(&a, &xs, VIBEOS_NT_MEM_REPLACE_PLACEHOLDER, VIBEOS_NT_PAGE_READWRITE, 0, 0) ==
               ST(VIBEOS_STATUS_INVALID_PARAMETER) &&
               valloc_ex(&a, &xs, VIBEOS_NT_MEM_COMMIT | VIBEOS_NT_MEM_REPLACE_PLACEHOLDER,
                         VIBEOS_NT_PAGE_READWRITE, 0, 0) == ST(VIBEOS_STATUS_INVALID_PARAMETER),
           "a replacement that does not reserve");
    x = 0;
    xs = 0x10000u;
    expect(valloc_ex(&x, &xs, VIBEOS_NT_MEM_RESERVE, VIBEOS_NT_PAGE_NOACCESS, 0, 0) ==
               ST(VIBEOS_STATUS_SUCCESS) &&
               valloc_ex(&x, &xs, replace, VIBEOS_NT_PAGE_NOACCESS, 0, 0) ==
               ST(VIBEOS_STATUS_INVALID_PARAMETER),
           "a reservation is not a placeholder to replace");
    p1 = x;
    expect(vfree(&p1, &xs, preserve) == ST(VIBEOS_STATUS_CONFLICTING_ADDRESSES) &&
               xs == 0x10000u && vfree(&p1, &xs, VIBEOS_NT_MEM_RELEASE) == ST(VIBEOS_STATUS_SUCCESS),
           "nor released into one");

    /* Split in three, from the middle. */
    xs = 0x10000u;
    expect(vfree(&a, &xs, preserve) == ST(VIBEOS_STATUS_CONFLICTING_ADDRESSES),
           "a placeholder whole is not preserved into itself");
    p1 = a + 0x8000u;
    p2 = a + 0xC000u;
    s = 0x4000u;
    expect(vfree(&p1, &s, preserve) == ST(VIBEOS_STATUS_SUCCESS) && p1 == a + 0x8000u &&
               s == 0x4000u,
           "a placeholder split from the middle");
    expect(region_of(a) == 0x8000u && region_of(p1) == 0x4000u && region_of(p2) == 0x4000u &&
               vquery(p2, 0, sizeof(m), &m) == ST(VIBEOS_STATUS_SUCCESS) &&
               m.allocation_base == p2,
           "three placeholders, the one above based at itself");
    x = a;
    expect(vfree(&x, &s, VIBEOS_NT_MEM_RELEASE) == ST(VIBEOS_STATUS_SUCCESS) && x == a &&
               s == 0x4000u && vquery(a + 0x4000u, 0, sizeof(m), &m) == ST(VIBEOS_STATUS_SUCCESS) &&
               m.allocation_base == a + 0x4000u && m.state == VIBEOS_NT_MEM_RESERVE,
           "a release of the front of an allocation: the rest is based where it starts");
    expect(vfree(&p1, &s, VIBEOS_NT_MEM_RELEASE) == ST(VIBEOS_STATUS_SUCCESS) &&
               vfree(&p2, &s, VIBEOS_NT_MEM_RELEASE) == ST(VIBEOS_STATUS_SUCCESS) &&
               vquery(p2, 0, sizeof(m), &m) == ST(VIBEOS_STATUS_SUCCESS) &&
               m.state == VIBEOS_NT_MEM_FREE,
           "each released by its own base");
    x = a + 0x4000u;
    s = 0;
    expect(vfree(&x, &s, VIBEOS_NT_MEM_RELEASE) == ST(VIBEOS_STATUS_SUCCESS), "tidied");

    /* Split from the bottom, joined again. */
    a = 0;
    as = 0x10000u;
    expect(valloc_ex(&a, &as, rsv_ph, VIBEOS_NT_PAGE_NOACCESS, 0, 0) == ST(VIBEOS_STATUS_SUCCESS),
           "a second placeholder");
    s = 0;
    expect(vfree(&a, &s, preserve) == ST(VIBEOS_STATUS_INVALID_PARAMETER_3) && s == 0u,
           "preserved with no size");
    p1 = a;
    p2 = a + 0x4000u;
    p3 = a + 0x8000u;
    s = 0x4000u;
    expect(vfree(&p1, &s, preserve) == ST(VIBEOS_STATUS_SUCCESS) && p1 == a && s == 0x4000u &&
               vfree(&p2, &s, preserve) == ST(VIBEOS_STATUS_SUCCESS) &&
               region_of(p1) == 0x4000u && region_of(p2) == 0x4000u && region_of(p3) == 0x8000u,
           "split from the bottom, twice");
    expect(vfree(&p1, &s, coalesce) == ST(VIBEOS_STATUS_CONFLICTING_ADDRESSES),
           "one placeholder is not joined");
    xs = 0x10000u;
    expect(vfree(&p1, &xs, VIBEOS_NT_MEM_COALESCE_PLACEHOLDERS) ==
               ST(VIBEOS_STATUS_INVALID_PARAMETER_4),
           "joining without releasing");
    xs = 0x11000u;
    expect(vfree(&p1, &xs, coalesce) == ST(VIBEOS_STATUS_CONFLICTING_ADDRESSES), "joined past them");
    xs = 0xF000u;
    expect(vfree(&p1, &xs, coalesce) == ST(VIBEOS_STATUS_CONFLICTING_ADDRESSES), "joined short");
    x = a + 0x1000u;
    expect(vfree(&x, &xs, coalesce) == ST(VIBEOS_STATUS_CONFLICTING_ADDRESSES),
           "joined from inside one");
    xs = 0;
    expect(vfree(&p1, &xs, coalesce) == ST(VIBEOS_STATUS_INVALID_PARAMETER_3), "joined with no size");
    xs = 0x10000u;
    expect(vfree(&p1, &xs, VIBEOS_NT_MEM_RELEASE) == ST(VIBEOS_STATUS_UNABLE_TO_FREE_VM),
           "a release does not run on into the next placeholder");
    expect(vfree(&p1, &xs, coalesce) == ST(VIBEOS_STATUS_SUCCESS) && p1 == a && xs == 0x10000u &&
               region_of(a) == 0x10000u && vquery(p3, 0, sizeof(m), &m) == ST(VIBEOS_STATUS_SUCCESS) &&
               m.allocation_base == a,
           "three placeholders joined into one");
    s = 0x4000u;
    xs = 0xC000u;
    expect(vfree(&p1, &s, preserve) == ST(VIBEOS_STATUS_SUCCESS) &&
               valloc_ex(&p2, &xs, replace, VIBEOS_NT_PAGE_READWRITE, 0, 0) ==
               ST(VIBEOS_STATUS_SUCCESS),
           "split, and the upper part replaced by a reservation");
    xs = 0x10000u;
    expect(vfree(&p1, &xs, coalesce) == ST(VIBEOS_STATUS_CONFLICTING_ADDRESSES),
           "a placeholder is not joined to an allocation");
    x = p2 + 0x1000u;
    xs = 0x2000u;
    expect(valloc(&x, &xs, 0, VIBEOS_NT_MEM_COMMIT, VIBEOS_NT_PAGE_READWRITE) ==
               ST(VIBEOS_STATUS_SUCCESS) && kf_poke(p2 + 0x2000u, &byte, 1) == 0,
           "the replacement commits as any reservation does");
    xs = 0xC000u;
    expect(vfree(&p2, &xs, VIBEOS_NT_MEM_RELEASE) == ST(VIBEOS_STATUS_SUCCESS) && xs == 0xC000u &&
               vfree(&p1, &s, VIBEOS_NT_MEM_RELEASE) == ST(VIBEOS_STATUS_SUCCESS),
           "released, each");
    s = 0;
    expect(vfree(&p3, &s, VIBEOS_NT_MEM_RELEASE) == ST(VIBEOS_STATUS_MEMORY_NOT_ALLOCATED),
           "and nothing left");

    /* A release from the middle of an ordinary allocation, as Wine's
     * test_NtFreeVirtualMemory asks: the part above is an allocation of its
     * own, the part below keeps its base, both keep their pages. */
    a = 0;
    as = 0x10000u;
    expect(valloc(&a, &as, 0, VIBEOS_NT_MEM_RESERVE | VIBEOS_NT_MEM_COMMIT,
                  VIBEOS_NT_PAGE_READWRITE) == ST(VIBEOS_STATUS_SUCCESS) &&
               kf_poke(a + 0x2000u, &byte, 1) == 0,
           "an allocation to release a piece of");
    x = a + 0x1001u;
    xs = 0xFFFu;
    expect(vfree(&x, &xs, VIBEOS_NT_MEM_RELEASE) == ST(VIBEOS_STATUS_SUCCESS) &&
               x == a + 0x1000u && xs == 0x1000u && kf_peek(a + 0x1000u, &y, 1) != 0 &&
               kf_poke(a, &byte, 1) == 0 && kf_peek(a + 0x2000u, &y, 1) == 0 && y == byte,
           "a page released from the middle; the pages beside it stay");
    expect(vquery(a + 0x2000u, 0, sizeof(m), &m) == ST(VIBEOS_STATUS_SUCCESS) &&
               m.allocation_base == a + 0x2000u && m.region_size == 0xE000u &&
               region_of(a) == 0x1000u,
           "the part above is based at itself");
    x = a;
    xs = 0x10000u;
    expect(vfree(&x, &xs, VIBEOS_NT_MEM_RELEASE) == ST(VIBEOS_STATUS_UNABLE_TO_FREE_VM),
           "the part below ends where it does");
    x = a + 0x2000u;
    xs = 0;
    s = 0;
    expect(vfree(&x, &xs, VIBEOS_NT_MEM_RELEASE) == ST(VIBEOS_STATUS_SUCCESS) && xs == 0xE000u &&
               vfree(&a, &s, VIBEOS_NT_MEM_RELEASE) == ST(VIBEOS_STATUS_SUCCESS) && s == 0x1000u,
           "each released whole by its base");

    /* Extended parameters. */
    ep = requirements(0, 0, 0);
    a = 0;
    as = 0x1000u;
    expect(valloc_ex(&a, &as, VIBEOS_NT_MEM_RESERVE | VIBEOS_NT_MEM_COMMIT,
                     VIBEOS_NT_PAGE_READWRITE, ep, 1) == ST(VIBEOS_STATUS_SUCCESS),
           "address requirements of nothing");
    xs = 0;
    expect(vfree(&a, &xs, VIBEOS_NT_MEM_RELEASE) == ST(VIBEOS_STATUS_SUCCESS), "released");
    {
        uint64_t two = kf_ualloc(2u * sizeof(vibeos_nt_mem_ext_param_t));
        vibeos_nt_mem_ext_param_t *e = kf_uptr(two);

        memcpy(&e[0], kf_uptr(ep), sizeof(e[0]));
        memcpy(&e[1], kf_uptr(ep), sizeof(e[1]));
        a = 0;
        expect(valloc_ex(&a, &as, VIBEOS_NT_MEM_RESERVE, VIBEOS_NT_PAGE_READWRITE, two, 2) ==
                   ST(VIBEOS_STATUS_INVALID_PARAMETER),
               "a parameter given twice");
        e[0].type = 0;
        expect(valloc_ex(&a, &as, VIBEOS_NT_MEM_RESERVE, VIBEOS_NT_PAGE_READWRITE, two, 1) ==
                   ST(VIBEOS_STATUS_INVALID_PARAMETER),
               "a parameter of no type");
        e[0].type = VIBEOS_NT_MEM_EXT_MAX;
        expect(valloc_ex(&a, &as, VIBEOS_NT_MEM_RESERVE, VIBEOS_NT_PAGE_READWRITE, two, 1) ==
                   ST(VIBEOS_STATUS_INVALID_PARAMETER),
               "a parameter past the last type");
        e[0].type = VIBEOS_NT_MEM_EXT_ATTRIBUTE_FLAGS;
        e[0].value = 0;
        expect(valloc_ex(&a, &as, VIBEOS_NT_MEM_RESERVE, VIBEOS_NT_PAGE_READWRITE, two, 1) ==
                   ST(VIBEOS_STATUS_SUCCESS),
               "attribute flags of nothing");
        xs = 0;
        expect(vfree(&a, &xs, VIBEOS_NT_MEM_RELEASE) == ST(VIBEOS_STATUS_SUCCESS), "released");
        e[0].value = VIBEOS_NT_MEM_EXT_EC_CODE;
        a = 0;
        expect(valloc_ex(&a, &as, VIBEOS_NT_MEM_RESERVE, VIBEOS_NT_PAGE_READWRITE, two, 1) ==
                   ST(VIBEOS_STATUS_INVALID_PARAMETER),
               "ARM64EC code on a machine that is not ARM64");
    }
    a = 0;
    as = 0x10000u;
    expect(valloc_ex(&a, &as, VIBEOS_NT_MEM_RESERVE, VIBEOS_NT_PAGE_READWRITE,
                     requirements(0, 0x20001000u + 1u, 0), 1) == ST(VIBEOS_STATUS_INVALID_PARAMETER) &&
               valloc_ex(&a, &as, VIBEOS_NT_MEM_RESERVE, VIBEOS_NT_PAGE_READWRITE,
                         requirements(0, 0x20000800u - 1u, 0), 1) ==
               ST(VIBEOS_STATUS_INVALID_PARAMETER) &&
               valloc_ex(&a, &as, VIBEOS_NT_MEM_RESERVE, VIBEOS_NT_PAGE_READWRITE,
                         requirements(0, VIBEOS_NT_MAX_USER_ADDRESS + 0x1000u, 0), 1) ==
               ST(VIBEOS_STATUS_INVALID_PARAMETER),
           "a ceiling not a page's end, or past the top");
    expect(valloc_ex(&a, &as, VIBEOS_NT_MEM_RESERVE, VIBEOS_NT_PAGE_READWRITE,
                     requirements(0, 0, 0x8000u), 1) == ST(VIBEOS_STATUS_INVALID_PARAMETER) &&
               valloc_ex(&a, &as, VIBEOS_NT_MEM_RESERVE, VIBEOS_NT_PAGE_READWRITE,
                         requirements(0, 0, 0x30000u), 1) == ST(VIBEOS_STATUS_INVALID_PARAMETER) &&
               valloc_ex(&a, &as, VIBEOS_NT_MEM_RESERVE, VIBEOS_NT_PAGE_READWRITE,
                         requirements(0x20001000u, 0, 0), 1) ==
               ST(VIBEOS_STATUS_INVALID_PARAMETER) &&
               valloc_ex(&a, &as, VIBEOS_NT_MEM_RESERVE, VIBEOS_NT_PAGE_READWRITE,
                         requirements(0x30000000u, 0x20000000u - 1u, 0), 1) ==
               ST(VIBEOS_STATUS_INVALID_PARAMETER),
           "an alignment under 64 KiB or not a power of two, a floor not at 64 KiB, "
           "a ceiling under the floor");
    expect(valloc_ex(&a, &as, VIBEOS_NT_MEM_RESERVE, VIBEOS_NT_PAGE_READWRITE,
                     requirements(0, VIBEOS_NT_MAX_USER_ADDRESS, 0x40000u), 1) ==
               ST(VIBEOS_STATUS_SUCCESS) && (a & 0x3FFFFu) == 0u,
           "placed at the alignment asked for, the top of user memory a valid ceiling");
    expect(valloc_ex(&a, &as, VIBEOS_NT_MEM_COMMIT, VIBEOS_NT_PAGE_READWRITE,
                     requirements(0, 0, 0x40000u), 1) == ST(VIBEOS_STATUS_INVALID_PARAMETER),
           "requirements with an address the caller names");
    x = a + 0x400000u;
    xs = 0x1000u;
    expect(valloc_ex(&x, &xs, VIBEOS_NT_MEM_RESERVE, VIBEOS_NT_PAGE_READWRITE, 0, 0) ==
               ST(VIBEOS_STATUS_SUCCESS),
           "something further up");
    p1 = 0;
    s = 0x10000u;
    expect(valloc_ex(&p1, &s, VIBEOS_NT_MEM_RESERVE, VIBEOS_NT_PAGE_READWRITE,
                     requirements(x, 0, 0), 1) == ST(VIBEOS_STATUS_SUCCESS) && p1 >= x + 0x10000u,
           "a floor: placed above it, past what is there");
    p2 = 0;
    expect(valloc_ex(&p2, &s, VIBEOS_NT_MEM_RESERVE, VIBEOS_NT_PAGE_READWRITE, 0, 0) ==
               ST(VIBEOS_STATUS_SUCCESS) && p2 < x,
           "and the arena below it still placed from");
    p3 = 0;
    expect(valloc_ex(&p3, &s, VIBEOS_NT_MEM_RESERVE, VIBEOS_NT_PAGE_READWRITE,
                     requirements(0, 0x00900000u - 1u, 0), 1) == ST(VIBEOS_STATUS_SUCCESS) &&
               p3 == 0x00400000u,
           "a ceiling below the arena: from the bottom of what there is under it (WO-001)");
    p2 = 0;
    expect(valloc_ex(&p2, &s, VIBEOS_NT_MEM_RESERVE, VIBEOS_NT_PAGE_READWRITE,
                     requirements(0, 0x00900000u - 1u, 0x40000u), 1) == ST(VIBEOS_STATUS_SUCCESS) &&
               p2 == 0x00440000u,
           "the next past the first, at the alignment asked for");
    p1 = 0;
    xs = 0x100000u;
    expect(valloc_ex(&p1, &xs, VIBEOS_NT_MEM_RESERVE, VIBEOS_NT_PAGE_READWRITE,
                     requirements(0, ks_mmap_base() + 0x7FFFFu, 0), 1) == ST(VIBEOS_STATUS_NO_MEMORY),
           "a ceiling inside the arena is kept to as well");
    expect(valloc(&p1, &xs, 11, VIBEOS_NT_MEM_RESERVE, VIBEOS_NT_PAGE_READWRITE) ==
               ST(VIBEOS_STATUS_NO_MEMORY),
           "ZeroBits that leave no room under the window");
    xs = 0x100000u;
    expect(valloc(&p1, &xs, 0x00400001u, VIBEOS_NT_MEM_RESERVE, VIBEOS_NT_PAGE_READWRITE) ==
               ST(VIBEOS_STATUS_SUCCESS) && p1 >= 0x00400000u && p1 + xs <= 0x00800000u && p1 > p2,
           "ZeroBits that are a mask, in the first gap that fits");
    a = p1;
    xs = 0x100000u;
    expect(vfree(&p1, &xs, VIBEOS_NT_MEM_RELEASE) == ST(VIBEOS_STATUS_SUCCESS) &&
               valloc(&p1, &xs, 0xFFFFFFFFu, VIBEOS_NT_MEM_RESERVE, VIBEOS_NT_PAGE_READWRITE) ==
                   ST(VIBEOS_STATUS_SUCCESS) && p1 == a,
           "and a place down there may be named");
    p1 = 0;
    xs = 0x800000u;
    expect(valloc(&p1, &xs, 3, VIBEOS_NT_MEM_RESERVE, VIBEOS_NT_PAGE_READWRITE) == ST(VIBEOS_STATUS_NO_MEMORY),
           "and more than is left there is no memory");
    xs = 0;
    expect(vfree(&a, &xs, VIBEOS_NT_MEM_RELEASE) == ST(VIBEOS_STATUS_SUCCESS), "the low range is given back");
    expect(kf_uaccess_under_mm() == 0u,
           "no store into the program's memory under its own mm lock");
}

/* ---- data sections (W3 step 5) ------------------------------------------------- */

static long sec_create(uint64_t *h, uint64_t oa, uint64_t size, uint32_t protect, uint32_t attributes,
                       uint64_t file) {
    uint64_t out = kf_ualloc(8), sz = 0;
    uint64_t rest[3] = { protect, attributes, file };
    long r;

    if (size != 0u) {
        sz = kf_ualloc(8);
        *(uint64_t *)kf_uptr(sz) = size;
    }
    kf_next_sp(stack_args(rest, 3));
    r = nt(VIBEOS_NT_NR_NtCreateSection, out, 0x000F001Fu, oa, sz, 0);
    *h = *(uint64_t *)kf_uptr(out);
    return r;
}

/* A view: at *base (0: anywhere), from `off` (all ones: no offset pointer),
 * *size bytes (0: to the end); the base and size it got come back. */
static long sec_map(uint64_t sec, uint64_t *base, uint64_t off, uint64_t *size, uint32_t protect) {
    uint64_t b = kf_ualloc(8), s = kf_ualloc(8), o = 0;
    uint64_t rest[6];
    long r;

    if (off != ~0ull) {
        o = kf_ualloc(8);
        *(uint64_t *)kf_uptr(o) = off;
    }
    rest[0] = 0;          /* CommitSize        */
    rest[1] = o;          /* SectionOffset     */
    rest[2] = s;          /* ViewSize          */
    rest[3] = 1;          /* InheritDisposition */
    rest[4] = 0;          /* AllocationType    */
    rest[5] = protect;    /* Win32Protect      */
    *(uint64_t *)kf_uptr(b) = *base;
    *(uint64_t *)kf_uptr(s) = *size;
    kf_next_sp(stack_args(rest, 6));
    r = nt(VIBEOS_NT_NR_NtMapViewOfSection, sec, VIBEOS_NT_CURRENT_PROCESS, b, 0, 0);
    *base = *(uint64_t *)kf_uptr(b);
    *size = *(uint64_t *)kf_uptr(s);
    return r;
}

/* NtMapViewOfSectionEx, into `process`. */
static long sec_map_ex(uint64_t sec, uint64_t process, uint64_t *base, uint64_t off, uint64_t *size, uint32_t type,
                       uint32_t protect, uint64_t params, uint32_t count) {
    uint64_t b = kf_ualloc(8), s = kf_ualloc(8), o = kf_ualloc(8);
    uint64_t rest[5] = { s, type, protect, params, count };
    long r;

    *(uint64_t *)kf_uptr(b) = *base;
    *(uint64_t *)kf_uptr(s) = *size;
    *(uint64_t *)kf_uptr(o) = off;
    kf_next_sp(stack_args(rest, 5));
    r = nt(VIBEOS_NT_NR_NtMapViewOfSectionEx, sec, process, b, o, 0);
    *base = *(uint64_t *)kf_uptr(b);
    *size = *(uint64_t *)kf_uptr(s);
    return r;
}

static long sec_unmap(uint64_t base) {
    return nt(VIBEOS_NT_NR_NtUnmapViewOfSection, VIBEOS_NT_CURRENT_PROCESS, base, 0, 0, 0);
}

static long sec_query(uint64_t sec, uint32_t cls, uint64_t len, vibeos_nt_section_basic_t *out) {
    uint64_t buf = kf_ualloc(32), got = kf_ualloc(8);
    uint64_t rest[1] = { got };
    long r;

    kf_next_sp(stack_args(rest, 1));
    r = nt(VIBEOS_NT_NR_NtQuerySection, sec, cls, buf, len, 0);
    memcpy(out, kf_uptr(buf), sizeof(*out));
    return r;
}

/* S7 step 3: WaitOnAddress's sleep. An alert sent before the wait is kept
 * for it - the wake that lands between a waiter's last look and its sleep -
 * and taken by it; a wait with none ends with its time. */
static void t_alert_by_thread_id(void) {
    uint64_t zero = kf_ualloc(8);

    fresh(63);
    *(int64_t *)kf_uptr(zero) = 0;
    expect(nt(VIBEOS_NT_NR_NtAlertThreadByThreadId, 63, 0, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS),
           "a thread is alerted by its id");
    expect(nt(VIBEOS_NT_NR_NtWaitForAlertByThreadId, 0, zero, 0, 0, 0) == ST(VIBEOS_STATUS_ALERTED),
           "an alert sent before the wait ends it at once");
    expect(nt(VIBEOS_NT_NR_NtWaitForAlertByThreadId, 0, zero, 0, 0, 0) == ST(VIBEOS_STATUS_TIMEOUT),
           "and is taken by it: the next wait has none");
    expect(nt(VIBEOS_NT_NR_NtAlertThreadByThreadId, 9999, 0, 0, 0, 0) == ST(VIBEOS_STATUS_INVALID_CID),
           "a thread that does not exist is refused");
    (void)kf_spawn(64, 64);   /* a thread of another process */
    expect(nt(VIBEOS_NT_NR_NtAlertThreadByThreadId, 64, 0, 0, 0, 0) == ST(VIBEOS_STATUS_ACCESS_DENIED),
           "and so is another process's thread (M-166)");
}

/* S7 step 3: an I/O completion port - posted to, removed from, in order, a
 * timeout when it is empty, and its queue given back when it closes. */
static void t_io_completion(void) {
    uint64_t hp = kf_ualloc(8), ents = kf_ualloc(32u * 4u), got = kf_ualloc(4), zero = kf_ualloc(8);
    uint64_t key = kf_ualloc(8), ctx = kf_ualloc(8), iosb = kf_ualloc(16), port, rest[2];
    const uint64_t *e = (const uint64_t *)kf_uptr(ents);
    uint64_t z1[1];
    uint32_t i, made = 0;

    fresh(61);
    *(int64_t *)kf_uptr(zero) = 0;
    z1[0] = zero;
    expect(nt(VIBEOS_NT_NR_NtCreateIoCompletion, hp, 0x001F0003u, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS),
           "a port is made");
    port = *(uint64_t *)kf_uptr(hp);
    rest[0] = 0x111;
    kf_next_sp(stack_args(rest, 1));
    expect(nt(VIBEOS_NT_NR_NtSetIoCompletion, port, 7, 0xC0DE, 0, 0) == ST(VIBEOS_STATUS_SUCCESS),
           "a completion is posted");
    rest[0] = 0x222;
    kf_next_sp(stack_args(rest, 1));
    (void)nt(VIBEOS_NT_NR_NtSetIoCompletion, port, 8, 0xBEEF, 0xC0000001u, 0);
    rest[0] = zero;
    rest[1] = 0;
    kf_next_sp(stack_args(rest, 2));
    expect(nt(VIBEOS_NT_NR_NtRemoveIoCompletionEx, port, ents, 4, got, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
               *(uint32_t *)kf_uptr(got) == 2u,
           "a remove takes every queued completion up to its count");
    expect(e[0] == 7u && e[1] == 0xC0DEu && e[2] == 0u && e[3] == 0x111u && e[4] == 8u &&
               e[5] == 0xBEEFu && e[6] == 0xC0000001u && e[7] == 0x222u,
           "in the order posted, each as key, context, status and count");
    kf_next_sp(stack_args(z1, 1));
    expect(nt(VIBEOS_NT_NR_NtRemoveIoCompletion, port, key, ctx, iosb, 0) == ST(VIBEOS_STATUS_TIMEOUT),
           "an empty port with a zero timeout says so at once");
    rest[0] = 5;
    kf_next_sp(stack_args(rest, 1));
    (void)nt(VIBEOS_NT_NR_NtSetIoCompletion, port, 9, 0x99, 0, 0);
    kf_next_sp(stack_args(z1, 1));
    expect(nt(VIBEOS_NT_NR_NtRemoveIoCompletion, port, key, ctx, iosb, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
               *(uint64_t *)kf_uptr(key) == 9u && *(uint64_t *)kf_uptr(ctx) == 0x99u &&
               ((uint64_t *)kf_uptr(iosb))[1] == 5u,
           "and the single remove takes one");
    /* #262: a completion the caller could not be given stays on the port. */
    rest[0] = 7;
    kf_next_sp(stack_args(rest, 1));
    (void)nt(VIBEOS_NT_NR_NtSetIoCompletion, port, 11, 0x77, 0, 0);
    kf_fault(ctx, 8);
    kf_next_sp(stack_args(z1, 1));
    expect(nt(VIBEOS_NT_NR_NtRemoveIoCompletion, port, key, ctx, iosb, 0) ==
               ST(VIBEOS_STATUS_ACCESS_VIOLATION),
           "a remove whose output faults says so");
    kf_fault(0, 0);
    kf_next_sp(stack_args(z1, 1));
    expect(nt(VIBEOS_NT_NR_NtRemoveIoCompletion, port, key, ctx, iosb, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
               *(uint64_t *)kf_uptr(key) == 11u && *(uint64_t *)kf_uptr(ctx) == 0x77u,
           "and the completion it could not deliver is still there for the next (#262)");
    expect(nt(VIBEOS_NT_NR_NtClose, port, 0, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS), "the port closes");
    /* A closed port's queue is free again: a process makes and closes many
     * more than its share, one at a time. */
    for (i = 0; i < 40u; i++) {
        if (nt(VIBEOS_NT_NR_NtCreateIoCompletion, hp, 0x001F0003u, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS)) {
            made++;
            (void)nt(VIBEOS_NT_NR_NtClose, *(uint64_t *)kf_uptr(hp), 0, 0, 0, 0);
        }
    }
    expect(made == 40u, "a closed port gives its queue back");
    for (i = 0, made = 0; i < 8u; i++) {
        made += nt(VIBEOS_NT_NR_NtCreateIoCompletion, hp, 0x001F0003u, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS);
    }
    expect(made == 4u, "and one process holds four at most");
    /* And a user, sixteen for all its processes (M-165): four processes of
     * one user held the machine's sixteen, and nobody else had a port. */
    {
        int root = ks_current(), p, k, users = 0;

        for (p = 0; p < 5; p++) {
            int s = kf_spawn(70 + p, 70 + p);

            if (ks_ps(s)) {
                ks_ps(s)->cred.euid = 1000;
            }
            kf_set_current(s);
            for (k = 0; k < 4; k++) {
                users += nt(VIBEOS_NT_NR_NtCreateIoCompletion, hp, 0x001F0003u, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS);
            }
        }
        expect(users == 16, "one user holds sixteen ports across its processes, and no more");
        kf_set_current(kf_spawn(80, 80));   /* another user's process: root's */
        expect(nt(VIBEOS_NT_NR_NtCreateIoCompletion, hp, 0x001F0003u, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS),
               "and the machine still has ports for others");
        kf_set_current(root);
    }
}

/* Wine 9.0's test_NtMapViewOfSectionEx, and what it does not ask: the view is
 * another process's, of the same memory, and goes when that process is told. */
static void t_section_ex(void) {
    const uint64_t here = VIBEOS_NT_CURRENT_PROCESS;
    uint64_t cid = kf_ualloc(16), out = kf_ualloc(8), two = kf_ualloc(32), sec, h, ro, b = 0, z, x, far = 0;
    vibeos_nt_mem_ext_param_t *p2 = kf_uptr(two);
    int me = fresh(48), other = kf_spawn(49, 49);
    uint8_t q = 'E', w = 'W', y = 0;

    expect(sec_create(&sec, 0, 0x40000u, VIBEOS_NT_PAGE_READWRITE, 0x08000000u, 0) == ST(VIBEOS_STATUS_SUCCESS),
           "a section of memory");
    z = 0x1000u;
    expect(sec_map_ex(sec, 0, &b, 0, &z, 0, VIBEOS_NT_PAGE_READWRITE, 0, 0) == ST(VIBEOS_STATUS_INVALID_HANDLE),
           "into no process");
    expect(sec_map_ex(sec, here, &b, 0, &z, 0, VIBEOS_NT_PAGE_READWRITE, 0, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
               b != 0u && (b & 0xFFFFu) == 0u && z == 0x1000u && kf_poke(b + 5u, &q, 1) == 0,
           "a page of it, at 64 KiB");
    x = b;
    z = 0;
    expect(sec_map_ex(sec, here, &x, 0, &z, 0, VIBEOS_NT_PAGE_READWRITE, 0, 0) ==
               ST(VIBEOS_STATUS_CONFLICTING_ADDRESSES) &&
               sec_map_ex(sec, here, &x, 1, &z, 0, VIBEOS_NT_PAGE_READWRITE, 0, 0) ==
                   ST(VIBEOS_STATUS_MAPPED_ALIGNMENT) &&
               (x = b + 0x1000u, sec_map_ex(sec, here, &x, 0, &z, 0, VIBEOS_NT_PAGE_READWRITE, 0, 0)) ==
                   ST(VIBEOS_STATUS_MAPPED_ALIGNMENT) &&
               sec_map_ex(sec, here, &x, 0, &z, 0x40000000u, VIBEOS_NT_PAGE_READWRITE, 0, 0) ==
                   ST(VIBEOS_STATUS_INVALID_PARAMETER),
           "where something is, at an odd offset or address, and rounded to a page");
    x = 0;
    z = 0x40000u;
    expect(sec_map_ex(sec, here, &x, 0, &z, 0, VIBEOS_NT_PAGE_READWRITE, requirements(0, 0x00900000u - 1u, 0), 1) ==
               ST(VIBEOS_STATUS_SUCCESS) && x != 0u && x + z <= 0x00900000u && kf_peek(x + 5u, &y, 1) == 0 && y == 'E',
           "under a ceiling, the whole of it");
    expect(sec_map_ex(sec, here, &x, 0, &z, 0, VIBEOS_NT_PAGE_READWRITE, requirements(0, 0x00900000u - 1u, 0), 1) ==
               ST(VIBEOS_STATUS_INVALID_PARAMETER) && sec_unmap(x) == ST(VIBEOS_STATUS_SUCCESS),
           "but not with an address named too");
    p2[0] = p2[1] = *(vibeos_nt_mem_ext_param_t *)kf_uptr(requirements(0, 0, 0));
    x = 0;
    expect(sec_map_ex(sec, here, &x, 0, &z, 0, VIBEOS_NT_PAGE_READWRITE, two, 2) == ST(VIBEOS_STATUS_INVALID_PARAMETER),
           "one kind of parameter twice");

    ((uint64_t *)kf_uptr(cid))[0] = 49u;
    ((uint64_t *)kf_uptr(cid))[1] = 0u;
    (void)nt(VIBEOS_NT_NR_NtOpenProcess, out, 0x0008u, 0, cid, 0);
    h = *(uint64_t *)kf_uptr(out);
    (void)nt(VIBEOS_NT_NR_NtOpenProcess, out, 0x0010u, 0, cid, 0);
    ro = *(uint64_t *)kf_uptr(out);
    z = 0x1000u;
    expect(sec_map_ex(sec, ro, &far, 0, &z, 0, VIBEOS_NT_PAGE_READWRITE, 0, 0) == ST(VIBEOS_STATUS_ACCESS_DENIED),
           "into a process through a handle that may only read it");
    x = 0;
    expect(sec_map_ex(sec, here, &x, 0, &z, 0, VIBEOS_NT_PAGE_READWRITE, requirements(0, 0, 0x10000u), 1) ==
               ST(VIBEOS_STATUS_INVALID_PARAMETER),
           "a view is not asked for at an alignment");
    /* A file's bytes, in a process that did not open it. */
    {
        uint64_t fh = 0, sf = 0;

        kf_fs_add("/win", 0, 0, 1);
        kf_fs_add("/win/view.txt", "a view", 6, 0);
        expect(open_file(&fh, 0x00120089u, "\\??\\C:\\win\\view.txt") == ST(VIBEOS_STATUS_SUCCESS) &&
                   sec_create(&sf, 0, 0, VIBEOS_NT_PAGE_READONLY, 0x08000000u, fh) == ST(VIBEOS_STATUS_SUCCESS) &&
                   (z = 0, sec_map_ex(sf, h, &far, 0, &z, 0, VIBEOS_NT_PAGE_READONLY, 0, 0)) ==
                       ST(VIBEOS_STATUS_SUCCESS) && z == 0x1000u,
               "a file's view in another process");
        kf_set_current(other);
        y = 1;
        expect(kf_peek(far + 5u, &y, 1) == 0 && y == 'w' && kf_peek(far + 6u, &y, 1) == 0 && y == 0 &&
                   kf_poke(far, &w, 1) != 0,
               "read there, zeros after it, and not written");
        kf_set_current(me);
        expect(nt(VIBEOS_NT_NR_NtUnmapViewOfSection, h, far, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS), "and unmapped");
        far = 0;
        z = 0x1000u;
    }
    expect(sec_map_ex(sec, h, &far, 0, &z, 0, VIBEOS_NT_PAGE_WRITECOPY, 0, 0) == ST(VIBEOS_STATUS_SUCCESS),
           "a copy-on-write view in another process");
    kf_set_current(other);
    y = 0;
    expect(kf_peek(far + 5u, &y, 1) == 0 && y == 'E' && kf_poke(far + 5u, &w, 1) == 0, "where it is read and stored");
    kf_set_current(me);
    expect(kf_peek(b + 5u, &y, 1) == 0 && y == 'E' &&
               nt(VIBEOS_NT_NR_NtUnmapViewOfSection, h, far, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS),
           "and the store is that process's alone");
    far = 0;
    expect(sec_map_ex(sec, h, &far, 0, &z, 0, VIBEOS_NT_PAGE_READWRITE, 0, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
               vibeos_vma_find(&ks_ps(other)->mm->vmas, far) != 0,
           "a view in another process");
    kf_set_current(other);
    y = 0;
    expect(kf_peek(far + 5u, &y, 1) == 0 && y == 'E' && (q = 'F', kf_poke(far + 6u, &q, 1)) == 0,
           "which reads what was stored here");
    kf_set_current(me);
    expect(kf_peek(b + 6u, &y, 1) == 0 && y == 'F', "and whose stores come back");
    expect(nt(VIBEOS_NT_NR_NtUnmapViewOfSection, ro, far, 0, 0, 0) == ST(VIBEOS_STATUS_ACCESS_DENIED) &&
               nt(VIBEOS_NT_NR_NtUnmapViewOfSection, h, far, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
               vibeos_vma_find(&ks_ps(other)->mm->vmas, far) == 0 &&
               vibeos_vma_find(&ks_ps(me)->mm->vmas, b) != 0,
           "unmapped there and not here");
    expect(g_kf_aspace_pins == 0, "and no address space is still held");
}

int nt_guard_touched(uint64_t addr);   /* what the machine's fault asks first; 2: touch it again */

static void t_data_sections(void) {
    vibeos_nt_section_basic_t sb;
    vibeos_nt_memory_basic_t m;
    uint64_t s1, s2, s3, fh, b1 = 0, z1 = 0, b2 = 0, z2 = 0, b3 = 0, z3 = 0, bx, zx, x, xs;
    uint8_t q = 'Q', w = 'W', y = 0;
    char text[12];

    fresh(44);
    /* Memory alone, named: two views of it are one memory. */
    expect(sec_create(&s1, oattr("\\BaseNamedObjects\\vibesec", 0), 0x5000u,
                      VIBEOS_NT_PAGE_READWRITE, 0x08000000u, 0) == ST(VIBEOS_STATUS_SUCCESS),
           "a section of memory alone, named, five pages");
    expect(sec_map(s1, &b1, ~0ull, &z1, VIBEOS_NT_PAGE_READWRITE) == ST(VIBEOS_STATUS_SUCCESS) &&
               sec_map(s1, &b2, 0, &z2, VIBEOS_NT_PAGE_READWRITE) == ST(VIBEOS_STATUS_SUCCESS) &&
               b1 != b2 && (b1 & 0xFFFFu) == 0u && (b2 & 0xFFFFu) == 0u && z1 == 0x5000u && z2 == 0x5000u,
           "two views, at 64 KiB, the whole section each");
    expect(kf_peek(b1 + 0x4FFFu, &y, 1) == 0 && y == 0 && kf_poke(b1 + 0x1234u, &q, 1) == 0 &&
               kf_peek(b2 + 0x1234u, &y, 1) == 0 && y == 'Q',
           "zeros to begin with, and a store through one view is in the other");
    expect(kf_poke(b1 + 0x5000u, &q, 1) != 0, "and nothing past the section's last page");
    expect(vquery(b2 + 0x10u, 0, sizeof(m), &m) == ST(VIBEOS_STATUS_SUCCESS) && m.base_address == b2 &&
               m.allocation_base == b2 && m.type == VIBEOS_NT_MEM_MAPPED &&
               m.state == VIBEOS_NT_MEM_COMMIT && m.protect == VIBEOS_NT_PAGE_READWRITE &&
               m.region_size == 0x5000u,
           "a view is an allocation of its own, mapped memory");
    {
        uint64_t sn = 0, bn = 0, zn = 0, one = 0x1000u;

        expect(sec_create(&sn, 0, 0x2000u, VIBEOS_NT_PAGE_READWRITE, 0x18000000u /* COMMIT, NOCACHE */, 0) ==
                       ST(VIBEOS_STATUS_SUCCESS) &&
                   sec_map(sn, &bn, 0, &zn, VIBEOS_NT_PAGE_READWRITE) == ST(VIBEOS_STATUS_SUCCESS) &&
                   vquery(bn, 0, sizeof(m), &m) == ST(VIBEOS_STATUS_SUCCESS) && m.protect == 0x204u &&
                   m.allocation_protect == 0x204u &&
                   valloc(&bn, &one, 0, VIBEOS_NT_MEM_COMMIT, VIBEOS_NT_PAGE_READONLY) ==
                       ST(VIBEOS_STATUS_SUCCESS) &&
                   vquery(bn, 0, sizeof(m), &m) == ST(VIBEOS_STATUS_SUCCESS) && m.protect == 0x202u &&
                   m.region_size == 0x1000u && m.allocation_protect == 0x204u,
               "a section not to be cached: its views say so, whatever they are made");
    }

    /* What a section may be said to be (kernel32:virtual, WO-077). */
    {
        static const uint32_t bad[] = { 0u, 0x0C000000u, 0x10000000u, 0x40000000u, 0x08800000u, 0x88000000u,
                                        0x09000000u, 0x41000000u };
        uint32_t i, wrong = 0;

        for (i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
            uint64_t sx = 0;

            wrong += sec_create(&sx, 0, 0x1000u, VIBEOS_NT_PAGE_READWRITE, bad[i], 0) !=
                     ST(VIBEOS_STATUS_INVALID_PARAMETER_6);
        }
        expect(wrong == 0u, "a section neither reserved nor committed, both, a file by its caller's word, large pages");
    }

    /* Memory only reserved is the section's to commit, for every view of it
     * (WO-077). */
    {
        uint64_t sr = 0, r1 = 0, r2 = 0, r3 = 0, n1 = 0, n2 = 0, n3 = 0, at, len = 0x2000u;
        uint32_t old = 0;

        expect(sec_create(&sr, 0, 0x8000u, VIBEOS_NT_PAGE_READWRITE, 0x04000000u, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
                   sec_map(sr, &r1, ~0ull, &n1, VIBEOS_NT_PAGE_READWRITE) == ST(VIBEOS_STATUS_SUCCESS) &&
                   sec_map(sr, &r2, ~0ull, &n2, VIBEOS_NT_PAGE_READWRITE) == ST(VIBEOS_STATUS_SUCCESS) &&
                   vquery(r1, 0, sizeof(m), &m) == ST(VIBEOS_STATUS_SUCCESS) && m.state == VIBEOS_NT_MEM_RESERVE &&
                   m.region_size == 0x8000u && m.protect == 0u && m.type == VIBEOS_NT_MEM_MAPPED &&
                   m.allocation_protect == VIBEOS_NT_PAGE_READWRITE && kf_poke(r1, &q, 1) != 0 &&
                   nt_guard_touched(r1) == 0,
               "a view of memory reserved has nothing in it to touch");
        at = r1 + 0x1000u;
        expect(valloc(&at, &len, 0, VIBEOS_NT_MEM_COMMIT, VIBEOS_NT_PAGE_READONLY) == ST(VIBEOS_STATUS_SUCCESS) &&
                   vquery(at, 0, sizeof(m), &m) == ST(VIBEOS_STATUS_SUCCESS) && m.state == VIBEOS_NT_MEM_COMMIT &&
                   m.region_size == 0x2000u && m.protect == VIBEOS_NT_PAGE_READONLY &&
                   vquery(r1, 0, sizeof(m), &m) == ST(VIBEOS_STATUS_SUCCESS) && m.region_size == 0x1000u &&
                   vquery(r2 + 0x1000u, 0, sizeof(m), &m) == ST(VIBEOS_STATUS_SUCCESS) &&
                   m.state == VIBEOS_NT_MEM_COMMIT && m.region_size == 0x2000u &&
                   m.protect == VIBEOS_NT_PAGE_READWRITE && m.type == VIBEOS_NT_MEM_MAPPED &&
                   vquery(r2 + 0x3000u, 0, sizeof(m), &m) == ST(VIBEOS_STATUS_SUCCESS) &&
                   m.state == VIBEOS_NT_MEM_RESERVE && m.region_size == 0x5000u,
               "pages committed in one view are committed in the other, as that one was mapped");
        expect(kf_poke(r2 + 0x1000u, &q, 1) == 0 && kf_peek(r1 + 0x1000u, &y, 1) == 0 && y == 'Q',
               "and are the same pages");
        at = r1 + 0x5000u;
        len = 0x1000u;
        expect(valloc(&at, &len, 0, VIBEOS_NT_MEM_COMMIT, VIBEOS_NT_PAGE_READWRITE) == ST(VIBEOS_STATUS_SUCCESS) &&
                   kf_poke(at, &w, 1) == 0 && kf_peek(r2 + 0x5000u, &y, 1) != 0 &&
                   nt_guard_touched(r2 + 0x5000u) == 2 && kf_peek(r2 + 0x5000u, &y, 1) == 0 && y == 'W' &&
                   nt_guard_touched(r2 + 0x6000u) == 0,
               "a touch through the other finds them, and no more than them");
        at = r1 + 0x6000u;
        expect(valloc(&at, &len, 0, VIBEOS_NT_MEM_COMMIT, VIBEOS_NT_PAGE_READWRITE) == ST(VIBEOS_STATUS_SUCCESS) &&
                   vprotect(r2 + 0x6000u, 0x1000u, VIBEOS_NT_PAGE_READONLY, &old) == ST(VIBEOS_STATUS_SUCCESS) &&
                   old == VIBEOS_NT_PAGE_READWRITE &&
                   vprotect(r2 + 0x7000u, 0x1000u, VIBEOS_NT_PAGE_READONLY, &old) == ST(VIBEOS_STATUS_NOT_COMMITTED),
               "so does a protection asked for, and what is not committed has none");
        expect(sec_unmap(r1) == ST(VIBEOS_STATUS_SUCCESS) && sec_unmap(r2) == ST(VIBEOS_STATUS_SUCCESS) &&
                   sec_map(sr, &r3, ~0ull, &n3, VIBEOS_NT_PAGE_READWRITE) == ST(VIBEOS_STATUS_SUCCESS) &&
                   vquery(r3 + 0x5000u, 0, sizeof(m), &m) == ST(VIBEOS_STATUS_SUCCESS) &&
                   m.state == VIBEOS_NT_MEM_COMMIT && kf_peek(r3 + 0x5000u, &y, 1) == 0 && y == 'W' &&
                   sec_unmap(r3) == ST(VIBEOS_STATUS_SUCCESS) && nt(VIBEOS_NT_NR_NtClose, sr, 0, 0, 0, 0) ==
                   ST(VIBEOS_STATUS_SUCCESS) && vibeos_umem_mapped_sweep(ks_ps(ks_current())->mm) == 0u,
               "the section keeps them when its views have gone, and nothing keeps the section");
    }

    /* Copy-on-write: the process's own copy, which nobody else sees. */
    expect(sec_map(s1, &b3, ~0ull, &z3, VIBEOS_NT_PAGE_WRITECOPY) == ST(VIBEOS_STATUS_SUCCESS) &&
               kf_peek(b3 + 0x1234u, &y, 1) == 0 && y == 'Q' && kf_poke(b3 + 0x1234u, &w, 1) == 0 &&
               kf_peek(b1 + 0x1234u, &y, 1) == 0 && y == 'Q' &&
               kf_peek(b3 + 0x1234u, &y, 1) == 0 && y == 'W',
           "a copy-on-write view starts with the section's bytes and keeps its stores");

    /* A view that writes the section, made one that copies and back. */
    {
        uint32_t old = 0;

        expect(vprotect(b2 + 0x3000u, 0x2000u, VIBEOS_NT_PAGE_WRITECOPY, &old) == ST(VIBEOS_STATUS_SUCCESS) &&
                   kf_poke(b2 + 0x4000u, &w, 1) == 0 && kf_peek(b1 + 0x4000u, &y, 1) == 0 && y == 0 &&
                   vprotect(b2 + 0x3000u, 0x2000u, VIBEOS_NT_PAGE_READWRITE, &old) == ST(VIBEOS_STATUS_SUCCESS) &&
                   kf_poke(b2 + 0x3000u, &w, 1) == 0 && kf_peek(b1 + 0x3000u, &y, 1) == 0 && y == 'W',
               "copying undone: a page not written is the section's again");
    }
    x = b3;
    xs = 0x1000u;
    expect(valloc(&x, &xs, 0, VIBEOS_NT_MEM_COMMIT, VIBEOS_NT_PAGE_WRITECOPY) == ST(VIBEOS_STATUS_SUCCESS),
           "and of memory alone it may be committed again, as it was");
    /* Opened to be written only: FILE_MAP_WRITE's handle. */
    {
        uint64_t out = kf_ualloc(8), bo = 0, zo = 0, only;

        (void)nt(VIBEOS_NT_NR_NtOpenSection, out, 0x0002u /* SECTION_MAP_WRITE */,
                 oattr("\\BaseNamedObjects\\vibesec", 0), 0, 0);
        only = *(uint64_t *)kf_uptr(out);
        expect(sec_map(only, &bo, ~0ull, &zo, VIBEOS_NT_PAGE_READONLY) == ST(VIBEOS_STATUS_ACCESS_DENIED) &&
                   sec_map(only, &bo, ~0ull, &zo, VIBEOS_NT_PAGE_READWRITE) == ST(VIBEOS_STATUS_SUCCESS) &&
                   sec_unmap(bo) == ST(VIBEOS_STATUS_SUCCESS),
               "a handle with SECTION_MAP_WRITE alone maps a writable view, and no other (WO-077)");
    }

    /* Opened by its name: the same memory. */
    {
        uint64_t out = kf_ualloc(8), bo = 0, zo = 0;

        expect(nt(VIBEOS_NT_NR_NtOpenSection, out, 0x0004u /* SECTION_MAP_READ */,
                  oattr("\\BaseNamedObjects\\vibesec", 0), 0, 0) == ST(VIBEOS_STATUS_SUCCESS),
               "NtOpenSection finds it by its name");
        s2 = *(uint64_t *)kf_uptr(out);
        expect(sec_map(s2, &bo, ~0ull, &zo, VIBEOS_NT_PAGE_READONLY) == ST(VIBEOS_STATUS_SUCCESS) &&
                   kf_peek(bo + 0x1234u, &y, 1) == 0 && y == 'Q' && kf_poke(bo, &q, 1) != 0,
               "a read-only view through it: the same bytes, and no store");
        expect((vibeos_vma_find(&ks_ps(ks_current())->mm->vmas, bo)->prot & VIBEOS_PROT_NOWRITE) != 0,
               "and its region says it may never have one (H-033)");
        bx = 0;
        zx = 0;
        expect(sec_map(s2, &bx, ~0ull, &zx, VIBEOS_NT_PAGE_READWRITE) == ST(VIBEOS_STATUS_ACCESS_DENIED),
               "a handle with SECTION_MAP_READ alone maps no writable view");
        {
            uint32_t old = 0;

            expect(vprotect(bo, 0x1000u, VIBEOS_NT_PAGE_READWRITE, &old) == ST(VIBEOS_STATUS_SECTION_PROTECTION) &&
                       vprotect(bo, 0x1000u, VIBEOS_NT_PAGE_EXECUTE_READ, &old) == ST(VIBEOS_STATUS_SECTION_PROTECTION),
                   "a view is given no more than it was mapped with");
            /* A store that copies is no store into the section (WO-077). */
            expect(vprotect(bo, 0x3000u, VIBEOS_NT_PAGE_WRITECOPY, &old) == ST(VIBEOS_STATUS_SUCCESS) &&
                       old == VIBEOS_NT_PAGE_READONLY && kf_poke(b1 + 2u, &w, 1) == 0 &&
                       kf_peek(bo + 2u, &y, 1) == 0 && y == 'W',
                   "a read-only view may copy when it is written: until then the section's pages");
            expect(kf_poke(bo + 0x1000u, &q, 1) == 0 && kf_peek(bo + 0x1000u, &y, 1) == 0 && y == 'Q' &&
                       kf_peek(b1 + 0x1000u, &y, 1) == 0 && y == 0 && kf_peek(bo + 0x1234u, &y, 1) == 0 && y == 'Q',
                   "and its stores are its own (H-033's ceiling)");
            expect(vquery(bo, 0, sizeof(m), &m) == ST(VIBEOS_STATUS_SUCCESS) && m.region_size == 0x1000u &&
                       m.protect == VIBEOS_NT_PAGE_WRITECOPY &&
                       vquery(bo + 0x1000u, 0, sizeof(m), &m) == ST(VIBEOS_STATUS_SUCCESS) &&
                       m.region_size == 0x1000u && m.protect == VIBEOS_NT_PAGE_READWRITE &&
                       vquery(bo + 0x2000u, 0, sizeof(m), &m) == ST(VIBEOS_STATUS_SUCCESS) &&
                       m.region_size == 0x1000u && m.protect == VIBEOS_NT_PAGE_WRITECOPY,
                   "a page that was written says so, and it alone");
            expect(vprotect(bo + 0x1000u, 0x1000u, VIBEOS_NT_PAGE_READONLY, &old) == ST(VIBEOS_STATUS_SUCCESS) &&
                       old == VIBEOS_NT_PAGE_READWRITE &&
                       vprotect(bo + 0x1000u, 0x1000u, VIBEOS_NT_PAGE_WRITECOPY, &old) == ST(VIBEOS_STATUS_SUCCESS) &&
                       vquery(bo + 0x1000u, 0, sizeof(m), &m) == ST(VIBEOS_STATUS_SUCCESS) &&
                       m.protect == VIBEOS_NT_PAGE_READWRITE,
                   "copied once, it is the program's: asked to copy again it is written");
            expect(vprotect(bo, 0x3000u, VIBEOS_NT_PAGE_READONLY, &old) == ST(VIBEOS_STATUS_SUCCESS) &&
                       kf_poke(bo, &q, 1) != 0 && kf_poke(b1 + 2u, &q, 1) == 0 && kf_peek(bo + 2u, &y, 1) == 0 &&
                       y == 'Q',
                   "read-only again: what was not copied is the section's still");
        }
        expect(sec_unmap(bo) == ST(VIBEOS_STATUS_SUCCESS), "and the view goes");
    }

    /* What a view may not be. */
    bx = 0;
    zx = 0;
    expect(sec_map(s1, &bx, 0x1000u, &zx, VIBEOS_NT_PAGE_READWRITE) ==
               ST(VIBEOS_STATUS_MAPPED_ALIGNMENT), "an offset off 64 KiB");
    zx = 0x6000u;
    expect(sec_map(s1, &bx, 0, &zx, VIBEOS_NT_PAGE_READWRITE) == ST(VIBEOS_STATUS_INVALID_VIEW_SIZE),
           "a view longer than the section");
    bx = b1;
    zx = 0;
    expect(sec_map(s1, &bx, ~0ull, &zx, VIBEOS_NT_PAGE_READWRITE) ==
               ST(VIBEOS_STATUS_CONFLICTING_ADDRESSES), "at an address a view holds");
    bx = 0;
    expect(sec_map(s1, &bx, ~0ull, &zx, VIBEOS_NT_PAGE_EXECUTE_READ) ==
               ST(VIBEOS_STATUS_SECTION_PROTECTION), "executable, of a section that is not");

    expect(sec_query(s1, 0, sizeof(sb), &sb) == ST(VIBEOS_STATUS_SUCCESS) &&
               sb.attributes == 0x08000000u && sb.size == 0x5000u,
           "NtQuerySection: SEC_COMMIT, the size asked for");
    expect(sec_query(s1, 1, 64, &sb) == ST(VIBEOS_STATUS_SECTION_NOT_IMAGE) &&
               sec_query(s1, 1, 63, &sb) == ST(VIBEOS_STATUS_INFO_LENGTH_MISMATCH) &&
               sec_query(s1, 0, sizeof(sb) - 1u, &sb) == ST(VIBEOS_STATUS_INFO_LENGTH_MISMATCH),
           "an image's information of a data section, a short buffer");
    expect(sec_query(s1, 0, 1ull << 36, &sb) == ST(VIBEOS_STATUS_ACCESS_VIOLATION),
           "and a longer one than there is memory");

    /* A read-only section takes no writable view, whatever the handle may do. */
    {
        uint64_t sr = 0, br = 0, zr = 0;

        expect(sec_create(&sr, 0, 0x1000u, VIBEOS_NT_PAGE_READONLY, 0x08000000u, 0) ==
                   ST(VIBEOS_STATUS_SUCCESS) &&
                   sec_map(sr, &br, ~0ull, &zr, VIBEOS_NT_PAGE_READWRITE) ==
                   ST(VIBEOS_STATUS_SECTION_PROTECTION),
               "a writable view of a read-only section, through a handle with every right");
        zr = 0;
        expect(sec_map(sr, &br, ~0ull, &zr, VIBEOS_NT_PAGE_WRITECOPY) == ST(VIBEOS_STATUS_SUCCESS) &&
                   kf_poke(br, &q, 1) == 0 && sec_unmap(br) == ST(VIBEOS_STATUS_SUCCESS),
               "a copy-on-write view of it: reading is all that takes (WO-019)");
    }
    /* #149: an execute-only section has nothing to read. */
    {
        uint64_t se = 0, be = 0, ze = 0;

        expect(sec_create(&se, 0, 0x1000u, VIBEOS_NT_PAGE_EXECUTE, 0x08000000u, 0) ==
                   ST(VIBEOS_STATUS_SUCCESS) &&
                   sec_map(se, &be, ~0ull, &ze, VIBEOS_NT_PAGE_READONLY) ==
                   ST(VIBEOS_STATUS_SECTION_PROTECTION),
               "a read-only view of an execute-only section");
    }
    /* A view in two regions - a protection changed on part of it - still goes
     * whole; private memory is no view. */
    {
        uint32_t old = 0;
        uint64_t pa = 0, pz = 0x1000u, mem = 0, mz = 0x1000u;

        expect(valloc(&mem, &mz, 0, VIBEOS_NT_MEM_COMMIT, VIBEOS_NT_PAGE_READWRITE) == ST(VIBEOS_STATUS_SUCCESS) &&
                   nt(VIBEOS_NT_NR_NtAreMappedFilesTheSame, b1, b1 + 0x1010u, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
                   nt(VIBEOS_NT_NR_NtAreMappedFilesTheSame, b1, b2, 0, 0, 0) == ST(VIBEOS_STATUS_NOT_SAME_DEVICE) &&
                   nt(VIBEOS_NT_NR_NtAreMappedFilesTheSame, b1, mem, 0, 0, 0) ==
                       ST(VIBEOS_STATUS_CONFLICTING_ADDRESSES) &&
                   nt(VIBEOS_NT_NR_NtAreMappedFilesTheSame, b1, 0, 0, 0, 0) == ST(VIBEOS_STATUS_INVALID_ADDRESS),
               "one view is itself, two of one section are not the same, memory is no file's");
        mz = 0;
        (void)vfree(&mem, &mz, VIBEOS_NT_MEM_RELEASE);

        expect(vprotect(b2, 0x1000u, VIBEOS_NT_PAGE_READONLY, &old) == ST(VIBEOS_STATUS_SUCCESS) &&
                   old == VIBEOS_NT_PAGE_READWRITE,
               "a protection changed on the first page of a view");
        expect(valloc(&pa, &pz, 0, VIBEOS_NT_MEM_RESERVE | VIBEOS_NT_MEM_COMMIT,
                      VIBEOS_NT_PAGE_READWRITE) == ST(VIBEOS_STATUS_SUCCESS) &&
                   sec_unmap(pa) == ST(VIBEOS_STATUS_NOT_MAPPED_VIEW),
               "NtUnmapViewOfSection of private memory is no view's");
    }

    /* A view is not private memory, and goes whole by its base. */
    x = b1;
    xs = 0;
    expect(vfree(&x, &xs, VIBEOS_NT_MEM_RELEASE) == ST(VIBEOS_STATUS_UNABLE_TO_DELETE_SECTION),
           "NtFreeVirtualMemory does not release a view");
    x = b1;
    xs = 0x1000u;
    expect(valloc(&x, &xs, 0, VIBEOS_NT_MEM_COMMIT, VIBEOS_NT_PAGE_READONLY) == ST(VIBEOS_STATUS_SUCCESS) &&
               kf_poke(b1, &q, 1) != 0 &&
               valloc(&x, &xs, 0, VIBEOS_NT_MEM_COMMIT, VIBEOS_NT_PAGE_EXECUTE_READ) ==
                   ST(VIBEOS_STATUS_SECTION_PROTECTION),
           "a commit in a view of memory protects it, within what it was mapped with");
    /* Wine's NtUnmapViewOfSection takes the view an address is in, wherever in
     * it, and so does this. */
    expect(sec_unmap(b1 + 0x1000u) == ST(VIBEOS_STATUS_SUCCESS) && kf_peek(b1, &y, 1) != 0 &&
               kf_peek(b1 + 0x4000u, &y, 1) != 0 && sec_unmap(b1) == ST(VIBEOS_STATUS_NOT_MAPPED_VIEW),
           "a view is unmapped whole, from any address in it, once");
    expect(nt(VIBEOS_NT_NR_NtClose, s1, 0, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
               kf_peek(b2 + 0x1234u, &y, 1) == 0 && y == 'Q',
           "the section closed, a view of it keeps its memory");
    expect(sec_unmap(b2 + 0x3000u) == ST(VIBEOS_STATUS_SUCCESS) && kf_peek(b2, &y, 1) != 0 &&
               kf_peek(b2 + 0x3000u, &y, 1) != 0,
           "a view of two regions is unmapped whole, from its second");

    /* A file's: read-only or copy-on-write, of the file's size. */
    kf_fs_add("/win", 0, 0, 1);
    kf_fs_add("/win/text.txt", "twelve bytes", 12, 0);
    kf_fs_add("/win/empty.txt", "", 0, 0);
    kf_fs_add("/win/grow.txt", "abc", 3, 0);
    expect(open_file(&fh, 0x00120089u, "\\??\\C:\\win\\text.txt") == ST(VIBEOS_STATUS_SUCCESS),
           "a text file opened to read");
    expect(sec_create(&s3, 0, 0, VIBEOS_NT_PAGE_READWRITE, 0x08000000u, fh) ==
               ST(VIBEOS_STATUS_ACCESS_DENIED), "a writable section of a file the handle may not write");
    expect(sec_create(&s3, 0, 0, VIBEOS_NT_PAGE_EXECUTE_READ, 0x08000000u, fh) == ST(VIBEOS_STATUS_ACCESS_DENIED) &&
               sec_create(&s3, 0, 0, VIBEOS_NT_PAGE_EXECUTE_WRITECOPY, 0x08000000u, fh) ==
                   ST(VIBEOS_STATUS_ACCESS_DENIED),
           "nor an executable one of a file it may not execute");
    expect(sec_create(&s3, 0, 0x2000u, VIBEOS_NT_PAGE_READONLY, 0x08000000u, fh) ==
               ST(VIBEOS_STATUS_SECTION_TOO_BIG), "a section longer than a file nobody can grow");
    expect(sec_create(&s3, 0, 0, VIBEOS_NT_PAGE_WRITECOPY, 0x08000000u, fh) == ST(VIBEOS_STATUS_SUCCESS) &&
               sec_query(s3, 0, sizeof(sb), &sb) == ST(VIBEOS_STATUS_SUCCESS) && sb.size == 12u &&
               sb.attributes == 0x00800000u,
           "a copy-on-write section of the file: its size, SEC_FILE and not SEC_COMMIT");
    {
        uint64_t sx = 0;

        expect(sec_create(&sx, 0, 0, VIBEOS_NT_PAGE_READONLY, 0x14000000u, fh) == ST(VIBEOS_STATUS_SUCCESS) &&
                   sec_query(sx, 0, sizeof(sb), &sb) == ST(VIBEOS_STATUS_SUCCESS) && sb.attributes == 0x10800000u &&
                   sec_create(&sx, 0, 0x1000u, VIBEOS_NT_PAGE_READWRITE, 0x44000000u, 0) ==
                       ST(VIBEOS_STATUS_SUCCESS) &&
                   sec_query(sx, 0, sizeof(sb), &sb) == ST(VIBEOS_STATUS_SUCCESS) && sb.attributes == 0x44000000u,
               "how its pages are cached is kept and reported (WO-077)");
    }
    {
        uint64_t fw = 0, sw = 0, sx = 0, vb = 0, vz = 0;

        expect(open_file(&fw, VIBEOS_GENERIC_READ | VIBEOS_GENERIC_WRITE, "\\??\\C:\\win\\grow.txt") ==
                       ST(VIBEOS_STATUS_SUCCESS) &&
                   sec_create(&sx, 0, 0x2000u, VIBEOS_NT_PAGE_WRITECOPY, 0x08000000u, fw) ==
                       ST(VIBEOS_STATUS_SECTION_TOO_BIG) &&
                   sec_create(&sw, 0, 0x2000u, VIBEOS_NT_PAGE_READWRITE, 0x08000000u, fw) ==
                       ST(VIBEOS_STATUS_SUCCESS) &&
                   nt(VIBEOS_NT_NR_NtClose, sw, 0, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
                   sec_create(&sx, 0, 0x2000u, VIBEOS_NT_PAGE_READONLY, 0x08000000u, fw) ==
                       ST(VIBEOS_STATUS_SUCCESS) &&
                   sec_map(sx, &vb, ~0ull, &vz, VIBEOS_NT_PAGE_READONLY) == ST(VIBEOS_STATUS_SUCCESS) &&
                   kf_peek(vb, &y, 1) == 0 && y == 'a' && kf_peek(vb + 0x1FFFu, &y, 1) == 0 && y == 0u &&
                   sec_unmap(vb) == ST(VIBEOS_STATUS_SUCCESS),
               "a writable section makes its file as long as it is, and only that one (WO-077)");
        /* A page of it is read when it is touched (M-264), and by the view: the
         * two handles closed, the file is nobody's to share any more. */
        vb = 0;
        vz = 0;
        expect(sec_map(sx, &vb, ~0ull, &vz, VIBEOS_NT_PAGE_READONLY) == ST(VIBEOS_STATUS_SUCCESS) &&
                   vibeos_umem_untouched(ks_current(), ks_ps(ks_current()), vb) && vibeos_umem_untouched(ks_current(), ks_ps(ks_current()), vb + 0x1000u) &&
                   vquery(vb, 0, sizeof(m), &m) == ST(VIBEOS_STATUS_SUCCESS) && m.region_size == 0x2000u &&
                   m.state == VIBEOS_NT_MEM_COMMIT && m.type == VIBEOS_NT_MEM_MAPPED,
               "a view of a file reads nothing of it, and is all there");
        expect(nt(VIBEOS_NT_NR_NtClose, fw, 0, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
                   nt(VIBEOS_NT_NR_NtClose, sx, 0, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
                   kf_peek(vb, &y, 1) == 0 && y == 'a' && !vibeos_umem_untouched(ks_current(), ks_ps(ks_current()), vb) &&
                   vibeos_umem_untouched(ks_current(), ks_ps(ks_current()), vb + 0x1000u) && kf_poke(vb, &w, 1) != 0,
               "a touch reads its page and no other, for reading as it was mapped");
        {
            uint64_t alone = 0, info = 0;

            g_share = 0;
            expect(create_file(&alone, &info, VIBEOS_GENERIC_READ | VIBEOS_GENERIC_WRITE, "\\??\\C:\\win\\grow.txt",
                               1, 0x40) == ST(VIBEOS_STATUS_SUCCESS) &&
                       nt(VIBEOS_NT_NR_NtClose, alone, 0, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS),
                   "a view shares nothing: with the handles closed, another may have the file to itself");
            g_share = 7u;
        }
        expect(sec_unmap(vb) == ST(VIBEOS_STATUS_SUCCESS) && vibeos_umem_mapped_sweep(ks_ps(ks_current())->mm) == 0u,
               "and the view gone, nothing holds the file");
    }
    bx = 0;
    zx = 0;
    expect(sec_map(s3, &bx, ~0ull, &zx, VIBEOS_NT_PAGE_WRITECOPY) == ST(VIBEOS_STATUS_SUCCESS) &&
               zx == 0x1000u && kf_peek(bx, text, 12) == 0 && memcmp(text, "twelve bytes", 12) == 0 &&
               kf_peek(bx + 12u, &y, 1) == 0 && y == 0 &&
               vquery(bx, 0, sizeof(m), &m) == ST(VIBEOS_STATUS_SUCCESS) && m.protect == VIBEOS_NT_PAGE_WRITECOPY &&
               kf_poke(bx, &w, 1) == 0 && vquery(bx, 0, sizeof(m), &m) == ST(VIBEOS_STATUS_SUCCESS) &&
               m.protect == VIBEOS_NT_PAGE_READWRITE,
           "its view holds the file's bytes, zeros after them, and takes a store of its own");
    x = bx;
    xs = 0x1000u;
    expect(valloc(&x, &xs, 0, VIBEOS_NT_MEM_COMMIT, VIBEOS_NT_PAGE_READONLY) ==
               ST(VIBEOS_STATUS_ALREADY_COMMITTED), "and is not committed again: a file's is, already");
    {
        uint64_t fe = 0, se = 0;

        expect(open_file(&fe, 0x00120089u, "\\??\\C:\\win\\empty.txt") == ST(VIBEOS_STATUS_SUCCESS) &&
                   sec_create(&se, 0, 0, VIBEOS_NT_PAGE_READONLY, 0x08000000u, fe) ==
                       ST(VIBEOS_STATUS_MAPPED_FILE_SIZE_ZERO),
               "an empty file and no size");
    }
    expect(sec_create(&s3, 0, 0, VIBEOS_NT_PAGE_READWRITE, 0x08000000u, 0) ==
               ST(VIBEOS_STATUS_INVALID_PARAMETER_4) &&
               sec_create(&s3, 0, 0x1000u, VIBEOS_NT_PAGE_NOACCESS, 0x08000000u, 0) ==
               ST(VIBEOS_STATUS_INVALID_PAGE_PROTECTION) &&
               sec_create(&s3, 0, 0, VIBEOS_NT_PAGE_NOACCESS, 0x01000000u, 0) ==
               ST(VIBEOS_STATUS_INVALID_PAGE_PROTECTION) &&
               sec_create(&s3, 0, 0, VIBEOS_NT_PAGE_READONLY, 0x01000000u, 0) ==
               ST(VIBEOS_STATUS_INVALID_FILE_FOR_SECTION),
           "memory alone with no size, a section nobody may read, an image of no file");
    expect(kf_uaccess_under_mm() == 0u, "no store into the program's memory under its own mm lock");
}

/* ---- named pipes (WO-013) ------------------------------------------------------------ */

static uint64_t g_pipe_info;   /* the status block's Information after the last call */
static uint32_t g_pipe_sync = 0x20u;   /* FILE_SYNCHRONOUS_IO_NONALERT, or 0: the ends made do not wait */

/* NtCreateNamedPipeFile: both ways, `max` instances, of messages or not. */
static long pipe_make(uint64_t *h, const char *name, uint32_t disposition, uint32_t type, uint32_t max,
                      uint32_t share) {
    uint64_t out = kf_ualloc(8), io = kf_ualloc(16);
    uint64_t rest[10] = { share, disposition, g_pipe_sync, type, type, 0, max, 4096, 4096, 0 };
    long st = (kf_next_sp(stack_args(rest, 10)), nt(VIBEOS_NT_NR_NtCreateNamedPipeFile, out, 0xC0100000u, oattr(name, 0), io, 0));

    *h = *(uint64_t *)kf_uptr(out);
    return st;
}

static long pipe_join(uint64_t *h, const char *name, uint32_t want) {
    uint64_t info;

    return create_file(h, &info, want, name, 1, 0x40u | g_pipe_sync);
}

static long pipe_io(int write, uint64_t h, void *data, uint32_t len) {
    uint64_t io = kf_ualloc(16), buf = kf_ualloc(len + 1u);
    uint64_t rest[5] = { io, buf, len, 0, 0 };
    long st;

    if (write) {
        memcpy(kf_uptr(buf), data, len);
    }
    kf_next_sp(stack_args(rest, 5));
    st = nt(write ? VIBEOS_NT_NR_NtWriteFile : VIBEOS_NT_NR_NtReadFile, h, 0, 0, 0, 0);
    g_pipe_info = ((vibeos_nt_iosb_t *)kf_uptr(io))->information;
    if (!write) {
        memcpy(data, kf_uptr(buf), len);
    }
    return st;
}

static long pipe_control(uint64_t h, uint32_t code, const void *in, uint32_t in_len, void *out, uint32_t out_len) {
    uint64_t io = kf_ualloc(16), i = kf_ualloc(in_len + 8u), o = kf_ualloc(out_len + 8u);
    uint64_t rest[6] = { io, code, i, in_len, o, out_len };
    long st;

    if (in_len) {
        memcpy(kf_uptr(i), in, in_len);
    }
    kf_next_sp(stack_args(rest, 6));
    st = nt(VIBEOS_NT_NR_NtFsControlFile, h, 0, 0, 0, 0);
    g_pipe_info = ((vibeos_nt_iosb_t *)kf_uptr(io))->information;
    if (out_len) {
        memcpy(out, kf_uptr(o), out_len);
    }
    return st;
}

static uint64_t g_late;
static void client_comes(void) { (void)pipe_join(&g_late, "\\??\\pipe\\t", 0xC0100000u); }
static void client_writes(void) { (void)pipe_io(1, g_late, "late", 4); }

static void message_client_comes(void) {
    kf_on_wait(0);
    (void)pipe_join(&g_late, "\\??\\pipe\\m", 0xC0100000u);
}

/* ---- mailslots (WO-054) ---- */

static long slot_make(uint64_t *h, const char *name, uint32_t max, int64_t wait) {
    uint64_t out = kf_ualloc(8), io = kf_ualloc(16), w = kf_ualloc(8), rest[4] = { 0x20u, 0, max, w };
    long st;

    *(int64_t *)kf_uptr(w) = wait;
    kf_next_sp(stack_args(rest, 4));
    st = nt(VIBEOS_NT_NR_NtCreateMailslotFile, out, 0xC0100000u, oattr(name, 0), io, 0);
    *h = *(uint64_t *)kf_uptr(out);
    return st;
}

/* A file's path may be longer than Windows' MAX_PATH; an object keeps 128
 * characters of its name, a pipe and a mailslot too, and refuses more (M-262). */
static void t_long_names(void) {
    char dir[360] = "/tmp", path[420], to[420], event[180] = "\\", pipe[180] = "\\??\\pipe\\", slot[180] = "\\??\\mailslot\\";
    uint64_t h = 0, info, buf = kf_ualloc(2048);
    uint32_t i, len;
    uint64_t got;

    fresh(178);
    for (i = 0; i < 3u; i++) {
        size_t n = strlen(dir);

        dir[n] = '/';
        memset(dir + n + 1u, 'a' + (int)i, 100);
        dir[n + 101u] = 0;
        expect(lsys(83, lstr(dir), 0755, 0) == 0, "a directory at the end of a long path");
    }
    snprintf(path, sizeof(path), "\\??\\C:%s/one", dir);
    for (i = 4; path[i]; i++) {
        path[i] = path[i] == '/' ? '\\' : path[i];
    }
    snprintf(to, sizeof(to), "%s", path);
    strcpy(to + strlen(to) - 3u, "other");
    expect(create_file(&h, &info, VIBEOS_GENERIC_WRITE | VIBEOS_DELETE | VIBEOS_SYNCHRONIZE, path, 2, 0x60) ==
               ST(VIBEOS_STATUS_SUCCESS),
           "a file is made at a path of 317 characters");
    memset(kf_uptr(buf), 0, 2048);
    len = rename_info(buf, to, 0);
    expect(file_info(1, h, buf, len, 10, &got) == ST(VIBEOS_STATUS_SUCCESS) &&
               nt(VIBEOS_NT_NR_NtClose, h, 0, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
               create_file(&h, &info, VIBEOS_GENERIC_READ, to, 1, 0x40) == ST(VIBEOS_STATUS_SUCCESS),
           "renamed to one as long, and opened there");
    (void)nt(VIBEOS_NT_NR_NtClose, h, 0, 0, 0, 0);
    for (i = 0; i < 129u; i++) {
        strcat(event, "e");
        strcat(pipe, "p");
        strcat(slot, "s");
    }
    expect(create_event(&h, 0x1F0003u, oattr(event, 0), 0, 0) == ST(VIBEOS_STATUS_OBJECT_NAME_INVALID) &&
               pipe_make(&h, pipe, 2, 0, 1, 3) == ST(VIBEOS_STATUS_OBJECT_NAME_INVALID) &&
               slot_make(&h, slot, 0, 0) == ST(VIBEOS_STATUS_OBJECT_NAME_INVALID),
           "a name longer than an object, a pipe or a mailslot keeps is refused");
    event[strlen(event) - 2u] = 0;
    pipe[strlen(pipe) - 1u] = 0;
    slot[strlen(slot) - 1u] = 0;
    expect(create_event(&h, 0x1F0003u, oattr(event, 0), 0, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
               nt(VIBEOS_NT_NR_NtClose, h, 0, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
               pipe_make(&h, pipe, 2, 0, 1, 3) == ST(VIBEOS_STATUS_SUCCESS) &&
               nt(VIBEOS_NT_NR_NtClose, h, 0, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
               slot_make(&h, slot, 0, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
               nt(VIBEOS_NT_NR_NtClose, h, 0, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS),
           "and one of 128 characters is theirs");
    strcat(dir, "/other");
    (void)lsys(87, lstr(dir), 0, 0);
    for (i = 0; i < 3u; i++) {
        *strrchr(dir, '/') = 0;
        expect(lsys(84, lstr(dir), 0, 0) == 0, "and the directories go");
    }
}

static uint64_t g_slot_client;
static void slot_told(void) {
    kf_on_wait(0);
    (void)pipe_io(1, g_slot_client, "late", 4);
}

/* ---- the compositor's connection (W9 step 3) ---- */

static long display_send(uint64_t h, uint64_t section, const char *bytes) {
    char b[64] = { 0 };

    memcpy(b, &section, 8);
    memcpy(b + 8, bytes, strlen(bytes));
    return pipe_control(h, VIBEOS_FSCTL_DISPLAY_SEND, b, 8u + (uint32_t)strlen(bytes), 0, 0);
}

/* The clipboard's two: a pipe of ours that somebody writes into, and one of theirs. */
static void display_pipes(uint64_t h, vibeos_file_t *c, uint64_t buf, int me) {
    struct { vibeos_display_heard_t said; char b[24]; } in;
    vibeos_file_t *rd, *wr;
    uint64_t from = 0;
    vibeos_uiov_t iov = { .base = buf, .len = 32 };
    vibeos_msg_t m = { .iov = &iov, .iovcnt = 1 };
    const long good = ST(VIBEOS_STATUS_SUCCESS);
    char b[16] = { 0 };

    ks_id(me)->sig_pending = 0;
    expect(pipe_control(h, VIBEOS_FSCTL_DISPLAY_ASK, "give", 4, &from, 8) == good && g_pipe_info == 4u && from, "asked for");
    expect(c->ops->sockops->recvmsg(c, &m) == 4 && m.nrights == 1u && m.rights[0]->pipe_write, "with an end to write into");
    if (m.nrights == 1u) {
        memcpy(kf_uptr(buf), "clip", 4);
        expect(m.rights[0]->ops->write(m.rights[0], buf, 4) == 4, "written");
        vibeos_file_put(m.rights[0]);
    }
    expect(pipe_io(0, from, b, 16) == good && g_pipe_info == 4u && memcmp(b, "clip", 4) == 0, "it is read");
    expect(pipe_io(0, from, b, 16) != good && pipe_io(1, from, b, 1) == ST(VIBEOS_STATUS_ACCESS_DENIED), "to its end, and only read");
    (void)nt(VIBEOS_NT_NR_NtClose, from, 0, 0, 0, 0);
    expect(pipe_control(h, VIBEOS_FSCTL_DISPLAY_ASK, "give", 4, &from, 4) == ST(VIBEOS_STATUS_INVALID_PARAMETER) &&
               pipe_control(h, VIBEOS_FSCTL_DISPLAY_HEAR, 0, 0, &in, sizeof(in.said)) == ST(VIBEOS_STATUS_INVALID_PARAMETER),
           "no room for the answer");

    expect(vibeos_open_pipe(0u, 77u, 0u, &rd, &wr) == 0, "a pipe of somebody's");
    memcpy(kf_uptr(buf), "send", 4);
    iov.len = 4;
    m.flags = 0;
    m.nrights = 1;
    m.rights[0] = wr;
    vibeos_file_get(wr);
    expect(c->ops->sockops->sendmsg(c, &m) == 4, "sent along");
    for (uint32_t i = 0; i < m.nrights; i++) {
        vibeos_file_put(m.rights[i]);
    }
    vibeos_file_put(wr);
    memset(&in, 0, sizeof(in));
    expect(pipe_control(h, VIBEOS_FSCTL_DISPLAY_HEAR, 0, 0, &in, sizeof(in)) == good && g_pipe_info == 4u &&
               in.said.n == 1u && memcmp(in.b, "send", 4) == 0,
           "heard, with its handle");
    memcpy(b, "mine", 4);
    expect(pipe_io(1, in.said.h[0], b, 4) == good && rd->ops->read(rd, buf, 32) == 4 && memcmp(kf_uptr(buf), "mine", 4) == 0 &&
               pipe_io(0, in.said.h[0], b, 4) == ST(VIBEOS_STATUS_ACCESS_DENIED),
           "and only written into");
    vibeos_file_put(rd);
    kf_abi(vibeos_abi_nt());
    expect(pipe_io(1, in.said.h[0], b, 4) == ST(VIBEOS_STATUS_PIPE_BROKEN) && ks_id(me)->sig_pending == 0, "nobody reads any more: said, not signalled");
    kf_abi(0);
    (void)nt(VIBEOS_NT_NR_NtClose, in.said.h[0], 0, 0, 0, 0);
    expect(vibeos_open_pipe(0u, 77u, 0u, &rd, &m.rights[0]) == 0, "another");
    m.nrights = 1;
    expect(c->ops->sockops->sendmsg(c, &m) == 4 && m.nrights == 0u && vibeos_pipe_writers(rd->pipe) == 1u, "on its way");
    expect(pipe_io(0, h, b, 16) == good && vibeos_pipe_writers(rd->pipe) == 0u, "a plain read has no use for it, and closes it");
    vibeos_file_put(rd);
}

static void t_display(void) {
    static const char name[] = "\\??\\GianoDisplay\\tmp\\way-0";
    const long good = ST(VIBEOS_STATUS_SUCCESS);
    vibeos_sockaddr_t a = { 0 };
    vibeos_file_t *l, *c = 0;
    vibeos_cred_t saved;
    vibeos_uiov_t iov;
    vibeos_msg_t m = { 0 };
    uint64_t h = 0, none = 0, sec = 0, image = 0, buf = kf_ualloc(64);
    char b[16] = { 0 };
    long err = 0;
    int me = fresh(77);

    g_pipe_sync = 0x20u;
    a.family = VIBEOS_SA_UNIX;
    a.path_len = (uint16_t)strlen("/tmp/way-0");
    memcpy(a.path, "/tmp/way-0", a.path_len);
    expect(pipe_join(&h, name, 0x80100000u) == ST(VIBEOS_STATUS_OBJECT_NAME_NOT_FOUND), "no compositor is there");
    l = vibeos_unix_create(VIBEOS_SOCK_STREAM, 0u, &err);
    expect(l && lsys(133 /* mknod */, lstr("/tmp/way-0"), 0xC000 | 0755, 0) == 0 && l->ops->sockops->bind(l, &a) == 0,
           "a socket where the compositor's is");
    if (!l) {
        return;
    }
    expect(pipe_join(&h, name, 0x80100000u) == ST(VIBEOS_STATUS_CONNECTION_REFUSED), "and nobody at it");
    expect(l->ops->sockops->listen(l, 4) == 0, "it listens");
    saved = ks_ps(me)->cred;
    ks_ps(me)->cred.euid = ks_ps(me)->cred.fsuid = 1000u;
    expect(pipe_join(&none, name, 0x80100000u) == ST(VIBEOS_STATUS_ACCESS_DENIED), "another user's compositor is theirs");
    ks_ps(me)->cred = saved;
    expect(pipe_join(&none, "\\??\\GianoDisplay\\tmp", 0x80100000u) == ST(VIBEOS_STATUS_OBJECT_TYPE_MISMATCH) &&
               pipe_join(&none, "\\??\\GianoDisplay", 0x80100000u) == ST(VIBEOS_STATUS_OBJECT_NAME_INVALID),
           "what is no socket is no display");
    expect(pipe_join(&h, name, 0xC0100000u) == good && l->ops->sockops->accept(l, 77u, &c, &a) == 0 && c, "a connection");
    if (!c) {
        return;
    }
    expect(pipe_io(1, h, b, 4) == ST(VIBEOS_STATUS_ACCESS_DENIED), "a plain write would end in a signal: refused");
    expect(sec_create(&sec, 0, 8192, 0x04u, 0x08000000u, 0) == good, "memory of two pages");
    expect(display_send(h, sec, "hello") == good && g_pipe_info == 5u, "a message with that memory");
    iov.base = buf;
    iov.len = 32;
    m.iov = &iov;
    m.iovcnt = 1;
    expect(c->ops->sockops->recvmsg(c, &m) == 5 && memcmp(kf_uptr(buf), "hello", 5) == 0 && m.nrights == 1u,
           "both arrive together");
    if (m.nrights == 1u) {
        vibeos_file_stat_t ks;

        vibeos_file_stat_clear(&ks);
        expect(m.rights[0]->ops->stat(m.rights[0], &ks) == 0 && ks.size == 8192u, "and it is the section's own file");
        vibeos_file_put(m.rights[0]);
    }
    expect(display_send(h, 0, "more") == good, "a message alone");
    expect(c->ops->sockops->recvmsg(c, &m) == 4 && m.nrights == 0u, "brings nothing with it");
    expect(sec_create(&image, 0, 4096, 0x02u, 0x08000000u, 0) == good &&
               display_send(h, image, "x") == ST(VIBEOS_STATUS_SECTION_PROTECTION),
           "memory its owner may only read is not given to be written");
    expect(display_send(h, h, "x") == ST(VIBEOS_STATUS_OBJECT_TYPE_MISMATCH), "nor is what is no section");
    expect(pipe_control(h, VIBEOS_FSCTL_DISPLAY_SEND, b, 8, 0, 0) == ST(VIBEOS_STATUS_INVALID_PARAMETER) &&
               pipe_control(h, VIBEOS_FSCTL_PIPE_PEEK, 0, 0, b, 16) == ST(VIBEOS_STATUS_INVALID_DEVICE_REQUEST),
           "a message has bytes, and a display is no pipe");
    memcpy(kf_uptr(buf), "event", 5);
    iov.len = 5;
    m.nrights = 0;
    expect(c->ops->sockops->sendmsg(c, &m) == 5 && pipe_io(0, h, b, 16) == good && g_pipe_info == 5u &&
               memcmp(b, "event", 5) == 0,
           "what the compositor says is read");
    display_pipes(h, c, buf, me);
    vibeos_file_put(c);
    vibeos_file_put(l);
    expect(display_send(h, sec, "x") == ST(VIBEOS_STATUS_PIPE_DISCONNECTED), "a compositor gone is said, not signalled");
    (void)nt(VIBEOS_NT_NR_NtClose, h, 0, 0, 0, 0);
    (void)nt(VIBEOS_NT_NR_NtClose, sec, 0, 0, 0, 0);
    (void)nt(VIBEOS_NT_NR_NtClose, image, 0, 0, 0, 0);
}

static void t_mailslots(void) {
    const long good = ST(VIBEOS_STATUS_SUCCESS), bad = ST(VIBEOS_STATUS_INVALID_PARAMETER);
    static const char name[] = "\\??\\mailslot\\t";
    static char big[70000];
    uint64_t s, c, c2, other, n, ev, buf = kf_ualloc(64), more[20u];
    vibeos_nt_mailslot_info_t *m = (vibeos_nt_mailslot_info_t *)kf_uptr(buf);
    uint64_t t0;
    uint32_t i;
    char b[16];
    int me = fresh(77);

    g_pipe_sync = 0x20u;
    expect(pipe_join(&c, name, 0xC0100000u) == ST(VIBEOS_STATUS_OBJECT_NAME_NOT_FOUND), "a mailslot nobody made");
    expect(slot_make(&s, "\\??\\C:\\tmp\\t", 0, 0) == ST(VIBEOS_STATUS_OBJECT_NAME_INVALID) &&
               slot_make(&s, "\\??\\mailslot\\", 0, 0) == ST(VIBEOS_STATUS_OBJECT_NAME_INVALID),
           "a mailslot is under the mailslots' own name");
    expect(slot_make(&s, name, 6, 0) == good && slot_make(&other, "\\??\\MailSlot\\T", 0, 0) ==
                                                    ST(VIBEOS_STATUS_OBJECT_NAME_COLLISION),
           "made once, by any case of its name");
    expect(file_info(0, s, buf, 24, VIBEOS_NT_FILE_MAILSLOT_QUERY, &n) == good && m->max == 6u && m->messages == 0u &&
               m->next == VIBEOS_NT_MAILSLOT_NO_MESSAGE && m->wait == 0, "nothing in it yet");
    expect(pipe_io(0, s, b, 8) == ST(VIBEOS_STATUS_IO_TIMEOUT), "a read of none ends at its time");
    expect(pipe_join(&c, name, 0xC0100000u) == good && pipe_join(&c2, name, 0xC0100000u) == good, "two write to it");
    expect(pipe_io(1, s, b, 1) == bad && pipe_io(0, c, b, 1) == bad &&
               file_info(0, c, buf, 24, VIBEOS_NT_FILE_MAILSLOT_QUERY, &n) == bad, "each end goes one way");
    expect(pipe_io(1, c, "a", 1) == good && pipe_io(1, c2, "bc", 2) == good && pipe_io(1, c, b, 0) == good &&
               pipe_io(1, c, "toolong", 7) == bad, "three messages, one of nothing, and one past the longest");
    expect(file_info(0, s, buf, 24, VIBEOS_NT_FILE_MAILSLOT_QUERY, &n) == good && m->messages == 3u && m->next == 1u,
           "counted, the first one's length told");
    expect(pipe_io(0, s, b, 8) == good && g_pipe_info == 1u && b[0] == 'a' &&
               file_info(0, s, buf, 24, VIBEOS_NT_FILE_MAILSLOT_QUERY, &n) == good && m->messages == 2u &&
               m->next == 2u, "a read takes one, and the next is told of");
    expect(pipe_io(0, s, b, 1) == ST(VIBEOS_STATUS_BUFFER_TOO_SMALL) && pipe_io(0, s, b, 8) == good &&
               g_pipe_info == 2u && !memcmp(b, "bc", 2), "one too long for the buffer is left whole");
    expect(pipe_io(0, s, b, 8) == good && g_pipe_info == 0u && pipe_io(0, s, b, 8) == ST(VIBEOS_STATUS_IO_TIMEOUT),
           "nothing is a message too");

    /* As long as the maker says. */
    *(int64_t *)kf_uptr(buf) = -500000;   /* 50 ms */
    t0 = ks_ticks();
    expect(file_info(1, s, buf, 8, VIBEOS_NT_FILE_MAILSLOT_SET, &n) == good &&
               pipe_io(0, s, b, 8) == ST(VIBEOS_STATUS_IO_TIMEOUT) && ks_ticks() > t0, "a new time is waited");
    *(int64_t *)kf_uptr(buf) = -1;
    g_slot_client = c;
    kf_on_wait(slot_told);
    expect(file_info(1, s, buf, 8, VIBEOS_NT_FILE_MAILSLOT_SET, &n) == good && pipe_io(0, s, b, 8) == good &&
               g_pipe_info == 4u && !memcmp(b, "late", 4), "or for ever, until one comes");
    kf_on_wait(0);
    expect(file_info(1, c, buf, 8, VIBEOS_NT_FILE_MAILSLOT_SET, &n) == bad, "which a writer does not say");

    ks_ps(me)->cred.euid = 1000u;
    expect(pipe_join(&other, name, 0xC0100000u) == ST(VIBEOS_STATUS_ACCESS_DENIED), "another user's is not written to");
    ks_ps(me)->cred.euid = 0;

    /* Its reader gone, the name is free and the writers are told. */
    expect(nt(VIBEOS_NT_NR_NtClose, s, 0, 0, 0, 0) == good && pipe_io(1, c, "x", 1) == ST(VIBEOS_STATUS_FILE_CLOSED) &&
               slot_make(&s, name, 0, 0) == good && pipe_io(1, c, "x", 1) == ST(VIBEOS_STATUS_FILE_CLOSED) &&
               pipe_io(0, s, b, 8) == ST(VIBEOS_STATUS_IO_TIMEOUT), "a new one of its name is not theirs");
    expect(pipe_join(&other, name, 0xC0100000u) == good && pipe_io(1, other, big, 65000) == good &&
               pipe_io(1, other, big, 1000) == ST(VIBEOS_STATUS_INSUFFICIENT_RESOURCES) &&
               pipe_io(0, s, big, 65000) == good && g_pipe_info == 65000u && pipe_io(1, other, big, 1000) == good,
           "with no room a write is refused, not waited for");
    (void)nt(VIBEOS_NT_NR_NtClose, c, 0, 0, 0, 0);
    (void)nt(VIBEOS_NT_NR_NtClose, c2, 0, 0, 0, 0);
    (void)nt(VIBEOS_NT_NR_NtClose, other, 0, 0, 0, 0);
    (void)nt(VIBEOS_NT_NR_NtClose, s, 0, 0, 0, 0);

    /* The table is given back, and one process has its share of it. */
    for (i = 0; i < 40u; i++) {
        if (slot_make(&s, name, 0, 0) != good || nt(VIBEOS_NT_NR_NtClose, s, 0, 0, 0, 0) != good) {
            break;
        }
    }
    expect(i == 40u && vibeos_pipe_in_use() == 0u, "forty, one after another");
    for (i = 0; i < 20u; i++) {
        char one[] = "\\??\\mailslot\\a";

        one[sizeof(one) - 2u] = (char)('a' + i);
        if (slot_make(&more[i], one, 0, 0) != good) {
            break;
        }
    }
    expect(i == 16u, "sixteen at once are one process's share");
    while (i-- > 0u) {
        (void)nt(VIBEOS_NT_NR_NtClose, more[i], 0, 0, 0, 0);
    }

    /* What is no file has no file's answers. */
    expect(create_event(&ev, 0x001F0003u, 0, 1, 0) == good &&
               file_info(0, ev, buf, 64, 8, &n) == ST(VIBEOS_STATUS_OBJECT_TYPE_MISMATCH) &&
               file_info(0, ev, buf, 64, 0xDEADBEEFu, &n) == ST(VIBEOS_STATUS_INVALID_INFO_CLASS),
           "an event is asked for a file's class");
    kf_fs_add("/win", 0, 0, 1);
    kf_fs_add("/win/few.txt", "few", 3, 0);
    expect(open_file(&s, 0x00100001u, "\\??\\C:\\win\\few.txt") == good &&
               file_info(0, s, buf, 4, 8, &n) == good && *(uint32_t *)kf_uptr(buf) == 0x00100001u,
           "FileAccessInformation: what the handle grants");
}

static void t_pipes(void) {
    uint64_t s, c, s2, root;
    uint32_t peek[8];
    char b[16];
    struct {
        int64_t timeout;
        uint32_t bytes;
        uint8_t given, pad;
        uint16_t name[4];
    } w = { -100000, 2, 1, 0, { 't' } };   /* 10 ms */

    fresh(63);
    expect(pipe_join(&c, "\\??\\pipe\\t", 0xC0100000u) == ST(VIBEOS_STATUS_OBJECT_NAME_NOT_FOUND),
           "a pipe nobody made is not there");
    expect(pipe_make(&s, "\\??\\pipe\\t", 2, 0, 1, 3) == ST(VIBEOS_STATUS_SUCCESS), "a named pipe is made");
    expect(pipe_make(&s2, "\\??\\PIPE\\T", 3, 0, 1, 3) == ST(VIBEOS_STATUS_INSTANCE_NOT_AVAILABLE),
           "with as many instances as its maker said, by any case of its name");
    expect(pipe_io(0, s, b, 4) == ST(VIBEOS_STATUS_PIPE_LISTENING), "nobody to read from yet");
    kf_on_wait(client_comes);
    expect(pipe_control(s, VIBEOS_FSCTL_PIPE_LISTEN, 0, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS),
           "a listen returns when a client comes");
    c = g_late;
    expect(pipe_control(s, VIBEOS_FSCTL_PIPE_LISTEN, 0, 0, 0, 0) == ST(VIBEOS_STATUS_PIPE_CONNECTED),
           "and says so if one was there");
    expect(pipe_join(&s2, "\\??\\pipe\\t", 0xC0100000u) == ST(VIBEOS_STATUS_PIPE_NOT_AVAILABLE),
           "a second client finds it busy");
    expect(pipe_io(1, c, "question", 8) == ST(VIBEOS_STATUS_SUCCESS) && g_pipe_info == 8u &&
               pipe_io(0, s, b, 16) == ST(VIBEOS_STATUS_SUCCESS) && g_pipe_info == 8u && !memcmp(b, "question", 8),
           "what the client writes the server reads");
    kf_on_wait(client_writes);
    expect(pipe_io(0, s, b, 16) == ST(VIBEOS_STATUS_SUCCESS) && g_pipe_info == 4u && !memcmp(b, "late", 4),
           "waiting for it if it must");
    expect(pipe_io(1, s, "answer", 6) == ST(VIBEOS_STATUS_SUCCESS) &&
               pipe_control(c, VIBEOS_FSCTL_PIPE_PEEK, 0, 0, peek, 19) == ST(VIBEOS_STATUS_BUFFER_OVERFLOW) &&
               peek[0] == VIBEOS_NT_PIPE_CONNECTED && peek[1] == 6u && !memcmp(&peek[4], "ans", 3) &&
               g_pipe_info == 19u && pipe_io(0, c, b, 16) == ST(VIBEOS_STATUS_SUCCESS) && g_pipe_info == 6u,
           "a peek shows what is there and takes none of it");
    expect(nt(VIBEOS_NT_NR_NtClose, c, 0, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
               pipe_io(0, s, b, 4) == ST(VIBEOS_STATUS_PIPE_BROKEN) &&
               pipe_io(1, s, b, 4) == ST(VIBEOS_STATUS_PIPE_CLOSING), "a client gone is told to both");
    expect(pipe_control(s, VIBEOS_FSCTL_PIPE_DISCONNECT, 0, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
               pipe_join(&c, "\\??\\pipe\\t", 0xC0100000u) == ST(VIBEOS_STATUS_PIPE_NOT_AVAILABLE),
           "an instance let go is nobody's until it listens again");
    expect(pipe_join(&root, "\\??\\pipe\\", 0x80u) == ST(VIBEOS_STATUS_SUCCESS) &&
               pipe_control(root, VIBEOS_FSCTL_PIPE_WAIT, &w, 16, 0, 0) == ST(VIBEOS_STATUS_IO_TIMEOUT),
           "a wait for one ends at its time");
    kf_on_wait(client_comes);
    expect(pipe_control(s, VIBEOS_FSCTL_PIPE_LISTEN, 0, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
               pipe_io(1, s, "lost", 4) == ST(VIBEOS_STATUS_SUCCESS) &&
               pipe_control(s, VIBEOS_FSCTL_PIPE_DISCONNECT, 0, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
               pipe_io(0, g_late, b, 4) == ST(VIBEOS_STATUS_PIPE_DISCONNECTED),
           "a client let go reads nothing more");
    /* Another user's: nobody else's to open, nor to serve under. */
    ks_ps(ks_current())->cred.euid = ks_ps(ks_current())->cred.fsuid = 1000u;
    expect(pipe_join(&c, "\\??\\pipe\\t", 0xC0100000u) == ST(VIBEOS_STATUS_ACCESS_DENIED) &&
               pipe_make(&c, "\\??\\pipe\\t", 3, 0, 1, 3) == ST(VIBEOS_STATUS_ACCESS_DENIED),
           "another user's pipe is refused");
    ks_ps(ks_current())->cred.euid = ks_ps(ks_current())->cred.fsuid = 0u;
    (void)nt(VIBEOS_NT_NR_NtClose, s, 0, 0, 0, 0);
    (void)nt(VIBEOS_NT_NR_NtClose, g_late, 0, 0, 0, 0);
    expect(pipe_join(&c, "\\??\\pipe\\t", 0xC0100000u) == ST(VIBEOS_STATUS_OBJECT_NAME_NOT_FOUND) &&
               vibeos_pipe_in_use() == 0u, "closed, it is gone, and its bytes' pages with it");

    /* Messages. */
    expect(pipe_make(&s, "\\??\\pipe\\m", 2, 1, 2, 3) == ST(VIBEOS_STATUS_SUCCESS) &&
               pipe_join(&c, "\\??\\pipe\\m", 0xC0100000u) == ST(VIBEOS_STATUS_SUCCESS) &&
               pipe_io(1, c, "first", 5) == ST(VIBEOS_STATUS_SUCCESS) &&
               pipe_io(1, c, "", 0) == ST(VIBEOS_STATUS_SUCCESS) &&
               pipe_io(1, c, "third", 5) == ST(VIBEOS_STATUS_SUCCESS), "messages are written");
    expect(pipe_control(s, VIBEOS_FSCTL_PIPE_PEEK, 0, 0, peek, 32) == ST(VIBEOS_STATUS_SUCCESS) && peek[1] == 10u &&
               peek[2] == 3u && peek[3] == 5u && g_pipe_info == 21u, "a peek counts them, and shows one");
    expect(pipe_io(0, s, b, 3) == ST(VIBEOS_STATUS_BUFFER_OVERFLOW) && g_pipe_info == 3u &&
               pipe_io(0, s, b, 16) == ST(VIBEOS_STATUS_SUCCESS) && g_pipe_info == 2u && !memcmp(b, "st", 2),
           "a read stops at a message's end, and says when it goes on");
    expect(pipe_io(0, s, b, 16) == ST(VIBEOS_STATUS_SUCCESS) && g_pipe_info == 0u &&
               pipe_io(0, s, b, 16) == ST(VIBEOS_STATUS_SUCCESS) && g_pipe_info == 5u && !memcmp(b, "third", 5),
           "an empty one too");
    expect(pipe_io(1, s, "ab", 2) == ST(VIBEOS_STATUS_SUCCESS) && pipe_io(1, s, "cd", 2) == ST(VIBEOS_STATUS_SUCCESS) &&
               pipe_io(0, c, b, 16) == ST(VIBEOS_STATUS_SUCCESS) && g_pipe_info == 4u && !memcmp(b, "abcd", 4),
           "a client that reads bytes gets them all");
    /* What a client let go left behind is not the next one's. */
    expect(pipe_io(1, c, "old", 3) == ST(VIBEOS_STATUS_SUCCESS) && pipe_io(1, c, "older", 5) == ST(VIBEOS_STATUS_SUCCESS) &&
               pipe_io(0, s, b, 1) == ST(VIBEOS_STATUS_BUFFER_OVERFLOW) &&
               pipe_control(s, VIBEOS_FSCTL_PIPE_DISCONNECT, 0, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS),
           "a client is let go in the middle of a message");
    kf_on_wait(message_client_comes);
    expect(pipe_control(s, VIBEOS_FSCTL_PIPE_LISTEN, 0, 0, 0, 0) == ST(VIBEOS_STATUS_SUCCESS) &&
               pipe_io(1, g_late, "new", 3) == ST(VIBEOS_STATUS_SUCCESS) &&
               pipe_control(s, VIBEOS_FSCTL_PIPE_PEEK, 0, 0, peek, 32) == ST(VIBEOS_STATUS_SUCCESS) &&
               peek[1] == 3u && peek[2] == 1u && peek[3] == 3u &&
               pipe_io(0, s, b, 16) == ST(VIBEOS_STATUS_SUCCESS) && g_pipe_info == 3u && !memcmp(b, "new", 3),
           "and the next one's messages are its own");
    (void)nt(VIBEOS_NT_NR_NtClose, g_late, 0, 0, 0, 0);
    (void)nt(VIBEOS_NT_NR_NtClose, s, 0, 0, 0, 0);
    (void)nt(VIBEOS_NT_NR_NtClose, c, 0, 0, 0, 0);

    expect(pipe_make(&s, "\\??\\pipe\\in", 2, 0, 1, 2) == ST(VIBEOS_STATUS_SUCCESS) &&
               pipe_join(&c, "\\??\\pipe\\in", 0xC0100000u) == ST(VIBEOS_STATUS_ACCESS_DENIED) &&
               pipe_join(&c, "\\??\\pipe\\in", 0x40100000u) == ST(VIBEOS_STATUS_SUCCESS) &&
               pipe_io(0, c, b, 1) == ST(VIBEOS_STATUS_ACCESS_DENIED), "a pipe that goes one way goes only that way");
    {
        uint32_t n = 0;
        char name[] = "\\??\\pipe\\q00";

        while (n < 64u && (name[10] = (char)('a' + n / 16u), name[11] = (char)('a' + n % 16u),
                           pipe_make(&s2, name, 2, 0, 1, 3) == ST(VIBEOS_STATUS_SUCCESS))) {
            n++;
        }
        expect(n == 31u, "and a process has its share of them");
    }
}

static int dir_signalled(uint64_t h) {
    uint64_t t = kf_ualloc(8);

    *(int64_t *)kf_uptr(t) = 0;
    return nt(VIBEOS_NT_NR_NtWaitForSingleObject, h, 0, t, 0, 0) == ST(VIBEOS_STATUS_SUCCESS);
}

/* ---- a pipe that is not waited for (WO-123) -------------------------------------------------- */

typedef struct {
    uint64_t h, iosb, buf;
} watch_t;

typedef struct {
    uint64_t io, buf;
} ask_t;

static ask_t ask_new(uint32_t len) {
    ask_t a;

    a.io = kf_ualloc(16);
    a.buf = kf_ualloc(len);
    return a;
}

static uint64_t g_ask_ctx;   /* the APC context of the next calls */

/* NtReadFile, NtWriteFile or, with no length, a listen, with an event. */
static long ask(uint32_t nr, uint64_t h, uint64_t ev, const ask_t *a, uint32_t len) {
    uint64_t rest[6] = { a->io, a->buf, len, 0, 0, 0 };
    int listen = nr == VIBEOS_NT_NR_NtFsControlFile;

    if (listen) {
        rest[1] = VIBEOS_FSCTL_PIPE_LISTEN;
        rest[2] = 0;
    }
    ((uint64_t *)kf_uptr(a->io))[0] = 0x1234u;
    kf_next_sp(stack_args(rest, listen ? 6 : 5));
    return nt(nr, h, ev, 0, g_ask_ctx, 0);
}

static uint32_t ask_status(const ask_t *a) {
    (void)nt(VIBEOS_NT_NR_NtYieldExecution, 0, 0, 0, 0, 0);
    return (uint32_t)((uint64_t *)kf_uptr(a->io))[0];
}

static uint32_t ask_moved(const ask_t *a) { return (uint32_t)((uint64_t *)kf_uptr(a->io))[1]; }

/* The next completion of `port`: its context, or 0 for none. */
static uint64_t port_next(uint64_t port, uint64_t *key, uint32_t *status, uint32_t *moved) {
    uint64_t k = kf_ualloc(8), c = kf_ualloc(8), io = kf_ualloc(16), t = kf_ualloc(8);
    uint64_t rest[1] = { t };

    *(int64_t *)kf_uptr(t) = 0;
    kf_next_sp(stack_args(rest, 1));
    if (nt(VIBEOS_NT_NR_NtRemoveIoCompletion, port, k, c, io, 0) != ST(VIBEOS_STATUS_SUCCESS)) {
        return 0;
    }
    *key = *(uint64_t *)kf_uptr(k);
    *status = (uint32_t)*(uint64_t *)kf_uptr(io);
    *moved = (uint32_t)((uint64_t *)kf_uptr(io))[1];
    return *(uint64_t *)kf_uptr(c);
}

static long file_tells(uint64_t h, uint32_t cls, uint64_t v0, uint64_t v1, uint32_t len) {
    uint64_t io = kf_ualloc(16), b = kf_ualloc(16), rest[1] = { cls };

    ((uint64_t *)kf_uptr(b))[0] = v0;
    ((uint64_t *)kf_uptr(b))[1] = v1;
    kf_next_sp(stack_args(rest, 1));
    return nt(VIBEOS_NT_NR_NtSetInformationFile, h, io, b, len, 0);
}

/* What is asked of a file joined to a port is told there (WO-113). */
static void t_file_port(void) {
    const long pending = ST(VIBEOS_STATUS_PENDING), good = ST(VIBEOS_STATUS_SUCCESS), bad = ST(VIBEOS_STATUS_INVALID_PARAMETER);
    const uint32_t rd = VIBEOS_NT_NR_NtReadFile, wr = VIBEOS_NT_NR_NtWriteFile;
    uint64_t s, c, port, out, key = 0, info, f, sync;
    uint32_t st = 0, moved = 0;
    watch_t w;
    ask_t a, a2;

    fresh(76);
    a = ask_new(64);
    a2 = ask_new(64);
    out = kf_ualloc(8);
    g_pipe_sync = 0;
    expect(pipe_make(&s, "\\??\\pipe\\p", 2, 0, 1, 3) == good &&
               nt(VIBEOS_NT_NR_NtCreateIoCompletion, out, 0x001F0003u, 0, 0, 0) == good, "a pipe and a port");
    g_pipe_sync = 0x20u;
    port = *(uint64_t *)kf_uptr(out);
    expect(pipe_join(&c, "\\??\\pipe\\p", 0xC0100000u) == good && file_tells(c, 30u, port, 7, 16) == bad &&
               file_tells(s, 30u, s, 7, 16) != good && file_tells(s, 30u, port, 7, 8) == ST(VIBEOS_STATUS_INFO_LENGTH_MISMATCH) &&
               file_tells(s, 30u, port, 7, 16) == good && file_tells(s, 30u, port, 8, 16) == bad,
           "a file is joined to one port, once, and only one that does not wait");
    expect(ask(rd, s, 0, &a, 8) == pending && pipe_io(1, c, "x", 1) == good && ask_status(&a) == 0u &&
               port_next(port, &key, &st, &moved) == 0u, "a call with no context is told to nobody");
    g_ask_ctx = 0xC7C7u;
    expect(ask(rd, s, 0, &a, 8) == pending && port_next(port, &key, &st, &moved) == 0u &&
               pipe_io(1, c, "four", 4) == good && port_next(port, &key, &st, &moved) == 0xC7C7u && key == 7u &&
               st == 0u && moved == 4u && ask_status(&a) == 0u && port_next(port, &key, &st, &moved) == 0u,
           "one with a context, once, when it is over: its key and what it moved");
    expect(ask(wr, s, 0, &a, 5) == good && port_next(port, &key, &st, &moved) == 0xC7C7u && moved == 5u,
           "and one that is over at once as well");
    expect(file_tells(s, 41u, 1, 0, 4) == good && ask(wr, s, 0, &a, 5) == good &&
               port_next(port, &key, &st, &moved) == 0u && ask(rd, s, 0, &a, 8) == pending &&
               ask(rd, s, 0, &a2, 8) == pending, "unless it asked not to be told of those");
    expect(nt(VIBEOS_NT_NR_NtClose, s, 0, 0, 0, 0) == good && port_next(port, &key, &st, &moved) == 0xC7C7u &&
               st == VIBEOS_STATUS_PIPE_BROKEN && port_next(port, &key, &st, &moved) == 0xC7C7u,
           "closed, what was pending is told, failed");

    w.iosb = kf_ualloc(16);
    w.buf = kf_ualloc(4096);
    expect(lsys(83, lstr("/tmp/port"), 0755, 0) == 0 &&
               create_file(&w.h, &info, 0x80100000u, "\\??\\C:\\tmp\\port", 1, 0x1) == good &&
               file_tells(w.h, 30u, port, 9, 16) == good, "a directory, joined");
    {
        uint64_t rest[5] = { w.iosb, w.buf, 4096, 0x3u, 0 };

        kf_next_sp(stack_args(rest, 5));
        expect(nt(VIBEOS_NT_NR_NtNotifyChangeDirectoryFile, w.h, 0, 0, 0xD1Du, 0) == pending &&
                   lsys(83, lstr("/tmp/port/a"), 0755, 0) == 0 && port_next(port, &key, &st, &moved) == 0xD1Du &&
                   key == 9u && st == 0u && moved == 14u, "whose changes are told there too");
    }
    expect(create_file(&f, &info, 0xC0100000u, "\\??\\C:\\tmp\\port\\f", 2, 0x40) == good &&
               create_file(&sync, &info, 0x80100000u, "\\??\\C:\\tmp\\port\\f", 1, 0x60) != -1 &&
               file_tells(f, 30u, port, 3, 16) == good && ask(wr, f, 0, &a, 6) == good &&
               port_next(port, &key, &st, &moved) == 0xC7C7u && key == 3u && moved == 6u, "and a file's writes");
    g_ask_ctx = 0;
    (void)nt(VIBEOS_NT_NR_NtClose, port, 0, 0, 0, 0);
    expect(nt(VIBEOS_NT_NR_NtClose, f, 0, 0, 0, 0) == good && nt(VIBEOS_NT_NR_NtClose, w.h, 0, 0, 0, 0) == good &&
               nt(VIBEOS_NT_NR_NtClose, c, 0, 0, 0, 0) == good, "and the port goes with the last of them");
}

static void t_pipes_not_waited_for(void) {
    const long pending = ST(VIBEOS_STATUS_PENDING), good = ST(VIBEOS_STATUS_SUCCESS);
    const uint32_t rd = VIBEOS_NT_NR_NtReadFile, wr = VIBEOS_NT_NR_NtWriteFile, big = 100000u;
    uint64_t s, c, ev, iosb;
    uint32_t peek[8], got = 0, i;
    static char b[4096];
    ask_t a, a2, w;
    int me = fresh(75);

    a = ask_new(64);
    a2 = ask_new(64);
    w = ask_new(big);
    iosb = kf_ualloc(16);
    g_pipe_sync = 0;
    expect(pipe_make(&s, "\\??\\pipe\\a", 2, 0, 1, 3) == good && create_event(&ev, 0x001F0003u, 0, 1, 0) == good &&
               ask(VIBEOS_NT_NR_NtFsControlFile, s, ev, &a, 0) == pending && ask_status(&a) == 0x1234u &&
               !event_state(ev), "a listen on an end that does not wait is pending");
    g_pipe_sync = 0x20u;
    expect(pipe_join(&c, "\\??\\pipe\\a", 0xC0100000u) == good && ask_status(&a) == 0u && event_state(ev) == 1,
           "and over when a client comes");

    expect(ask(rd, s, ev, &a, 8) == pending && !event_state(ev) && ask(rd, s, 0, &a2, 8) == pending &&
               !dir_signalled(s) && pipe_control(s, VIBEOS_FSCTL_PIPE_PEEK, 0, 0, peek, 16) == good && peek[1] == 0u,
           "two reads of nothing, in whose way a peek is not");
    expect(pipe_io(1, c, "one", 3) == good && ask_status(&a) == 0u && ask_moved(&a) == 3u &&
               !memcmp(kf_uptr(a.buf), "one", 3) && event_state(ev) == 1 && ask_status(&a2) == 0x1234u &&
               !dir_signalled(s), "the first is given what comes, and says so by its event");
    expect(pipe_io(1, c, "two", 3) == good && ask_status(&a2) == 0u && ask_moved(&a2) == 3u &&
               !memcmp(kf_uptr(a2.buf), "two", 3) && dir_signalled(s), "the second what comes next, by the handle");
    expect(pipe_io(1, c, "now", 3) == good && ask(rd, s, ev, &a, 8) == good && ask_status(&a) == 0u &&
               ask_moved(&a) == 3u && event_state(ev) == 1, "a read of what is there is over at once");

    expect(ask(rd, s, ev, &a, 8) == pending && ask(rd, s, 0, &a2, 8) == pending &&
               nt(VIBEOS_NT_NR_NtCancelIoFileEx, s, a2.io, iosb, 0, 0) == good &&
               ask_status(&a2) == VIBEOS_STATUS_CANCELLED && ask_status(&a) == 0x1234u &&
               nt(VIBEOS_NT_NR_NtCancelIoFile, s, iosb, 0, 0, 0) == good &&
               ask_status(&a) == VIBEOS_STATUS_CANCELLED && event_state(ev) == 1, "one is cancelled, and then all");
    expect(nt(VIBEOS_NT_NR_NtCancelIoFileEx, s, 0, iosb, 0, 0) == ST(VIBEOS_STATUS_NOT_FOUND), "of which none is left");

    /* Two processes with the one end: what comes is the first asker's, though
     * the second is who looks first. */
    {
        const int other = kf_spawn(76, 76);
        uint64_t both[2] = { s, c };

        for (i = 0; i < 2u; i++) {
            vibeos_file_t *f = vibeos_fdtable_get(&ks_ps(me)->files, both[i] / 4u - 1u), *old = 0;

            vibeos_file_get(f);
            (void)vibeos_fdtable_install_at(&ks_ps(other)->files, both[i] / 4u - 1u, f, 0u, &old);
        }
        expect(ask(rd, s, ev, &a, 8) == pending, "a read of one process's");
        kf_set_current(other);
        expect(ask(rd, s, 0, &a2, 8) == pending && pipe_io(1, c, "1st", 3) == good && ask_status(&a2) == 0x1234u,
               "and one of another's on the same end does not take its turn");
        kf_set_current(me);
        (void)event_state(ev);   /* any call of its own: it writes its own answers */
        expect(event_state(ev) == 1 && ask_status(&a) == 0u && !memcmp(kf_uptr(a.buf), "1st", 3), "which it keeps");
        kf_set_current(other);
        expect(pipe_io(1, c, "2nd", 3) == good && ask_status(&a2) == 0u && !memcmp(kf_uptr(a2.buf), "2nd", 3) &&
                   nt(VIBEOS_NT_NR_NtClose, s, 0, 0, 0, 0) == good && nt(VIBEOS_NT_NR_NtClose, c, 0, 0, 0, 0) == good,
               "until it is over");
        kf_set_current(me);
    }

    /* More than the pipe holds: a write that goes in as it is read. */
    for (i = 0; i < big; i++) {
        ((uint8_t *)kf_uptr(w.buf))[i] = (uint8_t)(i % 251u);
    }
    expect(ask(wr, s, ev, &w, big) == pending && ask_status(&w) == 0x1234u, "a write with no room is pending");
    for (i = 0; got < big && i < 1000u && pipe_io(0, c, b, sizeof(b)) == good; i++) {
        uint32_t k;

        for (k = 0; k < g_pipe_info && (uint8_t)b[k] == (uint8_t)((got + k) % 251u); k++) {
        }
        if (k != g_pipe_info) {
            break;
        }
        got += k;
    }
    expect(got == big && ask_status(&w) == 0u && ask_moved(&w) == big && event_state(ev) == 1,
           "and over when the last of it is in, every byte in its place");

    for (i = 0; i < 20u && ask(rd, s, 0, &a2, 8) == pending; i++) {
    }
    expect(i == 16u, "a process has its share of what may be pending");
    expect(nt(VIBEOS_NT_NR_NtCancelIoFile, s, iosb, 0, 0, 0) == good && ask_status(&a2) == VIBEOS_STATUS_CANCELLED &&
               ask(rd, s, ev, &a, 8) == pending && nt(VIBEOS_NT_NR_NtClose, c, 0, 0, 0, 0) == good &&
               ask_status(&a) == VIBEOS_STATUS_PIPE_BROKEN && ask_moved(&a) == 0u, "a client gone ends a read");
    expect(ask(rd, s, ev, &a, 8) == ST(VIBEOS_STATUS_PIPE_BROKEN) && ask_status(&a) == 0x1234u && !event_state(ev),
           "and the next is refused, with nothing written");
    expect(pipe_control(s, VIBEOS_FSCTL_PIPE_DISCONNECT, 0, 0, 0, 0) == good &&
               ask(VIBEOS_NT_NR_NtFsControlFile, s, ev, &a, 0) == pending &&
               nt(VIBEOS_NT_NR_NtClose, s, 0, 0, 0, 0) == good && ask_status(&a) == VIBEOS_STATUS_CANCELLED,
           "closed, a listen is cancelled");

    /* A thread's go with it, and the pages of a write it had begun. */
    g_pipe_sync = 0;
    expect(pipe_make(&s, "\\??\\pipe\\b", 2, 1, 1, 3) == good && pipe_join(&c, "\\??\\pipe\\b", 0xC0100000u) == good &&
               ask(wr, s, ev, &w, big) == pending && ask(rd, s, 0, &a, 8) == pending, "a message longer than the pipe");
    g_pipe_sync = 0x20u;
    vibeos_nt_thread_exit(me);
    expect(ask_status(&a) == 0x1234u && ask_status(&w) == 0x1234u && nt(VIBEOS_NT_NR_NtClose, s, 0, 0, 0, 0) == good &&
               nt(VIBEOS_NT_NR_NtClose, c, 0, 0, 0, 0) == good && vibeos_pipe_in_use() == 0u,
           "a thread that ends leaves none behind");
}

/* ---- a directory watched (WO-118) ------------------------------------------------------------ */

static long watch_dir(const watch_t *w, uint64_t event, uint32_t len, uint32_t filter, int subtree) {
    uint64_t rest[5] = { w->iosb, len ? w->buf : 0u, len, filter, (uint64_t)subtree };

    ((uint64_t *)kf_uptr(w->iosb))[0] = 0x1234u;
    kf_next_sp(stack_args(rest, 5));
    return nt(VIBEOS_NT_NR_NtNotifyChangeDirectoryFile, w->h, event, 0, 0, 0);
}

static uint32_t watch_status(const watch_t *w) {
    (void)nt(VIBEOS_NT_NR_NtYieldExecution, 0, 0, 0, 0, 0);   /* any service: the answer is written on its way out */
    return (uint32_t)((uint64_t *)kf_uptr(w->iosb))[0];
}

/* Is the record at `at` this action and name, and where is the next (0: none)? */
static int record_is(const watch_t *w, uint32_t *at, uint32_t action, const char *name) {
    const uint8_t *r = (const uint8_t *)kf_uptr(w->buf) + *at;
    const uint32_t *d = (const uint32_t *)(const void *)r;

    *at = d[0] ? *at + d[0] : 0u;
    return d[1] == action && d[2] == 2u * strlen(name) && wide_is(r + 12, d[2], name);
}

static void make_later(void) {
    kf_on_wait(0);
    (void)lsys(83, lstr("/tmp/w/later"), 0755, 0);
}

static void t_watched_directory(void) {
    const long pending = ST(VIBEOS_STATUS_PENDING), good = ST(VIBEOS_STATUS_SUCCESS);
    const uint32_t names = 0x3u, all = 0x17Fu;
    watch_t w, w2;
    uint64_t info, ev, f, i2, e3, one, basic;
    uint32_t at = 0, i;
    long r;
    int me = fresh(71);

    e3 = kf_ualloc(16);
    w.iosb = kf_ualloc(16);
    w.buf = kf_ualloc(4096);
    w2.iosb = kf_ualloc(16);
    w2.buf = kf_ualloc(4096);
    expect(lsys(83, lstr("/tmp/w"), 0755, 0) == 0 && lsys(83, lstr("/tmp/w/sub"), 0755, 0) == 0 &&
               create_file(&w.h, &info, 0x80100000u, "\\??\\C:\\tmp\\w", 1, 0x1) == good &&
               create_event(&ev, 0x001F0003u, 0, 1, 0) == good, "a directory, open, and an event");
    expect(watch_dir(&w, ev, 4096, 0, 0) == ST(VIBEOS_STATUS_INVALID_PARAMETER) &&
               watch_dir(&w, ev, 4096, 0xFFFFFFFFu, 0) == ST(VIBEOS_STATUS_INVALID_PARAMETER),
           "no filter, or one there is not, is refused");
    expect(watch_dir(&w, ev, 4096, all, 0) == pending && watch_status(&w) == 0x1234u && !event_state(ev),
           "a watch is pending, and says nothing yet");
    (void)lsys(83, lstr("/tmp/w/hoo"), 0755, 0);
    expect(watch_status(&w) == 0u && event_state(ev) == 1 && ((uint64_t *)kf_uptr(w.iosb))[1] == 0x12u &&
               record_is(&w, &at, 1u, "hoo") && at == 0u && !dir_signalled(w.h), "a directory made in it: its name, added");
    (void)lsys(84, lstr("/tmp/w/hoo"), 0, 0);
    (void)lsys(85, lstr("/tmp/w/new"), 0644, 0);
    (void)lsys(82 /* rename */, lstr("/tmp/w/new"), lstr("/tmp/w/newer"), 0);
    (void)lsys(82, lstr("/tmp/w/newer"), lstr("/tmp/w/sub/gone"), 0);
    (void)lsys(83, lstr("/tmp/w/sub/deep"), 0755, 0);
    kf_cpu(4, 0);
    expect(watch_dir(&w, 0, 4096, names, 1) == pending && watch_status(&w) == 0u && record_is(&w, &at, 2u, "hoo") &&
               record_is(&w, &at, 1u, "new") && record_is(&w, &at, 4u, "new") && record_is(&w, &at, 5u, "newer") &&
               record_is(&w, &at, 2u, "newer") && at == 0u,
           "what happened between two calls is told by the second: a rename by both names, a move away as a name "
           "gone, and nothing of below, which the first did not ask for");
    expect(watch_dir(&w, 0, 4096, names, 0) == pending && !dir_signalled(w.h), "with no event, the handle waits");
    kf_on_wait(make_later);
    expect(nt(VIBEOS_NT_NR_NtWaitForSingleObject, w.h, 0, 0, 0, 0) == good &&
               (uint32_t)((uint64_t *)kf_uptr(w.iosb))[0] == 0u && record_is(&w, &at, 1u, "later"),
           "and is signalled once the answer is written");
    expect(watch_dir(&w, 0, 0, names, 0) == pending && lsys(84, lstr("/tmp/w/later"), 0, 0) == 0 &&
               watch_status(&w) == VIBEOS_STATUS_NOTIFY_ENUM_DIR && ((uint64_t *)kf_uptr(w.iosb))[1] == 0u &&
               dir_signalled(w.h), "no buffer: that something changed, and to look");

    /* A handle whose first call had no buffer never says what, buffer or not. */
    expect(create_file(&w2.h, &info, 0x80100000u, "\\??\\C:\\tmp\\w", 1, 0x1) == good &&
               watch_dir(&w2, 0, 0, 0x4u, 0) == pending &&
               create_file(&i2, &info, 0x00100100u, "\\??\\C:\\tmp\\w\\sub", 1, 0x20) == good, "a watch of attributes");
    basic = kf_ualloc(40);
    memset(kf_uptr(basic), 0, 40);
    ((uint32_t *)kf_uptr(basic))[8] = 0x80u;
    expect(file_info(1, i2, basic, 40, 4, &one) == good &&
               watch_status(&w2) == VIBEOS_STATUS_NOTIFY_ENUM_DIR, "attributes set to what they were are told");
    expect(watch_dir(&w2, 0, 4096, 0x4u, 0) == pending &&
               file_info(1, i2, basic, 40, 4, &one) == good &&
               watch_status(&w2) == VIBEOS_STATUS_NOTIFY_ENUM_DIR && ((uint64_t *)kf_uptr(w2.iosb))[1] == 0u,
           "and still only that something changed");
    (void)nt(VIBEOS_NT_NR_NtClose, w2.h, 0, 0, 0, 0);
    (void)nt(VIBEOS_NT_NR_NtClose, i2, 0, 0, 0, 0);

    /* Its own filter, and everything below. */
    expect(create_file(&w2.h, &info, 0x80100000u, "\\??\\C:\\tmp\\w", 1, 0x1) == good &&
               watch_dir(&w2, 0, 4096, 0x18u, 1) == pending, "a second watch, of what is written, with the subtree");
    f = (uint64_t)lsys(2 /* open */, lstr("/tmp/w/sub/gone"), 1, 0);
    one = kf_ualloc(8);
    (void)lsys(1, f, one, 4);
    (void)lsys(1, f, one, 4);
    expect(watch_status(&w2) == 0u && record_is(&w2, &at, 3u, "sub\\gone") && at == 0u,
           "a file further down, by its path from here, once for two writes");
    (void)watch_dir(&w2, 0, 4096, 0x18u, 1);
    (void)lsys(83, lstr("/tmp/w/other"), 0755, 0);
    expect(watch_status(&w2) == 0x1234u, "a name is not what it asked for");
    expect(watch_dir(&w, 0, 4096, names, 0) == pending && watch_status(&w) == 0u && record_is(&w, &at, 3u, "sub") &&
               record_is(&w, &at, 1u, "other") && at == 0u, "and is told, after the attributes, to the watch that did");

    /* Cancelled, by a call and by a close. */
    expect(nt(VIBEOS_NT_NR_NtCancelIoFileEx, w2.h, w2.iosb, e3, 0, 0) == good &&
               watch_status(&w2) == VIBEOS_STATUS_CANCELLED, "one cancelled says so");
    (void)watch_dir(&w2, 0, 4096, 0x18u, 1);
    expect(nt(VIBEOS_NT_NR_NtClose, w2.h, 0, 0, 0, 0) == good &&
               (uint32_t)((uint64_t *)kf_uptr(w2.iosb))[0] == VIBEOS_STATUS_CANCELLED, "as does a handle closed");

    /* Another process makes the change: this one's memory is written by itself. */
    (void)watch_dir(&w, ev, 4096, names, 0);
    kf_set_current(kf_spawn(72, 72));
    (void)lsys(83, lstr("/tmp/w/theirs"), 0755, 0);
    (void)nt(VIBEOS_NT_NR_NtYieldExecution, 0, 0, 0, 0, 0);
    kf_set_current(me);
    expect((uint32_t)((uint64_t *)kf_uptr(w.iosb))[0] == 0x1234u, "another process's service answers nobody else");
    expect(watch_status(&w) == 0u && event_state(ev) == 1, "its own does");

    /* More than is kept is said, not cut. */
    for (i = 0; i < 200u; i++) {
        char p[32];

        (void)snprintf(p, sizeof(p), "/tmp/w/many%u", i);
        (void)lsys(83, lstr(p), 0755, 0);
        (void)lsys(84, lstr(p), 0, 0);
    }
    (void)watch_dir(&w, 0, 4096, names, 0);
    expect(watch_status(&w) == VIBEOS_STATUS_NOTIFY_ENUM_DIR, "too much happened to say what: look");

    for (i = 0, r = pending; i < 64u && r == pending; i++) {
        r = watch_dir(&w, 0, 4096, names, 0);
    }
    expect(r == ST(VIBEOS_STATUS_INSUFFICIENT_RESOURCES) && i == 17u, "a process has a quarter of the table");
    (void)nt(VIBEOS_NT_NR_NtCancelIoFile, w.h, e3, 0, 0, 0);
    (void)watch_dir(&w, 0, 4096, names, 0);
    vibeos_nt_thread_exit(me);
    (void)lsys(83, lstr("/tmp/w/after"), 0755, 0);
    expect(watch_status(&w) == 0x1234u, "what a thread asked for ends with it");

    expect(lsys(83, lstr("/tmp/w3"), 0755, 0) == 0 &&
               create_file(&w2.h, &info, 0x80100000u, "\\??\\C:\\tmp\\w3", 1, 0x1) == good &&
               watch_dir(&w2, 0, 4096, names, 0) == pending && lsys(84, lstr("/tmp/w3"), 0, 0) == 0 &&
               watch_status(&w2) == VIBEOS_STATUS_DELETE_PENDING, "the watched directory itself deleted");
    expect(create_file(&i2, &info, 0x80100000u, "\\??\\C:\\tmp\\w\\sub\\gone", 1, 0x40) == good, "a file");
    w2.h = i2;
    expect(watch_dir(&w2, 0, 4096, names, 0) == ST(VIBEOS_STATUS_INVALID_PARAMETER), "is not watched so");
}

int test_nt_abi(void) {
    g_fail = 0;
    t_watched_directory();
    t_registry();
    t_dispatch_refusals();
    t_write_file();
    t_process();
    t_system();
    t_absolute_wait();
    t_pipes();
    t_mailslots();
    t_display();
    t_long_names();
    t_pipes_not_waited_for();
    t_file_port();
    t_blocks();
    t_events();
    t_spawn_utf8();
    t_spawn_split();
    t_open_process_recycled();
    t_open_thread_recycled();
    t_dup_other_fault();
    t_dup_from_other();
    t_dup_self();
    t_open_ended();
    t_jobs();
    t_process_classes();
    t_mutants();
    t_namespace();
    t_semaphores();
    t_delay();
    t_handles_and_names();
    t_query_object();
    t_signal_and_wait();
    t_read_write_file();
    t_nt_file_sequence();
    t_file_information();
    t_small_file_services();
    t_query_directory();
    t_names();
    t_share_and_locks();
    t_handle_rights();
    t_write_permissions();
    t_delete_follows_file();
    t_names_swapped();
    t_nt_chroot();
    t_create_thread();
    t_thread_nproc();
    t_remote_thread();
    t_spawn_extra();
    t_spawn_quota();
    t_spawn_waits();
    t_thread_name();
    t_thread_info();
    t_timers();
    t_apcs();
    t_apc_fpu();
    t_raise_exception();
    t_create_file();
    t_sections();
    t_windows_dir();
    t_open_file_permissions();
    t_object_share();
    t_user_share();
    t_virtual_memory();
    t_write_watch_read();
    t_prefetch();
    t_remote_memory();
    t_reg_keys();
    t_reg_links();
    t_reg_hives();
    t_reg_settle();
    t_reg_watch();
    t_reg_full_table();
    t_open_process_cred();
    t_terminate_zombie_leader();
    t_reg_rights();
    t_placeholders();
    t_data_sections();
    t_section_ex();
    t_io_completion();
    t_alert_by_thread_id();
    return g_fail ? -1 : 0;
}
