/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef VIBEOS_FSMOUNT_H
#define VIBEOS_FSMOUNT_H

/* The filesystem abstraction.
 *
 * Until this existed, the syscall layer called the FAT driver directly from
 * twenty places, so "filesystem" and "FAT" were the same word in this kernel.
 * Everything here is about breaking that identity: the syscalls talk to a
 * mounted volume through function pointers, and a driver is whatever fills
 * them in.
 *
 * The shape is deliberately the shape the syscalls already need - lookup, read
 * at an offset, write a whole file, enumerate a directory, unlink, mkdir - so
 * that porting FAT onto it is a refactor with no behaviour change and the boot
 * gate can say whether it worked. Designing a wider interface now would mean
 * inventing requirements, and the requirements are about to arrive on their
 * own: ext2 has inodes, block groups and indirect blocks, and fitting it in
 * here is what will tell us whether this interface was designed or merely
 * extracted from FAT. Expect it to change then. That is the plan, not a
 * failure of it - see docs/archive/storage_plan.md.
 *
 * One thing is already known to be missing: writing a whole file at a time is
 * FAT's shape, not a filesystem's. A real write path takes an offset. It is
 * left alone here because changing it in the same step as the abstraction
 * would mean neither is verified.
 *
 * docs/abi/ L1 is where it grew: a node carries what stat reports, and the
 * operations a POSIX file system needs - write and truncate at an offset,
 * create, rmdir, rename, links, attributes, statfs, sync - were added beside the
 * original six. Every one of them is optional. A driver fills in what its
 * on-disk format can do, and the wrappers answer for the rest as Linux does:
 * EROFS from a filesystem that writes nothing, EPERM from one that writes but
 * cannot represent the thing asked for (a symbolic link on FAT). The new
 * operations return 0 or a negated errno (vibeos/abi_linux.h); the original
 * six keep their -1.
 */

#include <stdint.h>

#define VIBEOS_FS_NAME_MAX 64u

/* File types and permission bits: st_mode as POSIX numbers it, which is what
 * Linux reports and what every filesystem here is translated into. */
#define VIBEOS_S_IFMT   0170000u
#define VIBEOS_S_IFIFO  0010000u
#define VIBEOS_S_IFCHR  0020000u
#define VIBEOS_S_IFDIR  0040000u
#define VIBEOS_S_IFBLK  0060000u
#define VIBEOS_S_IFREG  0100000u
#define VIBEOS_S_IFLNK  0120000u
#define VIBEOS_S_IFSOCK 0140000u
/* Set-user-id and set-group-id: chown clears them on a regular file. */
#define VIBEOS_S_ISUID  0004000u
#define VIBEOS_S_ISGID  0002000u
#define VIBEOS_S_ISVTX  0001000u   /* on a directory: a name goes only for its file's owner */

typedef struct {
    /* Driver-private identity for the file. FAT puts the first cluster here.
     * Opaque above this line: the syscall layer must never interpret it. */
    uint64_t id;
    uint64_t size;
    int is_dir;
    /* What stat reports (L1). vibeos_fs_lookup zeroes the node before asking
     * the driver - a field a driver never heard of must not arrive holding
     * whatever was on the stack - and supplies what it left out: a type from
     * is_dir, permissions 0755 or 0644, one link. is_dir and the type always
     * agree afterwards. */
    uint32_t mode;                /* VIBEOS_S_IF* | permission bits */
    uint32_t nlink;
    uint32_t uid;
    uint32_t gid;
    uint32_t rdev;                /* a device node's number (vibeos/devfs.h)  */
    uint64_t atime_ns;            /* nanoseconds on vibeos_fs_now_ns's clock */
    uint64_t mtime_ns;
    uint64_t ctime_ns;
    /* Which life of `id` this node was found in, for a driver whose ids are
     * reused (ext2/ext4: the inode's i_generation). A driver asked about a
     * node whose id has since been freed or given to another file says
     * ENOENT rather than act on the stranger (E4-012). 0: not tracked. Opaque
     * above this line, like id; carried by an open description. */
    uint32_t gen;
    /* Set by a driver for a file whose last name has gone while it was open
     * (E4-019): its nlink of 0 is the answer, not a field it left empty. */
    uint8_t unlinked;
} vibeos_fs_node_t;

/* What setattr may change: the fields named in `valid`. */
#define VIBEOS_ATTR_MODE  0x01u   /* permission bits only; the type is fixed */
#define VIBEOS_ATTR_UID   0x02u
#define VIBEOS_ATTR_GID   0x04u
#define VIBEOS_ATTR_ATIME 0x08u
#define VIBEOS_ATTR_MTIME 0x10u

typedef struct {
    uint32_t valid;
    uint32_t mode;
    uint32_t uid;
    uint32_t gid;
    uint64_t atime_ns;
    uint64_t mtime_ns;
} vibeos_fs_attr_t;

