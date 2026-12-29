/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Block devices (docs/filesystems/hierarchy/f3.md step 4): what a node of type
 * S_IFBLK opens as - a whole disk, by its number, read and written at any byte
 * offset.
 *
 * Why it exists: a machine with no build host repairs its own volume with
 * e2fsck, and e2fsck opens the disk under the volume. Until this, no program
 * here could see a disk at all - storage was a mounted filesystem or nothing.
 *
 * The disk moves in sectors and a program in bytes, so a run that does not
 * start or end on a sector is read whole and the part asked for copied; a write
 * there reads the sector, changes the part and writes it back. Two writers
 * changing different bytes of one sector at the same moment could each write
 * back the other's old bytes. Linux keeps a block device's pages in a cache
 * under a lock for that reason; this keeps nothing, and the one writer it is
 * for - e2fsck, which opens with O_EXCL - is alone by construction: a disk
 * the kernel uses refuses a writer (ks_disk_t.busy), and nothing else writes.
 *
 * No cache, so a write is on the disk when it returns - in the disk's own
 * cache, that is, until fsync or BLKFLSBUF asks the device to make it
 * durable (ks_disk_flush). */

#include "files_internal.h"
#include "vibeos/devfs.h"
#include "vibeos/partition.h"

/* Sectors moved per call to the disk: the kernel buffer below. */
#define BLK_RUN 8u
#define BLK_SECTOR 512u

/* What a number names: a whole disk, or one of its partitions (hierarchy F4
 * step 2). A partition's number is its disk's plus its place in the table,
 * 1 to 15, as Linux numbers vda1. */
typedef struct {
    uint32_t disk;      /* ks_disk index */
    uint64_t first;     /* the range's first sector on the disk */
    uint64_t sectors;   /* and its length */
    int busy;
} blk_target_t;

#define BLK_PART_MAX 15u

static int blk_sector_read(void *ctx, uint64_t lba, void *buf) {
    return ks_disk_rw(*(const uint32_t *)ctx, lba, 1, buf, 0) == 0 ? 0 : -1;
}

/* Each disk's table as last read, kept until a write through a block device
 * to that disk (M-294). It used to be read on every question - every /dev
 * lookup of a name that was not a static one, a missing one included, read
 * every disk's table a sector at a time, once per entry asked about - so any
 * program could keep the root disk busy by looking up names. A table changes
 * by a write through a block device, which forgets the disk's, or by the
 * kernel's own writer, whose caller forgets them all. The generation says a write happened while the table was being read, and
 * such a read is used but not kept. */
#define BLK_TABLE_CACHED 8u

static struct {
    int valid;
    uint32_t gen;
    uint64_t sectors;
    vibeos_parttable_t t;
} g_blk_tables[BLK_TABLE_CACHED];
static uint32_t g_blk_gen[BLK_TABLE_CACHED];
static vibeos_lock_t g_blk_table_lock;

uint32_t vibeos_blkdev_table_reads;   /* tables read from a disk: what the cache saves */

static void blk_table_changed(uint32_t i) {
    if (i < BLK_TABLE_CACHED) {
        ks_lock(&g_blk_table_lock, __func__);
        g_blk_gen[i]++;
        g_blk_tables[i].valid = 0;
        ks_unlock(&g_blk_table_lock);
    }
}

void vibeos_blkdev_forget_tables(void) {
    uint32_t i;

    for (i = 0; i < BLK_TABLE_CACHED; i++) {
        blk_table_changed(i);
    }
}

/* Disk i's table. Zero partitions for a disk with no table, or one that does
 * not check. Read outside the lock - a spinlock masks interrupts, and this is
 * up to thirty-four disk reads. */
