/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Loading a PE program: the NT personality's half of hw_proc_create
 * (docs/abi/windows.md W1).
 *
 * What the kernel does for a Windows program is what Windows' kernel does: map
 * the executable and ntdll, build the PEB and the first thread's TEB, and start
 * that thread in ntdll. Linking the program against its DLLs is ntdll's work,
 * in user mode (user/win/ntdll/start.c).
 *
 * Both images are placed by the same page-at-a-time mapper ELF images go
 * through - the PE parser describes them in its segment form. Where its header
 * asks, if that is inside the window it is allowed; otherwise, since W2,
 * somewhere it can be, with its base relocations applied as each page is
 * filled (vibeos_pe_relocate_page). An image that cannot move - relocations
 * stripped - is still refused by name. */

#include "vibeos/pe.h"
#include "vibeos/abi_nt.h"
#include "vibeos/nt_layout.h"
#include "vibeos/umem.h"
#include "vibeos/exec_stats.h"
#include "arch_hw_internal.h"
#include "vibeos/file.h"

/* The base-relocation directory of the image being mapped, read whole, one
 * for each lane an exec may be in (hw_exec_enter). Wine's test programs
 * carry five kilobytes; a DLL that needs more is refused by name rather than
 * half relocated. */
#define HW_PE_RELOC_MAX 65536u
static uint8_t g_pe_relocs[VIBEOS_EXEC_LANES][HW_PE_RELOC_MAX];   /* quota: none - one a lane */

/* The mapper's two questions about a moved image, answered by the PE parser. */
static int hw_pe_page_has(const hw_reloc_t *r, uint64_t va) {
    return vibeos_pe_page_relocated((const vibeos_pe_image_t *)r->image, r->relocs, r->len, va);
}

static int hw_pe_fix_page(const hw_reloc_t *r, vibeos_elf_read_fn read, void *rctx, uint64_t va,
                          uint8_t *page) {
    return vibeos_pe_relocate_page((const vibeos_pe_image_t *)r->image, r->relocs, r->len, read, rctx, va,
                            page);
}
/* The two images' descriptions, for the same reason, one pair a lane.
 * They were locals - 1,368 bytes each - and in the gcc Debug build they took
 * the exec of a Windows program past the base of its eight-kilobyte kernel
 * stack (hw_kstack_check names it now). */
static vibeos_pe_image_t g_pe_exe[VIBEOS_EXEC_LANES], g_pe_dll[VIBEOS_EXEC_LANES];   /* quota: none - one a lane */

/* What a moved image's pages need when they are faulted in rather than filled
 * at exec: the image placed where it was put, and its relocation directory.
 *
 * Every Windows program is moved - the user window starts at 0x8000000000 and
 * a PE32+ asks for 0x140000000 - and filling all of it at exec cost
 * FinalCommander 3.6 s for 5,800 pages, most never touched (profiled
 * 2026-12-05, .boot-evidence/profile-fcmd-corpus). So the pages are left to
 * the fault like an ELF's, and the fault needs this.
 *
 * A cache keyed by file and placement, not a field of the address space: the
 * page's contents are a function of those two alone, so a fork, an exec or a
 * teardown has nothing here to carry, copy or free - the three writers a new
 * per-process field would need (CLAUDE.md, "the third field"). A record that
 * has been evicted is rebuilt from the file, through the cache, exactly as
 * exec built it. Its own lock: the fault reads the disk while building, so it
 * builds outside the lock in a slot it has claimed. */
#define HW_PE_REC_SLOTS 8u   /* a program, ntdll and the DLLs it maps */
typedef struct {
    uint32_t tag;            /* hw_file_id_tag of the file; 0 = empty   */
    uint64_t base;           /* where the image was put                 */
    uint64_t file_len;
    uint32_t refs;           /* faults using it now                     */
    uint32_t ready;          /* 0 while its builder fills it. Published outside the lock, so every access is atomic (#238) */
    uint64_t used;
    vibeos_pe_image_t pe;
    uint32_t len;
    uint8_t relocs[HW_PE_RELOC_MAX];
} hw_pe_rec_t;
/* quota: none - a cache of parsed images; a slot is reused when no fault is in it. */
static hw_pe_rec_t g_pe_rec[HW_PE_REC_SLOTS];
static hw_lock_t g_pe_rec_lock;
static uint64_t g_pe_rec_clock;

