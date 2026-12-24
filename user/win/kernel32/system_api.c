/* SPDX-License-Identifier: GPL-3.0-or-later */
/* kernel32's heaps, memory and volumes: the functions Wine's heap, drive, path
 * and time tests stopped at (WO-069 and what followed WO-060 to WO-074). The
 * heaps are ntdll's (rtl/heap.c); the numbers are the kernel's. */

#pragma GCC optimize("no-tree-loop-distribute-patterns")

#include "vibeos_ntdll.h"

typedef int32_t BOOL32;

#define ERR_PATH_NOT_FOUND 3u
#define ERR_INVALID_HANDLE 6u
#define ERR_NOT_ENOUGH_MEMORY 8u
#define ERR_INVALID_PARAMETER 87u
#define ERR_BUFFER_OVERFLOW 111u
#define ERR_INSUFFICIENT_BUFFER 122u
#define ERR_INVALID_NAME 123u
#define ERR_FILENAME_EXCED_RANGE 206u
#define ERR_MORE_DATA 234u
#define ERR_NOT_LOCKED 158u
#define INVALID_H ((uint64_t)-1)
#define PATH_UNITS 260u

void SetLastError(uint32_t e);
BOOL32 CloseHandle(uint64_t h);
uint64_t CreateFileW(const uint16_t *name, uint32_t access, uint32_t share, const void *sa,
                     uint32_t disposition, uint32_t flags, uint64_t template_file);
BOOL32 CopyFileExW(const uint16_t *from, const uint16_t *to, void *progress, void *data, const BOOL32 *cancel,
                   uint32_t flags);
uint32_t SearchPathW(const uint16_t *path, const uint16_t *file, const uint16_t *ext, uint32_t size,
                     uint16_t *buf, uint16_t **part);
uint32_t GetFileType(uint64_t h);
BOOL32 FileTimeToSystemTime(const int64_t *ft, void *st);
uint64_t GetProcessHeap(void);
uint32_t ExpandEnvironmentStringsW(const uint16_t *src, uint16_t *dst, uint32_t size);

static BOOL32 refuse(uint32_t e) {
    SetLastError(e);
    return 0;
}

/* `s` in UTF-16, or 0 with the error if it is longer than a path. */
static int wide(const char *s, uint16_t *out, uint32_t cap) {
    uint32_t i;

    for (i = 0; i < cap; i++) {
        unsigned char one[1] = { (unsigned char)s[i] }, *p = one;

        out[i] = RtlAnsiCharToUnicodeChar(&p);
        if (s[i] == 0) {
            return 1;
        }
    }
    return refuse(ERR_FILENAME_EXCED_RANGE);
}

/* ---- heaps ------------------------------------------------------------------------- */

uint64_t HeapCreate(uint32_t flags, size_t initial, size_t maximum) {
    void *h = RtlCreateHeap(flags, 0, maximum, initial, 0, 0);

    if (!h) {
        SetLastError(ERR_NOT_ENOUGH_MEMORY);
    }
    return (uint64_t)(uintptr_t)h;
}

BOOL32 HeapDestroy(uint64_t heap) {
    return RtlDestroyHeap((void *)(uintptr_t)heap) == 0 ? 1 : refuse(ERR_INVALID_HANDLE);
}

BOOL32 HeapLock(uint64_t heap) {
    return RtlLockHeap((void *)(uintptr_t)heap) ? 1 : refuse(ERR_INVALID_HANDLE);
}

BOOL32 HeapUnlock(uint64_t heap) {
    return RtlUnlockHeap((void *)(uintptr_t)heap) ? 1 : refuse(ERR_NOT_LOCKED);
}

BOOL32 HeapValidate(uint64_t heap, uint32_t flags, const void *p) {
    return RtlValidateHeap((void *)(uintptr_t)heap, flags, p) ? 1 : 0;
}

uint32_t GetProcessHeaps(uint32_t count, uint64_t *heaps) {
    return RtlGetProcessHeaps(count, (void **)heaps);
}

/* HeapCompatibilityInformation: 0, a heap without the front ends 1 and 2 name;
 * neither exists here, and a heap that cannot have one is refused it with
 * ERROR_GEN_FAILURE. */