static void blk_table(uint32_t i, uint64_t sectors, vibeos_parttable_t *t) {
    uint8_t scratch[1024];
    uint32_t gen = 0;

    if (i < BLK_TABLE_CACHED) {
        ks_lock(&g_blk_table_lock, __func__);
        if (g_blk_tables[i].valid && g_blk_tables[i].sectors == sectors) {
            *t = g_blk_tables[i].t;
            ks_unlock(&g_blk_table_lock);
            return;
        }
        gen = g_blk_gen[i];
        ks_unlock(&g_blk_table_lock);
    }
    __atomic_add_fetch(&vibeos_blkdev_table_reads, 1u, __ATOMIC_RELAXED);
    if (vibeos_partition_read(blk_sector_read, &i, sectors, scratch, t) != 0) {
        t->count = 0;
    }
    if (t->count > BLK_PART_MAX) {
        t->count = BLK_PART_MAX;
    }
    if (i < BLK_TABLE_CACHED) {
        ks_lock(&g_blk_table_lock, __func__);
        if (g_blk_gen[i] == gen) {
            g_blk_tables[i].t = *t;
            g_blk_tables[i].sectors = sectors;
            g_blk_tables[i].gen = gen;
            g_blk_tables[i].valid = 1;
        }
        ks_unlock(&g_blk_table_lock);
    }
}

static int blk_resolve(uint32_t rdev, blk_target_t *out);

/* An open description's range: its disk must still be there, and the range
 * is what it opened on. */
static int blk_opened(const vibeos_file_t *f, blk_target_t *out) {
    if (blk_resolve(f->rdev & ~15u, out) != 0) {
        return -1;
    }
    out->first = f->blk_first;
    out->sectors = f->blk_sectors;
    if (out->busy && (f->rdev & 15u) != 0u) {
        out->busy = ks_disk_range_busy(out->disk, out->first, out->sectors);
    }
    return 0;
}

/* Whether a table entry is a device, and - with `number` non-zero - the one
 * of that number (M-297). An MBR extended entry is not: it is a container of
 * logical partitions, and Linux's device for it is two sectors long so that
 * nothing writes through it. A number past the fifteen a disk's device
 * numbers leave room for has no name here. */
static int blk_listed(const vibeos_partition_t *p, uint32_t number) {
    if (p->kind == VIBEOS_PART_EXTENDED || p->number == 0u || p->number > 15u) {
        return 0;
    }
    return number == 0u || p->number == number;
}

static int blk_resolve(uint32_t rdev, blk_target_t *out) {
    uint32_t i, n = ks_disk_count(), part = rdev & 15u;
    ks_disk_t d;

    for (i = 0; i < n; i++) {
        if (ks_disk_get(i, &d) == 0 && d.rdev == (rdev & ~15u)) {
            out->disk = i;
            out->busy = d.busy;
            out->first = 0;
            out->sectors = d.sectors;
            if (part != 0u) {
                vibeos_parttable_t t;

                uint32_t k;

                blk_table(i, d.sectors, &t);
                for (k = 0; k < t.count && !blk_listed(&t.entry[k], part); k++) {
                }
                if (k == t.count) {
                    return -1;   /* no partition with that number */
                }
                out->first = t.entry[k].first_lba;
                out->sectors = t.entry[k].sector_count;
                if (out->busy) {
                    out->busy = ks_disk_range_busy(i, out->first, out->sectors);
                }
            }
            return 0;
        }
    }
    return -1;
}

/* `len` bytes at byte offset `off` of disk `i`, to or from the user's buffer.
 * Short at the end of the disk, as a file is at its end; 0 past it. */