/* A slot for (tag, base): the one already holding it, else the least recently
 * used nobody is using, emptied. Under g_pe_rec_lock. */
static hw_pe_rec_t *hw_pe_rec_slot(uint32_t tag, uint64_t base, int *found) {
    hw_pe_rec_t *victim = 0;
    uint32_t i;

    *found = 0;
    for (i = 0; i < HW_PE_REC_SLOTS; i++) {
        hw_pe_rec_t *r = &g_pe_rec[i];

        if (r->tag == tag && r->base == base) {
            *found = 1;
            return r;
        }
        if (r->refs != 0u) {
            continue;
        }
        /* An empty slot first, then the least recently used. */
        if (!victim || (victim->tag != 0u && (r->tag == 0u || r->used < victim->used))) {
            victim = r;
        }
    }
    if (victim) {
        victim->tag = 0;
        __atomic_store_n(&victim->ready, 0u, __ATOMIC_RELAXED);
    }
    return victim;
}

/* Exec's record, published for the faults to come. 0, or -1 when every slot is
 * in use - the caller then fills the image at exec as it always did. */
static int hw_pe_rec_publish(uint32_t file_id, uint64_t file_len, const vibeos_pe_image_t *pe,
                             const uint8_t *relocs, uint32_t len) {
    uint32_t tag = hw_file_id_tag(file_id);
    hw_pe_rec_t *r;
    int found;

    if (tag == 0u || len > HW_PE_RELOC_MAX) {
        return -1;
    }
    hw_spin_lock_named(&g_pe_rec_lock, __func__);
    r = hw_pe_rec_slot(tag, pe->image_base, &found);
    if (r && found && __atomic_load_n(&r->ready, __ATOMIC_ACQUIRE) && r->refs == 0u) {
        /* The same file at the same place: what it holds is what exec read,
         * unless the file was replaced - and then the tag would differ. */
        r->used = ++g_pe_rec_clock;
        hw_spin_unlock(&g_pe_rec_lock);
        return 0;
    }
    if (!r || (found && r->refs != 0u)) {
        hw_spin_unlock(&g_pe_rec_lock);
        return found ? 0 : -1;   /* being used, so it is there */
    }
    r->pe = *pe;
    r->len = len;
    __builtin_memcpy(r->relocs, relocs, len);
    r->file_len = file_len;
    r->base = pe->image_base;
    r->used = ++g_pe_rec_clock;
    r->tag = tag;
    __atomic_store_n(&r->ready, 1u, __ATOMIC_RELEASE);
    hw_spin_unlock(&g_pe_rec_lock);
    return 0;
}

/* Build a record again from the file, for a fault that found it evicted: the
 * headers out of the cache, placed at `base`, the directory read and checked
 * as exec checked it. Outside the lock, in a slot claimed with ready = 0. */
static int hw_pe_rec_build(hw_pe_rec_t *r, uint32_t tag, uint64_t base) {
    uint32_t id = hw_file_id_untag(tag);
    hw_elf_cache_reader_t cr;
    uint8_t *hdr;
    uint64_t ext;
    uint32_t size;
    int ok = 0;

    if (id == 0u) {
        return -1;
    }
    cr.file_id = id;
    cr.file_len = g_cached_files[id - 1u].node.size;
    cr.tag = tag;
    hdr = (uint8_t *)hw_alloc_page();
    if (!hdr) {
        return -1;
    }
    /* Placed where exec placed it, which exec checked against the windows a
     * program and a DLL may use; that `base` came from the region exec made.
     * The DLLs ntdll maps later are placed by it, not by exec's windows, so
     * no window is asked again here (the first version asked the program's
     * and refused every DLL - and the program itself, ERANGE). */
    if (hw_elf_read_cached(&cr, 0, cr.file_len < 4096u ? (uint32_t)cr.file_len : 4096u, hdr) == 0 &&
        (ext = vibeos_pe_header_extent(hdr, 4096u)) != 0u && ext <= 4096u &&
        vibeos_pe_parse_at(hdr, 4096u, cr.file_len, base, base, 0xFFFFFFFFFFFFF000ull, &r->pe) ==
            VIBEOS_PE_OK &&
        (size = r->pe.dir_size[VIBEOS_PE_DIR_BASERELOC]) <= HW_PE_RELOC_MAX) {
        if (vibeos_pe_read_image(&r->pe, hw_elf_read_cached, &cr,
                                 r->pe.image_base + r->pe.dir_rva[VIBEOS_PE_DIR_BASERELOC],
                                 r->relocs, size) == 0 &&
            vibeos_pe_check_relocs(&r->pe, r->relocs, size) == VIBEOS_PE_OK) {
            r->len = size;
            r->file_len = cr.file_len;
            ok = 1;
        }
    }
    hw_page_put((uint64_t)(uintptr_t)hdr);
    if (ok) {
        vibeos_exec_stats()->pe_rec_rebuilt++;
    }
    return ok ? 0 : -1;
}

