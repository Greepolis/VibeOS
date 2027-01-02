/* SPDX-License-Identifier: GPL-3.0-or-later */
/* What user32 draws by itself, on gdi32 (docs/abi/windows.md W9 step 3): the system's
 * colours, rectangles, a class's background and text in a rectangle. */

#include "vibeos_screen.h"
#include "vibeos_user32.h"

extern ubool_t PatBlt(uint64_t dc, int32_t x, int32_t y, int32_t w, int32_t h, uint32_t rop);
extern ubool_t TextOutW(uint64_t dc, int32_t x, int32_t y, const wch *s, int32_t n);
extern ubool_t GetTextExtentExPointW(uint64_t dc, const wch *s, int32_t n, int32_t most, int32_t *fit, int32_t *ends, upoint_t *size);
extern uint32_t GetTextColor(uint64_t dc);
extern int32_t IntersectClipRect(uint64_t dc, int32_t l, int32_t t, int32_t r, int32_t b);

/* ---- device contexts of windows ------------------------------------------------------------ */

/* The screen is gdi32's display DC, which draws nowhere. So does a window's that is not shown,
 * or with no compositor; any other draws in the window's picture. */
extern uint64_t CreateDCA(const char *driver, const char *device, const char *port, const void *mode);
extern ubool_t vibeos_gdi_window(uint64_t dc, void *bits, int32_t stride, const urect_t *seen, const urect_t *hidden, uint32_t n);
extern void vibeos_gdi_screen(int32_t w, int32_t h);

typedef struct held {
    struct held *next;
    uint64_t dc, wnd;
    uint32_t tid;
    void *canvas;
} held_t;
static held_t *g_held;               /* the contexts nobody has released yet */

static uint64_t window_dc(uint64_t wnd, const urect_t *only, int whole) {
    uint64_t dc = CreateDCA("DISPLAY", 0, 0, 0);
    held_t *h = dc ? uh_alloc(sizeof(*h)) : 0;
    uplace_t p;

    if (!h || !user_place(wnd, &p, whole)) {
        uh_free(h);
        return dc;
    }
    if (only) {
        p.seen.left = only->left > p.seen.left ? only->left : p.seen.left;
        p.seen.top = only->top > p.seen.top ? only->top : p.seen.top;
        p.seen.right = only->right < p.seen.right ? only->right : p.seen.right;
        p.seen.bottom = only->bottom < p.seen.bottom ? only->bottom : p.seen.bottom;
    }
    {
        canvas_t *c = p.canvas;
        const int32_t off = (p.y * c->w + p.x) * 4;

        /* The window may have got another size since its picture was taken. */
        p.seen.right = p.seen.right < c->w - p.x ? p.seen.right : c->w - p.x;
        p.seen.bottom = p.seen.bottom < c->h - p.y ? p.seen.bottom : c->h - p.y;
        (void)vibeos_gdi_window(dc, (uint8_t *)c->px + off, c->w * 4, &p.seen, p.hidden, p.n);
    }
    uh_free(p.hidden);
    h->dc = dc;
    h->wnd = wnd;
    h->tid = uh_tid();
    h->canvas = p.canvas;
    uh_lock();
    h->next = g_held;
    g_held = h;
    uh_unlock();
    return dc;
}

static void dc_over(uint64_t dc) {
    held_t **at, *h;

    uh_lock();
    for (at = &g_held; (h = *at) != 0 && h->dc != dc; at = &h->next) {
    }
    if (h) {
        *at = h->next;
    }
    uh_unlock();
    if (h) {
        user_drawn(h->wnd, h->canvas, 0);
        uh_free(h);
    }
}

/* What was drawn through a context a program keeps - CS_OWNDC - is seen here. */
void uh_idle(void) {
    const uint32_t me = uh_tid();

    for (uint32_t i = 0;; i++) {
        uint32_t k = 0;
        uint64_t wnd = 0;
        void *canvas = 0;

        uh_lock();
        for (held_t *h = g_held; h; h = h->next) {
            if (h->tid == me && k++ == i) {
                wnd = h->wnd;
                canvas = h->canvas;
            }
        }
        uh_unlock();
        if (!canvas) {
            return;
        }
        user_drawn(wnd, canvas, 1);
    }
}

uint64_t GetDC(uint64_t wnd) {
    if (wnd != 0u && !user_is_window(wnd)) {
        uh_error(UERR_INVALID_WINDOW);
        return 0;
    }
    return window_dc(wnd, 0, 0);
}

/* From the window's corner; of a top-level one the frame is the compositor's, and not seen. */
uint64_t GetWindowDC(uint64_t wnd) { return user_is_window(wnd) ? window_dc(wnd, 0, 1) : GetDC(wnd); }

