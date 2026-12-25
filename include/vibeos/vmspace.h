/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef VIBEOS_VMSPACE_H
#define VIBEOS_VMSPACE_H

#include <stdint.h>

#include "vibeos/mm_model.h"

/* L1: address spaces. The only code that writes a page-table entry.
 *
 * This layer exists to make one question answerable: *does this address space
 * own this frame?* Today's kernel infers the answer from hardware bits - is the
 * entry present, does it carry PTE_USER, is it inside the window a process can
 * reach - and every one of those is a permission, not an ownership record. The
 * inference has been wrong four times, each time freeing a frame another
 * process was still running from, and each time the fix was a better inference.
 *
 * So ownership stops being inferred. `map` takes a reference on the frame and
 * records that it did, in the entry itself; `unmap` and `destroy` release
 * exactly the entries carrying that mark. Nothing else in the kernel calls
 * vibeos_frame_get or vibeos_frame_put on a user frame.
 *
 * See docs/mm/architecture.md L1 for the reasoning, and docs/mm/phases.md P2
 * for the order this was built in.
 */

/* Bit 11 of a page-table entry. x86-64 leaves bits 9-11 to software, and this is
 * the whole mechanism: an entry this layer installed says so, and an entry that
 * arrived some other way - an identity mapping split to finer granularity, a
 * table shared with the kernel - does not.
 *
 * Bit 11, not bit 9, and the difference nearly shipped. The plan said bit 9
 * because bit 9 was documented as free; it is not - PTE_COW in the x86-64 code
 * is 0x200, which is bit 9. Sharing them makes every mapped page read as
 * copy-on-write, so a write fault on a genuinely read-only page would be
 * resolved by granting the write instead of killing the process. Sixteen clean
 * boots did not show it, because the two bits only disagree on a path that
 * needs a fault on a page a program is not allowed to write.
 *
 * The distinction matters most where it is least obvious. A PROT_NONE guard
 * page has no PTE_USER and is still owned, which is why "not user-reachable"
 * was never a safe test for "not ours". An identity-split entry has PTE_WRITE
 * and is not owned, which is why "writable" was not one either. */
#define VIBEOS_PTE_OWNED (1ull << 11)

/* This entry names a swap slot rather than a frame.
 *
 * Only meaningful when PTE_PRESENT is clear, which is what makes it safe to
 * put in bit 10: the hardware never looks at a non-present entry, so the whole
 * of it is the kernel's to use. The slot number lives in the address field,
 * where the frame number would be - the two are never both true, and giving
 * them the same bits means a walk that forgets to check is looking at an
 * address that cannot be valid rather than at a plausible one. */
#define VIBEOS_PTE_SWAPPED (1ull << 10)

/* A swap-out is writing this page, and took its write permission to do it.
 *
 * Only on a present entry, and only on one that *was* writable: the marker says
 * "restore the write bit if anybody stores here", and that is a lie about a page
 * that was read-only - granting it would be the bit-9 defect above again. Bit
 * 52, which the hardware ignores in a leaf entry and PTE_ADDR_MASK excludes.
 *
 * Why it exists (M-056). A swap-out used to mark the entry "swapped" *before*
 * writing the page, so a fault in that window read a slot not yet written, and
 * a munmap in it freed a slot still being written into. Now the entry stays
 * present and readable while the page is written; a store faults and cancels
 * the swap-out (vibeos_vmspace_fault restores the write bit); and only a final
 * compare-exchange, from exactly this marked entry to the swapped one, commits
 * it. Anything that touched the entry meanwhile - a cancelled store, munmap,
 * fork, mprotect, compaction - makes that exchange fail and the swap-out is
 * abandoned with nothing lost.
 *
 * Three places honour it, the same three copy-on-write needed: the fault
 * handler (cancel, user or kernel mode), hw_user_range_ok (writable, not
 * refused), and every path that rebuilds an entry (mprotect drops it; fork
 * treats it as writable and shares copy-on-write). */
#define VIBEOS_PTE_SWAPOUT (1ull << 52)

