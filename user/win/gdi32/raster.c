/* SPDX-License-Identifier: GPL-3.0-or-later */
/* gdi32's regions and pixels (docs/abi/windows.md W9 step 2, vibeos_gdi.h). Everything a
 * device context draws ends here as a region to fill, a rectangle to copy, a thin line or a
 * character. Integers only, and every product is in 64 bits. */

#include "vibeos_gdi.h"

static int32_t imin(int32_t a, int32_t b) { return a < b ? a : b; }
static int32_t imax(int32_t a, int32_t b) { return a > b ? a : b; }

static int32_t cut(int64_t v) { return v < -GR_MAX ? -GR_MAX : v > GR_MAX ? GR_MAX : (int32_t)v; }

static grect_t meet(grect_t a, grect_t b) {
    return (grect_t){imax(a.l, b.l), imax(a.t, b.t), imin(a.r, b.r), imin(a.b, b.b)};
}

static int none(grect_t r) { return r.r <= r.l || r.b <= r.t; }

/* ---- regions ----------------------------------------------------------------------------- */

/* A region being made: whole bands are added below, and one like the band above joins it. */
typedef struct {
    grgn_t g;
    uint32_t band, last;             /* where the band being made starts, and the one above */
    int failed;
} build_t;

static void add_span(build_t *b, int32_t l, int32_t t, int32_t r, int32_t bot) {
    if (b->g.n == b->g.cap) {
        uint32_t cap = b->g.cap ? b->g.cap * 2u : 8u;
        grect_t *more = b->failed ? NULL : ga_alloc((size_t)cap * sizeof(*more));

        if (!more) {
            b->failed = 1;
            return;
        }
        for (uint32_t i = 0; i < b->g.n; i++) {
            more[i] = b->g.r[i];
        }
        ga_free(b->g.r);
        b->g.r = more;
        b->g.cap = cap;
    }
    b->g.r[b->g.n++] = (grect_t){l, t, r, bot};
}

static void end_band(build_t *b) {
    uint32_t count = b->g.n - b->band, above = b->band - b->last;
    grect_t *a, *c;

    if (count == 0u) {
        return;                      /* and maybe no array either */
    }
    a = b->g.r + b->last;
    c = b->g.r + b->band;
    if (count == above && a->b == c->t) {
        uint32_t i = 0;

        while (i < count && a[i].l == c[i].l && a[i].r == c[i].r) {
            i++;
        }
        if (i == count) {
            for (i = 0; i < count; i++) {
                a[i].b = c[i].b;
            }
            b->g.n = b->band;
            return;
        }
    }
    b->last = b->band;
    b->band = b->g.n;
}

static int finish(build_t *b, grgn_t *out) {
    if (b->failed) {
        ga_free(b->g.r);
        return 0;
    }
    ga_free(out->r);
    *out = b->g;
    return 1;
}

int gr_rect(grgn_t *out, grect_t r) {
    build_t b = {0};

    r = (grect_t){cut(r.l), cut(r.t), cut(r.r), cut(r.b)};
    if (!none(r)) {
        add_span(&b, r.l, r.t, r.r, r.b);
    }
    return finish(&b, out);
}

int gr_copy(grgn_t *out, const grgn_t *a) {
    build_t b = {0};

    for (uint32_t i = 0; i < a->n; i++) {
        add_span(&b, a->r[i].l, a->r[i].t, a->r[i].r, a->r[i].b);
    }
    return finish(&b, out);
}

void gr_free(grgn_t *g) {
    ga_free(g->r);
    *g = (grgn_t){0, 0, NULL};
}

static int inside(int op, int a, int b) {
    switch (op) {
    case GR_AND: return a && b;
    case GR_OR: return a || b;
    case GR_XOR: return a != b;
    default: return a && !b;
    }
}

#define FAR 0x7FFFFFFF

static int32_t edge(const grect_t *r, uint32_t n, uint32_t i) {
    return i >= 2u * n ? FAR : (i & 1u) ? r[i / 2u].r : r[i / 2u].l;
}

