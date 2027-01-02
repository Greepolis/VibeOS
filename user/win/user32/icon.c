/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Icons, cursors and the pictures a program loads (docs/abi/windows.md W9 step 5).
 *
 * Each is kept as 32-bit colours with how much of them covers what is below in the top byte,
 * whatever it came as: that is what DrawIconEx mixes and what the compositor is given. What
 * it came as is a resource or a file the program may have got from anybody, so every size in
 * it is compared with how many bytes there are. Windows' own are made here, by number.
 *
 * A pixel a mask says to turn over - the old text cursor - is black: nothing here can see
 * what is under the pointer. An icon kept as a PNG is passed over for the next best. */
#include "vibeos_user32.h"
#include "vibeos_screen.h"

#define PICTURES   4096u
#define SIDE       1024              /* the most of one that is read */

#define RT_CURSOR       1u
#define RT_BITMAP       2u
#define RT_ICON         3u
#define RT_GROUP_CURSOR 12u
#define RT_GROUP_ICON   14u

#define LR_COPYRETURNORG    0x0004u
#define LR_COPYDELETEORG    0x0008u
#define LR_LOADFROMFILE     0x0010u
#define LR_LOADTRANSPARENT  0x0020u
#define LR_DEFAULTSIZE      0x0040u
#define LR_LOADMAP3DCOLORS  0x1000u
#define LR_CREATEDIBSECTION 0x2000u
#define LR_SHARED           0x8000u

#define ERROR_INVALID_CURSOR_HANDLE 1402u
#define ERROR_INVALID_ICON_HANDLE   1414u
#define ERROR_NO_SUCH_PICTURE       1814u

typedef struct {
    int32_t w, h, hx, hy;
    const void *from;                /* of one that is shared: what it was read from, and that it is */
    uint8_t cursor;
    uint32_t px[];
} pic_t;

typedef struct { int32_t icon; uint32_t hx, hy; uint64_t mask, colour; } iconinfo_t;
typedef struct { int32_t type, w, h, stride; uint16_t planes, bpp; uint64_t bits; } bitmap_t;
typedef struct { uint32_t size; int32_t w, h; uint16_t planes, bpp; uint32_t rest[6]; } dibhead_t;
_Static_assert(sizeof(iconinfo_t) == 32 && sizeof(bitmap_t) == 32 && sizeof(dibhead_t) == 40, "Windows' layouts");

extern uint64_t CreateBitmap(int32_t w, int32_t h, uint32_t planes, uint32_t bpp, const void *bits);
extern uint64_t CreateCompatibleBitmap(uint64_t dc, int32_t w, int32_t h);
extern uint64_t CreateDIBSection(uint64_t dc, const void *info, uint32_t usage, void **bits, uint64_t section, uint32_t at);
extern int32_t GetDIBits(uint64_t dc, uint64_t b, uint32_t from, uint32_t n, void *bits, void *info, uint32_t usage);
extern int32_t StretchDIBits(uint64_t dc, int32_t x, int32_t y, int32_t w, int32_t h, int32_t sx, int32_t sy, int32_t sw,
                             int32_t sh, const void *bits, const void *info, uint32_t usage, uint32_t rop);
extern ubool_t StretchBlt(uint64_t dc, int32_t x, int32_t y, int32_t w, int32_t h, uint64_t from, int32_t sx, int32_t sy,
                          int32_t sw, int32_t sh, uint32_t rop);

static pic_t *g_pic[PICTURES];       /* under the lock */
static uint16_t g_gen[PICTURES];
static uint64_t g_now = OWN_CURSOR + 32512u;   /* the cursor */
static int32_t g_shows;

static uint32_t rd16(const uint8_t *b) { return b[0] | (uint32_t)b[1] << 8; }
static uint32_t rd32(const uint8_t *b) { return rd16(b) | rd16(b + 2) << 16; }

/* ---- a picture ------------------------------------------------------------------------------ */

static pic_t *new_pic(int32_t w, int32_t h) {
    pic_t *p = w > 0 && h > 0 && w <= SIDE && h <= SIDE ? uh_alloc(sizeof(*p) + (size_t)w * (size_t)h * 4u) : NULL;

    if (p) {
        p->w = w;
        p->h = h;
    }
    return p;
}

static uint32_t *at(pic_t *p, int32_t x, int32_t y) { return &p->px[(size_t)y * (size_t)p->w + (size_t)x]; }

/* The same at another size: each pixel is the mean of those it stands for, each counted for
 * as much as it covers. Gives back the first. */
static pic_t *sized(pic_t *p, int32_t w, int32_t h) {
    pic_t *to;

    if (!p || (w <= 0 && h <= 0) || (w == p->w && h == p->h)) {
        return p;
    }
    w = w <= 0 ? p->w : w;
    h = h <= 0 ? p->h : h;
    to = new_pic(w, h);
    for (int32_t y = 0; to && y < h; y++) {
        for (int32_t x = 0; x < w; x++) {
            const int32_t l = x * p->w / w, t = y * p->h / h, r = (x + 1) * p->w / w, b = (y + 1) * p->h / h;
            uint64_t sum[4] = {0, 0, 0, 0};
            uint32_t n = 0;

            for (int32_t v = t; v < (b > t ? b : t + 1); v++) {
                for (int32_t u = l; u < (r > l ? r : l + 1); u++, n++) {
                    const uint32_t c = *at(p, u, v), a = c >> 24;

                    sum[3] += a;
                    for (uint32_t k = 0; k < 3u; k++) {
                        sum[k] += (c >> (8u * k) & 0xFFu) * a / 255u;
                    }
                }
            }
            for (uint32_t k = 0; sum[3] && k < 3u; k++) {
                const uint32_t v = (uint32_t)(sum[k] * 255u / sum[3]);

                *at(to, x, y) |= (v > 255u ? 255u : v) << (8u * k);
            }
            *at(to, x, y) |= (uint32_t)(sum[3] / n) << 24;
        }
    }
    if (to) {
        to->cursor = p->cursor;
        to->from = p->from;
        to->hx = p->hx * w / p->w;
        to->hy = p->hy * h / p->h;
    }
    uh_free(p);
    return to;
}

