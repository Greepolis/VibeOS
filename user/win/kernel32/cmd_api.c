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

/* ---- the console ------------------------------------------------------------------ */

/* The terminal behind a handle, as the kernel's private console class says
 * (VIBEOS_NT_FILE_VIBEOS_CONSOLE): 1 with its modes, pending bytes and size,
 * or 0 for a handle that is not a terminal - a file, a pipe - which is not a
 * console, whatever its type. */
static int console_info(uint64_t h, vibeos_nt_console_info_t *ci) {
    vibeos_nt_iosb_t iosb;

    if (h == INVALID_H || h == 0u) {
        return 0;
    }
    return NtQueryInformationFile(h, &iosb, ci, sizeof(*ci), VIBEOS_NT_FILE_VIBEOS_CONSOLE) ==
           VIBEOS_STATUS_SUCCESS;
}

/* A program leaves its console and may take it again: the terminal stays where
 * it is, and until then no handle of this process is a console's. */
static int g_no_console;

static int is_console(uint64_t h) {
    vibeos_nt_console_info_t ci;

    if (!g_no_console && console_info(h, &ci)) {
        return 1;
    }
    SetLastError(ERR_INVALID_HANDLE);
    return 0;
}

uint32_t GetConsoleCP(void) { return GetACP(); }
uint32_t GetConsoleOutputCP(void) { return GetACP(); }

/* ---- console modes (docs/shell/s7.md step 3) ----------------------------------------
 * On Windows the input buffer and the screen buffer are two objects with two
 * modes; here both are one terminal. A handle is the input's if it is the
 * standard input or was opened as CONIN$ (kernel32.c marks those), and the
 * screen's otherwise. Of the input mode, processed, line and echo are the
 * terminal's own (ISIG, ICANON, ECHO) and are set there; the other bits - mouse,
 * window, quick edit, extended, VT input - are kept here and given back, which
 * is what a program that saves the mode and restores it needs. The output mode
 * is kept whole: the terminal processes VT sequences and wraps, always. */
#define K32_CONSOLE_INPUTS 8u
static uint64_t g_con_in[K32_CONSOLE_INPUTS];
static uint32_t g_con_in_extra = 0x1F0u & ~0x10u;   /* EXTENDED|QUICK_EDIT|INSERT, as Windows starts */
static uint32_t g_con_out_mode = 0x7u;               /* PROCESSED | WRAP | VT processing */

void vibeos_k32_console_input(uint64_t h, int input) {
    uint32_t i;

    if (!input) {
        for (i = 0; i < K32_CONSOLE_INPUTS; i++) {
            if (g_con_in[i] == h) {
                g_con_in[i] = 0;
            }
        }
        return;
    }
    for (i = 0; i < K32_CONSOLE_INPUTS; i++) {
        if (g_con_in[i] == 0u || g_con_in[i] == h) {
            g_con_in[i] = h;
            return;
        }
    }
    g_con_in[K32_CONSOLE_INPUTS - 1u] = h;
}

static int is_input(uint64_t h) {
    uint32_t i;

    if (h == GetStdHandle(0xFFFFFFF6u)) {
        return 1;
    }
    for (i = 0; i < K32_CONSOLE_INPUTS; i++) {
        if (g_con_in[i] == h) {
            return 1;
        }
    }
    return 0;
}

BOOL32 GetConsoleMode(uint64_t h, uint32_t *mode) {
    vibeos_nt_console_info_t ci;

    if (!console_info(h, &ci)) {
        SetLastError(ERR_INVALID_HANDLE);
        return 0;
    }
    *mode = is_input(h) ? (ci.mode & 7u) | g_con_in_extra : g_con_out_mode;
    return 1;
}

BOOL32 SetConsoleMode(uint64_t h, uint32_t mode) {
    vibeos_nt_iosb_t iosb;
    uint32_t bits = mode & 7u;
    NTSTATUS_T st;

    if (!is_console(h)) {
        return 0;
    }
    if (!is_input(h)) {
        g_con_out_mode = mode & 0x1Fu;
        return 1;
    }
    st = NtSetInformationFile(h, &iosb, &bits, sizeof(bits), VIBEOS_NT_FILE_VIBEOS_CONSOLE);
    if (st != VIBEOS_STATUS_SUCCESS) {
        SetLastError(RtlNtStatusToDosError((vibeos_ntstatus_t)st));
        return 0;
    }
    g_con_in_extra = mode & ~7u;
    return 1;
}

