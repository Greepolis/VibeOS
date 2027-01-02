/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The controls a program finds ready (docs/abi/windows.md W9 step 4): buttons of every kind
 * and labels. Each is a window class with a procedure, written on user32's own exports as a
 * program's would be, so nothing here knows how a window is kept. */

#include "vibeos_user32.h"

#define COLOR_WINDOW     5
#define COLOR_WINDOWTEXT 8
#define COLOR_HIGHLIGHT  13
#define COLOR_BTNFACE    15
#define COLOR_BTNSHADOW  16
#define COLOR_GRAYTEXT   17
#define COLOR_BTNTEXT    18
#define BRUSH(i) ((uint64_t)(i) + 1u)
#define WHITE_BRUSH  0
#define GRAY_BRUSH   2
#define BLACK_BRUSH  4
#define SRCCOPY      0x00CC0020u

/* What each keeps in its window's extra bytes. */
#define AT_STATE 0
#define AT_FONT  8
#define AT_IMAGE 16
#define KEPT     24

static uint32_t style_of(uint64_t wnd) { return (uint32_t)GetWindowLongPtrW(wnd, GWL_STYLE); }
static uint32_t state_of(uint64_t wnd) { return (uint32_t)GetWindowLongPtrW(wnd, AT_STATE); }

static int64_t tell_parent(uint64_t wnd, uint32_t code) {
    return SendMessageW(GetParent(wnd), WM_COMMAND, ((uint32_t)GetDlgCtrlID(wnd) & 0xFFFFu) | code << 16, (int64_t)wnd);
}

wch *user_text(uint64_t wnd) {
    const int32_t n = GetWindowTextLengthW(wnd);
    wch *s = uh_alloc(((size_t)(n < 0 ? 0 : n) + 1u) * sizeof(wch));

    if (s) {
        (void)GetWindowTextW(wnd, s, n + 1);
    }
    return s;
}

/* The parent says what a control stands on, and its colours through the context. */
static uint64_t ground(uint64_t wnd, uint64_t dc, uint32_t msg) {
    const uint64_t b = (uint64_t)SendMessageW(GetParent(wnd), msg, dc, (int64_t)wnd);

    return b ? b : (uint64_t)DefWindowProcW(GetParent(wnd), msg, dc, (int64_t)wnd);
}

static uint64_t use_font(uint64_t wnd, uint64_t dc) {
    const uint64_t f = (uint64_t)GetWindowLongPtrW(wnd, AT_FONT);

    return f ? SelectObject(dc, f) : 0u;
}

/* A picture a program gave as a bitmap, in the middle or from the corner. */
static void icon(uint64_t dc, uint64_t h, const urect_t *r, int middle) {
    upoint_t size;

    if (user_icon_size(h, &size)) {
        (void)DrawIconEx(dc, middle ? r->left + (r->right - r->left - size.x) / 2 : r->left,
                         middle ? r->top + (r->bottom - r->top - size.y) / 2 : r->top, h, size.x, size.y, 0, 0, 3);
    }
}

static void image(uint64_t dc, uint64_t bitmap, const urect_t *r, int middle) {
    struct { int32_t type, w, h, stride; uint16_t planes, bpp; uint64_t bits; } b = {0};
    uint64_t from = CreateCompatibleDC(dc), was;
    int32_t x = r->left, y = r->top;

    if (from && GetObjectW(bitmap, (int32_t)sizeof(b), &b)) {
        was = SelectObject(from, bitmap);
        if (middle) {
            x += (r->right - r->left - b.w) / 2;
            y += (r->bottom - r->top - b.h) / 2;
        }
        (void)BitBlt(dc, x, y, b.w, b.h, from, 0, 0, SRCCOPY);
        (void)SelectObject(from, was);
    }
    (void)DeleteDC(from);
}

static void fill_colour(uint64_t dc, const urect_t *r, uint32_t colour, int frame) {
    const uint64_t b = CreateSolidBrush(colour);

    (void)(frame ? FrameRect(dc, r, b) : FillRect(dc, r, b));
    (void)DeleteObject(b);
}

/* ---- buttons ------------------------------------------------------------------------------ */

