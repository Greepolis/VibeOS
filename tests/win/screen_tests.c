/* SPDX-License-Identifier: GPL-3.0-or-later */
/* user32 on a desktop (docs/abi/windows.md W9 step 3): window.c and screen.c as the DLL has
 * them, with a compositor of this file's at the other end. It holds the client to the
 * protocol - what it does wrong, a real one would end the connection for - and keeps what
 * would be on the screen: only what was said to have changed, as a real one may. Its events
 * arrive cut anywhere. */

#define _GNU_SOURCE
#include "user_machine.h"

#define WHITE 0xFFFFFFu

#define CHECK(cond, ...)                                       \
    do {                                                       \
        g_checks++;                                            \
        if (!(cond)) {                                         \
            g_fail++;                                          \
            printf("FAIL %s:%d: ", __func__, __LINE__);        \
            printf(__VA_ARGS__);                               \
            printf("\n");                                      \
        }                                                      \
    } while (0)

/* ---- the compositor ----------------------------------------------------------------------- */

enum { T_NONE, T_DISPLAY, T_REGISTRY, T_COMPOSITOR, T_SHM, T_WM, T_SEAT, T_OUTPUT, T_DECOS, T_SHAPES, T_SURFACE, T_XSURFACE,
       T_TOPLEVEL, T_DECO, T_POINTER, T_KEYBOARD, T_SHAPE, T_POOL, T_BUFFER, T_CALLBACK,
       T_POPUP, T_PLACER, T_CLIPS, T_CLIP, T_SOURCE, T_GONE };
#define IDS 4096u

typedef struct {
    int kind;
    uint32_t up;                     /* the surface of a role, the role of a surface */
    uint32_t *px;                    /* a pool's and a buffer's memory; what a surface shows */
    size_t size;
    int32_t w, h;
    uint32_t attached, shown, frame; /* a surface's: buffers, and the callback it waits with */
    int held;                        /* a buffer the compositor reads */
    int32_t dl, dt, dr, db;
    uint32_t sent, acked;            /* an xdg_surface's */
    int started, maximized, minimized, commits, deco;
    uint32_t parent, role;
    int32_t min_w, max_w;
    char title[200];
} thing_t;

static thing_t g_id[IDS];
static pthread_mutex_t g_wire = PTHREAD_MUTEX_INITIALIZER;
static uint8_t g_out[1 << 20];
static size_t g_out_n;
static int g_busy, g_stop, g_manual, g_refuse, g_shared, g_surfaces, g_pongs, g_max_asked;
static uint32_t g_serial = 100, g_pointer_id, g_keyboard_id, g_wm_id, g_arrow, g_arrow_for, g_picture;
static int32_t g_hot;

/* The clipboard: the program's device, what it set last and with which number, the names it
 * offers, and what of somebody else's it can have. */
#define THEIRS 0xFF000000u
static uint32_t g_clip_id, g_source_id, g_sets, g_set_serial, g_named, g_offers, g_offers_gone, g_last_gone;
static char g_names[8][64], g_asked[64];
static const char *g_answer;
static int g_silent, g_with[8], g_withs;
static pthread_t g_reader;

static void say(uint32_t id, uint32_t op, const uint32_t *v, uint32_t n) {
    uint32_t head[2] = {id, op | (n * 4u + 8u) << 16};

    memcpy(g_out + g_out_n, head, 8);
    for (uint32_t i = 0; i < n * 4u; i++) {
        g_out[g_out_n + 8u + i] = ((const uint8_t *)v)[i];
    }
    g_out_n += n * 4u + 8u;
}
#define SAY(id, op, ...) say(id, op, (const uint32_t[]){__VA_ARGS__}, sizeof((const uint32_t[]){__VA_ARGS__}) / 4u)

static void gone(uint32_t id) {
    memset(&g_id[id], 0, sizeof(g_id[id]));
    g_id[id].kind = T_GONE;          /* until the client can have read that it is */
    SAY(1, 1, id);
}

static uint32_t born(uint32_t id, int kind) {
    CHECK(id > 2u && id < IDS && g_id[id].kind == T_NONE, "a number in use, %u, for a %d", id, kind);
    memset(&g_id[id], 0, sizeof(g_id[id]));
    g_id[id].kind = kind;
    return id;
}

static int32_t g_push_x, g_push_y;   /* how far from where it is asked for one that pops up is put */

static void configure(uint32_t surface, int32_t w, int32_t h, int max) {
    uint32_t x = g_id[surface].up, t = g_id[x].role;

    g_id[x].sent = ++g_serial;
    if (g_id[t].kind == T_POPUP) {
        const thing_t *p = &g_id[t];

        SAY(t, 0, (uint32_t)(p->dl + g_push_x), (uint32_t)(p->dt + g_push_y), (uint32_t)p->w, (uint32_t)p->h);
        SAY(x, 0, g_serial);
        return;
    }
    if (max) {
        SAY(t, 0, (uint32_t)w, (uint32_t)h, 4, 1);
    } else {
        SAY(t, 0, (uint32_t)w, (uint32_t)h, 4, 4);
    }
    SAY(x, 0, g_serial);
}

static void release(uint32_t b) {
    if (b && g_id[b].kind == T_BUFFER && g_id[b].held) {
        g_id[b].held = 0;
        say(b, 0, NULL, 0);
    }
}

static void commit(uint32_t id) {
    thing_t *s = &g_id[id], *x = &g_id[s->up], *b = &g_id[s->attached];

    if (!s->up) {                    /* a pointer's: it has no role to be told a size by */
        CHECK(b->kind == T_BUFFER && g_picture == id, "shown as the pointer");
        free(s->px);
        s->px = calloc((size_t)b->w * (size_t)b->h, 4);
        memcpy(s->px, b->px, (size_t)b->w * (size_t)b->h * 4u);
        s->w = b->w;
        s->h = b->h;
        return;
    }
    if (!x->started) {
        CHECK(!s->attached, "a first commit has no picture");
        x->started = 1;
        configure(id, 0, 0, 0);
        return;
    }
    s->commits++;
    CHECK(x->acked != 0u, "nothing is shown before it answered what it was asked");
    CHECK(b->kind == T_BUFFER && !b->held, "a buffer, and not one that is being read");
    if (b->kind != T_BUFFER) {
        return;
    }
    if (b->w != s->w || b->h != s->h) {
        free(s->px);
        s->px = calloc((size_t)b->w * (size_t)b->h, 4);
        s->w = b->w;
        s->h = b->h;
        CHECK(s->dl == 0 && s->dt == 0 && s->dr == b->w && s->db == b->h, "another size is new all over");
    }
    for (int32_t y = s->dt; y < s->db && y < s->h; y++) {
        memcpy(s->px + y * s->w + s->dl, b->px + y * s->w + s->dl, (size_t)(s->dr - s->dl) * 4u);
    }
    s->dl = s->dt = s->dr = s->db = 0;
    b->held = 1;
    if (!g_manual) {
        release(s->shown);
    }
    s->shown = s->attached;
    if (!g_manual && s->frame) {
        SAY(s->frame, 0, 1);
        gone(s->frame);
        s->frame = 0;
    }
}

/* What the screen does when it is drawn: the last picture was seen, the one before is free. */
static void free_others(uint32_t surface) {
    for (uint32_t i = 0; i < IDS; i++) {
        if (g_id[i].kind == T_BUFFER && i != g_id[surface].shown) {
            release(i);
        }
    }
}

static void next_frame(uint32_t surface) {
    pthread_mutex_lock(&g_wire);
    free_others(surface);
    if (g_id[surface].frame) {
        SAY(g_id[surface].frame, 0, 1);
        gone(g_id[surface].frame);
        g_id[surface].frame = 0;
    }
    pthread_mutex_unlock(&g_wire);
}

