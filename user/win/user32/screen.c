/* SPDX-License-Identifier: GPL-3.0-or-later */
/* user32 as a client of the compositor (docs/abi/windows.md W9 step 3), which speaks
 * Wayland. Each top-level window is a surface of its client area's size; its frame and
 * title are the compositor's to draw, so what Windows calls the window's frame is only
 * counted, never painted.
 *
 * A program draws into a canvas of its own memory. What it drew is copied into one of two
 * buffers the compositor reads, when that one is free and the last picture has been shown:
 * so a program that draws without pause shows as often as the screen does, and always the
 * latest.
 *
 * Nothing here knows a message or a handle's meaning, and nothing the machine: the host
 * tests put a compositor of their own at the other end. */

#include "vibeos_screen.h"
#include "vibeos_window.h"

#define OBJECTS 2048u
#define MSG_WORDS 256u
#define TITLE_MAX 160u
#define START_MS 3000u
#define SIDE_MAX 16384

enum {
    K_FREE, K_DEAD, K_DISPLAY, K_REGISTRY, K_SYNC, K_COMPOSITOR, K_SHM, K_WM, K_DECORATIONS, K_SHAPES, K_SEAT,
    K_OUTPUT, K_POINTER, K_KEYBOARD, K_SHAPE, K_SURFACE, K_XSURFACE, K_TOPLEVEL, K_DECORATION, K_POOL, K_BUFFER, K_FRAME,
    K_POPUP, K_POSITIONER, K_CLIPS, K_CLIP, K_SOURCE, K_SETTLED
};

typedef struct { int32_t l, t, r, b; } box_t;

typedef struct {
    uint32_t id;
    uint64_t shared;
    uint32_t *px;
    int32_t w, h;
    int busy;
    box_t need;                      /* where it is behind the canvas */
} buf_t;

struct us {
    us_t *next;
    uint64_t wnd;
    uint32_t surface, xsurface, toplevel, popup, decoration, frame;
    us_t *parent;                    /* of one that pops up, and where beside it */
    us_by_t by;
    canvas_t *canvas;
    buf_t buf[2];
    uint32_t serial;                 /* of what it was asked last */
    int configured, waiting;         /* waiting: for window.c to have answered it */
    int32_t ask_w, ask_h;
    int ask_max, maxed, state, sizable, touched, shown;
};

static struct { uint8_t kind; us_t *s; } g_obj[OBJECTS];
static uint32_t g_first_free = 2;
static us_t *g_all, *g_pointer_on, *g_keys_on;
static uint32_t g_cursor, g_entered;  /* the surface of a cursor of ours; the serial the pointer came in with */
static buf_t g_cursor_is;
static uint32_t g_compositor, g_shm, g_wm, g_decorations, g_shapes, g_pointer, g_keyboard, g_shape;
static int g_state;                  /* 0 not asked, 1 asking, 2 there, 3 there is none */
static int g_syncs;
static uint64_t g_started;
static uint32_t g_msg[MSG_WORDS], g_len;
static uint8_t g_in[16384];
static uint32_t g_have;
static uint64_t g_with[32];          /* handles that came along, for the events that bring one, in order */
static uint32_t g_withs;

/* The clipboard. An offer is made by the compositor, and numbered by it. */
#define OFFERS    8u
#define THEIR_IDS 0xFF000000u
typedef struct { uint32_t id; uint8_t text, ours; } offer_t;   /* text: which of k_text it has, from 1 */
static const char *const k_text[3] = {"text/plain;charset=utf-8", "UTF8_STRING", "text/plain"};
static offer_t g_offer[OFFERS];
static uint32_t g_seat, g_clips, g_clip, g_source, g_selected, g_dragged, g_serial;
static int g_clip_due = -1, g_settling;
static char g_mark[40];              /* among what is offered: so we know our own when it comes back */
static uint32_t g_marks;

/* ---- messages out ------------------------------------------------------------------------- */

static uint32_t object(int kind, us_t *s) {
    for (uint32_t i = g_first_free; i < OBJECTS; i++) {
        if (g_obj[i].kind == K_FREE) {
            g_obj[i].kind = (uint8_t)kind;
            g_obj[i].s = s;
            g_first_free = i + 1u;
            return i;
        }
    }
    return 0;
}

/* Destroyed here; the number is free again when the compositor says so. */
static void dead(uint32_t *id) {
    if (*id) {
        g_obj[*id].kind = K_DEAD;
        g_obj[*id].s = NULL;
        *id = 0;
    }
}

static uint32_t length(const char *s) {
    uint32_t n = 0;

    while (s[n]) {
        n++;
    }
    return n;
}

static void begin(uint32_t id, uint32_t op) {
    g_msg[0] = id;
    g_msg[1] = op;
    g_len = 2;
}

static void u32(uint32_t v) {
    if (g_len < MSG_WORDS) {
        g_msg[g_len++] = v;
    }
}

