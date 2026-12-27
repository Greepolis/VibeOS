/* SPDX-License-Identifier: GPL-3.0-or-later */
/* L1a: the reverse map. See include/vibeos/rmap.h for why it exists.
 *
 * A chained hash from frame index to a list of holders, out of a fixed pool.
 * The layer never allocates: it is called from inside the address-space layer,
 * which is called with the frame lock held in places, and a layer that can call
 * back into the allocator from there is a deadlock waiting for the first time
 * memory is tight.
 *
 * Running out of nodes is therefore a *reported* condition and not a failure.
 * Losing the ability to move or evict a frame degrades reclaim; failing the
 * mapping that wanted to be recorded would break a program that has done
 * nothing wrong. The counter says how often it happened and the high-water mark
 * says what the pool should have been.
 */

#include "vibeos/rmap.h"
#include "vibeos/mm_stats.h"

#define RMAP_NONE 0xFFFFFFFFu

typedef struct rmap_node {
    uint64_t root_phys;
    uint64_t va;
    uint32_t frame;        /* frame index, so a node knows its own bucket    */
    uint32_t next;         /* next holder of the same frame                  */
    uint32_t rslot;        /* its root's entry in g_roots, or RMAP_NONE      */
    uint32_t rnext;        /* next holder of the same root                   */
    uint32_t rprev;        /* and the one before it                          */
} rmap_node_t;

/* Every holder of one address space, as a list, so a teardown removes them
 * without visiting every frame (#136). forget_root used to walk g_head from 0
 * to g_frames and every chain on the way - work in proportion to the machine's
 * memory and to everybody's mappings, to remove the few of one process.
 *
 * Open addressing on the root's frame number; 0 is a slot never used and
 * RMAP_ROOT_GONE one whose root was forgotten, which a probe walks past. A root
 * that finds no slot - the table full of live address spaces - has its holders
 * recorded as before and counted in g_unindexed, and while any are, forget_root
 * scans the whole table as it always did: slower, never wrong. */
#define RMAP_ROOTS     256u
#define RMAP_ROOT_GONE 1ull   /* never a root: roots are page aligned */

static struct {
    uint64_t root;
    uint32_t head;
    uint32_t n;       /* how many are on it */
} g_roots[RMAP_ROOTS];
static uint32_t g_unindexed;   /* holders recorded with no root slot */

static rmap_node_t *g_nodes;
static uint32_t     g_node_count;
static uint32_t     g_free_head = RMAP_NONE;
/* Nodes from here on have never been used, and nothing has been written to
 * them: two for every frame of the machine, made ready at boot, were most of
 * what this layer cost there (#127). */
static uint32_t     g_fresh;

/* One list head per frame. Indexed by frame index, so lookup is direct rather
 * than hashed: the table is one 32-bit word per frame, which is a quarter of
 * what the frame descriptor already costs, and it removes a whole class of
 * question about collisions from a structure whose entire job is to be
 * trustworthy about identity. */
static uint32_t *g_head;
static uint32_t  g_frames;

static uint64_t g_base_phys;
static int      g_ready;

static vibeos_rmap_stats_t g_stats;

vibeos_rmap_stats_t *vibeos_rmap_stats(void) {
    return &g_stats;
}

static void (*g_lock)(void);
static void (*g_unlock)(void);
static void (*g_relax)(uint64_t spins);

/* Roots with a claim outstanding (M-056), under the layer's lock. */
static struct {
    uint64_t root;
    uint32_t n;
    /* Set by forget_root when it removed this root's holders while a claim
     * was outstanding: the claimant's eviction may still commit, and its
     * remove will find nothing - correctly. See vibeos_rmap_remove. */
    uint32_t forgotten;
} g_claims[VIBEOS_RMAP_CLAIMS];

void vibeos_rmap_set_relax(void (*relax)(uint64_t spins)) {
    g_relax = relax;
}

void vibeos_rmap_set_lock(void (*lock)(void), void (*unlock)(void)) {
    g_lock = lock;
    g_unlock = unlock;
}

static void rmap_lock(void) {
    if (g_lock) {
        g_lock();
    }
}

static void rmap_unlock(void) {
    if (g_unlock) {
        g_unlock();
    }
}

/* The frame layer owns the mapping from address to index; this layer is given
 * the base and count so it does not have to call back into it while holding a
 * different lock. */
void vibeos_rmap_set_base(uint64_t base_phys) {
    g_base_phys = base_phys;
}

