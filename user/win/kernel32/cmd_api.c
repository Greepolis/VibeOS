/* SPDX-License-Identifier: GPL-3.0-or-later */
/* What Wine's cmd.exe asks of kernel32 beyond what the conformance tests did
 * (docs/shell/s6.md step 4): the console, the environment block, dates and a few
 * file operations.
 *
 * The console here is a terminal that speaks UTF-8 and ANSI sequences, not a
 * Windows screen buffer, so these calls translate to it. There is no time zone
 * yet (local time is UTC) and one locale, en-US. What cannot be done yet fails
 * with a Windows error instead of pretending: symbolic links, volume labels. */

#pragma GCC optimize("no-tree-loop-distribute-patterns")

#include "vibeos_ntdll.h"

typedef int32_t BOOL32;

typedef struct {
    uint16_t year, month, weekday, day, hour, minute, second, ms;
} systime_t;

#define ERR_FILE_NOT_FOUND 2u
#define ERR_INVALID_HANDLE 6u
#define ERR_NOT_SUPPORTED 50u
#define ERR_INVALID_PARAMETER 87u
#define ERR_CALL_NOT_IMPLEMENTED 120u
#define ERR_INSUFFICIENT_BUFFER 122u
#define ERR_HANDLE_EOF 38u
#define INVALID_H ((uint64_t)-1)

void SetLastError(uint32_t e);
uint32_t WaitForSingleObjectEx(uint64_t h, uint32_t ms, BOOL32 alertable);
uint32_t GetFileType(uint64_t h);
uint64_t GetStdHandle(uint32_t which);
BOOL32 WriteFile(uint64_t h, const void *buf, uint32_t len, uint32_t *written, void *overlapped);
BOOL32 ReadFile(uint64_t h, void *buf, uint32_t len, uint32_t *got, void *overlapped);
BOOL32 CloseHandle(uint64_t h);
uint32_t GetLastError(void);
BOOL32 GetFileSizeEx(uint64_t h, int64_t *size);
BOOL32 GetFileTime(uint64_t h, int64_t *created, int64_t *accessed, int64_t *written);
BOOL32 SetFileTime(uint64_t h, const int64_t *created, const int64_t *accessed, const int64_t *written);
uint64_t CreateFileW(const uint16_t *name, uint32_t access, uint32_t share, const void *sa,
                     uint32_t disposition, uint32_t flags, uint64_t template_file);
BOOL32 MoveFileW(const uint16_t *from, const uint16_t *to);
BOOL32 DeleteFileW(const uint16_t *name);
uint32_t GetFileAttributesW(const uint16_t *name);
BOOL32 SetFileAttributesW(const uint16_t *name, uint32_t attributes);
uint32_t GetFullPathNameW(const uint16_t *name, uint32_t size, uint16_t *buf, uint16_t **file_part);
uint32_t GetEnvironmentVariableW(const uint16_t *name, uint16_t *buf, uint32_t size);
uint32_t GetSystemDirectoryW(uint16_t *buf, uint32_t size);
uint32_t GetWindowsDirectoryW(uint16_t *buf, uint32_t size);
uint32_t GetModuleFileNameW(uint64_t module, uint16_t *buf, uint32_t size);
BOOL32 FileTimeToSystemTime(const int64_t *ft, systime_t *st);
uint32_t GetACP(void);
int32_t WideCharToMultiByte(uint32_t cp, uint32_t flags, const uint16_t *s, int32_t n, char *out, int32_t cap,
                            const char *def, BOOL32 *used);

static uint32_t wl(const uint16_t *s) {
    uint32_t n = 0;

    while (s[n]) {
        n++;
    }
    return n;
}

static uint64_t params(void) {
    uint64_t peb = vibeos_nt_rd64(vibeos_nt_teb() + VIBEOS_TEB_PEB);

    return vibeos_nt_rd64(peb + VIBEOS_PEB_PROCESS_PARAMS);
}

