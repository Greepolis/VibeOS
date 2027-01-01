/* SPDX-License-Identifier: GPL-3.0-or-later */
/* user32's windows and messages on the host (docs/abi/windows.md W9 step 1): the file the
 * DLL is built from, with threads, a clock and a lock of the host's under it. What is
 * compared with is what Windows does - the order of its messages above all. */

#define _GNU_SOURCE
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "../../user/win/include/vibeos_window.h"

/* ---- the machine ------------------------------------------------------------------------ */

typedef struct { pthread_mutex_t m; pthread_cond_t c; int set; } event_t;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static __thread uint32_t g_tid;
static __thread int g_held;
static uint32_t g_tids, g_skew, g_err, g_events;
static int g_fail, g_checks, g_out_held, g_alloc_left = -1;
static int64_t g_blocks;

void *uh_alloc(size_t n) {
    if (g_alloc_left == 0) {
        return NULL;
    }
    g_alloc_left -= g_alloc_left > 0;
    __sync_fetch_and_add(&g_blocks, 1);
    return calloc(1, n);
}
void uh_free(void *p) {
    if (p) {
        __sync_fetch_and_sub(&g_blocks, 1);
    }
    free(p);
}
void uh_lock(void) { pthread_mutex_lock(&g_lock); g_held = 1; }   /* not recursive, on purpose */
void uh_unlock(void) { g_held = 0; pthread_mutex_unlock(&g_lock); }
uint32_t uh_tid(void) { return g_tid ? g_tid : (g_tid = __sync_add_and_fetch(&g_tids, 1)); }
uint32_t uh_pid(void) { return 77; }
uint32_t uh_now(void) {
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint32_t)(t.tv_sec * 1000 + t.tv_nsec / 1000000) + g_skew;
}
uint64_t uh_event(void) {
    event_t *e = calloc(1, sizeof(*e));

    pthread_mutex_init(&e->m, NULL);
    pthread_cond_init(&e->c, NULL);
    __sync_fetch_and_add(&g_events, 1);
    return (uint64_t)(uintptr_t)e;
}
void uh_event_close(uint64_t ev) { __sync_fetch_and_sub(&g_events, 1); free((void *)(uintptr_t)ev); }
void uh_wake(uint64_t ev) {
    event_t *e = (event_t *)(uintptr_t)ev;

    pthread_mutex_lock(&e->m);
    e->set = 1;
    pthread_cond_signal(&e->c);
    pthread_mutex_unlock(&e->m);
}
void uh_wait(uint64_t ev, uint32_t ms) {
    event_t *e = (event_t *)(uintptr_t)ev;
    struct timespec t;
    int r = 0;

    clock_gettime(CLOCK_REALTIME, &t);
    ms = ms > 5000u ? 5000u : ms;      /* a wait for ever that is a defect ends, and says so */
    t.tv_sec += ms / 1000u;
    t.tv_nsec += (long)(ms % 1000u) * 1000000;
    t.tv_sec += t.tv_nsec / 1000000000;
    t.tv_nsec %= 1000000000;
    pthread_mutex_lock(&e->m);
    while (!e->set && !r) {
        r = pthread_cond_timedwait(&e->c, &e->m, &t);
    }
    e->set = 0;
    pthread_mutex_unlock(&e->m);
    if (r && ms == 5000u) {
        printf("FAIL: a wait nobody ended\n");
        exit(1);
    }
}
void uh_error(uint32_t e) { g_err = e; }
uint64_t uh_dc(uint64_t wnd) { return wnd + 1u; }
void uh_dc_done(uint64_t wnd, uint64_t dc) { (void)wnd, (void)dc; }

/* ---- the calls --------------------------------------------------------------------------- */

