/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Legacy virtio-blk over PCI: a real block-device driver (image-only).
 *
 * QEMU attaches the disk as a transitional virtio-blk-pci device (0x1AF4:0x1001)
 * exposing the legacy I/O register interface at BAR0. This driver enumerates it
 * on the PCI bus, sets up a single virtqueue in identity-mapped memory, and does
 * polled 512-byte sector reads - enough to back a read-only filesystem.
 *
 * ## More than one (F3 step 4)
 *
 * Every piece of this driver's state used to be a global: one queue, one
 * header, one bounce buffer, one lock - so it drove the first virtio-blk
 * device on the bus and no other. A machine that repairs its own disk needs to
 * see the disk it is not running from, and F4's installer writes to one. The
 * state is a unit now (`vblk_t`), one per device found, each with its own
 * queue, buffer and lock; nothing is shared between two disks but the code.
 */

#include <stdint.h>

#include "vibeos/arch_x86_64.h"
#include "vibeos/device.h"
#include "vibeos/blockdev.h"
#include "arch_hw_internal.h"   /* g_timer_ticks, VIBEOS_HW_TIMER_HZ */

/* How long a request may take, in time rather than in turns of the wait.
 *
 * The bound used to be a hundred million turns, written when every turn was a
 * `pause`. Since the wait halts, a turn lasts until the next interrupt - a
 * tick - so the bound was eleven days, and a request QEMU never completed
 * left the core in the wait holding the disk: one clang Debug boot of PR #203
 * wedged in hw_swap_bringup with every other core idle behind it. AHCI had
 * exactly this and was fixed as M-124; this driver kept the old bound. */
#define VBLK_REQ_TICKS (5u * VIBEOS_HW_TIMER_HZ)

/* ---- port I/O ------------------------------------------------------------ */

/* How many times a wait for the device hit its bound.
 *
 * P7 wants every wait reachable from a syscall to have a bound *and*
 * a counter a gate can assert on. The bound was here; the counter was
 * not, so a timeout was indistinguishable from any other failure by
 * the time it reached the block layer - and VIBEOS_BLK_TIMEOUT, which
 * the boot gate asserts is zero, was produced by nobody. */

static inline void vb_outb(uint16_t p, uint8_t v)  { __asm__ __volatile__("outb %0,%1"::"a"(v),"Nd"(p)); }
static inline void vb_outw(uint16_t p, uint16_t v) { __asm__ __volatile__("outw %0,%1"::"a"(v),"Nd"(p)); }
static inline void vb_outl(uint16_t p, uint32_t v) { __asm__ __volatile__("outl %0,%1"::"a"(v),"Nd"(p)); }
static inline uint8_t  vb_inb(uint16_t p) { uint8_t v;  __asm__ __volatile__("inb %1,%0":"=a"(v):"Nd"(p)); return v; }
static inline uint16_t vb_inw(uint16_t p) { uint16_t v; __asm__ __volatile__("inw %1,%0":"=a"(v):"Nd"(p)); return v; }
static inline uint32_t vb_inl(uint16_t p) { uint32_t v; __asm__ __volatile__("inl %1,%0":"=a"(v):"Nd"(p)); return v; }

/* ---- PCI config space ---------------------------------------------------- */


static uint32_t pci_read32(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t off) {
    return hw_pci_cfg_read(bus, dev, fn, off);   /* one lock for 0xCF8 (M-205) */
}

static void pci_write32(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t off, uint32_t val) {
    hw_pci_cfg_write(bus, dev, fn, off, val);
}

/* ---- legacy virtio register offsets (from BAR0 I/O base) ----------------- */

#define VIRTIO_HOST_FEATURES 0x00u
#define VIRTIO_GUEST_FEATURES 0x04u
#define VIRTIO_QUEUE_PFN 0x08u
#define VIRTIO_QUEUE_SIZE 0x0Cu
#define VIRTIO_QUEUE_SELECT 0x0Eu
#define VIRTIO_QUEUE_NOTIFY 0x10u
#define VIRTIO_STATUS 0x12u
#define VIRTIO_ISR 0x13u

#define VIRTIO_STATUS_ACK 1u
#define VIRTIO_STATUS_DRIVER 2u
#define VIRTIO_STATUS_DRIVER_OK 4u
#define VIRTIO_STATUS_FEATURES_OK 8u

/* VIRTIO_BLK_F_FLUSH: the device has a volatile cache and takes a command to
 * empty it. */
#define VIRTIO_BLK_F_FLUSH (1u << 9)

#define VRING_DESC_F_NEXT 1u
#define VRING_DESC_F_WRITE 2u

struct virtq_desc {
    uint64_t addr;
    uint32_t len;
    uint16_t flags;
    uint16_t next;
} __attribute__((packed));

struct virtq_avail {
    uint16_t flags;
    uint16_t idx;
    uint16_t ring[];
} __attribute__((packed));

struct virtq_used_elem {
    uint32_t id;
    uint32_t len;
} __attribute__((packed));

struct virtq_used {
    uint16_t flags;
    uint16_t idx;
    struct virtq_used_elem ring[];
} __attribute__((packed));

struct virtio_blk_req {
    uint32_t type;
    uint32_t reserved;
    uint64_t sector;
} __attribute__((packed));