static void text(const char *s, uint32_t n) {
    uint8_t *to;

    u32(n + 1u);
    if (g_len + n / 4u + 1u > MSG_WORDS) {
        return;
    }
    to = (uint8_t *)&g_msg[g_len];
    for (uint32_t i = 0; i < (n / 4u + 1u) * 4u; i++) {
        to[i] = i < n ? (uint8_t)s[i] : 0u;
    }
    g_len += n / 4u + 1u;
}

static void over(void);

static void out_with(uint64_t shared) {
    if (g_state == 1 || g_state == 2) {
        g_msg[1] |= (g_len * 4u) << 16;
        if (!uh_screen_send(shared, g_msg, g_len * 4u)) {
            over();
        }
    }
}

static void out(void) { out_with(0); }

static void request(uint32_t id, uint32_t op) {
    begin(id, op);
    out();
}

static void sync_up(void) {
    begin(1, 0);
    u32(object(K_SYNC, NULL));
    out();
}

/* ---- the picture -------------------------------------------------------------------------- */

static void add(box_t *to, box_t b) {
    if (to->r <= to->l) {
        *to = b;
        return;
    }
    to->l = b.l < to->l ? b.l : to->l;
    to->t = b.t < to->t ? b.t : to->t;
    to->r = b.r > to->r ? b.r : to->r;
    to->b = b.b > to->b ? b.b : to->b;
}

void canvas_put(canvas_t *c) {
    if (c && --c->refs == 0u) {
        uh_free(c);
    }
}

canvas_t *us_canvas(us_t *s) {
    if (s && s->canvas) {
        s->canvas->refs++;
        return s->canvas;
    }
    return NULL;
}

static canvas_t *new_canvas(int32_t w, int32_t h, const canvas_t *was) {
    canvas_t *c = uh_alloc(sizeof(*c) + (size_t)w * (size_t)h * 4u);

    if (!c) {
        return NULL;
    }
    c->refs = 1;
    c->w = w;
    c->h = h;
    for (int32_t y = 0; y < h; y++) {
        for (int32_t x = 0; x < w; x++) {
            c->px[(size_t)y * (size_t)w + (size_t)x] =
                was && x < was->w && y < was->h ? was->px[(size_t)y * (size_t)was->w + (size_t)x] : 0xFFFFFFu;
        }
    }
    return c;
}

static void drop_buffer(buf_t *b) {
    if (b->id) {
        request(b->id, 0);
        dead(&b->id);
    }
    if (b->shared) {
        uh_shared_free(b->shared, b->px);
    }
    *b = (buf_t){0};
}

static int make_buffer(us_t *s, buf_t *b, int32_t w, int32_t h) {
    const uint32_t bytes = (uint32_t)w * (uint32_t)h * 4u;
    uint32_t pool;
    void *at = NULL;

    b->shared = uh_shared(bytes, &at);
    if (!b->shared) {
        return 0;
    }
    b->px = at;
    b->w = w;
    b->h = h;
    b->need = (box_t){0, 0, w, h};
    pool = object(K_POOL, NULL);
    b->id = object(K_BUFFER, s);
    if (!pool || !b->id) {
        g_obj[pool].kind = pool ? K_FREE : g_obj[pool].kind;
        g_obj[b->id].kind = b->id ? K_FREE : g_obj[b->id].kind;
        g_first_free = 2;
        b->id = 0;
        drop_buffer(b);
        return 0;
    }
    begin(g_shm, 0);
    u32(pool);
    u32(bytes);
    out_with(b->shared);
    begin(pool, 0);
    u32(b->id);
    u32(0);
    u32((uint32_t)w);
    u32((uint32_t)h);
    u32((uint32_t)w * 4u);
    u32(s ? 1u : 0u);                /* XRGB8888, or for a cursor ARGB8888 */
    out();
    request(pool, 1);                /* the buffer keeps the memory */
    dead(&pool);
    return 1;
}

static void show(us_t *s) {
    const canvas_t *c = s->canvas;
    buf_t *b = NULL;

    if (!s->surface || !s->configured || s->waiting || s->frame || !s->touched || g_state != 2) {
        return;
    }
    for (int i = 0; i < 2 && !b; i++) {
        if (!s->buf[i].busy) {
            b = &s->buf[i];
        }
    }
    if (!b) {
        return;                      /* when it is given back */
    }
    if (b->id && (b->w != c->w || b->h != c->h)) {
        drop_buffer(b);
    }
    if (!b->id && !make_buffer(s, b, c->w, c->h)) {
        return;
    }
    for (int32_t y = b->need.t; y < b->need.b; y++) {
        for (int32_t x = b->need.l; x < b->need.r; x++) {
            b->px[(size_t)y * (size_t)c->w + (size_t)x] = c->px[(size_t)y * (size_t)c->w + (size_t)x];
        }
    }
    begin(s->surface, 1);            /* attach */
    u32(b->id);
    u32(0);
    u32(0);
    out();
    begin(s->surface, 9);            /* and what of it is new */
    u32((uint32_t)b->need.l);
    u32((uint32_t)b->need.t);
    u32((uint32_t)(b->need.r - b->need.l));
    u32((uint32_t)(b->need.b - b->need.t));
    out();
    s->frame = object(K_FRAME, s);
    if (s->frame) {
        begin(s->surface, 3);
        u32(s->frame);
        out();
    }
    request(s->surface, 6);
    b->need = (box_t){0, 0, 0, 0};
    b->busy = 1;
    s->touched = 0;
    if (!s->shown) {
        s->shown = 1;
        user_shown(s->wnd);
    }
}

