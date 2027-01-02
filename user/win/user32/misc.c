/* SPDX-License-Identifier: GPL-3.0-or-later */
/* user32's small calls (docs/abi/windows.md W9 step 5): edges and the old controls' pictures,
 * text with tabs, the names of keys, the DOS character set, several windows moved at once, and
 * what there is none of here and says so. All of it on the other files' exports. */
#include "vibeos_user32.h"

#define KEYBOARD 0x04090409u         /* the one layout there is: en-US */
#define ERROR_INVALID_DWP_HANDLE 1405u

extern ubool_t TextOutW(uint64_t dc, int32_t x, int32_t y, const wch *s, int32_t n);
extern int32_t SetRectRgn(uint64_t rgn, int32_t l, int32_t t, int32_t r, int32_t b);
extern int32_t GetRgnBox(uint64_t rgn, urect_t *r);
int32_t ToUnicodeEx(uint32_t vk, uint32_t scan, const uint8_t *state, uint16_t *out, int32_t cap, uint32_t flags, uint64_t layout);
int16_t VkKeyScanW(uint16_t c);
uint32_t MapVirtualKeyW(uint32_t code, uint32_t type);
int32_t GetClassNameA(uint64_t wnd, char *out, int32_t cap);
int32_t GetClassNameW(uint64_t wnd, wch *out, int32_t cap);
int32_t MessageBoxExW(uint64_t owner, const wch *text, const wch *title, uint32_t type, uint16_t lang);
int32_t MessageBoxExA(uint64_t owner, const char *text, const char *title, uint32_t type, uint16_t lang);
int32_t LoadStringW(uint64_t inst, uint32_t id, wch *to, int32_t cap);
int32_t LoadStringA(uint64_t inst, uint32_t id, char *to, int32_t cap);
uint64_t GetProcessWindowStation(void);
ubool_t ValidateRect(uint64_t wnd, const urect_t *r);
int32_t ScrollWindowEx(uint64_t wnd, int32_t dx, int32_t dy, const urect_t *area, const urect_t *clip, uint64_t rgn, urect_t *update, uint32_t flags);

/* ---- edges ------------------------------------------------------------------------------------- */

#define BF_LEFT   0x0001u
#define BF_TOP    0x0002u
#define BF_RIGHT  0x0004u
#define BF_BOTTOM 0x0008u
#define BF_MIDDLE 0x0800u
#define BF_SOFT   0x1000u
#define BF_ADJUST 0x2000u
#define BF_FLAT   0x4000u
#define BF_MONO   0x8000u
#define BDR_RAISEDOUTER 1u
#define BDR_SUNKENOUTER 2u
#define BDR_RAISEDINNER 4u
#define BDR_SUNKENINNER 8u

/* One line round, lit from the left above; `r` is then what is inside. */
static void line_round(uint64_t dc, urect_t *r, uint32_t sides, int32_t light, int32_t dark) {
    const urect_t o = *r;

    if (sides & BF_LEFT) {
        (void)FillRect(dc, &(urect_t){o.left, o.top, o.left + 1, o.bottom}, GetSysColorBrush(light));
        r->left++;
    }
    if (sides & BF_TOP) {
        (void)FillRect(dc, &(urect_t){o.left, o.top, o.right, o.top + 1}, GetSysColorBrush(light));
        r->top++;
    }
    if (sides & BF_RIGHT) {
        (void)FillRect(dc, &(urect_t){o.right - 1, o.top, o.right, o.bottom}, GetSysColorBrush(dark));
        r->right--;
    }
    if (sides & BF_BOTTOM) {
        (void)FillRect(dc, &(urect_t){o.left, o.bottom - 1, o.right, o.bottom}, GetSysColorBrush(dark));
        r->bottom--;
    }
}

/* Slanted edges (BF_DIAGONAL) are drawn as straight ones. */
ubool_t DrawEdge(uint64_t dc, urect_t *r, uint32_t edge, uint32_t how) {
    const int soft = (how & BF_SOFT) != 0u;
    urect_t in;

    if (!r) {
        return 0;
    }
    in = *r;
    if (edge & (BDR_RAISEDOUTER | BDR_SUNKENOUTER)) {
        const int up = (edge & BDR_RAISEDOUTER) != 0u;
        const int32_t one = (how & BF_MONO) ? 6 : 16;

        line_round(dc, &in, how, (how & (BF_MONO | BF_FLAT)) ? one : up ? (soft ? 20 : 22) : soft ? 21 : 16,
                   (how & (BF_MONO | BF_FLAT)) ? one : up ? 21 : 20);
    }
    if (edge & (BDR_RAISEDINNER | BDR_SUNKENINNER)) {
        const int up = (edge & BDR_RAISEDINNER) != 0u;
        const int32_t one = (how & BF_MONO) ? 5 : 15;

        line_round(dc, &in, how, (how & (BF_MONO | BF_FLAT)) ? one : up ? (soft ? 22 : 20) : soft ? 16 : 21,
                   (how & (BF_MONO | BF_FLAT)) ? one : up ? 16 : 22);
    }
    if (how & BF_MIDDLE) {
        (void)FillRect(dc, &in, GetSysColorBrush((how & BF_MONO) ? 5 : 15));
    }
    if (how & BF_ADJUST) {
        *r = in;
    }
    return 1;
}

/* ---- the pictures of controls ---------------------------------------------------------------------- */