/* ---- Windows' own --------------------------------------------------------------------------- */

static const uint16_t k_cursors[] = {32512, 32513, 32514, 32515, 32516, 32642, 32643, 32644, 32645, 32646, 32648, 32649, 32650, 32651};
static const uint8_t k_shapes[] = {1, 9, 6, 8, 19, 29, 28, 26, 27, 32, 15, 4, 5, 3};   /* as the compositor's protocol numbers them */

static uint32_t shape_of(uint64_t h) {
    for (uint32_t i = 0; i < sizeof(k_shapes); i++) {
        if (h == OWN_CURSOR + k_cursors[i]) {
            return k_shapes[i];
        }
    }
    return 0;
}

static int is_own(uint64_t h) { return shape_of(h) != 0u || (h >= OWN_ICON + 32512u && h <= OWN_ICON + 32518u); }

/* The colour of an icon at a point of a hundred and twenty-eighths of it: a disc or a
 * triangle with a sign in it, or a window for the ones that are nothing in particular. */
static uint32_t icon_at(uint32_t id, int32_t x, int32_t y) {
    static const uint8_t ask[7] = {0x0E, 0x11, 0x01, 0x02, 0x04, 0x00, 0x04};
    const int32_t dx = x - 64, dy = y - 64, ax = dx < 0 ? -dx : dx, ay = dy < 0 ? -dy : dy;
    int sign;

    if (id == 32515u) {              /* exclamation */
        if (y < 6 || y > 120 || ax * 2 > y - 4) {
            return 0;
        }
        return (ax <= 7 && y > 38 && y < 82) || (ax <= 7 && y > 90 && y < 106) ? 0xFF000000u : 0xFFFFB900u;
    }
    if (id == 32512u || id >= 32517u) {   /* an application, Windows, the shield */
        if (ax > 60 || ay > 50) {
            return 0;
        }
        return ax > 56 || ay > 46 || y < 36 ? 0xFF0067C0u : 0xFFFFFFFFu;
    }
    if (dx * dx + dy * dy > 62 * 62) {
        return 0;
    }
    if (id == 32513u) {              /* a hand once, and now what went wrong */
        sign = ax - ay <= 9 && ay - ax <= 9 && ax < 32;
        return sign ? 0xFFFFFFFFu : 0xFFC42B1Cu;
    }
    if (id == 32514u) {
        sign = x >= 34 && x < 94 && y >= 22 && y < 106 && (ask[(y - 22) / 12] >> (4 - (x - 34) / 12) & 1);
    } else {
        sign = ax <= 7 && ((y > 26 && y < 40) || (y > 50 && y < 102));
    }
    return sign ? 0xFFFFFFFFu : 0xFF0067C0u;
}

static pic_t *own_pic(uint64_t h) {
    static const char *const arrow[19] = {"X", "XX", "X.X", "X..X", "X...X", "X....X", "X.....X", "X......X", "X.......X", "X........X",
                                          "X.....XXXXX", "X..X..X", "X.X X..X", "XX  X..X", "X    X..X", "     X..X", "      X..X", "      X..X", "       XX"};
    pic_t *p = new_pic(32, 32);

    if (p && h < OWN_ICON) {         /* as a picture they are the arrow: the compositor has the shapes */
        p->cursor = 1;
        for (int32_t y = 0; y < 19; y++) {
            for (int32_t x = 0; arrow[y][x]; x++) {
                *at(p, x, y) = arrow[y][x] == 'X' ? 0xFF000000u : arrow[y][x] == '.' ? 0xFFFFFFFFu : 0u;
            }
        }
        return p;
    }
    for (int32_t i = 0; p && i < 32 * 32; i++) {
        uint32_t sum[4] = {0, 0, 0, 0};

        for (int32_t k = 0; k < 16; k++) {
            const uint32_t c = icon_at((uint32_t)(h - OWN_ICON), i % 32 * 4 + k % 4, i / 32 * 4 + k / 4);

            for (uint32_t n = 0; c && n < 4u; n++) {
                sum[n] += c >> (8u * n) & 0xFFu;
            }
        }
        for (uint32_t n = 0; sum[3] && n < 3u; n++) {
            p->px[i] |= sum[n] / (sum[3] / 255u) << (8u * n);
        }
        p->px[i] |= sum[3] / 16u << 24;
        p->hx = p->hy = 16;
    }
    return p;
}

/* ---- handles -------------------------------------------------------------------------------- */

static pic_t *look(uint64_t h) {     /* under the lock; not Windows' own */
    const uint64_t i = (h & 0xFFFFu) - 1u;

    return i < PICTURES && g_pic[i] && g_gen[i] == h >> 16 ? g_pic[i] : NULL;
}

/* A copy, the caller's to uh_free: who has the handle may destroy it meanwhile. */
static pic_t *copy_of(uint64_t h) {
    pic_t *p, *to = NULL;

    if (is_own(h)) {
        return own_pic(h);
    }
    uh_lock();
    p = look(h);
    if (p && (to = new_pic(p->w, p->h)) != NULL) {
        to->hx = p->hx;
        to->hy = p->hy;
        to->cursor = p->cursor;
        for (int32_t i = 0; i < p->w * p->h; i++) {
            to->px[i] = p->px[i];
        }
    }
    uh_unlock();
    if (!p) {
        uh_error(ERROR_INVALID_CURSOR_HANDLE);
    }
    return to;
}

