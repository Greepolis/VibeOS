/* SPDX-License-Identifier: GPL-3.0-or-later */
/* user32's controls and dialogs on the host (docs/abi/windows.md W9 step 4): the DLL's own
 * files and its own gdi32, with a picture in place of the compositor's. Keys and the mouse
 * come in where the compositor's do, so what is tested is the whole way to WM_COMMAND. */

#define _GNU_SOURCE
#include "user_machine.h"

#include "../../user/win/include/vibeos_user32.h"

#define CHECK(c, ...) do { g_checks++; if (!(c)) { g_fail++; printf("FAIL %s:%d: ", __func__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

/* ---- gdi32's machine, and the picture ------------------------------------------------------ */

void gdi_start(void);
void *ga_alloc(size_t n) { return calloc(1, n); }
void ga_free(void *p) { free(p); }
void gh_error(uint32_t e) { g_err = e; }
int gh_copy_out(void *to, const void *from, uint32_t n) { memcpy(to, from, n); return 1; }

struct us { canvas_t *c; uint64_t wnd; wch title[64]; us_t *parent; };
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
    return g_last = s;
}
void canvas_put(canvas_t *c) {
    if (c && --c->refs == 0u) {
        uh_free(c);
    }
}
void us_free(us_t *s) {
    if (s) {
        canvas_put(s->c);
        g_last = g_last == s ? NULL : g_last;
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
    const canvas_t *c = g_last->c;

    (void)MapWindowPoints(ctl, g_last->wnd, &p, 1);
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
        CHECK(px(d, 32, 20) == 0xE81123u && px(d, 2, 2) == 0xFFFFFFu, "a red sign on white: %06x", px(d, 32, 20));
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

/* A control nobody knows, and no memory at any one place: no dialog, and nothing left. */
static void refused(void) {
    int64_t before;
    uint64_t d;

    begin(0, 0x80C80000u, 1, 100, 50, u"Odd");
    item(0x99u, u"", 1, 0, 2, 2, 50, 14);
    CHECK(!CreateDialogIndirectParamW(0, g_t, 0, dialog, 0) && !g_surfaces, "a class that is not there");
    before = g_blocks;
    for (int i = 0; i < 400; i++) {
        begin(0, 0x80C80040u | WS_VISIBLE, 2, 100, 50, u"Odd");
        item(PUSH, u"One", 1, TAB_STOP, 2, 2, 50, 14);
        item(LABEL, u"Two", 2, 0, 2, 20, 50, 14);
        g_alloc_left = i;
        d = CreateDialogIndirectParamW(0, g_t, 0, dialog, 0);
        i = g_alloc_left > 0 ? 400 : i;
        g_alloc_left = -1;
        (void)DestroyWindow(d);
        pump(0);
    }
    CHECK(g_blocks - before < 8 && !g_surfaces, "nothing is left: %lld", (long long)(g_blocks - before));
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
    refused();
    printf("dialog: %d checks, %d failed\n", g_checks, g_fail);
    return g_fail != 0;
}

const void *uh_resource(uint64_t inst, uint32_t type, const void *name, int wide) {
    (void)inst, (void)type, (void)name, (void)wide;
    return NULL;
}
