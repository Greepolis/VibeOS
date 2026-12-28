/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Which block driver the filesystem talks to.
 *
 * fat.c used to call vibeos_x86_64_virtio_blk_read by name, from nine places.
 * That was honest while virtio was the only driver, and it is exactly why the
 * VM images shipped for months without anyone noticing they could not read
 * their own disk: QEMU offers virtio-blk, VirtualBox and VMware offer AHCI,
 * and the bootloader hid the difference because UEFI does the reading up to
 * ExitBootServices. After that the kernel had no disk at all - not a failure,
 * an absence, which is quieter.
 *
 * So the filesystem asks for "the disk" and this decides which one that is.
 * A driver that came up binds itself; which of the bound ones is the *boot*
 * disk is settled afterwards by trying to mount each, because bind order
 * cannot tell a boot volume from a blank medium and once got it wrong for
 * days. See blk_boot below.
 */

/* ---- and, since I1, an adapter onto the real block layer -------------------
 *
 * Everything above still calls vibeos_x86_64_blk_read; underneath, that is now
 * a request through kernel/io/blkdev.c, which bounds-checks it, compares what
 * came back against what was asked for, and gives a failure a reason.
 *
 * An adapter rather than a rewrite of the callers, deliberately. fat.c is how
 * this machine boots, and changing the layer beneath it and its own call sites
 * in one step would mean a failure could be attributed to either. The callers
 * move later; this makes the new layer load-bearing today, on every boot, with
 * nothing above it changed.
 */

#include <stdint.h>

#include "vibeos/arch_x86_64.h"
#include "vibeos/blkdev.h"
#include "vibeos/device.h"
#include "arch_hw_internal.h"   /* hw_in_irq */

/* ---- and, since I5b, more than one of them ---------------------------------
 *
 * This adapter used to hold one set of function pointers and refuse the second
 * driver outright: "first one to come up owns the disk". That was right while
 * a machine had exactly one disk, and it is the reason I5's filesystem images
 * had to be reached through a loop device rather than attached as real
 * hardware - and it is a hard blocker for I5b, whose whole premise is a log on
 * a medium that survives the machine.
 *
 * Each bind is now its own adapter with its own pointers, and its own device
 * number from the block layer, which was always multi-device underneath.
 *
 * The sentence that used to end this comment - "the first to bind still owns
 * that, because it is the one the machine booted from" - is the defect this
 * file now carries a long note about. It was true with one disk and this change
 * is what made it false, in the same commit, unread.
 */
#define BLK_MAX_ADAPTERS 8u

/* One disk: its driver's operations and which of the driver's disks it is
 * (F3 step 4 - a driver used to be exactly one disk). */
typedef struct {
    const vibeos_block_ops_t *ops;
    uint32_t unit;
    const char *name;
    int device;
} blk_adapter_t;

static uint64_t adapt_timeouts(const blk_adapter_t *a) {
    return a->ops->timeouts ? a->ops->timeouts(a->unit) : 0ull;
}

/* quota: none - the machine's own hardware; no program adds one. */
static blk_adapter_t g_adapters[BLK_MAX_ADAPTERS];
static uint32_t g_adapter_count;

/* The old three functions, behind the one entry point the layer expects.
 *
 * read_many is preferred when it exists: the multi-sector path is what turned
 * a 2 MiB FAT read from something indistinguishable from a hang into an
 * ordinary read, and falling back to one sector at a time here would undo
 * that quietly. */
/* Did the bound fire during this request?
 *
 * Sampled around the call rather than returned through it, because the driver
 * entry points are int-returning and threading a reason through three of them
 * in two drivers would be a wider change than the fact deserves. The counter
 * only grows, so a move across the call means a bound fired.
 *
 * Under concurrency another core's timeout could be attributed to this
 * request. That is accepted and worth stating: the counter the gate asserts is
 * the driver's own and is exact, and mislabelling *which* request timed out
 * matters far less than the alternative, which was not knowing that anything
 * had. */
