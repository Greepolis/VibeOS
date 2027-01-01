/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Dialogs (docs/abi/windows.md W9 step 4): a window made from a template in a program's
 * image or memory, with its controls, the keys that go from one to another, the loop that
 * holds its owner until an answer, and MessageBox, which is one of them.
 *
 * Written on user32's own exports. A template is the program's own memory and is read as it
 * is, as Windows does. */

#include "vibeos_screen.h"
#include "vibeos_user32.h"

#define DS_ABSALIGN   0x0001u
#define DS_SETFONT    0x0040u
#define DS_MODALFRAME 0x0080u
#define DS_CONTROL    0x0400u
#define DS_CENTER     0x0800u

#define DM_GETDEFID 0x400u
#define DM_SETDEFID 0x401u
#define DC_HASDEFID 0x534Bu
#define RT_DIALOG   5u
#define IDOK        1
#define IDCANCEL    2
#define DWLP_MSGRESULT 0
#define DWLP_DLGPROC   8

#define ERROR_RESOURCE_NAME_NOT_FOUND 1814u
#define ERROR_CONTROL_ID_NOT_FOUND    1421u

/* What a dialog is beside its window. Found by the window each time: a program's code runs in
 * between, and may end either. */
typedef struct dlg {
    struct dlg *next;
    uint64_t wnd, font, focus;
    int64_t result;
    int32_t bx, by;                  /* a quarter and an eighth of these is a unit */
    uint16_t def_id;
    uint8_t ended;
} dlg_t;
static dlg_t *g_dlgs;

static dlg_t *dlg_look(uint64_t wnd) {
    dlg_t *d = g_dlgs;

    while (d && d->wnd != wnd) {
        d = d->next;
    }
    return d;
}

/* A copy, or an empty one that says it has ended: what a window that is no dialog is. */
static dlg_t dlg_of(uint64_t wnd) {
    dlg_t none = {.bx = 8, .by = 16, .ended = 1}, *d;

    uh_lock();
    d = dlg_look(wnd);
    if (d) {
        none = *d;
    }
    uh_unlock();
    return none;
}

static uint32_t style_of(uint64_t wnd) { return (uint32_t)GetWindowLongPtrW(wnd, GWL_STYLE); }
static uint32_t code_of(uint64_t wnd, umsg_t *m) {
    return wnd ? (uint32_t)SendMessageW(wnd, WM_GETDLGCODE, m ? m->wp : 0u, (int64_t)(intptr_t)m) : 0u;
}

/* ---- from one control to another ----------------------------------------------------------- */

/* A dialog's controls in order, those of a page inside it in the page's place. */
static uint32_t list_controls(uint64_t of, uint64_t *l, uint32_t n, uint32_t cap, uint32_t deep) {
    for (uint64_t c = GetWindow(of, GW_CHILD); c && n < cap; c = GetWindow(c, GW_HWNDNEXT)) {
        if (((uint32_t)GetWindowLongPtrW(c, GWL_EXSTYLE) & WS_EX_CONTROLPARENT) && deep < 8u) {
            if (style_of(c) & WS_VISIBLE) {
                n = list_controls(c, l, n, cap, deep + 1u);
            }
        } else {
            l[n++] = c;
        }
    }
    return n;
}

#define MANY 1024u

/* Where a control is in the list: itself, or what it is a part of. */
static uint32_t place_of(const uint64_t *l, uint32_t n, uint64_t dlg, uint64_t ctl) {
    uint32_t i = n;

    for (; ctl && ctl != dlg && i == n; ctl = GetParent(ctl)) {
        for (i = 0; i < n && l[i] != ctl; i++) {
        }
    }
    return i;
}

static int usable(uint64_t wnd) { return (style_of(wnd) & (WS_VISIBLE | WS_DISABLED)) == WS_VISIBLE; }

uint64_t GetNextDlgTabItem(uint64_t dlg, uint64_t ctl, ubool_t back) {
    uint64_t *l = uh_alloc(MANY * sizeof(*l)), found = 0;
    uint32_t n, at;

    if (!l) {
        return 0;
    }
    n = list_controls(dlg, l, 0, MANY, 0);
    at = place_of(l, n, dlg, ctl);
    for (uint32_t k = 1; k <= n && !found; k++) {
        const uint32_t i = at == n ? (back ? n - k : k - 1u) : (back ? at + n - k : at + k) % n;

        if (usable(l[i]) && (style_of(l[i]) & WS_TABSTOP)) {
            found = l[i];
        }
    }
    uh_free(l);
    return found ? found : ctl;
}

/* A group is from a control with WS_GROUP to the next one that has it. */
uint64_t GetNextDlgGroupItem(uint64_t dlg, uint64_t ctl, ubool_t back) {
    uint64_t *l = uh_alloc(MANY * sizeof(*l)), found = 0;
    uint32_t n, at, first, last;

    if (!l) {
        return 0;
    }
    n = list_controls(dlg, l, 0, MANY, 0);
    at = place_of(l, n, dlg, ctl);
    at = at == n ? 0u : at;
    for (first = at; first > 0u && !(style_of(l[first]) & WS_GROUP); first--) {
    }
    for (last = at + 1u; last < n && !(style_of(l[last]) & WS_GROUP); last++) {
    }
    for (uint32_t k = 1, count = last - first; n && k <= count && !found; k++) {
        const uint32_t i = first + (back ? at - first + count - k : at - first + k) % count;

        found = usable(l[i]) ? l[i] : 0u;
    }
    uh_free(l);
    return found ? found : ctl;
}

