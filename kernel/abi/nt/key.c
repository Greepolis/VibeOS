/* SPDX-License-Identifier: GPL-3.0-or-later */
/* NT personality: registry keys (docs/abi/windows.md W8 step 3).
 *
 * The Nt*Key services over the registry's core (registry/reg.c). A key handle
 * is a description of its own type, "Key", holding the core's key - index and
 * tenancy - in `nt_key`; not an object of the object manager's table, which
 * is sized for events and threads, not for the hundreds of keys a program
 * opens. Its last reference gives the key back.
 *
 * Every service runs under one lock of the registry's own (g_io), which also
 * guards the staging buffer every argument and answer passes through: a
 * value's data can be a megabyte and a name 16,383 units, too much for a
 * kernel stack, and copying a program's memory never happens under the core's
 * lock. The lock is held across a flush's file writes, which the debounce
 * below keeps rare.
 *
 * The registry starts at the first call, not at boot: the personality is
 * started before the filesystem is mounted. Its hives are files on the boot
 * volume, \Windows\System32\config\MACHINE.HIV and USER.HIV; a missing or
 * unreadable hive is replaced by its .BAK, and with neither the registry
 * starts with the default content programs read. A change is written behind:
 * at the next change or key closed a second or more after the last save, and
 * at NtFlushKey - never more than once a second, whatever a program does. A
 * change made in the last second before nothing else touches the registry
 * waits for the next call (WO-088). Each save writes .NEW,
 * moves the hive to .BAK and .NEW into its place, so that a crash at any
 * point leaves one good image. */

#include "nt_internal.h"
#include "vibeos/ntreg.h"
#include "vibeos/vfs.h"

#define KEY_QUERY_VALUE        0x0001u
#define KEY_SET_VALUE          0x0002u
#define KEY_CREATE_SUB_KEY     0x0004u
#define KEY_ENUMERATE_SUB_KEYS 0x0008u
#define KEY_ALL_ACCESS         0x000F003Fu
#define KEY_READ               0x00020019u
#define KEY_WRITE              0x00020006u

#define REG_OPTION_VOLATILE    0x1u
#define REG_OPTION_CREATE_LINK 0x2u
#define REG_OPTION_BACKUP      0x4u
#define REG_OPTION_OPEN_LINK   0x8u

/* KEY_INFORMATION_CLASS and KEY_VALUE_INFORMATION_CLASS (wdm.h). */
#define KEY_BASIC        0u
#define KEY_NODE         1u
#define KEY_FULL         2u
#define KEY_NAME         3u
#define KEY_CACHED       4u
#define VALUE_BASIC      0u
#define VALUE_FULL       1u
#define VALUE_PARTIAL    2u
#define VALUE_PARTIAL64  3u

static const nt_type_t g_key_type = {
    "Key", KEY_ALL_ACCESS, KEY_READ, KEY_WRITE, KEY_READ | 0x0020u /* KEY_CREATE_LINK */, 0, 0,
    .valid_more = VIBEOS_SYNCHRONIZE,
};

static void key_release(vibeos_file_t *f);

const vibeos_file_ops_t g_nt_key_ops = {
    .name = "nt-key",
    .release = key_release,
    .nt_type = &g_key_type,
};

/* ---- the registry's lock, its staging and its start --------------------------------------- */

#define STAGE_BYTES (VIBEOS_REG_DATA_MAX + 65536u)   /* data, a header and a long name */
#define REG_QUOTA   (16u * 1024u * 1024u)
#define REG_USER_SHARE (REG_QUOTA / 4u)   /* by vibeos_reg_charge's costs, which small values double in pages */
#define PATH_UNITS  32767u                            /* Windows' longest key path */

static vibeos_lock_t g_io;      /* the services, the staging buffer, the hive files */
static vibeos_lock_t g_core;    /* the core's own, under g_io */
static uint8_t g_stage[STAGE_BYTES];
static uint16_t g_path[PATH_UNITS + 1u];
static uint16_t g_vname[VIBEOS_REG_VALUE_NAME_MAX + 1u];
static int g_started;
static uint64_t g_saved;        /* vibeos_reg_changes() at the last save */
static uint64_t g_saved_tick;
static int g_pending;           /* a change not yet written */
static int g_no_volume;         /* the volume refused a save: memory only, said once */
static uint64_t g_saved_bytes;  /* how much the last save wrote */

/* Pages the registry gave back, kept for its next value rather than returned
 * to the frame layer. A large value is a chain of pages, and setting one again
 * frees the old chain and takes a new one: a megabyte is 256 frees, and the
 * frame layer's audit walks every process's page tables on every eighth free
 * (hw_free_page_why), with the caller's interrupts masked. Written while a
 * boot went quiet under ntdll:reg, as its suspected cause - which a count of
 * the frees disproved: none reached the frame layer, and the test was in a
 * loop of its own (see reg_defaults). Kept as what it is, a cheaper registry.
 * Up to two megabytes; past that, given back. Under the core's lock, which is
 * the only caller's. */
#define REG_PAGE_CACHE 512u
/* quota: none - free pages kept for the next caller; nothing is held. */
static void *g_page_cache[REG_PAGE_CACHE];
static uint32_t g_page_cached;

static void *reg_page_alloc(void) {
    if (g_page_cached != 0u) {
        return g_page_cache[--g_page_cached];
    }
    return ks_page_alloc();
}

static void reg_page_free(void *p) {
    if (g_page_cached < REG_PAGE_CACHE) {
        g_page_cache[g_page_cached++] = p;
        return;
    }
    ks_page_free(p, "registry");
}
static void reg_lock(void) { ks_lock_preemptible(&g_core); }
static void reg_unlock(void) { ks_unlock_preemptible(&g_core); }
static uint64_t reg_now(void) { return nt_ticks_to_filetime(ks_ticks()); }

/* Which task holds g_io, or -1. The last reference to a key's description can
 * be put with the lock held - a handle install that fails (a full table), a
 * handle closed because its number could not be copied out, a sibling's close
 * landing between key_ref's reference and its put - and the release then
 * took g_io again: a self-deadlock any program reached with 1024 key handles
 * (v8 review, H-041). The release asks this instead of locking blindly. */
static int g_io_owner = -1;

static void io_lock(void) {
    ks_lock_preemptible(&g_io);
    __atomic_store_n(&g_io_owner, ks_current(), __ATOMIC_RELAXED);
}

static void io_unlock(void) {
    __atomic_store_n(&g_io_owner, -1, __ATOMIC_RELAXED);
    ks_unlock_preemptible(&g_io);
}

/* Does the calling task already hold g_io? Only it can have stored its own
 * number there, so a match cannot be another task's. */
static int io_held(void) {
    int me = ks_current();

    return me >= 0 && __atomic_load_n(&g_io_owner, __ATOMIC_RELAXED) == me;
}

/* The machine's registry is state that survives an update of the OS, so it
 * lives in /var/lib/windows, not beside the DLLs in /usr/lib/windows
 * (docs/filesystems/hierarchy/hierarchy.md). It was /windows/system32/config, a
 * third place for Windows' files. */
static const char *const g_hive_dirs[] = { "/var", "/var/lib", "/var/lib/windows" };
static const char *const g_hive_file[2] = { "/var/lib/windows/MACHINE.HIV",
                                            "/var/lib/windows/USER.HIV" };
static const char g_hive_root[2][8] = { "MACHINE", "USER" };

static uint32_t ascii_units(const char *s, uint16_t *out) {
    uint32_t i;

    for (i = 0; s[i]; i++) {
        out[i] = (uint16_t)(unsigned char)s[i];
    }
    return i;
}

/* The key named by an ASCII path under \Registry, referenced, or a status. */
static uint32_t reg_open_ascii(const char *path, int create, vibeos_reg_key_t *out) {
    vibeos_reg_key_t root = vibeos_reg_root();
    uint16_t p[160];
    uint32_t n = ascii_units(path, p), st, disp, at = 0;

    if (!create) {
        st = vibeos_reg_open(root, p, n, out);
        vibeos_reg_unref(root);
        return st;
    }
    /* Each component in turn: create makes only the last of a path. */
    st = VIBEOS_STATUS_SUCCESS;
    *out = root;
    while (st == VIBEOS_STATUS_SUCCESS && at < n) {
        uint32_t end = at;
        vibeos_reg_key_t next;

        while (end < n && p[end] != '\\') {
            end++;
        }
        st = vibeos_reg_create(*out, p + at, end - at, 0u, &next, &disp);
        vibeos_reg_unref(*out);
        if (st == VIBEOS_STATUS_SUCCESS) {
            *out = next;
        }
        at = end + 1u;
    }
    return st;
}

static void set_sz(vibeos_reg_key_t k, const char *name, const char *value) {
    uint16_t n[64], v[64];
    uint32_t nn = ascii_units(name, n), vn = ascii_units(value, v);

    v[vn++] = 0;
    (void)vibeos_reg_set(k, n, nn, VIBEOS_REG_SZ, v, vn * 2u);
}

static void set_dword(vibeos_reg_key_t k, const char *name, uint32_t value) {
    uint16_t n[64];
    uint32_t nn = ascii_units(name, n);

    (void)vibeos_reg_set(k, n, nn, VIBEOS_REG_DWORD, &value, 4u);
}

/* What a fresh machine has: the version programs read - agreeing with
 * kernel32's GetVersionEx (Windows 10, build 19045) - and the keys the
 * predefined handles name. */