#define BS_PUSH        0u
#define BS_DEFPUSH     1u
#define BS_CHECK       2u
#define BS_AUTOCHECK   3u
#define BS_RADIO       4u
#define BS_3STATE      5u
#define BS_AUTO3STATE  6u
#define BS_GROUP       7u
#define BS_AUTORADIO   9u
#define BS_OWNERDRAW   0xBu
#define BS_TYPE        0xFu
#define BS_LEFTTEXT    0x20u
#define BS_ICON        0x40u
#define BS_BITMAP      0x80u
#define BS_LEFT        0x100u
#define BS_RIGHT       0x200u
#define BS_TOP         0x400u
#define BS_BOTTOM      0x800u
#define BS_PUSHLIKE    0x1000u
#define BS_MULTILINE   0x2000u
#define BS_NOTIFY      0x4000u

#define BST_CHECKED 1u
#define BST_MIXED   2u
#define BST_PUSHED  4u
#define BST_FOCUS   8u
#define BY_MOUSE    0x100u           /* ours: what holds it down */
#define BY_KEY      0x200u

#define BN_CLICKED   0u
#define BN_DBLCLK    5u
#define BN_SETFOCUS  6u
#define BN_KILLFOCUS 7u

static int is_radio(uint32_t type) { return type == BS_RADIO || type == BS_AUTORADIO; }
static int is_box(uint32_t type) { return (type >= BS_CHECK && type <= BS_AUTO3STATE) || type == BS_AUTORADIO; }
static int is_push(uint32_t style) {
    return (style & BS_TYPE) <= BS_DEFPUSH || (is_box(style & BS_TYPE) && (style & BS_PUSHLIKE));
}

static void set_state(uint64_t wnd, uint32_t off, uint32_t on) {
    const uint32_t was = state_of(wnd), now = (was & ~off) | on;

    if (was != now) {
        (void)SetWindowLongPtrW(wnd, AT_STATE, now);
        if ((was ^ now) & 0xFu) {
            (void)InvalidateRect(wnd, 0, 0);
            (void)UpdateWindow(wnd);
        }
    }
}

/* A radio button that is chosen is the one of its group Tab stops at. */
static void set_check(uint64_t wnd, uint32_t type, uint32_t check) {
    const uint32_t style = style_of(wnd);

    if (!is_box(type)) {
        return;
    }
    if (is_radio(type)) {
        check = check != 0u;
        (void)SetWindowLongPtrW(wnd, GWL_STYLE, check ? style | WS_TABSTOP : style & ~WS_TABSTOP);
    }
    set_state(wnd, BST_CHECKED | BST_MIXED, check > 2u ? 1u : check);
}

static void clicked(uint64_t wnd) {
    const uint32_t type = style_of(wnd) & BS_TYPE, now = state_of(wnd) & 3u;
    const uint64_t parent = GetParent(wnd);

    switch (type) {
    case BS_AUTOCHECK: set_check(wnd, type, now ? 0u : 1u); break;
    case BS_AUTO3STATE: set_check(wnd, type, (now + 1u) % 3u); break;
    case BS_AUTORADIO:
        /* Round the group once, and not for ever in one that changes meanwhile. */
        for (uint64_t o = GetNextDlgGroupItem(parent, wnd, 0), n = 0; o && o != wnd && n < 1024u; n++) {
            if (SendMessageW(o, WM_GETDLGCODE, 0, 0) & DLGC_RADIOBUTTON) {
                (void)SendMessageW(o, BM_SETCHECK, 0, 0);
            }
            o = GetNextDlgGroupItem(parent, o, 0);
        }
        set_check(wnd, type, 1u);
        break;
    default: break;
    }
    (void)tell_parent(wnd, BN_CLICKED);
}

static void owner_draws(uint64_t wnd, uint64_t dc, uint32_t type, uint32_t action) {
    udrawitem_t d = {.type = type, .id = (uint32_t)GetDlgCtrlID(wnd), .action = action, .wnd = wnd, .dc = dc};
    const uint32_t state = type == 4u ? state_of(wnd) : 0u;

    d.state = ((state & BST_PUSHED) ? 1u : 0u) | (IsWindowEnabled(wnd) ? 0u : 4u) | ((state & BST_FOCUS) ? 0x10u : 0u);
    (void)GetClientRect(wnd, &d.r);
    (void)SendMessageW(GetParent(wnd), WM_DRAWITEM, d.id, (int64_t)(intptr_t)&d);
}

