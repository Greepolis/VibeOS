/* SPDX-License-Identifier: GPL-3.0-or-later */
/* What of a window is not its client area and still the program's: a child's border, and
 * scroll bars, in a window or as a control of their own (docs/abi/windows.md W9 step 4). */

#include "vibeos_screen.h"
#include "vibeos_user32.h"

extern int32_t SetRectRgn(uint64_t rgn, int32_t l, int32_t t, int32_t r, int32_t b);

#define SRCCOPY 0x00CC0020u
#define BAR     17                   /* SM_CXVSCROLL */
#define SB_CTL  2
#define SB_BOTH 3

#define LINE_BACK 0u                 /* SB_LINEUP and what follows: the codes are the parts */
#define LINE_ON   1u
#define PAGE_BACK 2u
#define PAGE_ON   3u
#define THUMB     5u
#define NO_PART   0xFFu

#define WM_HSCROLL 0x0114u
#define WM_VSCROLL 0x0115u

/* ---- where its parts are, and how it looks --------------------------------------------------- */

typedef struct { int32_t arrow, thumb, size, free; } parts_t;   /* along the bar; no thumb: size 0 */

static int32_t last_pos(const uscroll_t *b) {
    const int32_t v = b->page > 0 ? (int32_t)((int64_t)b->max - b->page + 1) : b->max;

    return v < b->min ? b->min : v;
}

static parts_t parts(const uscroll_t *b, int32_t len) {
    parts_t p = {len < 2 * BAR ? len / 2 : BAR, 0, 0, 0};
    const int32_t track = len - 2 * p.arrow, pos = b->held == THUMB ? b->track : b->pos;
    const int64_t all = (int64_t)b->max - b->min + 1, steps = (int64_t)last_pos(b) - b->min;

    p.thumb = p.arrow;
    if (steps <= 0 || b->off == 3u || track < 8) {
        return p;
    }
    p.size = b->page > 0 ? (int32_t)((int64_t)track * b->page / all) : BAR;
    p.size = p.size < 8 ? 8 : p.size > track ? track : p.size;
    p.free = track - p.size;
    p.thumb = p.arrow + (int32_t)(((int64_t)pos - b->min) * p.free / steps);
    return p;
}

static uint32_t part_at(const uscroll_t *b, int32_t len, int32_t at) {
    const parts_t p = parts(b, len);

    return at < 0 || at >= len ? NO_PART : at < p.arrow ? LINE_BACK : at >= len - p.arrow ? LINE_ON :
           !p.size ? NO_PART : at < p.thumb ? PAGE_BACK : at < p.thumb + p.size ? THUMB : PAGE_ON;
}

static void box(uint64_t dc, const urect_t *r, int vert, int32_t from, int32_t to, uint32_t colour) {
    const urect_t at = vert ? (urect_t){r->left, r->top + from, r->right, r->top + to} :
                              (urect_t){r->left + from, r->top, r->left + to, r->bottom};
    const uint64_t b = CreateSolidBrush(colour);

    (void)FillRect(dc, &at, b);
    (void)DeleteObject(b);
}

static void arrow(uint64_t dc, const urect_t *r, int vert, int32_t from, int32_t size, int on, uint32_t colour) {
    const int32_t across = (vert ? r->left + r->right : r->top + r->bottom) / 2;
    const int32_t tip = (vert ? r->top : r->left) + from + size / 2 + (on ? 2 : -2);

    for (int32_t i = 0; i < 4 && size >= 9; i++) {   /* a line of 1, 3, 5 and 7 from its point */
        const int32_t at = on ? tip - i : tip + i;
        const urect_t line = vert ? (urect_t){across - i, at, across + i + 1, at + 1} : (urect_t){at, across - i, at + 1, across + i + 1};
        const uint64_t b = CreateSolidBrush(colour);

        (void)FillRect(dc, &line, b);
        (void)DeleteObject(b);
    }
}