#define DFC_CAPTION   1u
#define DFC_MENU      2u
#define DFC_SCROLL    3u
#define DFC_BUTTON    4u
#define DFC_POPUPMENU 5u
#define DFCS_INACTIVE 0x0100u
#define DFCS_PUSHED   0x0200u
#define DFCS_CHECKED  0x0400u
#define DFCS_ADJUST   0x2000u
#define DFCS_FLAT     0x4000u

enum { G_UP, G_DOWN, G_LEFT, G_RIGHT, G_CLOSE, G_LINE, G_BOX, G_TWO, G_ASK, G_TICK, G_DOT, G_GRIP, G_NONE };

static void spot(uint64_t dc, int32_t x, int32_t y, int32_t w, int32_t h, uint64_t brush) {
    (void)FillRect(dc, &(urect_t){x, y, x + w, y + h}, brush);
}

/* An arrow: lines of one, three, five pixels, the point first. */
static void arrow(uint64_t dc, int32_t x, int32_t y, int32_t n, int what, uint64_t b) {
    for (int32_t i = 0; i < n; i++) {
        const int32_t at = what == G_UP || what == G_LEFT ? i - n / 2 : n / 2 - i;

        if (what == G_UP || what == G_DOWN) {
            spot(dc, x - i, y + at, 2 * i + 1, 1, b);
        } else {
            spot(dc, x + at, y - i, 1, 2 * i + 1, b);
        }
    }
}

/* In the middle of `r`, as large as there is room for. */
static void glyph(uint64_t dc, const urect_t *r, int what, int32_t colour) {
    const int32_t w = r->right - r->left, h = r->bottom - r->top, m = w < h ? w : h, n = m / 4 > 1 ? m / 4 : 2;
    const int32_t x = r->left + w / 2, y = r->top + h / 2;
    const uint64_t b = GetSysColorBrush(colour);
    const wch ask = '?';

    switch (what) {
    case G_UP: case G_DOWN: case G_LEFT: case G_RIGHT:
        arrow(dc, x, y, n, what, b);
        break;
    case G_CLOSE:
        for (int32_t i = -n; i <= n; i++) {
            spot(dc, x + i, y + i, 2, 1, b);
            spot(dc, x + i, y - i, 2, 1, b);
        }
        break;
    case G_LINE:
        spot(dc, x - n, y + n - 1, 2 * n, 2, b);
        break;
    case G_TWO: case G_BOX:          /* one, or one before another */
        if (what == G_TWO) {
            (void)FrameRect(dc, &(urect_t){x - n + 2, y - n, x + n + 2, y + n}, b);
        }
        (void)FrameRect(dc, &(urect_t){x - n, y - n + (what == G_TWO ? 2 : 0), x + n, y + n + (what == G_TWO ? 2 : 0)}, b);
        spot(dc, x - n, y - n + (what == G_TWO ? 2 : 0), 2 * n, 2, b);
        break;
    case G_ASK: {
        const int32_t was = SetBkMode(dc, 1);
        const uint32_t ink = SetTextColor(dc, GetSysColor(colour));

        (void)TextOutW(dc, x - 4, y - 8, &ask, 1);
        (void)SetTextColor(dc, ink);
        (void)SetBkMode(dc, was);
        break;
    }
    case G_TICK:
        for (int32_t i = 0; i < 2 * n; i++) {
            spot(dc, x - n + i, y + (i < n * 2 / 3 ? i : n * 4 / 3 - i) - n / 3, 1, 3, b);
        }
        break;
    case G_DOT:
        for (int32_t i = -n + 1; i < n; i++) {
            const int32_t half = i == -n + 1 || i == n - 1 ? n - 2 : n - 1;

            spot(dc, x - half, y + i, 2 * half + 1, 1, b);
        }
        break;
    case G_GRIP:
        for (int32_t i = 0; i < 3; i++) {
            for (int32_t k = 0; k <= i; k++) {
                spot(dc, r->right - 3 - 4 * k, r->bottom - 11 + 4 * i, 2, 2, b);
            }
        }
        break;
    default:
        break;
    }
}

static void ring(uint64_t dc, const urect_t *r, int off) {
    const uint64_t old = SelectObject(dc, GetSysColorBrush(off ? 15 : 5));

    (void)Ellipse(dc, r->left, r->top, r->right, r->bottom);
    (void)SelectObject(dc, old);
}

static void button_picture(uint64_t dc, urect_t *r, uint32_t state) {
    const int off = (state & (DFCS_INACTIVE | DFCS_PUSHED)) != 0u, on = (state & DFCS_CHECKED) != 0u;
    const int32_t ink = (state & DFCS_INACTIVE) ? 17 : 8;
    const uint32_t kind = state & 0x1Fu;
    urect_t in = *r;

    if (kind & 0x10u) {              /* one to push */
        (void)DrawEdge(dc, &in, (state & (DFCS_PUSHED | DFCS_CHECKED)) ? BDR_SUNKENOUTER | BDR_SUNKENINNER : BDR_RAISEDOUTER | BDR_RAISEDINNER,
                       0xFu | BF_MIDDLE | BF_ADJUST | BF_SOFT | (state & DFCS_FLAT));
        *r = (state & DFCS_ADJUST) ? in : *r;
        return;
    }
    if (kind & 7u) {                 /* a radio button, or the half of its picture */
        ring(dc, &in, off);
        if (on) {
            glyph(dc, &in, G_DOT, ink);
        }
        return;
    }
    (void)DrawEdge(dc, &in, BDR_SUNKENOUTER | BDR_SUNKENINNER, 0xFu | BF_ADJUST | (state & DFCS_FLAT));
    (void)FillRect(dc, &in, GetSysColorBrush(off || ((kind & 8u) && on) ? 15 : 5));
    if (on) {
        glyph(dc, &in, G_TICK, (kind & 8u) ? 16 : ink);
    }
}

