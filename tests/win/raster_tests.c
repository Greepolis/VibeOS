/* SPDX-License-Identifier: GPL-3.0-or-later */
/* gdi32's regions and pixels on the host (docs/abi/windows.md W9 step 2), against a model
 * that shares nothing with them: a region is a board of squares, a polygon is asked point by
 * point, a copy is read out first and written after. Shapes are drawn by chance from a seed;
 * the first line says which, and the seed is the program's argument.
 *
 *     vibeos_raster_tests [seed] [rounds]
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../include/vibeos/font.h"
#include "../../user/win/include/vibeos_gdi.h"

#define N 40                         /* the board's side; shapes go a little past it */

static int g_fail, g_checks, g_left = -1;
static long g_blocks;
static uint32_t g_seed;

void *ga_alloc(size_t n) {
    if (g_left == 0) {
        return NULL;
    }
    g_left -= g_left > 0;
    g_blocks++;
    return calloc(1, n);
}
void ga_free(void *p) {
    g_blocks -= p != NULL;
    free(p);
}

#define CHECK(cond, ...)                                       \
    do {                                                       \
        g_checks++;                                            \
        if (!(cond)) {                                         \
            if (g_fail++ < 12) {                               \
                printf("FAIL %s:%d: ", __func__, __LINE__);    \
                printf(__VA_ARGS__);                           \
                printf("\n");                                  \
            }                                                  \
        }                                                      \
    } while (0)

/* The product, because this generator's low bits follow from each other a few calls on: taken
 * as they are, whole combinations of a test's choices never came up. */
static uint32_t rnd(uint32_t n) {
    g_seed ^= g_seed << 13;
    g_seed ^= g_seed >> 17;
    g_seed ^= g_seed << 5;
    return ((g_seed * 0x9E3779B1u) >> 7) % n;
}
static int32_t span(int32_t lo, int32_t hi) { return lo + (int32_t)rnd((uint32_t)(hi - lo)); }

typedef struct { uint8_t at[N][N]; } board_t;

static board_t board(const grgn_t *g) {
    board_t b = {0};

    for (int y = 0; y < N; y++) {
        for (int x = 0; x < N; x++) {
            b.at[y][x] = (uint8_t)gr_has(g, x, y);
        }
    }
    return b;
}

/* The form vibeos_gdi.h promises: what makes two equal regions two equal arrays. */
static int in_form(const grgn_t *g) {
    uint32_t last = 0, band = 0;

    for (uint32_t i = 0; i < g->n; i++) {
        const grect_t *r = &g->r[i], *p = i ? r - 1 : NULL;

        if (r->r <= r->l || r->b <= r->t) {
            return 0;
        }
        if (p && p->t == r->t) {
            if (p->b != r->b || p->r >= r->l) {
                return 0;
            }
        } else if (p) {
            if (p->b > r->t) {
                return 0;
            }
            last = band;
            band = i;
        }
        if (i + 1u == g->n || g->r[i + 1u].t != r->t) {   /* the band ends here */
            uint32_t n = i + 1u - band, k = 0;

            if (band && band - last == n && g->r[last].b == g->r[band].t) {
                while (k < n && g->r[last + k].l == g->r[band + k].l && g->r[last + k].r == g->r[band + k].r) {
                    k++;
                }
                if (k == n) {
                    return 0;
                }
            }
        }
    }
    return 1;
}

static void any_region(grgn_t *g) {
    gr_rect(g, (grect_t){0, 0, 0, 0});
    for (uint32_t i = rnd(7); i > 0u; i--) {
        grect_t r = {span(0, N), span(0, N), 0, 0};
        grgn_t one = {0};

        r.r = r.l + span(0, 18);
        r.b = r.t + span(0, 18);
        r.r = r.r > N ? N : r.r;
        r.b = r.b > N ? N : r.b;
        gr_rect(&one, r);
        gr_combine(g, g, &one, span(2, 4));
        gr_free(&one);
    }
}