uint16_t RegisterClassW(const uclass_t *), RegisterClassExA(const uclassex_t *), RegisterClassA(const uclass_t *);
ubool_t UnregisterClassW(const uint16_t *, uint64_t), GetClassInfoW(uint64_t, const uint16_t *, uclass_t *);
uint32_t RegisterWindowMessageA(const char *), RegisterWindowMessageW(const uint16_t *);
uint64_t CreateWindowExA(uint32_t, const char *, const char *, uint32_t, int32_t, int32_t, int32_t, int32_t, uint64_t, uint64_t, uint64_t, void *);
uint64_t CreateWindowExW(uint32_t, const uint16_t *, const uint16_t *, uint32_t, int32_t, int32_t, int32_t, int32_t, uint64_t, uint64_t, uint64_t, void *);
int64_t DefWindowProcW(uint64_t, uint32_t, uint64_t, int64_t), DefWindowProcA(uint64_t, uint32_t, uint64_t, int64_t);
int64_t SendMessageA(uint64_t, uint32_t, uint64_t, int64_t), SendMessageW(uint64_t, uint32_t, uint64_t, int64_t);
int64_t SendMessageTimeoutW(uint64_t, uint32_t, uint64_t, int64_t, uint32_t, uint32_t, uint64_t *);
ubool_t SendNotifyMessageW(uint64_t, uint32_t, uint64_t, int64_t), InSendMessage(void), ReplyMessage(int64_t);
ubool_t PostMessageW(uint64_t, uint32_t, uint64_t, int64_t), PostThreadMessageW(uint32_t, uint32_t, uint64_t, int64_t);
ubool_t PostMessageA(uint64_t, uint32_t, uint64_t, int64_t);
ubool_t GetMessageW(umsg_t *, uint64_t, uint32_t, uint32_t), PeekMessageW(umsg_t *, uint64_t, uint32_t, uint32_t, uint32_t);
ubool_t PeekMessageA(umsg_t *, uint64_t, uint32_t, uint32_t, uint32_t), TranslateMessage(const umsg_t *);
int64_t DispatchMessageW(const umsg_t *);
void PostQuitMessage(int32_t);
uint64_t SetTimer(uint64_t, uint64_t, uint32_t, timerproc_t);
ubool_t KillTimer(uint64_t, uint64_t), DestroyWindow(uint64_t), ShowWindow(uint64_t, int32_t), IsWindow(uint64_t);
ubool_t InvalidateRect(uint64_t, const urect_t *, ubool_t), ValidateRect(uint64_t, const urect_t *), UpdateWindow(uint64_t);
ubool_t GetUpdateRect(uint64_t, urect_t *, ubool_t), IsWindowVisible(uint64_t), IsIconic(uint64_t), IsZoomed(uint64_t);
uint64_t BeginPaint(uint64_t, upaint_t *);
ubool_t EndPaint(uint64_t, const upaint_t *), SetWindowPos(uint64_t, uint64_t, int32_t, int32_t, int32_t, int32_t, uint32_t);
ubool_t GetWindowRect(uint64_t, urect_t *), GetClientRect(uint64_t, urect_t *), AdjustWindowRectEx(urect_t *, uint32_t, ubool_t, uint32_t);
ubool_t ClientToScreen(uint64_t, upoint_t *), ScreenToClient(uint64_t, upoint_t *), EnableWindow(uint64_t, ubool_t);
uint64_t SetFocus(uint64_t), GetFocus(void), GetActiveWindow(void), GetWindow(uint64_t, uint32_t), GetParent(uint64_t);
uint64_t GetAncestor(uint64_t, uint32_t), SetParent(uint64_t, uint64_t), FindWindowW(const uint16_t *, const uint16_t *);
uint64_t FindWindowA(const char *, const char *), GetDlgItem(uint64_t, int32_t), SetCapture(uint64_t), GetCapture(void);
ubool_t IsChild(uint64_t, uint64_t), EnumWindows(enumproc_t, int64_t), EnumChildWindows(uint64_t, enumproc_t, int64_t);
int32_t GetClassNameA(uint64_t, char *, int32_t), GetWindowTextA(uint64_t, char *, int32_t), GetWindowTextW(uint64_t, uint16_t *, int32_t);
ubool_t SetWindowTextA(uint64_t, const char *), SetKeyboardState(uint8_t *);
int64_t SetWindowLongPtrW(uint64_t, int32_t, int64_t), GetWindowLongPtrW(uint64_t, int32_t);
int32_t GetWindowLongW(uint64_t, int32_t), SetWindowLongW(uint64_t, int32_t, int32_t);
uint64_t GetClassLongPtrW(uint64_t, int32_t);
uint32_t GetWindowThreadProcessId(uint64_t, uint32_t *);
int64_t CallWindowProcW(wndproc_t, uint64_t, uint32_t, uint64_t, int64_t);

#define CHECK(cond, ...)                                       \
    do {                                                       \
        g_checks++;                                            \
        if (!(cond)) {                                         \
            g_fail++;                                          \
            printf("FAIL %s:%d: ", __func__, __LINE__);        \
            printf(__VA_ARGS__);                               \
            printf("\n");                                      \
        }                                                      \
    } while (0)

#define OVERLAPPED 0x00CF0000u
#define CHILD      (WS_CHILD | WS_VISIBLE)

/* ---- what the windows heard --------------------------------------------------------------- */

static struct { uint64_t w; uint32_t m; } g_log[512];
static uint32_t g_n;
static int64_t g_refuse_create, g_refuse_nc = 1;
static uint64_t g_last_wp;
static int64_t g_last_lp;

