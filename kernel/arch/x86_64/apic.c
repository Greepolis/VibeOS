/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ACPI discovery + local/IO APIC + SMP application-processor startup.
 *
 * This replaces the legacy 8259 PIC / PIT pair with the interrupt hardware a
 * modern x86-64 machine actually uses:
 *
 *   - ACPI: the RSDP handed over by the bootloader leads to the MADT, which
 *     lists every CPU's local-APIC id, the IO-APIC, and the ISA interrupt
 *     source overrides.
 *   - Local APIC: per-CPU interrupt controller. Provides the EOI register and
 *     a per-CPU periodic timer (calibrated against the PIT) that drives
 *     preemption independently on every core.
 *   - IO-APIC: routes external (ISA/PCI) interrupts to a chosen vector on a
 *     chosen CPU. The keyboard IRQ moves here from the PIC.
 *   - SMP: application processors are woken with INIT-SIPI-SIPI and enter a
 *     real-mode trampoline (ap_boot.S) that walks them through protected mode
 *     into long mode on the kernel's own page tables.
 *
 * Image-only: never linked into host tests.
 */

#include <stdint.h>

#include "vibeos/arch_x86_64.h"

/* ---- port I/O ------------------------------------------------------------ */

static inline void ap_outb(uint16_t p, uint8_t v) {
    __asm__ __volatile__("outb %0,%1" : : "a"(v), "Nd"(p));
}
static inline uint8_t ap_inb(uint16_t p) {
    uint8_t v;
    __asm__ __volatile__("inb %1,%0" : "=a"(v) : "Nd"(p));
    return v;
}
static inline uint32_t ap_inl(uint16_t p) {
    uint32_t v;
    __asm__ __volatile__("inl %1,%0" : "=a"(v) : "Nd"(p));
    return v;
}

/* ---- the ACPI PM timer ---------------------------------------------------- */

/* A free-running counter at 3.579545 MHz that the FADT describes, 24 or 32
 * bits wide. It is the machine's time reference here: the LAPIC timer is
 * calibrated against it, and the short delays of AP start-up are measured on
 * it. PIT channel 2 did both before, and under VirtualBox it is not a clock -
 * its output stopped rising once an AP ran, and the LAPIC calibration it gave
 * varied more than fourfold between boots, so time ran at the wrong rate.
 * The PIT stays as the fallback for a FADT that names no timer. */
#define PM_TIMER_HZ 3579545u

static uint16_t g_pm_port;      /* 0: none described */
static uint32_t g_pm_mask;      /* 0xFFFFFF, or 0xFFFFFFFF with TMR_VAL_EXT */

static void acpi_parse_fadt(const uint8_t *fadt, uint32_t len);

/* Ticks of the PM timer between two reads, across one wrap. */
static uint32_t pm_since(uint32_t from) {
    return (ap_inl(g_pm_port) - from) & g_pm_mask;
}

/* ---- MMIO ---------------------------------------------------------------- */

static inline uint32_t mmio_read32(uint64_t addr) {
    return *(volatile uint32_t *)(uintptr_t)addr;
}
static inline void mmio_write32(uint64_t addr, uint32_t val) {
    *(volatile uint32_t *)(uintptr_t)addr = val;
}

/* ---- ACPI tables --------------------------------------------------------- */

#define MADT_TYPE_LAPIC 0u
#define MADT_TYPE_IOAPIC 1u
#define MADT_TYPE_ISO 2u
#define MADT_TYPE_LAPIC_OVERRIDE 5u   /* 64-bit local APIC address (#247) */

#define VIBEOS_APIC_MAX_CPUS 8u
#define VIBEOS_APIC_MAX_ISO 16u

typedef struct {
    uint8_t source;   /* ISA IRQ number      */
    uint32_t gsi;     /* global system interrupt it actually arrives on */
    uint16_t flags;   /* polarity / trigger mode */
} apic_iso_t;

static uint32_t g_lapic_ids[VIBEOS_APIC_MAX_CPUS];
static uint32_t g_cpu_count;
static uint64_t g_lapic_base = 0xFEE00000ull;
static uint64_t g_ioapic_base;
static uint32_t g_ioapic_gsi_base;
/* quota: none - the machine's own hardware; no program adds one. */
static apic_iso_t g_iso[VIBEOS_APIC_MAX_ISO];
static uint32_t g_iso_count;
static int g_acpi_ok;
static uint64_t g_lapic_override;   /* MADT type 5, 0 when none (#247) */

static int sig_eq(const uint8_t *p, const char *sig, uint32_t n) {
    uint32_t i;
    for (i = 0; i < n; i++) {
        if (p[i] != (uint8_t)sig[i]) {
            return 0;
        }
    }
    return 1;
}

