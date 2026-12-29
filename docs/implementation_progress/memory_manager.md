# Memory Manager Progress

Status: In Progress - P0 and P1 done, P2 written but **not certified**: P2 and P3 done: a process now records the regions it asked for, and munmap and mprotect consult that instead of walking page tables. Three concurrency defects found and fixed in P2 - publication order, release order, and two cores resolving one fault. The residual boot flakiness turned out to predate the whole rewrite and is tracked in [boot_repeatability.md](boot_repeatability.md). Details in [the plan](../mm/phases.md). Physical frames have one owner, in one file. Address spaces record what they own in the page-table entry, so nothing infers ownership from permission bits any more - which is what the premature-free family came from. No page-table write and no frame reference taken outside `kernel/mm/`, checked on every build.
Last review: 2026-08-30

## Implemented
- Early physical memory manager initialization in `kernel/mm/pmm.c`.
- Boot memory map interpretation and usable-range selection.
- Initrd overlap avoidance logic during PMM bootstrap.
- Page allocation primitive for early kernel/runtime test path.
- Deterministic multi-page contiguous allocation primitive (`vibeos_pmm_alloc_pages`) plus allocation footprint introspection.
- x86_64 runtime frame allocation now obtains page frames from the PMM for task and address-space bring-up rather than relying solely on static test storage.
- **Frame reference counting, which is what makes copy-on-write safe.** One byte per frame over the allocator's region, taken out of that region at boot. Zero means "one owner", so the ordinary unshared case costs no bookkeeping at all and only sharing writes to the table. The count saturates at 255 rather than wrapping: past that a frame is simply never reclaimed, which leaks a page instead of freeing one somebody is still using. Address-space teardown and the copy-on-write fault both drop a reference and free only when they were the last owner.
- **Copy-on-write accounting.** `g_cow_shared` and `g_cow_copied` are printed at the end of the boot self-test as `[MM] COW_STATS shared=... copied=...` - 1221 shared to 24 copied on the boot this was written against. The report exists because a mechanism that is never exercised and a mechanism that is broken look identical from outside. No gate asserts the numbers; what is gated is that forking and exec'ing programs keep working.

### Virtual memory, folded in from virtual_memory.md

That file was a second account of the same subsystem and the two had already
contradicted each other once, so it is gone and this is the only one. What was
still true of it:

- **The kernel runs on page tables it built.** Four levels, the first 4 GiB
  identity-mapped with 2 MiB pages, CR3 loaded with kernel-owned tables rather
  than the firmware's. A non-identity mapping is written through and confirmed
  translated, so this is arbitrary virtual-to-physical control and not an
  equivalent identity swap.

- **Copy-on-write fork on those tables.** `fork` rewrites each writable user
  leaf read-only with `PTE_COW` in both address spaces and raises the frame's
  reference count; a write takes a fault that resolves by taking the permission
  back when this process turned out to be the only owner, and by copying
  otherwise. A page that was never writable is shared as-is - marking it
  copy-on-write would turn a genuine protection violation into a silent
  success.

- **Both user windows.** The high one Giano OS programs link into, and the low one
  a Linux `ET_EXEC` image lives in, inside the kernel's identity map. A fork
  that skipped the low window would hand the child an address space with no
  program in it. Phase P2 makes this one implementation chosen by address rather
  than two functions a caller has to pick between.

- **Cross-core TLB shootdown**, sent only to the cores running the address space
  being changed, because `syscall` clears IF and a broadcast times out against
  cores sitting in a system call.

What that file listed as pending is now the plan in [docs/mm/](../mm/README.md):
demand paging and a page cache are phase P4, and the portable model becoming the
live authority is what P1 and P2 are doing. `kernel/mm/vm.c` remains an early
portable sketch with no runtime role; `kernel/mm/vmspace.c` is the one being
built to replace it.

### The address-space layer (rewrite phase P2)

**This is the phase that repairs the defect - and it is not finished.**