void us_touch(us_t *s, int32_t l, int32_t t, int32_t r, int32_t b) {
    box_t x = {l < 0 ? 0 : l, t < 0 ? 0 : t, r > s->canvas->w ? s->canvas->w : r, b > s->canvas->h ? s->canvas->h : b};

    if (x.r <= x.l || x.b <= x.t) {
        return;
    }
    add(&s->buf[0].need, x);
    add(&s->buf[1].need, x);
    s->touched = 1;
    show(s);
}

/* ---- the cursor --------------------------------------------------------------------------- */

static void point_with(uint32_t surface, int32_t hx, int32_t hy) {
    begin(g_pointer, 0);
    u32(g_entered);
    u32(surface);
    u32((uint32_t)hx);
    u32((uint32_t)hy);
    out();
}

static void picture_gone(void) {
    if (g_cursor) {
        request(g_cursor, 0);
        dead(&g_cursor);
        drop_buffer(&g_cursor_is);
    }
}

int us_cursor(uint32_t shape, const uint32_t *px, int32_t w, int32_t h, int32_t hx, int32_t hy) {
    buf_t b = {0};

    if (!g_pointer_on || g_state != 2) {
        return 1;                    /* it is said when it comes in */
    }
    if (shape) {
        if (g_shape) {
            begin(g_shape, 1);
            u32(g_entered);
            u32(shape);
            out();
            picture_gone();
        }
        return g_shape != 0u;
    }
    if (px && !g_cursor) {
        g_cursor = object(K_SURFACE, NULL);
        if (g_cursor) {
            begin(g_compositor, 0);
            u32(g_cursor);
            out();
        }
    }
    if (!px || !g_cursor || !make_buffer(NULL, &b, w, h)) {
        point_with(0, 0, 0);
        picture_gone();
        return 1;
    }
    for (int32_t i = 0; i < w * h; i++) {   /* what does not cover is counted for less, as the format wants */
        const uint32_t c = px[i], a = c >> 24;

        b.px[i] = a << 24 | (c >> 16 & 0xFFu) * a / 255u << 16 | (c >> 8 & 0xFFu) * a / 255u << 8 | (c & 0xFFu) * a / 255u;
    }
    point_with(g_cursor, hx, hy);
    begin(g_cursor, 1);
    u32(b.id);
    u32(0);
    u32(0);
    out();
    begin(g_cursor, 9);
    u32(0);
    u32(0);
    u32((uint32_t)w);
    u32((uint32_t)h);
    out();
    request(g_cursor, 6);
    drop_buffer(&g_cursor_is);       /* the one before is not shown any more */
    g_cursor_is = b;
    return 1;
}

/* ---- a window ----------------------------------------------------------------------------- */

static void limits(us_t *s) {
    for (uint32_t op = 7; op <= 8u; op++) {   /* the most and the least */
        begin(s->toplevel, op);
        u32(s->sizable ? 0u : (uint32_t)s->canvas->w);
        u32(s->sizable ? 0u : (uint32_t)s->canvas->h);
        out();
    }
}

void us_title(us_t *s, const uint16_t *t) {
    char u[TITLE_MAX * 3u + 4u];
    uint32_t n = 0, i = 0;

    if (!s->toplevel) {
        return;                      /* nobody reads the title of one that pops up */
    }
    while (t && i < TITLE_MAX && t[i]) {
        uint32_t c = t[i++];

        if (c >= 0xD800u && c < 0xE000u) {
            if (c < 0xDC00u && t[i] >= 0xDC00u && t[i] < 0xE000u) {
                c = 0x10000u + ((c - 0xD800u) << 10) + (t[i++] - 0xDC00u);
            } else {
                c = 0xFFFDu;
            }
        }
        n += us_utf8(c, u + n);
    }
    begin(s->toplevel, 2);    text(u, n);
    out();
}

static int32_t side(int32_t v) { return v < 1 ? 1 : v > SIDE_MAX ? SIDE_MAX : v; }

