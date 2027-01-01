/* SPDX-License-Identifier: GPL-3.0-or-later */
/* A list one chooses from (docs/abi/windows.md W9 step 4): of texts or of things the program
 * draws, in one column or several, with one chosen or many. */

#include "vibeos_user32.h"

extern ubool_t TextOutW(uint64_t dc, int32_t x, int32_t y, const wch *s, int32_t n);
extern int32_t IntersectClipRect(uint64_t dc, int32_t l, int32_t t, int32_t r, int32_t b);

#define LBS_NOTIFY            0x0001u
#define LBS_SORT              0x0002u
#define LBS_NOREDRAW          0x0004u
#define LBS_MULTIPLESEL       0x0008u
#define LBS_OWNERDRAWVARIABLE 0x0020u
#define LBS_USETABSTOPS       0x0080u
#define LBS_NOINTEGRALHEIGHT  0x0100u
#define LBS_MULTICOLUMN       0x0200u
#define LBS_WANTKEYBOARDINPUT 0x0400u
#define LBS_EXTENDEDSEL       0x0800u
#define LBS_DISABLENOSCROLL   0x1000u
#define LBS_NODATA            0x2000u
#define LBS_NOSEL             0x4000u

#define LBN_ERRSPACE  0xFFFEu
#define LBN_SELCHANGE 1u
#define LBN_DBLCLK    2u
#define LBN_SETFOCUS  4u
#define LBN_KILLFOCUS 5u

#define LB_ERR      (-1)
#define LB_ERRSPACE (-2)


typedef struct {
    wch *s;                          /* null where the program keeps what it is */
    uint64_t data;
    int32_t high;                    /* where each has its own */
    uint8_t chosen;
} row_t;

typedef struct {
    uint64_t wnd, font;
    uint64_t combo;                  /* whose list it is, when it is one's */
    row_t *row;
    int32_t n, cap;
    int32_t sel, at, anchor;         /* the one chosen; where the keyboard is; where a range begins */
    int32_t top, left, wide, column; /* scrolled: rows, or whole columns; pixels */
    int32_t high, tab;
    uint32_t bars;                   /* those it was made with: a bar that is hidden loses its style */
    int32_t x, y;                    /* where the mouse was last */
    uint8_t quiet, focus, drag, busy;
} list_t;

static list_t *list_of(uint64_t wnd) { return (list_t *)(intptr_t)GetWindowLongPtrW(wnd, 0); }
static uint32_t style_of(const list_t *l) { return (uint32_t)GetWindowLongPtrW(l->wnd, GWL_STYLE); }
static int has_text(uint32_t style) { return !(style & LIST_DRAWN) || (style & LBS_HASSTRINGS); }
static int several(uint32_t style) { return (style & (LBS_MULTIPLESEL | LBS_EXTENDEDSEL)) != 0u; }
static int32_t clamp(int64_t v, int32_t lo, int32_t hi) { return v > hi ? (hi < lo ? lo : hi) : v < lo ? lo : (int32_t)v; }
static uint32_t upper(wch c) { return (uint32_t)(uintptr_t)CharUpperW((wch *)(uintptr_t)c); }

static uint64_t owner_of(const list_t *l) { return l->combo ? l->combo : GetParent(l->wnd); }

static int64_t tell(const list_t *l, uint32_t msg, uint64_t wp, const void *lp) {
    return SendMessageW(owner_of(l), msg, wp, (int64_t)(intptr_t)lp);
}

static uint32_t id_of(const list_t *l) { return (uint32_t)GetDlgCtrlID(l->wnd); }

static void notify(const list_t *l, uint32_t code) {
    if (style_of(l) & LBS_NOTIFY) {
        (void)tell(l, WM_COMMAND, (id_of(l) & 0xFFFFu) | code << 16, (const void *)(intptr_t)l->wnd);
    }
}

/* ---- where things are --------------------------------------------------------------------- */

static int32_t high_of(const list_t *l, int32_t i) {
    return (style_of(l) & LBS_OWNERDRAWVARIABLE) && i >= 0 && i < l->n ? l->row[i].high : l->high;
}

static urect_t room(const list_t *l) {
    urect_t r = {0, 0, 0, 0};

    (void)GetClientRect(l->wnd, &r);
    return r;
}

/* Rows that are seen whole in a column, one at least. */
static int32_t rows(const list_t *l) {
    const int32_t n = room(l).bottom / l->high;

    return n < 1 ? 1 : n;
}

static int32_t columns(const list_t *l) {
    const int32_t n = room(l).right / l->column;

    return n < 1 ? 1 : n;
}

/* How many are seen whole from the top one on. */
static int32_t page(const list_t *l) {
    const uint32_t style = style_of(l);
    int32_t left = room(l).bottom, n = 0;

    if (style & LBS_MULTICOLUMN) {
        return rows(l) * columns(l);
    }
    if (!(style & LBS_OWNERDRAWVARIABLE)) {
        return rows(l);
    }
    for (int32_t i = l->top; i < l->n && (left -= l->row[i].high) >= 0; i++) {
        n++;
    }
    return n < 1 ? 1 : n;
}