/* No window: the console is a terminal somebody else draws. A null window is
 * what Windows answers for a process without a console window, and what a
 * program asking is ready for. */
BOOL32 FreeConsole(void) {
    if (g_no_console) {
        SetLastError(87u /* ERROR_INVALID_PARAMETER */);
        return 0;
    }
    g_no_console = 1;
    return 1;
}

BOOL32 AllocConsole(void) {
    if (!g_no_console) {
        SetLastError(5u /* ERROR_ACCESS_DENIED: it has one */);
        return 0;
    }
    g_no_console = 0;
    return 1;
}

/* The parent's, which is the one there is; another process's is not looked for. */
BOOL32 AttachConsole(uint32_t pid) {
    if (g_no_console && pid != 0xFFFFFFFFu) {
        SetLastError(ERR_INVALID_HANDLE);
        return 0;
    }
    return AllocConsole();
}

uint64_t GetConsoleWindow(void) {
    return 0;
}

/* The cursor's size and visibility: a terminal is told with VT sequences,
 * which is how a program that sets this also hides it, so this is accepted. */
BOOL32 SetConsoleCursorInfo(uint64_t h, const void *info) {
    (void)info;
    return is_console(h);
}

/* ---- console input as events (docs/shell/s7.md step 3) --------------------------------
 * Windows' console hands a program INPUT_RECORDs, a key going down and coming
 * up, by virtual key; a terminal hands it bytes, with the keys that are not
 * characters as VT sequences. The queue below is filled from whatever a read
 * gets without waiting and parsed into key events, the way conhost turns a
 * VT input stream into records. One queue for the process: there is one
 * console. Only keys: no mouse, no focus, no resize events yet. */

#define K32_EVENTS 128u
#define K32_REC 20u   /* sizeof(INPUT_RECORD) */
static uint8_t g_ev[K32_EVENTS][K32_REC];
static uint32_t g_ev_head, g_ev_count;
/* The queue belongs to every thread that peeks, reads or waits, and one that
 * moves bytes from the terminal into it takes away what another is asleep on:
 * the terminal is empty again before the sleeper looks, and its key waits for
 * the next one typed. So the queue has a lock, and an event that is set while
 * it holds anything, waited on beside the terminal. FinalCommander's Enter was
 * lost about one boot in six under load (M-162). */
static uint32_t g_ev_lock[2];
static uint64_t g_ev_ready;

void AcquireSRWLockExclusive(uint32_t *lock);
void ReleaseSRWLockExclusive(uint32_t *lock);

static void ev_enter(void) { AcquireSRWLockExclusive(g_ev_lock); }

static void ev_leave(void) {
    if (g_ev_ready != 0u) {
        if (g_ev_count != 0u) {
            (void)NtSetEvent(g_ev_ready, 0);
        } else {
            (void)NtResetEvent(g_ev_ready, 0);
        }
    }
    ReleaseSRWLockExclusive(g_ev_lock);
}

#define SHIFT_PRESSED 0x10u
#define LEFT_ALT_PRESSED 0x2u
#define LEFT_CTRL_PRESSED 0x8u

static void put_key(uint16_t vk, uint16_t ch, uint32_t state, int down) {
    uint8_t *r;
    uint32_t i;

    if (g_ev_count >= K32_EVENTS) {
        return;   /* typed faster than read: the newest is dropped, as a full buffer does */
    }
    r = g_ev[(g_ev_head + g_ev_count) % K32_EVENTS];
    for (i = 0; i < K32_REC; i++) {
        r[i] = 0;
    }
    *(uint16_t *)r = 1u;                 /* KEY_EVENT */
    *(int32_t *)(r + 4) = down;          /* bKeyDown */
    *(uint16_t *)(r + 8) = 1u;           /* wRepeatCount */
    *(uint16_t *)(r + 10) = vk;          /* wVirtualKeyCode */
    *(uint16_t *)(r + 14) = ch;          /* uChar.UnicodeChar */
    *(uint32_t *)(r + 16) = state;       /* dwControlKeyState */
    g_ev_count++;
}

static void key(uint16_t vk, uint16_t ch, uint32_t state) {
    put_key(vk, ch, state, 1);
    put_key(vk, ch, state, 0);
}

