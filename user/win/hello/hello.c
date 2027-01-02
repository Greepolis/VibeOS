/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The first Windows program Giano OS runs (docs/abi/windows.md W1).
 *
 * A PE32+ console executable built by mingw-w64, importing only our ntdll. It
 * asks each W1 service a question whose answer it can check, and prints one
 * line on the console through NtWriteFile: NT_HELLO_OK when every answer was
 * right, NT_HELLO_FAIL and the first that was not otherwise. The boot gate
 * reads that line - a program that merely started would print nothing at all.
 *
 * What each check is for:
 *  - %gs:0x30 is the TEB and points to itself: the kernel's swapgs, and the TEB
 *    it built. gs:0x60 is the PEB, which is where ntdll found this program.
 *  - ProcessBasicInformation names the same PEB and a process id: the kernel's
 *    process and the block it mapped agree.
 *  - the system time is after 1970, in 1601's count: the epoch conversion.
 *  - the performance counter runs at the frequency it says.
 *  - SystemBasicInformation says a page is 4096 bytes and there is a processor.
 *  - memory from NtAllocateVirtualMemory is there on first touch, for this
 *    program's store and for the kernel's into a page nobody touched; a
 *    reservation is committed a page at a time, protected, decommitted and
 *    released, each as NtQueryVirtualMemory reports it (W3).
 *  - a section of memory alone has two views that are one memory, and both
 *    unmap (W3 step 5).
 *  - a service no step has written answers STATUS_NOT_IMPLEMENTED, as Linux's
 *    syscall 1999 answers ENOSYS: the count the boot reports is seen moving.
 *  - an absolute address the linker wrote into read-only data points where the
 *    code says the object is: the program is linked at mingw's default base,
 *    0x140000000 - Wine's test programs' too - which is no user address here,
 *    so the kernel moves it and applies its base relocations (W2). */

#include "vibeos_ntdll.h"

static uint32_t g_len(const char *s) {
    uint32_t n = 0;
    while (s[n]) {
        n++;
    }
    return n;
}

static void say(const char *line) {
    uint64_t teb = vibeos_nt_teb();
    uint64_t peb = vibeos_nt_rd64(teb + VIBEOS_TEB_PEB);
    uint64_t params = vibeos_nt_rd64(peb + VIBEOS_PEB_PROCESS_PARAMS);
    uint64_t out = vibeos_nt_rd64(params + VIBEOS_RUPP_STD_OUTPUT);
    vibeos_nt_iosb_t iosb;

    (void)NtWriteFile(out, 0, 0, 0, &iosb, line, g_len(line), 0, 0);
}

static int fail(const char *line) {
    say(line);
    return 1;
}

/* From our msvcrt.dll, which ntdll's loader brings in from /win (W2). */
__declspec(dllimport) int printf(const char *format, ...);
__declspec(dllimport) void *malloc(size_t n);
__declspec(dllimport) void free(void *p);

static int g_target;
/* Written by the linker as an absolute address; right only once relocated.
 * volatile, so the compiler reads it rather than folding the comparison. */
static int *const volatile g_target_ptr = &g_target;

/* Virtual memory (W3): committed memory made on first touch - by this program's
 * store, and by the kernel's, which has to accept a page nobody has touched yet
 * - a reservation committed a page at a time, a protection changed, a decommit
 * and a release, each checked through NtQueryVirtualMemory. Null, or the
 * failure line. */
static const char *vm_check(void) {
    vibeos_nt_memory_basic_t m;
    volatile uint8_t *p;
    uint64_t base = 0, size = 0x10000u, got = 0, b2 = 0, s2 = 0x10000u, c, cs;
    uint32_t old = 0;
    int64_t *t;

    if (NtAllocateVirtualMemory(VIBEOS_NT_CURRENT_PROCESS, &base, 0, &size,
                                VIBEOS_NT_MEM_RESERVE | VIBEOS_NT_MEM_COMMIT,
                                VIBEOS_NT_PAGE_READWRITE) != VIBEOS_STATUS_SUCCESS ||
        base == 0u || (base & 0xFFFFu) != 0u || size != 0x10000u) {
        return "NT_HELLO_FAIL vm_allocate\n";
    }
    p = (volatile uint8_t *)(uintptr_t)base;
    p[0x3123] = 0x5Au;
    if (p[0x3123] != 0x5Au || p[0x5000] != 0u) {
        return "NT_HELLO_FAIL vm_first_touch\n";
    }
    /* The kernel stores into a committed page nobody has touched. */
    t = (int64_t *)(uintptr_t)(base + 0x8000u);
    if (NtQuerySystemTime(t) != VIBEOS_STATUS_SUCCESS || (uint64_t)*t < VIBEOS_NT_EPOCH_DELTA) {
        return "NT_HELLO_FAIL vm_kernel_store\n";
    }
    if (NtQueryVirtualMemory(VIBEOS_NT_CURRENT_PROCESS, base + 0x10u, VIBEOS_NT_MEMORY_BASIC_INFORMATION,
                             &m, sizeof(m), &got) != VIBEOS_STATUS_SUCCESS || got != sizeof(m) ||
        m.base_address != base || m.allocation_base != base || m.region_size != 0x10000u ||
        m.state != VIBEOS_NT_MEM_COMMIT || m.protect != VIBEOS_NT_PAGE_READWRITE ||
        m.type != VIBEOS_NT_MEM_PRIVATE) {
        return "NT_HELLO_FAIL vm_query\n";
    }
    c = base;
    cs = 0x1000u;
    if (NtProtectVirtualMemory(VIBEOS_NT_CURRENT_PROCESS, &c, &cs, VIBEOS_NT_PAGE_READONLY, &old) !=
            VIBEOS_STATUS_SUCCESS || old != VIBEOS_NT_PAGE_READWRITE ||
        NtQueryVirtualMemory(VIBEOS_NT_CURRENT_PROCESS, base, VIBEOS_NT_MEMORY_BASIC_INFORMATION,
                             &m, sizeof(m), &got) != VIBEOS_STATUS_SUCCESS ||
        m.protect != VIBEOS_NT_PAGE_READONLY || m.region_size != 0x1000u) {
        return "NT_HELLO_FAIL vm_protect\n";
    }
    /* A reservation, then one page of it. */
    if (NtAllocateVirtualMemory(VIBEOS_NT_CURRENT_PROCESS, &b2, 0, &s2, VIBEOS_NT_MEM_RESERVE,
                                VIBEOS_NT_PAGE_READWRITE) != VIBEOS_STATUS_SUCCESS ||
        b2 == base || (b2 & 0xFFFFu) != 0u) {
        return "NT_HELLO_FAIL vm_reserve\n";
    }
    c = b2 + 0x4000u;
    cs = 0x10u;
    if (NtAllocateVirtualMemory(VIBEOS_NT_CURRENT_PROCESS, &c, 0, &cs, VIBEOS_NT_MEM_COMMIT,
                                VIBEOS_NT_PAGE_READWRITE) != VIBEOS_STATUS_SUCCESS ||
        c != b2 + 0x4000u || cs != 0x1000u) {
        return "NT_HELLO_FAIL vm_commit\n";
    }
    p = (volatile uint8_t *)(uintptr_t)c;
    p[0xFFF] = 0xA5u;
    if (p[0xFFF] != 0xA5u ||
        NtQueryVirtualMemory(VIBEOS_NT_CURRENT_PROCESS, b2, VIBEOS_NT_MEMORY_BASIC_INFORMATION,
                             &m, sizeof(m), &got) != VIBEOS_STATUS_SUCCESS ||
        m.state != VIBEOS_NT_MEM_RESERVE || m.region_size != 0x4000u) {
        return "NT_HELLO_FAIL vm_reserved_query\n";
    }
    cs = 0x1000u;
    if (NtFreeVirtualMemory(VIBEOS_NT_CURRENT_PROCESS, &c, &cs, VIBEOS_NT_MEM_DECOMMIT) !=
            VIBEOS_STATUS_SUCCESS ||
        NtQueryVirtualMemory(VIBEOS_NT_CURRENT_PROCESS, c, VIBEOS_NT_MEMORY_BASIC_INFORMATION,
                             &m, sizeof(m), &got) != VIBEOS_STATUS_SUCCESS ||
        m.state != VIBEOS_NT_MEM_RESERVE) {
        return "NT_HELLO_FAIL vm_decommit\n";
    }
    s2 = 0;
    size = 0;
    if (NtFreeVirtualMemory(VIBEOS_NT_CURRENT_PROCESS, &b2, &s2, VIBEOS_NT_MEM_RELEASE) !=
            VIBEOS_STATUS_SUCCESS || s2 != 0x10000u ||
        NtFreeVirtualMemory(VIBEOS_NT_CURRENT_PROCESS, &base, &size, VIBEOS_NT_MEM_RELEASE) !=
            VIBEOS_STATUS_SUCCESS ||
        NtQueryVirtualMemory(VIBEOS_NT_CURRENT_PROCESS, base, VIBEOS_NT_MEMORY_BASIC_INFORMATION,
                             &m, sizeof(m), &got) != VIBEOS_STATUS_SUCCESS ||
        m.state != VIBEOS_NT_MEM_FREE) {
        return "NT_HELLO_FAIL vm_release\n";
    }
    /* This program's own code: a page of an image, whose allocation starts
     * where its headers are (WO-019). */
    if (NtQueryVirtualMemory(VIBEOS_NT_CURRENT_PROCESS, (uint64_t)(uintptr_t)&vm_check,
                             VIBEOS_NT_MEMORY_BASIC_INFORMATION, &m, sizeof(m), &got) !=
            VIBEOS_STATUS_SUCCESS ||
        m.type != VIBEOS_NT_MEM_IMAGE || m.allocation_base == m.base_address ||
        *(const uint16_t *)(uintptr_t)m.allocation_base != 0x5A4Du) {
        return "NT_HELLO_FAIL vm_image\n";
    }
    return 0;
}

/* Sections (W3 step 5): one of memory alone, two views of it, and a store
 * through one read back through the other - the views are one memory - then
 * NtQuerySection's size and both views unmapped. Null, or the failure line. */
/* A page of the program's own data: copy-on-write to VirtualQuery until it is
 * stored into, and the process's from then on. */
static const char *image_check(void) {
    static volatile uint8_t data[0x3000] = { 1 };
    const uint64_t page = ((uint64_t)(uintptr_t)data + 0xFFFu) & ~0xFFFull;
    vibeos_nt_memory_basic_t m[3];
    uint64_t at = page, len = 0x1000u, got = 0;
    uint32_t old = 0, i;

    for (i = 0; i < 3u; i++) {
        if (NtQueryVirtualMemory(VIBEOS_NT_CURRENT_PROCESS, page, VIBEOS_NT_MEMORY_BASIC_INFORMATION, &m[i],
                                 sizeof(m[i]), &got) != VIBEOS_STATUS_SUCCESS) {
            return "NT_HELLO_FAIL image_query\n";
        }
        if (i == 0u) {
            *(volatile uint8_t *)(uintptr_t)page = 7;
        } else if (i == 1u &&
                   (NtProtectVirtualMemory(VIBEOS_NT_CURRENT_PROCESS, &at, &len, VIBEOS_NT_PAGE_READONLY, &old) !=
                        VIBEOS_STATUS_SUCCESS || old != VIBEOS_NT_PAGE_READWRITE ||
                    NtProtectVirtualMemory(VIBEOS_NT_CURRENT_PROCESS, &at, &len, VIBEOS_NT_PAGE_WRITECOPY, &old) !=
                        VIBEOS_STATUS_SUCCESS)) {
            return "NT_HELLO_FAIL image_protect\n";
        }
    }
    return m[0].protect == VIBEOS_NT_PAGE_WRITECOPY && m[1].protect == VIBEOS_NT_PAGE_READWRITE &&
                   m[1].region_size == 0x1000u && m[2].protect == VIBEOS_NT_PAGE_READWRITE
               ? 0 : "NT_HELLO_FAIL image_written\n";
}

static const char *sec_check(void) {
    vibeos_nt_section_basic_t sb;
    volatile uint8_t *a, *b;
    uint64_t sec = 0, ba = 0, sa = 0, bb = 0, sz = 0, got = 0;
    int64_t size = 0x3000, off = 0;

    if (NtCreateSection(&sec, 0x000F001Fu, 0, &size, VIBEOS_NT_PAGE_READWRITE, 0x08000000u, 0) !=
        VIBEOS_STATUS_SUCCESS) {
        return "NT_HELLO_FAIL sec_create\n";
    }
    if (NtMapViewOfSection(sec, VIBEOS_NT_CURRENT_PROCESS, &ba, 0, 0, &off, &sa, 1, 0,
                           VIBEOS_NT_PAGE_READWRITE) != VIBEOS_STATUS_SUCCESS ||
        NtMapViewOfSection(sec, VIBEOS_NT_CURRENT_PROCESS, &bb, 0, 0, 0, &sz, 1, 0,
                           VIBEOS_NT_PAGE_READWRITE) != VIBEOS_STATUS_SUCCESS ||
        ba == bb || sa != 0x3000u || sz != 0x3000u) {
        return "NT_HELLO_FAIL sec_map\n";
    }
    a = (volatile uint8_t *)(uintptr_t)ba;
    b = (volatile uint8_t *)(uintptr_t)bb;
    a[0x2345] = 0x6Bu;
    if (b[0x2345] != 0x6Bu || b[0x1000] != 0u) {
        return "NT_HELLO_FAIL sec_shared\n";
    }
    if (NtQuerySection(sec, VIBEOS_NT_SECTION_BASIC_INFORMATION, &sb, sizeof(sb), &got) !=
            VIBEOS_STATUS_SUCCESS || sb.size != 0x3000u || got != sizeof(sb)) {
        return "NT_HELLO_FAIL sec_query\n";
    }
    {
        /* Below four gigabytes, by ZeroBits and by requirements (WO-001): on the
         * machine that is over the kernel's own map, so what is stored there
         * and read back has to be this program's. */
        vibeos_nt_mem_address_requirements_t where = { 0, 0x20000FFFull, 0 };
        vibeos_nt_mem_ext_param_t param = { VIBEOS_NT_MEM_EXT_ADDRESS_REQUIREMENTS, (uint64_t)(uintptr_t)&where };
        uint64_t low = 0, lows = 0x20000u, view = 0, views = 0;

        if (NtAllocateVirtualMemory(VIBEOS_NT_CURRENT_PROCESS, &low, 3u, &lows,
                                    VIBEOS_NT_MEM_RESERVE | VIBEOS_NT_MEM_COMMIT, VIBEOS_NT_PAGE_READWRITE) !=
                VIBEOS_STATUS_SUCCESS || low == 0u || low + lows > 0x20000000ull) {
            return "NT_HELLO_FAIL low_alloc\n";
        }
        *(volatile uint64_t *)(uintptr_t)(low + 0x1FFF8u) = 0x10Eu;
        if (NtMapViewOfSectionEx(sec, VIBEOS_NT_CURRENT_PROCESS, &view, 0, &views, 0, VIBEOS_NT_PAGE_READWRITE,
                                 &param, 1u) != VIBEOS_STATUS_SUCCESS || view == 0u ||
            view + views > 0x20001000ull || (view >= low && view < low + lows)) {
            return "NT_HELLO_FAIL low_view\n";
        }
        *(volatile uint8_t *)(uintptr_t)(view + 0x2346u) = 0x77u;
        if (b[0x2346] != 0x77u || *(volatile uint8_t *)(uintptr_t)(view + 0x2345u) != 0x6Bu ||
            *(volatile uint64_t *)(uintptr_t)(low + 0x1FFF8u) != 0x10Eu ||
            *(volatile uint64_t *)(uintptr_t)low != 0u) {
            return "NT_HELLO_FAIL low_memory\n";
        }
        lows = 0;
        if (NtUnmapViewOfSection(VIBEOS_NT_CURRENT_PROCESS, view) != VIBEOS_STATUS_SUCCESS ||
            NtFreeVirtualMemory(VIBEOS_NT_CURRENT_PROCESS, &low, &lows, VIBEOS_NT_MEM_RELEASE) !=
                VIBEOS_STATUS_SUCCESS) {
            return "NT_HELLO_FAIL low_free\n";
        }
    }
    if (NtUnmapViewOfSection(VIBEOS_NT_CURRENT_PROCESS, ba) != VIBEOS_STATUS_SUCCESS ||
        NtUnmapViewOfSection(VIBEOS_NT_CURRENT_PROCESS, bb + 0x1000u) != VIBEOS_STATUS_SUCCESS ||
        NtUnmapViewOfSection(VIBEOS_NT_CURRENT_PROCESS, ba) != VIBEOS_STATUS_NOT_MAPPED_VIEW ||
        NtClose(sec) != VIBEOS_STATUS_SUCCESS) {
        return "NT_HELLO_FAIL sec_unmap\n";
    }
    return 0;
}

/* A second thread (W5 step 1): it runs, on its own TEB, in this process's
 * memory - it stores what it was given where the first thread reads it - and
 * its handle is signalled when it returns. */
static const uint8_t g_untouched[0x3000] = { [0 ... 0x2FFF] = 0x5Au };   /* WO-018: read by nobody but the kernel */

static volatile uint64_t g_thread_saw;
static volatile uint64_t g_thread_teb, g_thread_self;

/* What a creator writes into its suspended child: the child's own image has it
 * when it runs (WO-017). */
static volatile uint32_t g_from_creator;

static uint32_t thread_routine(void *param) {
    g_thread_teb = vibeos_nt_teb();
    g_thread_self = vibeos_nt_rd64(vibeos_nt_teb() + VIBEOS_TEB_SELF);   /* gone with the thread */
    g_thread_saw = (uint64_t)(uintptr_t)param;
    return 42u;
}

/* Suspends itself, and says so once somebody has resumed it. */
static uint32_t suspend_routine(void *param) {
    (void)NtSuspendThread((uint64_t)-2, 0);
    g_thread_saw = (uint64_t)(uintptr_t)param;
    return 0;
}

/* WO-007: one that spins for ever, and where its maker sends it instead. */
static volatile uint32_t g_spins, g_landed;

static uint32_t spin_routine(void *param) {
    (void)param;
    while (g_landed == 0u) {
        g_spins++;
    }
    return 0;
}

static void landed_routine(void) {
    g_landed = 1;
    (void)NtTerminateThread((uint64_t)-2, 0);
}

static const char *thread_context_check(void) {
    static uint8_t ctx[0x4D0] __attribute__((aligned(16)));
    const uint64_t spin = (uint64_t)(uintptr_t)spin_routine;
    int64_t wait20 = -200000;
    uint64_t th = 0;
    uint32_t look;

    if (NtCreateThreadEx(&th, 0x001FFFFFu, 0, VIBEOS_NT_CURRENT_PROCESS, (void *)spin_routine, 0, 0, 0, 0, 0, 0) !=
        VIBEOS_STATUS_SUCCESS) {
        return "NT_HELLO_FAIL thread_context_create\n";
    }
    for (look = 0; g_spins == 0u && look < 500u; look++) {
        (void)NtDelayExecution(0, &wait20);
    }
    *(uint32_t *)(ctx + 0x30) = 0x0010000Bu;   /* CONTEXT_FULL */
    if (NtGetContextThread(th, ctx) != VIBEOS_STATUS_SUCCESS || *(uint64_t *)(ctx + 0xF8) - spin >= 64u) {
        return "NT_HELLO_FAIL thread_context_get\n";
    }
    *(uint64_t *)(ctx + 0xF8) = (uint64_t)(uintptr_t)landed_routine;
    *(uint64_t *)(ctx + 0x98) = (*(uint64_t *)(ctx + 0x98) & ~15ull) - 8u;   /* Rsp, as a call leaves it */
    if (NtSetContextThread(th, ctx) != VIBEOS_STATUS_SUCCESS ||
        NtWaitForSingleObject(th, 0, 0) != VIBEOS_STATUS_SUCCESS || g_landed != 1u) {
        return "NT_HELLO_FAIL thread_context_set\n";
    }
    (void)NtClose(th);
    return 0;
}

