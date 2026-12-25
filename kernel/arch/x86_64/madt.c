/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ACPI's MADT, read (vibeos/madt.h). Portable: no register is touched. */
#include "vibeos/madt.h"

#include <string.h>

#define T_LAPIC    0u
#define T_IOAPIC   1u
#define T_ISO      2u
#define T_OVERRIDE 5u   /* the local APICs' 64-bit address (#247) */
#define T_X2APIC   9u   /* a processor by its 32-bit id */

#define FLAGS_USABLE 3u /* enabled, or able to be */

/* Firmware tables promise no alignment. */
static uint32_t ld32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void cpu_add(vibeos_madt_t *m, uint32_t id) {
    uint32_t i;

    /* The interrupts this kernel sends carry eight bits of destination, of
     * which 255 is everybody: a processor past that cannot be started. */
    if (id >= 255u) {
        m->cpus_left_out++;
        return;
    }
    for (i = 0; i < m->cpus; i++) {
        if (m->cpu[i] == id) {
            return;   /* listed by both kinds of entry */
        }
    }
    if (m->cpus >= VIBEOS_MADT_MAX_CPUS) {
        m->cpus_left_out++;
        return;
    }
    m->cpu[m->cpus++] = id;
}

void vibeos_madt_parse(const uint8_t *madt, uint32_t len, vibeos_madt_t *out) {
    uint32_t off = 44u;
    uint64_t override = 0;

    memset(out, 0, sizeof(*out));
    out->lapic_base = 0xFEE00000ull;
    if (len < 44u) {
        return;   /* no room for the local APIC address and flags */
    }
    out->lapic_base = (uint64_t)ld32(madt + 36);
    while (off <= len && len - off >= 2u) {
        const uint8_t *r = madt + off;
        const uint8_t elen = r[1];

        if (elen < 2u || elen > len - off) {
            break;
        }
        if (r[0] == T_LAPIC && elen >= 8u) {
            if ((ld32(r + 4) & FLAGS_USABLE) != 0u) {
                cpu_add(out, r[3]);
            }
        } else if (r[0] == T_X2APIC && elen >= 16u) {
            if ((ld32(r + 8) & FLAGS_USABLE) != 0u) {
                cpu_add(out, ld32(r + 4));
            }
        } else if (r[0] == T_IOAPIC && elen >= 12u) {
            if (ld32(r + 4) != 0u && out->ioapics < VIBEOS_MADT_MAX_IOAPICS) {
                out->ioapic[out->ioapics].base = (uint64_t)ld32(r + 4);
                out->ioapic[out->ioapics].gsi_base = ld32(r + 8);
                out->ioapics++;
            } else {
                out->ioapics_left_out++;
            }
        } else if (r[0] == T_OVERRIDE && elen >= 12u) {
            /* Replaces the header's 32-bit address wherever it appears (#247).
             * Taken only inside the window this kernel maps. */
            const uint64_t a = (uint64_t)ld32(r + 4) | ((uint64_t)ld32(r + 8) << 32);

            if (a != 0u && a < 0x100000000ull) {
                override = a;
            } else {
                out->lapic_override_refused = 1u;
            }
        } else if (r[0] == T_ISO && elen >= 10u && out->isos < VIBEOS_MADT_MAX_ISO) {
            out->iso[out->isos].source = r[3];
            out->iso[out->isos].gsi = ld32(r + 4);
            out->iso[out->isos].flags = (uint16_t)((uint32_t)r[8] | ((uint32_t)r[9] << 8));
            out->isos++;
        }
        off += elen;
    }
    if (override != 0u) {
        out->lapic_base = override;
    }
}

int vibeos_madt_ioapic_for(const vibeos_madt_t *m, uint32_t gsi) {
    uint32_t i;
    int best = -1;

    for (i = 0; i < m->ioapics; i++) {
        if (m->ioapic[i].gsi_base <= gsi && (best < 0 || m->ioapic[i].gsi_base > m->ioapic[best].gsi_base)) {
            best = (int)i;
        }
    }
    return best;
}
