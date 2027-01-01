/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Menus as a program makes them (docs/abi/windows.md W9 step 4): the handles, the rows, what
 * resources say of them, and the tables of keys. How they look and are used is menuloop.c's.
 *
 * Any thread may change any menu, and one is shown by a loop that calls the program in between,
 * so nothing outside this file holds a pointer to a row: it asks for a copy. */

#include "vibeos_user32.h"

#define SLOTS 512u
#define ROWS  4096u                  /* more than anybody can see */
#define DEEP  16                     /* a menu may be put under itself */

#define MIIM_STATE      0x001u
#define MIIM_ID         0x002u
#define MIIM_SUBMENU    0x004u
#define MIIM_CHECKMARKS 0x008u
#define MIIM_TYPE       0x010u
#define MIIM_DATA       0x020u
#define MIIM_STRING     0x040u
#define MIIM_BITMAP     0x080u
#define MIIM_FTYPE      0x100u

#define MF_POPUP      0x010u
#define MF_BYPOSITION 0x400u
#define TYPES         (MFT_BITMAP | MFT_BARBREAK | MFT_BREAK | MFT_OWNERDRAW | MFT_SEPARATOR | 0x2000u | MFT_RIGHT)
#define STATES        (MFS_GRAYED | MFS_CHECKED | MFS_HILITE | MFS_DEFAULT)

typedef struct {
    uint32_t size, mask, type, state, id;
    uint64_t sub, checked, unchecked, data;
    void *text;
    uint32_t len;
    uint64_t bitmap;
} uiteminfo_t;
_Static_assert(sizeof(uiteminfo_t) == 80 && offsetof(uiteminfo_t, text) == 56, "MENUITEMINFO");

typedef struct { uint32_t size, mask, style, high; uint64_t brush; uint32_t help; uint64_t data; } umenuinfo_t;
_Static_assert(sizeof(umenuinfo_t) == 40, "MENUINFO");

typedef struct {
    uint64_t self;
    mrow_t *row;
    uint32_t n, room;
    umenuinfo_t info;
} menu_t;

static menu_t *g_menu[SLOTS];
static uint16_t g_times[SLOTS];      /* a handle is good for one menu, not for the next in its place */

static menu_t *look(uint64_t h) {
    const uint32_t i = ((uint32_t)h & 0xFFFFu) - 1u;

    return i < SLOTS && g_menu[i] && g_menu[i]->self == h ? g_menu[i] : 0;
}

static ubool_t no_menu(uint32_t err) {
    uh_error(err);
    return 0;
}
#define BAD_MENU 1401u
#define BAD_ITEM 1456u

uint64_t CreatePopupMenu(void) {
    menu_t *m = uh_alloc(sizeof(*m));
    uint64_t h = 0;

    uh_lock();
    for (uint32_t i = 0; m && !h && i < SLOTS; i++) {
        if (!g_menu[i]) {
            g_times[i] = (uint16_t)(g_times[i] % 0x7FFFu + 1u);
            h = (uint64_t)g_times[i] << 16 | (i + 1u);
            *m = (menu_t){.self = h, .info.size = sizeof(m->info)};
            g_menu[i] = m;
        }
    }
    uh_unlock();
    if (!h) {
        uh_free(m);
        uh_error(UERR_NOT_ENOUGH_MEMORY);
    }
    return h;
}

uint64_t CreateMenu(void) { return CreatePopupMenu(); }   /* where it is used makes it a bar */

ubool_t IsMenu(uint64_t h) {
    ubool_t is;

    uh_lock();
    is = look(h) != 0;
    uh_unlock();
    return is;
}

ubool_t DestroyMenu(uint64_t h) {
    menu_t *m;

    uh_lock();
    m = look(h);
    if (m) {
        g_menu[((uint32_t)h & 0xFFFFu) - 1u] = 0;   /* first: it may be under itself */
    }
    uh_unlock();
    for (uint32_t i = 0; m && i < m->n; i++) {   /* nobody else finds it now */
        if (m->row[i].sub) {
            (void)DestroyMenu(m->row[i].sub);
        }
        uh_free(m->row[i].text);
    }
    if (!m) {
        return no_menu(BAD_MENU);
    }
    uh_free(m->row);
    uh_free(m);
    return 1;
}

/* ---- rows ---------------------------------------------------------------------------------- */

static uint32_t length(const wch *s) {
    uint32_t n = 0;

    while (s && s[n]) {
        n++;
    }
    return n;
}