/* ---- I6: completion by interrupt ------------------------------------------
 *
 * The device raises an interrupt when it has put something in the used ring.
 * Until now nobody listened: both transfers spun on `g_used->idx` up to a
 * hundred million times, which works and costs a core.
 *
 * What the interrupt buys is not correctness - the ring check was already
 * correct - it is that the waiting core can stop. The wait halts now instead
 * of spinning, and the interrupt is what wakes it. That makes the interrupt
 * load-bearing for latency while leaving the ring as the single source of
 * truth about what completed, which is the conservative half of the split:
 * a missed interrupt costs a timer tick of latency, not a lost completion.
 *
 * Counted both ways, because "the interrupt is wired up" and "the interrupt
 * does anything" are different claims and only the second is worth making. The
 * gate asserts irq_completions is not zero: an interrupt that never fires
 * leaves this exactly as slow as it was, silently. */
/* Declared here rather than pulled in from a header: this is the only thing
 * this driver needs from the interrupt controller, and gcc would have accepted
 * the implicit declaration with a warning while clang refuses it - which is a
 * trap this tree has been caught by before. */
extern int vibeos_x86_64_ioapic_route_pci(uint8_t irq, uint8_t vector, uint32_t dest);
extern void vibeos_x86_64_irq_probe(uint8_t gsi);

/* How many devices this driver drives. Each costs its queue and its bounce
 * buffer, about eighty kilobytes, in the kernel image. */
#define VBLK_MAX_UNITS 4u

/* Sectors per request: see VIRTIO_BLK_MAX_SECTORS's note below. */
#define VIRTIO_BLK_MAX_SECTORS 128u

typedef struct {
    /* Page-aligned virtqueue region (identity-mapped: phys == virt). */
    uint8_t vq[16384] __attribute__((aligned(4096)));
    /* The data descriptor names this, never the caller's buffer: see the note
     * at vblk_rw_n. */
    uint8_t bounce[VIRTIO_BLK_MAX_SECTORS * 512u] __attribute__((aligned(4096)));
    struct virtio_blk_req req __attribute__((aligned(16)));
    volatile uint8_t status __attribute__((aligned(16)));

    uint16_t io_base;
    uint16_t qsz;
    struct virtq_desc *desc;
    struct virtq_avail *avail;
    struct virtq_used *used;
    uint16_t last_used;

    uint8_t bus;
    uint8_t dev;
    uint8_t irq_line;
    uint8_t irq_pin;
    uint32_t pci_cmd;
    uint8_t irq_ready;
    volatile uint32_t irq_count;
    uint64_t irq_completions;
    uint64_t poll_completions;
    /* How many times a wait for the device hit its bound. P7 wants every wait
     * reachable from a syscall to have a bound *and* a counter a gate can
     * assert on: VIBEOS_BLK_TIMEOUT, which the boot gate asserts is zero, was
     * once produced by nobody. */
    uint64_t timeouts;
    /* How many times the device was reset to take back a request it never
     * answered. On the [VBLK] line; a healthy boot has none. */
    uint64_t resets;
    int ready;
    /* The device said it caches writes and takes a flush (VIRTIO_BLK_F_FLUSH). */
    int has_flush;
    /* Sector count, read from the device's own configuration space. Asking the
     * device beats trusting a partition table about where the disk ends. */
    uint64_t capacity;
    /* See blk_lock. */
    volatile int lock;
    /* See vblk_quiesced. */
    int outstanding;
} vblk_t;

/* quota: none - the machine's own hardware; no program adds one. */
static vblk_t g_vb[VBLK_MAX_UNITS];
static uint32_t g_units;

/* The interrupt vector the device registry gave this driver (C7); 0 when
 * none, and then the driver polls. Every unit's line is routed to it, and the
 * handler asks each unit whether it was the one. */
static uint32_t g_vector;

/* May this core halt while it waits?
 *
 * Interrupts must actually be enabled: halting during bring-up, with no timer
 * yet and interrupts off, stopped the boot dead in kernel_early_init. And spin
 * a little first: a transfer the device has already finished - most of them -
 * completes before the first check, and halting at once would add an
 * interrupt round trip to the common case to save nothing. */
/* The APIC id the completion interrupt is routed to (see the route below). */
#define VBLK_IRQ_DEST 0u

static int blk_may_halt(const vblk_t *u, uint64_t spins) {
    uint64_t flags;

    if (!u->irq_ready || spins < 1024ull) {
        return 0;
    }
    /* Only the core the completion is routed to. The I/O APIC sends this
     * device's interrupt to VBLK_IRQ_DEST alone, so any other core that
     * halted here slept until its own timer tick for a transfer that had long
     * finished: 6.5 s of the boot's swap load, measured. */
    if (vibeos_x86_64_cpu_id() != VBLK_IRQ_DEST) {
        return 0;
    }
    __asm__ __volatile__("pushfq; pop %0" : "=r"(flags));
    return (flags & 0x200ull) != 0ull;   /* IF */
}

/* A counter summed over the units, for the one [VBLK] line: 0 interrupts
 * raised, 1 completions an interrupt ended, 2 completions polling ended,
 * 3 timeouts, 4 resets. "Did it fire at all" is the claim the gate makes of
 * the first. */
