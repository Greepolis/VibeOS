/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The control one writes in (docs/abi/windows.md W9 step 4): a line, or a text of many. The
 * text is one buffer and the lines are where each begins; a change lays out again only the
 * paragraph it is in. */

#include "vibeos_user32.h"

extern ubool_t TextOutW(uint64_t dc, int32_t x, int32_t y, const wch *s, int32_t n);
extern ubool_t GetTextExtentExPointW(uint64_t dc, const wch *s, int32_t n, int32_t most, int32_t *fit, int32_t *ends, upoint_t *size);
extern int32_t IntersectClipRect(uint64_t dc, int32_t l, int32_t t, int32_t r, int32_t b);
ubool_t IsCharAlphaNumericW(uint16_t c);
uint16_t *CharLowerW(uint16_t *s);
ubool_t ClientToScreen(uint64_t wnd, upoint_t *p);


#define ES_CENTER      0x0001u
#define ES_RIGHT       0x0002u
#define ES_MULTILINE   0x0004u
#define ES_UPPERCASE   0x0008u
#define ES_LOWERCASE   0x0010u
#define ES_PASSWORD    0x0020u
#define ES_AUTOVSCROLL 0x0040u
#define ES_AUTOHSCROLL 0x0080u
#define ES_NOHIDESEL   0x0100u
#define ES_READONLY    0x0800u
#define ES_WANTRETURN  0x1000u
#define ES_NUMBER      0x2000u

#define EN_SETFOCUS  0x0100u
#define EN_KILLFOCUS 0x0200u
#define EN_CHANGE    0x0300u
#define EN_UPDATE    0x0400u
#define EN_ERRSPACE  0x0500u
#define EN_MAXTEXT   0x0501u
#define EN_HSCROLL   0x0601u
#define EN_VSCROLL   0x0602u

#define VK_SHIFT   0x10
#define VK_CONTROL 0x11

typedef struct {
    uint64_t wnd, font, combo;       /* whose field it is, when it is one's */
    wch *s;                          /* with a zero after it */
    uint32_t n, cap, limit;
    uint32_t *line, lines, line_cap; /* where each begins */
    uint32_t from, at;               /* the selection, `at` where the caret is */
    wch *gone;                       /* undo: this was at `put` in place of `put_n` characters */
    uint32_t gone_n, put, put_n;
    urect_t r;                       /* the text's place in the client area */
    int32_t high, wide;              /* of a line, and of the average character */
    int32_t left, top;               /* scrolled: pixels, and lines */
    int32_t margin_l, margin_r, want_x, tab;
    wch star;
    uint8_t changed, focus, drag, undoable;
} edit_t;

static edit_t *edit_of(uint64_t wnd) { return (edit_t *)(intptr_t)GetWindowLongPtrW(wnd, 0); }
static uint32_t style_of(const edit_t *e) { return (uint32_t)GetWindowLongPtrW(e->wnd, GWL_STYLE); }
static int many(const edit_t *e) { return (style_of(e) & ES_MULTILINE) != 0u; }
static int wraps(const edit_t *e) { return (style_of(e) & (ES_MULTILINE | ES_AUTOHSCROLL | WS_HSCROLL)) == ES_MULTILINE; }
static uint32_t low(const edit_t *e) { return e->from < e->at ? e->from : e->at; }
static uint32_t high(const edit_t *e) { return e->from < e->at ? e->at : e->from; }
static int32_t clamp(int64_t v, int32_t lo, int32_t hi) { return v > hi ? (hi < lo ? lo : hi) : v < lo ? lo : (int32_t)v; }

static void copy(wch *to, const wch *s, uint32_t n) {
    for (uint32_t i = 0; i < n; i++) {
        to[i] = s[i];
    }
}

static void notify(const edit_t *e, uint32_t code) {
    (void)SendMessageW(GetParent(e->wnd), WM_COMMAND, ((uint32_t)GetDlgCtrlID(e->wnd) & 0xFFFFu) | code << 16, (int64_t)e->wnd);
}

/* ---- measuring ------------------------------------------------------------------------------ */

static uint64_t ruler(const edit_t *e, uint64_t *was) {
    const uint64_t dc = GetDC(e->wnd);

    *was = e->font ? SelectObject(dc, e->font) : 0u;
    return dc;
}

static void ruled(const edit_t *e, uint64_t dc, uint64_t was) {
    if (was) {
        (void)SelectObject(dc, was);
    }
    (void)ReleaseDC(e->wnd, dc);
}

/* Where each of `n` characters ends, from the first one's left, into `ends`. */
static void measure(const edit_t *e, uint64_t dc, const wch *s, uint32_t n, int32_t *ends) {
    uint32_t i = 0;
    int32_t x = 0;
    upoint_t size;

    while (i < n) {
        uint32_t k = i;

        if (s[i] == '\t') {
            x = (x / e->tab + 1) * e->tab;
            ends[i++] = x;
            continue;
        }
        while (k < n && s[k] != '\t') {
            k++;
        }
        (void)GetTextExtentExPointW(dc, s + i, (int32_t)(k - i), 0x7FFFFFFF, 0, ends + i, &size);
        for (; i < k; i++) {
            ends[i] += x;
        }
        x = ends[k - 1u];
    }
}

/* ---- lines ------------------------------------------------------------------------------------- */

static int is_break(const edit_t *e, uint32_t at) { return at + 1u < e->n && e->s[at] == '\r' && e->s[at + 1u] == '\n'; }

static uint32_t line_of(const edit_t *e, uint32_t at) {
    uint32_t lo = 0, hi = e->lines;

    while (hi - lo > 1u) {           /* the last that begins at or before it */
        const uint32_t mid = (lo + hi) / 2u;

        *(e->line[mid] <= at ? &lo : &hi) = mid;
    }
    return lo;
}

/* A place at the end of a line that goes on in the next is that one's beginning; the last
 * that is this line's own is before its last character. */
static uint32_t own(const edit_t *e, uint32_t i, uint32_t at) {
    return i + 1u < e->lines && at >= e->line[i + 1u] && e->line[i + 1u] > e->line[i] ? e->line[i + 1u] - 1u : at;
}

