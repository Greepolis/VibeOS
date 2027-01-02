/* SPDX-License-Identifier: GPL-3.0-or-later */
/* TrueType: the tables, the outlines and their picture (vibeos_ttf.h).
 *
 * A file may come from anybody. Every number in it is read through rd16 and rd32, which
 * answer 0 past the end, and every loop has a bound of its own besides the one the file says.
 *
 * A picture is exact: each edge adds to each pixel it crosses how much of it is on its right,
 * and a row is summed from the left. There is no hinting: letters are where their designer
 * put them, and are smoothed. */
#include "vibeos_ttf.h"

void *ga_alloc(size_t n);            /* zeroed */
void ga_free(void *p);

#define POINTS   32768u              /* of one character, with all it is made of */
#define PIECES   256u
#define SIDE_MAX 4096
#define AREA_MAX (1 << 24)
#define TAG(a, b, c, d) ((uint32_t)(a) << 24 | (uint32_t)(b) << 16 | (uint32_t)(c) << 8 | (uint32_t)(d))

static uint32_t rd8(const ttf_t *f, uint32_t at) { return at < f->n ? f->b[at] : 0u; }
static uint32_t rd16(const ttf_t *f, uint32_t at) { return at < f->n && f->n - at >= 2u ? (uint32_t)f->b[at] << 8 | f->b[at + 1u] : 0u; }
static int32_t rds16(const ttf_t *f, uint32_t at) { return (int16_t)rd16(f, at); }
static uint32_t rd32(const ttf_t *f, uint32_t at) { return rd16(f, at) << 16 | rd16(f, at < f->n ? at + 2u : at); }

/* ---- the tables ---------------------------------------------------------------------------- */

ttf_part_t ttf_part(const ttf_t *f, uint32_t want) {
    const uint32_t from = f->from, count = rd16(f, from + 4u);

    for (uint32_t i = 0; i < count && i < 128u; i++) {
        const uint32_t e = from + 12u + 16u * i;

        if (rd32(f, e) == want) {
            const ttf_part_t p = {rd32(f, e + 8u), rd32(f, e + 12u)};

            return p.at < f->n && p.n <= f->n - p.at ? p : (ttf_part_t){0, 0};
        }
    }
    return (ttf_part_t){0, 0};
}

/* Of the maps from characters to glyphs, the one that knows the most of Unicode. */
static void choose_map(ttf_t *f, ttf_part_t all) {
    const uint32_t count = rd16(f, all.at + 2u);
    uint32_t best = 0;

    for (uint32_t i = 0; i < count && i < 64u; i++) {
        const uint32_t e = all.at + 4u + 8u * i, platform = rd16(f, e), kind = rd16(f, e + 2u), off = rd32(f, e + 4u);
        const uint32_t format = off < all.n ? rd16(f, all.at + off) : 0u;
        uint32_t good = 0;

        if (format == 12u && (platform == 0u || (platform == 3u && kind == 10u))) {
            good = 4;
        } else if (format == 4u && platform == 3u && kind == 1u) {
            good = 3;
        } else if (format == 4u && platform == 0u) {
            good = 2;
        } else if (format == 4u && platform == 3u && kind == 0u) {
            good = 1;                /* symbols: a page of their own */
        }
        if (good > best) {
            best = good;
            f->cmap = (ttf_part_t){all.at + off, all.n - off};
            f->symbol = good == 1u;
        }
    }
}