/* The last place the list can be scrolled to: no more is left empty than has to be. */
static int32_t last_top(const list_t *l) {
    const uint32_t style = style_of(l);
    int32_t left = room(l).bottom, i = l->n;

    if (style & LBS_MULTICOLUMN) {
        const int32_t all = (l->n + rows(l) - 1) / rows(l);

        return all > columns(l) ? (all - columns(l)) * rows(l) : 0;
    }
    while (i > 0 && (left -= high_of(l, i - 1)) >= 0) {
        i--;
    }
    return i < l->n ? i : clamp(l->n - 1, 0, l->n);
}

static urect_t rect_of(const list_t *l, int32_t i) {
    const urect_t all = room(l);
    urect_t r = {-l->left, 0, all.right, 0};

    if (style_of(l) & LBS_MULTICOLUMN) {
        const int32_t k = rows(l), d = i - l->top;
        const int32_t c = d >= 0 ? d / k : -((k - 1 - d) / k);

        r.left = c * l->column;
        r.right = r.left + l->column;
        r.top = (d - c * k) * l->high;
    } else if (style_of(l) & LBS_OWNERDRAWVARIABLE) {
        for (int32_t k = l->top; k < i; k++) {
            r.top += high_of(l, k);
        }
        for (int32_t k = i; k < l->top; k++) {
            r.top -= high_of(l, k);
        }
    } else {
        r.top = (i - l->top) * l->high;
    }
    r.bottom = r.top + high_of(l, i);
    return r;
}

/* The row at a point, or the one nearest it; `*in` says whether it is there. */
static int32_t at_point(const list_t *l, int32_t x, int32_t y, int *in) {
    const urect_t all = room(l);
    int32_t i = l->top;

    *in = x >= 0 && y >= 0 && x < all.right && y < all.bottom;
    if (style_of(l) & LBS_MULTICOLUMN) {
        const int32_t k = rows(l);

        i += (x < 0 ? -1 : x / l->column) * k + clamp(y / l->high, 0, k - 1);
    } else if (y < 0) {
        i--;
    } else if (style_of(l) & LBS_OWNERDRAWVARIABLE) {
        for (; i < l->n && y >= l->row[i].high; i++) {
            y -= l->row[i].high;
        }
    } else {
        i += y / l->high;
    }
    *in = *in && i >= 0 && i < l->n;
    return clamp(i, 0, l->n - 1);
}

/* ---- what is seen --------------------------------------------------------------------------- */

static void redraw(const list_t *l) {
    if (!l->quiet) {
        (void)InvalidateRect(l->wnd, 0, 0);
    }
}

static void bars(const list_t *l) {
    const uint32_t style = style_of(l), shown = (style & LBS_DISABLENOSCROLL) ? 8u : 0u;
    uscrollinfo_t s = {28, 7u | shown, 0, l->n - 1, (uint32_t)page(l), l->top, 0};

    if (l->quiet) {
        return;
    }
    if (style & LBS_MULTICOLUMN) {
        if (l->bars & WS_HSCROLL) {
            s.max = (l->n + rows(l) - 1) / rows(l) - 1;
            s.page = (uint32_t)columns(l);
            s.pos = l->top / rows(l);
            (void)SetScrollInfo(l->wnd, 0, &s, 1);
        }
        return;
    }
    if (l->bars & WS_VSCROLL) {
        (void)SetScrollInfo(l->wnd, 1, &s, 1);
    }
    if (l->bars & WS_HSCROLL) {
        s.max = l->wide - 1;
        s.page = (uint32_t)room(l).right;
        s.pos = l->left;
        (void)SetScrollInfo(l->wnd, 0, &s, 1);
    }
}

static void scroll_to(list_t *l, int32_t top) {
    top = clamp(top, 0, last_top(l));
    if (style_of(l) & LBS_MULTICOLUMN) {
        top -= top % rows(l);
    }
    if (top != l->top) {
        l->top = top;
        bars(l);
        redraw(l);
    }
}

static void reveal(list_t *l, int32_t i) {
    int32_t top = l->top, left = room(l).bottom;

    if (i < 0 || i >= l->n) {
        return;
    }
    if (style_of(l) & LBS_MULTICOLUMN) {
        const int32_t k = rows(l), c = i / k, now = top / k;

        scroll_to(l, (c < now ? c : c >= now + columns(l) ? c - columns(l) + 1 : now) * k);
    } else if (i < top) {
        scroll_to(l, i);
    } else if (rect_of(l, i).bottom > left) {
        for (top = i; top > 0 && (left -= high_of(l, top)) >= high_of(l, top - 1); top--) {
        }
        scroll_to(l, top);
    }
}

/* After rows came, went or changed their size. */
static void resettle(list_t *l) {
    if (!l->quiet) {
        const int32_t top = clamp(l->top, 0, last_top(l));

        l->top = (style_of(l) & LBS_MULTICOLUMN) ? top - top % rows(l) : top;
        bars(l);
        redraw(l);
    }
}

