/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Filesystem dispatch: mount a driver, call it through function pointers.
 *
 * Deliberately thin. Everything hard belongs to the drivers; this file exists
 * so the syscall layer stops naming one of them. Portable, so the refusal
 * cases - an unmounted volume, a driver that does not implement an operation -
 * can be tested without a disk, and those are the cases a boot never shows
 * because a booted system always has its volume.
 */

#include "vibeos/vfs.h"
#include "vibeos/path.h"
#include "vibeos/mbz.h"
#include "vibeos/abi_linux.h"

/* A driver that asked to be serialised is entered holding its mount's lock;
 * the VFS takes it, so the driver needs none of its own. */
static void (*g_mlock)(volatile uint32_t *word);
static void (*g_munlock)(volatile uint32_t *word);

void vibeos_fs_set_mount_lock(void (*lock)(volatile uint32_t *word), void (*unlock)(volatile uint32_t *word)) {
    g_mlock = lock;
    g_munlock = unlock;
}

/* One more operation inside, unless the mount was closed: an unmount closes it
 * in the same exchange that finds nobody inside, so an operation that found
 * this mount by name and had not entered yet is refused here rather than run on
 * a driver whose state is being taken away (M-228). */
static int fs_count(vibeos_fsmount_t *mnt) {
    uint32_t n = __atomic_load_n(&mnt->inflight, __ATOMIC_ACQUIRE);

    do {
        if (n & VIBEOS_FS_CLOSED) {
            return 0;
        }
    } while (!__atomic_compare_exchange_n(&mnt->inflight, &n, n + 1u, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE));
    return 1;
}

int vibeos_fs_hold(vibeos_fsmount_t *mnt) { return mnt && fs_count(mnt); }

void vibeos_fs_drop(vibeos_fsmount_t *mnt) { __atomic_sub_fetch(&mnt->inflight, 1u, __ATOMIC_ACQ_REL); }

static void fs_lock(vibeos_fsmount_t *mnt) {
    if (mnt->self != mnt) {
        vibeos_mbz_hit(VIBEOS_MBZ_MOUNT_COPIED, mnt->flags);   /* see vfs.h */
    }
    if (mnt->ops->serialize && g_mlock) {
        g_mlock(&mnt->lock_word);
    }
}

static int fs_enter(vibeos_fsmount_t *mnt) {
    if (!fs_count(mnt)) {
        return 0;
    }
    fs_lock(mnt);
    return 1;
}

/* For whoever has it open already: the names are held, or this is the shutdown
 * or the reopening of a mount nobody else can enter. */
static void fs_enter_held(vibeos_fsmount_t *mnt) {
    __atomic_add_fetch(&mnt->inflight, 1u, __ATOMIC_ACQ_REL);
    fs_lock(mnt);
}

static void fs_leave(vibeos_fsmount_t *mnt) {
    if (mnt->ops->serialize && g_munlock) {
        g_munlock(&mnt->lock_word);
    }
    __atomic_sub_fetch(&mnt->inflight, 1u, __ATOMIC_ACQ_REL);
}

/* Mounted read-only (hierarchy F2 step 4): every writing operation is EROFS
 * before the filesystem is asked, whatever it could do. The kernel's own
 * writes through these wrappers are refused too - a mount marked ro is one
 * nobody writes, not one only programs do not. */
static int fs_ro(const vibeos_fsmount_t *mnt) {
    return vibeos_fs_is_mounted(mnt) && (mnt->flags & VIBEOS_MNT_RO) != 0u;
}

int vibeos_fs_mount(vibeos_fsmount_t *mnt, const vibeos_fs_ops_t *ops,
                     void *fs, const char *type) {
    if (!mnt || !ops || !ops->lookup || !ops->read_at) {
        /* lookup and read_at are the minimum: a filesystem that cannot resolve
         * a name or read a byte is not one. Everything else may be absent, and
         * the wrappers below report that as a refusal rather than a crash. */
        return -1;
    }
    /* All of it first, then what is given: filled field by field, the umask
     * and the in-flight count added on 2026-11-26 were whatever the caller's
     * stack held - a Debug test's mount took the permission bits off every
     * node, while every Release build happened to find zeros. CLAUDE.md's
     * "a struct filled field by field gains a hole", again. */
    {
        uint8_t *p = (uint8_t *)mnt;
        uint32_t i;

        /* Closed until the rest of it is in place: an entry that is used again
         * may still be looked at by somebody who found the last mount here. */
        __atomic_store_n(&mnt->inflight, VIBEOS_FS_CLOSED, __ATOMIC_RELEASE);
        for (i = 0; i < (uint32_t)sizeof(*mnt); i++) {
            if (&p[i] < (uint8_t *)&mnt->inflight || &p[i] >= (uint8_t *)(&mnt->inflight + 1)) {
                p[i] = 0;
            }
        }
    }
    mnt->ops = ops;
    mnt->fs = fs;
    mnt->type = type;
    mnt->mounted = 1;
    mnt->self = mnt;
    __atomic_store_n(&mnt->inflight, 0u, __ATOMIC_RELEASE);
    return 0;
}

void vibeos_fs_unmount(vibeos_fsmount_t *mnt) {
    if (mnt) {
        __atomic_fetch_or(&mnt->inflight, VIBEOS_FS_CLOSED, __ATOMIC_ACQ_REL);
        mnt->mounted = 0;
        /* `ops` stays: it is a constant table, and somebody who asked whether
         * this was mounted a moment ago reads it before the count above
         * refuses them. */
        mnt->fs = 0;
    }
}

int vibeos_fs_is_mounted(const vibeos_fsmount_t *mnt) {
    return (mnt && mnt->mounted && mnt->ops) ? 1 : 0;
}

const char *vibeos_fs_type(const vibeos_fsmount_t *mnt) {
    return (mnt && mnt->mounted && mnt->type) ? mnt->type : "none";
}

/* A node as every caller may read it (L1): zeroed before the driver is asked,
 * because five drivers were written before most of these fields existed and a
 * field a driver never heard of must not carry stack garbage into stat; then
 * completed from what the driver did say. */
static void fs_node_clear(vibeos_fs_node_t *n) {
    uint8_t *p = (uint8_t *)n;
    uint32_t i;
    for (i = 0; i < sizeof(*n); i++) {
        p[i] = 0;
    }
}

static void fs_node_complete(const vibeos_fsmount_t *mnt, vibeos_fs_node_t *n) {
    if ((n->mode & VIBEOS_S_IFMT) == 0u) {
        n->mode |= n->is_dir ? VIBEOS_S_IFDIR : VIBEOS_S_IFREG;
        if ((n->mode & 07777u) == 0u) {
            n->mode |= n->is_dir ? 0755u : 0644u;
        }
    }
    n->mode &= ~(mnt->umask & 0777u);
    n->is_dir = (n->mode & VIBEOS_S_IFMT) == VIBEOS_S_IFDIR;
    if (n->nlink == 0u && !n->unlinked) {
        n->nlink = 1u;
    }
}