static uint8_t checksum(const uint8_t *p, uint32_t len) {
    uint8_t sum = 0;
    uint32_t i;
    for (i = 0; i < len; i++) {
        sum = (uint8_t)(sum + p[i]);
    }
    return sum;
}

/* Read a possibly-unaligned little-endian field out of a firmware table. */
static uint32_t ld32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}
static uint64_t ld64(const uint8_t *p) {
    return (uint64_t)ld32(p) | ((uint64_t)ld32(p + 4) << 32);
}

/* The largest table this trusts. Real MADTs and FADTs are a few hundred
 * bytes; the bound is what keeps a corrupt length from walking the identity
 * map (#246). */
#define ACPI_TABLE_MAX (1u << 20)

/* A firmware table at `addr`, entirely below 4 GiB, with a length that holds
 * its own header and no more than ACPI_TABLE_MAX: its length, or 0 when it is
 * not one (#246). `sig` is the signature it must have, or 0 for any. The
 * header is read only once the 36 bytes are known to be inside the window.
 *
 * A checksum that does not add up is reported and the table still used, as
 * Linux does: firmware that ships one is common enough that refusing it
 * would leave such a machine with one CPU and no interrupt routing. The
 * lengths are what keep the walk inside the table; those are refused. */
static uint32_t acpi_table_len(uint64_t addr, const char *sig) {
    const uint8_t *t;
    uint32_t len;

    if (addr == 0u || addr > 0x100000000ull - 36u) {
        return 0;
    }
    t = (const uint8_t *)(uintptr_t)addr;
    if (sig && !sig_eq(t, sig, 4)) {
        return 0;
    }
    len = ld32(t + 4);
    if (len < 36u || len > ACPI_TABLE_MAX || addr + len > 0x100000000ull) {
        vibeos_x86_64_serial_lock();
        vibeos_x86_64_serial_puts("[ACPI] table length out of range, ignored: addr=0x");
        vibeos_x86_64_serial_print_hex(addr);
        vibeos_x86_64_serial_puts(" len=0x");
        vibeos_x86_64_serial_print_hex(len);
        vibeos_x86_64_serial_puts("\n");
        vibeos_x86_64_serial_unlock();
        return 0;
    }
    if (checksum(t, len) != 0u) {
        vibeos_x86_64_serial_lock();
        vibeos_x86_64_serial_puts("[ACPI] table checksum wrong, used anyway: addr=0x");
        vibeos_x86_64_serial_print_hex(addr);
        vibeos_x86_64_serial_puts("\n");
        vibeos_x86_64_serial_unlock();
    }
    return len;
}

static void apic_parse_madt(const uint8_t *madt, uint32_t len) {
    uint32_t off = 44;

    if (len < 44u) {
        return;   /* no room for the local APIC address and flags */
    }
    g_lapic_base = (uint64_t)ld32(madt + 36);
    while (off <= len && len - off >= 2u) {
        uint8_t type = madt[off];
        uint8_t elen = madt[off + 1];
        if (elen < 2u || elen > len - off) {
            break;
        }
        if (type == MADT_TYPE_LAPIC && elen >= 8u) {
            uint32_t flags = ld32(madt + off + 4);
            /* bit0 = enabled, bit1 = online-capable; either can be started. */
            if ((flags & 3u) != 0u && g_cpu_count < VIBEOS_APIC_MAX_CPUS) {
                g_lapic_ids[g_cpu_count++] = madt[off + 3];
            }
        } else if (type == MADT_TYPE_IOAPIC && elen >= 12u) {
            if (g_ioapic_base == 0u) {
                g_ioapic_base = (uint64_t)ld32(madt + off + 4);
                g_ioapic_gsi_base = ld32(madt + off + 8);
            }
        } else if (type == MADT_TYPE_LAPIC_OVERRIDE && elen >= 12u) {
            /* The 64-bit local APIC address, which replaces the 32-bit one in
             * the header wherever it appears (#247). Taken only inside the
             * window this kernel maps; a firmware that moves it above 4 GiB
             * keeps the header's address, said so rather than faulting. */
            uint64_t a = ld64(madt + off + 4);
            if (a != 0u && a < 0x100000000ull) {
                g_lapic_override = a;
            } else {
                vibeos_x86_64_serial_puts("[ACPI] local APIC override above 4 GiB ignored\n");
            }
        } else if (type == MADT_TYPE_ISO && elen >= 10u) {
            if (g_iso_count < VIBEOS_APIC_MAX_ISO) {
                g_iso[g_iso_count].source = madt[off + 3];
                g_iso[g_iso_count].gsi = ld32(madt + off + 4);
                g_iso[g_iso_count].flags =
                    (uint16_t)((uint16_t)madt[off + 8] | ((uint16_t)madt[off + 9] << 8));
                g_iso_count++;
            }
        }
        off += elen;
    }
    if (g_lapic_override != 0u) {
        g_lapic_base = g_lapic_override;
    }
}

