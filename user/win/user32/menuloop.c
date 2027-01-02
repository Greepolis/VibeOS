/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Menus as they are seen and used (docs/abi/windows.md W9 step 4): the bar at the top of a
 * window, the windows that pop up from it or anywhere, and the loop that has the mouse and the
 * keys meanwhile. What is in them is menu.c's.
 *
 * The loop is the caller's thread's: TrackPopupMenu comes back when something was chosen. The
 * window it is for has the mouse captured, so every surface's pointer comes to one place, and
 * the focus stays where it was. Each level is told of by its window, and each call to the
 * program may have destroyed anything, so nothing is kept over one but handles. */

#include "vibeos_user32.h"

#define DEEP    16
#define ROW_H   20
#define BAR_ROW 20                   /* what AdjustWindowRect reckons with */
#define LINE_H  7
#define CHECK_W 24                   /* before the text: room for a check mark */
#define ARROW_W 18                   /* and behind it, for what has more under it */
#define PAD     8                    /* round a word of the bar */

#define TPM_RIGHTBUTTON 0x002u
#define TPM_CENTER      0x004u
#define TPM_RIGHT       0x008u
#define TPM_VCENTER     0x010u
#define TPM_BOTTOM      0x020u
#define TPM_NONOTIFY    0x080u
#define TPM_RETURNCMD   0x100u

typedef struct { uint64_t menu, wnd; int32_t sel; } level_t;

/* One at a time: whoever has it has the mouse. */
static struct {
    uint64_t wnd;                    /* whom it is for; null when there is none */
    uint32_t tid, flags;
    int bar, n;                      /* whether level 0 is a window's bar; how many are open */
    int end, chosen;
    uint64_t from;                   /* out of which menu, which row of it, and its number */
    int32_t row;
    uint32_t id;
    level_t at[DEEP];
} g;

int uh_menu_on(void) { return g.wnd != 0u; }

/* ---- how large it is ---------------------------------------------------------------------- */

static int32_t tab_in(const wch *s) {
    int32_t i = 0;

    while (s && s[i] && s[i] != '\t') {
        i++;
    }
    return i;
}

static int32_t wide_of(uint64_t dc, const wch *s, int32_t n) {
    urect_t r = {0, 0, 0, 0};

    if (s && n) {
        (void)DrawTextW(dc, s, n, &r, DT_SINGLELINE | DT_CALCRECT);
    }
    return r.right;
}

typedef struct { int32_t type, w, h, bytes; uint16_t planes, bits; void *px; } ubitmap_t;

/* One row's: the text, what follows its tab, and the height. */
static void measure(uint64_t dc, uint64_t wnd, const mrow_t *m, int bar, upoint_t *size, int32_t *after) {
    const int32_t tab = tab_in(m->text);
    ubitmap_t b;

    *after = m->text && m->text[tab] ? wide_of(dc, m->text + tab + 1, -1) : 0;
    *size = (upoint_t){wide_of(dc, m->text, tab), bar ? BAR_ROW : ROW_H};
    if (m->type & MFT_SEPARATOR) {
        *size = (upoint_t){0, bar ? BAR_ROW : LINE_H};
    } else if (m->type & MFT_OWNERDRAW) {
        umeasure_t ask = {1u, 0, m->id, 0, 0, m->data};

        (void)SendMessageW(wnd, WM_MEASUREITEM, 0, (int64_t)(intptr_t)&ask);
        *size = (upoint_t){(int32_t)(ask.width & 0x7FFFu), ask.height ? (int32_t)(ask.height & 0x7FFFu) : ROW_H};
    } else if (m->bitmap > 11u && GetObjectW(m->bitmap, sizeof(b), &b) == (int32_t)sizeof(b)) {   /* below it are signs for ready ones */
        size->x += b.w + (m->text ? 4 : 0);
        size->y = size->y > b.h + 4 ? size->y : b.h + 4;
    }
}

