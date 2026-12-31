/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Linux ABI: files, descriptors and pipes.
 *
 * What a program does once it is running: look at files, read directories, talk
 * through pipes and the console. The list came from tracing BusyBox rather than
 * from reasoning about it.
 *
 * Lifted out of arch_hw.c (C4 stage 3). Since docs/abi/ A3 a descriptor names an
 * open file description (vibeos/file.h) and what each kind of file does is its
 * type's (kernel/abi/files/), so these handlers are the ABI's half only: find the
 * description, call its type, translate the answer. The `if` chains that decided
 * by hand whether a descriptor was a pipe, a socket or the console are gone. */

#include <stddef.h>

#include "linux_internal.h"
#include "vibeos/devfs.h"
#include "vibeos/evdev.h"

/* The *at calls interpret a relative path against a directory descriptor, or
 * against the working directory when that descriptor is AT_FDCWD.
 *
 * Reading it needs care. Arguments the Linux ABI types as `int` arrive in the
 * low half of a register, and writing a 32-bit register zeroes the upper half:
 * a caller doing `mov $-100, %edi` delivers 0x00000000ffffff9c, not
 * 0xffffffffffffff9c. Comparing the full 64 bits against -100 therefore never
 * matches, and every relative open fails with ENOSYS - which is exactly what
 * BusyBox reported as "can't open: Function not implemented". Read the low 32
 * bits and sign-extend, as the kernel this ABI belongs to does. The constants,
 * and struct stat's layout, are in vibeos/linux_layout.h (docs/abi/ A5). */

/* The flags F_SETFL may change; the access mode and creation flags stay what
 * open made them, as on Linux. */
#define LINUX_SETFL_MASK (VIBEOS_O_APPEND | VIBEOS_O_NONBLOCK)

/* ---- descriptors ----------------------------------------------------------------
 *
 * A call holds a reference to the description it works on for as long as it runs
 * - Linux's fdget/fdput - so a sibling thread closing the descriptor meanwhile
 * takes the number away and not the file: a read blocked on a pipe is not left
 * reading a slot somebody else has been handed. */

static vibeos_procstate_t *linux_cur_ps(void) {
    int me = ks_current();
    return me < 0 ? 0 : ks_ps(me);
}

vibeos_file_t *linux_file_get(uint64_t fd) {
    vibeos_procstate_t *ps = linux_cur_ps();
    vibeos_file_t *f;

    if (!ps) {
        return 0;
    }
    fd = LINUX_FD(fd);   /* every handler that looks a descriptor up comes here */
    ks_lock(&ps->files_lock, __func__);
    f = vibeos_fdtable_get(&ps->files, fd);
    vibeos_file_get(f);
    ks_unlock(&ps->files_lock);
    return f;
}

/* Install a description at the lowest free number at or above `min`, taking over
 * the caller's reference; on failure the reference is released here. */
long linux_fd_install(vibeos_file_t *f, uint32_t fdflags, uint32_t min) {
    vibeos_procstate_t *ps = linux_cur_ps();
    int fd;

    if (!ps) {
        vibeos_file_put(f);
        return -VIBEOS_EINVAL;
    }
    ks_lock(&ps->files_lock, __func__);
    fd = vibeos_fdtable_install(&ps->files, f, fdflags, min);
    ks_unlock(&ps->files_lock);
    if (fd < 0) {
        vibeos_file_put(f);
        return fd == VIBEOS_FDT_NOMEM ? -VIBEOS_ENOMEM : -VIBEOS_EMFILE;
    }
    return fd;
}

/* ---- locks (L1 step 6) ---------------------------------------------------------------
 *
 * What a lock is on: the filesystem's identity for a file, or - for a pipe, a
 * socket or the console, which Linux locks too - the description's own. */
static void linux_lock_key(const vibeos_file_t *f, const void **fs, uint64_t *node) {
    if (f->mnt) {
        *fs = f->mnt;
        *node = f->node;
    } else {
        *fs = f->ops;
        *node = f->pipe >= 0 ? (uint64_t)f->pipe + 1u : (uint64_t)(uint32_t)f->sock + 0x100000u;
    }
}

static uint64_t linux_lock_owner_proc(void) {
    int me = ks_current();
    return me < 0 ? 0u : VIBEOS_FLK_OWNER_PROC(ks_id(me)->tgid);
}

/* POSIX's rule, which nobody would have chosen and every program has to live
 * with: closing *any* descriptor a process has for a file gives back every
 * record lock the process holds on that file - whichever descriptor took them.
 * Called for a description that is leaving the caller's table. */
static void linux_locks_on_close(const vibeos_file_t *f) {
    const void *fs;
    uint64_t node, owner = linux_lock_owner_proc();

    if (owner == 0u || vibeos_flk_count() == 0u) {
        return;
    }
    linux_lock_key(f, &fs, &node);
    vibeos_flk_drop_file(owner, fs, node);
}

/* What any close does, whether or not the description lives on: POSIX's
 * record locks and a message queue's notification both go (#35). Through the
 * file layer's hook, so close-on-exec and NtClose run it too (#260, #261). */
static void linux_close_rules(const vibeos_file_t *f) {
    linux_locks_on_close(f);
    if (f->ops == &linux_fops_mqueue) {
        linux_mq_on_close(f);
    }
}

void linux_close_rules_register(void) {
    vibeos_file_on_close(linux_close_rules);
}

/* A process has ended: its record locks end with it. Not called for an exec,
 * which keeps them. */
void linux_locks_exit(uint32_t tgid) {
    if (vibeos_flk_count() != 0u) {
        vibeos_flk_drop_owner(VIBEOS_FLK_OWNER_PROC(tgid));
    }
    /* And its mq_notify registrations: the table's teardown at exit runs no
     * close rules, and a description a child inherited outlives it (#259). */
    linux_mq_exit(tgid);
}

/* Take a number out of the table and release its description - outside the
 * table's lock, because a release wakes a pipe's reader. */
long linux_fd_close(uint64_t fd) {
    vibeos_procstate_t *ps = linux_cur_ps();
    vibeos_file_t *f;

    if (!ps) {
        return -VIBEOS_EBADF;
    }
    fd = LINUX_FD(fd);
    ks_lock(&ps->files_lock, __func__);
    f = vibeos_fdtable_remove(&ps->files, fd);
    ks_unlock(&ps->files_lock);
    if (!f) {
        return -VIBEOS_EBADF;
    }
    linux_close_rules(f);
    vibeos_file_put(f);
    return 0;
}

/* Take back a descriptor this call installed and could not hand over (M-099):
 * only if `fd` still names the same description - the same object in the same
 * tenancy, `gen` - because between the install and now a sibling thread may
 * have closed the number and opened something else under it. 0 if it was taken
 * back, -EBADF if it had already gone. The reference is let go after the lock,
 * as every close's is. */
long linux_fd_withdraw(uint64_t fd, const vibeos_file_t *f, uint32_t gen) {
    vibeos_procstate_t *ps = linux_cur_ps();
    vibeos_file_t *got = 0;

    if (!ps) {
        return -VIBEOS_EBADF;
    }
    ks_lock(&ps->files_lock, __func__);
    if (vibeos_fdtable_get(&ps->files, fd) == f && f->gen == gen) {
        got = vibeos_fdtable_remove(&ps->files, fd);
    }
    ks_unlock(&ps->files_lock);
    if (!got) {
        return -VIBEOS_EBADF;
    }
    linux_close_rules(got);
    vibeos_file_put(got);
    return 0;
}

/* ---- paths -----------------------------------------------------------------------
 *
 * Every call that takes a path makes it absolute here first (docs/abi/ A4):
 * against the directory `dirfd` names, or the working directory for AT_FDCWD,
 * and never above the process's root. What reaches a filesystem is then a path
 * inside a mount, found through the mount table - before A4 every path went to
 * the boot volume as the program wrote it. */

/* The working directory or the root, copied out under the lock that guards them:
 * a chdir in a sibling thread must not hand this one half a path. */
static void linux_ps_path(vibeos_procstate_t *ps, int which_root, char *out) {
    const char *src;
    uint32_t i;

    ks_lock(&ps->files_lock, __func__);
    src = which_root ? ps->root : ps->cwd;
    for (i = 0; i + 1u < VIBEOS_PATH_MAX && src[i]; i++) {
        out[i] = src[i];
    }
    out[i] = 0;
    ks_unlock(&ps->files_lock);
}

/* The working directory, for a path that starts from it: -ENOENT when what
 * stands at its path is not the directory that was entered - removed, and
 * perhaps made again by somebody else (issue #181). The path alone was
 * followed into the newcomer. "/" is not asked about, so a process nobody
 * moved looks nothing up. */
long linux_cwd(vibeos_procstate_t *ps, char *out) {
    vibeos_fsmount_t *mnt, *m = 0;
    vibeos_fs_node_t node;
    const char *tail = 0;
    uint64_t id;
    uint32_t gen, i;

    ks_lock(&ps->files_lock, __func__);
    for (i = 0; i + 1u < VIBEOS_PATH_MAX && ps->cwd[i]; i++) {
        out[i] = ps->cwd[i];
    }
    out[i] = 0;
    mnt = ps->cwd_mnt;
    id = ps->cwd_node;
    gen = ps->cwd_gen;
    ks_unlock(&ps->files_lock);
    if (id == 0u) {
        return 0;
    }
    if (vibeos_fs_resolve(out, &m, &tail) != 0 || m != mnt) {
        return -VIBEOS_ENOENT;
    }
    while (*tail == '/') {
        tail++;
    }
    if (vibeos_fs_lookup(m, *tail ? tail : "/", &node) != 0 || node.id != id || node.gen != gen) {
        return -VIBEOS_ENOENT;
    }
    return 0;
}

/* What a walk starts from: the path as the program wrote it, the process's root,
 * and the directory a relative path is relative to. */
static long linux_walk_inputs(uint64_t dirfd, uint64_t upath, char *raw, char *root,
                              char *base) {
    vibeos_procstate_t *ps = linux_cur_ps();
    uint32_t n = 0;

    if (!ps) {
        return -VIBEOS_EINVAL;
    }
    /* One byte more than a path may have, so a string that fills it is known to
     * be too long rather than silently cut to fit - the copy truncates. */
    if (ks_copy_user_string(upath, raw, (int)VIBEOS_PATH_MAX + 1) != 0) {
        return -VIBEOS_EFAULT;
    }
    while (raw[n]) {
        n++;
    }
    if (n >= VIBEOS_PATH_MAX) {
        return -VIBEOS_ENAMETOOLONG;
    }
    if (n == 0u) {
        /* Nothing to look up, whatever it would have been looked up from:
         * Linux says ENOENT before it examines the directory descriptor, and
         * this said ENOTDIR or EBADF when that was a file or nothing (LTP's
         * fchmodat02). The calls that take an empty path on purpose ask for
         * it with AT_EMPTY_PATH and do not come this way. */
        return -VIBEOS_ENOENT;
    }
    linux_ps_path(ps, 1, root);
    if (raw[0] == '/') {
        base[0] = '/';   /* not looked at */
        base[1] = 0;
    } else if (VIBEOS_ARG_INT(dirfd) == LINUX_AT_FDCWD) {
        long r = linux_cwd(ps, base);
        if (r != 0) {
            return r;
        }
    } else {
        /* A relative path against a directory descriptor: the directory it
         * was opened on, which its description remembers whole. */
        vibeos_file_t *f = linux_file_get(dirfd);

        if (!f) {
            return -VIBEOS_EBADF;
        }
        if (f->ops != &vibeos_fops_dir) {
            vibeos_file_put(f);
            return -VIBEOS_ENOTDIR;
        }
        if (vibeos_file_dir_path(f, base) != 0) {
            vibeos_file_put(f);
            return -VIBEOS_ENOENT;   /* its directory is not at its path now (#181) */
        }
        vibeos_file_put(f);
    }
    return 0;
}

long linux_walk_at(uint64_t dirfd, uint64_t upath, uint32_t flags, vibeos_path_t *w) {
    char raw[VIBEOS_PATH_MAX + 1u];

    return linux_walk_named(dirfd, upath, flags, raw, w);
}

/* The same, leaving the path as the program wrote it in `raw`
 * (VIBEOS_PATH_MAX + 1 bytes) for a caller that has to look at it: read from
 * the program a second time, it could be another path (M-263). */
long linux_walk_named(uint64_t dirfd, uint64_t upath, uint32_t flags, char *raw, vibeos_path_t *w) {
    char base[VIBEOS_PATH_MAX], root[VIBEOS_PATH_MAX];
    long r = linux_walk_inputs(dirfd, upath, raw, root, base);

    if (r == 0) {
        /* As the caller: a directory it may not search stops the walk. */
        vibeos_cred_t c;
        linux_cred(&c);
        r = vibeos_path_walk_as(root, base, raw, flags, &c, w);
    }
    return r;
}

/* A path the kernel holds rather than the caller's memory - a script's
 * interpreter - walked as the caller, from its root and working directory. */
long linux_walk_as_caller(const char *path, vibeos_path_t *w) {
    vibeos_procstate_t *ps = linux_cur_ps();
    char base[VIBEOS_PATH_MAX], root[VIBEOS_PATH_MAX];
    vibeos_cred_t c;
    long r;

    if (!ps) {
        return -VIBEOS_EINVAL;
    }
    linux_ps_path(ps, 1, root);
    if (path[0] == '/') {
        linux_ps_path(ps, 0, base);
    } else if ((r = linux_cwd(ps, base)) != 0) {
        return r;
    }
    linux_cred(&c);
    return vibeos_path_walk_as(root, base, path, 0u, &c, w);
}

/* The file a descriptor names, walked again from the path its description
 * remembers - what fchmod, fchown, futimens, fstatfs and every AT_EMPTY_PATH
 * work on. The last component is not followed: the description was opened on
 * what the link pointed at, and its path is that. AT_FDCWD is the working
 * directory. A pipe, a socket or the console is on no filesystem: EINVAL.
 *
 * The gap is the one a path for an identity always has: after a rename the
 * description's path names nothing, or something else. Nothing is ENOENT, as
 * it was. Something else was refused (M-080): open /a, rename it away, make a
 * new /a, and fchmod on the old descriptor changed the *new* file - the wrong
 * object, through a descriptor that still looked valid, with no race needed.
 *
 * A filesystem that can be asked by node is asked by node now: the answer is
 * the description's own file wherever it has been renamed to, as Linux's is,
 * and `by_node` sends a change there rather than to the name. -ENOENT from
 * that question is a file that is gone, which Linux would still act on and
 * this cannot: there is nothing left to ask. A filesystem without the
 * question has its path walked as before, and a different node there is
 * ESTALE - a refusal, which is better than the wrong file. Both are only as
 * good as the filesystem's node numbers: tmpfs's carry a generation; FAT's
 * are a directory slot, so a file renamed elsewhere is not found and a new
 * file in the old one's slot is taken for it. */
long linux_walk_fd(uint64_t fd, vibeos_path_t *w) {
    vibeos_file_t *f;
    long r;

    if (VIBEOS_ARG_INT(fd) == LINUX_AT_FDCWD) {
        vibeos_procstate_t *ps = linux_cur_ps();
        char cwd[VIBEOS_PATH_MAX];
        if (!ps) {
            return -VIBEOS_EINVAL;
        }
        if ((r = linux_cwd(ps, cwd)) != 0) {
            return r;
        }
        return vibeos_path_walk("/", "/", cwd, 0u, w);
    }
    if (!(f = linux_file_get(fd))) {
        return -VIBEOS_EBADF;
    }
    if (!f->mnt) {
        vibeos_file_put(f);
        return -VIBEOS_EINVAL;
    }
    {
        vibeos_fs_node_t held = {0};   /* every field (E4-012: gen arrived as stack garbage) */
        uint32_t i;

        held.id = f->node;
        held.gen = f->node_gen;
        held.size = f->size;
        held.is_dir = f->isdir;
        r = vibeos_fs_getattr(f->mnt, &held, &w->node);
        if (r != -VIBEOS_ENOSYS) {
            if (r == 0) {
                i = vibeos_file_path_copy(f, w->path);
                w->mnt = f->mnt;
                w->tail = w->path + (f->tail < i ? f->tail : i);
                w->exists = 1;
                w->trailing_slash = 0;
                w->by_node = 1;
                w->dir_known = 0;
                w->guard = (vibeos_fs_guard_t){0};
                w->name_stale = !vibeos_file_still_at_path(f);
            } else if (r != -VIBEOS_EIO) {
                r = -VIBEOS_ENOENT;
            }
            vibeos_file_put(f);
            return r;
        }
    }
    {
        char path[VIBEOS_FILE_PATH];

        (void)vibeos_file_path_copy(f, path);
        r = vibeos_path_walk("/", "/", path, VIBEOS_PATH_NOFOLLOW, w);
    }
    if (r == 0 && w->exists && (w->mnt != f->mnt || w->node.id != f->node)) {
        r = -VIBEOS_ESTALE;
    }
    vibeos_file_put(f);
    return r;
}

/* A path argument that may be empty with AT_EMPTY_PATH, which makes `dirfd`
 * itself the file. Without the flag an empty path is ENOENT, as the walk says. */
