/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Block cache: fixed slots, least-recently-used eviction, write-back.
 *
 * Portable on purpose. Everything here is bookkeeping over a function pair, so
 * it can be driven from host tests against an array instead of a disk - which
 * is where eviction and write-back ordering bugs are actually findable. The
 * same move on the FAT chain walker is what turned an intermittent boot
 * failure into an exhaustive sweep.
 */

#include "vibeos/blockdev.h"

/* The lock, registered rather than assumed. See the header for what it has to
 * be and why it is a registration function.
 *
 * Null until somebody registers one, and that is the host-test arrangement:
 * the tests drive this layer from a single thread against an array, so there
 * is nothing to serialise and nothing to deadlock. On a machine, kmain
 * registers before any filesystem mounts. */
static void (*g_lock)(volatile uint32_t *word);
static void (*g_unlock)(volatile uint32_t *word);

void vibeos_blockcache_set_lock(void (*lock)(volatile uint32_t *word), void (*unlock)(volatile uint32_t *word)) {
    g_lock = lock;
    g_unlock = unlock;
}

static void bc_lock(vibeos_blockcache_t *bc) {
    if (g_lock) {
        g_lock(&bc->lock_word);
    }
}

static void bc_unlock(vibeos_blockcache_t *bc) {
    if (g_unlock) {
        g_unlock(&bc->lock_word);
    }
}

static void block_copy(uint8_t *dst, const uint8_t *src) {
    uint32_t i;
    for (i = 0; i < VIBEOS_BLOCK_SIZE; i++) {
        dst[i] = src[i];
    }
}

/* `s` out of the order of use, and back in at its new end or its old one. */
static void lru_place(vibeos_blockcache_t *bc, vibeos_block_slot_t *s, int newest) {
    const uint32_t me = (uint32_t)(s - bc->slots) + 1u;

    if (s->newer != 0u) {
        bc->slots[s->newer - 1u].older = s->older;
    } else {
        bc->newest = s->older;
    }
    if (s->older != 0u) {
        bc->slots[s->older - 1u].newer = s->newer;
    } else {
        bc->oldest = s->newer;
    }
    s->newer = newest ? 0u : bc->oldest;
    s->older = newest ? bc->newest : 0u;
    if (s->newer != 0u) {
        bc->slots[s->newer - 1u].older = me;
    } else {
        bc->newest = me;
    }
    if (s->older != 0u) {
        bc->slots[s->older - 1u].newer = me;
    } else {
        bc->oldest = me;
    }
}

/* Every slot in the order of use, the first the oldest. */
static void lru_reset(vibeos_blockcache_t *bc) {
    uint32_t i;

    for (i = 0; i < bc->slot_count; i++) {
        bc->slots[i].older = i;
        bc->slots[i].newer = i + 1u < bc->slot_count ? i + 2u : 0u;
    }
    bc->oldest = 1u;
    bc->newest = bc->slot_count;
}

int vibeos_blockcache_init(vibeos_blockcache_t *bc, const vibeos_blockdev_t *dev,
                           vibeos_block_slot_t *slots, uint32_t slot_count) {
    uint32_t i;

    if (!bc || !dev || !dev->read || !slots || slot_count == 0u) {
        return -1;
    }
    for (i = 0; i < slot_count; i++) {
        if (!slots[i].data) {
            return -1;   /* a slot with nowhere to put a block is not a slot */
        }
        slots[i].lba = 0;
        slots[i].flush_next = 0;
        slots[i].valid = 0;
        slots[i].dirty = 0;
        slots[i].next = 0;
    }
    for (i = 0; i < VIBEOS_BLOCKCACHE_BUCKETS; i++) {
        bc->bucket[i] = 0;
    }
    bc->dev = dev;
    bc->slots = slots;
    bc->dirty_n = 0;
    bc->slot_count = slot_count;
    lru_reset(bc);
    bc->hits = 0;
    bc->misses = 0;
    bc->evictions = 0;
    bc->writebacks = 0;
    bc->evict_failed = 0;
    bc->runs = 0;
    bc->read_runs = 0;
    bc->lock_word = 0;
    return 0;
}

static uint32_t bucket_of(uint64_t lba) {
    return (uint32_t)((lba * 0x9E3779B97F4A7C15ull) >> 56) % VIBEOS_BLOCKCACHE_BUCKETS;
}

static void bucket_add(vibeos_blockcache_t *bc, vibeos_block_slot_t *s) {
    uint32_t b = bucket_of(s->lba);

    s->next = bc->bucket[b];
    bc->bucket[b] = (uint32_t)(s - bc->slots) + 1u;
}

