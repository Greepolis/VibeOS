/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Legacy virtio-net over PCI: the machine's network interface (image-only).
 *
 * QEMU attaches `-device virtio-net-pci` as a transitional device
 * (0x1AF4:0x1000) with the legacy I/O register interface at BAR0. Two
 * virtqueues carry frames: queue 0 receive, queue 1 transmit. Every buffer
 * lives in identity-mapped memory so the device's DMA addresses are the same
 * addresses the kernel uses.
 *
 * Receive is polled rather than interrupt-driven: the stack is pumped from the
 * timer tick, which keeps the driver free of any interaction with the scheduler
 * locks and makes its behaviour identical on every core.
 */

#include <stdint.h>

#include "vibeos/arch_x86_64.h"
#include "vibeos/device.h"
#include "arch_hw_internal.h"   /* hw_pci_count, hw_pci_at (#163) */

/* ---- port I/O ------------------------------------------------------------ */

static inline void vn_outb(uint16_t p, uint8_t v)  { __asm__ __volatile__("outb %0,%1"::"a"(v),"Nd"(p)); }
static inline void vn_outw(uint16_t p, uint16_t v) { __asm__ __volatile__("outw %0,%1"::"a"(v),"Nd"(p)); }
static inline void vn_outl(uint16_t p, uint32_t v) { __asm__ __volatile__("outl %0,%1"::"a"(v),"Nd"(p)); }
static inline uint8_t  vn_inb(uint16_t p) { uint8_t v;  __asm__ __volatile__("inb %1,%0":"=a"(v):"Nd"(p)); return v; }
static inline uint16_t vn_inw(uint16_t p) { uint16_t v; __asm__ __volatile__("inw %1,%0":"=a"(v):"Nd"(p)); return v; }
static inline uint32_t vn_inl(uint16_t p) { uint32_t v; __asm__ __volatile__("inl %1,%0":"=a"(v):"Nd"(p)); return v; }


static uint32_t vn_pci_read32(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t off) {
    return hw_pci_cfg_read(bus, dev, fn, off);   /* one lock for 0xCF8 (M-205) */
}

static void vn_pci_write32(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t off, uint32_t val) {
    hw_pci_cfg_write(bus, dev, fn, off, val);
}

/* ---- legacy virtio registers --------------------------------------------- */

#define VIRTIO_HOST_FEATURES 0x00u
#define VIRTIO_GUEST_FEATURES 0x04u
#define VIRTIO_QUEUE_PFN 0x08u
#define VIRTIO_QUEUE_SIZE 0x0Cu
#define VIRTIO_QUEUE_SELECT 0x0Eu
#define VIRTIO_QUEUE_NOTIFY 0x10u
#define VIRTIO_STATUS 0x12u
#define VIRTIO_ISR 0x13u
#define VIRTIO_NET_CFG_MAC 0x14u    /* device config: 6 MAC bytes */

#define VIRTIO_STATUS_ACK 1u
#define VIRTIO_STATUS_DRIVER 2u
#define VIRTIO_STATUS_DRIVER_OK 4u

#define VIRTIO_NET_F_MAC (1u << 5)

#define VRING_DESC_F_NEXT 1u
#define VRING_DESC_F_WRITE 2u

struct vq_desc {
    uint64_t addr;
    uint32_t len;
    uint16_t flags;
    uint16_t next;
} __attribute__((packed));

struct vq_avail {
    uint16_t flags;
    uint16_t idx;
    uint16_t ring[];
} __attribute__((packed));

struct vq_used_elem {
    uint32_t id;
    uint32_t len;
} __attribute__((packed));

struct vq_used {
    uint16_t flags;
    uint16_t idx;
    struct vq_used_elem ring[];
} __attribute__((packed));

typedef struct {
    struct vq_desc *desc;
    struct vq_avail *avail;
    struct vq_used *used;
    uint16_t size;
    uint16_t last_used;
} vnet_queue_t;

/* virtio-net prepends a header to every frame; 10 bytes without merged rx
 * buffers, which we do not negotiate. */
#define VNET_HDR 10u
#define VNET_RX_BUFS 16u
#define VNET_BUF 2048u

/* A legacy queue's size is the device's to choose and the driver's to accept.
 * QEMU says 256 and VirtualBox says more, so a driver that stopped at 256 had
 * no network there. 1024 entries need 28,678 bytes: 16 KB of descriptors, the
 * available ring, and the used ring on the next page. */