/* A surface that has still to be told what it is: `role` gets the number of that. */
static us_t *surface(uint64_t wnd, int32_t w, int32_t h, int kind, uint32_t *role) {
    us_t *s = g_state == 2 ? uh_alloc(sizeof(*s)) : NULL;

    if (!s) {
        return NULL;
    }
    s->wnd = wnd;
    s->canvas = new_canvas(side(w), side(h), NULL);
    s->surface = object(K_SURFACE, s);
    s->xsurface = object(K_XSURFACE, s);
    *role = object(kind, s);
    if (!s->canvas || !s->surface || !s->xsurface || !*role) {
        const uint32_t made[3] = {s->surface, s->xsurface, *role};

        for (int i = 0; i < 3; i++) {   /* the compositor has heard of none of them */
            if (made[i]) {
                g_obj[made[i]].kind = K_FREE;
            }
        }
        g_first_free = 2;
        canvas_put(s->canvas);
        uh_free(s);
        return NULL;
    }
    s->next = g_all;
    g_all = s;
    begin(g_compositor, 0);
    u32(s->surface);
    out();
    begin(g_wm, 2);
    u32(s->xsurface);
    u32(s->surface);
    out();
    return s;
}

us_t *us_new(uint64_t wnd, const uint16_t *title, int32_t w, int32_t h, int framed, int sizable, us_t *parent) {
    uint32_t role;
    us_t *s = surface(wnd, w, h, K_TOPLEVEL, &role);

    if (!s) {
        return NULL;
    }
    s->toplevel = role;
    s->sizable = sizable;
    begin(s->xsurface, 1);
    u32(s->toplevel);
    out();
    us_title(s, title);
    begin(s->toplevel, 3);           /* what a panel groups it by */
    text("windows-program", 15);
    out();
    if (parent && parent->toplevel) {
        begin(s->toplevel, 1);
        u32(parent->toplevel);
        out();
    }
    if (g_decorations && (s->decoration = object(K_DECORATION, s)) != 0u) {
        begin(g_decorations, 1);
        u32(s->decoration);
        u32(s->toplevel);
        out();
        begin(s->decoration, 1);
        u32(framed ? 2u : 1u);       /* the compositor's, or the program's own, which is none */
        out();
    }
    limits(s);
    request(s->surface, 6);          /* without a picture: it is asked what size it is to be */
    us_touch(s, 0, 0, s->canvas->w, s->canvas->h);
    return s;
}

static void ask4(uint32_t id, uint32_t op, int32_t a, int32_t b, int32_t c, int32_t d, uint32_t n) {
    const int32_t v[4] = {a, b, c, d};

    begin(id, op);
    for (uint32_t i = 0; i < n; i++) {
        u32((uint32_t)v[i]);
    }
    out();
}

us_t *us_pop(uint64_t wnd, int32_t w, int32_t h, us_t *parent, const us_by_t *by) {
    uint32_t role, place;
    us_t *s;
    us_by_t in = *by;                /* the part of it in the parent's picture: no more may be named */

    if (!parent->xsurface || !parent->shown || !(place = object(K_POSITIONER, NULL))) {
        return NULL;
    }
    s = surface(wnd, w, h, K_POPUP, &role);
    if (!s) {
        g_obj[place].kind = K_FREE;  /* nobody heard of it */
        g_first_free = 2;
        return NULL;
    }
    s->popup = role;
    s->parent = parent;
    s->by = *by;
    in.x = in.x < 0 ? 0 : in.x >= parent->canvas->w ? parent->canvas->w - 1 : in.x;
    in.y = in.y < 0 ? 0 : in.y >= parent->canvas->h ? parent->canvas->h - 1 : in.y;
    in.w = in.w < 1 ? 1 : in.w > parent->canvas->w - in.x ? parent->canvas->w - in.x : in.w;
    in.h = in.h < 1 ? 1 : in.h > parent->canvas->h - in.y ? parent->canvas->h - in.y : in.h;
    begin(g_wm, 1);
    u32(place);
    out();
    ask4(place, 1, s->canvas->w, s->canvas->h, 0, 0, 2);
    ask4(place, 2, in.x, in.y, in.w, in.h, 4);
    ask4(place, 3, by->right ? 7 : 6, 0, 0, 0, 1);        /* from its corner above right, or below left */
    ask4(place, 4, 8, 0, 0, 0, 1);                         /* on to the right and down */
    ask4(place, 5, by->right ? 4 | 2 : 8 | 1, 0, 0, 0, 1); /* or to the other side, and slid along */
    ask4(place, 6, by->right ? by->x + by->w - in.x - in.w : by->x - in.x,
         by->right ? by->y - in.y : by->y + by->h - in.y - in.h, 0, 0, 2);
    begin(s->xsurface, 2);
    u32(s->popup);
    u32(parent->xsurface);
    u32(place);
    out();
    request(place, 0);
    dead(&place);
    request(s->surface, 6);
    us_touch(s, 0, 0, s->canvas->w, s->canvas->h);
    return s;
}

int us_stands(const us_t *s, int32_t w, int32_t h, const us_by_t *by) {
    return s->surface && s->popup && s->canvas->w == side(w) && s->canvas->h == side(h) && s->by.x == by->x && s->by.y == by->y &&
           s->by.w == by->w && s->by.h == by->h && s->by.right == by->right;
}

