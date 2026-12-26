/* SPDX-License-Identifier: GPL-3.0-or-later */
/* A process's address space as every personality changes it.
 *
 * Lifted out of the Linux personality's mm.c when W3 (docs/abi/windows.md)
 * needed the same questions a second time: NtAllocateVirtualMemory places and
 * NtFreeVirtualMemory releases as mmap and munmap do, against the same region
 * list and the same RLIMIT_AS. What each personality decides - the flags, the
 * granularity, the answers - stays in its own handler; this is what both
 * have to do the same way. Reached through vibeos/ksvc.h like a handler, and
 * held to that by check-abi-layering.py. */

#include "vibeos/umem.h"
#include "vibeos/ksvc.h"
#include "vibeos/vmspace.h"
#include "vibeos/abi_linux.h"   /* the kernel's errno values */
#include "vibeos/fileops.h"
#include "vibeos/vfs.h"
#include "vibeos/random.h"
#include "vibeos/mm_stats.h"
#include "vibeos/swapmap.h"

/* A walk of a range's pages lets the machine breathe every so many of them: a
 * gigabyte of tables is seconds of work, and it was done with interrupts off
 * (M-317). The regions were changed before the walk began and the mm lock is
 * still held, so whoever gets the core meanwhile sees the change made. */
#define PAGES_A_BREATH 512u

static void walk_breath(uint32_t *n) {
    if (++*n % PAGES_A_BREATH == 0u) {
        ks_breathe();
    }
}

/* Does any region of the process overlap [base, base + len)? The first one
 * that does, or null. Under the process's mm lock. */
vibeos_vma_t *vibeos_umem_region_in(vibeos_procstate_t *ps, uint64_t base, uint64_t len) {
    vibeos_vma_t *v;

    for (v = ps->mm->vmas.head; v; v = v->next) {
        if (v->base < base + len && base < v->base + v->len) {
            return v;
        }
    }
    return 0;
}

/* Does every page of [addr, end) lie in some region? Under the mm lock. */
int vibeos_umem_covered(vibeos_procstate_t *ps, uint64_t addr, uint64_t end) {
    uint64_t va;

    for (va = addr; va < end;) {
        vibeos_vma_t *v = vibeos_vma_find(&ps->mm->vmas, va);
        if (!v) {
            return 0;
        }
        va = v->base + v->len;
    }
    return 1;
}

/* RLIMIT_AS: may `more` bytes be added to what the process's regions describe?
 * The limit was kept and reported and never asked (external review,
 * 2026-10-07). Under the mm lock. */
int vibeos_umem_as_room(const vibeos_procstate_t *ps, uint64_t more) {
    const vibeos_vma_t *v;
    uint64_t total = more;

    if (ps->rlim_cur[VIBEOS_RLIM_AS] == VIBEOS_RLIM_INFINITY) {
        return 1;
    }
    for (v = ps->mm->vmas.head; v; v = v->next) {
        total += v->len;
    }
    return total <= ps->rlim_cur[VIBEOS_RLIM_AS];
}

/* Linux's rule since 4.x (its default overcommit): what one call asks for is
 * refused only when the whole machine could not hold it. Less than that is a
 * promise, and a program that touches more than there is ends at the touch
 * (hw_stack_grow). */
int vibeos_umem_commit_room(uint64_t bytes) {
    return bytes / 4096ull <= vibeos_mm_stats()->frames_total + (uint64_t)vibeos_swap_slots();
}

int vibeos_umem_promise(vibeos_procstate_t *ps, uint64_t base, uint64_t len, vibeos_prot_t prot) {
    return vibeos_vma_insert_alloc(&ps->mm->vmas, base, len, prot, 0u, VIBEOS_VMA_DEMAND, 0u, 0u) == 0
               ? 0 : -1;
}

/* Address space for `bytes` that nothing occupies, at a multiple of `align`,
 * or 0. Under the mm lock.
 *
 * The arena is a cursor that moves up, and goes back to the bottom once when it
 * has reached the top: what was released below it is room again (WO-019) - a
 * program that reserved half the arena twice, and released it in between, was
 * told there was no memory for the rest of its life. Since docs/abi/ L3 a program can put a mapping
 * at an address it names, and that address can be ahead of the cursor - so the
 * cursor steps over whatever is already there rather than assuming nothing is.
 * A range whose mapping later fails stays a hole: address space, not memory. */
