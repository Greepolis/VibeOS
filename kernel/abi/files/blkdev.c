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

/* Sectors moved per call to the disk: the kernel buffer below. */
#define BLK_RUN 8u
#define BLK_SECTOR 512u

/* Which disk has this number: its index, or -1. Asked on every call rather than
 * kept, as /dev asks everything: the number is the description's identity. */
static int blk_index(uint32_t rdev, ks_disk_t *out) {
    uint32_t i, n = ks_disk_count();

    for (i = 0; i < n; i++) {
        if (ks_disk_get(i, out) == 0 && out->rdev == rdev) {
            return (int)i;
        }
    }
    return -1;
}

/* `len` bytes at byte offset `off` of disk `i`, to or from the user's buffer.
 * Short at the end of the disk, as a file is at its end; 0 past it. */
static long blk_io(uint32_t i, uint64_t size, uint64_t ubuf, uint64_t len, uint64_t off,
                   int write) {
    uint8_t run[BLK_RUN * BLK_SECTOR];
    uint64_t done = 0;

    if (off >= size) {
        return write && len > 0u ? -VIBEOS_ENOSPC : 0;
    }
    if (len > size - off) {
        len = size - off;
    }
    while (done < len) {
        uint64_t at = off + done;
        uint64_t lba = at / BLK_SECTOR;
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
            if (ks_disk_rw(i, lba, sectors, run, 1) != 0) {
                return done > 0u ? (long)done : -VIBEOS_EIO;
            }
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

static long blk_pio(vibeos_file_t *f, uint64_t ubuf, uint64_t len, uint64_t off, int write) {
    ks_disk_t d;
    int i = blk_index(f->rdev, &d);

    if (i < 0) {
        return -VIBEOS_ENXIO;   /* the disk has gone */
    }
    return blk_io((uint32_t)i, d.sectors * BLK_SECTOR, ubuf, len, off, write);
}

static long blk_pread(vibeos_file_t *f, uint64_t ubuf, uint64_t len, uint64_t off) {
    return blk_pio(f, ubuf, len, off, 0);
}

static long blk_pwrite(vibeos_file_t *f, uint64_t ubuf, uint64_t len, uint64_t off) {
    return blk_pio(f, ubuf, len, off, 1);
}

static long blk_read(vibeos_file_t *f, uint64_t ubuf, uint64_t len) {
    long r = blk_pio(f, ubuf, len, f->pos, 0);

    if (r > 0) {
        f->pos += (uint64_t)r;
    }
    return r;
}

static long blk_write(vibeos_file_t *f, uint64_t ubuf, uint64_t len) {
    long r = blk_pio(f, ubuf, len, f->pos, 1);

    if (r > 0) {
        f->pos += (uint64_t)r;
    }
    return r;
}

/* SEEK_END is the disk's size: how e2fsprogs and dd find where a disk ends. */
static long blk_seek(vibeos_file_t *f, int64_t off, int whence) {
    ks_disk_t d;
    int64_t base;

    if (blk_index(f->rdev, &d) < 0) {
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

static int blk_stat(vibeos_file_t *f, vibeos_file_stat_t *out) {
    out->mode = VIBEOS_S_IFBLK | 0660u;
    out->size = 0;   /* Linux reports a block device's st_size as 0 */
    out->ino = f->node ? f->node : 2u;
    out->rdev = f->rdev;
    out->nlink = 1u;
    return 0;
}

static int blk_sync(vibeos_file_t *f) {
    ks_disk_t d;
    int i = blk_index(f->rdev, &d);

    if (i < 0) {
        return -VIBEOS_ENXIO;
    }
    return ks_disk_flush((uint32_t)i) == 0 ? 0 : -VIBEOS_EIO;
}

static long blk_put(uint64_t arg, const void *v, uint32_t n) {
    return vibeos_uaccess_copy((void *)(uintptr_t)arg, v, n) != 0 ? -VIBEOS_EFAULT : 0;
}

static long blk_ioctl(vibeos_file_t *f, uint64_t req, uint64_t arg) {
    ks_disk_t d;
    int i = blk_index(f->rdev, &d);

    if (i < 0) {
        return -VIBEOS_ENXIO;
    }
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
            seen = ks_disk_cut((uint32_t)i, n);
            return blk_put(arg, &seen, sizeof(seen));
        }
        case VIBEOS_IOCTL_BLKFLSBUF:
            /* Nothing is buffered here; what the device holds is flushed. */
            return ks_disk_flush((uint32_t)i) == 0 ? 0 : -VIBEOS_EIO;
        default:
            return -VIBEOS_ENOTTY;
    }
}

const vibeos_file_ops_t vibeos_fops_blkdev = {
    .name = "blkdev",
    .read = blk_read,
    .write = blk_write,
    .seek = blk_seek,
    .stat = blk_stat,
    .ioctl = blk_ioctl,
    .pread = blk_pread,
    .pwrite = blk_pwrite,
    .sync = blk_sync,
};

vibeos_file_t *vibeos_open_blkdev(uint32_t rdev, uint32_t flags, long *err) {
    ks_disk_t d;
    vibeos_file_t *f;
    uint32_t acc = flags & VIBEOS_O_ACCMODE;

    if (blk_index(rdev, &d) < 0) {
        *err = -VIBEOS_ENXIO;
        return 0;
    }
    /* A disk the kernel itself writes takes no other writer: stricter than
     * Linux, which refuses only O_EXCL there, because a program here that
     * writes under a mounted filesystem has no cache to share with it and
     * would simply corrupt it. */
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
    *err = 0;
    return f;
}

/* /dev's question (vibeos_devfs_set_disks): disk i's name and number. */
static int blk_devfs_disk(uint32_t i, char *name, uint32_t cap, uint32_t *rdev) {
    ks_disk_t d;
    uint32_t k;

    if (i >= ks_disk_count() || ks_disk_get(i, &d) != 0 || cap == 0u) {
        return -1;
    }
    for (k = 0; k + 1u < cap && d.name[k]; k++) {
        name[k] = d.name[k];
    }
    name[k] = 0;
    *rdev = d.rdev;
    return 0;
}

void vibeos_blkdev_reset(void) {
    vibeos_devfs_set_disks(blk_devfs_disk);
}
