/* SPDX-License-Identifier: GPL-3.0-or-later */
/* What a program asks about a font: its measures, which there are, its characters one by one,
 * and fonts of its own (docs/abi/windows.md W9 step 5). */
#include "fonts.h"
#include "vibeos_cp1252.h"

#define GDI_ERROR 0xFFFFFFFFu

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

static int32_t part(int32_t v, const greal_t *r, int wide) {
    const int64_t em = r->face->t.em, all = 2 * (int64_t)v * (wide ? r->wide : r->high);

    return (int32_t)((all + (all < 0 ? -em : em)) / (2 * em));
}

/* ---- measures ------------------------------------------------------------------------------- */

static void metrics_of(const dc_t *dc, const face_t *f, metrics_t *m) {
    const greal_t *r = &f->r;
    int32_t internal = 3 * (f->f.h / 16), external = 0, widest = f->f.w;

    if (r->face) {
        const ttf_t *t = &r->face->t;
        const int32_t spare = t->gap - (t->win_ascent + t->win_descent - t->ascent - t->descent);

        internal = f->f.h - r->high;
        external = spare > 0 ? part(spare, r, 0) : 0;
        widest = part((int32_t)t->widest, r, 1) + (r->thick != 0);
    }
    *m = (metrics_t){.height = gdi_logical(dc, f->f.h, 1), .ascent = gdi_logical(dc, f->ascent, 1),
                     .descent = gdi_logical(dc, f->f.h - f->ascent, 1), .internal = gdi_logical(dc, internal > 0 ? internal : 0, 1),
                     .external = gdi_logical(dc, external, 1), .average = gdi_logical(dc, f->f.w, 0), .widest = gdi_logical(dc, widest, 0),
                     .weight = f->f.bold ? 700 : 400, .aspect_x = 96, .aspect_y = 96};
    if (r->face && !r->thick) {
        m->weight = (int32_t)r->face->t.weight;
    }
}

/* The lowest bit is set for the fonts whose characters have not one width, whatever its name. */
static uint8_t pitch_of(const face_t *f) {
    const ttf_t *t = f->r.face ? &f->r.face->t : NULL;

    return !t ? 0x30u : (uint8_t)(6u | (t->fixed ? 0x30u : t->serif ? 0x11u : 0x21u));
}

static metricsw_t metrics_w(const dc_t *dc, const face_t *f) {
    metricsw_t w = {.first = 0x20, .last = 0xFFFD, .missing = '?', .space = ' ', .italic = (uint8_t)(f->f.italic ? 255 : 0),
                    .underlined = (uint8_t)f->under, .struck = (uint8_t)f->strike, .pitch = pitch_of(f)};

    metrics_of(dc, f, &w.m);
    if (f->r.face) {
        w.first = (wch)ttf_s16(&f->r.face->t, f->r.face->t.os2, 64);
        w.last = (wch)ttf_s16(&f->r.face->t, f->r.face->t.os2, 66);
        w.missing = 0x1F;
    }
    return w;
}

static metricsa_t metrics_a(const dc_t *dc, const face_t *f) {
    const metricsw_t w = metrics_w(dc, f);

    return (metricsa_t){.m = w.m, .first = 0x20, .last = 0xFF, .missing = (uint8_t)w.missing, .space = ' ', .italic = w.italic,
                        .underlined = w.underlined, .struck = w.struck, .pitch = w.pitch};
}

BOOL32 GetTextMetricsW(uint64_t h, metricsw_t *out) {
    const dc_t *dc = gdi_dc(h);
    const face_t f = dc && out ? gdi_face_of(dc) : (face_t){0};

    if (!dc || !out) {
        return 0;
    }
    *out = metrics_w(dc, &f);
    return 1;
}

BOOL32 GetTextMetricsA(uint64_t h, metricsa_t *out) {
    const dc_t *dc = gdi_dc(h);
    const face_t f = dc && out ? gdi_face_of(dc) : (face_t){0};

    if (!dc || !out) {
        return 0;
    }
    *out = metrics_a(dc, &f);
    return 1;
}

