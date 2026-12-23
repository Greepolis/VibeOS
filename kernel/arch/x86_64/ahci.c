/* SPDX-License-Identifier: GPL-3.0-or-later */
/* AHCI (SATA) block driver, read/write, polled.
 *
 * Why this exists: the kernel could only talk to virtio-blk, which QEMU
 * provides and no desktop hypervisor does. The appliances imported into
 * VirtualBox, booted, and then every exec failed - the files were on the disk
 * and the kernel had no way to read them. UEFI does the reading up to
 * ExitBootServices, so the bootloader worked and hid it.
 *
 * The controller is found by PCI class rather than by device id. VirtualBox
 * emulates an ICH8 (8086:2829), QEMU an ICH9 (8086:2922), VMware something
 * else again, and all three are the same standard controller - matching ids
 * would mean a table that is wrong on the next hypervisor.
 *
 * Polled, not interrupt-driven, and deliberately: the filesystem calls this
 * from inside g_exec_lock, with interrupts masked, so a completion interrupt
 * could never arrive. That is the same reason the multi-sector path matters -
 * see the note about the 2 MB read under a spinlock in CLAUDE.md.
 */

#include <stdint.h>

#include "vibeos/arch_x86_64.h"
#include "arch_hw_internal.h"   /* g_timer_ticks, VIBEOS_HW_TIMER_HZ */
#include "vibeos/device.h"

/* ---- PCI config space ---------------------------------------------------- */


static inline void ah_outl(uint16_t p, uint32_t v) {
    __asm__ __volatile__("outl %0,%1" :: "a"(v), "Nd"(p));
}
static inline uint32_t ah_inl(uint16_t p) {
    uint32_t v;
    __asm__ __volatile__("inl %1,%0" : "=a"(v) : "Nd"(p));
    return v;
}

static uint32_t pci_read32(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t off) {
    return hw_pci_cfg_read(bus, dev, fn, off);   /* one lock for 0xCF8 (M-205) */
}

static void pci_write32(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t off, uint32_t val) {
    hw_pci_cfg_write(bus, dev, fn, off, val);
}

/* ---- HBA and port registers ---------------------------------------------- */

#define HBA_GHC      0x04u
#define HBA_GHC_AE   0x80000000u
/* Interrupt enable, in the global control register, and the port's own
 * interrupt-enable and status registers. All three are zero out of reset, so a
 * routed line with any of them clear delivers nothing. */
#define HBA_GHC_IE   0x00000002u
#define HBA_IS       0x08u
#define PxIE         0x14u

/* ---- I6: completion by interrupt ------------------------------------------
 *
 * Same shape as virtio-blk, and written second on purpose: that one proved the
 * path, so this one is a port rather than an investigation.
 *
 * The controller's own status registers stay the single source of truth about
 * what completed - the handler acknowledges and says that something did, and
 * the waiter still reads PxCI. One consumer of the completion state, as there.
 */
/* Declared here rather than pulled from a header: this is the only thing this
 * driver needs from the interrupt controller, and gcc accepts an implicit
 * declaration with a warning while clang refuses it. */
extern int vibeos_x86_64_ioapic_route_pci(uint8_t irq, uint8_t vector, uint32_t dest);

static uint8_t g_irq_line;
/* The interrupt vector the device registry gave this device (C7); 0 when
 * none, and then the driver polls. It used to be a literal chosen by hand. */
static uint32_t g_vector;
static uint8_t g_irq_ready;
static volatile uint32_t g_irq_count;

static uint64_t ahci_dev_irqs(void) {
    return (uint64_t)g_irq_count;
}


/* May this core halt while it waits? The two conditions virtio-blk learned:
 * the line must be routed, and interrupts must actually be enabled - during
 * bring-up they are not, and halting there is a boot that never resumes. */
/* The APIC id the interrupt is routed to (see the route at bring-up). */
#define AHCI_IRQ_DEST 0u

static int ahci_may_halt(uint32_t spin) {
    uint64_t flags;

    if (!g_irq_ready || spin < 1024u) {
        return 0;
    }
    /* And only on the core the interrupt is routed to - the third thing
     * virtio-blk learned (2026-12-05): any other core that halted here slept
     * until its own timer tick, up to 10 ms, for a command long finished. */
    if (vibeos_x86_64_cpu_id() != AHCI_IRQ_DEST) {
        return 0;
    }
    __asm__ __volatile__("pushfq; pop %0" : "=r"(flags));
    return (flags & 0x200ull) != 0ull;
}
#define HBA_PI       0x0Cu

#define PORT_BASE(p) (0x100u + (uint32_t)(p) * 0x80u)
#define PxCLB   0x00u
#define PxCLBU  0x04u
#define PxFB    0x08u
#define PxFBU   0x0Cu
#define PxIS    0x10u
#define PxCMD   0x18u
#define PxTFD   0x20u
#define PxSIG   0x24u
#define PxSSTS  0x28u
#define PxSCTL  0x2Cu
#define PxSERR  0x30u
#define PxCI    0x38u

#define PxCMD_ST  0x0001u
#define PxCMD_FRE 0x0010u
#define PxCMD_FR  0x4000u
#define PxCMD_CR  0x8000u

