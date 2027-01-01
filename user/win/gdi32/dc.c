/* SPDX-License-Identifier: GPL-3.0-or-later */
/* gdi32's device contexts (docs/abi/windows.md W9 step 2): what they remember, how a
 * program's coordinates become pixels, regions as objects, and clipping by them. */

#include "gdi.h"

static int32_t g_screen_w = 1024, g_screen_h = 768;   /* until user32 knows better */
#define SCREEN_W g_screen_w
#define SCREEN_H g_screen_h
#define SCREEN_MM_W 271              /* at 96 to the inch */
#define SCREEN_MM_H 203

#define MM_TEXT 1
#define MM_ISOTROPIC 7
#define MM_ANISOTROPIC 8

dc_t *gdi_dc(uint64_t h) {
    obj_t *o = gdi_lookup(h);

    if (!o || (o->type != OBJ_DC && o->type != OBJ_MEMDC)) {
        gdi_bad_handle(h);
        return NULL;
    }
    return o->u.dc;
}

dc_t *gdi_dc_make(uint32_t type) {
    dc_t *dc = ga_alloc(sizeof(*dc));

    if (!dc) {
        gh_error(ERROR_NOT_ENOUGH_MEMORY);
        return NULL;
    }
    dc->brush = gdi_stock(WHITE_BRUSH);
    dc->pen = gdi_stock(BLACK_PEN);
    dc->bitmap = type == OBJ_MEMDC ? gdi_stock(DEFAULT_BITMAP) : 0u;
    dc->palette = gdi_stock(DEFAULT_PALETTE);
    dc->font = gdi_stock(SYSTEM_FONT);
    dc->bk_mode = OPAQUE;
    dc->bk_color = dc->dc_brush = 0xFFFFFFu;
    dc->rop2 = 13;                   /* R2_COPYPEN */
    dc->fill_mode = dc->stretch = dc->graphics = dc->map = 1;
    dc->we = dc->ve = (gpoint_t){1, 1};
    return dc;
}

void gdi_dc_free(dc_t *dc) {
    while (dc) {
        dc_t *next = dc->saved;

        gr_free(&dc->clip);
        gr_free(&dc->seen);
        gr_free(&dc->both);
        ga_free(dc->win);
        ga_free(dc);
        dc = next;
    }
}

int32_t SaveDC(uint64_t h) {
    dc_t *dc = gdi_dc(h), *copy = dc ? ga_alloc(sizeof(*copy)) : NULL;

    if (!copy) {
        return 0;
    }
    *copy = *dc;
    copy->clip = copy->seen = copy->both = (grgn_t){0, 0, NULL};
    copy->win = NULL;                /* where it draws is not among what is saved */
    if (!gr_copy(&copy->clip, &dc->clip)) {
        ga_free(copy);
        return 0;
    }
    dc->saved = copy;
    return ++dc->depth;
}

/* To the state numbered `n`, or so many back; what was saved after it is gone with it. */
BOOL32 RestoreDC(uint64_t h, int32_t n) {
    dc_t *dc = gdi_dc(h);

    if (!dc) {
        return 0;
    }
    n = n < 0 ? dc->depth + 1 + n : n;
    if (n < 1 || n > dc->depth) {
        gh_error(ERROR_INVALID_PARAMETER);
        return 0;
    }
    while (dc->depth >= n) {
        dc_t *was = dc->saved;

        gr_free(&dc->clip);
        was->win = dc->win;
        was->seen = dc->seen;
        was->both = dc->both;
        *dc = *was;                  /* with its clip, its depth and what was saved before it */
        ga_free(was);
    }
    return 1;
}

/* ---- coordinates ------------------------------------------------------------------------- */

/* v * to / from, to the nearest, halves upwards. */
int32_t gdi_scale(int32_t v, int32_t to, int32_t from) {
    int64_t a = 2 * (int64_t)v * to + from, b = 2 * (int64_t)from, q;

    if (to == from) {
        return v;
    }
    if (b < 0) {
        a = -a;
        b = -b;
    }
    q = a / b - (a % b < 0);
    return q > GR_MAX ? GR_MAX : q < -GR_MAX ? -GR_MAX : (int32_t)q;
}

static int32_t sum(int64_t a, int64_t b) {
    return a + b > GR_MAX ? GR_MAX : a + b < -GR_MAX ? -GR_MAX : (int32_t)(a + b);
}

