/* SPDX-License-Identifier: GPL-3.0-or-later */
/* What user32 draws by itself, on gdi32 (docs/abi/windows.md W9 step 3): the system's
 * colours, rectangles, a class's background and text in a rectangle. */

#include "vibeos_ntdll.h"
#include "vibeos_window.h"

typedef uint16_t wch;

extern uint64_t CreateSolidBrush(uint32_t colour), SelectObject(uint64_t dc, uint64_t o);
extern ubool_t DeleteObject(uint64_t o), RestoreDC(uint64_t dc, int32_t n);
extern ubool_t PatBlt(uint64_t dc, int32_t x, int32_t y, int32_t w, int32_t h, uint32_t rop);
extern ubool_t TextOutW(uint64_t dc, int32_t x, int32_t y, const wch *s, int32_t n);
extern ubool_t GetTextExtentPoint32W(uint64_t dc, const wch *s, int32_t n, upoint_t *size);
extern ubool_t GetTextExtentExPointW(uint64_t dc, const wch *s, int32_t n, int32_t most, int32_t *fit, int32_t *ends, upoint_t *size);
extern uint32_t GetTextColor(uint64_t dc);
ubool_t GetClientRect(uint64_t wnd, urect_t *r);
extern int32_t SaveDC(uint64_t dc), IntersectClipRect(uint64_t dc, int32_t l, int32_t t, int32_t r, int32_t b);

#define PATCOPY   0x00F00021u
#define DSTINVERT 0x00550009u

/* Windows 10's, as it comes: COLOR_SCROLLBAR to COLOR_MENUBAR. */
static const uint32_t g_colours[31] = {
    0xC8C8C8, 0x000000, 0xD1B499, 0xDBCDBF, 0xF0F0F0, 0xFFFFFF, 0x646464, 0x000000, 0x000000, 0x000000, 0xB4B4B4,
    0xFCF7F4, 0xABABAB, 0xD77800, 0xFFFFFF, 0xF0F0F0, 0xA0A0A0, 0x6D6D6D, 0x000000, 0x000000, 0xFFFFFF, 0x696969,
    0xE3E3E3, 0x000000, 0xE1FFFF, 0x000000, 0xCC6600, 0xEAD1B9, 0xF2E4D7, 0xFF9933, 0xF0F0F0};
static uint64_t g_brushes[31];

uint32_t GetSysColor(int32_t i) { return i >= 0 && i < 31 ? g_colours[i] : 0u; }

uint64_t GetSysColorBrush(int32_t i) {
    uint64_t b;

    if (i < 0 || i > 30) {
        return 0;
    }
    uh_lock();                       /* one for good, whoever asks first */
    if (!g_brushes[i]) {
        g_brushes[i] = CreateSolidBrush(g_colours[i]);
    }
    b = g_brushes[i];
    uh_unlock();
    return b;
}

/* A brush may be a colour's number and one. */
int32_t FillRect(uint64_t dc, const urect_t *r, uint64_t brush) {
    uint64_t was;

    if (!r) {
        return 0;
    }
    was = SelectObject(dc, brush <= 31u ? GetSysColorBrush((int32_t)brush - 1) : brush);
    if (!was) {
        return 0;
    }
    (void)PatBlt(dc, r->left, r->top, r->right - r->left, r->bottom - r->top, PATCOPY);
    (void)SelectObject(dc, was);
    return 1;
}

int32_t FrameRect(uint64_t dc, const urect_t *r, uint64_t brush) {
    if (!r || r->right <= r->left || r->bottom <= r->top) {
        return 0;
    }
    return FillRect(dc, &(urect_t){r->left, r->top, r->right, r->top + 1}, brush) &&
           FillRect(dc, &(urect_t){r->left, r->bottom - 1, r->right, r->bottom}, brush) &&
           FillRect(dc, &(urect_t){r->left, r->top, r->left + 1, r->bottom}, brush) &&
           FillRect(dc, &(urect_t){r->right - 1, r->top, r->right, r->bottom}, brush);
}

ubool_t InvertRect(uint64_t dc, const urect_t *r) {
    return r && PatBlt(dc, r->left, r->top, r->right - r->left, r->bottom - r->top, DSTINVERT);
}

int uh_erase(uint64_t wnd, uint64_t dc, uint64_t brush) {
    urect_t r;

    return GetClientRect(wnd, &r) && FillRect(dc, &r, brush);
}

/* ---- text -------------------------------------------------------------------------------- */

#define DT_CENTER     0x001u
#define DT_RIGHT      0x002u
#define DT_VCENTER    0x004u
#define DT_BOTTOM     0x008u
#define DT_WORDBREAK  0x010u
#define DT_SINGLELINE 0x020u
#define DT_EXPANDTABS 0x040u
#define DT_NOCLIP     0x100u
#define DT_CALCRECT   0x400u
#define DT_NOPREFIX   0x800u