/* Of a line, without what ends it. */
static uint32_t line_end(const edit_t *e, uint32_t i) {
    const uint32_t end = i + 1u < e->lines ? e->line[i + 1u] : e->n;

    return many(e) && end >= e->line[i] + 2u && is_break(e, end - 2u) ? end - 2u : end;
}

static int line_add(uint32_t **v, uint32_t *n, uint32_t *cap, uint32_t at) {
    if (*n == *cap) {
        const uint32_t more = *cap ? *cap * 2u : 16u;
        uint32_t *now = uh_alloc(more * sizeof(*now));

        if (!now) {
            return 0;
        }
        for (uint32_t i = 0; i < *n; i++) {
            now[i] = (*v)[i];
        }
        uh_free(*v);
        *v = now;
        *cap = more;
    }
    (*v)[(*n)++] = at;
    return 1;
}

/* One paragraph into lines no wider than there is room for: broken after a blank, or where
 * the room ends when a word is longer than that. Blanks at the end of a line may stick out. */
#define PIECE 512u
static int wrap(const edit_t *e, uint64_t dc, uint32_t at, uint32_t end, uint32_t **v, uint32_t *n, uint32_t *cap) {
    const int32_t room = e->r.right - e->r.left;
    int32_t ends[PIECE];

    for (;;) {
        const uint32_t k = end - at < PIECE ? end - at : PIECE;
        uint32_t fit = 0, cut;

        if (!line_add(v, n, cap, at)) {
            return 0;
        }
        measure(e, dc, e->s + at, k, ends);
        while (fit < k && ends[fit] <= room) {
            fit++;
        }
        if (at + fit == end) {
            return 1;
        }
        for (cut = fit; cut && e->s[at + cut - 1u] != ' ' && e->s[at + cut - 1u] != '\t' && e->s[at + cut] != ' '; cut--) {
        }
        at += cut ? cut : fit ? fit : 1u;
        while (at < end && e->s[at] == ' ') {
            at++;
        }
        if (at == end) {
            return 1;
        }
    }
}

/* The text from `from` to `to` is new, `delta` more than what was there. */
static void lay_out(edit_t *e, uint32_t from, uint32_t to, int32_t delta) {
    uint32_t *v = 0, n = 0, cap = 0, a, end, keep, at;
    const int wrapped = wraps(e);
    uint64_t dc, was;
    int ok = 1;

    if (!many(e)) {
        e->line[0] = 0;
        e->lines = 1;
        return;
    }
    for (a = e->lines ? line_of(e, from) : 0u; a && !(e->line[a] >= 2u && is_break(e, e->line[a] - 2u)); a--) {
    }
    for (end = to; end < e->n && !is_break(e, end); end++) {
    }
    end = end < e->n ? end + 2u : e->n;
    /* The lines after that break stay, each as far on as the text is. */
    for (keep = end >= 2u && is_break(e, end - 2u) ? a + 1u : e->lines; keep < e->lines && (int64_t)e->line[keep] + delta < end; keep++) {
    }
    for (uint32_t i = 0; ok && i < a; i++) {
        ok = line_add(&v, &n, &cap, e->line[i]);
    }
    dc = ruler(e, &was);
    at = a < e->lines && a ? e->line[a] : 0u;
    while (ok) {
        uint32_t b = at;

        while (b < end && !(is_break(e, b) && b + 2u <= end)) {
            b++;
        }
        ok = wrapped ? wrap(e, dc, at, b, &v, &n, &cap) : line_add(&v, &n, &cap, at);
        if (b >= end) {
            break;
        }
        at = b + 2u;
        if (at == end) {             /* what follows begins here, or the text ends with a break */
            if (keep == e->lines || (int64_t)e->line[keep] + delta != end) {
                ok = ok && line_add(&v, &n, &cap, at);
            }
            break;
        }
    }
    ruled(e, dc, was);
    for (uint32_t i = keep; ok && i < e->lines; i++) {
        ok = line_add(&v, &n, &cap, (uint32_t)((int64_t)e->line[i] + delta));
    }
    if (ok) {
        uh_free(e->line);
        e->line = v;
        e->lines = n;
        e->line_cap = cap;
    } else {                         /* no memory to say where they are: it is one */
        uh_free(v);
        e->line[0] = 0;
        e->lines = 1;
    }
}

/* ---- where things are ---------------------------------------------------------------------------- */

/* A line's text as it is drawn, and where its characters end; the caller's to free, as one. */
typedef struct { const wch *s; int32_t *ends; uint32_t n; int32_t x; } shown_t;

static shown_t shown(const edit_t *e, uint64_t dc, uint32_t i) {
    const uint32_t from = e->line[i];
    shown_t l = {e->s + from, 0, line_end(e, i) - from, 0};
    const uint32_t style = style_of(e);
    int32_t width;

    l.ends = uh_alloc(l.n * (sizeof(int32_t) + sizeof(wch)) + sizeof(int32_t));
    if (!l.ends) {
        l.n = 0;
        return l;
    }
    if (e->star) {
        wch *star = (wch *)(void *)(l.ends + l.n);

        for (uint32_t k = 0; k < l.n; k++) {
            star[k] = e->star;
        }
        l.s = star;
    }
    measure(e, dc, l.s, l.n, l.ends);
    width = l.n ? l.ends[l.n - 1u] : 0;
    l.x = e->r.left - e->left;
    if ((style & (ES_CENTER | ES_RIGHT)) && width < e->r.right - e->r.left) {
        l.x += (e->r.right - e->r.left - width) / ((style & ES_CENTER) ? 2 : 1);
    }
    return l;
}

static int32_t x_in(const shown_t *l, uint32_t k) { return l->x + (k && l->n ? l->ends[(k < l->n ? k : l->n) - 1u] : 0); }

static upoint_t place(const edit_t *e, uint32_t at) {
    const uint32_t i = line_of(e, at);
    uint64_t was, dc = ruler(e, &was);
    shown_t l = shown(e, dc, i);
    const upoint_t p = {x_in(&l, at - e->line[i]), e->r.top + ((int32_t)i - e->top) * e->high};

    uh_free(l.ends);
    ruled(e, dc, was);
    return p;
}