/* One band of the result: both sides' spans, by their edges from left to right. */
static void merge_band(build_t *b, const grect_t *p, uint32_t np, const grect_t *q, uint32_t nq, int op,
                       int32_t t, int32_t bot) {
    uint32_t i = 0, j = 0;
    int32_t start = 0;
    int was = 0;

    while (i < 2u * np || j < 2u * nq) {
        int32_t x = imin(edge(p, np, i), edge(q, nq, j));
        int now;

        i += edge(p, np, i) == x;
        j += edge(q, nq, j) == x;
        now = inside(op, (int)(i & 1u), (int)(j & 1u));
        if (now && !was) {
            start = x;
        } else if (!now && was) {
            add_span(b, start, t, x, bot);
        }
        was = now;
    }
    end_band(b);
}

static uint32_t band_end(const grgn_t *g, uint32_t i) {
    uint32_t j = i;

    while (j < g->n && g->r[j].t == g->r[i].t) {
        j++;
    }
    return j;
}

int gr_combine(grgn_t *out, const grgn_t *p, const grgn_t *q, int op) {
    uint32_t i = 0, j = 0, ie = band_end(p, 0), je = band_end(q, 0);
    int32_t y = -FAR;
    build_t b = {0};

    while (i < p->n || j < q->n) {
        int32_t pt = i < p->n ? p->r[i].t : FAR, qt = j < q->n ? q->r[j].t : FAR, next;
        int in_p, in_q;

        y = imax(y, imin(pt, qt));
        in_p = pt <= y;
        in_q = qt <= y;
        next = imin(in_p ? p->r[i].b : pt, in_q ? q->r[j].b : qt);
        merge_band(&b, in_p ? p->r + i : NULL, in_p ? ie - i : 0u, in_q ? q->r + j : NULL, in_q ? je - j : 0u, op, y, next);
        y = next;
        if (in_p && p->r[i].b <= y) {
            i = ie;
            ie = band_end(p, i);
        }
        if (in_q && q->r[j].b <= y) {
            j = je;
            je = band_end(q, j);
        }
    }
    return finish(&b, out);
}

void gr_move(grgn_t *g, int32_t dx, int32_t dy) {
    for (uint32_t i = 0; i < g->n; i++) {
        g->r[i] = (grect_t){cut((int64_t)g->r[i].l + dx), cut((int64_t)g->r[i].t + dy),
                            cut((int64_t)g->r[i].r + dx), cut((int64_t)g->r[i].b + dy)};
    }
}

grect_t gr_box(const grgn_t *g) {
    grect_t box = {0, 0, 0, 0};

    if (g->n) {
        box = (grect_t){FAR, g->r[0].t, -FAR, g->r[g->n - 1u].b};
        for (uint32_t i = 0; i < g->n; i++) {
            box.l = imin(box.l, g->r[i].l);
            box.r = imax(box.r, g->r[i].r);
        }
    }
    return box;
}

int gr_has(const grgn_t *g, int32_t x, int32_t y) {
    for (uint32_t i = 0; i < g->n && g->r[i].t <= y; i++) {
        if (y < g->r[i].b && x >= g->r[i].l && x < g->r[i].r) {
            return 1;
        }
    }
    return 0;
}

/* ---- shapes ------------------------------------------------------------------------------ */

typedef struct { int32_t x, y, x1, y1, dir; } side_t;
typedef struct { int32_t x, dir; } cross_t;

static int64_t ceil_div(int64_t a, int64_t b) {   /* b > 0 */
    return a >= 0 ? (a + b - 1) / b : -(-a / b);
}