/* Walk RSDP -> XSDT/RSDT -> MADT. Firmware tables live in ACPI-reclaimable
 * memory below 4 GiB, which the kernel identity-maps, so they can be read
 * directly. */
int vibeos_x86_64_acpi_init(uint64_t rsdp_addr) {
    const uint8_t *rsdp;
    const uint8_t *sdt = 0;
    uint32_t entry_size = 4;
    uint32_t sdt_len, i, entries;

    g_cpu_count = 0;
    g_ioapic_base = 0;
    g_iso_count = 0;
    g_lapic_override = 0;

    if (rsdp_addr == 0u || rsdp_addr >= 0x100000000ull) {
        vibeos_x86_64_serial_puts("[ACPI] no usable RSDP from firmware: 0x");
        vibeos_x86_64_serial_print_hex(rsdp_addr);
        vibeos_x86_64_serial_puts("\n");
        return -1;
    }
    rsdp = (const uint8_t *)(uintptr_t)rsdp_addr;
    if (!sig_eq(rsdp, "RSD PTR ", 8) || checksum(rsdp, 20) != 0u) {
        vibeos_x86_64_serial_puts("[ACPI] RSDP failed validation\n");
        return -1;
    }

    /* ACPI 2.0+: prefer the 64-bit XSDT - but only from an extended RSDP
     * whose own length and checksum hold; otherwise the RSDT, which the
     * legacy checksum above already covered (#246). */
    if (rsdp[15] >= 2u && ld32(rsdp + 20) >= 36u && ld32(rsdp + 20) <= 4096u &&
        rsdp_addr + ld32(rsdp + 20) <= 0x100000000ull && checksum(rsdp, ld32(rsdp + 20)) == 0u) {
        uint64_t xsdt = ld64(rsdp + 24);
        if (acpi_table_len(xsdt, "XSDT") != 0u) {
            sdt = (const uint8_t *)(uintptr_t)xsdt;
            entry_size = 8;
        }
    }
    if (sdt == 0) {
        /* RsdtAddress is a 32-bit field, so it is always below 4 GiB and
         * always inside the identity map; only the null case can fail. */
        uint64_t rsdt = (uint64_t)ld32(rsdp + 16);
        if (acpi_table_len(rsdt, "RSDT") == 0u) {
            vibeos_x86_64_serial_puts("[ACPI] no usable RSDT/XSDT\n");
            return -1;
        }
        sdt = (const uint8_t *)(uintptr_t)rsdt;
        entry_size = 4;
    }

    sdt_len = acpi_table_len((uint64_t)(uintptr_t)sdt, 0);
    if (sdt_len < 36u) {
        return -1;
    }
    entries = (sdt_len - 36u) / entry_size;
    for (i = 0; i < entries; i++) {
        const uint8_t *ep = sdt + 36u + i * entry_size;
        uint64_t addr = (entry_size == 8u) ? ld64(ep) : (uint64_t)ld32(ep);
        const uint8_t *tbl;
        uint32_t tlen = acpi_table_len(addr, 0);

        if (tlen == 0u) {
            continue;
        }
        tbl = (const uint8_t *)(uintptr_t)addr;
        if (sig_eq(tbl, "APIC", 4)) {
            apic_parse_madt(tbl, tlen);
        } else if (sig_eq(tbl, "FACP", 4)) {
            acpi_parse_fadt(tbl, tlen);
        }
    }

    if (g_cpu_count == 0u) {
        vibeos_x86_64_serial_puts("[ACPI] MADT not found or lists no CPUs\n");
        return -1;
    }

    g_acpi_ok = 1;
    vibeos_x86_64_serial_puts("[ACPI] MADT: cpus=0x");
    vibeos_x86_64_serial_print_hex(g_cpu_count);
    vibeos_x86_64_serial_puts(" lapic=0x");
    vibeos_x86_64_serial_print_hex(g_lapic_base);
    vibeos_x86_64_serial_puts(" ioapic=0x");
    vibeos_x86_64_serial_print_hex(g_ioapic_base);
    vibeos_x86_64_serial_puts("\n");
    return 0;
}

/* PM_TMR_BLK at 76 (a port), PM_TMR_LEN at 91 (4 when there is a timer), the
 * flags at 112 (bit 8, TMR_VAL_EXT: 32 bits rather than 24), and from ACPI 2.0
 * X_PM_TMR_BLK at 208, a generic address whose space 1 is I/O. The extended
 * field wins when it names an I/O port; a timer in memory space is not used. */