static long blk_io_through(uint8_t *run, uint32_t i, uint64_t base, uint64_t size, uint64_t ubuf, uint64_t len,
                           uint64_t off, int write) {
    uint64_t done = 0;

    if (off >= size) {
        return write && len > 0u ? -VIBEOS_ENOSPC : 0;
    }
    if (len > size - off) {
        len = size - off;
    }
    while (done < len) {
        uint64_t at = off + done;
        uint64_t lba = base + at / BLK_SECTOR;
        uint32_t skip = (uint32_t)(at % BLK_SECTOR);
        uint64_t left = len - done;
        uint32_t sectors, n;

        /* As many whole sectors as fit in the buffer, from the one `at` is in. */
        sectors = (uint32_t)((skip + left + BLK_SECTOR - 1u) / BLK_SECTOR);
        if (sectors > BLK_RUN) {
            sectors = BLK_RUN;
        }
        n = sectors * BLK_SECTOR - skip;
        if ((uint64_t)n > left) {
            n = (uint32_t)left;
        }
        if (done > 0u && ks_current() >= 0 && ks_signal_interrupts(ks_current())) {
            break;
        }
        if (write) {
            /* A sector only partly written is read first: its other bytes are
             * somebody's. The whole run when the copy covers all of it. */
            if ((skip != 0u || n != sectors * BLK_SECTOR) &&
                ks_disk_rw(i, lba, sectors, run, 0) != 0) {
                return done > 0u ? (long)done : -VIBEOS_EIO;
            }
            if (vibeos_uaccess_copy(run + skip, (const void *)(uintptr_t)(ubuf + done), n) != 0) {
                return done > 0u ? (long)done : -VIBEOS_EFAULT;
            }
            /* Whatever it wrote, the table may be part of it. Before the
             * write as well as after: a read racing it must not keep the
             * old one. */
            blk_table_changed(i);
            if (ks_disk_rw(i, lba, sectors, run, 1) != 0) {
                blk_table_changed(i);
                return done > 0u ? (long)done : -VIBEOS_EIO;
            }
            blk_table_changed(i);
        } else {
            if (ks_disk_rw(i, lba, sectors, run, 0) != 0) {
                return done > 0u ? (long)done : -VIBEOS_EIO;
            }
            if (vibeos_uaccess_copy((void *)(uintptr_t)(ubuf + done), run + skip, n) != 0) {
                return done > 0u ? (long)done : -VIBEOS_EFAULT;
            }
        }
        done += n;
    }
    return (long)done;
}

/* Through a page of its own: a buffer this size is a quarter of the kernel's
 * stack, with the block layer and a driver still to come under it (M-178). */
static long blk_io(uint32_t i, uint64_t base, uint64_t size, uint64_t ubuf, uint64_t len, uint64_t off,
                   int write) {
    uint8_t *run = (uint8_t *)ks_page_alloc();
    long r;

    _Static_assert(BLK_RUN * BLK_SECTOR <= 4096u, "a run is within the page");
    if (!run) {
        return -VIBEOS_ENOMEM;
    }
    r = blk_io_through(run, i, base, size, ubuf, len, off, write);
    ks_page_free(run, "block device run");
    return r;
}

/* Writes to block devices, one at a time: a write that covers part of a
 * sector reads the sector, changes it and writes it back, and two such
 * writes at once - through one description or two - each wrote back the
 * other's sector without its bytes (#220). Preemptible: the disk is slow. */
static vibeos_lock_t g_blk_write_lock;

static long blk_pio(vibeos_file_t *f, uint64_t ubuf, uint64_t len, uint64_t off, int write) {
    blk_target_t t;
    uint32_t acc = f->flags & VIBEOS_O_ACCMODE;
    long r;

    /* The description's access mode, as a regular file asks it (#222): the
     * syscall layer leaves it to each type. */
    if (write ? acc == VIBEOS_O_RDONLY : acc == VIBEOS_O_WRONLY) {
        return -VIBEOS_EBADF;
    }
    if (blk_opened(f, &t) != 0) {
        return -VIBEOS_ENXIO;   /* the disk has gone */
    }
    if (!write) {
        return blk_io(t.disk, t.first, t.sectors * BLK_SECTOR, ubuf, len, off, 0);
    }
    /* Asked again at every write, not only at open (M-298): a writer opened
     * before the kernel mounted the disk or made it swap went on writing
     * under the filesystem that had taken it. */
    if (t.busy) {
        return -VIBEOS_EBUSY;
    }
    ks_lock_preemptible(&g_blk_write_lock);
    r = blk_io(t.disk, t.first, t.sectors * BLK_SECTOR, ubuf, len, off, 1);
    ks_unlock_preemptible(&g_blk_write_lock);
    return r;
}