static void draw_bar(uint64_t dc, const urect_t *r, int vert, const uscroll_t *b) {
    const int32_t len = vert ? r->bottom - r->top : r->right - r->left;
    const parts_t p = parts(b, len);
    const int dead = last_pos(b) <= b->min;

    box(dc, r, vert, 0, len, 0xF0F0F0u);
    if (b->held == LINE_BACK) {
        box(dc, r, vert, 0, p.arrow, 0x606060u);
    }
    if (b->held == LINE_ON) {
        box(dc, r, vert, len - p.arrow, len, 0x606060u);
    }
    if (p.size) {
        box(dc, r, vert, p.thumb, p.thumb + p.size, b->held == THUMB ? 0x606060u : 0xCDCDCDu);
    }
    arrow(dc, r, vert, 0, p.arrow, 0, dead || (b->off & 1u) ? 0xBFBFBFu : b->held == LINE_BACK ? 0xFFFFFFu : 0x606060u);
    arrow(dc, r, vert, len - p.arrow, p.arrow, 1, dead || (b->off & 2u) ? 0xBFBFBFu : b->held == LINE_ON ? 0xFFFFFFu : 0x606060u);
}

/* The bar of a window, or the control that is one, as it is now. */
static void redraw(uint64_t wnd, int vert, int ctl) {
    uscroll_t b;
    urect_t client, r[2];
    uint64_t dc;

    if (!user_bar(wnd, vert, &b, 0)) {
        return;
    }
    if (ctl) {
        (void)GetClientRect(wnd, &r[vert]);
    } else if (!(user_bars(wnd, &client, r) & 1u << vert)) {
        return;
    }
    dc = ctl ? GetDC(wnd) : GetWindowDC(wnd);
    draw_bar(dc, &r[vert], vert, &b);
    (void)ReleaseDC(wnd, dc);
}

/* A ring of `r`, which is left without it. */
static void ring(uint64_t dc, urect_t *r, int32_t n, uint32_t colour) {
    const uint64_t b = CreateSolidBrush(colour);

    while (n--) {
        (void)FrameRect(dc, r, b);
        (void)InflateRect(r, -1, -1);
    }
    (void)DeleteObject(b);
}

/* WM_NCPAINT. A frame that is the compositor's is outside the picture. */
void uh_frame(uint64_t wnd) {
    const uint32_t style = (uint32_t)GetWindowLongPtrW(wnd, GWL_STYLE), ex = (uint32_t)GetWindowLongPtrW(wnd, GWL_EXSTYLE);
    urect_t client, bar[2], r;
    const uint32_t bars = user_bars(wnd, &client, bar);
    const uint64_t dc = GetWindowDC(wnd);

    if (user_bar_at(wnd, &r)) {
        uh_menu_bar(wnd, dc, &r);
    }
    (void)GetWindowRect(wnd, &r);
    (void)OffsetRect(&r, -r.left, -r.top);
    if (!user_framed(style)) {
        const int32_t edge = (ex & WS_EX_CLIENTEDGE) ? 2 : 0;
        const int32_t line = (style & (WS_BORDER | WS_DLGFRAME)) || (ex & WS_EX_DLGMODALFRAME) ? 1 : 0;
        const int32_t all = client.left - r.left - edge;

        if (line) {
            ring(dc, &r, line, GetSysColor(6));
        }
        if (all > line) {
            ring(dc, &r, all - line, GetSysColor((ex & WS_EX_STATICEDGE) ? 16 : 15));
        }
        if ((style & WS_CAPTION) == WS_CAPTION) {
            urect_t title = {r.left, r.top, r.right, client.top - edge};
            wch *s = user_text(wnd);

            (void)FillRect(dc, &title, GetSysColorBrush(3));
            (void)SetBkMode(dc, 1);
            title.left += 6;
            (void)DrawTextW(dc, s ? s : u"", -1, &title, DT_SINGLELINE | DT_VCENTER);
            uh_free(s);
            r.top = client.top - edge;
        }
    } else {                         /* of its edge only what is round the client area is ours */
        r = (urect_t){client.left - 2, client.top - 2, client.right + ((bars & 2u) ? BAR : 0) + 2, client.bottom + ((bars & 1u) ? BAR : 0) + 2};
    }
    if (ex & WS_EX_CLIENTEDGE) {
        ring(dc, &r, 1, 0x7A7A7Au);
        ring(dc, &r, 1, GetSysColor(5));
    }
    for (int v = 0; v < 2; v++) {
        uscroll_t b;

        if ((bars & 1u << v) && user_bar(wnd, v, &b, 0)) {
            draw_bar(dc, &bar[v], v, &b);
        }
    }
    if (bars == 3u) {                /* the corner between them */
        (void)FillRect(dc, &(urect_t){bar[1].left, bar[0].top, bar[1].right, bar[0].bottom}, GetSysColorBrush(15));
    }
    (void)ReleaseDC(wnd, dc);
}