static int64_t proc(uint64_t w, uint32_t m, uint64_t wp, int64_t lp) {
    g_out_held += g_held;        /* a program's code under the lock is a deadlock to come */
    if (g_n < 512u) {
        g_log[g_n].w = w;
        g_log[g_n++].m = m;
    }
    if (m == WM_CREATE && g_refuse_create) {
        return g_refuse_create;
    }
    if (m == WM_NCCREATE && !g_refuse_nc) {
        return 0;
    }
    if (m >= WM_USER && m < 0x8000u) {
        g_last_wp = wp;
        g_last_lp = lp;
        return (int64_t)wp * 2;
    }
    if (m == WM_SIZE || m == WM_MOVE) {
        g_last_lp = lp;
    }
    return DefWindowProcW(w, m, wp, lp);
}

static char g_heard[256];

static int64_t proc_a(uint64_t w, uint32_t m, uint64_t wp, int64_t lp) {
    if ((m == WM_SETTEXT && lp) || m == WM_NCCREATE) {
        const char *s = m == WM_SETTEXT ? (const char *)(intptr_t)lp : ((const ucreate_t *)(intptr_t)lp)->name;

        snprintf(g_heard, sizeof(g_heard), "%s", s ? s : "(none)");
    }
    return DefWindowProcA(w, m, wp, lp);
}

/* The messages of `w`, or of any for 0, exactly these in this order. */
static int heard(uint64_t w, const uint32_t *want, uint32_t n) {
    uint32_t k = 0;
    int ok = 1;

    for (uint32_t i = 0; i < g_n; i++) {
        if (w && g_log[i].w != w) {
            continue;
        }
        ok &= k < n && g_log[i].m == want[k];
        k++;
    }
    if (!ok || k != n) {
        printf("  heard:");
        for (uint32_t i = 0; i < g_n; i++) {
            if (!w || g_log[i].w == w) {
                printf(" %04x", g_log[i].m);
            }
        }
        printf("\n");
    }
    return ok && k == n;
}
#define HEARD(w, ...) heard(w, (const uint32_t[]){__VA_ARGS__}, sizeof((const uint32_t[]){__VA_ARGS__}) / 4u)

static uint32_t times(uint32_t m) {
    uint32_t k = 0;

    for (uint32_t i = 0; i < g_n; i++) {
        k += g_log[i].m == m;
    }
    return k;
}

static uint64_t make(uint32_t style, uint64_t parent, uint64_t id) {
    return CreateWindowExW(0, u"Plain", u"title", style, 10, 20, 300, 200, parent, id, 1, NULL);
}

static void classes(void) {
    uclass_t c = {.proc = proc, .cls_extra = 8, .wnd_extra = 16, .instance = 1, .cls_name = u"Plain"};
    uclassex_t x = {.size = sizeof(x), .proc = proc_a, .instance = 1, .cls_name = "Narrow"}, bad = x;
    uclass_t got;
    uint16_t a;
    uint64_t w;

    a = RegisterClassW(&c);
    CHECK(a >= 0xC000u, "a class has an atom: %x", a);
    CHECK(RegisterClassW(&c) == 0 && g_err == UERR_CLASS_EXISTS, "twice is refused");
    c.cls_name = u"PLAIN";
    CHECK(RegisterClassW(&c) == 0 && g_err == UERR_CLASS_EXISTS, "and so is another case");
    c.instance = 2;
    CHECK(RegisterClassW(&c) == a, "another module's is its own, by the same name");
    CHECK(UnregisterClassW(u"plain", 2), "and goes");
    CHECK(!UnregisterClassW(u"plain", 2) && g_err == UERR_CLASS_MISSING, "once");
    bad.size = 72;
    CHECK(RegisterClassExA(&bad) == 0 && g_err == UERR_INVALID_PARAMETER, "a size that is not its own");
    CHECK(RegisterClassExA(&x) != 0, "the narrow kind");
    c.wnd_extra = -1;
    c.instance = 3;
    CHECK(RegisterClassW(&c) == 0, "less than no extra bytes");
    CHECK(GetClassInfoW(1, u"plain", &got) == a && got.proc == proc && got.wnd_extra == 16, "what was registered");
    CHECK(!GetClassInfoW(1, u"Nobody", &got) && g_err == UERR_CLASS_MISSING, "what was not");
    CHECK(CreateWindowExW(0, u"Nobody", u"", 0, 0, 0, 1, 1, 0, 0, 1, NULL) == 0 && g_err == UERR_NO_CLASS, "no class, no window");
    w = CreateWindowExW(0, (const uint16_t *)(uintptr_t)a, u"", 0, 0, 0, 1, 1, 0, 0, 1, NULL);
    CHECK(w != 0, "a class by its atom");
    CHECK(!UnregisterClassW(u"Plain", 1) && g_err == UERR_CLASS_IN_USE, "a class with a window stays");
    CHECK(GetClassLongPtrW(w, -32) == a && GetClassLongPtrW(w, -20) == 8, "what a window says of its class");
    CHECK(DestroyWindow(w), "destroyed");
    CHECK(RegisterWindowMessageA("Hello") == RegisterWindowMessageW(u"hello"), "one number for a name in both widths");
    CHECK(RegisterWindowMessageA("") == 0, "and none for no name");
}