int gr_polygon(grgn_t *out, const gpoint_t *p, const int32_t *counts, uint32_t polys, int winding,
               uint32_t shift, grect_t within) {
    const int64_t s = (int64_t)1 << shift;
    int32_t top = FAR, bottom = -FAR;
    uint32_t total = 0, sides = 0;
    build_t b = {0};
    cross_t *at;
    side_t *e;

    for (uint32_t i = 0; i < polys; i++) {
        total += counts[i] > 0 ? (uint32_t)counts[i] : 0u;
    }
    e = ga_alloc(((size_t)total + 1u) * sizeof(*e));
    at = ga_alloc(((size_t)total + 1u) * sizeof(*at));
    if (!e || !at) {
        ga_free(e);
        ga_free(at);
        return 0;
    }
    for (uint32_t i = 0, first = 0; i < polys; i++) {
        uint32_t n = counts[i] > 0 ? (uint32_t)counts[i] : 0u;

        for (uint32_t k = 0; k < n; k++) {
            gpoint_t u = p[first + k], v = p[first + (k + 1u) % n];
            int down = v.y > u.y;

            u = (gpoint_t){cut(u.x), cut(u.y)};
            v = (gpoint_t){cut(v.x), cut(v.y)};
            if (u.y == v.y) {
                continue;
            }
            e[sides++] = down ? (side_t){u.x, u.y, v.x, v.y, 1} : (side_t){v.x, v.y, u.x, u.y, -1};
            top = imin(top, imin(u.y, v.y));
            bottom = imax(bottom, imax(u.y, v.y));
        }
        first += n;
    }
    if (sides) {
        within.t = imax(within.t, (int32_t)(ceil_div(top, s) - 1));
        within.b = imin(within.b, (int32_t)(ceil_div(bottom, s) + 1));
    }
    for (int32_t y = within.t; sides && y < within.b; y++) {
        const int64_t mid = (2 * (int64_t)y + 1) * s;   /* twice the middle of the row */
        uint32_t n = 0;
        int wind = 0;
        int32_t from = 0;

        for (uint32_t k = 0; k < sides; k++) {
            int64_t dy = (int64_t)e[k].y1 - e[k].y, x;
            uint32_t i = n;

            if (2 * (int64_t)e[k].y > mid || mid >= 2 * (int64_t)e[k].y1) {
                continue;
            }
            /* The first pixel whose middle is at the side or past it. */
            x = ceil_div(2 * (int64_t)e[k].x * dy + (mid - 2 * (int64_t)e[k].y) * ((int64_t)e[k].x1 - e[k].x) - s * dy,
                         2 * s * dy);
            for (; i > 0u && at[i - 1u].x > x; i--) {
                at[i] = at[i - 1u];
            }
            at[i] = (cross_t){(int32_t)x, e[k].dir};
            n++;
        }
        for (uint32_t k = 0; k < n;) {
            int was = winding ? wind != 0 : wind & 1, now;
            int32_t x = at[k].x;

            for (; k < n && at[k].x == x; k++) {
                wind += winding ? at[k].dir : 1;
            }
            now = winding ? wind != 0 : wind & 1;
            if (now && !was) {
                from = x;
            } else if (was && !now && imin(x, within.r) > imax(from, within.l)) {
                add_span(&b, imax(from, within.l), y, imin(x, within.r), y + 1);
            }
        }
        end_band(&b);
    }
    ga_free(e);
    ga_free(at);
    return finish(&b, out);
}

static int64_t root(int64_t v) {
    int64_t r = 0;

    for (int64_t bit = (int64_t)1 << 31; bit; bit >>= 1) {
        if ((r + bit) * (r + bit) <= v) {
            r += bit;
        }
    }
    return r;
}

#define ROUND_MAX 46340              /* w * w * h * h below 2 to the 63 */

int gr_round(grgn_t *out, grect_t r, int32_t ew, int32_t eh) {
    build_t b = {0};

    r = (grect_t){cut(r.l), cut(r.t), cut(r.r), cut(r.b)};
    ew = imin(ew < 0 ? -ew : ew, r.r - r.l);
    eh = imin(eh < 0 ? -eh : eh, r.b - r.t);
    if (none(r) || ew <= 1 || eh <= 1) {
        return gr_rect(out, r);
    }
    if (ew > ROUND_MAX || eh > ROUND_MAX) {
        return 0;
    }
    for (int32_t y = r.t, next; y < r.b; y = next) {
        int32_t row = y - r.t, up = r.b - 1 - y, in = 0;

        next = y + 1;

        if (row >= eh / 2) {
            row = up < eh - eh / 2 ? eh - 1 - up : -1;
        }
        if (row < 0) {               /* between the corners: all of it at once */
            next = r.b - (eh - eh / 2);
        } else {
            int64_t dy = 2 * (int64_t)row + 1 - eh, w = ew, h = eh;
            int64_t half = root(w * w * (h * h - dy * dy) / (h * h));   /* twice the half width */

            in = (int32_t)((w - half) / 2);
        }
        if (r.r - in > r.l + in) {
            add_span(&b, r.l + in, y, r.r - in, next);
            end_band(&b);
        }
    }
    return finish(&b, out);
}

