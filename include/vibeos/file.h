/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef VIBEOS_FILE_H
#define VIBEOS_FILE_H

/* Open file descriptions (docs/abi/ phase A3).
 *
 * What a descriptor refers to. Linux, POSIX and Windows handles all separate the
 * number a process uses from the object behind it: `dup`, `dup2` and `fork` give a
 * second number for the *same* open file, and the two share its offset and its
 * flags. This kernel had no such object. A descriptor table entry was the file -
 * its offset, its buffer, its pipe end - and dup copied it by value, so two
 * descriptors that every program expects to share an offset did not, and each
 * copy had to remember to take a pipe end or the pipeline hung.
 *
 * A description is counted by the descriptors that name it. The last one to let
 * go runs the type's `release`: a pipe end is given back, a socket closed, a
 * written file committed. That is also why a pipe's reader and writer counts
 * now move only when a description is made or released, never on dup or fork.
 *
 * What each type does is its `ops`, one table per type (regular file, directory,
 * pipe end, socket, console - kernel/abi/files/). The fields below are the union of
 * what those types keep; a type uses its own and ignores the rest. This layer is
 * portable and host-tested; it does not touch user memory or sleep. It locks
 * itself (vibeos_file_set_lock). */

#include <stdint.h>

#include "vibeos/path.h"
#include "vibeos/vfs.h"

/* Open file descriptions, the whole machine's. More than one process's table
 * holds (1024), or a program that opens files until it is refused is refused
 * by the machine (ENFILE) and not by its own limit (EMFILE), which is what it
 * was counting to - 256 was fewer, and LTP's creat05 and fcntl12 both said so. */
#define VIBEOS_FILE_MAX 2048u
/* One user's share of them, and all users' but root's together (M-229): a
 * process may have 1024 descriptors, so two of anybody's took every
 * description there is and root could not open a file to put it right. */
#define VIBEOS_FILE_PER_USER 1152u
#define VIBEOS_FILE_USERS (VIBEOS_FILE_MAX - 256u)
#define VIBEOS_FILE_PATH VIBEOS_PATH_MAX

/* Open flags a description keeps, in Linux's numbering - the numbers a Linux
 * program passes. Another personality translates its own into these. */
#define VIBEOS_O_ACCMODE  0x3u
#define VIBEOS_O_RDONLY   0x0u
#define VIBEOS_O_WRONLY   0x1u
#define VIBEOS_O_RDWR     0x2u
#define VIBEOS_O_CREAT    0x40u
#define VIBEOS_O_EXCL     0x80u
#define VIBEOS_O_TRUNC    0x200u
#define VIBEOS_O_APPEND   0x400u
#define VIBEOS_O_NOCTTY   0x100u   /* opening a terminal does not make it the session's */
#define VIBEOS_O_NONBLOCK 0x800u
#define VIBEOS_O_DIRECTORY 0x10000u
#define VIBEOS_O_NOFOLLOW 0x20000u
#define VIBEOS_O_CLOEXEC  0x80000u   /* a descriptor's, never kept here */
/* A descriptor that names a file and does no I/O on it (issue #179). */
#define VIBEOS_O_PATH     0x200000u

/* What kind of file fstat says it is: VIBEOS_S_IF* in vibeos/vfs.h. */

/* Where a seek is measured from: Linux's SEEK_SET, SEEK_CUR and SEEK_END, which
 * are POSIX's and C's too. */
#define VIBEOS_SEEK_SET 0
#define VIBEOS_SEEK_CUR 1
#define VIBEOS_SEEK_END 2

typedef struct vibeos_file vibeos_file_t;

/* What fstat reports, filled by the type. A type that has no owner or times
 * leaves them zero; vibeos_file_stat_clear is what makes that true. */
typedef struct vibeos_file_stat {
    uint32_t mode;       /* S_IF* | permissions */
    uint64_t size;
    uint64_t ino;
    uint32_t nlink;      /* 0 is reported as 1, unless unlinked */
    uint8_t unlinked;    /* open with no names left: nlink 0 is true (E4-019) */
    uint32_t uid;
    uint32_t gid;
    uint32_t rdev;       /* a device's number, vibeos/devfs.h's encoding */
    uint64_t atime_ns;
    uint64_t mtime_ns;
    uint64_t ctime_ns;
} vibeos_file_stat_t;

