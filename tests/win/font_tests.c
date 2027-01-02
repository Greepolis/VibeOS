/* SPDX-License-Identifier: GPL-3.0-or-later */
/* gdi32's TrueType on the host (docs/abi/windows.md W9 step 5): a font made here, small enough
 * that what each character covers is known by heart, and the ones of the machine with their
 * bytes changed at random. That a real font is read right is scripts/dev/ttf-oracle.py's, which
 * asks FreeType. */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../user/win/gdi32/fonts.h"

typedef uint64_t H;
typedef uint32_t U;
typedef int32_t I;

static int g_fail, g_checks;
static U g_err, g_asked;

void *ga_alloc(size_t n) { return calloc(1, n); }
void ga_free(void *p) { free(p); }
void gh_error(uint32_t e) { g_err = e; }
int gh_copy_out(void *to, const void *from, uint32_t n) {
    memcpy(to, from, n);
    return 1;
}

#define CHECK(cond, ...)                                       \
    do {                                                       \
        g_checks++;                                            \
        if (!(cond)) {                                         \
            g_fail++;                                          \
            printf("FAIL %s:%d: ", __func__, __LINE__);        \
            printf(__VA_ARGS__);                               \
            printf("\n");                                      \
        }                                                      \
    } while (0)

typedef struct { I a; U b; I c; } abc_t;
typedef struct { U w, h; gpoint_t at; int16_t dx, dy; } glyphm_t;
H CreateFontA(I, I, I, I, I, U, U, U, U, U, U, U, U, const char *), CreateCompatibleDC(H), SelectObject(H, H), CreateDIBSection(H, const void *, U, void **, H, U), CreateBitmap(I, I, U, U, const void *);
BOOL32 DeleteObject(H), DeleteDC(H), TextOutW(H, I, I, const wch *, I), ExtTextOutW(H, I, I, U, const grect_t *, const wch *, U, const I *), GetTextMetricsW(H, void *), GetTextMetricsA(H, void *);
BOOL32 GetTextExtentPoint32W(H, const wch *, I, gpoint_t *), GetTextExtentPoint32A(H, const char *, I, gpoint_t *), GetCharWidth32W(H, U, U, I *), GetCharWidth32A(H, U, U, I *), GetCharABCWidthsW(H, U, U, abc_t *);
BOOL32 GetTextExtentExPointW(H, const wch *, I, I, I *, I *, gpoint_t *), GetTextExtentPointI(H, const wch *, I, gpoint_t *), TranslateCharsetInfo(const U *, U *, U), RemoveFontMemResourceEx(H), RemoveFontResourceA(const char *);
I SetBkMode(H, I), GetTextFaceA(H, I, char *), AddFontResourceA(const char *), EnumFontFamiliesExW(H, const logfont_t *, I (*)(const void *, const void *, U, int64_t), int64_t, U), GetTextCharsetInfo(H, U *, U);
I EnumFontFamiliesA(H, const char *, I (*)(const void *, const void *, U, int64_t), int64_t), GetBitmapBits(H, I, void *);
U SetTextColor(H, U), SetTextAlign(H, U), GetGlyphIndicesW(H, const wch *, I, wch *, U), GetGlyphOutlineW(H, U, U, glyphm_t *, U, void *, const void *), GetFontData(H, U, U, void *, U), GetOutlineTextMetricsW(H, U, void *);
H AddFontMemResourceEx(const void *, U, void *, U *);

/* ---- a font of six characters ------------------------------------------------------------------ */

/* An em is 1024 units, 800 above the line and 224 below, so at 16 pixels a pixel is 64 of them.
 *   A  a square of 512 from 128, on the line        B  A at half its size, at 256, 128
 *   C  four points off the line: round, 1024 wide   space, 256 wide    U+1D400  A again, 1024 wide */
typedef struct { uint8_t b[4096]; U n; } bytes_t;

static void p8(bytes_t *o, U v) { o->b[o->n++] = (uint8_t)v; }
static void p16(bytes_t *o, U v) { p8(o, v >> 8 & 255u), p8(o, v & 255u); }
static void p32(bytes_t *o, U v) { p16(o, v >> 16), p16(o, v & 0xFFFFu); }
static void zeros(bytes_t *o, U n) { while (n--) p8(o, 0); }
static void w16_(uint8_t *b, U v) { b[0] = (uint8_t)(v >> 8), b[1] = (uint8_t)v; }
static void w16(bytes_t *o, U at, U v) { o->b[at] = (uint8_t)(v >> 8), o->b[at + 1u] = (uint8_t)v; }

typedef struct { const char *family, *style; U weight; int italic, fixed, serif, wide_map; } about_t;

