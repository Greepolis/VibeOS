/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Our kernel32's console (docs/shell/s6.md step 4, s7.md step 3, WO-098, WO-114).
 *
 * The console here is a terminal that speaks UTF-8 and ANSI sequences, not a
 * Windows screen buffer, so these calls translate to it. What it draws it does
 * not give back: a call that reads cells, or wants a second screen, fails with
 * ERROR_CALL_NOT_IMPLEMENTED instead of pretending. */

#pragma GCC optimize("no-tree-loop-distribute-patterns")

#include "vibeos_ntdll.h"
#include "vibeos_con_input.h"

typedef int32_t BOOL32;

#define ERR_NOT_ENOUGH_MEMORY 8u
#define ERR_INVALID_HANDLE 6u
#define ERR_INVALID_PARAMETER 87u
#define ERR_CALL_NOT_IMPLEMENTED 120u
#define ERR_HANDLE_EOF 38u
#define INVALID_H ((uint64_t)-1)

void SetLastError(uint32_t e);
uint32_t GetTickCount(void);
uint32_t WaitForSingleObjectEx(uint64_t h, uint32_t ms, BOOL32 alertable);
uint64_t GetStdHandle(uint32_t which);
BOOL32 WriteFile(uint64_t h, const void *buf, uint32_t len, uint32_t *written, void *overlapped);
BOOL32 ReadFile(uint64_t h, void *buf, uint32_t len, uint32_t *got, void *overlapped);
uint32_t GetACP(void);
BOOL32 WriteConsoleW(uint64_t h, const uint16_t *text, uint32_t len, uint32_t *written, void *reserved);
int32_t WideCharToMultiByte(uint32_t cp, uint32_t flags, const uint16_t *s, int32_t n, char *out, int32_t cap,
                            const char *def, BOOL32 *used);
int32_t MultiByteToWideChar(uint32_t cp, uint32_t flags, const char *s, int32_t n, uint16_t *out, int32_t cap);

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
 * terminal's own (ISIG, ICANON, ECHO) and are set there. Mouse input asks the
 * terminal for its reports, and window input for the size's changes; the other
 * bits - quick edit, extended, VT input - are kept here and given back, which
 * is what a program that saves the mode and restores it needs. The output mode
 * is kept whole: the terminal processes VT sequences and wraps, always. */
#define K32_CONSOLE_INPUTS 8u
static uint64_t g_con_in[K32_CONSOLE_INPUTS];
static uint32_t g_con_in_extra = 0x1F0u & ~0x10u;   /* EXTENDED|QUICK_EDIT|INSERT, as Windows starts */
#define CON_WINDOW_INPUT 0x8u
#define CON_MOUSE_INPUT 0x10u
static uint16_t g_size_cols, g_size_rows;            /* the window as last told */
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

/* Bytes to the terminal, from whichever handle writes to it: the input's own
 * may be open for reading only. */
static int to_terminal(uint64_t h, const char *s, uint32_t n) {
    uint32_t put = 0;
    uint64_t out;

    if (WriteFile(h, s, n, &put, 0)) {
        return 1;
    }
    out = GetStdHandle(0xFFFFFFF5u);
    return is_console(out) && WriteFile(out, s, n, &put, 0);
}

/* The terminal's reports, on while the mode asks for the mouse: every movement
 * (1003) in the form without limits (1006), and the focus coming and going
 * (1004). Off again before the process ends (vibeos_k32_console_done): a shell
 * after it would read them as typing. One killed from outside leaves them on. */
static uint64_t g_reports;

static void set_reports(uint64_t h, int on) {
    static const char ask[] = "\x1b[?1003h\x1b[?1006h\x1b[?1004h", stop[] = "\x1b[?1004l\x1b[?1006l\x1b[?1003l";

    if (on == (g_reports != 0u)) {
        return;
    }
    if (to_terminal(h, on ? ask : stop, (uint32_t)sizeof(ask) - 1u)) {
        g_reports = on ? h : 0u;
    }
}