long linux_walk_at_empty(uint64_t dirfd, uint64_t upath, uint64_t atflags, uint32_t flags,
                         vibeos_path_t *w) {
    char first = 1;

    if (atflags & LINUX_AT_EMPTY_PATH) {
        /* Asked first whose memory it is; see linux_stat_get (M-082). */
        if (!linux_user_ok(upath, 1u, 0) ||
            vibeos_uaccess_copy(&first, (const void *)(uintptr_t)upath, 1u) != 0) {
            return -VIBEOS_EFAULT;
        }
        if (first == 0) {
            return linux_walk_fd(dirfd, w);
        }
    }
    return linux_walk_at(dirfd, upath, flags, w);
}

/* ---- read and write -------------------------------------------------------------- */

static long linux_sys_read(uint64_t fd, uint64_t buf, uint64_t len) {
    vibeos_file_t *f = linux_file_get(fd);
    long r;

    if (!f) {
        return -VIBEOS_EBADF;
    }
    if (f->ops->read) {
        r = f->ops->read(f, buf, len);
    } else {
        r = (f->ops == &vibeos_fops_dir) ? -VIBEOS_EISDIR : -VIBEOS_EINVAL;
    }
    vibeos_file_put(f);
    return r;
}

static long linux_sys_write(uint64_t fd, uint64_t buf, uint64_t len) {
    vibeos_file_t *f = linux_file_get(fd);
    long r;

    if (!f) {
        return -VIBEOS_EBADF;
    }
    r = f->ops->write ? f->ops->write(f, buf, len) : -VIBEOS_EBADF;
    vibeos_file_put(f);
    return r;
}

/* writev()/readv(): scatter-gather over the single-buffer paths. The iovec array
 * is itself user memory, so it is validated like any other user pointer before
 * being walked. */
/* A writev of several pieces that fit in a page, as one write.
 *
 * A C library that buffers a stream by lines - which it does the moment the
 * stream is a terminal (L1 step 7) - writes what was in its buffer and the
 * piece that completed the line as two elements of one writev. Written one
 * element at a time those are two writes: on the console two lines of log with
 * a prefix each, and on a pipe two chances for another writer's bytes to land
 * in between. Linux writes a small writev whole; so the pieces are gathered
 * into a kernel page and written once. The page's address goes where a user
 * address usually goes, as in sendfile.
 *
 * 0 when this did not apply and the caller should write element by element;
 * otherwise the call's result. */
static long linux_writev_gathered(vibeos_file_t *f, uint64_t iov_uptr, uint64_t iovcnt, int *did) {
    linux_iovec_t v;
    uint8_t *page;
    uint64_t i, total = 0;
    long r;

    *did = 0;
    if (iovcnt < 2u || !f->ops->write) {
        return 0;
    }
    for (i = 0; i < iovcnt; i++) {
        if (vibeos_uaccess_copy(&v, (const void *)(uintptr_t)
                (iov_uptr + i * sizeof(linux_iovec_t)), sizeof(v)) != 0) {
            return 0;   /* the element-by-element path says EFAULT where it should */
        }
        if (v.iov_len > 4096u || total + v.iov_len > 4096u) {
            return 0;
        }
        total += v.iov_len;
    }
    if (total == 0u || !(page = (uint8_t *)ks_page_alloc())) {
        return 0;
    }
    total = 0;
    for (i = 0; i < iovcnt; i++) {
        /* Read again: the lengths may have changed under a sibling thread, so
         * the bound is checked against the page once more. */
        if (vibeos_uaccess_copy(&v, (const void *)(uintptr_t)
                (iov_uptr + i * sizeof(linux_iovec_t)), sizeof(v)) != 0 ||
            total + v.iov_len > 4096u || v.iov_len > 4096u ||
            (v.iov_len != 0u && (!linux_user_ok(v.iov_base, v.iov_len, 0) ||
             vibeos_uaccess_copy(page + total, (const void *)(uintptr_t)v.iov_base, v.iov_len) != 0))) {
            ks_page_free(page, "writev gather buffer");
            return 0;
        }
        total += v.iov_len;
    }
    r = f->ops->write(f, (uint64_t)(uintptr_t)page, total);
    ks_page_free(page, "writev gather buffer");
    *did = 1;
    return r;
}

/* readv and writev on a socket (docs/abi/ L5): the vector as one message - one
 * receive, one send - as Linux makes them. Element by element, a read would wait
 * in the second element for data the first was not given. *did is 0 for a
 * descriptor that is not a socket, or a vector longer than a page of iovecs,
 * which the element-by-element path then takes. */
static long linux_socket_vec_of(uint64_t fd, uint64_t iov_uptr, uint64_t iovcnt, int write, int *did) {
    vibeos_file_t *f = linux_file_get(fd);
    vibeos_uiov_t *iov;
    uint64_t i;
    long r;

    *did = 0;
    if (!f) {
        return 0;
    }
    if (!f->ops->sockops || iovcnt * sizeof(vibeos_uiov_t) > 4096u) {
        vibeos_file_put(f);
        return 0;
    }
    *did = 1;
    if (!(iov = (vibeos_uiov_t *)ks_page_alloc())) {
        vibeos_file_put(f);
        return -VIBEOS_ENOMEM;
    }
    r = 0;
    for (i = 0; i < iovcnt && r == 0; i++) {
        linux_iovec_t v;

        if (vibeos_uaccess_copy(&v, (const void *)(uintptr_t)(iov_uptr + i * sizeof(v)), sizeof(v)) != 0 ||
            (v.iov_len != 0u && !linux_user_ok(v.iov_base, v.iov_len, !write))) {
            r = -VIBEOS_EFAULT;
        }
        iov[i].base = v.iov_base;
        iov[i].len = v.iov_len;
    }
    if (r == 0) {
        r = linux_socket_vec(f, iov, (uint32_t)iovcnt, write);
    }
    ks_page_free(iov, "socket iovecs");
    vibeos_file_put(f);
    return r;
}

/* The vector as Linux takes it before any byte moves (LTP's readv02 and
 * writev01): the descriptor first, then every element's length - one that is
 * negative as a size, or a sum past the largest, is EINVAL, whatever the
 * bases are; a base is only judged when its element is reached. */
static long linux_iov_lengths(uint64_t fd, uint64_t iov_uptr, uint64_t iovcnt) {
    vibeos_file_t *f = linux_file_get(fd);
    uint64_t i, sum = 0;

    if (!f) {
        return -VIBEOS_EBADF;
    }
    vibeos_file_put(f);
    for (i = 0; i < iovcnt; i++) {
        linux_iovec_t v;

        if (vibeos_uaccess_copy(&v, (const void *)(uintptr_t)(iov_uptr + i * sizeof(v)), sizeof(v)) != 0) {
            return -VIBEOS_EFAULT;
        }
        if ((int64_t)v.iov_len < 0 || (sum += v.iov_len) > (uint64_t)INT64_MAX) {
            return -VIBEOS_EINVAL;
        }
    }
    return 0;
}

static long linux_sys_writev(uint64_t fd, uint64_t iov_uptr, uint64_t iovcnt) {
    long total = 0;
    uint64_t i;

    if (iovcnt > 1024u) {
        return -VIBEOS_EINVAL;   /* Linux caps this at UIO_MAXIOV */
    }
    {
        long r = linux_iov_lengths(fd, iov_uptr, iovcnt);

        if (r != 0) {
            return r;
        }
    }
    {
        int did;
        long r = linux_socket_vec_of(fd, iov_uptr, iovcnt, 1, &did);

        if (did) {
            return r;
        }
    }
    {
        vibeos_file_t *f = linux_file_get(fd);
        int did = 0;
        long r;
        if (!f) {
            return -VIBEOS_EBADF;
        }
        r = linux_writev_gathered(f, iov_uptr, iovcnt, &did);
        vibeos_file_put(f);
        if (did) {
            return r;
        }
    }
    for (i = 0; i < iovcnt; i++) {
        linux_iovec_t v;
        long n;
        /* Each descriptor copied into the kernel before base/len are read: the
         * array-wide range check and these reads are two instants, and a
         * sibling munmap of the array page faults in ring 0 otherwise (H-020). */
        if (vibeos_uaccess_copy(&v, (const void *)(uintptr_t)
                (iov_uptr + i * sizeof(linux_iovec_t)), sizeof(v)) != 0) {
            return total > 0 ? total : -VIBEOS_EFAULT;
        }
        if (v.iov_len == 0u) {
            continue;
        }
        if (!linux_user_ok(v.iov_base, v.iov_len, 0)) {
            return total > 0 ? total : -VIBEOS_EFAULT;
        }
        n = linux_sys_write(fd, v.iov_base, v.iov_len);
        if (n < 0) {
            return total > 0 ? total : n;
        }
        total += n;
        if ((uint64_t)n < v.iov_len) {
            break;   /* a short write ends the call, as it does on Linux */
        }
    }
    return total;
}

static long linux_sys_readv(uint64_t fd, uint64_t iov_uptr, uint64_t iovcnt) {
    long total = 0;
    uint64_t i;

    if (iovcnt > 1024u) {
        return -VIBEOS_EINVAL;
    }
    {
        long r = linux_iov_lengths(fd, iov_uptr, iovcnt);

        if (r != 0) {
            return r;
        }
    }
    {
        int did;
        long r = linux_socket_vec_of(fd, iov_uptr, iovcnt, 0, &did);

        if (did) {
            return r;
        }
    }
    for (i = 0; i < iovcnt; i++) {
        linux_iovec_t v;
        long n;
        /* See writev: the iovec is copied in before base/len are read (H-020). */
        if (vibeos_uaccess_copy(&v, (const void *)(uintptr_t)
                (iov_uptr + i * sizeof(linux_iovec_t)), sizeof(v)) != 0) {
            return total > 0 ? total : -VIBEOS_EFAULT;
        }
        if (v.iov_len == 0u) {
            continue;
        }
        if (!linux_user_ok(v.iov_base, v.iov_len, 1)) {
            return total > 0 ? total : -VIBEOS_EFAULT;
        }
        n = linux_sys_read(fd, v.iov_base, v.iov_len);
        if (n < 0) {
            return total > 0 ? total : n;
        }
        total += n;
        if ((uint64_t)n < v.iov_len) {
            break;
        }
    }
    return total;
}

static long linux_sys_lseek(uint64_t fd, uint64_t off, uint64_t whence) {
    vibeos_file_t *f = linux_file_get(fd);
    long r;

    if (!f) {
        return -VIBEOS_EBADF;
    }
    /* A pipe, a socket or the console has no position: ESPIPE, as Linux says. */
    r = f->ops->seek ? f->ops->seek(f, (int64_t)off, (int)whence) : -VIBEOS_ESPIPE;
    vibeos_file_put(f);
    return r;
}

/* ---- opening and closing ------------------------------------------------------------ */

/* openat(dirfd, path, flags): resolve a file or directory and take a
 * descriptor. With a write flag the file is created or replaced when its last
 * descriptor goes. open() is openat(AT_FDCWD). */
/* The permission bits a new file may not have. */
uint32_t linux_umask(void) {
    vibeos_procstate_t *ps = linux_cur_ps();
    return ps ? ps->umask : 022u;
}

/* ---- who is asking (docs/abi/ L2 step 1) ------------------------------------------- */

void linux_cred(vibeos_cred_t *out) {
    vibeos_procstate_t *ps = linux_cur_ps();

    if (!ps) {
        vibeos_cred_root(out);
        return;
    }
    ks_lock(&ps->files_lock, __func__);
    *out = ps->cred;
    ks_unlock(&ps->files_lock);
}

long linux_may(const vibeos_fs_node_t *node, uint32_t want) {
    vibeos_cred_t c;

    linux_cred(&c);
    return vibeos_cred_may(&c, 0, node->mode, node->uid, node->gid, want);
}

long linux_may_own(const vibeos_fs_node_t *node) {
    vibeos_cred_t c;

    linux_cred(&c);
    return (c.fsuid == 0u || c.fsuid == node->uid) ? 0 : -VIBEOS_EPERM;
}

/* The directory `w`'s last component is, or would be, an entry of. 0 and the
 * node; a walk's own error otherwise. Walked by the kernel for itself: the
 * caller already got this far. */
static long linux_parent_of(const vibeos_path_t *w, vibeos_fs_node_t *dir) {
    char parent[VIBEOS_PATH_MAX];
    vibeos_path_t pw;
    uint32_t n = 0, cut = 0, i;
    long r;

    for (i = 0; w->path[i]; i++) {
        if (w->path[i] == '/') {
            cut = i;
        }
        n++;
    }
    for (i = 0; i < cut; i++) {
        parent[i] = w->path[i];
    }
    if (cut == 0u) {
        parent[cut++] = '/';
    }
    parent[cut] = 0;
    (void)n;
    r = vibeos_path_walk("/", "/", parent, 0u, &pw);
    if (r == 0) {
        *dir = pw.node;
    }
    return r;
}

long linux_may_add(const vibeos_path_t *w) {
    vibeos_fs_node_t dir;
    vibeos_cred_t c;

    long r;

    linux_cred(&c);
    if (c.fsuid == 0u) {
        return 0;
    }
    /* A parent that cannot be found again is not a parent that allows: it
     * was answered as permission, so a directory swapped out from under the
     * walk let anybody create in whatever stood there next (issue #195). */
    if (w->dir_known) {
        return vibeos_cred_may_add(&c, w->dir.mode, w->dir.uid, w->dir.gid);
    }
    if ((r = linux_parent_of(w, &dir)) != 0) {
        return r;
    }
    return vibeos_cred_may_add(&c, dir.mode, dir.uid, dir.gid);
}

long linux_may_remove(const vibeos_path_t *w) {
    vibeos_fs_node_t dir;
    vibeos_cred_t c;

    long r;

    linux_cred(&c);
    if (c.fsuid == 0u) {
        return 0;
    }
    if (w->dir_known) {
        return vibeos_cred_may_remove(&c, w->dir.mode, w->dir.uid, w->dir.gid, w->node.uid);
    }
    if ((r = linux_parent_of(w, &dir)) != 0) {
        return r;   /* not a yes: see linux_may_add (issue #195) */
    }
    return vibeos_cred_may_remove(&c, dir.mode, dir.uid, dir.gid, w->node.uid);
}

/* The new file `node` - the one the creation made, when the filesystem said
 * which - is the caller's. Given to whatever stood at the name by now, the
 * caller was handed a replacement somebody else had put there (issue #195);
 * by node, the file that was made. Never by name: a filesystem that cannot be
 * asked by node keeps no owners. An error is the caller's to answer with - the
 * file is there and is root's (M-263). */
long linux_own_node(const vibeos_path_t *w, const vibeos_fs_node_t *node) {
    vibeos_fs_attr_t attr;
    vibeos_cred_t c;

    linux_cred(&c);
    if (c.fsuid == 0u && c.fsgid == 0u) {
        return 0;   /* a filesystem makes its files root's */
    }
    if (!w->mnt->ops->setattr_node) {
        return 0;
    }
    attr.valid = VIBEOS_ATTR_UID | VIBEOS_ATTR_GID;
    attr.uid = c.fsuid;
    attr.gid = c.fsgid;
    return vibeos_fs_setattr_node(w->mnt, node, *w->tail ? w->tail : "/", &attr);
}

/* What a directory or a symbolic link is made with: the caller's, and `mode`. */
void linux_made_as(uint32_t mode, vibeos_fs_attr_t *as) {
    vibeos_cred_t c;

    linux_cred(&c);
    as->valid = VIBEOS_ATTR_MODE | VIBEOS_ATTR_UID | VIBEOS_ATTR_GID;
    as->mode = mode;
    as->uid = c.fsuid;
    as->gid = c.fsgid;
    as->atime_ns = as->mtime_ns = 0;
}

/* The descriptor a path names through /dev/fd or /proc/<self>/fd, or -1. */
static long linux_own_fd_path(const char *p) {
    static const char dev[] = "/dev/fd/", self[] = "/proc/self/fd/", proc[] = "/proc/";
    uint32_t i = 0;
    uint64_t v = 0;

    while (dev[i] && p[i] == dev[i]) {
        i++;
    }
    if (dev[i]) {
        i = 0;
        while (self[i] && p[i] == self[i]) {
            i++;
        }
    }
    if (dev[i < sizeof(dev) ? i : 0] && self[i < sizeof(self) ? i : 0]) {
        uint64_t pid = 0;

        for (i = 0; proc[i]; i++) {
            if (p[i] != proc[i]) {
                return -1;
            }
        }
        if (p[i] < '0' || p[i] > '9') {
            return -1;
        }
        while (p[i] >= '0' && p[i] <= '9' && pid <= 0xFFFFFFFFull) {
            pid = pid * 10u + (uint64_t)(p[i++] - '0');
        }
        if (pid != ks_id(ks_current())->tgid || p[i] != '/' || p[i + 1u] != 'f' || p[i + 2u] != 'd' ||
            p[i + 3u] != '/') {
            return -1;
        }
        i += 4u;
    }
    if (p[i] < '0' || p[i] > '9') {
        return -1;
    }
    while (p[i] >= '0' && p[i] <= '9' && v <= 0xFFFFFu) {
        v = v * 10u + (uint64_t)(p[i++] - '0');
    }
    return p[i] == 0 && v <= 0xFFFFFu ? (long)v : -1;
}

/* A pipe has no name for its link to lead to, so opening /dev/fd/N has to be
 * answered here: it is how bash hands a program `<(command)`. The new descriptor
 * shares the description, which for a pipe differs from Linux's new one only in
 * O_NONBLOCK. 1 with *out set if this was such an open, 0 to walk as usual. */