static const wch g_own[] = {'S', 'p', 'l', 'e', 'e', 'n', 0};

static const wch *name_of(const face_t *f) { return f->r.face ? f->r.face->family : g_own; }

static uint32_t length(const wch *s) {
    uint32_t n = 0;

    while (s[n]) {
        n++;
    }
    return n;
}

static void copy(const wch *s, void *to, uint32_t cap, int wide) {
    for (uint32_t i = 0, c = 1; i < cap; i++) {
        c = c ? s[i] : 0u;
        c = i + 1u < cap ? c : 0u;
        if (wide) {
            ((wch *)to)[i] = (wch)c;
        } else {
            ((char *)to)[i] = (char)(c < 0x100u ? c : '?');
        }
        if (!c) {
            return;
        }
    }
}

/* With what ends it, when there is somewhere to put it; without, how much room it takes. */
static int32_t face_name(uint64_t h, int32_t cap, void *out, int wide) {
    const dc_t *dc = gdi_dc(h);
    int32_t n;
    face_t f;

    if (!dc || (out && cap < 1)) {
        return 0;
    }
    f = gdi_face_of(dc);
    n = (int32_t)length(name_of(&f)) + 1;
    if (out) {
        n = n < cap ? n : cap;
        copy(name_of(&f), out, (uint32_t)n, wide);
    }
    return n;
}

int32_t GetTextFaceW(uint64_t h, int32_t cap, wch *out) { return face_name(h, cap, out, 1); }
int32_t GetTextFaceA(uint64_t h, int32_t cap, char *out) { return face_name(h, cap, out, 0); }

typedef struct { int32_t a; uint32_t b; int32_t c; } abc_t;

/* What is left before a character, how wide its ink is, and what is left after: each may be
 * less than nothing but the ink. */
static BOOL32 abc(uint64_t h, uint32_t first, uint32_t count, const wch *which, uint32_t flag, int bytes, abc_t *out) {
    const dc_t *dc = gdi_dc(h);
    face_t f;

    if (!dc || !out || count > 0x10000u) {
        return 0;
    }
    f = gdi_face_of(dc);
    if (!f.r.face) {                 /* only a TrueType font has them */
        return 0;
    }
    for (uint32_t i = 0; i < count; i++) {
        const uint32_t c = which ? which[i] : first + i, code = (bytes ? vibeos_cp1252((uint8_t)c) : c) | flag;
        ttf_mask_t *m = gf_picture(&f.r, code);
        const int32_t all = gf_width(&f.r, code), left = m ? m->left : 0, ink = m && m->w ? m->w : 0;

        out[i] = (abc_t){gdi_logical(dc, left, 0), (uint32_t)gdi_logical(dc, ink, 0), 0};
        out[i].a = left < 0 ? -out[i].a : out[i].a;
        out[i].c = gdi_logical(dc, all, 0) - out[i].a - (int32_t)out[i].b;
        ga_free(m);
    }
    return 1;
}

BOOL32 GetCharABCWidthsW(uint64_t h, uint32_t first, uint32_t last, abc_t *out) { return last >= first && abc(h, first, last - first + 1u, NULL, 0, 0, out); }
BOOL32 GetCharABCWidthsA(uint64_t h, uint32_t first, uint32_t last, abc_t *out) { return last >= first && abc(h, first, last - first + 1u, NULL, 0, 1, out); }
BOOL32 GetCharABCWidthsI(uint64_t h, uint32_t first, uint32_t count, const wch *which, abc_t *out) { return abc(h, first, count, which, GF_GLYPH, 0, out); }

/* ---- the outline's measures -------------------------------------------------------------------- */

