/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The interrupt topology firmware describes in ACPI's MADT: the processors,
 * the IO-APICs and the ISA lines that arrive somewhere else.
 *
 * Read here and not in the APIC driver so that tables no machine at hand has -
 * two IO-APICs, x2APIC entries, a record running off the end - can be tried on
 * the host (M-201). */
#ifndef VIBEOS_MADT_H
#define VIBEOS_MADT_H

#include <stdint.h>

#define VIBEOS_MADT_MAX_CPUS    32u   /* as many as an affinity mask has bits */
#define VIBEOS_MADT_MAX_IOAPICS 8u
#define VIBEOS_MADT_MAX_ISO     16u

typedef struct {
    uint32_t gsi;     /* the global interrupt the ISA line arrives on */
    uint16_t flags;   /* polarity and trigger mode */
    uint8_t source;   /* the ISA line */
} vibeos_madt_iso_t;

typedef struct {
    uint64_t lapic_base;
    uint32_t cpus;
    uint32_t cpu[VIBEOS_MADT_MAX_CPUS];   /* local APIC ids, in the table's order */
    uint32_t cpus_left_out;               /* past the array, or with an id only x2APIC mode reaches */
    uint32_t ioapics;
    struct {
        uint64_t base;
        uint32_t gsi_base;                /* the global interrupt of its first pin */
    } ioapic[VIBEOS_MADT_MAX_IOAPICS];
    uint32_t ioapics_left_out;
    uint32_t isos;
    vibeos_madt_iso_t iso[VIBEOS_MADT_MAX_ISO];
    uint32_t lapic_override_refused;      /* a 64-bit address above the 4 GiB this kernel maps */
} vibeos_madt_t;

/* Fill `out` from the table of `len` bytes, its header included. A record that
 * does not fit what is left ends the walk. */
void vibeos_madt_parse(const uint8_t *madt, uint32_t len, vibeos_madt_t *out);

/* The IO-APIC `gsi` belongs to: the one with the highest first interrupt not
 * past it. Whether it has that many pins only the chip can say. -1: none. */
int vibeos_madt_ioapic_for(const vibeos_madt_t *m, uint32_t gsi);

#endif