/* What statfs reports. `magic` is the filesystem's own number where Linux has
 * one (TMPFS_MAGIC, MSDOS_SUPER_MAGIC, ...), which some programs branch on. */
typedef struct {
    uint64_t magic;
    uint32_t block_size;
    uint64_t blocks;
    uint64_t blocks_free;
    /* What an unprivileged writer may still take: blocks_free less what the
     * volume keeps for the superuser (M-159). A driver that keeps nothing
     * leaves it at blocks_free. */
    uint64_t blocks_avail;
    uint64_t files;
    uint64_t files_free;
    uint32_t name_max;
    int read_only;
    uint32_t mnt_flags;   /* VIBEOS_MNT_*, as the mount was made */
} vibeos_fs_statfs_t;

/* rename: fail with EEXIST rather than replace an existing name. */
#define VIBEOS_RENAME_NOREPLACE 0x1u

typedef struct {
    /* Resolve a path. Returns 0 and fills `out` on success. */
    int (*lookup)(void *fs, const char *path, vibeos_fs_node_t *out);

    /* Read from an already-resolved node. Returns bytes read, or negative on
     * failure. A short return means end of file; a failure means the volume
     * could not be read, and the two must not be confused - conflating them is
     * exactly the bug that made a truncated program look like a whole one. */
    long (*read_at)(void *fs, const vibeos_fs_node_t *node, uint64_t offset,
                    void *buf, uint32_t len);

    /* Replace a file's contents, creating it if needed. */
    long (*write_file)(void *fs, const char *path, const void *buf, uint32_t len);

    /* One directory entry by index. Returns 0 while entries remain. */
    int (*list)(void *fs, const char *path, uint32_t index,
                char *name, uint32_t name_cap, uint64_t *out_size, int *out_is_dir);
    /* The first entry at or after the position `pos`, and in *next the one to
     * ask for after it. For a directory whose entries come and go while it is
     * read: counted from the start, one that went moved all the later ones
     * down a place, and the next call stepped over one still there (M-334).
     * Optional; without it an entry's position is its index. */
    int (*list_from)(void *fs, const char *path, uint64_t pos, char *name, uint32_t name_cap,
                     int *out_is_dir, uint64_t *next);

    /* 0, or as mkdir says why not. */
    int (*unlink)(void *fs, const char *path);
    /* 0, -1 for "refused" from a driver that predates errnos, or a negated
     * errno a caller passes on (#282). `as` is the mode and owner it is made
     * with, 0 for root's 0755: set afterwards by name, they went to whatever
     * stood at the name by then (M-263). */
    int (*mkdir)(void *fs, const char *path, const vibeos_fs_attr_t *as);

    /* ---- L1: every one optional, 0 or a negated errno ---- */

    /* Write at an offset into a node, growing it as needed (a gap reads as
     * zeros). Bytes written, or a negated errno. */
    long (*write_at)(void *fs, const vibeos_fs_node_t *node, uint64_t offset,
                     const void *buf, uint32_t len);
    /* Set a node's size, dropping or zero-filling. */
    int (*truncate)(void *fs, const vibeos_fs_node_t *node, uint64_t size);
    /* A new regular file with `mode`'s permission bits; -EEXIST if the name is
     * taken. `out` describes it. */
    int (*create)(void *fs, const char *path, uint32_t mode, vibeos_fs_node_t *out);
    /* A node that is not a regular file - `mode` carries its type - for a
     * filesystem that can keep one; -EPERM for a type it cannot (docs/abi/ L5:
     * a local socket's name is a socket node). Optional. */
    int (*mknod)(void *fs, const char *path, uint32_t mode, vibeos_fs_node_t *out);
    /* Remove an empty directory: -ENOTEMPTY otherwise. */
    int (*rmdir)(void *fs, const char *path);
    /* Move a name, replacing what `to` names unless NOREPLACE: a file over a
     * file, an empty directory over a directory. Both inside this filesystem. */
    int (*rename)(void *fs, const char *from, const char *to, uint32_t flags);
    /* A second name for an existing file. */
    int (*link)(void *fs, const char *existing, const char *path);
    /* A symbolic link at `path` whose contents are `target`, unresolved, owned
     * as `as` says (its mode means nothing), 0 for root. */
    int (*symlink)(void *fs, const char *target, const char *path, const vibeos_fs_attr_t *as);
    /* A symbolic link's contents, not terminated; bytes copied. */
    long (*readlink)(void *fs, const char *path, char *buf, uint32_t cap);
    int (*setattr)(void *fs, const char *path, const vibeos_fs_attr_t *attr);
    /* The same two questions asked of a node rather than a name (M-080): what
     * a call on a descriptor needs, because the name the description was
     * opened by may since name another file, or nothing. -ENOENT for a node
     * that is gone. Optional; without them a descriptor's call walks its path
     * and refuses a different node with ESTALE. */
    int (*getattr)(void *fs, const vibeos_fs_node_t *node, vibeos_fs_node_t *out);
    int (*setattr_node)(void *fs, const vibeos_fs_node_t *node, const vibeos_fs_attr_t *attr);
    int (*statfs)(void *fs, vibeos_fs_statfs_t *out);
    /* Everything written is on the medium when this returns. */
    int (*sync)(void *fs);
    /* The page that holds byte `offset` of a file - a page multiple - for a
     * mapping to share (docs/abi/ L3): the filesystem's own page, made if the
     * file has a hole there, so a store through the mapping is a store into
     * the file and a write to the file is seen through the mapping. It comes
     * with a reference, taken while the filesystem could still vouch for the
     * page; the caller gives it back when its own are in place.
     *
     * 0 and the page; 1 when `offset` is at or past the end of the last page
     * that holds any of the file - there is nothing there to share; a negated
     * errno otherwise. Only a filesystem that keeps a file in pages has this:
     * one that keeps it in clusters on a disk has no page to give, and a
     * mapping of its files is private or refused. */
    int (*share_page)(void *fs, const vibeos_fs_node_t *node, uint64_t offset, void **page);
    /* The first page at or after `offset` the file has rather than a hole, as
     * its offset; ~0 for none. Beside share_page, and optional like it. */
    uint64_t (*next_page)(void *fs, const vibeos_fs_node_t *node, uint64_t offset);

    /* The last open description of node `id` has gone (E4-019). A file whose
     * last name was removed while it was open is kept until this - its blocks
     * are what the description still reads - and given back here. Called for
     * every node, named or not, and possibly twice for one release: the driver
     * frees only what it kept. Optional. */
    int (*release_node)(void *fs, uint64_t id);
    /* A directory's number does not stay with it: FAT's is the place of its
     * entry, which a rename changes (vibeos_fs_ids_stay). */
    int dir_ids_move;

    /* Space for [offset, offset + len) of a node (E4-011): mode 0 allocates
     * it - blocks taken, reading as zeros until written - and grows the file
     * to its end; VIBEOS_FALLOC_KEEP_SIZE allocates without growing;
     * VIBEOS_FALLOC_PUNCH (with KEEP_SIZE) gives the range's blocks back and
     * leaves it reading as zeros. Optional: without it a call that only grows
     * the file is done as a truncate, and a punch is EOPNOTSUPP. */
    int (*fallocate)(void *fs, const vibeos_fs_node_t *node, uint32_t mode, uint64_t offset, uint64_t len);

    /* Extended attributes (E4-011): a name is a namespace index - ext4's
     * numbering, VIBEOS_XATTR_* - and the part after its prefix. get copies
     * at most `cap` bytes and answers the value's size (cap 0 asks only the
     * size), -ENODATA when there is none, -ERANGE when cap is too small. set
     * takes VIBEOS_XATTR_CREATE / _REPLACE (-EEXIST / -ENODATA). list answers
     * the k-th name: 0 and its index and name, 1 past the last. All optional:
     * a filesystem without them has no extended attributes (EOPNOTSUPP). */
    long (*getxattr)(void *fs, const vibeos_fs_node_t *node, uint32_t index, const char *name, uint32_t nlen,
                     void *buf, uint32_t cap);
    int (*setxattr)(void *fs, const vibeos_fs_node_t *node, uint32_t index, const char *name, uint32_t nlen,
                    const void *value, uint32_t len, uint32_t flags);
    int (*removexattr)(void *fs, const vibeos_fs_node_t *node, uint32_t index, const char *name, uint32_t nlen);
    int (*listxattr)(void *fs, const vibeos_fs_node_t *node, uint32_t k, uint32_t *index, char *name,
                     uint32_t cap, uint32_t *nlen);

    /* A file's flags, as chattr and lsattr see them (E4-030): VIBEOS_FSFL_*,
     * numbered as Linux's FS_*_FL, which are ext4's own. setflags is given
     * every flag, changed or not, as chattr sends them; a filesystem refuses
     * a change it does not make (EOPNOTSUPP) rather than store a flag that
     * would mean nothing. Optional: without them a file has no flags
     * (ENOTTY, as Linux answers for such a filesystem). */
    int (*getflags)(void *fs, const vibeos_fs_node_t *node, uint32_t *flags);
    /* A filesystem that holds changes back (ext4's group commit, E4-016):
     * settle makes the volume clean as it stands - more than sync, which
     * only makes what was done durable - and tick is called every second or
     * so from an idle core to commit what has waited long enough. Optional. */
    int (*settle)(void *fs);
    int (*tick)(void *fs);
    /* The machine is stopping (hierarchy F3 step 2): settle, and say on the
     * volume that it was let go of cleanly - ext4's VALID_FS, which a
     * writable mount clears - so the next mount, or the host's e2fsck, can
     * tell a clean stop from a cut. Nothing is written after it. Optional:
     * settle is asked instead. */
    int (*shutdown)(void *fs);
    /* A volume that was shut down is mounted again (M-261): it takes writes,
     * and says on the volume that it is in use. 0 for one that was not shut.
     * Optional, for a driver whose shutdown leaves nothing to undo.
     *
     * Also a volume's first use (M-233): a driver's mount only looks, and what
     * a mount writes - a journal replayed, the volume marked in use - waits
     * for this. With `ro` only the replay, which reading needs. */
    int (*reopen)(void *fs, int ro);
    /* Faults the driver met in what it read (hierarchy F3 step 3): the count,
     * and bit 31 when the volume was stopped for them. Optional. */
    uint32_t (*errors)(void *fs);
    int (*setflags)(void *fs, const vibeos_fs_node_t *node, uint32_t flags);

    /* Set by a driver that wants the VFS to serialise it: every call into it
     * is made holding its mount's lock, so a driver with shared state needs
     * no lock of its own. Not for a driver whose calls can wait - a device's
     * read that waits for input would hold the volume meanwhile - nor needed
     * by one that locks itself. */
    int serialize;

    /* Set by a filesystem whose names nobody changes through here: they are
     * the kernel's own, and come and go whoever holds the lock on a mount's
     * names. So it is not taken for one: /proc asks about a process for each
     * name, that may wait for the process's memory, and a holder of a mount's
     * lock keeps its core meanwhile (M-427). */
    int names_by_kernel;
} vibeos_fs_ops_t;

