/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The host tests' kernel services: see ksvc_fake.h. */

#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "vibeos/ptimer.h"
#include "vibeos/linux_exports.h"
#include "vibeos/account.h"
#include "vibeos/mbz.h"
#include "ksvc_fake.h"
#include "vibeos/pe.h"
#include "vibeos/filelock.h"
#include "vibeos/tty.h"
#include "vibeos/frame.h"
#include "vibeos/rmap.h"
#include "vibeos/umem.h"
#include "vibeos/vmspace.h"
#include "vibeos/vma.h"
#include "vibeos/mm_stats.h"
#include "vibeos/tmpfs.h"
#include "vibeos/procfs.h"
#include "vibeos/random.h"
#include "vibeos/devfs.h"
#include "vibeos/sysfs.h"
#include "vibeos/fdtable.h"
#include "vibeos/file.h"
#include "vibeos/fileops.h"
#include "vibeos/pipe.h"
/* Signal numbers and errno values: the kernel numbers signals as Linux does. */
#include "vibeos/abi_linux.h"
#include "vibeos/abi_nt.h"
#include "vibeos/nt_layout.h"

/* ---- state ------------------------------------------------------------------ */

typedef struct {
    vibeos_task_t id;
    vibeos_siginfo_t info[VIBEOS_NSIG];
    vibeos_procstate_t *ps;
    vibeos_image_t img;
    uint32_t seq;
    uint64_t tls;
    uint64_t gs;
    const char *ready_by;
    vibeos_vmspace_t as;          /* its address space (docs/abi/ L3) */
    int has_as;
    uint64_t user_sp;   /* what ks_set_user_sp asked a new task to start on */
    uint64_t start[5];  /* ks_task_start_win64's ip, sp and three arguments */
    struct ks_regs regs;          /* a suspended task's, as ks_suspended_regs has them */
    unsigned char fpu[512];
} kf_task_t;

#define KF_PROCS 16u

static kf_task_t g_t[KF_SLOTS];
static vibeos_procstate_t g_ps[KF_PROCS];
/* Their address spaces' bookkeeping (M-100), one each at most. */
static vibeos_mm_t g_kf_mm[KF_PROCS];

static vibeos_mm_t *kf_mm_new(void) {
    uint32_t i;
    for (i = 0; i < KF_PROCS; i++) {
        if (g_kf_mm[i].refs == 0u) {
            memset(&g_kf_mm[i], 0, sizeof(g_kf_mm[i]));
            g_kf_mm[i].refs = 1u;
            return &g_kf_mm[i];
        }
    }
    return 0;
}

static void kf_mm_put(vibeos_mm_t *m) {
    if (m && m->refs) {
        if (m->refs == 1u) {
            vibeos_vma_clear(&m->vmas);
            vibeos_mm_files_clear(m);
        }
        m->refs--;
    }
}

void ks_mm_share(vibeos_procstate_t *child, vibeos_procstate_t *parent) {
    vibeos_mm_t *own = child->mm;
    parent->mm->refs++;
    child->mm = parent->mm;
    kf_mm_put(own);
}
static int g_cur = -1;
static uint32_t g_next_pid_v = 100;
static uint64_t g_ticks_v;
static int g_account_ready;   /* the accounting table, set up by the first kf_cpu */
static int g_nice[KF_SLOTS];  /* the scheduler's nice per slot, as the machine's policy keeps it */
static uint32_t g_illegal;

static uint8_t g_user[KF_USER_BYTES] __attribute__((aligned(4096)));
static uint64_t g_user_used;
static uint64_t g_fault_base, g_fault_len;

/* ---- an address space (docs/abi/ L3) ------------------------------------------------
 *
 * The memory handlers - mmap, munmap, mprotect, brk - could not run here: this
 * file had no page tables, and said so by failing every mapping. It has them
 * now, the real ones: kernel/mm's frame layer and address-space layer over a
 * few megabytes of static memory, exactly as their own host tests set them up.
 *
 * A mapped address is not a host pointer. Everything a handler copies to or from
 * user memory goes through vibeos_uaccess_copy, which finds the page through the
 * current task's tables as the hardware would - and takes the copy-on-write
 * fault a kernel-mode store takes. Addresses in the window below are looked up
 * that way; anything else is the flat arena kf_ualloc hands out, as before. */
#define KF_MM_LO 0x10000000ull            /* ks_heap_base                     */
#define KF_MM_HI 0x100000000ull           /* four gigabytes: no host pointer  */
#define KF_PHYS_BASE 0x40000000ull
#define KF_FRAMES 4096u
#define KF_PTE_PRESENT 1ull
#define KF_PTE_WRITE 2ull
#define KF_PTE_USER 4ull
#define KF_PTE_COW (1ull << 9)
#define KF_PTE_ADDR 0x000FFFFFFFFFF000ull

static uint8_t g_kf_ram[KF_FRAMES * 4096u] __attribute__((aligned(4096)));
static vibeos_frame_t g_kf_ftable[KF_FRAMES];
static unsigned char g_kf_rpool[KF_FRAMES * sizeof(uint32_t) + 4096u];
static vibeos_vma_t g_kf_vmas[512];

static void *kf_phys(uint64_t phys) {
    if (phys < KF_PHYS_BASE || phys >= KF_PHYS_BASE + (uint64_t)KF_FRAMES * 4096ull) {
        return 0;
    }
    return g_kf_ram + (phys - KF_PHYS_BASE);
}

static uint64_t kf_alloc_table(void) { return vibeos_frame_alloc(VIBEOS_FRAME_PAGE_TABLE); }
static void kf_free_table(uint64_t phys) { (void)vibeos_frame_put(phys); }

static void kf_mm_reset(void) {
    vibeos_vmspace_backend_t be;

    memset(g_kf_ftable, 0, sizeof(g_kf_ftable));
    memset(g_kf_rpool, 0, sizeof(g_kf_rpool));
    vibeos_mm_stats_reset();
    (void)vibeos_frame_init(KF_PHYS_BASE, (uint64_t)KF_FRAMES * 4096ull, g_kf_ftable, KF_FRAMES,
                            kf_phys);
    vibeos_rmap_set_base(KF_PHYS_BASE);
    (void)vibeos_rmap_init(g_kf_rpool, (uint64_t)sizeof(g_kf_rpool), KF_FRAMES);
    memset(&be, 0, sizeof(be));
    be.map_phys = kf_phys;
    be.alloc_table = kf_alloc_table;
    be.free_table = kf_free_table;
    (void)vibeos_vmspace_init(&be);
    vibeos_vma_pool_init(g_kf_vmas, (uint32_t)(sizeof(g_kf_vmas) / sizeof(g_kf_vmas[0])));
}

#define KF_LOW_LO 0x00400000ull           /* ks_low_arena: under any host pointer too */
#define KF_LOW_HI 0x00C00000ull
static int kf_mm_va(uint64_t va) {
    return (va >= KF_MM_LO && va < KF_MM_HI) || (va >= KF_LOW_LO && va < KF_LOW_HI);
}


/* A page of a region made on first touch (W3) that nothing has touched: the
 * machine's page fault gives it a zeroed page with the region's protection
 * (hw_stack_grow), and its range check accepts it beforehand. The fake does
 * both, so that a host test sees committed memory as a program does - a fake
 * that refused it would be stricter than the machine, and a test above it could
 * not fail where the machine does. 1 if `va` is such a page and the access is
 * one the region allows; `make` maps it. */
static int kf_page(int slot, vibeos_vmspace_t *v, const vibeos_mm_t *mm, const vibeos_vma_t *r, uint64_t va);
static int kf_demand(uint64_t va, int write, int make) {
    const vibeos_vma_t *r;

    if (g_cur < 0 || !g_t[g_cur].has_as || !g_t[g_cur].ps) {
        return 0;
    }
    r = vibeos_vma_find(&g_t[g_cur].ps->mm->vmas, va);
    if (!r || r->state != VIBEOS_VMA_DEMAND || !(r->prot & VIBEOS_PROT_USER) ||
        (write && !(r->prot & VIBEOS_PROT_WRITE))) {
        return 0;
    }
    return !make || kf_page(g_cur, 0, g_t[g_cur].ps->mm, r, va) == 0;
}

/* The host memory behind one mapped address of the current task, or null. A
 * store to a page that is read-only because it is shared takes the fault the
 * kernel's own store would take.
 *
 * `ring3` says who is touching it. The program reaches only a page mapped for
 * it; the kernel reaches any page that is mapped - the user bit is a limit on
 * ring 3, and ring 0 reads a PROT_NONE page without a fault. This used to
 * refuse the kernel too, which made vibeos_uaccess_copy a permission check it
 * is not: a handler that copied from a pointer nobody had judged passed here
 * and leaked on the machine (M-082). What ring 0 does not get is a store to a
 * read-only page, with CR0.WP set, as here. */
static uint8_t *kf_mm_ptr_as(uint64_t va, int write, int ring3) {
    uint64_t *e;
    uint8_t *page;

    if (g_cur < 0 || !g_t[g_cur].has_as) {
        return 0;
    }
    e = vibeos_vmspace_entry(&g_t[g_cur].as, va);
    if ((!e || *e == 0u) && kf_demand(va, write, 1)) {
        e = vibeos_vmspace_entry(&g_t[g_cur].as, va);   /* the fault made it */
    }
    if (!e || !(*e & KF_PTE_PRESENT) || (ring3 && !(*e & KF_PTE_USER))) {
        return 0;
    }
    if (write && !(*e & KF_PTE_WRITE)) {
        if (vibeos_vmspace_fault(&g_t[g_cur].as, va, 1) != 1) {
            return 0;
        }
        e = vibeos_vmspace_entry(&g_t[g_cur].as, va);
        if (!e || !(*e & KF_PTE_WRITE)) {
            return 0;
        }
    }
    if (write) {
        *e |= 1ull << 6;   /* as the CPU marks a store */
    }
    page = (uint8_t *)kf_phys(*e & KF_PTE_ADDR);
    return page ? page + (va & 0xFFFull) : 0;
}

static int g_copy_ring3;   /* set while kf_peek and kf_poke copy: the program's access */
static uint8_t *kf_mm_ptr(uint64_t va, int write) {
    return kf_mm_ptr_as(va, write, g_copy_ring3);
}

static jmp_buf g_escape;
static int g_in_call;
static uint64_t g_exit_code_v;
static const char *g_panic_v;
static uint32_t g_idles;
static uint64_t g_next_sp_v;

static char g_con[16384];
/* The keyboard: what a test typed and nobody has read yet. */
static char g_kbd[1024];
static uint32_t g_kbd_len, g_kbd_at;
static uint32_t g_con_len;
static int g_lock_depth, g_lock_bad;

static vibeos_lock_t g_sched_lock_v, g_net_lock_v;
static vibeos_fsmount_t g_root;
static uint32_t g_fg_pgid;

/* ---- the filesystem --------------------------------------------------------------- */

#define KF_FILES 16u

typedef struct {
    char path[64];
    /* Eight kilobytes since W2: room for a small PE image mingw linked
     * (tests/win/pe_fixture.c), which the NT section tests map. */
    uint8_t data[8192];
    uint32_t len;
    int is_dir;
    int used;
} kf_file_t;

static kf_file_t g_files[KF_FILES];

static int kf_find(const char *path) {
    uint32_t i;
    const char *p = path[0] == '/' ? path + 1 : path;

    for (i = 0; i < KF_FILES; i++) {
        const char *q = g_files[i].path[0] == '/' ? g_files[i].path + 1 : g_files[i].path;
        if (g_files[i].used && strcmp(p, q) == 0) {
            return (int)i;
        }
    }
    return -1;
}

static int kf_fs_lookup(void *fs, const char *path, vibeos_fs_node_t *out) {
    int i;
    (void)fs;
    if (path[0] == 0 || (path[0] == '/' && path[1] == 0)) {
        out->id = 0;          /* the volume's root, however it is spelled */
        out->size = 0;
        out->is_dir = 1;
        return 0;
    }
    i = kf_find(path);
    if (i < 0) {
        return -1;
    }
    out->id = (uint64_t)i + 1u;
    out->size = g_files[i].len;
    out->is_dir = g_files[i].is_dir;
    return 0;
}

static long kf_fs_read_at(void *fs, const vibeos_fs_node_t *node, uint64_t offset,
                          void *buf, uint32_t len) {
    const kf_file_t *f;
    (void)fs;
    if (node->id == 0u || node->id > KF_FILES) {
        return -1;
    }
    f = &g_files[node->id - 1u];
    if (offset >= f->len) {
        return 0;
    }
    if (len > f->len - offset) {
        len = (uint32_t)(f->len - offset);
    }
    memcpy(buf, f->data + offset, len);
    return (long)len;
}

static long kf_fs_write_file(void *fs, const char *path, const void *buf, uint32_t len) {
    (void)fs;
    kf_fs_add(path, buf, len, 0);
    return (long)len;
}

/* Entries of `path` are the files whose path is `path` + "/" + a name with no
 * further slash - enough for one level of directories. */