static uint64_t vblk_sum(uint32_t which) {
    uint64_t n = 0;
    uint32_t i;

    for (i = 0; i < g_units; i++) {
        n += which == 0u ? (uint64_t)g_vb[i].irq_count
           : which == 1u ? g_vb[i].irq_completions
           : which == 2u ? g_vb[i].poll_completions
           : which == 3u ? g_vb[i].timeouts
           : which == 5u ? (uint64_t)(g_vb[i].has_flush != 0)
           : g_vb[i].resets;
    }
    return n;
}

/* Called from the interrupt dispatcher. Acks the device and says that
 * something arrived; it deliberately does not touch the used ring, so there is
 * exactly one place that consumes completions and it is the waiter. Two
 * consumers of one ring is the defect this driver already had once.
 *
 * The line may be shared, by two of these or by anything else, so each unit is
 * asked: bit 0 of the ISR says its queue has something, and reading the ISR is
 * the acknowledgement. */
static void vblk_dev_irq(void) {
    uint32_t i;

    for (i = 0; i < g_units; i++) {
        if (g_vb[i].io_base != 0u && (vb_inb(g_vb[i].io_base + VIRTIO_ISR) & 1u)) {
            g_vb[i].irq_count++;
        }
    }
}

static uint64_t align_up(uint64_t v, uint64_t a) { return (v + a - 1u) & ~(a - 1u); }

/* One request is in flight at a time, and everything describing it is a single
 * global: one header, one status byte, descriptors 0 to 2, one used index. Two
 * cores reading at once therefore did not race over some window, they simply
 * overwrote each other - and both ways it goes wrong were seen in the same
 * boot. One core's sector number lands in the other core's request, so a read
 * succeeds and returns somebody else's data, which arrives upstream as a
 * filesystem that has gone bad. And whichever core consumes the used index
 * first advances it past the other's completion, leaving that one spinning on
 * a notification that has already been taken: a hundred million pauses of
 * total silence, which is what a wedged machine looks like from outside.
 *
 * Interrupts stay on. Nothing in an interrupt handler touches the disk, so a
 * handler can never want this lock, and a two-megabyte transfer with the timer
 * off is exactly the thing that has been mistaken for a hang here before. */
static void blk_lock(vblk_t *u) {
    while (__sync_lock_test_and_set(&u->lock, 1)) {
        while (u->lock) {
            __asm__ __volatile__("pause" ::: "memory");
        }
    }
}

static void blk_unlock(vblk_t *u) {
    __sync_lock_release(&u->lock);
}

/* Find the next transitional virtio-blk device from PCI table entry *k on,
 * fill the unit's PCI fields, and return its BAR0 I/O base; *k is left past it
 * so the next call finds the next one. */
static uint16_t virtio_blk_find(vblk_t *u, uint32_t *k_io) {
    uint32_t k;
    /* Through the machine's table, read once (#163), not a scan of its own. */
    for (k = *k_io; k < hw_pci_count(); k++) {
        {
            const hw_pci_fn_t *pf = hw_pci_at(k);
            uint8_t bus = pf->bus, dev = pf->dev;
            uint32_t id = pf->id;
            uint32_t bar0, cmd;
            if (pf->fn != 0u) {
                continue;   /* function 0, as the scan this replaces looked */
            }
            if ((id & 0xFFFFu) != 0x1AF4u) {
                continue;
            }
            if ((id >> 16) != 0x1001u) { /* transitional virtio-blk */
                continue;
            }
            /* Enable I/O space + bus mastering (DMA). */
            cmd = pci_read32((uint8_t)bus, (uint8_t)dev, 0, 0x04);
            /* I/O space and bus mastering on, and INTx *off*-disable.
             *
             * Bit 10 of the command register is Interrupt Disable, and this
             * line used to OR into whatever the firmware left there. UEFI
             * leaves it set - it has no use for the device's interrupts - so
             * the device raised none, the driver polled for every transfer,
             * and nothing said so. Clearing it is the difference between an
             * interrupt that is routed and one that arrives. */
            pci_write32((uint8_t)bus, (uint8_t)dev, 0, 0x04,
                        (cmd | 0x5u) & ~0x400u);
            bar0 = pci_read32((uint8_t)bus, (uint8_t)dev, 0, 0x10);
            if ((bar0 & 1u) == 0) {
                continue; /* not an I/O BAR */
            }
            /* The interrupt line, from the same config space and at the same
             * time. Read here rather than looked up later because "which
             * device did we pick" is exactly the question a second scan gets
             * wrong on a machine with two of them. */
            {
                uint32_t ints = pci_read32((uint8_t)bus, (uint8_t)dev, 0, 0x3Cu);
                u->irq_line = (uint8_t)(ints & 0xFFu);
                u->irq_pin = (uint8_t)((ints >> 8) & 0xFFu);
                u->pci_cmd = pci_read32((uint8_t)bus, (uint8_t)dev, 0, 0x04u);
                u->bus = (uint8_t)bus;
                u->dev = (uint8_t)dev;
            }
            *k_io = k + 1u;
            return (uint16_t)(bar0 & 0xFFFCu);
        }
    }
    *k_io = k;
    return 0;
}

/* Bring the device from reset to DRIVER_OK with an empty queue. The init path
 * and the recovery after a timeout (issue #176) are the same sequence, and a
 * second copy would be the one that drifts. The queue size is read again,
 * because a reset device is entitled to forget it. 0 on success. */