/* The button Enter presses is drawn as such: the one with the focus, or else the dialog's. */
static void show_default(uint64_t dlg, uint64_t ctl) {
    const uint32_t code = code_of(ctl, 0);
    uint64_t *l = uh_alloc(MANY * sizeof(*l)), want;
    uint32_t n;

    if (!l) {
        return;
    }
    want = (code & (DLGC_DEFPUSHBUTTON | DLGC_UNDEFPUSHBUTTON)) ? ctl : GetDlgItem(dlg, dlg_of(dlg).def_id);
    n = list_controls(dlg, l, 0, MANY, 0);
    for (uint32_t i = 0; i < n; i++) {
        const uint32_t is = code_of(l[i], 0) & (DLGC_DEFPUSHBUTTON | DLGC_UNDEFPUSHBUTTON);

        if (is && (l[i] == want) != (is == DLGC_DEFPUSHBUTTON)) {
            (void)SendMessageW(l[i], BM_SETSTYLE, (style_of(l[i]) & 0xFFF0u) | (l[i] == want), 1);
        }
    }
    uh_free(l);
}

static void focus_to(uint64_t dlg, uint64_t ctl) {
    if (!ctl) {
        return;
    }
    if (code_of(ctl, 0) & DLGC_HASSETSEL) {
        (void)SendMessageW(ctl, EM_SETSEL, 0, -1);
    }
    (void)SetFocus(ctl);
    show_default(dlg, ctl);
}

static uint32_t upper(uint32_t c) { return c >= 'a' && c <= 'z' ? c - 32u : c; }

/* Is `c` the letter a control's text has underlined? */
static int is_letter_of(uint64_t wnd, uint32_t c) {
    wch *s = user_text(wnd);
    uint32_t i = 0;
    int is = 0;

    while (s && s[i] && !is) {
        const int named = s[i] == '&' && s[i + 1u];

        is = named && s[i + 1u] != '&' && upper(s[i + 1u]) == upper(c);
        i += named ? 2u : 1u;
    }
    uh_free(s);
    return is;
}

static int go_to_letter(uint64_t dlg, uint32_t c) {
    uint64_t *l = uh_alloc(MANY * sizeof(*l)), found = 0;
    uint32_t n, at, code;

    if (!l || c <= ' ') {
        uh_free(l);
        return 0;
    }
    n = list_controls(dlg, l, 0, MANY, 0);
    at = place_of(l, n, dlg, GetFocus());
    for (uint32_t k = 1; k <= n && !found; k++) {
        const uint32_t i = at == n ? k - 1u : (at + k) % n;

        found = usable(l[i]) && !(code_of(l[i], 0) & DLGC_WANTCHARS) && is_letter_of(l[i], c) ? l[i] : 0u;
    }
    uh_free(l);
    code = code_of(found, 0);
    if (!found) {
        return 0;
    }
    if (code & DLGC_STATIC) {        /* a label's letter is for what it names */
        focus_to(dlg, GetNextDlgTabItem(dlg, found, 0));
    } else {
        focus_to(dlg, found);
        if (code & DLGC_BUTTON) {
            (void)SendMessageW(found, BM_CLICK, 0, 0);
        }
    }
    return 1;
}

static void command(uint64_t dlg, int32_t id) {
    const uint64_t ctl = GetDlgItem(dlg, id);

    if (!ctl || IsWindowEnabled(ctl)) {
        (void)SendMessageW(dlg, WM_COMMAND, (uint32_t)id & 0xFFFFu, (int64_t)ctl);
    }
}

/* Is the key the dialog's, and not the control's? */
static int key_is_ours(uint64_t dlg, umsg_t *m, uint32_t code) {
    uint64_t to, id;
    int back = 0;

    switch (m->wp) {
    case 0x09:
        if (code & DLGC_WANTTAB) {
            return 0;
        }
        (void)SendMessageW(dlg, WM_NEXTDLGCTL, GetKeyState(0x10) < 0, 0);
        return 1;
    case 0x25: case 0x26:
        back = 1;
        __attribute__((fallthrough));
    case 0x27: case 0x28:
        if (code & DLGC_WANTARROWS) {
            return 0;
        }
        to = m->wnd;
        for (uint32_t n = 0; n < MANY; n++) {
            to = GetNextDlgGroupItem(dlg, to, back);
            if (to == m->wnd || !(code_of(to, 0) & DLGC_STATIC)) {
                break;
            }
        }
        if (to != m->wnd) {
            focus_to(dlg, to);
            if ((code_of(to, 0) & DLGC_RADIOBUTTON) && (style_of(to) & 0xFu) == 9u) {
                (void)SendMessageW(to, BM_CLICK, 0, 0);
            }
        }
        return 1;
    case 0x1B: case 0x03:
        command(dlg, IDCANCEL);
        return 1;
    case 0x0D:
        if (code & (DLGC_DEFPUSHBUTTON | DLGC_UNDEFPUSHBUTTON)) {
            command(dlg, GetDlgCtrlID(m->wnd));
            return 1;
        }
        id = (uint64_t)SendMessageW(dlg, DM_GETDEFID, 0, 0);
        command(dlg, id >> 16 == DC_HASDEFID ? (int32_t)(id & 0xFFFFu) : IDOK);
        return 1;
    default:
        return 0;
    }
}