int gr_stroke(grgn_t *out, const gpoint_t *p, uint32_t n, int closed, int32_t width, grect_t within) {
    grgn_t all = {0}, one = {0};
    int ok = 1;

    for (uint32_t i = 0; ok && i < n; i++) {
        grect_t cap = {p[i].x - width / 2, p[i].y - width / 2, 0, 0};

        cap.r = cap.l + width;
        cap.b = cap.t + width;
        ok = gr_round(&one, cap, width, width) && gr_combine(&all, &all, &one, GR_OR);
        if (ok && (i + 1u < n || (closed && n > 2u))) {
            gpoint_t a = p[i], c = p[(i + 1u) % n], q[4];
            int64_t dx = (int64_t)c.x - a.x, dy = (int64_t)c.y - a.y, len = root(dx * dx + dy * dy);
            static const int32_t four = 4;

            if (len) {               /* in sixteenths, between the middles of the two pixels */
                int32_t ox = (int32_t)(-dy * 8 * width / len), oy = (int32_t)(dx * 8 * width / len);
                int32_t half = (width & 1) ? 8 : 0;   /* an even pen lies on the line between pixels */

                q[0] = (gpoint_t){cut(16 * (int64_t)a.x + half + ox), cut(16 * (int64_t)a.y + half + oy)};
                q[1] = (gpoint_t){cut(16 * (int64_t)c.x + half + ox), cut(16 * (int64_t)c.y + half + oy)};
                q[2] = (gpoint_t){cut(16 * (int64_t)c.x + half - ox), cut(16 * (int64_t)c.y + half - oy)};
                q[3] = (gpoint_t){cut(16 * (int64_t)a.x + half - ox), cut(16 * (int64_t)a.y + half - oy)};
                ok = gr_polygon(&one, q, &four, 1, 1, 4, within) && gr_combine(&all, &all, &one, GR_OR);
            }
        }
    }
    if (ok) {
        ok = gr_rect(&one, within) && gr_combine(out, &all, &one, GR_AND);
    }
    gr_free(&all);
    gr_free(&one);
    return ok;
}

/* ---- pixels ------------------------------------------------------------------------------ */

int gs_init(gsurf_t *s, void *bits, int32_t w, int32_t h, int32_t stride, uint32_t bpp) {
    *s = (gsurf_t){.bits = bits, .w = w, .h = h, .stride = stride, .bpp = bpp};
    if (bpp == 16u) {
        s->mask[0] = 0x7C00u;
        s->mask[1] = 0x03E0u;
        s->mask[2] = 0x001Fu;
    } else if (bpp == 24u || bpp == 32u) {
        s->mask[0] = 0xFF0000u;
        s->mask[1] = 0x00FF00u;
        s->mask[2] = 0x0000FFu;
    } else if (bpp == 1u || bpp == 4u || bpp == 8u) {
        s->mono = bpp == 1u;
        s->colours = 2;
        s->pal[1] = 0xFFFFFFu;
    } else {
        return 0;
    }
    return 1;
}

/* Eight bits into a mask's place and width, and back: the high bits fill the low ones, so
 * white is white in both directions. */
static uint32_t into(uint32_t v, uint32_t mask) {
    uint32_t low, top;

    if (!mask) {
        return 0;
    }
    low = (uint32_t)__builtin_ctz(mask);
    top = mask >> low;
    return (uint32_t)(((uint64_t)v * top + 127u) / 255u) << low;
}

static uint32_t out_of(uint32_t raw, uint32_t mask) {
    uint32_t top;

    if (!mask) {
        return 0;
    }
    top = mask >> __builtin_ctz(mask);
    return (uint32_t)(((uint64_t)((raw & mask) >> __builtin_ctz(mask)) * 255u + top / 2u) / top);
}