static void regions(void) {
    grgn_t a = {0}, b = {0}, c = {0}, d = {0};
    board_t x, y, z;
    int op = span(1, 5);
    uint32_t bad = 0;

    any_region(&a);
    any_region(&b);
    x = board(&a);
    y = board(&b);
    CHECK(gr_combine(&c, &a, &b, op) && in_form(&a) && in_form(&c), "the form, after %d", op);
    z = board(&c);
    for (int i = 0; i < N * N; i++) {
        int p = x.at[i / N][i % N], q = y.at[i / N][i % N];

        bad += z.at[i / N][i % N] != (op == GR_AND ? (p && q) : op == GR_OR ? (p || q) : op == GR_XOR ? p != q : p && !q);
    }
    CHECK(bad == 0, "%u squares wrong after %d", bad, op);
    /* (a xor b) xor b is a again, to the last rectangle. */
    gr_combine(&d, &a, &b, GR_XOR);
    gr_combine(&d, &d, &b, GR_XOR);
    CHECK(d.n == a.n && (a.n == 0u || !memcmp(d.r, a.r, a.n * sizeof(*a.r))), "the same region is the same array");
    if (a.n) {
        grect_t box = gr_box(&a), to;

        gr_move(&d, 5, -7);
        to = gr_box(&d);
        CHECK(to.l == box.l + 5 && to.b == box.b - 7, "moved");
    }
    gr_copy(&c, &a);
    g_left = (int)rnd(3);
    if (!gr_combine(&c, &a, &b, GR_OR)) {
        CHECK(c.n == a.n, "without memory it stays what it was");
    }
    g_left = -1;
    gr_free(&a);
    gr_free(&b);
    gr_free(&c);
    gr_free(&d);
}

/* Is the middle of the pixel inside? By crossing numbers to its right, in whole numbers. */
static int in_polygon(const gpoint_t *p, int n, int wind, int x, int y) {
    int64_t px = 2 * (int64_t)x + 1, py = 2 * (int64_t)y + 1;
    int c = 0, w = 0;

    for (int i = 0; i < n; i++) {
        int64_t ax = 2 * (int64_t)p[i].x, ay = 2 * (int64_t)p[i].y, bx = 2 * (int64_t)p[(i + 1) % n].x,
                by = 2 * (int64_t)p[(i + 1) % n].y, side;

        if ((ay <= py) == (by <= py)) {
            continue;
        }
        side = (bx - ax) * (py - ay) - (px - ax) * (by - ay);   /* > 0: the point is left, going down */
        if (by > ay ? side > 0 : side < 0) {
            c++;
            w += by > ay ? 1 : -1;
        }
    }
    return wind ? w != 0 : c & 1;
}

static void shapes(void) {
    const grect_t within = {3, 2, N - 1, N - 2};
    int32_t n = span(1, 9), w = span(1, N), h = span(1, N);
    uint32_t bad = 0, edge = 0;
    int wind = (int)rnd(2);
    gpoint_t p[9];
    grgn_t g = {0};
    board_t b;

    for (int i = 0; i < n; i++) {
        p[i] = (gpoint_t){span(-10, N + 10), span(-10, N + 10)};
    }
    CHECK(gr_polygon(&g, p, &n, 1, wind, 0, within) && in_form(&g), "a polygon");
    b = board(&g);
    for (int y = 0; y < N; y++) {
        for (int x = 0; x < N; x++) {
            int in = x >= within.l && x < within.r && y >= within.t && y < within.b && in_polygon(p, n, wind, x, y);

            if (b.at[y][x] != in) {  /* a middle exactly on a side belongs to one of the two */
                int on = 0;

                for (int i = 0; i < n; i++) {
                    gpoint_t u = p[i], v = p[(i + 1) % n];

                    on |= ((int64_t)v.x - u.x) * (2 * y + 1 - 2 * u.y) == (int64_t)(2 * x + 1 - 2 * u.x) * (v.y - u.y);
                }
                bad += !on;
                edge += on != 0;
            }
        }
    }
    CHECK(bad == 0, "%u pixels of a polygon of %d, winding %d (%u on a side)", bad, n, wind, edge);

    CHECK(gr_round(&g, (grect_t){0, 0, w, h}, w, h) && in_form(&g), "an ellipse");
    b = board(&g);
    bad = 0;
    for (int y = 0; y < N; y++) {
        for (int x = 0; x < N; x++) {
            int64_t dx = 2 * x + 1 - w, dy = 2 * y + 1 - h, W = w, H = h;
            int in = x < w && y < h && (W == 1 || H == 1 || dx * dx * H * H + dy * dy * W * W <= W * W * H * H);

            bad += b.at[y][x] != in;
        }
    }
    CHECK(bad == 0, "%u pixels of an ellipse %d by %d", bad, w, h);
    CHECK(gr_round(&g, (grect_t){0, 0, w, h}, w / 2, h / 2) && in_form(&g), "round corners");
    b = board(&g);
    bad = 0;
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            bad += b.at[y][x] != b.at[h - 1 - y][x] && !((h / 2) & 1);   /* an even corner is the same above and below */
            bad += b.at[y][x] != b.at[y][w - 1 - x];
        }
    }
    CHECK(bad == 0 && b.at[h / 2][0] && b.at[0][w / 2], "the same from all sides: %u", bad);

    p[0] = (gpoint_t){10, 12};
    p[1] = (gpoint_t){30, 12};
    CHECK(gr_stroke(&g, p, 2, 0, 5, (grect_t){0, 0, N, N}), "a wide line");
    b = board(&g);
    CHECK(b.at[10][20] && b.at[14][20] && !b.at[9][20] && !b.at[15][20] && b.at[12][8] && !b.at[12][7] && b.at[12][32] &&
              !b.at[12][33] && !b.at[10][8], "five pixels about the line, with round ends");
    gr_free(&g);
}

