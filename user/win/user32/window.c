/* SPDX-License-Identifier: GPL-3.0-or-later */
/* user32's windows and messages (docs/abi/windows.md W9 step 1): classes, the tree of
 * windows, each thread's queue, timers, and what DefWindowProc does of all that.
 * Nothing is drawn here and nothing of the machine is named: what it stands on is the
 * uh_ calls of vibeos_window.h, so the host tests run this very file.
 *
 * Windows belong to one process. On this system each program with windows will be a
 * client of the compositor by itself, and nothing carries a message from one process
 * to another (WO-128).
 *
 * One lock covers every structure, and no program's code runs under it: a window
 * procedure may make, destroy and send as it likes. So a win_t is looked up again by
 * its handle after every call out, and never kept across one. */

#include "vibeos_window.h"
#include "vibeos_screen.h"
#include "vibeos_cp1252.h"
#include "vibeos_con_input.h"   /* which character a key makes */

#define SLOTS      4096u         /* windows a process may have; Windows gives 10,000 */
#define FIRST_SLOT 0x10u
#define POSTED_MAX 10000u        /* as Windows: a queue nobody reads is refused more */
#define EXTRA_MAX  0x10000
#define ATOM_FIRST 0xC000u
#define ATOMS      1024u
#define NAME_MAX_W 256u
#define NO_WAIT_END 0xFFFFFFFFu
#define TIMER_MIN_MS 10u

typedef uint16_t wch;

typedef struct cls {
    struct cls *next;
    uclassex_t c;                /* the names in it are not used: atom and menu are */
    uint16_t atom;
    uint8_t wide;
    uint32_t windows;
    uint64_t menu;               /* as given: a number, or the program's own pointer */
    uint8_t extra[];
} cls_t;

typedef struct win {
    uint64_t self;
    struct win *parent, *owner, *child, *next;   /* child: the topmost one; next: the one below */
    cls_t *cls;
    struct queue *q;
    wndproc_t proc;
    uint64_t instance, id, user;
    uint32_t style, ex;
    urect_t r, client;           /* in the parent's client area; the desktop's is the screen */
    urect_t dirty, normal;
    urect_t deco;                /* how much of the rectangle at each side is the compositor's to draw */
    uscroll_t bar[2];
    wch *text;
    uint64_t menu[2];            /* its bar, and the one for its title, which the compositor has */
    int32_t bar_high;
    uint64_t icon[2];            /* WM_SETICON's: the small one and the big one */
    us_t *on;                    /* as the compositor has it, when it is top-level and shown */
    uint32_t text_len;
    uint8_t wide, erase, need_size, destroying, painted_erase, through, frame, pops;
    urect_t around;              /* what one that pops up (1 below, 2 on the right) stands beside, on the screen */
    uint32_t extra_len;
    uint8_t extra[];
} win_t;

typedef struct post {
    struct post *next;
    umsg_t m;
    int8_t key;                  /* the keyboard's own: 1 down, -1 up */
    uint64_t top;                /* the mouse's own: the top-level window it was in, */
    uint32_t mouse;              /* and the message as it is for a client area */
    uint64_t mouse_wp;
} post_t;

typedef struct sent {
    struct sent *next;
    struct queue *from;          /* null for a message nobody waits for */
    uint64_t wnd;
    uint32_t msg;
    uint64_t wp;
    int64_t lp, result;
    uint8_t wide, done, refs, screen;   /* screen: this file's own, SCREEN_ */
} sent_t;

typedef struct utimer {
    struct utimer *next;
    uint64_t wnd, id;
    uint32_t period, due;
    timerproc_t proc;
} utimer_t;

typedef struct queue {
    struct queue *next;
    uint32_t tid;
    uint64_t ev;
    post_t *post, **post_end;
    uint32_t posts;
    sent_t *sent, *answering;
    utimer_t *timers;
    uint64_t next_timer;
    uint8_t quit;
    uint64_t quit_code;
    uint64_t focus, active, capture;
    uint32_t last_time;
    upoint_t last_pt, last_at;   /* where the pointer is, and where it was for the message taken last */
    int64_t extra;
    uint64_t track;              /* who asked to hear when the pointer leaves it or rests in it */
    uint32_t track_how, rest, since;
    upoint_t rests;
    uint8_t keys[256];
    umsg_t held;                 /* the key that is down, said again at `again`; no window: none */
    uint32_t again;
} queue_t;

static win_t *g_win[SLOTS];
static uint16_t g_gen[SLOTS];
static uint32_t g_next_slot = FIRST_SLOT;
static cls_t *g_classes;
static queue_t *g_queues;
static wch *g_atoms[ATOMS];
static int32_t g_cascade;
static upoint_t g_size = {USER_SCREEN_W, USER_SCREEN_H}, g_cursor;
static uint8_t g_keys[256];      /* down in the high bit, a lock's state in the low */
static int32_t g_rate = 25, g_delay = 600;
static uint64_t g_under;         /* the top-level window the pointer is in */
static uint64_t g_keyed;         /* and the one the keyboard is */
static uint32_t g_buttons;       /* MK_ as messages have them */
static uint32_t g_double = 500;  /* how soon a second click makes a double one */
static uint32_t g_input_at;      /* when the keyboard or the mouse was last heard of */

int64_t DefWindowProcW(uint64_t wnd, uint32_t msg, uint64_t wp, int64_t lp);
int64_t SendMessageW(uint64_t wnd, uint32_t msg, uint64_t wp, int64_t lp);
ubool_t PostMessageW(uint64_t wnd, uint32_t msg, uint64_t wp, int64_t lp);
ubool_t DestroyWindow(uint64_t wnd);
ubool_t ShowWindow(uint64_t wnd, int32_t cmd);
static uint64_t set_active(uint64_t wnd);
uint64_t SetFocus(uint64_t wnd);
ubool_t KillTimer(uint64_t wnd, uint64_t id);
ubool_t SetWindowPos(uint64_t wnd, uint64_t after, int32_t x, int32_t y, int32_t cx, int32_t cy, uint32_t flags);
uint64_t BeginPaint(uint64_t wnd, upaint_t *ps);
ubool_t EndPaint(uint64_t wnd, const upaint_t *ps);

/* ---- strings --------------------------------------------------------------------------- */

static uint32_t wlen(const wch *s) {
    uint32_t n = 0;

    while (s && s[n]) {
        n++;
    }
    return n;
}

static wch fold(wch c) {
    return (c >= 'A' && c <= 'Z') || (c >= 0xC0u && c <= 0xDEu && c != 0xD7u) ? (wch)(c + 0x20u) : c;
}

static int same_name(const wch *a, const wch *b) {
    while (*a && fold(*a) == fold(*b)) {
        a++;
        b++;
    }
    return fold(*a) == fold(*b);
}

static wch to_wide(uint8_t c) { return vibeos_cp1252(c); }

static uint8_t to_ansi(wch c) {
    if (c < 0x80u || (c >= 0xA0u && c < 0x100u)) {
        return (uint8_t)c;
    }
    for (uint32_t i = 0x80u; i < 0xA0u; i++) {
        if (vibeos_cp1252((uint8_t)i) == c) {
            return (uint8_t)i;
        }
    }
    return '?';
}

#define IS_NUMBER(p) ((uintptr_t)(p) < 0x10000u)

/* A copy to free, in UTF-16, of a string that is one or the other; null for null. */
static wch *copy_text(const void *s, int wide) {
    uint32_t n = 0;
    wch *w;

    if (IS_NUMBER(s)) {
        return NULL;
    }
    while (wide ? ((const wch *)s)[n] != 0 : ((const char *)s)[n] != 0) {
        n++;
    }
    w = uh_alloc(((size_t)n + 1u) * sizeof(wch));
    for (uint32_t i = 0; w && i < n; i++) {
        w[i] = wide ? ((const wch *)s)[i] : to_wide(((const uint8_t *)s)[i]);
    }
    return w;
}

static char *narrow_text(const wch *s) {
    uint32_t n = wlen(s);
    char *a = s ? uh_alloc((size_t)n + 1u) : NULL;

    for (uint32_t i = 0; a && i < n; i++) {
        a[i] = (char)to_ansi(s[i]);
    }
    return a;
}

/* ---- names and their numbers: classes, messages and clipboard formats share them --------- */

static uint16_t atom_find(const wch *name) {
    for (uint32_t i = 0; i < ATOMS && g_atoms[i]; i++) {
        if (same_name(g_atoms[i], name)) {
            return (uint16_t)(ATOM_FIRST + i);
        }
    }
    return 0;
}

static uint16_t atom_add(const wch *name) {
    uint16_t a = atom_find(name);
    uint32_t i = 0;

    if (a) {
        return a;
    }
    while (i < ATOMS && g_atoms[i]) {
        i++;
    }
    if (i == ATOMS || !(g_atoms[i] = copy_text(name, 1))) {
        return 0;
    }
    return (uint16_t)(ATOM_FIRST + i);
}

static uint32_t register_name(const void *name, int wide) {
    wch *w = IS_NUMBER(name) ? NULL : copy_text(name, wide);
    uint32_t a = 0;

    if (w && w[0] && wlen(w) < NAME_MAX_W) {
        uh_lock();
        a = atom_add(w);
        uh_unlock();
        if (!a) {
            uh_error(UERR_NOT_ENOUGH_MEMORY);
        }
    } else {
        uh_error(UERR_INVALID_PARAMETER);
    }
    uh_free(w);
    return a;
}

uint32_t RegisterWindowMessageA(const char *name) { return register_name(name, 0); }
uint32_t RegisterWindowMessageW(const wch *name) { return register_name(name, 1); }
uint32_t RegisterClipboardFormatA(const char *name) { return register_name(name, 0); }
uint32_t RegisterClipboardFormatW(const wch *name) { return register_name(name, 1); }

/* Of one that was registered: those Windows numbers have no name to give. */
static int32_t format_name(uint32_t fmt, void *to, int32_t cap, int wide) {
    const wch *name;
    int32_t n = 0;

    uh_lock();
    name = fmt >= ATOM_FIRST && fmt < ATOM_FIRST + ATOMS ? g_atoms[fmt - ATOM_FIRST] : NULL;
    if (!name || cap <= 0) {
        uh_error(UERR_INVALID_PARAMETER);
    } else {
        for (; n < cap - 1 && name[n]; n++) {
            if (wide) {
                ((wch *)to)[n] = name[n];
            } else {
                ((char *)to)[n] = user_ansi(name[n]);
            }
        }
        if (wide) {
            ((wch *)to)[n] = 0;
        } else {
            ((char *)to)[n] = 0;
        }
    }
    uh_unlock();
    return n;
}

int32_t GetClipboardFormatNameA(uint32_t fmt, char *to, int32_t cap) { return format_name(fmt, to, cap, 0); }
int32_t GetClipboardFormatNameW(uint32_t fmt, wch *to, int32_t cap) { return format_name(fmt, to, cap, 1); }

/* The atom a class is named by: the number itself - "#32770" is one too - or the name's. */
static uint16_t class_atom(const void *name, int wide, int add) {
    uint16_t a = 0;
    uint32_t v = 0, i;
    wch *w;

    if (IS_NUMBER(name)) {
        return (uint16_t)(uintptr_t)name;
    }
    w = copy_text(name, wide);
    for (i = 1; w && w[0] == '#' && w[i] >= '0' && w[i] <= '9' && v < 0x10000u; i++) {
        v = v * 10u + (uint32_t)(w[i] - '0');
    }
    if (w && w[0] == '#' && i > 1u && !w[i] && v && v < ATOM_FIRST) {
        a = (uint16_t)v;
    } else if (w && w[0] && wlen(w) <= NAME_MAX_W) {
        a = add ? atom_add(w) : atom_find(w);
    }
    uh_free(w);
    return a;
}

/* ---- classes ----------------------------------------------------------------------------- */

#define CS_GLOBALCLASS 0x4000u

static cls_t *class_find(uint16_t atom, uint64_t instance) {
    for (cls_t *c = g_classes; atom && c; c = c->next) {
        if (c->atom == atom && (c->c.instance == instance || !instance || (c->c.style & CS_GLOBALCLASS))) {
            return c;
        }
    }
    return NULL;
}

static uint16_t register_class(const uclassex_t *w, int wide) {
    uint16_t atom;
    cls_t *c;

    if (!w->proc || !w->cls_name || w->cls_extra < 0 || w->wnd_extra < 0 || w->cls_extra > EXTRA_MAX ||
        w->wnd_extra > EXTRA_MAX) {
        uh_error(UERR_INVALID_PARAMETER);
        return 0;
    }
    c = uh_alloc(sizeof(*c) + (size_t)w->cls_extra);
    if (!c) {
        uh_error(UERR_NOT_ENOUGH_MEMORY);
        return 0;
    }
    c->c = *w;
    c->wide = (uint8_t)wide;
    c->menu = (uint64_t)(uintptr_t)w->menu_name;
    uh_lock();
    atom = class_atom(w->cls_name, wide, 1);
    c->atom = atom;
    for (cls_t *o = g_classes; atom && o; o = o->next) {
        if (o->atom == atom && o->c.instance == w->instance) {
            uh_unlock();
            uh_free(c);
            uh_error(UERR_CLASS_EXISTS);
            return 0;
        }
    }
    if (atom) {
        c->next = g_classes;
        g_classes = c;
    }
    uh_unlock();
    if (!atom) {
        uh_free(c);
        uh_error(UERR_INVALID_PARAMETER);
    }
    return atom;
}

static uint16_t register_short(const uclass_t *w, int wide) {
    uclassex_t x = {0};

    if (!w) {
        uh_error(UERR_INVALID_PARAMETER);
        return 0;
    }
    x.size = sizeof(x);
    x.style = w->style;
    x.proc = w->proc;
    x.cls_extra = w->cls_extra;
    x.wnd_extra = w->wnd_extra;
    x.instance = w->instance;
    x.icon = w->icon;
    x.cursor = w->cursor;
    x.brush = w->brush;
    x.menu_name = w->menu_name;
    x.cls_name = w->cls_name;
    return register_class(&x, wide);
}

static uint16_t register_long(const uclassex_t *w, int wide) {
    if (!w || w->size != sizeof(*w)) {
        uh_error(UERR_INVALID_PARAMETER);
        return 0;
    }
    return register_class(w, wide);
}

uint16_t RegisterClassA(const uclass_t *w) { return register_short(w, 0); }
uint16_t RegisterClassW(const uclass_t *w) { return register_short(w, 1); }
uint16_t RegisterClassExA(const uclassex_t *w) { return register_long(w, 0); }
uint16_t RegisterClassExW(const uclassex_t *w) { return register_long(w, 1); }

static ubool_t unregister_class(const void *name, uint64_t instance, int wide) {
    uint32_t err = UERR_CLASS_MISSING;
    cls_t *c, **at;

    uh_lock();
    c = class_find(class_atom(name, wide, 0), instance);
    if (c && c->windows) {
        err = UERR_CLASS_IN_USE;
    } else if (c) {
        for (at = &g_classes; *at != c; at = &(*at)->next) {
        }
        *at = c->next;
        uh_free(c);
        err = 0;
    }
    uh_unlock();
    if (err) {
        uh_error(err);
    }
    return err == 0;
}

ubool_t UnregisterClassA(const char *name, uint64_t instance) { return unregister_class(name, instance, 0); }
ubool_t UnregisterClassW(const wch *name, uint64_t instance) { return unregister_class(name, instance, 1); }

/* What was registered, and the class's atom; the name is the pointer asked with. */
static ubool_t class_info(uint64_t instance, const void *name, uclassex_t *out, int wide, int ex) {
    uint16_t atom = 0;
    uclassex_t got;
    cls_t *c;

    if (!out || !name) {
        uh_error(UERR_INVALID_PARAMETER);
        return 0;
    }
    uh_lock();
    c = class_find(class_atom(name, wide, 0), instance);
    if (c) {
        atom = c->atom;
        got = c->c;
        got.menu_name = (const void *)(uintptr_t)c->menu;
    }
    uh_unlock();
    if (!atom) {
        uh_error(UERR_CLASS_MISSING);
        return 0;
    }
    got.cls_name = name;
    if (ex) {
        got.size = out->size;
        *out = got;
    } else {
        uclass_t *s = (uclass_t *)(void *)out;

        s->style = got.style;
        s->proc = got.proc;
        s->cls_extra = got.cls_extra;
        s->wnd_extra = got.wnd_extra;
        s->instance = got.instance;
        s->icon = got.icon;
        s->cursor = got.cursor;
        s->brush = got.brush;
        s->menu_name = got.menu_name;
        s->cls_name = name;
    }
    return atom;
}

ubool_t GetClassInfoA(uint64_t i, const char *n, uclass_t *o) { return class_info(i, n, (uclassex_t *)(void *)o, 0, 0); }
ubool_t GetClassInfoW(uint64_t i, const wch *n, uclass_t *o) { return class_info(i, n, (uclassex_t *)(void *)o, 1, 0); }
ubool_t GetClassInfoExA(uint64_t i, const char *n, uclassex_t *o) { return class_info(i, n, o, 0, 1); }
ubool_t GetClassInfoExW(uint64_t i, const wch *n, uclassex_t *o) { return class_info(i, n, o, 1, 1); }

/* ---- queues ------------------------------------------------------------------------------ */

static queue_t *queue_of(uint32_t tid) {
    queue_t *q = g_queues;

    while (q && q->tid != tid) {
        q = q->next;
    }
    return q;
}

/* The caller's, made the first time it is needed. Under the lock. */
static queue_t *my_queue(void) {
    uint32_t tid = uh_tid();
    queue_t *q = queue_of(tid);

    if (q) {
        return q;
    }
    q = uh_alloc(sizeof(*q));
    if (!q) {
        return NULL;
    }
    q->tid = tid;
    q->ev = uh_event();
    if (!q->ev) {
        uh_free(q);
        return NULL;
    }
    q->post_end = &q->post;
    q->next_timer = 0x7FFF;      /* a timer without a window is numbered downwards */
    q->next = g_queues;
    g_queues = q;
    return q;
}

/* ---- the tree ---------------------------------------------------------------------------- */

static win_t *look(uint64_t wnd) {
    uint32_t i = (uint32_t)wnd & 0xFFFFu;
    win_t *w = i < SLOTS ? g_win[i] : NULL;

    /* A 16-bit handle is taken as the whole one, as Windows does. */
    return w && ((uint32_t)w->self == (uint32_t)wnd || (uint32_t)wnd == i) ? w : NULL;
}

/* The same with the error said; the lock is given back when there is none. */
static win_t *lock_win(uint64_t wnd) {
    win_t *w;

    uh_lock();
    w = look(wnd);
    if (!w) {
        uh_unlock();
        uh_error(UERR_INVALID_WINDOW);
    }
    return w;
}

ubool_t user_is_window(uint64_t wnd) {
    ubool_t is;

    uh_lock();
    is = look(wnd) != NULL;
    uh_unlock();
    return is;
}

ubool_t IsWindow(uint64_t wnd) {
    ubool_t is = user_is_window(wnd);

    if (!is) {
        uh_error(UERR_INVALID_WINDOW);
    }
    return is;
}

static void unlink_win(win_t *w) {
    win_t **at;

    if (!w->parent) {
        return;
    }
    for (at = &w->parent->child; *at && *at != w; at = &(*at)->next) {
    }
    if (*at) {
        *at = w->next;
    }
    w->next = NULL;
}

/* Among its siblings: 0 on top, 1 at the bottom, -1 above the others that are not
 * topmost, -2 the same for a window that no longer is, or a sibling to go under. */
static void link_win(win_t *w, uint64_t after) {
    win_t **at = &w->parent->child, *s = look(after);

    if (s && s->parent == w->parent && s != w && (after & ~0xFFFFull)) {
        at = &s->next;
    } else if (after == 1u) {
        while (*at) {
            at = &(*at)->next;
        }
    } else if (!(w->ex & WS_EX_TOPMOST)) {
        while (*at && ((*at)->ex & WS_EX_TOPMOST)) {
            at = &(*at)->next;
        }
    }
    w->next = *at;
    *at = w;
}

static int is_child_of(const win_t *w, const win_t *top) {
    while (w && w != top && (w->style & WS_CHILD)) {
        w = w->parent;
    }
    return w == top;
}

static int shown(const win_t *w) {
    while (w && w->parent) {
        if (!(w->style & WS_VISIBLE)) {
            return 0;
        }
        w = w->parent;
    }
    return w && w->self == USER_DESKTOP;
}

static win_t *root_of(win_t *w) {
    while (w && w->parent && (w->style & WS_CHILD)) {
        w = w->parent;
    }
    return w;
}

/* The part of a window this program draws: all of a child, of any other what the compositor
 * does not put round it. That is the picture of a top-level window. In the parent's coordinates. */
static urect_t skin(const win_t *w) {
    return (urect_t){w->r.left + w->deco.left, w->r.top + w->deco.top, w->r.right - w->deco.right, w->r.bottom - w->deco.bottom};
}

/* Where a window's client area (or, by `r`, its whole) starts on the screen. */
static upoint_t origin(const win_t *w, int client) {
    upoint_t p = {0, 0};

    if (w && w->parent) {
        p.x = client ? w->client.left : w->r.left;
        p.y = client ? w->client.top : w->r.top;
        for (w = w->parent; w && w->parent; w = w->parent) {
            p.x += w->client.left;
            p.y += w->client.top;
        }
    }
    return p;
}

/* ---- the frame: how much of a window is not its client area --------------------------------
 * Windows 10's sizes at 96 dots an inch. The title bar on this system is the compositor's,
 * and what it gets is the client area; a program that asks for a client area of a size by
 * AdjustWindowRectEx gets that size, which is what these numbers have to do. */

#define CAPTION_H 23
#define MENU_H    20

static void frame_of(uint32_t style, uint32_t ex, ubool_t menu, urect_t *by) {
    int32_t edge = 0;

    if ((ex & (WS_EX_STATICEDGE | WS_EX_DLGMODALFRAME)) == WS_EX_STATICEDGE) {
        edge = 1;
    } else if ((ex & WS_EX_DLGMODALFRAME) || (style & (WS_THICKFRAME | WS_DLGFRAME))) {
        edge = 2;
    }
    if (style & WS_THICKFRAME) {
        edge += 5;
    }
    if ((style & (WS_BORDER | WS_DLGFRAME)) || (ex & WS_EX_DLGMODALFRAME)) {
        edge++;
    }
    by->left = by->top = by->right = by->bottom = edge;
    if ((style & WS_CAPTION) == WS_CAPTION) {
        by->top += CAPTION_H;
    }
    if (menu) {
        by->top += MENU_H;
    }
    if (ex & WS_EX_CLIENTEDGE) {
        by->left += 2;
        by->top += 2;
        by->right += 2;
        by->bottom += 2;
    }
}

