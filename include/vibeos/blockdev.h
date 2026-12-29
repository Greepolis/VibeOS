/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef VIBEOS_BLOCKDEV_H
#define VIBEOS_BLOCKDEV_H

/* Block device abstraction and cache.
 *
 * Two ideas, kept apart on purpose.
 *
 * A *device* is a pair of functions: put this sector in this buffer, put this
 * buffer in that sector. Nothing above it knows whether it is virtio, and
 * nothing inside it knows what the bytes mean. Expressing it as a function
 * pair rather than a call into the driver is what lets the layer above be
 * tested against an array on the host, which is where its bugs are actually
 * findable.
 *
 * A *cache* sits on top and holds a fixed number of recently used blocks.
 * Giano OS reaches the device for every read today, which FAT survives because
 * its structures are small and read mostly in order. Nothing more complex
 * would: an inode-based filesystem walks the same superblock and group
 * descriptors on every path lookup.
 *
 * Write-back, not write-through, because the point is to make repeated
 * metadata updates affordable. Durability is therefore something a caller
 * asks for, at a moment it chooses, by flushing - not a property it gets by
 * accident. A journal will be built on exactly that distinction.
 */

#include <stdint.h>

#define VIBEOS_BLOCK_SIZE 512u

/* Return 0 on success, non-zero on failure. `ctx` is the driver's own. */
typedef int (*vibeos_blockdev_read_fn)(void *ctx, uint64_t lba, void *buf);
typedef int (*vibeos_blockdev_write_fn)(void *ctx, uint64_t lba, const void *buf);
/* Make everything already written durable. A real drive acknowledges a write
 * as soon as it reaches its own volatile cache, so a write-back cache above it
 * that never issues this is ordering blocks it has no ability to order: after
 * a power cut the drive may have kept the last write and dropped an earlier
 * one. Everything the journal claims rests on this call existing. */
typedef int (*vibeos_blockdev_flush_fn)(void *ctx);
/* `sectors` consecutive sectors from `lba` in one command (E4-017): a structure
 * that spans sectors - ext4's superblock, its checksum in the second - reaches
 * the device as one write, and a disk with 4 KiB physical sectors keeps it whole
 * or not at all. One sector at a time, it was atomic only if the device chose
 * to treat the run as one. */
typedef int (*vibeos_blockdev_write_many_fn)(void *ctx, uint64_t lba, const void *buf, uint32_t sectors);
/* `sectors` consecutive sectors from `lba` into `buf` in one command (#89): a
 * 4 KiB filesystem block was eight commands, each a polled round trip on a
 * cold cache. */
typedef int (*vibeos_blockdev_read_many_fn)(void *ctx, uint64_t lba, void *buf, uint32_t sectors);

typedef struct {
    vibeos_blockdev_read_fn read;
    vibeos_blockdev_write_fn write;   /* may be NULL: a read-only device */
    vibeos_blockdev_flush_fn flush;   /* may be NULL: no volatile cache */
    vibeos_blockdev_write_many_fn write_many;   /* may be NULL: one sector a command */
    vibeos_blockdev_read_many_fn read_many;     /* may be NULL: one sector a command */
    void *ctx;
    uint64_t sectors;                 /* 0 when the size is unknown */
} vibeos_blockdev_t;

#define VIBEOS_BLOCKCACHE_BUCKETS 256u
#define VIBEOS_BLOCKCACHE_RUN 8u   /* 4 KiB: the physical sector of anything current */

/* One cached block. The caller supplies the storage, so this header imposes no
 * allocator and no fixed cache size on the kernel. */
typedef struct {
    uint64_t lba;
    uint8_t *data;      /* VIBEOS_BLOCK_SIZE bytes, supplied by the caller */
    uint32_t newer, older;   /* by last use, slot index plus one; 0 ends it */
    uint32_t flush_next;     /* a flush's list of what it writes, the same */
    uint8_t valid;
    uint8_t dirty;
    uint32_t next;      /* the next slot in its LBA's bucket, plus one; 0 ends it (#79) */
} vibeos_block_slot_t;