/* ---- pixels ------------------------------------------------------------------------------ */

static gsurf_t surface(int32_t w, int32_t h, uint32_t bpp) {
    int32_t stride = (int32_t)(((uint32_t)w * bpp + 31u) / 32u * 4u);
    uint8_t *bits = malloc((size_t)stride * (size_t)h);
    gsurf_t s;

    for (int32_t i = 0; i < stride * h; i++) {
        bits[i] = (uint8_t)rnd(256);
    }
    if (rnd(2)) {                    /* bottom up */
        gs_init(&s, bits + (ptrdiff_t)stride * (h - 1), w, h, -stride, bpp);
    } else {
        gs_init(&s, bits, w, h, stride, bpp);
    }
    if (bpp == 1u && rnd(2)) {
        s.mono = 0;
    }
    if (bpp == 4u || bpp == 8u || (bpp == 1u && !s.mono)) {
        s.colours = 1u << bpp;
        for (uint32_t i = 0; i < s.colours; i++) {
            s.pal[i] = rnd(0x1000000);
        }
    }
    return s;
}
static void gone(gsurf_t *s) { free(s->stride < 0 ? s->bits + (ptrdiff_t)s->stride * (s->h - 1) : s->bits); }

static uint32_t *pixels(const gsurf_t *s) {
    uint32_t *v = malloc((size_t)s->w * (size_t)s->h * 4u);

    for (int y = 0; y < s->h; y++) {
        for (int x = 0; x < s->w; x++) {
            v[y * s->w + x] = gs_get(s, x, y);
        }
    }
    return v;
}

static uint32_t rop_slow(uint32_t code, uint32_t p, uint32_t s, uint32_t d) {
    uint32_t r = 0;

    for (int i = 0; i < 32; i++) {
        r |= ((code >> (((p >> i) & 1u) * 4u + ((s >> i) & 1u) * 2u + ((d >> i) & 1u))) & 1u) << i;
    }
    return r;
}

static const uint32_t g_bpp[6] = {1, 4, 8, 16, 24, 32};