/* A power cut, on purpose (docs/filesystems/hierarchy/f3.md step 5).
 *
 * Armed on one disk with a count; the write that would be that disk's n-th
 * from the arming never reaches it, and from then on no write reaches any
 * disk - the log disk's included, as a machine that lost power writes
 * nothing anywhere. The writer that hit the cut, and every one after it,
 * waits here for ever: the machine goes on running in memory until the gate,
 * which waits for the line below, kills QEMU. What the disks hold then is
 * exactly what a cut after that many writes leaves, block cache, journal
 * and virtqueue included - which the host model's torture, cutting only the
 * driver's own writes, cannot say.
 *
 * Written straight to the serial line rather than logged: the kernel log is
 * also written to a disk, and that write would wait here before it printed. */
static volatile uint32_t g_cut_adapter = 0xFFFFFFFFu;
static volatile uint32_t g_cut_left;
static volatile uint32_t g_cut_counted;
static volatile uint32_t g_cut_done;

static void blk_cut_wait(void) {
    for (;;) {
        __asm__ __volatile__("pause" ::: "memory");
    }
}

static void blk_cut_point(const blk_adapter_t *a) {
    uint32_t n;

    if (__atomic_load_n(&g_cut_done, __ATOMIC_ACQUIRE)) {
        blk_cut_wait();
    }
    if (__atomic_load_n(&g_cut_adapter, __ATOMIC_ACQUIRE) != (uint32_t)(a - g_adapters)) {
        return;
    }
    n = __atomic_add_fetch(&g_cut_counted, 1u, __ATOMIC_ACQ_REL);
    if (g_cut_left != 0u && n >= g_cut_left) {
        if (__atomic_exchange_n(&g_cut_done, 1u, __ATOMIC_ACQ_REL) == 0u) {
            vibeos_x86_64_serial_lock();
            vibeos_x86_64_serial_puts("[CUT] power cut before write=0x");
            vibeos_x86_64_serial_print_hex(n);
            vibeos_x86_64_serial_puts(" of the armed disk; no write reaches a disk from here\n");
            vibeos_x86_64_serial_unlock();
        }
        blk_cut_wait();
    }
}

/* Arm the cut on adapter `adapter` at its n-th write from now; 0 counts
 * without cutting. Returns how many writes the arming before this one saw. */
uint32_t vibeos_x86_64_blk_cut(uint32_t adapter, uint32_t n) {
    uint32_t seen = __atomic_exchange_n(&g_cut_counted, 0u, __ATOMIC_ACQ_REL);

    g_cut_left = n;
    __atomic_store_n(&g_cut_adapter, adapter < g_adapter_count ? adapter : 0xFFFFFFFFu, __ATOMIC_RELEASE);
    return seen;
}

static int adapt_submit(void *ctx, vibeos_blk_request_t *req) {
    blk_adapter_t *a = (blk_adapter_t *)ctx;
    uint64_t timeouts_before;
    int rc;

    if (a == 0) {
        req->result = VIBEOS_BLK_NO_DEVICE;
        return -1;
    }
    if (req->write) {
        blk_cut_point(a);
    }
    timeouts_before = adapt_timeouts(a);
    /* A run in one call each way: done a sector at a time under a lock that
     * masks interrupts, a 2 MiB read was indistinguishable from a hang. */
    if (req->write) {
        if (!a->ops->write_many) {
            req->result = VIBEOS_BLK_NO_DEVICE;
            return -1;
        }
        rc = a->ops->write_many(a->unit, req->lba, req->buf, req->sectors);
    } else {
        rc = a->ops->read_many(a->unit, req->lba, req->buf, req->sectors);
    }
    if (rc != 0) {
        req->sectors_done = 0;
        if (adapt_timeouts(a) != timeouts_before) {
            req->result = VIBEOS_BLK_TIMEOUT;
        }
        return -1;
    }
    req->sectors_done = req->sectors;
    return 0;
}

