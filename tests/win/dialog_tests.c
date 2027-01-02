/* SPDX-License-Identifier: GPL-3.0-or-later */
/* user32's controls and dialogs on the host (docs/abi/windows.md W9 step 4): the DLL's own
 * files and its own gdi32, with a picture in place of the compositor's. Keys and the mouse
 * come in where the compositor's do, so what is tested is the whole way to WM_COMMAND. */

#define _GNU_SOURCE
#include "user_machine.h"

#include "../../user/win/include/vibeos_con_input.h"
#include "../../user/win/include/vibeos_user32.h"

#define CHECK(c, ...) do { g_checks++; if (!(c)) { g_fail++; printf("FAIL %s:%d: ", __func__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

/* ---- gdi32's machine, and the picture ------------------------------------------------------ */

void gdi_start(void);
void *ga_alloc(size_t n) { return calloc(1, n); }
void ga_free(void *p) { free(p); }
uint32_t gh_fonts(const uint16_t *name, uint32_t from) { (void)name; (void)from; return 0; }
void gh_error(uint32_t e) { g_err = e; }
int gh_copy_out(void *to, const void *from, uint32_t n) { memcpy(to, from, n); return 1; }

/* user32.c's, which is not of the host's. */
uint16_t *CharUpperW(uint16_t *s) {
    if ((uintptr_t)s < 0x10000u) {
        return (uintptr_t)s >= 'a' && (uintptr_t)s <= 'z' ? (uint16_t *)((uintptr_t)s - 32u) : s;
    }
    for (uint16_t *p = s; *p; p++) {
        *p = *p >= 'a' && *p <= 'z' ? (uint16_t)(*p - 32) : *p;
    }
    return s;
}
uint16_t *CharLowerW(uint16_t *s) {
    for (uint16_t *p = s; *p; p++) {
        *p = *p >= 'A' && *p <= 'Z' ? (uint16_t)(*p + 32) : *p;
    }
    return s;
}
ubool_t IsCharAlphaNumericW(uint16_t c) { return (c >= '0' && c <= '9') || ((c | 32) >= 'a' && (c | 32) <= 'z'); }

struct us { canvas_t *c; uint64_t wnd; wch title[64]; us_t *parent, *under; };
static int g_screen = 1;
static us_t *g_last;                 /* the newest window on the screen */
static uint32_t g_surfaces;

static canvas_t *picture(int32_t w, int32_t h) {
    canvas_t *c = uh_alloc(sizeof(*c) + (size_t)(w * h) * 4u);

    if (c) {
        c->refs = 1;
        c->w = w;
        c->h = h;
    }
    return c;
}
int us_start(void) { return g_screen; }
static int g_clip_said = -1;         /* what was last said of the clipboard */
void us_clip_set(int what) { g_clip_said = what; }
uint64_t us_clip_ask(void) { return 0; }
us_t *us_new(uint64_t wnd, const uint16_t *title, int32_t w, int32_t h, int framed, int sizable, us_t *parent) {
    us_t *s = uh_alloc(sizeof(*s));

    (void)framed, (void)sizable;
    if (!s || !(s->c = picture(w, h))) {
        uh_free(s);
        return NULL;
    }
    s->wnd = wnd;
    s->parent = parent;
    us_title(s, title);
    g_surfaces++;
    s->under = g_last;               /* the last one that is still there is the one looked at */
    return g_last = s;
}
void canvas_put(canvas_t *c) {
    if (c && --c->refs == 0u) {
        uh_free(c);
    }
}
us_t *us_pop(uint64_t wnd, int32_t w, int32_t h, us_t *parent, const us_by_t *by) {
    (void)parent, (void)by;
    return us_new(wnd, 0, w, h, 0, 0, 0);
}
int us_stands(const us_t *s, int32_t w, int32_t h, const us_by_t *by) { (void)by; return s->c->w == w && s->c->h == h; }
void us_free(us_t *s) {
    if (s) {
        canvas_put(s->c);
        for (us_t **at = &g_last; *at; at = &(*at)->under) {
            if (*at == s) {
                *at = s->under;
                break;
            }
        }
        g_surfaces--;
        uh_free(s);
    }
}
void us_title(us_t *s, const uint16_t *t) {
    for (int i = 0; i < 63; i++) {
        s->title[i] = t && (!i || s->title[i - 1]) ? t[i] : 0;
    }
}
void us_resize(us_t *s, int32_t w, int32_t h) {
    if (w != s->c->w || h != s->c->h) {
        canvas_t *c = picture(w, h);

        if (c) {
            canvas_put(s->c);
            s->c = c;
        }
    }
}
void us_state(us_t *s, int how) { (void)s, (void)how; }
void us_agree(us_t *s) { (void)s; }
void us_touch(us_t *s, int32_t l, int32_t t, int32_t r, int32_t b) { (void)s, (void)l, (void)t, (void)r, (void)b; }
canvas_t *us_canvas(us_t *s) { s->c->refs++; return s->c; }

static wch g_said[200];
void uh_say(const wch *title, const wch *text) {
    int n = 0;

    while (*title) { g_said[n++] = *title++; }
    while (*text) { g_said[n++] = *text++; }
    g_said[n] = 0;
}

/* ---- a hand -------------------------------------------------------------------------------- */

static void key(uint32_t code) {
    uh_lock();
    user_key(code, 1);
    user_key(code, 0);
    uh_unlock();
}
static void down(uint32_t code, int on) { uh_lock(); user_key(code, on); uh_unlock(); }

static upoint_t middle(uint64_t ctl) {
    urect_t r;
    upoint_t p;

    (void)GetClientRect(ctl, &r);
    p = (upoint_t){r.right / 2, r.bottom / 2};
    (void)MapWindowPoints(ctl, GetAncestor(ctl, 2), &p, 1);
    return p;
}
static void point(uint64_t ctl, int32_t dx) {
    const uint64_t top = GetAncestor(ctl, 2);
    const upoint_t p = middle(ctl);

    uh_lock();
    user_pointer(top, p.x + dx, p.y);
    uh_unlock();
}
static void button(int on) { uh_lock(); user_button(0x110u, on); uh_unlock(); }
static void click(uint64_t ctl) { point(ctl, 0); button(1); button(0); }

/* Everything that waits is dealt with; a dialog's keys, if it is one. */
ubool_t PeekMessageW(umsg_t *m, uint64_t wnd, uint32_t lo, uint32_t hi, uint32_t flags);
ubool_t IsDialogMessageW(uint64_t dlg, umsg_t *m);
static void pump(uint64_t dlg) {
    umsg_t m;

    while (PeekMessageW(&m, 0, 0, 0, PM_REMOVE)) {
        if (!IsDialogMessageW(dlg, &m)) {
            (void)TranslateMessage(&m);
            (void)DispatchMessageW(&m);
        }
    }
}

static uint32_t px(uint64_t ctl, int32_t x, int32_t y) {
    upoint_t p = {x, y};
    const us_t *s = g_last;
    const canvas_t *c;

    while (s->under && s->wnd != GetAncestor(ctl, 2)) {
        s = s->under;
    }
    c = s->c;
    (void)MapWindowPoints(ctl, s->wnd, &p, 1);
    return p.x >= 0 && p.y >= 0 && p.x < c->w && p.y < c->h ? c->px[p.y * c->w + p.x] & 0xFFFFFFu : 0xDEADu;
}
static uint32_t count(uint64_t ctl, uint32_t colour, int32_t l, int32_t t, int32_t r, int32_t b) {
    uint32_t n = 0;

    for (int32_t y = t; y < b; y++) {
        for (int32_t x = l; x < r; x++) {
            n += px(ctl, x, y) == colour;
        }
    }
    return n;
}

