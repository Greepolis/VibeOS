/* SPDX-License-Identifier: GPL-3.0-or-later */
/* NT personality: sections (docs/abi/windows.md W2, W3 step 5).
 *
 * How a Windows loader brings a DLL in: NtOpenFile the file, NtCreateSection
 * with SEC_IMAGE over it, NtMapViewOfSection into the process. The mapping is
 * the kernel's, placing and relocation included, and it is the same placing and
 * relocation exec gives a program (kernel/arch/x86_64/pe_load.c).
 *
 * A data section (W3) is memory that views of it share. One of memory alone -
 * no file, "backed by the paging file" - is a file on /tmp that nothing names,
 * as a SysV segment is, and its views map that file's own pages, so a store
 * through one view is in every other. One of a file maps the file's bytes:
 * NtOpenFile opens for reading alone until W4, so such a view is the process's
 * own copy, read-only or copy-on-write - the two a read-only file allows - and
 * a later change to the file does not show through it, which is the gap.
 *
 * A view is a region of an allocation based at the view, so
 * NtQueryVirtualMemory reports it, NtProtectVirtualMemory changes it, and
 * NtUnmapViewOfSection finds all of it from its base. */

#include "nt_internal.h"
#include "vibeos/umem.h"

#define NT_SEC_FILE                  0x00800000u
#define NT_SEC_IMAGE                 0x01000000u
#define NT_SEC_RESERVE               0x04000000u
#define NT_SEC_COMMIT                0x08000000u
#define NT_SEC_NOCACHE               0x10000000u
#define NT_SEC_WRITECOMBINE          0x40000000u
#define NT_SECTION_QUERY             0x0001u
#define NT_SECTION_IMAGE_INFO_SIZE   64u   /* SECTION_IMAGE_INFORMATION */
#define NT_SECTION_MAP_WRITE         0x0002u
#define NT_SECTION_MAP_READ          0x0004u
#define NT_SECTION_MAP_EXECUTE       0x0008u
#define NT_SECTION_EXTEND_SIZE       0x0010u
#define NT_SECTION_ALL_ACCESS        0x000F001Fu
#define NT_STATUS_IMAGE_NOT_AT_BASE  0x40000003u
#define NT_STATUS_INVALID_IMAGE_FORMAT VIBEOS_STATUS_INVALID_IMAGE_FORMAT
#define NT_FILE_READ_DATA            0x0001u
#define NT_FILE_WRITE_DATA           0x0002u
#define NT_FILE_EXECUTE              0x0020u
#define NT_PAGE_ANY_EXECUTE          (VIBEOS_NT_PAGE_EXECUTE | VIBEOS_NT_PAGE_EXECUTE_READ | \
                                      VIBEOS_NT_PAGE_EXECUTE_READWRITE | VIBEOS_NT_PAGE_EXECUTE_WRITECOPY)

/* A section holds the file it was made from - a reference, so the file stays
 * while any handle to the section does - and goes with its last handle. */
static void section_release(vibeos_file_t *f) {
    nt_ob_t *o;
    vibeos_file_t *file = 0;

    nt_ob_lock();
    o = nt_ob_of(f);
    if (o) {
        file = o->u.sec.file;
        o->u.sec.file = 0;
    }
    nt_ob_unlock();
    if (file) {
        vibeos_file_put(file);   /* outside the lock: a last put may do work */
    }
    nt_ob_release(f);
}

static const nt_type_t g_section_type = {
    "Section",
    NT_SECTION_ALL_ACCESS,
    VIBEOS_READ_CONTROL | NT_SECTION_QUERY | NT_SECTION_MAP_READ,
    VIBEOS_READ_CONTROL | NT_SECTION_MAP_WRITE,
    VIBEOS_READ_CONTROL | NT_SECTION_MAP_EXECUTE,
    0,
    0,
    .valid_more = VIBEOS_SYNCHRONIZE,
};

const vibeos_file_ops_t g_nt_section_ops = {
    .name = "nt-section",
    .release = section_release,
    .nt_type = &g_section_type,
};

/* What a new section is made of. The section takes a reference of its own to
 * the file: whatever happens to the create after this, the caller's reference
 * is the caller's to give back. */
typedef struct {
    vibeos_file_t *file;
    uint64_t size;
    uint32_t data;        /* a data section, not an image             */
    uint32_t shared;      /* its views map the file's own pages       */
    uint32_t protect;     /* the section's page protection            */
    uint32_t attributes;  /* SEC_*, as NtQuerySection reports them    */
} section_ctx_t;

static void section_init(nt_ob_t *o, const void *ctx) {
    const section_ctx_t *c = (const section_ctx_t *)ctx;
    o->u.sec.file = c->file;
    vibeos_file_get(o->u.sec.file);
    o->u.sec.image_size = c->size;
    o->u.sec.data = c->data;
    o->u.sec.shared = c->shared;
    o->u.sec.protect = c->protect;
    o->u.sec.attributes = c->attributes;
}

/* What a view's protection may be, given the section's: never more than the
 * section allows - no store into a read-only section, no execution of one that
 * was not made executable - and copy-on-write only where a store could have
 * been allowed at all. And the handle's rights it needs. 0, or a status. */