void vibeos_file_stat_clear(vibeos_file_stat_t *st);
/* What a filesystem node says, as stat reports it: a directory's size is 0,
 * and a node without an identity is inode 2, the root's. */
void vibeos_file_stat_from_node(vibeos_file_stat_t *st, const vibeos_fs_node_t *node);

/* One directory entry, as a directory description hands it out: the name, and
 * what stat would say of it - the same inode number, and the type in the mode.
 * What a personality makes of it (Linux's dirent64, a Windows directory
 * information record) is the personality's. */
typedef struct {
    char name[VIBEOS_NAME_MAX + 1u];
    uint64_t ino;
    uint32_t mode;       /* VIBEOS_S_IF*, and the permission bits when known */
    uint64_t next;      /* the position after this one: what to ask for next */
} vibeos_dirent_t;

#define VIBEOS_READDIR_END  1   /* no entry at this position or after it       */
#define VIBEOS_READDIR_SKIP 2   /* none at this position; the next may have one */

/* What a description can do now without waiting (ready, below). */
#define VIBEOS_READY_IN    0x1u   /* a read returns at once: data, or end of file  */
#define VIBEOS_READY_OUT   0x2u   /* a write would be taken                        */
#define VIBEOS_READY_HUP   0x4u   /* the other side has gone                       */
#define VIBEOS_READY_ERR   0x8u   /* an error waits: a pipe's reader has gone, a
                                   * connection was reset (docs/abi/ L4)          */
#define VIBEOS_READY_RDHUP 0x10u  /* the other side will send nothing more: a
                                   * connection's peer closed its half            */

/* One file type. Every entry may be NULL, and the caller answers for a missing
 * one with what Linux answers: EINVAL for read/write, ESPIPE for seek and the
 * positional calls, ENOTTY for ioctl, ENOTDIR for getdents, EINVAL for truncate
 * and sync. Return values are byte counts or negated errno. Tables are written
 * with designated initialisers: the type grew four entries in L1. */
typedef struct vibeos_file_ops {
    const char *name;
    long (*read)(vibeos_file_t *f, uint64_t ubuf, uint64_t len);
    long (*write)(vibeos_file_t *f, uint64_t ubuf, uint64_t len);
    long (*seek)(vibeos_file_t *f, int64_t off, int whence);
    int (*stat)(vibeos_file_t *f, vibeos_file_stat_t *out);
    long (*ioctl)(vibeos_file_t *f, uint64_t req, uint64_t arg);
    /* The entry at `index`, positions counted from 0: "." and ".." first,
     * whatever the filesystem itself lists. 0 and the entry, VIBEOS_READDIR_END,
     * VIBEOS_READDIR_SKIP, or a negated errno. The position is the caller's:
     * the description's `pos`, which lseek moves, so rewinding a directory is
     * seeking it to 0. */
    int (*readdir)(vibeos_file_t *f, uint64_t index, vibeos_dirent_t *out);
    /* The last reference went: give back what this description holds. */
    void (*release)(vibeos_file_t *f);
    /* At an offset, leaving the description's own position alone (L1). */
    long (*pread)(vibeos_file_t *f, uint64_t ubuf, uint64_t len, uint64_t off);
    long (*pwrite)(vibeos_file_t *f, uint64_t ubuf, uint64_t len, uint64_t off);
    /* At the end as it is when the write lands, the end read and written at as
     * one, and where that was in *at: what O_APPEND is to write, for a caller
     * with no O_APPEND description - NT's FILE_WRITE_TO_END_OF_FILE (M-287). */
    long (*pwrite_end)(vibeos_file_t *f, uint64_t ubuf, uint64_t len, uint64_t *at);
    int (*truncate)(vibeos_file_t *f, uint64_t size);
    /* What it can do now without waiting: VIBEOS_READY_*. A type without the
     * entry is always ready for both, which is true of a file on a
     * filesystem and is what Linux assumes of a file that cannot say. */
    uint32_t (*ready)(vibeos_file_t *f);
    /* The name its changes are told by (ks_wake_name), if they are; a type
     * without the entry tells whoever waits. */
    uint64_t (*wait_name)(vibeos_file_t *f);
    /* A count that moves each time something arrives for this description's
     * reader, kept on the object both ends share - the writer of a pipe, a
     * socket or a terminal holds another description, so it cannot move
     * `happened` on this one. Read beside `happened` by an edge-triggered
     * epoll entry: data that arrives after the reader drained to EAGAIN, and
     * before the next epoll_wait, finds the entry already readable, and a
     * rise alone never reported it - FinalCommander's F10, typed at a
     * terminal whose readiness mio had seen, was never read (M-162).
     * Optional; compared for change only. */
    uint32_t (*arrivals)(vibeos_file_t *f);
    /* What this description wrote is on the medium. */
    int (*sync)(vibeos_file_t *f);
    /* The file's own page at `off`, held, for a shared mapping; see
     * vibeos_fs_ops_t.share_page, whose answers these are. A type without the
     * entry has no pages to share. */
    int (*share_page)(vibeos_file_t *f, uint64_t off, void **page);
    /* The first page at or after `off` that it has already, or ~0. */
    uint64_t (*next_page)(vibeos_file_t *f, uint64_t off);
    /* A socket: what its calls do (vibeos/sockops.h, docs/abi/ L5). */
    const struct vibeos_sock_ops *sockops;
    /* An NT object type: its name, its access rights and what waiting on it
     * means (kernel/abi/nt/nt_internal.h, docs/abi/windows.md W2). */
    const struct vibeos_nt_type *nt_type;
} vibeos_file_ops_t;