/* The virtual key of a character a terminal sends as itself. */
static uint16_t vk_of(uint32_t c, uint32_t *state) {
    if (c >= 'a' && c <= 'z') {
        return (uint16_t)(c - 'a' + 'A');
    }
    if (c >= 'A' && c <= 'Z') {
        *state |= SHIFT_PRESSED;
        return (uint16_t)c;
    }
    if (c >= '0' && c <= '9') {
        return (uint16_t)c;
    }
    return c == ' ' ? 0x20u : 0u;
}

/* VT modifier parameter: 1 + shift(1) + alt(2) + ctrl(4). */
static uint32_t vt_mods(uint32_t m) {
    uint32_t s = 0;

    if (m >= 2u) {
        m -= 1u;
        s |= (m & 1u) ? SHIFT_PRESSED : 0u;
        s |= (m & 2u) ? LEFT_ALT_PRESSED : 0u;
        s |= (m & 4u) ? LEFT_CTRL_PRESSED : 0u;
    }
    return s;
}

/* CSI n ~ numbers, xterm's. */
static uint16_t vk_tilde(uint32_t n) {
    static const uint16_t f[] = {
        0, 0x24, 0x2D, 0x2E, 0x23, 0x21, 0x22, 0x24, 0x23, 0, 0,   /* 1..8: home ins del end pgup pgdn home end */
        0x70, 0x71, 0x72, 0x73, 0x74, 0, 0x75, 0x76, 0x77, 0x78, 0x79, 0, 0x7A, 0x7B,   /* 11..24: F1..F12 */
    };

    return n < sizeof(f) / sizeof(f[0]) ? f[n] : 0u;
}

/* Parse `b[0..n)` into the queue; returns how many bytes were used. A
 * sequence cut off at the end is an escape key and the rest, read again as
 * characters - the terminal sends a sequence in one write, so a cut one is a
 * person pressing Escape and then typing. */
static uint32_t parse_one(const uint8_t *b, uint32_t n) {
    uint32_t c = b[0], state = 0;

    if (c == 0x1Bu) {
        if (n >= 3u && (b[1] == '[' || b[1] == 'O')) {
            uint32_t i = 2, p[2] = {0, 0}, np = 0;

            while (i < n && b[i] >= '0' && b[i] <= '9') {
                p[np] = p[np] * 10u + (b[i++] - '0');
                if (i < n && b[i] == ';' && np == 0u) {
                    np = 1;
                    i++;
                }
            }
            if (i < n) {
                uint8_t fin = b[i];
                uint16_t vk = 0;

                state = vt_mods(np ? p[1] : 0u);
                switch (fin) {
                case 'A': vk = 0x26; break;   /* VK_UP */
                case 'B': vk = 0x28; break;   /* VK_DOWN */
                case 'C': vk = 0x27; break;   /* VK_RIGHT */
                case 'D': vk = 0x25; break;   /* VK_LEFT */
                case 'H': vk = 0x24; break;   /* VK_HOME */
                case 'F': vk = 0x23; break;   /* VK_END */
                case 'P': vk = 0x70; break;   /* F1..F4, SS3 or CSI 1;m */
                case 'Q': vk = 0x71; break;
                case 'R': vk = 0x72; break;
                case 'S': vk = 0x73; break;
                case 'Z': vk = 0x09; state |= SHIFT_PRESSED; break;   /* back tab */
                case '~': vk = vk_tilde(p[0]); break;
                default: break;
                }
                if (vk) {
                    key(vk, vk == 0x09 ? 9u : 0u, state);
                }
                return i + 1u;   /* an unknown sequence is consumed and dropped */
            }
        }
        if (n >= 2u && b[1] >= 0x20u && b[1] < 0x7Fu && b[1] != '[' && b[1] != 'O') {
            uint32_t s = LEFT_ALT_PRESSED;
            uint16_t vk = vk_of(b[1], &s);

            key(vk, b[1], s);   /* Alt and a character: ESC first, as xterm sends it */
            return 2;
        }
        key(0x1B, 0x1Bu, 0);   /* VK_ESCAPE */
        return 1;
    }
    if (c == 0x0Du || c == 0x0Au) {
        key(0x0D, 0x0Du, 0);   /* VK_RETURN */
        return 1;
    }
    if (c == 0x7Fu || c == 0x08u) {
        key(0x08, 0x08u, 0);   /* VK_BACK */
        return 1;
    }
    if (c == 0x09u) {
        key(0x09, 0x09u, 0);
        return 1;
    }
    if (c < 0x20u) {
        /* Ctrl and a letter: the letter's key, the control code as the
         * character, as conhost reports it. */
        key((uint16_t)(c + 0x40u), (uint16_t)c, LEFT_CTRL_PRESSED);
        return 1;
    }
    if (c < 0x80u) {
        uint16_t vk = vk_of(c, &state);

        key(vk, (uint16_t)c, state);
        return 1;
    }
    {
        /* UTF-8: the character, two records for one past the BMP. */
        uint32_t more = c >= 0xF0u ? 3u : c >= 0xE0u ? 2u : c >= 0xC0u ? 1u : 0u, j;

        if (more == 0u || n < 1u + more) {
            key(0, 0xFFFDu, 0);
            return 1;
        }
        c &= 0x3Fu >> more;
        for (j = 1; j <= more; j++) {
            c = (c << 6) | (b[j] & 0x3Fu);
        }
        if (c >= 0x10000u) {
            key(0, (uint16_t)(0xD800u + ((c - 0x10000u) >> 10)), 0);
            key(0, (uint16_t)(0xDC00u + ((c - 0x10000u) & 0x3FFu)), 0);
        } else {
            key(0, (uint16_t)c, 0);
        }
        return 1u + more;
    }
}

