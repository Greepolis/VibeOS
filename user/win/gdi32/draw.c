/* SPDX-License-Identifier: GPL-3.0-or-later */
/* What gdi32 draws (docs/abi/windows.md W9 step 2): figures, copies, device-independent
 * bitmaps and text, each turned into device pixels and given to raster.c. On the screen
 * everything succeeds and nobody sees it, until a window has pixels (step 3). */

#include "gdi.h"
#include "vibeos/font.h"
#include "vibeos_cp1252.h"

static int32_t least(int32_t a, int32_t b) { return a < b ? a : b; }
static int32_t size_of(int32_t v) { return v < 0 ? -v : v; }

static BOOL32 no_memory(void) {
    gh_error(ERROR_NOT_ENOUGH_MEMORY);
    return 0;
}

static BOOL32 wrong(void) {
    gh_error(ERROR_INVALID_PARAMETER);
    return 0;
}

/* ---- brushes and pens as raster.c takes them ------------------------------------------------ */

static gbrush_t brush_of(const dc_t *dc, uint64_t h) {
    gbrush_t b = {.kind = GB_NULL, .org_x = dc->org_x, .org_y = dc->org_y, .text = gdi_colour(dc->text_color),
                  .back = gdi_colour(dc->bk_color), .key = gdi_colour(dc->bk_color), .opaque = dc->bk_mode == OPAQUE};
    const obj_t *o = gdi_lookup(h);

    if (o && o->type == OBJ_BRUSH && o->u.brush.style != BS_NULL) {
        b.colour = gdi_colour(h == gdi_stock(DC_BRUSH) ? dc->dc_brush : o->u.brush.color);
        b.hatch = (uint32_t)o->u.brush.hatch;
        b.pattern = o->surf;
        b.kind = o->surf ? GB_PATTERN : o->u.brush.style == BS_HATCHED ? GB_HATCH : GB_SOLID;
    }
    return b;
}

typedef struct { int none, inside; int32_t width; gpen_t p; } pen_t;

/* A pen wider than a pixel is solid, whatever style it asks for, as CreatePen's is. */
static pen_t pen_of(const dc_t *dc) {
    const obj_t *o = gdi_lookup(dc->pen);
    pen_t n = {.none = 1};
    uint32_t style;

    if (!o || o->type != OBJ_PEN || (style = o->u.pen.style & PS_STYLE_MASK) == PS_NULL) {
        return n;
    }
    n.none = 0;
    n.inside = style == PS_INSIDEFRAME;
    n.width = size_of(gdi_scale(o->u.pen.width_x, dc->ve.x, dc->we.x));
    n.width = n.width > 1 ? n.width : 1;
    n.p = (gpen_t){.style = n.width > 1 ? 0u : style, .rop = gr_rop2((uint32_t)dc->rop2), .back = gdi_colour(dc->bk_color),
                   .colour = gdi_colour(dc->pen == gdi_stock(DC_PEN) ? dc->dc_pen : o->u.pen.color),
                   .opaque = dc->bk_mode == OPAQUE};
    return n;
}

static void fill(const target_t *t, const grgn_t *g, const gbrush_t *b) {
    gr_fill(t->s, &t->clip, g, b, gr_rop2((uint32_t)t->dc->rop2));
}

static void ink(const target_t *t, const grgn_t *g, const pen_t *n) {
    const gbrush_t b = {.colour = n->p.colour};

    gr_fill(t->s, &t->clip, g, &b, n->p.rop);
}

/* ---- lines ------------------------------------------------------------------------------- */

/* Device points, by the pen: thin ones point by point without the last, wide ones at once. */
static int draw_lines(const target_t *t, const pen_t *n, const gpoint_t *p, uint32_t count, int closed, uint32_t *phase) {
    grgn_t g = {0};

    if (!t->s || n->none || count == 0u) {
        return 1;
    }
    if (n->width > 1) {
        if (!gr_stroke(&g, p, count, closed, n->width, t->area)) {
            return 0;
        }
        ink(t, &g, n);
        gr_free(&g);
        return 1;
    }
    for (uint32_t i = 0; i + 1u < count; i++) {
        gr_line(t->s, &t->clip, p[i], p[i + 1u], &n->p, phase);
    }
    if (closed) {
        gr_line(t->s, &t->clip, p[count - 1u], p[0], &n->p, phase);
    }
    return 1;
}

static gpoint_t *device_points(const dc_t *dc, const gpoint_t *p, uint32_t n) {
    gpoint_t *d = ga_alloc(((size_t)n + 1u) * sizeof(*d));

    for (uint32_t i = 0; d && i < n; i++) {
        d[i] = (gpoint_t){gdi_x(dc, p[i].x), gdi_y(dc, p[i].y)};
    }
    return d;
}

static BOOL32 poly_line(uint64_t h, const gpoint_t *p, int32_t n, int from_here) {
    gpoint_t *d;
    uint32_t phase = 0;
    target_t t;
    pen_t pen;
    int ok;

    if (!gdi_target(h, &t)) {
        return 0;
    }
    if (!p || n < (from_here ? 1 : 2)) {
        return wrong();
    }
    d = ga_alloc(((size_t)n + 1u) * sizeof(*d));
    if (!d) {
        return no_memory();
    }
    d[0] = (gpoint_t){gdi_x(t.dc, t.dc->pos.x), gdi_y(t.dc, t.dc->pos.y)};
    for (int32_t i = 0; i < n; i++) {
        d[i + from_here] = (gpoint_t){gdi_x(t.dc, p[i].x), gdi_y(t.dc, p[i].y)};
    }
    pen = pen_of(t.dc);
    ok = draw_lines(&t, &pen, d, (uint32_t)(n + from_here), 0, from_here ? &t.dc->phase : &phase);
    ga_free(d);
    if (from_here) {
        t.dc->pos = p[n - 1];
    }
    return ok ? 1 : no_memory();
}

BOOL32 LineTo(uint64_t h, int32_t x, int32_t y) {
    const gpoint_t p = {x, y};

    return poly_line(h, &p, 1, 1);
}

BOOL32 Polyline(uint64_t h, const gpoint_t *p, int32_t n) { return poly_line(h, p, n, 0); }
BOOL32 PolylineTo(uint64_t h, const gpoint_t *p, uint32_t n) { return poly_line(h, p, (int32_t)n, 1); }