static uint32_t frame_index(uint64_t phys) {
    uint64_t off;

    if (!g_ready || phys < g_base_phys) {
        return RMAP_NONE;
    }
    off = (phys - g_base_phys) >> 12;
    if (off >= (uint64_t)g_frames) {
        return RMAP_NONE;
    }
    return (uint32_t)off;
}

uint64_t vibeos_rmap_node_bytes(void) {
    return (uint64_t)sizeof(rmap_node_t);
}

int vibeos_rmap_init(void *pool, uint64_t bytes, uint32_t frames) {
    uint64_t heads_bytes;
    uint64_t node_bytes;
    uint32_t i;
    unsigned char *p = (unsigned char *)pool;

    if (!pool || frames == 0u) {
        return -1;
    }
    heads_bytes = (uint64_t)frames * sizeof(uint32_t);
    if (bytes <= heads_bytes + sizeof(rmap_node_t)) {
        return -1;   /* no room for even one node; nothing changed (I5) */
    }
    node_bytes = bytes - heads_bytes;

    g_head = (uint32_t *)p;
    g_frames = frames;
    g_nodes = (rmap_node_t *)(p + heads_bytes);
    g_node_count = (uint32_t)(node_bytes / sizeof(rmap_node_t));

    for (i = 0; i < g_frames; i++) {
        g_head[i] = RMAP_NONE;
    }
    g_free_head = RMAP_NONE;
    g_fresh = 0;
    for (i = 0; i < RMAP_ROOTS; i++) {
        g_roots[i].root = 0;
        g_roots[i].head = RMAP_NONE;
    }
    g_unindexed = 0;

    /* The whole struct, not field by field: that list had already missed
     * `untracked`, and the claim counters would have been the next hole - the
     * shape CLAUDE.md records for vibeos_logsink_dev_t. */
    g_stats = (vibeos_rmap_stats_t){ 0 };
    for (i = 0; i < VIBEOS_RMAP_CLAIMS; i++) {
        g_claims[i].root = 0;
        g_claims[i].n = 0;
        g_claims[i].forgotten = 0;
    }
    g_ready = 1;
    return 0;
}

/* ---- the roots ----------------------------------------------------------- */

static uint32_t root_hash(uint64_t root) {
    return (uint32_t)(((root >> 12) * 0x9E3779B97F4A7C15ull) >> 56) & (RMAP_ROOTS - 1u);
}

/* The slot naming `root`, or RMAP_NONE. A never-used slot ends the probe; a
 * forgotten one does not, since the root may have been placed past it. */
static uint32_t root_find(uint64_t root) {
    uint32_t h = root_hash(root), i;

    for (i = 0; i < RMAP_ROOTS; i++) {
        uint32_t s = (h + i) & (RMAP_ROOTS - 1u);

        if (g_roots[s].root == root) {
            return s;
        }
        if (g_roots[s].root == 0u) {
            return RMAP_NONE;
        }
    }
    return RMAP_NONE;
}

/* The slot naming `root`, made if there is none: the first free or forgotten
 * slot on its probe. RMAP_NONE when the table is full. */
static uint32_t root_slot(uint64_t root) {
    uint32_t s = root_find(root), h, i;

    if (s != RMAP_NONE) {
        return s;
    }
    h = root_hash(root);
    for (i = 0; i < RMAP_ROOTS; i++) {
        s = (h + i) & (RMAP_ROOTS - 1u);
        if (g_roots[s].root == 0u || g_roots[s].root == RMAP_ROOT_GONE) {
            g_roots[s].root = root;
            g_roots[s].head = RMAP_NONE;
            g_roots[s].n = 0;
            return s;
        }
    }
    return RMAP_NONE;
}

uint32_t vibeos_rmap_root_pages(uint64_t root_phys) {
    uint32_t s, n = 0;

    if (!g_ready || root_phys <= RMAP_ROOT_GONE) {
        return 0;
    }
    rmap_lock();
    if ((s = root_find(root_phys)) != RMAP_NONE) {
        n = g_roots[s].n;
    }
    rmap_unlock();
    return n;
}

/* ---- the list ------------------------------------------------------------ */