/* This page is shared, not private: fork maps the same frame into the child
 * with the same access instead of making both sides copy-on-write.
 *
 * Bit 53, ignored by the hardware in a leaf and outside PTE_ADDR_MASK like the
 * swap-out marker beside it. Everything that rebuilds an entry has to decide
 * what a shared page means to it, and the list is short because most of them
 * already leave alone what they do not own:
 *
 *   fork        shares it as it stands, write bit included
 *   the fault   never sees a copy-on-write mark on one, so a store to a
 *               read-only shared page is the violation it looks like
 *   mprotect    changes the access bits and nothing else
 *   page-out    refuses it: an entry in swap names a slot, and two address
 *               spaces bringing one page back would each get a frame of their
 *               own - the sharing would end silently, at the next reclaim
 *
 * A shared page of a file is the file's own page: the filesystem holds a
 * reference to the frame and so does every mapping, and whoever lets go last
 * frees it. */
#define VIBEOS_PTE_SHARED (1ull << 53)

/* This page stays in memory: mlock (docs/abi/ L3 step 4).
 *
 * Bit 54, beside the shared mark and ignored by the hardware like it. Page-out
 * refuses an entry that carries it. It is the mapping's, not the frame's: a
 * fork does not hand it to the child (Linux does not inherit locks either),
 * while everything that rebuilds the entry in place - the copy a write fault
 * makes, a change of protection, a move to another address - keeps it. */
#define VIBEOS_PTE_LOCKED (1ull << 54)

/* A copy-on-write page the program may not store into as things are (M-340).
 *
 * Bit 55, meaningful only beside the copy-on-write mark. That mark says the
 * frame may be somebody else's too, which is true whatever the protection is;
 * without this one a store into a page made read-only after a fork was taken
 * for the copy's, and granted. mprotect sets and clears it, fork, page-out and
 * page-in carry it, and the fault refuses the store. */
#define VIBEOS_PTE_NOSTORE (1ull << 55)

typedef struct vibeos_vmspace {
    uint64_t root_phys;     /* what goes in CR3 */
    uint64_t *root;         /* the same table, through the backend's mapping */
} vibeos_vmspace_t;

/* Everything machine-specific, supplied once at boot - and supplied by a host
 * test as a handful of malloc'd pages, which is what lets the walking logic be
 * tested without a virtual machine. The page-table *format* is real x86-64 in
 * both cases; only where the memory comes from differs. */
typedef struct vibeos_vmspace_backend {
    /* A physical address as something this code may read and write. Null means
     * not addressable, and every path treats that as a failure rather than
     * writing somewhere else. */
    void *(*map_phys)(uint64_t phys);

    /* A zeroed frame for a page table, and its release. These go to the frame
     * layer in the kernel; a test can hand out anything it likes. */
    uint64_t (*alloc_table)(void);
    void (*free_table)(uint64_t phys);
    /* Swap transfers, supplied by whoever owns a swap area. Absent means this
     * kernel has no swap, and page-out simply never succeeds - which is a
     * configuration, not a failure. */
    int (*swap_write)(uint32_t slot, void *page);
    int (*swap_read)(uint32_t slot, void *page);

    /* Installed in slot 0 of every new address space: the kernel's identity
     * map, shared and never freed. Zero leaves the slot empty, which is what a
     * host test wants. */
    uint64_t kernel_pml4e;

    /* Below this address, the kernel reaches memory by identity mapping, and a
     * user page there has to be carved out of tables shared with every other
     * address space. Zero disables the low window entirely. */
    uint64_t identity_limit;

    /* The shared tables that carving has to un-share first. `shared_pd` returns
     * the shared page directory for a given GiB, or null if that GiB has none.
     * Both may be null when there is no low window. */
    const uint64_t *shared_pdpt;
    const uint64_t *(*shared_pd)(uint32_t gib);

    /* Invalidate one address on this core, and tell the other cores running
     * this address space that a translation narrowed. Either may be null; a
     * host test supplies neither. */
    void (*invlpg)(uint64_t va);
    void (*shootdown)(uint64_t root_phys);

    /* Release a frame that has just been unmapped, when releasing it *now*
     * would be unsafe.
     *
     * unmap clears the entry, invalidates this core's translation and puts the
     * frame back. On one core that is complete. On four it is not: a thread of
     * the same process on another core can still hold the old translation, so
     * it can write into a frame that has already been handed to somebody else.
     *
     * A synchronous shootdown is the obvious answer and was measured to be the
     * wrong one - `syscall` clears IF, so a core inside a syscall cannot answer
     * the IPI, and munmap runs far more often than fork. Two runs in
     * twenty-four failed with acknowledgements short.
     *
     * So the frame is handed to whoever supplies this instead, to be released
     * once every core has demonstrably dropped the translation. Null means
     * release immediately, which is correct for a uniprocessor and for a host
     * test, and is what this layer did before the hook existed.
     *
     * `root_phys` is the address space the frame was unmapped from. Only a core
     * that has that space loaded can hold the old translation, so a backend
     * that knows no other core does may release at once (M-061). */
    void (*release_deferred)(uint64_t root_phys, uint64_t phys);

    /* How many references to `phys` release_deferred is holding right now.
     *
     * Unmapping removes the reverse-map entry at once and hands the reference to
     * release_deferred, which gives it back only once every core has dropped the
     * translation. For that long a frame has one more owner than holders, by
     * design - and fork's audit, comparing the two, called it a mismatch. Null
     * means nothing is ever held. */
    uint32_t (*quarantined)(uint64_t phys);

    /* A swapped-out entry is going away - munmap, or the address space being
     * torn down - and nothing will read its slot again. This layer cannot free
     * a slot itself (it must not depend on the swap map), so it says so here.
     * Null means nothing is told, and the slot leaks: which is what happened to
     * every swapped page of every process that exited, until M-063.
     * `entry` is where the slot was named - the page-table word that held it -
     * so that a slot given back twice says whether one entry was released
     * twice or two entries named it (M-070). */
    void (*swap_release)(uint32_t slot, const volatile uint64_t *entry);

    /* Bring a swapped-out page back in, for an operation that needs it
     * resident - fork, which shares frames and has no frame to share for a page
     * that is on disk. 0 when the entry is present afterwards. Null means such
     * an entry cannot be forked, and the fork fails rather than handing the
     * child an address space with a hole in it (M-063). */
    int (*swap_bring_in)(struct vibeos_vmspace *as, uint64_t va);
} vibeos_vmspace_backend_t;