uint32_t gs_raw(const gsurf_t *s, uint32_t colour) {
    uint32_t best = 0, far = ~0u;

    if (s->bpp > 8u) {
        return into(colour & 255u, s->mask[0]) | into((colour >> 8) & 255u, s->mask[1]) |
               into((colour >> 16) & 255u, s->mask[2]);
    }
    for (uint32_t i = 0; i < s->colours && far; i++) {
        uint32_t d = 0;

        for (uint32_t c = 0; c < 24u; c += 8u) {
            int32_t e = (int32_t)((s->pal[i] >> c) & 255u) - (int32_t)((colour >> c) & 255u);

            d += (uint32_t)(e * e);
        }
        if (d < far) {
            far = d;
            best = i;
        }
    }
    return best;
}

uint32_t gs_colour(const gsurf_t *s, uint32_t raw) {
    if (s->bpp > 8u) {
        return out_of(raw, s->mask[0]) | (out_of(raw, s->mask[1]) << 8) | (out_of(raw, s->mask[2]) << 16);
    }
    return raw < s->colours ? s->pal[raw] : 0u;
}

static uint8_t *row_of(const gsurf_t *s, int32_t y) { return s->bits + (ptrdiff_t)y * s->stride; }

static uint32_t get_at(const uint8_t *row, uint32_t bpp, int32_t x) {
    const uint8_t *p = row + (ptrdiff_t)x * (int32_t)(bpp / 8u);

    switch (bpp) {
    case 1: return (row[x / 8] >> (7 - x % 8)) & 1u;
    case 4: return (row[x / 2] >> (x % 2 ? 0 : 4)) & 15u;
    case 8: return *p;
    case 16: return p[0] | ((uint32_t)p[1] << 8);
    case 24: return p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16);
    default: return p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
    }
}

static void put_at(uint8_t *row, uint32_t bpp, int32_t x, uint32_t v) {
    uint8_t *p = row + (ptrdiff_t)x * (int32_t)(bpp / 8u);
    int at;

    switch (bpp) {
    case 1:
        at = 7 - x % 8;
        row[x / 8] = (uint8_t)((row[x / 8] & ~(1u << at)) | ((v & 1u) << at));
        break;
    case 4:
        at = x % 2 ? 0 : 4;
        row[x / 2] = (uint8_t)((row[x / 2] & ~(15u << at)) | ((v & 15u) << at));
        break;
    case 32: p[3] = (uint8_t)(v >> 24); /* fall through */
    case 24: p[2] = (uint8_t)(v >> 16); /* fall through */
    case 16: p[1] = (uint8_t)(v >> 8); /* fall through */
    default: p[0] = (uint8_t)v; break;
    }
}

uint32_t gs_get(const gsurf_t *s, int32_t x, int32_t y) { return get_at(row_of(s, y), s->bpp, x); }
void gs_put(const gsurf_t *s, int32_t x, int32_t y, uint32_t raw) { put_at(row_of(s, y), s->bpp, x, raw); }

/* The byte has the answer for each of the eight ways three bits can be. */
uint32_t gr_rop(uint32_t code, uint32_t p, uint32_t s, uint32_t d) {
    uint32_t r = 0;

    switch (code) {
    case ROP_PATCOPY: return p;
    case ROP_SRCCOPY: return s;
    default: break;
    }
    for (uint32_t i = 0; i < 8u; i++) {
        if (code & (1u << i)) {
            r |= ((i & 4u) ? p : ~p) & ((i & 2u) ? s : ~s) & ((i & 1u) ? d : ~d);
        }
    }
    return r;
}

uint32_t gr_rop2(uint32_t mode) {
    uint32_t two = (mode - 1u) & 15u, three = 0;

    for (uint32_t i = 0; i < 8u; i++) {
        if (two & (1u << (((i >> 1) & 2u) | (i & 1u)))) {
            three |= 1u << i;
        }
    }
    return three;
}

static uint32_t depth_mask(uint32_t bpp) { return bpp == 32u ? ~0u : (1u << bpp) - 1u; }

/* The brush over a pixel: its raw value, or 0 where a hatch leaves what is there. */
typedef struct { const gbrush_t *b; uint32_t colour, text, back; } ink_t;

static ink_t ink_of(const gsurf_t *d, const gbrush_t *b) {
    ink_t k = {b, 0, 0, 0};

    if (b) {
        k.colour = gs_raw(d, b->colour);
        k.text = gs_raw(d, b->text);
        k.back = gs_raw(d, b->back);
    }
    return k;
}