ubool_t DrawFrameControl(uint64_t dc, urect_t *r, uint32_t type, uint32_t state) {
    static const uint8_t caption[5] = {G_CLOSE, G_LINE, G_BOX, G_TWO, G_ASK}, menu[5] = {G_RIGHT, G_TICK, G_DOT, G_NONE, G_LEFT};
    static const uint8_t scroll[9] = {G_UP, G_DOWN, G_LEFT, G_RIGHT, G_NONE, G_DOWN, G_NONE, G_NONE, G_GRIP};
    const uint32_t which = state & 0x1Fu;
    int what = G_NONE;
    urect_t in;

    if (!r || type < DFC_CAPTION || type > DFC_POPUPMENU) {
        return 0;
    }
    in = *r;
    if (type == DFC_BUTTON) {
        button_picture(dc, r, state);
        return 1;
    }
    if (type == DFC_CAPTION) {
        what = which < 5u ? caption[which] : G_NONE;
    } else if (type == DFC_SCROLL) {
        what = which < 9u ? scroll[which] : G_NONE;
    } else {
        what = which < 5u ? menu[which] : G_NONE;
    }
    if (type == DFC_MENU || type == DFC_POPUPMENU) {   /* black on white, for a mask */
        (void)FillRect(dc, &in, GetSysColorBrush(type == DFC_MENU ? 5 : 4));
    } else if (what == G_GRIP) {
        (void)FillRect(dc, &in, GetSysColorBrush(15));
    } else {
        (void)DrawEdge(dc, &in, (state & DFCS_PUSHED) ? BDR_SUNKENOUTER | BDR_SUNKENINNER : BDR_RAISEDOUTER | BDR_RAISEDINNER,
                       0xFu | BF_MIDDLE | BF_ADJUST | (state & DFCS_FLAT));
        if (state & DFCS_PUSHED) {
            (void)OffsetRect(&in, 1, 1);
        }
    }
    glyph(dc, &in, what, what == G_GRIP ? 16 : (state & DFCS_INACTIVE) ? 17 : 8);
    return 1;
}

/* ---- text with tabs ----------------------------------------------------------------------------------- */

static int32_t extent(uint64_t dc, const wch *s, int32_t n, int32_t *high) {
    upoint_t size = {0, 0};

    (void)GetTextExtentPoint32W(dc, s, n, &size);
    *high = size.y > *high ? size.y : *high;
    return size.x;
}

/* Where the next tab after `x` is: of the program's own, then every so many, of which the one
 * it gave alone is the measure, or eight characters. */
static int32_t next_tab(int32_t x, int32_t n, const int32_t *tabs, int32_t eight) {
    const int32_t every = n == 1 && tabs[0] > 0 ? tabs[0] : eight;

    for (int32_t i = 0; n > 1 && i < n; i++) {
        const int32_t at = tabs[i] < 0 ? -tabs[i] : tabs[i];

        if (at > x) {
            return at;
        }
    }
    return every > 0 ? (x / every + 1) * every : x;
}

static uint32_t tabbed(uint64_t dc, int32_t x, int32_t y, const wch *s, int32_t n, int32_t count, const int32_t *tabs, int32_t from, int draw) {
    static const wch letters[] = u"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ";
    int32_t high = 0, eight, at = x;

    if (!s || n < 0 || (count > 0 && !tabs)) {
        uh_error(UERR_INVALID_PARAMETER);
        return 0;
    }
    eight = (extent(dc, letters, 52, &high) + 26) / 52 * 8;
    for (int32_t i = 0; i < n;) {
        int32_t to = i;

        while (to < n && s[to] != '\t') {
            to++;
        }
        if (to > i) {
            if (draw) {
                (void)TextOutW(dc, at, y, s + i, to - i);
            }
            at += extent(dc, s + i, to - i, &high);
        }
        if (to < n) {
            at = from + next_tab(at - from, count, tabs, eight);
            to++;
        }
        i = to;
    }
    return ((uint32_t)(at - x) & 0xFFFFu) | (uint32_t)high << 16;
}

static uint32_t tabbed_ansi(uint64_t dc, int32_t x, int32_t y, const char *s, int32_t n, int32_t count, const int32_t *tabs, int32_t from, int draw) {
    wch *w = s && n >= 0 ? uh_alloc(((size_t)n + 1u) * sizeof(*w)) : NULL;
    uint32_t r;

    for (int32_t i = 0; w && i < n; i++) {
        w[i] = user_wide(s[i]);
    }
    r = tabbed(dc, x, y, w, n, count, tabs, from, draw);
    uh_free(w);
    return r;
}

uint32_t TabbedTextOutW(uint64_t dc, int32_t x, int32_t y, const wch *s, int32_t n, int32_t count, const int32_t *tabs, int32_t from) { return tabbed(dc, x, y, s, n, count, tabs, from, 1); }
uint32_t TabbedTextOutA(uint64_t dc, int32_t x, int32_t y, const char *s, int32_t n, int32_t count, const int32_t *tabs, int32_t from) { return tabbed_ansi(dc, x, y, s, n, count, tabs, from, 1); }
uint32_t GetTabbedTextExtentW(uint64_t dc, const wch *s, int32_t n, int32_t count, const int32_t *tabs) { return tabbed(dc, 0, 0, s, n, count, tabs, 0, 0); }
uint32_t GetTabbedTextExtentA(uint64_t dc, const char *s, int32_t n, int32_t count, const int32_t *tabs) { return tabbed_ansi(dc, 0, 0, s, n, count, tabs, 0, 0); }