static void filling(void) {
    gsurf_t s = surface(N, N, g_bpp[rnd(6)]), pat = surface(span(1, 9), span(1, 9), rnd(2) ? 1u : s.bpp);
    gbrush_t b = {.kind = (int)rnd(4), .colour = rnd(0x1000000), .hatch = rnd(6), .pattern = &pat, .org_x = span(-9, 9),
                  .org_y = span(-9, 9), .text = rnd(0x1000000), .back = rnd(0x1000000), .opaque = (int)rnd(2)};
    uint32_t rop = rnd(2) ? ROP_PATCOPY : rnd(256), *was = pixels(&s), *now, bad = 0, all = s.bpp == 32u ? ~0u : (1u << s.bpp) - 1u;
    grgn_t clip = {0}, what = {0};
    board_t c, w;

    any_region(&clip);
    any_region(&what);
    gr_move(&what, 3, 4);            /* past the surface's edge */
    c = board(&clip);
    w = board(&what);
    gr_fill(&s, &clip, &what, &b, rop);
    now = pixels(&s);
    for (int y = 0; y < N; y++) {
        for (int x = 0; x < N; x++) {
            static const uint8_t hatch[6][8] = {{0, 0, 0, 0, 0xFF}, {8, 8, 8, 8, 8, 8, 8, 8}, {0x80, 0x40, 0x20, 0x10, 8, 4, 2, 1},
                                                {1, 2, 4, 8, 0x10, 0x20, 0x40, 0x80}, {8, 8, 8, 8, 0xFF, 8, 8, 8},
                                                {0x81, 0x42, 0x24, 0x18, 0x18, 0x24, 0x42, 0x81}};
            uint32_t v = was[y * N + x], p = gs_raw(&s, b.colour);
            int write = c.at[y][x] && w.at[y][x], u8 = (x - b.org_x + 80) % 8, v8 = (y - b.org_y + 80) % 8;

            if (b.kind == GB_NULL) { /* without a brush only what does not ask for one */
                write &= (rop >> 4) == (rop & 15u);
            } else if (b.kind == GB_HATCH && !((hatch[b.hatch][v8] >> (7 - u8)) & 1)) {
                p = gs_raw(&s, b.back);
                write &= b.opaque;
            } else if (b.kind == GB_PATTERN) {
                uint32_t q = gs_get(&pat, (x - b.org_x + 9 * pat.w) % pat.w, (y - b.org_y + 9 * pat.h) % pat.h);

                p = pat.mono ? gs_raw(&s, q ? b.back : b.text) : gs_raw(&s, gs_colour(&pat, q));
            }
            bad += now[y * N + x] != (write ? rop_slow(rop, p, 0, v) & all : v);
        }
    }
    CHECK(bad == 0, "%u pixels filled wrong: %u bits, brush %d, operation %02x", bad, s.bpp, b.kind, rop);
    free(was);
    free(now);
    gr_free(&clip);
    gr_free(&what);
    gone(&s);
    gone(&pat);
}

static void copying(void) {
    gsurf_t d = surface(N, N, g_bpp[rnd(6)]), other = surface(span(1, N), span(1, N), g_bpp[rnd(6)]), *s = rnd(2) ? &d : &other;
    gbrush_t b = {.colour = rnd(0x1000000), .text = rnd(0x1000000), .back = rnd(2) ? 0xFFFFFFu : gs_colour(&other, gs_get(&other, 0, 0)),
                  .key = rnd(2) ? 0xFFFFFFu : gs_colour(&other, gs_get(&other, 0, 0))};
    gbox_t to = {span(-5, N), span(-5, N), span(-25, 25), span(-25, 25)}, from = {span(-5, N), span(-5, N), to.w, to.h};
    uint32_t rop = rnd(2) ? ROP_SRCCOPY : rnd(256), all = d.bpp == 32u ? ~0u : (1u << d.bpp) - 1u, bad = 0;
    int asks = ((rop >> 2) & 0x33u) != (rop & 0x33u), same = s == &d;
    uint32_t *was = pixels(&d), *src = pixels(s), *now;
    grgn_t clip = {0};
    board_t c;

    if (rnd(2)) {
        from.w = span(-25, 25);
        from.h = span(-25, 25);
    }
    any_region(&clip);
    c = board(&clip);
    CHECK(gr_blt(&d, &clip, to, s, from, &b, rop), "copied");
    now = pixels(&d);
    for (int y = 0; y < N; y++) {
        for (int x = 0; x < N; x++) {
            /* Along each axis, as the two boxes lie: the middle of the pixel carried over. */
            int l = to.w < 0 ? to.x + to.w + 1 : to.x, t = to.h < 0 ? to.y + to.h + 1 : to.y, aw = abs(to.w), ah = abs(to.h);
            int fl = from.w < 0 ? from.x + from.w + 1 : from.x, ft = from.h < 0 ? from.y + from.h + 1 : from.y;
            uint32_t v = was[y * N + x], q = 0, want;
            int sx = 0, sy = 0, write = from.w && from.h && x >= l && x < l + aw && y >= t && y < t + ah && c.at[y][x];

            if (write) {
                sx = (int)(((x - l) + 0.5) * abs(from.w) / aw);
                sy = (int)(((y - t) + 0.5) * abs(from.h) / ah);
                sx = fl + ((to.w < 0) != (from.w < 0) ? abs(from.w) - 1 - sx : sx);
                sy = ft + ((to.h < 0) != (from.h < 0) ? abs(from.h) - 1 - sy : sy);
                if (asks) {
                    write = sx >= 0 && sx < s->w && sy >= 0 && sy < s->h;
                }
            }
            if (write && asks) {
                q = src[sy * s->w + sx];
                if (!same && !(s->mono && d.mono)) {
                    uint32_t colour = s->mono ? (q ? b.back : b.text) : gs_colour(s, q);

                    q = d.mono ? colour == b.key : gs_raw(&d, colour);
                }
                if (!same && s->bpp == d.bpp && d.bpp > 8u) {
                    q = src[sy * s->w + sx];   /* between two of one form nothing is turned into a colour */
                }
            }
            want = write ? rop_slow(rop, gs_raw(&d, b.colour), q, v) & all : v;
            bad += now[y * N + x] != want;
        }
    }
    CHECK(bad == 0, "%u pixels copied wrong: %u to %u bits, %s, %dx%d to %dx%d, operation %02x", bad, s->bpp, d.bpp,
          same ? "over itself" : "another", from.w, from.h, to.w, to.h, rop);
    free(was);
    free(src);
    free(now);
    gr_free(&clip);
    gone(&d);
    gone(&other);
}