/* What the compositor has of it goes, and first what popped up from it. */
static void unmake(us_t *s) {
    if (!s->surface) {
        return;
    }
    for (us_t *c = g_all; c; c = c->next) {
        if (c->parent == s) {
            unmake(c);
            c->parent = NULL;
        }
    }
    g_pointer_on = g_pointer_on == s ? NULL : g_pointer_on;
    g_keys_on = g_keys_on == s ? NULL : g_keys_on;
    if (s->decoration) {
        request(s->decoration, 0);
    }
    request(s->popup ? s->popup : s->toplevel, 0);
    request(s->xsurface, 0);
    request(s->surface, 0);
    dead(&s->decoration);
    dead(&s->popup);
    dead(&s->toplevel);
    dead(&s->xsurface);
    dead(&s->surface);
    dead(&s->frame);
    drop_buffer(&s->buf[0]);
    drop_buffer(&s->buf[1]);
}

void us_free(us_t *s) {
    us_t **at = &g_all;

    if (!s) {
        return;
    }
    unmake(s);
    while (*at && *at != s) {
        at = &(*at)->next;
    }
    if (*at) {
        *at = s->next;
    }
    canvas_put(s->canvas);
    uh_free(s);
}

void us_resize(us_t *s, int32_t w, int32_t h) {
    canvas_t *c;

    w = side(w);
    h = side(h);
    if (w == s->canvas->w && h == s->canvas->h) {
        return;
    }
    c = new_canvas(w, h, s->canvas);
    if (!c) {
        return;
    }
    canvas_put(s->canvas);
    s->canvas = c;
    for (int i = 0; i < 2; i++) {
        if (s->buf[i].id && !s->buf[i].busy) {
            drop_buffer(&s->buf[i]);
        }
    }
    if (!s->sizable && s->toplevel) {
        limits(s);
    }
    us_touch(s, 0, 0, w, h);
}

void us_state(us_t *s, int how) {
    if (how == s->state || !s->toplevel) {
        return;
    }
    if (how == US_MINIMIZED) {
        request(s->toplevel, 13);
    } else if (how == US_MAXIMIZED) {
        request(s->toplevel, 9);
    } else if (s->state == US_MAXIMIZED) {
        request(s->toplevel, 10);
    }
    s->state = how;
}

static void acknowledge(us_t *s) {
    begin(s->xsurface, 4);
    u32(s->serial);
    out();
    s->configured = 1;
    s->waiting = 0;
}

void us_agree(us_t *s) {
    if (s->waiting) {
        acknowledge(s);
        us_touch(s, 0, 0, s->canvas->w, s->canvas->h);
    }
}

/* ---- what the compositor says ------------------------------------------------------------- */

/* It is gone: what is drawn is drawn nowhere, and the program is not told, as it has no
 * word for it. */
static void over(void) {
    g_state = 3;
    g_pointer_on = g_keys_on = NULL;
    if (g_started) {
        uh_wake(g_started);
    }
}

static int is(const uint8_t *s, uint32_t n, const char *want) {
    uint32_t i = 0;

    while (i < n && want[i] && s[i] == (uint8_t)want[i]) {
        i++;
    }
    return i < n && !want[i] && !s[i];
}

static uint32_t word(const uint8_t *b, uint32_t i) {
    b += (size_t)i * 4u;
    return (uint32_t)b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 | (uint32_t)b[3] << 24;
}

static uint32_t bind_to(uint32_t name, const char *iface, uint32_t version, int kind) {
    uint32_t id = object(kind, NULL);

    begin(2, 0);
    u32(name);
    text(iface, length(iface));
    u32(version);
    u32(id);
    out();
    return id;
}

static void global(const uint8_t *b, uint32_t words) {
    static const struct { const char *name; uint32_t most; int kind; uint32_t *id; } want[] = {
        {"wl_compositor", 4, K_COMPOSITOR, &g_compositor}, {"wl_shm", 1, K_SHM, &g_shm},
        {"xdg_wm_base", 1, K_WM, &g_wm}, {"wl_seat", 5, K_SEAT, &g_seat}, {"wl_output", 2, K_OUTPUT, NULL},
        {"zxdg_decoration_manager_v1", 1, K_DECORATIONS, &g_decorations},
        {"wp_cursor_shape_manager_v1", 1, K_SHAPES, &g_shapes},
        {"wl_data_device_manager", 1, K_CLIPS, &g_clips}};
    uint32_t n, version;

    if (words < 4u || (n = word(b, 1)) == 0u || n > (words - 3u) * 4u) {
        return;
    }
    version = word(b, 2u + (n + 3u) / 4u);
    for (size_t i = 0; i < sizeof(want) / sizeof(want[0]); i++) {
        if (is(b + 8, n, want[i].name) && !(want[i].id && *want[i].id)) {
            uint32_t id = bind_to(word(b, 0), want[i].name, version < want[i].most ? version : want[i].most, want[i].kind);

            if (want[i].id) {
                *want[i].id = id;
            }
        }
    }
}