uint64_t vibeos_umem_place(vibeos_procstate_t *ps, uint64_t bytes, uint64_t align) {
    return vibeos_umem_place_in(ps, bytes, align, 0u, ~0ull);
}

/* Under a ceiling the arena is wholly above: from the bottom of the little
 * there is below four gigabytes, the first gap that fits. It has no cursor -
 * it is small, and what asks for it asks seldom. */
static uint64_t place_low(vibeos_procstate_t *ps, uint64_t bytes, uint64_t align, uint64_t lo, uint64_t hi) {
    uint64_t base, end;
    vibeos_vma_t *v;

    ks_low_arena(&base, &end);
    base = lo > base ? lo : base;
    end = hi < end ? hi + 1u : end;
    if (bytes == 0u || align > end) {
        return 0u;
    }
    for (;;) {
        base = (base + align - 1u) & ~(align - 1u);
        if (base >= end || bytes > end - base) {
            return 0u;
        }
        v = vibeos_umem_region_in(ps, base, bytes);
        if (!v) {
            return base;
        }
        base = v->base + v->len;
    }
}

/* A floor above the cursor is searched from without moving the cursor: one
 * request for space far up would otherwise leave everything below it to
 * nobody. Under the mm lock. */
uint64_t vibeos_umem_place_in(vibeos_procstate_t *ps, uint64_t bytes, uint64_t align,
                              uint64_t lo, uint64_t hi) {
    const uint64_t mask = align - 1u;
    const uint64_t cur = __atomic_load_n(&ps->mm->mmap_cur, __ATOMIC_ACQUIRE);
    uint64_t base = lo > cur ? lo : cur;
    int again = cur > ks_mmap_base() && lo < cur;   /* there is a below to go back to */
    vibeos_vma_t *v;

    if (hi < ks_mmap_base()) {
        return place_low(ps, bytes, align, lo, hi);
    }
    for (;;) {
        const uint64_t from = base;

        base = (base + mask) & ~mask;
        /* Rounding up past the top is the same "no room" as a sum that wraps. */
        if (base < from || base + bytes < base || base + bytes - 1u > hi || !ks_user_fixed_ok(base, bytes)) {
            if (!again) {
                return 0u;
            }
            again = 0;
            base = lo > ks_mmap_base() ? lo : ks_mmap_base();
            continue;
        }
        v = vibeos_umem_region_in(ps, base, bytes);
        if (!v) {
            break;
        }
        base = v->base + v->len;
    }
    if (lo <= cur) {
        __atomic_store_n(&ps->mm->mmap_cur, base + bytes, __ATOMIC_RELEASE);
    }
    return base;
}

/* Take [addr, end) out of task `me`'s address space: the regions first, so
 * nothing is described after it has stopped existing, then the pages. munmap's
 * body, what a mapping at a fixed address does to whatever was there, and
 * NtFreeVirtualMemory's release. Under
 * the mm lock. */
long vibeos_umem_unmap(int me, vibeos_procstate_t *ps, uint64_t addr, uint64_t end) {
    vibeos_vmspace_t v = ks_vm(me);

    return vibeos_umem_unmap_vm(&v, ps, addr, end);
}