#define OUTLINE_REST                                                                                                     \
    uint8_t filler, panose[10];                                                                                          \
    uint32_t selection, type;                                                                                            \
    int32_t slope_rise, slope_run, angle;                                                                                \
    uint32_t em;                                                                                                         \
    int32_t ascent, descent;                                                                                             \
    uint32_t gap, cap_height, x_height;                                                                                  \
    grect_t box;                                                                                                         \
    int32_t mac_ascent, mac_descent;                                                                                     \
    uint32_t mac_gap, smallest;                                                                                          \
    gpoint_t sub_size, sub_offset, super_size, super_offset;                                                             \
    uint32_t strike_size;                                                                                                \
    int32_t strike_at, under_size, under_at;                                                                             \
    uint64_t family, face, style, full

typedef struct { uint32_t size; metricsw_t m; OUTLINE_REST; } outlinew_t;
typedef struct { uint32_t size; metricsa_t m; OUTLINE_REST; } outlinea_t;
_Static_assert(sizeof(metricsw_t) == 60 && sizeof(metricsa_t) == 56 && sizeof(outlinew_t) == 232 && sizeof(outlinea_t) == 232 &&
               offsetof(outlinew_t, family) == 200 && offsetof(outlinew_t, selection) == 76 && offsetof(outlinea_t, selection) == 72, "OUTLINETEXTMETRIC");

static int32_t of_table(const dc_t *dc, const face_t *f, ttf_part_t p, uint32_t at, int down) {
    const int32_t v = part(ttf_s16(&f->r.face->t, p, at), &f->r, !down), to = gdi_logical(dc, v, down);

    return v < 0 ? -to : to;
}

static gpoint_t pair(const dc_t *dc, const face_t *f, uint32_t at) {
    return (gpoint_t){of_table(dc, f, f->r.face->t.os2, at, 0), of_table(dc, f, f->r.face->t.os2, at + 2u, 1)};
}

#define FILL_OUTLINE(o)                                                                                                  \
    do {                                                                                                                 \
        const ttf_t *t = &f.r.face->t;                                                                                   \
        const ttf_part_t head = ttf_part(t, 0x68656164u);                                                                \
        for (uint32_t i = 0; i < 10u; i++) {                                                                             \
            (o).panose[i] = (uint8_t)(ttf_s16(t, t->os2, 32u + (i & ~1u)) >> (i & 1u ? 0 : 8));                          \
        }                                                                                                                \
        (o).selection = (uint16_t)ttf_s16(t, t->os2, 62);                                                                \
        (o).type = (uint16_t)ttf_s16(t, t->os2, 8);                                                                      \
        (o).slope_rise = 1;                                                                                              \
        (o).angle = ttf_s16(t, t->post, 4) * 10;                                                                         \
        (o).em = t->em;                                                                                                  \
        (o).ascent = of_table(dc, &f, t->os2, 68, 1);                                                                    \
        (o).descent = of_table(dc, &f, t->os2, 70, 1);                                                                   \
        (o).gap = (uint32_t)of_table(dc, &f, t->os2, 72, 1);                                                             \
        (o).x_height = (uint32_t)of_table(dc, &f, t->os2, 86, 1);                                                        \
        (o).cap_height = (uint32_t)of_table(dc, &f, t->os2, 88, 1);                                                      \
        (o).box = (grect_t){of_table(dc, &f, head, 36, 0), of_table(dc, &f, head, 42, 1),                                \
                            of_table(dc, &f, head, 40, 0), of_table(dc, &f, head, 38, 1)};                               \
        (o).mac_ascent = gdi_logical(dc, part(t->ascent, &f.r, 0), 1);                                                   \
        (o).mac_descent = -gdi_logical(dc, part(t->descent, &f.r, 0), 1);                                                \
        (o).mac_gap = (uint32_t)gdi_logical(dc, part(t->gap, &f.r, 0), 1);                                               \
        (o).smallest = (uint16_t)ttf_s16(t, head, 46);                                                                   \
        (o).sub_size = pair(dc, &f, 10);                                                                                 \
        (o).sub_offset = pair(dc, &f, 14);                                                                               \
        (o).super_size = pair(dc, &f, 18);                                                                               \
        (o).super_offset = pair(dc, &f, 22);                                                                             \
        (o).strike_size = (uint32_t)of_table(dc, &f, t->os2, 26, 1);                                                     \
        (o).strike_at = of_table(dc, &f, t->os2, 28, 1);                                                                 \
        (o).under_at = of_table(dc, &f, t->post, 8, 1);                                                                  \
        (o).under_size = of_table(dc, &f, t->post, 10, 1);                                                               \
    } while (0)