static void four(bytes_t *o, U on, I l, I b, I r, I t) {
    const I x[4] = {l, r - l, 0, l - r}, y[4] = {b, 0, t - b, 0};

    p16(o, 1), p16(o, (U)l & 0xFFFFu), p16(o, (U)b & 0xFFFFu), p16(o, (U)r & 0xFFFFu), p16(o, (U)t & 0xFFFFu);
    p16(o, 3), p16(o, 0);            /* one line of four points, and no instructions */
    p8(o, on | 8u), p8(o, 3);        /* the same flags three times more */
    for (int i = 0; i < 4; i++) p16(o, (U)x[i] & 0xFFFFu);
    for (int i = 0; i < 4; i++) p16(o, (U)y[i] & 0xFFFFu);
}

static U g_font_n;
static void table(bytes_t *f, U i, const char *tag, const bytes_t *t) {
    const U e = 12u + 16u * i, at = f->n;

    memcpy(f->b + e, tag, 4);
    memcpy(f->b + at, t->b, t->n);
    w16(f, e + 8u, at >> 16), w16(f, e + 10u, at & 0xFFFFu), w16(f, e + 12u, 0), w16(f, e + 14u, t->n);
    f->n += (t->n + 3u) & ~3u;
}

static uint8_t *make(const about_t *a) {
    static const U wide[6] = {1024, 768, 512, 1024, 256, 1024};
    bytes_t f = {0}, t[9] = {0};
    bytes_t *head = &t[0], *hhea = &t[1], *maxp = &t[2], *os2 = &t[3], *post = &t[4], *glyf = &t[5], *loca = &t[6], *hmtx = &t[7], *cmap = &t[8];
    static bytes_t name;
    const char *s[3] = {a->family, a->style, a->family};
    uint8_t *out;

    zeros(head, 18), p16(head, 1024), zeros(head, 16), p16(head, 0), p16(head, 0), p16(head, 1024), p16(head, 1024);
    p16(head, (U)a->italic * 2u), zeros(head, 8);
    p32(hhea, 0x10000), p16(hhea, 800), p16(hhea, (U)-224 & 0xFFFFu), p16(hhea, 100), p16(hhea, 1024), zeros(hhea, 22), p16(hhea, 6);
    p32(maxp, 0x10000), p16(maxp, 6), zeros(maxp, 26);
    p16(os2, 4), p16(os2, 512), p16(os2, a->weight), zeros(os2, 24), p16(os2, a->serif ? 0x200u : 0x800u), zeros(os2, 42), p16(os2, 800), p16(os2, 224), zeros(os2, 18);
    w16(os2, 64, 32), w16(os2, 66, 67);
    p32(post, 0x30000), zeros(post, 8), p32(post, (U)a->fixed), zeros(post, 16);
    p16(loca, 0), four(glyf, 1, 0, 0, 1024, 1024), p16(loca, glyf->n / 2u);
    four(glyf, 1, 128, 0, 640, 512), p16(loca, glyf->n / 2u);
    p16(glyf, 0xFFFF), zeros(glyf, 8), p16(glyf, 0x0Bu), p16(glyf, 1), p16(glyf, 256), p16(glyf, 128), p16(glyf, 0x2000), p16(loca, glyf->n / 2u);
    four(glyf, 0, 0, 0, 1024, 1024), p16(loca, glyf->n / 2u), p16(loca, glyf->n / 2u), p16(loca, glyf->n / 2u);
    for (int i = 0; i < 6; i++) p16(hmtx, a->fixed ? 512u : a->wide_map && i == 5 ? 896u : wide[i]), p16(hmtx, 0);
    if (a->wide_map) {
        p16(cmap, 0), p16(cmap, 1), p16(cmap, 3), p16(cmap, 10), p32(cmap, 12);
        p16(cmap, 12), p16(cmap, 0), p32(cmap, 52), p32(cmap, 0), p32(cmap, 3);
        p32(cmap, 0x20), p32(cmap, 0x20), p32(cmap, 4), p32(cmap, 0x41), p32(cmap, 0x43), p32(cmap, 1), p32(cmap, 0x1D400), p32(cmap, 0x1D400), p32(cmap, 5);
    } else {                         /* the space by what is added to it, and the letters by a list */
        p16(cmap, 0), p16(cmap, 1), p16(cmap, 3), p16(cmap, 1), p32(cmap, 12);
        p16(cmap, 4), p16(cmap, 46), p16(cmap, 0), p16(cmap, 6), zeros(cmap, 6);
        p16(cmap, 0x20), p16(cmap, 0x43), p16(cmap, 0xFFFF), p16(cmap, 0);
        p16(cmap, 0x20), p16(cmap, 0x41), p16(cmap, 0xFFFF);
        p16(cmap, 0x10000u + 4u - 0x20u), p16(cmap, 0), p16(cmap, 1);
        p16(cmap, 0), p16(cmap, 4), p16(cmap, 0), p16(cmap, 1), p16(cmap, 2), p16(cmap, 3);
    }
    name = (bytes_t){0};
    p16(&name, 0), p16(&name, 3), p16(&name, 6u + 36u);
    for (U i = 0, off = 0; i < 3u; i++) {
        const U n = 2u * (U)strlen(s[i]) + (i == 2u ? 2u + 2u * (U)strlen(a->style) : 0u);

        p16(&name, 3), p16(&name, 1), p16(&name, 0x409), p16(&name, i == 2u ? 4u : i + 1u), p16(&name, n), p16(&name, off);
        off += n;
    }
    for (U i = 0; i < 3u; i++) {
        for (const char *c = s[i]; *c; c++) p16(&name, (uint8_t)*c);
        if (i == 2u) {
            p16(&name, ' ');
            for (const char *c = a->style; *c; c++) p16(&name, (uint8_t)*c);
        }
    }
    p32(&f, 0x10000), p16(&f, 10), zeros(&f, 6 + 160);
    table(&f, 0, "head", head), table(&f, 1, "hhea", hhea), table(&f, 2, "maxp", maxp), table(&f, 3, "OS/2", os2), table(&f, 4, "post", post);
    table(&f, 5, "glyf", glyf), table(&f, 6, "loca", loca), table(&f, 7, "hmtx", hmtx), table(&f, 8, "cmap", cmap), table(&f, 9, "name", &name);
    g_font_n = f.n;
    out = malloc(f.n);               /* of its own size, so that a byte past it is caught */
    memcpy(out, f.b, f.n);
    return out;
}

