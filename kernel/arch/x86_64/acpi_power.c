/* SPDX-License-Identifier: GPL-3.0-or-later */
/* See include/vibeos/acpi_power.h. */
#include "vibeos/acpi_power.h"

static uint32_t ap_ld32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint16_t ap_port(uint32_t v) {
    return v <= 0xFFFFu ? (uint16_t)v : 0u;
}

/* The 32-bit field at `old`, or the generic address at `ext` when the table
 * reaches it and it names a port (address space 1). */
static uint16_t ap_register(const uint8_t *t, uint32_t len, uint32_t old, uint32_t ext) {
    if (len >= ext + 12u && t[ext] == 1u && ap_ld32(t + ext + 4u) != 0u && ap_ld32(t + ext + 8u) == 0u) {
        return ap_port(ap_ld32(t + ext + 4u));
    }
    return len >= old + 4u ? ap_port(ap_ld32(t + old)) : 0u;
}

void vibeos_acpi_power_parse(const uint8_t *fadt, uint32_t len, vibeos_acpi_power_t *out) {
    *out = (vibeos_acpi_power_t){0};
    if (len < 72u) {
        return;
    }
    out->dsdt = ap_ld32(fadt + 40);
    if (len >= 148u && (ap_ld32(fadt + 140) | ap_ld32(fadt + 144)) != 0u) {
        out->dsdt = (uint64_t)ap_ld32(fadt + 140) | ((uint64_t)ap_ld32(fadt + 144) << 32);
    }
    out->smi_cmd = ap_port(ap_ld32(fadt + 48));
    out->acpi_enable = fadt[52];
    out->pm1a = ap_register(fadt, len, 64u, 172u);
    out->pm1b = ap_register(fadt, len, 68u, 184u);
    /* PM1_EVT_LEN at 88, half of it status and half enable. Flag 4 says the power
     * button is a device of the DSDT's instead, which takes the interpreter. */
    if (len >= 116u && fadt[88] >= 4u && (ap_ld32(fadt + 112) & (1u << 4)) == 0u) {
        out->pm1a_evt = ap_register(fadt, len, 56u, 148u);
        out->pm1b_evt = ap_register(fadt, len, 60u, 160u);
        out->pm1_enable = out->pm1a_evt != 0u ? (uint8_t)(fadt[88] / 2u) : 0u;
    }
    /* RESET_REG at 116 and its value at 128, when flag 10 says they are used. */
    if (len >= 129u && (ap_ld32(fadt + 112) & (1u << 10)) != 0u && fadt[116] == 1u &&
        ap_ld32(fadt + 124) == 0u) {
        out->reset_port = ap_port(ap_ld32(fadt + 120));
        out->reset_value = fadt[128];
    }
}

/* One constant of the package: Zero, One or a byte. */
static int ap_const(const uint8_t *t, uint32_t len, uint32_t *at, uint8_t *v) {
    if (*at >= len) {
        return -1;
    }
    if (t[*at] == 0x0Au) {
        if (*at + 1u >= len) {
            return -1;
        }
        *v = t[*at + 1u];
        *at += 2u;
        return 0;
    }
    if (t[*at] != 0x00u && t[*at] != 0x01u) {
        return -1;
    }
    *v = t[*at];
    *at += 1u;
    return 0;
}

int vibeos_acpi_s5(const uint8_t *dsdt, uint32_t len, uint8_t *a, uint8_t *b) {
    uint32_t i;

    for (i = 37u; i + 7u < len; i++) {
        uint32_t at = i + 4u;
        uint8_t x, y;

        if (dsdt[i] != '_' || dsdt[i + 1u] != 'S' || dsdt[i + 2u] != '5' || dsdt[i + 3u] != '_') {
            continue;
        }
        /* NameOp before it, with or without the root's backslash. */
        if (dsdt[i - 1u] != 0x08u && !(dsdt[i - 1u] == '\\' && dsdt[i - 2u] == 0x08u)) {
            continue;
        }
        if (dsdt[at] != 0x12u) {   /* PackageOp */
            continue;
        }
        at++;
        at += 1u + (dsdt[at] >> 6);   /* its length, in one to four bytes */
        if (at >= len || dsdt[at] == 0u) {
            continue;
        }
        x = y = 0;
        {
            const uint8_t n = dsdt[at++];

            if (ap_const(dsdt, len, &at, &x) != 0 || (n > 1u && ap_const(dsdt, len, &at, &y) != 0)) {
                continue;
            }
        }
        *a = x & 7u;
        *b = y & 7u;
        return 0;
    }
    return -1;
}
