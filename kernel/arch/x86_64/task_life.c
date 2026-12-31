/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The task lifecycle: creating, describing, signalling and ending tasks.
 *
 * Lifted out of arch_hw.c (C5). Nothing here is new: it sat beside the context switch
 * and named a task's identity in the middle of code that has nothing to do with
 * switching. What the context switch needs of it, and it of the switch, is declared in
 * arch_hw_internal.h. */

#include "vibeos/tty.h"
#include "arch_hw_internal.h"
#include "vibeos/crash.h"
#include "vibeos/path.h"
#include "vibeos/vfs.h"
#include "vibeos/sched_policy.h"
#include "vibeos/task.h"

#define VIBEOS_HW_KERNEL_DS 0x10u


/* The free list used to live here, threaded through the first word of every
 * reclaimed page. It is in kernel/mm/frame.c now, threaded through the frame
 * descriptors instead - which is what lets a freed page be poison from end to
 * end rather than poison with a pointer at the front, and lets the poison check
 * read every word instead of skipping the two the list needed.
 *
 * Both sides of the page allocator are shared by every core (a task can fork or
 * exit on any of them), so they take the memory lock. */
/* Written into every page as it is freed.
 *
 * Read as a pointer this is non-canonical - the top sixteen bits are neither
 * all zeroes nor all ones - so dereferencing it faults on the spot instead of
 * quietly reaching some other page. That is the entire point: a freed page
 * used to keep its old contents, so a use-after-free read plausible data and
 * the program carried on, and every memory bug found in this kernel surfaced
 * a long way from its cause. In one case a musl program tripped over its own
 * malloc free list; in another init printed a pointer where a pid belonged.
 * Both were the same page, freed early, still in use. */
/* Must equal FRAME_POISON in kernel/mm/frame.c, which is what actually writes
 * it now. This copy exists because the crash reporter recognises the pattern in
 * a faulting task's stack and says so in words - "this is the kernel free-page
 * poison: the page was reclaimed while still mapped here" - which is the
 * sentence that finally named the munmap defect. */
#define HW_PAGE_POISON 0xDEAD0000DEAD0000ull

static int hw_streq_n(const char *a, const char *b) {
    uint32_t i;
    for (i = 0; a[i] || b[i]; i++) {
        if (a[i] != b[i]) {
            return 0;
        }
    }
    return 1;
}

/* The page cache's file identities (M-081).
 *
 * An identity is a slot in g_cached_files, named by its index plus one because
 * the cache uses 0 for an empty slot. Three things were wrong with the table
 * this replaces, and only the first was on record:
 *
 *  - It never gave an identity back, so the 513th distinct program of a boot
 *    was read uncached, and one larger than the staging buffer did not start.
 *    The least recently looked-up identity is reused now. What still names an
 *    old identity after that was harmless while an image's pages were all
 *    mapped at load. Since S7 step 2 a high-window image's pages are faulted
 *    in through the region's identity, so a reused or replaced identity would
 *    have mapped another file's page (M-151): an identity carries a
 *    generation, the region holds both (hw_file_id_tag), and the fault maps
 *    nothing for a region whose identity has moved on. What is not harmless
 *    either is reusing one a
 *    load is still reading, so an identity looked up among the last
 *    HW_FILE_ID_RECENT is never taken: a load looks up at most two (program and
 *    interpreter) before it has mapped them.
 *  - It had no lock. Linux exec runs under its own lock and boot-time spawns
 *    under none, so two cores could append to it at once - a layer serialised
 *    by accident, as CLAUDE.md puts it, for the fifth time.
 *  - It was keyed by path alone and remembered the node it first saw. A file
 *    replaced at the same path - written, or deleted and created again - kept
 *    the old file's pages in the cache, and the next exec of that path ran the
 *    old program. The node is looked up every time now, and a different one
 *    (identity, size, change times) drops the pages before the identity is
 *    handed out. A rewrite that keeps size and FAT's two-second times is not
 *    seen; that is written down, not solved.
 *
 * A path that does not fit the table's key is not given an identity: it was
 * truncated, and two long paths sharing their first 63 bytes shared a file. */
#define HW_FILE_ID_RECENT 16u

static hw_lock_t g_file_id_lock;
static uint64_t g_file_id_clock;

static int hw_same_file(const vibeos_fs_node_t *a, const vibeos_fs_node_t *b) {
    return a->id == b->id && a->size == b->size &&
           a->mtime_ns == b->mtime_ns && a->ctime_ns == b->ctime_ns;
}

static void hw_file_id_fill(uint32_t slot, const char *path, const vibeos_fs_node_t *node) {
    uint32_t i;

    for (i = 0; path[i]; i++) {
        g_cached_files[slot].path[i] = path[i];
    }
    g_cached_files[slot].path[i] = 0;
    g_cached_files[slot].node = *node;
}

/* A file was written (vfs.c's hook, M-209). An identity naming it drops its
 * pages now and remembers no node, so the next load compares unequal and moves
 * the generation - the replace path below, taken because the file changed
 * rather than because its size or times happened to. A rewrite that kept size
 * and FAT's two-second times used to run the old program. Matched on the
 * node's id, which is per filesystem: a write to a namesake id elsewhere costs
 * a reload, never a stale page. */
static void hw_file_written(const vibeos_fs_node_t *node, const char *path) {
    uint32_t i;

    hw_spin_lock_named(&g_file_id_lock, __func__);
    for (i = 0; i < g_cached_file_count; i++) {
        hw_cached_file_t *c = &g_cached_files[i];

        if ((node && c->node.id == node->id) || (path && hw_streq_n(c->path, path))) {
            vibeos_cache_forget(i + 1u);
            c->node.size = ~0ull;
            c->node.mtime_ns = 0;
        }
    }
    hw_spin_unlock(&g_file_id_lock);
}

void hw_file_id_init(void) {
    vibeos_fs_set_written_hook(hw_file_written);
}

/* The identity for `path`, whose node is `node` - looked up by the caller, or
 * held by a description (M-106). */
static uint32_t hw_file_id_node(const char *path, const vibeos_fs_node_t *nodep) {
    vibeos_fs_node_t node = *nodep;
    uint32_t i, id = 0, len = 0;
    int stale = 0;

    if (!path || node.is_dir) {
        return 0;
    }
    while (path[len]) {
        len++;
    }
    if (len >= sizeof(g_cached_files[0].path)) {
        return 0;
    }
    hw_spin_lock_named(&g_file_id_lock, __func__);
    for (i = 0; i < g_cached_file_count; i++) {
        if (hw_streq_n(g_cached_files[i].path, path)) {
            id = i + 1u;
            break;
        }
    }
    if (id != 0u) {
        if (!hw_same_file(&g_cached_files[id - 1u].node, &node) &&
            g_cached_files[id - 1u].gen == 0xFFFFu) {
            /* Its generation would wrap and old regions match again (#236):
             * the slot is retired with the file it names, and this one is
             * loaded without an identity. */
            id = 0;
            vibeos_exec_stats()->file_ids_retired++;
        } else if (!hw_same_file(&g_cached_files[id - 1u].node, &node)) {
            g_cached_files[id - 1u].node = node;
            g_cached_files[id - 1u].gen++;
            stale = 1;
            vibeos_exec_stats()->file_ids_replaced++;
        }
    } else if (g_cached_file_count < VIBEOS_HW_CACHE_FILES) {
        hw_file_id_fill(g_cached_file_count, path, &node);
        id = ++g_cached_file_count;
    } else {
        uint32_t victim = 0;

        uint32_t found = 0;

        /* A slot at its last generation is never reused (#236). */
        for (i = 0; i < VIBEOS_HW_CACHE_FILES; i++) {
            if (g_cached_files[i].gen != 0xFFFFu &&
                (!found || g_cached_files[i].used < g_cached_files[victim].used)) {
                victim = i;
                found = 1;
            }
        }
        if (found && g_file_id_clock - g_cached_files[victim].used >= HW_FILE_ID_RECENT) {
            hw_file_id_fill(victim, path, &node);
            g_cached_files[victim].gen++;
            id = victim + 1u;
            stale = 1;
            vibeos_exec_stats()->file_ids_reused++;
        }
    }
    if (id != 0u) {
        g_cached_files[id - 1u].used = ++g_file_id_clock;
        /* Under the lock: between handing out the identity and dropping its
         * pages, another core looking the same path up would hit the old
         * file's. */
        if (stale) {
            vibeos_cache_forget(id);
        }
    }
    hw_spin_unlock(&g_file_id_lock);
    if (id == 0u) {
        /* Every identity was looked up in the last few loads: read uncached,
         * which works only for a file that fits the staging buffer. Said,
         * because what the caller reports for the others is "not found". */
        hw_log(VIBEOS_LOG_WARN, 47u, (uint64_t)VIBEOS_HW_CACHE_FILES, 0,
               "no file identity free for the page cache: this file is read uncached "
               "(a0 = identities)");
    }
    return id;
}

_Static_assert(VIBEOS_HW_CACHE_FILES < 0x10000u, "a tag keeps the identity in 16 bits");

uint32_t hw_file_id_tag(uint32_t id) {
    uint32_t tag = 0;

    if (id == 0u || id > VIBEOS_HW_CACHE_FILES) {
        return 0;
    }
    hw_spin_lock_named(&g_file_id_lock, __func__);
    tag = id | ((uint32_t)g_cached_files[id - 1u].gen << 16);
    hw_spin_unlock(&g_file_id_lock);
    return tag;
}

/* A 16-bit generation would wrap after 65,536 reassignments of one identity
 * and a region asleep that long match again; a slot at 0xFFFF is retired
 * instead (#236). */
uint32_t hw_file_id_untag(uint32_t tag) {
    uint32_t id = tag & 0xFFFFu, ok;

    if (id == 0u || id > VIBEOS_HW_CACHE_FILES) {
        return 0;
    }
    hw_spin_lock_named(&g_file_id_lock, __func__);
    ok = g_cached_files[id - 1u].gen == (uint16_t)(tag >> 16);
    hw_spin_unlock(&g_file_id_lock);
    return ok ? id : 0u;
}

static uint32_t hw_file_id(const char *path) {
    vibeos_fs_node_t node;

    /* Outside the identity lock: a lookup reads the disk. */
    if (!path || vibeos_fs_lookup(g_rootfs, path, &node) != 0 || node.is_dir) {
        return 0;
    }
    return hw_file_id_node(path, &node);
}

/* A whole file into `buf` by its node, uncached: the size, or -1 if it does
 * not fit or a read failed. */
static long hw_read_node_whole(vibeos_fsmount_t *m, const vibeos_fs_node_t *node, void *buf,
                               uint32_t cap) {
    uint64_t off = 0;

    if (node->size > (uint64_t)cap) {
        return -1;
    }
    while (off < node->size) {
        uint32_t take = node->size - off < 65536u ? (uint32_t)(node->size - off) : 65536u;
        long n = vibeos_fs_read_at(m, node, off, (uint8_t *)buf + off, take);

        if (n <= 0) {
            return -1;   /* short is the end, and the node said there was more */
        }
        off += (uint64_t)n;
    }
    return (long)node->size;
}

long hw_read_file_node(vibeos_fsmount_t *m, const char *path, const vibeos_fs_node_t *node,
                       void *buf, uint32_t cap, uint32_t *out_id) {
    uint8_t *out = (uint8_t *)buf;
    uint64_t off;
    uint32_t id;

    if (out_id) {
        *out_id = 0u;
    }
    /* The cache keys the boot volume's files; another mount's is read whole. */
    if (!m || m->ops != g_rootfs->ops || m->fs != g_rootfs->fs ||
        (id = hw_file_id_node(path, node)) == 0u) {
        return hw_read_node_whole(m ? m : g_rootfs, node, buf, cap);
    }
    for (off = 0; off < node->size; off += 4096ull) {
        uint64_t phys = 0, take = node->size - off < 4096ull ? node->size - off : 4096ull, k;
        const uint8_t *src;

        if (vibeos_cache_get_ref(id, off, &phys) != 0) {
            return hw_read_node_whole(m, node, buf, cap);   /* by the node, still */
        }
        if (off < (uint64_t)cap) {
            if (off + take > (uint64_t)cap) {
                take = (uint64_t)cap - off;
            }
            src = (const uint8_t *)(uintptr_t)phys;
            for (k = 0; k < take; k++) {
                out[off + k] = src[k];
            }
        }
        (void)vibeos_frame_put(phys);
    }
    if (out_id) {
        *out_id = id;
    }
    return (long)node->size;
}

/* Read a whole file, a page at a time, through the cache.
 *
 * Falls back to the uncached path whenever anything is unusual - no identity
 * left, a file too large for the buffer - because a cache that refuses is a
 * slow machine and a cache that guesses is a wrong one. */
/* `out_id` reports the cache identity these bytes actually came from, or 0 if
 * they did not come from the cache at all. It is not a convenience.
 *
 * A caller that wants to map the file's own pages instead of copying them has
 * to ask the cache for pages of *the same file this buffer was filled from*.
 * Recomputing hw_file_id(path) at the mapping site looked equivalent and is
 * not: this function falls back to an uncached read whenever anything is
 * unusual - no identity left in the table, a file too large for the buffer, a
 * cache lookup that failed - and in every one of those cases the bytes and the
 * pages would have come from different places. Two sources of truth for "which
 * file is this" is how a process ends up with the pages of one file and the
 * headers of another. */
/* Read a file into the cache, and as much of it as fits into `buf`.
 *
 * Returns the length of the *file*, which is not the number of bytes staged.
 * Those were one number until I3 of docs/io/, and separating them is what lets
 * execve keep a header window instead of a buffer large enough for any program
 * it might ever be asked to run.
 *
 * A caller that needs the whole file in the buffer compares the return value
 * against its capacity. A caller that only needs the headers does not have to
 * care, because everything past its window is in the cache and reachable a
 * page at a time. */
long hw_read_file_cached(const char *path, void *buf, uint32_t cap,
                                uint32_t *out_id) {
    uint32_t id;
    uint64_t size, off;
    uint8_t *out = (uint8_t *)buf;

    if (out_id) {
        *out_id = 0u;   /* nothing is cache-backed until this function says so */
    }
    /* An absolute path goes through the mount table (docs/abi/ A4): a program
     * on /ext2 is read from ext2, where every path used to be handed to the
     * boot volume whatever it said. The page cache keys files on the boot
     * volume only, so anything else is read whole and uncached - correct, and
     * slower, which is the right way round. */
    if (path && path[0] == '/') {
        vibeos_fsmount_t *m = 0;
        const char *tail = 0;
        if (vibeos_fs_resolve(path, &m, &tail) != 0 || !m) {
            return -1;
        }
        if (m->ops != g_rootfs->ops || m->fs != g_rootfs->fs) {
            while (*tail == '/') {
                tail++;
            }
            return vibeos_fs_read_file(m, tail, buf, cap);
        }
    }
    id = hw_file_id(path);
    if (id == 0u) {
        return vibeos_fs_read_file(g_rootfs, path, buf, cap);
    }
    size = g_cached_files[id - 1u].node.size;

    /* The whole file goes into the cache; only what fits goes into the buffer.
     *
     * These were one thing and the conflation is what this phase exists to
     * end. `size > cap` used to refuse the read outright - a refusal about the
     * *buffer*, applied to a file the cache did not need a buffer for. That is
     * why execve carried a four-megabyte staging area: not because anything
     * needed the bytes contiguously, but because this function would not
     * proceed without room for all of them.
     *
     * The loop used to walk every page, to populate the cache. It stops at the
     * caller's window now: every reader of an image asks the cache by page and
     * a miss reads that page (vibeos_cache_get_ref), and since exec leaves a
     * high-window program's file pages to the fault (docs/shell/s7.md step 2)
     * reading them all here was most of the cost. FinalCommander's 6,300 pages,
     * read one by one, held its exec for half a minute and silenced the boot
     * long enough for the gate to call it wedged. */
    for (off = 0; off < size && off < (uint64_t)cap; off += 4096ull) {
        uint64_t phys = 0;
        uint64_t take = size - off < 4096ull ? size - off : 4096ull;
        const uint8_t *src;
        uint64_t k;

        /* With a reference, held across the copy below: another core under
         * memory pressure may evict this page the instant the lookup returns. */
        if (vibeos_cache_get_ref(id, off, &phys) != 0) {
            /* Whatever went wrong, the file itself is still readable the old
             * way. Falling back is the difference between a slower boot and a
             * machine that cannot exec - and out_id stays 0, so a caller that
             * was going to map cache pages knows not to.
             *
             * The fallback needs the whole file in the buffer, so it can only
             * be taken when the buffer could hold it. A window-sized caller
             * that gets here is told no rather than handed a prefix. */
            if (size > (uint64_t)cap) {
                return -1;
            }
            return vibeos_fs_read_file(g_rootfs, path, buf, cap);
        }
        if (off >= (uint64_t)cap) {
            (void)vibeos_frame_put(phys);
            continue;   /* cached, and past the caller's window */
        }
        if (off + take > (uint64_t)cap) {
            take = (uint64_t)cap - off;
        }
        src = (const uint8_t *)(uintptr_t)phys;
        for (k = 0; k < take; k++) {
            out[off + k] = src[k];
        }
        (void)vibeos_frame_put(phys);
    }
    if (out_id) {
        *out_id = id;   /* every page above came from this file's cache */
    }
    return (long)size;
}

/* A fresh address space: a private PML4 that shares the supervisor-only kernel
 * identity mapping, so ring 0 (syscalls, interrupts) keeps working while running
 * on a process's CR3, but ring 3 cannot touch kernel memory. */
/* Say no, out loud, once. Phase X-P0 of docs/exec/.
 *
 * The loader had fourteen `return -1` sites and one message between them, so
 * every way of failing to start a program produced the same sentence. "Cannot
 * load" is not a diagnosis: the file being absent, the file being present and
 * short, and the file being perfect with no memory left are three unrelated
 * investigations, and the log could not tell them apart.
 *
 * One line, one call, because a message assembled from six serial_puts is six
 * critical sections with three other cores writing into the gaps - and a line
 * cut in half has already cost this project two investigations into crashes
 * that never happened.
 *
 * The counter is portable and separate so a host test can assert it too. */
int hw_exec_refuse(vibeos_exec_fail_t why, const char *path,
                          const char *detail) {
    const char *name = vibeos_exec_refuse(why);
    /* The first refusals only (M-269): a program that execs a bad image in a
     * loop held the console for every attempt. The portable counter still
     * counts each one; a boot refuses one or two. */
    static uint32_t logged;
    uint32_t n = __atomic_fetch_add(&logged, 1u, __ATOMIC_RELAXED);

    if (n >= 32u) {
        if (n == 32u) {
            vibeos_x86_64_serial_puts("[EXEC] further refusals are counted, not logged\n");
        }
        return -1;
    }
    vibeos_x86_64_serial_lock();
    vibeos_x86_64_serial_puts("[EXEC] refused reason=");
    vibeos_x86_64_serial_puts(name);
    vibeos_x86_64_serial_puts(" path=");
    vibeos_x86_64_serial_puts_name(path && path[0] ? path : "-");
    if (detail && detail[0]) {
        vibeos_x86_64_serial_puts(" at=");
        vibeos_x86_64_serial_puts(detail);
    }
    vibeos_x86_64_serial_puts("\n");
    vibeos_x86_64_serial_unlock();
    return -1;
}


/* `len` is how long the file is. `staged` is how many of its bytes are behind
 * `elf`. They were the same number until I3 of docs/io/, and the signature says
 * so now rather than leaving a caller to assume: one caller has the whole image
 * in memory, the other has a 64 KiB header window and the rest in the page
 * cache. */
/* `lane` is the caller's (hw_exec_enter): its interpreter window and its startup
 * block are used here, and `elf` is usually its program window. */