static int kf_fs_list(void *fs, const char *path, uint32_t index, char *name,
                      uint32_t name_cap, uint64_t *out_size, int *out_is_dir) {
    uint32_t i, seen = 0, plen;
    const char *p = path[0] == '/' ? path + 1 : path;
    (void)fs;

    plen = (uint32_t)strlen(p);
    for (i = 0; i < KF_FILES; i++) {
        const char *q = g_files[i].path[0] == '/' ? g_files[i].path + 1 : g_files[i].path;
        const char *rest;
        if (!g_files[i].used) {
            continue;
        }
        if (plen && (strncmp(q, p, plen) != 0 || q[plen] != '/')) {
            continue;
        }
        rest = plen ? q + plen + 1 : q;
        if (!*rest || strchr(rest, '/')) {
            continue;
        }
        if (seen++ == index) {
            strncpy(name, rest, name_cap - 1u);
            name[name_cap - 1u] = 0;
            *out_size = g_files[i].len;
            *out_is_dir = g_files[i].is_dir;
            return 0;
        }
    }
    return -1;
}

static int kf_fs_unlink(void *fs, const char *path) {
    int i = kf_find(path);
    (void)fs;
    if (i < 0) {
        return -1;
    }
    g_files[i].used = 0;
    return 0;
}

static int kf_fs_mkdir(void *fs, const char *path, const vibeos_fs_attr_t *as) {
    (void)fs;
    (void)as;
    kf_fs_add(path, 0, 0, 1);
    return 0;
}

static int kf_fs_create(void *fs, const char *path, uint32_t mode, vibeos_fs_node_t *out);
static long kf_fs_write_at(void *fs, const vibeos_fs_node_t *node, uint64_t offset,
                           const void *buf, uint32_t len);
static int kf_fs_truncate(void *fs, const vibeos_fs_node_t *node, uint64_t size);

static const vibeos_fs_ops_t g_kf_fs_ops = {
    .lookup = kf_fs_lookup,
    .read_at = kf_fs_read_at,
    .write_file = kf_fs_write_file,
    .list = kf_fs_list,
    .unlink = kf_fs_unlink,
    .mkdir = kf_fs_mkdir,
    .write_at = kf_fs_write_at,
    .truncate = kf_fs_truncate,
    .create = kf_fs_create,
};

void kf_fs_add(const char *path, const void *data, uint32_t len, int is_dir) {
    int i = kf_find(path);
    uint32_t k;

    if (i < 0) {
        for (k = 0; k < KF_FILES; k++) {
            if (!g_files[k].used) {
                i = (int)k;
                break;
            }
        }
    }
    if (i < 0) {
        return;
    }
    memset(&g_files[i], 0, sizeof(g_files[i]));
    strncpy(g_files[i].path, path, sizeof(g_files[i].path) - 1u);
    if (len > sizeof(g_files[i].data)) {
        len = sizeof(g_files[i].data);
    }
    if (data && len) {
        memcpy(g_files[i].data, data, len);
    }
    g_files[i].len = len;
    g_files[i].is_dir = is_dir;
    g_files[i].used = 1;
}

/* The root writes in place, as every filesystem the kernel mounts to write
 * does since docs/abi/ L1 step 4. A file here is 512 bytes at most; past that
 * is the volume being full. */
static kf_file_t *kf_node_file(const vibeos_fs_node_t *node) {
    if (node->id == 0u || node->id > KF_FILES || !g_files[node->id - 1u].used) {
        return 0;
    }
    return &g_files[node->id - 1u];
}

static char g_kf_race[64];

void kf_fs_race_create(const char *path) {
    strncpy(g_kf_race, path, sizeof(g_kf_race) - 1u);
}

static uint32_t g_kf_last_create_mode;

uint32_t kf_fs_last_create_mode(void) {
    return g_kf_last_create_mode;
}

static int kf_fs_create(void *fs, const char *path, uint32_t mode, vibeos_fs_node_t *out) {
    int i;
    (void)fs;
    g_kf_last_create_mode = mode;
    if (g_kf_race[0] && strcmp(g_kf_race + (g_kf_race[0] == '/' && path[0] != '/'), path) == 0) {
        g_kf_race[0] = 0;
        kf_fs_add(path, "theirs", 6, 0);   /* the other task got there first */
    }
    if (kf_find(path) >= 0) {
        return -VIBEOS_EEXIST;
    }
    kf_fs_add(path, 0, 0, 0);
    i = kf_find(path);
    if (i < 0) {
        return -VIBEOS_ENOSPC;
    }
    out->id = (uint64_t)i + 1u;
    out->size = 0;
    out->is_dir = 0;
    return 0;
}

static long kf_fs_write_at(void *fs, const vibeos_fs_node_t *node, uint64_t offset,
                           const void *buf, uint32_t len) {
    kf_file_t *f = kf_node_file(node);
    (void)fs;
    if (!f) {
        return -VIBEOS_ENOENT;
    }
    if (len == 0u) {
        return 0;
    }
    if (offset >= sizeof(f->data)) {
        return -VIBEOS_ENOSPC;
    }
    if (len > sizeof(f->data) - offset) {
        len = (uint32_t)(sizeof(f->data) - offset);
    }
    if (offset > f->len) {
        memset(f->data + f->len, 0, (size_t)(offset - f->len));
    }
    memcpy(f->data + offset, buf, len);
    if (offset + len > f->len) {
        f->len = (uint32_t)(offset + len);
    }
    return (long)len;
}

static int kf_fs_truncate(void *fs, const vibeos_fs_node_t *node, uint64_t size) {
    kf_file_t *f = kf_node_file(node);
    (void)fs;
    if (!f) {
        return -VIBEOS_ENOENT;
    }
    if (size > sizeof(f->data)) {
        return -VIBEOS_EFBIG;
    }
    if (size > f->len) {
        memset(f->data + f->len, 0, (size_t)(size - f->len));
    }
    f->len = (uint32_t)size;
    return 0;
}

/* ---- the network ------------------------------------------------------------------- */

static vibeos_inet_t g_net_v;
static int g_net_is_up;
static uint32_t g_tx, g_udp_tx, g_udp_last_len;
static const uint8_t g_mac[6] = {0x52, 0x54, 0, 0x12, 0x34, 0x56};
static const uint8_t g_peer_mac[6] = {0x52, 0x54, 0, 0xAA, 0xBB, 0xCC};

static uint32_t g_tx_refuse;
void kf_net_refuse(uint32_t frames) { g_tx_refuse = frames; }
static int kf_tx(void *ctx, const void *frame, uint32_t len) {
    const uint8_t *f = (const uint8_t *)frame;
    (void)ctx;
    if (g_tx_refuse != 0u) {
        g_tx_refuse--;
        return -1;
    }
    g_tx++;
    if (len >= 14u + 20u + 8u && f[12] == 0x08 && f[13] == 0x00 && f[14 + 9] == 17u) {
        uint32_t ihl = (uint32_t)(f[14] & 0x0Fu) * 4u;
        const uint8_t *u = f + 14 + ihl;
        g_udp_tx++;
        g_udp_last_len = (((uint32_t)u[4] << 8) | u[5]) - 8u;
    }
    return 0;
}

void kf_net_up(uint32_t ip, uint32_t peer_ip) {
    memset(&g_net_v, 0, sizeof(g_net_v));
    (void)vibeos_inet_init(&g_net_v, g_mac, kf_tx, 0);
    vibeos_inet_set_addr(&g_net_v, ip, 0xFFFFFF00u, peer_ip, peer_ip);
    g_net_v.arp[0].ip = peer_ip;
    memcpy(g_net_v.arp[0].mac, g_peer_mac, 6);
    g_net_v.arp[0].valid = 1;
    g_net_v.arp[0].expires_ms = ~0ull;
    g_net_is_up = 1;
    g_tx = g_udp_tx = g_udp_last_len = 0;
}

static void kf_wr16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static void kf_wr32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}

/* An IPv4 datagram with a correct header checksum and no UDP checksum, which
 * IPv4 permits. */
void kf_net_deliver_udp(uint32_t src_ip, uint16_t sport, uint16_t dport,
                        const void *payload, uint32_t len) {
    uint8_t f[14 + 20 + 8 + 256];
    uint32_t sum = 0, i;

    if (len > 256u) {
        return;
    }
    memset(f, 0, sizeof(f));
    memcpy(f, g_mac, 6);
    memcpy(f + 6, g_peer_mac, 6);
    kf_wr16(f + 12, 0x0800);
    f[14] = 0x45;
    kf_wr16(f + 16, 20u + 8u + len);
    f[22] = 64;
    f[23] = 17;
    kf_wr32(f + 26, src_ip);
    kf_wr32(f + 30, g_net_v.ip);
    for (i = 0; i < 20u; i += 2u) {
        sum += ((uint32_t)f[14 + i] << 8) | f[15 + i];
    }
    while (sum >> 16) {
        sum = (sum & 0xFFFFu) + (sum >> 16);
    }
    kf_wr16(f + 24, (uint16_t)~sum);
    kf_wr16(f + 34, sport);
    kf_wr16(f + 36, dport);
    kf_wr16(f + 38, 8u + len);
    memcpy(f + 42, payload, len);
    (void)vibeos_inet_input(&g_net_v, f, 42u + len);
}

uint32_t kf_net_tx_count(void) { return g_tx; }
uint32_t kf_net_udp_sent(uint32_t *last_payload_len) {
    if (last_payload_len) {
        *last_payload_len = g_udp_last_len;
    }
    return g_udp_tx;
}

/* ---- setup ------------------------------------------------------------------------ */

static void kf_procstate_init(vibeos_procstate_t *ps) {
    memset(ps, 0, sizeof(*ps));
    ps->mm = kf_mm_new();
    vibeos_fdtable_init(&ps->files);
    ps->cwd[0] = '/';
    ps->root[0] = '/';
    ps->umask = 022u;
    linux_procstate_defaults(ps);
    ps->refs = 1u;
    ps->files_users = 1u;
    ps->mm->brk_cur = 0x10000000ull;
    ps->mm->mmap_cur = 0x20000000ull;
}

static void kf_pipe_lock(void) {}
static void *kf_pipe_page(void) { return malloc(4096); }
static void kf_pipe_page_free(void *page) { free(page); }
static void kf_pipe_unlock(void) {}

static void *kf_fd_page(void) { return malloc(4096); }
static void kf_fd_page_free(void *p) { free(p); }

/* /tmp's pages are frames, as the kernel's are: a shared mapping of a file maps
 * the file's own page (docs/abi/ L3), so the page has to be something the
 * address-space layer can map and the frame layer can count. */
static void *g_kf_spare;   /* ks_shared_page */
static uint64_t kf_phys_of(void *page) {
    return KF_PHYS_BASE + (uint64_t)((uint8_t *)page - g_kf_ram);
}
static void *kf_tmpfs_page(void) {
    uint64_t phys = vibeos_frame_alloc(VIBEOS_FRAME_ALLOCATED);
    return phys ? kf_phys(phys) : 0;
}
static void kf_tmpfs_page_free(void *p) { (void)vibeos_frame_put(kf_phys_of(p)); }
static void kf_tmpfs_page_hold(void *p) { vibeos_frame_get(kf_phys_of(p)); }
static vibeos_fsmount_t g_kf_mtmpfs_mnt;   /* mount(2)'s instance; see ks_mount */

/* /tmp is tmpfs here as in the kernel (docs/abi/ L1): the root above stores
 * whole files, as FAT does, so the handlers' real write path - at an offset,
 * with modes and links - needs the filesystem that has one. */
static vibeos_tmpfs_t g_tmpfs;
static vibeos_fsmount_t g_tmpfs_mnt;
static vibeos_fsmount_t g_procfs_mnt;
static vibeos_procfs_t g_procfs;
static vibeos_fsmount_t g_devfs_mnt;
static vibeos_fsmount_t g_sysfs_mnt;

static uint64_t g_kf_mem_extra;
void kf_set_mem_extra(uint64_t kb) { g_kf_mem_extra = kb; }

static void kf_procfs_mem(vibeos_procfs_mem_t *out) {
    out->total_kb = vibeos_frame_total() * 4ull + g_kf_mem_extra;
    out->free_kb = vibeos_frame_free_count() * 4ull;
    out->available_kb = out->free_kb;
    out->cached_kb = 0;
    out->swap_total_kb = 0;
    out->swap_free_kb = 0;
}
static int g_tmpfs_live;

static void kf_sched_reset(void);   /* below, beside the arrays it clears */