/* The structure, and behind it the four names it points at by how far they are from its start. */
static uint32_t outline(uint64_t h, uint32_t cap, uint8_t *to, int wide) {
    const dc_t *dc = gdi_dc(h);
    const uint32_t each = wide ? 2u : 1u;
    const wch *names[4];
    uint32_t at[4], all = sizeof(outlinew_t);
    face_t f;

    if (!dc) {
        return 0;
    }
    f = gdi_face_of(dc);
    if (!f.r.face) {
        return 0;
    }
    names[0] = f.r.face->family;
    names[1] = f.r.face->full;
    names[2] = f.r.face->style;
    names[3] = f.r.face->full;
    for (uint32_t i = 0; i < 4u; i++) {
        at[i] = all;
        all += (length(names[i]) + 1u) * each;
    }
    if (!to) {
        return all;
    }
    if (cap < sizeof(outlinew_t)) {
        return 0;
    }
    if (wide) {
        outlinew_t o = {.size = all, .m = metrics_w(dc, &f), .family = at[0], .face = at[1], .style = at[2], .full = at[3]};

        FILL_OUTLINE(o);
        *(outlinew_t *)(void *)to = o;
    } else {
        outlinea_t o = {.size = all, .m = metrics_a(dc, &f), .family = at[0], .face = at[1], .style = at[2], .full = at[3]};

        FILL_OUTLINE(o);
        *(outlinea_t *)(void *)to = o;
    }
    for (uint32_t i = 0; i < 4u && all <= cap; i++) {
        copy(names[i], to + at[i], length(names[i]) + 1u, wide);
    }
    return all <= cap ? all : (uint32_t)sizeof(outlinew_t);
}

uint32_t GetOutlineTextMetricsW(uint64_t h, uint32_t cap, void *to) { return outline(h, cap, to, 1); }
uint32_t GetOutlineTextMetricsA(uint64_t h, uint32_t cap, void *to) { return outline(h, cap, to, 0); }

/* ---- characters one by one ---------------------------------------------------------------------- */

static uint32_t indices(uint64_t h, const void *s, int32_t n, wch *out, uint32_t flags, int wide) {
    const dc_t *dc = gdi_dc(h);
    face_t f;

    if (!dc || n < 0 || (n && (!s || !out))) {
        return GDI_ERROR;
    }
    f = gdi_face_of(dc);
    for (int32_t i = 0; i < n; i++) {
        const uint32_t c = wide ? ((const wch *)s)[i] : vibeos_cp1252(((const uint8_t *)s)[i]), g = f.r.face ? ttf_glyph(&f.r.face->t, c) : c;

        out[i] = (wch)(!g && (flags & 1u) ? 0xFFFFu : g);   /* GGI_MARK_NONEXISTING_GLYPHS */
    }
    return (uint32_t)n;
}

uint32_t GetGlyphIndicesW(uint64_t h, const wch *s, int32_t n, wch *out, uint32_t flags) { return indices(h, s, n, out, flags, 1); }
uint32_t GetGlyphIndicesA(uint64_t h, const char *s, int32_t n, wch *out, uint32_t flags) { return indices(h, s, n, out, flags, 0); }