static volatile uint64_t g_apc_args;

/* W5 step 5: a vectored handler. An access violation at address 0 is taken by
 * stepping over the seven-byte load that made it; a software exception with
 * our own code is continued where it was raised. */
static volatile uint64_t g_fault_addr = 1;
static volatile uint32_t g_raised, g_guards, g_steps;
static volatile uint64_t g_guard_at;

static int32_t vectored(void *pointers) {
    uint8_t *rec = (uint8_t *)(uintptr_t)((uint64_t *)pointers)[0];
    uint8_t *ctx = (uint8_t *)(uintptr_t)((uint64_t *)pointers)[1];
    uint32_t code = *(uint32_t *)rec;

    if (code == VIBEOS_STATUS_ACCESS_VIOLATION) {
        g_fault_addr = *(uint64_t *)(rec + 0x28);   /* ExceptionInformation[1] */
        *(uint64_t *)(ctx + 0xF8) += 7u;            /* Rip past movl 0x0, %eax */
        return -1;                                  /* EXCEPTION_CONTINUE_EXECUTION */
    }
    if (code == 0xE0000042u) {
        g_raised++;
        return -1;
    }
    if (code == 0x80000001u) {                      /* STATUS_GUARD_PAGE_VIOLATION */
        g_guard_at = *(uint64_t *)(rec + 0x28);
        g_guards++;
        return -1;
    }
    if (code == 0x80000004u) {                      /* STATUS_SINGLE_STEP */
        if (++g_steps < 3u) {
            *(uint32_t *)(ctx + 0x44) |= 0x100u;    /* EFlags.TF: one more */
        }
        return -1;
    }
    return 0;                                       /* EXCEPTION_CONTINUE_SEARCH */
}

static const char *exception_check(void) {
    void *h = RtlAddVectoredExceptionHandler(1, (void *)vectored);
    uint64_t rec[19] = { 0xE0000042u };
    uint32_t seen;

    if (!h) {
        return "NT_HELLO_FAIL exc_add\n";
    }
    /* A load from address 0, encoded so its length is known: 8b 04 25 00 00 00 00. */
    __asm__ __volatile__(".byte 0x8b, 0x04, 0x25, 0x00, 0x00, 0x00, 0x00" ::: "rax", "memory");
    if (g_fault_addr != 0u) {
        return "NT_HELLO_FAIL exc_fault\n";
    }
    RtlRaiseException(rec);
    seen = g_raised;
    if (seen != 1u) {
        return "NT_HELLO_FAIL exc_raise\n";
    }
    {
        /* WO-003: a guard page faults once and is ordinary memory after. */
        uint64_t base = 0, size = 0x1000;
        volatile uint32_t *p;

        if (NtAllocateVirtualMemory(VIBEOS_NT_CURRENT_PROCESS, &base, 0, &size,
                                    VIBEOS_NT_MEM_RESERVE | VIBEOS_NT_MEM_COMMIT,
                                    VIBEOS_NT_PAGE_READWRITE | VIBEOS_NT_PAGE_GUARD) != VIBEOS_STATUS_SUCCESS) {
            return "NT_HELLO_FAIL guard_alloc\n";
        }
        p = (volatile uint32_t *)(uintptr_t)(base + 0x20u);
        *p = 7u;
        *p += 1u;
        if (g_guards != 1u || g_guard_at != base + 0x20u || *p != 8u) {
            return "NT_HELLO_FAIL guard_page\n";
        }
    }
    /* WO-010: the step after popf sets TF, and two more the handler asks for. */
    __asm__ __volatile__("pushfq; orq $0x100, (%%rsp); popfq; nop; nop; nop; nop; nop; nop" : : : "cc", "memory");
    if (g_steps != 3u) {
        return "NT_HELLO_FAIL single_step\n";
    }
    if (RtlRemoveVectoredExceptionHandler(h) == 0u) {
        return "NT_HELLO_FAIL exc_remove\n";
    }
    return 0;
}

static void apc_routine(uint64_t a, uint64_t b, uint64_t c) {
    g_apc_args = a * 100u + b * 10u + c;
}

/* W5 step 6: the image's TLS. No C runtime is linked to supply _tls_used, so
 * the directory is written here; ld points the TLS data directory at the
 * symbol of that name. The template holds 0x7150; each thread's copy is its own. */
__attribute__((section(".tls$AAA"))) volatile uint64_t g_tls_var = 0x7150u;
__attribute__((section(".tls$ZZZ"))) uint8_t g_tls_end;
uint32_t _tls_index = 0xFFFFFFFFu;
static volatile uint32_t g_tls_process_attached, g_tls_attaches;   /* threads' */

static void tls_callback(uint64_t base, uint32_t reason, void *unused) {
    (void)base;
    (void)unused;
    if (reason == 1u) {
        g_tls_process_attached = 1;
    } else if (reason == 2u) {
        g_tls_attaches++;
    }
}

static void (*const g_tls_callbacks[2])(uint64_t, uint32_t, void *) = { tls_callback, 0 };
const struct {
    uint64_t start, end, index, callbacks;
    uint32_t zero, flags;
} _tls_used = {
    (uint64_t)(uintptr_t)&g_tls_var, (uint64_t)(uintptr_t)&g_tls_end,
    (uint64_t)(uintptr_t)&_tls_index, (uint64_t)(uintptr_t)g_tls_callbacks, 0, 0,
};

static volatile uint64_t *tls_var_here(void) {
    uint64_t *array = (uint64_t *)(uintptr_t)vibeos_nt_rd64(vibeos_nt_teb() + VIBEOS_TEB_TLS_POINTER);
    return (volatile uint64_t *)(uintptr_t)(array[_tls_index] +
                                            ((uint64_t)(uintptr_t)&g_tls_var - _tls_used.start));
}

static volatile uint64_t g_tls_thread_saw;

static uint32_t tls_routine(void *unused) {
    (void)unused;
    g_tls_thread_saw = *tls_var_here();
    *tls_var_here() = 2;
    return 0;
}

static const char *tls_check(void) {
    uint64_t th = 0;
    uint32_t before = g_tls_attaches;

    if (_tls_index != 0u) {
        return "NT_HELLO_FAIL tls_index\n";
    }
    if (!g_tls_process_attached) {
        return "NT_HELLO_FAIL tls_callback\n";
    }
    if (*tls_var_here() != 0x7150u) {
        return "NT_HELLO_FAIL tls_template\n";
    }
    *tls_var_here() = 1;
    if (NtCreateThreadEx(&th, 0x001FFFFFu, 0, VIBEOS_NT_CURRENT_PROCESS, (void *)tls_routine, 0, 0, 0, 0,
                         0, 0) != VIBEOS_STATUS_SUCCESS ||
        NtWaitForSingleObject(th, 0, 0) != VIBEOS_STATUS_SUCCESS) {
        return "NT_HELLO_FAIL tls_thread_create\n";
    }
    (void)NtClose(th);
    if (g_tls_thread_saw != 0x7150u || *tls_var_here() != 1u || g_tls_attaches != before + 1u) {
        return "NT_HELLO_FAIL tls_thread\n";
    }
    return 0;
}

/* A thread asleep on the console hears of a record another thread put in the
 * queue: the terminal itself never had it (M-162). An event nobody sets stands
 * in for the terminal, which has the shell's typing waiting in it: a wait on
 * that ends whatever the queue does, and the first version of this proved
 * nothing. */
__declspec(dllimport) uint64_t GetStdHandle(uint32_t);
__declspec(dllimport) int32_t SetStdHandle(uint32_t, uint64_t);
__declspec(dllimport) int32_t WriteConsoleInputW(uint64_t, const void *, uint32_t, uint32_t *);
__declspec(dllimport) uint32_t WaitForSingleObject(uint64_t, uint32_t);
static volatile uint32_t g_console_waited = 77;

static uint32_t console_routine(void *h) {
    g_console_waited = WaitForSingleObject((uint64_t)(uintptr_t)h, 5000);
    return 0;
}

static const char *console_check(void) {
    uint32_t record[5] = {1u, 1u, 0x000D0001u, 0x000D0000u, 0u}, n = 0;   /* Enter, going down */
    uint64_t con = 0, th = 0, was = GetStdHandle(0xFFFFFFF6u);
    int64_t settle = -1000000, second = -10000000;   /* 100 ms, 1 s */

    if (NtCreateEvent(&con, VIBEOS_EVENT_ALL_ACCESS, 0, 0, 0) != VIBEOS_STATUS_SUCCESS ||
        !SetStdHandle(0xFFFFFFF6u, con)) {
        return "NT_HELLO_FAIL console_stand_in\n";
    }
    if (NtCreateThreadEx(&th, 0x001FFFFFu, 0, VIBEOS_NT_CURRENT_PROCESS, (void *)console_routine,
                         (void *)(uintptr_t)con, 0, 0, 0, 0, 0) != VIBEOS_STATUS_SUCCESS) {
        return "NT_HELLO_FAIL console_thread\n";
    }
    if (NtWaitForSingleObject(th, 0, &settle) != VIBEOS_STATUS_TIMEOUT) {
        return "NT_HELLO_FAIL console_did_not_wait\n";
    }
    if (!WriteConsoleInputW(con, record, 1, &n) || n != 1u) {
        return "NT_HELLO_FAIL console_write_input\n";
    }
    if (NtWaitForSingleObject(th, 0, &second) != VIBEOS_STATUS_SUCCESS || g_console_waited != 0u) {
        return "NT_HELLO_FAIL console_wait\n";
    }
    (void)SetStdHandle(0xFFFFFFF6u, was);
    (void)NtClose(th);
    (void)NtClose(con);
    return 0;
}

/* WO-120: a thread's stack starts with two pages, grows as it is touched - by
 * the program, and by the kernel told to write there - and has a guard below. */
static volatile uint32_t g_stack_seen;

static uint64_t stack_now(void) { return vibeos_nt_rd64(vibeos_nt_teb() + VIBEOS_TEB_STACK_LIMIT); }

static uint32_t __attribute__((noinline)) stack_deeper(uint32_t n) {
    volatile uint8_t frame[2048];

    frame[0] = (uint8_t)n;
    return n == 0u ? frame[0] : stack_deeper(n - 1u) + frame[0];
}

static volatile uint64_t g_stack_low;

static uint32_t stack_routine(void *param) {
    const uint64_t base = vibeos_nt_rd64(vibeos_nt_teb() + VIBEOS_TEB_STACK_BASE);
    uint64_t limit = stack_now(), got = 0;
    vibeos_nt_memory_basic_t m;

    (void)param;
    g_stack_low = vibeos_nt_rd64(vibeos_nt_teb() + VIBEOS_TEB_DEALLOCATION_STACK);
    g_stack_seen |= base - limit == 0x2000u ? 1u : 0u;
    g_stack_seen |= stack_deeper(20u) == 210u && base - stack_now() >= 20u * 2048u ? 2u : 0u;
    limit = stack_now();
    g_stack_seen |= NtQueryVirtualMemory(VIBEOS_NT_CURRENT_PROCESS, limit - 1u, VIBEOS_NT_MEMORY_BASIC_INFORMATION,
                                         &m, sizeof(m), &got) == VIBEOS_STATUS_SUCCESS &&
                            m.protect == (VIBEOS_NT_PAGE_READWRITE | VIBEOS_NT_PAGE_GUARD) ? 4u : 0u;
    g_stack_seen |= NtQuerySystemTime((void *)(uintptr_t)(limit - 16u)) == VIBEOS_STATUS_SUCCESS &&
                            stack_now() == limit - 0x1000u ? 8u : 0u;
    return 0;
}

static const char *thread_check(void) {
    uint64_t th = 0;

    if (NtCreateThreadEx(&th, 0x001FFFFFu, 0, VIBEOS_NT_CURRENT_PROCESS, (void *)stack_routine, 0, 0, 0, 0, 0, 0) !=
            VIBEOS_STATUS_SUCCESS || NtWaitForSingleObject(th, 0, 0) != VIBEOS_STATUS_SUCCESS ||
        g_stack_seen != 15u) {
        return "NT_HELLO_FAIL thread_stack\n";
    }
    (void)NtClose(th);
    th = 0;
    /* Its stack goes with it - just after its handle is signalled, so asked
     * for up to two seconds. */
    {
        int64_t ms10 = -100000;
        uint64_t got = 0;
        uint32_t i;
        vibeos_nt_memory_basic_t m;

        for (i = 0, m.state = 0; i < 200u && m.state != 0x10000u /* MEM_FREE */; i++) {
            if (NtQueryVirtualMemory(VIBEOS_NT_CURRENT_PROCESS, g_stack_low, VIBEOS_NT_MEMORY_BASIC_INFORMATION,
                                     &m, sizeof(m), &got) != VIBEOS_STATUS_SUCCESS) {
                break;
            }
            if (m.state != 0x10000u) {
                (void)NtDelayExecution(0, &ms10);
            }
        }
        if (m.state != 0x10000u) {
            return "NT_HELLO_FAIL thread_stack_kept\n";
        }
    }

    if (NtCreateThreadEx(&th, 0x001FFFFFu, 0, VIBEOS_NT_CURRENT_PROCESS, (void *)thread_routine,
                         (void *)(uintptr_t)0x5EEDu, 0, 0, 0, 0, 0) != VIBEOS_STATUS_SUCCESS) {
        return "NT_HELLO_FAIL thread_create\n";
    }
    if (NtWaitForSingleObject(th, 0, 0) != VIBEOS_STATUS_SUCCESS) {
        return "NT_HELLO_FAIL thread_wait\n";
    }
    if (g_thread_saw != 0x5EEDu) {
        return "NT_HELLO_FAIL thread_ran\n";
    }
    if (g_thread_teb == 0u || g_thread_teb == vibeos_nt_teb() ||
        g_thread_self != g_thread_teb) {
        return "NT_HELLO_FAIL thread_teb\n";
    }
    if (NtClose(th) != VIBEOS_STATUS_SUCCESS) {
        return "NT_HELLO_FAIL thread_close\n";
    }
    /* W5 step 3: made suspended, it does not run until it is resumed. */
    {
        int64_t wait20 = -200000;   /* 20 ms */
        uint32_t prev = 7;

        g_thread_saw = 0;
        if (NtCreateThreadEx(&th, 0x001FFFFFu, 0, VIBEOS_NT_CURRENT_PROCESS, (void *)thread_routine,
                             (void *)(uintptr_t)0xC0DEu, 1u /* CREATE_SUSPENDED */, 0, 0, 0, 0) !=
            VIBEOS_STATUS_SUCCESS) {
            return "NT_HELLO_FAIL thread_suspended_create\n";
        }
        (void)NtDelayExecution(0, &wait20);
        if (g_thread_saw != 0u) {
            return "NT_HELLO_FAIL thread_ran_suspended\n";
        }
        if (NtResumeThread(th, &prev) != VIBEOS_STATUS_SUCCESS || prev != 1u ||
            NtWaitForSingleObject(th, 0, 0) != VIBEOS_STATUS_SUCCESS || g_thread_saw != 0xC0DEu) {
            return "NT_HELLO_FAIL thread_resume\n";
        }
        (void)NtClose(th);
        /* One that suspends itself stops alone (WO-020): its process went with
         * it, and nobody was left to resume it. */
        g_thread_saw = 0;
        if (NtCreateThreadEx(&th, 0x001FFFFFu, 0, VIBEOS_NT_CURRENT_PROCESS, (void *)suspend_routine,
                             (void *)(uintptr_t)0x5E1Fu, 0, 0, 0, 0, 0) != VIBEOS_STATUS_SUCCESS) {
            return "NT_HELLO_FAIL thread_suspend_self_create\n";
        }
        {
            uint32_t look;

            for (look = 0, prev = 0; prev == 0u && look < 500u; look++) {
                (void)NtDelayExecution(0, &wait20);
                (void)NtSuspendThread(th, &prev);
                (void)NtResumeThread(th, 0);
            }
        }
        if (prev != 1u || g_thread_saw != 0u) {
            return "NT_HELLO_FAIL thread_suspend_self\n";
        }
        if (NtResumeThread(th, &prev) != VIBEOS_STATUS_SUCCESS || prev != 1u ||
            NtWaitForSingleObject(th, 0, 0) != VIBEOS_STATUS_SUCCESS || g_thread_saw != 0x5E1Fu) {
            return "NT_HELLO_FAIL thread_suspend_resume\n";
        }
        (void)NtClose(th);
        {
            const char *why = thread_context_check();

            if (why) {
                return why;
            }
        }
        /* And one made suspended and never resumed, left behind on purpose:
         * the process's end has to take it (v8 review, M-134). It used to keep
         * the process alive for good, and the boot - which leaves userland only
         * once every user task has ended - never finished. */
        if (NtCreateThreadEx(&th, 0x001FFFFFu, 0, VIBEOS_NT_CURRENT_PROCESS, (void *)thread_routine,
                             (void *)(uintptr_t)0xDEADu, 1u /* CREATE_SUSPENDED */, 0, 0, 0, 0) !=
            VIBEOS_STATUS_SUCCESS) {
            return "NT_HELLO_FAIL thread_left_suspended\n";
        }
        (void)NtClose(th);
    }
    /* W5 step 4: an APC queued for oneself runs in the next alertable wait,
     * which then returns STATUS_USER_APC - through ntdll and NtContinue, back
     * here with every register this function keeps. */
    {
        int64_t wait10 = -100000;
        volatile uint64_t keep = 0x1234567890ABCDEFull;

        g_apc_args = 0;
        if (NtQueueApcThread(VIBEOS_NT_CURRENT_THREAD, (void *)apc_routine, 3, 5, 7) != VIBEOS_STATUS_SUCCESS) {
            return "NT_HELLO_FAIL apc_queue\n";
        }
        if (NtDelayExecution(1, &wait10) != VIBEOS_STATUS_USER_APC) {
            return "NT_HELLO_FAIL apc_wait\n";
        }
        if (g_apc_args != 3u * 100u + 5u * 10u + 7u || keep != 0x1234567890ABCDEFull) {
            return "NT_HELLO_FAIL apc_ran\n";
        }
    }
    /* W5 step 7: a synchronization timer fires once, for one waiter. */
    {
        uint64_t tm = 0;
        int64_t due = -100000, none = 0;   /* 10 ms; and no wait at all */

        if (NtCreateTimer(&tm, 0x001F0003u, 0, 1u) != VIBEOS_STATUS_SUCCESS ||
            NtSetTimer(tm, &due, 0, 0, 0, 0, 0) != VIBEOS_STATUS_SUCCESS) {
            return "NT_HELLO_FAIL timer_set\n";
        }
        if (NtWaitForSingleObject(tm, 0, 0) != VIBEOS_STATUS_SUCCESS ||
            NtWaitForSingleObject(tm, 0, &none) != VIBEOS_STATUS_TIMEOUT) {
            return "NT_HELLO_FAIL timer_fire\n";
        }
        (void)NtClose(tm);
    }
    return 0;
}

/* W6: a process of its own. hello.exe runs itself with the argument "child",
 * which ends at once with 42; the parent waits on the process handle and
 * reads the code, the whole 32 bits a Windows parent is owed. */