static void draw_text(const list_t *l, uint64_t dc, const wch *s, int32_t x, int32_t y) {
    const int tabs = (style_of(l) & LBS_USETABSTOPS) != 0u;
    int32_t from = 0, to = 0, at = x + 2;
    upoint_t size;

    for (;;) {
        while (s[to] && !(tabs && s[to] == '\t')) {
            to++;
        }
        (void)TextOutW(dc, at, y, s + from, to - from);
        if (!s[to]) {
            return;
        }
        (void)GetTextExtentPoint32W(dc, s + from, to - from, &size);
        at = x + 2 + ((at + size.x - x - 2) / l->tab + 1) * l->tab;
        from = ++to;
    }
}

static void paint(list_t *l, uint64_t dc) {
    const uint64_t wnd = l->wnd;
    const uint32_t style = style_of(l), off = (style & WS_DISABLED) ? 4u : 0u;
    const int saved = SaveDC(dc);
    const urect_t all = room(l);
    uint64_t brush = (uint64_t)tell(l, WM_CTLCOLORLISTBOX, dc, (const void *)(intptr_t)l->wnd);

    brush = brush ? brush : (uint64_t)DefWindowProcW(owner_of(l), WM_CTLCOLORLISTBOX, dc, (int64_t)l->wnd);
    (void)FillRect(dc, &all, brush);
    (void)IntersectClipRect(dc, 0, 0, all.right, all.bottom);
    if (l->font) {
        (void)SelectObject(dc, l->font);
    }
    for (int32_t i = l->top; i < l->n; i++) {
        const urect_t r = rect_of(l, i);
        const int chosen = several(style) ? l->row[i].chosen : i == l->sel, here = l->focus && i == l->at;

        if (r.top >= all.bottom || r.left >= all.right) {
            break;
        }
        if (style & LIST_DRAWN) {
            const int inner = SaveDC(dc);
            const udrawitem_t d = {2u, id_of(l), (uint32_t)i, 1u, (chosen ? 1u : 0u) | off | (here ? 0x10u : 0u), l->wnd, dc, r, l->row[i].data};

            (void)SetTextColor(dc, GetSysColor(chosen ? 14 : 8));
            (void)SetBkColor(dc, GetSysColor(chosen ? 13 : 5));
            (void)tell(l, WM_DRAWITEM, d.id, &d);
            (void)RestoreDC(dc, inner);
            if (!IsWindow(wnd)) {
                break;               /* who draws may take the list away */
            }
            continue;
        }
        (void)SetBkMode(dc, 1);
        if (chosen) {
            (void)FillRect(dc, &r, GetSysColorBrush(13));
        }
        if (l->row[i].s) {
            const uint32_t was = SetTextColor(dc, GetSysColor(off ? 17 : 14));

            if (!chosen && !off) {
                (void)SetTextColor(dc, was);
            }
            draw_text(l, dc, l->row[i].s, r.left, r.top);
            (void)SetTextColor(dc, was);
        }
        if (here) {
            (void)DrawFocusRect(dc, &r);
        }
    }
    (void)RestoreDC(dc, saved);
}

/* ---- its rows --------------------------------------------------------------------------------- */

static wch *copy_of(const wch *s) {
    uint32_t n = 0;
    wch *t;

    while (s && s[n]) {
        n++;
    }
    t = uh_alloc((n + 1u) * sizeof(wch));
    for (uint32_t i = 0; t && i < n; i++) {
        t[i] = s[i];                 /* and the zero is there */
    }
    return t;
}

static int compare(const wch *a, const wch *b) {
    for (; *a && upper(*a) == upper(*b); a++, b++) {
    }
    return (int)upper(*a) - (int)upper(*b);
}

/* What is asked about is not in the list yet, which a program is told with -1. */
static int32_t place_for(const list_t *l, const wch *s, uint64_t data) {
    int32_t lo = 0, hi = l->n;

    while (lo < hi) {
        const int32_t mid = (lo + hi) / 2;
        int64_t c;

        if (has_text(style_of(l))) {
            c = compare(s, l->row[mid].s);
        } else {
            const ucompare_t q = {2u, id_of(l), l->wnd, 0xFFFFFFFFu, data, (uint32_t)mid, l->row[mid].data, 0x409u};

            c = tell(l, 0x39u, q.id, &q);
            if (mid >= l->n) {
                return l->n;
            }
        }
        if (c < 0) {
            hi = mid;
        } else {
            lo = mid + 1;
        }
    }
    return lo;
}

static int64_t full(const list_t *l) {
    notify(l, LBN_ERRSPACE);
    return LB_ERRSPACE;
}

static int make_room(list_t *l, int32_t n) {
    row_t *more;
    int32_t cap = l->cap ? l->cap : 16;

    if (n <= l->cap) {
        return 1;
    }
    while (cap < n) {
        cap = cap < 0x1000000 ? cap * 2 : n;
    }
    more = uh_alloc((size_t)cap * sizeof(*more));
    if (!more) {
        return 0;
    }
    for (int32_t i = 0; i < l->n; i++) {
        more[i] = l->row[i];
    }
    uh_free(l->row);
    l->row = more;
    l->cap = cap;
    return 1;
}