static const about_t g_plain = {"Gia Sans", "Regular", 400, 0, 0, 0, 0};

/* ---- the reader ------------------------------------------------------------------------------------ */

static I at(const ttf_mask_t *m, I x, I up) {   /* `up` from the line, the row above it being 0 */
    const I c = x - m->left, r = m->top - 1 - up;

    return c >= 0 && c < m->w && r >= 0 && r < m->h ? m->px[r * m->w + c] : 0;
}

static void reader(void) {
    about_t other = g_plain;
    uint8_t *b = make(&g_plain);
    const U n = g_font_n;
    ttf_mask_t *m;
    uint16_t s[16];
    long sum = 0;
    ttf_t f;

    CHECK(ttf_open(&f, b, n) && f.em == 1024u && f.glyphs == 6u && f.win_ascent == 800 && f.win_descent == 224 && f.weight == 400u, "opened");
    CHECK(ttf_glyph(&f, 'A') == 1u && ttf_glyph(&f, 'C') == 3u && ttf_glyph(&f, ' ') == 4u, "characters");
    CHECK(!ttf_glyph(&f, '@') && !ttf_glyph(&f, '?') && !ttf_glyph(&f, 'D') && !ttf_glyph(&f, 0xFFFF) && !ttf_glyph(&f, 0x10041), "and none");
    CHECK(ttf_advance(&f, 1) == 768u && ttf_advance(&f, 99) == 1024u, "how far");
    CHECK(ttf_name(&f, 1, s, 16) == 8u && s[0] == 'G' && s[7] == 's' && !s[8] && ttf_name(&f, 4, s, 5) == 4u && !s[4], "its name");

    m = ttf_draw(&f, 1, 16, 16, 0);  /* two to ten, eight up */
    CHECK(m && m->left == 2 && m->top == 8 && m->w == 8 && m->h == 8 && at(m, 2, 0) == 255 && at(m, 9, 7) == 255, "a square");
    free(m);
    m = ttf_draw(&f, 1, 17, 17, 0);  /* 2.125 to 10.625, and 8.5 up */
    CHECK(m && m->left == 2 && m->w == 9 && at(m, 2, 3) == 224 && at(m, 10, 3) == 160 && at(m, 5, 8) == 128, "and its edges: %d %d %d", at(m, 2, 3), at(m, 10, 3), at(m, 5, 8));
    free(m);
    m = ttf_draw(&f, 2, 16, 16, 0);  /* five to nine, two to six up */
    CHECK(m && m->left == 5 && m->w == 4 && m->top == 6 && m->h == 4 && at(m, 5, 2) == 255, "one made of another: %d %d %d %d", m->left, m->w, m->top, m->h);
    free(m);
    m = ttf_draw(&f, 3, 32, 32, 0);
    for (I i = 0; m && i < m->w * m->h; i++) {
        sum += m->px[i];
    }
    CHECK(m && m->w == 32 && m->h == 32 && labs(sum - 255L * 1024 * 5 / 6) < 255L * 4, "a round one: %ld", sum);
    CHECK(at(m, 0, 0) == 0 && at(m, 16, 0) > 200 && at(m, 16, 16) == 255 && at(m, 31, 31) == 0, "and its corners");
    free(m);
    m = ttf_draw(&f, 1, 16, 16, 1);  /* its top goes to the right by a fifth of how high it is */
    CHECK(m && at(m, 2, 0) > 200 && at(m, 2, 7) == 0 && at(m, 11, 7) > 100 && at(m, 11, 0) == 0, "leaning");
    free(m);
    m = ttf_draw(&f, 4, 16, 16, 0);
    CHECK(m && !m->w && !m->h, "a space is no failure");
    free(m);
    CHECK(!ttf_draw(&f, 6, 16, 16, 0) && !ttf_draw(&f, 1, 0, 16, 0) && !ttf_draw(&f, 1, 16, 5000, 0), "what is none");
    for (U cut = 0; cut < n; cut += 7u) {
        uint8_t *part = malloc(cut ? cut : 1u);

        memcpy(part, b, cut);
        if (ttf_open(&f, part, cut)) {
            for (U g = 0; g < 6u; g++) {
                free(ttf_draw(&f, g, 16, 16, 0));
            }
        }
        free(part);
    }
    (void)ttf_open(&f, b, n);
    w16_(b + ttf_part(&f, 0x68656164u).at + 18, 512);
    CHECK(ttf_open(&f, b, n) && f.em == 512u && !ttf_draw(&f, 3, 4096, 4096, 0), "a picture has an end");
    b[0] = 'O', b[1] = 'T', b[2] = 'T', b[3] = 'O';
    CHECK(!ttf_open(&f, b, n), "another kind of outline");
    free(b);
    other.wide_map = 1;
    b = make(&other);
    CHECK(ttf_open(&f, b, g_font_n) && ttf_glyph(&f, 0x1D400) == 5u && ttf_glyph(&f, 'B') == 2u && !ttf_glyph(&f, 0x1D401) && !ttf_glyph(&f, 0x44), "the map of all Unicode");
    free(b);
}

