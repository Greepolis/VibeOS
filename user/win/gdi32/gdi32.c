/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Our gdi32.dll (docs/abi/windows.md W8 step 6, W9 step 2).
 *
 * GDI's objects: pens, brushes, bitmaps, fonts, regions, device contexts and the stock
 * ones, kept in one handle table, with selection into a DC and GetObject answering what
 * was created. What a DC does with them is in dc.c and draw.c.
 *
 * A handle is Windows' shape: the table index in the low 16 bits, the object
 * type in bits 16-22, and 0x00800000 for a stock object, which DeleteObject
 * accepts and ignores. Exports are named in gdi32.def. */

#include "gdi.h"
#include "vibeos_cp1252.h"

#define SLOTS 4096u

static obj_t g_obj[SLOTS];
static obj_t g_stock[DEFAULT_BITMAP + 1];
static gsurf_t g_dot;                /* the one pixel a memory DC starts with */
static uint8_t g_dot_bits[4];
static volatile int g_lock;

static void lock(void) {
    while (__sync_lock_test_and_set(&g_lock, 1)) {
        __asm__ __volatile__("pause");
    }
}

static void unlock(void) { __sync_lock_release(&g_lock); }

/* A null handle is a failure that sets no error, as Windows answers: only a
 * handle that names nothing is ERROR_INVALID_HANDLE. */
void gdi_bad_handle(uint64_t h) {
    if (h) {
        gh_error(ERROR_INVALID_HANDLE);
    }
}

uint64_t gdi_stock(int i) {
    return STOCK_FLAG | ((uint64_t)g_stock[i].type << TYPE_SHIFT) | (uint64_t)(0xF000u + (uint32_t)i);
}

/* The system palette's twenty, as COLORREF: the first ten and the last ten of its 256. */
static const uint32_t g_system[20] = {
    0x000000, 0x000080, 0x008000, 0x008080, 0x800000, 0x800080, 0x808000, 0xC0C0C0, 0xC0DCC0, 0xF0CAA6,
    0xF0FBFF, 0xA4A0A0, 0x808080, 0x0000FF, 0x00FF00, 0x00FFFF, 0xFF0000, 0xFF00FF, 0xFFFF00, 0xFFFFFF};

/* A COLORREF may be an entry of the DC's palette, and every DC has the system's. */
uint32_t gdi_colour(uint32_t c) {
    uint32_t i = c & 0xFFFFu;

    if (c >> 24 != 1u) {
        return c & 0xFFFFFFu;
    }
    return i < 10u ? g_system[i] : i >= 246u && i < 256u ? g_system[i - 236u] : i < 20u ? g_system[i] : 0u;
}

void gdi_palette(gsurf_t *s) {
    if (s->bpp == 4u) {              /* the eight dark ones, and the eight light */
        for (uint32_t i = 0; i < 16u; i++) {
            s->pal[i] = g_system[i < 8u ? i : i + 4u];
        }
        s->colours = 16;
    } else if (s->bpp == 8u) {
        for (uint32_t i = 0; i < 256u; i++) {
            s->pal[i] = i < 10u || i >= 246u ? gdi_colour(0x01000000u | i) : 0u;
        }
        s->colours = 256;
    }
}

/* A surface with its pixels behind it, all zero, in one block. */
gsurf_t *gdi_surface(int32_t w, int32_t h, int32_t stride, uint32_t bpp, int bottom_up) {
    const size_t head = (sizeof(gsurf_t) + 15u) & ~(size_t)15u;
    gsurf_t *s = ga_alloc(head + (size_t)stride * (size_t)h);
    uint8_t *bits;

    if (!s) {
        return NULL;
    }
    bits = (uint8_t *)s + head;
    (void)gs_init(s, bottom_up ? bits + (ptrdiff_t)stride * (h - 1) : bits, w, h, bottom_up ? -stride : stride, bpp);
    gdi_palette(s);
    return s;
}

