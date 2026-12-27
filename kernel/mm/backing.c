/* SPDX-License-Identifier: GPL-3.0-or-later */
/* L3: backing stores. See include/vibeos/backing.h for why.
 *
 * Two implementations behind one interface, and a page cache underneath the
 * second. Swap is P5 and is deliberately absent rather than stubbed: an
 * interface with a member nobody implements reads as a feature that exists.
 */

#include "vibeos/backing.h"
#include "vibeos/frame.h"
#include "vibeos/mm_stats.h"

/* ---- anonymous ---------------------------------------------------------- */

static int anon_fault_in(void *ctx, uint64_t offset, uint64_t *out_phys) {
    uint64_t phys;

    (void)ctx;
    (void)offset;   /* every offset of anonymous memory is the same: zeroes */
    phys = vibeos_frame_alloc(VIBEOS_FRAME_ALLOCATED);
    if (!phys) {
        return -1;
    }
    *out_phys = phys;
    return 0;
}

static int anon_write_back(void *ctx, uint64_t offset, uint64_t phys) {
    (void)ctx; (void)offset; (void)phys;
    /* Nowhere to write it. Anonymous memory that must survive being reclaimed
     * is what swap is for, at P5. */
    return -1;
}

static int anon_release(void *ctx, uint64_t offset) {
    (void)ctx; (void)offset;
    return 0;
}

static const vibeos_backing_ops_t g_anon_ops = {
    anon_fault_in, anon_write_back, anon_release
};

const vibeos_backing_ops_t *vibeos_backing_anon(void) {
    return &g_anon_ops;
}

/* ---- the page cache ----------------------------------------------------- */

static vibeos_cache_entry_t *g_table;
static uint32_t g_entries;
/* The farthest any entry was placed from its hash slot: no entry lies further,
 * so a lookup stops there instead of at the end of a full table (#94). Only
 * grows, under the cache's lock; reset with the table. */
static uint32_t g_max_probe;
static vibeos_cache_read_fn g_read;
static void *g_read_ctx;
static uint32_t g_hand;         /* the clock hand */
static void (*g_lock)(void);
static void (*g_unlock)(void);

void vibeos_cache_set_lock(void (*lock)(void), void (*unlock)(void)) {
    g_lock = lock;
    g_unlock = unlock;
}

/* Not recursive, and nothing inside this file calls another public entry point
 * of it, so it does not need to be. */
static void cache_lock(void) {
    if (g_lock) {
        g_lock();
    }
}

static void cache_unlock(void) {
    if (g_unlock) {
        g_unlock();
    }
}
static uint32_t g_resident;
#define CACHE_DROP_SLOTS 64u
#define CACHE_READ_TRIES 4u

void vibeos_cache_init(vibeos_cache_entry_t *table, uint32_t entries,
                       vibeos_cache_read_fn read, void *ctx) {
    uint32_t i;

    g_table = table;
    g_entries = entries;
    g_max_probe = 0;
    g_read = read;
    g_read_ctx = ctx;
    g_hand = 0;
    g_resident = 0;
    if (!table) {
        return;
    }
    for (i = 0; i < entries; i++) {
        table[i].file_id = 0;
        table[i].used = 0;
        table[i].offset = 0;
        table[i].phys = 0;
    }
}

uint32_t vibeos_cache_resident(void) {
    return g_resident;
}

/* Where a key would live. Open addressing with linear probing: the table is
 * small and fixed, and a chain would need an allocator underneath a layer whose
 * whole job is to avoid needing one. */
static uint32_t cache_slot(uint32_t file_id, uint64_t offset) {
    uint64_t h = ((uint64_t)file_id * 0x9E3779B97F4A7C15ull) ^
                 (offset >> 12) * 0xC2B2AE3D27D4EB4Full;
    return (uint32_t)((h >> 32) % g_entries);
}

/* Empty slot `j` without cutting a probe chain through it (M-209).
 *
 * Emptying a slot outright ended every probe that passed it, so a key placed
 * further along was not found, read from the disk again and placed a second
 * time. Tombstones were tried first and timed out three boots of three: they
 * are never reclaimed, so after a while no slot is empty, every miss walks the
 * whole table of 3,072 under a lock that masks interrupts, and the machine
 * crawls. This is linear probing's backward-shift deletion instead: each entry
 * after the hole that would still be reachable from its home slot with the hole
 * filled moves back into it, and the hole moves on, until an empty slot ends
 * the chain. No marker is left behind; probe distances only shrink. */