static ubool_t dialog_message(uint64_t dlg, umsg_t *m, int wide) {
    if (!m || !dlg || (m->wnd != dlg && !IsChild(dlg, m->wnd))) {
        return 0;
    }
    if (m->msg == WM_KEYDOWN || m->msg == WM_CHAR || m->msg == WM_SYSCHAR) {
        const uint32_t code = code_of(m->wnd, m);

        if (m->msg == WM_KEYDOWN && !(code & DLGC_WANTMESSAGE) && key_is_ours(dlg, m, code)) {
            return 1;
        }
        /* A letter alone goes to a control only where none takes letters. */
        if ((m->msg == WM_SYSCHAR || (m->msg == WM_CHAR && !(code & (DLGC_WANTCHARS | DLGC_WANTMESSAGE)))) &&
            go_to_letter(dlg, (uint32_t)m->wp)) {
            return 1;
        }
    }
    (void)TranslateMessage(m);
    (void)(wide ? DispatchMessageW(m) : DispatchMessageA(m));
    return 1;
}

ubool_t IsDialogMessageA(uint64_t dlg, umsg_t *m) { return dialog_message(dlg, m, 0); }
ubool_t IsDialogMessageW(uint64_t dlg, umsg_t *m) { return dialog_message(dlg, m, 1); }

/* ---- the dialog's own window --------------------------------------------------------------- */

static void forget(uint64_t wnd) {
    dlg_t **at = &g_dlgs, *d;

    uh_lock();
    while ((d = *at) != 0 && d->wnd != wnd) {
        at = &d->next;
    }
    if (d) {
        *at = d->next;
    }
    uh_unlock();
    if (d && d->font) {
        (void)DeleteObject(d->font);
    }
    uh_free(d);
}

static void keep_focus(uint64_t wnd, uint64_t ctl) {
    dlg_t *d;

    uh_lock();
    d = dlg_look(wnd);
    if (d) {
        d->focus = ctl;
    }
    uh_unlock();
}

static void focus_back(uint64_t wnd) {
    const uint64_t was = dlg_of(wnd).focus, now = GetFocus();

    if (now && now != wnd && IsChild(wnd, now)) {
        return;
    }
    if (was && IsChild(wnd, was) && usable(was)) {
        (void)SetFocus(was);
    } else {
        was ? keep_focus(wnd, 0) : (void)0;
        focus_to(wnd, GetNextDlgTabItem(wnd, 0, 0));
    }
}

static int64_t dialog_default(uint64_t wnd, uint32_t msg, uint64_t wp, int64_t lp) {
    dlg_t *d;
    uint64_t v;
    urect_t r;

    switch (msg) {
    case WM_ERASEBKGND:
        v = (uint64_t)SendMessageW(wnd, WM_CTLCOLORDLG, wp, (int64_t)wnd);
        return v && GetClientRect(wnd, &r) && FillRect(wp, &r, v);
    case WM_NCDESTROY:
        forget(wnd);
        return DefWindowProcW(wnd, msg, wp, lp);
    case WM_ACTIVATE:
        if (wp & 0xFFFFu) {
            focus_back(wnd);
        } else {
            v = GetFocus();
            if (v && IsChild(wnd, v)) {
                keep_focus(wnd, v);
            }
        }
        return 0;
    case WM_SETFOCUS:
        focus_back(wnd);
        return 0;
    case WM_CLOSE:                   /* as if Cancel, where it may be pressed */
        v = GetDlgItem(wnd, IDCANCEL);
        if (!v || IsWindowEnabled(v)) {
            (void)PostMessageW(wnd, WM_COMMAND, IDCANCEL, (int64_t)v);
        }
        return 0;
    case DM_SETDEFID:
        uh_lock();
        d = dlg_look(wnd);
        if (d) {
            d->def_id = (uint16_t)wp;
        }
        uh_unlock();
        show_default(wnd, GetFocus());
        return 1;
    case DM_GETDEFID:
        v = dlg_of(wnd).def_id;
        return v ? (int64_t)(v | (uint64_t)DC_HASDEFID << 16) : 0;
    case WM_NEXTDLGCTL:
        focus_to(wnd, (lp & 0xFFFF) ? wp : GetNextDlgTabItem(wnd, GetFocus(), wp != 0u));
        return 0;
    default:
        return DefWindowProcW(wnd, msg, wp, lp);
    }
}

/* The program's procedure first. Most of what it answers is only whether it did; what the
 * message itself is to return it puts in the window. */