static wch *text_from(const void *s, int wide) {
    uint32_t n = 0;
    wch *to;

    while (wide ? ((const wch *)s)[n] != 0u : ((const char *)s)[n] != 0) {
        n++;
    }
    to = uh_alloc((n + 1u) * sizeof(*to));
    for (uint32_t i = 0; to && i < n; i++) {
        to[i] = wide ? ((const wch *)s)[i] : user_wide(((const char *)s)[i]);
    }
    if (to) {
        to[n] = 0;
    }
    return to;
}

/* The row with that number, here or under here; or the one in that place, here. */
static mrow_t *find_row(menu_t **m, uint32_t what, int by_place, int deep) {
    menu_t *const here = *m;
    mrow_t *got = 0;

    if (!here || deep > DEEP) {
        return 0;
    }
    if (by_place) {
        return what < here->n ? &here->row[what] : 0;
    }
    for (uint32_t i = 0; i < here->n; i++) {
        if (here->row[i].sub) {
            *m = look(here->row[i].sub);
            got = find_row(m, what, 0, deep + 1);
            if (got) {
                return got;
            }
            *m = here;
        }
        if (here->row[i].id == what) {
            return &here->row[i];
        }
    }
    return 0;
}

static mrow_t *row_at(uint64_t h, uint32_t what, uint32_t flags, menu_t **in) {
    menu_t *m = look(h);
    mrow_t *r = find_row(&m, what, (flags & MF_BYPOSITION) != 0u, 0);

    if (!r) {
        uh_error(look(h) ? BAD_ITEM : BAD_MENU);
    }
    if (in) {
        *in = m;
    }
    return r;
}

static int put_info(mrow_t *r, const uiteminfo_t *i, int wide) {
    const int text = i->text && ((i->mask & MIIM_STRING) ||
                                 ((i->mask & MIIM_TYPE) && !(i->type & (MFT_BITMAP | MFT_SEPARATOR | MFT_OWNERDRAW))));
    wch *s = text ? text_from(i->text, wide) : 0;

    if (text && !s) {
        return no_menu(UERR_NOT_ENOUGH_MEMORY);
    }
    if (i->mask & (MIIM_TYPE | MIIM_FTYPE)) {
        r->type = i->type;
        if ((i->mask & MIIM_TYPE) && (i->type & MFT_BITMAP)) {
            r->bitmap = (uint64_t)(uintptr_t)i->text;
        }
    }
    if (text || (i->mask & MIIM_STRING)) {
        uh_free(r->text);
        r->text = s;
    }
    r->state = (i->mask & MIIM_STATE) ? i->state & STATES : r->state;
    r->id = (i->mask & MIIM_ID) ? i->id : r->id;
    r->sub = (i->mask & MIIM_SUBMENU) ? i->sub : r->sub;
    r->data = (i->mask & MIIM_DATA) ? i->data : r->data;
    if (i->mask & MIIM_CHECKMARKS) {
        r->checked = i->checked;
        r->unchecked = i->unchecked;
    }
    if ((i->mask & MIIM_BITMAP) && i->size >= sizeof(*i)) {
        r->bitmap = i->bitmap;
    }
    return 1;
}

static ubool_t insert(uint64_t h, uint32_t before, uint32_t flags, const uiteminfo_t *i, int wide) {
    menu_t *m, *in;
    mrow_t r = {0}, *at;
    uint32_t place;

    if (!put_info(&r, i, wide)) {
        return 0;
    }
    uh_lock();
    in = m = look(h);
    at = find_row(&in, before, (flags & MF_BYPOSITION) != 0u, 0);
    if (!at) {                       /* before one that is not there: at the end */
        in = m;
    }
    if (in && in->n == in->room) {
        mrow_t *more = in->room < ROWS ? uh_alloc((in->room * 2u + 8u) * sizeof(*more)) : 0;

        place = at ? (uint32_t)(at - in->row) : 0u;
        for (uint32_t k = 0; more && k < in->n; k++) {
            more[k] = in->row[k];
        }
        if (more) {
            uh_free(in->row);
            in->row = more;
            in->room = in->room * 2u + 8u;
            at = at ? &more[place] : 0;
        } else {
            in = 0;
        }
    }
    if (!in) {
        uh_unlock();
        uh_free(r.text);
        return no_menu(m ? UERR_NOT_ENOUGH_MEMORY : BAD_MENU);
    }
    place = at ? (uint32_t)(at - in->row) : in->n;
    for (uint32_t k = in->n++; k > place; k--) {
        in->row[k] = in->row[k - 1u];
    }
    in->row[place] = r;
    uh_unlock();
    return 1;
}

static int good(const uiteminfo_t *i) {
    return i && (i->size == sizeof(*i) || i->size == sizeof(*i) - 8u) ? 1 : no_menu(UERR_INVALID_PARAMETER);
}