int32_t ReleaseDC(uint64_t wnd, uint64_t dc) {
    (void)wnd;
    dc_over(dc);
    return DeleteDC(dc) ? 1 : 0;
}

uint64_t uh_dc(uint64_t wnd, const urect_t *only) { return window_dc(wnd, only, 0); }
void uh_dc_done(uint64_t wnd, uint64_t dc) { (void)ReleaseDC(wnd, dc); }
void uh_screen_size(int32_t w, int32_t h) { vibeos_gdi_screen(w, h); }

/* ---- colours and rectangles ---------------------------------------------------------------- */

#define PATCOPY   0x00F00021u
#define DSTINVERT 0x00550009u

/* Windows 10's, as it comes: COLOR_SCROLLBAR to COLOR_MENUBAR. */
static uint32_t g_colours[31] = {
    0xC8C8C8, 0x000000, 0xD1B499, 0xDBCDBF, 0xF0F0F0, 0xFFFFFF, 0x646464, 0x000000, 0x000000, 0x000000, 0xB4B4B4,
    0xFCF7F4, 0xABABAB, 0xD77800, 0xFFFFFF, 0xF0F0F0, 0xA0A0A0, 0x6D6D6D, 0x000000, 0x000000, 0xFFFFFF, 0x696969,
    0xE3E3E3, 0x000000, 0xE1FFFF, 0x000000, 0xCC6600, 0xEAD1B9, 0xF2E4D7, 0xFF9933, 0xF0F0F0};
static uint64_t g_brushes[31];

uint32_t GetSysColor(int32_t i) { return i >= 0 && i < 31 ? g_colours[i] : 0u; }

uint64_t GetSysColorBrush(int32_t i) {
    uint64_t b;

    if (i < 0 || i > 30) {
        return 0;
    }
    uh_lock();                       /* one for good, whoever asks first */
    if (!g_brushes[i]) {
        g_brushes[i] = CreateSolidBrush(g_colours[i]);
    }
    b = g_brushes[i];
    uh_unlock();
    return b;
}

/* For this program only, as the system parameters are (WO-101). */
ubool_t SetSysColors(int32_t n, const int32_t *which, const uint32_t *colour) {
    if (n < 0 || (n && (!which || !colour))) {
        uh_error(UERR_INVALID_PARAMETER);
        return 0;
    }
    uh_lock();
    for (int32_t i = 0; i < n; i++) {
        if (which[i] >= 0 && which[i] < 31) {   /* the brush may be in use: a program that kept it has the old colour */
            g_colours[which[i]] = colour[i] & 0xFFFFFFu;
            g_brushes[which[i]] = 0;
        }
    }
    uh_unlock();
    return 1;
}

/* A brush may be a colour's number and one. */
int32_t FillRect(uint64_t dc, const urect_t *r, uint64_t brush) {
    uint64_t was;

    if (!r) {
        return 0;
    }
    was = SelectObject(dc, brush <= 31u ? GetSysColorBrush((int32_t)brush - 1) : brush);
    if (!was) {
        return 0;
    }
    (void)PatBlt(dc, r->left, r->top, r->right - r->left, r->bottom - r->top, PATCOPY);
    (void)SelectObject(dc, was);
    return 1;
}

int32_t FrameRect(uint64_t dc, const urect_t *r, uint64_t brush) {
    if (!r || r->right <= r->left || r->bottom <= r->top) {
        return 0;
    }
    return FillRect(dc, &(urect_t){r->left, r->top, r->right, r->top + 1}, brush) &&
           FillRect(dc, &(urect_t){r->left, r->bottom - 1, r->right, r->bottom}, brush) &&
           FillRect(dc, &(urect_t){r->left, r->top, r->left + 1, r->bottom}, brush) &&
           FillRect(dc, &(urect_t){r->right - 1, r->top, r->right, r->bottom}, brush);
}

ubool_t InvertRect(uint64_t dc, const urect_t *r) {
    return r && PatBlt(dc, r->left, r->top, r->right - r->left, r->bottom - r->top, DSTINVERT);
}

/* Every other pixel turned over, so that drawing it again takes it away. */
ubool_t DrawFocusRect(uint64_t dc, const urect_t *r) {
    if (!r || r->right <= r->left || r->bottom <= r->top) {
        return 0;
    }
    for (int32_t x = r->left; x < r->right; x++) {
        for (int32_t y = r->top; y < r->bottom; y += r->bottom - r->top > 1 ? r->bottom - r->top - 1 : 1) {
            if ((x + y) & 1) {
                (void)PatBlt(dc, x, y, 1, 1, DSTINVERT);
            }
        }
    }
    for (int32_t y = r->top + 1; y < r->bottom - 1; y++) {
        for (int32_t x = r->left; x < r->right; x += r->right - r->left > 1 ? r->right - r->left - 1 : 1) {
            if ((x + y) & 1) {
                (void)PatBlt(dc, x, y, 1, 1, DSTINVERT);
            }
        }
    }
    return 1;
}

