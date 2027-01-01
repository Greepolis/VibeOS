/* SPDX-License-Identifier: GPL-3.0-or-later */
/* A field with a list under it (docs/abi/windows.md W9 step 4). The list is list.c's and the
 * field is edit.c's; this is what opens, closes and keeps the two saying the same. The focus
 * stays in the field while the list is open: the list has the mouse, and is sent the keys. */

#include "vibeos_user32.h"

#define CBS_SIMPLE           1u
#define CBS_DROPDOWN         2u
#define CBS_DROPDOWNLIST     3u
#define CBS_OWNERDRAW        0x0030u  /* as in a list */
#define CBS_AUTOHSCROLL      0x0040u
#define CBS_SORT             0x0100u
#define CBS_HASSTRINGS       0x0200u
#define CBS_DISABLENOSCROLL  0x0800u
#define CBS_UPPERCASE        0x2000u
#define CBS_LOWERCASE        0x4000u

#define CBN_ERRSPACE     0xFFFFu
#define CBN_SELCHANGE    1u
#define CBN_DBLCLK       2u
#define CBN_SETFOCUS     3u
#define CBN_KILLFOCUS    4u
#define CBN_EDITCHANGE   5u
#define CBN_EDITUPDATE   6u
#define CBN_DROPDOWN     7u
#define CBN_CLOSEUP      8u
#define CBN_SELENDOK     9u
#define CBN_SELENDCANCEL 10u

#define EDGE   3                     /* round the field */
#define BUTTON 17

typedef struct {
    uint64_t wnd, list, edit, font;
    int32_t high, drop_h, drop_w;    /* the field's line; how high the list may be, and how wide it is at least */
    int32_t before;                  /* what was chosen when it opened */
    int32_t least;                   /* rows it shows however low it was made */
    uint8_t open, focus, extended, own_high, settling;
} combo_t;

typedef struct { uint32_t size; urect_t item, button; uint32_t state; uint64_t combo, edit, list; } ucomboinfo_t;
_Static_assert(sizeof(ucomboinfo_t) == 64, "COMBOBOXINFO");

static combo_t *combo_of(uint64_t wnd) { return (combo_t *)(intptr_t)GetWindowLongPtrW(wnd, 0); }
static uint32_t style_of(const combo_t *c) { return (uint32_t)GetWindowLongPtrW(c->wnd, GWL_STYLE); }
static uint32_t kind_of(const combo_t *c) { return style_of(c) & 3u; }
static int64_t ask(const combo_t *c, uint32_t msg, uint64_t wp, int64_t lp) { return SendMessageW(c->list, msg, wp, lp); }
static int32_t chosen(const combo_t *c) { return (int32_t)ask(c, 0x188u, 0, 0); }

static void notify(const combo_t *c, uint32_t code) {
    (void)SendMessageW(GetParent(c->wnd), WM_COMMAND, ((uint32_t)GetDlgCtrlID(c->wnd) & 0xFFFFu) | code << 16, (int64_t)c->wnd);
}

/* ---- where things are ------------------------------------------------------------------------ */

static int32_t whole_high(const combo_t *c) { return c->high + 2 * EDGE + 2; }

static urect_t field(const combo_t *c) {
    urect_t r;

    (void)GetClientRect(c->wnd, &r);
    r = (urect_t){r.left + EDGE, r.top + EDGE, r.right - EDGE - (kind_of(c) == CBS_SIMPLE ? 0 : BUTTON), r.top + EDGE + c->high + 2};
    return r;
}

static urect_t button(const combo_t *c) {
    urect_t r;

    (void)GetClientRect(c->wnd, &r);
    return (urect_t){r.right - 1 - BUTTON, r.top + 1, r.right - 1, r.bottom - 1};
}

static void redraw(const combo_t *c) { (void)InvalidateRect(c->wnd, 0, 0); }