/* The picture is the handle's from here. */
static uint64_t keep(pic_t *p) {
    uint64_t h = 0;

    if (!p) {
        return 0;
    }
    uh_lock();
    for (uint32_t i = 0; i < PICTURES && !h; i++) {
        if (!g_pic[i]) {
            g_pic[i] = p;
            g_gen[i] = (uint16_t)((g_gen[i] & 0x3FFFu) + 1u);
            h = (uint64_t)g_gen[i] << 16 | (i + 1u);
        }
    }
    uh_unlock();
    if (!h) {
        uh_free(p);
        uh_error(UERR_NOT_ENOUGH_MEMORY);
    }
    return h;
}

int user_icon_size(uint64_t h, upoint_t *size) {
    const pic_t *p = NULL;

    *size = (upoint_t){32, 32};
    if (is_own(h)) {
        return 1;
    }
    uh_lock();
    p = look(h);
    if (p) {
        *size = (upoint_t){p->w, p->h};
    }
    uh_unlock();
    return p != NULL;
}

static ubool_t destroy(uint64_t h, uint32_t wrong) {
    pic_t *p = NULL;

    if (is_own(h)) {
        return 1;
    }
    uh_lock();
    p = look(h);
    if (p && !p->from) {             /* a shared one stays for whoever else has it */
        g_pic[(h & 0xFFFFu) - 1u] = NULL;
        uh_free(p);
    }
    uh_unlock();
    if (!p) {
        uh_error(wrong);
    }
    return p != NULL;
}

ubool_t DestroyIcon(uint64_t h) { return destroy(h, ERROR_INVALID_ICON_HANDLE); }
ubool_t DestroyCursor(uint64_t h) { return destroy(h, ERROR_INVALID_CURSOR_HANDLE); }

/* ---- out of the bytes -------------------------------------------------------------------------- */

typedef struct { int32_t w, h; uint32_t bpp, size, entry, colours; } dib_t;

/* What a DIB says of itself, and only if all its colours are there. */
static int dib_head(const uint8_t *b, uint32_t n, dib_t *d) {
    uint32_t packed = 0;

    if (n < 12u) {
        return 0;
    }
    d->size = rd32(b);
    if (d->size == 12u) {
        *d = (dib_t){(int32_t)rd16(b + 4), (int32_t)rd16(b + 6), rd16(b + 10), 12u, 3u, 0};
    } else if (d->size >= 40u && d->size <= 124u && n >= d->size) {
        *d = (dib_t){(int32_t)rd32(b + 4), (int32_t)rd32(b + 8), rd16(b + 14), d->size, 4u, rd32(b + 32)};
        packed = rd32(b + 16);
    } else {
        return 0;
    }
    if (d->bpp != 1u && d->bpp != 4u && d->bpp != 8u && d->bpp != 16u && d->bpp != 24u && d->bpp != 32u) {
        return 0;
    }
    if (d->bpp > 8u) {
        d->colours = packed == 3u && d->size == 40u ? 3u : 0u;
    } else if (d->colours == 0u || d->colours > 1u << d->bpp) {
        d->colours = 1u << d->bpp;
    }
    return d->w > 0 && d->h != 0 && d->w <= 32767 && d->h <= 32767 && d->h >= -32767 && packed != 1u && packed != 2u && packed < 4u &&
           d->size + d->colours * d->entry <= n;
}

static uint32_t dib_pixel(const uint8_t *b, const dib_t *d, const uint8_t *row, int32_t x) {
    const uint32_t i = (uint32_t)x;
    uint32_t c;

    switch (d->bpp) {
    case 32: return rd32(row + 4u * i);
    case 24: return rd16(row + 3u * i) | (uint32_t)row[3u * i + 2u] << 16;
    case 16:
        c = rd16(row + 2u * i);
        return (c >> 10 & 31u) * 255u / 31u << 16 | (c >> 5 & 31u) * 255u / 31u << 8 | (c & 31u) * 255u / 31u;
    default:
        c = row[i * d->bpp / 8u] >> (8u - d->bpp - i * d->bpp % 8u) & ((1u << d->bpp) - 1u);
        if (c >= d->colours) {
            return 0;
        }
        b += d->size + c * d->entry;
        return rd16(b) | (uint32_t)b[2] << 16;
    }
}

/* An icon's picture: a DIB twice as high as it is, with a mask of one bit in the second half
 * that says what is let through. One of 32 bits may say it itself. */