/* Puts each row of a window's menu in its place, from 0, 0. A new column begins at a break. */
static upoint_t lay_out(uint64_t h, uint64_t wnd) {
    const uint64_t dc = GetDC(0);
    const int32_t n = GetMenuItemCount(h);
    int32_t x = 0, tallest = 0, first = 0;

    while (first < n) {
        int32_t text = 0, after = 0, y = 0, i = first, w;

        for (; i < n; i++) {
            mrow_t m;
            upoint_t size;
            int32_t key;

            if (!user_menu_row(h, i, &m)) {
                break;
            }
            if (i > first && (m.type & (MFT_BREAK | MFT_BARBREAK))) {
                uh_free(m.text);
                break;
            }
            measure(dc, wnd, &m, 0, &size, &key);
            uh_free(m.text);
            user_menu_place(h, i, &(urect_t){x, y, x, y + size.y});
            y += size.y;
            text = text > size.x ? text : size.x;
            after = after > key ? after : key;
        }
        w = CHECK_W + text + (after ? 12 + after : 0) + ARROW_W;
        for (int32_t k = first; k < i; k++) {
            mrow_t m;

            if (user_menu_row(h, k, &m)) {
                uh_free(m.text);
                m.r.right = x + w;
                user_menu_place(h, k, &m.r);
            }
        }
        x += w;
        tallest = tallest > y ? tallest : y;
        if (i == first) {
            break;
        }
        first = i;
    }
    (void)ReleaseDC(0, dc);
    return (upoint_t){x ? x : CHECK_W + ARROW_W, tallest ? tallest : ROW_H};
}

/* A bar's rows go on below where there is no more room. How high that makes it. */
int32_t uh_menu_high(uint64_t h, uint64_t wnd, int32_t w) {
    const uint64_t dc = GetDC(0);
    const int32_t n = GetMenuItemCount(h);
    int32_t x = 0, y = 0, high = BAR_ROW;

    for (int32_t i = 0; i < n; i++) {
        upoint_t size;
        int32_t after;
        mrow_t m;

        if (!user_menu_row(h, i, &m)) {
            break;
        }
        measure(dc, wnd, &m, 1, &size, &after);
        uh_free(m.text);
        size.x += 2 * PAD;
        if (x && (x + size.x > w || (m.type & (MFT_BREAK | MFT_BARBREAK)))) {
            x = 0;
            y += high;
            high = BAR_ROW;
        }
        high = high > size.y ? high : size.y;
        user_menu_place(h, i, &(urect_t){x, y, x + size.x, y + high});
        x += size.x;
    }
    (void)ReleaseDC(0, dc);
    return y + high;
}

/* ---- how it looks ------------------------------------------------------------------------------ */

static void fill(uint64_t dc, int32_t l, int32_t t, int32_t r, int32_t b, int colour) {
    (void)FillRect(dc, &(urect_t){l, t, r, b}, GetSysColorBrush(colour));
}

static void sign(uint64_t dc, const urect_t *r, int round, int colour) {
    const int32_t x = r->left + CHECK_W / 2, y = (r->top + r->bottom) / 2;

    if (round) {
        fill(dc, x - 2, y - 3, x + 2, y + 3, colour);
        fill(dc, x - 3, y - 2, x + 3, y + 2, colour);
        return;
    }
    for (int32_t i = 0; i < 9; i++) {   /* down for three, and up for six */
        const int32_t at = i < 3 ? y + i : y + 4 - i;

        fill(dc, x - 4 + i, at, x - 3 + i, at + 3, colour);
    }
}