static uint32_t view_allowed(uint32_t section, uint32_t view, uint32_t *need) {
    const uint32_t s = section & 0xFFu, v = view & 0xFFu;
    const int s_exec = (s & NT_PAGE_ANY_EXECUTE) != 0u;
    const int s_write = (s & (VIBEOS_NT_PAGE_READWRITE | VIBEOS_NT_PAGE_EXECUTE_READWRITE)) != 0u;
    /* Every protection but execute-only and no-access lets the section be
     * read. A read-only view of an execute-only section was granted, which
     * the section's own protection refuses (issue #149). */
    const int s_read = (s & ~(VIBEOS_NT_PAGE_EXECUTE | VIBEOS_NT_PAGE_NOACCESS)) != 0u;

    *need = NT_SECTION_MAP_READ;
    switch (v) {
    case VIBEOS_NT_PAGE_NOACCESS:
        return 0;
    case VIBEOS_NT_PAGE_READONLY:
        return s_read ? 0u : VIBEOS_STATUS_SECTION_PROTECTION;
    case VIBEOS_NT_PAGE_READWRITE:
        *need = NT_SECTION_MAP_WRITE;   /* alone: a handle that may only write maps this */
        return s_write ? 0u : VIBEOS_STATUS_SECTION_PROTECTION;
    case VIBEOS_NT_PAGE_WRITECOPY:
        /* The copies are the process's own, so reading is all it takes of the
         * section: refused of a read-only one until WO-019. */
        return s_read ? 0u : VIBEOS_STATUS_SECTION_PROTECTION;
    case VIBEOS_NT_PAGE_EXECUTE:
    case VIBEOS_NT_PAGE_EXECUTE_READ:
        *need |= NT_SECTION_MAP_EXECUTE;
        return s_exec ? 0u : VIBEOS_STATUS_SECTION_PROTECTION;
    case VIBEOS_NT_PAGE_EXECUTE_READWRITE:
        *need = NT_SECTION_MAP_EXECUTE | NT_SECTION_MAP_WRITE;
        return s_exec && s_write ? 0u : VIBEOS_STATUS_SECTION_PROTECTION;
    case VIBEOS_NT_PAGE_EXECUTE_WRITECOPY:
        *need |= NT_SECTION_MAP_EXECUTE;
        return s_exec && s_read ? 0u : VIBEOS_STATUS_SECTION_PROTECTION;
    default:
        return VIBEOS_STATUS_INVALID_PAGE_PROTECTION;
    }
}

/* A section's page protection: one base value, no modifiers but caching ones,
 * and not "no access" - a section nobody may read is nothing to map. */
static int section_prot_ok(uint32_t p) {
    const uint32_t base = p & 0xFFu;

    return base != 0u && (base & (base - 1u)) == 0u && base != VIBEOS_NT_PAGE_NOACCESS &&
           (p & ~(0xFFu | VIBEOS_NT_PAGE_NOCACHE | VIBEOS_NT_PAGE_WRITECOMBINE)) == 0u;
}

/* NtCreateSection for a data section: of memory alone, of the size asked for;
 * or of a file, of the file's size or the size asked for, which a read-only
 * file cannot be grown to. */
static long create_data_section(uint64_t out, uint32_t want, uint64_t oa, uint64_t max_size_u,
                                uint32_t protect, uint32_t attributes, uint64_t file_h) {
    section_ctx_t ctx;
    vibeos_file_stat_t st;
    uint64_t size = 0;
    uint32_t s, granted = 0;
    long r, err = 0;

    if (!section_prot_ok(protect)) {
        return NT_STATUS(VIBEOS_STATUS_INVALID_PAGE_PROTECTION);
    }
    if (max_size_u != 0u &&
        nt_copy_in(&size, max_size_u, sizeof(size)) != 0) {
        return NT_STATUS(VIBEOS_STATUS_ACCESS_VIOLATION);
    }
    if ((int64_t)size < 0) {
        return NT_STATUS(VIBEOS_STATUS_INVALID_PARAMETER);
    }
    ctx.data = 1u;
    ctx.protect = protect;
    ctx.attributes = attributes;
    if (file_h == 0u) {
        /* Memory alone: a size is required, and the file it lives in is as
         * long as the size in whole pages - the pages its views map. */
        if (size == 0u) {
            return NT_STATUS(VIBEOS_STATUS_INVALID_PARAMETER_4);
        }
        if (size > (1ull << 40)) {
            return NT_STATUS(VIBEOS_STATUS_SECTION_TOO_BIG);
        }
        ctx.file = vibeos_umem_hidden_file("/tmp/.ntsec-", &err);
        if (!ctx.file) {
            return NT_STATUS(nt_status_of_errno(err));
        }
        if (!ctx.file->ops->truncate ||
            ctx.file->ops->truncate(ctx.file, size = (size + 0xFFFull) & ~0xFFFull) != 0) {
            vibeos_file_put(ctx.file);
            return NT_STATUS(VIBEOS_STATUS_NO_MEMORY);
        }
        ctx.shared = 1u;
    } else {
        s = nt_handle_ref(file_h, 0, 0, &ctx.file, &granted);
        if (s != VIBEOS_STATUS_SUCCESS) {
            return NT_STATUS(s);
        }
        if (ctx.file->ops->nt_type || ctx.file->path[0] != '/') {
            vibeos_file_put(ctx.file);
            return NT_STATUS(VIBEOS_STATUS_OBJECT_TYPE_MISMATCH);   /* not a file */
        }
        /* The handle's rights bound the section's: a file it may not write
         * cannot be the store behind a writable section, nor one it may not
         * execute the code of an executable one (WO-077). */
        if (!(granted & NT_FILE_READ_DATA) ||
            ((protect & NT_PAGE_ANY_EXECUTE) && !(granted & NT_FILE_EXECUTE)) ||
            ((protect & (VIBEOS_NT_PAGE_READWRITE | VIBEOS_NT_PAGE_EXECUTE_READWRITE)) &&
             !(granted & NT_FILE_WRITE_DATA))) {
            vibeos_file_put(ctx.file);
            return NT_STATUS(VIBEOS_STATUS_ACCESS_DENIED);
        }
        vibeos_file_stat_clear(&st);
        if (!ctx.file->ops->stat || ctx.file->ops->stat(ctx.file, &st) != 0) {
            vibeos_file_put(ctx.file);
            return NT_STATUS(VIBEOS_STATUS_INVALID_PARAMETER);
        }
        if (size == 0u) {
            size = st.size;
            if (size == 0u) {
                vibeos_file_put(ctx.file);
                return NT_STATUS(VIBEOS_STATUS_MAPPED_FILE_SIZE_ZERO);
            }
        } else if (size > st.size) {
            /* The file is made as long as the section: a write, which only a
             * writable section asks for and its handle was judged for above. */
            if (!(protect & (VIBEOS_NT_PAGE_READWRITE | VIBEOS_NT_PAGE_EXECUTE_READWRITE))) {
                vibeos_file_put(ctx.file);
                return NT_STATUS(VIBEOS_STATUS_SECTION_TOO_BIG);
            }
            if (!ctx.file->ops->truncate || ctx.file->ops->truncate(ctx.file, size) != 0) {
                vibeos_file_put(ctx.file);
                return NT_STATUS(VIBEOS_STATUS_DISK_FULL);
            }
        }
        ctx.shared = 0u;
        /* A file is there already, neither to reserve nor to commit. */
        ctx.attributes = NT_SEC_FILE | (attributes & (NT_SEC_NOCACHE | NT_SEC_WRITECOMBINE));
    }
    ctx.size = size;
    r = nt_create_common(&g_nt_section_ops, out, want, oa, 0, section_init, &ctx);
    vibeos_file_put(ctx.file);
    return r;
}

