/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Which fonts there are, which one is meant by a LOGFONT, and its characters at a size
 * (fonts.h). The machine's are looked for when a program first asks for one that is not the
 * system's own: many never do. */
#include "fonts.h"

#define FACES  512u
#define KEPT   1024u                 /* pictures kept, each in the one place its key has */
#define KEPT_BYTES 16384             /* and none larger than this */

static gface_t *g_faces[FACES];
static uint32_t g_count;
static int g_looked;
static volatile int g_busy, g_lock;

static void lock(volatile int *l) {
    while (__sync_lock_test_and_set(l, 1)) {
        __asm__ __volatile__("pause");
    }
}

static void unlock(volatile int *l) { __sync_lock_release(l); }

static wch low(wch c) { return c >= 'A' && c <= 'Z' ? (wch)(c + 32u) : c; }

static int order(const wch *a, const wch *b) {
    while (*a && low(*a) == low(*b)) {
        a++;
        b++;
    }
    return (int)low(*a) - (int)low(*b);
}

static int is(const wch *a, const char *b) {
    while (*b && low(*a) == (uint8_t)*b) {
        a++;
        b++;
    }
    return !*a && !*b;
}

/* ---- the list ------------------------------------------------------------------------------- */

static int same(const uint8_t *a, const uint8_t *b, uint32_t n) {
    uint32_t i = a == b ? n : 0u;

    while (i < n && a[i] == b[i]) {
        i++;
    }
    return i == n;
}

/* The same file again is the one there was: a program may add and remove it for ever. What it
 * removed is taken for the next that brings the same. */
static int there(const uint8_t *b, uint32_t n, uint32_t from) {
    for (uint32_t i = 0; i < g_count; i++) {
        gface_t *f = g_faces[i];

        if (f->t.n == n && (f->from == from || f->gone) && same(f->t.b, b, n)) {
            f->from = from;
            f->gone = 0;
            return 1;
        }
    }
    return 0;
}

uint32_t gf_add(const uint8_t *b, uint32_t n, uint32_t from) {
    gface_t *f;
    uint32_t at, done = 0;
    ttf_t t;

    if (!ttf_open(&t, b, n)) {
        return 0;
    }
    lock(&g_lock);
    if (there(b, n, from)) {
        done = 2;
    } else if (g_count < FACES && (f = ga_alloc(sizeof(*f))) != NULL) {
        f->t = t;
        f->from = from;
        (void)ttf_name(&t, 2, f->style, 32);
        (void)ttf_name(&t, 4, f->full, 64);
        if (!ttf_name(&t, 1, f->family, 32)) {
            ga_free(f);
        } else {
            for (at = g_count; at && order(g_faces[at - 1u]->family, f->family) > 0; at--) {
                g_faces[at] = g_faces[at - 1u];
            }
            g_faces[at] = f;
            g_count++;
            done = 1;
        }
    }
    unlock(&g_lock);
    return done;
}

uint32_t gf_remove(uint32_t from) {
    uint32_t n = 0;

    lock(&g_lock);
    for (uint32_t i = 0; i < g_count; i++) {
        if (g_faces[i]->from == from && !g_faces[i]->gone) {
            g_faces[i]->gone = 1;
            n++;
        }
    }
    unlock(&g_lock);
    return n;
}

static void look(void) {
    if (!__atomic_load_n(&g_looked, __ATOMIC_ACQUIRE)) {
        lock(&g_busy);
        if (!g_looked) {
            (void)gh_fonts(NULL, 0);
            __atomic_store_n(&g_looked, 1, __ATOMIC_RELEASE);
        }
        unlock(&g_busy);
    }
}

const gface_t *gf_face(uint32_t i) {
    const gface_t *f = NULL;

    look();
    lock(&g_lock);
    for (uint32_t k = 0; k < g_count && !f; k++) {
        if (!g_faces[k]->gone && i-- == 0u) {
            f = g_faces[k];
        }
    }
    unlock(&g_lock);
    return f;
}

/* ---- which is meant --------------------------------------------------------------------------- */

#define SANS  0
#define SERIF 1
#define MONO  2
#define OURS  3

/* Names every program for Windows takes for granted, by what they look like. */
static int kind_of(const logfont_t *l) {
    static const struct { const char *name; int kind; } known[] = {
        {"spleen", OURS}, {"system", OURS}, {"fixedsys", OURS}, {"terminal", OURS},
        {"courier new", MONO}, {"courier", MONO}, {"consolas", MONO}, {"lucida console", MONO}, {"cascadia mono", MONO},
        {"times new roman", SERIF}, {"times", SERIF}, {"ms serif", SERIF}, {"georgia", SERIF}, {"cambria", SERIF}, {"garamond", SERIF},
        {"arial", SANS}, {"helvetica", SANS}, {"ms shell dlg", SANS}, {"ms shell dlg 2", SANS}, {"ms sans serif", SANS},
        {"microsoft sans serif", SANS}, {"tahoma", SANS}, {"verdana", SANS}, {"segoe ui", SANS}, {"calibri", SANS}, {"trebuchet ms", SANS},
    };

    for (uint32_t i = 0; i < sizeof(known) / sizeof(known[0]); i++) {
        if (is(l->face, known[i].name)) {
            return known[i].kind;
        }
    }
    return (l->pitch & 3u) == 1u || (l->pitch & 0xF0u) == 0x30u ? MONO : (l->pitch & 0xF0u) == 0x10u ? SERIF : SANS;
}