static void cache_unlink(uint32_t j) {
    uint32_t i = j, n;

    g_table[j].file_id = 0;
    g_table[j].phys = 0;
    g_table[j].used = 0;
    for (n = 1u; n < g_entries; n++) {
        uint32_t home;
        vibeos_cache_entry_t *e;

        i = (i + 1u) % g_entries;
        e = &g_table[i];
        if (e->file_id == 0u) {
            return;
        }
        home = cache_slot(e->file_id, e->offset);
        /* Leave it if its home lies cyclically in (j, i]: the hole is not on
         * its path. */
        if (j <= i ? (home > j && home <= i) : (home > j || home <= i)) {
            continue;
        }
        g_table[j] = *e;
        e->file_id = 0;
        e->phys = 0;
        e->used = 0;
        j = i;
    }
}

static vibeos_cache_entry_t *cache_lookup(uint32_t file_id, uint64_t offset) {
    uint32_t i, slot = cache_slot(file_id, offset);

    for (i = 0; i < g_entries && i <= g_max_probe; i++) {
        vibeos_cache_entry_t *e = &g_table[(slot + i) % g_entries];
        if (e->file_id == 0u) {
            return 0;           /* an empty slot ends the probe */
        }
        if (e->file_id == file_id && e->offset == offset) {
            return e;
        }
    }
    return 0;
}

/* Make room. A clock: give every entry one second chance, then take the first
 * one that has not been touched since the hand last passed.
 *
 * Not LRU. LRU needs a list to be kept on every hit, which is a write on the
 * hot path to buy an eviction decision that is barely better - and this table
 * has tens of entries, not thousands. */
/* `freed` says whether a frame went back. An entry this returns has been
 * emptied either way - a slot that was already free, or one whose page was just
 * evicted - so the entry itself cannot say which, and reclaim needs to know. */
static vibeos_cache_entry_t *cache_evict(int *freed) {
    uint32_t spins;

    *freed = 0;
    for (spins = 0; spins < g_entries * 2u; spins++) {
        vibeos_cache_entry_t *e = &g_table[g_hand];
        g_hand = (g_hand + 1u) % g_entries;
        if (e->file_id == 0u) {
            return e;
        }
        if (e->used) {
            e->used = 0;
            continue;
        }
        /* The frame goes back with the entry. A cache that forgets an entry and
         * keeps its frame is a leak that grows with every eviction, and the
         * frame layer would have no idea who to blame. */
        (void)vibeos_frame_put(e->phys);
        cache_unlink((uint32_t)(e - g_table));
        if (g_resident > 0u) {
            g_resident--;
        }
        vibeos_mm_stats()->reclaim_freed++;
        *freed = 1;
        return e;
    }
    return 0;
}

uint32_t vibeos_cache_reclaim(uint32_t want) {
    uint32_t freed = 0;
    uint32_t tries;

    cache_lock();
    /* cache_evict returns a slot it has already emptied, so each successful
     * call is one frame given back. It returns null when every entry has been
     * given its second chance and none was cold - which is a full cache of hot
     * pages, and a legitimate answer of "nothing", not a failure.
     *
     * It also returns an empty slot when the hand reaches one, because that is
     * what an insertion wants. That is not a frame reclaimed, and it is not the
     * end of the cache either.
     *
     * This loop used to tell the two apart by looking at the entry - and
     * cache_evict empties an entry it evicts, so a page just given back looked
     * exactly like a slot that was already free. The loop stopped at its first
     * successful eviction and counted it as nothing: the clean tier never
     * reported a frame freed in any run (freed_clean=0 everywhere), whatever
     * it did. Found by the first test that asked it for a page. The eviction
     * says what it did now. Empty slots are skipped, with a bound, so a cache
     * of nothing but empty slots and hot pages still ends. */
    for (tries = 0; freed < want && tries < g_entries * 2u + 1u; tries++) {
        int gave_back;
        vibeos_cache_entry_t *e = cache_evict(&gave_back);

        if (!e) {
            break;
        }
        if (gave_back) {
            freed++;
        }
    }
    cache_unlock();
    return freed;
}

/* Insert a key at its slot, probing forward. Only called after eviction has
 * guaranteed a free slot exists, but the probe still has a bound: a table with
 * no empty slot must return a failure rather than loop. */
static vibeos_cache_entry_t *cache_place(uint32_t file_id, uint64_t offset) {
    uint32_t i, slot = cache_slot(file_id, offset);

    for (i = 0; i < g_entries; i++) {
        vibeos_cache_entry_t *e = &g_table[(slot + i) % g_entries];
        if (e->file_id == 0u) {
            e->file_id = file_id;
            e->offset = offset;
            if (i > g_max_probe) {
                g_max_probe = i;
            }
            return e;
        }
    }
    return 0;
}