void gdi_start(void) {
    static const int32_t fonts[][2] = {{OEM_FIXED_FONT, 16}, {11, 16}, {12, 16}, {SYSTEM_FONT, 16}, {DEVICE_DEFAULT_FONT, 16},
                                       {SYSTEM_FIXED_FONT, 16}, {DEFAULT_GUI_FONT, -11}};
    static const char face[] = "Spleen";
    static const uint32_t gray[5] = {0xFFFFFFu, 0xC0C0C0u, 0x808080u, 0x404040u, 0u};

    for (int i = 0; i <= BLACK_BRUSH; i++) {
        g_stock[i].type = OBJ_BRUSH;
        g_stock[i].u.brush.color = gray[i];
    }
    g_stock[NULL_BRUSH].type = OBJ_BRUSH;
    g_stock[NULL_BRUSH].u.brush.style = BS_NULL;
    g_stock[WHITE_PEN].type = OBJ_PEN;
    g_stock[WHITE_PEN].u.pen.color = 0xFFFFFFu;
    g_stock[WHITE_PEN].u.pen.width_x = 1;
    g_stock[BLACK_PEN].type = OBJ_PEN;
    g_stock[BLACK_PEN].u.pen.width_x = 1;
    g_stock[NULL_PEN].type = OBJ_PEN;
    g_stock[NULL_PEN].u.pen.style = PS_NULL;
    g_stock[DEFAULT_PALETTE].type = OBJ_PAL;
    g_stock[DC_BRUSH].type = OBJ_BRUSH;
    g_stock[DC_BRUSH].u.brush.color = 0xFFFFFFu;
    g_stock[DC_PEN].type = OBJ_PEN;
    g_stock[DC_PEN].u.pen.width_x = 1;
    g_stock[DEFAULT_BITMAP].type = OBJ_BITMAP;
    g_stock[DEFAULT_BITMAP].u.bitmap.width = 1;
    g_stock[DEFAULT_BITMAP].u.bitmap.height = 1;
    g_stock[DEFAULT_BITMAP].u.bitmap.width_bytes = 2;
    g_stock[DEFAULT_BITMAP].u.bitmap.planes = 1;
    g_stock[DEFAULT_BITMAP].u.bitmap.bpp = 1;
    (void)gs_init(&g_dot, g_dot_bits, 1, 1, 2, 1);
    g_stock[DEFAULT_BITMAP].surf = &g_dot;
    for (uint32_t i = 0; i < sizeof(fonts) / sizeof(fonts[0]); i++) {
        logfont_t *l = &g_stock[fonts[i][0]].u.font;

        g_stock[fonts[i][0]].type = OBJ_FONT;
        l->height = fonts[i][1];
        l->weight = 400;
        l->pitch = 0x31;             /* FIXED_PITCH | FF_MODERN */
        for (uint32_t k = 0; face[k]; k++) {
            l->face[k] = (wch)face[k];
        }
    }
}

/* The object a handle names, or null. A handle whose type bits disagree
 * with the slot, or whose slot was freed and reused, names nothing. */
obj_t *gdi_lookup(uint64_t h) {
    uint32_t idx = (uint32_t)(h & 0xFFFFu);
    uint32_t type = (uint32_t)(h >> TYPE_SHIFT) & 0x7Fu;
    obj_t *o;

    if (h & STOCK_FLAG) {
        idx -= 0xF000u;
        if (idx > DEFAULT_BITMAP || g_stock[idx].type != type) {
            return 0;
        }
        return &g_stock[idx];
    }
    if (idx == 0u || idx >= SLOTS) {
        return 0;
    }
    o = &g_obj[idx];
    if (o->type == 0u || o->type != type || (uint16_t)((h >> 24) & 0x7Fu) != o->gen) {
        return 0;
    }
    return o;
}

/* A new object of `type`, filled from `init`. The generation is bits 24-30,
 * Windows' uniqueness bits: a GDI handle is 32 bits sign-extended, and
 * programs pass one through an int. */