ubool_t InsertMenuItemA(uint64_t h, uint32_t at, ubool_t by_place, const uiteminfo_t *i) {
    return good(i) && insert(h, at, by_place ? MF_BYPOSITION : 0u, i, 0);
}
ubool_t InsertMenuItemW(uint64_t h, uint32_t at, ubool_t by_place, const uiteminfo_t *i) {
    return good(i) && insert(h, at, by_place ? MF_BYPOSITION : 0u, i, 1);
}

static ubool_t set_info(uint64_t h, uint32_t what, ubool_t by_place, const uiteminfo_t *i, int wide) {
    mrow_t *r;
    ubool_t ok = 0;

    if (good(i)) {
        uh_lock();
        r = row_at(h, what, by_place ? MF_BYPOSITION : 0u, 0);
        ok = r && put_info(r, i, wide);
        uh_unlock();
    }
    return ok;
}
ubool_t SetMenuItemInfoA(uint64_t h, uint32_t what, ubool_t by_place, const uiteminfo_t *i) { return set_info(h, what, by_place, i, 0); }
ubool_t SetMenuItemInfoW(uint64_t h, uint32_t what, ubool_t by_place, const uiteminfo_t *i) { return set_info(h, what, by_place, i, 1); }

/* A text into a buffer of `cap` characters with its zero; how many it was, or is when there is none. */
static uint32_t text_to(void *to, uint32_t cap, const wch *s, int wide) {
    const uint32_t all = length(s);
    uint32_t n = 0;

    if (!to) {
        return all;
    }
    for (; n < all && n + 1u < cap; n++) {
        if (wide) {
            ((wch *)to)[n] = s[n];
        } else {
            ((char *)to)[n] = user_ansi(s[n]);
        }
    }
    if (cap) {
        if (wide) {
            ((wch *)to)[n] = 0;
        } else {
            ((char *)to)[n] = 0;
        }
    }
    return n;
}

static ubool_t get_info(uint64_t h, uint32_t what, ubool_t by_place, uiteminfo_t *i, int wide) {
    const mrow_t *r;

    if (!good(i)) {
        return 0;
    }
    uh_lock();
    r = row_at(h, what, by_place ? MF_BYPOSITION : 0u, 0);
    if (r) {
        i->type = (i->mask & (MIIM_TYPE | MIIM_FTYPE)) ? r->type : i->type;
        i->state = (i->mask & MIIM_STATE) ? r->state : i->state;
        i->id = (i->mask & MIIM_ID) ? r->id : i->id;
        i->sub = (i->mask & MIIM_SUBMENU) ? r->sub : i->sub;
        i->data = (i->mask & MIIM_DATA) ? r->data : i->data;
        if (i->mask & MIIM_CHECKMARKS) {
            i->checked = r->checked;
            i->unchecked = r->unchecked;
        }
        if ((i->mask & MIIM_BITMAP) && i->size >= sizeof(*i)) {
            i->bitmap = r->bitmap;
        }
        if ((i->mask & MIIM_TYPE) && (r->type & MFT_BITMAP)) {
            i->text = (void *)(uintptr_t)r->bitmap;
        } else if (i->mask & (MIIM_TYPE | MIIM_STRING)) {
            i->len = text_to(i->text, i->len, r->text, wide);
        }
    }
    uh_unlock();
    return r != 0;
}
ubool_t GetMenuItemInfoA(uint64_t h, uint32_t what, ubool_t by_place, uiteminfo_t *i) { return get_info(h, what, by_place, i, 0); }
ubool_t GetMenuItemInfoW(uint64_t h, uint32_t what, ubool_t by_place, uiteminfo_t *i) { return get_info(h, what, by_place, i, 1); }

/* The older calls say all of it in one word of flags. */
static uiteminfo_t old_way(uint32_t flags, uint64_t id, const void *what) {
    uiteminfo_t i = {.size = sizeof(i), .mask = MIIM_TYPE | MIIM_STATE | MIIM_ID | MIIM_SUBMENU | MIIM_DATA};

    i.type = flags & TYPES;
    i.state = flags & STATES;
    i.id = (uint32_t)id;
    i.sub = (flags & MF_POPUP) ? id : 0u;
    if (flags & MFT_OWNERDRAW) {
        i.data = (uint64_t)(uintptr_t)what;
    } else if (what) {
        i.text = (void *)(uintptr_t)what;
    } else {
        i.type |= MFT_SEPARATOR;
    }
    return i;
}