static void acpi_parse_fadt(const uint8_t *fadt, uint32_t len) {
    uint64_t port = 0;

    if (len < 116u || fadt[91] != 4u) {
        return;
    }
    port = ld32(fadt + 76);
    if (len >= 220u && fadt[208] == 1u && ld64(fadt + 212) != 0u) {
        port = ld64(fadt + 212);
    }
    if (port == 0u || port > 0xFFFFu) {
        return;
    }
    g_pm_port = (uint16_t)port;
    g_pm_mask = (ld32(fadt + 112) & 0x100u) != 0u ? 0xFFFFFFFFu : 0x00FFFFFFu;
    vibeos_x86_64_serial_lock();
    vibeos_x86_64_serial_puts("[ACPI] PM timer: port=0x");
    vibeos_x86_64_serial_print_hex(g_pm_port);
    vibeos_x86_64_serial_puts(g_pm_mask == 0xFFFFFFFFu ? " bits=32\n" : " bits=24\n");
    vibeos_x86_64_serial_unlock();
}

uint32_t vibeos_x86_64_acpi_cpu_count(void) { return g_cpu_count; }
uint32_t vibeos_x86_64_acpi_lapic_id(uint32_t index) {
    return (index < g_cpu_count) ? g_lapic_ids[index] : 0xFFFFFFFFu;
}

/* ---- local APIC ---------------------------------------------------------- */

#define LAPIC_ID 0x020u
#define LAPIC_TPR 0x080u
#define LAPIC_EOI 0x0B0u
#define LAPIC_SVR 0x0F0u
#define LAPIC_ICR_LOW 0x300u
#define LAPIC_ICR_HIGH 0x310u
#define LAPIC_LVT_TIMER 0x320u
#define LAPIC_LVT_LINT0 0x350u
#define LAPIC_LVT_LINT1 0x360u
#define LAPIC_TIMER_INIT 0x380u
#define LAPIC_TIMER_CUR 0x390u
#define LAPIC_TIMER_DIV 0x3E0u

#define LAPIC_LVT_MASKED 0x10000u
#define LAPIC_TIMER_PERIODIC 0x20000u

#define MSR_APIC_BASE 0x1Bu

static uint32_t g_timer_count;   /* LAPIC timer initial count for the tick rate */

static uint32_t lapic_read(uint32_t reg) { return mmio_read32(g_lapic_base + reg); }
static void lapic_write(uint32_t reg, uint32_t val) { mmio_write32(g_lapic_base + reg, val); }

uint32_t vibeos_x86_64_lapic_id(void) {
    return lapic_read(LAPIC_ID) >> 24;
}

void vibeos_x86_64_lapic_eoi(void) {
    lapic_write(LAPIC_EOI, 0);
}

/* Enable this CPU's local APIC and accept all priorities. Safe to call on any
 * core; the LAPIC base MSR is per-CPU. */
void vibeos_x86_64_lapic_enable(uint32_t spurious_vector) {
    uint32_t lo, hi;
    __asm__ __volatile__("rdmsr" : "=a"(lo), "=d"(hi) : "c"(MSR_APIC_BASE));
    lo |= 0x800u; /* global enable */
    __asm__ __volatile__("wrmsr" : : "c"(MSR_APIC_BASE), "a"(lo), "d"(hi));

    lapic_write(LAPIC_TPR, 0);
    lapic_write(LAPIC_LVT_TIMER, LAPIC_LVT_MASKED);
    lapic_write(LAPIC_LVT_LINT0, LAPIC_LVT_MASKED);
    lapic_write(LAPIC_LVT_LINT1, LAPIC_LVT_MASKED);
    lapic_write(LAPIC_SVR, 0x100u | (spurious_vector & 0xFFu));
}

/* Delays whose PIT never reached zero and were ended by the bound instead. */
static volatile uint32_t g_pit_delay_bounded;

/* Busy-wait `us` microseconds using PIT channel 2 as a one-shot reference.
 * Needs no interrupts, so it works during AP startup with IF clear.
 *
 * Bounded: on VirtualBox, once the first AP is running, channel 2's output
 * stopped rising and the BSP waited here for ever, inside the AP start, with
 * the timer off - the remaining cores never woke and the machine never left
 * userland. A wait on a device nobody controls ends on its own, and says so
 * the first time. Each poll is a port read, a microsecond or more on any
 * machine, so the bound is many times the delay asked for. */