static int linux_open_own_pipe(uint64_t path_uptr, uint64_t flags, long *out) {
    char p[40];
    long fd;
    vibeos_file_t *f;

    if (ks_copy_user_string(path_uptr, p, (int)sizeof(p)) != 0 || (fd = linux_own_fd_path(p)) < 0) {
        return 0;
    }
    if (!(f = linux_file_get((uint64_t)fd))) {
        return 0;
    }
    if (f->ops != &vibeos_fops_pipe) {
        vibeos_file_put(f);
        return 0;
    }
    if ((f->flags & VIBEOS_O_ACCMODE) != ((uint32_t)flags & VIBEOS_O_ACCMODE)) {
        vibeos_file_put(f);
        *out = -VIBEOS_EACCES;
        return 1;
    }
    *out = linux_fd_install(f, (flags & VIBEOS_O_CLOEXEC) ? VIBEOS_FD_CLOEXEC : 0u, 0);
    return 1;
}

long linux_sys_openat(uint64_t dirfd, uint64_t path_uptr, uint64_t flags, uint64_t mode) {
    vibeos_path_t w;
    vibeos_file_t *f;
    long err;
    uint32_t tries = 0;

    if (ks_current() < 0 || !ks_id(ks_current())->is_user) {
        return -VIBEOS_EINVAL;
    }
    /* O_PATH keeps only what Linux keeps with it - the rest, the access mode
     * above all, is ignored - and asks nothing of the file itself: the walk's
     * search permission is all an O_PATH open needs (issue #179). */
    if (flags & VIBEOS_O_PATH) {
        flags &= VIBEOS_O_PATH | VIBEOS_O_CLOEXEC | VIBEOS_O_DIRECTORY | VIBEOS_O_NOFOLLOW;
    }
    if (!(flags & VIBEOS_O_PATH) && linux_open_own_pipe(path_uptr, flags, &err)) {
        return err;
    }
again:
    err = linux_walk_at(dirfd, path_uptr, vibeos_open_walk_flags((uint32_t)flags), &w);
    if (err != 0) {
        return err;
    }
    if (flags & VIBEOS_O_PATH) {
        if (!w.exists) {
            return -VIBEOS_ENOENT;
        }
        f = vibeos_open_path(&w, (uint32_t)flags & ~(uint32_t)VIBEOS_O_PATH, 0u, &err);
        if (!f) {
            return err;
        }
        if (f->ops == &vibeos_fops_regular) {
            f->ops = &vibeos_fops_path;
        }
        return linux_fd_install(f, (flags & VIBEOS_O_CLOEXEC) ? VIBEOS_FD_CLOEXEC : 0u, 0);
    }
    /* Permission, by what the open would do: read, write (truncating is
     * writing), or make a name in the directory. Asked before the file is
     * touched - an open that is refused must not have truncated anything. */
    if (w.exists) {
        const uint32_t acc = (uint32_t)flags & VIBEOS_O_ACCMODE;
        uint32_t want = acc == VIBEOS_O_WRONLY ? VIBEOS_MAY_WRITE
                      : acc == VIBEOS_O_RDWR ? (VIBEOS_MAY_READ | VIBEOS_MAY_WRITE) : VIBEOS_MAY_READ;
        if (flags & VIBEOS_O_TRUNC) {
            want |= VIBEOS_MAY_WRITE;
        }
        err = linux_may(&w.node, want);
    } else {
        err = linux_may_add(&w);
    }
    if (err != 0) {
        return err;
    }
    f = vibeos_open_path(&w, (uint32_t)flags, (uint32_t)mode & ~linux_umask(), &err);
    /* M-257: the walk found no name and the create found one - another task
     * made it in between. Without O_EXCL that is an open of what is there
     * now, as Linux retries it; walked again so that it is asked for what
     * the existing file needs. Bounded: a name that keeps coming and going
     * is answered with what the last try saw. */
    if (!f && err == -VIBEOS_EEXIST && !w.exists && !(flags & VIBEOS_O_EXCL) && ++tries < 4u) {
        goto again;
    }
    /* And when the directory that was asked is not the one there now (#195). */
    if (!f && err == -VIBEOS_ESTALE) {
        if (++tries < 8u) {
            goto again;
        }
        err = -VIBEOS_ENOENT;
    }
    if (!f) {
        return err;
    }
    if (!w.exists) {
        vibeos_fs_node_t made = { 0 };

        made.id = f->node;   /* the description holds the file it made */
        made.gen = f->node_gen;
        if ((err = linux_own_node(&w, &made)) != 0) {
            vibeos_file_put(f);
            return err;
        }
    }
    return linux_fd_install(f, (flags & VIBEOS_O_CLOEXEC) ? VIBEOS_FD_CLOEXEC : 0u, 0);
}

/* memfd_create(name, flags): a file that is nobody's but the descriptor's
 * (docs/abi/ L3 step 4) - memory with a file's interface, to size with
 * ftruncate, map shared and hand to another process.
 *
 * It is a file on /tmp, which is the filesystem here that keeps its files in
 * memory and can share their pages. Linux's has no name anywhere; this one has
 * a name under /tmp for as long as it is open, because a file here is found by
 * its path, and the name goes when the last descriptor does. That it can be
 * seen there meanwhile is the difference, and it is written down.
 *
 * The name a program gives is a label for a debugger and is only checked for
 * length. MFD_ALLOW_SEALING is accepted and means nothing yet: there are no
 * seals to add (fcntl refuses F_ADD_SEALS), which the registry names. */
static long linux_sys_memfd_create(uint64_t name_uptr, uint64_t flags) {
    char label[LINUX_MFD_NAME_MAX + 2u];
    vibeos_file_t *f;
    uint32_t n;
    long err;

    if (ks_current() < 0 || !ks_id(ks_current())->is_user) {
        return -VIBEOS_EINVAL;
    }
    if (flags & ~(uint64_t)(LINUX_MFD_CLOEXEC | LINUX_MFD_ALLOW_SEALING)) {
        return -VIBEOS_EINVAL;
    }
    if (ks_copy_user_string(name_uptr, label, (int)sizeof(label)) != 0) {
        return -VIBEOS_EFAULT;
    }
    for (n = 0; label[n]; n++) {
    }
    if (n > LINUX_MFD_NAME_MAX) {
        return -VIBEOS_EINVAL;
    }
    if (!(f = vibeos_umem_hidden_file("/tmp/.memfd-", &err))) {
        return err;
    }
    return linux_fd_install(f, (flags & LINUX_MFD_CLOEXEC) ? VIBEOS_FD_CLOEXEC : 0u, 0);
}

static long linux_sys_open(uint64_t path_uptr, uint64_t flags, uint64_t mode) {
    return linux_sys_openat((uint64_t)(uint32_t)LINUX_AT_FDCWD, path_uptr, flags, mode);
}

/* creat(path, mode): open to write a new or emptied file. */
static long linux_sys_creat(uint64_t path_uptr, uint64_t mode) {
    return linux_sys_openat((uint64_t)(uint32_t)LINUX_AT_FDCWD, path_uptr,
                            VIBEOS_O_CREAT | VIBEOS_O_WRONLY | VIBEOS_O_TRUNC, mode);
}

/* umask(mask): the new one in, the old one out. It cannot fail. */
static long linux_sys_umask(uint64_t mask) {
    vibeos_procstate_t *ps = linux_cur_ps();
    uint32_t old;

    if (!ps) {
        return 022;
    }
    ks_lock(&ps->files_lock, __func__);
    old = ps->umask;
    ps->umask = (uint32_t)mask & 0777u;
    ks_unlock(&ps->files_lock);
    return (long)old;
}

/* ---- at an offset (L1) ---------------------------------------------------------------
 *
 * pread64 and pwrite64 leave the description's position alone; a file type
 * without positions - a pipe, a socket, the console - is ESPIPE, as on Linux. */

static long linux_sys_pread64(uint64_t fd, uint64_t buf, uint64_t len, uint64_t off) {
    vibeos_file_t *f;
    long r;

    if ((int64_t)off < 0) {
        return -VIBEOS_EINVAL;
    }
    if (!(f = linux_file_get(fd))) {
        return -VIBEOS_EBADF;
    }
    /* No position to read at: a pipe or a terminal is ESPIPE, a directory
     * EISDIR - it has an offset, and is not read this way (LTP's preadv02). */
    r = f->ops->pread ? f->ops->pread(f, buf, len, off)
                      : f->ops == &vibeos_fops_dir ? -VIBEOS_EISDIR : -VIBEOS_ESPIPE;
    vibeos_file_put(f);
    return r;
}

static long linux_sys_pwrite64(uint64_t fd, uint64_t buf, uint64_t len, uint64_t off) {
    vibeos_file_t *f;
    long r;

    if ((int64_t)off < 0) {
        return -VIBEOS_EINVAL;
    }
    if (!(f = linux_file_get(fd))) {
        return -VIBEOS_EBADF;
    }
    r = f->ops->pwrite ? f->ops->pwrite(f, buf, len, off)
                       : f->ops == &vibeos_fops_dir ? -VIBEOS_EISDIR : -VIBEOS_ESPIPE;
    vibeos_file_put(f);
    return r;
}

/* preadv and pwritev, and their "2" forms: the vector calls at an offset. An
 * offset of -1 in the "2" forms means the description's own position, which is
 * readv and writev; any RWF_ flag is refused rather than ignored - each one
 * promises something (no blocking, durability) this kernel would not keep. */
static long linux_rw_vec_at(uint64_t fd, uint64_t iov_uptr, uint64_t iovcnt, uint64_t off,
                            int write) {
    long total = 0;
    uint64_t i;

    if (iovcnt > 1024u) {
        return -VIBEOS_EINVAL;
    }
    if ((int64_t)off < 0) {
        return -VIBEOS_EINVAL;
    }
    for (i = 0; i < iovcnt; i++) {
        linux_iovec_t v;
        long n;
        /* Copied in before base and len are read (H-020), as readv does. */
        if (vibeos_uaccess_copy(&v, (const void *)(uintptr_t)
                (iov_uptr + i * sizeof(linux_iovec_t)), sizeof(v)) != 0) {
            return total > 0 ? total : -VIBEOS_EFAULT;
        }
        if ((int64_t)v.iov_len < 0) {
            /* Not a length. EINVAL, and before the range is judged: a range
             * of that size is nobody's, and EFAULT would be the answer to a
             * different question (LTP's preadv02 and pwritev02). */
            return total > 0 ? total : -VIBEOS_EINVAL;
        }
        if (v.iov_len == 0u) {
            continue;
        }
        if (!linux_user_ok(v.iov_base, v.iov_len, write ? 0 : 1)) {
            return total > 0 ? total : -VIBEOS_EFAULT;
        }
        n = write ? linux_sys_pwrite64(fd, v.iov_base, v.iov_len, off + (uint64_t)total)
                  : linux_sys_pread64(fd, v.iov_base, v.iov_len, off + (uint64_t)total);
        if (n < 0) {
            return total > 0 ? total : n;
        }
        total += n;
        if ((uint64_t)n < v.iov_len) {
            break;
        }
    }
    return total;
}

static long linux_sys_readv(uint64_t fd, uint64_t iov_uptr, uint64_t iovcnt);
static long linux_sys_writev(uint64_t fd, uint64_t iov_uptr, uint64_t iovcnt);

/* vmsplice's two directions (splice.c, docs/abi/ L7): on this kernel's pipe,
 * readv and writev. */
long linux_vec_io(uint64_t fd, uint64_t iov_uptr, uint64_t iovcnt, int write) {
    return write ? linux_sys_writev(fd, iov_uptr, iovcnt) : linux_sys_readv(fd, iov_uptr, iovcnt);
}

static long linux_sys_preadv2(uint64_t fd, uint64_t iov, uint64_t cnt, uint64_t off, uint64_t flags) {
    if (flags != 0u) {
        return -VIBEOS_EOPNOTSUPP;
    }
    return (int64_t)off == -1 ? linux_sys_readv(fd, iov, cnt) : linux_rw_vec_at(fd, iov, cnt, off, 0);
}

static long linux_sys_pwritev2(uint64_t fd, uint64_t iov, uint64_t cnt, uint64_t off, uint64_t flags) {
    if (flags != 0u) {
        return -VIBEOS_EOPNOTSUPP;
    }
    return (int64_t)off == -1 ? linux_sys_writev(fd, iov, cnt) : linux_rw_vec_at(fd, iov, cnt, off, 1);
}

/* ---- sizes and durability (L1) ------------------------------------------------------ */

static long linux_sys_ftruncate(uint64_t fd, uint64_t len) {
    vibeos_file_t *f;
    long r;

    if ((int64_t)len < 0) {
        return -VIBEOS_EINVAL;
    }
    if (!(f = linux_file_get(fd))) {
        return -VIBEOS_EBADF;
    }
    r = f->ops->truncate ? f->ops->truncate(f, len) : -VIBEOS_EINVAL;
    vibeos_file_put(f);
    return r;
}

static long linux_sys_truncate(uint64_t path_uptr, uint64_t len) {
    vibeos_path_t w;
    long r;

    if ((int64_t)len < 0) {
        return -VIBEOS_EINVAL;
    }
    r = linux_walk_at((uint64_t)(uint32_t)LINUX_AT_FDCWD, path_uptr, 0u, &w);
    if (r != 0) {
        return r;
    }
    if (w.node.is_dir) {
        return -VIBEOS_EISDIR;
    }
    if ((w.node.mode & VIBEOS_S_IFMT) != VIBEOS_S_IFREG) {
        return -VIBEOS_EINVAL;
    }
    if ((r = linux_may(&w.node, VIBEOS_MAY_WRITE)) != 0) {
        return r;
    }
    r = vibeos_fs_truncate(w.mnt, &w.node, len);
    if (r == -VIBEOS_EOPNOTSUPP && len == 0u) {
        /* A whole-file writer can still empty a file: write it with nothing. */
        r = vibeos_fs_write_file(w.mnt, w.tail, "", 0) >= 0 ? 0 : -VIBEOS_EIO;
    }
    return r;
}

/* fsync and fdatasync: the file's data is on the medium. One answer for both -
 * no filesystem here separates metadata from data. */
static long linux_sys_fsync(uint64_t fd) {
    vibeos_file_t *f = linux_file_get(fd);
    long r;

    if (!f) {
        return -VIBEOS_EBADF;
    }
    r = f->ops->sync ? f->ops->sync(f) : -VIBEOS_EINVAL;   /* a pipe, a socket: EINVAL */
    vibeos_file_put(f);
    return r;
}

/* sync_file_range: a range of the file written back - here the whole file,
 * which is more than asked and never less. What Linux refuses first is refused
 * here too (#26): a flag it does not know, a negative offset, a range that
 * wraps; and a descriptor that is not a file in a filesystem is ESPIPE. */
static long linux_sys_sync_file_range(uint64_t fd, uint64_t offset, uint64_t nbytes, uint64_t flags) {
    const uint64_t known = LINUX_SYNC_FILE_RANGE_WAIT_BEFORE | LINUX_SYNC_FILE_RANGE_WRITE |
                           LINUX_SYNC_FILE_RANGE_WAIT_AFTER;
    uint64_t end = offset + nbytes;
    vibeos_file_t *f;
    long r;

    if ((uint32_t)flags & ~known) {
        return -VIBEOS_EINVAL;
    }
    if ((int64_t)offset < 0 || (int64_t)end < 0 || end < offset) {
        return -VIBEOS_EINVAL;
    }
    f = linux_file_get(fd);
    if (!f) {
        return -VIBEOS_EBADF;
    }
    r = !f->mnt ? -VIBEOS_ESPIPE : f->ops->sync ? f->ops->sync(f) : 0;
    vibeos_file_put(f);
    return r;
}

/* sync(): every mounted filesystem. It reports nothing, as on Linux. */
static long linux_sys_sync(void) {
    uint32_t i;
    for (i = 0; i < vibeos_fs_mount_count(); i++) {
        vibeos_fsmount_t *m = vibeos_fs_mount_at(i);
        if (m) {
            (void)vibeos_fs_sync(m);
        }
    }
    return 0;
}

/* mount(2) and umount2(2) (hierarchy F2 step 6): the superuser's, as on
 * Linux without CAP_SYS_ADMIN for anybody else. A mount is a manifest line
 * built from the arguments and judged by the manifest's own parser, so a
 * program's mount and the boot's obey one set of rules: the source is a
 * volume's UUID= or LABEL=, or anything at all for a filesystem with no
 * volume (tmpfs, proc, devtmpfs); the data is the manifest's options (mode=,
 * size=, ro, ...). A device's path names the volume the boot's scan found on
 * it: BusyBox's mount turns LABEL= into one before it calls. MS_REMOUNT,
 * MS_BIND, MS_MOVE and the propagation flags are EINVAL: none of them is
 * implemented, and a flag ignored would be a mount other than the one asked
 * for. */