#define ATA_CMD_READ_DMA_EX  0x25u
#define ATA_CMD_WRITE_DMA_EX 0x35u
#define ATA_CMD_FLUSH_EX     0xEAu
#define ATA_CMD_IDENTIFY     0xECu
#define ATA_DEV_BUSY 0x80u
#define ATA_DEV_DRQ  0x08u

/* ---- DMA structures ------------------------------------------------------ */

/* Physical == virtual below 4 GiB (the kernel identity-maps it), and these are
 * kernel .bss, so a pointer is a bus address. The alignment requirements are
 * the controller's, not ours: 1 KiB for the command list, 256 B for the
 * received-FIS area, 128 B for a command table. */

typedef struct {
    uint16_t flags;        /* cfl (bits 0-4), plus A/W/P */
    uint16_t prdtl;
    volatile uint32_t prdbc;
    uint32_t ctba;
    uint32_t ctbau;
    uint32_t reserved[4];
} hba_cmd_header_t;

typedef struct {
    uint32_t dba;
    uint32_t dbau;
    uint32_t reserved;
    uint32_t dbc;          /* bit 31 = interrupt on completion; count is n-1 */
} hba_prdt_entry_t;

typedef struct {
    uint8_t cfis[64];
    uint8_t acmd[16];
    uint8_t reserved[48];
    hba_prdt_entry_t prdt[8];
} hba_cmd_table_t;

/* A disk on each of several ports (hierarchy F4 step 2: VirtualBox puts the
 * install medium on port 0 and the disk it installs onto on port 1, and a
 * driver that stopped at the first disk left the installer nothing to install
 * onto). Each port has its own command list and FIS area - the controller
 * writes into them - and its own table; its own
 * lock and its own bounce buffer (M-295): with one of each for the controller, a
 * disk that took its five seconds to fail made every other disk wait them. */
#define AHCI_UNITS 4u
/* quota: none - the machine's own hardware; no program adds one. */
static hba_cmd_header_t g_cmd_lists[AHCI_UNITS][32] __attribute__((aligned(1024)));
static uint8_t g_fises[AHCI_UNITS][256] __attribute__((aligned(256)));
/* quota: none - the machine's own hardware; no program adds one. */
static hba_cmd_table_t g_cmd_tables[AHCI_UNITS] __attribute__((aligned(128)));
static uint32_t g_unit_port[AHCI_UNITS];
static int g_unit_outstanding[AHCI_UNITS];
static uint32_t g_units;
static uint64_t g_comresets;   /* links started again; a healthy boot has none */

/* A bounce buffer, because the caller's is not guaranteed to be anywhere the
 * controller can reach and this driver must not quietly DMA somewhere else. */
#define AHCI_BOUNCE_BYTES (64u * 512u)
static uint8_t g_bounce[AHCI_UNITS][AHCI_BOUNCE_BYTES] __attribute__((aligned(4096)));

static volatile uint8_t *g_abar;
static int g_ready;

/* One command slot and one bounce buffer a disk. virtio-blk shipped
 * without this and two cores did not race over a window, they overwrote each
 * other's requests and each returned the other's data, successfully.
 *
 * The registry's lock, which masks interrupts while it is held (M-067). This
 * was a bare test-and-set with interrupts left on, and the wait for a command
 * halted with them on - so the holder could be interrupted, or taken off its
 * core by the scheduler, in the middle of a command. With the log disk on this
 * controller, every core that logged then queued behind a holder that could not
 * get a core back: four cores spinning here, nobody running the code that held
 * it, and a machine that went quiet. Waits now poll, and the completion
 * interrupt is still raised and counted - it is taken when the lock is let go.
 * A core that already holds it is refused rather than left spinning on itself. */
/* quota: none - one a disk the driver drives. */
static vibeos_dev_lock_t g_locks[AHCI_UNITS] = {
    VIBEOS_DEV_LOCK("ahci0"), VIBEOS_DEV_LOCK("ahci1"),
    VIBEOS_DEV_LOCK("ahci2"), VIBEOS_DEV_LOCK("ahci3"),
};
_Static_assert(AHCI_UNITS == 4u, "a lock for each disk");

static int ahci_lock(uint32_t unit) {
    return vibeos_dev_lock(&g_locks[unit]);
}

static void ahci_unlock(uint32_t unit) {
    vibeos_dev_unlock(&g_locks[unit]);
}

static uint32_t mmio_read(uint32_t off) {
    return *(volatile uint32_t *)(g_abar + off);
}

static void mmio_write(uint32_t off, uint32_t value) {
    *(volatile uint32_t *)(g_abar + off) = value;
}

static uint32_t port_read(uint32_t unit, uint32_t off) {
    return mmio_read(PORT_BASE(g_unit_port[unit]) + off);
}

static void port_write(uint32_t unit, uint32_t off, uint32_t value) {
    mmio_write(PORT_BASE(g_unit_port[unit]) + off, value);
}

/* ---- bring-up ------------------------------------------------------------ */