uint64_t gdi_add(uint32_t type, const obj_t *init) {
    uint64_t h = 0;

    lock();
    for (uint32_t i = 1; i < SLOTS; i++) {
        if (g_obj[i].type == 0u) {
            uint16_t gen = (uint16_t)((g_obj[i].gen + 1u) & 0x7Fu);

            g_obj[i] = *init;
            g_obj[i].type = type;
            g_obj[i].gen = gen;
            h = ((uint64_t)gen << 24) | ((uint64_t)type << TYPE_SHIFT) | i;
            break;
        }
    }
    unlock();
    if (!h) {
        gh_error(ERROR_NOT_ENOUGH_MEMORY);
    }
    return h;
}

obj_t *gdi_typed(uint64_t h, uint32_t type) {
    obj_t *o = gdi_lookup(h);

    if (!o || o->type != type) {
        gh_error(ERROR_INVALID_HANDLE);
        return NULL;
    }
    return o;
}

/* ---- objects ----------------------------------------------------------------------------- */

uint64_t GetStockObject(int32_t i) {
    if (i < 0 || i > STOCK_LAST || g_stock[i].type == 0u) {
        return 0;
    }
    return gdi_stock(i);
}

uint32_t GetObjectType(uint64_t h) {
    obj_t *o = gdi_lookup(h);

    if (!o) {
        gh_error(ERROR_INVALID_HANDLE);   /* even for null, unlike the rest */
        return 0;
    }
    return o->type;
}

uint64_t CreatePatternBrush(uint64_t bitmap);
uint64_t CreateDIBPatternBrushPt(const void *packed, uint32_t usage);

uint64_t CreateBrushIndirect(const logbrush_t *lb) {
    obj_t o = {0};

    if (!lb) {
        return 0;
    }
    if (lb->style == BS_PATTERN) {
        return CreatePatternBrush(lb->hatch);
    }
    if (lb->style == BS_DIBPATTERNPT) {
        return CreateDIBPatternBrushPt((const void *)(uintptr_t)lb->hatch, lb->color);
    }
    if (lb->style > BS_HATCHED) {
        return 0;
    }
    o.u.brush = *lb;
    if (lb->style == BS_NULL) {
        return gdi_stock(NULL_BRUSH);   /* Windows hands back the stock one */
    }
    if (lb->style != BS_HATCHED) {
        o.u.brush.hatch = 0;
    }
    return gdi_add(OBJ_BRUSH, &o);
}

uint64_t CreateSolidBrush(uint32_t color) {
    logbrush_t lb = {BS_SOLID, color, 0};

    return CreateBrushIndirect(&lb);
}

uint64_t CreateHatchBrush(int32_t hatch, uint32_t color) {
    logbrush_t lb = {BS_HATCHED, color, (uint64_t)(uint32_t)hatch};

    if (hatch < 0 || hatch > 11) {   /* HS_API_MAX: the six of Win32 and Windows' private six */
        return 0;
    }
    if (hatch > 5) {
        lb.style = BS_SOLID;   /* the private six make a solid brush, as Windows does */
        lb.hatch = 0;
    }
    return CreateBrushIndirect(&lb);
}

uint64_t CreatePenIndirect(const logpen_t *lp) {
    obj_t o = {0};

    if (!lp) {
        return 0;
    }
    o.u.pen = *lp;
    if ((lp->style & PS_STYLE_MASK) == PS_NULL) {
        return gdi_stock(NULL_PEN);
    }
    if ((lp->style & PS_STYLE_MASK) > 6u) {
        o.u.pen.style = PS_SOLID;   /* an unknown style is solid, as Windows does */
    }
    o.u.pen.width_y = 0;
    if (o.u.pen.width_x < 0) {
        o.u.pen.width_x = -o.u.pen.width_x;
    }
    return gdi_add(OBJ_PEN, &o);
}

uint64_t CreatePen(int32_t style, int32_t width, uint32_t color) {
    logpen_t lp = {(uint32_t)style, width, 0, color};

    return CreatePenIndirect(&lp);
}

