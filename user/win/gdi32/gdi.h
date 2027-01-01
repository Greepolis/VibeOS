/* SPDX-License-Identifier: GPL-3.0-or-later */
/* What gdi32's own files share (docs/abi/windows.md W9 step 2): gdi32.c has the objects and
 * their handles, dc.c a device context's state, coordinates and clipping, draw.c what is
 * drawn with them, raster.c the pixels. machine.c is what they ask of Windows, which the
 * host tests answer themselves. */
#ifndef VIBEOS_GDI32_GDI_H
#define VIBEOS_GDI32_GDI_H

#include "vibeos_gdi.h"

typedef int32_t BOOL32;
typedef uint16_t wch;

#define ERROR_INVALID_HANDLE       6u
#define ERROR_NOT_ENOUGH_MEMORY    8u
#define ERROR_INVALID_PARAMETER    87u
#define ERROR_CALL_NOT_IMPLEMENTED 120u
#define ERROR_NOACCESS             998u

void gh_error(uint32_t e);
int gh_copy_out(void *to, const void *from, uint32_t n);   /* 0 where it cannot be written */
void gdi_start(void);                /* before anything else */

#define OBJ_PEN     1u
#define OBJ_BRUSH   2u
#define OBJ_DC      3u
#define OBJ_PAL     5u
#define OBJ_FONT    6u
#define OBJ_BITMAP  7u
#define OBJ_REGION  8u
#define OBJ_MEMDC   10u

#define STOCK_FLAG  0x00800000u
#define TYPE_SHIFT  16u

#define BS_SOLID  0u
#define BS_NULL   1u
#define BS_HATCHED 2u
#define BS_PATTERN 3u
#define BS_DIBPATTERN 5u
#define BS_DIBPATTERNPT 6u
#define PS_SOLID  0u
#define PS_NULL   5u
#define PS_INSIDEFRAME 6u
#define PS_STYLE_MASK 0xFu

#define WHITE_BRUSH   0
#define LTGRAY_BRUSH  1
#define GRAY_BRUSH    2
#define DKGRAY_BRUSH  3
#define BLACK_BRUSH   4
#define NULL_BRUSH    5
#define WHITE_PEN     6
#define BLACK_PEN     7
#define NULL_PEN      8
#define OEM_FIXED_FONT 10
#define SYSTEM_FONT   13
#define DEVICE_DEFAULT_FONT 14
#define DEFAULT_PALETTE 15
#define SYSTEM_FIXED_FONT 16
#define DEFAULT_GUI_FONT 17
#define DC_BRUSH      18
#define DC_PEN        19
#define STOCK_LAST    19
#define DEFAULT_BITMAP 20   /* not GetStockObject's: what a memory DC starts with */

#define CLR_INVALID 0xFFFFFFFFu
#define OPAQUE 2

typedef struct {
    uint32_t style;
    uint32_t color;
    uint64_t hatch;
} logbrush_t;   /* LOGBRUSH */

typedef struct {
    uint32_t style;
    int32_t width_x;
    int32_t width_y;
    uint32_t color;
} logpen_t;   /* LOGPEN */

typedef struct {
    int32_t type;
    int32_t width;
    int32_t height;
    int32_t width_bytes;
    uint16_t planes;
    uint16_t bpp;
    uint32_t pad;
    void *bits;
} bitmap_t;   /* BITMAP */

typedef struct {
    int32_t height, width, escapement, orientation, weight;
    uint8_t italic, underline, strike, charset, out_precision, clip_precision, quality, pitch;
    wch face[32];
} logfont_t;   /* LOGFONTW */

typedef struct dc dc_t;
struct dc {
    uint64_t brush, pen, bitmap, palette, font;
    int32_t bk_mode;
    uint32_t bk_color, text_color, dc_brush, dc_pen;
    int32_t org_x, org_y;            /* of brushes */
    int32_t char_extra, rop2, fill_mode, stretch, graphics, map;
    uint32_t align;
    gpoint_t wo, we, vo, ve;         /* window and viewport, origin and extent */
    gpoint_t pos;                    /* logical */
    uint32_t phase;                  /* how far along its dashes the line at pos is */
    int clipped;                     /* whether there is a region, in device pixels */
    grgn_t clip;
    gsurf_t *win;                    /* a window's pixels, what of them is seen, and that within clip */
    grgn_t seen, both;
    dc_t *saved;
    int32_t depth;
};

typedef struct {
    uint32_t type;   /* zero: free */
    uint16_t gen;
    uint16_t dib;    /* a bitmap whose program has its bits */
    gsurf_t *surf;   /* a bitmap's pixels or a brush's pattern, in one block with the bits */
    union {
        logbrush_t brush;
        logpen_t pen;
        bitmap_t bitmap;
        logfont_t font;
        dc_t *dc;
        grgn_t rgn;
    } u;
} obj_t;

obj_t *gdi_lookup(uint64_t h);
obj_t *gdi_typed(uint64_t h, uint32_t type);       /* null, and the error, for another kind */
uint64_t gdi_add(uint32_t type, const obj_t *init);
uint64_t gdi_stock(int i);
void gdi_bad_handle(uint64_t h);
uint32_t gdi_colour(uint32_t c);                   /* a COLORREF that may name a palette's entry */
void gdi_palette(gsurf_t *s);                      /* what a bitmap of four or eight bits has of itself */
gsurf_t *gdi_surface(int32_t w, int32_t h, int32_t stride, uint32_t bpp, int bottom_up);

dc_t *gdi_dc(uint64_t h);                          /* null, and the error */
dc_t *gdi_dc_make(uint32_t type);
void gdi_dc_free(dc_t *dc);
int32_t gdi_select_clip(dc_t *dc, const grgn_t *g);
int32_t gdi_kind(const grgn_t *g);                 /* NULLREGION, SIMPLEREGION, COMPLEXREGION */

int32_t gdi_scale(int32_t v, int32_t to, int32_t from);
int32_t gdi_x(const dc_t *dc, int32_t x);          /* logical to device */
int32_t gdi_y(const dc_t *dc, int32_t y);
grect_t gdi_rect(const dc_t *dc, int32_t l, int32_t t, int32_t r, int32_t b);   /* and the right way round */
int gdi_region(const dc_t *dc, grgn_t *out, const grgn_t *g);

/* Where a device context draws: `s` is null for the screen, which nothing reaches yet, and
 * `clip` is never without limits. It points into the target: pass it on, do not copy it. */
typedef struct {
    dc_t *dc;
    const gsurf_t *s;
    grect_t area;
    grgn_t clip;
} target_t;
int gdi_target(uint64_t h, target_t *t);           /* 0, and the error, for what is not one */

#endif