int vibeos_fs_lookup(vibeos_fsmount_t *mnt, const char *path,
                      vibeos_fs_node_t *out) {
    int r;

    if (!vibeos_fs_is_mounted(mnt) || !path || !out) {
        return -1;
    }
    fs_node_clear(out);
    if (!fs_enter(mnt)) {
        return -1;
    }
    r = mnt->ops->lookup(mnt->fs, path, out);
    fs_leave(mnt);
    if (r == 0) {
        fs_node_complete(mnt, out);
    }
    return r;
}

long vibeos_fs_read_at(vibeos_fsmount_t *mnt, const vibeos_fs_node_t *node,
                        uint64_t offset, void *buf, uint32_t len) {
    if (!vibeos_fs_is_mounted(mnt) || !node || !buf) {
        return -1;
    }
    {
        long r_;

        if (!fs_enter(mnt)) {
            return -1;
        }
        r_ = mnt->ops->read_at(mnt->fs, node, offset, buf, len);
        fs_leave(mnt);
        return r_;
    }
}

static void (*g_written)(const vibeos_fs_node_t *node, const char *path);

void vibeos_fs_set_written_hook(void (*fn)(const vibeos_fs_node_t *node, const char *path)) {
    g_written = fn;
}

long vibeos_fs_write_file(vibeos_fsmount_t *mnt, const char *path,
                           const void *buf, uint32_t len) {
    if (!vibeos_fs_is_mounted(mnt) || !path || !buf) {
        return -1;
    }
    if (fs_ro(mnt)) {
        return -VIBEOS_EROFS;
    }
    if (!mnt->ops->write_file) {
        return -1;   /* a read-only filesystem, and saying so is the answer */
    }
    {
        long r_;

        if (!fs_enter(mnt)) {
            return -1;
        }
        r_ = mnt->ops->write_file(mnt->fs, path, buf, len);
        fs_leave(mnt);
        if (r_ >= 0 && g_written) {
            g_written(0, path);
        }
        return r_;
    }
}

int vibeos_fs_list(vibeos_fsmount_t *mnt, const char *path, uint32_t index,
                    char *name, uint32_t name_cap, uint64_t *out_size,
                    int *out_is_dir) {
    if (!vibeos_fs_is_mounted(mnt) || !path || !name || name_cap == 0u) {
        return -1;
    }
    if (!mnt->ops->list) {
        return -1;
    }
    {
        int r_;

        if (!fs_enter(mnt)) {
            return -1;
        }
        r_ = mnt->ops->list(mnt->fs, path, index, name, name_cap, out_size, out_is_dir);
        fs_leave(mnt);
        return r_;
    }
}

/* ---- what happened, for whoever listens (docs/abi/ L4 step 6) ------------------- */

/* quota: none - a slot for each personality, set by the kernel. */
static vibeos_fs_notify_fn g_notify[2];   /* by VIBEOS_FS_LISTENER_* */
static uint32_t g_notify_cookie;

void vibeos_fs_set_notify(vibeos_fs_notify_fn fn) {
    vibeos_fs_listen(VIBEOS_FS_LISTENER_LINUX, fn);
}

void vibeos_fs_listen(uint32_t who, vibeos_fs_notify_fn fn) {
    __atomic_store_n(&g_notify[who & 1u], fn, __ATOMIC_RELEASE);
}

int vibeos_fs_notify_active(void) {
    return __atomic_load_n(&g_notify[0], __ATOMIC_ACQUIRE) != 0 || __atomic_load_n(&g_notify[1], __ATOMIC_ACQUIRE) != 0;
}

void vibeos_fs_notify(vibeos_fsmount_t *mnt, const char *path, uint64_t id, uint32_t event, uint32_t cookie,
                      int is_dir) {
    uint32_t i;

    for (i = 0; i < 2u; i++) {
        vibeos_fs_notify_fn fn = __atomic_load_n(&g_notify[i], __ATOMIC_ACQUIRE);

        if (fn && mnt && path) {
            fn(mnt, path, id, event, cookie, is_dir);
        }
    }
}

/* The node at `path` before an operation changes it, when somebody listens;
 * found is 0 otherwise, and nothing is looked up. */
static int fs_peek(vibeos_fsmount_t *mnt, const char *path, vibeos_fs_node_t *out) {
    return vibeos_fs_notify_active() && vibeos_fs_lookup(mnt, path, out) == 0;
}

/* A name gone: the node's link count changed, its directory lost an entry, and
 * if that was its last name the node itself is gone. */
static void fs_notify_gone(vibeos_fsmount_t *mnt, const char *path, const vibeos_fs_node_t *n) {
    if (!n->is_dir) {
        vibeos_fs_notify(mnt, path, n->id, VIBEOS_FSN_NLINK, 0, 0);
    }
    vibeos_fs_notify(mnt, path, n->id, VIBEOS_FSN_DELETE, 0, n->is_dir);
    if (n->is_dir || n->nlink <= 1u) {
        vibeos_fs_notify(mnt, path, n->id, VIBEOS_FSN_DELETE_SELF, 0, n->is_dir);
    }
}

/* A name made: its directory gained an entry. */
static void fs_notify_made(vibeos_fsmount_t *mnt, const char *path) {
    vibeos_fs_node_t n;

    if (fs_peek(mnt, path, &n)) {
        vibeos_fs_notify(mnt, path, n.id, VIBEOS_FSN_CREATE, 0, n.is_dir);
    }
}

/* The names of a mount, held still (issue #195), and the look at them a guard
 * asks for: 0, or -ESTALE when the directory or the file is not the one that
 * was judged. Entered with the names held. */
static int names_enter(vibeos_fsmount_t *mnt) {
    if (!fs_count(mnt)) {
        return 0;
    }
    if (g_mlock && !mnt->ops->names_by_kernel) {
        g_mlock(&mnt->names_word);
    }
    return 1;
}

static void names_leave(vibeos_fsmount_t *mnt) {
    if (g_munlock && !mnt->ops->names_by_kernel) {
        g_munlock(&mnt->names_word);
    }
    __atomic_sub_fetch(&mnt->inflight, 1u, __ATOMIC_ACQ_REL);
}

static int guard_holds(vibeos_fsmount_t *mnt, const char *path, const vibeos_fs_guard_t *g) {
    vibeos_fs_node_t n;
    int r;

    if (g && g->has_dir) {
        char dir[VIBEOS_PATH_MAX];
        uint32_t i, cut = 0;

        for (i = 0; path[i] && i + 1u < sizeof(dir); i++) {
            dir[i] = path[i];
            if (path[i] == '/') {
                cut = i;
            }
        }
        if (cut == 0u) {
            dir[cut++] = '/';
        }
        dir[cut] = 0;
        if (vibeos_fs_lookup(mnt, dir, &n) != 0 || n.id != g->dir || n.gen != g->dir_gen) {
            return -VIBEOS_ESTALE;
        }
    }
    if (g && g->has_node) {
        r = vibeos_fs_lookup(mnt, path, &n);
        if (g->has_node == VIBEOS_FS_GUARD_FREE ? r == 0
                                                : (r != 0 || n.id != g->node || n.gen != g->node_gen)) {
            return -VIBEOS_ESTALE;
        }
    }
    return 0;
}

