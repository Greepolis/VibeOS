/* SPDX-License-Identifier: GPL-3.0-or-later */
/* gdi32 as a program sees it, on the host (docs/abi/windows.md W9 step 2): every file of the
 * DLL but machine.c, which is answered here. What is expected is what Windows documents and
 * does; that the pixels themselves are right is raster_tests.c's. */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../user/win/gdi32/gdi.h"

typedef uint64_t H;
typedef uint32_t U;
typedef int32_t I;

static int g_fail, g_checks, g_left = -1;
static long g_blocks;
static U g_err;

void *ga_alloc(size_t n) {
    if (g_left == 0) {
        return NULL;
    }
    g_left -= g_left > 0;
    g_blocks++;
    return calloc(1, n);
}
void ga_free(void *p) {
    g_blocks -= p != NULL;
    free(p);
}
uint32_t gh_fonts(const uint16_t *name, uint32_t from) { (void)name; (void)from; return 0; }
void gh_error(uint32_t e) { g_err = e; }
int gh_copy_out(void *to, const void *from, uint32_t n) {
    if ((uintptr_t)to < 65536u) {
        return 0;
    }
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

H GetStockObject(I), CreateSolidBrush(U), CreateHatchBrush(I, U), CreatePatternBrush(H), CreatePen(I, I, U), CreateBitmap(I, I, U, U, const void *);
H CreateCompatibleDC(H), CreateCompatibleBitmap(H, I, I), CreateDCA(const char *, const char *, const char *, const void *), SelectObject(H, H);
H GetCurrentObject(H, U), CreateRectRgn(I, I, I, I), CreateEllipticRgn(I, I, I, I), CreatePolygonRgn(const gpoint_t *, I, I), ExtCreateRegion(const void *, U, const void *);
H CreateDIBSection(H, const void *, U, void **, H, U), CreateDIBitmap(H, const void *, U, const void *, const void *, U), CreateDIBPatternBrushPt(const void *, U);
H CreateFontIndirectW(const logfont_t *), CreateFontA(I, I, I, I, I, U, U, U, U, U, U, U, U, const char *), CreateBrushIndirect(const logbrush_t *);
BOOL32 DeleteObject(H), DeleteDC(H), RestoreDC(H, I), LPtoDP(H, gpoint_t *, I), DPtoLP(H, gpoint_t *, I), EqualRgn(H, H), PtInRegion(H, I, I), RectInRegion(H, const grect_t *);
BOOL32 SetWindowOrgEx(H, I, I, gpoint_t *), SetWindowExtEx(H, I, I, gpoint_t *), SetViewportOrgEx(H, I, I, gpoint_t *), SetViewportExtEx(H, I, I, gpoint_t *);
BOOL32 GetWindowExtEx(H, gpoint_t *), GetViewportExtEx(H, gpoint_t *), OffsetViewportOrgEx(H, I, I, gpoint_t *), ScaleWindowExtEx(H, I, I, I, I, gpoint_t *);
BOOL32 PtVisible(H, I, I), RectVisible(H, const grect_t *), MoveToEx(H, I, I, gpoint_t *), LineTo(H, I, I), GetCurrentPositionEx(H, gpoint_t *);
BOOL32 Polyline(H, const gpoint_t *, I), PolylineTo(H, const gpoint_t *, U), Polygon(H, const gpoint_t *, I), Rectangle(H, I, I, I, I), Ellipse(H, I, I, I, I), RoundRect(H, I, I, I, I, I, I);
BOOL32 FillRgn(H, H, H), FrameRgn(H, H, H, I, I), InvertRgn(H, H), PaintRgn(H, H), SetPixelV(H, I, I, U), PatBlt(H, I, I, I, I, U);
BOOL32 BitBlt(H, I, I, I, I, H, I, I, U), StretchBlt(H, I, I, I, I, H, I, I, I, I, U), SetBrushOrgEx(H, I, I, gpoint_t *);
BOOL32 TextOutA(H, I, I, const char *, I), TextOutW(H, I, I, const wch *, I), ExtTextOutW(H, I, I, U, const grect_t *, const wch *, U, const I *);
BOOL32 GetTextExtentPoint32A(H, const char *, I, gpoint_t *), GetTextExtentExPointW(H, const wch *, I, I, I *, I *, gpoint_t *), GetTextMetricsA(H, void *), GetTextMetricsW(H, void *);
I SaveDC(H), SetMapMode(H, I), GetMapMode(H), CombineRgn(H, H, H, I), OffsetRgn(H, I, I), GetRgnBox(H, grect_t *), ExtSelectClipRgn(H, H, I), SelectClipRgn(H, H), IntersectClipRect(H, I, I, I, I);
I ExcludeClipRect(H, I, I, I, I), OffsetClipRgn(H, I, I), GetClipRgn(H, H), GetClipBox(H, grect_t *), SetROP2(H, I), SetBkMode(H, I), SetPolyFillMode(H, I), GetDeviceCaps(H, I);
I GetObjectW(H, I, void *), GetObjectA(H, I, void *), GetBitmapBits(H, I, void *), SetBitmapBits(H, U, const void *), GetTextFaceA(H, I, char *), SetTextCharacterExtra(H, I);
I GetDIBits(H, H, U, U, void *, void *, U), SetDIBits(H, H, U, U, const void *, const void *, U), StretchDIBits(H, I, I, I, I, I, I, I, I, const void *, const void *, U, U);
I SetDIBitsToDevice(H, I, I, U, U, I, I, U, U, const void *, const void *, U);
U SetPixel(H, I, I, U), GetPixel(H, I, I), SetBkColor(H, U), SetTextColor(H, U), SetTextAlign(H, U), GetObjectType(H), GetRegionData(H, U, void *), SetDCBrushColor(H, U), SetDCPenColor(H, U);
U GetDIBColorTable(H, U, U, void *), SetDIBColorTable(H, U, U, const void *);

#define RED   0x0000FFu
#define GREEN 0x00FF00u
#define BLUE  0xFF0000u
#define WHITE 0xFFFFFFu
#define SRCCOPY 0x00CC0020u
#define PATCOPY 0x00F00021u
#define DSTINVERT 0x00550009u
#define BLACKNESS 0x00000042u
#define WHITENESS 0x00FF0062u
#define W 64
#define HT 48

static H g_dc, g_bmp, g_old;

static void open_dc(void) {
    H screen = CreateDCA("DISPLAY", NULL, NULL, NULL);

    g_dc = CreateCompatibleDC(screen);
    g_bmp = CreateCompatibleBitmap(screen, W, HT);
    g_old = SelectObject(g_dc, g_bmp);
    DeleteDC(screen);
    PatBlt(g_dc, 0, 0, W, HT, WHITENESS);
}
static void close_dc(void) {
    CHECK(SelectObject(g_dc, g_old) == g_bmp && DeleteDC(g_dc) && DeleteObject(g_bmp), "closed");
}
static void clean(void) { PatBlt(g_dc, 0, 0, W, HT, WHITENESS); }
static U count(U colour) {
    U n = 0;

    for (I y = 0; y < HT; y++) {
        for (I x = 0; x < W; x++) {
            n += GetPixel(g_dc, x, y) == colour;
        }
    }
    return n;
}

static void objects(void) {
    H pen = CreatePen(0, 1, RED), old, font, null = 0;
    logfont_t lf = {.height = -20, .weight = 700, .face = {'X', 0xE0}};
    uint8_t out[104];
    bitmap_t bm;
    U gone;

    open_dc();
    CHECK(GetObjectType(g_dc) == OBJ_MEMDC && GetObjectType(g_bmp) == OBJ_BITMAP && GetObjectType(0) == 0, "what they are");
    CHECK(GetObjectW(g_bmp, sizeof(bm), &bm) == 32 && bm.width == W && bm.bpp == 32 && bm.width_bytes == W * 4 && !bm.bits, "a bitmap as the screen is");
    CHECK(!DeleteObject(g_bmp), "not while it is selected");
    old = SelectObject(g_dc, pen);
    CHECK(old == GetStockObject(BLACK_PEN) && GetCurrentObject(g_dc, OBJ_PEN) == pen, "a pen");
    CHECK(DeleteObject(pen) && LineTo(g_dc, 5, 5) && count(WHITE) == W * HT, "a pen that is gone draws nothing");
    SelectObject(g_dc, old);
    CHECK(SelectObject(g_dc, null) == 0, "nothing to select");
    font = CreateFontIndirectW(&lf);
    CHECK(GetObjectW(font, 92, out) == 92 && GetObjectA(font, 60, out) == 60 && out[28] == 'X' && out[29] == 0xE0, "a font, both ways");
    CHECK(GetObjectW(font, 92, (void *)16) == 0 && g_err == ERROR_NOACCESS, "nowhere to put it");
    CHECK(SelectObject(g_dc, font) == GetStockObject(SYSTEM_FONT) && DeleteObject(font), "a font selected");
    gone = (U)CreateSolidBrush(1);
    DeleteObject(gone);
    CHECK(CreateSolidBrush(2) != gone && !GetObjectType(gone), "a handle is not used again at once");
    DeleteObject(CreateBrushIndirect(&(logbrush_t){BS_PATTERN, 0, g_bmp}));
    CHECK(!CreateBrushIndirect(&(logbrush_t){77, 0, 0}) && !CreatePatternBrush(pen), "no such brush");
    close_dc();
}

static void states(void) {
    gpoint_t p = {0, 0};
    H r = CreateRectRgn(0, 0, 1, 1), brush = CreateSolidBrush(RED), white;
    grect_t box;

    open_dc();
    white = SelectObject(g_dc, brush);
    CHECK(SaveDC(g_dc) == 1 && SetTextColor(g_dc, GREEN) == 0u && IntersectClipRect(g_dc, 2, 3, 10, 11) == 2, "one state");
    MoveToEx(g_dc, 7, 8, NULL);
    CHECK(SaveDC(g_dc) == 2 && SelectClipRgn(g_dc, 0) == 2 && SaveDC(g_dc) == 3, "over another");
    SelectObject(g_dc, white);
    CHECK(RestoreDC(g_dc, -2) && SetTextColor(g_dc, 5) == GREEN && GetClipBox(g_dc, &box) == 2 && box.l == 2 && box.b == 11, "two back");
    CHECK(GetCurrentPositionEx(g_dc, &p) && p.x == 7 && SaveDC(g_dc) == 2, "and counted from there");
    CHECK(!RestoreDC(g_dc, 3) && !RestoreDC(g_dc, 0) && !RestoreDC(g_dc, -3), "no such state");
    CHECK(RestoreDC(g_dc, 1) && SetTextColor(g_dc, 0) == 0u && GetClipRgn(g_dc, r) == 0 && GetCurrentObject(g_dc, OBJ_BRUSH) == brush, "the first");
    SaveDC(g_dc);                    /* and one is left behind for DeleteDC */
    SelectObject(g_dc, white);
    CHECK(DeleteObject(r) && DeleteObject(brush), "done");
    close_dc();
}

static void coordinates(void) {
    gpoint_t p[2] = {{100, 100}, {-3, 7}}, e;

    open_dc();
    CHECK(GetMapMode(g_dc) == 1 && SetMapMode(g_dc, 9) == 0 && SetMapMode(g_dc, 2) == 1, "tenths of a millimetre");
    LPtoDP(g_dc, p, 1);
    CHECK(p[0].x == 38 && p[0].y == -38, "ten millimetres at 96 to the inch: %d %d", p[0].x, p[0].y);
    CHECK(SetWindowExtEx(g_dc, 5, 5, NULL) && GetWindowExtEx(g_dc, &e) && e.x == 2710, "keeps its scale");
    SetMapMode(g_dc, 8);
    CHECK(!SetWindowExtEx(g_dc, 0, 5, NULL) && SetWindowExtEx(g_dc, 10, 10, NULL) && SetViewportExtEx(g_dc, 30, -20, &e) && e.x == 1024, "its own scale");
    SetWindowOrgEx(g_dc, 1, 1, NULL);
    SetViewportOrgEx(g_dc, 5, 40, NULL);
    p[0] = (gpoint_t){3, 3};
    LPtoDP(g_dc, p, 2);
    CHECK(p[0].x == 11 && p[0].y == 36 && p[1].x == -7 && p[1].y == 28, "there: %d %d %d %d", p[0].x, p[0].y, p[1].x, p[1].y);
    DPtoLP(g_dc, p, 2);
    CHECK(p[0].x == 3 && p[0].y == 3 && p[1].x == -3 && p[1].y == 7, "and back");
    CHECK(OffsetViewportOrgEx(g_dc, 2, 3, &e) && e.x == 5 && ScaleWindowExtEx(g_dc, 3, 2, 1, 2, &e) && GetWindowExtEx(g_dc, &e) && e.x == 15 && e.y == 5, "moved and scaled");
    SetMapMode(g_dc, 7);
    SetWindowExtEx(g_dc, 100, 100, NULL);
    SetViewportExtEx(g_dc, 400, 300, NULL);
    CHECK(GetViewportExtEx(g_dc, &e) && e.x == 300 && e.y == 300, "as long one way as the other: %d %d", e.x, e.y);
    SetMapMode(g_dc, 1);
    CHECK(GetWindowExtEx(g_dc, &e) && e.x == 1, "pixels again");

    SetWindowOrgEx(g_dc, 0, 0, NULL);
    SetViewportOrgEx(g_dc, 0, 0, NULL);
    SetMapMode(g_dc, 8);
    SetWindowExtEx(g_dc, 1, 1, NULL);
    SetViewportExtEx(g_dc, 2, 3, NULL);
    PatBlt(g_dc, 2, 2, 4, 5, BLACKNESS);
    CHECK(GetPixel(g_dc, 2, 2) == 0 && GetPixel(g_dc, 1, 2) == WHITE && GetPixel(g_dc, 6, 2) == WHITE, "read by its own units");
    SetMapMode(g_dc, 1);
    CHECK(count(0) == 8 * 15 && GetPixel(g_dc, 4, 6) == 0 && GetPixel(g_dc, 11, 20) == 0 && GetPixel(g_dc, 12, 20) == WHITE, "filled by them: %u", count(0));
    close_dc();
}

static void regions(void) {
    H a = CreateRectRgn(10, 10, 0, 0), b = CreateRectRgn(5, 5, 15, 15), c = CreateRectRgn(0, 0, 0, 0), e, p;
    const gpoint_t tri[3] = {{0, 0}, {20, 0}, {0, 20}};
    struct { U size, type, count, bytes; grect_t box, r[8]; } d;
    grect_t box;

    CHECK(CombineRgn(c, a, b, GR_AND) == 2 && GetRgnBox(c, &box) == 2 && box.l == 5 && box.b == 10, "where both are");
    CHECK(CombineRgn(c, a, b, GR_OR) == 3 && PtInRegion(c, 0, 0) && !PtInRegion(c, 12, 2) && PtInRegion(c, 14, 14), "where either is");
    CHECK(CombineRgn(c, a, a, GR_XOR) == 1 && GetRgnBox(c, &box) == 1 && box.r == 0, "nowhere");
    CHECK(CombineRgn(c, b, 0, 5) == 2 && EqualRgn(c, b) == 1 && EqualRgn(c, a) == 0 && EqualRgn(c, 0) == -1, "a copy");
    CHECK(CombineRgn(c, c, a, GR_DIFF) == 3 && CombineRgn(c, 1, a, GR_OR) == 0 && g_err == ERROR_INVALID_HANDLE, "one taken out");
    CHECK(OffsetRgn(c, 100, 0) == 3 && RectInRegion(c, &(grect_t){90, 10, 111, 12}) && !RectInRegion(c, &(grect_t){90, 0, 109, 10}), "moved");
    CHECK(GetRegionData(c, 0, NULL) == 32 + 2 * 16 && GetRegionData(c, 63, &d) == 0 && GetRegionData(c, sizeof(d), &d) == 64 && d.count == 2 && d.box.l == 105, "as numbers");
    e = ExtCreateRegion(NULL, 64, &d);
    CHECK(e && EqualRgn(e, c) == 1 && !ExtCreateRegion(NULL, 50, &d), "and made of them");
    DeleteObject(e);
    d.count = 0x10000000u;
    CHECK(!ExtCreateRegion(NULL, 64, &d), "not of more than there are");
    p = CreatePolygonRgn(tri, 3, 1);
    CHECK(PtInRegion(p, 0, 18) && PtInRegion(p, 9, 9) && !PtInRegion(p, 11, 9) && !CreatePolygonRgn(tri, 1, 1), "a triangle");
    e = CreateEllipticRgn(0, 0, 20, 10);
    CHECK(!PtInRegion(e, 0, 0) && PtInRegion(e, 10, 0) && PtInRegion(e, 0, 5) && !PtInRegion(e, 20, 5), "an ellipse");
    CHECK(DeleteObject(a) && DeleteObject(b) && DeleteObject(c) && DeleteObject(e) && DeleteObject(p), "gone");

    open_dc();
    a = CreateRectRgn(10, 10, 30, 30);
    b = CreateRectRgn(0, 0, 0, 0);
    CHECK(SelectClipRgn(g_dc, a) == 2 && GetClipRgn(g_dc, b) == 1 && EqualRgn(a, b) == 1, "a copy is what clips");
    DeleteObject(a);
    CHECK(ExcludeClipRect(g_dc, 15, 15, 25, 25) == 3 && PtVisible(g_dc, 10, 10) && !PtVisible(g_dc, 20, 20) && !PtVisible(g_dc, 9, 10), "with a hole");
    CHECK(!RectVisible(g_dc, &(grect_t){16, 16, 20, 20}) && RectVisible(g_dc, &(grect_t){16, 16, 26, 20}), "seen in part");
    PatBlt(g_dc, 0, 0, W, HT, BLACKNESS);
    CHECK(count(0) == 400 - 100 && SetPixel(g_dc, 20, 20, RED) == CLR_INVALID && GetPixel(g_dc, 20, 20) == CLR_INVALID, "only there: %u", count(0));
    CHECK(OffsetClipRgn(g_dc, 1000, 0) == 3 && GetClipBox(g_dc, &box) == 1, "clipped away");
    CHECK(ExtSelectClipRgn(g_dc, 0, GR_AND) == 0 && ExtSelectClipRgn(g_dc, 0, 5) == 2 && GetClipBox(g_dc, &box) == 2 && box.r == W && box.b == HT, "all of it");
    DeleteObject(b);
    close_dc();
}

static void figures(void) {
    const gpoint_t sq[4] = {{5, 5}, {15, 5}, {15, 15}, {5, 15}}, zig[3] = {{0, 0}, {10, 0}, {10, 10}};
    H red = CreateSolidBrush(RED), pen = CreatePen(0, 1, BLUE), wide = CreatePen(0, 5, BLUE), frame = CreatePen(6, 5, BLUE), r;
    U n;

    open_dc();
    SelectObject(g_dc, red);
    SelectObject(g_dc, pen);
    CHECK(Rectangle(g_dc, 2, 3, 12, 9) && count(BLUE) == 2 * 10 + 2 * 4 && count(RED) == 8 * 4 && GetPixel(g_dc, 11, 8) == BLUE, "a rectangle, without its last row and column");
    clean();
    Rectangle(g_dc, 12, 9, 2, 3);
    CHECK(count(BLUE) == 28 && GetPixel(g_dc, 2, 3) == BLUE, "the other way round");
    clean();
    SelectObject(g_dc, GetStockObject(NULL_PEN));
    Rectangle(g_dc, 2, 3, 12, 9);
    CHECK(count(RED) == 9 * 5 && count(WHITE) == W * HT - 45, "without a pen one less each way");
    clean();
    SelectObject(g_dc, wide);
    Rectangle(g_dc, 10, 10, 30, 30);
    CHECK(GetPixel(g_dc, 20, 8) == BLUE && GetPixel(g_dc, 20, 7) == WHITE && GetPixel(g_dc, 20, 12) == BLUE && GetPixel(g_dc, 20, 13) == RED && GetPixel(g_dc, 20, 31) == BLUE &&
              GetPixel(g_dc, 20, 32) == WHITE && GetPixel(g_dc, 8, 8) == WHITE, "a wide pen lies on the edge");
    clean();
    SelectObject(g_dc, frame);
    Rectangle(g_dc, 10, 10, 30, 30);
    CHECK(GetPixel(g_dc, 20, 9) == WHITE && GetPixel(g_dc, 20, 10) == BLUE && GetPixel(g_dc, 20, 14) == BLUE && GetPixel(g_dc, 20, 15) == RED && GetPixel(g_dc, 20, 29) == BLUE &&
              GetPixel(g_dc, 20, 30) == WHITE, "or within it");
    clean();
    SelectObject(g_dc, pen);
    Ellipse(g_dc, 4, 4, 44, 34);
    n = count(BLUE) + count(RED);
    CHECK(n > 920 && n < 960 && GetPixel(g_dc, 24, 4) == BLUE && GetPixel(g_dc, 24, 33) == BLUE && GetPixel(g_dc, 4, 19) == BLUE && GetPixel(g_dc, 43, 19) == BLUE &&
              GetPixel(g_dc, 24, 19) == RED && GetPixel(g_dc, 4, 4) == WHITE, "an ellipse: %u", n);
    clean();
    RoundRect(g_dc, 4, 4, 44, 34, 10, 10);
    CHECK(GetPixel(g_dc, 4, 4) == WHITE && GetPixel(g_dc, 9, 4) == BLUE && GetPixel(g_dc, 4, 9) == BLUE && GetPixel(g_dc, 7, 7) == RED, "round corners");
    clean();
    CHECK(Polygon(g_dc, sq, 4) && count(BLUE) == 40 && count(RED) == 81 && !Polygon(g_dc, sq, 1), "a polygon: %u %u", count(BLUE), count(RED));
    clean();
    CHECK(Polyline(g_dc, zig, 3) && count(BLUE) == 20 && GetPixel(g_dc, 10, 10) == WHITE && !Polyline(g_dc, zig, 1), "a line without its end");
    clean();
    MoveToEx(g_dc, 3, 3, NULL);
    CHECK(LineTo(g_dc, 8, 3) && PolylineTo(g_dc, sq + 2, 1) && GetPixel(g_dc, 8, 3) == BLUE && GetPixel(g_dc, 15, 15) == WHITE, "goes on from there");
    clean();
    CHECK(SetROP2(g_dc, 7) == 13 && Polyline(g_dc, zig, 2) && GetPixel(g_dc, 2, 0) == (WHITE ^ BLUE) && Polyline(g_dc, zig, 2) && count(WHITE) == W * HT, "drawn twice is not there");
    SetROP2(g_dc, 13);

    r = CreateRectRgn(10, 10, 20, 20);
    CHECK(FrameRgn(g_dc, r, red, 2, 1) && count(RED) == 100 - 6 * 8 && GetPixel(g_dc, 11, 15) == RED && GetPixel(g_dc, 12, 15) == WHITE && GetPixel(g_dc, 15, 11) == WHITE, "a frame: %u", count(RED));
    clean();
    CHECK(PaintRgn(g_dc, r) && count(RED) == 100 && InvertRgn(g_dc, r) && count(WHITE ^ RED) == 100 && FillRgn(g_dc, r, GetStockObject(BLACK_BRUSH)) && count(0) == 100, "a region filled");
    SelectObject(g_dc, GetStockObject(DC_BRUSH));
    SetDCBrushColor(g_dc, GREEN);
    PaintRgn(g_dc, r);
    SelectObject(g_dc, GetStockObject(DC_PEN));
    SetDCPenColor(g_dc, RED);
    MoveToEx(g_dc, 40, 40, NULL);
    LineTo(g_dc, 45, 40);
    CHECK(count(GREEN) == 100 && count(RED) == 5, "the DC's own colours");
    DeleteObject(r), DeleteObject(red), DeleteObject(pen), DeleteObject(wide), DeleteObject(frame);
    close_dc();
}

static void copies(void) {
    static const uint8_t check[] = {0xAA, 0, 0x55, 0};
    H mono = CreateBitmap(8, 2, 1, 1, check), dc, old, brush, screen;
    uint8_t back[4];

    open_dc();
    dc = CreateCompatibleDC(g_dc);
    old = SelectObject(dc, mono);
    SetTextColor(g_dc, RED);
    SetBkColor(g_dc, GREEN);
    CHECK(BitBlt(g_dc, 1, 1, 8, 2, dc, 0, 0, SRCCOPY) && count(RED) == 8 && count(GREEN) == 8 && GetPixel(g_dc, 1, 1) == GREEN && GetPixel(g_dc, 1, 2) == RED, "one bit in the DC's two colours");
    SetBkColor(g_dc, RED);
    CHECK(BitBlt(dc, 0, 0, 8, 2, g_dc, 1, 1, SRCCOPY) && GetBitmapBits(mono, 4, back) == 4 && back[0] == 0x55 && back[2] == 0xAA, "and to one bit by the source's background");
    SelectObject(dc, old);
    SetBkColor(g_dc, WHITE);
    SetTextColor(g_dc, 0);
    clean();
    SetPixel(g_dc, 0, 0, RED);
    SetPixel(g_dc, 1, 0, BLUE);
    CHECK(StretchBlt(g_dc, 10, 10, 20, 10, g_dc, 0, 0, 2, 1, SRCCOPY) && count(RED) == 101 && count(BLUE) == 101, "larger");
    CHECK(StretchBlt(g_dc, 29, 30, -20, 10, g_dc, 0, 0, 2, 1, SRCCOPY) && GetPixel(g_dc, 10, 30) == BLUE && GetPixel(g_dc, 29, 30) == RED, "turned over");
    CHECK(BitBlt(g_dc, 11, 10, 20, 10, g_dc, 10, 10, SRCCOPY) && GetPixel(g_dc, 20, 12) == RED && GetPixel(g_dc, 21, 12) == BLUE && GetPixel(g_dc, 30, 12) == BLUE, "over itself");
    CHECK(!PatBlt(g_dc, 0, 0, 1, 1, SRCCOPY) && !BitBlt(g_dc, 0, 0, 1, 1, 0, 0, 0, SRCCOPY) && BitBlt(g_dc, 0, 0, W, HT, 0, 0, 0, DSTINVERT) && GetPixel(g_dc, 60, 0) == 0, "with a source and without");
    screen = CreateDCA("DISPLAY", NULL, NULL, NULL);
    CHECK(BitBlt(screen, 0, 0, W, HT, g_dc, 0, 0, SRCCOPY) && GetPixel(screen, 0, 0) == CLR_INVALID && BitBlt(g_dc, 0, 0, W, HT, screen, 0, 0, SRCCOPY) && count(0) == W * HT, "the screen is dark");
    CHECK(GetDeviceCaps(screen, 12) == 32 && GetDeviceCaps(screen, 8) == 1024, "what the screen is");
    DeleteDC(screen);
    clean();
    brush = CreatePatternBrush(mono);
    SelectObject(g_dc, brush);
    SetBrushOrgEx(g_dc, 1, 0, NULL);
    PatBlt(g_dc, 0, 0, W, HT, PATCOPY);
    CHECK(count(0) == W * HT / 2 && GetPixel(g_dc, 1, 0) == 0 && GetPixel(g_dc, 2, 0) == WHITE, "a picture for a brush");
    SelectObject(g_dc, GetStockObject(WHITE_BRUSH));
    clean();
    DeleteObject(brush);
    brush = CreateHatchBrush(0, RED);
    SelectObject(g_dc, brush);
    SetBkMode(g_dc, 1);
    PatBlt(g_dc, 0, 0, W, HT, PATCOPY);
    CHECK(count(RED) == W * HT / 8 && count(WHITE) == W * HT / 8 * 7, "hatched");
    SelectObject(g_dc, GetStockObject(WHITE_BRUSH));
    CHECK(DeleteObject(brush) && DeleteObject(mono) && DeleteDC(dc), "gone");
    close_dc();
}

typedef struct {
    U size;
    I w, h;
    uint16_t planes, bpp;
    U compression, image, px, py, used, important, colours[256];
} info_t;

static void dibs(void) {
    info_t i = {.size = 40, .w = 5, .h = 4, .planes = 1, .bpp = 24}, q, p8 = {.size = 40, .w = 6, .h = -2, .planes = 1, .bpp = 8, .used = 2, .colours = {0xFF0000u, 0xFFu}};
    uint8_t *bits = NULL, rows[256], px[16] = {0, 1, 0, 1, 1, 1, 0, 0, 1};
    uint8_t ds[104];
    U four[4] = {1, 2, 3, 4}, table[256];
    H s, dc, old;

    open_dc();
    s = CreateDIBSection(g_dc, &i, 0, (void **)&bits, 0, 0);
    dc = CreateCompatibleDC(g_dc);
    old = SelectObject(dc, s);
    CHECK(s && bits && SetPixel(dc, 1, 0, 0x030201u) == 0x030201u && bits[3 * 16 + 3] == 3 && bits[3 * 16 + 5] == 1, "the bottom row first, blue first");
    bits[0] = 0xFF;
    CHECK(GetPixel(dc, 0, 3) == BLUE, "what the program writes is there");
    CHECK(GetObjectW(s, 104, ds) == 104 && *(U *)(void *)(ds + 12) == 16 && *(uint8_t **)(void *)(ds + 24) == bits && *(U *)(void *)(ds + 32) == 40 && GetObjectW(s, 32, ds) == 32, "described");
    SelectObject(dc, old);
    memset(rows, 0xEE, sizeof(rows));
    CHECK(GetDIBits(g_dc, s, 1, 2, rows, &i, 0) == 2 && rows[32] == 0xEE && !memcmp(rows, bits + 16, 15), "two rows from the second");
    DeleteObject(s);

    q = (info_t){.size = 40};
    CHECK(GetDIBits(g_dc, g_bmp, 0, 0, NULL, &q, 0) && q.w == W && q.h == HT && q.bpp == 32 && q.compression == 3, "what it is");
    q = (info_t){.size = 40, .w = 2, .h = -2, .planes = 1, .bpp = 32};
    CHECK(SetDIBits(g_dc, g_bmp, 0, 2, four, &q, 0) == 2 && GetPixel(g_dc, 0, 0) == 0x010000u && GetPixel(g_dc, 1, 1) == 0x040000u, "rows from the top");
    q.h = 2;
    CHECK(SetDIBits(g_dc, g_bmp, 0, 2, four, &q, 0) == 2 && GetPixel(g_dc, 0, HT - 1) == 0x010000u && GetPixel(g_dc, 1, HT - 2) == 0x040000u, "and from the bottom");
    clean();
    CHECK(StretchDIBits(g_dc, 10, 10, 2, 1, 0, 1, 2, 1, four, &q, 0, SRCCOPY) == 2 && GetPixel(g_dc, 10, 10) == 0x030000u && GetPixel(g_dc, 11, 10) == 0x040000u, "the upper of two rows");
    CHECK(SetDIBitsToDevice(g_dc, 20, 20, 2, 2, 0, 0, 0, 2, four, &q, 0) == 2 && GetPixel(g_dc, 20, 20) == 0x030000u && GetPixel(g_dc, 20, 21) == 0x010000u, "pixel for pixel");
    CHECK(SetDIBitsToDevice(g_dc, 30, 20, 2, 2, 0, 0, 1, 1, four, &q, 0) == 1 && GetPixel(g_dc, 30, 20) == 0x010000u && GetPixel(g_dc, 30, 21) == WHITE, "one band of it");

    s = CreateDIBSection(g_dc, &p8, 0, (void **)&bits, 0, 0);
    memcpy(bits, px, 16);
    SelectObject(dc, s);
    CHECK(GetPixel(dc, 0, 0) == RED && GetPixel(dc, 1, 0) == BLUE && GetPixel(dc, 0, 1) == BLUE, "by its colours");
    CHECK(SetDIBColorTable(dc, 1, 1, &(U){0x00FF00u}) == 1 && GetPixel(dc, 1, 0) == GREEN && GetDIBColorTable(dc, 0, 300, table) == 256 && table[0] == 0xFF0000u && table[1] == 0x00FF00u && !table[2], "another colour");
    clean();
    CHECK(BitBlt(g_dc, 0, 0, 3, 1, dc, 0, 0, SRCCOPY) && GetPixel(g_dc, 0, 0) == RED && GetPixel(g_dc, 1, 0) == GREEN, "in the screen's form");
    SelectObject(dc, old);
    DeleteObject(s);
    DeleteDC(dc);
    i.bpp = 5;
    CHECK(!CreateDIBSection(g_dc, &i, 0, (void **)&bits, 0, 0) && !bits && g_err == ERROR_INVALID_PARAMETER, "no such depth");
    i.bpp = 32;
    i.w = i.h = 100000;
    CHECK(!CreateDIBSection(g_dc, &i, 0, (void **)&bits, 0, 0), "nor size");
    i.w = 2, i.h = 2;
    s = CreateDIBitmap(g_dc, &i, 4, four, &i, 0);
    CHECK(s && GetBitmapBits(s, 16, rows) == 16 && rows[0] == 3, "a device's bitmap made of one");
    DeleteObject(s);
    close_dc();
}

static void text(void) {
    struct { I v[11]; wch first, last, missing, space; uint8_t b[5]; } m;
    static const wch hi[3] = {'H', 0xE8, '!'};
    const I gaps[3] = {10, 20, 12};
    I ends[3], fit = -1;
    gpoint_t size, at;
    char face[16];
    H big = CreateFontA(-26, 0, 0, 0, 700, 0, 1, 0, 0, 0, 0, 0, 0, "Any");
    U n, one;

    open_dc();
    CHECK(GetTextMetricsW(g_dc, &m) && m.v[0] == 16 && m.v[1] + m.v[2] == 16 && m.v[5] == 8 && sizeof(m) == 60 && GetTextFaceA(g_dc, 16, face) == 7 && !strcmp(face, "Spleen"), "the font");
    CHECK(GetTextExtentPoint32A(g_dc, "four", 4, &size) && size.x == 32 && size.y == 16, "how long");
    CHECK(GetTextExtentExPointW(g_dc, hi, 3, 17, &fit, ends, &size) && fit == 2 && ends[1] == 16 && size.x == 24, "and how much fits");
    SetBkMode(g_dc, 1);
    CHECK(TextOutW(g_dc, 5, 5, hi, 3), "drawn");
    one = count(0);
    CHECK(one > 20 && count(WHITE) == W * HT - one, "in one colour: %u", one);
    clean();
    TextOutA(g_dc, 5, 5, "H\xE8!", 3);
    CHECK(count(0) == one, "the same in bytes");
    clean();
    SetTextAlign(g_dc, 2 | 8);       /* to the left of it and above */
    TextOutW(g_dc, 29, 21, hi, 3);
    n = 0;
    for (I y = 5; y < 21; y++) {
        for (I x = 5; x < 29; x++) {
            n += GetPixel(g_dc, x, y) == 0u;
        }
    }
    CHECK(n == one && count(0) == one, "where it ends");
    SetTextAlign(g_dc, 1);
    MoveToEx(g_dc, 2, 2, NULL);
    SetTextCharacterExtra(g_dc, 1);
    CHECK(TextOutW(g_dc, 40, 40, hi, 2) && GetCurrentPositionEx(g_dc, &at) && at.x == 20 && at.y == 2, "goes on from there");
    SetTextCharacterExtra(g_dc, 0);
    SetTextAlign(g_dc, 0);
    clean();
    SetBkMode(g_dc, OPAQUE);
    SetBkColor(g_dc, GREEN);
    SetTextColor(g_dc, GREEN);
    CHECK(ExtTextOutW(g_dc, 4, 4, 0, NULL, hi, 3, gaps) && count(GREEN) == 42 * 16, "spaced as told, on its background");
    clean();
    CHECK(ExtTextOutW(g_dc, 4, 4, 6, &(grect_t){0, 0, 9, 7}, hi, 3, NULL) && count(GREEN) == 63, "inside its rectangle");
    SelectObject(g_dc, big);
    CHECK(GetTextMetricsW(g_dc, &m) && m.v[0] == 32 && m.v[7] == 700 && m.b[1] == 1, "twice as large: %d", m.v[0]);
    SelectObject(g_dc, GetStockObject(SYSTEM_FONT));
    CHECK(DeleteObject(big) && !TextOutA(g_dc, 0, 0, "x", -1), "gone");
    close_dc();
}

extern I vibeos_gdi_window(H, void *, I, const grect_t *, const grect_t *, U);

/* A child five to the left of the edge and ten down in a picture of 40 by 30, which is all the
 * memory there is, with something over its lower right corner. */
static void windows(void) {
    U *px = calloc(40 * 30, 4);
    H dc = CreateDCA("DISPLAY", NULL, NULL, NULL), red = CreateSolidBrush(RED);
    grect_t box, seen = {5, 0, 30, 20}, over = {20, 15, 50, 50};
    H all = CreateRectRgn(-9, -9, 99, 99);
    U n = 0;

    CHECK(vibeos_gdi_window(dc, px + 10 * 40 - 5, 160, &seen, &over, 1), "draws in a window");
    (void)SelectObject(dc, red);
    CHECK(PatBlt(dc, -50, -50, 200, 200, PATCOPY), "over all of it");
    for (I i = 0; i < 40 * 30; i++) {
        n += px[i] == 0xFF0000u;
    }
    CHECK(n == 25 * 20 - 10 * 5 && px[10 * 40] && px[10 * 40 + 24] && !px[9 * 40] && !px[10 * 40 + 25] && !px[25 * 40 + 15] && px[25 * 40 + 14],
          "what is drawn is what is seen: %u", n);
    CHECK(GetPixel(dc, 5, 0) == RED && GetPixel(dc, 4, 0) == 0xFFFFFFFFu && GetPixel(dc, 20, 15) == 0xFFFFFFFFu, "and what is read");
    CHECK(SelectClipRgn(dc, all) == 2 && PatBlt(dc, 0, 0, 30, 20, PATCOPY) && !px[25 * 40 + 15] && SelectClipRgn(dc, 0), "nor does its own region uncover more");
    CHECK(SaveDC(dc) == 1 && IntersectClipRect(dc, 0, 0, 8, 8) == 2 && GetClipBox(dc, &box) == 2 && box.l == 5 && box.r == 8, "clipped further");
    CHECK(PatBlt(dc, 0, 0, 30, 20, WHITENESS) && GetPixel(dc, 7, 7) == WHITE && RestoreDC(dc, 1) && GetPixel(dc, 8, 8) == RED, "and no more");
    CHECK(BitBlt(dc, 3, 1, 27, 19, dc, 0, 0, SRCCOPY), "scrolled in itself");
    CHECK(GetPixel(dc, 8, 1) == WHITE && GetPixel(dc, 10, 8) == WHITE && GetPixel(dc, 11, 8) == RED && GetPixel(dc, 7, 0) == WHITE && GetPixel(dc, 7, 8) == RED,
          "without what is not there");
    CHECK(DeleteDC(dc) && DeleteObject(red) && DeleteObject(all), "over");
    free(px);
}

/* Without memory everything says no, and nothing is lost or left behind. */
static void starving(void) {
    for (int left = 0; left < 40; left++) {
        H r, d;

        open_dc();
        g_left = left;
        r = CreateEllipticRgn(0, 0, 30, 30);
        d = CreateBitmap(4, 4, 1, 32, NULL);
        (void)Ellipse(g_dc, 1, 1, 40, 40);
        (void)FrameRgn(g_dc, r, GetStockObject(BLACK_BRUSH), 1, 1);
        (void)ExcludeClipRect(g_dc, 3, 3, 9, 9);
        (void)SaveDC(g_dc);
        (void)TextOutA(g_dc, 0, 0, "abc", 3);
        (void)StretchBlt(g_dc, 0, 0, 9, 9, g_dc, 1, 1, 5, 5, SRCCOPY);
        (void)RestoreDC(g_dc, -1);
        g_left = -1;
        DeleteObject(r);
        DeleteObject(d);
        close_dc();
    }
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    gdi_start();
    objects();
    g_blocks = 0;
    states();
    coordinates();
    regions();
    figures();
    copies();
    dibs();
    text();
    windows();
    starving();
    CHECK(g_blocks == 0, "%ld blocks were not given back", g_blocks);
    printf("gdi: %d checks, %d failed\n", g_checks, g_fail);
    return g_fail != 0;
}