ubool_t AdjustWindowRectEx(urect_t *r, uint32_t style, ubool_t menu, uint32_t ex) {
    urect_t by;

    if (!r) {
        uh_error(UERR_INVALID_PARAMETER);
        return 0;
    }
    frame_of(style, ex & ~WS_EX_CLIENTEDGE, menu, &by);
    if (ex & WS_EX_CLIENTEDGE) {
        by.left += 2;
        by.top += 2;
        by.right += 2;
        by.bottom += 2;
    }
    r->left -= by.left;
    r->top -= by.top;
    r->right += by.right;
    r->bottom += by.bottom;
    return 1;
}

ubool_t AdjustWindowRect(urect_t *r, uint32_t style, ubool_t menu) { return AdjustWindowRectEx(r, style, menu, 0); }

/* What of a window a point of its client coordinates is in, as WM_NCHITTEST says it. */
#define HIT_CLIENT 1u
#define HIT_CORNER 4u
#define HIT_MENU   5u
#define HIT_HBAR   6u
#define HIT_VBAR   7u
#define HIT_BORDER 18u

#define BAR_W 17

static uint32_t bars_of(const win_t *w) {
    return ((w->style & WS_HSCROLL) && w->r.bottom - w->client.bottom >= BAR_W ? 1u : 0u) |
           ((w->style & WS_VSCROLL) && w->r.right - w->client.right >= BAR_W ? 2u : 0u);
}

static uint32_t hit(const win_t *w, upoint_t p) {
    const int32_t cw = w->client.right - w->client.left, ch = w->client.bottom - w->client.top;
    const uint32_t bars = bars_of(w);
    const int right = (bars & 2u) && p.x >= cw && p.x < cw + BAR_W, below = (bars & 1u) && p.y >= ch && p.y < ch + BAR_W;

    return p.x >= 0 && p.y >= 0 && p.x < cw && p.y < ch ? HIT_CLIENT : right && below ? HIT_CORNER :
           p.y < 0 && p.y >= -w->bar_high - ((w->ex & WS_EX_CLIENTEDGE) ? 2 : 0) && w->bar_high && p.x >= 0 && p.x < cw + BAR_W ? HIT_MENU :
           right && p.y >= 0 && p.y < ch ? HIT_VBAR : below && p.x >= 0 && p.x < cw ? HIT_HBAR : HIT_BORDER;
}

/* ---- calling a window procedure ---------------------------------------------------------- */

/* The messages whose lParam is a string: the two kinds of procedure are given their own. */
int64_t GetWindowLongPtrW(uint64_t wnd, int32_t index);

/* A list's and a combo box's messages that bring a text. */
static int is_text_of_list(uint32_t msg) {
    return msg == 0x180u || msg == 0x181u || msg == 0x18Cu || msg == 0x18Fu || msg == 0x1A2u ||
           msg == 0x143u || msg == 0x14Au || msg == 0x14Cu || msg == 0x14Du || msg == 0x158u;
}

/* Or what the program draws by itself, and then it is a number. */
static int rows_are_text(uint64_t wnd, uint32_t msg) {
    const uint32_t style = (uint32_t)GetWindowLongPtrW(wnd, -16);

    return !(style & 0x30u) || (style & (msg < 0x180u ? 0x200u : 0x40u));
}

static int64_t call_converted(wndproc_t proc, int to_w, uint64_t wnd, uint32_t msg, uint64_t wp, int64_t lp) {
    void *s = (void *)(intptr_t)lp;
    int64_t r;

    if (msg == WM_CHAR || msg == WM_SYSCHAR) {
        wp = to_w ? to_wide((uint8_t)wp) : to_ansi((wch)wp);
        return proc(wnd, msg, wp, lp);
    }
    if ((msg == WM_SETTEXT || msg == EM_REPLACESEL || (is_text_of_list(msg) && rows_are_text(wnd, msg))) && s) {
        void *t = to_w ? (void *)copy_text(s, 0) : (void *)narrow_text(s);

        r = t ? proc(wnd, msg, wp, (int64_t)(intptr_t)t) : 0;
        uh_free(t);
        return r;
    }
    if ((msg == WM_CREATE || msg == WM_NCCREATE) && s) {
        ucreate_t c = *(const ucreate_t *)s;
        void *name = to_w ? (void *)copy_text(c.name, 0) : (void *)narrow_text(c.name), *cls = NULL;

        c.name = name;
        if (!IS_NUMBER(c.cls)) {
            cls = to_w ? (void *)copy_text(c.cls, 0) : (void *)narrow_text(c.cls);
            c.cls = cls;
        }
        r = proc(wnd, msg, wp, (int64_t)(intptr_t)&c);
        uh_free(name);
        uh_free(cls);
        return r;
    }
    if ((msg == LB_GETTEXT || msg == CB_GETLBTEXT) && s && rows_are_text(wnd, msg)) {
        const int64_t n = proc(wnd, msg + 1u, wp, 0);    /* how long it is; the caller made room */
        uint16_t *t = n < 0 ? NULL : uh_alloc((size_t)(n + 1) * sizeof(wch));

        if (!t) {
            return -1;
        }
        r = proc(wnd, msg, wp, (int64_t)(intptr_t)t);
        for (int64_t i = 0; i <= r && i <= n; i++) {
            if (to_w) {
                ((char *)s)[i] = (char)to_ansi(t[i]);
            } else {
                ((wch *)s)[i] = to_wide(((const uint8_t *)(const void *)t)[i]);
            }
        }
        uh_free(t);
        return r;
    }
    if (msg == EM_GETLINE && s) {    /* as much as its first word says, and no zero after it */
        const uint32_t cap = *(const uint16_t *)s;
        uint16_t *t = uh_alloc((size_t)(cap + 1u) * sizeof(wch));

        if (!t) {
            return 0;
        }
        *t = (uint16_t)cap;
        r = proc(wnd, msg, wp, (int64_t)(intptr_t)t);
        for (uint32_t i = 0; i < cap && (int64_t)i < r; i++) {
            if (to_w) {
                ((char *)s)[i] = (char)to_ansi(t[i]);
            } else {
                ((wch *)s)[i] = to_wide(((const uint8_t *)(const void *)t)[i]);
            }
        }
        uh_free(t);
        return r;
    }
    if (msg == WM_GETTEXT && s && wp) {
        uint64_t cap = wp > 0x10000u ? 0x10000u : wp;
        uint8_t *t = uh_alloc((size_t)cap * sizeof(wch));
        uint64_t n;

        if (!t) {
            return 0;
        }
        n = (uint64_t)proc(wnd, msg, cap, (int64_t)(intptr_t)t);
        n = n >= cap ? cap - 1u : n;
        for (uint64_t i = 0; i < n; i++) {
            if (to_w) {
                ((char *)s)[i] = (char)to_ansi(((const wch *)(const void *)t)[i]);
            } else {
                ((wch *)s)[i] = to_wide(t[i]);
            }
        }
        if (to_w) {
            ((char *)s)[n] = 0;
        } else {
            ((wch *)s)[n] = 0;
        }
        uh_free(t);
        return (int64_t)n;
    }
    return proc(wnd, msg, wp, lp);
}

/* `wide` is how the message was written; the procedure's own kind is the window's. */
static int64_t call_proc(uint64_t wnd, uint32_t msg, uint64_t wp, int64_t lp, int wide) {
    wndproc_t proc = NULL;
    int want = 1;
    win_t *w;

    uh_lock();
    w = look(wnd);
    if (w) {
        proc = w->proc;
        want = w->wide;
        wnd = w->self;
    }
    uh_unlock();
    if (!proc) {
        return 0;
    }
    return want == wide ? proc(wnd, msg, wp, lp) : call_converted(proc, want, wnd, msg, wp, lp);
}

static int64_t call_window_proc(wndproc_t proc, uint64_t wnd, uint32_t msg, uint64_t wp, int64_t lp, int wide) {
    (void)wide;                  /* a procedure's kind is not known from its address (WO-129) */
    return proc ? proc(wnd, msg, wp, lp) : 0;
}

int64_t CallWindowProcA(wndproc_t p, uint64_t w, uint32_t m, uint64_t wp, int64_t lp) { return call_window_proc(p, w, m, wp, lp, 0); }
int64_t CallWindowProcW(wndproc_t p, uint64_t w, uint32_t m, uint64_t wp, int64_t lp) { return call_window_proc(p, w, m, wp, lp, 1); }

/* ---- sending ----------------------------------------------------------------------------- */

typedef struct { int64_t lp; uint64_t wp; uint32_t msg; uint64_t wnd; } ucwp_t;                     /* CWPSTRUCT */
typedef struct { int64_t result, lp; uint64_t wp; uint32_t msg; uint64_t wnd; } ucwpret_t;         /* CWPRETSTRUCT */

/* What is sent, unlike what is dispatched, a hook sees before and after. */
static int64_t call_sent(uint64_t wnd, uint32_t msg, uint64_t wp, int64_t lp, int wide, int own) {
    const ucwp_t before = {lp, wp, msg, wnd};
    ucwpret_t after = {0, lp, wp, msg, wnd};

    (void)uh_hook(WH_CALLWNDPROC, 0, (uint64_t)own, (int64_t)(intptr_t)&before);
    after.result = call_proc(wnd, msg, wp, lp, wide);
    (void)uh_hook(WH_CALLWNDPROCRET, 0, (uint64_t)own, (int64_t)(intptr_t)&after);
    return after.result;
}

static void sent_put(sent_t *s) {
    if (--s->refs == 0u) {
        uh_free(s);
    }
}

/* What other threads sent this one. Called and left with the lock held. */
static void screen_told(const sent_t *s);
#define SCREEN_ASKED 0x80010000u   /* no program sends it: a message has 16 bits, or is registered below this */
#define SCREEN_FOCUS 0x80010001u

static void answer_sent(queue_t *q) {
    sent_t *s, *before;
    int64_t r;

    while ((s = q->sent) != NULL) {
        q->sent = s->next;
        before = q->answering;
        q->answering = s;
        uh_unlock();
        r = 0;
        if (s->screen) {
            screen_told(s);
        } else {
            r = call_sent(s->wnd, s->msg, s->wp, s->lp, s->wide, 0);
        }
        uh_lock();
        q->answering = before;
        if (!s->done) {
            s->result = r;
            s->done = 1;
            if (s->from) {
                uh_wake(s->from->ev);
            }
        }
        sent_put(s);
    }
}

#define SMTO_BLOCK 1u

/* A message of Windows' own that points at something of its sender's. Whoever does not wait for
 * the answer may be gone from there when it is read, so such a one is refused, as Windows does.
 * WM_SETTINGCHANGE is not here: programs tell everybody of it that way, with a fixed text. */
static int points(uint32_t msg) {
    static const uint16_t all[] = {
        0x001, 0x00C, 0x00D, 0x024, 0x02B, 0x02C, 0x02D, 0x039, 0x046, 0x047, 0x04A, 0x04E, 0x053, 0x07C, 0x07D,
        0x081, 0x083, 0x213, 0x214, 0x216, 0x220,                                  /* a window's */
        0x0B0, 0x0B2, 0x0B3, 0x0B4, 0x0C2, 0x0C4, 0x0CB,                           /* EM_ */
        0x140, 0x143, 0x145, 0x148, 0x14A, 0x14C, 0x14D, 0x152, 0x158,             /* CB_ */
        0x180, 0x181, 0x189, 0x18C, 0x18D, 0x18F, 0x191, 0x192, 0x196, 0x198, 0x1A2};   /* LB_ */

    for (uint32_t i = 0; i < sizeof(all) / sizeof(all[0]); i++) {
        if (all[i] == msg) {
            uh_error(1159u);         /* ERROR_MESSAGE_SYNC_ONLY */
            return 1;
        }
    }
    return 0;
}

/* 1 when the message was answered. `ms` is how long to wait, `wait` 0 not at all. */
static int send(uint64_t wnd, uint32_t msg, uint64_t wp, int64_t lp, int wide, int wait, uint32_t flags,
                uint32_t ms, int64_t *result) {
    uint32_t start = uh_now();
    queue_t *me, *to;
    sent_t *s, **at;
    int ok;
    win_t *w;

    *result = 0;
    if (!wait && points(msg)) {
        return 0;
    }
    w = lock_win(wnd);
    if (!w) {
        return 0;
    }
    me = my_queue();
    to = w->q;
    if (to == me || !to) {
        uh_unlock();
        *result = call_sent(wnd, msg, wp, lp, wide, 1);
        return 1;
    }
    s = me ? uh_alloc(sizeof(*s)) : NULL;
    if (!s) {
        uh_unlock();
        uh_error(UERR_NOT_ENOUGH_MEMORY);
        return 0;
    }
    s->from = wait ? me : NULL;
    s->wnd = w->self;
    s->msg = msg;
    s->wp = wp;
    s->lp = lp;
    s->wide = (uint8_t)wide;
    s->refs = wait ? 2 : 1;
    for (at = &to->sent; *at; at = &(*at)->next) {
    }
    *at = s;
    uh_wake(to->ev);
    while (wait && !s->done) {
        uint32_t gone = uh_now() - start;

        if (ms != NO_WAIT_END && gone >= ms) {
            break;
        }
        if (!(flags & SMTO_BLOCK) && me->sent) {   /* the other thread may be asking us first */
            answer_sent(me);
            continue;
        }
        uh_unlock();
        uh_wait(me->ev, ms == NO_WAIT_END ? ms : ms - gone);
        uh_lock();
    }
    ok = 1;
    if (wait) {
        ok = s->done;
        *result = s->result;
        s->from = NULL;
        if (!ok) {               /* lp may be the asker's own stack: nobody is to get it any more */
            s->wnd = 0;
        }
        sent_put(s);
    }
    uh_unlock();
    if (!ok) {
        uh_error(UERR_TIMEOUT);
    }
    return ok;
}

/* To every window on top that has no owner hidden behind it: what a broadcast reaches. */
static uint32_t top_windows(uint64_t **out) {
    uint32_t n = 0, k = 0;
    uint64_t *l;
    win_t *w;

    uh_lock();
    for (w = look(USER_DESKTOP)->child; w; w = w->next) {
        n++;
    }
    l = uh_alloc(((size_t)n + 1u) * sizeof(*l));
    for (w = look(USER_DESKTOP)->child; l && w && k < n; w = w->next) {
        l[k++] = w->self;
    }
    uh_unlock();
    *out = l;
    return k;
}

static int64_t send_message(uint64_t wnd, uint32_t msg, uint64_t wp, int64_t lp, int wide) {
    int64_t r = 0;

    if (wnd == HWND_BROADCAST) {
        uint64_t *l;
        uint32_t n = top_windows(&l);

        for (uint32_t i = 0; i < n; i++) {
            (void)send(l[i], msg, wp, lp, wide, 1, 0, NO_WAIT_END, &r);
        }
        uh_free(l);
        return 1;
    }
    (void)send(wnd, msg, wp, lp, wide, 1, 0, NO_WAIT_END, &r);
    return r;
}

int64_t SendMessageA(uint64_t wnd, uint32_t msg, uint64_t wp, int64_t lp) { return send_message(wnd, msg, wp, lp, 0); }
int64_t SendMessageW(uint64_t wnd, uint32_t msg, uint64_t wp, int64_t lp) { return send_message(wnd, msg, wp, lp, 1); }

static int64_t send_timeout(uint64_t wnd, uint32_t msg, uint64_t wp, int64_t lp, uint32_t flags, uint32_t ms,
                            uint64_t *result, int wide) {
    int64_t r = 0;
    int ok = send(wnd, msg, wp, lp, wide, 1, flags, ms, &r);

    if (result) {
        *result = (uint64_t)r;
    }
    return ok;
}

int64_t SendMessageTimeoutA(uint64_t w, uint32_t m, uint64_t wp, int64_t lp, uint32_t f, uint32_t ms, uint64_t *r) { return send_timeout(w, m, wp, lp, f, ms, r, 0); }
int64_t SendMessageTimeoutW(uint64_t w, uint32_t m, uint64_t wp, int64_t lp, uint32_t f, uint32_t ms, uint64_t *r) { return send_timeout(w, m, wp, lp, f, ms, r, 1); }

ubool_t SendNotifyMessageA(uint64_t w, uint32_t m, uint64_t wp, int64_t lp) { int64_t r; return send(w, m, wp, lp, 0, 0, 0, 0, &r); }
ubool_t SendNotifyMessageW(uint64_t w, uint32_t m, uint64_t wp, int64_t lp) { int64_t r; return send(w, m, wp, lp, 1, 0, 0, 0, &r); }

ubool_t InSendMessage(void) {
    ubool_t in;
    queue_t *q;

    uh_lock();
    q = queue_of(uh_tid());
    in = q && q->answering;
    uh_unlock();
    return in;
}

ubool_t ReplyMessage(int64_t result) {
    ubool_t in = 0;
    queue_t *q;

    uh_lock();
    q = queue_of(uh_tid());
    if (q && q->answering) {
        in = 1;
        if (!q->answering->done) {
            q->answering->result = result;
            q->answering->done = 1;
            if (q->answering->from) {
                uh_wake(q->answering->from->ev);
            }
        }
    }
    uh_unlock();
    return in;
}

/* ---- posting ----------------------------------------------------------------------------- */

static int post_to(queue_t *q, uint64_t wnd, uint32_t msg, uint64_t wp, int64_t lp) {
    post_t *p;

    if (points(msg)) {
        return 0;
    }
    if (q->posts >= POSTED_MAX) {
        uh_error(UERR_QUOTA);
        return 0;
    }
    p = uh_alloc(sizeof(*p));
    if (!p) {
        uh_error(UERR_NOT_ENOUGH_MEMORY);
        return 0;
    }
    p->m.wnd = wnd;
    p->m.msg = msg;
    p->m.wp = wp;
    p->m.lp = lp;
    p->m.time = uh_now();
    p->m.pt = q->last_pt;
    *q->post_end = p;
    q->post_end = &p->next;
    q->posts++;
    uh_wake(q->ev);
    return 1;
}

ubool_t PostThreadMessageW(uint32_t tid, uint32_t msg, uint64_t wp, int64_t lp) {
    queue_t *q;
    int ok;

    uh_lock();
    q = tid == uh_tid() ? my_queue() : queue_of(tid);
    ok = q ? post_to(q, 0, msg, wp, lp) : 0;
    uh_unlock();
    if (!q) {
        uh_error(UERR_NO_THREAD);
    }
    return ok;
}

ubool_t PostThreadMessageA(uint32_t tid, uint32_t msg, uint64_t wp, int64_t lp) { return PostThreadMessageW(tid, msg, wp, lp); }

ubool_t PostMessageW(uint64_t wnd, uint32_t msg, uint64_t wp, int64_t lp) {
    win_t *w;
    int ok;

    if (wnd == 0u) {
        return PostThreadMessageW(uh_tid(), msg, wp, lp);
    }
    if (wnd == HWND_BROADCAST) {
        uint64_t *l;
        uint32_t n = top_windows(&l);

        for (uint32_t i = 0; i < n; i++) {
            (void)PostMessageW(l[i], msg, wp, lp);
        }
        uh_free(l);
        return 1;
    }
    w = lock_win(wnd);
    if (!w) {
        return 0;
    }
    ok = w->q ? post_to(w->q, w->self, msg, wp, lp) : 1;   /* nobody reads the desktop's */
    uh_unlock();
    return ok;
}

ubool_t PostMessageA(uint64_t wnd, uint32_t msg, uint64_t wp, int64_t lp) {
    return PostMessageW(wnd, msg, msg == WM_CHAR || msg == WM_SYSCHAR ? to_wide((uint8_t)wp) : wp, lp);
}

void PostQuitMessage(int32_t code) {
    queue_t *q;

    uh_lock();
    q = my_queue();
    if (q) {
        q->quit = 1;
        q->quit_code = (uint64_t)(int64_t)code;
        uh_wake(q->ev);
    }
    uh_unlock();
}

/* ---- timers ------------------------------------------------------------------------------ */

uint64_t SetTimer(uint64_t wnd, uint64_t id, uint32_t ms, timerproc_t proc) {
    win_t *w = NULL;
    utimer_t *t;
    queue_t *q;

    if (wnd && !(w = lock_win(wnd))) {
        return 0;
    }
    if (!w) {
        uh_lock();
    }
    q = w ? w->q : my_queue();
    if (!q || q->tid != uh_tid()) {
        uh_unlock();
        uh_error(q ? UERR_OTHER_THREAD : UERR_NOT_ENOUGH_MEMORY);
        return 0;
    }
    for (t = q->timers; t && !(t->id == id && t->wnd == (w ? w->self : 0u)); t = t->next) {
    }
    if (!t) {
        t = uh_alloc(sizeof(*t));
        if (!t) {
            uh_unlock();
            uh_error(UERR_NOT_ENOUGH_MEMORY);
            return 0;
        }
        t->wnd = w ? w->self : 0u;
        t->id = w ? id : q->next_timer--;
        t->next = q->timers;
        q->timers = t;
    }
    t->period = ms < TIMER_MIN_MS ? TIMER_MIN_MS : ms > 0x7FFFFFFFu ? 0x7FFFFFFFu : ms;
    t->due = uh_now() + t->period;
    t->proc = proc;
    id = t->id;
    uh_unlock();
    return w && id == 0u ? 1u : id;
}

ubool_t KillTimer(uint64_t wnd, uint64_t id) {
    utimer_t **at, *t = NULL;
    queue_t *q;
    win_t *w;

    uh_lock();
    q = queue_of(uh_tid());
    w = wnd ? look(wnd) : NULL;
    if (q && (!wnd || w)) {
        for (at = &q->timers; *at && !((*at)->id == id && (*at)->wnd == (w ? w->self : 0u)); at = &(*at)->next) {
        }
        t = *at;
        if (t) {
            *at = t->next;
        }
    }
    uh_unlock();
    if (!t) {
        uh_error(UERR_INVALID_PARAMETER);
        return 0;
    }
    uh_free(t);
    return 1;
}

/* ---- taking messages --------------------------------------------------------------------- */

