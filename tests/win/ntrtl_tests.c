/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The Rtl runtime of our ntdll on the host (docs/abi/windows.md W2): the
 * allocator, strings and code pages, the checksum and the generators.
 * The same C files are what ntdll.dll is built from; the five hooks they reach the
 * machine through are answered by ntrtl_host.c. Expected values come from
 * Microsoft's documentation of each function, or from a model written here
 * independently of the code, never from running the code and pasting what it
 * said. */

#include <stdlib.h>
#ifndef _WIN32
#include <unistd.h>
#endif

#include "ntrtl_test.h"

int g_fail;
int g_checks;

/* ---- the allocator --------------------------------------------------------------------- */

static void t_heap(void) {
    size_t total0, total, used0, largest, blocks;
    void *a, *b, *c, *big, *held[64];
    int i, calls;
    char local;

    /* Nothing has been asked for yet, so nothing has been taken: the heap is
     * memory obtained when needed, not an arena paid for at load. */
    CHECK(vibeos_rtl_heap_check(&total0) == 0 && total0 == 0 && g_host_pages_calls == 0,
          "a heap nobody has used holds no memory (%zu bytes, %d segments asked for)", total0,
          g_host_pages_calls);
    used0 = heap_used_bytes();

    a = vibeos_rtl_alloc(1);
    b = vibeos_rtl_alloc(100);
    c = vibeos_rtl_alloc(0);
    CHECK(a && b && c, "small allocations succeed, a zero-byte one included");
    CHECK(g_host_pages_calls == 1 && vibeos_rtl_heap_check(&total) == 0 &&
              total == VIBEOS_RTL_SEGMENT,
          "the first allocation takes one segment of the minimum size (%d, %zu)",
          g_host_pages_calls, total);
    CHECK(((uintptr_t)a & 15u) == 0 && ((uintptr_t)b & 15u) == 0 && ((uintptr_t)c & 15u) == 0,
          "blocks are 16-byte aligned");
    CHECK(a != b && b != c && a != c, "blocks are distinct");
    memset(a, 0xA1, 1);
    memset(b, 0xB2, 100);
    CHECK(((unsigned char *)b)[99] == 0xB2 && ((unsigned char *)a)[0] == 0xA1,
          "a block's bytes are its own: b did not overlap a");

    /* Freeing the middle one last must merge all three back with the tail. */
    vibeos_rtl_free(a);
    vibeos_rtl_free(c);
    vibeos_rtl_heap_stats(0, 0, &blocks);
    CHECK(blocks == 2, "two free blocks while b is held (%zu)", blocks);
    vibeos_rtl_free(b);
    vibeos_rtl_heap_stats(0, &largest, &blocks);
    CHECK(blocks == 1 && largest == VIBEOS_RTL_SEGMENT && heap_used_bytes() == used0,
          "everything free again is one block, the whole segment (%zu blocks)", blocks);

    /* A pointer that is not ours, a double free and an interior pointer change nothing. */
    a = vibeos_rtl_alloc(64);
    vibeos_rtl_free(&local);
    vibeos_rtl_free((char *)a + 16);
    vibeos_rtl_free(0);
    vibeos_rtl_free(a);
    vibeos_rtl_free(a);
    CHECK(heap_used_bytes() == used0 && vibeos_rtl_heap_check(0) == 0,
          "foreign, interior and double frees are ignored");

    /* More than a segment: the heap grows by what was asked, in 64 KiB pieces,
     * and a contiguous next segment joins the run before it. */
    calls = g_host_pages_calls;
    big = vibeos_rtl_alloc((size_t)3 << 20);
    CHECK(big && g_host_pages_calls == calls + 1 && vibeos_rtl_heap_check(&total) == 0 &&
              total == VIBEOS_RTL_SEGMENT + ((((size_t)3 << 20) + 16u + 0xFFFFu) & ~(size_t)0xFFFFu),
          "a request past what the heap holds is given a segment its size (%zu)", total);
    memset(big, 0x77, (size_t)3 << 20);
    vibeos_rtl_free(big);
    vibeos_rtl_heap_stats(0, &largest, &blocks);
    CHECK(blocks == 1 && largest == total, "two adjacent segments free are one block");

    /* A segment that is not adjacent: the address between them is nobody's,
     * though the bytes there look like an allocated block (ntrtl_host.c). */
    g_host_pages_gap = 0x10000u;
    c = vibeos_rtl_alloc(largest + 4096u);
    g_host_pages_gap = 0;
    CHECK(c && (uint8_t *)c - 16 == g_host_pages_last, "a new segment past a gap");
    CHECK(vibeos_rtl_size(g_host_pages_last - 16) == (size_t)-1 &&
              !RtlFreeHeap(vibeos_rtl_process_heap(), 0, g_host_pages_last - 16),
          "an address between two segments is not the heap's, whatever is written there");
    vibeos_rtl_free(c);
    vibeos_rtl_heap_stats(0, 0, &blocks);
    CHECK(blocks == 2 && vibeos_rtl_heap_check(&total) == 0 && heap_used_bytes() == used0,
          "two runs apart stay two free blocks, and all is given back");

    /* A segment below every other, right under the first: it joins the run
     * above it, and the walk of the heap still finds every block. */
    g_host_pages_below = 1;
    vibeos_rtl_heap_stats(0, &largest, 0);
    c = vibeos_rtl_alloc(largest + 4096u);
    g_host_pages_below = 0;
    vibeos_rtl_heap_check(&total);
    CHECK(c && g_host_pages_last == (uint8_t *)c - 16 && vibeos_rtl_heap_check(0) == 0,
          "a segment below the others is walked in its place (check %d)", vibeos_rtl_heap_check(0));
    vibeos_rtl_free(c);
    vibeos_rtl_heap_stats(0, 0, &blocks);
    CHECK(blocks == 2 && heap_used_bytes() == used0 && vibeos_rtl_heap_check(0) == 0,
          "and freed, it is one block with the run it touches");

    /* Out of memory: what the heap holds can still be had; more cannot. */
    g_host_pages_budget = 0;
    CHECK(vibeos_rtl_alloc(total) == 0, "with nothing more to be had, a request past the heap fails");
    a = vibeos_rtl_alloc(100);
    CHECK(a != 0, "and what it holds is still handed out");
    vibeos_rtl_free(a);
    g_host_pages_budget = (size_t)-1;
    CHECK(vibeos_rtl_alloc((size_t)-1) == 0 && vibeos_rtl_alloc(VIBEOS_RTL_ALLOC_MAX + 1u) == 0,
          "an absurd request fails without wrapping");

    for (i = 0; i < 64; i++) {
        held[i] = vibeos_rtl_alloc(1000 + (size_t)i);
        memset(held[i], i, 1000 + (size_t)i);
    }
    for (i = 0; i < 64; i++) {
        size_t n = 1000 + (size_t)i;

        CHECK(((unsigned char *)held[i])[0] == i && ((unsigned char *)held[i])[n - 1] == i,
              "block %d kept its contents beside 63 others", i);
    }
    for (i = 0; i < 64; i += 2) {
        vibeos_rtl_free(held[i]);
    }
    for (i = 1; i < 64; i += 2) {
        vibeos_rtl_free(held[i]);
    }
    vibeos_rtl_heap_stats(0, 0, &blocks);
    CHECK(heap_used_bytes() == used0 && blocks == 2 && vibeos_rtl_heap_check(0) == 0,
          "freed in an interleaved order, it coalesces fully");
}