static int64_t insert(list_t *l, int32_t i, const wch *given) {
    const uint32_t style = style_of(l);
    const int texts = has_text(style);
    row_t r = {.data = texts ? 0u : (uint64_t)(uintptr_t)given, .high = l->high};

    if (i < 0 || i > l->n || (style & LBS_NODATA)) {
        return LB_ERR;
    }
    r.s = texts ? copy_of(given) : 0;
    if ((texts && !r.s) || !make_room(l, l->n + 1)) {
        uh_free(r.s);
        return full(l);
    }
    for (int32_t k = l->n++; k > i; k--) {
        l->row[k] = l->row[k - 1];
    }
    l->row[i] = r;
    l->sel += l->sel >= i;
    l->at += l->at >= i && l->n > 1;
    l->anchor += l->anchor >= i;
    if (style & LBS_OWNERDRAWVARIABLE) {
        umeasure_t m = {2u, id_of(l), (uint32_t)i, 0, (uint32_t)l->high, texts ? (uint64_t)(uintptr_t)r.s : r.data};

        (void)tell(l, 0x2Cu, m.id, &m);
        if (i < l->n) {
            l->row[i].high = clamp(m.height, 1, 0xFFFF);
        }
    }
    resettle(l);
    return i;
}

static void drop(list_t *l, int32_t i) {
    const udelete_t d = {2u, id_of(l), (uint32_t)i, l->wnd, l->row[i].data};

    if (((style_of(l) & LIST_DRAWN) || d.data) && !(style_of(l) & LBS_NODATA)) {
        (void)tell(l, 0x2Du, d.id, &d);
    }
    uh_free(l->row[i].s);
    l->row[i].s = 0;
}

static int64_t take_out(list_t *l, int32_t i) {
    if (i < 0 || i >= l->n) {
        return LB_ERR;
    }
    drop(l, i);
    l->n--;
    for (int32_t k = i; k < l->n; k++) {
        l->row[k] = l->row[k + 1];
    }
    l->sel = l->sel == i ? -1 : l->sel - (l->sel > i);
    l->at = clamp(l->at - (l->at > i), 0, l->n - 1);
    l->anchor = l->anchor == i ? -1 : l->anchor - (l->anchor > i);
    resettle(l);
    return l->n;
}

static void empty(list_t *l) {
    while (l->n) {
        drop(l, l->n - 1);
        l->n--;
    }
    l->sel = l->anchor = -1;
    l->at = l->top = l->left = 0;
}

static int matches(const list_t *l, int32_t i, const wch *s, int whole) {
    const wch *t = l->row[i].s;

    if (!has_text(style_of(l))) {
        return l->row[i].data == (uint64_t)(uintptr_t)s;
    }
    for (; *s && upper(*s) == upper(*t); s++, t++) {
    }
    return !*s && (!whole || !*t);
}

/* From the one after `from`, round to it again. */
static int32_t find(const list_t *l, int32_t from, const wch *s, int whole) {
    from = from < -1 || from >= l->n ? -1 : from;
    for (int32_t k = 1; k <= l->n && (s || !has_text(style_of(l))); k++) {
        const int32_t i = (from + k) % l->n;

        if (matches(l, i, s, whole)) {
            return i;
        }
    }
    return LB_ERR;
}

/* ---- choosing ------------------------------------------------------------------------------------- */

static void choose_range(list_t *l, int32_t a, int32_t b, int on, int others) {
    const int32_t lo = a < b ? a : b, hi = a < b ? b : a;

    for (int32_t i = 0; i < l->n; i++) {
        l->row[i].chosen = i >= lo && i <= hi ? (uint8_t)(on != 0) : others ? l->row[i].chosen : 0u;
    }
    redraw(l);
}

static void choose(list_t *l, int32_t i, int say) {
    const int changed = l->sel != i;

    l->sel = i;
    redraw(l);
    if (changed && say) {
        notify(l, LBN_SELCHANGE);
    }
}

static void move_to(list_t *l, int32_t i) {
    l->at = i;
    reveal(l, i);
    redraw(l);
}

/* By the keyboard, or by dragging: the row `i` is where the user is now. */
static void walk(list_t *l, int32_t i, int shift, int ctrl) {
    const uint32_t style = style_of(l);

    if (!l->n) {
        return;
    }
    i = clamp(i, 0, l->n - 1);
    move_to(l, i);
    if (style & LBS_EXTENDEDSEL) {
        if (shift) {
            l->anchor = l->anchor < 0 ? i : l->anchor;
            choose_range(l, l->anchor, i, 1, 0);
        } else if (!ctrl) {
            l->anchor = i;
            choose_range(l, i, i, 1, 0);
        } else {
            return;
        }
        notify(l, LBN_SELCHANGE);
    } else if (!(style & (LBS_MULTIPLESEL | LBS_NOSEL))) {
        choose(l, i, 1);
    }
}

static void press(list_t *l, int32_t x, int32_t y, uint32_t keys) {
    const uint32_t style = style_of(l);
    const uint64_t wnd = l->wnd;
    int in;
    const int32_t i = at_point(l, x, y, &in);

    (void)SetFocus(l->combo ? l->combo : wnd);
    if (!in || !IsWindow(wnd) || i >= l->n) {
        return;
    }
    l->drag = 1;
    l->x = x;
    l->y = y;
    (void)SetCapture(wnd);
    if ((style & LBS_EXTENDEDSEL) && (keys & 4u)) {
        walk(l, i, 1, 0);
    } else if ((style & LBS_MULTIPLESEL) || ((style & LBS_EXTENDEDSEL) && (keys & 8u))) {
        move_to(l, i);               /* one more, or one less */
        l->anchor = i;
        l->row[i].chosen ^= 1u;
        redraw(l);
        notify(l, LBN_SELCHANGE);
    } else {
        walk(l, i, 0, 0);
    }
}