static int is_child_as(uint64_t peb, const char *want) {
    uint64_t pp = vibeos_nt_rd64(peb + VIBEOS_PEB_PROCESS_PARAMS);
    uint16_t len = *(volatile uint16_t *)(uintptr_t)(pp + VIBEOS_RUPP_COMMAND_LINE);
    const uint16_t *s = (const uint16_t *)(uintptr_t)vibeos_nt_rd64(pp + VIBEOS_RUPP_COMMAND_LINE + 8u);
    uint32_t n = len / 2u, i;

    if (!s || n < 6u) {
        return 0;
    }
    for (i = 0; i < 6u; i++) {
        if (s[n - 6u + i] != (uint16_t)want[i]) {
            return 0;
        }
    }
    return 1;
}

static int is_child(uint64_t peb) {
    return is_child_as(peb, " child");
}

/* W7 step 2: run in the child by a thread its parent made there. It ends the
 * child with the code it was given, which only a thread in that process can. */
static uint32_t remote_routine(void *code) {
    (void)NtTerminateProcess(VIBEOS_NT_CURRENT_PROCESS, (uint32_t)(uintptr_t)code);
    return 0;
}

/* W8 step 3: the registry - a key made under HKLM\SOFTWARE, a value written
 * and read back, the key's whole name, a flush to the hive on the volume,
 * and the key deleted again so that every boot starts from the same tree. */
static const char *registry_check(void) {
    static const uint16_t path[] = { '\\', 'R', 'e', 'g', 'i', 's', 't', 'r', 'y', '\\', 'M', 'a', 'c', 'h', 'i',
                                     'n', 'e', '\\', 'S', 'o', 'f', 't', 'w', 'a', 'r', 'e', '\\', 'V', 'i', 'b',
                                     'e', 'H', 'e', 'l', 'l', 'o', 0 };
    static const uint16_t vname[] = { 'C', 'o', 'u', 'n', 't', 0 };
    vibeos_ustring_t us, vn;
    uint64_t oa[6], key = 0;
    uint32_t disp = 0, got = 0, value = 0x5EED;
    static uint8_t info[160];

    RtlInitUnicodeString(&us, path);
    RtlInitUnicodeString(&vn, vname);
    oa[0] = 48u;
    oa[1] = 0;                                  /* RootDirectory */
    oa[2] = (uint64_t)(uintptr_t)&us;
    oa[3] = 0x40u;                              /* OBJ_CASE_INSENSITIVE */
    oa[4] = oa[5] = 0;
    if (NtCreateKey(&key, 0x000F003Fu, oa, 0, 0, 0, &disp) != VIBEOS_STATUS_SUCCESS || disp != 1u) {
        return "NT_HELLO_FAIL registry_create\n";
    }
    if (NtSetValueKey(key, &vn, 0, 4u /* REG_DWORD */, &value, 4u) != VIBEOS_STATUS_SUCCESS ||
        NtQueryValueKey(key, &vn, 2u /* partial */, info, sizeof(info), &got) != VIBEOS_STATUS_SUCCESS ||
        got != 16u || *(const uint32_t *)(info + 12) != 0x5EEDu) {
        return "NT_HELLO_FAIL registry_value\n";
    }
    if (NtQueryKey(key, 3u /* KeyNameInformation */, info, sizeof(info), &got) != VIBEOS_STATUS_SUCCESS ||
        *(const uint32_t *)info != 2u * 36u || *(const uint16_t *)(info + 4) != '\\' ||
        *(const uint16_t *)(info + 6) != 'R') {
        return "NT_HELLO_FAIL registry_name\n";
    }
    if (NtFlushKey(key) != VIBEOS_STATUS_SUCCESS) {
        return "NT_HELLO_FAIL registry_flush\n";
    }
    if (NtDeleteKey(key) != VIBEOS_STATUS_SUCCESS ||
        NtQueryValueKey(key, &vn, 2u, info, sizeof(info), &got) != 0xC000017Cu /* KEY_DELETED */) {
        return "NT_HELLO_FAIL registry_delete\n";
    }
    (void)NtClose(key);
    return 0;
}

/* W8 step 4: the registry through advapi32 - a two-level path made under
 * HKEY_CURRENT_USER (RegCreateKeyEx makes the missing middle key too), a
 * string written and read back through the ANSI forms, which convert it, and
 * the tree deleted again. */
__declspec(dllimport) int32_t RegCreateKeyExA(uint64_t, const char *, uint32_t, char *, uint32_t, uint32_t,
                                              void *, uint64_t *, uint32_t *);
__declspec(dllimport) int32_t RegSetValueExA(uint64_t, const char *, uint32_t, uint32_t, const uint8_t *,
                                             uint32_t);
__declspec(dllimport) int32_t RegQueryValueExA(uint64_t, const char *, uint32_t *, uint32_t *, uint8_t *,
                                               uint32_t *);
__declspec(dllimport) int32_t RegDeleteTreeA(uint64_t, const char *);
__declspec(dllimport) int32_t RegCloseKey(uint64_t);

__declspec(dllimport) int32_t RegGetValueA(uint64_t, const char *, const char *, uint32_t, uint32_t *, void *,
                                           uint32_t *);
__declspec(dllimport) int32_t SetEnvironmentVariableA(const char *, const char *);

__declspec(dllimport) int32_t RegOpenKeyExA(uint64_t, const char *, uint32_t, uint32_t, uint64_t *);
__declspec(dllimport) int32_t RegSaveKeyA(uint64_t, const char *, const void *);
__declspec(dllimport) int32_t RegLoadAppKeyA(const char *, uint64_t *, uint32_t, uint32_t, uint32_t);
__declspec(dllimport) int32_t DeleteFileA(const char *);

/* A symbolic key (WO-085) is followed when opened and goes alone when the tree
 * it is in is deleted; a key saved to a file is read back as a program's own
 * hive (WO-096). */
static const char *advapi32_hives(uint64_t hkcu) {
    static const uint16_t target[] = u"\\Registry\\User\\.DEFAULT\\Software\\VibeLinked";
    const uint32_t all = 0x000F003Fu;
    uint64_t kept = 0, link = 0, key = 0;
    uint32_t type = 0, len = 4, one = 1u, back = 0;

    if (RegCreateKeyExA(hkcu, "Software\\VibeLinked", 0, 0, 0, all, 0, &kept, 0) != 0 ||
        RegSetValueExA(kept, "One", 0, 4u /* REG_DWORD */, (const uint8_t *)&one, 4u) != 0 ||
        RegCreateKeyExA(hkcu, "Software\\VibeHello\\Jump", 0, 0, 2u /* REG_OPTION_CREATE_LINK */, all, 0, &link, 0) != 0 ||
        RegSetValueExA(link, "SymbolicLinkValue", 0, 6u /* REG_LINK */, (const uint8_t *)target,
                       (uint32_t)sizeof(target) - 2u) != 0 ||
        RegOpenKeyExA(hkcu, "Software\\VibeHello\\Jump", 0, all, &key) != 0 ||
        RegQueryValueExA(key, "One", 0, &type, (uint8_t *)&back, &len) != 0 || back != 1u) {
        return "NT_HELLO_FAIL advapi32_link\n";
    }
    (void)RegCloseKey(key);
    (void)RegCloseKey(link);
    len = 4;
    if (RegDeleteTreeA(hkcu, "Software\\VibeHello") != 0 ||
        RegQueryValueExA(kept, "One", 0, &type, (uint8_t *)&back, &len) != 0) {
        return "NT_HELLO_FAIL advapi32_link_tree\n";
    }
    (void)DeleteFileA("C:\\tmp\\reg.hiv");
    len = 4;
    back = 0;
    if (RegSaveKeyA(kept, "C:\\tmp\\reg.hiv", 0) != 0 ||
        RegLoadAppKeyA("C:\\tmp\\reg.hiv", &key, all, 0, 0) != 0 ||
        RegQueryValueExA(key, "One", 0, &type, (uint8_t *)&back, &len) != 0 || back != 1u) {
        return "NT_HELLO_FAIL advapi32_hive\n";
    }
    (void)RegCloseKey(key);
    (void)RegCloseKey(kept);
    if (!DeleteFileA("C:\\tmp\\reg.hiv") || RegDeleteTreeA(hkcu, "Software\\VibeLinked") != 0) {
        return "NT_HELLO_FAIL advapi32_hive_kept\n";
    }
    return 0;
}

static const char *advapi32_check(void) {
    const uint64_t hkcu = 0xFFFFFFFF80000001ull;   /* HKEY_CURRENT_USER, as a 64-bit HKEY holds it */
    uint64_t key = 0;
    uint32_t disp = 0, type = 0, len = 16;
    uint8_t back[16];

    if (RegCreateKeyExA(hkcu, "Software\\VibeHello\\Deep", 0, 0, 0, 0x000F003Fu, 0, &key, &disp) != 0 ||
        disp != 1u) {
        return "NT_HELLO_FAIL advapi32_create\n";
    }
    if (RegSetValueExA(key, "Greeting", 0, 1u /* REG_SZ */, (const uint8_t *)"hi", 3u) != 0 ||
        RegQueryValueExA(key, "greeting", 0, &type, back, &len) != 0 || type != 1u || len != 3u ||
        back[0] != 'h' || back[1] != 'i' || back[2] != 0) {
        return "NT_HELLO_FAIL advapi32_value\n";
    }
    /* WO-094: a REG_EXPAND_SZ is handed over expanded, as a REG_SZ - and as
     * stored to a caller who says RRF_NOEXPAND. */
    len = 16;
    if (!SetEnvironmentVariableA("VibeVar", "abc") ||
        RegSetValueExA(key, "Expand", 0, 2u /* REG_EXPAND_SZ */, (const uint8_t *)"<%vibevar%>", 12u) != 0 ||
        RegGetValueA(key, 0, "Expand", 2u /* RRF_RT_REG_SZ */, &type, back, &len) != 0 || type != 1u ||
        len != 6u || back[0] != '<' || back[1] != 'a' || back[4] != '>' || back[5] != 0) {
        return "NT_HELLO_FAIL advapi32_expand\n";
    }
    len = 16;
    if (RegGetValueA(key, 0, "Expand", 0x10000004u, &type, back, &len) != 0 || type != 2u || len != 12u ||
        back[1] != '%') {
        return "NT_HELLO_FAIL advapi32_noexpand\n";
    }
    (void)RegCloseKey(key);
    if (RegDeleteTreeA(hkcu, "Software\\VibeHello") != 0) {
        return "NT_HELLO_FAIL advapi32_delete\n";
    }
    return advapi32_hives(hkcu);
}

/* kernel32's functions the oracle stopped at (WO-060 to WO-074), each asked
 * one thing whose answer is known. */
__declspec(dllimport) int32_t DosDateTimeToFileTime(uint16_t, uint16_t, int64_t *);
__declspec(dllimport) int32_t FileTimeToDosDateTime(const int64_t *, uint16_t *, uint16_t *);
__declspec(dllimport) uint64_t VerSetConditionMask(uint64_t, uint32_t, uint8_t);
__declspec(dllimport) int32_t VerifyVersionInfoA(const void *, uint32_t, uint64_t);
__declspec(dllimport) int32_t GetVersionExA(void *);
__declspec(dllimport) uint32_t GetDriveTypeA(const char *);
__declspec(dllimport) int GetLocaleInfoA(uint32_t, uint32_t, char *, int);
__declspec(dllimport) uint64_t CreateSemaphoreA(const void *, int32_t, int32_t, const char *);
__declspec(dllimport) uint64_t OpenSemaphoreA(uint32_t, int32_t, const char *);

__declspec(dllimport) uint32_t GetLastError(void);
__declspec(dllimport) uint64_t GetProcessHeap(void);
__declspec(dllimport) void *HeapAlloc(uint64_t, uint32_t, size_t);
__declspec(dllimport) int32_t HeapFree(uint64_t, uint32_t, void *);
__declspec(dllimport) uint64_t HeapCreate(uint32_t, size_t, size_t);
__declspec(dllimport) int32_t HeapDestroy(uint64_t);
__declspec(dllimport) int32_t HeapWalk(uint64_t, void *);
__declspec(dllimport) int32_t GlobalMemoryStatusEx(void *);
__declspec(dllimport) int32_t GetDiskFreeSpaceExA(const char *, uint64_t *, uint64_t *, uint64_t *);
__declspec(dllimport) int32_t GetVolumeInformationA(const char *, char *, uint32_t, uint32_t *, uint32_t *,
                                                    uint32_t *, char *, uint32_t);

/* A heap of its own, walked and destroyed; the machine's memory; the volume. */
__declspec(dllimport) uint64_t CreateFileA(const char *, uint32_t, uint32_t, void *, uint32_t, uint32_t, uint64_t);
__declspec(dllimport) int32_t SetFileTime(uint64_t, const int64_t *, const int64_t *, const int64_t *);
__declspec(dllimport) int32_t GetFileTime(uint64_t, int64_t *, int64_t *, int64_t *);
__declspec(dllimport) int32_t CloseHandle(uint64_t);
__declspec(dllimport) uint32_t GetProcessId(uint64_t);
__declspec(dllimport) uint32_t GetThreadId(uint64_t);
__declspec(dllimport) uint64_t CreateEventA(const void *, int32_t, int32_t, const char *);
__declspec(dllimport) int32_t lstrlenA(const char *);
__declspec(dllimport) char *lstrcpyA(char *, const char *);
__declspec(dllimport) char *lstrcatA(char *, const char *);
__declspec(dllimport) char *lstrcpynA(char *, const char *, int32_t);
__declspec(dllimport) uint32_t TlsAlloc(void);
__declspec(dllimport) int32_t TlsFree(uint32_t);
__declspec(dllimport) int32_t DeleteFileA(const char *);
__declspec(dllimport) int32_t WriteFile(uint64_t, const void *, uint32_t, uint32_t *, void *);
__declspec(dllimport) int32_t CreateDirectoryA(const char *, void *);
__declspec(dllimport) int32_t RemoveDirectoryA(const char *);
__declspec(dllimport) int32_t SetCurrentDirectoryA(const char *);
__declspec(dllimport) uint32_t GetCurrentDirectoryA(uint32_t, char *);
__declspec(dllimport) uint64_t FindFirstFileA(const char *, void *);
__declspec(dllimport) int32_t FindClose(uint64_t);
__declspec(dllimport) int32_t MoveFileExA(const char *, const char *, uint32_t);
__declspec(dllimport) uint32_t GetModuleFileNameA(uint64_t, char *, uint32_t);
__declspec(dllimport) int32_t GetModuleHandleExA(uint32_t, const char *, uint64_t *);
__declspec(dllimport) uint64_t LoadLibraryA(const char *);
__declspec(dllimport) uint64_t GetModuleHandleA(const char *);
__declspec(dllimport) int32_t CopyFileExA(const char *, const char *, void *, void *, const int32_t *, uint32_t);
__declspec(dllimport) void *InterlockedPushEntrySList(void *, void *);
__declspec(dllimport) void *InterlockedPopEntrySList(void *);
__declspec(dllimport) uint16_t QueryDepthSList(const void *);

__declspec(dllimport) void AcquireSRWLockExclusive(void *);
__declspec(dllimport) void ReleaseSRWLockExclusive(void *);
__declspec(dllimport) void AcquireSRWLockShared(void *);
__declspec(dllimport) void ReleaseSRWLockShared(void *);
__declspec(dllimport) int32_t SleepConditionVariableSRW(void *, void *, uint32_t, uint32_t);
__declspec(dllimport) void WakeAllConditionVariable(void *);
__declspec(dllimport) int32_t ReadFile(uint64_t, void *, uint32_t, uint32_t *, void *);
__declspec(dllimport) int32_t CreatePipe(uint64_t *, uint64_t *, const void *, uint32_t);
__declspec(dllimport) int32_t ReadDirectoryChangesW(uint64_t, void *, uint32_t, int32_t, uint32_t, uint32_t *, void *,
                                                    void *);
__declspec(dllimport) uint64_t CreateActCtxA(const void *);
__declspec(dllimport) int32_t SetEvent(uint64_t);
__declspec(dllimport) void Sleep(uint32_t);
__declspec(dllimport) int32_t QueueUserWorkItem(void *, void *, uint32_t);
__declspec(dllimport) void SetLastError(uint32_t);
__declspec(dllimport) void *CreateTimerQueue(void);
__declspec(dllimport) int32_t CreateTimerQueueTimer(void **, void *, void *, void *, uint32_t, uint32_t, uint32_t);
__declspec(dllimport) int32_t ChangeTimerQueueTimer(void *, void *, uint32_t, uint32_t);
__declspec(dllimport) int32_t DeleteTimerQueueTimer(void *, void *, uint64_t);
__declspec(dllimport) int32_t DeleteTimerQueueEx(void *, uint64_t);
__declspec(dllimport) void *CreateThreadpoolWork(void *, void *, const void *);
__declspec(dllimport) void SubmitThreadpoolWork(void *);
__declspec(dllimport) void WaitForThreadpoolWorkCallbacks(void *, int32_t);
__declspec(dllimport) void CloseThreadpoolWork(void *);
__declspec(dllimport) int32_t RegisterWaitForSingleObject(uint64_t *, uint64_t, void *, void *, uint32_t, uint32_t);
__declspec(dllimport) int32_t UnregisterWait(uint64_t);
__declspec(dllimport) int32_t UnregisterWaitEx(uint64_t, uint64_t);
__declspec(dllimport) uint64_t CreateThread(const void *, uint64_t, void *, void *, uint32_t, uint32_t *);
__declspec(dllimport) void ReleaseActCtx(uint64_t);
__declspec(dllimport) int32_t ActivateActCtx(uint64_t, uint64_t *);
__declspec(dllimport) int32_t DeactivateActCtx(uint32_t, uint64_t);
__declspec(dllimport) int32_t GetCurrentActCtx(uint64_t *);
__declspec(dllimport) int32_t SetThreadErrorMode(uint32_t, uint32_t *);
__declspec(dllimport) uint32_t GetThreadErrorMode(void);
__declspec(dllimport) int32_t GetOverlappedResult(uint64_t, void *, uint32_t *, int32_t);
__declspec(dllimport) uint64_t CreateMailslotA(const char *, uint32_t, uint32_t, void *);
__declspec(dllimport) int GetMailslotInfo(uint64_t, uint32_t *, uint32_t *, uint32_t *, uint32_t *);
__declspec(dllimport) int SetMailslotInfo(uint64_t, uint32_t);
__declspec(dllimport) uint64_t CreateNamedPipeA(const char *, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t,
                                                const void *);
__declspec(dllimport) int32_t ConnectNamedPipe(uint64_t, void *);
__declspec(dllimport) int32_t ReadFileEx(uint64_t, void *, uint32_t, void *, void *);
__declspec(dllimport) uint32_t SleepEx(uint32_t, int32_t);
__declspec(dllimport) uint64_t CreateIoCompletionPort(uint64_t, uint64_t, uint64_t, uint32_t);
__declspec(dllimport) int32_t GetQueuedCompletionStatus(uint64_t, uint32_t *, uint64_t *, void **, uint32_t);
__declspec(dllimport) int32_t CallNamedPipeA(const char *, const void *, uint32_t, void *, uint32_t, uint32_t *, uint32_t);
__declspec(dllimport) int32_t PeekNamedPipe(uint64_t, void *, uint32_t, uint32_t *, uint32_t *, uint32_t *);
__declspec(dllimport) int32_t LockFile(uint64_t, uint32_t, uint32_t, uint32_t, uint32_t);
__declspec(dllimport) int32_t UnlockFile(uint64_t, uint32_t, uint32_t, uint32_t, uint32_t);
__declspec(dllimport) uint64_t FindFirstVolumeA(char *, uint32_t);
__declspec(dllimport) int32_t FindNextVolumeA(uint64_t, char *, uint32_t);
__declspec(dllimport) int32_t FindVolumeClose(uint64_t);
__declspec(dllimport) uint32_t GetLogicalDriveStringsA(uint32_t, char *);

#define SYNC_THREADS 4u
#define SYNC_ROUNDS  400u