/* ---- the heap, at length ----------------------------------------------------------------
 * Thousands of allocations, reallocations and frees of random sizes in a random
 * order, some large enough to make the heap grow and some with a gap before the
 * new segment, checked against a model kept here - which blocks are live, their
 * sizes and their contents - and against the heap's own walk of every block.
 * Lifted from msvcrt's tests of its own arena when msvcrt's malloc moved onto
 * this heap (W3 step 3). */

static uint64_t soak_next(uint64_t *r) {
    *r ^= *r << 13;
    *r ^= *r >> 7;
    *r ^= *r << 17;
    return *r;
}

static size_t soak_size(uint64_t *r) {
    switch (soak_next(r) % 200u) {
    case 0: return 0;
    case 1: return ((size_t)2 << 20) + (size_t)(soak_next(r) % (3u << 20));   /* grows the heap */
    case 2: case 3: case 4: case 5: case 6: case 7: case 8: case 9:
        return 1000u + (size_t)(soak_next(r) % 30000u);
    default: return 1u + (size_t)(soak_next(r) % 3000u);
    }
}

typedef struct {
    uint8_t *p;
    size_t n;
    uint8_t tag;
} soak_slot;

static void soak_fill(soak_slot *s) {
    size_t i;
    for (i = 0; i < s->n; i++) {
        s->p[i] = (uint8_t)(s->tag + i * 7u);
    }
}

static int soak_intact(const soak_slot *s, size_t n) {
    size_t i;
    for (i = 0; i < n; i++) {
        if (s->p[i] != (uint8_t)(s->tag + i * 7u)) {
            return 0;
        }
    }
    return 1;
}

static int soak_audit(const soak_slot *slots, int n) {
    int i, k;

    if (vibeos_rtl_heap_check(0) != 0) {
        return 0;
    }
    for (i = 0; i < n; i++) {
        if (!slots[i].p) {
            continue;
        }
        if (((uintptr_t)slots[i].p & 15u) != 0 || vibeos_rtl_size(slots[i].p) != slots[i].n ||
            !soak_intact(&slots[i], slots[i].n)) {
            return 0;
        }
        for (k = i + 1; k < n; k++) {
            if (slots[k].p && slots[i].p < slots[k].p + (slots[k].n ? slots[k].n : 1) &&
                slots[k].p < slots[i].p + (slots[i].n ? slots[i].n : 1)) {
                return 0;   /* two live blocks overlap */
            }
        }
    }
    return 1;
}

static void t_heap_soak(uint64_t seed, int ops) {
    static soak_slot slots[200];
    void *h = vibeos_rtl_process_heap();
    uint64_t r = seed;
    size_t used0 = heap_used_bytes();
    int i, allocs = 0, reallocs = 0, large = 0, grew0 = g_host_pages_calls, audits_ok = 1;

    memset(slots, 0, sizeof(slots));
    for (i = 0; i < ops; i++) {
        soak_slot *s = &slots[soak_next(&r) % 200u];
        unsigned what = (unsigned)(soak_next(&r) % 10u);

        g_host_pages_gap = (soak_next(&r) % 4u) == 0 ? 0x10000u : 0;
        if (!s->p && what < 8) {
            size_t n = soak_size(&r);
            uint8_t *p = RtlAllocateHeap(h, what == 7 ? 0x8u : 0u, n);

            if (p) {
                size_t k;
                for (k = 0; what == 7 && k < n; k++) {
                    if (p[k]) {
                        CHECK(0, "seed 0x%llx op %d: HEAP_ZERO_MEMORY left a byte", (unsigned long long)seed, i);
                        break;
                    }
                }
                allocs++;
                large += n >= ((size_t)2 << 20);
                s->p = p;
                s->n = n;
                s->tag = (uint8_t)soak_next(&r);
                soak_fill(s);
            }
        } else if (s->p && what < 6) {
            size_t n = soak_size(&r), keep = n < s->n ? n : s->n;
            uint8_t *p = RtlReAllocateHeap(h, 0, s->p, n);

            reallocs++;
            if (p) {
                s->p = p;
                CHECK(soak_intact(s, keep), "seed 0x%llx op %d: a reallocation lost the contents",
                      (unsigned long long)seed, i);
                s->n = n;
                s->tag = (uint8_t)soak_next(&r);
                soak_fill(s);
            } else {
                CHECK(soak_intact(s, s->n), "seed 0x%llx op %d: a failed reallocation damaged the block",
                      (unsigned long long)seed, i);
            }
        } else if (s->p) {
            CHECK(RtlFreeHeap(h, 0, s->p), "seed 0x%llx op %d: a live block was refused", (unsigned long long)seed, i);
            s->p = 0;
        }
        if (i % 97 == 0 && audits_ok && !soak_audit(slots, 200)) {
            CHECK(0, "seed 0x%llx op %d: the heap disagrees with the model (check %d)",
                  (unsigned long long)seed, i, vibeos_rtl_heap_check(0));
            audits_ok = 0;
        }
    }
    g_host_pages_gap = 0;
    CHECK(soak_audit(slots, 200), "seed 0x%llx: the heap disagrees with the model at the end",
          (unsigned long long)seed);
    for (i = 0; i < 200; i++) {
        if (slots[i].p) {
            RtlFreeHeap(h, 0, slots[i].p);
        }
    }
    CHECK(heap_used_bytes() == used0 && vibeos_rtl_heap_check(0) == 0,
          "seed 0x%llx: everything given back (%zu bytes still used)", (unsigned long long)seed,
          heap_used_bytes() - used0);
    /* Large blocks were had, whether the heap grew for them now or an earlier
     * run had already made the room - t_heap is what asserts that it grows. */
    CHECK(allocs > ops / 10 && reallocs > ops / 20 && large > 0,
          "seed 0x%llx: the soak exercised the heap - %d allocations (%d large), %d reallocations, "
          "%d new segments", (unsigned long long)seed, allocs, large, reallocs, g_host_pages_calls - grew0);
}

/* HeapAlloc's family: Microsoft documents that HeapSize answers the size that
 * was requested, that HEAP_ZERO_MEMORY zeroes, and that HeapReAlloc keeps the
 * contents up to the smaller size. */
/* The process heap under the handle the program is given for it. */
void vibeos_rtl_process_heap_named(void *handle);
static void t_heap_named(void) {
    static uint64_t page[2];
    void *before = vibeos_rtl_process_heap(), *all[1] = { 0 }, *p;

    vibeos_rtl_process_heap_named(page);
    p = RtlAllocateHeap(page, 0, 40);
    CHECK(vibeos_rtl_process_heap() == page && RtlGetProcessHeaps(1, all) >= 1u && all[0] == page && p &&
              RtlSizeHeap(before, 0, p) == 40u && RtlFreeHeap(page, 0, p),
          "the process heap answers to the handle it was given");
    vibeos_rtl_process_heap_named(0);
}