static long linux_sys_mount(uint64_t usrc, uint64_t utarget, uint64_t utype, uint64_t flags, uint64_t udata) {
    vibeos_cred_t me;
    vibeos_path_t w;
    vibeos_mounttab_entry_t e;
    char src[VIBEOS_MOUNTTAB_WHAT_MAX], type[VIBEOS_MOUNTTAB_TYPE_MAX], data[64], line[224];
    uint64_t known = LINUX_MS_RDONLY | LINUX_MS_NOSUID | LINUX_MS_NODEV | LINUX_MS_NOEXEC | LINUX_MS_SILENT;
    uint32_t n = 0, k;
    long r;

    linux_cred(&me);
    if (me.euid != 0u) {
        return -VIBEOS_EPERM;
    }
    /* The magic number old programs put in the top half means nothing. */
    if ((flags & LINUX_MS_MGC_MSK) == LINUX_MS_MGC_VAL) {
        flags &= ~(uint64_t)LINUX_MS_MGC_MSK;
    }
    if (flags & ~known) {
        return -VIBEOS_EINVAL;
    }
    if (!usrc || !utype || ks_copy_user_string(usrc, src, (int)sizeof(src)) != 0 ||
        ks_copy_user_string(utype, type, (int)sizeof(type)) != 0) {
        return -VIBEOS_EFAULT;
    }
    data[0] = 0;
    if (udata && ks_copy_user_string(udata, data, (int)sizeof(data)) != 0) {
        return -VIBEOS_EFAULT;
    }
    r = linux_walk_at((uint64_t)(uint32_t)LINUX_AT_FDCWD, utarget, 0, &w);
    if (r != 0) {
        return r;
    }
    if (!w.node.is_dir) {
        return -VIBEOS_ENOTDIR;
    }
    /* what where type options required */
#define MNT_PUT(s)                                                \
    for (k = 0; (s)[k] && n + 1u < sizeof(line); k++) {          \
        line[n++] = (s)[k];                                       \
    }
    MNT_PUT(src);
    MNT_PUT(" ");
    MNT_PUT("/x");   /* not the name: it may have a space in it, which a line has no way to say */
    MNT_PUT(" ");
    MNT_PUT(type);
    MNT_PUT(" ");
    MNT_PUT(data[0] ? data : "defaults");
    MNT_PUT((flags & LINUX_MS_RDONLY) ? ",ro" : "");
    MNT_PUT((flags & LINUX_MS_NOSUID) ? ",nosuid" : "");
    MNT_PUT((flags & LINUX_MS_NODEV) ? ",nodev" : "");
    MNT_PUT((flags & LINUX_MS_NOEXEC) ? ",noexec" : "");
    MNT_PUT(" required");
#undef MNT_PUT
    line[n] = 0;
    if (n + 1u >= sizeof(line) || vibeos_mounttab_parse_line(line, (long)n, &e) != VIBEOS_MOUNTTAB_OK) {
        return -VIBEOS_EINVAL;
    }
    /* Where is the directory the walk found, whatever it is called. */
    for (k = 0; w.path[k] && k + 1u < sizeof(e.at); k++) {
        e.at[k] = w.path[k];
    }
    e.at[k] = 0;
    if (w.path[k]) {
        return -VIBEOS_ENAMETOOLONG;   /* longer than the mount table keeps */
    }
    if (k <= 1u) {
        return -VIBEOS_EBUSY;   /* the root, which has its filesystem already */
    }
    return ks_mount(&e);
}

static long linux_sys_umount2(uint64_t utarget, uint64_t flags) {
    vibeos_cred_t me;
    vibeos_path_t w;
    long r;

    linux_cred(&me);
    if (me.euid != 0u) {
        return -VIBEOS_EPERM;
    }
    /* MNT_FORCE, MNT_DETACH and MNT_EXPIRE are not implemented: a detach
     * that left a busy mount attached would be a lie, so they are refused. */
    if (flags & ~(uint64_t)LINUX_UMOUNT_NOFOLLOW) {
        return -VIBEOS_EINVAL;
    }
    r = linux_walk_at((uint64_t)(uint32_t)LINUX_AT_FDCWD, utarget,
                      (flags & LINUX_UMOUNT_NOFOLLOW) ? VIBEOS_PATH_NOFOLLOW : 0u, &w);
    if (r != 0) {
        return r;
    }
    return ks_umount(w.path);
}

/* syncfs(fd): the filesystem the descriptor is on. */
static long linux_sys_syncfs(uint64_t fd) {
    vibeos_file_t *f = linux_file_get(fd);
    long r;

    if (!f) {
        return -VIBEOS_EBADF;
    }
    r = f->mnt ? vibeos_fs_sync(f->mnt) : 0;
    vibeos_file_put(f);
    return r;
}

/* fallocate(fd, mode, off, len). Mode 0 makes the file at least off + len long;
 * the space itself is not reserved - tmpfs has holes and FAT has no way to
 * promise - so what this guarantees is the size, which is what programs that
 * call it to extend a file use it for. KEEP_SIZE then has nothing to do. Hole
 * punching and the rest are refused. */
/* The filesystem's own fallocate for a regular file's description (E4-011):
 * 1 and *r when it had one, 0 when the caller is to emulate. The description
 * keeps its idea of the size, so a mode that grows the file says so to it. */
static int linux_file_fallocate(vibeos_file_t *f, uint32_t mode, uint64_t off, uint64_t len, long *r) {
    vibeos_fs_node_t node;
    uint32_t m = 0;
    int rc;

    if (!f->mnt || f->isdir || vibeos_file_node(f, &node) != 0) {
        return 0;
    }
    if (mode & LINUX_FALLOC_FL_KEEP_SIZE) {
        m |= VIBEOS_FALLOC_KEEP_SIZE;
    }
    if (mode & LINUX_FALLOC_FL_PUNCH_HOLE) {
        m |= VIBEOS_FALLOC_PUNCH;
    }
    rc = vibeos_fs_fallocate(f->mnt, &node, m, off, len);
    if (rc == -VIBEOS_EOPNOTSUPP) {
        return 0;
    }
    *r = rc;
    if (rc == 0 && !(m & VIBEOS_FALLOC_KEEP_SIZE) && f->size < off + len) {
        f->size = off + len;
    }
    return 1;
}

static long linux_sys_fallocate(uint64_t fd, uint64_t mode, uint64_t off, uint64_t len) {
    vibeos_file_t *f;
    vibeos_file_stat_t st;
    long r = 0;

    if ((int64_t)off < 0 || (int64_t)len <= 0) {
        return -VIBEOS_EINVAL;
    }
    if (mode & ~(uint64_t)(LINUX_FALLOC_FL_KEEP_SIZE | LINUX_FALLOC_FL_PUNCH_HOLE)) {
        return -VIBEOS_EOPNOTSUPP;
    }
    if ((mode & LINUX_FALLOC_FL_PUNCH_HOLE) && !(mode & LINUX_FALLOC_FL_KEEP_SIZE)) {
        return -VIBEOS_EINVAL;   /* Linux's rule: a punch never changes the size */
    }
    if ((int64_t)(off + len) < 0) {
        /* Past the largest offset a file can have. With FALLOC_FL_KEEP_SIZE
         * nothing below would have looked, and the call succeeded (LTP's
         * fallocate02). */
        return -VIBEOS_EFBIG;
    }
    if (!(f = linux_file_get(fd))) {
        return -VIBEOS_EBADF;
    }
    if (!f->ops->truncate || !f->ops->stat) {
        r = f->ops->pread ? -VIBEOS_EINVAL : -VIBEOS_ESPIPE;
    } else if ((f->flags & VIBEOS_O_ACCMODE) == VIBEOS_O_RDONLY) {
        r = -VIBEOS_EBADF;
    } else if (linux_file_fallocate(f, (uint32_t)mode, off, len, &r)) {
        /* the filesystem allocated, or punched, itself (E4-011) */
    } else if (mode & LINUX_FALLOC_FL_PUNCH_HOLE) {
        r = -VIBEOS_EOPNOTSUPP;
    } else if (!(mode & LINUX_FALLOC_FL_KEEP_SIZE)) {
        vibeos_file_stat_clear(&st);
        (void)f->ops->stat(f, &st);
        if (st.size < off + len) {
            r = f->ops->truncate(f, off + len);
        }
    }
    vibeos_file_put(f);
    return r;
}

/* fadvise64(fd, off, len, advice): advice about a cache this kernel does not
 * tune. Accepted, because it is advice; a pipe is ESPIPE and an advice Linux
 * does not have is EINVAL, as there. */
static long linux_sys_fadvise64(uint64_t fd, uint64_t off, uint64_t len, uint64_t advice) {
    vibeos_file_t *f = linux_file_get(fd);
    long r = 0;

    (void)off;
    (void)len;
    if (!f) {
        return -VIBEOS_EBADF;
    }
    if (!f->ops->pread && !f->ops->readdir) {
        r = -VIBEOS_ESPIPE;
    } else if (VIBEOS_ARG_INT(advice) < 0 || VIBEOS_ARG_INT(advice) > LINUX_POSIX_FADV_NOREUSE) {
        r = -VIBEOS_EINVAL;
    }
    vibeos_file_put(f);
    return r;
}

/* readahead(fd, off, count): the same, for a file open for reading. */
static long linux_sys_readahead(uint64_t fd) {
    vibeos_file_t *f = linux_file_get(fd);
    long r = 0;

    if (!f) {
        return -VIBEOS_EBADF;
    }
    if ((f->flags & VIBEOS_O_ACCMODE) == VIBEOS_O_WRONLY) {
        r = -VIBEOS_EBADF;
    } else if (!f->ops->pread) {
        r = -VIBEOS_EINVAL;
    }
    vibeos_file_put(f);
    return r;
}

/* ---- kernel-side copies: sendfile and copy_file_range (L1) ----------------------------
 *
 * One loop through a kernel page. The page's address goes where a user address
 * usually goes: every file type copies through vibeos_uaccess_copy, which does
 * not care whose memory it is, so the types need no second set of operations.
 * At most a megabyte a call - a syscall runs with interrupts masked, and a
 * short count is an answer every caller of these already handles. */
#define LINUX_COPY_MAX (1024u * 1024u)

static long linux_copy_between(vibeos_file_t *in, uint64_t *in_off, vibeos_file_t *out,
                               uint64_t *out_off, uint64_t len) {
    uint8_t *page = (uint8_t *)ks_page_alloc();
    uint64_t ioff = in_off ? *in_off : in->pos;
    uint64_t done = 0;
    long r = 0;

    if (!page) {
        return -VIBEOS_ENOMEM;
    }
    if (len > LINUX_COPY_MAX) {
        len = LINUX_COPY_MAX;
    }
    while (done < len) {
        uint64_t want = len - done > 4096u ? 4096u : len - done;
        long got = in->ops->pread(in, (uint64_t)(uintptr_t)page, want, ioff);
        long put;

        if (got <= 0) {
            r = got;
            break;
        }
        put = out_off ? out->ops->pwrite(out, (uint64_t)(uintptr_t)page, (uint64_t)got,
                                         *out_off + done)
                      : out->ops->write(out, (uint64_t)(uintptr_t)page, (uint64_t)got);
        if (put <= 0) {
            r = put;
            break;
        }
        done += (uint64_t)put;
        ioff += (uint64_t)put;
        if (put < got) {
            break;
        }
    }
    ks_page_free(page, "sendfile bounce buffer");
    if (in_off) {
        *in_off = ioff;
    } else {
        in->pos = ioff;
    }
    if (out_off) {
        *out_off += done;
    }
    return done > 0u ? (long)done : r;
}

/* An optional offset argument: read in, and written back when the call ends. */
static long linux_off_in(uint64_t uptr, uint64_t *off) {
    if (vibeos_uaccess_copy(off, (const void *)(uintptr_t)uptr, sizeof(*off)) != 0) {
        return -VIBEOS_EFAULT;
    }
    return (int64_t)*off < 0 ? -VIBEOS_EINVAL : 0;
}

/* sendfile(out, in, offset, count): from a file that has positions to anything
 * that can be written. */
static long linux_sys_sendfile(uint64_t out_fd, uint64_t in_fd, uint64_t off_uptr, uint64_t count) {
    vibeos_file_t *in = linux_file_get(in_fd), *out = linux_file_get(out_fd);
    uint64_t off = 0;
    long r = 0;

    if (!in || !out) {
        r = -VIBEOS_EBADF;
    } else if ((in->flags & VIBEOS_O_ACCMODE) == VIBEOS_O_WRONLY ||
               (out->flags & VIBEOS_O_ACCMODE) == VIBEOS_O_RDONLY) {
        r = -VIBEOS_EBADF;
    } else if (!in->ops->pread || !out->ops->write) {
        r = -VIBEOS_EINVAL;
    } else if (off_uptr != 0u) {
        r = linux_off_in(off_uptr, &off);
    }
    if (r == 0) {
        r = linux_copy_between(in, off_uptr ? &off : 0, out, 0, count);
        if (r >= 0 && off_uptr != 0u &&
            vibeos_uaccess_copy((void *)(uintptr_t)off_uptr, &off, sizeof(off)) != 0) {
            r = -VIBEOS_EFAULT;
        }
    }
    if (in) {
        vibeos_file_put(in);
    }
    if (out) {
        vibeos_file_put(out);
    }
    return r;
}

/* copy_file_range(in, off_in, out, off_out, len, flags): between two regular
 * files. A range copied onto itself is EINVAL, as Linux refuses it. */
static long linux_sys_copy_file_range(uint64_t in_fd, uint64_t in_uptr, uint64_t out_fd,
                                      uint64_t out_uptr, uint64_t len, uint64_t flags) {
    vibeos_file_t *in, *out;
    uint64_t ioff = 0, ooff = 0;
    long r = 0;

    if (flags != 0u) {
        return -VIBEOS_EINVAL;
    }
    in = linux_file_get(in_fd);
    out = linux_file_get(out_fd);
    if (!in || !out) {
        r = -VIBEOS_EBADF;
    } else if (in->ops != &vibeos_fops_regular || out->ops != &vibeos_fops_regular) {
        r = (in->ops == &vibeos_fops_dir || out->ops == &vibeos_fops_dir) ? -VIBEOS_EISDIR
                                                                          : -VIBEOS_EINVAL;
    } else if ((in->flags & VIBEOS_O_ACCMODE) == VIBEOS_O_WRONLY ||
               (out->flags & VIBEOS_O_ACCMODE) == VIBEOS_O_RDONLY ||
               (__atomic_load_n(&out->flags, __ATOMIC_ACQUIRE) & VIBEOS_O_APPEND)) {
        r = -VIBEOS_EBADF;
    }
    if (r == 0 && in_uptr != 0u) {
        r = linux_off_in(in_uptr, &ioff);
    }
    if (r == 0 && out_uptr != 0u) {
        r = linux_off_in(out_uptr, &ooff);
    }
    if (r == 0) {
        uint64_t a = in_uptr ? ioff : in->pos, b = out_uptr ? ooff : out->pos;
        /* Each range's end held at the largest offset rather than summed: a
         * huge len wrapped b + len to a small number, the overlap test came
         * out false and a file was copied onto itself (M-102). Linux cuts len
         * to what the source holds first, so it never meets the sum. */
        uint64_t a_end = len > ~0ull - a ? ~0ull : a + len;
        uint64_t b_end = len > ~0ull - b ? ~0ull : b + len;
        if (in->mnt == out->mnt && in->node == out->node && a < b_end && b < a_end) {
            r = -VIBEOS_EINVAL;
        }
    }
    if (r == 0) {
        uint64_t opos = out->pos;
        r = linux_copy_between(in, in_uptr ? &ioff : 0, out, out_uptr ? &ooff : &opos, len);
        if (r >= 0 && !out_uptr) {
            out->pos = opos;
        }
        if (r >= 0 && in_uptr &&
            vibeos_uaccess_copy((void *)(uintptr_t)in_uptr, &ioff, sizeof(ioff)) != 0) {
            r = -VIBEOS_EFAULT;
        }
        if (r >= 0 && out_uptr &&
            vibeos_uaccess_copy((void *)(uintptr_t)out_uptr, &ooff, sizeof(ooff)) != 0) {
            r = -VIBEOS_EFAULT;
        }
    }
    if (in) {
        vibeos_file_put(in);
    }
    if (out) {
        vibeos_file_put(out);
    }
    return r;
}

static long linux_sys_close(uint64_t fd) {
    return linux_fd_close(fd);
}

/* close_range(first, last, flags): close - or with CLOSE_RANGE_CLOEXEC, mark
 * close-on-exec - every descriptor in the range. What a program runs before it
 * execs something it does not trust with its descriptors. */
static long linux_sys_close_range(uint64_t first, uint64_t last, uint64_t flags) {
    vibeos_procstate_t *ps = linux_cur_ps();
    int hi;
    uint64_t fd;

    /* All three are unsigned int to Linux (#70). */
    first = (uint32_t)first;
    last = (uint32_t)last;
    flags = (uint32_t)flags;
    if (!ps || first > last || (flags & ~(uint64_t)(LINUX_CLOSE_RANGE_UNSHARE | LINUX_CLOSE_RANGE_CLOEXEC))) {
        return -VIBEOS_EINVAL;
    }
    if ((flags & LINUX_CLOSE_RANGE_UNSHARE) &&
        __atomic_load_n(&ps->files_users, __ATOMIC_ACQUIRE) > 1u) {
        /* "Give this thread a table of its own first." A process with one
         * thread already has one, and the flag asks for nothing. With more,
         * it is unshare(CLONE_FILES), which needs a thread to be able to hold
         * a table apart from its process (L6); refusing is better than closing
         * descriptors in a table the other threads are still using. */
        return -VIBEOS_EINVAL;
    }
    ks_lock(&ps->files_lock, __func__);
    hi = vibeos_fdtable_highest(&ps->files);
    ks_unlock(&ps->files_lock);
    if (hi < 0 || first > (uint64_t)hi) {
        return 0;
    }
    if (last > (uint64_t)hi) {
        last = (uint64_t)hi;
    }
    for (fd = first; fd <= last; fd++) {
        if (flags & LINUX_CLOSE_RANGE_CLOEXEC) {
            ks_lock(&ps->files_lock, __func__);
            if (vibeos_fdtable_get(&ps->files, fd)) {
                (void)vibeos_fdtable_set_flags(&ps->files, fd,
                    vibeos_fdtable_flags(&ps->files, fd) | VIBEOS_FD_CLOEXEC);
            }
            ks_unlock(&ps->files_lock);
        } else {
            (void)linux_fd_close(fd);
        }
    }
    return 0;
}