int64_t DefDlgProcW(uint64_t wnd, uint32_t msg, uint64_t wp, int64_t lp) {
    const dlgproc_t fn = (dlgproc_t)(uintptr_t)GetWindowLongPtrW(wnd, DWLP_DLGPROC);
    int64_t did = 0;

    (void)SetWindowLongPtrW(wnd, DWLP_MSGRESULT, 0);
    if (fn) {
        did = fn(wnd, msg, wp, lp);
        if (!IsWindow(wnd)) {
            return 0;
        }
    }
    if (did) {
        switch (msg) {
        case WM_INITDIALOG: case 0x37u: case 0x39u: case 0x2Eu: case 0x2Fu:   /* and what compares and looks up */
        case WM_CTLCOLORMSGBOX: case WM_CTLCOLOREDIT: case WM_CTLCOLORLISTBOX: case WM_CTLCOLORBTN:
        case WM_CTLCOLORDLG: case WM_CTLCOLORDLG + 1u: case WM_CTLCOLORSTATIC:
            return did;
        case WM_NCDESTROY:
            break;
        default:
            return GetWindowLongPtrW(wnd, DWLP_MSGRESULT);
        }
    }
    return dialog_default(wnd, msg, wp, lp);
}
int64_t DefDlgProcA(uint64_t w, uint32_t m, uint64_t wp, int64_t lp) { return DefDlgProcW(w, m, wp, lp); }

/* ---- out of a template ----------------------------------------------------------------------- */

typedef struct {
    const uint16_t *p;
    int ex;
} read_t;

typedef struct {
    uint32_t style, ex, id;
    int32_t x, y, cx, cy;
    const wch *cls, *title;
} item_t;

static uint32_t word(read_t *t) { return *t->p++; }
static uint32_t dword(read_t *t) {
    const uint32_t low = word(t);

    return low | word(t) << 16;
}
static void align(read_t *t) { t->p = (const uint16_t *)(((uintptr_t)t->p + 3u) & ~(uintptr_t)3u); }

/* A name, or 0xFFFF and a number; an empty one is null. */
static const wch *name(read_t *t) {
    const wch *s = t->p;

    if (*s == 0xFFFFu) {
        t->p += 2;
        return (const wch *)(uintptr_t)s[1];
    }
    while (*t->p++) {
    }
    return *s ? s : 0;
}

static void box(read_t *t, item_t *i) {
    i->x = (int16_t)word(t);
    i->y = (int16_t)word(t);
    i->cx = (int16_t)word(t);
    i->cy = (int16_t)word(t);
}

static void read_item(read_t *t, item_t *i) {
    align(t);
    if (t->ex) {
        (void)dword(t);              /* of help */
        i->ex = dword(t);
        i->style = dword(t);
    } else {
        i->style = dword(t);
        i->ex = dword(t);
    }
    box(t, i);
    i->id = t->ex ? dword(t) : word(t);
    i->cls = name(t);
    i->title = name(t);
}

static int32_t scale(int32_t v, int32_t by, int32_t of) { return (v * by + (v < 0 ? -of / 2 : of / 2)) / of; }

/* What a character of a font is on the average, as Windows works it out. */
static void units_of(uint64_t font, int32_t *bx, int32_t *by) {
    static const wch letters[] = u"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";
    const uint64_t dc = GetDC(0), was = font ? SelectObject(dc, font) : 0u;
    upoint_t size = {416, 16};

    (void)GetTextExtentPoint32W(dc, letters, 52, &size);
    *bx = (size.x / 26 + 1) / 2;
    *by = size.y;
    if (was) {
        (void)SelectObject(dc, was);
    }
    (void)ReleaseDC(0, dc);
}

static ubool_t add_controls(uint64_t wnd, read_t *t, uint32_t count, uint64_t inst, const dlg_t *d) {
    static const wch *const known[6] = {u"Button", u"Edit", u"Static", u"ListBox", u"ScrollBar", u"ComboBox"};

    while (count-- > 0u) {
        item_t i;
        uint64_t c;
        uint32_t extra;
        const void *more;

        read_item(t, &i);
        extra = *t->p;
        more = extra ? t->p : 0;
        t->p += 1u + (extra + 1u) / 2u;
        if ((uintptr_t)i.cls >= 0x80u && (uintptr_t)i.cls <= 0x85u) {
            i.cls = known[(uintptr_t)i.cls - 0x80u];
        }
        i.title = (uintptr_t)i.title < 0x10000u ? 0 : i.title;
        c = i.cls ? CreateWindowExW(i.ex | WS_EX_NOPARENTNOTIFY, i.cls, i.title, i.style | WS_CHILD, scale(i.x, d->bx, 4),
                                    scale(i.y, d->by, 8), scale(i.cx, d->bx, 4), scale(i.cy, d->by, 8), wnd, i.id, inst,
                                    (void *)(uintptr_t)more) : 0u;
        if (!c) {
            return 0;                /* a control nobody knows: no dialog, as Windows */
        }
        if (d->font) {
            (void)SendMessageW(c, WM_SETFONT, d->font, 0);
        }
        if (code_of(c, 0) & DLGC_DEFPUSHBUTTON) {
            dlg_t *k;

            uh_lock();
            k = dlg_look(wnd);
            if (k) {
                k->def_id = (uint16_t)i.id;
            }
            uh_unlock();
        }
    }
    return 1;
}

