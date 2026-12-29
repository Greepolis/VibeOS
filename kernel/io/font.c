/* SPDX-License-Identifier: GPL-3.0-or-later */
/* A code point to its pixels. Constant tables and no state: the early console
 * asks before there is anything to lock with. */
#include "vibeos/font.h"

#include "font_data.h"

/* What programs write and Spleen has not, and the nearest it has. */
static const uint16_t g_near[][2] = {
    { 0x2212u, 0x2013u },   /* minus: the en dash */
    { 0x25B6u, 0xE0B0u }, { 0x25BAu, 0xE0B0u },   /* triangles: the powerline ones */
    { 0x25C0u, 0xE0B2u }, { 0x25C4u, 0xE0B2u },
    { 0x2714u, 0x2713u },   /* the heavy check mark */
    { 0x2717u, 0x00D7u }, { 0x2718u, 0x00D7u },   /* ballot crosses: the multiplication sign */
    { 0x276Eu, 0xE0B3u }, { 0x276Fu, 0xE0B1u },   /* a prompt's angle */
};

static const uint8_t *find(uint32_t cp) {
    uint32_t low = 0, high = FONT_GLYPHS;

    if (cp >= 0x20u && cp < 0x7Fu) {
        return g_font_rows[cp - 0x20u];   /* the generator checks that ASCII is first */
    }
    while (low < high) {
        uint32_t mid = (low + high) / 2u;

        if (g_font_point[mid] == cp) {
            return g_font_rows[mid];
        }
        if (g_font_point[mid] < cp) {
            low = mid + 1u;
        } else {
            high = mid;
        }
    }
    return 0;
}

const uint8_t *vibeos_font_glyph(uint32_t cp) {
    const uint8_t *rows = find(cp);
    uint32_t i;

    for (i = 0; !rows && i < sizeof(g_near) / sizeof(g_near[0]); i++) {
        if (g_near[i][0] == cp) {
            rows = find(g_near[i][1]);
        }
    }
    return rows ? rows : g_font_rows['?' - 0x20];
}