/* The mark in a box of 13: a tick by its rows, or the dot of one that is round. */
static void mark(uint64_t dc, int32_t x, int32_t y, uint32_t type, uint32_t state, int on) {
    static const uint8_t tick[6] = {0x40, 0x60, 0x31, 0x1B, 0x0E, 0x04};   /* from 3, 3; bit 0 is its left */
    const uint32_t ink = GetSysColor(on ? COLOR_WINDOWTEXT : COLOR_GRAYTEXT);
    const uint32_t face = GetSysColor((state & BST_PUSHED) || !on ? COLOR_BTNFACE : COLOR_WINDOW);
    const urect_t box = {x, y, x + 13, y + 13};

    if (is_radio(type)) {
        const uint64_t pen = CreatePen(0, 1, ink), brush = CreateSolidBrush(face), dot = CreateSolidBrush(ink);
        const uint64_t was_pen = SelectObject(dc, pen), was_brush = SelectObject(dc, brush);

        (void)Ellipse(dc, x, y, x + 13, y + 13);
        if (state & 3u) {
            (void)SelectObject(dc, dot);
            (void)Ellipse(dc, x + 4, y + 4, x + 9, y + 9);
        }
        (void)SelectObject(dc, was_brush);
        (void)SelectObject(dc, was_pen);
        (void)DeleteObject(pen);
        (void)DeleteObject(brush);
        (void)DeleteObject(dot);
        return;
    }
    fill_colour(dc, &box, face, 0);
    fill_colour(dc, &box, ink, 1);
    if ((state & 3u) == BST_MIXED) {
        fill_colour(dc, &(urect_t){x + 3, y + 3, x + 10, y + 10}, ink, 0);
    } else if (state & 3u) {
        for (int32_t i = 0; i < 42; i++) {
            const int32_t px = x + 3 + i % 7, py = y + 3 + i / 7;

            if (tick[i / 7] & 1u << i % 7) {
                fill_colour(dc, &(urect_t){px, py, px + 1, py + 1}, ink, 0);
            }
        }
    }
}