typedef struct { uint32_t w, h; gpoint_t at; int16_t dx, dy; } glyphm_t;   /* GLYPHMETRICS */

/* A character's picture in the forms a program draws it from itself. Not as lines and curves,
 * and not turned: the only matrix there is leaves it as it is. */
static uint32_t glyph(uint64_t h, uint32_t c, uint32_t format, glyphm_t *gm, uint32_t cap, uint8_t *to) {
    const dc_t *dc = gdi_dc(h);
    const uint32_t how = format & 0x7Fu, levels = how == 4u ? 4u : how == 5u ? 16u : 64u;
    uint32_t stride, size;
    ttf_mask_t *m;
    face_t f;

    if (!dc || !gm) {
        return GDI_ERROR;
    }
    if (how > 1u && (how < 4u || how > 6u)) {
        gh_error(ERROR_INVALID_PARAMETER);
        return GDI_ERROR;
    }
    f = gdi_face_of(dc);
    c |= (format & 0x80u) ? GF_GLYPH : 0u;
    m = f.r.face ? gf_picture(&f.r, c) : NULL;
    if (!m) {
        return GDI_ERROR;
    }
    *gm = (glyphm_t){(uint32_t)(m->w ? m->w : 1), (uint32_t)(m->h ? m->h : 1), {m->left, m->top}, (int16_t)gf_width(&f.r, c), 0};
    stride = how == 1u ? ((uint32_t)m->w + 31u) / 32u * 4u : ((uint32_t)m->w + 3u) & ~3u;
    size = how ? stride * (uint32_t)m->h : 0u;
    if (to && how && cap >= size) {
        for (uint32_t i = 0; i < size; i++) {
            to[i] = 0;
        }
        for (uint32_t i = 0; i < (uint32_t)m->w * (uint32_t)m->h; i++) {
            const uint32_t x = i % (uint32_t)m->w, y = i / (uint32_t)m->w, v = m->px[i];

            if (how == 1u) {
                to[y * stride + x / 8u] |= (uint8_t)(v >= 128u ? 0x80u >> (x & 7u) : 0u);
            } else {
                to[y * stride + x] = (uint8_t)((v * levels + 127u) / 255u);
            }
        }
    } else if (to && how) {
        size = GDI_ERROR;
    }
    ga_free(m);
    return size;
}

uint32_t GetGlyphOutlineW(uint64_t h, uint32_t c, uint32_t format, glyphm_t *gm, uint32_t cap, void *to, const void *turn) {
    return turn ? glyph(h, c, format, gm, cap, to) : GDI_ERROR;
}
uint32_t GetGlyphOutlineA(uint64_t h, uint32_t c, uint32_t format, glyphm_t *gm, uint32_t cap, void *to, const void *turn) {
    return turn ? glyph(h, format & 0x80u ? c : vibeos_cp1252((uint8_t)c), format, gm, cap, to) : GDI_ERROR;
}

/* A table of the file as it is, or all of it. Its name is in the order its letters are in memory. */
uint32_t GetFontData(uint64_t h, uint32_t table, uint32_t from, uint8_t *to, uint32_t n) {
    const dc_t *dc = gdi_dc(h);
    const face_t f = dc ? gdi_face_of(dc) : (face_t){0};
    ttf_part_t p;

    if (!f.r.face) {
        return GDI_ERROR;
    }
    p = table ? ttf_part(&f.r.face->t, __builtin_bswap32(table)) : (ttf_part_t){0, f.r.face->t.n};
    if (!p.n || from > p.n) {
        return GDI_ERROR;
    }
    if (!to) {
        return p.n - from;
    }
    n = n < p.n - from ? n : p.n - from;
    for (uint32_t i = 0; i < n; i++) {
        to[i] = f.r.face->t.b[p.at + from + i];
    }
    return n;
}