#define VNET_QUEUE_MAX 1024u
static uint8_t g_rxq_mem[32768] __attribute__((aligned(4096)));
static uint8_t g_txq_mem[32768] __attribute__((aligned(4096)));
static uint8_t g_rx_buf[VNET_RX_BUFS][VNET_BUF] __attribute__((aligned(16)));
/* Frames the device may still be reading, one descriptor and one buffer each. */
#define VNET_TX_BUFS 16u
static uint8_t g_tx_buf[VNET_TX_BUFS][VNET_BUF] __attribute__((aligned(16)));

static vnet_queue_t g_rx;
static vnet_queue_t g_tx;
static uint16_t g_net_io;
static uint8_t g_mac[6];
static int g_net_ready;
static uint64_t g_tx_frames;
static uint64_t g_rx_frames;

static uint64_t vn_align_up(uint64_t v, uint64_t a) { return (v + a - 1u) & ~(a - 1u); }

static uint16_t virtio_net_find(void) {
    uint32_t k;
    /* Through the machine's table, read once (#163), not a scan of its own. */
    for (k = 0; k < hw_pci_count(); k++) {
        {
            const hw_pci_fn_t *pf = hw_pci_at(k);
            uint8_t bus = pf->bus, dev = pf->dev;
            uint32_t id = pf->id;
            uint32_t bar0, cmd;
            if (pf->fn != 0u) {
                continue;   /* function 0, as the scan this replaces looked */
            }
            if ((id & 0xFFFFu) != 0x1AF4u || (id >> 16) != 0x1000u) {
                continue;   /* transitional virtio-net only */
            }
            cmd = vn_pci_read32((uint8_t)bus, (uint8_t)dev, 0, 0x04);
            /* I/O + DMA, and INTx *off* (bit 10). This driver polls and has no
             * interrupt handler, but the command register came back from UEFI
             * with the line enabled - and on QEMU it is line 11, the same one
             * virtio-blk routes and handles. Every received frame then raised
             * a level-triggered interrupt that only a transmit ever cleared,
             * delivered to a handler that acknowledges a different device.
             * AHCI and virtio-blk both had to learn about bit 10 already; this
             * is the third driver, in the same shape. */
            vn_pci_write32((uint8_t)bus, (uint8_t)dev, 0, 0x04,
                           (cmd | 0x5u) | 0x400u);
            vibeos_x86_64_serial_lock();
            vibeos_x86_64_serial_puts("[VNET] irq line=0x");
            vibeos_x86_64_serial_print_hex((uint64_t)(vn_pci_read32((uint8_t)bus, (uint8_t)dev, 0, 0x3Cu) & 0xFFu));
            vibeos_x86_64_serial_puts(" intx=off\n");
            vibeos_x86_64_serial_unlock();
            bar0 = vn_pci_read32((uint8_t)bus, (uint8_t)dev, 0, 0x10);
            if ((bar0 & 1u) == 0u) {
                continue;
            }
            return (uint16_t)(bar0 & 0xFFFCu);
        }
    }
    return 0;
}

/* Lay a virtqueue out inside `mem` and hand its page frame to the device. */
static int vnet_queue_setup(vnet_queue_t *q, uint8_t *mem, uint32_t mem_len, uint16_t index) {
    uint64_t avail_off, used_off;
    uint32_t i;

    vn_outw(g_net_io + VIRTIO_QUEUE_SELECT, index);
    q->size = vn_inw(g_net_io + VIRTIO_QUEUE_SIZE);
    if (q->size == 0u || q->size > VNET_QUEUE_MAX) {
        vibeos_x86_64_serial_lock();
        vibeos_x86_64_serial_puts("[VNET] unsupported queue size=0x");
        vibeos_x86_64_serial_print_hex(q->size);
        vibeos_x86_64_serial_puts("\n");
        vibeos_x86_64_serial_unlock();
        return -1;
    }
    for (i = 0; i < mem_len; i++) {
        mem[i] = 0;
    }
    avail_off = (uint64_t)q->size * sizeof(struct vq_desc);
    used_off = vn_align_up(avail_off + 6u + 2u * q->size, 4096u);
    if (used_off + 6u + 8u * q->size > mem_len) {
        return -1;
    }
    q->desc = (struct vq_desc *)(void *)mem;
    q->avail = (struct vq_avail *)(void *)(mem + avail_off);
    q->used = (struct vq_used *)(void *)(mem + used_off);
    q->last_used = 0;
    vn_outl(g_net_io + VIRTIO_QUEUE_PFN, (uint32_t)((uint64_t)(uintptr_t)mem >> 12));
    return 0;
}