static void t_heap_api(void) {
    void *h = vibeos_rtl_process_heap();
    size_t used0 = heap_used_bytes();
    uint8_t *a, *b, *z;
    int i, zero = 1;

    a = RtlAllocateHeap(h, 0, 0);
    CHECK(a && RtlSizeHeap(h, 0, a) == 0, "a zero-byte block is a block, of size zero");
    CHECK(RtlFreeHeap(h, 0, a), "and is freed");
    for (i = 1; i < 70; i++) {
        a = RtlAllocateHeap(h, 0, (size_t)i);
        if (!a || RtlSizeHeap(h, 0, a) != (size_t)i) {
            break;
        }
        RtlFreeHeap(h, 0, a);
    }
    CHECK(i == 70, "HeapSize is the size asked for, whatever the rounding (failed at %d)", i);
    z = RtlAllocateHeap(h, 0, 200);
    memset(z, 0xEE, 200);
    RtlFreeHeap(h, 0, z);
    z = RtlAllocateHeap(h, 0x8u /* HEAP_ZERO_MEMORY */, 200);
    for (i = 0; i < 200; i++) {
        zero &= z[i] == 0;
    }
    CHECK(zero, "HEAP_ZERO_MEMORY on a block that held 0xEE");
    for (i = 0; i < 200; i++) {
        z[i] = (uint8_t)i;
    }
    b = RtlReAllocateHeap(h, 0x8u, z, 300);
    zero = 1;
    for (i = 0; i < 200; i++) {
        zero &= b[i] == (uint8_t)i;
    }
    for (; i < 300; i++) {
        zero &= b[i] == 0;
    }
    CHECK(b && RtlSizeHeap(h, 0, b) == 300 && zero,
          "a reallocation keeps the contents and zeroes the growth when asked");
    z = RtlAllocateHeap(h, 0, 32);   /* right after it */
    CHECK(z > b && RtlReAllocateHeap(h, 0x10u /* IN_PLACE_ONLY */, b, 4000) == 0,
          "in place only: growth into a block in use is refused");
    CHECK(RtlFreeHeap(h, 0, z) && RtlReAllocateHeap(h, 0x10u, b, 4000) == b &&
              RtlSizeHeap(h, 0, b) == 4000 && b[199] == 199 && vibeos_rtl_heap_check(0) == 0,
          "and into free memory it is granted");
    CHECK(RtlReAllocateHeap(h, 0x10u, b, 290) == b && RtlSizeHeap(h, 0, b) == 290,
          "in place only: a shrink is the same block, its new size");
    CHECK(!RtlFreeHeap(h, 0, b + 16) && RtlSizeHeap(h, 0, b + 16) == (size_t)-1,
          "an interior pointer is refused and not freed");
    CHECK(RtlFreeHeap(h, 0, b) && !RtlFreeHeap(h, 0, b), "a double free is refused");
    CHECK(RtlFreeHeap(h, 0, 0), "freeing null succeeds");
    CHECK(heap_used_bytes() == used0 && vibeos_rtl_heap_check(0) == 0, "everything came back");
}

extern size_t g_host_pages_freed;

/* The entries of a heap: regions, blocks in use, free blocks; -1 if the walk
 * does not end as it should. */
static int walk(void *h, int *busy, int *freed) {
    vibeos_heap_entry_t e;
    int regions = 0, n;
    vibeos_ntstatus_t st = 0;

    *busy = *freed = 0;
    e.data = 0;
    for (n = 0; n < 100 && (st = RtlWalkHeap(h, &e)) == 0; n++) {
        if (e.flags & VIBEOS_HEAP_ENTRY_REGION) {
            regions++;
        } else if (e.flags & VIBEOS_HEAP_ENTRY_BUSY) {
            *busy += e.bytes == RtlSizeHeap(h, 0, e.data) ? 1 : 1000;
        } else {
            ++*freed;
        }
    }
    return (uint32_t)st == VIBEOS_STATUS_NO_MORE_ENTRIES ? regions : -1;
}

/* HeapCreate and its kin (WO-069). */
static void t_heaps(void) {
    void *own = vibeos_rtl_process_heap(), *h, *fixed, *all[4] = { 0, 0, 0, 0 };
    size_t used0 = heap_used_bytes(), freed0 = g_host_pages_freed;
    uint8_t *a, *b, *big;
    int busy, freed;

    h = RtlCreateHeap(0, 0, 0, 0, 0, 0);
    fixed = RtlCreateHeap(0, 0, 0x40000, 0x40000, 0, 0);
    CHECK(h && fixed && h != own && h != fixed && RtlGetProcessHeaps(4, all) == 3 && all[0] == own &&
              (all[1] == h || all[2] == h) && all[3] == 0, "two heaps beside the process's");
    a = RtlAllocateHeap(h, 0, 100);
    CHECK(a && heap_used_bytes() == used0 && RtlSizeHeap(h, 0, a) == 100 &&
              RtlSizeHeap(own, 0, a) == (size_t)-1 && !RtlFreeHeap(own, 0, a) && !RtlFreeHeap(fixed, 0, a),
          "a block belongs to the heap it came from and to no other");
    b = RtlAllocateHeap(h, 0, 200);
    CHECK(RtlFreeHeap(h, 0, a) && walk(h, &busy, &freed) == 1 && busy == 1 && freed == 2,
          "a walk finds its region, the block in use and the two free ones (%d, %d)", busy, freed);
    g_host_pages_gap = 0x10000u;
    big = RtlAllocateHeap(h, 0, 0x300000);
    g_host_pages_gap = 0;
    CHECK(big && walk(h, &busy, &freed) == 2 && busy == 2 && RtlValidateHeap(h, 0, 0) && RtlValidateHeap(h, 0, b),
          "and the region it grew by");
    CHECK(RtlAllocateHeap(fixed, 0, 0x40000) == 0 && RtlAllocateHeap(fixed, 0, 0x30000) != 0 &&
              RtlAllocateHeap(fixed, 0, 0x20000) == 0, "a heap with a maximum does not grow past it");
    CHECK(RtlLockHeap(h) && RtlLockHeap(h) && RtlAllocateHeap(h, 0, 8) && RtlUnlockHeap(h) && RtlUnlockHeap(h) &&
              !RtlUnlockHeap(h), "who holds the lock goes on allocating, and it is given up once per taking");
    CHECK(RtlLockHeap(h), "locked");
    {
        void *me = g_host_thread;

        g_host_thread = (char *)me + 1;
        CHECK(!RtlUnlockHeap(h), "another thread cannot give it up");
        g_host_thread = me;
    }
    CHECK(RtlUnlockHeap(h), "its holder can");
    CHECK(RtlDestroyHeap(own) == own && RtlDestroyHeap(h) == 0 && RtlDestroyHeap(h) == h &&
              g_host_pages_freed - freed0 == ((size_t)1 << 20) + 0x310000u,
          "a heap is destroyed once, with all its memory; the process's never (%zu)", g_host_pages_freed - freed0);
    CHECK(RtlAllocateHeap(h, 0, 8) == 0 && !RtlValidateHeap(h, 0, 0) && !RtlLockHeap(h),
          "and is no heap after that");
    CHECK(RtlDestroyHeap(fixed) == 0 && RtlGetProcessHeaps(0, 0) == 1 && heap_used_bytes() == used0,
          "the process's heap alone again, untouched");
    CHECK(RtlCreateHeap(0x40000u, 0, 0, 0, 0, 0) == 0, "executable blocks are refused, not left unexecutable");
}