uint64_t CreateBitmap(int32_t w, int32_t h, uint32_t planes, uint32_t bpp, const void *bits) {
    obj_t o = {0};
    uint64_t size;
    uint64_t r;

    if (w < 0 || h < 0 || planes > 32u || bpp > 32u) {
        gh_error(ERROR_INVALID_PARAMETER);
        return 0;
    }
    if (w == 0 || h == 0) {
        return gdi_stock(DEFAULT_BITMAP);   /* 0x0 is the 1x1 default */
    }
    if (bpp != 1u && bpp != 4u && bpp != 8u && bpp != 16u && bpp != 24u && bpp != 32u) {
        bpp = bpp <= 1u ? 1u : bpp <= 4u ? 4u : bpp <= 8u ? 8u : bpp <= 16u ? 16u : bpp <= 24u ? 24u : 32u;
    }
    o.u.bitmap.width = w;
    o.u.bitmap.height = h;
    o.u.bitmap.planes = 1;
    o.u.bitmap.bpp = (uint16_t)bpp;
    o.u.bitmap.width_bytes = (int32_t)((((uint32_t)w * bpp + 15u) / 16u) * 2u);   /* WORD-aligned */
    size = (uint64_t)o.u.bitmap.width_bytes * (uint64_t)h;
    if (size > 0x10000000u) {
        gh_error(ERROR_NOT_ENOUGH_MEMORY);
        return 0;
    }
    o.surf = gdi_surface(w, h, o.u.bitmap.width_bytes, bpp, 0);
    if (!o.surf) {
        gh_error(ERROR_NOT_ENOUGH_MEMORY);
        return 0;
    }
    if (bits) {
        for (uint64_t i = 0; i < size; i++) {
            o.surf->bits[i] = ((const uint8_t *)bits)[i];
        }
    }
    r = gdi_add(OBJ_BITMAP, &o);
    if (!r) {
        ga_free(o.surf);
    }
    return r;
}

uint64_t CreateBitmapIndirect(const bitmap_t *bm) {
    if (!bm) {
        gh_error(ERROR_INVALID_PARAMETER);
        return 0;
    }
    return CreateBitmap(bm->width, bm->height, bm->planes, bm->bpp, bm->bits);
}

/* A bitmap's bits from its top row on, `count` bytes at most; the answer is what was copied. */
static int32_t copy_bits(uint64_t h, int64_t count, void *out, const void *in) {
    obj_t *o = gdi_lookup(h);
    int32_t wide, size;

    if (!o || o->type != OBJ_BITMAP) {
        return 0;
    }
    wide = o->u.bitmap.width_bytes;
    size = wide * o->u.bitmap.height;
    if (!out && !in) {
        return size;
    }
    count = count > size ? size : count < 0 ? 0 : count;
    for (int32_t i = 0; i < count; i++) {
        uint8_t *at = o->surf->bits + (ptrdiff_t)(i / wide) * o->surf->stride + i % wide;

        if (in) {
            *at = ((const uint8_t *)in)[i];
        } else {
            ((uint8_t *)out)[i] = *at;
        }
    }
    return (int32_t)count;
}

int32_t GetBitmapBits(uint64_t h, int32_t count, void *out) { return copy_bits(h, count, out, NULL); }
int32_t SetBitmapBits(uint64_t h, uint32_t count, const void *in) { return in ? copy_bits(h, count, NULL, in) : 0; }

/* ---- fonts ------------------------------------------------------------------------------- */

uint64_t CreateFontIndirectW(const logfont_t *l) {
    obj_t o = {0};

    if (!l) {
        return 0;
    }
    o.u.font = *l;
    return gdi_add(OBJ_FONT, &o);
}

/* LOGFONTA is the same up to its name. */
typedef struct { uint8_t same[offsetof(logfont_t, face)]; char face[32]; } logfonta_t;