int hw_pe_fill_page(uint32_t tag, uint64_t base, uint64_t page_va, uint8_t *page) {
    hw_pe_rec_t *r;
    hw_elf_cache_reader_t cr;
    int found, rc;

    hw_spin_lock_named(&g_pe_rec_lock, __func__);
    r = hw_pe_rec_slot(tag, base, &found);
    if (!r) {
        hw_spin_unlock(&g_pe_rec_lock);
        return 1;   /* every slot in use by other faults: fault again */
    }
    if (found && !__atomic_load_n(&r->ready, __ATOMIC_ACQUIRE)) {   /* #238: pairs with the builder's release */
        hw_spin_unlock(&g_pe_rec_lock);
        return 1;   /* somebody is building it */
    }
    r->refs++;
    r->used = ++g_pe_rec_clock;
    if (!found) {
        r->tag = tag;
        r->base = base;
        __atomic_store_n(&r->ready, 0u, __ATOMIC_RELAXED);
    }
    hw_spin_unlock(&g_pe_rec_lock);

    if (!found && hw_pe_rec_build(r, tag, base) != 0) {
        hw_spin_lock_named(&g_pe_rec_lock, __func__);
        r->tag = 0;
        r->refs--;
        hw_spin_unlock(&g_pe_rec_lock);
        return -1;
    }
    if (!found) {
        __atomic_store_n(&r->ready, 1u, __ATOMIC_RELEASE);
    }
    cr.file_id = hw_file_id_untag(tag);
    cr.file_len = r->file_len;
    cr.tag = tag;   /* every page of the fill checked again (#236) */
    if (cr.file_id == 0u) {
        hw_spin_lock_named(&g_pe_rec_lock, __func__);
        r->refs--;
        hw_spin_unlock(&g_pe_rec_lock);
        return -1;
    }
    /* A page whose bytes could not be read is not filled (#237): it used to
     * be zeros, relocated and mapped as the program's. */
    rc = vibeos_elf_fill_page_via(&r->pe.layout, hw_elf_read_cached, &cr, page_va, page) != 0 ||
         vibeos_pe_relocate_page(&r->pe, r->relocs, r->len, hw_elf_read_cached, &cr, page_va,
                                 page) != 0 ? -1 : 0;
    hw_spin_lock_named(&g_pe_rec_lock, __func__);
    r->refs--;
    hw_spin_unlock(&g_pe_rec_lock);
    return rc;
}

/* Map one PE image from `buf` (its first `window` bytes staged) and the page
 * cache identity `id` for the rest: at its own base if that lies in [lo, hi),
 * else at `moved` (0: nowhere else) inside [moved, moved_hi). 0, or the
 * refusal's -1. */