static void bind_one(const uint32_t *v) {
    const char *name = (const char *)&v[2];
    uint32_t at = 2u + (v[1] + 3u) / 4u, id = v[at + 1u];
    static const struct { const char *n; int kind; } all[] = {
        {"wl_compositor", T_COMPOSITOR}, {"wl_shm", T_SHM}, {"xdg_wm_base", T_WM}, {"wl_seat", T_SEAT},
        {"wl_output", T_OUTPUT}, {"wl_data_device_manager", T_CLIPS}, {"zxdg_decoration_manager_v1", T_DECOS}, {"wp_cursor_shape_manager_v1", T_SHAPES}};

    for (size_t i = 0; i < sizeof(all) / sizeof(all[0]); i++) {
        if (!strcmp(name, all[i].n)) {
            born(id, all[i].kind);
            if (all[i].kind == T_SEAT) {
                SAY(id, 0, 3);
            } else if (all[i].kind == T_OUTPUT) {
                SAY(id, 1, 1, 1280, 800, 60000);
            } else if (all[i].kind == T_WM) {
                g_wm_id = id;
            }
            return;
        }
    }
    CHECK(0, "bound to %s", name);
}

static void offer(uint32_t name, const char *iface, uint32_t version) {
    uint32_t v[20] = {name, (uint32_t)strlen(iface) + 1u}, n = (v[1] + 3u) / 4u;

    memcpy(&v[2], iface, v[1]);
    v[2u + n] = version;
    say(2, 0, v, 3u + n);
}

static void pops(uint32_t xsurface, const uint32_t *v) {
    const thing_t *p = &g_id[v[2]], *up = &g_id[g_id[v[1]].up];
    thing_t *t = &g_id[born(v[0], T_POPUP)];

    CHECK(p->kind == T_PLACER && p->w > 0 && p->h > 0 && p->dr > p->dl && p->db > p->dt, "a place that is whole");
    CHECK(g_id[v[1]].kind == T_XSURFACE && g_id[v[1]].acked, "a parent that is on the screen");
    CHECK(p->dl >= 0 && p->dt >= 0 && p->dr <= up->w && p->db <= up->h, "beside something in its parent's picture");
    t->up = xsurface;
    t->parent = v[1];
    t->w = p->w;
    t->h = p->h;
    t->dl = p->min_w + (p->deco == 7 ? p->dr : p->dl);
    t->dt = p->max_w + (p->deco == 7 ? p->dt : p->db);
    g_id[xsurface].role = v[0];
}

/* What a compositor does with each request, by the kind of thing it is made to: `v` is its
 * arguments as they came, and the numbers are the protocol's opcodes. Each CHECK is an error
 * a real one answers by throwing the client out. */
static void asked_for(uint32_t id, uint32_t op, const uint32_t *v, uint64_t shared) {
    thing_t *t = &g_id[id < IDS ? id : 0u];

    if (id >= THEIRS) {
        CHECK(op == 2u && id < THEIRS + g_offers, "an offer is let go of");
        g_offers_gone++;
        g_last_gone = id;
        return;
    }

    /* Objects are made by the request that names their number: born() notes what each is. */
    switch (id == 1u ? T_DISPLAY : id == 2u ? T_REGISTRY : t->kind) {
    case T_DISPLAY:
        if (op == 1u) {
            offer(1, "wl_compositor", 6);
            offer(2, "wl_shm", 1);
            offer(3, "wl_data_device_manager", 3);
            offer(4, "xdg_wm_base", 5);
            offer(5, "wl_output", 4);
            offer(6, "wp_cursor_shape_manager_v1", 1);
            offer(7, "wl_seat", 8);
            offer(8, "zxdg_decoration_manager_v1", 1);
        } else {
            born(v[0], T_CALLBACK);
            SAY(v[0], 0, 0);
            gone(v[0]);
        }
        break;
    case T_REGISTRY: bind_one(v); break;
    case T_COMPOSITOR: born(v[0], T_SURFACE); g_surfaces++; break;
    case T_SHM:
        g_id[born(v[0], T_POOL)].px = (uint32_t *)(uintptr_t)shared;
        CHECK(shared != 0u, "memory comes with the pool");
        g_id[v[0]].size = v[1];
        break;
    case T_POOL:
        if (op == 0u) {
            thing_t *b = &g_id[born(v[0], T_BUFFER)];

            CHECK(v[1] == 0u && v[4] == v[2] * 4u && (size_t)v[4] * v[3] <= t->size && v[5] <= 1u, "a buffer inside its pool");
            b->px = t->px;
            b->w = (int32_t)v[2];
            b->h = (int32_t)v[3];
        } else {
            gone(id);
        }
        break;
    case T_BUFFER: gone(id); break;
    case T_WM:
        if (op == 1u) {
            born(v[0], T_PLACER);
        } else if (op == 2u) {
            g_id[born(v[0], T_XSURFACE)].up = v[1];
            g_id[v[1]].up = v[0];
        } else if (op == 3u) {
            g_pongs++;
        }
        break;
    case T_DECOS:
        if (op == 1u) {
            g_id[born(v[0], T_DECO)].up = v[1];
        }
        break;
    case T_DECO:
        if (op == 1u) {
            g_id[t->up].deco = (int)v[0];
        } else if (op == 0u) {
            CHECK(g_id[t->up].kind == T_TOPLEVEL, "the decoration goes before its window");
            gone(id);
        }
        break;
    case T_SURFACE:                  /* destroy, attach, damage, frame, commit */
        if (op == 0u) {
            CHECK(g_id[t->up].kind != T_XSURFACE, "a surface goes after its role");
            free(t->px);
            if (t->frame) {
                gone(t->frame);
            }
            gone(id);
            g_surfaces--;
        } else if (op == 1u) {
            CHECK(g_id[v[0]].kind == T_BUFFER, "attached is a buffer");
            t->attached = v[0];
        } else if (op == 9u) {
            t->dl = (int32_t)v[0];
            t->dt = (int32_t)v[1];
            t->dr = t->dl + (int32_t)v[2];
            t->db = t->dt + (int32_t)v[3];
        } else if (op == 3u) {
            CHECK(!t->frame, "one frame is waited for at a time");
            t->frame = born(v[0], T_CALLBACK);
        } else if (op == 6u) {
            commit(id);
        }
        break;
    case T_XSURFACE:
        if (op == 0u) {
            CHECK(g_id[t->role].kind != T_TOPLEVEL && g_id[t->role].kind != T_POPUP, "and its role after the window");
            gone(id);
        } else if (op == 1u) {
            g_id[born(v[0], T_TOPLEVEL)].up = id;
            t->role = v[0];
        } else if (op == 2u) {
            pops(id, v);
        } else if (op == 4u) {
            CHECK(v[0] > t->acked && v[0] <= t->sent, "it answers what it was asked: %u", v[0]);
            t->acked = v[0];
        }
        break;
    case T_PLACER:                   /* a size, a place to stand beside, its corner, which way, and how far off */
        if (op == 0u) {
            gone(id);
        } else if (op == 1u) {
            t->w = (int32_t)v[0];
            t->h = (int32_t)v[1];
        } else if (op == 2u) {
            t->dl = (int32_t)v[0];
            t->dt = (int32_t)v[1];
            t->dr = t->dl + (int32_t)v[2];
            t->db = t->dt + (int32_t)v[3];
        } else if (op == 3u) {
            t->deco = (int)v[0];
        } else if (op == 6u) {
            t->min_w = (int32_t)v[0];
            t->max_w = (int32_t)v[1];
        }
        break;
    case T_POPUP:
        for (uint32_t i = 0; i < IDS; i++) {
            CHECK(op != 0u || g_id[i].kind != T_POPUP || g_id[i].parent != t->up, "what popped up from it goes first");
        }
        gone(id);
        break;
    case T_TOPLEVEL:                 /* asking for a state is answered by a configure */
        if (op == 0u) {
            gone(id);
        } else if (op == 1u) {
            t->parent = v[0];
        } else if (op == 2u) {
            snprintf(t->title, sizeof(t->title), "%.199s", (const char *)&v[1]);
        } else if (op == 7u) {
            t->max_w = (int32_t)v[0];
        } else if (op == 8u) {
            t->min_w = (int32_t)v[0];
        } else if (op == 9u || op == 10u) {
            t->maximized = op == 9u;
            g_max_asked += op == 9u;
            configure(g_id[t->up].up, op == 9u ? 1280 : 0, op == 9u ? 780 : 0, op == 9u);
        } else if (op == 13u) {
            t->minimized = 1;
        }
        break;
    case T_SEAT:
        if (op == 0u) {
            g_pointer_id = born(v[0], T_POINTER);
        } else if (op == 1u) {
            g_keyboard_id = born(v[0], T_KEYBOARD);
        }
        break;
    case T_CLIPS:
        if (op == 0u) {
            born(v[0], T_SOURCE);
            g_named = 0;
        } else {
            CHECK(g_id[v[1]].kind == T_SEAT, "the clipboard of a seat");
            g_clip_id = born(v[0], T_CLIP);
        }
        break;
    case T_SOURCE:
        if (op == 0u && g_named < 8u) {
            snprintf(g_names[g_named++], 64, "%.63s", (const char *)&v[1]);
        } else if (op == 1u) {
            gone(id);
        }
        break;
    case T_CLIP:
        CHECK(op == 1u && (!v[0] || g_id[v[0]].kind == T_SOURCE) && v[1], "what is there from now on, and since when");
        g_source_id = v[0];
        g_set_serial = v[1];
        g_sets++;
        break;
    case T_SHAPES: born(v[0], T_SHAPE); break;
    case T_SHAPE: g_arrow = v[1]; g_arrow_for = v[0]; break;
    case T_POINTER:
        CHECK(op == 0u && v[0] == g_arrow_for && (!v[1] || g_id[v[1]].kind == T_SURFACE), "a picture for the pointer, since it came in");
        g_picture = v[1];
        g_hot = (int32_t)(v[2] << 8 | v[3]);
        break;

    default: CHECK(0, "a request %u to %u, which is a %d", op, id, t->kind); break;
    }
}

