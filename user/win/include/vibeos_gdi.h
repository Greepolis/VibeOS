/* SPDX-License-Identifier: GPL-3.0-or-later */
/* What gdi32 draws with (user/win/gdi32/raster.c, docs/abi/windows.md W9 step 2):
 * regions, and pixels put into memory through one. Nothing here knows a handle, a device
 * context or the machine; memory comes from ga_alloc, which gdi32.dll and the host tests
 * each answer. Coordinates are device pixels, a rectangle without its right and bottom. */
#ifndef VIBEOS_GDI_H
#define VIBEOS_GDI_H

#include <stddef.h>
#include <stdint.h>

void *ga_alloc(size_t n);            /* zeroed, or null */
void ga_free(void *p);

typedef struct { int32_t l, t, r, b; } grect_t;
typedef struct { int32_t x, y; } gpoint_t;

/* Rectangles in bands from top to bottom, from left to right in each, none touching the next
 * in its band, and no two bands that could be one: so equal regions are equal arrays. */
typedef struct { uint32_t n, cap; grect_t *r; } grgn_t;

#define GR_AND  1
#define GR_OR   2
#define GR_XOR  3
#define GR_DIFF 4

/* Coordinates past this are cut to it, as Windows cuts them: products stay in 64 bits. */
#define GR_MAX (1 << 27)

/* Each answers 1, or 0 when there is no memory and `out` is as it was. */
int gr_rect(grgn_t *out, grect_t r);                 /* empty for a rectangle that is */
int gr_combine(grgn_t *out, const grgn_t *a, const grgn_t *b, int op);   /* out may be either */
int gr_copy(grgn_t *out, const grgn_t *a);
void gr_free(grgn_t *g);
void gr_move(grgn_t *g, int32_t dx, int32_t dy);
grect_t gr_box(const grgn_t *g);
int gr_has(const grgn_t *g, int32_t x, int32_t y);

/* The pixels whose centre is inside, no further than `within`. Points are in parts of a
 * pixel, 1 << shift of them; `counts` says how many points each of the polygons has. */
int gr_polygon(grgn_t *out, const gpoint_t *p, const int32_t *counts, uint32_t polys, int winding,
               uint32_t shift, grect_t within);
/* A rectangle with corners of an ellipse ew by eh; the whole ellipse when those are its size. */
int gr_round(grgn_t *out, grect_t r, int32_t ew, int32_t eh);
/* What a round pen `width` wide covers along the points, and back to the first if closed. */
int gr_stroke(grgn_t *out, const gpoint_t *p, uint32_t n, int closed, int32_t width, grect_t within);

/* Pixels in memory. `bits` is the top row and a bottom-up bitmap has a negative stride.
 * A colour is Windows' COLORREF, 0x00BBGGRR; a raw pixel is what the memory holds. */
typedef struct {
    uint8_t *bits;
    int32_t w, h, stride;
    uint32_t bpp;                    /* 1, 4, 8, 16, 24, 32 */
    int mono;                        /* one bit with no colours of its own: a device's, not a program's */
    uint32_t mask[3];                /* red, green, blue, past 8 bits */
    uint32_t colours;                /* and to 8 bits, how many pal holds */
    uint32_t pal[256];               /* as COLORREF */
    int32_t x0, y0;                  /* nothing before these is memory: a window's part that is off its picture */
} gsurf_t;

int gs_init(gsurf_t *s, void *bits, int32_t w, int32_t h, int32_t stride, uint32_t bpp);   /* the usual masks, black and white */
uint32_t gs_raw(const gsurf_t *s, uint32_t colour);
uint32_t gs_colour(const gsurf_t *s, uint32_t raw);
uint32_t gs_get(const gsurf_t *s, int32_t x, int32_t y);      /* raw; inside only */
void gs_put(const gsurf_t *s, int32_t x, int32_t y, uint32_t raw);

#define GB_SOLID 0
#define GB_NULL  1
#define GB_HATCH 2
#define GB_PATTERN 3

typedef struct {
    int kind;
    uint32_t colour, hatch;
    const gsurf_t *pattern;
    int32_t org_x, org_y;
    uint32_t text, back;             /* what one bit is coloured with, 0 and 1 */
    uint32_t key;                    /* and the colour that is 1 when colours become one bit */
    int opaque;                      /* whether the gaps of a hatch are `back` or left */
} gbrush_t;

/* Three-operand raster operations by their index byte, the high word of Windows' codes. */
#define ROP_PATCOPY 0xF0u
#define ROP_SRCCOPY 0xCCu
uint32_t gr_rop(uint32_t code, uint32_t p, uint32_t s, uint32_t d);
uint32_t gr_rop2(uint32_t mode);     /* R2_BLACK (1) to R2_WHITE (16), as an index byte */
int gr_uses_source(uint32_t rop);

void gr_fill(const gsurf_t *d, const grgn_t *clip, const grgn_t *what, const gbrush_t *b, uint32_t rop);
void gr_fill_rect(const gsurf_t *d, const grgn_t *clip, grect_t r, const gbrush_t *b, uint32_t rop);

/* A rectangle of pixels, stretched by taking the nearest when the sizes differ and turned over
 * when they differ in sign. What is not in the source is left, and `s` may be null for an
 * operation without one. 0 when there is no memory. */
typedef struct { int32_t x, y, w, h; } gbox_t;
int gr_blt(const gsurf_t *d, const grgn_t *clip, gbox_t to, const gsurf_t *s, gbox_t from, const gbrush_t *b, uint32_t rop);

/* From one point to the other without the last, by the pen's style: `phase` is how far along
 * its dashes the line is, and is left where the next goes on. */
typedef struct { uint32_t style, colour, rop, back; int opaque; } gpen_t;
void gr_line(const gsurf_t *d, const grgn_t *clip, gpoint_t a, gpoint_t b, const gpen_t *pen, uint32_t *phase);

/* One character of the system's font, its 8 by 16 cell made `w` by `h`. */
typedef struct { int32_t w, h; int bold, italic; uint32_t colour; } gfont_t;
void gr_glyph(const gsurf_t *d, const grgn_t *clip, int32_t x, int32_t y, const uint8_t rows[16], const gfont_t *f);

#endif
