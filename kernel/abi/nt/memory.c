/* SPDX-License-Identifier: GPL-3.0-or-later */
/* NT personality: virtual memory (docs/abi/windows.md W3 step 2).
 *
 * NtAllocateVirtualMemory and its Ex form, NtFreeVirtualMemory,
 * NtProtectVirtualMemory and NtQueryVirtualMemory, for the calling process.
 * Windows' model has two states
 * mmap never needed: address space *reserved* - set aside, no pages, no access -
 * and memory *committed* - promised, and made on first touch. Both are region
 * states (vibeos/vma.h); the page fault makes a committed page when it is
 * reached, as it always made the stack's.
 *
 * What is Windows' here and nowhere else: reservations at 64 KiB granularity,
 * commits by the page inside one, release only of a whole reservation by its
 * base, PAGE_* and back, MEMORY_BASIC_INFORMATION, and Windows 10's
 * placeholders (W3 step 10). Placing, releasing and
 * RLIMIT_AS are the address space's (kernel/abi/mem/umem.c), shared with mmap.
 *
 * Every call reads its arguments from the program before it takes the mm lock
 * and writes its answers after releasing it: a store into the program's memory
 * can fault into a path that takes that lock (ks_mm_lock).
 *
 * A guard page is one nobody may touch until somebody does (nt_guard_touched);
 * a system call given a buffer in one fails, and leaves the guard as it is.
 * Gaps, named: PAGE_NOCACHE is recorded and reported, not enforced.
 * MEM_TOP_DOWN places as any other request does. The arena is above four
 * gigabytes, so ZeroBits and a ceiling below that place in the eight megabytes
 * there are at the bottom (ks_low_arena), and are STATUS_NO_MEMORY when those
 * are full. MEM_LARGE_PAGES is STATUS_NOT_SUPPORTED. MEM_WRITE_WATCH stands on
 * the CPU's own mark of a store (vibeos_vmspace_written), so a decommitted page
 * forgets, and a service that fills a buffer marks the pages it stored into
 * rather than, as Windows, all of the buffer.
 *
 * Another process's memory (W7 step 1): every call takes a process handle
 * with the right Windows asks for, and holds that process's address space
 * for the call (nt_mm_get). NtRead/WriteVirtualMemory copy across. */

#include "nt_internal.h"
#include "vibeos/umem.h"
#include "vibeos/vmspace.h"

#define NT_PAGE_MODIFIERS (VIBEOS_NT_PAGE_GUARD | VIBEOS_NT_PAGE_NOCACHE | VIBEOS_NT_PAGE_WRITECOMBINE)
#define NT_PAGE_ROUND(x)  (((x) + 0xFFFull) & ~0xFFFull)

/* A placeholder's marks, kept in its allocation's protection above every
 * PAGE_* bit (the region layer carries alloc_prot without reading it):
 * PLACEHOLDER for an allocation that was made in one and may become one again,
 * FREE_PLACEHOLDER for one that is a placeholder now - reserved, no access,
 * filled only by replacing it. Never reported: NtQueryVirtualMemory masks
 * them off. */
#define NT_ALLOC_PLACEHOLDER      0x40000000u
#define NT_ALLOC_FREE_PLACEHOLDER 0x20000000u
#define NT_ALLOC_MARKS            (NT_ALLOC_PLACEHOLDER | NT_ALLOC_FREE_PLACEHOLDER)
/* And one for an allocation whose written pages NtGetWriteWatch tells. */
#define NT_ALLOC_WATCHED          0x04000000u
#define NT_PLACEHOLDER_FREE       (VIBEOS_NT_PAGE_NOACCESS | NT_ALLOC_MARKS)

/* A Windows protection as the region's, or -1 for one Windows refuses: exactly
 * one of the eight base values, at most one of the caching modifiers, and no
 * guard on a page nobody may touch. Whether the copy-on-write pair fits what it
 * is asked for is the caller's question. PAGE_GUARD's region allows nothing:
 * the first touch is what takes the guard away (WO-003). */
int nt_prot_to_region(uint32_t page, vibeos_prot_t *out) {
    const uint32_t base = page & 0xFFu;
    const vibeos_prot_t r = (vibeos_prot_t)(VIBEOS_PROT_READ | VIBEOS_PROT_USER);

    if ((page & ~(0xFFu | NT_PAGE_MODIFIERS)) != 0u || base == 0u || (base & (base - 1u)) != 0u ||
        ((page & VIBEOS_NT_PAGE_NOCACHE) && (page & VIBEOS_NT_PAGE_WRITECOMBINE)) ||
        (base == VIBEOS_NT_PAGE_NOACCESS && (page & NT_PAGE_MODIFIERS))) {
        return -1;
    }
    switch (base) {
    case VIBEOS_NT_PAGE_NOACCESS:
        *out = VIBEOS_PROT_NONE;
        break;
    case VIBEOS_NT_PAGE_READONLY:
        *out = r;
        break;
    case VIBEOS_NT_PAGE_READWRITE:
    case VIBEOS_NT_PAGE_WRITECOPY:
        *out = (vibeos_prot_t)(r | VIBEOS_PROT_WRITE);
        break;
    case VIBEOS_NT_PAGE_EXECUTE:   /* x86 cannot execute what it cannot read */
    case VIBEOS_NT_PAGE_EXECUTE_READ:
        *out = (vibeos_prot_t)(r | VIBEOS_PROT_EXEC);
        break;
    default:
        *out = (vibeos_prot_t)(r | VIBEOS_PROT_WRITE | VIBEOS_PROT_EXEC);
        break;
    }
    if (page & VIBEOS_NT_PAGE_GUARD) {
        *out = VIBEOS_PROT_NONE;
    }
    return 0;
}

static int nt_get64(uint64_t uptr, uint64_t *v);
static int nt_put64(uint64_t uptr, uint64_t v);

/* The page at `page` of the caller's process as `protect`, under its mm lock. */
static int nt_page_as(vibeos_procstate_t *ps, vibeos_vmspace_t *v, uint64_t page, uint32_t protect) {
    vibeos_prot_t prot = VIBEOS_PROT_NONE;

    if (nt_prot_to_region(protect, &prot) != 0 ||
        vibeos_vma_change(&ps->mm->vmas, page, 0x1000u, VIBEOS_VMA_CHANGE_PROT | VIBEOS_VMA_CHANGE_STATE,
                          prot, protect, VIBEOS_VMA_DEMAND) != 0) {
        return -1;
    }
    vibeos_umem_protect_vm(v, page, page + 0x1000u, prot);
    return 0;
}

/* The program touched `addr` and faulted: was it a guard page? The guard is
 * gone with the first touch. On the thread's own stack - between the TEB's
 * bounds - that is the stack growing, and nobody hears of it: the next page
 * down becomes the guard and the limit moves, until the page above the
 * reservation's last, which is the overflow. NT_GUARD_*. */
int nt_guard_touched(uint64_t addr) {
    const int me = ks_current();
    const uint64_t page = addr & ~0xFFFull, teb = ks_gs_get(me);
    vibeos_procstate_t *ps = ks_ps(me);
    vibeos_vmspace_t v = ks_vm(me);
    uint64_t top = 0, bottom = 0, ab;
    const vibeos_vma_t *r;
    int what = NT_GUARD_NONE;

    if (!ps) {
        return NT_GUARD_NONE;   /* a user task has one (code scanning #453) */
    }
    /* Read before the lock: a load from the program can fault. */
    if (nt_get64(teb + VIBEOS_TEB_STACK_BASE, &top) != 0 ||
        nt_get64(teb + VIBEOS_TEB_DEALLOCATION_STACK, &bottom) != 0) {
        top = 0;
    }
    ks_mm_lock(ps);
    r = vibeos_vma_find(&ps->mm->vmas, page);
    if (r && r->state == VIBEOS_VMA_RESERVED && nt_view_reserves(r)) {
        (void)nt_view_settle(&v, ps, page, page + 0x1000u);   /* committed through another view? */
        r = vibeos_vma_find(&ps->mm->vmas, page);
        ks_mm_unlock(ps);
        return r && r->state != VIBEOS_VMA_RESERVED ? NT_GUARD_GREW : NT_GUARD_NONE;
    }
    if (r && r->state != VIBEOS_VMA_RESERVED && (r->user_prot & VIBEOS_NT_PAGE_GUARD)) {
        const uint32_t was = r->user_prot;

        ab = r->alloc_base;
        if (r->state == VIBEOS_VMA_DEMAND && nt_page_as(ps, &v, page, was & ~VIBEOS_NT_PAGE_GUARD) == 0) {
            what = NT_GUARD_RAISE;
            if (bottom != 0u && page >= bottom && page < top) {
                r = page - bottom > 0x1000u ? vibeos_vma_find(&ps->mm->vmas, page - 0x1000u) : 0;
                what = r && r->alloc_base == ab && r->backing == VIBEOS_BACKING_ANON &&
                               nt_page_as(ps, &v, page - 0x1000u, was) == 0
                           ? NT_GUARD_GREW : NT_GUARD_OVERFLOW;
            }
        }
    }
    ks_mm_unlock(ps);
    if (what == NT_GUARD_GREW || what == NT_GUARD_OVERFLOW) {
        (void)nt_put64(teb + VIBEOS_TEB_STACK_LIMIT, page);
    }
    return what;
}

/* A service's buffer in a view whose section reserves: what another view has
 * had committed is there for the kernel's stores too. */
static int nt_view_reach(uint64_t base, uint64_t len) {
    const int me = ks_current();
    vibeos_procstate_t *ps = ks_ps(me);
    vibeos_vmspace_t v = ks_vm(me);
    const vibeos_vma_t *r;
    int view;

    if (!ps || len == 0u || len > ~0ull - 0xFFFull - base) {
        return 0;
    }
    ks_mm_lock(ps);
    r = vibeos_vma_find(&ps->mm->vmas, base);
    view = r && nt_view_reserves(r);
    if (view) {
        (void)nt_view_settle(&v, ps, base & ~0xFFFull, NT_PAGE_ROUND(base + len));
    }
    ks_mm_unlock(ps);
    return view;
}

int nt_stack_reach(uint64_t base, uint64_t len) {
    const uint64_t teb = ks_gs_get(ks_current());
    uint64_t top = 0, bottom = 0, page;
    int grew = 0;

    if (nt_view_reach(base, len)) {
        return 1;
    }
    /* The TEB judged by the machine's own question: nt_get64's would come
     * back here for a TEB that is not there. */
    if (len == 0u || !nt_user_there(teb, 0x1800u, 0) || nt_get64(teb + VIBEOS_TEB_STACK_BASE, &top) != 0 ||
        nt_get64(teb + VIBEOS_TEB_DEALLOCATION_STACK, &bottom) != 0 || base < bottom || base >= top ||
        len > top - base) {
        return 0;
    }
    /* From the top of the range down, as a frame is probed. */
    for (page = (base + len - 1u) & ~0xFFFull; page >= bottom && page + 0x1000u > base; page -= 0x1000u) {
        if (!nt_user_there(page, 1u, 0)) {
            if (nt_guard_touched(page) != NT_GUARD_GREW) {
                break;
            }
            grew = 1;
        }
    }
    return grew;
}