void kf_reset(void) {
    g_kf_spare = 0;
    uint32_t i;

    kf_sched_reset();
    /* A slot's tenancy only goes forward, here as on the machine: numbers that
     * began again brought back to life every futex wait an earlier test left
     * blocked, and they counted against the next one's share. */
    for (i = 0; i < KF_SLOTS; i++) {
        uint32_t seq = g_t[i].seq;

        memset(&g_t[i], 0, sizeof(g_t[i]));
        g_t[i].seq = seq;
    }
    /* The previous test's tables hold pages and descriptions: release them before
     * forgetting the process states, or every reset leaks what they held. */
    vibeos_fdtable_set_pages(kf_fd_page, kf_fd_page_free);
    for (i = 0; i < KF_PROCS; i++) {
        vibeos_fdtable_destroy(&g_ps[i].files);
    }
    /* Before the frames are forgotten: its pages are frames, and giving them
     * back to a table that has been wiped would be giving them to nobody. */
    if (g_tmpfs_live) {
        vibeos_tmpfs_destroy(&g_tmpfs);
    }
    kf_mm_reset();
    vibeos_file_reset();
    vibeos_file_set_charge(vibeos_files_charge);
    vibeos_flk_set_lock(kf_pipe_lock, kf_pipe_unlock);
    vibeos_flk_reset();
    vibeos_ptimer_set_lock(kf_pipe_lock, kf_pipe_unlock);
    vibeos_ptimer_reset();
    vibeos_sigq_set_lock(kf_pipe_lock, kf_pipe_unlock);
    vibeos_sigq_reset();
    /* A pool that is ready, as the machine's is a second after boot; a test
     * that wants the wait empties it with vibeos_random_reset. */
    vibeos_random_set_lock(kf_pipe_lock, kf_pipe_unlock);
    vibeos_random_reset();
    {
        static const uint8_t seed[32] = {0x56, 0x69, 0x62, 0x65};
        vibeos_random_add(seed, (uint32_t)sizeof(seed), 256u);
    }
    memset(g_nice, 0, sizeof(g_nice));
    g_account_ready = 0;
    vibeos_tty_reset();
    g_kbd_len = g_kbd_at = 0;
    vibeos_pipe_reset();
    memset(g_ps, 0, sizeof(g_ps));
    memset(g_kf_mm, 0, sizeof(g_kf_mm));
    memset(g_user, 0, sizeof(g_user));
    memset(g_files, 0, sizeof(g_files));
    (void)vibeos_task_table_init(KF_SLOTS);
    for (i = 0; i < KF_SLOTS; i++) {
        vibeos_task_identity_reset(&g_t[i].id);
    }
    g_cur = -1;
    g_next_pid_v = 100;
    g_kf_mem_extra = 0;
    g_ticks_v = 0;
    g_illegal = 0;
    g_user_used = 0;
    g_fault_base = g_fault_len = 0;
    g_con_len = 0;
    g_con[0] = 0;
    g_lock_depth = g_lock_bad = 0;
    g_panic_v = 0;
    g_exit_code_v = 0;
    g_net_is_up = 0;
    g_fg_pgid = 0;
    kf_share_page(-1, 0, 0);
    vibeos_pipe_set_lock(kf_pipe_lock, kf_pipe_unlock);
    vibeos_pipe_set_pages(kf_pipe_page, kf_pipe_page_free);
    /* A tmpfs a test mounted with mount(2) and left: the table is about to
     * be emptied, so the instance is free again. */
    vibeos_fs_unmount(&g_kf_mtmpfs_mnt);
    vibeos_fs_unmount(&g_root);
    (void)vibeos_fs_mount(&g_root, &g_kf_fs_ops, 0, "kf");
    /* Paths go through the mount table since docs/abi/ A4, as in the kernel. */
    vibeos_fs_set_lock(kf_pipe_lock, kf_pipe_unlock);
    vibeos_fs_detach_all();
    (void)vibeos_fs_attach("/", &g_root);
    (void)vibeos_tmpfs_init(&g_tmpfs, 2048, kf_tmpfs_page, kf_tmpfs_page_free, kf_pipe_lock,
                            kf_pipe_unlock);
    vibeos_tmpfs_set_page_hold(&g_tmpfs, kf_tmpfs_page_hold);
    g_tmpfs_live = 1;
    (void)vibeos_fs_mount(&g_tmpfs_mnt, vibeos_tmpfs_ops(), &g_tmpfs, "tmpfs");
    (void)vibeos_fs_attach("/tmp", &g_tmpfs_mnt);
    /* /proc, as in the kernel (docs/abi/ L3 step 3). */
    g_procfs.mem = kf_procfs_mem;
    g_procfs.pid_max = 4194304u;
    /* What processes there are is the personality's to say, here as there
     * (L2 step 6); the processor is a fixed one. */
    linux_procfs_bind(&g_procfs);
    memcpy(g_procfs.cpu.vendor, "FakeIntel", 10);
    memcpy(g_procfs.cpu.model_name, "Fake CPU", 9);
    g_procfs.cpu.family = 6;
    g_procfs.cpu.flags = "fpu tsc lm";
    vibeos_fs_unmount(&g_procfs_mnt);
    (void)vibeos_fs_mount(&g_procfs_mnt, vibeos_procfs_ops(), &g_procfs, "proc");
    (void)vibeos_fs_attach("/proc", &g_procfs_mnt);
    /* /dev, as in the kernel (L2 step 6). */
    vibeos_fs_unmount(&g_devfs_mnt);
    (void)vibeos_fs_mount(&g_devfs_mnt, vibeos_devfs_ops(), 0, "devtmpfs");
    (void)vibeos_fs_attach("/dev", &g_devfs_mnt);
    /* /sys, as in the kernel (DE1). */
    vibeos_fs_unmount(&g_sysfs_mnt);
    (void)vibeos_fs_mount(&g_sysfs_mnt, vibeos_sysfs_ops(), 0, "sysfs");
    vibeos_fs_set_flags(&g_sysfs_mnt, VIBEOS_MNT_RO);
    (void)vibeos_fs_attach("/sys", &g_sysfs_mnt);
    /* The personality registers its own tables: see the tests' fresh(). */
}

int kf_spawn(uint32_t pid, uint32_t sid) {
    uint32_t i, p;

    for (i = 0; i < KF_SLOTS; i++) {
        if (vibeos_task_state(i) == VIBEOS_TASK_FREE) {
            break;
        }
    }
    for (p = 0; p < KF_PROCS; p++) {
        if (g_ps[p].refs == 0u) {
            break;
        }
    }
    if (i == KF_SLOTS || p == KF_PROCS) {
        return -1;
    }
    (void)vibeos_task_transition(i, VIBEOS_TASK_SETUP, "kf_spawn");
    (void)vibeos_task_transition(i, VIBEOS_TASK_READY, "kf_spawn");
    vibeos_task_identity_reset(&g_t[i].id);
    g_t[i].id.pid = pid;
    g_t[i].id.tgid = pid;
    g_t[i].id.ppid = 1;
    g_t[i].id.pgid = pid;
    g_t[i].id.sid = sid;
    g_t[i].id.is_user = 1;
    kf_procstate_init(&g_ps[p]);
    (void)vibeos_files_std_console(&g_ps[p].files);
    g_t[i].ps = &g_ps[p];
    g_t[i].seq++;
    g_t[i].has_as = vibeos_vmspace_create(&g_t[i].as) == 0;
    return (int)i;
}

void kf_set_current(int slot) {
    if (g_cur >= 0 && vibeos_task_state((uint32_t)g_cur) == VIBEOS_TASK_RUNNING) {
        (void)vibeos_task_transition((uint32_t)g_cur, VIBEOS_TASK_READY, "kf_switch");
    }
    g_cur = slot;
    if (slot >= 0 && vibeos_task_state((uint32_t)slot) == VIBEOS_TASK_READY) {
        (void)vibeos_task_transition((uint32_t)slot, VIBEOS_TASK_RUNNING, "kf_switch");
    }
}

uint64_t kf_ualloc(uint64_t len) {
    uint64_t at = (g_user_used + 15u) & ~15ull;
    if (at + len > KF_USER_BYTES) {
        return 0;
    }
    g_user_used = at + len;
    return (uint64_t)(uintptr_t)&g_user[at];
}

void *kf_uptr(uint64_t uaddr) { return (void *)(uintptr_t)uaddr; }

void kf_next_sp(uint64_t sp) { g_next_sp_v = sp; }

static uint32_t g_fault_spared;
void kf_fault_later(uint32_t copies) { g_fault_spared = copies; }

void kf_fault(uint64_t uaddr, uint64_t len) {
    g_fault_spared = 0;
    g_fault_base = uaddr;
    g_fault_len = len;
}

static struct ks_regs g_last_frame;
const struct ks_regs *kf_last_frame(void) { return &g_last_frame; }
struct ks_regs *kf_last_frame_mut(void) { return &g_last_frame; }

long kf_call(kf_entry_t entry, uint64_t nr, uint64_t a0, uint64_t a1, uint64_t a2,
             uint64_t a3, uint64_t a4, uint64_t a5, kf_outcome_t *out) {
    uint64_t a[6];
    volatile long r = 0;
    /* What another task does during a wait may be a call too: the outer one's
     * way out is put back, or its wait could never be ended. */
    const int was_in_call = g_in_call;
    const uint32_t was_idles = g_idles;
    jmp_buf was_escape;
    int how;

    a[0] = a0; a[1] = a1; a[2] = a2; a[3] = a3; a[4] = a4; a[5] = a5;
    memset(&g_last_frame, 0, sizeof(g_last_frame));
    g_last_frame.ret = nr;
    g_last_frame.sp = g_next_sp_v;
    g_next_sp_v = 0;
    g_lock_depth = 0;
    g_idles = 0;
    memcpy(&was_escape, &g_escape, sizeof(was_escape));
    g_in_call = 1;
    how = setjmp(g_escape);
    if (how == 0) {
        r = entry(&g_last_frame, nr, a);
    }
    g_in_call = was_in_call;
    if (was_in_call) {
        memcpy(&g_escape, &was_escape, sizeof(was_escape));
        g_idles = was_idles;
    }
    if (out) {
        *out = (kf_outcome_t)how;
    }
    /* A call that escaped left its task wherever it was; put it back on the
     * core so the next call starts from a running task. */
    if (g_cur >= 0) {
        vibeos_task_state_t st = vibeos_task_state((uint32_t)g_cur);
        if (st == VIBEOS_TASK_BLOCKED) {
            (void)vibeos_task_transition((uint32_t)g_cur, VIBEOS_TASK_READY, "kf_call");
            st = VIBEOS_TASK_READY;
        }
        if (st == VIBEOS_TASK_READY) {
            (void)vibeos_task_transition((uint32_t)g_cur, VIBEOS_TASK_RUNNING, "kf_call");
        }
    }
    if (g_lock_depth != 0) {
        g_lock_bad++;
    }
    return r;
}

static void kf_escape(kf_outcome_t how) {
    if (g_in_call) {
        longjmp(g_escape, (int)how);
    }
    fprintf(stderr, "ksvc_fake: escape outside a call (%d)\n", (int)how);
}

const char *kf_console(void) { return g_con; }
int kf_lock_imbalance(void) { return g_lock_bad; }
uint64_t kf_exit_code(void) { return g_exit_code_v; }
const char *kf_panic_reason(void) { return g_panic_v; }
uint32_t kf_illegal_transitions(void) { return g_illegal; }

/* ---- the services ---------------------------------------------------------------------- */

int ks_current(void) { return g_cur; }
uint32_t ks_slots(void) { return KF_SLOTS; }
vibeos_task_t *ks_id(int slot) { return &g_t[slot].id; }
vibeos_procstate_t *ks_ps(int slot) { return g_t[slot].ps; }
void ks_set_ps(int slot, vibeos_procstate_t *ps) { g_t[slot].ps = ps; }
vibeos_image_t *ks_image(int slot) { return &g_t[slot].img; }
uint32_t ks_seq(int slot) { return g_t[slot].seq; }
/* The slot's tenancy moves on, as a thread's exit and the next tenant would
 * make it: whatever was keyed by the old one names nobody. */
void kf_retire(int slot) { g_t[slot].seq++; }
/* Linux's for every task until a test says another: the Linux calls a Windows test
 * makes to set a file up go through the same dispatch. */
static const vibeos_abi_t *g_kf_abi;
void kf_abi(const vibeos_abi_t *abi) { g_kf_abi = abi; }
const vibeos_abi_t *ks_abi(int slot) { (void)slot; return g_kf_abi ? g_kf_abi : vibeos_abi_linux(); }
uint64_t ks_cr3(int slot) { (void)slot; return 0; }
void ks_mark_ready(int slot, const char *where) { g_t[slot].ready_by = where; }
void ks_mark_aspace(int slot, const char *where) { (void)slot; (void)where; }

vibeos_lock_t *ks_sched_lock(void) { return &g_sched_lock_v; }
int ks_set_state(int slot, vibeos_task_state_t to, const char *why) {
    if (vibeos_task_transition((uint32_t)slot, to, why) != 0) {
        g_illegal++;
        return -1;
    }
    return 0;
}

int ks_task_by_pid(uint32_t pid) {
    uint32_t i;
    for (i = 0; i < KF_SLOTS; i++) {
        vibeos_task_state_t st = vibeos_task_state(i);
        if (st != VIBEOS_TASK_FREE && st != VIBEOS_TASK_SETUP && g_t[i].id.pid == pid &&
            g_t[i].id.tgid == pid) {
            return (int)i;
        }
    }
    return -1;
}

int ks_task_by_tid(uint32_t tid) {
    uint32_t i;
    for (i = 0; i < KF_SLOTS; i++) {
        vibeos_task_state_t st = vibeos_task_state(i);
        if (st != VIBEOS_TASK_FREE && st != VIBEOS_TASK_SETUP && g_t[i].id.pid == tid) {
            return (int)i;
        }
    }
    return -1;
}

int ks_task_alloc_for_user(const char *what) {
    uint32_t i;
    (void)what;
    for (i = 0; i < KF_SLOTS; i++) {
        if (vibeos_task_state(i) == VIBEOS_TASK_FREE) {
            (void)vibeos_task_transition(i, VIBEOS_TASK_SETUP, "kf_alloc");
            vibeos_task_identity_reset(&g_t[i].id);
            g_t[i].ps = 0;
            g_t[i].seq++;
            return (int)i;
        }
    }
    return -1;
}

