/* SPDX-License-Identifier: GPL-3.0-or-later */
/* How firmware says the machine is turned off and restarted: ACPI's FADT, and
 * the one object of the DSDT that names the sleep state S5 (ACPI 6.5, 5.2.9,
 * 4.8.3 and 7.4.2). Read apart from the ports, as the MADT is, so that a table
 * no machine at hand has can be tried on the host. */
#ifndef VIBEOS_ACPI_POWER_H
#define VIBEOS_ACPI_POWER_H

#include <stdint.h>

typedef struct {
    uint16_t pm1a, pm1b;    /* the PM1 control registers' ports, 0 for none */
    uint16_t pm1a_evt, pm1b_evt;   /* the PM1 event blocks' ports: a status register ... */
    uint8_t pm1_enable;     /* ... and this many bytes on, its enable register; 0: no fixed power button */
    uint16_t smi_cmd;       /* the port that takes `acpi_enable`, 0 for none */
    uint8_t acpi_enable;
    uint64_t dsdt;
    uint16_t reset_port;    /* 0: no reset register, or one that is no port */
    uint8_t reset_value;
} vibeos_acpi_power_t;

/* `len` bytes of FADT, its header included; what it does not reach stays 0. */
void vibeos_acpi_power_parse(const uint8_t *fadt, uint32_t len, vibeos_acpi_power_t *out);

/* The sleep types of S5 for the two registers, out of the DSDT's \_S5 package:
 * 0, or -1 when the table names none this can read. The table is AML; this
 * looks for the one name rather than running it, and takes it only where a
 * name is being defined as a package of constants. */
int vibeos_acpi_s5(const uint8_t *dsdt, uint32_t len, uint8_t *a, uint8_t *b);

#endif