int vibeos_fs_list_at(vibeos_fsmount_t *mnt, const char *path, uint64_t pos, char *name, uint32_t name_cap,
                      int *out_is_dir, uint64_t *next, const vibeos_fs_guard_t *g) {
    uint64_t size = 0;
    int r;

    if (!vibeos_fs_is_mounted(mnt) || !path || !name || name_cap == 0u) {
        return -1;
    }
    if (!names_enter(mnt)) {
        return -1;
    }
    if ((r = guard_holds(mnt, path, g)) == 0) {
        if (mnt->ops->list_from) {
            fs_enter_held(mnt);
            r = mnt->ops->list_from(mnt->fs, path, pos, name, name_cap, out_is_dir, next);
            fs_leave(mnt);
        } else if (pos >= (1u << 20)) {
            r = -1;   /* no directory here is this long: a cursor gone wrong */
        } else {
            *next = pos + 1u;
            r = vibeos_fs_list(mnt, path, (uint32_t)pos, name, name_cap, &size, out_is_dir);
        }
    }
    names_leave(mnt);
    return r;
}

int vibeos_fs_unlink_at(vibeos_fsmount_t *mnt, const char *path, const vibeos_fs_guard_t *g) {
    vibeos_fs_node_t n;
    int had = 0, r;

    if (fs_ro(mnt)) {
        return -VIBEOS_EROFS;
    }
    if (!vibeos_fs_is_mounted(mnt) || !path || !mnt->ops->unlink) {
        return -1;
    }
    if (!names_enter(mnt)) {
        return -1;
    }
    if ((r = guard_holds(mnt, path, g)) == 0) {
        had = fs_peek(mnt, path, &n);
        fs_enter_held(mnt);
        r = mnt->ops->unlink(mnt->fs, path);
        fs_leave(mnt);
    }
    names_leave(mnt);
    if (r == 0 && had) {
        fs_notify_gone(mnt, path, &n);
    }
    return r;
}

int vibeos_fs_unlink(vibeos_fsmount_t *mnt, const char *path) {
    return vibeos_fs_unlink_at(mnt, path, 0);
}

static int (*g_open_query)(const void *fs, uint64_t id);

vibeos_fs_open_query_t vibeos_fs_set_open_query(vibeos_fs_open_query_t query) {
    vibeos_fs_open_query_t old = g_open_query;

    g_open_query = query;
    return old;
}

int vibeos_fs_node_is_open(const void *fs, uint64_t id) {
    return g_open_query ? g_open_query(fs, id) : 0;
}

int vibeos_fs_fallocate(vibeos_fsmount_t *mnt, const vibeos_fs_node_t *node, uint32_t mode, uint64_t offset,
                        uint64_t len) {
    int r;

    if (!vibeos_fs_is_mounted(mnt) || !node) {
        return -VIBEOS_EINVAL;
    }
    if (fs_ro(mnt)) {
        return -VIBEOS_EROFS;
    }
    if (!mnt->ops->fallocate) {
        return -VIBEOS_EOPNOTSUPP;
    }
    if (!fs_enter(mnt)) {
        return -VIBEOS_EINVAL;
    }
    r = mnt->ops->fallocate(mnt->fs, node, mode, offset, len);
    fs_leave(mnt);
    return r;
}

int vibeos_fs_getflags(vibeos_fsmount_t *mnt, const vibeos_fs_node_t *node, uint32_t *flags) {
    int r;

    if (!vibeos_fs_is_mounted(mnt) || !node || !flags) {
        return -VIBEOS_EINVAL;
    }
    if (!mnt->ops->getflags) {
        return -VIBEOS_ENOTTY;
    }
    if (!fs_enter(mnt)) {
        return -VIBEOS_EINVAL;
    }
    r = mnt->ops->getflags(mnt->fs, node, flags);
    fs_leave(mnt);
    return r;
}

int vibeos_fs_setflags(vibeos_fsmount_t *mnt, const vibeos_fs_node_t *node, uint32_t flags) {
    int r;

    if (!vibeos_fs_is_mounted(mnt) || !node) {
        return -VIBEOS_EINVAL;
    }
    if (fs_ro(mnt)) {
        return -VIBEOS_EROFS;
    }
    if (!mnt->ops->setflags) {
        return mnt->ops->getflags && !vibeos_fs_writable(mnt) ? -VIBEOS_EROFS : -VIBEOS_ENOTTY;
    }
    if (!fs_enter(mnt)) {
        return -VIBEOS_EINVAL;
    }
    r = mnt->ops->setflags(mnt->fs, node, flags);
    fs_leave(mnt);
    return r;
}

long vibeos_fs_getxattr(vibeos_fsmount_t *mnt, const vibeos_fs_node_t *node, uint32_t index, const char *name,
                        uint32_t nlen, void *buf, uint32_t cap) {
    long r;

    if (!vibeos_fs_is_mounted(mnt) || !node || !name) {
        return -VIBEOS_EINVAL;
    }
    if (!mnt->ops->getxattr) {
        return -VIBEOS_EOPNOTSUPP;
    }
    if (!fs_enter(mnt)) {
        return -VIBEOS_EINVAL;
    }
    r = mnt->ops->getxattr(mnt->fs, node, index, name, nlen, buf, cap);
    fs_leave(mnt);
    return r;
}

int vibeos_fs_setxattr(vibeos_fsmount_t *mnt, const vibeos_fs_node_t *node, uint32_t index, const char *name,
                       uint32_t nlen, const void *value, uint32_t len, uint32_t flags) {
    int r;

    if (!vibeos_fs_is_mounted(mnt) || !node || !name) {
        return -VIBEOS_EINVAL;
    }
    if (fs_ro(mnt)) {
        return -VIBEOS_EROFS;
    }
    if (!mnt->ops->setxattr) {
        return vibeos_fs_writable(mnt) ? -VIBEOS_EOPNOTSUPP : -VIBEOS_EROFS;
    }
    if (!fs_enter(mnt)) {
        return -VIBEOS_EINVAL;
    }
    r = mnt->ops->setxattr(mnt->fs, node, index, name, nlen, value, len, flags);
    fs_leave(mnt);
    return r;
}

int vibeos_fs_removexattr(vibeos_fsmount_t *mnt, const vibeos_fs_node_t *node, uint32_t index, const char *name,
                          uint32_t nlen) {
    int r;

    if (!vibeos_fs_is_mounted(mnt) || !node || !name) {
        return -VIBEOS_EINVAL;
    }
    if (fs_ro(mnt)) {
        return -VIBEOS_EROFS;
    }
    if (!mnt->ops->removexattr) {
        return vibeos_fs_writable(mnt) ? -VIBEOS_EOPNOTSUPP : -VIBEOS_EROFS;
    }
    if (!fs_enter(mnt)) {
        return -VIBEOS_EINVAL;
    }
    r = mnt->ops->removexattr(mnt->fs, node, index, name, nlen);
    fs_leave(mnt);
    return r;
}

int vibeos_fs_listxattr(vibeos_fsmount_t *mnt, const vibeos_fs_node_t *node, uint32_t k, uint32_t *index,
                        char *name, uint32_t cap, uint32_t *nlen) {
    int r;

    if (!vibeos_fs_is_mounted(mnt) || !node || !index || !name || !nlen) {
        return -VIBEOS_EINVAL;
    }
    if (!mnt->ops->listxattr) {
        return 1;   /* nothing to list: no attributes */
    }
    if (!fs_enter(mnt)) {
        return -VIBEOS_EINVAL;
    }
    r = mnt->ops->listxattr(mnt->fs, node, k, index, name, cap, nlen);
    fs_leave(mnt);
    return r;
}

