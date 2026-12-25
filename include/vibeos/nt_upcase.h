/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef VIBEOS_NT_UPCASE_H
#define VIBEOS_NT_UPCASE_H

/* Windows' upper case of a UTF-16 unit, the whole table (WO-084): the kernel's
 * registry and ntdll's Rtl string functions compare names by it, and two that
 * disagreed would find a key one had made and the other had not. In a header
 * because the two are not linked together. */

#include <stdint.h>

static const struct {
    uint16_t first, last, step, add;
} g_vibeos_nt_upcase[] = {
#include "vibeos/nt_upcase_data.h"
};

static inline uint16_t vibeos_nt_upcase(uint16_t c) {
    uint32_t lo = 0, hi = (uint32_t)(sizeof(g_vibeos_nt_upcase) / sizeof(g_vibeos_nt_upcase[0]));

    if (c < 0x80u) {
        return c >= 'a' && c <= 'z' ? (uint16_t)(c - 32u) : c;
    }
    while (lo < hi) {
        const uint32_t mid = (lo + hi) / 2u;

        if (c > g_vibeos_nt_upcase[mid].last) {
            lo = mid + 1u;
        } else if (c < g_vibeos_nt_upcase[mid].first) {
            hi = mid;
        } else {
            return (uint32_t)(c - g_vibeos_nt_upcase[mid].first) % g_vibeos_nt_upcase[mid].step == 0u
                       ? (uint16_t)(c + g_vibeos_nt_upcase[mid].add) : c;
        }
    }
    return c;
}

#endif
