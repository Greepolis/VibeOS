/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ACPI's MADT, from tables written byte by byte as the specification lays them
 * out (ACPI 6.5, 5.2.12). A boot reads QEMU's own table, which this file did
 * not write; what is here is what QEMU's never has. */
#include <stdio.h>
#include <string.h>

#include "vibeos/madt.h"

static uint8_t g_t[2048];
static uint32_t g_n;
static int g_bad;

static void expect(int ok, const char *what) {
    if (!ok) {
        printf("FAIL:madt %s\n", what);
        g_bad = 1;
    }
}

static void u32(uint32_t v) {
    uint32_t i;

    for (i = 0; i < 4u; i++) {
        g_t[g_n++] = (uint8_t)(v >> (8u * i));
    }
}

static void begin(void) {
    memset(g_t, 0, sizeof(g_t));
    g_n = 36u;
    u32(0xFEE00000u);
    u32(1u);
}

static void lapic(uint8_t id, uint32_t flags) {
    g_t[g_n++] = 0; g_t[g_n++] = 8; g_t[g_n++] = id; g_t[g_n++] = id;
    u32(flags);
}

static void x2apic(uint32_t id, uint32_t flags) {
    g_t[g_n++] = 9; g_t[g_n++] = 16; g_n += 2u;
    u32(id); u32(flags); u32(id);
}

static void ioapic(uint32_t base, uint32_t gsi) {
    g_t[g_n++] = 1; g_t[g_n++] = 12; g_n += 2u;
    u32(base); u32(gsi);
}

int test_madt(void);
int test_madt(void) {
    vibeos_madt_t m;
    uint32_t i;

    begin();
    lapic(0, 1);
    lapic(1, 0);                      /* neither enabled nor able to be */
    lapic(2, 2);
    x2apic(2, 1);                     /* the same processor again */
    x2apic(7, 1);
    x2apic(8, 0);
    x2apic(300, 1);
    ioapic(0xFEC10000u, 24);          /* out of order, as the table may be */
    ioapic(0xFEC00000u, 0);
    vibeos_madt_parse(g_t, g_n, &m);
    expect(m.cpus == 3u && m.cpu[0] == 0u && m.cpu[1] == 2u && m.cpu[2] == 7u, "each usable processor once, by either entry");
    expect(m.cpus_left_out == 1u, "an id eight bits cannot name is left out, and counted");
    expect(m.ioapics == 2u && vibeos_madt_ioapic_for(&m, 0) == 1 && vibeos_madt_ioapic_for(&m, 23) == 1 &&
               vibeos_madt_ioapic_for(&m, 24) == 0 && vibeos_madt_ioapic_for(&m, 40) == 0,
           "an interrupt goes to the IO-APIC it starts on");

    begin();
    ioapic(0xFEC00000u, 0);           /* and in order */
    ioapic(0xFEC10000u, 24);
    vibeos_madt_parse(g_t, g_n, &m);
    expect(vibeos_madt_ioapic_for(&m, 23) == 0 && vibeos_madt_ioapic_for(&m, 24) == 1, "in whatever order they are listed");

    begin();
    ioapic(0xFEC10000u, 24);
    vibeos_madt_parse(g_t, g_n, &m);
    expect(vibeos_madt_ioapic_for(&m, 23) == -1 && m.cpus == 0u, "one before the first is nobody's");

    begin();
    for (i = 0; i < 40u; i++) {
        lapic((uint8_t)i, 1);
    }
    for (i = 0; i < 10u; i++) {
        ioapic(0xFEC00000u + i * 0x1000u, i * 24u);
    }
    vibeos_madt_parse(g_t, g_n, &m);
    expect(m.cpus == VIBEOS_MADT_MAX_CPUS && m.cpu[31] == 31u && m.cpus_left_out == 8u, "no more than there is room for, and how many are not");
    expect(m.ioapics == VIBEOS_MADT_MAX_IOAPICS && m.ioapics_left_out == 2u, "the same for the IO-APICs");

    begin();
    g_t[g_n++] = 2; g_t[g_n++] = 10; g_t[g_n++] = 0; g_t[g_n++] = 9;   /* line 9 on 20, level, low */
    u32(20); g_t[g_n++] = 0x0F; g_t[g_n++] = 0;
    g_t[g_n++] = 5; g_t[g_n++] = 12; g_n += 2u; u32(0xFEE10000u); u32(0);
    g_t[g_n++] = 5; g_t[g_n++] = 12; g_n += 2u; u32(0); u32(1);
    vibeos_madt_parse(g_t, g_n, &m);
    expect(m.isos == 1u && m.iso[0].source == 9u && m.iso[0].gsi == 20u && m.iso[0].flags == 0x0Fu, "a line that arrives elsewhere");
    expect(m.lapic_base == 0xFEE10000ull && m.lapic_override_refused == 1u, "the 64-bit address, where this kernel can reach it");

    begin();
    lapic(0, 1);
    lapic(1, 1);
    vibeos_madt_parse(g_t, g_n - 1u, &m);
    expect(m.cpus == 1u, "a record past the table's end is not read");
    begin();
    g_t[g_n++] = 0; g_t[g_n++] = 0;
    lapic(1, 1);
    vibeos_madt_parse(g_t, g_n, &m);
    expect(m.cpus == 0u, "nor is a table with a record of no length walked for ever");
    vibeos_madt_parse(g_t, 40u, &m);
    expect(m.cpus == 0u && m.lapic_base == 0xFEE00000ull, "nor one shorter than its own header");
    return g_bad ? -1 : 0;
}