int vibeos_vmspace_init(const vibeos_vmspace_backend_t *backend);

/* Which operation of this layer is running, as a name.
 *
 * Instrumentation, not bookkeeping. Two versions of the copy-on-write fault
 * handler with identical reference arithmetic behave differently, and reading
 * them side by side has now failed several times - so the kernel is made to say
 * which operation is releasing a frame that somebody still maps, instead of
 * being reasoned about. Racy across cores on purpose: a name that is usually
 * right costs one store and beats a correct silence. */
const char *vibeos_vmspace_current_op(void);

/* Who this core is, for the line above.
 *
 * Registered rather than assumed: this layer is portable and has no business
 * knowing how a CPU reports its own identity. Registration rather than a weak
 * symbol, because a weak definition does not resolve across objects under
 * PE/COFF and the Windows job proved it. Until something registers, every core
 * answers 0 - correct on the boot processor, and honest rather than wrong
 * elsewhere. */
void vibeos_vmspace_set_cpu_id(uint32_t (*fn)(void));

/* A fresh address space sharing the kernel's identity map. */
int vibeos_vmspace_create(vibeos_vmspace_t *out);

/* Release everything this address space owns, and the tables it owns privately.
 *
 * "Owns" is the ownership bit and nothing else. The kernel's shared tables are
 * left alone because they were never marked, not because of a test on where
 * they sit or what permissions they carry - which is the distinction that took
 * four attempts to get right. */
int vibeos_vmspace_destroy(vibeos_vmspace_t *as);

/* Make [va, end) of the low window empty in this address space, where the
 * kernel's identity map would otherwise stand: present for ring 0, so a first
 * touch would arrive as a protection fault on a page that is there and never be
 * given one. For memory made on first touch; what is mapped is left. 0, or -1
 * without memory for the tables. Above the window it does nothing. */
int vibeos_vmspace_open_low(vibeos_vmspace_t *as, uint64_t va, uint64_t end);

/* Map one 4 KiB page, taking a reference on the frame.
 *
 * Chooses between the two windows by address: above `identity_limit` this walks
 * and creates tables normally; below it, the shared identity tables are
 * un-shared and a 2 MiB leaf split into 512 identity entries first, so the
 * kernel's own view of that region is unchanged and only the one entry the
 * process asked for is replaced. That used to be a second public function every
 * caller had to remember to choose. */