static int hw_pe_map_one(vibeos_hw_aspace_t *as, hw_procstate_t *ps, const unsigned char *buf,
                         uint64_t window, uint64_t len, uint32_t id, uint64_t lo, uint64_t hi,
                         uint64_t moved, uint64_t moved_hi,
                         int want_dll, const char *path, vibeos_pe_image_t *pe,
                         uint8_t *relocs) {
    int rc = vibeos_pe_parse(buf, window, len, lo, hi, pe);
    hw_reloc_t reloc;

    if (rc == VIBEOS_PE_ERANGE && moved != 0u) {
        rc = vibeos_pe_parse_at(buf, window, len, moved, moved, moved_hi, pe);
    }
    if (rc == VIBEOS_PE_ERANGE) {
        return hw_exec_refuse(VIBEOS_EXEC_BAD_WINDOW, path, "pe_cannot_be_placed");
    }
    if (rc != VIBEOS_PE_OK) {
        return hw_exec_refuse(VIBEOS_EXEC_BAD_HEADER, path,
                              rc == VIBEOS_PE_ETOOMANY ? "pe_too_many_sections" : "pe_parse");
    }
    if (!!(pe->characteristics & VIBEOS_PE_FILE_DLL) != want_dll || pe->entry == 0u) {
        return hw_exec_refuse(VIBEOS_EXEC_BAD_HEADER, path,
                              want_dll ? "pe_not_a_dll" : "pe_not_a_program");
    }
    /* Without a cache identity the mapper fills every page from the staged
     * bytes, so a file longer than the window would be filled from whatever
     * lies past it. */
    if (id == 0u && len > window) {
        return hw_exec_refuse(VIBEOS_EXEC_NO_STAGING, path, "pe_past_window");
    }
    reloc.moved = pe->delta != 0;
    reloc.page_has = hw_pe_page_has;
    reloc.fix_page = hw_pe_fix_page;
    reloc.image = pe;
    reloc.relocs = relocs;
    reloc.len = 0;
    reloc.lazy = 0;
    reloc.image_base = pe->image_base;
    if (pe->delta != 0) {
        /* The directory, out of the image as the file supplies it - through
         * the cache, or the staged bytes - then checked once, so the per-page
         * work trusts it. */
        hw_elf_cache_reader_t cr;
        uint32_t size = pe->dir_size[VIBEOS_PE_DIR_BASERELOC];
        uint64_t at = pe->image_base + pe->dir_rva[VIBEOS_PE_DIR_BASERELOC];

        if (size > HW_PE_RELOC_MAX) {
            return hw_exec_refuse(VIBEOS_EXEC_NO_STAGING, path, "pe_relocs_too_large");
        }
        cr.file_id = id;
        cr.file_len = len;
        cr.tag = 0;
        if ((id != 0u ? vibeos_pe_read_image(pe, hw_elf_read_cached, &cr, at, relocs, size)
                      : vibeos_pe_read_image_mem(pe, buf, len, at, relocs, size)) != 0) {
            return hw_exec_refuse(VIBEOS_EXEC_BAD_HEADER, path, "pe_relocs_unreadable");
        }
        if (vibeos_pe_check_relocs(pe, relocs, size) != VIBEOS_PE_OK) {
            return hw_exec_refuse(VIBEOS_EXEC_BAD_HEADER, path, "pe_relocs");
        }
        reloc.len = size;
        /* Left to the fault when the file has an identity the fault can read
         * it through, and the record is published for it. */
        reloc.lazy = id != 0u && hw_pe_rec_publish(id, len, pe, relocs, size) == 0;
    }
    if (hw_map_elf_image(as, &ps->mm->vmas, &pe->layout, buf, id, len, &reloc) != 0) {
        return hw_exec_refuse(VIBEOS_EXEC_NO_MEMORY, path, "pe_map");
    }
    /* One allocation, as Windows has it: VirtualQuery names the image from any
     * page of it, and NtUnmapViewOfSection finds all of it. */
    vibeos_vma_own(&ps->mm->vmas, pe->image_base, pe->layout.image_span, pe->image_base,
                   VIBEOS_NT_PAGE_EXECUTE_WRITECOPY | VIBEOS_NT_ALLOC_IMAGE);
    return 0;
}