/* One that is made of itself ends, and so does one of more parts than there is. */
static void round_and_round(void) {
    uint8_t *b = make(&g_plain);
    ttf_t f;
    U at_;

    CHECK(ttf_open(&f, b, g_font_n), "opened");
    at_ = f.glyf.at + 2u * ((U)b[f.loca.at + 4u] << 8 | b[f.loca.at + 5u]);
    b[at_ + 13u] = 2;
    CHECK(!ttf_draw(&f, 2, 16, 16, 0), "made of itself");
    b[at_ + 13u] = 1;
    b[at_ + 10u] |= 0u, b[at_ + 11u] |= 0x20u;   /* and there is more: what follows is no part */
    free(ttf_draw(&f, 2, 16, 16, 0));
    free(b);
}

static U g_seed;
static U next(void) { return g_seed = g_seed * 1664525u + 1013904223u, g_seed >> 8; }

/* Bytes changed at random: whatever it says, it ends, and the sanitizers see nothing. */
static void changed(const uint8_t *b, U n, U times) {
    uint8_t *c = malloc(n);

    for (U i = 0; i < times; i++) {
        ttf_t f;

        memcpy(c, b, n);
        for (U k = next() % 8u + 1u; k; k--) {
            const U most = next() % 3u ? n : n < 2048u ? n : 2048u;   /* where the tables are more often */

            c[next() % most] = (uint8_t)next();
        }
        if (ttf_open(&f, c, n)) {
            uint16_t s[32];

            (void)ttf_name(&f, 1, s, 32);
            for (U k = 0; k < 12u; k++) {
                const U g = k < 6u ? ttf_glyph(&f, 0x20u + next() % 400u) : next() % f.glyphs;

                (void)ttf_advance(&f, g);
                free(ttf_draw(&f, g, (I)(next() % 40u + 1u), (I)(next() % 40u + 1u), (int)(next() & 1u)));
            }
        }
    }
    free(c);
}

static void strangers(void) {
    static const char *const real[] = {"/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf", "/usr/share/fonts/truetype/liberation/LiberationSans-Regular.ttf"};
    uint8_t *b = make(&g_plain);
    U had = 0;

    changed(b, g_font_n, 6000);
    free(b);
    for (int i = 0; i < 2; i++) {
        FILE *in = fopen(real[i], "rb");
        size_t n;

        if (!in) {
            continue;
        }
        b = malloc(1u << 20);
        n = fread(b, 1, 1u << 20, in);
        fclose(in);
        changed(b, (U)n, 400);
        had++;
        free(b);
    }
    printf("font: seed %u, %u of the machine's fonts\n", 7u, had);
}