/* ---- pipes and duplicates -------------------------------------------------------------- */

/* pipe2(): two descriptors onto one buffer, read end first. */
static long linux_sys_pipe2(uint64_t fds_uptr, uint64_t flags) {
    vibeos_file_t *rd, *wr;
    uint32_t fdflags = (flags & VIBEOS_O_CLOEXEC) ? VIBEOS_FD_CLOEXEC : 0u;
    uint32_t rgen, wgen;
    long r, rfd, wfd;
    int kfds[2];

    if (ks_current() < 0 || !ks_id(ks_current())->is_user) {
        return -VIBEOS_EINVAL;
    }
    if (flags & ~(uint64_t)(VIBEOS_O_CLOEXEC | VIBEOS_O_NONBLOCK)) {
        return -VIBEOS_EINVAL;
    }
    {
        vibeos_cred_t c;

        linux_cred(&c);
        /* Charged to the real user, as Linux charges current_user(); a
         * privileged caller to nobody, as Linux exempts CAP_SYS_RESOURCE. */
        r = vibeos_open_pipe((uint32_t)flags, ks_id(ks_current())->tgid, c.euid == 0u ? 0u : c.uid, &rd, &wr);
    }
    if (r != 0) {
        return r;
    }
    rgen = rd->gen;
    wgen = wr->gen;
    rfd = linux_fd_install(rd, fdflags, 0);
    if (rfd < 0) {
        vibeos_file_put(wr);
        return rfd;
    }
    wfd = linux_fd_install(wr, fdflags, 0);
    if (wfd < 0) {
        (void)linux_fd_withdraw((uint64_t)rfd, rd, rgen);
        return wfd;
    }
    kfds[0] = (int)rfd;
    kfds[1] = (int)wfd;
    /* Copied out fault-safe: a sibling munmap between the range check and this
     * write would fault in ring 0. On fault both descriptors are already
     * installed, so they are taken back rather than leaked - unless a sibling
     * closed one meanwhile, whose number may be another file's by now. */
    if (vibeos_uaccess_copy((void *)(uintptr_t)fds_uptr, kfds, sizeof(kfds)) != 0) {
        (void)linux_fd_withdraw((uint64_t)rfd, rd, rgen);
        (void)linux_fd_withdraw((uint64_t)wfd, wr, wgen);
        return -VIBEOS_EFAULT;
    }
    return 0;
}

/* dup2 and dup3: make newfd name what oldfd names - the same description, so the
 * two share an offset. This is how a shell attaches a pipe to a program's
 * standard input or output without the program knowing. */
static long linux_dup_to(uint64_t oldfd, uint64_t newfd, uint32_t fdflags) {
    vibeos_procstate_t *ps = linux_cur_ps();
    vibeos_file_t *f, *old = 0;
    int r;

    if (!ps) {
        return -VIBEOS_EINVAL;
    }
    oldfd = LINUX_FD(oldfd);
    newfd = LINUX_FD(newfd);
    /* One critical section: the source read, the target replaced and the new
     * reference taken, so a sibling's close of either descriptor lands wholly
     * before or wholly after. Whatever the target named is released outside
     * the lock, because releasing a pipe end wakes whoever was waiting on it. */
    ks_lock(&ps->files_lock, __func__);
    f = vibeos_fdtable_get(&ps->files, oldfd);
    if (!f) {
        ks_unlock(&ps->files_lock);
        return -VIBEOS_EBADF;
    }
    vibeos_file_get(f);
    r = vibeos_fdtable_install_at(&ps->files, newfd, f, fdflags, &old);
    ks_unlock(&ps->files_lock);
    if (r != 0) {
        vibeos_file_put(f);
        return r == VIBEOS_FDT_NOMEM ? -VIBEOS_ENOMEM : -VIBEOS_EBADF;
    }
    if (old) {
        linux_close_rules(old);
        vibeos_file_put(old);
    }
    return (long)newfd;
}

static long linux_sys_dup2(uint64_t oldfd, uint64_t newfd) {
    /* Compared as the ints Linux compares (#70). */
    oldfd = LINUX_FD(oldfd);
    newfd = LINUX_FD(newfd);
    if (oldfd == newfd) {
        /* Linux answers newfd if oldfd is open, EBADF if not, and changes
         * nothing - not even the close-on-exec flag. */
        vibeos_file_t *f = linux_file_get(oldfd);
        if (!f) {
            return -VIBEOS_EBADF;
        }
        vibeos_file_put(f);
        return (long)newfd;
    }
    return linux_dup_to(oldfd, newfd, 0);
}

static long linux_sys_dup3(uint64_t oldfd, uint64_t newfd, uint64_t flags) {
    oldfd = LINUX_FD(oldfd);
    newfd = LINUX_FD(newfd);
    flags = (uint32_t)flags;
    if (oldfd == newfd || (flags & ~(uint64_t)VIBEOS_O_CLOEXEC)) {
        return -VIBEOS_EINVAL;
    }
    return linux_dup_to(oldfd, newfd, (flags & VIBEOS_O_CLOEXEC) ? VIBEOS_FD_CLOEXEC : 0u);
}

/* dup() and F_DUPFD: the lowest free number at or above `min`. */
static long linux_dup_from(uint64_t oldfd, uint32_t min, uint32_t fdflags) {
    vibeos_file_t *f = linux_file_get(oldfd);

    if (!f) {
        return -VIBEOS_EBADF;
    }
    return linux_fd_install(f, fdflags, min);   /* takes the reference get gave */
}

static long linux_sys_dup(uint64_t oldfd) {
    return linux_dup_from(oldfd, 0, 0);
}

/* The range a struct flock names: from l_start, counted from the start of the
 * file, the description's position or the end, for l_len bytes - to the end of
 * the file wherever that goes when l_len is 0, and backwards from the start
 * when it is negative. */
static long linux_flock_range(vibeos_file_t *f, const linux_flock_t *fl, uint64_t *start,
                              uint64_t *end) {
    int64_t base = 0, s, e;

    switch (fl->l_whence) {
        case VIBEOS_SEEK_SET:
            break;
        case VIBEOS_SEEK_CUR:
            base = (int64_t)f->pos;
            break;
        case VIBEOS_SEEK_END: {
            vibeos_file_stat_t st;
            vibeos_file_stat_clear(&st);
            if (f->ops->stat) {
                (void)f->ops->stat(f, &st);
            }
            base = (int64_t)st.size;
            break;
        }
        default:
            return -VIBEOS_EINVAL;
    }
    if (fl->l_start > 0 && base > INT64_MAX - fl->l_start) {
        return -VIBEOS_EOVERFLOW;
    }
    s = base + fl->l_start;
    /* A start before the file is refused before the length is applied, as
     * Linux's flock64_to_posix_lock does: from a start of zero or more, a
     * negative length cannot overflow, and s - 1 cannot either (#25). */
    if (s < 0) {
        return -VIBEOS_EINVAL;
    }
    if (fl->l_len == 0) {
        *start = (uint64_t)s;
        *end = VIBEOS_FLK_END;
        return 0;
    }
    if (fl->l_len > 0) {
        if (s > INT64_MAX - (fl->l_len - 1)) {
            return -VIBEOS_EOVERFLOW;
        }
        e = s + fl->l_len - 1;
    } else {
        e = s - 1;
        s = s + fl->l_len;
    }
    if (s < 0) {
        return -VIBEOS_EINVAL;
    }
    *start = (uint64_t)s;
    *end = (uint64_t)e;
    return 0;
}

/* Take a lock, waiting for it if `wait`. This layer does the waiting - the
 * lock table only ever answers - the way a pipe's reader waits: give up the
 * core, try again, and stop for a signal. A wait that could never end is
 * refused first, for record locks a process holds (EDEADLK); Linux looks for
 * no deadlock among description-owned locks, and neither does this. */
static long linux_lock_take(uint32_t space, vibeos_file_t *f, uint64_t owner, uint32_t pid,
                            uint32_t type, uint64_t start, uint64_t end, int wait, int detect) {
    const void *fs;
    uint64_t node, blocker = 0;
    long r;

    linux_lock_key(f, &fs, &node);
    for (;;) {
        r = vibeos_flk_set(space, fs, node, owner, pid, type, start, end, &blocker);
        if (r != -VIBEOS_EAGAIN || !wait) {
            break;
        }
        if (detect && (r = vibeos_flk_wait(owner, blocker)) != 0) {
            break;   /* EDEADLK, or ENOLCK with no room to watch the wait (#279) */
        }
        if (ks_current() >= 0 && ks_signal_interrupts(ks_current())) {
            r = -VIBEOS_RESTART_CALL;
            break;
        }
        ks_block_point();
    }
    if (wait && detect) {
        vibeos_flk_wait_done(owner);
    }
    return r;
}

/* F_GETLK, F_SETLK, F_SETLKW and their open-file-description forms. A process
 * owns the first three's locks, the description the others'; both are in one
 * space, so each sees the other's. SQLite's correctness rests on these, which
 * is why they used to answer ENOLCK rather than pretend. */
static long linux_fcntl_lock(vibeos_file_t *f, int cmd, uint64_t uptr) {
    linux_flock_t fl;
    uint64_t start = 0, end = 0, owner;
    uint32_t type, pid = 0, acc = f->flags & VIBEOS_O_ACCMODE;
    int ofd = cmd == LINUX_F_OFD_GETLK || cmd == LINUX_F_OFD_SETLK || cmd == LINUX_F_OFD_SETLKW;
    int get = cmd == LINUX_F_GETLK || cmd == LINUX_F_OFD_GETLK;
    const void *fs;
    uint64_t node;
    long r;

    /* Judged here and not by the row: whether fcntl's third argument is a
     * pointer at all depends on the command, and six commands say it is - more
     * than a row has descriptors for. */
    if (!linux_user_ok(uptr, sizeof(fl), get) ||
        vibeos_uaccess_copy(&fl, (const void *)(uintptr_t)uptr, sizeof(fl)) != 0) {
        return -VIBEOS_EFAULT;
    }
    if (ofd && fl.l_pid != 0) {
        return -VIBEOS_EINVAL;   /* Linux reserves the field for these */
    }
    if (fl.l_type == LINUX_F_RDLCK) {
        type = VIBEOS_FLK_SHARED;
    } else if (fl.l_type == LINUX_F_WRLCK) {
        type = VIBEOS_FLK_EXCL;
    } else if (fl.l_type == LINUX_F_UNLCK && !get) {
        type = VIBEOS_FLK_UNLOCK;
    } else {
        return -VIBEOS_EINVAL;
    }
    r = linux_flock_range(f, &fl, &start, &end);
    if (r != 0) {
        return r;
    }
    if (ofd) {
        owner = VIBEOS_FLK_OWNER_FILE(f);
    } else {
        owner = linux_lock_owner_proc();
        pid = ks_current() >= 0 ? ks_id(ks_current())->tgid : 0u;
    }
    if (get) {
        vibeos_flk_info_t info;
        linux_lock_key(f, &fs, &node);
        if (vibeos_flk_test(VIBEOS_FLK_RECORD, fs, node, owner, type, start, end, &info)) {
            fl.l_type = info.type == VIBEOS_FLK_EXCL ? LINUX_F_WRLCK : LINUX_F_RDLCK;
            fl.l_whence = VIBEOS_SEEK_SET;
            fl.l_start = (int64_t)info.start;
            fl.l_len = info.end == VIBEOS_FLK_END ? 0 : (int64_t)(info.end - info.start + 1u);
            fl.l_pid = info.pid ? (int32_t)info.pid : -1;   /* -1: a description's, no process */
        } else {
            fl.l_type = LINUX_F_UNLCK;   /* and nothing else is touched */
        }
        return vibeos_uaccess_copy((void *)(uintptr_t)uptr, &fl, sizeof(fl)) != 0 ? -VIBEOS_EFAULT : 0;
    }
    /* A read lock needs a descriptor that can read, a write lock one that can
     * write: EBADF, as Linux says. */
    if ((type == VIBEOS_FLK_SHARED && acc == VIBEOS_O_WRONLY) ||
        (type == VIBEOS_FLK_EXCL && acc == VIBEOS_O_RDONLY)) {
        return -VIBEOS_EBADF;
    }
    return linux_lock_take(VIBEOS_FLK_RECORD, f, owner, pid, type, start, end,
                           cmd == LINUX_F_SETLKW || cmd == LINUX_F_OFD_SETLKW, !ofd);
}

/* flock(fd, op): one lock on the whole file, held by the open file description
 * - so a dup and a fork share it, and it goes when the last descriptor naming
 * the description does. It does not see fcntl's locks, nor they it. */
static long linux_sys_flock(uint64_t fd, uint64_t op) {
    vibeos_file_t *f;
    uint32_t type;
    long r;

    switch (VIBEOS_ARG_INT(op) & ~LINUX_LOCK_NB) {
        case LINUX_LOCK_SH: type = VIBEOS_FLK_SHARED; break;
        case LINUX_LOCK_EX: type = VIBEOS_FLK_EXCL; break;
        case LINUX_LOCK_UN: type = VIBEOS_FLK_UNLOCK; break;
        default: return -VIBEOS_EINVAL;
    }
    if (!(f = linux_file_get(fd))) {
        return -VIBEOS_EBADF;
    }
    r = linux_lock_take(VIBEOS_FLK_WHOLE, f, VIBEOS_FLK_OWNER_FILE(f), 0, type, 0, VIBEOS_FLK_END,
                        !(VIBEOS_ARG_INT(op) & LINUX_LOCK_NB), 0);
    vibeos_file_put(f);
    return r;   /* -EAGAIN is EWOULDBLOCK: one number on Linux */
}

/* fcntl(): descriptor flags, status flags, duplicates and record locks. */
static long linux_sys_fcntl(uint64_t fd, uint64_t cmd, uint64_t arg) {
    vibeos_procstate_t *ps = linux_cur_ps();
    vibeos_file_t *f;
    long r;

    fd = LINUX_FD(fd);   /* it reaches the table directly below (#70) */
    switch (VIBEOS_ARG_INT(cmd)) {
        case LINUX_F_DUPFD:
        case LINUX_F_DUPFD_CLOEXEC:
            if (arg >= VIBEOS_FD_MAX) {
                return -VIBEOS_EINVAL;
            }
            return linux_dup_from(fd, (uint32_t)arg,
                                  VIBEOS_ARG_INT(cmd) == LINUX_F_DUPFD_CLOEXEC ? VIBEOS_FD_CLOEXEC : 0u);
        case LINUX_F_GETFD:
        case LINUX_F_SETFD:
            if (!ps) {
                return -VIBEOS_EBADF;
            }
            ks_lock(&ps->files_lock, __func__);
            if (!vibeos_fdtable_get(&ps->files, fd)) {
                r = -VIBEOS_EBADF;
            } else if (VIBEOS_ARG_INT(cmd) == LINUX_F_GETFD) {
                r = (long)(vibeos_fdtable_flags(&ps->files, fd) & VIBEOS_FD_CLOEXEC);
            } else {
                r = vibeos_fdtable_set_flags(&ps->files, fd,
                                             (uint32_t)arg & VIBEOS_FD_CLOEXEC) == 0 ? 0 : -VIBEOS_EBADF;
            }
            ks_unlock(&ps->files_lock);
            return r;
        case LINUX_F_GETFL:
            if (!(f = linux_file_get(fd))) {
                return -VIBEOS_EBADF;
            }
            r = (long)__atomic_load_n(&f->flags, __ATOMIC_ACQUIRE);
            vibeos_file_put(f);
            return r;
        case LINUX_F_SETFL:
            if (!(f = linux_file_get(fd))) {
                return -VIBEOS_EBADF;
            }
            /* The description's, so every descriptor naming it sees the change:
             * that is what makes O_NONBLOCK on a dup'd pipe end mean anything. */
            (void)vibeos_file_change_flags(f, LINUX_SETFL_MASK, (uint32_t)arg & LINUX_SETFL_MASK);
            vibeos_file_put(f);
            return 0;
        case LINUX_F_GETPIPE_SZ:
        case LINUX_F_SETPIPE_SZ:
            /* How much a pipe holds, and a new size for it (docs/abi/ L7):
             * rounded up to a power of two pages, as Linux rounds it; past
             * pipe-max-size only for the superuser, and past what this kernel
             * keeps for nobody (ENOMEM); smaller than what it holds is EBUSY. */
            if (!(f = linux_file_get(fd))) {
                return -VIBEOS_EBADF;
            }
            if (f->ops != &vibeos_fops_pipe) {
                r = -VIBEOS_EBADF;
            } else if (VIBEOS_ARG_INT(cmd) == LINUX_F_GETPIPE_SZ) {
                r = (long)vibeos_pipe_capacity(f->pipe);
            } else if ((int64_t)(int32_t)(uint32_t)arg <= 0 && (uint32_t)arg != 0u) {
                r = -VIBEOS_EINVAL;
            } else {
                vibeos_cred_t c;

                linux_cred(&c);
                if ((uint32_t)arg > VIBEOS_PIPE_MAX_BYTES) {
                    r = c.euid == 0u ? -VIBEOS_ENOMEM : -VIBEOS_EPERM;
                } else {
                    r = vibeos_pipe_resize(f->pipe, (uint32_t)arg);
                    r = r == -1 ? -VIBEOS_EBUSY : r == -2 ? -VIBEOS_ENOMEM :
                        r == -4 ? -VIBEOS_EPERM : r < 0 ? -VIBEOS_EINVAL : r;
                }
            }
            vibeos_file_put(f);
            return r;
        case LINUX_F_GETLK:
        case LINUX_F_SETLK:
        case LINUX_F_SETLKW:
        case LINUX_F_OFD_GETLK:
        case LINUX_F_OFD_SETLK:
        case LINUX_F_OFD_SETLKW:
            if (!(f = linux_file_get(fd))) {
                return -VIBEOS_EBADF;
            }
            r = linux_fcntl_lock(f, VIBEOS_ARG_INT(cmd), arg);
            vibeos_file_put(f);
            return r;
        default:
            return -VIBEOS_EINVAL;
    }
}