/* A page made a guard inside the calling thread's own stack is where the
 * stack ends from then on: what is below it is not the stack's until it has
 * grown back over the guard. */
static void nt_stack_guarded(nt_mm_t *m, uint64_t start, uint64_t end, uint64_t protect) {
    const uint64_t teb = ks_gs_get(ks_current());
    uint64_t top = 0, bottom = 0;

    if ((protect & VIBEOS_NT_PAGE_GUARD) && m->slot == ks_current() &&
        nt_get64(teb + VIBEOS_TEB_STACK_BASE, &top) == 0 &&
        nt_get64(teb + VIBEOS_TEB_DEALLOCATION_STACK, &bottom) == 0 && start >= bottom && end < top) {
        (void)nt_put64(teb + VIBEOS_TEB_STACK_LIMIT, end);
    }
}

/* What a protection lets a program do, for one asked for later to be compared
 * with: a view is never given more than it was mapped with. A copy-on-write
 * page is only ever read, as far as the section is concerned. */
static uint32_t nt_prot_access(uint32_t protect) {
    switch (protect & 0xFFu) {
    case VIBEOS_NT_PAGE_NOACCESS:
        return 0u;
    case VIBEOS_NT_PAGE_READONLY:
    case VIBEOS_NT_PAGE_WRITECOPY:
        return 1u;
    case VIBEOS_NT_PAGE_READWRITE:
        return 1u | 2u;
    case VIBEOS_NT_PAGE_EXECUTE_READWRITE:
        return 1u | 2u | 4u;
    default:
        return 1u | 4u;
    }
}

int nt_copies(uint32_t protect) {
    const uint32_t base = protect & 0xFFu;

    return base == VIBEOS_NT_PAGE_WRITECOPY || base == VIBEOS_NT_PAGE_EXECUTE_WRITECOPY;
}

/* May a page of `r` be made `protect`? 0, or the refusal. An image's pages may
 * always be written, each process its own copy; private memory has nobody to
 * copy from. */
static uint32_t nt_protect_allowed(const vibeos_vma_t *r, uint32_t protect) {
    const uint32_t want = nt_prot_access(protect);

    if (!nt_is_view(r)) {
        return nt_copies(protect) ? VIBEOS_STATUS_INVALID_PAGE_PROTECTION : 0u;
    }
    if (r->alloc_prot & VIBEOS_NT_ALLOC_IMAGE) {
        return 0u;
    }
    return (nt_prot_access(r->alloc_prot) & want) == want ? 0u : VIBEOS_STATUS_SECTION_PROTECTION;
}

/* A region's protection as Windows reports it: as it was spelled, if it was;
 * otherwise read from what the region allows - an image's pages, say, which
 * the loader mapped and nobody spelled. */
static uint32_t nt_protect_of(const vibeos_vma_t *r) {
    if (r->user_prot != 0u) {
        return r->user_prot;
    }
    if (!(r->prot & VIBEOS_PROT_USER)) {
        return VIBEOS_NT_PAGE_NOACCESS;
    }
    if (r->prot & VIBEOS_PROT_EXEC) {
        return (r->prot & VIBEOS_PROT_WRITE) ? VIBEOS_NT_PAGE_EXECUTE_READWRITE
                                              : VIBEOS_NT_PAGE_EXECUTE_READ;
    }
    return (r->prot & VIBEOS_PROT_WRITE) ? VIBEOS_NT_PAGE_READWRITE : VIBEOS_NT_PAGE_READONLY;
}

/* A writable page of an image is one a store copies: the file is not written. */
static uint32_t nt_image_protect(uint32_t p) {
    switch (p & 0xFFu) {
    case VIBEOS_NT_PAGE_READWRITE:
        return (p & ~0xFFu) | VIBEOS_NT_PAGE_WRITECOPY;
    case VIBEOS_NT_PAGE_EXECUTE_READWRITE:
        return (p & ~0xFFu) | VIBEOS_NT_PAGE_EXECUTE_WRITECOPY;
    default:
        return p;
    }
}

/* The protection of the page at `va`, in `r`: a copy-on-write page that has been
 * stored into is the process's own, and reported as what it is (WO-077). */
static uint32_t nt_page_protect(vibeos_vmspace_t *v, const vibeos_vma_t *r, uint64_t va) {
    const int image = (r->alloc_prot & VIBEOS_NT_ALLOC_IMAGE) != 0u;
    const uint32_t p = image ? nt_image_protect(nt_protect_of(r)) : nt_protect_of(r);

    /* An image's page is the process's from the start here, whatever it is
     * called, so what tells is whether anything was stored in it. */
    if (!nt_copies(p) || (image ? !vibeos_vmspace_written(v, va) : vibeos_vmspace_copy_pending(v, va))) {
        return p;
    }
    return (p & ~0xFFu) | ((p & 0xFFu) == VIBEOS_NT_PAGE_WRITECOPY ? VIBEOS_NT_PAGE_READWRITE
                                                                  : VIBEOS_NT_PAGE_EXECUTE_READWRITE);
}

/* Where the pages from `va` on that are protected as it is end, in `r`. */
static uint64_t nt_protect_run(vibeos_vmspace_t *v, const vibeos_vma_t *r, uint64_t va) {
    const uint64_t end = r->base + r->len;
    const uint32_t p = nt_page_protect(v, r, va);

    if (r->state == VIBEOS_VMA_RESERVED || !nt_copies(nt_image_protect(nt_protect_of(r)))) {
        return end;
    }
    do {
        va += 0x1000u;
    } while (va < end && nt_page_protect(v, r, va) == p);
    return va < end ? va : end;
}

/* Give the pages of one allocation the protection its regions were just given.
 * `mark`: whether its pages are to be copied or not as it says now - a file's
 * view had them marked when it was mapped - `shared`: whether they are the
 * section's own. */
static void nt_protect_pages(vibeos_vmspace_t *v, uint64_t start, uint64_t end, uint32_t protect,
                             vibeos_prot_t prot, int mark, int shared) {
    if (mark) {
        vibeos_umem_copied_vm(v, start, end, nt_copies(protect), shared);
    }
    vibeos_umem_protect_vm(v, start, end, prot);
}

/* The process a memory call is about, held for the call: its state, and its
 * address space - pinned, when it is another's, so an exit or an exec there
 * cannot free the tables under the call (W7 step 1). The handle must grant
 * `need`; the pseudo-handle for oneself grants everything. */
#define NT_PROCESS_VM_OPERATION    0x0008u
#define NT_PROCESS_VM_READ         0x0010u
#define NT_PROCESS_VM_WRITE        0x0020u
#define NT_PROCESS_QUERY_INFO      0x0400u

uint32_t nt_mm_get(uint64_t process, uint32_t need, nt_mm_t *m) {
    const int me = ks_current();
    uint32_t st, seq;
    int slot;

    if (me < 0 || !ks_id(me)->is_user) {
        return VIBEOS_STATUS_INVALID_HANDLE;
    }
    if (process == VIBEOS_NT_CURRENT_PROCESS) {
        m->ps = ks_ps(me);
        m->v = ks_vm(me);
        m->slot = me;
        m->seq = ks_seq(me);
        return m->ps ? VIBEOS_STATUS_SUCCESS : VIBEOS_STATUS_INVALID_HANDLE;
    }
    st = nt_process_ps_slot_get(process, need, &m->ps, &slot, &seq);
    if (st != VIBEOS_STATUS_SUCCESS) {
        return st;
    }
    m->pin = ks_aspace_pin(slot, seq, &m->v);
    if (m->pin < 0) {
        ks_procstate_put(m->ps);
        m->ps = 0;
        return VIBEOS_STATUS_PROCESS_IS_TERMINATING;
    }
    /* An exec gives the task its new state before its new address space: with
     * the state asked about still its own, the space pinned is that one's. */
    if (ks_ps(slot) != m->ps) {
        nt_mm_put(m);
        return VIBEOS_STATUS_PROCESS_IS_TERMINATING;
    }
    m->slot = slot;
    m->seq = seq;
    return VIBEOS_STATUS_SUCCESS;
}

void nt_mm_put(nt_mm_t *m) {
    if (m->pin >= 0) {
        ks_aspace_unpin(m->pin);
        ks_procstate_put(m->ps);
        m->pin = -1;
    }
}

/* Inside a handler that was given `m` and `process`. */
#define NT_MM_GET(need)                                  \
    do {                                                 \
        uint32_t mm_st_ = nt_mm_get(process, (need), m); \
        if (mm_st_ != VIBEOS_STATUS_SUCCESS) {           \
            return NT_STATUS(mm_st_);                    \
        }                                                \
        ps = m->ps;                                      \
    } while (0)

/* The address-space lock of the process a handle named. Its own is taken as
 * every Linux call takes it; another's ends on a signal, so the caller gets
 * back the hold nt_mm_get took instead of being killed in the middle of the
 * wait with it (M-323). 0, or nonzero when the wait was interrupted. */
int nt_mm_lock(vibeos_procstate_t *ps) {
    int me = ks_current();

    if (me >= 0 && ks_ps(me) == ps) {
        ks_mm_lock(ps);
        return 0;
    }
    return ks_mm_lock_other(ps);
}

static int nt_get64(uint64_t uptr, uint64_t *v) {
    return nt_copy_in(v, uptr, sizeof(*v));
}

static int nt_put64(uint64_t uptr, uint64_t v) {
    return nt_copy_out(uptr, &v, sizeof(v));
}

/* Where the allocation based at `ab` ends. Its regions are contiguous - a
 * decommitted range stays a reserved region - so this is the first address
 * past them. Under the mm lock. */
static uint64_t nt_alloc_end(vibeos_procstate_t *ps, uint64_t ab) {
    const vibeos_vma_t *r;
    uint64_t va = ab;

    while ((r = vibeos_vma_find(&ps->mm->vmas, va)) != 0 && r->alloc_base == ab) {
        va = r->base + r->len;
    }
    return va;
}

/* Does [start, end) lie wholly in regions of the allocation based at `ab`
 * (0: regions nobody allocated this way, an image's)? And is any of it only
 * reserved? Under the mm lock. */
static int nt_in_alloc(vibeos_procstate_t *ps, uint64_t start, uint64_t end, uint64_t ab,
                       int *reserved) {
    const vibeos_vma_t *r;
    uint64_t va = start;

    *reserved = 0;
    while (va < end) {
        r = vibeos_vma_find(&ps->mm->vmas, va);
        if (!r || r->alloc_base != ab) {
            return 0;
        }
        if (r->state == VIBEOS_VMA_RESERVED) {
            *reserved = 1;
        }
        va = r->base + r->len;
    }
    return 1;
}