int hw_pe_map_images(hw_proc_t *p, hw_procstate_t *ps, const unsigned char *hdr,
                     uint64_t len, uint64_t staged, const char *path, uint32_t file_id,
                     uint64_t *exe_base, int lane) {
    vibeos_pe_image_t *exe = &g_pe_exe[lane], *dll = &g_pe_dll[lane];
    hw_exec_lane_t *x = &g_exec_lanes[lane];
    uint8_t *relocs = g_pe_relocs[lane];
    uint32_t dll_id = 0;
    long n;

    /* As the ELF path does, before anything is mapped: the struct arrives
     * holding the previous program's regions. */
    vibeos_vma_list_reset(&ps->mm->vmas);
    if (hw_pe_map_one(&p->as, ps, hdr, len < staged ? len : staged, len, file_id,
                      VIBEOS_HW_USER_BASE, VIBEOS_HW_PE_EXE_END,
                      VIBEOS_HW_PE_EXE_MOVED, VIBEOS_HW_PE_DLL_BASE, 0, path, exe,
                      relocs) != 0) {
        return -1;
    }
    /* Our ntdll, through the lane's window for an interpreter. */
    n = hw_read_file_cached(VIBEOS_HW_NTDLL_PATH, x->interp_elf, (uint32_t)sizeof(x->interp_elf), &dll_id);
    if (n <= 0) {
        return hw_exec_refuse(VIBEOS_EXEC_NO_INTERP, VIBEOS_HW_NTDLL_PATH, "read");
    }
    if (hw_pe_map_one(&p->as, ps, x->interp_elf,
                      (uint64_t)n < (uint32_t)sizeof(x->interp_elf) ? (uint64_t)n : (uint32_t)sizeof(x->interp_elf),
                      (uint64_t)n, dll_id, VIBEOS_HW_PE_DLL_BASE, VIBEOS_HW_NT_BLOCK,
                      0u, 0u, 1, VIBEOS_HW_NTDLL_PATH, dll, relocs) != 0) {
        return -1;
    }
    /* The first thread starts in ntdll, which links the program and calls its
     * entry; the program's own entry is in its headers, where ntdll reads it. */
    p->entry = dll->entry;
    p->abi = vibeos_abi_nt();
    *exe_base = exe->image_base;

    vibeos_x86_64_serial_lock();
    vibeos_x86_64_serial_puts("[EXEC] NT program ");
    vibeos_x86_64_serial_puts_name(path && path[0] ? path : "-");
    vibeos_x86_64_serial_puts(" at 0x");
    vibeos_x86_64_serial_print_hex(exe->image_base);
    if (exe->delta != 0) {
        vibeos_x86_64_serial_puts(" moved from 0x");
        vibeos_x86_64_serial_print_hex(exe->preferred_base);
    }
    vibeos_x86_64_serial_puts(" ntdll at 0x");
    vibeos_x86_64_serial_print_hex(dll->image_base);
    vibeos_x86_64_serial_puts("\n");
    vibeos_x86_64_serial_unlock();
    return 0;
}

/* The first thread's stack as every other's is (nt_mm_alloc_stack): committed
 * from `limit` up, a guard page below, and the rest of what it may grow into
 * reserved, one allocation. As the region exec makes of it, every address in
 * it was the stack's to take, and IsBadReadPtr said so (WO-077). */
static int hw_pe_first_stack(vibeos_vma_list_t *l, uint64_t limit) {
    const uint64_t lo = VIBEOS_HW_USER_STACK_FLOOR, hi = VIBEOS_HW_USER_STACK_TOP;
    const vibeos_prot_t rw = (vibeos_prot_t)(VIBEOS_PROT_READ | VIBEOS_PROT_WRITE | VIBEOS_PROT_USER);
    const uint32_t what = VIBEOS_VMA_CHANGE_PROT | VIBEOS_VMA_CHANGE_STATE;

    return vibeos_vma_change_alloc(l, lo, hi - lo, what | VIBEOS_VMA_CHANGE_ALLOC, VIBEOS_PROT_NONE, 0u,
                                   VIBEOS_VMA_RESERVED, lo, VIBEOS_NT_PAGE_READWRITE) != 0 ||
           vibeos_vma_change(l, limit, hi - limit, what, rw, VIBEOS_NT_PAGE_READWRITE, VIBEOS_VMA_DEMAND) != 0 ||
           vibeos_vma_change(l, limit - 4096u, 4096u, what, VIBEOS_PROT_NONE,
                             VIBEOS_NT_PAGE_READWRITE | VIBEOS_NT_PAGE_GUARD, VIBEOS_VMA_DEMAND) != 0;
}