/* What a read gets now, into the queue; never waits: under the lock nobody else
 * takes the bytes between the question and the read. */
static int fill_events(uint64_t h) {
    vibeos_nt_console_info_t ci;
    uint8_t b[64];
    uint32_t got = 0, at = 0;

    if (!console_info(h, &ci)) {
        SetLastError(ERR_INVALID_HANDLE);
        return 0;
    }
    if (ci.pending == 0u || g_ev_count + 8u > K32_EVENTS) {
        return 1;
    }
    if (!ReadFile(h, b, ci.pending < sizeof(b) ? ci.pending : (uint32_t)sizeof(b), &got, 0)) {
        return 0;
    }
    while (at < got) {
        at += parse_one(b + at, got - at);
    }
    return 1;
}

/* Is `h` a console input with records already taken from the terminal? Then
 * it is signalled, as Windows' input handle is while its buffer holds events:
 * a peek moves the bytes into the queue, and a wait that asked only the
 * terminal would then sleep on records already here - FinalCommander peeks
 * before crossterm waits, and every key after the first was lost that way. */
int vibeos_k32_console_has_events(uint64_t h) {
    return g_ev_count != 0u && is_input(h);
}

/* What to wait on beside `h` for records already taken from the terminal, or 0
 * if `h` is not a console input. */
uint64_t vibeos_k32_console_event(uint64_t h) {
    if (!is_input(h)) {
        return 0;
    }
    ev_enter();
    if (g_ev_ready == 0u &&
        NtCreateEvent(&g_ev_ready, VIBEOS_EVENT_ALL_ACCESS, 0, 0 /* until reset */, 0) != VIBEOS_STATUS_SUCCESS) {
        g_ev_ready = 0;
    }
    ev_leave();
    return g_ev_ready;
}

BOOL32 GetNumberOfConsoleInputEvents(uint64_t h, uint32_t *count) {
    BOOL32 ok;

    ev_enter();
    ok = fill_events(h);
    if (ok) {
        *count = g_ev_count;
    }
    ev_leave();
    return ok;
}

static uint32_t take_events(void *out, uint32_t max, int remove) {
    uint32_t n = 0, i;

    while (n < max && n < g_ev_count) {
        const uint8_t *r = g_ev[(g_ev_head + n) % K32_EVENTS];

        for (i = 0; i < K32_REC; i++) {
            ((uint8_t *)out)[n * K32_REC + i] = r[i];
        }
        n++;
    }
    if (remove) {
        g_ev_head = (g_ev_head + n) % K32_EVENTS;
        g_ev_count -= n;
    }
    return n;
}

BOOL32 PeekConsoleInputW(uint64_t h, void *out, uint32_t max, uint32_t *got) {
    BOOL32 ok;

    ev_enter();
    ok = fill_events(h);
    if (ok) {
        *got = take_events(out, max, 0);
    }
    ev_leave();
    return ok;
}