static int32_t wrap(int64_t v, int32_t n) {
    int32_t m = (int32_t)(v % n);

    return m < 0 ? m + n : m;
}

static int ink(const gsurf_t *d, const ink_t *k, int32_t x, int32_t y, uint32_t *raw) {
    const gbrush_t *b = k->b;
    int32_t u, v;
    int on = 0;

    if (!b || b->kind == GB_SOLID || b->kind == GB_NULL) {   /* null: of an operation that asks for none */
        *raw = k->colour;
        return 1;
    }
    if (b->kind == GB_PATTERN) {
        const gsurf_t *s = b->pattern;
        uint32_t c = gs_get(s, wrap((int64_t)x - b->org_x, s->w), wrap((int64_t)y - b->org_y, s->h));

        *raw = s->mono ? (c ? k->back : k->text) : gs_raw(d, gs_colour(s, c));
        return 1;
    }
    u = wrap((int64_t)x - b->org_x, 8);
    v = wrap((int64_t)y - b->org_y, 8);
    switch (b->hatch) {
    case 0: on = v == 4; break;
    case 1: on = u == 4; break;
    case 2: on = u == v; break;
    case 3: on = u == 7 - v; break;
    case 4: on = u == 4 || v == 4; break;
    default: on = u == v || u == 7 - v; break;
    }
    *raw = on ? k->colour : k->back;
    return on || b->opaque;
}

/* Does the operation look at the pattern, or the source, at all? */
static int uses_pattern(uint32_t rop) { return ((rop >> 4) ^ rop) & 0x0Fu ? 1 : 0; }
int gr_uses_source(uint32_t rop) { return ((rop >> 2) ^ rop) & 0x33u ? 1 : 0; }

static void fill_span(const gsurf_t *d, const ink_t *k, grect_t r, uint32_t rop) {
    const uint32_t mask = depth_mask(d->bpp);
    const int plain = rop == ROP_PATCOPY && d->bpp == 32u && (!k->b || k->b->kind == GB_SOLID);

    for (int32_t y = r.t; y < r.b; y++) {
        uint8_t *row = row_of(d, y);

        for (int32_t x = r.l; x < r.r; x++) {
            uint32_t p = 0;

            if (plain) {
                put_at(row, 32, x, k->colour);
            } else if (ink(d, k, x, y, &p)) {
                put_at(row, d->bpp, x, gr_rop(rop, p, 0, get_at(row, d->bpp, x)) & mask);
            }
        }
    }
}

void gr_fill(const gsurf_t *d, const grgn_t *clip, const grgn_t *what, const gbrush_t *b, uint32_t rop) {
    const grect_t all = {0, 0, d->w, d->h};
    ink_t k = ink_of(d, b);

    if (b && b->kind == GB_NULL && uses_pattern(rop)) {
        return;
    }
    for (uint32_t i = 0; i < what->n; i++) {
        grect_t w = meet(what->r[i], all);

        for (uint32_t j = 0; !none(w) && j < clip->n && clip->r[j].t < w.b; j++) {
            grect_t r = meet(w, clip->r[j]);

            if (!none(r)) {
                fill_span(d, &k, r, rop);
            }
        }
    }
}

void gr_fill_rect(const gsurf_t *d, const grgn_t *clip, grect_t r, const gbrush_t *b, uint32_t rop) {
    grgn_t one = {1, 1, &r};

    if (!none(r)) {
        gr_fill(d, clip, &one, b, rop);
    }
}

/* ---- copying ----------------------------------------------------------------------------- */

/* Which source column or row a destination one is taken from: the middle of it, turned over
 * when the two lengths differ in sign. `i` counts along the destination as it lies. */
static int64_t taken(int64_t i, int32_t to, int32_t from, int32_t start) {
    int64_t n = to < 0 ? -(int64_t)to : to, m = from < 0 ? -(int64_t)from : from;
    int64_t k = (2 * i + 1) * m / (2 * n);

    if ((to < 0) != (from < 0)) {
        k = m - 1 - k;
    }
    return (from < 0 ? (int64_t)start + from + 1 : (int64_t)start) + k;
}