typedef struct {
    const vibeos_fs_ops_t *ops;
    void *fs;             /* driver state, passed back to every operation */
    const char *type;     /* "fat", "ext2", ... - for reporting, not dispatch */
    int mounted;
    volatile uint32_t lock_word;   /* the mount's lock, when its ops ask to be serialised */
    uint32_t flags;       /* VIBEOS_MNT_*: set by whoever attaches it, 0 at mount */
    /* Permission bits taken away from every node it reports - the manifest's
     * umask= (M-152), for a filesystem with no owners of its own: the ESP's
     * FAT made the swap file 0755 and readable by everyone. */
    uint32_t umask;
    /* Operations inside the driver now (M-161): an unmount with any is
     * EBUSY, or it could take a tmpfs away from under one. */
    volatile uint32_t inflight;   /* and VIBEOS_FS_CLOSED once it is unmounted */
    /* Held across a change to names and the look at them before it, for every
     * filesystem, whether or not it serialises itself (issue #195). Taken
     * before the lock above, never inside it. */
    volatile uint32_t names_word;
    /* Itself, set at mount. The lock and the count above are this object's,
     * so a copy of it is a second lock on the same volume (M-174): an
     * operation through one is counted as mount_copied. */
    const void *self;
} vibeos_fsmount_t;