static void lines(void) {
    gpoint_t a = {span(-30, N + 30), span(-30, N + 30)}, b = {span(-30, N + 30), span(-30, N + 30)};
    gpen_t pen = {.style = 0, .colour = 0xFFFFFFu, .rop = gr_rop2(13)};
    int ax = abs(b.x - a.x), ay = abs(b.y - a.y), n = ax > ay ? ax : ay;
    gsurf_t s = surface(N, N, 32);
    uint32_t phase = 0, bad = 0, count = 0;
    grgn_t all = {0};

    memset(s.stride < 0 ? s.bits + (ptrdiff_t)s.stride * (N - 1) : s.bits, 0, N * N * 4);
    gr_rect(&all, (grect_t){1, 2, N, N});
    gr_line(&s, &all, a, b, &pen, &phase);
    for (int y = 0; y < N; y++) {
        for (int x = 0; x < N; x++) {
            /* On the line is no further than half a pixel across, one in each step, not the last. */
            int i = ax >= ay ? abs(x - a.x) : abs(y - a.y), on = gs_get(&s, x, y) != 0u;
            double off = !n ? 0 : ax >= ay ? a.y + (double)(b.y - a.y) * i / n - y : a.x + (double)(b.x - a.x) * i / n - x;

            count += (uint32_t)on;
            bad += on && (i >= n || off > 0.5 || off < -0.5 || x < 1 || y < 2);
            if (n && i < n && off < 0.499 && off > -0.499 && x >= 1 && y >= 2 && (ax >= ay ? (x - a.x) * (b.x - a.x) : (y - a.y) * (b.y - a.y)) >= 0) {
                bad += !on;
            }
        }
    }
    CHECK(bad == 0 && phase == (uint32_t)n && count <= (uint32_t)n, "a line %d,%d to %d,%d: %u wrong", a.x, a.y, b.x, b.y, bad);
    gr_free(&all);
    gone(&s);
}