int hw_proc_create(hw_proc_t *p, hw_procstate_t *ps,
                          const unsigned char *elf, uint64_t len,
                          uint64_t staged,
                          const char *const *argv, const char *const *envp,
                          const char *path, uint32_t file_id, int lane) {
    hw_exec_lane_t *x = &g_exec_lanes[lane];
    vibeos_elf_image_t img;
    int rc = -1;
    vibeos_elf_stack_desc_t sd;
    uint8_t at_random[16];
    uint8_t *top_page = 0, *stack_page[VIBEOS_HW_USER_STACK_PAGES] = {0};
    uint32_t i;
    uint64_t pe_exe_base = 0;
    const hw_personality_t *pers;

    /* Before anything else, and it is not tidiness.
     *
     * interp_base is written in exactly one place - the branch that maps an
     * interpreter - and read unconditionally when the startup block is built.
     * A program without an interpreter therefore shipped whatever was already
     * in this field to ring 3 as AT_BASE: uninitialised kernel stack for an
     * execve (`hw_proc_t np` is a local), or the previous tenant's value for a
     * recycled task slot.
     *
     * That is not a cosmetic leak. A static position-independent binary
     * relocates itself against AT_BASE, so musl's rcrt1 took a stray kernel
     * pointer as its load address and dereferenced it - a ring-3 read of the
     * kernel's log ring at 0x4046220, which is what the nightly reported as
     * "position_independent_binary_did_not_run". It is intermittent for the
     * honest reason that it depends on what was left on the stack.
     *
     * It is also a kernel address handed to ring 3, which is a disclosure
     * whatever the program does with it.
     *
     * Zeroed here rather than at each caller: this function owns the contract,
     * and "every caller must remember to clear a field" is the kind of rule
     * that holds until somebody adds a caller. */
    p->interp_base = 0;
    /* The same rule for what an NT image adds (docs/abi/windows.md W1): an ELF
     * image speaks Linux and starts with nothing in rcx or %gs. */
    p->abi = 0;
    p->start_arg = 0;
    p->gs_base = 0;
    /* The arguments, for /proc/<pid>/cmdline (L2 step 6), here for the same
     * reason: as many whole ones as fit, the one that does not cut, each
     * ended by a NUL - which is what a program reading cmdline looks for. */
    p->cmdline_len = 0;
    for (i = 0; argv && argv[i] && p->cmdline_len < (uint32_t)sizeof(p->cmdline); i++) {
        uint32_t k;

        for (k = 0; argv[i][k] && p->cmdline_len + 1u < (uint32_t)sizeof(p->cmdline); k++) {
            p->cmdline[p->cmdline_len++] = argv[i][k];
        }
        p->cmdline[p->cmdline_len++] = 0;
    }

    /* Without a cache identity every page is filled from `elf`, which holds
     * `staged` bytes: a longer image would be read past the buffer, and was -
     * M-173 filled a program from the frame table that follows it. */
    if (file_id == 0u && len > staged) {
        return hw_exec_refuse(VIBEOS_EXEC_NO_STAGING, path, "unstaged_without_identity");
    }
    if (hw_aspace_create(&p->as) != 0) {
        return hw_exec_refuse(VIBEOS_EXEC_NO_ASPACE, path, "aspace_create");
    }
    /* A PE image is a Windows program (docs/abi/windows.md W1): the program
     * and our ntdll instead of a program and its interpreter, and the PEB and
     * TEB instead of the startup block on the stack. The address space, the
     * stack and the unwinding on failure are the same. */
    pers = hw_personality_of_image(elf, len < staged ? len : staged);
    if (pers) {
        if (pers->map_images(p, ps, elf, len, staged, path, file_id, &pe_exe_base, lane) != 0) {
            goto fail;
        }
        goto stack;
    }
    /* The portable parser validates the file and describes it; this loop just
     * places it. Working a page at a time is what makes a page shared between
     * two segments come out right - allocated once, carrying the permissions
     * of both, holding the bytes of both. */
    /* Two windows are allowed: the one Giano OS programs are linked into, and
     * the low one a Linux executable is linked into. Parsing with the widest
     * bounds and then checking which window the image landed in is what keeps
     * a crafted file from asking to be placed between them - on top of the
     * kernel, for instance, which is linked at 64 MiB. */
    /* Position-independent executables are read twice on purpose.
     *
     * An ET_DYN image describes itself from zero, so where it goes is the
     * loader's decision, not the file's - and the span it needs is what the
     * decision is made from. The first pass asks for that span at bias zero,
     * which is the only question that can be answered without having already
     * chosen. The second pass describes the image where it will actually live,
     * so every address the rest of this function uses - segment addresses, the
     * entry point, the program headers AT_PHDR must point at - is the real one
     * rather than something to be adjusted later and forgotten in one place.
     *
     * Static ET_EXEC files take the same path and answer is_dyn = 0, so there
     * is one route through here rather than two.
     *
     * Interpreters are still refused: a PT_INTERP file needs a second image
     * fetched from the filesystem and mapped alongside this one, and pretending
     * to load it would produce a process that jumps into an empty address. */
    {
        uint64_t bias = 0;
        /* The sizing pass is deliberately not bounded by the window: an
         * ET_DYN image sits at zero until it is placed, so measuring it
         * against the address it has not been given yet rejects every
         * position-independent file. The window is enforced below, on the
         * addresses the image will really occupy, and again by the explicit
         * check after this block. */
        /* The reader is what lets `elf` be a header window rather than the
         * whole file: the interpreter path is the one thing the parser needs
         * that is not in the headers, and with a reader it comes from the page
         * cache like everything else.
         *
         * Null when the cache has no identity for this file - a program it
         * could not take - and then the buffer must cover the path, which it
         * does because that is the path this kernel took for years. */
        hw_elf_cache_reader_t hdr_reader;
        int parse_rc;

        hdr_reader.file_id = file_id;
        hdr_reader.file_len = len;
        hdr_reader.tag = 0;

        /* The window has to cover what the parser will read from it.
         *
         * Everything the parser touches is in the first few kilobytes except
         * the interpreter path, which goes through the reader - so the check
         * is against the header extent, asked of the ELF layer rather than
         * recomputed here. Duplicating the header layout at this call site is
         * how two pieces of code come to disagree about where a program header
         * table starts.
         *
         * Refused by name. A truncation here would hand the parser a partial
         * header table and it would describe a program that does not exist,
         * which is the same shape as the short read that once made execve
         * parse the previous program's bytes. */
        {
            uint64_t extent = 0;
            uint64_t window = (len < staged) ? len : staged;

            if (vibeos_elf_header_extent(elf, window, &extent) == 0 &&
                extent > window) {
                rc = hw_exec_refuse(VIBEOS_EXEC_BAD_HEADER, path,
                                    "headers_past_window");
                goto fail;
            }
        }
        parse_rc = vibeos_elf_parse_read(elf, len, 0, 0,
                                     VIBEOS_HW_USER_STACK_TOP,
                                     VIBEOS_ELF_ALLOW_DYN |
                                     VIBEOS_ELF_ALLOW_INTERP,
                                     file_id ? hw_elf_read_cached : 0,
                                     file_id ? &hdr_reader : 0, &img);

        if (parse_rc != VIBEOS_ELF_OK) {
            { rc = hw_exec_refuse(VIBEOS_EXEC_BAD_HEADER, path, "parse"); goto fail; }
        }
        if (img.is_dyn) {
            /* The low window, the same place a Linux ET_EXEC links itself to.
             * Somewhere else would work equally well for the program, and
             * would need the whole two-window address policy re-argued. */
            bias = VIBEOS_HW_LOW_USER_BASE;
            if (img.image_span > VIBEOS_HW_LOW_USER_LIMIT - bias) {
                /* Too large for the low window: the high window's place for
                 * it. Refused only past that. */
                bias = VIBEOS_HW_BIG_PIE_BASE;
                if (img.image_span > VIBEOS_HW_BIG_PIE_SPAN) {
                    { rc = hw_exec_refuse(VIBEOS_EXEC_BAD_WINDOW, path, "pie_span"); goto fail; }
                }
            }
            parse_rc = vibeos_elf_parse_read(elf, len, bias,
                                     bias,
                                     bias == VIBEOS_HW_BIG_PIE_BASE
                                         ? VIBEOS_HW_BIG_PIE_BASE + VIBEOS_HW_BIG_PIE_SPAN
                                         : VIBEOS_HW_USER_STACK_TOP,
                                     VIBEOS_ELF_ALLOW_DYN |
                                     VIBEOS_ELF_ALLOW_INTERP,
                                     file_id ? hw_elf_read_cached : 0,
                                     file_id ? &hdr_reader : 0, &img);
            if (parse_rc != VIBEOS_ELF_OK) {
                { rc = hw_exec_refuse(VIBEOS_EXEC_BAD_HEADER, path, "parse_biased"); goto fail; }
            }
        }
    }
    if (!(img.min_vaddr >= VIBEOS_HW_USER_BASE) &&
        !(img.min_vaddr >= VIBEOS_HW_LOW_USER_BASE &&
          img.end_vaddr <= VIBEOS_HW_LOW_USER_LIMIT)) {
        { rc = hw_exec_refuse(VIBEOS_EXEC_BAD_WINDOW, path, "outside_both_windows"); goto fail; }
    }
    /* Empty before anything is mapped, not after.
     *
     * The struct is reused across execs, so it arrives holding the previous
     * program's regions - and clearing it *after* the image was mapped threw
     * away the regions just built for the new one. mprotect then refused the
     * RELRO that a C library performs on its own image during startup, which
     * is how the dynamic loader reported "RELRO protection failed". */
    vibeos_vma_list_reset(&ps->mm->vmas);
    if (hw_map_elf_image(&p->as, &ps->mm->vmas, &img, elf, file_id, len, 0) != 0) {
        { rc = hw_exec_refuse(VIBEOS_EXEC_NO_MEMORY, path, "map_image"); goto fail; }
    }
    p->entry = img.entry;

    /* A dynamic program names an interpreter, and the kernel's job is to put
     * both images in the address space and start the *interpreter*, not the
     * program. The interpreter then relocates itself, loads whatever libraries
     * the program needs, and jumps to AT_ENTRY. Starting the program directly
     * would run code whose every external call still points at an unrelocated
     * stub. */
    if (img.has_interp) {
        vibeos_elf_image_t interp;
        const char *interp_path = img.interp;
        long n;
        uint64_t bias;

        /* By its path, as the program named it. Until docs/abi/ A4 the kernel
         * translated /lib/ld-musl-x86_64.so.1 into an 8.3 name on the boot
         * volume, because FAT reads here had no long names and no /lib; the
         * loader is at that path now and FAT reads its long name. */
        uint32_t interp_id = 0;

        /* Through every symbolic link on the way, as Linux opens it: the
         * hierarchy makes /lib an alias of /usr/lib (E4-023), and the reader
         * below asks the mount table and the filesystem for the name as
         * written, which follow no links. In the lane, because a walk result is
         * a path's worth of bytes and this runs deep in exec's stack (E4-014). */
        /* And the node execve's check asked about, not a second answer to
         * the name (M-163). The check walked as the caller - from its root
         * and its working directory - and the walk here, from "/" with the
         * kernel's authority, found another file for a relative PT_INTERP,
         * an executable decoy in the cwd passing for a root 0700 one. So the
         * check's path is read, and the node at it must be the one it found,
         * before the read and after: a rename in between is refused, not
         * mapped. With nothing recorded - an exec the kernel started for
         * itself - only an absolute name is taken. */
        {
            vibeos_path_t *walk = &x->interp_walk;
            int want = x->interp.set;

            if (want) {
                interp_path = x->interp.path;
            } else if (interp_path[0] != '/') {
                rc = hw_exec_refuse(VIBEOS_EXEC_NO_INTERP, img.interp, "interp_relative");
                goto fail;
            }
            if (vibeos_path_walk("/", "/", interp_path, 0u, walk) == 0 &&
                walk->exists && !walk->node.is_dir) {
                interp_path = walk->path;
            }
            if (want && (!walk->exists || walk->node.id != x->interp.node_id ||
                         (const void *)walk->mnt != x->interp.mnt)) {
                x->interp.set = 0;
                rc = hw_exec_refuse(VIBEOS_EXEC_NO_INTERP, img.interp, "interp_changed");
                goto fail;
            }
            n = hw_read_file_cached(interp_path, x->interp_elf, (uint32_t)sizeof(x->interp_elf), &interp_id);
            if (want && n > 0 &&
                (vibeos_path_walk("/", "/", x->interp.path, 0u, walk) != 0 || !walk->exists ||
                 walk->node.id != x->interp.node_id || (const void *)walk->mnt != x->interp.mnt)) {
                n = -1;   /* moved while it was read: what was read is not the file asked about */
            }
            x->interp.set = 0;
        }
        if (n <= 0) {
            { rc = hw_exec_refuse(VIBEOS_EXEC_NO_INTERP, img.interp, "read"); goto fail; }
        }

        /* Above the program, with a gap. Both live in the low window, and an
         * interpreter placed immediately after the program would share a page
         * with it whenever the program's last page is partly used. */
        bias = (img.end_vaddr + 0xFFFFull + 0x10000ull) & ~0xFFFull;

        if (vibeos_elf_parse_ex(x->interp_elf, (uint64_t)n, bias,
                                VIBEOS_HW_LOW_USER_BASE,
                                VIBEOS_HW_USER_STACK_TOP,
                                VIBEOS_ELF_ALLOW_DYN, &interp) != VIBEOS_ELF_OK) {
            { rc = hw_exec_refuse(VIBEOS_EXEC_BAD_HEADER, img.interp, "interp_parse"); goto fail; }
        }
        if (interp.has_interp || interp.end_vaddr > VIBEOS_HW_LOW_USER_LIMIT) {
            /* An interpreter that needs an interpreter is not a chain this
             * kernel follows, and one that does not fit is refused before any
             * of it is mapped. */
            { rc = hw_exec_refuse(VIBEOS_EXEC_INTERP_CHAIN, img.interp, "interp_chain"); goto fail; }
        }
        if (hw_map_elf_image(&p->as, &ps->mm->vmas, &interp, x->interp_elf,
                             interp_id, (uint64_t)n, 0) != 0) {
            { rc = hw_exec_refuse(VIBEOS_EXEC_NO_MEMORY, img.interp, "map_interp"); goto fail; }
        }

        /* Start there, and tell it where it was put. */
        p->entry = interp.entry;
        p->interp_base = bias;

        /* Bracketed, because it was not and CI caught it:
         *
         *   [EXEC] interpreter EFI/BOOT/LDMUSL.SO[HW][SYS] write(ring3): SVC_EXIT
         *
         * Five serial_puts calls are five critical sections, and this one runs
         * inside execve while services are starting on other cores - so a
         * ring-3 write walked into the middle of it and the boot gate's
         * interleaved_lines check failed the run. The rule is already written
         * down: anything meant to be read together has to be written in one
         * call, or bracketed so it is one. */
        vibeos_x86_64_serial_lock();
        vibeos_x86_64_serial_puts("[EXEC] interpreter ");
        vibeos_x86_64_serial_puts_name(img.interp);   /* as the program named it */
        vibeos_x86_64_serial_puts(" at 0x");
        vibeos_x86_64_serial_print_hex(bias);
        vibeos_x86_64_serial_puts("\n");
        vibeos_x86_64_serial_unlock();
    }
stack:
    for (i = 0; i < VIBEOS_HW_USER_STACK_PAGES; i++) {
        void *page = hw_alloc_page();
        /* Named apart from the image-loading loop's `va` above: two different
         * addresses in one function should not share a name. */
        uint64_t stack_va = VIBEOS_HW_USER_STACK_TOP - ((uint64_t)(i + 1u) * 4096ull);
        if (!page || hw_map_page(&p->as, stack_va, (uint64_t)(uintptr_t)page,
                                 PTE_PRESENT | PTE_WRITE | PTE_USER | PTE_NX) != 0) {
            { rc = hw_exec_refuse(VIBEOS_EXEC_NO_MEMORY, path, "user_stack"); goto fail; }
        }
        hw_page_put((uint64_t)(uintptr_t)page);   /* D9: the mapping owns it now */
        stack_page[i] = (uint8_t *)page;
        if (i == 0u) {
            /* Still safe to write through: the address space holds the frame,
             * and the kernel reaches it by its physical address either way. */
            top_page = (uint8_t *)page;
        }
    }

    /* One region for the whole of what the stack may grow into, not one per
     * page mapped: a region says what the process has, and it has a stack of
     * two megabytes of which four pages exist yet. The page fault asks this
     * region whether an untouched address below is the stack's to take
     * (hw_stack_grow). */
    if (vibeos_vma_insert(&ps->mm->vmas, VIBEOS_HW_USER_STACK_FLOOR,
                          VIBEOS_HW_USER_STACK_TOP - VIBEOS_HW_USER_STACK_FLOOR,
                          (vibeos_prot_t)(VIBEOS_PROT_READ | VIBEOS_PROT_WRITE |
                                          VIBEOS_PROT_USER),
                          VIBEOS_BACKING_ANON, 0, 0) != 0) {
        /* No region, no stack that grows - and munmap, mprotect and fork
         * decide by regions (external review, 2026-10-07). */
        { rc = hw_exec_refuse(VIBEOS_EXEC_NO_MEMORY, path, "stack_region"); goto fail; }
    }

    if (p->abi) {
        /* The NT image's first thread is entered as a function: the slot it
         * would return to and the space above it are zero. */
        for (i = 4096u - 0x40u; i < 4096u; i++) {
            top_page[i] = 0;
        }
        pers = hw_personality_of_abi(p->abi);
        if (!pers || pers->start_blocks(p, ps, pe_exe_base, argv, envp, path) != 0) {
            goto fail;
        }
        goto layout;
    }

    /* Fill the topmost stack page with the startup block. The page is still
     * identity-mapped for the kernel, so it is written here through its
     * physical address while the builder computes every pointer it stores in
     * terms of the user virtual address the program will see. */
    for (i = 0; i < sizeof(sd); i++) {
        ((uint8_t *)(void *)&sd)[i] = 0;
    }
    sd.argv = argv;
    sd.envp = envp;
    sd.entry = img.entry;
    /* AT_ENTRY is the *program's* entry even when the interpreter is what
     * starts: it is how the interpreter knows where to jump once it has
     * finished. p->entry is where the CPU begins, and the two differ exactly
     * when there is an interpreter. */
    sd.entry = img.entry;
    sd.interp_base = p->interp_base;
    sd.phdr_vaddr = img.phdr_vaddr;
    sd.phnum = img.phnum;
    sd.phentsize = img.phentsize;
    hw_seed_at_random(at_random);
    sd.random16 = at_random;
    /* The ids the process has now, not root's: AT_UID is what a C library
     * trusts to decide whether it may honour an environment variable. */
    hw_spin_lock_named(&ps->files_lock, __func__);
    sd.uid = ps->cred.uid;
    sd.euid = ps->cred.euid;
    sd.gid = ps->cred.gid;
    sd.egid = ps->cred.egid;
    hw_spin_unlock(&ps->files_lock);
    {
        uint32_t cr[4];
        __asm__ __volatile__("cpuid" : "=a"(cr[0]), "=b"(cr[1]), "=c"(cr[2]), "=d"(cr[3])
                             : "a"(1u), "c"(0u));
        sd.hwcap = cr[3];
    }
    sd.execfn = path;
    sd.platform = "x86_64";
    p->user_sp = vibeos_elf_build_stack(x->stack_block, sizeof(x->stack_block),
                                        VIBEOS_HW_USER_STACK_TOP, &sd);
    if (p->user_sp == 0) {
        /* Arguments too large for the stack we mapped. */
        { rc = hw_exec_refuse(VIBEOS_EXEC_ARGS_TOO_LARGE, path, "build_stack"); goto fail; }
    }
    /* Into the pages at the top, and as many more below the ones mapped above
     * as a long argument list needs (M-268). */
    for (i = 0; (uint64_t)i * 4096ull < VIBEOS_HW_USER_STACK_TOP - p->user_sp; i++) {
        const uint8_t *from = x->stack_block + sizeof(x->stack_block) - ((uint64_t)i + 1u) * 4096ull;
        uint8_t *to = i < VIBEOS_HW_USER_STACK_PAGES ? stack_page[i] : (uint8_t *)hw_alloc_page();
        uint32_t b;

        if (!to || (i >= VIBEOS_HW_USER_STACK_PAGES &&
                    hw_map_page(&p->as, VIBEOS_HW_USER_STACK_TOP - ((uint64_t)i + 1u) * 4096ull,
                                (uint64_t)(uintptr_t)to, PTE_PRESENT | PTE_WRITE | PTE_USER | PTE_NX) != 0)) {
            { rc = hw_exec_refuse(VIBEOS_EXEC_NO_MEMORY, path, "arguments"); goto fail; }
        }
        if (i >= VIBEOS_HW_USER_STACK_PAGES) {
            hw_page_put((uint64_t)(uintptr_t)to);   /* the mapping owns it now */
        }
        /* Not below the stack pointer: that is the last exec's. */
        for (b = 0; b < 4096u; b++) {
            to[b] = VIBEOS_HW_USER_STACK_TOP - ((uint64_t)i + 1u) * 4096ull + b < p->user_sp ? 0u : from[b];
        }
    }
layout:
    ps->mm->brk_cur = VIBEOS_HW_USER_HEAP_BASE;
    __atomic_store_n(&ps->mm->mmap_cur, VIBEOS_HW_USER_MMAP_BASE, __ATOMIC_RELEASE);
    /* The denominator. A count of refusals with nothing to compare it against
     * says only that something went wrong somewhere. */
    __atomic_add_fetch(&vibeos_exec_stats()->loaded, 1ull, __ATOMIC_RELAXED);
    return 0;

fail:
    /* Phase X-P3 of docs/exec/: a failure leaves the caller running its old
     * image, and leaves nothing of the new one behind.
     *
     * Every refusal above this point happens after an address space exists and
     * most of them after pages are mapped and regions recorded. They all used
     * to return -1 and walk away: execve then reported ENOMEM to the program,
     * which carried on correctly, while the page tables, every frame they
     * mapped and every region descriptor stayed allocated with nothing holding
     * a name for them. A leak nobody could attribute, growing by one whole
     * address space per failed exec.
     *
     * Unwinding here rather than at the call sites is the point of the phase.
     * There is one function that builds a process, so there is one function
     * that can take it apart, and a refusal added later cannot forget to. */
    hw_aspace_destroy_why(&p->as, "proc_create_failed");
    vibeos_vma_clear(&ps->mm->vmas);
    p->as.pml4 = 0;
    p->entry = 0;
    p->user_sp = 0;
    p->interp_base = 0;
    p->abi = 0;
    p->start_arg = 0;
    p->gs_base = 0;
    return rc;
}