static void reg_defaults(void) {
    static const char *const keys[] = {
        "MACHINE\\SOFTWARE", "MACHINE\\SOFTWARE\\Classes", "MACHINE\\SOFTWARE\\Microsoft",
        /* Where Windows x64 keeps 32-bit programs' view. There are no 32-bit
         * programs here (WoW64 is not planned) and nothing is redirected, but
         * a 64-bit program may name these keys and finds them. */
        "MACHINE\\SOFTWARE\\Wow6432Node", "MACHINE\\SOFTWARE\\Classes\\Wow6432Node",
        "MACHINE\\SOFTWARE\\Classes\\CLSID", "MACHINE\\SOFTWARE\\Classes\\Interface",
        "MACHINE\\SOFTWARE\\Classes\\Wow6432Node\\CLSID",
        "MACHINE\\SOFTWARE\\Classes\\Wow6432Node\\Interface",
        /* Every Windows has this one: Interface is never empty, so nobody
         * deletes it by its name. */
        "MACHINE\\SOFTWARE\\Classes\\Interface\\{00000000-0000-0000-C000-000000000046}",
        "MACHINE\\SOFTWARE\\Classes\\Wow6432Node\\Interface\\{00000000-0000-0000-C000-000000000046}",
        "MACHINE\\SOFTWARE\\Microsoft\\Windows NT",
        "MACHINE\\SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion",
        "MACHINE\\SYSTEM", "MACHINE\\SYSTEM\\CurrentControlSet",
        "MACHINE\\SYSTEM\\CurrentControlSet\\Control", "USER\\.DEFAULT",
        "USER\\.DEFAULT\\Software", "USER\\.DEFAULT\\Environment",
    };
    vibeos_reg_key_t k, link;
    uint16_t name[24], to[64];
    uint32_t i, n, disp = 0;

    for (i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
        if (reg_open_ascii(keys[i], 1, &k) == VIBEOS_STATUS_SUCCESS) {
            for (n = 0; keys[i][n] != '\0' && keys[i][n] != '{'; n++) {
            }
            if (keys[i][n] != '\0') {
                set_sz(k, "", "IUnknown");
            }
            vibeos_reg_unref(k);
        }
    }
    /* The 32-bit view's Classes is the other one by a second name, as on
     * Windows x64. A hive written before links has a plain key: it stays. */
    if (reg_open_ascii("MACHINE\\SOFTWARE\\Wow6432Node", 0, &k) == VIBEOS_STATUS_SUCCESS) {
        n = ascii_units("Classes", name);
        if (vibeos_reg_create(k, name, n, VIBEOS_REG_SYMBOLIC, &link, &disp) == VIBEOS_STATUS_SUCCESS) {
            if (disp == 1u) {
                n = ascii_units("SymbolicLinkValue", name);
                i = ascii_units("\\Registry\\Machine\\SOFTWARE\\Classes\\Wow6432Node", to);
                (void)vibeos_reg_set(link, name, n, VIBEOS_REG_LINK, to, i * 2u);
            }
            vibeos_reg_unref(link);
        }
        vibeos_reg_unref(k);
    }
    if (reg_open_ascii("MACHINE\\SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion", 0, &k) ==
        VIBEOS_STATUS_SUCCESS) {
        set_sz(k, "ProductName", "VibeOS");
        set_sz(k, "CurrentVersion", "6.3");
        set_sz(k, "CurrentBuild", "19045");
        set_sz(k, "CurrentBuildNumber", "19045");
        set_sz(k, "CurrentType", "Multiprocessor Free");
        set_sz(k, "InstallationType", "Client");
        set_dword(k, "CurrentMajorVersionNumber", 10u);
        set_dword(k, "CurrentMinorVersionNumber", 0u);
        vibeos_reg_unref(k);
    }
}

/* ---- hives on the volume ---------------------------------------------------------------- */

/* A hive on its way to or from its file, through the staging buffer: it may be
 * any size (M-285, WO-093). */
typedef struct {
    vibeos_fsmount_t *m;
    vibeos_fs_node_t node;
    uint64_t at;        /* the file offset g_stage starts at */
    uint32_t len;       /* bytes of g_stage in use */
} hive_file_t;

static int hive_out(hive_file_t *f) {
    if (f->len != 0u && vibeos_fs_write_at(f->m, &f->node, f->at, g_stage, f->len) != (long)f->len) {
        return -1;
    }
    f->at += f->len;
    f->len = 0;
    return 0;
}

static int stage_sink(void *ctx, const void *buf, uint32_t len) {
    hive_file_t *f = (hive_file_t *)ctx;
    const uint8_t *b = (const uint8_t *)buf;
    uint32_t i;

    if (len > STAGE_BYTES - f->len && hive_out(f) != 0) {
        return -1;
    }
    for (i = 0; i < len; i++) {
        g_stage[f->len + i] = b[i];
    }
    f->len += len;
    return 0;
}

static const uint8_t *stage_fetch(void *ctx, uint64_t at, uint32_t n) {
    hive_file_t *f = (hive_file_t *)ctx;

    if (at < f->at || at + n > f->at + f->len) {
        uint64_t left = f->node.size > at ? f->node.size - at : 0u;
        uint32_t want = left > STAGE_BYTES ? STAGE_BYTES : (uint32_t)left;

        f->at = at;
        f->len = 0;
        while (f->len < want) {
            long got = vibeos_fs_read_at(f->m, &f->node, at + f->len, g_stage + f->len, want - f->len);

            if (got <= 0) {
                break;
            }
            f->len += (uint32_t)got;
        }
        if (n > f->len) {
            return 0;
        }
    }
    return g_stage + (at - f->at);
}

/* The hive under `k` as the file at `path`, whole. Root's alone to read: it
 * holds every user's keys. */
static int hive_write(vibeos_reg_key_t k, vibeos_fsmount_t *m, const char *path) {
    static hive_file_t f;   /* under g_io */
    vibeos_fs_attr_t mode;

    f.m = m;
    f.at = 0;
    f.len = 0;
    if (vibeos_fs_lookup(m, path, &f.node) != 0 && vibeos_fs_create(m, path, 0600u, &f.node) != 0) {
        return -1;
    }
    if (vibeos_fs_truncate(m, &f.node, 0) != 0 || vibeos_reg_save(k, stage_sink, &f) != VIBEOS_STATUS_SUCCESS ||
        hive_out(&f) != 0) {
        return -1;
    }
    g_saved_bytes += f.at;
    __builtin_memset(&mode, 0, sizeof(mode));
    mode.valid = VIBEOS_ATTR_MODE;
    mode.mode = 0600u;
    (void)vibeos_fs_setattr(m, path, &mode);   /* a file from before: a volume without modes refuses */
    return 0;
}

/* `path` with `suffix`, into `out`. */
static void with_suffix(const char *path, const char *suffix, char *out, uint32_t cap) {
    uint32_t i = 0, j = 0;

    while (path[i] && i + 1u < cap) {
        out[i] = path[i];
        i++;
    }
    while (suffix[j] && i + 1u < cap) {
        out[i++] = suffix[j++];
    }
    out[i] = 0;
}

/* Load hive `h`, from its file, else its backup, else the copy a save on a
 * volume without rename left beside it: 0 if one loaded. */
static int hive_load(uint32_t h) {
    char bak[96], nw[96];
    const char *paths[3];
    vibeos_reg_key_t k;
    uint32_t i;

    with_suffix(g_hive_file[h], ".BAK", bak, sizeof(bak));
    with_suffix(g_hive_file[h], ".NEW", nw, sizeof(nw));
    paths[0] = g_hive_file[h];
    paths[1] = bak;
    paths[2] = nw;
    if (reg_open_ascii(g_hive_root[h], 0, &k) != VIBEOS_STATUS_SUCCESS) {
        return -1;
    }
    for (i = 0; i < 3u; i++) {
        static hive_file_t f;   /* under g_io */
        const char *tail;

        f.at = 0;
        f.len = 0;
        if (vibeos_fs_resolve(paths[i], &f.m, &tail) != 0 || vibeos_fs_lookup(f.m, tail, &f.node) != 0) {
            continue;
        }
        if (vibeos_reg_load_from(k, stage_fetch, &f, f.node.size) == VIBEOS_STATUS_SUCCESS) {
            vibeos_reg_unref(k);
            return 0;
        }
        if (f.node.size > 0u) {
            ks_log(VIBEOS_LOG_WARN, 90u, h, i, "registry: a hive did not check; trying its backup");
        }
    }
    vibeos_reg_unref(k);
    return -1;
}

/* Save hive `h`: .NEW written, the hive moved to .BAK, .NEW into its place.
 * A volume that cannot rename gets the hive written in place instead, and
 * keeps .NEW whole beside it - which the load reads if the hive is not. */
static int hive_save(uint32_t h) {
    char nw[96], bak[96];
    vibeos_fsmount_t *m;
    const char *tail, *t_new, *t_bak;
    vibeos_reg_key_t k;
    uint32_t i;

    if (reg_open_ascii(g_hive_root[h], 0, &k) != VIBEOS_STATUS_SUCCESS) {
        return -1;
    }
    if (vibeos_fs_resolve(g_hive_file[h], &m, &tail) != 0) {
        vibeos_reg_unref(k);
        return -1;
    }
    for (i = 0; i < sizeof(g_hive_dirs) / sizeof(g_hive_dirs[0]); i++) {
        vibeos_fsmount_t *dm;
        const char *dt;

        if (vibeos_fs_resolve(g_hive_dirs[i], &dm, &dt) == 0) {
            (void)vibeos_fs_mkdir(dm, dt);   /* there already, or now */
        }
    }
    with_suffix(g_hive_file[h], ".NEW", nw, sizeof(nw));
    with_suffix(g_hive_file[h], ".BAK", bak, sizeof(bak));
    if (vibeos_fs_resolve(nw, &m, &t_new) != 0 || vibeos_fs_resolve(bak, &m, &t_bak) != 0 ||
        hive_write(k, m, t_new) != 0) {
        vibeos_reg_unref(k);
        return -1;
    }
    (void)vibeos_fs_unlink(m, t_bak);
    (void)vibeos_fs_rename(m, tail, t_bak, 0u);   /* absent the first time */
    i = vibeos_fs_rename(m, t_new, tail, 0u) != 0 && hive_write(k, m, tail) != 0;
    vibeos_reg_unref(k);
    return i ? -1 : 0;
}

/* ---- a hive in a file of a program's (WO-096) ----------------------------------------------
 *
 * One NtLoadKey put under \Registry\Machine or User, or that a program keeps
 * for itself under \Registry\A. The image is this registry's own, as
 * NtSaveKey writes it, not Windows' "regf". The file stays open, so nobody
 * else writes it, and is written in place when the hive changed: a machine
 * that stops in the middle of that leaves a file that does not check, which
 * Windows' transaction logs are for and nothing here is. */
#define REG_MOUNTS 8u
#define REG_APPS_A_USER 2u   /* that anybody but the superuser may have at once */

/* quota: the superuser's alone, but for REG_APPS_A_USER of each other user's. */
static struct {
    vibeos_file_t *file;     /* null: free */
    vibeos_reg_key_t key;    /* its top, referenced */
    uint32_t uid;
    int app;                 /* goes with the last handle to anything in it */
} g_mount[REG_MOUNTS];

/* `f`, whole and from its start, as a hive's file. */
static int hive_file_of(const vibeos_file_t *f, hive_file_t *h) {
    h->m = f->mnt;
    h->at = 0;
    h->len = 0;
    return vibeos_file_node(f, &h->node) == 0 && !h->node.is_dir ? 0 : -1;
}

/* The hive under `k` into `f`, nothing of what it held left. */
static uint32_t hive_to_file(vibeos_reg_key_t k, const vibeos_file_t *f) {
    static hive_file_t h;   /* under g_io */

    if (hive_file_of(f, &h) != 0) {
        return VIBEOS_STATUS_OBJECT_TYPE_MISMATCH;
    }
    if (vibeos_fs_truncate(h.m, &h.node, 0) != 0 || vibeos_reg_save(k, stage_sink, &h) != VIBEOS_STATUS_SUCCESS ||
        hive_out(&h) != 0) {
        return VIBEOS_STATUS_DISK_FULL;
    }
    return VIBEOS_STATUS_SUCCESS;
}

static uint32_t hive_from_file(vibeos_reg_key_t k, const vibeos_file_t *f, int empty_too) {
    static hive_file_t h;   /* under g_io */

    if (hive_file_of(f, &h) != 0) {
        return VIBEOS_STATUS_OBJECT_TYPE_MISMATCH;
    }
    if (h.node.size == 0u && empty_too) {
        return VIBEOS_STATUS_SUCCESS;
    }
    return vibeos_reg_load_from(k, stage_fetch, &h, h.node.size);
}