static void once(void) {
    static const uint32_t form[6] = {1, 4, 8, 16, 24, 32};
    gsurf_t s = surface(80, 20, 32);
    gfont_t f = {8, 16, 0, 0, 0xFFu};
    gpen_t pen = {.style = 1, .colour = 0xFFFFFFu, .rop = gr_rop2(13), .back = 0xFFu, .opaque = 1};
    grgn_t all = {0}, far = {0};
    uint32_t phase = 0, bad = 0;
    int32_t three = 3;

    for (uint32_t m = 1; m <= 16u; m++) {
        uint32_t c = gr_rop2(m);

        for (uint32_t i = 0; i < 4u; i++) {   /* R2_ codes less one: the answer for each pen and screen bit */
            uint32_t p = i & 2u ? ~0u : 0u, d = i & 1u ? ~0u : 0u;

            bad += gr_rop(c, p, 0, d) != (((m - 1u) >> i) & 1u ? ~0u : 0u) || gr_rop(c, p, ~0u, d) != gr_rop(c, p, 0, d);
        }
    }
    CHECK(bad == 0, "the pen's sixteen operations");
    for (uint32_t i = 0; i < 6u; i++) {
        gsurf_t t = surface(2, 2, form[i]);

        CHECK(gs_colour(&t, gs_raw(&t, 0xFFFFFFu)) == 0xFFFFFFu || (t.colours && !t.mono), "white is white in %u bits", form[i]);
        for (uint32_t raw = 0; raw < 65536u && t.bpp > 8u; raw++) {
            uint32_t v = raw * 0x01234567u & (t.mask[0] | t.mask[1] | t.mask[2]);

            bad += gs_raw(&t, gs_colour(&t, v)) != v;
        }
        gone(&t);
    }
    CHECK(bad == 0, "a pixel comes back from its colour");
    gs_put(&s, 0, 0, gs_raw(&s, 0x0000FFu));
    CHECK(gs_get(&s, 0, 0) == 0xFF0000u, "red is the third byte in memory");

    gr_rect(&all, (grect_t){0, 0, 80, 20});
    gr_fill_rect(&s, &all, (grect_t){0, 0, 80, 20}, &(gbrush_t){.colour = 0}, ROP_PATCOPY);
    gr_glyph(&s, &all, 2, 1, vibeos_font_glyph('L'), &f);
    for (int y = 0; y < 16; y++) {
        for (int x = 0; x < 8; x++) {
            bad += (gs_get(&s, x + 2, y + 1) != 0u) != ((vibeos_font_glyph('L')[y] >> x) & 1);
        }
    }
    CHECK(bad == 0, "a character as the font has it");
    f = (gfont_t){16, 32, 1, 1, 0xFFu};
    gr_glyph(&s, &all, -9, -9, vibeos_font_glyph('M'), &f);      /* twice as large, over the edge */

    gr_fill_rect(&s, &all, (grect_t){0, 0, 80, 20}, &(gbrush_t){.colour = 0}, ROP_PATCOPY);
    gr_line(&s, &all, (gpoint_t){0, 0}, (gpoint_t){10, 0}, &pen, &phase);
    gr_line(&s, &all, (gpoint_t){10, 0}, (gpoint_t){30, 0}, &pen, &phase);
    for (int x = 0; x < 30; x++) {
        bad += gs_get(&s, x, 0) != (x % 24 < 18 ? 0xFFFFFFu : 0xFF0000u);
    }
    CHECK(bad == 0, "dashes go on round a corner");
    phase = 0;
    gr_line(&s, &all, (gpoint_t){-2000000000, -2000000000}, (gpoint_t){2000000000, 2000000000}, &(gpen_t){.colour = 0xFF00u, .rop = 0xF0}, &phase);
    CHECK(gs_get(&s, 5, 5) == 0xFF00u, "a line from one end of the world to the other");
    CHECK(gr_polygon(&far, (gpoint_t[]){{-2000000000, 5}, {2000000000, 5}, {0, 2000000000}}, &three, 1, 0, 0, (grect_t){0, 0, 80, 20}) &&
              gr_has(&far, 79, 19) && !gr_has(&far, 0, 4), "and a triangle");
    CHECK(gr_rect(&far, (grect_t){-2147483647, -2147483647, 2147483647, 2147483647}) && gr_box(&far).r == GR_MAX, "cut to what is counted in");
    gr_move(&far, 2147483647, 2147483647);
    CHECK(gr_blt(&s, &all, (gbox_t){0, 0, 2147483647, 2147483647}, &s, (gbox_t){0, 0, -2147483647, 1}, NULL, ROP_SRCCOPY), "a copy of all there is");
    gr_free(&all);
    gr_free(&far);
    gone(&s);
}

int main(int argc, char **argv) {
    uint32_t seed = argc > 1 ? (uint32_t)strtoul(argv[1], NULL, 0) : 20270101u, rounds = argc > 2 ? (uint32_t)atoi(argv[2]) : 3000u;

    setvbuf(stdout, NULL, _IONBF, 0);
    g_seed = seed ? seed : 1u;
    printf("raster: seed %u, %u rounds\n", seed, rounds);
    once();
    for (uint32_t i = 0; i < rounds && !g_fail; i++) {
        regions();
        shapes();
        filling();
        copying();
        lines();
        if (g_fail) {
            printf("  in round %u\n", i);
        }
    }
    CHECK(g_blocks == 0, "%ld blocks were not given back", g_blocks);
    printf("raster: %d checks, %d failed\n", g_checks, g_fail);
    return g_fail != 0;
}