/* The pairs Wine's ntdll/tests/error.c checks on Windows. */
static void t_dos_error(void) {
    CHECK(RtlNtStatusToDosError(0) == 0, "success is no error");
    CHECK(RtlNtStatusToDosError((int32_t)0xC0000046u) == 288u, "MUTANT_NOT_OWNED: ERROR_NOT_OWNER");
    CHECK(RtlNtStatusToDosError((int32_t)0xC0000034u) == 2u,
          "OBJECT_NAME_NOT_FOUND: ERROR_FILE_NOT_FOUND");
    CHECK(RtlNtStatusToDosError(0x40000000) == 698u,
          "OBJECT_NAME_EXISTS: ERROR_OBJECT_NAME_EXISTS");
    CHECK(RtlNtStatusToDosError((int32_t)0xC0000018u) == 487u &&
              RtlNtStatusToDosError((int32_t)0xC00000A0u) == 487u &&
              RtlNtStatusToDosError((int32_t)0xC0000045u) == 87u,
          "the memory services': CONFLICTING_ADDRESSES and MEMORY_NOT_ALLOCATED are "
          "ERROR_INVALID_ADDRESS, INVALID_PAGE_PROTECTION ERROR_INVALID_PARAMETER");
    CHECK(RtlNtStatusToDosError((int32_t)0xD0000008u) == 6u, "0xD... is 0xC...");
    CHECK(RtlNtStatusToDosError((int32_t)0xC0070005u) == 5u, "facility 7: the low word");
    CHECK(RtlNtStatusToDosError((int32_t)0xE0001234u) == 0xE0001234u,
          "a customer status is itself");
    CHECK(RtlNtStatusToDosError((int32_t)0xC0FFEEEEu) == 317u,
          "an unmapped status: ERROR_MR_MID_NOT_FOUND");
}

/* ---- STRING, UNICODE_STRING ------------------------------------------------------------- */

static void t_init(void) {
    vibeos_astring_t as;
    vibeos_ustring_t us;
    vibeos_wchar_t w[8];
    static char longa[70000];
    static vibeos_wchar_t longw[40000];

    RtlInitString(&as, "abc");
    CHECK(as.Length == 3 && as.MaximumLength == 4 && as.Buffer && !strcmp(as.Buffer, "abc"),
          "RtlInitString: Length excludes the NUL, MaximumLength includes it");
    RtlInitString(&as, "");
    CHECK(as.Length == 0 && as.MaximumLength == 1, "an empty string has MaximumLength 1");
    RtlInitString(&as, 0);
    CHECK(as.Length == 0 && as.MaximumLength == 0 && as.Buffer == 0, "a NULL source gives an all-zero string");
    memset(longa, 'x', sizeof(longa) - 1);
    longa[sizeof(longa) - 1] = 0;
    RtlInitString(&as, longa);
    CHECK(as.Length == 0xFFFE && as.MaximumLength == 0xFFFF, "a string past 64 KiB is cut at 0xFFFE (%u, %u)",
          as.Length, as.MaximumLength);

    RtlInitUnicodeString(&us, wide(w, "abc"));
    CHECK(us.Length == 6 && us.MaximumLength == 8 && us.Buffer == w,
          "RtlInitUnicodeString counts bytes: 6 for three characters, 8 with the NUL");
    RtlInitUnicodeString(&us, wide(w, ""));
    CHECK(us.Length == 0 && us.MaximumLength == 2, "an empty wide string has MaximumLength 2");
    RtlInitUnicodeString(&us, 0);
    CHECK(us.Length == 0 && us.MaximumLength == 0 && us.Buffer == 0, "a NULL wide source gives an all-zero string");
    for (size_t i = 0; i < 39999; i++) {
        longw[i] = 'y';
    }
    longw[39999] = 0;
    RtlInitUnicodeString(&us, longw);
    CHECK(us.Length == 0xFFFC && us.MaximumLength == 0xFFFE, "a wide string past 32 K characters is cut at 0xFFFC (%u, %u)",
          us.Length, us.MaximumLength);
}

static void t_create_free(void) {
    size_t before = heap_used_bytes();
    vibeos_ustring_t u;
    vibeos_wchar_t w[16];

    memset(&u, 0xEE, sizeof(u));
    CHECK(RtlCreateUnicodeString(&u, wide(w, "Hello")) == 1, "create returns TRUE");
    CHECK(u.Length == 10 && u.MaximumLength == 12, "Length 10, MaximumLength 12 (%u, %u)", u.Length, u.MaximumLength);
    CHECK(u.Buffer != w && u.Buffer[5] == 0 && u.Buffer[0] == 'H' && u.Buffer[4] == 'o',
          "a terminated copy in a buffer of its own");
    RtlFreeUnicodeString(&u);
    CHECK(u.Length == 0 && u.MaximumLength == 0 && u.Buffer == 0, "free zeroes the string");
    CHECK(heap_used_bytes() == before, "and gives the buffer back");
    RtlFreeUnicodeString(&u);                  /* freeing the freed is harmless */

    CHECK(RtlCreateUnicodeString(&u, wide(w, "")) == 1 && u.Length == 0 && u.MaximumLength == 2 && u.Buffer[0] == 0,
          "an empty source gives an empty, terminated string");
    RtlFreeUnicodeString(&u);
    memset(&u, 0, sizeof(u));
    CHECK(RtlCreateUnicodeString(&u, 0) == 0, "a NULL source is refused");
    {
        static vibeos_wchar_t huge[40000];

        for (size_t i = 0; i < 39999; i++) huge[i] = 'z';
        CHECK(RtlCreateUnicodeString(&u, huge) == 0, "a source that cannot be a UNICODE_STRING is refused");
    }
    CHECK(heap_used_bytes() == before, "no refusal leaked");
}

static void t_duplicate(void) {
    size_t before = heap_used_bytes();
    vibeos_ustring_t src, dst;
    vibeos_wchar_t w[16];
    vibeos_ntstatus_t st;

    ustr(&src, w, "abc");
    memset(&dst, 0xEE, sizeof(dst));
    st = RtlDuplicateUnicodeString(0, &src, &dst);
    CHECK(st == 0 && dst.Length == 6 && dst.MaximumLength == 6 && dst.Buffer != w && !memcmp(dst.Buffer, w, 6),
          "flags 0: an exact copy, no terminator (%08x, %u/%u)", (unsigned)st, dst.Length, dst.MaximumLength);
    RtlFreeUnicodeString(&dst);

    st = RtlDuplicateUnicodeString(VIBEOS_RTL_DUPLICATE_UNICODE_STRING_NULL_TERMINATE, &src, &dst);
    CHECK(st == 0 && dst.Length == 6 && dst.MaximumLength == 8 && dst.Buffer[3] == 0 && dst.Buffer[2] == 'c',
          "NULL_TERMINATE: Length 6, MaximumLength 8, a NUL after the text");
    RtlFreeUnicodeString(&dst);

    src.Length = 0;
    memset(&dst, 0xEE, sizeof(dst));
    st = RtlDuplicateUnicodeString(VIBEOS_RTL_DUPLICATE_UNICODE_STRING_NULL_TERMINATE, &src, &dst);
    CHECK(st == 0 && dst.Length == 0 && dst.MaximumLength == 0 && dst.Buffer == 0,
          "an empty source needs no buffer unless asked for one");
    st = RtlDuplicateUnicodeString(VIBEOS_RTL_DUPLICATE_UNICODE_STRING_ALLOCATE_NULL_STRING, &src, &dst);
    CHECK(st == 0 && dst.Length == 0 && dst.MaximumLength == 0 && dst.Buffer != 0,
          "ALLOCATE_NULL_STRING gives an empty string a buffer");
    RtlFreeUnicodeString(&dst);
    st = RtlDuplicateUnicodeString(3, &src, &dst);
    CHECK(st == 0 && dst.Length == 0 && dst.MaximumLength == 2 && dst.Buffer && dst.Buffer[0] == 0,
          "both flags on an empty source: an empty, terminated string");
    RtlFreeUnicodeString(&dst);

    ustr(&src, w, "abc");
    CHECK(RtlDuplicateUnicodeString(4, &src, &dst) == (vibeos_ntstatus_t)VIBEOS_STATUS_INVALID_PARAMETER,
          "an unknown flag is STATUS_INVALID_PARAMETER");
    CHECK(RtlDuplicateUnicodeString(0, 0, &dst) == (vibeos_ntstatus_t)VIBEOS_STATUS_INVALID_PARAMETER,
          "a NULL source is STATUS_INVALID_PARAMETER");
    CHECK(RtlDuplicateUnicodeString(0, &src, 0) == (vibeos_ntstatus_t)VIBEOS_STATUS_INVALID_PARAMETER,
          "a NULL destination is STATUS_INVALID_PARAMETER");
    {
        static vibeos_wchar_t big[0x8000];

        src.Buffer = big;
        src.Length = 0xFFFE;
        src.MaximumLength = 0xFFFE;
        st = RtlDuplicateUnicodeString(VIBEOS_RTL_DUPLICATE_UNICODE_STRING_NULL_TERMINATE, &src, &dst);
        CHECK(st == (vibeos_ntstatus_t)VIBEOS_STATUS_NAME_TOO_LONG,
              "a terminator that would overflow MaximumLength is STATUS_NAME_TOO_LONG (%08x)", (unsigned)st);
    }
    CHECK(heap_used_bytes() == before, "nothing leaked");
}