/* Out of its bucket, before the slot is given to another block. */
static void bucket_drop(vibeos_blockcache_t *bc, vibeos_block_slot_t *s) {
    uint32_t want = (uint32_t)(s - bc->slots) + 1u;
    uint32_t *at = &bc->bucket[bucket_of(s->lba)];

    while (*at != 0u) {
        if (*at == want) {
            *at = s->next;
            s->next = 0;
            return;
        }
        at = &bc->slots[*at - 1u].next;
    }
}

/* A hit, through the LBA's bucket: what used to be a walk of every slot,
 * twice for a miss, under the cache's lock (#79). */
static vibeos_block_slot_t *find(vibeos_blockcache_t *bc, uint64_t lba) {
    uint32_t at = bc->bucket[bucket_of(lba)];

    while (at != 0u) {
        vibeos_block_slot_t *s = &bc->slots[at - 1u];

        if (s->valid && s->lba == lba) {
            return s;
        }
        at = s->next;
    }
    return 0;
}

#define RUN_MAX VIBEOS_BLOCKCACHE_RUN

static int writeback(vibeos_blockcache_t *bc, vibeos_block_slot_t *s) {
    if (!s->valid || !s->dirty) {
        return 0;
    }
    if (!bc->dev->write) {
        return -1;   /* dirty on a read-only device: someone made a mistake */
    }
    if (bc->dev->write(bc->dev->ctx, s->lba, s->data) != 0) {
        return -1;
    }
    s->dirty = 0;
    bc->dirty_n--;
    bc->writebacks++;
    return 0;
}

/* Pick a slot to reuse: the one used longest ago, which is a free one while
 * there is any. An unwritten dirty block is written out first - dropping it
 * would silently discard a write the caller believes succeeded. */
static vibeos_block_slot_t *evict(vibeos_blockcache_t *bc) {
    vibeos_block_slot_t *oldest = &bc->slots[bc->oldest - 1u];

    if (!oldest->valid) {
        return oldest;
    }
    if (writeback(bc, oldest) != 0) {
        /* Counted, because returning null here looks from above like an
         * ordinary miss that could not be served, and it is not: it is a block
         * the caller was told had been written and which is still only in this
         * cache. The gate asserts it is zero. */
        bc->evict_failed++;
        return 0;
    }
    /* Counted only when a slot was actually taken from another block. The
     * early return above hands back a slot that was never in use, and calling
     * that an eviction would make a cold cache look like a thrashing one. */
    bc->evictions++;
    return oldest;
}

/* Every cache's together, for /proc/vibeos/counters: atomic, since two caches
 * are two locks. */
static uint64_t g_hits, g_misses;

static void note(vibeos_blockcache_t *bc, int hit) {
    if (hit) {
        bc->hits++;
    } else {
        bc->misses++;
    }
    __atomic_add_fetch(hit ? &g_hits : &g_misses, 1u, __ATOMIC_RELAXED);
}

void vibeos_blockcache_totals(uint64_t *hits, uint64_t *misses) {
    *hits = __atomic_load_n(&g_hits, __ATOMIC_RELAXED);
    *misses = __atomic_load_n(&g_misses, __ATOMIC_RELAXED);
}

static vibeos_block_slot_t *fetch(vibeos_blockcache_t *bc, uint64_t lba, int for_write) {
    vibeos_block_slot_t *s = find(bc, lba);

    if (s) {
        note(bc, 1);
        lru_place(bc, s, 1);
        return s;
    }
    note(bc, 0);
    s = evict(bc);
    if (!s) {
        return 0;
    }
    if (s->valid) {
        bucket_drop(bc, s);   /* the block it held is leaving the cache */
        s->valid = 0;
    }
    /* A full-block write does not need the old contents, and reading them
     * first would cost a device round trip to fetch bytes about to be
     * overwritten. A partial write would be a different matter - this cache
     * deliberately has no partial write. */
    if (!for_write) {
        if (bc->dev->read(bc->dev->ctx, lba, s->data) != 0) {
            s->valid = 0;
            return 0;
        }
    }
    s->lba = lba;
    s->valid = 1;
    s->dirty = 0;
    lru_place(bc, s, 1);
    bucket_add(bc, s);
    return s;
}