static grect_t lies(gbox_t b) {
    int64_t l = b.w < 0 ? (int64_t)b.x + b.w + 1 : b.x, t = b.h < 0 ? (int64_t)b.y + b.h + 1 : b.y;

    return (grect_t){cut(l), cut(t), cut(l + (b.w < 0 ? -(int64_t)b.w : b.w)), cut(t + (b.h < 0 ? -(int64_t)b.h : b.h))};
}

static int same_form(const gsurf_t *a, const gsurf_t *b) {
    if (a->bpp != b->bpp || a->mono != b->mono || a->mask[0] != b->mask[0] || a->mask[1] != b->mask[1] || a->mask[2] != b->mask[2] ||
        a->colours != b->colours) {
        return 0;
    }
    for (uint32_t i = 0; i < a->colours; i++) {
        if (a->pal[i] != b->pal[i]) {
            return 0;
        }
    }
    return 1;
}

int gr_blt(const gsurf_t *d, const grgn_t *clip, gbox_t to, const gsurf_t *s, gbox_t from, const gbrush_t *b, uint32_t rop) {
    const uint32_t mask = depth_mask(d->bpp);
    const grect_t whole = lies(to);
    grect_t part = meet(meet(whole, (grect_t){0, 0, d->w, d->h}), gr_box(clip));
    const int level = to.w == from.w, upright = to.h == from.h;   /* as large and the same way round */
    grect_t taking;
    int same;
    gsurf_t held;
    uint8_t *copy = NULL;
    ink_t k;
    uint32_t text, back, key;

    if (!to.w || !to.h || !from.w || !from.h || none(part)) {
        return 1;
    }
    if (!gr_uses_source(rop)) {
        gr_fill_rect(d, clip, part, b, rop);
        return 1;
    }
    if (b && b->kind == GB_NULL && uses_pattern(rop)) {
        return 1;
    }
    if (s->bits == d->bits) {        /* its own pixels: as they were before the first is written */
        const int32_t first = (int32_t)((int64_t)s->x0 * s->bpp / 8), line = (int32_t)(((int64_t)s->w * s->bpp + 7) / 8);

        copy = ga_alloc((size_t)line * (size_t)s->h);
        if (!copy) {
            return 0;
        }
        for (int32_t y = s->y0; y < s->h; y++) {   /* a row's own bytes: a window's are among others' */
            for (int32_t i = first; i < line; i++) {
                copy[(size_t)y * (size_t)line + (size_t)i] = row_of(s, y)[i];
            }
        }
        held = *s;
        held.bits = copy;
        held.stride = line;
        s = &held;
    }
    k = ink_of(d, b);
    same = same_form(s, d);
    taking = lies(from);
    key = b ? b->key : 0xFFFFFFu;
    text = b ? b->text : 0u;
    back = b ? b->back : 0xFFFFFFu;
    for (uint32_t j = 0; j < clip->n && clip->r[j].t < part.b; j++) {
        grect_t r = meet(part, clip->r[j]);

        for (int32_t y = r.t; r.l < r.r && y < r.b; y++) {
            int64_t sy = upright ? (int64_t)y - whole.t + taking.t : taken((int64_t)y - whole.t, to.h, from.h, from.y);
            uint8_t *row = row_of(d, y);

            if (sy < s->y0 || sy >= s->h) {
                continue;
            }
            for (int32_t x = r.l; x < r.r; x++) {
                int64_t sx = level ? (int64_t)x - whole.l + taking.l : taken((int64_t)x - whole.l, to.w, from.w, from.x);
                uint32_t v, p = 0;

                if (sx < s->x0 || sx >= s->w || !(uses_pattern(rop) ? ink(d, &k, x, y, &p) : 1)) {
                    continue;
                }
                v = gs_get(s, (int32_t)sx, (int32_t)sy);
                if (!same) {         /* one bit takes the two colours, and to one bit the key is 1 */
                    uint32_t c = s->mono ? (v ? back : text) : gs_colour(s, v);

                    v = d->mono ? c == (key & 0xFFFFFFu) : gs_raw(d, c);
                }
                put_at(row, d->bpp, x, gr_rop(rop, p, v, rop == ROP_SRCCOPY ? 0u : get_at(row, d->bpp, x)) & mask);
            }
        }
    }
    ga_free(copy);
    return 1;
}