static uint64_t make_dialog(uint64_t inst, const void *from, uint64_t owner, dlgproc_t fn, int64_t param, int modal) {
    read_t t = {.p = from};
    item_t w = {0};
    dlg_t *d;
    const wch *cls, *menu;
    uint64_t wnd, first, bar;
    uint32_t count, show;
    urect_t r;

    if (!from) {
        return 0;
    }
    d = uh_alloc(sizeof(*d));
    if (!d) {
        return 0;
    }
    t.ex = t.p[0] == 1u && t.p[1] == 0xFFFFu;
    if (t.ex) {
        t.p += 4;                    /* its version, its mark and the number of its help */
        w.ex = dword(&t);
        w.style = dword(&t);
    } else {
        w.style = dword(&t);
        w.ex = dword(&t);
    }
    count = word(&t);
    box(&t, &w);
    menu = name(&t);
    cls = name(&t);
    w.title = name(&t);
    if (w.style & DS_SETFONT) {
        const int32_t points = (int16_t)word(&t);
        const uint32_t weight = t.ex ? word(&t) : 400u, kind = t.ex ? word(&t) : 0u;
        const wch *face = name(&t);

        d->font = CreateFontW(-scale(points, 96, 72), 0, 0, 0, (int32_t)weight, kind & 1u, 0, 0, t.ex ? kind >> 8 : 1u, 0, 0, 0, 0, face);
    }
    units_of(d->font, &d->bx, &d->by);
    show = modal || (w.style & WS_VISIBLE);
    w.style &= ~WS_VISIBLE;
    w.ex |= (w.style & DS_MODALFRAME) ? WS_EX_DLGMODALFRAME : 0u;
    w.ex |= (w.style & DS_CONTROL) ? WS_EX_CONTROLPARENT : 0u;
    if (!(w.style & WS_CHILD)) {
        w.style |= WS_POPUP;
    }
    r = (urect_t){0, 0, scale(w.cx, d->bx, 4), scale(w.cy, d->by, 8)};
    (void)AdjustWindowRectEx(&r, w.style, menu != 0, w.ex);
    r.right -= r.left;
    r.bottom -= r.top;
    w.x = scale(w.x, d->bx, 4);
    w.y = scale(w.y, d->by, 8);
    if (!(w.style & WS_CHILD)) {     /* from its owner's corner, unless it says otherwise */
        if (w.style & DS_CENTER) {
            w.x = (user_screen().x - r.right) / 2;
            w.y = (user_screen().y - r.bottom) / 2;
        } else if (owner && !(w.style & DS_ABSALIGN)) {
            upoint_t at = {w.x, w.y};

            (void)MapWindowPoints(owner, 0, &at, 1);
            w.x = at.x;
            w.y = at.y;
        }
    }
    bar = menu ? uh_menu_load(inst, (uint64_t)(uintptr_t)menu, 1) : 0u;
    wnd = CreateWindowExW(w.ex, cls ? cls : (const wch *)32770, w.title, w.style, w.x, w.y, r.right, r.bottom, owner, bar, inst, 0);
    if (!wnd) {
        if (bar) {
            uh_menu_gone(bar);       /* nobody's yet; one that went with a window is not found */
        }
        if (d->font) {
            (void)DeleteObject(d->font);
        }
        uh_free(d);
        return 0;
    }
    d->wnd = wnd;
    uh_lock();
    d->next = g_dlgs;
    g_dlgs = d;
    uh_unlock();
    (void)SetWindowLongPtrW(wnd, DWLP_DLGPROC, (int64_t)(uintptr_t)fn);
    if (d->font && fn) {
        (void)SendMessageW(wnd, WM_SETFONT, d->font, 0);
    }
    {
        const dlg_t now = dlg_of(wnd);

        if (!add_controls(wnd, &t, count, inst, &now)) {
            (void)DestroyWindow(wnd);
            return 0;
        }
    }
    first = GetNextDlgTabItem(wnd, 0, 0);
    if (!fn || SendMessageW(wnd, WM_INITDIALOG, first, param)) {
        if (IsWindow(wnd) && !dlg_of(wnd).ended && !(w.style & DS_CONTROL)) {
            first = GetNextDlgTabItem(wnd, 0, 0);   /* what may have it has changed meanwhile */
            first ? focus_to(wnd, first) : (void)SetFocus(wnd);
        }
    }
    if (show && !dlg_of(wnd).ended) {
        (void)ShowWindow(wnd, 5);
        (void)UpdateWindow(wnd);
    }
    return IsWindow(wnd) ? wnd : 0u;
}

uint64_t CreateDialogIndirectParamW(uint64_t inst, const void *t, uint64_t owner, dlgproc_t fn, int64_t lp) {
    return make_dialog(inst, t, owner, fn, lp, 0);
}
uint64_t CreateDialogIndirectParamA(uint64_t inst, const void *t, uint64_t owner, dlgproc_t fn, int64_t lp) {
    return make_dialog(inst, t, owner, fn, lp, 0);
}

static const void *in_image(uint64_t inst, const void *which, int wide) {
    const void *t = uh_resource(inst, RT_DIALOG, which, wide);

    if (!t) {
        uh_error(ERROR_RESOURCE_NAME_NOT_FOUND);
    }
    return t;
}

uint64_t CreateDialogParamW(uint64_t inst, const wch *t, uint64_t owner, dlgproc_t fn, int64_t lp) {
    return make_dialog(inst, in_image(inst, t, 1), owner, fn, lp, 0);
}
uint64_t CreateDialogParamA(uint64_t inst, const char *t, uint64_t owner, dlgproc_t fn, int64_t lp) {
    return make_dialog(inst, in_image(inst, t, 0), owner, fn, lp, 0);
}