/* In `inflight`: nobody may enter any more (M-228). */
#define VIBEOS_FS_CLOSED 0x80000000u

/* Mount options (hierarchy F2 step 4), as the manifest names them. ro is
 * enforced by the wrappers here; noexec, nodev and nosuid by the layers that
 * exec and open. */
#define VIBEOS_MNT_RO 0x1u
#define VIBEOS_MNT_NOEXEC 0x2u
#define VIBEOS_MNT_NODEV 0x4u
#define VIBEOS_MNT_NOSUID 0x8u
uint32_t vibeos_fs_flags(const vibeos_fsmount_t *mnt);
void vibeos_fs_set_flags(vibeos_fsmount_t *mnt, uint32_t flags);
void vibeos_fs_set_umask(vibeos_fsmount_t *mnt, uint32_t umask);

/* There is one volume. A mount table with paths belongs with partition support
 * (stage four), and adding it before there is a second filesystem to mount
 * would be building a mechanism against an imagined requirement. */
int vibeos_fs_mount(vibeos_fsmount_t *mnt, const vibeos_fs_ops_t *ops,
                     void *fs, const char *type);
void vibeos_fs_unmount(vibeos_fsmount_t *mnt);

/* Keep `mnt` from being unmounted over more than one operation; 0 if it has
 * been already. Drop what a 1 took. */
int vibeos_fs_hold(vibeos_fsmount_t *mnt);
void vibeos_fs_drop(vibeos_fsmount_t *mnt);
int vibeos_fs_is_mounted(const vibeos_fsmount_t *mnt);
const char *vibeos_fs_type(const vibeos_fsmount_t *mnt);

/* Every call refuses politely on an unmounted volume rather than following a
 * null pointer: these are reached straight from syscalls, and a program asking
 * about a filesystem that is not there is ordinary, not exceptional. */
int vibeos_fs_lookup(vibeos_fsmount_t *mnt, const char *path,
                      vibeos_fs_node_t *out);
long vibeos_fs_read_at(vibeos_fsmount_t *mnt, const vibeos_fs_node_t *node,
                        uint64_t offset, void *buf, uint32_t len);
long vibeos_fs_write_file(vibeos_fsmount_t *mnt, const char *path,
                           const void *buf, uint32_t len);