/* RtlAnsiStringToUnicodeString: whole or not at all. */
/* ---- waiting on an address, and the locks made of it ---- */

extern void (*g_host_meanwhile)(void);
extern void *g_host_alerted[4];
extern unsigned g_host_alerts, g_host_waits;

static uint32_t g_word[2], g_far[0x1001];   /* 0x4000 bytes apart share a bucket */
static uint64_t g_once;

static void wake_other(void) { RtlWakeAddressAll(&g_far[0x1000]); }
static void wake_word(void) { RtlWakeAddressSingle(&g_word[0]); }
static void release_writer(void) { RtlReleaseSRWLockExclusive(g_word); }
static void release_reader(void) { RtlReleaseSRWLockShared(g_word); }
static void finish_once(void) { (void)RtlRunOnceComplete(&g_once, 0, (void *)(uintptr_t)0x40u); }

/* Two threads wait: the second's wait happens inside the first's, and both are
 * woken from inside that, longest wait first. */
static void second_waiter(void) {
    uint32_t zero = 0;

    g_host_thread = (void *)(uintptr_t)0x222u;
    g_host_meanwhile = wake_word;
    (void)RtlWaitOnAddress(&g_word[0], &zero, 4, 0);
    g_host_thread = (void *)(uintptr_t)0x111u;
}

static int32_t once_fn(uint64_t *once, void *parameter, void **context) {
    (void)once;
    *context = parameter;
    return parameter != 0;
}

static void t_wait_on_address(void) {
    uint32_t zero = 0, one = 1;
    void *was = g_host_thread, *ctx = 0;
    vibeos_ntstatus_t st;

    g_word[0] = g_word[1] = 0;
    g_host_waits = g_host_alerts = 0;
    CHECK(RtlWaitOnAddress(&g_word[0], &one, 4, 0) == 0 && g_host_waits == 0, "a value that moved is not waited for");
    CHECK(RtlWaitOnAddress(&g_word[0], &zero, 3, 0) == (vibeos_ntstatus_t)0xC000000Du, "three bytes are no size");
    g_host_meanwhile = wake_other;
    CHECK(RtlWaitOnAddress(&g_far[0], &zero, 4, 0) == 0x102 && g_host_waits == 1 && g_host_alerts == 0,
          "another address's wake is not this one's");
    g_host_meanwhile = wake_word;
    CHECK(RtlWaitOnAddress(&g_word[0], &zero, 4, 0) == 0 && g_host_alerts == 1 && g_host_alerted[0] == was,
          "a wake alerts the thread that waits");
    wake_word();
    CHECK(g_host_alerts == 1, "and nobody once it has left");
    g_host_alerts = 0;
    g_host_thread = (void *)(uintptr_t)0x111u;
    g_host_meanwhile = second_waiter;
    (void)RtlWaitOnAddress(&g_word[0], &zero, 4, 0);
    CHECK(g_host_alerts == 1 && g_host_alerted[0] == (void *)(uintptr_t)0x111u, "the longest wait ends first");
    g_host_thread = was;

    CHECK(RtlTryAcquireSRWLockShared(g_word) && RtlTryAcquireSRWLockShared(g_word) &&
              !RtlTryAcquireSRWLockExclusive(g_word), "two readers, and no writer beside them");
    RtlReleaseSRWLockShared(g_word);
    g_host_waits = g_host_alerts = 0;
    g_host_meanwhile = release_reader;
    RtlAcquireSRWLockExclusive(g_word);
    CHECK(g_host_waits == 1 && g_host_alerts == 1 && !RtlTryAcquireSRWLockShared(g_word) && !RtlTryAcquireSRWLockExclusive(g_word),
          "a writer waits for the last reader, and then has it alone");
    g_host_meanwhile = release_writer;
    RtlAcquireSRWLockShared(g_word);
    CHECK(g_host_waits == 2 && g_host_alerts == 2 && RtlTryAcquireSRWLockShared(g_word), "a reader waits for the writer, others with it");
    RtlReleaseSRWLockShared(g_word);
    RtlReleaseSRWLockShared(g_word);
    CHECK(g_word[0] == 0 && RtlTryAcquireSRWLockExclusive(g_word), "free again, the word is zero");
    RtlReleaseSRWLockExclusive(g_word);
    g_word[0] = 1u;
    RtlReleaseSRWLockExclusive(g_word);
    CHECK(g_word[0] == 0, "a one a program wrote itself is a lock held, and released it is zero");

    g_once = 0;
    CHECK(RtlRunOnceExecuteOnce(&g_once, once_fn, 0, &ctx) != 0 && g_once == 0, "a failure leaves it not begun");
    CHECK(RtlRunOnceExecuteOnce(&g_once, once_fn, (void *)(uintptr_t)0x30u, &ctx) == 0 && ctx == (void *)(uintptr_t)0x30u &&
              RtlRunOnceExecuteOnce(&g_once, once_fn, (void *)(uintptr_t)0x50u, &ctx) == 0 &&
              ctx == (void *)(uintptr_t)0x30u, "it runs once, and its context is kept");
    g_once = 0;
    CHECK(RtlRunOnceBeginInitialize(&g_once, 1u, &ctx) == (vibeos_ntstatus_t)0xC0000001u &&
              RtlRunOnceBeginInitialize(&g_once, 0, &ctx) == 0x103 &&
              RtlRunOnceBeginInitialize(&g_once, 2u, &ctx) == (vibeos_ntstatus_t)0xC000000Du,
          "asked only, begun, and not to be begun the other way as well");
    g_host_alerts = 0;
    g_host_meanwhile = finish_once;
    st = RtlRunOnceBeginInitialize(&g_once, 0, &ctx);
    CHECK(st == 0 && g_host_alerts == 1 && ctx == (void *)(uintptr_t)0x40u, "a second thread waits for the first and has its context");
    CHECK(RtlRunOnceComplete(&g_once, 0, 0) == (vibeos_ntstatus_t)0xC0000001u, "done is not done again");
    g_once = 0;
    CHECK(RtlRunOnceBeginInitialize(&g_once, 2u, &ctx) == 0x103 && RtlRunOnceBeginInitialize(&g_once, 2u, &ctx) == 0x103 &&
              RtlRunOnceComplete(&g_once, 2u, (void *)(uintptr_t)0x60u) == 0 &&
              RtlRunOnceComplete(&g_once, 2u, (void *)(uintptr_t)0x70u) != 0 && g_once == 0x62u,
          "two at it at once, and the first to finish counts");
}