static void draw_row(uint64_t dc, uint64_t h, uint64_t wnd, int32_t i, int hot, int bar) {
    uint64_t own_back = 0;
    mrow_t m;
    int ink;

    (void)user_menu_style(h, &own_back);
    if (!user_menu_row(h, i, &m)) {
        return;
    }
    hot = (hot || (m.state & MFS_HILITE)) && !(m.type & MFT_SEPARATOR);
    ink = (m.state & MFS_GRAYED) ? 17 : hot ? 14 : 7;
    if (m.type & MFT_OWNERDRAW) {
        const uint32_t state = (hot ? 1u : 0u) | ((m.state & MFS_GRAYED) ? 6u : 0u) | ((m.state & MFS_CHECKED) ? 8u : 0u) |
                               ((m.state & MFS_DEFAULT) ? 0x20u : 0u);
        const udrawitem_t d = {1u, 0, m.id, 1u, state, h, dc, m.r, m.data};
        const int saved = SaveDC(dc);

        (void)SendMessageW(wnd, WM_DRAWITEM, 0, (int64_t)(intptr_t)&d);
        (void)RestoreDC(dc, saved);
    } else {
        const int32_t tab = tab_in(m.text);
        urect_t t = m.r;
        ubitmap_t b;

        (void)FillRect(dc, &m.r, hot ? GetSysColorBrush(29) : own_back ? own_back : GetSysColorBrush(4));
        t.left += bar ? PAD : CHECK_W;
        t.right -= bar ? PAD : ARROW_W;
        if (m.type & MFT_SEPARATOR) {
            if (!bar) {
                fill(dc, m.r.left + 2, m.r.top + 3, m.r.right - 2, m.r.top + 4, 16);
            }
        } else if (m.bitmap > 11u && GetObjectW(m.bitmap, sizeof(b), &b) == (int32_t)sizeof(b)) {
            const uint64_t from = CreateCompatibleDC(dc), was = SelectObject(from, m.bitmap);

            (void)BitBlt(dc, t.left, (t.top + t.bottom - b.h) / 2, b.w, b.h, from, 0, 0, 0x00CC0020u);
            (void)SelectObject(from, was);
            (void)DeleteDC(from);
            t.left += b.w + 4;
        }
        (void)SetBkMode(dc, 1);
        (void)SetTextColor(dc, GetSysColor(ink));
        for (int k = 0; m.text && k <= ((m.state & MFS_DEFAULT) != 0u); k++, t.left++) {   /* in bold: once more beside it */
            (void)DrawTextW(dc, m.text, tab, &t, DT_SINGLELINE | DT_VCENTER);
        }
        if (m.text && m.text[tab]) {
            (void)DrawTextW(dc, m.text + tab + 1, -1, &t, DT_SINGLELINE | DT_VCENTER | DT_RIGHT);
        }
        if (!bar && (m.state & MFS_CHECKED)) {
            sign(dc, &m.r, (m.type & MFT_RADIOCHECK) != 0u, ink);
        }
        for (int32_t k = 0; !bar && m.sub && k < 4; k++) {
            fill(dc, m.r.right - 10 + k, (m.r.top + m.r.bottom) / 2 - 3 + k, m.r.right - 9 + k, (m.r.top + m.r.bottom) / 2 + 4 - k, ink);
        }
    }
    uh_free(m.text);
}

/* A window's bar, in the window's own coordinates. */
void uh_menu_bar(uint64_t wnd, uint64_t dc, const urect_t *r) {
    const uint64_t h = GetMenu(wnd);
    const int mine = g.wnd == wnd && g.bar && g.n, saved = SaveDC(dc);

    (void)FillRect(dc, r, GetSysColorBrush(30));
    (void)SetViewportOrgEx(dc, r->left, r->top, 0);
    for (int32_t i = 0, n = GetMenuItemCount(h); i < n; i++) {
        draw_row(dc, h, wnd, i, mine && g.at[0].sel == i, 1);
    }
    (void)RestoreDC(dc, saved);
}