/* The character nearest a point of a line: the caret goes to the side of it that is closer. */
static uint32_t near(const edit_t *e, uint32_t i, int32_t x) {
    uint64_t was, dc = ruler(e, &was);
    shown_t l = shown(e, dc, i);
    uint32_t k = 0;

    while (k < l.n && (x_in(&l, k) + x_in(&l, k + 1u)) / 2 <= x) {
        k++;
    }
    if (k < l.n && k && l.s[k] >= 0xDC00u && l.s[k] < 0xE000u) {
        k--;                         /* not inside a pair */
    }
    uh_free(l.ends);
    ruled(e, dc, was);
    return own(e, i, e->line[i] + k);
}

static uint32_t at_point(const edit_t *e, int32_t x, int32_t y) {
    const int32_t i = e->top + (y - e->r.top < 0 ? -1 : (y - e->r.top) / e->high);

    return near(e, (uint32_t)clamp(i, 0, (int32_t)e->lines - 1), x);
}

static int32_t rows(const edit_t *e) {
    const int32_t n = (e->r.bottom - e->r.top) / e->high;

    return n < 1 ? 1 : n;
}

/* ---- what is seen ---------------------------------------------------------------------------------- */

static void bars(const edit_t *e) {
    const uint32_t style = style_of(e);
    uscrollinfo_t s = {28, 7u | 8u, 0, (int32_t)e->lines - 1, (uint32_t)rows(e), e->top, 0};

    if (style & WS_VSCROLL) {
        (void)SetScrollInfo(e->wnd, 1, &s, 1);
    }
    if (style & WS_HSCROLL) {        /* how wide the widest is nobody knows without measuring all */
        s.max = e->left + 2 * (e->r.right - e->r.left);
        s.page = (uint32_t)(e->r.right - e->r.left);
        s.pos = e->left;
        (void)SetScrollInfo(e->wnd, 0, &s, 1);
    }
}

static void caret(const edit_t *e) {
    if (e->focus) {
        const upoint_t p = place(e, e->at);

        (void)SetCaretPos(p.x, p.y);
    }
}

static void redraw(const edit_t *e) { (void)InvalidateRect(e->wnd, 0, 0); }

static void scroll_to(edit_t *e, int32_t left, int32_t top) {
    const int32_t was_left = e->left, was_top = e->top;

    e->top = many(e) ? clamp(top, 0, (int32_t)e->lines - 1) : 0;
    e->left = left < 0 ? 0 : left;
    if (e->top != was_top || e->left != was_left) {
        bars(e);
        redraw(e);
        caret(e);
    }
}

/* So that the caret can be seen. */
static void reveal(edit_t *e) {
    const int32_t i = (int32_t)line_of(e, e->at), room = e->r.right - e->r.left;
    int32_t top = e->top, left = e->left, x;

    top = i < top ? i : i >= top + rows(e) ? i - rows(e) + 1 : top;
    if (!wraps(e)) {
        x = place(e, e->at).x - e->r.left;
        if (x < 0) {                 /* not at the very edge, or every step would scroll */
            left += x - room / 3;
        } else if (x >= room) {
            left += x - room + 1 + (x - room > room / 3 || !(style_of(e) & ES_MULTILINE) ? 0 : room / 3);
        }
    }
    scroll_to(e, left, top);
    caret(e);
}

static void select(edit_t *e, uint32_t from, uint32_t at) {
    const int drawn = e->from != e->at || from != at;

    e->from = from > e->n ? e->n : from;
    e->at = at > e->n ? e->n : at;
    if (drawn) {
        redraw(e);
    }
}

static void paint(edit_t *e, uint64_t dc) {
    const uint32_t style = style_of(e);
    const int plain = !(style & (ES_READONLY | WS_DISABLED)), marked = e->focus || (style & ES_NOHIDESEL);
    const uint32_t msg = plain ? WM_CTLCOLOREDIT : WM_CTLCOLORSTATIC;
    const int saved = SaveDC(dc);
    uint64_t brush = (uint64_t)SendMessageW(GetParent(e->wnd), msg, dc, (int64_t)e->wnd);
    const uint32_t lo = low(e), hi = high(e);
    urect_t all;

    brush = brush ? brush : (uint64_t)DefWindowProcW(GetParent(e->wnd), msg, dc, (int64_t)e->wnd);
    (void)GetClientRect(e->wnd, &all);
    (void)FillRect(dc, &all, brush);
    if (e->font) {
        (void)SelectObject(dc, e->font);
    }
    if (style & WS_DISABLED) {
        (void)SetTextColor(dc, GetSysColor(17));
    }
    (void)SetBkMode(dc, 1);
    (void)IntersectClipRect(dc, e->r.left, e->r.top, e->r.right, e->r.bottom);
    for (uint32_t i = (uint32_t)e->top; i < e->lines; i++) {
        const int32_t y = e->r.top + ((int32_t)i - e->top) * e->high;
        const uint32_t from = e->line[i];
        uint32_t was = 0;
        shown_t l;

        if (y >= e->r.bottom) {
            break;
        }
        l = shown(e, dc, i);
        for (uint32_t k = 0, to; k < l.n; k = to) {
            const int in = marked && from + k >= lo && from + k < hi;

            to = l.s[k] == '\t' ? k + 1u : k;
            while (to < l.n && l.s[to] != '\t' && l.s[k] != '\t' && (marked && from + to >= lo && from + to < hi) == in) {
                to++;
            }
            if (in) {
                (void)FillRect(dc, &(urect_t){x_in(&l, k), y, x_in(&l, to), y + e->high}, GetSysColorBrush(13));
                was = SetTextColor(dc, GetSysColor(14));
            }
            if (l.s[k] != '\t') {
                (void)TextOutW(dc, x_in(&l, k), y, l.s + k, (int32_t)(to - k));
            }
            if (in) {
                (void)SetTextColor(dc, was);
            }
        }
        if (marked && hi > from + l.n && lo <= from + l.n && i + 1u < e->lines) {   /* a break is chosen as a blank is */
            (void)FillRect(dc, &(urect_t){x_in(&l, l.n), y, x_in(&l, l.n) + e->wide, y + e->high}, GetSysColorBrush(13));
        }
        uh_free(l.ends);
    }
    (void)RestoreDC(dc, saved);
}