static int wanted(uint32_t msg, uint32_t lo, uint32_t hi) {
    return (lo == 0u && hi == 0u) || (msg >= lo && msg <= hi);
}

#define THREAD_ONLY ((uint64_t)(int64_t)-1)

static int for_window(uint64_t filter, uint64_t wnd) {
    const win_t *f, *w;

    if (filter == 0u) {
        return 1;
    }
    if (filter == THREAD_ONLY || (filter & 0xFFFFFFFFu) == 0xFFFFFFFFu) {
        return wnd == 0u;
    }
    f = look(filter);
    w = look(wnd);
    return f && w && is_child_of(w, f);
}

static win_t *to_paint(win_t *w, const queue_t *q, uint64_t filter) {
    for (; w; w = w->next) {
        win_t *c;

        if (!(w->style & WS_VISIBLE)) {
            continue;
        }
        if (w->q == q && w->dirty.right > w->dirty.left && w->dirty.bottom > w->dirty.top && for_window(filter, w->self)) {
            return w;
        }
        c = to_paint(w->child, q, filter);
        if (c) {
            return c;
        }
    }
    return NULL;
}

static int64_t point_lparam(upoint_t p) { return (int64_t)(((uint32_t)p.x & 0xFFFFu) | (uint32_t)p.y << 16); }

/* GetKeyState answers as of the last key the thread took, not as the keyboard is. */
static void key_taken(queue_t *q, const post_t *p) {
    static const uint8_t both[3] = {0x10, 0x11, 0x12};
    const uint32_t vk = (uint32_t)p->m.wp & 0xFFu;

    if (!p->key) {
        return;                  /* a program's own message moves no key */
    }
    for (uint32_t i = 0; i < 2u; i++) {
        uint32_t k = vk;

        if (i) {                 /* and the side of it */
            uint32_t right = (p->m.lp & 0x1000000) != 0 || (vk == 0x10u && ((p->m.lp >> 16) & 0xFF) == 0x36);

            if (vk < both[0] || vk > both[2]) {
                break;
            }
            k = 0xA0u + (vk - 0x10u) * 2u + right;
        }
        if (p->key < 0) {
            q->keys[k] &= 0x7Fu;
        } else {
            q->keys[k] = (uint8_t)((q->keys[k] & 0x80u) ? q->keys[k] : (q->keys[k] ^ 1u) | 0x80u);
        }
    }
    q->keys[0x14] = (uint8_t)((q->keys[0x14] & 0x80u) | (g_keys[0x14] & 1u));   /* the compositor's word */
    q->keys[0x90] = (uint8_t)((q->keys[0x90] & 0x80u) | (g_keys[0x90] & 1u));
}

/* The next message of this thread, in Windows' order: what was sent is answered first and
 * never seen; then what was posted, the end, a window to paint, a timer. `next` is how long
 * until the first timer, when there is nothing. 2 is one of the mouse's own. Called and left
 * with the lock held. */
static win_t *under(win_t *w, upoint_t *p);
static uint32_t mouse_keys(void);

/* Whom the mouse is for is settled when the message is taken: who has the capture then was
 * decided by the messages before it, which may not have been taken when it was posted. */
static void mouse_taken(const queue_t *q, post_t *p) {
    win_t *w = look(p->top), *held = q->capture ? look(q->capture) : NULL;
    upoint_t at;

    if (!w && !held) {
        return;
    }
    at = origin(held ? held : w, 1);
    at = (upoint_t){p->m.pt.x - at.x, p->m.pt.y - at.y};
    w = held ? held : under(w, &at);
    if (w->q == q) {
        const uint32_t what = held ? HIT_CLIENT : hit(w, at);

        p->m.wnd = w->self;
        p->m.msg = p->mouse;
        p->m.wp = p->mouse_wp;
        p->m.lp = point_lparam(at);
        if (what != HIT_CLIENT) {    /* it is told where, and the place is the screen's */
            p->m.msg = p->mouse - WM_MOUSEMOVE + WM_NCMOUSEMOVE;
            p->m.wp = what | (p->mouse_wp & 0xFFFF0000u);
            p->m.lp = point_lparam(p->m.pt);
        }
    }
}

#define TME_HOVER     0x00000001u
#define TME_LEAVE     0x00000002u
#define TME_NONCLIENT 0x00000010u
#define TME_QUERY     0x40000000u
#define TME_CANCEL    0x80000000u
#define TME_DEFAULT   0xFFFFFFFFu
#define REST_MS       400u
#define REST_PX       2

/* The pointer has rested where somebody asked to hear of it. */
static int rested(queue_t *q, umsg_t *m, uint64_t filter, uint32_t lo, uint32_t hi, int remove, uint32_t *next) {
    const win_t *w = (q->track_how & TME_HOVER) ? look(q->track) : NULL;
    const uint32_t gone = m->time - q->since;
    upoint_t o;

    if (!w || !wanted(WM_MOUSEHOVER, lo, hi) || !for_window(filter, w->self)) {
        return 0;
    }
    if (gone < q->rest) {
        *next = q->rest - gone < *next ? q->rest - gone : *next;
        return 0;
    }
    o = origin(w, 1);
    m->wnd = w->self;
    m->msg = WM_MOUSEHOVER;
    m->wp = mouse_keys();
    m->lp = point_lparam((upoint_t){q->last_pt.x - o.x, q->last_pt.y - o.y});
    if (remove) {
        q->track_how &= ~TME_HOVER;
        q->track = q->track_how & TME_LEAVE ? q->track : 0u;
    }
    return 1;
}

static int take(queue_t *q, umsg_t *m, uint64_t filter, uint32_t lo, uint32_t hi, int remove, uint32_t *next) {
    uint32_t now;
    post_t **at, *p;
    utimer_t *t, *first = NULL;
    win_t *w;
    int got;

    answer_sent(q);
    now = uh_now();
    *next = NO_WAIT_END;
    for (at = &q->post; (p = *at) != NULL; at = &p->next) {
        if (p->top) {
            mouse_taken(q, p);
        }
        if (wanted(p->m.msg, lo, hi) && for_window(filter, p->m.wnd)) {
            *m = p->m;
            if (remove) {
                key_taken(q, p);
                *at = p->next;
                if (q->post_end == &p->next) {
                    q->post_end = at;
                }
                q->posts--;
            }
            q->last_time = m->time;
            got = p->top && m->wnd ? 2 : 1;
            if (remove) {
                uh_free(p);
            }
            return got;
        }
    }
    m->wnd = 0;
    m->wp = 0;
    m->lp = 0;
    m->time = now;
    m->pt = q->last_pt;
    if (q->quit) {
        m->msg = WM_QUIT;
        m->wp = q->quit_code;
        q->quit = remove ? 0 : 1;
        return 1;
    }
    if (q->held.wnd && (!look(q->held.wnd) || g_rate <= 0)) {
        q->held.wnd = 0;
    }
    if (q->held.wnd && wanted(q->held.msg, lo, hi) && for_window(filter, q->held.wnd)) {
        if ((int32_t)(now - q->again) >= 0) {
            *m = q->held;
            m->time = now;
            m->pt = q->last_pt;
            q->again = remove ? now + 1000u / (uint32_t)g_rate : q->again;
            return 1;
        }
        *next = q->again - now;
    }
    if (rested(q, m, filter, lo, hi, remove, next)) {
        return 1;
    }
    if (wanted(WM_PAINT, lo, hi) && (w = to_paint(look(USER_DESKTOP)->child, q, filter)) != NULL) {
        m->wnd = w->self;
        m->msg = WM_PAINT;
        return 1;
    }
    for (t = q->timers; t; t = t->next) {
        if (wanted(WM_TIMER, lo, hi) && for_window(filter, t->wnd) && (!first || (int32_t)(t->due - first->due) < 0)) {
            first = t;
        }
    }
    if (first && (int32_t)(now - first->due) >= 0) {
        m->wnd = first->wnd;
        m->msg = WM_TIMER;
        m->wp = first->id;
        m->lp = (int64_t)(intptr_t)first->proc;
        if (remove) {
            first->due = now + first->period;
        }
        return 1;
    }
    if (first && first->due - now < *next) {
        *next = first->due - now;
    }
    return 0;
}

/* 0 or 1, and -1 for a window that is not one. */
static int32_t next_message(umsg_t *m, uint64_t wnd, uint32_t lo, uint32_t hi, int remove, int wait) {
    uint32_t next;
    queue_t *q;
    int got;

    if (!m) {
        uh_error(UERR_INVALID_PARAMETER);
        return -1;
    }
    uh_lock();
    q = my_queue();
    if (!q || (wnd && (wnd & 0xFFFFFFFFu) != 0xFFFFFFFFu && !look(wnd))) {
        uh_unlock();
        uh_error(q ? UERR_INVALID_WINDOW : UERR_NOT_ENOUGH_MEMORY);
        return -1;
    }
    while (!(got = take(q, m, wnd, lo, hi, remove, &next)) && wait) {
        uh_unlock();
        uh_idle();
        uh_wait(q->ev, next);
        uh_lock();
    }
    if (got) {
        q->last_at = m->pt;
        q->last_time = m->time;
    }
    got = got == 2 && !q->capture ? 2 : got != 0;
    uh_unlock();
    if (got == 2) {                  /* whoever it is over says what the pointer looks like there */
        const int outside = m->msg < WM_MOUSEMOVE;
        const uint32_t what = outside ? (uint32_t)m->wp & 0xFFFFu : HIT_CLIENT;
        const uint32_t as = outside ? m->msg - WM_NCMOUSEMOVE + WM_MOUSEMOVE : m->msg;

        (void)SendMessageW(m->wnd, WM_SETCURSOR, m->wnd, (int64_t)(what | (uint64_t)as << 16));
        got = 1;
    }
    return got;
}

typedef struct { upoint_t pt; uint64_t wnd; uint32_t hit; uint64_t extra; uint32_t data; } umousehook_t;   /* MOUSEHOOKSTRUCTEX */

static int of_mouse(uint32_t msg) { return (msg >= WM_MOUSEMOVE && msg <= WM_MOUSEHWHEEL) || (msg >= WM_NCMOUSEMOVE && msg <= 0xADu); }
static int of_keys(uint32_t msg) { return msg == WM_KEYDOWN || msg == WM_KEYUP || msg == WM_SYSKEYDOWN || msg == WM_SYSKEYUP; }

/* A key or the mouse that a hook does not let through is taken away and never seen. */
static int stopped(const umsg_t *m, int remove) {
    const int32_t code = remove ? 0 : 3;   /* HC_ACTION, HC_NOREMOVE */
    uint32_t next;
    umsg_t gone;
    queue_t *q;

    if (of_keys(m->msg)) {
        if (!uh_hook(WH_KEYBOARD, code, m->wp, m->lp)) {
            return 0;
        }
    } else if (of_mouse(m->msg)) {
        const umousehook_t h = {m->pt, m->wnd, m->msg < WM_MOUSEMOVE ? (uint32_t)m->wp & 0xFFFFu : HIT_CLIENT, 0, (uint32_t)m->wp & 0xFFFF0000u};

        if (!uh_hook(WH_MOUSE, code, m->msg, (int64_t)(intptr_t)&h)) {
            return 0;
        }
    } else {
        return 0;
    }
    if (!remove) {
        uh_lock();
        q = my_queue();
        if (q) {
            (void)take(q, &gone, m->wnd, m->msg, m->msg, 1, &next);
        }
        uh_unlock();
    }
    return 1;
}

static int32_t get_message(umsg_t *m, uint64_t wnd, uint32_t lo, uint32_t hi, int remove, int wait, int wide) {
    int32_t got;

    do {
        got = next_message(m, wnd, lo, hi, remove, wait);
    } while (got > 0 && stopped(m, remove));
    if (got > 0) {
        (void)uh_hook(WH_GETMESSAGE, 0, (uint64_t)remove, (int64_t)(intptr_t)m);
    }
    if (got > 0 && !wide && (m->msg == WM_CHAR || m->msg == WM_SYSCHAR)) {
        m->wp = to_ansi((wch)m->wp);
    }
    return got;
}

static ubool_t get_wait(umsg_t *m, uint64_t wnd, uint32_t lo, uint32_t hi, int wide) {
    int32_t r = get_message(m, wnd, lo, hi, 1, 1, wide);

    return r < 0 ? r : m->msg != WM_QUIT;
}

ubool_t GetMessageA(umsg_t *m, uint64_t w, uint32_t lo, uint32_t hi) { return get_wait(m, w, lo, hi, 0); }
ubool_t GetMessageW(umsg_t *m, uint64_t w, uint32_t lo, uint32_t hi) { return get_wait(m, w, lo, hi, 1); }
ubool_t PeekMessageA(umsg_t *m, uint64_t w, uint32_t lo, uint32_t hi, uint32_t f) { return get_message(m, w, lo, hi, (f & PM_REMOVE) != 0u, 0, 0) > 0; }
ubool_t PeekMessageW(umsg_t *m, uint64_t w, uint32_t lo, uint32_t hi, uint32_t f) { return get_message(m, w, lo, hi, (f & PM_REMOVE) != 0u, 0, 1) > 0; }

ubool_t WaitMessage(void) {
    umsg_t m;

    return next_message(&m, 0, 0, 0, 0, 1) > 0;
}

static int64_t dispatch(const umsg_t *m, int wide) {
    int known = 0;
    utimer_t *t;
    queue_t *q;
    int64_t r;
    win_t *w;

    if (!m) {
        return 0;
    }
    if (m->msg == WM_TIMER && m->lp) {
        timerproc_t proc = (timerproc_t)(intptr_t)m->lp;

        uh_lock();               /* only a procedure a timer was given: a posted number is not one */
        q = queue_of(uh_tid());
        for (t = q ? q->timers : NULL; t; t = t->next) {
            known |= t->proc == proc;
        }
        uh_unlock();
        if (known) {
            proc(m->wnd, WM_TIMER, m->wp, uh_now());
        }
        return 0;
    }
    if (!m->wnd) {
        return 0;
    }
    r = call_proc(m->wnd, m->msg, m->wp, m->lp, wide);
    if (m->msg == WM_PAINT) {
        /* One that did not ask BeginPaint would be told again for ever. */
        uh_lock();
        w = look(m->wnd);
        if (w && w->q == queue_of(uh_tid())) {
            w->dirty = (urect_t){0, 0, 0, 0};
            w->erase = 0;
        }
        uh_unlock();
    }
    return r;
}

int64_t DispatchMessageA(const umsg_t *m) { return dispatch(m, 0); }
int64_t DispatchMessageW(const umsg_t *m) { return dispatch(m, 1); }

/* What was posted last goes before the keys and the mouse that wait: in Windows those are
 * taken when nothing posted is left. Behind them, a letter typed in a hurry came after the
 * arrow or the Escape that followed it. Under the lock. */
static void before_input(queue_t *q) {
    post_t **at = &q->post, **last, *p;

    while (*at && !((*at)->m.msg >= WM_MOUSEMOVE && (*at)->m.msg <= WM_MOUSEHWHEEL) && (*at)->m.msg != WM_KEYDOWN &&
           (*at)->m.msg != WM_KEYUP && (*at)->m.msg != WM_SYSKEYDOWN && (*at)->m.msg != WM_SYSKEYUP) {
        at = &(*at)->next;
    }
    if (!*at || !(*at)->next) {
        return;
    }
    for (last = at; (*last)->next; last = &(*last)->next) {
    }
    p = *last;
    *last = NULL;
    q->post_end = last;
    p->next = *at;
    *at = p;
}

/* A key that makes a character posts it behind itself. */
ubool_t TranslateMessage(const umsg_t *m) {
    uint32_t held = 0;
    queue_t *q;
    uint16_t c;

    if (!m || m->msg < WM_KEYDOWN || m->msg > 0x105u) {
        return 0;
    }
    if (m->msg != WM_KEYDOWN && m->msg != WM_SYSKEYDOWN) {
        return 1;
    }
    uh_lock();
    q = my_queue();
    if (q) {
        held |= (q->keys[0x10] & 0x80u) ? CON_SHIFT : 0u;
        held |= (q->keys[0x11] & 0x80u) ? CON_LEFT_CTRL : 0u;
        c = con_char_of_key((uint16_t)m->wp, held, q->keys[0x14] & 1u);
        if (c && post_to(q, m->wnd, m->msg == WM_KEYDOWN ? WM_CHAR : WM_SYSCHAR, c, m->lp)) {
            before_input(q);
        }
    }
    uh_unlock();
    return 1;
}

/* The key as of the last message taken: down in the high bit, a lock's state in the low. */
int16_t GetKeyState(int32_t vk) {
    uint8_t k = 0;
    queue_t *q;

    uh_lock();
    q = queue_of(uh_tid());
    if (q && vk >= 0 && vk < 256) {
        k = q->keys[vk];
    }
    uh_unlock();
    return (int16_t)(((k & 0x80u) ? 0xFF80u : 0u) | (k & 1u));
}

static ubool_t keyboard_state(uint8_t *k, int set) {
    queue_t *q;

    if (!k) {
        uh_error(UERR_INVALID_PARAMETER);
        return 0;
    }
    uh_lock();
    q = my_queue();
    for (uint32_t i = 0; q && i < 256u; i++) {
        if (set) {
            q->keys[i] = k[i];
        } else {
            k[i] = q->keys[i];
        }
    }
    uh_unlock();
    return q != NULL;
}

ubool_t GetKeyboardState(uint8_t *k) { return keyboard_state(k, 0); }
ubool_t SetKeyboardState(uint8_t *k) { return keyboard_state(k, 1); }

int32_t GetMessageTime(void) {
    uint32_t t = 0;
    queue_t *q;

    uh_lock();
    q = queue_of(uh_tid());
    if (q) {
        t = q->last_time;
    }
    uh_unlock();
    return (int32_t)t;
}

/* ---- what has to be painted ---------------------------------------------------------------- */

static void add_dirty(win_t *w, const urect_t *r) {
    urect_t c = {0, 0, w->client.right - w->client.left, w->client.bottom - w->client.top};

    if (r) {
        c.left = r->left > c.left ? r->left : c.left;
        c.top = r->top > c.top ? r->top : c.top;
        c.right = r->right < c.right ? r->right : c.right;
        c.bottom = r->bottom < c.bottom ? r->bottom : c.bottom;
    }
    if (c.right <= c.left || c.bottom <= c.top) {
        return;
    }
    if (w->dirty.right > w->dirty.left) {
        c.left = c.left < w->dirty.left ? c.left : w->dirty.left;
        c.top = c.top < w->dirty.top ? c.top : w->dirty.top;
        c.right = c.right > w->dirty.right ? c.right : w->dirty.right;
        c.bottom = c.bottom > w->dirty.bottom ? c.bottom : w->dirty.bottom;
    }
    w->dirty = c;
    if (w->q) {
        uh_wake(w->q->ev);
    }
}

static void dirty_all(win_t *w) {
    const urect_t s = skin(w);

    add_dirty(w, NULL);
    w->erase = 1;
    w->frame = s.left != w->client.left || s.top != w->client.top || s.right != w->client.right || s.bottom != w->client.bottom;
    for (w = w->child; w; w = w->next) {
        dirty_all(w);
    }
}

static int apart(const urect_t *a, const urect_t *b) {
    return a->left >= b->right || b->left >= a->right || a->top >= b->bottom || b->top >= a->bottom;
}

/* A child was at `r`, and its parent's picture is to be drawn again there. */
static void uncover(const win_t *w, const urect_t *r) {
    win_t *p = w->parent;

    if (!p || p->self == USER_DESKTOP || !root_of(p)->on) {
        return;
    }
    add_dirty(p, r);
    p->erase = 1;
    for (win_t *c = p->child; c; c = c->next) {
        if (c != w && (c->style & WS_VISIBLE) && !apart(&c->r, r)) {
            dirty_all(c);
        }
    }
}

/* One rectangle stands for the region: what is repainted is never less, and can be more. */
ubool_t InvalidateRect(uint64_t wnd, const urect_t *r, ubool_t erase) {
    win_t *w = lock_win(wnd ? wnd : USER_DESKTOP);

    if (!w) {
        return 0;
    }
    if (!wnd) {
        for (w = w->child; w; w = w->next) {
            dirty_all(w);
        }
    } else if (w->parent) {
        add_dirty(w, r);
        w->erase |= erase != 0;
        for (win_t *c = (w->style & WS_CLIPCHILDREN) || !root_of(w)->on ? NULL : w->child; c; c = c->next) {
            if ((c->style & WS_VISIBLE) && (!r || !apart(&c->r, r))) {
                dirty_all(c);    /* it is about to be drawn over */
            }
        }
    }
    uh_unlock();
    return 1;
}

ubool_t ValidateRect(uint64_t wnd, const urect_t *r) {
    win_t *w = lock_win(wnd);

    if (!w) {
        return 0;
    }
    if (!r || (r->left <= w->dirty.left && r->top <= w->dirty.top && r->right >= w->dirty.right &&
               r->bottom >= w->dirty.bottom)) {
        w->dirty = (urect_t){0, 0, 0, 0};
        w->erase = 0;
    }
    uh_unlock();
    return 1;
}

ubool_t GetUpdateRect(uint64_t wnd, urect_t *r, ubool_t erase) {
    win_t *w = lock_win(wnd);
    ubool_t any, now;

    if (!w) {
        return 0;
    }
    any = w->dirty.right > w->dirty.left;
    now = any && erase && w->erase;
    if (now) {
        w->erase = 0;
    }
    if (r) {
        *r = w->dirty;
    }
    uh_unlock();
    if (now) {
        uint64_t dc = uh_dc(wnd, r);

        (void)SendMessageW(wnd, WM_ERASEBKGND, dc, 0);
        uh_dc_done(wnd, dc);
    }
    return any;
}

ubool_t UpdateWindow(uint64_t wnd) {
    win_t *w = lock_win(wnd);
    int due;

    if (!w) {
        return 0;
    }
    due = shown(w) && w->dirty.right > w->dirty.left;
    uh_unlock();
    if (due) {
        (void)SendMessageW(wnd, WM_PAINT, 0, 0);
    }
    return 1;
}

#define RDW_INVALIDATE  0x001u
#define RDW_ERASE       0x004u
#define RDW_VALIDATE    0x008u
#define RDW_ALLCHILDREN 0x080u
#define RDW_UPDATENOW   0x100u