static vibeos_rtl_resource_t g_res;

static void leave_resource(void) { RtlReleaseResource(&g_res); }

static void t_resource_lock(void) {
    void *was = g_host_thread;

    memset(&g_res, 0xAA, sizeof(g_res));
    RtlInitializeResource(&g_res);
    CHECK(RtlAcquireResourceShared(&g_res, 0) && RtlAcquireResourceShared(&g_res, 0) &&
              !RtlAcquireResourceExclusive(&g_res, 0), "readers keep a writer out");
    RtlReleaseResource(&g_res);
    g_host_waits = 0;
    g_host_meanwhile = leave_resource;
    CHECK(RtlAcquireResourceExclusive(&g_res, 1) && g_host_waits == 1, "who waits until the last has left");
    CHECK(RtlAcquireResourceShared(&g_res, 0) && RtlAcquireResourceExclusive(&g_res, 0), "and may take it again both ways");
    RtlReleaseResource(&g_res);
    RtlReleaseResource(&g_res);
    g_host_thread = (void *)(uintptr_t)0x777u;
    CHECK(!RtlAcquireResourceShared(&g_res, 0) && !RtlAcquireResourceExclusive(&g_res, 0), "another thread may not");
    g_host_thread = was;
    RtlReleaseResource(&g_res);
    RtlReleaseResource(&g_res);
    CHECK(g_res.active == 0 && RtlAcquireResourceExclusive(&g_res, 0), "let go once too often, it is still free");
    RtlReleaseResource(&g_res);
}

static void t_slist(void) {
    static uint64_t head[2] __attribute__((aligned(16))), item[8] __attribute__((aligned(16)));

    CHECK(RtlInterlockedPopEntrySList(head) == 0 && RtlInterlockedPushEntrySList(head, &item[0]) == 0, "empty, then one");
    item[2] = (uint64_t)(uintptr_t)&item[4];
    CHECK(RtlInterlockedPushListSList(head, &item[2], &item[4], 2) == &item[0] && RtlQueryDepthSList(head) == 3,
          "a chain goes in front whole");
    CHECK(RtlInterlockedPopEntrySList(head) == &item[2] && RtlInterlockedPopEntrySList(head) == &item[4] &&
              RtlInterlockedPopEntrySList(head) == &item[0] && RtlInterlockedPopEntrySList(head) == 0 &&
              RtlQueryDepthSList(head) == 0, "and comes out in its order");
    (void)RtlInterlockedPushEntrySList(head, &item[6]);
    CHECK(RtlInterlockedFlushSList(head) == &item[6] && RtlQueryDepthSList(head) == 0 && RtlInterlockedFlushSList(head) == 0,
          "flushed, it is empty");
}

static void t_ansi_to_unicode(void) {
    vibeos_astring_t a;
    vibeos_ustring_t u;
    vibeos_wchar_t room[4] = { 9, 9, 9, 9 };

    RtlInitAnsiString(&a, "a\x80z");
    CHECK(RtlAnsiStringToUnicodeString(&u, &a, 1) == 0 && u.Length == 6 && u.MaximumLength == 8 &&
              u.Buffer[0] == 'a' && u.Buffer[1] == 0x20ACu && u.Buffer[2] == 'z' && u.Buffer[3] == 0,
          "a string of its own, terminated");
    RtlFreeUnicodeString(&u);
    u.Buffer = room;
    u.MaximumLength = 6;
    CHECK((uint32_t)RtlAnsiStringToUnicodeString(&u, &a, 0) == VIBEOS_STATUS_BUFFER_OVERFLOW && u.Length == 6 &&
              room[0] == 9 && room[3] == 9, "no room for the terminator: nothing is written");
    u.MaximumLength = 8;
    CHECK(RtlAnsiStringToUnicodeString(&u, &a, 0) == 0 && room[1] == 0x20ACu && room[3] == 0, "and room for it");
}

static void t_compare(void) {
    vibeos_astring_t a, b;
    vibeos_ustring_t ua, ub;
    vibeos_wchar_t wa[16], wb[16];

    RtlInitString(&a, "abc");
    RtlInitString(&b, "abc");
    CHECK(RtlCompareString(&a, &b, 0) == 0, "equal strings compare 0");
    RtlInitString(&b, "abd");
    CHECK(RtlCompareString(&a, &b, 0) < 0 && RtlCompareString(&b, &a, 0) > 0, "c < d, and the reverse");
    RtlInitString(&b, "abcd");
    CHECK(RtlCompareString(&a, &b, 0) < 0 && RtlCompareString(&b, &a, 0) > 0,
          "a string that is a prefix of the other is the smaller");
    RtlInitString(&b, "ABC");
    CHECK(RtlCompareString(&a, &b, 0) > 0, "'a' > 'A' when case counts");
    CHECK(RtlCompareString(&a, &b, 1) == 0, "and equal when it does not");
    RtlInitString(&a, "\xE9");
    RtlInitString(&b, "\xC9");
    CHECK(RtlCompareString(&a, &b, 0) > 0 && RtlCompareString(&a, &b, 1) == 0,
          "case-insensitive comparison folds the code page's Latin-1 letters too");
    RtlInitString(&a, "\xF7");
    RtlInitString(&b, "\xD7");
    CHECK(RtlCompareString(&a, &b, 1) != 0, "the division sign is not a letter");
    a.Length = 0;
    b.Length = 0;
    CHECK(RtlCompareString(&a, &b, 1) == 0, "two empty strings are equal");
    RtlInitString(&a, "ab");
    RtlInitString(&b, "abXYZ");
    a.Length = 2;
    b.Length = 2;
    CHECK(RtlCompareString(&a, &b, 0) == 0, "only Length bytes are compared, not the terminator or beyond");

    ustr(&ua, wa, "abc");
    ustr(&ub, wb, "abc");
    CHECK(RtlCompareUnicodeString(&ua, &ub, 0) == 0, "equal wide strings compare 0");
    ustr(&ub, wb, "abd");
    CHECK(RtlCompareUnicodeString(&ua, &ub, 0) < 0 && RtlCompareUnicodeString(&ub, &ua, 0) > 0, "c < d");
    ustr(&ub, wb, "abcd");
    CHECK(RtlCompareUnicodeString(&ua, &ub, 0) < 0 && RtlCompareUnicodeString(&ub, &ua, 0) > 0, "prefix is smaller");
    ustr(&ub, wb, "ABC");
    CHECK(RtlCompareUnicodeString(&ua, &ub, 0) > 0 && RtlCompareUnicodeString(&ua, &ub, 1) == 0, "case flag");
    wa[0] = 0xE9;
    wb[0] = 0xC9;
    ua.Length = ub.Length = 2;
    CHECK(RtlCompareUnicodeString(&ua, &ub, 1) == 0 && RtlCompareUnicodeString(&ua, &ub, 0) > 0,
          "U+00E9 and U+00C9 differ by case");
    ua.Length = 3;      /* an odd byte length: the stray byte is not a character */
    ub.Length = 2;
    CHECK(RtlCompareUnicodeString(&ua, &ub, 1) > 0, "a longer length still sorts after, odd or not");
    wa[0] = 0x4E2D;
    wb[0] = 0x0041;
    ua.Length = ub.Length = 2;
    CHECK(RtlCompareUnicodeString(&ua, &ub, 0) > 0 && RtlCompareUnicodeString(&ub, &ua, 0) < 0,
          "code units compare as unsigned: U+4E2D > U+0041");
    wa[0] = 0x8000;
    wb[0] = 0x0001;
    CHECK(RtlCompareUnicodeString(&ua, &ub, 0) > 0, "and U+8000 is not negative");
}

