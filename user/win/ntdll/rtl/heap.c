/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The allocator under the Rtl functions that allocate (docs/abi/windows.md W2,
 * W3 step 3).
 *
 * First-fit over a free list kept in address order, so that a free can merge
 * with both neighbours. Blocks are 16-byte aligned, headers 16 bytes. It is
 * deliberately the smallest thing that does not fragment itself to death, and
 * it sits behind vibeos_rtl_alloc / vibeos_rtl_free so that the Heap functions
 * below and everything else in Rtl share it.
 *
 * The memory comes in segments from vibeos_rtl_pages - NtAllocateVirtualMemory
 * in ntdll.dll, a pool on the host - when the free list has nothing that fits.
 * Until W3 it was a 512 KiB arena in ntdll's .bss, which every NT process paid
 * for in full before running a line and which no process could outgrow. A
 * segment is committed memory, made by the page fault when first touched, so a
 * process pays for what it reaches. A heap gives its segments back when it is
 * destroyed and not before: one that shrank would have to know a segment holds
 * nothing, and Windows' own process heap keeps what it reserved too.
 *
 * There is the process's heap, whose record is this file's, and those
 * RtlCreateHeap made (WO-069), whose record is at the start of their first
 * segment - so that its address, the handle, is on a 64 KiB boundary as
 * Windows' are. A handle is looked up, never believed.
 *
 * Two segments that happen to be adjacent are one run of memory, and a free
 * block may span the seam - the list cares about addresses, not about who
 * asked for them. What is "ours" is any address inside a segment.
 *
 * It locks itself (heap_lock): every entry point that reads or changes the
 * list or the segments holds it. This comment said for months that there was
 * one thread per process and so no lock, and threads arrived in W5 without
 * the lock; nothing had two threads allocating at once until FinalCommander,
 * whose Rust runtime runs ten, and one boot in three it died in
 * vibeos_rtl_alloc on a free-list link of 0x40 (docs/shell/s7.md step 3). */

#include "rtl_internal.h"

#define HDR      16u
#define MIN_BLK  32u
#define M_ALLOC  0x41425255524C4F00ull   /* any value that is unlikely by accident */
#define M_FREE   0x45454552464C4F43ull
/* An allocated block's magic carries in its low byte how many payload bytes
 * past the request it has - under MIN_BLK + 16, so a byte holds it - which is
 * how RtlSizeHeap answers with the size that was asked for, as Windows does. */
#define M_MASK   (~(uint64_t)0xFF)

typedef struct blk {
    size_t   size;     /* the whole block, header included */
    uint64_t magic;
} blk_t;

/* A free block keeps its list link in the first word of its payload. */
typedef struct freeblk {
    blk_t           h;
    struct freeblk *next;
} freeblk_t;

typedef struct {
    uint8_t *base;     /* the first block: past the heap's record, in its first segment */
    size_t size;       /* the bytes that are blocks */
} seg_t;

typedef struct heap {
    struct heap *next;     /* the heaps made, on g_heaps */
    seg_t *seg;            /* in address order, `cap` of them at most */
    uint32_t nseg, cap;
    size_t total;
    freeblk_t *free;
    void *own;             /* where the record is, and its segment's size: what is given back last */
    size_t own_size;
    volatile int lock;
    uint32_t depth;
    int unlocked;          /* HEAP_NO_SERIALIZE: RtlLockHeap holds nobody off */
    void *volatile owner;
} heap_t;

static seg_t g_seg[VIBEOS_RTL_SEGMENTS_MAX];
static heap_t g_process = { .seg = g_seg, .cap = VIBEOS_RTL_SEGMENTS_MAX };
/* What the program is given for it: a page of its own, private memory as the
 * handle of every other heap is. The record's address is ntdll's, and
 * VirtualQuery of it said "image" (WO-077). */
static void *g_process_handle;   /* set once, before a second thread (start.c) */
static heap_t *g_heaps;
static volatile int g_heaps_lock;

/* A spinning lock that gives the core away while it waits (vibeos_rtl_yield).
 * A heap's is held for a list walk at most by this file, and for as long as a
 * program likes by HeapLock - whose holder goes on allocating, so the thread
 * that has it takes it again. */