/* ---- the mouse on it ---------------------------------------------------------------------------- */

static void hold(uint64_t wnd, int vert, int ctl, uint32_t part, int32_t track) {
    uscroll_t b;

    if (user_bar(wnd, vert, &b, 0)) {
        b.held = (uint8_t)part;
        b.track = track;
        (void)user_bar(wnd, vert, &b, 1);
        redraw(wnd, vert, ctl);
    }
}

static void say(uint64_t wnd, int vert, int ctl, uint32_t code, int32_t pos) {
    (void)SendMessageW(ctl ? GetParent(wnd) : wnd, vert ? WM_VSCROLL : WM_HSCROLL, code | (uint64_t)((uint32_t)pos & 0xFFFFu) << 16,
                       ctl ? (int64_t)wnd : 0);
}

/* From the press to the release. An arrow or the track says so at once and then again and
 * again while the pointer is on it; the thumb goes where the pointer does. */
static void track(uint64_t wnd, int vert, int ctl, upoint_t at) {
    urect_t client, r[2];
    uscroll_t b;
    uint64_t timer = 0;
    uint32_t part;
    int32_t len, grip = 0, from, now;
    umsg_t m;

    if (!user_bar(wnd, vert, &b, 0)) {
        return;
    }
    if (ctl) {
        (void)GetClientRect(wnd, &r[vert]);
        (void)MapWindowPoints(wnd, 0, (upoint_t *)(void *)&r[vert], 2);
    } else {
        urect_t w;

        if (!(user_bars(wnd, &client, r) & 1u << vert)) {
            return;
        }
        (void)GetWindowRect(wnd, &w);
        (void)OffsetRect(&r[vert], w.left, w.top);
    }
    len = vert ? r[vert].bottom - r[vert].top : r[vert].right - r[vert].left;
    now = vert ? at.y - r[vert].top : at.x - r[vert].left;
    part = part_at(&b, len, now);
    if (part == NO_PART || ((b.off & 1u) && part == LINE_BACK) || ((b.off & 2u) && part == LINE_ON) || last_pos(&b) <= b.min) {
        return;
    }
    from = b.track = b.pos;
    grip = now - parts(&b, len).thumb;
    (void)SetCapture(wnd);
    hold(wnd, vert, ctl, part, from);
    if (part != THUMB) {
        say(wnd, vert, ctl, part, 0);
        timer = SetTimer(0, 0, 250, 0);
    }
    while (GetCapture() == wnd) {
        if (GetMessageW(&m, 0, 0, 0) <= 0) {
            PostQuitMessage((int32_t)m.wp);   /* it is the program's to hear */
            break;
        }
        if (m.msg == WM_LBUTTONUP) {
            break;
        }
        if (m.msg == WM_MOUSEMOVE) {
            const int32_t off = vert ? m.pt.x - r[vert].left : m.pt.y - r[vert].top;

            now = vert ? m.pt.y - r[vert].top : m.pt.x - r[vert].left;
            if (part == THUMB && user_bar(wnd, vert, &b, 0)) {
                const parts_t p = parts(&b, len);
                int64_t to = p.free > 0 ? ((int64_t)(now - grip - p.arrow) * (last_pos(&b) - (int64_t)b.min) + p.free / 2) / p.free + b.min : b.min;

                to = to < b.min ? b.min : to > last_pos(&b) ? last_pos(&b) : to;
                to = off < -150 || off > BAR + 150 ? from : to;   /* too far from it: as it was */
                if ((int32_t)to != b.track) {
                    hold(wnd, vert, ctl, THUMB, (int32_t)to);
                    say(wnd, vert, ctl, THUMB, (int32_t)to);
                }
            }
        } else if (m.msg == WM_TIMER && timer && m.wnd == 0u && m.wp == timer) {
            (void)KillTimer(0, timer);
            timer = SetTimer(0, 0, 50, 0);
            if (user_bar(wnd, vert, &b, 0) && part_at(&b, len, now) == part) {
                say(wnd, vert, ctl, part, 0);
            }
        } else {
            (void)TranslateMessage(&m);
            (void)DispatchMessageW(&m);
        }
    }
    if (timer) {
        (void)KillTimer(0, timer);
    }
    if (GetCapture() == wnd) {
        (void)ReleaseCapture();
    }
    if (!user_bar(wnd, vert, &b, 0)) {
        return;                      /* it is gone */
    }
    now = b.track;
    hold(wnd, vert, ctl, NO_PART, now);
    if (part == THUMB) {
        say(wnd, vert, ctl, 4u, now);   /* SB_THUMBPOSITION */
    }
    say(wnd, vert, ctl, 8u, 0);      /* SB_ENDSCROLL */
}