BOOL32 PolyPolyline(uint64_t h, const gpoint_t *p, const uint32_t *counts, uint32_t n) {
    for (uint32_t i = 0; i < n; i++) {
        if (!Polyline(h, p, (int32_t)counts[i])) {
            return 0;
        }
        p += counts[i];
    }
    return n != 0u;
}

/* ---- figures ----------------------------------------------------------------------------- */

/* The pixels of a region that have one outside it within dx across or dy down. */
static int edge_of(grgn_t *out, const grgn_t *g, int32_t dx, int32_t dy) {
    grgn_t in = {0}, at = {0};
    int ok = gr_copy(&in, g);

    for (int i = 0; ok && i < 4; i++) {
        ok = gr_copy(&at, g);
        if (ok) {
            gr_move(&at, i == 0 ? dx : i == 1 ? -dx : 0, i == 2 ? dy : i == 3 ? -dy : 0);
            ok = gr_combine(&in, &in, &at, GR_AND);
        }
    }
    ok = ok && gr_combine(out, g, &in, GR_DIFF);
    gr_free(&in);
    gr_free(&at);
    return ok;
}

/* A rectangle whose corners are an ellipse's, `ew` by `eh`; 0 for square ones. Without a pen
 * Windows leaves out the row and the column where it would have been. */
static BOOL32 figure(uint64_t h, int32_t l, int32_t top, int32_t r, int32_t b, int32_t ew, int32_t eh, int whole) {
    grgn_t g = {0}, ring = {0}, in = {0};
    gbrush_t brush;
    grect_t d;
    target_t t;
    pen_t n;
    int ok = 1;

    if (!gdi_target(h, &t)) {
        return 0;
    }
    d = gdi_rect(t.dc, l, top, r, b);
    ew = size_of(gdi_scale(ew, t.dc->ve.x, t.dc->we.x));
    eh = size_of(gdi_scale(eh, t.dc->ve.y, t.dc->we.y));
    if (t.dc->graphics == 2) {       /* GM_ADVANCED: the last row and column belong to it */
        d.r++;
        d.b++;
    }
    brush = brush_of(t.dc, t.dc->brush);
    n = pen_of(t.dc);
    if (!t.s || d.l >= d.r || d.t >= d.b) {
        return 1;
    }
    if (whole) {
        ew = eh = GR_MAX;
    }
    if (n.none) {
        d.r--;
        d.b--;
        ok = gr_round(&g, d, ew, eh);
    } else if (n.width == 1) {
        ok = gr_round(&g, d, ew, eh);
        if (ok && !ew && !eh) {      /* straight sides have dashes */
            const gpoint_t p[4] = {{d.l, d.t}, {d.r - 1, d.t}, {d.r - 1, d.b - 1}, {d.l, d.b - 1}};
            uint32_t phase = 0;

            ok = draw_lines(&t, &n, p, 4, 1, &phase) && gr_rect(&g, (grect_t){d.l + 1, d.t + 1, d.r - 1, d.b - 1});
        } else {
            ok = ok && edge_of(&ring, &g, 1, 1) && gr_combine(&g, &g, &ring, GR_DIFF);
        }
    } else {
        int32_t w = n.width, half = w / 2;
        grect_t out, inner;

        if (n.inside) {
            d = (grect_t){d.l + half, d.t + half, d.r - (w - 1) / 2, d.b - (w - 1) / 2};
        }
        out = (grect_t){d.l - half, d.t - half, d.r + (w - 1) / 2, d.b + (w - 1) / 2};
        inner = (grect_t){out.l + w, out.t + w, out.r - w, out.b - w};
        /* A round pen rounds even square corners. */
        ok = gr_round(&g, out, whole ? GR_MAX : ew + w, whole ? GR_MAX : eh + w) &&
             gr_round(&in, inner, whole ? GR_MAX : ew > w ? ew - w : 0, whole ? GR_MAX : eh > w ? eh - w : 0) &&
             gr_combine(&ring, &g, &in, GR_DIFF) && gr_copy(&g, &in);
    }
    if (ok) {
        fill(&t, &g, &brush);
        ink(&t, &ring, &n);
    }
    gr_free(&g);
    gr_free(&in);
    gr_free(&ring);
    return ok ? 1 : no_memory();
}

BOOL32 Rectangle(uint64_t h, int32_t l, int32_t t, int32_t r, int32_t b) { return figure(h, l, t, r, b, 0, 0, 0); }
BOOL32 Ellipse(uint64_t h, int32_t l, int32_t t, int32_t r, int32_t b) { return figure(h, l, t, r, b, 0, 0, 1); }
BOOL32 RoundRect(uint64_t h, int32_t l, int32_t t, int32_t r, int32_t b, int32_t w, int32_t eh) {
    return figure(h, l, t, r, b, w, eh, 0);
}

BOOL32 PolyPolygon(uint64_t h, const gpoint_t *p, const int32_t *counts, int32_t n) {
    grgn_t g = {0};
    uint32_t total = 0;
    gpoint_t *d;
    target_t t;
    pen_t pen;
    int ok;

    if (!gdi_target(h, &t)) {
        return 0;
    }
    if (!p || !counts || n < 1) {
        return wrong();
    }
    for (int32_t i = 0; i < n; i++) {
        if (counts[i] < 2) {
            return wrong();
        }
        total += (uint32_t)counts[i];
    }
    d = device_points(t.dc, p, total);
    if (!d) {
        return no_memory();
    }
    pen = pen_of(t.dc);
    ok = !t.s || gr_polygon(&g, d, counts, (uint32_t)n, t.dc->fill_mode == 2, 0, t.area);
    if (ok && t.s) {
        const gbrush_t b = brush_of(t.dc, t.dc->brush);

        fill(&t, &g, &b);
        for (int32_t i = 0, at = 0; ok && i < n; at += counts[i++]) {
            uint32_t phase = 0;

            ok = draw_lines(&t, &pen, d + at, (uint32_t)counts[i], 1, &phase);
        }
    }
    gr_free(&g);
    ga_free(d);
    return ok ? 1 : no_memory();
}