static void t_upper(void) {
    char d[8];
    vibeos_astring_t src, dst;
    unsigned char in[] = {'a', 'z', 'A', '1', 0xE0, 0xFE, 0xF7, 0xFF};
    static const unsigned char want[] = {'A', 'Z', 'A', '1', 0xC0, 0xDE, 0xF7, 0x9F};
    unsigned i;

    src.Buffer = (char *)in;
    src.Length = sizeof(in);
    src.MaximumLength = sizeof(in);
    dst.Buffer = d;
    dst.Length = 0;
    dst.MaximumLength = sizeof(d);
    RtlUpperString(&dst, &src);
    CHECK(dst.Length == 8, "all eight bytes converted (%u)", dst.Length);
    for (i = 0; i < 8; i++) {
        CHECK((unsigned char)d[i] == want[i], "byte %u: %02x -> %02x, want %02x", i, in[i], (unsigned char)d[i], want[i]);
    }
    dst.MaximumLength = 3;
    dst.Length = 0;
    RtlUpperString(&dst, &src);
    CHECK(dst.Length == 3, "a destination smaller than the source takes what fits (%u)", dst.Length);
    in[0] = 0x9A;
    dst.MaximumLength = sizeof(d);
    RtlUpperString(&dst, &src);
    CHECK((unsigned char)d[0] == 0x8A, "Windows-1252's s caron goes up to S caron");
}

static void t_chars(void) {
    unsigned char text[] = {'A', 0x80, 0x9F, 0x81, 0xE9};
    unsigned char *p = text;
    unsigned c;

    CHECK(RtlUpcaseUnicodeChar('a') == 'A' && RtlUpcaseUnicodeChar('z') == 'Z' && RtlUpcaseUnicodeChar('A') == 'A',
          "ASCII letters");
    CHECK(RtlUpcaseUnicodeChar('@') == '@' && RtlUpcaseUnicodeChar('`') == '`' && RtlUpcaseUnicodeChar('{') == '{',
          "the characters beside the letters are untouched");
    CHECK(RtlUpcaseUnicodeChar(0xE0) == 0xC0 && RtlUpcaseUnicodeChar(0xFE) == 0xDE && RtlUpcaseUnicodeChar(0xE9) == 0xC9,
          "Latin-1 lower-case letters go up by 0x20");
    CHECK(RtlUpcaseUnicodeChar(0xF7) == 0xF7 && RtlUpcaseUnicodeChar(0xDF) == 0xDF && RtlUpcaseUnicodeChar(0xDF - 1) == 0xDE,
          "the division sign and sharp s have no upper case");
    CHECK(RtlUpcaseUnicodeChar(0xFF) == 0x178, "y diaeresis goes to U+0178");
    CHECK(RtlUpcaseUnicodeChar(0x3B1) == 0x391 && RtlUpcaseUnicodeChar(0x450) == 0x400 && RtlUpcaseUnicodeChar(0x561) == 0x531 &&
              RtlUpcaseUnicodeChar(0x1E01) == 0x1E00 && RtlUpcaseUnicodeChar(0xFF41) == 0xFF21,
          "Greek, Cyrillic, Armenian, Latin Extended Additional and full-width letters go up (WO-084)");
    CHECK(RtlUpcaseUnicodeChar(0x3C2) == 0x3C2 && RtlUpcaseUnicodeChar(0x131) == 0x131 && RtlUpcaseUnicodeChar(0xB5) == 0xB5 &&
              RtlUpcaseUnicodeChar(0x1E00) == 0x1E00,
          "a letter whose upper case is another letter's stays, as an upper case does between two lower");
    CHECK(RtlUpcaseUnicodeChar(0) == 0 && RtlUpcaseUnicodeChar(0xFFFF) == 0xFFFF && RtlUpcaseUnicodeChar(0x4E00) == 0x4E00,
          "a character with no case is unchanged");

    c = RtlAnsiCharToUnicodeChar(&p);
    CHECK(c == 'A' && p == text + 1, "ASCII, and the pointer advances by one");
    CHECK(RtlAnsiCharToUnicodeChar(&p) == 0x20AC, "0x80 is the euro sign");
    CHECK(RtlAnsiCharToUnicodeChar(&p) == 0x0178, "0x9F is Y diaeresis");
    CHECK(RtlAnsiCharToUnicodeChar(&p) == 0x0081, "0x81, undefined in 1252, maps to the control character");
    CHECK(RtlAnsiCharToUnicodeChar(&p) == 0x00E9 && p == text + 5, "0xE9 is Latin-1's e acute");
}

static void t_multibyte(void) {
    vibeos_wchar_t out[8];
    uint32_t n;
    vibeos_ntstatus_t st;

    memset(out, 0xEE, sizeof(out));
    n = 77;
    st = RtlMultiByteToUnicodeN(out, sizeof(out), &n, "ab\x80z", 4);
    CHECK(st == 0 && n == 8 && out[0] == 'a' && out[1] == 'b' && out[2] == 0x20AC && out[3] == 'z',
          "four bytes, four characters, ResultSize 8 bytes (%u)", n);
    CHECK(out[4] == 0xEEEE, "nothing is written past the converted text, and no NUL is added");

    memset(out, 0xEE, sizeof(out));
    st = RtlMultiByteToUnicodeN(out, 4, &n, "abcd", 4);
    CHECK(st == 0 && n == 4 && out[0] == 'a' && out[1] == 'b' && out[2] == 0xEEEE,
          "a destination of 4 bytes takes two characters and still succeeds (%08x, %u)", (unsigned)st, n);
    memset(out, 0xEE, sizeof(out));
    st = RtlMultiByteToUnicodeN(out, 5, &n, "abcd", 4);
    CHECK(st == 0 && n == 4 && out[2] == 0xEEEE, "an odd destination size is rounded down");
    st = RtlMultiByteToUnicodeN(out, 0, &n, "abcd", 4);
    CHECK(st == 0 && n == 0, "an empty destination takes nothing");
    st = RtlMultiByteToUnicodeN(0, 0, &n, "abcd", 4);
    CHECK(st == 0 && n == 8, "a NULL destination asks for the size: 8 bytes");
    st = RtlMultiByteToUnicodeN(out, sizeof(out), &n, "abcd", 0);
    CHECK(st == 0 && n == 0, "an empty source gives an empty result");
    st = RtlMultiByteToUnicodeN(out, sizeof(out), 0, "ab", 2);
    CHECK(st == 0 && out[1] == 'b', "ResultSize is optional");
    st = RtlMultiByteToUnicodeN(out, sizeof(out), &n, "\xFF\xA0\x9D", 3);
    CHECK(st == 0 && out[0] == 0x00FF && out[1] == 0x00A0 && out[2] == 0x009D, "the top of the table");
}