int vibeos_fs_list(vibeos_fsmount_t *mnt, const char *path, uint32_t index,
                    char *name, uint32_t name_cap, uint64_t *out_size,
                    int *out_is_dir);
/* Who a change to a name was judged on: the directory it is in and the file
 * it named, as the walk found them (issue #195). Permission was asked about
 * those and the change then made by path, so a directory or a file swapped in
 * between was changed without having been asked about. Each _at operation
 * below looks again holding the mount's names still, and answers -ESTALE -
 * walk again, and ask again - when either is another now. Null, or a zeroed
 * one, asks nothing: the kernel's own names, and the superuser's. */
typedef struct {
    uint8_t has_dir;
    uint8_t has_node;             /* VIBEOS_FS_GUARD_*                       */
    uint32_t dir_gen, node_gen;
    uint64_t dir, node;
} vibeos_fs_guard_t;
#define VIBEOS_FS_GUARD_IS   1u   /* the name is `node`                      */
#define VIBEOS_FS_GUARD_FREE 2u   /* nothing has the name                    */

/* The entry at position `pos` of the directory `g` names, or of none, and in
 * *next the position after it. */
int vibeos_fs_list_at(vibeos_fsmount_t *mnt, const char *path, uint64_t pos, char *name, uint32_t name_cap,
                      int *out_is_dir, uint64_t *next, const vibeos_fs_guard_t *g);
int vibeos_fs_unlink_at(vibeos_fsmount_t *mnt, const char *path, const vibeos_fs_guard_t *g);
int vibeos_fs_rmdir_at(vibeos_fsmount_t *mnt, const char *path, const vibeos_fs_guard_t *g);
int vibeos_fs_mkdir_at(vibeos_fsmount_t *mnt, const char *path, const vibeos_fs_attr_t *as,
                       const vibeos_fs_guard_t *g);
int vibeos_fs_create_at(vibeos_fsmount_t *mnt, const char *path, uint32_t mode, vibeos_fs_node_t *out,
                        const vibeos_fs_guard_t *g);
int vibeos_fs_mknod_at(vibeos_fsmount_t *mnt, const char *path, uint32_t mode, vibeos_fs_node_t *out,
                       const vibeos_fs_guard_t *g);
int vibeos_fs_symlink_at(vibeos_fsmount_t *mnt, const char *target, const char *path,
                         const vibeos_fs_attr_t *as, const vibeos_fs_guard_t *g);
int vibeos_fs_link_at(vibeos_fsmount_t *mnt, const char *existing, const vibeos_fs_guard_t *ge,
                      const char *path, const vibeos_fs_guard_t *g);
int vibeos_fs_rename_at(vibeos_fsmount_t *mnt, const char *from, const vibeos_fs_guard_t *gf,
                        const char *to, const vibeos_fs_guard_t *gt, uint32_t flags);
long vibeos_fs_readlink_at(vibeos_fsmount_t *mnt, const char *path, char *buf, uint32_t cap,
                           const vibeos_fs_guard_t *g);
int vibeos_fs_unlink(vibeos_fsmount_t *mnt, const char *path);
int vibeos_fs_mkdir(vibeos_fsmount_t *mnt, const char *path);
int vibeos_fs_mkdir_as(vibeos_fsmount_t *mnt, const char *path, const vibeos_fs_attr_t *as);

/* ---- L1's operations, through wrappers that answer for a missing one ----
 *
 * 0 or a negated errno. A driver without the operation gets EROFS if it
 * writes nothing at all, EPERM if it writes but cannot do this; the exceptions
 * are named at each. */

/* 1 if the filesystem can change anything at all. */
int vibeos_fs_writable(const vibeos_fsmount_t *mnt);
/* -EOPNOTSUPP from a writable filesystem without in-place writes: the caller
 * falls back to write_file, which is the difference between FAT today and a
 * refusal. */
long vibeos_fs_write_at(vibeos_fsmount_t *mnt, const vibeos_fs_node_t *node,
                         uint64_t offset, const void *buf, uint32_t len);
int vibeos_fs_truncate(vibeos_fsmount_t *mnt, const vibeos_fs_node_t *node, uint64_t size);
/* Told after every write or truncate that changed a file, by node or - for
 * a whole-file write - by path (the other 0), outside the mount's lock. The
 * page cache's owner registers it, so a rewrite that keeps size and times is
 * not taken for the same file (M-209). */
void vibeos_fs_set_written_hook(void (*fn)(const vibeos_fs_node_t *node, const char *path));
/* Whether its files are kept in pages a mapping can share. */
int vibeos_fs_shares_pages(const vibeos_fsmount_t *mnt);
/* -ENODEV from a filesystem that has no pages to share. */
int vibeos_fs_share_page(vibeos_fsmount_t *mnt, const vibeos_fs_node_t *node, uint64_t offset,
                         void **page);