static int vblk_queue_setup(vblk_t *u) {
    uint64_t desc_off, avail_off, used_off;
    uint32_t i;

    vb_outb(u->io_base + VIRTIO_STATUS, 0);                       /* reset      */
    vb_outb(u->io_base + VIRTIO_STATUS, VIRTIO_STATUS_ACK);
    vb_outb(u->io_base + VIRTIO_STATUS, VIRTIO_STATUS_ACK | VIRTIO_STATUS_DRIVER);
    /* The flush is the one feature taken (M-301). A driver that did not accept
     * it and sent the command anyway was outside the specification, whose
     * device without the feature writes through: there a barrier has nothing to
     * ask for, and here it is asked only of a device that offered it. */
    u->has_flush = (vb_inl(u->io_base + VIRTIO_HOST_FEATURES) & VIRTIO_BLK_F_FLUSH) != 0u;
    vb_outl(u->io_base + VIRTIO_GUEST_FEATURES, u->has_flush ? VIRTIO_BLK_F_FLUSH : 0u);

    vb_outw(u->io_base + VIRTIO_QUEUE_SELECT, 0);
    u->qsz = vb_inw(u->io_base + VIRTIO_QUEUE_SIZE);
    /* A request is a chain of three descriptors - header, data, status - so a
     * queue shorter than that put the third past the table, onto the
     * available ring the device reads (issue #185). */
    if (u->qsz < 3u || u->qsz > 256u) {
        vibeos_x86_64_serial_puts("[VIRTIO] unsupported queue size\n");
        return -1;
    }

    for (i = 0; i < sizeof(u->vq); i++) {
        u->vq[i] = 0;
    }
    desc_off = 0;
    avail_off = (uint64_t)u->qsz * sizeof(struct virtq_desc);
    used_off = align_up(avail_off + 6u + 2u * u->qsz, 4096u);
    if (used_off + 6u + 8u * u->qsz > sizeof(u->vq)) {
        vibeos_x86_64_serial_puts("[VIRTIO] virtqueue too large for static buffer\n");
        return -1;
    }
    u->desc = (struct virtq_desc *)(void *)(u->vq + desc_off);
    u->avail = (struct virtq_avail *)(void *)(u->vq + avail_off);
    u->used = (struct virtq_used *)(void *)(u->vq + used_off);
    u->last_used = 0;

    /* Legacy: queue address is the page frame number of the queue region. */
    vb_outl(u->io_base + VIRTIO_QUEUE_PFN, (uint32_t)((uint64_t)(uintptr_t)u->vq >> 12));

    vb_outb(u->io_base + VIRTIO_STATUS,
            VIRTIO_STATUS_ACK | VIRTIO_STATUS_DRIVER | VIRTIO_STATUS_DRIVER_OK);
    return 0;
}