uint64_t CreateFontIndirectA(const logfonta_t *a) {
    logfont_t l = {0};

    if (!a) {
        return 0;
    }
    for (uint32_t i = 0; i < sizeof(a->same); i++) {
        ((uint8_t *)&l)[i] = a->same[i];
    }
    for (uint32_t i = 0; i < 31u && a->face[i]; i++) {
        l.face[i] = vibeos_cp1252((uint8_t)a->face[i]);
    }
    return CreateFontIndirectW(&l);
}

static uint64_t make_font(const int32_t v[5], const uint32_t b[8], const char *a, const wch *w) {
    logfont_t l = {v[0], v[1], v[2], v[3], v[4], (uint8_t)b[0], (uint8_t)b[1], (uint8_t)b[2], (uint8_t)b[3],
                   (uint8_t)b[4], (uint8_t)b[5], (uint8_t)b[6], (uint8_t)b[7], {0}};

    for (uint32_t i = 0; i < 31u && (a ? a[i] != 0 : w && w[i]); i++) {
        l.face[i] = a ? vibeos_cp1252((uint8_t)a[i]) : w[i];
    }
    return CreateFontIndirectW(&l);
}

uint64_t CreateFontA(int32_t h, int32_t w, int32_t esc, int32_t orient, int32_t weight, uint32_t italic, uint32_t under, uint32_t strike,
                     uint32_t charset, uint32_t out, uint32_t clip, uint32_t quality, uint32_t pitch, const char *face) {
    return make_font((const int32_t[5]){h, w, esc, orient, weight},
                     (const uint32_t[8]){italic, under, strike, charset, out, clip, quality, pitch}, face, NULL);
}

uint64_t CreateFontW(int32_t h, int32_t w, int32_t esc, int32_t orient, int32_t weight, uint32_t italic, uint32_t under, uint32_t strike,
                     uint32_t charset, uint32_t out, uint32_t clip, uint32_t quality, uint32_t pitch, const wch *face) {
    return make_font((const int32_t[5]){h, w, esc, orient, weight},
                     (const uint32_t[8]){italic, under, strike, charset, out, clip, quality, pitch}, NULL, face);
}

typedef struct {
    bitmap_t bitmap;
    uint32_t size;
    int32_t width, height;
    uint16_t planes, bpp;
    uint32_t compression, image, rest[4];
    uint32_t mask[3];
    uint64_t section;
    uint32_t offset;
} dibsection_t;   /* DIBSECTION */

_Static_assert(sizeof(dibsection_t) == 104 && sizeof(logfont_t) == 92 && sizeof(logfonta_t) == 60 && sizeof(bitmap_t) == 32,
               "Windows' sizes");

/* GetObject: the object's logical description, as it was created. A null
 * buffer asks for the size. */
static int32_t describe(uint64_t h, int32_t size, void *out, int wide) {
    obj_t *o = gdi_lookup(h);
    dibsection_t ds = {0};
    logfonta_t fa = {0};
    uint16_t entries = 20;
    const void *src;
    int32_t n;

    if (!o) {
        gdi_bad_handle(h);
        return 0;
    }
    switch (o->type) {
    case OBJ_BRUSH:
        src = &o->u.brush;
        n = (int32_t)sizeof(logbrush_t);
        break;
    case OBJ_PEN:
        src = &o->u.pen;
        n = (int32_t)sizeof(logpen_t);
        break;
    case OBJ_FONT:
        src = &o->u.font;
        n = (int32_t)sizeof(logfont_t);
        if (!wide) {
            for (uint32_t i = 0; i < sizeof(fa.same); i++) {
                fa.same[i] = ((const uint8_t *)&o->u.font)[i];
            }
            for (uint32_t i = 0; i < 31u; i++) {
                fa.face[i] = (char)(o->u.font.face[i] < 0x100u ? o->u.font.face[i] : '?');
            }
            src = &fa;
            n = (int32_t)sizeof(fa);
        }
        break;
    case OBJ_BITMAP:                 /* the bits of a device's bitmap are not handed out */
        ds.bitmap = o->u.bitmap;
        src = &ds;
        n = (int32_t)sizeof(bitmap_t);
        if (o->dib && size >= (int32_t)sizeof(ds)) {
            ds.size = 40;
            ds.width = ds.bitmap.width;
            ds.height = ds.bitmap.height;
            ds.planes = 1;
            ds.bpp = ds.bitmap.bpp;
            ds.compression = o->dib == 2u ? 3u : 0u;
            ds.image = (uint32_t)(ds.bitmap.width_bytes * ds.bitmap.height);
            for (uint32_t i = 0; i < 3u && o->dib == 2u; i++) {
                ds.mask[i] = o->surf->mask[i];
            }
            n = (int32_t)sizeof(ds);
        }
        break;
    case OBJ_PAL:
        src = &entries;
        n = 2;
        break;
    default:
        return 0;   /* a DC or a region has no logical description */
    }
    if (!out) {
        return n;
    }
    if (size < n) {
        return 0;   /* a buffer too small for the whole description gets none of it */
    }
    if (!gh_copy_out(out, src, (uint32_t)n)) {
        gh_error(ERROR_NOACCESS);
        return 0;
    }
    return n;
}