static void paint_button(uint64_t wnd, uint64_t dc) {
    const uint32_t style = style_of(wnd), type = style & BS_TYPE, state = state_of(wnd);
    const int on = IsWindowEnabled(wnd);
    uint32_t how = (style & BS_MULTILINE) ? DT_WORDBREAK : DT_SINGLELINE;
    uint64_t brush, was;
    urect_t r, t;
    wch *s;

    if (type == BS_OWNERDRAW) {
        owner_draws(wnd, dc, 4u, 1u);
        return;
    }
    (void)GetClientRect(wnd, &r);
    s = user_text(wnd);
    was = use_font(wnd, dc);
    brush = ground(wnd, dc, is_push(style) ? WM_CTLCOLORBTN : WM_CTLCOLORSTATIC);
    (void)SetBkMode(dc, 1);
    if (!on) {
        (void)SetTextColor(dc, GetSysColor(COLOR_GRAYTEXT));
    }
    t = r;
    if (type == BS_GROUP) {
        upoint_t size = {0, 16};
        int32_t n = 0;

        for (; s && s[n]; n++) {
        }
        (void)GetTextExtentPoint32W(dc, n ? s : u"X", n ? n : 1, &size);
        r.top += size.y / 2;
        fill_colour(dc, &r, GetSysColor(COLOR_BTNSHADOW), 1);
        if (n) {                     /* only what it writes on: the rest is others' */
            t = (urect_t){9, 0, 9 + size.x, size.y};
            (void)DrawTextW(dc, s, -1, &t, DT_SINGLELINE | DT_CALCRECT);
            t.left -= 2;
            t.right += 2;
            (void)FillRect(dc, &t, brush);
            t.left += 2;
            (void)DrawTextW(dc, s, -1, &t, DT_SINGLELINE | DT_NOCLIP);
        }
    } else if (is_push(style)) {
        const int down = (state & (BST_PUSHED | BST_CHECKED | BST_MIXED)) != 0u;
        const int main = type == BS_DEFPUSH || (state & BST_FOCUS);

        fill_colour(dc, &r, !on ? 0xCCCCCCu : down ? 0xF7E4CCu : 0xE1E1E1u, 0);
        fill_colour(dc, &r, !on ? 0xBFBFBFu : main || down ? GetSysColor(COLOR_HIGHLIGHT) : 0xADADADu, 1);
        if (style & BS_ICON) {
            icon(dc, (uint64_t)GetWindowLongPtrW(wnd, AT_IMAGE), &r, 1);
        } else if (style & BS_BITMAP) {
            image(dc, (uint64_t)GetWindowLongPtrW(wnd, AT_IMAGE), &r, 1);
        } else if (s) {
            t = (urect_t){r.left + 3, r.top + 2, r.right - 3, r.bottom - 2};
            how |= (style & (BS_LEFT | BS_RIGHT)) == BS_LEFT ? 0u : (style & (BS_LEFT | BS_RIGHT)) == BS_RIGHT ? DT_RIGHT : DT_CENTER;
            if (style & BS_MULTILINE) {
                urect_t all = t;

                (void)DrawTextW(dc, s, -1, &all, how | DT_CALCRECT);
                t.top += (t.bottom - t.top - (all.bottom - all.top)) / 2;
            }
            how |= (style & (BS_TOP | BS_BOTTOM)) == BS_TOP ? 0u : (style & (BS_TOP | BS_BOTTOM)) == BS_BOTTOM ? DT_BOTTOM : DT_VCENTER;
            (void)DrawTextW(dc, s, -1, &t, how);
        }
        if (state & BST_FOCUS) {
            (void)DrawFocusRect(dc, &(urect_t){r.left + 3, r.top + 3, r.right - 3, r.bottom - 3});
        }
    } else {
        const int32_t y = (style & (BS_TOP | BS_BOTTOM)) == BS_TOP ? 2 : (r.bottom - 13) / 2;

        (void)FillRect(dc, &r, brush);
        mark(dc, (style & BS_LEFTTEXT) ? r.right - 13 : 0, y, type, state, on);
        t.left += (style & BS_LEFTTEXT) ? 0 : 17;
        t.right -= (style & BS_LEFTTEXT) ? 17 : 0;
        if (s) {
            how |= (style & BS_MULTILINE) || (style & (BS_TOP | BS_BOTTOM)) == BS_TOP ? 0u : DT_VCENTER;
            (void)DrawTextW(dc, s, -1, &t, how);
            if ((state & BST_FOCUS) && s[0]) {
                urect_t all = t;

                (void)DrawTextW(dc, s, -1, &all, (how & ~DT_VCENTER) | DT_CALCRECT);
                all.top = (style & BS_MULTILINE) ? all.top : (r.bottom - (all.bottom - all.top)) / 2;
                (void)DrawFocusRect(dc, &(urect_t){all.left - 1, all.top, all.right + 1, all.top + 16});
            }
        }
    }
    if (was) {
        (void)SelectObject(dc, was);
    }
    uh_free(s);
}

static void paint_by(uint64_t wnd, uint64_t given, void (*fn)(uint64_t, uint64_t)) {
    upaint_t ps;

    if (given) {
        fn(wnd, given);
        return;
    }
    (void)BeginPaint(wnd, &ps);
    fn(wnd, ps.dc);
    (void)EndPaint(wnd, &ps);
}

static int inside(uint64_t wnd, int64_t lp) {
    const int32_t x = (int16_t)lp, y = (int16_t)(lp >> 16);
    urect_t r;

    return GetClientRect(wnd, &r) && x >= 0 && y >= 0 && x < r.right && y < r.bottom;
}

/* Every kind of button is this one: what it is asked depends on the kind, its state is kept
 * in the window's extra bytes, and its parent hears of a click and not of what made it. */
