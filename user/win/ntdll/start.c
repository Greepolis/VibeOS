/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Where every NT process starts, and its loader: our ntdll's entry point
 * (docs/abi/windows.md W1, W2).
 *
 * The kernel maps the program and this DLL, builds the TEB and the PEB, points
 * %gs at the TEB and starts the first thread here with the PEB in rcx. What the
 * kernel does not do is link: on Windows that is ntdll's loader's work, and so it
 * is here.
 *
 * Linking, since W2: every DLL the program imports is brought in the way
 * Windows' loader does it - NtOpenFile of \??\C:\win\<name>, NtCreateSection
 * with SEC_IMAGE, NtMapViewOfSection, which places and relocates it - and its
 * own imports after it, depth first. A DLL is in the module list before its
 * imports are resolved, so two DLLs that import each other end. Its DllMain runs
 * once its imports are bound; the program's entry runs last, and what it returns
 * is the process's exit status, as Windows' own start routine makes it.
 *
 * A function a DLL does not export is not a failure to load. It is bound to a
 * stub that knows which import it stands for (stubs.S), and calling it prints
 * "unimplemented: kernel32.CreateFileA" and ends the process with
 * STATUS_ENTRYPOINT_NOT_FOUND. Wine's test programs import some three hundred
 * functions and call a few of them each: this way they run until the first one
 * that is missing, and say which - the next function to write, as LTP said the
 * next system call. A DLL that is not on the disk at all ends the process with
 * STATUS_DLL_NOT_FOUND, named the same way.
 *
 * Built -nostdlib and freestanding: nothing here may need a C runtime, because
 * this is what starts one. */

#define VIBEOS_BUILDING_NTDLL 1
#include "vibeos_ntdll.h"

/* Supplied by the linker: the address this image was mapped at. */
extern const uint8_t __ImageBase[];
/* rtl/heap.c: the process heap's handle, the arena. */
void *vibeos_rtl_process_heap(void);
void vibeos_rtl_process_heap_named(void *handle);
void *vibeos_rtl_pages(size_t bytes);
void *vibeos_rtl_fls_table(void);   /* rtl/fls.c */
void *vibeos_rtl_alloc(size_t size);
void vibeos_rtl_free(void *p);

static uint16_t rd16(uint64_t a) { return *(const volatile uint16_t *)(uintptr_t)a; }
static uint32_t rd32(uint64_t a) { return *(const volatile uint32_t *)(uintptr_t)a; }

/* ---- saying what went wrong --------------------------------------------------------- */

static uint32_t slen(const char *s) {
    uint32_t n = 0;
    while (s[n]) {
        n++;
    }
    return n;
}

static void say(const char *s) {
    uint64_t peb = vibeos_nt_rd64(vibeos_nt_teb() + VIBEOS_TEB_PEB);
    uint64_t params = vibeos_nt_rd64(peb + VIBEOS_PEB_PROCESS_PARAMS);
    vibeos_nt_iosb_t iosb;

    (void)NtWriteFile(vibeos_nt_rd64(params + VIBEOS_RUPP_STD_ERROR), 0, 0, 0, &iosb, s, slen(s),
                      0, 0);
}

/* "unimplemented: <dll>.<what>", then the end of the process. One write: a
 * line written in pieces is pieces in the console's log too, each with its own
 * prefix, and the line is the thing read. */
static __attribute__((noreturn)) void give_up(const char *dll, const char *what,
                                              NTSTATUS_T status) {
    char line[256];
    const char *parts[5];
    uint32_t n = 0, i, k;

    parts[0] = "unimplemented: ";
    parts[1] = dll;
    parts[2] = ".";
    parts[3] = what;
    parts[4] = "\n";
    for (i = 0; i < 5u; i++) {
        for (k = 0; parts[i][k] && n < sizeof(line) - 2u; k++) {
            line[n++] = parts[i][k];
        }
    }
    if (line[n - 1u] != '\n') {
        line[n++] = '\n';   /* cut short: still a line */
    }
    line[n] = 0;
    say(line);
    (void)NtTerminateProcess(VIBEOS_NT_CURRENT_PROCESS, status);
    for (;;) {
    }
}

/* ---- images ---------------------------------------------------------------------------- */

/* An image's data directory: its RVA, or 0 if it has none. */
static uint32_t pe_dir(uint64_t base, uint32_t which, uint32_t *size) {
    uint64_t nt = base + rd32(base + 0x3Cu);
    uint64_t opt = nt + 4u + 20u;
    uint32_t count = rd32(opt + 108u);

    if (which >= count) {
        return 0;
    }
    if (size) {
        *size = rd32(opt + 112u + which * 8u + 4u);
    }
    return rd32(opt + 112u + which * 8u);
}

static uint32_t pe_entry_rva(uint64_t base) {
    return rd32(base + rd32(base + 0x3Cu) + 4u + 20u + 16u);
}

static char lower(char c) {
    return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
}

/* DLL names compare without case, as Windows compares them. */
static int dll_eq(const char *a, const char *b) {
    for (;; a++, b++) {
        if (lower(*a) != lower(*b)) {
            return 0;
        }
        if (!*a) {
            return 1;
        }
    }
}

/* The address `base` exports under `name`, or 0. Exports are sorted by name, so
 * this searches by halves - kernel32's tests import six hundred names. An
 * address inside the export directory is a forwarder, a string; pe_export
 * below follows it. */
static uint64_t pe_export_raw(uint64_t base, const char *name) {
    uint32_t size = 0;
    uint32_t rva = pe_dir(base, 0u /* export */, &size);
    uint64_t dir, names, ords, funcs;
    uint32_t lo, hi;

    if (rva == 0u) {
        return 0;
    }
    dir = base + rva;
    funcs = base + rd32(dir + 28u);     /* AddressOfFunctions    */
    names = base + rd32(dir + 32u);     /* AddressOfNames        */
    ords = base + rd32(dir + 36u);      /* AddressOfNameOrdinals */
    lo = 0;
    hi = rd32(dir + 24u);               /* NumberOfNames         */
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2u;
        const char *have = (const char *)(uintptr_t)(base + rd32(names + mid * 4u));
        const char *a = have, *b = name;

        while (*a && *a == *b) {
            a++;
            b++;
        }
        if (*a == *b) {
            return base + rd32(funcs + rd16(ords + mid * 2u) * 4u);
        }
        if ((uint8_t)*a < (uint8_t)*b) {
            lo = mid + 1u;
        } else {
            hi = mid;
        }
    }
    return 0;
}

static uint64_t load_dll(const char *name, int optional, int bare);

/* pe_export_raw, following forwarders: "NTDLL.RtlCaptureContext" is the
 * function of that name in ntdll.dll, loaded if it is not yet. Windows'
 * kernel32 forwards the unwinding calls to ntdll this way, and a wrapper
 * cannot stand in for one - RtlCaptureContext called from a wrapper captures
 * the wrapper (docs/shell/s7.md step 3). A forwarder by ordinal ("DLL.#5"),
 * a chain longer than four, or a DLL that is not there is not exported. */