ubool_t RedrawWindow(uint64_t wnd, const urect_t *r, uint64_t region, uint32_t flags) {
    (void)region;                /* there are no regions yet: the whole window is */
    if (flags & RDW_INVALIDATE) {
        if (!InvalidateRect(wnd, region ? NULL : r, (flags & RDW_ERASE) != 0u)) {
            return 0;
        }
        if (wnd && (flags & RDW_ALLCHILDREN)) {
            win_t *w = lock_win(wnd);

            if (w) {
                for (w = w->child; w; w = w->next) {
                    dirty_all(w);
                }
                uh_unlock();
            }
        }
    } else if (wnd && (flags & RDW_VALIDATE)) {
        (void)ValidateRect(wnd, r);
    }
    return wnd && (flags & RDW_UPDATENOW) ? UpdateWindow(wnd) : 1;
}

uint64_t BeginPaint(uint64_t wnd, upaint_t *ps) {
    win_t *w = ps ? lock_win(wnd) : NULL;
    int erase, frame;

    if (!w) {
        return 0;
    }
    *ps = (upaint_t){0};
    ps->paint = w->dirty;
    erase = w->erase;
    frame = w->frame;
    w->dirty = (urect_t){0, 0, 0, 0};
    w->erase = w->frame = 0;
    uh_unlock();
    if (frame) {
        (void)SendMessageW(wnd, WM_NCPAINT, 1, 0);
    }
    uh_caret(wnd, 0);
    ps->dc = uh_dc(wnd, &ps->paint);
    ps->erase = erase && !SendMessageW(wnd, WM_ERASEBKGND, ps->dc, 0);
    return ps->dc;
}

ubool_t EndPaint(uint64_t wnd, const upaint_t *ps) {
    if (ps) {
        uh_dc_done(wnd, ps->dc);
        uh_caret(wnd, 1);
    }
    return 1;
}

/* ---- on the screen ------------------------------------------------------------------------- */

/* A window of the desktop's that is shown has a surface, and no other has. Under the lock,
 * after anything that may change which it is, or its size. */
static int pops_up(const win_t *w, us_by_t *by) {
    const win_t *o = w->owner ? root_of(w->owner) : NULL;
    urect_t a = w->around, s;

    if (!o || !o->on || (!w->pops && !((w->style & WS_POPUP) && !(w->style & (WS_CAPTION | WS_THICKFRAME)) &&
                                     (w->ex & (WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW))))) {
        return 0;
    }
    if (!w->pops) {                  /* a program's own, a hint say: where it put it */
        a = (urect_t){w->r.left, w->r.top - 1, w->r.left + 1, w->r.top};
    }
    s = skin(o);
    *by = (us_by_t){a.left - s.left, a.top - s.top, a.right - a.left, a.bottom - a.top, w->pops == 2u};
    return 1;
}

void user_popup(uint64_t wnd, const urect_t *around, int right) {
    win_t *w = lock_win(wnd);

    if (w) {
        w->pops = right ? 2u : 1u;
        w->around = *around;
        uh_unlock();
    }
}

static void on_screen(win_t *w) {
    const uint32_t size = w->style & (WS_MINIMIZE | WS_MAXIMIZE);
    const urect_t s = skin(w);
    const int32_t cw = s.right - s.left, ch = s.bottom - s.top;
    us_by_t by;

    if (!w->parent || w->parent->self != USER_DESKTOP || !(w->style & WS_VISIBLE)) {
        us_free(w->on);
        w->on = NULL;
        return;
    }
    if (pops_up(w, &by)) {
        if (w->on && !us_stands(w->on, cw, ch, &by)) {
            us_free(w->on);
            w->on = NULL;
        }
        if (!w->on && (w->on = us_pop(w->self, cw, ch, root_of(w->owner)->on, &by)) != NULL) {
            dirty_all(w);            /* a new picture, with nothing in it */
        }
        return;
    }
    if (!w->on) {
        w->on = us_new(w->self, w->text, cw, ch, (w->style & WS_CAPTION) == WS_CAPTION, (w->style & WS_THICKFRAME) != 0u,
                       w->owner ? w->owner->on : NULL);
    } else if (!(size & WS_MINIMIZE)) {
        us_resize(w->on, cw, ch);
    }
    if (w->on) {
        us_state(w->on, (size & WS_MINIMIZE) ? US_MINIMIZED : size ? US_MAXIMIZED : US_NORMAL);
    }
}

static urect_t meet(urect_t a, urect_t b) {
    a.left = a.left > b.left ? a.left : b.left;
    a.top = a.top > b.top ? a.top : b.top;
    a.right = a.right < b.right ? a.right : b.right;
    a.bottom = a.bottom < b.bottom ? a.bottom : b.bottom;
    return a;
}

static urect_t moved(urect_t r, int32_t x, int32_t y) {
    return (urect_t){r.left + x, r.top + y, r.right + x, r.bottom + y};
}

int user_place(uint64_t wnd, uplace_t *p, int whole) {
    win_t *w, *up, *c;
    uint32_t n = 0;
    int32_t x = 0, y = 0;

    *p = (uplace_t){0};
    uh_lock();
    w = look(wnd);
    if (!w || !shown(w) || !root_of(w)->on) {
        uh_unlock();
        return 0;
    }
    for (c = w->child; c; c = c->next) {
        n++;
    }
    for (up = w; up->parent && up->parent->self != USER_DESKTOP; up = up->parent) {
        for (c = up->parent->child; c != up; c = c->next) {
            n++;
        }
    }
    p->hidden = n ? uh_alloc(n * sizeof(*p->hidden)) : NULL;
    if (n && !p->hidden) {
        uh_unlock();
        return 0;
    }
    /* Where the coordinates asked for begin, in those of its client area. */
    const upoint_t from = whole ? (upoint_t){w->r.left - w->client.left, w->r.top - w->client.top} : (upoint_t){0, 0};

    p->seen = moved(whole ? skin(w) : w->client, -w->client.left - from.x, -w->client.top - from.y);
    for (c = (w->style & WS_CLIPCHILDREN) ? w->child : NULL; c; c = c->next) {
        if (c->style & WS_VISIBLE) {
            p->hidden[p->n++] = moved(c->r, -from.x, -from.y);
        }
    }
    x = from.x;
    y = from.y;
    /* Up to the window of its own, whose client area the picture is. */
    for (up = w; up->parent && up->parent->self != USER_DESKTOP; up = up->parent) {
        x += up->client.left;
        y += up->client.top;
        p->seen = meet(p->seen, moved((urect_t){0, 0, up->parent->client.right - up->parent->client.left,
                                                up->parent->client.bottom - up->parent->client.top}, -x, -y));
        for (c = up->parent->child; c != up; c = c->next) {   /* what is over it */
            if ((c->style & WS_VISIBLE) && (up->style & WS_CLIPSIBLINGS)) {
                p->hidden[p->n++] = moved(c->r, -x, -y);
            }
        }
    }
    p->x = x + up->client.left - skin(up).left;   /* the picture begins where what is ours does */
    p->y = y + up->client.top - skin(up).top;
    p->canvas = us_canvas(up->on);
    uh_unlock();
    return p->canvas != NULL;
}

void user_drawn(uint64_t wnd, void *canvas, int keep) {
    win_t *w, *up;

    uh_lock();
    w = look(wnd);
    up = w ? root_of(w) : NULL;
    if (up && up->on) {
        canvas_t *now = us_canvas(up->on);

        if (now == canvas) {     /* a picture of another size is drawn again whole */
            const upoint_t at = origin(w, 1);
            const urect_t from = skin(up), s = moved(skin(w), at.x - w->client.left - from.left, at.y - w->client.top - from.top);

            us_touch(up->on, s.left, s.top, s.right, s.bottom);
        }
        canvas_put(now);
    }
    if (!keep) {
        canvas_put(canvas);
    }
    uh_unlock();
}

int user_bar(uint64_t wnd, int which, uscroll_t *b, int put) {
    win_t *w = lock_win(wnd);

    if (!w) {
        return 0;
    }
    *(put ? &w->bar[which] : b) = put ? *b : w->bar[which];
    uh_unlock();
    return 1;
}

uint32_t user_bars(uint64_t wnd, urect_t *client, urect_t bar[2]) {
    win_t *w = lock_win(wnd);
    uint32_t which;
    urect_t c;

    *client = bar[0] = bar[1] = (urect_t){0, 0, 0, 0};
    if (!w) {
        return 0;
    }
    c = *client = moved(w->client, -w->r.left, -w->r.top);
    which = bars_of(w);
    uh_unlock();
    bar[0] = (urect_t){c.left, c.bottom, c.right, c.bottom + BAR_W};
    bar[1] = (urect_t){c.right, c.top, c.right + BAR_W, c.bottom};
    return which;
}

uint64_t user_menu(uint64_t wnd, int which, int put, uint64_t h) {
    win_t *w = lock_win(wnd);
    uint64_t was;

    if (!w) {
        return 0;
    }
    was = w->menu[which];
    w->menu[which] = put ? h : was;
    uh_unlock();
    return was;
}

int user_bar_at(uint64_t wnd, urect_t *r) {
    win_t *w = lock_win(wnd);
    int there;

    if (!w) {
        return 0;
    }
    {
        const int32_t edge = (w->ex & WS_EX_CLIENTEDGE) ? 2 : 0;
        const urect_t s = moved(skin(w), -w->r.left, -w->r.top);

        there = w->bar_high != 0;
        r->left = s.left;
        r->right = s.right;
        r->bottom = w->client.top - w->r.top - edge;
        r->top = r->bottom - w->bar_high;
    }
    uh_unlock();
    return there;
}

int user_restyle(uint64_t wnd, uint32_t bits, uint32_t on) {
    win_t *w = lock_win(wnd);
    int other;

    if (!w) {
        return 0;
    }
    other = (w->style & bits) != on;
    w->style = (w->style & ~bits) | on;
    uh_unlock();
    return other;
}

upoint_t user_screen(void) {
    upoint_t p;

    uh_lock();
    p = g_size;
    uh_unlock();
    return p;
}

upoint_t user_cursor(void) {
    upoint_t p;

    uh_lock();
    p = g_cursor;
    uh_unlock();
    return p;
}

int user_key_held(int32_t vk) {
    int k;

    uh_lock();
    k = vk >= 0 && vk < 256 ? g_keys[vk] : 0;
    uh_unlock();
    return k;
}

void user_screen_size(int32_t w, int32_t h) {
    win_t *d = look(USER_DESKTOP);

    g_size = (upoint_t){w, h};
    uh_screen_size(w, h);
    if (d) {
        d->r = d->client = (urect_t){0, 0, w, h};
    }
}

/* For the window's own thread, before whatever else it does next. */
static void tell(uint64_t wnd, uint32_t what, uint64_t wp, int64_t lp) {
    win_t *w = look(wnd);
    sent_t *s = w && w->q ? uh_alloc(sizeof(*s)) : NULL, **at;

    if (!s) {
        return;
    }
    s->wnd = w->self;
    s->msg = what;
    s->wp = wp;
    s->lp = lp;
    s->refs = 1;
    s->screen = 1;
    for (at = &w->q->sent; *at; at = &(*at)->next) {
    }
    *at = s;
    uh_wake(w->q->ev);
}

void user_asked(uint64_t wnd, int32_t w, int32_t h, int maximized) {
    tell(wnd, SCREEN_ASKED, (uint64_t)maximized, (int64_t)((uint64_t)(uint32_t)h << 32 | (uint32_t)w));
}

void user_focus(uint64_t wnd, int on) {
    win_t *w = look(wnd);

    if (!on && w && w->q) {
        w->q->held.wnd = 0;
    }
    if (!on) {                   /* what goes up meanwhile is not heard */
        for (int i = 0; i < 256; i++) {
            g_keys[i] &= 1u;
        }
    }
    g_keyed = on ? wnd : 0u;
    tell(wnd, SCREEN_FOCUS, (uint64_t)on, 0);
}

void user_tell(uint64_t wnd, uint32_t msg, uint64_t wp, int64_t lp) {
    win_t *w = look(wnd);

    if (w && w->q) {
        (void)post_to(w->q, w->self, msg, wp, lp);
    }
}

void user_close(uint64_t wnd) {
    win_t *w = look(wnd);

    if (w && w->q && !(w->style & WS_DISABLED)) {
        (void)post_to(w->q, w->self, WM_SYSCOMMAND, 0xF060u, 0);
    }
}

/* The compositor had the last word on where it is: what it is told of the mouse adds up. */
void user_placed(uint64_t wnd, int32_t x, int32_t y) {
    win_t *w = look(wnd);

    if (w && w->owner) {
        const urect_t up = skin(root_of(w->owner)), now = skin(w);

        x += up.left - now.left;
        y += up.top - now.top;
        w->r = moved(w->r, x, y);
        w->client = moved(w->client, x, y);
    }
}

void user_shown(uint64_t wnd) {
    us_by_t by;

    for (uint32_t i = 0; i < SLOTS; i++) {
        win_t *w = g_win[i];

        if (w && !w->destroying && (w->style & WS_VISIBLE) && w->owner && root_of(w->owner)->self == wnd && pops_up(w, &by)) {
            on_screen(w);
        }
    }
}

void user_dismissed(uint64_t wnd) {
    win_t *w = look(wnd);

    if (w && w->q) {
        (void)post_to(w->q, w->self, WM_CANCELMODE, 0, 0);
    }
}

void user_locks(int caps, int num) {
    g_keys[0x14] = (uint8_t)((g_keys[0x14] & 0x80u) | (caps ? 1u : 0u));
    g_keys[0x90] = (uint8_t)((g_keys[0x90] & 0x80u) | (num ? 1u : 0u));
}

void user_repeat(int32_t rate, int32_t delay) {
    g_rate = rate > 1000 ? 1000 : rate;
    g_delay = delay < 0 ? 0 : delay;
}

static void screen_told(const sent_t *s) {
    win_t *w = lock_win(s->wnd);
    uint32_t flags = SWP_NOZORDER | SWP_NOACTIVATE;
    urect_t r;
    int iconic;

    if (!w) {
        return;
    }
    iconic = (w->style & WS_MINIMIZE) != 0u;
    if (s->msg == SCREEN_FOCUS) {
        uh_unlock();
        if (!s->wp) {
            uh_menu_end(0);
            (void)set_active(0);     /* first: a program keeps then what had the focus, to give it back */
            (void)SetFocus(0);
            uh_lock();           /* and down is nothing any more */
            w = look(s->wnd);
            for (int i = 0; w && i < 256; i++) {
                w->q->keys[i] &= 1u;
            }
            uh_unlock();
            return;
        }
        if (iconic) {            /* nothing else says that it is back */
            (void)ShowWindow(s->wnd, 9 /* SW_RESTORE */);
        }
        (void)set_active(s->wnd);
        return;
    }
    if (!iconic) {
        const int32_t cw = (int32_t)(uint32_t)s->lp, ch = (int32_t)(s->lp >> 32);

        r = s->wp || !(w->style & WS_MAXIMIZE) ? w->r : w->normal;
        if (cw && ch) {          /* of what this program draws; the frame is round that */
            r.right = r.left + cw + w->deco.left + w->deco.right;
            r.bottom = r.top + ch + w->deco.top + w->deco.bottom;
        }
        if (s->wp && !(w->style & WS_MAXIMIZE)) {
            w->normal = w->r;
        }
        if ((s->wp != 0u) != ((w->style & WS_MAXIMIZE) != 0u)) {
            flags |= SWP_FRAMECHANGED;
            w->style ^= WS_MAXIMIZE;
        }
        uh_unlock();
        (void)SetWindowPos(s->wnd, 0, r.left, r.top, r.right - r.left, r.bottom - r.top, flags);
    } else {
        uh_unlock();
    }
    uh_lock();
    w = look(s->wnd);
    if (w && w->on) {
        us_agree(w->on);
    }
    uh_unlock();
}

/* ---- the mouse and the keyboard ---------------------------------------------------------- */

/* The window the pointer is over, down from `w`, whose client area `p` is in and is left in
 * the one answered's. A window that is disabled lets what is under it have it: its parent. */
static win_t *under(win_t *w, upoint_t *p) {
    win_t *c;

    for (c = w->child; c; c = c->next) {
        if ((c->style & WS_VISIBLE) && !(c->style & WS_DISABLED) && !c->through && p->x >= c->r.left && p->x < c->r.right &&
            p->y >= c->r.top && p->y < c->r.bottom) {
            p->x -= c->client.left;
            p->y -= c->client.top;
            return under(c, p);
        }
    }
    return w;
}

/* Windows asks a label with WM_NCHITTEST each time; the thread that hears the mouse cannot. */
void user_through(uint64_t wnd, int on) {
    win_t *w = lock_win(wnd);

    if (w) {
        w->through = on != 0;
        uh_unlock();
    }
}

uint16_t user_wide(char c) { return to_wide((uint8_t)c); }
char user_ansi(uint16_t c) { return (char)to_ansi(c); }

/* Whom a mouse message is for, and where in it. */
static win_t *mouse_for(upoint_t *p) {
    win_t *w = look(g_under), *held;
    upoint_t at;

    if (!w || !w->q) {
        return NULL;
    }
    held = w->q->capture ? look(w->q->capture) : NULL;
    if (held) {
        at = origin(held, 1);
        *p = (upoint_t){g_cursor.x - at.x, g_cursor.y - at.y};
        return held;
    }
    at = origin(w, 1);
    *p = (upoint_t){g_cursor.x - at.x, g_cursor.y - at.y};
    return (w->style & WS_DISABLED) ? NULL : under(w, p);
}

/* What a mouse message says is held: the buttons, and Shift and Ctrl. */
static uint32_t mouse_keys(void) {
    return g_buttons | ((g_keys[0x10] & 0x80u) ? 4u : 0u) | ((g_keys[0x11] & 0x80u) ? 8u : 0u);
}

static void post_mouse(const win_t *w, uint32_t msg, uint64_t wp, upoint_t p) {
    queue_t *q = w->q;
    post_t **end = q->post_end;

    if (post_to(q, w->self, msg, wp, point_lparam(p))) {
        (*end)->top = g_under;
        (*end)->mouse = msg;
        (*end)->mouse_wp = wp;
    }
}

/* Whoever follows the pointer hears that it is no longer in there, once; `w` is who it is for now. */
static void followed(const win_t *w, upoint_t p) {
    const int inside = w && hit(w, p) == HIT_CLIENT;

    for (queue_t *q = g_queues; q; q = q->next) {
        const int32_t dx = g_cursor.x - q->rests.x, dy = g_cursor.y - q->rests.y;

        if (!q->track) {
            continue;
        }
        if (!w || w->self != q->track || inside == ((q->track_how & TME_NONCLIENT) != 0u)) {
            const uint64_t who = q->track;
            const uint32_t how = q->track_how;

            q->track = 0;
            if (how & TME_LEAVE) {
                (void)post_to(q, who, (how & TME_NONCLIENT) ? WM_MOUSELEAVE - 1u : WM_MOUSELEAVE, 0, 0);
            }
        } else if (dx > REST_PX || dx < -REST_PX || dy > REST_PX || dy < -REST_PX) {
            q->rests = g_cursor;
            q->since = uh_now();
        }
    }
}

void user_pointer(uint64_t wnd, int32_t x, int32_t y) {
    post_t *last, **at;
    upoint_t p;
    win_t *w = wnd ? look(wnd) : NULL;

    g_under = wnd;
    g_input_at = uh_now();
    if (!w || !w->q) {
        followed(NULL, g_cursor);
        return;
    }
    g_cursor = w->q->last_pt = (upoint_t){skin(w).left + x, skin(w).top + y};
    w = mouse_for(&p);
    followed(w, p);
    if (!w) {
        return;
    }
    w->q->last_pt = g_cursor;
    for (last = NULL, at = &w->q->post; *at; at = &(*at)->next) {
        last = *at;
    }
    if (last && last->m.msg == WM_MOUSEMOVE && last->m.wnd == w->self) {   /* only where it is now counts */
        last->m.wp = last->mouse_wp = mouse_keys();
        last->m.lp = point_lparam(p);
        last->m.pt = g_cursor;
        last->m.time = uh_now();
        last->top = g_under;
        return;
    }
    post_mouse(w, WM_MOUSEMOVE, mouse_keys(), p);
}

void user_button(uint32_t code, int down) {
    static const struct { uint32_t vk, mk, msg, extra; } b[5] = {
        {1, 1, WM_LBUTTONDOWN, 0}, {2, 2, WM_LBUTTONDOWN + 3u, 0}, {4, 0x10, WM_LBUTTONDOWN + 6u, 0},
        {5, 0x20, 0x20Bu, 0x10000u}, {6, 0x40, 0x20Bu, 0x20000u}};
    static struct { uint64_t wnd; uint32_t i, time; upoint_t at; } was;
    const uint32_t i = code - 0x110u;   /* left, right, middle and the two at the side */
    uint32_t msg, now = uh_now();
    upoint_t p;
    win_t *w;

    if (i >= 5u) {
        return;
    }
    g_input_at = now;
    g_buttons = down ? g_buttons | b[i].mk : g_buttons & ~b[i].mk;
    g_keys[b[i].vk] = (uint8_t)((g_keys[b[i].vk] & 1u) | (down ? 0x80u : 0u));
    w = mouse_for(&p);
    if (!w) {
        return;
    }
    w->q->keys[b[i].vk] = g_keys[b[i].vk];
    msg = b[i].msg + (down ? 0u : 1u);
    if (down) {
        int32_t dx = g_cursor.x - was.at.x, dy = g_cursor.y - was.at.y;

        if (was.wnd == w->self && was.i == i && now - was.time <= g_double && dx > -3 && dx < 3 && dy > -3 && dy < 3) {
            msg += w->cls && (w->cls->c.style & CS_DBLCLKS) ? 2u : 0u;
            was.wnd = 0;         /* a third is a first again */
        } else {
            was.wnd = w->self;
            was.i = i;
            was.time = now;
            was.at = g_cursor;
        }
    }
    post_mouse(w, msg, mouse_keys() | b[i].extra, p);
}

void user_wheel(int32_t delta, int sideways) {
    upoint_t p;
    win_t *w = mouse_for(&p);

    g_input_at = uh_now();
    if (w && delta) {
        (void)post_to(w->q, w->self, sideways ? WM_MOUSEHWHEEL : WM_MOUSEWHEEL,
                      mouse_keys() | (((uint32_t)(sideways ? -delta : delta) & 0xFFFFu) << 16), point_lparam(g_cursor));
    }
}

/* Linux's number of a key is the scan code of a PC's first 88, by design; the others are
 * those with E0 in front. What a key is called is the en-US keyboard's, as everywhere here. */