int vibeos_fs_ids_stay(const vibeos_fsmount_t *mnt) {
    return mnt && mnt->ops && mnt->ops->release_node && !mnt->ops->dir_ids_move;
}

int vibeos_fs_release_node(vibeos_fsmount_t *mnt, uint64_t id) {
    int r;

    if (!vibeos_fs_is_mounted(mnt) || !mnt->ops->release_node || id == 0u) {
        return 0;
    }
    if (!fs_enter(mnt)) {
        return 0;
    }
    r = mnt->ops->release_node(mnt->fs, id);
    fs_leave(mnt);
    return r;
}

int vibeos_fs_mkdir(vibeos_fsmount_t *mnt, const char *path) {
    return vibeos_fs_mkdir_as(mnt, path, 0);
}

int vibeos_fs_mkdir_at(vibeos_fsmount_t *mnt, const char *path, const vibeos_fs_attr_t *as,
                       const vibeos_fs_guard_t *g) {
    int r;

    if (fs_ro(mnt)) {
        return -VIBEOS_EROFS;
    }
    if (!vibeos_fs_is_mounted(mnt) || !path || !mnt->ops->mkdir) {
        return -1;
    }
    if (!names_enter(mnt)) {
        return -1;
    }
    if ((r = guard_holds(mnt, path, g)) == 0) {
        fs_enter_held(mnt);
        r = mnt->ops->mkdir(mnt->fs, path, as);
        fs_leave(mnt);
    }
    names_leave(mnt);
    if (r == 0) {
        fs_notify_made(mnt, path);
    }
    return r;
}

int vibeos_fs_mkdir_as(vibeos_fsmount_t *mnt, const char *path, const vibeos_fs_attr_t *as) {
    return vibeos_fs_mkdir_at(mnt, path, as, 0);
}

/* ---- L1's operations ----------------------------------------------------------- */

int vibeos_fs_writable(const vibeos_fsmount_t *mnt) {
    return vibeos_fs_is_mounted(mnt) && !fs_ro(mnt) &&
           (mnt->ops->write_file || mnt->ops->write_at || mnt->ops->create);
}

uint32_t vibeos_fs_flags(const vibeos_fsmount_t *mnt) {
    return vibeos_fs_is_mounted(mnt) ? mnt->flags : 0u;
}

void vibeos_fs_set_flags(vibeos_fsmount_t *mnt, uint32_t flags) {
    if (vibeos_fs_is_mounted(mnt)) {
        mnt->flags = flags;
    }
}

void vibeos_fs_set_umask(vibeos_fsmount_t *mnt, uint32_t umask) {
    if (vibeos_fs_is_mounted(mnt)) {
        mnt->umask = umask & 0777u;
    }
}

/* What a missing operation means: a filesystem that writes nothing is
 * read-only, one that writes but lacks this cannot represent it. */
static int fs_missing(const vibeos_fsmount_t *mnt) {
    return vibeos_fs_writable(mnt) ? -VIBEOS_EPERM : -VIBEOS_EROFS;
}

long vibeos_fs_write_at(vibeos_fsmount_t *mnt, const vibeos_fs_node_t *node,
                         uint64_t offset, const void *buf, uint32_t len) {
    if (!vibeos_fs_is_mounted(mnt) || !node || (!buf && len)) {
        return -VIBEOS_EINVAL;
    }
    if (fs_ro(mnt)) {
        return -VIBEOS_EROFS;
    }
    if (!mnt->ops->write_at) {
        return vibeos_fs_writable(mnt) ? -VIBEOS_EOPNOTSUPP : -VIBEOS_EROFS;
    }
    {
        long r_;

        if (!fs_enter(mnt)) {
            return -VIBEOS_EINVAL;
        }
        r_ = mnt->ops->write_at(mnt->fs, node, offset, buf, len);
        fs_leave(mnt);
        if (r_ > 0 && g_written) {
            g_written(node, 0);
        }
        return r_;
    }
}

int vibeos_fs_truncate(vibeos_fsmount_t *mnt, const vibeos_fs_node_t *node, uint64_t size) {
    if (!vibeos_fs_is_mounted(mnt) || !node) {
        return -VIBEOS_EINVAL;
    }
    if (fs_ro(mnt)) {
        return -VIBEOS_EROFS;
    }
    if (!mnt->ops->truncate) {
        return vibeos_fs_writable(mnt) ? -VIBEOS_EOPNOTSUPP : -VIBEOS_EROFS;
    }
    {
        int r_;

        if (!fs_enter(mnt)) {
            return -VIBEOS_EINVAL;
        }
        r_ = mnt->ops->truncate(mnt->fs, node, size);
        fs_leave(mnt);
        if (r_ == 0 && g_written) {
            g_written(node, 0);
        }
        return r_;
    }
}

int vibeos_fs_shares_pages(const vibeos_fsmount_t *mnt) {
    return mnt && mnt->ops && mnt->ops->share_page;
}

int vibeos_fs_share_page(vibeos_fsmount_t *mnt, const vibeos_fs_node_t *node, uint64_t offset,
                         void **page) {
    if (!vibeos_fs_is_mounted(mnt) || !node || !page || (offset & 0xFFFull) != 0u) {
        return -VIBEOS_EINVAL;
    }
    if (!mnt->ops->share_page) {
        return -VIBEOS_ENODEV;
    }
    {
        int r_;

        if (!fs_enter(mnt)) {
            return -VIBEOS_EINVAL;
        }
        r_ = mnt->ops->share_page(mnt->fs, node, offset, page);
        fs_leave(mnt);
        return r_;
    }
}

uint64_t vibeos_fs_next_page(vibeos_fsmount_t *mnt, const vibeos_fs_node_t *node, uint64_t offset) {
    uint64_t r;

    if (!vibeos_fs_is_mounted(mnt) || !node || !mnt->ops->next_page || !fs_enter(mnt)) {
        return ~0ull;
    }
    r = mnt->ops->next_page(mnt->fs, node, offset);
    fs_leave(mnt);
    return r;
}

int vibeos_fs_create_at(vibeos_fsmount_t *mnt, const char *path, uint32_t mode, vibeos_fs_node_t *out,
                        const vibeos_fs_guard_t *g) {
    int r;

    if (!vibeos_fs_is_mounted(mnt) || !path || !out) {
        return -VIBEOS_EINVAL;
    }
    if (fs_ro(mnt)) {
        return -VIBEOS_EROFS;
    }
    if (!mnt->ops->create) {
        return vibeos_fs_writable(mnt) ? -VIBEOS_EOPNOTSUPP : -VIBEOS_EROFS;
    }
    fs_node_clear(out);
    if (!names_enter(mnt)) {
        return -VIBEOS_EINVAL;
    }
    if ((r = guard_holds(mnt, path, g)) == 0) {
        fs_enter_held(mnt);
        r = mnt->ops->create(mnt->fs, path, mode, out);
        fs_leave(mnt);
    }
    names_leave(mnt);
    if (r == 0) {
        fs_node_complete(mnt, out);
        vibeos_fs_notify(mnt, path, out->id, VIBEOS_FSN_CREATE, 0, out->is_dir);
    }
    return r;
}