A 48-boot run came back 27 clean. Everything below describes code that is
written, host-tested, sabotage-checked and green on a single boot; none of that
is the criterion, and the criterion says no. The failures are a wedge in
userland and one run where the stress service reported a defect. What they are
not is the old premature-free family: `FREE_WHILE_MAPPED` is silent, the three
must-be-zero counters are zero, and the torture run finds no disagreement with
its model. Step 2 alone was 16 boots out of 16, so the cause lies in the five
commits after it.

`kernel/mm/vmspace.c` is the only code that writes a page-table entry.
`VIBEOS_PTE_OWNED` - bit 11 - is set by `vibeos_vmspace_map` and by nothing
else, and teardown, `munmap` and `fork` act on exactly the entries carrying it.

What that replaces is four generations of *inference*. The question "does this
address space own this frame?" was answered by looking at permissions: is the
entry present, does it carry `PTE_USER`, does it sit in the low window. Every
one of those is a statement about access, and each was wrong in a different
case:

- A `PROT_NONE` guard page has no `PTE_USER` and is owned. Selecting on that
  bit leaked a thread stack per thread, and made `fork` hand a child of a
  threaded process an address space with holes where its guards belonged.
- An identity-split entry is present and writable and belongs to the kernel.
  Selecting on *that* freed the kernel's own page tables at teardown, and the
  machine stopped with no output at all - no panic, because there was no kernel
  left to fault from.

The answer is written down now, at the moment it becomes true, in the same word
of memory as the mapping it describes. There is nothing left that can drift.

The compiler helps keep it that way: `hw_page_get` became unused the moment the
mapping functions moved, because taking a reference on a user frame now happens
in exactly one place. `scripts/dev/check-mm-layering.sh` runs on every build and
fails if a page-table write or a `vibeos_frame_get` appears outside
`kernel/mm/`.

**Two bugs fixed rather than moved**, both reachable from an ordinary program:

- `mprotect` granted write access to a copy-on-write page on request. Such a
  page is read-only *because it is shared*, so this let a forked process write
  straight into a page its parent was still reading. It now stays read-only;
  the write faults, the fault copies, and the program gets what it asked for one
  fault later.
- `fork` skipped `PROT_NONE` pages in the low window. Fixing it raised
  `cow_shared` from 0xbd2 to 0xc09 per boot - fifty-five pages that had never
  been cloned at all.

**And one nearly shipped.** The plan specified bit 9 for the ownership mark;
`PTE_COW` is 0x200, which is bit 9. Every mapped page would have read as
copy-on-write, so a write fault on a genuinely read-only page would have been
resolved by granting the write. Sixteen clean boots showed nothing. A
`_Static_assert` now makes the two bits provably different.

**And one wedged the boot.** Moving the copy-on-write fault into the layer
meant it allocated a frame directly, and until then every allocation had gone
through an architecture wrapper that took the memory lock. Two cores resolving
a fault at the same moment corrupted the free list. The lock lives inside the
frame layer now: a layer several cores can drive has to defend itself, because
"remember to hold the memory lock" is not a property a compiler checks - and it
held for exactly one phase.

Fifteen sabotage cases in `scripts/dev/cases/mm-vmspace.txt`, all confirmed red,
scored on the host in about a second each rather than by booting.

### The frame layer (rewrite phase P1)

Everything in the section below describes the scheme this replaced. It is kept
because the reasoning is still the reason the new one is shaped as it is.

`kernel/mm/frame.c` is now the only code that owns a free list or a reference
count, and it is host-tested: allocation, sharing, double release, a release of
something the table does not describe, poison verified on reuse, reservation,
contiguous allocation broken by a reservation, and a never-freed frame that must
*not* be reported as corrupt. Each was confirmed to go red by breaking the code
it protects.

What changed in substance, rather than in location:

- **An allocation owns its frame** (decision D9). A caller that allocates in
  order to map hands the frame to the address space and lets go; a caller that
  allocates for the kernel holds the only reference. Releasing the last
  reference and reclaiming the frame are one operation, so there is no longer a
  moment in which a frame has no owners and is not yet free - the state every
  defect here has lived in.