uint32_t nt_section_memory(uint64_t h, vibeos_file_t **out) {
    uint32_t st, shared = 0;
    vibeos_file_t *f;
    nt_ob_t *o;

    /* Who gets it reads and writes it, so the handle must do both. */
    st = nt_handle_ref(h, &g_nt_section_ops, NT_SECTION_MAP_READ | NT_SECTION_MAP_WRITE, &f, 0);
    if (st != VIBEOS_STATUS_SUCCESS) {
        return st;
    }
    *out = 0;
    nt_ob_lock();
    o = nt_ob_of(f);
    if (o && o->u.sec.file) {
        shared = o->u.sec.data && o->u.sec.shared && o->u.sec.protect == VIBEOS_NT_PAGE_READWRITE;
        if (shared) {
            *out = o->u.sec.file;
            vibeos_file_get(*out);
        }
    }
    nt_ob_unlock();
    vibeos_file_put(f);
    return shared ? VIBEOS_STATUS_SUCCESS : VIBEOS_STATUS_SECTION_PROTECTION;
}

/* NtCreateSection(SectionHandle, DesiredAccess, ObjectAttributes, MaximumSize,
 * SectionPageProtection, AllocationAttributes, FileHandle). */
static long nt_create_section(uint64_t out, uint64_t want, uint64_t oa, uint64_t max_size,
                              uint64_t protection, uint64_t attributes, uint64_t file_h) {
    vibeos_file_t *file;
    vibeos_file_stat_t is;
    section_ctx_t ctx;
    uint64_t size = 0;
    uint32_t st, granted = 0;
    long r;
    int pr;

    /* An image, on whose pages only "no cache" may be said - with it, an image
     * not to be run - or memory either reserved or committed, one of the two.
     * SEC_FILE is Windows' own to say, and large pages are not to be had. */
    const uint32_t kind = (uint32_t)attributes & (NT_SEC_COMMIT | NT_SEC_RESERVE);

    if ((attributes & ~(uint64_t)(NT_SEC_IMAGE | NT_SEC_COMMIT | NT_SEC_RESERVE | NT_SEC_NOCACHE |
                                  NT_SEC_WRITECOMBINE)) != 0u ||
        ((attributes & NT_SEC_IMAGE) ? kind != 0u || (attributes & NT_SEC_WRITECOMBINE)
                                     : kind != NT_SEC_COMMIT && kind != NT_SEC_RESERVE)) {
        return NT_STATUS(VIBEOS_STATUS_INVALID_PARAMETER_6);
    }
    if (!(attributes & NT_SEC_IMAGE)) {
        return create_data_section(out, (uint32_t)want, oa, max_size, (uint32_t)protection,
                                   (uint32_t)attributes, file_h);
    }
    if (!section_prot_ok((uint32_t)protection)) {
        return NT_STATUS(VIBEOS_STATUS_INVALID_PAGE_PROTECTION);
    }
    if (file_h == 0u) {
        return NT_STATUS(VIBEOS_STATUS_INVALID_FILE_FOR_SECTION);   /* an image is a file's */
    }
    /* The file must be readable through the handle - FILE_READ_DATA - and be
     * an image this kernel can place: refused at creation, as Windows does,
     * rather than at the first map. */
    st = nt_handle_ref(file_h, 0, 0, &file, &granted);
    if (st != VIBEOS_STATUS_SUCCESS) {
        return NT_STATUS(st);
    }
    /* The type before the rights, as Windows checks a handle. */
    if (file->ops->nt_type || file->path[0] != '/') {
        vibeos_file_put(file);
        return NT_STATUS(VIBEOS_STATUS_OBJECT_TYPE_MISMATCH);   /* not a file */
    }
    if (!(granted & NT_FILE_READ_DATA)) {
        vibeos_file_put(file);
        return NT_STATUS(VIBEOS_STATUS_ACCESS_DENIED);
    }
    /* The kernel reads an image by its path, so the path has to name the file
     * the handle holds - a rename since the open would have the section made
     * of another file (M-106). Asked again at every map, below. */
    if (!vibeos_file_still_at_path(file)) {
        vibeos_file_put(file);
        return NT_STATUS(VIBEOS_STATUS_FILE_RENAMED);
    }
    vibeos_file_stat_clear(&is);
    if (file->ops->stat && file->ops->stat(file, &is) == 0 && is.size == 0u) {
        vibeos_file_put(file);
        return NT_STATUS(VIBEOS_STATUS_INVALID_FILE_FOR_SECTION);
    }
    pr = ks_pe_probe(file, &size);
    if (pr != 0) {
        vibeos_file_put(file);
        if (pr == -VIBEOS_ENODATA) {
            return NT_STATUS(VIBEOS_STATUS_INVALID_IMAGE_NOT_MZ);
        }
        return NT_STATUS(pr == -VIBEOS_ENOENT ? VIBEOS_STATUS_OBJECT_NAME_NOT_FOUND
                                              : NT_STATUS_INVALID_IMAGE_FORMAT);
    }
    ctx.file = file;
    ctx.size = size;
    ctx.data = 0u;
    ctx.shared = 0u;
    ctx.protect = VIBEOS_NT_PAGE_EXECUTE_WRITECOPY;
    ctx.attributes = NT_SEC_IMAGE | NT_SEC_FILE;
    r = nt_create_common(&g_nt_section_ops, out, (uint32_t)want, oa, 0, section_init, &ctx);
    vibeos_file_put(file);
    return r;
}