long vibeos_umem_unmap_vm(vibeos_vmspace_t *vm, vibeos_procstate_t *ps, uint64_t addr,
                          uint64_t end) {
    vibeos_vmspace_t v = *vm;
    uint64_t va, released = 0;
    uint32_t steps = 0;

    /* The middle of a region needs a descriptor to split it with, and the
     * pool can be empty: then nothing is unmapped and the caller says ENOMEM,
     * as Linux does past its map count. Unmapping anyway left the pages gone
     * and a region still describing them. */
    if (vibeos_vma_remove(&ps->mm->vmas, addr, end - addr) == VIBEOS_VMA_REFUSED) {
        return -VIBEOS_ENOMEM;
    }
    for (va = addr; va != 0u && va < end; va += 4096ull) {
        /* Over what no table covers in one step (H-049): the loop costs what
         * is mapped, not what the range spans. */
        uint64_t nx = vibeos_vmspace_next_table(&v, va);

        walk_breath(&steps);
        if (nx != va) {
            va = nx - 4096ull;
            continue;
        }
        /* One call, and it is the last page-table write that lived outside
         * kernel/mm/vmspace.c.
         *
         * The two rules this used to get wrong are now properties of the
         * layer rather than of this loop. It freed the frame outright, which
         * is correct only for a page nobody else has - and after a fork that
         * is the rare case, so unmapping a copy-on-write page put it back on
         * the free list while another process was still running from it. And
         * it decided ownership by asking whether the page was present and
         * user-reachable, the same inference that freed the kernel's identity
         * map from teardown; munmap had simply never been pointed at a
         * low-window address by anything that mattered.
         *
         * That premature free was chased three times from the far end and
         * presented as something different each time: a musl program tripping
         * over its own malloc bins, init printing a pointer where a pid
         * belonged, a forked child reading back something it had not
         * written. */
        if (vibeos_vmspace_unmap(&v, va) == 1) {
            released++;
        }
    }
    /* One event for the call, not one a page. The disk sink takes DEBUG, so
     * each event was a write to the volume: svc-reclaim giving back 1,431
     * blocks of 64 pages wrote 91,584 of them - 28 of its 30 seconds of
     * unmapping, measured by timing the read and the unmap apart - and pushed
     * everything else out of the log on disk. */
    if (released != 0u) {
        ks_log(VIBEOS_LOG_DEBUG, 45u, addr, released, "munmap released pages (a0 = start, a1 = pages)");
    }
    /* A shootdown still does not belong here, and the gap it left is closed a
     * different way.
     *
     * The need was real and this comment used to end by admitting it was
     * unmet: a thread of this process on another core still holds the old
     * translation for an address whose frame has just been handed back, so it
     * can write into memory that now belongs to somebody else. An external
     * review found the admission and was right to call it a defect rather than
     * a note.
     *
     * A synchronous barrier is still the wrong answer, for the measured reason:
     * it was tried, and two runs in twenty-four failed with `tlb_acks below
     * shootdowns`. `syscall` clears IF, so a target cannot take the IPI until
     * it returns to ring 3, and munmap runs far more often than fork.
     *
     * What changed is that asking is not the only option. The frame is parked
     * instead - vb.release_deferred - and released once every other core has
     * loaded CR3, which flushes its whole TLB. Nobody waits for anybody; the
     * timer makes every core quiescent on its own. The same shape as the dead
     * kernel stack a core parks until it is provably running on another.
     *
     * Drained here as well as on the timer so a machine doing nothing but
     * unmapping still gives frames back. */
    ks_tlb_drain();
    return 0;
}

/* The page-table half of a protection change, after the region list has made
 * it: through L1, which does the compare-exchange, preserves everything a
 * permission change does not alter (the frame, the ownership mark, the
 * copy-on-write mark), keeps a copy-on-write page read-only until its fault
 * makes the copy, updates a swapped entry's saved permissions, and shoots down
 * the other cores when it narrows. A page nobody has touched yet has no entry,
 * and takes the region's protection when the fault makes it. */
void vibeos_umem_protect_pages(int me, uint64_t addr, uint64_t end, vibeos_prot_t prot) {
    vibeos_vmspace_t v = ks_vm(me);

    vibeos_umem_protect_vm(&v, addr, end, prot);
}

void vibeos_umem_copied_vm(vibeos_vmspace_t *v, uint64_t addr, uint64_t end, int on, int shared) {
    uint64_t va;

    for (va = addr; va != 0u && va < end; va += 4096ull) {
        uint64_t nx = vibeos_vmspace_next_table(v, va);   /* H-049, as unmap */

        if (nx != va) {
            va = nx - 4096ull;
            continue;
        }
        (void)vibeos_vmspace_set_copied(v, va, on, shared);
    }
}

void vibeos_umem_protect_vm(vibeos_vmspace_t *vm, uint64_t addr, uint64_t end, vibeos_prot_t prot) {
    vibeos_vmspace_t v = *vm;
    uint32_t steps = 0;
    uint64_t va;

    for (va = addr; va != 0u && va < end; va += 4096ull) {
        uint64_t nx = vibeos_vmspace_next_table(&v, va);   /* H-049, as unmap */

        walk_breath(&steps);
        if (nx != va) {
            va = nx - 4096ull;
            continue;
        }
        (void)vibeos_vmspace_protect(&v, va, prot);
        ks_tlb_flush_page(va);
    }
}