static void *heap(void) {
    uint64_t peb = vibeos_nt_rd64(vibeos_nt_teb() + VIBEOS_TEB_PEB);

    return (void *)(uintptr_t)vibeos_nt_rd64(peb + VIBEOS_PEB_PROCESS_HEAP);
}

/* ---- strings ------------------------------------------------------------------ */

uint16_t *lstrcatW(uint16_t *d, const uint16_t *s) {
    uint32_t n = wl(d), i = 0;

    do {
        d[n + i] = s[i];
    } while (s[i++]);
    return d;
}

/* At most n units, the terminator included. */
uint16_t *lstrcpynW(uint16_t *d, const uint16_t *s, int n) {
    int i;

    if (n <= 0) {
        return d;
    }
    for (i = 0; i + 1 < n && s[i]; i++) {
        d[i] = s[i];
    }
    d[i] = 0;
    return d;
}

/* The same three in the ANSI code page, a byte at a time. */
char *lstrcpyA(char *d, const char *s) {
    uint32_t i = 0;

    do {
        d[i] = s[i];
    } while (s[i++]);
    return d;
}

char *lstrcatA(char *d, const char *s) {
    uint32_t n = 0;

    while (d[n]) {
        n++;
    }
    (void)lstrcpyA(d + n, s);
    return d;
}

char *lstrcpynA(char *d, const char *s, int n) {
    int i;

    if (n <= 0) {
        return d;
    }
    for (i = 0; i + 1 < n && s[i]; i++) {
        d[i] = s[i];
    }
    d[i] = 0;
    return d;
}

static uint16_t fold(uint16_t c) {
    return (c >= 'a' && c <= 'z') ? (uint16_t)(c - 32) : c;
}

/* CSTR_LESS_THAN 1, CSTR_EQUAL 2, CSTR_GREATER_THAN 3. By code unit: cmd compares
 * keywords and names for equality, which one locale cannot get wrong. */
int CompareStringW(uint32_t lcid, uint32_t flags, const uint16_t *a, int la, const uint16_t *b, int lb) {
    uint32_t na, nb, i;

    (void)lcid;
    if (!a || !b) {
        SetLastError(ERR_INVALID_PARAMETER);
        return 0;
    }
    na = la < 0 ? wl(a) : (uint32_t)la;
    nb = lb < 0 ? wl(b) : (uint32_t)lb;
    for (i = 0; i < na && i < nb; i++) {
        uint16_t x = (flags & 1u) ? fold(a[i]) : a[i], y = (flags & 1u) ? fold(b[i]) : b[i];

        if (x != y) {
            return x < y ? 1 : 3;
        }
    }
    return na == nb ? 2 : (na < nb ? 1 : 3);
}

/* ---- the environment and the process's start ------------------------------------ */

uint16_t *GetEnvironmentStringsW(void) {
    const uint16_t *e = (const uint16_t *)(uintptr_t)vibeos_nt_rd64(params() + VIBEOS_RUPP_ENVIRONMENT);
    size_t n = 0, i;
    uint16_t *copy;

    if (e) {
        while (e[n]) {
            n += wl(e + n) + 1u;
        }
    }
    copy = RtlAllocateHeap(heap(), 0, (n + 2u) * 2u);
    if (!copy) {
        return 0;
    }
    for (i = 0; i < n; i++) {
        copy[i] = e[i];
    }
    copy[n] = 0;
    copy[n + 1u] = 0;
    return copy;
}

BOOL32 FreeEnvironmentStringsW(uint16_t *block) {
    return RtlFreeHeap(heap(), 0, block) ? 1 : 0;
}