/* Records put there by a program, as if they had been typed. */
BOOL32 WriteConsoleInputW(uint64_t h, const void *records, uint32_t n, uint32_t *written) {
    uint32_t i, j;

    if (!is_input(h)) {
        SetLastError(ERR_INVALID_HANDLE);
        return 0;
    }
    ev_enter();
    for (i = 0; i < n && g_ev_count < K32_EVENTS; i++, g_ev_count++) {
        for (j = 0; j < K32_REC; j++) {
            g_ev[(g_ev_head + g_ev_count) % K32_EVENTS][j] = ((const uint8_t *)records)[i * K32_REC + j];
        }
    }
    ev_leave();
    *written = i;
    return 1;
}

/* Waits for at least one record, as Windows' does. */
BOOL32 ReadConsoleInputW(uint64_t h, void *out, uint32_t max, uint32_t *got) {
    for (;;) {
        BOOL32 ok;

        ev_enter();
        ok = fill_events(h);
        *got = ok ? take_events(out, max, 1) : 0u;
        ev_leave();
        if (!ok || *got != 0u || max == 0u) {
            return ok;
        }
        (void)WaitForSingleObjectEx(h, 0xFFFFFFFFu, 0);
    }
}

BOOL32 FlushConsoleInputBuffer(uint64_t h) {
    BOOL32 ok;

    ev_enter();
    ok = fill_events(h);
    if (ok) {
        g_ev_head = 0;
        g_ev_count = 0;
    }
    ev_leave();
    return ok;
}

BOOL32 SetConsoleCtrlHandler(void *handler, BOOL32 add) {
    (void)handler;
    (void)add;
    return 1;
}

BOOL32 SetConsoleTitleW(const uint16_t *title) {
    (void)title;
    return 1;
}

BOOL32 SetConsoleTextAttribute(uint64_t h, uint16_t attr) {
    (void)attr;
    return is_console(h);
}

/* CONSOLE_SCREEN_BUFFER_INFO, 22 bytes of 16-bit fields. The size is the one a
 * terminal is assumed to have until the call can ask it. */
BOOL32 GetConsoleScreenBufferInfo(uint64_t h, void *info) {
    vibeos_nt_console_info_t ci;
    uint16_t *o = info, w, r;

    if (!console_info(h, &ci)) {
        SetLastError(ERR_INVALID_HANDLE);
        return 0;
    }
    /* The terminal's window, 80 by 25 when nobody has said: the buffer is the
     * window, as it is in Windows Terminal. The cursor is not known. */
    w = ci.cols ? ci.cols : 80u;
    r = ci.rows ? ci.rows : 25u;
    o[0] = w;       /* dwSize */
    o[1] = r;
    o[2] = 0;       /* dwCursorPosition */
    o[3] = 0;
    o[4] = 7;       /* wAttributes */
    o[5] = 0;       /* srWindow: left, top, right, bottom */
    o[6] = 0;
    o[7] = (uint16_t)(w - 1u);
    o[8] = (uint16_t)(r - 1u);
    o[9] = w;       /* dwMaximumWindowSize */
    o[10] = r;
    return 1;
}

static void put_num(char *b, uint32_t *n, uint32_t v) {
    char t[12];
    uint32_t k = 0;

    do {
        t[k++] = (char)('0' + v % 10u);
        v /= 10u;
    } while (v);
    while (k) {
        b[(*n)++] = t[--k];
    }
}

/* COORD arrives by value: X in the low 16 bits. */
BOOL32 SetConsoleCursorPosition(uint64_t h, uint32_t pos) {
    char b[32];
    uint32_t n = 0, put = 0;

    if (!is_console(h)) {
        return 0;
    }
    b[n++] = 27;
    b[n++] = '[';
    put_num(b, &n, (pos >> 16) + 1u);
    b[n++] = ';';
    put_num(b, &n, (pos & 0xFFFFu) + 1u);
    b[n++] = 'H';
    return WriteFile(h, b, n, &put, 0);
}