void ks_task_release(int slot) { (void)vibeos_task_transition((uint32_t)slot, VIBEOS_TASK_FREE, "kf_release"); }
uint32_t ks_next_pid(void) { return g_next_pid_v++; }
/* Which of the two ended it: a thread alone, or its whole process. */
static int g_exit_group_v;
int kf_exit_was_group(void) { return g_exit_group_v; }
void ks_task_exit(uint64_t code) { g_exit_code_v = code; g_exit_group_v = 0; kf_escape(KF_EXITED); }
void ks_task_exit_group(uint64_t code) { g_exit_code_v = code; g_exit_group_v = 1; kf_escape(KF_EXITED); }
/* Counted, so a test can tell a process killed whole from a thread that
 * ended alone - which is all the fake can show of a group. */
static uint32_t g_kill_group_sig;
void ks_task_kill_group(uint32_t sig) {
    g_kill_group_sig = sig;
    g_exit_code_v = 128ull + sig;
    kf_escape(KF_EXITED);
}
uint32_t kf_kill_group_signal(void) {
    uint32_t s = g_kill_group_sig;
    g_kill_group_sig = 0;
    return s;
}

void ks_lock(vibeos_lock_t *l, const char *fn) { (void)fn; l->locked++; g_lock_depth++; }
static void (*g_sched_unlock_hook)(void);

void kf_on_sched_unlock(void (*fn)(void)) { g_sched_unlock_hook = fn; }

void ks_unlock(vibeos_lock_t *l) {
    if (l->locked <= 0) {
        g_lock_bad++;
        return;
    }
    l->locked--;
    g_lock_depth--;
    if (l == ks_sched_lock() && l->locked == 0 && g_sched_unlock_hook) {
        void (*fn)(void) = g_sched_unlock_hook;

        g_sched_unlock_hook = 0;   /* once, and not again from inside it */
        fn();
    }
}
/* A preemptible lock is not recursive on the machine: taking it again from
 * the task that holds it spins for ever. The fake's lock is a count and would
 * let it through, so the attempt is counted instead (v8 review, H-041: the
 * registry's g_io was taken again by a key's release). */
int g_kf_lock_reentry;
void ks_lock_preemptible(vibeos_lock_t *l) {
    if (l->locked > 0) {
        g_kf_lock_reentry++;
    }
    ks_lock(l, "preemptible");
}
void ks_unlock_preemptible(vibeos_lock_t *l) { ks_unlock(l); }
void ks_irq_off(void) {}
void ks_irq_on(void) {}

/* A timer's expiry, as the machine's hw_ptimer_fire delivers it: to the
 * process's leader, or to the thread named, and not again while the last one
 * is pending. */

static int kf_ptimer_fire(const vibeos_ptimer_fire_t *f) {
    int i, slot = -1;
    vibeos_siginfo_t why;

    for (i = 0; i < KF_SLOTS; i++) {
        if (!g_t[i].id.is_user || g_t[i].id.tgid != f->tgid ||
            vibeos_task_state((uint32_t)i) == VIBEOS_TASK_FREE) {
            continue;
        }
        if (f->to_thread ? g_t[i].id.pid == f->tid : (slot < 0 || g_t[i].id.pid == f->tgid)) {
            slot = i;
        }
    }
    if (slot < 0) {
        vibeos_mbz_hit(VIBEOS_MBZ_PTIMER_ORPHAN, f->tgid);
        return 0;
    }
    if (f->id >= 0 && (g_t[slot].id.sig_pending & (1ull << f->signo)) &&
        g_t[slot].info[f->signo].from == VIBEOS_SIG_FROM_TIMER && g_t[slot].info[f->signo].code == f->id) {
        g_t[slot].info[f->signo].status += 1 + (int32_t)f->overrun;
        return 1 + g_t[slot].info[f->signo].status;
    }
    memset(&why, 0, sizeof(why));
    why.from = f->id < 0 ? VIBEOS_SIG_FROM_KERNEL : VIBEOS_SIG_FROM_TIMER;
    why.code = f->id;
    why.status = (int32_t)f->overrun;
    why.addr = f->value;
    (void)ks_signal_send(slot, f->signo, &why);
    return 0;
}

/* The current task runs for `ticks`, in user mode or in the kernel: the clock
 * moves, the due timers fire, and the task is charged the CPU time - what the
 * machine's tick does on a core that is running it. A wait (ks_idle) charges
 * nothing, as a core that has given its task away charges it nothing. */
void kf_cpu(uint32_t ticks, int user) {
    uint32_t i;

    if (!g_account_ready) {
        (void)vibeos_account_init(KF_SLOTS, 1u);
        g_account_ready = 1;
    }
    for (i = 0; i < ticks; i++) {
        g_ticks_v++;
        vibeos_ptimer_tick(g_ticks_v, kf_ptimer_fire);
        if (g_cur >= 0 && g_t[g_cur].id.is_user) {
            vibeos_account_tick(0u, g_cur, 0, user);
            vibeos_ptimer_charge(g_t[g_cur].id.tgid, g_t[g_cur].id.pid, user, kf_ptimer_fire);
        }
    }
}

/* A wait. The clock moves one tick, so a wait with a deadline reaches it; one
 * with no deadline and nobody to wake it is reported rather than spun forever.
 * The due timers fire, as the machine's clock owner fires them. */
/* What another task does while this one waits: once, at the next wait. */
static void (*g_wait_hook)(void);
void kf_on_wait(void (*fn)(void)) { g_wait_hook = fn; }

void ks_idle(void) {
    void (*meanwhile)(void) = g_wait_hook;

    g_ticks_v++;
    if (meanwhile) {
        g_wait_hook = 0;
        meanwhile();
    }
    vibeos_ptimer_tick(g_ticks_v, kf_ptimer_fire);
    /* The machine's tick pumps the stack (hw_net_pump); loopback packets are
     * delivered there and nowhere else. */
    if (g_net_is_up) {
        vibeos_inet_poll(&g_net_v, g_ticks_v * 10u);
    }
    if (++g_idles > 5000u) {
        kf_escape(KF_BLOCKED);
    }
}
void ks_block_point(void) { kf_escape(KF_BLOCKED); }
/* One task runs here at a time, and nothing else is ever waiting for it. */
int ks_others_runnable(void) { return 0; }
void ks_wait_tick(void) { ks_idle(); }
/* One task runs here at a time: nothing to let in. */
static uint32_t g_breaths;
void ks_breathe(void) { g_breaths++; }
uint32_t kf_breaths(void) { return g_breaths; }
static uint32_t g_wakes;
void ks_wake_waiters(void) { g_wakes++; }
static uint32_t g_named;
static uint64_t g_last_name;
uint64_t kf_last_name(void) { return g_last_name; }
uint32_t kf_wakes(void) { return g_wakes + g_named; }
void ks_wait_name(uint64_t names) {
    if (g_cur >= 0) {
        g_t[g_cur].id.wait_names |= names;
    }
}
void ks_wake_name(uint64_t name) {
    uint32_t i;

    g_named++;
    g_last_name = name;
    for (i = 0; i < KF_SLOTS; i++) {
        vibeos_task_t *t = &g_t[i].id;

        if (t->wait_held == VIBEOS_WAIT_ARMED ||
            (t->wait_held == VIBEOS_WAIT_HELD && (t->wait_names == 0u || (t->wait_names & name) != 0u))) {
            t->wait_held = VIBEOS_WAIT_LET_GO;
        }
    }
}
/* A wait for an event, held as the machine holds it: nobody looks again before
 * a wake, a signal, the end, or a tenth of a second. With no end to it and
 * nothing that time will do, it is a wait to be reported, as ks_block_point's. */
static uint32_t g_marks;
uint32_t kf_marks(void) { return g_marks; }
uint32_t ks_wait_mark(void) {
    g_marks++;
    if (g_cur >= 0) {
        g_t[g_cur].id.wait_no_later = 0;
        g_t[g_cur].id.wait_names = 0;
        g_t[g_cur].id.wait_held = VIBEOS_WAIT_ARMED;
    }
    return g_wakes;
}
void ks_wait_no_later(uint64_t tick) {
    if (g_cur >= 0 && (g_t[g_cur].id.wait_no_later == 0u || tick < g_t[g_cur].id.wait_no_later)) {
        g_t[g_cur].id.wait_no_later = tick;
    }
}
static uint32_t g_cut;
uint32_t kf_waits_cut(void) { return g_cut; }
void ks_wait_event(uint32_t mark, uint64_t until) {
    uint64_t end = g_ticks_v + ks_hz() / 10u;
    uint64_t soon = g_cur >= 0 ? g_t[g_cur].id.wait_no_later : 0u;

    if (g_wakes != mark || (g_cur >= 0 && g_t[g_cur].id.wait_held == VIBEOS_WAIT_LET_GO)) {
        g_cut++;
        return;   /* something has happened already, as the machine says it */
    }
    if (g_cur >= 0) {
        g_t[g_cur].id.wait_held = VIBEOS_WAIT_HELD;
    }
    if (until == 0u && soon == 0u) {
        ks_block_point();
        return;
    }
    if (until != 0u && until < end) {
        end = until;
    }
    if (soon != 0u && soon < end) {
        end = soon;
    }
    while (g_wakes == mark && g_ticks_v < end &&
           !(g_cur >= 0 && (ks_signal_interrupts(g_cur) || g_t[g_cur].id.wait_held == VIBEOS_WAIT_LET_GO))) {
        ks_idle();
    }
}
void ks_wait_until(uint64_t tick) {
    uint64_t end = g_ticks_v + ks_hz() / 10u;

    while (g_ticks_v < tick && g_ticks_v < end && !(g_cur >= 0 && ks_signal_interrupts(g_cur))) {
        ks_idle();
    }
}
static int g_wake_between;
void kf_wake_after_look(void) { g_wake_between = 1; }
int ks_signal_interrupts(int slot) {
    if (g_wake_between) {
        g_wake_between = 0;
        ks_wake_waiters();
    }
    return (g_t[slot].id.sig_pending & ~g_t[slot].id.sig_blocked) != 0u;
}
int ks_signal_raise(int slot, uint32_t sig) {
    return ks_signal_send(slot, sig, 0);
}
/* Class, real-time priority and affinity, refused as the machine's policy
 * refuses them (kernel/sched/sched_policy.c). Four cores online. */
static uint8_t g_kf_cls[KF_SLOTS];
static uint8_t g_kf_rt[KF_SLOTS];
static uint32_t g_kf_aff[KF_SLOTS];
static uint32_t g_kf_membarriers[2];
int ks_task_set_class(int slot, vibeos_sched_class_t cls, uint32_t rt_prio) {
    if (slot < 0 || slot >= (int)KF_SLOTS || cls == VIBEOS_SCHED_KERNEL ||
        (uint32_t)cls >= (uint32_t)VIBEOS_SCHED_CLASS_COUNT ||
        (cls == VIBEOS_SCHED_REALTIME ? (rt_prio < 1u || rt_prio > 99u) : rt_prio != 0u)) {
        return -1;
    }
    g_kf_cls[slot] = (uint8_t)cls;
    g_kf_rt[slot] = (uint8_t)rt_prio;
    return 0;
}
vibeos_sched_class_t ks_task_class(int slot) {
    return g_kf_cls[slot] ? (vibeos_sched_class_t)g_kf_cls[slot] : VIBEOS_SCHED_NORMAL;
}
uint32_t ks_task_rt_prio(int slot) { return g_kf_rt[slot]; }
uint32_t ks_class_quantum(vibeos_sched_class_t cls) { return vibeos_sched_policy_quantum(cls); }
uint32_t ks_task_affinity(int slot) { return g_kf_aff[slot]; }
int ks_task_set_affinity(int slot, uint32_t mask) { g_kf_aff[slot] = mask; return 0; }
uint32_t ks_cpus_online_mask(void) { return 0xFu; }
int ks_cpu_running(uint32_t cpu) { return cpu == 0u ? g_cur : -1; }
void ks_membarrier(int global) { g_kf_membarriers[global ? 1 : 0]++; }
uint32_t kf_membarriers(int global) { return g_kf_membarriers[global ? 1 : 0]; }
static void kf_sched_reset(void) {
    memset(g_kf_cls, 0, sizeof(g_kf_cls));
    memset(g_kf_rt, 0, sizeof(g_kf_rt));
    memset(g_kf_aff, 0, sizeof(g_kf_aff));
    memset(g_kf_membarriers, 0, sizeof(g_kf_membarriers));
}
/* The scheduler's nice, per slot, as the machine's policy keeps it. */
int ks_task_nice(int slot) { return g_nice[slot]; }
int ks_task_set_nice(int slot, int nice) {
    if (nice < -20 || nice > 19) {
        return -1;
    }
    g_nice[slot] = nice;
    return 0;
}
/* As the machine: a pending signal keeps its first reason, and one that is
 * ignored and not blocked is dropped. */