static pic_t *from_dib(const uint8_t *b, uint32_t n, int cursor) {
    uint32_t row, mask, start, any = 0;
    int32_t hx = 0, hy = 0;
    pic_t *p;
    dib_t d;

    if (cursor) {
        if (n < 4u) {
            return NULL;
        }
        hx = (int32_t)rd16(b);
        hy = (int32_t)rd16(b + 2);
        b += 4;
        n -= 4u;
    }
    if (!dib_head(b, n, &d) || d.h < 2 || d.w > SIDE || d.h / 2 > SIDE) {
        return NULL;
    }
    d.h /= 2;
    row = ((uint32_t)d.w * d.bpp + 31u) / 32u * 4u;
    mask = ((uint32_t)d.w + 31u) / 32u * 4u;
    start = d.size + d.colours * d.entry;
    if (row * (uint32_t)d.h > n - start) {
        return NULL;
    }
    if (row * (uint32_t)d.h + mask * (uint32_t)d.h > n - start) {
        mask = 0;                    /* some writers of 32 bits leave it out */
    }
    p = new_pic(d.w, d.h);
    for (int32_t y = 0; p && y < d.h; y++) {
        const uint8_t *from = b + start + row * (uint32_t)(d.h - 1 - y);

        for (int32_t x = 0; x < d.w; x++) {
            *at(p, x, y) = dib_pixel(b, &d, from, x);
            any |= d.bpp == 32u ? *at(p, x, y) >> 24 : 0u;
        }
    }
    for (int32_t y = 0; p && !any && y < d.h; y++) {
        const uint8_t *m = b + start + row * (uint32_t)d.h + mask * (uint32_t)(d.h - 1 - y);

        for (int32_t x = 0; x < d.w; x++) {
            const int through = mask && (m[x / 8] >> (7 - x % 8) & 1);
            const uint32_t c = *at(p, x, y) & 0xFFFFFFu;

            *at(p, x, y) = !through ? 0xFF000000u | c : c ? 0xFF000000u : 0u;
        }
    }
    if (p) {
        p->cursor = cursor != 0;
        p->hx = cursor ? hx : d.w / 2;
        p->hy = cursor ? hy : d.h / 2;
    }
    return p;
}

/* Of a directory of sizes, the one nearest to what is wanted that was not tried yet, and of
 * those the one with the most colours; -1 for none. `each` is 14 in a resource, 16 in a file. */
static int32_t nearest(const uint8_t *dir, uint32_t n, uint32_t each, int cursor, int32_t w, uint64_t tried) {
    const uint32_t count = n >= 6u ? rd16(dir + 4) : 0u;
    uint32_t best = ~0u;
    int32_t which = -1;

    for (uint32_t i = 0; i < count && i < 64u && 6u + (i + 1u) * each <= n; i++) {
        const uint8_t *e = dir + 6u + i * each;
        const int words = cursor && each == 14u;   /* a cursor's sizes are two bytes each there */
        const int32_t has = words ? (int32_t)rd16(e) : e[0] ? e[0] : 256;
        const uint32_t bits = cursor && !words ? 1u : rd16(e + 6);
        const uint32_t cost = (uint32_t)(has >= w ? 2 * (has - w) : 2 * (w - has) + 1) << 8 | (bits > 255u ? 0u : 255u - bits);

        if (!(tried >> i & 1u) && cost < best) {
            best = cost;
            which = (int32_t)i;
        }
    }
    return which;
}

int32_t LookupIconIdFromDirectoryEx(const uint8_t *dir, ubool_t icon, int32_t w, int32_t h, uint32_t flags) {
    uint32_t n;
    int32_t i;

    (void)h;
    if (!dir) {
        return 0;
    }
    n = 6u + 14u * rd16(dir + 4);    /* nobody says how many bytes there are */
    w = w > 0 ? w : (flags & LR_DEFAULTSIZE) ? 32 : 0;
    i = nearest(dir, n, 14u, !icon, w ? w : 32, 0);
    return i < 0 ? 0 : (int32_t)rd16(dir + 6u + (uint32_t)i * 14u + 12u);
}

int32_t LookupIconIdFromDirectory(const uint8_t *dir, ubool_t icon) { return LookupIconIdFromDirectoryEx(dir, icon, 0, 0, LR_DEFAULTSIZE); }

uint64_t CreateIconFromResourceEx(const uint8_t *b, uint32_t n, ubool_t icon, uint32_t version, int32_t w, int32_t h, uint32_t flags) {
    pic_t *p = b && version >= 0x20000u && version <= 0x30000u ? from_dib(b, n, !icon) : NULL;

    if (!p) {
        uh_error(UERR_INVALID_PARAMETER);
        return 0;
    }
    return keep(sized(p, w > 0 ? w : (flags & LR_DEFAULTSIZE) ? 32 : 0, h > 0 ? h : (flags & LR_DEFAULTSIZE) ? 32 : 0));
}

uint64_t CreateIconFromResource(const uint8_t *b, uint32_t n, ubool_t icon, uint32_t version) {
    return CreateIconFromResourceEx(b, n, icon, version, 0, 0, LR_DEFAULTSIZE);
}

static pic_t *from_file(const uint8_t *b, uint32_t n, int cursor, int32_t w) {
    uint64_t tried = 0;
    pic_t *p = NULL;
    int32_t i;

    while (!p && n >= 6u && rd16(b) == 0u && (i = nearest(b, n, 16u, cursor, w ? w : 32, tried)) >= 0) {
        const uint8_t *e = b + 6u + (uint32_t)i * 16u;
        const uint32_t size = rd32(e + 8), start = rd32(e + 12);

        tried |= 1ull << i;
        if (start <= n && size <= n - start) {
            p = from_dib(b + start, size, 0);
        }
        if (p && cursor) {           /* in a file the point is in the directory */
            p->cursor = 1;
            p->hx = (int32_t)rd16(e + 4);
            p->hy = (int32_t)rd16(e + 6);
        }
    }
    return p;
}

static pic_t *from_resource(uint64_t inst, const uint8_t *dir, uint32_t n, int cursor, int32_t w) {
    uint64_t tried = 0;
    pic_t *p = NULL;
    int32_t i;

    while (!p && (i = nearest(dir, n, 14u, cursor, w ? w : 32, tried)) >= 0) {
        const uintptr_t id = rd16(dir + 6u + (uint32_t)i * 14u + 12u);
        uint32_t size = 0;
        const uint8_t *b = uh_resource_of(inst, cursor ? RT_CURSOR : RT_ICON, (const void *)id, 1, &size);

        tried |= 1ull << i;
        p = b ? from_dib(b, size, cursor) : NULL;
    }
    return p;
}