/* ---- metadata ---------------------------------------------------------------------- */

/* Fill a struct stat the caller can believe. Assembled in the kernel and copied
 * out once: filling the user buffer field by field would fault in ring 0 if a
 * sibling munmaps it between the range check and any of these writes (uaccess
 * follow-up to 6a94a32, same class as H-026). */
static long linux_write_stat(uint64_t ubuf, const vibeos_file_stat_t *st, uint64_t dev) {
    linux_stat_t k;
    uint8_t *raw = (uint8_t *)&k;
    uint32_t i;

    for (i = 0; i < sizeof(k); i++) {
        raw[i] = 0;   /* padding included: it is copied out */
    }
    k.st_dev = dev;
    k.st_ino = st->ino;
    k.st_nlink = st->nlink || st->unlinked ? st->nlink : 1u;
    k.st_mode = st->mode;
    k.st_uid = st->uid;
    k.st_gid = st->gid;
    k.st_rdev = st->rdev;   /* Linux's encoding of a small number is the kernel's */
    k.st_size = (int64_t)st->size;
    /* The size a program should read and write in (M-262): a C library sizes
     * its stdio buffer by it, and 512 made every buffered write a syscall per
     * 512 bytes. A page, as Linux says for its own filesystems. st_blocks
     * stays in 512-byte units, which is what that field always counts. */
    k.st_blksize = 4096;
    k.st_blocks = (int64_t)vibeos_ceil_div_u64(st->size, 512ull);
    k.st_atime = st->atime_ns / 1000000000ull;
    k.st_atime_nsec = st->atime_ns % 1000000000ull;
    k.st_mtime = st->mtime_ns / 1000000000ull;
    k.st_mtime_nsec = st->mtime_ns % 1000000000ull;
    k.st_ctime = st->ctime_ns / 1000000000ull;
    k.st_ctime_nsec = st->ctime_ns % 1000000000ull;
    if (vibeos_uaccess_copy((void *)(uintptr_t)ubuf, &k, sizeof(k)) != 0) {
        return -VIBEOS_EFAULT;
    }
    return 0;
}

/* Which device a file is on, as st_dev reports it: the mount's place in the
 * table, from 1. A program that asks whether two names are one file compares
 * st_dev and st_ino - cp and mv do, to refuse copying a file onto itself - and
 * with every filesystem answering 0 a file in /tmp and one on the boot volume
 * with the same inode number were the same file. 0 is what is on no mount: a
 * pipe, a socket, the console. */
uint64_t linux_dev_of(const vibeos_fsmount_t *mnt) {
    uint32_t i;

    for (i = 0; mnt && i < vibeos_fs_mount_count(); i++) {
        if (vibeos_fs_mount_at(i) == mnt) {
            return (uint64_t)i + 1u;
        }
    }
    return 0;
}

/* What a descriptor says about itself: the type decides - a pipe is a FIFO and
 * a socket a socket, where both used to come out as whatever the table entry
 * happened to resemble. */
static long linux_stat_fd(uint64_t fd, vibeos_file_stat_t *st, uint64_t *dev) {
    vibeos_file_t *f = linux_file_get(fd);
    long r;

    if (!f) {
        return -VIBEOS_EBADF;
    }
    vibeos_file_stat_clear(st);
    r = f->ops->stat ? (long)f->ops->stat(f, st) : 0;
    *dev = linux_dev_of(f->mnt);
    vibeos_file_put(f);
    return r < 0 ? r : 0;
}

/* What stat reports for a name, or for `dirfd` itself when the path is empty
 * and AT_EMPTY_PATH is set: newfstatat's and statx's question, asked once.
 * `atflags` has been checked by the caller. */
long linux_stat_get(uint64_t dirfd, uint64_t path_uptr, uint64_t atflags,
                    vibeos_file_stat_t *st, uint64_t *dev) {
    vibeos_path_t w;
    char first = 0;
    long r;

    /* The first byte, to learn whether the path is empty - and the range is
     * judged before it is read (M-082). A path is not one of the pointers a
     * row declares, so nothing had asked whose memory this was, and the copy
     * that follows is fault-tolerant, not permission-checked: ring 0 reads a
     * page that is mapped whoever it is mapped for. So a path pointing at a
     * PROT_NONE page of the program's own, or at the kernel, was read; the
     * call then answered ENOENT if the byte was zero and EFAULT if it was not,
     * which is one bit of memory the program may not read, a call at a time.
     * Found by LTP's statx03, which expects EFAULT and got ENOENT. */
    if (!linux_user_ok(path_uptr, 1u, 0) ||
        vibeos_uaccess_copy(&first, (const void *)(uintptr_t)path_uptr, 1u) != 0) {
        return -VIBEOS_EFAULT;
    }
    if (first == 0) {
        if ((atflags & LINUX_AT_EMPTY_PATH) == 0) {
            return -VIBEOS_ENOENT;
        }
        if (VIBEOS_ARG_INT(dirfd) != LINUX_AT_FDCWD) {
            return linux_stat_fd(dirfd, st, dev);
        }
        r = linux_walk_fd(dirfd, &w);
    } else {
        /* Directory or file? The answer changes what a program does, not just
         * what it prints: ls given a directory lists it and given a file names
         * it, so reporting the wrong one produces a plausible wrong result
         * rather than an error. The filesystem decides; how it decides is its
         * business. */
        r = linux_walk_at(dirfd, path_uptr,
                          (atflags & LINUX_AT_SYMLINK_NOFOLLOW) ? VIBEOS_PATH_NOFOLLOW : 0u, &w);
    }
    if (r != 0) {
        return r;
    }
    vibeos_file_stat_from_node(st, &w.node);
    *dev = linux_dev_of(w.mnt);
    return 0;
}

static long linux_sys_fstat(uint64_t fd, uint64_t ubuf) {
    vibeos_file_stat_t st;
    uint64_t dev = 0;
    long r = linux_stat_fd(fd, &st, &dev);

    return r < 0 ? r : linux_write_stat(ubuf, &st, dev);
}

/* newfstatat(dirfd, path, buf, flags): stat by name, or by fd when the path is
 * empty and AT_EMPTY_PATH is set. */
static long linux_sys_newfstatat(uint64_t dirfd, uint64_t path_uptr, uint64_t ubuf,
                                 uint64_t flags) {
    vibeos_file_stat_t st;
    uint64_t dev = 0;
    long r;

    if (flags & ~(uint64_t)(LINUX_AT_EMPTY_PATH | LINUX_AT_SYMLINK_NOFOLLOW |
                            LINUX_AT_NO_AUTOMOUNT)) {
        return -VIBEOS_EINVAL;
    }
    r = linux_stat_get(dirfd, path_uptr, flags, &st, &dev);
    return r < 0 ? r : linux_write_stat(ubuf, &st, dev);
}

/* stat(path, buf) and lstat(path, buf): the two newfstatat spellings a program
 * built before the *at calls uses. */
static long linux_sys_stat(uint64_t path_uptr, uint64_t ubuf) {
    return linux_sys_newfstatat((uint64_t)(uint32_t)LINUX_AT_FDCWD, path_uptr, ubuf, 0);
}

static long linux_sys_lstat(uint64_t path_uptr, uint64_t ubuf) {
    return linux_sys_newfstatat((uint64_t)(uint32_t)LINUX_AT_FDCWD, path_uptr, ubuf,
                                LINUX_AT_SYMLINK_NOFOLLOW);
}

/* getdents64(fd, buf, len) and getdents, the call before it: records from the
 * directory the descriptor names, as many as fit. The file layer hands out
 * entries by position (vibeos_dirent_t); the record is Linux's and is made
 * here, in one of two shapes - getdents64 has the type after the header,
 * getdents in the record's last byte.
 *
 * Each record carries the position after it in d_off, and the description's
 * position is that - so lseek(fd, 0) starts the directory again and seekdir
 * returns to an entry telldir named. A buffer too small for even one record is
 * EINVAL, where an empty directory is 0. */
static long linux_getdents(uint64_t fd, uint64_t buf, uint64_t len, int old) {
    vibeos_file_t *f = linux_file_get(fd);
    uint64_t used = 0;
    uint32_t steps;
    long r = 0;

    if (!f) {
        return -VIBEOS_EBADF;
    }
    if (!f->ops->readdir) {
        vibeos_file_put(f);
        return -VIBEOS_ENOTDIR;
    }
    /* The offset is the description's: two threads listing through one
     * directory each read entries at it and moved it on - the same entry
     * twice, another never (#24). Taken in turn, as read takes it. */
    vibeos_file_pos_take(f);
    /* Bounded: a filesystem whose listing never ends must not hold a core. */
    for (steps = 0; steps < 4096u; steps++) {
        /* The record, built here and copied out whole (M-052): filling the
         * user's buffer field by field faulted in ring 0 if a sibling unmapped
         * it after the range check. Room for the longest name there is. */
        uint64_t rec[(sizeof(linux_dirent64_t) + VIBEOS_NAME_MAX + 2u + 7u) / 8u + 1u];
        vibeos_dirent_t de;
        uint32_t n = 0, k, reclen;
        int got = f->ops->readdir(f, f->pos, &de);

        if (got == VIBEOS_READDIR_END) {
            break;
        }
        if (got == VIBEOS_READDIR_SKIP) {
            f->pos = de.next;
            continue;
        }
        if (got < 0) {
            r = got;
            break;
        }
        while (de.name[n]) {
            n++;
        }
        /* The header, the name and its NUL - and, the old way, the type's own
         * byte - rounded up to 8 as Linux does. */
        reclen = old ? (uint32_t)((offsetof(linux_dirent_t, d_name) + n + 2u + 7u) & ~7u)
                     : (uint32_t)((offsetof(linux_dirent64_t, d_name) + n + 1u + 7u) & ~7u);
        if (used + reclen > len) {
            if (used == 0u) {
                r = -VIBEOS_EINVAL;
            }
            break;
        }
        for (k = 0; k < (uint32_t)(sizeof(rec) / sizeof(rec[0])); k++) {
            rec[k] = 0;
        }
        if (old) {
            linux_dirent_t *d = (linux_dirent_t *)(void *)rec;
            d->d_ino = de.ino;
            d->d_off = de.next;
            d->d_reclen = (uint16_t)reclen;
            for (k = 0; k < n; k++) {
                d->d_name[k] = de.name[k];
            }
            ((uint8_t *)rec)[reclen - 1u] = (uint8_t)LINUX_DT_OF(de.mode);
        } else {
            linux_dirent64_t *d = (linux_dirent64_t *)(void *)rec;
            d->d_ino = de.ino;
            d->d_off = (int64_t)de.next;
            d->d_reclen = (uint16_t)reclen;
            d->d_type = (uint8_t)LINUX_DT_OF(de.mode);
            for (k = 0; k < n; k++) {
                d->d_name[k] = de.name[k];
            }
        }
        if (vibeos_uaccess_copy((void *)(uintptr_t)(buf + used), rec, reclen) != 0) {
            r = -VIBEOS_EFAULT;
            break;
        }
        used += reclen;
        f->pos = de.next;
    }
    vibeos_file_pos_give(f);
    vibeos_file_put(f);
    return used > 0u ? (long)used : r;
}

/* An ioctl's argument, when the request says it is a pointer. Judged here and
 * not by the row: which requests carry one, and how long, is a table of its
 * own - more than a row has descriptors for. */
static int linux_ioctl_arg(uint64_t arg, uint64_t n, int write) {
    return linux_user_ok(arg, n, write);
}

/* The terminal's requests, on a description of a terminal. The modes
 * are kept in Linux's numbering (vibeos/tty.h), so this is a copy field by
 * field between two structures that agree, not a translation. */
static long linux_tty_ioctl(vibeos_term_t *term, int job_control, uint32_t req, uint64_t arg) {
    vibeos_tty_modes_t m;
    vibeos_tty_size_t sz;
    linux_termios_t t;
    linux_winsize_t w;
    uint8_t *raw;
    uint32_t i;

    switch (req) {
        case LINUX_TCGETS:
            if (!linux_ioctl_arg(arg, sizeof(t), 1)) {
                return -VIBEOS_EFAULT;
            }
            vibeos_term_get(term, &m);
            raw = (uint8_t *)&t;
            for (i = 0; i < sizeof(t); i++) {
                raw[i] = 0;
            }
            t.c_iflag = m.iflag;
            t.c_oflag = m.oflag;
            t.c_cflag = m.cflag;
            t.c_lflag = m.lflag;
            t.c_line = m.line;
            for (i = 0; i < VIBEOS_TTY_NCC; i++) {
                t.c_cc[i] = m.cc[i];
            }
            return vibeos_uaccess_copy((void *)(uintptr_t)arg, &t, sizeof(t)) != 0 ? -VIBEOS_EFAULT : 0;
        case LINUX_TCSETS:
        case LINUX_TCSETSW:
        case LINUX_TCSETSF:
            /* "Now", "once output has drained" - which it always has: nothing
             * is queued for the console - and "drained, with unread input
             * thrown away". */
            if (!linux_ioctl_arg(arg, sizeof(t), 0) ||
                vibeos_uaccess_copy(&t, (const void *)(uintptr_t)arg, sizeof(t)) != 0) {
                return -VIBEOS_EFAULT;
            }
            {
                /* A background job does not change the terminal (S1 step 2). */
                long job = job_control ? vibeos_term_job_check(term, VIBEOS_SIGTTOU) : 0;
                if (job != 0) {
                    return job;
                }
            }
            m.iflag = t.c_iflag;
            m.oflag = t.c_oflag;
            m.cflag = t.c_cflag;
            m.lflag = t.c_lflag;
            m.line = t.c_line;
            for (i = 0; i < VIBEOS_TTY_NCC; i++) {
                m.cc[i] = t.c_cc[i];
            }
            vibeos_term_set(term, &m, req == LINUX_TCSETSF);
            return 0;
        case LINUX_TIOCGWINSZ:
            if (!linux_ioctl_arg(arg, sizeof(w), 1)) {
                return -VIBEOS_EFAULT;
            }
            vibeos_term_get_size(term, &sz);
            w.ws_row = sz.rows;
            w.ws_col = sz.cols;
            w.ws_xpixel = sz.xpixel;
            w.ws_ypixel = sz.ypixel;
            return vibeos_uaccess_copy((void *)(uintptr_t)arg, &w, sizeof(w)) != 0 ? -VIBEOS_EFAULT : 0;
        case LINUX_TIOCSWINSZ:
            if (!linux_ioctl_arg(arg, sizeof(w), 0) ||
                vibeos_uaccess_copy(&w, (const void *)(uintptr_t)arg, sizeof(w)) != 0) {
                return -VIBEOS_EFAULT;
            }
            {
                long job = job_control ? vibeos_term_job_check(term, VIBEOS_SIGTTOU) : 0;
                if (job != 0) {
                    return job;
                }
            }
            sz.rows = w.ws_row;
            sz.cols = w.ws_col;
            sz.xpixel = w.ws_xpixel;
            sz.ypixel = w.ws_ypixel;
            vibeos_term_set_size(term, &sz);
            return 0;
        case LINUX_KDGKBMODE:
        case LINUX_KDSKBMODE: {
            /* The console's keyboard: its characters in UTF-8, or none while a
             * graphic session reads the keys from /dev/input. The modes that
             * hand a program raw codes are what evdev is for. */
            const uint32_t now = vibeos_evdev_console() ? LINUX_K_UNICODE : LINUX_K_OFF;
            const vibeos_procstate_t *ps = ks_current() >= 0 ? ks_ps(ks_current()) : 0;

            if (term != vibeos_tty_console()) {
                return -VIBEOS_ENOTTY;
            }
            if (req == LINUX_KDGKBMODE) {
                return !linux_ioctl_arg(arg, sizeof(now), 1) ||
                       vibeos_uaccess_copy((void *)(uintptr_t)arg, &now, sizeof(now)) != 0 ? -VIBEOS_EFAULT : 0;
            }
            /* Whose terminal it is, or the superuser. */
            if (!ps || (ps->cred.euid != 0u && vibeos_term_of_session(ks_id(ks_current())->sid) != term)) {
                return -VIBEOS_EPERM;
            }
            if ((uint32_t)arg != LINUX_K_UNICODE && (uint32_t)arg != LINUX_K_OFF) {
                return -VIBEOS_EINVAL;
            }
            vibeos_evdev_console_set((uint32_t)arg == LINUX_K_UNICODE);
            return 0;
        }
        default:
            return 1;   /* not one of these */
    }
}

