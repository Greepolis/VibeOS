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
uint32_t GetFileAttributesW(const uint16_t *name);
uint32_t GetCurrentDirectoryW(uint32_t size, uint16_t *buf);
uint32_t GetLogicalDrives(void);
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

/* The volume a path is on: C:\\, by whichever of its names the path used. A path
 * need not exist; a drive must. A relative one is on the current directory's
 * volume, and so is a "\\??\\" path, which Win32 does not read as one. */
BOOL32 GetVolumePathNameW(const uint16_t *file, uint16_t *root, uint32_t cap) {
    uint32_t n = 0, pre = 0, i;
    uint16_t drive = 'C';

    if (!file || !file[0] || !root || cap == 0u) {
        return refuse(ERR_INVALID_PARAMETER);
    }
    if ((file[0] == '\\' || file[0] == '/') && (file[1] == '\\' || file[1] == '/')) {
        if ((file[2] != '?' && file[2] != '.') || file[3] != '\\' || !file[4] || file[5] != ':') {
            return refuse(ERR_INVALID_NAME);   /* no shares, and no volume by such a name */
        }
        pre = 4u;
    }
    if (file[pre] && file[pre + 1u] == ':') {
        drive = file[pre];
        if (drive != 'C' && drive != 'c') {
            return refuse(2u);   /* ERROR_FILE_NOT_FOUND */
        }
        if (pre == 0u) {
            drive = 'C';
        }
    }
    n = pre + 2u;
    if (cap < n + 1u) {
        return refuse(ERR_FILENAME_EXCED_RANGE);
    }
    for (i = 0; i < pre; i++) {
        root[i] = file[i];
    }
    root[pre] = drive;
    root[pre + 1u] = ':';
    if (cap > n + 1u) {
        root[n++] = '\\';      /* left out when only the drive fits */
    }
    root[n] = 0;
    return 1;
}

BOOL32 GetVolumePathNameA(const char *file, char *root, uint32_t cap) {
    uint16_t f[PATH_UNITS], w[PATH_UNITS];
    uint32_t i = 0;

    if (!file || !root) {
        return refuse(ERR_INVALID_PARAMETER);
    }
    if (!wide(file, f, PATH_UNITS) || !GetVolumePathNameW(f, w, cap < PATH_UNITS ? cap : PATH_UNITS)) {
        return 0;
    }
    do {
        root[i] = (char)w[i];
    } while (w[i++]);
    return 1;
}

/* The volumes there are, which is the one: the search's handle is no kernel
 * object, only a value FindNextVolume and FindVolumeClose know. */
#define VOLUME_SEARCH ((uint64_t)0x564F4C31u)

uint64_t FindFirstVolumeW(uint16_t *name, uint32_t cap) {
    static const uint16_t c_root[] = { 'C', ':', '\\', 0 };

    return GetVolumeNameForVolumeMountPointW(c_root, name, cap) ? VOLUME_SEARCH : INVALID_H;
}

uint64_t FindFirstVolumeA(char *name, uint32_t cap) {
    return GetVolumeNameForVolumeMountPointA("C:\\", name, cap) ? VOLUME_SEARCH : INVALID_H;
}

BOOL32 FindNextVolumeW(uint64_t h, uint16_t *name, uint32_t cap) {
    (void)name;
    (void)cap;
    return refuse(h == VOLUME_SEARCH ? 18u /* ERROR_NO_MORE_FILES */ : ERR_INVALID_HANDLE);
}

BOOL32 FindNextVolumeA(uint64_t h, char *name, uint32_t cap) {
    (void)name;
    return FindNextVolumeW(h, 0, cap);
}

BOOL32 FindVolumeClose(uint64_t h) {
    return h == VOLUME_SEARCH ? 1 : refuse(ERR_INVALID_HANDLE);
}

/* The drives' roots, each terminated and a terminator after the last: the
 * characters without that one, or what it takes if it does not fit. */
uint32_t GetLogicalDriveStringsW(uint32_t cap, uint16_t *buf) {
    uint32_t drives = GetLogicalDrives(), n = 0, i;

    for (i = 0; i < 26u; i++) {
        n += ((drives >> i) & 1u) * 4u;
    }
    if (cap < n + 1u || !buf) {
        return n + 1u;
    }
    n = 0;
    for (i = 0; i < 26u; i++) {
        if ((drives >> i) & 1u) {
            buf[n] = (uint16_t)('A' + i);
            buf[n + 1u] = ':';
            buf[n + 2u] = '\\';
            buf[n + 3u] = 0;
            n += 4u;
        }
    }
    buf[n] = 0;
    return n;
}