/* ---- bitmaps ------------------------------------------------------------------------------------- */

/* Colours of its table that stand for the system's: what LoadImage is asked to change. The
 * bytes are a copy of ours. */
static void recolour(uint8_t *b, uint32_t n, const dib_t *d, uint32_t start, uint32_t flags) {
    static const struct { uint32_t was; int32_t now; } face[3] = {{0x808080u, 16}, {0xC0C0C0u, 15}, {0xDFDFDFu, 22}};
    const uint32_t row = ((uint32_t)d->w * d->bpp + 31u) / 32u * 4u, high = (uint32_t)(d->h < 0 ? 1 : d->h);
    uint32_t first;

    if (d->bpp > 8u) {
        return;
    }
    for (uint32_t i = 0; (flags & LR_LOADMAP3DCOLORS) && i < d->colours * 3u; i++) {
        uint8_t *c = b + d->size + i / 3u * d->entry;

        if ((rd16(c) | (uint32_t)c[2] << 16) == face[i % 3u].was) {
            const uint32_t to = GetSysColor(face[i % 3u].now);

            c[0] = (uint8_t)(to >> 16);
            c[1] = (uint8_t)(to >> 8);
            c[2] = (uint8_t)to;
        }
    }
    if ((flags & LR_LOADTRANSPARENT) && start < n && row * (high - 1u) < n - start) {   /* of the corner at the top */
        first = b[start + row * (high - 1u)] >> (8u - d->bpp);
        if (first < d->colours) {
            const uint32_t to = GetSysColor((flags & LR_LOADMAP3DCOLORS) ? 15 : 5);

            b += d->size + first * d->entry;
            b[0] = (uint8_t)(to >> 16);
            b[1] = (uint8_t)(to >> 8);
            b[2] = (uint8_t)to;
        }
    }
}

/* `start` is where its pixels are, or 0: right behind the colours. */
static uint64_t bitmap(const uint8_t *from, uint32_t n, uint32_t start, int32_t w, int32_t h, uint32_t flags) {
    uint64_t dc, mem, got = 0, was;
    uint8_t *b = uh_alloc(n ? n : 1u);
    void *bits = NULL;
    uint32_t stride, high;
    dib_t d;

    for (uint32_t i = 0; b && i < n; i++) {
        b[i] = from[i];
    }
    if (!b || !dib_head(b, n, &d)) {
        uh_free(b);
        uh_error(b ? UERR_INVALID_PARAMETER : UERR_NOT_ENOUGH_MEMORY);
        return 0;
    }
    start = start ? start : d.size + d.colours * d.entry;
    high = (uint32_t)(d.h < 0 ? -d.h : d.h);
    stride = ((uint32_t)d.w * d.bpp + 31u) / 32u * 4u;
    if (start > n || (uint64_t)stride * high > n - start) {
        uh_free(b);
        uh_error(UERR_INVALID_PARAMETER);
        return 0;
    }
    recolour(b, n, &d, start, flags);
    w = w > 0 ? w : d.w;
    h = h > 0 ? h : (int32_t)high;
    dc = GetDC(0);
    mem = CreateCompatibleDC(dc);
    if (flags & LR_CREATEDIBSECTION) {
        if (w == d.w && h == (int32_t)high) {
            got = CreateDIBSection(dc, b, 0, &bits, 0, 0);
        } else {
            dibhead_t to = {40, w, h, 1, 24, {0}};

            got = CreateDIBSection(dc, &to, 0, &bits, 0, 0);
        }
    } else {
        got = d.bpp == 1u && d.colours == 2u ? CreateBitmap(w, h, 1, 1, 0) : CreateCompatibleBitmap(dc, w, h);
    }
    if (got && mem) {
        was = SelectObject(mem, got);
        (void)StretchDIBits(mem, 0, 0, w, h, 0, 0, d.w, (int32_t)high, b + start, b, 0, 0x00CC0020u);
        (void)SelectObject(mem, was);
    }
    (void)DeleteDC(mem);
    (void)ReleaseDC(0, dc);
    uh_free(b);
    return got;
}

/* ---- loading ---------------------------------------------------------------------------------------- */

static uint64_t shared(const void *from, int32_t w, int32_t h) {
    uint64_t got = 0;

    uh_lock();
    for (uint32_t i = 0; i < PICTURES && !got; i++) {
        if (g_pic[i] && g_pic[i]->from == from && (w <= 0 || g_pic[i]->w == w) && (h <= 0 || g_pic[i]->h == h)) {
            got = (uint64_t)g_gen[i] << 16 | (i + 1u);
        }
    }
    uh_unlock();
    return got;
}

static uint64_t load(uint64_t inst, const void *name, int wide, uint32_t type, int32_t w, int32_t h, uint32_t flags) {
    const uintptr_t id = (uintptr_t)name;
    const int cursor = type == 2u;
    const uint8_t *b;
    uint8_t *file = NULL;
    uint32_t n = 0;
    uint64_t got;
    pic_t *p;

    if (type > 2u) {
        uh_error(UERR_INVALID_PARAMETER);
        return 0;
    }
    if (type && (flags & LR_DEFAULTSIZE)) {
        w = w ? w : 32;
        h = h ? h : 32;
    }
    if (flags & LR_LOADFROMFILE) {
        file = id > 0xFFFFu ? uh_file(name, wide, &n) : NULL;
        if (!file) {
            return 0;
        }
        if (type == 0u) {
            got = n > 14u && file[0] == 'B' && file[1] == 'M' && rd32(file + 10) > 14u ? bitmap(file + 14, n - 14u, rd32(file + 10) - 14u, w, h, flags) : 0u;
        } else {
            got = keep(sized(from_file(file, n, cursor, w), w, h));
        }
        uh_free(file);
        return got;
    }
    if (!inst && id <= 0xFFFFu) {
        got = (cursor ? OWN_CURSOR : OWN_ICON) + id;
        if (type && is_own(got)) {
            return got;
        }
    }
    b = name ? uh_resource_of(inst, type == 0u ? RT_BITMAP : cursor ? RT_GROUP_CURSOR : RT_GROUP_ICON, name, wide, &n) : NULL;
    if (!b) {
        uh_error(ERROR_NO_SUCH_PICTURE);
        return 0;
    }
    if (type == 0u) {
        return bitmap(b, n, 0, w, h, flags);
    }
    got = (flags & LR_SHARED) ? shared(b, w, h) : 0u;
    if (got) {
        return got;
    }
    p = sized(from_resource(inst, b, n, cursor, w), w, h);
    if (p) {
        p->from = (flags & LR_SHARED) ? b : NULL;
    } else {
        uh_error(ERROR_NO_SUCH_PICTURE);
    }
    return keep(p);
}