int ks_signal_send(int slot, uint32_t sig, const vibeos_siginfo_t *info) {
    /* As the machine: a task with no process state left is exiting, and
     * takes no signal. */
    if (sig == 0u || sig > VIBEOS_SIG_MAX || !g_t[slot].ps) {
        return -1;
    }
    /* As the machine: only SIGCONT and SIGKILL end a stop; SIGCONT ends the
     * process's, says so to the parent's wait, and drops pending stops. */
    if (sig == VIBEOS_SIGCONT || sig == VIBEOS_SIGKILL) {
        g_t[slot].id.signal_stopped = 0;
    }
    if (sig == VIBEOS_SIGCONT) {
        int i;
        for (i = 0; i < KF_SLOTS; i++) {
            if (g_t[i].ps && g_t[i].id.tgid == g_t[slot].id.tgid && g_t[i].id.nt_suspend == 0u) {
                g_t[i].id.signal_stopped = 0;
                g_t[i].id.stop_taken = 0;
                g_t[i].id.sig_pending &= ~((1ull << VIBEOS_SIGSTOP) | (1ull << VIBEOS_SIGTSTP) |
                                           (1ull << VIBEOS_SIGTTIN) | (1ull << VIBEOS_SIGTTOU));
                if (g_t[i].id.pid == g_t[i].id.tgid && g_t[i].id.stop_sig != 0u) {
                    g_t[i].id.stop_sig = 0;
                    g_t[i].id.stop_report = VIBEOS_STOP_REPORT_CONTINUED;
                }
            }
        }
    }
    if (sig != VIBEOS_SIGKILL && sig != VIBEOS_SIGSTOP && g_t[slot].ps &&
        g_t[slot].ps->sig_handler[sig] == SIG_IGN_ADDR &&
        (g_t[slot].id.sig_blocked & (1ull << sig)) == 0u) {
        return 0;
    }
    if ((g_t[slot].id.sig_pending & (1ull << sig)) != 0u) {
        /* As the machine: a real-time one goes behind it. */
        return sig >= VIBEOS_SIG_RT_FIRST && vibeos_sigq_add(slot, sig, info) != 0 ? VIBEOS_SIGNAL_NO_ROOM : 0;
    }
    vibeos_sigq_drop(slot, 1ull << sig);
    {
        memset(&g_t[slot].info[sig], 0, sizeof(g_t[slot].info[sig]));
        if (info) {
            g_t[slot].info[sig] = *info;
        }
        g_t[slot].id.sig_pending |= 1ull << sig;
    }
    return 0;
}
/* What happens on another core just after a signal is taken, once. */
static void (*g_after_take)(int slot);
void kf_after_take(void (*fn)(int slot)) { g_after_take = fn; }

int ks_signal_take(int slot, uint32_t sig, vibeos_siginfo_t *out) {
    void (*after)(int) = g_after_take;

    if (sig == 0u || sig > VIBEOS_SIG_MAX || (g_t[slot].id.sig_pending & (1ull << sig)) == 0u) {
        return 0;
    }
    if (out) {
        *out = g_t[slot].info[sig];
    }
    if (!vibeos_sigq_take(slot, sig, &g_t[slot].info[sig])) {
        g_t[slot].id.sig_pending &= ~(1ull << sig);
    }
    if (ks_signal_default_stops(sig)) {
        g_t[slot].id.stop_taken = 1;
    }
    g_after_take = 0;
    if (after) {
        after(slot);
    }
    return 1;
}
const vibeos_siginfo_t *kf_siginfo(int slot, uint32_t sig) { return &g_t[slot].info[sig]; }
int ks_signal_default_stops(uint32_t sig) {
    return sig == VIBEOS_SIGSTOP || sig == VIBEOS_SIGTSTP || sig == VIBEOS_SIGTTIN || sig == VIBEOS_SIGTTOU;
}
int ks_signal_default_kills(uint32_t sig) {
    return !(sig == VIBEOS_SIGCHLD || sig == VIBEOS_SIGCONT || sig == VIBEOS_SIGWINCH || ks_signal_default_stops(sig));
}
/* As the machine (hw_group_stop): the first thread to stop records it on the
 * leader for the parent's wait. The fake has no orphaned groups - every
 * process's parent is in the test's session - and one thread to stop. */
int ks_group_stop(int slot, uint32_t sig) {
    int i;

    if (!g_t[slot].id.stop_taken) {
        return 0;   /* as the machine: continued since it was taken */
    }
    g_t[slot].id.stop_taken = 0;
    for (i = 0; i < KF_SLOTS; i++) {
        if (g_t[i].ps && g_t[i].id.pid == g_t[slot].id.tgid && g_t[i].id.stop_sig == 0u) {
            g_t[i].id.stop_sig = (uint8_t)sig;
            g_t[i].id.stop_report = VIBEOS_STOP_REPORT_STOPPED;
        }
    }
    return 1;
}

int ks_stop_self(int slot, int alone) {
    int i;

    if ((g_t[slot].id.sig_pending & (1ull << VIBEOS_SIGKILL)) || (alone && g_t[slot].id.nt_suspend == 0u)) {
        return 0;
    }
    for (i = 0; i < KF_SLOTS; i++) {
        if (!alone && g_t[i].ps && g_t[i].id.pid == g_t[slot].id.tgid && g_t[i].id.stop_sig == 0u) {
            return 0;
        }
    }
    g_t[slot].id.signal_stopped = 1;
    (void)ks_set_state(slot, VIBEOS_TASK_BLOCKED, __func__);
    return 1;
}

void ks_thread_unsuspend(int slot) {
    int i, stopped = 0;

    if (g_t[slot].info[VIBEOS_SIGSTOP].from == VIBEOS_SIG_FROM_SUSPEND) {
        g_t[slot].id.sig_pending &= ~(1ull << VIBEOS_SIGSTOP);
    }
    for (i = 0; i < KF_SLOTS; i++) {
        stopped |= g_t[i].ps && g_t[i].id.pid == g_t[slot].id.tgid && g_t[i].id.stop_sig != 0u;
    }
    if (g_t[slot].id.signal_stopped && !stopped) {
        g_t[slot].id.signal_stopped = 0;
        (void)ks_set_state(slot, VIBEOS_TASK_READY, __func__);
    }
}

uint64_t ks_ticks(void) { return g_ticks_v; }
int ks_boot_slot(void) { return 1; }
uint32_t ks_keyboard_layout(int set) {
    static uint32_t layout = 1;

    layout = set >= 0 ? (uint32_t)set : layout;
    return layout;
}
uint32_t ks_hz(void) { return 100u; }
/* A wall clock well past zero, so a realtime reading that forgot it, or an
 * absolute deadline that forgot to take it off again, is off by years rather
 * than by nothing: 2026-11-10T00:00:00Z at tick 0. */
/* It returns, which the machine's does not: the test looks at what was asked. */
int g_kf_power = -1;
void ks_power(int how) { g_kf_power = how; }

uint8_t g_kf_palette[48];
int g_kf_no_screen;
uint32_t g_kf_screen[KF_SCREEN_H][KF_SCREEN_W];
int g_kf_lent;
int ks_screen_size(uint32_t *w, uint32_t *h) {
    *w = KF_SCREEN_W;
    *h = KF_SCREEN_H;
    return g_kf_no_screen ? -1 : 0;
}
void ks_screen_lend(int on) { g_kf_lent = on; }
void ks_screen_draw(uint32_t x, uint32_t y, const uint32_t *px, uint32_t n) {
    if (g_kf_lent && y < KF_SCREEN_H && x < KF_SCREEN_W && n <= KF_SCREEN_W - x) {
        memcpy(&g_kf_screen[y][x], px, n * sizeof(*px));
    }
}
int ks_console_palette(const uint8_t *set, uint8_t *get) {
    if (g_kf_no_screen) {
        return -1;
    }
    if (get) {
        memcpy(get, g_kf_palette, sizeof(g_kf_palette));
    }
    if (set) {
        memcpy(g_kf_palette, set, sizeof(g_kf_palette));
    }
    return 0;
}

uint64_t ks_wall_base_ticks(void) { return 1762732800ull * 100u; }

static int kf_in_user(uint64_t base, uint64_t len) {
    uint64_t lo = (uint64_t)(uintptr_t)g_user;
    return base >= lo && len <= KF_USER_BYTES && base - lo <= KF_USER_BYTES - len;
}

int ks_user_ok(uint64_t base, uint64_t len, int write) {
    if (kf_mm_va(base)) {
        /* A mapped range: every page present and reachable from ring 3, and
         * for a store writable or copy-on-write - which a store resolves. */
        uint64_t va, end = base + (len == 0u ? 1u : len);
        if (g_cur < 0 || !g_t[g_cur].has_as || end < base || end > KF_MM_HI) {
            return 0;
        }
        for (va = base & ~0xFFFull; va < end; va += 4096ull) {
            uint64_t *e = vibeos_vmspace_entry(&g_t[g_cur].as, va);
            if ((!e || *e == 0u) && kf_demand(va, write, 0)) {
                continue;   /* untouched, and the fault would make it */
            }
            if (!e || !(*e & KF_PTE_PRESENT) || !(*e & KF_PTE_USER) ||
                (write && !(*e & (KF_PTE_WRITE | KF_PTE_COW)))) {
                return 0;
            }
        }
        return 1;
    }
    return kf_in_user(base, len == 0u ? 1u : len);
}
/* An address a program may own: the arena, or the window the mapped memory
 * lives in - as the machine accepts any user address, mapped or not. */
int ks_user_addr_ok(uint64_t va) { return va == 0u ? 0 : kf_in_user(va, 1u) || kf_mm_va(va); }
int ks_user_range_why(uint64_t va, uint64_t len, int write, uint32_t *why) {
    int ok = ks_user_ok(va, len, write);
    *why = ok ? 0u : 3u;
    return ok;
}
const char *ks_user_range_why_name(uint32_t why) { return why ? "outside_user_arena" : "ok"; }

static int kf_faults(const void *p, uint64_t n) {
    uint64_t a = (uint64_t)(uintptr_t)p;
    if (!g_fault_len || a >= g_fault_base + g_fault_len || a + n <= g_fault_base) {
        return 0;
    }
    if (g_fault_spared != 0u) {
        g_fault_spared--;
        return 0;
    }
    return 1;
}

/* A copy to or from user memory made while the caller holds its own
 * address-space lock. On the machine such a store can fault into a path that
 * takes that lock - a stack page not yet grown - and retry for ever (mincore,
 * external review 2026-10-07). Here nothing faults, so the rule is counted
 * instead and the tests require zero. */
static uint32_t g_uaccess_under_mm;
uint32_t kf_uaccess_under_mm(void) { return g_uaccess_under_mm; }

/* Could a store here fault? A page of the mapped window that is present cannot
 * - mmap fills the pages it has just mapped from the file, under the lock, and
 * that is safe - but one that is not, or the arena, which stands for memory
 * nobody's tables describe (a program's stack among it), can. */
static int kf_could_fault(uint64_t va, uint64_t len) {
    uint64_t p;

    if (kf_in_user(va, len)) {
        return 1;
    }
    if (!kf_mm_va(va) || g_cur < 0 || !g_t[g_cur].has_as) {
        return 0;
    }
    for (p = va & ~0xFFFull; p < va + len; p += 4096ull) {
        uint64_t *e = vibeos_vmspace_entry(&g_t[g_cur].as, p);
        if (!e || !(*e & KF_PTE_PRESENT)) {
            return 1;
        }
    }
    return 0;
}

int vibeos_uaccess_copy(void *dst, const void *src, uint64_t len) {
    uint64_t d = (uint64_t)(uintptr_t)dst, s = (uint64_t)(uintptr_t)src, done = 0;

    if (g_cur >= 0 && g_t[g_cur].ps && g_t[g_cur].ps->mm->mm_busy && len != 0u &&
        (kf_could_fault(d, len) || kf_could_fault(s, len))) {
        g_uaccess_under_mm++;
    }
    if (kf_faults(dst, len) || kf_faults(src, len)) {
        return -1;
    }
    if (!kf_mm_va(d) && !kf_mm_va(s)) {
        memmove(dst, src, (size_t)len);
        return 0;
    }
    /* One side is a mapped address: a page at a time, through the tables. */
    while (done < len) {
        uint64_t n = len - done, room;
        uint8_t *dp = kf_mm_va(d + done) ? kf_mm_ptr(d + done, 1) : (uint8_t *)(uintptr_t)(d + done);
        const uint8_t *sp = kf_mm_va(s + done) ? kf_mm_ptr(s + done, 0)
                                               : (const uint8_t *)(uintptr_t)(s + done);
        if (!dp || !sp) {
            return -1;
        }
        if (kf_mm_va(d + done) && (room = 4096ull - ((d + done) & 0xFFFull)) < n) {
            n = room;
        }
        if (kf_mm_va(s + done) && (room = 4096ull - ((s + done) & 0xFFFull)) < n) {
            n = room;
        }
        memmove(dp, sp, (size_t)n);
        done += n;
    }
    return 0;
}

/* What the program itself can read and write: ring 3's view. */
int kf_peek(uint64_t va, void *out, uint64_t n) {
    int r;
    g_copy_ring3 = 1;
    r = vibeos_uaccess_copy(out, (const void *)(uintptr_t)va, n);
    g_copy_ring3 = 0;
    return r;
}

int kf_poke(uint64_t va, const void *in, uint64_t n) {
    int r;
    g_copy_ring3 = 1;
    r = vibeos_uaccess_copy((void *)(uintptr_t)va, in, n);
    g_copy_ring3 = 0;
    return r;
}

/* mount(2) and umount2(2) (F2 step 6), as the machine answers them: one
 * tmpfs instance to give out beyond /tmp, /proc and /dev already mounted,
 * no volumes. The same errnos as hw_mount_one. */