int ttf_open(ttf_t *f, const uint8_t *b, uint32_t n) {
    uint32_t from = 0, kind;
    ttf_part_t head, hhea, maxp;

    *f = (ttf_t){.b = b, .n = n};
    if (n < 12u || n > 0x7FFFFFFFu) {
        return 0;
    }
    if (rd32(f, 0) == 0x74746366u) { /* "ttcf": several in one; the first */
        from = rd32(f, 12);
        if (from >= n) {
            return 0;
        }
    }
    f->from = from;
    kind = rd32(f, from);
    if (kind != 0x00010000u && kind != 0x74727565u) {   /* "true"; "OTTO" has outlines of another kind */
        return 0;
    }
    head = ttf_part(f, TAG('h', 'e', 'a', 'd'));
    hhea = ttf_part(f, TAG('h', 'h', 'e', 'a'));
    maxp = ttf_part(f, TAG('m', 'a', 'x', 'p'));
    f->os2 = ttf_part(f, TAG('O', 'S', '/', '2'));
    f->post = ttf_part(f, TAG('p', 'o', 's', 't'));
    f->glyf = ttf_part(f, TAG('g', 'l', 'y', 'f'));
    f->loca = ttf_part(f, TAG('l', 'o', 'c', 'a'));
    f->hmtx = ttf_part(f, TAG('h', 'm', 't', 'x'));
    f->name = ttf_part(f, TAG('n', 'a', 'm', 'e'));
    choose_map(f, ttf_part(f, TAG('c', 'm', 'a', 'p')));
    if (head.n < 54u || hhea.n < 36u || maxp.n < 6u || !f->glyf.n || !f->loca.n || !f->hmtx.n || !f->cmap.n) {
        return 0;
    }
    f->em = rd16(f, head.at + 18u);
    f->long_loca = rd16(f, head.at + 50u) != 0u;
    f->glyphs = rd16(f, maxp.at + 4u);
    f->wide_glyphs = rd16(f, hhea.at + 34u);
    f->widest = rd16(f, hhea.at + 10u);
    f->ascent = rds16(f, hhea.at + 4u);
    f->descent = -rds16(f, hhea.at + 6u);
    f->gap = rds16(f, hhea.at + 8u);
    f->italic = (rd16(f, head.at + 44u) & 2u) != 0u;
    f->weight = (rd16(f, head.at + 44u) & 1u) ? 700u : 400u;
    f->win_ascent = f->ascent;
    f->win_descent = f->descent;
    f->fixed = f->post.n >= 16u && rd32(f, f->post.at + 12u) != 0u;
    f->average = f->em / 2u;
    f->serif = ttf_s16(f, f->os2, 30) >= 256 && ttf_s16(f, f->os2, 30) < 8 * 256;   /* sFamilyClass, its high byte */
    if (f->os2.n >= 78u) {
        f->average = rds16(f, f->os2.at + 2u) > 0 ? rd16(f, f->os2.at + 2u) : f->average;
        f->weight = rd16(f, f->os2.at + 4u) >= 100u && rd16(f, f->os2.at + 4u) <= 1000u ? rd16(f, f->os2.at + 4u) : f->weight;
        f->win_ascent = (int32_t)rd16(f, f->os2.at + 74u);
        f->win_descent = (int32_t)rd16(f, f->os2.at + 76u);
    }
    return f->em >= 16u && f->em <= 16384u && f->glyphs && f->wide_glyphs && f->win_ascent + f->win_descent > 0;
}

int32_t ttf_s16(const ttf_t *f, ttf_part_t p, uint32_t off) { return off < p.n && p.n - off >= 2u ? rds16(f, p.at + off) : 0; }

static uint32_t map4(const ttf_t *f, uint32_t c) {
    const uint32_t at = f->cmap.at, twice = rd16(f, at + 6u) & 0xFFFEu;
    uint32_t lo = 0, hi = twice / 2u;

    if (c > 0xFFFFu) {
        return 0;
    }
    while (lo < hi) {                /* the first stretch that ends at it or after */
        const uint32_t mid = (lo + hi) / 2u;

        if (rd16(f, at + 14u + 2u * mid) < c) {
            lo = mid + 1u;
        } else {
            hi = mid;
        }
    }
    if (lo < twice / 2u) {
        const uint32_t start = rd16(f, at + 16u + twice + 2u * lo), delta = rd16(f, at + 16u + 2u * twice + 2u * lo);
        const uint32_t where = at + 16u + 3u * twice + 2u * lo, off = rd16(f, where);
        uint32_t g;

        if (c < start) {
            return 0;
        }
        if (!off) {
            return (c + delta) & 0xFFFFu;
        }
        g = rd16(f, where + off + 2u * (c - start));
        return g ? (g + delta) & 0xFFFFu : 0u;
    }
    return 0;
}