BOOL32 HeapQueryInformation(uint64_t heap, uint32_t cls, void *buf, size_t len, size_t *need) {
    if (cls != 0u) {
        return refuse(ERR_INVALID_PARAMETER);
    }
    if (len < sizeof(uint32_t) || !buf) {
        if (need) {
            *need = sizeof(uint32_t);
        }
        return refuse(ERR_INSUFFICIENT_BUFFER);
    }
    if (!RtlLockHeap((void *)(uintptr_t)heap)) {
        return refuse(998u);   /* ERROR_NOACCESS */
    }
    (void)RtlUnlockHeap((void *)(uintptr_t)heap);
    *(uint32_t *)buf = 0;
    if (need) {
        *need = sizeof(uint32_t);
    }
    return 1;
}

/* HeapEnableTerminationOnCorruption (1) is taken: a corrupt block is refused
 * by every call that is given it, whether asked for or not. */
BOOL32 HeapSetInformation(uint64_t heap, uint32_t cls, void *buf, size_t len) {
    (void)heap;
    if (cls == 1u) {
        return 1;
    }
    if (cls != 0u || !buf || len < sizeof(uint32_t)) {
        return refuse(ERR_INVALID_PARAMETER);
    }
    return *(const uint32_t *)buf == 0u ? 1 : refuse(31u);   /* ERROR_GEN_FAILURE */
}

/* PROCESS_HEAP_ENTRY: RtlWalkHeap's entry with a 32-bit size and other flags. */
typedef struct {
    void *data;
    uint32_t bytes;
    uint8_t overhead, region_index;
    uint16_t flags;
    union {
        struct {
            void *mem;
            uint32_t reserved[3];
        } block;
        struct {
            uint32_t committed, uncommitted;
            void *first, *last;
        } region;
    } u;
} heap_entry_t;

_Static_assert(sizeof(heap_entry_t) == 40, "PROCESS_HEAP_ENTRY is 40 bytes on x64");

BOOL32 HeapWalk(uint64_t heap, heap_entry_t *e) {
    vibeos_heap_entry_t r;
    NTSTATUS_T st;

    if (!e) {
        return refuse(ERR_INVALID_PARAMETER);
    }
    r.data = e->data;
    r.flags = (e->flags & 1u) ? VIBEOS_HEAP_ENTRY_REGION : 0u;
    st = (NTSTATUS_T)RtlWalkHeap((void *)(uintptr_t)heap, &r);
    if (st != 0) {
        return refuse(RtlNtStatusToDosError((vibeos_ntstatus_t)st));   /* ERROR_NO_MORE_ITEMS at the end */
    }
    e->data = r.data;
    e->bytes = (uint32_t)r.bytes;
    e->overhead = r.overhead;
    e->region_index = r.region_index;
    if (r.flags & VIBEOS_HEAP_ENTRY_REGION) {
        e->flags = 1u;   /* PROCESS_HEAP_REGION */
        e->u.region.committed = r.u.region.committed;
        e->u.region.uncommitted = r.u.region.uncommitted;
        e->u.region.first = r.u.region.first;
        e->u.region.last = r.u.region.last;
    } else {
        e->flags = (r.flags & VIBEOS_HEAP_ENTRY_BUSY) ? 4u : 0u;   /* PROCESS_HEAP_ENTRY_BUSY */
        e->u.block.mem = 0;
        e->u.block.reserved[0] = e->u.block.reserved[1] = e->u.block.reserved[2] = 0;
    }
    return 1;
}

/* A Local or Global block is a fixed one here (WO-037): its handle is its
 * address, and it has no flags and no lock count. */
void *LocalHandle(const void *p) {
    if (RtlSizeHeap((void *)(uintptr_t)GetProcessHeap(), 0, p) == (size_t)-1) {
        SetLastError(ERR_INVALID_HANDLE);
        return 0;
    }
    return (void *)(uintptr_t)p;
}

uint32_t LocalFlags(const void *h) {
    return LocalHandle(h) ? 0u : 0x8000u;   /* LMEM_INVALID_HANDLE */
}

void *GlobalHandle(const void *p) { return LocalHandle(p); }
uint32_t GlobalFlags(const void *h) { return LocalFlags(h); }

/* ---- memory -------------------------------------------------------------------------- */

typedef struct {
    uint32_t length, load;
    uint64_t physical, physical_free, page_file, page_file_free, address, address_free, extended_free;
} memory_status_t;