int32_t gdi_x(const dc_t *dc, int32_t x) { return sum(gdi_scale(sum(x, -(int64_t)dc->wo.x), dc->ve.x, dc->we.x), dc->vo.x); }
int32_t gdi_y(const dc_t *dc, int32_t y) { return sum(gdi_scale(sum(y, -(int64_t)dc->wo.y), dc->ve.y, dc->we.y), dc->vo.y); }

grect_t gdi_rect(const dc_t *dc, int32_t l, int32_t t, int32_t r, int32_t b) {
    grect_t v = {gdi_x(dc, l), gdi_y(dc, t), gdi_x(dc, r), gdi_y(dc, b)}, o = v;

    if (v.l > v.r) {
        o.l = v.r;
        o.r = v.l;
    }
    if (v.t > v.b) {
        o.t = v.b;
        o.b = v.t;
    }
    return o;
}

int gdi_region(const dc_t *dc, grgn_t *out, const grgn_t *g) {
    grgn_t one = {0}, all = {0};
    int ok = 1;

    for (uint32_t i = 0; ok && i < g->n; i++) {
        ok = gr_rect(&one, gdi_rect(dc, g->r[i].l, g->r[i].t, g->r[i].r, g->r[i].b)) &&
             gr_combine(&all, &all, &one, GR_OR);
    }
    gr_free(&one);
    if (!ok) {
        gr_free(&all);
        return 0;
    }
    gr_free(out);
    *out = all;
    return 1;
}

BOOL32 LPtoDP(uint64_t h, gpoint_t *p, int32_t n) {
    dc_t *dc = gdi_dc(h);

    for (int32_t i = 0; dc && i < n; i++) {
        p[i] = (gpoint_t){gdi_x(dc, p[i].x), gdi_y(dc, p[i].y)};
    }
    return dc != NULL;
}

BOOL32 DPtoLP(uint64_t h, gpoint_t *p, int32_t n) {
    dc_t *dc = gdi_dc(h);

    for (int32_t i = 0; dc && i < n; i++) {
        p[i] = (gpoint_t){sum(gdi_scale(sum(p[i].x, -(int64_t)dc->vo.x), dc->we.x, dc->ve.x), dc->wo.x),
                          sum(gdi_scale(sum(p[i].y, -(int64_t)dc->vo.y), dc->we.y, dc->ve.y), dc->wo.y)};
    }
    return dc != NULL;
}

/* In the isotropic mode a unit is as long one way as the other: the longer viewport gives in. */
static void same_units(dc_t *dc) {
    int64_t x = (int64_t)dc->ve.x * dc->we.y, y = (int64_t)dc->ve.y * dc->we.x;
    int32_t *p;

    x = x < 0 ? -x : x;
    y = y < 0 ? -y : y;
    if (dc->map != MM_ISOTROPIC || x == y) {
        return;
    }
    p = x > y ? &dc->ve.x : &dc->ve.y;
    {
        int64_t n = x > y ? y : x, d = x > y ? dc->we.y : dc->we.x, v;

        d = d < 0 ? -d : d;
        v = (2 * n + d) / (2 * d);
        v = v ? v : 1;
        *p = (int32_t)(*p < 0 ? -v : v);
    }
}

int32_t SetMapMode(uint64_t h, int32_t mode) {
    /* How many units a screen of so many millimetres is across: tenths and hundredths of a
     * millimetre, hundredths and thousandths of an inch, twentieths of a point. */
    static const int32_t inch[7] = {0, 0, 254, 2540, 100, 1000, 1440};
    dc_t *dc = gdi_dc(h);
    int32_t was;

    if (!dc || mode < MM_TEXT || mode > MM_ANISOTROPIC) {
        return 0;
    }
    was = dc->map;
    if (mode == MM_TEXT) {
        dc->we = dc->ve = (gpoint_t){1, 1};
    } else if (mode != MM_ANISOTROPIC && mode != was) {
        int32_t per = inch[mode == MM_ISOTROPIC ? 2 : mode];

        dc->we = (gpoint_t){gdi_scale(per, SCREEN_MM_W * 10, 254), gdi_scale(per, SCREEN_MM_H * 10, 254)};
        dc->ve = (gpoint_t){SCREEN_W, -SCREEN_H};
    }
    dc->map = mode;
    return was;
}

static BOOL32 give(const dc_t *dc, const gpoint_t *v, gpoint_t *out) {
    if (dc && out) {
        *out = *v;
    }
    return dc && out;
}