uint64_t hw_proc_cr3(const hw_proc_t *p) {
    return (uint64_t)(uintptr_t)p->as.pml4;
}

/* What a process owns, shared by every thread in it.
 *
 * clone(CLONE_VM|CLONE_THREAD) used to copy hw_proc_t by value, so each thread
 * got a private copy of everything that belongs to the process. Four external
 * findings and one found while verifying them were that single copy: two
 * threads mapping at the same base, with the second mapping silently replacing
 * the first thread's pages; a sigaction in one thread its siblings never saw;
 * exit_group ending one thread; and two region-list heads into one pool of
 * freed nodes. The address space itself was always shared correctly - its
 * page-table pointer was copied, and hw_aspace_still_shared counts holders.
 *
 * Referenced, not copied. fork and exec create one; a thread takes a
 * reference; exit gives it back. The last reference takes the region list with
 * it, which is the same moment the address space goes: threads share both, and
 * a fork or an exec gets new ones of each.
 *
 * Sized for every task plus one exec in flight per core, because exec builds
 * the new process before it lets go of the old one. */
#define HW_PROCSTATE_SLOTS (VIBEOS_HW_MAX_TASKS + VIBEOS_HW_MAX_CPUS)

/* quota: none - one a process, which the task table bounds. */
static hw_procstate_t g_procstate[HW_PROCSTATE_SLOTS];

/* The address spaces' bookkeeping (M-100): one per process state at most, so
 * the same number of them. quota: none - as g_procstate. */
static vibeos_mm_t g_mm[HW_PROCSTATE_SLOTS];

static vibeos_mm_t *hw_mm_new(void) {
    uint32_t i;

    for (i = 0; i < HW_PROCSTATE_SLOTS; i++) {
        uint32_t zero = 0;
        vibeos_mm_t *m = &g_mm[i];

        if (__atomic_compare_exchange_n(&m->refs, &zero, 1u, 0, __ATOMIC_ACQ_REL,
                                        __ATOMIC_RELAXED)) {
            __atomic_store_n(&m->mm_busy, 0u, __ATOMIC_RELEASE);
            m->brk_cur = 0;
            __atomic_store_n(&m->mmap_cur, 0ull, __ATOMIC_RELEASE);
            vibeos_vma_list_reset(&m->vmas);
            m->mlock_future = 0;
            {
                uint32_t k;

                for (k = 0; k < VIBEOS_MM_MAPPED_FILES; k++) {
                    m->mapped[k] = 0;   /* the last holder gave each back */
                }
            }
            return m;
        }
    }
    return 0;
}

/* The last reference empties the region list before the object is published
 * free, as the process state's last one used to. */
static void hw_mm_put(vibeos_mm_t *m) {
    uint32_t r;

    if (!m) {
        return;
    }
    for (;;) {
        r = __atomic_load_n(&m->refs, __ATOMIC_ACQUIRE);
        if (r == 0u) {
            vibeos_task_stats()->procstate_double_put++;   /* same defect, same counter */
            return;
        }
        if (r == 1u) {
            vibeos_vma_clear(&m->vmas);
            vibeos_mm_files_clear(m);
        }
        if (__atomic_compare_exchange_n(&m->refs, &r, r - 1u, 0, __ATOMIC_ACQ_REL,
                                        __ATOMIC_RELAXED)) {
            return;
        }
    }
}

void hw_mm_share(hw_procstate_t *child, hw_procstate_t *parent) {
    vibeos_mm_t *own = child->mm;

    __atomic_add_fetch(&parent->mm->refs, 1u, __ATOMIC_ACQ_REL);
    child->mm = parent->mm;
    hw_mm_put(own);
}

/* A fresh process with refs = 1 and nothing in it, or 0 if the pool is full.
 * Dispositions start zeroed; the caller sets them, because spawn, fork and exec
 * each start from something different. */
