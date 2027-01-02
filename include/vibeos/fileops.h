/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef VIBEOS_FILEOPS_H
#define VIBEOS_FILEOPS_H

/* The file types a descriptor can name, and how each is opened (docs/abi/ A3).
 *
 * One operations table per type - regular file, directory, pipe end, socket,
 * console - so read, write, lseek, fstat, ioctl and getdents dispatch by type.
 * They used to be `if` chains in each syscall, which is how a pipe descriptor
 * came to fstat as a regular file and a socket as a character device.
 *
 * Written against the kernel services (vibeos/ksvc.h) and not against any one
 * personality, in kernel/abi/files/: Linux uses them today and a Windows
 * personality is meant to use the same ones. The errors they return are the
 * kernel's, which are numbered as Linux's (vibeos/abi_linux.h); a personality with
 * other numbers translates at its boundary, as Linux's sigset numbering is
 * translated at its own. */

#include <stdint.h>

#include "vibeos/file.h"
#include "vibeos/fdtable.h"

/* The requests the console's ioctl answers, numbered as Linux's TIOCGPGRP and
 * TIOCSPGRP: the ioctl operation takes the request a Linux program passes, and
 * another personality translates its own into these, as it does open flags. */
#define VIBEOS_IOCTL_GET_PGRP 0x540Fu
#define VIBEOS_IOCTL_SET_PGRP 0x5410u
#define VIBEOS_IOCTL_SCTTY 0x540Eu   /* TIOCSCTTY: this terminal, for this session */
#define VIBEOS_IOCTL_NOTTY 0x5422u   /* TIOCNOTTY: give it up                      */
#define VIBEOS_IOCTL_GSID 0x5429u    /* TIOCGSID: whose it is                      */
#define VIBEOS_IOCTL_GPTN 0x80045430u    /* TIOCGPTN: a master's slave number       */
#define VIBEOS_IOCTL_SPTLCK 0x40045431u  /* TIOCSPTLCK: lock or unlock the slave    */
#define VIBEOS_IOCTL_PKT 0x5420u         /* TIOCPKT: packet mode, on or off (an int) */
#define VIBEOS_IOCTL_GPKT 0x80045438u    /* TIOCGPKT: is it on?                      */
#define VIBEOS_IOCTL_GPTPEER 0x5441u     /* TIOCGPTPEER: the slave, by its master    */
/* And a disk's (F3 step 4), as e2fsprogs asks them. */
#define VIBEOS_IOCTL_BLKROGET 0x125Eu        /* read-only? an int                  */
#define VIBEOS_IOCTL_BLKRRPART 0x125Fu       /* read the partition table again     */
#define VIBEOS_IOCTL_BLKGETSIZE 0x1260u      /* size in sectors, a long            */
#define VIBEOS_IOCTL_BLKFLSBUF 0x1261u       /* write out what is buffered         */
#define VIBEOS_IOCTL_BLKSSZGET 0x1268u       /* logical sector size, an int        */
#define VIBEOS_IOCTL_BLKGETSIZE64 0x80081272u   /* size in bytes, a u64           */
/* An input device's: these two take a number where their encoding says a pointer. */
#define VIBEOS_IOCTL_EVIOCGRAB 0x40044590u
#define VIBEOS_IOCTL_EVIOCREVOKE 0x40044591u
#define VIBEOS_IOCTL_BLKPBSZGET 0x127Bu      /* physical sector size, an int       */

extern const vibeos_file_ops_t vibeos_fops_regular;
/* An O_PATH description of a file: what it names can be asked about, and
 * nothing can be read, written, mapped or cut through it (issue #179). */
extern const vibeos_file_ops_t vibeos_fops_path;
extern const vibeos_file_ops_t vibeos_fops_dir;
extern const vibeos_file_ops_t vibeos_fops_pipe;
/* A write into what nobody will read: SIGPIPE for the caller, where its personality has
 * such a thing. */
void vibeos_files_sigpipe(void);
extern const vibeos_file_ops_t vibeos_fops_socket;
extern const vibeos_file_ops_t vibeos_fops_console;
extern const vibeos_file_ops_t vibeos_fops_pidfd;
extern const vibeos_file_ops_t vibeos_fops_chrdev;
extern const vibeos_file_ops_t vibeos_fops_blkdev;
extern const vibeos_file_ops_t vibeos_fops_eventfd;
extern const vibeos_file_ops_t vibeos_fops_timerfd;
extern const vibeos_file_ops_t vibeos_fops_evdev;
extern const vibeos_file_ops_t vibeos_fops_drm;