/* The page file's numbers are the memory's: what a program may commit here is
 * what the machine has, swap not counted. The address space is reported whole;
 * how much of it this program has taken is not counted. */
BOOL32 GlobalMemoryStatusEx(memory_status_t *m) {
    vibeos_nt_system_basic_t sbi;
    uint8_t perf[VIBEOS_NT_SYSTEM_PERFORMANCE_SIZE];
    uint32_t got = 0, avail;

    if (!m || m->length != sizeof(*m)) {
        return refuse(ERR_INVALID_PARAMETER);
    }
    if (NtQuerySystemInformation(VIBEOS_NT_SYSTEM_BASIC_INFORMATION, &sbi, sizeof(sbi), &got) != 0 ||
        NtQuerySystemInformation(VIBEOS_NT_SYSTEM_PERFORMANCE_INFORMATION, perf, sizeof(perf), &got) != 0) {
        return refuse(ERR_INVALID_PARAMETER);
    }
    avail = *(const uint32_t *)(const void *)(perf + VIBEOS_NT_SPI_AVAILABLE_PAGES);
    m->physical = m->page_file = (uint64_t)sbi.physical_pages * sbi.page_size;
    m->physical_free = m->page_file_free = (uint64_t)avail * sbi.page_size;
    m->load = sbi.physical_pages ? (uint32_t)(100ull * (sbi.physical_pages - avail) / sbi.physical_pages) : 0u;
    m->address = m->address_free = sbi.maximum_user_address - sbi.minimum_user_address + 1u;
    m->extended_free = 0;
    return 1;
}

/* MEMORYSTATUS: the same without the last, its length written and not read. */
void GlobalMemoryStatus(void *out) {
    memory_status_t m;
    uint64_t *w = (uint64_t *)out;

    m.length = sizeof(m);
    if (!GlobalMemoryStatusEx(&m)) {
        return;
    }
    w[0] = 56u | ((uint64_t)m.load << 32);
    w[1] = m.physical;
    w[2] = m.physical_free;
    w[3] = m.page_file;
    w[4] = m.page_file_free;
    w[5] = m.address;
    w[6] = m.address_free;
}

/* ---- the time and the name ------------------------------------------------------------- */

void GetSystemTime(void *st) {
    int64_t now = 0;

    (void)NtQuerySystemTime(&now);
    (void)FileTimeToSystemTime(&now, st);
}

/* The name uname gives, as Windows spells one. */
static const char g_computer[] = "VIBEOS";

BOOL32 GetComputerNameW(uint16_t *buf, uint32_t *size) {
    uint32_t i;

    if (!size) {
        return refuse(ERR_INVALID_PARAMETER);
    }
    if (!buf || *size < sizeof(g_computer)) {
        *size = sizeof(g_computer);
        return refuse(ERR_BUFFER_OVERFLOW);
    }
    for (i = 0; i < sizeof(g_computer); i++) {
        buf[i] = (uint16_t)g_computer[i];
    }
    *size = sizeof(g_computer) - 1u;
    return 1;
}

BOOL32 GetComputerNameA(char *buf, uint32_t *size) {
    uint16_t w[sizeof(g_computer)];
    uint32_t i;

    if (!GetComputerNameW(buf ? w : 0, size)) {
        return 0;
    }
    for (i = 0; i <= *size; i++) {
        buf[i] = (char)w[i];
    }
    return 1;
}

/* COMPUTER_NAME_FORMAT: the NetBIOS name, the host's, its domain - there is
 * none - and the two together; the last four ask the same of the machine
 * rather than of a cluster. */
BOOL32 GetComputerNameExW(uint32_t format, uint16_t *buf, uint32_t *size) {
    static const char host[] = "vibeos";
    const char *s = format > 7u ? 0 : (format & 3u) == 0u ? g_computer : (format & 3u) == 2u ? "" : host;
    uint32_t n = 0, i;

    if (!s || !size) {
        return refuse(ERR_INVALID_PARAMETER);
    }
    while (s[n]) {
        n++;
    }
    if (!buf || *size <= n) {
        *size = n + 1u;
        return refuse(ERR_MORE_DATA);
    }
    for (i = 0; i <= n; i++) {
        buf[i] = (uint16_t)s[i];
    }
    *size = n;
    return 1;
}

