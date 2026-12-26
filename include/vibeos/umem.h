/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef VIBEOS_UMEM_H
#define VIBEOS_UMEM_H

/* A process's address space as every personality changes it
 * (kernel/abi/mem/umem.c). Linux's mmap and munmap and NT's
 * NtAllocateVirtualMemory and NtFreeVirtualMemory ask the same questions -
 * what is in this range, where is there room, may the process have more -
 * and take a range out the same way. They were Linux's own until W3 needed
 * them a second time.
 *
 * Every function here runs under the process's mm lock (ks_mm_lock). */

#include <stdint.h>

#include "vibeos/procstate.h"
#include "vibeos/vmspace.h"
#include "vibeos/vma.h"
#include "vibeos/file.h"

/* The first region overlapping [base, base + len), or null. */
vibeos_vma_t *vibeos_umem_region_in(vibeos_procstate_t *ps, uint64_t base, uint64_t len);

/* Does every page of [addr, end) lie in some region? */
int vibeos_umem_covered(vibeos_procstate_t *ps, uint64_t addr, uint64_t end);

/* RLIMIT_AS: may `more` bytes be added to what the process's regions describe? */
int vibeos_umem_as_room(const vibeos_procstate_t *ps, uint64_t more);

/* Can `bytes` of memory nothing has touched yet be promised at all: is it no
 * more than the machine has, swap included? */
int vibeos_umem_commit_room(uint64_t bytes);

/* Private anonymous memory at [base, base+len), made a page at a time on first
 * touch: a region and nothing else. 0, or -1 when it could not be recorded.
 * The range is free, and above the kernel's identity map (ks_user_fixed_ok). */
int vibeos_umem_promise(vibeos_procstate_t *ps, uint64_t base, uint64_t len, vibeos_prot_t prot);

/* Address space for `bytes` that nothing occupies, at a multiple of `align` (a
 * power of two, at least a page), or 0. */
uint64_t vibeos_umem_place(vibeos_procstate_t *ps, uint64_t bytes, uint64_t align);

/* The same, inside [lo, hi]: no byte below `lo` or above `hi` - Windows'
 * MEM_ADDRESS_REQUIREMENTS. vibeos_umem_place is this with the whole window. */
uint64_t vibeos_umem_place_in(vibeos_procstate_t *ps, uint64_t bytes, uint64_t align,
                              uint64_t lo, uint64_t hi);

/* Take [addr, end) out of task `me`'s address space: the regions, then the
 * pages. 0, or a negative errno (-ENOMEM when a region could not be split). */
long vibeos_umem_unmap(int me, vibeos_procstate_t *ps, uint64_t addr, uint64_t end);
/* The same on an address space held by its tables rather than a slot's: one
 * a caller reached into from outside (NT, W7 step 1). */
long vibeos_umem_unmap_vm(vibeos_vmspace_t *v, vibeos_procstate_t *ps, uint64_t addr,
                          uint64_t end);

/* A page a region promises and nothing has made yet: in a region made on first
 * touch (W3), with no entry. mprotect and mlock ask, because "mapped" no
 * longer means "there" - an image's .bss is such a region until it is reached. */
int vibeos_umem_untouched(int me, vibeos_procstate_t *ps, uint64_t va);

/* Make such a page now, as the first touch would: 0 if it is there afterwards
 * (made, or there already, or not a page a region promises), -1 if no frame
 * could be had. */
int vibeos_umem_make(int me, vibeos_procstate_t *ps, uint64_t va);

/* Is `r` a private mapping of a file the program opened, filled a page at a
 * time by the fault (M-264)? */
int vibeos_umem_of_file(const vibeos_vma_t *r);

/* The bytes of the page at `va` of such a region of `mm`, into the zeroed page
 * `page`: how many there were, 0 past the file's last - a page the program may
 * not touch, SIGBUS on Linux - or a negative errno. Under the mm lock, which
 * is what keeps the file. */
long vibeos_umem_file_page(const vibeos_mm_t *mm, const vibeos_vma_t *r, uint64_t va, void *page);

/* Such a page has just been mapped: whatever else its region wants of it. */
void vibeos_umem_file_page_made(vibeos_vmspace_t *v, const vibeos_vma_t *r, uint64_t va);

/* The number a private file mapping's region names `f` by: a slot of the
 * address space's table of mapped files, plus one, which holds a reference; 0
 * when it is full of files regions still name (#74). And: let go of every file
 * no region names any more, saying how many. Under the mm lock. */
uint32_t vibeos_umem_mapped_id(vibeos_mm_t *m, vibeos_file_t *f);
uint32_t vibeos_umem_mapped_sweep(vibeos_mm_t *m);

/* A file on /tmp that nothing names, gone with its last reference; `stem` is
 * its path's prefix ("/tmp/.shm-"). Null with *err set when none could be made.
 * Not under the mm lock: it walks a path. */
vibeos_file_t *vibeos_umem_hidden_file(const char *stem, long *err);

/* Map `len` bytes of file `f` from `off` at [base, base+len) of task `me`, and
 * describe them with a region like `t` (its protection, spelling and
 * allocation; the backing is set here). Shared: the file's own pages, which a
 * store reaches - only a filesystem that keeps its files in pages can give
 * them, -ENODEV otherwise; pages past the file's end are left out. Private:
 * pages of the process's own, read as they are touched, zeros past its end. All or
 * nothing: 0, or a negative errno with nothing mapped. Under the mm lock. */
long vibeos_umem_map_file(int me, vibeos_procstate_t *ps, uint64_t base, uint64_t len,
                          vibeos_file_t *f, uint64_t off, int shared, const vibeos_vma_t *t);
/* The same into an address space that need not be the caller's. */
long vibeos_umem_map_file_vm(vibeos_vmspace_t *v, vibeos_procstate_t *ps, uint64_t base, uint64_t len,
                             vibeos_file_t *f, uint64_t off, int shared, const vibeos_vma_t *t);

/* Give the pages of [addr, end) that exist the protection `prot`: present
 * ones, swapped ones, copy-on-write ones as the page-table layer keeps each.
 * The region list is the caller's to have changed first. */
void vibeos_umem_protect_pages(int me, uint64_t addr, uint64_t end, vibeos_prot_t prot);
void vibeos_umem_protect_vm(vibeos_vmspace_t *v, uint64_t addr, uint64_t end, vibeos_prot_t prot);
/* Have the next store to each page of [addr, end) copy it, or undo that
 * (vibeos_vmspace_set_copied); protected after, as the program asked. */
void vibeos_umem_copied_vm(vibeos_vmspace_t *v, uint64_t addr, uint64_t end, int on, int shared);

#endif
