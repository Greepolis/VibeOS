/* SPDX-License-Identifier: GPL-3.0-or-later */
/* kernel32's toolhelp snapshots (WO-059): the processes, the threads and one
 * process's modules as they were at one moment, walked an entry at a time.
 *
 * A snapshot is a section of this process's own, as on Windows: a handle that
 * CloseHandle closes, that a child can inherit, and that no walk can use once
 * it is closed. Processes and threads are the kernel's
 * (SystemProcessInformation); modules are read out of the loader's list in the
 * process itself, whichever process that is. */

#pragma GCC optimize("no-tree-loop-distribute-patterns")

#include "vibeos_ntdll.h"

typedef int32_t BOOL32;

#define INVALID_H        ((uint64_t)-1)
#define E_NO_MORE_FILES  18u
#define E_PARAMETER      87u
#define E_BUFFER         122u
#define SNAP_HEAPLIST    1u
#define SNAP_PROCESS     2u
#define SNAP_THREAD      4u
#define SNAP_MODULE      8u
#define SNAP_MODULE32    0x10u
#define SNAP_INHERIT     0x80000000u
#define PATH_UNITS       260u
#define NAME_UNITS       256u
#define MODULES_MAX      512u          /* a list longer than this is not a list  */
#define SNAP_MAGIC       0x50414E53u

typedef struct {
    uint32_t size, usage, pid;
    uint64_t heap;
    uint32_t module, threads, parent;
    int32_t priority;
    uint32_t flags;
    uint16_t exe[PATH_UNITS];
} process_t;

typedef struct {
    uint32_t size, usage, pid;
    uint64_t heap;
    uint32_t module, threads, parent;
    int32_t priority;
    uint32_t flags;
    char exe[PATH_UNITS];
} process_a_t;

typedef struct {
    uint32_t size, usage, tid, pid;
    int32_t priority, delta;
    uint32_t flags;
} thread_t;

typedef struct {
    uint32_t size, id, pid, global_usage, usage;
    uint64_t base;
    uint32_t bytes;
    uint64_t module;
    uint16_t name[NAME_UNITS];
    uint16_t path[PATH_UNITS];
} module_t;

typedef struct {
    uint32_t size, id, pid, global_usage, usage;
    uint64_t base;
    uint32_t bytes;
    uint64_t module;
    char name[NAME_UNITS];
    char path[PATH_UNITS];
} module_a_t;

_Static_assert(sizeof(process_t) == 568 && sizeof(process_a_t) == 304 && sizeof(thread_t) == 28 &&
                   sizeof(module_t) == 1080 && sizeof(module_a_t) == 568,
               "tlhelp32.h's structures");

/* The section: this, then each kind's entries one after another. */
enum { KIND_PROCESS, KIND_THREAD, KIND_MODULE, KINDS };
typedef struct {
    uint32_t magic, pad;
    struct {
        uint32_t at, each, count, next;   /* where, how large, how many, which is next */
    } k[KINDS];
} snap_t;

void SetLastError(uint32_t e);
int32_t WideCharToMultiByte(uint32_t cp, uint32_t flags, const uint16_t *s, int32_t n, char *out, int32_t cap,
                            const char *def, BOOL32 *used);

static BOOL32 refuse(uint32_t e) {
    SetLastError(e);
    return 0;
}

static void *heap(void) {
    return (void *)(uintptr_t)vibeos_nt_rd64(vibeos_nt_rd64(vibeos_nt_teb() + VIBEOS_TEB_PEB) + VIBEOS_PEB_PROCESS_HEAP);
}

static void zero(void *p, uint32_t n) {
    uint8_t *b = (uint8_t *)p;

    while (n--) {
        *b++ = 0;
    }
}

/* The kernel's list of processes, on the heap: it can grow between the call
 * that says how long it is and the one that asks for it. */
