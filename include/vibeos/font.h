/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef VIBEOS_FONT_H
#define VIBEOS_FONT_H

/* The console's font: Spleen 8x16 (third_party/spleen), one table for the early
 * console and the graphical one. It has the box-drawing and block characters,
 * drawn to the cell's edges, so a frame joins from one cell to the next. */

#include <stdint.h>

#define VIBEOS_FONT_W 8u
#define VIBEOS_FONT_H_PX 16u

/* The sixteen rows of a code point, least significant bit leftmost. A code
 * point the font has not is a near one where there is one, else '?': never
 * null. */
const uint8_t *vibeos_font_glyph(uint32_t cp);

#endif