/* ---- as a program sees it ------------------------------------------------------------------------- */

static uint8_t *g_bytes[8];
static U g_sizes[8], g_have;
static const about_t g_set[] = {{"Gia Sans", "Regular", 400, 0, 0, 0, 0}, {"Gia Sans", "Bold", 700, 0, 0, 0, 0}, {"Gia Sans", "Italic", 400, 1, 0, 0, 0},
                                {"Gia Mono", "Regular", 400, 0, 1, 0, 0}, {"All", "Regular", 400, 0, 0, 1, 1}};

/* The machine's directories are looked through once, when a font that is not ours is first asked for. */
uint32_t gh_fonts(const wch *name, uint32_t from) {
    if (!name) {
        g_asked++;
        for (; g_have < 5u; g_have++) {
            g_bytes[g_have] = make(&g_set[g_have]);
            g_sizes[g_have] = g_font_n;
            (void)gf_add(g_bytes[g_have], g_font_n, from);
        }
        return 5;
    }
    if (name[0] == 'f') {
        static const about_t theirs = {"Theirs", "Regular", 400, 0, 0, 0, 0};
        static uint8_t *b;

        b = b ? b : make(&theirs);
        return gf_add(b, g_font_n, from) != 0u;
    }
    return 0;
}

static H g_dc, g_bmp;
static U *g_px;
#define W 64
#define HT 24
#define WHITE 0xFFFFFFu

static void clean(void) { memset(g_px, 0xFF, W * HT * 4); }
static U px(I x, I y) { return g_px[y * W + x] & WHITE; }

static H use(const char *face, I height, I weight, U italic, U pitch) {
    H f = CreateFontA(height, 0, 0, 0, weight, italic, 0, 0, 0, 0, 0, 0, pitch, face);

    DeleteObject(SelectObject(g_dc, f));
    return f;
}

static int named(const char *want) {
    char s[32];

    (void)GetTextFaceA(g_dc, 32, s);
    return !strcmp(s, want);
}

static void choosing(void) {
    uint8_t file[4096];
    I wide = 0;
    struct { I v[11]; wch first, last, missing, space; uint8_t b[5]; } m;

    CHECK(named("Spleen") && g_asked == 0u, "the system's own asks for no file");
    use("gia sans", 16, 400, 0, 0);
    CHECK(named("Gia Sans") && g_asked == 1u, "by its name, in any case");
    CHECK(GetTextMetricsW(g_dc, &m) && m.v[0] == 16 && m.v[1] == 13 && m.v[2] == 3 && m.v[3] == 0 && m.v[5] == 8 && m.v[6] == 16 && m.v[7] == 400 && m.first == 32 && m.last == 67 && m.b[3] == 0x27,
          "its measures: %d %d %d %d %d %d %d %d %x", m.v[0], m.v[1], m.v[2], m.v[3], m.v[5], m.v[6], m.v[7], m.last, m.b[3]);
    use("Gia Sans", 16, 700, 0, 0);
    CHECK(GetTextMetricsW(g_dc, &m) && m.v[7] == 700 && m.v[5] == 8, "its bold is a file of its own");
    use("Gia Sans", 16, 400, 1, 0);
    CHECK(GetTextMetricsW(g_dc, &m) && m.b[0] && GetFontData(g_dc, 0, 0, file, sizeof(file)) == g_sizes[2] && !memcmp(file, g_bytes[2], g_sizes[2]), "and its italic");
    use("Gia Sans Bold", 16, 400, 0, 0);
    CHECK(GetTextMetricsW(g_dc, &m) && named("Gia Sans"), "by its whole name");
    use("Gia Mono", 16, 400, 0, 0);
    CHECK(GetTextMetricsW(g_dc, &m) && m.b[3] == 0x36, "one width: %x", m.b[3]);
    use("Gia Mono", 16, 700, 0, 0);
    CHECK(GetTextMetricsW(g_dc, &m) && m.v[7] == 700 && m.v[5] == 9 && GetCharWidth32W(g_dc, 'A', 'A', &wide) && wide == 9, "a bold made here is a little wider");
    use("Courier New", 16, 400, 0, 0);
    CHECK(named("Gia Mono"), "who is not here has one of its kind");
    use("No such", 16, 400, 0, 0x31);
    CHECK(named("Gia Mono"), "by the pitch where the name says nothing");
    use("No such", 16, 400, 0, 0);
    CHECK(named("All") || named("Gia Sans"), "or any");
    use("Fixedsys", 16, 400, 0, 0);
    CHECK(named("Spleen"), "the system's own by its old names");
    CHECK(g_asked == 1u, "looked for once");
}

