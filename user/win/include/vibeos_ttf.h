/* SPDX-License-Identifier: GPL-3.0-or-later */
/* A TrueType file read and its characters drawn (user/win/gdi32/ttf.c, docs/abi/windows.md W9
 * step 5). Nothing here trusts a byte of the file, and nothing asks Windows for anything but
 * memory (ga_alloc), so the host tests and a fuzzer have all of it. */
#ifndef VIBEOS_TTF_H
#define VIBEOS_TTF_H

#include <stddef.h>
#include <stdint.h>

typedef struct { uint32_t at, n; } ttf_part_t;
typedef struct {
    const uint8_t *b;
    uint32_t n;
    ttf_part_t glyf, loca, hmtx, cmap, name, os2, post;   /* cmap: the one table of it that is used */
    uint32_t from;                   /* where its list of tables is */
    uint32_t em, glyphs, wide_glyphs, long_loca, symbol;
    int32_t ascent, descent, gap;    /* in units of the em, all upwards but the descent */
    int32_t win_ascent, win_descent;
    uint32_t weight, italic, fixed, serif, average, widest;
} ttf_t;

/* A character's picture: how much of each pixel it covers, and where it is from the point on
 * the line it is written at. An empty one has no pixels and is no failure. */
typedef struct {
    int32_t left, top, w, h;         /* top: how far above the line its first row is */
    uint8_t px[];
} ttf_mask_t;

int ttf_open(ttf_t *f, const uint8_t *b, uint32_t n);
uint32_t ttf_glyph(const ttf_t *f, uint32_t c);          /* 0: it has none */
uint32_t ttf_advance(const ttf_t *f, uint32_t glyph);    /* in units of the em */
/* Of an em so many pixels, leaning to the right where it is asked to; ga_free's. */
ttf_mask_t *ttf_draw(const ttf_t *f, uint32_t glyph, int32_t wide, int32_t high, int lean);
ttf_part_t ttf_part(const ttf_t *f, uint32_t tag);       /* a table by its four letters, the first the highest */
int32_t ttf_s16(const ttf_t *f, ttf_part_t p, uint32_t off);   /* 0 past its end */
uint32_t ttf_name(const ttf_t *f, uint32_t what, uint16_t *to, uint32_t cap);       /* 1 the family, 2 the style, 4 both */

#endif
