/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The fonts a program may ask for, and one of them at a size (fonts.c, docs/abi/windows.md
 * W9 step 5). */
#ifndef VIBEOS_GDI32_FONTS_H
#define VIBEOS_GDI32_FONTS_H

#include "gdi.h"
#include "vibeos_ttf.h"

typedef struct gface {
    ttf_t t;
    wch family[32], style[32], full[64];
    uint32_t from;                   /* what added it, 0 the machine: only that takes it away */
    int gone;                        /* and it stays, as a text may be half drawn with it */
} gface_t;

typedef struct {
    const gface_t *face;             /* null: the system's own font, of pixels */
    int32_t wide, high;              /* an em in pixels */
    int32_t ascent, descent, average;
    int lean, thick;                 /* made here, for a family without an italic or a bold */
    int hard;                        /* no smoothing was asked for */
} greal_t;

/* What a device context writes with: a TrueType font, or the system's own, which has one size
 * and its whole multiples, the nearest to what is asked for, as Windows takes a raster font.
 * `f` has the cell of either (draw.c). */
typedef struct { gfont_t f; int32_t ascent; int under, strike; greal_t r; } face_t;
face_t gdi_face_for(const dc_t *dc, const logfont_t *l);
face_t gdi_face_of(const dc_t *dc);
int32_t gdi_logical(const dc_t *dc, int32_t v, int down);
wch *gdi_wide(const char *s, int32_t n);               /* Windows-1252 into UTF-16; ga_free's */

#define GF_GLYPH 0x80000000u         /* a glyph's number in place of a character */

/* `cell` and `width` are a LOGFONT's, in pixels. 0: no such font, and the system's own it is. */
int gf_real(greal_t *r, const logfont_t *l, int32_t cell, int32_t width);
int32_t gf_width(const greal_t *r, uint32_t c);
ttf_mask_t *gf_picture(const greal_t *r, uint32_t c);      /* one that is the caller's */
/* `x` and `y` are where it begins on the line. */
void gf_put(const greal_t *r, const gsurf_t *d, const grgn_t *clip, int32_t x, int32_t y, uint32_t c, uint32_t colour);

const gface_t *gf_face(uint32_t i);  /* in the order of their families; null past the last */
/* 1: added, and the bytes stay where they are. 2: it was here, and they are not needed. */
uint32_t gf_add(const uint8_t *b, uint32_t n, uint32_t from);
uint32_t gf_remove(uint32_t from);

/* machine.c's: each font file there is, mapped and kept. `name` is a program's path, or null for
 * the machine's directories. Answers how many there were. */
uint32_t gh_fonts(const wch *name, uint32_t from);

#endif