int hw_pe_start_blocks(hw_proc_t *p, hw_procstate_t *ps, uint64_t exe_base,
                       const char *const *argv, const char *const *envp, const char *path) {
    uint8_t *pages[VIBEOS_NT_BLOCK_PAGES];
    vibeos_nt_start_t s;
    int cur = hw_current_task();
    uint32_t i, k, mask, count;

    _Static_assert(VIBEOS_HW_NT_BLOCK + VIBEOS_NT_BLOCK_PAGES * 4096ull <= VIBEOS_HW_USER_MMAP_BASE,
                   "the blocks end before the mapping area");
    for (i = 0; i < (uint32_t)sizeof(s); i++) {
        ((uint8_t *)(void *)&s)[i] = 0;
    }
    s.image_path = path;
    s.argv = argv;
    s.envp = envp;
    count = vibeos_nt_block_pages(&s);
    if (count == 0u) {
        return hw_exec_refuse(VIBEOS_EXEC_ARGS_TOO_LARGE, path, "nt_parameters");
    }
    for (i = 0; i < count; i++) {
        uint8_t *page = (uint8_t *)hw_alloc_page();

        if (!page) {
            return hw_exec_refuse(VIBEOS_EXEC_NO_MEMORY, path, "nt_blocks");
        }
        for (k = 0; k < 4096u; k++) {
            page[k] = 0;
        }
        if (hw_map_page(&p->as, VIBEOS_HW_NT_BLOCK + (uint64_t)i * 4096ull,
                        (uint64_t)(uintptr_t)page,
                        PTE_PRESENT | PTE_WRITE | PTE_USER | PTE_NX) != 0) {
            hw_page_put((uint64_t)(uintptr_t)page);
            return hw_exec_refuse(VIBEOS_EXEC_NO_MEMORY, path, "nt_blocks_map");
        }
        hw_page_put((uint64_t)(uintptr_t)page);   /* the mapping owns it now */
        pages[i] = page;   /* still reachable through the identity map */
    }
    /* One region for them all, as the stack has one: munmap, mprotect and fork
     * decide by regions. */
    if (vibeos_vma_insert(&ps->mm->vmas, VIBEOS_HW_NT_BLOCK,
                          (uint64_t)count * 4096ull,
                          (vibeos_prot_t)(VIBEOS_PROT_READ | VIBEOS_PROT_WRITE |
                                          VIBEOS_PROT_USER),
                          VIBEOS_BACKING_ANON, 0, 0) != 0) {
        return hw_exec_refuse(VIBEOS_EXEC_NO_MEMORY, path, "nt_blocks_region");
    }

    mask = ks_cpus_online_mask();
    for (i = 0; i < 32u; i++) {
        s.processors += (mask >> i) & 1u;
    }
    s.image_base = exe_base;
    s.stack_base = VIBEOS_HW_USER_STACK_TOP;
    s.stack_limit = VIBEOS_HW_USER_STACK_TOP - VIBEOS_HW_USER_STACK_PAGES * 4096ull;
    s.stack_low = VIBEOS_HW_USER_STACK_FLOOR;
    if (hw_pe_first_stack(&ps->mm->vmas, s.stack_limit) != 0) {
        return hw_exec_refuse(VIBEOS_EXEC_NO_MEMORY, path, "nt_stack");
    }
    /* exec keeps the task's identity: these are the ids the program has. */
    s.pid = cur >= 0 ? g_tasks[cur].id.tgid : 0u;
    s.tid = cur >= 0 ? g_tasks[cur].id.pid : 0u;
    /* The standard handles name descriptors 0, 1 and 2 (W1's handles are
     * descriptors; kernel/abi/nt/nt_internal.h). */
    s.std_handle[0] = 4u;
    s.std_handle[1] = 8u;
    s.std_handle[2] = 12u;
    if (vibeos_nt_build_blocks(pages, count, VIBEOS_HW_NT_BLOCK, &s) != 0) {
        return hw_exec_refuse(VIBEOS_EXEC_ARGS_TOO_LARGE, path, "nt_parameters");
    }
    p->start_arg = VIBEOS_HW_NT_BLOCK + VIBEOS_NT_BLOCK_PEB;
    p->gs_base = VIBEOS_HW_NT_BLOCK + VIBEOS_NT_BLOCK_TEB;
    /* Entered as a function is: the return address at rsp (zero - there is
     * nothing to return to) and rsp eight past a sixteen-byte boundary, with the
     * thirty-two bytes above it the callee's to spill its arguments into, as
     * Windows' convention has every call. */
    p->user_sp = VIBEOS_HW_USER_STACK_TOP - 0x38u;
    return 0;
}