int uh_screen_send(uint64_t shared, const void *msg, uint32_t n) {
    uint32_t v[256];

    CHECK(g_held, "what is sent is sent under the lock");
    memcpy(v, msg, n);
    CHECK(n >= 8u && (n & 3u) == 0u && v[1] >> 16 == n, "a message is as long as it says");
    if (g_refuse) {
        return 0;
    }
    pthread_mutex_lock(&g_wire);
    asked_for(v[0], v[1] & 0xFFFFu, v + 2, shared);
    pthread_mutex_unlock(&g_wire);
    return 1;
}

uint64_t uh_screen_ask(const void *msg, uint32_t n) {
    uint32_t v[64];
    int p[2];

    CHECK(g_held, "what is asked for is asked for under the lock");
    memcpy(v, msg, n);
    CHECK(v[0] >= THEIRS && (v[1] & 0xFFFFu) == 1u && v[1] >> 16 == n, "an offer is asked for its text");
    snprintf(g_asked, sizeof(g_asked), "%.63s", (const char *)&v[3]);
    if (pipe(p) != 0) {
        return 0;
    }
    if (g_silent) {                  /* keeps the pipe, and says nothing */
        g_silent = p[1];
        g_skew += 5000u;
    } else {
        CHECK(write(p[1], g_answer, strlen(g_answer)) == (ssize_t)strlen(g_answer), "the text");
        close(p[1]);
    }
    return (uint64_t)p[0];
}

static void *reader(void *arg) {
    static uint8_t b[1 << 20];
    unsigned seed = 7;

    while (!g_stop) {
        size_t n, k;
        uint64_t with[8];
        uint32_t withs;

        pthread_mutex_lock(&g_wire);
        n = g_out_n;
        withs = n ? (uint32_t)g_withs : 0u;
        for (uint32_t i = 0; i < withs; i++) {
            with[i] = (uint64_t)g_with[i];
            g_withs--;
        }
        memcpy(b, g_out, n);
        g_out_n = 0;
        for (uint32_t i = 0; n && i < IDS; i++) {
            g_id[i].kind = g_id[i].kind == T_GONE ? T_NONE : g_id[i].kind;
        }
        g_busy = n != 0u;
        pthread_mutex_unlock(&g_wire);
        for (size_t at = 0; at < n; at += k) {   /* as a socket may cut it */
            k = (size_t)(rand_r(&seed) % 40) + 1u;
            k = k > n - at ? n - at : k;
            us_input(b + at, (uint32_t)k, with, at ? 0u : withs);
        }
        pthread_mutex_lock(&g_wire);
        g_busy = 0;
        pthread_mutex_unlock(&g_wire);
        nanosleep(&(struct timespec){0, 100000}, NULL);
    }
    return arg;
}

int uh_screen_open(void) { return pthread_create(&g_reader, NULL, reader, NULL) == 0; }

uint64_t uh_shared(size_t n, void **at) {
    *at = calloc(1, n);
    __sync_fetch_and_add(&g_shared, 1);
    return (uint64_t)(uintptr_t)*at;
}
void uh_shared_free(uint64_t shared, void *at) {
    CHECK(shared == (uint64_t)(uintptr_t)at, "the memory it was given");
    __sync_fetch_and_sub(&g_shared, 1);
    free(at);
}

/* ---- drawing, without gdi32 ---------------------------------------------------------------- */

typedef struct { uplace_t p; urect_t only; } pen_t;
static int32_t g_told_w;

void uh_screen_size(int32_t w, int32_t h) { g_told_w = w + h; }
void uh_idle(void) {}
uint64_t uh_ctlcolor(uint32_t msg, uint64_t dc) { (void)dc; return msg; }
void uh_frame(uint64_t wnd) { (void)wnd; }
uint64_t uh_menu_load(uint64_t inst, uint64_t name, int wide) { (void)inst, (void)name, (void)wide; return 0; }
void uh_menu_gone(uint64_t h) { (void)h; }
int32_t uh_menu_high(uint64_t h, uint64_t wnd, int32_t w) { (void)h, (void)wnd, (void)w; return 20; }
void uh_menu_loop(uint64_t wnd, int mouse, int64_t lp) { (void)wnd, (void)mouse, (void)lp; }
void uh_menu_end(uint64_t wnd) { (void)wnd; }
void uh_caret(uint64_t wnd, int on) { (void)wnd, (void)on; }
void uh_caret_gone(uint64_t wnd) { (void)wnd; }
void uh_track(uint64_t wnd, uint32_t hit, int64_t lp) { (void)wnd, (void)hit, (void)lp; }

uint64_t uh_dc(uint64_t wnd, const urect_t *only) {
    pen_t *d = calloc(1, sizeof(*d));

    d->only = only ? *only : (urect_t){-9999, -9999, 9999, 9999};
    if (!user_place(wnd, &d->p, 0)) {
        free(d);
        return 1;
    }
    return (uint64_t)(uintptr_t)d;
}

void uh_dc_done(uint64_t wnd, uint64_t dc) {
    pen_t *d = (pen_t *)(uintptr_t)dc;

    if (dc != 1u) {
        user_drawn(wnd, d->p.canvas, 0);
        uh_free(d->p.hidden);
        free(d);
    }
}

static int in(const urect_t *r, int32_t x, int32_t y) { return x >= r->left && x < r->right && y >= r->top && y < r->bottom; }

int uh_erase(uint64_t wnd, uint64_t dc, uint64_t brush) {
    pen_t *d = (pen_t *)(uintptr_t)dc;
    canvas_t *c = dc == 1u ? NULL : d->p.canvas;

    (void)wnd;
    for (int32_t y = c ? d->p.seen.top : 0; c && y < d->p.seen.bottom; y++) {
        for (int32_t x = d->p.seen.left; x < d->p.seen.right; x++) {
            int there = in(&d->only, x, y);

            for (uint32_t i = 0; i < d->p.n; i++) {
                there &= !in(&d->p.hidden[i], x, y);
            }
            if (there) {
                if (x + d->p.x < 0 || x + d->p.x >= c->w || y + d->p.y < 0 || y + d->p.y >= c->h) {
                    CHECK(0, "outside the picture: %d, %d", x, y);
                    return 0;
                }
                c->px[(y + d->p.y) * c->w + x + d->p.x] = (uint32_t)brush;
            }
        }
    }
    return 1;
}

/* ---- the program --------------------------------------------------------------------------- */