static uint32_t map12(const ttf_t *f, uint32_t c) {
    const uint32_t at = f->cmap.at, count = rd32(f, at + 12u), most = f->cmap.n / 12u;
    uint32_t lo = 0, hi = count < most ? count : most;

    while (lo < hi) {
        const uint32_t mid = (lo + hi) / 2u, e = at + 16u + 12u * mid;

        if (c < rd32(f, e)) {
            hi = mid;
        } else if (c > rd32(f, e + 4u)) {
            lo = mid + 1u;
        } else {
            return rd32(f, e + 8u) + (c - rd32(f, e));
        }
    }
    return 0;
}

uint32_t ttf_glyph(const ttf_t *f, uint32_t c) {
    uint32_t g = rd16(f, f->cmap.at) == 12u ? map12(f, c) : map4(f, c);

    if (!g && f->symbol && c < 0x100u) {
        g = map4(f, 0xF000u + c);
    }
    return g < f->glyphs ? g : 0u;
}

uint32_t ttf_advance(const ttf_t *f, uint32_t glyph) {
    const uint32_t i = glyph < f->wide_glyphs ? glyph : f->wide_glyphs - 1u;   /* the last is of all that follow */

    return 4u * i + 2u <= f->hmtx.n ? rd16(f, f->hmtx.at + 4u * i) : 0u;
}

/* In the encoding of Windows, in English if it is there. */
uint32_t ttf_name(const ttf_t *f, uint32_t what, uint16_t *to, uint32_t cap) {
    const uint32_t at = f->name.at, count = f->name.n ? rd16(f, at + 2u) : 0u, text = at + rd16(f, at + 4u);
    uint32_t n = 0, found = 0, where = 0;

    for (uint32_t i = 0; i < count && i < 1024u && found < 2u; i++) {
        const uint32_t e = at + 6u + 12u * i;
        const uint32_t good = rd16(f, e) != 3u || rd16(f, e + 6u) != what ? 0u : rd16(f, e + 4u) == 0x409u ? 2u : 1u;

        if (good > found) {
            found = good;
            n = rd16(f, e + 8u) / 2u;
            where = text + rd16(f, e + 10u);
        }
    }
    n = !cap ? 0u : n < cap ? n : cap - 1u;
    for (uint32_t i = 0; i < n; i++) {
        to[i] = (uint16_t)rd16(f, where + 2u * i);
    }
    if (cap) {
        to[n] = 0;
    }
    return n;
}

/* ---- the outline ------------------------------------------------------------------------------ */

typedef struct { int32_t x, y; uint8_t on, last; } point_t;   /* first in 64ths of a unit, then in 256ths of a pixel */
typedef struct { int32_t a, b, c, d, x, y; } turn_t;          /* 16384ths, and 64ths of a unit */
typedef struct { const ttf_t *f; point_t *p; uint32_t n, room, pieces; } outline_t;

static int32_t held(int64_t v) { return v > 0x3FFFFFFF ? 0x3FFFFFFF : v < -0x3FFFFFFF ? -0x3FFFFFFF : (int32_t)v; }

static point_t turned(const turn_t *t, int32_t x, int32_t y) {
    return (point_t){held(((int64_t)x * t->a + (int64_t)y * t->c) / 16384 + t->x), held(((int64_t)x * t->b + (int64_t)y * t->d) / 16384 + t->y), 0, 0};
}

static int room_for(outline_t *o, uint32_t more) {
    point_t *p;
    uint32_t room;

    if (more > POINTS || o->n + more > POINTS) {
        return 0;
    }
    if (o->n + more <= o->room) {
        return 1;
    }
    room = 2u * (o->n + more);
    p = ga_alloc(room * sizeof(*p));
    if (!p) {
        return 0;
    }
    for (uint32_t i = 0; i < o->n; i++) {
        p[i] = o->p[i];
    }
    ga_free(o->p);
    o->p = p;
    o->room = room;
    return 1;
}

/* How far a coordinate goes from the one before: a byte with its sign in the flags, two bytes,
 * or nothing. */