static void capabilities(uint32_t seat, uint32_t caps) {
    if ((caps & 1u) && !g_pointer) {
        g_pointer = object(K_POINTER, NULL);
        begin(seat, 0);
        u32(g_pointer);
        out();
        if (g_shapes) {
            g_shape = object(K_SHAPE, NULL);
            begin(g_shapes, 1);
            u32(g_shape);
            u32(g_pointer);
            out();
        }
    }
    if ((caps & 2u) && !g_keyboard) {
        g_keyboard = object(K_KEYBOARD, NULL);
        begin(seat, 1);
        u32(g_keyboard);
        out();
    }
}

static us_t *of(uint32_t id, int kind) { return id < OBJECTS && g_obj[id].kind == kind ? g_obj[id].s : NULL; }

/* 24.8 fixed point, towards minus infinity. */
static int32_t whole(uint32_t v) { return (int32_t)v >= 0 ? (int32_t)v / 256 : -((255 - (int32_t)v) / 256); }

/* ---- the clipboard ------------------------------------------------------------------------ */

static uint64_t take_handle(void) {
    const uint64_t h = g_withs ? g_with[0] : 0u;

    if (g_withs) {
        g_withs--;
        for (uint32_t i = 0; i < g_withs; i++) {
            g_with[i] = g_with[i + 1u];
        }
    }
    return h;
}

/* Ours is there from now on. It takes the number of something the user did, and waits for
 * one: a program that nobody has touched does not take the clipboard from who uses it. */
static void clip_out(void) {
    const int what = g_clip_due;
    uint32_t at = 0;

    if (what < 0 || !g_clip || !g_serial) {
        return;
    }
    g_clip_due = -1;
    g_source = what == US_CLIP_EMPTY ? 0u : object(K_SOURCE, NULL);   /* the last one is called off, and goes then */
    if (g_source) {
        static const char k_what[] = "application/x-giano-clipboard-";
        uint64_t v = (uint64_t)uh_pid() << 24 | (++g_marks & 0xFFFFFFu);

        begin(g_clips, 0);
        u32(g_source);
        out();
        for (; k_what[at]; at++) {
            g_mark[at] = k_what[at];
        }
        for (; v && at < sizeof(g_mark) - 1u; v >>= 6) {
            g_mark[at++] = (char)('0' + (v & 0x3Fu));
        }
        g_mark[at] = 0;
        for (uint32_t i = 0; i < 4u; i++) {
            const char *name = i < 3u ? k_text[i] : g_mark;

            if (i == 3u || what == US_CLIP_TEXT) {
                begin(g_source, 0);
                text(name, length(name));
                out();
            }
        }
    }
    begin(g_clip, 1);
    u32(g_source);
    u32(g_serial);
    out();
    begin(1, 0);                     /* what is said until this is answered was said before it */
    u32(object(K_SETTLED, NULL));
    out();
    g_settling++;
}

void us_clip_set(int what) {
    g_clip_due = what;
    clip_out();
}

static offer_t *offer_of(uint32_t id) {
    for (uint32_t i = 0; i < OFFERS; i++) {
        if (g_offer[i].id == id) {
            return &g_offer[i];
        }
    }
    return NULL;
}

static void drop_offer(uint32_t *id) {
    offer_t *o = *id ? offer_of(*id) : NULL;

    if (o) {
        request(o->id, 2);
        *o = (offer_t){0};
    }
    *id = 0;
}

uint64_t us_clip_ask(void) {
    const offer_t *o = g_selected ? offer_of(g_selected) : NULL;

    if (!o || !o->text || g_state != 2) {
        return 0;
    }
    begin(o->id, 1);
    text(k_text[o->text - 1u], length(k_text[o->text - 1u]));
    g_msg[1] |= (g_len * 4u) << 16;
    return uh_screen_ask(g_msg, g_len * 4u);
}

static void used(uint32_t serial) {
    g_serial = serial;
    clip_out();
}

/* The number of something of the clipboard's, from what the compositor says. */
static void clip(uint32_t op, const uint8_t *b, uint32_t n) {
    const offer_t *o;
    offer_t *room;

    if (op == 0u && n >= 1u) {       /* one is coming: what of, it says next */
        room = offer_of(0);
        if (room) {
            *room = (offer_t){.id = word(b, 0)};
        } else {
            request(word(b, 0), 2);
        }
    } else if (op == 1u && n >= 5u) {   /* something dragged over a window of ours: nobody here takes it */
        drop_offer(&g_dragged);
        g_dragged = word(b, 4);
    } else if (op == 2u || op == 4u) {
        drop_offer(&g_dragged);
    } else if (op == 5u && n >= 1u) {
        drop_offer(&g_selected);
        g_selected = word(b, 0);
        o = g_selected ? offer_of(g_selected) : NULL;
        if (!(o && o->ours) && !g_settling && g_clip_due < 0) {
            user_clip_theirs(o && o->text);
        }
    }
}

static void offered(offer_t *o, const uint8_t *b, uint32_t n) {
    const uint32_t len = n ? word(b, 0) : 0u;

    if (!len || len > (n - 1u) * 4u) {
        return;
    }
    for (uint32_t i = 3; i--;) {
        if (is(b + 4, len, k_text[i]) && (!o->text || o->text > i + 1u)) {
            o->text = (uint8_t)(i + 1u);
        }
    }
    o->ours |= g_mark[0] && is(b + 4, len, g_mark);
}