static NTSTATUS_T processes(uint8_t **out) {
    uint32_t need = 0x4000u;

    for (;;) {
        uint8_t *b = (uint8_t *)RtlAllocateHeap(heap(), 0, need);
        NTSTATUS_T st;

        if (!b) {
            return VIBEOS_STATUS_NO_MEMORY;
        }
        st = NtQuerySystemInformation(VIBEOS_NT_SYSTEM_PROCESS_INFORMATION, b, need, &need);
        if (st == VIBEOS_STATUS_SUCCESS) {
            *out = b;
            return st;
        }
        (void)RtlFreeHeap(heap(), 0, b);
        if (st != VIBEOS_STATUS_INFO_LENGTH_MISMATCH) {
            return st;
        }
        need += 0x1000u;
    }
}

static int read_there(uint64_t process, uint64_t at, void *to, uint32_t n) {
    uint64_t got = 0;

    return NtReadVirtualMemory(process, at, to, n, &got) == VIBEOS_STATUS_SUCCESS && got == n;
}

/* A string of the other process's, ended and cut to `cap` units. */
static void name_there(uint64_t process, const uint8_t *us, uint16_t *to, uint32_t cap) {
    uint32_t units = *(const uint16_t *)(const void *)us / 2u;

    units = units < cap ? units : cap - 1u;
    if (units == 0u || !read_there(process, *(const uint64_t *)(const void *)(us + 8), to, units * 2u)) {
        units = 0;
    }
    to[units] = 0;
}

/* The modules in `process`'s loader list, in the order it loaded them: how many
 * there are, written to `out` when it is not null, no more than `cap`. A
 * process whose loader has not begun has none yet. */
static uint32_t modules(uint64_t process, uint32_t pid, module_t *out, uint32_t cap) {
    vibeos_nt_process_basic_t pbi;
    uint64_t ldr = 0, head, at = 0;
    uint32_t n = 0;

    if (NtQueryInformationProcess(process, VIBEOS_NT_PROCESS_BASIC_INFORMATION, &pbi, sizeof(pbi), 0) !=
            VIBEOS_STATUS_SUCCESS ||
        !read_there(process, pbi.peb + VIBEOS_PEB_LDR, &ldr, 8) || ldr == 0u) {
        return 0;
    }
    head = ldr + VIBEOS_LDR_LOAD_ORDER;
    if (!read_there(process, head, &at, 8)) {
        return 0;
    }
    while (at != 0u && at != head && n < cap) {
        uint64_t entry[VIBEOS_LDR_ENTRY_SIZE / 8u];
        const uint8_t *e = (const uint8_t *)entry;

        if (!read_there(process, at, entry, sizeof(entry))) {
            break;
        }
        if (out) {
            module_t *m = &out[n];

            zero(m, sizeof(*m));
            m->size = sizeof(*m);
            m->id = 1u;
            m->pid = pid;
            m->global_usage = m->usage = 0xFFFFu;   /* loaded for as long as the process runs */
            m->base = m->module = *(const uint64_t *)(const void *)(e + VIBEOS_LDR_ENTRY_BASE);
            m->bytes = *(const uint32_t *)(const void *)(e + VIBEOS_LDR_ENTRY_IMAGE_SIZE);
            name_there(process, e + VIBEOS_LDR_ENTRY_FULL_NAME, m->path, PATH_UNITS);
            name_there(process, e + VIBEOS_LDR_ENTRY_BASE_NAME, m->name, NAME_UNITS);
        }
        n++;
        at = entry[0];
    }
    return n;
}

static uint32_t rd32_at(const uint8_t *p, uint32_t at) {
    return *(const uint32_t *)(const void *)(p + at);
}