int32_t GetMapMode(uint64_t h) {
    dc_t *dc = gdi_dc(h);

    return dc ? dc->map : 0;
}

#define ORIGIN(Name, field)                                                  \
    BOOL32 Set##Name##OrgEx(uint64_t h, int32_t x, int32_t y, gpoint_t *was) { \
        dc_t *dc = gdi_dc(h);                                                \
                                                                             \
        if (!dc) {                                                           \
            return 0;                                                        \
        }                                                                    \
        (void)give(dc, &dc->field, was);                                     \
        dc->field = (gpoint_t){x, y};                                        \
        return 1;                                                            \
    }                                                                        \
    BOOL32 Offset##Name##OrgEx(uint64_t h, int32_t x, int32_t y, gpoint_t *was) { \
        dc_t *dc = gdi_dc(h);                                                \
                                                                             \
        return dc ? Set##Name##OrgEx(h, sum(dc->field.x, x), sum(dc->field.y, y), was) : 0; \
    }                                                                        \
    BOOL32 Get##Name##OrgEx(uint64_t h, gpoint_t *out) {                     \
        dc_t *dc = gdi_dc(h);                                                \
                                                                             \
        return dc ? give(dc, &dc->field, out) : 0;                           \
    }

ORIGIN(Window, wo)
ORIGIN(Viewport, vo)

/* Only the two modes without a scale of their own take one; the others say yes and keep theirs. */
#define EXTENT(Name, field)                                                  \
    BOOL32 Set##Name##ExtEx(uint64_t h, int32_t x, int32_t y, gpoint_t *was) { \
        dc_t *dc = gdi_dc(h);                                                \
                                                                             \
        if (!dc) {                                                           \
            return 0;                                                        \
        }                                                                    \
        (void)give(dc, &dc->field, was);                                     \
        if (dc->map != MM_ISOTROPIC && dc->map != MM_ANISOTROPIC) {          \
            return 1;                                                        \
        }                                                                    \
        if (!x || !y) {                                                      \
            return 0;                                                        \
        }                                                                    \
        dc->field = (gpoint_t){sum(x, 0), sum(y, 0)};                        \
        same_units(dc);                                                      \
        return 1;                                                            \
    }                                                                        \
    BOOL32 Get##Name##ExtEx(uint64_t h, gpoint_t *out) {                     \
        dc_t *dc = gdi_dc(h);                                                \
                                                                             \
        return dc ? give(dc, &dc->field, out) : 0;                           \
    }                                                                        \
    BOOL32 Scale##Name##ExtEx(uint64_t h, int32_t xn, int32_t xd, int32_t yn, int32_t yd, gpoint_t *was) { \
        dc_t *dc = gdi_dc(h);                                                \
        int64_t x, y;                                                        \
                                                                             \
        if (!dc || !xn || !xd || !yn || !yd) {                               \
            return 0;                                                        \
        }                                                                    \
        x = (int64_t)dc->field.x * xn / xd;                                  \
        y = (int64_t)dc->field.y * yn / yd;                                  \
        return Set##Name##ExtEx(h, x ? sum(x, 0) : 1, y ? sum(y, 0) : 1, was); \
    }

EXTENT(Window, we)
EXTENT(Viewport, ve)

/* A state that is one number: the old one back, or 0 for one that is not any. */
#define STATE(Name, field, lo, hi)                                           \
    int32_t Set##Name(uint64_t h, int32_t v) {                               \
        dc_t *dc = gdi_dc(h);                                                \
        int32_t was = dc ? dc->field : 0;                                    \
                                                                             \
        if (!dc || v < (lo) || v > (hi)) {                                   \
            return 0;                                                        \
        }                                                                    \
        dc->field = v;                                                       \
        return was;                                                          \
    }                                                                        \
    int32_t Get##Name(uint64_t h) {                                          \
        dc_t *dc = gdi_dc(h);                                                \
                                                                             \
        return dc ? dc->field : 0;                                           \
    }

STATE(ROP2, rop2, 1, 16)
STATE(PolyFillMode, fill_mode, 1, 2)
STATE(StretchBltMode, stretch, 1, 4)
STATE(GraphicsMode, graphics, 1, 2)
STATE(BkMode, bk_mode, 1, 2)