static int add_locked(uint32_t idx, uint64_t root_phys, uint64_t va) {
    uint32_t cur = g_head[idx];
    uint32_t n;

    /* Already recorded? Mapping over an existing entry is legitimate - the
     * copy-on-write fault does it, and so does a second map of the same page -
     * and must not lengthen the list, or the count stops matching `owners` and
     * the invariant this layer is checked by becomes noise. */
    {
        /* Bounded, and the bound is the whole reason `cycles` exists.
         *
         * A list can only be as long as the pool, so a walk that takes more
         * steps than there are nodes is walking a loop. Unbounded, that is not
         * a wrong answer - it is a core that never comes back, and this kernel
         * has had exactly that: the node pool was carved after
         * vibeos_frame_init, user pages overwrote the lists, and CPU#0 sat in
         * vibeos_rmap_add for the rest of the boot.
         *
         * The counter was declared for this and nothing ever wrote to it, so
         * the boot gate's assertion that rmap_cycles is zero was green by
         * construction - the same defect as VIBEOS_BLK_TIMEOUT, and found the
         * same way once there was a check for it. */
        uint32_t steps = 0;
        while (cur != RMAP_NONE) {
            if (g_nodes[cur].root_phys == root_phys && g_nodes[cur].va == va) {
                return 0;
            }
            if (++steps > g_node_count) {
                g_stats.cycles++;
                return -1;
            }
            cur = g_nodes[cur].next;
        }
    }

    /* One given back first, so the pool grows only to the most ever in use.
     * Every field of a node is written below, whichever it is. */
    if (g_free_head != RMAP_NONE) {
        n = g_free_head;
        g_free_head = g_nodes[n].next;
    } else if (g_fresh < g_node_count) {
        n = g_fresh++;
    } else {
        g_stats.exhausted++;
        return -1;
    }

    g_nodes[n].root_phys = root_phys;
    g_nodes[n].va = va;
    g_nodes[n].frame = idx;
    g_nodes[n].next = g_head[idx];
    g_head[idx] = n;

    g_nodes[n].rslot = root_slot(root_phys);
    g_nodes[n].rprev = RMAP_NONE;
    if (g_nodes[n].rslot == RMAP_NONE) {
        g_nodes[n].rnext = RMAP_NONE;
        g_unindexed++;   /* forget_root scans the whole table while this is not 0 */
    } else {
        uint32_t s = g_nodes[n].rslot;

        g_nodes[n].rnext = g_roots[s].head;
        if (g_roots[s].head != RMAP_NONE) {
            g_nodes[g_roots[s].head].rprev = n;
        }
        g_roots[s].head = n;
        g_roots[s].n++;
    }

    g_stats.nodes_used++;
    if (g_stats.nodes_used > g_stats.nodes_peak) {
        g_stats.nodes_peak = g_stats.nodes_used;
    }
    return 0;
}

static void release_node(uint32_t n) {
    /* Off its root's list too: every path that releases a node - remove,
     * forget_frame, forget_root - comes through here. */
    if (g_nodes[n].rslot == RMAP_NONE) {
        if (g_unindexed > 0u) {
            g_unindexed--;
        }
    } else {
        uint32_t p = g_nodes[n].rprev, q = g_nodes[n].rnext;

        g_roots[g_nodes[n].rslot].n--;
        if (p == RMAP_NONE) {
            g_roots[g_nodes[n].rslot].head = q;
        } else {
            g_nodes[p].rnext = q;
        }
        if (q != RMAP_NONE) {
            g_nodes[q].rprev = p;
        }
    }
    g_nodes[n].rslot = RMAP_NONE;
    g_nodes[n].rnext = RMAP_NONE;
    g_nodes[n].rprev = RMAP_NONE;
    g_nodes[n].frame = RMAP_NONE;
    g_nodes[n].root_phys = 0;
    g_nodes[n].va = 0;
    g_nodes[n].next = g_free_head;
    g_free_head = n;
    if (g_stats.nodes_used > 0u) {
        g_stats.nodes_used--;
    }
}

int vibeos_rmap_add(uint64_t frame_phys, uint64_t root_phys, uint64_t va) {
    uint32_t idx;
    int rc;

    rmap_lock();
    idx = frame_index(frame_phys);
    if (idx == RMAP_NONE) {
        /* A frame this layer does not describe - outside the region it was
         * initialised over. Legitimate, and until now the one failure branch
         * that incremented nothing: the holder went unrecorded and no number
         * said how often, so "the invariant holds" and "the invariant was never
         * checked here" were the same silence. */
        g_stats.untracked++;
        rmap_unlock();
        return -1;
    }
    rc = add_locked(idx, root_phys, va & ~0xFFFull);
    rmap_unlock();
    return rc;
}