static int32_t step(const ttf_t *f, uint32_t *at, uint32_t flags, uint32_t small, uint32_t same) {
    int32_t v = 0;

    if (flags & small) {
        v = (int32_t)rd8(f, (*at)++);
        return (flags & same) ? v : -v;
    }
    if (!(flags & same)) {
        v = rds16(f, *at);
        *at += 2u;
    }
    return v;
}

static int simple(outline_t *o, uint32_t at, uint32_t contours, const turn_t *t) {
    const ttf_t *f = o->f;
    const uint32_t ends = at + 10u, count = rd16(f, ends + 2u * (contours - 1u)) + 1u, first = o->n;
    uint32_t p = ends + 2u * contours, flags = 0, again = 0, before = 0;
    int32_t v = 0;

    p += 2u + rd16(f, p);            /* the instructions, which nobody follows */
    if (p > f->n || !room_for(o, count)) {
        return 0;
    }
    for (uint32_t i = 0; i < count; i++) {
        if (again) {
            again--;
        } else {
            flags = rd8(f, p++);
            again = (flags & 8u) ? rd8(f, p++) : 0u;
        }
        o->p[first + i] = (point_t){0, 0, (uint8_t)flags, 0};
    }
    for (uint32_t i = 0; i < count; i++) {
        v = (int16_t)(v + step(f, &p, o->p[first + i].on, 2u, 16u));
        o->p[first + i].x = v;
    }
    v = 0;
    for (uint32_t i = 0; i < count; i++) {
        point_t *q = &o->p[first + i];
        const uint8_t on = q->on & 1u;

        v = (int16_t)(v + step(f, &p, q->on, 4u, 32u));
        *q = turned(t, q->x * 64, v * 64);
        q->on = on;
    }
    for (uint32_t i = 0; i < contours; i++) {
        const uint32_t end = rd16(f, ends + 2u * i);

        if (end >= count || (i && end < before)) {
            return 0;
        }
        o->p[first + end].last = 1;
        before = end;
    }
    o->n += count;
    return 1;
}

static int gather(outline_t *o, uint32_t glyph, const turn_t *t);

/* One of other characters, each moved and turned. That there are PIECES and no more also ends one
 * that is made of itself. */
static int compound(outline_t *o, uint32_t at, const turn_t *t) {
    const ttf_t *f = o->f;
    uint32_t flags = 0x20u;

    for (at += 10u; flags & 0x20u;) {
        turn_t u = {16384, 0, 0, 16384, 0, 0}, all;
        uint32_t glyph;
        int32_t x, y;
        point_t to;

        if (++o->pieces > PIECES || at >= f->n) {
            return 0;
        }
        flags = rd16(f, at);
        glyph = rd16(f, at + 2u);
        x = (flags & 1u) ? rds16(f, at + 4u) : (int8_t)rd8(f, at + 4u);
        y = (flags & 1u) ? rds16(f, at + 6u) : (int8_t)rd8(f, at + 5u);
        at += (flags & 1u) ? 8u : 6u;
        if (!(flags & 2u)) {         /* by points that meet, which no font is found to do: where it is */
            x = y = 0;
        }
        if (flags & 8u) {
            u.a = u.d = rds16(f, at);
            at += 2u;
        } else if (flags & 0x40u) {
            u.a = rds16(f, at);
            u.d = rds16(f, at + 2u);
            at += 4u;
        } else if (flags & 0x80u) {
            u = (turn_t){rds16(f, at), rds16(f, at + 2u), rds16(f, at + 4u), rds16(f, at + 6u), 0, 0};
            at += 8u;
        }
        to = turned(t, x * 64, y * 64);
        all = (turn_t){held(((int64_t)u.a * t->a + (int64_t)u.b * t->c) / 16384), held(((int64_t)u.a * t->b + (int64_t)u.b * t->d) / 16384),
                       held(((int64_t)u.c * t->a + (int64_t)u.d * t->c) / 16384), held(((int64_t)u.c * t->b + (int64_t)u.d * t->d) / 16384), to.x, to.y};
        if (!gather(o, glyph, &all)) {
            return 0;
        }
    }
    return 1;
}