#define COLOUR(Name, field)                                                  \
    uint32_t Set##Name(uint64_t h, uint32_t c) {                             \
        dc_t *dc = gdi_dc(h);                                                \
        uint32_t was = dc ? dc->field : CLR_INVALID;                         \
                                                                             \
        if (dc) {                                                            \
            dc->field = c;                                                   \
        }                                                                    \
        return was;                                                          \
    }                                                                        \
    uint32_t Get##Name(uint64_t h) {                                         \
        dc_t *dc = gdi_dc(h);                                                \
                                                                             \
        return dc ? dc->field : CLR_INVALID;                                 \
    }

COLOUR(BkColor, bk_color)
COLOUR(TextColor, text_color)
COLOUR(DCBrushColor, dc_brush)
COLOUR(DCPenColor, dc_pen)
COLOUR(TextAlign, align)

int32_t SetTextCharacterExtra(uint64_t h, int32_t extra) {
    dc_t *dc = gdi_dc(h);
    int32_t was = dc ? dc->char_extra : (int32_t)0x80000000u;

    if (dc) {
        dc->char_extra = extra;
    }
    return was;
}

int32_t GetTextCharacterExtra(uint64_t h) {
    dc_t *dc = gdi_dc(h);

    return dc ? dc->char_extra : (int32_t)0x80000000u;
}

BOOL32 GetBrushOrgEx(uint64_t h, gpoint_t *out) {
    dc_t *dc = gdi_dc(h);

    return dc ? give(dc, &(gpoint_t){dc->org_x, dc->org_y}, out) : 0;
}

BOOL32 SetBrushOrgEx(uint64_t h, int32_t x, int32_t y, gpoint_t *was) {
    dc_t *dc = gdi_dc(h);

    if (!dc) {
        return 0;
    }
    (void)GetBrushOrgEx(h, was);
    dc->org_x = x;
    dc->org_y = y;
    return 1;
}

BOOL32 GetCurrentPositionEx(uint64_t h, gpoint_t *out) {
    dc_t *dc = gdi_dc(h);

    return dc ? give(dc, &dc->pos, out) : 0;
}

BOOL32 MoveToEx(uint64_t h, int32_t x, int32_t y, gpoint_t *was) {
    dc_t *dc = gdi_dc(h);

    if (!dc) {
        return 0;
    }
    (void)give(dc, &dc->pos, was);
    dc->pos = (gpoint_t){x, y};
    dc->phase = 0;
    return 1;
}

int32_t GetDeviceCaps(uint64_t h, int32_t index) {
    const struct { int32_t index, value; } caps[] = {
        {2, 1}, {4, SCREEN_MM_W}, {6, SCREEN_MM_H}, {8, SCREEN_W}, {10, SCREEN_H}, {12, 32}, {14, 1}, {16, -1}, {18, -1},
        {24, -1}, {28, 0x1FF}, {30, 0xFE}, {32, 0xFF}, {34, 0x7807}, {36, 1}, {38, 0x7E99}, {40, 36}, {42, 36}, {44, 51},
        {88, 96}, {90, 96}, {116, 60}, {117, SCREEN_H}, {118, SCREEN_W},
    };
    dc_t *dc = gdi_dc(h);

    for (uint32_t i = 0; dc && i < sizeof(caps) / sizeof(caps[0]); i++) {
        if (caps[i].index == index) {
            return caps[i].value;
        }
    }
    return 0;
}

/* ---- regions as objects --------------------------------------------------------------------- */

int32_t gdi_kind(const grgn_t *g) { return g->n == 0u ? 1 : g->n == 1u ? 2 : 3; }

static grect_t in_order(int32_t l, int32_t t, int32_t r, int32_t b) {
    return (grect_t){l < r ? l : r, t < b ? t : b, l < r ? r : l, t < b ? b : t};
}

/* A handle for a region just made, or the error if it was not. */
static uint64_t region_object(grgn_t *g, int ok) {
    obj_t o = {0};
    uint64_t h;

    if (!ok) {
        gh_error(ERROR_NOT_ENOUGH_MEMORY);
        return 0;
    }
    o.u.rgn = *g;
    h = gdi_add(OBJ_REGION, &o);
    if (!h) {
        gr_free(g);
    }
    return h;
}

static grgn_t *region(uint64_t h) {
    obj_t *o = gdi_typed(h, OBJ_REGION);

    return o ? &o->u.rgn : NULL;
}