static void writing(void) {
    static const wch word[] = {'A', ' ', 'B'}, pair[] = {0xD835, 0xDC00, 'A'}, strange[] = {'A', 0x1D4};
    I w[3], ends[3], fit;
    gpoint_t size;
    abc_t abc;
    U n;

    use("Gia Sans", -16, 400, 0, 0);
    CHECK(GetCharWidth32W(g_dc, 'A', 'C', w) && w[0] == 12 && w[1] == 8 && w[2] == 16 && GetCharWidth32A(g_dc, 'A', 'A', w) && w[0] == 12, "each its own width");
    CHECK(GetTextExtentPoint32W(g_dc, word, 3, &size) && size.x == 24 && size.y == 16 && GetTextExtentPoint32A(g_dc, "A B", 3, &size) && size.x == 24, "how long");
    CHECK(GetTextExtentExPointW(g_dc, word, 3, 17, &fit, ends, &size) && fit == 2 && ends[0] == 12 && ends[1] == 16 && size.x == 24, "and what fits");
    CHECK(GetCharABCWidthsW(g_dc, 'A', 'A', &abc) && abc.a == 2 && abc.b == 8 && abc.c == 2, "ink and room: %d %u %d", abc.a, abc.b, abc.c);
    clean();
    SetBkMode(g_dc, 1);
    SetTextColor(g_dc, 0x0000FFu);   /* red */
    CHECK(TextOutW(g_dc, 4, 2, word, 3), "written");
    CHECK(px(6, 14) == 0xFF0000u && px(13, 7) == 0xFF0000u && px(5, 14) == WHITE && px(14, 14) == WHITE && px(6, 15) == WHITE && px(6, 6) == WHITE, "the square stands on the line");
    CHECK(px(4 + 16 + 5, 12) == 0xFF0000u && px(4 + 16 + 4, 12) == WHITE && px(4 + 16 + 5, 13) == WHITE, "and the next where it belongs");
    clean();
    CHECK(ExtTextOutW(g_dc, 4, 2, 0x10u, NULL, (const wch[]){1}, 1, NULL) && px(6, 14) == 0xFF0000u && GetTextExtentPointI(g_dc, (const wch[]){3}, 1, &size) && size.x == 16, "by its glyph");

    use("Gia Sans", -17, 400, 0, 0);
    clean();
    (void)TextOutW(g_dc, 4, 2, word, 1);
    n = px(4 + 2, 10);               /* 224 of 255 covered */
    CHECK((n >> 16) == 255u && (n & 255u) == 31u && (n >> 8 & 255u) == 31u, "an edge is mixed with what is there: %06x", n);
    DeleteObject(SelectObject(g_dc, CreateFontA(-17, 0, 0, 0, 400, 0, 0, 0, 0, 0, 0, 3, 0, "Gia Sans")));
    clean();
    (void)TextOutW(g_dc, 4, 2, word, 1);
    CHECK(px(6, 10) == 0xFF0000u && px(4 + 1, 10) == WHITE, "or not, where a program wants none of it");

    use("Gia Sans", -16, 400, 0, 0);
    CHECK(GetTextExtentPoint32W(g_dc, pair, 3, &size) && size.x == 14 + 12, "a pair is one character, of a font that has it: %d", size.x);
    clean();
    (void)TextOutW(g_dc, 0, 2, pair, 2);
    CHECK(px(2, 14) == WHITE, "its glyph is empty here");
    CHECK(GetTextExtentPoint32W(g_dc, strange, 2, &size) && size.x == 12 + 16, "one that nobody has is a box");
    CHECK(GetTextExtentPoint32W(g_dc, pair, 1, &size), "half a pair");
    for (int i = 0; i < 3; i++) {    /* out of the picture, each way */
        clean();
        CHECK(TextOutW(g_dc, i ? 60 : -6, i == 2 ? 20 : -5, word, 3), "cut");
        CHECK(!i || (px(0, 3) == WHITE && px(0, 4) == WHITE && px(0, 6) == WHITE), "and not in the next row");
    }
    clean();
    (void)ExtTextOutW(g_dc, 4, 2, 4u, &(grect_t){0, 0, 10, 24}, word, 1, NULL);
    CHECK(px(9, 14) == 0xFF0000u && px(10, 14) == WHITE, "and no further than it may");
    SetTextAlign(g_dc, 24u | 6u);
    clean();
    (void)TextOutW(g_dc, 32, 20, word, 1);
    CHECK(px(28, 19) == 0xFF0000u && px(27, 19) == WHITE && px(28, 20) == WHITE, "by the line and the middle");
    SetTextAlign(g_dc, 0);
    DeleteObject(SelectObject(g_dc, CreateFontA(-16, 0, 0, 0, 400, 0, 1, 0, 0, 0, 0, 0, 0, "Gia Sans")));
    clean();
    (void)TextOutW(g_dc, 4, 2, word, 2);
    CHECK(px(4, 16) == 0xFF0000u && px(19, 16) == 0xFF0000u && px(20, 16) == WHITE, "a line under it, of one pixel");
}