/* ioctl(). Four requests any descriptor answers - close-on-exec on and off,
 * non-blocking on and off, how much can be read now - then the terminal's on
 * the console, then whatever the file's type answers itself (the console's
 * process group). Everything else is ENOTTY, which is the truthful answer and
 * the one a C library uses to decide a stream is not a terminal and should be
 * block buffered. */
/* A display buffer as a descriptor and a descriptor as a buffer's handle: the two
 * requests of a card's that speak of this process's table (drm.c). */
static long linux_drm_prime(vibeos_file_t *card, int export, uint64_t arg) {
    linux_drm_prime_handle_t p;
    vibeos_file_t *f;
    uint32_t gen;
    long r = 0;

    if (!linux_ioctl_arg(arg, sizeof(p), 1) || vibeos_uaccess_copy(&p, (const void *)(uintptr_t)arg, sizeof(p)) != 0) {
        return -VIBEOS_EFAULT;
    }
    if (export) {
        if ((p.flags & ~(LINUX_DRM_CLOEXEC | LINUX_DRM_RDWR)) != 0u) {
            return -VIBEOS_EINVAL;
        }
        if (!(f = vibeos_drm_export(card, p.handle, p.flags, &r))) {
            return r;
        }
        gen = f->gen;
        r = linux_fd_install(f, (p.flags & LINUX_DRM_CLOEXEC) ? VIBEOS_FD_CLOEXEC : 0u, 0);
        p.fd = (int32_t)r;
        if (r < 0) {
            return r;
        }
        if (vibeos_uaccess_copy((void *)(uintptr_t)arg, &p, sizeof(p)) != 0) {
            /* Judged writable a moment ago and not now. Nobody was told the
             * number, so nobody could close it (#285). */
            (void)linux_fd_withdraw((uint64_t)r, f, gen);
            return -VIBEOS_EFAULT;
        }
        return 0;
    }
    if (!(f = linux_file_get((uint32_t)p.fd))) {
        return -VIBEOS_EBADF;
    }
    /* Told first, then named: a name nobody was told of would hold the buffer. */
    r = vibeos_drm_handle_of(f);
    if (r > 0) {
        p.handle = (uint32_t)r;
        r = vibeos_uaccess_copy((void *)(uintptr_t)arg, &p, sizeof(p)) != 0 ? -VIBEOS_EFAULT
                                                                            : vibeos_drm_import(card, f);
    }
    vibeos_file_put(f);
    return r;
}

static long linux_sys_ioctl(uint64_t fd, uint64_t req, uint64_t arg) {
    vibeos_procstate_t *ps = linux_cur_ps();
    vibeos_file_t *f;
    uint32_t r32 = (uint32_t)req;
    int32_t v = 0;
    long r;

    fd = LINUX_FD(fd);   /* it reaches the table directly below (#70) */
    f = linux_file_get(fd);

    if (!f) {
        return -VIBEOS_EBADF;
    }
    /* A console description its session's end revoked answers nothing but
     * EIO (H-045), the terminal's requests included - which this layer
     * serves itself, past the description's own ioctl. Close-on-exec and
     * non-blocking stay the descriptor's own business, as on Linux. */
    if (f->ops == &vibeos_fops_console && __atomic_load_n(&f->revoked, __ATOMIC_ACQUIRE) != 0u &&
        r32 != LINUX_FIOCLEX && r32 != LINUX_FIONCLEX && r32 != LINUX_FIONBIO) {
        vibeos_file_put(f);
        return -VIBEOS_EIO;
    }
    switch (r32) {
        case LINUX_FIOCLEX:
        case LINUX_FIONCLEX:
            r = -VIBEOS_EBADF;
            if (ps) {
                ks_lock(&ps->files_lock, __func__);
                if (vibeos_fdtable_get(&ps->files, fd)) {
                    uint32_t fl = vibeos_fdtable_flags(&ps->files, fd) & ~VIBEOS_FD_CLOEXEC;
                    r = vibeos_fdtable_set_flags(&ps->files, fd,
                            fl | (r32 == LINUX_FIOCLEX ? VIBEOS_FD_CLOEXEC : 0u)) == 0 ? 0 : -VIBEOS_EBADF;
                }
                ks_unlock(&ps->files_lock);
            }
            break;
        case LINUX_FIONBIO:
            if (!linux_ioctl_arg(arg, sizeof(v), 0) ||
                vibeos_uaccess_copy(&v, (const void *)(uintptr_t)arg, sizeof(v)) != 0) {
                r = -VIBEOS_EFAULT;
            } else {
                /* The description's flag, as F_SETFL sets it. */
                (void)vibeos_file_change_flags(f, VIBEOS_O_NONBLOCK, v ? VIBEOS_O_NONBLOCK : 0u);
                r = 0;
            }
            break;
        case LINUX_DRM_IOCTL_PRIME_HANDLE_TO_FD:
        case LINUX_DRM_IOCTL_PRIME_FD_TO_HANDLE:
            r = f->ops == &vibeos_fops_drm ? linux_drm_prime(f, r32 == LINUX_DRM_IOCTL_PRIME_HANDLE_TO_FD, arg)
                                           : -VIBEOS_ENOTTY;
            break;
        case LINUX_FIONREAD:
            if (f->ops == &vibeos_fops_console) {
                v = (int32_t)vibeos_tty_pending();
            } else if (f->ops == &vibeos_fops_ptmx) {
                v = (int32_t)vibeos_pty_master_pending(f);
            } else if (f->ops == &vibeos_fops_pts) {
                v = (int32_t)vibeos_term_pending(vibeos_pty_term(f));
            } else if (f->ops == &vibeos_fops_regular) {
                vibeos_file_stat_t st;
                vibeos_file_stat_clear(&st);
                (void)f->ops->stat(f, &st);
                v = st.size > f->pos ? (int32_t)(st.size - f->pos > 0x7fffffffull ? 0x7fffffffull
                                                                                 : st.size - f->pos) : 0;
            } else if (f->ops == &vibeos_fops_pipe && !f->pipe_write) {
                v = (int32_t)vibeos_pipe_pending(f->pipe);
            } else if (f->ops == &linux_fops_inotify) {
                v = (int32_t)linux_inotify_pending(f);
            } else if (f->ops->sockops) {
                v = (int32_t)linux_socket_nread(f);   /* the type's count (L5) */
            } else {
                r = -VIBEOS_ENOTTY;
                break;
            }
            r = !linux_ioctl_arg(arg, sizeof(v), 1) ||
                vibeos_uaccess_copy((void *)(uintptr_t)arg, &v, sizeof(v)) != 0 ? -VIBEOS_EFAULT : 0;
            break;
        case LINUX_GIO_CMAP:
        case LINUX_PIO_CMAP: {
            /* The screen's palette, of its console alone. It is everybody's who
             * reads the screen, so changing it is the superuser's: Linux also
             * lets the owner of the terminal, whose session it outlives. */
            vibeos_cred_t c;
            uint8_t map[48];

            r = -VIBEOS_ENOTTY;
            if (f->ops != &vibeos_fops_console) {
                break;
            }
            linux_cred(&c);
            if (r32 == LINUX_PIO_CMAP && c.euid != 0u) {
                r = -VIBEOS_EPERM;
            } else if (!linux_ioctl_arg(arg, sizeof(map), r32 == LINUX_GIO_CMAP) ||
                       (r32 == LINUX_PIO_CMAP &&
                        vibeos_uaccess_copy(map, (const void *)(uintptr_t)arg, sizeof(map)) != 0)) {
                r = -VIBEOS_EFAULT;
            } else if (r32 == LINUX_PIO_CMAP) {
                r = ks_console_palette(map, 0) == 0 ? 0 : -VIBEOS_ENOTTY;
            } else if (ks_console_palette(0, map) == 0) {
                r = vibeos_uaccess_copy((void *)(uintptr_t)arg, map, sizeof(map)) != 0 ? -VIBEOS_EFAULT : 0;
            }
            break;
        }
        case VIBEOS_IOCTL_GPTPEER: {
            vibeos_file_t *peer;

            if (f->ops != &vibeos_fops_ptmx) {
                r = -VIBEOS_ENOTTY;
                break;
            }
            peer = vibeos_pty_open_peer(f, (uint32_t)arg, &r);
            if (peer) {
                r = linux_fd_install(peer, (arg & VIBEOS_O_CLOEXEC) ? VIBEOS_FD_CLOEXEC : 0u, 0);
            }
            break;
        }
        case LINUX_FS_IOC_GETFLAGS:
        case LINUX_FS_IOC32_GETFLAGS:
        case LINUX_FS_IOC_SETFLAGS:
        case LINUX_FS_IOC32_SETFLAGS: {
            /* chattr and lsattr (E4-030). The flags are an int, whatever the
             * size in the request's number says; changing them is the
             * owner's, as chmod. */
            vibeos_fs_node_t node;
            uint32_t fl = 0;
            int set = r32 == LINUX_FS_IOC_SETFLAGS || r32 == LINUX_FS_IOC32_SETFLAGS;

            if (!f->mnt || vibeos_file_node(f, &node) != 0) {
                r = -VIBEOS_ENOTTY;
                break;
            }
            if (!linux_ioctl_arg(arg, sizeof(fl), !set)) {
                r = -VIBEOS_EFAULT;
                break;
            }
            if (set) {
                if (vibeos_uaccess_copy(&fl, (const void *)(uintptr_t)arg, sizeof(fl)) != 0) {
                    r = -VIBEOS_EFAULT;
                } else if (linux_may_own(&node) != 0) {
                    r = -VIBEOS_EPERM;
                } else {
                    r = vibeos_fs_setflags(f->mnt, &node, fl);
                }
                break;
            }
            r = vibeos_fs_getflags(f->mnt, &node, &fl);
            if (r == 0 && vibeos_uaccess_copy((void *)(uintptr_t)arg, &fl, sizeof(fl)) != 0) {
                r = -VIBEOS_EFAULT;
            }
            break;
        }
        case LINUX_RNDGETENTCNT:
            /* The random devices' (L2 step 7, LTP's ioctl07): the same number
             * /proc/sys/kernel/random/entropy_avail prints. */
            if (f->ops != &vibeos_fops_chrdev || (f->rdev != VIBEOS_DEV_RANDOM && f->rdev != VIBEOS_DEV_URANDOM)) {
                r = -VIBEOS_ENOTTY;
                break;
            }
            v = (int32_t)linux_entropy_avail();
            r = !linux_ioctl_arg(arg, sizeof(v), 1) ||
                vibeos_uaccess_copy((void *)(uintptr_t)arg, &v, sizeof(v)) != 0 ? -VIBEOS_EFAULT : 0;
            break;
        default:
            /* The master changes the terminal it serves from outside its
             * session, so job control does not apply to it. */
            r = f->ops == &vibeos_fops_console ? linux_tty_ioctl(vibeos_tty_console(), 1, r32, arg)
                : f->ops == &vibeos_fops_pts   ? linux_tty_ioctl(vibeos_pty_term(f), 1, r32, arg)
                : f->ops == &vibeos_fops_ptmx  ? linux_tty_ioctl(vibeos_pty_term(f), 0, r32, arg)
                : f->ops->sockops              ? linux_socket_ioctl(r32, arg)
                                               : 1;
            if (r == 1 && f->ops->ioctl) {
                /* A request built with _IOR, _IOW or _IOWR says in its own
                 * number which way its argument goes and how large it is, and
                 * the argument is judged here before the file type sees it.
                 * A type's ioctl was handed the raw pointer, and a driver that
                 * copied through it wrote wherever it pointed - kernel memory
                 * included: vibeos_uaccess_copy survives a fault and asks no
                 * permission (M-082; external PR #165's DRM driver). Pointers
                 * inside the argument's structure are still the type's to
                 * judge. */
                const uint32_t dir = r32 >> 30, size = (r32 >> 16) & 0x3FFFu;
                /* TIOCPKT is older than that numbering, and takes an int. */
                const int pkt_bad = r32 == VIBEOS_IOCTL_PKT && !linux_ioctl_arg(arg, sizeof(v), 0);

                if (pkt_bad) {
                    r = -VIBEOS_EFAULT;
                } else if (dir != 0u && size != 0u && r32 != VIBEOS_IOCTL_EVIOCGRAB && r32 != VIBEOS_IOCTL_EVIOCREVOKE &&
                    !linux_ioctl_arg(arg, size, (dir & 2u) != 0u)) {
                    r = -VIBEOS_EFAULT;
                } else {
                    r = f->ops->ioctl(f, r32, arg);   /* Linux's cmd is an unsigned int; musl passes it as an int */
                }
            } else if (r == 1) {
                r = -VIBEOS_ENOTTY;
            }
            break;
    }
    vibeos_file_put(f);
    return r;
}

/* ---- paths ----------------------------------------------------------------------------- */

/* unlinkat(dirfd, path, flags) and unlink(path). A directory is EISDIR, as
 * Linux answers unlink on one; AT_REMOVEDIR asks for rmdir (names.c). */
static long linux_sys_unlinkat_once(uint64_t dirfd, uint64_t path_uptr, uint64_t flags) {
    vibeos_path_t w;
    long r;

    if (flags & ~(uint64_t)LINUX_AT_REMOVEDIR) {
        return -VIBEOS_EINVAL;
    }
    if (flags & LINUX_AT_REMOVEDIR) {
        return linux_rmdir_at(dirfd, path_uptr);
    }
    /* The name itself goes, so a symbolic link is removed and not followed. */
    r = linux_walk_at(dirfd, path_uptr, VIBEOS_PATH_NOFOLLOW, &w);
    if (r != 0) {
        return r;
    }
    if (w.node.is_dir) {
        return -VIBEOS_EISDIR;
    }
    if ((r = linux_may_remove(&w)) != 0) {
        return r;
    }
    /* The filesystem's reason as it gave it; -1 is a driver that has none. */
    r = vibeos_fs_unlink_at(w.mnt, w.tail, &w.guard);
    return r == -1 ? -VIBEOS_EIO : r;
}

static long linux_sys_unlinkat(uint64_t dirfd, uint64_t path_uptr, uint64_t flags) {
    long r;

    LINUX_WALK_AGAIN(r, linux_sys_unlinkat_once(dirfd, path_uptr, flags));
    return r;
}

static long linux_sys_unlink(uint64_t path_uptr) {
    return linux_sys_unlinkat((uint64_t)(uint32_t)LINUX_AT_FDCWD, path_uptr, 0);
}

/* mkdirat(dirfd, path, mode) and mkdir(path, mode). The filesystem makes the
 * directory and is then told the mode, less the umask: a filesystem with
 * nowhere to keep one (FAT, beyond its read-only bit) says so and the directory
 * stands as it made it, which is what mounting such a volume on Linux gives. */
static long linux_sys_mkdirat_once(uint64_t dirfd, uint64_t path_uptr, uint64_t mode) {
    vibeos_path_t w;
    vibeos_fs_attr_t as;
    long r;

    /* Not followed: a dangling symbolic link at the name is EEXIST, as on
     * Linux, rather than a directory made where it points. */
    r = linux_walk_at(dirfd, path_uptr, VIBEOS_PATH_CREATE | VIBEOS_PATH_NOFOLLOW, &w);
    if (r != 0) {
        return r;
    }
    if (w.exists) {
        return -VIBEOS_EEXIST;
    }
    if ((r = linux_may_add(&w)) != 0) {
        return r;
    }
    /* Made with its mode and owner, in one step (M-263): they were set after,
     * by name, and whoever may write in the directory above could put another
     * file at the name in between and be given it. */
    linux_made_as((uint32_t)mode & 01777u & ~linux_umask(), &as);
    r = vibeos_fs_mkdir_at(w.mnt, w.tail, &as, &w.guard);
    if (r < -1) {
        return r;   /* the filesystem said why (#282) */
    }
    if (r != 0) {
        return vibeos_fs_writable(w.mnt) ? -VIBEOS_EIO : -VIBEOS_EROFS;
    }
    return 0;
}

static long linux_sys_mkdirat(uint64_t dirfd, uint64_t path_uptr, uint64_t mode) {
    long r;

    LINUX_WALK_AGAIN(r, linux_sys_mkdirat_once(dirfd, path_uptr, mode));
    return r;
}

static long linux_sys_mkdir(uint64_t path_uptr, uint64_t mode) {
    return linux_sys_mkdirat((uint64_t)(uint32_t)LINUX_AT_FDCWD, path_uptr, mode);
}

/* chdir(path) and fchdir(fd): the working directory, which relative paths start
 * from. It must be a directory that exists now; it is kept as a path, so a
 * directory removed later leaves a working directory that names nothing, and the
 * next relative lookup says ENOENT - as on Linux. */