static long blk_pread(vibeos_file_t *f, uint64_t ubuf, uint64_t len, uint64_t off) {
    return blk_pio(f, ubuf, len, off, 0);
}

static long blk_pwrite(vibeos_file_t *f, uint64_t ubuf, uint64_t len, uint64_t off) {
    return blk_pio(f, ubuf, len, off, 1);
}

/* The offset is the description's: taken for the whole call, as regular.c
 * takes it, so two readers through one description do not read the same
 * bytes and lose an advance (#221). */
static long blk_read(vibeos_file_t *f, uint64_t ubuf, uint64_t len) {
    long r;

    vibeos_file_pos_take(f);
    r = blk_pio(f, ubuf, len, f->pos, 0);
    if (r > 0) {
        f->pos += (uint64_t)r;
    }
    vibeos_file_pos_give(f);
    return r;
}

static long blk_write(vibeos_file_t *f, uint64_t ubuf, uint64_t len) {
    long r;

    vibeos_file_pos_take(f);
    r = blk_pio(f, ubuf, len, f->pos, 1);
    if (r > 0) {
        f->pos += (uint64_t)r;
    }
    vibeos_file_pos_give(f);
    return r;
}

/* SEEK_END is the disk's size: how e2fsprogs and dd find where a disk ends. */
static long blk_seek(vibeos_file_t *f, int64_t off, int whence) {
    blk_target_t d;
    int64_t base;

    if (blk_opened(f, &d) != 0) {
        return -VIBEOS_ENXIO;
    }
    if (whence == VIBEOS_SEEK_SET) {
        base = 0;
    } else if (whence == VIBEOS_SEEK_CUR) {
        base = (int64_t)f->pos;
    } else if (whence == VIBEOS_SEEK_END) {
        base = (int64_t)(d.sectors * BLK_SECTOR);
    } else {
        return -VIBEOS_EINVAL;
    }
    if ((off < 0 && base + off < 0) || (off > 0 && base > INT64_MAX - off)) {
        return -VIBEOS_EINVAL;
    }
    f->pos = (uint64_t)(base + off);
    return (long)f->pos;
}

static long blk_seek_turn(vibeos_file_t *f, int64_t off, int whence) {
    long r;

    vibeos_file_pos_take(f);   /* SEEK_CUR reads the offset a read moves (#221) */
    r = blk_seek(f, off, whence);
    vibeos_file_pos_give(f);
    return r;
}

static int blk_stat(vibeos_file_t *f, vibeos_file_stat_t *out) {
    out->mode = VIBEOS_S_IFBLK | 0660u;
    out->size = 0;   /* Linux reports a block device's st_size as 0 */
    out->ino = f->node ? f->node : 2u;
    out->rdev = f->rdev;
    out->gid = VIBEOS_DEV_DISK_GID;
    out->nlink = 1u;
    return 0;
}

static int blk_sync(vibeos_file_t *f) {
    blk_target_t d;

    if (blk_opened(f, &d) != 0) {
        return -VIBEOS_ENXIO;
    }
    return ks_disk_flush(d.disk) == 0 ? 0 : -VIBEOS_EIO;
}

static long blk_put(uint64_t arg, const void *v, uint32_t n) {
    return vibeos_uaccess_copy((void *)(uintptr_t)arg, v, n) != 0 ? -VIBEOS_EFAULT : 0;
}