static void apic_udelay(uint32_t us) {
    uint32_t count = (uint32_t)(((uint64_t)us * 1193182ull) / 1000000ull);
    uint64_t polls = 0, bound = (uint64_t)us * 64u + 100000u;
    uint8_t gate;

    if (g_pm_port != 0u) {
        uint32_t want = (uint32_t)(((uint64_t)us * PM_TIMER_HZ) / 1000000ull) + 1u;
        uint32_t from = ap_inl(g_pm_port);

        /* Bounded like the PIT's: a counter that stops is a device fault, not
         * a reason to wait for ever. */
        while (pm_since(from) < want) {
            if (++polls > bound) {
                if (g_pit_delay_bounded++ == 0u) {
                    vibeos_x86_64_serial_puts("[APIC] PM timer did not advance; delay ended by its bound\n");
                }
                return;
            }
            __asm__ __volatile__("pause" ::: "memory");
        }
        return;
    }
    if (count == 0u) {
        count = 1u;
    }
    if (count > 0xFFFFu) {
        count = 0xFFFFu;
    }
    gate = (uint8_t)((ap_inb(0x61) & ~0x02u) | 0x01u); /* gate on, speaker off */
    ap_outb(0x61, (uint8_t)(gate & ~0x01u));
    ap_outb(0x43, 0xB2);                              /* ch2, lo/hi, mode 0 */
    ap_outb(0x42, (uint8_t)(count & 0xFFu));
    ap_outb(0x42, (uint8_t)(count >> 8));
    ap_outb(0x61, gate);                              /* start counting */
    while ((ap_inb(0x61) & 0x20u) == 0u) {
        if (++polls > bound) {
            if (g_pit_delay_bounded++ == 0u) {
                vibeos_x86_64_serial_puts("[APIC] PIT channel 2 did not count down; delay ended by its bound\n");
            }
            return;
        }
        __asm__ __volatile__("pause" ::: "memory");
    }
}