/* Find an AHCI controller by class code and return its ABAR, or 0. */
static uint64_t ahci_find(void) {
    uint32_t k;

    /* Through the machine's table, read once (#163): every function of every
     * device, as this scan read them. */
    for (k = 0; k < hw_pci_count(); k++) {
        {
            {
                const hw_pci_fn_t *pf = hw_pci_at(k);
                uint8_t bus = pf->bus, dev = pf->dev, fn = pf->fn;
                uint32_t cls = pf->cls, cmd, bar5;

                /* class 0x01 mass storage, subclass 0x06 SATA, prog-if 0x01
                 * AHCI 1.0. Matching this rather than a vendor/device pair is
                 * what makes the same driver work on QEMU, VirtualBox and
                 * VMware, which emulate three different chips. */
                if (((cls >> 24) & 0xFFu) != 0x01u ||
                    ((cls >> 16) & 0xFFu) != 0x06u ||
                    ((cls >> 8) & 0xFFu) != 0x01u) {
                    continue;
                }
                /* Memory space + bus mastering. Without the second the
                 * controller reads no descriptors and simply never completes,
                 * which looks like a hang rather than a refusal. */
                cmd = pci_read32((uint8_t)bus, (uint8_t)dev, fn, 0x04);
                /* Memory space and bus mastering on, and Interrupt Disable
                 * *off*. Bit 10 was being preserved from whatever UEFI left,
                 * and UEFI leaves it set - the same defect virtio-blk had, in
                 * the same shape, one file over. */
                pci_write32((uint8_t)bus, (uint8_t)dev, fn, 0x04,
                            (cmd | 0x6u) & ~0x400u);
                g_irq_line = (uint8_t)(pci_read32((uint8_t)bus, (uint8_t)dev,
                                                  fn, 0x3Cu) & 0xFFu);

                bar5 = pci_read32((uint8_t)bus, (uint8_t)dev, fn, 0x24);
                if ((bar5 & 1u) != 0u) {
                    continue;   /* an I/O BAR: not the ABAR */
                }
                return (uint64_t)(bar5 & 0xFFFFFFF0u);
            }
        }
    }
    return 0;
}

/* Stop the port's engines so its pointers can be moved. */
static int port_stop(uint32_t unit) {
    uint32_t spin = 0;

    port_write(unit, PxCMD, port_read(unit, PxCMD) & ~(uint32_t)PxCMD_ST);
    /* The list first, and the FIS area only once it has stopped: the
     * specification has FRE cleared after CR says so, and both at once took
     * the area away from a command engine still posting to it. */
    while ((port_read(unit, PxCMD) & PxCMD_CR) != 0u) {
        if (++spin > 1000000u) {
            return -1;
        }
    }
    port_write(unit, PxCMD, port_read(unit, PxCMD) & ~(uint32_t)PxCMD_FRE);
    while ((port_read(unit, PxCMD) & PxCMD_FR) != 0u) {
        if (++spin > 1000000u) {
            return -1;
        }
    }
    return 0;
}

/* Start the link again (COMRESET, M-295): the way to a device that holds BSY
 * or DRQ after its port was stopped, which no command reaches and which was a
 * lost disk until the reboot. The port is stopped when this is called. The
 * specification asks for the request to be held a millisecond at least; the
 * wait for the link after it is a second at most, and a disk that is still
 * spinning up answers the request after this one. */
static void port_comreset(uint32_t unit) {
    uint64_t t0;

    port_write(unit, PxSCTL, (port_read(unit, PxSCTL) & ~0xFu) | 1u);
    t0 = hw_tsc();
    while (hw_tsc() - t0 < g_tsc_hz / 500u) {
        __asm__ __volatile__("pause" ::: "memory");
    }
    port_write(unit, PxSCTL, port_read(unit, PxSCTL) & ~0xFu);
    t0 = hw_tsc();
    while ((port_read(unit, PxSSTS) & 0xFu) != 3u && hw_tsc() - t0 < g_tsc_hz) {
        __asm__ __volatile__("pause" ::: "memory");
    }
    (void)__atomic_add_fetch(&g_comresets, 1ull, __ATOMIC_RELAXED);
}

static void port_start(uint32_t unit) {
    uint32_t spin = 0;
    while ((port_read(unit, PxCMD) & PxCMD_CR) != 0u && ++spin < 1000000u) {
    }
    port_write(unit, PxCMD, port_read(unit, PxCMD) | PxCMD_FRE);
    port_write(unit, PxCMD, port_read(unit, PxCMD) | PxCMD_ST);
}

/* A command failed with TFD.ERR and slot 0 may still be issued: the HBA can
 * still own the command list, the table and the bounce buffer, and the next
 * request rebuilt all three under it (#234). Clearing ST is the AHCI-defined
 * way to take the slot back - it clears PxCI - so the port is stopped, its
 * errors cleared and started again. A port that will not stop keeps the
 * command outstanding, as a timeout does, and the next request is refused
 * until it is seen to have finished. Always -1: the command failed. */
static int ahci_err_recover(uint32_t unit) {
    if ((port_read(unit, PxCI) & 1u) == 0u && (port_read(unit, PxTFD) & (ATA_DEV_BUSY | ATA_DEV_DRQ)) == 0u) {
        return -1;
    }
    if (port_stop(unit) != 0) {
        g_unit_outstanding[unit] = 1;
        return -1;
    }
    if ((port_read(unit, PxTFD) & (ATA_DEV_BUSY | ATA_DEV_DRQ)) != 0u) {
        port_comreset(unit);
    }
    port_write(unit, PxSERR, 0xFFFFFFFFu);
    port_write(unit, PxIS, 0xFFFFFFFFu);
    port_start(unit);
    return -1;
}