int vibeos_umem_untouched(int me, vibeos_procstate_t *ps, uint64_t va) {
    const vibeos_vma_t *r = vibeos_vma_find(&ps->mm->vmas, va);
    vibeos_vmspace_t v = ks_vm(me);
    const uint64_t *e;

    if (!r || r->state != VIBEOS_VMA_DEMAND) {
        return 0;
    }
    e = vibeos_vmspace_entry(&v, va & ~0xFFFull);
    return !e || *e == 0u;
}

int vibeos_umem_make(int me, vibeos_procstate_t *ps, uint64_t va) {
    const vibeos_vma_t *r = vibeos_vma_find(&ps->mm->vmas, va);

    /* untouched() found a region, but asks for it again: say so here too
     * (code scanning #315). */
    if (!r || !vibeos_umem_untouched(me, ps, va)) {
        return 0;
    }
    /* A program's image left to the fault holds the file, not zeros, and so
     * does a file the program mapped. */
    if (r->backing == VIBEOS_BACKING_FILE) {
        return ks_demand_fill(me, va & ~0xFFFull);
    }
    return ks_map_anon(me, va & ~0xFFFull, r->prot) == 0 ? 0 : -1;
}

int vibeos_umem_of_file(const vibeos_vma_t *r) {
    return r->backing == VIBEOS_BACKING_FILE && (r->backing_offset & VIBEOS_MM_MAPPED_TAG) != 0u &&
           r->backing_id >= 1u && r->backing_id <= VIBEOS_MM_MAPPED_FILES;
}

long vibeos_umem_file_page(const vibeos_mm_t *mm, const vibeos_vma_t *r, uint64_t va, void *page) {
    vibeos_file_t *f = vibeos_umem_of_file(r) ? mm->mapped[r->backing_id - 1u] : 0;
    long n;

    if (!f || !f->ops->pread) {
        return -VIBEOS_EINVAL;
    }
    n = f->ops->pread(f, (uint64_t)(uintptr_t)page, 4096u,
                      (r->backing_offset & ~VIBEOS_MM_MAPPED_TAG) + ((va & ~0xFFFull) - r->base));
    /* A view of the NT personality's is all there: zeros, where its file has
     * been cut since. */
    return n == 0 && r->user_prot != 0u ? 4096 : n;
}

uint32_t vibeos_umem_mapped_sweep(vibeos_mm_t *m) {
    uint8_t named[VIBEOS_MM_MAPPED_FILES];
    const vibeos_vma_t *v;
    uint32_t i, n = 0;

    for (i = 0; i < VIBEOS_MM_MAPPED_FILES; i++) {
        named[i] = 0;
    }
    for (v = m->vmas.head; v; v = v->next) {
        /* SHARED: a Windows view of memory only reserved (section.c). */
        if ((v->backing == VIBEOS_BACKING_FILE || v->backing == VIBEOS_BACKING_SHARED) &&
            (v->backing_offset & VIBEOS_MM_MAPPED_TAG) &&
            v->backing_id >= 1u && v->backing_id <= VIBEOS_MM_MAPPED_FILES) {
            named[v->backing_id - 1u] = 1;
        }
    }
    for (i = 0; i < VIBEOS_MM_MAPPED_FILES; i++) {
        if (!named[i] && m->mapped[i]) {
            vibeos_file_put(m->mapped[i]);
            m->mapped[i] = 0;
            n++;
        }
    }
    return n;
}

uint32_t vibeos_umem_mapped_id(vibeos_mm_t *m, vibeos_file_t *f) {
    uint32_t i, free_id = 0;

    for (i = 0; i < VIBEOS_MM_MAPPED_FILES; i++) {
        if (m->mapped[i] == f) {
            return i + 1u;
        }
        if (!m->mapped[i] && free_id == 0u) {
            free_id = i + 1u;
        }
    }
    /* Every slot taken: munmap gives back what it unmaps, so what is left
     * to find is a mapping MAP_FIXED or mremap replaced. */
    if (free_id == 0u && vibeos_umem_mapped_sweep(m) != 0u) {
        for (i = 0; i < VIBEOS_MM_MAPPED_FILES && free_id == 0u; i++) {
            if (!m->mapped[i]) {
                free_id = i + 1u;
            }
        }
    }
    if (free_id != 0u) {
        vibeos_file_get(f);
        m->mapped[free_id - 1u] = f;
    }
    return free_id;
}

