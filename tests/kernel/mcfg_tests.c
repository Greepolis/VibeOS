/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ACPI's MCFG, from tables written byte by byte as the PCI Firmware
 * Specification lays them out (3.3, 4.1.2). A boot reads QEMU's own, which
 * this file did not write, and compares what it leads to with what the ports
 * answer. */
#include <stdio.h>
#include <string.h>

#include "vibeos/mcfg.h"

static uint8_t g_t[256];
static uint32_t g_n;
static int g_bad;

static void expect(int ok, const char *what) {
    if (!ok) {
        printf("FAIL:mcfg %s\n", what);
        g_bad = 1;
    }
}

static void begin(void) {
    memset(g_t, 0xA5, sizeof(g_t));   /* reserved bytes mean nothing, zero or not */
    g_n = 44u;
}

static void window(uint64_t base, uint32_t segment, uint8_t first, uint8_t last) {
    uint32_t i;

    for (i = 0; i < 8u; i++) {
        g_t[g_n + i] = (uint8_t)(base >> (8u * i));
    }
    g_t[g_n + 8u] = (uint8_t)segment;
    g_t[g_n + 9u] = (uint8_t)(segment >> 8);
    g_t[g_n + 10u] = first;
    g_t[g_n + 11u] = last;
    g_n += 16u;
}

int test_mcfg(void);
int test_mcfg(void) {
    const uint64_t top = 0x100000000ull;
    vibeos_mcfg_t m;

    begin();
    window(0xE0000000u, 0, 0, 255);
    vibeos_mcfg_parse(g_t, g_n, top, &m);
    expect(m.base == 0xE0000000ull && m.buses == 256u, "every bus of the one window");
    expect(vibeos_mcfg_reg(&m, 0, 0, 0, 0) == 0xE0000000ull &&
               vibeos_mcfg_reg(&m, 1, 2, 3, 0x46u) == 0xE0113044ull &&
               vibeos_mcfg_reg(&m, 255, 31, 7, 0xFFCu) == 0xEFFFFFFCull,
           "a bus is a megabyte, a device 32 KiB, a function 4 KiB, a register four bytes");
    expect(vibeos_mcfg_reg(&m, 256, 0, 0, 0) == 0u && vibeos_mcfg_reg(&m, 0, 32, 0, 0) == 0u &&
               vibeos_mcfg_reg(&m, 0, 0, 8, 0) == 0u && vibeos_mcfg_reg(&m, 0, 0, 0, 4096) == 0u,
           "and past the last of each there is nothing");

    begin();
    window(0xD0000000u, 1, 0, 255);
    window(0xC0000000u, 0, 64, 127);
    window(0xB0000000u, 0, 0, 63);
    vibeos_mcfg_parse(g_t, g_n, top, &m);
    expect(m.base == 0xB0000000ull && m.buses == 64u && vibeos_mcfg_reg(&m, 64, 0, 0, 0) == 0u,
           "segment 0 from bus 0, not another segment's window nor a later one of its own");

    begin();
    window(0xF8000000u, 0, 0, 255);
    vibeos_mcfg_parse(g_t, g_n, top, &m);
    expect(m.buses == 128u, "only the buses below what can be reached");
    begin();
    window(0x2000000000ull, 0, 0, 255);
    vibeos_mcfg_parse(g_t, g_n, top, &m);
    expect(m.base == 0u && vibeos_mcfg_reg(&m, 0, 0, 0, 0) == 0u, "none at all above it");
    begin();
    window(0, 0, 0, 255);
    window(0xE0001000u, 0, 0, 255);
    vibeos_mcfg_parse(g_t, g_n, top, &m);
    expect(m.base == 0u, "nor at address zero, nor one no bus could begin at");

    begin();
    window(0xE0000000u, 0, 0, 255);
    vibeos_mcfg_parse(g_t, g_n - 1u, top, &m);
    expect(m.base == 0u, "a window the table ends inside is not read");
    vibeos_mcfg_parse(g_t, 20u, top, &m);
    expect(m.base == 0u, "nor is a table shorter than its header");
    return g_bad ? -1 : 0;
}