/* How often a file's pages were dropped, by its id: a read that began before a
 * drop may hold what the file used to contain. Two files that share a slot cost
 * each other a second read, nothing else. Under the cache's lock. */
static uint32_t g_dropped[CACHE_DROP_SLOTS];

/* The read is made with the lock released (#91): held across it, one slow read
 * kept every hit of every other file waiting, with the timer off. So nothing of
 * the key is in the table while it is read - no slot is claimed and not yet
 * filled - and what may have happened meanwhile is looked at after:
 *
 * the file was dropped, and the read is made again; or another core read the
 * same page and placed it first, and this copy is given back. That second read
 * is allowed rather than waited out: the waiter could be the fault that keeps
 * the reader from running, and it costs one read when two cores miss one page
 * at the same moment. */
static int cache_get(uint32_t file_id, uint64_t offset, uint64_t *out_phys, int ref) {
    vibeos_cache_entry_t *e;
    uint64_t phys = 0;
    uint32_t tries, dropped;
    int unused;

    if (!g_table || !out_phys || file_id == 0u) {
        return -1;
    }
    for (tries = 0; tries < CACHE_READ_TRIES; tries++) {
        cache_lock();
        e = cache_lookup(file_id, offset);
        if (e) {
            vibeos_mm_stats()->cache_hits++;
            goto found;
        }
        if (tries == 0u) {
            vibeos_mm_stats()->cache_misses++;
        }
        dropped = g_dropped[file_id % CACHE_DROP_SLOTS];
        cache_unlock();

        if (phys == 0u && (phys = vibeos_frame_alloc(VIBEOS_FRAME_CACHE)) == 0u) {
            return -1;
        }
        if (!g_read || g_read(g_read_ctx, file_id, offset, phys) != 0) {
            (void)vibeos_frame_put(phys);
            return -1;
        }

        cache_lock();
        if (dropped != g_dropped[file_id % CACHE_DROP_SLOTS]) {
            cache_unlock();
            continue;
        }
        e = cache_lookup(file_id, offset);
        if (e) {
            goto found;   /* read by another core meanwhile */
        }
        /* Only now is there anything worth a slot. Placing the entry before the
         * read means a failed read leaves a key pointing at a frame holding
         * whatever was there - which the next hit would hand out as the file's
         * contents. */
        if (!cache_evict(&unused) || (e = cache_place(file_id, offset)) == 0) {
            cache_unlock();
            (void)vibeos_frame_put(phys);
            return -1;
        }
        e->phys = phys;
        phys = 0;   /* the table's now */
        g_resident++;
found:
        e->used = 1;
        *out_phys = e->phys;
        if (ref) {
            /* Under the cache's lock, so no eviction can free the frame between
             * finding it and holding it. The frame lock nests inside this one. */
            vibeos_frame_get(*out_phys);
        }
        cache_unlock();
        if (phys != 0u) {
            (void)vibeos_frame_put(phys);
        }
        return 0;
    }
    /* Written as fast as it is read: this read was as good as any, and it is
     * the caller's alone - never another's hit. */
    if (ref) {
        *out_phys = phys;
        return 0;
    }
    (void)vibeos_frame_put(phys);
    return -1;
}

int vibeos_cache_get(uint32_t file_id, uint64_t offset, uint64_t *out_phys) {
    return cache_get(file_id, offset, out_phys, 0);
}

int vibeos_cache_get_ref(uint32_t file_id, uint64_t offset, uint64_t *out_phys) {
    return cache_get(file_id, offset, out_phys, 1);
}

void vibeos_cache_forget(uint32_t file_id) {
    uint32_t i;

    if (!g_table || file_id == 0u) {
        return;
    }
    cache_lock();
    g_dropped[file_id % CACHE_DROP_SLOTS]++;
    i = 0;
    while (i < g_entries) {
        vibeos_cache_entry_t *e = &g_table[i];
        if (e->file_id != file_id) {
            i++;
            continue;
        }
        (void)vibeos_frame_put(e->phys);
        cache_unlink(i);
        if (g_resident > 0u) {
            g_resident--;
        }
        /* The shift may have moved a later entry of this file into slot i:
         * look at the same slot again before moving on. */
        if (g_table[i].file_id != file_id) {
            i++;
        }
    }
    cache_unlock();
}
