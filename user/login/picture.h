/* SPDX-License-Identifier: GPL-3.0-or-later */
/* What Giano OS draws before a desktop does, in 32-bit pixels: login's screen, and the
 * one that says the desktop is loading, which login begins and giano-splash goes on
 * with. One drawing, so that nothing moves between the two. */
#ifndef GIANO_PICTURE_H
#define GIANO_PICTURE_H

#include <stdint.h>

#define GROUND 0x0A0B14u
#define CARD 0x14162Au
#define EDGE 0x2C3160u
#define CYAN 0x19E3FFu
#define PINK 0xFF4FA3u
#define TEXT 0xE6E9FFu
#define DIM 0x8A90B8u
#define RED 0xFF6B6Bu

typedef struct {
    uint32_t *px;
    uint32_t pitch;     /* in bytes */
    int w, h;
} picture_t;

void picture_fill(const picture_t *p, int x, int y, int w, int h, uint32_t colour);
void picture_glyph(const picture_t *p, int x, int y, int scale, uint32_t cp, uint32_t colour);
void picture_words(const picture_t *p, int x, int y, int scale, const char *s, uint32_t colour);
/* The top of what goes under the name, and the ground with the name on it. */
int picture_top(const picture_t *p);
void picture_ground(const picture_t *p);
void picture_loading(const picture_t *p);

#endif