static uint32_t key_of(uint32_t code, uint32_t *scan, int num) {
    static const uint8_t vk[89] = {
        0, 0x1B, '1', '2', '3', '4', '5', '6', '7', '8', '9', '0', 0xBD, 0xBB, 8, 9, 'Q', 'W', 'E', 'R', 'T', 'Y', 'U',
        'I', 'O', 'P', 0xDB, 0xDD, 13, 0x11, 'A', 'S', 'D', 'F', 'G', 'H', 'J', 'K', 'L', 0xBA, 0xDE, 0xC0, 0x10, 0xDC,
        'Z', 'X', 'C', 'V', 'B', 'N', 'M', 0xBC, 0xBE, 0xBF, 0x10, 0x6A, 0x12, 0x20, 0x14, 0x70, 0x71, 0x72, 0x73, 0x74,
        0x75, 0x76, 0x77, 0x78, 0x79, 0x90, 0x91, 0x24, 0x26, 0x21, 0x6D, 0x25, 0x0C, 0x27, 0x6B, 0x23, 0x28, 0x22,
        0x2D, 0x2E, 0, 0, 0xE2, 0x7A, 0x7B};
    static const uint8_t pad[13] = {0x67, 0x68, 0x69, 0x6D, 0x64, 0x65, 0x66, 0x6B, 0x61, 0x62, 0x63, 0x60, 0x6E};
    static const struct { uint8_t code, scan, vk; } far[] = {
        {96, 0x1C, 13}, {97, 0x1D, 0x11}, {98, 0x35, 0x6F}, {99, 0x37, 0x2C}, {100, 0x38, 0x12}, {102, 0x47, 0x24},
        {103, 0x48, 0x26}, {104, 0x49, 0x21}, {105, 0x4B, 0x25}, {106, 0x4D, 0x27}, {107, 0x4F, 0x23}, {108, 0x50, 0x28},
        {109, 0x51, 0x22}, {110, 0x52, 0x2D}, {111, 0x53, 0x2E}, {119, 0x45, 0x13}, {125, 0x5B, 0x5B}, {126, 0x5C, 0x5C},
        {127, 0x5D, 0x5D}};

    if (code < 89u) {
        *scan = code;
        return num && code >= 71u && code <= 83u ? pad[code - 71u] : vk[code];
    }
    for (size_t i = 0; i < sizeof(far) / sizeof(far[0]); i++) {
        if (far[i].code == code) {
            *scan = far[i].scan | 0x100u;
            return far[i].vk;
        }
    }
    return 0;
}

void user_key(uint32_t code, int down) {
    uint32_t scan = 0, vk = key_of(code, &scan, g_keys[0x90] & 1u), msg;
    const win_t *w = look(g_keyed);
    queue_t *q = w ? w->q : NULL;
    int alt, sys, before;
    uint64_t lp, to;

    if (!vk) {
        return;
    }
    g_input_at = uh_now();
    before = (g_keys[vk] & 0x80u) != 0u;
    g_keys[vk] = (uint8_t)((g_keys[vk] & 1u) | (down ? 0x80u : 0u));
    to = q ? (q->focus ? q->focus : q->active) : 0u;
    if (!to) {
        return;
    }
    alt = (g_keys[0x12] & 0x80u) != 0u;
    sys = (alt && !(g_keys[0x11] & 0x80u)) || vk == 0x12u || vk == 0x79u || !q->focus;   /* F10 is for the menu, as Alt is */
    msg = (down ? WM_KEYDOWN : WM_KEYUP) + (sys ? 4u : 0u);
    lp = 1u | (uint64_t)scan << 16 | (alt ? 1ull << 29 : 0u) | (before ? 1ull << 30 : 0u) | (down ? 0u : 1ull << 31);
    if (post_to(q, to, msg, vk, (int64_t)lp)) {
        post_t *p = q->post;

        while (p->next) {
            p = p->next;
        }
        p->key = down ? 1 : -1;
    }
    if (down && g_rate > 0) {
        q->held = (umsg_t){.wnd = to, .msg = msg, .wp = vk, .lp = (int64_t)(lp | 1ull << 30)};
        q->again = uh_now() + (uint32_t)g_delay;
    } else if (!down && q->held.wp == vk) {
        q->held.wnd = 0;
    }
}

/* ---- making a window ------------------------------------------------------------------------ */

/* The client area the procedure leaves of `r`, in the same coordinates. */
static urect_t ask_client(uint64_t wnd, urect_t r) {
    unccalc_t p = {{r, r, r}, NULL};
    win_t *w = lock_win(wnd);

    if (w) {                     /* one that does not leave it to DefWindowProc has no frame */
        w->deco = (urect_t){0, 0, 0, 0};
        uh_unlock();
    }
    (void)SendMessageW(wnd, WM_NCCALCSIZE, 0, (int64_t)(intptr_t)&p);
    r = p.r[0];
    r.right = r.right < r.left ? r.left : r.right;
    r.bottom = r.bottom < r.top ? r.top : r.bottom;
    return r;
}

typedef struct { upoint_t reserved, max_size, max_pos, min_track, max_track; } uminmax_t;

static void min_max(const win_t *w, uminmax_t *m) {
    urect_t by;

    frame_of(w->style, w->ex, 0, &by);
    *m = (uminmax_t){.max_size = {g_size.x + by.left + by.right, g_size.y + by.left + by.bottom},
                     .max_pos = {-by.left, -by.left},
                     .min_track = {(w->style & WS_CAPTION) == WS_CAPTION ? 136 : 2 * by.left, by.top + by.bottom},
                     .max_track = {g_size.x + 12, g_size.y + 12}};
}

static int32_t clamp(int32_t v, int32_t lo, int32_t hi) {
    v = v > hi ? hi : v;
    return v < lo ? lo : v;
}

static int64_t size_lparam(const urect_t *c) {
    return (int64_t)(((uint32_t)(c->right - c->left) & 0xFFFFu) | ((uint32_t)(c->bottom - c->top) << 16));
}

static int64_t move_lparam(const urect_t *c) {
    return (int64_t)(((uint32_t)c->left & 0xFFFFu) | ((uint32_t)c->top << 16));
}

/* WM_SIZE and WM_MOVE of a window as it is: after making a child, at the first showing of
 * any other, and out of DefWindowProc whenever one or the other changed. */
static void tell_place(uint64_t wnd, int size, int move) {
    win_t *w = lock_win(wnd);
    uint64_t how;
    urect_t c;

    if (!w) {
        return;
    }
    c = w->client;
    how = (w->style & WS_MINIMIZE) ? 1u : (w->style & WS_MAXIMIZE) ? 2u : 0u;
    w->need_size = 0;
    uh_unlock();
    if (size) {
        (void)SendMessageW(wnd, WM_SIZE, how, size_lparam(&c));
    }
    if (move) {
        (void)SendMessageW(wnd, WM_MOVE, 0, move_lparam(&c));
    }
}

/* A window's menus go with it. Not under the lock: they have it themselves. */
static void drop_menus(uint64_t wnd) {
    for (int k = 0; k < 2; k++) {
        const uint64_t h = user_menu(wnd, k, 1, 0);

        if (h) {
            uh_menu_gone(h);
        }
    }
}

/* With what is still under it, and nobody left naming it. */
static void free_win(win_t *w) {
    uint32_t i = (uint32_t)w->self & 0xFFFFu;

    while (w->child) {
        free_win(w->child);
    }
    for (uint32_t k = FIRST_SLOT; k < SLOTS; k++) {
        if (g_win[k] && g_win[k]->owner == w) {
            g_win[k]->owner = NULL;
        }
    }
    us_free(w->on);
    uh_props_gone(w->self);
    if (w->style & WS_VISIBLE) {
        uncover(w, &w->r);
    }
    unlink_win(w);
    g_win[i] = NULL;
    if (w->cls) {
        w->cls->windows--;
    }
    uh_free(w->text);
    uh_free(w);
}

static win_t *new_win(uint32_t extra) {
    win_t *w = uh_alloc(sizeof(*w) + extra);

    /* A slot is taken again as late as possible, and its handle is then another. */
    for (uint32_t n = 0; w && n < SLOTS - FIRST_SLOT; n++) {
        uint32_t i = g_next_slot;

        g_next_slot = i + 1u < SLOTS ? i + 1u : FIRST_SLOT;
        if (!g_win[i]) {
            g_gen[i] = (uint16_t)(g_gen[i] % 0x7FFEu + 1u);
            w->self = ((uint64_t)g_gen[i] << 16) | i;
            w->extra_len = extra;
            w->bar[0].max = w->bar[1].max = 100;
            w->bar[0].held = w->bar[1].held = 0xFFu;
            g_win[i] = w;
            return w;
        }
    }
    uh_free(w);
    return NULL;
}

ubool_t user_start(void) {
    win_t *d;

    uh_lock();
    d = new_win(0);
    if (d) {
        d->style = WS_VISIBLE | WS_POPUP | WS_CLIPSIBLINGS;
        d->r = d->client = (urect_t){0, 0, g_size.x, g_size.y};
        d->proc = DefWindowProcW;
        d->wide = 1;
    }
    uh_unlock();
    return d && d->self == USER_DESKTOP;
}

static void place_new(ucreate_t *c, int free_place) {
    if (c->x == CW_USEDEFAULT) {
        c->x = c->y = 0;
        if (free_place) {
            c->x = c->y = 26 * (g_cascade++ % 8);
        }
    }
    if (c->cx == CW_USEDEFAULT) {
        c->cx = c->cy = 0;
        if (free_place) {
            c->cx = g_size.x * 3 / 4;
            c->cy = g_size.y * 3 / 4;
        }
    } else if (c->cy == CW_USEDEFAULT) {
        c->cy = 0;
    }
    c->cx = c->cx < 0 ? 0 : c->cx;
    c->cy = c->cy < 0 ? 0 : c->cy;
}

/* One that was refused before it was told that it is there. */
static uint64_t never_was(uint64_t wnd) {
    win_t *w;

    drop_menus(wnd);
    uh_lock();
    if ((w = look(wnd)) != NULL) {
        free_win(w);
    }
    uh_unlock();
    return 0;
}

typedef struct { ucreate_t *c; uint64_t after; } ucbtcreate_t;   /* CBT_CREATEWND */

static uint64_t create_window(ucreate_t *c, int wide) {
    win_t *w, *parent = NULL, *owner = NULL;
    uint64_t bar = 0, bar_of = 0;
    ucbtcreate_t cbt = {c, 0};
    int wide_cls = 0;
    uint32_t err = 0, style = c->style;
    uminmax_t mm;
    uint64_t wnd;
    queue_t *q;
    urect_t r;
    cls_t *k;

    if (!(style & WS_CHILD) && c->parent != HWND_MESSAGE) {
        (void)us_start();
    }
    /* Its class and where it belongs, under the lock; nothing of it exists until both are good. */
    place_new(c, !(style & (WS_CHILD | WS_POPUP)));
    uh_lock();
    q = my_queue();
    k = class_find(class_atom(c->cls, wide, 0), c->instance);
    if (c->parent == HWND_MESSAGE) {
        parent = NULL;
    } else if (c->parent) {
        parent = look(c->parent);
        err = parent ? 0 : UERR_INVALID_WINDOW;
    } else if ((style & (WS_CHILD | WS_POPUP)) == WS_CHILD) {
        err = UERR_TLW_WITH_CHILD;
    }
    if (!k) {
        err = UERR_NO_CLASS;
    }
    w = q && !err ? new_win((uint32_t)k->c.wnd_extra) : NULL;
    if (!w) {
        uh_unlock();
        uh_error(err ? err : UERR_NOT_ENOUGH_MEMORY);
        return 0;
    }
    if (!(style & WS_CHILD)) {
        owner = parent && parent->parent ? root_of(parent) : NULL;
        parent = c->parent == HWND_MESSAGE ? NULL : look(USER_DESKTOP);
        style |= WS_CLIPSIBLINGS;
        if (!(style & WS_POPUP)) {
            style |= WS_CAPTION;
        }
    }
    if ((style & (WS_THICKFRAME | WS_DLGFRAME)) || (c->ex & WS_EX_DLGMODALFRAME)) {
        c->ex |= (style & WS_CHILD) ? 0u : WS_EX_WINDOWEDGE;
    }
    w->parent = parent;
    w->owner = owner;
    w->cls = k;
    k->windows++;
    w->q = q;
    w->proc = k->c.proc;
    w->wide = k->wide;
    wide_cls = k->wide;
    bar_of = k->c.instance;
    w->instance = c->instance;
    w->id = (style & WS_CHILD) ? c->menu : 0u;
    w->style = style & ~WS_VISIBLE;
    w->ex = c->ex;
    w->menu[0] = (style & WS_CHILD) ? 0u : c->menu;
    bar = (style & WS_CHILD) || c->menu ? 0u : k->menu;
    w->need_size = 1;
    w->r = w->client = (urect_t){c->x, c->y, c->x + c->cx, c->y + c->cy};
    if (parent) {                /* a window goes on top, a child under those made before it */
        link_win(w, (style & WS_CHILD) ? 1u : 0u);
    }
    wnd = w->self;
    min_max(w, &mm);
    uh_unlock();
    if (bar) {                       /* its class has one for all of them */
        c->menu = uh_menu_load(bar_of, bar, wide_cls);
        (void)user_menu(wnd, 0, 1, c->menu);
    }

    if (uh_hook(WH_CBT, HCBT_CREATEWND, wnd, (int64_t)(intptr_t)&cbt)) {
        return never_was(wnd);
    }
    /* From here its procedure is asked, in Windows' order, and may destroy it at any of these. */
    if ((style & WS_THICKFRAME) || !(style & (WS_POPUP | WS_CHILD))) {
        (void)SendMessageW(wnd, WM_GETMINMAXINFO, 0, (int64_t)(intptr_t)&mm);
        c->cx = clamp(c->cx, mm.min_track.x, mm.max_track.x);
        c->cy = clamp(c->cy, mm.min_track.y, mm.max_track.y);
    }
    r = (urect_t){c->x, c->y, c->x + c->cx, c->y + c->cy};
    uh_lock();
    if ((w = look(wnd)) != NULL) {
        w->r = w->client = w->normal = r;
    }
    uh_unlock();
    if (!w || !call_sent(wnd, WM_NCCREATE, 0, (int64_t)(intptr_t)c, wide, 1)) {
        return never_was(wnd);
    }
    r = ask_client(wnd, r);
    uh_lock();
    if ((w = look(wnd)) != NULL) {
        w->client = r;
    }
    uh_unlock();
    if (!w) {
        return 0;
    }
    if (call_sent(wnd, WM_CREATE, 0, (int64_t)(intptr_t)c, wide, 1) == -1) {
        (void)DestroyWindow(wnd);
        return 0;
    }
    if (!user_is_window(wnd)) {
        return 0;                /* it destroyed itself in WM_CREATE */
    }
    /* A top-level window hears where it is when it is shown; a child at once, and its parent of it. */
    if (style & WS_CHILD) {
        tell_place(wnd, 1, 1);
        if (!(c->ex & WS_EX_NOPARENTNOTIFY)) {
            (void)SendMessageW(c->parent, WM_PARENTNOTIFY, WM_CREATE | (c->menu << 16), (int64_t)wnd);
        }
    }
    if (style & WS_VISIBLE) {
        (void)ShowWindow(wnd, (style & WS_MAXIMIZE) ? 3 : (style & WS_MINIMIZE) ? 2 : 5);
    }
    return user_is_window(wnd) ? wnd : 0u;
}

uint64_t CreateWindowExA(uint32_t ex, const char *cls, const char *name, uint32_t style, int32_t x, int32_t y,
                         int32_t w, int32_t h, uint64_t parent, uint64_t menu, uint64_t inst, void *param) {
    ucreate_t c = {param, inst, menu, parent, h, w, y, x, style, name, cls, ex};

    return create_window(&c, 0);
}

uint64_t CreateWindowExW(uint32_t ex, const wch *cls, const wch *name, uint32_t style, int32_t x, int32_t y,
                         int32_t w, int32_t h, uint64_t parent, uint64_t menu, uint64_t inst, void *param) {
    ucreate_t c = {param, inst, menu, parent, h, w, y, x, style, name, cls, ex};

    return create_window(&c, 1);
}

/* ---- and destroying it ------------------------------------------------------------------- */

/* WM_DESTROY goes down the tree, the window before its children. */
static void tell_destroy(uint64_t wnd) {
    uint64_t next;
    win_t *w;

    (void)SendMessageW(wnd, WM_DESTROY, 0, 0);
    for (;;) {
        uh_lock();
        w = look(wnd);
        for (w = w ? w->child : NULL; w && w->destroying; w = w->next) {
        }
        next = w ? w->self : 0u;
        if (w) {
            w->destroying = 1;
        }
        uh_unlock();
        if (!next) {
            return;
        }
        tell_destroy(next);
    }
}

/* Then each is taken away, the children before their parent, and hears WM_NCDESTROY last. */
static void take_away(uint64_t wnd) {
    utimer_t **at, *t;
    post_t **pat, *p;
    uint64_t child;
    queue_t *q;
    win_t *w;

    for (;;) {
        uh_lock();
        w = look(wnd);
        child = w && w->child ? w->child->self : 0u;
        uh_unlock();
        if (!child) {
            break;
        }
        take_away(child);
    }
    uh_clip_leaves(wnd, 1);
    uh_caret_gone(wnd);
    (void)SendMessageW(wnd, WM_NCDESTROY, 0, 0);
    drop_menus(wnd);
    uh_lock();
    w = look(wnd);
    if (w) {
        q = w->q;
        for (at = &q->timers; (t = *at) != NULL;) {
            if (t->wnd == w->self) {
                *at = t->next;
                uh_free(t);
            } else {
                at = &t->next;
            }
        }
        for (pat = &q->post; (p = *pat) != NULL;) {   /* nobody is left to read them */
            if (p->m.wnd == w->self) {
                *pat = p->next;
                q->posts--;
                uh_free(p);
            } else {
                pat = &p->next;
            }
        }
        q->post_end = pat;
        q->focus = q->focus == w->self ? 0u : q->focus;
        q->active = q->active == w->self ? 0u : q->active;
        q->capture = q->capture == w->self ? 0u : q->capture;
        q->track = q->track == w->self ? 0u : q->track;
        free_win(w);
    }
    uh_unlock();
}

ubool_t DestroyWindow(uint64_t wnd) {
    uint64_t owned, parent = 0, id = 0;
    win_t *w = lock_win(wnd);
    int visible;

    if (!w) {
        return 0;
    }
    if (!w->q || w->q->tid != uh_tid()) {
        uh_unlock();
        uh_error(w->q ? UERR_OTHER_THREAD : 5u);   /* the desktop is nobody's to destroy */
        return 0;
    }
    wnd = w->self;
    uh_unlock();
    if (uh_hook(WH_CBT, HCBT_DESTROYWND, wnd, 0) || !(w = lock_win(wnd))) {
        return 0;
    }
    w->destroying = 1;
    visible = (w->style & WS_VISIBLE) != 0u;
    if ((w->style & WS_CHILD) && w->parent && !(w->ex & WS_EX_NOPARENTNOTIFY)) {
        parent = w->parent->self;
        id = w->id;
    }
    uh_unlock();
    if (parent) {
        (void)SendMessageW(parent, WM_PARENTNOTIFY, WM_DESTROY | (id << 16), (int64_t)wnd);
    }
    if (visible) {
        (void)SetWindowPos(wnd, 0, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_HIDEWINDOW);
    }
    for (;;) {                   /* the windows it owns go with it */
        uh_lock();
        owned = 0;
        for (uint32_t i = FIRST_SLOT; i < SLOTS && !owned; i++) {
            if (g_win[i] && g_win[i]->owner && g_win[i]->owner->self == wnd) {
                if (g_win[i]->q && g_win[i]->q->tid == uh_tid() && !g_win[i]->destroying) {
                    owned = g_win[i]->self;
                } else {
                    g_win[i]->owner = NULL;
                }
            }
        }
        uh_unlock();
        if (!owned) {
            break;
        }
        (void)DestroyWindow(owned);
    }
    if (!user_is_window(wnd)) {
        return 1;
    }
    tell_destroy(wnd);
    take_away(wnd);
    return 1;
}

/* The windows go without a word, as Windows has it: the thread that would hear is ending,
 * under the loader's lock. */
void user_thread_gone(void) {
    queue_t *q, **at;
    sent_t *s;
    post_t *p;
    utimer_t *t;

    uh_clip_thread_gone();
    uh_lock();
    uh_hooks_gone(uh_tid());
    q = queue_of(uh_tid());
    if (!q) {
        uh_unlock();
        return;
    }
    for (uint32_t i = FIRST_SLOT; i < SLOTS; i++) {
        if (g_win[i] && g_win[i]->q == q) {
            const uint64_t wnd = g_win[i]->self;

            uh_unlock();             /* nobody but this thread can take it away */
            drop_menus(wnd);
            uh_clip_leaves(wnd, 0);
            uh_lock();
        }
    }
    for (uint32_t i = FIRST_SLOT; i < SLOTS; i++) {
        if (g_win[i] && g_win[i]->q == q) {
            free_win(g_win[i]);
        }
    }
    for (at = &g_queues; *at != q; at = &(*at)->next) {
    }
    *at = q->next;
    while ((s = q->sent) != NULL) {   /* whoever waits for an answer gets none, and goes on */
        q->sent = s->next;
        s->done = 1;
        if (s->from) {
            uh_wake(s->from->ev);
        }
        sent_put(s);
    }
    while ((p = q->post) != NULL) {
        q->post = p->next;
        uh_free(p);
    }
    while ((t = q->timers) != NULL) {
        q->timers = t->next;
        uh_free(t);
    }
    uh_event_close(q->ev);
    uh_free(q);
    uh_unlock();
}

/* ---- who is in front --------------------------------------------------------------------- */

typedef struct { ubool_t mouse; uint64_t active; } ucbtactive_t;   /* CBTACTIVATESTRUCT */