int vibeos_fs_create(vibeos_fsmount_t *mnt, const char *path, uint32_t mode,
                     vibeos_fs_node_t *out) {
    return vibeos_fs_create_at(mnt, path, mode, out, 0);
}

int vibeos_fs_mknod_at(vibeos_fsmount_t *mnt, const char *path, uint32_t mode, vibeos_fs_node_t *out,
                       const vibeos_fs_guard_t *g) {
    int r;

    if (!vibeos_fs_is_mounted(mnt) || !path || !out) {
        return -VIBEOS_EINVAL;
    }
    if (fs_ro(mnt)) {
        return -VIBEOS_EROFS;
    }
    if (!mnt->ops->mknod) {
        return vibeos_fs_writable(mnt) ? -VIBEOS_EPERM : -VIBEOS_EROFS;
    }
    fs_node_clear(out);
    if (!names_enter(mnt)) {
        return -VIBEOS_EINVAL;
    }
    if ((r = guard_holds(mnt, path, g)) == 0) {
        fs_enter_held(mnt);
        r = mnt->ops->mknod(mnt->fs, path, mode, out);
        fs_leave(mnt);
    }
    names_leave(mnt);
    if (r == 0) {
        fs_node_complete(mnt, out);
        vibeos_fs_notify(mnt, path, out->id, VIBEOS_FSN_CREATE, 0, 0);
    }
    return r;
}

int vibeos_fs_mknod(vibeos_fsmount_t *mnt, const char *path, uint32_t mode, vibeos_fs_node_t *out) {
    return vibeos_fs_mknod_at(mnt, path, mode, out, 0);
}

int vibeos_fs_rmdir_at(vibeos_fsmount_t *mnt, const char *path, const vibeos_fs_guard_t *g) {
    vibeos_fs_node_t n;
    int had = 0, r;

    if (!vibeos_fs_is_mounted(mnt) || !path) {
        return -VIBEOS_EINVAL;
    }
    if (fs_ro(mnt)) {
        return -VIBEOS_EROFS;
    }
    if (!mnt->ops->rmdir) {
        return fs_missing(mnt);
    }
    if (!names_enter(mnt)) {
        return -VIBEOS_EINVAL;
    }
    if ((r = guard_holds(mnt, path, g)) == 0) {
        had = fs_peek(mnt, path, &n);
        fs_enter_held(mnt);
        r = mnt->ops->rmdir(mnt->fs, path);
        fs_leave(mnt);
    }
    names_leave(mnt);
    if (r == 0 && had) {
        fs_notify_gone(mnt, path, &n);
    }
    return r;
}

int vibeos_fs_rmdir(vibeos_fsmount_t *mnt, const char *path) {
    return vibeos_fs_rmdir_at(mnt, path, 0);
}

/* A rename is two records with one cookie, the source's then the target's, and
 * the node's own MOVE_SELF; a node the target replaced is gone. */
int vibeos_fs_rename_at(vibeos_fsmount_t *mnt, const char *from, const vibeos_fs_guard_t *gf,
                        const char *to, const vibeos_fs_guard_t *gt, uint32_t flags) {
    vibeos_fs_node_t n, old;
    int had = 0, had_old = 0, r;

    if (!vibeos_fs_is_mounted(mnt) || !from || !to || (flags & ~VIBEOS_RENAME_NOREPLACE)) {
        return -VIBEOS_EINVAL;
    }
    if (fs_ro(mnt)) {
        return -VIBEOS_EROFS;
    }
    if (!mnt->ops->rename) {
        return fs_missing(mnt);
    }
    if (!names_enter(mnt)) {
        return -VIBEOS_EINVAL;
    }
    if ((r = guard_holds(mnt, from, gf)) == 0 && (r = guard_holds(mnt, to, gt)) == 0) {
        had = fs_peek(mnt, from, &n);
        had_old = fs_peek(mnt, to, &old);
        fs_enter_held(mnt);
        r = mnt->ops->rename(mnt->fs, from, to, flags);
        fs_leave(mnt);
    }
    names_leave(mnt);
    if (r == 0 && had) {
        uint32_t cookie = __atomic_add_fetch(&g_notify_cookie, 1u, __ATOMIC_ACQ_REL);

        if (cookie == 0u) {
            cookie = __atomic_add_fetch(&g_notify_cookie, 1u, __ATOMIC_ACQ_REL);   /* 0 is "no pair" */
        }
        vibeos_fs_notify(mnt, from, n.id, VIBEOS_FSN_MOVED_FROM, cookie, n.is_dir);
        vibeos_fs_notify(mnt, to, n.id, VIBEOS_FSN_MOVED_TO, cookie, n.is_dir);
        vibeos_fs_notify(mnt, to, n.id, VIBEOS_FSN_MOVE_SELF, 0, n.is_dir);
        if (had_old && old.id != n.id && (old.is_dir || old.nlink <= 1u)) {
            vibeos_fs_notify(mnt, to, old.id, VIBEOS_FSN_DELETE_SELF, 0, old.is_dir);
        }
    }
    return r;
}

int vibeos_fs_rename(vibeos_fsmount_t *mnt, const char *from, const char *to, uint32_t flags) {
    return vibeos_fs_rename_at(mnt, from, 0, to, 0, flags);
}

int vibeos_fs_link_at(vibeos_fsmount_t *mnt, const char *existing, const vibeos_fs_guard_t *ge,
                      const char *path, const vibeos_fs_guard_t *g) {
    int r;

    if (!vibeos_fs_is_mounted(mnt) || !existing || !path) {
        return -VIBEOS_EINVAL;
    }
    if (fs_ro(mnt)) {
        return -VIBEOS_EROFS;
    }
    if (!mnt->ops->link) {
        return fs_missing(mnt);
    }
    if (!names_enter(mnt)) {
        return -VIBEOS_EINVAL;
    }
    if ((r = guard_holds(mnt, existing, ge)) == 0 && (r = guard_holds(mnt, path, g)) == 0) {
        fs_enter_held(mnt);
        r = mnt->ops->link(mnt->fs, existing, path);
        fs_leave(mnt);
    }
    names_leave(mnt);
    if (r == 0 && vibeos_fs_notify_active()) {
        vibeos_fs_node_t n;

        if (vibeos_fs_lookup(mnt, path, &n) == 0) {
            vibeos_fs_notify(mnt, existing, n.id, VIBEOS_FSN_NLINK, 0, 0);
            vibeos_fs_notify(mnt, path, n.id, VIBEOS_FSN_CREATE, 0, 0);
        }
    }
    return r;
}

int vibeos_fs_link(vibeos_fsmount_t *mnt, const char *existing, const char *path) {
    return vibeos_fs_link_at(mnt, existing, 0, path, 0);
}

int vibeos_fs_symlink(vibeos_fsmount_t *mnt, const char *target, const char *path) {
    return vibeos_fs_symlink_as(mnt, target, path, 0);
}