/* Above and below it goes on by itself, for as long as the button is down. */
static void dragged(list_t *l, int32_t x, int32_t y) {
    int in;
    const int32_t i = at_point(l, x, y, &in);

    l->x = x;
    l->y = y;
    if (y < 0 || y >= room(l).bottom) {
        (void)SetTimer(l->wnd, 1, 50, 0);
    } else {
        (void)KillTimer(l->wnd, 1);
    }
    if (l->n && i != l->at && !(style_of(l) & LBS_MULTIPLESEL)) {
        walk(l, i, (style_of(l) & LBS_EXTENDEDSEL) != 0u, 0);
    }
}

static void released(list_t *l) {
    l->drag = 0;
    (void)KillTimer(l->wnd, 1);
    if (GetCapture() == l->wnd) {
        (void)ReleaseCapture();
    }
}

/* -1: as ever; -2: the program did all there was; or the row to go to. */
static int32_t asks(const list_t *l, uint32_t msg, uint64_t wp) {
    return (style_of(l) & LBS_WANTKEYBOARDINPUT) ? (int32_t)tell(l, msg, (wp & 0xFFFFu) | (uint64_t)(uint32_t)l->at << 16, (const void *)(intptr_t)l->wnd) : -1;
}

static int key(list_t *l, uint32_t vk) {
    const uint32_t style = style_of(l);
    const int shift = GetKeyState(0x10) < 0, ctrl = GetKeyState(0x11) < 0, across = (style & LBS_MULTICOLUMN) != 0u;
    const int32_t by = across ? rows(l) : 1, said = asks(l, 0x2Eu, vk);
    int32_t i = l->at;

    if (said != -1) {
        if (said >= 0) {
            walk(l, said, shift, ctrl);
        }
        return 1;
    }
    switch (vk) {
    case 0x25: i = across && i < by ? i : i - by; break;
    case 0x27: i = across && i + by >= l->n ? i : i + by; break;
    case 0x26: i--; break;
    case 0x28: i++; break;
    case 0x21: i = i > l->top ? l->top : i - page(l) + 1; break;   /* to the top of what is seen, and then a page */
    case 0x22: i = i < l->top + page(l) - 1 ? l->top + page(l) - 1 : i + page(l) - 1; break;
    case 0x24: i = 0; break;
    case 0x23: i = l->n - 1; break;
    case 0x20:
        if (l->n && several(style)) {
            l->anchor = i;
            if ((style & LBS_EXTENDEDSEL) && !ctrl) {
                choose_range(l, i, i, 1, 0);
            } else {
                l->row[i].chosen ^= 1u;
                redraw(l);
            }
            notify(l, LBN_SELCHANGE);
        }
        return 1;
    default:
        return 0;
    }
    walk(l, i, shift, ctrl);
    return 1;
}

/* A letter goes to the next that begins with it. */
static void letter(list_t *l, wch c) {
    const wch s[2] = {c, 0};
    int32_t i;

    if (c <= ' ') {
        return;
    }
    i = has_text(style_of(l)) ? find(l, l->at, s, 0) : (int32_t)tell(l, 0x2Fu, c | (uint64_t)(uint32_t)l->at << 16, (const void *)(intptr_t)l->wnd);
    if (i >= 0) {
        walk(l, i, 0, 0);
    }
}

/* ---- its size and its bars ----------------------------------------------------------------------------- */