/* Of every size, twice: pictures are kept by a number that several of them have. */
static void kept(void) {
    static U room[256 * 256];
    const logfont_t l = {.face = {'G', 'i', 'a', ' ', 'S', 'a', 'n', 's'}};
    grgn_t all = {0};
    gsurf_t s;
    U wrong = 0;

    CHECK(gs_init(&s, room, 256, 256, 1024, 32) && gr_rect(&all, (grect_t){0, 0, 256, 256}), "a place to draw");
    for (I h = 8; h < 250; h++) {
        for (U c = 'A'; c <= 'C'; c++) {
            greal_t r;
            ttf_mask_t *m;

            (void)gf_real(&r, &l, -h, 0);
            m = gf_picture(&r, c);
            memset(room, 0, sizeof(room));
            gf_put(&r, &s, &all, -m->left, m->top, c, 0xFFFFFFu);
            for (I i = 0; i < 8; i++) {  /* down the middle, and its last pixel */
                const I x = m->w / 2, y = i * (m->h - 1) / 7;

                wrong += (room[y * 256 + x] & 255u) != m->px[y * m->w + x];
            }
            wrong += (room[(m->h / 2) * 256 + m->w - 1] & 255u) != m->px[(m->h / 2) * m->w + m->w - 1] || room[(m->h / 2) * 256 + m->w];
            free(m);
        }
    }
    CHECK(!wrong, "%u pixels are another picture's", wrong);
    gr_free(&all);
}

static void one_bit(void) {
    H dc = CreateCompatibleDC(0), b = CreateBitmap(16, 16, 1, 1, NULL), f = CreateFontA(-16, 0, 0, 0, 400, 0, 0, 0, 0, 0, 0, 0, 0, "Gia Sans");
    uint8_t row[32];

    SelectObject(dc, b);
    SelectObject(dc, f);
    SetBkMode(dc, 1);
    SetTextColor(dc, 0xFFFFFFu);
    (void)TextOutW(dc, 0, 0, (const wch[]){'A'}, 1);
    CHECK(GetBitmapBits(b, 32, row) == 32 && row[2 * 12] == 0x3Fu && row[2 * 12 + 1] == 0xC0u && !row[0], "in one bit: %02x %02x", row[24], row[25]);
    DeleteDC(dc);
    DeleteObject(b);
    DeleteObject(f);
}

static void looking(void) {
    static const int32_t as_it_is[2] = {0x10000, 0x10000};
    uint8_t to[256], file[64];
    struct { U size; uint8_t m[60], rest[168]; } o;
    U big[128];
    wch g[3];
    glyphm_t gm;

    use("Gia Sans", -16, 400, 0, 0);
    CHECK(GetGlyphIndicesW(g_dc, (const wch[]){'A', '@', 'C'}, 3, g, 1) == 3u && g[0] == 1 && g[1] == 0xFFFF && g[2] == 3, "which glyphs");
    CHECK(GetGlyphOutlineW(g_dc, 'A', 0, &gm, 0, NULL, as_it_is) == 0u && gm.w == 8u && gm.h == 8u && gm.at.x == 2 && gm.at.y == 8 && gm.dx == 12 && sizeof(gm) == 20, "one's measures");
    CHECK(GetGlyphOutlineW(g_dc, 'A', 1, &gm, 0, NULL, as_it_is) == 32u && GetGlyphOutlineW(g_dc, 'A', 1, &gm, 256, to, as_it_is) == 32u && to[0] == 0xFF && !to[1] && to[28] == 0xFF, "in bits");
    CHECK(GetGlyphOutlineW(g_dc, 'A', 6, &gm, 256, to, as_it_is) == 64u && to[0] == 64 && GetGlyphOutlineW(g_dc, 1, 0x84, &gm, 256, to, as_it_is) == 64u && to[0] == 4, "in grays");
    CHECK(GetGlyphOutlineW(g_dc, 'A', 2, &gm, 256, to, as_it_is) == ~0u && GetGlyphOutlineW(g_dc, 'A', 1, &gm, 31, to, as_it_is) == ~0u, "and not in lines, nor without room");
    CHECK(GetFontData(g_dc, 0, 0, NULL, 0) == g_sizes[0] && GetFontData(g_dc, 0, 0, file, 64) == 64u && !memcmp(file, g_bytes[0], 64), "its file");
    CHECK(GetFontData(g_dc, 0x64616568u /* head */, 18, file, 2) == 2u && file[0] == 4 && GetFontData(g_dc, 0x21212121u, 0, NULL, 0) == ~0u, "a table of it");
    big[0] = GetOutlineTextMetricsW(g_dc, 0, NULL);
    CHECK(sizeof(o) == 232 && big[0] == 232u + 2u * (9u + 17u + 8u + 17u), "the outline's measures: %u", big[0]);
    CHECK(GetOutlineTextMetricsW(g_dc, sizeof(big), big) == 232u + 102u && big[24] == 1024u && ((uint64_t *)big)[25] == 232u && ((wch *)big)[116] == 'G' && big[36] == 2u, "with its names behind it");
    use("Spleen", 16, 400, 0, 0);
    CHECK(!GetOutlineTextMetricsW(g_dc, 0, NULL) && GetFontData(g_dc, 0, 0, NULL, 0) == ~0u, "a font of pixels has none");
}