static uint64_t pe_export_depth(uint64_t base, const char *name, uint32_t depth) {
    uint32_t size = 0, rva = pe_dir(base, 0u, &size);
    uint64_t at = pe_export_raw(base, name);
    char dll[64], fn[128];
    const char *f;
    uint32_t i, dot = 0;

    if (!at || at < base + rva || at >= base + rva + size) {
        return at;
    }
    f = (const char *)(uintptr_t)at;
    for (i = 0; f[i]; i++) {
        dot = f[i] == '.' ? i : dot;
    }
    if (depth >= 4u || dot == 0u || dot + 5u > sizeof(dll) || f[dot + 1u] == '#' ||
        i - dot > sizeof(fn)) {
        return 0;
    }
    for (i = 0; i < dot; i++) {
        dll[i] = f[i];
    }
    dll[i++] = '.';
    dll[i++] = 'd';
    dll[i++] = 'l';
    dll[i++] = 'l';
    dll[i] = 0;
    for (i = 0; f[dot + 1u + i]; i++) {
        fn[i] = f[dot + 1u + i];
    }
    fn[i] = 0;
    base = load_dll(dll, 1, 0);
    return base ? pe_export_depth(base, fn, depth + 1u) : 0;
}

static uint64_t pe_export(uint64_t base, const char *name) {
    return pe_export_depth(base, name, 0u);
}

/* ---- the stubs a missing function is bound to ---------------------------------------- */

#define STUBS 2048u
extern const uint8_t vibeos_nt_stub_table[];   /* stubs.S: 16 bytes each */
static const char *g_stub_dll[STUBS];
static const char *g_stub_name[STUBS];
static uint32_t g_stubs;

/* Called by stub `k` (stubs.S) with its index: never returns. */
void vibeos_nt_unimplemented(uint32_t k) {
    if (k < g_stubs) {
        give_up(g_stub_dll[k], g_stub_name[k], VIBEOS_STATUS_ENTRYPOINT_NOT_FOUND);
    }
    give_up("?", "?", VIBEOS_STATUS_ENTRYPOINT_NOT_FOUND);
}

/* A stub standing for dll.name. The strings are the importing image's own,
 * which stays mapped as long as the process does. */
static uint64_t stub_for(const char *dll, const char *name) {
    if (g_stubs >= STUBS) {
        give_up(dll, "(more missing functions than stubs)", VIBEOS_STATUS_NO_MEMORY);
    }
    g_stub_dll[g_stubs] = dll;
    g_stub_name[g_stubs] = name;
    return (uint64_t)(uintptr_t)(vibeos_nt_stub_table + 16u * g_stubs++);
}

/* ---- modules --------------------------------------------------------------------------- */

#define MODULES 32u
typedef struct {
    char name[64];       /* as the importer spelled it, without a path */
    uint64_t base;       /* 0: a DLL that refused to start, whose place is not used again */
    uint16_t *path;      /* C:\\dir\\name.dll, or null for system32's */
    int started;         /* its imports bound and its DllMain called, or neither yet */
    int quiet;           /* it asked, in its DllMain, not to hear of threads */
} module_t;

static module_t g_mod[MODULES];
static uint32_t g_mods;

/* What PEB.Ldr points at: the modules as Windows lists them, for whoever walks
 * the lists - a program's own code, a debugger, kernel32's toolhelp snapshot of
 * another process. A module whose entry finds no memory is loaded all the same
 * and missing from here. Changed under the loader's lock; read from outside it,
 * so an entry is whole before a link leads to it. */
static uint64_t g_ldr[VIBEOS_LDR_DATA_SIZE / 8u];

static void ldr_begin(uint64_t peb) {
    uint32_t i;

    g_ldr[0] = VIBEOS_LDR_DATA_SIZE | (1ull << 32);   /* Length; Initialized */
    for (i = 0; i < 3u; i++) {
        uint64_t *head = &g_ldr[VIBEOS_LDR_LOAD_ORDER / 8u + 2u * i];

        head[0] = head[1] = (uint64_t)(uintptr_t)head;
    }
    *(volatile uint64_t *)(uintptr_t)(peb + VIBEOS_PEB_LDR) = (uint64_t)(uintptr_t)g_ldr;
}

/* The module's entry at the end of each list, the program itself not in the
 * one of what was initialised. */
static void ldr_add(uint64_t base, int program) {
    uint64_t *e = (uint64_t *)vibeos_rtl_alloc(VIBEOS_LDR_ENTRY_SIZE + 2u * 260u);
    uint16_t *path = (uint16_t *)(void *)(e + VIBEOS_LDR_ENTRY_SIZE / 8u);
    vibeos_ustring_t full = { 0, 2u * 260u, path }, *us;
    uint32_t i, at = 0, units;

    if (!e) {
        return;
    }
    for (i = 0; i < VIBEOS_LDR_ENTRY_SIZE / 8u; i++) {
        e[i] = 0;
    }
    path[0] = 0;
    if (program) {
        const uint64_t params = vibeos_nt_rd64(vibeos_nt_rd64(vibeos_nt_teb() + VIBEOS_TEB_PEB) +
                                               VIBEOS_PEB_PROCESS_PARAMS);
        const vibeos_ustring_t *image = (const vibeos_ustring_t *)(uintptr_t)(params + VIBEOS_RUPP_IMAGE_PATH);

        for (i = 0; i < image->Length / 2u && i < 259u; i++) {
            path[i] = image->Buffer[i];
        }
        path[i] = 0;
        full.Length = (uint16_t)(2u * i);
    } else {
        (void)LdrGetDllFullName((void *)(uintptr_t)base, &full);
    }
    units = full.Length / 2u;
    for (i = 0; i < units; i++) {
        at = path[i] == '\\' ? i + 1u : at;
    }
    us = (vibeos_ustring_t *)(void *)((uint8_t *)e + VIBEOS_LDR_ENTRY_FULL_NAME);
    us->Length = full.Length;
    us->MaximumLength = (uint16_t)(full.Length + 2u);
    us->Buffer = path;
    us = (vibeos_ustring_t *)(void *)((uint8_t *)e + VIBEOS_LDR_ENTRY_BASE_NAME);
    us->Length = (uint16_t)(2u * (units - at));
    us->MaximumLength = (uint16_t)(us->Length + 2u);
    us->Buffer = path + at;
    e[VIBEOS_LDR_ENTRY_BASE / 8u] = base;
    e[VIBEOS_LDR_ENTRY_ENTRY / 8u] = pe_entry_rva(base) ? base + pe_entry_rva(base) : 0u;
    *(uint32_t *)(void *)((uint8_t *)e + VIBEOS_LDR_ENTRY_IMAGE_SIZE) = rd32(base + rd32(base + 0x3Cu) + 24u + 56u);
    *(uint16_t *)(void *)((uint8_t *)e + VIBEOS_LDR_ENTRY_LOAD_COUNT) = 0xFFFFu;   /* never let go of */
    for (i = 0; i < (program ? 2u : 3u); i++) {
        uint64_t *head = &g_ldr[VIBEOS_LDR_LOAD_ORDER / 8u + 2u * i], *link = &e[2u * i];

        link[0] = (uint64_t)(uintptr_t)head;
        link[1] = head[1];
        __atomic_store_n((uint64_t *)(uintptr_t)head[1], (uint64_t)(uintptr_t)link, __ATOMIC_RELEASE);
        head[1] = (uint64_t)(uintptr_t)link;
    }
}