/* ---- changing the text --------------------------------------------------------------------------------- */

static void forget_undo(edit_t *e) {
    uh_free(e->gone);
    e->gone = 0;
    e->gone_n = e->put_n = 0;
    e->undoable = 0;
}

/* What was at `from` in place of the `n` that come. What is typed on end, or taken away a
 * character after the other, is undone as one. */
static void remember(edit_t *e, uint32_t from, uint32_t to, uint32_t n) {
    const uint32_t less = to - from;
    wch *was;

    if (e->undoable && !less && from == e->put + e->put_n) {
        e->put_n += n;
        return;
    }
    was = uh_alloc((less + e->gone_n + 1u) * sizeof(wch));
    if (!was) {
        forget_undo(e);
        return;
    }
    copy(was, e->s + from, less);
    if (e->undoable && !n && !e->put_n && to == e->put) {   /* and what was taken before, behind it */
        copy(was + less, e->gone, e->gone_n);
        e->gone_n += less;
    } else {
        e->gone_n = less;
    }
    uh_free(e->gone);
    e->gone = was;
    e->put = from;
    e->put_n = n;
    e->undoable = 1;
}

static int replace(edit_t *e, uint32_t from, uint32_t to, const wch *s, uint32_t n, int undoable) {
    const uint32_t now = e->n - (to - from) + n;

    if (now + 1u > e->cap) {
        const uint32_t cap = now + now / 2u + 32u;
        wch *more = uh_alloc(cap * sizeof(wch));

        if (!more) {
            notify(e, EN_ERRSPACE);
            return 0;
        }
        copy(more, e->s, e->n);
        uh_free(e->s);
        e->s = more;
        e->cap = cap;
    }
    if (undoable) {
        remember(e, from, to, n);
    } else {
        forget_undo(e);
    }
    if (from + n > to) {             /* what follows moves, from the side nothing is lost at */
        for (uint32_t i = e->n; i > to; i--) {
            e->s[i - 1u + from + n - to] = e->s[i - 1u];
        }
    } else {
        copy(e->s + from + n, e->s + to, e->n - to);
    }
    copy(e->s + from, s, n);
    e->n = now;
    e->s[now] = 0;
    lay_out(e, from, from + n, (int32_t)n - (int32_t)(to - from));
    e->from = e->at = from + n;
    e->want_x = -1;
    return 1;
}

static void changed(edit_t *e, int tell) {
    const uint64_t wnd = e->wnd;

    bars(e);
    reveal(e);
    redraw(e);
    if (tell) {
        notify(e, EN_UPDATE);
        if (IsWindow(wnd)) {
            (void)UpdateWindow(wnd);
            notify(e, EN_CHANGE);
        }
    }
}

/* In place of the selection, as a user does: no more than there is room for, in the case the
 * control wants. */
static void put(edit_t *e, const wch *s, uint32_t n, int undoable, uint32_t limit) {
    const uint64_t wnd = e->wnd;     /* who is told may destroy it */
    const uint32_t lo = low(e), hi = high(e), left = e->n - (hi - lo), style = style_of(e), lines = e->lines;
    const uint32_t room = limit > left ? limit - left : 0u;
    const int over = n > room;
    wch *mine;

    n = over ? room : n;
    mine = uh_alloc((n + 1u) * sizeof(wch));
    if (!mine) {
        notify(e, EN_ERRSPACE);
        return;
    }
    copy(mine, s, n);
    for (uint32_t i = 0; !(style & ES_MULTILINE) && i < n; i++) {
        n = mine[i] == '\r' || mine[i] == '\n' ? i : n;   /* of more lines one has the first */
    }
    mine[n] = 0;
    if (style & ES_UPPERCASE) {
        (void)CharUpperW(mine);
    } else if (style & ES_LOWERCASE) {
        (void)CharLowerW(mine);
    }
    if ((n || lo != hi) && replace(e, lo, hi, mine, n, undoable)) {
        const uint32_t line = (uint32_t)(e->lines - 1u);
        int full = 0;

        if (!(style & (ES_MULTILINE | ES_AUTOHSCROLL)) && n) {   /* one that does not scroll holds what it shows */
            full = place(e, e->n).x - place(e, 0).x > e->r.right - e->r.left;
        } else if ((style & ES_MULTILINE) && !(style & (ES_AUTOVSCROLL | WS_VSCROLL)) && e->lines > lines) {
            full = (int32_t)(line + 1u) > rows(e);
        }
        if (full) {
            (void)replace(e, lo, lo + n, 0, 0, 0);
            notify(e, EN_MAXTEXT);
        }
        e->changed = 1;
        changed(e, 1);
    }
    uh_free(mine);
    if (over && IsWindow(wnd)) {
        notify(e, EN_MAXTEXT);
    }
}

static int undo(edit_t *e) {
    wch *back = e->gone;
    const uint32_t n = e->gone_n, from = e->put, to = e->put + e->put_n;

    if (!e->undoable) {
        return 0;
    }
    e->gone = 0;
    e->gone_n = 0;
    e->undoable = 0;                 /* and what it takes away now can be had back the same way */
    (void)replace(e, from, to, back, n, 1);
    e->from = from;
    uh_free(back);
    e->changed = 1;
    changed(e, 1);
    return 1;
}

static void set_text(edit_t *e, const wch *s, int tell) {
    const uint64_t wnd = e->wnd;
    uint32_t n = 0;

    while (s && s[n]) {
        n++;
    }
    if (replace(e, 0, e->n, s, n, 0)) {
        e->from = e->at = 0;
        e->left = e->top = 0;
        e->changed = 0;
        changed(e, tell && !many(e));   /* as Windows: a control of many lines does not say */
        if (IsWindow(wnd)) {
            redraw(e);
        }
    }
}

/* ---- cut, copy, paste --------------------------------------------------------------------------------------- */