struct vibeos_file {
    volatile uint32_t refs;       /* descriptors naming it; 0 = free          */
    uint32_t gen;                 /* which tenancy of this slot               */
    uint32_t charged;             /* the user it counts against (M-229); 0: nobody */
    const vibeos_file_ops_t *ops;
    uint32_t flags;               /* VIBEOS_O_*, less O_CLOEXEC               */
    uint64_t pos;                 /* shared by every descriptor naming it     */
    volatile uint32_t pos_busy;   /* a call is using pos: read, write, seek of
                                   * a regular file take it in turn, as
                                   * Linux's f_pos_lock has them             */
    /* pipe end */
    int pipe;
    int pipe_write;
    uint32_t proc_pid;            /* a pidfd: the process, and its slot's     */
    uint32_t proc_seq;            /* tenancy when the description was made    */
    /* The console opened by a user process: the session it was opened in,
     * and whether that session's end revoked it (H-045). A revoked
     * description reads end of file and is refused a write, as Linux's
     * vhangup leaves one - so a process left behind by a logout cannot read
     * the next person's password or print a false prompt. */
    uint32_t tty_sid;
    volatile uint32_t revoked;
    uint32_t rdev;                /* a character device: which (devfs.h)      */
    /* A block device: the sectors it opened on - the whole disk, or the
     * partition the table named at open, kept as Linux keeps it until the
     * table is read again (hierarchy F4 step 2). */
    uint64_t blk_first;
    uint64_t blk_sectors;
    /* socket: its index and the tenancy it was opened on (M-020) */
    int sock;
    uint32_t sock_gen;
    /* Any socket's options as a program set them (docs/abi/ L5): which kind
     * and family, VIBEOS_SKF_* bits, a pending error, the buffer sizes it
     * asked for, the linger seconds, and how long a receive or a send may wait
     * in ticks (0: for ever). A local socket's index in unixsock.c's table. */
    int sk_type;
    uint32_t sk_family;
    uint32_t sk_flags;
    int32_t sk_err;
    uint32_t sk_rcvbuf;
    uint32_t sk_sndbuf;
    int32_t sk_linger;
    uint64_t sk_rcvtimeo;
    uint64_t sk_sndtimeo;
    int ux;
    int pty;                      /* a pseudo-terminal's pair (pty.c) */
    /* An epoll's first entry in epoll.c's pool, plus one (0: none), under
     * that pool's lock: an instance's entries are a list in index order, so
     * a readiness check visits its own and not the pool's 512 (#80). */
    uint32_t ep_first;
    uint32_t ep_watched;          /* and how many entries of any instance watch it */
    /* regular file or directory: which mount, and the absolute path - the
     * part inside the mount starts at path + tail (docs/abi/ A4) */
    vibeos_fsmount_t *mnt;
    uint32_t tail;
    uint64_t node;                /* the filesystem's identity, opaque        */
    uint32_t node_gen;            /* and which life of it (vfs.h, E4-012)     */
    uint64_t size;
    int isdir;
    /* The name goes when the last descriptor does: memfd_create's file, which
     * has a name only because every file here has one. */
    int unlink_on_release;
    /* A /proc file's text as this description first read it, up to a page
     * (M-145), or a directory's NT mask; under pos_busy, given back by the
     * release. */
    void *gen_text;
    uint32_t gen_len;
    char path[VIBEOS_FILE_PATH];
    /* Set at the first write through this description, which is when anything
     * cached from the file stops being true (vibeos_files_on_write_back). */
    int dirty;
    /* The event types (docs/abi/ L4). An event counter (eventfd.c), changed
     * only by compare-exchange; a timer (timerfd.c) in clock ticks of its
     * clock - when it next expires (0 disarmed), its period, and how many
     * expiries nobody has read; a signal mask (signalfd.c), the kernel's
     * numbering; and an inotify instance, by its index in inotify.c's table. */
    uint64_t event_count;
    uint32_t event_flags;
    /* Moves each time something arrives that a reader should hear of, whether
     * or not the description was already readable: what an edge-triggered
     * epoll entry reports beside a rise (epoll.c). A runtime that wakes its
     * workers by writing an eventfd it never reads - tokio's, FinalCommander's
     * - writes into one that is readable already, and a rise alone never
     * woke them again. Only compared for change; wrapping is harmless. */
    volatile uint32_t happened;
    int32_t tfd_clock;
    uint64_t tfd_next;
    uint64_t tfd_interval;
    uint64_t tfd_count;
    uint64_t sig_mask;
    int ev_index;
    /* An NT object - event, mutant, semaphore, section (docs/abi/windows.md
     * W2): its slot in kernel/abi/nt/object.c's table. The description is the
     * object; handles to it are descriptors naming it. */
    int nt_ob;
    /* A registry key (docs/abi/windows.md W8 step 3): its slot in the low
     * half and the tenancy it was opened on in the high, as the registry's
     * core hands a key out (vibeos/ntreg.h). */
    uint64_t nt_key;
    uint32_t nt_watch;            /* what its first watch asked for (key.c); 0: none */
    uint32_t nt_busy;             /* a watch of a directory waits: not signalled (change.c) */
    /* NtQueryDirectoryFile's place in the listing, which is not the file
     * position a program may set, and whether it has been asked yet. Its mask
     * is in gen_text; none matches everything. */
    uint64_t nt_scan;
    /* What an NT open of this description does to the file's data and lets
     * others do (W4 step 7), each VIBEOS_SHARE_*; meaningful when nt_shared
     * is set, which vibeos_file_share_claim decides. */
    uint8_t nt_shared, nt_access, nt_share;
    uint8_t nt_async;             /* opened for overlapped I/O */
    uint8_t nt_notify;            /* FILE_SKIP_*: which completions are not told */
    uint8_t nt_scanned;
    vibeos_file_t *nt_port;       /* the completion port it was joined to, a reference; iocp.c */
    uint64_t nt_port_key;
};