/* Can the controller reach every buffer? The upper halves of its pointers are
 * written as zero, which is true while the kernel is linked low and would
 * otherwise be a DMA into somebody else's page (M-295). */
static int ahci_dma_below_4g(void) {
    const uint64_t last = 0xFFFFFFFFull;

    return (uint64_t)(uintptr_t)g_cmd_lists + sizeof(g_cmd_lists) - 1u <= last &&
           (uint64_t)(uintptr_t)g_fises + sizeof(g_fises) - 1u <= last &&
           (uint64_t)(uintptr_t)g_cmd_tables + sizeof(g_cmd_tables) - 1u <= last &&
           (uint64_t)(uintptr_t)g_bounce + sizeof(g_bounce) - 1u <= last;
}

static int ahci_dev_init(void) {
    uint64_t abar = ahci_find();
    uint32_t ports, p;

    if (!ahci_dma_below_4g()) {
        vibeos_x86_64_serial_puts("[AHCI] a DMA buffer is above 4 GiB; driver not started\n");
        return -1;
    }

    if (abar == 0) {
        vibeos_x86_64_serial_puts("[AHCI] no AHCI controller on the PCI bus\n");
        return -1;
    }

    /* The identity map covers the first 4 GiB with 2 MiB write-back pages, and
     * this range is registers rather than memory: reads have side effects and
     * must not be served from a cache line. Marking it uncacheable is what
     * makes the completion poll below observe the controller instead of a
     * stale copy of it. */
    vibeos_x86_64_mark_uncacheable(abar, 0x2000ull);

    g_abar = (volatile uint8_t *)(uintptr_t)abar;
    mmio_write(HBA_GHC, mmio_read(HBA_GHC) | HBA_GHC_AE);

    ports = mmio_read(HBA_PI);
    for (p = 0; p < 32u; p++) {
        uint32_t ssts, det, ipm, sig, unit;

        if ((ports & (1u << p)) == 0u) {
            continue;
        }
        if (g_units >= AHCI_UNITS) {
            break;
        }
        g_unit_port[g_units] = p;
        unit = g_units;
        ssts = port_read(unit, PxSSTS);
        det = ssts & 0x0Fu;
        ipm = (ssts >> 8) & 0x0Fu;
        /* det 3: a device is there and the link is up. ipm 1: it is awake.
         * Anything else is a port that exists in the register and has nothing
         * usable behind it. */
        /* Instrument rather than infer. "no SATA disk on any port" is an
         * absence, and an absence cannot say which of the three reasons it
         * was - a link that is down, a port asleep, or a signature that is not
         * a disk. One line, written in one call so two cores cannot split it. */
        vibeos_x86_64_serial_lock();
        vibeos_x86_64_serial_puts("[AHCI] port=0x");
        vibeos_x86_64_serial_print_hex(p);
        vibeos_x86_64_serial_puts(" ssts=0x");
        vibeos_x86_64_serial_print_hex(ssts);
        vibeos_x86_64_serial_puts(" sig=0x");
        vibeos_x86_64_serial_print_hex(port_read(unit, PxSIG));
        vibeos_x86_64_serial_puts("\n");
        vibeos_x86_64_serial_unlock();
        if (det != 3u || ipm != 1u) {
            continue;
        }
        if (port_stop(unit) != 0) {
            continue;
        }
        {
            uint32_t i;
            for (i = 0; i < sizeof(g_fises[0]); i++) {
                g_fises[unit][i] = 0;
            }
            for (i = 0; i < 32u; i++) {
                g_cmd_lists[unit][i].flags = 0;
                g_cmd_lists[unit][i].prdtl = 0;
                g_cmd_lists[unit][i].prdbc = 0;
                g_cmd_lists[unit][i].ctba = 0;
                g_cmd_lists[unit][i].ctbau = 0;
            }
        }
        port_write(unit, PxCLB, (uint32_t)(uintptr_t)g_cmd_lists[unit]);
        port_write(unit, PxCLBU, 0);
        port_write(unit, PxFB, (uint32_t)(uintptr_t)g_fises[unit]);
        port_write(unit, PxFBU, 0);
        port_write(unit, PxSERR, 0xFFFFFFFFu);   /* write-1-to-clear */
        port_write(unit, PxIS, 0xFFFFFFFFu);
        /* Ask the port to raise interrupts at all: PxIE is zero out of reset,
         * so a routed line with this register clear delivers nothing - which
         * is the same class of silence virtio-blk cost an hour on. DHRS bit 0
         * is the device-to-host register FIS, which is what a finished DMA
         * command produces. */
        port_write(unit, PxIE, 0x1u | 0x2u | 0x4u | 0x8u);
        mmio_write(HBA_GHC, mmio_read(HBA_GHC) | HBA_GHC_IE);
        port_start(unit);

        if (g_vector != 0u && g_irq_line != 0u && g_irq_line < 24u &&
            vibeos_x86_64_ioapic_route_pci(g_irq_line, (uint8_t)g_vector, AHCI_IRQ_DEST) == 0) {
            g_irq_ready = 1u;
        }
        /* Which line, as virtio-blk says too: two PCI devices on one INTx line
         * each need their own acknowledgement, and the question "who else is
         * on this line" starts here. */
        vibeos_x86_64_serial_lock();
        vibeos_x86_64_serial_puts("[AHCI] irq line=0x");
        vibeos_x86_64_serial_print_hex((uint64_t)g_irq_line);
        vibeos_x86_64_serial_puts(" vector=0x");
        vibeos_x86_64_serial_print_hex((uint64_t)g_vector);
        vibeos_x86_64_serial_puts(g_irq_ready ? " routed\n" : " not routed\n");
        vibeos_x86_64_serial_unlock();

        /* The signature, read *here* and not before the port was set up.
         *
         * It used to be read straight after PxSSTS, and that worked for the
         * only case anybody ran: the disk the machine boots from, on a
         * controller UEFI had already brought up, with the signature long
         * since latched. Attaching a second disk to a controller the firmware
         * never touches gave PxSIG = 0xFFFFFFFF - the register is only valid
         * once the device has sent its first D2H FIS, which cannot happen
         * before FIS receive is enabled. So the driver reported "controller
         * found but no SATA disk on any port" for a port with det=3 and ipm=1,
         * which is a link that is up with a disk on the end of it.
         *
         * Same shape as everything else this phase has turned up: the code was
         * only ever exercised in the one arrangement where its assumption
         * happened to hold, and the arrangement was doing the work.
         *
         * Bounded, and the bound is not a timeout worth counting - this is
         * bring-up, not a path a syscall can wait on. */
        {
            uint32_t tries;
            sig = 0xFFFFFFFFu;
            for (tries = 0; tries < 100000u; tries++) {
                sig = port_read(unit, PxSIG);
                if (sig != 0xFFFFFFFFu && sig != 0u) {
                    break;
                }
            }
        }
        if (sig != 0x00000101u) {
            /* Not a plain SATA disk (0xEB140101 is ATAPI). Say which, because
             * "no disk" and "a disk this driver does not drive" are different
             * facts and the old message could not tell them apart. */
            vibeos_x86_64_serial_lock();
            vibeos_x86_64_serial_puts("[AHCI] port=0x");
            vibeos_x86_64_serial_print_hex(p);
            vibeos_x86_64_serial_puts(" not a plain SATA disk sig=0x");
            vibeos_x86_64_serial_print_hex(sig);
            vibeos_x86_64_serial_puts("\n");
            vibeos_x86_64_serial_unlock();
            (void)port_stop(unit);
            continue;
        }

        g_ready = 1;
        vibeos_x86_64_serial_lock();
        vibeos_x86_64_serial_puts("[AHCI] port ready: 0x");
        vibeos_x86_64_serial_print_hex((uint64_t)p);
        vibeos_x86_64_serial_puts(" unit=0x");
        vibeos_x86_64_serial_print_hex((uint64_t)g_units);
        vibeos_x86_64_serial_puts(" abar=0x");
        vibeos_x86_64_serial_print_hex(abar);
        vibeos_x86_64_serial_puts("\n");
        vibeos_x86_64_serial_unlock();
        g_units++;
    }
    if (g_units > 0u) {
        return 0;
    }

    vibeos_x86_64_serial_puts("[AHCI] controller found but no SATA disk on any port\n");
    return -1;
}