static int clip_copy(const edit_t *e) {
    const uint32_t n = high(e) - low(e);
    const uint64_t h = n && !e->star ? uh_global((n + 1u) * sizeof(wch)) : 0u;
    int done = 0;

    if (!h) {
        return 0;
    }
    copy((wch *)(uintptr_t)h, e->s + low(e), n);
    if (OpenClipboard(e->wnd)) {
        done = EmptyClipboard() && SetClipboardData(CF_UNICODETEXT, h) != 0u;
        (void)CloseClipboard();
    }
    if (!done) {
        uh_global_free(h);
    }
    return done;
}

static void clip_paste(edit_t *e) {
    const uint64_t wnd = e->wnd;
    uint32_t n = 0, most;
    wch *s = 0;
    uint64_t h;

    if (!OpenClipboard(wnd)) {
        return;
    }
    h = GetClipboardData(CF_UNICODETEXT);
    if (h && IsWindow(wnd)) {        /* who was asked for it may have done anything */
        most = (uint32_t)(uh_global_size(h) / sizeof(wch));
        while (n < most && ((const wch *)(uintptr_t)h)[n]) {
            n++;
        }
        s = n ? uh_alloc((n + 1u) * sizeof(wch)) : 0;
        if (s) {
            copy(s, (const wch *)(uintptr_t)h, n);
        }
    }
    (void)CloseClipboard();
    if (s) {
        put(e, s, n, 1, e->limit);
        uh_free(s);
    }
}

static void clear(edit_t *e) {
    if (e->from != e->at) {
        put(e, 0, 0, 1, e->limit);
    }
}

/* The right button's, or the menu key's: then `at` is -1 and it stands by the caret. */
static void edit_menu(edit_t *e, int64_t at) {
    static const struct { uint16_t id; const wch *text; } k_rows[] = {
        {0x304, u"&Undo"}, {0, 0}, {0x300, u"Cu&t"}, {0x301, u"&Copy"}, {0x302, u"&Paste"}, {0x303, u"&Delete"}, {0, 0},
        {1, u"Select &All"}};
    const uint64_t wnd = e->wnd, h = CreatePopupMenu();
    const int ro = (style_of(e) & ES_READONLY) != 0u, chosen = e->from != e->at;
    const int can[] = {!ro && e->undoable, 1, !ro && chosen && !e->star, chosen && !e->star,
                       !ro && IsClipboardFormatAvailable(CF_UNICODETEXT), !ro && chosen, 1, e->n != 0u};
    upoint_t p = {(int16_t)at, (int16_t)((uint64_t)at >> 16)};
    uint32_t id;

    for (uint32_t i = 0; h && i < sizeof(k_rows) / sizeof(k_rows[0]); i++) {
        (void)AppendMenuW(h, !k_rows[i].text ? MFT_SEPARATOR : can[i] ? 0u : MFS_GRAYED, k_rows[i].id, k_rows[i].text);
    }
    if (at == -1) {
        p = place(e, e->at);
        p.y += e->high;
        (void)ClientToScreen(wnd, &p);
    }
    (void)SetFocus(wnd);
    id = h ? (uint32_t)TrackPopupMenu(h, 0x100u /* TPM_RETURNCMD */, p.x, p.y, 0, wnd, 0) : 0u;
    if (h) {
        (void)DestroyMenu(h);
    }
    if (id == 1u) {
        (void)SendMessageW(wnd, 0xB1u, 0, -1);
    } else if (id) {
        (void)SendMessageW(wnd, id, 0, 0);   /* to nobody, if it has gone meanwhile */
    }
}

/* ---- moving about ---------------------------------------------------------------------------------------------- */

static uint32_t step(const edit_t *e, uint32_t at, int on) {
    if (on) {
        return at >= e->n ? e->n : many(e) && is_break(e, at) ? at + 2u :
               at + 2u <= e->n && e->s[at] >= 0xD800u && e->s[at] < 0xDC00u ? at + 2u : at + 1u;
    }
    return !at ? 0u : at >= 2u && ((many(e) && is_break(e, at - 2u)) || (e->s[at - 1u] >= 0xDC00u && e->s[at - 1u] < 0xE000u)) ? at - 2u : at - 1u;
}