uint32_t GetLogicalDriveStringsA(uint32_t cap, char *buf) {
    uint16_t w[26u * 4u + 1u];
    uint32_t n = GetLogicalDriveStringsW(sizeof(w) / 2u, w), i;

    if (cap < n + 1u || !buf) {
        return n + 1u;
    }
    for (i = 0; i <= n; i++) {
        buf[i] = (char)w[i];
    }
    return n;
}

/* ---- byte ranges of a file ---------------------------------------------------------------- */

static uint64_t join(uint32_t low, uint32_t high) {
    return (uint64_t)high << 32 | low;
}

/* OVERLAPPED's Offset and OffsetHigh, together. */
BOOL32 LockFileEx(uint64_t h, uint32_t flags, uint32_t reserved, uint32_t low, uint32_t high, void *overlapped) {
    vibeos_nt_iosb_t iosb;
    uint64_t at, len = join(low, high);
    NTSTATUS_T st;

    if (reserved || !overlapped) {
        return refuse(ERR_INVALID_PARAMETER);
    }
    at = *(const uint64_t *)(const void *)((const uint8_t *)overlapped + 16);
    st = NtLockFile(h, 0, 0, 0, &iosb, &at, &len, 0, (flags & 1u) != 0u, (flags & 2u) != 0u);
    return (st & 0xC0000000u) != 0xC0000000u ? 1 : refuse(RtlNtStatusToDosError((vibeos_ntstatus_t)st));
}

/* Exclusive, and refused rather than waited for. */
BOOL32 LockFile(uint64_t h, uint32_t off_low, uint32_t off_high, uint32_t low, uint32_t high) {
    uint64_t overlapped[4] = { 0, 0, join(off_low, off_high), 0 };

    return LockFileEx(h, 3u, 0, low, high, overlapped);
}

BOOL32 UnlockFileEx(uint64_t h, uint32_t reserved, uint32_t low, uint32_t high, void *overlapped) {
    vibeos_nt_iosb_t iosb;
    uint64_t at, len = join(low, high);
    NTSTATUS_T st;

    if (reserved || !overlapped) {
        return refuse(ERR_INVALID_PARAMETER);
    }
    at = *(const uint64_t *)(const void *)((const uint8_t *)overlapped + 16);
    st = NtUnlockFile(h, &iosb, &at, &len, 0);
    return (st & 0xC0000000u) != 0xC0000000u ? 1 : refuse(RtlNtStatusToDosError((vibeos_ntstatus_t)st));
}

BOOL32 UnlockFile(uint64_t h, uint32_t off_low, uint32_t off_high, uint32_t low, uint32_t high) {
    uint64_t overlapped[4] = { 0, 0, join(off_low, off_high), 0 };

    return UnlockFileEx(h, 0, low, high, overlapped);
}

BOOL32 MoveFileExW(const uint16_t *from, const uint16_t *to, uint32_t flags);
BOOL32 GetModuleHandleExW(uint32_t flags, const uint16_t *name, uint64_t *module);

BOOL32 MoveFileExA(const char *from, const char *to, uint32_t flags) {
    uint16_t f[PATH_UNITS], t[PATH_UNITS];

    if (!from) {
        return refuse(ERR_INVALID_PARAMETER);
    }
    return wide(from, f, PATH_UNITS) && (!to || wide(to, t, PATH_UNITS)) && MoveFileExW(f, to ? t : 0, flags);
}

BOOL32 GetModuleHandleExA(uint32_t flags, const char *name, uint64_t *module) {
    uint16_t w[PATH_UNITS];

    if (!name || (flags & 4u)) {   /* an address, not a name */
        return GetModuleHandleExW(flags, (const uint16_t *)name, module);
    }
    if (!module) {
        return refuse(ERR_INVALID_PARAMETER);
    }
    if (!wide(name, w, PATH_UNITS)) {
        *module = 0;
        return refuse(126u);   /* ERROR_MOD_NOT_FOUND: no module has so long a name */
    }
    return GetModuleHandleExW(flags, w, module);
}

/* ---- interlocked lists: ntdll's (rtl/slist.c) --------------------------------------------- */

uint64_t *InterlockedPushEntrySList(volatile uint64_t *head, uint64_t *entry) {
    return RtlInterlockedPushEntrySList(head, entry);
}

uint64_t *InterlockedPushListSListEx(volatile uint64_t *head, uint64_t *first, uint64_t *last, uint32_t count) {
    return RtlInterlockedPushListSListEx(head, first, last, count);
}