#define VIBEOS_SHARE_READ   1u
#define VIBEOS_SHARE_WRITE  2u
#define VIBEOS_SHARE_DELETE 4u

/* Windows' share modes: `f`, an open of a file, means to read, write or
 * delete it as `access` says and lets others do what `share` says. 0, and it
 * is on record until released, when no other description of the same file
 * does what `f` does not share or refuses what `f` does; -1 otherwise. Under
 * this layer's lock, so two opens cannot both pass each other's check. An
 * open that touches no data (`access` 0) takes part in nothing. */
int vibeos_file_share_claim(vibeos_file_t *f, uint32_t access, uint32_t share);

/* A second description of the same file, for reading and with a reference to
 * give back: none of `f`'s position, locks, share mode or name to be deleted.
 * Null for what is not a regular file, or when there is no room. */
vibeos_file_t *vibeos_file_twin(const vibeos_file_t *f);

void vibeos_file_set_lock(void (*lock)(void), void (*unlock)(void));
/* Who a new description counts against: the caller's user, 0 for nobody -
 * root, or the kernel for itself. Called with no lock held. */
void vibeos_file_set_charge(uint32_t (*uid)(void));
void vibeos_file_reset(void);   /* boot and tests: every description free */

/* A new description with one reference, every type field in its empty state
 * (no pipe, no socket), or 0 when the pool or the user's share is exhausted. */