ubool_t EndDialog(uint64_t wnd, int64_t result) {
    dlg_t *d;

    uh_lock();
    d = dlg_look(wnd);
    if (d) {
        d->ended = 1;
        d->result = result;
    }
    uh_unlock();
    if (!d) {
        uh_error(UERR_INVALID_WINDOW);
        return 0;
    }
    (void)PostMessageW(wnd, WM_NULL, 0, 0);   /* for a loop that waits */
    return 1;
}

static int64_t run_dialog(uint64_t inst, const void *t, uint64_t owner, dlgproc_t fn, int64_t param) {
    uint64_t wnd;
    int64_t result;
    dlg_t d;
    umsg_t m;
    int held;

    if (!t) {
        return -1;
    }
    if (owner && !IsWindow(owner)) {
        uh_error(UERR_INVALID_WINDOW);
        return 0;
    }
    owner = owner ? GetAncestor(owner, 2) : 0u;
    held = owner && !EnableWindow(owner, 0);   /* as it was before, afterwards */
    wnd = make_dialog(inst, t, owner, fn, param, 1);
    result = wnd ? 0 : -1;
    while (wnd) {
        d = dlg_of(wnd);
        result = d.result;
        if (d.ended) {
            break;
        }
        if (GetMessageW(&m, 0, 0, 0) <= 0) {
            PostQuitMessage((int32_t)m.wp);   /* the program's own loop is to hear it too */
            break;
        }
        if (!dialog_message(wnd, &m, 1)) {
            (void)TranslateMessage(&m);
            (void)DispatchMessageW(&m);
        }
    }
    if (held) {
        (void)EnableWindow(owner, 1);
    }
    if (wnd && IsWindow(wnd)) {
        const int front = GetActiveWindow() == wnd;

        (void)ShowWindow(wnd, 0);
        if (front && owner) {
            (void)SetActiveWindow(owner);
        }
        (void)DestroyWindow(wnd);
    }
    return result;
}

int64_t DialogBoxIndirectParamW(uint64_t inst, const void *t, uint64_t owner, dlgproc_t fn, int64_t lp) {
    return run_dialog(inst, t, owner, fn, lp);
}
int64_t DialogBoxIndirectParamA(uint64_t inst, const void *t, uint64_t owner, dlgproc_t fn, int64_t lp) {
    return run_dialog(inst, t, owner, fn, lp);
}
int64_t DialogBoxParamW(uint64_t inst, const wch *t, uint64_t owner, dlgproc_t fn, int64_t lp) {
    return run_dialog(inst, in_image(inst, t, 1), owner, fn, lp);
}
int64_t DialogBoxParamA(uint64_t inst, const char *t, uint64_t owner, dlgproc_t fn, int64_t lp) {
    return run_dialog(inst, in_image(inst, t, 0), owner, fn, lp);
}

/* ---- a program's short ways --------------------------------------------------------------------- */

uint32_t GetDialogBaseUnits(void) { return 16u << 16 | 8u; }

ubool_t MapDialogRect(uint64_t wnd, urect_t *r) {
    const dlg_t d = dlg_of(wnd);

    if (d.wnd != wnd || !r) {
        return 0;
    }
    *r = (urect_t){scale(r->left, d.bx, 4), scale(r->top, d.by, 8), scale(r->right, d.bx, 4), scale(r->bottom, d.by, 8)};
    return 1;
}

int64_t SendDlgItemMessageW(uint64_t wnd, int32_t id, uint32_t msg, uint64_t wp, int64_t lp) {
    const uint64_t c = GetDlgItem(wnd, id);

    return c ? SendMessageW(c, msg, wp, lp) : 0;
}
int64_t SendDlgItemMessageA(uint64_t wnd, int32_t id, uint32_t msg, uint64_t wp, int64_t lp) {
    const uint64_t c = GetDlgItem(wnd, id);

    return c ? SendMessageA(c, msg, wp, lp) : 0;
}
ubool_t SetDlgItemTextW(uint64_t wnd, int32_t id, const wch *s) { return SetWindowTextW(GetDlgItem(wnd, id), s); }
ubool_t SetDlgItemTextA(uint64_t wnd, int32_t id, const char *s) { return SetWindowTextA(GetDlgItem(wnd, id), s); }

/* Nothing to read is an empty text, not what the buffer had. */
uint32_t GetDlgItemTextW(uint64_t wnd, int32_t id, wch *s, int32_t cap) {
    if (s && cap > 0) {
        s[0] = 0;
    }
    return (uint32_t)GetWindowTextW(GetDlgItem(wnd, id), s, cap);
}
uint32_t GetDlgItemTextA(uint64_t wnd, int32_t id, char *s, int32_t cap) {
    if (s && cap > 0) {
        s[0] = 0;
    }
    return (uint32_t)GetWindowTextA(GetDlgItem(wnd, id), s, cap);
}

ubool_t SetDlgItemInt(uint64_t wnd, int32_t id, uint32_t v, ubool_t sign) {
    wch s[12];
    uint32_t i = 11u;
    const int minus = sign && (int32_t)v < 0;

    v = minus ? 0u - v : v;
    s[i] = 0;
    do {
        s[--i] = (wch)('0' + v % 10u);
        v /= 10u;
    } while (v);
    if (minus) {
        s[--i] = '-';
    }
    return SetDlgItemTextW(wnd, id, s + i);
}