/* ~0 from one that has none too. */
uint64_t vibeos_fs_next_page(vibeos_fsmount_t *mnt, const vibeos_fs_node_t *node, uint64_t offset);
int vibeos_fs_create(vibeos_fsmount_t *mnt, const char *path, uint32_t mode,
                     vibeos_fs_node_t *out);
/* A node of `mode`'s type; -EPERM from a filesystem that cannot keep it. */
int vibeos_fs_mknod(vibeos_fsmount_t *mnt, const char *path, uint32_t mode, vibeos_fs_node_t *out);
int vibeos_fs_rmdir(vibeos_fsmount_t *mnt, const char *path);
int vibeos_fs_rename(vibeos_fsmount_t *mnt, const char *from, const char *to, uint32_t flags);
int vibeos_fs_link(vibeos_fsmount_t *mnt, const char *existing, const char *path);
int vibeos_fs_symlink(vibeos_fsmount_t *mnt, const char *target, const char *path);
int vibeos_fs_symlink_as(vibeos_fsmount_t *mnt, const char *target, const char *path, const vibeos_fs_attr_t *as);
/* -EINVAL when the filesystem has no symbolic links: nothing on it is one. */
long vibeos_fs_readlink(vibeos_fsmount_t *mnt, const char *path, char *buf, uint32_t cap);
int vibeos_fs_setattr(vibeos_fsmount_t *mnt, const char *path, const vibeos_fs_attr_t *attr);
/* By node (M-080). -ENOSYS when the filesystem cannot be asked by node, so the
 * caller can fall back to its path. `path` is only what a listener is told. */
int vibeos_fs_getattr(vibeos_fsmount_t *mnt, const vibeos_fs_node_t *node, vibeos_fs_node_t *out);
int vibeos_fs_setattr_node(vibeos_fsmount_t *mnt, const vibeos_fs_node_t *node, const char *path,
                           const vibeos_fs_attr_t *attr);
/* A driver without statfs is described from what the wrapper knows: its
 * writability and nothing else. */
int vibeos_fs_statfs(vibeos_fsmount_t *mnt, vibeos_fs_statfs_t *out);
/* 0 from a driver without sync: it has nothing held back. */
int vibeos_fs_sync(vibeos_fsmount_t *mnt);
/* Clean as it stands (or sync, for a driver without settle). */
int vibeos_fs_settle(vibeos_fsmount_t *mnt);
/* Every mount: settle, at the end of userland; tick, from an idle core. */
void vibeos_fs_settle_all(void);
/* Every mount, as the machine stops: its shutdown, or its settle. How many
 * mounts were asked and how many answered 0. */
void vibeos_fs_shutdown_all(uint32_t *asked, uint32_t *clean);
int vibeos_fs_shutdown(vibeos_fsmount_t *mnt);
int vibeos_fs_reopen(vibeos_fsmount_t *mnt, int ro);
/* How many paths a mount is attached at: a volume may be reached by two, and
 * is let go of with the last. */
uint32_t vibeos_fs_attached(const vibeos_fsmount_t *mnt);
/* The mount's faults, as the driver's errors operation says them; 0 if it has none. */
uint32_t vibeos_fs_errors(const vibeos_fsmount_t *mnt);
void vibeos_fs_tick_all(void);
int vibeos_fs_tick(vibeos_fsmount_t *mnt);

/* The clock timestamps are read from, supplied by the architecture - a
 * registration, not a weak symbol (CLAUDE.md). Uptime until the kernel has a
 * wall clock (L2); 0 before one is registered. */
void vibeos_fs_set_clock(uint64_t (*now_ns)(void));

/* Whether whoever is asking is the superuser, for a driver that keeps
 * something back for it - ext4's reserved blocks (M-159). The machine
 * registers its answer; with none registered, everybody is (the host tests,
 * the kernel's own writes). */
void vibeos_fs_set_privileged(int (*privileged)(void));
int vibeos_fs_privileged(void);

/* What happened to a file, said once where every filesystem's operation passes
 * (docs/abi/ L4 step 6): here for the operations on names, and in the regular
 * file type for open, read, write and close. The numbering is the file layer's;
 * it happens to be Linux's inotify numbering, which a personality maps rather
 * than assumes. A listener for each personality, registered while somebody
 * watches - Linux's inotify, NT's watched directories - and nothing is looked
 * up for anybody while there is none. */
#define VIBEOS_FSN_ACCESS        0x0001u
#define VIBEOS_FSN_MODIFY        0x0002u
#define VIBEOS_FSN_ATTRIB        0x0004u
#define VIBEOS_FSN_CLOSE_WRITE   0x0008u
#define VIBEOS_FSN_CLOSE_NOWRITE 0x0010u
#define VIBEOS_FSN_OPEN          0x0020u
#define VIBEOS_FSN_MOVED_FROM    0x0040u
#define VIBEOS_FSN_MOVED_TO      0x0080u
#define VIBEOS_FSN_CREATE        0x0100u
#define VIBEOS_FSN_DELETE        0x0200u
#define VIBEOS_FSN_DELETE_SELF   0x0400u
#define VIBEOS_FSN_MOVE_SELF     0x0800u
/* The node's link count changed (a link made or removed): the node hears it,
 * its directory does not - which is how Linux tells it, apart from a chmod. */