/* A module that refused to start is in no list; its entry goes back. */
static void ldr_remove(uint64_t base) {
    uint64_t *head = &g_ldr[VIBEOS_LDR_LOAD_ORDER / 8u], *e = (uint64_t *)(uintptr_t)head[0];
    uint32_t i;

    while (e != head && e[VIBEOS_LDR_ENTRY_BASE / 8u] != base) {
        e = (uint64_t *)(uintptr_t)e[0];
    }
    if (e == head) {
        return;
    }
    for (i = 0; i < 3u; i++) {
        ((uint64_t *)(uintptr_t)e[2u * i + 1u])[0] = e[2u * i];
        ((uint64_t *)(uintptr_t)e[2u * i])[1] = e[2u * i + 1u];
    }
    vibeos_rtl_free(e);
}

static void add_module(const char *name, uint16_t *path, uint64_t base) {
    uint32_t i;

    if (g_mods >= MODULES) {
        give_up(name, "(more DLLs than the loader's list holds)", VIBEOS_STATUS_NO_MEMORY);
    }
    for (i = 0; name[i] && i < sizeof(g_mod[0].name) - 1u; i++) {
        g_mod[g_mods].name[i] = name[i];
    }
    g_mod[g_mods].name[i] = 0;
    g_mod[g_mods].base = base;
    g_mod[g_mods].path = path;
    g_mod[g_mods].started = 0;
    g_mod[g_mods].quiet = 0;
    g_mods++;
    ldr_add(base, name[0] == '<');
}

/* The base of the loaded module whose image holds `pc`, or 0: where the
 * exception dispatcher looks for that code's unwind tables (W5 step 5). */
uint64_t vibeos_ntdll_module_of(uint64_t pc) {
    uint32_t i;

    for (i = 0; i < g_mods; i++) {
        uint64_t base = g_mod[i].base;

        if (base != 0u && pc >= base &&
            pc - base < rd32(base + rd32(base + 0x3Cu) + 24u + 56u)) {   /* OptionalHeader.SizeOfImage */
            return base;
        }
    }
    return 0;
}

static uint64_t find_module(const char *name) {
    uint32_t i;
    for (i = 0; i < g_mods; i++) {
        if (g_mod[i].base != 0u && dll_eq(g_mod[i].name, name)) {
            return g_mod[i].base;
        }
    }
    return 0;
}

/* ---- thread-local storage and what modules hear of threads (W5 step 6) -------------------
 * An image's TLS directory: a template copied into a block of its own for
 * every thread, reached through the TEB's ThreadLocalStoragePointer at the
 * index the loader writes to the image's _tls_index, and callbacks run as each
 * thread starts and ends. The program's index is 0 and each DLL's the next
 * one, whether it came with the program or by LoadLibrary later: then every
 * thread there already is gets its block too, because the DLL's code may run in
 * any of them (WO-009).
 *
 * A thread's array has room for as many modules as the loader's list, so it is
 * never moved while its thread reads it. The arrays are on a list of the
 * loader's, not of the threads: one ended from outside leaves its own there,
 * which costs its memory and nothing else. */

#define TLS_DIR_RAW_START 0u
#define TLS_DIR_RAW_END 8u
#define TLS_DIR_INDEX 16u
#define TLS_DIR_CALLBACKS 24u
#define TLS_DIR_ZERO_FILL 32u

typedef struct tls_thread {
    struct tls_thread *next;
    uint64_t block[MODULES];   /* what the TEB points at */
} tls_thread_t;

static tls_thread_t *g_tls_threads;
static uint64_t g_tls_mod[MODULES];   /* by index: the module, 0 once it refused to start */
static uint32_t g_tls_mods;

/* The DLLs whose DllMain has run, in the order it did. */
static struct {
    uint64_t base;
    int quiet;       /* DisableThreadLibraryCalls */
} g_init[MODULES];
static uint32_t g_inits;

/* One thread in the loader at a time, DllMain and all, as Windows' loader lock:
 * the owner may come back in - a DllMain that loads a DLL does. */
static vibeos_rtl_critical_section_t g_loader_lock = { 0, -1, 0, 0, 0, 0 };

static void loader_lock(void) { (void)RtlEnterCriticalSection(&g_loader_lock); }
static void loader_unlock(void) { (void)RtlLeaveCriticalSection(&g_loader_lock); }

static void tls_callbacks(uint64_t base, uint32_t reason) {
    uint32_t rva = pe_dir(base, 9u, 0);
    uint64_t at = rva ? vibeos_nt_rd64(base + rva + TLS_DIR_CALLBACKS) : 0u;

    for (; at && vibeos_nt_rd64(at); at += 8u) {
        void (*cb)(uint64_t, uint32_t, void *) =
            (void (*)(uint64_t, uint32_t, void *))(uintptr_t)vibeos_nt_rd64(at);
        cb(base, reason, 0);
    }
}

/* `t`'s own copy of the template of the module whose index is `k`. */
static NTSTATUS_T tls_block(tls_thread_t *t, uint32_t k) {
    const uint64_t dir = g_tls_mod[k] + pe_dir(g_tls_mod[k], 9u, 0);
    const uint64_t start = vibeos_nt_rd64(dir + TLS_DIR_RAW_START), end = vibeos_nt_rd64(dir + TLS_DIR_RAW_END);
    const uint64_t zero = rd32(dir + TLS_DIR_ZERO_FILL);
    uint8_t *block;
    uint64_t i;

    if (end < start) {
        return VIBEOS_STATUS_INVALID_IMAGE_FORMAT;
    }
    block = (uint8_t *)vibeos_rtl_alloc((size_t)(end - start + zero + 1u));
    if (!block) {
        return VIBEOS_STATUS_NO_MEMORY;
    }
    for (i = 0; i < end - start; i++) {
        block[i] = *(const volatile uint8_t *)(uintptr_t)(start + i);
    }
    for (; i < end - start + zero; i++) {
        block[i] = 0;
    }
    t->block[k] = (uint64_t)(uintptr_t)block;
    return VIBEOS_STATUS_SUCCESS;
}