static uint32_t away(const gface_t *f, const logfont_t *l) {
    const uint32_t want = l->weight ? (uint32_t)l->weight : 400u;
    const uint32_t off = f->t.weight > want ? f->t.weight - want : want - f->t.weight;

    return 2u * off + (f->t.italic && !l->italic ? 5000u : !f->t.italic && l->italic ? 1500u : 0u);
}

static const gface_t *nearest(const logfont_t *l, const char *family) {
    const gface_t *best = NULL;

    for (uint32_t i = 0; i < g_count; i++) {
        const gface_t *f = g_faces[i];
        const int named = family ? is(f->family, family) : !order(f->family, l->face) || !order(f->full, l->face);

        if (!f->gone && named && (!best || away(f, l) < away(best, l))) {
            best = f;
        }
    }
    return best;
}

/* Who stands in for a name that is not here: the first have the widths of Windows' own. */
static const gface_t *stand_in(const logfont_t *l, int kind) {
    static const char *const in_turn[3][4] = {
        {"liberation sans", "arial", "dejavu sans", "noto sans"},
        {"liberation serif", "times new roman", "dejavu serif", "noto serif"},
        {"liberation mono", "courier new", "dejavu sans mono", "noto sans mono"},
    };
    const gface_t *best = NULL, *any = NULL;

    for (uint32_t i = 0; i < 4u && !best; i++) {
        best = nearest(l, in_turn[kind][i]);
    }
    for (uint32_t i = 0; i < g_count && !best; i++) {
        const gface_t *f = g_faces[i];

        if (!f->gone && !f->t.symbol && !is(f->family, "spleen") && (f->t.fixed != 0u) == (kind == MONO) &&
            (!any || away(f, l) < away(any, l))) {
            any = f;
        }
    }
    return best ? best : any;
}

static int32_t part_of(int64_t v, int32_t to, uint32_t from) {
    return (int32_t)((2 * v * to + (v < 0 ? -(int64_t)from : (int64_t)from)) / (2 * (int64_t)from));
}

int gf_real(greal_t *r, const logfont_t *l, int32_t cell, int32_t width) {
    const int kind = kind_of(l);
    const gface_t *f = NULL;
    int32_t whole;

    *r = (greal_t){0};
    if (kind == OURS) {
        return 0;
    }
    look();
    lock(&g_lock);
    f = l->face[0] ? nearest(l, NULL) : NULL;
    f = f ? f : stand_in(l, kind);
    unlock(&g_lock);
    if (!f) {
        return 0;
    }
    whole = f->t.win_ascent + f->t.win_descent;
    cell = cell ? cell : 16;
    cell = cell > 2048 ? 2048 : cell < -2048 ? -2048 : cell;
    r->high = cell < 0 ? -cell : part_of(cell, (int32_t)f->t.em, (uint32_t)whole);
    r->high = r->high < 1 ? 1 : r->high;
    r->wide = r->high;
    if (width) {
        width = width < 0 ? -width : width;
        r->wide = part_of(width > 1024 ? 1024 : width, (int32_t)f->t.em, f->t.average);
        r->wide = r->wide < 1 ? 1 : r->wide > 4096 ? 4096 : r->wide;
    }
    r->face = f;
    r->ascent = part_of(f->t.win_ascent, r->high, f->t.em);
    r->descent = part_of(whole, r->high, f->t.em) - r->ascent;   /* so that the cell is what was asked for */
    r->lean = l->italic && !f->t.italic;
    r->thick = l->weight >= 600 && f->t.weight < 600u ? 1 + r->high / 32 : 0;
    r->average = part_of(f->t.average, r->wide, f->t.em) + (r->thick != 0);
    r->hard = l->quality == 3u;      /* NONANTIALIASED_QUALITY */
    return 1;
}

/* ---- characters -------------------------------------------------------------------------------- */

/* The glyph, and the font it is of: another where this one has no such character. */
static uint32_t glyph_of(const greal_t *r, uint32_t c, const ttf_t **from) {
    uint32_t g;

    *from = &r->face->t;
    if (c & GF_GLYPH) {
        return c & 0xFFFFu;
    }
    g = ttf_glyph(*from, c);
    if (g || c < 0x20u) {
        return g;
    }
    lock(&g_lock);
    for (uint32_t i = 0; i < g_count && !g; i++) {
        if (!g_faces[i]->gone && !g_faces[i]->t.symbol && (g = ttf_glyph(&g_faces[i]->t, c)) != 0u) {
            *from = &g_faces[i]->t;
        }
    }
    unlock(&g_lock);
    return g;
}