BOOL32 GetComputerNameExA(uint32_t format, char *buf, uint32_t *size) {
    uint16_t w[sizeof(g_computer)];
    uint32_t i;

    if (!GetComputerNameExW(format, buf ? w : 0, size)) {
        return 0;
    }
    for (i = 0; i <= *size; i++) {
        buf[i] = (char)w[i];
    }
    return 1;
}

/* Through the wide one: the count includes the terminator, and is what is
 * needed when it did not fit - of which nothing is then written. */
uint32_t ExpandEnvironmentStringsA(const char *src, char *dst, uint32_t size) {
    uint32_t cap = 2048, n, i, len = 0;
    uint16_t *w, *out;
    void *heap = (void *)(uintptr_t)GetProcessHeap();

    while (src && src[len]) {
        len++;
    }
    w = RtlAllocateHeap(heap, 0, (len + 1u) * 2u);
    out = RtlAllocateHeap(heap, 0, cap * 2u);
    if (!w || !out) {
        (void)RtlFreeHeap(heap, 0, w);
        (void)RtlFreeHeap(heap, 0, out);
        return (uint32_t)refuse(ERR_NOT_ENOUGH_MEMORY);
    }
    for (i = 0; i < len; i++) {
        unsigned char one[1] = { (unsigned char)src[i] }, *p = one;

        w[i] = RtlAnsiCharToUnicodeChar(&p);
    }
    w[len] = 0;
    n = ExpandEnvironmentStringsW(w, out, cap);
    if (n > cap) {
        (void)RtlFreeHeap(heap, 0, out);
        cap = n;
        out = RtlAllocateHeap(heap, 0, cap * 2u);
        n = out ? ExpandEnvironmentStringsW(w, out, cap) : 0u;
    }
    if (n && dst && size >= n) {
        vibeos_ustring_t u;
        vibeos_astring_t a;

        for (i = 0; i < n; i++) {   /* a character at a time: a string's length is sixteen bits */
            u.Buffer = out + i;
            u.Length = u.MaximumLength = 2;
            a.Buffer = 0;
            dst[i] = '?';
            if (RtlUnicodeStringToAnsiString(&a, &u, 1) == 0) {
                dst[i] = a.Buffer[0];
                RtlFreeAnsiString(&a);
            }
        }
    }
    (void)RtlFreeHeap(heap, 0, out);
    (void)RtlFreeHeap(heap, 0, w);
    return n;
}

/* ---- volumes ------------------------------------------------------------------------- */

/* A volume information class of the volume `dir` is on; null is the current one. */
static BOOL32 volume_query(const uint16_t *dir, uint32_t cls, void *buf, uint32_t len) {
    static const uint16_t here[2] = { '.', 0 };
    vibeos_nt_iosb_t iosb;
    NTSTATUS_T st;
    uint64_t h;

    if (dir && !dir[0]) {
        return refuse(ERR_PATH_NOT_FOUND);
    }
    /* No access but to its attributes, and FILE_FLAG_BACKUP_SEMANTICS: a directory. */
    h = CreateFileW(dir ? dir : here, 0, 7u, 0, 3u, 0x02000000u, 0);
    if (h == INVALID_H) {
        return 0;
    }
    st = NtQueryVolumeInformationFile(h, &iosb, buf, len, cls);
    (void)CloseHandle(h);
    return (st & 0xC0000000u) != 0xC0000000u ? 1 : refuse(RtlNtStatusToDosError((vibeos_ntstatus_t)st));
}

typedef struct {
    uint64_t total, avail;
    uint32_t sectors, bytes;
} fs_size_t;

static uint32_t clip(uint64_t v) {
    return v > 0xFFFFFFFFull ? 0xFFFFFFFFu : (uint32_t)v;
}

BOOL32 GetDiskFreeSpaceW(const uint16_t *root, uint32_t *sectors, uint32_t *bytes, uint32_t *avail,
                         uint32_t *total) {
    fs_size_t s;

    if (!volume_query(root, 3u, &s, sizeof(s))) {
        return 0;
    }
    if (sectors) {
        *sectors = s.sectors;
    }
    if (bytes) {
        *bytes = s.bytes;
    }
    if (avail) {
        *avail = clip(s.avail);
    }
    if (total) {
        *total = clip(s.total);
    }
    return 1;
}