/* Give a module that has a TLS directory its index, and every thread its block. */
static NTSTATUS_T tls_add_module(uint64_t base) {
    const uint32_t rva = pe_dir(base, 9u, 0), k = g_tls_mods;
    NTSTATUS_T st;
    tls_thread_t *t;

    if (!rva) {
        return VIBEOS_STATUS_SUCCESS;
    }
    if (k >= MODULES) {
        return VIBEOS_STATUS_NO_MEMORY;
    }
    g_tls_mod[k] = base;
    for (t = g_tls_threads; t; t = t->next) {
        st = tls_block(t, k);
        if (st != VIBEOS_STATUS_SUCCESS) {
            g_tls_mod[k] = 0;   /* the blocks made go with their threads */
            return st;
        }
    }
    g_tls_mods = k + 1u;
    *(volatile uint32_t *)(uintptr_t)vibeos_nt_rd64(base + rva + TLS_DIR_INDEX) = k;
    return VIBEOS_STATUS_SUCCESS;
}

static void tls_forget(uint64_t base) {
    uint32_t k;

    for (k = 0; k < g_tls_mods; k++) {
        if (g_tls_mod[k] == base) {
            g_tls_mod[k] = 0;
        }
    }
}

/* This thread's array, with a block for every module that has a directory. */
static NTSTATUS_T tls_thread_begin(void) {
    tls_thread_t *t = (tls_thread_t *)vibeos_rtl_alloc(sizeof(*t));
    NTSTATUS_T st;
    uint32_t k;

    if (!t) {
        return VIBEOS_STATUS_NO_MEMORY;
    }
    for (k = 0; k < MODULES; k++) {
        t->block[k] = 0;
    }
    t->next = g_tls_threads;
    g_tls_threads = t;
    *(volatile uint64_t *)(uintptr_t)(vibeos_nt_teb() + VIBEOS_TEB_TLS_POINTER) = (uint64_t)(uintptr_t)t->block;
    for (k = 0; k < g_tls_mods; k++) {
        if (g_tls_mod[k] && (st = tls_block(t, k)) != VIBEOS_STATUS_SUCCESS) {
            return st;
        }
    }
    return VIBEOS_STATUS_SUCCESS;
}

static void tls_thread_end(void) {
    uint64_t *block = (uint64_t *)(uintptr_t)vibeos_nt_rd64(vibeos_nt_teb() + VIBEOS_TEB_TLS_POINTER);
    tls_thread_t **at, *t;
    uint32_t k;

    *(volatile uint64_t *)(uintptr_t)(vibeos_nt_teb() + VIBEOS_TEB_TLS_POINTER) = 0u;
    for (at = &g_tls_threads; *at && (*at)->block != block; at = &(*at)->next) {
    }
    t = *at;
    if (!t) {
        return;   /* ended before it had one, or a program that put its own there */
    }
    *at = t->next;
    for (k = 0; k < MODULES; k++) {
        vibeos_rtl_free((void *)(uintptr_t)t->block[k]);
    }
    vibeos_rtl_free(t);
}

static int call_dll_main(uint64_t base, uint32_t reason) {
    int (*dll_main)(uint64_t, uint32_t, void *) =
        (int (*)(uint64_t, uint32_t, void *))(uintptr_t)(base + pe_entry_rva(base));

    return pe_entry_rva(base) == 0u || dll_main(base, reason, 0);
}

/* A thread's start (DLL_THREAD_ATTACH, 2), in the order the DLLs were started,
 * and its end (DLL_THREAD_DETACH, 3) in the other; the program last. */
static void tell_modules(uint32_t reason) {
    uint32_t i;

    for (i = 0; i < g_inits; i++) {
        const uint32_t k = reason == 2u ? i : g_inits - 1u - i;

        if (!g_init[k].quiet) {
            tls_callbacks(g_init[k].base, reason);
            (void)call_dll_main(g_init[k].base, reason);
        }
    }
    tls_callbacks(vibeos_nt_rd64(vibeos_nt_rd64(vibeos_nt_teb() + VIBEOS_TEB_PEB) + VIBEOS_PEB_IMAGE_BASE), reason);
}

/* LdrDisableThreadCalloutsForDll(Module). A DLL with static TLS goes on
 * hearing of threads, which is how its C runtime makes what is in it. */
NTSTATUS_T LdrDisableThreadCalloutsForDll(void *module) {
    const uint64_t base = (uint64_t)(uintptr_t)module;
    NTSTATUS_T st = VIBEOS_STATUS_DLL_NOT_FOUND;
    uint32_t i;

    loader_lock();
    for (i = 0; i < g_mods; i++) {
        if (base != 0u && g_mod[i].base == base) {
            g_mod[i].quiet = pe_dir(base, 9u, 0) == 0u;
            st = VIBEOS_STATUS_SUCCESS;
        }
    }
    for (i = 0; i < g_inits; i++) {
        if (g_init[i].base == base) {
            g_init[i].quiet = pe_dir(base, 9u, 0) == 0u;
        }
    }
    loader_unlock();
    return st;
}

static void resolve_imports(uint64_t base);

static const char g_system32[] = "\\??\\C:\\Windows\\System32\\";
static NTSTATUS_T g_load_status;   /* why the last optional load gave nothing */

/* Open the image whose NT name is the `n` characters at `path`. */
static NTSTATUS_T open_image(const uint16_t *path, uint32_t n, uint64_t *file) {
    uint8_t us[VIBEOS_USTR_SIZE], oa[VIBEOS_OA_SIZE];
    vibeos_nt_iosb_t iosb;
    uint32_t i;

    for (i = 0; i < sizeof(us); i++) {
        us[i] = 0;
    }
    for (i = 0; i < sizeof(oa); i++) {
        oa[i] = 0;
    }
    *(uint16_t *)(us + VIBEOS_USTR_LENGTH) = (uint16_t)(n * 2u);
    *(uint16_t *)(us + VIBEOS_USTR_MAXIMUM) = (uint16_t)(n * 2u);
    *(uint64_t *)(us + VIBEOS_USTR_BUFFER) = (uint64_t)(uintptr_t)path;
    *(uint32_t *)(oa + VIBEOS_OA_LENGTH) = VIBEOS_OA_SIZE;
    *(uint64_t *)(oa + VIBEOS_OA_OBJECT_NAME) = (uint64_t)(uintptr_t)us;
    *(uint32_t *)(oa + VIBEOS_OA_ATTRIBUTES) = VIBEOS_OBJ_CASE_INSENSITIVE;
    /* FILE_READ_DATA | SYNCHRONIZE, shared for reading. Not FILE_EXECUTE,
     * which is the x bit here: a file a Windows program wrote has none, and
     * Linux's dlopen asks for none either. */
    return NtOpenFile(file, 0x00100001u, oa, &iosb, 1u, 0x20u);
}

/* A load that failed: the caller's answer if it can take one, else the end. */
static uint64_t not_loaded(const char *name, const char *why, NTSTATUS_T st, int optional) {
    if (!optional) {
        give_up(name, why, st);
    }
    g_load_status = st;
    return 0;
}