static vibeos_tmpfs_t g_kf_mtmpfs;
static vibeos_fsmount_t g_kf_mtmpfs_mnt;

int ks_mount(const vibeos_mounttab_entry_t *e) {
    if (e->is_volume || strcmp(e->what, "boot") == 0) {
        return -VIBEOS_ENOENT;
    }
    if (strcmp(e->type, "proc") == 0 || strcmp(e->type, "devtmpfs") == 0 || strcmp(e->type, "sysfs") == 0) {
        return -VIBEOS_EBUSY;   /* the one instance is mounted already */
    }
    if (strcmp(e->type, "tmpfs") != 0) {
        return -VIBEOS_ENODEV;
    }
    if (vibeos_fs_is_mounted(&g_kf_mtmpfs_mnt)) {
        return -VIBEOS_ENOMEM;
    }
    if (vibeos_tmpfs_init(&g_kf_mtmpfs, e->size_kib ? vibeos_mounttab_pages(e->size_kib) : 256u, kf_tmpfs_page,
                          kf_tmpfs_page_free, kf_pipe_lock, kf_pipe_unlock) != 0 ||
        vibeos_fs_mount(&g_kf_mtmpfs_mnt, vibeos_tmpfs_ops(), &g_kf_mtmpfs, "tmpfs") != 0) {
        return -VIBEOS_ENOMEM;
    }
    if (e->mode) {
        vibeos_tmpfs_set_root_mode(&g_kf_mtmpfs, e->mode);
    }
    vibeos_tmpfs_set_page_hold(&g_kf_mtmpfs, kf_tmpfs_page_hold);
    vibeos_fs_set_flags(&g_kf_mtmpfs_mnt, e->options);
    if (vibeos_fs_attach(e->at, &g_kf_mtmpfs_mnt) != 0) {
        vibeos_fs_unmount(&g_kf_mtmpfs_mnt);
        vibeos_tmpfs_destroy(&g_kf_mtmpfs);
        return -VIBEOS_EBUSY;
    }
    return 0;
}

int ks_umount(const char *path) {
    vibeos_fsmount_t *mnt = 0;
    const char *tail = 0;
    int r;

    if (vibeos_fs_resolve(path, &mnt, &tail) != 0 || *tail != 0) {
        mnt = 0;
    }
    r = vibeos_fs_umount(path);
    r = r == -VIBEOS_EAGAIN ? -VIBEOS_EBUSY : r;   /* the machine waits first */
    if (r == 0 && mnt == &g_kf_mtmpfs_mnt) {
        vibeos_fs_unmount(mnt);
        vibeos_tmpfs_destroy(&g_kf_mtmpfs);
    }
    return r;
}

int ks_copy_user_string(uint64_t uptr, char *dst, int max) {
    int i;
    for (i = 0; i < max - 1; i++) {
        if (!ks_user_ok(uptr + (uint64_t)i, 1, 0) ||
            vibeos_uaccess_copy(&dst[i], (const void *)(uintptr_t)(uptr + (uint64_t)i), 1u) != 0) {
            return -1;
        }
        if (dst[i] == 0) {
            return 0;
        }
    }
    dst[max - 1] = 0;
    return 0;
}

void ks_mm_lock(vibeos_procstate_t *ps) { ps->mm->mm_busy = 1u; }
uint64_t ks_mm_lock_exiting(vibeos_procstate_t *ps) {
    ks_mm_lock(ps);
    return 0;
}
void ks_mm_unlock_exiting(vibeos_procstate_t *ps, uint64_t was) {
    (void)was;
    ks_mm_unlock(ps);
}
/* A lock already held is one the fake would wait on for ever: the caller
 * is told what a signal would tell it on the machine (M-316). */
int ks_mm_lock_other(vibeos_procstate_t *ps) {
    if (ps->mm->mm_busy) {
        return -VIBEOS_EINTR;
    }
    ps->mm->mm_busy = 1u;
    return 0;
}
/* What a sibling thread does the instant the address-space lock is released:
 * the test's to supply, fired once. A fork that reads the parent's state after
 * letting go of the lock reads what this left (M-078). */
static void (*g_mm_unlock_hook)(vibeos_procstate_t *ps);
void kf_on_mm_unlock(void (*fn)(vibeos_procstate_t *ps)) { g_mm_unlock_hook = fn; }
void ks_mm_unlock(vibeos_procstate_t *ps) {
    void (*fn)(vibeos_procstate_t *) = g_mm_unlock_hook;

    ps->mm->mm_busy = 0u;
    if (fn) {
        g_mm_unlock_hook = 0;
        fn(ps);
    }
}
vibeos_vmspace_t ks_vm(int slot) {
    vibeos_vmspace_t v;
    memset(&v, 0, sizeof(v));
    return g_t[slot].has_as ? g_t[slot].as : v;
}
/* The page a region promises at `va`, in `slot`'s address space or the held one
 * `v`: a mapped file's bytes (M-264), zeros otherwise - the fake kernel runs no
 * program images, so a region of one gets what ks_map_anon would make. */
static int kf_page(int slot, vibeos_vmspace_t *v, const vibeos_mm_t *mm, const vibeos_vma_t *r, uint64_t va) {
    vibeos_vmspace_t own = v ? *v : ks_vm(slot);
    const uint64_t page = va & ~0xFFFull;
    uint64_t *e;

    if ((v ? ks_vm_map_anon(v, page, r->prot) : ks_map_anon(slot, page, r->prot)) != 0) {
        return -1;
    }
    if (!vibeos_umem_of_file(r)) {
        return 0;
    }
    e = vibeos_vmspace_entry(&own, page);
    if (!e || vibeos_umem_file_page(mm, r, page, kf_phys(*e & KF_PTE_ADDR)) <= 0) {
        (void)vibeos_vmspace_unmap(&own, page);
        return -1;
    }
    vibeos_umem_file_page_made(&own, r, page);
    return 0;
}

int ks_demand_fill(int slot, uint64_t va) {
    const vibeos_vma_t *r = g_t[slot].ps ? vibeos_vma_find(&g_t[slot].ps->mm->vmas, va) : 0;

    return r ? kf_page(slot, 0, g_t[slot].ps->mm, r, va) : -1;
}

/* One fresh zeroed page at `va`, as the architecture maps one: the frame is
 * allocated, mapped - the mapping takes its own reference - and the
 * allocation's reference given back. */
int ks_map_anon(int slot, uint64_t va, vibeos_prot_t prot) {
    uint64_t phys;

    if (!g_t[slot].has_as || (phys = vibeos_frame_alloc(VIBEOS_FRAME_ALLOCATED)) == 0u) {
        return -1;
    }
    memset(kf_phys(phys), 0, 4096u);
    if (vibeos_vmspace_map(&g_t[slot].as, va, phys, prot) != 0) {
        (void)vibeos_frame_put(phys);
        return -1;
    }
    (void)vibeos_frame_put(phys);
    return 0;
}
int ks_map_page_vm(vibeos_vmspace_t *v, uint64_t va, void *page, vibeos_prot_t prot) {
    return vibeos_vmspace_map(v, va, kf_phys_of(page), prot) == 0 ? 0 : -1;
}
void ks_low_arena(uint64_t *lo, uint64_t *hi) {
    *lo = KF_LOW_LO;
    *hi = KF_LOW_HI;
}
int ks_map_page(int slot, uint64_t va, void *page, vibeos_prot_t prot) {
    return g_t[slot].has_as && vibeos_vmspace_map(&g_t[slot].as, va, kf_phys_of(page), prot) == 0
               ? 0 : -1;
}
void ks_page_unhold(void *page) { (void)vibeos_frame_put(kf_phys_of(page)); }
/* Two at a time and the second first: pages handed out one after another are not
 * neighbours, as on a machine that has been running. */
void *ks_shared_page(void) {
    void *page = g_kf_spare;

    g_kf_spare = 0;
    if (!page) {
        page = kf_tmpfs_page();
        g_kf_spare = page;
        page = page ? kf_tmpfs_page() : 0;
    }
    return page ? memset(page, 0, 4096) : 0;
}
void ks_page_hold(void *page) { kf_tmpfs_page_hold(page); }
int ks_map_user_pages(int slot, uint64_t va, uint64_t pages) {
    uint64_t i;
    for (i = 0; i < pages; i++) {
        if (ks_map_anon(slot, va + i * 4096ull,
                        (vibeos_prot_t)(VIBEOS_PROT_READ | VIBEOS_PROT_WRITE | VIBEOS_PROT_USER)) != 0) {
            return -1;
        }
    }
    return 0;
}
/* Where a program may put a mapping it names the address of. */
int ks_user_fixed_ok(uint64_t base, uint64_t len) {
    return base >= KF_MM_LO && len <= KF_MM_HI - KF_MM_LO && base <= KF_MM_HI - len;
}
void ks_tlb_drain(void) {}
void ks_tlb_flush_page(uint64_t va) { (void)va; }
/* Pages a test says are shared (kf_share_page): the fake has no page tables,
 * so this is the whole of what ks_pageinfo knows - enough for a shared futex,
 * which asks which frame a word is on and nothing else. */
static struct {
    int slot;
    uint64_t page;
    uint64_t frame;
} g_shared_pages[8];
static uint32_t g_shared_count;

void kf_share_page(int slot, uint64_t va, uint64_t frame) {
    if (slot < 0) {
        g_shared_count = 0;
        return;
    }
    if (g_shared_count < 8u) {
        g_shared_pages[g_shared_count].slot = slot;
        g_shared_pages[g_shared_count].page = va & ~0xfffull;
        g_shared_pages[g_shared_count].frame = frame;
        g_shared_count++;
    }
}

static uint64_t g_kf_kernel_page;

void kf_kernel_page(uint64_t va) {
    g_kf_kernel_page = va & ~0xfffull;
}

void ks_pageinfo(int slot, uint64_t va, vibeos_pageinfo_t *out) {
    uint32_t i;

    memset(out, 0, sizeof(*out));
    if (g_kf_kernel_page != 0u && (va & ~0xfffull) == g_kf_kernel_page) {
        out->frame = 5u;
        out->flags = VIBEOS_PAGE_PRESENT | VIBEOS_PAGE_WRITE;
        out->owners = 1u;
        out->first_word = 0x6b65726e656c2121ull;
        return;
    }
    for (i = 0; i < g_shared_count; i++) {
        if (g_shared_pages[i].slot == slot && g_shared_pages[i].page == (va & ~0xfffull)) {
            out->frame = g_shared_pages[i].frame;
            out->flags = VIBEOS_PAGE_PRESENT | VIBEOS_PAGE_WRITE | VIBEOS_PAGE_USER | VIBEOS_PAGE_SHARED;
            out->owners = 2u;
        }
    }
}
static uint32_t g_page_allocs;
uint32_t kf_page_allocs(void) { return g_page_allocs; }
void *ks_page_alloc(void) { g_page_allocs++; return malloc(4096); }
void ks_page_free(void *page, const char *why) { (void)why; free(page); }
uint64_t ks_heap_base(void) { return 0x10000000ull; }
uint64_t ks_mmap_base(void) { return 0x20000000ull; }
uint64_t ks_user_top(void) { return KF_MM_HI; }
uint64_t ks_stack_bytes(void) { return 16384ull; }

vibeos_procstate_t *ks_procstate_new(void) {
    uint32_t p;
    for (p = 0; p < KF_PROCS; p++) {
        if (g_ps[p].refs == 0u) {
            kf_procstate_init(&g_ps[p]);
            g_ps[p].files_users = 1u;
            return &g_ps[p];
        }
    }
    return 0;
}
void ks_procstate_put(vibeos_procstate_t *ps) {
    if (ps && ps->refs) {
        /* As the architecture's: the last reference closes a table nobody left. */
        if (ps->refs == 1u) {
            vibeos_fdtable_destroy(&ps->files);
            kf_mm_put(ps->mm);
            ps->mm = 0;
        }
        ps->refs--;
    }
}
int ks_fork_aspace(int child, int parent) {
    if (!g_t[parent].has_as || vibeos_vmspace_create(&g_t[child].as) != 0) {
        return -1;
    }
    g_t[child].has_as = 1;
    if (vibeos_vmspace_clone_cow(&g_t[child].as, &g_t[parent].as) != 0) {
        (void)vibeos_vmspace_destroy(&g_t[child].as);
        g_t[child].has_as = 0;
        return -1;
    }
    return 0;
}
void ks_share_aspace(int child, int parent) {
    g_t[child].as = g_t[parent].as;
    g_t[child].has_as = g_t[parent].has_as;
}
void ks_unshare_aspace(int slot) { g_t[slot].has_as = 0; }
void ks_set_user_sp(int slot, uint64_t sp) { g_t[slot].user_sp = sp; }
uint64_t kf_user_sp(int slot) { return g_t[slot].user_sp; }

int ks_task_start_win64(int slot, uint64_t ip, uint64_t sp, uint64_t a0, uint64_t a1, uint64_t a2) {
    if (!ks_user_addr_ok(ip) || !ks_user_addr_ok(sp)) {
        return -1;
    }
    g_t[slot].start[0] = ip;
    g_t[slot].start[1] = sp;
    g_t[slot].start[2] = a0;
    g_t[slot].start[3] = a1;
    g_t[slot].start[4] = a2;
    return 0;
}