static void source(uint32_t id, uint32_t op) {
    uint64_t pipe;

    if (op == 1u) {
        pipe = take_handle();
        if (pipe && id == g_source) {
            user_clip_wanted(pipe);
        } else if (pipe) {
            uh_close(pipe);
        }
    } else if (op == 2u) {           /* somebody else's is there now */
        request(id, 1);
        if (id == g_source) {
            g_source = 0;
            user_clip_theirs(0);
        }
        dead(&id);
    }
}

static void pointer(uint32_t op, const uint8_t *b, uint32_t n) {
    if (op == 0u && n >= 4u) {
        g_pointer_on = of(word(b, 1), K_SURFACE);
        used(word(b, 0));
        g_entered = word(b, 0);
        if (g_pointer_on) {
            user_cursor_again();     /* without a word it is whatever it was */
            user_pointer(g_pointer_on->wnd, whole(word(b, 2)), whole(word(b, 3)));
        }
    } else if (op == 1u) {
        g_pointer_on = NULL;
        user_pointer(0, 0, 0);
    } else if (!g_pointer_on) {
        return;
    } else if (op == 2u && n >= 3u) {
        user_pointer(g_pointer_on->wnd, whole(word(b, 1)), whole(word(b, 2)));
    } else if (op == 3u && n >= 4u) {
        used(word(b, 0));
        user_button(word(b, 2), word(b, 3) != 0u);
    } else if (op == 4u && n >= 3u) {
        user_wheel((int32_t)(-(int64_t)(int32_t)word(b, 2) * 120 / (15 * 256)), word(b, 1) != 0u);
    }
}

static void keyboard(uint32_t op, const uint8_t *b, uint32_t n) {
    if (op == 0u) {                  /* what the keys are is known here: its map is not read */
        const uint64_t map = take_handle();

        if (map) {
            uh_close(map);
        }
    } else if (op == 1u && n >= 2u) {
        g_keys_on = of(word(b, 1), K_SURFACE);
        used(word(b, 0));
        if (g_keys_on) {
            user_focus(g_keys_on->wnd, 1);
        }
    } else if (op == 2u) {
        if (g_keys_on) {
            user_focus(g_keys_on->wnd, 0);
        }
        g_keys_on = NULL;
    } else if (op == 3u && n >= 4u && g_keys_on) {
        used(word(b, 0));
        user_key(word(b, 2), word(b, 3) != 0u);
    } else if (op == 4u && n >= 5u) {
        user_locks((word(b, 3) & 2u) != 0u, (word(b, 3) & 0x10u) != 0u);
    } else if (op == 5u && n >= 2u) {
        user_repeat((int32_t)word(b, 0), (int32_t)word(b, 1));
    }
}

static void asked(us_t *s, uint32_t serial) {
    const int32_t w = s->ask_w, h = s->ask_h;
    const int turned = s->ask_max != s->maxed;

    s->serial = serial;
    s->maxed = s->ask_max;
    if (turned) {                    /* somebody pressed the button the compositor drew */
        s->state = s->ask_max ? US_MAXIMIZED : US_NORMAL;
    }
    if ((w <= 0 || h <= 0 || (w == s->canvas->w && h == s->canvas->h)) && !turned) {
        acknowledge(s);
        show(s);
        return;
    }
    s->waiting = 1;                  /* its thread gives the program the new size first */
    user_asked(s->wnd, w > 0 ? side(w) : 0, h > 0 ? side(h) : 0, s->ask_max);
}