uint64_t LoadImageW(uint64_t inst, const wch *name, uint32_t type, int32_t w, int32_t h, uint32_t flags) { return load(inst, name, 1, type, w, h, flags); }
uint64_t LoadImageA(uint64_t inst, const char *name, uint32_t type, int32_t w, int32_t h, uint32_t flags) { return load(inst, name, 0, type, w, h, flags); }
uint64_t LoadIconW(uint64_t inst, const wch *name) { return load(inst, name, 1, 1, 0, 0, LR_DEFAULTSIZE | LR_SHARED); }
uint64_t LoadIconA(uint64_t inst, const char *name) { return load(inst, name, 0, 1, 0, 0, LR_DEFAULTSIZE | LR_SHARED); }
uint64_t LoadCursorW(uint64_t inst, const wch *name) { return load(inst, name, 1, 2, 0, 0, LR_DEFAULTSIZE | LR_SHARED); }
uint64_t LoadCursorA(uint64_t inst, const char *name) { return load(inst, name, 0, 2, 0, 0, LR_DEFAULTSIZE | LR_SHARED); }
uint64_t LoadBitmapW(uint64_t inst, const wch *name) { return load(inst, name, 1, 0, 0, 0, 0); }
uint64_t LoadBitmapA(uint64_t inst, const char *name) { return load(inst, name, 0, 0, 0, 0, 0); }
uint64_t LoadCursorFromFileW(const wch *name) { return load(0, name, 1, 2, 0, 0, LR_DEFAULTSIZE | LR_LOADFROMFILE); }
uint64_t LoadCursorFromFileA(const char *name) { return load(0, name, 0, 2, 0, 0, LR_DEFAULTSIZE | LR_LOADFROMFILE); }

/* ---- made by the program ------------------------------------------------------------------------------ */

/* A bitmap's pixels from the top, in 32 bits; the caller's to uh_free. */
static uint32_t *pixels(uint64_t h, bitmap_t *b) {
    dibhead_t head = {40, 0, 0, 1, 32, {0}};
    uint32_t *px;
    uint64_t dc;

    if (!GetObjectW(h, (int32_t)sizeof(*b), b) || b->w <= 0 || b->h <= 0 || b->w > SIDE || b->h > 2 * SIDE) {
        return NULL;
    }
    head.w = b->w;
    head.h = -b->h;
    px = uh_alloc((size_t)b->w * (size_t)b->h * 4u);
    dc = GetDC(0);
    if (px && GetDIBits(dc, h, 0, (uint32_t)b->h, px, &head, 0) != b->h) {
        uh_free(px);
        px = NULL;
    }
    (void)ReleaseDC(0, dc);
    return px;
}

uint64_t CreateIconIndirect(const iconinfo_t *i) {
    bitmap_t m, c = {0};
    uint32_t *mask = i ? pixels(i->mask, &m) : NULL, *colour = mask && i->colour ? pixels(i->colour, &c) : NULL;
    uint32_t any = 0;
    pic_t *p = NULL;

    if (mask && (colour || !i->colour) && (colour || m.h >= 2)) {
        const int32_t h = colour ? c.h : m.h / 2, w = colour ? c.w : m.w;

        p = new_pic(w, h);
        for (int32_t k = 0; p && colour && c.bpp == 32u && k < w * h; k++) {
            any |= colour[k] >> 24;
        }
        for (int32_t k = 0; p && k < w * h; k++) {
            const int32_t x = k % w, y = k / w;
            const int through = x < m.w && y < m.h && (mask[y * m.w + x] & 0xFFFFFFu);
            const uint32_t v = (colour ? colour[k] : mask[(y + h) * m.w + x]) & 0xFFFFFFu;

            p->px[k] = any ? colour[k] : !through ? 0xFF000000u | v : v ? 0xFF000000u : 0u;
        }
    }
    if (p) {
        p->cursor = !i->icon;
        p->hx = i->icon ? p->w / 2 : (int32_t)i->hx;
        p->hy = i->icon ? p->h / 2 : (int32_t)i->hy;
    } else {
        uh_error(UERR_INVALID_PARAMETER);
    }
    uh_free(mask);
    uh_free(colour);
    return keep(p);
}