/* ---- memory, checksum, generators --------------------------------------------------------- */

static void t_memory_ulong(void) {
    uint32_t v[5] = {7, 7, 7, 9, 7};

    CHECK(RtlCompareMemoryUlong(v, 20, 7) == 12, "three matching words are 12 bytes");
    CHECK(RtlCompareMemoryUlong(v, 8, 7) == 8, "all of a shorter range");
    CHECK(RtlCompareMemoryUlong(v, 10, 7) == 8, "a Length that is not a multiple of four is rounded down");
    CHECK(RtlCompareMemoryUlong(v, 3, 7) == 0 && RtlCompareMemoryUlong(v, 0, 7) == 0, "under one word: 0");
    CHECK(RtlCompareMemoryUlong(v, 20, 8) == 0, "no match at the first word: 0");
    CHECK(RtlCompareMemoryUlong(v + 3, 8, 9) == 4, "starts where it is told");
    {
        uint8_t raw[12] = {0};
        uint32_t pat = 0x01020304u;

        memcpy(raw + 1, &pat, 4);
        memcpy(raw + 5, &pat, 4);
        CHECK(RtlCompareMemoryUlong(raw + 1, 8, pat) == 8, "unaligned source works on this host");
    }
}

static void t_crc(void) {
    const uint8_t digits[] = "123456789";
    uint32_t part;

    CHECK(RtlComputeCrc32(0, digits, 9) == 0xCBF43926u, "CRC-32 of \"123456789\" is 0xCBF43926 (%08x)",
          RtlComputeCrc32(0, digits, 9));
    CHECK(RtlComputeCrc32(0, (const uint8_t *)"a", 1) == 0xE8B7BE43u, "CRC-32 of \"a\"");
    CHECK(RtlComputeCrc32(0, (const uint8_t *)"abc", 3) == 0x352441C2u, "CRC-32 of \"abc\"");
    CHECK(RtlComputeCrc32(0, digits, 0) == 0, "nothing hashed leaves the initial value");
    CHECK(RtlComputeCrc32(0x12345678u, digits, 0) == 0x12345678u, "and a non-zero initial value too");
    part = RtlComputeCrc32(0, digits, 4);
    CHECK(RtlComputeCrc32(part, digits + 4, 5) == 0xCBF43926u, "continuing from the CRC of the first part");
    CHECK(RtlComputeCrc32(0, (const uint8_t *)"\0\0\0\0", 4) == 0x2144DF1Cu, "four zero bytes");
    CHECK(RtlComputeCrc32(0, digits, -1) == 0, "a negative length hashes nothing");
}

/* The documented generator, again, written differently from the code: the modulus
 * is 2^31 - 1, so the reduction folds the high bits onto the low ones instead of
 * dividing. */
static uint32_t model_uniform(uint32_t *seed) {
    uint64_t v = (uint64_t)*seed * 2147483629ull + 2147483587ull;   /* 0x7FFFFFED, 0x7FFFFFC3 */

    while (v >> 31) {
        v = (v & 0x7FFFFFFFull) + (v >> 31);
    }
    if (v == 0x7FFFFFFFull) {
        v = 0;
    }
    *seed = (uint32_t)v;
    return *seed;
}

static void t_random(void) {
    uint32_t s = 0, m = 0, r_s, r_m, tab[128], last;
    int i, k, bad;

    CHECK(RtlUniform(&s) == 0x7FFFFFC3u && s == 0x7FFFFFC3u, "RtlUniform(0) is the constant, and replaces the seed");
    s = 1;
    CHECK(RtlUniform(&s) == 0x7FFFFFB1u, "RtlUniform(1) is (0x7FFFFFED + 0x7FFFFFC3) mod 0x7FFFFFFF (%08x)", s);
    s = 0x7FFFFFFEu;
    r_s = RtlUniform(&s);
    m = 0x7FFFFFFEu;
    CHECK(r_s == model_uniform(&m), "the product does not wrap at 32 bits");

    bad = 0;
    for (k = 0; k < 3; k++) {
        s = m = (uint32_t)(k * 0x1234567u + 1u);
        for (i = 0; i < 2000; i++) {
            r_s = RtlUniform(&s);
            r_m = model_uniform(&m);
            if (r_s != r_m || s != m || r_s >= 0x7FFFFFFFu) {
                bad++;
            }
        }
    }
    CHECK(bad == 0, "6000 steps of RtlUniform agree with the model (%d differ)", bad);

    /* RtlRandom: Knuth's shuffle of RtlUniform's output through 128 slots, as
     * documented; the model keeps its own table. */
    vibeos_rtl_random_reset();
    s = m = 0x2468ACE1u;
    for (i = 0; i < 128; i++) {
        tab[i] = model_uniform(&m);
    }
    last = model_uniform(&m);
    bad = 0;
    for (i = 0; i < 1000; i++) {
        uint32_t pos = (uint32_t)(((uint64_t)last * 128u) / 0x7FFFFFFFu);

        last = tab[pos];
        tab[pos] = model_uniform(&m);
        r_s = RtlRandom(&s);
        if (r_s != last || s != m || r_s >= 0x7FFFFFFFu) {
            bad++;
        }
    }
    CHECK(bad == 0, "1000 results of RtlRandom agree with the shuffle model (%d differ)", bad);

    /* Same seed, same sequence after a reset; a different seed, a different one. */
    vibeos_rtl_random_reset();
    s = 99;
    r_s = RtlRandom(&s);
    vibeos_rtl_random_reset();
    m = 99;
    r_m = RtlRandom(&m);
    CHECK(r_s == r_m, "the same seed reproduces the sequence");
    vibeos_rtl_random_reset();
    m = 100;
    CHECK(RtlRandom(&m) != r_s, "a different seed does not");
    {
        int distinct = 0;

        vibeos_rtl_random_reset();
        s = 5;
        last = RtlRandom(&s);
        for (i = 0; i < 100; i++) {
            uint32_t n = RtlRandom(&s);

            distinct += n != last;
            last = n;
        }
        CHECK(distinct > 95, "successive results differ (%d of 100)", distinct);
    }
}

int main(void) {
    setvbuf(stdout, 0, _IONBF, 0);
#ifndef _WIN32
    alarm(30);   /* a second's work: a heap whose list closed on itself is a failure, not a wait */
#endif
    t_heap();
    t_heap_api();
    t_heap_named();
    t_heaps();
    t_heap_soak(0x5EED0001ull, 20000);
    t_heap_soak(0x9E3779B97F4A7C15ull, 20000);
    t_dos_error();
    t_init();
    t_create_free();
    t_duplicate();
    t_ansi_to_unicode();
    t_wait_on_address();
    t_resource_lock();
    t_slist();
    t_compare();
    t_upper();
    t_chars();
    t_multibyte();
    t_memory_ulong();
    t_crc();
    t_random();
    ntrtl_run_ip();
    ntrtl_run_system();
    ntrtl_run_console_input();
    printf("ntrtl: %d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