/* What a control stands on where its parent does not say: paper to write on, or the dialog's. */
uint64_t uh_ctlcolor(uint32_t msg, uint64_t dc) {
    const int32_t i = msg == WM_CTLCOLOREDIT || msg == WM_CTLCOLORLISTBOX ? 5 : 15;

    (void)SetTextColor(dc, GetSysColor(i == 5 ? 8 : 18));
    (void)SetBkColor(dc, GetSysColor(i));
    return GetSysColorBrush(i);
}

int uh_erase(uint64_t wnd, uint64_t dc, uint64_t brush) {
    urect_t r;

    return GetClientRect(wnd, &r) && FillRect(dc, &r, brush);
}

ubool_t SetRect(urect_t *r, int32_t left, int32_t top, int32_t right, int32_t bottom) {
    return r ? (*r = (urect_t){left, top, right, bottom}, 1) : 0;
}
ubool_t SetRectEmpty(urect_t *r) { return SetRect(r, 0, 0, 0, 0); }
ubool_t CopyRect(urect_t *to, const urect_t *r) { return to && r ? (*to = *r, 1) : 0; }
ubool_t IsRectEmpty(const urect_t *r) { return !r || r->left >= r->right || r->top >= r->bottom; }
ubool_t EqualRect(const urect_t *a, const urect_t *b) {
    return a && b && a->left == b->left && a->top == b->top && a->right == b->right && a->bottom == b->bottom;
}
ubool_t PtInRect(const urect_t *r, upoint_t p) { return r && p.x >= r->left && p.x < r->right && p.y >= r->top && p.y < r->bottom; }
ubool_t OffsetRect(urect_t *r, int32_t x, int32_t y) {
    return r ? SetRect(r, r->left + x, r->top + y, r->right + x, r->bottom + y) : 0;
}
ubool_t InflateRect(urect_t *r, int32_t x, int32_t y) {
    return r ? SetRect(r, r->left - x, r->top - y, r->right + x, r->bottom + y) : 0;
}
ubool_t IntersectRect(urect_t *to, const urect_t *a, const urect_t *b) {
    urect_t r;

    if (!to) {
        return 0;
    }
    if (IsRectEmpty(a) || IsRectEmpty(b)) {
        (void)SetRectEmpty(to);
        return 0;
    }
    r = (urect_t){a->left > b->left ? a->left : b->left, a->top > b->top ? a->top : b->top,
                  a->right < b->right ? a->right : b->right, a->bottom < b->bottom ? a->bottom : b->bottom};
    *to = IsRectEmpty(&r) ? (urect_t){0, 0, 0, 0} : r;
    return !IsRectEmpty(to);
}
/* The one that holds both; an empty one holds nothing and does not count. */
ubool_t UnionRect(urect_t *to, const urect_t *a, const urect_t *b) {
    if (!to || !a || !b) {
        return 0;
    }
    if (IsRectEmpty(a) || IsRectEmpty(b)) {
        *to = IsRectEmpty(a) ? *b : *a;
        if (IsRectEmpty(to)) {
            (void)SetRectEmpty(to);
        }
        return !IsRectEmpty(to);
    }
    *to = (urect_t){a->left < b->left ? a->left : b->left, a->top < b->top ? a->top : b->top,
                    a->right > b->right ? a->right : b->right, a->bottom > b->bottom ? a->bottom : b->bottom};
    return 1;
}

/* ---- text -------------------------------------------------------------------------------- */

/* The text as it is drawn: & names the letter to underline, and is itself when doubled. */
static uint32_t plain(wch *to, const wch *s, uint32_t n, uint32_t flags, uint32_t *mark) {
    uint32_t k = 0, line = 0, i = 0;

    *mark = 0xFFFFFFFFu;
    while (i < n) {
        if (s[i] == '&' && !(flags & DT_NOPREFIX) && i + 1u < n) {
            i++;
            *mark = s[i] == '&' ? *mark : k;
        }
        if (s[i] == '\t') {
            do {
                to[k++] = ' ';
            } while ((flags & DT_EXPANDTABS) && ((k - line) & 7u));
        } else if (s[i] == '\r' || s[i] == '\n') {
            if (flags & DT_SINGLELINE) {
                to[k++] = ' ';
            } else if (s[i] == '\n' || i + 1u >= n || s[i + 1u] != '\n') {
                to[k++] = '\n';
                line = k;
            }
        } else {
            to[k++] = s[i];
        }
        i++;
    }
    return k;
}