/* ---- rectangles and regions ------------------------------------------------------------------------------ */

/* What is left of `a`, when that is a rectangle still. */
ubool_t SubtractRect(urect_t *to, const urect_t *a, const urect_t *b) {
    urect_t r, both;

    if (!to || !a || !b) {
        return 0;
    }
    r = *a;
    if (IntersectRect(&both, a, b)) {
        if (both.top == r.top && both.bottom == r.bottom) {
            if (both.left == r.left) {
                r.left = both.right;
            } else if (both.right == r.right) {
                r.right = both.left;
            }
        } else if (both.left == r.left && both.right == r.right) {
            if (both.top == r.top) {
                r.top = both.bottom;
            } else if (both.bottom == r.bottom) {
                r.bottom = both.top;
            }
        }
    }
    *to = IsRectEmpty(&r) ? (urect_t){0, 0, 0, 0} : r;
    return !IsRectEmpty(to);
}

#define NULLREGION   1
#define SIMPLEREGION 2

/* What has to be drawn again is kept as one rectangle: of a region, the one it is in. */
ubool_t InvalidateRgn(uint64_t wnd, uint64_t rgn, ubool_t erase) {
    urect_t r;

    if (!rgn) {
        return InvalidateRect(wnd, NULL, erase);
    }
    return GetRgnBox(rgn, &r) <= NULLREGION ? IsWindow(wnd) : InvalidateRect(wnd, &r, erase);
}

/* And for the same reason only a rectangle is good again. */
ubool_t ValidateRgn(uint64_t wnd, uint64_t rgn) {
    urect_t r;

    if (!rgn) {
        return ValidateRect(wnd, NULL);
    }
    return GetRgnBox(rgn, &r) == SIMPLEREGION ? ValidateRect(wnd, &r) : IsWindow(wnd);
}

int32_t GetUpdateRgn(uint64_t wnd, uint64_t rgn, ubool_t erase) {
    urect_t r;

    if (!IsWindow(wnd)) {
        return 0;
    }
    if (!GetUpdateRect(wnd, &r, erase)) {
        r = (urect_t){0, 0, 0, 0};
    }
    return !SetRectRgn(rgn, r.left, r.top, r.right, r.bottom) ? 0 : IsRectEmpty(&r) ? NULLREGION : SIMPLEREGION;
}

ubool_t ScrollDC(uint64_t dc, int32_t dx, int32_t dy, const urect_t *area, const urect_t *clip, uint64_t rgn, urect_t *update) {
    urect_t from, to;

    if (!area && !clip) {
        uh_error(UERR_INVALID_PARAMETER);
        return 0;
    }
    from = area ? *area : *clip;
    to = from;
    (void)OffsetRect(&to, dx, dy);
    if (clip) {
        (void)IntersectRect(&to, &to, clip);
    }
    if (!IsRectEmpty(&to) && !BitBlt(dc, to.left, to.top, to.right - to.left, to.bottom - to.top, dc, to.left - dx, to.top - dy, 0x00CC0020u /* SRCCOPY */)) {
        return 0;
    }
    (void)SubtractRect(&from, &from, &to);   /* moved both ways the rest has a corner, and is all of it */
    if (update) {
        *update = from;
    }
    if (rgn) {
        (void)SetRectRgn(rgn, from.left, from.top, from.right, from.bottom);
    }
    return 1;
}

/* ---- several windows at once ---------------------------------------------------------------------------- */

typedef struct { uint64_t wnd, after; int32_t x, y, w, h; uint32_t flags; } place_t;
typedef struct places { struct places *next; uint64_t self; uint32_t n, cap; place_t *p; } places_t;
static places_t *g_places;
static uint64_t g_places_last = 0x30000u;

/* Out of the list, for as long as somebody has it. */
static places_t *places_out(uint64_t h) {
    places_t *l = NULL;

    uh_lock();
    for (places_t **at = &g_places; *at; at = &(*at)->next) {
        if ((*at)->self == h) {
            l = *at;
            *at = l->next;
            break;
        }
    }
    uh_unlock();
    if (!l) {
        uh_error(ERROR_INVALID_DWP_HANDLE);
    }
    return l;
}

static void places_in(places_t *l) {
    uh_lock();
    l->next = g_places;
    g_places = l;
    uh_unlock();
}

uint64_t BeginDeferWindowPos(int32_t n) {
    places_t *l = n >= 0 ? uh_alloc(sizeof(*l)) : NULL;
    uint64_t self;

    if (!l) {
        uh_error(n < 0 ? UERR_INVALID_PARAMETER : UERR_NOT_ENOUGH_MEMORY);
        return 0;
    }
    uh_lock();
    self = l->self = ++g_places_last;
    uh_unlock();
    places_in(l);
    return self;
}