/* Bring in what a mapped module imports and call its DllMain, once, unless it
 * is wanted `bare`: for its resources, by a caller that must not run it. A
 * program loaded as a library is that whatever the caller said - its entry
 * point is not a DllMain. */
static uint64_t start_module(uint64_t base, const char *name, int optional, int bare) {
    NTSTATUS_T st;
    uint32_t at;

    for (at = 0; at < g_mods && g_mod[at].base != base; at++) {
    }
    if (at == g_mods || g_mod[at].started || bare ||
        (rd16(base + rd32(base + 0x3Cu) + 22u) & 0x2000u /* IMAGE_FILE_DLL */) == 0u) {
        return base;
    }
    /* Marked first: a DLL importing one that imports it back finds it here
     * instead of starting it again. */
    g_mod[at].started = 1;
    resolve_imports(base);
    st = tls_add_module(base);
    if (st == VIBEOS_STATUS_SUCCESS) {
        tls_callbacks(base, 1u);
        /* DllMain(instance, DLL_PROCESS_ATTACH, 0): false refuses the load. */
        st = call_dll_main(base, 1u) ? VIBEOS_STATUS_SUCCESS : 0xC0000142u /* DLL_INIT_FAILED */;
    }
    if (st != VIBEOS_STATUS_SUCCESS) {
        tls_forget(base);
        ldr_remove(base);
        g_mod[at].base = 0;
        g_mod[at].path = 0;
        (void)NtUnmapViewOfSection(VIBEOS_NT_CURRENT_PROCESS, base);
        return not_loaded(name, "(DllMain refused to load)", st, optional);
    }
    g_init[g_inits].base = base;
    g_init[g_inits++].quiet = g_mod[at].quiet;
    return base;
}

/* Map the opened image and start it. `path` is its place in the module list,
 * null for system32's; `file` is closed. */
static uint64_t load_image(const char *name, uint16_t *path, uint64_t file, int optional, int bare) {
    uint64_t section = 0, base = 0, size = 0;
    NTSTATUS_T st;

    st = NtCreateSection(&section, 0x000F001Fu, 0, 0, 0x02u /* PAGE_READONLY */,
                         0x01000000u /* SEC_IMAGE */, file);
    (void)NtClose(file);
    if (st != VIBEOS_STATUS_SUCCESS) {
        return not_loaded(name, "(not an image)", VIBEOS_STATUS_INVALID_IMAGE_FORMAT, optional);
    }
    st = NtMapViewOfSection(section, VIBEOS_NT_CURRENT_PROCESS, &base, 0, 0, 0, &size,
                            1u /* ViewShare */, 0, 0x02u);
    (void)NtClose(section);
    if (st != VIBEOS_STATUS_SUCCESS && st != 0x40000003u /* IMAGE_NOT_AT_BASE */) {
        return not_loaded(name, "(could not be mapped)", st, optional);
    }
    add_module(name, path, base);
    return start_module(base, name, optional, bare);
}

/* The directory the program was started from, as an NT name with its last
 * backslash, followed by `name`: on the heap, `n` characters and a zero, or null. */
static uint16_t *beside_program(const char *name, uint32_t *n) {
    uint64_t peb = vibeos_nt_rd64(vibeos_nt_teb() + VIBEOS_TEB_PEB);
    const uint8_t *image = (const uint8_t *)(uintptr_t)vibeos_nt_rd64(peb + VIBEOS_PEB_PROCESS_PARAMS) +
                           VIBEOS_RUPP_IMAGE_PATH;
    const uint16_t *from = (const uint16_t *)(uintptr_t)*(const uint64_t *)(const void *)(image + VIBEOS_USTR_BUFFER);
    uint32_t len = *(const uint16_t *)(const void *)image / 2u, i, k = 0;
    uint16_t *out;

    while (len > 0u && from[len - 1u] != '\\') {
        len--;
    }
    if (len < 3u || from[1] != ':') {
        return 0;
    }
    out = (uint16_t *)vibeos_rtl_alloc((4u + len + slen(name) + 1u) * 2u);
    if (!out) {
        return 0;
    }
    for (i = 0; i < 4u; i++) {
        out[k++] = (uint8_t)g_system32[i];
    }
    for (i = 0; i < len; i++) {
        out[k++] = from[i];
    }
    for (i = 0; name[i]; i++) {
        out[k++] = (uint8_t)name[i];
    }
    out[k] = 0;
    *n = k;
    return out;
}

/* Bring `name` in from system32 - our DLLs, where Windows keeps its own, and
 * where the kernel finds /usr/lib/windows/system32 - or from beside the
 * program, or end the process saying it is not there; unless the caller can
 * take an answer: LoadLibrary is told no, with STATUS_DLL_NOT_FOUND, where an
 * import the program cannot run without ends it. System32 is asked first, where
 * Windows asks it first only for the DLLs it knows: a program that carries its
 * own copy of one of ours gets ours. */
static uint64_t load_dll(const char *name, int optional, int bare) {
    uint16_t path[128], *own;
    uint64_t file = 0, base = find_module(name);
    uint32_t n = 0, i;

    if (base) {
        return start_module(base, name, optional, bare);
    }
    for (i = 0; g_system32[i]; i++) {
        path[n++] = (uint8_t)g_system32[i];
    }
    for (i = 0; name[i] && n < 127u; i++) {
        path[n++] = (uint8_t)lower(name[i]);
    }
    if (open_image(path, n, &file) == VIBEOS_STATUS_SUCCESS) {
        return load_image(name, 0, file, optional, bare);
    }
    own = beside_program(name, &n);
    if (own && open_image(own, n, &file) == VIBEOS_STATUS_SUCCESS) {
        return load_image(name, own + 4, file, optional, bare);
    }
    vibeos_rtl_free(own);
    return not_loaded(name, "(no such DLL)", VIBEOS_STATUS_DLL_NOT_FOUND, optional);
}

/* Fill an image's import address table: every function by name from its DLL,
 * and a stub for every one the DLL does not have. */