static int vblk_unit_init(vblk_t *u, uint32_t *k) {

    u->io_base = virtio_blk_find(u, k);
    if (u->io_base == 0) {
        return -1;
    }

    if (vblk_queue_setup(u) != 0) {
        u->io_base = 0;
        return -1;
    }

    /* Device-specific configuration follows the legacy header at offset 20
     * while MSI-X is disabled, and capacity is its first field. */
    u->capacity = (uint64_t)vb_inl(u->io_base + 20u) |
                 ((uint64_t)vb_inl(u->io_base + 24u) << 32);

    /* Route the device's interrupt to vector 43, next to the two the PS/2
     * controller already uses. Failure is not fatal: the wait falls back to
     * spinning exactly as it did before, and the counter says so - which is
     * the difference between a degraded machine and a mysterious one. */
    /* Routed, and it does not deliver. What is known, so the next attempt
     * starts from evidence rather than from the top:
     *
     *   the device has an INTA pin (config 0x3D reads 1);
     *   INTx is enabled - bit 10 of the command register is clear, and it was
     *     not before, because this driver used to OR into whatever UEFI left
     *     there and UEFI leaves it set. That fix is real and is kept;
     *   the entry is programmed level-triggered and active low, which is what
     *     a PCI line needs and what the ISA routing path did not do. Also real,
     *     also kept, and it is why vibeos_x86_64_ioapic_route_pci exists;
     *   the Line register says 11, and routing 11 delivers nothing. Routing
     *     GSI 16..19 as well - the usual q35 mapping for PCI INTA..D, since
     *     this kernel does not parse the ACPI _PRT - delivers nothing either.
     *     So the mapping is not the remaining problem, or not only it.
     *
     * Both of those were then checked, with vibeos_x86_64_irq_probe, and both
     * came back clean:
     *
     *   [APIC] probe gsi=0xb redir_lo=0xa02b redir_hi=0x0 svr=0x1ff
     *          pic_mask=0xffff iso_count=0x5
     *
     * redir_lo 0xa02b is vector 43, level triggered, active low, unmasked,
     * fixed delivery, physical destination - exactly right. svr bit 8 is set,
     * so the local APIC is software-enabled. Both 8259s are fully masked, so
     * nothing is stealing the line. Vector 43 has an IDT entry: 48 are wired.
     *
     * And then the measurement that actually splits the question. Routing
     * *every* GSI 0..23 to vector 43 still produced zero interrupts. So it is
     * not the mapping, not the trigger mode, not the mask, not the IDT and not
     * the local APIC: **the device is not raising an interrupt at all.**
     *
     * Which moves the next investigation to the other side of the wire, where
     * it should have started: the virtqueue configuration. The candidates are
     * VIRTQ_AVAIL_F_NO_INTERRUPT in avail->flags (this driver never writes
     * that field and the queue is in .bss, so it should be zero - worth
     * confirming rather than assuming, since assuming is what cost the last
     * three attempts), and MSI-X, which QEMU's virtio-blk-pci advertises by
     * default and which changes how the device signals.
     *
     * The driver is correct meanwhile: it polls, exactly as it did before, and
     * the counters below say so out loud rather than leaving it to be noticed.
     */
    if (g_vector != 0u && u->irq_line != 0u && u->irq_line < 24u &&
        vibeos_x86_64_ioapic_route_pci(u->irq_line, (uint8_t)g_vector, VBLK_IRQ_DEST) == 0) {
        u->irq_ready = 1u;
    }
    /* The other side of the wire, now that the interrupt controller has been
     * cleared of suspicion. Two facts:
     *
     *   avail->flags bit 0 is VIRTQ_AVAIL_F_NO_INTERRUPT - the driver telling
     *     the device not to bother. Never written here, and the queue is in
     *     .bss, so it should read zero. Confirming rather than assuming is the
     *     whole lesson of the previous three attempts.
     *
     *   the MSI-X capability, if the device has one. QEMU advertises it on
     *     virtio-blk-pci by default, and a device signalling through MSI-X
     *     raises no INTx at all - which would explain every measurement so far
     *     without anything being wrong with the routing.
     */
    {
        uint8_t cap = (uint8_t)(pci_read32(u->bus, u->dev, 0, 0x34u) & 0xFFu);
        uint32_t msix_ctrl = 0xFFFFFFFFu;
        uint32_t guard = 0;

        while (cap >= 0x40u && guard++ < 48u) {
            uint32_t hdr = pci_read32(u->bus, u->dev, 0, cap);
            if ((hdr & 0xFFu) == 0x11u) {        /* MSI-X */
                msix_ctrl = hdr >> 16;
                break;
            }
            cap = (uint8_t)((hdr >> 8) & 0xFFu);
        }
        vibeos_x86_64_serial_lock();
        vibeos_x86_64_serial_puts("[VIRTIO] avail_flags=0x");
        vibeos_x86_64_serial_print_hex((uint64_t)u->avail->flags);
        vibeos_x86_64_serial_puts(" msix_ctrl=0x");
        vibeos_x86_64_serial_print_hex((uint64_t)msix_ctrl);
        vibeos_x86_64_serial_puts("\n");
        vibeos_x86_64_serial_unlock();
    }
    vibeos_x86_64_irq_probe(u->irq_line);
    vibeos_x86_64_serial_puts("[VIRTIO] blk irq line=0x");
    vibeos_x86_64_serial_print_hex((uint64_t)u->irq_line);
    vibeos_x86_64_serial_puts(" pin=0x");
    vibeos_x86_64_serial_print_hex((uint64_t)u->irq_pin);
    vibeos_x86_64_serial_puts(" cmd=0x");
    vibeos_x86_64_serial_print_hex((uint64_t)u->pci_cmd);
    vibeos_x86_64_serial_puts(u->irq_ready ? " routed\n" : " NOT routed\n");

    u->ready = 1;
    vibeos_x86_64_serial_puts("[VIRTIO] virtio-blk ready (io=0x");
    vibeos_x86_64_serial_print_hex(u->io_base);
    vibeos_x86_64_serial_puts(" qsz=0x");
    vibeos_x86_64_serial_print_hex(u->qsz);
    vibeos_x86_64_serial_puts(")\n");
    return 0;
}

/* Every virtio-blk device on the bus, in table order, up to VBLK_MAX_UNITS.
 * 0 when at least one came up. */
static int vblk_dev_init(void) {
    uint32_t k = 0;

    while (g_units < VBLK_MAX_UNITS) {
        vblk_t *u = &g_vb[g_units];

        if (vblk_unit_init(u, &k) != 0) {
            if (u->io_base == 0u && k >= hw_pci_count()) {
                break;
            }
            continue;   /* this one would not set up; try the next */
        }
        g_units++;   /* published last: the unit is complete first */
    }
    if (g_units == 0u) {
        vibeos_x86_64_serial_puts("[VIRTIO] no virtio-blk device found\n");
        return -1;
    }
    return 0;
}

/* Transfer one 512-byte sector. buf must be identity-mapped (phys == virt).
 * `write` selects VIRTIO_BLK_T_OUT; the data descriptor is device-writable only
 * for reads. */
/* Sectors per request.
 *
 * One request per 512-byte sector is correct and unusably slow: the cost here
 * is per request, not per byte - a descriptor chain, a notify, and a polled
 * wait for the device to come back. Reading a two-megabyte program that way
 * takes about four thousand round trips and roughly two minutes under
 * emulation. virtio-blk takes the transfer size from the data descriptor, so
 * the same three descriptors can carry sixty-four kilobytes as easily as one
 * sector. */