/* ---- an image mapped into a running process (NtMapViewOfSection, W2) ----------------
 *
 * The same placing and relocating as exec's, into the caller's address space
 * or one it holds, with buffers of its own: exec's are its lane's, which a
 * system call of another personality does not hold. A preemptible lock, since
 * reading an image goes to the disk. */

#define HW_NTMAP_WINDOW 65536u
static vibeos_lock_t g_ntmap_lock;
static uint8_t *g_ntmap_hdr;
static uint8_t g_ntmap_relocs[HW_PE_RELOC_MAX];
static vibeos_pe_image_t g_ntmap_pe;   /* off the stack, as exec's are */

/* Is [base, base + len) clear of every region the process has? The list is
 * sorted and never overlaps, so one pass answers. */
static int hw_range_free(const vibeos_vma_list_t *l, uint64_t base, uint64_t len) {
    const vibeos_vma_t *v;

    for (v = l->head; v; v = v->next) {
        if (v->base < base + len && base < v->base + v->len) {
            return 0;
        }
    }
    return 1;
}

/* The image's headers into the staging buffer: its length, and its cache
 * identity in *id; or a negated errno. Under g_ntmap_lock. */
/* The image a description holds, by its node (M-106): whatever its path names
 * now, these are the bytes of the file that was opened. */
static long hw_ntmap_read(const vibeos_file_t *f, uint32_t *id) {
    char path[VIBEOS_FILE_PATH];
    vibeos_fs_node_t node;
    long n;

    if (!g_ntmap_hdr) {
        g_ntmap_hdr = (uint8_t *)hw_alloc_pages_contig(HW_NTMAP_WINDOW / 4096u);
        if (!g_ntmap_hdr) {
            return -VIBEOS_ENOMEM;
        }
    }
    if (vibeos_file_node(f, &node) != 0) {
        return -VIBEOS_ENOENT;
    }
    (void)vibeos_file_path_copy(f, path);
    n = hw_read_file_node(f->mnt, path, &node, g_ntmap_hdr, HW_NTMAP_WINDOW, id);
    return n > 0 ? n : -VIBEOS_ENOENT;
}

int hw_pe_probe(const vibeos_file_t *f, uint64_t *image_size) {
    vibeos_pe_image_t *pe = &g_ntmap_pe;
    uint32_t id = 0;
    long n;
    int rc = 0;

    ks_lock_preemptible(&g_ntmap_lock);
    n = hw_ntmap_read(f, &id);
    if (n < 0) {
        rc = (int)n;
    } else if (n < 2 || g_ntmap_hdr[0] != 'M' || g_ntmap_hdr[1] != 'Z') {
        rc = -VIBEOS_ENODATA;
    } else if (vibeos_pe_parse(g_ntmap_hdr, (uint64_t)n < HW_NTMAP_WINDOW ? (uint64_t)n
                                                                         : HW_NTMAP_WINDOW,
                               (uint64_t)n, 0, ~0ull, pe) != VIBEOS_PE_OK) {
        rc = -VIBEOS_ENOEXEC;
    } else {
        *image_size = pe->layout.image_span;
    }
    ks_unlock_preemptible(&g_ntmap_lock);
    return rc;
}

/* Where an image of `span` bytes goes, when nobody named a place: where it
 * asks, if that is inside the DLLs' window, within [lo, hi] and free; otherwise
 * the lowest free place there, at the 64 KiB granularity Windows allocates at;
 * or below four gigabytes, when `hi` is. 0: nowhere. Under the mm lock. */