int vibeos_rmap_remove(uint64_t frame_phys, uint64_t root_phys, uint64_t va) {
    uint32_t idx, cur, prev = RMAP_NONE;

    rmap_lock();
    idx = frame_index(frame_phys);
    if (idx == RMAP_NONE) {
        rmap_unlock();
        return -1;
    }
    va &= ~0xFFFull;
    cur = g_head[idx];
    {
        uint32_t steps = 0;
        while (cur != RMAP_NONE) {
            if (g_nodes[cur].root_phys == root_phys && g_nodes[cur].va == va) {
                if (prev == RMAP_NONE) {
                    g_head[idx] = g_nodes[cur].next;
                } else {
                    g_nodes[prev].next = g_nodes[cur].next;
                }
                release_node(cur);
                rmap_unlock();
                return 0;
            }
            if (++steps > g_node_count) {
                g_stats.cycles++;
                rmap_unlock();
                return -1;
            }
            prev = cur;
            cur = g_nodes[cur].next;
        }
    }
    /* A teardown got here first. vibeos_vmspace_destroy forgets every holder
     * of its root and only then waits for the claims on it, so a reclaimer
     * that claimed before the teardown finishes its eviction afterwards and
     * removes a holder that is already gone. Nothing disagrees: the frame is
     * released once, by the eviction, and the teardown frees the slot the
     * entry now names. It fired once in about fifty boots as missing_remove -
     * the last time from a reclaim load that exited with its blocks still
     * mapped, which is exactly a teardown of thousands of evictable pages
     * while the clock is running. Counted apart, so the must-be-zero counter
     * means what it says. */
    {
        uint32_t c;

        for (c = 0; c < VIBEOS_RMAP_CLAIMS; c++) {
            if (g_claims[c].n != 0u && g_claims[c].root == root_phys &&
                g_claims[c].forgotten) {
                g_stats.removed_after_forget++;
                rmap_unlock();
                return -1;
            }
        }
    }
    /* Counted, because it means the two sides disagree about what was mapped -
     * which is the same shape as the defect this subsystem keeps producing,
     * seen from the other end. */
    g_stats.missing_remove++;
    g_stats.missing_phys = frame_phys;
    g_stats.missing_root = root_phys;
    g_stats.missing_va = va;
    g_stats.missing_caller = (uint64_t)(uintptr_t)__builtin_return_address(0);
    rmap_unlock();
    return -1;
}

void vibeos_rmap_forget_frame(uint64_t frame_phys) {
    uint32_t idx, cur;

    rmap_lock();
    idx = frame_index(frame_phys);
    if (idx == RMAP_NONE) {
        rmap_unlock();
        return;
    }
    cur = g_head[idx];
    g_head[idx] = RMAP_NONE;
    {
        /* This one has to stop too, and stopping loses nodes - a loop cannot
         * be returned to the free list without corrupting it further. A leak
         * that is counted is better than a core that never returns. */
        uint32_t steps = 0;
        while (cur != RMAP_NONE) {
            uint32_t next = g_nodes[cur].next;
            if (++steps > g_node_count) {
                g_stats.cycles++;
                break;
            }
            release_node(cur);
            cur = next;
        }
    }
    rmap_unlock();
}

/* Claims on this root. Under the lock. */
static uint32_t claims_on(uint64_t root_phys) {
    uint32_t i;
    for (i = 0; i < VIBEOS_RMAP_CLAIMS; i++) {
        if (g_claims[i].n != 0u && g_claims[i].root == root_phys) {
            return g_claims[i].n;
        }
    }
    return 0;
}

int vibeos_rmap_claim_sole(uint64_t frame_phys, vibeos_rmap_holder_t *out) {
    uint32_t idx, head, i, free_slot = VIBEOS_RMAP_CLAIMS;

    if (!out) {
        return -1;
    }
    rmap_lock();
    idx = g_ready ? frame_index(frame_phys) : RMAP_NONE;
    if (idx == RMAP_NONE) {
        rmap_unlock();
        return -1;
    }
    head = g_head[idx];
    if (head == RMAP_NONE || g_nodes[head].next != RMAP_NONE) {
        rmap_unlock();
        return -1;          /* no holder, or more than one */
    }
    out->root_phys = g_nodes[head].root_phys;
    out->va = g_nodes[head].va;
    for (i = 0; i < VIBEOS_RMAP_CLAIMS; i++) {
        if (g_claims[i].n != 0u && g_claims[i].root == out->root_phys) {
            break;
        }
        if (g_claims[i].n == 0u && free_slot == VIBEOS_RMAP_CLAIMS) {
            free_slot = i;
        }
    }
    if (i == VIBEOS_RMAP_CLAIMS) {
        if (free_slot == VIBEOS_RMAP_CLAIMS) {
            g_stats.claim_full++;
            rmap_unlock();
            return -1;
        }
        i = free_slot;
        g_claims[i].root = out->root_phys;
        g_claims[i].forgotten = 0;
    }
    g_claims[i].n++;
    g_stats.claims++;
    rmap_unlock();
    return 0;
}