typedef struct {
    const vibeos_blockdev_t *dev;
    vibeos_block_slot_t *slots;
    uint32_t slot_count;
    uint32_t dirty_n;        /* slots holding what the device has not: a flush stops at the last */
    uint32_t newest, oldest; /* the ends of the slots in order of use: a slot to reuse is the
                              * oldest, not the smallest of all their use counts (M-230) */
    /* Counters, so a caller can show that the cache is doing something rather
     * than assume it. A cache that never hits and a cache that is not wired in
     * look identical from outside. */
    uint64_t hits;
    uint64_t misses;
    /* Evictions, separately from writebacks. A cache that evicts constantly
     * and writes back rarely is thrashing on read traffic; one that writes
     * back on every eviction is holding dirty blocks it cannot afford. The two
     * were one number and could not tell those apart. */
    uint64_t evictions;
    uint64_t writebacks;
    /* An eviction that could not happen because the block it had to write out
     * would not go. MUST BE ZERO: the alternative to failing here is dropping
     * a write the caller believes succeeded. */
    uint64_t evict_failed;
    /* Flushes' runs given to write_many, one command each (E4-017). */
    uint64_t runs;
    /* Misses given to read_many as one run, one command each (#89). */
    uint64_t read_runs;
    /* The valid slots by LBA, a chain a bucket (slot index plus one, 0 for
     * none): a hit looks at its bucket instead of every slot (#79). */
    uint32_t bucket[VIBEOS_BLOCKCACHE_BUCKETS];
    volatile uint32_t lock_word;   /* this cache's, taken by what set_lock was given */
    /* A run of consecutive dirty sectors, staged for one write_many. */
    uint8_t run[VIBEOS_BLOCKCACHE_RUN * VIBEOS_BLOCK_SIZE];
} vibeos_blockcache_t;

/* Its own lock, by registration.
 *
 * The sixth layer in this kernel to need one, and the reason has not changed
 * since the first: a layer with mutable state and more than one possible
 * caller locks itself, because "remember to hold the lock" is not a property a
 * compiler checks. The page cache learned it the expensive way - it had no
 * lock at all, which did not matter while it had exactly one caller, and
 * adding a second left one entry's frame beside another entry's key, so a
 * lookup *hit* and returned the pages of a different file.
 *
 * A word for each cache, handed to the function that takes it (M-230). It was
 * one lock for all of them, with interrupts off, and it is held while the
 * device answers: a slow stick stopped every disk's readers, and past the spin
 * locks' limit the wait was called a deadlock and stopped the machine. The
 * lock must therefore be one that can be waited for: held with interrupts as
 * they were, by a task that keeps its core.
 *
 * A registration function rather than a weak symbol, because PE/COFF will not
 * resolve a weak definition living in a different object from its caller and
 * the Windows CI job builds this core with mingw. */
void vibeos_blockcache_set_lock(void (*lock)(volatile uint32_t *word), void (*unlock)(volatile uint32_t *word));

/* `slots` must have `slot_count` entries, each with `data` already pointing at
 * VIBEOS_BLOCK_SIZE bytes. Returns 0 on success. */
int vibeos_blockcache_init(vibeos_blockcache_t *bc, const vibeos_blockdev_t *dev,
                           vibeos_block_slot_t *slots, uint32_t slot_count);

/* Copy one block into `buf`. */
int vibeos_blockcache_read(vibeos_blockcache_t *bc, uint64_t lba, void *buf);

/* Copy `n` consecutive blocks into `buf`: each from the cache if it is there,
 * and every run of consecutive misses from the device in one read_many where
 * the device has one (#89). A block the cache holds dirty is the cache's, never
 * the device's older copy. */
int vibeos_blockcache_read_many(vibeos_blockcache_t *bc, uint64_t lba, void *buf, uint32_t n);

/* Replace one block. The device is not touched until the block is evicted or
 * flushed - which is the whole point, and also the whole risk. */
int vibeos_blockcache_write(vibeos_blockcache_t *bc, uint64_t lba, const void *buf);

/* Write every dirty block out. Returns 0 only if all of them succeeded: a
 * partial flush that reported success would be worse than no flush at all,
 * because a journal would then trust an ordering that did not happen.
 *
 * This is also where the device is told to empty its own cache, so a caller
 * that returns from here has a real barrier and not merely an empty slot
 * table. */
int vibeos_blockcache_flush(vibeos_blockcache_t *bc);

/* The first half of that alone: every dirty block given to the device, which
 * may still hold them in a cache of its own. For a filesystem that promises
 * the medium only to fsync, as FAT does. */
int vibeos_blockcache_writeout(vibeos_blockcache_t *bc);

/* Forget everything, dirty blocks included. For a volume being unmounted after
 * a flush, or one that has gone away. */
void vibeos_blockcache_invalidate(vibeos_blockcache_t *bc);

/* Blocks found and fetched, by every cache since the boot. */
void vibeos_blockcache_totals(uint64_t *hits, uint64_t *misses);

#endif