int vibeos_fs_symlink_at(vibeos_fsmount_t *mnt, const char *target, const char *path,
                         const vibeos_fs_attr_t *as, const vibeos_fs_guard_t *g) {
    int r;

    if (!vibeos_fs_is_mounted(mnt) || !target || !path) {
        return -VIBEOS_EINVAL;
    }
    if (fs_ro(mnt)) {
        return -VIBEOS_EROFS;
    }
    if (!mnt->ops->symlink) {
        return fs_missing(mnt);
    }
    if (!names_enter(mnt)) {
        return -VIBEOS_EINVAL;
    }
    if ((r = guard_holds(mnt, path, g)) == 0) {
        fs_enter_held(mnt);
        r = mnt->ops->symlink(mnt->fs, target, path, as);
        fs_leave(mnt);
    }
    names_leave(mnt);
    if (r == 0) {
        fs_notify_made(mnt, path);
    }
    return r;
}

int vibeos_fs_symlink_as(vibeos_fsmount_t *mnt, const char *target, const char *path, const vibeos_fs_attr_t *as) {
    return vibeos_fs_symlink_at(mnt, target, path, as, 0);
}

long vibeos_fs_readlink_at(vibeos_fsmount_t *mnt, const char *path, char *buf, uint32_t cap,
                           const vibeos_fs_guard_t *g) {
    if (!vibeos_fs_is_mounted(mnt) || !path || !buf) {
        return -VIBEOS_EINVAL;
    }
    if (!mnt->ops->readlink) {
        return -VIBEOS_EINVAL;
    }
    {
        long r;

        if (!g) {
            if (!fs_enter(mnt)) {   /* a read nobody judged needs no name held */
                return -VIBEOS_EINVAL;
            }
            r = mnt->ops->readlink(mnt->fs, path, buf, cap);
            fs_leave(mnt);
            return r;
        }
        if (!names_enter(mnt)) {
            return -VIBEOS_EINVAL;
        }
        if ((r = guard_holds(mnt, path, g)) == 0) {
            fs_enter_held(mnt);
            r = mnt->ops->readlink(mnt->fs, path, buf, cap);
            fs_leave(mnt);
        }
        names_leave(mnt);
        return r;
    }
}

long vibeos_fs_readlink(vibeos_fsmount_t *mnt, const char *path, char *buf, uint32_t cap) {
    return vibeos_fs_readlink_at(mnt, path, buf, cap, 0);
}

int vibeos_fs_setattr(vibeos_fsmount_t *mnt, const char *path, const vibeos_fs_attr_t *attr) {
    vibeos_fs_node_t n;
    int r;

    if (!vibeos_fs_is_mounted(mnt) || !path || !attr) {
        return -VIBEOS_EINVAL;
    }
    if (fs_ro(mnt)) {
        return -VIBEOS_EROFS;
    }
    if (!mnt->ops->setattr) {
        return fs_missing(mnt);
    }
    if (!fs_enter(mnt)) {
        return -VIBEOS_EINVAL;
    }
    r = mnt->ops->setattr(mnt->fs, path, attr);
    fs_leave(mnt);
    if (r == 0 && fs_peek(mnt, path, &n)) {
        vibeos_fs_notify(mnt, path, n.id, VIBEOS_FSN_ATTRIB, 0, n.is_dir);
    }
    return r;
}

int vibeos_fs_getattr(vibeos_fsmount_t *mnt, const vibeos_fs_node_t *node, vibeos_fs_node_t *out) {
    int r;

    if (!vibeos_fs_is_mounted(mnt) || !node || !out) {
        return -VIBEOS_EINVAL;
    }
    if (!mnt->ops->getattr) {
        return -VIBEOS_ENOSYS;
    }
    fs_node_clear(out);
    if (!fs_enter(mnt)) {
        return -VIBEOS_EINVAL;
    }
    r = mnt->ops->getattr(mnt->fs, node, out);
    fs_leave(mnt);
    if (r == 0) {
        fs_node_complete(mnt, out);
    }
    return r;
}

int vibeos_fs_setattr_node(vibeos_fsmount_t *mnt, const vibeos_fs_node_t *node, const char *path,
                           const vibeos_fs_attr_t *attr) {
    int r;

    if (!vibeos_fs_is_mounted(mnt) || !node || !attr) {
        return -VIBEOS_EINVAL;
    }
    if (fs_ro(mnt)) {
        return -VIBEOS_EROFS;
    }
    if (!mnt->ops->setattr_node) {
        return -VIBEOS_ENOSYS;
    }
    if (!fs_enter(mnt)) {
        return -VIBEOS_EINVAL;
    }
    r = mnt->ops->setattr_node(mnt->fs, node, attr);
    fs_leave(mnt);
    if (r == 0 && path) {
        vibeos_fs_notify(mnt, path, node->id, VIBEOS_FSN_ATTRIB, 0, node->is_dir);
    }
    return r;
}

int vibeos_fs_statfs(vibeos_fsmount_t *mnt, vibeos_fs_statfs_t *out) {
    uint8_t *p = (uint8_t *)out;
    uint32_t i;

    if (!vibeos_fs_is_mounted(mnt) || !out) {
        return -VIBEOS_EINVAL;
    }
    for (i = 0; i < sizeof(*out); i++) {
        p[i] = 0;
    }
    out->block_size = 512u;
    out->name_max = 255u;
    out->read_only = !vibeos_fs_writable(mnt);
    if (mnt->ops->statfs) {
        int r;

        out->blocks_avail = ~(uint64_t)0;
        if (!fs_enter(mnt)) {
            return -VIBEOS_EINVAL;
        }
        r = mnt->ops->statfs(mnt->fs, out);
        fs_leave(mnt);
        if (r != 0) {
            return r;
        }
        if (out->blocks_avail == ~(uint64_t)0 || out->blocks_avail > out->blocks_free) {
            out->blocks_avail = out->blocks_free;   /* a driver that keeps nothing back */
        }
    }
    /* After the driver, which answers for the volume: these are the mount's,
     * and a driver that fills read_only from what it can do knows nothing of
     * a mount made ro. */
    out->mnt_flags = mnt->flags;
    if (fs_ro(mnt)) {
        out->read_only = 1;
    }
    return 0;
}

int vibeos_fs_settle(vibeos_fsmount_t *mnt) {
    int r;

    if (!vibeos_fs_is_mounted(mnt)) {
        return -VIBEOS_EINVAL;
    }
    if (!mnt->ops->settle) {
        return vibeos_fs_sync(mnt);
    }
    if (!fs_enter(mnt)) {
        return -VIBEOS_EINVAL;
    }
    r = mnt->ops->settle(mnt->fs);
    fs_leave(mnt);
    return r;
}

void vibeos_fs_settle_all(void) {
    uint32_t i;

    for (i = 0; i < vibeos_fs_mount_count(); i++) {
        vibeos_fsmount_t *m = vibeos_fs_mount_at(i);

        if (vibeos_fs_is_mounted(m)) {
            (void)vibeos_fs_settle(m);
        }
    }
}

/* Asked of a constant mount, so not counted: what it reads is a word of the
 * driver's own state, and a volume's stays where the scan made it. */