static uint64_t g_sync_lock, g_sync_cv;
static volatile uint32_t g_sync_a, g_sync_b, g_sync_torn, g_sync_ready, g_sync_go;

/* Two counters a writer moves one after the other, giving the core away in
 * between now and then: a reader that sees them apart was let in beside it. */
static uint32_t sync_routine(void *param) {
    uint32_t i;

    (void)param;
    AcquireSRWLockExclusive(&g_sync_lock);
    g_sync_ready++;
    WakeAllConditionVariable(&g_sync_cv);
    while (!g_sync_go) {
        (void)SleepConditionVariableSRW(&g_sync_cv, &g_sync_lock, 0xFFFFFFFFu, 0);
    }
    ReleaseSRWLockExclusive(&g_sync_lock);
    for (i = 0; i < SYNC_ROUNDS; i++) {
        AcquireSRWLockExclusive(&g_sync_lock);
        g_sync_a = g_sync_a + 1u;
        if ((i & 31u) == 0u) {
            (void)NtYieldExecution();
        }
        g_sync_b = g_sync_b + 1u;
        ReleaseSRWLockExclusive(&g_sync_lock);
        AcquireSRWLockShared(&g_sync_lock);
        if (g_sync_a != g_sync_b) {
            g_sync_torn = 1;
        }
        ReleaseSRWLockShared(&g_sync_lock);
    }
    return 0;
}

/* A DLL's own thread-local storage (WO-009), loaded while another thread is
 * already there: that one, this one and one made after each have the DLL's
 * value and keep their own, and both of the DLL's entry points hear of the
 * thread that begins and ends meanwhile - not of the one that was there. */
__declspec(dllimport) void *GetProcAddress(uint64_t, const char *);
__declspec(dllimport) int32_t DisableThreadLibraryCalls(uint64_t);
__declspec(dllimport) int32_t GetExitCodeThread(uint64_t, uint32_t *);

static uint64_t (*g_dll_swap)(uint64_t);
static uint64_t g_dll_go, g_dll_up;
static volatile uint64_t g_dll_saw[2];

static uint32_t dll_tls_routine(void *which) {
    const uint32_t k = which != 0;

    (void)SetEvent(g_dll_up);
    if (WaitForSingleObject(g_dll_go, 0xFFFFFFFFu) != 0u) {
        return 1;
    }
    g_dll_saw[k] = g_dll_swap(100u + k);
    return g_dll_swap(0) == 100u + k ? 0u : 2u;
}

static const char *dll_tls_check(void) {
    uint32_t (*heard)(uint32_t, uint32_t);
    uint64_t th[2], dll;
    uint32_t i;

    g_dll_go = CreateEventA(0, 1, 0, 0);
    g_dll_up = CreateEventA(0, 1, 0, 0);
    th[0] = CreateThread(0, 0, (void *)dll_tls_routine, 0, 0, 0);
    /* Running, and not only made: a thread that starts after the DLL is there
     * is given its block as any new one is, and says nothing of the other way. */
    if (!g_dll_up || !th[0] || WaitForSingleObject(g_dll_up, 0xFFFFFFFFu) != 0u) {
        return "NT_HELLO_FAIL dll_tls_load\n";
    }
    dll = LoadLibraryA("tlsdll.dll");
    g_dll_swap = (uint64_t (*)(uint64_t))GetProcAddress(dll, "tlsdll_swap");
    heard = (uint32_t (*)(uint32_t, uint32_t))GetProcAddress(dll, "tlsdll_heard");
    if (!g_dll_go || !th[0] || !dll || !g_dll_swap || !heard) {
        return "NT_HELLO_FAIL dll_tls_load\n";
    }
    if (g_dll_swap(7u) != 0xD115u || heard(0, 1u) != 1u || heard(1u, 1u) != 1u) {
        return "NT_HELLO_FAIL dll_tls_here\n";
    }
    /* With static TLS it goes on hearing of threads, whatever it asks. */
    if (!DisableThreadLibraryCalls(dll) || DisableThreadLibraryCalls(12u)) {
        return "NT_HELLO_FAIL dll_tls_quiet\n";
    }
    th[1] = CreateThread(0, 0, (void *)dll_tls_routine, (void *)1, 0, 0);
    if (!th[1] || !SetEvent(g_dll_go)) {
        return "NT_HELLO_FAIL dll_tls_load\n";
    }
    for (i = 0; i < 2u; i++) {
        uint32_t code = 9u;

        if (WaitForSingleObject(th[i], 0xFFFFFFFFu) != 0u || !GetExitCodeThread(th[i], &code) || code != 0u ||
            g_dll_saw[i] != 0xD115u || !CloseHandle(th[i])) {
            return i ? "NT_HELLO_FAIL dll_tls_new_thread\n" : "NT_HELLO_FAIL dll_tls_old_thread\n";
        }
    }
    if (g_dll_swap(0) != 7u || !CloseHandle(g_dll_go) || !CloseHandle(g_dll_up)) {
        return "NT_HELLO_FAIL dll_tls_kept\n";
    }
    /* At most one of the two was there before the DLL and heard of by nobody;
     * a pool's thread may have come or gone too. */
    for (i = 0; i < 2u; i++) {
        if (heard(i, 2u) < 1u || heard(i, 3u) < 2u) {
            return "NT_HELLO_FAIL dll_tls_told\n";
        }
    }
    return 0;
}

/* Threads taking turns through a condition variable and a critical section:
 * the section they sleep in and wake to is the one they entered (M-339). */
#define TURN_THREADS 3u
#define TURN_ROUNDS  150u
__declspec(dllimport) void InitializeCriticalSection(void *);
__declspec(dllimport) void DeleteCriticalSection(void *);
__declspec(dllimport) void EnterCriticalSection(void *);
__declspec(dllimport) void LeaveCriticalSection(void *);
__declspec(dllimport) int32_t SleepConditionVariableCS(void *, void *, uint32_t);

static uint64_t g_turn_cs[5], g_turn_cv;
static volatile uint32_t g_turn;

static uint32_t turn_routine(void *param) {
    const uint32_t me = (uint32_t)(uintptr_t)param;
    uint32_t i;

    for (i = 0; i < TURN_ROUNDS; i++) {
        EnterCriticalSection(g_turn_cs);
        while (g_turn % TURN_THREADS != me) {
            if (!SleepConditionVariableCS(&g_turn_cv, g_turn_cs, 10000u)) {
                LeaveCriticalSection(g_turn_cs);
                return 1;
            }
        }
        g_turn = g_turn + 1u;
        WakeAllConditionVariable(&g_turn_cv);
        LeaveCriticalSection(g_turn_cs);
    }
    return 0;
}

static const char *turn_check(void) {
    uint64_t th[TURN_THREADS], srw = 1u;
    uint32_t i, code = 9u, bad = 0;

    ReleaseSRWLockExclusive(&srw);
    InitializeCriticalSection(g_turn_cs);
    if (srw != 0u || g_turn_cs[0] != ~0ull) {
        return "NT_HELLO_FAIL condition_words\n";
    }
    DeleteCriticalSection(g_turn_cs);
    if (g_turn_cs[0] != 0u) {
        return "NT_HELLO_FAIL condition_deleted\n";
    }
    InitializeCriticalSection(g_turn_cs);
    for (i = 0; i < TURN_THREADS; i++) {
        th[i] = CreateThread(0, 0, (void *)turn_routine, (void *)(uintptr_t)i, 0, 0);
    }
    for (i = 0; i < TURN_THREADS; i++) {
        bad |= !th[i] || WaitForSingleObject(th[i], 60000u) != 0u || !GetExitCodeThread(th[i], &code) || code != 0u ||
               !CloseHandle(th[i]);
    }
    return bad || g_turn != TURN_THREADS * TURN_ROUNDS || (int32_t)(uint32_t)g_turn_cs[1] != -1
               ? "NT_HELLO_FAIL condition_section\n"
               : 0;
}

/* A program by its name alone, from the command line: the system's directory is
 * looked in; as an application name it is a path, and not there (WO-063). */
__declspec(dllimport) int32_t CreateProcessA(const char *, char *, void *, void *, int32_t, uint32_t, void *,
                                             const char *, void *, void *);
__declspec(dllimport) int32_t GetExitCodeProcess(uint64_t, uint32_t *);

/* What a child was told by its creator (WO-122), asked in the child through
 * kernel32: 0, or which of it was wrong. */
__declspec(dllimport) const char *GetCommandLineA(void);
__declspec(dllimport) void GetStartupInfoA(void *);
__declspec(dllimport) uint32_t GetEnvironmentVariableA(const char *, char *, uint32_t);
__declspec(dllimport) char *GetEnvironmentStringsA(void);
__declspec(dllimport) int FreeEnvironmentStringsA(char *);
__declspec(dllimport) uint32_t GetCurrentDirectoryA(uint32_t, char *);
__declspec(dllimport) uint32_t GetWindowsDirectoryA(char *, uint32_t);

static const char k_told_line[] = "\"C:\\win\\hello.exe\"  \"\"  a\\\\\"b c\" \"d\"\"e\"  told!";

typedef struct {
    uint32_t cb;
    const char *reserved, *desktop, *title;
    uint32_t x, y, width, height, columns, rows, fill, flags;
    uint16_t show, more;
    uint64_t more_at, std[3];
} hello_startup_t;

static int same_text(const char *a, const char *b) {
    uint32_t i = 0;

    while (a[i] && a[i] == b[i]) {
        i++;
    }
    return a[i] == b[i];
}

static uint32_t told_child(void) {
    hello_startup_t si;
    char text[260], win[260];

    if (!same_text(GetCommandLineA(), k_told_line)) {
        return 101u;
    }
    GetStartupInfoA(&si);
    if (si.cb != 104u || !same_text(si.title, "a title") || !same_text(si.desktop, "winsta0\\default") ||
        si.x != 0x34343434u || si.rows != 7u || si.fill != 0xA55Au || si.flags != 1u || si.show != 3u) {
        return 102u;
    }
    if (GetEnvironmentVariableA("VibeTold", text, sizeof(text)) != 5u || !same_text(text, "x = y") ||
        GetEnvironmentVariableA("VibeVar", text, sizeof(text)) != 0u ||
        !SetEnvironmentVariableA("VibeMore", "1") || GetEnvironmentVariableA("VibeTold", text, 260u) != 5u) {
        return 103u;
    }
    {
        char *all = GetEnvironmentStringsA(), *e = all;

        while (e && *e && !same_text(e, "VibeTold=x = y")) {
            while (*e++) {
            }
        }
        if (!e || !*e || !FreeEnvironmentStringsA(all)) {
            return 105u;
        }
    }
    if (GetCurrentDirectoryA(sizeof(text), text) == 0u || GetWindowsDirectoryA(win, sizeof(win)) == 0u ||
        !same_text(text, win)) {
        return 104u;
    }
    return 100u;
}

/* Jobs. A child puts itself in one, and what it starts is in it at once -
 * unless the job lets it leave. */
__declspec(dllimport) uint64_t CreateJobObjectA(const void *, const char *);
__declspec(dllimport) int32_t AssignProcessToJobObject(uint64_t, uint64_t);
__declspec(dllimport) int32_t IsProcessInJob(uint64_t, uint64_t, int32_t *);
__declspec(dllimport) int32_t SetInformationJobObject(uint64_t, uint32_t, const void *, uint32_t);
__declspec(dllimport) int32_t QueryInformationJobObject(uint64_t, uint32_t, void *, uint32_t, uint32_t *);

typedef struct {
    uint64_t process, thread;
    uint32_t pid, tid;
} started_t;

/* This program again, in the part `last` names: is it in `job`, and its code. */
static uint32_t job_child(const char *last, uint32_t flags, uint64_t job, int32_t *in) {
    uint32_t startup[26] = { sizeof(startup) }, code = 0xBADu, i = 0, k;
    static const char program[] = "C:\\win\\hello.exe";
    char line[40];
    started_t pi;

    for (; program[i]; i++) {
        line[i] = program[i];
    }
    for (k = 0; k <= 6u; k++) {
        line[i + k] = last[k];
    }
    if (!CreateProcessA(0, line, 0, 0, 0, flags, 0, 0, startup, &pi)) {
        return 0x80000000u | GetLastError();
    }
    if ((job != 0u && !IsProcessInJob(pi.process, job, in)) || WaitForSingleObject(pi.process, 60000u) != 0u ||
        !GetExitCodeProcess(pi.process, &code)) {
        code = 0xBADu;
    }
    (void)CloseHandle(pi.thread);
    (void)CloseHandle(pi.process);
    return code;
}

#define JOB_BREAKAWAY 0x01000000u

static uint32_t jobs_child(void) {
    const uint64_t job = CreateJobObjectA(0, 0);
    uint32_t limits[36] = { 0 }, counts[12] = { 0 };
    int32_t in = 0;

    if (!AssignProcessToJobObject(job, VIBEOS_NT_CURRENT_PROCESS) || job_child(" child", 0, job, &in) != 42u || !in) {
        return 101u;
    }
    if (job_child(" child", JOB_BREAKAWAY, job, &in) != (0x80000000u | 5u)) {
        return 102u;
    }
    limits[4] = 0x800u;
    if (!SetInformationJobObject(job, 9u, limits, sizeof(limits)) ||
        job_child(" child", JOB_BREAKAWAY, job, &in) != 42u || in || job_child(" child", 0, job, &in) != 42u || !in) {
        return 103u;
    }
    if (!QueryInformationJobObject(job, 1u, counts, sizeof(counts), 0) || counts[9] != 3u || counts[10] != 1u) {
        return 104u;
    }
    return 100u;
}

static const char *job_check(void) {
    uint32_t startup[26] = { sizeof(startup) }, limits[36] = { 0 };
    char line[] = "C:\\win\\hello.exe sleep";
    const uint64_t job = CreateJobObjectA(0, 0);
    started_t pi;

    switch (job_child(" jobs!", 0, 0, 0)) {
        case 100u: break;
        case 101u: return "NT_HELLO_FAIL k32_job_inherited\n";
        case 102u: return "NT_HELLO_FAIL k32_job_kept\n";
        case 103u: return "NT_HELLO_FAIL k32_job_left\n";
        case 104u: return "NT_HELLO_FAIL k32_job_counts\n";
        default: return "NT_HELLO_FAIL k32_job_child\n";
    }
    limits[4] = 0x2000u;   /* ended with the last handle to the job */
    if (!CreateProcessA(0, line, 0, 0, 0, 0, 0, 0, startup, &pi) || !AssignProcessToJobObject(job, pi.process) ||
        !SetInformationJobObject(job, 9u, limits, sizeof(limits)) || WaitForSingleObject(pi.process, 0) != 258u ||
        !CloseHandle(job) || WaitForSingleObject(pi.process, 10000u) != 0u || !CloseHandle(pi.process) ||
        !CloseHandle(pi.thread)) {
        return "NT_HELLO_FAIL k32_job_closed\n";
    }
    return 0;
}

static const char *program_check(void) {
    uint32_t startup[26] = { sizeof(startup) }, code = 9u;
    struct {
        uint64_t process, thread;
        uint32_t pid, tid;
    } pi = { 0, 0, 0, 0 };
    char line[] = "winver";

    if (CreateProcessA("winver.exe", 0, 0, 0, 0, 0, 0, 0, startup, &pi) || GetLastError() != 2u ||
        !CreateProcessA(0, line, 0, 0, 0, 0, 0, 0, startup, &pi) ||
        WaitForSingleObject(pi.process, 60000u) != 0u || !GetExitCodeProcess(pi.process, &code) || code != 0u ||
        !CloseHandle(pi.process) || !CloseHandle(pi.thread)) {
        return "NT_HELLO_FAIL k32_find_program\n";
    }
    {
        static const char env[] = "FIRST=1\0VibeTold=x = y\0";
        hello_startup_t si = { .cb = sizeof(si), .desktop = "winsta0\\default", .title = "a title",
                               .x = 0x34343434u, .rows = 7u, .fill = 0xA55Au, .flags = 1u, .show = 3u };
        char told[sizeof(k_told_line)], win[260];
        uint32_t i;

        for (i = 0; i < sizeof(told); i++) {
            told[i] = k_told_line[i];
        }
        if (CreateProcessA(0, told, 0, 0, 0, 0, 0, "C:\\no\\such", &si, &pi) || GetLastError() != 267u ||
            pi.process != 0u) {
            return "NT_HELLO_FAIL k32_child_directory\n";
        }
        code = 9u;
        if (GetWindowsDirectoryA(win, sizeof(win)) == 0u ||
            !CreateProcessA(0, told, 0, 0, 0, 0, (void *)(uintptr_t)env, win, &si, &pi) ||
            WaitForSingleObject(pi.process, 60000u) != 0u || !GetExitCodeProcess(pi.process, &code) ||
            !CloseHandle(pi.process) || !CloseHandle(pi.thread)) {
            return "NT_HELLO_FAIL k32_child_told\n";
        }
        switch (code) {
            case 100u: break;
            case 101u: return "NT_HELLO_FAIL k32_child_line\n";
            case 102u: return "NT_HELLO_FAIL k32_child_startup\n";
            case 103u: return "NT_HELLO_FAIL k32_child_environment\n";
            case 104u: return "NT_HELLO_FAIL k32_child_curdir\n";
            case 105u: return "NT_HELLO_FAIL k32_child_environment_a\n";
            default: return "NT_HELLO_FAIL k32_child_code\n";
        }
    }
    return 0;
}

/* A DLL by its own path: that file, once, under that name, beside the one of
 * system32 it is a copy of; what is no image, or not there, says which. */
static const char *library_check(void) {
    static const char here[] = "C:\\tmp\\plug.dll", up[] = "c:/tmp/PLUG";
    const char *why;
    char name[64];
    uint64_t h, own, sys;
    uint32_t i;

    if (!CopyFileExA("C:\\Windows\\System32\\bcrypt.dll", here, 0, 0, 0, 0)) {
        return "NT_HELLO_FAIL k32_plug_copy\n";
    }
    own = LoadLibraryA(here);
    sys = LoadLibraryA("C:\\Windows\\System32\\bcrypt.dll");
    if (!own || !sys || own == sys || LoadLibraryA(up) != own || GetModuleHandleA("plug.dll") != own ||
        GetModuleHandleA("bcrypt") != sys || GetModuleHandleA("C:\\nowhere\\plug.dll") != 0u) {
        return "NT_HELLO_FAIL k32_plug_load\n";
    }
    if (GetModuleFileNameA(own, name, 64u) != sizeof(here) - 1u) {
        return "NT_HELLO_FAIL k32_plug_name\n";
    }
    for (i = 0; here[i]; i++) {
        if (name[i] != here[i]) {
            return "NT_HELLO_FAIL k32_plug_name\n";
        }
    }
    h = CreateFileA("C:\\tmp\\text.dll", 0x40000000u, 0, 0, 2u, 0x80u, 0);
    if (!WriteFile(h, "text", 4u, &i, 0) || !CloseHandle(h) || LoadLibraryA("C:\\tmp\\text.dll") ||
        GetLastError() != 193u || !DeleteFileA("C:\\tmp\\text.dll") || LoadLibraryA("C:\\tmp\\text.dll") ||
        GetLastError() != 126u) {
        return "NT_HELLO_FAIL k32_plug_refused\n";
    }
    (void)DeleteFileA(here);   /* mapped, and stays so: whether it goes is not asked here */
    why = program_check();
    why = why ? why : job_check();
    return why ? why : dll_tls_check();
}

static uint64_t g_pipe_server;
static const char *pipe_overlapped_check(void);