/* NtOpenSection(SectionHandle, DesiredAccess, ObjectAttributes): a section
 * somebody made with a name. */
static long nt_open_section(uint64_t out, uint64_t want, uint64_t oa) {
    return nt_create_common(&g_nt_section_ops, out, (uint32_t)want, oa, 1, 0, 0);
}

static int view_pages(vibeos_vmspace_t *v, vibeos_procstate_t *ps, uint64_t start, uint64_t end, int commit) {
    uint64_t va = start;

    while (va < end) {
        const vibeos_vma_t *r = vibeos_vma_find(&ps->mm->vmas, va);
        const uint64_t stop = r && r->base + r->len < end ? r->base + r->len : end;
        vibeos_file_t *f;
        uint32_t protect;
        vibeos_prot_t prot;
        uint64_t off, next;
        void *page = 0;
        int bad;

        if (!r) {
            return -1;
        }
        if (r->state != VIBEOS_VMA_RESERVED || !nt_view_reserves(r)) {
            va = stop;
            continue;
        }
        f = ps->mm->mapped[r->backing_id - 1u];
        off = (r->backing_offset & ~VIBEOS_MM_MAPPED_TAG) + (va - r->base);
        next = commit ? off : f->ops->next_page ? f->ops->next_page(f, off) : ~0ull;
        if (next - off >= stop - va) {
            va = stop;
            continue;
        }
        va += next - off;
        /* As the view was mapped. What may never be written says so in the
         * region already (VIBEOS_PROT_NOWRITE) and keeps saying it. */
        protect = r->alloc_prot & (0xFFu | VIBEOS_NT_PAGE_NOCACHE | VIBEOS_NT_PAGE_WRITECOMBINE);
        (void)nt_prot_to_region(protect, &prot);
        prot = (vibeos_prot_t)(prot | (r->prot & VIBEOS_PROT_NOWRITE));
        if (f->ops->share_page(f, next, &page) != 0) {
            return -1;
        }
        bad = ks_map_page_vm(v, va, page, (vibeos_prot_t)((nt_copies(protect) ? prot & ~VIBEOS_PROT_WRITE : prot) |
                                                          VIBEOS_PROT_SHARED)) != 0;
        ks_page_unhold(page);
        if (bad) {
            return -1;
        }
        if (vibeos_vma_change(&ps->mm->vmas, va, 0x1000u, VIBEOS_VMA_CHANGE_PROT | VIBEOS_VMA_CHANGE_STATE, prot,
                              protect, VIBEOS_VMA_PRESENT) != 0) {
            (void)vibeos_vmspace_unmap(v, va);
            ks_tlb_flush_page(va);
            return -1;
        }
        if (nt_copies(protect)) {
            vibeos_umem_copied_vm(v, va, va + 0x1000u, 1, 1);
            vibeos_umem_protect_vm(v, va, va + 0x1000u, prot);
        }
        va += 0x1000u;
    }
    return 0;
}

int nt_view_settle(vibeos_vmspace_t *v, vibeos_procstate_t *ps, uint64_t start, uint64_t end) {
    return view_pages(v, ps, start, end, 0);
}

int nt_view_commit(vibeos_vmspace_t *v, vibeos_procstate_t *ps, uint64_t start, uint64_t end) {
    return view_pages(v, ps, start, end, 1);
}

/* A view of a data section: [offset, offset + size) of it, at the address
 * given (a multiple of 64 KiB) or wherever there is room. */
typedef struct {
    uint64_t size;
    uint32_t data, shared, protect, of_file, reserve;
    uint32_t cache;   /* PAGE_NOCACHE or PAGE_WRITECOMBINE, as the section was made */
} section_view_t;