static void spin(volatile int *l) {
    while (__atomic_exchange_n(l, 1, __ATOMIC_ACQUIRE) != 0) {
        vibeos_rtl_yield();
    }
}

static void unspin(volatile int *l) {
    __atomic_store_n(l, 0, __ATOMIC_RELEASE);
}

static void heap_lock(heap_t *h) {
    void *me = vibeos_rtl_current_thread();

    if (__atomic_load_n(&h->owner, __ATOMIC_RELAXED) != me || h->depth == 0u) {
        spin(&h->lock);
        __atomic_store_n(&h->owner, me, __ATOMIC_RELAXED);
    }
    h->depth++;
}

static void heap_unlock(heap_t *h) {
    if (--h->depth == 0u) {
        __atomic_store_n(&h->owner, 0, __ATOMIC_RELAXED);
        unspin(&h->lock);
    }
}

/* The heap a handle names, or null. */
static heap_t *heap_of(const void *handle) {
    heap_t *h;

    if (handle == &g_process || (handle && handle == g_process_handle)) {
        return &g_process;
    }
    spin(&g_heaps_lock);
    for (h = g_heaps; h && h != handle; h = h->next) {
    }
    unspin(&g_heaps_lock);
    return h;
}

static int ours(const heap_t *h, const uint8_t *p) {
    uint32_t i;

    for (i = 0; i < h->nseg; i++) {
        if (p >= h->seg[i].base && (size_t)(p - h->seg[i].base) < h->seg[i].size) {
            return 1;
        }
    }
    return 0;
}

/* Put a free block on the list in its place, merging with whichever
 * neighbours it touches. */
static void insert_free(heap_t *h, freeblk_t *blk) {
    freeblk_t *prev = 0, *cur;

    blk->h.magic = M_FREE;
    for (cur = h->free; cur && cur < blk; prev = cur, cur = cur->next) {
    }
    blk->next = cur;
    if (prev) {
        prev->next = blk;
    } else {
        h->free = blk;
    }
    /* Merge forwards, then backwards: both neighbours may be free at once. */
    if (cur && (uint8_t *)blk + blk->h.size == (uint8_t *)cur) {
        blk->h.size += cur->h.size;
        blk->next = cur->next;
        cur->h.magic = 0;
    }
    if (prev && (uint8_t *)prev + prev->h.size == (uint8_t *)blk) {
        prev->h.size += blk->h.size;
        prev->next = blk->next;
        blk->h.magic = 0;
    }
}

/* A new segment for a block of `need` bytes: at least VIBEOS_RTL_SEGMENT, and
 * whole 64 KiB pieces, which is what Windows reserves in. 0 when the table or
 * the machine has no more to give. */
static int grow(heap_t *h, size_t need) {
    size_t bytes = need < VIBEOS_RTL_SEGMENT ? VIBEOS_RTL_SEGMENT
                                             : (need + 0xFFFFu) & ~(size_t)0xFFFFu;
    uint8_t *mem;
    uint32_t i;

    if (h->nseg == h->cap || (mem = vibeos_rtl_pages(bytes)) == 0) {
        return 0;
    }
    if (((uintptr_t)mem & 15u) != 0) {
        return 0;   /* the hook's promise; a block header would be misaligned */
    }
    for (i = h->nseg; i > 0 && h->seg[i - 1].base > mem; i--) {
        h->seg[i] = h->seg[i - 1];
    }
    h->seg[i].base = mem;
    h->seg[i].size = bytes;
    h->nseg++;
    h->total += bytes;
    ((freeblk_t *)mem)->h.size = bytes;
    insert_free(h, (freeblk_t *)mem);
    return 1;
}

/* What a request takes, header included, or 0 if no heap would hold it. */
static size_t need_of(size_t size) {
    size_t need;

    if (size > VIBEOS_RTL_ALLOC_MAX) {
        return 0;                         /* also keeps the rounding below from wrapping */
    }
    need = ((size + 15u) & ~(size_t)15u) + HDR;
    return need < MIN_BLK ? MIN_BLK : need;   /* a zero-byte request still gets its own block */
}