static uint32_t mount_save(uint32_t i) {
    uint32_t st = VIBEOS_STATUS_SUCCESS;

    if (g_mount[i].file && vibeos_reg_dirty(g_mount[i].key, 0)) {
        st = hive_to_file(g_mount[i].key, g_mount[i].file);
        if (st == VIBEOS_STATUS_SUCCESS) {
            (void)vibeos_reg_dirty(g_mount[i].key, 1);
        }
    }
    return st;
}

static void mount_free(uint32_t i) {
    vibeos_file_t *f = g_mount[i].file;

    g_mount[i].file = 0;
    vibeos_file_put(f);
}

/* The programs' own hives nobody has a key of any more: written and gone. */
static void mounts_sweep(void) {
    uint32_t i;

    for (i = 0; i < REG_MOUNTS; i++) {
        if (g_mount[i].file && g_mount[i].app && !vibeos_reg_held(g_mount[i].key)) {
            if (mount_save(i) != VIBEOS_STATUS_SUCCESS) {
                ks_log(VIBEOS_LOG_WARN, 92u, i, 0, "registry: a program's hive could not be written; its changes are lost");
            }
            (void)vibeos_reg_unmount(g_mount[i].key);
            mount_free(i);
        }
    }
}

static void flush_now(void) {
    uint64_t changes = vibeos_reg_changes();
    uint32_t h;
    int ok = 1;

    g_saved_bytes = 0;
    for (h = 0; h < 2u; h++) {
        if (hive_save(h) != 0) {
            ok = 0;
        }
    }
    for (h = 0; h < REG_MOUNTS; h++) {
        (void)mount_save(h);   /* one that fails stays to be written */
    }
    g_saved_tick = ks_ticks();
    if (ok) {
        g_saved = changes;
        g_pending = 0;
    } else if (!g_no_volume) {
        g_no_volume = 1;
        ks_log(VIBEOS_LOG_WARN, 91u, 0, 0, "registry: the hives could not be written; kept in memory");
    }
}

/* After a call that may have changed something: written now if the last
 * save was a second or more ago - and a second more for each half megabyte it
 * wrote, so a large hive is not all the disk does - otherwise left for later. */
static void flush_behind(void) {
    if (vibeos_reg_changes() == g_saved) {
        return;
    }
    if (ks_ticks() - g_saved_tick >= (uint64_t)ks_hz() * (1u + g_saved_bytes / 524288u)) {
        flush_now();
    } else {
        g_pending = 1;
    }
}

/* Under g_io: the registry, started once. */
static void reg_start(void) {
    vibeos_reg_env_t env;
    uint32_t h;
    int loaded = 0;

    if (g_started) {
        return;
    }
    env.page_alloc = reg_page_alloc;
    env.page_free = reg_page_free;
    env.lock = reg_lock;
    env.unlock = reg_unlock;
    env.now = reg_now;
    env.quota = REG_QUOTA;
    vibeos_reg_init(&env);
    for (h = 0; h < 2u; h++) {
        if (hive_load(h) == 0) {
            loaded++;
        }
    }
    /* What every machine has, made where it is missing - on a first start,
     * and after a hive was lost with its backup. */
    reg_defaults();
    g_started = 1;
    g_saved = loaded == 2 ? vibeos_reg_changes() : 0u;
    g_saved_tick = 0;
    g_saved_bytes = 0;
    flush_behind();
}

/* ---- handles ------------------------------------------------------------------------------ */

static vibeos_reg_key_t key_of(const vibeos_file_t *f) {
    vibeos_reg_key_t k;

    k.idx = (uint32_t)f->nt_key;
    k.gen = (uint32_t)(f->nt_key >> 32);
    return k;
}

/* ---- watches ------------------------------------------------------------------------------
 *
 * NtNotifyChangeKey (WO-089): told once of the next change to a key, or with
 * `subtree` to one anywhere under it. A watch belongs to the description a
 * handle names: what the first one asked for holds for every later one on it,
 * all of them are told together, and closing it tells them too - Windows'
 * rules, from ntdll:reg's test_notify. It outlives the thread that asked, as if
 * REG_NOTIFY_THREAD_AGNOSTIC were always given. All under the services' lock. */

#define KEY_NOTIFY         0x0010u
#define WATCH_NAME         0x1u          /* a subkey made, deleted or renamed */
#define WATCH_VALUE        0x4u          /* REG_NOTIFY_CHANGE_LAST_SET */
#define WATCH_FILTERS      0x1000000Fu   /* with attributes, security, THREAD_AGNOSTIC */
#define WATCH_SUBTREE      0x40000000u
#define WATCH_ASKED        0x80000000u
#define WATCHES            64u

/* quota: 64 on the machine, a quarter of them one process's (nt_notify_key) */
static struct {
    const vibeos_file_t *f;   /* the key's description; not a reference: its release clears this */
    vibeos_file_t *event;     /* set when told; a reference. 0: a caller waits for `told` */
    uint32_t owner;           /* the process */
    uint8_t told;
} g_watch[WATCHES];

/* The description's watches told: their events set and given back, or the
 * caller that waits woken at its next look. */
static void watch_tell(const vibeos_file_t *f) {
    uint32_t i;

    for (i = 0; i < WATCHES; i++) {
        if (g_watch[i].f != f || g_watch[i].told) {
            continue;
        }
        if (g_watch[i].event) {
            nt_event_set(g_watch[i].event);
            vibeos_file_put(g_watch[i].event);
            g_watch[i].event = 0;
            g_watch[i].f = 0;
        } else {
            g_watch[i].told = 1;
        }
    }
}

static int same_key(vibeos_reg_key_t a, vibeos_reg_key_t b) {
    return a.idx == b.idx && a.gen == b.gen;
}

/* `k` changed: whoever watches it for `what`, or a key above it with its
 * subtree. `what` 0: it is gone, which every watch on it is told. */
static void watch_changed(vibeos_reg_key_t k, uint32_t what) {
    vibeos_reg_key_t at;
    uint32_t i, up;

    for (i = 0; i < WATCHES; i++) {
        const vibeos_file_t *f = g_watch[i].f;

        if (!f || g_watch[i].told || (what != 0u && (f->nt_watch & what) == 0u)) {
            continue;
        }
        at = k;
        for (up = 0; !same_key(at, key_of(f)); up++) {
            if (what == 0u || !(f->nt_watch & WATCH_SUBTREE) || vibeos_reg_parent(at, &at) != VIBEOS_STATUS_SUCCESS) {
                break;
            }
        }
        if (same_key(at, key_of(f))) {
            watch_tell(f);
        }
    }
}

/* The same for a change to the names under `k`'s parent. */
static void watch_named(vibeos_reg_key_t k) {
    vibeos_reg_key_t p;

    if (vibeos_reg_parent(k, &p) == VIBEOS_STATUS_SUCCESS) {
        watch_changed(p, WATCH_NAME);
    }
}

static void key_release(vibeos_file_t *f) {
    const int held = io_held();

    if (!held) {
        io_lock();
    }
    watch_tell(f);
    vibeos_reg_unref(key_of(f));
    mounts_sweep();
    /* The same second's limit as every other write-behind. A save on every
     * close of a key that changed something rewrites the whole hive each time
     * a program opens, writes and closes in a loop - a file write per close.
     * (Suspected for a quiet boot under ntdll:reg and disproved; it is a limit
     * worth having anyway.) */
    if (g_pending) {
        flush_behind();
    }
    if (!held) {
        io_unlock();
    }
}

/* The rights that change a key or what is under it. */
#define KEY_CHANGES (KEY_SET_VALUE | KEY_CREATE_SUB_KEY | 0x0020u /* KEY_CREATE_LINK */ | VIBEOS_DELETE | \
                     0x00040000u /* WRITE_DAC */ | 0x00080000u /* WRITE_OWNER */)

/* Is the caller the superuser? Machine keys are the system's: anybody else
 * reads them and changes nothing (v8 review, M-137). Until security
 * descriptors exist (WO-092) this stands in for HKLM's: Windows grants
 * Users read on HKLM and its administrators the rest. */
static int caller_privileged(void) {
    vibeos_cred_t me;

    nt_cred(&me);
    return me.euid == 0u;
}

/* Does `k`, or the path `n` units long under it, lie under \Registry\Machine? */
static int machine_key(vibeos_reg_key_t k, const uint16_t *path, uint32_t n) {
    static const char machine[] = "MACHINE";
    uint16_t top[8];
    uint32_t len = 0, i;

    if (vibeos_reg_top(k, top, sizeof(top), &len) == VIBEOS_STATUS_BUFFER_OVERFLOW) {
        return 0;   /* a name longer than MACHINE's is not MACHINE */
    }
    if (len == 0u) {   /* the root: the path's first name decides */
        for (len = 0; len < n && path[len] != '\\'; len++) {
        }
        if (len != 7u) {
            return 0;
        }
        for (i = 0; i < 7u; i++) {
            if (vibeos_reg_upcase(path[i]) != (uint16_t)machine[i]) {
                return 0;
            }
        }
        return 1;
    }
    if (len != 14u) {
        return 0;
    }
    for (i = 0; i < 7u; i++) {
        if (vibeos_reg_upcase(top[i]) != (uint16_t)machine[i]) {
            return 0;
        }
    }
    return 1;
}

/* ---- a user's own keys (M-285) ------------------------------------------------------------
 *
 * \Registry\User\.DEFAULT is every program's HKEY_CURRENT_USER until there are
 * tokens to name another (WO-086). For anybody but the superuser it is that
 * user's own key, named as Samba names a Unix user's SID, and the other
 * users' are refused: it was one hive all of them read and wrote. */

static uint32_t own_path(uint32_t uid, char *out) {
    static const char head[] = "USER\\S-1-22-1-";
    char d[10];
    uint32_t n = 0, k = 0;

    for (; head[n]; n++) {
        out[n] = head[n];
    }
    do {
        d[k++] = (char)('0' + uid % 10u);
        uid /= 10u;
    } while (uid != 0u);
    while (k != 0u) {
        out[n++] = d[--k];
    }
    out[n] = 0;
    return n;
}

static int same_name(const uint16_t *p, uint32_t n, const char *s) {
    uint32_t i;

    for (i = 0; i < n && s[i]; i++) {
        if (vibeos_reg_upcase(p[i]) != vibeos_reg_upcase((uint16_t)(unsigned char)s[i])) {
            return 0;
        }
    }
    return i == n && s[i] == 0;
}

/* The caller's own key, made with what HKCU always has the first time. */
static uint32_t own_key(uint32_t uid, vibeos_reg_key_t *k) {
    static const char *const sub[] = { "\\Software", "\\Environment" };
    char path[40];
    uint32_t n = own_path(uid, path), i, j, st = reg_open_ascii(path, 0, k);

    if (st != VIBEOS_STATUS_OBJECT_NAME_NOT_FOUND) {
        return st;
    }
    for (i = 0; i < 2u; i++) {
        for (j = 0; sub[i][j]; j++) {
            path[n + j] = sub[i][j];
        }
        path[n + j] = 0;
        st = reg_open_ascii(path, 1, k);
        if (st != VIBEOS_STATUS_SUCCESS) {
            return st;
        }
        vibeos_reg_unref(*k);
    }
    path[n] = 0;
    return reg_open_ascii(path, 0, k);
}