uint32_t GetKerningPairsW(uint64_t h, uint32_t n, void *to) { (void)n; (void)to; (void)gdi_dc(h); return 0; }
uint32_t GetKerningPairsA(uint64_t h, uint32_t n, void *to) { (void)n; (void)to; (void)gdi_dc(h); return 0; }
uint32_t GetFontLanguageInfo(uint64_t h) { return gdi_dc(h) ? 0u : 0x80000000u; }   /* GCP_ERROR */

static void signature(const face_t *f, uint32_t out[6]) {
    for (uint32_t i = 0; i < 6u; i++) {
        const uint32_t at = i < 4u ? 42u + 4u * i : 78u + 4u * (i - 4u);

        out[i] = !f->r.face ? (i == 0u || i == 4u)
                            : (uint32_t)(uint16_t)ttf_s16(&f->r.face->t, f->r.face->t.os2, at) << 16 | (uint16_t)ttf_s16(&f->r.face->t, f->r.face->t.os2, at + 2u);
    }
}

int32_t GetTextCharsetInfo(uint64_t h, uint32_t *sig, uint32_t flags) {
    const dc_t *dc = gdi_dc(h);

    (void)flags;
    if (!dc) {
        return 1;                    /* DEFAULT_CHARSET */
    }
    if (sig) {
        const face_t f = gdi_face_of(dc);

        signature(&f, sig);
    }
    return 0;
}
int32_t GetTextCharset(uint64_t h) { return GetTextCharsetInfo(h, NULL, 0); }

/* From a character set, a code page or a bit of a signature to all three. */
BOOL32 TranslateCharsetInfo(const uint32_t *from, uint32_t out[8], uint32_t flags) {
    static const struct { uint16_t set, page, bit; } all[] = {{0, 1252, 0}, {238, 1250, 1}, {204, 1251, 2}, {161, 1253, 3}, {162, 1254, 4},
        {177, 1255, 5}, {178, 1256, 6}, {186, 1257, 7}, {163, 1258, 8}, {222, 874, 16}, {128, 932, 17}, {134, 936, 18}, {129, 949, 19},
        {136, 950, 20}, {2, 42, 31}};
    const uint32_t given = (uint32_t)(uintptr_t)from;

    for (uint32_t i = 0; i < sizeof(all) / sizeof(all[0]); i++) {
        if (out && ((flags == 1u && given == all[i].set) || (flags == 2u && given == all[i].page) ||
                    (flags == 3u && from && (from[0] & (1u << all[i].bit))))) {
            out[0] = all[i].set;
            out[1] = all[i].page;
            for (uint32_t k = 2; k < 8u; k++) {
                out[k] = k == 6u ? 1u << all[i].bit : 0u;
            }
            return 1;
        }
    }
    gh_error(ERROR_INVALID_PARAMETER);
    return 0;
}

/* ---- which there are ------------------------------------------------------------------------------ */

typedef struct { uint8_t head[offsetof(logfont_t, face)]; wch face[32], full[64], style[32], script[32]; } enumw_t;
typedef struct { uint8_t head[offsetof(logfont_t, face)]; char face[32], full[64], style[32], script[32]; } enuma_t;
typedef struct { metricsw_t m; uint32_t flags, em, cell, average, sig[6]; } newmw_t;
typedef struct { metricsa_t m; uint32_t flags, em, cell, average, sig[6]; } newma_t;
_Static_assert(sizeof(enumw_t) == 348 && sizeof(enuma_t) == 188 && sizeof(newmw_t) == 100 && sizeof(newma_t) == 96, "ENUMLOGFONTEX, NEWTEXTMETRICEX");
typedef int32_t (*seen_t)(const void *font, const void *metrics, uint32_t type, int64_t with);