static void *heap_alloc(heap_t *h, size_t size) {
    freeblk_t *prev, *cur;
    size_t need = need_of(size);
    int grown = 0;

    /* A heap of a fixed size does not hold a block of nearly a megabyte,
     * however large it is: HeapCreate's documented limit on x64. */
    if (need == 0u || (h->cap == 1u && size >= VIBEOS_RTL_FIXED_ALLOC_MAX)) {
        return 0;
    }
    for (;;) {
        for (prev = 0, cur = h->free; cur; prev = cur, cur = cur->next) {
            if (cur->h.size < need) {
                continue;
            }
            if (cur->h.size - need >= MIN_BLK) {
                /* Split: the tail stays on the list in this block's place. */
                freeblk_t *rest = (freeblk_t *)((uint8_t *)cur + need);

                rest->h.size = cur->h.size - need;
                rest->h.magic = M_FREE;
                rest->next = cur->next;
                if (prev) {
                    prev->next = rest;
                } else {
                    h->free = rest;
                }
                cur->h.size = need;
            } else if (prev) {
                prev->next = cur->next;
            } else {
                h->free = cur->next;
            }
            cur->h.magic = M_ALLOC | (uint64_t)(cur->h.size - HDR - size);
            return (uint8_t *)cur + HDR;
        }
        /* Nothing fits: one new segment that does, and once - a second miss
         * would mean the segment was not what was asked for. */
        if (grown || !grow(h, need)) {
            return 0;
        }
        grown = 1;
    }
}

/* The header of the block `p` is the payload of, or null: inside a segment,
 * aligned, and allocated. */
static blk_t *block_of(const heap_t *h, const void *p) {
    const uint8_t *b = (const uint8_t *)p;
    blk_t *blk;

    if (!b || (((uintptr_t)b) & 15u) != 0 || !ours(h, b - HDR)) {
        return 0;                         /* not ours */
    }
    blk = (blk_t *)(uintptr_t)(b - HDR);
    if ((blk->magic & M_MASK) != M_ALLOC) {
        return 0;                         /* a double free, or an interior pointer */
    }
    return blk;
}

/* Give a block another size where it is, or 0: what it no longer needs is free
 * again, and what it needs more is taken from a free block right after it. */
static int heap_resize(heap_t *h, blk_t *blk, size_t size) {
    size_t need = need_of(size);

    if (need == 0u) {
        return 0;
    }
    if (need > blk->size) {
        freeblk_t *prev = 0, *cur, *after = (freeblk_t *)((uint8_t *)blk + blk->size);

        for (cur = h->free; cur && cur < after; prev = cur, cur = cur->next) {
        }
        if (cur != after || blk->size + cur->h.size < need) {
            return 0;
        }
        if (prev) {
            prev->next = cur->next;
        } else {
            h->free = cur->next;
        }
        blk->size += cur->h.size;
        cur->h.magic = 0;
    }
    if (blk->size - need >= MIN_BLK) {
        freeblk_t *rest = (freeblk_t *)((uint8_t *)blk + need);

        rest->h.size = blk->size - need;
        blk->size = need;
        insert_free(h, rest);
    }
    blk->magic = M_ALLOC | (uint64_t)(blk->size - HDR - size);
    return 1;
}

static size_t size_in(heap_t *h, const void *p) {
    const blk_t *blk;
    size_t n = (size_t)-1;

    heap_lock(h);
    blk = block_of(h, p);
    if (blk) {
        n = blk->size - HDR - (size_t)(blk->magic & 0xFFu);
    }
    heap_unlock(h);
    return n;
}

static int free_in(heap_t *h, void *p) {
    blk_t *blk;

    heap_lock(h);
    blk = block_of(h, p);
    if (blk) {
        insert_free(h, (freeblk_t *)blk);
    }
    heap_unlock(h);
    return blk != 0;
}

static void *alloc_in(heap_t *h, size_t size) {
    void *p;

    heap_lock(h);
    p = heap_alloc(h, size);
    heap_unlock(h);
    return p;
}

void *vibeos_rtl_alloc(size_t size) {
    return alloc_in(&g_process, size);
}

void vibeos_rtl_free(void *p) {
    (void)free_in(&g_process, p);
}

size_t vibeos_rtl_size(const void *p) {
    return size_in(&g_process, p);
}