uint64_t DeferWindowPos(uint64_t h, uint64_t wnd, uint64_t after, int32_t x, int32_t y, int32_t w, int32_t high, uint32_t flags) {
    places_t *l;

    if (!IsWindow(wnd) || !(l = places_out(h))) {
        return 0;
    }
    if (l->n == l->cap) {            /* the number Begin was told is only a guess */
        const uint32_t cap = l->cap ? l->cap * 2u : 8u;
        place_t *p = uh_alloc(cap * sizeof(*p));

        if (!p) {
            uh_free(l->p);
            uh_free(l);
            uh_error(UERR_NOT_ENOUGH_MEMORY);
            return 0;
        }
        for (uint32_t i = 0; i < l->n; i++) {
            p[i] = l->p[i];
        }
        uh_free(l->p);
        l->p = p;
        l->cap = cap;
    }
    l->p[l->n++] = (place_t){wnd, after, x, y, w, high, flags};
    places_in(l);
    return h;
}

ubool_t EndDeferWindowPos(uint64_t h) {
    places_t *l = places_out(h);
    ubool_t all = l != NULL;

    for (uint32_t i = 0; l && i < l->n; i++) {
        const place_t *p = &l->p[i];

        all &= SetWindowPos(p->wnd, p->after, p->x, p->y, p->w, p->h, p->flags);
    }
    if (l) {
        uh_free(l->p);
        uh_free(l);
    }
    return all;
}

/* ---- keys by name ------------------------------------------------------------------------------------------ */

static const char *key_name(uint32_t scan, int far, int either) {
    static const struct { uint8_t scan, far; const char *name; } all[] = {
        {0x01, 0, "Esc"}, {0x0E, 0, "Backspace"}, {0x0F, 0, "Tab"}, {0x1C, 0, "Enter"}, {0x1D, 0, "Ctrl"}, {0x2A, 0, "Shift"},
        {0x36, 0, "Right Shift"}, {0x37, 0, "Num *"}, {0x38, 0, "Alt"}, {0x39, 0, "Space"}, {0x3A, 0, "Caps Lock"},
        {0x3B, 0, "F1"}, {0x3C, 0, "F2"}, {0x3D, 0, "F3"}, {0x3E, 0, "F4"}, {0x3F, 0, "F5"}, {0x40, 0, "F6"}, {0x41, 0, "F7"},
        {0x42, 0, "F8"}, {0x43, 0, "F9"}, {0x44, 0, "F10"}, {0x45, 0, "Pause"}, {0x46, 0, "Scroll Lock"}, {0x47, 0, "Num 7"},
        {0x48, 0, "Num 8"}, {0x49, 0, "Num 9"}, {0x4A, 0, "Num -"}, {0x4B, 0, "Num 4"}, {0x4C, 0, "Num 5"}, {0x4D, 0, "Num 6"},
        {0x4E, 0, "Num +"}, {0x4F, 0, "Num 1"}, {0x50, 0, "Num 2"}, {0x51, 0, "Num 3"}, {0x52, 0, "Num 0"}, {0x53, 0, "Num Del"},
        {0x57, 0, "F11"}, {0x58, 0, "F12"}, {0x1C, 1, "Num Enter"}, {0x1D, 1, "Right Ctrl"}, {0x35, 1, "Num /"},
        {0x37, 1, "Prnt Scrn"}, {0x38, 1, "Right Alt"}, {0x45, 1, "Num Lock"}, {0x46, 1, "Break"}, {0x47, 1, "Home"}, {0x48, 1, "Up"},
        {0x49, 1, "Page Up"}, {0x4B, 1, "Left"}, {0x4D, 1, "Right"}, {0x4F, 1, "End"}, {0x50, 1, "Down"}, {0x51, 1, "Page Down"},
        {0x52, 1, "Insert"}, {0x53, 1, "Delete"}, {0x5B, 1, "Left Windows"}, {0x5C, 1, "Right Windows"}, {0x5D, 1, "Application"}};

    if (either && (scan == 0x36u || ((scan == 0x1Du || scan == 0x38u) && far))) {   /* which side is not asked */
        scan = scan == 0x36u ? 0x2Au : scan;
        far = 0;
    }
    for (uint32_t i = 0; i < sizeof(all) / sizeof(all[0]); i++) {
        if (all[i].scan == scan && all[i].far == far) {
            return all[i].name;
        }
    }
    return NULL;
}

/* Of a key's message, whose lParam says which it was; the number of letters. */
static int32_t key_text(int32_t lp, void *to, int32_t cap, int wide) {
    const uint32_t scan = (uint32_t)lp >> 16 & 0xFFu;
    const char *name = key_name(scan, (lp >> 24) & 1, (lp >> 25) & 1);
    char one[2] = {0, 0};
    int32_t n = 0;

    if (!to || cap <= 0) {
        return 0;
    }
    if (!name && !((lp >> 24) & 1)) {   /* any other is called what it types */
        one[0] = (char)MapVirtualKeyW(MapVirtualKeyW(scan, 1), 2);
        name = one[0] ? one : NULL;
    }
    for (; name && n < cap - 1 && name[n]; n++) {
        if (wide) {
            ((wch *)to)[n] = (uint8_t)name[n];
        } else {
            ((char *)to)[n] = name[n];
        }
    }
    if (wide) {
        ((wch *)to)[n] = 0;
    } else {
        ((char *)to)[n] = 0;
    }
    return n;
}
int32_t GetKeyNameTextW(int32_t lp, wch *to, int32_t cap) { return key_text(lp, to, cap, 1); }
int32_t GetKeyNameTextA(int32_t lp, char *to, int32_t cap) { return key_text(lp, to, cap, 0); }