static void making(void) {
    uint32_t before;
    uint64_t w, c, d;
    urect_t r;

    g_n = 0;
    w = make(OVERLAPPED, 0, 0);
    CHECK(HEARD(w, WM_GETMINMAXINFO, WM_NCCREATE, WM_NCCALCSIZE, WM_CREATE), "what a window hears when it is made");
    CHECK(GetWindowRect(w, &r) && r.left == 10 && r.top == 20 && r.right == 310 && r.bottom == 220, "where it was asked to be");
    r = (urect_t){0, 0, 640, 480};
    CHECK(AdjustWindowRectEx(&r, OVERLAPPED, 0, 0) && r.left == -8 && r.top == -31 && r.right == 648 && r.bottom == 488,
          "Windows 10's frame: %d %d %d %d", r.left, r.top, r.right, r.bottom);
    CHECK(GetClientRect(w, &r) && r.right == 300 - 16 && r.bottom == 200 - 39, "the client area is the rest: %d %d", r.right, r.bottom);

    g_n = 0;
    CHECK(ShowWindow(w, 5) == 0, "it was not visible");
    CHECK(HEARD(w, WM_SHOWWINDOW, WM_WINDOWPOSCHANGING, WM_NCACTIVATE, WM_ACTIVATE, WM_SETFOCUS, WM_WINDOWPOSCHANGED, WM_SIZE, WM_MOVE),
          "and when it is shown");
    CHECK(GetActiveWindow() == w && GetFocus() == w, "it is in front");
    g_n = 0;
    CHECK(ShowWindow(w, 5) == 1 && g_n == 0, "shown twice says nothing");

    g_n = 0;
    c = make(CHILD, w, 42);
    CHECK(HEARD(c, WM_NCCREATE, WM_NCCALCSIZE, WM_CREATE, WM_SIZE, WM_MOVE, WM_SHOWWINDOW, WM_WINDOWPOSCHANGING, WM_WINDOWPOSCHANGED),
          "a child's");
    CHECK(HEARD(w, WM_PARENTNOTIFY), "and its parent's");
    CHECK(GetDlgItem(w, 42) == c && GetParent(c) == w && IsChild(w, c) && !IsChild(c, w), "they know each other");
    CHECK(make(CHILD, 0, 0) == 0 && g_err == UERR_TLW_WITH_CHILD, "a child of nobody");
    CHECK(make(CHILD, 0xDEAD, 0) == 0 && g_err == UERR_INVALID_WINDOW, "or of what is not a window");
    d = make(CHILD, c, 7);

    before = g_n = 0;
    CHECK(DestroyWindow(w), "destroyed");
    for (uint32_t i = 0; i < g_n; i++) {   /* down with WM_DESTROY, up with WM_NCDESTROY */
        static uint32_t step;
        const struct { uint64_t w; uint32_t m; } want[] = {{w, WM_DESTROY}, {c, WM_DESTROY}, {d, WM_DESTROY},
                                                           {d, WM_NCDESTROY}, {c, WM_NCDESTROY}, {w, WM_NCDESTROY}};
        if (g_log[i].m == WM_DESTROY || g_log[i].m == WM_NCDESTROY) {
            CHECK(step < 6u && g_log[i].w == want[step].w && g_log[i].m == want[step].m, "the order of the end, at %u", step);
            step++;
            before = step;
        }
    }
    CHECK(before == 6u, "and all of it: %u", before);
    CHECK(!IsWindow(w) && !IsWindow(c) && !IsWindow(d) && GetFocus() == 0 && GetActiveWindow() == 0, "nothing is left");
    CHECK(!DestroyWindow(w) && g_err == UERR_INVALID_WINDOW, "twice");
    CHECK(!DestroyWindow(USER_DESKTOP), "the desktop stays");

    g_refuse_create = -1;
    g_n = 0;
    CHECK(make(0, 0, 0) == 0 && times(WM_DESTROY) == 1 && times(WM_NCDESTROY) == 1, "-1 from WM_CREATE");
    g_refuse_create = 0;
    g_refuse_nc = 0;
    CHECK(make(0, 0, 0) == 0, "0 from WM_NCCREATE");
    g_refuse_nc = 1;
    w = make(0, 0, 0);
    c = make(WS_POPUP, w, 0);
    CHECK(GetWindow(c, 4) == w && GetParent(c) == w && GetAncestor(c, 1) == USER_DESKTOP && GetAncestor(c, 3) == w, "an owner is not a parent");
    CHECK(DestroyWindow(w) && !IsWindow(c), "but takes it along");
    for (int i = 0; i < 20; i++) {       /* whichever allocation fails, nothing is half made */
        g_alloc_left = i;
        w = CreateWindowExA(0, "Plain", "x", OVERLAPPED | WS_VISIBLE, 0, 0, 9, 9, 0, 0, 1, NULL);
        g_alloc_left = -1;
        if (w) {
            CHECK(DestroyWindow(w), "made with %d", i);
        }
    }
}