/* g_path under `base`, with the user it names judged and .DEFAULT made the
 * caller's own. */
static uint32_t user_path(vibeos_reg_key_t base, uint32_t *n) {
    vibeos_reg_key_t mine;
    vibeos_cred_t me;
    char own[40];
    uint16_t top[4];
    uint32_t depth = vibeos_reg_depth(base), at = 0, end, len, i, st;

    nt_cred(&me);
    if (me.euid == 0u || depth > 1u || *n == 0u) {
        return VIBEOS_STATUS_SUCCESS;
    }
    if (depth == 0u) {
        for (at = 0; at < *n && g_path[at] != '\\'; at++) {
        }
        if (at >= *n || !same_name(g_path, at, "USER")) {
            return VIBEOS_STATUS_SUCCESS;   /* Machine, User itself, or no key at all */
        }
        at++;
    } else if (vibeos_reg_top(base, top, sizeof(top), &len) != VIBEOS_STATUS_SUCCESS || len != sizeof(top) ||
               !same_name(top, 4u, "USER")) {
        return VIBEOS_STATUS_SUCCESS;
    }
    for (end = at; end < *n && g_path[end] != '\\'; end++) {
    }
    len = own_path(me.euid, own) - 5u;   /* past "USER\\" */
    if (same_name(g_path + at, end - at, ".DEFAULT")) {
        uint32_t tail = *n - end, to = at + len;

        if (to + tail > PATH_UNITS) {
            return VIBEOS_STATUS_INVALID_PARAMETER;
        }
        for (i = 0; i < tail; i++) {   /* the own name is never the shorter: from the end */
            g_path[to + tail - 1u - i] = g_path[end + tail - 1u - i];
        }
        for (i = 0; i < len; i++) {
            g_path[at + i] = (uint16_t)(unsigned char)own[5u + i];
        }
        *n = to + tail;
    } else if (!same_name(g_path + at, end - at, own + 5)) {
        return VIBEOS_STATUS_ACCESS_DENIED;
    }
    st = own_key(me.euid, &mine);
    if (st == VIBEOS_STATUS_SUCCESS) {
        vibeos_reg_unref(mine);
    }
    return st;
}

/* `cost` more for the user whose tree `k` is in, or - from a key above every
 * user's - for the caller. The superuser has the machine's quota only. */
static uint32_t user_charge(vibeos_reg_key_t k, uint32_t cost) {
    vibeos_reg_key_t mine;
    vibeos_cred_t me;
    uint32_t st;

    nt_cred(&me);
    if (me.euid == 0u) {
        return VIBEOS_STATUS_SUCCESS;
    }
    if (vibeos_reg_depth(k) >= 2u) {
        return vibeos_reg_charge(k, cost, REG_USER_SHARE);
    }
    st = own_key(me.euid, &mine);
    if (st == VIBEOS_STATUS_SUCCESS) {
        st = vibeos_reg_charge(mine, cost, REG_USER_SHARE);
        vibeos_reg_unref(mine);
    }
    return st;
}

/* A handle for `k`, whose reference it takes over; written to `out_u`. */
static uint32_t key_handle(vibeos_reg_key_t k, uint32_t want, uint32_t attributes, uint64_t out_u) {
    vibeos_file_t *f;
    uint64_t h = 0;
    uint32_t st, access = nt_map_access(&g_nt_key_ops, want);

    /* A machine key, or the one all the users' are under, for anybody but the
     * superuser: MAXIMUM_ALLOWED gets what is allowed, a right that changes it
     * is refused outright (M-137). */
    if ((access & KEY_CHANGES) != 0u && (machine_key(k, 0, 0u) || vibeos_reg_depth(k) < 2u) && !caller_privileged()) {
        if ((want & VIBEOS_MAXIMUM_ALLOWED) == 0u) {
            vibeos_reg_unref(k);
            return VIBEOS_STATUS_ACCESS_DENIED;
        }
        access &= ~KEY_CHANGES;
    }
    f = vibeos_file_alloc(&g_nt_key_ops, 0);
    if (!f) {
        vibeos_reg_unref(k);
        return VIBEOS_STATUS_INSUFFICIENT_RESOURCES;
    }
    f->nt_key = (uint64_t)k.idx | ((uint64_t)k.gen << 32);
    f->nt_watch = 0;
    st = nt_handle_install(f, access, attributes, &h);
    if (st != VIBEOS_STATUS_SUCCESS) {
        return st;   /* the install released the description, and with it the key */
    }
    if (nt_copy_out(out_u, &h, sizeof(h)) != 0) {
        (void)nt_close_handle(h);
        return VIBEOS_STATUS_ACCESS_VIOLATION;
    }
    return VIBEOS_STATUS_SUCCESS;
}

/* The key a handle names, with `need` granted; referenced. */
static uint32_t key_ref(uint64_t h, uint32_t need, vibeos_reg_key_t *k) {
    vibeos_file_t *f;
    uint32_t st = nt_handle_ref(h, &g_nt_key_ops, need, &f, 0);

    if (st != VIBEOS_STATUS_SUCCESS) {
        return st;
    }
    *k = key_of(f);
    vibeos_reg_ref(*k);
    vibeos_file_put(f);
    return VIBEOS_STATUS_SUCCESS;
}

/* The path a key's handle names it by. A deleted key has none. */
uint32_t nt_key_object_name(const vibeos_file_t *f, uint8_t *out, uint32_t cap) {
    uint32_t n = 0, st;

    io_lock();
    st = vibeos_reg_path(key_of(f), (uint16_t *)(void *)out, cap, &n);
    io_unlock();
    return st == VIBEOS_STATUS_SUCCESS || st == VIBEOS_STATUS_BUFFER_OVERFLOW ? n : 0u;
}

/* A UNICODE_STRING of the program's, into `out` (`cap` units). */
static uint32_t read_ustring(uint64_t us, uint16_t *out, uint32_t cap, uint32_t *n) {
    uint8_t s[16];
    uint64_t buf;
    uint32_t len;

    if (us == 0u || nt_copy_in(s, us, sizeof(s)) != 0) {
        return VIBEOS_STATUS_ACCESS_VIOLATION;
    }
    len = (uint32_t)s[0] | ((uint32_t)s[1] << 8);
    buf = 0;
    for (*n = 0; *n < 8u; (*n)++) {
        buf |= (uint64_t)s[8u + *n] << (8u * *n);
    }
    if ((len & 1u) || len / 2u > cap) {
        return VIBEOS_STATUS_INVALID_PARAMETER;
    }
    if (len != 0u && nt_copy_in(out, buf, len) != 0) {
        return VIBEOS_STATUS_ACCESS_VIOLATION;
    }
    *n = len / 2u;
    return VIBEOS_STATUS_SUCCESS;
}

/* Is `top` (upper case) the first name of g_path, which begins with a
 * backslash? */
static int path_top(uint32_t n, const char *top) {
    uint32_t i;

    for (i = 0; top[i]; i++) {
        if (i + 1u >= n || vibeos_reg_upcase(g_path[i + 1u]) != (uint16_t)(unsigned char)top[i]) {
            return 0;
        }
    }
    return i + 1u == n || g_path[i + 1u] == '\\';
}

/* A path from the top, in g_path, made one under \Registry: the name itself
 * goes. */
static uint32_t under_registry(uint32_t *n) {
    static const char *const others[] = { "??", "DOSDEVICES", "DEVICE", "BASENAMEDOBJECTS", "SESSIONS" };
    uint32_t i, start;

    if (*n == 0u || g_path[0] != '\\') {
        return VIBEOS_STATUS_OBJECT_PATH_SYNTAX_BAD;
    }
    if (*n == 1u) {
        return VIBEOS_STATUS_OBJECT_TYPE_MISMATCH;   /* "\", a directory */
    }
    if (g_path[1] == '\\') {
        return VIBEOS_STATUS_OBJECT_NAME_INVALID;
    }
    if (!path_top(*n, "REGISTRY")) {
        for (i = 0; i < sizeof(others) / sizeof(others[0]); i++) {
            if (path_top(*n, others[i])) {
                return VIBEOS_STATUS_OBJECT_TYPE_MISMATCH;   /* another namespace's object */
            }
        }
        for (i = 1u; i < *n && g_path[i] != '\\'; i++) {
        }
        return i < *n ? VIBEOS_STATUS_OBJECT_PATH_NOT_FOUND : VIBEOS_STATUS_OBJECT_NAME_NOT_FOUND;
    }
    i = sizeof("\\REGISTRY") - 1u;
    start = *n > i ? i + 1u : i;
    for (i = start; i < *n; i++) {
        g_path[i - start] = g_path[i];
    }
    *n -= start;
    return VIBEOS_STATUS_SUCCESS;
}

/* OBJECT_ATTRIBUTES as a key to start from and a path under it: a root key's
 * handle and a relative path, or no root and a path under \Registry. The key
 * is referenced, the path is in g_path. */
static uint32_t key_from_oa(uint64_t oa, vibeos_reg_key_t *base, uint32_t *n, uint32_t *attributes,
                            uint64_t *root_h) {
    uint8_t a[32];
    uint64_t root = 0, name = 0;
    uint32_t st, i, at;

    if (oa == 0u || nt_copy_in(a, oa, sizeof(a)) != 0) {
        return VIBEOS_STATUS_ACCESS_VIOLATION;
    }
    if (((uint32_t)a[0] | ((uint32_t)a[1] << 8) | ((uint32_t)a[2] << 16) | ((uint32_t)a[3] << 24)) !=
        VIBEOS_OA_SIZE) {
        return VIBEOS_STATUS_INVALID_PARAMETER;
    }
    for (i = 0; i < 8u; i++) {
        root |= (uint64_t)a[8u + i] << (8u * i);
        name |= (uint64_t)a[16u + i] << (8u * i);
    }
    *attributes = (uint32_t)a[24] | ((uint32_t)a[25] << 8) | ((uint32_t)a[26] << 16) |
                  ((uint32_t)a[27] << 24);
    st = read_ustring(name, g_path, PATH_UNITS, n);
    if (st != VIBEOS_STATUS_SUCCESS) {
        return st;
    }
    /* "Software\" names Software and "a\\b" a\b, as Windows reads them; two at
     * the very start stay, and are refused. */
    for (i = at = *n < 2u ? *n : 2u; i < *n; i++) {
        if (g_path[i] != '\\' || g_path[at - 1u] != '\\') {
            g_path[at++] = g_path[i];
        }
    }
    *n = at;
    while (*n > 1u && g_path[*n - 1u] == '\\' && (*n > 2u || g_path[0] != '\\')) {
        (*n)--;
    }
    *root_h = root;
    if (root != 0u) {
        if (*n > 0u && g_path[0] == '\\') {
            return VIBEOS_STATUS_OBJECT_PATH_SYNTAX_BAD;
        }
        return key_ref(root, 0u, base);
    }
    st = under_registry(n);
    if (st == VIBEOS_STATUS_SUCCESS) {
        *base = vibeos_reg_root();
    }
    return st;
}

/* Is g_path, from \Registry, \Registry\A or under it? The hives there are
 * their programs' own: reached by the handle the load gave, never by name. */