/* ---- transfers ----------------------------------------------------------- */

/* How many times a wait for the port hit its bound.
 *
 * Both of the waits below already had one - the busy check before a command is
 * issued and the completion poll after it - and both then returned -1, the
 * same value the device's own error bit produces. So "the disk took too long"
 * and "the disk said no" arrived at the block layer as one thing, and
 * VIBEOS_BLK_TIMEOUT, which the boot gate asserts is zero, was produced by
 * nobody at all. A bound with no counter proves nothing about latency.
 *
 * Only these two are counted. The bounds in port_stop and port_start are
 * bring-up, not reachable from a syscall, and P7's property is about the paths
 * a program can wait on. */
/* Acknowledge, in the order the specification requires: the port's own
 * interrupt status first, then the controller's bit for that port. Doing it
 * the other way round leaves the controller believing the port is still
 * asserting and it never raises another one - a hang that looks exactly like a
 * device that stopped working. */
static void ahci_dev_irq(void) {
    if (g_abar == 0) {
        return;
    }
    /* Ours only if the controller says this port raised it: the line may be
     * shared, and every PCI handler is called for it (device.c). */
    {
        uint32_t is = mmio_read(HBA_IS), u;

        for (u = 0; u < g_units; u++) {
            uint32_t port = g_unit_port[u];

            if ((is & (1u << port)) == 0u) {
                continue;
            }
            mmio_write(PORT_BASE(port) + PxIS, mmio_read(PORT_BASE(port) + PxIS));
            mmio_write(HBA_IS, 1u << port);
            g_irq_count++;
        }
    }
}

static uint64_t g_unit_timeouts[AHCI_UNITS];

/* How long a command may take, in timer ticks: five seconds. The bound used to
 * be twenty million turns of the wait below, and once the wait halts each turn
 * lasts until the next interrupt - a tick - so twenty million turns were two
 * days. A command QEMU never completed (three boots in six under host load,
 * 2026-10-22, M-124) therefore never timed out: the core sat in this loop
 * holding the disk, every other core went idle behind it, and the gate saw a
 * silent machine. Time is the bound now, and a command that runs out says what
 * the port held when it did. */