static long map_data_view(const section_view_t *sec, nt_mm_t *m, vibeos_file_t *file, uint32_t granted,
                          uint64_t base_u, const nt_place_t *at, uint64_t offset_u, uint64_t size_u,
                          uint32_t protect) {
    vibeos_procstate_t *ps = m->ps;
    vibeos_vma_t t;
    vibeos_prot_t access;
    uint64_t want_base = 0, want_size = 0, off = 0, base, len;
    uint32_t st, need = 0;
    long rc;
    const int me = ks_current(), own = m->pin < 0;
    const int shared = sec->shared, copies = nt_copies(protect);

    st = view_allowed(sec->protect, protect, &need);
    if (st == 0u && (protect & ~(0xFFu | VIBEOS_NT_PAGE_NOCACHE | VIBEOS_NT_PAGE_WRITECOMBINE))) {
        st = VIBEOS_STATUS_INVALID_PAGE_PROTECTION;
    }
    /* The handle's rights before the section's protection: of a read-only
     * mapping, whose handle CreateFileMapping gave no right to write, a
     * writable view is ERROR_ACCESS_DENIED. */
    if ((granted & need) != need) {
        return NT_STATUS(VIBEOS_STATUS_ACCESS_DENIED);
    }
    if (st != 0u) {
        return NT_STATUS(st);
    }
    if (nt_copy_in(&want_base, base_u, sizeof(want_base)) != 0 ||
        nt_copy_in(&want_size, size_u, sizeof(want_size)) != 0 ||
        (offset_u != 0u &&
         nt_copy_in(&off, offset_u, sizeof(off)) != 0)) {
        return NT_STATUS(VIBEOS_STATUS_ACCESS_VIOLATION);
    }
    if ((off & (VIBEOS_NT_ALLOCATION_GRANULARITY - 1u)) != 0u ||
        (want_base & (VIBEOS_NT_ALLOCATION_GRANULARITY - 1u)) != 0u) {
        return NT_STATUS(VIBEOS_STATUS_MAPPED_ALIGNMENT);
    }
    if (want_base != 0u && (at->lo != 0u || at->hi != 0u)) {
        return NT_STATUS(VIBEOS_STATUS_INVALID_PARAMETER);   /* a place is asked for, or named */
    }
    if (off >= sec->size) {
        return NT_STATUS(VIBEOS_STATUS_INVALID_VIEW_SIZE);
    }
    if (want_size == 0u) {
        want_size = sec->size - off;   /* to the end of the section */
    } else if (want_size > sec->size - off) {
        return NT_STATUS(VIBEOS_STATUS_INVALID_VIEW_SIZE);
    }
    len = (want_size + 0xFFFull) & ~0xFFFull;
    (void)nt_prot_to_region(protect, &access);
    protect |= sec->cache;   /* reported, and no more: the machine's memory is cached (WO-077) */
    t.prot = access;
    t.backing_id = 0;
    t.backing_offset = 0;
    t.user_prot = protect;
    t.alloc_prot = protect | (sec->of_file ? 0u : VIBEOS_NT_ALLOC_MEMORY_VIEW);

    if (nt_mm_lock(ps) != 0) {
        return NT_STATUS(VIBEOS_STATUS_ALERTED);
    }
    if (want_base != 0u) {
        base = want_base;
        if (!nt_fixed_ok(base, len)) {
            st = VIBEOS_STATUS_INVALID_PARAMETER_3;
        } else if (vibeos_umem_region_in(ps, base, len)) {
            st = VIBEOS_STATUS_CONFLICTING_ADDRESSES;
        }
    } else {
        base = vibeos_umem_place_in(ps, len, VIBEOS_NT_ALLOCATION_GRANULARITY, at->lo,
                                    at->hi ? at->hi : ~0ull);
        if (base == 0u) {
            st = VIBEOS_STATUS_NO_MEMORY;
        }
    }
    if (st == 0u && !vibeos_umem_as_room(ps, len)) {
        st = VIBEOS_STATUS_NO_MEMORY;
    }
    if (st == 0u) {
        /* A shared view that may not be written now may never be: through a
         * handle without SECTION_MAP_WRITE, or of a section that is not
         * writable, NtProtectVirtualMemory must not make it so (H-033, this
         * personality's). One that copies is not asked. */
        if (shared && (!(granted & NT_SECTION_MAP_WRITE) ||
                       !(sec->protect & (VIBEOS_NT_PAGE_READWRITE | VIBEOS_NT_PAGE_EXECUTE_READWRITE)))) {
            t.prot = (vibeos_prot_t)(t.prot | VIBEOS_PROT_NOWRITE);
        }
        t.alloc_base = base;
        /* A view its stores copy (PAGE_WRITECOPY) is mapped to be read, and each
         * page then marked: the section's own pages are never open to a store,
         * not for the moment between. */
        if (copies) {
            t.prot = (vibeos_prot_t)(t.prot & ~VIBEOS_PROT_WRITE);
        }
        if (sec->reserve) {
            /* Nothing but the address space: a page is there once the section
             * has it, which it may already. */
            t.prot = (vibeos_prot_t)(t.prot & VIBEOS_PROT_NOWRITE);
            t.user_prot = 0;
            t.backing = VIBEOS_BACKING_SHARED;
            t.backing_id = vibeos_umem_mapped_id(ps->mm, file);
            t.backing_offset = off | VIBEOS_MM_MAPPED_TAG;
            t.state = VIBEOS_VMA_RESERVED;
            if (t.backing_id == 0u || vibeos_vmspace_open_low(&m->v, base, base + len) != 0 ||
                vibeos_vma_insert_like(&ps->mm->vmas, base, len, &t) != 0) {
                st = VIBEOS_STATUS_NO_MEMORY;
            }
        } else if ((rc = own ? vibeos_umem_map_file(me, ps, base, len, file, off, shared, &t)
                             : vibeos_umem_map_file_vm(&m->v, ps, base, len, file, off, shared, &t)) != 0) {
            st = rc == -VIBEOS_ENOMEM ? VIBEOS_STATUS_NO_MEMORY : nt_status_of_errno(rc);
        } else if (copies && vibeos_vma_change(&ps->mm->vmas, base, len, VIBEOS_VMA_CHANGE_PROT, access, protect,
                                               VIBEOS_VMA_PRESENT) != 0) {
            (void)vibeos_umem_unmap_vm(&m->v, ps, base, base + len);
            st = VIBEOS_STATUS_NO_MEMORY;
        } else if (copies || !shared) {
            /* A file's view has pages of its own from the start; marked too,
             * whatever may be done with them now, so that one the program has
             * written is told from one it has not (nt_page_protect). */
            vibeos_umem_copied_vm(&m->v, base, base + len, 1, shared);
            vibeos_umem_protect_vm(&m->v, base, base + len, access);
        }
    }
    ks_mm_unlock(ps);
    if (st != 0u) {
        return NT_STATUS(st);
    }
    if (nt_copy_out(base_u, &base, sizeof(base)) != 0 ||
        nt_copy_out(size_u, &len, sizeof(len)) != 0) {
        /* The view is in place and the caller cannot learn where: taken
         * down again rather than left as an address nobody holds (#230). */
        if (nt_mm_lock(ps) == 0) {
            (void)vibeos_umem_unmap_vm(&m->v, ps, base, base + len);
            ks_mm_unlock(ps);
        }
        return NT_STATUS(VIBEOS_STATUS_ACCESS_VIOLATION);
    }
    return NT_STATUS(VIBEOS_STATUS_SUCCESS);
}

/* What both services do with their arguments read: a view of data, or an
 * image, into the process `process` names. `machine` is the one an image was
 * asked for as, 0 for its own. */
