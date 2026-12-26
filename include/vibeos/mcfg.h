/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Where PCI configuration space is in memory (ECAM), as ACPI's MCFG table says
 * it. Portable: no register is touched, so tests/kernel/mcfg_tests.c feeds it
 * tables written byte by byte. */
#ifndef VIBEOS_MCFG_H
#define VIBEOS_MCFG_H

#include <stdint.h>

typedef struct {
    uint64_t base;     /* bus 0's first function; 0: the firmware describes none that can be used */
    uint32_t buses;    /* how many from bus 0 are there */
} vibeos_mcfg_t;

/* Fill `out` from the table of `len` bytes, its header included: the window of
 * segment 0 that begins at bus 0, cut to the buses that lie below `limit`, the
 * end of the memory the caller can reach. */
void vibeos_mcfg_parse(const uint8_t *mcfg, uint32_t len, uint64_t limit, vibeos_mcfg_t *out);

/* The address of a function's register, or 0 where the window has none. */
uint64_t vibeos_mcfg_reg(const vibeos_mcfg_t *m, uint32_t bus, uint32_t dev, uint32_t fn, uint32_t off);

#endif