void vibeos_k32_console_done(void) {
    if (g_reports != 0u) {
        set_reports(g_reports, 0);
    }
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
    if ((mode & CON_WINDOW_INPUT) && !(g_con_in_extra & CON_WINDOW_INPUT)) {
        vibeos_nt_console_info_t ci;

        if (console_info(h, &ci)) {   /* changes from here on */
            g_size_cols = ci.cols;
            g_size_rows = ci.rows;
        }
    }
    g_con_in_extra = mode & ~7u;
    set_reports(h, (mode & CON_MOUSE_INPUT) != 0u);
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

/* The cursor's size and visibility, CONSOLE_CURSOR_INFO. A terminal shows or
 * hides it; its size is the terminal's own, kept and given back. */
static uint32_t g_cursor[2] = {25u, 1u};

BOOL32 GetConsoleCursorInfo(uint64_t h, uint32_t *info) {
    if (!is_console(h)) {
        return 0;
    }
    info[0] = g_cursor[0];
    info[1] = g_cursor[1];
    return 1;
}

BOOL32 SetConsoleCursorInfo(uint64_t h, const uint32_t *info) {
    if (!is_console(h)) {
        return 0;
    }
    if (info[0] == 0u || info[0] > 100u) {
        SetLastError(ERR_INVALID_PARAMETER);
        return 0;
    }
    if ((info[1] != 0u) != (g_cursor[1] != 0u) &&
        !to_terminal(h, info[1] ? "\x1b[?25h" : "\x1b[?25l", 6u)) {
        return 0;
    }
    g_cursor[0] = info[0];
    g_cursor[1] = info[1] != 0u;
    return 1;
}

/* ---- console input as events (docs/shell/s7.md step 3) --------------------------------
 * Windows' console hands a program INPUT_RECORDs, a key going down and coming
 * up, by virtual key; a terminal hands it bytes, with the keys that are not
 * characters as VT sequences. The queue below is filled from whatever a read
 * gets without waiting and parsed into records (con_input.c), the way conhost
 * turns a VT input stream into them. One queue for the process: there is one
 * console. A menu record is Windows' own window's, and there is none here. */

#define K32_EVENTS 256u
#define K32_REC 20u   /* sizeof(INPUT_RECORD) */
_Static_assert(sizeof(con_record_t) == K32_REC, "INPUT_RECORD is 20 bytes");
static con_record_t g_ev[K32_EVENTS];
static uint32_t g_ev_head, g_ev_count;
/* The queue belongs to every thread that peeks, reads or waits, and one that
 * moves bytes from the terminal into it takes away what another is asleep on:
 * the terminal is empty again before the sleeper looks, and its key waits for
 * the next one typed. So the queue has a lock, and an event that is set while
 * it holds anything, waited on beside the terminal. FinalCommander's Enter was
 * lost about one boot in six under load (M-162). */
static uint32_t g_ev_lock[2];
static uint64_t g_ev_ready;
/* The start of a sequence whose end the last read did not reach. */
static uint8_t g_part[64];
static uint32_t g_part_len;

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

static void ev_put(void *ctx, const con_record_t *r) {
    (void)ctx;
    /* A mouse that moves on replaces where it was, as Windows' buffer does:
     * a program that reads slowly is owed the place and not the way there. */
    if (g_ev_count != 0u && r->type == CON_MOUSE_EVENT && r->u.mouse.flags == CON_MOUSE_MOVED) {
        con_record_t *last = &g_ev[(g_ev_head + g_ev_count - 1u) % K32_EVENTS];

        if (last->type == CON_MOUSE_EVENT && last->u.mouse.flags == CON_MOUSE_MOVED &&
            last->u.mouse.buttons == r->u.mouse.buttons && last->u.mouse.state == r->u.mouse.state) {
            *last = *r;
            return;
        }
    }
    if (g_ev_count < K32_EVENTS) {   /* else typed faster than read: the newest is dropped */
        g_ev[(g_ev_head + g_ev_count) % K32_EVENTS] = *r;
        g_ev_count++;
    }
}

static con_input_t g_input = {.put = ev_put};

/* The window's size, if the program asked for its changes and it changed. */
static void size_event(const vibeos_nt_console_info_t *ci) {
    con_record_t r = {0};

    if (ci->cols == g_size_cols && ci->rows == g_size_rows) {
        return;
    }
    g_size_cols = ci->cols;
    g_size_rows = ci->rows;
    if (g_con_in_extra & CON_WINDOW_INPUT) {
        r.type = CON_SIZE_EVENT;
        r.u.size.cols = (int16_t)ci->cols;
        r.u.size.rows = (int16_t)ci->rows;
        ev_put(0, &r);
    }
}

/* What a read gets now, into the queue; never waits: under the lock nobody else
 * takes the bytes between the question and the read. */
static int fill_events(uint64_t h) {
    vibeos_nt_console_info_t ci;

    if (!console_info(h, &ci)) {
        SetLastError(ERR_INVALID_HANDLE);
        return 0;
    }
    size_event(&ci);
    g_input.now = GetTickCount();
    while (ci.pending != 0u && g_ev_count + 2u * sizeof(g_part) <= K32_EVENTS) {
        uint32_t room = (uint32_t)sizeof(g_part) - g_part_len, got = 0, at = 0, used;

        if (!ReadFile(h, g_part + g_part_len, ci.pending < room ? ci.pending : room, &got, 0)) {
            return 0;
        }
        got += g_part_len;
        /* Its size once more, after the read: what is left says whether a
         * sequence that stops here goes on. */
        if (!console_info(h, &ci)) {
            ci.pending = 0;
        }
        while (at < got && (used = con_input_parse(&g_input, g_part + at, got - at, ci.pending != 0u)) != 0u) {
            at += used;
        }
        for (g_part_len = 0; at + g_part_len < got; g_part_len++) {
            g_part[g_part_len] = g_part[at + g_part_len];
        }
    }
    return 1;
}

/* Is `h` a console input with records already taken from the terminal? Then
 * it is signalled, as Windows' input handle is while its buffer holds events:
 * a peek moves the bytes into the queue, and a wait that asked only the
 * terminal would then sleep on records already here - FinalCommander peeks
 * before crossterm waits, and every key after the first was lost that way. */
int vibeos_k32_console_has_events(uint64_t h) {
    vibeos_nt_console_info_t ci;

    if (!is_input(h)) {
        return 0;
    }
    if ((g_con_in_extra & CON_WINDOW_INPUT) && console_info(h, &ci)) {
        ev_enter();
        size_event(&ci);
        ev_leave();
    }
    return g_ev_count != 0u;
}

/* The longest a wait on `h` may sleep before it asks again, in milliseconds:
 * nothing wakes one when the window's size changes, so a program that asked to
 * be told looks five times a second. */
uint32_t vibeos_k32_console_slice(uint64_t h, uint32_t ms) {
    return (g_con_in_extra & CON_WINDOW_INPUT) && ms > 200u && is_input(h) ? 200u : ms;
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

static uint32_t take_events(con_record_t *out, uint32_t max, int remove) {
    uint32_t n;

    for (n = 0; n < max && n < g_ev_count; n++) {
        out[n] = g_ev[(g_ev_head + n) % K32_EVENTS];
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
BOOL32 WriteConsoleInputW(uint64_t h, const con_record_t *records, uint32_t n, uint32_t *written) {
    uint32_t i;

    if (!is_input(h)) {
        SetLastError(ERR_INVALID_HANDLE);
        return 0;
    }
    ev_enter();
    for (i = 0; i < n && g_ev_count < K32_EVENTS; i++, g_ev_count++) {
        g_ev[(g_ev_head + g_ev_count) % K32_EVENTS] = records[i];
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
        (void)WaitForSingleObjectEx(h, 0xFFFFFFFFu, 0);   /* asks about the window's size too */
    }
}

BOOL32 FlushConsoleInputBuffer(uint64_t h) {
    BOOL32 ok;

    ev_enter();
    ok = fill_events(h);
    if (ok) {
        g_ev_head = 0;
        g_ev_count = 0;
        g_part_len = 0;
    }
    ev_leave();
    return ok;
}

BOOL32 SetConsoleCtrlHandler(void *handler, BOOL32 add) {
    (void)handler;
    (void)add;
    return 1;
}

/* ---- the screen ------------------------------------------------------------ */

/* The title: the terminal's (OSC 0), kept to be asked for. */
#define TITLE_MAX 256u
static uint16_t g_title[TITLE_MAX];

static uint32_t wide_len(const uint16_t *s) {
    uint32_t n = 0;

    while (s[n]) {
        n++;
    }
    return n;
}

BOOL32 SetConsoleTitleW(const uint16_t *title) {
    static const uint16_t start[] = {27, ']', '0', ';'}, end[] = {7};
    uint64_t out = GetStdHandle(0xFFFFFFF5u);
    uint32_t i, n = wide_len(title);

    n = n < TITLE_MAX ? n : TITLE_MAX - 1u;
    for (i = 0; i < n; i++) {
        /* A control character would end the sequence, and the rest would be
         * drawn - or obeyed. */
        g_title[i] = title[i] < 0x20u || (title[i] >= 0x7Fu && title[i] < 0xA0u) ? (uint16_t)' ' : title[i];
    }
    g_title[n] = 0;
    if (is_console(out)) {
        (void)WriteConsoleW(out, start, 4u, 0, 0);
        (void)WriteConsoleW(out, g_title, n, 0, 0);
        (void)WriteConsoleW(out, end, 1u, 0, 0);
    }
    return 1;
}

/* The title's length, the buffer filled when it fits. */
uint32_t GetConsoleTitleW(uint16_t *buf, uint32_t cap) {
    uint32_t i, n = wide_len(g_title);

    if (cap == 0u) {
        return 0;
    }
    for (i = 0; i < n && i + 1u < cap; i++) {
        buf[i] = g_title[i];
    }
    buf[i] = 0;
    return n;
}

/* The colours, as the attribute word has them and as SGR says them: Windows'
 * bits are blue, green, red and bright, and SGR's red, green, blue. */
static uint16_t g_attr = 7u;

static uint32_t sgr_colour(uint32_t bits) {
    return ((bits & 4u) ? 1u : 0u) | (bits & 2u) | ((bits & 1u) ? 4u : 0u);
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

static uint32_t sgr_of(uint16_t attr, char *b) {
    uint32_t n = 0;

    b[n++] = 27;
    b[n++] = '[';
    b[n++] = '0';
    if ((attr & 0xFFu) != 7u) {   /* 7 on 0 is the terminal's own pair */
        b[n++] = ';';
        put_num(b, &n, ((attr & 8u) ? 90u : 30u) + sgr_colour(attr));
        if (attr & 0xF0u) {
            b[n++] = ';';
            put_num(b, &n, ((attr & 0x80u) ? 100u : 40u) + sgr_colour((uint32_t)attr >> 4));
        }
    }
    if (attr & 0x4000u) {   /* COMMON_LVB_REVERSE_VIDEO */
        b[n++] = ';';
        b[n++] = '7';
    }
    if (attr & 0x8000u) {   /* COMMON_LVB_UNDERSCORE */
        b[n++] = ';';
        b[n++] = '4';
    }
    b[n++] = 'm';
    return n;
}

BOOL32 SetConsoleTextAttribute(uint64_t h, uint16_t attr) {
    char b[40];
    uint32_t put = 0;

    if (!is_console(h)) {
        return 0;
    }
    if (attr != g_attr && !WriteFile(h, b, sgr_of(attr, b), &put, 0)) {
        return 0;
    }
    g_attr = attr;
    return 1;
}

/* The window: 80 by 25 when nobody has said. The buffer is the window, as it is
 * in Windows Terminal. */
static int screen_of(uint64_t h, vibeos_nt_console_info_t *ci) {
    if (g_no_console || !console_info(h, ci)) {
        SetLastError(ERR_INVALID_HANDLE);
        return 0;
    }
    ci->cols = ci->cols ? ci->cols : 80u;
    ci->rows = ci->rows ? ci->rows : 25u;
    return 1;
}

/* CONSOLE_SCREEN_BUFFER_INFO, 22 bytes of 16-bit fields. */
BOOL32 GetConsoleScreenBufferInfo(uint64_t h, uint16_t *o) {
    vibeos_nt_console_info_t ci;

    if (!screen_of(h, &ci)) {
        return 0;
    }
    o[0] = ci.cols;       /* dwSize */
    o[1] = ci.rows;
    o[2] = ci.cursor_col; /* dwCursorPosition */
    o[3] = ci.cursor_row;
    o[4] = g_attr;        /* wAttributes */
    o[5] = 0;             /* srWindow: left, top, right, bottom */
    o[6] = 0;
    o[7] = (uint16_t)(ci.cols - 1u);
    o[8] = (uint16_t)(ci.rows - 1u);
    o[9] = ci.cols;       /* dwMaximumWindowSize */
    o[10] = ci.rows;
    return 1;
}

/* COORD, by value or returned: X in the low half. */
uint32_t GetLargestConsoleWindowSize(uint64_t h) {
    vibeos_nt_console_info_t ci;

    return screen_of(h, &ci) ? ((uint32_t)ci.rows << 16) | ci.cols : 0u;
}

/* The size it has is the one a terminal can be given from inside. */
BOOL32 SetConsoleScreenBufferSize(uint64_t h, uint32_t size) {
    vibeos_nt_console_info_t ci;

    if (!screen_of(h, &ci)) {
        return 0;
    }
    if (size != (((uint32_t)ci.rows << 16) | ci.cols)) {
        SetLastError(ERR_INVALID_PARAMETER);
        return 0;
    }
    return 1;
}

BOOL32 SetConsoleWindowInfo(uint64_t h, BOOL32 absolute, const int16_t *rect) {
    vibeos_nt_console_info_t ci;
    int32_t right, bottom;

    if (!screen_of(h, &ci)) {
        return 0;
    }
    right = rect[2] + (absolute ? 0 : ci.cols - 1);
    bottom = rect[3] + (absolute ? 0 : ci.rows - 1);
    if (rect[0] != 0 || rect[1] != 0 || right != ci.cols - 1 || bottom != ci.rows - 1) {
        SetLastError(ERR_INVALID_PARAMETER);
        return 0;
    }
    return 1;
}

static uint32_t goto_of(uint32_t pos, char *b) {
    uint32_t n = 0;

    b[n++] = 27;
    b[n++] = '[';
    put_num(b, &n, (pos >> 16) + 1u);
    b[n++] = ';';
    put_num(b, &n, (pos & 0xFFFFu) + 1u);
    b[n++] = 'H';
    return n;
}

/* Is `pos` a cell of the screen? How many there are from it to the last. */
static uint32_t cells_from(uint64_t h, uint32_t pos) {
    vibeos_nt_console_info_t ci;

    if (!screen_of(h, &ci)) {
        return 0;
    }
    if ((pos & 0xFFFFu) >= ci.cols || (pos >> 16) >= ci.rows) {
        SetLastError(ERR_INVALID_PARAMETER);
        return 0;
    }
    return (uint32_t)ci.cols * ci.rows - (pos >> 16) * ci.cols - (pos & 0xFFFFu);
}

BOOL32 SetConsoleCursorPosition(uint64_t h, uint32_t pos) {
    char b[32];
    uint32_t put = 0;

    return cells_from(h, pos) != 0u && WriteFile(h, b, goto_of(pos, b), &put, 0);
}

/* Characters into the cells from `pos`, the cursor where it was: the text, or
 * `c` over and over without one. What moves the cursor there and back travels
 * with the characters: up to 128 cells are one write, which another thread's
 * output cannot land in the middle of. Wine's kernel32:console fills the screen
 * a cell at a time, and at three writes a cell it did not end in 400 s. */
static BOOL32 write_cells(uint64_t h, const uint16_t *text, uint16_t c, uint32_t count, uint32_t pos,
                          uint32_t *done) {
    uint32_t room = cells_from(h, pos), i, k, n = 0, g;
    uint16_t run[128 + 34 + 2];
    char b[32];

    *done = 0;
    if (room == 0u) {
        return 0;
    }
    count = count < room ? count : room;
    if (count == 0u) {
        return 1;
    }
    run[n++] = 27;
    run[n++] = '7';   /* the cursor and the pen, kept */
    g = goto_of(pos, b);
    for (k = 0; k < g; k++) {
        run[n++] = (uint16_t)b[k];
    }
    for (i = 0; i < count; i += k) {
        for (k = 0; k < 128u && i + k < count; k++) {
            uint16_t w = text ? text[i + k] : c;

            run[n++] = w < 0x20u || w == 0x7Fu ? (uint16_t)' ' : w;   /* a cell, not a command */
        }
        if (i + k == count) {
            run[n++] = 27;
            run[n++] = '8';
        }
        if (!WriteConsoleW(h, run, n, 0, 0)) {
            return 0;
        }
        n = 0;
        *done = i + k;
    }
    return 1;
}

BOOL32 FillConsoleOutputCharacterW(uint64_t h, uint16_t c, uint32_t count, uint32_t pos, uint32_t *done) {
    uint32_t put = 0;

    /* cmd's CLS fills the whole buffer with spaces from the origin. */
    if (c == ' ' && pos == 0u && count != 0u && count == cells_from(h, 0u)) {
        *done = count;
        return WriteFile(h, "\x1b[2J", 4u, &put, 0);
    }
    return write_cells(h, 0, c, count, pos, done);
}

BOOL32 WriteConsoleOutputCharacterW(uint64_t h, const uint16_t *text, uint32_t count, uint32_t pos,
                                    uint32_t *done) {
    return write_cells(h, text, 0, count, pos, done);
}

/* A rectangle of CHAR_INFO cells - a character and its colours, 16 bits each -
 * drawn row by row where the region says, and the region cut to what was: how
 * a full-screen program shows its frame. COORDs come by value, X low. */
static BOOL32 write_block(uint64_t h, const uint16_t *cells, uint32_t size, uint32_t from, int16_t *rect,
                          int ansi) {
    vibeos_nt_console_info_t ci;
    int32_t w = (int16_t)size, rows = (int16_t)(size >> 16), fx = (int16_t)from, fy = (int16_t)(from >> 16);
    int32_t left = rect[0], top = rect[1], right = rect[2], bottom = rect[3], x, y;
    uint32_t put = 0;
    char b[72];

    if (!screen_of(h, &ci)) {
        return 0;
    }
    if (w <= 0 || rows <= 0 || fx < 0 || fy < 0 || left < 0 || top < 0) {
        SetLastError(ERR_INVALID_PARAMETER);
        return 0;
    }
    right = right > left + (w - fx) - 1 ? left + (w - fx) - 1 : right;
    right = right > ci.cols - 1 ? ci.cols - 1 : right;
    bottom = bottom > top + (rows - fy) - 1 ? top + (rows - fy) - 1 : bottom;
    bottom = bottom > ci.rows - 1 ? ci.rows - 1 : bottom;
    rect[2] = (int16_t)right;
    rect[3] = (int16_t)bottom;
    if (right < left || bottom < top) {
        return 1;   /* nothing of it is on the screen */
    }
    if (!WriteFile(h, "\0337", 2u, &put, 0)) {   /* the cursor and the pen, kept */
        return 0;
    }
    for (y = top; y <= bottom; y++) {
        const uint16_t *row = cells + 2 * ((int64_t)(fy + y - top) * w + fx);
        uint32_t n = goto_of(((uint32_t)y << 16) | (uint32_t)left, b);

        for (x = left; x <= right;) {
            uint16_t run[128], attr = row[2 * (x - left) + 1];
            uint32_t k = 0;

            for (; x <= right && k < 128u && row[2 * (x - left) + 1] == attr; x++) {
                uint16_t c = row[2 * (x - left)];

                if (ansi) {
                    char a = (char)c;

                    c = (uint16_t)'?';
                    (void)MultiByteToWideChar(0, 0, &a, 1, &c, 1);
                }
                if (attr & 0x200u) {
                    continue;   /* COMMON_LVB_TRAILING_BYTE: the second half of the one before */
                }
                run[k++] = c < 0x20u || c == 0x7Fu ? (uint16_t)' ' : c;
            }
            n += sgr_of(attr, b + n);
            if (!WriteFile(h, b, n, &put, 0) || (k != 0u && !WriteConsoleW(h, run, k, 0, 0))) {
                return 0;
            }
            n = 0;
        }
    }
    return WriteFile(h, "\0338", 2u, &put, 0);
}

BOOL32 WriteConsoleOutputW(uint64_t h, const uint16_t *cells, uint32_t size, uint32_t from, int16_t *rect) {
    return write_block(h, cells, size, from, rect, 0);
}

BOOL32 WriteConsoleOutputA(uint64_t h, const uint16_t *cells, uint32_t size, uint32_t from, int16_t *rect) {
    return write_block(h, cells, size, from, rect, 1);
}

/* Colours without the characters under them, which the terminal does not say:
 * accepted, since what asks is clearing, and the clearing has the pen's. */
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

/* ---- the ANSI forms, through the code page -------------------------------- */

#define ANSI_PIECE 256

BOOL32 WriteConsoleA(uint64_t h, const char *text, uint32_t len, uint32_t *written, void *reserved) {
    uint32_t at = 0;

    if (!is_console(h)) {
        return 0;
    }
    while (at < len) {
        uint16_t w[ANSI_PIECE];
        uint32_t n = len - at < ANSI_PIECE ? len - at : ANSI_PIECE;
        int32_t got;

        /* Not in the middle of a UTF-8 character, when that is the page. */
        while (GetACP() == 65001u && at + n < len && n > 1u && ((uint8_t)text[at + n] & 0xC0u) == 0x80u) {
            n--;
        }
        got = MultiByteToWideChar(0, 0, text + at, (int32_t)n, w, ANSI_PIECE);
        if (got <= 0 || !WriteConsoleW(h, w, (uint32_t)got, 0, reserved)) {
            return 0;
        }
        at += n;
    }
    if (written) {
        *written = len;
    }
    return 1;
}

BOOL32 ReadConsoleA(uint64_t h, char *buf, uint32_t max, uint32_t *got, void *control) {
    (void)control;
    /* The terminal's own bytes, which are the page's when that is UTF-8. */
    if (!is_console(h)) {
        return 0;
    }
    return ReadFile(h, buf, max, got, 0);
}

/* Records with the character in the page: the union's low byte. */
BOOL32 WriteConsoleInputA(uint64_t h, const con_record_t *records, uint32_t n, uint32_t *written) {
    uint32_t i, one;

    *written = 0;
    for (i = 0; i < n; i++) {
        con_record_t r = records[i];

        if (r.type == CON_KEY_EVENT) {
            char a = (char)r.u.key.ch;

            r.u.key.ch = 0;
            if (a != 0) {
                (void)MultiByteToWideChar(0, 0, &a, 1, &r.u.key.ch, 1);
            }
        }
        if (!WriteConsoleInputW(h, &r, 1u, &one)) {
            return 0;
        }
        *written += one;
    }
    return 1;
}

BOOL32 SetConsoleTitleA(const char *title) {
    uint16_t w[TITLE_MAX];

    if (MultiByteToWideChar(0, 0, title, -1, w, (int32_t)TITLE_MAX) <= 0) {
        return 0;
    }
    return SetConsoleTitleW(w);
}

uint32_t GetConsoleTitleA(char *buf, uint32_t cap) {
    if (cap == 0u || WideCharToMultiByte(0, 0, g_title, -1, buf, (int32_t)cap, 0, 0) <= 0) {
        return 0;
    }
    return (uint32_t)WideCharToMultiByte(0, 0, g_title, -1, 0, 0, 0, 0) - 1u;
}

BOOL32 FillConsoleOutputCharacterA(uint64_t h, char c, uint32_t count, uint32_t pos, uint32_t *done) {
    uint16_t w = (uint8_t)c;

    (void)MultiByteToWideChar(0, 0, &c, 1, &w, 1);
    return FillConsoleOutputCharacterW(h, w, count, pos, done);
}

BOOL32 WriteConsoleOutputCharacterA(uint64_t h, const char *text, uint32_t count, uint32_t pos, uint32_t *done) {
    uint32_t at = 0, part;

    *done = 0;
    if (cells_from(h, pos) < count) {
        count = cells_from(h, pos);
    }
    if (count == 0u) {
        return 0;
    }
    while (at < count) {
        uint16_t w[ANSI_PIECE];
        vibeos_nt_console_info_t ci;
        uint32_t n = count - at < ANSI_PIECE ? count - at : ANSI_PIECE, cell;
        int32_t got = MultiByteToWideChar(0, 0, text + at, (int32_t)n, w, ANSI_PIECE);

        if (got <= 0 || !screen_of(h, &ci)) {
            return 0;
        }
        cell = (pos >> 16) * ci.cols + (pos & 0xFFFFu) + *done;
        if (!write_cells(h, w, 0, (uint32_t)got, ((cell / ci.cols) << 16) | (cell % ci.cols), &part)) {
            return 0;
        }
        *done += part;
        at += n;
    }
    return 1;
}

/* The page the console translates by is the process's, and there is one. */
static BOOL32 set_page(uint32_t cp) {
    if (cp != GetACP()) {
        SetLastError(ERR_INVALID_PARAMETER);
        return 0;
    }
    return 1;
}
BOOL32 SetConsoleCP(uint32_t cp) { return set_page(cp); }
BOOL32 SetConsoleOutputCP(uint32_t cp) { return set_page(cp); }

/* ---- what a terminal cannot do -------------------------------------------- */

static BOOL32 not_here(void) {
    SetLastError(ERR_CALL_NOT_IMPLEMENTED);
    return 0;
}

/* A second screen buffer, and reading back what is drawn. */
uint64_t CreateConsoleScreenBuffer(uint32_t access, uint32_t share, const void *sa, uint32_t flags, void *data) {
    (void)access;
    (void)share;
    (void)sa;
    (void)flags;
    (void)data;
    (void)not_here();
    return INVALID_H;
}

BOOL32 SetConsoleActiveScreenBuffer(uint64_t h) {
    return is_console(h);   /* the one there is, already shown */
}

BOOL32 ReadConsoleOutputCharacterW(uint64_t h, uint16_t *out, uint32_t n, uint32_t pos, uint32_t *got) {
    (void)out;
    (void)n;
    (void)pos;
    *got = 0;
    return is_console(h) && not_here();
}

BOOL32 ReadConsoleOutputCharacterA(uint64_t h, char *out, uint32_t n, uint32_t pos, uint32_t *got) {
    (void)out;
    (void)n;
    (void)pos;
    *got = 0;
    return is_console(h) && not_here();
}

BOOL32 ReadConsoleOutputAttribute(uint64_t h, uint16_t *out, uint32_t n, uint32_t pos, uint32_t *got) {
    (void)out;
    (void)n;
    (void)pos;
    *got = 0;
    return is_console(h) && not_here();
}

BOOL32 WriteConsoleOutputAttribute(uint64_t h, const uint16_t *attr, uint32_t n, uint32_t pos, uint32_t *done) {
    (void)attr;
    (void)n;
    (void)pos;
    *done = 0;
    return is_console(h) && not_here();
}

BOOL32 ReadConsoleOutputW(uint64_t h, uint16_t *cells, uint32_t size, uint32_t to, int16_t *rect) {
    (void)cells;
    (void)size;
    (void)to;
    (void)rect;
    return is_console(h) && not_here();
}

BOOL32 ReadConsoleOutputA(uint64_t h, uint16_t *cells, uint32_t size, uint32_t to, int16_t *rect) {
    return ReadConsoleOutputW(h, cells, size, to, rect);
}

/* Moving a rectangle of cells needs what they hold. */
BOOL32 ScrollConsoleScreenBufferW(uint64_t h, const int16_t *rect, const int16_t *clip, uint32_t to,
                                  const uint16_t *fill) {
    (void)rect;
    (void)clip;
    (void)to;
    (void)fill;
    return is_console(h) && not_here();
}

BOOL32 ScrollConsoleScreenBufferA(uint64_t h, const int16_t *rect, const int16_t *clip, uint32_t to,
                                  const uint16_t *fill) {
    return ScrollConsoleScreenBufferW(h, rect, clip, to, fill);
}

/* Who else is on this terminal, and an interrupt for a group of them: the
 * kernel has no service that says either to a Windows program. */
uint32_t GetConsoleProcessList(uint32_t *pids, uint32_t max) {
    (void)pids;
    (void)max;
    (void)not_here();
    return 0;
}

BOOL32 GenerateConsoleCtrlEvent(uint32_t event, uint32_t group) {
    (void)event;
    (void)group;
    return not_here();
}