static int64_t button_proc(uint64_t wnd, uint32_t msg, uint64_t wp, int64_t lp) {
    const uint32_t style = style_of(wnd), type = style & BS_TYPE, state = state_of(wnd);
    int64_t was;

    switch (msg) {
    case WM_CREATE:
        user_through(wnd, type == BS_GROUP);
        return 0;
    case WM_GETDLGCODE:
        return type == BS_GROUP ? DLGC_STATIC : type == BS_DEFPUSH ? DLGC_BUTTON | DLGC_DEFPUSHBUTTON :
               type == BS_PUSH ? DLGC_BUTTON | DLGC_UNDEFPUSHBUTTON : is_radio(type) ? DLGC_BUTTON | DLGC_RADIOBUTTON : DLGC_BUTTON;
    case WM_ERASEBKGND:
        return 1;                    /* drawn whole, at once */
    case WM_PAINT:
        paint_by(wnd, wp, paint_button);
        return 0;
    case WM_SETTEXT:
        was = DefWindowProcW(wnd, msg, wp, lp);
        if (type == BS_GROUP) {      /* a shorter title uncovers what it stood on */
            urect_t r = {0, 0, 0, 20};
            urect_t all;

            (void)GetClientRect(wnd, &all);
            r.right = all.right;
            (void)MapWindowPoints(wnd, GetParent(wnd), (upoint_t *)(void *)&r, 2);
            (void)InvalidateRect(GetParent(wnd), &r, 1);
        }
        (void)InvalidateRect(wnd, 0, 0);
        return was;
    case WM_ENABLE:
        (void)InvalidateRect(wnd, 0, 0);
        return 0;
    case WM_SETFONT:
        (void)SetWindowLongPtrW(wnd, AT_FONT, (int64_t)wp);
        if (lp & 0xFFFF) {
            (void)InvalidateRect(wnd, 0, 1);
        }
        return 0;
    case WM_GETFONT:
        return GetWindowLongPtrW(wnd, AT_FONT);
    case WM_SETFOCUS:                /* said only where it was asked for */
        set_state(wnd, 0, BST_FOCUS);
        if (style & BS_NOTIFY) {
            (void)tell_parent(wnd, BN_SETFOCUS);
        }
        return 0;
    case WM_KILLFOCUS:               /* one held down is let go, and that is no click */
        set_state(wnd, BST_FOCUS | BST_PUSHED | BY_KEY | BY_MOUSE, 0);
        if (state & BY_MOUSE) {
            (void)ReleaseCapture();
        }
        if (style & BS_NOTIFY) {
            (void)tell_parent(wnd, BN_KILLFOCUS);
        }
        return 0;
    case WM_LBUTTONDBLCLK:
        if (type == BS_RADIO || type == BS_OWNERDRAW || (style & BS_NOTIFY)) {
            (void)tell_parent(wnd, BN_DBLCLK);
            return 0;
        }
        __attribute__((fallthrough));
    case WM_LBUTTONDOWN:
        (void)SetFocus(wnd);
        (void)SetCapture(wnd);
        set_state(wnd, 0, BST_PUSHED | BY_MOUSE);
        return 0;
    case WM_MOUSEMOVE:
        if (state & BY_MOUSE) {
            set_state(wnd, BST_PUSHED, inside(wnd, lp) ? BST_PUSHED : 0u);
        }
        return 0;
    case WM_LBUTTONUP:
        if (state & BY_MOUSE) {
            set_state(wnd, BST_PUSHED | BY_MOUSE, 0);
            (void)ReleaseCapture();
            if (inside(wnd, lp)) {
                clicked(wnd);
            }
        }
        return 0;
    case WM_CAPTURECHANGED:
        set_state(wnd, BST_PUSHED | BY_MOUSE, 0);
        return 0;
    case WM_KEYDOWN:
        if (wp == ' ' && !(state & (BY_MOUSE | BY_KEY))) {
            set_state(wnd, 0, BST_PUSHED | BY_KEY);
        }
        return 0;
    case WM_KEYUP:
        if (wp == ' ' && (state & BY_KEY)) {
            set_state(wnd, BST_PUSHED | BY_KEY, 0);
            clicked(wnd);
        }
        return 0;
    case BM_CLICK:
        if (!(style & WS_DISABLED)) {
            (void)SendMessageW(wnd, WM_LBUTTONDOWN, 1, 0);
            (void)SendMessageW(wnd, WM_LBUTTONUP, 0, 0);
        }
        return 0;
    case BM_GETCHECK:
        return is_box(type) ? state & 3u : 0u;
    case BM_SETCHECK:
        set_check(wnd, type, (uint32_t)wp);
        return 0;
    case BM_GETSTATE:
        return state & 0xFu;
    case BM_SETSTATE:
        set_state(wnd, BST_PUSHED, wp ? BST_PUSHED : 0u);
        return 0;
    case BM_SETSTYLE:
        (void)SetWindowLongPtrW(wnd, GWL_STYLE, (style & 0xFFFF0000u) | ((uint32_t)wp & 0xFFFFu));
        if (lp) {
            (void)InvalidateRect(wnd, 0, 0);
        }
        return 0;
    case BM_GETIMAGE:
        return GetWindowLongPtrW(wnd, AT_IMAGE);
    case BM_SETIMAGE:
        was = SetWindowLongPtrW(wnd, AT_IMAGE, (int64_t)lp);
        (void)InvalidateRect(wnd, 0, 0);
        return was;
    default:
        return DefWindowProcW(wnd, msg, wp, lp);
    }
}

