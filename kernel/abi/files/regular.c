/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Regular files and directories, as files (docs/abi/ A3).
 *
 * Moved from the Linux handlers' `fd >= 3` branches. What changed in moving is
 * where the state lives: the offset, the directory cursor and the unwritten bytes
 * belong to the description, so two descriptors a dup made share them, as every
 * program expects.
 *
 * Since A4 a description knows which mount it is on and its absolute path, and
 * is opened through vibeos/path.h's walk: before, every one of them was on the
 * boot volume, whatever the path said, because nothing consulted the mount
 * table. */

#include <stddef.h>

#include "files_internal.h"
#include "vibeos/procfs.h"
static void (*g_on_write_back)(void);

void vibeos_files_on_write_back(void (*fn)(void)) {
    g_on_write_back = fn;
}

/* The path inside the file's mount. A mount point itself leaves nothing, and
 * drivers spell their own root "/". Copied into `buf` (VIBEOS_FILE_PATH):
 * see vibeos_file_path_copy. */
static const char *tail_of(const vibeos_file_t *f, char *buf) {
    const char *t = buf + f->tail;

    (void)vibeos_file_path_copy(f, buf);
    return *t ? t : "/";
}

/* What happened to this file, for whoever listens (vibeos_fs_notify). */
static void file_notify(const vibeos_file_t *f, uint32_t event) {
    if (f->mnt && vibeos_fs_notify_active()) {
        char path[VIBEOS_FILE_PATH];

        vibeos_fs_notify(f->mnt, tail_of(f, path), f->node, event, 0, f->isdir);
    }
}

static vibeos_fs_node_t node_of(const vibeos_file_t *f) {
    vibeos_fs_node_t n = {0};   /* every field: a field added later must not hold stack garbage (E4-012) */

    n.id = f->node;
    n.gen = f->node_gen;
    n.size = f->size;
    n.is_dir = f->isdir;
    return n;
}

/* Through a kernel buffer, then vibeos_uaccess_copy (M-051). The filesystem used
 * to copy straight into the user's buffer: the dispatcher checks the range before
 * the handler runs, and a sibling thread's munmap between that check and the
 * driver's memcpy faulted in ring 0, outside the one instruction that can recover
 * - a panic any threaded program could cause. The same shape M-040 closed in write().
 *
 * A page, not a small stack buffer: the FAT reader walks the cluster chain from
 * the start on every call, so small chunks make a large read quadratic, and a
 * kernel stack is 16 KiB (VIBEOS_HW_KSTACK_PAGES). Measured with -fstack-usage
 * on 2026-11-26 (M-142): this function's frame is 704 bytes, and the largest
 * a filesystem below it adds is ext2_map_indirect's 4192 - about 7 KiB for the
 * whole read. If no page is free the read still works,
 * 512 bytes at a time. */
static long regular_pread(vibeos_file_t *f, uint64_t buf, uint64_t len, uint64_t off) {
    vibeos_fs_node_t node = node_of(f);
    uint8_t small[512];
    uint8_t *bounce;
    uint32_t chunk;
    uint64_t done = 0;
    long n = 0;

    if ((f->flags & VIBEOS_O_ACCMODE) == VIBEOS_O_WRONLY) {
        return -VIBEOS_EBADF;
    }
    if (len == 0u) {
        return 0;
    }
    /* What fits on the stack takes no page: most reads and writes a program
     * makes are a line or a header, and a page is cleared before it is given. */
    bounce = len > sizeof(small) ? (uint8_t *)ks_page_alloc() : 0;
    chunk = bounce ? 4096u : (uint32_t)sizeof(small);
    if (!bounce) {
        bounce = small;
    }
    while (done < len) {
        uint64_t want = len - done;
        long got;

        if (want > chunk) {
            want = chunk;
        }
        got = vibeos_fs_read_at(f->mnt, &node, off + done, bounce, (uint32_t)want);
        if (got <= 0) {
            n = (done > 0u) ? 0 : got;   /* an error only if nothing was read */
            break;
        }
        if (vibeos_uaccess_copy((void *)(uintptr_t)(buf + done), bounce, (uint64_t)got) != 0) {
            n = (done > 0u) ? 0 : -VIBEOS_EFAULT;
            break;
        }
        done += (uint64_t)got;
        if ((uint64_t)got < want) {
            break;   /* end of file */
        }
        ks_breathe();
    }
    if (bounce != small) {
        ks_page_free(bounce, "read() bounce buffer");
    }
    return done > 0u ? (long)done : n;
}