uint32_t GetDlgItemInt(uint64_t wnd, int32_t id, ubool_t *good, ubool_t sign) {
    wch s[32];
    uint32_t i = 0, digits = 0;
    uint64_t v = 0;
    int minus = 0, ok;

    (void)GetDlgItemTextW(wnd, id, s, 32);
    while (s[i] == ' ' || s[i] == '\t') {
        i++;
    }
    if (sign && (s[i] == '-' || s[i] == '+')) {
        minus = s[i++] == '-';
    }
    for (; s[i] >= '0' && s[i] <= '9' && v <= 0xFFFFFFFFu; i++, digits++) {
        v = v * 10u + (uint32_t)(s[i] - '0');
    }
    ok = digits && !s[i] && v <= (sign ? 0x7FFFFFFFull + (uint64_t)minus : 0xFFFFFFFFull);
    if (good) {
        *good = ok;
    }
    return !ok ? 0u : minus ? 0u - (uint32_t)v : (uint32_t)v;
}

ubool_t CheckDlgButton(uint64_t wnd, int32_t id, uint32_t check) {
    const uint64_t c = GetDlgItem(wnd, id);

    (void)SendMessageW(c, BM_SETCHECK, check, 0);
    return c != 0u;
}
uint32_t IsDlgButtonChecked(uint64_t wnd, int32_t id) { return (uint32_t)SendDlgItemMessageW(wnd, id, BM_GETCHECK, 0, 0); }

ubool_t CheckRadioButton(uint64_t wnd, int32_t first, int32_t last, int32_t which) {
    for (uint64_t c = GetWindow(wnd, GW_CHILD); c; c = GetWindow(c, GW_HWNDNEXT)) {
        const int32_t id = GetDlgCtrlID(c);

        if (id >= first && id <= last) {
            (void)SendMessageW(c, BM_SETCHECK, id == which, 0);
        }
    }
    return 1;
}

/* ---- MessageBox ------------------------------------------------------------------------------- */

typedef struct {
    const wch *text, *title;
    uint32_t type;
} says_t;

#define ROOM     16                  /* around and between, in pixels */
#define BUTTON_W 88
#define BUTTON_H 26
#define ICON_ID  0x7000
#define TEXT_ID  0xFFFF

static const struct { uint8_t id; const wch *name; } g_answers[] = {
    {1, u"OK"}, {2, u"Cancel"}, {3, u"&Abort"}, {4, u"&Retry"}, {5, u"&Ignore"}, {6, u"&Yes"}, {7, u"&No"},
    {10, u"&Try Again"}, {11, u"&Continue"}, {9, u"Help"}};
static const uint8_t g_sets[7][3] = {{1}, {1, 2}, {3, 4, 5}, {6, 7, 2}, {6, 7}, {4, 2}, {2, 10, 11}};