static void fit(list_t *l) {
    const uint32_t style = style_of(l);
    /* One bar below comes and goes with the rows: none is cut while it is there. */
    const int32_t h = room(l).bottom - ((l->bars & WS_HSCROLL) && !(style & WS_HSCROLL) ? 17 : 0);
    urect_t r;

    if (!(style & (LBS_NOINTEGRALHEIGHT | LBS_OWNERDRAWVARIABLE)) && h > l->high && h % l->high) {
        (void)GetWindowRect(l->wnd, &r);    /* no row is cut: it is as much lower as it takes */
        (void)SetWindowPos(l->wnd, 0, 0, 0, r.right - r.left, r.bottom - r.top - h % l->high, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
        return;                      /* and was told of it, in between */
    }
    resettle(l);
}

static void measure_font(list_t *l) {
    const uint64_t dc = GetDC(l->wnd), was = l->font ? SelectObject(dc, l->font) : 0u;
    upoint_t size = {0, 0};

    (void)GetTextExtentPoint32W(dc, u"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz", 52, &size);
    if (was) {
        (void)SelectObject(dc, was);
    }
    (void)ReleaseDC(l->wnd, dc);
    if (!(style_of(l) & LIST_DRAWN)) {
        l->high = size.y > 0 ? size.y : 1;
    }
    l->tab = size.x >= 52 ? size.x / 52 * 8 : 8;
}

static void scroll_bar(list_t *l, int vert, uint32_t code) {
    const int across = (style_of(l) & LBS_MULTICOLUMN) != 0u, rowed = vert != across;
    const int32_t unit = across ? rows(l) : 1, now = rowed ? l->top / unit : l->left;
    const int32_t whole = !rowed ? room(l).right : across ? columns(l) : page(l), line = rowed ? 1 : l->tab / 8;
    uscrollinfo_t s = {28, 16u, 0, 0, 0, 0, 0};
    int32_t to;

    (void)GetScrollInfo(l->wnd, vert, &s);
    to = code == 0u ? now - line : code == 1u ? now + line : code == 2u ? now - whole : code == 3u ? now + whole :
         code == 4u || code == 5u ? s.track : code == 6u ? 0 : code == 7u ? 0xFFFFFF : now;
    if (rowed) {
        scroll_to(l, clamp(to, 0, 0xFFFFFF / unit) * unit);
    } else if (!across && vert == 0) {
        l->left = clamp(to, 0, l->wide - whole);
        bars(l);
        redraw(l);
    }
}

/* ---- its messages ---------------------------------------------------------------------------------------- */

static int64_t chosen_ones(const list_t *l, int32_t most, int32_t *to) {
    int32_t n = 0;

    if (!several(style_of(l))) {
        return LB_ERR;
    }
    for (int32_t i = 0; i < l->n && n < most; i++) {
        if (l->row[i].chosen) {
            if (to) {
                to[n] = i;
            }
            n++;
        }
    }
    return n;
}

static int64_t set_count(list_t *l, int32_t n) {
    if (!(style_of(l) & LBS_NODATA) || n < 0) {
        return LB_ERR;
    }
    if (!make_room(l, n)) {
        return full(l);
    }
    for (int32_t i = 0; i < n; i++) {
        l->row[i] = (row_t){.high = l->high};
    }
    l->n = n;
    l->sel = l->anchor = -1;
    l->at = 0;
    resettle(l);
    return 0;
}

static int64_t message(list_t *l, uint32_t msg, uint64_t wp, int64_t lp) {   /* LB_ADDSTRING to LB_ITEMFROMPOINT */
    const uint32_t style = style_of(l);
    const wch *s = (const wch *)(intptr_t)lp;
    const int32_t i = (int32_t)wp;
    const int there = i >= 0 && i < l->n, texts = has_text(style);
    int32_t k;
    int in;

    switch (msg) {
    case 0x180: return insert(l, (style & LBS_SORT) ? place_for(l, s ? s : texts ? u"" : s, (uint64_t)lp) : l->n, s);
    case 0x181: return insert(l, i == -1 ? l->n : i, s);
    case 0x182: return take_out(l, i);
    case 0x183:                      /* LB_SELITEMRANGEEX: backwards, they are let go */
    case 0x19B:                      /* LB_SELITEMRANGE */
        if (!several(style)) {
            return LB_ERR;
        }
        if (msg == 0x183u) {
            choose_range(l, i, (int32_t)lp, i <= (int32_t)lp, 1);
        } else {
            choose_range(l, (int32_t)(lp & 0xFFFF), (int32_t)(lp >> 16 & 0xFFFF), wp != 0u, 1);
        }
        return 0;
    case 0x184:
        empty(l);
        resettle(l);
        return 0;
    case 0x185:                      /* LB_SETSEL: of -1, all */
        if (!several(style) || (int32_t)lp < -1 || (int32_t)lp >= l->n) {
            return LB_ERR;
        }
        if ((int32_t)lp == -1) {
            choose_range(l, 0, l->n - 1, wp != 0u, 0);
            return 0;
        }
        choose_range(l, (int32_t)lp, (int32_t)lp, wp != 0u, 1);
        if (wp) {
            l->anchor = (int32_t)lp;
            move_to(l, (int32_t)lp);
        }
        return 0;
    case 0x186:
        if (several(style)) {
            return LB_ERR;
        }
        choose(l, there ? i : -1, 0);
        if (there) {
            move_to(l, i);
        }
        return there ? i : LB_ERR;
    case 0x187: return !there ? LB_ERR : several(style) ? l->row[i].chosen : i == l->sel;
    case 0x188: return several(style) ? l->at : l->sel;
    case 0x189:
    case 0x18A:
        if (!there) {
            return LB_ERR;
        }
        if (!texts) {
            if (msg == 0x189u) {
                *(uint64_t *)(intptr_t)lp = l->row[i].data;
            }
            return 8;
        }
        for (k = 0; l->row[i].s[k]; k++) {
            if (msg == 0x189u) {
                ((wch *)(intptr_t)lp)[k] = l->row[i].s[k];
            }
        }
        if (msg == 0x189u) {
            ((wch *)(intptr_t)lp)[k] = 0;
        }
        return k;
    case 0x18B: return l->n;
    case 0x18C:                      /* LB_SELECTSTRING */
        k = find(l, i, s, 0);
        return k < 0 ? LB_ERR : message(l, 0x186u, (uint64_t)k, 0);
    case 0x18E: return l->top;
    case 0x18F: return find(l, i, s, 0);
    case 0x1A2: return find(l, i, s, 1);
    case 0x190: return chosen_ones(l, l->n, 0);
    case 0x191: return chosen_ones(l, i, (int32_t *)(intptr_t)lp);
    case 0x192:                      /* LB_SETTABSTOPS: the first is every one's width, in dialog units */
        measure_font(l);
        l->tab = wp && lp ? clamp(*(const int32_t *)(intptr_t)lp * (l->tab / 8) / 4, 1, 0xFFFF) : l->tab;
        redraw(l);
        return 1;
    case 0x193: return l->wide;
    case 0x194:
        l->wide = i < 0 ? 0 : i;
        l->left = clamp(l->left, 0, l->wide - room(l).right);
        resettle(l);
        return 0;
    case 0x195:
        l->column = i > 0 ? i : l->column;
        resettle(l);
        return 0;
    case 0x197:
        if (!there && i) {
            return LB_ERR;
        }
        scroll_to(l, i);
        return 0;
    case 0x198:
        if (!there && !(i == 0 && l->n == 0)) {
            return LB_ERR;
        }
        *(urect_t *)(intptr_t)lp = rect_of(l, i);
        return 1;
    case 0x199: return there ? (int64_t)l->row[i].data : LB_ERR;
    case 0x19A:
        for (k = i == -1 ? 0 : i; k >= 0 && k < l->n && (i == -1 || k == i); k++) {
            l->row[k].data = (uint64_t)lp;
        }
        return there || i == -1 ? 0 : LB_ERR;
    case 0x19C: l->anchor = there ? i : -1; return 0;
    case 0x19D: return l->anchor;
    case 0x19E:
        if (!there) {
            return LB_ERR;
        }
        move_to(l, i);
        return 0;
    case 0x19F: return l->at;
    case 0x1A0:
        k = clamp(lp & 0xFFFF, 1, 0xFFFF);
        if (style & LBS_OWNERDRAWVARIABLE) {
            if (!there) {
                return LB_ERR;
            }
            l->row[i].high = k;
            resettle(l);
        } else {
            l->high = k;
            fit(l);
        }
        return 0;
    case 0x1A1: return high_of(l, i);
    case 0x1A5:
    case 0x1A6: return 0x409;        /* one language, and its number */
    case 0x1A7: return set_count(l, i);
    case 0x1A8: return l->n + i;     /* LB_INITSTORAGE: it grows by itself */
    case 0x1A9:
        k = at_point(l, (int16_t)lp, (int16_t)(lp >> 16), &in);
        return (k & 0xFFFF) | (in ? 0 : 0x10000);
    default: return LB_ERR;          /* LB_DIR and LB_ADDFILE too: no lists of files */
    }
}

/* A combo box's that is open: it has the mouse, wherever that is. What it is over is chosen
 * as it goes, and meant when the button comes up. Whether the message is done with. */
static int dropped(list_t *l, uint32_t msg, uint64_t wp, int64_t lp) {
    const int32_t x = (int16_t)lp, y = (int16_t)(lp >> 16);
    const uint64_t combo = l->combo, wnd = l->wnd;
    upoint_t p = {x, y};
    urect_t r;
    int in;
    const int32_t i = at_point(l, x, y, &in);

    switch (msg) {
    case WM_MOUSEMOVE:
        if (in && i != l->sel) {
            l->at = i;
            choose(l, i, 0);
        } else if (!in && (wp & 1u) && l->drag && l->n) {    /* dragged past its edge, it goes along */
            l->at = clamp(y < 0 ? l->top - 1 : y >= room(l).bottom ? l->top + page(l) : i, 0, l->n - 1);
            reveal(l, l->at);
            choose(l, l->at, 0);
        }
        l->drag |= in && (wp & 1u);
        return 1;
    case WM_LBUTTONDOWN:
    case WM_LBUTTONDBLCLK:
        (void)GetWindowRect(wnd, &r);
        (void)MapWindowPoints(wnd, 0, &p, 1);
        if (p.x < r.left || p.x >= r.right || p.y < r.top || p.y >= r.bottom) {
            combo_list(combo, 0);
        } else if (x >= room(l).right && (style_of(l) & WS_VSCROLL)) {
            l->busy = 1;             /* its bar has the mouse for as long as it is held */
            uh_track(wnd, 7u, (int64_t)(((uint32_t)p.x & 0xFFFFu) | (uint32_t)p.y << 16));
            if (list_of(wnd) == l) {
                l->busy = 0;
                if (combo_open(combo)) {
                    (void)SetCapture(wnd);
                }
            }
        }
        return 1;
    case WM_LBUTTONUP:
        l->drag = 0;
        if (in) {
            l->at = i;
            choose(l, i, 0);
            combo_list(combo, 1);
        }
        return 1;
    case WM_CANCELMODE:
    case WM_CAPTURECHANGED:
        if (!l->busy && (uint64_t)lp != wnd) {
            combo_list(combo, 0);
        }
        return 1;
    default:
        return 0;
    }
}

static int same_class(const void *cls, const wch *name) {
    const wch *s = cls;

    return (uintptr_t)cls >= 0x10000u && compare(s, name) == 0;
}

static int64_t create(uint64_t wnd, const ucreate_t *c) {
    list_t *l = uh_alloc(sizeof(*l));

    if (!l) {
        return 0;
    }
    *l = (list_t){.wnd = wnd, .sel = -1, .anchor = -1, .high = 1, .tab = 8, .column = 1,
                  .bars = c->style & (WS_VSCROLL | WS_HSCROLL), .quiet = (c->style & LBS_NOREDRAW) != 0u};
    l->combo = same_class(c->cls, u"ComboLBox") ? (uint64_t)(uintptr_t)c->param : 0u;
    (void)SetWindowLongPtrW(wnd, 0, (int64_t)(intptr_t)l);
    return 1;
}

static void begin(list_t *l) {
    const uint32_t style = style_of(l);

    measure_font(l);
    l->column = l->tab / 8 * 15;
    if (style & LIST_DRAWN) {        /* as high as a line of text, unless the program says */
        umeasure_t m = {2u, id_of(l), 0, 0, 16, 0};

        if (!(style & LBS_OWNERDRAWVARIABLE)) {
            (void)tell(l, 0x2Cu, m.id, &m);
        }
        l->high = clamp(m.height, 1, 0xFFFF);
    }
    fit(l);
}

static int64_t list_proc(uint64_t wnd, uint32_t msg, uint64_t wp, int64_t lp) {
    list_t *l = list_of(wnd);
    const int32_t x = (int16_t)lp, y = (int16_t)(lp >> 16);
    upaint_t ps;

    if (msg == WM_NCCREATE) {
        return create(wnd, (const ucreate_t *)(intptr_t)lp);
    }
    if (!l) {
        return DefWindowProcW(wnd, msg, wp, lp);
    }
    if (msg >= 0x180u && msg <= 0x1B0u) {   /* LB_ */
        return message(l, msg, wp, lp);
    }
    if (l->combo && (style_of(l) & WS_POPUP) && dropped(l, msg, wp, lp)) {
        return 0;
    }
    switch (msg) {
    case WM_CREATE:
        begin(l);
        return 0;
    case WM_DESTROY:                 /* while there is still a parent to tell of each */
        empty(l);
        return 0;
    case WM_NCDESTROY:
        (void)SetWindowLongPtrW(wnd, 0, 0);
        uh_free(l->row);
        uh_free(l);
        return 0;
    case WM_GETDLGCODE:
        return DLGC_WANTARROWS | DLGC_WANTCHARS;
    case WM_SIZE:
        fit(l);
        return 0;
    case WM_SETFONT:
        l->font = wp;
        measure_font(l);
        fit(l);
        return 0;
    case WM_GETFONT:
        return (int64_t)l->font;
    case 0x0B:                       /* WM_SETREDRAW: what came meanwhile is seen at once */
        l->quiet = !wp;
        resettle(l);
        return 0;
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT:
        if (wp) {
            paint(l, wp);
        } else {
            (void)BeginPaint(wnd, &ps);
            paint(l, ps.dc);
            (void)EndPaint(wnd, &ps);
        }
        return 0;
    case WM_ENABLE:
        redraw(l);
        return 0;
    case WM_SETFOCUS:
    case WM_KILLFOCUS:
        l->focus = msg == WM_SETFOCUS;
        redraw(l);
        notify(l, l->focus ? LBN_SETFOCUS : LBN_KILLFOCUS);
        return 0;
    case WM_KEYDOWN:
        return key(l, (uint32_t)wp) ? 0 : DefWindowProcW(wnd, msg, wp, lp);
    case WM_CHAR:
        letter(l, (wch)wp);
        return 0;
    case WM_LBUTTONDOWN:
        press(l, x, y, (uint32_t)wp);
        return 0;
    case WM_LBUTTONDBLCLK:
        press(l, x, y, (uint32_t)wp);
        if (list_of(wnd) == l && l->drag) {   /* its owner may have destroyed it */
            notify(l, LBN_DBLCLK);
        }
        return 0;
    case WM_MOUSEMOVE:
        if (l->drag) {
            dragged(l, x, y);
        }
        return 0;
    case WM_TIMER:
        if (l->drag) {
            dragged(l, l->x, l->y);
        }
        return 0;
    case WM_LBUTTONUP:
    case WM_CAPTURECHANGED:
        if (l->drag) {
            released(l);
        }
        return 0;
    case WM_MOUSEWHEEL:
        scroll_to(l, l->top - (int16_t)(wp >> 16) * 3 / 120 * ((style_of(l) & LBS_MULTICOLUMN) ? rows(l) : 1));
        return 0;
    case 0x114:
    case 0x115:
        scroll_bar(l, msg == 0x115u, (uint32_t)wp & 0xFFFFu);
        return 0;
    default:
        return DefWindowProcW(wnd, msg, wp, lp);
    }
}

int list_start(void) {
    uclassex_t c = {.size = sizeof(c), .style = 0x4000u | CS_DBLCLKS, .proc = list_proc, .wnd_extra = 8,
                    .cursor = 0x10000u + 32512u, .cls_name = u"ListBox"};

    if (!RegisterClassExW(&c)) {
        return 0;
    }
    c.cls_name = u"ComboLBox";
    return RegisterClassExW(&c) != 0u;
}