uint32_t MapVirtualKeyA(uint32_t code, uint32_t type) { return MapVirtualKeyW(code, type); }
uint32_t MapVirtualKeyExA(uint32_t code, uint32_t type, uint64_t layout) { (void)layout; return MapVirtualKeyW(code, type); }
uint32_t MapVirtualKeyExW(uint32_t code, uint32_t type, uint64_t layout) { (void)layout; return MapVirtualKeyW(code, type); }
int16_t VkKeyScanA(char c) { return VkKeyScanW(user_wide(c)); }
int16_t VkKeyScanExA(char c, uint64_t layout) { (void)layout; return VkKeyScanW(user_wide(c)); }
int16_t VkKeyScanExW(wch c, uint64_t layout) { (void)layout; return VkKeyScanW(c); }

int32_t ToAsciiEx(uint32_t vk, uint32_t scan, const uint8_t *state, uint16_t *out, uint32_t flags, uint64_t layout) {
    wch c[2];
    int32_t n = out ? ToUnicodeEx(vk, scan, state, c, 2, flags, layout) : 0;

    if (n == 1) {
        *out = (uint8_t)user_ansi(c[0]);
    }
    return n;
}
int32_t ToAscii(uint32_t vk, uint32_t scan, const uint8_t *state, uint16_t *out, uint32_t flags) { return ToAsciiEx(vk, scan, state, out, flags, 0); }

uint64_t LoadKeyboardLayoutA(const char *name, uint32_t flags) { (void)name, (void)flags; return KEYBOARD; }
uint64_t LoadKeyboardLayoutW(const wch *name, uint32_t flags) { (void)name, (void)flags; return KEYBOARD; }
uint64_t ActivateKeyboardLayout(uint64_t layout, uint32_t flags) { (void)layout, (void)flags; return KEYBOARD; }
ubool_t UnloadKeyboardLayout(uint64_t layout) { (void)layout; return 0; }   /* the last one stays */
int32_t GetKeyboardLayoutList(int32_t n, uint64_t *to) {
    if (n > 0 && to) {
        to[0] = KEYBOARD;
    }
    return 1;
}
ubool_t GetKeyboardLayoutNameW(wch *to) {
    for (uint32_t i = 0; to && i < 9u; i++) {
        to[i] = (uint8_t)"00000409"[i];
    }
    return to != NULL;
}
ubool_t GetKeyboardLayoutNameA(char *to) {
    for (uint32_t i = 0; to && i < 9u; i++) {
        to[i] = "00000409"[i];
    }
    return to != NULL;
}
int32_t GetKeyboardType(int32_t what) { return what == 0 ? 4 : what == 2 ? 12 : 0; }   /* of 101 keys, twelve of them F */

/* ---- the DOS character set --------------------------------------------------------------------------------- */

static const uint16_t g_dos[128] = {   /* code page 437, from 0x80 */
    0x00C7, 0x00FC, 0x00E9, 0x00E2, 0x00E4, 0x00E0, 0x00E5, 0x00E7, 0x00EA, 0x00EB, 0x00E8, 0x00EF, 0x00EE, 0x00EC, 0x00C4, 0x00C5,
    0x00C9, 0x00E6, 0x00C6, 0x00F4, 0x00F6, 0x00F2, 0x00FB, 0x00F9, 0x00FF, 0x00D6, 0x00DC, 0x00A2, 0x00A3, 0x00A5, 0x20A7, 0x0192,
    0x00E1, 0x00ED, 0x00F3, 0x00FA, 0x00F1, 0x00D1, 0x00AA, 0x00BA, 0x00BF, 0x2310, 0x00AC, 0x00BD, 0x00BC, 0x00A1, 0x00AB, 0x00BB,
    0x2591, 0x2592, 0x2593, 0x2502, 0x2524, 0x2561, 0x2562, 0x2556, 0x2555, 0x2563, 0x2551, 0x2557, 0x255D, 0x255C, 0x255B, 0x2510,
    0x2514, 0x2534, 0x252C, 0x251C, 0x2500, 0x253C, 0x255E, 0x255F, 0x255A, 0x2554, 0x2569, 0x2566, 0x2560, 0x2550, 0x256C, 0x2567,
    0x2568, 0x2564, 0x2565, 0x2559, 0x2558, 0x2552, 0x2553, 0x256B, 0x256A, 0x2518, 0x250C, 0x2588, 0x2584, 0x258C, 0x2590, 0x2580,
    0x03B1, 0x00DF, 0x0393, 0x03C0, 0x03A3, 0x03C3, 0x00B5, 0x03C4, 0x03A6, 0x0398, 0x03A9, 0x03B4, 0x221E, 0x03C6, 0x03B5, 0x2229,
    0x2261, 0x00B1, 0x2265, 0x2264, 0x2320, 0x2321, 0x00F7, 0x2248, 0x00B0, 0x2219, 0x00B7, 0x221A, 0x207F, 0x00B2, 0x25A0, 0x00A0};

static char to_dos(wch c) {
    if (c < 0x80u) {
        return (char)c;
    }
    for (uint32_t i = 0; i < 128u; i++) {
        if (g_dos[i] == c) {
            return (char)(0x80u + i);
        }
    }
    return '?';
}
static wch of_dos(char c) { return (uint8_t)c < 0x80u ? (uint8_t)c : g_dos[(uint8_t)c - 0x80u]; }