__declspec(dllimport) uint64_t CreateToolhelp32Snapshot(uint32_t, uint32_t);
__declspec(dllimport) int32_t Process32FirstW(uint64_t, void *);
__declspec(dllimport) int32_t Process32NextW(uint64_t, void *);
__declspec(dllimport) int32_t Thread32First(uint64_t, void *);
__declspec(dllimport) int32_t Module32First(uint64_t, void *);
__declspec(dllimport) int32_t Module32Next(uint64_t, void *);

/* What there is, as toolhelp tells it (WO-059): this process, with its name and
 * its threads; its modules, the program before the DLLs; and nothing of a
 * snapshot that is closed. */
static const char *toolhelp_check(void) {
    static uint32_t e[1080u / 4u];
    const uint32_t me = (uint32_t)vibeos_nt_rd64(vibeos_nt_teb() + VIBEOS_TEB_CLIENT_PROCESS);
    const uint16_t *exe = (const uint16_t *)(const void *)((const uint8_t *)e + 44u);
    const char *mod = (const char *)e + 48u;
    const uint64_t *base = (const uint64_t *)(const void *)((const uint8_t *)e + 24u);
    uint64_t s = CreateToolhelp32Snapshot(2u, 0);
    uint32_t mine = 0, n = 0, k32 = 0;
    int32_t more;

    e[0] = 568u;
    for (more = Process32FirstW(s, e); more; more = Process32NextW(s, e)) {
        if (e[2] == me) {
            mine++;
            n = e[7] >= 1u && exe[0] != 0 && exe[0] != '/' && exe[0] != '\\';
        }
    }
    if (GetLastError() != 18u || mine != 1u || n != 1u) {
        return "NT_HELLO_FAIL k32_toolhelp_process\n";
    }
    e[0] = 28u;
    if (Thread32First(s, e) || !CloseHandle(s) || Process32FirstW(s, e)) {
        return "NT_HELLO_FAIL k32_toolhelp_kinds\n";
    }
    s = CreateToolhelp32Snapshot(8u, 0);
    e[0] = 568u;
    n = 0;
    for (more = Module32First(s, e); more; more = Module32Next(s, e)) {
        if (n == 0u && *base != GetModuleHandleA(0)) {
            return "NT_HELLO_FAIL k32_toolhelp_program_first\n";
        }
        n++;
        k32 += *base == GetModuleHandleA("kernel32.dll") && e[2] == me &&
               (mod[0] | 0x20) == 'k' && mod[8] == '.';
    }
    if (n < 3u || k32 != 1u || !CloseHandle(s)) {
        return "NT_HELLO_FAIL k32_toolhelp_modules\n";
    }
    return "";
}

/* Answers one question, on the server's side of a pipe of messages. */
static uint32_t __attribute__((ms_abi)) pipe_answers(void *arg) {
    char b[8];
    uint32_t n = 0;

    (void)arg;
    return (ConnectNamedPipe(g_pipe_server, 0) || GetLastError() == 535u) &&
           ReadFile(g_pipe_server, b, sizeof(b), &n, 0) && n == 3u && b[0] == 'a' &&
           WriteFile(g_pipe_server, "answer", 6u, &n, 0) ? 7u : 0u;
}

/* ---- fibers, their storage, and what a process can be asked (WO-015, WO-058) ---- */

__declspec(dllimport) void *ConvertThreadToFiber(void *);
__declspec(dllimport) int32_t ConvertFiberToThread(void);
__declspec(dllimport) void *CreateFiber(size_t, void (*)(void *), void *);
__declspec(dllimport) void SwitchToFiber(void *);
__declspec(dllimport) void DeleteFiber(void *);
__declspec(dllimport) int32_t IsThreadAFiber(void);
__declspec(dllimport) uint32_t FlsAlloc(void *);
__declspec(dllimport) int32_t FlsFree(uint32_t);
__declspec(dllimport) void *FlsGetValue(uint32_t);
__declspec(dllimport) int32_t FlsSetValue(uint32_t, void *);
__declspec(dllimport) int32_t QueryFullProcessImageNameA(uint64_t, uint32_t, char *, uint32_t *);
__declspec(dllimport) int32_t GetProcessHandleCount(uint64_t, uint32_t *);
__declspec(dllimport) int32_t FreeConsole(void);
__declspec(dllimport) int32_t AllocConsole(void);

static void *g_fiber_home, *g_fiber_other;
static uint32_t g_fiber_index;
static volatile uint32_t g_fiber_turns, g_fls_freed;

static void __attribute__((ms_abi)) fiber_value_gone(void *v) {
    g_fls_freed += (uint32_t)(uintptr_t)v;
}

/* Its own stack, big enough to write on, its own value; and the registers a
 * call keeps, changed here, are the other side's again after the switch. */
static void __attribute__((ms_abi)) fiber_routine(void *arg) {
    volatile uint8_t deep[2048];
    uint64_t lo = vibeos_nt_rd64(vibeos_nt_teb() + VIBEOS_TEB_STACK_LIMIT), hi = vibeos_nt_rd64(vibeos_nt_teb() + VIBEOS_TEB_STACK_BASE);

    deep[0] = 1;
    deep[2047] = 2;
    for (;;) {
        if ((uint64_t)(uintptr_t)deep > lo && (uint64_t)(uintptr_t)deep < hi && *(uint32_t *)arg == 77u &&
            deep[0] == 1 && deep[2047] == 2 && FlsGetValue(g_fiber_index) == (g_fiber_turns ? (void *)5 : (void *)0)) {
            g_fiber_turns++;
        }
        FlsSetValue(g_fiber_index, (void *)5);
        __asm__ __volatile__("xorps %%xmm6,%%xmm6\n\tmovq $-1,%%rbx" ::: "xmm6", "rbx");
        SwitchToFiber(g_fiber_home);
    }
}

static uint32_t __attribute__((ms_abi)) fls_thread(void *arg) {
    (void)arg;
    FlsSetValue(g_fiber_index, (void *)100);
    return 0;
}

static const char *fiber_check(void) {
    uint32_t arg = 77u, n = 0, more = 0;
    uint64_t th = 0, kept = 0x1122334455667788ull, got = 0;
    void *other;
    char name[128];

    g_fiber_index = FlsAlloc((void *)fiber_value_gone);
    g_fiber_home = ConvertThreadToFiber(0);
    if (!g_fiber_home || !IsThreadAFiber() || ConvertThreadToFiber(0) || GetLastError() != 1280u ||
        !FlsSetValue(g_fiber_index, (void *)9)) {
        return "NT_HELLO_FAIL k32_fiber_convert\n";
    }
    g_fiber_other = CreateFiber(0, fiber_routine, &arg);
    if (!g_fiber_other) {
        return "NT_HELLO_FAIL k32_fiber_create\n";
    }
    SwitchToFiber(g_fiber_other);
    other = g_fiber_other;
    /* xmm6 is a call's to keep: put a value there, switch, and look. */
    __asm__ __volatile__("movq %2,%%xmm6\n\tsubq $32,%%rsp\n\tcall *%3\n\taddq $32,%%rsp\n\tmovq %%xmm6,%0"
                         : "=r"(got), "+c"(other) : "r"(kept), "r"((void *)SwitchToFiber)
                         : "rax", "rdx", "r8", "r9", "r10", "r11", "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6",
                           "memory", "cc");
    if (g_fiber_turns != 2u || got != kept || FlsGetValue(g_fiber_index) != (void *)9) {
        return "NT_HELLO_FAIL k32_fiber_switch\n";
    }
    DeleteFiber(g_fiber_other);
    if (g_fls_freed != 5u || !ConvertFiberToThread() || IsThreadAFiber() || ConvertFiberToThread() ||
        GetLastError() != 1281u) {
        return "NT_HELLO_FAIL k32_fiber_delete\n";
    }
    if (NtCreateThreadEx(&th, 0x001FFFFFu, 0, VIBEOS_NT_CURRENT_PROCESS, (void *)fls_thread, 0, 0, 0, 0, 0, 0) != 0 ||
        WaitForSingleObject(th, 10000u) != 0u || !CloseHandle(th) || g_fls_freed != 105u ||
        !FlsFree(g_fiber_index) || g_fls_freed != 114u) {
        return "NT_HELLO_FAIL k32_fls_thread\n";
    }
    n = (uint32_t)sizeof(name);
    if (!QueryFullProcessImageNameA(VIBEOS_NT_CURRENT_PROCESS, 0, name, &n) || name[0] != 'C' || name[2] != '\\' ||
        name[n] != 0 || name[n - 4u] != '.' || !GetProcessHandleCount(VIBEOS_NT_CURRENT_PROCESS, &n) || n == 0u ||
        NtCreateEvent(&th, 0x001F0003u, 0, 0, 0) != 0 || !GetProcessHandleCount(VIBEOS_NT_CURRENT_PROCESS, &more) ||
        more != n + 1u || !CloseHandle(th)) {
        return "NT_HELLO_FAIL k32_process_query\n";
    }
    n = TlsAlloc();
    if (lstrlenA((const char *)0xDEADBEEFull) != 0 || lstrlenA("four") != 4 || n == 0u || !TlsFree(n)) {
        return "NT_HELLO_FAIL k32_strlen_tls\n";
    }
    name[6] = '!';
    if (lstrcpyA(name, "one") != name || lstrcatA(name, "two") != name || lstrlenA(name) != 6 ||
        lstrcpynA(name + 1, "wxyz", 3) != name + 1 || name[0] != 'o' || name[1] != 'w' || name[2] != 'x' || name[3] || name[4] != 'w') {
        return "NT_HELLO_FAIL k32_strcpy\n";
    }
    if (AllocConsole() || GetLastError() != 5u || !FreeConsole() || FreeConsole() || !AllocConsole()) {
        return "NT_HELLO_FAIL k32_free_console\n";
    }
    return 0;
}

/* An anonymous pipe, drained after its writer closed; and a named one, asked
 * from another thread by CallNamedPipe. */
static const char *pipe_check(void) {
    int64_t limit = -300000000;
    uint64_t rd, wr, th;
    char b[8];
    uint32_t n = 0, there = 0;

    if (!CreatePipe(&rd, &wr, 0, 0) || !WriteFile(wr, "pipe", 4u, &n, 0) || !PeekNamedPipe(rd, 0, 0, 0, &there, 0) ||
        there != 4u || !CloseHandle(wr) || !ReadFile(rd, b, sizeof(b), &n, 0) || n != 4u || b[3] != 'e' ||
        ReadFile(rd, b, sizeof(b), &n, 0) || GetLastError() != 109u || !CloseHandle(rd)) {
        return "NT_HELLO_FAIL k32_pipe\n";
    }
    g_pipe_server = CreateNamedPipeA("\\\\.\\pipe\\hello", 3u, 6u, 1u, 0, 0, 0, 0);
    if (g_pipe_server == ~0ull ||
        NtCreateThreadEx(&th, 0x001FFFFFu, 0, VIBEOS_NT_CURRENT_PROCESS, (void *)pipe_answers, 0, 0, 0, 0, 0, 0) !=
            VIBEOS_STATUS_SUCCESS ||
        !CallNamedPipeA("\\\\.\\pipe\\hello", "ask", 3u, b, sizeof(b), &n, 10000u) || n != 6u || b[0] != 'a' ||
        NtWaitForSingleObject(th, 0, &limit) != VIBEOS_STATUS_SUCCESS || !CloseHandle(g_pipe_server)) {
        return "NT_HELLO_FAIL k32_named_pipe\n";
    }
    (void)NtClose(th);
    {
        const char *why = toolhelp_check();

        return why[0] ? why : pipe_overlapped_check();
    }
}

/* A mailslot (WO-054): two messages told apart, and a read of none that ends. */
static const char *mailslot_check(void) {
    static const char name[] = "\\\\.\\mailslot\\hello";
    uint64_t s = CreateMailslotA(name, 0, 0, 0);
    uint64_t w = CreateFileA(name, 0x40000000u, 3u, 0, 3u, 0, 0);
    uint32_t n = 0, next = 0, count = 0, wait = 0;
    char b[8];

    if (s == ~0ull || w == ~0ull || CreateMailslotA(name, 0, 0, 0) != ~0ull ||
        CreateMailslotA("hello", 0, 0, 0) != ~0ull || GetLastError() != 123u || !WriteFile(w, "one", 3u, &n, 0) ||
        !WriteFile(w, "four", 4u, &n, 0) || !GetMailslotInfo(s, 0, &next, &count, 0) || next != 3u || count != 2u ||
        !ReadFile(s, b, sizeof(b), &n, 0) || n != 3u || !ReadFile(s, b, sizeof(b), &n, 0) || n != 4u ||
        b[3] != 'r' || ReadFile(s, b, sizeof(b), &n, 0) || GetLastError() != 121u ||
        !SetMailslotInfo(s, 0xFFFFFFFFu) || !GetMailslotInfo(s, 0, &next, 0, &wait) || next != 0xFFFFFFFFu ||
        wait != 0xFFFFFFFFu || WriteFile(s, "no", 2u, &n, 0) || GetLastError() != 5u || !CloseHandle(s) ||
        WriteFile(w, "late", 4u, &n, 0) || !CloseHandle(w)) {
        return "NT_HELLO_FAIL k32_mailslot\n";
    }
    return 0;
}

static uint32_t g_io_moved;

static void __attribute__((ms_abi)) io_routine(uint32_t error, uint32_t moved, void *overlapped) {
    (void)overlapped;
    g_io_moved = error == 0u ? moved : ~0u;
}

/* A pipe that is not waited for (WO-123): a listen and a read that are told
 * later, by an event and by a routine; and one whose caller waits after all. */
static const char *pipe_overlapped_check(void) {
    static const char name[] = "\\\\.\\pipe\\later";
    uint64_t s, c, port, key = 0, ov[4] = { 0 }, ov2[4] = { 0 };
    void *told = 0;
    char b[8] = { 0 };
    uint32_t n = 0;

    ov[3] = CreateEventA(0, 1, 0, 0);
    s = CreateNamedPipeA(name, 0x40000003u, 0u, 1u, 0, 0, 0, 0);
    if (s == ~0ull || ConnectNamedPipe(s, ov) || GetLastError() != 997u || GetOverlappedResult(s, ov, &n, 0) ||
        GetLastError() != 996u) {
        return "NT_HELLO_FAIL k32_pipe_listens_later\n";
    }
    c = CreateFileA(name, 0xC0000000u, 0, 0, 3u, 0x40000000u, 0);
    if (c == ~0ull || !GetOverlappedResult(s, ov, &n, 1) || ReadFile(s, b, sizeof(b), 0, ov) || GetLastError() != 997u ||
        !WriteFile(c, "told", 4u, &n, 0) || !GetOverlappedResult(s, ov, &n, 1) || n != 4u || b[3] != 'd') {
        return "NT_HELLO_FAIL k32_pipe_reads_later\n";
    }
    ov[3] = 0;
    if (!ReadFileEx(s, b, sizeof(b), ov, (void *)io_routine) || !WriteFile(c, "again", 5u, &n, 0) || g_io_moved != 0u ||
        SleepEx(1000u, 1) != 0xC0u || g_io_moved != 5u || b[4] != 'n') {
        return "NT_HELLO_FAIL k32_pipe_calls_back\n";
    }
    port = CreateIoCompletionPort(c, 0, 77u, 0);
    if (port == 0u || ReadFile(c, b, sizeof(b), 0, ov) || GetLastError() != 997u || !WriteFile(s, "port", 4u, &n, ov2) ||
        !GetQueuedCompletionStatus(port, &n, &key, &told, 1000u) || n != 4u || key != 77u || told != (void *)ov ||
        b[0] != 'p' || !CloseHandle(port)) {
        return "NT_HELLO_FAIL k32_pipe_port\n";
    }
    if (!WriteFile(c, "here", 4u, &n, ov2) || !ReadFile(s, b, sizeof(b), &n, 0) || n != 4u || b[3] != 'e' ||
        !CloseHandle(c) || !CloseHandle(s)) {
        return "NT_HELLO_FAIL k32_pipe_waits_after_all\n";
    }
    return 0;
}

static void watched_makes(void) {
    int64_t soon = -500000;   /* 50 ms: the watch is waiting by then */

    (void)NtDelayExecution(0, &soon);
    (void)CreateDirectoryA("C:\\tmp\\kw\\made", 0);
    RtlExitUserThread(0);
}

__declspec(dllimport) uint32_t GetFileAttributesA(const char *);
__declspec(dllimport) int32_t GetHandleInformation(uint64_t, uint32_t *);
__declspec(dllimport) int32_t SetHandleInformation(uint64_t, uint32_t, uint32_t);

/* A handle's own flags, and a file that goes with its last handle. */
static const char *handle_check(void) {
    uint64_t h = CreateFileA("C:\\tmp\\goes.txt", 0x40000000u, 1u, 0, 2u, 0x04000000u, 0);
    uint32_t info = 9u;

    if (h == ~0ull || !GetHandleInformation(h, &info) || info != 0u || !SetHandleInformation(h, 3u, 3u) ||
        !GetHandleInformation(h, &info) || info != 3u || CloseHandle(h) || GetLastError() != 6u ||
        !SetHandleInformation(h, 2u, 0) || !GetHandleInformation(h, &info) || info != 1u || !CloseHandle(h) ||
        GetFileAttributesA("C:\\tmp\\goes.txt") != 0xFFFFFFFFu) {
        return "NT_HELLO_FAIL k32_handle_flags\n";
    }
    return 0;
}

/* A directory watched, and what another thread makes in it told by name. */
static const char *write_watch_check(void) {
    int64_t limit = -300000000;
    uint64_t dir, th, ov[4] = { 0, 0, 0, 0 };
    uint32_t buf[64], n = 0;
    int ok;

    if (!CreateDirectoryA("C:\\tmp\\kw", 0)) {
        return "NT_HELLO_FAIL k32_watch_dir\n";
    }
    dir = CreateFileA("C:\\tmp\\kw", 0x80000000u, 7u, 0, 3u, 0x42000000u, 0);
    ov[3] = CreateEventA(0, 1, 0, 0);
    ok = dir != ~0ull && ReadDirectoryChangesW(dir, buf, sizeof(buf), 0, 0x2u, 0, ov, 0) &&
         !GetOverlappedResult(dir, ov, &n, 0) && GetLastError() == 996u &&
         NtCreateThreadEx(&th, 0x001FFFFFu, 0, VIBEOS_NT_CURRENT_PROCESS, (void *)watched_makes, 0, 0, 0, 0, 0, 0) ==
             VIBEOS_STATUS_SUCCESS &&
         GetOverlappedResult(dir, ov, &n, 1) && n == 20u && buf[0] == 0u && buf[1] == 1u && buf[2] == 8u &&
         buf[3] == 0x0061006Du && NtWaitForSingleObject(th, 0, &limit) == VIBEOS_STATUS_SUCCESS;
    (void)CloseHandle(dir);
    (void)CloseHandle(ov[3]);
    (void)RemoveDirectoryA("C:\\tmp\\kw\\made");
    return ok && RemoveDirectoryA("C:\\tmp\\kw") ? 0 : "NT_HELLO_FAIL k32_watch\n";
}

static volatile uint32_t g_pool_ran, g_wait_ran;

static uint32_t pool_item(void *by) {
    (void)__sync_add_and_fetch(&g_pool_ran, (uint32_t)(uintptr_t)by);
    return 0;
}

static void pool_work(void *instance, void *by, void *work) {
    (void)instance;
    (void)work;
    Sleep(1);
    (void)__sync_add_and_fetch(&g_pool_ran, (uint32_t)(uintptr_t)by);
}

static void pool_wait(void *context, uint8_t timed_out) {
    (void)context;
    (void)__sync_add_and_fetch(&g_wait_ran, timed_out ? 100u : 1u);
}

