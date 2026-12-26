/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The PCI functions on the machine, read once (#163).
 *
 * Three drivers - virtio-blk, virtio-net and AHCI - each walked all 256 buses
 * and 32 slots of configuration space on their own, twenty-four thousand
 * port-I/O reads before the hardware was ready, to find the same topology three
 * times. The first driver to ask reads it here, and every driver looks through
 * the table: the vendor and device, the class, and where each function is, so
 * that a driver still reads and writes its own function's registers itself.
 *
 * Read at bring-up on one core, before anything else asks, so the table needs
 * no lock; and a function that appears later (hot-plug) is not something this
 * kernel handles anyway. */
#include <stdint.h>
#include "arch_hw_internal.h"
#include "vibeos/arch_x86_64.h"
#include "vibeos/mcfg.h"

#define PCI_ADDR 0xCF8u
#define PCI_DATA 0xCFCu

static hw_pci_fn_t g_pci[HW_PCI_MAX];   /* quota: none - the machine's own devices, read once */
static uint32_t g_pci_n;
static uint32_t g_pci_dropped;   /* functions past HW_PCI_MAX, said at the end of the scan */
static int g_pci_read;
static hw_lock_t g_pci_cfg_lock;
static vibeos_mcfg_t g_pci_mcfg;   /* what the firmware says; g_pci_ecam once it was believed */
static vibeos_mcfg_t g_pci_ecam;   /* written on one core, before the first driver looks */

static void pci_outl(uint16_t port, uint32_t v) {
    __asm__ __volatile__("outl %0, %1" : : "a"(v), "Nd"(port));
}

static uint32_t pci_inl(uint16_t port) {
    uint32_t v;
    __asm__ __volatile__("inl %1, %0" : "=a"(v) : "Nd"(port));
    return v;
}

static uint32_t pci_addr(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t off) {
    return 0x80000000u | ((uint32_t)bus << 16) | ((uint32_t)dev << 11) | ((uint32_t)fn << 8) |
           (off & 0xFCu);
}

static volatile uint32_t *pci_mem(const vibeos_mcfg_t *m, uint8_t bus, uint8_t dev, uint8_t fn, uint8_t off) {
    return (volatile uint32_t *)(uintptr_t)vibeos_mcfg_reg(m, bus, dev, fn, off);
}

/* One access, so no lock: nothing is shared between two of them. */
uint32_t hw_pci_cfg_read(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t off) {
    volatile uint32_t *reg = pci_mem(&g_pci_ecam, bus, dev, fn, off);
    uint32_t v;

    if (reg) {
        return *reg;
    }
    hw_spin_lock(&g_pci_cfg_lock);
    pci_outl(PCI_ADDR, pci_addr(bus, dev, fn, off));
    v = pci_inl(PCI_DATA);
    hw_spin_unlock(&g_pci_cfg_lock);
    return v;
}

void hw_pci_cfg_write(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t off, uint32_t val) {
    volatile uint32_t *reg = pci_mem(&g_pci_ecam, bus, dev, fn, off);

    if (reg) {
        *reg = val;
        return;
    }
    hw_spin_lock(&g_pci_cfg_lock);
    pci_outl(PCI_ADDR, pci_addr(bus, dev, fn, off));
    pci_outl(PCI_DATA, val);
    hw_spin_unlock(&g_pci_cfg_lock);
}

static uint32_t pci_cfg(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t off) {
    return hw_pci_cfg_read(bus, dev, fn, off);
}

void vibeos_x86_64_pci_mcfg(const uint8_t *mcfg, uint32_t len) {
    vibeos_mcfg_parse(mcfg, len, VIBEOS_HW_IDENTITY_LIMIT, &g_pci_mcfg);
}

/* Use the window the firmware described, if it is one: tables that name an
 * address where nothing answers, or something else does, have shipped. Every
 * device of bus 0 has to be read the same through it as through the ports. */
static void pci_try_ecam(void) {
    const char *why = "no MCFG window below 4 GiB";
    uint32_t dev, seen = 0;

    if (g_pci_mcfg.base != 0u) {
        vibeos_x86_64_mark_uncacheable(g_pci_mcfg.base, (uint64_t)g_pci_mcfg.buses << 20);
        for (dev = 0; dev < 32u; dev++) {
            const uint32_t id = pci_cfg(0, (uint8_t)dev, 0, 0x00);

            if (*pci_mem(&g_pci_mcfg, 0, (uint8_t)dev, 0, 0x00) != id) {
                break;
            }
            seen += (id & 0xFFFFu) != 0xFFFFu;
        }
        if (dev == 32u && seen != 0u) {
            g_pci_ecam = g_pci_mcfg;
        } else {
            why = "the MCFG window does not answer as the ports do";
        }
    }
    vibeos_x86_64_serial_lock();
    if (g_pci_ecam.base != 0u) {
        vibeos_x86_64_serial_puts("[PCI] configuration space in memory: base=0x");
        vibeos_x86_64_serial_print_hex(g_pci_ecam.base);
        vibeos_x86_64_serial_puts(" buses=0x");
        vibeos_x86_64_serial_print_hex(g_pci_ecam.buses);
        vibeos_x86_64_serial_puts("\n");
    } else {
        vibeos_x86_64_serial_puts("[PCI] configuration space through the ports: ");
        vibeos_x86_64_serial_puts(why);
        vibeos_x86_64_serial_puts("\n");
    }
    vibeos_x86_64_serial_unlock();
}

static void pci_scan(void) {
    uint32_t bus, dev, fn;

    g_pci_read = 1;
    pci_try_ecam();
    for (bus = 0; bus < 256u; bus++) {
        for (dev = 0; dev < 32u; dev++) {
            uint32_t id0 = pci_cfg((uint8_t)bus, (uint8_t)dev, 0, 0x00);
            /* Header type bit 7: the other seven functions exist only for a
             * multi-function device; a single one answers for all eight. */
            uint32_t fns;

            if ((id0 & 0xFFFFu) == 0xFFFFu) {
                continue;
            }
            fns = (pci_cfg((uint8_t)bus, (uint8_t)dev, 0, 0x0C) & 0x00800000u) ? 8u : 1u;
            for (fn = 0; fn < fns; fn++) {
                uint32_t id = fn == 0u ? id0 : pci_cfg((uint8_t)bus, (uint8_t)dev, (uint8_t)fn, 0x00);

                if ((id & 0xFFFFu) == 0xFFFFu) {
                    continue;
                }
                if (g_pci_n >= HW_PCI_MAX) {
                    g_pci_dropped++;   /* counted and said, not silently cut (M-205) */
                    continue;
                }
                g_pci[g_pci_n].bus = (uint8_t)bus;
                g_pci[g_pci_n].dev = (uint8_t)dev;
                g_pci[g_pci_n].fn = (uint8_t)fn;
                g_pci[g_pci_n].id = id;
                g_pci[g_pci_n].cls = pci_cfg((uint8_t)bus, (uint8_t)dev, (uint8_t)fn, 0x08);
                g_pci_n++;
            }
        }
    }
    if (g_pci_dropped != 0u) {
        vibeos_x86_64_serial_lock();
        vibeos_x86_64_serial_puts("[PCI] table full: functions not listed=0x");
        vibeos_x86_64_serial_print_hex(g_pci_dropped);
        vibeos_x86_64_serial_puts("\n");
        vibeos_x86_64_serial_unlock();
    }
}

uint32_t hw_pci_count(void) {
    if (!g_pci_read) {
        pci_scan();
    }
    return g_pci_n;
}

const hw_pci_fn_t *hw_pci_at(uint32_t i) {
    return i < hw_pci_count() ? &g_pci[i] : 0;
}