int nt_fixed_ok(uint64_t base, uint64_t len) {
    uint64_t lo, hi;

    ks_low_arena(&lo, &hi);
    return ks_user_fixed_ok(base, len) || (base >= lo && base < hi && len <= hi - base);
}

/* Bounds an address below 2^(32 - ZeroBits), or, past 31, by the mask it is:
 * its highest bit and every one below. */
uint64_t nt_zero_bits_top(uint64_t zero_bits) {
    uint32_t i;

    if (zero_bits != 0u && zero_bits < 32u) {
        return (1ull << (32u - zero_bits)) - 1u;
    }
    for (i = 1; i < 64u; i *= 2u) {
        zero_bits |= zero_bits >> i;
    }
    return zero_bits;
}

/* The allocation request both services make, once their arguments are read:
 * the status, and on success the range in *start_out and *end_out.
 *
 * MEM_RESERVE - or MEM_COMMIT with no address, which reserves too - sets aside
 * [base rounded down to 64 KiB, end rounded up to a page) at the address given
 * or wherever there is room, as one allocation; with MEM_COMMIT its pages are
 * committed as well. MEM_COMMIT alone commits pages of an existing allocation,
 * by the page, and gives pages already committed the new protection, as
 * Windows does. MEM_RESET is a hint that the contents are not needed, and is
 * taken by keeping them: Windows promises nothing about them either way.
 *
 * MEM_RESERVE_PLACEHOLDER reserves a placeholder, and MEM_RESERVE |
 * MEM_REPLACE_PLACEHOLDER makes an allocation of one, in place and whole: the
 * address is its base, the size its size. */
static uint32_t nt_allocate(vibeos_procstate_t *ps, vibeos_vmspace_t *v, uint64_t want, uint64_t size,
                            uint32_t type, uint32_t protect, uint64_t zero_bits,
                            const nt_place_t *at, uint64_t *start_out, uint64_t *end_out) {
    vibeos_prot_t prot;
    nt_place_t under = *at;
    uint64_t start = 0, end = 0;
    uint32_t st = VIBEOS_STATUS_SUCCESS;
    int reserved;
    /* Private memory has nobody to copy from; a commit may be in a view. */
    const int copies = nt_copies(protect);
    const uint32_t watched = (type & VIBEOS_NT_MEM_WRITE_WATCH) ? NT_ALLOC_WATCHED : 0u;

    if (!(type & (VIBEOS_NT_MEM_COMMIT | VIBEOS_NT_MEM_RESERVE | VIBEOS_NT_MEM_RESET |
                  VIBEOS_NT_MEM_RESET_UNDO))) {
        return VIBEOS_STATUS_INVALID_PARAMETER;
    }
    /* A reset is a request of its own, never part of an allocation. */
    if ((type & (VIBEOS_NT_MEM_RESET | VIBEOS_NT_MEM_RESET_UNDO)) &&
        (type & (VIBEOS_NT_MEM_COMMIT | VIBEOS_NT_MEM_RESERVE))) {
        return VIBEOS_STATUS_INVALID_PARAMETER;
    }
    /* A placeholder is replaced by a reservation, committed or not; it is
     * made only as one, and nobody may touch it. Both at once is neither. */
    if (((type & VIBEOS_NT_MEM_REPLACE_PLACEHOLDER) && !(type & VIBEOS_NT_MEM_RESERVE)) ||
        ((type & VIBEOS_NT_MEM_RESERVE_PLACEHOLDER) &&
         ((type & (VIBEOS_NT_MEM_COMMIT | VIBEOS_NT_MEM_REPLACE_PLACEHOLDER)) ||
          !(type & VIBEOS_NT_MEM_RESERVE) || protect != VIBEOS_NT_PAGE_NOACCESS))) {
        return VIBEOS_STATUS_INVALID_PARAMETER;
    }
    if (type & VIBEOS_NT_MEM_LARGE_PAGES) {
        return VIBEOS_STATUS_NOT_SUPPORTED;
    }
    if ((type & VIBEOS_NT_MEM_WRITE_WATCH) && !(type & VIBEOS_NT_MEM_RESERVE)) {
        return VIBEOS_STATUS_INVALID_PARAMETER;   /* an allocation is watched from its start */
    }
    if (zero_bits > 21u && zero_bits < 32u) {
        return VIBEOS_STATUS_INVALID_PARAMETER_3;
    }
    if (size == 0u || size > ~0ull - 0xFFFFull - want) {
        return VIBEOS_STATUS_INVALID_PARAMETER;
    }
    if (!(type & (VIBEOS_NT_MEM_RESET | VIBEOS_NT_MEM_RESET_UNDO)) &&
        (nt_prot_to_region(protect, &prot) != 0 ||
         (copies && (want == 0u || (type & VIBEOS_NT_MEM_RESERVE))))) {
        return VIBEOS_STATUS_INVALID_PAGE_PROTECTION;
    }
    /* ZeroBits bounds where the kernel places an allocation (WO-001). An
     * address the caller names is not placed, and Wine's test asks that a
     * conflict there be a conflict whatever ZeroBits says (ntdll:virtual, W3
     * step 9). */
    if (zero_bits != 0u) {
        under.hi = nt_zero_bits_top(zero_bits);
        at = &under;
    }

    if (nt_mm_lock(ps) != 0) {
        return VIBEOS_STATUS_ALERTED;
    }
    if (type & (VIBEOS_NT_MEM_RESET | VIBEOS_NT_MEM_RESET_UNDO)) {
        start = want & ~0xFFFull;
        end = NT_PAGE_ROUND(want + size);
        {
            const vibeos_vma_t *r = vibeos_vma_find(&ps->mm->vmas, start);

            if (!r || !nt_in_alloc(ps, start, end, r->alloc_base, &reserved)) {
                st = VIBEOS_STATUS_CONFLICTING_ADDRESSES;   /* reserved pages may be: there is nothing to forget */
            }
        }
    } else if (type & VIBEOS_NT_MEM_REPLACE_PLACEHOLDER) {
        const int commit = (type & VIBEOS_NT_MEM_COMMIT) != 0u;
        const vibeos_vma_t *r;

        start = want & ~0xFFFull;
        end = NT_PAGE_ROUND(want + size);
        r = vibeos_vma_find(&ps->mm->vmas, start);
        /* Wine's order, which its test reads: nothing there, then not the
         * whole of what is there, then not a placeholder. */
        if (!r || r->backing != VIBEOS_BACKING_ANON) {
            st = VIBEOS_STATUS_INVALID_PARAMETER;
        } else if (r->alloc_base != start || nt_alloc_end(ps, start) != end) {
            st = VIBEOS_STATUS_CONFLICTING_ADDRESSES;
        } else if (!(r->alloc_prot & NT_ALLOC_FREE_PLACEHOLDER)) {
            st = VIBEOS_STATUS_INVALID_PARAMETER;
        } else if (vibeos_vma_change_alloc(&ps->mm->vmas, start, end - start,
                                           VIBEOS_VMA_CHANGE_PROT | VIBEOS_VMA_CHANGE_STATE |
                                               VIBEOS_VMA_CHANGE_ALLOC,
                                           commit ? prot : VIBEOS_PROT_NONE,
                                           commit ? protect : 0u,
                                           commit ? VIBEOS_VMA_DEMAND : VIBEOS_VMA_RESERVED,
                                           start, protect | NT_ALLOC_PLACEHOLDER | watched) != 0) {
            st = VIBEOS_STATUS_NO_MEMORY;
        }
    } else if (want == 0u || (type & VIBEOS_NT_MEM_RESERVE)) {
        const int commit = (type & VIBEOS_NT_MEM_COMMIT) != 0u;
        const uint32_t marks =
            watched | ((type & VIBEOS_NT_MEM_RESERVE_PLACEHOLDER) ? NT_ALLOC_MARKS : 0u);

        if (want != 0u) {
            start = want & ~(VIBEOS_NT_ALLOCATION_GRANULARITY - 1u);
            end = NT_PAGE_ROUND(want + size);
            if (!nt_fixed_ok(start, end - start)) {
                st = VIBEOS_STATUS_INVALID_PARAMETER_2;
            } else if (vibeos_umem_region_in(ps, start, end - start)) {
                st = VIBEOS_STATUS_CONFLICTING_ADDRESSES;
            }
        } else {
            end = NT_PAGE_ROUND(size);
            start = vibeos_umem_place_in(ps, end,
                                         at->align ? at->align : VIBEOS_NT_ALLOCATION_GRANULARITY,
                                         at->lo, at->hi ? at->hi : ~0ull);
            end += start;
            if (start == 0u) {
                st = VIBEOS_STATUS_NO_MEMORY;
            }
        }
        if (st == VIBEOS_STATUS_SUCCESS && !vibeos_umem_as_room(ps, end - start)) {
            st = VIBEOS_STATUS_NO_MEMORY;   /* RLIMIT_AS, the commit limit's stand-in */
        }
        if (st == VIBEOS_STATUS_SUCCESS && vibeos_vmspace_open_low(v, start, end) != 0) {
            st = VIBEOS_STATUS_NO_MEMORY;
        }
        if (st == VIBEOS_STATUS_SUCCESS &&
            vibeos_vma_insert_alloc(&ps->mm->vmas, start, end - start,
                                    commit ? prot : VIBEOS_PROT_NONE,
                                    commit ? protect : 0u,
                                    commit ? VIBEOS_VMA_DEMAND : VIBEOS_VMA_RESERVED,
                                    start, protect | marks) != 0) {
            st = VIBEOS_STATUS_NO_MEMORY;   /* the pool of regions is finite */
        }
    } else {
        const vibeos_vma_t *r;

        start = want & ~0xFFFull;
        end = NT_PAGE_ROUND(want + size);
        r = vibeos_vma_find(&ps->mm->vmas, start);
        if (r && r->alloc_base != 0u && nt_is_view(r) && nt_in_alloc(ps, start, end, r->alloc_base, &reserved)) {
            const int shared = r->backing == VIBEOS_BACKING_SHARED;
            const uint32_t kept = r->alloc_prot & (VIBEOS_NT_PAGE_NOCACHE | VIBEOS_NT_PAGE_WRITECOMBINE);

            /* A view is committed already, unless its section only reserves. Of
             * memory alone, committing again gives it the protection; of a file it is refused (WO-019). */
            st = !(r->alloc_prot & VIBEOS_NT_ALLOC_MEMORY_VIEW) ? VIBEOS_STATUS_ALREADY_COMMITTED
                                                                : nt_protect_allowed(r, protect);
            if (st == VIBEOS_STATUS_SUCCESS && reserved && nt_view_commit(v, ps, start, end) != 0) {
                st = VIBEOS_STATUS_NO_MEMORY;
            }
            if (st == VIBEOS_STATUS_SUCCESS &&
                vibeos_vma_change(&ps->mm->vmas, start, end - start, VIBEOS_VMA_CHANGE_PROT, prot,
                                  protect | kept /* how it is cached is the section's */,
                                  VIBEOS_VMA_DEMAND) != 0) {
                st = VIBEOS_STATUS_NO_MEMORY;
            }
            if (st == VIBEOS_STATUS_SUCCESS) {
                nt_protect_pages(v, start, end, protect, prot, 1, shared);
            }
        } else
        /* Inside one allocation of this personality's: an image's pages, or
         * address space nobody reserved, are not committed by asking - nor is
         * a placeholder, which only replacing fills. */
        if (!r || r->alloc_base == 0u ||
            (r->alloc_prot & NT_ALLOC_FREE_PLACEHOLDER) ||
            !nt_in_alloc(ps, start, end, r->alloc_base, &reserved)) {
            st = VIBEOS_STATUS_CONFLICTING_ADDRESSES;
        } else if (copies) {
            st = VIBEOS_STATUS_INVALID_PAGE_PROTECTION;
        } else if (vibeos_vma_change(&ps->mm->vmas, start, end - start,
                                     VIBEOS_VMA_CHANGE_PROT | VIBEOS_VMA_CHANGE_STATE, prot,
                                     protect, VIBEOS_VMA_DEMAND) != 0) {
            st = VIBEOS_STATUS_NO_MEMORY;
        } else {
            vibeos_umem_protect_vm(v, start, end, prot);   /* the pages already made */
        }
    }
    ks_mm_unlock(ps);
    *start_out = start;
    *end_out = end;
    return st;
}