static void event(uint32_t id, uint32_t op, const uint8_t *b, uint32_t n) {
    us_t *s = id < OBJECTS ? g_obj[id].s : NULL;

    if (id >= THEIR_IDS) {
        offer_t *o = op == 0u ? offer_of(id) : NULL;

        if (o) {
            offered(o, b, n);
        }
        return;
    }
    switch (id < OBJECTS ? g_obj[id].kind : K_FREE) {   /* one of something gone is K_DEAD, and is nothing */
    case K_DISPLAY:
        if (op == 0u) {              /* an error of ours, and the connection ends with it */
            over();
        } else if (op == 1u && n >= 1u && word(b, 0) > 2u && word(b, 0) < OBJECTS) {
            id = word(b, 0);
            if (g_obj[id].kind == K_DEAD) {
                g_obj[id].kind = K_FREE;
                g_first_free = id < g_first_free ? id : g_first_free;
            }
        }
        break;
    case K_REGISTRY:
        if (op == 0u) {
            global(b, n);
        }
        break;
    case K_SYNC:
        g_obj[id].kind = K_DEAD;
        if (++g_syncs == 1) {
            if (g_clips && g_seat && (g_clip = object(K_CLIP, NULL)) != 0u) {
                begin(g_clips, 1);
                u32(g_clip);
                u32(g_seat);
                out();
            }
            sync_up();               /* the first brought what there is, the next what that says of itself */
        } else if (g_syncs == 2) {
            if (!g_compositor || !g_shm || !g_wm) {
                over();
                break;
            }
            g_state = 2;
            uh_wake(g_started);
        }
        break;
    case K_WM:
        if (op == 0u && n >= 1u) {
            begin(g_wm, 3);
            u32(word(b, 0));
            out();
        }
        break;
    case K_SEAT:
        if (op == 0u && n >= 1u) {
            capabilities(id, word(b, 0));
        }
        break;
    case K_OUTPUT:
        if (op == 1u && n >= 3u && (word(b, 0) & 1u)) {   /* the mode it is in, of those it has */
            user_screen_size(side((int32_t)word(b, 1)), side((int32_t)word(b, 2)));
        }
        break;
    case K_POINTER:
        pointer(op, b, n);
        break;
    case K_KEYBOARD:
        keyboard(op, b, n);
        break;
    case K_CLIP:
        clip(op, b, n);
        break;
    case K_SOURCE:
        source(id, op);
        break;
    case K_SETTLED:
        g_obj[id].kind = K_DEAD;
        g_settling--;
        break;
    case K_TOPLEVEL:
        if (op == 0u && n >= 3u) {
            const uint32_t states = word(b, 2) / 4u;

            s->ask_w = (int32_t)word(b, 0);
            s->ask_h = (int32_t)word(b, 1);
            s->ask_max = 0;
            for (uint32_t i = 0; i < states && 3u + i < n; i++) {
                s->ask_max |= word(b, 3u + i) == 1u || word(b, 3u + i) == 2u;
            }
        } else if (op == 1u) {
            user_close(s->wnd);
        }
        break;
    case K_POPUP:
        if (op == 0u && n >= 4u) {
            user_placed(s->wnd, (int32_t)word(b, 0), (int32_t)word(b, 1));
        } else if (op == 1u) {
            user_dismissed(s->wnd);
        }
        break;
    case K_XSURFACE:
        if (op == 0u && n >= 1u) {
            asked(s, word(b, 0));
        }
        break;
    case K_FRAME:
        g_obj[id].kind = K_DEAD;
        g_obj[id].s = NULL;
        s->frame = 0;
        show(s);
        break;
    case K_BUFFER:
        for (int i = 0; s && op == 0u && i < 2; i++) {
            if (s->buf[i].id == id) {
                s->buf[i].busy = 0;
                show(s);
                break;
            }
        }
        break;
    default:
        break;
    }
}

void us_input(const uint8_t *b, uint32_t n, const uint64_t *with, uint32_t k) {
    uint32_t at = 0;

    uh_lock();
    for (uint32_t i = 0; i < k; i++) {
        if (g_withs < sizeof(g_with) / sizeof(g_with[0])) {
            g_with[g_withs++] = with[i];
        } else {
            uh_close(with[i]);
        }
    }
    if (n == 0u) {
        over();
    }
    while (n != 0u && g_state != 3) {
        uint32_t take = sizeof(g_in) - g_have < n ? (uint32_t)sizeof(g_in) - g_have : n;

        for (uint32_t i = 0; i < take; i++) {
            g_in[g_have + i] = b[i];
        }
        g_have += take;
        b += take;
        n -= take;
        for (at = 0; g_state != 3 && g_have - at >= 8u;) {
            const uint32_t size = word(g_in + at, 1) >> 16;

            if (size < 8u || (size & 3u) || size > sizeof(g_in)) {
                over();
                break;
            }
            if (g_have - at < size) {
                break;
            }
            event(word(g_in + at, 0), word(g_in + at, 1) & 0xFFFFu, g_in + at + 8, size / 4u - 2u);
            at += size;
        }
        for (uint32_t i = at; i < g_have; i++) {
            g_in[i - at] = g_in[i];
        }
        g_have -= at;
    }
    while (g_state == 3 && g_withs) {
        uh_close(take_handle());
    }
    uh_unlock();
}

int us_start(void) {
    const uint32_t from = uh_now();
    int first, there;

    uh_lock();
    first = g_state == 0;
    if (first) {
        g_state = 1;
        g_started = uh_event();
        g_obj[1].kind = K_DISPLAY;
        g_obj[2].kind = K_REGISTRY;
    }
    uh_unlock();
    if (first) {
        there = uh_screen_open();
        uh_lock();
        if (!there || !g_started) {
            over();
        }
        begin(1, 1);
        u32(2);
        out();
        sync_up();
        uh_unlock();
    }
    for (;;) {
        uint32_t gone = uh_now() - from;

        uh_lock();
        there = g_state;
        if (there == 1 && gone >= START_MS) {
            over();                  /* it took the connection and says nothing */
        }
        uh_unlock();
        if (there != 1 || gone >= START_MS) {
            return there == 2;
        }
        uh_wait(g_started, gone + 50u < START_MS ? 50u : START_MS - gone);   /* others may be waiting too */
    }
}