static int64_t popup_proc(uint64_t wnd, uint32_t msg, uint64_t wp, int64_t lp) {
    const uint64_t h = (uint64_t)GetWindowLongPtrW(wnd, 0);
    upaint_t ps;
    urect_t r;

    switch (msg) {
    case WM_PAINT: {
        int32_t sel = -1;

        for (int k = 0; k < g.n; k++) {
            sel = g.at[k].wnd == wnd ? g.at[k].sel : sel;
        }
        (void)BeginPaint(wnd, &ps);
        (void)GetClientRect(wnd, &r);
        fill(ps.dc, r.left, r.top, r.right, r.bottom, 4);
        for (int32_t i = 0, n = GetMenuItemCount(h); i < n; i++) {
            draw_row(ps.dc, h, g.wnd, i, i == sel, 0);
        }
        (void)EndPaint(wnd, &ps);
        return 0;
    }
    case WM_ERASEBKGND:
        return 1;
    case WM_CANCELMODE:              /* the compositor sent it away */
        uh_menu_end(0);
        return 0;
    case 0x01E1u:                    /* MN_GETHMENU */
        return (int64_t)h;
    default:
        return DefWindowProcW(wnd, msg, wp, lp);
    }
}

int menu_start(void) {
    const uclassex_t c = {.size = sizeof(c), .style = 0x4000u, .proc = popup_proc, .wnd_extra = 8, .cursor = 0x10000u + 32512u,
                          .cls_name = u"#32768"};

    return RegisterClassExW(&c) != 0u;
}

/* ---- opening and closing ---------------------------------------------------------------------------- */

static int still(void) { return g.wnd && !g.end && IsWindow(g.wnd); }

static void say(uint32_t msg, uint64_t wp, int64_t lp) {
    if (!(g.flags & TPM_NONOTIFY) && IsWindow(g.wnd)) {
        (void)SendMessageW(g.wnd, msg, wp, lp);
    }
}

/* For EndMenu, and for whatever takes the mouse or the focus away. */
void uh_menu_end(uint64_t wnd) {
    if (g.wnd && (!wnd || wnd == g.wnd)) {
        g.end = 1;
        (void)PostMessageW(g.wnd, WM_NULL, 0, 0);   /* the loop may be waiting */
    }
}

ubool_t EndMenu(void) {
    const ubool_t was = g.wnd != 0u;

    uh_menu_end(0);
    return was;
}

static void redraw(int k, int32_t i) {
    mrow_t m;

    if (g.bar && !k) {
        uh_frame(g.wnd);
    } else if (user_menu_row(g.at[k].menu, i, &m)) {
        uh_free(m.text);
        (void)InvalidateRect(g.at[k].wnd, &m.r, 0);
    }
}

static void close_to(int n) {
    while (g.n > n) {
        const level_t l = g.at[--g.n];

        if (l.wnd) {
            (void)DestroyWindow(l.wnd);
            say(WM_UNINITMENUPOPUP, l.menu, 0);
        }
    }
}

/* Marks a row and says so; whatever was open further on closes. -1 is none. */
static void select(int k, int32_t i) {
    const int32_t was = g.at[k].sel;
    mrow_t m;

    if (was == i && g.n == k + 1) {
        return;
    }
    close_to(k + 1);
    g.at[k].sel = i;
    redraw(k, was);
    redraw(k, i);
    if (user_menu_row(g.at[k].menu, i, &m)) {
        const uint32_t flags = (m.type & 0xFFFu & ~MFT_RADIOCHECK) | m.state | 0x80u | (m.sub ? 0x10u : 0u) | 0x8000u;

        uh_free(m.text);
        say(WM_MENUSELECT, ((m.sub ? (uint32_t)i : m.id) & 0xFFFFu) | flags << 16, (int64_t)g.at[k].menu);
    } else if (k) {                  /* what it is under is, then */
        say(WM_MENUSELECT, ((uint32_t)g.at[k - 1].sel & 0xFFFFu) | 0x8090u << 16, (int64_t)g.at[k - 1].menu);
    }
}

/* From row `from` (or one before the first) to the next that is not a line. */
static int32_t next_row(uint64_t h, int32_t from, int32_t step) {
    const int32_t n = GetMenuItemCount(h);

    for (int32_t k = 0; k < n; k++) {
        mrow_t m;

        from = from < 0 && step < 0 ? n - 1 : (from + step + n) % n;
        if (user_menu_row(h, from, &m)) {
            uh_free(m.text);
            if (!(m.type & MFT_SEPARATOR)) {
                return from;
            }
        }
    }
    return -1;
}