static uint64_t set_active(uint64_t wnd) {
    uint64_t was = 0;
    queue_t *q;
    win_t *w;

    uh_lock();
    q = my_queue();
    w = wnd ? look(wnd) : NULL;
    if (!q || (wnd && (!w || w->q != q)) || q->active == wnd) {
        was = q ? q->active : 0u;
        uh_unlock();
        return was;
    }
    was = q->active;
    uh_unlock();
    if (wnd && uh_hook(WH_CBT, HCBT_ACTIVATE, wnd, (int64_t)(intptr_t)&(const ucbtactive_t){0, was})) {
        return 0;
    }
    uh_lock();
    q->active = !wnd || look(wnd) ? wnd : q->active;
    uh_unlock();
    if (was && user_is_window(was)) {
        (void)SendMessageW(was, WM_NCACTIVATE, 0, (int64_t)wnd);
        (void)SendMessageW(was, WM_ACTIVATE, 0, (int64_t)wnd);
    }
    if (wnd) {
        (void)SendMessageW(wnd, WM_NCACTIVATE, 1, (int64_t)was);
        (void)SendMessageW(wnd, WM_ACTIVATE, 1, (int64_t)was);
    }
    return was;
}

uint64_t SetActiveWindow(uint64_t wnd) {
    if (wnd && !IsWindow(wnd)) {
        return 0;
    }
    return set_active(wnd);
}

uint64_t SetFocus(uint64_t wnd) {
    uint64_t was, top = 0;
    queue_t *q;
    win_t *w = NULL;

    if (wnd && !(w = lock_win(wnd))) {
        return 0;
    }
    if (!w) {
        uh_lock();
    }
    q = my_queue();
    was = q ? q->focus : 0u;
    if (w) {
        for (win_t *up = w; up && up->parent; up = up->parent) {
            if (up->style & (WS_DISABLED | WS_MINIMIZE)) {
                uh_unlock();
                return 0;
            }
        }
        wnd = w->self;
        top = root_of(w)->self;
        if (w->q != q) {
            uh_unlock();
            uh_error(UERR_INVALID_PARAMETER);
            return 0;
        }
    }
    uh_unlock();
    if (was == wnd) {
        return was;
    }
    if (wnd && uh_hook(WH_CBT, HCBT_SETFOCUS, wnd, (int64_t)was)) {
        return 0;
    }
    if (top) {
        (void)set_active(top);
    }
    uh_lock();
    was = q->focus;
    if (was != wnd) {
        q->focus = wnd;
    }
    uh_unlock();
    if (was == wnd) {
        return was;              /* WM_ACTIVATE put it there */
    }
    if (was && user_is_window(was)) {
        (void)SendMessageW(was, WM_KILLFOCUS, wnd, 0);
    }
    if (wnd) {
        (void)SendMessageW(wnd, WM_SETFOCUS, was, 0);
    }
    return was;
}

static uint64_t of_queue(size_t at) {
    uint64_t v = 0;
    queue_t *q;

    uh_lock();
    q = queue_of(uh_tid());
    if (q) {
        v = *(const uint64_t *)(const void *)((const uint8_t *)q + at);
    }
    uh_unlock();
    return v;
}

uint64_t GetFocus(void) { return of_queue(offsetof(queue_t, focus)); }
uint64_t GetActiveWindow(void) { return of_queue(offsetof(queue_t, active)); }
uint64_t GetCapture(void) { return of_queue(offsetof(queue_t, capture)); }

/* This process's own window in front; what other programs have is not known here. */
uint64_t GetForegroundWindow(void) {
    uint64_t v = of_queue(offsetof(queue_t, active));

    uh_lock();
    for (queue_t *q = g_queues; q && !v; q = q->next) {
        v = q->active;
    }
    uh_unlock();
    return v;
}

ubool_t SetForegroundWindow(uint64_t wnd) {
    if (!IsWindow(wnd)) {
        return 0;
    }
    (void)set_active(wnd);
    return 1;
}

ubool_t BringWindowToTop(uint64_t wnd) { return SetWindowPos(wnd, 0, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE); }

static uint64_t set_capture(uint64_t wnd) {
    uint64_t was = 0;
    queue_t *q;

    uh_lock();
    q = my_queue();
    if (q) {
        was = q->capture;
        q->capture = wnd;
    }
    uh_unlock();
    if (was && was != wnd && user_is_window(was)) {
        (void)SendMessageW(was, WM_CAPTURECHANGED, 0, (int64_t)wnd);
    }
    return was;
}

uint64_t SetCapture(uint64_t wnd) { return IsWindow(wnd) ? set_capture(wnd) : 0u; }
ubool_t ReleaseCapture(void) { (void)set_capture(0); return 1; }

ubool_t EnableWindow(uint64_t wnd, ubool_t on) {
    win_t *w = lock_win(wnd);
    uint64_t focus;
    ubool_t was;

    if (!w) {
        return 0;
    }
    was = (w->style & WS_DISABLED) != 0u;
    w->style = on ? w->style & ~WS_DISABLED : w->style | WS_DISABLED;
    focus = w->q ? w->q->focus : 0u;
    wnd = w->self;
    uh_unlock();
    if (was != !on) {
        if (!on) {
            (void)SendMessageW(wnd, WM_CANCELMODE, 0, 0);
            if (focus == wnd) {
                (void)SetFocus(0);
            }
        }
        (void)SendMessageW(wnd, WM_ENABLE, on != 0, 0);
    }
    return was;
}

ubool_t IsWindowEnabled(uint64_t wnd) {
    win_t *w = lock_win(wnd);
    ubool_t on;

    if (!w) {
        return 0;
    }
    on = !(w->style & WS_DISABLED);
    uh_unlock();
    return on;
}

/* ---- where it is ------------------------------------------------------------------------- */

static int same_rect(const urect_t *a, const urect_t *b) {
    return a->left == b->left && a->top == b->top && a->right == b->right && a->bottom == b->bottom;
}

ubool_t SetWindowPos(uint64_t wnd, uint64_t after, int32_t x, int32_t y, int32_t cx, int32_t cy, uint32_t flags) {
    win_t *w = lock_win(wnd);
    urect_t was, was_client, r, c;
    uwinpos_t p;
    int visible, child;

    if (!w) {
        return 0;
    }
    if (!w->parent && w->self == USER_DESKTOP) {
        uh_unlock();
        uh_error(UERR_INVALID_WINDOW);
        return 0;
    }
    wnd = w->self;
    r = w->r;
    visible = (w->style & WS_VISIBLE) != 0u;
    uh_unlock();

    /* What is asked, which the procedure may change before it is done. */
    p = (uwinpos_t){wnd, after, x, y, cx < 0 ? 0 : cx, cy < 0 ? 0 : cy, flags};
    if (visible) {
        p.flags &= ~SWP_SHOWWINDOW;
    } else {
        p.flags &= ~SWP_HIDEWINDOW;
    }
    if (flags & SWP_NOMOVE) {
        p.x = r.left;
        p.y = r.top;
    }
    if (flags & SWP_NOSIZE) {
        p.cx = r.right - r.left;
        p.cy = r.bottom - r.top;
    }
    if (!(flags & SWP_NOSENDCHANGING)) {
        (void)SendMessageW(wnd, WM_WINDOWPOSCHANGING, 0, (int64_t)(intptr_t)&p);
    }
    r = (urect_t){p.x, p.y, p.x + p.cx, p.y + p.cy};
    w = lock_win(wnd);
    if (!w) {
        return 0;
    }
    /* What really changes: a window that only moves takes its client area along, unasked. */
    was = w->r;
    was_client = w->client;
    c = was_client;
    if (r.right - r.left == was.right - was.left && r.bottom - r.top == was.bottom - was.top) {
        p.flags |= SWP_NOSIZE;
        c = (urect_t){was_client.left + r.left - was.left, was_client.top + r.top - was.top,
                      was_client.right + r.left - was.left, was_client.bottom + r.top - was.top};
    } else {
        p.flags &= ~SWP_NOSIZE;
    }
    if (r.left == was.left && r.top == was.top) {
        p.flags |= SWP_NOMOVE;
    } else {
        p.flags &= ~SWP_NOMOVE;
    }
    uh_unlock();
    if (!(p.flags & SWP_NOSIZE) || (p.flags & SWP_FRAMECHANGED)) {
        c = ask_client(wnd, r);
    }
    w = lock_win(wnd);
    if (!w) {
        return 0;
    }
    /* Done, all at once; what follows only tells of it. */
    w->r = r;
    w->client = c;
    if (!(w->style & (WS_MINIMIZE | WS_MAXIMIZE))) {
        w->normal = r;
    }
    if (!(p.flags & SWP_NOZORDER) && w->parent) {
        if (p.after == (uint64_t)(int64_t)-1) {
            w->ex |= WS_EX_TOPMOST;
        } else if (p.after == (uint64_t)(int64_t)-2 || p.after == 1u) {
            w->ex &= ~WS_EX_TOPMOST;
        }
        unlink_win(w);
        link_win(w, p.after);
    }
    if (p.flags & SWP_SHOWWINDOW) {
        w->style |= WS_VISIBLE;
    } else if (p.flags & SWP_HIDEWINDOW) {
        w->style &= ~WS_VISIBLE;
    }
    if (!(p.flags & SWP_NOREDRAW) &&
        ((p.flags & (SWP_SHOWWINDOW | SWP_FRAMECHANGED)) || !(p.flags & SWP_NOSIZE)) && (w->style & WS_VISIBLE)) {
        dirty_all(w);
    }
    if (!(p.flags & SWP_NOREDRAW) && (!same_rect(&r, &was) || !(p.flags & SWP_NOZORDER) || (p.flags & SWP_HIDEWINDOW)) &&
        w->parent && w->parent->self != USER_DESKTOP && root_of(w)->on) {
        uncover(w, &was);
        if (w->style & WS_VISIBLE) {
            dirty_all(w);
        }
    }
    on_screen(w);
    child = (w->style & WS_CHILD) != 0u;
    uh_unlock();
    if (c.right - c.left == was_client.right - was_client.left && c.bottom - c.top == was_client.bottom - was_client.top) {
        p.flags |= SWP_NOCLIENTSIZE;
    }
    if (c.left == was_client.left && c.top == was_client.top) {
        p.flags |= SWP_NOCLIENTMOVE;
    }
    if (!(p.flags & (SWP_NOACTIVATE | SWP_HIDEWINDOW)) && !child) {
        (void)set_active(wnd);
    }
    if (!same_rect(&r, &was) || (p.flags & (SWP_SHOWWINDOW | SWP_HIDEWINDOW | SWP_FRAMECHANGED)) ||
        !(p.flags & SWP_NOZORDER)) {
        (void)SendMessageW(wnd, WM_WINDOWPOSCHANGED, 0, (int64_t)(intptr_t)&p);
    }
    return 1;
}

ubool_t MoveWindow(uint64_t wnd, int32_t x, int32_t y, int32_t w, int32_t h, ubool_t repaint) {
    return SetWindowPos(wnd, 0, x, y, w, h, SWP_NOZORDER | SWP_NOACTIVATE | (repaint ? 0u : SWP_NOREDRAW));
}

#define SW_HIDE            0
#define SW_SHOWMINIMIZED   2
#define SW_MAXIMIZE        3
#define SW_SHOWNOACTIVATE  4
#define SW_MINIMIZE        6
#define SW_SHOWMINNOACTIVE 7
#define SW_SHOWNA          8
#define SW_RESTORE         9
#define SW_FORCEMINIMIZE   11

/* "Was it visible", which is what it answers. */
ubool_t ShowWindow(uint64_t wnd, int32_t cmd) {
    uint32_t flags = SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER, want;
    win_t *w = lock_win(wnd);
    int first, was, child, hooked;
    uminmax_t mm;
    urect_t to;

    if (!w) {
        return 0;
    }
    wnd = w->self;
    was = (w->style & WS_VISIBLE) != 0u;
    child = (w->style & WS_CHILD) != 0u;
    first = w->need_size;
    want = w->style & (WS_MINIMIZE | WS_MAXIMIZE);
    if (cmd == SW_SHOWMINIMIZED || cmd == SW_MINIMIZE || cmd == SW_SHOWMINNOACTIVE || cmd == SW_FORCEMINIMIZE) {
        want = WS_MINIMIZE;
    } else if (cmd == SW_MAXIMIZE) {
        want = WS_MAXIMIZE;
    } else if (cmd == 1 || cmd == SW_SHOWNOACTIVATE || cmd == SW_RESTORE) {
        want = 0;
    }
    to = w->normal;
    min_max(w, &mm);
    hooked = want != (w->style & (WS_MINIMIZE | WS_MAXIMIZE));
    uh_unlock();
    if (hooked && uh_hook(WH_CBT, HCBT_MINMAX, wnd, cmd)) {
        return was;
    }
    if (cmd == SW_HIDE) {
        if (!was) {
            return 0;
        }
        (void)SendMessageW(wnd, WM_SHOWWINDOW, 0, 0);
        (void)SetWindowPos(wnd, 0, 0, 0, 0, 0, flags | SWP_NOACTIVATE | SWP_HIDEWINDOW);
        uh_lock();
        w = look(wnd);
        was = w && w->q && w->q->active == wnd;
        uh_unlock();
        if (was) {
            (void)set_active(0);
        }
        return 1;
    }
    if (want == WS_MAXIMIZE) {
        (void)SendMessageW(wnd, WM_GETMINMAXINFO, 0, (int64_t)(intptr_t)&mm);
        to = (urect_t){mm.max_pos.x, mm.max_pos.y, mm.max_pos.x + mm.max_size.x, mm.max_pos.y + mm.max_size.y};
    } else if (want == WS_MINIMIZE) {
        to = (urect_t){-32000, -32000, -32000 + 160, -32000 + 28};   /* where Windows keeps one */
    }
    w = lock_win(wnd);
    if (!w) {
        return was;
    }
    if (want != (w->style & (WS_MINIMIZE | WS_MAXIMIZE)) || (want && first)) {
        w->style = (w->style & ~(WS_MINIMIZE | WS_MAXIMIZE)) | want;
        flags = (flags & ~(SWP_NOMOVE | SWP_NOSIZE)) | SWP_FRAMECHANGED;
    } else if (was) {
        uh_unlock();
        return 1;
    }
    uh_unlock();
    if (!was) {
        (void)SendMessageW(wnd, WM_SHOWWINDOW, 1, 0);
        flags |= SWP_SHOWWINDOW;
    }
    if (child || cmd == SW_SHOWNOACTIVATE || cmd == SW_SHOWMINNOACTIVE || cmd == SW_SHOWNA || cmd == SW_MINIMIZE ||
        want == WS_MINIMIZE) {
        flags |= SWP_NOACTIVATE;
    }
    (void)SetWindowPos(wnd, 0, to.left, to.top, to.right - to.left, to.bottom - to.top, flags);
    if (first && !child) {
        tell_place(wnd, 1, 1);
    }
    return was;
}

ubool_t CloseWindow(uint64_t wnd) { return IsWindow(wnd) ? ((void)ShowWindow(wnd, SW_MINIMIZE), 1) : 0; }

/* A rectangle of the screen out of the tree: the whole window, or its client area at 0,0. */
static ubool_t get_rect(uint64_t wnd, urect_t *r, int client) {
    win_t *w = r ? lock_win(wnd) : NULL;
    upoint_t o;

    if (!w) {
        return 0;
    }
    if (client) {
        *r = (urect_t){0, 0, w->client.right - w->client.left, w->client.bottom - w->client.top};
    } else {
        o = origin(w, 0);
        *r = (urect_t){o.x, o.y, o.x + w->r.right - w->r.left, o.y + w->r.bottom - w->r.top};
    }
    uh_unlock();
    return 1;
}

ubool_t GetWindowRect(uint64_t wnd, urect_t *r) { return get_rect(wnd, r, 0); }
ubool_t GetClientRect(uint64_t wnd, urect_t *r) { return get_rect(wnd, r, 1); }

int32_t MapWindowPoints(uint64_t from, uint64_t to, upoint_t *p, uint32_t n) {
    upoint_t a, b;
    win_t *f, *t;

    uh_lock();
    f = look(from ? from : USER_DESKTOP);
    t = look(to ? to : USER_DESKTOP);
    a = origin(f, 1);
    b = origin(t, 1);
    uh_unlock();
    if (!f || !t) {
        uh_error(UERR_INVALID_WINDOW);
        return 0;
    }
    for (uint32_t i = 0; i < n; i++) {
        p[i].x += a.x - b.x;
        p[i].y += a.y - b.y;
    }
    return (int32_t)(((uint32_t)(a.x - b.x) & 0xFFFFu) | ((uint32_t)(a.y - b.y) << 16));
}

ubool_t ClientToScreen(uint64_t wnd, upoint_t *p) { return p && IsWindow(wnd) ? ((void)MapWindowPoints(wnd, 0, p, 1), 1) : 0; }
ubool_t ScreenToClient(uint64_t wnd, upoint_t *p) { return p && IsWindow(wnd) ? ((void)MapWindowPoints(0, wnd, p, 1), 1) : 0; }

ubool_t IsWindowVisible(uint64_t wnd) {
    win_t *w = lock_win(wnd);
    ubool_t yes;

    if (!w) {
        return 0;
    }
    yes = shown(w);
    uh_unlock();
    return yes;
}

static ubool_t has_style(uint64_t wnd, uint32_t bit) {
    win_t *w = lock_win(wnd);
    ubool_t yes;

    if (!w) {
        return 0;
    }
    yes = (w->style & bit) != 0u;
    uh_unlock();
    return yes;
}

ubool_t IsZoomed(uint64_t wnd) { return has_style(wnd, WS_MAXIMIZE); }
ubool_t IsIconic(uint64_t wnd) { return has_style(wnd, WS_MINIMIZE); }

/* ---- who is who -------------------------------------------------------------------------- */

static uint64_t self_of(const win_t *w) { return w ? w->self : 0u; }

/* GW_HWNDFIRST, LAST, NEXT, PREV, OWNER, CHILD. */
uint64_t GetWindow(uint64_t wnd, uint32_t cmd) {
    win_t *w = lock_win(wnd), *s, *got = NULL;

    if (!w) {
        return 0;
    }
    s = w->parent ? w->parent->child : NULL;
    switch (cmd) {
    case 0: got = s; break;
    case 1: case 3:
        for (; s && (cmd == 3u ? s != w : 1); s = s->next) {
            got = s;
        }
        break;
    case 2: got = w->next; break;
    case 4: got = w->owner; break;
    case 5: got = w->child; break;
    default: break;
    }
    wnd = self_of(got);
    uh_unlock();
    if (cmd > 6u) {
        uh_error(1441u);         /* ERROR_INVALID_GW_COMMAND */
    }
    return wnd;
}

uint64_t GetParent(uint64_t wnd) {
    win_t *w = lock_win(wnd);

    if (!w) {
        return 0;
    }
    wnd = (w->style & WS_CHILD) ? self_of(w->parent) : (w->style & WS_POPUP) ? self_of(w->owner) : 0u;
    uh_unlock();
    return wnd;
}

/* GA_PARENT, GA_ROOT, GA_ROOTOWNER. */
uint64_t GetAncestor(uint64_t wnd, uint32_t flags) {
    win_t *w = lock_win(wnd);

    if (!w) {
        return 0;
    }
    if (w->self == USER_DESKTOP) {
        w = NULL;
    } else if (flags == 1u) {
        w = w->parent;
    } else {
        w = root_of(w);
        while (flags == 3u && w && w->owner) {
            w = root_of(w->owner);
        }
    }
    wnd = self_of(w);
    uh_unlock();
    return wnd;
}

uint64_t SetParent(uint64_t wnd, uint64_t parent) {
    win_t *w = lock_win(wnd), *p, *up;
    uint64_t was;
    int visible;

    if (!w) {
        return 0;
    }
    p = look(parent ? parent : USER_DESKTOP);
    for (up = p; up && up != w; up = up->parent) {
    }
    if (!p || up || !w->parent) {   /* not under itself, and the desktop under nobody */
        uh_unlock();
        uh_error(p ? UERR_INVALID_PARAMETER : UERR_INVALID_WINDOW);
        return 0;
    }
    was = w->parent->self;
    visible = (w->style & WS_VISIBLE) != 0u;
    unlink_win(w);
    w->parent = p;
    link_win(w, 0);
    on_screen(w);
    uh_unlock();
    if (visible) {
        (void)InvalidateRect(wnd, NULL, 1);
    }
    return was;
}

ubool_t IsChild(uint64_t parent, uint64_t wnd) {
    win_t *p, *w;
    ubool_t yes;

    uh_lock();
    p = look(parent);
    w = look(wnd);
    yes = p && w && p != w && (w->style & WS_CHILD) && is_child_of(w, p);
    uh_unlock();
    return yes;
}

uint32_t GetWindowThreadProcessId(uint64_t wnd, uint32_t *pid) {
    win_t *w = lock_win(wnd);
    uint32_t tid;

    if (!w) {
        if (pid) {
            *pid = 0;
        }
        return 0;
    }
    tid = w->q ? w->q->tid : 0u;
    uh_unlock();
    if (pid) {
        *pid = uh_pid();
    }
    return tid;
}

static uint32_t count_down(const win_t *w) {
    uint32_t n = 0;

    for (; w; w = w->next) {
        n += 1u + count_down(w->child);
    }
    return n;
}

static uint32_t list_down(const win_t *w, uint64_t *l, uint32_t k) {
    for (; w; w = w->next) {
        l[k] = w->self;
        k = list_down(w->child, l, k + 1u);
    }
    return k;
}

/* Over a list taken first: the program may destroy what it is shown. */
ubool_t EnumChildWindows(uint64_t parent, enumproc_t fn, int64_t lp) {
    win_t *w = lock_win(parent ? parent : USER_DESKTOP);
    ubool_t go = 1;
    uint64_t *l;
    uint32_t n;

    if (!w) {
        return 0;
    }
    n = count_down(w->child);
    l = uh_alloc(((size_t)n + 1u) * sizeof(*l));
    if (l) {
        (void)list_down(w->child, l, 0);
    }
    uh_unlock();
    for (uint32_t i = 0; l && go && i < n; i++) {
        go = !user_is_window(l[i]) || fn(l[i], lp);
    }
    uh_free(l);
    return 1;
}

static ubool_t enum_top(enumproc_t fn, int64_t lp, uint32_t tid) {
    uint64_t *l;
    uint32_t n = top_windows(&l);
    ubool_t go = 1;

    for (uint32_t i = 0; go && i < n; i++) {
        uint32_t of = tid ? GetWindowThreadProcessId(l[i], NULL) : 0u;

        go = of != tid || !user_is_window(l[i]) || fn(l[i], lp);
    }
    uh_free(l);
    return go;
}