/* The thread pool: items, a work object waited for, and a registered wait. */
static const char *pool_check(void) {
    uint64_t ev = CreateEventA(0, 0, 0, 0), wait = 0;
    uint32_t i;
    void *w = CreateThreadpoolWork((void *)pool_work, (void *)100, 0);

    for (i = 0; i < 50u; i++) {
        if (!QueueUserWorkItem((void *)pool_item, (void *)1, 0)) {
            return "NT_HELLO_FAIL k32_pool_item\n";
        }
    }
    for (i = 0; w && i < 20u; i++) {
        SubmitThreadpoolWork(w);
    }
    WaitForThreadpoolWorkCallbacks(w, 0);
    if (!w || g_pool_ran < 2000u) {
        return "NT_HELLO_FAIL k32_pool_wait\n";
    }
    CloseThreadpoolWork(w);
    for (i = 0; i < 500u && g_pool_ran != 2050u; i++) {
        Sleep(10);
    }
    if (g_pool_ran != 2050u) {
        return "NT_HELLO_FAIL k32_pool_items\n";
    }
    if (!RegisterWaitForSingleObject(&wait, ev, (void *)pool_wait, 0, 0xFFFFFFFFu, 0)) {
        return "NT_HELLO_FAIL k32_pool_register\n";
    }
    (void)SetEvent(ev);
    for (i = 0; i < 500u && g_wait_ran != 1u; i++) {
        Sleep(10);
    }
    if (g_wait_ran != 1u || !UnregisterWaitEx(wait, ~0ull)) {
        return "NT_HELLO_FAIL k32_pool_signalled\n";
    }
    (void)SetEvent(ev);
    Sleep(30);
    if (g_wait_ran != 1u || UnregisterWait(0) || GetLastError() != 6u || NtResetEvent(ev, 0) != VIBEOS_STATUS_SUCCESS ||
        !RegisterWaitForSingleObject(&wait, ev, (void *)pool_wait, 0, 30, 8u /* WT_EXECUTEONLYONCE */)) {
        return "NT_HELLO_FAIL k32_pool_unregistered\n";
    }
    for (i = 0; i < 500u && g_wait_ran < 2u; i++) {
        Sleep(10);
    }
    (void)UnregisterWaitEx(wait, ~0ull);
    (void)NtClose(ev);
    return g_wait_ran == 101u ? 0 : "NT_HELLO_FAIL k32_pool_timeout\n";
}

typedef struct {
    void *queue, *timer;
    volatile uint32_t ran;
    uint32_t sleeps, last;   /* deletes itself in this call, 0 never */
    volatile uint32_t pending;
} ticked_t;

static void ticks(void *p, uint8_t timed_out) {
    ticked_t *t = (ticked_t *)p;
    const uint32_t n = __sync_add_and_fetch(&t->ran, timed_out ? 1u : 1000u);

    if (n == t->last) {
        SetLastError(0);
        t->pending = !DeleteTimerQueueTimer(t->queue, t->timer, 0) && GetLastError() == 997u;
    }
    if (t->sleeps) {
        Sleep(t->sleeps);
    }
}

/* Timer queues: a timer that fires once, one that repeats until it deletes
 * itself, one changed, and a queue deleted with a callback still running. */
static const char *timers_check(void) {
    void *q = CreateTimerQueue();
    static ticked_t once, again, slow, late;
    uint64_t gone = CreateEventA(0, 1, 0, 0);
    uint32_t i;

    again.queue = q;
    again.last = 3;
    slow.sleeps = 300;
    if (!q || !CreateTimerQueueTimer(&once.timer, q, (void *)ticks, &once, 0, 0, 0) ||
        !CreateTimerQueueTimer(&again.timer, q, (void *)ticks, &again, 30, 30, 0) ||
        !CreateTimerQueueTimer(&late.timer, q, (void *)ticks, &late, 60000, 0, 0)) {
        return "NT_HELLO_FAIL k32_timer_made\n";
    }
    for (i = 0; i < 500u && !again.pending; i++) {
        Sleep(10);
    }
    Sleep(100);
    if (once.ran != 1u || again.ran != 3u || !again.pending || late.ran != 0u) {
        return "NT_HELLO_FAIL k32_timer_ran\n";
    }
    if (!ChangeTimerQueueTimer(q, once.timer, 0, 10) || !ChangeTimerQueueTimer(q, late.timer, 0, 0)) {
        return "NT_HELLO_FAIL k32_timer_changed\n";
    }
    for (i = 0; i < 500u && late.ran == 0u; i++) {
        Sleep(10);
    }
    if (late.ran != 1u || once.ran != 1u || !DeleteTimerQueueTimer(q, late.timer, ~0ull) ||
        !CreateTimerQueueTimer(&slow.timer, q, (void *)ticks, &slow, 0, 0, 0)) {
        return "NT_HELLO_FAIL k32_timer_late\n";
    }
    for (i = 0; i < 500u && slow.ran == 0u; i++) {
        Sleep(1);
    }
    if (DeleteTimerQueueEx(q, gone) || GetLastError() != 997u || NtWaitForSingleObject(gone, 0, 0) != 0u) {
        return "NT_HELLO_FAIL k32_timer_pending\n";
    }
    (void)NtClose(gone);
    /* The queue nobody made: its timers are deleted, and it is not. */
    slow.ran = 0;
    if (!CreateTimerQueueTimer(&slow.timer, 0, (void *)ticks, &slow, 0, 0, 0) ||
        !DeleteTimerQueueTimer(0, slow.timer, ~0ull) || slow.ran != 1u || DeleteTimerQueueEx(0, 0) ||
        GetLastError() != 6u) {
        return "NT_HELLO_FAIL k32_timer_default\n";
    }
    return 0;
}

__declspec(dllimport) uint32_t GetPrivateProfileStringA(const char *, const char *, const char *, char *, uint32_t,
                                                        const char *);
__declspec(dllimport) uint32_t GetPrivateProfileIntA(const char *, const char *, int32_t, const char *);
__declspec(dllimport) int32_t WritePrivateProfileStringA(const char *, const char *, const char *, const char *);
__declspec(dllimport) uint32_t GetPrivateProfileSectionA(const char *, char *, uint32_t, const char *);
__declspec(dllimport) uint32_t GetPrivateProfileStringW(const uint16_t *, const uint16_t *, const uint16_t *,
                                                        uint16_t *, uint32_t, const uint16_t *);

/* A list with nothing in it is two zeros where two fit, and one where one does. */
static const char *profile_nothing_check(void) {
    static const char ini[] = "C:\\tmp\\nothing.ini", text[] = "[None]\r\n";
    static const uint16_t wide[] = u"C:\\tmp\\nothing.ini";
    uint64_t h = CreateFileA(ini, 0x40000000u, 0, 0, 2u, 0x80u, 0);
    char a[4] = "xxx";
    uint16_t w[4] = u"xxx";
    uint32_t n;

    if (h == ~0ull || !WriteFile(h, text, sizeof(text) - 1u, &n, 0) || !CloseHandle(h)) {
        return "NT_HELLO_FAIL k32_profile_nothing_file\n";
    }
    if (GetPrivateProfileSectionA("None", a, 3u, ini) != 0u || a[0] || a[1] || a[2] != 'x' ||
        GetPrivateProfileStringW(u"None", 0, 0, w, 3u, wide) != 0u || w[0] || w[1] || w[2] != 'x') {
        return "NT_HELLO_FAIL k32_profile_nothing\n";
    }
    a[1] = 'x';
    if (GetPrivateProfileSectionA("None", a, 1u, ini) != 0u || a[0] || a[1] != 'x') {
        return "NT_HELLO_FAIL k32_profile_nothing_small\n";
    }
    return 0;
}

/* A profile file: keys added, changed and taken away, and the rest of the text
 * left as it was, a comment and the order of the lines too. */
static const char *profile_check(void) {
    static const char ini[] = "C:\\tmp\\hello.ini", text[] = "; kept\r\n[One]\r\na = 1\r\n\r\n[Two]\r\nb=\"x y\"\r\n",
                      want[] = "; kept\r\n[One]\r\na=-7\r\nc=new\r\n\r\n[Two]\r\n[Three]\r\nd=4\r\n";
    char buf[128];
    uint32_t n = 0, i;
    uint64_t h = CreateFileA(ini, 0x40000000u, 0, 0, 2u, 0x80u, 0);

    if (h == ~0ull || !WriteFile(h, text, sizeof(text) - 1u, &n, 0) || !CloseHandle(h) ||
        GetPrivateProfileStringA("two", "B", "", buf, sizeof(buf), ini) != 3u || buf[0] != 'x' || buf[2] != 'y' ||
        GetPrivateProfileIntA("One", "a", 9, ini) != 1u || GetPrivateProfileIntA("One", "b", 9, ini) != 9u) {
        return "NT_HELLO_FAIL k32_profile_read\n";
    }
    if (!WritePrivateProfileStringA("One", "a", "-7", ini) || !WritePrivateProfileStringA("one", "c", "new", ini) ||
        !WritePrivateProfileStringA("Two", "b", 0, ini) || !WritePrivateProfileStringA("Three", "d", "4", ini) ||
        GetPrivateProfileIntA("One", "a", 9, ini) != (uint32_t)-7) {
        return "NT_HELLO_FAIL k32_profile_write\n";
    }
    h = CreateFileA(ini, 0x80000000u, 0, 0, 3u, 0x80u, 0);
    if (h == ~0ull || !ReadFile(h, buf, sizeof(buf), &n, 0) || !CloseHandle(h) || n != sizeof(want) - 1u) {
        return "NT_HELLO_FAIL k32_profile_size\n";
    }
    for (i = 0; i < n; i++) {
        if (buf[i] != want[i]) {
            return "NT_HELLO_FAIL k32_profile_text\n";
        }
    }
    return profile_nothing_check();
}

__declspec(dllimport) void *VirtualAlloc(void *, uint64_t, uint32_t, uint32_t);
__declspec(dllimport) int32_t VirtualFree(void *, uint64_t, uint32_t);
__declspec(dllimport) uint32_t GetWriteWatch(uint32_t, void *, uint64_t, void **, uint64_t *, uint32_t *);
__declspec(dllimport) uint32_t ResetWriteWatch(void *, uint64_t);

/* Memory whose written pages are told (WO-002). What forgetting one takes is
 * seen here alone: a core remembers a page as written, and does not write it
 * down a second time unless it was made to forget too. */
static const char *watch_check(void) {
    volatile uint8_t *m = VirtualAlloc(0, 0x10000u, 0x00203000u /* watch, reserve, commit */, 4u);
    void *at[16];
    uint64_t n = 16;
    uint32_t page = 0, i;

    if (!m) {
        return "NT_HELLO_FAIL k32_watch_alloc\n";
    }
    for (i = 0; i < 200u; i++) {
        m[0x3000] = (uint8_t)i;
        n = 16;
        if (GetWriteWatch(1u, (void *)(uintptr_t)m, 0x10000u, at, &n, &page) != 0u || n != 1u ||
            at[0] != (void *)(uintptr_t)(m + 0x3000) || page != 0x1000u) {
            return "NT_HELLO_FAIL k32_watch_again\n";
        }
    }
    m[0] = 1;
    n = 16;
    if (ResetWriteWatch((void *)(uintptr_t)m, 0x10000u) != 0u ||
        GetWriteWatch(0u, (void *)(uintptr_t)m, 0x10000u, at, &n, &page) != 0u || n != 0u ||
        GetWriteWatch(0u, (void *)(uintptr_t)m, 0x11000u, at, &n, &page) != ~0u || GetLastError() != 87u) {
        return "NT_HELLO_FAIL k32_watch_reset\n";
    }
    return VirtualFree((void *)(uintptr_t)m, 0, 0x8000u) ? 0 : "NT_HELLO_FAIL k32_watch_free\n";
}

static uint64_t g_context;

static uint32_t context_of_maker(void *seen) {
    return GetCurrentActCtx((uint64_t *)seen) != 0;
}

/* An activation context carried about, and a thread that begins in it. */
static const char *context_check(void) {
    struct {
        uint32_t size, flags;
        const char *source;
        uint64_t rest[4];
    } c = { sizeof(c), 0, "C:\\tmp", { 0, 0, 0, 0 } };
    int64_t limit = -300000000;
    uint64_t cookie = 0, seen = 1, th;
    uint32_t was = 9u;

    g_context = CreateActCtxA(&c);
    if (g_context == ~0ull || !GetCurrentActCtx(&seen) || seen != 0u || !ActivateActCtx(g_context, &cookie) ||
        (th = CreateThread(0, 0, (void *)context_of_maker, &seen, 0, 0)) == 0u ||
        NtWaitForSingleObject(th, 0, &limit) != VIBEOS_STATUS_SUCCESS || seen != g_context ||
        DeactivateActCtx(0, cookie + 1u) || !DeactivateActCtx(0, cookie) || !GetCurrentActCtx(&seen) || seen != 0u) {
        return "NT_HELLO_FAIL k32_actctx\n";
    }
    (void)NtClose(th);
    ReleaseActCtx(g_context);
    ReleaseActCtx(g_context);   /* the thread's */
    c.source = "C:\\tmp\\no.manifest";
    if (CreateActCtxA(&c) != ~0ull || GetLastError() != 2u) {
        return "NT_HELLO_FAIL k32_actctx_missing\n";
    }
    if (!SetThreadErrorMode(0x8001u, &was) || was != 0u || GetThreadErrorMode() != 0x8001u ||
        SetThreadErrorMode(4u, 0) || !SetThreadErrorMode(0, 0)) {
        return "NT_HELLO_FAIL k32_error_mode\n";
    }
    return 0;
}

static const char *sync_check(void) {
    int64_t limit = -300000000;   /* thirty seconds: a lost wake is a failure, not a hang */
    uint64_t th[SYNC_THREADS], h, h2;
    char name[64], roots[8];
    uint32_t i, ok = 1;

    for (i = 0; i < SYNC_THREADS; i++) {
        if (NtCreateThreadEx(&th[i], 0x001FFFFFu, 0, VIBEOS_NT_CURRENT_PROCESS, (void *)sync_routine, 0, 0, 0, 0,
                             0, 0) != VIBEOS_STATUS_SUCCESS) {
            return "NT_HELLO_FAIL k32_sync_threads\n";
        }
    }
    AcquireSRWLockExclusive(&g_sync_lock);
    while (g_sync_ready < SYNC_THREADS && ok) {
        ok = SleepConditionVariableSRW(&g_sync_cv, &g_sync_lock, 30000u, 0) != 0;
    }
    g_sync_go = 1;
    WakeAllConditionVariable(&g_sync_cv);
    ReleaseSRWLockExclusive(&g_sync_lock);
    for (i = 0; i < SYNC_THREADS; i++) {
        ok = ok && NtWaitForSingleObject(th[i], 0, &limit) == VIBEOS_STATUS_SUCCESS;
        (void)NtClose(th[i]);
    }
    if (!ok) {
        return "NT_HELLO_FAIL k32_sync_wake\n";
    }
    if (g_sync_torn || g_sync_a != SYNC_THREADS * SYNC_ROUNDS || g_sync_b != g_sync_a) {
        return "NT_HELLO_FAIL k32_srw\n";
    }
    AcquireSRWLockExclusive(&g_sync_lock);
    ok = !SleepConditionVariableSRW(&g_sync_cv, &g_sync_lock, 20u, 0) && GetLastError() == 1460u;
    ReleaseSRWLockExclusive(&g_sync_lock);
    if (!ok) {
        return "NT_HELLO_FAIL k32_condvar_timeout\n";
    }
    h = CreateFileA("C:\\tmp\\kl", 0xC0000000u, 3u, 0, 2u, 0x80u, 0);
    {
        uint64_t at[4] = { 0, 0, 3u, 0 };
        uint32_t n = 0;

        if (!WriteFile(h, "0123456789", 10u, &n, 0) || !ReadFile(h, name, 4u, &n, at) || n != 4u || name[0] != '3' ||
            at[1] != 4u || (at[2] = 10u, ReadFile(h, name, 4u, &n, at)) || GetLastError() != 38u) {
            return "NT_HELLO_FAIL k32_read_at\n";
        }
    }
    h2 = CreateFileA("C:\\tmp\\kl", 0xC0000000u, 3u, 0, 3u, 0x80u, 0);
    if (!LockFile(h, 0, 0, 10u, 0) || LockFile(h2, 5u, 0, 10u, 0) || GetLastError() != 33u ||
        !LockFile(h2, 10u, 0, 10u, 0) || !UnlockFile(h, 0, 0, 10u, 0) || UnlockFile(h, 0, 0, 10u, 0) ||
        GetLastError() != 158u || !CloseHandle(h) || !CloseHandle(h2) || !DeleteFileA("C:\\tmp\\kl")) {
        return "NT_HELLO_FAIL k32_lock_file\n";
    }
    h = FindFirstVolumeA(name, 64u);
    if (h == ~0ull || name[48] != '\\' || FindNextVolumeA(h, name, 64u) || GetLastError() != 18u ||
        !FindVolumeClose(h) || GetLogicalDriveStringsA(8u, roots) != 4u || roots[0] != 'C' || roots[4] != 0) {
        return "NT_HELLO_FAIL k32_volumes\n";
    }
    {
        const char *bad = pipe_check();

        bad = bad ? bad : mailslot_check();
        bad = bad ? bad : watch_check();
        bad = bad ? bad : context_check();
        bad = bad ? bad : pool_check();
        bad = bad ? bad : timers_check();
        bad = bad ? bad : profile_check();
        bad = bad ? bad : write_watch_check();
        bad = bad ? bad : handle_check();
        bad = bad ? bad : fiber_check();
        bad = bad ? bad : turn_check();
        return bad ? bad : library_check();
    }
}

/* The directory a process is in stays; "dir\\nul" is there while dir is, and
 * writing to NUL keeps nothing; a move replaces when told to; a DLL has a path. */
static const char *directory_check(void) {
    static uint64_t list[2] __attribute__((aligned(16))), item[4] __attribute__((aligned(16)));
    static uint8_t found[592];
    char was[260], name[64];
    uint64_t h, k = 0;
    uint32_t n = 0;

    if (!GetCurrentDirectoryA(260u, was) || !CreateDirectoryA("C:\\tmp\\kd", 0) ||
        !SetCurrentDirectoryA("C:\\tmp\\kd") || RemoveDirectoryA("C:\\tmp\\kd") || GetLastError() != 32u) {
        return "NT_HELLO_FAIL k32_curdir_held\n";
    }
    h = FindFirstFileA("C:\\tmp\\kd\\nul", found);
    if (h == ~0ull || !FindClose(h) || !SetCurrentDirectoryA(was) || !RemoveDirectoryA("C:\\tmp\\kd") ||
        FindFirstFileA("C:\\tmp\\kd\\nul", found) != ~0ull) {
        return "NT_HELLO_FAIL k32_dir_nul\n";
    }
    h = CreateFileA("nul", 0x40000000u, 0, 0, 2u, 0x80u, 0);
    if (h == ~0ull || !WriteFile(h, "gone", 4u, &n, 0) || n != 4u || !CloseHandle(h)) {
        return "NT_HELLO_FAIL k32_nul\n";
    }
    if (!CloseHandle(CreateFileA("C:\\tmp\\k1", 0x40000000u, 0, 0, 2u, 0x80u, 0)) ||
        !CloseHandle(CreateFileA("C:\\tmp\\k2", 0x40000000u, 0, 0, 2u, 0x80u, 0)) ||
        MoveFileExA("C:\\tmp\\k1", "C:\\tmp\\k2", 0) || GetLastError() != 183u ||
        !MoveFileExA("C:\\tmp\\k1", "C:\\tmp\\k2", 1u) || DeleteFileA("C:\\tmp\\k1") || !DeleteFileA("C:\\tmp\\k2")) {
        return "NT_HELLO_FAIL k32_move_replace\n";
    }
    if (!GetModuleHandleExA(0, "kernel32", &k) || GetModuleFileNameA(k, name, 64u) != 32u || name[20] != 'k') {
        return "NT_HELLO_FAIL k32_module_name\n";
    }
    if (InterlockedPushEntrySList(list, &item[0]) || InterlockedPushEntrySList(list, &item[2]) != &item[0] ||
        QueryDepthSList(list) != 2u || InterlockedPopEntrySList(list) != &item[2] ||
        InterlockedPopEntrySList(list) != &item[0] || InterlockedPopEntrySList(list) || QueryDepthSList(list) != 0u) {
        return "NT_HELLO_FAIL k32_slist\n";
    }
    return sync_check();
}