uint64_t *InterlockedPopEntrySList(volatile uint64_t *head) {
    return RtlInterlockedPopEntrySList(head);
}

uint64_t *InterlockedFlushSList(volatile uint64_t *head) {
    return RtlInterlockedFlushSList(head);
}

uint16_t QueryDepthSList(const volatile uint64_t *head) {
    return RtlQueryDepthSList(head);
}

/* ---- resources: ntdll's (rtl/resource.c) --------------------------------------------------- */

static uint8_t *image_of(uint64_t module) {
    uint64_t peb = vibeos_nt_rd64(vibeos_nt_teb() + VIBEOS_TEB_PEB);

    return (uint8_t *)(uintptr_t)(module ? module : vibeos_nt_rd64(peb + VIBEOS_PEB_IMAGE_BASE));
}

/* A type or a name as the directory has it: a number, also one written "#12",
 * or a name in upper case, put into `up`. */
static BOOL32 resource_id(const uint16_t *s, uint16_t *up, uint64_t *id) {
    uint32_t i, n = 0;

    *id = (uint64_t)(uintptr_t)s;
    if (*id < 0x10000u) {
        return 1;
    }
    if (s[0] == '#') {
        for (i = 1; s[i] >= '0' && s[i] <= '9' && n < 0x10000u; i++) {
            n = n * 10u + (uint32_t)(s[i] - '0');
        }
        *id = n;
        return s[i] == 0 && i > 1u && n < 0x10000u ? 1 : refuse(ERR_INVALID_PARAMETER);
    }
    for (i = 0; s[i]; i++) {
        if (i + 1u == PATH_UNITS) {
            return refuse(1814u);   /* ERROR_RESOURCE_NAME_NOT_FOUND */
        }
        up[i] = RtlUpcaseUnicodeChar(s[i]);
    }
    up[i] = 0;
    *id = (uint64_t)(uintptr_t)up;
    return 1;
}

const void *FindResourceExW(uint64_t module, const uint16_t *type, const uint16_t *name, uint16_t lang) {
    uint16_t t[PATH_UNITS], n[PATH_UNITS];
    uint64_t info[3];
    const void *entry = 0;
    vibeos_ntstatus_t st;

    if (!resource_id(type, t, &info[0]) || !resource_id(name, n, &info[1])) {
        return 0;
    }
    info[2] = lang;
    st = LdrFindResource_U(image_of(module), info, 3u, &entry);
    if (st != 0) {
        SetLastError(RtlNtStatusToDosError(st));
        return 0;
    }
    return entry;
}

const void *FindResourceW(uint64_t module, const uint16_t *name, const uint16_t *type) {
    return FindResourceExW(module, type, name, 0);
}

const void *FindResourceExA(uint64_t module, const char *type, const char *name, uint16_t lang) {
    uint16_t t[PATH_UNITS], n[PATH_UNITS];
    int tn = (uintptr_t)type < 0x10000u, nn = (uintptr_t)name < 0x10000u;

    if ((!tn && !wide(type, t, PATH_UNITS)) || (!nn && !wide(name, n, PATH_UNITS))) {
        return 0;
    }
    return FindResourceExW(module, tn ? (const uint16_t *)(uintptr_t)type : t,
                           nn ? (const uint16_t *)(uintptr_t)name : n, lang);
}

const void *FindResourceA(uint64_t module, const char *name, const char *type) {
    return FindResourceExA(module, type, name, 0);
}

/* The bytes themselves: an image is mapped whole, so nothing is loaded or freed. */
void *LoadResource(uint64_t module, const void *entry) {
    void *data = 0;
    vibeos_ntstatus_t st;

    if (!entry) {
        return 0;
    }
    st = LdrAccessResource(image_of(module), entry, &data, 0);
    if (st != 0) {
        SetLastError(RtlNtStatusToDosError(st));
        return 0;
    }
    return data;
}

void *LockResource(void *data) {
    return data;
}

BOOL32 FreeResource(void *data) {
    (void)data;
    return 0;
}

uint32_t SizeofResource(uint64_t module, const void *entry) {
    uint32_t size = 0;
    vibeos_ntstatus_t st;

    if (!entry) {
        return 0;
    }
    st = LdrAccessResource(image_of(module), entry, 0, &size);
    if (st != 0) {
        SetLastError(RtlNtStatusToDosError(st));
        return 0;
    }
    return size;
}

/* MODULEINFO: where the module is, how large, and where it starts. Of this
 * process's modules only: nothing here reads another's list. */