/* An event counter (docs/abi/ L4 step 2): `count` to start from, and with
 * VIBEOS_EVENT_SEMAPHORE a read takes one at a time instead of all of it.
 * NULL if the table is full. */
#define VIBEOS_EVENT_SEMAPHORE 0x1u
vibeos_file_t *vibeos_open_eventfd(uint64_t count, uint32_t event_flags, uint32_t flags);

/* A timer (docs/abi/ L4 step 3), in clock ticks: `clock` is kept only to be
 * reported. Set arms it to expire at tick `next` (0 disarms) and every
 * `interval` after, clears the count of unread expiries, and hands back what
 * was left and the period it had; get reads both. NULL if the table is full. */
vibeos_file_t *vibeos_open_timerfd(int32_t clock, uint32_t flags);
void vibeos_timerfd_set(vibeos_file_t *f, uint64_t next, uint64_t interval, uint64_t *old_left,
                        uint64_t *old_interval);
void vibeos_timerfd_get(vibeos_file_t *f, uint64_t *left, uint64_t *interval);

/* What a character device node opens as, by its number (vibeos/devfs.h): the
 * console for a terminal, a description of its own for null, zero, full and
 * the random devices. -ENXIO for a number with no driver, -ENFILE when the
 * table is full; *err is 0 otherwise. */
vibeos_file_t *vibeos_open_chrdev(uint32_t rdev, uint32_t flags, long *err);
/* An input device (kernel/abi/files/evdev.c), from the same place. */
vibeos_file_t *vibeos_open_evdev(uint32_t rdev, uint32_t flags, long *err);
/* And the screen (kernel/abi/files/drm.c); whether there is a cardN, and how many
 * pages the programs' buffers have now. */
vibeos_file_t *vibeos_open_drm(uint32_t rdev, uint32_t flags, long *err);
int vibeos_drm_present(uint32_t n);
/* A buffer of a card's client as a description of its own, and back: a handle for
 * `card`'s client to the buffer a description is, whoever made it (PRIME). */
extern const vibeos_file_ops_t vibeos_fops_dmabuf;
vibeos_file_t *vibeos_drm_export(vibeos_file_t *card, uint32_t handle, uint32_t flags, long *err);
long vibeos_drm_import(vibeos_file_t *card, const vibeos_file_t *buffer);
/* The handle that will be, one or more; -EINVAL for no buffer. */
long vibeos_drm_handle_of(const vibeos_file_t *buffer);
uint32_t vibeos_drm_pages(void);

/* What a block device node opens as: the whole disk with that number
 * (ks_disk_*, F3 step 4). -ENXIO for a number no disk has, -EBUSY for a writer
 * of a disk the kernel is using, -ENFILE when the table is full. */
vibeos_file_t *vibeos_open_blkdev(uint32_t rdev, uint32_t flags, long *err);
/* Tells /dev which disks there are; with the other files' reset. */
void vibeos_blkdev_reset(void);
/* The disk (a ks_disk index) and first sector of the device /dev calls `name`
 * - "vda3", "sda" - for a mount given a device's path. -1 if there is none. */
int vibeos_blkdev_find(const char *name, uint32_t *disk, uint64_t *first);
/* Every disk's partition table is read again at the next question: for a
 * writer that does not go through a block device - the kernel's own table
 * writer (M-294). A write through a block device does this by itself. */
void vibeos_blkdev_forget_tables(void);

/* Pseudo-terminals (kernel/abi/files/pty.c, docs/shell/s1.md step 4). */
extern const vibeos_file_ops_t vibeos_fops_ptmx;
extern const vibeos_file_ops_t vibeos_fops_pts;
vibeos_file_t *vibeos_pty_open_master(uint32_t flags, long *err);
vibeos_file_t *vibeos_pty_open_slave(uint32_t n, uint32_t flags, uint32_t rdev, long *err);
/* The slave of an open master, opened without its name (TIOCGPTPEER). */
vibeos_file_t *vibeos_pty_open_peer(const vibeos_file_t *master, uint32_t flags, long *err);
uint32_t vibeos_pty_master_pending(const vibeos_file_t *f);
void vibeos_pty_reset(void);

/* A description naming a process (L2 step 5): its pid and the tenancy of its
 * slot, so that a reused pid is not it. NULL if the table is full. */
