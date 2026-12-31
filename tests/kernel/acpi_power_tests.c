/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The FADT's power registers and the DSDT's S5, from bytes laid out as the
 * specification has them (ACPI 6.5, 5.2.9 and 20.2). QEMU's and VirtualBox's
 * own tables are read by verify-first-boot.py's poweroff. */
#include <stdio.h>
#include <string.h>

#include "vibeos/acpi_power.h"

static int g_bad;

static void expect(int ok, const char *what) {
    if (!ok) {
        printf("FAIL:acpi_power %s\n", what);
        g_bad = 1;
    }
}

static void put32(uint8_t *t, uint32_t at, uint32_t v) {
    t[at] = (uint8_t)v;
    t[at + 1] = (uint8_t)(v >> 8);
    t[at + 2] = (uint8_t)(v >> 16);
    t[at + 3] = (uint8_t)(v >> 24);
}

static int s5(const char *bytes, uint32_t n, uint8_t *a, uint8_t *b) {
    uint8_t t[128];

    memset(t, 0x5B, sizeof(t));
    memcpy(t + 40, bytes, n);
    return vibeos_acpi_s5(t, 40u + n, a, b);
}

int test_acpi_power(void);
int test_acpi_power(void) {
    uint8_t t[244], a = 9, b = 9;
    vibeos_acpi_power_t p;

    memset(t, 0, sizeof(t));
    put32(t, 40, 0x7FE00000u);
    put32(t, 48, 0xB2u);
    t[52] = 0xF1u;
    put32(t, 56, 0x600u);
    t[88] = 4u;
    put32(t, 64, 0x604u);
    put32(t, 112, 1u << 10);
    t[116] = 1u;
    put32(t, 120, 0xCF9u);
    t[128] = 0x0Fu;
    vibeos_acpi_power_parse(t, 129u, &p);
    expect(p.pm1a == 0x604u && p.pm1b == 0u && p.smi_cmd == 0xB2u && p.acpi_enable == 0xF1u && p.dsdt == 0x7FE00000u,
           "the first version's fields");
    expect(p.reset_port == 0xCF9u && p.reset_value == 0x0Fu, "the reset register");
    expect(p.pm1a_evt == 0x600u && p.pm1b_evt == 0u && p.pm1_enable == 2u, "the event block, and its enable register");
    put32(t, 112, 1u << 4);
    vibeos_acpi_power_parse(t, 129u, &p);
    expect(p.pm1a_evt == 0u && p.pm1_enable == 0u, "a power button that is a device of its own is not in PM1");
    put32(t, 112, 1u << 10);
    put32(t, 140, 0x1000u);
    put32(t, 144, 1u);
    t[172] = 1u;
    put32(t, 176, 0x4004u);
    vibeos_acpi_power_parse(t, 244u, &p);
    expect(p.pm1a == 0x4004u && p.dsdt == 0x100001000ull, "the extended fields win");
    t[172] = 0u;    /* in memory, not a port */
    put32(t, 112, 0u);
    vibeos_acpi_power_parse(t, 244u, &p);
    expect(p.pm1a == 0x604u && p.reset_port == 0u, "a register in memory is not a port; an unused reset is none");
    vibeos_acpi_power_parse(t, 60u, &p);
    expect(p.pm1a == 0u && p.dsdt == 0u, "a table cut short names nothing");

    expect(s5("\x08_S5_\x12\x06\x04\x0A\x05\x0A\x03\x00\x00", 14, &a, &b) == 0 && a == 5 && b == 3, "bytes");
    expect(s5("\x08\\_S5_\x12\x06\x04\x00\x00\x00\x00", 13, &a, &b) == 0 && a == 0 && b == 0, "zeros, from the root");
    expect(s5("\x08_S5_\x12\x47\x01\x04\x01\x01\x00\x00", 13, &a, &b) == 0 && a == 1 && b == 1, "a length in two bytes");
    expect(s5("\x08_S5_\x12\x04\x01\x0A\x07", 10, &a, &b) == 0 && a == 7 && b == 0, "one element for both");
    expect(s5("\x10_S5_\x12\x06\x04\x0A\x05\x0A\x05\x00\x00", 14, &a, &b) == -1, "a mention is not the definition");
    expect(s5("\x08_S5_\x12\x06\x04\x0A", 9, &a, &b) == -1, "a package cut by the table's end");
    expect(s5("\x08_S4_\x12\x06\x04\x0A\x05\x0A\x05\x00\x00", 14, &a, &b) == -1, "another state");
    return g_bad ? -1 : 0;
}