static long map_view_in(nt_mm_t *m, uint64_t sec_h, uint64_t process, uint64_t base_u, const nt_place_t *at,
                        uint32_t machine, uint64_t offset_u, uint64_t size_u, uint64_t protect) {
    vibeos_file_t *f, *file;
    section_view_t sec = { 0, 0, 0, 0, 0, 0, 0 };
    uint64_t want_base = 0, base = 0, size = 0;
    uint32_t st, granted = 0, need = 0;
    nt_ob_t *o;
    int rc, me = ks_current();

    st = nt_mm_get(process, 0x0008u /* PROCESS_VM_OPERATION */, m);
    if (st != VIBEOS_STATUS_SUCCESS) {
        return NT_STATUS(st);
    }
    st = nt_handle_ref(sec_h, &g_nt_section_ops, 0, &f, &granted);   /* its rights: view_allowed's */
    if (st != VIBEOS_STATUS_SUCCESS) {
        return NT_STATUS(st);
    }
    nt_ob_lock();
    o = nt_ob_of(f);
    file = o ? o->u.sec.file : 0;
    vibeos_file_get(file);
    if (o) {
        sec.size = o->u.sec.image_size;
        sec.data = o->u.sec.data;
        sec.shared = o->u.sec.shared;
        sec.protect = o->u.sec.protect;
        sec.of_file = o->u.sec.attributes & NT_SEC_FILE;
        sec.reserve = o->u.sec.attributes & NT_SEC_RESERVE;
        sec.cache = ((o->u.sec.attributes & NT_SEC_NOCACHE) ? VIBEOS_NT_PAGE_NOCACHE : 0u) |
                    ((o->u.sec.attributes & NT_SEC_WRITECOMBINE) ? VIBEOS_NT_PAGE_WRITECOMBINE : 0u);
    }
    nt_ob_unlock();
    vibeos_file_put(f);
    if (!file || me < 0) {
        vibeos_file_put(file);
        return NT_STATUS(VIBEOS_STATUS_INVALID_HANDLE);
    }
    if (sec.data) {
        long r = map_data_view(&sec, m, file, granted, base_u, at, offset_u, size_u, (uint32_t)protect);

        vibeos_file_put(file);
        return r;
    }
    /* An image's pages have protections of their own, so the one asked for
     * decides nothing but the rights the handle needs for it (WO-019). */
    (void)view_allowed(sec.protect, (uint32_t)protect, &need);
    if ((need & ~granted) != 0u) {
        vibeos_file_put(file);
        return NT_STATUS(VIBEOS_STATUS_ACCESS_DENIED);
    }
    if (nt_copy_in(&want_base, base_u, sizeof(want_base)) != 0) {
        vibeos_file_put(file);
        return NT_STATUS(VIBEOS_STATUS_ACCESS_VIOLATION);
    }
    if (machine != 0u && machine != 0x8664u) {
        vibeos_file_put(file);
        return NT_STATUS(VIBEOS_STATUS_NOT_SUPPORTED);   /* this machine runs its own */
    }
    if (want_base != 0u) {
        const uint32_t bad = (want_base & (VIBEOS_NT_ALLOCATION_GRANULARITY - 1u)) != 0u
                                 ? VIBEOS_STATUS_MAPPED_ALIGNMENT
                             : at->lo != 0u || at->hi != 0u || !nt_fixed_ok(want_base, sec.size)
                                 ? VIBEOS_STATUS_INVALID_PARAMETER : 0u;

        if (bad != 0u) {
            vibeos_file_put(file);
            return NT_STATUS(bad);
        }
    }
    /* The same question as at creation. The mapper reads the description's
     * node, not the path, so a rename after this look changes nothing it
     * reads (M-106); what the look still guards is FAT, where a node is a
     * directory slot, and a file unlinked and replaced leaves the slot naming
     * another file - so a section whose name has moved is refused. */
    if (!vibeos_file_still_at_path(file)) {
        vibeos_file_put(file);
        return NT_STATUS(VIBEOS_STATUS_FILE_RENAMED);
    }
    rc = ks_map_pe_image(&m->v, m->ps, file, want_base, at->lo, at->hi ? at->hi : ~0ull, &base, &size);
    vibeos_file_put(file);
    if (rc < 0) {
        return NT_STATUS(rc == -VIBEOS_ENOMEM   ? VIBEOS_STATUS_NO_MEMORY
                         : rc == -VIBEOS_EEXIST ? VIBEOS_STATUS_CONFLICTING_ADDRESSES
                         : rc == -VIBEOS_EINTR  ? VIBEOS_STATUS_ALERTED
                                                : NT_STATUS_INVALID_IMAGE_FORMAT);
    }
    if (nt_copy_out(base_u, &base, sizeof(base)) != 0 ||
        nt_copy_out(size_u, &size, sizeof(size)) != 0) {
        /* As a data view (#230): an image the caller cannot learn the
         * address of is taken down (#265). */
        if (nt_mm_lock(m->ps) == 0) {
            (void)vibeos_umem_unmap_vm(&m->v, m->ps, base, (base + size + 0xFFFu) & ~0xFFFull);
            ks_mm_unlock(m->ps);
        }
        return NT_STATUS(VIBEOS_STATUS_ACCESS_VIOLATION);
    }
    /* Moved is a success with its own number: the loader then knows the
     * image's absolute addresses were fixed for where it is. */
    return NT_STATUS(rc ? NT_STATUS_IMAGE_NOT_AT_BASE : VIBEOS_STATUS_SUCCESS);
}

#define NT_AT_ROUND_TO_PAGE 0x40000000u   /* 32-bit processes' alone */

/* NtMapViewOfSection(SectionHandle, ProcessHandle, BaseAddress, ZeroBits,
 * CommitSize, SectionOffset, ViewSize, InheritDisposition, AllocationType,
 * Win32Protect). */