ubool_t InsertMenuA(uint64_t h, uint32_t at, uint32_t flags, uint64_t id, const char *what) {
    const uiteminfo_t i = old_way(flags, id, what);

    return insert(h, at, flags, &i, 0);
}
ubool_t InsertMenuW(uint64_t h, uint32_t at, uint32_t flags, uint64_t id, const wch *what) {
    const uiteminfo_t i = old_way(flags, id, what);

    return insert(h, at, flags, &i, 1);
}
ubool_t AppendMenuA(uint64_t h, uint32_t flags, uint64_t id, const char *what) {
    return InsertMenuA(h, 0xFFFFFFFFu, flags | MF_BYPOSITION, id, what);
}
ubool_t AppendMenuW(uint64_t h, uint32_t flags, uint64_t id, const wch *what) {
    return InsertMenuW(h, 0xFFFFFFFFu, flags | MF_BYPOSITION, id, what);
}

static ubool_t modify(uint64_t h, uint32_t at, uint32_t flags, uint64_t id, const void *what, int wide) {
    const uiteminfo_t i = old_way(flags, id, what);
    uint64_t was = 0;
    mrow_t *r;
    ubool_t ok;

    uh_lock();
    r = row_at(h, at, flags, 0);
    if (r && r->sub != i.sub) {
        was = r->sub;
    }
    ok = r && put_info(r, &i, wide);
    uh_unlock();
    if (ok && was) {                 /* the one it had goes with the old row */
        (void)DestroyMenu(was);
    }
    return ok;
}
ubool_t ModifyMenuA(uint64_t h, uint32_t at, uint32_t flags, uint64_t id, const char *what) { return modify(h, at, flags, id, what, 0); }
ubool_t ModifyMenuW(uint64_t h, uint32_t at, uint32_t flags, uint64_t id, const wch *what) { return modify(h, at, flags, id, what, 1); }

static ubool_t take_out(uint64_t h, uint32_t at, uint32_t flags, int destroy) {
    uint64_t sub = 0;
    menu_t *in;
    mrow_t *r;

    uh_lock();
    r = row_at(h, at, flags, &in);
    if (r) {
        sub = r->sub;
        uh_free(r->text);
        in->n--;
        for (uint32_t i = (uint32_t)(r - in->row); i < in->n; i++) {
            in->row[i] = in->row[i + 1u];
        }
    }
    uh_unlock();
    if (sub && destroy) {
        (void)DestroyMenu(sub);
    }
    return r != 0;
}
ubool_t RemoveMenu(uint64_t h, uint32_t at, uint32_t flags) { return take_out(h, at, flags, 0); }
ubool_t DeleteMenu(uint64_t h, uint32_t at, uint32_t flags) { return take_out(h, at, flags, 1); }

/* ---- asking of them, and marking them ------------------------------------------------------ */

int32_t GetMenuItemCount(uint64_t h) {
    const menu_t *m;
    int32_t n;

    uh_lock();
    m = look(h);
    n = m ? (int32_t)m->n : -1;
    uh_unlock();
    if (!m) {
        uh_error(BAD_MENU);
    }
    return n;
}

int user_menu_row(uint64_t h, int32_t i, mrow_t *to) {
    const menu_t *m;
    int got = 0;

    uh_lock();
    m = look(h);
    if (m && i >= 0 && (uint32_t)i < m->n) {
        *to = m->row[i];
        to->text = to->text ? text_from(to->text, 1) : 0;
        got = 1;
    }
    uh_unlock();
    return got;
}

void user_menu_place(uint64_t h, int32_t i, const urect_t *r) {
    menu_t *m;

    uh_lock();
    m = look(h);
    if (m && i >= 0 && (uint32_t)i < m->n) {
        m->row[i].r = *r;
    }
    uh_unlock();
}

uint32_t user_menu_style(uint64_t h, uint64_t *brush) {
    const menu_t *m;
    uint32_t style;

    uh_lock();
    m = look(h);
    style = m ? m->info.style : 0u;
    if (brush) {
        *brush = m ? m->info.brush : 0u;
    }
    uh_unlock();
    return style;
}

uint64_t GetSubMenu(uint64_t h, int32_t i) {
    mrow_t *r;
    uint64_t sub;

    uh_lock();
    r = i < 0 ? 0 : row_at(h, (uint32_t)i, MF_BYPOSITION, 0);
    sub = r ? r->sub : 0u;
    uh_unlock();
    return sub;
}

uint32_t GetMenuItemID(uint64_t h, int32_t i) {
    const mrow_t *r;
    uint32_t id;

    uh_lock();
    r = i < 0 ? 0 : row_at(h, (uint32_t)i, MF_BYPOSITION, 0);
    id = r && !r->sub ? r->id : 0xFFFFFFFFu;
    uh_unlock();
    return id;
}

uint32_t GetMenuState(uint64_t h, uint32_t what, uint32_t flags) {
    uint32_t got = 0xFFFFFFFFu;
    const mrow_t *r;
    const menu_t *s;

    uh_lock();
    r = row_at(h, what, flags, 0);
    if (r) {
        got = r->type | r->state;
        if (r->sub) {
            s = look(r->sub);
            got = (got & 0xFFu) | MF_POPUP | (s ? s->n & 0xFFu : 0u) << 8;
        }
    }
    uh_unlock();
    return got;
}