static long blk_ioctl(vibeos_file_t *f, uint64_t req, uint64_t arg) {
    blk_target_t d;
    uint32_t i;

    if (blk_opened(f, &d) != 0) {
        return -VIBEOS_ENXIO;
    }
    i = d.disk;
    switch (req) {
        case VIBEOS_IOCTL_BLKGETSIZE64: {
            uint64_t bytes = d.sectors * BLK_SECTOR;
            return blk_put(arg, &bytes, sizeof(bytes));
        }
        case VIBEOS_IOCTL_BLKGETSIZE: {
            uint64_t sectors = d.sectors;   /* an unsigned long on x86-64 */
            return blk_put(arg, &sectors, sizeof(sectors));
        }
        case VIBEOS_IOCTL_BLKSSZGET:
        case VIBEOS_IOCTL_BLKPBSZGET: {
            int32_t bytes = (int32_t)BLK_SECTOR;
            return blk_put(arg, &bytes, sizeof(bytes));
        }
        case VIBEOS_IOCTL_BLKROGET: {
            int32_t ro = 0;
            return blk_put(arg, &ro, sizeof(ro));
        }
        case VIBEOS_BLKCUT: {
            /* Stopping every disk is the superuser's, as a power switch is. */
            vibeos_procstate_t *ps = ks_current() >= 0 ? ks_ps(ks_current()) : 0;
            uint32_t n, seen;

            if (!ps || ps->cred.euid != 0u) {
                return -VIBEOS_EPERM;
            }
            if (vibeos_uaccess_copy(&n, (const void *)(uintptr_t)arg, sizeof(n)) != 0) {
                return -VIBEOS_EFAULT;
            }
            seen = ks_disk_cut(i, n);
            return blk_put(arg, &seen, sizeof(seen));
        }
        case VIBEOS_IOCTL_BLKRRPART: {
            /* Read the table again (M-298): partitioning tools ask this after
             * writing one, and since the table is kept (M-294) the answer
             * matters - a table written by a path that is not a block device
             * would otherwise stay unseen. The superuser's, as on Linux. */
            vibeos_procstate_t *ps = ks_current() >= 0 ? ks_ps(ks_current()) : 0;

            if (!ps || ps->cred.euid != 0u) {
                return -VIBEOS_EACCES;
            }
            blk_table_changed(i);
            return 0;
        }
        case VIBEOS_IOCTL_BLKFLSBUF:
            /* Nothing is buffered here; what the device holds is flushed. */
            return ks_disk_flush(i) == 0 ? 0 : -VIBEOS_EIO;
        default:
            return -VIBEOS_ENOTTY;
    }
}

const vibeos_file_ops_t vibeos_fops_blkdev = {
    .name = "blkdev",
    .read = blk_read,
    .write = blk_write,
    .seek = blk_seek_turn,
    .stat = blk_stat,
    .ioctl = blk_ioctl,
    .pread = blk_pread,
    .pwrite = blk_pwrite,
    .sync = blk_sync,
};

vibeos_file_t *vibeos_open_blkdev(uint32_t rdev, uint32_t flags, long *err) {
    blk_target_t d;
    vibeos_file_t *f;
    uint32_t acc = flags & VIBEOS_O_ACCMODE;

    if (blk_resolve(rdev, &d) != 0) {
        *err = -VIBEOS_ENXIO;
        return 0;
    }
    /* A disk the kernel itself writes takes no other writer: stricter than
     * Linux, which refuses only O_EXCL there, because a program here that
     * writes under a mounted filesystem has no cache to share with it and
     * would simply corrupt it. */
    if (d.busy && acc != VIBEOS_O_RDONLY && (rdev & 15u) != 0u &&
        ks_disk_range_take(d.disk, d.first, d.sectors) == 0) {
        d.busy = 0;      /* a volume the boot found and nobody mounted */
    }
    if (d.busy && acc != VIBEOS_O_RDONLY) {
        *err = -VIBEOS_EBUSY;
        return 0;
    }
    f = vibeos_file_alloc(&vibeos_fops_blkdev, flags & ~(VIBEOS_O_CREAT | VIBEOS_O_EXCL | VIBEOS_O_TRUNC |
                                                         VIBEOS_O_DIRECTORY | VIBEOS_O_NOFOLLOW));
    if (!f) {
        *err = -VIBEOS_ENFILE;
        return 0;
    }
    f->rdev = rdev;
    f->blk_first = d.first;
    f->blk_sectors = d.sectors;
    *err = 0;
    return f;
}