static inline uint64_t ap_tsc(void) {
    uint32_t lo, hi;
    __asm__ __volatile__("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}

typedef struct {
    uint64_t tsc;
    uint32_t pm;
    uint32_t lapic;
} clock_sample_t;

/* The three clocks at one instant: of eight readings, the one the TSC says
 * took least. A guest's host can stop it between two reads. */
static void clock_sample(clock_sample_t *out) {
    uint64_t best = ~0ull;
    uint32_t i;

    for (i = 0; i < 8u; i++) {
        uint64_t before = ap_tsc();
        uint32_t pm = ap_inl(g_pm_port);
        uint32_t lapic = lapic_read(LAPIC_TIMER_CUR);
        uint64_t took = ap_tsc() - before;

        if (took < best) {
            best = took;
            out->tsc = before;
            out->pm = pm;
            out->lapic = lapic;
        }
    }
}

/* Calibrate the LAPIC timer, then run it periodically at `hz` delivering
 * `vector`. The calibration result is cached so APs reuse it.
 *
 * Against what the PM timer says went by, not the ten milliseconds asked for:
 * the delay ends late whenever the host runs something else, and the count it
 * gave was the late one - up to half as much again under QEMU, so every tick
 * of that boot was half as long again, and the TSC measured across a hundred
 * of them came out anywhere from 3 to 23 GHz on one machine (M-190). The TSC
 * is measured over the same interval. */
void vibeos_x86_64_lapic_timer_start(uint32_t hz, uint32_t vector) {
    lapic_write(LAPIC_TIMER_DIV, 0x3);      /* divide by 16 */

    if (g_timer_count == 0u) {
        uint32_t elapsed, pm = 0;
        clock_sample_t from = {0, 0, 0}, to = {0, 0, 0};

        lapic_write(LAPIC_LVT_TIMER, LAPIC_LVT_MASKED);
        lapic_write(LAPIC_TIMER_INIT, 0xFFFFFFFFu);
        if (g_pm_port != 0u) {
            clock_sample(&from);
        }
        apic_udelay(10000u);                /* 10 ms */
        if (g_pm_port != 0u) {
            clock_sample(&to);
            pm = (to.pm - from.pm) & g_pm_mask;
        }
        elapsed = 0xFFFFFFFFu - lapic_read(LAPIC_TIMER_CUR);
        lapic_write(LAPIC_TIMER_INIT, 0);
        /* elapsed counts per 10 ms -> counts per tick at `hz`. */
        g_timer_count = (elapsed * 100u) / (hz ? hz : 100u);
        if (pm != 0u) {
            g_timer_count = (uint32_t)(((uint64_t)(from.lapic - to.lapic) * PM_TIMER_HZ) /
                                       ((uint64_t)pm * (hz ? hz : 100u)));
        }
        if (g_timer_count < 1000u) {
            g_timer_count = 1000u;          /* implausibly slow read: use a floor */
        }
        vibeos_x86_64_serial_lock();
        vibeos_x86_64_serial_puts("[APIC] LAPIC timer calibrated: count=0x");
        vibeos_x86_64_serial_print_hex(g_timer_count);
        vibeos_x86_64_serial_puts(g_pm_port != 0u ? " ref=pm_timer\n" : " ref=pit\n");
        vibeos_x86_64_serial_unlock();
        if (pm != 0u) {
            vibeos_x86_64_tsc_hz_set(((to.tsc - from.tsc) * PM_TIMER_HZ) / pm, "pm_timer");
        }
    }

    lapic_write(LAPIC_LVT_TIMER, LAPIC_TIMER_PERIODIC | (vector & 0xFFu));
    lapic_write(LAPIC_TIMER_INIT, g_timer_count);
}

/* ---- IO-APIC ------------------------------------------------------------- */

static uint32_t ioapic_read(uint32_t reg) {
    mmio_write32(g_ioapic_base + 0x00, reg);
    return mmio_read32(g_ioapic_base + 0x10);
}

/* The three facts an interrupt that never arrives needs, in one line.
 *
 * Written after three fixes were attempted in a row without a measurement
 * between them - which is what this project's own notes say not to do, and
 * which is why virtio-blk was routed, level-triggered, INTx-enabled and still
 * silent with nothing to say why.
 *
 * One call, one line: the redirection entry as it *reads back* rather than as
 * it was written, the local APIC's software-enable bit, and the legacy PIC's
 * masks. A machine still listening to the 8259 and one whose IOAPIC entry did
 * not take are different problems with the same symptom. */
void vibeos_x86_64_irq_probe(uint8_t gsi) {
    uint32_t reg;
    uint32_t lo = 0, hi = 0;
    uint32_t svr = 0;
    uint8_t m1 = 0xFFu, m2 = 0xFFu;

    if (g_ioapic_base != 0u && gsi >= g_ioapic_gsi_base &&
        (uint32_t)(gsi - g_ioapic_gsi_base) <= ((ioapic_read(0x01u) >> 16) & 0xFFu)) {
        reg = 0x10u + (gsi - g_ioapic_gsi_base) * 2u;
        lo = ioapic_read(reg);
        hi = ioapic_read(reg + 1u);
    }
    svr = lapic_read(LAPIC_SVR);
    m1 = ap_inb(0x21u);
    m2 = ap_inb(0xA1u);

    vibeos_x86_64_serial_lock();
    vibeos_x86_64_serial_puts("[APIC] probe gsi=0x");
    vibeos_x86_64_serial_print_hex((uint64_t)gsi);
    vibeos_x86_64_serial_puts(" redir_lo=0x");
    vibeos_x86_64_serial_print_hex((uint64_t)lo);
    vibeos_x86_64_serial_puts(" redir_hi=0x");
    vibeos_x86_64_serial_print_hex((uint64_t)hi);
    vibeos_x86_64_serial_puts(" svr=0x");
    vibeos_x86_64_serial_print_hex((uint64_t)svr);
    vibeos_x86_64_serial_puts(" pic_mask=0x");
    vibeos_x86_64_serial_print_hex(((uint64_t)m2 << 8) | (uint64_t)m1);
    vibeos_x86_64_serial_puts(" iso_count=0x");
    vibeos_x86_64_serial_print_hex((uint64_t)g_iso_count);
    vibeos_x86_64_serial_puts("\n");
    vibeos_x86_64_serial_unlock();
}

static void ioapic_write(uint32_t reg, uint32_t val) {
    mmio_write32(g_ioapic_base + 0x00, reg);
    mmio_write32(g_ioapic_base + 0x10, val);
}

/* The redirection register pair for `gsi`, or -1 when this IO-APIC has no pin
 * for it (M-201). A GSI past the last pin used to become a register index
 * past the table, and the IO-APIC's answer to that is its own business - on
 * some, a write to whatever the index wraps onto. The pin count is the
 * chip's own: IOAPICVER, bits 16-23, the last entry's number. */
static int ioapic_pin(uint32_t gsi, uint32_t *reg) {
    uint32_t pins;

    if (g_ioapic_base == 0u || gsi < g_ioapic_gsi_base) {
        return -1;
    }
    pins = ((ioapic_read(0x01u) >> 16) & 0xFFu) + 1u;
    if (gsi - g_ioapic_gsi_base >= pins) {
        return -1;
    }
    *reg = 0x10u + (gsi - g_ioapic_gsi_base) * 2u;
    return 0;
}

/* Route an ISA IRQ to `vector` on the CPU with `dest` local-APIC id, honouring
 * any ACPI interrupt source override for polarity/trigger and GSI remapping. */
/* Route a PCI interrupt line.
 *
 * Separate from the ISA entry point below, and not a flag on it, because the
 * two differ in a way that is easy to get silently wrong: an ISA IRQ is edge
 * triggered and active high unless the MADT says otherwise, and a PCI INTx
 * line is *always* level triggered and active low. There is normally no
 * interrupt source override for a PCI line, so routing one through the ISA
 * path programs it edge/high - and an edge-triggered entry on a level-driven
 * line simply never delivers.
 *
 * That is not a hypothetical. virtio-blk was routed, reported itself routed,
 * and raised exactly zero interrupts, which looked from every angle like a
 * device that does not interrupt. */
int vibeos_x86_64_ioapic_route_pci(uint8_t irq, uint8_t vector, uint32_t dest) {
    uint32_t gsi = irq;
    uint32_t low, high, reg;

    if (ioapic_pin(gsi, &reg) != 0) {
        return -1;
    }

    low = vector | 0x2000u | 0x8000u;   /* active low, level triggered */
    high = dest << 24;

    ioapic_write(reg + 1u, high);
    ioapic_write(reg, low);
    return 0;
}

int vibeos_x86_64_ioapic_route(uint8_t irq, uint8_t vector, uint32_t dest) {
    uint32_t gsi = irq;
    uint16_t flags = 0;
    uint32_t low, high, reg, i;

    if (g_ioapic_base == 0u) {
        return -1;
    }
    for (i = 0; i < g_iso_count; i++) {
        if (g_iso[i].source == irq) {
            gsi = g_iso[i].gsi;
            flags = g_iso[i].flags;
            break;
        }
    }
    if (ioapic_pin(gsi, &reg) != 0) {
        return -1;
    }

    low = vector;                       /* fixed delivery, physical dest, unmasked */
    if ((flags & 0x3u) == 0x3u) {
        low |= 0x2000u;                 /* active low  */
    }
    if ((flags & 0xCu) == 0xCu) {
        low |= 0x8000u;                 /* level triggered */
    }
    high = dest << 24;

    ioapic_write(reg + 1u, high);
    ioapic_write(reg, low);
    return 0;
}

/* ---- SMP startup --------------------------------------------------------- */

#define AP_TRAMPOLINE_ADDR 0x8000ull
#define AP_OFF_CR3 0xF00u
#define AP_OFF_STACK 0xF08u
#define AP_OFF_ENTRY 0xF10u
#define AP_OFF_GDTR 0xF20u
#define AP_OFF_GDT 0xF40u

extern const uint8_t vibeos_ap_trampoline_start[];
extern const uint8_t vibeos_ap_trampoline_end[];

/* Set to 1 by the AP itself once it reaches C; the BSP polls it. */
volatile uint32_t vibeos_x86_64_ap_alive;

static void ap_install_trampoline(uint64_t cr3) {
    uint8_t *dst = (uint8_t *)(uintptr_t)AP_TRAMPOLINE_ADDR;
    uint64_t len = (uint64_t)(vibeos_ap_trampoline_end - vibeos_ap_trampoline_start);
    uint64_t *gdt = (uint64_t *)(uintptr_t)(AP_TRAMPOLINE_ADDR + AP_OFF_GDT);
    uint8_t *gdtr = dst + AP_OFF_GDTR;
    uint64_t gdt_addr = AP_TRAMPOLINE_ADDR + AP_OFF_GDT;
    uint16_t limit = (uint16_t)(4u * 8u - 1u);
    uint32_t i;

    for (i = 0; i < len; i++) {
        dst[i] = vibeos_ap_trampoline_start[i];
    }

    /* The trampoline's own GDT: 32-bit code/data to leave real mode, then a
     * 64-bit code segment (L=1) to enter long mode. */
    gdt[0] = 0x0000000000000000ull;
    gdt[1] = 0x00CF9A000000FFFFull;  /* 0x08: 32-bit code */
    gdt[2] = 0x00CF92000000FFFFull;  /* 0x10: 32-bit data */
    gdt[3] = 0x00AF9A000000FFFFull;  /* 0x18: 64-bit code */

    gdtr[0] = (uint8_t)(limit & 0xFFu);
    gdtr[1] = (uint8_t)(limit >> 8);
    gdtr[2] = (uint8_t)(gdt_addr & 0xFFu);
    gdtr[3] = (uint8_t)((gdt_addr >> 8) & 0xFFu);
    gdtr[4] = (uint8_t)((gdt_addr >> 16) & 0xFFu);
    gdtr[5] = (uint8_t)((gdt_addr >> 24) & 0xFFu);

    *(volatile uint64_t *)(uintptr_t)(AP_TRAMPOLINE_ADDR + AP_OFF_CR3) = cr3;
}

/* An IPI is two writes to *this core's* LAPIC: the destination, then the
 * command that sends it. A caller that can be preempted between them - the
 * kernel task waking the other cores runs with interrupts on - may resume on
 * another core and send the command with whatever destination that core's
 * LAPIC last held. On VirtualBox an INIT went to a running core that way: the
 * core that held the kernel task was reset into wait-for-SIPI, the task was
 * never seen again, the last two APs stayed in the firmware's parking loop
 * and the machine never left userland. So the pair, and the wait for it to
 * leave, happen with interrupts off. */
static void lapic_ipi(uint32_t dest, uint32_t low) {
    uint64_t flags = vibeos_x86_64_irq_save();

    lapic_write(LAPIC_ICR_HIGH, dest << 24);
    lapic_write(LAPIC_ICR_LOW, low);
    /* Wait for delivery status to clear. */
    {
        uint32_t spins = 0;
        while ((lapic_read(LAPIC_ICR_LOW) & 0x1000u) != 0u && ++spins < 1000000u) {
            __asm__ __volatile__("pause" ::: "memory");
        }
    }
    vibeos_x86_64_irq_restore(flags);
}

/* Send a fixed-delivery IPI to every other core.
 *
 * Destination shorthand 0b11 ("all excluding self"), so no destination id is
 * needed and no core interrupts itself. Level assert, edge triggered: the
 * combination every fixed IPI uses. */
void vibeos_x86_64_lapic_ipi_all_but_self(uint8_t vector) {
    lapic_ipi(0, (uint32_t)vector | 0x000C4000u);
}

/* Fixed-delivery IPI to one core, by physical LAPIC id. No shorthand, so the
 * destination field is the one that matters. */
void vibeos_x86_64_lapic_ipi_one(uint32_t lapic_id, uint8_t vector) {
    lapic_ipi(lapic_id, (uint32_t)vector | 0x00004000u);
}


/* Wake one application processor and wait for it to report in.
 * `stack_top` is the ring-0 stack it starts on, `entry` its C entry point. */
int vibeos_x86_64_smp_start_cpu(uint32_t lapic_id, uint64_t cr3, uint64_t stack_top,
                                uint64_t entry) {
    uint32_t spins;

    /* The whole sequence on one core, with interrupts off. The kernel task that
     * runs it is otherwise preemptible, and the core the first SIPI wakes
     * starts taking tasks at once: on VirtualBox the kernel task was resumed on
     * that very core and sent the second SIPI to itself. The kernel task was
     * never seen again, the remaining APs were never woken, and the machine
     * never left userland. At most about 0.2 s per core with the timer off. */
    uint64_t flags = vibeos_x86_64_irq_save();
    int rc = -1;

    ap_install_trampoline(cr3);
    *(volatile uint64_t *)(uintptr_t)(AP_TRAMPOLINE_ADDR + AP_OFF_STACK) = stack_top;
    *(volatile uint64_t *)(uintptr_t)(AP_TRAMPOLINE_ADDR + AP_OFF_ENTRY) = entry;
    vibeos_x86_64_ap_alive = 0;
    __asm__ __volatile__("sfence" ::: "memory");

    lapic_ipi(lapic_id, 0x00004500u);                       /* INIT assert   */
    apic_udelay(10000u);
    lapic_ipi(lapic_id, 0x00004600u | (AP_TRAMPOLINE_ADDR >> 12)); /* SIPI    */
    apic_udelay(200u);
    /* The second SIPI only to a core that has not answered the first, as
     * Intel's own sequence does: one that is running must not get another. */
    if (!vibeos_x86_64_ap_alive) {
        lapic_ipi(lapic_id, 0x00004600u | (AP_TRAMPOLINE_ADDR >> 12)); /* SIPI #2 */
    }

    for (spins = 0; spins < 200u; spins++) {
        if (vibeos_x86_64_ap_alive) {
            rc = 0;
            break;
        }
        apic_udelay(1000u);
    }
    vibeos_x86_64_irq_restore(flags);
    return rc;
}

/* Mask the legacy 8259 pair completely: with the IO-APIC routing external
 * interrupts, a PIC line would deliver a second, unacknowledged copy. */
void vibeos_x86_64_pic_disable(void) {
    ap_outb(0xA1, 0xFF);
    ap_outb(0x21, 0xFF);
}

int vibeos_x86_64_apic_available(void) {
    return g_acpi_ok && g_ioapic_base != 0u;
}