static int kind(wch c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n' ? 0 : IsCharAlphaNumericW(c) || c == '_' ? 1 : 2; }

/* To where a word begins. */
static uint32_t word(const edit_t *e, uint32_t at, int on) {
    if (on) {
        const int k = at < e->n ? kind(e->s[at]) : 0;

        while (at < e->n && k && kind(e->s[at]) == k) {
            at++;
        }
        while (at < e->n && !kind(e->s[at])) {
            at++;
        }
        return at;
    }
    while (at && !kind(e->s[at - 1u])) {
        at--;
    }
    if (at) {
        const int k = kind(e->s[at - 1u]);

        while (at && kind(e->s[at - 1u]) == k) {
            at--;
        }
    }
    return at;
}

static void go(edit_t *e, uint32_t at, int extend, int keep_x) {
    select(e, extend ? e->from : at, at);
    if (!keep_x) {
        e->want_x = -1;
    }
    reveal(e);
}

static void up_down(edit_t *e, int32_t by, int extend) {
    const int32_t i = (int32_t)line_of(e, e->at), to = clamp((int64_t)i + by, 0, (int32_t)e->lines - 1);

    if (e->want_x < 0) {             /* through a shorter line and out again at the same place */
        e->want_x = place(e, e->at).x + e->left;
    }
    go(e, to == i ? e->at : near(e, (uint32_t)to, e->want_x - e->left), extend, 1);
}

static int key(edit_t *e, uint32_t vk) {
    const int shift = GetKeyState(VK_SHIFT) < 0, ctrl = GetKeyState(VK_CONTROL) < 0, ro = (style_of(e) & ES_READONLY) != 0u;
    const uint32_t i = line_of(e, e->at);

    if (e->combo && combo_key(e->combo, vk, 0)) {
        return 1;
    }
    switch (vk) {
    case 0x25:                       /* left; without Shift a selection ends at that side */
    case 0x27:
        if (!shift && !ctrl && e->from != e->at) {
            go(e, vk == 0x25u ? low(e) : high(e), 0, 0);
        } else {
            go(e, ctrl ? word(e, e->at, vk == 0x27u) : step(e, e->at, vk == 0x27u), shift, 0);
        }
        return 1;
    case 0x26: up_down(e, -1, shift); return 1;
    case 0x28: up_down(e, 1, shift); return 1;
    case 0x21: up_down(e, -rows(e), shift); return 1;
    case 0x22: up_down(e, rows(e), shift); return 1;
    case 0x24: go(e, ctrl ? 0u : e->line[i], shift, 0); return 1;
    case 0x23: go(e, ctrl ? e->n : own(e, i, line_end(e, i)), shift, 0); return 1;
    case 0x2D:                       /* Insert */
        if (ctrl) {
            (void)clip_copy(e);
        } else if (shift && !ro) {
            clip_paste(e);
        }
        return 1;
    case 0x2E:
        if (ro) {
            return 1;
        }
        if (e->from == e->at) {
            e->from = ctrl ? line_end(e, i) : step(e, e->at, 1);
        } else if (shift) {
            (void)clip_copy(e);
        }
        clear(e);
        return 1;
    default:
        return 0;
    }
}

static void character(edit_t *e, wch c) {
    const uint32_t style = style_of(e);
    const int ro = (style & ES_READONLY) != 0u;

    switch (c) {
    case 1: select(e, 0, e->n); reveal(e); return;   /* Ctrl and A, C, V, X, Z */
    case 3: (void)SendMessageW(e->wnd, 0x301u, 0, 0); return;
    case 0x16: (void)SendMessageW(e->wnd, 0x302u, 0, 0); return;
    case 0x18: (void)SendMessageW(e->wnd, 0x300u, 0, 0); return;
    case 0x1A: (void)SendMessageW(e->wnd, 0x304u, 0, 0); return;
    case 8:
        if (!ro) {
            if (e->from == e->at) {
                e->from = step(e, e->at, 0);
            }
            clear(e);
        }
        return;
    case '\r':
    case '\n':
        if ((style & ES_MULTILINE) && !ro) {
            put(e, u"\r\n", 2, 1, e->limit);
        }
        return;
    default:
        if (ro || (c < ' ' && !(c == '\t' && (style & ES_MULTILINE))) || c == 0x7Fu) {
            return;
        }
        if (!(style & ES_NUMBER) || (c >= '0' && c <= '9')) {
            put(e, &c, 1, 1, e->limit);   /* Windows beeps at anything else; here there is no sound */
        }
    }
}

/* ---- its size and font --------------------------------------------------------------------------------------------- */

static void fit(edit_t *e, const urect_t *r) {
    static const wch all[] = u"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";
    upoint_t size = {0, 0};
    urect_t c;
    uint64_t was, dc = ruler(e, &was);

    (void)GetTextExtentPoint32W(dc, all, 52, &size);
    ruled(e, dc, was);
    e->high = size.y > 0 ? size.y : 1;
    e->wide = size.x >= 52 ? size.x / 52 : 1;
    e->tab = e->tab > 0 ? e->tab : e->wide * 8;
    (void)GetClientRect(e->wnd, &c);
    if (r) {
        c = *r;
    } else {
        if (style_of(e) & WS_BORDER) {
            (void)InflateRect(&c, -1, -1);
        }
        c.left += e->margin_l;
        c.right -= e->margin_r;
    }
    if (!many(e) && c.bottom < c.top + e->high) {
        c.bottom = c.top + e->high;  /* cut off below rather than not there */
    }
    e->r = c;
    e->r.right = e->r.right > e->r.left ? e->r.right : e->r.left + 1;
    lay_out(e, 0, e->n, 0);
    e->top = clamp(e->top, 0, (int32_t)e->lines - 1);
    bars(e);
    caret(e);
    redraw(e);
}

static void scroll_bar(edit_t *e, int vert, uint32_t code) {
    const int32_t now = vert ? e->top : e->left, page = vert ? rows(e) : e->r.right - e->r.left, line = vert ? 1 : e->wide;
    uscrollinfo_t s = {28, 16u, 0, 0, 0, 0, 0};
    int32_t to;

    (void)GetScrollInfo(e->wnd, vert, &s);
    to = code == 0u ? now - line : code == 1u ? now + line : code == 2u ? now - page : code == 3u ? now + page :
         code == 4u || code == 5u ? s.track : code == 6u ? 0 : code == 7u ? (int32_t)e->lines - 1 : now;
    if (vert && code <= 7u) {
        to = clamp(to, 0, (int32_t)e->lines > rows(e) ? (int32_t)e->lines - rows(e) : 0);
    }
    if (to != now) {
        scroll_to(e, vert ? e->left : to, vert ? to : e->top);
        notify(e, vert ? EN_VSCROLL : EN_HSCROLL);
    }
}

/* ---- its messages -------------------------------------------------------------------------------------------------------- */

static int64_t message(edit_t *e, uint32_t msg, uint64_t wp, int64_t lp) {   /* EM_GETSEL to EM_CHARFROMPOS */
    const uint32_t i = (int64_t)wp == -1 ? line_of(e, e->at) : (uint32_t)wp;
    uint32_t n;
    upoint_t p;

    switch (msg) {
    case 0xB0:                       /* EM_GETSEL */
        if (wp) {
            *(uint32_t *)(uintptr_t)wp = low(e);
        }
        if (lp) {
            *(uint32_t *)(intptr_t)lp = high(e);
        }
        return (int64_t)((low(e) > 0xFFFFu || high(e) > 0xFFFFu) ? 0xFFFFFFFFu : low(e) | high(e) << 16);
    case 0xB1:                       /* EM_SETSEL: 0, -1 is all, -1 is none */
        if ((int32_t)wp == -1) {
            select(e, e->at, e->at);
        } else {
            select(e, (uint32_t)wp, (int32_t)lp < 0 ? e->n : (uint32_t)lp);
        }
        e->want_x = -1;
        caret(e);
        return 1;
    case 0xB2: *(urect_t *)(intptr_t)lp = e->r; return 0;
    case 0xB3:
    case 0xB4:
        if (many(e)) {
            fit(e, (const urect_t *)(intptr_t)lp);
        }
        return 0;
    case 0xB5: n = (uint32_t)e->top; scroll_bar(e, 1, (uint32_t)wp & 0xFFFFu); return 0x10000 | ((e->top - (int32_t)n) & 0xFFFF);
    case 0xB6:                       /* EM_LINESCROLL: characters, lines */
        if (!many(e)) {
            return 0;
        }
        scroll_to(e, wraps(e) ? 0 : e->left + (int32_t)wp * e->wide, e->top + (int32_t)lp);
        return 1;
    case 0xB7: reveal(e); return 1;
    case 0xB8: return e->changed;
    case 0xB9: e->changed = wp != 0u; return 0;
    case 0xBA: return e->lines;
    case 0xBB: return i < e->lines ? (int64_t)e->line[i] : -1;
    case 0xC1:                       /* EM_LINELENGTH, of the line a character is in */
        if ((int64_t)wp == -1) {     /* of those the selection touches, what is not chosen */
            return (low(e) - e->line[line_of(e, low(e))]) + (line_end(e, line_of(e, high(e))) - high(e));
        }
        return wp > e->n ? 0 : (int64_t)(line_end(e, line_of(e, (uint32_t)wp)) - e->line[line_of(e, (uint32_t)wp)]);
    case 0xC2:                       /* EM_REPLACESEL: a program's, which the limit does not hold */
        for (n = 0; lp && ((const wch *)(intptr_t)lp)[n]; n++) {
        }
        put(e, (const wch *)(intptr_t)lp, n, wp != 0u, 0x7FFFFFFEu);
        return 0;
    case 0xC4:                       /* EM_GETLINE: how much there is room for is its first word */
        if (i >= e->lines || !lp) {
            return 0;
        }
        n = line_end(e, i) - e->line[i];
        n = n < *(const uint16_t *)(intptr_t)lp ? n : *(const uint16_t *)(intptr_t)lp;
        copy((wch *)(intptr_t)lp, e->s + e->line[i], n);
        return n;
    case 0xC5: e->limit = wp ? (uint32_t)wp : 0x7FFFFFFEu; return 0;
    case 0xC6: return e->undoable;
    case 0xC7: return undo(e);
    case 0xC9: return line_of(e, (int64_t)wp == -1 ? low(e) : wp > e->n ? e->n : (uint32_t)wp);
    case 0xCB:                       /* EM_SETTABSTOPS: the first is every one's width, in dialog units */
        e->tab = wp && lp ? *(const int32_t *)(intptr_t)lp * e->wide / 4 : e->wide * 8;
        e->tab = e->tab > 0 ? e->tab : 1;
        fit(e, &e->r);
        return 1;
    case 0xCC: e->star = many(e) ? 0 : (wch)wp; caret(e); redraw(e); return 1;
    case 0xCD: forget_undo(e); return 0;
    case 0xCE: return many(e) ? e->top : 0;
    case 0xCF:
        (void)user_restyle(e->wnd, ES_READONLY, wp ? ES_READONLY : 0u);
        redraw(e);
        return 1;
    case 0xD2: return e->star;
    case 0xD3:                       /* EM_SETMARGINS; -1 is what the font would have, which is none here */
        e->margin_l = (wp & 1u) ? (lp & 0xFFFF) == 0xFFFF ? 0 : (int32_t)(lp & 0xFFFF) : e->margin_l;
        e->margin_r = (wp & 2u) ? (lp >> 16 & 0xFFFF) == 0xFFFF ? 0 : (int32_t)(lp >> 16 & 0xFFFF) : e->margin_r;
        fit(e, 0);
        return 0;
    case 0xD4: return e->margin_l | (int64_t)e->margin_r << 16;
    case 0xD5: return e->limit;
    case 0xD6:                       /* EM_POSFROMCHAR */
        if (wp > e->n) {
            return -1;
        }
        p = place(e, (uint32_t)wp);
        return (int64_t)(((uint32_t)p.x & 0xFFFFu) | (uint32_t)p.y << 16);
    case 0xD7:                       /* EM_CHARFROMPOS: and its line above it */
        n = at_point(e, (int16_t)lp, (int16_t)(lp >> 16));
        return (int64_t)((n & 0xFFFFu) | line_of(e, n) << 16);
    default: return 0;
    }
}

static void gone(edit_t *e) {
    (void)SetWindowLongPtrW(e->wnd, 0, 0);
    uh_free(e->s);
    uh_free(e->line);
    uh_free(e->gone);
    uh_free(e);
}

/* A combo box makes its field with itself for a parameter. A program's own edit control may
 * have any parameter there is, so the parent has to be the same one. */
static uint64_t user_combo(uint64_t wnd, const ucreate_t *c) {
    return (uint64_t)(uintptr_t)c->param == c->parent && GetDlgCtrlID(wnd) == 1001 ? c->parent : 0u;
}

static int64_t create(uint64_t wnd, const ucreate_t *c) {
    edit_t *e = uh_alloc(sizeof(*e));

    if (!e) {
        return 0;
    }
    e->wnd = wnd;
    e->combo = user_combo(wnd, c);
    e->limit = 30000;
    e->want_x = -1;
    e->cap = 32;
    e->s = uh_alloc(e->cap * sizeof(wch));
    e->line = uh_alloc(16u * sizeof(*e->line));
    e->lines = 1;
    e->line_cap = 16;
    e->high = e->wide = e->tab = 1;
    e->star = (c->style & (ES_PASSWORD | ES_MULTILINE)) == ES_PASSWORD ? 0x25CFu : 0u;
    (void)SetWindowLongPtrW(wnd, 0, (int64_t)(intptr_t)e);
    if (!e->s || !e->line) {
        gone(e);
        return 0;
    }
    return 1;
}

/* What of a dialog's keys it wants for itself. */
static int64_t wants(const edit_t *e, const umsg_t *m) {
    const uint32_t style = style_of(e);
    int64_t code = DLGC_HASSETSEL | DLGC_WANTCHARS | DLGC_WANTARROWS;

    if ((style & ES_MULTILINE) && !(m && m->msg == WM_KEYDOWN &&
        (m->wp == 9u || m->wp == 0x1Bu || (m->wp == 13u && !(style & ES_WANTRETURN) && GetKeyState(VK_CONTROL) >= 0)))) {
        code |= DLGC_WANTMESSAGE;
    }
    if (e->combo && combo_open(e->combo) && m && m->msg == WM_KEYDOWN && (m->wp == 13u || m->wp == 0x1Bu)) {
        code |= DLGC_WANTMESSAGE;    /* they close the list */
    }
    return code;
}

/* What a program sends beside its EM_ messages, and what the user does. Anything that tells
 * the parent comes last in its branch: the parent may destroy the control in answer. */
static int64_t edit_proc(uint64_t wnd, uint32_t msg, uint64_t wp, int64_t lp) {
    edit_t *e = edit_of(wnd);
    const int32_t x = (int16_t)lp, y = (int16_t)(lp >> 16);
    upaint_t ps;
    uint32_t n;

    if (msg == WM_NCCREATE) {
        return create(wnd, (const ucreate_t *)(intptr_t)lp);
    }
    if (!e) {
        return DefWindowProcW(wnd, msg, wp, lp);
    }
    if (msg >= 0xB0u && msg <= 0xD7u) {
        return message(e, msg, wp, lp);
    }
    switch (msg) {
    case WM_CREATE:
        fit(e, 0);
        set_text(e, (const wch *)((const ucreate_t *)(intptr_t)lp)->name, 0);
        return 0;
    case WM_NCDESTROY:
        gone(e);
        return 0;
    case WM_GETDLGCODE:
        return wants(e, (const umsg_t *)(intptr_t)lp);
    case WM_SIZE:
        fit(e, 0);
        return 0;
    case WM_SETFONT:
        e->font = wp;
        e->tab = 0;
        if (e->focus) {
            (void)DestroyCaret();
        }
        fit(e, 0);
        if (e->focus) {
            (void)CreateCaret(wnd, 0, 1, e->high);
            caret(e);
            (void)ShowCaret(wnd);
        }
        return 0;
    case WM_GETFONT:
        return (int64_t)e->font;
    case WM_SETTEXT:
        set_text(e, (const wch *)(intptr_t)lp, 1);
        return 1;
    case WM_GETTEXTLENGTH:
        return e->n;
    case WM_GETTEXT:
        if (!wp || !lp) {
            return 0;
        }
        n = e->n < wp - 1u ? e->n : (uint32_t)wp - 1u;
        copy((wch *)(intptr_t)lp, e->s, n);
        ((wch *)(intptr_t)lp)[n] = 0;
        return n;
    case WM_ERASEBKGND:
        return 1;                    /* painted whole, at once */
    case WM_PAINT:
        if (wp) {
            paint(e, wp);
        } else {
            (void)BeginPaint(wnd, &ps);
            paint(e, ps.dc);
            (void)EndPaint(wnd, &ps);
        }
        return 0;
    case WM_ENABLE:
        redraw(e);
        return 0;
    case WM_SETFOCUS:
        e->focus = 1;
        (void)CreateCaret(wnd, 0, 1, e->high);
        caret(e);
        (void)ShowCaret(wnd);
        redraw(e);
        notify(e, EN_SETFOCUS);
        return 0;
    case WM_KILLFOCUS:
        e->focus = 0;
        (void)DestroyCaret();
        redraw(e);
        notify(e, EN_KILLFOCUS);
        return 0;
    case WM_KEYDOWN:
        return key(e, (uint32_t)wp) ? 0 : DefWindowProcW(wnd, msg, wp, lp);
    case WM_SYSKEYDOWN:
        return e->combo && combo_key(e->combo, (uint32_t)wp, 1) ? 0 : DefWindowProcW(wnd, msg, wp, lp);
    case WM_CHAR:
        character(e, (wch)wp);
        return 0;
    case WM_LBUTTONDOWN:
        (void)SetFocus(wnd);
        (void)SetCapture(wnd);
        e->drag = 1;
        go(e, at_point(e, x, y), (wp & 4u) != 0u, 0);
        return 0;
    case WM_LBUTTONDBLCLK:           /* a word */
        n = at_point(e, x, y);
        select(e, n < e->n && kind(e->s[n]) ? word(e, n + 1u, 0) : n, word(e, n, 1));
        reveal(e);
        return 0;
    case WM_MOUSEMOVE:
        if (e->drag && at_point(e, x, y) != e->at) {
            go(e, at_point(e, x, y), 1, 0);
        }
        return 0;
    case WM_LBUTTONUP:
        if (e->drag) {
            (void)ReleaseCapture();
        }
        return 0;
    case WM_CAPTURECHANGED:
        e->drag = 0;
        return 0;
    case WM_MOUSEWHEEL:
        if (!many(e)) {
            return DefWindowProcW(wnd, msg, wp, lp);
        }
        scroll_to(e, e->left, clamp((int64_t)e->top - (int16_t)(wp >> 16) * 3 / 120, 0, (int32_t)e->lines > rows(e) ? (int32_t)e->lines - rows(e) : 0));
        return 0;
    case 0x114:
    case 0x115:
        scroll_bar(e, msg == 0x115u, (uint32_t)wp & 0xFFFFu);
        return 0;
    case WM_CONTEXTMENU:
        edit_menu(e, lp);
        return 0;
    case 0x300:                      /* WM_CUT, and what follows it */
    case 0x301:
        if (clip_copy(e) && msg == 0x300u && !(style_of(e) & ES_READONLY)) {
            clear(e);
        }
        return 0;
    case 0x302:
        if (!(style_of(e) & ES_READONLY)) {
            clip_paste(e);
        }
        return 0;
    case 0x303:
        clear(e);
        return 0;
    case 0x304:
        return undo(e);
    default:
        return DefWindowProcW(wnd, msg, wp, lp);
    }
}

int edit_start(void) {
    const uclassex_t c = {.size = sizeof(c), .style = 0x4000u | CS_DBLCLKS, .proc = edit_proc, .wnd_extra = 8,
                          .cursor = 0x10000u + 32513u, .cls_name = u"Edit"};

    return RegisterClassExW(&c) != 0u;
}