#define AHCI_CMD_TICKS (5u * VIBEOS_HW_TIMER_HZ)

/* The port's registers at a timeout, in one line - one critical section. */
static void ahci_report_timeout(uint32_t unit, uint8_t command, uint64_t lba, uint64_t waited) {
    vibeos_x86_64_serial_lock();
    vibeos_x86_64_serial_puts("[AHCI] command timed out cmd=0x");
    vibeos_x86_64_serial_print_hex(command);
    vibeos_x86_64_serial_puts(" lba=0x");
    vibeos_x86_64_serial_print_hex(lba);
    vibeos_x86_64_serial_puts(" ticks=0x");
    vibeos_x86_64_serial_print_hex(waited);
    vibeos_x86_64_serial_puts(" ci=0x");
    vibeos_x86_64_serial_print_hex(port_read(unit, PxCI));
    vibeos_x86_64_serial_puts(" is=0x");
    vibeos_x86_64_serial_print_hex(port_read(unit, PxIS));
    vibeos_x86_64_serial_puts(" tfd=0x");
    vibeos_x86_64_serial_print_hex(port_read(unit, PxTFD));
    vibeos_x86_64_serial_puts(" serr=0x");
    vibeos_x86_64_serial_print_hex(port_read(unit, PxSERR));
    vibeos_x86_64_serial_puts(" cmd=0x");
    vibeos_x86_64_serial_print_hex(port_read(unit, PxCMD));
    vibeos_x86_64_serial_puts(" irqs=0x");
    vibeos_x86_64_serial_print_hex(g_irq_count);
    vibeos_x86_64_serial_puts("\n");
    vibeos_x86_64_serial_unlock();
}


/* Each disk's own count (M-295). It was the controller's total, given for unit
 * 0 alone: a timeout on any other disk moved nothing the block layer samples
 * around that disk's requests, so it was reported as a medium error. */
static uint64_t ahci_dev_timeouts(uint32_t unit) {
    return unit < AHCI_UNITS ? __atomic_load_n(&g_unit_timeouts[unit], __ATOMIC_RELAXED) : 0ull;
}

static void ahci_count_timeout(uint32_t unit) {
    (void)__atomic_add_fetch(&g_unit_timeouts[unit], 1ull, __ATOMIC_RELAXED);
}

/* Build and run one command. Returns 0 on success. */
/* One command, whatever it is.
 *
 * Generalised from a read/write-only version so that IDENTIFY does not have to
 * duplicate forty lines of FIS construction. Two things this file has already
 * learned the hard way are in that construction - the PRDT byte count is one
 * less than the bytes, and the error bit has to be checked inside the wait
 * rather than after it - and a second copy would have to learn them again. */
/* A command that timed out is still the HBA's: slot 0's bit in PxCI stays
 * set for as long as the controller may be reading its table and moving its
 * data. Until it clears, the command list, table, FIS area and bounce buffer
 * are not this driver's to rewrite, so a request meanwhile is refused rather
 * than built over a command still running (issue #176). */