/* The data descriptor names this, never the caller's buffer.
 *
 * A request that times out is still the device's (#176), and the device may
 * yet follow its descriptors - but the caller has had -1 back and reuses its
 * buffer, which may be a stack frame or a page that has gone back to the
 * allocator. A late DMA would then write a disk sector into whatever lives
 * there now. The driver owns this buffer, and while a request is outstanding
 * nothing else is submitted, so a late transfer lands here and nowhere else.
 * Under the disk lock; one copy per request is the price. */

/* The completion of the one request in flight, taken off the used ring. The
 * index moving said only that the device added something: it must have added
 * exactly one element, and that element must name chain 0, the only chain this
 * driver submits. Anything else is not this request's completion, and the
 * status byte and bounce buffer are not its result (issue #187). The index is
 * taken whatever it says, so a bad completion is not consumed again by the
 * next request. Returns 1 for a completion of this request. */
static int vblk_take_completion(vblk_t *u) {
    uint16_t idx = u->used->idx;
    uint16_t slot = (uint16_t)(u->last_used % u->qsz);
    int ok = (uint16_t)(idx - u->last_used) == 1u && u->used->ring[slot].id == 0u;

    u->last_used = idx;
    if (!ok) {
        vibeos_x86_64_serial_puts("[VIRTIO] completion for no request in flight\n");
    }
    return ok;
}

/* A request that timed out is the device's until the device is reset: its
 * descriptors name u->req, u->status and u->bounce, and it may yet follow them.
 * The timeout resets it at once (vblk_reset, below); if that fails the flag
 * stays set and the next request resets again instead of being refused for
 * the rest of the boot (issue #176). A completion that does turn up late is
 * taken off and dropped - it answers nobody now. Under the lock. */

/* How many times the device was reset to take back a request it never
 * answered. On the [VBLK] line; a healthy boot has none. */

/* Take the queue back from a device that will not give it back (issue #176).
 * Writing 0 to the status register is a reset, and by the virtio spec a reset
 * device drops its queues - so nothing it was handed can still be followed,
 * and the request that timed out is gone rather than late. Before this, one
 * request the device never completed refused every later one for the rest of
 * the boot: a disk that failed to answer once was a dead disk. AHCI's
 * g_ahci_outstanding waits for the late completion instead; virtio has a
 * reset that is defined to end it, so it does not wait.
 * Under the lock. 0 when the queue is the driver's again. */
static int vblk_reset(vblk_t *u) {
    u->resets++;
    vibeos_x86_64_serial_puts("[VIRTIO] device reset after a timeout\n");
    if (vblk_queue_setup(u) != 0) {
        return -1;
    }
    u->outstanding = 0;
    return 0;
}

static int vblk_quiesced(vblk_t *u) {
    if (!u->outstanding) {
        return 0;
    }
    if (u->used->idx == u->last_used) {
        /* Still unanswered: the reset at the timeout did not take, so the
         * first request after it tries again rather than being refused. */
        return vblk_reset(u);
    }
    u->last_used = u->used->idx;
    u->outstanding = 0;
    return 0;
}

static int virtio_blk_rw_n(vblk_t *u, uint64_t sector, void *buf, uint32_t sectors, int write) {
    uint16_t head;

    if (!u->ready || !buf || sectors == 0u || sectors > VIRTIO_BLK_MAX_SECTORS) {
        return -1;
    }
    blk_lock(u);
    if (vblk_quiesced(u) != 0) {
        blk_unlock(u);
        return -1;
    }
    u->req.type = write ? 1u : 0u;   /* OUT (write) / IN (read) */
    u->req.reserved = 0;
    u->req.sector = sector;
    u->status = 0xFF;

    u->desc[0].addr = (uint64_t)(uintptr_t)&u->req;
    u->desc[0].len = sizeof(struct virtio_blk_req);
    u->desc[0].flags = VRING_DESC_F_NEXT;
    u->desc[0].next = 1;
    if (write) {
        __builtin_memcpy(u->bounce, buf, 512u * sectors);
    }
    u->desc[1].addr = (uint64_t)(uintptr_t)u->bounce;
    u->desc[1].len = 512u * sectors;
    u->desc[1].flags = write ? VRING_DESC_F_NEXT
                            : (VRING_DESC_F_NEXT | VRING_DESC_F_WRITE);
    u->desc[1].next = 2;
    u->desc[2].addr = (uint64_t)(uintptr_t)&u->status;
    u->desc[2].len = 1;
    u->desc[2].flags = VRING_DESC_F_WRITE;
    u->desc[2].next = 0;

    head = u->avail->idx % u->qsz;
    u->avail->ring[head] = 0; /* descriptor chain head */
    __asm__ __volatile__("sfence" ::: "memory");
    u->avail->idx++;
    __asm__ __volatile__("sfence" ::: "memory");

    vb_outw(u->io_base + VIRTIO_QUEUE_NOTIFY, 0);

    /* Poll for completion. */
    {
        uint64_t spins = 0;
        uint64_t t0 = g_timer_ticks, tsc0 = hw_tsc();
        uint32_t irq_before = u->irq_count;

        /* Waits rather than spins.
         *
         * This loop used to burn up to a hundred million iterations of `pause`
         * on the core that issued the transfer. The used ring is still the
         * only thing that says *what* completed - two consumers of one used
         * index is a defect this driver has already had, so the interrupt
         * handler deliberately does not touch it - but the core no longer has
         * to keep asking.
         *
         * `hlt` is safe here: this driver's lock leaves interrupts enabled,
         * which was a deliberate decision when the lock was added, and the
         * timer would wake this core even if the device's interrupt never
         * arrived. A missed interrupt therefore costs a tick of latency and
         * not a hang. The bound stays exactly as it was: a wait that can end
         * for two reasons still needs one that ends it for certain. */
        while (u->used->idx == u->last_used) {
            if (++spins > 100000000ull || g_timer_ticks - t0 > VBLK_REQ_TICKS ||
                hw_tsc() - tsc0 > HW_DEV_WAIT_TSC) {
                /* Counted, not only printed. The bound existing is half of
                 * P7's latency property; the other half is a number a gate can
                 * assert, and a serial line is not one - this project has a
                 * rule about that. */
                u->timeouts++;
                u->outstanding = 1;
                /* Leaving the lock held here would turn one timed-out request
                 * into a machine that never reads a sector again. */
                vibeos_x86_64_serial_puts(write ? "[VIRTIO] write timeout\n"
                                                : "[VIRTIO] read timeout\n");
                (void)vblk_reset(u);
                blk_unlock(u);
                return -1;
            }
            if (blk_may_halt(u, spins)) {
                __asm__ __volatile__("hlt" ::: "memory");
            } else {
                __asm__ __volatile__("pause" ::: "memory");
            }
        }
        /* Which of the two ended the wait. Counted outside the loop so that a
         * transfer the device had already finished before the first check -
         * which is most of them on a fast host - is still attributed. */
        if (u->irq_count != irq_before) {
            u->irq_completions++;
        } else {
            u->poll_completions++;
        }
    }
    {
        int rc = vblk_take_completion(u) && u->status == 0 ? 0 : -1;

        if (rc == 0 && !write) {
            __builtin_memcpy(buf, u->bounce, 512u * sectors);
        }
        (void)vb_inb(u->io_base + VIRTIO_ISR); /* ack */
        blk_unlock(u);
        return rc;
    }
}