static int app_path(uint32_t n) {
    return n >= 1u && vibeos_reg_upcase(g_path[0]) == 'A' && (n == 1u || g_path[1] == '\\');
}

/* Is what g_path names in the hive `h`, a key two levels below \Registry? */
static int in_hive(uint32_t n, vibeos_reg_key_t h) {
    vibeos_reg_key_t top = vibeos_reg_root(), k;
    uint32_t i, parts = 0;
    int in;

    for (i = 0; i < n && (g_path[i] != '\\' || ++parts < 2u); i++) {
    }
    in = vibeos_reg_open(top, g_path, i, &k) == VIBEOS_STATUS_SUCCESS;
    vibeos_reg_unref(top);
    if (in) {
        in = same_key(k, h);
        vibeos_reg_unref(k);
    }
    return in;
}

#define LINKS_MAX 64u   /* links on the way to one key, a circle of them included */

/* The symbolic keys on the way (WO-085), each replaced by where it leads
 * before anything is opened: what key_open and user_path ask, they ask of the
 * key reached. A link in a user's hive leads nowhere else - or a user points
 * his own Software at the machine's, and the superuser's program that writes
 * his settings writes the machine's. *base is given back when this fails. */
static uint32_t follow_links(vibeos_reg_key_t *base, uint32_t *n, uint64_t *root_h, int open_link) {
    uint32_t hops, i, st;

    for (hops = 0;; hops++) {
        vibeos_reg_key_t hive;
        uint32_t units = 0, rest = 0, tail;

        st = vibeos_reg_link_at(*base, g_path, *n, open_link, g_vname, VIBEOS_REG_VALUE_NAME_MAX, &units, &rest,
                                &hive);
        if (st != VIBEOS_STATUS_REPARSE) {
            break;
        }
        tail = *n - rest;
        if (hops == LINKS_MAX || units + tail > PATH_UNITS) {
            st = VIBEOS_STATUS_NAME_TOO_LONG;
            break;
        }
        for (i = 0; i < tail && units < rest; i++) {
            g_path[units + i] = g_path[rest + i];
        }
        for (i = tail; i > 0u && units > rest; i--) {
            g_path[units + i - 1u] = g_path[rest + i - 1u];
        }
        for (i = 0; i < units; i++) {
            g_path[i] = g_vname[i];
        }
        *n = units + tail;
        if (under_registry(n) != VIBEOS_STATUS_SUCCESS || app_path(*n)) {
            st = VIBEOS_STATUS_OBJECT_NAME_NOT_FOUND;   /* relative, or no key's path */
            break;
        }
        vibeos_reg_unref(*base);
        *base = vibeos_reg_root();
        *root_h = 0u;
        st = user_path(*base, n);
        if (st == VIBEOS_STATUS_SUCCESS && !machine_key(hive, 0, 0u) && !in_hive(*n, hive)) {
            st = VIBEOS_STATUS_ACCESS_DENIED;
        }
        if (st != VIBEOS_STATUS_SUCCESS) {
            break;
        }
    }
    if (st != VIBEOS_STATUS_SUCCESS) {
        vibeos_reg_unref(*base);
    }
    return st;
}

/* ---- creating, opening, deleting -------------------------------------------------------- */

static long key_open(uint64_t out_u, uint32_t want, uint64_t oa, int create, uint32_t options,
                     uint64_t disp_u) {
    vibeos_reg_key_t base, k;
    uint32_t st, n = 0, attributes = 0, disp = 0, i;
    uint64_t root_h = 0;
    const uint64_t none = 0;
    const int make_link = create && (options & REG_OPTION_CREATE_LINK) != 0u;

    if (create && (options & ~(REG_OPTION_VOLATILE | REG_OPTION_CREATE_LINK | REG_OPTION_BACKUP |
                               REG_OPTION_OPEN_LINK)) != 0u) {
        return NT_STATUS(VIBEOS_STATUS_INVALID_PARAMETER);
    }
    io_lock();
    reg_start();
    st = key_from_oa(oa, &base, &n, &attributes, &root_h);
    if (st == VIBEOS_STATUS_SUCCESS &&
        (st = vibeos_reg_depth(base) == 0u && app_path(n) ? VIBEOS_STATUS_ACCESS_DENIED : user_path(base, &n)) !=
            VIBEOS_STATUS_SUCCESS) {
        vibeos_reg_unref(base);
    }
    if (st == VIBEOS_STATUS_SUCCESS) {
        st = follow_links(&base, &n, &root_h, make_link || (attributes & VIBEOS_OBJ_OPENLINK) != 0u);
    }
    /* A key that does not exist yet is made only by somebody allowed to add
     * to its parent (v8 review, M-137): the handle it is named under must
     * hold KEY_CREATE_SUB_KEY when it is that parent, as Windows asks, and a
     * machine key is the superuser's to make. One that exists is opened,
     * and key_handle decides what the handle may do with it. */
    if (st == VIBEOS_STATUS_SUCCESS && create) {
        st = vibeos_reg_open(base, g_path, n, &k);
        if (st == VIBEOS_STATUS_SUCCESS && make_link) {
            vibeos_reg_unref(k);
            st = VIBEOS_STATUS_OBJECT_NAME_COLLISION;   /* a link is made, never opened as one */
        } else if (st == VIBEOS_STATUS_SUCCESS) {
            disp = 2u;   /* REG_OPENED_EXISTING_KEY */
        } else if (st == VIBEOS_STATUS_OBJECT_NAME_NOT_FOUND) {
            vibeos_file_t *rf = 0;

            for (i = 0; i < n && g_path[i] != '\\'; i++) {
            }
            /* Not of the superuser, whom the same key opened by its name
             * refuses nothing (ntdll:reg's test_NtRenameKey). */
            if (root_h != 0u && i == n && !caller_privileged() &&
                nt_handle_ref(root_h, &g_nt_key_ops, KEY_CREATE_SUB_KEY, &rf, 0) != VIBEOS_STATUS_SUCCESS) {
                st = VIBEOS_STATUS_ACCESS_DENIED;
            } else if (machine_key(base, g_path, n) && !caller_privileged()) {
                st = VIBEOS_STATUS_ACCESS_DENIED;
            } else if ((st = user_charge(base, VIBEOS_REG_KEY_COST)) == VIBEOS_STATUS_SUCCESS) {
                st = vibeos_reg_create(base, g_path, n,
                                       ((options & REG_OPTION_VOLATILE) ? VIBEOS_REG_VOLATILE : 0u) |
                                           (make_link ? VIBEOS_REG_SYMBOLIC : 0u), &k, &disp);
                if (st == VIBEOS_STATUS_SUCCESS) {
                    watch_named(k);
                }
            }
            if (rf) {
                vibeos_file_put(rf);
            }
        }
        vibeos_reg_unref(base);
    } else if (st == VIBEOS_STATUS_SUCCESS) {
        st = vibeos_reg_open(base, g_path, n, &k);
        vibeos_reg_unref(base);
    }
    if (st == VIBEOS_STATUS_SUCCESS) {
        st = key_handle(k, want, attributes, out_u);
    }
    if (st == VIBEOS_STATUS_SUCCESS && create && disp_u != 0u &&
        nt_copy_out(disp_u, &disp, sizeof(disp)) != 0) {
        st = VIBEOS_STATUS_ACCESS_VIOLATION;
    } else if (st != VIBEOS_STATUS_SUCCESS) {
        (void)nt_copy_out(out_u, &none, sizeof(none));   /* a refused key's handle reads 0 */
    }
    if (create) {
        flush_behind();
    }
    io_unlock();
    return NT_STATUS(st);
}

/* NtCreateKey(KeyHandle, DesiredAccess, ObjectAttributes, TitleIndex, Class,
 * CreateOptions, Disposition). The class is not kept: KeyFullInformation
 * reports none. */
static long nt_create_key(uint64_t out, uint64_t want, uint64_t oa, uint64_t options,
                          uint64_t disp) {
    return key_open(out, (uint32_t)want, oa, 1, (uint32_t)options, disp);
}

/* An open that asks for nothing is refused, by whatever view it asks it. */
static uint32_t open_for_nothing(uint64_t out, uint32_t want) {
    const uint64_t none = 0;

    if ((want & ~0x300u /* KEY_WOW64_64KEY, _32KEY */) != 0u) {
        return VIBEOS_STATUS_SUCCESS;
    }
    return nt_copy_out(out, &none, sizeof(none)) == 0 ? VIBEOS_STATUS_ACCESS_DENIED : VIBEOS_STATUS_ACCESS_VIOLATION;
}

static long nt_open_key(uint64_t out, uint64_t want, uint64_t oa) {
    const uint32_t st = oa != 0u ? open_for_nothing(out, (uint32_t)want) : VIBEOS_STATUS_SUCCESS;

    if (st != VIBEOS_STATUS_SUCCESS) {
        return NT_STATUS(st);
    }
    return key_open(out, (uint32_t)want, oa, 0, 0u, 0u);
}

/* NtOpenKeyEx(KeyHandle, DesiredAccess, ObjectAttributes, OpenOptions): the
 * options are the backup and link ones, neither of which changes an open:
 * what opens a link itself is OBJ_OPENLINK. */
static long nt_open_key_ex(uint64_t out, uint64_t want, uint64_t oa, uint64_t options) {
    if ((uint32_t)options & ~(REG_OPTION_BACKUP | REG_OPTION_OPEN_LINK)) {
        return NT_STATUS(VIBEOS_STATUS_INVALID_PARAMETER);
    }
    return key_open(out, (uint32_t)want, oa, 0, 0u, 0u);
}

static long nt_delete_key(uint64_t h) {
    vibeos_reg_key_t k, p;
    uint32_t st;

    io_lock();
    reg_start();
    st = key_ref(h, VIBEOS_DELETE, &k);
    if (st == VIBEOS_STATUS_SUCCESS) {
        const int under = vibeos_reg_parent(k, &p) == VIBEOS_STATUS_SUCCESS;

        st = vibeos_reg_delete(k);
        if (st == VIBEOS_STATUS_SUCCESS && under) {
            watch_changed(p, WATCH_NAME);
            watch_changed(k, 0u);
        }
        vibeos_reg_unref(k);
    }
    flush_behind();
    io_unlock();
    return NT_STATUS(st);
}

static long nt_rename_key(uint64_t h, uint64_t name_u) {
    vibeos_reg_key_t k;
    uint32_t st, n = 0;

    io_lock();
    reg_start();
    /* The name before the handle's rights, as Windows judges them: an empty
     * name is INVALID_PARAMETER even through a handle that may not write
     * (ntdll:reg's test_NtRenameKey). */
    st = read_ustring(name_u, g_path, PATH_UNITS, &n);
    if (st == VIBEOS_STATUS_SUCCESS && n == 0u) {
        st = VIBEOS_STATUS_INVALID_PARAMETER;
    }
    if (st == VIBEOS_STATUS_SUCCESS) {
        st = key_ref(h, KEY_WRITE & ~VIBEOS_READ_CONTROL, &k);
        if (st == VIBEOS_STATUS_SUCCESS) {
            /* A user's top key is its name: another would be another user's. */
            st = vibeos_reg_depth(k) <= 2u && !caller_privileged() ? VIBEOS_STATUS_ACCESS_DENIED
                                                                   : vibeos_reg_rename(k, g_path, n);
            if (st == VIBEOS_STATUS_SUCCESS) {
                watch_named(k);
            }
            vibeos_reg_unref(k);
        }
    }
    flush_behind();
    io_unlock();
    return NT_STATUS(st);
}