static int adapt_barrier(void *ctx) {
    blk_adapter_t *a = (blk_adapter_t *)ctx;

    if (a && __atomic_load_n(&g_cut_done, __ATOMIC_ACQUIRE)) {
        blk_cut_wait();   /* a flush after the cut makes nothing durable */
    }
    return (a && a->ops->barrier) ? a->ops->barrier(a->unit) : -1;
}

void vibeos_x86_64_blk_bind(const char *name, const void *ops_v, uint32_t unit,
                            uint64_t sectors) {
    const vibeos_block_ops_t *ops = (const vibeos_block_ops_t *)ops_v;
    vibeos_blk_driver_t drv;
    blk_adapter_t *a;
    uint32_t dev = 0;

    /* A driver that cannot read is not a disk. Refused here rather than
     * registered and discovered later, because the layer answers a null read
     * with NO_DEVICE and that message names the wrong culprit. */
    if (ops == 0 || ops->read_many == 0) {
        return;
    }
    if (g_adapter_count >= BLK_MAX_ADAPTERS) {
        return;
    }
    a = &g_adapters[g_adapter_count];
    a->ops = ops;
    a->unit = unit;
    a->name = name;
    a->device = -1;

    /* A device that would not say how big it is does not get registered, and
     * the machine says so rather than reading past the end of it later. This
     * is the check that made AHCI learn to issue IDENTIFY: it had never asked,
     * so every AHCI read was unbounded. */
    drv.name = name;
    drv.sector_bytes = 512u;
    drv.sectors = sectors;
    drv.submit = adapt_submit;
    /* Registered only when the driver actually has one. A null here is
     * answered with a refusal by the layer, which is the honest answer for a
     * device that cannot order its own writes. */
    drv.barrier = ops->barrier ? adapt_barrier : 0;
    drv.ctx = a;
    vibeos_blk_set_in_interrupt(hw_in_irq);
    if (vibeos_blk_register(&drv, &dev) == 0) {
        a->device = (int)dev;
        g_adapter_count++;   /* published last: the entry is complete first */
    }
}

/* Which adapter is "the disk".
 *
 * It used to be adapter 0, on the reasoning that the first driver to come up is
 * the one the machine booted from. That was true for exactly as long as there
 * was one disk. I5b put the kernel log on a second one, deliberately on the
 * *other* controller, and the assumption inverted without anybody re-reading
 * it: with the ESP on AHCI and the log on virtio-blk, adapter 0 is a blank
 * 4 MiB file with no filesystem on it.
 *
 * What that looked like from outside is worth recording, because none of it
 * points here. The mount read sector 0, found no 0xAA55, and returned -1; every
 * exec for the rest of the boot was `reason=not-found`; every task exited 127;
 * and the whole boot did `reads=1 sectors_read=1`. Every MUSTBEZERO counter in
 * the block layer read zero, correctly - the read *succeeded*. It simply was
 * not a filesystem. A machine that reads the wrong disk perfectly has nothing
 * to report.
 *
 * So the boot disk is now the one that carries a mountable boot volume, found
 * by trying to mount each in turn (vibeos_x86_64_blk_set_boot below). Probe
 * order decides nothing. */
static uint32_t g_boot;

/* How many adapters were tried and rejected before one mounted. Zero on every
 * machine whose first disk is the boot disk, which is most of them - so it is
 * not a MUSTBEZERO. It is the number that says the selection happened at all:
 * with the old behaviour it cannot be anything but zero, which is what the
 * sabotage case checks. */
static uint64_t g_boot_rejected;

static blk_adapter_t *blk_boot(void) {
    return (g_boot < g_adapter_count) ? &g_adapters[g_boot] : 0;
}