static int gather(outline_t *o, uint32_t glyph, const turn_t *t) {
    const ttf_t *f = o->f;
    const uint32_t each = f->long_loca ? 4u : 2u;
    uint32_t from, to;
    int32_t contours;

    if (glyph >= f->glyphs || (glyph + 2u) * each > f->loca.n) {
        return 0;
    }
    from = f->long_loca ? rd32(f, f->loca.at + 4u * glyph) : 2u * rd16(f, f->loca.at + 2u * glyph);
    to = f->long_loca ? rd32(f, f->loca.at + 4u * glyph + 4u) : 2u * rd16(f, f->loca.at + 2u * glyph + 2u);
    if (from == to) {
        return 1;                    /* a space */
    }
    if (from > to || to > f->glyf.n || to - from < 10u) {
        return 0;
    }
    contours = rds16(f, f->glyf.at + from);
    return contours == 0 ? 1 : contours > 0 ? simple(o, f->glyf.at + from, (uint32_t)contours, t) : compound(o, f->glyf.at + from, t);
}

/* ---- the picture ------------------------------------------------------------------------------- */

typedef struct { int32_t *sum, w, h; } sheet_t;   /* of each pixel what is new on its right: 65536 is all of it, and there is a column more */

/* An edge within one row, `dy` of it down; each pixel it goes over gets what is right of it,
 * and the next one the rest. */
static void across(const sheet_t *s, int32_t row, int32_t x0, int32_t x1, int32_t dy) {
    int32_t *at = s->sum + (size_t)row * ((size_t)s->w + 2u);
    const int32_t l = x0 < x1 ? x0 : x1, r = x0 < x1 ? x1 : x0;
    int32_t done = 0;

    for (int32_t c = l >> 8; l < r && c <= (r - 1) >> 8; c++) {
        const int32_t a = l > c * 256 ? l : c * 256, b = r < c * 256 + 256 ? r : c * 256 + 256;
        const int32_t part_ = (int32_t)((int64_t)dy * 256 * (b - l) / (r - l)) - done, mean = (a + b) / 2 - c * 256;

        at[c] += (int32_t)((int64_t)part_ * (256 - mean) / 256);
        at[c + 1] += part_ - (int32_t)((int64_t)part_ * (256 - mean) / 256);
        done += part_;
    }
    if (l == r) {
        const int32_t c = l >> 8, on = dy * (256 - (l & 255));

        at[c] += on;
        at[c + 1] += dy * 256 - on;
    }
}

static void edge(const sheet_t *s, int32_t x0, int32_t y0, int32_t x1, int32_t y1) {
    const int32_t way = y0 < y1 ? 1 : -1;
    const int32_t t = y0 < y1 ? y0 : y1, b = y0 < y1 ? y1 : y0, xt = y0 < y1 ? x0 : x1, xb = y0 < y1 ? x1 : x0;
    int32_t y = t, x = xt;

    while (y < b) {
        const int32_t next = (y >> 8) * 256 + 256 < b ? (y >> 8) * 256 + 256 : b;
        const int32_t to = xt + (int32_t)((int64_t)(xb - xt) * (next - t) / (b - t));

        across(s, y >> 8, x, to, way * (next - y));
        y = next;
        x = to;
    }
}

/* A parabola by its three points, in as many straight pieces as its bend needs. */
static void curve(const sheet_t *s, point_t a, point_t c, point_t b) {
    const int64_t bx = (int64_t)a.x - 2 * (int64_t)c.x + b.x, by = (int64_t)a.y - 2 * (int64_t)c.y + b.y;
    const int64_t bend = (bx < 0 ? -bx : bx) + (by < 0 ? -by : by);
    int32_t n = 1, x = a.x, y = a.y;

    while (n < 64 && bend > 32 * (int64_t)n * n) {
        n *= 2;
    }
    for (int32_t i = 1; i <= n; i++) {
        const int64_t j = n - i, all = (int64_t)n * n;
        const int32_t u = (int32_t)((j * j * a.x + 2 * j * i * c.x + (int64_t)i * i * b.x) / all);
        const int32_t v = (int32_t)((j * j * a.y + 2 * j * i * c.y + (int64_t)i * i * b.y) / all);

        edge(s, x, y, u, v);
        x = u;
        y = v;
    }
}

