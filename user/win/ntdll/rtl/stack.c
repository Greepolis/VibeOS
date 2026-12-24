/* SPDX-License-Identifier: GPL-3.0-or-later */
/* A stack made by the program and not by the kernel: a fiber's (WO-004). All of
 * it is committed, which here costs a page only when one is touched; the lowest
 * is no memory at all, so that running over it faults. */

#include "rtl_internal.h"

/* INITIAL_TEB. */
typedef struct {
    void *old_base, *old_limit, *base, *limit, *allocation;
} initial_teb_t;

/* RtlCreateUserStack(Commit, Reserve, ZeroBits, CommitAlign, ReserveAlign,
 * InitialTeb): zeroes for the program's own sizes, the reservation never under a
 * megabyte and whole 64 KiB. No arena answers ZeroBits (WO-001). */
RTL_API vibeos_ntstatus_t RtlCreateUserStack(size_t commit, size_t reserve, uint32_t zero_bits, size_t commit_align,
                                             size_t reserve_align, void *initial_teb) {
    initial_teb_t *t = (initial_teb_t *)initial_teb;
    uint8_t *at;

    if (commit_align == 0u || reserve_align == 0u) {
        return (vibeos_ntstatus_t)VIBEOS_STATUS_INVALID_PARAMETER;
    }
    if (zero_bits != 0u) {
        return (vibeos_ntstatus_t)VIBEOS_STATUS_NO_MEMORY;
    }
    if (commit == 0u || reserve == 0u) {
        /* SizeOfStackReserve and SizeOfStackCommit, which our header structure
         * does not name. */
        const uint8_t *nt = (const uint8_t *)RtlImageNtHeader(vibeos_rtl_image_base());

        if (reserve == 0u) {
            reserve = nt ? (size_t)rtl_rd64(nt, 24u + 72u) : 0u;
        }
        if (commit == 0u) {
            commit = nt ? (size_t)rtl_rd64(nt, 24u + 80u) : 0x1000u;
        }
    }
    if (commit > VIBEOS_RTL_ALLOC_MAX || reserve > VIBEOS_RTL_ALLOC_MAX ||
        commit_align > VIBEOS_RTL_ALLOC_MAX || reserve_align > VIBEOS_RTL_ALLOC_MAX) {
        return (vibeos_ntstatus_t)VIBEOS_STATUS_NO_MEMORY;
    }
    reserve = (reserve + reserve_align - 1u) & ~(reserve_align - 1u);
    commit = (commit + commit_align - 1u) & ~(commit_align - 1u);
    reserve = reserve < commit ? commit : reserve;
    reserve = reserve < 0x100000u ? 0x100000u : reserve;
    reserve = (reserve + 0xFFFFu) & ~(size_t)0xFFFFu;
    at = (uint8_t *)vibeos_rtl_pages(reserve);
    if (!at) {
        return (vibeos_ntstatus_t)VIBEOS_STATUS_NO_MEMORY;
    }
    vibeos_rtl_page_guard(at);
    t->old_base = t->old_limit = 0;
    t->base = at + reserve;
    t->limit = at + reserve - commit;
    t->allocation = at;
    return 0;
}

RTL_API void RtlFreeUserStack(void *allocation) {
    if (allocation) {
        vibeos_rtl_pages_free(allocation, 0);
    }
}