BOOL32 Polygon(uint64_t h, const gpoint_t *p, int32_t n) { return PolyPolygon(h, p, &n, 1); }

/* ---- regions filled ------------------------------------------------------------------------ */

static BOOL32 fill_region(uint64_t h, uint64_t rgn, uint64_t brush, int32_t fw, int32_t fh, int invert) {
    obj_t *o = gdi_typed(rgn, OBJ_REGION);
    grgn_t g = {0};
    gbrush_t b;
    target_t t;
    int ok;

    if (!o || !gdi_target(h, &t) || (!invert && !gdi_typed(brush, OBJ_BRUSH))) {
        return 0;
    }
    if (!t.s) {
        return 1;
    }
    ok = gdi_region(t.dc, &g, &o->u.rgn);
    if (ok && (fw || fh)) {
        ok = edge_of(&g, &g, size_of(gdi_scale(fw, t.dc->ve.x, t.dc->we.x)), size_of(gdi_scale(fh, t.dc->ve.y, t.dc->we.y)));
    }
    if (ok && invert) {
        gr_fill(t.s, &t.clip, &g, NULL, 0x55u);   /* DSTINVERT */
    } else if (ok) {
        b = brush_of(t.dc, brush);
        fill(&t, &g, &b);
    }
    gr_free(&g);
    return ok ? 1 : no_memory();
}

BOOL32 FillRgn(uint64_t h, uint64_t rgn, uint64_t brush) { return fill_region(h, rgn, brush, 0, 0, 0); }
BOOL32 InvertRgn(uint64_t h, uint64_t rgn) { return fill_region(h, rgn, 0, 0, 0, 1); }
BOOL32 FrameRgn(uint64_t h, uint64_t rgn, uint64_t brush, int32_t w, int32_t fh) {
    return w > 0 && fh > 0 && fill_region(h, rgn, brush, w, fh, 0);
}
BOOL32 PaintRgn(uint64_t h, uint64_t rgn) {
    dc_t *dc = gdi_dc(h);

    return dc && fill_region(h, rgn, dc->brush, 0, 0, 0);
}

/* ---- pixels and copies --------------------------------------------------------------------- */

static int pixel_at(const target_t *t, int32_t *x, int32_t *y) {
    *x = gdi_x(t->dc, *x);
    *y = gdi_y(t->dc, *y);
    return t->s && *x >= 0 && *x < t->s->w && *y >= 0 && *y < t->s->h && gr_has(&t->clip, *x, *y);
}

uint32_t GetPixel(uint64_t h, int32_t x, int32_t y) {
    target_t t;

    return gdi_target(h, &t) && pixel_at(&t, &x, &y) ? gs_colour(t.s, gs_get(t.s, x, y)) : CLR_INVALID;
}

uint32_t SetPixel(uint64_t h, int32_t x, int32_t y, uint32_t c) {
    uint32_t raw;
    target_t t;

    if (!gdi_target(h, &t) || !pixel_at(&t, &x, &y)) {
        return CLR_INVALID;
    }
    raw = gs_raw(t.s, gdi_colour(c));
    gs_put(t.s, x, y, raw);
    return gs_colour(t.s, raw);
}

BOOL32 SetPixelV(uint64_t h, int32_t x, int32_t y, uint32_t c) { return SetPixel(h, x, y, c) != CLR_INVALID; }

static gbox_t device_box(const dc_t *dc, int32_t x, int32_t y, int32_t w, int32_t h) {
    int32_t l = gdi_x(dc, x), t = gdi_y(dc, y);

    return (gbox_t){l, t, (int32_t)((int64_t)gdi_x(dc, (int32_t)((uint32_t)x + (uint32_t)w)) - l),
                    (int32_t)((int64_t)gdi_y(dc, (int32_t)((uint32_t)y + (uint32_t)h)) - t)};
}

/* A raster operation is asked for by a code whose second byte from the top is its number. */
static uint32_t rop_number(uint32_t rop) { return (rop >> 16) & 0xFFu; }

BOOL32 StretchBlt(uint64_t h, int32_t x, int32_t y, int32_t w, int32_t hh, uint64_t from, int32_t sx, int32_t sy, int32_t sw,
                  int32_t sh, uint32_t rop) {
    const uint32_t n = rop_number(rop);
    target_t t, s;
    gbrush_t b;

    if (!gdi_target(h, &t) || (gr_uses_source(n) && !gdi_target(from, &s))) {
        return 0;
    }
    if (!t.s) {
        return 1;
    }
    b = brush_of(t.dc, t.dc->brush);
    if (gr_uses_source(n)) {
        static uint8_t black[4];
        gsurf_t dark;

        b.key = gdi_colour(s.dc->bk_color);
        if (!s.s) {                  /* the screen, which a program reads as black */
            (void)gs_init(&dark, black, 1, 1, 4, 32);
            return gr_blt(t.s, &t.clip, device_box(t.dc, x, y, w, hh), &dark, (gbox_t){0, 0, 1, 1}, &b, n) ? 1 : no_memory();
        }
        return gr_blt(t.s, &t.clip, device_box(t.dc, x, y, w, hh), s.s, device_box(s.dc, sx, sy, sw, sh), &b, n) ? 1 : no_memory();
    }
    (void)gr_blt(t.s, &t.clip, device_box(t.dc, x, y, w, hh), NULL, (gbox_t){0, 0, 1, 1}, &b, n);
    return 1;
}

BOOL32 BitBlt(uint64_t h, int32_t x, int32_t y, int32_t w, int32_t hh, uint64_t from, int32_t sx, int32_t sy, uint32_t rop) {
    return StretchBlt(h, x, y, w, hh, from, sx, sy, w, hh, rop);
}

BOOL32 PatBlt(uint64_t h, int32_t x, int32_t y, int32_t w, int32_t hh, uint32_t rop) {
    return !gr_uses_source(rop_number(rop)) && StretchBlt(h, x, y, w, hh, 0, 0, 0, w, hh, rop);
}

BOOL32 GdiFlush(void) { return 1; }

/* ---- bitmaps a program describes --------------------------------------------------------- */

typedef struct {
    uint32_t size;
    int32_t width, height;
    uint16_t planes, bpp;
    uint32_t compression, image;
    int32_t per_x, per_y;
    uint32_t used, important;
} dibhead_t;   /* BITMAPINFOHEADER */