static U g_seen, g_true;
static char g_names[256];
static U g_names_n;
static I seen(const void *font, const void *metrics, U type, int64_t with) {
    const logfont_t *l = font;

    (void)metrics;
    g_seen++;
    g_true += type == 4u;
    for (U i = 0, end = 0; !end && with == 1 && g_names_n + 1u < sizeof(g_names); i++) {
        end = !l->face[i];
        g_names[g_names_n++] = end ? ',' : (char)l->face[i];
    }
    return with != 2;
}

static void enumerating(void) {
    logfont_t l = {.charset = 1};

    (void)EnumFontFamiliesExW(g_dc, &l, seen, 1, 0);
    CHECK(!strcmp(g_names, "Spleen,All,Gia Mono,Gia Sans,") && g_true == 3u, "one of each: %s", g_names);
    g_seen = 0;
    CHECK(EnumFontFamiliesA(g_dc, "GIA SANS", seen, 0) == 1 && g_seen == 3u, "every style of one: %u", g_seen);
    g_seen = 0;
    CHECK(EnumFontFamiliesA(g_dc, NULL, seen, 2) == 0 && g_seen == 1u, "until it is told to stop");
}

static void of_its_own(void) {
    static const about_t mine = {"Mine", "Regular", 400, 0, 0, 0, 0};
    uint8_t *b = make(&mine);
    const U n = g_font_n;
    U count = 0, cs[8];
    H h = AddFontMemResourceEx(b, n, NULL, &count);

    CHECK(h && count == 1u, "added");
    memset(b, 0, n);                 /* the program's own, and done with */
    use("Mine", -16, 400, 0, 0);
    CHECK(named("Mine") && TextOutW(g_dc, 0, 0, (const wch[]){'A'}, 1), "and used");
    CHECK(RemoveFontMemResourceEx(h) && !RemoveFontMemResourceEx(h), "removed, once");
    CHECK(!named("Mine"), "it is not chosen any more");
    free(b);
    b = make(&mine);
    for (int i = 0; i < 1200; i++) {
        h = AddFontMemResourceEx(b, n, NULL, &count);
        if (!h || !RemoveFontMemResourceEx(h)) {
            CHECK(0, "the %dth time", i);
            break;
        }
    }
    b[0] = 'X';
    CHECK(!AddFontMemResourceEx(b, n, NULL, &count) && !count, "not a font");
    free(b);
    CHECK(AddFontResourceA("fonts/x.ttf") == 1 && !AddFontResourceA("none.ttf"), "a file");
    use("Theirs", 16, 400, 0, 0);
    CHECK(named("Theirs") && RemoveFontResourceA("FONTS\\X.ttf") && !named("Theirs") && !RemoveFontResourceA("fonts/x.ttf"), "and gone by the same name");
    CHECK(TranslateCharsetInfo((const U *)(uintptr_t)204u, cs, 1) && cs[1] == 1251u && cs[6] == 4u && !TranslateCharsetInfo((const U *)(uintptr_t)7u, cs, 1), "sets of characters");
}

int main(void) {
    struct { U size; I w, h; uint16_t planes, bpp; U rest[6]; } i = {40, W, -HT, 1, 32, {0}};
    void *bits = NULL;

    setvbuf(stdout, NULL, _IONBF, 0);
    g_seed = 7;
    gdi_start();
    reader();
    round_and_round();
    strangers();
    g_dc = CreateCompatibleDC(0);
    g_bmp = CreateDIBSection(g_dc, &i, 0, &bits, 0, 0);
    g_px = bits;
    SelectObject(g_dc, g_bmp);
    choosing();
    writing();
    kept();
    one_bit();
    looking();
    enumerating();
    of_its_own();
    DeleteDC(g_dc);
    DeleteObject(g_bmp);
    printf("font: %d checks, %d failed\n", g_checks, g_fail);
    return g_fail != 0;
}