uint32_t nt_alloc_rw(uint64_t size, uint64_t *base) {
    const nt_place_t anywhere = { 0u, 0u, 0u };
    int me = ks_current();
    vibeos_procstate_t *ps = me >= 0 ? ks_ps(me) : 0;
    vibeos_vmspace_t v;
    uint64_t start = 0, end = 0;
    uint32_t st;

    if (!ps) {
        return VIBEOS_STATUS_INVALID_HANDLE;
    }
    v = ks_vm(me);
    st = nt_allocate(ps, &v, 0u, size, VIBEOS_NT_MEM_RESERVE | VIBEOS_NT_MEM_COMMIT,
                     VIBEOS_NT_PAGE_READWRITE, 0u, &anywhere, &start, &end);
    *base = st == VIBEOS_STATUS_SUCCESS ? start : 0u;
    return st;
}

/* nt_alloc_rw and nt_free_alloc in the process `m` holds (W7 step 2: a
 * thread's TEB and stack made in another process). */
uint32_t nt_mm_alloc_rw(nt_mm_t *m, uint64_t size, uint64_t *base) {
    const nt_place_t anywhere = { 0u, 0u, 0u };
    uint64_t start = 0, end = 0;
    uint32_t st = nt_allocate(m->ps, &m->v, 0u, size, VIBEOS_NT_MEM_RESERVE | VIBEOS_NT_MEM_COMMIT,
                              VIBEOS_NT_PAGE_READWRITE, 0u, &anywhere, &start, &end);

    *base = st == VIBEOS_STATUS_SUCCESS ? start : 0u;
    return st;
}

uint32_t nt_mm_alloc_stack(nt_mm_t *m, uint64_t zero_bits, uint64_t reserve, uint64_t commit, uint64_t *base) {
    const nt_place_t anywhere = { 0u, 0u, 0u };
    uint64_t start = 0, end = 0, low, a, b;
    uint32_t st = nt_allocate(m->ps, &m->v, 0u, reserve, VIBEOS_NT_MEM_RESERVE,
                              VIBEOS_NT_PAGE_READWRITE, zero_bits, &anywhere, &start, &end);

    *base = 0u;
    if (st != VIBEOS_STATUS_SUCCESS) {
        return st;
    }
    low = end - commit;
    st = nt_allocate(m->ps, &m->v, low, commit, VIBEOS_NT_MEM_COMMIT, VIBEOS_NT_PAGE_READWRITE, 0u,
                     &anywhere, &a, &b);
    if (st == VIBEOS_STATUS_SUCCESS && low > start) {
        st = nt_allocate(m->ps, &m->v, low - 0x1000u, 0x1000u, VIBEOS_NT_MEM_COMMIT,
                         VIBEOS_NT_PAGE_READWRITE | VIBEOS_NT_PAGE_GUARD, 0u, &anywhere, &a, &b);
    }
    if (st != VIBEOS_STATUS_SUCCESS) {
        nt_mm_free(m, start, reserve);
        return st;
    }
    *base = start;
    return st;
}

/* A thread that ends takes its stack and its TEB with it, as on Windows; the
 * process going whole takes everything anyway. Nobody did until WO-120: a
 * process that waited on a hundred objects one after another ran out of
 * regions (kernel32:thread). Where they are is read from the TEB, which is the
 * program's to write, so only what begins an allocation of its own goes: not
 * the first thread's, which are the kernel's, nor a view. */
void nt_thread_memory_release(int slot) {
    const uint64_t teb = ks_gs_get(slot);
    vibeos_procstate_t *ps = ks_ps(slot);
    uint64_t at[2] = { 0u, teb }, was;
    uint32_t i;

    if (!ps || !ps->mm || slot != ks_current() || __atomic_load_n(&ps->exit_group, __ATOMIC_ACQUIRE) != 0u ||
        nt_get64(teb + VIBEOS_TEB_DEALLOCATION_STACK, &at[0]) != 0) {
        return;
    }
    was = ks_mm_lock_exiting(ps);
    for (i = 0; i < 2u; i++) {
        const vibeos_vma_t *r = at[i] ? vibeos_vma_find(&ps->mm->vmas, at[i]) : 0;
        uint64_t end;

        if (!r || r->alloc_base != at[i] || nt_is_view(r)) {
            continue;
        }
        end = nt_alloc_end(ps, at[i]);
        if (i == 0u || end - teb == VIBEOS_TEB_PAGES * 4096u) {
            (void)vibeos_umem_unmap(slot, ps, at[i], end);
        }
    }
    ks_mm_unlock_exiting(ps, was);
}

/* An allocation whose base or size could not be told to the caller is taken
 * back (#273): nobody else knows where it is, so a caller repeating the call
 * with a bad pointer would fill its address space with reservations it can
 * never release. Only a new allocation is undone - a commit inside one the
 * caller already holds leaves an address the caller knows. */
static void nt_allocate_undo(vibeos_procstate_t *ps, vibeos_vmspace_t *v, uint64_t want,
                             uint32_t type, uint64_t start, uint64_t end) {
    if ((type & (VIBEOS_NT_MEM_RESET | VIBEOS_NT_MEM_RESET_UNDO | VIBEOS_NT_MEM_REPLACE_PLACEHOLDER)) ||
        !(want == 0u || (type & VIBEOS_NT_MEM_RESERVE))) {
        return;
    }
    ks_mm_lock(ps);
    (void)vibeos_umem_unmap_vm(v, ps, start, end);
    ks_mm_unlock(ps);
}

void nt_mm_free(nt_mm_t *m, uint64_t base, uint64_t size) {
    if (base != 0u && nt_mm_lock(m->ps) == 0) {
        (void)vibeos_umem_unmap_vm(&m->v, m->ps, base, base + ((size + 0xFFFu) & ~0xFFFull));
        ks_mm_unlock(m->ps);
    }
}

void nt_free_alloc(uint64_t base, uint64_t size) {
    int me = ks_current();
    vibeos_procstate_t *ps = me >= 0 ? ks_ps(me) : 0;

    if (ps && base != 0u) {
        ks_mm_lock(ps);
        (void)vibeos_umem_unmap(me, ps, base, base + ((size + 0xFFFu) & ~0xFFFull));
        ks_mm_unlock(ps);
    }
}

/* NtAllocateVirtualMemory(ProcessHandle, BaseAddress, ZeroBits, RegionSize,
 * AllocationType, Protect). No placeholders here: they are the Ex form's. */
static long nt_allocate_virtual_memory_in(nt_mm_t *m, uint64_t process, uint64_t base_u, uint64_t zero_bits,
                                       uint64_t size_u, uint64_t type, uint64_t protect) {
    const uint32_t known = VIBEOS_NT_MEM_COMMIT | VIBEOS_NT_MEM_RESERVE | VIBEOS_NT_MEM_RESET |
                           VIBEOS_NT_MEM_TOP_DOWN | VIBEOS_NT_MEM_WRITE_WATCH |
                           VIBEOS_NT_MEM_RESET_UNDO | VIBEOS_NT_MEM_LARGE_PAGES;
    const nt_place_t anywhere = { 0u, 0u, 0u };
    vibeos_procstate_t *ps;
    uint64_t want = 0, size = 0, start, end;
    uint32_t st;

    NT_MM_GET(NT_PROCESS_VM_OPERATION);
    if (nt_get64(base_u, &want) != 0 || nt_get64(size_u, &size) != 0) {
        return NT_STATUS(VIBEOS_STATUS_ACCESS_VIOLATION);
    }
    if ((type & ~known) != 0u) {
        return NT_STATUS(VIBEOS_STATUS_INVALID_PARAMETER);
    }
    st = nt_allocate(ps, &m->v, want, size, (uint32_t)type, (uint32_t)protect, zero_bits, &anywhere,
                     &start, &end);
    if (st != VIBEOS_STATUS_SUCCESS) {
        return NT_STATUS(st);
    }
    nt_stack_guarded(m, start, end, protect);
    if (nt_put64(base_u, start) != 0 || nt_put64(size_u, end - start) != 0) {
        nt_allocate_undo(ps, &m->v, want, (uint32_t)type, start, end);
        return NT_STATUS(VIBEOS_STATUS_ACCESS_VIOLATION);
    }
    return NT_STATUS(VIBEOS_STATUS_SUCCESS);
}

/* NtAllocateVirtualMemoryEx's extended parameters into `at` and the attribute
 * flags, as Wine reads them: at most one of each type, and an address
 * requirement whose numbers Windows would accept - an alignment of a power of
 * two from 64 KiB, a floor at 64 KiB below the top, a ceiling that ends a page
 * above the floor. NUMA nodes and partitions are accepted and change nothing:
 * there is one of each. */