static void put_process(const uint8_t *p, process_t *e) {
    const uint16_t *name = *(uint16_t *const *)(const void *)(p + VIBEOS_NT_SPROC_NAME + 8u);
    uint32_t i, units = *(const uint16_t *)(const void *)(p + VIBEOS_NT_SPROC_NAME) / 2u;

    zero(e, sizeof(*e));
    e->size = sizeof(*e);
    e->pid = rd32_at(p, VIBEOS_NT_SPROC_PID);
    e->threads = rd32_at(p, VIBEOS_NT_SPROC_THREADS);
    e->parent = rd32_at(p, VIBEOS_NT_SPROC_PARENT);
    e->priority = (int32_t)rd32_at(p, VIBEOS_NT_SPROC_PRIORITY);
    for (i = 0; i < units && i + 1u < PATH_UNITS; i++) {
        e->exe[i] = name[i];
    }
}

static void put_thread(const uint8_t *t, thread_t *e) {
    zero(e, sizeof(*e));
    e->size = sizeof(*e);
    e->tid = rd32_at(t, VIBEOS_NT_STHREAD_TID);
    e->pid = rd32_at(t, VIBEOS_NT_STHREAD_PID);
    e->priority = (int32_t)rd32_at(t, VIBEOS_NT_STHREAD_PRIORITY);
}

/* The section for `n` entries of each kind, mapped here. */
static NTSTATUS_T snap_make(const uint32_t n[KINDS], int inherit, uint64_t *h, snap_t **out) {
    static const uint32_t each[KINDS] = { sizeof(process_t), sizeof(thread_t), sizeof(module_t) };
    uint64_t base = 0, view = 0;
    /* OBJECT_ATTRIBUTES: nothing but whether a child inherits it. */
    uint64_t oa[6] = { 48u, 0, 0, inherit ? 2u : 0u, 0, 0 };
    int64_t size = sizeof(snap_t);
    uint32_t i;
    NTSTATUS_T st;

    for (i = 0; i < KINDS; i++) {
        size += ((int64_t)n[i] * each[i] + 7) & ~7ll;
    }
    st = NtCreateSection(h, 0x000F001Fu, oa, &size, 4u /* PAGE_READWRITE */, 0x08000000u /* SEC_COMMIT */, 0);
    if (st != VIBEOS_STATUS_SUCCESS) {
        return st;
    }
    st = NtMapViewOfSection(*h, VIBEOS_NT_CURRENT_PROCESS, &base, 0, 0, 0, &view, 2u /* ViewUnmap */, 0, 4u);
    if (st != VIBEOS_STATUS_SUCCESS) {
        (void)NtClose(*h);
        return st;
    }
    *out = (snap_t *)(uintptr_t)base;
    (*out)->magic = SNAP_MAGIC;
    for (i = 0, size = sizeof(snap_t); i < KINDS; i++) {
        (*out)->k[i].at = (uint32_t)size;
        (*out)->k[i].each = each[i];
        (*out)->k[i].count = n[i];
        size += ((int64_t)n[i] * each[i] + 7) & ~7ll;
    }
    return st;
}

/* TH32CS_SNAPHEAPLIST is accepted and lists nothing: what a heap holds is its
 * process's own affair here, and Heap32ListFirst does not exist. */