uint16_t RegisterClassW(const uclass_t *);
uint64_t CreateWindowExW(uint32_t, const uint16_t *, const uint16_t *, uint32_t, int32_t, int32_t, int32_t, int32_t, uint64_t, uint64_t, uint64_t, void *);
int64_t DefWindowProcW(uint64_t, uint32_t, uint64_t, int64_t), DispatchMessageW(const umsg_t *);
ubool_t PeekMessageW(umsg_t *, uint64_t, uint32_t, uint32_t, uint32_t), TranslateMessage(const umsg_t *);
ubool_t DestroyWindow(uint64_t), ShowWindow(uint64_t, int32_t), IsWindow(uint64_t), IsZoomed(uint64_t), IsIconic(uint64_t);
ubool_t SetWindowPos(uint64_t, uint64_t, int32_t, int32_t, int32_t, int32_t, uint32_t), SetWindowTextW(uint64_t, const uint16_t *);
ubool_t GetWindowRect(uint64_t, urect_t *), EnableWindow(uint64_t, ubool_t), AdjustWindowRectEx(urect_t *, uint32_t, ubool_t, uint32_t);
ubool_t InvalidateRect(uint64_t, const urect_t *, ubool_t), ReleaseCapture(void), ClientToScreen(uint64_t, upoint_t *);
uint64_t SetCapture(uint64_t), SetFocus(uint64_t), GetFocus(void), GetActiveWindow(void), SetParent(uint64_t, uint64_t);
int16_t GetKeyState(int32_t);

#define RED   0xFF0000u
#define GREEN 0x00FF00u
#define BLUE  0x0000FFu
#define WS_TILED 0x00CF0000u         /* WS_OVERLAPPEDWINDOW */

typedef struct { uint64_t wnd, wp; int64_t lp; uint32_t msg; } heard_t;
static heard_t g_heard[512];
static uint32_t g_n;
static int g_close_stays;
uint64_t SetClipboardData(uint32_t, uint64_t), GetClipboardData(uint32_t);
static const char *g_late;           /* what is given when it is asked for */

static int64_t proc(uint64_t wnd, uint32_t msg, uint64_t wp, int64_t lp) {
    if (g_n < 512u) {
        g_heard[g_n++] = (heard_t){wnd, wp, lp, msg};
    }
    if (msg == 0x305u && g_late) {   /* WM_RENDERFORMAT */
        const uint64_t h = uh_global(strlen(g_late) + 1u);

        strcpy((char *)(uintptr_t)h, g_late);
        CHECK(SetClipboardData((uint32_t)wp, h) == h, "given when asked");
    }
    if (msg == WM_CLOSE && g_close_stays) {
        return 0;
    }
    return DefWindowProcW(wnd, msg, wp, lp);
}

static const heard_t *heard(uint64_t wnd, uint32_t msg) {
    for (uint32_t i = g_n; i-- > 0u;) {
        if (g_heard[i].wnd == wnd && g_heard[i].msg == msg) {
            return &g_heard[i];
        }
    }
    return NULL;
}

static uint32_t times(uint32_t msg) {
    uint32_t n = 0;

    for (uint32_t i = 0; i < g_n; i++) {
        n += g_heard[i].msg == msg;
    }
    return n;
}

static void settle(void) {
    for (int quiet = 0, i = 0; quiet < 3 && i < 20000; i++) {
        pthread_mutex_lock(&g_wire);
        quiet = g_out_n == 0u && !g_busy ? quiet + 1 : 0;
        pthread_mutex_unlock(&g_wire);
        nanosleep(&(struct timespec){0, 50000}, NULL);
    }
}

static void run(void) {
    umsg_t m;

    for (int i = 0; i < 4; i++) {
        settle();
        while (PeekMessageW(&m, 0, 0, 0, 1)) {
            (void)TranslateMessage(&m);
            (void)DispatchMessageW(&m);
        }
    }
}

#define TELL(id, op, ...) do { pthread_mutex_lock(&g_wire); SAY(id, op, __VA_ARGS__); pthread_mutex_unlock(&g_wire); } while (0)

static uint32_t surface_called(const char *title) {
    for (uint32_t i = 0; i < IDS; i++) {
        if (g_id[i].kind == T_TOPLEVEL && !strcmp(g_id[i].title, title)) {
            return g_id[g_id[i].up].up;
        }
    }
    return 0;
}

static thing_t *top(uint32_t s) { return &g_id[g_id[g_id[s].up].role]; }

static uint32_t at(uint32_t s, int32_t x, int32_t y) {
    const thing_t *t = &g_id[s];

    return t->px && x < t->w && y < t->h ? t->px[y * t->w + x] : 0xDEADu;
}

static uint64_t window(const uint16_t *cls, const uint16_t *title, int32_t w, int32_t h, uint32_t style) {
    urect_t r = {0, 0, w, h};

    (void)AdjustWindowRectEx(&r, style, 0, 0);
    return CreateWindowExW(0, cls, title, style, 100, 50, r.right - r.left, r.bottom - r.top, 0, 0, 1, NULL);
}

static uint64_t child(const uint16_t *cls, uint64_t of, int32_t x, int32_t y, int32_t w, int32_t h) {
    return CreateWindowExW(0, cls, u"", WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS, x, y, w, h, of, 1, 1, NULL);
}

/* ---- the tests ------------------------------------------------------------------------------ */

static uint64_t g_main, g_kid;
static uint32_t g_s;

static void appears(void) {
    uclass_t c = {.style = CS_DBLCLKS, .proc = proc, .instance = 1, .brush = RED, .cls_name = u"red"};
    upoint_t p;

    CHECK(RegisterClassW(&c), "a class");
    c.brush = GREEN;
    c.cls_name = u"green";
    c.style = 0;
    CHECK(RegisterClassW(&c), "a class");
    c.brush = BLUE;
    c.cls_name = u"blue";
    CHECK(RegisterClassW(&c), "a class");
    g_main = window(u"red", u"Caf\u00e9 \u20ac \U0001F600", 300, 200, WS_TILED);
    CHECK(g_main && g_surfaces == 0, "a window that is not shown has no surface");
    p = user_screen();
    CHECK(p.x == 1280 && p.y == 800 && g_told_w == 2080, "the screen is the compositor's: %d by %d", p.x, p.y);
    (void)ShowWindow(g_main, 5);
    run();
    g_s = surface_called("Caf\xC3\xA9 \xE2\x82\xAC \xF0\x9F\x98\x80");
    CHECK(g_s && g_surfaces == 1, "one that is has, and its title");
    CHECK(g_id[g_s].w == 300 && g_id[g_s].h == 200, "the size of the client area: %d by %d", g_id[g_s].w, g_id[g_s].h);
    CHECK(top(g_s)->deco == 2 && top(g_s)->min_w == 0 && top(g_s)->max_w == 0, "framed by the compositor, and sizable");
    CHECK(at(g_s, 0, 0) == RED && at(g_s, 299, 199) == RED, "painted with its class's brush");
    (void)SetWindowTextW(g_main, u"main");
    CHECK(surface_called("main") == g_s, "another title");
}