int vibeos_vmspace_map(vibeos_vmspace_t *as, uint64_t va, uint64_t pa,
                       vibeos_prot_t prot);

/* The same, with the hardware leaf bits given directly.
 *
 * This exists for one reason: copy-on-write is marked with an
 * available-to-software bit that vibeos_prot_t has no word for, and fork must
 * install a mapping that carries it. Rather than widen the portable protection
 * type with an x86-64 detail, the architecture passes the leaf it wants and
 * this layer adds the ownership bit and takes the reference exactly as the
 * prot-based form does.
 *
 * It is not a way round the layer. The reference and the ownership mark are
 * still written here and nowhere else - which is the whole property being
 * defended. Phase P5 moves the copy-on-write logic itself in, and this can go
 * when it does. */
int vibeos_vmspace_map_raw(vibeos_vmspace_t *as, uint64_t va, uint64_t pa,
                           uint64_t leaf_flags);

/* Change the permissions on a page that is already mapped.
 *
 * Read-modify-write, touching only the bits that describe access. Everything
 * else in the entry - the frame, the ownership mark, the copy-on-write mark -
 * is left exactly as it was, because those record facts that a change of
 * permission does not alter.
 *
 * Write access to a copy-on-write page is refused rather than granted, and
 * that is deliberate: such a page is read-only *because it is shared*, not
 * because the program may not write it. Handing out the write bit would let
 * one process write into a page another one is still reading, which is
 * precisely the corruption fork's sharing exists to prevent. The mapping stays
 * read-only, the write faults, and the fault handler makes the copy and grants
 * the access - so the program sees what it asked for, one fault later.
 *
 * `mark` is set on success to the pending access, so the caller can record
 * that the page will still take a fault. Pass null to ignore it. */
int vibeos_vmspace_protect(vibeos_vmspace_t *as, uint64_t va, vibeos_prot_t prot);

/* Make the page at `va` one its next store copies, for a mapping whose program
 * asked for exactly that (NT's PAGE_WRITECOPY), or make it what it was. With
 * `shared` the mapping is of a file's own pages: only a page still marked
 * shared is changed, and undoing gives the mark back to a page not copied yet;
 * without it any page is changed, and undoing changes nothing - the fault finds
 * a page with one owner and hands it over as it is. 0, or -1 with nothing
 * mapped there. Never leaves the page writable: vibeos_vmspace_protect after. */
int vibeos_vmspace_set_copied(vibeos_vmspace_t *as, uint64_t va, int on, int shared);
/* Is the page at `va` still to be copied by a store? 1 too when none is there. */
int vibeos_vmspace_copy_pending(vibeos_vmspace_t *as, uint64_t va);
/* Has anything been stored through the entry at `va`? The CPU's own mark. A
 * copy a store made counts from that store. 0 when nothing is there. */
int vibeos_vmspace_written(vibeos_vmspace_t *as, uint64_t va);
/* Make that mark, as if a store had been: for a buffer a read may fill. Nothing
 * where nothing is mapped, or where no store may be. */
void vibeos_vmspace_mark_written(vibeos_vmspace_t *as, uint64_t va);
/* Take that mark off the `n` pages at `va`, for a program that asks what was
 * written since it last asked. When it returns, a store on any core marks its
 * page again. */
void vibeos_vmspace_forget_written(vibeos_vmspace_t *as, const uint64_t *va, uint32_t n);

/* Unmap one page, releasing the reference if this address space owned it.
 * Returns 1 if an owned entry was released, 0 if there was nothing mapped or
 * the entry was not ours, and negative on a bad argument. */
int vibeos_vmspace_unmap(vibeos_vmspace_t *as, uint64_t va);

/* Give `dst` a copy-on-write view of everything `src` owns. This is fork.
 *
 * No page is copied. Both sides end up mapping the same frames read-only and
 * marked copy-on-write, and the first write from either side faults and
 * duplicates. That is what makes fork cheap enough to use: a shell forks for
 * every external command and the exec that follows throws the copy away, so
 * eager copying is work guaranteed to be wasted - two megabytes of it per
 * command for a program the size of BusyBox.
 *
 * Which pages get cloned is no longer a question with two answers. It is the
 * entries carrying the ownership mark, in both windows, full stop. The
 * previous code walked the high window taking everything present and the low
 * window taking everything marked PTE_USER, and the second test silently
 * excluded PROT_NONE guard pages - so a forked child of a threaded process got
 * an address space with holes where its thread guards belonged.
 *
 * One shootdown at the end, not one per page: every entry has just had its
 * write permission revoked in the parent, and until the other cores are told,
 * a thread of the same process can still write through a cached entry into a
 * page the child now shares. Once per fork is also the difference between a
 * shootdown and a stall. */