uint64_t CreateToolhelp32Snapshot(uint32_t flags, uint32_t pid) {
    uint8_t *list = 0;
    snap_t *s = 0;
    uint64_t h = 0, process = VIBEOS_NT_CURRENT_PROCESS;
    const uint32_t me = (uint32_t)vibeos_nt_rd64(vibeos_nt_teb() + VIBEOS_TEB_CLIENT_PROCESS);
    uint32_t n[KINDS] = { 0, 0, 0 }, at, i;
    NTSTATUS_T st = VIBEOS_STATUS_SUCCESS;

    if ((flags & (SNAP_HEAPLIST | SNAP_PROCESS | SNAP_THREAD | SNAP_MODULE | SNAP_MODULE32)) == 0u) {
        SetLastError(E_PARAMETER);
        return INVALID_H;
    }
    if (flags & (SNAP_PROCESS | SNAP_THREAD)) {
        st = processes(&list);
    }
    if (st == VIBEOS_STATUS_SUCCESS && (flags & (SNAP_MODULE | SNAP_MODULE32))) {
        if (pid != 0u && pid != me) {
            uint64_t cid[2] = { pid, 0 };

            st = NtOpenProcess(&process, 0x0410u /* QUERY_INFORMATION, VM_READ */, 0, cid);
        }
        if (st == VIBEOS_STATUS_SUCCESS) {
            n[KIND_MODULE] = modules(process, pid ? pid : me, 0, MODULES_MAX);
        }
    }
    for (at = 0; list && st == VIBEOS_STATUS_SUCCESS; at += rd32_at(list, at)) {
        n[KIND_PROCESS] += (flags & SNAP_PROCESS) != 0u;
        n[KIND_THREAD] += (flags & SNAP_THREAD) ? rd32_at(list, at + VIBEOS_NT_SPROC_THREADS) : 0u;
        if (rd32_at(list, at) == 0u) {
            break;
        }
    }
    if (st == VIBEOS_STATUS_SUCCESS) {
        st = snap_make(n, (flags & SNAP_INHERIT) != 0u, &h, &s);
    }
    if (st == VIBEOS_STATUS_SUCCESS) {
        uint8_t *b = (uint8_t *)s;
        process_t *p = (process_t *)(void *)(b + s->k[KIND_PROCESS].at);
        thread_t *t = (thread_t *)(void *)(b + s->k[KIND_THREAD].at);

        for (at = 0; list; at += rd32_at(list, at)) {
            if (flags & SNAP_PROCESS) {
                put_process(list + at, p++);
            }
            for (i = 0; (flags & SNAP_THREAD) && i < rd32_at(list, at + VIBEOS_NT_SPROC_THREADS); i++) {
                put_thread(list + at + VIBEOS_NT_SPROC_SIZE + i * VIBEOS_NT_STHREAD_SIZE, t++);
            }
            if (rd32_at(list, at) == 0u) {
                break;
            }
        }
        /* The other process may have loaded more since it was counted, or
         * ended: what is written is what the walk is told of. */
        if (n[KIND_MODULE] != 0u) {
            s->k[KIND_MODULE].count = modules(process, pid ? pid : me,
                                              (module_t *)(void *)(b + s->k[KIND_MODULE].at), n[KIND_MODULE]);
        }
        (void)NtUnmapViewOfSection(VIBEOS_NT_CURRENT_PROCESS, (uint64_t)(uintptr_t)s);
    }
    if (process != VIBEOS_NT_CURRENT_PROCESS && process != 0u) {
        (void)NtClose(process);
    }
    if (list) {
        (void)RtlFreeHeap(heap(), 0, list);
    }
    if (st != VIBEOS_STATUS_SUCCESS) {
        SetLastError(RtlNtStatusToDosError(st));
        return INVALID_H;
    }
    return h;
}

/* The next entry of a kind - the first with `first` - copied to `to`. */
static BOOL32 walk(uint64_t h, uint32_t kind, int first, void *to, uint32_t bytes) {
    uint64_t base = 0, view = 0;
    snap_t *s;
    BOOL32 r = 0;
    NTSTATUS_T st = NtMapViewOfSection(h, VIBEOS_NT_CURRENT_PROCESS, &base, 0, 0, 0, &view, 2u, 0, 4u);

    if (st != VIBEOS_STATUS_SUCCESS) {
        return refuse(RtlNtStatusToDosError(st));
    }
    s = (snap_t *)(uintptr_t)base;
    if (view < sizeof(*s) || s->magic != SNAP_MAGIC) {
        SetLastError(E_PARAMETER);
    } else {
        uint32_t i = first ? 0u : s->k[kind].next, k;

        if (i < s->k[kind].count) {
            const uint8_t *e = (const uint8_t *)s + s->k[kind].at + i * s->k[kind].each;

            for (k = 0; k < bytes; k++) {
                ((uint8_t *)to)[k] = e[k];
            }
            i++;
            r = 1;
        } else {
            SetLastError(E_NO_MORE_FILES);
        }
        s->k[kind].next = i;
    }
    (void)NtUnmapViewOfSection(VIBEOS_NT_CURRENT_PROCESS, base);
    return r;
}