static int32_t get_string(uint64_t h, uint32_t what, void *to, int32_t cap, uint32_t flags, int wide) {
    const mrow_t *r;
    uint32_t n;

    uh_lock();
    r = row_at(h, what, flags, 0);
    n = r ? text_to(cap > 0 ? to : 0, cap > 0 ? (uint32_t)cap : 0u, r->text, wide) : 0u;
    uh_unlock();
    return (int32_t)n;
}
int32_t GetMenuStringA(uint64_t h, uint32_t what, char *to, int32_t cap, uint32_t flags) { return get_string(h, what, to, cap, flags, 0); }
int32_t GetMenuStringW(uint64_t h, uint32_t what, wch *to, int32_t cap, uint32_t flags) { return get_string(h, what, to, cap, flags, 1); }

/* What of its state was there before, of those bits; -1 when there is no such row. */
static uint32_t restate(uint64_t h, uint32_t what, uint32_t flags, uint32_t bits) {
    uint32_t was = 0xFFFFFFFFu;
    mrow_t *r;

    uh_lock();
    r = row_at(h, what, flags, 0);
    if (r) {
        was = r->state & bits;
        r->state = (r->state & ~bits) | (flags & bits);
    }
    uh_unlock();
    return was;
}
uint32_t CheckMenuItem(uint64_t h, uint32_t what, uint32_t flags) { return restate(h, what, flags, MFS_CHECKED); }
ubool_t EnableMenuItem(uint64_t h, uint32_t what, uint32_t flags) { return (ubool_t)restate(h, what, flags, MFS_GRAYED); }

ubool_t HiliteMenuItem(uint64_t wnd, uint64_t h, uint32_t what, uint32_t flags) {
    const ubool_t ok = restate(h, what, flags, MFS_HILITE) != 0xFFFFFFFFu;

    uh_frame(wnd);
    return ok;
}

ubool_t CheckMenuRadioItem(uint64_t h, uint32_t first, uint32_t last, uint32_t one, uint32_t flags) {
    ubool_t found = 0;
    menu_t *m;

    uh_lock();
    for (uint64_t k = first; k <= last && k - first < ROWS; k++) {
        mrow_t *r = row_at(h, (uint32_t)k, flags, &m);

        if (r) {
            found |= k == one;
            r->type |= k == one ? MFT_RADIOCHECK : 0u;
            r->state = (r->state & ~MFS_CHECKED) | (k == one ? MFS_CHECKED : 0u);
        }
    }
    uh_unlock();
    return found;
}

ubool_t SetMenuDefaultItem(uint64_t h, uint32_t what, uint32_t by_place) {
    ubool_t ok = what == 0xFFFFFFFFu;
    menu_t *m;

    uh_lock();
    m = look(h);
    for (uint32_t i = 0; m && i < m->n; i++) {
        const int is = (by_place ? i : m->row[i].id) == what && !ok;

        m->row[i].state = (m->row[i].state & ~MFS_DEFAULT) | (is ? MFS_DEFAULT : 0u);
        ok |= is;
    }
    uh_unlock();
    return m ? ok : no_menu(BAD_MENU);
}

uint32_t GetMenuDefaultItem(uint64_t h, uint32_t by_place, uint32_t flags) {
    uint32_t got = 0xFFFFFFFFu;
    const menu_t *m;

    (void)flags;
    uh_lock();
    m = look(h);
    for (uint32_t i = 0; m && i < m->n && got == 0xFFFFFFFFu; i++) {
        if (m->row[i].state & MFS_DEFAULT) {
            got = by_place ? i : m->row[i].id;
        }
    }
    uh_unlock();
    return got;
}

ubool_t SetMenuItemBitmaps(uint64_t h, uint32_t what, uint32_t flags, uint64_t unchecked, uint64_t checked) {
    mrow_t *r;

    uh_lock();
    r = row_at(h, what, flags, 0);
    if (r) {
        r->unchecked = unchecked;
        r->checked = checked;
    }
    uh_unlock();
    return r != 0;
}

int32_t GetMenuCheckMarkDimensions(void) { return 15 << 16 | 15; }

#define MIM_MAXHEIGHT  0x01u
#define MIM_BACKGROUND 0x02u
#define MIM_HELPID     0x04u
#define MIM_MENUDATA   0x08u
#define MIM_STYLE      0x10u
#define MIM_ALL_UNDER  0x80000000u