int32_t gf_width(const greal_t *r, uint32_t c) {
    const ttf_t *f;
    const uint32_t g = glyph_of(r, c, &f);

    return part_of(ttf_advance(f, g), r->wide, f->em) + (r->thick != 0);
}

/* A bold of a font without one: each row again a little to the right. */
static ttf_mask_t *thickened(ttf_mask_t *m, int32_t by) {
    ttf_mask_t *w = m && m->w ? ga_alloc(sizeof(*w) + (size_t)(m->w + by) * (size_t)m->h) : NULL;

    if (!w) {
        return m;
    }
    *w = (ttf_mask_t){m->left, m->top, m->w + by, m->h};
    for (int32_t y = 0; y < m->h; y++) {
        for (int32_t x = 0; x < w->w; x++) {
            uint8_t most = 0;

            for (int32_t k = 0; k <= by; k++) {
                const uint8_t v = x - k >= 0 && x - k < m->w ? m->px[y * m->w + x - k] : 0;

                most = v > most ? v : most;
            }
            w->px[y * w->w + x] = most;
        }
    }
    ga_free(m);
    return w;
}

static ttf_mask_t *draw(const greal_t *r, const ttf_t *f, uint32_t g) {
    return thickened(ttf_draw(f, g, r->wide, r->high, r->lean), r->thick);
}

ttf_mask_t *gf_picture(const greal_t *r, uint32_t c) {
    const ttf_t *f;
    const uint32_t g = glyph_of(r, c, &f);

    return draw(r, f, g);
}

typedef struct { const ttf_t *f; ttf_mask_t *m; uint32_t glyph; int32_t wide, high, lean, thick; } kept_t;
static kept_t g_kept[KEPT];
static volatile int g_keeping;

static uint32_t blend(uint32_t over, uint32_t under, uint32_t much) {
    uint32_t c = 0;

    for (uint32_t i = 0; i < 24u; i += 8u) {
        c |= (((over >> i & 255u) * much + (under >> i & 255u) * (255u - much) + 127u) / 255u) << i;
    }
    return c;
}

static void stamp(const gsurf_t *d, const grgn_t *clip, int64_t x, int64_t y, const ttf_mask_t *m, uint32_t colour, int hard) {
    const uint32_t raw = gs_raw(d, colour);

    for (int32_t v = 0; v < m->h; v++) {
        const int64_t py = y - m->top + v;

        for (int32_t u = 0; u < m->w && py >= 0 && py < d->h; u++) {
            const int64_t px = x + m->left + u;
            const uint32_t much = m->px[(size_t)v * (size_t)m->w + (size_t)u];

            if (!much || px < 0 || px >= d->w || !gr_has(clip, (int32_t)px, (int32_t)py)) {
                continue;
            }
            if (much == 255u || hard || d->bpp <= 8u) {
                if (much >= 128u) {
                    gs_put(d, (int32_t)px, (int32_t)py, raw);
                }
            } else {
                gs_put(d, (int32_t)px, (int32_t)py, gs_raw(d, blend(colour, gs_colour(d, gs_get(d, (int32_t)px, (int32_t)py)), much)));
            }
        }
    }
}

void gf_put(const greal_t *r, const gsurf_t *d, const grgn_t *clip, int32_t x, int32_t y, uint32_t c, uint32_t colour) {
    const ttf_t *f;
    const uint32_t g = glyph_of(r, c, &f);
    kept_t *k = &g_kept[(g * 31u + (uint32_t)r->high * 7919u + (uint32_t)r->wide * 131u + (uint32_t)r->lean * 517u + (uint32_t)r->thick * 263u +
                         (uint32_t)((uintptr_t)f >> 5)) % KEPT];
    ttf_mask_t *m;

    lock(&g_keeping);                /* held while it is put: another thread could take its place */
    if (k->m && k->f == f && k->glyph == g && k->wide == r->wide && k->high == r->high && k->lean == r->lean && k->thick == r->thick) {
        stamp(d, clip, x, y, k->m, colour, r->hard);
        unlock(&g_keeping);
        return;
    }
    unlock(&g_keeping);
    m = draw(r, f, g);
    if (!m) {
        return;
    }
    stamp(d, clip, x, y, m, colour, r->hard);
    if (m->w * m->h <= KEPT_BYTES) {
        const kept_t one = {f, m, g, r->wide, r->high, r->lean, r->thick};

        lock(&g_keeping);
        m = k->m;
        *k = one;
        unlock(&g_keeping);
    }
    ga_free(m);
}