/* /dev's question (vibeos_devfs_set_disks): entry i's name and number - each
 * disk, then its partitions (vda, vda1, vda2, vdb, ...), read from its table
 * on every question, so a table written a moment ago is listed. */
static int blk_devfs_disk(uint32_t i, char *name, uint32_t cap, uint32_t *rdev) {
    uint32_t n = ks_disk_count(), j, k, at = 0;
    ks_disk_t d;

    if (cap < 4u) {
        return -1;
    }
    for (j = 0; j < n; j++) {
        vibeos_parttable_t t;
        uint32_t listed = 0, part = 0;

        if (ks_disk_get(j, &d) != 0) {
            return -1;
        }
        t.count = 0;
        if (i > at) {
            blk_table(j, d.sectors, &t);
        }
        for (k = 0; k < t.count; k++) {
            if (blk_listed(&t.entry[k], 0u)) {
                if (i == at + 1u + listed) {
                    part = t.entry[k].number;   /* its number, not its place in the list */
                }
                listed++;
            }
        }
        if (i <= at + listed) {

            for (k = 0; k + 3u < cap && d.name[k]; k++) {
                name[k] = d.name[k];
            }
            if (part >= 10u) {
                name[k++] = (char)('0' + part / 10u);
            }
            if (part > 0u) {
                name[k++] = (char)('0' + part % 10u);
            }
            name[k] = 0;
            *rdev = d.rdev + part;
            return 0;
        }
        at += 1u + listed;
    }
    return -1;
}

/* /dev/disk/by-partuuid's question (vibeos_devfs_set_partuuids): the i-th
 * listed partition across the disks, its PARTUUID and its device name. Read
 * from the tables on every question, as blk_devfs_disk is. */
static int blk_devfs_partuuid(uint32_t i, char *uuid, uint32_t ucap, char *dev, uint32_t dcap) {
    uint32_t n = ks_disk_count(), j, k, at = 0;
    ks_disk_t d;

    for (j = 0; j < n; j++) {
        vibeos_parttable_t t;

        if (ks_disk_get(j, &d) != 0) {
            return -1;
        }
        t.count = 0;
        blk_table(j, d.sectors, &t);
        for (k = 0; k < t.count; k++) {
            const vibeos_partition_t *p = &t.entry[k];
            uint32_t m, w = 0;

            if (!blk_listed(p, 0u) || p->partuuid[0] == 0 || at++ != i) {
                continue;
            }
            for (m = 0; m + 1u < ucap && p->partuuid[m]; m++) {
                uuid[m] = p->partuuid[m];
            }
            uuid[m] = 0;
            for (m = 0; m + 3u < dcap && d.name[m]; m++) {
                dev[w++] = d.name[m];
            }
            if (p->number >= 10u) {
                dev[w++] = (char)('0' + p->number / 10u);
            }
            dev[w++] = (char)('0' + p->number % 10u);
            dev[w] = 0;
            return 0;
        }
    }
    return -1;
}

int vibeos_blkdev_find(const char *name, uint32_t *disk, uint64_t *first) {
    uint32_t i, k, rdev;
    char have[16];
    blk_target_t d;

    for (i = 0; blk_devfs_disk(i, have, sizeof(have), &rdev) == 0; i++) {
        for (k = 0; have[k] && have[k] == name[k]; k++) {
        }
        if (have[k] == 0 && name[k] == 0) {
            if (blk_resolve(rdev, &d) != 0) {
                return -1;
            }
            *disk = d.disk;
            *first = d.first;
            return 0;
        }
    }
    return -1;
}

void vibeos_blkdev_reset(void) {
    vibeos_devfs_set_disks(blk_devfs_disk);
    vibeos_devfs_set_partuuids(blk_devfs_partuuid);
}