ubool_t EnumWindows(enumproc_t fn, int64_t lp) { return enum_top(fn, lp, 0); }
ubool_t EnumThreadWindows(uint32_t tid, enumproc_t fn, int64_t lp) { return enum_top(fn, lp, tid); }

static uint64_t find_window(uint64_t parent, uint64_t after, const void *cls, const void *name, int wide) {
    wch *title = copy_text(name, wide);
    uint64_t got = 0;
    uint16_t atom;
    win_t *p, *w;

    uh_lock();
    atom = cls ? class_atom(cls, wide, 0) : 0u;
    p = look(parent ? parent : USER_DESKTOP);
    w = p ? p->child : NULL;
    for (; after && w && w->self != after; w = w->next) {
    }
    w = after && w ? w->next : w;
    for (; w && !got && (!cls || atom); w = w->next) {
        static const wch none[1] = {0};

        if ((!cls || (w->cls && w->cls->atom == atom)) && (!title || same_name(w->text ? w->text : none, title))) {
            got = w->self;
        }
    }
    uh_unlock();
    uh_free(title);
    return got;
}

uint64_t FindWindowA(const char *c, const char *n) { return find_window(0, 0, c, n, 0); }
uint64_t FindWindowW(const wch *c, const wch *n) { return find_window(0, 0, c, n, 1); }
uint64_t FindWindowExA(uint64_t p, uint64_t a, const char *c, const char *n) { return find_window(p, a, c, n, 0); }
uint64_t FindWindowExW(uint64_t p, uint64_t a, const wch *c, const wch *n) { return find_window(p, a, c, n, 1); }

uint64_t GetDlgItem(uint64_t wnd, int32_t id) {
    win_t *w = lock_win(wnd);

    if (!w) {
        return 0;
    }
    for (w = w->child; w && (int32_t)w->id != id; w = w->next) {
    }
    wnd = self_of(w);
    uh_unlock();
    if (!wnd) {
        uh_error(1421u);         /* ERROR_CONTROL_ID_NOT_FOUND */
    }
    return wnd;
}

int32_t GetDlgCtrlID(uint64_t wnd) {
    win_t *w = lock_win(wnd);
    int32_t id;

    if (!w) {
        return 0;
    }
    id = (int32_t)w->id;
    uh_unlock();
    return id;
}

/* ---- text -------------------------------------------------------------------------------- */

static int32_t put_text(const wch *s, uint32_t n, void *out, int32_t cap, int wide) {
    if (!out || cap <= 0) {
        return 0;
    }
    n = n > (uint32_t)cap - 1u ? (uint32_t)cap - 1u : n;
    for (uint32_t i = 0; i <= n; i++) {
        wch c = i < n ? s[i] : 0u;

        if (wide) {
            ((wch *)out)[i] = c;
        } else {
            ((char *)out)[i] = (char)to_ansi(c);
        }
    }
    return (int32_t)n;
}

int32_t GetClassNameW(uint64_t wnd, wch *out, int32_t cap) {
    wch number[7] = {'#'};
    win_t *w = lock_win(wnd);
    const wch *s = number;
    uint32_t v;
    int32_t n;

    if (!w) {
        return 0;
    }
    if (w->cls && w->cls->atom >= ATOM_FIRST && w->cls->atom - ATOM_FIRST < ATOMS) {
        s = g_atoms[w->cls->atom - ATOM_FIRST];
    } else {                     /* a number's; the desktop's has no class here */
        v = w->cls ? w->cls->atom : 32769u;
        for (uint32_t k = v > 9999u ? 5u : v > 999u ? 4u : v > 99u ? 3u : v > 9u ? 2u : 1u; k > 0u; k--, v /= 10u) {
            number[k] = (wch)('0' + v % 10u);
        }
    }
    n = put_text(s, wlen(s), out, cap, 1);
    uh_unlock();
    if (!n) {
        uh_error(UERR_INSUFFICIENT_BUFFER);
    }
    return n;
}

int32_t GetClassNameA(uint64_t wnd, char *out, int32_t cap) {
    wch w[NAME_MAX_W + 1u];
    int32_t n = GetClassNameW(wnd, w, (int32_t)NAME_MAX_W + 1);

    return n ? put_text(w, (uint32_t)n, out, cap, 0) : 0;
}

ubool_t SetWindowTextA(uint64_t wnd, const char *s) { return IsWindow(wnd) && SendMessageA(wnd, WM_SETTEXT, 0, (int64_t)(intptr_t)s) != 0; }
ubool_t SetWindowTextW(uint64_t wnd, const wch *s) { return IsWindow(wnd) && SendMessageW(wnd, WM_SETTEXT, 0, (int64_t)(intptr_t)s) != 0; }

static int32_t window_text(uint64_t wnd, void *out, int32_t cap, int wide) {
    if (!out || cap <= 0 || !IsWindow(wnd)) {
        return 0;
    }
    if (wide) {
        ((wch *)out)[0] = 0;
    } else {
        ((char *)out)[0] = 0;
    }
    return (int32_t)send_message(wnd, WM_GETTEXT, (uint64_t)cap, (int64_t)(intptr_t)out, wide);
}

int32_t GetWindowTextA(uint64_t wnd, char *out, int32_t cap) { return window_text(wnd, out, cap, 0); }
int32_t GetWindowTextW(uint64_t wnd, wch *out, int32_t cap) { return window_text(wnd, out, cap, 1); }
int32_t GetWindowTextLengthA(uint64_t wnd) { return IsWindow(wnd) ? (int32_t)SendMessageA(wnd, WM_GETTEXTLENGTH, 0, 0) : 0; }
int32_t GetWindowTextLengthW(uint64_t wnd) { return IsWindow(wnd) ? (int32_t)SendMessageW(wnd, WM_GETTEXTLENGTH, 0, 0) : 0; }

/* ---- a window's words -------------------------------------------------------------------- */

#define GWLP_WNDPROC    (-4)
#define GWLP_HINSTANCE  (-6)
#define GWLP_HWNDPARENT (-8)
#define GWLP_ID         (-12)
#define GWL_STYLE       (-16)
#define GWL_EXSTYLE     (-20)
#define GWLP_USERDATA   (-21)

static uint64_t rd_bytes(const uint8_t *p, uint32_t n) {
    uint64_t v = 0;

    for (uint32_t i = 0; i < n; i++) {
        v |= (uint64_t)p[i] << (8u * i);
    }
    return v;
}

static void wr_bytes(uint8_t *p, uint32_t n, uint64_t v) {
    for (uint32_t i = 0; i < n; i++) {
        p[i] = (uint8_t)(v >> (8u * i));
    }
}

/* One of them read, or (set) changed: what it was. `n` is how many bytes are asked. */
static uint64_t window_long(uint64_t wnd, int32_t index, uint64_t v, uint32_t n, int set, int wide) {
    win_t *w = lock_win(wnd), *o;
    uint32_t err = 0, pair[2];
    uint64_t was = 0;

    if (!w) {
        return 0;
    }
    if (index >= 0) {
        if ((uint64_t)(uint32_t)index + n > w->extra_len) {
            err = UERR_INVALID_INDEX;
        } else {
            was = rd_bytes(w->extra + index, n);
            if (set) {
                wr_bytes(w->extra + index, n, v);
            }
        }
        uh_unlock();
        if (err) {
            uh_error(err);
        }
        return was;
    }
    switch (index) {
    case GWLP_WNDPROC:
        was = (uint64_t)(uintptr_t)w->proc;
        if (set) {
            w->proc = (wndproc_t)(uintptr_t)v;
            w->wide = (uint8_t)wide;
        }
        break;
    case GWLP_HINSTANCE:
        was = w->instance;
        w->instance = set ? v : was;
        break;
    case GWLP_HWNDPARENT:
        was = (w->style & WS_CHILD) ? self_of(w->parent) : self_of(w->owner);
        o = look(v);
        if (set && !(w->style & WS_CHILD)) {
            w->owner = o == w ? NULL : o;
        }
        break;
    case GWLP_ID:
        was = w->id;
        w->id = set ? v : was;
        break;
    case GWLP_USERDATA:
        was = w->user;
        w->user = set ? v : was;
        break;
    case GWL_STYLE:
    case GWL_EXSTYLE:
        was = index == GWL_STYLE ? w->style : w->ex;
        if (!set) {
            break;
        }
        pair[0] = (uint32_t)was;
        pair[1] = (uint32_t)v;
        uh_unlock();
        (void)SendMessageW(wnd, WM_STYLECHANGING, (uint64_t)(int64_t)index, (int64_t)(intptr_t)pair);
        w = lock_win(wnd);
        if (!w) {
            return was;
        }
        if (index == GWL_STYLE) {
            w->style = pair[1];
        } else {                 /* topmost is a place, and only SetWindowPos changes it */
            w->ex = (pair[1] & ~WS_EX_TOPMOST) | (w->ex & WS_EX_TOPMOST);
        }
        uh_unlock();
        (void)SendMessageW(wnd, WM_STYLECHANGED, (uint64_t)(int64_t)index, (int64_t)(intptr_t)pair);
        return was;
    default:
        err = UERR_INVALID_INDEX;
        break;
    }
    uh_unlock();
    if (err) {
        uh_error(err);
    } else if (set && !was) {
        uh_error(0);             /* a 0 that is what it was, and not a failure */
    }
    return n == 4u ? (uint32_t)was : was;
}

int64_t GetWindowLongPtrA(uint64_t w, int32_t i) { return (int64_t)window_long(w, i, 0, 8, 0, 0); }
int64_t GetWindowLongPtrW(uint64_t w, int32_t i) { return (int64_t)window_long(w, i, 0, 8, 0, 1); }
int64_t SetWindowLongPtrA(uint64_t w, int32_t i, int64_t v) { return (int64_t)window_long(w, i, (uint64_t)v, 8, 1, 0); }
int64_t SetWindowLongPtrW(uint64_t w, int32_t i, int64_t v) { return (int64_t)window_long(w, i, (uint64_t)v, 8, 1, 1); }

/* The 32-bit ones cannot hold a pointer, and Windows refuses them the indexes that are. */
static int32_t window_long32(uint64_t w, int32_t i, int32_t v, int set, int wide) {
    if (i == GWLP_WNDPROC || i == GWLP_HINSTANCE || i == GWLP_HWNDPARENT) {
        uh_error(UERR_INVALID_INDEX);
        return 0;
    }
    return (int32_t)window_long(w, i, (uint64_t)(int64_t)v, 4, set, wide);
}

int32_t GetWindowLongA(uint64_t w, int32_t i) { return window_long32(w, i, 0, 0, 0); }
int32_t GetWindowLongW(uint64_t w, int32_t i) { return window_long32(w, i, 0, 0, 1); }
int32_t SetWindowLongA(uint64_t w, int32_t i, int32_t v) { return window_long32(w, i, v, 1, 0); }
int32_t SetWindowLongW(uint64_t w, int32_t i, int32_t v) { return window_long32(w, i, v, 1, 1); }

ubool_t IsWindowUnicode(uint64_t wnd) {
    win_t *w = lock_win(wnd);
    ubool_t yes;

    if (!w) {
        return 0;
    }
    yes = w->wide;
    uh_unlock();
    return yes;
}

#define GCL_CBCLSEXTRA (-20)
#define GCL_CBWNDEXTRA (-18)
#define GCL_STYLE      (-26)
#define GCLP_MENUNAME  (-8)
#define GCLP_BRUSH     (-10)
#define GCLP_CURSOR    (-12)
#define GCLP_ICON      (-14)
#define GCLP_MODULE    (-16)
#define GCLP_WNDPROC   (-24)
#define GCW_ATOM       (-32)
#define GCLP_ICONSM    (-34)

static uint64_t class_long(uint64_t wnd, int32_t index, uint64_t v, uint32_t n, int set) {
    win_t *w = lock_win(wnd);
    uint64_t was = 0;
    uint64_t *at = NULL;
    cls_t *c;
    int bad = 0;

    if (!w) {
        return 0;
    }
    c = w->cls;
    if (!c) {
        bad = 1;
    } else if (index >= 0) {
        bad = (uint64_t)(uint32_t)index + n > (uint64_t)(uint32_t)c->c.cls_extra;
        if (!bad) {
            was = rd_bytes(c->extra + index, n);
            if (set) {
                wr_bytes(c->extra + index, n, v);
            }
        }
    } else {
        switch (index) {
        case GCLP_MENUNAME: at = &c->menu; break;
        case GCLP_BRUSH: at = &c->c.brush; break;
        case GCLP_CURSOR: at = &c->c.cursor; break;
        case GCLP_ICON: at = &c->c.icon; break;
        case GCLP_ICONSM: at = &c->c.icon_small; break;
        case GCLP_MODULE: at = &c->c.instance; break;
        case GCW_ATOM: was = c->atom; break;
        case GCL_CBCLSEXTRA: was = (uint32_t)c->c.cls_extra; break;
        case GCL_CBWNDEXTRA:
            was = (uint32_t)c->c.wnd_extra;
            if (set && v <= EXTRA_MAX) {
                c->c.wnd_extra = (int32_t)v;
            }
            break;
        case GCL_STYLE:
            was = c->c.style;
            c->c.style = set ? (uint32_t)v : c->c.style;
            break;
        case GCLP_WNDPROC:
            was = (uint64_t)(uintptr_t)c->c.proc;
            c->c.proc = set ? (wndproc_t)(uintptr_t)v : c->c.proc;
            break;
        default: bad = 1; break;
        }
        if (at) {
            was = *at;
            *at = set ? v : was;
        }
    }
    uh_unlock();
    if (bad) {
        uh_error(UERR_INVALID_INDEX);
    }
    return was;
}

uint64_t GetClassLongPtrA(uint64_t w, int32_t i) { return class_long(w, i, 0, 8, 0); }
uint64_t GetClassLongPtrW(uint64_t w, int32_t i) { return class_long(w, i, 0, 8, 0); }
uint64_t SetClassLongPtrA(uint64_t w, int32_t i, int64_t v) { return class_long(w, i, (uint64_t)v, 8, 1); }
uint64_t SetClassLongPtrW(uint64_t w, int32_t i, int64_t v) { return class_long(w, i, (uint64_t)v, 8, 1); }
uint32_t GetClassLongA(uint64_t w, int32_t i) { return (uint32_t)class_long(w, i, 0, 4, 0); }
uint32_t GetClassLongW(uint64_t w, int32_t i) { return (uint32_t)class_long(w, i, 0, 4, 0); }

/* ---- what a window does when its program does not say -------------------------------------- */

static int64_t set_text(uint64_t wnd, const void *s, int wide) {
    s = (uintptr_t)s > 0xFFFFu ? s : NULL;   /* a number names a picture, which is its class' to load */

    wch *t = copy_text(s, wide), *old = t;
    win_t *w;

    if (s && !t) {
        return 0;
    }
    uh_lock();
    w = look(wnd);
    if (w) {
        old = w->text;
        w->text = t;
        w->text_len = wlen(t);
        if (w->on) {
            us_title(w->on, t);
        }
    }
    uh_unlock();
    uh_free(old);
    return w != NULL;
}

/* The parents are asked first, but at the edges a window is made larger by; who nobody had a
 * word for gets its class', which is of the window the pointer is in. */
static int64_t def_cursor(uint64_t wnd, uint64_t over, int64_t lp) {
    static const uint16_t edge[8] = {32644, 32644, 32645, 32642, 32643, 32645, 32643, 32642};
    const uint32_t what = (uint32_t)lp & 0xFFFFu;
    uint64_t parent = 0, cursor;
    const win_t *w;

    if (what >= 10u && what <= 17u) {
        (void)SetCursor(OWN_CURSOR + edge[what - 10u]);
        return 1;
    }
    uh_lock();
    w = look(wnd);
    if (w && (w->style & WS_CHILD) && w->parent) {
        parent = w->parent->self;
    }
    w = look(over);
    cursor = w ? w->cls->c.cursor : 0u;
    uh_unlock();
    if (parent && parent != USER_DESKTOP && SendMessageW(parent, WM_SETCURSOR, over, lp)) {
        return 1;
    }
    if (what != HIT_CLIENT) {
        cursor = OWN_CURSOR + 32512u;
    }
    if (cursor) {
        (void)SetCursor(cursor);
    }
    return cursor != 0u;
}

static int64_t def_icon(uint64_t wnd, uint64_t which, int64_t icon, int set) {
    int64_t was = 0;
    win_t *w;

    uh_lock();
    w = look(wnd);
    if (w && which <= 2u) {          /* 2: the small one or what stands for it */
        was = (int64_t)w->icon[which & 1u];
        if (set) {
            w->icon[which & 1u] = (uint64_t)icon;
        }
    }
    uh_unlock();
    return was;
}

static int64_t def_command(uint64_t wnd, uint64_t what) {
    switch (what & 0xFFF0u) {
    case 0xF020: (void)ShowWindow(wnd, SW_MINIMIZE); break;
    case 0xF030: (void)ShowWindow(wnd, SW_MAXIMIZE); break;
    case 0xF120: (void)ShowWindow(wnd, SW_RESTORE); break;
    case 0xF060: (void)SendMessageW(wnd, WM_CLOSE, 0, 0); break;
    default: break;
    }
    return 0;
}

/* Alt, or F10, pressed and let go with nothing in between is for the menu; so is Alt with a
 * letter nobody took, and Shift with F10 for the one of the right button. */
static int def_key(uint64_t wnd, uint32_t msg, uint64_t wp, int64_t lp) {
    static uint64_t alone;           /* the key, and nothing has been pressed since */

    if (msg == WM_SYSKEYDOWN || msg == WM_KEYDOWN) {
        const int first = (wp == 0x12u || (wp == 0x79u && GetKeyState(0x10) >= 0)) && !(lp & 0x40000000);

        alone = first ? wp : (wp == 0x12u || wp == 0x79u) ? alone : 0u;
        if (wp == 0x79u && msg == WM_SYSKEYDOWN && GetKeyState(0x10) < 0) {
            (void)SendMessageW(wnd, WM_CONTEXTMENU, wnd, -1);
        }
        return 0;
    }
    if (msg == WM_SYSKEYUP || msg == WM_KEYUP) {
        if (wp == 0x5Du) {
            (void)SendMessageW(wnd, WM_CONTEXTMENU, wnd, -1);
        } else if (wp == alone && !g_buttons) {
            (void)SendMessageW(wnd, WM_SYSCOMMAND, 0xF100u, 0);
        }
        alone = 0;
        return 0;
    }
    return 0;
}

static int64_t def_proc(uint64_t wnd, uint32_t msg, uint64_t wp, int64_t lp, int wide) {
    const uwinpos_t *pos = (const uwinpos_t *)(intptr_t)lp;
    static const wch none[1] = {0};
    urect_t by, *r;
    upaint_t ps;
    int64_t got = 0;
    win_t *w;

    if (msg >= WM_KEYDOWN && msg <= WM_SYSKEYUP && def_key(wnd, msg, wp, lp)) {
        return 0;
    }
    switch (msg) {
    case WM_NCCREATE:
        if (lp) {
            (void)set_text(wnd, ((const ucreate_t *)(intptr_t)lp)->name, wide);
        }
        return 1;
    case WM_SETTEXT:
        return set_text(wnd, (const void *)(intptr_t)lp, wide);
    case WM_SETCURSOR:
        return def_cursor(wnd, wp, lp);
    case WM_GETICON:
    case WM_SETICON:
        return def_icon(wnd, wp, lp, msg == WM_SETICON);
    case WM_GETTEXT:
    case WM_GETTEXTLENGTH:
        uh_lock();
        w = look(wnd);
        if (w && msg == WM_GETTEXTLENGTH) {
            got = w->text_len;
        } else if (w && wp) {
            got = put_text(w->text ? w->text : none, w->text_len, (void *)(intptr_t)lp,
                           wp > 0x7FFFFFFFu ? 0x7FFFFFFF : (int32_t)wp, wide);
        }
        uh_unlock();
        return got;
    case WM_NCCALCSIZE:
        r = (urect_t *)(intptr_t)lp;   /* the first rectangle, whichever structure it is */
        uh_lock();
        w = look(wnd);
        if (w && r) {
            const int32_t whole = r->right - r->left;
            int32_t bar = 0;

            frame_of(w->style, w->ex, 0, &by);
            if (w->menu[0] && !(w->style & (WS_CHILD | WS_MINIMIZE))) {
                const uint64_t h = w->menu[0];

                uh_unlock();         /* the program may be asked how large its own rows are */
                bar = uh_menu_high(h, wnd, whole - by.left - by.right);
                uh_lock();
                if (!(w = look(wnd))) {
                    uh_unlock();
                    return 0;
                }
            }
            w->bar_high = bar;
            if (w->style & WS_MINIMIZE) {
                by = (urect_t){0, 0, 0, r->bottom - r->top};
            }
            r->left += by.left;
            r->top += by.top;
            r->right -= by.right;
            r->bottom -= by.bottom;
            w->deco = (urect_t){0, 0, 0, 0};
            if (user_framed(w->style)) {
                w->deco = by;
                if ((w->ex & WS_EX_CLIENTEDGE) && !(w->style & WS_MINIMIZE)) {
                    w->deco = (urect_t){by.left - 2, by.top - 2, by.right - 2, by.bottom - 2};
                }
            }
            r->top += bar;
            if (!(w->style & WS_MINIMIZE)) {   /* a bar there is no room for is not there */
                const int32_t room = r->right - r->left, high = r->bottom - r->top;

                r->right -= (w->style & WS_VSCROLL) && room >= BAR_W ? BAR_W : 0;
                r->bottom -= (w->style & WS_HSCROLL) && high > BAR_W ? BAR_W : 0;
            }
            r->right = r->right < r->left ? r->left : r->right;
            r->bottom = r->bottom < r->top ? r->top : r->bottom;
        }
        uh_unlock();
        return 0;
    case WM_WINDOWPOSCHANGED:
        if (pos) {
            tell_place(wnd, !(pos->flags & SWP_NOCLIENTSIZE), !(pos->flags & SWP_NOCLIENTMOVE));
        }
        return 0;
    case WM_CLOSE:
        (void)DestroyWindow(wnd);
        return 0;
    case WM_PAINT:
        (void)BeginPaint(wnd, &ps);
        (void)EndPaint(wnd, &ps);
        return 0;
    case WM_ERASEBKGND:          /* 1 when it was: a class without a brush leaves it to the program */
        uh_lock();
        w = look(wnd);
        got = w && w->cls ? (int64_t)w->cls->c.brush : 0;
        uh_unlock();
        return got && uh_erase(wnd, wp, (uint64_t)got);
    case WM_ACTIVATE:
        if ((wp & 0xFFFFu) && !(wp >> 16)) {
            (void)SetFocus(wnd);
        }
        return 0;
    case WM_CTLCOLORMSGBOX: case WM_CTLCOLORMSGBOX + 1u: case WM_CTLCOLORMSGBOX + 2u: case WM_CTLCOLORMSGBOX + 3u:
    case WM_CTLCOLORMSGBOX + 4u: case WM_CTLCOLORMSGBOX + 5u: case WM_CTLCOLORMSGBOX + 6u:
        return (int64_t)uh_ctlcolor(msg, wp);
    case WM_NCPAINT:
        uh_frame(wnd);
        return 0;
    case WM_NCLBUTTONDOWN:
    case WM_NCLBUTTONDOWN + 2u:      /* twice is twice */
        if (wp == HIT_VBAR || wp == HIT_HBAR) {
            (void)SendMessageW(wnd, WM_SYSCOMMAND, (wp == HIT_VBAR ? 0xF070u : 0xF080u) | wp, lp);
        } else if (wp == HIT_MENU) {
            (void)SendMessageW(wnd, WM_SYSCOMMAND, 0xF090u | wp, lp);
        }
        return 0;
    case WM_SYSCOMMAND:
        if (uh_hook(WH_CBT, HCBT_SYSCOMMAND, wp, lp)) {
            return 0;
        }
        if ((wp & 0xFFF0u) == 0xF070u || (wp & 0xFFF0u) == 0xF080u) {
            uh_track(wnd, (uint32_t)wp & 0xFu, lp);
            return 0;
        }
        if ((wp & 0xFFF0u) == 0xF090u || (wp & 0xFFF0u) == 0xF100u) {
            uh_menu_loop(GetAncestor(wnd, 2), (wp & 0xFFF0u) == 0xF090u, lp);
            return 0;
        }
        return def_command(wnd, wp);
    case WM_SYSKEYDOWN:
        if (wp == 0x73u && (lp & 0x20000000)) {   /* Alt and F4 */
            (void)PostMessageW(wnd, WM_SYSCOMMAND, 0xF060u, 0);
        }
        return 0;
    case WM_SYSCHAR:
        if (wp > 0x20u && (lp & 0x20000000)) {
            (void)SendMessageW(wnd, WM_SYSCOMMAND, 0xF100u, (int64_t)wp);
        }
        return 0;
    case WM_LBUTTONDOWN + 4u:        /* the right button comes up */
        {
            upoint_t p = {(int16_t)lp, (int16_t)(lp >> 16)};

            (void)MapWindowPoints(wnd, 0, &p, 1);
            (void)SendMessageW(wnd, WM_CONTEXTMENU, wnd, point_lparam(p));
        }
        return 0;
    case WM_CONTEXTMENU:             /* whoever it is in may know */
        if ((uint32_t)GetWindowLongPtrW(wnd, GWL_STYLE) & WS_CHILD) {
            (void)SendMessageW(GetParent(wnd), msg, wp, lp);
        }
        return 0;
    case WM_CANCELMODE:
        uh_menu_end(wnd);
        if (GetCapture() == wnd) {
            (void)ReleaseCapture();
        }
        return 0;
    case WM_NCHITTEST:
        uh_lock();
        w = look(wnd);
        if (w) {
            const upoint_t o = origin(w, 1), all = origin(w, 0), at = {(int16_t)lp, (int16_t)(lp >> 16)};

            if (at.x >= all.x && at.y >= all.y && at.x < all.x + w->r.right - w->r.left && at.y < all.y + w->r.bottom - w->r.top) {
                got = hit(w, (upoint_t){at.x - o.x, at.y - o.y});
            }
        }
        uh_unlock();
        return got;
    case WM_QUERYOPEN:
    case WM_QUERYENDSESSION:
    case WM_NCACTIVATE:
    case WM_MOUSEACTIVATE:
        return 1;
    default:
        return 0;
    }
}