static int32_t tell(const dc_t *dc, const gface_t *g, seen_t seen, int64_t with, int wide) {
    static const wch none[] = {0}, plain[] = {'R', 'e', 'g', 'u', 'l', 'a', 'r', 0}, western[] = {'W', 'e', 's', 't', 'e', 'r', 'n', 0};
    logfont_t l = {.height = g ? 32 : 16, .weight = g ? (int32_t)g->t.weight : 400, .italic = (uint8_t)(g && g->t.italic ? 255 : 0)};
    union { enumw_t w; enuma_t a; } e = {0};
    union { newmw_t w; newma_t a; } m = {0};
    uint32_t sig[6];
    face_t f;

    copy(g ? g->family : g_own, l.face, 32, 1);
    f = gdi_face_for(dc, &l);
    if (g) {
        f.r.face = g;                /* two of a name may be as near to what is asked for */
    }
    l.width = f.f.w;
    l.pitch = (uint8_t)((pitch_of(&f) & 0xF0u) | (pitch_of(&f) & 1u ? 2u : 1u));
    signature(&f, sig);
    for (uint32_t i = 0; i < offsetof(logfont_t, face); i++) {
        e.w.head[i] = ((const uint8_t *)&l)[i];
    }
    copy(l.face, wide ? (void *)e.w.face : (void *)e.a.face, 32, wide);
    copy(g ? g->full : g_own, wide ? (void *)e.w.full : (void *)e.a.full, 64, wide);
    copy(g ? g->style : plain, wide ? (void *)e.w.style : (void *)e.a.style, 32, wide);
    copy(g ? western : none, wide ? (void *)e.w.script : (void *)e.a.script, 32, wide);
    if (wide) {
        m.w = (newmw_t){.m = metrics_w(dc, &f), .flags = f.f.bold ? 0x20u : 0x40u, .em = g ? g->t.em : 0u, .cell = (uint32_t)f.f.h, .average = (uint32_t)f.f.w};
    } else {
        m.a = (newma_t){.m = metrics_a(dc, &f), .flags = f.f.bold ? 0x20u : 0x40u, .em = g ? g->t.em : 0u, .cell = (uint32_t)f.f.h, .average = (uint32_t)f.f.w};
    }
    for (uint32_t i = 0; i < 6u; i++) {
        (wide ? m.w.sig : m.a.sig)[i] = sig[i];
    }
    return seen(&e, &m, g ? 4u : 1u, with);   /* TRUETYPE_FONTTYPE, RASTER_FONTTYPE */
}

static int alike(const wch *a, const wch *b) {
    while (*a && (*a == *b || ((*a ^ *b) == 32u && (*a | 32u) >= 'a' && (*a | 32u) <= 'z'))) {
        a++;
        b++;
    }
    return *a == *b;
}

/* One of each family, or every style of the one that is named. */
static int32_t each_font(uint64_t h, const wch *name, seen_t seen, int64_t with, int wide) {
    const dc_t *dc = gdi_dc(h);
    const wch *before = g_own;
    const int all = !name || !name[0];
    const gface_t *g;
    int32_t going = 1;

    if (!dc || !seen) {
        return 0;
    }
    if (all || alike(name, g_own)) {
        going = tell(dc, NULL, seen, with, wide);
    }
    for (uint32_t i = 0; going && (g = gf_face(i)) != NULL; i++) {
        if (all ? !alike(g->family, before) && !alike(g->family, g_own) : alike(g->family, name) && !alike(name, g_own)) {
            going = tell(dc, g, seen, with, wide);
        }
        before = g->family;
    }
    return going;
}

static int32_t each_font_a(uint64_t h, const char *name, seen_t seen, int64_t with) {
    wch w[32] = {0};

    for (uint32_t i = 0; name && i < 31u && name[i]; i++) {
        w[i] = vibeos_cp1252((uint8_t)name[i]);
    }
    return each_font(h, w, seen, with, 0);
}