__declspec(dllimport) int32_t GetVolumeNameForVolumeMountPointA(const char *, char *, uint32_t);
__declspec(dllimport) int32_t CopyFileExA(const char *, const char *, void *, void *, const int32_t *, uint32_t);
__declspec(dllimport) uint32_t SearchPathA(const char *, const char *, const char *, uint32_t, char *, char **);

/* A file copied through the volume's own name, with its time; a copy that must
 * not replace says "exists"; and what is searched for is found. */
static const char *view_check(void);
static const char *copy_check(void) {
    char name[64], found[64], *part = 0;
    int64_t t1 = 0, t2 = 1;
    uint64_t h;
    uint32_t n = 0;

    if (!GetVolumeNameForVolumeMountPointA("C:\\", name, 50u) || name[48] != '\\' || name[49] != 0) {
        return "NT_HELLO_FAIL k32_volume_name\n";
    }
    while (name[n]) {
        n++;
    }
    name[n++] = 't';
    name[n++] = 'm';
    name[n++] = 'p';
    name[n++] = '\\';
    name[n++] = 'k';
    name[n] = 0;
    h = CreateFileA("C:\\tmp\\k0", 0xC0000000u, 0, 0, 2u, 0x80u, 0);
    t1 = 133000000000000000ll;
    if (!SetFileTime(h, 0, 0, &t1) || !CloseHandle(h) || !CopyFileExA("C:\\tmp\\k0", name, 0, 0, 0, 0)) {
        return "NT_HELLO_FAIL k32_copy\n";
    }
    h = CreateFileA("C:\\tmp\\k", 0x80000000u, 7u, 0, 3u, 0x80u, 0);
    if (!GetFileTime(h, 0, 0, &t2) || !CloseHandle(h) || t2 != t1 ||
        CopyFileExA("C:\\tmp\\k0", name, 0, 0, 0, 1u) || GetLastError() != 80u) {
        return "NT_HELLO_FAIL k32_copy_time\n";
    }
    if (SearchPathA("C:\\nowhere;C:\\tmp", "k0", 0, 64u, found, &part) != 9u || !part || part[0] != 'k' ||
        SearchPathA("C:\\tmp", "k9", 0, 64u, found, &part) != 0u) {
        return "NT_HELLO_FAIL k32_search_path\n";
    }
    return DeleteFileA("C:\\tmp\\k") && DeleteFileA("C:\\tmp\\k0") ? view_check() : "NT_HELLO_FAIL k32_copy_removed\n";
}

/* A view of a file, below four gigabytes: a page of it is read by the fault
 * that touches it (M-264), which there has to find the kernel's own map out of
 * the way. And memory only reserved: a page committed through one view is
 * found by a touch through the other (WO-077). */
static const char *view_check(void) {
    vibeos_nt_mem_address_requirements_t where = { 0, 0x20000FFFull, 0 };
    vibeos_nt_mem_ext_param_t param = { VIBEOS_NT_MEM_EXT_ADDRESS_REQUIREMENTS, (uint64_t)(uintptr_t)&where };
    uint64_t h = CreateFileA("C:\\tmp\\kv", 0xC0000000u, 7u, 0, 2u, 0x80u, 0), sec = 0, low = 0, zl = 0, a = 0, za = 0;
    uint64_t b = 0, zb = 0, at, len = 0x1000u;
    int64_t size = 0x4000;
    uint32_t done = 0;

    if (!WriteFile(h, "viewed", 6u, &done, 0) ||
        NtCreateSection(&sec, 0x000F001Fu, 0, 0, VIBEOS_NT_PAGE_WRITECOPY, 0x08000000u, h) != VIBEOS_STATUS_SUCCESS ||
        !CloseHandle(h) ||
        NtMapViewOfSectionEx(sec, VIBEOS_NT_CURRENT_PROCESS, &low, 0, &zl, 0, VIBEOS_NT_PAGE_WRITECOPY, &param, 1u) !=
            VIBEOS_STATUS_SUCCESS || low + zl > 0x20001000ull ||
        NtMapViewOfSection(sec, VIBEOS_NT_CURRENT_PROCESS, &a, 0, 0, 0, &za, 1, 0, VIBEOS_NT_PAGE_READONLY) !=
            VIBEOS_STATUS_SUCCESS || NtClose(sec) != VIBEOS_STATUS_SUCCESS) {
        return "NT_HELLO_FAIL view_map\n";
    }
    if (((volatile char *)(uintptr_t)low)[5] != 'd' || ((volatile char *)(uintptr_t)low)[6] != 0) {
        return "NT_HELLO_FAIL view_bytes\n";
    }
    ((volatile char *)(uintptr_t)low)[0] = 'V';
    if (((volatile char *)(uintptr_t)a)[0] != 'v' || ((volatile char *)(uintptr_t)low)[0] != 'V' ||
        NtUnmapViewOfSection(VIBEOS_NT_CURRENT_PROCESS, low) != VIBEOS_STATUS_SUCCESS ||
        NtUnmapViewOfSection(VIBEOS_NT_CURRENT_PROCESS, a) != VIBEOS_STATUS_SUCCESS || !DeleteFileA("C:\\tmp\\kv")) {
        return "NT_HELLO_FAIL view_copy\n";
    }
    a = za = 0;
    if (NtCreateSection(&sec, 0x000F001Fu, 0, &size, VIBEOS_NT_PAGE_READWRITE, 0x04000000u, 0) !=
            VIBEOS_STATUS_SUCCESS ||
        NtMapViewOfSection(sec, VIBEOS_NT_CURRENT_PROCESS, &a, 0, 0, 0, &za, 1, 0, VIBEOS_NT_PAGE_READWRITE) !=
            VIBEOS_STATUS_SUCCESS ||
        NtMapViewOfSection(sec, VIBEOS_NT_CURRENT_PROCESS, &b, 0, 0, 0, &zb, 1, 0, VIBEOS_NT_PAGE_READWRITE) !=
            VIBEOS_STATUS_SUCCESS) {
        return "NT_HELLO_FAIL view_reserve\n";
    }
    at = a + 0x2000u;
    if (NtAllocateVirtualMemory(VIBEOS_NT_CURRENT_PROCESS, &at, 0, &len, VIBEOS_NT_MEM_COMMIT,
                                VIBEOS_NT_PAGE_READWRITE) != VIBEOS_STATUS_SUCCESS) {
        return "NT_HELLO_FAIL view_commit\n";
    }
    *(volatile uint32_t *)(uintptr_t)at = 0x5EC7u;
    if (*(volatile uint32_t *)(uintptr_t)(b + 0x2000u) != 0x5EC7u ||
        NtUnmapViewOfSection(VIBEOS_NT_CURRENT_PROCESS, a) != VIBEOS_STATUS_SUCCESS ||
        NtUnmapViewOfSection(VIBEOS_NT_CURRENT_PROCESS, b) != VIBEOS_STATUS_SUCCESS ||
        NtClose(sec) != VIBEOS_STATUS_SUCCESS) {
        return "NT_HELLO_FAIL view_shared\n";
    }
    return directory_check();
}

static const char *heap_volume_check(void) {
    uint64_t entry[5] = { 0 }, status[8] = { 64u }, avail = 0, total = 0, h = HeapCreate(0, 0, 0);
    uint32_t longest = 0, busy = 0;
    void *p = h ? HeapAlloc(h, 8u, 3u << 20) : 0;
    char type[16];

    if (!p || HeapFree(GetProcessHeap(), 0, p)) {
        return "NT_HELLO_FAIL k32_heap_create\n";
    }
    while (HeapWalk(h, entry)) {
        busy += (entry[1] >> 48) == 4u && entry[0] == (uint64_t)(uintptr_t)p && (uint32_t)entry[1] == 3u << 20;
    }
    if (busy != 1u || GetLastError() != 259u || !HeapDestroy(h) || HeapDestroy(h) || HeapDestroy(GetProcessHeap())) {
        return "NT_HELLO_FAIL k32_heap_walk\n";
    }
    if (!GlobalMemoryStatusEx(status) || status[1] < (64ull << 20) || status[2] == 0u || status[2] >= status[1]) {
        return "NT_HELLO_FAIL k32_memory_status\n";
    }
    if (!GetDiskFreeSpaceExA("C:\\", &avail, &total, 0) || total == 0u || avail > total ||
        !GetVolumeInformationA("C:\\", 0, 0, 0, &longest, 0, type, 16) || longest != 255u || type[0] == 0) {
        return "NT_HELLO_FAIL k32_volume\n";
    }
    return copy_check();
}

__declspec(dllimport) int32_t ReadProcessMemory(uint64_t, const void *, void *, uint64_t, uint64_t *);
__declspec(dllimport) int32_t IsBadReadPtr(const void *p, uintptr_t size);
__declspec(dllimport) int32_t IsBadWritePtr(void *p, uintptr_t size);

__declspec(dllimport) uint32_t NtAreMappedFilesTheSame(const void *, const void *);

static const char *kernel32_check(void) {
    int64_t ft = 0;
    uint16_t d = 0, t = 0;
    uint32_t info[40];
    uint8_t *b = (uint8_t *)info;
    uint64_t s1, s2;
    char text[16];

    /* 2026-12-24 18:30:10 */
    if (!DosDateTimeToFileTime(0x5D98u, 0x93C5u, &ft) || !FileTimeToDosDateTime(&ft, &d, &t) || d != 0x5D98u ||
        t != 0x93C5u || ft != 134426106100000000ll || DosDateTimeToFileTime(0, 0, &ft)) {
        return "NT_HELLO_FAIL k32_dos_time\n";
    }
    s1 = GetModuleHandleA("kernel32.dll");
    s2 = GetModuleHandleA("ntdll.dll");
    if (!s1 || !s2 || NtAreMappedFilesTheSame((void *)(uintptr_t)s1, (void *)(uintptr_t)(s1 + 0x1000u)) != 0u ||
        NtAreMappedFilesTheSame((void *)(uintptr_t)s1, (void *)(uintptr_t)s2) != 0xC00000D4u) {
        return "NT_HELLO_FAIL k32_same_file\n";
    }
    /* WO-077: asked under a handler, so a bad one is an answer and not a fault. */
    {
        uint8_t *low = (uint8_t *)(uintptr_t)vibeos_nt_rd64(vibeos_nt_teb() + VIBEOS_TEB_PEB);

        if (IsBadReadPtr(0, 0) || !IsBadReadPtr(0, 1u) || !IsBadReadPtr((void *)(uintptr_t)0xDEADBEEFu, 4u) ||
            IsBadReadPtr(text, sizeof(text)) || IsBadWritePtr(text, sizeof(text)) || IsBadReadPtr(low, 8u) ||
            IsBadReadPtr((void *)(uintptr_t)kernel32_check, 16u) ||
            !IsBadWritePtr((void *)(uintptr_t)kernel32_check, 16u)) {
            return "NT_HELLO_FAIL k32_bad_ptr\n";
        }
        s1 = 7u;
        if (ReadProcessMemory(VIBEOS_NT_CURRENT_PROCESS, text, (void *)(uintptr_t)0xDEADBEEFu, 4u, &s1) || s1 != 0u) {
            return "NT_HELLO_FAIL k32_read_process\n";
        }
    }
    info[0] = 156u;
    info[39] = 0xEEEEEEEEu;   /* the four bytes after the structure */
    if (!GetVersionExA(info) || info[1] != 10u || b[154] != 1u || info[39] != 0xEEEEEEEEu) {
        return "NT_HELLO_FAIL k32_version\n";
    }
    info[1] = 6u;
    info[2] = 3u;
    if (VerSetConditionMask(0, 2u, 3u) != 0x18u ||
        !VerifyVersionInfoA(info, 3u, VerSetConditionMask(VerSetConditionMask(0, 2u, 3u), 1u, 3u))) {
        return "NT_HELLO_FAIL k32_verify_version\n";
    }
    info[1] = 11u;
    if (VerifyVersionInfoA(info, 2u, VerSetConditionMask(0, 2u, 3u))) {
        return "NT_HELLO_FAIL k32_verify_version\n";
    }
    if (GetDriveTypeA("C:\\") != 3u || GetDriveTypeA("Q:\\") != 1u ||
        GetLocaleInfoA(0x409u, 0x1002u, text, 16) != 14 || text[0] != 'U') {
        return "NT_HELLO_FAIL k32_drive_locale\n";
    }
    s1 = CreateSemaphoreA(0, 0, 1, "VibeHelloSem");
    s2 = OpenSemaphoreA(0x001F0003u, 0, "VibeHelloSem");
    if (!s1 || !s2 || NtClose(s2) != 0 || NtClose(s1) != 0 || OpenSemaphoreA(0x001F0003u, 0, "VibeHelloSem")) {
        return "NT_HELLO_FAIL k32_semaphore\n";
    }
    return heap_volume_check();
}

/* W8 steps 5 and 6: user32 and gdi32 without a display - wsprintf with the
 * flags Wine's test exercises, a pen selected into the screen's DC that
 * GetDC hands over and GetObject describing it back, and a window that
 * cannot be made saying so rather than ending the process. */
__declspec(dllimport) int32_t wsprintfA(char *, const char *, ...);
__declspec(dllimport) uint64_t GetDC(uint64_t);
__declspec(dllimport) uint64_t CreateCompatibleDC(uint64_t);
__declspec(dllimport) uint64_t CreateSolidBrush(uint32_t);
__declspec(dllimport) uint64_t CreateDIBSection(uint64_t, const void *, uint32_t, void **, uint64_t, uint32_t);
__declspec(dllimport) int32_t Rectangle(uint64_t, int32_t, int32_t, int32_t, int32_t);
__declspec(dllimport) int32_t TextOutA(uint64_t, int32_t, int32_t, const char *, int32_t);
__declspec(dllimport) uint32_t SetTextColor(uint64_t, uint32_t);
__declspec(dllimport) int32_t SetBkMode(uint64_t, int32_t);
__declspec(dllimport) int32_t DeleteDC(uint64_t);
__declspec(dllimport) int32_t ReleaseDC(uint64_t, uint64_t);
__declspec(dllimport) uint64_t CreateWindowExA(uint32_t, const char *, const char *, uint32_t, int32_t,
                                               int32_t, int32_t, int32_t, uint64_t, uint64_t, uint64_t,
                                               void *);
__declspec(dllimport) uint64_t CreatePen(int32_t, int32_t, uint32_t);
__declspec(dllimport) uint64_t SelectObject(uint64_t, uint64_t);
__declspec(dllimport) int32_t GetObjectW(uint64_t, int32_t, void *);
__declspec(dllimport) int32_t DeleteObject(uint64_t);