/* The offset is the description's, and every descriptor naming it shares it -
 * a dup, a fork, every thread of a process. Two reads through it at once each
 * read at the same offset and each moved it on: the same bytes twice and an
 * advance lost (external review, 2026-10-07). A call that uses the offset
 * takes it in turn, as Linux's f_pos_lock makes them. Not a spinlock: the call
 * holding it does I/O, so a waiter gives up its core and looks again. */
static void pos_take(vibeos_file_t *f) {
    for (;;) {
        uint32_t zero = 0;

        if (__atomic_compare_exchange_n(&f->pos_busy, &zero, 1u, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
            return;
        }
        ks_wait_tick();
    }
}

static void pos_give(vibeos_file_t *f) {
    __atomic_store_n(&f->pos_busy, 0u, __ATOMIC_RELEASE);
}

/* The same turn for a personality that moves the offset itself: getdents
 * walks a directory by it (#24). */
void vibeos_file_pos_take(vibeos_file_t *f) {
    pos_take(f);
}

void vibeos_file_pos_give(vibeos_file_t *f) {
    pos_give(f);
}

/* A /proc file is made when it is read, so two reads of one file could see two
 * different texts, and the offset of the first means nothing in the second: a
 * /proc/loadavg that gained a digit between them answered the second read with
 * its last newline, and awk counted a line that does not exist (M-145). As
 * Linux's seq_file does, the description keeps what it was given. A read from
 * the start makes it again, which is how a monitor rereads a file. Past a page
 * the text is live: a process's maps can be longer than anything worth holding.
 * 1 if this answered the read, into *out; the caller holds pos_busy. */
static int generated_read(vibeos_file_t *f, uint64_t buf, uint64_t len, long *out) {
    uint64_t off = f->pos, take;

    if (!f->mnt || f->mnt->ops != vibeos_procfs_ops() || len == 0u ||
        (f->flags & VIBEOS_O_ACCMODE) == VIBEOS_O_WRONLY) {
        return 0;
    }
    if (off == 0u || !f->gen_text) {
        vibeos_fs_node_t node = node_of(f);
        long got;

        if (!f->gen_text) {
            f->gen_text = ks_page_alloc();
            if (!f->gen_text) {
                return 0;   /* no page: still a read, as it was before */
            }
        }
        f->gen_len = 0;
        got = vibeos_fs_read_at(f->mnt, &node, 0, f->gen_text, 4096u);
        if (got < 0) {
            *out = got;
            return 1;
        }
        f->gen_len = (uint32_t)got;
    }
    if (off >= f->gen_len) {
        if (f->gen_len == 4096u) {
            return 0;       /* past what is held */
        }
        *out = 0;
        return 1;
    }
    take = f->gen_len - off;
    if (take > len) {
        take = len;
    }
    if (vibeos_uaccess_copy((void *)(uintptr_t)buf, (const uint8_t *)f->gen_text + off, take) != 0) {
        *out = -VIBEOS_EFAULT;
        return 1;
    }
    *out = (long)take;
    return 1;
}

static long regular_read(vibeos_file_t *f, uint64_t buf, uint64_t len) {
    long n;

    pos_take(f);
    if (!generated_read(f, buf, len, &n)) {
        n = regular_pread(f, buf, len, f->pos);
    }
    if (n > 0) {
        f->pos += (uint64_t)n;
    }
    pos_give(f);
    if (n > 0) {
        file_notify(f, VIBEOS_FSN_ACCESS);
    }
    return n;
}

/* The file's size as the filesystem has it now: another description, or
 * another process, may have written since this one was opened. */
static uint64_t regular_size(vibeos_file_t *f) {
    vibeos_fs_node_t node, held = node_of(f);
    int r = vibeos_fs_getattr(f->mnt, &held, &node);

    /* Asked of the file, and of its name only where the filesystem cannot be
     * asked otherwise - and then only if the name still reaches this file:
     * a description moved further than its path can follow reported the
     * size of whatever was put at the old name (issue #182). */
    if (r == -VIBEOS_ENOSYS) {
        char path[VIBEOS_FILE_PATH];

        r = vibeos_fs_lookup(f->mnt, tail_of(f, path), &node);
        if (r == 0 && f->node != 0u && node.id != f->node) {
            r = -VIBEOS_ENOENT;
        }
    }
    if (r == 0) {
        f->size = node.size;
    }
    return f->size;
}

/* Write at an offset, straight to the node (L1). Through a kernel page for the
 * reason reads go through one: the filesystem must not touch user memory that
 * a sibling thread can unmap under it. */
static long regular_pwrite_direct(vibeos_file_t *f, uint64_t buf, uint64_t len, uint64_t off) {
    vibeos_fs_node_t node = node_of(f);
    uint8_t small[512];
    uint8_t *bounce;
    uint32_t chunk;
    uint64_t done = 0;
    long n = 0;

    if (len == 0u) {
        return 0;
    }
    /* RLIMIT_FSIZE (L2 step 4): a write that would make the file larger than
     * the writer's limit is cut at it; one that starts at or past it writes
     * nothing, and the writer gets SIGXFSZ - which kills by default - and
     * EFBIG if it survives. One place, because every write to a regular file
     * comes through here. */
    {
        const vibeos_procstate_t *ps = ks_current() >= 0 ? ks_ps(ks_current()) : 0;
        uint64_t lim = ps ? ps->rlim_cur[VIBEOS_RLIM_FSIZE] : VIBEOS_RLIM_INFINITY;

        if (lim != VIBEOS_RLIM_INFINITY) {
            if (off >= lim) {
                (void)ks_signal_raise(ks_current(), VIBEOS_SIGXFSZ);
                return -VIBEOS_EFBIG;
            }
            if (len > lim - off) {
                len = lim - off;
            }
        }
    }
    if (!f->dirty) {
        /* The volume is about to change, so a staged image may no longer match
         * the file it came from. */
        if (g_on_write_back) {
            g_on_write_back();
        }
        f->dirty = 1;
    }
    bounce = len > sizeof(small) ? (uint8_t *)ks_page_alloc() : 0;
    chunk = bounce ? 4096u : (uint32_t)sizeof(small);
    if (!bounce) {
        bounce = small;
    }
    while (done < len) {
        uint64_t want = len - done;
        long put;

        if (want > chunk) {
            want = chunk;
        }
        if (vibeos_uaccess_copy(bounce, (const void *)(uintptr_t)(buf + done), want) != 0) {
            n = -VIBEOS_EFAULT;
            break;
        }
        put = vibeos_fs_write_at(f->mnt, &node, off + done, bounce, (uint32_t)want);
        if (put <= 0) {
            n = put < 0 ? put : -VIBEOS_ENOSPC;
            break;
        }
        done += (uint64_t)put;
        if ((uint64_t)put < want) {
            break;   /* the filesystem is full: a short write, as Linux reports it */
        }
        ks_breathe();
    }
    if (bounce != small) {
        ks_page_free(bounce, "write() bounce buffer");
    }
    if (off + done > f->size) {
        f->size = off + done;
    }
    return done > 0u ? (long)done : n;
}

/* A write takes its file in turn - the file, not the description: two open()s
 * of one file are two descriptions and two pos locks, and two O_APPEND writes
 * through them each read the same end and wrote at it, the later over the
 * earlier (#23). Linux holds the inode's lock across the write. Here a file is
 * (mount, node), striped over a few words rather than one per file; two files
 * that share a stripe only take turns. Waited on as pos_take waits, since the
 * holder does I/O. */
#define FILE_WRITE_STRIPES 32u
static volatile uint32_t g_file_write_busy[FILE_WRITE_STRIPES];

static volatile uint32_t *file_write_stripe(const vibeos_file_t *f) {
    uint64_t h = (uint64_t)(uintptr_t)f->mnt * 0x9E3779B97F4A7C15ull ^ f->node * 0xC2B2AE3D27D4EB4Full;
    return &g_file_write_busy[(h >> 32) % FILE_WRITE_STRIPES];
}

static void file_write_take(const vibeos_file_t *f) {
    volatile uint32_t *w = file_write_stripe(f);

    for (;;) {
        uint32_t zero = 0;

        if (__atomic_compare_exchange_n(w, &zero, 1u, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
            return;
        }
        ks_wait_tick();
    }
}

static void file_write_give(const vibeos_file_t *f) {
    __atomic_store_n(file_write_stripe(f), 0u, __ATOMIC_RELEASE);
}

static long regular_pwrite(vibeos_file_t *f, uint64_t buf, uint64_t len, uint64_t off) {
    if ((f->flags & VIBEOS_O_ACCMODE) == VIBEOS_O_RDONLY) {
        return -VIBEOS_EBADF;
    }
    /* Under O_APPEND Linux writes at the end and ignores the offset - a
     * documented bug kept for compatibility, which LTP's pwrite04 asks for and
     * L1's list never ran (docs/abi/ L4 step 1 found it). */
    long w;

    file_write_take(f);   /* the end read and written at as one (#23) */
    if (__atomic_load_n(&f->flags, __ATOMIC_ACQUIRE) & VIBEOS_O_APPEND) {
        off = regular_size(f);
    }
    w = regular_pwrite_direct(f, buf, len, off);
    file_write_give(f);
    if (w > 0) {
        file_notify(f, VIBEOS_FSN_MODIFY);
    }
    return w;
}

static long regular_pwrite_end(vibeos_file_t *f, uint64_t buf, uint64_t len, uint64_t *at) {
    long w;

    if ((f->flags & VIBEOS_O_ACCMODE) == VIBEOS_O_RDONLY) {
        return -VIBEOS_EBADF;
    }
    file_write_take(f);   /* as O_APPEND's: two appenders take turns (M-287) */
    *at = regular_size(f);
    w = regular_pwrite_direct(f, buf, len, *at);
    file_write_give(f);
    if (w > 0) {
        file_notify(f, VIBEOS_FSN_MODIFY);
    }
    return w;
}

/* Fault-safe: the dispatcher's row validates the buffer before this runs, and
 * that check and the copy are two instants - a sibling thread can munmap the
 * buffer in between (H-010's family) - so the bytes go through a kernel page.
 *
 * Until docs/abi/ L1 a write went into a 512-byte buffer and the file was
 * replaced from it when the last descriptor closed, because FAT, the one
 * filesystem that wrote, stored whole files. tmpfs wrote at an offset from
 * step 3 and FAT from step 4; with no whole-file filesystem left, the buffer
 * and the write-back on release went with it. */
static long regular_write(vibeos_file_t *f, uint64_t buf, uint64_t len) {
    uint64_t at;
    long w;

    if ((f->flags & VIBEOS_O_ACCMODE) == VIBEOS_O_RDONLY) {
        return -VIBEOS_EBADF;
    }
    /* O_APPEND: every write goes to the end as it is now, whoever else has
     * written since - which is what makes two processes appending to one log
     * interleave lines rather than overwrite each other. */
    pos_take(f);
    file_write_take(f);
    at = (__atomic_load_n(&f->flags, __ATOMIC_ACQUIRE) & VIBEOS_O_APPEND) ? regular_size(f) : f->pos;
    w = regular_pwrite_direct(f, buf, len, at);
    file_write_give(f);
    if (w > 0) {
        f->pos = at + (uint64_t)w;
    }
    pos_give(f);
    if (w > 0) {
        file_notify(f, VIBEOS_FSN_MODIFY);
    }
    return w;
}

static long regular_seek(vibeos_file_t *f, int64_t off, int whence) {
    int64_t base;
    long r;

    pos_take(f);
    switch (whence) {
        case VIBEOS_SEEK_SET: base = 0; break;
        case VIBEOS_SEEK_CUR: base = (int64_t)f->pos; break;
        case VIBEOS_SEEK_END: base = (int64_t)regular_size(f); break;
        default: pos_give(f); return -VIBEOS_EINVAL;
    }
    if ((off > 0 && base > INT64_MAX - off) || base + off < 0) {
        pos_give(f);
        return -VIBEOS_EINVAL;   /* Linux refuses a negative result */
    }
    f->pos = (uint64_t)(base + off);
    r = (long)f->pos;
    pos_give(f);
    return r;
}

/* The mode matters more than it looks: a libc decides how to buffer a stream from
 * it, and a program decides whether to recurse from it. Reporting a regular file
 * for a directory does not fail here - it fails later, inside the program, doing
 * something that made sense given what it was told.
 *
 * Asked of the filesystem again (L1): owner, mode and times change under an
 * open file - chmod, a write through another description - and the node the
 * description was opened on is a snapshot.
 *
 * Asked of the node, where the filesystem can be (M-080): the name it was
 * opened by may since name another file, and fstat answered with that one's
 * owner, mode and size. The name is asked only of a filesystem that cannot be
 * asked otherwise. */
static int regular_stat(vibeos_file_t *f, vibeos_file_stat_t *out) {
    vibeos_fs_node_t node, held = node_of(f);
    int r = vibeos_fs_getattr(f->mnt, &held, &node);

    if (r == -VIBEOS_ENOSYS) {
        char path[VIBEOS_FILE_PATH];

        r = vibeos_fs_lookup(f->mnt, tail_of(f, path), &node);
        if (r == 0 && f->node != 0u && node.id != f->node) {
            r = -VIBEOS_ENOENT;   /* another file at the name now (#182) */
        }
    }
    if (r == 0) {
        vibeos_file_stat_from_node(out, &node);
    } else {
        vibeos_file_stat_clear(out);
        out->mode = f->isdir ? (VIBEOS_S_IFDIR | 0755u) : (VIBEOS_S_IFREG | 0644u);
        out->ino = f->node ? f->node : 2u;
        out->size = f->isdir ? 0u : f->size;
    }
    return 0;
}

static int regular_truncate(vibeos_file_t *f, uint64_t size) {
    vibeos_fs_node_t node = node_of(f);
    int r;

    if ((f->flags & VIBEOS_O_ACCMODE) == VIBEOS_O_RDONLY) {
        return -VIBEOS_EINVAL;   /* Linux: not open for writing */
    }
    r = vibeos_fs_truncate(f->mnt, &node, size);
    if (r == 0) {
        f->size = size;
        file_notify(f, VIBEOS_FSN_MODIFY);
    }
    return r;
}

static int regular_sync(vibeos_file_t *f) {
    return vibeos_fs_sync(f->mnt);
}

/* The last reference to a description went. Nothing to do for a file with a
 * name of its own; one made by memfd_create takes its name with it, and its
 * pages go back unless a mapping still holds them. */
/* A name marked to go with its last handle (NT's DELETE_ON_CLOSE and
 * disposition). It goes only if it still names this file: a rename or an
 * unlink since the open moved the file away or put another one there, and
 * removing by path then took somebody else's (v7 review, M-080's family). A
 * directory goes by rmdir, which refuses one with entries - and directories
 * have their own release, which did not look at the mark at all. */
static void release_name(vibeos_file_t *f) {
    if (f->unlink_on_release && f->mnt && vibeos_file_still_at_path(f)) {
        /* Still its file when the name goes, and not only when it was asked:
         * another put there in between was removed in its place (#195). */
        vibeos_fs_guard_t g = {0};
        char path[VIBEOS_FILE_PATH];
        const char *tail = tail_of(f, path);

        g.has_node = VIBEOS_FS_GUARD_IS;
        g.node = f->node;
        g.node_gen = f->node_gen;
        (void)(f->isdir ? vibeos_fs_rmdir_at(f->mnt, tail, &g) : vibeos_fs_unlink_at(f->mnt, tail, &g));
    }
}

static void text_free(vibeos_file_t *f) {
    if (f->gen_text) {
        ks_page_free(f->gen_text, "description text");
        f->gen_text = 0;
    }
}

static void regular_release(vibeos_file_t *f) {
    file_notify(f, (f->flags & VIBEOS_O_ACCMODE) != VIBEOS_O_RDONLY ? VIBEOS_FSN_CLOSE_WRITE
                                                                    : VIBEOS_FSN_CLOSE_NOWRITE);
    text_free(f);
    release_name(f);
}

static int regular_share_page(vibeos_file_t *f, uint64_t off, void **page) {
    vibeos_fs_node_t node = node_of(f);

    return vibeos_fs_share_page(f->mnt, &node, off, page);
}

static uint64_t regular_next_page(vibeos_file_t *f, uint64_t off) {
    vibeos_fs_node_t node = node_of(f);

    return vibeos_fs_next_page(f->mnt, &node, off);
}

/* A directory's entries by position. The first two are "." and "..", which a
 * program expects of every directory and only some filesystems list - FAT has
 * them in every directory but its root - so they are made here and whatever the
 * filesystem lists under those names is passed over: a position with no entry,
 * which the caller steps past. After them, position n is the filesystem's
 * n - 2: an entry's index, or whatever keeps its place where entries come and
 * go (list_from).
 *
 * Each entry is looked up for what stat would say of it. The type is why: a
 * program that walks a tree trusts the type in the entry and does not stat, so
 * a symbolic link listed as a regular file is followed where it should not be.
 * Until docs/abi/ L1 step 6 names were cut at 15 bytes and every entry was a
 * file or a directory with inode 0. */
static int dir_readdir(vibeos_file_t *f, uint64_t index, vibeos_dirent_t *out) {
    char path[VIBEOS_PATH_MAX], own[VIBEOS_FILE_PATH];
    vibeos_fs_node_t node;
    vibeos_file_stat_t st;
    const char *tail;
    vibeos_fs_guard_t g = {0};
    uint64_t next = 0;
    uint32_t n = 0, k;
    int is_dir = 0;

    out->next = index + 1u;
    /* A listing starts from the directory this description opened, or not at
     * all: listed by its path, a removed or moved one was served the
     * entries of whatever stood at the name next (issue #181). */
    if (index < 2u ? vibeos_file_dir_path(f, own) != 0 : vibeos_file_path_copy(f, own) == 0u) {
        return VIBEOS_READDIR_END;
    }
    tail = own[f->tail] ? own + f->tail : "/";
    vibeos_file_stat_clear(&st);
    if (index < 2u) {
        vibeos_path_t w;
        out->name[0] = '.';
        out->name[1] = index ? '.' : 0;
        out->name[2] = 0;
        (void)regular_stat(f, &st);
        if (index == 1u) {
            /* The parent, which may be on another mount: walked, as a program
             * naming "dir/.." would have it walked. */
            while (own[n]) {
                n++;
            }
            if (n + 4u <= sizeof(path)) {
                for (k = 0; k < n; k++) {
                    path[k] = own[k];
                }
                path[n] = '/';
                path[n + 1u] = '.';
                path[n + 2u] = '.';
                path[n + 3u] = 0;
                if (vibeos_path_walk("/", "/", path, 0u, &w) == 0) {
                    vibeos_file_stat_from_node(&st, &w.node);
                }
            }
        }
        out->ino = st.ino;
        out->mode = st.mode;
        return 0;
    }
    /* And at every entry, not only the first: one replaced half-way through
     * had the rest of the other's read out of it. */
    if (f->node != 0u) {
        g.has_node = VIBEOS_FS_GUARD_IS;
        g.node = f->node;
        g.node_gen = f->node_gen;
    }
    if (vibeos_fs_list_at(f->mnt, tail, index - 2u, out->name, sizeof(out->name), &is_dir, &next, &g) != 0) {
        return VIBEOS_READDIR_END;
    }
    out->next = next + 2u;
    if (out->name[0] == '.' && (out->name[1] == 0 || (out->name[1] == '.' && out->name[2] == 0))) {
        return VIBEOS_READDIR_SKIP;
    }
    out->mode = is_dir ? VIBEOS_S_IFDIR : VIBEOS_S_IFREG;
    out->ino = 0;
    while (tail[n]) {
        n++;
    }
    for (k = 0; out->name[k]; k++) {
    }
    if (n + 1u + k + 1u <= sizeof(path)) {
        uint32_t at = 0, i;
        for (i = 0; i < n; i++) {
            path[at++] = tail[i];
        }
        if (at == 0u || path[at - 1u] != '/') {
            path[at++] = '/';
        }
        for (i = 0; i < k; i++) {
            path[at++] = out->name[i];
        }
        path[at] = 0;
        if (vibeos_fs_lookup(f->mnt, path, &node) == 0) {
            vibeos_file_stat_from_node(&st, &node);
            out->mode = st.mode;
            out->ino = st.ino;
        }
    }
    if (out->ino == 0u) {
        out->ino = 2u;   /* an entry that could not be looked up still has to have one */
    }
    return 0;
}

const vibeos_file_ops_t vibeos_fops_regular = {
    .name = "file",
    .read = regular_read,
    .write = regular_write,
    .seek = regular_seek,
    .stat = regular_stat,
    .pread = regular_pread,
    .pwrite = regular_pwrite,
    .pwrite_end = regular_pwrite_end,
    .truncate = regular_truncate,
    .sync = regular_sync,
    .share_page = regular_share_page,
    .next_page = regular_next_page,
    .release = regular_release,
};

/* O_PATH: a name held, and no data behind it. Every I/O call asks the
 * operation it needs and finds none - read, write, seek, truncate, sync, a
 * mapping - so a descriptor opened that way by a privileged process and kept
 * across a setuid gives the file's bytes to nobody (issue #179). stat stays:
 * fstat is what such a descriptor is for. */
const vibeos_file_ops_t vibeos_fops_path = {
    .name = "path",
    .stat = regular_stat,
};

static int dir_sync(vibeos_file_t *f) {
    return vibeos_fs_sync(f->mnt);   /* fsync on a directory is how a rename is made durable */
}

static void dir_release(vibeos_file_t *f) {
    text_free(f);
    file_notify(f, VIBEOS_FSN_CLOSE_NOWRITE);
    release_name(f);
}

const vibeos_file_ops_t vibeos_fops_dir = {
    .name = "dir",
    .release = dir_release,
    .seek = regular_seek,
    .stat = regular_stat,
    .readdir = dir_readdir,
    .sync = dir_sync,
};

/* What vibeos_open_path needs the walk to have done. A file may be missing only
 * if the caller asked for it to be made; and with O_EXCL beside O_CREAT, or
 * O_NOFOLLOW, a symbolic link at the name is the answer rather than what it
 * points at - Linux refuses both rather than following. */
uint32_t vibeos_open_walk_flags(uint32_t flags) {
    uint32_t w = 0;
    if (flags & VIBEOS_O_CREAT) {
        w |= VIBEOS_PATH_CREATE;
    }
    if ((flags & VIBEOS_O_NOFOLLOW) ||
        ((flags & VIBEOS_O_CREAT) && (flags & VIBEOS_O_EXCL))) {
        w |= VIBEOS_PATH_NOFOLLOW;
    }
    return w;
}

static vibeos_file_t *open_path_held(const vibeos_path_t *w, uint32_t flags, uint32_t mode, long *err) {
    const char *abs = w->path;
    const char *tail = *w->tail ? w->tail : "/";
    vibeos_fsmount_t *mnt = w->mnt;
    vibeos_fs_node_t node;
    uint32_t acc = flags & VIBEOS_O_ACCMODE;
    int wants_write = acc != VIBEOS_O_RDONLY;
    vibeos_file_t *f;
    uint32_t k;
    long r;

    node = (vibeos_fs_node_t){0};
    if (acc == VIBEOS_O_ACCMODE) {
        *err = -VIBEOS_EINVAL;   /* 3 is not an access mode */
        return 0;
    }
    if (w->exists) {
        node = w->node;
        if ((flags & VIBEOS_O_CREAT) && (flags & VIBEOS_O_EXCL)) {
            *err = -VIBEOS_EEXIST;
            return 0;
        }
        if ((node.mode & VIBEOS_S_IFMT) == VIBEOS_S_IFLNK) {
            *err = -VIBEOS_ELOOP;   /* O_NOFOLLOW met a link */
            return 0;
        }
        if ((node.mode & VIBEOS_S_IFMT) == VIBEOS_S_IFSOCK) {
            *err = -VIBEOS_ENXIO;   /* a socket's name is connected to, not opened */
            return 0;
        }
        if (node.is_dir && (wants_write || (flags & VIBEOS_O_CREAT))) {
            *err = -VIBEOS_EISDIR;
            return 0;
        }
        if (!node.is_dir && (flags & VIBEOS_O_DIRECTORY)) {
            *err = -VIBEOS_ENOTDIR;
            return 0;
        }
        if (((node.mode & VIBEOS_S_IFMT) == VIBEOS_S_IFCHR || (node.mode & VIBEOS_S_IFMT) == VIBEOS_S_IFBLK) &&
            (vibeos_fs_flags(mnt) & VIBEOS_MNT_NODEV)) {
            /* A device node on a mount made nodev (hierarchy F2 step 4) is a
             * name, not a door: Linux refuses the open with EACCES. */
            *err = -VIBEOS_EACCES;
            return 0;
        }
        if ((node.mode & VIBEOS_S_IFMT) == VIBEOS_S_IFCHR || (node.mode & VIBEOS_S_IFMT) == VIBEOS_S_IFBLK) {
            /* A device (L2 step 6): what it opens as is the number's, not the
             * filesystem's, and O_TRUNC means nothing to it. The mount and the
             * node stay with the description so that fstat says what stat of
             * the name says. A block device is a whole disk (F3 step 4). */
            f = (node.mode & VIBEOS_S_IFMT) == VIBEOS_S_IFBLK ? vibeos_open_blkdev(node.rdev, flags, err)
                                                              : vibeos_open_chrdev(node.rdev, flags, err);
            if (f) {
                for (k = 0; k + 1u < VIBEOS_FILE_PATH && abs[k]; k++) {
                    f->path[k] = abs[k];
                }
                f->path[k] = 0;
                f->mnt = mnt;
                f->tail = (uint32_t)(w->tail - abs);
                f->node = node.id;
                f->node_gen = node.gen;
            }
            return f;
        }
        if (!node.is_dir && wants_write) {
            /* Can this filesystem write into the file where it stands? A
             * zero-length write asks without changing anything: EROFS from a
             * filesystem that writes nothing, and the open fails here rather
             * than at the first write. */
            r = vibeos_fs_write_at(mnt, &node, 0, 0, 0);
            if (r == 0 && (flags & VIBEOS_O_TRUNC)) {
                r = vibeos_fs_truncate(mnt, &node, 0);
                node.size = 0;
            }
            if (r != 0) {
                *err = r;
                return 0;
            }
        }
    } else {
        /* The walk only lets a missing name through for O_CREAT. */
        if (w->trailing_slash) {
            *err = -VIBEOS_EISDIR;   /* "name/" cannot become a file */
            return 0;
        }
        r = vibeos_fs_create_at(mnt, tail, mode & 07777u, &node, &w->guard);
        if (r != 0) {
            *err = r;
            return 0;
        }
    }
    f = vibeos_file_alloc(node.is_dir ? &vibeos_fops_dir : &vibeos_fops_regular,
                          flags & ~(VIBEOS_O_CREAT | VIBEOS_O_EXCL | VIBEOS_O_TRUNC |
                                    VIBEOS_O_DIRECTORY | VIBEOS_O_NOFOLLOW));
    if (!f) {
        *err = -VIBEOS_ENFILE;
        return 0;
    }
    for (k = 0; k + 1u < VIBEOS_FILE_PATH && abs[k]; k++) {
        f->path[k] = abs[k];
    }
    f->path[k] = 0;
    f->mnt = mnt;
    f->tail = (uint32_t)(w->tail - abs);
    f->node = node.id;
    f->node_gen = node.gen;
    f->size = node.size;
    f->isdir = node.is_dir;
    *err = 0;
    /* Opened, and truncated first if it was asked: Linux tells both, the
     * truncation as a change to the file. */
    if (w->exists && !node.is_dir && wants_write && (flags & VIBEOS_O_TRUNC)) {
        file_notify(f, VIBEOS_FSN_MODIFY);
    }
    file_notify(f, VIBEOS_FSN_OPEN);
    return f;
}

/* The mount is held until the description that keeps it busy is in the table: an
 * unmount in between left one standing on a mount that had gone (M-228). */
vibeos_file_t *vibeos_open_path(const vibeos_path_t *w, uint32_t flags, uint32_t mode, long *err) {
    vibeos_file_t *f;

    if (!vibeos_fs_hold(w->mnt)) {
        *err = -VIBEOS_ENOENT;
        return 0;
    }
    f = open_path_held(w, flags, mode, err);
    vibeos_fs_drop(w->mnt);
    return f;
}