#define VIBEOS_FSN_NLINK         0x1000u
/* `path` is inside `mnt`; `id` is the node the event is about (gone already for
 * a delete); `cookie` ties the two halves of a rename, 0 otherwise. */
typedef void (*vibeos_fs_notify_fn)(vibeos_fsmount_t *mnt, const char *path, uint64_t id, uint32_t event,
                                    uint32_t cookie, int is_dir);
#define VIBEOS_FS_LISTENER_LINUX 0u
#define VIBEOS_FS_LISTENER_NT    1u
void vibeos_fs_listen(uint32_t who, vibeos_fs_notify_fn fn);   /* 0: no longer */
void vibeos_fs_set_notify(vibeos_fs_notify_fn fn);              /* Linux's */
int vibeos_fs_notify_active(void);
void vibeos_fs_notify(vibeos_fsmount_t *mnt, const char *path, uint64_t id, uint32_t event, uint32_t cookie,
                      int is_dir);
uint64_t vibeos_fs_now_ns(void);

/* ---- the mount table (I4b step 4) -----------------------------------------
 *
 * There was one global mount, and that was the structural reason only one
 * filesystem could run: not a missing driver, a missing *place to put* a
 * second one. Every syscall took a `vibeos_fsmount_t *` that only ever had one
 * value.
 *
 * A small fixed array. No allocation on these paths - they are reached from
 * syscalls and from the boot, and a table that allocates fails exactly when
 * the machine is short of memory, which is when a program is most likely to be
 * opening files.
 *
 * ## Resolution is longest-prefix, and the order it is stored in does not
 * matter
 *
 * A path belongs to the mount with the longest matching prefix, so "/usr/lib"
 * beats "/usr" beats "/". Scanning for the longest rather than the first is
 * what makes the table order-independent - a resolver that took the first
 * match would give different answers depending on the order things happened to
 * mount in, which is the kind of defect that appears months later on a machine
 * with one extra volume.
 *
 * ## Two mounts may not claim one path
 *
 * Refused, not overwritten. Overwriting would leave the first filesystem
 * mounted and unreachable: its files still open, its blocks still dirty, and
 * nothing able to name it to unmount it.
 */
/* 32 since hierarchy F2 step 6: the manifest's seven and the I/O self-test's
 * scratch volume filled eight, and the first mount(2) a program made was
 * refused for want of a slot. */
#define VIBEOS_FS_MOUNTS_MAX 32u
#define VIBEOS_FS_MOUNT_PATH_MAX 32u

/* The table's lock, supplied by the architecture, as the pipe and frame layers'
 * are. Every function below takes it for exactly as long as it touches the
 * table.
 *
 * Until 2026-09-28 the table had no lock and did not need one by accident: every
 * caller ran during single-core bring-up. Attach appends, detach moves the last
 * entry into the hole it leaves, and resolve walks the entries - so a resolve
 * beside a detach can read an entry half copied and hand back the wrong
 * mount for a path, which is the shape of the page cache's defect in CLAUDE.md
 * ("a layer that is serialised by accident is not serialised"). A call made with
 * no lock registered is counted as VIBEOS_MBZ_MOUNT_UNLOCKED, which the boot
 * gate asserts is zero: a lock that is configured by nobody is caught rather
 * than trusted. */
void vibeos_fs_set_lock(void (*lock)(void), void (*unlock)(void));

/* The architecture's lock for one mount's word, for drivers that ask to be
 * serialised (vibeos_fs_ops_t.serialize). With none registered - the host
 * tests, one thread - calls run unlocked. */
/* Who answers "does an open description still hold node `id` of the volume
 * whose driver state is `fs`" (E4-019): the open-file layer, which registers
 * itself (vibeos_file_reset). A driver asks it when a file loses its last
 * name, under the mount's lock; with nobody registered the answer is no, and
 * the file goes at once, as it always did. */
typedef int (*vibeos_fs_open_query_t)(const void *fs, uint64_t id);
/* Returns the query it replaces, for a test that stands in for a while. */
vibeos_fs_open_query_t vibeos_fs_set_open_query(vibeos_fs_open_query_t query);
int vibeos_fs_node_is_open(const void *fs, uint64_t id);
/* File flags (getflags/setflags). */
#define VIBEOS_FSFL_CASEFOLD 0x40000000u   /* names in this directory compare without case */
int vibeos_fs_getflags(vibeos_fsmount_t *mnt, const vibeos_fs_node_t *node, uint32_t *flags);
int vibeos_fs_setflags(vibeos_fsmount_t *mnt, const vibeos_fs_node_t *node, uint32_t flags);