/* ---- thin lines and characters ------------------------------------------------------------- */

/* The dashes: on, off, on, off. Solid is one without an end. */
static int dash_on(uint32_t style, uint32_t phase) {
    static const uint8_t dash[5][7] = {{0}, {18, 6}, {3, 3}, {9, 6, 3, 6}, {9, 3, 3, 3, 3, 3}};
    const uint8_t *d = dash[style < 5u ? style : 0u];
    uint32_t sum = 0, i;

    for (i = 0; d[i]; i++) {
        sum += d[i];
    }
    if (!sum) {
        return 1;
    }
    phase %= sum;
    for (i = 0; phase >= d[i]; i++) {
        phase -= d[i];
    }
    return !(i & 1u);
}

void gr_line(const gsurf_t *d, const grgn_t *clip, gpoint_t a, gpoint_t b, const gpen_t *pen, uint32_t *phase) {
    const uint32_t ink_raw = gs_raw(d, pen->colour), gap = gs_raw(d, pen->back), mask = depth_mask(d->bpp);
    grect_t box = meet(gr_box(clip), (grect_t){0, 0, d->w, d->h});
    int64_t dx, dy, ax, ay, n, i = 0, end;
    int sx, sy, steep;

    a = (gpoint_t){cut(a.x), cut(a.y)};
    b = (gpoint_t){cut(b.x), cut(b.y)};
    dx = (int64_t)b.x - a.x;
    dy = (int64_t)b.y - a.y;
    ax = dx < 0 ? -dx : dx;
    ay = dy < 0 ? -dy : dy;
    sx = dx < 0 ? -1 : 1;
    sy = dy < 0 ? -1 : 1;
    steep = ay > ax;
    n = end = steep ? ay : ax;
    if (n && !none(box)) {           /* only the steps whose longer coordinate can be seen */
        int64_t at = steep ? a.y : a.x, lo = steep ? box.t : box.l, hi = steep ? box.b : box.r;
        int up = steep ? sy > 0 : sx > 0;
        int64_t first = up ? lo - at : at - (hi - 1), last = up ? hi - at : at - lo + 1;

        i = first > 0 ? first : 0;
        end = last < n ? last : n;
    } else {
        end = 0;
    }
    for (; i < end; i++) {
        int64_t other = (2 * i * (steep ? ax : ay) + n - 1) / (2 * n);
        int32_t x = (int32_t)(a.x + sx * (steep ? other : i)), y = (int32_t)(a.y + sy * (steep ? i : other));
        int on = dash_on(pen->style, *phase + (uint32_t)i);

        if (x >= box.l && x < box.r && y >= box.t && y < box.b && (on || pen->opaque) && gr_has(clip, x, y)) {
            gs_put(d, x, y, gr_rop(pen->rop, on ? ink_raw : gap, 0, gs_get(d, x, y)) & mask);
        }
    }
    *phase += (uint32_t)n;
}

void gr_glyph(const gsurf_t *d, const grgn_t *clip, int32_t x, int32_t y, const uint8_t rows[16], const gfont_t *f) {
    const uint32_t raw = gs_raw(d, f->colour);
    const int32_t thick = f->bold ? imax(1, f->w / 8) : 0;

    for (int32_t v = 0; v < f->h; v++) {
        uint32_t row = rows[(int64_t)v * 16 / f->h];
        int32_t lean = f->italic ? (f->h - 1 - v) / 4 : 0;

        for (int32_t u = 0; row && u < f->w + thick; u++) {
            int64_t px = (int64_t)x + u + lean, py = (int64_t)y + v;
            int on = (u < f->w && ((row >> ((int64_t)u * 8 / f->w)) & 1u)) ||
                     (u >= thick && thick && ((row >> ((int64_t)(u - thick) * 8 / f->w)) & 1u));

            if (on && px >= 0 && px < d->w && py >= 0 && py < d->h && gr_has(clip, (int32_t)px, (int32_t)py)) {
                gs_put(d, (int32_t)px, (int32_t)py, raw);
            }
        }
    }
}