static void put_menu(uint64_t h, const umenuinfo_t *i, int deep) {
    menu_t *m = look(h);

    if (!m || deep > DEEP) {
        return;
    }
    m->info.high = (i->mask & MIM_MAXHEIGHT) ? i->high : m->info.high;
    m->info.brush = (i->mask & MIM_BACKGROUND) ? i->brush : m->info.brush;
    m->info.help = (i->mask & MIM_HELPID) ? i->help : m->info.help;
    m->info.data = (i->mask & MIM_MENUDATA) ? i->data : m->info.data;
    m->info.style = (i->mask & MIM_STYLE) ? i->style : m->info.style;
    for (uint32_t k = 0; (i->mask & MIM_ALL_UNDER) && k < m->n; k++) {
        put_menu(m->row[k].sub, i, deep + 1);
    }
}

ubool_t SetMenuInfo(uint64_t h, const umenuinfo_t *i) {
    ubool_t ok;

    if (!i || i->size != sizeof(*i)) {
        return no_menu(UERR_INVALID_PARAMETER);
    }
    uh_lock();
    ok = look(h) != 0;
    put_menu(h, i, 0);
    uh_unlock();
    return ok ? 1 : no_menu(BAD_MENU);
}

ubool_t GetMenuInfo(uint64_t h, umenuinfo_t *i) {
    const menu_t *m;

    if (!i || i->size != sizeof(*i)) {
        return no_menu(UERR_INVALID_PARAMETER);
    }
    uh_lock();
    m = look(h);
    if (m) {
        const uint32_t mask = i->mask;

        *i = m->info;
        i->size = sizeof(*i);
        i->mask = mask;
    }
    uh_unlock();
    return m ? 1 : no_menu(BAD_MENU);
}

/* ---- out of a resource ------------------------------------------------------------------------ */

typedef struct { const uint16_t *at; uint32_t left; } res_t;   /* in words: a template has no end but its own word for it */

static uint32_t res16(res_t *r) { return r->left ? (r->left--, *r->at++) : 0u; }
static uint32_t res32(res_t *r) { const uint32_t lo = res16(r); return lo | res16(r) << 16; }

static const wch *res_text(res_t *r) {
    const wch *s = r->at;

    while (r->left && res16(r)) {
    }
    return *s ? s : 0;
}

static uint64_t read_menu(res_t *r, const uint16_t *base, int ex, int deep) {
    const uint64_t h = deep > DEEP ? 0u : CreatePopupMenu();
    uint32_t flags;
    int ok = h != 0u;

    do {
        uiteminfo_t i = {.size = sizeof(i), .mask = MIIM_FTYPE | MIIM_STRING | MIIM_STATE | MIIM_ID | MIIM_SUBMENU};
        int under;

        if (!ok || !r->left) {
            (void)DestroyMenu(h);
            return 0;
        }
        if (ex) {
            (void)((r->at - base) & 1 ? res16(r) : 0u);
            i.type = res32(r);
            i.state = res32(r);
            i.id = res32(r);
            flags = res16(r);
            under = flags & 1u;
        } else {
            flags = res16(r);
            under = (flags & MF_POPUP) != 0u;
            i.id = under ? 0u : res16(r);
            i.type = flags & (TYPES & ~MFT_BITMAP);
            i.state = flags & (STATES & ~MFS_HILITE);   /* that bit says that it is the last one */
        }
        i.text = (void *)(uintptr_t)res_text(r);
        if (!ex && !i.text && !i.id && !under) {
            i.type |= MFT_SEPARATOR;
        }
        if (under) {
            if (ex) {
                (void)((r->at - base) & 1 ? res16(r) : 0u);
                (void)res32(r);      /* the number of its help */
            }
            i.sub = read_menu(r, base, ex, deep + 1);
            ok = i.sub != 0u;
        }
        if (ok && !insert(h, 0xFFFFFFFFu, MF_BYPOSITION, &i, 1)) {
            (void)DestroyMenu(i.sub);
            ok = 0;
        }
    } while (!(flags & 0x80u));
    if (!ok) {
        (void)DestroyMenu(h);
    }
    return ok ? h : 0u;
}

uint64_t LoadMenuIndirectW(const void *t) {
    res_t r = {t, 0x8000u};          /* no template is longer; a broken one ends here */
    uint32_t version, skip;

    if (!t) {
        uh_error(UERR_INVALID_PARAMETER);
        return 0;
    }
    version = res16(&r);
    skip = res16(&r) / 2u;
    if (version > 1u || skip > 64u) {
        uh_error(UERR_INVALID_PARAMETER);
        return 0;
    }
    r.at += skip;
    return read_menu(&r, t, version == 1u, 0);
}
uint64_t LoadMenuIndirectA(const void *t) { return LoadMenuIndirectW(t); }