int64_t DefWindowProcA(uint64_t w, uint32_t m, uint64_t wp, int64_t lp) { return def_proc(w, m, wp, lp, 0); }
int64_t DefWindowProcW(uint64_t w, uint32_t m, uint64_t wp, int64_t lp) { return def_proc(w, m, wp, lp, 1); }

/* ---- what a program asks now and then ------------------------------------------------------ */

#define QS_KEY         0x01u
#define QS_MOUSEMOVE   0x02u
#define QS_MOUSEBUTTON 0x04u
#define QS_POSTMESSAGE 0x08u
#define QS_TIMER       0x10u
#define QS_PAINT       0x20u
#define QS_SENDMESSAGE 0x40u

/* What there is for the thread, and how long until the next that only time brings. */
static uint32_t waiting(const queue_t *q, uint32_t *next) {
    uint32_t got = (q->sent ? QS_SENDMESSAGE : 0u) | (q->quit ? QS_POSTMESSAGE : 0u), now = uh_now();

    *next = NO_WAIT_END;
    for (const post_t *p = q->post; p; p = p->next) {
        const uint32_t m = p->m.msg;

        got |= of_keys(m) ? QS_KEY : !p->top ? QS_POSTMESSAGE : p->mouse == WM_MOUSEMOVE ? QS_MOUSEMOVE : QS_MOUSEBUTTON;
    }
    got |= to_paint(look(USER_DESKTOP)->child, q, 0) ? QS_PAINT : 0u;
    for (const utimer_t *t = q->timers; t; t = t->next) {
        if ((int32_t)(now - t->due) >= 0) {
            got |= QS_TIMER;
        } else if (t->due - now < *next) {
            *next = t->due - now;
        }
    }
    if (q->held.wnd && g_rate > 0) {
        if ((int32_t)(now - q->again) >= 0) {
            got |= QS_KEY;
        } else if (q->again - now < *next) {
            *next = q->again - now;
        }
    }
    if (q->track && (q->track_how & TME_HOVER)) {
        if (now - q->since >= q->rest) {
            got |= QS_POSTMESSAGE;
        } else if (q->rest - (now - q->since) < *next) {
            *next = q->rest - (now - q->since);
        }
    }
    return got;
}

static uint32_t status(uint32_t mask) {
    uint32_t got = 0, next;
    queue_t *q;

    uh_lock();
    q = my_queue();
    if (q) {
        got = waiting(q, &next) & mask;
    }
    uh_unlock();
    return got;
}

/* What is there and what has come since the last time are the same here. */
uint32_t GetQueueStatus(uint32_t mask) {
    const uint32_t got = status(mask & 0x7Fu);

    return got | got << 16;
}
ubool_t GetInputState(void) { return status(QS_KEY | QS_MOUSEBUTTON) != 0u; }

#define MWMO_WAITALL 1u

/* One of the handles, or something to read: that one is numbered after the last handle. A
 * message that was looked at and left counts, as with MWMO_INPUTAVAILABLE. */
uint32_t MsgWaitForMultipleObjectsEx(uint32_t n, const uint64_t *handles, uint32_t ms, uint32_t mask, uint32_t flags) {
    const uint32_t start = uh_now();
    queue_t *q;

    uh_lock();
    q = my_queue();
    uh_unlock();
    if (!q || n > 63u || (n && !handles) || (flags & MWMO_WAITALL)) {   /* for all of them and a message: nobody asks */
        uh_error(q ? UERR_INVALID_PARAMETER : UERR_NOT_ENOUGH_MEMORY);
        return WAIT_FAILED_;
    }
    uh_idle();
    for (;;) {
        uint32_t next, got, r = n ? uh_wait_any(handles, n - 1u, handles[n - 1u], 0) : WAIT_TIMEOUT_, gone = uh_now() - start;

        if (r != WAIT_TIMEOUT_) {
            return r;
        }
        uh_lock();
        got = waiting(q, &next);
        uh_unlock();
        if (got & mask) {
            return n;
        }
        if (ms != NO_WAIT_END) {
            if (gone >= ms) {
                return WAIT_TIMEOUT_;
            }
            next = ms - gone < next ? ms - gone : next;
        }
        r = uh_wait_any(handles, n, q->ev, next);
        if (r < n || r == WAIT_FAILED_ || (r >= 0x80u && r != WAIT_TIMEOUT_)) {
            return r;
        }
    }
}

uint32_t MsgWaitForMultipleObjects(uint32_t n, const uint64_t *handles, ubool_t all, uint32_t ms, uint32_t mask) {
    return MsgWaitForMultipleObjectsEx(n, handles, ms, mask, all ? MWMO_WAITALL : 0u);
}

uint32_t GetMessagePos(void) {
    uint32_t at = 0;
    queue_t *q;

    uh_lock();
    q = queue_of(uh_tid());
    if (q) {
        at = (uint32_t)point_lparam(q->last_at);
    }
    uh_unlock();
    return at;
}

static int64_t extra_info(int set, int64_t to) {
    int64_t was = 0;
    queue_t *q;

    uh_lock();
    q = my_queue();
    if (q) {
        was = q->extra;
        q->extra = set ? to : was;
    }
    uh_unlock();
    return was;
}
int64_t GetMessageExtraInfo(void) { return extra_info(0, 0); }
int64_t SetMessageExtraInfo(int64_t to) { return extra_info(1, to); }

typedef struct { uint32_t size, flags; uint64_t wnd; uint32_t rest; } utrack_t;   /* TRACKMOUSEEVENT */

/* Of a window the pointer is not in, the leaving is told at once. */
ubool_t TrackMouseEvent(utrack_t *t) {
    upoint_t p;
    win_t *w;

    if (!t || t->size != sizeof(*t)) {
        uh_error(UERR_INVALID_PARAMETER);
        return 0;
    }
    if (t->flags & TME_QUERY) {
        queue_t *q;

        uh_lock();
        q = my_queue();
        *t = q ? (utrack_t){sizeof(*t), q->track ? q->track_how : 0u, q->track, q->track ? q->rest : 0u} : *t;
        uh_unlock();
        return q != NULL;
    }
    w = lock_win(t->wnd);
    if (!w || !w->q) {
        if (w) {
            uh_unlock();
        }
        return 0;
    }
    if (t->flags & TME_CANCEL) {
        if (w->q->track == w->self) {
            w->q->track_how &= ~(t->flags & (TME_HOVER | TME_LEAVE));
            w->q->track = (w->q->track_how & (TME_HOVER | TME_LEAVE)) ? w->self : 0u;
        }
        uh_unlock();
        return 1;
    }
    w->q->track = w->self;
    w->q->track_how = t->flags & (TME_HOVER | TME_LEAVE | TME_NONCLIENT);
    w->q->rest = t->rest == TME_DEFAULT || !t->rest ? REST_MS : t->rest;
    w->q->rests = g_cursor;
    w->q->since = uh_now();
    w = mouse_for(&p);
    followed(w, p);
    uh_unlock();
    return 1;
}

uint32_t GetDoubleClickTime(void) { return g_double; }
ubool_t SetDoubleClickTime(uint32_t ms) {
    uh_lock();
    g_double = !ms ? 500u : ms > 5000u ? 5000u : ms;
    uh_unlock();
    return 1;
}

ubool_t GetLastInputInfo(uint32_t *to) {
    if (!to || to[0] != 8u) {
        uh_error(UERR_INVALID_PARAMETER);
        return 0;
    }
    uh_lock();
    to[1] = g_input_at;
    uh_unlock();
    return 1;
}

/* The window on top at a place on the screen, whose client area it is then in. Under the lock. */
static win_t *top_at(upoint_t at, upoint_t *in) {
    for (win_t *w = look(USER_DESKTOP)->child; w; w = w->next) {
        if ((w->style & (WS_VISIBLE | WS_DISABLED | WS_MINIMIZE)) == WS_VISIBLE && at.x >= w->r.left && at.x < w->r.right &&
            at.y >= w->r.top && at.y < w->r.bottom) {
            *in = (upoint_t){at.x - w->client.left, at.y - w->client.top};
            return w;
        }
    }
    return NULL;
}

uint64_t WindowFromPoint(upoint_t at) {
    uint64_t wnd;
    upoint_t in;
    win_t *w;

    uh_lock();
    w = top_at(at, &in);
    wnd = w ? under(w, &in)->self : 0u;
    uh_unlock();
    return wnd;
}

/* One of its own children there, of those that are not to be skipped, or itself. */
uint64_t ChildWindowFromPointEx(uint64_t parent, upoint_t p, uint32_t skip) {
    win_t *w = lock_win(parent), *c;

    if (!w) {
        return 0;
    }
    parent = p.x >= 0 && p.y >= 0 && p.x < w->client.right - w->client.left && p.y < w->client.bottom - w->client.top ? w->self : 0u;
    for (c = w->child; c && parent; c = c->next) {
        if (p.x >= c->r.left && p.x < c->r.right && p.y >= c->r.top && p.y < c->r.bottom && !((skip & 1u) && !(c->style & WS_VISIBLE)) &&
            !((skip & 2u) && (c->style & WS_DISABLED)) && !((skip & 4u) && (c->ex & 0x20u /* WS_EX_TRANSPARENT */))) {
            parent = c->self;
            break;
        }
    }
    uh_unlock();
    return parent;
}
uint64_t ChildWindowFromPoint(uint64_t parent, upoint_t p) { return ChildWindowFromPointEx(parent, p, 0); }
uint64_t RealChildWindowFromPoint(uint64_t parent, upoint_t p) { return ChildWindowFromPointEx(parent, p, 5); }

uint64_t GetTopWindow(uint64_t wnd) { return GetWindow(wnd ? wnd : USER_DESKTOP, 5); }

/* Of a window and what it owns, the one that was worked with last. */
uint64_t GetLastActivePopup(uint64_t wnd) {
    win_t *w = lock_win(wnd), *up;

    if (!w) {
        return 0;
    }
    wnd = w->self;
    for (up = w->q ? look(w->q->active) : NULL; up; up = up->owner) {
        if (up == w) {
            wnd = w->q->active;
            break;
        }
    }
    uh_unlock();
    return wnd;
}

typedef struct { uint32_t size, flags, show; upoint_t min, max; urect_t normal; } uplacement_t;   /* WINDOWPLACEMENT */

ubool_t GetWindowPlacement(uint64_t wnd, uplacement_t *p) {
    win_t *w;

    if (!p || p->size != sizeof(*p)) {
        uh_error(UERR_INVALID_PARAMETER);
        return 0;
    }
    w = lock_win(wnd);
    if (!w) {
        return 0;
    }
    *p = (uplacement_t){sizeof(*p), 0, (w->style & WS_MINIMIZE) ? 2u : (w->style & WS_MAXIMIZE) ? 3u : 1u, {-1, -1}, {-1, -1}, w->normal};
    uh_unlock();
    return 1;
}

ubool_t SetWindowPlacement(uint64_t wnd, const uplacement_t *p) {
    win_t *w;
    int as_is;

    if (!p || p->size != sizeof(*p)) {
        uh_error(UERR_INVALID_PARAMETER);
        return 0;
    }
    w = lock_win(wnd);
    if (!w) {
        return 0;
    }
    w->normal = p->normal;           /* where it goes back to, now or later */
    as_is = !(w->style & (WS_MINIMIZE | WS_MAXIMIZE));
    uh_unlock();
    if (as_is) {
        (void)SetWindowPos(wnd, 0, p->normal.left, p->normal.top, p->normal.right - p->normal.left, p->normal.bottom - p->normal.top,
                           SWP_NOZORDER | SWP_NOACTIVATE);
    }
    (void)ShowWindow(wnd, (int32_t)p->show);
    return 1;
}

typedef struct { uint32_t size; urect_t window, client; uint32_t style, ex, active, border_x, border_y; uint16_t atom, version; } uwininfo_t;

ubool_t GetWindowInfo(uint64_t wnd, uwininfo_t *to) {
    win_t *w = to ? lock_win(wnd) : NULL;
    upoint_t o, c;

    if (!w) {
        return 0;
    }
    o = origin(w, 0);
    c = origin(w, 1);
    *to = (uwininfo_t){sizeof(*to), {o.x, o.y, o.x + w->r.right - w->r.left, o.y + w->r.bottom - w->r.top},
                       {c.x, c.y, c.x + w->client.right - w->client.left, c.y + w->client.bottom - w->client.top}, w->style, w->ex,
                       w->q && w->q->active == w->self, (uint32_t)(c.x - o.x), (uint32_t)(c.x - o.x), w->cls ? w->cls->atom : 0u, 0x0A00u};
    uh_unlock();
    return 1;
}

typedef struct { uint32_t size, flags; uint64_t active, focus, capture, menu, moved, caret; urect_t at; } uguithread_t;   /* GUITHREADINFO */
_Static_assert(sizeof(utrack_t) == 24 && sizeof(uplacement_t) == 44 && sizeof(uwininfo_t) == 60 && sizeof(uguithread_t) == 72 &&
                   sizeof(umousehook_t) == 40 && sizeof(ucwp_t) == 32 && sizeof(ucwpret_t) == 40, "Windows' layouts");

ubool_t GetGUIThreadInfo(uint32_t tid, uguithread_t *to) {
    queue_t *q;

    if (!to || to->size != sizeof(*to)) {
        uh_error(UERR_INVALID_PARAMETER);
        return 0;
    }
    uh_lock();
    for (q = g_queues; q && (tid ? q->tid != tid : !q->active); q = q->next) {   /* 0: whoever is in front */
    }
    if (q) {
        *to = (uguithread_t){sizeof(*to), 0, q->active, q->focus, q->capture, 0, 0, 0, {0, 0, 0, 0}};
    }
    uh_unlock();
    if (!q) {
        uh_error(UERR_INVALID_PARAMETER);
    }
    return q != NULL;
}

/* ---- input a program makes ------------------------------------------------------------------- */

typedef struct {                     /* INPUT: a mouse's, and a key's in the same place */
    uint32_t type, pad;
    union {
        struct { int32_t dx, dy, data; uint32_t flags, time; uint64_t extra; } mouse;
        struct { uint16_t vk, scan; uint32_t flags, time; uint64_t extra; } key;
    } u;
} uinput_t;
_Static_assert(sizeof(uinput_t) == 40, "INPUT");

/* Linux's number of a key, from Windows': a side where both have one name is the left. */
static uint32_t code_of(const uinput_t *in) {
    static const uint8_t sides[6] = {42, 54, 29, 97, 56, 100};
    const uint32_t vk = in->u.key.vk, far = (in->u.key.flags & 1u) << 8;
    uint32_t scan;

    if (!(in->u.key.flags & 8u) && vk >= 0xA0u && vk <= 0xA5u) {
        return sides[vk - 0xA0u];
    }
    for (uint32_t num = 0; num < 2u; num++) {   /* the digits beside are keys only with Num Lock */
        for (uint32_t code = 1; code < 128u; code++) {
            const uint32_t is = key_of(code, &scan, (int)num);

            if (is && ((in->u.key.flags & 8u) ? scan == (in->u.key.scan | far) : is == vk && (!far || scan > 0xFFu || vk < 0x21u))) {
                return code;
            }
        }
    }
    return 0;
}

static void key_sent(const uinput_t *in) {
    const win_t *w = look(g_keyed);
    queue_t *q = w ? w->q : NULL;
    uint32_t code;

    if (in->u.key.flags & 4u) {      /* a character of no key */
        if (q && !(in->u.key.flags & 2u)) {
            (void)post_to(q, q->focus ? q->focus : q->active, WM_CHAR, in->u.key.scan, 1);
        }
        return;
    }
    code = code_of(in);
    if (code) {
        user_key(code, !(in->u.key.flags & 2u));
        if (q) {
            q->held.wnd = 0;         /* nobody holds it down */
        }
    }
}

static void mouse_sent(const uinput_t *in) {
    static const struct { uint32_t flag, button; int down; } b[6] = {{2, 0x110, 1}, {4, 0x110, 0}, {8, 0x111, 1}, {0x10, 0x111, 0}, {0x20, 0x112, 1}, {0x40, 0x112, 0}};
    const uint32_t f = in->u.mouse.flags;

    if (f & 1u) {                    /* the picture of the pointer is the compositor's, and stays where it is */
        upoint_t at = {g_cursor.x + in->u.mouse.dx, g_cursor.y + in->u.mouse.dy}, inside;
        const win_t *w;

        if (f & 0x8000u) {
            at = (upoint_t){(int32_t)((int64_t)in->u.mouse.dx * g_size.x / 65536), (int32_t)((int64_t)in->u.mouse.dy * g_size.y / 65536)};
        }
        w = top_at(at, &inside);
        if (w) {
            user_pointer(w->self, at.x - skin(w).left, at.y - skin(w).top);
        }
    }
    for (uint32_t i = 0; i < 6u; i++) {
        if (f & b[i].flag) {
            user_button(b[i].button, b[i].down);
        }
    }
    if (f & 0x180u) {
        user_button(in->u.mouse.data == 2 ? 0x114u : 0x113u, (f & 0x80u) != 0u);
    }
    if (f & 0x1800u) {
        user_wheel((f & 0x1000u) ? -in->u.mouse.data : in->u.mouse.data, (f & 0x1000u) != 0u);
    }
}

/* To this program's own windows: another's are not a program's to type into here. */
uint32_t SendInput(uint32_t n, const uinput_t *in, int32_t size) {
    uint32_t i;

    if (!n || !in || size != (int32_t)sizeof(*in)) {
        uh_error(UERR_INVALID_PARAMETER);
        return 0;
    }
    uh_lock();
    for (i = 0; i < n && in[i].type <= 1u; i++) {
        if (in[i].type) {
            key_sent(&in[i]);
        } else {
            mouse_sent(&in[i]);
        }
    }
    uh_unlock();
    return i;
}

void keybd_event(uint8_t vk, uint8_t scan, uint32_t flags, uint64_t extra) {
    uinput_t in = {.type = 1};

    in.u.key.vk = vk;
    in.u.key.scan = scan;
    in.u.key.flags = flags & 3u;
    in.u.key.extra = extra;
    (void)SendInput(1, &in, sizeof(in));
}

void mouse_event(uint32_t flags, int32_t dx, int32_t dy, int32_t data, uint64_t extra) {
    uinput_t in = {.type = 0};

    in.u.mouse.dx = dx;
    in.u.mouse.dy = dy;
    in.u.mouse.data = data;
    in.u.mouse.flags = flags;
    in.u.mouse.extra = extra;
    (void)SendInput(1, &in, sizeof(in));
}