static int same(const wch *a, const wch *b) {
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

/* ---- templates, as rc writes them ------------------------------------------------------------ */

static uint16_t g_t[600];
static uint32_t g_n;
static int g_ex;

static void w16(uint32_t v) { g_t[g_n++] = (uint16_t)v; }
static void w32(uint32_t v) { w16(v); w16(v >> 16); }
static void str(const wch *s) { do { w16(*s); } while (*s++); }
static void four(int a, int b, int c, int d) { w16((uint32_t)a); w16((uint32_t)b); w16((uint32_t)c); w16((uint32_t)d); }

static void begin(int ex, uint32_t style, uint32_t count_of, int w, int h, const wch *title) {
    memset(g_t, 0xEE, sizeof(g_t));
    g_n = 0;
    g_ex = ex;
    if (ex) {
        w16(1); w16(0xFFFF); w32(0); w32(0); w32(style);
    } else {
        w32(style); w32(0);
    }
    w16(count_of);
    four(10, 10, w, h);
    w16(0); w16(0);
    str(title);
    if (style & 0x40u) {
        w16(8);
        if (ex) {
            w16(400); w16(0x0100);
        }
        str(u"MS Shell Dlg");
    }
}
static void item(uint32_t cls, const wch *title, uint32_t id, uint32_t style, int x, int y, int w, int h) {
    g_n += g_n & 1u;
    if (g_ex) {
        w32(0); w32(0); w32(style | WS_VISIBLE);
    } else {
        w32(style | WS_VISIBLE); w32(0);
    }
    four(x, y, w, h);
    g_ex ? w32(id) : w16(id);
    w16(0xFFFF); w16(cls);
    str(title);
    w16(0);
}
#define PUSH  0x80u
#define LABEL 0x82u

/* ---- a dialog that writes down what it hears ---------------------------------------------------- */

static uint32_t g_heard[64], g_hears;
static int64_t g_param, g_init;
static uint64_t g_first, g_dlg;
static int64_t dialog(uint64_t wnd, uint32_t msg, uint64_t wp, int64_t lp) {
    if (msg == WM_INITDIALOG) {
        g_param = lp;
        g_first = wp;
        g_dlg = wnd;
        return g_init;
    }
    if (msg == WM_COMMAND && g_hears < 64u) {
        g_heard[g_hears++] = (uint32_t)wp;
        return 1;
    }
    if (msg == WM_USER + 50u) {
        (void)SetWindowLongPtrW(wnd, 0, 1234);
        return 1;
    }
    return 0;
}
static uint32_t heard(void) {        /* the last one, and it alone */
    const uint32_t v = g_hears == 1u ? g_heard[0] : 0xF0000000u | g_hears;

    g_hears = 0;
    return v;
}

uint64_t CreateDialogIndirectParamW(uint64_t inst, const void *t, uint64_t owner, dlgproc_t fn, int64_t lp);
int64_t DialogBoxIndirectParamW(uint64_t inst, const void *t, uint64_t owner, dlgproc_t fn, int64_t lp);
int64_t DialogBoxParamA(uint64_t inst, const char *t, uint64_t owner, dlgproc_t fn, int64_t lp);
ubool_t EndDialog(uint64_t wnd, int64_t result);
ubool_t CheckDlgButton(uint64_t wnd, int32_t id, uint32_t check);
ubool_t CheckRadioButton(uint64_t wnd, int32_t first, int32_t last, int32_t which);
uint32_t IsDlgButtonChecked(uint64_t wnd, int32_t id);
ubool_t SetDlgItemInt(uint64_t wnd, int32_t id, uint32_t v, ubool_t sign);
uint32_t GetDlgItemInt(uint64_t wnd, int32_t id, ubool_t *good, ubool_t sign);
ubool_t SetDlgItemTextA(uint64_t wnd, int32_t id, const char *s);
uint32_t GetDlgItemTextA(uint64_t wnd, int32_t id, char *s, int32_t cap);
ubool_t MapDialogRect(uint64_t wnd, urect_t *r);
int32_t MessageBoxW(uint64_t w, const wch *t, const wch *h, uint32_t type);
int32_t MessageBoxA(uint64_t w, const char *t, const char *h, uint32_t type);
int32_t GetClassNameW(uint64_t wnd, wch *out, int32_t cap);
uint64_t FindWindowW(const wch *cls, const wch *name);
uint64_t SetTimer(uint64_t wnd, uint64_t id, uint32_t ms, timerproc_t proc);
ubool_t KillTimer(uint64_t wnd, uint64_t id);

#define TAB_STOP WS_TABSTOP
#define ID(i) GetDlgItem(d, i)

static void in_front(uint64_t wnd) { uh_lock(); user_focus(wnd, 1); uh_unlock(); }

/* A label, a default button, a plain one, a box to tick, two groups of three that are round. */
static uint64_t sample(int ex) {
    begin(ex, 0x80C80000u | WS_VISIBLE | 0x40u, 10, 200, 100, u"A dialog");
    item(LABEL, u"&Name", 20, WS_GROUP, 2, 2, 40, 10);
    item(PUSH, u"&First", 1, TAB_STOP | 1u, 2, 20, 50, 14);
    item(PUSH, u"Second", 2, TAB_STOP, 60, 20, 50, 14);
    item(PUSH, u"Tic&k", 3, TAB_STOP | 3u, 2, 40, 50, 12);
    item(PUSH, u"Round", 30, 7u, 0, 52, 190, 40);
    item(PUSH, u"a", 11, WS_GROUP | 9u | TAB_STOP, 2, 60, 30, 12);
    item(PUSH, u"b", 12, 9u, 40, 60, 30, 12);
    item(PUSH, u"c", 13, 9u, 80, 60, 30, 12);
    item(PUSH, u"d", 14, WS_GROUP | 9u | TAB_STOP, 2, 76, 30, 12);
    item(PUSH, u"Off", 15, WS_GROUP | TAB_STOP | WS_DISABLED, 120, 60, 30, 12);
    g_init = 1;
    g_hears = 0;
    (void)CreateDialogIndirectParamW(0, g_t, 0, dialog, 42);
    in_front(g_dlg);
    return g_dlg;
}

static void made(int ex) {
    uint64_t d = sample(ex);
    urect_t r = {4, 8, 12, 16};
    wch name[20];

    CHECK(d && d == g_dlg && g_param == 42, "made, and told its parameter");
    CHECK(g_first == ID(1) && GetFocus() == ID(1), "the first a Tab stops at has the focus");
    CHECK(MapDialogRect(d, &r) && r.left == 8 && r.top == 16 && r.right == 24 && r.bottom == 32, "a unit is two pixels of this font");
    (void)GetClientRect(d, &r);
    CHECK(r.right == 400 && r.bottom == 200 && g_last && g_last->c->w == 400, "the client area is as its template says: %d", r.right);
    (void)GetWindowRect(ID(2), &r);
    (void)MapWindowPoints(0, d, (upoint_t *)(void *)&r, 2);
    CHECK(r.left == 120 && r.top == 40 && r.right == 220 && r.bottom == 68, "and so is a control");
    CHECK(GetClassNameW(d, name, 20) == 6 && same(name, u"#32770") && FindWindowW(u"#32770", u"A dialog") == d, "its class has a number");
    CHECK(GetClassNameW(ID(20), name, 20) == 6 && same(name, u"Static"), "a label's has a name");
    CHECK(GetWindow(d, GW_CHILD) == ID(20) && GetWindow(ID(20), GW_HWNDNEXT) == ID(1), "the order is the template's");
    CHECK(SendMessageW(d, 0x400u, 0, 0) == (1 | 0x534B << 16), "which is the default");
    CHECK(SendMessageW(ID(1), WM_GETFONT, 0, 0) != 0, "a control has the template's font");
    CHECK(SendMessageW(d, WM_USER + 50u, 0, 0) == 1234, "a dialog's procedure answers through the window");
    (void)DestroyWindow(d);
    CHECK(!IsWindow(d) && !g_surfaces, "gone");
}

static void keys(void) {
    uint64_t d = sample(0);

    pump(d);
    key(15);
    pump(d);
    CHECK(GetFocus() == ID(2), "Tab goes on");
    CHECK((SendMessageW(ID(2), WM_GETDLGCODE, 0, 0) & DLGC_DEFPUSHBUTTON) && !(SendMessageW(ID(1), WM_GETDLGCODE, 0, 0) & DLGC_DEFPUSHBUTTON),
          "a button with the focus is the default");
    key(28);
    pump(d);
    CHECK(heard() == 2, "Enter presses it");
    key(15);
    pump(d);
    CHECK(GetFocus() == ID(3) && (SendMessageW(ID(1), WM_GETDLGCODE, 0, 0) & DLGC_DEFPUSHBUTTON), "and the first is again on a box");
    key(28);
    pump(d);
    CHECK(heard() == 1, "which Enter presses from there");
    key(57);
    pump(d);
    CHECK(heard() == 3 && IsDlgButtonChecked(d, 3) == 1, "the space bar ticks");
    key(57);
    pump(d);
    CHECK(heard() == 3 && IsDlgButtonChecked(d, 3) == 0, "and takes it away");
    key(1);
    pump(d);
    CHECK(heard() == 2, "Escape is the second");
    down(42, 1);
    key(15);
    down(42, 0);
    pump(d);
    CHECK(GetFocus() == ID(2), "Shift and Tab goes back");
    down(42, 1);
    key(15);
    key(15);
    down(42, 0);
    pump(d);
    CHECK(GetFocus() == ID(14), "and round, past what is disabled: %d", GetDlgCtrlID(GetFocus()));
    down(56, 1);
    key(37);
    down(56, 0);
    pump(d);
    CHECK(GetFocus() == ID(3) && heard() == 3 && IsDlgButtonChecked(d, 3) == 1, "Alt and its letter");
    key(33);
    pump(d);
    CHECK(GetFocus() == ID(1) && heard() == 1, "a letter alone, where nobody writes");
    (void)SetFocus(ID(14));
    down(56, 1);
    key(49);
    down(56, 0);
    pump(d);
    CHECK(GetFocus() == ID(1) && !g_hears, "a label's goes to what it names");
    (void)EnableWindow(ID(2), 0);
    key(1);
    pump(d);
    CHECK(!g_hears, "Escape does not press what is disabled");
    (void)DestroyWindow(d);
}

static void groups(void) {
    uint64_t d = sample(1);

    pump(d);
    (void)CheckRadioButton(d, 11, 13, 12);
    (void)CheckDlgButton(d, 14, 1);
    CHECK(!IsDlgButtonChecked(d, 11) && IsDlgButtonChecked(d, 12) && !IsDlgButtonChecked(d, 13), "one of them");
    CHECK(GetNextDlgTabItem(d, ID(3), 0) == ID(12), "and Tab stops there");
    (void)SetFocus(ID(12));
    key(106);
    pump(d);
    CHECK(GetFocus() == ID(13) && IsDlgButtonChecked(d, 13) && !IsDlgButtonChecked(d, 12) && heard() == 13, "an arrow chooses the next");
    key(106);
    pump(d);
    CHECK(GetFocus() == ID(11) && IsDlgButtonChecked(d, 11) && heard() == 11, "round in its group");
    key(105);
    pump(d);
    CHECK(GetFocus() == ID(13) && heard() == 13 && IsDlgButtonChecked(d, 14), "and back, and the other group is as it was");
    click(ID(11));
    pump(d);
    CHECK(heard() == 11 && IsDlgButtonChecked(d, 11) && !IsDlgButtonChecked(d, 13), "as does the mouse, through the box round them");
    (void)DestroyWindow(d);
}

static void mouse(void) {
    uint64_t d = sample(0);

    pump(d);
    point(ID(2), 0);
    button(1);
    pump(d);
    CHECK((SendMessageW(ID(2), BM_GETSTATE, 0, 0) & 4) && GetCapture() == ID(2) && GetFocus() == ID(2) && !g_hears, "down, and nothing yet");
    point(ID(2), 300);
    pump(d);
    CHECK(!(SendMessageW(ID(2), BM_GETSTATE, 0, 0) & 4), "off it, it comes up");
    point(ID(2), 0);
    pump(d);
    button(0);
    pump(d);
    CHECK(heard() == 2 && !GetCapture(), "let go on it");
    point(ID(2), 0);
    button(1);
    point(ID(2), 300);
    button(0);
    pump(d);
    CHECK(!g_hears && !GetCapture(), "let go elsewhere, it was not pressed");
    click(ID(15));
    click(ID(20));
    pump(d);
    CHECK(!g_hears, "one that is off, and a label, say nothing");
    (void)SendMessageW(ID(3), BM_CLICK, 0, 0);
    CHECK(heard() == 3, "a program presses it too");
    (void)SendMessageW(ID(15), BM_CLICK, 0, 0);
    CHECK(!g_hears && !GetCapture(), "but not one that is off");
    (void)SetDlgItemInt(d, 20, (uint32_t)-50, 1);
    {
        char s[16] = "x";
        ubool_t good = 0;

        CHECK(GetDlgItemTextA(d, 20, s, 16) == 3 && !strcmp(s, "-50"), "a number as text: %s", s);
        CHECK(GetDlgItemInt(d, 20, &good, 1) == (uint32_t)-50 && good, "and back");
        CHECK(GetDlgItemInt(d, 20, &good, 0) == 0 && !good, "not where there is no sign");
        (void)SetDlgItemTextA(d, 20, "4294967296");
        CHECK(GetDlgItemInt(d, 20, &good, 0) == 0 && !good, "nor one too large");
        (void)SetDlgItemTextA(d, 20, "4294967295");
        CHECK(GetDlgItemInt(d, 20, &good, 0) == 0xFFFFFFFFu && good, "but the largest");
        CHECK(GetDlgItemTextA(d, 999, s, 16) == 0 && !s[0], "of no control, nothing");
    }
    (void)DestroyWindow(d);
}

static void looks(void) {
    uint64_t d = sample(0);
    uint32_t n;

    pump(d);
    CHECK(px(d, 390, 190) == 0xF0F0F0u, "a dialog's ground: %06x", px(d, 390, 190));
    CHECK(px(ID(1), 0, 0) == 0x0078D7u && px(ID(2), 0, 0) == 0xADADADu && px(ID(2), 6, 6) == 0xE1E1E1u, "the default has its frame: %06x %06x",
          px(ID(1), 0, 0), px(ID(2), 0, 0));
    n = count(ID(2), 0, 0, 0, 100, 28);
    CHECK(n > 60u && n < 400u && count(ID(2), 0, 0, 0, 24, 28) == 0u && count(ID(2), 0, 76, 0, 100, 28) == 0u, "its text in the middle: %u", n);
    CHECK(count(ID(15), 0x6D6D6Du, 0, 0, 60, 24) > 20u && !count(ID(15), 0, 0, 0, 60, 24), "and grey when it is off");
    CHECK(px(ID(3), 0, 5) == 0 && px(ID(3), 6, 12) == 0xFFFFFFu && !count(ID(3), 0, 2, 6, 11, 17), "a box, and nothing in it");
    (void)CheckDlgButton(d, 3, 1);
    n = count(ID(3), 0, 2, 6, 11, 17);
    CHECK(n == 14u, "drawn with its tick at once: %u", n);
    (void)CheckDlgButton(d, 11, 1);
    CHECK(px(ID(11), 6, 12) == 0 && px(ID(11), 3, 12) == 0xFFFFFFu && px(ID(11), 0, 6) == 0xF0F0F0u, "a round one has a dot");
    CHECK(px(ID(30), 0, 20) == 0xA0A0A0u && px(ID(30), 379, 20) == 0xA0A0A0u && px(ID(30), 200, 8) == 0xA0A0A0u && px(ID(30), 9, 8) != 0xA0A0A0u,
          "the frame round them, open at its title");
    CHECK(!count(ID(30), 0xA0A0A0u, 8, 8, 49, 9) && count(ID(30), 0, 8, 0, 49, 16) > 30u, "and not through it");
    CHECK(count(ID(12), 0, 0, 0, 60, 24) > 20u, "what it is round is still there");
    (void)SetWindowTextW(ID(20), u"");
    pump(d);
    CHECK(!count(ID(20), 0, 0, 0, 80, 20), "a label without text is empty");
    (void)SetFocus(ID(2));
    pump(d);
    n = count(ID(2), 0x1E1E1Eu, 0, 0, 100, 28);
    CHECK(n > 100u && n < 130u, "dots round the one with the focus: %u", n);
    CHECK(px(ID(1), 0, 0) == 0x0078D7u && px(ID(2), 0, 0) == 0x0078D7u, "drawn as the default");
    (void)DestroyWindow(d);
}

/* ---- modal ------------------------------------------------------------------------------------- */

static int g_step, g_owner_off;
static uint64_t g_owner, g_box;
static wch g_title[64];
static uint32_t g_buttons, g_code;

static uint64_t box_on(void) { return g_last ? g_last->wnd : 0u; }

/* What a user does once the box is there: one thing at each tick, when nothing else waits. */
static void hand(uint64_t wnd, uint32_t msg, uint64_t id, uint32_t time) {
    (void)wnd, (void)msg, (void)time;
    if (g_step++ == 0) {
        g_box = box_on();
        in_front(g_box);
        g_owner_off = g_owner && !IsWindowEnabled(g_owner);
        memcpy(g_title, g_last->title, sizeof(g_title));
        for (g_buttons = 0, id = 1; id < 12; id++) {
            g_buttons |= GetDlgItem(g_box, (int32_t)id) ? 1u << id : 0u;
        }
        if (g_code == 0xFFFFu) {
            (void)EndDialog(g_box, -7);
        } else if (g_code == 0xFFFEu) {
            PostQuitMessage(3);
        } else if (g_code == 0xFFFDu) {
            (void)PostMessageW(g_box, WM_CLOSE, 0, 0);
        } else {
            key(g_code);
        }
    } else if (g_step == 20) {
        CHECK(0, "the box does not go by itself");
        (void)EndDialog(box_on(), -99);
    }
}

static int64_t boxed(uint32_t code, uint32_t type) {
    const uint64_t timer = SetTimer(0, 0, 10, hand);
    int64_t r;

    g_step = 0;
    g_code = code;
    r = type == 0xFFFFu ? DialogBoxIndirectParamW(0, g_t, g_owner, dialog, 5) : MessageBoxW(g_owner, u"Is it?", u"Ask", type);
    (void)KillTimer(0, timer);
    return r;
}

static void modal(void) {
    umsg_t m;
    wch s[30];

    g_owner = CreateWindowExW(0, u"#32770", u"Owner", 0x10CF0000u, 0, 0, 300, 200, 0, 0, 0, 0);
    begin(0, 0x80C80000u, 1, 100, 50, u"Held");
    item(PUSH, u"OK", 1, TAB_STOP | 1u, 2, 2, 50, 14);
    g_init = 1;
    CHECK(boxed(0xFFFFu, 0xFFFFu) == -7 && g_param == 5, "what EndDialog says is the answer");
    CHECK(g_owner_off && IsWindowEnabled(g_owner) && !IsWindow(g_box) && g_surfaces == 1u, "its owner waits, and is free again");
    CHECK(GetActiveWindow() == g_owner, "and in front");
    (void)EnableWindow(g_owner, 0);
    (void)boxed(0xFFFFu, 0xFFFFu);
    CHECK(!IsWindowEnabled(g_owner), "one that was off stays off");
    (void)EnableWindow(g_owner, 1);
    (void)boxed(0xFFFEu, 0xFFFFu);
    CHECK(!IsWindow(g_box) && !GetMessageW(&m, 0, 0, 0) && m.wp == 3u, "the end of the program is the program's to hear");
    CHECK(DialogBoxIndirectParamW(0, g_t, 0xBAD0BAD0u, dialog, 5) == 0 && g_err == UERR_INVALID_WINDOW, "no such owner");
    CHECK(DialogBoxParamA(0, "NONE", 0, dialog, 5) == -1 && g_err == 1814u, "no such template");

    CHECK(boxed(28, 0) == 1 && g_buttons == 2u && same(g_title, u"Ask"), "a message, and Enter");
    CHECK(boxed(1, 0) == 1, "Escape of the one button is that");
    CHECK(boxed(1, 1) == 2 && g_buttons == 6u, "OK and Cancel");
    CHECK(boxed(28, 0x104) == 7 && g_buttons == 0xC0u, "Yes and No, the second the default");
    CHECK(boxed(21, 0x103) == 6 && g_buttons == 0xC4u, "a letter");
    CHECK(boxed(28, 0x205) == 4, "a third that is not there is the first");
    CHECK(boxed(0xFFFDu, 0x33) == 2, "closed, with a sign");
    CHECK(MessageBoxA(0xBADu, "x", "y", 0) == 0, "no such owner");
    g_screen = 0;
    CHECK(MessageBoxA(0, "Wh\xE0t", NULL, 0) == 0 && same(g_said, u"ErrorWh\xE0t"), "with no screen it is said, and nobody waits");
    g_screen = 1;
    (void)GetWindowTextW(g_owner, s, 30);
    CHECK(same(s, u"Owner"), "the owner is as it was");
    (void)DestroyWindow(g_owner);
    g_owner = 0;
}

/* The box as it is drawn: its sign, its text beside it, its buttons below. */
static void box_looks(uint64_t wnd, uint32_t msg, uint64_t id, uint32_t time) {
    const uint64_t d = box_on();

    (void)wnd, (void)msg, (void)id, (void)time;
    if (g_step++ == 0) {
        CHECK(px(d, 32, 20) == 0xC42B1Cu && px(d, 2, 2) == 0xFFFFFFu, "a red sign on white: %06x", px(d, 32, 20));
        CHECK(count(d, 0, 64, 16, g_last->c->w, 48) > 30u && !count(d, 0, 0, 0, 16, 48), "its text beside it");
        CHECK(px(ID(1), 0, 0) == 0x0078D7u, "its button");
        (void)EndDialog(d, 1);
    }
}

static void drawn_box(void) {
    const uint64_t timer = SetTimer(0, 0, 10, box_looks);

    g_step = 0;
    (void)MessageBoxW(0, u"It is broken", u"Giano", 0x10);
    (void)KillTimer(0, timer);
}

/* ---- borders and scroll bars ---------------------------------------------------------------------- */

int32_t GetScrollPos(uint64_t wnd, int32_t bar);
ubool_t SetScrollRange(uint64_t wnd, int32_t bar, int32_t lo, int32_t hi, ubool_t draw);
ubool_t EnableScrollBar(uint64_t wnd, uint32_t bar, uint32_t off);
int32_t ScrollWindowEx(uint64_t wnd, int32_t dx, int32_t dy, const urect_t *area, const urect_t *clip, uint64_t rgn, urect_t *update, uint32_t flags);

static uint32_t g_said_codes[64], g_says, g_say_msg;
static int64_t g_say_lp;
static upaint_t g_ps;
static int g_follow;                 /* does as a program does: the thumb stays where it was let go */

static int64_t view(uint64_t wnd, uint32_t msg, uint64_t wp, int64_t lp) {
    if (msg == 0x114u || msg == 0x115u) {
        if (g_says < 64u) {
            g_said_codes[g_says++] = (uint32_t)wp;
        }
        g_say_msg = msg;
        g_say_lp = lp;
        if (g_follow && (wp & 0xFFFFu) == 4u) {
            const uscrollinfo_t s = {28, 4, 0, 0, 0, (int32_t)(wp >> 16), 0};

            (void)SetScrollInfo(wnd, 1, &s, 1);
        }
        return 0;
    }
    if (msg == WM_PAINT) {
        (void)BeginPaint(wnd, &g_ps);
        (void)EndPaint(wnd, &g_ps);
        return 0;
    }
    return DefWindowProcW(wnd, msg, wp, lp);
}

/* The pointer at a place of a window's own coordinates, border and bars and all. */
static void at_window(uint64_t wnd, int32_t x, int32_t y) {
    const uint64_t top = GetAncestor(wnd, 2);
    upoint_t p = {x, y}, o = {0, 0};
    urect_t r;

    (void)GetWindowRect(wnd, &r);
    (void)MapWindowPoints(top, 0, &o, 1);
    p.x += r.left - o.x;
    p.y += r.top - o.y;
    uh_lock();
    user_pointer(top, p.x, p.y);
    uh_unlock();
}

static uint64_t g_view;
static int32_t g_drag_to;
static uint32_t g_until;
/* Lets go once enough was said, or takes the thumb somewhere first. */
static void finger(uint64_t wnd, uint32_t msg, uint64_t id, uint32_t time) {
    (void)wnd, (void)msg, (void)id, (void)time;
    if (g_step++ == 0 && g_drag_to) {
        at_window(g_view, 190, g_drag_to);
    } else if (g_says >= g_until || g_step > 100) {
        button(0);
    }
}

static void press(int32_t x, int32_t y, int32_t drag_to, uint32_t until) {
    const uint64_t timer = SetTimer(0, 0, 10, finger);

    g_step = 0;
    g_says = 0;
    g_drag_to = drag_to;
    g_until = until;
    at_window(g_view, x, y);
    button(1);
    pump(0);
    (void)KillTimer(0, timer);
    pump(0);
}

static uint32_t wpx(uint64_t wnd, int32_t x, int32_t y) {   /* of a window's own coordinates */
    urect_t r;

    (void)GetWindowRect(wnd, &r);
    (void)MapWindowPoints(0, wnd, (upoint_t *)(void *)&r, 1);
    return px(wnd, r.left + x, r.top + y);
}

static void bars(void) {
    const uclassex_t c = {.size = sizeof(c), .proc = view, .brush = 6, .cls_name = u"View"};
    uscrollinfo_t s = {28, 7, 0, 99, 20, 30, 0}, t = {28, 0x17, 0, 0, 0, 0, 0};
    uint64_t top, v, b;
    urect_t r;

    CHECK(RegisterClassExW(&c), "a class");
    top = CreateWindowExW(0, u"View", u"Top", 0x10CF0000u, 0, 0, 400, 300, 0, 0, 0, 0);
    v = g_view = CreateWindowExW(WS_EX_CLIENTEDGE, u"View", u"", WS_CHILD | WS_VISIBLE | WS_VSCROLL | WS_HSCROLL, 10, 20, 200, 120, top, 7, 0, 0);
    (void)GetClientRect(v, &r);
    CHECK(r.right == 200 - 4 - 17 && r.bottom == 120 - 4 - 17, "its client area is without them: %d %d", r.right, r.bottom);
    pump(0);
    CHECK(wpx(v, 0, 0) == 0x7A7A7Au && wpx(v, 1, 1) == 0xFFFFFFu && wpx(v, 199, 119) == 0x7A7A7Au && wpx(v, 50, 50) == 0xFFFFFFu, "its border");
    CHECK(wpx(v, 185, 50) == 0xF0F0F0u || wpx(v, 185, 50) == 0xCDCDCDu, "its bar: %06x", wpx(v, 185, 50));
    CHECK(wpx(v, 185, 105) == 0xF0F0F0u && px(top, 9, 19) == 0xFFFFFFu, "and the corner, and nothing beside it");

    CHECK(SetScrollInfo(v, 1, &s, 1) == 30 && GetScrollPos(v, 1) == 30, "set");
    CHECK(GetScrollInfo(v, 1, &t) && t.min == 0 && t.max == 99 && t.page == 20 && t.pos == 30 && t.track == 30, "and read");
    s.pos = 95;
    s.mask = 4;
    CHECK(SetScrollInfo(v, 1, &s, 1) == 80, "no further than its last page");
    s.pos = 30;
    (void)SetScrollInfo(v, 1, &s, 1);
    /* 99 high: arrows of 17, 65 between, a thumb of 13 that has 52 to go: at 30 of 80 it is 19 down. */
    CHECK(wpx(v, 190, 2 + 17 + 18) == 0xF0F0F0u && wpx(v, 190, 2 + 17 + 19) == 0xCDCDCDu && wpx(v, 190, 2 + 17 + 31) == 0xCDCDCDu &&
          wpx(v, 190, 2 + 17 + 32) == 0xF0F0F0u, "the thumb where it belongs");

    press(190, 2 + 99 - 5, 0, 3);
    CHECK(g_says == 4u && g_said_codes[0] == 1u && g_said_codes[2] == 1u && g_said_codes[3] == 8u && g_say_msg == 0x115u && !g_say_lp,
          "an arrow, at once and again, and the end: %u", g_says);
    press(190, 2 + 17 + 5, 0, 1);
    CHECK(g_says == 2u && g_said_codes[0] == 2u, "above the thumb is a page back");
    press(190, 2 + 17 + 60, 0, 1);
    CHECK(g_says == 2u && g_said_codes[0] == 3u, "and under it one on");
    press(50, 110, 0, 1);
    CHECK(g_say_msg == 0x114u && g_says == 2u, "the other bar says the other message");
    g_follow = 1;
    press(190, 2 + 17 + 21, 2 + 17 + 21 + 26, 1);
    g_follow = 0;
    CHECK(g_says == 3u && g_said_codes[0] == (5u | 69u << 16) && g_said_codes[1] == (4u | 69u << 16), "the thumb goes with the pointer: %x", g_said_codes[0]);
    CHECK(GetScrollPos(v, 1) == 69 && !GetCapture(), "and stays where the program left it");
    (void)EnableScrollBar(v, 1, 3);
    press(190, 2 + 99 - 5, 0, 1);
    CHECK(!g_says, "one that is off says nothing");
    press(190, 2 + 17 + 5, 0, 1);
    CHECK(!g_says, "nor between its arrows");
    (void)EnableScrollBar(v, 1, 0);

    s = (uscrollinfo_t){28, 3, 0, 9, 10, 0, 0};
    (void)SetScrollInfo(v, 1, &s, 1);
    (void)GetClientRect(v, &r);
    CHECK(r.right == 196 && !(GetWindowLongPtrW(v, GWL_STYLE) & WS_VSCROLL), "nothing to scroll, no bar");
    s.max = 10;
    (void)SetScrollInfo(v, 1, &s, 1);
    (void)GetClientRect(v, &r);
    CHECK(r.right == 179, "and it is back");
    s = (uscrollinfo_t){28, 3 | 8, 0, 9, 10, 0, 0};
    (void)SetScrollInfo(v, 1, &s, 1);
    (void)GetClientRect(v, &r);
    CHECK(r.right == 179, "or there, and off, if that is asked");
    CHECK(DefWindowProcW(v, WM_NCHITTEST, 0, 0) != 1, "a point elsewhere is not in it");

    /* One of its own, which tells its parent which it is. */
    b = CreateWindowExW(0, u"ScrollBar", u"", WS_CHILD | WS_VISIBLE | 1u, 300, 10, 17, 100, top, 9, 0, 0);
    (void)SetScrollRange(b, 2, 0, 10, 1);
    pump(0);
    g_view = b;
    press(8, 95, 0, 1);
    CHECK(g_says == 2u && g_said_codes[0] == 1u && g_say_lp == (int64_t)b && g_say_msg == 0x115u, "a control's");
    g_says = 0;
    (void)SendMessageW(b, WM_KEYDOWN, 0x24, 0);
    CHECK(g_says == 2u && g_said_codes[0] == 6u, "and Home");
    (void)DestroyWindow(b);

    /* A top-level window's are in its picture, which is larger than its client area by them. */
    (void)SetWindowLongPtrW(top, GWL_STYLE, GetWindowLongPtrW(top, GWL_STYLE) | WS_VSCROLL);
    (void)SetWindowPos(top, 0, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_FRAMECHANGED);
    pump(0);
    (void)GetClientRect(top, &r);
    CHECK(g_last->c->w == r.right + 17 && g_last->c->h == r.bottom && (px(top, r.right, 30) & 0xC0C0C0u) == 0xC0C0C0u && px(top, r.right, 30) != 0xFFFFFFu,
          "a window's own: %d %d", g_last->c->w, r.right);
    (void)DestroyWindow(top);
}

static void scrolled(void) {
    uint64_t top = CreateWindowExW(0, u"View", u"Top", 0x10CF0000u, 0, 0, 400, 300, 0, 0, 0, 0), dc, b = CreateSolidBrush(0x0000FF);
    urect_t up;

    pump(0);
    dc = GetDC(top);
    (void)FillRect(dc, &(urect_t){10, 50, 20, 60}, b);
    (void)ReleaseDC(top, dc);
    CHECK(px(top, 15, 55) == 0xFF0000u, "a mark");
    CHECK(ScrollWindowEx(top, 0, -30, 0, 0, 0, &up, 6) == 2, "scrolled");
    CHECK(px(top, 15, 25) == 0xFF0000u && px(top, 15, 55) != 0xFF0000u && up.top == up.bottom - 30 && up.bottom > 200, "it went along, and the rest is to be drawn");
    pump(0);
    CHECK(g_ps.paint.top == up.top && g_ps.paint.bottom == up.bottom, "only that");
    (void)InvalidateRect(top, &(urect_t){0, 0, 5, 5}, 0);
    (void)ScrollWindowEx(top, 5, 0, 0, 0, 0, &up, 6);
    pump(0);
    CHECK(px(top, 15, 25) == 0xFFFFFFu && g_ps.paint.left == 0 && g_ps.paint.right > 300, "with something still to paint, all of it is");
    (void)DeleteObject(b);
    (void)DestroyWindow(top);
}

/* ---- writing ------------------------------------------------------------------------------------------- */

static uint32_t g_told[8];           /* EN_SETFOCUS, KILLFOCUS, CHANGE, UPDATE, ERRSPACE, MAXTEXT, HSCROLL, VSCROLL */
static int64_t writer(uint64_t wnd, uint32_t msg, uint64_t wp, int64_t lp) {
    static const uint16_t code[8] = {0x100, 0x200, 0x300, 0x400, 0x500, 0x501, 0x601, 0x602};

    for (int i = 0; msg == WM_COMMAND && i < 8; i++) {
        g_told[i] += (wp >> 16) == code[i];
    }
    return DefWindowProcW(wnd, msg, wp, lp);
}

static uint64_t g_paper, g_edit;
#define EM(m, w, l) SendMessageW(g_edit, (m), (uint64_t)(int64_t)(w), (int64_t)(intptr_t)(l))
#define SEL() ((uint32_t)EM(0xB0, 0, 0))

static void new_edit(uint32_t style, uint32_t ex, int w, int h, const wch *text) {
    if (!g_paper) {
        const uclassex_t c = {.size = sizeof(c), .proc = writer, .brush = 16, .cls_name = u"Writer"};

        (void)RegisterClassExW(&c);
        g_paper = CreateWindowExW(0, u"Writer", u"Paper", 0x10CF0000u, 0, 0, 600, 400, 0, 0, 0, 0);
        in_front(g_paper);
        pump(0);
    }
    (void)DestroyWindow(g_edit);
    g_told[2] = 0;
    g_edit = CreateWindowExW(ex, u"Edit", text, WS_CHILD | WS_VISIBLE | style, 20, 30, w, h, g_paper, 5, 0, 0);
    CHECK(!g_told[2], "being made is no change");
    (void)SetFocus(g_edit);
    pump(0);
    memset(g_told, 0, sizeof(g_told));
}

static void type(const char *s) {
    for (; *s; s++) {
        (void)SendMessageW(g_edit, WM_CHAR, (uint8_t)*s, 1);
    }
}

static int reads(const wch *s) {
    wch got[300];

    (void)GetWindowTextW(g_edit, got, 300);
    return same(got, s);
}

static void arrow_key(uint32_t code, int shift, int ctrl) {
    down(42, shift);
    down(29, ctrl);
    key(code);
    down(29, 0);
    down(42, 0);
    pump(0);
}
#define LEFT 105
#define RIGHT 106
#define UP 103
#define DOWN 108
#define HOME 102
#define END 107

static void one_line(void) {
    char a[20] = "";
    upoint_t p;

    new_edit(0x80, WS_EX_CLIENTEDGE, 200, 24, u"abc");
    CHECK(reads(u"abc") && SEL() == 0 && GetWindowTextLengthW(g_edit) == 3, "begins with its text");
    arrow_key(END, 0, 0);
    key(32);                         /* the letter d, from the keyboard */
    pump(0);
    CHECK(reads(u"abcd") && SEL() == 0x40004u && g_told[2] == 1u && g_told[3] == 1u && EM(0xB8, 0, 0), "typed, and said");
    arrow_key(LEFT, 0, 0);
    arrow_key(LEFT, 1, 0);
    CHECK(SEL() == 0x30002u, "chosen with Shift: %x", SEL());
    type("XY");
    CHECK(reads(u"abXYd") && SEL() == 0x40004u, "in place of what was chosen");
    type("\b\b\b");
    CHECK(reads(u"ad"), "taken away");
    CHECK(EM(0xC7, 0, 0) && reads(u"abXYd"), "and had back, all three");
    CHECK(EM(0xC7, 0, 0) && reads(u"ad"), "and taken away again");
    EM(0xCD, 0, 0);
    CHECK(!EM(0xC6, 0, 0) && !EM(0xC7, 0, 0), "nothing to undo");
    type("one two");
    CHECK(reads(u"aone twod") && EM(0xC7, 0, 0) && reads(u"ad"), "what was typed on end is undone as one");

    (void)SetWindowTextW(g_edit, u"one two, three");
    CHECK(SEL() == 0 && !EM(0xB8, 0, 0) && !EM(0xC6, 0, 0), "new text, as if nothing was");
    arrow_key(RIGHT, 0, 1);
    CHECK(SEL() == 0x40004u, "a word on");
    arrow_key(RIGHT, 0, 1);
    arrow_key(RIGHT, 0, 1);
    CHECK(SEL() == 0x90009u, "past a comma: %x", SEL());
    arrow_key(LEFT, 1, 1);
    CHECK(SEL() == 0x90007u, "back, choosing: %x", SEL());
    type("\x03\x1A");
    (void)SendMessageW(g_edit, 0x300, 0, 0);
    CHECK(reads(u"one twothree"), "cut");
    arrow_key(HOME, 0, 0);
    type("\x16");
    CHECK(reads(u", one twothree") && SEL() == 0x20002u, "pasted");
    type("\x01");
    CHECK(SEL() == 0xE0000u, "all of it");
    EM(0xB1, -1, 0);
    CHECK(SEL() == 0xE000Eu, "none of it");
    EM(0xB1, 2, 5);
    EM(0xC2, 1, u"1\r\n2");
    CHECK(reads(u", 1 twothree"), "one line takes one line");

    EM(0xC5, 5, 0);
    (void)SetWindowTextW(g_edit, u"abcd");
    EM(0xB1, 4, 4);
    memset(g_told, 0, sizeof(g_told));
    type("xy");
    CHECK(reads(u"abcdx") && g_told[5] == 1u, "no more than the limit, which is said");
    EM(0xC2, 0, u"program");
    CHECK(reads(u"abcdxprogram"), "a program may");
    (void)SendMessageA(g_edit, 0xC2, 0, (int64_t)(intptr_t)"\xE8!");
    *(uint16_t *)(void *)a = 19;
    CHECK(reads(u"abcdxprogram\xE8!") && SendMessageA(g_edit, 0xC4, 0, (int64_t)(intptr_t)a) == 14 && !strcmp(a, "abcdxprogram\xE8!"), "in letters of a byte too: %s", a);

    (void)SetWindowTextW(g_edit, u"ab \xD83D\xDE00z");
    EM(0xB1, 3, 3);
    arrow_key(RIGHT, 0, 0);
    CHECK(SEL() == 0x50005u, "a pair is one step");
    type("\b");
    CHECK(reads(u"ab z"), "and goes as one");

    (void)SetWindowTextW(g_edit, u"abcdefghijklmnopqrstuvwxyzabcdefghijklmnopqrstuvwxyz");
    arrow_key(END, 0, 0);
    p.x = (int16_t)EM(0xD6, 52, 0);
    CHECK(p.x > 100 && p.x < 200 && (int16_t)EM(0xD6, 0, 0) < 0, "it goes along with the caret: %d", p.x);
    arrow_key(HOME, 0, 0);
    CHECK((int16_t)EM(0xD6, 0, 0) == 0, "and back");
    new_edit(0, 0, 80, 20, u"");
    type("abcdefghijklmnopq");
    CHECK(reads(u"abcdefghij") && g_told[5] == 7u, "one that does not scroll is full when it is: %u", g_told[5]);
    new_edit(0x2000 | 8, 0, 200, 20, u"");
    type("a1b2");
    CHECK(reads(u"12"), "digits alone");
    new_edit(0x800, 0, 200, 20, u"read");
    type("x\b\x18");
    arrow_key(111, 0, 0);
    CHECK(reads(u"read"), "one to be read stays as it is");
    new_edit(8, 0, 200, 20, u"");
    type("aBc");
    CHECK(reads(u"ABC"), "capitals");
}

/* A text written and cut at random: its lines are those a control has that was given it whole. */
static void lines_agree(uint32_t style, uint32_t seed) {
    static const wch part[8][12] = {u"word ", u"\r\n", u"a", u" ", u"longerword", u"\r\n\r\n", u"x\r\ny", u"\t"};
    static wch text[9000];
    const uint32_t first = seed;
    uint64_t other;
    int bad = 0;

    new_edit(4 | 0x40 | style, 0, 130, 100, u"");
    for (int i = 0; i < 400 && !bad; i++) {
        const int32_t n = GetWindowTextLengthW(g_edit);
        uint32_t from, to;

        seed = seed * 1103515245u + 12345u;
        from = (seed >> 8) % (uint32_t)(n + 1);
        to = from + (seed >> 20) % 9u * ((seed >> 4) % 3u == 0u);
        EM(0xB1, from, to > (uint32_t)n ? (uint32_t)n : to);
        EM(0xC2, 1, part[(seed >> 16) % 8u]);
        if (i % 7 == 3) {
            EM(0xC7, 0, 0);
        }
        if (i % 20 == 19 && n < 8000) {
            (void)GetWindowTextW(g_edit, text, 9000);
            other = CreateWindowExW(0, u"Edit", text, WS_CHILD | 4 | 0x40 | style, 20, 30, 130, 100, g_paper, 6, 0, 0);
            bad = EM(0xBA, 0, 0) != SendMessageW(other, 0xBA, 0, 0);
            for (int64_t k = EM(0xBA, 0, 0); k-- > 0 && !bad;) {
                bad = EM(0xBB, k, 0) != SendMessageW(other, 0xBB, (uint64_t)k, 0);
            }
            (void)DestroyWindow(other);
        }
    }
    CHECK(!bad, "the lines differ from a fresh one's: style %x seed %u", style, first);
}

static void many_lines(void) {
    wch got[20] = {19};

    new_edit(4 | 0x40 | 0x80, 0, 200, 5 * 16, u"first\r\n\r\nthird line");
    CHECK(EM(0xBA, 0, 0) == 3 && EM(0xBB, 1, 0) == 7 && EM(0xBB, 2, 0) == 9 && EM(0xBB, 3, 0) == -1, "three lines");
    CHECK(EM(0xC9, 8, 0) == 1 && EM(0xC1, 10, 0) == 10 && EM(0xC4, 2, got) == 10 && got[0] == 't', "and what is in them");
    EM(0xB1, 4, 4);
    arrow_key(DOWN, 0, 0);
    CHECK(SEL() == 0x70007u, "down, through a shorter one");
    arrow_key(DOWN, 0, 0);
    CHECK(SEL() == (13u | 13u << 16), "to the same place: %x", SEL());
    arrow_key(UP, 1, 0);
    CHECK(SEL() == (7u | 13u << 16), "and up, choosing");
    arrow_key(LEFT, 0, 0);
    arrow_key(LEFT, 0, 0);
    CHECK(SEL() == 0x50005u, "a break is one step");
    type("\r");
    CHECK(EM(0xBA, 0, 0) == 4 && GetWindowTextLengthW(g_edit) == 21 && EM(0xCE, 0, 0) == 0, "Enter makes one more");
    type("\r\r\r");
    CHECK(EM(0xBA, 0, 0) == 7 && EM(0xCE, 0, 0) == 0, "with room for it");
    arrow_key(END, 0, 1);
    CHECK(EM(0xCE, 0, 0) == 2, "the last is brought to view: %d", (int)EM(0xCE, 0, 0));
    EM(0xB6, 0, -1);
    CHECK(EM(0xCE, 0, 0) == 1, "a program scrolls");

    new_edit(4 | 0x40 | WS_VSCROLL, 0, 81 + 17, 5 * 16, u"aaaa bbbb cccc dddddddddddddd e");
    CHECK(EM(0xBA, 0, 0) == 4 && EM(0xBB, 1, 0) == 10 && EM(0xBB, 2, 0) == 15 && EM(0xBB, 3, 0) == 25, "broken between words, and a long one where it must: %d %d %d %d",
          (int)EM(0xBA, 0, 0), (int)EM(0xBB, 1, 0), (int)EM(0xBB, 2, 0), (int)EM(0xBB, 3, 0));
    EM(0xB1, 0, 0);
    arrow_key(END, 0, 0);
    CHECK(SEL() == 0x90009u, "End is in the same line: %x", SEL());
    (void)SetWindowPos(g_edit, 0, 0, 0, 400, 80, SWP_NOMOVE | SWP_NOZORDER);
    CHECK(EM(0xBA, 0, 0) == 1, "wider, it is one again");
    new_edit(4 | 0x40, 0, 200, 80, u"a\rx\nb");
    EM(0xB1, 2, 3);
    EM(0xC2, 0, u"");
    CHECK(EM(0xBA, 0, 0) == 2 && EM(0xBB, 1, 0) == 3, "two halves make a break");
    new_edit(4, 0, 200, 2 * 16, u"");
    type("a\rb\rc");
    CHECK(reads(u"a\r\nbc") && g_told[5] == 1u, "one that does not scroll has the lines it shows");
    for (uint32_t i = 1; i <= 6u; i++) {
        lines_agree(0, i);
        lines_agree(0x80, i);
    }
}

static void edit_looks(void) {
    uint32_t a, b;
    int32_t x;

    new_edit(0x80, 0, 200, 20, u"abcdef");
    EM(0xB1, 1, 3);
    pump(0);
    x = (int16_t)EM(0xD6, 1, 0);
    a = count(g_edit, 0x0078D7u, 0, 0, 200, 20);
    CHECK(x == 8 && a > 150u && a < 256u && px(g_edit, 7, 0) == 0xFFFFFFu && px(g_edit, 8, 0) == 0x0078D7u && px(g_edit, 25, 0) == 0xFFFFFFu, "what is chosen is blue: %u", a);
    (void)SetFocus(0);
    pump(0);
    CHECK(!count(g_edit, 0x0078D7u, 0, 0, 200, 20), "but not without the focus");
    (void)SetFocus(g_edit);
    (void)SetWindowTextW(g_edit, u"");
    pump(0);
    a = count(g_edit, 0, 0, 0, 200, 20);
    CHECK(a == 16u && px(g_edit, 0, 3) == 0, "a caret: %u", a);
    for (uint32_t t0 = uh_now(); uh_now() - t0 < 400u;) {
        umsg_t m;

        (void)GetMessageW(&m, 0, 0, 0);
        (void)DispatchMessageW(&m);
    }
    CHECK(!count(g_edit, 0, 0, 0, 200, 20), "which blinks");
    (void)SetWindowTextW(g_edit, u"   ");
    pump(0);
    arrow_key(RIGHT, 0, 0);          /* seen from here on, whatever the blinking was at */
    arrow_key(RIGHT, 0, 0);
    CHECK(count(g_edit, 0, 0, 0, 200, 20) == 16u && px(g_edit, 16, 3) == 0, "moved, there is one");
    (void)SetWindowTextW(g_edit, u"");
    type("i");
    pump(0);
    (void)InvalidateRect(g_edit, 0, 1);
    pump(0);
    b = count(g_edit, 0, 8, 0, 10, 20);
    CHECK(b == 16u && px(g_edit, 8, 3) == 0, "and is seen again where one writes, whole: %u", b);
    (void)SetFocus(0);
    CHECK(!count(g_edit, 0, 8, 0, 10, 20), "and goes with the focus");
    new_edit(0xA0, 0, 200, 20, u"");
    type("ab");
    (void)SetFocus(0);
    pump(0);
    a = count(g_edit, 0, 0, 0, 8, 20);
    CHECK(a && a == count(g_edit, 0, 8, 0, 16, 20) && reads(u"ab"), "a password is not shown");
    EM(0xB1, 0, 2);
    (void)SendMessageW(g_edit, 0x301, 0, 0);
    (void)SetFocus(g_edit);
    EM(0xB1, 2, 2);
    type("\x16");
    CHECK(!reads(u"abab"), "nor copied");
    new_edit(2, 0, 200, 20, u"ab");
    CHECK((int16_t)EM(0xD6, 0, 0) == 184, "on the right");
    /* The mouse: pressed between two letters, dragged, and twice on a word. */
    new_edit(0x80, 0, 200, 20, u"one two");
    point(g_edit, -100 + 10);
    button(1);
    point(g_edit, -100 + 30);
    button(0);
    pump(0);
    CHECK(SEL() == 0x40001u && !GetCapture(), "chosen with the mouse: %x", SEL());
    (void)SendMessageW(g_edit, WM_LBUTTONDBLCLK, 1, 45 | 5 << 16);
    CHECK(SEL() == 0x70004u, "a word: %x", SEL());
}

static void edit_in_dialog(void) {
    uint64_t d;

    begin(0, 0x80C80000u | WS_VISIBLE, 4, 200, 100, u"Ask");
    item(0x81u, u"text", 5, TAB_STOP | WS_BORDER | 0x80u, 2, 2, 90, 14);
    item(0x81u, u"", 6, TAB_STOP | WS_BORDER | 4u, 2, 20, 90, 40);
    item(PUSH, u"OK", 1, TAB_STOP | 1u, 2, 70, 50, 14);
    item(PUSH, u"Cancel", 2, TAB_STOP, 60, 70, 50, 14);
    g_init = 1;
    d = CreateDialogIndirectParamW(0, g_t, 0, dialog, 0);
    in_front(d);
    pump(d);
    g_edit = ID(5);
    CHECK(GetFocus() == g_edit && SEL() == 0x40000u, "its text is chosen");
    key(30);
    pump(d);
    CHECK(reads(u"a"), "and what is typed replaces it");
    key(15);
    pump(d);
    g_edit = ID(6);
    CHECK(GetFocus() == g_edit, "Tab leaves it");
    key(48);
    pump(d);
    g_hears = 0;
    key(28);
    pump(d);
    CHECK(heard() == 1 && reads(u"b"), "Enter is the dialog's, of many lines too");
    key(15);
    pump(d);
    CHECK(GetFocus() == ID(1), "and so is Tab");
    (void)DestroyWindow(d);
    g_edit = 0;
}

/* ---- lists ------------------------------------------------------------------------------------------- */

static uint32_t g_chosen[6], g_drawn, g_measured, g_deleted, g_state;
static int64_t g_vkey = -1;
static char g_cbn[64];             /* by a combo box, one after another */
static int g_tell;

static int64_t keeper(uint64_t wnd, uint32_t msg, uint64_t wp, int64_t lp) {
    const uint32_t *d = (const uint32_t *)(intptr_t)lp;

    if (msg == WM_COMMAND && (wp & 0xFFFFu) == 7u && (wp >> 16) < 6u) {
        g_chosen[wp >> 16]++;
    } else if (msg == WM_COMMAND && (wp & 0xFFFFu) == 9u && (wp >> 16) <= 10u && g_tell < 63) {
        g_cbn[g_tell++] = "0123456789A"[wp >> 16];
        g_cbn[g_tell] = 0;
    } else if (msg == WM_DRAWITEM) {
        const udrawitem_t *i = (const udrawitem_t *)(intptr_t)lp;
        const uint64_t b = CreateSolidBrush((uint32_t)i->data);

        CHECK((i->type == 2u && i->id == 7u && wp == 7u) || (i->type == 3u && i->id == 9u && wp == 9u && i->wnd != 0u), "whose it is");
        (void)FillRect(i->dc, &i->r, b);
        (void)DeleteObject(b);
        g_drawn++;
        g_state |= i->state << 8 * (i->item & 3u);
        return 1;
    } else if (msg == 0x2Cu) {
        ((uint32_t *)(intptr_t)lp)[4] = 10u + 5u * d[2];
        g_measured++;
        return 1;
    } else if (msg == 0x2Du) {
        g_deleted++;
        return 1;
    } else if (msg == 0x2Eu) {
        return g_vkey;
    } else if (msg == 0x39u) {       /* by what each is, the greatest first */
        const uint64_t a = *(const uint64_t *)(intptr_t)(lp + 24), b = *(const uint64_t *)(intptr_t)(lp + 40);

        return a < b ? 1 : a > b ? -1 : 0;
    }
    return DefWindowProcW(wnd, msg, wp, lp);
}

static uint64_t g_keeper, g_list;
#define LB(m, w, l) ((int32_t)SendMessageW(g_list, (m), (uint64_t)(int64_t)(w), (int64_t)(intptr_t)(l)))

static void new_list(uint32_t style, int w, int h) {
    if (!g_keeper) {
        const uclassex_t c = {.size = sizeof(c), .proc = keeper, .brush = 16, .cls_name = u"Keeper"};

        (void)RegisterClassExW(&c);
        g_keeper = CreateWindowExW(0, u"Keeper", u"Lists", 0x10CF0000u, 0, 0, 600, 400, 0, 0, 0, 0);
    }
    (void)DestroyWindow(g_list);
    g_list = CreateWindowExW(0, u"ListBox", 0, WS_CHILD | WS_VISIBLE | 1u | style, 20, 30, w, h, g_keeper, 7, 0, 0);
    in_front(g_keeper);
    (void)SetFocus(g_list);
    pump(0);
    memset(g_chosen, 0, sizeof(g_chosen));
    g_drawn = g_measured = g_deleted = g_state = 0;
}

static void fill(int n) {
    wch s[4] = u"a0";

    for (int i = 0; i < n; i++) {
        s[0] = (wch)('a' + i / 10);
        s[1] = (wch)('0' + i % 10);
        (void)LB(0x180, 0, s);
    }
}

static int row_is(int i, const wch *s) {
    wch got[40] = u"?";

    return LB(0x189, i, got) >= 0 && same(got, s);
}

/* A place of the list's client area, and the button there. */
static void press_at(int32_t x, int32_t y) {
    upoint_t p = {x, y};

    (void)MapWindowPoints(g_list, g_keeper, &p, 1);
    uh_lock();
    user_pointer(g_keeper, p.x, p.y);
    user_button(0x110u, 1);
    uh_unlock();
    pump(0);
}

static void to_place(int32_t x, int32_t y) {
    upoint_t p = {x, y};

    (void)MapWindowPoints(g_list, g_keeper, &p, 1);
    uh_lock();
    user_pointer(g_keeper, p.x, p.y);
    uh_unlock();
    pump(0);
}

static void let_go(void) {
    button(0);
    pump(0);
}

static void list_rows(void) {
    char a[20] = "";
    uint64_t v = 0;
    int32_t some[9] = {0};

    new_list(2u, 100, 80);
    (void)LB(0x180, 0, u"Pear");
    (void)LB(0x180, 0, u"Apple");
    CHECK(LB(0x180, 0, u"fig") == 1 && SendMessageA(g_list, 0x180, 0, (int64_t)(intptr_t)"kiwi") == 2 && LB(0x18B, 0, 0) == 4, "sorted");
    CHECK(row_is(0, u"Apple") && row_is(1, u"fig") && row_is(2, u"kiwi") && row_is(3, u"Pear") && !row_is(4, u"?"), "in that order");
    CHECK(SendMessageA(g_list, 0x189, 2, (int64_t)(intptr_t)a) == 4 && !strcmp(a, "kiwi") && LB(0x18A, 0, 0) == 5, "in letters of a byte: %s", a);
    CHECK(LB(0x181, 0, u"zoo") == 0 && row_is(0, u"zoo") && LB(0x181, -1, u"end") == 5 && LB(0x181, 9, u"no") == -1, "put where it is said");
    CHECK(LB(0x18F, -1, u"F") == 2 && LB(0x18F, 2, u"f") == 2 && LB(0x1A2, -1, u"fi") == -1 && LB(0x1A2, -1, u"FIG") == 2 && LB(0x18F, 4, u"z") == 0, "found");
    CHECK(LB(0x186, 2, 0) == 2 && LB(0x188, 0, 0) == 2 && LB(0x187, 2, 0) == 1 && !g_chosen[1], "chosen by the program, which is not told");
    CHECK(LB(0x182, 0, 0) == 5 && LB(0x188, 0, 0) == 1 && LB(0x181, 0, u"a") == 0 && LB(0x188, 0, 0) == 2, "the same one, wherever it is");
    CHECK(LB(0x182, 2, 0) == 5 && LB(0x188, 0, 0) == -1 && LB(0x182, 5, 0) == -1, "until it is gone");
    CHECK(LB(0x18C, -1, u"ki") == 2 && LB(0x188, 0, 0) == 2 && LB(0x186, -1, 0) == -1 && LB(0x188, 0, 0) == -1, "by its text");
    CHECK(LB(0x19A, 1, 77) == 0 && LB(0x199, 1, 0) == 77 && LB(0x199, 9, 0) == -1, "what the program keeps with it");
    CHECK(LB(0x184, 0, 0) == 0 && LB(0x18B, 0, 0) == 0 && g_deleted == 1u, "emptied, and told of what it kept: %u", g_deleted);

    new_list(2u | 0x10u, 100, 80);   /* drawn by its owner, who says what comes first */
    for (int i = 0; i < 9; i++) {
        (void)LB(0x180, 0, i * 5 % 9 + 1);
    }
    for (int i = 0; i < 9; i++) {
        CHECK(LB(0x199, i, 0) == 9 - i, "by its owner's order: %d", i);
    }
    CHECK(LB(0x189, 2, &v) == 8 && v == 7u && LB(0x18F, -1, 7) == 2, "numbers, not texts");
    (void)SendMessageA(g_list, 0x180, 0, 30);
    CHECK(LB(0x199, 0, 0) == 30, "also from a program of bytes");
    (void)DestroyWindow(g_list);
    CHECK(g_deleted == 10u, "told of each that goes: %u", g_deleted);

    new_list(8u, 100, 80);
    fill(6);
    (void)LB(0x185, 1, 1);
    (void)LB(0x185, 1, 4);
    (void)LB(0x19B, 1, 2 | 3 << 16);
    (void)LB(0x183, 3, 2);
    CHECK(LB(0x190, 0, 0) == 2 && LB(0x191, 9, some) == 2 && some[0] == 1 && some[1] == 4 && LB(0x186, 1, 0) == -1, "several: %d %d", some[0], some[1]);
    CHECK(LB(0x185, 1, -1) == 0 && LB(0x190, 0, 0) == 6 && LB(0x185, 0, -1) == 0 && LB(0x190, 0, 0) == 0 && LB(0x185, 1, 6) == -1, "all, and none");
}

/* Against a list kept by the test. */
static void rows_agree(uint32_t seed) {
    static wch model[300][4];
    int n = 0, sel = -1, bad = 0;

    new_list(WS_VSCROLL | 0x100u, 100, 80);
    for (int i = 0; i < 600 && !bad; i++) {
        wch s[4] = u"x00";
        int at;

        seed = seed * 1103515245u + 12345u;
        at = (int)((seed >> 8) % (uint32_t)(n + 1));
        s[1] = (wch)('0' + (seed >> 20) % 10u);
        s[2] = (wch)('0' + (seed >> 24) % 10u);
        if (n && ((seed >> 16) % 5u < 2u || n == 299)) {
            at %= n;
            (void)LB(0x182, at, 0);
            memmove(model[at], model[at + 1], sizeof(model[0]) * (size_t)(n-- - at));
            sel = sel == at ? -1 : sel - (sel > at);
        } else {
            (void)LB(0x181, at, s);
            memmove(model[at + 1], model[at], sizeof(model[0]) * (size_t)(n++ - at));
            memcpy(model[at], s, sizeof(s));
            sel += sel >= at;
        }
        if (i % 9 == 0 && n) {
            sel = (int)((seed >> 12) % (uint32_t)n);
            (void)LB(0x186, sel, 0);
        }
        bad = LB(0x18B, 0, 0) != n || LB(0x188, 0, 0) != sel || LB(0x18E, 0, 0) > (n > 5 ? n - 5 : 0);
        for (int k = 0; i % 20 == 0 && k < n && !bad; k++) {
            bad = !row_is(k, model[k]);
        }
        CHECK(!bad, "rows differ after %d steps", i);
    }
}

static void list_used(void) {
    int32_t some[9] = {0};
    urect_t r;

    new_list(WS_VSCROLL, 100, 87);
    CHECK(GetClientRect(g_list, &r) && r.bottom == 80, "no row is cut: %d", r.bottom);
    fill(30);
    CHECK(GetClientRect(g_list, &r) && r.right == 83, "a bar when there are more than fit: %d", r.right);
    arrow_key(DOWN, 0, 0);
    CHECK(LB(0x188, 0, 0) == 1 && g_chosen[1] == 1u, "down, and said");
    arrow_key(109, 0, 0);            /* Page Down */
    CHECK(LB(0x188, 0, 0) == 4 && LB(0x18E, 0, 0) == 0, "to the last that is seen");
    arrow_key(109, 0, 0);
    CHECK(LB(0x188, 0, 0) == 8 && LB(0x18E, 0, 0) == 4, "and a page: %d %d", LB(0x188, 0, 0), LB(0x18E, 0, 0));
    arrow_key(END, 0, 0);
    arrow_key(DOWN, 0, 0);
    CHECK(LB(0x188, 0, 0) == 29 && LB(0x18E, 0, 0) == 25, "the end");
    key(48);                         /* b */
    pump(0);
    CHECK(LB(0x188, 0, 0) == 10 && LB(0x18E, 0, 0) == 10, "to a letter: %d %d", LB(0x188, 0, 0), LB(0x18E, 0, 0));
    key(48);
    pump(0);
    CHECK(LB(0x188, 0, 0) == 11, "and the next with it");
    (void)SendMessageW(g_list, WM_MOUSEWHEEL, (uint64_t)120 << 16, 0);
    CHECK(LB(0x18E, 0, 0) == 7 && LB(0x188, 0, 0) == 11, "the wheel scrolls and does not choose");
    (void)SendMessageW(g_list, 0x115, 7, 0);
    CHECK(LB(0x18E, 0, 0) == 25, "and so does the bar");
    (void)LB(0x197, 0, 0);
    memset(g_chosen, 0, sizeof(g_chosen));
    press_at(10, 20);
    CHECK(LB(0x188, 0, 0) == 1 && GetCapture() == g_list, "pressed");
    to_place(10, 55);
    CHECK(LB(0x188, 0, 0) == 3, "dragged");
    to_place(10, 95);
    for (uint32_t t0 = uh_now(); uh_now() - t0 < 400u;) {
        umsg_t m;

        (void)GetMessageW(&m, 0, 0, 0);
        (void)DispatchMessageW(&m);
    }
    CHECK(LB(0x18E, 0, 0) >= 5, "below it, it goes on by itself: %d", LB(0x18E, 0, 0));
    let_go();
    CHECK(!GetCapture() && g_chosen[1] > 3u, "let go");
    (void)SendMessageW(g_list, WM_LBUTTONDBLCLK, 1, 10 | 20 << 16);
    let_go();
    CHECK(g_chosen[2] == 1u, "twice");
    CHECK(LB(0x1A9, 0, 10 | 20 << 16) == LB(0x18E, 0, 0) + 1 && LB(0x1A9, 0, 10 | 200 << 16) >> 16 == 1, "what is at a point");

    new_list(0x800u | WS_VSCROLL, 100, 80);
    fill(5);
    press_at(10, 20);
    let_go();
    down(42, 1);
    press_at(10, 55);
    let_go();
    down(42, 0);
    CHECK(LB(0x191, 9, some) == 3 && some[0] == 1 && some[2] == 3, "a range with Shift");
    down(29, 1);
    press_at(10, 35);
    let_go();
    down(29, 0);
    CHECK(LB(0x191, 9, some) == 2 && some[0] == 1 && some[1] == 3, "one less with Ctrl");
    press_at(10, 5);
    to_place(10, 35);
    let_go();
    CHECK(LB(0x191, 9, some) == 3 && some[0] == 0 && some[2] == 2, "a range by dragging");
    arrow_key(DOWN, 0, 1);
    CHECK(LB(0x190, 0, 0) == 3 && LB(0x19F, 0, 0) == 3, "Ctrl goes and chooses nothing");
    arrow_key(UP, 0, 0);
    arrow_key(UP, 1, 0);
    CHECK(LB(0x191, 9, some) == 2 && some[0] == 1 && some[1] == 2, "one, and then two");
    new_list(8u, 100, 80);
    fill(5);
    press_at(10, 20);
    let_go();
    press_at(10, 55);
    let_go();
    CHECK(LB(0x191, 9, some) == 2 && some[0] == 1 && some[1] == 3, "each press one more");
    arrow_key(UP, 0, 0);
    key(57);
    pump(0);
    CHECK(LB(0x191, 9, some) == 3 && some[1] == 2, "and the space bar");

    new_list(0x400u, 100, 80);       /* its owner has a say in the keys */
    fill(5);
    g_vkey = 3;
    arrow_key(DOWN, 0, 0);
    CHECK(LB(0x188, 0, 0) == 3, "where it is sent");
    g_vkey = -2;
    arrow_key(DOWN, 0, 0);
    CHECK(LB(0x188, 0, 0) == 3, "or nowhere");
    g_vkey = -1;
}

static void list_looks(void) {
    urect_t r;

    new_list(0, 100, 80);
    fill(3);
    (void)LB(0x186, 1, 0);
    pump(0);
    CHECK(px(g_list, 50, 20) == 0x0078D7u && px(g_list, 50, 8) == 0xFFFFFFu && px(g_list, 50, 40) == 0xFFFFFFu, "the chosen one is blue");
    CHECK(count(g_list, 0xFFFFFFu, 0, 17, 20, 31) > 20u && count(g_list, 0, 0, 0, 20, 16) > 20u, "with white letters");
    (void)SendMessageW(g_list, 0x0B, 0, 0);
    (void)LB(0x186, 2, 0);
    pump(0);
    CHECK(px(g_list, 50, 20) == 0x0078D7u, "not seen while it is told not to draw");
    (void)SendMessageW(g_list, 0x0B, 1, 0);
    pump(0);
    CHECK(px(g_list, 50, 20) == 0xFFFFFFu && px(g_list, 50, 40) == 0x0078D7u, "and at once after");

    new_list(0x20u, 100, 80);        /* each its own height: 10, 15, 20, 25 */
    (void)LB(0x180, 0, 0x0000FF);
    (void)LB(0x180, 0, 0x00FF00);
    (void)LB(0x180, 0, 0xFF0000);
    (void)LB(0x180, 0, 0x00FFFF);
    (void)LB(0x186, 1, 0);
    pump(0);
    CHECK(g_measured == 4u && px(g_list, 5, 9) == 0xFF0000u && px(g_list, 5, 10) == 0x00FF00u && px(g_list, 5, 44) == 0x0000FFu && px(g_list, 5, 45) == 0xFFFF00u, "drawn by its owner, each as high as it said");
    CHECK((g_state & 0xFF00u) == 0x1100u && !(g_state & 0xFFu), "and which is chosen: %x", g_state);
    CHECK(LB(0x198, 2, &r) == 1 && r.top == 25 && r.bottom == 45 && LB(0x1A9, 0, 5 | 26 << 16) == 2, "where one is");

    new_list(0x200u | WS_HSCROLL, 100, 16 * 3 + 17);
    (void)LB(0x195, 40, 0);
    fill(20);
    CHECK(LB(0x198, 4, &r) == 1 && r.left == 40 && r.top == 16 && LB(0x1A9, 0, 45 | 20 << 16) == 4, "columns: %d %d", r.left, r.top);
    arrow_key(RIGHT, 0, 0);
    arrow_key(RIGHT, 0, 0);
    CHECK(LB(0x188, 0, 0) == 6 && LB(0x18E, 0, 0) == 3, "across, and scrolled by one: %d %d", LB(0x188, 0, 0), LB(0x18E, 0, 0));
    arrow_key(END, 0, 0);
    CHECK(LB(0x188, 0, 0) == 19 && LB(0x18E, 0, 0) == 15, "to the last column: %d", LB(0x18E, 0, 0));
    CHECK(LB(0x198, 13, &r) == 1 && r.left == -40 && r.top == 16, "one before what is seen: %d %d", r.left, r.top);
    new_list(0x2000u | 0x10u, 100, 80);
    CHECK(LB(0x1A7, 50000, 0) == 0 && LB(0x18B, 0, 0) == 50000 && LB(0x180, 0, 1) == -1, "a list that keeps nothing");
}

/* ---- combo boxes ------------------------------------------------------------------------------------ */

static uint64_t g_combo;
ubool_t IsWindowVisible(uint64_t wnd);
#define CB(m, w, l) ((int32_t)SendMessageW(g_combo, (m), (uint64_t)(int64_t)(w), (int64_t)(intptr_t)(l)))
#define CB_PART(i) (g_info.part[i])  /* itself, its edit control, its list */
static struct { uint32_t size, places[9]; uint64_t part[3]; } g_info;
static int g_had;

static void new_combo(uint32_t style, int w, int h) {
    (void)DestroyWindow(g_combo);
    (void)DestroyWindow(g_list);
    g_list = 0;
    g_combo = CreateWindowExW(0, u"ComboBox", u"start", WS_CHILD | WS_VISIBLE | style, 20, 30, w, h, g_keeper, 9, 0, 0);
    in_front(g_keeper);
    (void)SetFocus(g_keeper);
    pump(0);
    g_info.size = sizeof(g_info);
    CHECK(CB(0x164, 0, &g_info) == 1 && CB_PART(0) == g_combo && CB_PART(2), "its parts");
    g_cbn[g_tell = 0] = 0;
}

static void fill_combo(int n) {
    wch s[4] = u"a0";

    for (int i = 0; i < n; i++) {
        s[0] = (wch)('a' + i / 10);
        s[1] = (wch)('0' + i % 10);
        CHECK(CB(0x143, 0, s) == i, "row %d", i);
    }
}

/* What it said since this was last asked, a digit for each: A is 10. */
static int told(const char *want) {
    const int ok = !strcmp(g_cbn, want);

    if (!ok) {
        printf("told %s and not %s\n", g_cbn, want);
    }
    g_cbn[g_tell = 0] = 0;
    return ok;
}

static int says(const wch *want) {
    wch got[40] = u"?";

    return GetWindowTextW(g_combo, got, 40) == (int32_t)SendMessageW(g_combo, 0xEu, 0, 0) && same(got, want);
}

/* In the open list, at a place of its own window. */
static void over_list(int32_t x, int32_t y) {
    uh_lock();
    user_pointer(CB_PART(2), x + 1, y + 1);
    uh_unlock();
    pump(0);
}

static void combo_chosen(void) {
    urect_t r, l;

    new_combo(3u | WS_VSCROLL, 120, 150);
    CHECK(GetWindowRect(g_combo, &r) && r.bottom - r.top == 24 && CB(0x154, -1, 0) == 16, "as high as its field: %d", r.bottom - r.top);
    CHECK(CB(0x152, 0, &l) == 1 && l.bottom - l.top == 150, "and the rest is for the list: %d", l.bottom - l.top);
    fill_combo(30);
    CHECK(CB(0x147, 0, 0) == -1 && says(u"") && !CB_PART(1), "nothing chosen");
    CHECK(CB(0x14E, 12, 0) == 12 && says(u"b2") && told(""), "chosen by the program, which is not told");
    click(g_combo);
    pump(0);
    CHECK(told("37") && CB(0x157, 0, 0) == 1 && GetFocus() == g_combo && GetCapture() == CB_PART(2), "opened by the mouse");
    CHECK(GetWindowRect(CB_PART(2), &l) && l.left == r.left && l.top == r.bottom && l.right == r.right && l.bottom - l.top <= 126 && l.bottom - l.top > 100,
          "below it: %d", l.bottom - l.top);
    CHECK(GetClientRect(g_combo, &l) && l.right == 120, "the bar is the list's only: %d", l.right);
    CHECK(g_last->wnd == CB_PART(2) && g_last->c->w == 120 && (g_last->c->px[0] & 0xFFFFFFu) == 0x646464u, "which has a line round it: %d", g_last->c->w);
    CHECK(CB(0x15B, 0, 0) == 12, "with what is chosen in sight: %d", CB(0x15B, 0, 0));
    over_list(20, 40);
    CHECK(CB(0x147, 0, 0) == 14 && told(""), "what the mouse is over is marked: %d", CB(0x147, 0, 0));
    button(1);
    pump(0);
    button(0);
    pump(0);
    CHECK(told("981") && CB(0x147, 0, 0) == 14 && says(u"b4") && !CB(0x157, 0, 0) && !GetCapture() && !IsWindowVisible(CB_PART(2)), "and chosen when let go");
    click(g_combo);
    pump(0);
    over_list(20, 8);
    CHECK(CB(0x147, 0, 0) == 14 && CB(0x15B, 0, 0) == 14, "opened again");
    over_list(20, 24);
    over_list(20, -200);
    button(1);
    pump(0);
    button(0);
    pump(0);
    CHECK(told("7A8") && CB(0x147, 0, 0) == 14 && says(u"b4"), "pressed elsewhere: as it was");
    (void)CB(0x14F, 1, 0);
    CHECK(CB(0x157, 0, 0) == 1 && told("7"), "opened by the program");
    (void)SetFocus(g_keeper);
    CHECK(!CB(0x157, 0, 0) && told("A84"), "closed when the focus goes");
    (void)CB(0x144, 14, 0);
    CHECK(CB(0x147, 0, 0) == -1 && says(u"") && CB(0x146, 0, 0) == 29, "what was chosen is gone");
    CHECK(CB(0x160, 200, 0) == 200, "wider");
    (void)CB(0x14F, 1, 0);
    CHECK(GetWindowRect(CB_PART(2), &l) && l.right - l.left == 200, "the list is: %d", l.right - l.left);
    (void)CB(0x14F, 0, 0);
    (void)CB(0x14B, 0, 0);
    (void)CB(0x143, 0, u"only");
    (void)CB(0x14F, 1, 0);
    CHECK(GetWindowRect(CB_PART(2), &l) && l.bottom - l.top == 18, "no higher than its rows: %d", l.bottom - l.top);
    l.left = (int32_t)GetWindowLongPtrW(CB_PART(2), GWL_STYLE);
    CHECK(((uint32_t)l.left & WS_POPUP) != 0u, "a window by itself");
    g_had = (int)g_surfaces;
    (void)DestroyWindow(g_combo);
    CHECK(!IsWindow(CB_PART(2)) && (int)g_surfaces == g_had - 1, "and it goes with the rest");
}

static void combo_keys(void) {
    new_combo(3u | WS_VSCROLL, 120, 150);
    fill_combo(30);
    (void)SetFocus(g_combo);
    arrow_key(DOWN, 0, 0);
    CHECK(says(u"a0") && told("391"), "down: the first");
    arrow_key(DOWN, 0, 0);
    CHECK(says(u"a1") && told("91"), "and the next");
    arrow_key(END, 0, 0);
    CHECK(says(u"c9") && told("91"), "the end");
    key(48);                         /* b */
    pump(0);
    CHECK(says(u"b0") && told("91"), "a letter");
    arrow_key(62, 0, 0);             /* F4 */
    CHECK(CB(0x157, 0, 0) == 1 && told("7"), "F4 opens");
    arrow_key(DOWN, 0, 0);
    CHECK(says(u"b1") && told("1") && CB(0x157, 0, 0) == 1, "the keys are the list's, and it stays open");
    CHECK((SendMessageW(g_combo, WM_GETDLGCODE, 27, (int64_t)(intptr_t)&(umsg_t){.msg = WM_KEYDOWN, .wp = 27}) & DLGC_WANTMESSAGE) != 0, "Esc is not the dialog's");
    arrow_key(1, 0, 0);
    CHECK(says(u"b0") && told("A8") && !CB(0x157, 0, 0), "Esc: as it was");
    CHECK((SendMessageW(g_combo, WM_GETDLGCODE, 27, (int64_t)(intptr_t)&(umsg_t){.msg = WM_KEYDOWN, .wp = 27}) & DLGC_WANTMESSAGE) == 0, "but when it is closed");
    down(56, 1);
    arrow_key(DOWN, 0, 0);
    CHECK(CB(0x157, 0, 0) == 1 && told("7"), "Alt and down opens");
    down(56, 0);
    pump(0);
    arrow_key(DOWN, 0, 0);
    arrow_key(28, 0, 0);
    CHECK(says(u"b1") && told("198") && !CB(0x157, 0, 0), "Enter: that one");
    (void)CB(0x155, 1, 0);
    arrow_key(DOWN, 0, 0);
    CHECK(CB(0x157, 0, 0) == 1 && CB(0x156, 0, 0) == 1, "the other way of its keys: down opens");
    (void)CB(0x14F, 0, 0);
}

static void combo_written(void) {
    int32_t a = -1, b = -1;
    urect_t r;

    new_combo(2u | 0x40u, 120, 150);
    fill_combo(12);
    CHECK(says(u"start") && CB_PART(1), "its own text");
    (void)SetFocus(g_combo);
    CHECK(GetFocus() == CB_PART(1) && told("3") && CB(0x140, &a, &b) >= 0 && a == 0 && b == 5, "the edit control has it, all marked: %d %d", a, b);
    key(48);
    pump(0);
    CHECK(says(u"b") && told("65") && CB(0x147, 0, 0) == -1, "written");
    (void)CB(0x14E, 3, 0);
    CHECK(says(u"a3"), "chosen by the program");
    told("");
    arrow_key(DOWN, 0, 0);
    CHECK(says(u"a4") && g_tell && strchr(g_cbn, '1'), "the arrows go through the list");
    arrow_key(HOME, 0, 0);
    CHECK(says(u"a4") && CB(0x140, &a, &b) >= 0 && a == 0 && b == 0, "but Home is the field's");
    g_cbn[g_tell = 0] = 0;
    arrow_key(62, 0, 0);
    arrow_key(DOWN, 0, 0);
    CHECK(says(u"a5"), "open, too");
    arrow_key(1, 0, 0);
    CHECK(says(u"a4") && CB(0x147, 0, 0) == 4, "and Esc takes both back");
    CHECK(CB(0x14D, -1, u"B1") == 11 && says(u"b1") && CB(0x14D, -1, u"zz") == -1 && says(u"b1"), "found by how it begins");
    (void)SetWindowTextW(g_combo, u"mine");
    CHECK(CB(0x14D, -1, u"zz") == -1 && says(u"mine"), "and what is not there changes nothing");
    (void)CB(0x14E, 11, 0);
    CHECK(CB(0x142, 0, 1 << 16) != -1 && CB(0x140, &a, &b) >= 0 && a == 0 && b == 1, "a part marked");
    (void)CB(0x141, 3, 0);
    (void)SetWindowTextW(g_combo, u"");
    key(48);
    key(48);
    key(48);
    key(48);
    pump(0);
    CHECK(says(u"bbb"), "no more than allowed");
    (void)CB(0x153, -1, 30);
    CHECK(GetWindowRect(g_combo, &r) && r.bottom - r.top == 38 && GetWindowRect(CB_PART(1), &r) && r.bottom - r.top == 30, "a higher field: %d", r.bottom - r.top);
    (void)CB(0x14B, 0, 0);
    CHECK(says(u"") && !CB(0x146, 0, 0), "emptied");
    (void)EnableWindow(g_combo, 0);
    CHECK(!IsWindowEnabled(CB_PART(1)), "off with all it has");
    told("");
    g_cbn[g_tell = 0] = 0;

    new_combo(1u | WS_VSCROLL, 120, 24 + 5 * 16 + 2);
    fill_combo(12);
    CHECK(IsWindowVisible(CB_PART(2)) && GetWindowRect(CB_PART(2), &r) && r.bottom - r.top == 82 && GetParent(CB_PART(2)) == g_combo, "a list that is always there: %d", r.bottom - r.top);
    click(CB_PART(2));
    pump(0);
    CHECK(CB(0x147, 0, 0) == 2 && says(u"a2") && strchr(g_cbn, '1'), "pressed in it: %d %s", CB(0x147, 0, 0), g_cbn);
    (void)CB(0x14F, 1, 0);
    CHECK(!CB(0x157, 0, 0), "never opened");
}

static void combo_looks(void) {
    uint32_t was;

    new_combo(3u, 120, 150);
    fill_combo(3);
    pump(0);
    CHECK(px(g_combo, 50, 12) == 0xFFFFFFu && px(g_combo, 0, 0) == 0xA0A0A0u && px(g_combo, 110, 3) == 0xF0F0F0u, "a white field and a button: %x %x %x",
          px(g_combo, 50, 12), px(g_combo, 0, 0), px(g_combo, 110, 3));
    (void)SetFocus(g_combo);
    pump(0);
    CHECK(px(g_combo, 80, 12) == 0x0078D7u && px(g_combo, 0, 0) == 0x0078D7u, "blue with the focus: %x", px(g_combo, 80, 12));
    (void)CB(0x14F, 1, 0);
    pump(0);
    CHECK(px(g_combo, 80, 12) == 0xFFFFFFu, "and not when the list has it");
    (void)CB(0x14F, 0, 0);
    new_combo(3u | 0x10u, 120, 150);
    was = g_drawn;
    (void)CB(0x143, 0, 0x0000FF);
    (void)CB(0x143, 0, 0x00FF00);
    (void)CB(0x14E, 1, 0);
    pump(0);
    CHECK(g_drawn > was && px(g_combo, 50, 6) == 0x00FF00u && CB(0x150, 1, 0) == 0x00FF00 && CB(0x154, -1, 0) == 5, "drawn by its owner, as high as it said: %x", px(g_combo, 50, 6));
    was = g_drawn;
    (void)CB(0x14F, 1, 0);
    pump(0);
    CHECK(g_drawn >= was + 2u && px(CB_PART(2), 50, 3) == 0xFF0000u, "and its list, which is said to be the combo box: %x", px(CB_PART(2), 50, 3));
    (void)CB(0x14F, 0, 0);
    (void)DestroyWindow(g_combo);
    CHECK(g_deleted == 2u, "who hears what went: %u", g_deleted);
    g_combo = 0;
}

static void combos(void) {
    g_deleted = 0;
    combo_chosen();
    combo_keys();
    combo_written();
    combo_looks();
}

static void lists(void) {
    list_rows();
    for (uint32_t i = 1; i <= 4u; i++) {
        rows_agree(i);
    }
    list_used();
    list_looks();
    combos();
    (void)DestroyWindow(g_keeper);
}

/* ---- menus -------------------------------------------------------------------------------------------- */

typedef struct { uint8_t how; uint16_t key, id; } keyrow_t;
uint64_t CreateMenu(void), GetSubMenu(uint64_t h, int32_t i), LoadMenuIndirectW(const void *t), LoadMenuW(uint64_t inst, const wch *name);
uint64_t GetSystemMenu(uint64_t wnd, ubool_t as_new), LoadAcceleratorsW(uint64_t inst, const wch *name), CreateAcceleratorTableW(const keyrow_t *k, int32_t n);
ubool_t AppendMenuA(uint64_t h, uint32_t flags, uint64_t id, const char *what), InsertMenuW(uint64_t h, uint32_t at, uint32_t flags, uint64_t id, const wch *what);
ubool_t ModifyMenuW(uint64_t h, uint32_t at, uint32_t flags, uint64_t id, const wch *what), DeleteMenu(uint64_t h, uint32_t at, uint32_t flags);
ubool_t RemoveMenu(uint64_t h, uint32_t at, uint32_t flags), SetMenu(uint64_t wnd, uint64_t h), EndMenu(void), DestroyAcceleratorTable(uint64_t h);
ubool_t EnableMenuItem(uint64_t h, uint32_t what, uint32_t flags), CheckMenuRadioItem(uint64_t h, uint32_t a, uint32_t b, uint32_t one, uint32_t flags);
ubool_t TrackPopupMenu(uint64_t h, uint32_t flags, int32_t x, int32_t y, int32_t zero, uint64_t wnd, const void *r);
ubool_t GetMenuItemRect(uint64_t wnd, uint64_t h, uint32_t i, urect_t *r), SetMenuDefaultItem(uint64_t h, uint32_t what, uint32_t by_place);
uint32_t CheckMenuItem(uint64_t h, uint32_t what, uint32_t flags), GetMenuState(uint64_t h, uint32_t what, uint32_t flags), GetMenuItemID(uint64_t h, int32_t i);
uint32_t GetMenuDefaultItem(uint64_t h, uint32_t by_place, uint32_t flags);
int32_t GetMenuStringA(uint64_t h, uint32_t what, char *to, int32_t cap, uint32_t flags), GetMenuStringW(uint64_t h, uint32_t what, wch *to, int32_t cap, uint32_t flags);
int32_t TranslateAcceleratorW(uint64_t wnd, uint64_t h, umsg_t *m), MenuItemFromPoint(uint64_t wnd, uint64_t h, upoint_t p);
int32_t CopyAcceleratorTableW(uint64_t h, keyrow_t *to, int32_t cap);
ubool_t GetMenuItemInfoW(uint64_t h, uint32_t what, ubool_t by_place, void *i), SetMenuItemInfoW(uint64_t h, uint32_t what, ubool_t by_place, const void *i);

static uint64_t g_holder, g_bar, g_file, g_more, g_edits;
static char g_heardm[128];           /* a letter for each message, in order */
static int g_hm, g_sel_id, g_sel_flags, g_command, g_source, g_context;
static int64_t g_char_answer;
static const void *g_resource;

static int64_t holder(uint64_t wnd, uint32_t msg, uint64_t wp, int64_t lp) {
    char c = 0;

    switch (msg) {
    case 0x211u: c = wp ? 'e' : 'E'; break;
    case 0x116u: c = 'I'; break;
    case 0x117u: c = 'P'; break;
    case 0x125u: c = 'U'; break;
    case 0x212u: c = 'X'; break;
    case 0x11Fu:
        g_sel_id = (int)(wp & 0xFFFFu);
        g_sel_flags = (int)(wp >> 16);
        break;
    case 0x120u: return g_char_answer;
    case WM_COMMAND:
        c = 'C';
        g_command = (int)(wp & 0xFFFFu);
        g_source = (int)(wp >> 16);
        break;
    case 0x07Bu: g_context = (int)lp; return 0;
    case 0x2Cu:
        ((uint32_t *)(intptr_t)lp)[3] = 30;
        ((uint32_t *)(intptr_t)lp)[4] = 40;
        return 1;
    case WM_DRAWITEM: {
        const udrawitem_t *i = (const udrawitem_t *)(intptr_t)lp;
        const uint64_t b = CreateSolidBrush((uint32_t)i->data);

        CHECK(i->type == 1u && !wp, "a menu's");
        (void)FillRect(i->dc, &i->r, b);
        (void)DeleteObject(b);
        return 1;
    }
    default: break;
    }
    if (c && g_hm < 127) {
        g_heardm[g_hm++] = c;
        g_heardm[g_hm] = 0;
    }
    return DefWindowProcW(wnd, msg, wp, lp);
}

static int heard_menu(const char *want) {
    const int ok = !strcmp(g_heardm, want);

    if (!ok) {
        printf("heard %s and not %s\n", g_heardm, want);
    }
    g_heardm[g_hm = 0] = 0;
    return ok;
}

/* The pointer to a row, wherever it is shown; or to a place of the screen. */
static void to_screen(int32_t x, int32_t y) {
    const int32_t bar = GetMenu(g_holder) ? 20 : 0;
    upoint_t o = {0, 0};

    (void)MapWindowPoints(g_holder, 0, &o, 1);
    uh_lock();
    user_pointer(g_holder, x - o.x, y - o.y + bar);
    uh_unlock();
}
static void to_row(uint64_t h, uint32_t i) {
    urect_t r = {0, 0, 0, 0};

    CHECK(GetMenuItemRect(g_holder, h, i, &r), "row %u is there", i);
    to_screen((r.left + r.right) / 2, (r.top + r.bottom) / 2);
}
static uint64_t popup_of(uint64_t h) {
    for (const us_t *s = g_last; s; s = s->under) {
        if (s->wnd != g_holder && SendMessageW(s->wnd, 0x1E1u, 0, 0) == (int64_t)h) {
            return s->wnd;
        }
    }
    return 0;
}

/* While a menu has the loop, a timer does one thing after another, each when the last was heard. */
static void (*g_play)(int);
static void tick(uint64_t wnd, uint32_t msg, uint64_t id, uint32_t time) {
    (void)wnd, (void)msg, (void)id, (void)time;
    if (g_step > 60) {
        CHECK(0, "it went on for ever");
        (void)EndMenu();
    }
    g_play(g_step++);
}
static void play(void (*what)(int)) {
    g_play = what;
    g_step = 0;
    (void)SetTimer(g_holder, 77, 10, tick);
}
static void played(void) {
    (void)KillTimer(g_holder, 77);
    pump(0);
}

static const uint16_t g_plain[] = {
    0, 0,
    0x10, '&', 'F', 'i', 'l', 'e', 0,
    0, 11, '&', 'O', 'p', 'e', 'n', '\t', 'F', '2', 0,
    0, 0, 0,
    0x10, 'M', '&', 'o', 'r', 'e', 0,
    8, 21, 'A', 0,
    0x80 | 1, 22, 'B', 0,
    0x80, 12, 'E', '&', 'x', 'i', 't', 0,
    0x90, '&', 'E', 'd', 'i', 't', 0,
    0x80, 31, '&', 'C', 'u', 't', 0};

static void menu_rows(void) {
    static const uint16_t ex[] = {1, 4, 0, 0,
                                  0, 0, 0, 0, 5, 0, 1, 'T', 'o', 'p', 0, 0, 0, 0,
                                  0x200, 0, 8, 0, 9, 0, 0x80, 'x', 0, 0,
                                  0, 0, 3, 0, 6, 0, 0x80, 'E', 'n', 'd', 0};
    struct { uint32_t size, mask, type, state, id; uint64_t sub, on, off, data; void *text; uint32_t len; uint64_t bitmap; } i = {.size = 80, .mask = 0x1FFu & ~0x10u};
    wch s[20];
    char a[20];
    uint64_t h = LoadMenuIndirectW(g_plain), sub;
    int64_t before;

    CHECK(h && GetMenuItemCount(h) == 2 && GetMenuItemCount(GetSubMenu(h, 0)) == 4 && GetMenuItemCount(GetSubMenu(GetSubMenu(h, 0), 2)) == 2, "out of a resource");
    CHECK(GetMenuStringW(h, 11, s, 20, 0) == 8 && same(s, u"&Open\tF2") && GetMenuStringA(h, 1, a, 4, 0x400) == 3 && !strcmp(a, "&Ed"), "its texts");
    CHECK(GetMenuState(h, 0, 0x400) == 0x410u && GetMenuState(h, 1, 0x400) == 0x110u && GetMenuState(h, 21, 0) == 8u && GetMenuState(h, 22, 0) == 1u, "its state: %x", GetMenuState(h, 0, 0x400));
    CHECK(GetMenuState(GetSubMenu(h, 0), 1, 0x400) == 0x800u && GetMenuItemID(h, 0) == 0xFFFFFFFFu && GetMenuItemID(GetSubMenu(h, 0), 3) == 12u, "a line between");
    sub = GetSubMenu(h, 0);
    CHECK(DestroyMenu(h) && !IsMenu(h) && !IsMenu(sub) && !DestroyMenu(h), "gone with all under it");

    h = LoadMenuIndirectW(ex);
    i.text = s;
    i.len = 20;
    CHECK(h && GetMenuItemInfoW(h, 9, 0, &i) && i.type == 0x200u && i.state == 8u && i.id == 9u && same(s, u"x") && i.len == 1u, "the newer kind: %x %x", i.type, i.state);
    CHECK(GetMenuState(h, 6, 0) == 3u && GetMenuItemCount(h) == 2, "and what is behind its menu");
    (void)DestroyMenu(h);

    h = CreateMenu();
    CHECK(AppendMenuA(h, 0, 1, "on\xE9") && AppendMenuW(h, 0, 3, u"three") && InsertMenuW(h, 3, 0, 2, u"two") && InsertMenuW(h, 0, 0x400, 9, u"first"), "put");
    CHECK(GetMenuItemID(h, 0) == 9u && GetMenuItemID(h, 1) == 1u && GetMenuItemID(h, 2) == 2u && GetMenuItemID(h, 3) == 3u && GetMenuStringW(h, 1, s, 20, 0) == 3 && s[2] == 0xE9, "in order");
    CHECK(CheckMenuItem(h, 2, 8) == 0u && CheckMenuItem(h, 2, 0) == 8u && CheckMenuItem(h, 77, 8) == 0xFFFFFFFFu && EnableMenuItem(h, 0, 0x401) == 0 && EnableMenuItem(h, 9, 0) == 1, "what was before");
    CHECK(CheckMenuRadioItem(h, 1, 3, 2, 0) && CheckMenuRadioItem(h, 1, 3, 3, 0) && GetMenuState(h, 2, 0) == 0x200u && GetMenuState(h, 3, 0) == 0x208u, "one of them");
    CHECK(GetMenuDefaultItem(h, 0, 0) == 0xFFFFFFFFu && SetMenuDefaultItem(h, 2, 0) && SetMenuDefaultItem(h, 0, 1) && GetMenuDefaultItem(h, 0, 0) == 9u, "what twice would mean");
    sub = CreatePopupMenu();
    (void)AppendMenuW(sub, 0, 50, u"deep");
    CHECK(AppendMenuW(h, 0x10, sub, u"Sub") && CheckMenuItem(h, 50, 8) == 0u && GetMenuState(sub, 50, 0) == 8u, "found under it");
    CHECK(ModifyMenuW(h, 50, 0, 51, u"deeper") && GetMenuItemID(sub, 0) == 51u, "and changed");
    CHECK(RemoveMenu(h, 4, 0x400) && IsMenu(sub) && AppendMenuW(h, 0x10, sub, u"Sub") && DeleteMenu(h, 4, 0x400) && !IsMenu(sub), "taken out, and deleted");
    CHECK(AppendMenuW(h, 0x10, h, u"itself") && CheckMenuItem(h, 1234, 8) == 0xFFFFFFFFu, "under itself");
    before = g_blocks;
    for (int k = 0; k < 700; k++) {
        CHECK(DestroyMenu(CreatePopupMenu()), "handle %d", k);
    }
    CHECK(DestroyMenu(h) && g_blocks < before, "all given back");
}

static void new_holder(uint32_t ex) {
    static const uclassex_t c = {.size = sizeof(c), .style = 8u, .proc = holder, .brush = 16, .menu_name = (const wch *)5, .cls_name = u"Holder"};
    static int there;

    g_resource = g_plain;
    there = there || RegisterClassExW(&c);
    g_holder = CreateWindowExW(ex, u"Holder", u"Menus", 0x10CF0000u, 50, 60, 600, 400, 0, 0, 0, 0);
    in_front(g_holder);
    pump(0);
    g_bar = GetMenu(g_holder);
    g_file = GetSubMenu(g_bar, 0);
    g_more = GetSubMenu(g_file, 2);
    g_edits = GetSubMenu(g_bar, 1);
    g_heardm[g_hm = 0] = 0;
    g_command = -1;
}

static void with_the_mouse(int step) {
    switch (step) {
    case 0:
        CHECK(popup_of(g_file) && heard_menu("EIP") && GetCapture() == g_holder && GetFocus() == g_holder, "pressed, it opens");
        CHECK(GetMenuItemRect(g_holder, g_bar, 0, &(urect_t){0, 0, 0, 0}), "a bar");
        button(0);
        break;
    case 1:
        CHECK(popup_of(g_file) != 0u, "and stays when let go");
        to_row(g_file, 0);
        break;
    case 2:
        CHECK(g_sel_id == 11 && (g_sel_flags & 0x80), "marked: %d", g_sel_id);
        CHECK(px(popup_of(g_file), 5, 5) == 0x3399FFu && px(popup_of(g_file), 5, 30) == 0xF0F0F0u, "and blue: %x", px(popup_of(g_file), 5, 5));
        to_row(g_file, 2);
        break;
    case 3:
        CHECK(popup_of(g_more) && heard_menu("P"), "what is under it comes");
        to_row(g_more, 1);
        break;
    case 4:
        button(1);
        button(0);
        break;
    case 5:
        CHECK(popup_of(g_more) && g_sel_id == 22, "one that is off does nothing");
        to_row(g_file, 3);
        break;
    case 6:
        CHECK(!popup_of(g_more) && popup_of(g_file) && heard_menu("U"), "left, it closes");
        to_row(g_bar, 1);
        break;
    case 7:
        CHECK(!popup_of(g_file) && popup_of(g_edits) && heard_menu("UP"), "along the bar");
        to_row(g_bar, 0);
        break;
    case 8:
        to_row(g_file, 3);
        break;
    case 9:
        button(1);
        button(0);
        break;
    default:
        CHECK(0, "chosen, it is over");
        (void)EndMenu();
    }
}

static void beside(int step) {
    if (step == 0) {
        button(0);
        to_screen(600, 400);
    } else if (step == 1) {
        CHECK(popup_of(g_file) != 0u, "still open");
        button(1);
    } else {
        CHECK(0, "pressed beside it, it is over");
        (void)EndMenu();
    }
}

static void press_bar(uint32_t i) {
    to_row(g_bar, i);
    button(1);
}

static void menu_mouse(void) {
    urect_t c, r;
    upoint_t o = {0, 0};

    new_holder(0);
    CHECK(g_bar && GetWindowRect(g_holder, &r) && GetClientRect(g_holder, &c) && r.bottom - r.top == c.bottom + 31 + 8 + 20, "its class's, twenty high: %d", c.bottom);
    (void)MapWindowPoints(g_holder, 0, &o, 1);
    CHECK(GetMenuItemRect(g_holder, g_bar, 1, &r) && r.top == o.y - 20 && r.bottom == o.y && MenuItemFromPoint(g_holder, g_bar, (upoint_t){r.left, r.top}) == 1, "above what is its own");
    CHECK((g_last->c->px[5 * g_last->c->w + 300] & 0xFFFFFFu) == 0xF0F0F0u, "drawn");
    play(with_the_mouse);
    press_bar(0);
    pump(0);
    played();
    CHECK(g_step == 10 && heard_menu("UPUXC") && g_command == 12 && !g_source, "chosen: %d at %d", g_command, g_step);
    CHECK(!GetCapture() && g_surfaces == 1u && g_sel_flags == 0xFFFF && !g_sel_id, "and nothing of it is left: %u", g_surfaces);
    play(beside);
    press_bar(0);
    pump(0);
    button(0);
    played();
    CHECK(g_step == 2 && heard_menu("EIPUX") && g_surfaces == 1u, "sent away: %d", g_step);
}

static void with_keys(int step) {
    switch (step) {
    case 0:
        CHECK(!popup_of(g_file) && heard_menu("EI") && g_sel_id == 0 && g_sel_flags == 0x8090, "Alt marks the first word: %x", g_sel_flags);
        key(DOWN);
        break;
    case 1:
        CHECK(popup_of(g_file) && g_sel_id == 11, "down opens it: %d", g_sel_id);
        key(DOWN);
        break;
    case 2:
        CHECK(g_sel_id == 2 && !popup_of(g_more), "over the line: %d", g_sel_id);
        key(RIGHT);
        break;
    case 3:
        CHECK(popup_of(g_more) && g_sel_id == 21, "into what is under it: %d", g_sel_id);
        key(LEFT);
        break;
    case 4:
        CHECK(!popup_of(g_more) && popup_of(g_file), "and back");
        key(UP);
        key(RIGHT);
        break;
    case 5:
        CHECK(popup_of(g_edits) && !popup_of(g_file) && g_sel_id == 31, "to the next word: %d", g_sel_id);
        key(1);
        break;
    case 6:
        CHECK(!popup_of(g_edits) && GetCapture() == g_holder, "Esc closes one");
        key(33);                     /* f */
        break;
    case 7:
        CHECK(popup_of(g_file) && g_sel_id == 11, "a letter opens");
        g_char_answer = 0;
        key(16);
        break;
    case 8:
        CHECK(popup_of(g_file) != 0u, "one that is nobody's does nothing");
        key(45);                     /* x */
        break;
    default:
        CHECK(0, "a letter chooses");
        (void)EndMenu();
    }
}

static void gives_up(int step) {
    if (step == 0) {
        uh_lock();
        user_focus(g_holder, 0);
        uh_unlock();
    } else {
        CHECK(0, "without the focus it is over");
        (void)EndMenu();
    }
}

static void enters(int step) {
    if (step == 0) {
        CHECK(popup_of(g_edits) != 0u && g_sel_id == 31, "Alt with a letter: %d", g_sel_id);
        key(28);
    } else {
        CHECK(0, "Enter chooses");
        (void)EndMenu();
    }
}

static void menu_keys(void) {
    play(with_keys);
    key(56);
    pump(0);
    played();
    CHECK(g_step == 9 && g_command == 12 && g_surfaces == 1u, "with the keys alone: %d at %d", g_command, g_step);
    (void)heard_menu(g_heardm);
    play(enters);
    down(56, 1);
    key(18);                         /* e */
    down(56, 0);
    pump(0);
    played();
    CHECK(g_step == 1 && g_command == 31, "%d at %d", g_command, g_step);
    (void)heard_menu(g_heardm);
    down(56, 1);
    down(30, 1);
    down(30, 0);
    down(56, 0);
    pump(0);
    CHECK(heard_menu("EIX"), "a letter that is nobody's, and Alt with something in between is not Alt alone");
    play(gives_up);
    key(68);                         /* F10 */
    pump(0);
    played();
    CHECK(g_step == 1 && heard_menu("EIX"), "gone with the focus: %d", g_step);
    in_front(g_holder);
    pump(0);
}

static uint64_t g_pop;
static void over_third(int step) {
    if (step == 0) {
        urect_t r, w;

        CHECK(popup_of(g_pop) && GetWindowRect(popup_of(g_pop), &w) && w.left == 200 && w.top == 180, "where it was asked for: %d %d", w.left, w.top);
        CHECK(GetMenuItemRect(g_holder, g_pop, 1, &r) && r.bottom - r.top == 40, "as high as its owner says: %d", r.bottom - r.top);
        CHECK(px(popup_of(g_pop), 30, 40) == 0x00FF00u, "and drawn by it: %x", px(popup_of(g_pop), 30, 40));
        CHECK(!TrackPopupMenu(g_pop, 0, 0, 0, 0, g_holder, NULL), "one at a time");
        to_row(g_pop, 2);
        uh_lock();
        user_button(0x111u, 1);
        user_button(0x111u, 0);
        uh_unlock();
    } else {
        CHECK(0, "the other button may choose as well");
        (void)EndMenu();
    }
}

static void menu_anywhere(void) {
    g_pop = CreatePopupMenu();
    (void)AppendMenuW(g_pop, 0, 41, u"One");
    (void)AppendMenuA(g_pop, 0x100, 42, (const char *)(uintptr_t)0x00FF00u);
    (void)AppendMenuW(g_pop, 0, 43, u"Three");
    g_heardm[g_hm = 0] = 0;
    g_command = -1;
    play(over_third);
    CHECK(TrackPopupMenu(g_pop, 0x102, 200, 180, 0, g_holder, NULL) == 43, "its number comes back");
    played();
    CHECK(heard_menu("eIPUX") && g_command == -1, "and nobody else hears of it");
    g_context = 0;
    to_screen(100, 300);
    uh_lock();
    user_button(0x111u, 1);
    user_button(0x111u, 0);
    uh_unlock();
    pump(0);
    CHECK(g_context == (300 << 16 | 100), "the right button asks for one: %x", g_context);
    (void)DestroyMenu(g_pop);
}

static void menu_keytab(void) {
    static const uint16_t res[] = {1, 0x71, 11, 0, 0x80 | 1 | 8, 'X', 22, 0};
    const keyrow_t two[2] = {{1 | 4, 'K', 70}, {0, 'q', 71}};
    keyrow_t back[3];
    umsg_t m = {.wnd = 0, .msg = WM_KEYDOWN, .wp = 0x71};
    uint64_t h, t = CreateAcceleratorTableW(two, 2);

    g_resource = res;
    h = LoadAcceleratorsW(0, (const wch *)3);
    g_command = -1;
    CHECK(h && CopyAcceleratorTableW(h, back, 3) == 2 && back[1].how == 9 && back[1].key == 'X' && back[1].id == 22, "out of a resource");
    CHECK(TranslateAcceleratorW(g_holder, h, &m) == 1 && g_command == 11 && g_source == 1, "a key for a row: %d", g_command);
    g_command = -1;
    m.wp = 'X';
    CHECK(!TranslateAcceleratorW(g_holder, h, &m), "not without Ctrl");
    down(29, 1);
    pump(0);
    CHECK(TranslateAcceleratorW(g_holder, h, &m) == 1 && g_command == -1, "a row that is off is not sent, and the key is taken");
    m.wp = 0x71;
    CHECK(!TranslateAcceleratorW(g_holder, h, &m), "nor with it, if it is not said");
    down(29, 0);
    pump(0);
    m = (umsg_t){.msg = WM_CHAR, .wp = 'q'};
    CHECK(TranslateAcceleratorW(g_holder, t, &m) == 1 && g_command == 71, "a letter, and no menu has it");
    CHECK(DestroyAcceleratorTable(t) && !DestroyAcceleratorTable(t) && !TranslateAcceleratorW(g_holder, t, &m), "gone");
    (void)DestroyAcceleratorTable(h);
}

/* A dialog with a menu, of a class there is, and of one there is not. */
static void menu_dialog(void) {
    static const uint16_t there[] = {0, 0x80C8, 0, 0, 0, 0, 0, 100, 50, 0xFFFF, 7, 0, 'D', 0};
    static const uint16_t none[] = {0, 0x80C8, 0, 0, 0, 0, 0, 100, 50, 0xFFFF, 7, 'N', 'o', 0, 'D', 0};
    int64_t before;
    uint64_t d;

    g_resource = g_plain;
    d = CreateDialogIndirectParamW(0, there, 0, dialog, 0);
    CHECK(d && GetMenuItemCount(GetMenu(d)) == 2, "its template's menu is its");
    (void)DestroyWindow(d);
    before = g_blocks;
    CHECK(!CreateDialogIndirectParamW(0, none, 0, dialog, 0) && g_blocks == before, "one that is not made keeps no menu: %d", (int)(g_blocks - before));
}

static void menus(void) {
    uint64_t h, sys;
    urect_t c, r;

    menu_rows();
    menu_mouse();
    menu_keys();
    menu_anywhere();
    menu_keytab();
    menu_dialog();
    (void)GetClientRect(g_holder, &c);
    CHECK(SetMenu(g_holder, 0) && IsMenu(g_bar) && GetClientRect(g_holder, &r) && r.bottom == c.bottom + 20, "without it there is more room: %d", r.bottom);
    h = CreateMenu();
    for (int i = 0; i < 40; i++) {
        (void)AppendMenuW(h, 0, 100u + (uint32_t)i, u"Word");
    }
    CHECK(SetMenu(g_holder, h) && GetClientRect(g_holder, &r) && r.bottom == c.bottom + 20 - 20 * 4, "more words than fit go on below: %d", r.bottom);
    CHECK(!SetMenu(g_holder, 0x1234) && GetMenu(g_holder) == h, "no such menu");
    sys = GetSystemMenu(g_holder, 0);
    CHECK(sys && GetMenuState(sys, 0xF060u, 0) == 0u && GetSystemMenu(g_holder, 0) == sys, "the title's");
    (void)DestroyWindow(g_holder);
    CHECK(!IsMenu(h) && !IsMenu(sys) && IsMenu(g_bar), "its own go with a window");
    (void)DestroyMenu(g_bar);
}

static void writing(void) {
    one_line();
    many_lines();
    edit_looks();
    edit_in_dialog();
    (void)DestroyWindow(g_paper);
}

/* A control nobody knows, and no memory at any one place: no dialog, and nothing left. */
static void refused(void) {
    int64_t before;
    uint64_t d;

    begin(0, 0x80C80000u, 1, 100, 50, u"Odd");
    item(0x99u, u"", 1, 0, 2, 2, 50, 14);
    CHECK(!CreateDialogIndirectParamW(0, g_t, 0, dialog, 0) && !g_surfaces, "a class that is not there");
    before = g_blocks;
    for (int i = 0, more = 1; more && i < 400; i++) {
        begin(0, 0x80C80040u | WS_VISIBLE, 5, 100, 50, u"Odd");
        item(PUSH, u"One", 1, TAB_STOP, 2, 2, 50, 14);
        item(LABEL, u"Two", 2, 0, 2, 20, 50, 14);
        item(0x81u, u"Three\r\nfour", 3, WS_BORDER | 4u, 2, 30, 50, 14);
        item(0x83u, u"", 4, WS_BORDER | WS_VSCROLL, 60, 2, 30, 40);
        item(0x85u, u"", 5, 2u, 60, 42, 30, 40);
        g_alloc_left = i;
        d = CreateDialogIndirectParamW(0, g_t, 0, dialog, 0);
        more = g_alloc_left <= 0;
        g_alloc_left = -1;
        CHECK(more || (d && GetDlgItem(d, 5)), "all five in the end");
        (void)DestroyWindow(d);
        pump(0);
    }
    CHECK(g_blocks - before < 8 && !g_surfaces, "nothing is left: %lld", (long long)(g_blocks - before));
}

/* ---- the clipboard, within a program -------------------------------------------------------------- */

int32_t CountClipboardFormats(void), GetPriorityClipboardFormat(const uint32_t *list, int32_t n);
int32_t GetClipboardFormatNameW(uint32_t fmt, wch *to, int32_t cap), GetClipboardFormatNameA(uint32_t fmt, char *to, int32_t cap);
uint32_t EnumClipboardFormats(uint32_t after), GetClipboardSequenceNumber(void), RegisterClipboardFormatW(const wch *name);
uint64_t GetClipboardOwner(void), GetOpenClipboardWindow(void), SetClipboardViewer(uint64_t wnd), GetClipboardViewer(void);
ubool_t GetUpdatedClipboardFormats(uint32_t *list, uint32_t cap, uint32_t *n), ChangeClipboardChain(uint64_t gone, uint64_t next);

static int g_asked_one, g_asked_all, g_emptied, g_drawn_clip, g_chain;

static uint64_t block(const void *s, size_t n) {
    const uint64_t h = uh_global(n);

    memcpy((void *)(uintptr_t)h, s, n);
    return h;
}

static int64_t clipper(uint64_t wnd, uint32_t msg, uint64_t wp, int64_t lp) {
    g_asked_one += msg == 0x305u;
    g_asked_all += msg == 0x306u;
    g_emptied += msg == 0x307u;
    g_drawn_clip += msg == 0x308u;
    g_chain += msg == 0x30Du;
    if (msg == 0x305u) {
        (void)SetClipboardData((uint32_t)wp, block(u"made", 10));
    } else if (msg == 0x306u) {      /* as Windows' own example has it */
        CHECK(OpenClipboard(wnd) && GetClipboardOwner() == wnd, "it can still open it");
        (void)SetClipboardData(CF_UNICODETEXT, block(u"all", 8));
        (void)CloseClipboard();
    }
    return DefWindowProcW(wnd, msg, wp, lp);
}

static void *other_clip(void *arg) {
    const int *leaves = arg;

    if (!*leaves) {
        CHECK(!OpenClipboard(0) && g_err == 5u && !CloseClipboard() && g_err == 1418u, "one has it open at a time");
    } else {
        CHECK(OpenClipboard(0), "nobody has it");
        user_thread_gone();
    }
    return NULL;
}

static void in_thread(int leaves) {
    pthread_t t;

    CHECK(pthread_create(&t, NULL, other_clip, &leaves) == 0 && pthread_join(t, NULL) == 0, "a thread");
}

static void clip_rules(uint64_t a, uint64_t b) {
    const uint32_t pick[] = {2, 1, 13}, never[] = {2, 3};
    uint32_t list[8], n = 0;
    wch name[20];
    char narrow[4];

    g_err = 0;
    CHECK(!CloseClipboard() && g_err == 1418u && !EmptyClipboard() && !GetClipboardData(13) && !EnumClipboardFormats(0), "not open");
    CHECK(!SetClipboardData(13, 64) && g_err == 1418u && !OpenClipboard(99999) && g_err == 1400u, "nor put into, nor for no window");
    CHECK(OpenClipboard(a) && OpenClipboard(a) && !OpenClipboard(b) && g_err == 5u && GetOpenClipboardWindow() == a, "for one window");
    in_thread(0);
    CHECK(EmptyClipboard() && GetClipboardOwner() == a && CloseClipboard() && g_clip_said == 0, "empty, it has an owner");
    CHECK(!CountClipboardFormats() && !GetPriorityClipboardFormat(pick, 3), "and nothing in it");
    in_thread(1);
    CHECK(OpenClipboard(b) && EmptyClipboard(), "a thread that ends leaves it to others");
    (void)SetClipboardData(13, block(u"\u00e9\u20ac\u2592", 8));
    (void)SetClipboardData(13, block(u"\u00e9\u20ac\u2592", 8));
    CHECK(!SetClipboardData(0, 64) && g_err == 87u, "no format");
    CHECK(EnumClipboardFormats(0) == 13u && !EnumClipboardFormats(13) && !g_err, "one, and the end is no failure");
    CHECK(CloseClipboard() && g_clip_said == 2 && CountClipboardFormats() == 4, "text is there in four ways");
    CHECK(GetPriorityClipboardFormat(pick, 3) == 1 && GetPriorityClipboardFormat(never, 2) == -1, "the first of those it knows");
    CHECK(!GetUpdatedClipboardFormats(list, 2, &n) && n == 4u && g_err == 122u && GetUpdatedClipboardFormats(list, 8, &n) && list[0] == 13u, "listed");
    CHECK(OpenClipboard(0) && !memcmp((void *)(uintptr_t)GetClipboardData(1), "\xe9\x80?", 4), "in Windows-1252");
    CHECK(!memcmp((void *)(uintptr_t)GetClipboardData(7), "\x82?\xb1", 4), "in code page 437");
    CHECK(*(uint32_t *)(uintptr_t)GetClipboardData(16) == 0x409u && !GetClipboardData(2), "and its language");
    (void)EmptyClipboard();
    (void)SetClipboardData(7, block("a\x82\x01", 2));   /* without its zero */
    (void)CloseClipboard();
    CHECK(OpenClipboard(0) && same((const wch *)(uintptr_t)GetClipboardData(13), u"a\u00e9"), "back from it, as far as the memory goes");
    CHECK(EmptyClipboard() && CloseClipboard() && !g_globals, "emptied, all of it is given back: %lld", (long long)g_globals);
    n = RegisterClipboardFormatW(u"Rich Text");
    CHECK(GetClipboardFormatNameW(n, name, 20) == 9 && same(name, u"Rich Text") && GetClipboardFormatNameA(n, narrow, 4) == 3 && !strcmp(narrow, "Ric"), "what it is called");
    CHECK(!GetClipboardFormatNameW(13, name, 20), "Windows' own have no name");
    (void)OpenClipboard(a);
    (void)SetClipboardData(n, block("x", 1));
    CHECK(CloseClipboard() && g_clip_said == 1 && CountClipboardFormats() == 1, "what is no text is no text");
}

static void clip_put_off(uint64_t a, uint64_t b) {
    uint32_t seq;

    (void)OpenClipboard(a);
    (void)EmptyClipboard();
    (void)SetClipboardData(13, 0);
    (void)CloseClipboard();
    seq = GetClipboardSequenceNumber();
    g_asked_one = 0;
    (void)OpenClipboard(0);
    CHECK(!strcmp((const char *)(uintptr_t)GetClipboardData(1), "made") && g_asked_one == 1, "made when it is asked for, in another form");
    CHECK(same((const wch *)(uintptr_t)GetClipboardData(13), u"made") && g_asked_one == 1, "once");
    (void)CloseClipboard();
    CHECK(GetClipboardSequenceNumber() == seq && GetClipboardOwner() == a, "which is no change");
    g_drawn_clip = g_chain = 0;
    CHECK(!SetClipboardViewer(b) && GetClipboardViewer() == b && g_drawn_clip == 1, "who looks is told at once");
    CHECK(!ChangeClipboardChain(a, 0) && g_chain == 1, "and passes on who goes");
    g_emptied = 0;
    (void)OpenClipboard(a);
    (void)EmptyClipboard();
    (void)SetClipboardData(13, 0);
    (void)SetClipboardData(0x201, 0);
    (void)CloseClipboard();
    pump(0);
    CHECK(g_emptied == 1 && g_drawn_clip == 2, "the owner is told that its own goes, the viewer of what is there now");
    CHECK(ChangeClipboardChain(b, 0) && !GetClipboardViewer(), "no more");
    (void)OpenClipboard(b);
    (void)DestroyWindow(b);
    CHECK(!GetOpenClipboardWindow() && OpenClipboard(a) && CloseClipboard(), "a window that goes does not keep it open");
    g_asked_all = 0;
    (void)DestroyWindow(a);
    CHECK(g_asked_all == 1 && !GetClipboardOwner() && !IsClipboardFormatAvailable(0x201), "one that goes makes what it put off, and what it does not is gone");
    (void)OpenClipboard(0);
    CHECK(same((const wch *)(uintptr_t)GetClipboardData(13), u"all"), "the rest stays");
    (void)EmptyClipboard();
    (void)CloseClipboard();
    CHECK(!g_globals, "and is given back: %lld", (long long)g_globals);
}

static uint32_t g_letter;
static void letter(uint64_t wnd, uint32_t msg, uint64_t id, uint32_t time) {
    (void)wnd, (void)msg, (void)time;
    (void)KillTimer(0, id);
    key(g_letter);
    key(1);                          /* what cannot be chosen leaves it open */
}

static void choose(uint32_t code) {
    g_letter = code;
    (void)SetTimer(0, 0, 10, letter);
    (void)SendMessageW(g_edit, WM_CONTEXTMENU, g_edit, -1);
    pump(0);
}

static void edit_menus(void) {
    if (!IsWindow(g_paper)) {
        g_paper = CreateWindowExW(0, u"Writer", u"Paper", 0x10CF0000u, 0, 0, 600, 400, 0, 0, 0, 0);
    }
    in_front(g_paper);
    pump(0);
    new_edit(0x80, 0, 200, 20, u"one");
    choose(25);
    CHECK(reads(u"one"), "nothing to paste");
    choose(30);
    CHECK(SEL() == 0x30000u, "all of it is chosen from the menu: %x", SEL());
    choose(46);
    CHECK(reads(u"one") && IsClipboardFormatAvailable(13), "copied");
    choose(20);
    CHECK(reads(u""), "cut");
    choose(25);
    choose(25);
    CHECK(reads(u"oneone"), "pasted");
    choose(22);
    CHECK(reads(u"one"), "undone");
    new_edit(0x880, 0, 200, 20, u"read");
    EM(0xB1, 0, 2);
    choose(20);
    choose(32);
    choose(25);
    CHECK(reads(u"read"), "one that is only read stays as it is");
    (void)DestroyWindow(g_edit);
    (void)OpenClipboard(0);
    CHECK(same((const wch *)(uintptr_t)GetClipboardData(13), u"one"), "what was copied stays when the control goes");
    (void)EmptyClipboard();
    (void)CloseClipboard();
    (void)DestroyWindow(g_paper);
}

static void clipboard(void) {
    const uclassex_t c = {.size = sizeof(c), .proc = clipper, .cls_name = u"Clipper"};
    uint64_t a, b;

    (void)OpenClipboard(0);
    (void)EmptyClipboard();
    (void)CloseClipboard();
    CHECK(RegisterClassExW(&c), "a class");
    a = CreateWindowExW(0, u"Clipper", u"a", 0x80000000u, 0, 0, 40, 40, 0, 0, 0, 0);
    b = CreateWindowExW(0, u"Clipper", u"b", 0x80000000u, 0, 0, 40, 40, 0, 0, 0, 0);
    clip_rules(a, b);
    clip_put_off(a, b);
    edit_menus();
}

/* ---- icons and cursors (icon.c) --------------------------------------------------------------- */

typedef struct { int32_t icon; uint32_t hx, hy; uint64_t mask, colour; } iconinfo_t;
uint64_t LoadCursorW(uint64_t inst, const wch *name), LoadIconW(uint64_t inst, const wch *name), LoadBitmapW(uint64_t inst, const wch *name);
uint64_t LoadImageA(uint64_t inst, const char *name, uint32_t type, int32_t w, int32_t h, uint32_t flags);
uint64_t CreateIconFromResourceEx(const uint8_t *b, uint32_t n, ubool_t icon, uint32_t version, int32_t w, int32_t h, uint32_t flags);
int32_t LookupIconIdFromDirectoryEx(const uint8_t *dir, ubool_t icon, int32_t w, int32_t h, uint32_t flags);
uint64_t CreateIconIndirect(const iconinfo_t *i), CopyImage(uint64_t h, uint32_t type, int32_t w, int32_t hh, uint32_t flags), GetCursor(void);
uint64_t CreateCursor(uint64_t inst, int32_t hx, int32_t hy, int32_t w, int32_t h, const uint8_t *a, const uint8_t *x);
uint64_t CreateIcon(uint64_t inst, int32_t w, int32_t h, uint8_t planes, uint8_t bpp, const uint8_t *a, const uint8_t *x);
ubool_t DestroyIcon(uint64_t h), DestroyCursor(uint64_t h), GetIconInfo(uint64_t h, iconinfo_t *i);
int32_t ShowCursor(ubool_t on);
extern uint64_t CreateBitmap(int32_t w, int32_t h, uint32_t planes, uint32_t bpp, const void *bits);
extern uint32_t GetPixel(uint64_t dc, int32_t x, int32_t y);

/* Sixteen by sixteen, its left half red with a blue top, nothing on the right; and a bitmap of
 * four by three, black but for its first and last pixels. Both were written by Windows
 * (System.Drawing), not by anything here. It leaves 128 zeros between the icon's colours and
 * its mask, so that Windows itself draws the right half black: what it is drawn as is compared
 * with that, and the rest is done with one that has them taken out. */
static const char k_ico[] =
    "0000010001001010100000000000A8010000160000002800000010000000200000000100040000000000C000000000000000000000000000000000"
    "0000000000000000008000008000000080800080000000800080008080000080808000C0C0C0000000FF0000FF000000FFFF00FF000000FF00FF00"
    "FFFF0000FFFFFF00999999990000000099999999000000009999999900000000999999990000000099999999000000009999999900000000999999"
    "990000000099999999000000009999999900000000999999990000000099999999000000009999999900000000CCCCCCCC00000000CCCCCCCC0000"
    "0000CCCCCCCC00000000CCCCCCCC000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000"
    "0000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000"
    "0000000000000000000000000000000000000000000000000000000000FF000000FF000000FF000000FF000000FF000000FF000000FF000000FF00"
    "0000FF000000FF000000FF000000FF000000FF000000FF000000FF000000FF0000";
static const char k_bmp[] =
    "424D5A0000000000000036000000280000000400000003000000010018000000000000000000C40E0000C40E000000000000000000000000000000"
    "0000000000FF000000000000000000000000000000FF000000000000000000";
static uint8_t g_raw[512], g_ico[512], g_bmp[128], g_group[20];
static const struct { uint32_t type, id; const uint8_t *b; uint32_t from, n; } g_parts[] = {
    {14, 7, g_group, 0, 20}, {3, 41, g_ico, 22, 296}, {2, 9, g_bmp, 14, 76}};

static uint32_t hex(const char *s, uint8_t *to) {
    uint32_t n = 0, v = 0;

    for (; s[2u * n] && sscanf(s + 2u * n, "%2x", &v) == 1; n++) {
        to[n] = (uint8_t)v;
    }
    return n;
}

const void *uh_resource_of(uint64_t inst, uint32_t type, const void *name, int wide, uint32_t *size) {
    (void)inst, (void)wide;
    for (uint32_t i = 0; i < 3u; i++) {
        if (g_parts[i].type == type && (uintptr_t)name == g_parts[i].id) {
            *size = g_parts[i].n;
            return g_parts[i].b + g_parts[i].from;
        }
    }
    *size = 0;
    return NULL;
}

void *uh_file(const void *name, int wide, uint32_t *size) {
    const int ico = !wide && !strcmp(name, "a.ico");
    uint8_t *b = uh_alloc(446u);

    *size = ico ? 318u : 90u;
    memcpy(b, ico ? g_ico : g_bmp, *size);
    return b;
}

static struct { uint32_t shape, first; int32_t w, h, hx, hy; int times, none, no_shapes; } g_cursor_as;
int us_cursor(uint32_t shape, const uint32_t *px_, int32_t w, int32_t h, int32_t hx, int32_t hy) {
    CHECK(g_held, "the compositor is told under the lock");
    if (shape && g_cursor_as.no_shapes) {
        return 0;
    }
    g_cursor_as.shape = shape;
    g_cursor_as.first = px_ ? px_[0] : 0u;
    g_cursor_as.none = !shape && !px_;
    g_cursor_as.w = w;
    g_cursor_as.h = h;
    g_cursor_as.hx = hx;
    g_cursor_as.hy = hy;
    g_cursor_as.times++;
    return 1;
}

#define ID_(n) ((const wch *)(uintptr_t)(n))
static int64_t g_set_answer;
static uint32_t g_set_asked, g_set_last;
static int64_t pad_proc(uint64_t wnd, uint32_t msg, uint64_t wp, int64_t lp) {
    if (msg == WM_SETCURSOR) {
        g_set_asked++;
        g_set_last = (uint32_t)lp;
        if (g_set_answer) {
            return g_set_answer;
        }
    }
    return DefWindowProcW(wnd, msg, wp, lp);
}

static uint64_t pad(void) {          /* white, and a cross for a pointer */
    static int made;
    const uclassex_t c = {.size = sizeof(c), .proc = pad_proc, .brush = 6, .cursor = OWN_CURSOR + 32515u, .cls_name = u"Pad"};
    uint64_t w;

    if (!made++) {
        CHECK(RegisterClassExW(&c), "a class");
    }
    w = CreateWindowExW(0, u"Pad", u"", 0x80000000u | WS_VISIBLE, 0, 0, 200, 120, 0, 0, 0, 0);
    (void)UpdateWindow(w);
    return w;
}

static void loaded_icons(void) {
    const uint64_t w = pad(), dc = GetDC(w), i = LoadIconW(5, ID_(7)), f = LoadImageA(0, "a.ico", 1, 0, 0, 0x10);
    uint64_t c;
    iconinfo_t about = {0};

    CHECK(i && i == LoadIconW(5, ID_(7)) && DestroyIcon(i) && i == LoadIconW(5, ID_(7)), "an icon out of the program, the same one each time");
    CHECK(DrawIconEx(dc, 0, 0, i, 0, 0, 0, 0, 3), "drawn");
    CHECK(px(w, 0, 0) == 0x0000FFu && px(w, 15, 7) == 0x0000FFu && px(w, 15, 8) == 0xFF0000u && px(w, 0, 31) == 0xFF0000u, "thirty-two wide, the top blue: %06x %06x", px(w, 0, 0), px(w, 0, 31));
    CHECK(px(w, 16, 0) == 0xFFFFFFu && px(w, 31, 31) == 0xFFFFFFu, "and what it does not cover is as it was");
    CHECK(f && f != i && DrawIconEx(dc, 50, 0, f, 0, 0, 0, 0, 3) && px(w, 50, 0) == 0x0000FFu && px(w, 57, 15) == 0xFF0000u && px(w, 58, 0) == 0xFFFFFFu && px(w, 50, 16) == 0xFFFFFFu, "out of a file, as big as it is");
    CHECK(DrawIconEx(dc, 100, 0, f, 8, 4, 0, GetSysColorBrush(13), 3) && px(w, 100, 0) == 0x0000FFu && px(w, 103, 3) == 0xFF0000u && px(w, 104, 0) == 0x0078D7u && px(w, 108, 0) == 0xFFFFFFu, "another size, on a brush");
    CHECK(DrawIconEx(dc, 120, 0, f, 0, 0, 0, 0, 1) && px(w, 120, 0) == 0u && px(w, 130, 0) == 0xFFFFFFu, "its mask alone");
    CHECK(GetIconInfo(f, &about) && about.icon && about.hx == 8u && about.mask && about.colour, "what it is made of");
    c = CreateIconIndirect(&about);
    CHECK(c && DrawIconEx(dc, 50, 40, c, 0, 0, 0, 0, 3) && px(w, 50, 40) == 0x0000FFu && px(w, 57, 55) == 0xFF0000u && px(w, 58, 40) == 0xFFFFFFu, "and made of it again");
    (void)DeleteObject(about.mask);
    (void)DeleteObject(about.colour);
    CHECK(CopyImage(c, 1, 0, 0, 4) == c, "a copy no different is the same one");
    CHECK(DestroyIcon(c) && !DestroyIcon(c) && g_err == 1414u && !DrawIconEx(dc, 0, 0, c, 0, 0, 0, 0, 3), "gone is gone");
    c = CopyImage(f, 1, 32, 32, 8);
    CHECK(c && !DestroyIcon(f) && DestroyIcon(c), "a copy can take its place");
    CHECK(!LoadIconW(5, ID_(8)) && g_err == 1814u && !LoadIconW(0, ID_(40000)), "none of that name");
    CHECK(LookupIconIdFromDirectoryEx(g_group, 1, 16, 16, 0) == 41, "its number in the directory");
    (void)ReleaseDC(w, dc);
    (void)DestroyWindow(w);
}

/* Half covered, by each of the ways there are to say so. */
static void mixed_icons(void) {
    const uint64_t w = pad(), dc = GetDC(w);
    static const uint8_t and_[8] = {0x3F, 0, 0xFF, 0}, xor_[8] = {0x40, 0, 0, 0};
    uint32_t half[4] = {0x80FF0000u, 0xFF00FF00u, 0, 0x01FFFFFFu};
    const uint8_t none[4] = {0};
    iconinfo_t i = {1, 0, 0, CreateBitmap(2, 2, 1, 1, none), CreateBitmap(2, 2, 1, 32, half)};
    uint64_t h = CreateIconIndirect(&i);

    CHECK(h && DrawIconEx(dc, 10, 10, h, 0, 0, 0, 0, 3) && px(w, 10, 10) == 0xFF7F7Fu && px(w, 11, 10) == 0x00FF00u && px(w, 10, 11) == 0xFFFFFFu, "half of red on white: %06x", px(w, 10, 10));
    (void)DestroyIcon(h);
    (void)DeleteObject(i.mask);
    (void)DeleteObject(i.colour);
    h = CreateIcon(0, 10, 2, 1, 1, and_, xor_);
    CHECK(h && DrawIconEx(dc, 20, 10, h, 0, 0, 0, 0, 3) && px(w, 20, 10) == 0u && px(w, 21, 10) == 0xFFFFFFu && px(w, 22, 10) == 0xFFFFFFu && px(w, 20, 11) == 0xFFFFFFu && px(w, 28, 10) == 0u, "two bits a pixel: black, white, nothing");
    (void)DestroyIcon(h);
    (void)ReleaseDC(w, dc);
    (void)DestroyWindow(w);
}

static void loaded_bitmaps(void) {
    struct { int32_t type, w, h, stride; uint16_t planes, bpp; uint64_t bits; } b = {0};
    const uint64_t dc = CreateCompatibleDC(0), a = LoadBitmapW(5, ID_(9)), f = LoadImageA(0, "a.bmp", 0, 8, 6, 0x2010);
    uint64_t was, c;

    CHECK(a && GetObjectW(a, (int32_t)sizeof(b), &b) && b.w == 4 && b.h == 3, "a bitmap out of the program");
    was = SelectObject(dc, a);
    CHECK(GetPixel(dc, 0, 0) == 0x0000FFu && GetPixel(dc, 3, 2) == 0x00FF00u && GetPixel(dc, 1, 0) == 0u, "the right way up");
    (void)SelectObject(dc, was);
    CHECK(f && GetObjectW(f, (int32_t)sizeof(b), &b) && b.w == 8 && b.h == 6 && b.bits, "twice as big, out of a file, its bits at hand");
    was = SelectObject(dc, f);
    CHECK(GetPixel(dc, 1, 1) == 0x0000FFu && GetPixel(dc, 7, 5) == 0x00FF00u && GetPixel(dc, 2, 0) == 0u, "every pixel four");
    (void)SelectObject(dc, was);
    c = CopyImage(a, 0, 2, 0, 0);
    CHECK(c && c != a && GetObjectW(c, (int32_t)sizeof(b), &b) && b.w == 2 && b.h == 3, "a copy, half as wide");
    CHECK(CopyImage(a, 0, 0, 0, 4) == a && !LoadBitmapW(5, ID_(10)) && g_err == 1814u, "or the same one; none");
    (void)DeleteObject(a);
    (void)DeleteObject(c);
    (void)DeleteObject(f);
    (void)DeleteDC(dc);
}

/* Whatever the bytes say, only they are read: each try is as long as it is, for the
 * sanitizer to see what goes past the end. */
static void broken_icons(void) {
    uint32_t seed = 20270102u, made = 0;

    for (uint32_t n = 0; n < 296u; n++) {
        uint8_t *b = malloc(n + 1u);

        memcpy(b + 1, g_ico + 22, n);
        made += CreateIconFromResourceEx(b + 1, n, 1, 0x30000u, 0, 0, 0) != 0u;
        free(b);
    }
    CHECK(made == 64u, "cut short it is none, but for its mask: %u", made);
    for (uint32_t k = 0; k < 4000u; k++) {
        uint8_t *b = malloc(296u);
        uint64_t h;

        memcpy(b, g_ico + 22, 296u);
        for (uint32_t i = 0; i < 3u; i++) {
            seed = seed * 1103515245u + 12345u;
            b[(seed >> 16) % (i ? 40u : 296u)] = (uint8_t)(seed >> 8);
        }
        h = CreateIconFromResourceEx(b, 296u, k & 1u, 0x30000u, 16, 16, 0);
        if (h) {
            (void)DestroyIcon(h);
        }
        free(b);
    }
}

/* A picture of one line whose table is not what it says, as long as its bytes. */
static uint64_t with_table(uint32_t bits, uint32_t colours, uint32_t table, uint32_t pixels) {
    const uint32_t n = 40u + 4u * table + 4u;
    uint32_t *b = calloc(1, n);
    uint64_t h;

    b[0] = 40;
    b[1] = 4;
    b[2] = 2;
    b[3] = 1u | bits << 16;
    b[8] = colours;
    b[10u + table] = pixels;
    h = CreateIconFromResourceEx((const uint8_t *)b, n, 1, 0x30000u, 0, 0, 0);
    free(b);
    return h;
}

static void tables(void) {
    const uint64_t w = pad(), dc = GetDC(w), h = with_table(4, 1, 1, 0x44444444u);   /* just past the end */

    CHECK(!with_table(8, 0x40000000u, 0, 0xFFFFFFFFu), "a table too long for its bits, and for a number");
    CHECK(h && DrawIconEx(dc, 0, 0, h, 0, 0, 0, 0, 3) && px(w, 0, 0) == 0u, "a colour the table has not is black");
    (void)DestroyIcon(h);
    (void)ReleaseDC(w, dc);
    (void)DestroyWindow(w);
}

static void shown_cursors(void) {
    static const uint8_t and_[4] = {0}, xor_[4] = {0x80, 0, 0, 0};
    uint64_t was = SetCursor(OWN_CURSOR + 32514u), mine = CreateCursor(0, 1, 1, 2, 2, and_, xor_);
    int t;

    CHECK(was && g_cursor_as.shape == 6u && GetCursor() == OWN_CURSOR + 32514u, "the clock");
    CHECK(LoadCursorW(0, ID_(32514)) == OWN_CURSOR + 32514u && LoadIconW(0, ID_(32514)) == OWN_ICON + 32514u, "what is a cursor and what is an icon have the same numbers");
    t = g_cursor_as.times;
    (void)SetCursor(OWN_CURSOR + 32514u);
    CHECK(g_cursor_as.times == t, "said once");
    CHECK(mine && SetCursor(mine) == OWN_CURSOR + 32514u && !g_cursor_as.shape && g_cursor_as.w == 2 && g_cursor_as.hx == 1 && g_cursor_as.first == 0xFFFFFFFFu, "one of ours, and where it points: %08x", g_cursor_as.first);
    CHECK(ShowCursor(0) == -1 && g_cursor_as.none && ShowCursor(0) == -2 && ShowCursor(1) == -1 && g_cursor_as.none && ShowCursor(1) == 0 && g_cursor_as.w == 2, "hidden as often as shown");
    CHECK(DestroyCursor(mine) && !SetCursor(mine) && g_err == 1402u, "one that is gone");
    CHECK(SetCursor(0) == mine && g_cursor_as.none, "and none at all");
    g_cursor_as.no_shapes = 1;
    (void)SetCursor(OWN_CURSOR + 32512u);
    CHECK(!g_cursor_as.none && g_cursor_as.w == 32 && g_cursor_as.first == 0xFF000000u, "a compositor without shapes is given the arrow");
    g_cursor_as.no_shapes = 0;
}

static void asked_cursors(void) {
    const uint64_t w = pad(), e = CreateWindowExW(0, u"Edit", u"", WS_CHILD | WS_VISIBLE, 10, 10, 60, 20, w, 3, 0, 0);
    umsg_t m;

    g_set_answer = 0;
    point(w, 60);
    g_set_asked = 0;
    pump(0);
    CHECK(GetCursor() == OWN_CURSOR + 32515u && g_set_asked == 1u && g_set_last == (WM_MOUSEMOVE << 16 | 1u), "its class' over a window: %llx", (unsigned long long)GetCursor());
    point(e, 0);
    pump(0);
    CHECK(GetCursor() == OWN_CURSOR + 32513u && g_cursor_as.shape == 9u && g_set_asked == 2u, "a field's over the field, when its parent was asked");
    g_set_answer = 1;
    (void)SetCursor(OWN_CURSOR + 32514u);
    point(e, 2);
    pump(0);
    CHECK(GetCursor() == OWN_CURSOR + 32514u && g_set_asked == 3u, "the parent can keep it");
    g_set_answer = 0;
    (void)SetCapture(w);
    point(e, 0);
    pump(0);
    CHECK(GetCursor() == OWN_CURSOR + 32514u && g_set_asked == 3u, "nobody is asked while one has the mouse");
    (void)ReleaseCapture();
    (void)PostMessageW(w, WM_MOUSEMOVE, 0, 0);
    while (PeekMessageW(&m, 0, 0, 0, PM_REMOVE)) {
    }
    CHECK(g_set_asked == 3u, "nor for a message of the program's own");
    (void)DefWindowProcW(w, WM_SETCURSOR, w, 17);
    CHECK(GetCursor() == OWN_CURSOR + 32642u && DefWindowProcW(w, WM_SETCURSOR, w, 5) && GetCursor() == OWN_CURSOR + 32512u, "a corner's, and the menu's");
    (void)DestroyWindow(w);
}

static void icon_controls(void) {
    const uint64_t w = pad(), i = LoadIconW(5, ID_(7)), small = CopyImage(i, 1, 16, 16, 0);
    const uint64_t a = CreateWindowExW(0, u"Static", ID_(7), WS_CHILD | WS_VISIBLE | 3u, 10, 10, 5, 5, w, 1, 5, 0);
    const uint64_t b = CreateWindowExW(0, u"Static", ID_(9), WS_CHILD | WS_VISIBLE | 14u, 50, 10, 5, 5, w, 2, 5, 0);
    const uint64_t c = CreateWindowExW(0, u"Button", u"x", WS_CHILD | WS_VISIBLE | 0x40u, 80, 10, 40, 30, w, 3, 5, 0);
    urect_t r;

    (void)SendMessageW(c, BM_SETIMAGE, 1, (int64_t)small);
    pump(0);
    CHECK(GetClientRect(a, &r) && r.right == 32 && r.bottom == 32 && px(a, 0, 0) == 0x0000FFu && px(a, 0, 31) == 0xFF0000u && px(a, 20, 0) == 0xF0F0F0u, "a label with an icon is as big as it: %d %06x", r.right, px(a, 20, 0));
    CHECK(GetClientRect(b, &r) && r.right == 4 && r.bottom == 3 && px(b, 0, 0) == 0xFF0000u, "and with a bitmap");
    CHECK(px(c, 12, 7) == 0x0000FFu && px(c, 12, 22) == 0xFF0000u && px(c, 25, 15) == 0xE1E1E1u, "a button with one in the middle: %06x", px(c, 12, 7));
    CHECK(SendMessageW(a, 0x170, small, 0) == (int64_t)i && GetClientRect(a, &r) && r.right == 16, "another, smaller");
    CHECK(!SendMessageW(w, WM_SETICON, 1, (int64_t)i) && SendMessageW(w, WM_SETICON, 1, 0) == (int64_t)i && !SendMessageW(w, WM_GETICON, 1, 0), "a window's own");
    (void)DestroyIcon(small);
    (void)DestroyWindow(w);
}

static void icons(void) {
    uint64_t w, dc, h;

    CHECK(hex(k_ico, g_raw) == 446u && hex(k_bmp, g_bmp) == 90u, "the files");
    memcpy(g_ico, g_raw, 254);
    memcpy(g_ico + 254, g_raw + 382, 64);
    g_ico[14] = 296 & 0xFF;
    w = pad();
    dc = GetDC(w);
    h = CreateIconFromResourceEx(g_raw + 22, 424, 1, 0x30000u, 0, 0, 0);
    CHECK(h && DrawIconEx(dc, 0, 0, h, 0, 0, 0, 0, 3) && px(w, 0, 0) == 0x0000FFu && px(w, 12, 0) == 0u && px(w, 12, 12) == 0u, "as Windows draws it: %06x", px(w, 12, 0));
    (void)DestroyIcon(h);
    (void)ReleaseDC(w, dc);
    (void)DestroyWindow(w);
    memcpy(g_group, g_ico, 18);      /* a resource's directory has a number where a file's has a place */
    g_group[18] = 41;
    loaded_icons();
    mixed_icons();
    loaded_bitmaps();
    broken_icons();
    tables();
    shown_cursors();
    asked_cursors();
    icon_controls();
}

/* ---- what the machine is, and properties (system.c) --------------------------------------------- */

ubool_t SystemParametersInfoW(uint32_t what, uint32_t arg, void *to, uint32_t how), SystemParametersInfoA(uint32_t what, uint32_t arg, void *to, uint32_t how);
uint64_t MonitorFromPoint(upoint_t p, uint32_t flags), MonitorFromWindow(uint64_t wnd, uint32_t flags);
ubool_t GetMonitorInfoW(uint64_t h, void *to), GetMonitorInfoA(uint64_t h, void *to);
typedef ubool_t (*monitorproc_t)(uint64_t monitor, uint64_t dc, urect_t *r, int64_t data);
ubool_t EnumDisplayMonitors(uint64_t dc, const urect_t *only, monitorproc_t proc, int64_t data);
ubool_t EnumDisplayDevicesW(const wch *of, uint32_t i, void *to, uint32_t flags), EnumDisplaySettingsW(const wch *of, uint32_t i, void *to);
ubool_t EnumDisplaySettingsA(const char *of, uint32_t i, void *to);
int32_t ChangeDisplaySettingsW(const void *to, uint32_t flags);
uint32_t GetDpiForWindow(uint64_t wnd);
ubool_t SetPropW(uint64_t wnd, const wch *name, uint64_t v), SetPropA(uint64_t wnd, const char *name, uint64_t v);
uint64_t GetPropW(uint64_t wnd, const wch *name), GetPropA(uint64_t wnd, const char *name), RemovePropW(uint64_t wnd, const wch *name);
typedef ubool_t (*propproc_t)(uint64_t wnd, const void *name, uint64_t v, uint64_t data);
int32_t EnumPropsExW(uint64_t wnd, propproc_t proc, uint64_t data), EnumPropsExA(uint64_t wnd, propproc_t proc, uint64_t data);
int32_t GetSystemMetrics(int32_t i) { return 100 + i; }

static uint32_t at32(const uint8_t *b, uint32_t at) {
    uint32_t v;

    memcpy(&v, b + at, 4);
    return v;
}

static void parameters(void) {
    uint8_t b[520], a[360];
    int32_t v = 0;
    urect_t r;

    CHECK(SystemParametersInfoW(0x68, 0, &v, 0) && v == 3, "three lines a notch");
    CHECK(SystemParametersInfoW(0x69, 5, 0, 3) && SystemParametersInfoW(0x68, 0, &v, 0) && v == 5, "set by the number");
    CHECK(SystemParametersInfoW(0x2007, 0, (void *)2, 0) && SystemParametersInfoW(0x2006, 0, &v, 0) && v == 2, "a newer one by the pointer");
    CHECK(SystemParametersInfoW(0x101B, 0, (void *)1, 0) && SystemParametersInfoW(0x101B, 0, 0, 0) && SystemParametersInfoW(0x101A, 0, &v, 0) && v == 0, "and nothing at all is off");
    CHECK(!SystemParametersInfoW(0x68, 0, 0, 0), "nowhere to put it");
    CHECK(!SystemParametersInfoW(0x777, 0, &v, 0) && g_err == 1439u, "one there is not");
    CHECK(SystemParametersInfoW(0x30, 0, &r, 0) && r.left == 0 && r.right == user_screen().x && r.bottom == user_screen().y, "all of the screen is for windows");
    memset(b, 0xEE, sizeof(b));
    b[0] = 504 & 0xFF;
    b[1] = 504 >> 8;
    b[2] = b[3] = 0;
    CHECK(SystemParametersInfoW(0x29, 504, b, 0) && at32(b, 8) == 102u && at32(b, 16) == 130u && at32(b, 116) == 152u && at32(b, 216) == 154u && at32(b, 500) == 192u && b[504] == 0xEE, "sizes between the fonts: %u %u %u", at32(b, 16), at32(b, 116), at32(b, 216));
    CHECK(at32(b, 24) && at32(b, 24) == at32(b, 124) && at32(b, 24) == at32(b, 224) && at32(b, 24) == at32(b, 316) && at32(b, 24) == at32(b, 408), "five fonts of a height");
    memset(a, 0xEE, sizeof(a));
    a[0] = 340 & 0xFF;
    a[1] = 340 >> 8;
    a[2] = a[3] = 0;
    CHECK(SystemParametersInfoA(0x29, 340, a, 0) && at32(a, 84) == 152u && at32(a, 24) == at32(a, 280) && a[340] == 0xEE, "the old size, in narrow letters");
    a[0] = 12;
    CHECK(!SystemParametersInfoA(0x29, 12, a, 0) && g_err == 87u, "another is not it");
}

static int32_t g_monitors;
static ubool_t monitor_is(uint64_t m, uint64_t dc, urect_t *r, int64_t data) {
    (void)dc;
    g_monitors++;
    CHECK(m == 0x10001u && data == 7 && r->right > 0, "the one there is");
    return 1;
}

static void monitors(void) {
    const uint64_t w = pad(), dc = GetDC(w);
    const urect_t far = {-50, -50, -10, -10};
    union { uint8_t b[840]; uint32_t w32[210]; } m;

    CHECK(MonitorFromPoint((upoint_t){5, 5}, 0) == 0x10001u && !MonitorFromPoint((upoint_t){-1, 5}, 0) && MonitorFromPoint((upoint_t){-1, 5}, 2) == 0x10001u, "by a place");
    CHECK(MonitorFromWindow(w, 0) == 0x10001u && !MonitorFromWindow(0x777u, 0) && MonitorFromWindow(0, 1) == 0x10001u, "by a window");
    memset(&m, 0xEE, sizeof(m));
    m.w32[0] = 104;
    CHECK(GetMonitorInfoW(0x10001u, &m) && m.w32[3] == (uint32_t)user_screen().x && m.w32[8] == (uint32_t)user_screen().y && m.w32[9] == 1u && same((const wch *)(const void *)(m.b + 40), u"\\\\.\\DISPLAY1") && m.b[104] == 0xEE, "what it is");
    m.w32[0] = 40;
    m.b[40] = 0xEE;
    CHECK(GetMonitorInfoA(0x10001u, &m) && m.b[40] == 0xEE && !GetMonitorInfoA(5, &m) && g_err == 1461u, "without its name; another");
    g_monitors = 0;
    CHECK(EnumDisplayMonitors(0, 0, monitor_is, 7) && g_monitors == 1 && EnumDisplayMonitors(0, &far, monitor_is, 7) && g_monitors == 1, "each, and none outside");
    CHECK(EnumDisplayMonitors(dc, 0, monitor_is, 7) && g_monitors == 2, "of a context");
    m.w32[0] = 840;
    CHECK(EnumDisplayDevicesW(0, 0, &m, 0) && same((const wch *)(const void *)(m.b + 4), u"\\\\.\\DISPLAY1") && m.w32[81] == 5u && !EnumDisplayDevicesW(0, 1, &m, 0), "the card");
    CHECK(EnumDisplayDevicesW(u"\\\\.\\DISPLAY1", 0, &m, 0) && same((const wch *)(const void *)(m.b + 68), u"Generic PnP Monitor") && !EnumDisplayDevicesW(u"\\\\.\\DISPLAY2", 0, &m, 0), "what hangs on it");
    memset(&m, 0xEE, sizeof(m));
    CHECK(EnumDisplaySettingsW(0, 0xFFFFFFFFu, &m) && m.w32[43] == (uint32_t)user_screen().x && m.w32[42] == 32u && m.w32[46] == 60u && m.b[68] == 220 && m.b[220] == 0xEE && !EnumDisplaySettingsW(0, 1, &m), "its mode");
    CHECK(ChangeDisplaySettingsW(&m, 0) == 0 && ChangeDisplaySettingsW(0, 0) == 0, "the same is no change");
    m.w32[43]++;
    CHECK(ChangeDisplaySettingsW(&m, 0) == -2, "another is none there is");
    CHECK(EnumDisplaySettingsA(0, 0, &m) && m.w32[27] == (uint32_t)user_screen().x && m.b[36] == 156, "in narrow letters");
    CHECK(GetDpiForWindow(w) == 96u && !GetDpiForWindow(0x777u), "dots");
    (void)ReleaseDC(w, dc);
    (void)DestroyWindow(w);
}

static uint64_t g_sum;
static ubool_t each_is(uint64_t wnd, const void *name, uint64_t v, uint64_t data) {
    g_sum = g_sum * 10u + v;
    if (data == 1u) {
        (void)RemovePropW(wnd, name);
    }
    if (data == 2u) {
        CHECK((uintptr_t)name <= 0xFFFFu || !strcmp(name, "One"), "its name in narrow letters");
    }
    return data != 3u;
}

static void properties(void) {
    const uint64_t a = pad(), b = pad();
    const int64_t before = g_blocks;

    CHECK(SetPropW(a, u"One", 1) && SetPropW(b, u"One", 5) && SetPropA(a, "one", 2) && SetPropW(a, (const wch *)77, 3), "kept");
    CHECK(GetPropW(a, u"ONE") == 2u && GetPropA(b, "One") == 5u && GetPropW(a, (const wch *)77) == 3u && !GetPropW(a, u"On") && !GetPropW(a, u"Ones"), "of each window, by name or number");
    CHECK(g_blocks == before + 3, "set again is no other");
    CHECK(EnumPropsExA(a, each_is, 2) && g_sum == 23u && EnumPropsExW(a, each_is, 3) == 0 && g_sum == 232u, "told one by one, until enough: %u", (unsigned)g_sum);
    g_sum = 0;
    CHECK(EnumPropsExW(a, each_is, 1) && g_sum == 23u && EnumPropsExW(a, each_is, 1) == -1, "each, though it is taken away meanwhile: %u", (unsigned)g_sum);
    CHECK(!SetPropW(0x777u, u"One", 1) && g_err == 1400u && RemovePropW(b, u"One") == 5u && !RemovePropW(b, u"One"), "taken away");
    (void)SetPropW(b, u"Left", 1);
    (void)SetPropW(a, u"Right", 4);
    (void)DestroyWindow(b);
    CHECK(GetPropW(a, u"Right") == 4u && !GetPropW(b, u"Left"), "gone with its window, and with no other");
    (void)DestroyWindow(a);
}

static void system_of(void) {
    parameters();
    monitors();
    properties();
}

/* ---- hooks, and the small calls (hook.c, misc.c and the end of window.c) ------------------------- */

typedef struct { uint32_t size, flags; uint64_t wnd; uint32_t rest; } track_t;
typedef struct { uint32_t size, flags, show; upoint_t min, max; urect_t normal; } placement_t;
typedef struct { uint32_t size; urect_t window, client; uint32_t style, ex, active, bx, by; uint16_t atom, version; } wininfo_t;
typedef struct { uint32_t size, flags; uint64_t active, focus, capture, menu, moved, caret; urect_t at; } guithread_t;
typedef struct { uint32_t type, pad; union { struct { int32_t dx, dy, data; uint32_t flags, time; uint64_t extra; } m; struct { uint16_t vk, scan; uint32_t flags, time; uint64_t extra; } k; } u; } input_t;
uint64_t SetWindowsHookExW(int32_t kind, hookproc_t proc, uint64_t module, uint32_t tid);
int64_t CallNextHookEx(uint64_t hook, int32_t code, uint64_t wp, int64_t lp);
ubool_t UnhookWindowsHookEx(uint64_t hook), TrackMouseEvent(track_t *t), GetInputState(void), SetDoubleClickTime(uint32_t ms), GetLastInputInfo(uint32_t *to);
uint32_t GetQueueStatus(uint32_t mask), GetMessagePos(void), GetDoubleClickTime(void), SendInput(uint32_t n, const input_t *in, int32_t size);
uint32_t MsgWaitForMultipleObjects(uint32_t n, const uint64_t *handles, ubool_t all, uint32_t ms, uint32_t mask);
int64_t GetMessageExtraInfo(void), SetMessageExtraInfo(int64_t to);
uint64_t WindowFromPoint(upoint_t at), ChildWindowFromPointEx(uint64_t parent, upoint_t p, uint32_t skip), ChildWindowFromPoint(uint64_t parent, upoint_t p);
uint64_t GetTopWindow(uint64_t wnd), GetLastActivePopup(uint64_t wnd);
ubool_t GetWindowPlacement(uint64_t wnd, placement_t *p), SetWindowPlacement(uint64_t wnd, const placement_t *p), GetWindowInfo(uint64_t wnd, wininfo_t *to);
ubool_t GetGUIThreadInfo(uint32_t tid, guithread_t *to), DragDetect(uint64_t wnd, upoint_t from), IsIconic(uint64_t wnd), IsZoomed(uint64_t wnd);
uint64_t BeginDeferWindowPos(int32_t n), DeferWindowPos(uint64_t h, uint64_t wnd, uint64_t after, int32_t x, int32_t y, int32_t w, int32_t high, uint32_t flags);
ubool_t EndDeferWindowPos(uint64_t h), DrawEdge(uint64_t dc, urect_t *r, uint32_t edge, uint32_t how), DrawFrameControl(uint64_t dc, urect_t *r, uint32_t type, uint32_t state);
ubool_t SubtractRect(urect_t *to, const urect_t *a, const urect_t *b), SetSysColors(int32_t n, const int32_t *which, const uint32_t *colour);
ubool_t InvalidateRgn(uint64_t wnd, uint64_t rgn, ubool_t erase), ValidateRgn(uint64_t wnd, uint64_t rgn), ValidateRect(uint64_t wnd, const urect_t *r);
int32_t GetUpdateRgn(uint64_t wnd, uint64_t rgn, ubool_t erase), GetKeyNameTextW(int32_t lp, wch *to, int32_t cap), GetKeyNameTextA(int32_t lp, char *to, int32_t cap);
ubool_t ScrollDC(uint64_t dc, int32_t dx, int32_t dy, const urect_t *area, const urect_t *clip, uint64_t rgn, urect_t *update);
uint32_t TabbedTextOutW(uint64_t dc, int32_t x, int32_t y, const wch *s, int32_t n, int32_t count, const int32_t *tabs, int32_t from);
uint32_t GetTabbedTextExtentW(uint64_t dc, const wch *s, int32_t n, int32_t count, const int32_t *tabs), GetTabbedTextExtentA(uint64_t dc, const char *s, int32_t n, int32_t count, const int32_t *tabs);
ubool_t CharToOemA(const char *s, char *to), OemToCharA(const char *s, char *to), CharToOemW(const wch *s, char *to), OemToCharW(const char *s, wch *to);
ubool_t GetUserObjectInformationW(uint64_t h, int32_t what, void *to, uint32_t cap, uint32_t *need);
int32_t MessageBoxIndirectW(const void *p), ToAscii(uint32_t vk, uint32_t scan, const uint8_t *state, uint16_t *out, uint32_t flags);
uint64_t CreateRectRgn(int32_t l, int32_t t, int32_t r, int32_t b);
int32_t GetRgnBox(uint64_t rgn, urect_t *r), CombineRgn(uint64_t to, uint64_t a, uint64_t b, int32_t how);
ubool_t TextOutW(uint64_t dc, int32_t x, int32_t y, const wch *s, int32_t n);

/* user32.c's, as above. */
uint64_t GetProcessWindowStation(void) { return 0x50u; }
uint32_t MapVirtualKeyW(uint32_t code, uint32_t type) {
    for (uint32_t vk = 1; type == 1u && vk < 256u; vk++) {
        if (code && con_scan_of_key((uint16_t)vk) == code) {
            return vk;
        }
    }
    return type == 1u ? 0u : type == 2u ? (code >= 'A' && code <= 'Z' ? code : con_char_of_key((uint16_t)code, 0, 0)) : con_scan_of_key((uint16_t)code);
}
int16_t VkKeyScanW(uint16_t c) { uint32_t held = 0; return (int16_t)con_key_of_char(c, &held); }
int32_t ToUnicodeEx(uint32_t vk, uint32_t scan, const uint8_t *state, uint16_t *out, int32_t cap, uint32_t flags, uint64_t layout) {
    (void)scan, (void)state, (void)cap, (void)flags, (void)layout;
    return (*out = con_char_of_key((uint16_t)vk, 0, 0)) != 0u;
}
int32_t LoadStringW(uint64_t inst, uint32_t id, wch *to, int32_t cap) {
    (void)inst, (void)cap;
    to[0] = (wch)('0' + id);
    to[1] = 0;
    return 1;
}
int32_t LoadStringA(uint64_t inst, uint32_t id, char *to, int32_t cap) { (void)inst, (void)id, (void)to, (void)cap; return 0; }

typedef struct { int32_t what; uint64_t wp; int64_t lp; } noted_t;
static noted_t g_noted[64];
static uint32_t g_notes;
static int32_t g_stop_at = -1;       /* the code a hook says no to */
static uint64_t g_off;               /* and the hook that takes itself off when it is asked */
static void note(int32_t what, uint64_t wp, int64_t lp) {
    if (g_notes < 64u) {
        g_noted[g_notes++] = (noted_t){what, wp, lp};
    }
}
static const noted_t *noted(int32_t what) {
    for (uint32_t i = 0; i < g_notes; i++) {
        if (g_noted[i].what == what) {
            return &g_noted[i];
        }
    }
    return NULL;
}
static int64_t ear(uint64_t wnd, uint32_t msg, uint64_t wp, int64_t lp) {
    note((int32_t)msg, wp, lp);
    return DefWindowProcW(wnd, msg, wp, lp);
}
static uint64_t ears(uint32_t style, int32_t x, int32_t y, int32_t w, int32_t h, uint64_t parent) {
    static int made;
    const uclassex_t c = {.size = sizeof(c), .proc = ear, .brush = 6, .cls_name = u"Ear"};

    if (!made++) {
        CHECK(RegisterClassExW(&c), "a class");
    }
    return CreateWindowExW(0, u"Ear", u"", style | WS_VISIBLE, x, y, w, h, parent, 0, 0, 0);
}
static void emptied(void) {
    umsg_t m;

    while (PeekMessageW(&m, 0, 0, 0, PM_REMOVE)) {
        (void)TranslateMessage(&m);
        (void)DispatchMessageW(&m);
    }
}

#define HOOKED 10000
static int64_t first_hook(int32_t code, uint64_t wp, int64_t lp) {
    note(HOOKED + code, wp, lp);
    return code == g_stop_at;
}
static int64_t second_hook(int32_t code, uint64_t wp, int64_t lp) {
    note(2 * HOOKED + code, wp, lp);
    if (g_off) {
        (void)UnhookWindowsHookEx(g_off);
        g_off = 0;
    }
    return CallNextHookEx(0, code, wp, lp);
}
static int64_t wide_hook(int32_t code, uint64_t wp, int64_t lp) {
    ((ucreate_t *)*(void **)(intptr_t)lp)->cx = 77;
    return CallNextHookEx(0, code, wp, lp);
}

static uint64_t g_end, g_end_at;
static uint32_t g_ended, g_twice;
static int64_t ending_hook(int32_t code, uint64_t wp, int64_t lp) {
    g_ended++;
    if (g_end) {
        const uint64_t self = g_end;

        g_end = 0;
        g_twice = (uint32_t)UnhookWindowsHookEx(self) | (uint32_t)UnhookWindowsHookEx(self) << 1;
        (void)SendMessageW(g_end_at, WM_USER + 1u, 0, 0);
    }
    return CallNextHookEx(0, code, wp, lp);
}

static void hooks(void) {
    const uint64_t a = ears(WS_POPUP, 10, 10, 200, 100, 0), b = ears(WS_POPUP, 300, 10, 200, 100, 0);
    uint64_t h, h2, w;
    const int64_t before = g_blocks;
    urect_t r;
    umsg_t m;

    CHECK(!SetWindowsHookExW(5, 0, 0, 0) && g_err == 1427u && !SetWindowsHookExW(13, first_hook, 0, 0) && g_err == 1426u && !SetWindowsHookExW(-2, first_hook, 0, 0), "no procedure; a kind there is not");
    h = SetWindowsHookExW(WH_CBT, first_hook, 0, uh_tid());
    h2 = SetWindowsHookExW(WH_CBT, second_hook, 0, 0);
    g_notes = 0;
    w = ears(WS_POPUP, 0, 0, 50, 50, 0);
    CHECK(w && g_noted[0].what == 2 * HOOKED + 3 && g_noted[1].what == HOOKED + 3 && g_noted[0].wp == w && noted(WM_NCCREATE) > &g_noted[1], "the newest is asked first, then the one before, before the window is told");
    CHECK(noted(HOOKED + 5) && noted(HOOKED + 5)->wp == w, "it is to be in front");
    (void)SetFocus(a);
    g_notes = 0;
    (void)SetFocus(w);
    CHECK(noted(HOOKED + 9) && noted(HOOKED + 9)->wp == w && GetFocus() == w, "it is to have the keyboard");
    (void)SetFocus(a);
    g_stop_at = 9;
    (void)SetFocus(w);
    CHECK(GetFocus() == a, "no is no: of the focus");
    g_stop_at = 5;
    (void)SetActiveWindow(b);
    CHECK(GetActiveWindow() == a, "of who is in front");
    g_stop_at = 4;
    CHECK(!DestroyWindow(w) && IsWindow(w), "of its end");
    g_stop_at = 1;
    (void)ShowWindow(w, 3);
    CHECK(!IsZoomed(w), "of its size");
    g_stop_at = 8;
    (void)SendMessageW(w, WM_SYSCOMMAND, 0xF060u, 0);
    CHECK(IsWindow(w), "of a command");
    g_stop_at = 3;
    g_notes = 0;
    CHECK(!ears(WS_POPUP, 0, 0, 50, 50, 0) && !noted(WM_NCCREATE) && !noted(WM_NCDESTROY), "and of its beginning");
    g_stop_at = -1;
    (void)DestroyWindow(w);
    g_off = h2;
    g_notes = 0;
    (void)SetFocus(b);
    CHECK(noted(2 * HOOKED + 9) && noted(HOOKED + 9), "one that takes itself off still asks the next");
    g_notes = 0;
    (void)SetFocus(a);
    CHECK(!noted(2 * HOOKED + 9) && noted(HOOKED + 9), "and is asked no more");
    CHECK(!UnhookWindowsHookEx(h2) && g_err == 1404u && !UnhookWindowsHookEx(0), "nor taken off twice");
    CHECK(UnhookWindowsHookEx(h), "the other too");
    /* What it is given of a window not made yet is the program's to change. */
    h = SetWindowsHookExW(WH_CBT, wide_hook, 0, uh_tid());
    w = CreateWindowExW(0, u"Ear", u"", WS_POPUP, 0, 0, 50, 50, 0, 0, 0, 0);
    CHECK(GetWindowRect(w, &r) && r.right == 77, "it may say how large: %d", r.right);
    (void)UnhookWindowsHookEx(h);
    (void)DestroyWindow(w);
    h = SetWindowsHookExW(WH_CBT, first_hook, 0, uh_tid() + 1000u);
    g_notes = 0;
    (void)SetFocus(b);
    CHECK(!noted(HOOKED + 9), "another thread's is not this one's");
    (void)UnhookWindowsHookEx(h);
    (void)SetFocus(a);
    emptied();

    /* What is sent, as against what is posted. */
    h = SetWindowsHookExW(WH_CALLWNDPROC, first_hook, 0, uh_tid());
    h2 = SetWindowsHookExW(WH_CALLWNDPROCRET, second_hook, 0, uh_tid());
    g_notes = 0;
    (void)SendMessageW(a, WM_USER + 1u, 2, 3);
    CHECK(g_notes == 3u && g_noted[0].what == HOOKED && g_noted[0].wp == 1u && g_noted[1].what == WM_USER + 1 && g_noted[2].what == 2 * HOOKED, "what is sent, before and after");
    (void)PostMessageW(a, WM_USER + 1u, 2, 3);
    g_notes = 0;
    emptied();
    CHECK(g_notes == 1u, "what is posted is not theirs");
    (void)UnhookWindowsHookEx(h);
    (void)UnhookWindowsHookEx(h2);

    {
        int64_t held;

        h = SetWindowsHookExW(WH_CALLWNDPROC, first_hook, 0, uh_tid());
        held = g_blocks;
        g_end_at = a;
        g_end = SetWindowsHookExW(WH_CALLWNDPROC, ending_hook, 0, uh_tid());
        (void)SendMessageW(a, WM_USER + 1u, 0, 0);
        CHECK(g_ended == 1u && g_twice == 1u, "one that is off is not asked while it still runs, nor taken off again: %u %u", g_ended, g_twice);
        CHECK(g_blocks == held, "and is given back when it ends: %d", (int)(g_blocks - held));
        (void)UnhookWindowsHookEx(h);
    }

    /* Keys and the mouse, seen as they are taken, which is when they can be stopped. */
    h = SetWindowsHookExW(WH_KEYBOARD, first_hook, 0, uh_tid());
    h2 = SetWindowsHookExW(WH_GETMESSAGE, second_hook, 0, uh_tid());
    in_front(a);
    (void)SetFocus(a);
    emptied();
    g_notes = 0;
    key(30);
    emptied();
    CHECK(noted(HOOKED) && noted(HOOKED)->wp == 'A' && noted(WM_KEYDOWN) && noted(WM_CHAR) && noted(2 * HOOKED), "a key is seen on its way");
    g_stop_at = 0;
    g_notes = 0;
    key(30);
    emptied();
    CHECK(noted(HOOKED) && !noted(WM_KEYDOWN) && !noted(WM_CHAR) && !noted(WM_KEYUP), "or stopped");
    key(30);
    g_stop_at = 3;
    CHECK(!PeekMessageW(&m, 0, 0, 0, 0) && !(GetQueueStatus(1) & 1u), "looked at and stopped, it is gone as well");
    g_stop_at = -1;
    (void)UnhookWindowsHookEx(h);
    h = SetWindowsHookExW(WH_MOUSE, first_hook, 0, uh_tid());
    g_notes = 0;
    point(a, 0);
    emptied();
    CHECK(noted(HOOKED) && noted(HOOKED)->wp == WM_MOUSEMOVE && noted(WM_MOUSEMOVE), "the mouse too");
    (void)UnhookWindowsHookEx(h);
    (void)UnhookWindowsHookEx(h2);
    CHECK(g_blocks == before, "nothing is left of them: %d", (int)(g_blocks - before));
    (void)DestroyWindow(a);
    (void)DestroyWindow(b);
}

/* The pointer, followed; what waits; and input a program makes. */
static void followed(void) {
    const uint64_t a = ears(WS_POPUP, 10, 10, 200, 100, 0), kid = ears(WS_CHILD, 20, 20, 40, 40, a);
    track_t t = {24, 3, a, 30}, q = {24, 0x40000000u, 0, 0};
    uint64_t ev = uh_event();
    uint32_t when[2] = {8, 0};
    input_t in[4];
    umsg_t m;

    point(a, 0);
    emptied();
    g_notes = 0;
    CHECK(TrackMouseEvent(&t) && TrackMouseEvent(&q) && q.wnd == a && q.flags == 3u && q.rest == 30u, "asked for, and asked about");
    emptied();
    CHECK(!noted(WM_MOUSEHOVER) && !noted(WM_MOUSELEAVE), "not yet");
    usleep(45000);
    emptied();
    CHECK(noted(WM_MOUSEHOVER) && noted(WM_MOUSEHOVER)->lp == (50 << 16 | 100), "it rests there");
    g_notes = 0;
    usleep(40000);
    emptied();
    point(a, 5);
    emptied();
    CHECK(!noted(WM_MOUSEHOVER) && !noted(WM_MOUSELEAVE), "told once");
    CHECK(TrackMouseEvent(&(track_t){24, 3, a, 300}), "again");
    usleep(200000);
    point(a, 15);
    usleep(200000);
    emptied();
    CHECK(!noted(WM_MOUSEHOVER), "it moved meanwhile");
    point(kid, 0);
    point(a, 0);
    emptied();
    CHECK(noted(WM_MOUSELEAVE), "into a child is out of it");
    g_notes = 0;
    point(kid, 0);
    emptied();
    CHECK(!noted(WM_MOUSELEAVE), "once too");
    CHECK(TrackMouseEvent(&(track_t){24, 2, a, 0}), "asked when it is not in there");
    emptied();
    CHECK(noted(WM_MOUSELEAVE), "told at once");
    g_notes = 0;
    point(a, 0);
    CHECK(TrackMouseEvent(&t) && TrackMouseEvent(&(track_t){24, 0x80000002u, a, 0}), "taken back");
    uh_lock();
    user_pointer(0, 0, 0);
    uh_unlock();
    emptied();
    CHECK(!noted(WM_MOUSELEAVE) && !TrackMouseEvent(&(track_t){20, 2, a, 0}) && g_err == 87u && !TrackMouseEvent(&(track_t){24, 2, 0x777u, 0}), "nothing said; another size, no window");

    /* Waiting for a handle or a message, with nothing there to begin with. */
    (void)ValidateRect(a, 0);
    (void)ValidateRect(kid, 0);
    emptied();
    CHECK(CreateCaret(kid, 0, 2, 9), "a caret");
    (void)DestroyWindow(kid);
    usleep(560000);
    CHECK(!(GetQueueStatus(0xFFu) & 0x10u), "a caret ends with its window");
    emptied();
    CHECK(GetQueueStatus(0xFFu) == 0u && !GetInputState(), "nothing waits: %x", GetQueueStatus(0xFFu));
    {
        const uint32_t r = MsgWaitForMultipleObjects(1, &ev, 0, 10, 0xFFu);

        CHECK(r == WAIT_TIMEOUT_, "nothing comes: %x, %x", r, GetQueueStatus(0xFFu));
    }
    (void)PostMessageW(a, WM_USER, 0, 0);
    CHECK(GetQueueStatus(0xFFu) == 0x00080008u && MsgWaitForMultipleObjects(1, &ev, 0, 0xFFFFFFFFu, 0xFFu) == 1u && MsgWaitForMultipleObjects(0, 0, 0, 0, 0xFFu) == 0u, "something posted is after the handles");
    CHECK(MsgWaitForMultipleObjects(1, &ev, 0, 10, 0x20u) == WAIT_TIMEOUT_, "not what was asked for");
    uh_wake(ev);
    CHECK(MsgWaitForMultipleObjects(1, &ev, 0, 0xFFFFFFFFu, 0xFFu) == 0u, "a handle goes before");
    CHECK(MsgWaitForMultipleObjects(1, &ev, 1, 0, 0xFFu) == WAIT_FAILED_, "for all is not said to be done");
    emptied();
    (void)SetTimer(a, 9, 20, 0);
    CHECK(MsgWaitForMultipleObjects(1, &ev, 0, 0xFFFFFFFFu, 0x10u) == 1u, "a timer ends it");
    (void)KillTimer(a, 9);
    uh_event_close(ev);

    /* Input the program makes, which comes back to it as if somebody had typed. */
    memset(in, 0, sizeof(in));
    in_front(a);
    (void)SetFocus(a);
    emptied();
    g_notes = 0;
    for (int i = 0; i < 3; i++) {
        in[i].type = 1;
    }
    in[0].u.k.vk = 'B';
    in[1].u.k.vk = 'B';
    in[1].u.k.flags = 2;
    in[2].u.k.scan = 0x20AC;
    in[2].u.k.flags = 4;
    CHECK(SendInput(3, in, 40) == 3u && !SendInput(1, in, 32) && GetInputState(), "typed by a program");
    usleep(700000 / 10);
    emptied();
    CHECK(noted(WM_KEYDOWN) && noted(WM_KEYDOWN)->wp == 'B' && noted(WM_KEYUP) && noted(WM_CHAR) && g_noted[g_notes - 1u].wp == 0x20ACu, "a key, and a character of none: %x", (unsigned)g_noted[g_notes - 1u].wp);
    memset(in, 0, sizeof(in));
    in[0].type = 1;
    in[0].u.k.vk = 0x25;             /* the one beside the numbers has a flag of its own */
    in[1].type = 1;
    in[1].u.k.vk = 0xA1;
    in[2] = in[1];
    in[2].u.k.flags = 2;
    g_notes = 0;
    (void)SendInput(3, in, 40);
    emptied();
    CHECK(noted(WM_KEYDOWN) && noted(WM_KEYDOWN)->wp == 0x25u && noted(WM_KEYDOWN)->lp == (0x4B << 16 | 1) && GetKeyState(0x10) >= 0, "an arrow, and a side of Shift");
    memset(in, 0, sizeof(in));
    in[0].u.m.flags = 0x8001u;       /* from one corner of the screen to the other is 65536 */
    in[0].u.m.dx = (int32_t)((15 * 65536 + user_screen().x - 1) / user_screen().x);
    in[0].u.m.dy = (int32_t)((95 * 65536 + user_screen().y - 1) / user_screen().y);
    in[1].u.m.flags = 2;
    in[2].u.m.flags = 4;
    in[3].u.m.flags = 1;
    in[3].u.m.dx = 3;
    g_notes = 0;
    (void)SendInput(4, in, 40);
    emptied();
    CHECK(noted(WM_LBUTTONDOWN) && noted(WM_LBUTTONDOWN)->lp == (85 << 16 | 5) && noted(WM_LBUTTONUP) && user_cursor().x == 18, "pressed and let go at a place: %x", noted(WM_LBUTTONDOWN) ? (unsigned)noted(WM_LBUTTONDOWN)->lp : 0u);
    CHECK(GetMessagePos() == (95u << 16 | 18u), "where it was for the last message: %x", GetMessagePos());
    /* What can be asked of all that afterwards. */
    CHECK(GetLastInputInfo(when) && uh_now() - when[1] < 1000u && !GetLastInputInfo((uint32_t[2]){4, 0}), "when the last came");
    CHECK(SetMessageExtraInfo(5) == 0 && GetMessageExtraInfo() == 5 && SetMessageExtraInfo(0) == 5, "a number of its own");
    CHECK(GetDoubleClickTime() == 500u && SetDoubleClickTime(200) && GetDoubleClickTime() == 200u && SetDoubleClickTime(0) && GetDoubleClickTime() == 500u, "how soon is double");
    point(a, 0);
    button(1);
    (void)PeekMessageW(&m, 0, WM_LBUTTONDOWN, WM_LBUTTONDOWN, PM_REMOVE);
    point(a, 2);
    button(0);
    CHECK(!DragDetect(a, m.pt) && !GetCapture(), "let go nearly where it was pressed");
    point(a, 0);
    button(1);
    emptied();
    point(a, 9);
    CHECK(DragDetect(a, m.pt) && !GetCapture(), "pulled away");
    button(0);
    emptied();
    (void)DestroyWindow(a);
}

static void asked_of_windows(void) {
    const uint64_t a = ears(WS_POPUP, 10, 10, 200, 100, 0), kid = ears(WS_CHILD, 20, 20, 40, 40, a), low = ears(WS_CHILD, 100, 20, 40, 40, a);
    const uint64_t own = ears(WS_POPUP, 120, 60, 60, 60, a);
    placement_t p = {44, 0, 0, {0, 0}, {0, 0}, {0, 0, 0, 0}};
    guithread_t g = {.size = 72};
    wininfo_t i;
    urect_t r;
    uint64_t h;

    CHECK(WindowFromPoint((upoint_t){35, 35}) == kid && WindowFromPoint((upoint_t){15, 15}) == a && WindowFromPoint((upoint_t){125, 65}) == own && !WindowFromPoint((upoint_t){900, 600}), "who is there, the one in front");
    (void)EnableWindow(kid, 0);
    CHECK(WindowFromPoint((upoint_t){35, 35}) == a && ChildWindowFromPoint(a, (upoint_t){25, 25}) == kid && ChildWindowFromPointEx(a, (upoint_t){25, 25}, 2) == a, "one that is off");
    (void)ShowWindow(low, 0);
    CHECK(ChildWindowFromPoint(a, (upoint_t){110, 30}) == low && ChildWindowFromPointEx(a, (upoint_t){110, 30}, 1) == a && !ChildWindowFromPoint(a, (upoint_t){210, 30}), "one that is not shown; outside");
    CHECK(GetTopWindow(a) == kid, "its first child");
    (void)SetActiveWindow(own);
    CHECK(GetLastActivePopup(a) == own && GetLastActivePopup(own) == own, "what it owns was last");
    (void)SetActiveWindow(a);
    CHECK(GetLastActivePopup(a) == a, "or itself");
    (void)SetFocus(a);
    CHECK(GetGUIThreadInfo(0, &g) && g.active == a && g.focus == a && GetGUIThreadInfo(uh_tid(), &g) && !GetGUIThreadInfo(99999, &g), "a thread's");
    CHECK(GetWindowInfo(own, &i) && i.size == 60u && i.window.left == 120 && i.client.right == 180 && !i.active && GetWindowInfo(a, &i) && i.active && !GetWindowInfo(0x777u, &i), "all of it at once");

    CHECK(GetWindowPlacement(a, &p) && p.show == 1u && p.normal.left == 10 && p.normal.right == 210, "where it stands");
    (void)ShowWindow(a, 3);
    CHECK(GetWindowPlacement(a, &p) && p.show == 3u && p.normal.right == 210, "and will again");
    p.normal = (urect_t){40, 30, 140, 80};
    CHECK(SetWindowPlacement(a, &p) && IsZoomed(a), "told for later");
    (void)ShowWindow(a, 9);
    CHECK(GetWindowRect(a, &r) && r.left == 40 && r.bottom == 80, "when it goes back: %d %d", r.left, r.bottom);
    p.show = 1;
    p.normal.left = 20;
    CHECK(SetWindowPlacement(a, &p) && GetWindowRect(a, &r) && r.left == 20 && r.right == 140, "or now");
    p.size = 40;
    CHECK(!GetWindowPlacement(a, &p) && g_err == 87u && !SetWindowPlacement(a, &p), "another size");

    h = BeginDeferWindowPos(1);
    CHECK(h && DeferWindowPos(h, kid, 0, 1, 2, 3, 4, SWP_NOZORDER) == h, "written down");
    for (int k = 0; k < 20; k++) {
        CHECK(DeferWindowPos(h, low, 0, k, k, 10, 10, SWP_NOZORDER) == h, "more than it was told");
    }
    CHECK(GetWindowRect(kid, &r) && r.right - r.left == 40, "not done yet");
    CHECK(EndDeferWindowPos(h) && GetWindowRect(kid, &r) && r.right - r.left == 3 && GetWindowRect(low, &r) && r.left == 20 + 19, "then all: %d", r.left);
    CHECK(!EndDeferWindowPos(h) && g_err == 1405u && !DeferWindowPos(h, kid, 0, 0, 0, 0, 0, 0), "once");
    (void)DestroyWindow(a);
}

static void small_pictures(void) {
    const uint64_t w = pad(), dc = GetDC(w), rgn = CreateRectRgn(0, 0, 0, 0), two = CreateRectRgn(50, 50, 60, 60);
    const uint32_t face = 0xF0F0F0u, shadow = 0xA0A0A0u, dark = 0x696969u, light = 0xE3E3E3u;
    const int32_t tabs[2] = {40, 90}, fifteen = 15;
    const uint32_t red = 0x0000FFu;
    urect_t r = {10, 10, 30, 30}, u;

    CHECK(DrawEdge(dc, &r, 5, 0xFu | 0x2800u) && r.left == 12 && r.bottom == 28, "a raised one, and what is inside");
    CHECK(px(w, 10, 10) == light && px(w, 11, 11) == 0xFFFFFFu && px(w, 29, 20) == dark && px(w, 28, 20) == shadow && px(w, 20, 20) == face, "lit from above: %x %x %x %x", px(w, 10, 10), px(w, 11, 11), px(w, 29, 20), px(w, 28, 20));
    r = (urect_t){40, 10, 60, 30};
    CHECK(DrawEdge(dc, &r, 10, 0xFu) && r.left == 40 && px(w, 40, 20) == shadow && px(w, 41, 20) == dark && px(w, 59, 20) == 0xFFFFFFu && px(w, 58, 20) == light, "a sunken one");
    r = (urect_t){70, 10, 90, 30};
    CHECK(DrawEdge(dc, &r, 1, 2u | 0x4000u) && px(w, 80, 10) == shadow && px(w, 70, 20) == 0xFFFFFFu, "one side, flat");
    r = (urect_t){100, 10, 120, 30};
    CHECK(DrawFrameControl(dc, &r, 4, 0x400u) && count(w, 0, 100, 10, 120, 30) > 10u && px(w, 100, 10) == shadow, "a box with a tick");
    (void)FillRect(dc, &r, GetSysColorBrush(5));
    CHECK(DrawFrameControl(dc, &r, 4, 0) && !count(w, 0, 100, 10, 120, 30), "and without");
    for (uint32_t k = 0; k < 4u; k++) {   /* the point is where the arrow points */
        static const int8_t to[4][2] = {{0, -2}, {0, 2}, {-2, 0}, {2, 0}};

        r = (urect_t){100, 40, 121, 61};
        (void)DrawFrameControl(dc, &r, 3, k);
        CHECK(px(w, 110 + to[k][0], 50 + to[k][1]) == 0u && count(w, 0, 102, 42, 119, 59) == 16u &&
              (k < 2u ? count(w, 0, 102, 50 + to[k][1], 119, 51 + to[k][1]) : count(w, 0, 110 + to[k][0], 42, 111 + to[k][0], 59)) == 1u, "arrow %u", k);
    }
    CHECK(!DrawFrameControl(dc, &r, 9, 0), "no such control");

    CHECK((GetTabbedTextExtentW(dc, u"a\tb", 3, 1, tabs) & 0xFFFFu) == 48u && (GetTabbedTextExtentA(dc, "a\t\tb", 4, 2, tabs) & 0xFFFFu) == 98u, "tabs at places");
    CHECK((GetTabbedTextExtentW(dc, u"a\tb", 3, 0, 0) & 0xFFFFu) == 72u && GetTabbedTextExtentW(dc, u"a\tb", 3, 0, 0) >> 16 == 16u, "or every eight characters: %u", GetTabbedTextExtentW(dc, u"a\tb", 3, 0, 0) & 0xFFFFu);
    (void)FillRect(dc, &(urect_t){0, 80, 200, 110}, GetSysColorBrush(5));
    (void)TabbedTextOutW(dc, 10, 80, u"\tH", 2, 1, tabs, 0);
    CHECK(!count(w, 0, 0, 80, 40, 96) && count(w, 0, 40, 80, 48, 96), "counted from where the line begins");

    CHECK(SubtractRect(&u, &(urect_t){0, 0, 10, 10}, &(urect_t){0, 0, 4, 20}) && u.left == 4 && SubtractRect(&u, &(urect_t){0, 0, 10, 10}, &(urect_t){0, 6, 10, 20}) && u.bottom == 6, "a strip taken off");
    CHECK(SubtractRect(&u, &(urect_t){0, 0, 10, 10}, &(urect_t){5, 5, 20, 20}) && u.left == 0 && u.right == 10 && !SubtractRect(&u, &(urect_t){0, 0, 5, 5}, &(urect_t){0, 0, 9, 9}) && !u.right, "a corner leaves all; all leaves nothing");

    (void)FillRect(dc, &(urect_t){0, 0, 200, 120}, GetSysColorBrush(5));
    (void)FillRect(dc, &(urect_t){20, 20, 24, 24}, GetSysColorBrush(6));
    CHECK(ScrollDC(dc, 10, 0, &(urect_t){10, 10, 50, 50}, 0, rgn, &u) && px(w, 31, 21) == 0x646464u && u.left == 10 && u.right == 20 && u.bottom == 50, "moved, and what is to be drawn again: %d %d", u.left, u.right);
    (void)ReleaseDC(w, dc);

    (void)ValidateRect(w, 0);
    CHECK(InvalidateRgn(w, two, 0) && GetUpdateRgn(w, rgn, 0) == 2 && GetRgnBox(rgn, &u) && u.left == 50 && u.bottom == 60, "a region to draw again");
    (void)CombineRgn(rgn, rgn, 0, 5);
    {
        const uint64_t part = CreateRectRgn(0, 0, 10, 10);

        (void)CombineRgn(part, part, two, 2);
        CHECK(ValidateRgn(w, part) && GetUpdateRect(w, &u, 0), "one of two pieces makes nothing good again");
        (void)DeleteObject(part);
    }
    CHECK(ValidateRgn(w, two) && !GetUpdateRect(w, &u, 0) && GetUpdateRgn(w, rgn, 0) == 1, "a whole one does");
    CHECK(SetSysColors(1, &fifteen, &red) && GetSysColor(15) == 0xFFu && !SetSysColors(1, 0, &red), "a colour of its own");
    (void)SetSysColors(1, &fifteen, &(const uint32_t){0xF0F0F0u});
    (void)DeleteObject(rgn);
    (void)DeleteObject(two);
    (void)DestroyWindow(w);
}

static void words(void) {
    struct { uint32_t size; uint64_t owner, inst; const void *text, *title; uint32_t style; uint64_t icon, help; void *proc; uint32_t lang; } box = {80, 0, 0, (const void *)7, u"Title", 0x80u, 0, 0, 0, 0};
    wch s[20];
    char c[20];
    uint16_t a = 0;
    uint32_t v[3] = {9, 9, 9}, need = 0;

    CHECK(GetKeyNameTextW(0x1C0000, s, 20) == 5 && same(s, u"Enter") && GetKeyNameTextW(0x1E0000, s, 20) == 1 && same(s, u"A"), "a key by name");
    CHECK(GetKeyNameTextA(0x1480000, c, 20) == 2 && !strcmp(c, "Up") && GetKeyNameTextA(0x11D0000, c, 20) == 10 && !strcmp(c, "Right Ctrl") && GetKeyNameTextA(0x31D0000, c, 20) == 4 && !strcmp(c, "Ctrl"), "one far off, and its side: %s", c);
    CHECK(GetKeyNameTextA(0x1C0000, c, 3) == 2 && !strcmp(c, "En") && !GetKeyNameTextA(0x7F0000, c, 20), "as much as there is room for; none");
    CHECK(ToAscii('A', 0x1E, 0, &a, 0) == 1 && a == 'a', "what it types");
    CHECK(CharToOemA("\xE8 x", c) && !strcmp(c, "\x8A x") && OemToCharA("\x8A x", c) && !strcmp(c, "\xE8 x") && CharToOemW(u"\x2588\x4E00", c) && !strcmp(c, "\xDB?") && OemToCharW("\xC9", s) && same(s, u"\x2554"), "as DOS had them");
    CHECK(GetUserObjectInformationW(0x50u, 1, v, 12, &need) && v[2] == 1u && need == 12u, "a desktop that is seen");
    CHECK(GetUserObjectInformationW(0x50u, 2, s, 40, &need) && same(s, u"WinSta0") && need == 16u && !GetUserObjectInformationW(0x50u, 2, s, 15, &need) && g_err == 122u, "by name");
    g_screen = 0;
    g_said[0] = 0;
    CHECK(MessageBoxIndirectW(&box) == 0 && same(g_said, u"Title7"), "a box whose text is a number");
    g_screen = 1;
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    gdi_start();
    CHECK(user_start() && controls_start(), "started");
    made(0);
    made(1);
    keys();
    groups();
    mouse();
    looks();
    modal();
    drawn_box();
    bars();
    scrolled();
    writing();
    lists();
    menus();
    clipboard();
    icons();
    system_of();
    hooks();
    followed();
    asked_of_windows();
    small_pictures();
    words();
    refused();
    printf("dialog: %d checks, %d failed\n", g_checks, g_fail);
    return g_fail != 0;
}

const void *uh_resource(uint64_t inst, uint32_t type, const void *name, int wide) {
    (void)inst, (void)name, (void)wide;
    return type == 4u || type == 9u ? g_resource : NULL;
}