/* Extended attribute namespaces, numbered as ext4 numbers them on disk. */
#define VIBEOS_XATTR_USER 1u
#define VIBEOS_XATTR_ACL_ACCESS 2u
#define VIBEOS_XATTR_ACL_DEFAULT 3u
#define VIBEOS_XATTR_TRUSTED 4u
#define VIBEOS_XATTR_SECURITY 6u
#define VIBEOS_XATTR_SYSTEM 7u
#define VIBEOS_XATTR_CREATE 1u
#define VIBEOS_XATTR_REPLACE 2u
long vibeos_fs_getxattr(vibeos_fsmount_t *mnt, const vibeos_fs_node_t *node, uint32_t index, const char *name,
                        uint32_t nlen, void *buf, uint32_t cap);
int vibeos_fs_setxattr(vibeos_fsmount_t *mnt, const vibeos_fs_node_t *node, uint32_t index, const char *name,
                       uint32_t nlen, const void *value, uint32_t len, uint32_t flags);
int vibeos_fs_removexattr(vibeos_fsmount_t *mnt, const vibeos_fs_node_t *node, uint32_t index, const char *name,
                          uint32_t nlen);
int vibeos_fs_listxattr(vibeos_fsmount_t *mnt, const vibeos_fs_node_t *node, uint32_t k, uint32_t *index,
                        char *name, uint32_t cap, uint32_t *nlen);

#define VIBEOS_FALLOC_KEEP_SIZE 0x1u
#define VIBEOS_FALLOC_PUNCH 0x2u
/* -EOPNOTSUPP when the mount's driver has no fallocate. */
int vibeos_fs_fallocate(vibeos_fsmount_t *mnt, const vibeos_fs_node_t *node, uint32_t mode, uint64_t offset,
                        uint64_t len);

/* Tell the mount's driver that the last description of `id` has gone. */
int vibeos_fs_release_node(vibeos_fsmount_t *mnt, uint64_t id);
/* Does every node's number here stay with it while it exists? */
int vibeos_fs_ids_stay(const vibeos_fsmount_t *mnt);

void vibeos_fs_set_mount_lock(void (*lock)(volatile uint32_t *word), void (*unlock)(volatile uint32_t *word));

/* Attach a mounted volume at `path`. `path` must start with '/'.
 *
 * Returns 0, or negative when the path is taken, malformed, or the table is
 * full. A full table is a configuration this build cannot express, not a
 * transient failure, so it is reported rather than retried. */
int vibeos_fs_attach(const char *path, vibeos_fsmount_t *mnt);

/* Detach whatever is at `path`. Does not unmount: the caller owns the mount. */
int vibeos_fs_detach(const char *path);

/* Who answers "does an open description still stand on this mount"
 * (hierarchy F2 step 5): the open-file layer, which registers itself
 * (vibeos_file_reset), as it answers vibeos_fs_set_open_query. A mount is
 * the same mount when it is the same entry or holds the same driver state,
 * because the root is attached as a copy of the scan's mount. With nobody
 * registered the answer is no. */
typedef int (*vibeos_fs_busy_query_t)(const vibeos_fsmount_t *mnt);
vibeos_fs_busy_query_t vibeos_fs_set_busy_query(vibeos_fs_busy_query_t query);

/* Take the mount at `path` out of the table, as Linux's umount without
 * MNT_DETACH: 0, -VIBEOS_EINVAL when nothing is mounted exactly there,
 * -VIBEOS_EBUSY while a description stands on it or another mount lies
 * beneath it, -VIBEOS_EAGAIN when all that is in the way is an operation
 * inside the driver, which is about to end: the caller waits and asks again
 * (M-360). A refused unmount changes nothing, so a descriptor that kept
 * it busy still reads. The mount itself stays the caller's. */
int vibeos_fs_umount(const char *path);

/* Which mount owns `path`, and what is left of the path inside it.
 *
 * `out_tail` points into `path`; it is never allocated and never modified. A
 * path that resolves to the root mount comes back with the whole path minus
 * the mount prefix, so a driver always sees a path relative to its own root -
 * which is what lets the same driver be mounted twice in different places.
 *
 * Returns 0 on a match. */
int vibeos_fs_resolve(const char *path, vibeos_fsmount_t **out_mnt,
                      const char **out_tail);

/* How many mounts are attached, and the nth one's path. For reporting: a
 * machine that cannot say what it has mounted cannot be asked to prove it
 * mounted more than one thing. */
uint32_t vibeos_fs_mount_count(void);
const char *vibeos_fs_mount_path(uint32_t index);
vibeos_fsmount_t *vibeos_fs_mount_at(uint32_t index);

/* Forget every attachment. For tests. */
void vibeos_fs_detach_all(void);

/* Read a whole file by path. Common enough - exec, the boot loader - to be
 * worth expressing once rather than at each caller, and it is the one place
 * that has to insist a short read is a failure rather than a smaller file. */
long vibeos_fs_read_file(vibeos_fsmount_t *mnt, const char *path,
                          void *buf, uint32_t cap);

#endif