BOOL32 K32GetModuleInformation(uint64_t process, uint64_t module, uint64_t *info, uint32_t cb) {
    uint8_t *base = image_of(module);
    const vibeos_image_nt_headers64_t *nt = RtlImageNtHeader(base);

    if (process != VIBEOS_NT_CURRENT_PROCESS || !nt) {
        return refuse(ERR_INVALID_HANDLE);
    }
    if (cb < 24u) {
        return refuse(ERR_INSUFFICIENT_BUFFER);
    }
    info[0] = (uint64_t)(uintptr_t)base;
    info[1] = nt->OptionalHeader.SizeOfImage;
    info[2] = nt->OptionalHeader.AddressOfEntryPoint
                  ? (uint64_t)(uintptr_t)base + nt->OptionalHeader.AddressOfEntryPoint
                  : 0u;
    return 1;
}

/* The whole environment replaced: every string a name, "=" and a value. */
BOOL32 SetEnvironmentStringsW(const uint16_t *block) {
    size_t n = 0, i;
    uint16_t *copy;
    void *old = 0;

    if (!block) {
        return refuse(ERR_INVALID_PARAMETER);
    }
    while (block[n]) {
        size_t eq = n;

        while (block[eq] && block[eq] != '=') {
            eq++;
        }
        if (eq == n || block[eq] == 0) {
            return refuse(ERR_INVALID_PARAMETER);
        }
        for (n = eq; block[n]; n++) {
        }
        n++;
    }
    copy = RtlAllocateHeap((void *)(uintptr_t)GetProcessHeap(), 0, (n + 2u) * 2u);
    if (!copy) {
        return refuse(ERR_NOT_ENOUGH_MEMORY);
    }
    for (i = 0; i < n; i++) {
        copy[i] = block[i];
    }
    copy[n] = copy[n + 1u] = 0;
    RtlSetCurrentEnvironment(copy, &old);
    (void)RtlDestroyEnvironment(old);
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
    static const uint16_t c_root[] = { 'C', ':', '\\', 0 };
    uint32_t a[16], n = 0, i, pre = 0;
    const uint16_t *type = (const uint16_t *)(const void *)(a + 3);

    while (root && root[n]) {
        n++;
    }
    if (n >= 4u && root[0] == '\\' && root[1] == '\\' && (root[2] == '?' || root[2] == '.') && root[3] == '\\') {
        pre = 4u;
    }
    if (n == 2u && root[1] == ':' && GetCurrentDirectoryW(0, 0) == 4u) {
        root = c_root;   /* the drive's directory, which is its root */
    } else if (n && root[n - 1u] != '\\' && root[n - 1u] != '/') {
        return refuse(ERR_INVALID_NAME);
    } else if (n - pre > 3u && root[pre + 1u] == ':') {
        return refuse(144u);   /* ERROR_DIR_NOT_ROOT */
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

/* ---- watching a directory (WO-118) ------------------------------------------------------- */

static BOOL32 refuse_status(NTSTATUS_T st) {
    return refuse(RtlNtStatusToDosError((vibeos_ntstatus_t)st));
}

/* The caller's completion routine, from the APC the kernel queues: a status
 * block for a Win32 error, a count and the OVERLAPPED it is the start of. */
static void change_done(void *routine, vibeos_nt_iosb_t *iosb, uint32_t zero) {
    (void)zero;
    ((void (*)(uint32_t, uint32_t, void *))routine)(RtlNtStatusToDosError((vibeos_ntstatus_t)(uint32_t)iosb->status),
                                                    (uint32_t)iosb->information, iosb);
}

BOOL32 ReadDirectoryChangesW(uint64_t dir, void *buf, uint32_t len, BOOL32 subtree, uint32_t filter,
                             uint32_t *got, void *overlapped, void *routine) {
    vibeos_nt_iosb_t own = { VIBEOS_STATUS_PENDING, 0 }, *iosb = overlapped ? (vibeos_nt_iosb_t *)overlapped : &own;
    const uint64_t event = overlapped && !routine ? ((const uint64_t *)overlapped)[3] & ~1ull : 0u;
    NTSTATUS_T st;

    iosb->status = VIBEOS_STATUS_PENDING;
    st = NtNotifyChangeDirectoryFile(dir, event, routine ? (void *)change_done : 0,
                                     routine ? routine
                                     : overlapped && !(((const uint64_t *)overlapped)[3] & 1u) ? overlapped : 0, iosb, buf, len, filter,
                                     subtree != 0);
    if (st == VIBEOS_STATUS_PENDING && !overlapped) {
        do {
            st = NtWaitForSingleObject(dir, 0, 0);
        } while ((*(volatile uint64_t *)&own.status & 0xFFFFFFFFu) == VIBEOS_STATUS_PENDING && st == 0u);
        if (st != 0u) {
            vibeos_nt_iosb_t none;

            (void)NtCancelIoFile(dir, &none);   /* `own` is this call's, and must not be written after it */
        } else {
            st = (NTSTATUS_T)(uint32_t)own.status;
        }
        if (got) {
            *got = (uint32_t)own.information;
        }
    }
    return (st & 0xC0000000u) == 0xC0000000u ? refuse_status(st) : 1;
}

/* The older way, which says that something changed and not what: a handle on
 * the directory, signalled. */
static vibeos_nt_iosb_t g_change_iosb;   /* nobody reads it, and it must outlive the call */

uint64_t FindFirstChangeNotificationW(const uint16_t *path, BOOL32 subtree, uint32_t filter) {
    uint32_t attributes;
    uint64_t h = CreateFileW(path, 0x80000000u /* GENERIC_READ */, 7u, 0, 3u /* OPEN_EXISTING */,
                             0x42000000u /* BACKUP_SEMANTICS | OVERLAPPED */, 0);
    NTSTATUS_T st;

    if (h == INVALID_H) {
        return h;
    }
    attributes = GetFileAttributesW(path);
    if (attributes != 0xFFFFFFFFu && !(attributes & 0x10u)) {
        (void)CloseHandle(h);
        SetLastError(267u);   /* ERROR_DIRECTORY */
        return INVALID_H;
    }
    st = NtNotifyChangeDirectoryFile(h, 0, 0, 0, &g_change_iosb, 0, 0, filter, subtree != 0);
    if ((st & 0xC0000000u) == 0xC0000000u) {
        (void)CloseHandle(h);
        (void)refuse_status(st);
        return INVALID_H;
    }
    return h;
}

uint64_t FindFirstChangeNotificationA(const char *path, BOOL32 subtree, uint32_t filter) {
    uint16_t w[PATH_UNITS];

    if (path && !wide(path, w, PATH_UNITS)) {
        return INVALID_H;
    }
    return FindFirstChangeNotificationW(path ? w : 0, subtree, filter);
}

BOOL32 FindNextChangeNotification(uint64_t h) {
    /* The filter is the first call's, whatever is said here. */
    NTSTATUS_T st = NtNotifyChangeDirectoryFile(h, 0, 0, 0, &g_change_iosb, 0, 0, 8u, 0);

    return (st & 0xC0000000u) == 0xC0000000u ? refuse_status(st) : 1;
}

BOOL32 FindCloseChangeNotification(uint64_t h) {
    return CloseHandle(h);
}

/* What the status block of a transfer says. A read or a write was over when its
 * call returned; a watched directory's may not be. */
BOOL32 GetOverlappedResult(uint64_t h, void *overlapped, uint32_t *moved, BOOL32 wait) {
    const vibeos_nt_iosb_t *iosb = (const vibeos_nt_iosb_t *)overlapped;

    while ((*(const volatile uint64_t *)&iosb->status & 0xFFFFFFFFu) == VIBEOS_STATUS_PENDING) {
        const uint64_t event = ((const uint64_t *)overlapped)[3] & ~1ull;

        if (!wait) {
            return refuse(996u);   /* ERROR_IO_INCOMPLETE */
        }
        if (NtWaitForSingleObject(event ? event : h, 0, 0) != 0u) {
            return refuse(ERR_INVALID_HANDLE);
        }
    }
    *moved = (uint32_t)iosb->information;
    return (iosb->status & 0xC0000000u) != 0xC0000000u
               ? 1 : refuse(RtlNtStatusToDosError((vibeos_ntstatus_t)(uint32_t)iosb->status));
}

/* Of what may be pending, a watched directory's is all there is. */
BOOL32 CancelIo(uint64_t h) {
    vibeos_nt_iosb_t iosb;
    NTSTATUS_T st = NtCancelIoFile(h, &iosb);

    return (st & 0xC0000000u) == 0xC0000000u ? refuse_status(st) : 1;
}

BOOL32 CancelIoEx(uint64_t h, void *overlapped) {
    vibeos_nt_iosb_t iosb;
    NTSTATUS_T st = NtCancelIoFileEx(h, (vibeos_nt_iosb_t *)overlapped, &iosb);

    return (st & 0xC0000000u) == 0xC0000000u ? refuse_status(st) : 1;
}