int vibeos_blockcache_read(vibeos_blockcache_t *bc, uint64_t lba, void *buf) {
    vibeos_block_slot_t *s;

    if (!bc || !bc->dev || !buf) {
        return -1;
    }
    if (bc->dev->sectors != 0u && lba >= bc->dev->sectors) {
        return -1;
    }
    bc_lock(bc);
    s = fetch(bc, lba, 0);
    if (!s) {
        bc_unlock(bc);
        return -1;
    }
    /* Copied out under the lock, not after it. The slot can be evicted and
     * refilled with another block the moment the lock is released, so a copy
     * outside it is the page cache's old defect wearing different clothes: a
     * lookup that hit and handed back somebody else's bytes. */
    block_copy((uint8_t *)buf, s->data);
    bc_unlock(bc);
    return 0;
}

/* The longest run of misses given to the device at once. */
#define READ_RUN_MAX 64u

int vibeos_blockcache_read_many(vibeos_blockcache_t *bc, uint64_t lba, void *buf, uint32_t n) {
    uint8_t *out = (uint8_t *)buf;
    uint32_t i = 0;

    if (!bc || !bc->dev || !buf) {
        return -1;
    }
    if (bc->dev->sectors != 0u && (lba >= bc->dev->sectors || n > bc->dev->sectors - lba)) {
        return -1;
    }
    bc_lock(bc);
    while (i < n) {
        vibeos_block_slot_t *s = find(bc, lba + i);
        uint32_t run = 0, k;

        if (s) {
            note(bc, 1);
            lru_place(bc, s, 1);
            block_copy(out + (uint64_t)i * VIBEOS_BLOCK_SIZE, s->data);
            i++;
            continue;
        }
        /* The misses from here on, up to the next block the cache holds -
         * which may be dirty, and is then newer than the device's copy. */
        while (i + run < n && run < READ_RUN_MAX && (run == 0u || !find(bc, lba + i + run))) {
            run++;
        }
        if (bc->dev->read_many && run > 1u) {
            if (bc->dev->read_many(bc->dev->ctx, lba + i, out + (uint64_t)i * VIBEOS_BLOCK_SIZE, run) != 0) {
                bc_unlock(bc);
                return -1;
            }
            bc->read_runs++;
        } else {
            for (k = 0; k < run; k++) {
                if (bc->dev->read(bc->dev->ctx, lba + i + k, out + (uint64_t)(i + k) * VIBEOS_BLOCK_SIZE) != 0) {
                    bc_unlock(bc);
                    return -1;
                }
            }
        }
        /* Kept, as a miss read one at a time would have been. A slot that
         * cannot be had (evict_failed, counted there) leaves the block
         * uncached: the caller's copy is already right. */
        for (k = 0; k < run; k++) {
            note(bc, 0);
            s = evict(bc);
            if (!s) {
                continue;
            }
            if (s->valid) {
                bucket_drop(bc, s);
                s->valid = 0;
            }
            block_copy(s->data, out + (uint64_t)(i + k) * VIBEOS_BLOCK_SIZE);
            s->lba = lba + i + k;
            s->valid = 1;
            s->dirty = 0;
            lru_place(bc, s, 1);
            bucket_add(bc, s);
        }
        i += run;
    }
    bc_unlock(bc);
    return 0;
}

int vibeos_blockcache_write(vibeos_blockcache_t *bc, uint64_t lba, const void *buf) {
    vibeos_block_slot_t *s;

    if (!bc || !bc->dev || !buf) {
        return -1;
    }
    if (!bc->dev->write) {
        return -1;
    }
    if (bc->dev->sectors != 0u && lba >= bc->dev->sectors) {
        return -1;
    }
    bc_lock(bc);
    s = fetch(bc, lba, 1);
    if (!s) {
        bc_unlock(bc);
        return -1;
    }
    block_copy(s->data, (const uint8_t *)buf);
    bc->dirty_n += s->dirty ? 0u : 1u;
    s->dirty = 1;
    bc_unlock(bc);
    return 0;
}

/* Two lists in ascending order of sector, as one. */
static uint32_t dirty_merge(vibeos_blockcache_t *bc, uint32_t a, uint32_t b) {
    uint32_t head = 0, tail = 0;

    while (a != 0u || b != 0u) {
        uint32_t *low;

        if (a == 0u || b == 0u) {
            a = a != 0u ? a : b;   /* the rest of the one left, as it is */
            if (tail == 0u) {
                return a;
            }
            bc->slots[tail - 1u].flush_next = a;
            break;
        }
        low = bc->slots[a - 1u].lba < bc->slots[b - 1u].lba ? &a : &b;

        if (tail == 0u) {
            head = *low;
        } else {
            bc->slots[tail - 1u].flush_next = *low;
        }
        tail = *low;
        *low = bc->slots[tail - 1u].flush_next;
    }
    return head;
}