static void resolve_imports(uint64_t base) {
    uint32_t rva = pe_dir(base, 1u /* import */, 0);
    uint64_t d;

    if (rva == 0u) {
        return;
    }
    /* IMAGE_IMPORT_DESCRIPTOR: OriginalFirstThunk, TimeDateStamp,
     * ForwarderChain, Name, FirstThunk - twenty bytes, ended by zeros. */
    for (d = base + rva; rd32(d + 12u) != 0u; d += 20u) {
        const char *dll = (const char *)(uintptr_t)(base + rd32(d + 12u));
        uint64_t lookup = base + (rd32(d) ? rd32(d) : rd32(d + 16u));
        uint64_t iat = base + rd32(d + 16u);
        uint64_t from = load_dll(dll, 0, 0);
        uint64_t span_base = iat, span = 8u, n = 0;
        uint32_t old = 0;

        /* Writable while it is filled. An MSVC program keeps its import address
         * table in .rdata, read-only - FinalCommander faulted on the first
         * store here (S7 step 3); mingw's are in .idata, writable, which is why
         * nothing had. Windows' loader opens the table the same way and gives
         * the page its protection back after. */
        while (vibeos_nt_rd64(lookup + n * 8u) != 0u) {
            n++;
        }
        span = (n + 1u) * 8u;
        (void)NtProtectVirtualMemory((uint64_t)-1, &span_base, &span, 0x04u /* PAGE_READWRITE */, &old);

        for (;; lookup += 8u, iat += 8u) {
            uint64_t thunk = vibeos_nt_rd64(lookup);
            uint64_t at = 0;
            const char *fn = "(by ordinal)";

            if (thunk == 0u) {
                break;
            }
            if (!(thunk >> 63)) {
                /* IMAGE_IMPORT_BY_NAME: a hint, then the name. */
                fn = (const char *)(uintptr_t)(base + (uint32_t)thunk + 2u);
                at = pe_export(from, fn);
            }
            *(volatile uint64_t *)(uintptr_t)iat = at ? at : stub_for(dll, fn);
        }
        if (old != 0u && old != 0x04u) {
            uint32_t was = 0;

            (void)NtProtectVirtualMemory((uint64_t)-1, &span_base, &span, old, &was);
        }
    }
}

/* ---- what kernel32 asks the loader ----------------------------------------------------
 * GetModuleHandle and GetProcAddress are these two, as on Windows. A function
 * that is not exported is STATUS_PROCEDURE_NOT_FOUND here, never a stub: a
 * program asking by name is asking whether it exists - Wine's tests decide what
 * to skip that way - and only an import the program cannot run without is
 * bound to one. */

/* A wide module name as the loader keeps names: the last path component,
 * ASCII, ".dll" understood when there is no extension (find_module compares
 * without case). 0 if it cannot be one of ours. */
static int module_name(const uint16_t *s, uint32_t n, char *name, uint32_t cap) {
    uint32_t i, start = 0, k = 0;
    int dot = 0;

    for (i = 0; i < n; i++) {
        if (s[i] == '\\' || s[i] == '/') {
            start = i + 1u;
        }
    }
    if (start == n || n - start + 5u > cap) {
        return 0;
    }
    for (i = start; i < n; i++) {
        if (s[i] > 0x7Fu || s[i] == 0) {
            return 0;
        }
        name[k++] = (char)s[i];
        dot = s[i] == '.' ? 1 : dot;
    }
    if (!dot) {
        name[k++] = '.';
        name[k++] = 'd';
        name[k++] = 'l';
        name[k++] = 'l';
    }
    name[k] = 0;
    return 1;
}

static uint16_t fold(uint16_t c) {
    return c == '/' ? '\\' : RtlUpcaseUnicodeChar(c);
}

/* A module named with its directory: its NT name, on the heap, with ".dll"
 * where the last component has no dot - and null for a name without a
 * directory, or one in system32, which is found by its last component. */
static uint16_t *own_path(const uint16_t *s, uint32_t n, uint32_t *len) {
    vibeos_ustring_t nt;
    uint16_t *copy;
    uint32_t i, dirs = 0, dot = 0;

    for (i = 0; i < n; i++) {
        if (s[i] == '\\' || s[i] == '/' || s[i] == ':') {
            dirs = i + 1u;
            dot = 0;
        }
        dot = s[i] == '.' ? 1u : dot;
    }
    copy = dirs ? (uint16_t *)vibeos_rtl_alloc((n + 5u) * 2u) : 0;
    if (!copy) {
        return 0;
    }
    for (i = 0; i < n; i++) {
        copy[i] = s[i];
    }
    for (i = 0; !dot && i < 4u; i++) {
        copy[n++] = (uint8_t)".dll"[i];
    }
    copy[n] = 0;
    i = RtlDosPathNameToNtPathName_U(copy, &nt, 0, 0);
    vibeos_rtl_free(copy);
    if (!i) {
        return 0;
    }
    for (i = 0, dirs = 4u; i < nt.Length / 2u; i++) {
        dirs = nt.Buffer[i] == '\\' ? i + 1u : dirs;
    }
    for (i = 0; g_system32[i] && i < dirs && fold(nt.Buffer[i]) == fold((uint8_t)g_system32[i]); i++) {
    }
    if (g_system32[i] == 0 && i == dirs) {
        vibeos_rtl_free(nt.Buffer);
        return 0;
    }
    *len = nt.Length / 2u;
    return nt.Buffer;
}

static uint64_t find_path(const uint16_t *path) {
    uint32_t i, k;

    for (i = 0; i < g_mods; i++) {
        if (g_mod[i].base != 0u && g_mod[i].path) {
            for (k = 0; path[k] && fold(path[k]) == fold(g_mod[i].path[k]); k++) {
            }
            if (path[k] == 0 && g_mod[i].path[k] == 0) {
                return g_mod[i].base;
            }
        }
    }
    return 0;
}

static uint64_t module_by_wide(const uint16_t *s, uint32_t n) {
    char name[64];
    uint32_t len;
    uint16_t *path = own_path(s, n, &len);
    uint64_t base;

    if (path) {
        base = find_path(path + 4);
        vibeos_rtl_free(path);
        return base;
    }
    return module_name(s, n, name, sizeof(name)) ? find_module(name) : 0;
}

/* LdrLoadDll(SearchPath, Flags, DllName, BaseAddress): LoadLibrary. With a
 * directory, that file; without, system32 and then the program's directory -
 * the search path is not consulted. Nothing is ever unloaded; a second load is
 * the module already there. */
static NTSTATUS_T load_library(const uint32_t *flags, const vibeos_ustring_t *name, void **handle) {
    char n[64];
    uint64_t base, file = 0;
    uint16_t *own;
    uint32_t len = 0;
    int bare = flags && (*flags & 2u) != 0u;   /* DONT_RESOLVE_DLL_REFERENCES, as the loader spells it */

    if (!name || !handle) {
        return VIBEOS_STATUS_INVALID_PARAMETER;
    }
    *handle = 0;
    if (!module_name(name->Buffer, name->Length / 2u, n, sizeof(n))) {
        return VIBEOS_STATUS_DLL_NOT_FOUND;
    }
    own = own_path(name->Buffer, name->Length / 2u, &len);
    if (!own) {
        base = load_dll(n, 1, bare);
    } else if ((base = find_path(own + 4)) != 0u) {
        vibeos_rtl_free(own);
        base = start_module(base, n, 1, bare);
    } else if (open_image(own, len, &file) == VIBEOS_STATUS_SUCCESS) {
        base = load_image(n, own + 4, file, 1, bare);   /* the list keeps the name */
        if (!base) {
            vibeos_rtl_free(own);
        }
    } else {
        vibeos_rtl_free(own);
        g_load_status = VIBEOS_STATUS_DLL_NOT_FOUND;
    }
    *handle = (void *)(uintptr_t)base;
    return base ? VIBEOS_STATUS_SUCCESS : g_load_status;
}