/* The same in the ANSI code page. */
char *GetEnvironmentStringsA(void) {
    uint16_t *w = GetEnvironmentStringsW();
    int32_t n = 0, bytes;
    char *a = 0;

    if (!w) {
        return 0;
    }
    while (w[n]) {
        n += (int32_t)wl(w + n) + 1;
    }
    n++;   /* the empty string that ends it */
    bytes = WideCharToMultiByte(0, 0, w, n, 0, 0, 0, 0);
    if (bytes > 0) {
        a = RtlAllocateHeap(heap(), 0, (uint64_t)bytes + 1u);
    }
    if (a) {
        (void)WideCharToMultiByte(0, 0, w, n, a, bytes, 0, 0);
        a[bytes] = 0;
    }
    (void)FreeEnvironmentStringsW(w);
    return a;
}

/* Under its old name, without a letter, it is the ANSI one. */
char *GetEnvironmentStrings(void) {
    return GetEnvironmentStringsA();
}

BOOL32 FreeEnvironmentStringsA(char *block) {
    return RtlFreeHeap(heap(), 0, block) ? 1 : 0;
}

/* The count includes the terminator, and is what is needed when it did not fit.
 * %NAME% with no such variable stays as written. */
uint32_t ExpandEnvironmentStringsW(const uint16_t *src, uint16_t *dst, uint32_t size) {
    uint32_t at = 0, i = 0;

    while (src[i]) {
        uint32_t k = i + 1u, got = 0;

        if (src[i] == '%') {
            while (src[k] && src[k] != '%') {
                k++;
            }
            if (src[k] == '%' && k > i + 1u && k - i < 256u) {
                uint16_t name[256];
                /* On the heap: this DLL has no stack probe for a frame past a page. */
                uint16_t *value = RtlAllocateHeap(heap(), 0, 4096u * 2u);
                uint32_t j;

                for (j = 0; j < k - i - 1u; j++) {
                    name[j] = src[i + 1u + j];
                }
                name[j] = 0;
                got = value ? GetEnvironmentVariableW(name, value, 4096u) : 0u;
                if (got > 0u && got < 4096u) {
                    for (j = 0; j < got; j++) {
                        if (at + j < size) {
                            dst[at + j] = value[j];
                        }
                    }
                    (void)RtlFreeHeap(heap(), 0, value);
                    at += got;
                    i = k + 1u;
                    continue;
                }
                if (value) {
                    (void)RtlFreeHeap(heap(), 0, value);
                }
            }
        }
        if (at < size) {
            dst[at] = src[i];
        }
        at++;
        i++;
    }
    if (at < size) {
        dst[at] = 0;
    } else if (size > 0u) {
        dst[size - 1u] = 0;
    }
    return at + 1u;
}

/* The three strings of a STARTUPINFO, lpReserved, lpDesktop and lpTitle, and
 * where the parameters have them. */
static const uint16_t k_startup_string[3] = { VIBEOS_RUPP_SHELL_INFO, VIBEOS_RUPP_DESKTOP_INFO,
                                              VIBEOS_RUPP_WINDOW_TITLE };

/* STARTUPINFOW is 104 bytes, its three handles the last 24. What it says is
 * what this process's creator gave it (WO-122). */
void GetStartupInfoW(void *info) {
    static const uint16_t none[1] = { 0 };
    uint8_t *p = info;
    uint64_t text;
    uint32_t i;

    for (i = 0; i < 104u; i++) {
        p[i] = 0;
    }
    *(uint32_t *)p = 104u;
    for (i = 0; i < 3u; i++) {
        text = vibeos_nt_rd64(params() + k_startup_string[i] + VIBEOS_USTR_BUFFER);
        *(uint64_t *)(p + 8u + 8u * i) = text ? text : (uint64_t)(uintptr_t)none;
    }
    for (i = 0; i < VIBEOS_RUPP_WINDOW_WORDS - 1u; i++) {
        *(uint32_t *)(p + 32u + 4u * i) = *(const uint32_t *)(uintptr_t)(params() + VIBEOS_RUPP_WINDOW + 4u * i);
    }
    *(uint16_t *)(p + 64) = *(const uint16_t *)(uintptr_t)(params() + VIBEOS_RUPP_WINDOW + 32u);
    *(uint64_t *)(p + 80) = GetStdHandle((uint32_t)-10);
    *(uint64_t *)(p + 88) = GetStdHandle((uint32_t)-11);
    *(uint64_t *)(p + 96) = GetStdHandle((uint32_t)-12);
}