typedef struct {
    gsurf_t s;                       /* its form; no bits yet */
    int32_t h, stride;
    int top_down;
    uint32_t table;                  /* where its colours are, from the header's start */
} dib_t;

#define DIB_MOST 0x10000000u         /* a quarter of a gigabyte of pixels */

static uint32_t rd32(const void *p, uint32_t at) {
    const uint8_t *b = (const uint8_t *)p + at;

    return b[0] | ((uint32_t)b[1] << 8) | ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
}

static void wr32(void *p, uint32_t at, uint32_t v) {
    for (uint32_t i = 0; i < 4u; i++) {
        ((uint8_t *)p)[at + i] = (uint8_t)(v >> (8u * i));
    }
}

static uint32_t swapped(uint32_t c) { return ((c & 255u) << 16) | (c & 0xFF00u) | ((c >> 16) & 255u); }

/* A header of any of Windows' sizes, and its colours. Compressed ones are refused (WO-105). */
static int dib_of(const void *info, uint32_t usage, dib_t *d) {
    uint32_t size, bpp, compression = 0, used = 0, step = 4;
    int32_t w, h;

    if (!info || usage > 1u) {
        return 0;
    }
    size = rd32(info, 0);
    if (size == 12u) {               /* BITMAPCOREHEADER */
        w = (int32_t)(rd32(info, 4) & 0xFFFFu);
        h = (int32_t)(rd32(info, 4) >> 16);
        bpp = rd32(info, 8) >> 16;
        step = 3;
    } else if (size >= 40u && size <= 124u) {
        w = (int32_t)rd32(info, 4);
        h = (int32_t)rd32(info, 8);
        bpp = rd32(info, 12) >> 16;
        compression = rd32(info, 16);
        used = rd32(info, 32);
    } else {
        return 0;
    }
    if (w <= 0 || h == 0 || h < -GR_MAX || h > GR_MAX || w > GR_MAX || !gs_init(&d->s, NULL, w, size_of(h), 0, bpp) ||
        (compression != 0u && (compression != 3u || (bpp != 16u && bpp != 32u)))) {
        return 0;
    }
    d->stride = (int32_t)(((uint64_t)(uint32_t)w * bpp + 31u) / 32u * 4u);
    if ((uint64_t)(uint32_t)d->stride * (uint32_t)size_of(h) > DIB_MOST) {
        return 0;
    }
    d->top_down = h < 0;
    d->h = size_of(h);
    d->table = size + (compression == 3u && size == 40u ? 12u : 0u);
    if (compression == 3u) {
        for (uint32_t i = 0; i < 3u; i++) {
            d->s.mask[i] = rd32(info, 40u + 4u * i);
        }
    }
    d->s.mono = 0;
    if (bpp <= 8u) {
        d->s.colours = 1u << bpp;
        used = used && used < d->s.colours ? used : d->s.colours;
        for (uint32_t i = 0; i < d->s.colours; i++) {
            if (i >= used) {
                d->s.pal[i] = 0;
            } else if (usage == 1u) { /* DIB_PAL_COLORS: indices of 16 bits into the palette */
                const uint8_t *at = (const uint8_t *)info + d->table + 2u * i;

                d->s.pal[i] = gdi_colour(0x01000000u | at[0] | ((uint32_t)at[1] << 8));
            } else {
                const uint8_t *at = (const uint8_t *)info + d->table + step * i;

                d->s.pal[i] = at[2] | ((uint32_t)at[1] << 8) | ((uint32_t)at[0] << 16);
            }
        }
    }
    return 1;
}

/* `lines` rows of it in memory, the first of them at `bits`, whichever way up they are. */
static gsurf_t dib_rows(const dib_t *d, const void *bits, int32_t lines) {
    gsurf_t s = d->s;
    uint8_t *at = (uint8_t *)(uintptr_t)bits;

    s.h = lines;
    s.stride = d->top_down ? d->stride : -d->stride;
    s.bits = d->top_down ? at : at + (ptrdiff_t)d->stride * (lines - 1);
    return s;
}

uint64_t CreateDIBSection(uint64_t dc, const void *info, uint32_t usage, void **bits, uint64_t section, uint32_t offset) {
    obj_t o = {0};
    uint64_t h;
    dib_t d;

    (void)dc, (void)offset;
    if (bits) {
        *bits = NULL;
    }
    if (section) {                   /* pixels in a file mapping: WO-105 */
        gh_error(ERROR_CALL_NOT_IMPLEMENTED);
        return 0;
    }
    if (!dib_of(info, usage, &d)) {
        (void)wrong();
        return 0;
    }
    o.surf = gdi_surface(d.s.w, d.h, d.stride, d.s.bpp, !d.top_down);
    if (!o.surf) {
        (void)no_memory();
        return 0;
    }
    d.s.bits = o.surf->bits;
    d.s.stride = o.surf->stride;
    d.s.h = d.h;
    *o.surf = d.s;
    o.dib = rd32(info, 0) >= 40u && rd32(info, 16) == 3u ? 2u : 1u;
    o.u.bitmap = (bitmap_t){.width = d.s.w, .height = d.h, .width_bytes = d.stride, .planes = 1, .bpp = (uint16_t)d.s.bpp,
                            .bits = d.top_down ? d.s.bits : d.s.bits - (ptrdiff_t)d.stride * (d.h - 1)};
    h = gdi_add(OBJ_BITMAP, &o);
    if (!h) {
        ga_free(o.surf);
    } else if (bits) {
        *bits = o.u.bitmap.bits;
    }
    return h;
}

static gsurf_t *table_of(uint64_t h) {
    target_t t;

    return gdi_target(h, &t) && t.s && t.s->colours && !t.s->mono ? (gsurf_t *)(uintptr_t)t.s : NULL;
}

uint32_t GetDIBColorTable(uint64_t h, uint32_t start, uint32_t n, void *out) {
    const gsurf_t *s = table_of(h);
    uint32_t i;

    for (i = 0; s && out && i < n && start + i < s->colours; i++) {
        wr32(out, 4u * i, swapped(s->pal[start + i]));
    }
    return i;
}

