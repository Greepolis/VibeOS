/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef VIBEOS_UCS_H
#define VIBEOS_UCS_H

/* How many cells of a terminal a character takes: 0 for a mark drawn over the one
 * before, 2 for the East Asian wide blocks and the emoji, else 1. In one place
 * because two must agree: the screen that draws a line and the shell that edits it
 * (#298). By range, the common ones; not the whole of Unicode's table. */

#include <stdint.h>

static inline uint32_t vibeos_ucs_width(uint32_t cp) {
    static const uint32_t none[][2] = {
        {0x0300u, 0x036Fu}, {0x0483u, 0x0489u}, {0x0591u, 0x05BDu}, {0x0610u, 0x061Au}, {0x064Bu, 0x065Fu},
        {0x1AB0u, 0x1AFFu}, {0x1DC0u, 0x1DFFu}, {0x200Bu, 0x200Fu}, {0x20D0u, 0x20FFu}, {0xFE00u, 0xFE0Fu},
        {0xFE20u, 0xFE2Fu}, {0xE0100u, 0xE01EFu},
    };
    static const uint32_t wide[][2] = {
        {0x1100u, 0x115Fu},   {0x2E80u, 0x303Eu},   {0x3041u, 0xA4CFu},   {0xAC00u, 0xD7A3u},
        {0xF900u, 0xFAFFu},   {0xFE30u, 0xFE6Fu},   {0xFF00u, 0xFF60u},   {0xFFE0u, 0xFFE6u},
        {0x1F300u, 0x1F64Fu}, {0x1F680u, 0x1F6FFu}, {0x1F900u, 0x1F9FFu}, {0x20000u, 0x3FFFDu},
    };
    uint32_t i;

    if (cp < 0x300u) {
        return 1u;
    }
    for (i = 0; i < sizeof(none) / sizeof(none[0]); i++) {
        if (cp >= none[i][0] && cp <= none[i][1]) {
            return 0u;
        }
    }
    for (i = 0; i < sizeof(wide) / sizeof(wide[0]); i++) {
        if (cp >= wide[i][0] && cp <= wide[i][1]) {
            return 2u;
        }
    }
    return 1u;
}

#endif