int vibeos_vmspace_clone_cow(vibeos_vmspace_t *dst, vibeos_vmspace_t *src);

/* Move a frame's contents to another frame and repoint everything that maps
 * it. Returns 0 on success, and a negative value when the frame was refused.
 *
 * This is what makes reclaimed memory *usable* rather than merely free:
 * vibeos_frame_alloc_contig is first fit, so a machine can have plenty free
 * and no run of it long enough for a DMA descriptor or a staging buffer.
 * Recovering free frames is P6 steps 1-3; recovering contiguous space needs
 * frames that are still in use to move.
 *
 * ## The window, and the restriction that closes it
 *
 * Between copying a frame and repointing what maps it there is an interval in
 * which a writer would store into the old copy and lose the write. Closing
 * that properly means revoking write access first, taking the faults, and
 * repointing - which is a stop-the-world or a fault handler that knows about
 * migration, and neither exists here yet.
 *
 * So a frame is refused unless **no holder maps it writable**. That is not a
 * placeholder: it covers exactly the frames that fragment this machine in
 * practice - page-cache pages and program text, which is most of memory after
 * a boot - and it is a restriction that can be checked rather than a race that
 * has to be reasoned about. Every refusal is counted by reason, so what
 * compaction cannot move is a number rather than a silence.
 *
 * Pinned frames are never moved: a page table or a buffer a device holds an
 * address for does not tolerate its contents arriving somewhere else. */
int vibeos_vmspace_move_frame(uint64_t old_phys, uint64_t new_phys);

/* Evict the page at `va` to `slot`, and bring it back.
 *
 * ## The order, which is the whole design
 *
 * Page-out unmaps **first**, then writes. The other order loses a store: a
 * process that writes between the copy and the unmap would have its store go
 * into a frame that is about to be freed, and the value would simply be gone.
 * Unmapping first means a store in that window *faults*, and the fault finds
 * an entry that says "swapped" - so it waits for the write and then reads back
 * exactly what was written. The window becomes correct rather than narrow.
 *
 * The two are serialised by the swap map's own lock, which the fault path also
 * takes, so a fault cannot read a slot that page-out has not finished writing.
 *
 * Page-out is refused for a shared page: after a fork a frame belongs to
 * several address spaces, and evicting it means changing all of their entries,
 * which is a different operation from this one. `swap_refused_shared` counts
 * it, so the pages a forking workload accumulates are visibly out of reach
 * rather than quietly skipped. */
int vibeos_vmspace_swap_out(vibeos_vmspace_t *as, uint64_t va, uint32_t slot);
/* `frame` is a frame the caller allocated; on success the mapping owns the
 * reference the allocation gave, and the caller must not release it. On
 * failure nothing was taken and the frame is still the caller's to free.
 * On success the slot the page came from is released through the backend's
 * swap_release - the caller does not free it, and could not know which it
 * was. */
int vibeos_vmspace_swap_in(vibeos_vmspace_t *as, uint64_t va, uint64_t frame);

/* Was the page at `va` used since the last time this was asked? Returns 1 and
 * clears the accessed bit if so, 0 if not or if nothing is resident there. The
 * CPU sets the bit on every access; reading and clearing it is what makes a
 * reclaim clock a clock (M-069). */
int vibeos_vmspace_clear_young(vibeos_vmspace_t *as, uint64_t va);

/* The slot a swapped-out entry names, or -1 if the entry is not swapped. */
int64_t vibeos_vmspace_swap_slot(vibeos_vmspace_t *as, uint64_t va);

/* Resolve a fault this layer is responsible for. Returns 1 when it handled the
 * fault and the instruction may be retried, 0 when the fault is somebody
 * else's problem - which for the caller means a genuine violation.
 *
 * `write` says whether the faulting access was a write. Note that the
 * originating privilege level is deliberately not part of the question: the
 * kernel writes into user memory on a process's behalf - a read() filling a
 * buffer, a syscall storing a result - and with CR0.WP set those writes fault
 * on a read-only page exactly as ring 3 would. Requiring a user-mode fault here
 * refuses precisely the faults that happen while serving a syscall, which is
 * how a freshly forked shell dies without printing anything. */