static int text_equal(const char *a, const char *b) {
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

/* W9 step 1: a window of its own class, whose timer answers through a message sent to
 * it from another thread, and which ends the loop by being closed. The host tests have
 * the rules (tests/win/window_tests.c); here it is the DLL's lock, events and threads. */
typedef struct {
    uint32_t style;
    int64_t (*proc)(uint64_t, uint32_t, uint64_t, int64_t);
    int32_t cls_extra, wnd_extra;
    uint64_t instance, icon, cursor, brush;
    const char *menu, *name;
} hello_class_t;
__declspec(dllimport) uint16_t RegisterClassA(const hello_class_t *);
__declspec(dllimport) int64_t DefWindowProcA(uint64_t, uint32_t, uint64_t, int64_t);
__declspec(dllimport) int64_t SendMessageA(uint64_t, uint32_t, uint64_t, int64_t);
__declspec(dllimport) int32_t PostMessageA(uint64_t, uint32_t, uint64_t, int64_t);
__declspec(dllimport) int32_t GetMessageA(void *, uint64_t, uint32_t, uint32_t);
__declspec(dllimport) int64_t DispatchMessageA(const void *);
__declspec(dllimport) void PostQuitMessage(int32_t);
__declspec(dllimport) uint64_t SetTimer(uint64_t, uint64_t, uint32_t, void *);
__declspec(dllimport) int32_t IsWindow(uint64_t);

static volatile int32_t g_win_ticks, g_win_sum, g_win_answer;

static int64_t hello_window(uint64_t w, uint32_t m, uint64_t wp, int64_t lp) {
    if (m == 0x113u) {           /* WM_TIMER */
        g_win_ticks++;
        return 0;
    }
    if (m == 0x400u) {           /* WM_USER, from the other thread */
        g_win_sum += (int32_t)wp;
        return (int64_t)wp + lp;
    }
    if (m == 2u) {               /* WM_DESTROY */
        PostQuitMessage(41);
    }
    return DefWindowProcA(w, m, wp, lp);
}

static uint32_t hello_sender(void *w) {
    for (int32_t i = 1; i <= 50; i++) {
        g_win_answer += SendMessageA((uint64_t)(uintptr_t)w, 0x400u, (uint64_t)i, 1000) == 1000 + i;
    }
    (void)PostMessageA((uint64_t)(uintptr_t)w, 0x10u /* WM_CLOSE */, 0, 0);
    return 0;
}

static const char *window_check(void) {
    hello_class_t c = {0};
    uint64_t w, m[6], t;
    int32_t r;

    c.proc = hello_window;
    c.name = "HelloWindow";
    if (!RegisterClassA(&c)) {
        return "NT_HELLO_FAIL user32_class\n";
    }
    w = CreateWindowExA(0, "HelloWindow", "x", 0, 0, 0, 200, 100, 0, 0, 0, 0);
    if (!w || SetTimer(w, 1, 20, 0) != 1u) {
        return "NT_HELLO_FAIL user32_window\n";
    }
    while (g_win_ticks < 2 && (r = GetMessageA(m, 0, 0, 0)) > 0) {
        (void)DispatchMessageA(m);
    }
    t = (uint64_t)(uintptr_t)CreateThread(0, 0, hello_sender, (void *)(uintptr_t)w, 0, 0);
    while (t && (r = GetMessageA(m, 0, 0, 0)) > 0) {
        (void)DispatchMessageA(m);
    }
    if (!t || r != 0 || m[2] != 41u || g_win_sum != 1275 || g_win_answer != 50 || IsWindow(w)) {
        return "NT_HELLO_FAIL user32_messages\n";
    }
    return 0;
}

/* A picture in a program's own memory: what gdi32 draws is where the program looks for it. */
static const char *drawing_check(void) {
    struct {
        uint32_t size;
        int32_t width, height;
        uint16_t planes, bpp;
        uint32_t rest[6];
    } info = {40, 64, -32, 1, 32, {0}};
    uint32_t *bits = 0, ink = 0;
    uint64_t dc = CreateCompatibleDC(0), brush = CreateSolidBrush(0x0000FFu), picture, old, was;

    picture = CreateDIBSection(dc, &info, 0, (void **)&bits, 0, 0);
    if (!dc || !brush || !picture || !bits) {
        return "NT_HELLO_FAIL gdi32_dib\n";
    }
    old = SelectObject(dc, picture);
    was = SelectObject(dc, brush);
    if (!Rectangle(dc, 2, 2, 62, 12) || bits[64 * 2 + 2] != 0u || bits[64 * 3 + 3] != 0xFF0000u || bits[64 * 12 + 3] != 0u) {
        return "NT_HELLO_FAIL gdi32_rectangle\n";
    }
    SetTextColor(dc, 0x00FF00u);
    SetBkMode(dc, 1);
    if (!TextOutA(dc, 0, 14, "Giano OS", 8)) {
        return "NT_HELLO_FAIL gdi32_text\n";
    }
    for (int i = 64 * 14; i < 64 * 30; i++) {
        ink += bits[i] == 0x00FF00u;
    }
    SelectObject(dc, was);
    SelectObject(dc, old);
    return ink > 100u && ink < 700u && DeleteObject(picture) && DeleteObject(brush) && DeleteDC(dc) ? 0 : "NT_HELLO_FAIL gdi32_ink\n";
}

static const char *user32_gdi32_check(void) {
    const char *why = window_check();
    char buf[32];
    uint64_t dc, pen, old;
    struct {
        uint32_t style;
        int32_t width_x, width_y;
        uint32_t color;
    } lp = {0};

    if (wsprintfA(buf, "%-3d|%05x|%I64X|%s", 7, 0x2au, 0x123456789ABull, "ok") != 24 ||
        !text_equal(buf, "7  |0002a|123456789AB|ok")) {
        return "NT_HELLO_FAIL user32_wsprintf\n";
    }
    if (why) {
        return why;
    }
    if (CreateWindowExA(0, "NoSuchClass", "x", 0, 0, 0, 1, 1, 0, 0, 0, 0) != 0) {
        return "NT_HELLO_FAIL user32_no_class\n";
    }
    dc = GetDC(0);
    pen = CreatePen(0 /* PS_SOLID */, 3, 0x00123456u);
    if (!dc || !pen) {
        return "NT_HELLO_FAIL gdi32_create\n";
    }
    old = SelectObject(dc, pen);
    if (!old || SelectObject(dc, old) != pen) {
        return "NT_HELLO_FAIL gdi32_select\n";
    }
    if (GetObjectW(pen, (int32_t)sizeof(lp), &lp) != (int32_t)sizeof(lp)) {
        return "NT_HELLO_FAIL gdi32_getobject\n";
    }
    if (GetObjectW(pen, (int32_t)sizeof(lp), (void *)0xDEADBEEFull) != 0 || GetLastError() != 998u) {
        return "NT_HELLO_FAIL gdi32_noaccess\n";
    }
    if (lp.width_x != 3 || lp.color != 0x00123456u) {
        return "NT_HELLO_FAIL gdi32_pen\n";
    }
    if (!DeleteObject(pen) || GetObjectW(pen, (int32_t)sizeof(lp), &lp) != 0 || ReleaseDC(0, dc) != 1) {
        return "NT_HELLO_FAIL gdi32_delete\n";
    }
    return drawing_check();
}

/* A child that sleeps until something ends it - a thread its parent makes in
 * it, if W7 step 2 works - and otherwise ends with 42 after twenty seconds. */
static const char *remote_thread_check(void) {
    static const uint16_t image[] = { '\\', '?', '?', '\\', 'C', ':', '\\', 'w', 'i', 'n', '\\', 'h', 'e', 'l',
                                      'l', 'o', '.', 'e', 'x', 'e', 0 };
    static const uint16_t cmd[] = { 'h', 'e', 'l', 'l', 'o', ' ', 's', 'l', 'e', 'e', 'p', 0 };
    vibeos_ustring_t img, line;
    vibeos_nt_process_basic_t pbi;
    void *params = 0;
    uint64_t ph = 0, th = 0, rth = 0;
    /* The child past its loader. A fixed 200 ms were not always enough (WO-117). */
    uint64_t up = CreateEventA(0, 1, 0, "hello-sleeps");

    RtlInitUnicodeString(&img, image);
    RtlInitUnicodeString(&line, cmd);
    if (RtlCreateProcessParametersEx(&params, &img, 0, 0, &line, 0, 0, 0, 0, 0, 1) != VIBEOS_STATUS_SUCCESS ||
        NtCreateUserProcess(&ph, &th, 0x001FFFFFu, 0x001FFFFFu, 0, 0, 0, 0, params, 0, 0) !=
            VIBEOS_STATUS_SUCCESS) {
        return "NT_HELLO_FAIL remote_thread_child\n";
    }
    if (WaitForSingleObject(up, 15000u) != 0u || !CloseHandle(up)) {
        return "NT_HELLO_FAIL remote_thread_child_up\n";
    }
    if (NtCreateThreadEx(&rth, 0x001FFFFFu, 0, ph, (void *)remote_routine, (void *)(uintptr_t)77u, 0, 0, 0,
                         0, 0) != VIBEOS_STATUS_SUCCESS) {
        return "NT_HELLO_FAIL remote_thread_create\n";
    }
    if (NtWaitForSingleObject(ph, 0, 0) != VIBEOS_STATUS_SUCCESS ||
        NtQueryInformationProcess(ph, VIBEOS_NT_PROCESS_BASIC_INFORMATION, &pbi, sizeof(pbi), 0) !=
            VIBEOS_STATUS_SUCCESS ||
        pbi.exit_status != 77u) {
        return "NT_HELLO_FAIL remote_thread_ran\n";
    }
    (void)NtClose(rth);
    (void)NtClose(th);
    (void)NtClose(ph);
    return 0;
}

static const char *process_check(void) {
    static const uint16_t image[] = { '\\', '?', '?', '\\', 'C', ':', '\\', 'w', 'i', 'n', '\\', 'h', 'e', 'l',
                                      'l', 'o', '.', 'e', 'x', 'e', 0 };
    static const uint16_t cmd[] = { 'h', 'e', 'l', 'l', 'o', ' ', 'c', 'h', 'i', 'l', 'd', 0 };
    vibeos_ustring_t img, line;
    vibeos_nt_process_basic_t pbi;
    void *params = 0;
    uint64_t ph = 0, th = 0;

    RtlInitUnicodeString(&img, image);
    RtlInitUnicodeString(&line, cmd);
    if (RtlCreateProcessParametersEx(&params, &img, 0, 0, &line, 0, 0, 0, 0, 0, 1) != VIBEOS_STATUS_SUCCESS) {
        return "NT_HELLO_FAIL process_params\n";
    }
    if (NtCreateUserProcess(&ph, &th, 0x001FFFFFu, 0x001FFFFFu, 0, 0, 0, 0, params, 0, 0) !=
        VIBEOS_STATUS_SUCCESS) {
        return "NT_HELLO_FAIL process_create\n";
    }
    if (NtWaitForSingleObject(ph, 0, 0) != VIBEOS_STATUS_SUCCESS ||
        NtWaitForSingleObject(th, 0, 0) != VIBEOS_STATUS_SUCCESS) {
        return "NT_HELLO_FAIL process_wait\n";
    }
    if (NtQueryInformationProcess(ph, VIBEOS_NT_PROCESS_BASIC_INFORMATION, &pbi, sizeof(pbi), 0) !=
            VIBEOS_STATUS_SUCCESS ||
        pbi.exit_status != 42u || pbi.unique_process_id == 0u) {
        return "NT_HELLO_FAIL process_exit_code\n";
    }
    (void)NtClose(th);
    (void)NtClose(ph);
    /* Suspended, it has not ended a second later - long enough, under TCG, for
     * a child that was not stopped to have run and exited; resumed, it ends
     * with 42 and what was written into its image meanwhile. */
    {
        int64_t wait1s = -10000000;
        uint32_t prev = 0;
        uint64_t cid[2] = { 0, 0 }, got = 0;
        vibeos_nt_ps_create_info_t info = { sizeof(info), 0, 0, { 0 } };
        struct {
            uint64_t bytes;
            vibeos_nt_ps_attribute_t a[1];
        } list = { sizeof(list), { { 0x10000u | VIBEOS_PS_ATTR_CLIENT_ID, sizeof(cid), 0, 0 } } };

        list.a[0].value = (uint64_t)(uintptr_t)cid;
        list.a[0].return_length = (uint64_t)(uintptr_t)&got;
        if (NtCreateUserProcess(&ph, &th, 0x001FFFFFu, 0x001FFFFFu, 0, 0, 0, 1u /* suspended */, params,
                                &info, &list) != VIBEOS_STATUS_SUCCESS) {
            return "NT_HELLO_FAIL process_suspended_create\n";
        }
        if (cid[0] == 0u || cid[0] != GetProcessId(ph) || cid[1] != GetThreadId(th) || got != sizeof(cid) ||
            info.state != VIBEOS_PS_CREATE_SUCCESS) {
            return "NT_HELLO_FAIL process_create_answers\n";
        }
        if (NtWaitForSingleObject(ph, 0, &wait1s) != VIBEOS_STATUS_TIMEOUT) {
            return "NT_HELLO_FAIL process_ran_suspended\n";
        }
        /* A handle given to the child, numbered in the child's table. */
        {
            uint64_t given = 0;

            if (NtDuplicateObject(VIBEOS_NT_CURRENT_PROCESS, th, ph, &given, 0, 0,
                                  2u /* DUPLICATE_SAME_ACCESS */) != VIBEOS_STATUS_SUCCESS ||
                given == 0u) {
                return "NT_HELLO_FAIL process_duplicate_into\n";
            }
        }
        /* W7 step 1: memory allocated in the child, written across a page
         * boundary and read back - through the child's page tables, which
         * the kernel walks from outside it. */
        {
            static uint8_t out[0x1000], back[0x1000];
            uint64_t base = 0, size = 0x2000, moved = 0;
            uint32_t i;

            for (i = 0; i < sizeof(out); i++) {
                out[i] = (uint8_t)(i * 13u + 5u);
            }
            if (NtAllocateVirtualMemory(ph, &base, 0, &size, VIBEOS_NT_MEM_RESERVE | VIBEOS_NT_MEM_COMMIT,
                                        VIBEOS_NT_PAGE_READWRITE) != VIBEOS_STATUS_SUCCESS) {
                return "NT_HELLO_FAIL remote_memory_alloc\n";
            }
            if (NtWriteVirtualMemory(ph, base + 0xF80u, out, sizeof(out), &moved) != VIBEOS_STATUS_SUCCESS ||
                moved != sizeof(out)) {
                return "NT_HELLO_FAIL remote_memory_write\n";
            }
            if (NtReadVirtualMemory(ph, base + 0xF80u, back, sizeof(back), &moved) != VIBEOS_STATUS_SUCCESS ||
                moved != sizeof(back)) {
                return "NT_HELLO_FAIL remote_memory_read\n";
            }
            for (i = 0; i < sizeof(out); i++) {
                if (back[i] != out[i]) {
                    return "NT_HELLO_FAIL remote_memory_bytes\n";
                }
            }
            if (NtReadVirtualMemory(ph, base + 0x1F80u, back, 0x100u, &moved) != VIBEOS_STATUS_PARTIAL_COPY ||
                moved != 0x80u) {
                return "NT_HELLO_FAIL remote_memory_partial\n";
            }
            /* WO-018: an image's page nobody has touched is filled for the
             * reader. The middle one of three this program only names. */
            if (NtReadVirtualMemory(VIBEOS_NT_CURRENT_PROCESS, (uint64_t)(uintptr_t)&g_untouched[0x1800], back, 0x40u,
                                    &moved) != VIBEOS_STATUS_SUCCESS || moved != 0x40u || back[0] != 0x5Au ||
                back[0x3F] != 0x5Au) {
                return "NT_HELLO_FAIL remote_memory_image\n";
            }
        }
        {
            const uint32_t seven = 7u;
            uint64_t moved = 0;

            if (NtWriteVirtualMemory(ph, (uint64_t)(uintptr_t)&g_from_creator, &seven, sizeof(seven), &moved) !=
                VIBEOS_STATUS_SUCCESS) {
                return "NT_HELLO_FAIL process_suspended_image\n";
            }
        }
        if (NtResumeThread(th, &prev) != VIBEOS_STATUS_SUCCESS || prev != 1u ||
            NtWaitForSingleObject(ph, 0, 0) != VIBEOS_STATUS_SUCCESS ||
            NtQueryInformationProcess(ph, VIBEOS_NT_PROCESS_BASIC_INFORMATION, &pbi, sizeof(pbi), 0) !=
                VIBEOS_STATUS_SUCCESS ||
            pbi.exit_status != 49u) {
            return "NT_HELLO_FAIL process_resume\n";
        }
        (void)NtClose(th);
        (void)NtClose(ph);
    }
    /* An image that is not there is the parent's refusal, not the child's end. */
    {
        static const uint16_t none[] = { '\\', '?', '?', '\\', 'C', ':', '\\', 'n', 'o', 'n', 'e', '.', 'e',
                                         'x', 'e', 0 };
        void *p2 = 0;

        RtlInitUnicodeString(&img, none);
        if (RtlCreateProcessParametersEx(&p2, &img, 0, 0, &line, 0, 0, 0, 0, 0, 1) != VIBEOS_STATUS_SUCCESS ||
            NtCreateUserProcess(&ph, &th, 0x001FFFFFu, 0x001FFFFFu, 0, 0, 0, 0, p2, 0, 0) !=
                VIBEOS_STATUS_OBJECT_NAME_NOT_FOUND) {
            return "NT_HELLO_FAIL process_missing_image\n";
        }
        RtlDestroyProcessParameters(p2);
    }
    RtlDestroyProcessParameters(params);
    return 0;
}

int nt_hello_start(void) {
    uint64_t teb = vibeos_nt_teb();
    uint64_t peb;
    vibeos_nt_process_basic_t pbi;
    vibeos_nt_system_basic_t sbi;
    vibeos_nt_iosb_t iosb;
    int64_t now = 0, count = 0, freq = 0, again = 0;
    uint32_t got = 0;
    static const char ok[] = "NT_HELLO_OK: a PE program on our ntdll, TEB, PEB and the W1 services\n";

    if (teb == 0u || vibeos_nt_rd64(teb + VIBEOS_TEB_SELF) != teb) {
        return fail("NT_HELLO_FAIL teb\n");
    }
    if (g_target_ptr != &g_target) {
        return fail("NT_HELLO_FAIL relocation\n");
    }
    peb = vibeos_nt_rd64(teb + VIBEOS_TEB_PEB);
    if (peb == 0u || vibeos_nt_rd64(peb + VIBEOS_PEB_PROCESS_PARAMS) == 0u) {
        return fail("NT_HELLO_FAIL peb\n");
    }
    if (is_child(peb)) {
        (void)NtTerminateProcess(VIBEOS_NT_CURRENT_PROCESS, 42u + g_from_creator);
    }
    if (is_child_as(peb, " told!")) {
        (void)NtTerminateProcess(VIBEOS_NT_CURRENT_PROCESS, told_child());
    }
    if (is_child_as(peb, " jobs!")) {
        (void)NtTerminateProcess(VIBEOS_NT_CURRENT_PROCESS, jobs_child());
    }
    if (is_child_as(peb, " sleep")) {
        int64_t long_wait = -200000000;   /* twenty seconds */
        uint64_t up = CreateEventA(0, 1, 0, "hello-sleeps");

        (void)NtSetEvent(up, 0);

        (void)NtDelayExecution(0, &long_wait);
        (void)NtTerminateProcess(VIBEOS_NT_CURRENT_PROCESS, 42u);
    }
    if (NtQueryInformationProcess(VIBEOS_NT_CURRENT_PROCESS, VIBEOS_NT_PROCESS_BASIC_INFORMATION,
                                  &pbi, sizeof(pbi), &got) != VIBEOS_STATUS_SUCCESS ||
        got != sizeof(pbi) || pbi.peb != peb || pbi.unique_process_id == 0u) {
        return fail("NT_HELLO_FAIL process_basic\n");
    }
    if (NtQueryInformationProcess(VIBEOS_NT_CURRENT_PROCESS, VIBEOS_NT_PROCESS_BASIC_INFORMATION,
                                  &pbi, 8u, &got) != VIBEOS_STATUS_INFO_LENGTH_MISMATCH) {
        return fail("NT_HELLO_FAIL process_basic_short\n");
    }
    if (NtQuerySystemTime(&now) != VIBEOS_STATUS_SUCCESS ||
        (uint64_t)now < VIBEOS_NT_EPOCH_DELTA) {
        return fail("NT_HELLO_FAIL system_time\n");
    }
    if (NtQueryPerformanceCounter(&count, &freq) != VIBEOS_STATUS_SUCCESS ||
        (uint64_t)freq != VIBEOS_NT_PERF_FREQUENCY ||
        NtQueryPerformanceCounter(&again, 0) != VIBEOS_STATUS_SUCCESS || again < count) {
        return fail("NT_HELLO_FAIL performance_counter\n");
    }
    if (NtQuerySystemInformation(VIBEOS_NT_SYSTEM_BASIC_INFORMATION, &sbi, sizeof(sbi), &got) !=
            VIBEOS_STATUS_SUCCESS ||
        sbi.page_size != 4096u || sbi.processors == 0u || got != sizeof(sbi)) {
        return fail("NT_HELLO_FAIL system_basic\n");
    }
    if (NtFlushProcessWriteBuffers() != VIBEOS_STATUS_NOT_IMPLEMENTED) {
        return fail("NT_HELLO_FAIL not_implemented\n");
    }
    {
        const char *why = vm_check();
        if (!why) {
            why = sec_check();
        }
        if (!why) {
            why = image_check();
        }
        if (!why) {
            why = thread_check();
        }
        if (!why) {
            why = console_check();
        }
        if (!why) {
            why = exception_check();
        }
        if (!why) {
            why = tls_check();
        }
        if (!why) {
            why = process_check();
        }
        if (!why) {
            why = remote_thread_check();
        }
        if (!why) {
            why = registry_check();
        }
        if (!why) {
            why = advapi32_check();
        }
        if (!why) {
            why = kernel32_check();
        }
        if (!why) {
            why = user32_gdi32_check();
        }
        if (why) {
            return fail(why);
        }
    }
    /* The line the gate reads, and the count NtWriteFile reports for it. */
    {
        uint64_t params = vibeos_nt_rd64(peb + VIBEOS_PEB_PROCESS_PARAMS);
        uint64_t out = vibeos_nt_rd64(params + VIBEOS_RUPP_STD_OUTPUT);

        if (NtWriteFile(out, 0, 0, 0, &iosb, ok, sizeof(ok) - 1u, 0, 0) != VIBEOS_STATUS_SUCCESS ||
            iosb.information != sizeof(ok) - 1u) {
            return fail("NT_HELLO_FAIL write_file\n");
        }
    }
    /* A second DLL, loaded from the disk, linked and initialised: its printf
     * formats and writes through the same NtWriteFile. */
    printf("NT_DLL_OK: msvcrt printf %d %s\n", 42, "loaded");
    /* The process heap grows (W3 step 3): three megabytes from malloc, past
     * anything the old arenas held, and malloc's memory is the process
     * heap's - HeapFree takes it. The small block comes first: the heap's
     * first segment is sized to its first request, so three megabytes asked
     * for first would never need a second one - the sabotage of growth went
     * NOT RED that way. */
    {
        void *small = malloc(100);
        volatile uint8_t *big = malloc((size_t)3 << 20);
        void *ph = (void *)(uintptr_t)vibeos_nt_rd64(peb + VIBEOS_PEB_PROCESS_HEAP);

        if (!big || !small) {
            return fail("NT_HELLO_FAIL heap_grow\n");
        }
        big[0] = 1;
        big[((size_t)3 << 20) - 1u] = 2;
        if (big[0] != 1 || big[((size_t)3 << 20) - 1u] != 2 || !RtlFreeHeap(ph, 0, small)) {
            return fail("NT_HELLO_FAIL heap_shared\n");
        }
        free((void *)big);
        printf("NT_HEAP_OK: the process heap grew to hold %d MiB, and malloc is HeapAlloc\n", 3);
    }
    return 0;
}