hw_procstate_t *hw_procstate_new(void) {
    uint32_t i, sg;

    for (i = 0; i < HW_PROCSTATE_SLOTS; i++) {
        uint32_t zero = 0;
        hw_procstate_t *ps = &g_procstate[i];

        if (!__atomic_compare_exchange_n(&ps->refs, &zero, 1u, 0,
                                         __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
            continue;
        }
        ps->mm = hw_mm_new();
        if (!ps->mm) {
            __atomic_store_n(&ps->refs, 0u, __ATOMIC_RELEASE);
            return 0;   /* as many address spaces as process states: not reached */
        }
        for (sg = 0; sg < VIBEOS_HW_NSIG; sg++) {
            ps->sig_handler[sg] = 0;
            ps->sig_restorer[sg] = 0;
            ps->sig_flags[sg] = 0;
            ps->sig_mask[sg] = 0;
        }
        __atomic_store_n(&ps->exit_group_claimed, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&ps->exit_group, 0u, __ATOMIC_RELEASE);
        ps->exit_group_code = 0;
        ps->exit_group_signal = 0;
        /* The slot is recycled: a process starts with no files, not with the
         * previous tenant's. */
        vibeos_fdtable_init(&ps->files);
        ps->cwd[0] = '/'; ps->cwd[1] = 0;     /* a new process starts at the root */
        ps->cwd_mnt = 0; ps->cwd_node = 0; ps->cwd_gen = 0;
        ps->root[0] = '/'; ps->root[1] = 0;
        ps->umask = 022u;                     /* what init starts with on Linux */
        /* Linux's starting limits and personality (L2 step 4) - one of the
         * three writers every field of the process state has: new, fork and
         * exec. */
        linux_procstate_defaults(ps);
        /* Root, until fork or exec says otherwise - not whoever the slot's
         * last tenant had become. */
        vibeos_cred_root(&ps->cred);
        ps->cpu_children = 0;
        ps->ucpu_children = 0;
        {
            uint32_t k;
            for (k = 0; k < VIBEOS_EV_COUNT; k++) {
                ps->ev_children[k] = 0;
            }
        }
        ps->files_lock.locked = 0;
        ps->files_lock.owner_cpu = -1;
        ps->files_lock.owner_fn = 0;
        __atomic_store_n(&ps->files_users, 1u, __ATOMIC_RELEASE);
        return ps;
    }
    return 0;
}

/* Drop one reference. The last one empties the region list *before* the slot
 * is published free, so hw_procstate_new never has to touch a list that may
 * still be in the middle of being cleared.
 *
 * Clearing while refs is still 1 is safe because the only thing that raises a
 * count is clone, and clone is run by a live thread of this same process - and
 * the holder of the last reference is the thread that is exiting. */
void hw_procstate_put(hw_procstate_t *ps) {
    uint32_t r;

    if (!ps) {
        return;
    }
    for (;;) {
        r = __atomic_load_n(&ps->refs, __ATOMIC_ACQUIRE);
        if (r == 0u) {
            /* A reference given back that nobody held - the process-state
             * analogue of frames_double_put. Every put must match a new() or a
             * clone's increment, so this is always zero in a healthy boot; the
             * boot gate asserts it on the [TASKS] MUSTBEZERO line. Counted
             * rather than panicked so a whole boot can be judged at once. */
            vibeos_task_stats()->procstate_double_put++;
            return;   /* never taken, or already given back */
        }
        if (r == 1u) {
            hw_mm_put(ps->mm);
            ps->mm = 0;
            /* Normally empty already: the last thread to leave the table
             * closed it (linux_files_leave) before switching away. What is
             * left is a process that never ran - a spawn that failed after
             * its console was installed - and its descriptions would
             * otherwise be held for the rest of the boot. On an empty table
             * this does nothing. */
            vibeos_fdtable_destroy(&ps->files);
        }
        if (__atomic_compare_exchange_n(&ps->refs, &r, r - 1u, 0,
                                        __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
            return;
        }
    }
}

/* Defined near the spinlocks, which read it. */
uint32_t g_next_pid = 1;
uint32_t g_init_pid;   /* the first program the kernel starts: who adopts orphans */

/* A live user task's slot state, for the walks below: neither free, nor being
 * built, nor ended. */
int hw_task_live(int i) {
    vibeos_task_state_t st = hw_slot_state(i);

    return g_tasks[i].id.is_user && st != HW_TASK_FREE && st != HW_TASK_RESERVED &&
           st != HW_TASK_ZOMBIE;
}

/* The live leader of process `tgid`, or -1. */
static int hw_leader_of(uint32_t tgid) {
    int i;

    for (i = 0; i < VIBEOS_HW_MAX_TASKS; i++) {
        if (hw_task_live(i) && g_tasks[i].id.pid == tgid && g_tasks[i].id.tgid == tgid) {
            return i;
        }
    }
    return -1;
}

/* POSIX's orphaned process group: no member has a parent in another group of
 * the same session - nobody left who could continue its stopped jobs. `gone`
 * is a process about to stop counting (its tgid), 0 for none; a member whose
 * parent is init has no such connection either. */
static int hw_pgrp_orphaned(uint32_t pgid, uint32_t gone) {
    int i, p;

    for (i = 0; i < VIBEOS_HW_MAX_TASKS; i++) {
        if (!hw_task_live(i) || g_tasks[i].id.pgid != pgid || g_tasks[i].id.tgid == gone ||
            g_tasks[i].id.ppid == g_init_pid) {
            continue;
        }
        p = hw_leader_of(g_tasks[i].id.ppid);
        if (p >= 0 && g_tasks[p].id.pgid != pgid && g_tasks[p].id.sid == g_tasks[i].id.sid) {
            return 0;
        }
    }
    return 1;
}

int hw_pgrp_is_orphaned(uint32_t pgid) {
    return hw_pgrp_orphaned(pgid, 0);
}

/* An orphaned group with a stopped member is sent SIGHUP and then SIGCONT,
 * as POSIX requires and Linux does (kill_orphaned_pgrp): otherwise what was
 * stopped stays stopped for ever, since whoever could have continued it is
 * gone. LTP's waitpid13 moves half its children into a group of their own and
 * stops them; when the test was killed for its time, its group's SIGKILL did
 * not reach them, and they held their slots until fork was EAGAIN for the tests
 * after (L2 step 6's LTP run). The hangup is delivered on the continue. */
static void hw_pgrp_hangup_if_stopped(uint32_t pgid, uint32_t gone) {
    int i, stopped = 0;

    if (pgid == 0u) {
        return;
    }
    for (i = 0; i < VIBEOS_HW_MAX_TASKS; i++) {
        stopped |= hw_task_live(i) && g_tasks[i].id.pgid == pgid && g_tasks[i].id.signal_stopped;
    }
    if (!stopped || !hw_pgrp_orphaned(pgid, gone)) {
        return;
    }
    /* The hangup to each process first, then the continue - to each process
     * and to every task that is stopped, since a stop here is a task's. */
    for (i = 0; i < VIBEOS_HW_MAX_TASKS; i++) {
        if (hw_task_live(i) && g_tasks[i].id.pgid == pgid && g_tasks[i].id.pid == g_tasks[i].id.tgid) {
            (void)hw_signal_send(i, VIBEOS_SIGHUP, 0);
        }
    }
    for (i = 0; i < VIBEOS_HW_MAX_TASKS; i++) {
        if (hw_task_live(i) && g_tasks[i].id.pgid == pgid &&
            (g_tasks[i].id.pid == g_tasks[i].id.tgid || g_tasks[i].id.signal_stopped)) {
            (void)hw_signal_send(i, VIBEOS_SIGCONT, 0);
        }
    }
}

/* A process's children go to init when the last of its tasks ends, as on Linux.
 * init waits for whatever it is given (user/prog/init.c: "an orphan we
 * adopted"), and the kernel never gave it anything: a child whose parent had
 * gone stayed a zombie with nobody to reap it, holding its task slot for the
 * rest of the boot. Every LTP test killed for its time left its children like
 * that, until fork was EAGAIN for every test after (L2 step 5's run). Under the
 * scheduler's lock; `dying` is already ZOMBIE or on its way out. */
static void hw_orphans_to_init(int dying) {
    uint32_t tgid = g_tasks[dying].id.tgid;
    uint32_t groups[VIBEOS_HW_MAX_TASKS];
    int i, j, init = -1, zombies = 0, ngroups = 0, parent;

    if (g_init_pid == 0u || tgid == g_init_pid) {
        return;
    }
    for (i = 0; i < VIBEOS_HW_MAX_TASKS; i++) {
        vibeos_task_state_t st = hw_slot_state(i);

        if (i == dying || st == HW_TASK_FREE || st == HW_TASK_RESERVED) {
            continue;
        }
        if (g_tasks[i].id.tgid == tgid && g_tasks[i].id.is_user && st != HW_TASK_ZOMBIE) {
            return;   /* the process lives on in another of its threads */
        }
        if (g_tasks[i].id.is_user && g_tasks[i].id.pid == g_init_pid && st != HW_TASK_ZOMBIE) {
            init = i;
        }
    }
    for (i = 0; i < VIBEOS_HW_MAX_TASKS; i++) {
        vibeos_task_state_t st = hw_slot_state(i);

        if (i != dying && st != HW_TASK_FREE && st != HW_TASK_RESERVED && g_tasks[i].id.is_user &&
            g_tasks[i].id.ppid == tgid && g_tasks[i].id.tgid != tgid) {
            g_tasks[i].id.ppid = g_init_pid;
            /* What it asked to be told when this happened (PR_SET_PDEATHSIG):
             * a compositor ends with the program that runs the session. */
            if (g_tasks[i].id.pdeath_sig != 0u && st != HW_TASK_ZOMBIE) {
                (void)hw_signal_raise(i, g_tasks[i].id.pdeath_sig);
            }
            zombies += st == HW_TASK_ZOMBIE ? 1 : 0;
            /* A child in a group of its own, in this session: this process may
             * have been that group's last connection outside it. */
            if (st != HW_TASK_ZOMBIE && g_tasks[i].id.pgid != g_tasks[dying].id.pgid &&
                g_tasks[i].id.sid == g_tasks[dying].id.sid) {
                for (j = 0; j < ngroups && groups[j] != g_tasks[i].id.pgid; j++) {
                }
                if (j == ngroups) {
                    groups[ngroups++] = g_tasks[i].id.pgid;
                }
            }
        }
    }
    if (zombies > 0 && init >= 0 && hw_slot_state(init) == HW_TASK_BLOCKED) {
        (void)hw_task_set_state(init, HW_TASK_READY, __func__);
        HW_TASK_MARK(init, ready_by, "init_given_orphans");
    }
    /* The groups this end leaves orphaned: its own, when its parent is outside
     * it in the same session - the connection that just went - and each of its
     * children's, checked now that they are init's. */
    parent = hw_leader_of(g_tasks[dying].id.ppid);
    if (parent >= 0 && g_tasks[parent].id.pgid != g_tasks[dying].id.pgid &&
        g_tasks[parent].id.sid == g_tasks[dying].id.sid) {
        hw_pgrp_hangup_if_stopped(g_tasks[dying].id.pgid, tgid);
    }
    for (j = 0; j < ngroups; j++) {
        hw_pgrp_hangup_if_stopped(groups[j], tgid);
    }
}

int hw_task_describe(uint32_t slot, vibeos_task_desc_t *out) {
    const hw_task_t *t;
    uint32_t i;

    if (!out || slot >= (uint32_t)VIBEOS_HW_MAX_TASKS) {
        return -1;
    }
    t = &g_tasks[slot];
    out->slot = slot;
    out->generation = t->alloc_seq;
    out->state = (uint32_t)hw_task_state(t);
    out->state_name = hw_task_state_name(hw_task_state(t));
    out->pid = t->id.pid;
    out->tgid = t->id.tgid;
    out->ppid = t->id.ppid;
    out->is_user = t->id.is_user;
    out->is_thread = t->id.is_thread;
    out->on_cpu = t->on_cpu;
    out->cr3 = t->cr3;
    out->cr3_set_by = t->cr3_set_by;
    out->ready_by = t->ready_by;
    out->aspace_killed_by = t->aspace_killed_by;
    for (i = 0; i + 1u < sizeof(out->exe) && t->proc.exe_path[i]; i++) {
        out->exe[i] = t->proc.exe_path[i];
    }
    out->exe[i] = 0;
    return 0;
}

/* Everything a user program can ask for goes through here. Both fork and
 * clone(CLONE_THREAD) do, which is the point: the guard was on fork alone, and
 * a thread-based bomb - which is all pthread_create does in a loop - filled the
 * table including the reserve that was supposed to keep the machine
 * administrable. One entry point, so a third way to make a task cannot forget
 * to ask. */
int hw_task_alloc_for_user(const char *what) {
    vibeos_fork_verdict_t v = VIBEOS_FORK_OK;
    uint32_t pid = (g_current_task >= 0) ? g_tasks[g_current_task].id.tgid : 0u;
    int privileged = (g_current_task >= 0) && g_tasks[g_current_task].id.pid <= 1u;
    int idx = hw_task_alloc_guarded(1, privileged, pid, &v);

    if (idx < 0 && v != VIBEOS_FORK_OK) {
        vibeos_x86_64_serial_lock();
        vibeos_x86_64_serial_puts("[SCHED] ");
        vibeos_x86_64_serial_puts(what ? what : "spawn");
        vibeos_x86_64_serial_puts(" refused reason=");
        vibeos_x86_64_serial_puts(vibeos_fork_verdict_name(v));
        vibeos_x86_64_serial_puts(" pid=0x");
        vibeos_x86_64_serial_print_hex((uint64_t)pid);
        vibeos_x86_64_serial_puts("\n");
        vibeos_x86_64_serial_unlock();
    }
    return idx;
}

/* Control-C from the kernel's own serial console. What it does is the
 * terminal's to decide (docs/shell/s1.md step 2): it goes to the foreground
 * group when ISIG is set. There used to be a fallback to the newest task when
 * the group had nobody, which signalled a program that was not the job. */
void vibeos_x86_64_console_interrupt(void) {
    int taken = vibeos_tty_control(3);

    /* Always say what happened, including "nothing": an echo and a signal look
     * identical from outside. One line, one call. */
    vibeos_x86_64_serial_lock();
    vibeos_x86_64_serial_puts("[SIG] console interrupt: taken=0x");
    vibeos_x86_64_serial_print_hex((uint64_t)taken);
    vibeos_x86_64_serial_puts(" fg_pgid=0x");
    vibeos_x86_64_serial_print_hex((uint64_t)g_console_foreground_pgid);
    vibeos_x86_64_serial_puts("\n");
    vibeos_x86_64_serial_unlock();
}

void hw_keyboard_wake(void) {
    int i;

    hw_wait_note();   /* a poll on the console */
    hw_spin_lock_named(&g_sched_lock, __func__);
    for (i = 0; i < VIBEOS_HW_MAX_TASKS; i++) {
        if (hw_slot_state(i) == HW_TASK_BLOCKED && g_tasks[i].id.wait_input) {
            g_tasks[i].id.wait_input = 0;
            (void)hw_task_set_state(i, HW_TASK_READY, __func__);
            HW_TASK_MARK(i, ready_by, "keyboard_wake");
        }
    }
    hw_spin_unlock(&g_sched_lock);
}

uint64_t g_core_wakes;

/* Something changed that a waiting task may be waiting for: end the hlt of
 * every other core one of them is waiting on (M-219).
 *
 * Every wait here looks again at each tick, and ks_wake_waiters - called from
 * every pipe, socket and queue "to wake whoever waits" - woke only readers of
 * the console: hw_keyboard_wake, at the price of the scheduler's lock and the
 * whole task table per call. So each handoff through a pipe took what was left
 * of a tick, up to ten milliseconds, however idle the other core was.
 *
 * A waiter that looked just before the change and parks just after this misses
 * it and looks at its next tick, which is what all of them did before. */
static uint32_t hw_end_parks_but(int held) {
    uint64_t rflags;
    uint32_t i, me, woken = 0;

    /* An IPI is two writes to the controller, and no other may come between
     * them; nor may the task change core while it asks which one it is on. */
    __asm__ __volatile__("pushfq; popq %0; cli" : "=r"(rflags)::"memory");
    me = hw_this_cpu()->index;
    for (i = 0; i < VIBEOS_HW_MAX_CPUS; i++) {
        uint32_t one = 1u;

        if (i != me && g_cpus[i].online && __atomic_load_n(&g_cpus[i].parked, __ATOMIC_ACQUIRE) == 1u &&
            !(held && hw_core_waits(i)) &&
            __atomic_compare_exchange_n(&g_cpus[i].parked, &one, 0u, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
            woken++;
            vibeos_x86_64_lapic_ipi_one(g_cpus[i].lapic_id, 0xFDu);
        }
    }
    if (rflags & 0x200ull) {
        __asm__ __volatile__("sti" ::: "memory");
    }
    return woken;
}
uint32_t hw_end_parks(void) { return hw_end_parks_but(0); }

volatile uint32_t g_wait_events;

/* Something happened that a held wait may be for (ks_wait_event). The tasks
 * whose core is still theirs are hw_end_parks' to wake; one that was taken off
 * its core is runnable again from here, and for each an idle core is told, or
 * it would wait for that core's next tick. */
void hw_wait_note(void) {
    uint64_t rflags;
    uint32_t i, me, held = 0;

    __atomic_add_fetch(&g_wait_events, 1u, __ATOMIC_SEQ_CST);
    for (i = 0; i < (uint32_t)VIBEOS_HW_MAX_TASKS; i++) {
        held += (__atomic_load_n(&g_tasks[i].id.wait_held, __ATOMIC_ACQUIRE) == VIBEOS_WAIT_HELD && !g_tasks[i].on_cpu) ? 1u : 0u;
    }
    if (held == 0u) {
        return;
    }
    __asm__ __volatile__("pushfq; popq %0; cli" : "=r"(rflags)::"memory");
    me = hw_this_cpu()->index;
    for (i = 0; i < VIBEOS_HW_MAX_CPUS && held != 0u; i++) {
        uint32_t two = 2u;

        if (i != me && g_cpus[i].online && __atomic_load_n(&g_cpus[i].parked, __ATOMIC_ACQUIRE) == 2u &&
            __atomic_compare_exchange_n(&g_cpus[i].parked, &two, 0u, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
            held--;
            vibeos_x86_64_lapic_ipi_one(g_cpus[i].lapic_id, 0xFDu);
        }
    }
    if (rflags & 0x200ull) {
        __asm__ __volatile__("sti" ::: "memory");
    }
}

/* Is that core standing in hlt for a task with nothing to look at? Then it can
 * run another one meanwhile. Asked without the lock: hw_schedule decides. */
int hw_core_waits(uint32_t cpu) {
    int c = g_cpus[cpu].current_task;

    return c >= 0 && c < VIBEOS_HW_MAX_TASKS && !g_tasks[c].id.is_idle &&
           (hw_slot_state(c) == HW_TASK_BLOCKED || hw_wait_holds(&g_tasks[c].id));
}

/* Only the core a task is on counts for it, so there is nobody to race. */
void hw_task_count(int slot, uint32_t event) {
    uint64_t *n = &g_tasks[slot].id.ev[event];

    __atomic_store_n(n, *n + 1u, __ATOMIC_RELAXED);
}

uint64_t g_ready_wakes;
/* One core whose mark is `want` told to look, and 1; or 0. The core that has
 * `slot`, for want 1; any it may run on otherwise; with `lend`, one of those
 * that stands in hlt for a task with nothing to look at. */
static int hw_tell_core(int slot, uint32_t me, uint32_t want, int lend) {
    uint32_t i;

    for (i = 0; i < VIBEOS_HW_MAX_CPUS; i++) {
        uint32_t seen = want;

        if (i == me || !g_cpus[i].online ||
            (want == 1u && !lend ? g_cpus[i].current_task != slot : !vibeos_sched_policy_allows((uint32_t)slot, i)) ||
            (lend && !hw_core_waits(i))) {
            continue;
        }
        if (__atomic_load_n(&g_cpus[i].parked, __ATOMIC_ACQUIRE) == want &&
            __atomic_compare_exchange_n(&g_cpus[i].parked, &seen, 0u, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
            vibeos_x86_64_lapic_ipi_one(g_cpus[i].lapic_id, 0xFDu);
            return 1;
        }
    }
    return 0;
}

uint64_t g_cores_lent;

/* A task that was blocked, or has just been made, may run. Nobody said so: the
 * task sat READY beside idle cores until one of them took its next tick, so a
 * futex handed from one thread to another took more than ten milliseconds
 * where a pipe took a tenth of one (issue #85's first measurements).
 *
 * If a core still has it - it blocked there and that core has not ticked since
 * - that core's hlt is ended, and the wait looks again. Otherwise one idle core
 * that may run it is told, and picks. None idle: one that stands in hlt for a
 * task with nothing to look at. None of those either: the next tick anywhere,
 * as before. The caller usually holds the scheduler's lock, which the core told
 * then waits for; it is let go a few lines later. */
int hw_ready_note(int slot) {
    uint64_t rflags;
    uint32_t me;
    int told = 0;

    if (g_tasks[slot].id.is_idle) {
        return 0;
    }
    __asm__ __volatile__("pushfq; popq %0; cli" : "=r"(rflags)::"memory");
    me = hw_this_cpu()->index;
    if (g_tasks[slot].on_cpu) {
        told = hw_tell_core(slot, me, 1u, 0);
    } else if (hw_tell_core(slot, me, 2u, 0) || hw_tell_core(slot, me, 1u, 1)) {
        told = 2;
    }
    if (rflags & 0x200ull) {
        __asm__ __volatile__("sti" ::: "memory");
    }
    return told;   /* 1: the core it still had; 2: another */
}

/* The object called `name` changed (M-272). Whoever waits for something else is
 * left alone: held off its core, or with its core in hlt. A wait not begun yet
 * is let go of whatever it asked - it has not finished saying - and one that is
 * not held by the scheduler looks again, as after hw_wake_parked. */
void hw_wake_named(uint64_t name) {
    uint32_t i, woken = 0;

    __atomic_thread_fence(__ATOMIC_SEQ_CST);   /* the change is seen, or its waiter is */
    for (i = 0; i < (uint32_t)VIBEOS_HW_MAX_TASKS; i++) {
        vibeos_task_t *t = &g_tasks[i].id;
        uint8_t how = __atomic_load_n(&t->wait_held, __ATOMIC_SEQ_CST);

        while (how == VIBEOS_WAIT_ARMED ||
               ((how == VIBEOS_WAIT_HELD || how == VIBEOS_WAIT_UNHELD) &&
                (t->wait_names == 0u || (t->wait_names & name) != 0u))) {
            uint8_t was = how;

            if (__atomic_compare_exchange_n(&t->wait_held, &how, (uint8_t)VIBEOS_WAIT_LET_GO, 0,
                                            __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {
                if (was != VIBEOS_WAIT_ARMED) {
                    __atomic_add_fetch(&vibeos_task_stats()->waits_named, 1u, __ATOMIC_RELAXED);
                    woken += hw_ready_note((int)i) == 1 ? 1u : 0u;
                }
                break;
            }
        }
    }
    __atomic_add_fetch(&g_core_wakes, woken + hw_end_parks_but(1), __ATOMIC_RELAXED);
}

void hw_wake_parked(void) {
    uint32_t i;

    hw_wait_note();
    /* Counted here and not in hw_end_parks: signals and packets end parks too,
     * and with theirs in the number the gate could not see this one stop. */
    __atomic_add_fetch(&g_core_wakes, hw_end_parks(), __ATOMIC_RELAXED);
    /* A console reader is BLOCKED, not parked. Asked without the lock, which
     * is then taken only when there is one. */
    for (i = 0; i < (uint32_t)VIBEOS_HW_MAX_TASKS; i++) {
        if (__atomic_load_n(&g_tasks[i].id.wait_input, __ATOMIC_ACQUIRE)) {
            hw_keyboard_wake();
            return;
        }
    }
}

static void hw_task_init_user_ctx(vibeos_x86_64_isr_frame_t *c, uint64_t entry, uint64_t sp) {
    uint32_t k;
    for (k = 0; k < (uint32_t)sizeof(*c); k++) {
        ((uint8_t *)(void *)c)[k] = 0;
    }
    c->rip = entry;
    c->cs = VIBEOS_HW_USER_CODE_SEL;
    c->rflags = 0x202;   /* reserved bit + IF */
    c->rsp = sp;         /* atop argc/argv/envp/auxv, 16-byte aligned */
    c->ss = VIBEOS_HW_USER_DATA_SEL;
}

/* Adopt the currently-executing kernel flow as a schedulable task, so the
 * kernel (and its serial CLI) is just another entry in the run queue rather
 * than something the scheduler has to "return to". */
int hw_task_adopt_kernel(void) {
    int i = hw_task_alloc();
    if (i < 0) {
        return -1;
    }
    (void)hw_task_set_state(i, HW_TASK_RUNNING, __func__);
    g_tasks[i].on_cpu = 1;          /* it is this CPU, right now */
    g_tasks[i].id.is_user = 0;
    g_tasks[i].id.pid = (uint32_t)__sync_fetch_and_add(&g_next_pid, 1u);
    g_tasks[i].id.tgid = g_tasks[i].id.pid;
    g_tasks[i].id.pgid = g_tasks[i].id.pid;
    g_tasks[i].id.sid = g_tasks[i].id.pid;
    g_tasks[i].kstack_top = hw_this_cpu()->syscall_kstack_top;
    g_tasks[i].cr3 = (uint64_t)(uintptr_t)&g_pml4[0];
    HW_TASK_MARK(i, cr3_set_by, "adopt_kernel");
    g_current_task = i;
    return i;
}

/* Idle task body: nothing to run on this core, so wait for the next interrupt
 * rather than burning the core in a spin. */
static void hw_idle_loop(void) {
    for (;;) {
        /* The filesystems' background work (E4-016): a transaction that has
         * waited past its commit interval is committed by whichever core has
         * nothing else to do - there is no kernel thread for it. At most once
         * a second, and only when the clock is set. It was core 0's alone,
         * and a core 0 kept busy never committed anything (M-220); any idle
         * core does it now, one at a time - the RTC re-read inside is port
         * I/O with no lock of its own. */
        {
            static volatile uint32_t busy;
            static uint64_t last;

            if (!__sync_lock_test_and_set(&busy, 1u)) {
                uint64_t now = vibeos_fs_now_ns();

                if (now != 0u && now - last >= 1000000000ull) {
                    last = now;
                    vibeos_fs_tick_all();
                    vibeos_logsink_drain();
                    hw_rtc_resync();
                    hw_boot_stack_check();
                }
                __sync_lock_release(&busy);
            }
        }
        hw_sched_point("block");
        __asm__ __volatile__("cli" ::: "memory");
        __atomic_store_n(&hw_this_cpu()->parked, 2u, __ATOMIC_SEQ_CST);   /* hw_wait_note */
        hw_tell_self();
        __asm__ __volatile__("sti; hlt" ::: "memory");
    }
}

/* Every CPU needs a task it can always fall back to, so the scheduler never has
 * to invent a context when the last runnable task blocks or exits. */
int hw_task_create_idle(hw_cpu_t *cpu) {
    int i = hw_task_alloc();
    if (i < 0) {
        return -1;
    }
    g_tasks[i].kstack_top = hw_alloc_kstack(&g_tasks[i].kstack_base, &g_tasks[i].kstack_pages);
    if (g_tasks[i].kstack_top == 0) {
        hw_task_release(i);
        return -1;
    }
    {
        vibeos_x86_64_isr_frame_t *c = &g_tasks[i].ctx;
        uint32_t k;
        for (k = 0; k < (uint32_t)sizeof(*c); k++) {
            ((uint8_t *)(void *)c)[k] = 0;
        }
        c->rip = (uint64_t)(uintptr_t)hw_idle_loop;
        c->cs = VIBEOS_HW_KERNEL_CS;
        c->ss = VIBEOS_HW_KERNEL_DS;
        c->rflags = 0x202;
        /* Leave slack below the top, and land on rsp % 16 == 8: the idle loop is
         * entered by iretq rather than by a call, so the ABI's post-call stack
         * alignment has to be reproduced by hand. */
        c->rsp = g_tasks[i].kstack_top - 56ull;
    }
    g_tasks[i].cr3 = (uint64_t)(uintptr_t)&g_pml4[0];
    HW_TASK_MARK(i, cr3_set_by, "create_idle");
    g_tasks[i].id.is_user = 0;
    g_tasks[i].id.is_idle = 1;
    /* An idle task is a class, not a flag the picker special-cases. */
    (void)vibeos_sched_policy_admit((uint32_t)i, VIBEOS_SCHED_IDLE, 19, 0u);
    g_tasks[i].id.pid = (uint32_t)__sync_fetch_and_add(&g_next_pid, 1u);
    g_tasks[i].id.tgid = g_tasks[i].id.pid;
    g_tasks[i].id.pgid = g_tasks[i].id.pid;
    g_tasks[i].id.sid = g_tasks[i].id.pid;
    cpu->idle_task = i;
    /* The queue needs to know the fallback too, or a CPU with nothing runnable
     * is told to keep running a task that has stopped. */
    vibeos_runq_set_idle(&g_runq, (uint32_t)cpu->index, i);
    /* Published last (#239). READY came before is_idle, so the BSP's
     * scheduler - live and taking ticks while the APs start - could pick a
     * READY slot not yet marked idle, run hw_idle_loop on it, and then the
     * AP entered the same context: two cores, one task, one stack. Nothing
     * picks a slot before it is READY, and when it is, it is already an
     * idle task the picker skips. The fence keeps the compiler and the
     * stores in that order. */
    __sync_synchronize();
    (void)hw_task_set_state(i, HW_TASK_READY, __func__);
    HW_TASK_MARK(i, ready_by, "create_idle");
    return i;
}

/* Create a ring-3 task from an ELF image: private address space, mapped stack,
 * READY to be picked by the scheduler. */
int hw_task_spawn_user(const unsigned char *elf, uint64_t len,
                              const char *const *argv) {
    int i = hw_task_alloc(), lane;
    if (i < 0) {
        return -1;
    }
    /* An embedded image: no path, and no file behind it to map pages from. */
    /* The whole image is in memory here - a program built into the kernel,
     * not one read through the cache - so staged and len are the same. */
    g_tasks[i].ps = hw_procstate_new();
    if (!g_tasks[i].ps) {
        hw_task_release(i);
        return -1;
    }
    /* A program the kernel starts has the console on 0, 1 and 2, as a program a
     * shell starts has whatever the shell left there. They are ordinary
     * descriptors since A3: one console description, three references. */
    if (vibeos_files_std_console(&g_tasks[i].ps->files) != 0) {
        hw_procstate_put(g_tasks[i].ps);
        g_tasks[i].ps = 0;
        hw_task_release(i);
        return -1;
    }
    lane = hw_exec_enter();
    if (hw_proc_create(&g_tasks[i].proc, g_tasks[i].ps, elf, len, len, argv,
                       0, 0, 0u, lane) != 0) {
        hw_exec_leave(lane);
        hw_procstate_put(g_tasks[i].ps);
        g_tasks[i].ps = 0;
        hw_task_release(i);
        return -1;
    }
    hw_exec_leave(lane);
    g_tasks[i].kstack_top = hw_alloc_kstack(&g_tasks[i].kstack_base, &g_tasks[i].kstack_pages);
    if (g_tasks[i].kstack_top == 0) {
        hw_procstate_put(g_tasks[i].ps);
        g_tasks[i].ps = 0;
        hw_task_release(i);
        return -1;
    }
    g_tasks[i].cr3 = hw_proc_cr3(&g_tasks[i].proc);
    HW_TASK_MARK(i, cr3_set_by, "spawn_user");
    hw_task_init_user_ctx(&g_tasks[i].ctx, g_tasks[i].proc.entry,
                          g_tasks[i].proc.user_sp);
    /* Task slots are recycled, so anything the previous occupant left has to
     * be cleared explicitly. A stale TLS base would point the new program at
     * a dead process's thread state. */
    g_tasks[i].fs_base = 0;
    g_tasks[i].gs_base = 0;
    g_tasks[i].disk_locks = 0;
    g_tasks[i].oom_until = 0;
    {
        uint32_t sg;
        g_tasks[i].id.exit_signal = 0;
        g_tasks[i].id.sig_pending = 0;
        g_tasks[i].id.sig_blocked = 0;
        /* The two words exit writes into user memory: the last tenant's would
         * be written into this program's (docs/abi/ L6, found adding the
         * second; the first had been left as the slot had it all along). */
        g_tasks[i].id.clear_child_tid = 0;
        g_tasks[i].id.robust_head = 0;
        for (sg = 0; sg < VIBEOS_HW_NSIG; sg++) {
            g_tasks[i].ps->sig_handler[sg] = SIG_DFL_ADDR;
            g_tasks[i].ps->sig_restorer[sg] = 0;
            g_tasks[i].ps->sig_flags[sg] = 0;
            g_tasks[i].ps->sig_mask[sg] = 0;
        }
    }
    (void)hw_task_set_state(i, HW_TASK_READY, __func__);
    g_tasks[i].id.is_user = 1;
    g_tasks[i].id.pid = (uint32_t)__sync_fetch_and_add(&g_next_pid, 1u);
    g_tasks[i].id.tgid = g_tasks[i].id.pid;
    g_tasks[i].id.pgid = g_tasks[i].id.pid;
    g_tasks[i].id.sid = g_tasks[i].id.pid;
    g_tasks[i].id.signal_stopped = 0;
    g_tasks[i].id.sleep_req = 0;
    return i;
}

/* 1 if a member of thread group `tgid` other than slot `except` has not
 * finished exiting. A thread that has is ZOMBIE only inside the critical
 * section that releases it, so under g_sched_lock "not ZOMBIE" is "alive". */
static int hw_group_has_live_member(uint32_t tgid, int except) {
    int i;

    for (i = 0; i < VIBEOS_HW_MAX_TASKS; i++) {
        vibeos_task_state_t st = hw_slot_state(i);

        if (i != except && g_tasks[i].id.is_user && g_tasks[i].id.tgid == tgid &&
            st != HW_TASK_FREE && st != HW_TASK_RESERVED && st != HW_TASK_ZOMBIE) {
            return 1;
        }
    }
    return 0;
}

/* Tell the parent that the process whose zombie leader is `leader` has ended:
 * wake it out of waitpid and raise SIGCHLD. Under g_sched_lock.
 *
 * Called once per process, by whichever finishes last - the leader, or the
 * last of its other threads (M-117). It used to be the leader's exit alone,
 * and waitpid reaped a zombie leader while another thread was still on its way
 * out of an exit_group: THREADS.ELF's C6_ABORT then saw kill(pid, 0) answer 0
 * for a process its parent had already reaped. Linux does not report a leader
 * until its group is empty, and neither does linux_wait_child now - so a wake
 * at the leader's exit would find nothing to reap, and a SIGCHLD handler that
 * reaps with WNOHANG would find nothing and never be told again. */
static void hw_notify_parent(int leader) {
    int i;
    uint32_t ppid = g_tasks[leader].id.ppid;

    for (i = 0; i < VIBEOS_HW_MAX_TASKS; i++) {
        /* Not a stopped parent: a child's end is no SIGCONT. */
        if (hw_slot_state(i) == HW_TASK_BLOCKED && !g_tasks[i].id.signal_stopped &&
            g_tasks[i].id.pid == ppid) {
            (void)hw_task_set_state(i, HW_TASK_READY, __func__);
            HW_TASK_MARK(i, ready_by, "parent_woken_by_child_exit");
        }
    }
    /* SIGCHLD (docs/abi/ L2). It was never raised: a shell that runs jobs
     * in the background learns of their end from it, and so does any
     * program that waits for children with a handler rather than in
     * waitpid. To the parent's thread-group leader, with how the child
     * ended; under the scheduler's lock, as kill raises. A parent that
     * ignores SIGCHLD, or never set a handler, has it discarded - children
     * of a parent that ignores it are still left for wait() to reap
     * (SA_NOCLDWAIT is not implemented). */
    for (i = 0; i < VIBEOS_HW_MAX_TASKS; i++) {
        vibeos_task_state_t st = hw_slot_state(i);

        if (i != leader && g_tasks[i].id.is_user && st != HW_TASK_FREE &&
            st != HW_TASK_RESERVED && st != HW_TASK_ZOMBIE &&
            g_tasks[i].id.pid == ppid &&
            g_tasks[i].id.pid == g_tasks[i].id.tgid) {
            vibeos_siginfo_t why;
            uint32_t k;

            for (k = 0; k < sizeof(why); k++) {
                ((unsigned char *)&why)[k] = 0;
            }
            why.from = VIBEOS_SIG_FROM_CHILD;
            why.pid = g_tasks[leader].id.tgid;
            why.uid = g_tasks[leader].id.exit_uid;
            if (g_tasks[leader].id.exit_signal != 0u) {
                why.code = (int32_t)VIBEOS_CHILD_KILLED;
                why.status = (int32_t)g_tasks[leader].id.exit_signal;
            } else {
                why.code = (int32_t)VIBEOS_CHILD_EXITED;
                why.status = (int32_t)(g_tasks[leader].id.exit_code & 0xFFu);
            }
            why.stime = linux_cpu_of_process(g_tasks[leader].id.tgid);
            why.utime = linux_ucpu_of_process(g_tasks[leader].id.tgid, why.stime);
            why.stime -= why.utime;
            /* SIGCHLD unless clone or clone3 named another, or none
             * (exit_sig_other; LTP's clone301 found it ignored). */
            if (g_tasks[leader].id.exit_sig_other != VIBEOS_EXIT_SIG_NONE) {
                (void)hw_signal_send(i, g_tasks[leader].id.exit_sig_other != 0u
                                         ? (uint32_t)g_tasks[leader].id.exit_sig_other
                                         : VIBEOS_SIGCHLD, &why);
            }
            break;
        }
    }
}

/* Set as the kernel task finds no user task left. */
uint32_t g_userland_retired;

/* exit(): retire the calling task and switch to another runnable one. Called
 * from the syscall path, so it enters the next task directly and never returns
 * to the caller. */
void hw_task_exit(uint64_t code) {
    /* Exit is the scheduling point that never comes back, so a lock held here
     * is held by a task that will not exist to release it. */
    hw_sched_point("exit");
    /* Whatever the previous task on this core left behind. Safe here: this
     * task is running on its own stack, which is not the parked one. */
    hw_drain_dead_kstack();
    hw_cpu_t *cpu = hw_this_cpu();
    int dying = cpu->current_task;
    int next, i;
    int exit_pin = -1;   /* the shared tables, held until this core leaves */
    uint32_t child_uid = 0;

    /* A task running on this core must be RUNNING, never READY - otherwise it is
     * a scheduling candidate while it is already executing. A futex_wait that was
     * woken in place breaks that: the waker set the task READY, and because the
     * task was still on_cpu it resumed here without going back through
     * hw_schedule, which is the only thing that would have set it RUNNING again.
     * It then reaches this exit as a READY task; the moment on_cpu is cleared
     * below, another core's hw_pick_next (or this one's, at 5745) returns it, and
     * two cores end up on one task while it is torn down - the four-worker crash,
     * whose signature was exactly ready_by=futex_wake on a slot being freed under
     * a running core. Reassert the invariant here, under the scheduler lock. */
    if (dying >= 0) {
        hw_spin_lock_named(&g_sched_lock, __func__);
        if (hw_slot_state(dying) == HW_TASK_READY) {
            (void)hw_task_set_state(dying, HW_TASK_RUNNING, __func__);
        }
        hw_spin_unlock(&g_sched_lock);
    }

    /* A session leader leaving hangs its terminal up (docs/shell/s1.md step
     * 4): the job in the foreground is told, and the terminal is free. */
    if (dying >= 0 && g_tasks[dying].id.is_user && g_tasks[dying].id.pid == g_tasks[dying].id.tgid &&
        g_tasks[dying].id.sid == g_tasks[dying].id.tgid) {
        vibeos_tty_session_ended(g_tasks[dying].id.sid);
    }

    if (dying >= 0 && g_runtime_supervisor_ready && g_tasks[dying].id.service_id != 0) {
        vibeos_process_exit_reason_t reason = g_tasks[dying].id.exit_signal != 0
            ? VIBEOS_PROCESS_EXIT_SIGNAL : VIBEOS_PROCESS_EXIT_NORMAL;
        (void)vibeos_service_supervisor_report_exit_pid(&g_runtime_supervisor,
                                                        g_tasks[dying].id.pid,
                                                        (uint32_t)code, reason);
        g_tasks[dying].id.service_id = 0;
    }

    /* A process owns its sockets and its descriptors, and they go with the
     * last thread to leave the table - not with every thread, which is what
     * each exit did while every thread had a copy: a worker that finished
     * released the sockets its whole process was still using. Done before the
     * task is retired, while the table is still reachable through it. */
    if (dying >= 0 && g_tasks[dying].ps != 0 && linux_files_leave(g_tasks[dying].ps)) {
        hw_spin_lock_named(&g_sched_lock, __func__);
        linux_cpu_children_leave(dying, g_tasks[dying].ps);
        hw_spin_unlock(&g_sched_lock);
        linux_locks_exit(g_tasks[dying].id.tgid);
        /* And its System V semaphore adjustments, SEM_UNDO's (L7). */
        linux_ipc_exit(g_tasks[dying].id.tgid);
        /* And its timers (L2 step 3): a timer that outlived its process would
         * fire into whoever has its pid next. */
        vibeos_ptimer_exit(g_tasks[dying].id.tgid);
        /* Not its sockets by its pid, which is what stood here: leaving the
         * table has closed the ones nobody else holds, and what was left was a
         * connection still sending its last bytes, or one a child of this
         * process went on using - both cut without a word (M-276). */
    }

    if (dying >= 0) {
        /* Only the exit code is recorded here. Becoming a ZOMBIE - which is
         * what lets the parent reap the slot and hand it to the next fork -
         * waits until this task's address space has actually been taken down,
         * further below.
         *
         * It used to happen here, and that window is the wedge: the parent
         * reaps between the announcement and the teardown, a fork on another
         * core takes the freed slot and builds an address space in it, and
         * then the teardown below frees the *new* tenant's page tables. The
         * new process keeps running on a CR3 whose top-level page has gone
         * back to the allocator, and the next core to install it stops on the
         * instruction that loads it, with no kernel mapped to report from. */
        hw_spin_lock_named(&g_sched_lock, __func__);
        g_tasks[dying].id.exit_code = code;
        if (g_tasks[dying].id.is_user) {
            linux_cpu_leave(dying);
        }
        hw_spin_unlock(&g_sched_lock);
        hw_log(VIBEOS_LOG_DEBUG, 40u, (uint64_t)g_tasks[dying].id.pid, code,
               "task exited (a0 = pid, a1 = code)");
        /* On the serial port only what went wrong, as an exit with a code; the
         * log has every one. The port takes milliseconds for a line, thirty in
         * one exit of twenty, a thousand lines a boot, and the parent waited
         * them out (M-357). And every one once userland was said to be over:
         * that it was not is what the gate reads there. */
        if (code != 0u || __atomic_load_n(&g_userland_retired, __ATOMIC_ACQUIRE)) {
            vibeos_x86_64_serial_lock();
            vibeos_x86_64_serial_puts("[SCHED] task pid=0x");
            vibeos_x86_64_serial_print_hex(g_tasks[dying].id.pid);
            vibeos_x86_64_serial_puts(" exited code=0x");
            vibeos_x86_64_serial_print_hex(code);
            vibeos_x86_64_serial_puts("\n");
            vibeos_x86_64_serial_unlock();
        }
    }
    /* Tell a joiner this thread is gone.
     *
     * Before anything is scheduled, and that placement is the whole of it.
     * This used to sit after the switch to the next task, where the CR3 and
     * g_current_task both belong to somebody else - so the write went to
     * another address space and the range check refused it for the honest
     * reason that there was no current user task. The joiner was never woken
     * and pthread_join hung, with the kernel having politely declined to do
     * the one thing the joiner was waiting for.
     *
     * The word lives in the dying task's address space, so it can only be
     * written while that space is still the one loaded. */
    /* The robust locks it still holds first (docs/abi/ L6), in the same
     * address space for the same reason: Linux walks the list before it
     * clears the join word, so a joiner that wakes finds the locks marked. */
    if (dying >= 0 && g_tasks[dying].id.is_user && hw_personality_of_abi(g_tasks[dying].abi) &&
        hw_personality_of_abi(g_tasks[dying].abi)->exit) {
        hw_personality_of_abi(g_tasks[dying].abi)->exit(dying);
    }
    if (dying >= 0 && g_tasks[dying].id.is_user) {
        linux_futex_exit_robust(dying);
    }
    if (dying >= 0 && g_tasks[dying].id.clear_child_tid != 0u) {
        uint64_t addr = g_tasks[dying].id.clear_child_tid;
        uint32_t why = HW_RANGE_OK;

        uint32_t zero = 0;
        if (hw_user_range_why(addr, 4u, 1, &why) &&
            vibeos_uaccess_copy((void *)(uintptr_t)addr, &zero, 4u) == 0) {
            /* The dying thread's process, which is still attached here: this
             * block runs before hw_procstate_put further down. Keep it that
             * way. With the reference already given back, ps would be 0, no
             * waiter would match, and every pthread_join on this thread would
             * sleep forever - with nothing failing to compile. */
            linux_futex_wake(g_tasks[dying].ps, addr, 0x7FFFFFFF);
        } else {
            hw_log(VIBEOS_LOG_WARN, 28u, addr,
                   (uint64_t)why | ((uint64_t)g_tasks[dying].id.pid << 8),
                   "exit: join word not writable, nobody will be woken "
                   "(a1 = reason | tid<<8)");
        }
        g_tasks[dying].id.clear_child_tid = 0;
    }

    /* Off, and not turned back on by anything below: the iretq at the end of
     * vibeos_x86_64_task_enter restores the flags from next's own saved frame.
     * Everything between - the teardown, the locks it takes and releases -
     * saves and restores the interrupt state it found, which is now off. */
    __asm__ __volatile__("cli");
    /* From here to vibeos_x86_64_task_enter this core has made `next` current
     * while still running the dying task's code. A timer interrupt in that
     * stretch makes hw_schedule save this frame - the dying task's, on a kernel
     * stack already parked for release - as next's context, and hand next to
     * another core. The interrupt flag is not guaranteed off here: a task
     * killed out of a wait that did `sti; hlt` arrives with it set. Counted,
     * and the boot gate asserts the count is zero. */
    {
        uint64_t fl;
        __asm__ __volatile__("pushfq; popq %0" : "=r"(fl) : : "memory");
        if ((fl & 0x200ull) != 0u) {
            vibeos_task_stats()->exit_switch_irq_on++;
        }
    }
    /* Which core this is, asked again now that nothing can move the task. The
     * answer taken at the top is the core the exit began on, and the windows
     * above with interrupts open - ks_mm_lock's spin, a task killed out of a
     * `sti; hlt` wait - let a timer preempt it and another core resume it.
     * Kept, this core would pick the *first* core's idle task, which is
     * RUNNING there - two cores on one idle stack - overwrite that core's
     * current_task, and park this task's kernel stack on a core that would
     * free it while this one still stands on it. Written for the
     * `ILLEGAL from=running to=running by=hw_task_exit` seen one boot in six;
     * twelve boots after it never moved exit_migrated, so whether the window
     * is ever used, and whether it was that defect, is not shown. */
    if (hw_this_cpu() != cpu) {
        vibeos_task_stats()->exit_migrated++;
        cpu = hw_this_cpu();
    }
    if (dying >= 0 && cpu->current_task != dying) {
        hw_panic("exit: this core is not running the task that is exiting");
    }
    /* And what the previous task on this core left behind, again (M-337). The
     * drain at the top is not enough: this exit may have slept since - closing
     * a file, waiting for a lock - and been resumed by another exit, which
     * enters the next task directly and not through the scheduler, so nothing
     * drained what it had parked. Parking this task's on top of it lost a
     * kernel stack, and with it the pin that frees a process's tables: a
     * FinalCommander's whole address space, two boots in three. */
    if (cpu->dead_kstack_base != 0 || cpu->dead_as_pin != 0) {
        vibeos_task_stats()->exit_drained_late++;
        hw_drain_dead_kstack();
    }
    hw_spin_lock_named(&g_sched_lock, __func__);
    next = hw_pick_next(cpu);
    if (next < 0) {
        next = cpu->idle_task;
    }
    if (next < 0) {
        hw_spin_unlock(&g_sched_lock);
        vibeos_x86_64_serial_puts("[SCHED] no runnable task; halting\n");
        for (;;) {
            __asm__ __volatile__("hlt");
        }
    }
    /* The successor already RUNNING is the illegal transition seen one boot
     * in six (2026-09-11, 2026-10-07), always on an idle task. Re-reading the
     * core above did not change how often a boot sees it, as far as twelve
     * boots can say, and exit_migrated stayed zero in all of them - so the
     * cause is not known. Say who was running it when it happens, in one
     * line: this core, every core's current and idle task, and the
     * successor's on_cpu. */
    if (hw_slot_state(next) == HW_TASK_RUNNING) {
        uint32_t c;

        vibeos_x86_64_serial_lock();
        vibeos_x86_64_serial_puts("[SCHED] exit: successor already RUNNING next=0x");
        vibeos_x86_64_serial_print_hex((uint64_t)next);
        vibeos_x86_64_serial_puts(" on_cpu=0x");
        vibeos_x86_64_serial_print_hex((uint64_t)g_tasks[next].on_cpu);
        vibeos_x86_64_serial_puts(" here=0x");
        vibeos_x86_64_serial_print_hex((uint64_t)cpu->index);
        vibeos_x86_64_serial_puts(" dying=0x");
        vibeos_x86_64_serial_print_hex((uint64_t)(uint32_t)dying);
        for (c = 0; c < VIBEOS_HW_MAX_CPUS; c++) {
            if (!g_cpus[c].online) {
                continue;
            }
            vibeos_x86_64_serial_puts(" cpu");
            vibeos_x86_64_serial_print_hex((uint64_t)c);
            vibeos_x86_64_serial_puts("_cur=0x");
            vibeos_x86_64_serial_print_hex((uint64_t)(uint32_t)g_cpus[c].current_task);
            vibeos_x86_64_serial_puts("_idle=0x");
            vibeos_x86_64_serial_print_hex((uint64_t)(uint32_t)g_cpus[c].idle_task);
        }
        vibeos_x86_64_serial_puts("\n");
        vibeos_x86_64_serial_unlock();
    }
    if (dying >= 0) {
        g_tasks[dying].on_cpu = 0;
        vibeos_task_touch();
    }
    cpu->current_task = next;
    (void)hw_task_set_state(next, HW_TASK_RUNNING, __func__);
    g_tasks[next].on_cpu = 1;
    vibeos_account_switch(hw_this_cpu()->index, next, vibeos_task_ready_at((uint32_t)next));
    hw_this_cpu()->slice_left = hw_slice_for(next);
    hw_spin_unlock(&g_sched_lock);
    /* No save: the outgoing task is dying and its registers go with it. The
     * restore is not optional though - without it the next task inherits
     * whatever the dying one left, which is the defect this whole mechanism
     * exists to stop, arriving by a different door. */
    hw_fpu_restore(g_tasks[next].fpu);
    hw_task_load_cpu_state(next, 0);
    /* Now on the next task's CR3; the dying user address space is still
     * reachable through the shared kernel identity map, so free it. */
    if (dying >= 0 && g_tasks[dying].id.is_user) {
        int last;
        vibeos_hw_aspace_t gone_as;

        /* The order this subsystem learned the hard way, declared rather than
         * remembered: the address space goes before the slot is announced,
         * because a parent may reap the instant it sees a zombie. A step taken
         * out of order is counted and the boot gate asserts the count. */
        vibeos_teardown_reset((uint32_t)dying);

        hw_spin_lock_named(&g_sched_lock, __func__);
        last = !hw_aspace_still_shared(dying);
        /* Freed from a copy, with the task's pointer cleared under the lock:
         * a pin taken after this decision (hw_aspace_pin) would otherwise
         * read tables already on their way to the allocator. */
        gone_as = g_tasks[dying].proc.as;
        g_tasks[dying].proc.as.pml4 = 0;
        /* And its cr3, which this core left above. Kept until the slot was
         * published, it went on naming the top table after that had been
         * freed: a fork given the same page was then taken to share it with
         * this task (hw_aspace_shared_by_other), and its exec left the copy to
         * a holder that was not one - seventy frames, for good (M-344). */
        g_tasks[dying].cr3 = 0;
        if (!last) {
            /* A sibling is still running in here. Give up the reference
             * without freeing anything - and clear the pointer, so nothing
             * later mistakes this task for an owner. But this core is still
             * on these tables until it switches away, so it holds them by a
             * pin: a sibling that exits meanwhile sees the pin, gives the
             * tables to it, and the drain after the switch frees them. */
            g_tasks[dying].proc.as.pml4 = 0;
            exit_pin = hw_aspace_pin(gone_as.pml4);
        }
        hw_spin_unlock(&g_sched_lock);

        if (!last) {
            /* Shared with a sibling: the tables stay, but this task has still
             * finished with them - the same point in the order. */
            (void)vibeos_teardown_step((uint32_t)dying, VIBEOS_TEARDOWN_ASPACE);
            HW_TASK_MARK(dying, aspace_killed_by, "thread_exit_kept_shared");
        } else {
        vibeos_task_stats()->exited++;
        HW_TASK_MARK(dying, aspace_killed_by, "task_exit");
        hw_aspace_destroy(&gone_as);
        (void)vibeos_teardown_step((uint32_t)dying, VIBEOS_TEARDOWN_ASPACE);
        }
        /* The regions go with the last reference to the process, not with
         * this task. That used to be written as "a sibling thread that keeps
         * the tables keeps the list too", which was true only because every
         * sibling held its own private copy of the list head. */
        /* Who the child was, for the SIGCHLD below: the credentials go with
         * the process state, and that is let go of here. */
        child_uid = g_tasks[dying].ps ? g_tasks[dying].ps->cred.uid : 0u;
        g_tasks[dying].id.exit_uid = child_uid;
        /* The pointer goes before the reference, and under the scheduler's
         * lock: whoever finds another process's state under that lock - /proc
         * since L2 step 6, prlimit before it - takes a reference there, and
         * with the put first it could be given a state already let go. */
        {
            hw_procstate_t *gone;

            hw_spin_lock_named(&g_sched_lock, __func__);
            gone = g_tasks[dying].ps;
            g_tasks[dying].ps = 0;
            hw_spin_unlock(&g_sched_lock);
            hw_procstate_put(gone);
        }
        /* The kernel stack is parked on this core, not left for the parent.
         *
         * We are still executing on it right now, and the parent may reap this
         * slot the instant it sees the zombie - so a reaper that freed the
         * stack would be freeing the one under our feet. See
         * hw_cpu_t::dead_kstack_base. */
    }

    /* Now, and not before: the address space is gone, so a parent that reaps
     * this slot the instant it sees the zombie cannot have its child's page
     * tables pulled out from under it. cr3 goes too - a user task's went with
     * its tables, above - so nothing can be scheduled on a table that has been
     * freed: the guard in hw_task_load_cpu_state would catch that, but not
     * being wrong beats being told. */
    if (dying >= 0) {
        hw_spin_lock_named(&g_sched_lock, __func__);
        g_tasks[dying].cr3 = 0;

        /* Park the stack before the slot is published in any form. Taken from
         * the task under the same lock that publishes the state, so a reaper
         * that sees the zombie can never also see a stack to free. */
        if (cpu->dead_kstack_base != 0 || cpu->dead_as_pin != 0) {
            vibeos_task_stats()->exit_park_lost++;
        }
        cpu->dead_kstack_base = g_tasks[dying].kstack_base;
        cpu->dead_kstack_pages = g_tasks[dying].kstack_pages;
        cpu->dead_as_pin = exit_pin + 1;
        g_tasks[dying].kstack_base = 0;
        g_tasks[dying].kstack_pages = 0;

        /* A thread has no reaper, so it must not become a zombie.
         *
         * waitpid matches on ppid, and a thread inherits its *creator's*
         * parent rather than becoming its child - so the thing that joins it
         * cannot wait for it, and nothing else is looking. Left as a zombie it
         * holds its slot for the rest of the boot.
         *
         * That is exactly what happened. A program creating and joining eight
         * threads leaked eight slots, and the failure surfaced nowhere near the
         * threads: the shell's next fork was refused, on a machine with plenty
         * of memory, because the task table had quietly filled with threads
         * that had already finished. The fork guard is what made it visible -
         * before that the slots were simply gone.
         *
         * Joining is already synchronised without a zombie: exit clears the
         * word the joiner sleeps on and wakes the futex, a few lines above.
         * The zombie was carrying an exit status nobody can ask for.
         *
         * Released here rather than at exit because this is after the context
         * switch: the stack it was running on is no longer in use. */
        if (g_tasks[dying].id.is_thread) {
            /* Through ZOMBIE, not straight to FREE. The transition table
             * refuses running->free outright, and it was right to: the first
             * version of this called hw_task_release directly, the table logged
             * ILLEGAL, and the slot stayed RUNNING for the rest of the boot - a
             * worse leak than the one being fixed, and invisible except for
             * that one line. Reap it immediately afterwards, since this is the
             * reaper nothing else will be. */
            uint32_t tgid = g_tasks[dying].id.tgid;

            (void)hw_task_set_state(dying, HW_TASK_ZOMBIE, __func__);
            hw_orphans_to_init(dying);   /* if it was the last of its process */
            hw_task_release(dying);
            /* The last thread out of a process whose leader is already a
             * zombie is the one that tells the parent (M-117). */
            for (i = 0; i < VIBEOS_HW_MAX_TASKS; i++) {
                if (hw_slot_state(i) == HW_TASK_ZOMBIE && g_tasks[i].id.is_user &&
                    !g_tasks[i].id.is_thread && g_tasks[i].id.pid == tgid &&
                    g_tasks[i].id.tgid == tgid) {
                    if (!hw_group_has_live_member(tgid, i)) {
                        vibeos_task_stats()->exit_parent_told_late++;
                        hw_notify_parent(i);
                    }
                    break;
                }
            }
        } else {
        (void)hw_task_set_state(dying, HW_TASK_ZOMBIE, __func__);
        hw_orphans_to_init(dying);
        g_tasks[dying].id.exit_uid = child_uid;
        if (hw_group_has_live_member(g_tasks[dying].id.tgid, dying)) {
            vibeos_task_stats()->exit_leader_before_threads++;
        } else {
            hw_notify_parent(dying);
        }
        }
        hw_spin_unlock(&g_sched_lock);
        hw_wait_note();   /* a poll on its pidfd */
    }
    hw_ctx_check(next, "schedule");
    vibeos_x86_64_task_enter(&g_tasks[next].ctx); /* does not return */
}

/* What happens to a signal nobody handles.
 *
 * Getting this table wrong is not a small error: an ignored SIGCHLD that kills
 * the process, or a SIGTERM that is quietly dropped, both look like the
 * program misbehaving rather than the kernel. */
int hw_signal_default_kills(uint32_t sig) {
    switch (sig) {
        case VIBEOS_SIGCHLD:
        case VIBEOS_SIGCONT:
        case VIBEOS_SIGWINCH:
            return 0;   /* ignored by default */
        case VIBEOS_SIGSTOP:
        case VIBEOS_SIGTSTP:
        case VIBEOS_SIGTTIN:
        case VIBEOS_SIGTTOU:
            return 0;   /* stops: hw_signal_default_stops. Ctrl+Z killed the job before S1 */
        default:
            return 1;
    }
}

int hw_signal_default_stops(uint32_t sig) {
    return sig == VIBEOS_SIGSTOP || sig == VIBEOS_SIGTSTP || sig == VIBEOS_SIGTTIN || sig == VIBEOS_SIGTTOU;
}

#define HW_STOP_SIGS ((1ull << VIBEOS_SIGSTOP) | (1ull << VIBEOS_SIGTSTP) | (1ull << VIBEOS_SIGTTIN) | \
                      (1ull << VIBEOS_SIGTTOU))

/* Tell a stopped or continued process's parent (docs/shell/s1.md step 1):
 * out of wait, and SIGCHLD with what happened unless it asked not to be told
 * (SA_NOCLDSTOP). The exit's own notice is hw_notify_parent. */
static void hw_notify_parent_stop(int leader, int32_t code, uint32_t sig) {
    int i;
    uint32_t ppid = g_tasks[leader].id.ppid;

    for (i = 0; i < VIBEOS_HW_MAX_TASKS; i++) {
        if (hw_slot_state(i) == HW_TASK_BLOCKED && !g_tasks[i].id.signal_stopped &&
            g_tasks[i].id.pid == ppid) {
            (void)hw_task_set_state(i, HW_TASK_READY, __func__);
            HW_TASK_MARK(i, ready_by, "parent_woken_by_child_stop");
        }
    }
    for (i = 0; i < VIBEOS_HW_MAX_TASKS; i++) {
        vibeos_task_state_t st = hw_slot_state(i);

        if (i != leader && g_tasks[i].id.is_user && st != HW_TASK_FREE && st != HW_TASK_RESERVED &&
            st != HW_TASK_ZOMBIE && g_tasks[i].id.pid == ppid && g_tasks[i].id.pid == g_tasks[i].id.tgid) {
            vibeos_siginfo_t why;
            uint32_t k;

            if (g_tasks[i].ps && (g_tasks[i].ps->sig_flags[VIBEOS_SIGCHLD] & VIBEOS_SA_NOCLDSTOP)) {
                break;
            }
            for (k = 0; k < sizeof(why); k++) {
                ((unsigned char *)&why)[k] = 0;
            }
            why.from = VIBEOS_SIG_FROM_CHILD;
            why.pid = g_tasks[leader].id.tgid;
            why.code = code;
            why.status = (int32_t)sig;
            (void)hw_signal_send(i, VIBEOS_SIGCHLD, &why);
            break;
        }
    }
}

/* Taken off the pending set and not continued since: a SIGCONT that came in
 * between took this back (M-345). */
static int hw_stop_still_wanted(int slot) {
    int wanted;

    hw_spin_lock_named(&g_tasks[slot].sig_lock, __func__);
    wanted = g_tasks[slot].id.stop_taken != 0u;
    g_tasks[slot].id.stop_taken = 0;
    hw_spin_unlock(&g_tasks[slot].sig_lock);
    return wanted;
}

int hw_group_stop(int slot, uint32_t sig) {
    uint32_t tgid;
    int leader, i;

    if (slot < 0 || slot >= VIBEOS_HW_MAX_TASKS) {
        return 0;
    }
    hw_spin_lock_named(&g_sched_lock, __func__);
    if (!hw_stop_still_wanted(slot)) {
        hw_spin_unlock(&g_sched_lock);
        return 0;
    }
    tgid = g_tasks[slot].id.tgid;
    /* A job-control stop in a group nobody can continue is dropped, as
     * POSIX says and Linux does: otherwise Ctrl+Z on a job whose shell has
     * gone would stop it for ever. SIGSTOP is not a job-control signal. */
    if (sig != VIBEOS_SIGSTOP && hw_pgrp_orphaned(g_tasks[slot].id.pgid, 0)) {
        hw_spin_unlock(&g_sched_lock);
        return 0;
    }
    leader = hw_leader_of(tgid);
    if (leader >= 0 && g_tasks[leader].id.stop_sig == 0u) {
        g_tasks[leader].id.stop_sig = (uint8_t)sig;
        g_tasks[leader].id.stop_report = VIBEOS_STOP_REPORT_STOPPED;
        hw_notify_parent_stop(leader, (int32_t)VIBEOS_CHILD_STOPPED, sig);
        /* The rest of the process stops on its next way out of the kernel:
         * a sibling waiting is woken to take it, as Linux's group stop. */
        for (i = 0; i < VIBEOS_HW_MAX_TASKS; i++) {
            if (i != slot && hw_task_live(i) && g_tasks[i].id.is_user && g_tasks[i].id.tgid == tgid &&
                !g_tasks[i].id.signal_stopped) {
                (void)hw_signal_send(i, VIBEOS_SIGSTOP, 0);
            }
        }
    }
    hw_spin_unlock(&g_sched_lock);
    return 1;
}

/* The caller stops. Decided and done in one critical section: a SIGKILL, a
 * SIGCONT or a resume that came after the signal was taken off the pending set
 * found a task not stopped yet, and one that stopped after it did so for good. */
int hw_stop_self(int slot, int alone) {
    hw_task_t *t = &g_tasks[slot];
    int leader, stop;

    hw_spin_lock_named(&g_sched_lock, __func__);
    leader = hw_leader_of(t->id.tgid);
    stop = alone ? t->id.nt_suspend != 0u : leader < 0 || g_tasks[leader].id.stop_sig != 0u;
    if (__atomic_load_n(&t->id.sig_pending, __ATOMIC_ACQUIRE) & (1ull << VIBEOS_SIGKILL)) {
        stop = 0;
    }
    if (stop) {
        t->id.signal_stopped = 1;
        t->id.stop_passed = 1;
        (void)hw_task_set_state(slot, HW_TASK_BLOCKED, __func__);
        HW_TASK_MARK(slot, ready_by, "sigstop");
    }
    hw_spin_unlock(&g_sched_lock);
    return stop;
}

/* One thread of a process, not the process (WO-020): SIGCONT was sent here, and
 * continued every other thread somebody had suspended. */
void hw_thread_unsuspend(int slot) {
    hw_task_t *t = &g_tasks[slot];
    int leader = hw_leader_of(t->id.tgid);

    hw_spin_lock_named(&t->sig_lock, __func__);
    if (t->sig_info[VIBEOS_SIGSTOP].from == VIBEOS_SIG_FROM_SUSPEND) {
        __sync_fetch_and_and(&t->id.sig_pending, ~(1ull << VIBEOS_SIGSTOP));
    }
    hw_spin_unlock(&t->sig_lock);
    if (t->id.signal_stopped && (leader < 0 || g_tasks[leader].id.stop_sig == 0u)) {
        t->id.signal_stopped = 0;
        (void)hw_task_set_state(slot, HW_TASK_READY, __func__);
        HW_TASK_MARK(slot, ready_by, "unsuspend");
    }
}

/* Should a task waiting in the kernel stop waiting?
 *
 * No wait here asked this, and a signal is only delivered on the way back to
 * user space - so a task blocked in a futex, on a pipe, in waitpid or in a
 * console read was moved to READY by hw_signal_raise, ran, and went straight
 * back to sleep. kill -9 could not end a process waiting on a pipe, and
 * exit_group could not end a sibling waiting on anything but the exiting
 * thread's own join. The Ctrl-C case file had already recorded that delivery
 * to a blocked process had never been observed by any test.
 *
 * A signal interrupts a wait only if acting on it does something: SIGKILL and
 * SIGSTOP always, and any other unblocked one unless it would be discarded -
 * ignored, or left at a default that ignores. A wait interrupted by a signal
 * that is then thrown away is a spurious EINTR, and a caller that ignores its
 * wait4 result - the native shell does - would stop waiting for its child.
 * SIGCHLD is never raised today, which is exactly why that case must not be
 * left to chance. */
/* A wait that cannot give up what it waits for - the address-space lock,
 * which every caller assumes it holds on return - may still end its process
 * (M-316), as Linux's killable waits do: only for a signal that will kill it
 * once acted on. A caught one has to wait, since its handler cannot run until
 * the call returns. */
uint32_t hw_signal_fatal(int task) {
    const hw_task_t *t;
    uint64_t ready;
    uint32_t sig;

    if (task < 0 || task >= VIBEOS_HW_MAX_TASKS) {
        return 0;
    }
    t = &g_tasks[task];
    ready = (t->id.sig_pending & ~t->id.sig_blocked) | (t->id.sig_pending & (1ull << VIBEOS_SIGKILL));
    if (ready & (1ull << VIBEOS_SIGKILL)) {
        return VIBEOS_SIGKILL;
    }
    for (sig = 1; sig < VIBEOS_HW_NSIG; sig++) {
        if ((ready & (1ull << sig)) != 0u && t->ps && t->ps->sig_handler[sig] == SIG_DFL_ADDR &&
            hw_signal_default_kills(sig)) {
            return sig;
        }
    }
    return 0;
}

int hw_signal_interrupts(int task) {
    const hw_task_t *t;
    const hw_procstate_t *ps;
    uint64_t ready;
    uint32_t sig;

    if (task < 0 || task >= VIBEOS_HW_MAX_TASKS) {
        return 0;
    }
    t = &g_tasks[task];
    ready = (t->id.sig_pending & ~t->id.sig_blocked) |
            (t->id.sig_pending & ((1ull << VIBEOS_SIGKILL) | (1ull << VIBEOS_SIGSTOP)));
    if (ready == 0u) {
        return 0;
    }
    ps = t->ps;
    for (sig = 1; sig < VIBEOS_HW_NSIG; sig++) {
        uint64_t handler;

        if ((ready & (1ull << sig)) == 0u) {
            continue;
        }
        if (sig == VIBEOS_SIGKILL || sig == VIBEOS_SIGSTOP) {
            return 1;
        }
        handler = ps ? ps->sig_handler[sig] : SIG_DFL_ADDR;
        if (handler == SIG_IGN_ADDR) {
            continue;
        }
        if (handler == SIG_DFL_ADDR && !hw_signal_default_kills(sig) && !hw_signal_default_stops(sig)) {
            continue;
        }
        return 1;
    }
    return 0;
}

/* Raise a signal against a task. Does not deliver it: delivery happens on the
 * way back to user space, on that task's own stack, which is the only place a
 * signal frame can safely be built. Raising can happen from an interrupt, from
 * another CPU, or from the task itself, and none of those own that stack. */
int hw_signal_raise(int task_index, uint32_t sig) {
    return hw_signal_send(task_index, sig, 0);
}

int hw_signal_send(int task_index, uint32_t sig, const vibeos_siginfo_t *info) {
    hw_task_t *t;
    vibeos_procstate_t *ps;
    int r = 0;

    if (task_index < 0 || task_index >= VIBEOS_HW_MAX_TASKS || sig == 0u || sig > VIBEOS_HW_SIG_MAX) {
        return -1;
    }
    /* Read once (M-215): this ran the check on g_tasks[].ps and then read it
     * again for the disposition, and an exit on another core clears it in
     * between - a null dereference in the kernel for a kill that lost a race
     * with exit. */
    ps = __atomic_load_n(&g_tasks[task_index].ps, __ATOMIC_ACQUIRE);
    /* The copy is safe to use only if exit cannot put it meanwhile, and exit
     * clears and puts it under g_sched_lock (M-215). A task raising a signal
     * on itself is safe without it - it is running, so it is not exiting:
     * the fault path and pwrite's SIGXFSZ do that, and were the only callers
     * without the lock on the first boots measured. Any other is named here,
     * the first sixteen times, with its return address for symbolize.py, and
     * a WARN line is a problem the gate reports. */
    if (task_index != hw_current_task() &&
        !(g_sched_lock.locked && g_sched_lock.owner_cpu == (int)vibeos_x86_64_cpu_id())) {
        static uint32_t unlocked_told;

        if (__atomic_fetch_add(&unlocked_told, 1u, __ATOMIC_RELAXED) < 16u) {
            hw_log(VIBEOS_LOG_WARN, 0u, (uint64_t)(uintptr_t)__builtin_return_address(0),
                   (uint64_t)sig, "signal raised without the scheduler lock (M-215; a0 = caller, a1 = signal)");
        }
    }
    if (!g_tasks[task_index].id.is_user || hw_slot_state(task_index) == HW_TASK_FREE ||
        ps == 0) {
        return -1;   /* no process left to hold a disposition: it is exiting */
    }
    /* SIGKILL ends a stop as SIGCONT does: a stopped process can always be
     * killed, and it is not stopped while it dies. */
    if (sig == VIBEOS_SIGKILL && g_tasks[task_index].id.signal_stopped) {
        g_tasks[task_index].id.signal_stopped = 0;
        (void)hw_task_set_state(task_index, HW_TASK_READY, __func__);
        HW_TASK_MARK(task_index, ready_by, "sigkill_stopped");
    }
    /* SIGCONT continues the process, every thread of it, when it is sent -
     * whatever its disposition, blocked or not - and throws away any stop
     * still pending; a stop sent throws away a pending SIGCONT. Each to the
     * whole process, as the stop is (docs/shell/s1.md step 1). */
    if (sig == VIBEOS_SIGCONT || hw_signal_default_stops(sig)) {
        uint32_t tgid = g_tasks[task_index].id.tgid;
        uint64_t drop = sig == VIBEOS_SIGCONT ? HW_STOP_SIGS : (1ull << VIBEOS_SIGCONT);
        int i, leader = hw_leader_of(tgid);

        for (i = 0; i < VIBEOS_HW_MAX_TASKS; i++) {
            if (!hw_task_live(i) || !g_tasks[i].id.is_user || g_tasks[i].id.tgid != tgid) {
                continue;
            }
            /* A suspended thread is not continued with its process: a stop
             * still pending on it is its suspension's from here on. */
            if (sig == VIBEOS_SIGCONT && g_tasks[i].id.nt_suspend != 0u) {
                hw_spin_lock_named(&g_tasks[i].sig_lock, __func__);
                g_tasks[i].sig_info[VIBEOS_SIGSTOP].from = VIBEOS_SIG_FROM_SUSPEND;
                hw_spin_unlock(&g_tasks[i].sig_lock);
                __sync_fetch_and_and(&g_tasks[i].id.sig_pending, ~(drop & ~(1ull << VIBEOS_SIGSTOP)));
                continue;
            }
            hw_spin_lock_named(&g_tasks[i].sig_lock, __func__);
            __sync_fetch_and_and(&g_tasks[i].id.sig_pending, ~drop);
            if (sig == VIBEOS_SIGCONT) {
                g_tasks[i].id.stop_taken = 0;
            }
            hw_spin_unlock(&g_tasks[i].sig_lock);
            if (sig == VIBEOS_SIGCONT && g_tasks[i].id.signal_stopped) {
                g_tasks[i].id.signal_stopped = 0;
                (void)hw_task_set_state(i, HW_TASK_READY, __func__);
                HW_TASK_MARK(i, ready_by, "sigcont");
            }
        }
        if (sig == VIBEOS_SIGCONT && leader >= 0 && g_tasks[leader].id.stop_sig != 0u) {
            g_tasks[leader].id.stop_sig = 0;
            g_tasks[leader].id.stop_report = VIBEOS_STOP_REPORT_CONTINUED;
            hw_notify_parent_stop(leader, (int32_t)VIBEOS_CHILD_CONTINUED, VIBEOS_SIGCONT);
        }
    }
    /* SIGKILL and SIGSTOP cannot be caught or blocked. Honouring a handler for
     * them would make a process unkillable. */
    /* Unless blocked: a blocked signal is kept whatever its disposition, since
     * the disposition may change before it is unblocked - and sigtimedwait
     * takes exactly such signals, ignored or not (Linux's sig_ignored). */
    if (sig != VIBEOS_SIGKILL && sig != VIBEOS_SIGSTOP &&
        ps->sig_handler[sig] == SIG_IGN_ADDR &&
        (g_tasks[task_index].id.sig_blocked & (1ull << sig)) == 0u) {
        return 0;   /* explicitly ignored: raised and discarded, as Linux does */
    }
    /* The reason goes in with the bit, under the task's signal lock, so that
     * delivery never reads one half-written. A signal already pending keeps
     * the reason it was first raised with: one bit, one record. A real-time
     * one is a message, and goes in line behind it (M-271). */
    t = &g_tasks[task_index];
    hw_spin_lock_named(&t->sig_lock, __func__);
    if ((t->id.sig_pending & (1ull << sig)) != 0u) {
        if (sig >= VIBEOS_SIG_RT_FIRST && vibeos_sigq_add(task_index, sig, info) != 0) {
            r = VIBEOS_SIGNAL_NO_ROOM;
        }
        /* The process's stop, behind one thread's suspension: the larger. */
        if (sig == VIBEOS_SIGSTOP && (!info || info->from != VIBEOS_SIG_FROM_SUSPEND)) {
            t->sig_info[sig].from = info ? info->from : (uint32_t)VIBEOS_SIG_FROM_KERNEL;
        }
    } else {
        /* Any left from pending ones thrown away whole, as exec does. */
        vibeos_sigq_drop(task_index, 1ull << sig);
        if (info) {
            t->sig_info[sig] = *info;
        } else {
            uint32_t i;
            for (i = 0; i < sizeof(t->sig_info[sig]); i++) {
                ((unsigned char *)&t->sig_info[sig])[i] = 0;
            }
            t->sig_info[sig].from = VIBEOS_SIG_FROM_KERNEL;
        }
        __sync_fetch_and_or(&t->id.sig_pending, 1ull << sig);
    }
    hw_spin_unlock(&t->sig_lock);
    /* A task asleep in read() has to wake up to notice. A stopped one does not:
     * it is BLOCKED too, and woken by any signal it went back to running its
     * program without a SIGCONT - the signal stays pending until one comes.
     * (Orphaned process groups are sent SIGHUP before SIGCONT for exactly
     * this: the hangup is taken when the group is continued.) */
    if (hw_slot_state(task_index) == HW_TASK_BLOCKED && !g_tasks[task_index].id.signal_stopped) {
        g_tasks[task_index].id.wait_input = 0;
        (void)hw_task_set_state(task_index, HW_TASK_READY, __func__);
        HW_TASK_MARK(task_index, ready_by, "signal_wake");
    }
    /* And one waiting in a call, on another core, looks now rather than at its
     * next tick (M-271). One running its program hears of it at the tick. */
    hw_wait_note();   /* a signalfd's, or a call the signal does not end */
    if (task_index != hw_current_task()) {
        hw_end_parks();
    }
    return r;
}

/* A stop taken on the way out of a system call is a stop there, not at the next
 * tick: the task used to return to its program BLOCKED and run it until the
 * timer switched it away - long enough to enter a futex wait that a wake then
 * ended, with nobody having sent SIGCONT (L2 step 7). It waits until SIGCONT
 * or SIGKILL ends the stop, looking and blocking under the scheduler's lock so
 * that neither can come between the two; 1 if a stop was taken, and the caller
 * then delivers what came meanwhile - the hangup an orphaned group is sent
 * first, above all. A stop that ended before this looked is one too: "stopped"
 * is said on the serial port in between, long enough for the parent to end and
 * the hangup to come, and the child ran on into its program (M-359).
 * Only the system call's exit asks: the timer's runs on an interrupt stack
 * (IST 1) that a second tick inside the first would overwrite, so a stop taken
 * there still runs to the end of its tick. */
int hw_task_hold_while_stopped(void) {
    int cur = hw_this_cpu()->current_task;
    int stopped, passed;

    if (cur < 0 || cur >= VIBEOS_HW_MAX_TASKS || !g_tasks[cur].id.is_user) {
        return 0;
    }
    passed = g_tasks[cur].id.stop_passed != 0u;
    for (;;) {
        hw_spin_lock_named(&g_sched_lock, __func__);
        stopped = g_tasks[cur].id.signal_stopped != 0u;
        /* Not from READY: a wake that came before this core reached its hlt is
         * the scheduler's to act on - the table refuses ready -> blocked, and
         * a sabotage that woke stopped tasks found that out. It is picked
         * again, and blocks then. */
        if (stopped && hw_slot_state(cur) != HW_TASK_READY) {
            (void)hw_task_set_state(cur, HW_TASK_BLOCKED, __func__);
        }
        hw_spin_unlock(&g_sched_lock);
        if (!stopped) {
            g_tasks[cur].id.stop_passed = 0;
            return passed;
        }
        /* Not ks_block_point: that marks the task waiting for /proc, and only
         * the Linux dispatcher, already returned, clears the mark. */
        __asm__ __volatile__("sti; hlt" ::: "memory");
        passed = 1;
    }
}

/* Take one pending signal with its reason; 1 if it was pending. The owner
 * calls this on its way back to user space, while senders on other cores may
 * be in hw_signal_send for the same task. */
int hw_signal_take(int task_index, uint32_t sig, vibeos_siginfo_t *out) {
    hw_task_t *t;
    int had = 0;

    if (task_index < 0 || task_index >= VIBEOS_HW_MAX_TASKS || sig == 0u || sig > VIBEOS_HW_SIG_MAX) {
        return 0;
    }
    t = &g_tasks[task_index];
    hw_spin_lock_named(&t->sig_lock, __func__);
    if (t->id.sig_pending & (1ull << sig)) {
        had = 1;
        if (out) {
            *out = t->sig_info[sig];
        }
        /* The next in line takes its place, and the signal stays pending. */
        if (!vibeos_sigq_take(task_index, sig, &t->sig_info[sig])) {
            __sync_fetch_and_and(&t->id.sig_pending, ~(1ull << sig));
        }
        if (hw_signal_default_stops(sig)) {
            t->id.stop_taken = 1;
        }
    }
    hw_spin_unlock(&t->sig_lock);
    return had;
}

/* exit_group: the whole process ends, and the parent sees `code`.
 *
 * It used to share a case with exit and end only the calling thread, so a
 * worker that called exit() left main running and the parent reaped whatever
 * main returned later - THREADS_C5_EXIT_GROUP saw 7 instead of 42.
 *
 * The siblings are ended with SIGKILL, which also wakes one that is blocked.
 * The group's code is recorded first and delivery consults it, because waitpid
 * builds the status from the leader, and a leader ended by that SIGKILL would
 * otherwise report "killed by 9" - which is what an exit_group built from
 * SIGKILL alone produces, and not what Linux reports.
 *
 * The first caller's code wins, as on Linux. The loop runs under g_sched_lock:
 * it matches slots on ps, and both slots and hw_procstate_t are reused, so an
 * unlocked match can be a new tenant (H-007). An earlier version of this comment
 * said the lock could not be held because hw_signal_raise reaches
 * hw_task_set_state; that function takes no lock, and hw_schedule calls it
 * under this one. */
/* The whole process ends with `code` - or, with `sig`, killed by that signal:
 * a fatal signal ends every thread of a process on Linux, not the one that
 * took it. It used to end only that one (docs/abi/ L6 step 4): glibc's abort
 * in a cancelled thread killed the main thread and left the cancelled one
 * blocked in a futex for ever, and the machine, which leaves userland only
 * once every user task has ended, never finished the boot. */
static void hw_task_exit_group_as(uint64_t code, uint32_t sig) {
    int me = g_current_task;
    hw_procstate_t *ps;
    uint32_t zero = 0;
    int i;

    if (me < 0 || (ps = g_tasks[me].ps) == 0) {
        if (me >= 0) {
            g_tasks[me].id.exit_signal = sig;
        }
        hw_task_exit(code);
        return;
    }
    /* The claim and the store that publishes it run with interrupts masked
     * (M-216): a tick between them could switch the winner out, and a loser
     * spinning below on the same core with IF=0 would then wait for a store
     * nobody can make. With the window closed, the winner is always on a core
     * and a handful of instructions from the store. */
    {
        uint64_t flags = vibeos_x86_64_irq_save();
        int won = __atomic_compare_exchange_n(&ps->exit_group_claimed, &zero, 1u, 0,
                                              __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);

        if (won) {
            ps->exit_group_code = code;
            ps->exit_group_signal = sig;
            __atomic_store_n(&ps->exit_group, 1u, __ATOMIC_RELEASE);
        }
        vibeos_x86_64_irq_restore(flags);
        zero = (uint32_t)won;
    }
    if (zero) {
        /* this task published the code */
    } else {
        while (__atomic_load_n(&ps->exit_group, __ATOMIC_ACQUIRE) == 0u) {
            __asm__ __volatile__("pause" ::: "memory");
        }
        code = ps->exit_group_code;
        sig = ps->exit_group_signal;
    }
    hw_spin_lock_named(&g_sched_lock, __func__);
    for (i = 0; i < VIBEOS_HW_MAX_TASKS; i++) {
        if (i != me && g_tasks[i].ps == ps && hw_slot_state(i) != HW_TASK_FREE &&
            hw_slot_state(i) != HW_TASK_RESERVED &&
            hw_slot_state(i) != HW_TASK_ZOMBIE) {
            (void)hw_signal_raise(i, VIBEOS_SIGKILL);
        } else if (i != me && g_tasks[i].ps == ps && hw_slot_state(i) == HW_TASK_RESERVED &&
                   g_tasks[i].id.held) {
            /* Built and held, never started: it cannot run to take the kill,
             * and it kept its process alive for good (v8 review, M-134). A
             * slot still being filled in is not held, and is left alone. */
            g_tasks[i].id.held = 0;
            (void)hw_signal_raise(i, VIBEOS_SIGKILL);
            (void)hw_task_set_state(i, HW_TASK_READY, __func__);
        }
    }
    hw_spin_unlock(&g_sched_lock);
    g_tasks[me].id.exit_signal = sig;
    hw_task_exit(code);
}

void hw_task_exit_group(uint64_t code) {
    hw_task_exit_group_as(code, 0u);
}

void hw_task_kill_group(uint32_t sig) {
    hw_task_exit_group_as(128ull + sig, sig);
}

/* Find a task by thread-group id: kill(pid) names a process, and any of its
 * threads will do as the place to record a pending signal. Threads are looked
 * up by hw_task_by_tid instead, which matches the thread id. */
/* An index, not a reference - H-007, verified. A slot is reused the moment
 * its task is reaped, so an index a syscall found a few instructions ago can
 * name a different task by the time it is used: kill(old_pid, SIGKILL) then
 * lands on whoever forked into the slot. pids are never reused, so what makes
 * the index safe is holding g_sched_lock from the lookup to the use - every
 * allocation and every publish to FREE is done under it. Callers that act on
 * the result take it; hw_signal_raise is safe under it, since
 * hw_task_set_state takes no lock of its own and hw_schedule already calls it
 * there.
 *
 * RESERVED is skipped for the second half of the same finding: allocation
 * leaves the previous tenant's pid, tgid, sid and pgid in place until fork or
 * clone rewrites them, so a slot being built answers to a dead process's id. */
/* Find a process by pid: any live member of the thread group, or its leader
 * dead and not yet reaped - a zombie answers to its pid, as on Linux. A thread
 * that is not the leader and has exited is not the process: it has no reaper,
 * goes through ZOMBIE on its way to FREE, and in that moment kill(pid, 0)
 * answered 0 for a process its parent had already reaped (THREADS.ELF's
 * C6_ABORT, once, 2026-10-21). */
int hw_task_by_pid(uint32_t pid) {
    int i;
    for (i = 0; i < VIBEOS_HW_MAX_TASKS; i++) {
        if (g_tasks[i].id.is_user && hw_slot_state(i) != HW_TASK_FREE &&
            hw_slot_state(i) != HW_TASK_RESERVED &&
            g_tasks[i].id.tgid == pid) {
            if (hw_slot_state(i) == HW_TASK_ZOMBIE && g_tasks[i].id.pid != pid) {
                vibeos_task_stats()->pid_dead_thread_skipped++;
                continue;
            }
            return i;
        }
    }
    return -1;
}

/* Find a task by thread id.
 *
 * This used to be `return hw_task_by_pid(tid);`, under a comment saying there
 * was one thread per process so tid and pid were equal. That stopped being true
 * when clone(CLONE_THREAD) started giving each thread its own id, and the lookup
 * went on matching thread-group ids: a thread that was not the leader matched
 * nothing and tkill answered ESRCH for a thread that existed, while the leader's
 * own id matched whichever member of the group sat in the lowest slot - so
 * tgkill's identity check could refuse even the leader. raise() in a C library
 * is tkill(gettid()), so it failed in every thread but the first.
 *
 * The comment described the kernel at the moment it was written, and nothing
 * made it wrong except the kernel changing around it. */
int hw_task_by_tid(uint32_t tid) {
    int i;
    for (i = 0; i < VIBEOS_HW_MAX_TASKS; i++) {
        if (g_tasks[i].id.is_user && hw_slot_state(i) != HW_TASK_FREE &&
            hw_slot_state(i) != HW_TASK_RESERVED &&
            g_tasks[i].id.pid == tid) {
            return i;
        }
    }
    return -1;
}

/* The power button asks init for what `poweroff` asks it: everybody ended, the
 * volumes let go of, the machine off (M-421). A press before init listens is
 * kept until it does: SIGUSR2 would end it. */
void hw_power_button_tick(void) {
    static int asked;
    int init;

    if (vibeos_x86_64_power_button()) {
        asked = 1;
        vibeos_x86_64_serial_puts("[POWER] button\n");
    }
    if (!asked) {
        return;
    }
    hw_spin_lock_named(&g_sched_lock, __func__);
    init = hw_leader_of(1u);
    if (init >= 0 && g_tasks[init].ps && g_tasks[init].ps->sig_handler[VIBEOS_SIGUSR2] > SIG_IGN_ADDR) {
        asked = 0;
        (void)hw_signal_raise(init, VIBEOS_SIGUSR2);
    }
    hw_spin_unlock(&g_sched_lock);
}

/* One expiry of a process timer (docs/abi/ L2 step 3), from the tick.
 *
 * To the process - its leader if it has one still running, else any thread of
 * it - or to the one thread SIGEV_THREAD_ID named. Under the scheduler's lock,
 * as kill raises: the slot found is the slot signalled. A POSIX timer whose
 * signal is still pending from its last expiry is not raised again; that is an
 * overrun, which the table counts and the next siginfo reports.
 *
 * A timer whose process is gone entirely is a timer exit should have taken
 * with it, and is counted must-be-zero rather than dropped quietly: the next
 * process with that pid would otherwise get its alarms. */
int hw_ptimer_fire(const vibeos_ptimer_fire_t *f) {
    int i, slot = -1, any = 0, pending = 0;

    if (f->signo == 0u || f->signo > VIBEOS_HW_SIG_MAX) {
        return 0;
    }
    hw_spin_lock_named(&g_sched_lock, __func__);
    for (i = 0; i < VIBEOS_HW_MAX_TASKS; i++) {
        vibeos_task_state_t st = hw_slot_state(i);

        if (!g_tasks[i].id.is_user || st == HW_TASK_FREE || st == HW_TASK_RESERVED ||
            st == HW_TASK_ZOMBIE || g_tasks[i].id.tgid != f->tgid) {
            continue;
        }
        any = 1;
        if (f->to_thread) {
            if (g_tasks[i].id.pid == f->tid) {
                slot = i;
            }
        } else if (slot < 0 || g_tasks[i].id.pid == f->tgid) {
            slot = i;
        }
    }
    if (slot >= 0) {
        hw_task_t *t = &g_tasks[slot];
        vibeos_siginfo_t why;
        uint32_t k;

        hw_spin_lock_named(&t->sig_lock, __func__);
        if (f->id >= 0 && (t->id.sig_pending & (1ull << f->signo)) &&
            t->sig_info[f->signo].from == VIBEOS_SIG_FROM_TIMER &&
            t->sig_info[f->signo].code == f->id) {
            /* Still pending: this expiry is an overrun of that signal, and the
             * signal says how many it has when it is taken. */
            t->sig_info[f->signo].status += 1 + (int32_t)f->overrun;
            pending = 1 + t->sig_info[f->signo].status;
        }
        hw_spin_unlock(&t->sig_lock);
        if (!pending) {
            for (k = 0; k < sizeof(why); k++) {
                ((unsigned char *)&why)[k] = 0;
            }
            /* An interval timer's signal is the kernel's (SI_KERNEL, as
             * Linux's alarm), a POSIX timer's says which timer it was. */
            why.from = f->id < 0 ? VIBEOS_SIG_FROM_KERNEL : VIBEOS_SIG_FROM_TIMER;
            why.code = f->id;
            why.status = (int32_t)f->overrun;
            why.addr = f->value;
            (void)hw_signal_send(slot, f->signo, &why);
        }
    }
    hw_spin_unlock(&g_sched_lock);
    if (!any) {
        vibeos_mbz_hit(VIBEOS_MBZ_PTIMER_ORPHAN, f->tgid);
    }
    return pending;
}

/* A tick of CPU time, charged to the timers of the thread it went to. */
void hw_ptimer_charge_current(int slot, int user) {
    if (slot < 0 || slot >= VIBEOS_HW_MAX_TASKS || !g_tasks[slot].id.is_user) {
        return;
    }
    vibeos_ptimer_charge(g_tasks[slot].id.tgid, g_tasks[slot].id.pid, user, hw_ptimer_fire);
}

/* The signal Linux reports for a CPU exception in a program. */
uint32_t hw_fault_signal(uint64_t vector) {
    switch (vector) {
        case 0u:  return VIBEOS_SIGFPE;    /* #DE divide error        */
        case 6u:  return VIBEOS_SIGILL;    /* #UD invalid opcode      */
        case 13u: return VIBEOS_SIGSEGV;   /* #GP general protection  */
        case 14u: return VIBEOS_SIGSEGV;   /* #PF page fault          */
        case 16u:                          /* #MF x87 floating point  */
        case 19u: return VIBEOS_SIGFPE;    /* #XM SIMD floating point */
        case 17u: return VIBEOS_SIGBUS;    /* #AC alignment check     */
        default:  return VIBEOS_SIGSEGV;
    }
}

/* Did this fault find no memory for a page the program had been promised? */
static int hw_fault_no_memory(uint64_t fault_address) {
    return g_tasks[g_current_task].no_memory_at == (fault_address & ~0xFFFull) + 1u;
}

/* The signal for this fault: its vector's, unless it was a page whose file has
 * nothing there. */
static uint32_t hw_fault_signal_at(uint64_t vector, uint64_t fault_address) {
    return vector == 14u && g_tasks[g_current_task].no_file_at == (fault_address & ~0xFFFull) + 1u
               ? VIBEOS_SIGBUS : hw_fault_signal(vector);
}

/* A CPU exception in ring 3, offered to the program before anything is
 * reported (docs/abi/ L2): a SIGSEGV handler that recovers, a garbage
 * collector's write barrier, a JIT's guard page. Until L2 every one of these
 * killed the task - so a runtime that installs a handler on purpose could not
 * run at all. 1 if the frame now enters the program's handler; 0 if the program
 * has none, or blocks or ignores the signal, and the fault goes on to be
 * reported and kill, as before. #BP is the trap model's to continue. */
int hw_fault_to_handler(vibeos_x86_64_isr_frame_t *frame, uint64_t fault_address) {
    uint64_t fault_rip;
    vibeos_siginfo_t why;
    uint32_t fsig, i;

    if (frame->vector >= 32u || frame->vector == 3u ||
        g_current_task < 0 || !g_tasks[g_current_task].id.is_user) {
        return 0;
    }
    if (frame->vector == 14u && hw_fault_no_memory(fault_address)) {
        return 0;   /* not the program's to handle: nothing it did is wrong */
    }
    fsig = hw_fault_signal_at(frame->vector, fault_address);
    for (i = 0; i < sizeof(why); i++) {
        ((unsigned char *)&why)[i] = 0;
    }
    why.from = VIBEOS_SIG_FROM_FAULT;
    why.pid = g_tasks[g_current_task].id.tgid;
    why.trapno = (uint32_t)frame->vector;
    why.fault_err = frame->error_code;
    why.addr = frame->vector == 14u ? fault_address : frame->rip;
    /* "Present" in the error code means present for anybody. A Linux program's
     * low window lies over the kernel's identity map, so its null page is
     * present - for the kernel - and the CPU reports a protection fault where
     * Linux, which maps nothing there, reports a missing page. What the program
     * is told is whether *it* had a mapping: present and user-reachable. */
    if (frame->vector == 14u && (why.fault_err & 1u)) {
        vibeos_vmspace_t sv = hw_vm(&g_tasks[g_current_task].proc.as);
        uint64_t *e = vibeos_vmspace_entry(&sv, fault_address);

        if (!e || (*e & PTE_USER) == 0u) {
            why.fault_err &= ~1ull;
        }
    }
    /* The personality the program speaks decides what a fault is to it: a
     * Linux program's signal, a Windows program's exception (W5 step 5).
     * Where it happened is read first: delivering it moves the saved rip. */
    fault_rip = frame->rip;
    if (hw_personality_of_abi(g_tasks[g_current_task].abi)) {
        if (!hw_personality_of_abi(g_tasks[g_current_task].abi)->fault((struct ks_regs *)frame, &why)) {
            return 0;
        }
    } else if (!linux_signal_fault((struct ks_regs *)frame, fsig, &why)) {
        return 0;
    }
    /* One line, so that a log reader can tell a fault the program took from
     * one that killed it; not [HW][TRAP], which the gate counts as a fault
     * nobody expected. */
    vibeos_x86_64_serial_lock();
    vibeos_x86_64_serial_puts("[SIG] fault taken by the program's handler vector=0x");
    vibeos_x86_64_serial_print_hex(why.trapno);
    vibeos_x86_64_serial_puts(" sig=0x");
    vibeos_x86_64_serial_print_hex(fsig);
    vibeos_x86_64_serial_puts(" addr=0x");
    vibeos_x86_64_serial_print_hex(why.addr);
    vibeos_x86_64_serial_puts(" rip=0x");
    vibeos_x86_64_serial_print_hex(fault_rip);
    vibeos_x86_64_serial_puts("\n");
    vibeos_x86_64_serial_unlock();
    return 1;
}

void hw_fault_kill_current_user(const vibeos_x86_64_isr_frame_t *frame,
                                       uint64_t fault_address) {
    uint64_t vector = frame->vector;
    uint32_t sig;

    if (g_current_task < 0 || !g_tasks[g_current_task].id.is_user) {
        return;   /* nothing to kill: the caller panics instead */
    }
    sig = vector == 14u && hw_fault_no_memory(fault_address) ? VIBEOS_SIGKILL
                                                              : hw_fault_signal_at(vector, fault_address);
    /* One call, one line: this is read next to the trap dump above it, and a
     * diagnostic split across two writes came back interleaved from two cores
     * once already and read as a contradiction. */
    /* A ring-3 instruction fetch on a page that is not present: the page the
     * process was executing from has gone. Nothing else is dumped, so a healthy
     * boot pays nothing. */
    if (vector == 14u && (frame->error_code & 0x01u) == 0u &&
        (frame->error_code & 0x04u) != 0u && (frame->error_code & 0x10u) != 0u) {
        hw_dump_vanished(fault_address);
    }
    hw_log(VIBEOS_LOG_WARN, 29u, vector, (uint64_t)sig,
           "ring-3 fault: killing the task (a0 = vector, a1 = signal)");
    vibeos_x86_64_serial_lock();
    vibeos_x86_64_serial_puts("[HW][TRAP] ring3 fault: killing task, not the machine, cpu=0x");
    vibeos_x86_64_serial_print_hex((uint64_t)vibeos_x86_64_cpu_id());
    vibeos_x86_64_serial_puts(" vector=0x");
    vibeos_x86_64_serial_print_hex(vector);
    vibeos_x86_64_serial_puts(" sig=0x");
    vibeos_x86_64_serial_print_hex(sig);
    /* For a page fault, what the leaf entry held: a page lost with neither a
     * frame nor a slot reads as 0, one sent to swap as a slot with bit 10, and
     * a mapping the process should not touch as present. M-070 killed a task
     * for a page it owned and said only the address. */
    if (vector == 14u && g_current_task >= 0) {
        vibeos_vmspace_t sv = hw_vm(&g_tasks[g_current_task].proc.as);
        uint64_t *e = vibeos_vmspace_entry(&sv, fault_address);

        vibeos_x86_64_serial_puts(" entry=0x");
        vibeos_x86_64_serial_print_hex(e ? *e : 0xFFFFFFFFFFFFFFFFull);
    }
    vibeos_x86_64_serial_puts("\n");
    vibeos_x86_64_serial_unlock();

    /* Take the whole picture before anything is torn down. Filled here, where a
     * trap frame means something, and kept by kernel/diag/crash.c, which takes
     * the copy under its own lock. */
    {
        vibeos_crash_t local;
        vibeos_crash_t *rec = &local;
        const hw_task_t *t = &g_tasks[g_current_task];
        uint32_t i;

        rec->pid = t->id.pid;
        rec->sig = sig;
        rec->vector = vector;
        rec->error_code = frame->error_code;
        rec->fault_addr = fault_address;
        rec->nregs = 0;
#define HW_CRASH_REG(r) do { rec->regs[rec->nregs].name = #r; \
        rec->regs[rec->nregs].value = frame->r; rec->nregs++; } while (0)
        HW_CRASH_REG(rip); HW_CRASH_REG(rsp); HW_CRASH_REG(rbp); HW_CRASH_REG(rflags);
        HW_CRASH_REG(rax); HW_CRASH_REG(rbx); HW_CRASH_REG(rcx); HW_CRASH_REG(rdx);
        HW_CRASH_REG(rsi); HW_CRASH_REG(rdi); HW_CRASH_REG(r8);  HW_CRASH_REG(r9);
#undef HW_CRASH_REG
        for (i = 0; i < sizeof(rec->exe) - 1u && t->proc.exe_path[i]; i++) {
            rec->exe[i] = t->proc.exe_path[i];
        }
        rec->exe[i] = 0;
        /* The stack is user memory and the fault may well have been about
         * exactly that, so every word is range-checked. Stopping at the first
         * unreadable one is the honest thing: a dump that invents the rest is
         * worse than a short dump. */
        rec->stack_words = 0;
        for (i = 0; i < VIBEOS_CRASH_STACK_WORDS; i++) {
            uint64_t addr = frame->rsp + (uint64_t)i * 8ull;
            if (!linux_user_ok(addr, 8u, 0)) {
                break;
            }
            /* Fault-safe on purpose: this runs inside the trap handler, so a
             * direct deref that faulted would nest a fault and panic. */
            if (vibeos_uaccess_copy(&rec->stack[i], (const void *)(uintptr_t)addr,
                                    8u) != 0) {
                break;
            }
            rec->stack_words++;
        }
        (void)vibeos_crash_record(rec);

        vibeos_x86_64_serial_lock();
        vibeos_x86_64_serial_puts("[CRASH] recorded pid=0x");
        vibeos_x86_64_serial_print_hex((uint64_t)rec->pid);
        vibeos_x86_64_serial_puts(" sig=0x");
        vibeos_x86_64_serial_print_hex((uint64_t)sig);
        vibeos_x86_64_serial_puts(" exe=");
        vibeos_x86_64_serial_puts(rec->exe[0] ? rec->exe : "(unknown)");
        vibeos_x86_64_serial_puts(" - `crash` on the console prints it in full\n");

        /* Is this task standing on a page that was given away underneath it?
         *
         * A crash whose registers and stack are all 0xDEAD0000DEAD0000 is not
         * a program bug: that is the pattern this kernel writes into a page as
         * it frees one. The task returned into poison because the memory it
         * was running on had been handed back to the allocator while it was
         * still there.
         *
         * That has now happened three times and been diagnosed from the far
         * end each time. The page still carries the name of whoever released
         * it, in the word after the freelist link, so read it out and say it
         * here - at the crash, where somebody is already looking. */
        if (rec->stack_words > 0 && rec->stack[0] == HW_PAGE_POISON) {
            uint64_t page = frame->rsp & ~0xFFFull;
            const char *freed_by = 0;

            if (linux_user_ok(page, 16u, 0)) {
                freed_by = (const char *)(uintptr_t)((const uint64_t *)(uintptr_t)page)[1];
            }
            vibeos_x86_64_serial_puts("[CRASH] this task's stack is the free-page "
                                      "poison: its memory was reclaimed while it "
                                      "was still running on it");
            if (freed_by &&
                (uint64_t)(uintptr_t)freed_by > 0x100000ull &&
                (uint64_t)(uintptr_t)freed_by < VIBEOS_HW_IDENTITY_LIMIT) {
                vibeos_x86_64_serial_puts(", last freed by ");
                vibeos_x86_64_serial_puts(freed_by);
            }
            vibeos_x86_64_serial_puts("\n");
        }
        vibeos_x86_64_serial_unlock();
    }

    /* The process, not the thread: a fault Linux answers with a fatal
     * signal ends every thread of it (L6 step 4). */
    hw_task_kill_group(sig);   /* switches away; does not return */
}

static hw_lock_t g_crash_lock;

static void hw_crash_lock(void) {
    hw_spin_lock_named(&g_crash_lock, "vibeos_crash");
}

static void hw_crash_unlock(void) {
    hw_spin_unlock(&g_crash_lock);
}

void hw_crash_init(void) {
    vibeos_crash_set_lock(hw_crash_lock, hw_crash_unlock);
    vibeos_crash_reset();
}

/* ---- asking a task who it is ------------------------------------------------------
 *
 * The context switch names a task's identity where it decides (is it idle, is it a
 * user task) and nowhere else in arch_hw.c; the diagnostics and the address-space code
 * ask through these, so what a "pid" is stays this file's business. */
uint32_t hw_task_pid_of(const hw_task_t *t) {
    return t->id.pid;
}

uint32_t hw_task_pgid_of(const hw_task_t *t) {
    return t->id.pgid;
}

int hw_task_is_user_of(const hw_task_t *t) {
    return t->id.is_user;
}

void hw_task_set_service(int slot, uint32_t service_id) {
    g_tasks[slot].id.service_id = service_id;
}


/* A task left READY for seconds with no core (WO-116).
 *
 * The parallel-boot wedge at fcmd.exe's start leaves four cores in hlt inside
 * one process's waits and FCMDT, which polls every 100 ms, silent - and the
 * wedge report can say where each core is but not whether FCMDT was ready and
 * passed over, or waiting for something. This says which, at the moment it
 * happens: once per task and wait, the whole table, one bracketed block.
 * Called by the clock owner once a second; reads without the scheduler's lock
 * on purpose, since it prints and a snapshot a tick old is good enough. */
#define HW_STARVED_TICKS 500u   /* five seconds of the clock owner's ticks */
uint32_t g_sched_starved;

void hw_sched_starvation_check(uint64_t now) {
    static uint64_t said_at[VIBEOS_HW_MAX_TASKS];
    static uint64_t ready_since[VIBEOS_HW_MAX_TASKS];
    static uint32_t ready_gen[VIBEOS_HW_MAX_TASKS];
    static uint32_t second;
    int victim = -1;
    uint32_t i, active = 0;

    for (i = 0; i < (uint32_t)VIBEOS_HW_MAX_TASKS; i++) {
        uint64_t at = vibeos_task_ready_at(i);
        const vibeos_task_state_t st = vibeos_task_state(i);

        active += (st == VIBEOS_TASK_RUNNING || st == VIBEOS_TASK_READY) && !g_tasks[i].id.is_idle &&
                  !g_tasks[i].id.sleeping;
        if (!hw_task_runnable(0, i, 0)) {
            ready_since[i] = 0;
            continue;
        }
        /* ready_at is in the accounting's units; time the wait in the clock's
         * own, from the first check that saw this wait. */
        if (ready_since[i] == 0u || ready_gen[i] != (uint32_t)at) {
            ready_since[i] = now;
            ready_gen[i] = (uint32_t)at;
            continue;
        }
        if (now - ready_since[i] >= HW_STARVED_TICKS && said_at[i] != ready_since[i] && victim < 0) {
            said_at[i] = ready_since[i];
            victim = (int)i;
        }
    }
    if (++second % VIBEOS_LOAD_SECONDS == 0u) {
        vibeos_account_load_sample(active);
    }
    if (victim < 0) {
        return;
    }
    __atomic_add_fetch(&g_sched_starved, 1u, __ATOMIC_RELAXED);
    /* One table a minute at most: it is printed from the clock's interrupt,
     * with interrupts off and the console held - some seventy lines, which is
     * a stall of its own if it comes every five seconds (M-169). Every
     * starvation is still counted. */
    {
        static uint64_t printed_at;

        if (printed_at != 0u && now - printed_at < 60u * VIBEOS_HW_TIMER_HZ) {
            return;
        }
        printed_at = now;
    }
    vibeos_x86_64_serial_lock();
    vibeos_x86_64_serial_puts("[SCHED] STARVED slot=0x");
    vibeos_x86_64_serial_print_hex((uint64_t)victim);
    vibeos_x86_64_serial_puts(" pid=0x");
    vibeos_x86_64_serial_print_hex(hw_task_pid_of(&g_tasks[victim]));
    vibeos_x86_64_serial_puts(" ready_ticks=0x");
    vibeos_x86_64_serial_print_hex(now - ready_since[victim]);
    vibeos_x86_64_serial_puts("\n");
    for (i = 0; i < g_cpu_online_count && i < VIBEOS_HW_MAX_CPUS; i++) {
        vibeos_x86_64_serial_puts("[SCHED] STARVED cpu=0x");
        vibeos_x86_64_serial_print_hex(i);
        vibeos_x86_64_serial_puts(" current=0x");
        vibeos_x86_64_serial_print_hex((uint64_t)(int64_t)g_cpus[i].current_task);
        vibeos_x86_64_serial_puts(" slice_left=0x");
        vibeos_x86_64_serial_print_hex(g_cpus[i].slice_left);
        vibeos_x86_64_serial_puts("\n");
    }
    for (i = 0; i < (uint32_t)VIBEOS_HW_MAX_TASKS; i++) {
        vibeos_task_state_t st = vibeos_task_state(i);

        if (st == VIBEOS_TASK_FREE) {
            continue;
        }
        vibeos_x86_64_serial_puts("[SCHED] STARVED task=0x");
        vibeos_x86_64_serial_print_hex(i);
        vibeos_x86_64_serial_puts(" pid=0x");
        vibeos_x86_64_serial_print_hex(hw_task_pid_of(&g_tasks[i]));
        vibeos_x86_64_serial_puts(" state=");
        vibeos_x86_64_serial_puts(vibeos_task_state_name(st));
        vibeos_x86_64_serial_puts(" on_cpu=0x");
        vibeos_x86_64_serial_print_hex(g_tasks[i].on_cpu);
        vibeos_x86_64_serial_puts(" sleeping=0x");
        vibeos_x86_64_serial_print_hex(g_tasks[i].id.sleeping);
        vibeos_x86_64_serial_puts(" idle=0x");
        vibeos_x86_64_serial_print_hex(g_tasks[i].id.is_idle);
        vibeos_x86_64_serial_puts(" cls=0x");
        vibeos_x86_64_serial_print_hex((uint64_t)vibeos_sched_policy_class(i));
        vibeos_x86_64_serial_puts(" aff=0x");
        vibeos_x86_64_serial_print_hex(vibeos_sched_policy_affinity(i));
        vibeos_x86_64_serial_puts(" vrt=0x");
        vibeos_x86_64_serial_print_hex(vibeos_sched_policy_vruntime(i));
        vibeos_x86_64_serial_puts(" mntlock=0x");
        vibeos_x86_64_serial_print_hex((uint64_t)hw_task_holds_mount_lock((int)i));
        vibeos_x86_64_serial_puts("\n");
    }
    vibeos_x86_64_serial_unlock();
}


/* Whether a task is asleep in a wait (ks_block_point): the scheduler ends its
 * slice and rejoins it as a waiter (WO-116). */
int hw_task_asleep(int slot) {
    return slot >= 0 && slot < VIBEOS_HW_MAX_TASKS && g_tasks[slot].id.sleeping;
}

/* A kernel task's own wait says so, as ks_block_point does for a system call's
 * (userland.c's wait for the user tasks). */
void hw_task_set_asleep(int slot, int asleep) {
    if (slot >= 0 && slot < VIBEOS_HW_MAX_TASKS) {
        g_tasks[slot].id.sleeping = asleep ? 1 : 0;
    }
}