/* The dirty slots in ascending order of sector: a merge sort whose lists are
 * the slots' own, bin k holding 2^k of them. */
static uint32_t dirty_in_order(vibeos_blockcache_t *bc) {
    uint32_t bin[32] = { 0 }, at, k, list = 0, left = bc->dirty_n;

    /* From the last used, where what was just written is: a flush follows
     * nearly every write, and looking at every slot for one or two of them is
     * what kept this cache small. */
    for (at = bc->newest; at != 0u && left != 0u; at = bc->slots[at - 1u].older) {
        uint32_t one = at;

        if (!bc->slots[at - 1u].valid || !bc->slots[at - 1u].dirty) {
            continue;
        }
        left--;
        bc->slots[at - 1u].flush_next = 0;
        for (k = 0; k < 31u && bin[k] != 0u; k++) {
            one = dirty_merge(bc, bin[k], one);
            bin[k] = 0;
        }
        bin[k] = one;
    }
    for (k = 0; k < 32u; k++) {
        list = dirty_merge(bc, bin[k], list);
    }
    return list;
}

static int put_out(vibeos_blockcache_t *bc, int barrier) {
    int rc = 0;

    if (!bc || !bc->dev) {
        return -1;
    }
    /* Every dirty block is attempted even after one fails. Stopping at the
     * first error would leave later blocks dirty with no record of why, and
     * the caller cannot act on a partial result it cannot see. */
    /* In ascending order of sector, not of slot: a structure that spans two
     * sectors - ext4's superblock, whose checksum is in the second - then
     * reaches the device as one run, which a disk with 4 KiB physical sectors
     * writes whole. In slot order its halves went out wherever their slots
     * happened to be, and ext4's power-cut sweep (verify-ext4-powercut.sh)
     * stopped the machine between them: a superblock nobody could read. */
    bc_lock(bc);
    {
        uint32_t left = dirty_in_order(bc);

        /* Each once, so that a block whose write failed stays dirty and the
         * loop still ends. */
        while (left != 0u) {
            vibeos_block_slot_t *next = &bc->slots[left - 1u];

            left = next->flush_next;
            if (bc->dev->write_many != 0) {
                /* The sectors that follow it, while they are dirty too and the
                 * run fits a physical sector: one command (E4-017). */
                vibeos_block_slot_t *run[RUN_MAX];
                uint32_t n = 1, k;

                run[0] = next;
                while (n < RUN_MAX && left != 0u && bc->slots[left - 1u].lba == next->lba + n) {
                    run[n++] = &bc->slots[left - 1u];
                    left = bc->slots[left - 1u].flush_next;
                }
                for (k = 0; k < n; k++) {
                    block_copy(bc->run + k * VIBEOS_BLOCK_SIZE, run[k]->data);
                }
                if (bc->dev->write_many(bc->dev->ctx, next->lba, bc->run, n) != 0) {
                    rc = -1;
                } else {
                    for (k = 0; k < n; k++) {
                        run[k]->dirty = 0;
                        bc->dirty_n--;
                        bc->writebacks++;
                    }
                }
                bc->runs++;
            } else if (writeback(bc, next) != 0) {
                rc = -1;
            }
        }
    }
    /* Handing the blocks to the device is not the same as the device having
     * kept them. Skipping this when a write failed would report a barrier the
     * caller did not get. */
    if (barrier && bc->dev->flush != 0 && bc->dev->flush(bc->dev->ctx) != 0) {
        rc = -1;
    }
    bc_unlock(bc);
    return rc;
}

int vibeos_blockcache_flush(vibeos_blockcache_t *bc) {
    return put_out(bc, 1);
}

int vibeos_blockcache_writeout(vibeos_blockcache_t *bc) {
    return put_out(bc, 0);
}

void vibeos_blockcache_invalidate(vibeos_blockcache_t *bc) {
    uint32_t i;

    if (!bc) {
        return;
    }
    bc_lock(bc);
    for (i = 0; i < bc->slot_count; i++) {
        bc->slots[i].valid = 0;
        bc->slots[i].dirty = 0;
        bc->dirty_n = 0;
        bc->slots[i].next = 0;
    }
    lru_reset(bc);
    for (i = 0; i < VIBEOS_BLOCKCACHE_BUCKETS; i++) {
        bc->bucket[i] = 0;
    }
    bc_unlock(bc);
}