/* The strings are converted once and kept: nobody frees what this hands out. */
void GetStartupInfoA(void *info) {
    static uint64_t kept[3];
    uint64_t *at = (uint64_t *)info + 1;
    uint32_t i;

    GetStartupInfoW(info);
    for (i = 0; i < 3u; i++) {
        if (!__atomic_load_n(&kept[i], __ATOMIC_ACQUIRE)) {
            const uint16_t *w = (const uint16_t *)(uintptr_t)at[i];
            const uint32_t cap = 3u * wl(w) + 1u;
            char *a = (char *)RtlAllocateHeap(heap(), 0, cap);
            uint64_t was = 0;

            if (a && WideCharToMultiByte(0u /* CP_ACP */, 0u, w, -1, a, (int32_t)cap, 0, 0) <= 0) {
                a[0] = 0;
            }
            if (a && !__atomic_compare_exchange_n(&kept[i], &was, (uint64_t)(uintptr_t)a, 0, __ATOMIC_ACQ_REL,
                                                  __ATOMIC_ACQUIRE)) {
                (void)RtlFreeHeap(heap(), 0, a);   /* another thread was first */
            }
        }
        at[i] = kept[i];
    }
}

BOOL32 SetStdHandle(uint32_t which, uint64_t h) {
    uint32_t at = which == (uint32_t)-10 ? VIBEOS_RUPP_STD_INPUT
                : which == (uint32_t)-11 ? VIBEOS_RUPP_STD_OUTPUT
                : which == (uint32_t)-12 ? VIBEOS_RUPP_STD_ERROR : 0u;

    if (!at) {
        SetLastError(ERR_INVALID_HANDLE);
        return 0;
    }
    *(volatile uint64_t *)(uintptr_t)(params() + at) = h;
    return 1;
}

/* ---- dates and times -------------------------------------------------------------- */

void GetLocalTime(systime_t *st) {
    int64_t now = 0;

    (void)NtQuerySystemTime(&now);
    (void)FileTimeToSystemTime(&now, st);
}

BOOL32 FileTimeToLocalFileTime(const int64_t *ft, int64_t *local) {
    *local = *ft;
    return 1;
}

static int put_text(uint16_t *o, int cap, int n, const char *s) {
    for (; *s; s++, n++) {
        if (cap && n < cap) {
            o[n] = (uint8_t)*s;
        }
    }
    return n;
}

static int put_field(uint16_t *o, int cap, int n, uint32_t v, int width) {
    char t[12];
    int k = 0;

    do {
        t[k++] = (char)('0' + v % 10u);
        v /= 10u;
    } while (v);
    while (k < width) {
        t[k++] = '0';
    }
    while (k) {
        if (cap && n < cap) {
            o[n] = (uint8_t)t[k - 1];
        }
        n++;
        k--;
    }
    return n;
}

/* The picture strings of GetDateFormat and GetTimeFormat. Returns the count with
 * the terminator, or 0 with the error when a buffer was given and it did not fit. */