static void text(void) {
    char a[16];
    uint16_t b[16];
    uint64_t w = CreateWindowExW(0, u"Narrow", u"caff\u00e8 \u20ac", 0, 0, 0, 9, 9, 0, 0, 1, NULL);

    CHECK(!strcmp(g_heard, "caff\xe8 \x80"), "a narrow procedure is given narrow text: %s", g_heard);
    CHECK(GetWindowTextW(w, b, 16) == 7 && b[4] == 0xE8 && b[6] == 0x20AC && b[7] == 0, "and the text comes back wide");
    CHECK(SetWindowTextA(w, "ab\x80") && GetWindowTextA(w, a, 16) == 3 && !strcmp(a, "ab\x80"), "narrow both ways");
    CHECK(GetWindowTextA(w, a, 3) == 2 && !strcmp(a, "ab"), "cut to the room there is");
    CHECK(GetClassNameA(w, a, 16) == 6 && !strcmp(a, "Narrow"), "the class's name");
    CHECK(FindWindowA("narrow", NULL) == w && FindWindowA("Narrow", "AB\x80") == w && !FindWindowA("Narrow", "no"), "found");
    DestroyWindow(w);
    w = CreateWindowExA(0, "Plain", "a\x93", 0, 0, 0, 9, 9, 0, 0, 1, NULL);
    CHECK(GetWindowTextW(w, b, 16) == 2 && b[1] == 0x201C, "a narrow title for a wide window");
    DestroyWindow(w);
}

static void words(void) {
    uint64_t w = make(0, 0, 0);

    CHECK(SetWindowLongPtrW(w, 8, 0x1122334455667788ll) == 0 && GetWindowLongPtrW(w, 8) == 0x1122334455667788ll, "the window's own bytes");
    g_err = 0;
    CHECK(GetWindowLongPtrW(w, 9) == 0 && g_err == UERR_INVALID_INDEX, "one past them");
    CHECK(GetWindowLongW(w, 12) == 0x11223344, "half of them");
    CHECK(SetWindowLongPtrW(w, -21, 5) == 0 && SetWindowLongPtrW(w, -21, 6) == 5, "the program's word");
    CHECK(GetWindowLongPtrW(w, -4) == (int64_t)(intptr_t)proc && SetWindowLongPtrW(w, -4, (int64_t)(intptr_t)DefWindowProcW) == (int64_t)(intptr_t)proc &&
              SendMessageW(w, WM_USER, 4, 0) == 0 && CallWindowProcW(proc, w, WM_USER, 4, 0) == 8, "a procedure put in front of another");
    CHECK(GetWindowLongW(w, -4) == 0 && g_err == UERR_INVALID_INDEX, "a pointer does not fit in half a word");
    SetWindowLongPtrW(w, -4, (int64_t)(intptr_t)proc);
    g_n = 0;
    SetWindowLongW(w, -16, GetWindowLongW(w, -16) | 0x10);
    CHECK(HEARD(w, WM_STYLECHANGING, WM_STYLECHANGED) && (GetWindowLongW(w, -16) & 0x10), "a style changed is told");
    DestroyWindow(w);
}

static uint32_t g_ticks;
static void tick(uint64_t w, uint32_t m, uint64_t id, uint32_t now) { (void)w, (void)now; g_ticks += m == WM_TIMER && id != 0u; }