static uint64_t hw_pe_place(hw_procstate_t *ps, uint64_t preferred, uint64_t span, uint64_t lo, uint64_t hi) {
    uint64_t b = lo > VIBEOS_HW_PE_DLL_BASE ? (lo + 0xFFFFu) & ~0xFFFFull : VIBEOS_HW_PE_DLL_BASE;

    if (hi < VIBEOS_HW_PE_DLL_BASE) {
        return hi < VIBEOS_HW_USER_BASE ? vibeos_umem_place_in(ps, (span + 0xFFFu) & ~0xFFFull, 0x10000u, lo, hi) : 0u;
    }
    if (preferred >= VIBEOS_HW_PE_DLL_BASE && preferred + span <= VIBEOS_HW_NT_BLOCK && preferred >= lo &&
        preferred + span - 1u <= hi && hw_range_free(&ps->mm->vmas, preferred, span)) {
        return preferred;
    }
    for (; b + span <= VIBEOS_HW_NT_BLOCK && b + span - 1u <= hi; b += 0x10000u) {
        if (hw_range_free(&ps->mm->vmas, b, span)) {
            return b;
        }
    }
    return 0u;
}

int hw_map_pe_image(vibeos_vmspace_t *v, hw_procstate_t *ps, const vibeos_file_t *f, uint64_t want,
                    uint64_t lo, uint64_t hi, uint64_t *base, uint64_t *size) {
    const int me = hw_current_task();
    vibeos_hw_aspace_t as = { v->root };
    vibeos_pe_image_t *pe = &g_ntmap_pe;
    uint32_t id = 0;
    char path[VIBEOS_FILE_PATH];
    uint64_t window, place, span, image_base;
    int64_t delta;
    long n;
    int rc;

    if (!ps) {
        return -VIBEOS_EINVAL;
    }
    ks_lock_preemptible(&g_ntmap_lock);
    n = hw_ntmap_read(f, &id);
    if (n < 0) {
        ks_unlock_preemptible(&g_ntmap_lock);
        return (int)n;
    }
    window = (uint64_t)n < HW_NTMAP_WINDOW ? (uint64_t)n : HW_NTMAP_WINDOW;
    if (vibeos_pe_parse(g_ntmap_hdr, window, (uint64_t)n, 0, ~0ull, pe) != VIBEOS_PE_OK) {
        ks_unlock_preemptible(&g_ntmap_lock);
        return -VIBEOS_ENOEXEC;
    }
    /* Another process's lock is waited for as its other callers wait: until a
     * signal (nt_mm_lock). */
    if (me >= 0 && g_tasks[me].ps == ps) {
        ks_mm_lock(ps);
    } else if (ks_mm_lock_other(ps) != 0) {
        ks_unlock_preemptible(&g_ntmap_lock);
        return -VIBEOS_EINTR;
    }
    span = pe->layout.image_span;
    rc = 0;
    if (want != 0u) {
        place = want;
        rc = hw_range_free(&ps->mm->vmas, want, span) ? 0 : -VIBEOS_EEXIST;
    } else {
        place = hw_pe_place(ps, pe->preferred_base, span, lo, hi);
        rc = place != 0u ? 0 : -VIBEOS_ENOMEM;
    }
    /* In the low window the kernel's own mapping gives way first. */
    if (rc == 0 && vibeos_vmspace_open_low(v, place, (place + span + 0xFFFu) & ~0xFFFull) != 0) {
        rc = -VIBEOS_ENOMEM;
    }
    if (rc != 0) {
        ks_mm_unlock(ps);
        ks_unlock_preemptible(&g_ntmap_lock);
        return rc;
    }
    (void)vibeos_file_path_copy(f, path);
    rc = hw_pe_map_one(&as, ps, g_ntmap_hdr, window, (uint64_t)n, id,
                       place, place + span, place, place + span,
                       (pe->characteristics & VIBEOS_PE_FILE_DLL) ? 1 : 0, path, pe,
                       g_ntmap_relocs);
    /* Read out before the lock goes: the next caller reuses the description. */
    image_base = pe->image_base;
    span = pe->layout.image_span;
    delta = pe->delta;
    if (rc != 0) {
        /* The sections mapped before the one that failed: the place was free,
         * so all of it is this image's. */
        (void)vibeos_umem_unmap_vm(v, ps, place, (place + pe->layout.image_span + 0xFFFu) & ~0xFFFull);
    }
    ks_mm_unlock(ps);
    ks_unlock_preemptible(&g_ntmap_lock);
    if (rc != 0) {
        return -VIBEOS_ENOEXEC;
    }
    *base = image_base;
    *size = span;
    return delta != 0 ? 1 : 0;
}