/* From bits: two of one each are one bitmap, twice as high. */
static uint64_t of_bits(int icon, uint32_t hx, uint32_t hy, int32_t w, int32_t h, uint32_t planes, uint32_t bpp, const uint8_t *and_, const uint8_t *xor_) {
    const uint32_t row = ((uint32_t)w + 15u) / 16u * 2u;
    iconinfo_t i = {icon, hx, hy, 0, 0};
    uint8_t *both;
    uint64_t got;

    if (w <= 0 || h <= 0 || w > SIDE || h > SIDE || !and_ || !xor_) {
        uh_error(UERR_INVALID_PARAMETER);
        return 0;
    }
    if (planes * bpp == 1u) {
        both = uh_alloc((size_t)row * (size_t)h * 2u);
        for (uint32_t k = 0; both && k < row * (uint32_t)h; k++) {
            both[k] = and_[k];
            both[row * (uint32_t)h + k] = xor_[k];
        }
        i.mask = both ? CreateBitmap(w, 2 * h, 1, 1, both) : 0u;
        uh_free(both);
    } else {
        i.mask = CreateBitmap(w, h, 1, 1, and_);
        i.colour = CreateBitmap(w, h, planes, bpp, xor_);
    }
    got = CreateIconIndirect(&i);
    (void)DeleteObject(i.mask);
    if (i.colour) {
        (void)DeleteObject(i.colour);
    }
    return got;
}

uint64_t CreateIcon(uint64_t inst, int32_t w, int32_t h, uint8_t planes, uint8_t bpp, const uint8_t *and_, const uint8_t *xor_) {
    (void)inst;
    return of_bits(1, 0, 0, w, h, planes, bpp, and_, xor_);
}

uint64_t CreateCursor(uint64_t inst, int32_t hx, int32_t hy, int32_t w, int32_t h, const uint8_t *and_, const uint8_t *xor_) {
    (void)inst;
    return of_bits(0, (uint32_t)hx, (uint32_t)hy, w, h, 1, 1, and_, xor_);
}

ubool_t GetIconInfo(uint64_t h, iconinfo_t *i) {
    pic_t *p = i ? copy_of(h) : NULL;
    uint32_t row;
    uint8_t *m;

    if (!p) {
        return 0;
    }
    row = ((uint32_t)p->w + 15u) / 16u * 2u;
    m = uh_alloc((size_t)row * (size_t)p->h);
    for (int32_t y = 0; m && y < p->h; y++) {
        for (int32_t x = 0; x < p->w; x++) {
            m[row * (uint32_t)y + (uint32_t)x / 8u] |= (uint8_t)((*at(p, x, y) >> 24 ? 0u : 0x80u) >> (x % 8));
        }
    }
    *i = (iconinfo_t){!p->cursor, (uint32_t)p->hx, (uint32_t)p->hy, m ? CreateBitmap(p->w, p->h, 1, 1, m) : 0u,
                      CreateBitmap(p->w, p->h, 1, 32, p->px)};
    uh_free(m);
    uh_free(p);
    if (!i->mask || !i->colour) {
        (void)(i->mask && DeleteObject(i->mask));
        (void)(i->colour && DeleteObject(i->colour));
        uh_error(UERR_NOT_ENOUGH_MEMORY);
        return 0;
    }
    return 1;
}

uint64_t CopyIcon(uint64_t h) { return keep(copy_of(h)); }

static uint64_t copy_bitmap(uint64_t h, int32_t w, int32_t hh, uint32_t flags) {
    bitmap_t b = {0};
    uint64_t dc, from, to, got, was[2];
    void *bits;

    if (!GetObjectW(h, (int32_t)sizeof(b), &b)) {
        uh_error(6u /* ERROR_INVALID_HANDLE */);
        return 0;
    }
    w = w > 0 ? w : b.w;
    hh = hh > 0 ? hh : b.h;
    if ((flags & LR_COPYRETURNORG) && w == b.w && hh == b.h) {
        return h;
    }
    dc = GetDC(0);
    if (flags & LR_CREATEDIBSECTION) {
        const dibhead_t head = {40, w, hh, 1, b.bpp > 8u ? b.bpp : 24u, {0}};

        got = CreateDIBSection(dc, &head, 0, &bits, 0, 0);
    } else {
        got = CreateBitmap(w, hh, 1, b.bpp, 0);
    }
    from = CreateCompatibleDC(dc);
    to = CreateCompatibleDC(dc);
    was[0] = SelectObject(from, h);
    was[1] = SelectObject(to, got);
    (void)StretchBlt(to, 0, 0, w, hh, from, 0, 0, b.w, b.h, 0x00CC0020u);
    (void)SelectObject(from, was[0]);
    (void)SelectObject(to, was[1]);
    (void)DeleteDC(from);
    (void)DeleteDC(to);
    (void)ReleaseDC(0, dc);
    return got;
}

uint64_t CopyImage(uint64_t h, uint32_t type, int32_t w, int32_t hh, uint32_t flags) {
    uint64_t got;
    pic_t *p;

    if (type > 2u) {
        uh_error(UERR_INVALID_PARAMETER);
        return 0;
    }
    if (type == 0u) {
        got = copy_bitmap(h, w, hh, flags);
        if (got && got != h && (flags & LR_COPYDELETEORG)) {
            (void)DeleteObject(h);
        }
        return got;
    }
    p = copy_of(h);
    if (!p) {
        return 0;
    }
    w = w > 0 ? w : (flags & LR_DEFAULTSIZE) ? 32 : p->w;
    hh = hh > 0 ? hh : (flags & LR_DEFAULTSIZE) ? 32 : p->h;
    if ((flags & LR_COPYRETURNORG) && w == p->w && hh == p->h) {
        uh_free(p);
        return h;
    }
    got = keep(sized(p, w, hh));
    if (got && (flags & LR_COPYDELETEORG)) {
        (void)destroy(h, ERROR_INVALID_ICON_HANDLE);
    }
    return got;
}

/* ---- drawn -------------------------------------------------------------------------------------------------- */

#define DI_MASK        1u
#define DI_IMAGE       2u
#define DI_DEFAULTSIZE 8u