static int format_time(const systime_t *st, const uint16_t *pic, uint16_t *out, int cap) {
    static const char *const days[7] = {"Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday"};
    static const char *const months[12] = {"January", "February", "March", "April", "May", "June", "July",
                                           "August", "September", "October", "November", "December"};
    int n = 0;

    while (*pic) {
        uint16_t c = *pic;
        int run = 0;

        if (c == '\'') {
            pic++;
            while (*pic && *pic != '\'') {
                if (cap && n < cap) {
                    out[n] = *pic;
                }
                n++;
                pic++;
            }
            if (*pic) {
                pic++;
            }
            continue;
        }
        while (pic[run] == c) {
            run++;
        }
        pic += run;
        switch (c) {
            case 'd':
                if (run >= 3) {
                    char s[4];
                    const char *f = days[st->weekday % 7u];

                    s[0] = f[0];
                    s[1] = f[1];
                    s[2] = f[2];
                    s[3] = 0;
                    n = put_text(out, cap, n, run == 3 ? s : f);
                } else {
                    n = put_field(out, cap, n, st->day, run);
                }
                break;
            case 'M':
                if (run >= 3 && st->month >= 1u && st->month <= 12u) {
                    char s[4];
                    const char *f = months[st->month - 1u];

                    s[0] = f[0];
                    s[1] = f[1];
                    s[2] = f[2];
                    s[3] = 0;
                    n = put_text(out, cap, n, run == 3 ? s : f);
                } else {
                    n = put_field(out, cap, n, st->month, run);
                }
                break;
            case 'y':
                n = run <= 2 ? put_field(out, cap, n, st->year % 100u, run) : put_field(out, cap, n, st->year, 4);
                break;
            case 'h':
                n = put_field(out, cap, n, st->hour % 12u ? st->hour % 12u : 12u, run);
                break;
            case 'H':
                n = put_field(out, cap, n, st->hour, run);
                break;
            case 'm':
                n = put_field(out, cap, n, st->minute, run);
                break;
            case 's':
                n = put_field(out, cap, n, st->second, run);
                break;
            case 't':
                n = put_text(out, cap, n, run == 1 ? (st->hour < 12u ? "A" : "P") : (st->hour < 12u ? "AM" : "PM"));
                break;
            default: {
                int k;

                for (k = 0; k < run; k++, n++) {
                    if (cap && n < cap) {
                        out[n] = c;
                    }
                }
                break;
            }
        }
    }
    if (cap && n >= cap) {
        SetLastError(ERR_INSUFFICIENT_BUFFER);
        return 0;
    }
    if (cap) {
        out[n] = 0;
    }
    return n + 1;
}

static const uint16_t g_short_date[] = {'M', '/', 'd', '/', 'y', 'y', 'y', 'y', 0};
static const uint16_t g_long_time[] = {'h', ':', 'm', 'm', ':', 's', 's', ' ', 't', 't', 0};
static const uint16_t g_short_time[] = {'h', ':', 'm', 'm', ' ', 't', 't', 0};

int GetDateFormatW(uint32_t lcid, uint32_t flags, const systime_t *st, const uint16_t *fmt, uint16_t *out, int cap) {
    systime_t now;

    (void)lcid;
    (void)flags;
    if (!st) {
        GetLocalTime(&now);
        st = &now;
    }
    return format_time(st, fmt ? fmt : g_short_date, out, cap);
}

int GetTimeFormatW(uint32_t lcid, uint32_t flags, const systime_t *st, const uint16_t *fmt, uint16_t *out, int cap) {
    systime_t now;

    (void)lcid;
    if (!st) {
        GetLocalTime(&now);
        st = &now;
    }
    return format_time(st, fmt ? fmt : ((flags & 2u) ? g_short_time : g_long_time), out, cap);
}

/* ---- files -------------------------------------------------------------------------- */

/* CopyFileEx's routine: told of each piece copied, and may end the copy. */
typedef uint32_t (__stdcall *progress_t)(int64_t total, int64_t done, int64_t stream_total, int64_t stream_done,
                                         uint32_t stream, uint32_t reason, uint64_t from, uint64_t to, void *data);

/* The source is read whoever has it open, unless they would not have it read;
 * the copy has its last write time and its read-only attribute. */