/* How many of these characters go on one line; `*next` is where the one after begins. */
static uint32_t one_line(uint64_t dc, const wch *s, uint32_t n, int32_t width, uint32_t flags, uint32_t *next) {
    uint32_t end = 0, cut;
    int32_t fit = 0;
    upoint_t size;

    while (end < n && s[end] != '\n') {
        end++;
    }
    *next = end < n ? end + 1u : end;
    if (!(flags & DT_WORDBREAK) || (flags & DT_SINGLELINE) ||
        !GetTextExtentExPointW(dc, s, (int32_t)end, width > 0 ? width : 0, &fit, 0, &size) || (uint32_t)fit >= end) {
        return end;
    }
    for (cut = (uint32_t)fit; cut > 0u && s[cut] != ' '; cut--) {
    }
    for (; cut == 0u && (uint32_t)fit < end; fit++) {   /* a word wider than the rectangle stays one */
        cut = s[fit] == ' ' ? (uint32_t)fit : 0u;
    }
    if (cut == 0u) {
        return end;
    }
    *next = cut + 1u;
    return cut;
}

int32_t DrawTextW(uint64_t dc, const wch *s, int32_t count, urect_t *r, uint32_t flags) {
    uint32_t n = 0, mark, next, len, saved = 0;
    int32_t y, high, wide = 0;
    upoint_t size;
    wch *t;

    if (!s || !r || count < -1 || !GetTextExtentPoint32W(dc, u"X", 1, &size)) {
        return 0;
    }
    high = size.y;
    for (; count < 0 ? s[n] != 0u : n < (uint32_t)count; n++) {
    }
    t = uh_alloc(((size_t)n * 8u + 1u) * sizeof(wch));
    if (!t) {
        return 0;
    }
    n = plain(t, s, n, flags, &mark);
    y = r->top;
    if ((flags & DT_SINGLELINE) && (flags & (DT_VCENTER | DT_BOTTOM)) && !(flags & DT_CALCRECT)) {
        y = (flags & DT_BOTTOM) ? r->bottom - high : r->top + (r->bottom - r->top - high) / 2;
    }
    if (!(flags & (DT_CALCRECT | DT_NOCLIP))) {
        saved = (uint32_t)SaveDC(dc);
        (void)IntersectClipRect(dc, r->left, r->top, r->right, r->bottom);
    }
    for (uint32_t at = 0; at < n; at += next) {
        int32_t x = r->left;

        len = one_line(dc, t + at, n - at, r->right - r->left, flags, &next);
        size.x = 0;
        (void)GetTextExtentPoint32W(dc, t + at, (int32_t)len, &size);
        wide = size.x > wide ? size.x : wide;
        if (!(flags & DT_CALCRECT)) {
            x = (flags & DT_RIGHT) ? r->right - size.x : (flags & DT_CENTER) ? r->left + (r->right - r->left - size.x) / 2 : x;
            (void)TextOutW(dc, x, y, t + at, (int32_t)len);
            if (mark >= at && mark < at + len) {
                uint64_t ink = CreateSolidBrush(GetTextColor(dc));
                upoint_t before, letter;

                (void)GetTextExtentPoint32W(dc, t + at, (int32_t)(mark - at), &before);
                (void)GetTextExtentPoint32W(dc, t + mark, 1, &letter);
                before.x = mark == at ? 0 : before.x;
                (void)FillRect(dc, &(urect_t){x + before.x, y + high - 2, x + before.x + letter.x, y + high - 1}, ink);
                (void)DeleteObject(ink);
            }
        }
        y += high;
    }
    if (saved) {
        (void)RestoreDC(dc, (int32_t)saved);
    }
    uh_free(t);
    if (flags & DT_CALCRECT) {
        r->right = r->left + wide;
        r->bottom = y;
    }
    return y - r->top;
}

int32_t DrawTextA(uint64_t dc, const char *s, int32_t count, urect_t *r, uint32_t flags) {
    uint32_t n = 0;
    int32_t high;
    wch *w;

    for (; s && (count < 0 ? s[n] != 0 : n < (uint32_t)count); n++) {
    }
    w = s && count >= -1 ? uh_alloc(((size_t)n + 1u) * sizeof(wch)) : 0;
    if (!w) {
        return 0;
    }
    for (uint32_t i = 0; i < n; i++) {
        w[i] = user_wide(s[i]);
    }
    high = DrawTextW(dc, w, (int32_t)n, r, flags);
    uh_free(w);
    return high;
}