static int ahci_cmd(uint32_t unit, uint8_t command, uint64_t lba, uint32_t sectors,
                    int write, uint32_t bytes) {
    hba_cmd_header_t *hdr = &g_cmd_lists[unit][0];
    hba_cmd_table_t *tbl = &g_cmd_tables[unit];
    uint8_t *fis = tbl->cfis;
    uint32_t i, spin;
    uint64_t t0, tsc0;

    if (g_unit_outstanding[unit]) {
        if ((port_read(unit, PxCI) & 1u) != 0u) {
            /* The timed-out command still holds the slot. Stopping the port is
             * how it is taken back (M-295): refused for ever, one command a
             * controller lost was a disk lost until the reboot. A port that
             * will not stop keeps it, and this request is refused. */
            (void)ahci_err_recover(unit);
            if ((port_read(unit, PxCI) & 1u) != 0u) {
                return -1;
            }
        }
        g_unit_outstanding[unit] = 0;   /* it finished late; its result is nobody's */
    }

    for (i = 0; i < sizeof(*tbl); i++) {
        ((uint8_t *)tbl)[i] = 0;
    }

    /* A command that moves no data - FLUSH CACHE EXT - has no PRDT entry at
     * all, and no direction. It used to get one regardless, with a count of
     * 0 - 1: 0xFFFFFFFF, reserved bits set, on the command the block layer
     * trusts as its durability barrier. QEMU ignores the table for a no-data
     * command; a controller may reject it (issue #178). */
    hdr->flags = (uint16_t)((5u & 0x1Fu) |                      /* H2D FIS is 5 dwords */
                            ((write && bytes != 0u) ? 0x40u : 0u)); /* W: guest -> device */
    hdr->prdtl = bytes != 0u ? 1u : 0u;
    hdr->prdbc = 0;
    hdr->ctba = (uint32_t)(uintptr_t)tbl;
    hdr->ctbau = 0;

    if (bytes != 0u) {
        tbl->prdt[0].dba = (uint32_t)(uintptr_t)g_bounce[unit];
        tbl->prdt[0].dbau = 0;
        /* The count is bytes minus one, and a driver that writes the plain
         * byte count transfers one byte too many - which on a 512-byte read
         * means the sector after it, silently. 22 bits: 4 MiB at most. */
        tbl->prdt[0].dbc = (bytes - 1u) & 0x003FFFFFu;
    }

    fis[0] = 0x27;                       /* register FIS, host to device */
    fis[1] = 0x80;                       /* C: this is a command         */
    fis[2] = command;
    fis[4] = (uint8_t)(lba & 0xFFu);
    fis[5] = (uint8_t)((lba >> 8) & 0xFFu);
    fis[6] = (uint8_t)((lba >> 16) & 0xFFu);
    fis[7] = 0x40;                       /* LBA mode */
    fis[8] = (uint8_t)((lba >> 24) & 0xFFu);
    fis[9] = (uint8_t)((lba >> 32) & 0xFFu);
    fis[10] = (uint8_t)((lba >> 40) & 0xFFu);
    fis[12] = (uint8_t)(sectors & 0xFFu);
    fis[13] = (uint8_t)((sectors >> 8) & 0xFFu);

    /* Wait for the port to go idle before handing it anything. */
    spin = 0;
    while ((port_read(unit, PxTFD) & (ATA_DEV_BUSY | ATA_DEV_DRQ)) != 0u) {
        if (++spin > 1000000u) {
            /* This request fails; what it leaves behind is a port the next one
             * can use, where it used to be the same busy one. */
            ahci_count_timeout(unit);
            (void)ahci_err_recover(unit);
            return -1;
        }
    }

    port_write(unit, PxIS, 0xFFFFFFFFu);
    port_write(unit, PxCI, 1u);   /* slot 0 */

    spin = 0;
    t0 = g_timer_ticks;
    tsc0 = hw_tsc();
    for (;;) {
        if ((port_read(unit, PxCI) & 1u) == 0u) {
            break;
        }
        /* TFD.ERR, checked inside the loop rather than after it: a command
         * that fails leaves CI set on some controllers, and waiting for a bit
         * that will never clear is a hang rather than an error. */
        if ((port_read(unit, PxTFD) & 0x01u) != 0u) {
            return ahci_err_recover(unit);
        }
        if (++spin > 20000000u || g_timer_ticks - t0 > AHCI_CMD_TICKS || hw_tsc() - tsc0 > HW_DEV_WAIT_TSC) {
            ahci_report_timeout(unit, command, lba, g_timer_ticks - t0);
            ahci_count_timeout(unit);
            g_unit_outstanding[unit] = 1;
            return -1;
        }
        if (ahci_may_halt(spin)) {
            __asm__ __volatile__("hlt" ::: "memory");
        }
    }
    if ((port_read(unit, PxTFD) & 0x01u) != 0u) {
        return -1;
    }
    return 0;
}

static int ahci_xfer(uint32_t unit, uint64_t lba, uint32_t sectors, int write) {
    return ahci_cmd(unit, write ? (uint8_t)ATA_CMD_WRITE_DMA_EX
                          : (uint8_t)ATA_CMD_READ_DMA_EX,
                    lba, sectors, write, sectors * 512u);
}

/* How big the disk is, or 0 if the device would not say.
 *
 * Nothing asked until now, and that is the defect rather than an omission:
 * every AHCI read has been unbounded, so an LBA past the end of the medium
 * went straight to the controller. The block layer refuses to register a
 * device that cannot state its size, because a device with no size cannot
 * have its requests bounds-checked - and an unchecked bound is the difference
 * between an error and a disk written at the wrong offset.
 *
 * LBA48 first, LBA28 second, and both are read rather than assuming the
 * first: word 83 bit 10 says whether the 48-bit fields mean anything, and a
 * driver that reads them unconditionally gets a plausible number from a disk
 * that never filled them in. */
static uint64_t ahci_identify_sectors(uint32_t unit) {
    const uint8_t *id = g_bounce[unit];
    uint64_t lba48;
    uint32_t lba28;
    uint32_t i;

    for (i = 0; i < 512u; i++) {
        g_bounce[unit][i] = 0;
    }
    if (ahci_cmd(unit, (uint8_t)ATA_CMD_IDENTIFY, 0, 0, 0, 512u) != 0) {
        return 0;
    }

    /* Little-endian 16-bit words, assembled by hand: this runs before
     * anything has established that the structure is aligned or that the
     * compiler will not widen a load across a word boundary. */
    if ((((uint32_t)id[83 * 2] | ((uint32_t)id[83 * 2 + 1] << 8)) & (1u << 10))
            != 0u) {
        lba48 = 0;
        for (i = 0; i < 8u; i++) {
            lba48 |= (uint64_t)id[100 * 2 + i] << (8u * i);
        }
        if (lba48 != 0ull) {
            return lba48;
        }
    }
    lba28 = 0;
    for (i = 0; i < 4u; i++) {
        lba28 |= (uint32_t)id[60 * 2 + i] << (8u * i);
    }
    return (uint64_t)lba28;
}

static uint64_t ahci_dev_sectors(uint32_t unit) {
    uint64_t n;

    if (!g_ready || unit >= g_units || ahci_lock(unit) != 0) {
        return 0;
    }
    n = ahci_identify_sectors(unit);
    ahci_unlock(unit);
    return n;
}