/* `around` is on the screen; its window appears below it, or on its right. */
static int open_level(uint64_t h, const urect_t *around, int right, int32_t place) {
    const uint64_t up = g.n ? g.at[g.n - 1].wnd : 0u;
    upoint_t size;
    uint64_t wnd;

    if (g.n == DEEP || !IsMenu(h)) {
        return 0;
    }
    say(WM_INITMENUPOPUP, h, (uint32_t)place & 0xFFFFu);   /* a program may fill it only now */
    if (!still() || !IsMenu(h)) {
        return 0;
    }
    size = lay_out(h, g.wnd);
    wnd = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE, u"#32768", 0, WS_POPUP | WS_BORDER,
                          right ? around->right : around->left, right ? around->top : around->bottom,
                          size.x + 2, size.y + 2, up ? up : g.wnd, 0, 0, 0);
    if (!wnd) {
        return 0;
    }
    (void)SetWindowLongPtrW(wnd, 0, (int64_t)h);
    user_popup(wnd, around, right);
    g.at[g.n++] = (level_t){h, wnd, -1};
    (void)SetWindowPos(wnd, 0, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    return 1;
}

/* Where a level's rows begin, on the screen. */
static upoint_t begins(uint64_t wnd, uint64_t popup) {
    upoint_t p = {0, 0};
    urect_t r, all;

    if (popup) {
        (void)MapWindowPoints(popup, 0, &p, 1);
    } else if (user_bar_at(wnd, &r) && GetWindowRect(wnd, &all)) {
        p = (upoint_t){all.left + r.left, all.top + r.top};
    }
    return p;
}

static urect_t on_screen(int k, int32_t i) {
    const upoint_t o = begins(g.wnd, g.at[k].wnd);
    mrow_t m = {0};

    if (user_menu_row(g.at[k].menu, i, &m)) {
        uh_free(m.text);
        (void)OffsetRect(&m.r, o.x, o.y);
    }
    return m.r;
}

/* What is under the marked row, if it has anything and may. `first`: with its first row marked. */
static int open_marked(int first) {
    const int k = g.n - 1;
    const urect_t r = on_screen(k, g.at[k].sel);
    mrow_t m;

    if (!user_menu_row(g.at[k].menu, g.at[k].sel, &m)) {
        return 0;
    }
    uh_free(m.text);
    if (!m.sub || (m.state & MFS_GRAYED) || !open_level(m.sub, &r, !(g.bar && !k), g.at[k].sel)) {
        return 0;
    }
    if (first) {
        select(g.n - 1, next_row(m.sub, -1, 1));
    }
    return 1;
}

/* Meant: the marked row of the last level. */
static void choose(void) {
    const level_t l = g.at[g.n - 1];
    mrow_t m;

    if (!user_menu_row(l.menu, l.sel, &m)) {
        return;
    }
    uh_free(m.text);
    if (m.sub) {
        (void)open_marked(0);
    } else if (!(m.type & MFT_SEPARATOR) && !(m.state & MFS_GRAYED)) {
        g.chosen = g.end = 1;
        g.from = l.menu;
        g.row = l.sel;
        g.id = m.id;
    }
}

/* ---- the mouse and the keys --------------------------------------------------------------------------- */

static int32_t row_under(uint64_t h, upoint_t o, upoint_t p) {
    for (int32_t i = 0, n = GetMenuItemCount(h); i < n; i++) {
        mrow_t m;

        if (user_menu_row(h, i, &m)) {
            uh_free(m.text);
            if (p.x >= o.x + m.r.left && p.x < o.x + m.r.right && p.y >= o.y + m.r.top && p.y < o.y + m.r.bottom) {
                return i;
            }
        }
    }
    return -1;
}