static long nt_flush_key(uint64_t h) {
    vibeos_reg_key_t k;
    uint32_t st;

    io_lock();
    reg_start();
    st = key_ref(h, 0u, &k);
    if (st == VIBEOS_STATUS_SUCCESS) {
        vibeos_reg_unref(k);
        flush_now();
    }
    io_unlock();
    return NT_STATUS(st);
}

/* ---- answering in a program's buffer ------------------------------------------------------
 *
 * Every information class has a fixed part and a variable one. Windows' rule,
 * which Wine's tests check: the length the whole answer needs is always
 * reported; a buffer shorter than the fixed part gets nothing and
 * STATUS_BUFFER_TOO_SMALL; one that holds the fixed part but not the rest gets
 * as much as fits and STATUS_BUFFER_OVERFLOW. */

static uint32_t answer(uint64_t info_u, uint32_t len, uint64_t ret_u, uint32_t fixed, uint32_t total) {
    uint32_t st = VIBEOS_STATUS_SUCCESS, n = total;

    if (ret_u != 0u && nt_copy_out(ret_u, &total, sizeof(total)) != 0) {
        return VIBEOS_STATUS_ACCESS_VIOLATION;
    }
    if (len < fixed) {
        return VIBEOS_STATUS_BUFFER_TOO_SMALL;
    }
    if (len < total) {
        n = len;
        st = VIBEOS_STATUS_BUFFER_OVERFLOW;
    }
    if (n != 0u && nt_copy_out(info_u, g_stage, n) != 0) {
        return VIBEOS_STATUS_ACCESS_VIOLATION;
    }
    return st;
}

static void put32(uint32_t at, uint32_t v) {
    g_stage[at] = (uint8_t)v;
    g_stage[at + 1u] = (uint8_t)(v >> 8);
    g_stage[at + 2u] = (uint8_t)(v >> 16);
    g_stage[at + 3u] = (uint8_t)(v >> 24);
}

static void put64(uint32_t at, uint64_t v) {
    put32(at, (uint32_t)v);
    put32(at + 4u, (uint32_t)(v >> 32));
}

/* A value's record of class `cls` into the staging buffer, from its name (in
 * g_vname, `nlen` bytes), type and data (already at `data_at`). The fixed
 * part's size and the whole's. */
static uint32_t value_record(uint32_t cls, uint32_t type, uint32_t nlen, uint32_t dlen,
                             uint32_t *fixed, uint32_t *total) {
    uint32_t i;

    switch (cls) {
        case VALUE_BASIC:
            *fixed = 12u;
            *total = 12u + nlen;
            put32(0, 0);
            put32(4, type);
            put32(8, nlen);
            for (i = 0; i < nlen; i++) {
                g_stage[12u + i] = ((const uint8_t *)g_vname)[i];
            }
            return VIBEOS_STATUS_SUCCESS;
        case VALUE_FULL:
            *fixed = 20u;
            *total = 20u + nlen + dlen;
            put32(0, 0);
            put32(4, type);
            put32(8, 20u + nlen);   /* DataOffset: right after the name, unaligned as Wine has it */
            put32(12, dlen);
            put32(16, nlen);
            for (i = 0; i < nlen; i++) {
                g_stage[20u + i] = ((const uint8_t *)g_vname)[i];
            }
            return VIBEOS_STATUS_SUCCESS;
        case VALUE_PARTIAL:
            *fixed = 12u;
            *total = 12u + dlen;
            put32(0, 0);
            put32(4, type);
            put32(8, dlen);
            return VIBEOS_STATUS_SUCCESS;
        case VALUE_PARTIAL64:
            *fixed = 8u;
            *total = 8u + dlen;
            put32(0, type);
            put32(4, dlen);
            return VIBEOS_STATUS_SUCCESS;
        default:
            return VIBEOS_STATUS_INVALID_PARAMETER;
    }
}

/* Where a class wants the data, given the name's length: it is fetched
 * there before the record's head is written around it. */
static uint32_t data_at(uint32_t cls, uint32_t nlen) {
    switch (cls) {
        case VALUE_FULL: return 20u + nlen;
        case VALUE_PARTIAL: return 12u;
        case VALUE_PARTIAL64: return 8u;
        default: return 0u;
    }
}

/* ---- values ------------------------------------------------------------------------------- */

/* NtSetValueKey(KeyHandle, ValueName, TitleIndex, Type, Data, DataSize). */
static long nt_set_value_key(uint64_t h, uint64_t name_u, uint64_t type, uint64_t data_u,
                             uint64_t size) {
    vibeos_reg_key_t k;
    uint32_t st, n = 0;

    if ((uint32_t)size > VIBEOS_REG_DATA_MAX) {
        return NT_STATUS(VIBEOS_STATUS_INSUFFICIENT_RESOURCES);
    }
    io_lock();
    reg_start();
    st = key_ref(h, KEY_SET_VALUE, &k);
    if (st == VIBEOS_STATUS_SUCCESS) {
        st = read_ustring(name_u, g_vname, VIBEOS_REG_VALUE_NAME_MAX, &n);
        if (st == VIBEOS_STATUS_SUCCESS && (uint32_t)size != 0u &&
            nt_copy_in(g_stage, data_u, (uint32_t)size) != 0) {
            st = VIBEOS_STATUS_ACCESS_VIOLATION;
        }
        if (st == VIBEOS_STATUS_SUCCESS) {
            st = user_charge(k, VIBEOS_REG_VALUE_COST + n * 2u + (uint32_t)size);
        }
        if (st == VIBEOS_STATUS_SUCCESS) {
            st = vibeos_reg_set(k, g_vname, n, (uint32_t)type, g_stage, (uint32_t)size);
            if (st == VIBEOS_STATUS_SUCCESS) {
                watch_changed(k, WATCH_VALUE);
            }
        }
        vibeos_reg_unref(k);
    }
    flush_behind();
    io_unlock();
    return NT_STATUS(st);
}

/* NtQueryValueKey(KeyHandle, ValueName, Class, Information, Length,
 * ResultLength). */
static long nt_query_value_key(uint64_t h, uint64_t name_u, uint64_t cls, uint64_t info_u,
                               uint64_t len, uint64_t ret_u) {
    vibeos_reg_key_t k;
    uint32_t st, n = 0, type = 0, dlen = 0, fixed = 0, total = 0;

    if ((uint32_t)cls > VALUE_PARTIAL64) {
        return NT_STATUS(VIBEOS_STATUS_INVALID_PARAMETER);
    }
    io_lock();
    reg_start();
    st = key_ref(h, KEY_QUERY_VALUE, &k);
    if (st == VIBEOS_STATUS_SUCCESS) {
        st = read_ustring(name_u, g_vname, VIBEOS_REG_VALUE_NAME_MAX, &n);
        if (st == VIBEOS_STATUS_SUCCESS) {
            uint32_t at = data_at((uint32_t)cls, n * 2u);

            st = vibeos_reg_get(k, g_vname, n, &type, (uint32_t)cls == VALUE_BASIC ? 0 : g_stage + at,
                                STAGE_BYTES - at, &dlen);
        }
        if (st == VIBEOS_STATUS_SUCCESS) {
            st = value_record((uint32_t)cls, type, n * 2u, dlen, &fixed, &total);
        }
        if (st == VIBEOS_STATUS_SUCCESS) {
            st = answer(info_u, (uint32_t)len, ret_u, fixed, total);
        }
        vibeos_reg_unref(k);
    }
    io_unlock();
    return NT_STATUS(st);
}

/* NtEnumerateValueKey(KeyHandle, Index, Class, Information, Length,
 * ResultLength). */
static long nt_enumerate_value_key(uint64_t h, uint64_t index, uint64_t cls, uint64_t info_u,
                                   uint64_t len, uint64_t ret_u) {
    vibeos_reg_key_t k;
    uint32_t st, nlen = 0, type = 0, dlen = 0, fixed = 0, total = 0;

    if ((uint32_t)cls > VALUE_PARTIAL64) {
        return NT_STATUS(VIBEOS_STATUS_INVALID_PARAMETER);
    }
    io_lock();
    reg_start();
    st = key_ref(h, KEY_QUERY_VALUE, &k);
    if (st == VIBEOS_STATUS_SUCCESS) {
        /* The name first, to learn where the data goes after it. */
        st = vibeos_reg_enum_value(k, (uint32_t)index, g_vname, sizeof(g_vname), &nlen, &type, 0, 0,
                                   &dlen);
        if (st == VIBEOS_STATUS_SUCCESS && (uint32_t)cls != VALUE_BASIC) {
            uint32_t at = data_at((uint32_t)cls, nlen), ignored;

            st = vibeos_reg_enum_value(k, (uint32_t)index, 0, 0, &ignored, &type, g_stage + at,
                                       STAGE_BYTES - at, &dlen);
        }
        if (st == VIBEOS_STATUS_SUCCESS) {
            st = value_record((uint32_t)cls, type, nlen, dlen, &fixed, &total);
        }
        if (st == VIBEOS_STATUS_SUCCESS) {
            st = answer(info_u, (uint32_t)len, ret_u, fixed, total);
        }
        vibeos_reg_unref(k);
    }
    io_unlock();
    return NT_STATUS(st);
}

static long nt_delete_value_key(uint64_t h, uint64_t name_u) {
    vibeos_reg_key_t k;
    uint32_t st, n = 0;

    io_lock();
    reg_start();
    st = key_ref(h, KEY_SET_VALUE, &k);
    if (st == VIBEOS_STATUS_SUCCESS) {
        st = read_ustring(name_u, g_vname, VIBEOS_REG_VALUE_NAME_MAX, &n);
        if (st == VIBEOS_STATUS_SUCCESS) {
            st = vibeos_reg_unset(k, g_vname, n);
            if (st == VIBEOS_STATUS_SUCCESS) {
                watch_changed(k, WATCH_VALUE);
            }
        }
        vibeos_reg_unref(k);
    }
    flush_behind();
    io_unlock();
    return NT_STATUS(st);
}

/* ---- saving and loading hives (WO-096) -------------------------------------------------- */

#define REG_FORCE_RESTORE 0x08u
#define REG_APP_HIVE      0x10u

/* NtSaveKey(KeyHandle, FileHandle), and with `load` NtRestoreKey: a key and
 * all it holds out to a file, or replaced by what a file holds. Windows asks
 * a privilege of whoever does either, whatever the handles may do; until
 * there are tokens (WO-086) the superuser has every one. */