/* Publish one receive buffer to the device. */
static void vnet_rx_publish(uint16_t i) {
    uint16_t slot;
    g_rx.desc[i].addr = (uint64_t)(uintptr_t)g_rx_buf[i];
    g_rx.desc[i].len = VNET_BUF;
    g_rx.desc[i].flags = VRING_DESC_F_WRITE;
    g_rx.desc[i].next = 0;
    slot = (uint16_t)(g_rx.avail->idx % g_rx.size);
    g_rx.avail->ring[slot] = i;
    __asm__ __volatile__("sfence" ::: "memory");
    g_rx.avail->idx++;
}

static int vnet_init(void) {
    uint32_t host_features, guest_features;
    uint16_t i;

    g_net_io = virtio_net_find();
    if (g_net_io == 0u) {
        vibeos_x86_64_serial_puts("[VNET] no virtio-net device found\n");
        return -1;
    }

    vn_outb(g_net_io + VIRTIO_STATUS, 0);
    vn_outb(g_net_io + VIRTIO_STATUS, VIRTIO_STATUS_ACK);
    vn_outb(g_net_io + VIRTIO_STATUS, VIRTIO_STATUS_ACK | VIRTIO_STATUS_DRIVER);

    /* Accept only the MAC feature: everything else (checksum offload, merged
     * receive buffers, GSO) would change the header or the buffer contract. */
    host_features = vn_inl(g_net_io + VIRTIO_HOST_FEATURES);
    guest_features = host_features & VIRTIO_NET_F_MAC;
    vn_outl(g_net_io + VIRTIO_GUEST_FEATURES, guest_features);

    if (guest_features & VIRTIO_NET_F_MAC) {
        for (i = 0; i < 6u; i++) {
            g_mac[i] = vn_inb((uint16_t)(g_net_io + VIRTIO_NET_CFG_MAC + i));
        }
    } else {
        /* Locally administered fallback address. */
        g_mac[0] = 0x52; g_mac[1] = 0x54; g_mac[2] = 0x00;
        g_mac[3] = 0x12; g_mac[4] = 0x34; g_mac[5] = 0x56;
    }

    if (vnet_queue_setup(&g_rx, g_rxq_mem, (uint32_t)sizeof(g_rxq_mem), 0) != 0 ||
        vnet_queue_setup(&g_tx, g_txq_mem, (uint32_t)sizeof(g_txq_mem), 1) != 0) {
        vibeos_x86_64_serial_puts("[VNET] virtqueue setup failed\n");
        return -1;
    }

    for (i = 0; i < VNET_RX_BUFS && i < g_rx.size; i++) {
        vnet_rx_publish(i);
    }
    __asm__ __volatile__("sfence" ::: "memory");
    vn_outw(g_net_io + VIRTIO_QUEUE_NOTIFY, 0);

    vn_outb(g_net_io + VIRTIO_STATUS,
            VIRTIO_STATUS_ACK | VIRTIO_STATUS_DRIVER | VIRTIO_STATUS_DRIVER_OK);
    g_net_ready = 1;

    vibeos_x86_64_serial_lock();
    vibeos_x86_64_serial_puts("[VNET] virtio-net ready io=0x");
    vibeos_x86_64_serial_print_hex(g_net_io);
    vibeos_x86_64_serial_puts(" mac=");
    for (i = 0; i < 6u; i++) {
        vibeos_x86_64_serial_print_hex(g_mac[i]);
        if (i < 5u) {
            vibeos_x86_64_serial_puts(":");
        }
    }
    vibeos_x86_64_serial_puts("\n");
    vibeos_x86_64_serial_unlock();
    return 0;
}

static const uint8_t *vnet_mac(void) {
    return g_mac;
}

/* One virtqueue - and, for a long time, one descriptor, one buffer and no lock.
 *
 * The same defect virtio-blk had, in the same shape, never applied here. Every
 * transmit used one buffer, g_tx.desc[0] and g_tx.last_used, and published with a
 * plain `g_tx.avail->idx++` on a 16-bit field. Two cores sending at once do not
 * race over a window, they overwrite each other: one core's frame lands in the
 * other's descriptor, the available index skips or repeats, and whichever core
 * reads the used index first leaves the other spinning on a completion that has
 * already been consumed.
 *
 * That last part is what a wedge looks like from outside. The report put CPU#0
 * inside the loop below with three other cores alive, and QEMU said it out loud
 * on its own stderr: "Guest says index 65535 is available" - which is exactly
 * what a lost increment on a uint16_t produces.
 *
 * Interrupts stay on, as in the block driver: nothing in an interrupt handler
 * transmits, so this lock can never be wanted from one. */
static volatile int g_tx_lock;