uint64_t CreateRectRgn(int32_t l, int32_t t, int32_t r, int32_t b) {
    grgn_t g = {0};
    int ok = gr_rect(&g, in_order(l, t, r, b));

    return region_object(&g, ok);
}

uint64_t CreateRectRgnIndirect(const grect_t *r) { return r ? CreateRectRgn(r->l, r->t, r->r, r->b) : 0; }

uint64_t CreateRoundRectRgn(int32_t l, int32_t t, int32_t r, int32_t b, int32_t w, int32_t h) {
    grgn_t g = {0};
    int ok = gr_round(&g, in_order(l, t, r, b), w, h);

    return region_object(&g, ok);
}

uint64_t CreateEllipticRgn(int32_t l, int32_t t, int32_t r, int32_t b) {
    return CreateRoundRectRgn(l, t, r, b, GR_MAX, GR_MAX);
}

uint64_t CreateEllipticRgnIndirect(const grect_t *r) { return r ? CreateEllipticRgn(r->l, r->t, r->r, r->b) : 0; }

uint64_t CreatePolyPolygonRgn(const gpoint_t *p, const int32_t *counts, int32_t n, int32_t mode) {
    const grect_t all = {-GR_MAX, -GR_MAX, GR_MAX, GR_MAX};
    grgn_t g = {0};
    int ok;

    if (!p || !counts || n < 1 || mode < 1 || mode > 2) {
        gh_error(ERROR_INVALID_PARAMETER);
        return 0;
    }
    for (int32_t i = 0; i < n; i++) {
        if (counts[i] < 2) {
            gh_error(ERROR_INVALID_PARAMETER);
            return 0;
        }
    }
    ok = gr_polygon(&g, p, counts, (uint32_t)n, mode == 2, 0, all);
    return region_object(&g, ok);
}

uint64_t CreatePolygonRgn(const gpoint_t *p, int32_t n, int32_t mode) { return CreatePolyPolygonRgn(p, &n, 1, mode); }

int32_t CombineRgn(uint64_t out, uint64_t a, uint64_t b, int32_t mode) {
    grgn_t *o = region(out), *p = region(a), *q = mode == 5 ? NULL : region(b);

    if (!o || !p || mode < 1 || mode > 5 || (mode != 5 && !q)) {
        return 0;
    }
    if (!(mode == 5 ? o == p || gr_copy(o, p) : gr_combine(o, p, q, mode))) {
        gh_error(ERROR_NOT_ENOUGH_MEMORY);
        return 0;
    }
    return gdi_kind(o);
}

int32_t OffsetRgn(uint64_t h, int32_t x, int32_t y) {
    grgn_t *g = region(h);

    if (g) {
        gr_move(g, x, y);
    }
    return g ? gdi_kind(g) : 0;
}

int32_t GetRgnBox(uint64_t h, grect_t *out) {
    grgn_t *g = region(h);

    if (!g || !out) {
        return 0;
    }
    *out = gr_box(g);
    return gdi_kind(g);
}

BOOL32 SetRectRgn(uint64_t h, int32_t l, int32_t t, int32_t r, int32_t b) {
    grgn_t *g = region(h);

    return g && gr_rect(g, in_order(l, t, r, b));
}

BOOL32 EqualRgn(uint64_t a, uint64_t b) {
    grgn_t *p = region(a), *q = region(b);

    if (!p || !q) {
        return -1;                   /* ERROR, and not that they differ */
    }
    for (uint32_t i = 0; p->n == q->n && i < p->n; i++) {
        if (p->r[i].l != q->r[i].l || p->r[i].t != q->r[i].t || p->r[i].r != q->r[i].r || p->r[i].b != q->r[i].b) {
            return 0;
        }
    }
    return p->n == q->n;
}

BOOL32 PtInRegion(uint64_t h, int32_t x, int32_t y) {
    grgn_t *g = region(h);

    return g && gr_has(g, x, y);
}

static int touches(const grgn_t *g, grect_t r) {
    for (uint32_t i = 0; i < g->n; i++) {
        if (r.l < g->r[i].r && g->r[i].l < r.r && r.t < g->r[i].b && g->r[i].t < r.b) {
            return 1;
        }
    }
    return 0;
}

BOOL32 RectInRegion(uint64_t h, const grect_t *r) {
    grgn_t *g = region(h);

    return g && r && touches(g, in_order(r->l, r->t, r->r, r->b));
}

typedef struct { uint32_t size, type, count, bytes; grect_t box; } rgndata_t;   /* RGNDATAHEADER */