uint32_t SetDIBColorTable(uint64_t h, uint32_t start, uint32_t n, const void *in) {
    gsurf_t *s = table_of(h);
    uint32_t i;

    for (i = 0; s && in && i < n && start + i < s->colours; i++) {
        s->pal[start + i] = swapped(rd32(in, 4u * i));
    }
    return i;
}

/* Between a bitmap's rows and a program's: which of the image's rows the first of `lines` is. */
static int32_t first_row(const dib_t *d, int32_t h, uint32_t start, int32_t lines) {
    return d->top_down ? (int32_t)start : h - (int32_t)start - lines;
}

int32_t GetDIBits(uint64_t dc, uint64_t bitmap, uint32_t start, uint32_t lines, void *bits, void *info, uint32_t usage) {
    obj_t *o = gdi_typed(bitmap, OBJ_BITMAP);
    gbrush_t plain = {.kind = GB_NULL, .back = 0xFFFFFFu, .key = 0xFFFFFFu};
    gsurf_t to;
    dib_t d;
    grect_t all;
    grgn_t clip = {1, 1, &all};
    uint32_t size = info ? rd32(info, 0) : 0u;
    int32_t n;

    if (!o || !o->surf || !info || !gdi_dc(dc)) {
        return 0;
    }
    if (!bits && size >= 40u && rd32(info, 12) >> 16 == 0u) {   /* only asked what it is */
        const gsurf_t *s = o->surf;

        wr32(info, 4, (uint32_t)s->w);
        wr32(info, 8, (uint32_t)s->h);
        wr32(info, 12, 1u | (s->bpp << 16));
        wr32(info, 16, s->bpp == 16u || s->bpp == 32u ? 3u : 0u);
        wr32(info, 20, ((uint32_t)s->w * s->bpp + 31u) / 32u * 4u * (uint32_t)s->h);
        for (uint32_t at = 24; at < 40u; at += 4u) {
            wr32(info, at, 0);
        }
        return 1;
    }
    if (size == 12u) {               /* its colours are filled in here, and until then are noise */
        usage = 0;
    }
    if (!dib_of(info, usage, &d)) {
        (void)wrong();
        return 0;
    }
    if (d.s.bpp <= 8u) {             /* the bitmap's own colours if it has as many, else the system's */
        gsurf_t own = d.s;

        if (o->surf->bpp == d.s.bpp) {
            own = *o->surf;
        } else {
            gdi_palette(&own);
        }
        for (uint32_t i = 0; i < 1u << d.s.bpp; i++) {
            uint32_t c = swapped(own.pal[i]);

            d.s.pal[i] = own.pal[i];
            if (size == 12u) {
                for (uint32_t k = 0; k < 3u; k++) {
                    ((uint8_t *)info)[d.table + 3u * i + k] = (uint8_t)(c >> (8u * k));
                }
            } else if (usage == 0u) {
                wr32(info, d.table + 4u * i, c);
            }
        }
    } else if (size >= 40u && rd32(info, 16) == 3u) {
        gsurf_t usual;

        (void)gs_init(&usual, NULL, 1, 1, 0, d.s.bpp);
        for (uint32_t i = 0; i < 3u; i++) {
            d.s.mask[i] = o->surf->bpp == d.s.bpp ? o->surf->mask[i] : usual.mask[i];
            wr32(info, 40u + 4u * i, d.s.mask[i]);
        }
    }
    if (size >= 40u) {
        wr32(info, 20, (uint32_t)d.stride * (uint32_t)d.h);
    }
    if (!bits) {
        return d.h;
    }
    if (start >= (uint32_t)o->surf->h || !lines) {
        return 0;
    }
    n = (int32_t)(lines < (uint32_t)o->surf->h - start ? lines : (uint32_t)o->surf->h - start);
    to = dib_rows(&d, bits, n);
    all = (grect_t){0, 0, to.w, to.h};
    return gr_blt(&to, &clip, (gbox_t){0, 0, least(to.w, o->surf->w), n}, o->surf,
                  (gbox_t){0, first_row(&d, o->surf->h, start, n), least(to.w, o->surf->w), n}, &plain, ROP_SRCCOPY) ? n : 0;
}

static int32_t set_rows(gsurf_t *s, uint32_t start, uint32_t lines, const void *bits, const void *info, uint32_t usage) {
    grect_t all = {0, 0, s->w, s->h};
    const grgn_t clip = {1, 1, &all};
    const gsurf_t was = *s;
    gsurf_t from;
    int32_t n;
    dib_t d;
    int ok;

    if (!bits || !dib_of(info, usage, &d)) {
        return wrong();
    }
    if (start >= (uint32_t)d.h || !lines) {
        return 0;
    }
    n = (int32_t)(lines < (uint32_t)d.h - start ? lines : (uint32_t)d.h - start);
    from = dib_rows(&d, bits, n);
    s->mono = 0;                     /* to black and white it is the nearer, not what the background is */
    ok = gr_blt(s, &clip, (gbox_t){0, first_row(&d, s->h, start, n), least(from.w, s->w), n}, &from,
                (gbox_t){0, 0, least(from.w, s->w), n}, NULL, ROP_SRCCOPY);
    s->mono = was.mono;
    return ok ? n : no_memory();
}

int32_t SetDIBits(uint64_t dc, uint64_t bitmap, uint32_t start, uint32_t lines, const void *bits, const void *info, uint32_t usage) {
    obj_t *o = gdi_typed(bitmap, OBJ_BITMAP);

    (void)dc;
    return o && o->surf ? set_rows(o->surf, start, lines, bits, info, usage) : 0;
}

uint64_t CreateCompatibleBitmap(uint64_t dc, int32_t w, int32_t h);
BOOL32 DeleteObject(uint64_t h);

uint64_t CreateDIBitmap(uint64_t dc, const dibhead_t *head, uint32_t init, const void *bits, const void *info, uint32_t usage) {
    uint64_t h;

    if (!head || head->width < 0) {
        return 0;
    }
    h = CreateCompatibleBitmap(dc, head->width, size_of(head->height));
    if (h && (init & 4u) && bits && info) {   /* CBM_INIT */
        (void)SetDIBits(dc, h, 0, (uint32_t)size_of(head->height), bits, info, usage);
    }
    return h;
}

