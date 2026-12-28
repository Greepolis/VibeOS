/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Turning the machine off and restarting it.
 *
 * The registers come from ACPI's tables and are read once, at boot, under the
 * kernel's own page tables: a program's mappings may cover the addresses the
 * tables are at by the time somebody asks (docs/abi/, the low window).
 *
 * The volumes are let go of first, all of them. What was not written then is
 * not written: after that line nothing may write. */
#include <stdint.h>

#include "vibeos/acpi_power.h"
#include "vibeos/arch_x86_64.h"
#include "vibeos/vfs.h"

static vibeos_acpi_power_t g_power;
static uint8_t g_s5a, g_s5b;
static int g_s5_known;

static inline void pw_outb(uint16_t p, uint8_t v) { __asm__ __volatile__("outb %0,%1" : : "a"(v), "Nd"(p)); }
static inline void pw_outw(uint16_t p, uint16_t v) { __asm__ __volatile__("outw %0,%1" : : "a"(v), "Nd"(p)); }
static inline uint8_t pw_inb(uint16_t p) {
    uint8_t v;
    __asm__ __volatile__("inb %1,%0" : "=a"(v) : "Nd"(p));
    return v;
}
static inline uint16_t pw_inw(uint16_t p) {
    uint16_t v;
    __asm__ __volatile__("inw %1,%0" : "=a"(v) : "Nd"(p));
    return v;
}

void vibeos_x86_64_power_tables(const uint8_t *fadt, uint32_t len, uint64_t (*table)(uint64_t addr)) {
    uint64_t dlen;

    vibeos_acpi_power_parse(fadt, len, &g_power);
    dlen = table(g_power.dsdt);
    g_s5_known = dlen != 0u && g_power.pm1a != 0u &&
                 vibeos_acpi_s5((const uint8_t *)(uintptr_t)g_power.dsdt, (uint32_t)dlen, &g_s5a, &g_s5b) == 0;
    vibeos_x86_64_serial_lock();
    vibeos_x86_64_serial_puts("[ACPI] power: off=");
    vibeos_x86_64_serial_puts(g_s5_known ? "yes" : "NO");
    vibeos_x86_64_serial_puts(" pm1a=0x");
    vibeos_x86_64_serial_print_hex(g_power.pm1a);
    vibeos_x86_64_serial_puts(" s5=0x");
    vibeos_x86_64_serial_print_hex(g_s5a);
    vibeos_x86_64_serial_puts(" reset=0x");
    vibeos_x86_64_serial_print_hex(g_power.reset_port);
    vibeos_x86_64_serial_puts("\n");
    vibeos_x86_64_serial_unlock();
}

/* A port read is some hundred nanoseconds on hardware and far more under a
 * hypervisor: long enough here, where nothing else is left to do. */
static void pw_wait(uint32_t reads) {
    while (reads--) {
        (void)pw_inb(0x80u);
    }
}

static void pw_off(void) {
    uint32_t i;

    if (!g_s5_known) {
        return;
    }
    /* The firmware hands the register over when asked, on a machine that
     * booted with it in System Management Mode's hands (SCI_EN clear). */
    if ((pw_inw(g_power.pm1a) & 1u) == 0u && g_power.smi_cmd != 0u && g_power.acpi_enable != 0u) {
        pw_outb(g_power.smi_cmd, g_power.acpi_enable);
        for (i = 0; i < 1000u && (pw_inw(g_power.pm1a) & 1u) == 0u; i++) {
            pw_wait(1000u);
        }
    }
    /* SLP_TYP in bits 10 to 12, SLP_EN in 13. */
    pw_outw(g_power.pm1a, (uint16_t)((pw_inw(g_power.pm1a) & ~0x3C00u) | ((uint32_t)g_s5a << 10) | 0x2000u));
    if (g_power.pm1b != 0u) {
        pw_outw(g_power.pm1b, (uint16_t)((pw_inw(g_power.pm1b) & ~0x3C00u) | ((uint32_t)g_s5b << 10) | 0x2000u));
    }
    pw_wait(1000000u);
}

static void pw_restart(void) {
    uint32_t i;

    if (g_power.reset_port != 0u) {
        pw_outb(g_power.reset_port, g_power.reset_value);
        pw_wait(100000u);
    }
    pw_outb(0xCF9u, 0x02u);   /* the chipset's own reset, where there is one */
    pw_outb(0xCF9u, 0x06u);
    pw_wait(100000u);
    for (i = 0; i < 1000u && (pw_inb(0x64u) & 2u) != 0u; i++) {
        pw_wait(100u);
    }
    pw_outb(0x64u, 0xFEu);    /* the keyboard controller's line to the reset pin */
    pw_wait(100000u);
}

void vibeos_x86_64_machine_end(int how) {
    __asm__ __volatile__("cli" ::: "memory");
    vibeos_x86_64_serial_puts(how == VIBEOS_POWER_OFF       ? "[POWER] off\n"
                              : how == VIBEOS_POWER_RESTART ? "[POWER] restart\n"
                                                            : "[POWER] halt\n");
    if (how == VIBEOS_POWER_OFF) {
        pw_off();
    } else if (how == VIBEOS_POWER_RESTART) {
        pw_restart();
    }
    vibeos_x86_64_serial_puts("[POWER] stopped; it is safe to turn the machine off\n");
    for (;;) {
        __asm__ __volatile__("cli; hlt");
    }
}

void vibeos_x86_64_power(int how) {
    uint32_t asked = 0, clean = 0;

    vibeos_fs_shutdown_all(&asked, &clean);
    vibeos_x86_64_serial_lock();
    vibeos_x86_64_serial_puts("[FS] SHUTDOWN volumes=0x");
    vibeos_x86_64_serial_print_hex(asked);
    vibeos_x86_64_serial_puts(" clean=0x");
    vibeos_x86_64_serial_print_hex(clean);
    vibeos_x86_64_serial_puts("\n");
    vibeos_x86_64_serial_unlock();
    vibeos_x86_64_machine_end(how);
}