/* ---- labels ------------------------------------------------------------------------------- */

#define SS_CENTER       1u
#define SS_RIGHT        2u
#define SS_ICON         3u
#define SS_BLACKRECT    4u
#define SS_WHITERECT    6u
#define SS_WHITEFRAME   9u
#define SS_SIMPLE       0xBu
#define SS_LEFTNOWRAP   0xCu
#define SS_OWNERDRAW    0xDu
#define SS_BITMAP       0xEu
#define SS_ETCHEDHORZ   0x10u
#define SS_ETCHEDVERT   0x11u
#define SS_ETCHEDFRAME  0x12u
#define SS_TYPE         0x1Fu
#define SS_REALSIZECONTROL 0x40u
#define SS_NOPREFIX     0x80u
#define SS_NOTIFY       0x100u
#define SS_CENTERIMAGE  0x200u
#define STM_SETICON  0x170u
#define STM_GETICON  0x171u
#define STM_SETIMAGE 0x172u
#define STM_GETIMAGE 0x173u

static void paint_static(uint64_t wnd, uint64_t dc) {
    const uint32_t style = style_of(wnd), type = style & SS_TYPE;
    uint32_t how = DT_EXPANDTABS | ((style & SS_NOPREFIX) ? DT_NOPREFIX : 0u);
    uint64_t brush, was;
    urect_t r;
    wch *s;

    (void)GetClientRect(wnd, &r);
    if (type == SS_OWNERDRAW) {
        owner_draws(wnd, dc, 5u, 1u);
        return;
    }
    if (type >= SS_BLACKRECT && type <= SS_WHITEFRAME) {
        static const uint8_t with[3] = {BLACK_BRUSH, GRAY_BRUSH, WHITE_BRUSH};
        const uint64_t b = GetStockObject(with[(type - SS_BLACKRECT) % 3u]);

        (void)(type <= SS_WHITERECT ? FillRect(dc, &r, b) : FrameRect(dc, &r, b));
        return;
    }
    if (type >= SS_ETCHEDHORZ && type <= SS_ETCHEDFRAME) {
        r.bottom = type == SS_ETCHEDHORZ ? r.top + 1 : r.bottom;
        r.right = type == SS_ETCHEDVERT ? r.left + 1 : r.right;
        fill_colour(dc, &r, GetSysColor(COLOR_BTNSHADOW), 1);
        return;
    }
    was = use_font(wnd, dc);
    brush = ground(wnd, dc, WM_CTLCOLORSTATIC);
    (void)FillRect(dc, &r, brush);
    if (type == SS_BITMAP) {
        const uint64_t b = (uint64_t)GetWindowLongPtrW(wnd, AT_IMAGE);

        if (b) {
            image(dc, b, &r, (style & SS_CENTERIMAGE) != 0u);
        }
    } else if (type == SS_ICON) {
        icon(dc, (uint64_t)GetWindowLongPtrW(wnd, AT_IMAGE), &r, (style & SS_CENTERIMAGE) != 0u);
    } else if ((s = user_text(wnd)) != 0) {
        if (!IsWindowEnabled(wnd)) {
            (void)SetTextColor(dc, GetSysColor(COLOR_GRAYTEXT));
        }
        how |= type == SS_CENTER ? DT_CENTER : type == SS_RIGHT ? DT_RIGHT : 0u;
        how |= (style & SS_CENTERIMAGE) ? DT_SINGLELINE | DT_VCENTER : type == SS_SIMPLE ? DT_SINGLELINE :
               type == SS_LEFTNOWRAP ? 0u : DT_WORDBREAK;
        (void)DrawTextW(dc, s, -1, &r, how);
        uh_free(s);
    }
    if (was) {
        (void)SelectObject(dc, was);
    }
}