static long nt_key_file(uint64_t h, uint64_t file, int load) {
    vibeos_reg_key_t k;
    vibeos_file_t *f;
    uint32_t st;

    if (!caller_privileged()) {
        return NT_STATUS(VIBEOS_STATUS_PRIVILEGE_NOT_HELD);
    }
    f = nt_file_get(file, load ? NT_FILE_READ_DATA : NT_FILE_WRITE_DATA, 0);
    if (!f) {
        return NT_STATUS(VIBEOS_STATUS_INVALID_HANDLE);
    }
    io_lock();
    reg_start();
    st = key_ref(h, load ? KEY_SET_VALUE | KEY_CREATE_SUB_KEY : 0u, &k);
    if (st == VIBEOS_STATUS_SUCCESS) {
        st = load ? hive_from_file(k, f, 0) : hive_to_file(k, f);
        if (st == VIBEOS_STATUS_SUCCESS && load) {
            watch_changed(k, WATCH_NAME | WATCH_VALUE);
        }
        vibeos_reg_unref(k);
    }
    flush_behind();
    io_unlock();
    vibeos_file_put(f);
    return NT_STATUS(st);
}

static long nt_restore_key(uint64_t h, uint64_t file, uint32_t flags) {
    if ((flags & ~REG_FORCE_RESTORE) != 0u) {
        return NT_STATUS(VIBEOS_STATUS_NOT_SUPPORTED);   /* a volatile hive, a refresh */
    }
    return nt_key_file(h, file, 1);
}

/* A slot for one more hive of this caller's, or REG_MOUNTS. */
static uint32_t mount_slot(uint32_t uid) {
    uint32_t i, at = REG_MOUNTS, mine = 0;

    for (i = 0; i < REG_MOUNTS; i++) {
        if (!g_mount[i].file) {
            at = i;
        } else if (g_mount[i].uid == uid) {
            mine++;
        }
    }
    return uid != 0u && mine >= REG_APPS_A_USER ? REG_MOUNTS : at;
}

/* NtLoadKeyEx(TargetKey, SourceFile, Flags, TrustClassKey, Event,
 * DesiredAccess, RootHandle, IoStatus), and NtLoadKey its first two. A hive
 * goes right under Machine or User, which is the superuser's to do, or under
 * A for the program itself, which anybody may: the file is one the caller
 * opens for writing, and what it unpacks to counts in the user's share. */
static long nt_load_key(uint64_t target, uint64_t source, uint32_t flags, uint32_t want, uint64_t out_u) {
    const int app = (flags & REG_APP_HIVE) != 0u;
    vibeos_reg_key_t base, k = { 0, 0 };
    vibeos_file_t *f = 0;
    vibeos_cred_t me;
    uint32_t st, n = 0, attributes = 0, i, parts = 1u, slot = REG_MOUNTS, disp = 0;
    uint64_t root_h = 0;

    if ((flags & ~REG_APP_HIVE) != 0u) {
        return NT_STATUS(VIBEOS_STATUS_INVALID_PARAMETER_3);
    }
    if (app != (out_u != 0u)) {
        return NT_STATUS(VIBEOS_STATUS_INVALID_PARAMETER_7);
    }
    nt_cred(&me);
    if (!app && me.euid != 0u) {
        return NT_STATUS(VIBEOS_STATUS_PRIVILEGE_NOT_HELD);
    }
    st = nt_file_open_kept(source, &f);
    if (st != VIBEOS_STATUS_SUCCESS) {
        return NT_STATUS(st);
    }
    io_lock();
    reg_start();
    st = key_from_oa(target, &base, &n, &attributes, &root_h);
    if (st == VIBEOS_STATUS_SUCCESS) {
        for (i = 0; i < n; i++) {
            parts += g_path[i] == '\\';
        }
        if (n == 0u || vibeos_reg_depth(base) + parts != 2u ||
            app != (vibeos_reg_depth(base) == 0u && app_path(n))) {
            st = VIBEOS_STATUS_INVALID_PARAMETER_1;
        } else if (vibeos_reg_open(base, g_path, n, &k) == VIBEOS_STATUS_SUCCESS) {
            vibeos_reg_unref(k);
            st = VIBEOS_STATUS_OBJECT_NAME_COLLISION;
        } else if ((slot = mount_slot(me.euid)) == REG_MOUNTS) {
            st = VIBEOS_STATUS_INSUFFICIENT_RESOURCES;
        } else {
            st = vibeos_reg_create(base, g_path, n, VIBEOS_REG_MOUNT, &k, &disp);
        }
        vibeos_reg_unref(base);
    }
    if (st != VIBEOS_STATUS_SUCCESS) {
        io_unlock();
        vibeos_file_put(f);
        return NT_STATUS(st);
    }
    st = hive_from_file(k, f, app);
    if (st == VIBEOS_STATUS_SUCCESS && me.euid != 0u) {
        st = vibeos_reg_charge(k, 0u, REG_USER_SHARE);
    }
    if (st != VIBEOS_STATUS_SUCCESS) {
        (void)vibeos_reg_unmount(k);
        io_unlock();
        vibeos_file_put(f);
        return NT_STATUS(st);
    }
    (void)vibeos_reg_dirty(k, 1);
    g_mount[slot].file = f;
    g_mount[slot].key = k;
    g_mount[slot].uid = me.euid;
    g_mount[slot].app = app;
    watch_named(k);
    if (app) {
        vibeos_reg_ref(k);
        st = key_handle(k, want, attributes, out_u);
        mounts_sweep();   /* no handle, no hive */
    }
    io_unlock();
    return NT_STATUS(st);
}

/* NtUnloadKey(TargetKey): what NtLoadKey put there, written back if it
 * changed. Not while anybody has a key of it open. */
static long nt_unload_key(uint64_t target) {
    vibeos_reg_key_t base, k = { 0, 0 }, up;
    uint32_t st, n = 0, attributes = 0, i;
    uint64_t root_h = 0;

    if (!caller_privileged()) {
        return NT_STATUS(VIBEOS_STATUS_PRIVILEGE_NOT_HELD);
    }
    io_lock();
    reg_start();
    st = key_from_oa(target, &base, &n, &attributes, &root_h);
    if (st == VIBEOS_STATUS_SUCCESS) {
        st = vibeos_reg_open(base, g_path, n, &k);
        vibeos_reg_unref(base);
    }
    if (st == VIBEOS_STATUS_SUCCESS) {
        vibeos_reg_unref(k);
        for (i = 0; i < REG_MOUNTS && !(g_mount[i].file && !g_mount[i].app && same_key(g_mount[i].key, k)); i++) {
        }
        if (i == REG_MOUNTS) {
            st = VIBEOS_STATUS_INVALID_PARAMETER;
        } else if (vibeos_reg_held(k)) {
            st = VIBEOS_STATUS_CANNOT_DELETE;
        } else if ((st = mount_save(i)) == VIBEOS_STATUS_SUCCESS) {
            const int under = vibeos_reg_parent(k, &up) == VIBEOS_STATUS_SUCCESS;

            st = vibeos_reg_unmount(k);
            mount_free(i);
            if (under) {
                watch_changed(up, WATCH_NAME);
            }
        }
    }
    io_unlock();
    return NT_STATUS(st);
}

/* ---- describing keys ---------------------------------------------------------------------- */

/* Key `k`'s record of class `cls` in the staging buffer; its name (`nlen`
 * bytes) is already in g_vname - the key's own, or a subkey's. */
static uint32_t key_record(vibeos_reg_key_t k, uint32_t cls, uint32_t nlen, uint64_t last_write,
                           uint32_t *fixed, uint32_t *total) {
    vibeos_reg_info_t in;
    uint32_t i, st;

    switch (cls) {
        case KEY_BASIC:
            *fixed = 16u;
            *total = 16u + nlen;
            put64(0, last_write);
            put32(8, 0);
            put32(12, nlen);
            for (i = 0; i < nlen; i++) {
                g_stage[16u + i] = ((const uint8_t *)g_vname)[i];
            }
            return VIBEOS_STATUS_SUCCESS;
        case KEY_NODE:
            *fixed = 24u;
            *total = 24u + nlen;
            put64(0, last_write);
            put32(8, 0);
            put32(12, 0xFFFFFFFFu);   /* ClassOffset: no class */
            put32(16, 0);
            put32(20, nlen);
            for (i = 0; i < nlen; i++) {
                g_stage[24u + i] = ((const uint8_t *)g_vname)[i];
            }
            return VIBEOS_STATUS_SUCCESS;
        case KEY_FULL:
        case KEY_CACHED:
            st = vibeos_reg_info(k, &in);
            if (st != VIBEOS_STATUS_SUCCESS) {
                return st;
            }
            put64(0, in.last_write);
            put32(8, 0);
            if (cls == KEY_FULL) {
                *fixed = *total = 44u;
                put32(12, 0xFFFFFFFFu);
                put32(16, 0);
                put32(20, in.subkeys);
                put32(24, in.max_subkey_name);
                put32(28, 0);
                put32(32, in.values);
                put32(36, in.max_value_name);
                put32(40, in.max_value_data);
            } else {
                *fixed = 36u;
                *total = 36u;
                put32(12, in.subkeys);
                put32(16, in.max_subkey_name);
                put32(20, in.values);
                put32(24, in.max_value_name);
                put32(28, in.max_value_data);
                put32(32, nlen);
            }
            return VIBEOS_STATUS_SUCCESS;
        default:
            return VIBEOS_STATUS_INVALID_PARAMETER;
    }
}

/* NtEnumerateKey(KeyHandle, Index, Class, Information, Length, ResultLength). */
static long nt_enumerate_key(uint64_t h, uint64_t index, uint64_t cls, uint64_t info_u, uint64_t len,
                             uint64_t ret_u) {
    vibeos_reg_key_t k, sub;
    uint32_t st, nlen = 0, fixed = 0, total = 0;
    uint64_t lw = 0;

    if ((uint32_t)cls > KEY_FULL) {
        return NT_STATUS(VIBEOS_STATUS_INVALID_PARAMETER);
    }
    io_lock();
    reg_start();
    st = key_ref(h, KEY_ENUMERATE_SUB_KEYS, &k);
    if (st == VIBEOS_STATUS_SUCCESS) {
        st = vibeos_reg_enum_key(k, (uint32_t)index, g_vname, sizeof(g_vname), &nlen, &lw);
        if (st == VIBEOS_STATUS_SUCCESS) {
            sub = k;
            if ((uint32_t)cls == KEY_FULL) {
                st = vibeos_reg_open(k, g_vname, nlen / 2u, &sub);
            }
            if (st == VIBEOS_STATUS_SUCCESS) {
                st = key_record(sub, (uint32_t)cls, nlen, lw, &fixed, &total);
                if ((uint32_t)cls == KEY_FULL) {
                    vibeos_reg_unref(sub);
                }
            }
        }
        if (st == VIBEOS_STATUS_SUCCESS) {
            st = answer(info_u, (uint32_t)len, ret_u, fixed, total);
        }
        vibeos_reg_unref(k);
    }
    io_unlock();
    return NT_STATUS(st);
}

/* NtQueryKey(KeyHandle, Class, Information, Length, ResultLength). The name
 * class asks nothing of the handle; the rest, KEY_QUERY_VALUE. */