/* Transmits that gave up waiting. Zero on a healthy boot, and the difference
 * between a slow network and a wedged machine now that one is tellable from
 * the other. */
/* Asserted zero by the boot gate since P7's latency property, from this
 * driver's own report line now (C7) rather than through kmain.
 *
 * It was incremented and read by nobody for as long as it existed, which is
 * the defect this project produces most often - a number written and never
 * read. Transmit is reachable from a syscall (a socket write), so the bound
 * being asserted is exactly what the property asks for. */
static uint64_t g_tx_timeouts;
static uint64_t g_tx_full;       /* frames refused with every buffer in flight */
static uint32_t g_tx_refused;    /* of those, since the last one taken */

static void tx_lock(void) {
    while (__sync_lock_test_and_set(&g_tx_lock, 1)) {
        while (g_tx_lock) {
            __asm__ __volatile__("pause" ::: "memory");
        }
    }
}

static void tx_unlock(void) {
    __sync_lock_release(&g_tx_lock);
}

/* A buffer is the device's from the notify until its completion is taken, and
 * nobody writes it meanwhile: a later frame written over one still being read
 * could go out as the earlier one, or a mixture (issue #177). */
static uint8_t g_tx_busy[VNET_TX_BUFS];

/* Take the completions there are. Never more than are in flight, and only of
 * buffers that are: an index further ahead, or a name that was not sent, is a
 * device to stop believing (issue #186). 0, or -1 for such a device. Under the
 * transmit lock. */
static int tx_reap(void) {
    uint32_t in_flight = 0, i;
    int bad = 0;

    for (i = 0; i < VNET_TX_BUFS; i++) {
        in_flight += g_tx_busy[i];
    }
    if ((uint16_t)(g_tx.used->idx - g_tx.last_used) > in_flight) {
        g_tx.last_used = g_tx.used->idx;
        return -1;
    }
    while (g_tx.last_used != g_tx.used->idx) {
        uint32_t id;

        __asm__ __volatile__("lfence" ::: "memory");   /* the element after the index */
        id = g_tx.used->ring[g_tx.last_used % g_tx.size].id;
        g_tx.last_used++;
        if (id < VNET_TX_BUFS && g_tx_busy[id]) {
            g_tx_busy[id] = 0;
        } else {
            bad = -1;
        }
    }
    return bad;
}

static int tx_free_buf(void) {
    uint32_t i;

    for (i = 0; i < VNET_TX_BUFS && i < g_tx.size; i++) {
        if (!g_tx_busy[i]) {
            return (int)i;
        }
    }
    return -1;
}

/* Hand one Ethernet frame to the device, and do not wait for it (M-281).
 *
 * Nor for a buffer, when all sixteen are the device's (#121): the caller holds
 * the network's lock, and a wait here of up to twenty million pauses was a wait
 * for every core that wanted the network. The frame is refused with -1, which is
 * the stack's EAGAIN: a datagram's sender waits without the lock and asks again,
 * and TCP sends when an acknowledgement or its timer comes. */
static int vnet_send(const void *frame, uint32_t len) {
    uint16_t slot;
    uint32_t i;
    int b, bad;

    if (!g_net_ready || !frame || len == 0u || len + VNET_HDR > VNET_BUF) {
        return -2;   /* the stack's EINVAL: asking again would not help */
    }
    tx_lock();
    bad = tx_reap();
    b = tx_free_buf();
    if (b < 0) {
        /* A blocked sender asks once a tick: two hundred refusals with not one
         * buffer given back between them is a device that has stopped. */
        int stuck = ++g_tx_refused == 200u;

        g_tx_full++;
        if (stuck) {
            g_tx_timeouts++;
        }
        tx_unlock();
        if (stuck) {
            vibeos_x86_64_serial_puts("[VNET] transmit timeout\n");
        }
        return -1;
    }
    g_tx_refused = 0;
    for (i = 0; i < VNET_HDR; i++) {
        g_tx_buf[b][i] = 0;                 /* no offload flags, no GSO */
    }
    for (i = 0; i < len; i++) {
        g_tx_buf[b][VNET_HDR + i] = ((const uint8_t *)frame)[i];
    }
    g_tx.desc[b].addr = (uint64_t)(uintptr_t)g_tx_buf[b];
    g_tx.desc[b].len = VNET_HDR + len;
    g_tx.desc[b].flags = 0;              /* device-readable */
    g_tx.desc[b].next = 0;
    g_tx_busy[b] = 1;

    slot = (uint16_t)(g_tx.avail->idx % g_tx.size);
    g_tx.avail->ring[slot] = (uint16_t)b;
    __asm__ __volatile__("sfence" ::: "memory");
    g_tx.avail->idx++;
    __asm__ __volatile__("sfence" ::: "memory");
    vn_outw(g_net_io + VIRTIO_QUEUE_NOTIFY, 1);
    g_tx_frames++;
    tx_unlock();
    if (bad != 0) {
        vibeos_x86_64_serial_puts("[VNET] transmit completion for no frame in flight\n");
    }
    return 0;
}