uint32_t nt_ext_params(uint64_t params_u, uint64_t count, nt_place_t *at, uint32_t *attributes,
                       uint32_t *machine) {
    const uint64_t limit = VIBEOS_NT_MAX_USER_ADDRESS + 1u;
    vibeos_nt_mem_ext_param_t p;
    vibeos_nt_mem_address_requirements_t a;
    uint32_t present = 0, t;
    uint64_t i;

    if (count == 0u) {
        return VIBEOS_STATUS_SUCCESS;
    }
    /* Six types can be given once each, so a seventh is a repeat. */
    if (params_u == 0u || count >= VIBEOS_NT_MEM_EXT_MAX) {
        return VIBEOS_STATUS_INVALID_PARAMETER;
    }
    if (!nt_user_ok(params_u, count * sizeof(p), 0)) {
        return VIBEOS_STATUS_ACCESS_VIOLATION;
    }
    for (i = 0; i < count; i++) {
        if (nt_copy_in(&p, (params_u + i * sizeof(p)),
                                sizeof(p)) != 0) {
            return VIBEOS_STATUS_ACCESS_VIOLATION;
        }
        t = (uint32_t)(p.type & VIBEOS_NT_MEM_EXT_TYPE_MASK);
        if (t == 0u || t >= VIBEOS_NT_MEM_EXT_MAX || (present & (1u << t))) {
            return VIBEOS_STATUS_INVALID_PARAMETER;
        }
        present |= 1u << t;
        if (t == VIBEOS_NT_MEM_EXT_ATTRIBUTE_FLAGS) {
            *attributes = (uint32_t)p.value;
        }
        if (t == VIBEOS_NT_MEM_EXT_IMAGE_MACHINE) {
            *machine = (uint32_t)p.value;
        }
        if (t != VIBEOS_NT_MEM_EXT_ADDRESS_REQUIREMENTS) {
            continue;
        }
        if (!nt_user_ok(p.value, sizeof(a), 0) ||
            nt_copy_in(&a, p.value, sizeof(a)) != 0) {
            return VIBEOS_STATUS_ACCESS_VIOLATION;
        }
        if (a.alignment != 0u && ((a.alignment & (a.alignment - 1u)) != 0u ||
                                  a.alignment < VIBEOS_NT_ALLOCATION_GRANULARITY)) {
            return VIBEOS_STATUS_INVALID_PARAMETER;
        }
        if (a.lowest_starting_address != 0u &&
            (a.lowest_starting_address >= limit ||
             (a.lowest_starting_address & (VIBEOS_NT_ALLOCATION_GRANULARITY - 1u)) != 0u)) {
            return VIBEOS_STATUS_INVALID_PARAMETER;
        }
        if (a.highest_ending_address != 0u &&
            (a.highest_ending_address > limit ||
             a.highest_ending_address <= a.lowest_starting_address ||
             ((a.highest_ending_address + 1u) & 0xFFFu) != 0u)) {
            return VIBEOS_STATUS_INVALID_PARAMETER;
        }
        at->lo = a.lowest_starting_address;
        at->hi = a.highest_ending_address;
        at->align = a.alignment;
    }
    return VIBEOS_STATUS_SUCCESS;
}

/* NtAllocateVirtualMemoryEx(ProcessHandle, BaseAddress, RegionSize,
 * AllocationType, PageProtection, ExtendedParameters, ParameterCount).
 *
 * NtAllocateVirtualMemory with placeholders and without ZeroBits, whose place
 * the address requirements take: where the kernel may put what it places, so
 * never with an address the caller names. The checks in Wine's order, which
 * its test reads (ntdll:virtual, W3 step 10).
 *
 * An ARM64EC attribute is refused, as on a machine that is not ARM64. */
static long nt_allocate_virtual_memory_ex_in(nt_mm_t *m, uint64_t process, uint64_t base_u, uint64_t size_u,
                                          uint64_t type, uint64_t protect, uint64_t params_u,
                                          uint64_t count) {
    const uint32_t known = VIBEOS_NT_MEM_COMMIT | VIBEOS_NT_MEM_RESERVE | VIBEOS_NT_MEM_RESET |
                           VIBEOS_NT_MEM_TOP_DOWN | VIBEOS_NT_MEM_WRITE_WATCH |
                           VIBEOS_NT_MEM_RESERVE_PLACEHOLDER | VIBEOS_NT_MEM_REPLACE_PLACEHOLDER;
    nt_place_t at = { 0u, 0u, 0u };
    vibeos_procstate_t *ps;
    uint64_t want = 0, size = 0, start, end;
    uint32_t st, attributes = 0, machine = 0;

    if ((st = nt_ext_params(params_u, count, &at, &attributes, &machine)) != VIBEOS_STATUS_SUCCESS) {
        return NT_STATUS(st);
    }
    if ((type & ~known) != 0u) {
        return NT_STATUS(VIBEOS_STATUS_INVALID_PARAMETER);
    }
    if (nt_get64(base_u, &want) != 0 || nt_get64(size_u, &size) != 0) {
        return NT_STATUS(VIBEOS_STATUS_ACCESS_VIOLATION);
    }
    if ((want != 0u && (at.lo != 0u || at.hi != 0u || at.align != 0u)) || size == 0u ||
        (attributes & VIBEOS_NT_MEM_EXT_EC_CODE)) {
        return NT_STATUS(VIBEOS_STATUS_INVALID_PARAMETER);
    }
    NT_MM_GET(NT_PROCESS_VM_OPERATION);
    st = nt_allocate(ps, &m->v, want, size, (uint32_t)type, (uint32_t)protect, 0u, &at, &start,
                     &end);
    if (st != VIBEOS_STATUS_SUCCESS) {
        return NT_STATUS(st);
    }
    if (nt_put64(base_u, start) != 0 || nt_put64(size_u, end - start) != 0) {
        nt_allocate_undo(ps, &m->v, want, (uint32_t)type, start, end);
        return NT_STATUS(VIBEOS_STATUS_ACCESS_VIOLATION);
    }
    return NT_STATUS(VIBEOS_STATUS_SUCCESS);
}

/* Give [start, end) of the allocation based at `ab` back, under the mm lock.
 * What is left keeps the allocation's protection; a part above the range is an
 * allocation of its own from then on, based at its first page, as Wine splits a
 * view - a part below keeps the base it had. */
static uint32_t nt_release(vibeos_vmspace_t *v, vibeos_procstate_t *ps, uint64_t start, uint64_t end,
                           uint64_t alloc_end, uint32_t alloc_prot) {
    if (vibeos_umem_unmap_vm(v, ps, start, end) != 0) {
        return VIBEOS_STATUS_NO_MEMORY;
    }
    /* The unmap cut a region at `end`, and the allocation's end was a
     * boundary already, so this splits nothing and cannot run out. */
    if (end < alloc_end &&
        vibeos_vma_change_alloc(&ps->mm->vmas, end, alloc_end - end, VIBEOS_VMA_CHANGE_ALLOC,
                                VIBEOS_PROT_NONE, 0u, VIBEOS_VMA_RESERVED, end, alloc_prot) != 0) {
        return VIBEOS_STATUS_NO_MEMORY;
    }
    return VIBEOS_STATUS_SUCCESS;
}

/* Make [start, end) of a placeholder's allocation a free placeholder of its
 * own: reserved, no access, based at `start`; what is above it is split off as
 * a release splits it. The region list first, then the pages, as decommit. */
static uint32_t nt_preserve(vibeos_vmspace_t *v, vibeos_procstate_t *ps, uint64_t start,
                            uint64_t end, uint64_t alloc_end, uint32_t alloc_prot) {
    uint64_t va;

    if (vibeos_vma_change_alloc(&ps->mm->vmas, start, end - start,
                                VIBEOS_VMA_CHANGE_PROT | VIBEOS_VMA_CHANGE_STATE |
                                    VIBEOS_VMA_CHANGE_ALLOC,
                                VIBEOS_PROT_NONE, 0u, VIBEOS_VMA_RESERVED, start,
                                NT_PLACEHOLDER_FREE) != 0 ||
        (end < alloc_end &&
         vibeos_vma_change_alloc(&ps->mm->vmas, end, alloc_end - end, VIBEOS_VMA_CHANGE_ALLOC,
                                 VIBEOS_PROT_NONE, 0u, VIBEOS_VMA_RESERVED, end,
                                 alloc_prot) != 0)) {
        return VIBEOS_STATUS_NO_MEMORY;
    }
    for (va = start; va != 0u && va < end; va += 4096ull) {
        uint64_t nx = vibeos_vmspace_next_table(v, va);   /* H-051: what is mapped, not the span */
        if (nx != va) {
            va = nx - 4096ull;
            continue;
        }
        (void)vibeos_vmspace_unmap(v, va);
    }
    ks_tlb_drain();
    return VIBEOS_STATUS_SUCCESS;
}

/* Join the free placeholders that begin at `start` and fill [start, end)
 * exactly into one - at least two of them, side by side. Under the mm lock. */
static uint32_t nt_coalesce(vibeos_procstate_t *ps, uint64_t start, uint64_t end) {
    const vibeos_vma_t *q;
    uint64_t va = start;
    uint32_t n = 0;

    while (va < end && (q = vibeos_vma_find(&ps->mm->vmas, va)) != 0 && q->alloc_base == va &&
           q->backing == VIBEOS_BACKING_ANON && (q->alloc_prot & NT_ALLOC_FREE_PLACEHOLDER)) {
        n++;
        va = nt_alloc_end(ps, va);
    }
    if (n < 2u || va != end) {
        return VIBEOS_STATUS_CONFLICTING_ADDRESSES;
    }
    if (vibeos_vma_change_alloc(&ps->mm->vmas, start, end - start, VIBEOS_VMA_CHANGE_ALLOC,
                                VIBEOS_PROT_NONE, 0u, VIBEOS_VMA_RESERVED, start,
                                NT_PLACEHOLDER_FREE) != 0) {
        return VIBEOS_STATUS_NO_MEMORY;
    }
    return VIBEOS_STATUS_SUCCESS;
}

/* NtFreeVirtualMemory(ProcessHandle, BaseAddress, RegionSize, FreeType).
 *
 * MEM_RELEASE gives back a whole allocation, named by its base with a size of
 * zero, or any range of pages inside one - which splits it, as Windows 10 and
 * Wine do. MEM_DECOMMIT gives back the pages of a range inside one, to the end
 * of it for a size of zero, and leaves the range reserved. With
 * MEM_PRESERVE_PLACEHOLDER a release of part or all of a placeholder's
 * allocation leaves a free placeholder where it was; MEM_COALESCE_PLACEHOLDERS
 * joins free placeholders side by side into one. The region list first, then
 * the pages, as munmap orders it. */