/* Every block of every run of adjacent segments, walked by its headers: the
 * sizes add up to the run exactly, each block is allocated or free, the free
 * ones are on the list in address order and none sits beside another (it would
 * have merged). 0, or the number of the first rule broken. */
static int heap_check(const heap_t *h, size_t *total) {
    const freeblk_t *f = h->free;
    uint32_t i = 0;

    if (total) {
        *total = h->total;
    }
    while (i < h->nseg) {
        uint8_t *at = h->seg[i].base, *end = h->seg[i].base + h->seg[i].size;
        int last_free = 0;

        while (i + 1 < h->nseg && h->seg[i + 1].base == end) {
            end += h->seg[++i].size;   /* the next segment continues this run */
        }
        while (at < end) {
            const blk_t *b = (const blk_t *)at;

            if (b->size < MIN_BLK || (b->size & 15u) != 0 || b->size > (size_t)(end - at)) {
                return 1;
            }
            if (b->magic == M_FREE) {
                if ((const blk_t *)f != b) {
                    return 2;   /* a free block the list skips, or out of order */
                }
                if (last_free) {
                    return 3;   /* two free neighbours that did not merge */
                }
                f = f->next;
                last_free = 1;
            } else if ((b->magic & M_MASK) == M_ALLOC) {
                last_free = 0;
            } else {
                return 4;
            }
            at += b->size;
        }
        i++;
    }
    return f ? 5 : 0;   /* the list names a block no segment holds */
}

int vibeos_rtl_heap_check(size_t *total) {
    int r;

    heap_lock(&g_process);
    r = heap_check(&g_process, total);
    heap_unlock(&g_process);
    return r;
}

/* ---- Windows' heap functions ------------------------------------------------------ */

#define HEAP_ZERO_MEMORY           0x00000008u
#define HEAP_REALLOC_IN_PLACE_ONLY 0x00000010u
#define HEAP_CREATE_ENABLE_EXECUTE 0x00040000u

void *vibeos_rtl_process_heap(void) {
    return g_process_handle ? g_process_handle : &g_process;
}

void vibeos_rtl_process_heap_named(void *handle) {
    g_process_handle = handle;
}

/* RtlCreateHeap(Flags, HeapBase, ReserveSize, CommitSize, Lock, Parameters): a
 * heap of its own. One with a ReserveSize - HeapCreate's maximum - never holds
 * more than that; one without grows as the process heap does. Memory of the
 * caller's (HeapBase) and a heap whose blocks can be executed are refused, not
 * granted without what was asked for. */
RTL_API void *RtlCreateHeap(uint32_t flags, void *base, size_t reserve, size_t commit, void *lock,
                            void *parameters) {
    size_t bytes = VIBEOS_RTL_SEGMENT, record;
    uint32_t cap = VIBEOS_RTL_SEGMENTS_MAX;
    heap_t *h;

    (void)commit;
    (void)lock;
    (void)parameters;
    if (base || (flags & HEAP_CREATE_ENABLE_EXECUTE) || reserve > VIBEOS_RTL_ALLOC_MAX) {
        return 0;
    }
    if (reserve != 0u) {
        bytes = (reserve + 0xFFFFu) & ~(size_t)0xFFFFu;
        cap = 1;
    }
    h = (heap_t *)vibeos_rtl_pages(bytes);
    if (!h) {
        return 0;
    }
    record = (sizeof(heap_t) + cap * sizeof(seg_t) + 15u) & ~(size_t)15u;
    memset(h, 0, record);
    h->seg = (seg_t *)(h + 1);
    h->cap = cap;
    h->own = h;
    h->own_size = bytes;
    h->unlocked = (flags & 1u) != 0u;
    h->seg[0].base = (uint8_t *)h + record;
    h->seg[0].size = h->total = bytes - record;
    h->nseg = 1;
    ((freeblk_t *)h->seg[0].base)->h.size = h->total;
    insert_free(h, (freeblk_t *)h->seg[0].base);
    spin(&g_heaps_lock);
    h->next = g_heaps;
    g_heaps = h;
    unspin(&g_heaps_lock);
    return h;
}

/* The heap and every block in it. Null, or the handle that could not be
 * destroyed: the process's heap, or no heap's. */