/* A page of a mapped file just made, as its region has it. A view of the NT
 * personality's is marked besides, so that one the program has written is told
 * from one it has not. */
void vibeos_umem_file_page_made(vibeos_vmspace_t *v, const vibeos_vma_t *r, uint64_t va) {
    if (r->user_prot != 0u) {
        vibeos_umem_copied_vm(v, va, va + 4096ull, 1, 0);
        vibeos_umem_protect_vm(v, va, va + 4096ull, r->prot);
    }
}

static uint32_t g_memfd_seq;

/* A file on /tmp nothing will find, gone with its last reference: a name of
 * `stem` and a number, tried until one is free. Linux's memfd_create and
 * shmget, and NT's sections of memory alone (W3 step 5): memory with a file's
 * interface, on the filesystem here that keeps its files in pages it can
 * share. Lifted out of the Linux personality's fs.c when NT needed it. */
vibeos_file_t *vibeos_umem_hidden_file(const char *stem, long *err) {
    char path[48];
    vibeos_path_t w;
    vibeos_file_t *f;
    uint32_t seq, n, k, tries;

    *err = -VIBEOS_EEXIST;
    for (tries = 0; tries < 8u && *err == -VIBEOS_EEXIST; tries++) {
        char digits[10];

        /* The bound before the byte: a stem of 24 or more is cut there
         * without reading past it (code scanning #278). */
        for (n = 0; n < 24u && stem[n]; n++) {
            path[n] = stem[n];
        }
        seq = __sync_add_and_fetch(&g_memfd_seq, 1u);
        for (k = 0; k == 0u || seq != 0u; seq /= 10u) {
            digits[k++] = (char)('0' + seq % 10u);
        }
        while (k > 0u) {
            path[n++] = digits[--k];
        }
        /* And eight hex digits nobody can predict (M-291): with the counter
         * alone, a program that made the next eight names first denied every
         * section, memfd and shm segment after it. */
        {
            uint32_t rnd = 0;

            vibeos_random_read(&rnd, sizeof(rnd));
            path[n++] = '-';
            for (k = 0; k < 8u; k++, rnd >>= 4) {
                path[n++] = "0123456789abcdef"[rnd & 15u];
            }
        }
        path[n] = 0;
        *err = vibeos_path_walk("/", "/", path,
                                vibeos_open_walk_flags(VIBEOS_O_CREAT | VIBEOS_O_EXCL | VIBEOS_O_RDWR), &w);
        if (*err != 0) {
            return 0;
        }
        f = vibeos_open_path(&w, VIBEOS_O_CREAT | VIBEOS_O_EXCL | VIBEOS_O_RDWR, 0600u, err);
        if (f) {
            f->unlink_on_release = 1;
            *err = 0;
            return f;
        }
    }
    return 0;
}

/* Fill the page at `va` of a space that is not the running one, where one of
 * its own was just mapped: read into a page of the kernel's and copied. 0, or a
 * negative errno. */
static long fill_vm(vibeos_vmspace_t *v, uint64_t va, vibeos_file_t *f, uint64_t off) {
    void *page = ks_page_alloc();
    long n = -VIBEOS_ENOMEM;

    if (page) {
        n = f->ops->pread ? f->ops->pread(f, (uint64_t)(uintptr_t)page, 4096u, off) : -VIBEOS_EINVAL;
        if (n > 0 && ks_vm_copy(v, va, page, (uint32_t)n, 1) != 0) {
            n = -VIBEOS_ENOMEM;
        }
        ks_page_free(page, __func__);
    }
    return n;
}

/* `me` is the task a private mapping is filled as, or -1: then `space` may be
 * anybody's. */