uint32_t GetRegionData(uint64_t h, uint32_t cap, void *out) {
    grgn_t *g = region(h);
    uint32_t n = g ? (uint32_t)(sizeof(rgndata_t) + g->n * sizeof(grect_t)) : 0u;

    if (!g || !out) {
        return n;
    }
    if (cap < n) {
        return 0;
    }
    *(rgndata_t *)out = (rgndata_t){sizeof(rgndata_t), 1, g->n, g->n * (uint32_t)sizeof(grect_t), gr_box(g)};
    for (uint32_t i = 0; i < g->n; i++) {
        ((grect_t *)((rgndata_t *)out + 1))[i] = g->r[i];
    }
    return n;
}

/* The rectangles may come in any order and over each other. A transformation is not done (WO-104). */
uint64_t ExtCreateRegion(const void *xform, uint32_t bytes, const void *data) {
    const rgndata_t *d = data;
    const grect_t *r = (const grect_t *)(d + 1);
    grgn_t g = {0}, one = {0};
    int ok = 1;

    if (!d || bytes < sizeof(*d) || d->size < sizeof(*d) || d->count > (bytes - sizeof(*d)) / sizeof(*r)) {
        gh_error(ERROR_INVALID_PARAMETER);
        return 0;
    }
    if (xform) {
        gh_error(ERROR_CALL_NOT_IMPLEMENTED);
        return 0;
    }
    for (uint32_t i = 0; ok && i < d->count; i++) {
        ok = gr_rect(&one, in_order(r[i].l, r[i].t, r[i].r, r[i].b)) && gr_combine(&g, &g, &one, GR_OR);
    }
    gr_free(&one);
    if (!ok) {
        gr_free(&g);
    }
    return region_object(&g, ok);
}

/* ---- clipping ------------------------------------------------------------------------------- */

static const gsurf_t *surface(const dc_t *dc) {
    obj_t *o = dc->bitmap ? gdi_lookup(dc->bitmap) : NULL;

    return o ? o->surf : dc->win;
}

/* user32's alone: this context draws in a window. `bits` is where its point 0, 0 is, or would
 * be; `seen` is all of it there is, and the `n` rectangles of `hidden` are somebody else's. */
int32_t vibeos_gdi_window(uint64_t h, void *bits, int32_t stride, const grect_t *seen, const grect_t *hidden, uint32_t n) {
    dc_t *dc = gdi_dc(h);
    gsurf_t *s = dc ? ga_alloc(sizeof(*s)) : NULL;
    grgn_t to = {0}, one = {0};
    int ok = s && gs_init(s, bits, seen->r > 0 ? seen->r : 0, seen->b > 0 ? seen->b : 0, stride, 32) && gr_rect(&to, *seen);

    for (uint32_t i = 0; ok && i < n; i++) {
        ok = gr_rect(&one, hidden[i]) && gr_combine(&to, &to, &one, GR_DIFF);
        gr_free(&one);
    }
    if (!ok) {
        gr_free(&to);
        ga_free(s);
        return 0;
    }
    s->x0 = seen->l;
    s->y0 = seen->t;
    ga_free(dc->win);
    gr_free(&dc->seen);
    dc->win = s;
    dc->seen = to;
    return 1;
}

void vibeos_gdi_screen(int32_t w, int32_t h) {
    g_screen_w = w;
    g_screen_h = h;
}

int gdi_target(uint64_t h, target_t *t) {
    dc_t *dc = gdi_dc(h);

    if (!dc) {
        return 0;
    }
    t->dc = dc;
    t->s = surface(dc);
    t->area = dc->bitmap || dc->win ? (grect_t){0, 0, t->s ? t->s->w : 0, t->s ? t->s->h : 0} : (grect_t){0, 0, SCREEN_W, SCREEN_H};
    t->clip = dc->clipped ? dc->clip : (grgn_t){1, 1, &t->area};
    if (dc->win && !dc->bitmap) {
        if (dc->clipped && !gr_combine(&dc->both, &dc->clip, &dc->seen, GR_AND)) {
            return 0;
        }
        t->clip = dc->clipped ? dc->both : dc->seen;
    }
    return 1;
}

int32_t gdi_select_clip(dc_t *dc, const grgn_t *g) {
    if (!g) {
        gr_free(&dc->clip);
        dc->clipped = 0;
        return 2;
    }
    if (!gr_copy(&dc->clip, g)) {
        return 0;
    }
    dc->clipped = 1;
    return gdi_kind(&dc->clip);
}