int32_t EnumFontFamiliesExW(uint64_t h, const logfont_t *l, seen_t seen, int64_t with, uint32_t flags) { (void)flags; return each_font(h, l ? l->face : NULL, seen, with, 1); }
int32_t EnumFontFamiliesExA(uint64_t h, const void *l, seen_t seen, int64_t with, uint32_t flags) {
    (void)flags;
    return each_font_a(h, l ? (const char *)l + offsetof(logfont_t, face) : NULL, seen, with);
}
int32_t EnumFontFamiliesW(uint64_t h, const wch *name, seen_t seen, int64_t with) { return each_font(h, name, seen, with, 1); }
int32_t EnumFontFamiliesA(uint64_t h, const char *name, seen_t seen, int64_t with) { return each_font_a(h, name, seen, with); }
int32_t EnumFontsW(uint64_t h, const wch *name, seen_t seen, int64_t with) { return each_font(h, name, seen, with, 1); }
int32_t EnumFontsA(uint64_t h, const char *name, seen_t seen, int64_t with) { return each_font_a(h, name, seen, with); }

/* ---- a program's own -------------------------------------------------------------------------------- */

static volatile uint32_t g_memory = 0x80000000u;   /* what bytes of a program's are added as */

/* A file by its name, as the same one: what is added is found again by it. */
static uint32_t named(const wch *name) {
    uint32_t v = 2166136261u;

    for (; *name; name++) {
        const uint32_t c = *name == '/' ? '\\' : *name >= 'A' && *name <= 'Z' ? *name + 32u : *name;

        v = (v ^ c) * 16777619u;
    }
    return (v & 0x7FFFFFFFu) | 1u;
}

int32_t AddFontResourceExW(const wch *name, uint32_t flags, void *reserved) { (void)flags; (void)reserved; return name && name[0] ? (int32_t)gh_fonts(name, named(name)) : 0; }
BOOL32 RemoveFontResourceExW(const wch *name, uint32_t flags, void *reserved) { (void)flags; (void)reserved; return name && gf_remove(named(name)) != 0u; }
int32_t AddFontResourceW(const wch *name) { return AddFontResourceExW(name, 0, NULL); }
BOOL32 RemoveFontResourceW(const wch *name) { return RemoveFontResourceExW(name, 0, NULL); }

static wch *path_of(const char *name) {
    int32_t n = 0;

    while (name && n < 1024 && name[n]) {
        n++;
    }
    return name ? gdi_wide(name, n) : NULL;
}

int32_t AddFontResourceExA(const char *name, uint32_t flags, void *reserved) {
    wch *w = path_of(name);
    const int32_t n = w ? AddFontResourceExW(w, flags, reserved) : 0;

    ga_free(w);
    return n;
}
BOOL32 RemoveFontResourceExA(const char *name, uint32_t flags, void *reserved) {
    wch *w = path_of(name);
    const BOOL32 ok = w && RemoveFontResourceExW(w, flags, reserved);

    ga_free(w);
    return ok;
}
int32_t AddFontResourceA(const char *name) { return AddFontResourceExA(name, 0, NULL); }
BOOL32 RemoveFontResourceA(const char *name) { return RemoveFontResourceExA(name, 0, NULL); }

/* The program may free its bytes the moment this returns, so they are copied, and stay. */
uint64_t AddFontMemResourceEx(const uint8_t *b, uint32_t n, void *reserved, uint32_t *count) {
    uint8_t *own = b && n && n <= 64u << 20 ? ga_alloc(n) : NULL;
    uint32_t id, added = 0;

    (void)reserved;
    for (uint32_t i = 0; own && i < n; i++) {
        own[i] = b[i];
    }
    id = __sync_add_and_fetch(&g_memory, 1u);
    added = own ? gf_add(own, n, id) : 0u;
    if (added != 1u) {               /* no font, or one that was added before and is still held */
        ga_free(own);
    }
    if (count) {
        *count = added != 0u;
    }
    return added ? id : 0u;
}
BOOL32 RemoveFontMemResourceEx(uint64_t h) { return h > 0x80000000u && h <= 0xFFFFFFFFu && gf_remove((uint32_t)h) != 0u; }