/* In place too: a character of one is never longer than of the other. */
ubool_t CharToOemBuffA(const char *s, char *to, uint32_t n) {
    for (uint32_t i = 0; s && to && i < n; i++) {
        to[i] = to_dos(user_wide(s[i]));
    }
    return s && to;
}
ubool_t CharToOemBuffW(const wch *s, char *to, uint32_t n) {
    for (uint32_t i = 0; s && to && i < n; i++) {
        to[i] = to_dos(s[i]);
    }
    return s && to;
}
ubool_t OemToCharBuffA(const char *s, char *to, uint32_t n) {
    for (uint32_t i = 0; s && to && i < n; i++) {
        to[i] = user_ansi(of_dos(s[i]));
    }
    return s && to;
}
ubool_t OemToCharBuffW(const char *s, wch *to, uint32_t n) {
    for (uint32_t i = 0; s && to && i < n; i++) {
        to[i] = of_dos(s[i]);
    }
    return s && to;
}

static uint32_t length(const char *s) {
    uint32_t n = 0;

    while (s && s[n]) {
        n++;
    }
    return n + 1u;
}
ubool_t CharToOemA(const char *s, char *to) { return CharToOemBuffA(s, to, length(s)); }
ubool_t OemToCharA(const char *s, char *to) { return OemToCharBuffA(s, to, length(s)); }
ubool_t OemToCharW(const char *s, wch *to) { return OemToCharBuffW(s, to, length(s)); }
ubool_t CharToOemW(const wch *s, char *to) {
    uint32_t n = 0;

    while (s && s[n]) {
        n++;
    }
    return CharToOemBuffW(s, to, n + 1u);
}

/* ---- the rest -------------------------------------------------------------------------------------------------- */

typedef struct {
    uint32_t size;
    uint64_t owner, inst;
    const void *text, *title;
    uint32_t style;
    uint64_t icon, help;
    void *proc;
    uint32_t lang;
} uboxparams_t;                      /* MSGBOXPARAMS */
_Static_assert(sizeof(uboxparams_t) == 80, "MSGBOXPARAMS");

/* A text may be a number, of a string in the program. Its own icon is drawn as information. */
int32_t MessageBoxIndirectW(const uboxparams_t *p) {
    wch text[512], title[128];
    const wch *s, *h;

    if (!p) {
        return 0;
    }
    s = p->text;
    h = p->title;
    if ((uintptr_t)s - 1u < 0xFFFFu) {
        s = LoadStringW(p->inst, (uint32_t)(uintptr_t)s, text, 512) ? text : NULL;
    }
    if ((uintptr_t)h - 1u < 0xFFFFu) {
        h = LoadStringW(p->inst, (uint32_t)(uintptr_t)h, title, 128) ? title : NULL;
    }
    return MessageBoxExW(p->owner, s, h, (p->style & 0xF0u) == 0x80u ? (p->style & ~0xF0u) | 0x40u : p->style, (uint16_t)p->lang);
}
int32_t MessageBoxIndirectA(const uboxparams_t *p) {
    char text[512], title[128];
    const char *s, *h;

    if (!p) {
        return 0;
    }
    s = p->text;
    h = p->title;
    if ((uintptr_t)s - 1u < 0xFFFFu) {
        s = LoadStringA(p->inst, (uint32_t)(uintptr_t)s, text, 512) ? text : NULL;
    }
    if ((uintptr_t)h - 1u < 0xFFFFu) {
        h = LoadStringA(p->inst, (uint32_t)(uintptr_t)h, title, 128) ? title : NULL;
    }
    return MessageBoxExA(p->owner, s, h, (p->style & 0xF0u) == 0x80u ? (p->style & ~0xF0u) | 0x40u : p->style, (uint16_t)p->lang);
}

/* Pressed at `from`, on the screen: is it pulled away, or let go where it is? */
ubool_t DragDetect(uint64_t wnd, upoint_t from) {
    ubool_t pulled = 0;
    umsg_t m;

    (void)SetCapture(wnd);
    while (GetCapture() == wnd && GetMessageW(&m, 0, 0, 0) > 0) {
        const int32_t dx = m.pt.x - from.x, dy = m.pt.y - from.y;

        if (m.msg == WM_LBUTTONUP || (m.msg == WM_KEYDOWN && m.wp == 0x1Bu)) {
            break;
        }
        if (m.msg == WM_MOUSEMOVE) {
            if (dx > 4 || dx < -4 || dy > 4 || dy < -4) {
                pulled = 1;
                break;
            }
        } else {
            (void)TranslateMessage(&m);
            (void)DispatchMessageW(&m);
        }
    }
    (void)ReleaseCapture();
    return pulled;
}

/* It is there, or gone, at once: nothing moves here. */
ubool_t AnimateWindow(uint64_t wnd, uint32_t ms, uint32_t how) {
    (void)ms;
    return IsWindow(wnd) ? ((void)ShowWindow(wnd, (how & 0x10000u) ? 0 : (how & 0x20000u) ? 5 : 8), 1) : 0;
}
ubool_t OpenIcon(uint64_t wnd) { return IsWindow(wnd) ? ((void)ShowWindow(wnd, 9), 1) : 0; }

/* DCX_WINDOW is all of it; what it is not to draw in, a program says with a region of its own. */
uint64_t GetDCEx(uint64_t wnd, uint64_t rgn, uint32_t flags) {
    (void)rgn;
    return (flags & 1u) ? GetWindowDC(wnd) : GetDC(wnd);
}