/* The text as it is drawn: & names the letter to underline, and is itself when doubled. */
static uint32_t plain(wch *to, const wch *s, uint32_t n, uint32_t flags, uint32_t *mark) {
    uint32_t k = 0, line = 0;

    *mark = 0xFFFFFFFFu;
    for (uint32_t i = 0; i < n; i++) {
        if (s[i] == '&' && !(flags & DT_NOPREFIX) && i + 1u < n) {
            i++;
            *mark = s[i] == '&' ? *mark : k;
        }
        if (s[i] == '\t') {
            do {
                to[k++] = ' ';
            } while ((flags & DT_EXPANDTABS) && ((k - line) & 7u));
        } else if (s[i] == '\r' || s[i] == '\n') {
            if (flags & DT_SINGLELINE) {
                to[k++] = ' ';
            } else if (s[i] == '\n' || i + 1u >= n || s[i + 1u] != '\n') {
                to[k++] = '\n';
                line = k;
            }
        } else {
            to[k++] = s[i];
        }
    }
    return k;
}

/* How many of these characters go on one line; `*next` is where the one after begins. */
static uint32_t one_line(uint64_t dc, const wch *s, uint32_t n, int32_t width, uint32_t flags, uint32_t *next) {
    uint32_t end = 0, cut;
    int32_t fit = 0;
    upoint_t size;

    while (end < n && s[end] != '\n') {
        end++;
    }
    *next = end < n ? end + 1u : end;
    if (!(flags & DT_WORDBREAK) || (flags & DT_SINGLELINE) ||
        !GetTextExtentExPointW(dc, s, (int32_t)end, width > 0 ? width : 0, &fit, 0, &size) || (uint32_t)fit >= end) {
        return end;
    }
    for (cut = (uint32_t)fit; cut > 0u && s[cut] != ' '; cut--) {
    }
    for (; cut == 0u && (uint32_t)fit < end; fit++) {   /* a word wider than the rectangle stays one */
        cut = s[fit] == ' ' ? (uint32_t)fit : 0u;
    }
    if (cut == 0u) {
        return end;
    }
    *next = cut + 1u;
    return cut;
}

int32_t DrawTextW(uint64_t dc, const wch *s, int32_t count, urect_t *r, uint32_t flags) {
    uint32_t n = 0, mark, next, len, saved = 0;
    int32_t y, high, wide = 0;
    upoint_t size;
    wch *t;

    if (!s || !r || count < -1 || !GetTextExtentPoint32W(dc, u"X", 1, &size)) {
        return 0;
    }
    high = size.y;
    for (; count < 0 ? s[n] != 0u : n < (uint32_t)count; n++) {
    }
    t = uh_alloc(((size_t)n * 8u + 1u) * sizeof(wch));
    if (!t) {
        return 0;
    }
    n = plain(t, s, n, flags, &mark);
    y = r->top;
    if ((flags & DT_SINGLELINE) && (flags & (DT_VCENTER | DT_BOTTOM)) && !(flags & DT_CALCRECT)) {
        y = (flags & DT_BOTTOM) ? r->bottom - high : r->top + (r->bottom - r->top - high) / 2;
    }
    if (!(flags & (DT_CALCRECT | DT_NOCLIP))) {
        saved = (uint32_t)SaveDC(dc);
        (void)IntersectClipRect(dc, r->left, r->top, r->right, r->bottom);
    }
    for (uint32_t at = 0; at < n; at += next) {
        int32_t x = r->left;

        len = one_line(dc, t + at, n - at, r->right - r->left, flags, &next);
        size.x = 0;
        (void)GetTextExtentPoint32W(dc, t + at, (int32_t)len, &size);
        wide = size.x > wide ? size.x : wide;
        if (!(flags & DT_CALCRECT)) {
            x = (flags & DT_RIGHT) ? r->right - size.x : (flags & DT_CENTER) ? r->left + (r->right - r->left - size.x) / 2 : x;
            (void)TextOutW(dc, x, y, t + at, (int32_t)len);
            if (mark >= at && mark < at + len) {
                uint64_t ink = CreateSolidBrush(GetTextColor(dc));
                upoint_t before, letter;

                (void)GetTextExtentPoint32W(dc, t + at, (int32_t)(mark - at), &before);
                (void)GetTextExtentPoint32W(dc, t + mark, 1, &letter);
                before.x = mark == at ? 0 : before.x;
                (void)FillRect(dc, &(urect_t){x + before.x, y + high - 2, x + before.x + letter.x, y + high - 1}, ink);
                (void)DeleteObject(ink);
            }
        }
        y += high;
    }
    if (saved) {
        (void)RestoreDC(dc, (int32_t)saved);
    }
    uh_free(t);
    if (flags & DT_CALCRECT) {
        r->right = r->left + wide;
        r->bottom = y;
    }
    return y - r->top;
}

int32_t DrawTextA(uint64_t dc, const char *s, int32_t count, urect_t *r, uint32_t flags) {
    uint32_t n = 0, got = 0;
    int32_t high;
    wch *w;

    for (; s && (count < 0 ? s[n] != 0 : n < (uint32_t)count); n++) {
    }
    w = s && count >= -1 ? uh_alloc(((size_t)n + 1u) * sizeof(wch)) : 0;
    if (!w) {
        return 0;
    }
    (void)RtlMultiByteToUnicodeN(w, n * 2u, &got, s, n);
    high = DrawTextW(dc, w, (int32_t)(got / 2u), r, flags);
    uh_free(w);
    return high;
}