const uint64_t *kf_task_start(int slot) { return g_t[slot].start; }
/* Through the child's own tables, as the machine's does. */
int ks_poke_u32(int slot, uint64_t va, uint32_t val) {
    int saved = g_cur, r;

    g_cur = slot;
    r = vibeos_uaccess_copy((void *)(uintptr_t)va, &val, 4u);
    g_cur = saved;
    return r;
}
/* Pins are counted, not enforced: the fake has no exit racing the walk, and a
 * test asks that every pin was given back. */
int g_kf_aspace_pins;
int ks_thread_regs_of(int child, int slot, uint32_t seq, const ks_regs_t *frame, uint64_t stack) {
    if (g_t[slot].seq != seq || vibeos_task_state((uint32_t)slot) == VIBEOS_TASK_FREE ||
        vibeos_task_state((uint32_t)slot) == VIBEOS_TASK_ZOMBIE) {
        return -1;
    }
    ks_thread_regs(child, slot, frame, stack, 0u);
    return 0;
}
int ks_aspace_pin(int slot, uint32_t seq, vibeos_vmspace_t *out) {
    if (g_t[slot].seq != seq || !g_t[slot].has_as || vibeos_task_state((uint32_t)slot) == VIBEOS_TASK_FREE ||
        vibeos_task_state((uint32_t)slot) == VIBEOS_TASK_ZOMBIE) {
        return -1;
    }
    *out = g_t[slot].as;
    g_kf_aspace_pins++;
    return 0;
}
void ks_aspace_unpin(int pin) {
    (void)pin;
    g_kf_aspace_pins--;
}
int ks_vm_copy(vibeos_vmspace_t *v, uint64_t va, void *buf, uint32_t len, int write) {
    uint64_t *e = vibeos_vmspace_entry(v, va & ~0xFFFull);
    uint64_t need = KF_PTE_PRESENT | KF_PTE_USER | (write ? KF_PTE_WRITE : 0u);
    uint8_t *page;

    if (len == 0u || (va & 0xFFFull) + len > 4096u) {
        return -1;
    }
    if (!e || (*e & need) != need) {
        if (!write || vibeos_vmspace_fault(v, va & ~0xFFFull, 1) != 1 ||
            !(e = vibeos_vmspace_entry(v, va & ~0xFFFull)) || (*e & need) != need) {
            return -1;
        }
    }
    page = (uint8_t *)kf_phys(*e & KF_PTE_ADDR);
    if (write) {
        *e |= 1ull << 6;
        memcpy(page + (va & 0xFFFull), buf, len);
    } else {
        memcpy(buf, page + (va & 0xFFFull), len);
    }
    return 0;
}
/* The fake has no swap: a demand region of a file gives what ks_demand_fill
 * does. */
int ks_vm_bring_in(vibeos_vmspace_t *v, const vibeos_mm_t *mm, const vibeos_vma_t *r, uint64_t va) {
    const uint64_t *e = vibeos_vmspace_entry(v, va & ~0xFFFull);

    if (r && r->backing == VIBEOS_BACKING_FILE && r->state == VIBEOS_VMA_DEMAND && (!e || *e == 0u)) {
        return kf_page(-1, v, mm, r, va);
    }
    return 0;
}
int ks_vm_map_anon(vibeos_vmspace_t *v, uint64_t va, vibeos_prot_t prot) {
    uint64_t phys = vibeos_frame_alloc(VIBEOS_FRAME_ALLOCATED);

    if (phys == 0u) {
        return -1;
    }
    memset(kf_phys(phys), 0, 4096u);
    if (vibeos_vmspace_map(v, va, phys, prot) != 0) {
        (void)vibeos_frame_put(phys);
        return -1;
    }
    (void)vibeos_frame_put(phys);
    return 0;
}
void ks_drop_aspace(int slot) {
    if (g_t[slot].has_as) {
        (void)vibeos_vmspace_destroy(&g_t[slot].as);
        g_t[slot].has_as = 0;
    }
}
static int g_kf_kstacks;   /* stacks given and not given back */
int ks_alloc_kstack(int slot) { (void)slot; g_kf_kstacks++; return 0; }
void ks_free_kstack(int slot) { (void)slot; g_kf_kstacks--; }
int kf_kstacks(void) { return g_kf_kstacks; }
void ks_fork_regs(int child, int parent, const ks_regs_t *frame) {
    (void)frame;
    g_t[child].img = g_t[parent].img;
    g_t[child].tls = g_t[parent].tls;
    g_t[child].gs = g_t[parent].gs;
}
void ks_thread_regs(int child, int parent, const ks_regs_t *frame, uint64_t stack, uint64_t tls) {
    (void)frame; (void)stack;
    g_t[child].img = g_t[parent].img;
    /* The same tables, as the machine shares them: a thread made in another
     * process (W7 step 2) has to be seen running in that one's memory. */
    g_t[child].as = g_t[parent].as;
    g_t[child].has_as = g_t[parent].has_as;
    g_t[child].tls = tls;
    g_t[child].gs = g_t[parent].gs;
}

static uint8_t g_exec_buf[VIBEOS_EXEC_LANES][4096];
static uint32_t g_exec_busy;     /* a bit a lane */
int kf_exec_lanes_busy(void) { return (int)g_exec_busy; }
/* As the machine: the first free one. With none free a real exec waits; here
 * there is nobody to wait for, so it is a test's mistake. */
int ks_exec_enter(void) {
    int i;

    for (i = 0; i < VIBEOS_EXEC_LANES; i++) {
        if (!(g_exec_busy & (1u << i))) {
            g_exec_busy |= 1u << i;
            return i;
        }
    }
    abort();
}
void ks_exec_leave(int lane) { g_exec_busy &= ~(1u << lane); }
/* Run once, between execve's look at the program and its reading of it. */
void (*kf_exec_between)(void);
uint8_t *ks_exec_buffer(int lane, uint32_t *cap) {
    void (*fn)(void) = kf_exec_between;

    kf_exec_between = 0;
    if (fn) {
        fn();
    }
    *cap = sizeof(g_exec_buf[lane]);
    return g_exec_buf[lane];
}
long ks_read_file_node(vibeos_fsmount_t *mnt, const char *path, const vibeos_fs_node_t *node, void *buf,
                       uint32_t cap, uint32_t *out_id) {
    uint32_t want = (uint32_t)(node->size < cap ? node->size : cap);
    long got = mnt ? vibeos_fs_read_at(mnt, node, 0, buf, want) : kf_fs_read_at(0, node, 0, buf, want);

    (void)path;
    *out_id = 0;
    return got < 0 ? -1 : (long)node->size;
}
/* What the check recorded for the loader (M-163), for the tests to read. */
char kf_exec_interp_path[256];
uint64_t kf_exec_interp_id;
int kf_exec_interp_set;
void ks_exec_interp_resolved(int lane, const char *path, uint64_t node_id, const void *mnt) {
    (void)mnt; (void)lane;
    kf_exec_interp_set = path != 0;
    kf_exec_interp_path[0] = 0;
    if (path) {
        strncpy(kf_exec_interp_path, path, sizeof(kf_exec_interp_path) - 1u);
        kf_exec_interp_path[sizeof(kf_exec_interp_path) - 1u] = 0;
    }
    kf_exec_interp_id = node_id;
}
long ks_read_file_cached(const char *path, void *buf, uint32_t cap, uint32_t *out_id) {
    vibeos_fs_node_t n;
    vibeos_fsmount_t *mnt = 0;
    const char *tail = 0;

    *out_id = 0;
    /* Through the mount table, as the machine's reader goes: until H-044 this
     * read the fake's own volume only, so a program in /tmp could not be
     * exec'd at all and an exec check there could not be tested. */
    if (vibeos_fs_resolve(path, &mnt, &tail) == 0 && mnt && tail && path[0] == '/' && path[1] &&
        vibeos_fs_lookup(mnt, tail, &n) == 0 && !n.is_dir) {
        uint64_t size = n.size;
        long got = vibeos_fs_read_at(mnt, &n, 0, buf, (uint32_t)(size < cap ? size : cap));

        return got < 0 ? -1 : (long)size;
    }
    if (kf_fs_lookup(0, path, &n) != 0) {
        return -1;
    }
    return kf_fs_read_at(0, &n, 0, buf, cap);
}
/* PE images (W2): parsed from the fake's filesystem like the machine parses
 * them, and "mapped" as two regions with a hole between them, a file's and a
 * .bss: the fake fills no page of an image. Where it goes is the machine's rule in miniature: where it asks if that
 * is above KF_PE_DLL_BASE, otherwise at the next free place there. */
#define KF_PE_DLL_BASE 0x8002000000ull
static uint8_t g_kf_pe[sizeof(g_files[0].data)];
static uint64_t g_kf_pe_next = KF_PE_DLL_BASE + 0x01000000ull;

/* The image a description holds, by its node, as the machine reads it (M-106):
 * never by the path, which a test may have pointed at another file. */
static long kf_pe_read(const vibeos_file_t *f, vibeos_pe_image_t *pe) {
    vibeos_fs_node_t n;
    long len;

    if (vibeos_file_node(f, &n) != 0) {
        return -VIBEOS_ENOENT;
    }
    len = kf_fs_read_at(0, &n, 0, g_kf_pe, sizeof(g_kf_pe));
    if (len < 2 || g_kf_pe[0] != 'M' || g_kf_pe[1] != 'Z') {
        return -VIBEOS_ENODATA;
    }
    if (vibeos_pe_parse(g_kf_pe, (uint64_t)len, (uint64_t)len, 0, ~0ull, pe) !=
                        VIBEOS_PE_OK) {
        return -VIBEOS_ENOEXEC;
    }
    return len;
}

int ks_pe_probe(const struct vibeos_file *f, uint64_t *image_size) {
    vibeos_pe_image_t pe;
    long n = kf_pe_read(f, &pe);

    if (n < 0) {
        return (int)n;
    }
    *image_size = pe.layout.image_span;
    return 0;
}

int ks_map_pe_image(vibeos_vmspace_t *v, vibeos_procstate_t *ps, const struct vibeos_file *f, uint64_t want,
                    uint64_t lo, uint64_t hi, uint64_t *base, uint64_t *size) {
    vibeos_pe_image_t pe;
    long n = kf_pe_read(f, &pe);

    vibeos_vma_list_t *l;
    int moved = 1;

    if (n < 0) {
        return (int)n;
    }
    (void)v;
    *size = pe.layout.image_span;
    if (want != 0u) {
        if (vibeos_umem_region_in(ps, want, *size)) {
            return -VIBEOS_EEXIST;
        }
        *base = want;
        moved = want != pe.preferred_base;
    } else if (hi < KF_PE_DLL_BASE) {
        *base = vibeos_umem_place_in(ps, (*size + 0xFFFu) & ~0xFFFull, 0x10000u, lo, hi);
        if (*base == 0u) {
            return -VIBEOS_ENOMEM;
        }
    } else if (pe.preferred_base >= KF_PE_DLL_BASE && pe.preferred_base < g_kf_pe_next - 0x01000000ull) {
        *base = pe.preferred_base;
        moved = 0;
    } else {
        *base = g_kf_pe_next;
        g_kf_pe_next += (pe.layout.image_span + 0xFFFFu) & ~0xFFFFull;
    }
    l = &ps->mm->vmas;
    (void)vibeos_vma_insert(l, *base, 0x1000u, VIBEOS_PROT_READ | VIBEOS_PROT_USER,
                            VIBEOS_BACKING_FILE, 1u, 0u);
    (void)vibeos_vma_insert(l, *base + 0x2000u, 0x1000u, VIBEOS_PROT_READ | VIBEOS_PROT_USER,
                            VIBEOS_BACKING_ANON, 0u, 0u);
    vibeos_vma_own(l, *base, *size, *base, VIBEOS_NT_PAGE_EXECUTE_WRITECOPY | VIBEOS_NT_ALLOC_IMAGE);
    return moved;
}

int ks_exec_refuse(vibeos_exec_fail_t why, const char *path, const char *detail) {
    (void)why; (void)path; (void)detail;
    return -VIBEOS_ENOENT;
}
/* What the last program to reach the loader was, and who it would run as. */
vibeos_cred_t kf_exec_cred;
char kf_exec_image[16];
char kf_exec_argv0[16];
/* Run once, with a program read and its arguments copied: another exec beside it. */
void (*kf_exec_loading)(void);
int ks_image_create(vibeos_image_t *img, vibeos_procstate_t *ps,
                    const unsigned char *elf, uint64_t len, uint64_t staged,
                    const char *const *argv, const char *const *envp,
                    const char *path, uint32_t file_id, int lane) {
    void (*fn)(void) = kf_exec_loading;

    kf_exec_loading = 0;
    if (fn) {
        fn();
    }
    snprintf(kf_exec_argv0, sizeof(kf_exec_argv0), "%s", argv && argv[0] ? argv[0] : "");
    kf_exec_cred = ps->cred;
    memcpy(kf_exec_image, elf, len < sizeof(kf_exec_image) ? len : sizeof(kf_exec_image));
    (void)img; (void)staged; (void)envp;
    (void)path; (void)file_id; (void)lane;
    return -1;   /* no loader here: execve is tested up to the image */
}
void ks_image_drop(vibeos_image_t *img, const char *why) { (void)img; (void)why; }
void ks_exec_switch(int slot, const vibeos_image_t *img) { g_t[slot].img = *img; }
void ks_exec_regs(int slot, ks_regs_t *frame, uint64_t entry, uint64_t sp) {
    g_t[slot].tls = 0;
    g_t[slot].gs = 0;
    memset(frame, 0, sizeof(*frame));
    frame->ip = entry;
    frame->sp = sp;
}