/* A seam for the one race that cannot be reached from a single-threaded test.
 *
 * The copy-on-write fault decides whether a frame is exclusively this address
 * space's by reading its reference count, and then stores a new page-table
 * entry. The store is a compare-exchange, but the compare-exchange guards the
 * *entry* and the hazard is a change to the *count* - which the entry does not
 * encode. A concurrent fork can take a reference in that window without
 * touching the entry at all.
 *
 * Registered only by the host test, which uses it to occupy that window on
 * purpose. In the kernel it is null and costs one predictable branch. This is
 * here because the alternative is asserting on a race through boot counts, and
 * this project has already learned what that costs. */
void vibeos_vmspace_set_race_hook(void (*fn)(uint64_t phys));

/* Fires inside fork's per-entry clone, before it converts a writable entry to
 * copy-on-write, with the entry's address. A test uses it to store what a fault
 * resolving on another core would have stored - an interleaving a few
 * instructions wide, which a harness cannot otherwise reach. */
void vibeos_vmspace_set_fork_race_hook(void (*fn)(uint64_t *pte));
/* Between unmap's read of a present entry and its exchange (M-309). */
void vibeos_vmspace_set_unmap_race_hook(void (*fn)(uint64_t *pte));


int vibeos_vmspace_fault(vibeos_vmspace_t *as, uint64_t va, int write);

/* The entry for an address, or null. Read-only; callers must not write through
 * it - that is the point of this layer. */
uint64_t *vibeos_vmspace_entry(vibeos_vmspace_t *as, uint64_t va);
/* Skip what no page table covers: the next address at or after va that can
 * hold a 4 KiB leaf, 0 past the top. For walks over a user-sized range. */
uint64_t vibeos_vmspace_next_table(vibeos_vmspace_t *as, uint64_t va);

/* Whether `va` is mapped: present, or in swap with its permissions kept. */
int vibeos_vmspace_mapped(vibeos_vmspace_t *as, uint64_t va);

/* 1 if the page at `va` is in memory, 0 if it is mapped and in swap, -1 if
 * nothing is mapped there. What mincore reports. */
int vibeos_vmspace_resident(vibeos_vmspace_t *as, uint64_t va);

/* Lock the page at `va` in memory, or let it go. A page in swap is brought
 * back first - a locked page is one that is here. 0, 1 when nothing is mapped
 * there (not an error: a region can have holes), -1 when a page could not be
 * brought back. */
int vibeos_vmspace_set_locked(vibeos_vmspace_t *as, uint64_t va, int locked);

/* The page at `va` in memory - brought back from swap if it was there - and,
 * with `write`, the process's own and writable, a copy-on-write share broken as
 * a store would break it. MADV_POPULATE_READ and _WRITE. 0, 1 when nothing is
 * mapped there, -1 when the page could not be brought back or copied. */
int vibeos_vmspace_populate(vibeos_vmspace_t *as, uint64_t va, int write);

/* Move the mapping at `from` to `to`, whole: the same frame, the same access
 * and marks, the same reference - nothing is copied and no count changes.
 * `to` must be unmapped. This is mremap.
 *
 * The entry is taken out of `from` by compare-exchange before it is put
 * anywhere, so a fault resolving on another core either lands before the move
 * and is moved, or finds nothing at `from`. No other core is told: a stale
 * translation for `from` reaches the frame that `to` now maps, which is the
 * right frame, and nothing was released for anybody to reuse.
 *
 * 0, 1 when nothing was mapped at `from`, -1 on failure with `from` as it was. */
int vibeos_vmspace_move(vibeos_vmspace_t *as, uint64_t from, uint64_t to);

/* How many entries in this address space carry the ownership bit. Walks. Used
 * by the tests and by the inspection layer, never on a hot path. */
uint64_t vibeos_vmspace_owned_count(vibeos_vmspace_t *as);

/* Translate the layer's protection into a hardware leaf, and back. Exposed
 * because the arch code still builds a few entries during bring-up and they
 * must agree with what this layer produces. */
uint64_t vibeos_vmspace_leaf_flags(vibeos_prot_t prot);

#endif /* VIBEOS_VMSPACE_H */