static int ahci_dev_read_many(uint32_t unit, uint64_t lba, void *buf, uint32_t sectors) {
    uint8_t *out = (uint8_t *)buf;
    uint32_t done = 0;

    if (!g_ready || unit >= g_units || sectors == 0u) {
        return -1;
    }
    if (ahci_lock(unit) != 0) {
        return -1;
    }
    while (done < sectors) {
        uint32_t chunk = sectors - done;
        uint32_t i;

        if (chunk > AHCI_BOUNCE_BYTES / 512u) {
            chunk = AHCI_BOUNCE_BYTES / 512u;
        }
        if (ahci_xfer(unit, lba + done, chunk, 0) != 0) {
            ahci_unlock(unit);
            return -1;
        }
        for (i = 0; i < chunk * 512u; i++) {
            out[(uint64_t)done * 512ull + i] = g_bounce[unit][i];
        }
        done += chunk;
    }
    ahci_unlock(unit);
    return 0;
}

/* The mirror of read_many, through the same bounce buffer.
 *
 * The chunking is the bounce buffer's size and not the controller's: every
 * transfer here is staged through g_bounce, so a run longer than it has to be
 * split whatever the hardware could manage in one command. Splitting for a
 * reason that is this kernel's rather than the device's is worth saying out
 * loud - it is the number to raise if AHCI writes ever matter for speed. */
static int ahci_dev_write_many(uint32_t unit, uint64_t lba, const void *buf,
                               uint32_t sectors) {
    const uint8_t *in = (const uint8_t *)buf;
    uint32_t done = 0;

    if (!g_ready || unit >= g_units || sectors == 0u) {
        return -1;
    }
    if (ahci_lock(unit) != 0) {
        return -1;
    }
    while (done < sectors) {
        uint32_t chunk = sectors - done;
        uint32_t i;

        if (chunk > AHCI_BOUNCE_BYTES / 512u) {
            chunk = AHCI_BOUNCE_BYTES / 512u;
        }
        for (i = 0; i < chunk * 512u; i++) {
            g_bounce[unit][i] = in[(uint64_t)done * 512ull + i];
        }
        if (ahci_xfer(unit, lba + done, chunk, 1) != 0) {
            ahci_unlock(unit);
            return -1;
        }
        done += chunk;
    }
    ahci_unlock(unit);
    return 0;
}

/* FLUSH CACHE EXT.
 *
 * The command was defined in this file from the beginning and never issued -
 * one more of the declared-and-unused family this kernel keeps producing. It
 * carries no data, so the byte count is zero and there is no PRDT entry.
 */
static int ahci_dev_barrier(uint32_t unit) {
    int rc;

    if (!g_ready || unit >= g_units) {
        return -1;
    }
    if (ahci_lock(unit) != 0) {
        return -1;
    }
    rc = ahci_cmd(unit, (uint8_t)ATA_CMD_FLUSH_EX, 0, 0, 1, 0u);
    ahci_unlock(unit);
    return rc;
}

/* Its counters, on its own line (C7): ahci_irqs was an accessor kmain.c called
 * through a weak default, beside the other disk's. The gate reads the name, not
 * the line it sits on. */
static void ahci_dev_report(vibeos_dev_write_fn out, void *ctx) {
    vibeos_devline_t l;

    vibeos_devline_start(&l, "[AHCI] ahci_irqs=");
    vibeos_devline_hex(&l, ahci_dev_irqs());
    vibeos_devline_str(&l, " timeouts=");
    {
        uint64_t total = 0;
        uint32_t u;

        for (u = 0; u < AHCI_UNITS; u++) {
            total += ahci_dev_timeouts(u);
        }
        vibeos_devline_hex(&l, total);
    }
    vibeos_devline_str(&l, " links_reset=");
    vibeos_devline_hex(&l, __atomic_load_n(&g_comresets, __ATOMIC_RELAXED));
    vibeos_devline_end(&l, out, ctx);
}

static int ahci_dev_irq_entry(void) {
    ahci_dev_irq();
    return 0;
}

/* The probe is the init, with the vector the registry assigned. */
static int ahci_dev_probe(const vibeos_dev_env_t *env) {
    g_vector = env->vector;
    return ahci_dev_init();
}

static uint32_t ahci_dev_units(void) {
    return g_ready ? g_units : 0u;
}

static const vibeos_block_ops_t g_ahci_dev_ops = {
    .units = ahci_dev_units,
    .read_many = ahci_dev_read_many,
    .write_many = ahci_dev_write_many,
    .barrier = ahci_dev_barrier,
    .sectors = ahci_dev_sectors,
    .timeouts = ahci_dev_timeouts,
};

/* A PCI device: its interrupt is the line it routes to env->vector, so no
 * legacy line is declared. */
static const vibeos_device_t g_ahci_dev_device = {
    .name = "ahci",
    .cls = VIBEOS_DEV_BLOCK,
    .isa_irq = VIBEOS_DEVICE_NO_IRQ,
    .probe = ahci_dev_probe,
    .irq = ahci_dev_irq_entry,
    .selftest = 0,
    .report = ahci_dev_report,
    .ops = &g_ahci_dev_ops,
};
VIBEOS_DEVICE(g_ahci_dev_device);