- **The free list moved out of the pages.** It used to be a pointer in the first
  word of every reclaimed page, so the poison could not cover the whole page and
  the check had to skip the first two words. The list is threaded through the
  frame descriptors now; a freed page is poison end to end.

- **The bootstrap allocator is closed, not merely unused.** It was still serving
  the GUI back buffer after the frame layer had adopted the region - several
  megabytes the frame table described as free and handed to a process, with the
  desktop rendering over its memory. No detector fired: nothing had been freed
  early, the frames were given out twice. That is the failure mode of having two
  allocators, and it is why closing it is a correctness rule.

- **`meminfo` is one picture.** The states partition the total exactly and the
  boot gate fails if they do not. The same walk reports `largest_free_run`, so
  free memory that is too scattered to satisfy a contiguous request is a number
  somebody can read rather than an allocation failure nobody can explain.
  Compaction itself is phase P6.

### Frame ownership, redesigned (the scheme P1 replaced)

The reference count now means what it says: the number of address spaces that
map a frame. One owner is 1, nobody is 0, and a frame is freed at 0. The
previous scheme counted "owners beyond the first", so zero meant one owner and
every path carried a mental offset of one - and an untracked frame answered
"yes, free it", so a missed increment produced silent corruption rather than an
error. That default is reversed: a frame the table cannot describe is never
freed. A leak can be measured; freeing a page somebody is running on cannot.

Counting happens where mappings are made and unmade - `hw_map_page`,
`hw_map_low_user_page`, and the paths that clear a user PTE - rather than being
the caller's responsibility to remember.

Two mistakes made during this change are worth keeping, because both were
caught by the detector rather than by reading:

- Counting on `PTE_USER` missed `PROT_NONE` mappings, which a C library uses to
  reserve a thread stack and only later makes user-accessible with `mprotect`.
  211 frames per boot were reported as having no owners.
- Then releasing on `PTE_PRESENT` in the low window released the 511 identity
  entries left behind when a 2 MiB leaf is split - kernel memory, never counted,
  but pointing at frames inside the allocator, so the release decremented
  *other people's* counts.

**Still open.** `hw_aspace_destroy` occasionally frees a frame that another live
process maps, about three boots in sixteen, and the count agrees it was the last
owner - `owners_after_put=0`. So the count is consistent with itself and wrong
about the world: something maps a frame without the count knowing. No leaf write
outside the two mapping functions accounts for it, which points at shared page
tables rather than shared leaves.

The deeper answer is that there is no single owner of a mapping. Address spaces
are built in `hw_proc_create`, `hw_aspace_copy_user`, `hw_aspace_copy_low_user`,
the copy-on-write fault and `mprotect`, and torn down in two places with
different rules for the two windows. Counting was added to two of those; making
it reliable means giving mappings one owner, not more counters.

### Anonymous memory on demand (2026-12-26)

A private anonymous mapping, the break and what mremap adds to either are a
region marked `VIBEOS_VMA_DEMAND` and nothing else until a page is touched;
`hw_stack_grow` makes the page then, as it always did for the stack and for
NT's committed memory (M-264, M-310). `vibeos_umem_commit_room` refuses a
writable mapping larger than memory and swap together. The `[MEM]` line counts
the pages made so: `demand_zeroed`.

A touch that finds no memory past the watermarks ends the process with the most
pages in memory, by SIGKILL (`oom_ended`), and waits for them (`hw_oom_wait`).
The reverse map counts them for each address space as it lists them
(`vibeos_rmap_root_pages`), and `vibeos_oom_pick` chooses: never init, and
nobody when the one that touched has as many - then that one ends
(`demand_refused`). One process is ended at a time, and the next not for ten
seconds: the pages of a large one take that long to come back.

A private mapping of a file is the same promise with a file behind it: the
region names the file (`vibeos_mm_t.mapped`) and `hw_demand_file_fill` reads
the page when it is touched, into a page of the process's own (`demand_file`).
What the file holds by then is what the program sees, as on Linux, and a page
past the file's last is SIGBUS. A Windows program's view of a file is the same
region with the copy mark on each page made, and zeros past the end.