/* The level a point is in, or -1; the last one first, which is on top. */
static int level_under(upoint_t p, int32_t *row) {
    for (int k = g.n - 1; k >= 0; k--) {
        urect_t r;

        *row = row_under(g.at[k].menu, begins(g.wnd, g.at[k].wnd), p);
        if (*row >= 0 || (g.at[k].wnd && GetWindowRect(g.at[k].wnd, &r) && p.x >= r.left && p.x < r.right && p.y >= r.top && p.y < r.bottom)) {
            return k;
        }
    }
    *row = -1;
    return -1;
}

static void with_mouse(uint32_t msg, upoint_t p) {
    const int press = msg == WM_LBUTTONDOWN || msg == WM_LBUTTONDBLCLK || msg == WM_RBUTTONDOWN;
    const int release = msg == WM_LBUTTONUP || (msg == WM_RBUTTONUP && (g.flags & TPM_RIGHTBUTTON));
    int32_t i;
    const int k = level_under(p, &i);

    if (press) {
        if (k < 0 || (g.bar && !k && g.n > 1 && i == g.at[0].sel)) {   /* beside all of it, or the same word again */
            g.end = 1;
        } else if (i >= 0) {
            select(k, i);
            (void)(still() && open_marked(0));
        }
    } else if (release) {
        if (k >= 0 && i >= 0 && k == g.n - 1 && i == g.at[k].sel) {
            mrow_t m;

            if (user_menu_row(g.at[k].menu, i, &m)) {
                uh_free(m.text);
                if (!m.sub) {
                    choose();
                }
            }
        }
    } else if (msg == WM_MOUSEMOVE) {
        const int opened = g.n > 1;

        if (k >= 0 && i >= 0 && i != g.at[k].sel && (!g.bar || k || opened)) {
            select(k, i);            /* and what it has opens as it comes by */
            (void)(still() && open_marked(0));
        } else if (k < 0 && g.at[g.n - 1].wnd) {
            select(g.n - 1, -1);
        }
    }
}

static uint32_t upper(uint32_t c) { return (uint32_t)(uintptr_t)CharUpperW((wch *)(uintptr_t)(c & 0xFFFFu)); }

/* The letter a row is called by: the one behind an &, or else its first. */
static int called(const wch *s, uint32_t c) {
    uint32_t i = 0;

    while (s && s[i]) {
        if (s[i] == '&' && s[i + 1u] != '&') {
            return upper(s[i + 1u]) == upper(c);
        }
        i += s[i] == '&' ? 2u : 1u;   /* two of them are one that is meant */
    }
    return s && s[0] && upper(s[0]) == upper(c);
}

static void with_letter(uint32_t c) {
    const int k = g.n - 1;
    const uint64_t h = g.at[k].menu;
    const int32_t n = GetMenuItemCount(h);
    int32_t first = -1, others = 0;
    int64_t got;

    for (int32_t j = 1; j <= n; j++) {   /* from behind the marked one */
        const int32_t i = (g.at[k].sel + j + n) % n;
        mrow_t m;

        if (user_menu_row(h, i, &m)) {
            if (called(m.text, c)) {
                others += first >= 0;
                first = first < 0 ? i : first;
            }
            uh_free(m.text);
        }
    }
    if (first < 0) {                 /* the program may know */
        got = SendMessageW(g.wnd, WM_MENUCHAR, (c & 0xFFFFu) | (k || !g.bar ? 0x10u << 16 : 0u), (int64_t)h);
        g.end |= (got >> 16 & 0xFFFF) == 1;
        first = (got >> 16 & 0xFFFF) >= 2 ? (int32_t)(got & 0xFFFF) : -1;
        others = (got >> 16 & 0xFFFF) == 3;
        if (first < 0) {
            return;                  /* Windows beeps; here there is no sound */
        }
    }
    if (still() && k < g.n) {
        select(k, first);
        if (!others && still() && !open_marked(1)) {
            choose();
        }
    }
}

static void along_the_bar(int32_t step) {
    const int opened = g.n > 1;

    select(0, next_row(g.at[0].menu, g.at[0].sel, step));
    (void)(opened && still() && open_marked(1));
}