static point_t between(point_t a, point_t b) { return (point_t){(a.x + b.x) / 2, (a.y + b.y) / 2, 1, 0}; }

/* A closed line: two points off it in a row have one on it between them, and it may begin
 * with one that is off. */
static void contour(const sheet_t *s, const point_t *p, uint32_t n) {
    const point_t start = p[0].on ? p[0] : p[n - 1u].on ? p[n - 1u] : between(p[0], p[n - 1u]);
    point_t at = start, off = start;
    int bent = 0;

    for (uint32_t i = 0; i <= n; i++) {
        const point_t q = i < n ? p[i] : start;

        if (q.on || i == n) {
            if (bent) {
                curve(s, at, off, q);
            } else {
                edge(s, at.x, at.y, q.x, q.y);
            }
            at = q;
            bent = 0;
        } else {
            if (bent) {
                const point_t mid = between(off, q);

                curve(s, at, off, mid);
                at = mid;
            }
            off = q;
            bent = 1;
        }
    }
}

static ttf_mask_t *painted(const outline_t *o, int32_t l, int32_t t, int32_t w, int32_t h) {
    ttf_mask_t *m = ga_alloc(sizeof(*m) + (size_t)w * (size_t)h);
    sheet_t s = {ga_alloc(((size_t)w + 2u) * (size_t)h * sizeof(int32_t)), w, h};
    uint32_t first = 0;

    if (!m || !s.sum) {
        ga_free(m);
        ga_free(s.sum);
        return NULL;
    }
    *m = (ttf_mask_t){l, -t, w, h};
    for (uint32_t i = 0; i < o->n; i++) {
        if (o->p[i].last) {
            contour(&s, o->p + first, i + 1u - first);
            first = i + 1u;
        }
    }
    for (int32_t y = 0; y < h; y++) {
        int32_t sum = 0;

        for (int32_t x = 0; x < w; x++) {
            int32_t v;

            sum += s.sum[(size_t)y * ((size_t)w + 2u) + (size_t)x];
            v = (sum < 0 ? -sum : sum) / 256;
            m->px[(size_t)y * (size_t)w + (size_t)x] = (uint8_t)(v > 255 ? 255 : v);
        }
    }
    ga_free(s.sum);
    return m;
}

ttf_mask_t *ttf_draw(const ttf_t *f, uint32_t glyph, int32_t wide, int32_t high, int lean) {
    const turn_t as_it_is = {16384, 0, lean ? 3482 : 0, 16384, 0, 0};   /* twelve degrees */
    outline_t o = {.f = f};
    int32_t l = 0, t = 0, r = 0, b = 0;
    ttf_mask_t *m = NULL;

    if (wide < 1 || high < 1 || wide > SIDE_MAX || high > SIDE_MAX || !gather(&o, glyph, &as_it_is)) {
        ga_free(o.p);
        return NULL;
    }
    for (uint32_t i = 0; i < o.n; i++) {   /* down the page from here, in 256ths of a pixel */
        point_t *p = &o.p[i];

        p->x = held((int64_t)p->x * wide * 4 / (int32_t)f->em);
        p->y = held(-(int64_t)p->y * high * 4 / (int32_t)f->em);
        l = !i || p->x < l ? p->x : l;
        r = !i || p->x > r ? p->x : r;
        t = !i || p->y < t ? p->y : t;
        b = !i || p->y > b ? p->y : b;
    }
    l >>= 8;
    t >>= 8;
    r = (r + 255) >> 8;
    b = (b + 255) >> 8;
    if (r <= l || b <= t) {
        m = ga_alloc(sizeof(*m));
    } else if (r - l <= 4 * SIDE_MAX && b - t <= 4 * SIDE_MAX && (r - l) * (b - t) <= AREA_MAX) {
        for (uint32_t i = 0; i < o.n; i++) {
            o.p[i].x -= l * 256;
            o.p[i].y -= t * 256;
        }
        m = painted(&o, l, t, r - l, b - t);
    }
    ga_free(o.p);
    return m;
}