static void queue(void) {
    uint64_t w = make(OVERLAPPED, 0, 0), c = make(CHILD, w, 1), id;
    uint8_t keys[256] = {0};
    umsg_t m;

    while (PeekMessageW(&m, 0, 0, 0, 1)) {
    }
    PostQuitMessage(9);
    PostMessageW(w, WM_USER + 1, 1, 0);
    PostMessageW(c, WM_USER + 2, 2, 0);
    PostThreadMessageW(uh_tid(), WM_USER + 3, 3, 0);
    CHECK(PeekMessageW(&m, 0, WM_USER + 3, WM_USER + 3, 0) && m.wp == 3 && m.wnd == 0, "one by its number, left there");
    CHECK(PeekMessageW(&m, c, 0, 0, 1) && m.wp == 2, "one by its window");
    CHECK(!PeekMessageW(&m, c, WM_USER, WM_USER + 9, 1) || m.msg == WM_QUIT, "and only that");
    PostQuitMessage(9);
    CHECK(PeekMessageW(&m, ~0ull, 0, 0, 1) && m.wp == 3, "one of no window");
    CHECK(GetMessageW(&m, 0, 0, 0) == 1 && m.wp == 1, "what was posted comes before the end");
    CHECK(GetMessageW(&m, 0, 0, 0) == 0 && m.msg == WM_QUIT && m.wp == 9, "the end");
    CHECK(!PeekMessageW(&m, 0, 0, 0, 1), "once");
    CHECK(GetMessageW(&m, 0xBAD, 0, 0) == -1 && g_err == UERR_INVALID_WINDOW, "-1 for no window");
    CHECK(!PostMessageW(0xBAD, WM_USER, 0, 0) && g_err == UERR_INVALID_WINDOW, "nobody to post to");
    CHECK(!PostThreadMessageW(9999, WM_USER, 0, 0) && g_err == UERR_NO_THREAD, "no such thread");

    ShowWindow(w, 5);
    CHECK(GetMessageW(&m, 0, 0, 0) == 1 && m.msg == WM_PAINT && m.wnd == w, "a window to paint");
    DispatchMessageW(&m);
    CHECK(GetMessageW(&m, 0, 0, 0) == 1 && m.msg == WM_PAINT && m.wnd == c, "then its child");
    DispatchMessageW(&m);
    CHECK(!PeekMessageW(&m, 0, 0, 0, 1), "once each");
    CHECK(InvalidateRect(c, &(urect_t){5, 6, 7, 9999}, 1) && GetUpdateRect(c, &(urect_t){0}, 0), "a part of one");
    {
        upaint_t ps;

        g_n = 0;
        CHECK(BeginPaint(c, &ps) && ps.paint.left == 5 && ps.paint.bottom == 200 && ps.erase && HEARD(c, WM_ERASEBKGND), "cut to the window, to erase");
        CHECK(EndPaint(c, &ps), "painted");
    }
    g_n = 0;
    InvalidateRect(c, NULL, 0);
    PostMessageW(w, WM_USER, 0, 0);
    CHECK(GetMessageW(&m, 0, 0, 0) == 1 && m.msg == WM_USER, "painting waits for what was posted");
    CHECK(UpdateWindow(c) && times(WM_PAINT) == 1 && !PeekMessageW(&m, 0, 0, 0, 1), "painted at once");

    CHECK(SetTimer(w, 5, 30, NULL) == 5, "a timer");
    CHECK(!PeekMessageW(&m, 0, 0, 0, 1), "not yet");
    CHECK(GetMessageW(&m, 0, 0, 0) == 1 && m.msg == WM_TIMER && m.wp == 5 && m.wnd == w, "its time comes");
    CHECK(KillTimer(w, 5) && !KillTimer(w, 5), "and it goes, once");
    id = SetTimer(0, 0, 1, tick);
    CHECK(id && GetMessageW(&m, 0, 0, 0) == 1 && m.lp && (DispatchMessageW(&m), g_ticks == 1), "one with a procedure");
    KillTimer(0, id);
    CHECK(DispatchMessageW(&m) == 0 && g_ticks == 1, "which is not called for a timer that is gone");
    g_skew = 0u - uh_now() - 20u;        /* the clock turns over in twenty milliseconds */
    SetTimer(w, 6, 50, NULL);
    CHECK(!PeekMessageW(&m, 0, 0, 0, 1) && GetMessageW(&m, 0, 0, 0) == 1 && m.wp == 6, "across the clock's end");
    g_skew = 0;

    m = (umsg_t){.wnd = w, .msg = WM_KEYDOWN, .wp = 'A'};
    TranslateMessage(&m);
    CHECK(PeekMessageW(&m, 0, 0, 0, 1) && m.msg == WM_CHAR && m.wp == 'a', "a key makes a character");
    keys[0x10] = 0x80;
    SetKeyboardState(keys);
    m = (umsg_t){.wnd = w, .msg = WM_KEYDOWN, .wp = 'A'};
    TranslateMessage(&m);
    CHECK(PeekMessageW(&m, 0, 0, 0, 1) && m.wp == 'A', "another with Shift");
    PostMessageA(w, WM_CHAR, 0x80, 0);
    CHECK(PeekMessageW(&m, 0, 0, 0, 0) && m.wp == 0x20AC && PeekMessageA(&m, 0, 0, 0, 1) && m.wp == 0x80, "in the reader's width");
    for (uint32_t i = 0; i < 10000u; i++) {
        PostMessageW(w, WM_USER, 0, 0);
    }
    CHECK(!PostMessageW(w, WM_USER, 0, 0) && g_err == UERR_QUOTA, "a queue nobody reads is full");
    DestroyWindow(w);
    CHECK(!PeekMessageW(&m, 0, 0, 0, 1), "a window's messages go with it");
    PostThreadMessageW(uh_tid(), WM_USER, 1, 0);
    CHECK(PeekMessageW(&m, 0, 0, 0, 1) && m.wp == 1, "and the queue still works");
}