void uh_track(uint64_t wnd, uint32_t hit, int64_t lp) {
    track(wnd, hit == 7u, 0, (upoint_t){(int16_t)lp, (int16_t)(lp >> 16)});
}

/* ---- the calls ---------------------------------------------------------------------------------- */

#define SIF_RANGE 1u
#define SIF_PAGE  2u
#define SIF_POS   4u
#define SIF_DISABLENOSCROLL 8u
#define SIF_TRACKPOS 16u

ubool_t ShowScrollBar(uint64_t wnd, int32_t bar, ubool_t show) {
    const uint32_t bits = (bar == SB_BOTH || bar == 0 ? WS_HSCROLL : 0u) | (bar == SB_BOTH || bar == 1 ? WS_VSCROLL : 0u);

    if (bar == SB_CTL) {
        (void)ShowWindow(wnd, show ? 5 : 0);
        return 1;
    }
    if (user_restyle(wnd, bits, show ? bits : 0u)) {
        (void)SetWindowPos(wnd, 0, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    }
    return user_is_window(wnd);
}

static int32_t set_info(uint64_t wnd, int vert, int ctl, const uscrollinfo_t *s, int draw) {
    uscroll_t b, was;
    int dead;

    if (!user_bar(wnd, vert, &b, 0)) {
        return 0;
    }
    was = b;
    if (s->mask & SIF_RANGE) {
        const int bad = s->min > s->max || (int64_t)s->max - s->min > 0x7FFFFFFF;

        b.min = bad ? 0 : s->min;
        b.max = bad ? 0 : s->max;
    }
    if (s->mask & SIF_PAGE) {
        b.page = s->page > 0x7FFFFFFFu ? 0x7FFFFFFF : (int32_t)s->page;
    }
    if (s->mask & SIF_POS) {
        b.pos = s->pos;
    }
    if (b.page > (int64_t)b.max - b.min + 1) {
        b.page = (int32_t)((int64_t)b.max - b.min + 1 > 0x7FFFFFFF ? 0x7FFFFFFF : (int64_t)b.max - b.min + 1);
    }
    b.pos = b.pos < b.min ? b.min : b.pos > last_pos(&b) ? last_pos(&b) : b.pos;
    dead = last_pos(&b) <= b.min;
    if (s->mask & (SIF_RANGE | SIF_PAGE)) {
        b.off = dead && (ctl || (s->mask & SIF_DISABLENOSCROLL)) ? 3u : dead ? b.off : 0u;
    }
    (void)user_bar(wnd, vert, &b, 1);
    if (!ctl && (s->mask & (SIF_RANGE | SIF_PAGE)) && !(s->mask & SIF_DISABLENOSCROLL)) {
        (void)ShowScrollBar(wnd, vert, !dead);   /* nothing to scroll: no bar */
    }
    if (draw && (b.min != was.min || b.max != was.max || b.page != was.page || b.pos != was.pos || b.off != was.off)) {
        redraw(wnd, vert, ctl);
    }
    return b.pos;
}

static int get_info(uint64_t wnd, int vert, uscrollinfo_t *s) {
    uscroll_t b;

    if (!user_bar(wnd, vert, &b, 0)) {
        return 0;
    }
    if (s->mask & SIF_RANGE) {
        s->min = b.min;
        s->max = b.max;
    }
    if (s->mask & SIF_PAGE) {
        s->page = (uint32_t)b.page;
    }
    if (s->mask & SIF_POS) {
        s->pos = b.pos;
    }
    if (s->mask & SIF_TRACKPOS) {
        s->track = b.held == THUMB ? b.track : b.pos;
    }
    return 1;
}

#define SBM_SETPOS    0xE0u
#define SBM_GETPOS    0xE1u
#define SBM_SETRANGE  0xE2u
#define SBM_GETRANGE  0xE3u
#define SBM_ENABLE    0xE4u
#define SBM_SETRANGE2 0xE6u          /* and draw it */
#define SBM_SETINFO   0xE9u
#define SBM_GETINFO   0xEAu

static int good(const uscrollinfo_t *s, int32_t bar) {
    if (!s || (s->size != 28u && s->size != 24u) || bar < 0 || bar > SB_CTL) {
        uh_error(UERR_INVALID_PARAMETER);
        return 0;
    }
    return 1;
}

int32_t SetScrollInfo(uint64_t wnd, int32_t bar, const uscrollinfo_t *s, ubool_t draw) {
    return !good(s, bar) ? 0 : bar == SB_CTL ? (int32_t)SendMessageW(wnd, SBM_SETINFO, (uint64_t)draw, (int64_t)(intptr_t)s) :
           set_info(wnd, bar, 0, s, draw);
}

ubool_t GetScrollInfo(uint64_t wnd, int32_t bar, uscrollinfo_t *s) {
    return !good(s, bar) ? 0 : bar == SB_CTL ? SendMessageW(wnd, SBM_GETINFO, 0, (int64_t)(intptr_t)s) != 0 : get_info(wnd, bar, s);
}

int32_t GetScrollPos(uint64_t wnd, int32_t bar) {
    uscrollinfo_t s = {28, SIF_POS, 0, 0, 0, 0, 0};

    return GetScrollInfo(wnd, bar, &s) ? s.pos : 0;
}

int32_t SetScrollPos(uint64_t wnd, int32_t bar, int32_t pos, ubool_t draw) {
    const uscrollinfo_t s = {28, SIF_POS, 0, 0, 0, pos, 0};
    const int32_t was = GetScrollPos(wnd, bar);

    (void)SetScrollInfo(wnd, bar, &s, draw);
    return was;
}

ubool_t GetScrollRange(uint64_t wnd, int32_t bar, int32_t *lo, int32_t *hi) {
    uscrollinfo_t s = {28, SIF_RANGE, 0, 0, 0, 0, 0};
    const ubool_t ok = GetScrollInfo(wnd, bar, &s);

    if (lo) {
        *lo = s.min;
    }
    if (hi) {
        *hi = s.max;
    }
    return ok;
}

ubool_t SetScrollRange(uint64_t wnd, int32_t bar, int32_t lo, int32_t hi, ubool_t draw) {
    const uscrollinfo_t s = {28, SIF_RANGE, lo, hi, 0, 0, 0};

    (void)SetScrollInfo(wnd, bar, &s, draw);
    return user_is_window(wnd);
}

ubool_t EnableScrollBar(uint64_t wnd, uint32_t bar, uint32_t off) {
    int any = 0;

    for (int v = 0; v < 2; v++) {
        uscroll_t b;

        if ((bar == SB_BOTH || bar == (uint32_t)v || bar == SB_CTL) && user_bar(wnd, v, &b, 0) && b.off != (off & 3u)) {
            b.off = off & 3u;
            (void)user_bar(wnd, v, &b, 1);
            any = 1;
            if (bar != SB_CTL) {
                redraw(wnd, v, 0);
            }
        }
    }
    if (bar == SB_CTL && any) {
        (void)InvalidateRect(wnd, 0, 0);
    }
    return any;
}

/* ---- the control ---------------------------------------------------------------------------------- */

static int64_t bar_proc(uint64_t wnd, uint32_t msg, uint64_t wp, int64_t lp) {
    static const uint8_t code[8] = {2, 3, 7, 6, 0, 0, 1, 1};   /* Page Up, Page Down, End, Home, and the arrows */
    const uint32_t style = (uint32_t)GetWindowLongPtrW(wnd, GWL_STYLE);
    const int vert = (int)(style & 1u), grip = (style & 0x18u) != 0u;
    uscrollinfo_t s = {28, 0, 0, 0, 0, 0, 0};
    uscroll_t b = {0};
    upaint_t ps;
    urect_t r;
    int32_t was;

    switch (msg) {
    case WM_CREATE:
        b.held = NO_PART;
        (void)user_bar(wnd, vert, &b, 1);
        return 0;
    case WM_GETDLGCODE:
        return DLGC_WANTARROWS;
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT:
        (void)GetClientRect(wnd, &r);
        (void)user_bar(wnd, vert, &b, 0);
        b.off |= (style & WS_DISABLED) ? 3u : 0u;
        if (!wp) {
            (void)BeginPaint(wnd, &ps);
        }
        if (grip) {
            (void)FillRect(wp ? wp : ps.dc, &r, GetSysColorBrush(15));
        } else {
            draw_bar(wp ? wp : ps.dc, &r, vert, &b);
        }
        if (!wp) {
            (void)EndPaint(wnd, &ps);
        }
        return 0;
    case WM_ENABLE:
        (void)InvalidateRect(wnd, 0, 0);
        return 0;
    case WM_LBUTTONDOWN:
    case WM_LBUTTONDBLCLK:
        if (!grip) {
            upoint_t at = {(int16_t)lp, (int16_t)(lp >> 16)};

            if (style & WS_TABSTOP) {
                (void)SetFocus(wnd);
            }
            (void)MapWindowPoints(wnd, 0, &at, 1);
            track(wnd, vert, 1, at);
        }
        return 0;
    case WM_KEYDOWN:
        if (wp >= 0x21u && wp <= 0x28u) {
            say(wnd, vert, 1, code[wp - 0x21u], 0);
            say(wnd, vert, 1, 8u, 0);
        }
        return 0;
    case SBM_SETPOS:
        was = GetScrollPos(wnd, SB_CTL);
        s.mask = SIF_POS;
        s.pos = (int32_t)wp;
        (void)set_info(wnd, vert, 1, &s, lp != 0);
        return was;
    case SBM_GETPOS:
        s.mask = SIF_POS;
        (void)get_info(wnd, vert, &s);
        return s.pos;
    case SBM_SETRANGE:
    case SBM_SETRANGE2:
        s.mask = SIF_POS;
        (void)get_info(wnd, vert, &s);
        was = s.pos;
        s.mask = SIF_RANGE;
        s.min = (int32_t)wp;
        s.max = (int32_t)lp;
        return set_info(wnd, vert, 1, &s, msg == SBM_SETRANGE2) != was ? was : 0;
    case SBM_GETRANGE:
        s.mask = SIF_RANGE;
        (void)get_info(wnd, vert, &s);
        if (wp) {
            *(int32_t *)(uintptr_t)wp = s.min;
        }
        if (lp) {
            *(int32_t *)(intptr_t)lp = s.max;
        }
        return 0;
    case SBM_ENABLE:
        return EnableScrollBar(wnd, SB_CTL, (uint32_t)wp);
    case SBM_SETINFO:
        return set_info(wnd, vert, 1, (const uscrollinfo_t *)(intptr_t)lp, wp != 0);
    case SBM_GETINFO:
        return lp && get_info(wnd, vert, (uscrollinfo_t *)(intptr_t)lp);
    default:
        return DefWindowProcW(wnd, msg, wp, lp);
    }
}

int scroll_start(void) {
    const uclassex_t c = {.size = sizeof(c), .style = 0x4000u | CS_DBLCLKS | 3u, .proc = bar_proc, .cursor = 0x10000u + 32512u, .cls_name = u"ScrollBar"};

    return RegisterClassExW(&c) != 0u;
}

/* ---- moving what is drawn ---------------------------------------------------------------------------- */

/* Nothing in front of it and nothing waiting to be painted: then the picture may be moved,
 * and only what comes in is drawn. Otherwise all of it is. */
static int whole(uint64_t wnd, const urect_t *r) {
    uplace_t p;
    int ok;

    if (GetUpdateRect(wnd, 0, 0) || !user_place(wnd, &p, 0)) {
        return 0;
    }
    ok = p.seen.left <= r->left && p.seen.top <= r->top && p.seen.right >= r->right && p.seen.bottom >= r->bottom;
    for (uint32_t i = 0; i < p.n; i++) {
        urect_t both;

        ok &= !IntersectRect(&both, &p.hidden[i], r);
    }
    uh_free(p.hidden);
    user_drawn(wnd, p.canvas, 0);
    return ok;
}

int32_t ScrollWindowEx(uint64_t wnd, int32_t dx, int32_t dy, const urect_t *area, const urect_t *clip, uint64_t rgn, urect_t *update, uint32_t flags) {
    urect_t r, client, left;

    if (!GetClientRect(wnd, &client)) {
        return 0;
    }
    r = client;
    if (area) {
        (void)IntersectRect(&r, &client, area);
    }
    left = r;
    if (clip) {                      /* what of it may be drawn on, moved or not */
        (void)IntersectRect(&r, &r, clip);
        left = r;
    }
    if (!dx && !dy) {
        (void)SetRectEmpty(&left);
    } else if (!IsRectEmpty(&r)) {
        const int32_t w = r.right - r.left, h = r.bottom - r.top, ax = dx < 0 ? -dx : dx, ay = dy < 0 ? -dy : dy;

        if (ax < w && ay < h && whole(wnd, &r)) {
            const uint64_t dc = GetDC(wnd);

            (void)BitBlt(dc, r.left + (dx > 0 ? dx : 0), r.top + (dy > 0 ? dy : 0), w - ax, h - ay, dc,
                         r.left + (dx < 0 ? ax : 0), r.top + (dy < 0 ? ay : 0), SRCCOPY);
            (void)ReleaseDC(wnd, dc);
            if (!dy) {
                *(dx > 0 ? &left.right : &left.left) = dx > 0 ? left.left + dx : left.right + dx;
            } else if (!dx) {
                *(dy > 0 ? &left.bottom : &left.top) = dy > 0 ? left.top + dy : left.bottom + dy;
            }
            if (flags & 2u) {        /* SW_INVALIDATE */
                (void)InvalidateRect(wnd, &left, (flags & 4u) != 0u);
            }
        } else {
            (void)InvalidateRect(wnd, &left, 1);
        }
    }
    for (uint64_t c = (flags & 1u) ? GetWindow(wnd, GW_CHILD) : 0u; c; c = GetWindow(c, GW_HWNDNEXT)) {
        urect_t at, both;

        (void)GetWindowRect(c, &at);
        (void)MapWindowPoints(0, wnd, (upoint_t *)(void *)&at, 2);
        if (!area || IntersectRect(&both, &at, area)) {
            (void)SetWindowPos(c, 0, at.left + dx, at.top + dy, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
        }
    }
    if (update) {
        *update = left;
    }
    if (rgn) {
        (void)SetRectRgn(rgn, left.left, left.top, left.right, left.bottom);
    }
    return IsRectEmpty(&left) ? 1 : 2;
}

ubool_t ScrollWindow(uint64_t wnd, int32_t dx, int32_t dy, const urect_t *area, const urect_t *clip) {
    return ScrollWindowEx(wnd, dx, dy, area, clip, 0, 0, 6u | (area ? 0u : 1u)) != 0;
}
