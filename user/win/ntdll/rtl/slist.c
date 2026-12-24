/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Interlocked lists (docs/abi/windows.md W5).
 *
 * SLIST_HEADER on x64: the depth in the low sixteen bits, a sequence number
 * above it, and the first entry's address in the second half, whose low four
 * bits are not the address's. All sixteen bytes change at once, and the
 * sequence with every change, so an entry taken and put back in between is not
 * mistaken for one that never left. An entry popped may be read by another
 * thread that lost the race: its memory must stay readable, as Windows says. */

#include "rtl_internal.h"

static int slist_swap(volatile uint64_t *head, uint64_t *seen, uint64_t lo, uint64_t hi) {
    uint8_t done;

    __asm__ volatile("lock cmpxchg16b %1; sete %0"
                     : "=q"(done), "+m"(*(volatile unsigned __int128 *)head), "+a"(seen[0]), "+d"(seen[1])
                     : "b"(lo), "c"(hi) : "cc", "memory");
    return done;
}

/* A chain that is linked already, from `first` to `last`; the depth moves by
 * the count the caller gives. What was first before, or null. */
RTL_API uint64_t *RtlInterlockedPushListSListEx(volatile uint64_t *head, uint64_t *first, uint64_t *last,
                                                uint32_t count) {
    uint64_t seen[2] = { head[0], head[1] };

    do {
        *(volatile uint64_t *)last = seen[1] & ~15ull;
    } while (!slist_swap(head, seen, ((seen[0] & ~0xFFFFull) + 0x10000ull) | ((seen[0] + count) & 0xFFFFu),
                         (uint64_t)(uintptr_t)first | (seen[1] & 15u)));
    return (uint64_t *)(uintptr_t)(seen[1] & ~15ull);
}

RTL_API uint64_t *RtlInterlockedPushListSList(volatile uint64_t *head, uint64_t *first, uint64_t *last,
                                              uint32_t count) {
    return RtlInterlockedPushListSListEx(head, first, last, count);
}

RTL_API uint64_t *RtlInterlockedPushEntrySList(volatile uint64_t *head, uint64_t *entry) {
    return RtlInterlockedPushListSListEx(head, entry, entry, 1u);
}

RTL_API uint64_t *RtlInterlockedPopEntrySList(volatile uint64_t *head) {
    uint64_t seen[2] = { head[0], head[1] }, *first;

    do {
        first = (uint64_t *)(uintptr_t)(seen[1] & ~15ull);
        if (!first) {
            return 0;
        }
    } while (!slist_swap(head, seen, ((seen[0] & ~0xFFFFull) + 0x10000ull) | ((seen[0] - 1u) & 0xFFFFu),
                         *(volatile uint64_t *)first | (seen[1] & 15u)));
    return first;
}

RTL_API uint64_t *RtlInterlockedFlushSList(volatile uint64_t *head) {
    uint64_t seen[2] = { head[0], head[1] };

    do {
        if ((seen[1] & ~15ull) == 0u) {
            return 0;
        }
    } while (!slist_swap(head, seen, (seen[0] & ~0xFFFFull) + 0x10000ull, seen[1] & 15u));
    return (uint64_t *)(uintptr_t)(seen[1] & ~15ull);
}

RTL_API uint16_t RtlQueryDepthSList(const volatile uint64_t *head) {
    return (uint16_t)head[0];
}