/* Point the no-argument read/write path at adapter `n` so a caller can try to
 * mount it. Returns 0 if `n` exists.
 *
 * Deliberately not "pick the boot disk for me": the block layer cannot tell a
 * boot volume from a blank medium, and a layer guessing at something it cannot
 * check is how the previous version of this got it wrong. The filesystem does
 * know, so the filesystem chooses and this records the answer. */
int vibeos_x86_64_blk_set_boot(uint32_t n) {
    if (n >= g_adapter_count) {
        return -1;
    }
    if (n != g_boot) {
        g_boot_rejected++;
    }
    g_boot = n;
    return 0;
}

/* Which adapter the boot volume is on. Callers that need "some disk that is
 * not the one we are running from" ask this rather than assuming 0, which is
 * the assumption this file exists to have stopped making. */
uint32_t vibeos_x86_64_blk_boot_adapter(void) {
    return g_boot;
}

uint64_t vibeos_x86_64_blk_boot_rejected(void) {
    return g_boot_rejected;
}

/* Every disk's, not the boot disk's alone: the gate asserts this is zero, and
 * a second disk that timed out was not in it (M-295). */
uint64_t vibeos_x86_64_blk_timeouts(void) {
    uint64_t total = 0;
    uint32_t i;

    for (i = 0; i < g_adapter_count; i++) {
        total += adapt_timeouts(&g_adapters[i]);
    }
    return total;
}

/* How many disks came up, for a boot that wants to say so. */
uint32_t vibeos_x86_64_blk_adapter_count(void) {
    return g_adapter_count;
}

/* The block-layer device number of the nth disk that bound, or -1. */
int vibeos_x86_64_blk_adapter_device(uint32_t n) {
    return (n < g_adapter_count) ? g_adapters[n].device : -1;
}

const char *vibeos_x86_64_blk_adapter_name(uint32_t n) {
    return (n < g_adapter_count) ? g_adapters[n].name : "none";
}

int vibeos_x86_64_blk_device(void) {
    blk_adapter_t *a = blk_boot();
    return a ? a->device : -1;
}

const char *vibeos_x86_64_blk_name(void) {
    blk_adapter_t *a = blk_boot();
    return a ? a->name : "none";
}

int vibeos_x86_64_blk_present(void) {
    return g_adapter_count > 0u;
}

/* The three the filesystem still calls, routed through the layer.
 *
 * They keep returning a bare int because their callers do - fat.c has nine
 * call sites and moving them is its own change. What they gain is everything
 * underneath: a bounds check against the device's real size, a short transfer
 * caught rather than believed, a reason recorded, and a counter moved. The
 * reason is not thrown away, it is simply not asked for here yet. */
int vibeos_x86_64_blk_read(uint64_t lba, void *buf) {
    int dev = vibeos_x86_64_blk_device();

    if (dev < 0) {
        return -1;
    }
    return vibeos_blk_read((uint32_t)dev, lba, 1u, buf);
}

int vibeos_x86_64_blk_read_many(uint64_t lba, void *buf, uint32_t sectors) {
    int dev = vibeos_x86_64_blk_device();

    if (dev < 0) {
        return -1;
    }
    return vibeos_blk_read((uint32_t)dev, lba, sectors, buf);
}

int vibeos_x86_64_blk_write_many(uint64_t lba, const void *buf, uint32_t sectors) {
    int dev = vibeos_x86_64_blk_device();

    if (dev < 0) {
        return -1;
    }
    return vibeos_blk_write((uint32_t)dev, lba, sectors, buf);
}

int vibeos_x86_64_blk_flush(void) {
    int dev = vibeos_x86_64_blk_device();

    return dev < 0 ? -1 : vibeos_blk_barrier((uint32_t)dev);
}

int vibeos_x86_64_blk_write(uint64_t lba, const void *buf) {
    int dev = vibeos_x86_64_blk_device();

    if (dev < 0) {
        return -1;
    }
    return vibeos_blk_write((uint32_t)dev, lba, 1u, buf);
}