int32_t GetObjectW(uint64_t h, int32_t size, void *out) { return describe(h, size, out, 1); }
int32_t GetObjectA(uint64_t h, int32_t size, void *out) { return describe(h, size, out, 0); }

/* ---- device contexts --------------------------------------------------------------------- */

static uint64_t new_dc(uint32_t type) {
    obj_t o = {0};
    uint64_t h;

    o.u.dc = gdi_dc_make(type);
    h = o.u.dc ? gdi_add(type, &o) : 0u;
    if (!h) {
        gdi_dc_free(o.u.dc);
    }
    return h;
}

static int ascii_ieq(const char *a, const char *b) {
    while (*a && *b) {
        char x = *a >= 'a' && *a <= 'z' ? (char)(*a - 32) : *a;
        char y = *b >= 'a' && *b <= 'z' ? (char)(*b - 32) : *b;

        if (x != y) {
            return 0;
        }
        a++;
        b++;
    }
    return *a == *b;
}

/* The display is the only device: "DISPLAY", or a null driver with
 * "\\.\DISPLAY1" as the device. */
uint64_t CreateDCA(const char *driver, const char *device, const char *port, const void *mode) {
    (void)port, (void)mode;
    if ((driver && ascii_ieq(driver, "DISPLAY")) ||
        (device && (ascii_ieq(device, "DISPLAY") || ascii_ieq(device, "\\\\.\\DISPLAY1")))) {
        return new_dc(OBJ_DC);
    }
    gh_error(ERROR_INVALID_PARAMETER);
    return 0;
}

uint64_t CreateDCW(const uint16_t *driver, const uint16_t *device, const uint16_t *port,
                   const void *mode) {
    char d[16] = {0}, v[16] = {0};

    for (int i = 0; driver && i < 15 && driver[i]; i++) {
        d[i] = driver[i] < 0x80u ? (char)driver[i] : '?';
    }
    for (int i = 0; device && i < 15 && device[i]; i++) {
        v[i] = device[i] < 0x80u ? (char)device[i] : '?';
    }
    (void)port;
    return CreateDCA(driver ? d : 0, device ? v : 0, 0, mode);
}

uint64_t CreateCompatibleDC(uint64_t dc) {
    if (dc && !gdi_lookup(dc)) {
        return 0;
    }
    return new_dc(OBJ_MEMDC);
}

BOOL32 DeleteDC(uint64_t h) {
    obj_t *o = gdi_lookup(h);
    dc_t *dc;

    if (!o || (o->type != OBJ_DC && o->type != OBJ_MEMDC) || (h & STOCK_FLAG)) {
        return 0;
    }
    lock();
    dc = o->u.dc;
    o->type = 0;
    unlock();
    gdi_dc_free(dc);
    return 1;
}