RTL_API void *RtlDestroyHeap(void *heap) {
    heap_t **at, *h = 0;
    uint32_t i;

    spin(&g_heaps_lock);
    for (at = &g_heaps; *at; at = &(*at)->next) {
        if (*at == heap) {
            h = *at;
            *at = h->next;
            break;
        }
    }
    unspin(&g_heaps_lock);
    if (!h) {
        return heap;
    }
    for (i = 0; i < h->nseg; i++) {
        if (h->seg[i].base < (uint8_t *)h->own ||
            (size_t)(h->seg[i].base - (uint8_t *)h->own) >= h->own_size) {
            vibeos_rtl_pages_free(h->seg[i].base, h->seg[i].size);
        }
    }
    vibeos_rtl_pages_free(h->own, h->own_size);   /* the record goes with it */
    return 0;
}

/* The process's heap first, then the others; how many there are, however many
 * were asked for. */
RTL_API uint32_t RtlGetProcessHeaps(uint32_t count, void **heaps) {
    uint32_t n = 1;
    heap_t *h;

    if (count >= 1u && heaps) {
        heaps[0] = vibeos_rtl_process_heap();
    }
    spin(&g_heaps_lock);
    for (h = g_heaps; h; h = h->next, n++) {
        if (n < count && heaps) {
            heaps[n] = h;
        }
    }
    unspin(&g_heaps_lock);
    return n;
}

RTL_API vibeos_boolean_t RtlLockHeap(void *heap) {
    heap_t *h = heap_of(heap);

    if (h && !h->unlocked) {
        heap_lock(h);
    }
    return h != 0;
}

RTL_API vibeos_boolean_t RtlUnlockHeap(void *heap) {
    heap_t *h = heap_of(heap);

    if (h && h->unlocked) {
        return 1;
    }
    if (!h || __atomic_load_n(&h->owner, __ATOMIC_RELAXED) != vibeos_rtl_current_thread() ||
        h->depth == 0u) {
        return 0;   /* a lock this thread does not hold is not its to give up */
    }
    heap_unlock(h);
    return 1;
}

/* The block, or without one the whole heap. */
RTL_API vibeos_boolean_t RtlValidateHeap(void *heap, uint32_t flags, const void *p) {
    heap_t *h = heap_of(heap);
    int ok;

    (void)flags;
    if (!h) {
        return 0;
    }
    if (p) {
        return size_in(h, p) != (size_t)-1;
    }
    heap_lock(h);
    ok = heap_check(h, 0) == 0;
    heap_unlock(h);
    return (vibeos_boolean_t)ok;
}

/* RtlWalkHeap(Heap, Entry): the entry after the one given, the first if its
 * address is null. Each run of adjacent segments is a region, followed by its
 * blocks; STATUS_NO_MORE_ENTRIES after the last. */