static void children(void) {
    uint64_t over, out;

    g_kid = child(u"green", g_main, 20, 30, 50, 40);
    run();
    CHECK(at(g_s, 20, 30) == GREEN && at(g_s, 69, 69) == GREEN && at(g_s, 19, 30) == RED && at(g_s, 70, 69) == RED, "a child is in its parent's picture");
    over = child(u"blue", g_main, 50, 50, 50, 50);
    (void)SetWindowPos(over, 0, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
    run();
    CHECK(at(g_s, 50, 50) == BLUE && at(g_s, 49, 50) == GREEN, "the one on top is over the other");
    (void)InvalidateRect(g_kid, NULL, 1);
    run();
    CHECK(at(g_s, 60, 60) == BLUE, "also when what is under it is painted");
    (void)InvalidateRect(g_main, NULL, 1);
    run();
    CHECK(at(g_s, 60, 60) == BLUE && at(g_s, 21, 31) == GREEN, "and when their parent is");
    (void)SetWindowPos(over, 0, 100, 100, 0, 0, SWP_NOSIZE | SWP_NOZORDER);
    run();
    CHECK(at(g_s, 60, 60) == GREEN && at(g_s, 90, 90) == RED && at(g_s, 149, 149) == BLUE, "one that moves leaves what was under it");
    (void)ShowWindow(over, 0);
    run();
    CHECK(at(g_s, 149, 149) == RED, "as one that is hidden");
    (void)ShowWindow(over, 5);
    run();
    (void)DestroyWindow(over);
    run();
    CHECK(at(g_s, 149, 149) == RED, "or destroyed");
    out = child(u"blue", g_main, -10, 190, 20, 20);
    over = child(u"green", out, 5, -5, 10, 10);
    run();
    CHECK(at(g_s, 0, 190) == GREEN && at(g_s, 9, 199) == BLUE && at(g_s, 0, 189) == RED && at(g_s, 10, 195) == RED, "what is outside is cut, to the parent and its parent");
    (void)DestroyWindow(out);
    run();
    CHECK(!IsWindow(over) && at(g_s, 0, 195) == RED, "gone with all in it");
}

static void sizes(void) {
    const uint32_t x = g_id[g_s].up;
    uint64_t dc;
    int before;
    urect_t r;

    g_n = 0;
    pthread_mutex_lock(&g_wire);
    configure(g_s, 400, 250, 0);
    pthread_mutex_unlock(&g_wire);
    run();
    CHECK(heard(g_main, WM_SIZE) && heard(g_main, WM_SIZE)->lp == (250 << 16 | 400), "the program hears of the size the user gave it");
    CHECK(g_id[g_s].w == 400 && g_id[g_s].h == 250 && g_id[x].acked == g_id[x].sent, "and shows it, answered");
    CHECK(at(g_s, 399, 249) == RED && at(g_s, 21, 31) == GREEN, "painted whole");
    before = g_id[g_s].commits;
    pthread_mutex_lock(&g_wire);
    configure(g_s, 400, 250, 0);
    pthread_mutex_unlock(&g_wire);
    g_n = 0;
    run();
    CHECK(!times(WM_SIZE) && g_id[x].acked == g_id[x].sent && g_id[g_s].commits <= before + 1, "asked for the size it has it only says yes");
    (void)GetWindowRect(g_main, &r);
    pthread_mutex_lock(&g_wire);
    configure(g_s, 1280, 780, 1);
    pthread_mutex_unlock(&g_wire);
    settle();
    before = g_id[g_s].commits;
    dc = uh_dc(g_main, NULL);
    (void)uh_erase(g_main, dc, BLUE);
    uh_dc_done(g_main, dc);
    CHECK(g_id[g_s].commits == before && g_id[x].acked < g_id[x].sent, "what it was asked is not answered by a picture of the old size");
    run();
    CHECK(g_max_asked == 0, "nobody asks for what the user did");
    CHECK(IsZoomed(g_main) && g_id[g_s].w == 1280 && heard(g_main, WM_SIZE)->wp == 2u, "maximized by the user");
    (void)ShowWindow(g_main, 9);
    run();
    CHECK(!IsZoomed(g_main) && !top(g_s)->maximized && g_id[g_s].w == 400 && g_id[g_s].h == 250, "and back by the program: %d by %d", g_id[g_s].w, g_id[g_s].h);
    (void)ShowWindow(g_main, 3);
    run();
    CHECK(IsZoomed(g_main) && top(g_s)->maximized && g_id[g_s].w == 1280 && g_id[g_s].h == 780, "the other way round: %d by %d", g_id[g_s].w, g_id[g_s].h);
    pthread_mutex_lock(&g_wire);
    configure(g_s, 0, 0, 0);
    pthread_mutex_unlock(&g_wire);
    run();
    CHECK(!IsZoomed(g_main) && g_id[g_s].w == 400, "a size left to the program is the one it had: %d", g_id[g_s].w);
    (void)ShowWindow(g_main, 6);
    run();
    CHECK(IsIconic(g_main) && top(g_s)->minimized && g_id[g_s].w == 400, "minimized");
    TELL(g_keyboard_id, 1, 1, g_s, 0);
    run();
    CHECK(!IsIconic(g_main) && GetActiveWindow() == g_main, "and back when the user is in it again");
}

static void draw(uint32_t colour) {
    uint64_t dc = uh_dc(g_main, NULL);

    (void)uh_erase(g_main, dc, colour);
    uh_dc_done(g_main, dc);
}

static void frames(void) {
    int before;

    g_manual = 1;
    (void)InvalidateRect(g_main, NULL, 1);
    run();
    before = g_id[g_s].commits;
    pthread_mutex_lock(&g_wire);
    free_others(g_s);                /* there is one to draw in, and still */
    pthread_mutex_unlock(&g_wire);
    for (int i = 0; i < 5; i++) {
        draw(0x100u + (uint32_t)i);
    }
    run();
    CHECK(g_id[g_s].commits == before, "nothing is shown before the last picture was");
    next_frame(g_s);
    run();
    CHECK(g_id[g_s].commits == before + 1 && at(g_s, 200, 200) == 0x104u, "then the latest, once: %d, %x", g_id[g_s].commits - before, at(g_s, 200, 200));
    draw(BLUE);                      /* this one waits, and the window is smaller before it is shown */
    (void)SetWindowPos(g_main, 0, 0, 0, 300, 200, SWP_NOMOVE | SWP_NOZORDER);
    run();
    next_frame(g_s);
    run();
    CHECK(g_id[g_s].w < 300 && at(g_s, 200, 100) == RED, "smaller: %d, %x", g_id[g_s].w, at(g_s, 200, 100));
    (void)SetWindowPos(g_main, 0, 0, 0, 420, 320, SWP_NOMOVE | SWP_NOZORDER);
    next_frame(g_s);
    run();
    next_frame(g_s);
    g_manual = 0;
    (void)InvalidateRect(g_main, NULL, 1);
    run();
    next_frame(g_s);
    (void)InvalidateRect(g_main, &(urect_t){5, 5, 10, 10}, 1);
    run();
    CHECK(at(g_s, 200, 200) == RED && at(g_s, 21, 31) == GREEN, "a buffer that missed a picture has it too");
}

static void move_to(int32_t x, int32_t y) { TELL(g_pointer_id, 2, 0, (uint32_t)(x * 256), (uint32_t)(y * 256 + 128)); }
static void button(uint32_t code, int down) { TELL(g_pointer_id, 3, 1, 0, code, (uint32_t)down); }

/* icon.c's half: what the pointer is, said again whenever it comes in. */
uint64_t SetCursor(uint64_t h) { return h; }
void uh_props_gone(uint64_t wnd) { (void)wnd; }
void user_cursor_again(void) { (void)us_cursor(1, NULL, 0, 0, 0, 0); }

static void cursor_pictures(void) {
    static const uint32_t px[6] = {0xFFFF0000u, 0x80FFFFFFu, 0, 0xFF00FF00u, 0x00FFFFFFu, 0xFF0000FFu};
    const int had = (int)g_surfaces;
    uint32_t first;
    const thing_t *s;

    uh_lock();
    CHECK(us_cursor(4, NULL, 0, 0, 0, 0) && g_arrow == 4u, "a hand");
    CHECK(us_cursor(0, px, 3, 2, 1, 2) && g_picture && g_hot == (1 << 8 | 2), "a picture, and where it points");
    first = g_picture;
    s = &g_id[first];
    CHECK(s->w == 3 && s->h == 2 && s->px && s->px[0] == 0xFFFF0000u && s->px[1] == 0x80808080u && s->px[4] == 0u, "what covers by half is counted by half: %08x", s->px ? s->px[1] : 0u);
    CHECK(us_cursor(0, px, 2, 2, 0, 0) && g_picture == first && s->w == 2, "another, on the same surface");
    CHECK(us_cursor(0, NULL, 0, 0, 0, 0) && !g_picture && (int)g_surfaces == had, "and none, with nothing kept for it");
    CHECK(us_cursor(1, NULL, 0, 0, 0, 0) && g_arrow == 1u, "the arrow");
    uh_unlock();
}

static void mouse(void) {
    const heard_t *h;
    upoint_t o = {0, 0}, p;

    (void)ClientToScreen(g_main, &o);
    TELL(g_pointer_id, 0, 9, g_s, 5 * 256, 6 * 256);
    g_n = 0;
    run();
    h = heard(g_main, WM_MOUSEMOVE);
    CHECK(h && h->lp == (6 << 16 | 5) && g_arrow == 1u && g_arrow_for == 9u, "the pointer comes in, and is an arrow");
    cursor_pictures();
    p = user_cursor();
    CHECK(p.x == o.x + 5 && p.y == o.y + 6, "it is somewhere on the screen");
    g_n = 0;
    settle();
    for (int i = 0; i < 20; i++) {
        move_to(21 + i, 32);
    }
    run();
    h = heard(g_kid, WM_MOUSEMOVE);
    CHECK(h && times(WM_MOUSEMOVE) < 20u && h->lp == (2 << 16 | 20), "over a child it is the child's, where it is now: %u", times(WM_MOUSEMOVE));
    button(0x110, 1);
    button(0x110, 0);
    run();
    h = heard(g_kid, WM_LBUTTONDOWN);
    CHECK(h && h->wp == 1u && heard(g_kid, WM_LBUTTONDOWN + 1u) && heard(g_kid, WM_LBUTTONDOWN + 1u)->wp == 0u, "pressed and let go");
    button(0x110, 1);
    button(0x110, 0);
    run();
    CHECK(times(WM_LBUTTONDOWN) == 2u && times(WM_LBUTTONDOWN + 2u) == 0u, "twice, for a class that does not ask for double clicks");
    move_to(200, 100);
    g_n = 0;
    for (int i = 0; i < 6; i++) {
        button(0x110, !(i & 1));
    }
    run();
    CHECK(times(WM_LBUTTONDOWN) == 2u && times(WM_LBUTTONDOWN + 2u) == 1u && g_heard[g_n - 1u].msg == WM_LBUTTONDOWN + 1u, "the second of three is a double one where the class asks");
    (void)SetCapture(g_kid);
    move_to(-4, 10);
    run();
    h = heard(g_kid, WM_MOUSEMOVE);
    CHECK(h && (int16_t)h->lp == -24 && (int16_t)(h->lp >> 16) == -20, "captured, it is the child's wherever it goes");
    CHECK(user_cursor().x == o.x - 4 && user_cursor().y == o.y + 10, "left of the window: %d", user_cursor().x - o.x);
    (void)ReleaseCapture();
    (void)EnableWindow(g_kid, 0);
    g_n = 0;
    move_to(25, 35);
    button(0x111, 1);
    button(0x111, 0);
    button(0x113, 1);
    button(0x113, 0);
    run();
    CHECK(heard(g_main, WM_LBUTTONDOWN + 3u) && !heard(g_kid, WM_LBUTTONDOWN + 3u), "a disabled child leaves it to its parent");
    CHECK(heard(g_main, 0x20B) && heard(g_main, 0x20B)->wp == 0x10020u, "a button at the side says which");
    (void)EnableWindow(g_kid, 1);
    TELL(g_pointer_id, 4, 0, 0, (uint32_t)(15 * 256));
    TELL(g_pointer_id, 4, 0, 1, (uint32_t)(-15 * 256));
    run();
    h = heard(g_kid, WM_MOUSEWHEEL);
    CHECK(h && (int16_t)(h->wp >> 16) == -120 && h->lp == (int64_t)(uint32_t)((o.y + 35) << 16 | (o.x + 25)), "a notch towards the user, where on the screen");
    CHECK(heard(g_kid, WM_MOUSEHWHEEL) && (int16_t)(heard(g_kid, WM_MOUSEHWHEEL)->wp >> 16) == -120, "and to the left");
}

static void key(uint32_t code, int down) { TELL(g_keyboard_id, 3, 1, 0, code, (uint32_t)down); }

static void keys(void) {
    const heard_t *h;
    umsg_t m;

    (void)SetFocus(g_kid);
    TELL(g_keyboard_id, 5, 0, 300);
    g_n = 0;
    key(42, 1);
    key(30, 1);
    settle();
    CHECK(GetKeyState(0x10) >= 0 && (user_key_held(0x10) & 0x80), "the keyboard is ahead of what the program took");
    run();
    h = heard(g_kid, WM_KEYDOWN);
    CHECK(h && h->wp == 'A' && h->lp == (30 << 16 | 1), "a key goes to who has the focus");
    CHECK(GetKeyState(0x10) < 0 && GetKeyState(0xA0) < 0 && GetKeyState(0xA1) >= 0, "the left shift is down, and is shift");
    CHECK(heard(g_kid, WM_CHAR) && heard(g_kid, WM_CHAR)->wp == 'A', "and makes a capital");
    key(30, 0);
    key(42, 0);
    run();
    h = heard(g_kid, WM_KEYUP);
    CHECK(h && h->wp == 0x10u && ((uint64_t)h->lp >> 30 & 3u) == 3u && GetKeyState(0x10) >= 0, "up again");
    g_n = 0;
    key(30, 1);                      /* typed faster than the program takes it */
    key(30, 0);
    key(103, 1);
    key(103, 0);
    key(48, 1);
    key(48, 0);
    run();
    {
        char order[9];
        uint32_t k = 0;

        for (uint32_t i = 0; i < g_n && k < 8u; i++) {
            if (g_heard[i].msg == WM_KEYDOWN || g_heard[i].msg == WM_CHAR) {
                order[k++] = g_heard[i].msg == WM_CHAR ? (char)g_heard[i].wp : '.';
            }
        }
        order[k] = 0;
        CHECK(!strcmp(order, ".a..b"), "each letter before the key after it: %s", order);
    }
    g_n = 0;
    key(103, 1);
    key(103, 0);
    key(56, 1);
    key(33, 1);
    key(33, 0);
    key(56, 0);
    run();
    CHECK(heard(g_kid, WM_KEYDOWN) && heard(g_kid, WM_KEYDOWN)->lp == (1 << 24 | 0x48 << 16 | 1), "an arrow is an extended key");
    CHECK(heard(g_kid, WM_SYSKEYDOWN) && heard(g_kid, WM_SYSKEYDOWN)->wp == 'F' && (heard(g_kid, WM_SYSKEYDOWN)->lp >> 29 & 1), "with Alt it is the system's");
    TELL(g_keyboard_id, 4, 2, 0, 0, 2 | 0x10, 0);
    g_n = 0;
    key(30, 1);
    key(30, 0);
    key(71, 1);
    key(71, 0);
    run();
    CHECK(heard(g_kid, WM_CHAR) && heard(g_kid, WM_CHAR)->wp == '7' && g_heard[1].wp == 'A' && (GetKeyState(0x14) & 1), "the locks are the compositor's: %u", (unsigned)g_heard[1].wp);
    TELL(g_keyboard_id, 4, 2, 0, 0, 0, 0);
    TELL(g_keyboard_id, 5, 50, 20);
    g_n = 0;
    key(48, 1);
    settle();
    for (int i = 0; i < 400 && times(WM_KEYDOWN) < 4u; i++) {
        nanosleep(&(struct timespec){0, 2000000}, NULL);
        while (PeekMessageW(&m, 0, 0, 0, 1)) {
            (void)DispatchMessageW(&m);
        }
    }
    CHECK(times(WM_KEYDOWN) >= 4u && (heard(g_kid, WM_KEYDOWN)->lp >> 30 & 1), "one that is held comes again");
    key(48, 0);
    run();
    g_n = 0;
    nanosleep(&(struct timespec){0, 60000000}, NULL);
    run();
    CHECK(times(WM_KEYDOWN) == 0u, "until it is let go");
    key(42, 1);
    run();
    g_n = 0;
    TELL(g_keyboard_id, 2, 2, g_s);
    run();
    CHECK(heard(g_kid, WM_KILLFOCUS) && heard(g_main, WM_ACTIVATE) && heard(g_main, WM_ACTIVATE)->wp == 0u && heard(g_main, WM_ACTIVATE) < heard(g_kid, WM_KILLFOCUS) && GetFocus() == 0u, "the user goes elsewhere");
    CHECK(GetKeyState(0x10) >= 0 && !(user_key_held(0x10) & 0x80), "and no key is down here");
    key(30, 1);
    run();
    CHECK(times(WM_KEYDOWN) == 0u, "nor heard");
    TELL(g_keyboard_id, 1, 3, g_s, 0);
    run();
    CHECK(GetActiveWindow() == g_main && GetFocus() == g_main, "and comes back");
}

/* ---- the clipboard ---------------------------------------------------------------------------- */

ubool_t OpenClipboard(uint64_t), CloseClipboard(void), EmptyClipboard(void), IsClipboardFormatAvailable(uint32_t);
ubool_t AddClipboardFormatListener(uint64_t), RemoveClipboardFormatListener(uint64_t);
uint64_t GetClipboardOwner(void);
uint32_t EnumClipboardFormats(uint32_t), GetClipboardSequenceNumber(void);

static uint64_t given(const char *s) {
    const uint64_t h = uh_global(strlen(s) + 1u);

    strcpy((char *)(uintptr_t)h, s);
    return h;
}

static void copies(uint64_t wnd, uint32_t fmt, const char *s) {
    CHECK(OpenClipboard(wnd) && EmptyClipboard(), "opened");
    (void)SetClipboardData(fmt, s ? given(s) : 0u);
    CHECK(CloseClipboard(), "and closed");
    settle();
}

static void say_text(uint32_t id, uint32_t op, const char *s) {
    uint32_t v[20] = {(uint32_t)strlen(s) + 1u};

    memcpy(&v[1], s, v[0]);
    say(id, op, v, 1u + (v[0] + 3u) / 4u);
}

/* Another offer, of these names, and it is what is there. */
static uint32_t theirs(const char *const *names, int pick) {
    uint32_t id;

    pthread_mutex_lock(&g_wire);
    id = THEIRS + g_offers++;
    SAY(g_clip_id, 0, id);
    for (; *names; names++) {
        say_text(id, 0, *names);
    }
    if (pick) {
        SAY(g_clip_id, 5, id);
    }
    pthread_mutex_unlock(&g_wire);
    settle();
    return id;
}

/* Somebody pastes: what they read. */
static const char *pasted(uint32_t from, const char *name) {
    static char b[200];
    size_t n = 0;
    ssize_t k;
    int p[2];

    memset(b, 0, sizeof(b));
    CHECK(pipe(p) == 0, "a pipe");
    pthread_mutex_lock(&g_wire);
    say_text(from, 1, name);
    g_with[g_withs++] = p[1];
    pthread_mutex_unlock(&g_wire);
    settle();
    for (int i = 0; i < 200 && g_threads; i++) {   /* the owner may be asked, and that is this thread */
        run();
        nanosleep(&(struct timespec){0, 500000}, NULL);
    }
    while ((k = read(p[0], b + n, sizeof(b) - 1u - n)) > 0) {
        n += (size_t)k;
    }
    close(p[0]);
    return b;
}

static int is_wide(uint64_t h, const uint16_t *s) {
    const uint16_t *t = (const uint16_t *)(uintptr_t)h;
    size_t i = 0;

    while (t && t[i] && t[i] == s[i]) {
        i++;
    }
    return t && !t[i] && !s[i];
}

/* What a program sets before anybody has touched it waits for that. */
static void clip_early(void) {
    copies(0, 1, "early");
    CHECK(!g_sets && IsClipboardFormatAvailable(13), "nothing was done yet to take it with: %u", g_sets);
}

static void clip_theirs(void) {
    static const char *const text[] = {"image/png", "text/plain", "text/plain;charset=utf-8", NULL}, *const plain[] = {"UTF8_STRING", NULL},
                            *const none[] = {"image/png", NULL};
    const uint32_t seq = GetClipboardSequenceNumber();
    uint32_t id, gone_, f = 0, n = 0;
    uint64_t h;

    CHECK(AddClipboardFormatListener(g_main) && !AddClipboardFormatListener(g_main), "who hears of changes does so once");
    g_n = 0;
    g_answer = "caff\303\250 \360\237\230\200\nuno\r\ndue \377\300\201\355\240\200.";
    id = theirs(text, 1);
    gone_ = g_offers_gone;
    run();
    CHECK(heard(g_main, 0x31D) && GetClipboardSequenceNumber() != seq && !GetClipboardOwner(), "somebody else's is there");
    CHECK(OpenClipboard(g_main), "opened");
    while ((f = EnumClipboardFormats(f)) != 0u) {
        n |= 1u << f;
    }
    CHECK(n == (1u << 13 | 1u << 1 | 1u << 7 | 1u << 16) && !g_asked[0], "text in its forms, and nobody was asked for it: %x", n);
    h = GetClipboardData(1);
    CHECK(h && !strcmp((const char *)(uintptr_t)h, "caff\350 ??\r\nuno\r\ndue \?\?\?\?."), "as Windows writes it: %s", h ? (const char *)(uintptr_t)h : "");
    CHECK(!strcmp(g_asked, "text/plain;charset=utf-8"), "asked for the best it has: %s", g_asked);
    CHECK(is_wide(GetClipboardData(13), u"caff\u00e8 \U0001F600\r\nuno\r\ndue \uFFFD\uFFFD\uFFFD\uFFFD."), "and in full");
    h = GetClipboardData(7);
    CHECK(h && ((const uint8_t *)(uintptr_t)h)[4] == 0x8Au && GetClipboardData(13) == GetClipboardData(13), "in the old one, and once it is here it stays");
    g_answer = "new\303.";
    (void)theirs(plain, 1);
    CHECK(g_last_gone == id && g_offers_gone == gone_ + 1u, "the offer before is let go of");
    CHECK(is_wide(GetClipboardData(13), u"caff\u00e8 \U0001F600\r\nuno\r\ndue \uFFFD\uFFFD\uFFFD\uFFFD."), "while it is open it does not change");
    (void)CloseClipboard();
    CHECK(OpenClipboard(0) && is_wide(GetClipboardData(13), u"new\uFFFD.") && !strcmp(g_asked, "UTF8_STRING"), "and then it does");
    (void)CloseClipboard();
    (void)theirs(text, 1);
    g_silent = 1;
    CHECK(OpenClipboard(0) && !GetClipboardData(13), "nobody is waited for without end");
    (void)CloseClipboard();
    close(g_silent);
    g_silent = 0;
    (void)theirs(none, 1);
    CHECK(!IsClipboardFormatAvailable(13) && !IsClipboardFormatAvailable(1), "a picture is no text");
    id = theirs(text, 0);            /* dragged over a window, and off it */
    TELL(g_clip_id, 1, 5, g_s, 0, 0, id);
    TELL(g_clip_id, 2, 0);
    settle();
    CHECK(g_last_gone == id && !IsClipboardFormatAvailable(13), "what is dragged is not the clipboard");
    CHECK(RemoveClipboardFormatListener(g_main) && !RemoveClipboardFormatListener(g_main), "and who listened does not any more");
}

static void clip_ours(void) {
    const char *mine[8];
    uint32_t was, seq, sets = g_sets;

    key(30, 1);
    key(30, 0);
    settle();
    g_serial += 5u;
    TELL(g_keyboard_id, 3, g_serial, 0, 30, 1);
    TELL(g_keyboard_id, 3, g_serial, 0, 30, 0);
    settle();
    copies(g_main, 1, "perch\351\r\nno\r");
    was = g_source_id;
    CHECK(g_sets == sets + 1u && was && g_set_serial == g_serial, "the desktop is told, with the number of the last key");
    CHECK(g_named == 4u && !strcmp(g_names[0], "text/plain;charset=utf-8") && !strncmp(g_names[3], "application/x-giano-clipboard-", 30), "that it is text, and ours");
    CHECK(!strcmp(pasted(was, "UTF8_STRING"), "perch\303\251\nno\r"), "somebody reads it: %s", pasted(was, "UTF8_STRING"));
    seq = GetClipboardSequenceNumber();
    for (uint32_t i = 0; i < 4u; i++) {
        mine[i] = g_names[i];
    }
    mine[4] = NULL;
    (void)theirs(mine, 1);
    CHECK(GetClipboardSequenceNumber() == seq && GetClipboardOwner() == g_main, "our own coming back is no news");
    copies(g_main, 0x201, NULL);
    CHECK(g_named == 1u && g_source_id != was, "what others could not read is not offered as text");
    TELL(was, 2, 0);
    settle();
    CHECK(g_id[was].kind != T_SOURCE && GetClipboardOwner() == g_main, "the one before goes, and nothing with it");
    /* Put off until somebody wants it. */
    g_late = "late";
    copies(g_main, 1, NULL);
    g_n = 0;
    CHECK(!heard(g_main, 0x305) && !strcmp(pasted(g_source_id, "text/plain"), "late") && heard(g_main, 0x305), "made when it is asked for");
    g_n = 0;
    CHECK(!strcmp(pasted(g_source_id, "text/plain"), "late") && !heard(g_main, 0x305), "once");
    g_late = NULL;
    TELL(g_source_id, 2, 0);
    settle();
    run();
    CHECK(heard(g_main, 0x307) && !GetClipboardOwner() && !IsClipboardFormatAvailable(1), "somebody else took it: the owner is told");
    CHECK(OpenClipboard(g_main) && EmptyClipboard() && CloseClipboard() && !g_source_id, "emptied, nobody has it");
}

static void ends(void) {
    uint64_t popup, w;
    uint32_t s;

    TELL(g_wm_id, 0, 77);
    run();
    CHECK(g_pongs == 1, "it says that it is alive");
    popup = CreateWindowExW(0, u"blue", u"popup", WS_POPUP | WS_VISIBLE, 10, 10, 60, 40, g_main, 0, 1, NULL);
    run();
    s = surface_called("popup");
    CHECK(s && top(s)->parent == g_id[g_id[g_s].up].role && top(s)->deco == 1, "one that is owned is over its owner, without a frame");
    CHECK(top(s)->min_w == 60 && top(s)->max_w == 60 && at(s, 59, 39) == BLUE, "and of the one size");
    (void)SetWindowPos(popup, 0, 0, 0, 80, 40, SWP_NOMOVE | SWP_NOZORDER);
    run();
    CHECK(top(s)->max_w == 80 && g_id[s].w == 80, "which the program may change");
    (void)ShowWindow(popup, 0);
    run();
    CHECK(g_surfaces == 1, "hidden, it has none");
    (void)DestroyWindow(popup);
    for (int i = 0; i < 500; i++) {  /* more than there are numbers for, if none came back */
        w = window(u"blue", u"many", 10 + i % 7, 10, WS_TILED | WS_VISIBLE);
        if (!(i % 3)) {
            run();
            CHECK(surface_called("many") && at(surface_called("many"), 9, 9) == BLUE, "window %d of many", i);
        }
        (void)DestroyWindow(w);
        settle();
    }
    run();
    CHECK(g_surfaces == 1 && g_shared <= 2, "nothing is left of them: %d surfaces, %d buffers", g_surfaces, g_shared);
    g_close_stays = 1;
    g_n = 0;
    say(g_id[g_id[g_s].up].role, 1, NULL, 0);
    run();
    CHECK(heard(g_main, WM_CLOSE) && IsWindow(g_main), "closed by the user, it may stay");
    g_close_stays = 0;
    pthread_mutex_lock(&g_wire);
    say(g_id[g_id[g_s].up].role, 1, NULL, 0);
    pthread_mutex_unlock(&g_wire);
    run();
    CHECK(!IsWindow(g_main) && g_surfaces == 0 && g_shared == 0, "or go, and its memory");
    w = window(u"red", u"last", 50, 50, WS_TILED | WS_VISIBLE);
    run();
    CHECK(surface_called("last") != 0u, "another");
    g_refuse = 1;
    (void)InvalidateRect(w, NULL, 1);
    run();
    (void)SetWindowPos(w, 0, 0, 0, 90, 90, SWP_NOMOVE);
    run();
    CHECK(IsWindow(w) && g_shared <= 2, "without a compositor the program goes on");
    (void)DestroyWindow(w);
    w = window(u"red", u"none", 50, 50, WS_TILED | WS_VISIBLE);
    run();
    CHECK(w && IsWindow(w) && g_shared == 0, "and makes windows nobody sees");
    (void)DestroyWindow(w);
}

/* Lists and menus: a surface of the compositor's for what pops up, beside its parent's. */
static uint32_t popped(void) {
    for (uint32_t i = 0; i < IDS; i++) {
        if (g_id[i].kind == T_POPUP && g_id[g_id[i].up].acked) {
            return i;
        }
    }
    return 0;
}

static uint64_t pop_from(uint64_t owner, int32_t x, int32_t y, int32_t w, int32_t h, const urect_t *by, int right) {
    upoint_t o = {0, 0};
    urect_t a = *by;
    uint64_t p;

    (void)ClientToScreen(owner, &o);
    p = CreateWindowExW(0x80u, u"blue", u"", WS_POPUP, x + o.x, y + o.y, w, h, owner, 0, 1, NULL);
    a = (urect_t){a.left + o.x, a.top + o.y, a.right + o.x, a.bottom + o.y};
    if (right >= 0) {
        user_popup(p, &a, right);
    }
    (void)ShowWindow(p, 8);
    return p;
}

static void pops_up(void) {
    const int before = g_surfaces;
    const uint64_t kept = g_main;
    uint32_t t, s;
    uint64_t a, b;
    urect_t r, q;
    upoint_t o = {0, 0};

    g_main = window(u"red", u"parent", 300, 200, WS_TILED);
    (void)ShowWindow(g_main, 5);
    run();
    (void)ClientToScreen(g_main, &o);
    a = pop_from(g_main, 20, 60, 80, 90, &(urect_t){20, 40, 100, 60}, 0);
    run();
    t = popped();
    CHECK(t && g_id[t].dl == 20 && g_id[t].dt == 60 && g_id[t].w == 80 && g_id[t].h == 90, "below what it belongs to: %d %d", g_id[t].dl, g_id[t].dt);
    s = g_id[g_id[t].up].up;
    CHECK(at(s, 0, 0) == BLUE && at(s, 79, 89) == BLUE, "and painted");
    CHECK(GetWindowRect(a, &r) && r.left == o.x + 20 && r.top == o.y + 60, "where the program thinks it is");
    g_push_y = -110;                 /* no room below: the compositor turns it up */
    b = pop_from(a, 80, 10, 50, 50, &(urect_t){0, 10, 80, 30}, 1);
    run();
    CHECK(GetWindowRect(b, &q) && q.left == r.left + 80 && q.top == r.top + 10 - 110, "moved, and the program knows: %d", q.top - r.top);
    g_push_y = 0;
    g_n = 0;
    t = g_id[g_id[g_id[s].up].role].kind == T_POPUP ? g_id[g_id[s].up].role : 0u;
    TELL(t, 1);
    run();
    CHECK(heard(a, WM_CANCELMODE) && !heard(b, WM_CANCELMODE), "sent away by the compositor");
    (void)ShowWindow(g_main, 0);
    run();
    CHECK(g_surfaces == before, "none is left without its parent: %d", g_surfaces - before);
    (void)ShowWindow(g_main, 5);
    (void)SetWindowPos(a, 0, 0, 0, 0, 0, SWP_NOSIZE | SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    run();                           /* asked for while its parent was not on the screen yet */
    CHECK(popped() != 0u && g_surfaces == before + 3, "and it is there again with it: %d", g_surfaces - before);
    (void)DestroyWindow(a);
    run();
    a = pop_from(g_main, -30, 250, 40, 40, &(urect_t){0, 0, 1, 1}, -1);   /* a program's own, outside its parent */
    run();
    t = popped();
    CHECK(t && g_id[t].dl == -30 && g_id[t].dt == 250, "where the program put it: %d %d", g_id[t].dl, g_id[t].dt);
    (void)SetWindowPos(a, 0, o.x + 5, o.y + 5, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    run();
    t = popped();
    CHECK(t && g_id[t].dl == 5 && g_id[t].dt == 5 && g_surfaces == before + 2, "and then there: %d %d", g_id[t].dl, g_id[t].dt);
    CHECK(at(g_id[g_id[t].up].up, 39, 39) == BLUE, "painted again");
    (void)DestroyWindow(g_main);
    run();
    CHECK(g_surfaces == before, "all gone");
    g_main = kept;
}

static int descriptors(void) {
    int n = 0;

    for (int fd = 0; fd < 256; fd++) {
        n += fcntl(fd, F_GETFD) >= 0;
    }
    return n;
}

int main(void) {
    const int open_ = descriptors();

    setvbuf(stdout, NULL, _IONBF, 0);
    CHECK(user_start(), "the desktop");
    clip_early();
    appears();
    copies(0, 1, "early");
    CHECK(!g_sets, "nor with a window there that nobody has touched: %u", g_sets);
    children();
    sizes();
    frames();
    mouse();
    keys();
    CHECK(g_sets == 1u, "what was set early was taken with the first thing done: %u", g_sets);
    clip_ours();
    clip_theirs();
    pops_up();
    ends();                          /* the connection, too */
    g_stop = 1;
    pthread_join(g_reader, NULL);
    user_thread_gone();
    CHECK(descriptors() == open_, "every pipe was closed: %d, %d", descriptors(), open_);
    CHECK(!g_threads && !g_globals, "nor of the clipboard: %d, %lld", g_threads, (long long)g_globals);
    CHECK(g_blocks < 9, "what is left is the desktop, the classes and the names: %lld", (long long)g_blocks);
    printf("screen: %d checks, %d failed\n", g_checks, g_fail);
    return g_fail != 0;
}