uint32_t RealGetWindowClassA(uint64_t wnd, char *to, uint32_t cap) { return (uint32_t)GetClassNameA(wnd, to, (int32_t)(cap & 0x7FFFFFFFu)); }
uint32_t RealGetWindowClassW(uint64_t wnd, wch *to, uint32_t cap) { return (uint32_t)GetClassNameW(wnd, to, (int32_t)(cap & 0x7FFFFFFFu)); }

/* The window station and the desktop, by name or whether they can be seen: a C library asks
 * before it shows a box. */
static ubool_t object_is(uint64_t h, int32_t what, void *to, uint32_t cap, uint32_t *need, int wide) {
    const char *name = h == (uint64_t)GetProcessWindowStation() ? "WinSta0" : "Default";
    const char *kind = h == (uint64_t)GetProcessWindowStation() ? "WindowStation" : "Desktop";
    const char *s = what == 2 ? name : what == 3 ? kind : NULL;
    const uint32_t each = wide ? 2u : 1u, size = what == 1 ? 12u : s ? length(s) * each : 0u;

    if (need) {
        *need = size;
    }
    if (!size || cap < size || !to) {
        uh_error(size ? UERR_INSUFFICIENT_BUFFER : UERR_INVALID_PARAMETER);
        return 0;
    }
    if (!s) {                        /* USEROBJECTFLAGS: WSF_VISIBLE */
        ((uint32_t *)to)[0] = ((uint32_t *)to)[1] = 0;
        ((uint32_t *)to)[2] = 1;
        return 1;
    }
    for (uint32_t i = 0; i < size / each; i++) {
        if (wide) {
            ((wch *)to)[i] = (uint8_t)s[i];
        } else {
            ((char *)to)[i] = s[i];
        }
    }
    return 1;
}
ubool_t GetUserObjectInformationW(uint64_t h, int32_t what, void *to, uint32_t cap, uint32_t *need) { return object_is(h, what, to, cap, need, 1); }
ubool_t GetUserObjectInformationA(uint64_t h, int32_t what, void *to, uint32_t cap, uint32_t *need) { return object_is(h, what, to, cap, need, 0); }

/* These the compositor has no word for, and a program goes on without: a title that blinks - the
 * answer is whether it is in front - one that is seen through, one that is not a rectangle. */
ubool_t FlashWindow(uint64_t wnd, ubool_t on) { (void)on; return IsWindow(wnd) && GetActiveWindow() == wnd; }
ubool_t FlashWindowEx(const void *f) { return f && FlashWindow(((const uint64_t *)f)[1], 0); }
ubool_t SetLayeredWindowAttributes(uint64_t wnd, uint32_t key, uint8_t alpha, uint32_t flags) { (void)key, (void)alpha, (void)flags; return IsWindow(wnd); }
int32_t SetWindowRgn(uint64_t wnd, uint64_t rgn, ubool_t draw) {
    (void)draw;
    if (!IsWindow(wnd)) {
        return 0;
    }
    if (rgn) {
        (void)DeleteObject(rgn);     /* it is the system's from here */
    }
    return 1;
}
int32_t GetWindowRgn(uint64_t wnd, uint64_t rgn) { (void)wnd, (void)rgn; return 0; }   /* it has none */

/* And these there is nobody to ask of, or to tell. */
ubool_t RegisterHotKey(uint64_t wnd, int32_t id, uint32_t mods, uint32_t vk) { (void)wnd, (void)id, (void)mods, (void)vk; uh_error(1409u); return 0; }
ubool_t UnregisterHotKey(uint64_t wnd, int32_t id) { (void)wnd, (void)id; uh_error(1419u); return 0; }
uint64_t SetWinEventHook(uint32_t lo, uint32_t hi, uint64_t mod, void *proc, uint32_t pid, uint32_t tid, uint32_t flags) { (void)lo, (void)hi, (void)mod, (void)proc, (void)pid, (void)tid, (void)flags; return 0; }
ubool_t UnhookWinEvent(uint64_t h) { (void)h; return 0; }
void NotifyWinEvent(uint32_t what, uint64_t wnd, int32_t object, int32_t child) { (void)what, (void)wnd, (void)object, (void)child; }
uint32_t WaitForInputIdle(uint64_t process, uint32_t ms) { (void)process, (void)ms; return 0; }
ubool_t ExitWindowsEx(uint32_t how, uint32_t why) { (void)how, (void)why; uh_error(1314u); return 0; }   /* ERROR_PRIVILEGE_NOT_HELD */
ubool_t IsHungAppWindow(uint64_t wnd) { (void)wnd; return 0; }
ubool_t AllowSetForegroundWindow(uint32_t pid) { (void)pid; return 1; }
ubool_t LockSetForegroundWindow(uint32_t how) { (void)how; return 1; }
ubool_t GetProcessDefaultLayout(uint32_t *to) { return to ? (*to = 0, 1) : 0; }
ubool_t SetProcessDefaultLayout(uint32_t to) { return to == 0u; }   /* from right to left nothing is drawn yet */
ubool_t ShutdownBlockReasonCreate(uint64_t wnd, const wch *why) { (void)why; return IsWindow(wnd); }
ubool_t ShutdownBlockReasonDestroy(uint64_t wnd) { return IsWindow(wnd); }
void DisableProcessWindowsGhosting(void) { }
uint32_t GetGuiResources(uint64_t process, uint32_t what) { (void)process, (void)what; return 0; }