/* cmd's CLS fills the whole buffer with spaces from the origin. */
BOOL32 FillConsoleOutputCharacterW(uint64_t h, uint16_t c, uint32_t count, uint32_t pos, uint32_t *done) {
    uint32_t put = 0;

    if (!is_console(h)) {
        return 0;
    }
    if (c == ' ' && pos == 0u && !WriteFile(h, "\x1b[2J", 4u, &put, 0)) {
        return 0;
    }
    *done = count;
    return 1;
}

BOOL32 FillConsoleOutputAttribute(uint64_t h, uint16_t attr, uint32_t count, uint32_t pos, uint32_t *done) {
    (void)attr;
    (void)pos;
    if (!is_console(h)) {
        return 0;
    }
    *done = count;
    return 1;
}

BOOL32 WriteConsoleW(uint64_t h, const uint16_t *text, uint32_t len, uint32_t *written, void *reserved) {
    char b[512];
    uint32_t i = 0, n = 0, put;

    (void)reserved;
    if (!is_console(h)) {
        return 0;
    }
    while (i < len) {
        uint32_t c = text[i++];

        if (c >= 0xD800u && c < 0xDC00u && i < len && text[i] >= 0xDC00u && text[i] < 0xE000u) {
            c = 0x10000u + ((c - 0xD800u) << 10) + (text[i++] - 0xDC00u);
        } else if (c >= 0xD800u && c < 0xE000u) {
            c = 0xFFFDu;
        }
        if (c < 0x80u) {
            b[n++] = (char)c;
        } else if (c < 0x800u) {
            b[n++] = (char)(0xC0u | (c >> 6));
            b[n++] = (char)(0x80u | (c & 0x3Fu));
        } else if (c < 0x10000u) {
            b[n++] = (char)(0xE0u | (c >> 12));
            b[n++] = (char)(0x80u | ((c >> 6) & 0x3Fu));
            b[n++] = (char)(0x80u | (c & 0x3Fu));
        } else {
            b[n++] = (char)(0xF0u | (c >> 18));
            b[n++] = (char)(0x80u | ((c >> 12) & 0x3Fu));
            b[n++] = (char)(0x80u | ((c >> 6) & 0x3Fu));
            b[n++] = (char)(0x80u | (c & 0x3Fu));
        }
        if (n + 4u > sizeof b) {
            if (!WriteFile(h, b, n, &put, 0)) {
                return 0;
            }
            n = 0;
        }
    }
    if (n && !WriteFile(h, b, n, &put, 0)) {
        return 0;
    }
    if (written) {
        *written = len;
    }
    return 1;
}

/* A line from the terminal, as UTF-16 ending in CR LF as Windows' line input
 * does. Room is kept for the CR that a bare LF gains. */
BOOL32 ReadConsoleW(uint64_t h, uint16_t *buf, uint32_t max, uint32_t *got, void *control) {
    uint8_t b[512];
    uint32_t n = 0, i = 0, k = 0, want;

    (void)control;
    if (!is_console(h)) {
        return 0;
    }
    if (max < 2u) {
        SetLastError(ERR_INVALID_PARAMETER);
        return 0;
    }
    want = (max - 1u) / 2u + 1u;
    want = want > sizeof b ? (uint32_t)sizeof b : want;
    if (!ReadFile(h, b, want, &n, 0)) {
        return 0;
    }
    if (n == 0u) {
        SetLastError(ERR_HANDLE_EOF);
        return 0;
    }
    while (i < n && k + 2u < max) {
        uint32_t c = b[i++], more = c >= 0xF0u ? 3u : c >= 0xE0u ? 2u : c >= 0xC0u ? 1u : 0u, j;

        if (c >= 0x80u && more == 0u) {
            c = 0xFFFDu;
        } else if (more) {
            c &= 0x3Fu >> more;
            for (j = 0; j < more; j++) {
                if (i >= n || (b[i] & 0xC0u) != 0x80u) {
                    c = 0xFFFDu;
                    break;
                }
                c = (c << 6) | (b[i++] & 0x3Fu);
            }
        }
        if (c == '\n' && (k == 0u || buf[k - 1u] != '\r')) {
            buf[k++] = '\r';
        }
        if (c >= 0x10000u && c <= 0x10FFFFu) {
            c -= 0x10000u;
            buf[k++] = (uint16_t)(0xD800u + (c >> 10));
            buf[k++] = (uint16_t)(0xDC00u + (c & 0x3FFu));
        } else {
            buf[k++] = (uint16_t)c;
        }
    }
    *got = k;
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