The region pool grows a page at a time when it runs low (M-210), and a long
unmap or mprotect lets the interrupts in as it goes (M-317).

What it cost to get there: a task can now be taken off its core inside a page
fault that came from ring 3, where the CPU has loaded ss with zero. The check
on a context about to be entered had never seen one and stopped the machine.

## Superseded by a rewrite

The arrangement described above is being replaced rather than repaired. One
defect - a frame released while another address space maps it - has survived
four fixes, because ownership is inferred from hardware bits rather than
recorded. See [ADR-0007](../adrs/ADR-0007-centralised-memory-management.md) and
the plan in [docs/mm/](../mm/README.md).

Work proceeds in phases P0 to P7; P2 is the phase that repairs the defect.
Nothing in this file is being changed in the meantime, so that it remains an
accurate description of what is running.

## Pending
- A gate on the copy-on-write counters, so a fork that silently went back to eager copying would fail the boot rather than be noticed by someone reading the log.
- Buddy or segregated allocator for long-lived runtime.
- Zone policy (DMA/normal/highmem-like partitions where applicable).
- Allocation diagnostics for fragmentation and pressure trends.
- Ownership for frames shared by anything other than fork: file-backed mappings and DMA are not refcounted, because neither exists yet.
- A refcount wider than a byte, so a heavily shared frame is reclaimed rather than deliberately leaked at 255 owners.

## Next checkpoint
- Add refcount diagnostics and memory-pressure stress coverage before replacing the current allocator backend.

## Status history

Moved verbatim from the status cell of `docs/implementation_progress.md` on
2026-09-29, when that table was compacted to one or two sentences per area.
The table says where things stand; this is how they got there.

### Memory Manager (as of 2026-09-29)

**Rewrite underway** (ADR-0007). **P0-P3 done; P4 done: the staging buffer is no longer a requirement and has shrunk from 6 MiB to 128 KiB - what held that up turned out to be `vibeos_frame_init` leaving the descriptor flags uninitialised, so the poison detector reported 3019 use-after-frees in a boot with none ([mm_frame_init_flags.md](implementation_progress/mm_frame_init_flags.md)); P6 done (reverse map audited every fork, watermarks and pinning wired, compaction with a fragmentation test); P5 now runs on the machine: an 8 MiB contiguous file on the boot volume gives swap 2048 slots, the boot writes a page through the area and finds it again by reading SWAPFILE.BIN through the filesystem, and the fault handler brings a swapped page back - what is still unproved is the eviction path itself, since `freed_anon` stays zero on a machine nothing runs short of memory ([mm_swap_file.md](implementation_progress/mm_swap_file.md)); P7 done: **the soak is proved** - 26 frames lost at 120 stress rounds and 28 at 12000, so the loss is a fixed cost rather than a per-fork leak. Getting that number honestly meant fixing the machine: the wait for userland to finish treated a blocked task as retired, so the accounting was being sampled mid-fork ([mm_soak.md](implementation_progress/mm_soak.md)). **latency is proved too**: every wait a syscall can reach is bounded, each bound now increments a counter, and the gate asserts them - `VIBEOS_BLK_TIMEOUT` was asserted by the gate and produced by no driver, so that assertion was green and could not go red ([mm_latency.md](implementation_progress/mm_latency.md)). **P7 is done**; what remains for the plan as a whole is exercising the eviction path under real memory pressure**. Physical frames have one owner in `kernel/mm/frame.c`; address spaces record what they own in the page-table entry (`kernel/mm/vmspace.c`), so nothing infers ownership from permission bits any more. No page-table write outside `kernel/mm/`, checked on every build. Host tests, 150 torture seeds and single boots are green; the repeat-boot criterion is not, and closing that comes before P3. Plan in [docs/mm/](mm/README.md); current state in [memory_manager.md](implementation_progress/memory_manager.md)