static long map_file(int me, vibeos_vmspace_t *space, vibeos_procstate_t *ps, uint64_t base, uint64_t len,
                     vibeos_file_t *f, uint64_t off, int shared, const vibeos_vma_t *t) {
    const vibeos_prot_t access = t->prot;
    const vibeos_prot_t fill = (vibeos_prot_t)(VIBEOS_PROT_READ | VIBEOS_PROT_WRITE | VIBEOS_PROT_USER);
    const uint64_t pages = (len + 0xFFFull) / 4096ull;
    vibeos_vmspace_t v = *space;
    vibeos_vma_t r = *t;
    uint64_t i;
    long rc = 0;

    if (shared && !f->ops->share_page) {
        return -VIBEOS_ENODEV;   /* a file not kept in pages has none to share */
    }
    for (i = 0; shared && i < pages && rc == 0; i++) {
        /* The file's own page, which comes held: the mapping takes a
         * reference of its own and the one it came with is given back. */
        void *page = 0;
        int s = f->ops->share_page(f, off + i * 4096ull, &page);

        if (s == 1) {
            break;   /* past the file's last page: nothing there to share */
        }
        if (s < 0) {
            rc = s;
            break;
        }
        if (ks_map_page_vm(&v, base + i * 4096ull, page,
                           (vibeos_prot_t)(access | VIBEOS_PROT_SHARED)) != 0) {
            rc = -VIBEOS_ENOMEM;
        }
        ks_page_unhold(page);
    }
    /* Private: a page is read when it is touched (M-264), through a description
     * of the view's own - the caller's would keep its share mode, and a name to
     * be deleted with its last handle, for as long as the view. */
    if (!shared) {
        vibeos_file_t *own = f->ops->pread ? vibeos_file_twin(f) : 0;
        const uint32_t id = own ? vibeos_umem_mapped_id(ps->mm, own) : 0u;

        vibeos_file_put(own);
        if (id != 0u) {
            r.backing = VIBEOS_BACKING_FILE;
            r.backing_id = id;
            r.backing_offset = off | VIBEOS_MM_MAPPED_TAG;
            r.state = VIBEOS_VMA_DEMAND;
            /* In the low window the kernel's own map is there until opened, and
             * a touch of it is no missing page (WO-001). */
            return vibeos_vmspace_open_low(&v, base, base + pages * 4096ull) == 0 &&
                           vibeos_vma_insert_like(&ps->mm->vmas, base, pages * 4096ull, &r) == 0
                       ? 0 : -VIBEOS_ENOMEM;
        }
    }
    /* With no description to be had, now: a page of the process's own for
     * each, written while it is still writable, then given its protection. A
     * short read is the end of the file, and the rest stays zeros. */
    for (i = 0; !shared && i < pages && rc == 0; i++) {
        long n;

        if ((me < 0 ? ks_vm_map_anon(&v, base + i * 4096ull, fill) : ks_map_anon(me, base + i * 4096ull, fill)) != 0) {
            rc = -VIBEOS_ENOMEM;
            break;
        }
        n = me < 0 ? fill_vm(&v, base + i * 4096ull, f, off + i * 4096ull)
            : f->ops->pread ? f->ops->pread(f, base + i * 4096ull, 4096u, off + i * 4096ull)
                            : -VIBEOS_EINVAL;
        if (n < 0) {
            rc = n;
        }
    }
    r.backing = shared ? VIBEOS_BACKING_SHARED : VIBEOS_BACKING_FILE;
    r.backing_offset = 0;
    r.state = VIBEOS_VMA_PRESENT;
    if (rc == 0 && vibeos_vma_insert_like(&ps->mm->vmas, base, pages * 4096ull, &r) != 0) {
        rc = -VIBEOS_ENOMEM;   /* no region, no mapping: rolled back below */
    }
    if (rc != 0) {
        for (i = 0; i < pages; i++) {
            (void)vibeos_vmspace_unmap(&v, base + i * 4096ull);
        }
        ks_tlb_drain();
        return rc;
    }
    if (!shared && access != fill) {
        vibeos_umem_protect_vm(&v, base, base + pages * 4096ull, access);
    }
    return 0;
}

long vibeos_umem_map_file(int me, vibeos_procstate_t *ps, uint64_t base, uint64_t len,
                          vibeos_file_t *f, uint64_t off, int shared, const vibeos_vma_t *t) {
    vibeos_vmspace_t v = ks_vm(me);

    return map_file(me, &v, ps, base, len, f, off, shared, t);
}

long vibeos_umem_map_file_vm(vibeos_vmspace_t *v, vibeos_procstate_t *ps, uint64_t base, uint64_t len,
                             vibeos_file_t *f, uint64_t off, int shared, const vibeos_vma_t *t) {
    return map_file(-1, v, ps, base, len, f, off, shared, t);
}