BOOL32 CopyFileExW(const uint16_t *from, const uint16_t *to, progress_t progress, void *data,
                   const BOOL32 *cancel, uint32_t flags) {
    enum { CHUNK = 65536 };
    uint64_t in, out;
    uint8_t *b;
    int64_t total = 0, done = 0, written = 0;
    BOOL32 ok = 0;
    uint32_t readonly, say = 1u /* CALLBACK_STREAM_SWITCH */, answer;

    if (!from || !to) {
        SetLastError(3u);   /* ERROR_PATH_NOT_FOUND */
        return 0;
    }
    in = CreateFileW(from, 0x80000000u, 7u, 0, 3u, 0x80u, 0);
    if (in == INVALID_H) {
        return 0;
    }
    readonly = GetFileAttributesW(from) & 1u;
    out = CreateFileW(to, 0x40000000u, 0u, 0, (flags & 1u) ? 1u : 2u, readonly ? 1u : 0x80u, 0);
    if (out == INVALID_H) {
        (void)CloseHandle(in);
        return 0;
    }
    (void)GetFileSizeEx(in, &total);
    b = RtlAllocateHeap(heap(), 0, CHUNK);
    while (b) {
        uint32_t got = 0, put = 0;

        if (progress && (done > 0 || say == 1u)) {
            answer = progress(total, done, total, done, 1u, say, in, out, data);
            say = 0;                           /* CALLBACK_CHUNK_FINISHED from here on */
            if (answer == 3u) {                /* PROGRESS_QUIET */
                progress = 0;
            } else if (answer != 0u) {         /* PROGRESS_CANCEL, PROGRESS_STOP */
                SetLastError(1235u);           /* ERROR_REQUEST_ABORTED */
                break;
            }
        }
        if (cancel && *cancel) {
            SetLastError(1235u);
            break;
        }
        if (!ReadFile(in, b, CHUNK, &got, 0)) {
            break;
        }
        if (got == 0u) {
            ok = !GetFileTime(in, 0, 0, &written) || SetFileTime(out, 0, 0, &written);
            break;
        }
        if (!WriteFile(out, b, got, &put, 0) || put != got) {
            break;
        }
        done += got;
    }
    if (b) {
        (void)RtlFreeHeap(heap(), 0, b);
    }
    (void)CloseHandle(in);
    (void)CloseHandle(out);
    if (!ok) {
        uint32_t why = GetLastError();

        (void)SetFileAttributesW(to, 0x80u);
        (void)DeleteFileW(to);      /* half a copy is not a copy */
        SetLastError(why);
    }
    return ok;
}

BOOL32 CopyFileW(const uint16_t *from, const uint16_t *to, BOOL32 fail_if_exists) {
    return CopyFileExW(from, to, 0, 0, 0, fail_if_exists ? 1u : 0u);
}

BOOL32 vibeos_k32_move(const uint16_t *from, const uint16_t *to, BOOL32 replace);   /* kernel32.c */

BOOL32 MoveFileExW(const uint16_t *from, const uint16_t *to, uint32_t flags) {
    if (!to) {
        return DeleteFileW(from);
    }
    return vibeos_k32_move(from, to, (flags & 1u) != 0u);   /* MOVEFILE_REPLACE_EXISTING */
}

uint8_t CreateSymbolicLinkW(const uint16_t *link, const uint16_t *target, uint32_t flags) {
    (void)link;
    (void)target;
    (void)flags;
    SetLastError(ERR_CALL_NOT_IMPLEMENTED);
    return 0;
}

static uint32_t search_one(const uint16_t *dir, uint32_t dlen, const uint16_t *file, const uint16_t *ext,
                           uint32_t size, uint16_t *buf, uint16_t **part) {
    uint16_t path[1024];
    uint32_t n = 0, i, flen = wl(file), elen = ext ? wl(ext) : 0u;

    if (dlen + flen + elen + 2u > 1024u) {
        return 0;
    }
    for (i = 0; i < dlen; i++) {
        path[n++] = dir[i];
    }
    if (n && path[n - 1u] != '\\' && path[n - 1u] != '/') {
        path[n++] = '\\';
    }
    for (i = 0; i < flen; i++) {
        path[n++] = file[i];
    }
    path[n] = 0;
    if (GetFileAttributesW(path) == 0xFFFFFFFFu) {
        int dotted = 0;

        for (i = 0; i < flen; i++) {
            dotted = file[i] == '.' ? 1 : (file[i] == '\\' || file[i] == '/') ? 0 : dotted;
        }
        if (!elen || dotted) {
            return 0;
        }
        for (i = 0; i < elen; i++) {
            path[n++] = ext[i];
        }
        path[n] = 0;
        if (GetFileAttributesW(path) == 0xFFFFFFFFu) {
            return 0;
        }
    }
    return GetFullPathNameW(path, size, buf, part);
}