static void places(void) {
    uint64_t a = make(OVERLAPPED, 0, 0), b = make(OVERLAPPED, 0, 0), c = make(CHILD, a, 1);
    upoint_t p = {0, 0};
    urect_t r, s;

    CHECK(GetWindow(a, 3) == b && GetWindow(b, 2) == a, "the last made is on top");
    SetWindowPos(a, 0, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    CHECK(GetWindow(b, 3) == a, "raised");
    SetWindowPos(b, (uint64_t)-1ll, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    SetWindowPos(a, 0, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    CHECK(GetWindow(b, 2) == a, "never above a topmost one");
    g_n = 0;
    SetWindowPos(a, 0, 50, 60, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    CHECK(HEARD(a, WM_WINDOWPOSCHANGING, WM_WINDOWPOSCHANGED, WM_MOVE), "moved");
    CHECK(g_last_lp == ((60 + 31) << 16 | (50 + 8)), "WM_MOVE says where the client area is: %llx", (long long)g_last_lp);
    g_n = 0;
    SetWindowPos(a, 0, 0, 0, 400, 300, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    CHECK(HEARD(a, WM_WINDOWPOSCHANGING, WM_NCCALCSIZE, WM_WINDOWPOSCHANGED, WM_SIZE), "resized");
    CHECK(g_last_lp == ((300 - 39) << 16 | (400 - 16)), "WM_SIZE says how big");
    CHECK(ClientToScreen(c, &p) && p.x == 50 + 8 + 10 && p.y == 60 + 31 + 20 && ScreenToClient(c, &p) && !p.x && !p.y, "through two windows");
    GetWindowRect(a, &r);
    ShowWindow(a, 3);
    CHECK(IsZoomed(a) && GetWindowRect(a, &s) && s.left == -8 && s.right == USER_SCREEN_W + 8, "as large as the screen");
    ShowWindow(a, 6);
    CHECK(IsIconic(a) && !IsZoomed(a), "put away");
    ShowWindow(a, 9);
    CHECK(GetWindowRect(a, &s) && !memcmp(&r, &s, sizeof(r)), "and back where it was");
    CHECK(SetParent(a, c) == 0 && g_err == UERR_INVALID_PARAMETER, "nobody is under their own child");
    CHECK(SetParent(c, b) == a && GetAncestor(c, 2) == b, "moved to another");
    CHECK(SetFocus(c) != c && GetActiveWindow() == b && GetFocus() == c, "the focus is a child's, the front its window's");
    CHECK(EnableWindow(c, 0) == 0 && GetFocus() == 0 && SetFocus(c) == 0 && GetFocus() == 0 && EnableWindow(c, 1) == 1, "not one that is off");
    SetCapture(c);
    ShowWindow(b, 5);
    CHECK(GetCapture() == c && IsWindowVisible(c) && ShowWindow(b, 0) && !IsWindowVisible(c), "a child is hidden with its parent");
    DestroyWindow(b);
    CHECK(!IsWindow(c) && GetCapture() == 0, "and holds nothing when it is gone");
    DestroyWindow(a);
}

static uint32_t g_seen;
static ubool_t destroy_it(uint64_t w, int64_t lp) { (void)lp; g_seen++; DestroyWindow(w); return 1; }

static void many(void) {
    uint64_t w[300], first;
    uint32_t distinct = 0;

    for (uint32_t i = 0; i < 300u; i++) {
        w[i] = make(0, 0, 0);
    }
    CHECK(EnumWindows(destroy_it, 0) && g_seen == 300, "walked while it is destroyed: %u", g_seen);
    first = make(0, 0, 0);
    for (uint32_t i = 0; i < 9000u; i++) {   /* every slot used twice over */
        uint64_t x;

        DestroyWindow(i ? w[0] : first);
        x = w[0] = make(0, 0, 0);
        distinct += x != first && x != 0u;
    }
    CHECK(distinct == 9000u && !IsWindow(first), "a handle that is gone is nobody else's");
    DestroyWindow(w[0]);
}

/* ---- two threads ------------------------------------------------------------------------- */

static uint64_t g_main, g_other;
static volatile int g_ready;

static volatile int g_late;

static int64_t asks_back(uint64_t w, uint32_t m, uint64_t wp, int64_t lp) {
    if (m == WM_USER + 7) {              /* the asker is waiting, and has to answer this */
        return InSendMessage() ? SendMessageW(g_main, WM_USER, wp + 1, 0) : -1;
    }
    if (m == WM_USER + 8) {
        ReplyMessage(55);
        g_last_wp = 1234;
        return 66;
    }
    if (m == WM_USER + 10) {
        g_late++;
    }
    if (m == WM_USER + 9) {
        nanosleep(&(struct timespec){0, 80000000}, NULL);
        return 1;
    }
    return DefWindowProcW(w, m, wp, lp);
}

static void *other(void *arg) {
    umsg_t m;

    (void)arg;
    g_other = make(0, 0, 0);
    SetWindowLongPtrW(g_other, -4, (int64_t)(intptr_t)asks_back);
    SetTimer(g_other, 1, 1000, NULL);
    g_ready = 1;
    while (GetMessageW(&m, 0, 0, 0) > 0) {
        DispatchMessageW(&m);
    }
    user_thread_gone();
    return NULL;
}

static void threads(void) {
    uint64_t r = 7;
    pthread_t t;
    umsg_t m;
    uint32_t pid = 0;

    g_main = make(0, 0, 0);
    pthread_create(&t, NULL, other, NULL);
    while (!g_ready) {
        nanosleep(&(struct timespec){0, 1000000}, NULL);
    }
    CHECK(GetWindowThreadProcessId(g_other, &pid) != uh_tid() && pid == 77, "another thread's");
    CHECK(!DestroyWindow(g_other) && g_err == UERR_OTHER_THREAD, "is not this one's to destroy");
    CHECK(SendMessageW(g_other, WM_USER + 7, 10, 0) == 22, "asked, asks back, and answers");
    CHECK(SendMessageW(g_other, WM_USER + 8, 0, 0) == 55, "answers before it is done");
    CHECK(!SendMessageTimeoutW(g_other, WM_USER + 9, 0, 0, 0, 20, &r) && g_err == UERR_TIMEOUT, "is not waited for longer than said");
    CHECK(!SendMessageTimeoutW(g_other, WM_USER + 10, 0, 0, 0, 1, &r) && r == 0, "nor is what it has not begun");
    CHECK(SendMessageW(g_other, WM_USER + 7, 20, 0) == 42 && g_late == 0, "which it never gets, and is still there");
    CHECK(SendNotifyMessageW(g_other, WM_USER + 7, 1, 0), "told without waiting");
    for (int i = 0; i < 50 && g_last_wp != 2u; i++) {
        nanosleep(&(struct timespec){0, 2000000}, NULL);
        (void)PeekMessageW(&m, 0, WM_NULL, WM_NULL + 1u, 0);
    }
    CHECK(g_last_wp == 2u, "and what it asks is answered while this one looks for messages");
    PostMessageW(g_other, WM_QUIT, 0, 0);
    pthread_join(t, NULL);
    CHECK(!IsWindow(g_other), "its windows go with the thread");
    CHECK(!SendMessageTimeoutW(g_other, WM_USER, 0, 0, 0, 100, &r) && g_err == UERR_INVALID_WINDOW, "and nobody waits for them");
    DestroyWindow(g_main);
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    CHECK(user_start(), "the desktop");
    classes();
    making();
    text();
    words();
    queue();
    places();
    many();
    threads();
    CHECK(g_out_held == 0, "a window procedure ran under the lock");
    user_thread_gone();
    CHECK(g_events == 0, "every queue gave its event back");
    CHECK(g_blocks < 12, "what is left is the desktop, the classes and the names: %lld", (long long)g_blocks);
    printf("window: %d checks, %d failed\n", g_checks, g_fail);
    return g_fail != 0;
}