NTSTATUS_T LdrLoadDll(const uint16_t *path, const uint32_t *flags, const vibeos_ustring_t *name,
                      void **handle) {
    NTSTATUS_T st;

    (void)path;
    loader_lock();
    st = load_library(flags, name, handle);
    loader_unlock();
    return st;
}

/* LdrGetDllHandle(DllPath, DllCharacteristics, DllName, DllHandle). */
NTSTATUS_T LdrGetDllHandle(const uint16_t *path, const uint32_t *flags,
                           const vibeos_ustring_t *name, void **handle) {
    uint64_t base;

    (void)path;
    (void)flags;
    if (!name || !handle) {
        return VIBEOS_STATUS_INVALID_PARAMETER;
    }
    loader_lock();
    base = module_by_wide(name->Buffer, name->Length / 2u);
    loader_unlock();
    *handle = (void *)(uintptr_t)base;
    return base ? VIBEOS_STATUS_SUCCESS : VIBEOS_STATUS_DLL_NOT_FOUND;
}

/* LdrGetDllFullName(Module, Name): the path the module was loaded from, into
 * the string's own buffer, cut short and terminated if it does not fit. */
NTSTATUS_T LdrGetDllFullName(void *module, vibeos_ustring_t *name) {
    static const char dir[] = "C:\\Windows\\System32\\";
    uint32_t i, k, n = 0, cap = name->MaximumLength / 2u;

    for (i = 0; i < g_mods && g_mod[i].base != (uint64_t)(uintptr_t)module; i++) {
    }
    if (i == g_mods) {
        return VIBEOS_STATUS_DLL_NOT_FOUND;
    }
    if (cap == 0u) {
        return 0xC0000023u;   /* BUFFER_TOO_SMALL */
    }
    if (g_mod[i].path) {
        for (; g_mod[i].path[n] && n + 1u < cap; n++) {
            name->Buffer[n] = g_mod[i].path[n];
        }
        name->Buffer[n] = 0;
        name->Length = (uint16_t)(n * 2u);
        return g_mod[i].path[n] == 0 ? VIBEOS_STATUS_SUCCESS : 0xC0000023u;
    }
    for (k = 0; dir[k] && n + 1u < cap; k++) {
        name->Buffer[n++] = (uint8_t)dir[k];
    }
    for (k = 0; g_mod[i].name[k] && n + 1u < cap; k++) {
        char c = g_mod[i].name[k];   /* as the program that imported it spelled it; the file is lower case */

        name->Buffer[n++] = (uint8_t)(c >= 'A' && c <= 'Z' ? c + 0x20 : c);
    }
    name->Buffer[n] = 0;
    name->Length = (uint16_t)(n * 2u);
    return n + 1u < cap || (n == sizeof(dir) - 1u + k && g_mod[i].name[k] == 0) ? VIBEOS_STATUS_SUCCESS : 0xC0000023u;
}

static int is_module(uint64_t base) {
    uint32_t i;
    for (i = 0; i < g_mods; i++) {
        if (g_mod[i].base == base) {
            return 1;
        }
    }
    return base == vibeos_nt_rd64(vibeos_nt_rd64(vibeos_nt_teb() + VIBEOS_TEB_PEB) +
                                  VIBEOS_PEB_IMAGE_BASE);
}

/* LdrGetProcedureAddress(Module, Name, Ordinal, Address): by name if Name is
 * given, by ordinal otherwise. A forwarder by name is followed (pe_export);
 * by ordinal it is still an address inside the export directory - a string,
 * not code - and is refused rather than handed out as a function. */
NTSTATUS_T LdrGetProcedureAddress(void *module,
                                  const vibeos_astring_t *name,
                                  uint32_t ordinal, void **address) {
    uint64_t base = (uint64_t)(uintptr_t)module, at = 0;
    uint32_t size = 0, rva;
    char buf[256];
    uint32_t i;

    if (!address) {
        return VIBEOS_STATUS_INVALID_PARAMETER;
    }
    *address = 0;
    if (!base || !is_module(base)) {
        return VIBEOS_STATUS_DLL_NOT_FOUND;
    }
    rva = pe_dir(base, 0u, &size);
    if (rva == 0u) {
        return VIBEOS_STATUS_PROCEDURE_NOT_FOUND;
    }
    if (name && name->Buffer) {
        /* The ANSI_STRING need not end in a zero; pe_export wants one. */
        if (name->Length >= sizeof(buf)) {
            return VIBEOS_STATUS_PROCEDURE_NOT_FOUND;
        }
        for (i = 0; i < name->Length; i++) {
            buf[i] = name->Buffer[i];
        }
        buf[i] = 0;
        loader_lock();   /* a forwarder may bring a DLL in */
        at = pe_export(base, buf);
        loader_unlock();
    } else {
        uint64_t dir = base + rva;
        uint32_t first = rd32(dir + 16u), count = rd32(dir + 20u);   /* Base, NumberOfFunctions */

        if (ordinal >= first && ordinal - first < count) {
            uint32_t f = rd32(base + rd32(dir + 28u) + (ordinal - first) * 4u);
            at = f ? base + f : 0;
        }
    }
    if (!at || (at >= base + rva && at < base + rva + size)) {
        return VIBEOS_STATUS_PROCEDURE_NOT_FOUND;
    }
    *address = (void *)(uintptr_t)at;
    return VIBEOS_STATUS_SUCCESS;
}

int vibeos_rtl_dispatch_exception(void *record, void *context);   /* except.c */

/* Set once the process has begun to end, for a callback that asks. */
static uint8_t g_ending;

RTL_API void LdrShutdownProcess(void) {
    g_ending = 1;
}

RTL_API uint8_t RtlDllShutdownInProgress(void) {
    return g_ending;
}

/* The thread's error mode, in ntdll's three bits: 0x10, 0x20 and 0x40. */
#define TEB_HARD_ERROR_MODE 0x16B0u

RTL_API uint32_t RtlGetThreadErrorMode(void) {
    return *(volatile uint32_t *)(uintptr_t)(vibeos_nt_teb() + TEB_HARD_ERROR_MODE);
}

RTL_API NTSTATUS_T RtlSetThreadErrorMode(uint32_t mode, uint32_t *old) {
    if (mode & ~0x70u) {
        return VIBEOS_STATUS_INVALID_PARAMETER_1;
    }
    if (old) {
        *old = RtlGetThreadErrorMode();
    }
    *(volatile uint32_t *)(uintptr_t)(vibeos_nt_teb() + TEB_HARD_ERROR_MODE) = mode;
    return VIBEOS_STATUS_SUCCESS;
}