/* Pull one received frame, if any. Returns its length, 0 when the queue is
 * empty. The virtio-net header is stripped. */
static int vnet_recv(void *out, uint32_t cap) {
    struct vq_used_elem *e;
    uint16_t slot, id;
    uint32_t len, i;

    if (!g_net_ready || !out) {
        return 0;
    }
    if (g_rx.used->idx == g_rx.last_used) {
        return 0;
    }
    /* No more can be waiting than were published. An index further ahead is
     * not frames, it is a device to stop believing: the timer's pump would
     * have walked up to 65535 elements of it (issue #186). Dropped whole. */
    if ((uint16_t)(g_rx.used->idx - g_rx.last_used) >
        (g_rx.size < VNET_RX_BUFS ? g_rx.size : VNET_RX_BUFS)) {
        g_rx.last_used = g_rx.used->idx;
        vibeos_x86_64_serial_puts("[VNET] receive ring ran past what was published\n");
        return 0;
    }
    slot = (uint16_t)(g_rx.last_used % g_rx.size);
    e = &g_rx.used->ring[slot];
    /* Judged as the device wrote it, 32 bits, and against both the buffers
     * and the queue: 0x10000 narrowed first aliased buffer 0, and an id under
     * VNET_RX_BUFS but past a short queue republished a descriptor outside
     * its table. Such an id is not handed back. */
    if (e->id >= VNET_RX_BUFS || e->id >= g_rx.size) {
        g_rx.last_used++;
        return 0;
    }
    id = (uint16_t)e->id;
    len = e->len;
    g_rx.last_used++;

    if (len <= VNET_HDR) {
        len = 0;
    } else {
        len -= VNET_HDR;
        /* The device's length is the device's claim: never past the buffer
         * it was given, whatever the caller's capacity (M-185). */
        if (len > VNET_BUF - VNET_HDR) {
            len = VNET_BUF - VNET_HDR;
        }
        if (len > cap) {
            len = cap;
        }
        for (i = 0; i < len; i++) {
            ((uint8_t *)out)[i] = g_rx_buf[id][VNET_HDR + i];
        }
        g_rx_frames++;
    }

    /* Hand the buffer straight back to the device. */
    vnet_rx_publish(id);
    __asm__ __volatile__("sfence" ::: "memory");
    vn_outw(g_net_io + VIRTIO_QUEUE_NOTIFY, 0);
    return (int)len;
}

/* The frame counts had been kept since the driver was written and read by
 * nobody - an accessor existed, arch_hw.c declared it, and nothing called it. On
 * the driver's own line now, beside the must-be-zero the gate reads. Printed
 * whether or not the device answered its probe: a missing line is a failure the
 * gate names, and a machine without the device reports zeros. */
static void vnet_report(vibeos_dev_write_fn out, void *ctx) {
    vibeos_devline_t l;

    vibeos_devline_start(&l, "[VNET] frames_tx=");
    vibeos_devline_hex(&l, g_tx_frames);
    vibeos_devline_str(&l, " frames_rx=");
    vibeos_devline_hex(&l, g_rx_frames);
    vibeos_devline_str(&l, " net_tx_timeouts=");
    vibeos_devline_hex(&l, g_tx_timeouts);
    vibeos_devline_str(&l, " tx_full=");
    vibeos_devline_hex(&l, g_tx_full);
    vibeos_devline_end(&l, out, ctx);
}

/* The probe is the init: find the device on PCI, set the queues up. Polled, so
 * no interrupt line - the stack is pumped from the timer. */
static int vnet_probe(const vibeos_dev_env_t *env) {
    (void)env;
    return vnet_init();
}

static const vibeos_net_ops_t g_vnet_ops = {
    .mac = vnet_mac,
    .send = vnet_send,
    .recv = vnet_recv,
};

static const vibeos_device_t g_vnet_device = {
    .name = "virtio-net",
    .cls = VIBEOS_DEV_NET,
    .isa_irq = VIBEOS_DEVICE_NO_IRQ,
    .probe = vnet_probe,
    .irq = 0,
    .selftest = 0,
    .report = vnet_report,
    .ops = &g_vnet_ops,
};
VIBEOS_DEVICE(g_vnet_device);