/* Pixels straight from a program's memory. Where they come from counts from the image's
 * bottom when it is the bottom that comes first. */
int32_t StretchDIBits(uint64_t h, int32_t x, int32_t y, int32_t w, int32_t hh, int32_t sx, int32_t sy, int32_t sw, int32_t sh,
                      const void *bits, const void *info, uint32_t usage, uint32_t rop) {
    gsurf_t from;
    gbox_t at;
    gbrush_t b;
    target_t t;
    dib_t d;

    if (!gdi_target(h, &t)) {
        return 0;
    }
    if (!bits || !dib_of(info, usage, &d)) {
        return wrong();
    }
    if (t.s) {
        from = dib_rows(&d, bits, d.h);
        at = (gbox_t){sx, d.top_down ? sy : d.h - sy - sh - (sh < 0), sw, sh};
        b = brush_of(t.dc, t.dc->brush);
        if (!gr_blt(t.s, &t.clip, device_box(t.dc, x, y, w, hh), &from, at, &b, rop_number(rop))) {
            return no_memory();
        }
    }
    return d.h;
}

/* One pixel of it is one of the device's, whatever the coordinates are. */
int32_t SetDIBitsToDevice(uint64_t h, int32_t x, int32_t y, uint32_t w, uint32_t hh, int32_t sx, int32_t sy, uint32_t start,
                          uint32_t lines, const void *bits, const void *info, uint32_t usage) {
    gsurf_t from;
    gbrush_t b;
    target_t t;
    int32_t n;
    dib_t d;

    if (!gdi_target(h, &t)) {
        return 0;
    }
    if (!bits || !dib_of(info, usage, &d)) {
        return wrong();
    }
    if (start >= (uint32_t)d.h || !lines || w > (uint32_t)GR_MAX || hh > (uint32_t)GR_MAX) {
        return 0;
    }
    n = (int32_t)(lines < (uint32_t)d.h - start ? lines : (uint32_t)d.h - start);
    if (t.s && w && hh) {
        gbox_t to = {gdi_x(t.dc, x), gdi_y(t.dc, y), (int32_t)w, (int32_t)hh};
        gbox_t at = {sx, d.top_down ? sy - (int32_t)start : (int32_t)start + n - sy - (int32_t)hh, (int32_t)w, (int32_t)hh};

        from = dib_rows(&d, bits, n);
        b = brush_of(t.dc, t.dc->brush);
        if (!gr_blt(t.s, &t.clip, to, &from, at, &b, ROP_SRCCOPY)) {
            return no_memory();
        }
    }
    return n;
}

/* ---- brushes with a picture ---------------------------------------------------------------- */

static uint64_t pattern_brush(const gsurf_t *s, uint32_t style, uint64_t hatch) {
    grect_t all = {0, 0, s->w, s->h};
    const grgn_t clip = {1, 1, &all};
    obj_t o = {0};
    gsurf_t *own = gdi_surface(s->w, s->h, (int32_t)(((uint64_t)(uint32_t)s->w * s->bpp + 31u) / 32u * 4u), s->bpp, 0);
    uint64_t h;

    if (!own) {
        (void)no_memory();
        return 0;
    }
    for (uint32_t i = 0; i < 3u; i++) {
        own->mask[i] = s->mask[i];
    }
    own->colours = s->colours;
    own->mono = s->mono;
    for (uint32_t i = 0; i < 256u; i++) {
        own->pal[i] = s->pal[i];
    }
    (void)gr_blt(own, &clip, (gbox_t){0, 0, s->w, s->h}, s, (gbox_t){0, 0, s->w, s->h}, NULL, ROP_SRCCOPY);
    o.surf = own;
    o.u.brush = (logbrush_t){style, 0, hatch};
    h = gdi_add(OBJ_BRUSH, &o);
    if (!h) {
        ga_free(own);
    }
    return h;
}

uint64_t CreatePatternBrush(uint64_t bitmap) {
    obj_t *o = gdi_typed(bitmap, OBJ_BITMAP);

    return o && o->surf ? pattern_brush(o->surf, BS_PATTERN, bitmap) : 0;
}

uint64_t CreateDIBPatternBrushPt(const void *packed, uint32_t usage) {
    gsurf_t s;
    uint32_t used;
    dib_t d;

    if (!dib_of(packed, usage, &d)) {
        (void)wrong();
        return 0;
    }
    used = d.s.colours;
    if (used && rd32(packed, 0) >= 40u && rd32(packed, 32) && rd32(packed, 32) < used) {
        used = rd32(packed, 32);
    }
    s = dib_rows(&d, (const uint8_t *)packed + d.table + used * (usage == 1u ? 2u : rd32(packed, 0) == 12u ? 3u : 4u), d.h);
    return pattern_brush(&s, BS_DIBPATTERN, 0);
}

/* ---- text ---------------------------------------------------------------------------------- */

/* One font, of one size, and its whole multiples: the nearest to what is asked for, as Windows
 * takes a raster font. Others come with TrueType (WO-105). */
typedef struct { gfont_t f; int32_t ascent; int under, strike, fixed; } face_t;

static face_t face_of(const dc_t *dc) {
    const obj_t *o = gdi_lookup(dc->font);
    const logfont_t *l = o && o->type == OBJ_FONT ? &o->u.font : NULL;
    face_t v = {.f = {8, 16, 0, 0, 0}, .ascent = 12};
    int32_t k = 1, cell;

    if (!l) {
        return v;
    }
    cell = size_of(gdi_scale(l->height, dc->ve.y, dc->we.y));
    cell = cell > 4096 ? 4096 : cell;
    if (l->height < 0) {
        cell = (cell * 16 + 6) / 13;   /* the character's height, without what is above it */
    }
    k = cell ? (cell + 8) / 16 : 1;
    k = k ? k : 1;
    v.f.h = 16 * k;
    v.f.w = 8 * k;
    if (l->width) {
        int32_t w = (size_of(gdi_scale(l->width, dc->ve.x, dc->we.x)) + 4) / 8;

        v.f.w = 8 * (w < 1 ? 1 : w > 256 ? 256 : w);
    }
    v.ascent = 12 * k;
    v.f.bold = l->weight >= 600;
    v.f.italic = l->italic != 0u;
    v.under = l->underline != 0u;
    v.strike = l->strike != 0u;
    return v;
}