static long nt_query_key(uint64_t h, uint64_t cls, uint64_t info_u, uint64_t len, uint64_t ret_u) {
    vibeos_reg_key_t k;
    vibeos_reg_info_t in;
    uint32_t st, nlen = 0, fixed = 0, total = 0;

    if ((uint32_t)cls > KEY_CACHED) {
        return NT_STATUS(VIBEOS_STATUS_INVALID_PARAMETER);
    }
    io_lock();
    reg_start();
    st = key_ref(h, (uint32_t)cls == KEY_NAME ? 0u : KEY_QUERY_VALUE, &k);
    if (st == VIBEOS_STATUS_SUCCESS) {
        if ((uint32_t)cls == KEY_NAME) {
            st = vibeos_reg_path(k, (uint16_t *)(void *)(g_stage + 4u), STAGE_BYTES - 4u, &nlen);
            if (st == VIBEOS_STATUS_SUCCESS) {
                put32(0, nlen);
                fixed = 4u;
                total = 4u + nlen;
            }
        } else {
            st = vibeos_reg_name(k, g_vname, sizeof(g_vname), &nlen);
            if (st == VIBEOS_STATUS_SUCCESS) {
                st = vibeos_reg_info(k, &in);
            }
            if (st == VIBEOS_STATUS_SUCCESS) {
                st = key_record(k, (uint32_t)cls, nlen, in.last_write, &fixed, &total);
            }
        }
        if (st == VIBEOS_STATUS_SUCCESS) {
            st = answer(info_u, (uint32_t)len, ret_u, fixed, total);
        }
        vibeos_reg_unref(k);
    }
    io_unlock();
    return NT_STATUS(st);
}

/* NtNotifyChangeKey(KeyHandle, Event, ApcRoutine, ApcContext, IoStatusBlock,
 * CompletionFilter, WatchTree, Buffer, BufferSize, Asynchronous). Nothing says
 * what changed, on Windows either. The status block is not written after the
 * call: the change may be another process's. */
static long nt_notify_key(uint64_t h, uint64_t event, uint64_t apc, uint32_t filter, int subtree, int async) {
    vibeos_file_t *f = 0, *ev = 0;
    uint32_t st, i, mine = 0, at = WATCHES;
    const int me = ks_current();
    const uint32_t owner = me >= 0 ? ks_id(me)->tgid : 0u;

    if (apc != 0u) {
        return NT_STATUS(VIBEOS_STATUS_NOT_IMPLEMENTED);
    }
    if ((filter & ~WATCH_FILTERS) != 0u) {
        return NT_STATUS(VIBEOS_STATUS_INVALID_PARAMETER);
    }
    if (event != 0u && (st = nt_io_event(event, 0)) != VIBEOS_STATUS_SUCCESS) {
        return NT_STATUS(st);
    }
    st = nt_handle_ref(h, &g_nt_key_ops, KEY_NOTIFY, &f, 0);
    if (st == VIBEOS_STATUS_SUCCESS && async && event != 0u) {
        st = nt_handle_ref(event, &g_nt_event_ops, VIBEOS_EVENT_MODIFY_STATE, &ev, 0);
    }
    if (st != VIBEOS_STATUS_SUCCESS) {
        if (f) {
            vibeos_file_put(f);
        }
        return NT_STATUS(st);
    }
    io_lock();
    for (i = 0; i < WATCHES; i++) {
        mine += g_watch[i].f != 0 && g_watch[i].owner == owner;
        at = at == WATCHES && !g_watch[i].f ? i : at;
    }
    if (at == WATCHES || mine >= WATCHES / 4u) {
        st = VIBEOS_STATUS_INSUFFICIENT_RESOURCES;
    } else {
        if (f->nt_watch == 0u) {
            f->nt_watch = WATCH_ASKED | (subtree ? WATCH_SUBTREE : 0u) | filter;
        }
        /* Asynchronous and with no event, there is nobody to tell. */
        if (ev || !async) {
            g_watch[at].f = f;
            g_watch[at].event = ev;
            g_watch[at].owner = owner;
            g_watch[at].told = 0;
            ev = 0;
        }
        st = VIBEOS_STATUS_PENDING;
    }
    io_unlock();
    if (ev) {
        vibeos_file_put(ev);
    }
    /* Not asynchronous: waited for here, holding the key's description. */
    while (st == VIBEOS_STATUS_PENDING && !async) {
        const int stop = nt_interrupted(me);

        io_lock();
        if (g_watch[at].told || stop) {
            st = g_watch[at].told ? VIBEOS_STATUS_SUCCESS : VIBEOS_STATUS_ALERTED;
            g_watch[at].f = 0;
        }
        io_unlock();
        if (st == VIBEOS_STATUS_PENDING) {
            ks_wait_tick();
        }
    }
    vibeos_file_put(f);
    if (st == VIBEOS_STATUS_SUCCESS && event != 0u) {
        (void)nt_io_event(event, 1);
    }
    return NT_STATUS(st);
}

#define NT_KEY_SERVICES(X) \
    X(VIBEOS_NT_NR_NtNotifyChangeKey, NtNotifyChangeKey, READ, \
      PTRS(OUT(4, 16)), \
      nt_notify_key(ARG(0), ARG(1), ARG(2), NT_ARG32(5), (ARG(6) & 0xFFu) != 0u, (ARG(9) & 0xFFu) != 0u)) \
    X(VIBEOS_NT_NR_NtNotifyChangeMultipleKeys, NtNotifyChangeMultipleKeys, READ, \
      PTRS(OUT(6, 16)), \
      NT_ARG32(1) != 0u ? NT_STATUS(VIBEOS_STATUS_NOT_SUPPORTED) \
                        : nt_notify_key(ARG(0), ARG(3), ARG(4), NT_ARG32(7), (ARG(8) & 0xFFu) != 0u, \
                                        (ARG(11) & 0xFFu) != 0u)) \
    X(VIBEOS_NT_NR_NtCreateKey, NtCreateKey, OPEN, \
      PTRS(OUT(0, 8), IN(2, 48), OUT_OPT(6, 4)), \
      nt_create_key(ARG(0), NT_ARG32(1), ARG(2), NT_ARG32(5), ARG(6))) \
    X(VIBEOS_NT_NR_NtOpenKey, NtOpenKey, OPEN, \
      PTRS(OUT(0, 8), IN(2, 48)), \
      nt_open_key(ARG(0), NT_ARG32(1), ARG(2))) \
    X(VIBEOS_NT_NR_NtOpenKeyEx, NtOpenKeyEx, OPEN, \
      PTRS(OUT(0, 8), IN(2, 48)), \
      nt_open_key_ex(ARG(0), NT_ARG32(1), ARG(2), NT_ARG32(3))) \
    X(VIBEOS_NT_NR_NtDeleteKey, NtDeleteKey, UNLINK_AT, NOPTR, nt_delete_key(ARG(0))) \
    X(VIBEOS_NT_NR_NtRenameKey, NtRenameKey, RENAME, \
      PTRS(IN(1, 16)), nt_rename_key(ARG(0), ARG(1))) \
    X(VIBEOS_NT_NR_NtFlushKey, NtFlushKey, FSYNC, NOPTR, nt_flush_key(ARG(0))) \
    X(VIBEOS_NT_NR_NtSaveKey, NtSaveKey, WRITE, NOPTR, nt_key_file(ARG(0), ARG(1), 0)) \
    X(VIBEOS_NT_NR_NtRestoreKey, NtRestoreKey, READ, NOPTR, nt_restore_key(ARG(0), ARG(1), NT_ARG32(2))) \
    X(VIBEOS_NT_NR_NtLoadKey, NtLoadKey, OPEN, \
      PTRS(IN(0, 48), IN(1, 48)), nt_load_key(ARG(0), ARG(1), 0u, 0u, 0u)) \
    X(VIBEOS_NT_NR_NtLoadKey2, NtLoadKey2, OPEN, \
      PTRS(IN(0, 48), IN(1, 48)), nt_load_key(ARG(0), ARG(1), NT_ARG32(2), 0u, 0u)) \
    X(VIBEOS_NT_NR_NtLoadKeyEx, NtLoadKeyEx, OPEN, \
      PTRS(IN(0, 48), IN(1, 48), OUT_OPT(6, 8)), \
      nt_load_key(ARG(0), ARG(1), NT_ARG32(2), NT_ARG32(5), ARG(6))) \
    X(VIBEOS_NT_NR_NtUnloadKey, NtUnloadKey, CLOSE, PTRS(IN(0, 48)), nt_unload_key(ARG(0))) \
    X(VIBEOS_NT_NR_NtSetValueKey, NtSetValueKey, WRITE, \
      PTRS(IN(1, 16)), \
      nt_set_value_key(ARG(0), ARG(1), NT_ARG32(3), ARG(4), NT_ARG32(5))) \
    X(VIBEOS_NT_NR_NtQueryValueKey, NtQueryValueKey, READ, \
      PTRS(IN(1, 16), NT_OUT_BUF(3, 4), OUT_OPT(5, 4)), \
      nt_query_value_key(ARG(0), ARG(1), NT_ARG32(2), ARG(3), NT_ARG32(4), ARG(5))) \
    X(VIBEOS_NT_NR_NtEnumerateValueKey, NtEnumerateValueKey, READ, \
      PTRS(NT_OUT_BUF(3, 4), OUT_OPT(5, 4)), \
      nt_enumerate_value_key(ARG(0), NT_ARG32(1), NT_ARG32(2), ARG(3), NT_ARG32(4), ARG(5))) \
    X(VIBEOS_NT_NR_NtDeleteValueKey, NtDeleteValueKey, WRITE, \
      PTRS(IN(1, 16)), nt_delete_value_key(ARG(0), ARG(1))) \
    X(VIBEOS_NT_NR_NtEnumerateKey, NtEnumerateKey, READ, \
      PTRS(NT_OUT_BUF(3, 4), OUT_OPT(5, 4)), \
      nt_enumerate_key(ARG(0), NT_ARG32(1), NT_ARG32(2), ARG(3), NT_ARG32(4), ARG(5))) \
    X(VIBEOS_NT_NR_NtQueryKey, NtQueryKey, READ, \
      PTRS(NT_OUT_BUF(2, 3), OUT_OPT(4, 4)), \
      nt_query_key(ARG(0), NT_ARG32(1), ARG(2), NT_ARG32(3), ARG(4)))

NT_DEFINE_SERVICES(key, NT_KEY_SERVICES)

/* A change flush_behind left for later, written: by the first service of any
 * kind once its time has come, and `now` when a process ends. Until 2026-12-24
 * only another registry call did, so what a program set in the second after a
 * save waited for one (WO-088). */
void nt_reg_settle(int now) {
    if (!__atomic_load_n(&g_pending, __ATOMIC_RELAXED)) {
        return;
    }
    io_lock();
    if (g_pending) {
        if (now) {
            flush_now();
        } else {
            flush_behind();
        }
    }
    io_unlock();
}

/* The registry as a reboot leaves it: whatever was pending written, and the
 * next call starts it again from its hives. For the host tests, which have no
 * reboot to ask for. */
void nt_reg_restart(void) {
    uint32_t i;

    io_lock();
    if (g_started && g_pending) {
        flush_now();
    }
    for (i = 0; i < REG_MOUNTS; i++) {
        if (g_mount[i].file) {
            mount_free(i);
        }
    }
    vibeos_reg_fini();   /* the memory too, as a reboot gives it back */
    g_started = 0;
    g_pending = 0;
    g_no_volume = 0;
    io_unlock();
}