static long nt_map_view_of_section(uint64_t sec_h, uint64_t process, uint64_t base_u, uint64_t zero_bits,
                                   uint64_t offset_u, uint64_t size_u, uint32_t type, uint64_t protect) {
    nt_place_t at = { 0u, 0u, 0u };
    nt_mm_t m = NT_MM_NONE;
    uint64_t want = 0;
    long r;

    if (zero_bits > 21u && zero_bits < 32u) {
        return NT_STATUS(VIBEOS_STATUS_INVALID_PARAMETER_4);
    }
    if ((type & NT_AT_ROUND_TO_PAGE) != 0u) {
        return NT_STATUS(VIBEOS_STATUS_INVALID_PARAMETER_9);
    }
    if (zero_bits != 0u) {
        if (nt_copy_in(&want, base_u, sizeof(want)) != 0) {
            return NT_STATUS(VIBEOS_STATUS_ACCESS_VIOLATION);
        }
        if (want == 0u) {
            at.hi = nt_zero_bits_top(zero_bits);   /* a named address decides for itself */
        } else if (want > nt_zero_bits_top(zero_bits)) {
            return NT_STATUS(VIBEOS_STATUS_INVALID_PARAMETER_4);
        }
    }
    r = map_view_in(&m, sec_h, process, base_u, &at, 0u, offset_u, size_u, protect);
    nt_mm_put(&m);
    return r;
}

/* NtMapViewOfSectionEx(SectionHandle, ProcessHandle, BaseAddress,
 * SectionOffset, ViewSize, AllocationType, Win32Protect, ExtendedParameters,
 * ParameterCount): the same, its place given by address requirements
 * (nt_ext_params), which for a view may not ask for an alignment.
 * Placeholders are not filled with views. */
static long nt_map_view_of_section_ex(uint64_t sec_h, uint64_t process, uint64_t base_u, uint64_t offset_u,
                                      uint64_t size_u, uint32_t type, uint64_t protect, uint64_t params_u,
                                      uint64_t count) {
    nt_place_t at = { 0u, 0u, 0u };
    nt_mm_t m = NT_MM_NONE;
    uint32_t attributes = 0, machine = 0;
    uint32_t st = nt_ext_params(params_u, count, &at, &attributes, &machine);
    long r;

    if (st != VIBEOS_STATUS_SUCCESS) {
        return NT_STATUS(st);
    }
    if (at.align != 0u) {
        return NT_STATUS(VIBEOS_STATUS_INVALID_PARAMETER);
    }
    if ((type & (NT_AT_ROUND_TO_PAGE | VIBEOS_NT_MEM_REPLACE_PLACEHOLDER)) != 0u) {
        return NT_STATUS((type & NT_AT_ROUND_TO_PAGE) ? VIBEOS_STATUS_INVALID_PARAMETER
                                                      : VIBEOS_STATUS_NOT_SUPPORTED);
    }
    r = map_view_in(&m, sec_h, process, base_u, &at, machine, offset_u, size_u, protect);
    nt_mm_put(&m);
    return r;
}

/* NtUnmapViewOfSection(ProcessHandle, BaseAddress): the view this address is
 * in - all of it, every region of its allocation, wherever in it the address
 * falls, as Wine's does - out of the address space. An image's regions leave
 * holes between them, so they are found by the allocation they name and not
 * by running on from the first; an image nobody could take down cost its
 * regions for the life of the process (WO-019). */
static long nt_unmap_view_of_section(uint64_t process, uint64_t base) {
    nt_mm_t m = NT_MM_NONE;
    vibeos_procstate_t *ps;
    const vibeos_vma_t *r;
    uint32_t st = nt_mm_get(process, 0x0008u /* PROCESS_VM_OPERATION */, &m);

    if (st != VIBEOS_STATUS_SUCCESS) {
        return NT_STATUS(st);
    }
    ps = m.ps;
    if (nt_mm_lock(ps) != 0) {
        nt_mm_put(&m);
        return NT_STATUS(VIBEOS_STATUS_ALERTED);
    }
    r = vibeos_vma_find(&ps->mm->vmas, base);
    if (!r || r->alloc_base == 0u || !nt_is_view(r)) {
        st = VIBEOS_STATUS_NOT_MAPPED_VIEW;   /* no view there, or private memory */
    } else {
        const uint64_t ab = r->alloc_base;

        for (r = ps->mm->vmas.head; r && st == VIBEOS_STATUS_SUCCESS;) {
            if (r->alloc_base != ab) {
                r = r->next;
            } else if (vibeos_umem_unmap_vm(&m.v, ps, r->base, r->base + r->len) != 0) {
                st = VIBEOS_STATUS_NO_MEMORY;
            } else {
                r = ps->mm->vmas.head;   /* the list has moved */
            }
        }
        (void)vibeos_umem_mapped_sweep(ps->mm);   /* its file, if nothing else maps it */
    }
    ks_mm_unlock(ps);
    nt_mm_put(&m);
    return NT_STATUS(st);
}

/* The file an image's pages come from, as its regions name it; 0 for one the
 * page cache does not hold, which is then nobody's equal. Under the mm lock. */
static uint32_t image_file_of(const vibeos_procstate_t *ps, uint64_t alloc_base) {
    const vibeos_vma_t *r;

    for (r = ps->mm->vmas.head; r; r = r->next) {
        if (r->alloc_base == alloc_base && r->backing == VIBEOS_BACKING_FILE && r->backing_id != 0u &&
            !vibeos_umem_of_file(r)) {
            return r->backing_id;
        }
    }
    return 0u;
}

/* NtAreMappedFilesTheSame(Address1, Address2): whether two addresses are in
 * one view, or in two images of one file. Two views of data are never the
 * same, whatever is under them. */