RTL_API vibeos_ntstatus_t RtlWalkHeap(void *heap, vibeos_heap_entry_t *e) {
    heap_t *h = heap_of(heap);
    uint32_t i, next, region = 0;
    vibeos_ntstatus_t st = (vibeos_ntstatus_t)VIBEOS_STATUS_NO_MORE_ENTRIES;

    if (!h || !e) {
        return (vibeos_ntstatus_t)VIBEOS_STATUS_INVALID_PARAMETER;
    }
    heap_lock(h);
    for (i = 0; i < h->nseg; i = next, region++) {
        uint8_t *base = h->seg[i].base, *end = base + h->seg[i].size, *at;

        for (next = i + 1u; next < h->nseg && h->seg[next].base == end; next++) {
            end += h->seg[next].size;
        }
        if (e->data == 0) {
            e->data = base;      /* the next region, or the first */
            e->bytes = 0;
            e->overhead = 0;
            e->region_index = (uint8_t)region;
            e->flags = VIBEOS_HEAP_ENTRY_REGION;
            e->u.region.committed = (uint32_t)(end - base);
            e->u.region.uncommitted = 0;
            e->u.region.first = base + HDR;
            e->u.region.last = end;
            st = 0;
            break;
        }
        at = (uint8_t *)e->data;
        if (at < base || at >= end) {
            continue;
        }
        if (e->flags & VIBEOS_HEAP_ENTRY_REGION) {
            at = base;
        } else if ((size_t)(at - base) < HDR || (((uintptr_t)at) & 15u) != 0u) {
            st = (vibeos_ntstatus_t)VIBEOS_STATUS_INVALID_PARAMETER;
            break;
        } else {
            const blk_t *was = (const blk_t *)(const void *)(at - HDR);

            if ((was->magic != M_FREE && (was->magic & M_MASK) != M_ALLOC) ||
                was->size > (size_t)(end - (at - HDR))) {
                st = (vibeos_ntstatus_t)VIBEOS_STATUS_INVALID_PARAMETER;   /* freed and merged since */
                break;
            }
            at += was->size - HDR;
        }
        if (at < end) {
            const blk_t *b = (const blk_t *)(const void *)at;
            int busy = (b->magic & M_MASK) == M_ALLOC;
            size_t slack = busy ? (size_t)(b->magic & 0xFFu) : 0u;

            e->data = at + HDR;
            e->bytes = b->size - HDR - slack;
            e->overhead = (uint8_t)(HDR + slack);
            e->region_index = (uint8_t)region;
            e->flags = busy ? VIBEOS_HEAP_ENTRY_COMMITTED | VIBEOS_HEAP_ENTRY_BLOCK | VIBEOS_HEAP_ENTRY_BUSY : 0u;
            memset(&e->u, 0, sizeof(e->u));
            st = 0;
            break;
        }
        e->data = 0;   /* past this region's last block: the next one's own entry */
    }
    heap_unlock(h);
    return st;
}

RTL_API void *RtlAllocateHeap(void *heap, uint32_t flags, size_t size) {
    heap_t *h = heap_of(heap);
    void *p;

    if (!h) {
        return 0;
    }
    p = alloc_in(h, size);
    if (p && (flags & HEAP_ZERO_MEMORY)) {
        memset(p, 0, size);
    }
    return p;
}

RTL_API vibeos_boolean_t RtlFreeHeap(void *heap, uint32_t flags, void *p) {
    heap_t *h = heap_of(heap);

    (void)flags;
    if (!p) {
        return 1;                         /* freeing nothing succeeds */
    }
    return h && free_in(h, p);
}

RTL_API size_t RtlSizeHeap(void *heap, uint32_t flags, const void *p) {
    heap_t *h = heap_of(heap);

    (void)flags;
    return h ? size_in(h, p) : (size_t)-1;
}

/* The same block if it can have the size where it is; else a new one and a copy,
 * or nothing with HEAP_REALLOC_IN_PLACE_ONLY. Bytes past the old size are zero
 * when the caller asked for HEAP_ZERO_MEMORY. */
RTL_API void *RtlReAllocateHeap(void *heap, uint32_t flags, void *p, size_t size) {
    heap_t *h = heap_of(heap);
    size_t old;
    void *n = 0;

    if (!h || !p) {
        return 0;
    }
    heap_lock(h);
    old = size_in(h, p);
    if (old != (size_t)-1) {
        if (heap_resize(h, (blk_t *)(void *)((uint8_t *)p - HDR), size)) {
            n = p;
        } else if (!(flags & HEAP_REALLOC_IN_PLACE_ONLY) && (n = heap_alloc(h, size)) != 0) {
            memcpy(n, p, old < size ? old : size);
            (void)free_in(h, p);
        }
    }
    heap_unlock(h);
    if (n && (flags & HEAP_ZERO_MEMORY) && size > old) {
        memset((uint8_t *)n + old, 0, size - old);
    }
    return n;
}

void vibeos_rtl_heap_stats(size_t *free_bytes, size_t *largest, size_t *blocks) {
    freeblk_t *c;
    size_t f = 0, l = 0, n = 0;

    heap_lock(&g_process);
    for (c = g_process.free; c; c = c->next) {
        f += c->h.size;
        if (c->h.size > l) {
            l = c->h.size;
        }
        n++;
    }
    heap_unlock(&g_process);
    if (free_bytes) {
        *free_bytes = f;
    }
    if (largest) {
        *largest = l;
    }
    if (blocks) {
        *blocks = n;
    }
}