/* The directories of a semicolon-separated list, in turn. */
static uint32_t search_list(const uint16_t *p, const uint16_t *file, const uint16_t *ext, uint32_t size,
                            uint16_t *buf, uint16_t **part) {
    uint32_t r;

    while (*p) {
        uint32_t n = 0;

        while (p[n] && p[n] != ';') {
            n++;
        }
        if (n && (r = search_one(p, n, file, ext, size, buf, part)) != 0u) {
            return r;
        }
        p += n + (p[n] ? 1u : 0u);
    }
    return 0;
}

/* Where Windows looks for a name nobody gave a directory: beside the program,
 * in the current directory, in the system's two, then along PATH. */
static uint32_t search_usual(const uint16_t *file, const uint16_t *ext, uint32_t size, uint16_t *buf,
                             uint16_t **part) {
    static const uint16_t path_name[] = { 'P', 'A', 'T', 'H', 0 };
    uint16_t dir[1024];
    uint32_t i, r;

    i = GetModuleFileNameW(0, dir, 1024u);
    while (i && dir[i - 1u] != '\\') {
        i--;
    }
    if ((i && (r = search_one(dir, i, file, ext, size, buf, part)) != 0u) ||
        (r = search_one(file, 0, file, ext, size, buf, part)) != 0u) {
        return r;
    }
    i = GetSystemDirectoryW(dir, 1024u);
    if (i && i < 1024u && (r = search_one(dir, i, file, ext, size, buf, part)) != 0u) {
        return r;
    }
    i = GetWindowsDirectoryW(dir, 1024u);
    if (i && i < 1024u && (r = search_one(dir, i, file, ext, size, buf, part)) != 0u) {
        return r;
    }
    i = GetEnvironmentVariableW(path_name, dir, 1024u);
    return i && i < 1024u ? search_list(dir, file, ext, size, buf, part) : 0u;
}

/* The program a command line names, `image` with its extension, made the whole
 * path of the one that is found; as it was when none is (CreateProcess). */
void vibeos_k32_find_program(uint16_t *image, uint32_t cap) {
    uint16_t found[260];
    uint32_t i, r;

    for (i = 0; image[i]; i++) {
        if (image[i] == '\\' || image[i] == '/' || image[i] == ':') {
            return;
        }
    }
    r = search_usual(image, 0, 260u, found, 0);
    for (i = 0; r && r < 260u && r < cap && i <= r; i++) {
        image[i] = found[i];
    }
}

/* `path` is a semicolon-separated list; none means where Windows looks. A name
 * with a directory in it is looked at where it says. */
uint32_t SearchPathW(const uint16_t *path, const uint16_t *file, const uint16_t *ext, uint32_t size,
                     uint16_t *buf, uint16_t **part) {
    uint32_t i, r;

    if (!file || !file[0]) {
        SetLastError(ERR_INVALID_PARAMETER);
        return 0;
    }
    for (i = 0; file[i]; i++) {
        if (file[i] == '\\' || file[i] == '/' || file[i] == ':') {
            r = search_one(file, 0, file, ext, size, buf, part);
            if (!r) {
                SetLastError(ERR_FILE_NOT_FOUND);
            }
            return r;
        }
    }
    r = path ? search_list(path, file, ext, size, buf, part) : search_usual(file, ext, size, buf, part);
    if (!r) {
        SetLastError(ERR_FILE_NOT_FOUND);
    }
    return r;
}

BOOL32 SetVolumeLabelW(const uint16_t *root, const uint16_t *label) {
    (void)root;
    (void)label;
    SetLastError(ERR_NOT_SUPPORTED);
    return 0;
}