uint64_t ks_regs_sp(const ks_regs_t *frame) { return frame->sp; }
uint64_t ks_regs_ret(const ks_regs_t *frame) { return frame->ret; }
void ks_regs_restart(ks_regs_t *frame, uint64_t nr) {
    frame->ret = nr;
    frame->ip -= 2u;
}

/* The fake's registers by the machine's names: ip, sp, ret and the first three
 * arguments are the ones the handlers and the tests look at; the rest is
 * carried so that a frame round trip can be checked whole. */
void ks_regs_get(const ks_regs_t *frame, vibeos_uregs_t *out) {
    memset(out, 0, sizeof(*out));
    out->rip = frame->ip;
    out->rsp = frame->sp;
    out->rax = frame->ret;
    out->rdi = frame->arg0;
    out->rsi = frame->arg1;
    out->rdx = frame->arg2;
    out->rflags = frame->flags;
    out->r8 = frame->other[0];  out->r9 = frame->other[1];
    out->r10 = frame->other[2]; out->r11 = frame->other[3];
    out->r12 = frame->other[4]; out->r13 = frame->other[5];
    out->r14 = frame->other[6]; out->r15 = frame->other[7];
    out->rbp = frame->other[8]; out->rbx = frame->other[9];
    out->rcx = frame->rcx;
    out->cs = 0x33;
    out->ss = 0x2b;
}
/* Refuses what the machine refuses: a resume address outside user memory. The
 * fake's user memory is its arena and the pages it maps; anything below 0x10000
 * is code the tests pretend to run, and is accepted. */
int ks_regs_set(ks_regs_t *frame, const vibeos_uregs_t *in) {
    if (in->rip >> 47) {
        return -1;
    }
    frame->ip = in->rip;
    frame->sp = in->rsp;
    frame->ret = in->rax;
    frame->arg0 = in->rdi;
    frame->arg1 = in->rsi;
    frame->arg2 = in->rdx;
    frame->flags = (in->rflags & 0xDD5u) | 0x202u;
    frame->other[0] = in->r8;  frame->other[1] = in->r9;
    frame->other[2] = in->r10; frame->other[3] = in->r11;
    frame->other[4] = in->r12; frame->other[5] = in->r13;
    frame->other[6] = in->r14; frame->other[7] = in->r15;
    frame->other[8] = in->rbp; frame->other[9] = in->rbx;
    frame->rcx = in->rcx;
    return 0;
}
uint64_t g_kf_xstate = 832u;
unsigned char g_kf_fpu[832];
struct ks_regs *kf_task_regs(int slot) { return &g_t[slot].regs; }
int ks_suspended_regs(int slot, uint32_t seq, int set, vibeos_uregs_t *r, uint8_t *fpu) {
    if (g_t[slot].seq != seq || vibeos_task_state((uint32_t)slot) == VIBEOS_TASK_FREE ||
        vibeos_task_state((uint32_t)slot) == VIBEOS_TASK_ZOMBIE) {
        return -1;
    }
    if (g_t[slot].id.nt_suspend == 0u ||
        (!g_t[slot].id.signal_stopped && vibeos_task_state((uint32_t)slot) != VIBEOS_TASK_SETUP)) {
        return 0;
    }
    if (!set) {
        ks_regs_get(&g_t[slot].regs, r);
        memcpy(fpu, g_t[slot].fpu, 512);
        return 1;
    }
    if (ks_regs_set(&g_t[slot].regs, r) != 0) {
        return -2;
    }
    memcpy(g_t[slot].fpu, fpu, 512);
    return 1;
}
uint64_t ks_fpu_size(void) { return 512u; }
int ks_fpu_save(uint64_t uaddr) {
    return vibeos_uaccess_copy((void *)(uintptr_t)uaddr, g_kf_fpu, 512u) == 0 ? 0 : -1;
}
uint64_t ks_xstate_size(void) { return g_kf_xstate; }
int ks_xstate_save(uint64_t uaddr) {
    return vibeos_uaccess_copy((void *)(uintptr_t)uaddr, g_kf_fpu, g_kf_xstate) == 0 ? 0 : -1;
}
int ks_xstate_restore(uint64_t uaddr, uint64_t bytes) {
    unsigned char area[832] = {0};

    if ((bytes != 512u && bytes != g_kf_xstate) ||
        vibeos_uaccess_copy(area, (const void *)(uintptr_t)uaddr, bytes) != 0) {
        return -1;
    }
    area[26] = 0;
    area[27] = 0;
    memcpy(g_kf_fpu, area, sizeof(area));
    return 0;
}
/* One thread runs at a time here, so a read and a write are the exchange. */
int ks_user_cmpxchg32(uint64_t uaddr, uint32_t *expected, uint32_t desired) {
    uint32_t cur;

    if ((uaddr & 3u) != 0u || vibeos_uaccess_copy(&cur, (const void *)(uintptr_t)uaddr, 4u) != 0) {
        return -1;
    }
    if (cur == *expected && vibeos_uaccess_copy((void *)(uintptr_t)uaddr, &desired, 4u) != 0) {
        return -1;
    }
    *expected = cur;
    return 0;
}
int ks_fpu_restore(uint64_t uaddr) {
    unsigned char area[512];
    if (vibeos_uaccess_copy(area, (const void *)(uintptr_t)uaddr, sizeof(area)) != 0) {
        return -1;
    }
    area[26] = 0;   /* MXCSR's reserved half, as the machine clears it */
    area[27] = 0;
    memcpy(g_kf_fpu, area, sizeof(area));
    return 0;
}
void ks_regs_enter_handler(ks_regs_t *frame, uint64_t handler, uint64_t sp,
                           uint64_t a0, uint64_t a1, uint64_t a2) {
    frame->ip = handler;
    frame->sp = sp;
    frame->arg0 = a0;
    frame->arg1 = a1;
    frame->arg2 = a2;
    frame->ret = 0;
    frame->flags &= ~((1ull << 10) | (1ull << 8));
}
uint64_t ks_tls_get(int slot) { return g_t[slot].tls; }
int ks_tls_set(int slot, uint64_t base) {
    if (base != 0u && !ks_user_addr_ok(base)) {
        return -1;   /* as the machine: a base FS_BASE cannot hold */
    }
    g_t[slot].tls = base;
    return 0;
}
uint64_t ks_gs_get(int slot) { return g_t[slot].gs; }
int ks_gs_set(int slot, uint64_t base) {
    if (base != 0u && !ks_user_addr_ok(base)) {
        return -1;
    }
    g_t[slot].gs = base;
    return 0;
}

vibeos_inet_t *ks_net(void) { return g_net_is_up ? &g_net_v : 0; }
vibeos_lock_t *ks_net_lock(void) { return &g_net_lock_v; }
void kf_type(const char *s) {
    while (*s && g_kbd_len < sizeof(g_kbd)) {
        g_kbd[g_kbd_len++] = *s++;
    }
}

int ks_console_getc(void) {
    return g_kbd_at < g_kbd_len ? (int)(unsigned char)g_kbd[g_kbd_at++] : -1;
}
void ks_console_echo(char c) { (void)c; }
uint32_t ks_foreground_pgid(void) { return g_fg_pgid; }
void ks_set_foreground_pgid(uint32_t pgid) { g_fg_pgid = pgid; }
/* The fake's groups all have a parent in the session unless a test says not. */
static uint32_t g_kf_orphan_pgid;
void kf_set_orphaned_pgid(uint32_t pgid) { g_kf_orphan_pgid = pgid; }
int ks_pgrp_orphaned(uint32_t pgid) { return pgid != 0u && pgid == g_kf_orphan_pgid; }

void ks_con_lock(void) {}
void ks_con_unlock(void) {}
void ks_con_puts(const char *s) {
    while (*s && g_con_len + 1u < sizeof(g_con)) {
        g_con[g_con_len++] = *s++;
    }
    g_con[g_con_len] = 0;
}
void ks_con_log_only(const char *s) { ks_con_puts(s); }
/* As the machine's: the same escaping, so a host test sees what the log would. */
void ks_con_puts_name(const char *s) {
    static const char hex[] = "0123456789abcdef";
    char e[5];

    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;

        if (c < 0x20u || c == 0x7Fu || c == '\\') {
            e[0] = '\\';
            e[1] = 'x';
            e[2] = hex[c >> 4];
            e[3] = hex[c & 0xFu];
            e[4] = 0;
        } else {
            e[0] = (char)c;
            e[1] = 0;
        }
        ks_con_puts(e);
    }
}
void ks_con_screen_users(void) {}
void ks_con_user_bytes(int on) { (void)on; }
void ks_con_putc(char c) {
    char s[2];
    s[0] = c;
    s[1] = 0;
    ks_con_puts(s);
}
void ks_con_hex(uint64_t v) {
    char s[17];
    int i;
    for (i = 15; i >= 0; i--) {
        s[i] = "0123456789abcdef"[v & 0xFu];
        v >>= 4;
    }
    s[16] = 0;
    ks_con_puts(s);
}
void ks_log(vibeos_log_level_t level, uint32_t code, uint64_t a0, uint64_t a1, const char *msg) {
    (void)level; (void)code; (void)a0; (void)a1; (void)msg;
}
void ks_panic(const char *why) { g_panic_v = why; kf_escape(KF_PANICKED); }
uint32_t ks_cpu_id(void) { return 0; }
uint64_t ks_cr3_now(void) { return 0; }

void ks_con_cow_faults(uint64_t page) { (void)page; }

/* ---- whole disks -------------------------------------------------------------- */

static uint8_t g_kf_disk[2][KF_DISK_SECTORS * 512u];
static uint32_t g_kf_disk_flushes[2];

uint8_t *kf_disk(uint32_t i) { return i < 2u ? g_kf_disk[i] : 0; }
uint32_t kf_disk_flushes(uint32_t i) { return i < 2u ? g_kf_disk_flushes[i] : 0u; }

uint32_t ks_disk_count(void) { return 2u; }

/* The fake's disk 1 as a vibeos_blockdev_t, for a test that writes a table
 * onto it with the kernel's own writer. */
int kf_disk_read_cb(void *ctx, uint64_t lba, void *buf) {
    (void)ctx;
    return ks_disk_rw(1u, lba, 1u, buf, 0) == 0 ? 0 : -1;
}
int kf_disk_write_cb(void *ctx, uint64_t lba, const void *buf) {
    (void)ctx;
    return ks_disk_rw(1u, lba, 1u, (void *)buf, 1) == 0 ? 0 : -1;
}

/* vdb taken into use after a writer opened it (M-298). */
static int g_kf_vdb_busy;

void kf_disk_set_busy(int busy) {
    g_kf_vdb_busy = busy;
}

int ks_disk_get(uint32_t i, ks_disk_t *out) {
    if (i >= 2u) {
        return -1;
    }
    out->name[0] = 'v';
    out->name[1] = 'd';
    out->name[2] = (char)('a' + i);
    out->name[3] = 0;
    out->rdev = (254u << 8) | (i * 16u);
    out->sectors = KF_DISK_SECTORS;
    out->busy = i == 0u || g_kf_vdb_busy;
    return 0;
}

/* On a busy disk the kernel uses everything below sector 70; what starts there
 * is a volume the boot found and nobody mounted, until it is taken. */
static int g_kf_range_taken;

void kf_disk_range_reset(void) { g_kf_range_taken = 0; }
int ks_disk_range_busy(uint32_t i, uint64_t first, uint64_t sectors) {
    (void)i;
    (void)sectors;
    return first < 70u || !g_kf_range_taken;
}
int ks_disk_range_take(uint32_t i, uint64_t first, uint64_t sectors) {
    (void)i;
    (void)sectors;
    if (first < 70u) {
        return -1;
    }
    g_kf_range_taken = 1;
    return 0;
}

int ks_disk_rw(uint32_t i, uint64_t lba, uint32_t n, void *buf, int write) {
    uint64_t k;

    /* The machine's block layer refuses a run past the end; so does this. */
    if (i >= 2u || lba + n > KF_DISK_SECTORS) {
        return -VIBEOS_EIO;
    }
    for (k = 0; k < (uint64_t)n * 512u; k++) {
        if (write) {
            g_kf_disk[i][lba * 512u + k] = ((const uint8_t *)buf)[k];
        } else {
            ((uint8_t *)buf)[k] = g_kf_disk[i][lba * 512u + k];
        }
    }
    return 0;
}

int ks_disk_flush(uint32_t i) {
    if (i >= 2u) {
        return -VIBEOS_EIO;
    }
    g_kf_disk_flushes[i]++;
    return 0;
}

static uint32_t g_kf_cut[2];

uint32_t kf_disk_cut_armed(uint32_t i) { return i < 2u ? g_kf_cut[i] : 0u; }

uint32_t ks_disk_cut(uint32_t i, uint32_t n) {
    if (i < 2u) {
        g_kf_cut[i] = n;
    }
    return 7u;   /* "the previous arming saw seven", for the test to read back */
}