static uint64_t load_menu(uint64_t inst, const void *name, int wide) {
    const void *t = name ? uh_resource(inst, 4, name, wide) : 0;

    return t ? LoadMenuIndirectW(t) : 0u;
}
uint64_t LoadMenuA(uint64_t inst, const char *name) { return load_menu(inst, name, 0); }
uint64_t LoadMenuW(uint64_t inst, const wch *name) { return load_menu(inst, name, 1); }
uint64_t uh_menu_load(uint64_t inst, uint64_t name, int wide) { return load_menu(inst, (const void *)(uintptr_t)name, wide); }
void uh_menu_gone(uint64_t h) { (void)DestroyMenu(h); }

/* ---- a window's ------------------------------------------------------------------------------------ */

uint64_t GetMenu(uint64_t wnd) { return user_menu(wnd, 0, 0, 0); }

ubool_t DrawMenuBar(uint64_t wnd) {
    if (!IsWindow(wnd)) {
        return 0;
    }
    (void)SetWindowPos(wnd, 0, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    uh_frame(wnd);
    return 1;
}

ubool_t SetMenu(uint64_t wnd, uint64_t h) {
    if ((h && !IsMenu(h)) || ((uint32_t)GetWindowLongPtrW(wnd, GWL_STYLE) & WS_CHILD)) {
        return no_menu(BAD_MENU);
    }
    (void)user_menu(wnd, 0, 1, h);
    return DrawMenuBar(wnd);
}

/* The compositor has a menu of its own for the title bar. This one is for programs to change
 * and ask of: what they put in it is not shown (WO-132). */
uint64_t GetSystemMenu(uint64_t wnd, ubool_t as_new) {
    static const struct { uint16_t id; const wch *text; } rows[7] = {
        {0xF120, u"&Restore"}, {0xF010, u"&Move"}, {0xF000, u"&Size"}, {0xF020, u"Mi&nimize"}, {0xF030, u"Ma&ximize"}, {0, 0},
        {0xF060, u"&Close\tAlt+F4"}};
    uint64_t h = user_menu(wnd, 1, 0, 0);

    if (as_new) {
        (void)user_menu(wnd, 1, 1, 0);
        if (h) {
            (void)DestroyMenu(h);
        }
        return 0;
    }
    if (h || !IsWindow(wnd) || !((uint32_t)GetWindowLongPtrW(wnd, GWL_STYLE) & WS_SYSMENU)) {
        return h;
    }
    h = CreatePopupMenu();
    for (int i = 0; h && i < 7; i++) {
        (void)AppendMenuW(h, 0, rows[i].id, rows[i].text);
    }
    (void)user_menu(wnd, 1, 1, h);
    return h;
}

/* ---- tables of keys ----------------------------------------------------------------------------------- */

typedef struct { uint8_t how; uint16_t key, id; } uaccel_t;
_Static_assert(sizeof(uaccel_t) == 6, "ACCEL");
typedef struct keys { struct keys *next; uint64_t self; uint32_t n; uaccel_t k[]; } keys_t;
static keys_t *g_keytab;
static uint32_t g_keytabs;

static uint64_t new_table(const uaccel_t *from, uint32_t n) {
    keys_t *t = n && n <= 0x7FFFu ? uh_alloc(sizeof(*t) + n * sizeof(*from)) : 0;

    if (!t) {
        return 0;
    }
    for (uint32_t i = 0; from && i < n; i++) {
        t->k[i] = from[i];
    }
    t->n = n;
    uh_lock();
    t->self = 0x80000000u | ++g_keytabs;
    t->next = g_keytab;
    g_keytab = t;
    uh_unlock();
    return t->self;
}

static keys_t *table(uint64_t h) {
    keys_t *t = g_keytab;

    while (t && t->self != h) {
        t = t->next;
    }
    return t;
}

uint64_t CreateAcceleratorTableW(const uaccel_t *k, int32_t n) { return k && n > 0 ? new_table(k, (uint32_t)n) : 0u; }
uint64_t CreateAcceleratorTableA(const uaccel_t *k, int32_t n) { return CreateAcceleratorTableW(k, n); }

ubool_t DestroyAcceleratorTable(uint64_t h) {
    keys_t **at = &g_keytab, *t;

    uh_lock();
    while (*at && (*at)->self != h) {
        at = &(*at)->next;
    }
    t = *at;
    if (t) {
        *at = t->next;
    }
    uh_unlock();
    uh_free(t);
    return t != 0;
}

int32_t CopyAcceleratorTableW(uint64_t h, uaccel_t *to, int32_t cap) {
    const keys_t *t;
    int32_t n;

    uh_lock();
    t = table(h);
    n = t ? (int32_t)t->n : 0;
    if (to) {
        n = n < cap ? n : cap < 0 ? 0 : cap;
        for (int32_t i = 0; i < n; i++) {
            to[i] = t->k[i];
        }
    }
    uh_unlock();
    return n;
}
int32_t CopyAcceleratorTableA(uint64_t h, uaccel_t *to, int32_t cap) { return CopyAcceleratorTableW(h, to, cap); }

static uint64_t load_keys(uint64_t inst, const void *name, int wide) {
    const uint16_t *t = name ? uh_resource(inst, 9, name, wide) : 0;
    uint32_t n = 0;
    uint64_t h;
    keys_t *k;

    while (t && n < 0x7FFFu && !(t[n * 4u] & 0x80u)) {   /* each of four words, the last one marked */
        n++;
    }
    h = t && n < 0x7FFFu ? new_table(0, n + 1u) : 0u;
    uh_lock();
    k = h ? table(h) : 0;
    for (uint32_t i = 0; k && i <= n; i++) {
        k->k[i] = (uaccel_t){(uint8_t)(t[i * 4u] & 0x7Fu), t[i * 4u + 1u], t[i * 4u + 2u]};
    }
    uh_unlock();
    return h;
}
uint64_t LoadAcceleratorsA(uint64_t inst, const char *name) { return load_keys(inst, name, 0); }
uint64_t LoadAcceleratorsW(uint64_t inst, const wch *name) { return load_keys(inst, name, 1); }

/* Is that command in the menu, and could it be chosen? 1 when it may be sent: a menu that
 * has it is told that it is about to be looked at, as if it was opened. */
static int may_send(uint64_t wnd, uint64_t menu, uint32_t id) {
    menu_t *in;
    uint64_t under = 0;
    uint32_t place = 0, state;
    const mrow_t *r;

    uh_lock();
    in = look(menu);
    r = find_row(&in, id, 0, 0);
    under = r ? in->self : 0u;
    for (uint32_t i = 0; r && look(menu) && i < look(menu)->n; i++) {
        place = look(menu)->row[i].sub == under ? i : place;
    }
    uh_unlock();
    if (!under) {
        return 1;
    }
    (void)SendMessageW(wnd, WM_INITMENU, menu, 0);
    if (under != menu) {
        (void)SendMessageW(wnd, WM_INITMENUPOPUP, under, place);
    }
    state = GetMenuState(menu, id, 0);
    return state == 0xFFFFFFFFu || !(state & MFS_GRAYED);
}

int32_t TranslateAcceleratorW(uint64_t wnd, uint64_t h, umsg_t *m) {
    const int key = m && (m->msg == WM_KEYDOWN || m->msg == WM_SYSKEYDOWN), c = m && (m->msg == WM_CHAR || m->msg == WM_SYSCHAR);
    const uint32_t held = (GetKeyState(0x10) < 0 ? 4u : 0u) | (GetKeyState(0x11) < 0 ? 8u : 0u) | (GetKeyState(0x12) < 0 ? 0x10u : 0u);
    uint32_t id = 0;
    const keys_t *t;
    int found = 0;

    if ((!key && !c) || !IsWindow(wnd)) {
        return 0;
    }
    uh_lock();
    t = table(h);
    for (uint32_t i = 0; t && i < t->n && !found; i++) {
        const uaccel_t *k = &t->k[i];

        if (k->key == (m->wp & 0xFFFFu) && ((k->how & 1u) ? key && (k->how & 0x1Cu) == held : c && (k->how & 0x10u) == (held & 0x10u))) {
            found = 1;
            id = k->id;
        }
    }
    uh_unlock();
    if (!found) {
        return 0;
    }
    if (!IsWindowEnabled(wnd) || uh_menu_on() || (GetCapture() && GetCapture() != wnd)) {
        return 1;                    /* taken, and nothing comes of it */
    }
    if (user_menu(wnd, 1, 0, 0) && GetMenuState(user_menu(wnd, 1, 0, 0), id, 0) != 0xFFFFFFFFu) {
        if (may_send(wnd, user_menu(wnd, 1, 0, 0), id)) {
            (void)SendMessageW(wnd, WM_SYSCOMMAND, id, 1 << 16);
        }
    } else if (may_send(wnd, GetMenu(wnd), id)) {
        (void)SendMessageW(wnd, WM_COMMAND, id | 1u << 16, 0);
    }
    return 1;
}
int32_t TranslateAcceleratorA(uint64_t wnd, uint64_t h, umsg_t *m) { return TranslateAcceleratorW(wnd, h, m); }
int32_t TranslateAccelerator(uint64_t wnd, uint64_t h, umsg_t *m) { return TranslateAcceleratorW(wnd, h, m); }