static long nt_free_virtual_memory_in(nt_mm_t *m, uint64_t process, uint64_t base_u, uint64_t size_u,
                                   uint64_t type) {
    vibeos_procstate_t *ps;
    const vibeos_vma_t *r;
    uint64_t want = 0, size = 0, start, end = 0, ab, alloc_end;
    uint32_t st = VIBEOS_STATUS_SUCCESS;
    int reserved;

    NT_MM_GET(NT_PROCESS_VM_OPERATION);
    if (nt_get64(base_u, &want) != 0 || nt_get64(size_u, &size) != 0) {
        return NT_STATUS(VIBEOS_STATUS_ACCESS_VIOLATION);
    }
    if (type != VIBEOS_NT_MEM_RELEASE && type != VIBEOS_NT_MEM_DECOMMIT &&
        type != (VIBEOS_NT_MEM_RELEASE | VIBEOS_NT_MEM_PRESERVE_PLACEHOLDER) &&
        type != (VIBEOS_NT_MEM_RELEASE | VIBEOS_NT_MEM_COALESCE_PLACEHOLDERS)) {
        return NT_STATUS(VIBEOS_STATUS_INVALID_PARAMETER_4);
    }
    if (size > ~0ull - 0xFFFull - want) {
        return NT_STATUS(VIBEOS_STATUS_INVALID_PARAMETER);
    }
    start = want & ~0xFFFull;

    if (nt_mm_lock(ps) != 0) {
        return NT_STATUS(VIBEOS_STATUS_ALERTED);
    }
    r = vibeos_vma_find(&ps->mm->vmas, start);
    if (!r || r->alloc_base == 0u) {
        st = VIBEOS_STATUS_MEMORY_NOT_ALLOCATED;
    } else if (nt_is_view(r)) {
        st = VIBEOS_STATUS_UNABLE_TO_DELETE_SECTION;   /* a view: NtUnmapViewOfSection's */
    } else {
        const uint32_t ap = r->alloc_prot;

        ab = r->alloc_base;
        alloc_end = nt_alloc_end(ps, ab);
        end = size == 0u ? alloc_end : NT_PAGE_ROUND(want + size);
        if (size == 0u && start != ab) {
            /* "To the end of the allocation", or all of it, is said from its
             * base - its page, base + 0xffe being as good as the base: a size
             * of zero from any other page is refused, as Windows does (Wine's
             * ntdll:virtual, W3 step 9). */
            st = VIBEOS_STATUS_FREE_VM_NOT_AT_BASE;
        } else if (type == (VIBEOS_NT_MEM_RELEASE | VIBEOS_NT_MEM_COALESCE_PLACEHOLDERS)) {
            /* The one request that may run past the allocation it starts in.
             * From anywhere but a base it finds no placeholder to start with. */
            st = size == 0u ? VIBEOS_STATUS_INVALID_PARAMETER_3 : nt_coalesce(ps, start, end);
        } else if (end > alloc_end) {
            st = VIBEOS_STATUS_UNABLE_TO_FREE_VM;
        } else if (type == (VIBEOS_NT_MEM_RELEASE | VIBEOS_NT_MEM_PRESERVE_PLACEHOLDER)) {
            if (size == 0u) {
                st = VIBEOS_STATUS_INVALID_PARAMETER_3;
            } else if (!(ap & NT_ALLOC_PLACEHOLDER) ||
                       ((ap & NT_ALLOC_FREE_PLACEHOLDER) && start == ab && end == alloc_end)) {
                /* Not a placeholder's, or one already, whole. */
                st = VIBEOS_STATUS_CONFLICTING_ADDRESSES;
            } else {
                st = nt_preserve(&m->v, ps, start, end, alloc_end, ap);
            }
        } else if (type == VIBEOS_NT_MEM_RELEASE) {
            st = nt_release(&m->v, ps, start, end, alloc_end, ap);
        } else if (!nt_in_alloc(ps, start, end, ab, &reserved)) {
            st = VIBEOS_STATUS_UNABLE_TO_FREE_VM;
        } else if (vibeos_vma_change(&ps->mm->vmas, start, end - start,
                                     VIBEOS_VMA_CHANGE_PROT | VIBEOS_VMA_CHANGE_STATE,
                                     VIBEOS_PROT_NONE, 0u, VIBEOS_VMA_RESERVED) != 0) {
            st = VIBEOS_STATUS_NO_MEMORY;
        } else {
            uint64_t va;

            /* Through the address-space layer, which gives a frame back only
             * when nobody else holds it, and parks it until every core has
             * let go of its translation (see vibeos_umem_unmap). */
            for (va = start; va != 0u && va < end; va += 4096ull) {
                uint64_t nx = vibeos_vmspace_next_table(&m->v, va);   /* H-051: what is mapped, not the span */
                if (nx != va) {
                    va = nx - 4096ull;
                    continue;
                }
                (void)vibeos_vmspace_unmap(&m->v, va);
            }
            ks_tlb_drain();
        }
    }
    ks_mm_unlock(ps);
    if (st != VIBEOS_STATUS_SUCCESS) {
        return NT_STATUS(st);
    }
    /* A decommit to the end reports a size of zero, as Windows since 1709
     * does and Wine's test expects; everything else, the range it took. */
    if (nt_put64(base_u, start) != 0 ||
        nt_put64(size_u, type == VIBEOS_NT_MEM_DECOMMIT && size == 0u ? 0u : end - start) != 0) {
        return NT_STATUS(VIBEOS_STATUS_ACCESS_VIOLATION);
    }
    return NT_STATUS(VIBEOS_STATUS_SUCCESS);
}

/* NtProtectVirtualMemory(ProcessHandle, BaseAddress, RegionSize, NewProtect,
 * OldProtect). Every page of the range committed and of one allocation - or of
 * the loader's mappings, which an image's IAT is made writable in - and the old
 * protection is the first page's. The list decides, all or nothing, and the
 * pages that exist are made to agree. */
static long nt_protect_virtual_memory_in(nt_mm_t *m, uint64_t process, uint64_t base_u, uint64_t size_u,
                                      uint64_t protect, uint64_t old_u) {
    vibeos_procstate_t *ps;
    vibeos_prot_t prot, full;
    const vibeos_vma_t *r;
    uint64_t want = 0, size = 0, start, end;
    uint32_t st = VIBEOS_STATUS_SUCCESS, old = 0;
    int reserved;

    NT_MM_GET(NT_PROCESS_VM_OPERATION);
    if (nt_get64(base_u, &want) != 0 || nt_get64(size_u, &size) != 0) {
        return NT_STATUS(VIBEOS_STATUS_ACCESS_VIOLATION);
    }
    if (size == 0u || size > ~0ull - 0xFFFull - want) {
        return NT_STATUS(VIBEOS_STATUS_INVALID_PARAMETER);
    }
    /* `full` is what it allows once a guard is touched, and is judged now. */
    if (nt_prot_to_region((uint32_t)protect, &prot) != 0 ||
        nt_prot_to_region((uint32_t)protect & ~VIBEOS_NT_PAGE_GUARD, &full) != 0) {
        return NT_STATUS(VIBEOS_STATUS_INVALID_PAGE_PROTECTION);
    }
    start = want & ~0xFFFull;
    end = NT_PAGE_ROUND(want + size);

    if (nt_mm_lock(ps) != 0) {
        return NT_STATUS(VIBEOS_STATUS_ALERTED);
    }
    r = vibeos_vma_find(&ps->mm->vmas, start);
    if (r && nt_view_reserves(r)) {
        (void)nt_view_settle(&m->v, ps, start, end);
        r = vibeos_vma_find(&ps->mm->vmas, start);
    }
    if (!r || !nt_in_alloc(ps, start, end, r->alloc_base, &reserved)) {
        st = VIBEOS_STATUS_CONFLICTING_ADDRESSES;
    } else if (reserved) {
        st = VIBEOS_STATUS_NOT_COMMITTED;
    } else if (r->alloc_base != 0u && (st = nt_protect_allowed(r, (uint32_t)protect)) != 0u) {
        /* refused as it is */
    } else {
        const vibeos_vma_t *c;
        const int shared = r->backing == VIBEOS_BACKING_SHARED;
        uint64_t va;

        old = nt_page_protect(&m->v, r, start);
        /* What may never be writable - a view of a section opened for reading -
         * is not made so by asking. A store that takes a copy writes nothing of
         * the section's. */
        for (va = start; (full & VIBEOS_PROT_WRITE) && !nt_copies((uint32_t)protect) && va < end; va = c->base + c->len) {
            c = vibeos_vma_find(&ps->mm->vmas, va);
            /* nt_in_alloc walked this range under the same lock and found a
             * region at every step - a guarantee held by another function,
             * which is asked again here rather than trusted (CodeQL #312). */
            if (!c) {
                st = VIBEOS_STATUS_CONFLICTING_ADDRESSES;
                break;
            }
            if (c->prot & VIBEOS_PROT_NOWRITE) {
                st = VIBEOS_STATUS_ACCESS_DENIED;
                break;
            }
        }
        if (st == VIBEOS_STATUS_SUCCESS &&
            vibeos_vma_change(&ps->mm->vmas, start, end - start, VIBEOS_VMA_CHANGE_PROT, prot,
                              (uint32_t)protect, VIBEOS_VMA_DEMAND) != 0) {
            st = VIBEOS_STATUS_NO_MEMORY;
        }
        if (st == VIBEOS_STATUS_SUCCESS) {
            nt_protect_pages(&m->v, start, end, (uint32_t)protect, prot, shared, shared);
        }
    }
    ks_mm_unlock(ps);
    if (st != VIBEOS_STATUS_SUCCESS) {
        return NT_STATUS(st);
    }
    nt_stack_guarded(m, start, end, protect);
    if (nt_copy_out(old_u, &old, sizeof(old)) != 0 ||
        nt_put64(base_u, start) != 0 || nt_put64(size_u, end - start) != 0) {
        return NT_STATUS(VIBEOS_STATUS_ACCESS_VIOLATION);
    }
    return NT_STATUS(VIBEOS_STATUS_SUCCESS);
}

/* NtQueryVirtualMemory(ProcessHandle, BaseAddress, MemoryInformationClass,
 * MemoryInformation, Length, ReturnLength), MemoryBasicInformation.
 *
 * The run of pages from the one asked about that share everything the
 * structure says - the allocation, the state, the protection. Free memory runs
 * to the next region, or to the end of the user window. */