/* Read a run of consecutive sectors in as few requests as the device allows.
 * `buf` must have room for `sectors` * 512 bytes. */
static int vblk_dev_read_many(uint32_t unit, uint64_t sector, void *buf, uint32_t sectors) {
    vblk_t *u = unit < g_units ? &g_vb[unit] : 0;
    uint8_t *out = (uint8_t *)buf;

    if (!u) {
        return -1;
    }

    while (sectors > 0u) {
        uint32_t n = (sectors > VIRTIO_BLK_MAX_SECTORS) ? VIRTIO_BLK_MAX_SECTORS : sectors;
        if (virtio_blk_rw_n(u, sector, out, n, 0) != 0) {
            return -1;
        }
        sector += n;
        out += (uint64_t)n * 512u;
        sectors -= n;
    }
    return 0;
}

/* Write a run of consecutive sectors, in as few requests as the device allows.
 *
 * The mirror of read_many above, and it exists for the same reason that one
 * did: a 2 MiB transfer done a sector at a time under a lock that masks
 * interrupts was indistinguishable from a hang, and was reported as one. There
 * was no equivalent on the write side because until I4 nothing wrote enough to
 * notice - the whole of a boot's writing was about thirty sectors.
 *
 * `buf` is const here and not in the request struct below, because the block
 * layer carries one buffer pointer for both directions. Casting it away at
 * exactly one place, with the driver's own signature saying it does not write
 * through it, is better than a union that has to be read correctly at each
 * use. */
static int vblk_dev_write_many(uint32_t unit, uint64_t sector, const void *buf,
                               uint32_t sectors) {
    vblk_t *u = unit < g_units ? &g_vb[unit] : 0;
    const uint8_t *in = (const uint8_t *)buf;

    if (!u) {
        return -1;
    }

    while (sectors > 0u) {
        uint32_t n = (sectors > VIRTIO_BLK_MAX_SECTORS) ? VIRTIO_BLK_MAX_SECTORS : sectors;
        if (virtio_blk_rw_n(u, sector, (void *)(uintptr_t)in, n, 1) != 0) {
            return -1;
        }
        sector += n;
        in += (uint64_t)n * 512u;
        sectors -= n;
    }
    return 0;
}

/* Tell the device to stop holding writes in its own volatile cache.
 *
 * VIRTIO_BLK_T_FLUSH is type 4, and unlike a read or a write it carries no
 * data: the chain is the header and the status byte, with nothing between
 * them. Building it out of virtio_blk_rw_n was not possible for that reason
 * and the duplication is deliberate rather than a shortcut - a data descriptor
 * with a length of zero is not the same request, and a device is entitled to
 * refuse it.
 *
 * `sector` is required to be zero for a flush; sending anything else is a
 * request the specification does not define. */
