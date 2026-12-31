/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "picture.h"

#include <stddef.h>

#include "vibeos/font.h"

void picture_fill(const picture_t *p, int x, int y, int w, int h, uint32_t colour) {
    int i, k;

    for (i = y < 0 ? 0 : y; i < y + h && i < p->h; i++) {
        uint32_t *row = p->px + (size_t)i * (p->pitch / 4u);

        for (k = x < 0 ? 0 : x; k < x + w && k < p->w; k++) {
            row[k] = colour;
        }
    }
}

void picture_glyph(const picture_t *p, int x, int y, int scale, uint32_t cp, uint32_t colour) {
    const uint8_t *rows = vibeos_font_glyph(cp);
    int r, c;

    for (r = 0; r < (int)VIBEOS_FONT_H_PX; r++) {
        for (c = 0; c < (int)VIBEOS_FONT_W; c++) {
            if ((rows[r] >> c) & 1) {
                picture_fill(p, x + c * scale, y + r * scale, scale, scale, colour);
            }
        }
    }
}

void picture_words(const picture_t *p, int x, int y, int scale, const char *s, uint32_t colour) {
    for (; *s; s++, x += (int)VIBEOS_FONT_W * scale) {
        picture_glyph(p, x, y, scale, (unsigned char)*s, colour);
    }
}

int picture_top(const picture_t *p) {
    return p->h / 2 - 125;
}

void picture_ground(const picture_t *p) {
    const int x = p->w / 2 - 4 * 32, y = picture_top(p) - 110;

    picture_fill(p, 0, 0, p->w, p->h, GROUND);
    picture_words(p, x, y, 4, "Giano", CYAN);
    picture_words(p, x + 6 * 32, y, 4, "OS", PINK);
}

void picture_loading(const picture_t *p) {
    static const char text[] = "Loading the desktop";

    picture_ground(p);
    picture_words(p, (p->w - (int)(sizeof(text) - 1) * 16) / 2, picture_top(p) + 40, 2, text, TEXT);
}