static long nt_query_virtual_memory_in(nt_mm_t *m, uint64_t process, uint64_t va, uint64_t cls, uint64_t buf,
                                    uint64_t len, uint64_t ret_len) {
    vibeos_nt_memory_basic_t mbi;
    vibeos_procstate_t *ps;
    const vibeos_vma_t *r, *n;
    const uint64_t page = va & ~0xFFFull;
    uint64_t got = sizeof(mbi);
    uint32_t i;

    NT_MM_GET(NT_PROCESS_QUERY_INFO);
    if ((uint32_t)cls != VIBEOS_NT_MEMORY_BASIC_INFORMATION) {
        return NT_STATUS(VIBEOS_STATUS_INVALID_INFO_CLASS);
    }
    if (len < sizeof(mbi)) {
        return NT_STATUS(VIBEOS_STATUS_INFO_LENGTH_MISMATCH);
    }
    if (va >= ks_user_top()) {
        return NT_STATUS(VIBEOS_STATUS_INVALID_PARAMETER);
    }
    for (i = 0; i < sizeof(mbi); i++) {
        ((uint8_t *)&mbi)[i] = 0;
    }
    mbi.base_address = page;

    if (nt_mm_lock(ps) != 0) {
        return NT_STATUS(VIBEOS_STATUS_ALERTED);
    }
    r = vibeos_vma_find(&ps->mm->vmas, page);
    if (r && nt_view_reserves(r)) {
        (void)nt_view_settle(&m->v, ps, page, nt_alloc_end(ps, r->alloc_base));
        r = vibeos_vma_find(&ps->mm->vmas, page);
    }
    if (!r) {
        uint64_t next = ks_user_top();

        for (n = ps->mm->vmas.head; n; n = n->next) {
            if (n->base > page && n->base < next) {
                next = n->base;
            }
        }
        mbi.region_size = next - page;
        mbi.state = VIBEOS_NT_MEM_FREE;
        mbi.protect = VIBEOS_NT_PAGE_NOACCESS;
    } else {
        const uint32_t protect = r->state == VIBEOS_VMA_RESERVED ? 0u : nt_page_protect(&m->v, r, page);
        uint64_t end = nt_protect_run(&m->v, r, page), whole = r->base + r->len;

        mbi.allocation_base = r->alloc_base ? r->alloc_base : r->base;
        mbi.allocation_protect =
            r->alloc_prot ? (r->alloc_prot & ~(NT_ALLOC_MARKS | NT_ALLOC_WATCHED | VIBEOS_NT_ALLOC_IMAGE | VIBEOS_NT_ALLOC_MEMORY_VIEW)) : nt_protect_of(r);
        mbi.state = r->state == VIBEOS_VMA_RESERVED ? VIBEOS_NT_MEM_RESERVE : VIBEOS_NT_MEM_COMMIT;
        mbi.protect = protect;
        mbi.type = (r->alloc_prot & VIBEOS_NT_ALLOC_IMAGE) ? VIBEOS_NT_MEM_IMAGE :
                   r->backing == VIBEOS_BACKING_ANON ? VIBEOS_NT_MEM_PRIVATE : VIBEOS_NT_MEM_MAPPED;
        /* Regions differ in what NtQueryVirtualMemory does not say - a
         * machine protection two spellings share - and run on as one. */
        while (r->alloc_base != 0u && end == whole && (n = vibeos_vma_find(&ps->mm->vmas, end)) != 0 &&
               n->alloc_base == r->alloc_base && n->state == r->state &&
               (n->state == VIBEOS_VMA_RESERVED || nt_page_protect(&m->v, n, n->base) == protect)) {
            end = nt_protect_run(&m->v, n, n->base);
            whole = n->base + n->len;
        }
        mbi.region_size = end - page;
    }
    ks_mm_unlock(ps);
    if (nt_copy_out(buf, &mbi, sizeof(mbi)) != 0 ||
        (ret_len != 0u && nt_put64(ret_len, got) != 0)) {
        return NT_STATUS(VIBEOS_STATUS_ACCESS_VIOLATION);
    }
    return NT_STATUS(VIBEOS_STATUS_SUCCESS);
}

/* Can the page at `va` of the held process be read - or written - by a copy
 * from outside it? Committed, accessible as asked, and made if the region
 * promises it and nobody has touched it yet, as the fault would. Under the mm
 * lock. An image's untouched page is filled and one in swap brought back, as
 * the owner's own fault would do it (WO-018).
 *
 * A PRESENT region is committed too: its pages were mapped by whoever inserted
 * it - exec's first stack pages, an image's sections. Refusing it refused a
 * process's own main stack (WO-099), which gdi32's GetObject found. */
static int nt_vm_reach(nt_mm_t *m, uint64_t va, int write) {
    const vibeos_vma_t *r = vibeos_vma_find(&m->ps->mm->vmas, va);
    const uint64_t *e;

    if (r && nt_view_reserves(r)) {
        (void)nt_view_settle(&m->v, m->ps, va & ~0xFFFull, (va & ~0xFFFull) + 0x1000u);
        r = vibeos_vma_find(&m->ps->mm->vmas, va);
    }
    if (!r || r->state == VIBEOS_VMA_RESERVED || !(r->prot & VIBEOS_PROT_READ) ||
        (write && !(r->prot & VIBEOS_PROT_WRITE))) {
        return -1;
    }
    if (r->state == VIBEOS_VMA_PRESENT) {
        return ks_vm_bring_in(&m->v, m->ps->mm, 0, va);   /* mapped already; ks_vm_copy takes a copy-on-write page */
    }
    e = vibeos_vmspace_entry(&m->v, va & ~0xFFFull);
    if ((!e || *e == 0u) && r->backing == VIBEOS_BACKING_ANON) {
        return ks_vm_map_anon(&m->v, va & ~0xFFFull, r->prot);
    }
    return ks_vm_bring_in(&m->v, m->ps->mm, r, va);
}

/* NtReadVirtualMemory and NtWriteVirtualMemory(ProcessHandle, BaseAddress,
 * Buffer, BufferSize, NumberOfBytes). Through a bounce buffer, a page at a
 * time, so neither side's mm lock is held while the other's memory is touched:
 * a store into the caller's buffer can fault into a path that takes the
 * caller's. What was moved before a page that could not be is reported, with
 * STATUS_PARTIAL_COPY, as Windows does. */
static long nt_rw_virtual_memory_in(nt_mm_t *m, uint64_t process, uint64_t base, uint64_t buf,
                                    uint64_t size, uint64_t done_u, int write) {
    uint8_t bounce[512];
    vibeos_procstate_t *ps;
    uint64_t done = 0;
    uint32_t st = VIBEOS_STATUS_SUCCESS;

    NT_MM_GET(write ? NT_PROCESS_VM_WRITE : NT_PROCESS_VM_READ);
    if (size > ~0ull - base || base + size > ks_user_top()) {
        st = VIBEOS_STATUS_ACCESS_VIOLATION;
    }
    while (st == VIBEOS_STATUS_SUCCESS && done < size) {
        const uint64_t va = base + done;
        uint64_t chunk = size - done;
        int ok;

        if (chunk > sizeof(bounce)) {
            chunk = sizeof(bounce);
        }
        if (chunk > 4096u - (va & 0xFFFull)) {
            chunk = 4096u - (va & 0xFFFull);
        }
        if (write && nt_copy_in(bounce, buf + done, chunk) != 0) {
            st = VIBEOS_STATUS_ACCESS_VIOLATION;
            break;
        }
        if (nt_mm_lock(ps) != 0) {
            st = VIBEOS_STATUS_ALERTED;
            break;
        }
        ok = nt_vm_reach(m, va, write) == 0 &&
             ks_vm_copy(&m->v, va, bounce, (uint32_t)chunk, write) == 0;
        ks_mm_unlock(ps);
        if (!ok) {
            st = VIBEOS_STATUS_PARTIAL_COPY;
            break;
        }
        if (!write && nt_copy_out(buf + done, bounce, chunk) != 0) {
            st = VIBEOS_STATUS_ACCESS_VIOLATION;
            break;
        }
        done += chunk;
    }
    if (done_u != 0u && nt_put64(done_u, done) != 0 && st == VIBEOS_STATUS_SUCCESS) {
        st = VIBEOS_STATUS_ACCESS_VIOLATION;
    }
    return NT_STATUS(st);
}

/* Kernel bytes into the held process's memory, which must be committed and
 * writable. A status. */
uint32_t nt_mm_write(nt_mm_t *m, uint64_t va, void *src, uint64_t len) {
    uint8_t *b = (uint8_t *)src;
    uint64_t done = 0;

    while (done < len) {
        uint64_t chunk = len - done;
        int ok;

        if (chunk > 4096u - ((va + done) & 0xFFFull)) {
            chunk = 4096u - ((va + done) & 0xFFFull);
        }
        if (nt_mm_lock(m->ps) != 0) {
            return VIBEOS_STATUS_ALERTED;
        }
        ok = nt_vm_reach(m, va + done, 1) == 0 &&
             ks_vm_copy(&m->v, va + done, b + done, (uint32_t)chunk, 1) == 0;
        ks_mm_unlock(m->ps);
        if (!ok) {
            return VIBEOS_STATUS_PARTIAL_COPY;
        }
        done += chunk;
    }
    return VIBEOS_STATUS_SUCCESS;
}

/* Each handler with the process it named let go of afterwards, whichever way
 * it returned. */
static long nt_allocate_virtual_memory(uint64_t process, uint64_t base_u, uint64_t zero_bits,
                                       uint64_t size_u, uint64_t type, uint64_t protect) {
    nt_mm_t m = NT_MM_NONE;
    long r = nt_allocate_virtual_memory_in(&m, process, base_u, zero_bits, size_u, type, protect);

    nt_mm_put(&m);
    return r;
}

static long nt_allocate_virtual_memory_ex(uint64_t process, uint64_t base_u, uint64_t size_u,
                                          uint64_t type, uint64_t protect, uint64_t params_u,
                                          uint64_t count) {
    nt_mm_t m = NT_MM_NONE;
    long r = nt_allocate_virtual_memory_ex_in(&m, process, base_u, size_u, type, protect,
                                              params_u, count);

    nt_mm_put(&m);
    return r;
}

static long nt_free_virtual_memory(uint64_t process, uint64_t base_u, uint64_t size_u,
                                   uint64_t type) {
    nt_mm_t m = NT_MM_NONE;
    long r = nt_free_virtual_memory_in(&m, process, base_u, size_u, type);

    nt_mm_put(&m);
    return r;
}

static long nt_protect_virtual_memory(uint64_t process, uint64_t base_u, uint64_t size_u,
                                      uint64_t protect, uint64_t old_u) {
    nt_mm_t m = NT_MM_NONE;
    long r = nt_protect_virtual_memory_in(&m, process, base_u, size_u, protect, old_u);

    nt_mm_put(&m);
    return r;
}

static long nt_query_virtual_memory(uint64_t process, uint64_t va, uint64_t cls, uint64_t buf,
                                    uint64_t len, uint64_t ret_len) {
    nt_mm_t m = NT_MM_NONE;
    long r = nt_query_virtual_memory_in(&m, process, va, cls, buf, len, ret_len);

    nt_mm_put(&m);
    return r;
}

static long nt_rw_virtual_memory(uint64_t process, uint64_t base, uint64_t buf, uint64_t size,
                                 uint64_t done_u, int write) {
    nt_mm_t m = NT_MM_NONE;
    long r = nt_rw_virtual_memory_in(&m, process, base, buf, size, done_u, write);

    nt_mm_put(&m);
    return r;
}

/* NtSetInformationVirtualMemory(ProcessHandle, VmInformationClass,
 * NumberOfEntries, VirtualAddresses, VmInformation, VmInformationLength).
 * VmPrefetchInformation alone, and that is advice: what is asked about is
 * judged as Windows judges it, and the pages come when they are touched. */
static long nt_set_information_virtual_memory(uint64_t process, uint32_t cls, uint64_t count,
                                              uint64_t entries, uint64_t info, uint32_t len) {
    uint64_t range[2];   /* MEMORY_RANGE_ENTRY: VirtualAddress, NumberOfBytes */
    uint64_t i;
    nt_mm_t m = NT_MM_NONE;
    uint32_t st, flags;

    if (cls != 0u) {
        return NT_STATUS(VIBEOS_STATUS_INVALID_PARAMETER_2);
    }
    if (info == 0u) {
        return NT_STATUS(VIBEOS_STATUS_INVALID_PARAMETER_5);
    }
    if (len != sizeof(flags)) {
        return NT_STATUS(VIBEOS_STATUS_INVALID_PARAMETER_6);
    }
    if (count == 0u) {
        return NT_STATUS(VIBEOS_STATUS_INVALID_PARAMETER_3);
    }
    if (nt_copy_in(&flags, info, sizeof(flags)) != 0) {
        return NT_STATUS(VIBEOS_STATUS_ACCESS_VIOLATION);
    }
    st = nt_mm_get(process, NT_PROCESS_QUERY_INFO, &m);
    nt_mm_put(&m);
    for (i = 0; st == VIBEOS_STATUS_SUCCESS && i < count; i++) {
        if (nt_copy_in(range, entries + i * sizeof(range), sizeof(range)) != 0) {
            st = VIBEOS_STATUS_ACCESS_VIOLATION;
        } else if (range[1] == 0u) {
            st = VIBEOS_STATUS_INVALID_PARAMETER_4;
        }
    }
    return NT_STATUS(st);
}