static void with_key(uint32_t vk) {
    const int k = g.n - 1, in_bar = g.bar && !k;
    const level_t l = g.at[k];

    switch (vk) {
    case 0x12: case 0x79:            /* Alt and F10 leave it, as they entered it */
        g.end = 1;
        break;
    case 0x1B:
        if (k) {
            close_to(k);
        } else {
            g.end = 1;
        }
        break;
    case 0x0D:
        if (l.sel < 0) {
            g.end = 1;
        } else if (!open_marked(1)) {
            choose();
        }
        break;
    case 0x24: case 0x23:
        select(k, next_row(l.menu, -1, vk == 0x24u ? 1 : -1));
        break;
    case 0x26: case 0x28:
        if (in_bar) {
            (void)open_marked(1);
        } else {
            select(k, next_row(l.menu, l.sel, vk == 0x28u ? 1 : -1));
        }
        break;
    case 0x25:
        if (k > (g.bar ? 1 : 0)) {
            close_to(k);
        } else if (g.bar) {
            along_the_bar(-1);
        }
        break;
    case 0x27:
        if (in_bar || (!open_marked(1) && g.bar)) {
            along_the_bar(1);
        }
        break;
    default:
        break;
    }
}

/* ---- the loop ---------------------------------------------------------------------------------------- */

static void loop(void) {
    umsg_t m;

    while (still() && GetCapture() == g.wnd) {
        if (!GetMessageW(&m, 0, 0, 0)) {
            PostQuitMessage((int32_t)m.wp);   /* for the program's own loop */
            break;
        }
        if (!still()) {
            break;
        }
        if (CallMsgFilterW(&m, 2 /* MSGF_MENU */)) {
            continue;
        }
        if (m.msg >= WM_MOUSEMOVE && m.msg <= 0x20Eu) {
            with_mouse(m.msg, m.pt);
        } else if (m.msg == WM_KEYDOWN || m.msg == WM_SYSKEYDOWN) {
            (void)TranslateMessage(&m);
            with_key((uint32_t)m.wp);
        } else if (m.msg == WM_CHAR || m.msg == WM_SYSCHAR) {
            if (m.wp > 0x20u) {
                with_letter((uint32_t)m.wp);
            }
        } else if (m.msg < WM_KEYDOWN || m.msg > 0x109u) {   /* a key that goes up is nothing here */
            (void)DispatchMessageW(&m);
        }
    }
}

static int enter(uint64_t wnd, uint64_t h, uint32_t flags, int bar) {
    if (g.wnd || !IsMenu(h) || !IsWindow(wnd)) {
        return 0;
    }
    g.wnd = wnd;
    g.tid = uh_tid();
    g.flags = flags;
    g.bar = bar;
    g.n = g.end = g.chosen = 0;
    say(WM_ENTERMENULOOP, !bar, 0);
    (void)SetCapture(wnd);
    say(WM_INITMENU, h, 0);
    return still();
}

/* What was chosen is said when all of it is gone from the screen. */
static uint32_t leave(void) {
    const uint64_t wnd = g.wnd, from = g.from;
    const int chosen = g.chosen, bar = g.bar;
    const uint32_t flags = g.flags, id = g.id, style = user_menu_style(from, 0);

    close_to(bar ? 1 : 0);
    g.n = 0;
    if (GetCapture() == wnd) {
        (void)ReleaseCapture();
    }
    if (bar && IsWindow(wnd)) {
        uh_frame(wnd);
    }
    say(WM_MENUSELECT, 0xFFFF0000u, 0);
    say(WM_EXITMENULOOP, !bar, 0);
    g.wnd = 0;
    if (!chosen || !IsWindow(wnd)) {
        return !(flags & TPM_RETURNCMD);
    }
    if (flags & TPM_RETURNCMD) {
        return id;
    }
    if (from == user_menu(wnd, 1, 0, 0)) {
        (void)PostMessageW(wnd, WM_SYSCOMMAND, id, 0);
    } else if (style & 0x08000000u) {   /* MNS_NOTIFYBYPOS */
        (void)PostMessageW(wnd, WM_MENUCOMMAND, (uint32_t)g.row, (int64_t)from);
    } else {
        (void)PostMessageW(wnd, WM_COMMAND, id & 0xFFFFu, 0);
    }
    return 1;
}