static int32_t clip_by(uint64_t h, const grgn_t *g, int op) {
    grgn_t to = {0};
    target_t t;

    if (!gdi_target(h, &t) || !gr_combine(&to, &t.clip, g, op)) {
        return 0;
    }
    gr_free(&t.dc->clip);
    t.dc->clip = to;
    t.dc->clipped = 1;
    return gdi_kind(&to);
}

int32_t ExtSelectClipRgn(uint64_t h, uint64_t rgn, int32_t mode) {
    dc_t *dc = gdi_dc(h);
    grgn_t *g = rgn ? region(rgn) : NULL;

    if (!dc || (rgn && !g) || (!rgn && mode != 5) || mode < 1 || mode > 5) {
        return 0;
    }
    return mode == 5 ? gdi_select_clip(dc, g) : clip_by(h, g, mode);
}

int32_t SelectClipRgn(uint64_t h, uint64_t rgn) { return ExtSelectClipRgn(h, rgn, 5); }

static int32_t clip_rect(uint64_t h, int32_t l, int32_t t, int32_t r, int32_t b, int op) {
    dc_t *dc = gdi_dc(h);
    grgn_t g = {0};
    int32_t kind;

    if (!dc || !gr_rect(&g, gdi_rect(dc, l, t, r, b))) {
        return 0;
    }
    kind = clip_by(h, &g, op);
    gr_free(&g);
    return kind;
}

int32_t IntersectClipRect(uint64_t h, int32_t l, int32_t t, int32_t r, int32_t b) { return clip_rect(h, l, t, r, b, GR_AND); }
int32_t ExcludeClipRect(uint64_t h, int32_t l, int32_t t, int32_t r, int32_t b) { return clip_rect(h, l, t, r, b, GR_DIFF); }

int32_t OffsetClipRgn(uint64_t h, int32_t x, int32_t y) {
    dc_t *dc = gdi_dc(h);

    if (!dc) {
        return 0;
    }
    if (!dc->clipped) {
        return 2;
    }
    gr_move(&dc->clip, gdi_scale(x, dc->ve.x, dc->we.x), gdi_scale(y, dc->ve.y, dc->we.y));
    return gdi_kind(&dc->clip);
}

/* 1 and the region, 0 when there is none, -1 for a mistake. */
int32_t GetClipRgn(uint64_t h, uint64_t rgn) {
    dc_t *dc = gdi_dc(h);
    grgn_t *g = region(rgn);

    if (!dc || !g) {
        return -1;
    }
    return !dc->clipped ? 0 : gr_copy(g, &dc->clip) ? 1 : -1;
}

int32_t GetClipBox(uint64_t h, grect_t *out) {
    grgn_t g = {0}, area;
    int32_t kind;
    target_t t;

    if (!out || !gdi_target(h, &t)) {
        return 0;
    }
    area = (grgn_t){1, 1, &t.area};
    if (!gr_combine(&g, &t.clip, &area, GR_AND)) {
        return 0;
    }
    kind = gdi_kind(&g);
    *out = gr_box(&g);
    gr_free(&g);
    {
        gpoint_t p[2] = {{out->l, out->t}, {out->r, out->b}};

        (void)DPtoLP(h, p, 2);
        *out = (grect_t){p[0].x, p[0].y, p[1].x, p[1].y};
    }
    return kind;
}

BOOL32 PtVisible(uint64_t h, int32_t x, int32_t y) {
    target_t t;

    if (!gdi_target(h, &t)) {
        return -1;
    }
    x = gdi_x(t.dc, x);
    y = gdi_y(t.dc, y);
    return x >= t.area.l && x < t.area.r && y >= t.area.t && y < t.area.b && gr_has(&t.clip, x, y);
}

BOOL32 RectVisible(uint64_t h, const grect_t *r) {
    grect_t d;
    target_t t;

    if (!r || !gdi_target(h, &t)) {
        return 0;
    }
    d = gdi_rect(t.dc, r->l, r->t, r->r, r->b);
    d = (grect_t){d.l > t.area.l ? d.l : t.area.l, d.t > t.area.t ? d.t : t.area.t, d.r < t.area.r ? d.r : t.area.r,
                  d.b < t.area.b ? d.b : t.area.b};
    return d.l < d.r && d.t < d.b && touches(&t.clip, d);
}