/* A picture's own size is the window's, unless it was told to keep the one it has. */
static int64_t put_image(uint64_t wnd, uint64_t h) {
    struct { int32_t type, w, h, stride; uint16_t planes, bpp; uint64_t bits; } b = {0};
    const int64_t was = SetWindowLongPtrW(wnd, AT_IMAGE, (int64_t)h);
    const uint32_t style = style_of(wnd), type = style & SS_TYPE;
    upoint_t size = {0, 0};

    if (h && !(style & (SS_CENTERIMAGE | SS_REALSIZECONTROL))) {
        if (type == SS_ICON) {
            (void)user_icon_size(h, &size);
        } else if (type == SS_BITMAP && GetObjectW(h, (int32_t)sizeof(b), &b)) {
            size = (upoint_t){b.w, b.h};
        }
        if (size.x > 0 && size.y > 0) {
            (void)SetWindowPos(wnd, 0, 0, 0, size.x, size.y, 2u | 4u | SWP_NOACTIVATE);   /* where it is, in its order */
        }
    }
    (void)InvalidateRect(wnd, 0, 0);
    return was;
}

/* Its text names the picture: a number, or a name that is one of the program's. */
static void named_image(uint64_t wnd, const ucreate_t *c) {
    const uint32_t type = (uint32_t)c->style & SS_TYPE;
    const wch *name = c->name;
    wch *text = (uintptr_t)name > 0xFFFFu ? user_text(wnd) : 0;
    uint64_t h = 0;

    name = text ? text : name;
    if (name && (!text || *text) && type == SS_ICON) {
        h = LoadImageW(c->instance, name, 1, 0, 0, 0x8040u);   /* LR_SHARED | LR_DEFAULTSIZE */
        h = h ? h : LoadImageW(c->instance, name, 2, 0, 0, 0x8040u);
    } else if (name && (!text || *text) && type == SS_BITMAP) {
        h = LoadImageW(c->instance, name, 0, 0, 0, 0);
    }
    uh_free(text);
    if (h) {
        (void)put_image(wnd, h);
    }
}

static int64_t static_proc(uint64_t wnd, uint32_t msg, uint64_t wp, int64_t lp) {
    int64_t was;

    switch (msg) {
    case WM_CREATE:
        user_through(wnd, !(style_of(wnd) & SS_NOTIFY));
        named_image(wnd, (const ucreate_t *)(intptr_t)lp);
        return 0;
    case WM_GETDLGCODE:
        return DLGC_STATIC;
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT:
        paint_by(wnd, wp, paint_static);
        return 0;
    case WM_SETTEXT:
        was = DefWindowProcW(wnd, msg, wp, lp);
        (void)InvalidateRect(wnd, 0, 0);
        return was;
    case WM_ENABLE:
        (void)InvalidateRect(wnd, 0, 0);
        return 0;
    case WM_SETFONT:
        (void)SetWindowLongPtrW(wnd, AT_FONT, (int64_t)wp);
        if (lp & 0xFFFF) {
            (void)InvalidateRect(wnd, 0, 1);
        }
        return 0;
    case WM_GETFONT:
        return GetWindowLongPtrW(wnd, AT_FONT);
    case WM_LBUTTONDOWN:
        (void)tell_parent(wnd, 0);   /* STN_CLICKED */
        return 0;
    case WM_LBUTTONDBLCLK:
        (void)tell_parent(wnd, 1);
        return 0;
    case STM_GETICON:
    case STM_GETIMAGE:
        return GetWindowLongPtrW(wnd, AT_IMAGE);
    case STM_SETICON:
    case STM_SETIMAGE:
        return put_image(wnd, msg == STM_SETICON ? wp : (uint64_t)lp);
    default:
        return DefWindowProcW(wnd, msg, wp, lp);
    }
}

/* ---- the classes -------------------------------------------------------------------------- */

int64_t DefDlgProcW(uint64_t wnd, uint32_t msg, uint64_t wp, int64_t lp);

int controls_start(void) {
    const uclassex_t c[3] = {
        {.proc = button_proc, .wnd_extra = KEPT, .cls_name = u"Button"},
        {.proc = static_proc, .wnd_extra = KEPT, .cls_name = u"Static"},
        {.proc = DefDlgProcW, .wnd_extra = 30, .cls_name = (const void *)32770}};   /* DLGWINDOWEXTRA */

    for (uint32_t i = 0; i < 3u; i++) {
        uclassex_t one = c[i];

        one.size = sizeof(one);
        one.style = 0x4000u | CS_DBLCLKS | 3u;   /* everybody's, and drawn again at another size */
        one.cursor = 0x10000u + 32512u;
        if (!RegisterClassExW(&one)) {
            return 0;
        }
    }
    return scroll_start() && edit_start() && list_start() && combo_start() && menu_start();
}