/* Four signs, each a colour and a letter: pictures come out of an image in step 5. */
static void draw_sign(const udrawitem_t *d, uint32_t type) {
    static const uint32_t colour[5] = {0, 0x2311E8u, 0xD77800u, 0x00B9FFu, 0xD77800u};
    static const wch letter[5] = {0, 'x', '?', '!', 'i'};
    const uint32_t k = type >> 4 & 0xFu;
    const uint64_t brush = CreateSolidBrush(colour[k]), pen = CreatePen(0, 1, colour[k]);
    const uint64_t was_brush = SelectObject(d->dc, brush), was_pen = SelectObject(d->dc, pen);
    urect_t r = d->r;

    (void)FillRect(d->dc, &r, 5u + 1u);
    (void)Ellipse(d->dc, r.left, r.top, r.right, r.bottom);
    (void)SetBkMode(d->dc, 1);
    (void)SetTextColor(d->dc, k == 3u ? 0u : 0xFFFFFFu);
    (void)DrawTextW(d->dc, &letter[k], 1, &r, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    (void)SelectObject(d->dc, was_brush);
    (void)SelectObject(d->dc, was_pen);
    (void)DeleteObject(brush);
    (void)DeleteObject(pen);
}

static uint32_t sign_of(uint32_t type) {
    const uint32_t k = type >> 4 & 0xFu;

    return k >= 1u && k <= 4u ? k : 0u;
}

/* As wide as its text, up to five eighths of the screen, and as its buttons. */
static void lay_out(uint64_t wnd, const says_t *s) {
    const uint32_t kind = (s->type & 0xFu) < 7u ? s->type & 0xFu : 0u, main = s->type >> 8 & 0xFu;
    const int32_t left = sign_of(s->type) ? 32 + ROOM : 0, most = user_screen().x * 5 / 8;
    urect_t t = {0, 0, most, 0}, r;
    const uint64_t dc = GetDC(wnd);
    int32_t n = 0, w, h, x;

    (void)DrawTextW(dc, s->text, -1, &t, DT_CALCRECT | DT_WORDBREAK | DT_EXPANDTABS | DT_NOPREFIX);
    (void)ReleaseDC(wnd, dc);
    while (n < 3 && g_sets[kind][n]) {
        n++;
    }
    w = left + t.right + 2 * ROOM;
    x = n * BUTTON_W + (n - 1) * 8 + 2 * ROOM;
    w = w > x ? w : x;
    h = t.bottom > 32 || !left ? t.bottom : 32;
    r = (urect_t){0, 0, w, h + 4 * ROOM + BUTTON_H};
    if (left) {
        (void)CreateWindowExW(0, u"Static", 0, WS_CHILD | WS_VISIBLE | 0xDu, ROOM, ROOM, 32, 32, wnd, ICON_ID, 0, 0);
    }
    (void)CreateWindowExW(0, u"Static", s->text, WS_CHILD | WS_VISIBLE | 0x80u, ROOM + left, ROOM + (h - t.bottom) / 2,
                          t.right, t.bottom, wnd, TEXT_ID, 0, 0);
    x = w - x + ROOM;
    for (int32_t i = 0; i < n; i++, x += BUTTON_W + 8) {
        const uint32_t id = g_sets[kind][i], is_main = (uint32_t)i == ((int32_t)main < n ? main : 0u);
        const wch *label = 0;

        for (uint32_t k = 0; k < sizeof(g_answers) / sizeof(g_answers[0]); k++) {
            label = g_answers[k].id == id ? g_answers[k].name : label;
        }
        (void)CreateWindowExW(0, u"Button", label, WS_CHILD | WS_VISIBLE | WS_TABSTOP | (i ? 0u : WS_GROUP) | is_main, x,
                              r.bottom - ROOM - BUTTON_H, BUTTON_W, BUTTON_H, wnd, id, 0, 0);
        if (is_main) {
            (void)SendMessageW(wnd, DM_SETDEFID, id, 0);
            focus_to(wnd, GetDlgItem(wnd, (int32_t)id));
        }
    }
    (void)AdjustWindowRectEx(&r, style_of(wnd), 0, (uint32_t)GetWindowLongPtrW(wnd, GWL_EXSTYLE));
    w = r.right - r.left;
    h = r.bottom - r.top;
    (void)SetWindowPos(wnd, 0, (user_screen().x - w) / 2, (user_screen().y - h) / 2, w, h, 4u | SWP_NOACTIVATE);
    (void)SetWindowTextW(wnd, s->title ? s->title : u"Error");
}

static int64_t message_proc(uint64_t wnd, uint32_t msg, uint64_t wp, int64_t lp) {
    const uint32_t type = (uint32_t)GetWindowLongPtrW(wnd, 16);   /* DWLP_USER */
    const uint32_t id = (uint32_t)wp & 0xFFFFu;

    switch (msg) {
    case WM_INITDIALOG:
        (void)SetWindowLongPtrW(wnd, 16, ((const says_t *)(intptr_t)lp)->type);
        lay_out(wnd, (const says_t *)(intptr_t)lp);
        return 0;                    /* it has put the focus itself */
    case WM_CTLCOLORDLG:
    case WM_CTLCOLORSTATIC:
        (void)SetBkColor(wp, GetSysColor(5));
        return (int64_t)GetSysColorBrush(5);
    case WM_DRAWITEM:
        draw_sign((const udrawitem_t *)(intptr_t)lp, type);
        return 1;
    case WM_COMMAND:
        if (GetDlgItem(wnd, (int32_t)id)) {
            (void)EndDialog(wnd, id);
        } else if (id == IDCANCEL && (type & 0xFu) == 0u) {
            (void)EndDialog(wnd, IDOK);   /* one button is what Escape says too */
        }
        return 1;
    default:
        return 0;
    }
}

int32_t MessageBoxExW(uint64_t owner, const wch *text, const wch *title, uint32_t type, uint16_t lang) {
    /* A dialog of no size and no controls; what it says decides both. */
    static const uint16_t empty[16] __attribute__((aligned(4))) = {DS_MODALFRAME, 0x80C8u, 0, 0, 0};
    const says_t s = {text ? text : u"", title, type};
    int64_t r;

    (void)lang;
    if (!us_start()) {               /* nobody could answer, and it would wait for ever */
        uh_say(title ? title : u"Error", s.text);
        return 0;
    }
    r = run_dialog(0, empty, owner, message_proc, (int64_t)(intptr_t)&s);
    return r < 0 ? 0 : (int32_t)r;
}

static wch *widened(const char *s) {
    uint32_t n = 0;
    wch *w;

    while (s && s[n]) {
        n++;
    }
    w = s ? uh_alloc(((size_t)n + 1u) * sizeof(wch)) : 0;
    for (uint32_t i = 0; w && i < n; i++) {
        w[i] = user_wide(s[i]);
    }
    return w;
}

int32_t MessageBoxExA(uint64_t owner, const char *text, const char *title, uint32_t type, uint16_t lang) {
    wch *t = widened(text), *h = widened(title);
    const int32_t r = MessageBoxExW(owner, t, h, type, lang);

    uh_free(t);
    uh_free(h);
    return r;
}

int32_t MessageBoxW(uint64_t w, const wch *t, const wch *h, uint32_t type) { return MessageBoxExW(w, t, h, type, 0); }
int32_t MessageBoxA(uint64_t w, const char *t, const char *h, uint32_t type) { return MessageBoxExA(w, t, h, type, 0); }
ubool_t MessageBeep(uint32_t type) { (void)type; return 1; }   /* there is no sound */