/* It is as high as its field; what a program makes it higher by is the list's. */
static void fit(combo_t *c) {
    urect_t r, f;
    int32_t h;

    (void)GetWindowRect(c->wnd, &r);
    h = r.bottom - r.top;
    if (kind_of(c) != CBS_SIMPLE && h != whole_high(c)) {
        if (!c->settling && h > whole_high(c)) {
            c->drop_h = h - whole_high(c);
        }
        c->settling = 1;
        (void)SetWindowPos(c->wnd, 0, 0, 0, r.right - r.left, whole_high(c), SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
        c->settling = 0;
    }
    f = field(c);
    if (c->edit) {
        (void)SetWindowPos(c->edit, 0, f.left, f.top + 1, f.right - f.left, c->high, SWP_NOZORDER | SWP_NOACTIVATE);
    }
    if (kind_of(c) == CBS_SIMPLE && c->list) {
        (void)GetClientRect(c->wnd, &r);
        (void)SetWindowPos(c->list, 0, 0, whole_high(c), r.right, r.bottom > whole_high(c) ? r.bottom - whole_high(c) : 0, SWP_NOZORDER | SWP_NOACTIVATE);
    }
    redraw(c);
}

/* ---- the field ------------------------------------------------------------------------------------ */

/* The text of a row, the caller's to free; null where there is none. */
static wch *text_of(const combo_t *c, int32_t i) {
    const int64_t n = i < 0 || ((style_of(c) & CBS_OWNERDRAW) && !(style_of(c) & CBS_HASSTRINGS)) ? -1 : ask(c, 0x18Au, (uint64_t)i, 0);
    wch *s = n < 0 ? 0 : uh_alloc((size_t)(n + 1) * sizeof(*s));

    if (s) {
        (void)ask(c, LB_GETTEXT, (uint64_t)i, (int64_t)(intptr_t)s);
    }
    return s;
}

/* The field says what the list has. */
static void agree(const combo_t *c) {
    if (c->edit) {
        wch *s = text_of(c, chosen(c));

        (void)SetWindowTextW(c->edit, s ? s : u"");
        (void)SendMessageW(c->edit, EM_SETSEL, 0, -1);
        uh_free(s);
    }
    redraw(c);
}

static void paint(const combo_t *c, uint64_t dc) {
    const uint32_t style = style_of(c), off = (style & WS_DISABLED) ? 4u : 0u;
    const int saved = SaveDC(dc), blue = c->focus && !c->open && !off;
    const urect_t f = field(c);
    urect_t r, b = button(c);
    uint64_t brush = (uint64_t)SendMessageW(GetParent(c->wnd), off ? WM_CTLCOLORSTATIC : WM_CTLCOLOREDIT, dc, (int64_t)c->wnd);

    brush = brush ? brush : GetSysColorBrush(off ? 15 : 5);
    (void)GetClientRect(c->wnd, &r);
    r.bottom = r.top + whole_high(c);
    (void)FillRect(dc, &r, brush);
    (void)FrameRect(dc, &r, GetSysColorBrush(c->focus || c->open ? 13 : 16));
    if (c->font) {
        (void)SelectObject(dc, c->font);
    }
    if (!c->edit) {
        const int32_t i = chosen(c);

        (void)SetTextColor(dc, GetSysColor(off ? 17 : blue ? 14 : 8));
        (void)SetBkColor(dc, GetSysColor(blue ? 13 : 5));
        if (style & CBS_OWNERDRAW) {
            const udrawitem_t d = {3u, (uint32_t)GetDlgCtrlID(c->wnd), (uint32_t)i, 1u, 0x1000u | off | (blue ? 0x11u : 0u), c->wnd, dc, f,
                                   i < 0 ? 0u : (uint64_t)ask(c, 0x199u, (uint64_t)i, 0)};

            (void)SendMessageW(GetParent(c->wnd), WM_DRAWITEM, d.id, (int64_t)(intptr_t)&d);
        } else {
            wch *s = text_of(c, i);
            urect_t t = {f.left + 2, f.top, f.right, f.bottom};

            if (blue) {
                (void)FillRect(dc, &f, GetSysColorBrush(13));
            }
            (void)SetBkMode(dc, 1);
            if (s) {
                (void)DrawTextW(dc, s, -1, &t, DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);
            }
            uh_free(s);
            if (blue) {
                (void)DrawFocusRect(dc, &f);
            }
        }
    }
    if (kind_of(c) != CBS_SIMPLE) {  /* a button, and an arrow on it */
        const int32_t x = (b.left + b.right) / 2, y = (b.top + b.bottom) / 2 - 1;

        (void)FillRect(dc, &b, GetSysColorBrush(c->open ? 16 : 15));
        for (int32_t k = 0; k < 4; k++) {
            (void)FillRect(dc, &(urect_t){x - 3 + k, y + k, x + 4 - k, y + k + 1}, GetSysColorBrush(off ? 16 : 18));
        }
    }
    (void)RestoreDC(dc, saved);
}

/* ---- opening and closing ------------------------------------------------------------------------------ */

static void open_up(combo_t *c) {
    const int32_t least = c->least * (int32_t)ask(c, 0x1A1u, 0, 0) + 2;
    int32_t h = 2, most = c->drop_h > least ? c->drop_h : least, w;
    const uint64_t wnd = c->wnd;
    urect_t r;

    if (kind_of(c) == CBS_SIMPLE || c->open) {
        return;
    }
    notify(c, CBN_DROPDOWN);         /* a program may fill it only now */
    if (combo_of(wnd) != c) {
        return;
    }
    for (int32_t i = 0, n = (int32_t)ask(c, 0x18Bu, 0, 0); i < n && h < most; i++) {
        h += (int32_t)ask(c, 0x1A1u, (uint64_t)i, 0);
    }
    c->open = 1;
    c->before = chosen(c);
    (void)GetWindowRect(wnd, &r);
    w = r.right - r.left > c->drop_w ? r.right - r.left : c->drop_w;
    h = h > most ? most : h < 18 ? 18 : h;
    user_popup(c->list, &r, 0);
    (void)SetWindowPos(c->list, 0, r.left, r.bottom, w, h, SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    if (c->before >= 0) {
        (void)ask(c, 0x197u, (uint64_t)c->before, 0);
    }
    (void)SetCapture(c->list);
    redraw(c);
}

/* `take`: what is chosen now is meant, or else what was before. Told last: a program may take
 * the whole dialog away on hearing what was chosen. */
static void close_up(combo_t *c, int take, int say) {
    const uint64_t wnd = c->wnd;

    if (!c->open) {
        return;
    }
    c->open = 0;
    if (GetCapture() == c->list) {
        (void)ReleaseCapture();
    }
    (void)ShowWindow(c->list, 0);
    if (!take && chosen(c) != c->before) {
        (void)ask(c, 0x186u, (uint64_t)(int64_t)c->before, 0);
        agree(c);                    /* the keys had written it in the field */
    }
    if (take) {
        agree(c);
    }
    redraw(c);
    notify(c, take ? CBN_SELENDOK : CBN_SELENDCANCEL);
    if (combo_of(wnd) == c) {
        notify(c, CBN_CLOSEUP);
    }
    if (combo_of(wnd) == c && take && say) {
        notify(c, CBN_SELCHANGE);
    }
}

void combo_list(uint64_t wnd, int how) {   /* what the mouse did in the list, or beside it */
    combo_t *c = combo_of(wnd);

    if (c) {
        close_up(c, how, how);
    }
}

/* ---- the keyboard ------------------------------------------------------------------------------------------ */

/* Whether the key is this control's; the edit control in it asks as well. */
static int key(combo_t *c, uint32_t vk, int alt) {
    const int drops = kind_of(c) != CBS_SIMPLE;

    switch (vk) {
    case 0x73:                       /* F4 */
        if (!drops) {
            return 0;
        }
        if (c->open) {
            close_up(c, 1, 0);
        } else if (!c->extended) {
            open_up(c);
        }
        return 1;
    case 0x0D:
    case 0x1B:
        if (c->open) {
            close_up(c, vk == 0x0Du, 0);
            return 1;
        }
        return 0;
    case 0x26: case 0x28:
        if (drops && (alt || (c->extended && !c->open && vk == 0x28u))) {
            if (c->open) {
                close_up(c, 1, 0);
            } else {
                open_up(c);
            }
            return 1;
        }
        __attribute__((fallthrough));
    case 0x21: case 0x22:
        if (chosen(c) < 0 && !c->open && ask(c, 0x18Bu, 0, 0) > 0) {   /* nothing yet: the first, and not the second */
            (void)ask(c, 0x186u, 0, 0);
            (void)SendMessageW(c->wnd, WM_COMMAND, 1u << 16, (int64_t)c->list);
            return 1;
        }
        (void)ask(c, WM_KEYDOWN, vk, 0);
        return 1;
    case 0x23: case 0x24:            /* Home and End are the edit control's, where there is one */
        if (!c->edit) {
            (void)ask(c, WM_KEYDOWN, vk, 0);
            return 1;
        }
        return 0;
    default:
        return 0;
    }
}

int combo_key(uint64_t wnd, uint32_t vk, int alt) {
    combo_t *c = combo_of(wnd);

    return c && key(c, vk, alt);
}

int combo_open(uint64_t wnd) {
    const combo_t *c = combo_of(wnd);

    return c && c->open;
}

/* ---- what its two parts say ------------------------------------------------------------------------------------ */

static int64_t part_says(combo_t *c, uint32_t code, uint64_t from) {
    const uint64_t wnd = c->wnd;

    if (from && from == c->edit) {
        switch (code) {
        case 0x100:                  /* EN_SETFOCUS */
            c->focus = 1;
            redraw(c);
            notify(c, CBN_SETFOCUS);
            break;
        case 0x200:
            c->focus = 0;
            close_up(c, 0, 0);
            if (combo_of(wnd) == c) {
                redraw(c);
                notify(c, CBN_KILLFOCUS);
            }
            break;
        case 0x300: notify(c, CBN_EDITCHANGE); break;
        case 0x400: notify(c, CBN_EDITUPDATE); break;
        case 0x500: notify(c, CBN_ERRSPACE); break;
        default: break;
        }
    } else if (from == c->list) {
        if (code == 1u) {
            if (!c->open) {
                notify(c, CBN_SELENDOK);
            }
            if (combo_of(wnd) == c) {
                agree(c);
                notify(c, CBN_SELCHANGE);
            }
        } else if (code == 2u) {
            notify(c, CBN_DBLCLK);
        } else if (code == 0xFFFEu) {
            notify(c, CBN_ERRSPACE);
        }
    }
    return 0;
}

/* What the list asks its owner, asked of the program: for this control, and not for the list. */
static int64_t pass_on(const combo_t *c, uint32_t msg, int64_t lp) {
    const uint32_t id = (uint32_t)GetDlgCtrlID(c->wnd);
    const uint64_t up = GetParent(c->wnd);
    int64_t got;

    if (msg == WM_DRAWITEM) {
        udrawitem_t d = *(const udrawitem_t *)(intptr_t)lp;

        d.type = 3;
        d.id = id;
        d.wnd = c->wnd;
        return SendMessageW(up, msg, id, (int64_t)(intptr_t)&d);
    }
    if (msg == WM_MEASUREITEM) {
        umeasure_t m = *(const umeasure_t *)(intptr_t)lp;

        m.type = 3;
        m.id = id;
        got = SendMessageW(up, msg, id, (int64_t)(intptr_t)&m);
        ((umeasure_t *)(intptr_t)lp)->height = m.height;
        return got;
    }
    if (msg == WM_DELETEITEM) {
        udelete_t d = *(const udelete_t *)(intptr_t)lp;

        d.type = 3;
        d.id = id;
        d.wnd = c->wnd;
        return SendMessageW(up, msg, id, (int64_t)(intptr_t)&d);
    }
    {
        ucompare_t q = *(const ucompare_t *)(intptr_t)lp;

        q.type = 3;
        q.id = id;
        q.wnd = c->wnd;
        return SendMessageW(up, msg, id, (int64_t)(intptr_t)&q);
    }
}

/* ---- its messages ----------------------------------------------------------------------------------------------- */

static int64_t message(combo_t *c, uint32_t msg, uint64_t wp, int64_t lp) {   /* CB_GETEDITSEL to CB_GETCOMBOBOXINFO */
    static const uint16_t same[][2] = {   /* those a list has as well */
        {0x143, 0x180}, {0x146, 0x18B}, {0x147, 0x188}, {0x148, 0x189}, {0x149, 0x18A}, {0x14A, 0x181}, {0x14C, 0x18F}, {0x150, 0x199},
        {0x151, 0x19A}, {0x159, 0x1A5}, {0x15A, 0x1A6}, {0x15B, 0x18E}, {0x15C, 0x197}, {0x158, 0x1A2}, {0x15D, 0x193},
        {0x15E, 0x194}, {0x161, 0x1A8}};
    int64_t got;
    int32_t was;
    urect_t r, l;

    for (size_t i = 0; i < sizeof(same) / sizeof(same[0]); i++) {
        if (same[i][0] == msg) {
            return ask(c, same[i][1], wp, lp);
        }
    }
    switch (msg) {
    case 0x140: return c->edit ? SendMessageW(c->edit, 0xB0u, wp, lp) : -1;
    case 0x141:
        if (c->edit) {
            (void)SendMessageW(c->edit, 0xC5u, wp, 0);
        }
        return 1;
    case 0x142: return c->edit ? SendMessageW(c->edit, EM_SETSEL, (uint64_t)(int64_t)(int16_t)lp, (int16_t)(lp >> 16)) : -1;
    case 0x144:
    case 0x14B:                      /* what was chosen may be what goes */
        was = chosen(c);
        got = ask(c, msg == 0x144u ? 0x182u : 0x184u, wp, lp);
        if (chosen(c) != was && (msg == 0x14Bu || chosen(c) < 0)) {
            if (c->edit && msg == 0x14Bu) {
                (void)SetWindowTextW(c->edit, u"");
            }
            redraw(c);
        }
        return got;
    case 0x14D:
    case 0x14E:                      /* CB_SELECTSTRING leaves all as it was when there is none */
        got = ask(c, msg == 0x14Du ? 0x18Cu : 0x186u, wp, lp);
        if (got >= 0 || msg == 0x14Eu) {
            agree(c);
        }
        return got;
    case 0x14F:
        if (wp) {
            open_up(c);
        } else {
            close_up(c, 1, 0);
        }
        return 1;
    case 0x152:                      /* CB_GETDROPPEDCONTROLRECT: the field and the list, as if it was open */
        (void)GetWindowRect(c->wnd, &r);
        if (c->open) {
            (void)GetWindowRect(c->list, &l);
            r.bottom = l.bottom;
        } else {
            r.bottom += kind_of(c) == CBS_SIMPLE ? 0 : c->drop_h;
        }
        *(urect_t *)(intptr_t)lp = r;
        return 1;
    case 0x153:                      /* CB_SETITEMHEIGHT: of -1, the field's */
        if ((int32_t)wp != -1) {
            return ask(c, 0x1A0u, wp, lp);
        }
        c->high = (lp & 0xFFFF) ? (int32_t)(lp & 0xFFFF) : 1;
        c->own_high = 1;
        fit(c);
        return 0;
    case 0x154: return (int32_t)wp == -1 ? c->high : ask(c, 0x1A1u, wp, 0);
    case 0x155: c->extended = wp != 0u; return 0;
    case 0x156: return c->extended;
    case 0x157: return c->open;
    case 0x15F:
        (void)GetWindowRect(c->wnd, &r);
        return r.right - r.left > c->drop_w ? r.right - r.left : c->drop_w;
    case 0x160: c->drop_w = (int32_t)wp; return message(c, 0x15Fu, 0, 0);
    case 0x164: {
        ucomboinfo_t *o = (ucomboinfo_t *)(intptr_t)lp;

        if (!o || o->size != sizeof(*o)) {
            return 0;
        }
        *o = (ucomboinfo_t){sizeof(*o), field(c), button(c), c->open ? 8u : 0u, c->wnd, c->edit, c->list};
        return 1;
    }
    default: return -1;              /* CB_DIR too: no lists of files */
    }
}

ubool_t GetComboBoxInfo(uint64_t wnd, ucomboinfo_t *o) { return (ubool_t)SendMessageW(wnd, 0x164u, 0, (int64_t)(intptr_t)o); }

static void measure(combo_t *c) {
    if (!c->own_high) {
        const uint64_t dc = GetDC(c->wnd), was = c->font ? SelectObject(dc, c->font) : 0u;
        upoint_t size = {0, 0};

        (void)GetTextExtentPoint32W(dc, u"X", 1, &size);
        if (was) {
            (void)SelectObject(dc, was);
        }
        (void)ReleaseDC(c->wnd, dc);
        c->high = size.y > 0 ? size.y : 1;
    }
}

static int64_t begin(combo_t *c, const ucreate_t *n) {
    const uint32_t s = n->style, kind = s & 3u;
    const uint32_t list = 1u | (s & CBS_OWNERDRAW) | ((s & CBS_SORT) ? 2u : 0u) | ((s & CBS_HASSTRINGS) ? LBS_HASSTRINGS : 0u) |
                          0x100u | ((s & CBS_DISABLENOSCROLL) ? 0x1000u : 0u) | WS_BORDER | (s & WS_VSCROLL) |
                          (kind == CBS_SIMPLE ? WS_CHILD | WS_VISIBLE : WS_POPUP);
    const uint32_t edit = WS_CHILD | WS_VISIBLE | 0x100u | ((s & CBS_AUTOHSCROLL) ? 0x80u : 0u) | ((s & CBS_UPPERCASE) ? 8u : 0u) |
                          ((s & CBS_LOWERCASE) ? 0x10u : 0u) | (s & WS_DISABLED);

    measure(c);
    c->least = 1;
    c->list = CreateWindowExW(kind == CBS_SIMPLE ? 0u : WS_EX_TOOLWINDOW | WS_EX_TOPMOST, u"ComboLBox", 0, list, 0, 0, 0, 0, c->wnd,
                              kind == CBS_SIMPLE ? 1000u : 0u, n->instance, (void *)(uintptr_t)c->wnd);
    if (kind != CBS_DROPDOWNLIST) {
        c->edit = CreateWindowExW(0, u"Edit", 0, edit, 0, 0, 0, 0, c->wnd, 1001, n->instance, (void *)(uintptr_t)c->wnd);
    }
    if (!c->list || (kind != CBS_DROPDOWNLIST && !c->edit)) {
        return -1;
    }
    if (s & CBS_OWNERDRAW) {         /* the field is measured by itself, as row -1 */
        umeasure_t m = {3u, (uint32_t)GetDlgCtrlID(c->wnd), 0xFFFFFFFFu, 0, (uint32_t)c->high, 0};

        (void)SendMessageW(GetParent(c->wnd), WM_MEASUREITEM, m.id, (int64_t)(intptr_t)&m);
        c->high = m.height > 0u && m.height < 0x10000u ? (int32_t)m.height : c->high;
        c->own_high = 1;
    }
    fit(c);
    if (c->edit && n->name) {
        (void)SetWindowTextW(c->edit, (const wch *)n->name);
    }
    return 0;
}

static int64_t combo_proc(uint64_t wnd, uint32_t msg, uint64_t wp, int64_t lp) {
    combo_t *c = combo_of(wnd);
    upaint_t ps;

    if (msg == WM_NCCREATE) {
        const uint32_t kind = ((const ucreate_t *)(intptr_t)lp)->style & 3u;

        c = uh_alloc(sizeof(*c));
        if (c) {
            *c = (combo_t){.wnd = wnd, .high = 1, .before = -1};
            (void)SetWindowLongPtrW(wnd, 0, (int64_t)(intptr_t)c);
            (void)user_restyle(wnd, WS_VSCROLL | WS_HSCROLL | WS_BORDER, 0);   /* they are meant for the list */
            if (!kind) {             /* no style is a simple one */
                (void)user_restyle(wnd, 3u, CBS_SIMPLE);
            }
        }
        return c != 0;
    }
    if (!c) {
        return DefWindowProcW(wnd, msg, wp, lp);
    }
    if (msg >= 0x140u && msg <= 0x164u) {
        return message(c, msg, wp, lp);
    }
    switch (msg) {
    case WM_CREATE:
        return begin(c, (const ucreate_t *)(intptr_t)lp);
    case WM_DESTROY:                 /* the list is the whole window's, and would stay */
        c->open = 0;
        (void)DestroyWindow(c->list);
        return 0;
    case WM_NCDESTROY:
        (void)SetWindowLongPtrW(wnd, 0, 0);
        uh_free(c);
        return 0;
    case WM_GETDLGCODE: {
        const umsg_t *m = (const umsg_t *)(intptr_t)lp;
        const int ours = c->open && m && m->msg == WM_KEYDOWN && (m->wp == 0x0Du || m->wp == 0x1Bu);

        return DLGC_WANTARROWS | DLGC_WANTCHARS | (ours ? DLGC_WANTMESSAGE : 0u);
    }
    case WM_SIZE:
        if (!c->settling) {
            fit(c);
        }
        return 0;
    case WM_SETFONT:
        c->font = wp;
        measure(c);
        (void)ask(c, msg, wp, lp);
        if (c->edit) {
            (void)SendMessageW(c->edit, msg, wp, lp);
        }
        fit(c);
        return 0;
    case WM_GETFONT:
        return (int64_t)c->font;
    case WM_ENABLE:
        if (c->edit) {
            (void)EnableWindow(c->edit, wp != 0u);
        }
        redraw(c);
        return 0;
    case WM_SETTEXT:
        return c->edit ? SendMessageW(c->edit, msg, wp, lp) : -1;
    case WM_GETTEXT:
    case WM_GETTEXTLENGTH: {
        wch *s;
        int64_t n = 0;

        if (c->edit) {
            return SendMessageW(c->edit, msg, wp, lp);
        }
        s = text_of(c, chosen(c));
        for (; s && s[n] && (msg == WM_GETTEXTLENGTH || n + 1 < (int64_t)wp); n++) {
            if (msg == WM_GETTEXT) {
                ((wch *)(intptr_t)lp)[n] = s[n];
            }
        }
        if (msg == WM_GETTEXT && wp) {
            ((wch *)(intptr_t)lp)[n] = 0;
        }
        uh_free(s);
        return n;
    }
    case 0x300: case 0x301: case 0x302: case 0x303: case 0x304:
        return c->edit ? SendMessageW(c->edit, msg, wp, lp) : 0;
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT:
        if (wp) {
            paint(c, wp);
        } else {
            (void)BeginPaint(wnd, &ps);
            paint(c, ps.dc);
            (void)EndPaint(wnd, &ps);
        }
        return 0;
    case WM_SETFOCUS:
        if (c->edit) {               /* and what it says is chosen, to be written over */
            (void)SetFocus(c->edit);
            (void)SendMessageW(c->edit, EM_SETSEL, 0, -1);
            return 0;
        }
        c->focus = 1;
        redraw(c);
        notify(c, CBN_SETFOCUS);
        return 0;
    case WM_KILLFOCUS:
        if (!c->edit) {
            c->focus = 0;
            close_up(c, 0, 0);
            if (combo_of(wnd) == c) {
                redraw(c);
                notify(c, CBN_KILLFOCUS);
            }
        }
        return 0;
    case WM_KEYDOWN:
    case WM_SYSKEYDOWN:
        return key(c, (uint32_t)wp, msg == WM_SYSKEYDOWN) ? 0 : DefWindowProcW(wnd, msg, wp, lp);
    case WM_CHAR:
        return c->edit ? SendMessageW(c->edit, msg, wp, lp) : ask(c, msg, wp, lp);
    case WM_MOUSEWHEEL: {
        const int32_t turn = (int16_t)(wp >> 16);

        if (c->open) {
            return ask(c, msg, wp, lp);
        }
        (void)key(c, turn > 0 ? 0x26u : 0x28u, 0);
        return 0;
    }
    case WM_LBUTTONDOWN:
    case WM_LBUTTONDBLCLK:
        if (!c->focus) {
            (void)SetFocus(wnd);
        }
        if (combo_of(wnd) == c) {
            open_up(c);              /* while it is open the mouse is the list's, which closes it */
        }
        return 0;
    case WM_COMMAND:
        return part_says(c, (uint32_t)(wp >> 16) & 0xFFFFu, (uint64_t)lp);
    case WM_DRAWITEM:
    case WM_MEASUREITEM:
    case WM_DELETEITEM:
    case WM_COMPAREITEM:
        return pass_on(c, msg, lp);
    case WM_CTLCOLOREDIT:
    case WM_CTLCOLORLISTBOX:
    case WM_CTLCOLORSTATIC:
        return SendMessageW(GetParent(wnd), msg, wp, lp);
    default:
        return DefWindowProcW(wnd, msg, wp, lp);
    }
}

int combo_start(void) {
    const uclassex_t c = {.size = sizeof(c), .style = 0x4000u | CS_DBLCLKS, .proc = combo_proc, .wnd_extra = 8,
                          .cursor = 0x10000u + 32512u, .cls_name = u"ComboBox"};

    return RegisterClassExW(&c) != 0u;
}