vibeos_file_t *vibeos_file_alloc(const vibeos_file_ops_t *ops, uint32_t flags);

/* Revoke every live description of type `ops` opened in session `sid`
 * (H-045): what a session's end does to the terminal it held. Returns how
 * many. */
uint32_t vibeos_file_revoke_session(const vibeos_file_ops_t *ops, uint32_t sid);

/* One more reference - a descriptor duplicated, a table copied at fork. */
void vibeos_file_get(vibeos_file_t *f);

/* Clear the `clear` bits of a description's flags and set the `set` bits, in
 * one compare-exchange; the old flags. Every change after creation goes through
 * here: F_SETFL and FIONBIO each read the word and wrote it back whole, so two
 * of them at once on one description - two threads, or two processes sharing
 * it - lost one update (M-101). */
uint32_t vibeos_file_change_flags(vibeos_file_t *f, uint32_t clear, uint32_t set);

/* Does the description's path still name the file it was opened on - the same
 * mount, the same node? 1 or 0. For a caller that has to go back to a file by
 * its path (the PE mapper reads images by path): a rename between the open and
 * that read would hand it a different file from the one opened and checked
 * (M-106). */
int vibeos_file_still_at_path(const vibeos_file_t *f);
/* A directory description whose path no longer reaches its directory: it was
 * removed, or moved further than the path follows, and another may stand at
 * the name. A directory is used by its path here, so a relative walk, fchdir
 * and a listing through it must refuse rather than serve the other one
 * (issue #181). 0 for a description with no identity to compare. */
int vibeos_file_dir_moved(const vibeos_file_t *f);

/* A description's path, whole, into VIBEOS_FILE_PATH bytes: its length. A
 * rename rewrites it under the file layer's lock (vibeos_file_paths_moved), so
 * read in place it could be half the old name and half the new (issue #181).
 * Everything outside the file layer reads it through this;
 * check-file-path-copy.py refuses the rest. */
uint32_t vibeos_file_path_copy(const vibeos_file_t *f, char *out);
/* The same, for a directory that will be used by its path: 0, or -1 when that
 * path no longer reaches it. What was compared is what is given out. */
int vibeos_file_dir_path(const vibeos_file_t *f, char *out);

/* The node a regular file's description holds, as the filesystem says it is
 * now (getattr) - or as the description last saw it, from a filesystem that
 * cannot say. Never looked up by its name: the point of asking is to read the
 * file that was opened, whatever the path names now (M-106). 0, or negative. */
int vibeos_file_node(const vibeos_file_t *f, vibeos_fs_node_t *out);

/* One fewer. The last runs ops->release, then frees the slot. A put with no
 * reference to give back is counted (VIBEOS_MBZ_FILE_PUT_UNDERFLOW), not clamped:
 * it is a descriptor released twice, and clamping would hide the second owner. */
void vibeos_file_put(vibeos_file_t *f);

/* One more reference, unless the last one is already gone - for a holder that
 * keeps a pointer without a reference (epoll's entries) and must not revive a
 * description whose release has begun. 1 if it took one. */
int vibeos_file_try_get(vibeos_file_t *f);

/* A directory renamed: every open description whose path is `from` or inside it
 * remembers the same thing under `to` - its path is how a description is walked
 * again (fchdir, the *at calls, fstat). Both absolute; the mount is the same, so
 * where the path inside the mount starts does not move. */
void vibeos_file_paths_moved(const char *from, const char *to);
int vibeos_file_paths_fit(const char *from, const char *to);   /* 0: one would be too long */

/* Called with every description whose last reference has gone, before its type's
 * release and before the slot can be handed out again: whoever keeps pointers
 * without references forgets them here. Two hooks at most, one a
 * personality. */
void vibeos_file_on_release(void (*fn)(vibeos_file_t *f));

/* What a close does whether or not the description lives on - POSIX's record
 * locks and a message queue's notification go - for every way a descriptor of
 * the calling process is closed: close, close-on-exec, NtClose (#260, #261).
 * Supplied by the Linux personality; one hook. vibeos_file_closed runs it. */
void vibeos_file_on_close(void (*fn)(const vibeos_file_t *f));
void vibeos_file_closed(const vibeos_file_t *f);

uint32_t vibeos_file_in_use(void);

#endif