/* RtlExitUserThread: the end a thread chooses, by returning or by ExitThread.
 * Its fiber's storage goes first, while its thread-local block is there. */
RTL_API __attribute__((noreturn)) void RtlExitUserThread(NTSTATUS_T status) {
    volatile uint64_t *fls = (volatile uint64_t *)(uintptr_t)(vibeos_nt_teb() + VIBEOS_TEB_FLS_SLOTS);

    RtlProcessFlsData((void *)(uintptr_t)*fls, 1u);
    RtlProcessFlsData((void *)(uintptr_t)*fls, 2u);
    *fls = 0;
    loader_lock();
    tell_modules(3u);
    tls_thread_end();
    loader_unlock();
    (void)NtTerminateThread(VIBEOS_NT_CURRENT_THREAD, status);
    for (;;) {
        /* NtTerminateThread of ourselves does not return. */
    }
}

/* The entry the kernel starts every thread at. The first with the PEB in rcx;
 * every later one with rcx zero and its routine and parameter in rdx and r8
 * (docs/abi/windows.md W5) - Windows' RtlUserThreadStart, at an address the
 * kernel already knows, so it needs no export of ours. A routine's return is
 * its thread's exit status. */
__attribute__((noreturn)) void vibeos_nt_process_start(uint64_t peb, uint64_t start, uint64_t param) {
    uint64_t exe;
    uint32_t entry_rva;
    NTSTATUS_T st;

    if (peb == 3u) {
        /* A new process's child, before its image (W6): the block its parent
         * left, in rdx, handed back to NtCreateUserProcess, which execs it
         * (kernel/abi/nt/process.c). It returns only if the exec failed, and
         * then the process has already ended. */
        uint64_t block = start;

        (void)NtCreateUserProcess(&block, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0);
        (void)NtTerminateProcess(VIBEOS_NT_CURRENT_PROCESS, VIBEOS_STATUS_INVALID_IMAGE_FORMAT);
        for (;;) {
            /* Neither returns. */
        }
    }
    if (peb == 2u) {
        /* An exception (W5 step 5): the context it happened in, in rdx, and its
         * record in r8 (except.c). Taken, the context is resumed; nobody
         * taking it is the second chance, which ends the process. */
        if (vibeos_rtl_dispatch_exception((void *)(uintptr_t)param, (void *)(uintptr_t)start)) {
            (void)NtContinue((void *)(uintptr_t)start, 0);
        }
        (void)NtRaiseException((void *)(uintptr_t)param, (void *)(uintptr_t)start, 0);
        for (;;) {
            /* Neither returns. */
        }
    }
    if (peb == 1u) {
        /* An APC (W5 step 4): the context to go back to in rdx, the routine
         * and its three arguments in r8. NtContinue resumes the context - or
         * runs the next APC first. */
        const uint64_t *rec = (const uint64_t *)(uintptr_t)param;
        void (*routine)(uint64_t, uint64_t, uint64_t) =
            (void (*)(uint64_t, uint64_t, uint64_t))(uintptr_t)rec[0];

        routine(rec[1], rec[2], rec[3]);
        (void)NtContinue((void *)(uintptr_t)start, 1);
        for (;;) {
            /* NtContinue does not return. */
        }
    }
    {
        /* A thread, or a process: x87 rounds to 53 bits on Windows, where the
         * kernel hands out the processor's 64 (kernel32:thread). */
        const uint16_t cw = 0x27Fu;

        __asm__ __volatile__("fldcw %0" : : "m"(cw));
    }
    if (peb == 0u) {
        uint32_t (*routine)(void *) = (uint32_t (*)(void *))(uintptr_t)start;

        loader_lock();
        st = tls_thread_begin();
        if (st == VIBEOS_STATUS_SUCCESS) {
            tell_modules(2u);
        }
        loader_unlock();
        if (st != VIBEOS_STATUS_SUCCESS) {
            (void)NtTerminateThread(VIBEOS_NT_CURRENT_THREAD, st);
        }
        st = (NTSTATUS_T)routine((void *)(uintptr_t)param);
        RtlExitUserThread(st);
    }
    exe = vibeos_nt_rd64(peb + VIBEOS_PEB_IMAGE_BASE);
    entry_rva = pe_entry_rva(exe);

    *(volatile uint64_t *)(uintptr_t)(peb + VIBEOS_PEB_FLS_CALLBACK) = (uint64_t)(uintptr_t)vibeos_rtl_fls_table();
    /* GetProcessHeap reads the PEB, inline in every program's own code. */
    vibeos_rtl_process_heap_named(vibeos_rtl_pages(4096u));
    *(volatile uint64_t *)(uintptr_t)(peb + VIBEOS_PEB_PROCESS_HEAP) =
        (uint64_t)(uintptr_t)vibeos_rtl_process_heap();
    {
        /* The environment came among the start blocks; from here on it is a
         * heap block, which is what replacing it lets go of. */
        const uint64_t params = vibeos_nt_rd64(peb + VIBEOS_PEB_PROCESS_PARAMS);
        void *env = 0;

        if (vibeos_nt_rd64(params + VIBEOS_RUPP_ENVIRONMENT) != 0u &&
            RtlCreateEnvironment(1, (vibeos_wchar_t **)&env) == VIBEOS_STATUS_SUCCESS) {
            *(volatile uint64_t *)(uintptr_t)(params + VIBEOS_RUPP_ENVIRONMENT) = (uint64_t)(uintptr_t)env;
        }
    }
    /* The program first, as Windows lists it, under a name no DLL has: its code
     * is where most exceptions happen, and its unwind tables are found through
     * this list. */
    ldr_begin(peb);
    add_module("<exe>", 0, exe);
    add_module("ntdll.dll", 0, (uint64_t)(uintptr_t)__ImageBase);
    g_mod[0].started = g_mod[1].started = 1;   /* neither is started from here */
    /* Held until the program runs: a thread some DllMain makes, or one from
     * outside, starts once all of them are there. */
    loader_lock();
    st = tls_thread_begin();
    if (st == VIBEOS_STATUS_SUCCESS) {
        st = tls_add_module(exe);   /* first, for index 0 */
    }
    if (st == VIBEOS_STATUS_SUCCESS) {
        resolve_imports(exe);
        tls_callbacks(exe, 1u);
    }
    loader_unlock();
    if (st != VIBEOS_STATUS_SUCCESS) {
        /* No block, no program: its first thread-local access would fault. */
    } else if (entry_rva == 0u) {
        st = VIBEOS_STATUS_INVALID_IMAGE_FORMAT;
    } else {
        int (*entry)(void) = (int (*)(void))(uintptr_t)(exe + entry_rva);
        st = (NTSTATUS_T)entry();
    }
    (void)NtTerminateProcess(VIBEOS_NT_CURRENT_PROCESS, st);
    for (;;) {
        /* NtTerminateProcess of ourselves does not return. */
    }
}