uint32_t vibeos_fs_errors(const vibeos_fsmount_t *mnt) {
    if (!vibeos_fs_is_mounted(mnt) || !mnt->ops->errors) {
        return 0u;
    }
    return mnt->ops->errors(mnt->fs);
}

int vibeos_fs_shutdown(vibeos_fsmount_t *mnt) {
    int r;

    if (!vibeos_fs_is_mounted(mnt)) {
        return -VIBEOS_EINVAL;
    }
    if (!mnt->ops->shutdown) {
        return vibeos_fs_settle(mnt);
    }
    fs_enter_held(mnt);
    r = mnt->ops->shutdown(mnt->fs);
    fs_leave(mnt);
    return r;
}

int vibeos_fs_reopen(vibeos_fsmount_t *mnt, int ro) {
    int r;

    if (!vibeos_fs_is_mounted(mnt)) {
        return -VIBEOS_EINVAL;
    }
    if (!mnt->ops->reopen) {
        return 0;
    }
    fs_enter_held(mnt);
    r = mnt->ops->reopen(mnt->fs, ro);
    fs_leave(mnt);
    if (r == 0) {
        __atomic_fetch_and(&mnt->inflight, ~VIBEOS_FS_CLOSED, __ATOMIC_ACQ_REL);
    }
    return r;
}

void vibeos_fs_shutdown_all(uint32_t *asked, uint32_t *clean) {
    uint32_t i, n = 0, ok = 0;

    for (i = 0; i < vibeos_fs_mount_count(); i++) {
        vibeos_fsmount_t *m = vibeos_fs_mount_at(i);

        if (!vibeos_fs_is_mounted(m)) {
            continue;
        }
        n++;
        ok += vibeos_fs_shutdown(m) == 0 ? 1u : 0u;
    }
    if (asked) {
        *asked = n;
    }
    if (clean) {
        *clean = ok;
    }
}

int vibeos_fs_tick(vibeos_fsmount_t *mnt) {
    int r;

    if (!vibeos_fs_is_mounted(mnt) || !mnt->ops->tick) {
        return 0;
    }
    if (!fs_enter(mnt)) {
        return 0;
    }
    r = mnt->ops->tick(mnt->fs);
    fs_leave(mnt);
    return r;
}

void vibeos_fs_tick_all(void) {
    uint32_t i;

    for (i = 0; i < vibeos_fs_mount_count(); i++) {
        (void)vibeos_fs_tick(vibeos_fs_mount_at(i));
    }
}

int vibeos_fs_sync(vibeos_fsmount_t *mnt) {
    if (!vibeos_fs_is_mounted(mnt)) {
        return -VIBEOS_EINVAL;
    }
    if (!mnt->ops->sync) {
        return 0;
    }
    {
        int r;

        if (!fs_enter(mnt)) {
            return -VIBEOS_EINVAL;
        }
        r = mnt->ops->sync(mnt->fs);
        fs_leave(mnt);
        return r;
    }
}

static uint64_t (*g_now_ns)(void);

void vibeos_fs_set_clock(uint64_t (*now_ns)(void)) {
    g_now_ns = now_ns;
}

static int (*g_privileged)(void);

void vibeos_fs_set_privileged(int (*privileged)(void)) {
    g_privileged = privileged;
}

/* Unprivileged until somebody says otherwise (M-232): with no hook, the
 * answer used to be yes, so a filesystem mounted before the hook - or by a
 * build that forgot it - gave every caller the root reserve. The machine
 * registers the hook before userland, and its own tasks answer yes there. */
int vibeos_fs_privileged(void) {
    return g_privileged ? g_privileged() : 0;
}

uint64_t vibeos_fs_now_ns(void) {
    return g_now_ns ? g_now_ns() : 0u;
}

long vibeos_fs_read_file(vibeos_fsmount_t *mnt, const char *path,
                          void *buf, uint32_t cap) {
    vibeos_fs_node_t node;
    uint64_t done = 0;

    if (!vibeos_fs_is_mounted(mnt) || !path || !buf) {
        return -1;
    }
    /* Through the wrappers, so a serialised driver is entered with its lock;
     * one lock per call, not across the whole file. */
    if (vibeos_fs_lookup(mnt, path, &node) != 0) {
        return -1;
    }
    if (node.is_dir || node.size > (uint64_t)cap) {
        return -1;
    }
    while (done < node.size) {
        uint64_t want = node.size - done;
        long got;
        if (want > 0xFFFFFFFFull) {
            want = 0xFFFFFFFFull;
        }
        got = vibeos_fs_read_at(mnt, &node, done, (uint8_t *)buf + done, (uint32_t)want);
        if (got <= 0) {
            /* Short of the declared size is a failure, not a smaller file.
             * Returning what was copied here is precisely how a truncated
             * program came to be handed to execve as if it were whole. */
            return -1;
        }
        done += (uint64_t)got;
    }
    return (long)done;
}

/* ---- the mount table (I4b step 4) ----------------------------------------
 *
 * See include/vibeos/vfs.h for why this is a fixed array, why resolution is
 * longest-prefix, and why a second claim on one path is refused rather than
 * allowed to overwrite.
 */

typedef struct {
    char path[VIBEOS_FS_MOUNT_PATH_MAX];
    uint32_t path_len;
    vibeos_fsmount_t *mnt;
} fs_attach_t;

/* quota: none - the kernel's own mounts; no program attaches one. */
static fs_attach_t g_mounts[VIBEOS_FS_MOUNTS_MAX];
static uint32_t g_mount_count;
static void (*g_lock)(void);
static void (*g_unlock)(void);

void vibeos_fs_set_lock(void (*lock)(void), void (*unlock)(void)) {
    g_lock = lock;
    g_unlock = unlock;
}

/* See vibeos_fs_set_lock in vfs.h. With none registered - the host tests, or an
 * architecture that forgot - the call still runs, and says so. */
static void mt_lock(void) {
    if (g_lock) {
        g_lock();
    } else {
        vibeos_mbz_hit(VIBEOS_MBZ_MOUNT_UNLOCKED, 0u);
    }
}

static void mt_unlock(void) {
    if (g_unlock) {
        g_unlock();
    }
}

static uint32_t fs_strlen(const char *s) {
    uint32_t n = 0;
    while (s[n]) {
        n++;
    }
    return n;
}

static int fs_same(const char *a, const char *b, uint32_t n) {
    uint32_t i;
    for (i = 0; i < n; i++) {
        if (a[i] != b[i]) {
            return 0;
        }
    }
    return 1;
}