/* The written pages of [*va, end), as many as fit in `hit`, and where to go on
 * from; -1 when the range is not all of one watched allocation. Under the mm
 * lock. */
#define NT_WATCH_BATCH 32u
static int nt_watch_find(nt_mm_t *m, uint64_t *va, uint64_t end, uint64_t *hit, uint32_t most) {
    const vibeos_vma_t *r = vibeos_vma_find(&m->ps->mm->vmas, *va);
    int reserved;
    uint32_t n = 0;

    if (!r || !(r->alloc_prot & NT_ALLOC_WATCHED) || !nt_in_alloc(m->ps, *va, end, r->alloc_base, &reserved)) {
        return -1;
    }
    for (; *va < end && n < most; *va += 0x1000u) {
        if (vibeos_vmspace_written(&m->v, *va)) {
            hit[n++] = *va;
        }
    }
    return (int)n;
}

void nt_watch_filled(uint64_t base, uint64_t len) {
    const int me = ks_current();
    vibeos_procstate_t *ps = me >= 0 && ks_id(me)->is_user ? ks_ps(me) : 0;
    const uint64_t end = base + len;
    const vibeos_vma_t *r;
    vibeos_vmspace_t v;
    uint64_t va;

    if (!ps || len == 0u || end < base || nt_mm_lock(ps) != 0) {
        return;
    }
    v = ks_vm(me);
    for (va = base & ~0xFFFull; va < end && (r = vibeos_vma_find(&ps->mm->vmas, va)) != 0 &&
                                (r->alloc_prot & NT_ALLOC_WATCHED); va += 0x1000u) {
        vibeos_vmspace_mark_written(&v, va);
    }
    ks_mm_unlock(ps);
}

/* The same with the lock taken for it, the pages found forgotten as well with
 * `forget`. */
static uint32_t nt_watch_gather(nt_mm_t *m, uint64_t *va, uint64_t end, uint64_t *hit, uint32_t most, int forget,
                                uint32_t *found) {
    int n;

    if (nt_mm_lock(m->ps) != 0) {
        return VIBEOS_STATUS_ALERTED;
    }
    n = nt_watch_find(m, va, end, hit, most);
    if (n > 0 && forget) {
        vibeos_vmspace_forget_written(&m->v, hit, (uint32_t)n);
    }
    ks_mm_unlock(m->ps);
    *found = n > 0 ? (uint32_t)n : 0u;
    return n < 0 ? VIBEOS_STATUS_INVALID_PARAMETER : VIBEOS_STATUS_SUCCESS;
}

/* Pages told are forgotten, if they are that allocation's still: a sibling may
 * have freed it since. */
static uint32_t nt_watch_told(nt_mm_t *m, uint64_t va, uint64_t end, const uint64_t *hit, uint32_t n) {
    if (nt_mm_lock(m->ps) != 0) {
        return VIBEOS_STATUS_ALERTED;
    }
    if (nt_watch_find(m, &va, end, 0, 0) == 0) {
        vibeos_vmspace_forget_written(&m->v, hit, n);
    }
    ks_mm_unlock(m->ps);
    return VIBEOS_STATUS_SUCCESS;
}

/* The written pages of a range told, at most `most` of them, and forgotten with
 * `reset`; or, with no `list`, only that. A page is forgotten after it is told
 * and only if it was: a store in between is to a page the caller is about to
 * look at, and one to any other page is told the next time. */
static uint32_t nt_watch(nt_mm_t *m, uint64_t base, uint64_t size, uint64_t list, uint64_t most, int reset,
                         uint64_t *told) {
    uint64_t hit[NT_WATCH_BATCH], va = base & ~0xFFFull, end;
    uint32_t st, n;

    *told = 0;
    if (size == 0u || size > ~0ull - 0xFFFull - base) {
        return VIBEOS_STATUS_INVALID_PARAMETER;
    }
    end = NT_PAGE_ROUND(base + size);
    while (va < end && *told < most) {
        const uint64_t left = most - *told;
        uint64_t next = va;

        st = nt_watch_gather(m, &next, end, hit, left < NT_WATCH_BATCH ? (uint32_t)left : NT_WATCH_BATCH, !list, &n);
        if (st == VIBEOS_STATUS_SUCCESS && n != 0u && list) {
            if (nt_copy_out(list + 8u * *told, hit, 8u * n) != 0) {
                return VIBEOS_STATUS_ACCESS_VIOLATION;
            }
            if (reset) {
                st = nt_watch_told(m, va, end, hit, n);
            }
        }
        if (st != VIBEOS_STATUS_SUCCESS) {
            return st;
        }
        *told += n;
        va = next;
    }
    return VIBEOS_STATUS_SUCCESS;
}

/* NtGetWriteWatch(ProcessHandle, Flags, BaseAddress, RegionSize,
 * UserAddressArray, EntriesInUserAddressArray, Granularity). */
static long nt_get_write_watch(uint64_t process, uint32_t flags, uint64_t base, uint64_t size, uint64_t list,
                               uint64_t count_u, uint64_t page_u) {
    const uint32_t page = 0x1000u;
    nt_mm_t m = NT_MM_NONE;
    uint64_t most = 0, told = 0;
    uint32_t st;

    if (nt_get64(count_u, &most) != 0 || nt_copy_out(page_u, &page, sizeof(page)) != 0) {
        return NT_STATUS(VIBEOS_STATUS_ACCESS_VIOLATION);
    }
    if (most == 0u || (flags & ~1u /* WRITE_WATCH_FLAG_RESET */)) {
        return NT_STATUS(VIBEOS_STATUS_INVALID_PARAMETER);
    }
    if (list == 0u) {
        return NT_STATUS(VIBEOS_STATUS_ACCESS_VIOLATION);
    }
    st = nt_mm_get(process, NT_PROCESS_VM_OPERATION, &m);
    if (st == VIBEOS_STATUS_SUCCESS) {
        st = nt_watch(&m, base, size, list, most, (flags & 1u) != 0u, &told);
    }
    nt_mm_put(&m);
    if (st == VIBEOS_STATUS_SUCCESS && nt_put64(count_u, told) != 0) {
        st = VIBEOS_STATUS_ACCESS_VIOLATION;
    }
    return NT_STATUS(st);
}

/* NtResetWriteWatch(ProcessHandle, BaseAddress, RegionSize). */
static long nt_reset_write_watch(uint64_t process, uint64_t base, uint64_t size) {
    nt_mm_t m = NT_MM_NONE;
    uint64_t told;
    uint32_t st = nt_mm_get(process, NT_PROCESS_VM_OPERATION, &m);

    if (st == VIBEOS_STATUS_SUCCESS) {
        st = nt_watch(&m, base, size, 0, ~0ull, 1, &told);
    }
    nt_mm_put(&m);
    return NT_STATUS(st);
}

#define NT_MEMORY_SERVICES(X) \
    X(VIBEOS_NT_NR_NtGetWriteWatch, NtGetWriteWatch, MINCORE, \
      PTRS(OUT_OPT(4, 8), OUT(5, 8), OUT(6, 4)), \
      nt_get_write_watch(ARG(0), NT_ARG32(1), ARG(2), ARG(3), ARG(4), ARG(5), ARG(6))) \
    X(VIBEOS_NT_NR_NtResetWriteWatch, NtResetWriteWatch, MINCORE, NOPTR, \
      nt_reset_write_watch(ARG(0), ARG(1), ARG(2))) \
    X(VIBEOS_NT_NR_NtSetInformationVirtualMemory, NtSetInformationVirtualMemory, MINCORE, \
      PTRS(IN_OPT(3, 16), IN_OPT(4, 4)), \
      nt_set_information_virtual_memory(ARG(0), NT_ARG32(1), ARG(2), ARG(3), ARG(4), NT_ARG32(5))) \
    X(VIBEOS_NT_NR_NtAllocateVirtualMemory, NtAllocateVirtualMemory, MAP, \
      PTRS(OUT(1, 8), OUT(3, 8)), \
      nt_allocate_virtual_memory(ARG(0), ARG(1), ARG(2), ARG(3), NT_ARG32(4), NT_ARG32(5))) \
    X(VIBEOS_NT_NR_NtAllocateVirtualMemoryEx, NtAllocateVirtualMemoryEx, MAP, \
      PTRS(OUT(1, 8), OUT(2, 8)), \
      nt_allocate_virtual_memory_ex(ARG(0), ARG(1), ARG(2), NT_ARG32(3), NT_ARG32(4), ARG(5), \
                                    NT_ARG32(6))) \
    X(VIBEOS_NT_NR_NtFreeVirtualMemory, NtFreeVirtualMemory, UNMAP, \
      PTRS(OUT(1, 8), OUT(2, 8)), \
      nt_free_virtual_memory(ARG(0), ARG(1), ARG(2), NT_ARG32(3))) \
    X(VIBEOS_NT_NR_NtProtectVirtualMemory, NtProtectVirtualMemory, PROTECT, \
      PTRS(OUT(1, 8), OUT(2, 8), OUT(4, 4)), \
      nt_protect_virtual_memory(ARG(0), ARG(1), ARG(2), NT_ARG32(3), ARG(4))) \
    X(VIBEOS_NT_NR_NtQueryVirtualMemory, NtQueryVirtualMemory, MINCORE, \
      PTRS(OUT(3, sizeof(vibeos_nt_memory_basic_t)), OUT_OPT(5, 8)), \
      nt_query_virtual_memory(ARG(0), ARG(1), NT_ARG32(2), ARG(3), ARG(4), ARG(5))) \
    X(VIBEOS_NT_NR_NtReadVirtualMemory, NtReadVirtualMemory, MINCORE, \
      PTRS(OUT_BUF(2, 3), OUT_OPT(4, 8)), \
      nt_rw_virtual_memory(ARG(0), ARG(1), ARG(2), ARG(3), ARG(4), 0)) \
    X(VIBEOS_NT_NR_NtWriteVirtualMemory, NtWriteVirtualMemory, MINCORE, \
      PTRS(IN_BUF(2, 3), OUT_OPT(4, 8)), \
      nt_rw_virtual_memory(ARG(0), ARG(1), ARG(2), ARG(3), ARG(4), 1))

NT_DEFINE_SERVICES(memory, NT_MEMORY_SERVICES)