BOOL32 GetDiskFreeSpaceA(const char *root, uint32_t *sectors, uint32_t *bytes, uint32_t *avail, uint32_t *total) {
    uint16_t w[PATH_UNITS];

    return (!root || wide(root, w, PATH_UNITS)) && GetDiskFreeSpaceW(root ? w : 0, sectors, bytes, avail, total);
}

/* The volume's own name for its root, C:\\. No other directory is a volume's. */
BOOL32 GetVolumeNameForVolumeMountPointW(const uint16_t *mount, uint16_t *name, uint32_t cap) {
    static const char own[] = "\\\\?\\" VIBEOS_NT_VOLUME_NAME "\\";
    uint32_t n = 0, i;

    if (!mount || !name || cap == 0u) {
        return refuse(ERR_INVALID_PARAMETER);
    }
    while (mount[n]) {
        n++;
    }
    if (n == 0u || mount[n - 1u] != '\\') {
        return refuse(ERR_INVALID_NAME);
    }
    if (n != 3u || mount[1] != ':') {
        return refuse(4390u);   /* ERROR_NOT_A_REPARSE_POINT */
    }
    if (mount[0] != 'C' && mount[0] != 'c') {
        return refuse(2u);      /* ERROR_FILE_NOT_FOUND */
    }
    if (cap < sizeof(own)) {
        return refuse(ERR_FILENAME_EXCED_RANGE);
    }
    for (i = 0; i < sizeof(own); i++) {
        name[i] = (uint16_t)(uint8_t)own[i];
    }
    return 1;
}

BOOL32 GetVolumeNameForVolumeMountPointA(const char *mount, char *name, uint32_t cap) {
    uint16_t m[PATH_UNITS], w[PATH_UNITS];
    uint32_t i = 0;

    if (!mount || !name) {
        return refuse(ERR_INVALID_PARAMETER);
    }
    if (!wide(mount, m, PATH_UNITS) || !GetVolumeNameForVolumeMountPointW(m, w, cap < PATH_UNITS ? cap : PATH_UNITS)) {
        return 0;
    }
    do {
        name[i] = (char)w[i];
    } while (w[i++]);
    return 1;
}

/* What this caller may have, and what is free: the same, there being no quota. */
BOOL32 GetDiskFreeSpaceExW(const uint16_t *dir, uint64_t *avail, uint64_t *total, uint64_t *free_bytes) {
    fs_size_t s;
    uint64_t unit;

    if (!volume_query(dir, 3u, &s, sizeof(s))) {
        return 0;
    }
    unit = (uint64_t)s.sectors * s.bytes;
    if (avail) {
        *avail = s.avail * unit;
    }
    if (total) {
        *total = s.total * unit;
    }
    if (free_bytes) {
        *free_bytes = s.avail * unit;
    }
    return 1;
}

BOOL32 GetDiskFreeSpaceExA(const char *dir, uint64_t *avail, uint64_t *total, uint64_t *free_bytes) {
    uint16_t w[PATH_UNITS];

    return (!dir || wide(dir, w, PATH_UNITS)) && GetDiskFreeSpaceExW(dir ? w : 0, avail, total, free_bytes);
}

/* A volume here has no label and no serial number, and says neither. */
BOOL32 GetVolumeInformationW(const uint16_t *root, uint16_t *name, uint32_t nsize, uint32_t *serial,
                             uint32_t *maxlen, uint32_t *flags, uint16_t *fs, uint32_t fsize) {
    uint32_t a[16], n = 0, i;
    const uint16_t *type = (const uint16_t *)(const void *)(a + 3);

    while (root && root[n]) {
        n++;
    }
    if (root && n && root[n - 1u] != '\\' && root[n - 1u] != '/') {
        return refuse(ERR_INVALID_NAME);
    }
    for (i = 0; i < 16u; i++) {
        a[i] = 0;
    }
    if (!volume_query(root, 5u, a, sizeof(a))) {
        return 0;
    }
    if (name && nsize) {
        name[0] = 0;
    }
    if (serial) {
        *serial = 0;
    }
    if (maxlen) {
        *maxlen = a[1];
    }
    if (flags) {
        *flags = a[0];
    }
    if (fs) {
        n = a[2] / 2u;
        if (fsize <= n) {
            return refuse(ERR_MORE_DATA);
        }
        for (i = 0; i < n; i++) {
            fs[i] = type[i];
        }
        fs[n] = 0;
    }
    return 1;
}