void vibeos_rmap_unclaim(uint64_t root_phys) {
    uint32_t i;

    rmap_lock();
    for (i = 0; i < VIBEOS_RMAP_CLAIMS; i++) {
        if (g_claims[i].n != 0u && g_claims[i].root == root_phys) {
            g_claims[i].n--;
            rmap_unlock();
            return;
        }
    }
    g_stats.unclaim_missing++;
    rmap_unlock();
}

void vibeos_rmap_forget_root(uint64_t root_phys) {
    uint32_t i;
    uint64_t spins = 0;

    rmap_lock();
    if (!g_ready) {
        rmap_unlock();
        return;
    }
    /* This root's own holders, by its list (#136): each is unlinked from its
     * frame's chain - a few holders long - and released. */
    {
        uint32_t s = root_find(root_phys);

        if (s != RMAP_NONE) {
            uint32_t n = g_roots[s].head, steps = 0;

            while (n != RMAP_NONE) {
                uint32_t rn = g_nodes[n].rnext, f = g_nodes[n].frame, cur, prev = RMAP_NONE;

                if (++steps > g_node_count) {
                    g_stats.cycles++;   /* a root list that loops: stop, as the others do */
                    break;
                }
                for (cur = (f < g_frames) ? g_head[f] : RMAP_NONE; cur != RMAP_NONE && cur != n;
                     cur = g_nodes[cur].next) {
                    prev = cur;
                }
                if (cur == n) {
                    if (prev == RMAP_NONE) {
                        g_head[f] = g_nodes[n].next;
                    } else {
                        g_nodes[prev].next = g_nodes[n].next;
                    }
                }
                release_node(n);
                g_stats.forget_indexed++;
                n = rn;
            }
            g_roots[s].root = RMAP_ROOT_GONE;
            g_roots[s].head = RMAP_NONE;
        }
    }
    /* Holders recorded while the root table was full belong to no list, so
     * only the old walk over every frame can find them. */
    for (i = 0; g_unindexed != 0u && i < g_frames; i++) {
        uint32_t cur = g_head[i];
        uint32_t prev = RMAP_NONE;

        if (i == 0u) {
            g_stats.forget_scans++;
        }

        while (cur != RMAP_NONE) {
            uint32_t next = g_nodes[cur].next;

            if (g_nodes[cur].root_phys == root_phys) {
                if (prev == RMAP_NONE) {
                    g_head[i] = next;
                } else {
                    g_nodes[prev].next = next;
                }
                release_node(cur);
            } else {
                prev = cur;
            }
            cur = next;
        }
    }
    for (i = 0; i < VIBEOS_RMAP_CLAIMS; i++) {
        if (g_claims[i].n != 0u && g_claims[i].root == root_phys) {
            g_claims[i].forgotten = 1;
        }
    }
    /* The holders are gone, so no new claim on this root can succeed; wait for
     * the ones already taken. The caller frees this address space's page
     * tables as soon as this returns, and a reclaimer inside them is still
     * walking and writing (M-056). The lock is dropped for the wait - the
     * reclaimer needs it to let go. */
    while (claims_on(root_phys) != 0u) {
        if (spins == 0u) {
            g_stats.claim_waits++;
        }
        rmap_unlock();
        spins++;
        if (g_relax) {
            g_relax(spins);
        }
        rmap_lock();
    }
    rmap_unlock();
}

uint32_t vibeos_rmap_count(uint64_t frame_phys) {
    uint32_t idx, cur, n = 0;

    rmap_lock();
    idx = frame_index(frame_phys);
    if (idx == RMAP_NONE) {
        rmap_unlock();
        return 0;
    }
    for (cur = g_head[idx]; cur != RMAP_NONE; cur = g_nodes[cur].next) {
        n++;
    }
    rmap_unlock();
    return n;
}

uint32_t vibeos_rmap_holders(uint64_t frame_phys, vibeos_rmap_holder_t *out,
                             uint32_t max) {
    uint32_t idx, cur, n = 0;

    if (!out || max == 0u) {
        return 0;
    }
    rmap_lock();
    idx = frame_index(frame_phys);
    if (idx == RMAP_NONE) {
        rmap_unlock();
        return 0;
    }
    for (cur = g_head[idx]; cur != RMAP_NONE && n < max; cur = g_nodes[cur].next) {
        out[n].root_phys = g_nodes[cur].root_phys;
        out[n].va = g_nodes[cur].va;
        n++;
    }
    rmap_unlock();
    return n;
}