static long nt_are_mapped_files_the_same(uint64_t a, uint64_t b) {
    const int me = ks_current();
    vibeos_procstate_t *ps = me >= 0 && ks_id(me)->is_user ? ks_ps(me) : 0;
    const vibeos_vma_t *ra, *rb;
    uint32_t st = VIBEOS_STATUS_NOT_SAME_DEVICE, id;

    if (!ps) {
        return NT_STATUS(VIBEOS_STATUS_INVALID_HANDLE);
    }
    ks_mm_lock(ps);
    ra = vibeos_vma_find(&ps->mm->vmas, a);
    rb = vibeos_vma_find(&ps->mm->vmas, b);
    if (!ra || !rb) {
        st = VIBEOS_STATUS_INVALID_ADDRESS;
    } else if (!nt_is_view(ra) || !nt_is_view(rb)) {
        st = VIBEOS_STATUS_CONFLICTING_ADDRESSES;   /* memory, and no file's */
    } else if (ra->alloc_base == rb->alloc_base) {
        st = VIBEOS_STATUS_SUCCESS;
    } else if ((ra->alloc_prot & rb->alloc_prot & VIBEOS_NT_ALLOC_IMAGE) != 0u) {
        id = image_file_of(ps, ra->alloc_base);
        if (id != 0u && id == image_file_of(ps, rb->alloc_base)) {
            st = VIBEOS_STATUS_SUCCESS;
        }
    }
    ks_mm_unlock(ps);
    return NT_STATUS(st);
}

/* NtQuerySection(SectionHandle, Class, Buffer, Length, ResultLength):
 * SectionBasicInformation - the attributes and the size. An image's
 * SectionImageInformation is the loader's question, and not asked yet. */
static long nt_query_section(uint64_t sec_h, uint64_t cls, uint64_t buf, uint64_t len,
                             uint64_t ret_len) {
    vibeos_nt_section_basic_t sbi;
    vibeos_file_t *f;
    uint64_t got = sizeof(sbi);
    uint32_t st, i;
    nt_ob_t *o;

    st = nt_handle_ref(sec_h, &g_nt_section_ops, NT_SECTION_QUERY, &f, 0);
    if (st != VIBEOS_STATUS_SUCCESS) {
        return NT_STATUS(st);
    }
    for (i = 0; i < sizeof(sbi); i++) {
        ((uint8_t *)&sbi)[i] = 0;
    }
    nt_ob_lock();
    o = nt_ob_of(f);
    if (o) {
        sbi.attributes = o->u.sec.attributes;
        sbi.size = o->u.sec.image_size;
        st = (uint32_t)cls == VIBEOS_NT_SECTION_BASIC_INFORMATION ? 0u
             : (uint32_t)cls == 1u && o->u.sec.data ? VIBEOS_STATUS_SECTION_NOT_IMAGE
             : VIBEOS_STATUS_INVALID_INFO_CLASS;
    } else {
        st = VIBEOS_STATUS_INVALID_HANDLE;
    }
    nt_ob_unlock();
    vibeos_file_put(f);
    /* The length before what the section is, as Windows looks. */
    if (st != VIBEOS_STATUS_INVALID_HANDLE &&
        len < ((uint32_t)cls == 1u ? NT_SECTION_IMAGE_INFO_SIZE : sizeof(sbi)) && (uint32_t)cls <= 1u) {
        return NT_STATUS(VIBEOS_STATUS_INFO_LENGTH_MISMATCH);
    }
    /* All of what the caller says it has, though less is written. */
    if (st != VIBEOS_STATUS_INVALID_HANDLE && !nt_user_ok(buf, len, 1)) {
        return NT_STATUS(VIBEOS_STATUS_ACCESS_VIOLATION);
    }
    if (st != 0u) {
        return NT_STATUS(st);
    }
    if (nt_copy_out(buf, &sbi, sizeof(sbi)) != 0 ||
        (ret_len != 0u &&
         nt_copy_out(ret_len, &got, sizeof(got)) != 0)) {
        return NT_STATUS(VIBEOS_STATUS_ACCESS_VIOLATION);
    }
    return NT_STATUS(VIBEOS_STATUS_SUCCESS);
}

#define NT_SECTION_SERVICES(X) \
    X(VIBEOS_NT_NR_NtAreMappedFilesTheSame, NtAreMappedFilesTheSame, MINCORE, NOPTR, \
      nt_are_mapped_files_the_same(ARG(0), ARG(1))) \
    X(VIBEOS_NT_NR_NtCreateSection, NtCreateSection, MAP, PTRS(OUT(0, 8)), \
      nt_create_section(ARG(0), NT_ARG32(1), ARG(2), ARG(3), NT_ARG32(4), NT_ARG32(5), ARG(6))) \
    X(VIBEOS_NT_NR_NtOpenSection, NtOpenSection, MAP, PTRS(OUT(0, 8)), \
      nt_open_section(ARG(0), NT_ARG32(1), ARG(2))) \
    X(VIBEOS_NT_NR_NtMapViewOfSection, NtMapViewOfSection, MAP, \
      PTRS(OUT(2, 8), OUT(6, 8)), \
      nt_map_view_of_section(ARG(0), ARG(1), ARG(2), ARG(3), ARG(5), ARG(6), NT_ARG32(8), \
                             NT_ARG32(9))) \
    X(VIBEOS_NT_NR_NtMapViewOfSectionEx, NtMapViewOfSectionEx, MAP, \
      PTRS(OUT(2, 8), OUT(4, 8)), \
      nt_map_view_of_section_ex(ARG(0), ARG(1), ARG(2), ARG(3), ARG(4), NT_ARG32(5), NT_ARG32(6), ARG(7), \
                                NT_ARG32(8))) \
    X(VIBEOS_NT_NR_NtUnmapViewOfSection, NtUnmapViewOfSection, UNMAP, NOPTR, \
      nt_unmap_view_of_section(ARG(0), ARG(1))) \
    X(VIBEOS_NT_NR_NtQuerySection, NtQuerySection, MINCORE, \
      PTRS(OUT(2, sizeof(vibeos_nt_section_basic_t)), OUT_OPT(4, 8)), \
      nt_query_section(ARG(0), NT_ARG32(1), ARG(2), ARG(3), ARG(4)))

NT_DEFINE_SERVICES(section, NT_SECTION_SERVICES)