vibeos_file_t *vibeos_open_pidfd(uint32_t pid, uint32_t seq, uint32_t flags);
/* The slot of the process a pidfd names, under the scheduler's lock, or -1
 * once it has been reaped. */
int vibeos_pidfd_slot(const vibeos_file_t *f);

/* What vibeos_open_path needs the walk to have done for `flags` (VIBEOS_O_*):
 * VIBEOS_PATH_* flags for vibeos_path_walk. */
uint32_t vibeos_open_walk_flags(uint32_t flags);

/* A walked path (vibeos/path.h, walked with vibeos_open_walk_flags): a directory
 * or a regular file, one reference. `mode` is the permission bits a created
 * file gets, the caller's umask already applied.
 *
 * The flags mean what Linux means by them: O_CREAT makes the file now, O_EXCL
 * refuses an existing one, O_TRUNC empties it, O_APPEND writes at its end,
 * O_RDWR reads and writes. Opening to write on a filesystem that writes
 * nothing is EROFS. 0 and a negated errno in *err otherwise. */
/* A description's offset, taken in turn: what read, write and seek take, for a
 * personality that moves it itself (getdents, NtReadFile at an offset). */
void vibeos_file_pos_take(vibeos_file_t *f);
void vibeos_file_pos_give(vibeos_file_t *f);
vibeos_file_t *vibeos_open_path(const vibeos_path_t *w, uint32_t flags, uint32_t mode,
                                long *err);

/* A new pipe made by process `owner` (0: the kernel): its read end and its
 * write end, one reference each. 0, -EMFILE past the process's share of the
 * pipes, -ENFILE when there are none, -ENOMEM. */
/* `uid` is the user the pipe is charged to (M-218), 0 for nobody's budget. */
/* The caller's user, for vibeos_file_set_charge. */
uint32_t vibeos_files_charge(void);

/* What a user may hold of a machine-wide pool: vibeos_share_refused. */
#include "vibeos/share.h"

int vibeos_open_pipe(uint32_t flags, uint32_t owner, uint32_t uid, vibeos_file_t **rd, vibeos_file_t **wr);

/* A description for a socket the network stack already made; its tenancy is
 * taken now, so a later wait can tell the socket from a successor (M-020). */
vibeos_file_t *vibeos_open_socket(int sock);

/* Descriptors 0, 1 and 2 of a fresh table: one console description, three
 * references. 0, or -1. */
int vibeos_files_std_console(vibeos_fdtable_t *t);

/* Whether the socket a description was opened on is still that socket - not
 * closed under it, not a successor in its slot (M-020). Its index, or -1. */
int vibeos_sockfile_stable(const vibeos_file_t *f);

/* Sockets. A new IP one of `kind` (VIBEOS_INET_SOCK_*) owned by process `owner`,
 * or -EAFNOSUPPORT, -ENOBUFS, -ENFILE in *err. What it does is its type's
 * sockops (vibeos/sockops.h): the calls that wait - connect, accept, the reads -
 * wait there, with the socket's tenancy re-checked on every pass, so a
 * personality only translates addresses. */
vibeos_file_t *vibeos_sockfile_create(int kind, uint32_t owner, long *err);

/* Local sockets (unixsock.c, docs/abi/ L5): a new one of `type`
 * (VIBEOS_SOCK_STREAM or _DGRAM) with description flags `flags`, or two
 * connected to each other. A pathname a personality binds or connects to is
 * absolute, and for a bind the personality has made its socket node. */
extern const vibeos_file_ops_t vibeos_fops_unix;
vibeos_file_t *vibeos_unix_create(int type, uint32_t flags, long *err);
long vibeos_unix_pair(int type, uint32_t flags, vibeos_file_t **a, vibeos_file_t **b);
void vibeos_unix_reset(void);

/* A socket for news of devices that come and go, of which there is none. */
extern const vibeos_file_ops_t vibeos_fops_devnews;
vibeos_file_t *vibeos_devnews_create(int type, uint32_t flags, long *err);

/* A regular file's buffered bytes are committed when its last descriptor goes,
 * and whatever caches a file's contents must forget it then - the exec staging
 * cache, or a rewritten program keeps running as its old self. Registered by the
 * personality that owns the cache. */
void vibeos_files_on_write_back(void (*fn)(void));

/* Console writes whose leading bytes read as NUL: see the console's write. The
 * boot's MUSTBEZERO line reports it. */
extern uint64_t g_ring3_write_nul;

#endif