static int32_t to_logical(const dc_t *dc, int32_t v, int down) {
    return size_of(down ? gdi_scale(v, dc->we.y, dc->ve.y) : gdi_scale(v, dc->we.x, dc->ve.x));
}

static int32_t advance(const dc_t *dc, const face_t *f) { return f->f.w + gdi_scale(dc->char_extra, dc->ve.x, dc->we.x); }

/* Bytes as Windows-1252 into UTF-16; what is returned is freed. */
static wch *wide_of(const char *s, int32_t n) {
    wch *w = n >= 0 && (s || !n) ? ga_alloc(((size_t)n + 1u) * sizeof(*w)) : NULL;

    for (int32_t i = 0; w && i < n; i++) {
        w[i] = vibeos_cp1252((uint8_t)s[i]);
    }
    return w;
}

static int32_t length_a(const char *s) {
    int32_t n = 0;

    while (s && s[n]) {
        n++;
    }
    return n;
}

#define TA_UPDATECP 1u
#define TA_RIGHT    2u
#define TA_CENTER   6u
#define TA_BOTTOM   8u
#define TA_BASELINE 24u
#define ETO_OPAQUE  2u
#define ETO_CLIPPED 4u

BOOL32 ExtTextOutW(uint64_t h, int32_t x, int32_t y, uint32_t options, const grect_t *r, const wch *s, uint32_t n, const int32_t *dx) {
    grgn_t cut = {0}, one = {0};
    gbrush_t back;
    int64_t total = 0;
    grect_t box = {0, 0, 0, 0};
    gpoint_t at;
    target_t t;
    uint32_t side, up;
    face_t f;

    if (!gdi_target(h, &t)) {
        return 0;
    }
    if (n > 0x100000u || (n && !s) || ((options & (ETO_OPAQUE | ETO_CLIPPED)) && !r && n == 0u)) {
        return wrong();
    }
    f = face_of(t.dc);
    f.f.colour = gdi_colour(t.dc->text_color);
    back = (gbrush_t){.colour = gdi_colour(t.dc->bk_color)};
    at = t.dc->align & TA_UPDATECP ? t.dc->pos : (gpoint_t){x, y};
    at = (gpoint_t){gdi_x(t.dc, at.x), gdi_y(t.dc, at.y)};
    for (uint32_t i = 0; i < n; i++) {
        total += dx ? gdi_scale(dx[i], t.dc->ve.x, t.dc->we.x) : advance(t.dc, &f);
    }
    total = total > GR_MAX ? GR_MAX : total < 0 ? 0 : total;
    side = t.dc->align & TA_CENTER;
    up = t.dc->align & TA_BASELINE;
    if (t.dc->align & TA_UPDATECP) {   /* where the next goes on, in the program's own units */
        int32_t went = gdi_scale((int32_t)total, t.dc->we.x, t.dc->ve.x);

        t.dc->pos.x += side == TA_RIGHT ? -went : side == TA_CENTER ? 0 : went;
    }
    at.x -= side == TA_RIGHT ? (int32_t)total : side == TA_CENTER ? (int32_t)total / 2 : 0;
    at.y -= up == TA_BASELINE ? f.ascent : up == TA_BOTTOM ? f.f.h : 0;
    if (!t.s) {
        return 1;
    }
    if (r) {
        box = gdi_rect(t.dc, r->l, r->t, r->r, r->b);
        if (options & ETO_OPAQUE) {
            gr_fill_rect(t.s, &t.clip, box, &back, ROP_PATCOPY);
        }
        if (options & ETO_CLIPPED) {
            int ok = gr_rect(&one, box) && gr_combine(&cut, &t.clip, &one, GR_AND);

            gr_free(&one);
            if (!ok) {
                return no_memory();
            }
            t.clip = cut;
        }
    }
    if (t.dc->bk_mode == OPAQUE) {
        gr_fill_rect(t.s, &t.clip, (grect_t){at.x, at.y, at.x + (int32_t)total, at.y + f.f.h}, &back, ROP_PATCOPY);
    }
    for (uint32_t i = 0, px = (uint32_t)at.x; i < n; i++) {
        uint32_t c = s[i];

        /* Half a pair takes the place of one character, and the other half is not drawn. */
        if (c != ' ' && !(c >= 0xDC00u && c < 0xE000u)) {
            gr_glyph(t.s, &t.clip, (int32_t)px, at.y, vibeos_font_glyph(c), &f.f);
        }
        px += (uint32_t)(dx ? gdi_scale(dx[i], t.dc->ve.x, t.dc->we.x) : advance(t.dc, &f));
    }
    for (int i = 0; i < 2; i++) {
        int32_t k = f.f.h / 16, line = at.y + (i ? f.f.h / 2 : f.ascent + k);

        back.colour = f.f.colour;
        if (i ? f.strike : f.under) {
            gr_fill_rect(t.s, &t.clip, (grect_t){at.x, line, at.x + (int32_t)total, line + k}, &back, ROP_PATCOPY);
        }
    }
    gr_free(&cut);
    return 1;
}

BOOL32 ExtTextOutA(uint64_t h, int32_t x, int32_t y, uint32_t options, const grect_t *r, const char *s, uint32_t n, const int32_t *dx) {
    wch *w = n <= 0x100000u ? wide_of(s, (int32_t)n) : NULL;
    BOOL32 ok = w ? ExtTextOutW(h, x, y, options, r, w, n, dx) : wrong();

    ga_free(w);
    return ok;
}

BOOL32 TextOutW(uint64_t h, int32_t x, int32_t y, const wch *s, int32_t n) { return n >= 0 ? ExtTextOutW(h, x, y, 0, NULL, s, (uint32_t)n, NULL) : 0; }
BOOL32 TextOutA(uint64_t h, int32_t x, int32_t y, const char *s, int32_t n) { return n >= 0 ? ExtTextOutA(h, x, y, 0, NULL, s, (uint32_t)n, NULL) : 0; }