/* Is a bitmap selected into any DC? Windows refuses to delete one that is. */
static int selected(uint64_t h) {
    for (uint32_t i = 1; i < SLOTS; i++) {
        const obj_t *o = &g_obj[i];

        if ((o->type == OBJ_DC || o->type == OBJ_MEMDC) &&
            o->u.dc->bitmap == h) {
            return 1;
        }
    }
    return 0;
}

BOOL32 DeleteObject(uint64_t h) {
    obj_t *o = gdi_lookup(h);
    gsurf_t *surf = NULL;
    grgn_t rgn = {0};

    if (!o) {
        gdi_bad_handle(h);
        return 0;
    }
    if (h & STOCK_FLAG) {
        return 1;   /* deleting a stock object is allowed and does nothing */
    }
    if (o->type == OBJ_DC || o->type == OBJ_MEMDC) {
        return DeleteDC(h);
    }
    lock();
    if (o->type == OBJ_BITMAP && selected(h)) {
        unlock();
        return 0;   /* a bitmap in a DC cannot go */
    }
    surf = o->surf;
    if (o->type == OBJ_REGION) {
        rgn = o->u.rgn;
    }
    o->type = 0;   /* a selected pen or brush goes anyway, as on Windows */
    unlock();
    ga_free(surf);
    gr_free(&rgn);
    return 1;
}

/* The previous object of the same kind; a bitmap goes into one DC at a time
 * and only into a memory DC. */
uint64_t SelectObject(uint64_t dch, uint64_t h) {
    dc_t *dc = gdi_dc(dch);
    obj_t *o = gdi_lookup(h);
    uint64_t prev = 0;

    if (!dc || !o) {
        gdi_bad_handle(dch && h ? 1u : 0u);
        return 0;
    }
    if (o->type == OBJ_REGION) {
        return (uint64_t)(uint32_t)gdi_select_clip(dc, &o->u.rgn);   /* its kind, and no handle */
    }
    lock();
    switch (o->type) {
    case OBJ_BRUSH:
        prev = dc->brush;
        dc->brush = h;
        break;
    case OBJ_PEN:
        prev = dc->pen;
        dc->pen = h;
        break;
    case OBJ_FONT:
        prev = dc->font;
        dc->font = h;
        break;
    case OBJ_BITMAP:
        if (gdi_lookup(dch)->type != OBJ_MEMDC || (h != dc->bitmap && !(h & STOCK_FLAG) && selected(h))) {
            break;
        }
        prev = dc->bitmap;
        dc->bitmap = h;
        break;
    default:
        break;
    }
    unlock();
    return prev;
}

uint64_t GetCurrentObject(uint64_t dch, uint32_t type) {
    dc_t *dc = gdi_dc(dch);

    if (!dc) {
        return 0;
    }
    switch (type) {
    case OBJ_FONT:
        return dc->font;
    case OBJ_BRUSH:
        return dc->brush;
    case OBJ_PEN:
        return dc->pen;
    case OBJ_BITMAP:
        return dc->bitmap;
    case OBJ_PAL:
        return dc->palette;
    default:
        return 0;
    }
}

uint64_t CreateCompatibleBitmap(uint64_t dch, int32_t w, int32_t h) {
    obj_t *o = gdi_lookup(dch);
    uint32_t bpp = 32;

    if (!o || (o->type != OBJ_DC && o->type != OBJ_MEMDC)) {
        gdi_bad_handle(dch);
        return 0;
    }
    if (o->type == OBJ_MEMDC) {
        obj_t *bm = gdi_lookup(o->u.dc->bitmap);

        bpp = bm ? bm->u.bitmap.bpp : 1u;
    }
    return CreateBitmap(w, h, 1, bpp, 0);
}

/* Nothing is realised, so there is nothing to undo; a null handle fails
 * without an error, as Windows answers. */
BOOL32 UnrealizeObject(uint64_t h) {
    return gdi_lookup(h) != 0;
}
