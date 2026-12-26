/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ACPI's MCFG, read (vibeos/mcfg.h). Portable: no register is touched. */
#include "vibeos/mcfg.h"

#define MCFG_HEADER 44u   /* the table's own 36 bytes and eight reserved */
#define MCFG_ENTRY  16u
#define BUS_SHIFT   20u   /* a megabyte a bus: 32 devices, 8 functions, 4 KiB each */

/* Firmware tables promise no alignment. */
static uint64_t ld64(const uint8_t *p) {
    uint64_t v = 0;
    uint32_t i;

    for (i = 0; i < 8u; i++) {
        v |= (uint64_t)p[i] << (8u * i);
    }
    return v;
}

void vibeos_mcfg_parse(const uint8_t *mcfg, uint32_t len, uint64_t limit, vibeos_mcfg_t *out) {
    uint32_t off;

    *out = (vibeos_mcfg_t){ 0, 0 };
    for (off = MCFG_HEADER; off <= len && len - off >= MCFG_ENTRY; off += MCFG_ENTRY) {
        const uint8_t *e = mcfg + off;
        const uint64_t base = ld64(e);
        const uint32_t segment = (uint32_t)e[8] | ((uint32_t)e[9] << 8);
        uint64_t room;

        /* Port 0xCF8 reaches segment 0 and nothing else, so that is the one
         * the scan's bus numbers mean. */
        if (segment != 0u || e[10] != 0u || base == 0u || (base & ((1ull << BUS_SHIFT) - 1u)) != 0u ||
            base >= limit) {
            continue;
        }
        room = (limit - base) >> BUS_SHIFT;
        out->base = base;
        out->buses = room < (uint64_t)e[11] + 1u ? (uint32_t)room : (uint32_t)e[11] + 1u;
        if (out->buses == 0u) {
            out->base = 0;
        }
        return;
    }
}

uint64_t vibeos_mcfg_reg(const vibeos_mcfg_t *m, uint32_t bus, uint32_t dev, uint32_t fn, uint32_t off) {
    if (m->base == 0u || bus >= m->buses || dev >= 32u || fn >= 8u || off >= 4096u) {
        return 0;
    }
    return m->base + (((uint64_t)bus << BUS_SHIFT) | (dev << 15) | (fn << 12) | (off & ~3u));
}