ubool_t TrackPopupMenuEx(uint64_t h, uint32_t flags, int32_t x, int32_t y, uint64_t wnd, const void *params) {
    urect_t around = {x, y - 1, x + 1, y};
    upoint_t size;

    (void)params;                    /* what not to cover: the compositor places it */
    if (!IsMenu(h) || !IsWindow(wnd)) {
        uh_error(IsMenu(h) ? UERR_INVALID_WINDOW : 1401u);
        return 0;
    }
    if (!enter(wnd, h, flags, 0)) {
        if (g.wnd == wnd && g.tid == uh_tid() && !g.n) {
            (void)leave();
        } else {
            uh_error(1446u);         /* ERROR_POPUP_ALREADY_ACTIVE */
        }
        return 0;
    }
    if (flags & (TPM_CENTER | TPM_RIGHT | TPM_VCENTER | TPM_BOTTOM)) {
        size = lay_out(h, wnd);
        (void)OffsetRect(&around, (flags & TPM_RIGHT) ? -size.x - 2 : (flags & TPM_CENTER) ? -size.x / 2 - 1 : 0,
                         (flags & TPM_BOTTOM) ? -size.y - 2 : (flags & TPM_VCENTER) ? -size.y / 2 - 1 : 0);
    }
    if (open_level(h, &around, 0, 0)) {
        loop();
    }
    return (ubool_t)leave();
}

ubool_t TrackPopupMenu(uint64_t h, uint32_t flags, int32_t x, int32_t y, int32_t zero, uint64_t wnd, const void *r) {
    (void)zero, (void)r;
    return TrackPopupMenuEx(h, flags, x, y, wnd, 0);
}

/* A window's bar: pressed at a point of the screen, or by Alt alone (c is 0) or with a letter. */
void uh_menu_loop(uint64_t wnd, int mouse, int64_t lp) {
    const upoint_t p = {(int16_t)lp, (int16_t)(lp >> 16)};
    const uint64_t h = GetMenu(wnd);

    if (h && enter(wnd, h, 0, 1)) {
        g.at[0] = (level_t){h, 0, -1};
        g.n = 1;
        if (mouse) {
            with_mouse(WM_LBUTTONDOWN, p);
        } else if (lp) {
            with_letter((uint32_t)lp);
            g.end |= g.at[0].sel < 0;
        } else {
            select(0, next_row(h, -1, 1));
        }
        loop();
    }
    if (g.wnd == wnd && g.tid == uh_tid()) {
        (void)leave();
    }
}

/* ---- where a row is ------------------------------------------------------------------------------------- */

static uint64_t shown_in(uint64_t h) {
    for (int k = 0; k < g.n; k++) {
        if (g.at[k].menu == h) {
            return g.at[k].wnd;
        }
    }
    return 0;
}

ubool_t GetMenuItemRect(uint64_t wnd, uint64_t h, uint32_t i, urect_t *r) {
    const uint64_t popup = shown_in(h);
    upoint_t o;
    mrow_t m;

    if (!r || (!popup && h != GetMenu(wnd)) || !user_menu_row(h, (int32_t)i, &m)) {
        return 0;
    }
    uh_free(m.text);
    o = begins(wnd, popup);
    *r = m.r;
    (void)OffsetRect(r, o.x, o.y);
    return 1;
}

int32_t MenuItemFromPoint(uint64_t wnd, uint64_t h, upoint_t p) {
    const uint64_t popup = shown_in(h);

    return popup || h == GetMenu(wnd) ? row_under(h, begins(wnd, popup), p) : -1;
}