static long linux_set_cwd(const vibeos_path_t *w) {
    vibeos_procstate_t *ps = linux_cur_ps();
    const char *abs = w->path;
    uint32_t i;

    if (!ps) {
        return -VIBEOS_EINVAL;
    }
    if (!w->node.is_dir) {
        return -VIBEOS_ENOTDIR;
    }
    if (linux_may(&w->node, VIBEOS_MAY_EXEC) != 0) {
        return -VIBEOS_EACCES;   /* a directory one may not search is not one to work in */
    }
    ks_lock(&ps->files_lock, __func__);
    for (i = 0; i + 1u < VIBEOS_PATH_MAX && abs[i]; i++) {
        ps->cwd[i] = abs[i];
    }
    ps->cwd[i] = 0;
    /* Only where a number stays with its directory: a FAT one is the slot of
     * its entry, which a rename changes under a process still inside it. */
    ps->cwd_mnt = w->mnt;
    ps->cwd_node = i > 1u && vibeos_fs_ids_stay(w->mnt) ? w->node.id : 0u;
    ps->cwd_gen = w->node.gen;
    ks_unlock(&ps->files_lock);
    return 0;
}

static long linux_sys_chdir(uint64_t path_uptr) {
    vibeos_path_t w;
    long r = linux_walk_at((uint64_t)(uint32_t)LINUX_AT_FDCWD, path_uptr, 0u, &w);

    return r != 0 ? r : linux_set_cwd(&w);
}

static long linux_sys_fchdir(uint64_t fd) {
    vibeos_file_t *f = linux_file_get(fd);
    char path[VIBEOS_FILE_PATH];
    vibeos_path_t w;
    long r;

    if (!f) {
        return -VIBEOS_EBADF;
    }
    if (f->ops != &vibeos_fops_dir) {
        vibeos_file_put(f);
        return -VIBEOS_ENOTDIR;
    }
    /* Walked again from its path: the directory may have gone since it was
     * opened, and a working directory is only set to one that exists - and
     * is this descriptor's, not another put at its name (#181). */
    if (vibeos_file_dir_path(f, path) != 0) {
        vibeos_file_put(f);
        return -VIBEOS_ENOENT;
    }
    r = vibeos_path_walk("/", "/", path, 0u, &w);
    vibeos_file_put(f);
    return r != 0 ? r : linux_set_cwd(&w);
}

/* getcwd(): the working directory, and ERANGE when it does not fit - which is
 * how a C library learns to try a bigger buffer. Linux returns the length with
 * its terminator. */
static long linux_sys_getcwd(uint64_t ubuf, uint64_t size) {
    vibeos_procstate_t *ps = linux_cur_ps();
    char cwd[VIBEOS_PATH_MAX];
    uint64_t n = 0;
    long r;

    if (!ps) {
        return -VIBEOS_EINVAL;
    }
    if ((r = linux_cwd(ps, cwd)) != 0) {
        return r;   /* ENOENT, as Linux says of one that was removed */
    }
    while (cwd[n]) {
        n++;
    }
    if (size < n + 1u) {
        return -VIBEOS_ERANGE;
    }
    if (!linux_user_ok(ubuf, n + 1u, 1)) {
        return -VIBEOS_EFAULT;
    }
    /* Fault-safe copy out: a sibling munmap between the check and the write
     * would fault in ring 0 (uaccess follow-up to 6a94a32). */
    if (vibeos_uaccess_copy((void *)(uintptr_t)ubuf, cwd, n + 1u) != 0) {
        return -VIBEOS_EFAULT;
    }
    return (long)(n + 1u);
}

/* readlinkat(): a symbolic link's contents, from a filesystem that has them
 * (L1). The one a program uses to find itself, /proc/self/exe, is /proc's
 * since L2 step 6; until then it was answered here from its spelling, there
 * being no /proc to hold it. Anything else is not a link, which is what EINVAL
 * means. */
static long linux_sys_readlinkat_once(uint64_t dirfd, uint64_t path_uptr, uint64_t ubuf,
                                 uint64_t bufsz) {
    char raw[VIBEOS_PATH_MAX];
    vibeos_path_t w;
    uint64_t n;
    long r, t;

    /* Walked without following the last component: the link is the
     * question. */
    r = linux_walk_at(dirfd, path_uptr, VIBEOS_PATH_NOFOLLOW, &w);
    if (r != 0) {
        return r;
    }
    if ((w.node.mode & VIBEOS_S_IFMT) != VIBEOS_S_IFLNK) {
        return -VIBEOS_EINVAL;
    }
    if ((int64_t)bufsz <= 0) {
        return -VIBEOS_EINVAL;   /* as Linux answers a buffer of no size */
    }
    t = vibeos_fs_readlink_at(w.mnt, *w.tail ? w.tail : "/", raw, sizeof(raw),
                              w.guard.has_dir ? &w.guard : 0);
    if (t < 0) {
        return t;
    }
    n = (uint64_t)t < bufsz ? (uint64_t)t : bufsz;
    if (!linux_user_ok(ubuf, n, 1)) {
        return -VIBEOS_EFAULT;
    }
    if (vibeos_uaccess_copy((void *)(uintptr_t)ubuf, raw, n) != 0) {
        return -VIBEOS_EFAULT;
    }
    return (long)n;   /* not terminated, as Linux does not terminate it */
}

static long linux_sys_readlinkat(uint64_t dirfd, uint64_t path_uptr, uint64_t ubuf,
                                 uint64_t bufsz) {
    long r;

    LINUX_WALK_AGAIN(r, linux_sys_readlinkat_once(dirfd, path_uptr, ubuf, bufsz));
    return r;
}

static long linux_sys_readlink(uint64_t path_uptr, uint64_t ubuf, uint64_t bufsz) {
    return linux_sys_readlinkat((uint64_t)(uint32_t)LINUX_AT_FDCWD, path_uptr, ubuf, bufsz);
}

/* ---- what fork, exec and exit do to a table ------------------------------------------------ */

/* A new process inherits another's descriptors: a copy of the table, every
 * description in it one reference fuller. fork and exec copy; a thread shares, so
 * clone does neither. Under the source's lock, because a sibling of the forking
 * thread may be opening or closing in the same table. The destination is new and
 * nobody else can see it yet. 0, or -ENOMEM with the destination empty. */
int linux_fds_copy(vibeos_procstate_t *dst, vibeos_procstate_t *src) {
    int r;

    if (!dst || !src) {
        return -VIBEOS_EINVAL;
    }
    ks_lock(&src->files_lock, __func__);
    r = vibeos_fdtable_copy(&dst->files, &src->files);
    ks_unlock(&src->files_lock);
    return r == 0 ? 0 : -VIBEOS_ENOMEM;
}

/* A thread has finished with its process's table: exit, or exec moving to a
 * copy. The last one to leave closes everything, and returns 1 so exit knows the
 * process's sockets go too.
 *
 * Exiting closes everything, and for a pipe that is not tidiness: the reader at
 * the other end is waiting for its writers to reach zero, and a program that
 * produced its output and exited without closing is the normal case. Leaving
 * the count high is how ls | wc -l prints nothing and hangs. */
int linux_files_leave(vibeos_procstate_t *ps) {
    uint32_t n;

    if (!ps) {
        return 0;
    }
    /* Never below zero. A thread that leaves without having been counted -
     * a clone that forgot the increment - would otherwise take the count to
     * zero early, close the table under the threads still using it, and then
     * wrap it so that nobody ever closes it again. The early close is visible
     * once, in whichever thread happens to be first; the wrap is not visible
     * at all. So the underflow is counted and gated instead: the mechanism
     * rather than one lucky symptom. */
    for (;;) {
        n = __atomic_load_n(&ps->files_users, __ATOMIC_ACQUIRE);
        if (n == 0u) {
            vibeos_task_stats()->files_double_leave++;
            return 0;
        }
        if (__atomic_compare_exchange_n(&ps->files_users, &n, n - 1u, 0,
                                        __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
            break;
        }
    }
    if (n != 1u) {
        return 0;
    }
    /* Nobody else uses this table now - the count was the last thing that said
     * somebody might - so no lock. */
    vibeos_fdtable_destroy(&ps->files);
    return 1;
}

/* ---- the syscalls this file implements ---------------------------------------
 *
 *   sendfile  every caller has to cope with it failing, and does: a read-and-write
 *             loop is the documented fallback. Refusing is therefore free, while
 *             serving it would mean a second copy of the file and console paths
 *             purely to move bytes between kernel buffers.
 *   pipe      is pipe2 with no flags.
 *   ioctl     the row keeps the console's two pointer descriptors, so a bad
 *             pointer is refused before the type is asked. */

#define LINUX_FS_SYSCALLS(X) \
    X(0,   read,        READ,        PTRS(OUT_BUF(1, 2)), linux_sys_read(ARG(0), ARG(1), ARG(2))) \
    X(1,   write,       WRITE,       PTRS(IN_BUF(1, 2)), linux_sys_write(ARG(0), ARG(1), ARG(2))) \
    X(2,   open,        OPEN,        NOPTR, linux_sys_open(ARG(0), ARG(1), ARG(2))) \
    X(3,   close,       CLOSE,       NOPTR, linux_sys_close(ARG(0))) \
    X(4,   stat,        STAT,        PTRS(OUT(1, sizeof(linux_stat_t))), linux_sys_stat(ARG(0), ARG(1))) \
    X(5,   fstat,       FSTAT,       PTRS(OUT(1, sizeof(linux_stat_t))), linux_sys_fstat(ARG(0), ARG(1))) \
    X(6,   lstat,       LSTAT,       PTRS(OUT(1, sizeof(linux_stat_t))), linux_sys_lstat(ARG(0), ARG(1))) \
    X(8,   lseek,       LSEEK,       NOPTR, linux_sys_lseek(ARG(0), ARG(1), ARG(2))) \
    X(16,  ioctl,       IOCTL,       PTRS(OUT_IF(1, VIBEOS_IOCTL_GET_PGRP, 2, sizeof(uint32_t)), IN_IF(1, VIBEOS_IOCTL_SET_PGRP, 2, sizeof(uint32_t)), OUT_IF(1, VIBEOS_IOCTL_GSID, 2, sizeof(uint32_t))), linux_sys_ioctl(ARG(0), ARG(1), ARG(2))) \
    X(19,  readv,       READV,       PTRS(IN_VEC(1, 2, sizeof(linux_iovec_t), 1024)), linux_sys_readv(ARG(0), ARG(1), ARG(2))) \
    X(20,  writev,      WRITEV,      PTRS(IN_VEC(1, 2, sizeof(linux_iovec_t), 1024)), linux_sys_writev(ARG(0), ARG(1), ARG(2))) \
    X(22,  pipe,        PIPE,        PTRS(OUT(0, 8)), linux_sys_pipe2(ARG(0), 0)) \
    X(32,  dup,         DUP,         NOPTR, linux_sys_dup(ARG(0))) \
    X(33,  dup2,        DUP2,        NOPTR, linux_sys_dup2(ARG(0), ARG(1))) \
    X(17,  pread64,     PREAD,       PTRS(OUT_BUF(1, 2)), linux_sys_pread64(ARG(0), ARG(1), ARG(2), ARG(3))) \
    X(18,  pwrite64,    PWRITE,      PTRS(IN_BUF(1, 2)), linux_sys_pwrite64(ARG(0), ARG(1), ARG(2), ARG(3))) \
    X(40,  sendfile,    SENDFILE,    PTRS(OUT_OPT(2, 8)), linux_sys_sendfile(ARG(0), ARG(1), ARG(2), ARG(3))) \
    X(73,  flock,       FLOCK,       NOPTR, linux_sys_flock(ARG(0), ARG(1))) \
    X(78,  getdents,    GETDENTS_OLD, PTRS(OUT_BUF(1, 2)), linux_getdents(ARG(0), ARG(1), ARG(2), 1)) \
    X(74,  fsync,       FSYNC,       NOPTR, linux_sys_fsync(ARG(0))) \
    X(75,  fdatasync,   FDATASYNC,   NOPTR, linux_sys_fsync(ARG(0))) \
    X(76,  truncate,    TRUNCATE,    NOPTR, linux_sys_truncate(ARG(0), ARG(1))) \
    X(77,  ftruncate,   FTRUNCATE,   NOPTR, linux_sys_ftruncate(ARG(0), ARG(1))) \
    X(85,  creat,       CREAT,       NOPTR, linux_sys_creat(ARG(0), ARG(1))) \
    X(95,  umask,       UMASK,       NOPTR, linux_sys_umask(ARG(0))) \
    X(162, sync,        SYNC,        NOPTR, linux_sys_sync()) \
    X(165, mount,       MOUNT,       NOPTR, linux_sys_mount(ARG(0), ARG(1), ARG(2), ARG(3), ARG(4))) \
    X(166, umount2,     UMOUNT2,     NOPTR, linux_sys_umount2(ARG(0), ARG(1))) \
    X(187, readahead,   READAHEAD,   NOPTR, linux_sys_readahead(ARG(0))) \
    X(221, fadvise64,   FADVISE,     NOPTR, linux_sys_fadvise64(ARG(0), ARG(1), ARG(2), ARG(3))) \
    X(72,  fcntl,       FCNTL,       NOPTR, linux_sys_fcntl(ARG(0), ARG(1), ARG(2))) \
    X(79,  getcwd,      GETCWD,      NOPTR, linux_sys_getcwd(ARG(0), ARG(1))) \
    X(80,  chdir,       CHDIR,       NOPTR, linux_sys_chdir(ARG(0))) \
    X(81,  fchdir,      FCHDIR,      NOPTR, linux_sys_fchdir(ARG(0))) \
    X(83,  mkdir,       MKDIR,       NOPTR, linux_sys_mkdir(ARG(0), ARG(1))) \
    X(89,  readlink,    READLINK,    NOPTR, linux_sys_readlink(ARG(0), ARG(1), ARG(2))) \
    X(87,  unlink,      UNLINK,      NOPTR, linux_sys_unlink(ARG(0))) \
    X(217, getdents64,  GETDENTS,    PTRS(OUT_BUF(1, 2)), linux_getdents(ARG(0), ARG(1), ARG(2), 0)) \
    X(257, openat,      OPEN_AT,     NOPTR, linux_sys_openat(ARG(0), ARG(1), ARG(2), ARG(3))) \
    X(258, mkdirat,     MKDIR_AT,    NOPTR, linux_sys_mkdirat(ARG(0), ARG(1), ARG(2))) \
    X(262, newfstatat,  STAT_AT,     PTRS(OUT(2, sizeof(linux_stat_t))), linux_sys_newfstatat(ARG(0), ARG(1), ARG(2), ARG(3))) \
    X(263, unlinkat,    UNLINK_AT,   NOPTR, linux_sys_unlinkat(ARG(0), ARG(1), ARG(2))) \
    X(267, readlinkat,  READLINK_AT, NOPTR, linux_sys_readlinkat(ARG(0), ARG(1), ARG(2), ARG(3))) \
    X(277, sync_file_range, SYNC_RANGE, NOPTR, linux_sys_sync_file_range(ARG(0), ARG(1), ARG(2), ARG(3))) \
    X(285, fallocate,   FALLOCATE,   NOPTR, linux_sys_fallocate(ARG(0), ARG(1), ARG(2), ARG(3))) \
    X(292, dup3,        DUP3,        NOPTR, linux_sys_dup3(ARG(0), ARG(1), ARG(2))) \
    X(293, pipe2,       PIPE2,       PTRS(OUT(0, 8)), linux_sys_pipe2(ARG(0), ARG(1))) \
    X(295, preadv,      PREADV,      PTRS(IN_VEC(1, 2, sizeof(linux_iovec_t), 1024)), linux_rw_vec_at(ARG(0), ARG(1), ARG(2), ARG(3), 0)) \
    X(296, pwritev,     PWRITEV,     PTRS(IN_VEC(1, 2, sizeof(linux_iovec_t), 1024)), linux_rw_vec_at(ARG(0), ARG(1), ARG(2), ARG(3), 1)) \
    X(306, syncfs,      SYNCFS,      NOPTR, linux_sys_syncfs(ARG(0))) \
    X(319, memfd_create, MEMFD_CREATE, NOPTR, linux_sys_memfd_create(ARG(0), ARG(1))) \
    X(326, copy_file_range, COPY_RANGE, PTRS(OUT_OPT(1, 8), OUT_OPT(3, 8)), linux_sys_copy_file_range(ARG(0), ARG(1), ARG(2), ARG(3), ARG(4), ARG(5))) \
    X(327, preadv2,     PREADV2,     PTRS(IN_VEC(1, 2, sizeof(linux_iovec_t), 1024)), linux_sys_preadv2(ARG(0), ARG(1), ARG(2), ARG(3), ARG(5))) \
    X(328, pwritev2,    PWRITEV2,    PTRS(IN_VEC(1, 2, sizeof(linux_iovec_t), 1024)), linux_sys_pwritev2(ARG(0), ARG(1), ARG(2), ARG(3), ARG(5))) \
    X(436, close_range, CLOSE_RANGE, NOPTR, linux_sys_close_range(ARG(0), ARG(1), ARG(2)))

LINUX_DEFINE_SYSCALLS(fs, LINUX_FS_SYSCALLS)