static uint32_t mixed(uint32_t below, uint32_t over) {
    const uint32_t a = over >> 24;
    uint32_t to = 0;

    for (uint32_t k = 0; k < 24u; k += 8u) {
        to |= ((over >> k & 0xFFu) * a + (below >> k & 0xFFu) * (255u - a) + 127u) / 255u << k;
    }
    return to;
}

/* What is below is read, mixed with and put back in one piece, so nothing flickers. */
ubool_t DrawIconEx(uint64_t dc, int32_t x, int32_t y, uint64_t icon, int32_t w, int32_t h, uint32_t step, uint64_t brush, uint32_t flags) {
    pic_t *p = copy_of(icon);
    dibhead_t head = {40, 0, 0, 1, 32, {0}};
    const uint32_t how = (flags & 3u) ? flags & 3u : 3u;
    uint64_t mem, pic, was;
    void *bits = NULL;

    (void)step;
    if (!p) {
        return 0;
    }
    p = sized(p, w ? w : (flags & DI_DEFAULTSIZE) ? 32 : p->w, h ? h : (flags & DI_DEFAULTSIZE) ? 32 : p->h);
    if (!p) {
        return 0;
    }
    head.w = p->w;
    head.h = -p->h;
    mem = CreateCompatibleDC(dc);
    pic = mem ? CreateDIBSection(dc, &head, 0, &bits, 0, 0) : 0u;
    if (pic && bits) {
        uint32_t *to = bits;
        const urect_t all = {0, 0, p->w, p->h};

        was = SelectObject(mem, pic);
        (void)(brush ? (ubool_t)FillRect(mem, &all, brush) : BitBlt(mem, 0, 0, p->w, p->h, dc, x, y, 0x00CC0020u));
        for (int32_t i = 0; i < p->w * p->h; i++) {
            to[i] = how == DI_MASK ? (p->px[i] >> 24 ? 0u : 0xFFFFFFu) : how == DI_IMAGE ? p->px[i] & 0xFFFFFFu : mixed(to[i], p->px[i]);
        }
        (void)BitBlt(dc, x, y, p->w, p->h, mem, 0, 0, 0x00CC0020u);
        (void)SelectObject(mem, was);
    }
    if (pic) {
        (void)DeleteObject(pic);
    }
    (void)(mem && DeleteDC(mem));
    uh_free(p);
    return pic != 0u;
}

ubool_t DrawIcon(uint64_t dc, int32_t x, int32_t y, uint64_t icon) { return DrawIconEx(dc, x, y, icon, 0, 0, 0, 0, 3u | DI_DEFAULTSIZE); }

/* ---- the cursor ------------------------------------------------------------------------------------------------ */

/* With the lock held: the compositor forgets it whenever the pointer comes in anew. */
void user_cursor_again(void) {
    const pic_t *p = look(g_now);
    const uint32_t shape = shape_of(g_now);

    if (g_shows < 0 || (!shape && !p)) {
        (void)us_cursor(0, NULL, 0, 0, 0, 0);
    } else if (!shape) {
        (void)us_cursor(0, p->px, p->w, p->h, p->hx, p->hy);
    } else if (!us_cursor(shape, NULL, 0, 0, 0, 0)) {   /* a compositor without them: the arrow for all */
        pic_t *own = own_pic(g_now);

        if (own) {
            (void)us_cursor(0, own->px, own->w, own->h, 0, 0);
        }
        uh_free(own);
    }
}

uint64_t SetCursor(uint64_t h) {
    uint64_t was;

    uh_lock();
    was = g_now;
    if (h && !is_own(h) && !look(h)) {
        uh_unlock();
        uh_error(ERROR_INVALID_CURSOR_HANDLE);
        return 0;
    }
    if (h != was) {
        g_now = h;
        user_cursor_again();
    }
    uh_unlock();
    return was;
}

uint64_t GetCursor(void) {
    uint64_t h;

    uh_lock();
    h = g_now;
    uh_unlock();
    return h;
}

int32_t ShowCursor(ubool_t on) {
    int32_t n;

    uh_lock();
    n = g_shows += on ? 1 : -1;
    if (n == (on ? 0 : -1)) {
        user_cursor_again();
    }
    uh_unlock();
    return n;
}

typedef struct { uint32_t size, flags; uint64_t cursor; upoint_t at; } cursorinfo_t;
_Static_assert(sizeof(cursorinfo_t) == 24, "CURSORINFO");

ubool_t GetCursorInfo(cursorinfo_t *i) {
    if (!i || i->size != sizeof(*i)) {
        uh_error(UERR_INVALID_PARAMETER);
        return 0;
    }
    i->at = user_cursor();
    uh_lock();
    i->cursor = g_now;
    i->flags = g_shows >= 0;
    uh_unlock();
    return 1;
}

/* The pointer is the compositor's, which lets no program move it or hold it back: both
 * succeed, as a program does not ask twice, and the second remembers what it was told. */
static urect_t g_within;
static uint8_t g_held;

ubool_t SetCursorPos(int32_t x, int32_t y) {
    (void)x, (void)y;
    return 1;
}

ubool_t ClipCursor(const urect_t *r) {
    uh_lock();
    g_held = r != NULL;
    g_within = r ? *r : (urect_t){0, 0, 0, 0};
    uh_unlock();
    return 1;
}

ubool_t GetClipCursor(urect_t *r) {
    const upoint_t all = user_screen();

    if (!r) {
        uh_error(UERR_INVALID_PARAMETER);
        return 0;
    }
    uh_lock();
    *r = g_held ? g_within : (urect_t){0, 0, all.x, all.y};
    uh_unlock();
    return 1;
}