/* How far a text goes: all of it, how much of it is within `most`, and where each one ends. */
BOOL32 GetTextExtentExPointW(uint64_t h, const wch *s, int32_t n, int32_t most, int32_t *fit, int32_t *ends, gpoint_t *size) {
    dc_t *dc = gdi_dc(h);
    int32_t step, in = 0;
    face_t f;

    if (!dc || n < 0 || !size || (n && !s)) {
        return 0;
    }
    f = face_of(dc);
    step = advance(dc, &f);
    for (int32_t i = 0; i < n; i++) {
        int32_t end = to_logical(dc, (int32_t)(((int64_t)i + 1) * step), 0);

        if (fit && end > most) {
            break;
        }
        in++;
        if (ends) {
            ends[i] = end;
        }
    }
    if (fit) {
        *fit = in;
    }
    *size = (gpoint_t){to_logical(dc, (int32_t)((int64_t)n * step), 0), to_logical(dc, f.f.h, 1)};
    return 1;
}

/* One byte is one character, so the same text is as long either way. */
BOOL32 GetTextExtentExPointA(uint64_t h, const char *s, int32_t n, int32_t most, int32_t *fit, int32_t *ends, gpoint_t *size) {
    return GetTextExtentExPointW(h, (const wch *)(const void *)s, n, most, fit, ends, size);
}
BOOL32 GetTextExtentPoint32W(uint64_t h, const wch *s, int32_t n, gpoint_t *size) { return GetTextExtentExPointW(h, s, n, 0, NULL, NULL, size); }
BOOL32 GetTextExtentPoint32A(uint64_t h, const char *s, int32_t n, gpoint_t *size) { return GetTextExtentExPointA(h, s, n, 0, NULL, NULL, size); }
BOOL32 GetTextExtentPointW(uint64_t h, const wch *s, int32_t n, gpoint_t *size) { return GetTextExtentPoint32W(h, s, n, size); }
BOOL32 GetTextExtentPointA(uint64_t h, const char *s, int32_t n, gpoint_t *size) { return GetTextExtentPoint32A(h, s, n, size); }

static BOOL32 widths(uint64_t h, uint32_t first, uint32_t last, int32_t *out) {
    dc_t *dc = gdi_dc(h);
    face_t f;

    if (!dc || !out || last < first || last - first > 0xFFFFu) {
        return 0;
    }
    f = face_of(dc);
    for (uint32_t i = 0; i <= last - first; i++) {
        out[i] = to_logical(dc, f.f.w, 0);
    }
    return 1;
}

BOOL32 GetCharWidth32W(uint64_t h, uint32_t first, uint32_t last, int32_t *out) { return widths(h, first, last, out); }
BOOL32 GetCharWidth32A(uint64_t h, uint32_t first, uint32_t last, int32_t *out) { return widths(h, first, last, out); }
BOOL32 GetCharWidthW(uint64_t h, uint32_t first, uint32_t last, int32_t *out) { return widths(h, first, last, out); }
BOOL32 GetCharWidthA(uint64_t h, uint32_t first, uint32_t last, int32_t *out) { return widths(h, first, last, out); }

typedef struct {
    int32_t height, ascent, descent, internal, external, average, widest, weight, overhang, aspect_x, aspect_y;
} metrics_t;   /* what TEXTMETRICA and TEXTMETRICW begin with */

typedef struct {
    metrics_t m;
    wch first, last, missing, space;
    uint8_t italic, underlined, struck, pitch, charset;
} metricsw_t;

typedef struct {
    metrics_t m;
    uint8_t first, last, missing, space, italic, underlined, struck, pitch, charset;
} metricsa_t;

static int metrics(uint64_t h, metrics_t *m, face_t *f) {
    dc_t *dc = gdi_dc(h);

    if (!dc) {
        return 0;
    }
    *f = face_of(dc);
    *m = (metrics_t){.height = to_logical(dc, f->f.h, 1), .ascent = to_logical(dc, f->ascent, 1),
                     .descent = to_logical(dc, f->f.h - f->ascent, 1), .internal = to_logical(dc, 3 * (f->f.h / 16), 1),
                     .average = to_logical(dc, f->f.w, 0), .widest = to_logical(dc, f->f.w, 0), .weight = f->f.bold ? 700 : 400,
                     .aspect_x = 96, .aspect_y = 96};
    return 1;
}

/* The pitch: no "variable pitch" bit, which is set for the fonts that have one width to each
 * character; and FF_MODERN. */
BOOL32 GetTextMetricsW(uint64_t h, metricsw_t *out) {
    metrics_t m;
    face_t f;

    if (!out || !metrics(h, &m, &f)) {
        return 0;
    }
    *out = (metricsw_t){.m = m, .first = 0x20, .last = 0xFFFD, .missing = '?', .space = ' ', .italic = (uint8_t)f.f.italic,
                        .underlined = (uint8_t)f.under, .struck = (uint8_t)f.strike, .pitch = 0x30};
    return 1;
}

BOOL32 GetTextMetricsA(uint64_t h, metricsa_t *out) {
    metrics_t m;
    face_t f;

    if (!out || !metrics(h, &m, &f)) {
        return 0;
    }
    *out = (metricsa_t){.m = m, .first = 0x20, .last = 0xFF, .missing = '?', .space = ' ', .italic = (uint8_t)f.f.italic,
                        .underlined = (uint8_t)f.under, .struck = (uint8_t)f.strike, .pitch = 0x30};
    return 1;
}

static const char g_face[] = "Spleen";

/* With what ends it, when there is somewhere to put it; without, how much room it takes. */
int32_t GetTextFaceW(uint64_t h, int32_t cap, wch *out) {
    int32_t n = length_a(g_face) + 1;

    if (!gdi_dc(h) || (out && cap < 1)) {
        return 0;
    }
    n = out ? least(n, cap) : n;
    for (int32_t i = 0; out && i < n; i++) {
        out[i] = i + 1 < n ? (wch)g_face[i] : 0u;
    }
    return n;
}

int32_t GetTextFaceA(uint64_t h, int32_t cap, char *out) {
    int32_t n = length_a(g_face) + 1;

    if (!gdi_dc(h) || (out && cap < 1)) {
        return 0;
    }
    n = out ? least(n, cap) : n;
    for (int32_t i = 0; out && i < n; i++) {
        out[i] = (char)(i + 1 < n ? g_face[i] : 0);
    }
    return n;
}