BOOL32 GetVolumeInformationA(const char *root, char *name, uint32_t nsize, uint32_t *serial, uint32_t *maxlen,
                             uint32_t *flags, char *fs, uint32_t fsize) {
    uint16_t w[PATH_UNITS], type[32];
    uint32_t i;

    if (root && !wide(root, w, PATH_UNITS)) {
        return 0;
    }
    if (!GetVolumeInformationW(root ? w : 0, 0, 0, serial, maxlen, flags, type, 32u)) {
        return 0;
    }
    if (name && nsize) {
        name[0] = 0;
    }
    if (fs) {
        for (i = 0; type[i]; i++) {
        }
        if (fsize <= i) {
            return refuse(ERR_MORE_DATA);
        }
        do {
            fs[i] = (char)type[i];
        } while (i-- > 0u);
    }
    return 1;
}

BOOL32 CopyFileExA(const char *from, const char *to, void *progress, void *data, const BOOL32 *cancel,
                   uint32_t flags) {
    uint16_t f[PATH_UNITS], t[PATH_UNITS];

    if (!from || !to) {
        return refuse(ERR_PATH_NOT_FOUND);
    }
    return wide(from, f, PATH_UNITS) && wide(to, t, PATH_UNITS) &&
           CopyFileExW(f, t, progress, data, cancel, flags);
}

BOOL32 CopyFileA(const char *from, const char *to, BOOL32 fail_if_exists) {
    return CopyFileExA(from, to, 0, 0, 0, fail_if_exists ? 1u : 0u);
}

uint32_t SearchPathA(const char *path, const char *file, const char *ext, uint32_t size, char *buf, char **part) {
    uint16_t f[PATH_UNITS], e[64], out[PATH_UNITS], *p = 0, *wpart = 0;
    uint32_t n = 0, i;

    if (!file) {
        return (uint32_t)refuse(ERR_INVALID_PARAMETER);
    }
    if (!wide(file, f, PATH_UNITS) || (ext && !wide(ext, e, 64u))) {
        return 0;
    }
    if (path) {   /* a list, which may be longer than a path */
        while (path[n]) {
            n++;
        }
        p = RtlAllocateHeap((void *)(uintptr_t)GetProcessHeap(), 0, (n + 1u) * 2u);
        if (!p) {
            return (uint32_t)refuse(ERR_NOT_ENOUGH_MEMORY);
        }
        (void)wide(path, p, n + 1u);
    }
    n = SearchPathW(p, f, ext ? e : 0, PATH_UNITS, out, &wpart);
    if (p) {
        (void)RtlFreeHeap((void *)(uintptr_t)GetProcessHeap(), 0, p);
    }
    if (n == 0u || n >= PATH_UNITS) {
        return n;
    }
    if (size <= n) {
        return n + 1u;   /* what it takes, terminator included */
    }
    for (i = 0; i <= n; i++) {
        buf[i] = (char)out[i];
    }
    if (part) {
        *part = wpart ? buf + (wpart - out) : 0;
    }
    return n;
}

/* ---- watching a directory ---------------------------------------------------------------
 * Nothing tells a Windows program of a change yet (WO-118). A file system that
 * cannot is refused so by Windows too, and a program that watches falls back to
 * looking - as FinalCommander does, which ended here when the call was missing
 * and it could, at last, open the directory. */

BOOL32 ReadDirectoryChangesW(uint64_t dir, void *buf, uint32_t len, BOOL32 subtree, uint32_t filter,
                             uint32_t *got, void *overlapped, void *routine) {
    (void)dir;
    (void)buf;
    (void)len;
    (void)subtree;
    (void)filter;
    (void)got;
    (void)overlapped;
    (void)routine;
    return refuse(1u);   /* ERROR_INVALID_FUNCTION */
}

/* Every read and write has ended by the time its call returns: there is never
 * one to cancel, only a handle to be wrong about. */
BOOL32 CancelIo(uint64_t h) {
    SetLastError(0);
    if (GetFileType(h) == 0u) {
        return refuse(ERR_INVALID_HANDLE);
    }
    return 1;
}