int vibeos_fs_attach(const char *path, vibeos_fsmount_t *mnt) {
    uint32_t len, i;

    if (!path || !mnt || path[0] != '/') {
        return -1;
    }
    len = fs_strlen(path);
    if (len == 0u || len >= VIBEOS_FS_MOUNT_PATH_MAX) {
        return -1;
    }
    /* A trailing slash on anything but the root would make "/usr/" and "/usr"
     * two different mounts of the same directory, and the resolver below would
     * then answer differently for the same path depending on which was
     * registered. One spelling, checked here. */
    if (len > 1u && path[len - 1u] == '/') {
        return -1;
    }
    mt_lock();
    for (i = 0; i < g_mount_count; i++) {
        if (g_mounts[i].path_len == len && fs_same(g_mounts[i].path, path, len)) {
            mt_unlock();
            return -1;   /* taken; see the header on why not overwritten */
        }
    }
    if (g_mount_count >= VIBEOS_FS_MOUNTS_MAX) {
        mt_unlock();
        return -1;
    }
    for (i = 0; i < len; i++) {
        g_mounts[g_mount_count].path[i] = path[i];
    }
    g_mounts[g_mount_count].path[len] = 0;
    g_mounts[g_mount_count].path_len = len;
    g_mounts[g_mount_count].mnt = mnt;
    g_mount_count++;
    __atomic_fetch_and(&mnt->inflight, ~VIBEOS_FS_CLOSED, __ATOMIC_ACQ_REL);
    mt_unlock();
    return 0;
}

int vibeos_fs_detach(const char *path) {
    uint32_t len, i;

    if (!path) {
        return -1;
    }
    len = fs_strlen(path);
    mt_lock();
    for (i = 0; i < g_mount_count; i++) {
        if (g_mounts[i].path_len == len && fs_same(g_mounts[i].path, path, len)) {
            /* The last entry moves into the hole. Order carries no meaning
             * here precisely because resolution is longest-prefix rather than
             * first-match, which is what makes that safe - for a reader that
             * cannot see the move half done, which is what the lock is for. */
            g_mounts[i] = g_mounts[g_mount_count - 1u];
            g_mount_count--;
            mt_unlock();
            return 0;
        }
    }
    mt_unlock();
    return -1;
}

uint32_t vibeos_fs_attached(const vibeos_fsmount_t *mnt) {
    uint32_t i, n = 0;

    mt_lock();
    for (i = 0; i < g_mount_count; i++) {
        n += g_mounts[i].mnt == mnt ? 1u : 0u;
    }
    mt_unlock();
    return n;
}

static vibeos_fs_busy_query_t g_busy_query;

vibeos_fs_busy_query_t vibeos_fs_set_busy_query(vibeos_fs_busy_query_t query) {
    vibeos_fs_busy_query_t old = g_busy_query;

    g_busy_query = query;
    return old;
}

/* Asked of the open-file table, not of a count kept beside it: every
 * description already says which mount it stands on, and a second record of
 * that is one more thing that can disagree with the first. The table's lock
 * is taken inside the mount table's, and nothing takes them the other way
 * round: put releases the file lock before it calls anything here. */
int vibeos_fs_umount(const char *path) {
    uint32_t len, i;
    int at = -1;

    if (!path || path[0] != '/') {
        return -VIBEOS_EINVAL;
    }
    len = fs_strlen(path);
    mt_lock();
    for (i = 0; i < g_mount_count; i++) {
        if (g_mounts[i].path_len == len && fs_same(g_mounts[i].path, path, len)) {
            at = (int)i;
        }
    }
    if (at < 0) {
        mt_unlock();
        return -VIBEOS_EINVAL;
    }
    for (i = 0; i < g_mount_count; i++) {
        /* A mount beneath this one: /dev/shm under /dev, anything under /. */
        if ((int)i != at && g_mounts[i].path_len > len && fs_same(g_mounts[i].path, path, len) &&
            (len == 1u || g_mounts[i].path[len] == '/')) {
            mt_unlock();
            return -VIBEOS_EBUSY;
        }
    }
    /* Open descriptions, and operations inside the driver now (M-161). Then the
     * mount is closed, by the exchange that finds nobody inside: an operation
     * that has found it by name and not entered is refused at the door (M-228).
     * The descriptions are asked about again after that, for an open that was
     * inside at the first look and has left with one since. A mount attached
     * somewhere else too stays open. */
    {
        vibeos_fsmount_t *m = g_mounts[at].mnt;
        uint32_t none = 0;
        int elsewhere = 0, busy, inside = 0;

        for (i = 0; i < g_mount_count; i++) {
            elsewhere |= (int)i != at && g_mounts[i].mnt == m;
        }
        busy = g_busy_query && g_busy_query(m);
        if (elsewhere) {
            inside = !busy && __atomic_load_n(&m->inflight, __ATOMIC_ACQUIRE) != 0u;
        } else if (!busy) {
            inside = !__atomic_compare_exchange_n(&m->inflight, &none, VIBEOS_FS_CLOSED, 0, __ATOMIC_ACQ_REL,
                                                __ATOMIC_ACQUIRE);
            if (!inside && g_busy_query && g_busy_query(m)) {
                __atomic_fetch_and(&m->inflight, ~VIBEOS_FS_CLOSED, __ATOMIC_ACQ_REL);
                busy = 1;
            }
        }
        if (busy || inside) {
            mt_unlock();
            return busy ? -VIBEOS_EBUSY : -VIBEOS_EAGAIN;
        }
    }
    g_mounts[at] = g_mounts[g_mount_count - 1u];
    g_mount_count--;
    mt_unlock();
    return 0;
}

int vibeos_fs_resolve(const char *path, vibeos_fsmount_t **out_mnt,
                      const char **out_tail) {
    uint32_t i;
    int best = -1;
    uint32_t best_len = 0;

    if (!path || !out_mnt || !out_tail || path[0] != '/') {
        return -1;
    }
    mt_lock();
    for (i = 0; i < g_mount_count; i++) {
        uint32_t n = g_mounts[i].path_len;
        if (!fs_same(g_mounts[i].path, path, n)) {
            continue;
        }
        /* The prefix has to end on a boundary. Without this "/usrlocal" would
         * match a mount at "/usr", which is a wrong answer that looks entirely
         * reasonable in a log. The root is the exception: it ends on '/'
         * already. */
        if (n > 1u && path[n] != 0 && path[n] != '/') {
            continue;
        }
        if (best < 0 || n > best_len) {
            best = (int)i;
            best_len = n;
        }
    }
    if (best < 0) {
        mt_unlock();
        return -1;
    }
    *out_mnt = g_mounts[best].mnt;
    mt_unlock();
    /* What is left, without the mount's own prefix and without a leading
     * slash: a driver is handed a path relative to its own root, which is what
     * lets one driver be mounted in two places. */
    {
        const char *tail = path + best_len;
        while (*tail == '/') {
            tail++;
        }
        *out_tail = tail;
    }
    return 0;
}

uint32_t vibeos_fs_mount_count(void) {
    uint32_t n;

    mt_lock();
    n = g_mount_count;
    mt_unlock();
    return n;
}

/* For reporting. The pointer names the entry's own storage, which a later
 * detach may reuse - read it before anything else changes the table. */
const char *vibeos_fs_mount_path(uint32_t index) {
    const char *p;

    mt_lock();
    p = (index < g_mount_count) ? g_mounts[index].path : 0;
    mt_unlock();
    return p;
}

vibeos_fsmount_t *vibeos_fs_mount_at(uint32_t index) {
    vibeos_fsmount_t *m;

    mt_lock();
    m = (index < g_mount_count) ? g_mounts[index].mnt : 0;
    mt_unlock();
    return m;
}

void vibeos_fs_detach_all(void) {
    mt_lock();
    g_mount_count = 0;
    mt_unlock();
}