static void narrow(const uint16_t *s, char *to, int32_t cap) {
    if (WideCharToMultiByte(0, 0, s, -1, to, cap, 0, 0) == 0) {
        to[cap - 1] = 0;   /* longer in the code page than its field: cut */
    }
}

static BOOL32 process_w(uint64_t h, int first, process_t *e) {
    return e->size < sizeof(*e) ? refuse(E_BUFFER) : walk(h, KIND_PROCESS, first, e, sizeof(*e));
}

static BOOL32 process_a(uint64_t h, int first, process_a_t *e) {
    process_t w;

    if (e->size < sizeof(*e)) {
        return refuse(E_BUFFER);
    }
    if (!walk(h, KIND_PROCESS, first, &w, sizeof(w))) {
        return 0;
    }
    e->usage = w.usage;
    e->pid = w.pid;
    e->heap = w.heap;
    e->module = w.module;
    e->threads = w.threads;
    e->parent = w.parent;
    e->priority = w.priority;
    e->flags = w.flags;
    narrow(w.exe, e->exe, sizeof(e->exe));
    return 1;
}

static BOOL32 module_w(uint64_t h, int first, module_t *e) {
    return e->size < sizeof(*e) ? refuse(E_BUFFER) : walk(h, KIND_MODULE, first, e, sizeof(*e));
}

static BOOL32 module_a(uint64_t h, int first, module_a_t *e) {
    module_t w;

    if (e->size < sizeof(*e)) {
        return refuse(E_BUFFER);
    }
    if (!walk(h, KIND_MODULE, first, &w, sizeof(w))) {
        return 0;
    }
    e->id = w.id;
    e->pid = w.pid;
    e->global_usage = w.global_usage;
    e->usage = w.usage;
    e->base = w.base;
    e->bytes = w.bytes;
    e->module = w.module;
    narrow(w.name, e->name, sizeof(e->name));
    narrow(w.path, e->path, sizeof(e->path));
    return 1;
}

BOOL32 Process32FirstW(uint64_t h, void *e) {
    return process_w(h, 1, (process_t *)e);
}

BOOL32 Process32NextW(uint64_t h, void *e) {
    return process_w(h, 0, (process_t *)e);
}

BOOL32 Process32First(uint64_t h, void *e) {
    return process_a(h, 1, (process_a_t *)e);
}

BOOL32 Process32Next(uint64_t h, void *e) {
    return process_a(h, 0, (process_a_t *)e);
}

BOOL32 Module32FirstW(uint64_t h, void *e) {
    return module_w(h, 1, (module_t *)e);
}

BOOL32 Module32NextW(uint64_t h, void *e) {
    return module_w(h, 0, (module_t *)e);
}

BOOL32 Module32First(uint64_t h, void *e) {
    return module_a(h, 1, (module_a_t *)e);
}

BOOL32 Module32Next(uint64_t h, void *e) {
    return module_a(h, 0, (module_a_t *)e);
}

BOOL32 Thread32First(uint64_t h, void *e) {
    return ((thread_t *)e)->size < sizeof(thread_t) ? refuse(E_BUFFER)
                                                    : walk(h, KIND_THREAD, 1, e, sizeof(thread_t));
}

BOOL32 Thread32Next(uint64_t h, void *e) {
    return ((thread_t *)e)->size < sizeof(thread_t) ? refuse(E_BUFFER)
                                                    : walk(h, KIND_THREAD, 0, e, sizeof(thread_t));
}