static int vblk_dev_barrier(uint32_t unit) {
    vblk_t *u = unit < g_units ? &g_vb[unit] : 0;
    uint16_t head;
    uint64_t spins = 0;
    uint64_t t0, tsc0;

    if (!u || !u->ready) {
        return -1;
    }
    blk_lock(u);
    if (vblk_quiesced(u) != 0) {
        blk_unlock(u);
        return -1;
    }
    /* Asked after vblk_quiesced, which may have set the device up again. */
    if (!u->has_flush) {
        blk_unlock(u);
        return 0;   /* it writes through: what completed is on the medium */
    }
    u->req.type = 4u;             /* VIRTIO_BLK_T_FLUSH */
    u->req.reserved = 0;
    u->req.sector = 0;
    u->status = 0xFF;

    u->desc[0].addr = (uint64_t)(uintptr_t)&u->req;
    u->desc[0].len = sizeof(struct virtio_blk_req);
    u->desc[0].flags = VRING_DESC_F_NEXT;
    u->desc[0].next = 1;
    u->desc[1].addr = (uint64_t)(uintptr_t)&u->status;
    u->desc[1].len = 1;
    u->desc[1].flags = VRING_DESC_F_WRITE;
    u->desc[1].next = 0;

    head = u->avail->idx % u->qsz;
    u->avail->ring[head] = 0;
    __asm__ __volatile__("sfence" ::: "memory");
    u->avail->idx++;
    __asm__ __volatile__("sfence" ::: "memory");
    vb_outw(u->io_base + VIRTIO_QUEUE_NOTIFY, 0);

    t0 = g_timer_ticks;
    tsc0 = hw_tsc();
    while (u->used->idx == u->last_used) {
        if (++spins > HW_DEV_FLUSH_TIMES * 100000000ull ||
            g_timer_ticks - t0 > HW_DEV_FLUSH_TIMES * VBLK_REQ_TICKS ||
            hw_tsc() - tsc0 > HW_DEV_FLUSH_TIMES * HW_DEV_WAIT_TSC) {
            /* Bounded like every other wait here, and counted in the same
             * place: a barrier that hung would stop the machine at exactly the
             * moment somebody was trying to make data durable. In time, for
             * the reason at VBLK_REQ_TICKS. */
            u->timeouts++;
            u->outstanding = 1;
            vibeos_x86_64_serial_puts("[VIRTIO] flush timeout\n");
            (void)vblk_reset(u);
            blk_unlock(u);
            return -1;
        }
        /* Waits rather than spins, for the reason written at the transfer
         * loop above: the ring stays the only thing that says what completed,
         * and the interrupt only says that something did. */
        if (blk_may_halt(u, spins)) {
            __asm__ __volatile__("hlt" ::: "memory");
        } else {
            __asm__ __volatile__("pause" ::: "memory");
        }
    }
    {
        int rc = vblk_take_completion(u) && u->status == 0 ? 0 : -1;

        (void)vb_inb(u->io_base + VIRTIO_ISR);
        blk_unlock(u);
        return rc;
    }
}

/* Its counters, on its own line (C7), summed over the units: the gate reads
 * the names in this order, not the line. `disks` says how many there were. */
static void vblk_dev_report(vibeos_dev_write_fn out, void *ctx) {
    vibeos_devline_t l;

    vibeos_devline_start(&l, "[VBLK] blk_irqs=");
    vibeos_devline_hex(&l, vblk_sum(0));
    vibeos_devline_str(&l, " blk_irq_completions=");
    vibeos_devline_hex(&l, vblk_sum(1));
    vibeos_devline_str(&l, " blk_poll_completions=");
    vibeos_devline_hex(&l, vblk_sum(2));
    vibeos_devline_str(&l, " timeouts=");
    vibeos_devline_hex(&l, vblk_sum(3));
    vibeos_devline_str(&l, " resets=");
    vibeos_devline_hex(&l, vblk_sum(4));
    vibeos_devline_str(&l, " disks=");
    vibeos_devline_hex(&l, g_units);
    vibeos_devline_str(&l, " flush=");
    vibeos_devline_hex(&l, vblk_sum(5));
    vibeos_devline_end(&l, out, ctx);
}

static int vblk_dev_irq_entry(void) {
    vblk_dev_irq();
    return 0;
}

/* The probe is the init, with the vector the registry assigned. */
static int vblk_dev_probe(const vibeos_dev_env_t *env) {
    g_vector = env->vector;
    return vblk_dev_init();
}

static uint32_t vblk_dev_units(void) {
    return g_units;
}

static uint64_t vblk_dev_sectors(uint32_t unit) {
    return unit < g_units ? g_vb[unit].capacity : 0ull;
}

static uint64_t vblk_dev_timeouts(uint32_t unit) {
    return unit < g_units ? g_vb[unit].timeouts : 0ull;
}

static const vibeos_block_ops_t g_vblk_dev_ops = {
    .units = vblk_dev_units,
    .read_many = vblk_dev_read_many,
    .write_many = vblk_dev_write_many,
    .barrier = vblk_dev_barrier,
    .sectors = vblk_dev_sectors,
    .timeouts = vblk_dev_timeouts,
};

/* A PCI device: its interrupt is the line it routes to env->vector, so no
 * legacy line is declared. */
static const vibeos_device_t g_vblk_dev_device = {
    .name = "virtio-blk",
    .cls = VIBEOS_DEV_BLOCK,
    .isa_irq = VIBEOS_DEVICE_NO_IRQ,
    .probe = vblk_dev_probe,
    .irq = vblk_dev_irq_entry,
    .selftest = 0,
    .report = vblk_dev_report,
    .ops = &g_vblk_dev_ops,
};
VIBEOS_DEVICE(g_vblk_dev_device);
