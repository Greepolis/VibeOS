/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Linux's structures and numbers against Linux's own headers (docs/abi/ A5,
 * invariant 8).
 *
 * The kernel is freestanding and declares Linux's layouts itself
 * (vibeos/linux_layout.h); the errno values, signal numbers and open flags are
 * the kernel's own, numbered as Linux's (abi_linux.h, file.h). A copy of an ABI
 * is exactly as right as whoever typed it, and a host test written by the same
 * hand can only agree with it - CLAUDE.md's rule about fixtures this project
 * writes. So this file compiles against the host's uapi headers, the one
 * artefact neither side controls, and compares: every field's offset and size,
 * every structure's size, every constant's value.
 *
 * check-linux-layout.py fails the build when the header declares a field or a
 * constant that is not named here, so the comparison cannot fall behind the
 * declarations.
 *
 * Only on a Linux host: elsewhere (the Windows job) there are no uapi headers,
 * and the test says it was skipped. On Linux the includes are unconditional, so
 * a runner without them fails to build rather than passing having compared
 * nothing. */

#include <stdio.h>
#include <stddef.h>

int test_linux_layout(void);

#if !defined(__linux__)

int test_linux_layout(void) {
    printf("linux_layout: skipped - no Linux uapi headers on this host\n");
    return 0;
}

#else

#include <asm/stat.h>
#include <asm/signal.h>
#include <asm/sigcontext.h>
#include <asm/ucontext.h>
#include <asm/siginfo.h>
#include <linux/posix_acl.h>
#include <linux/kd.h>
#include <drm/drm.h>
#include <drm/drm_fourcc.h>
#include <linux/dma-buf.h>
#include <linux/posix_acl_xattr.h>
#include <linux/signal.h>
#include <linux/times.h>
#include <linux/pidfd.h>
#include <linux/random.h>
#include <linux/reboot.h>
#include <asm/ioctls.h>
#include <asm/termbits.h>
#include <asm/termios.h>
#include <asm/mman.h>
#include <linux/mman.h>
#include <linux/mount.h>
#include <linux/memfd.h>
#include <linux/ipc.h>
#include <linux/msg.h>
#include <linux/sem.h>
#include <linux/shm.h>
#include <linux/mqueue.h>
#include <linux/limits.h>
#include <asm/prctl.h>
#include <linux/time_types.h>
#include <linux/time.h>
#include <linux/timex.h>
#include <linux/utsname.h>
#include <linux/sysinfo.h>
#include <linux/in.h>
#include <linux/sockios.h>
#include <linux/un.h>
#include <linux/netlink.h>
#include <linux/tcp.h>
#include <asm/socket.h>
#include <linux/uio.h>
#include <linux/resource.h>
#include <linux/errno.h>
#include <linux/fcntl.h>
#include <linux/fs.h>
#include <linux/futex.h>
#include <linux/sched/types.h>
#include <linux/ioprio.h>
#include <linux/membarrier.h>
#include <linux/prctl.h>
#include <linux/sched.h>
#include <linux/wait.h>
#include <linux/close_range.h>
#include <linux/falloc.h>
#include <linux/fadvise.h>
#include <linux/stat.h>
#include <linux/openat2.h>
#include <linux/utime.h>
#include <asm/statfs.h>
#include <asm/poll.h>
#include <linux/posix_types.h>
#include <linux/eventfd.h>
#include <linux/timerfd.h>
#include <linux/signalfd.h>
#include <linux/eventpoll.h>
#include <linux/inotify.h>
#include <linux/xattr.h>
#include <linux/kd.h>
#include <linux/limits.h>
#include <string.h>

#include "vibeos/linux_layout.h"
#include "vibeos/abi_linux.h"
#include "vibeos/file.h"
#include "vibeos/fdtable.h"
#include "vibeos/fileops.h"
#include "vibeos/tty.h"
#include "vibeos/evdev.h"
#include "vibeos/procstate.h"
#include "linux_layout_libc.h"

static int g_fail;
static int g_checked;

static void expect(int ok, const char *what) {
    g_checked++;
    if (!ok) {
        printf("FAIL:linux_layout %s\n", what);
        g_fail = 1;
    }
}

#define SIZE(ours, theirs) \
    expect(sizeof(ours) == sizeof(theirs), "sizeof " #ours " is sizeof " #theirs)

/* A field of ours against Linux's, under Linux's name - or, for padding whose
 * Linux name is reserved to the implementation, under that name. */
#define FIELD2(ours, theirs, f, tf) do { \
        expect(offsetof(ours, f) == offsetof(theirs, tf), \
               #ours "." #f " is at " #theirs "." #tf "'s offset"); \
        expect(sizeof(((ours *)0)->f) == sizeof(((theirs *)0)->tf), \
               #ours "." #f " is " #theirs "." #tf "'s size"); \
    } while (0)
#define FIELD(ours, theirs, f) FIELD2(ours, theirs, f, f)

/* Padding Linux leaves without a name: ours ends exactly where Linux's next
 * field starts. */
#define PAD(ours, f, theirs, next) \
    expect(offsetof(ours, f) + sizeof(((ours *)0)->f) == offsetof(theirs, next), \
           #ours "." #f " ends where " #theirs "." #next " starts")

/* Our last field is everything after the fields we name: it ends where Linux's
 * structure ends, whatever Linux has since put inside it. */
#define TAIL(ours, theirs, f) \
    expect(offsetof(ours, f) + sizeof(((ours *)0)->f) == sizeof(theirs), \
           #ours "." #f " runs to the end of " #theirs)

#define CONST(ours, theirs) \
    expect((long long)(ours) == (long long)(theirs), #ours " is " #theirs)

/* The C library's answer, for what uapi does not export. */
static void libc_field(size_t off, size_t size, int has_size, const char *field,
                       const char *what) {
    size_t loff = 0, lsize = 0;
    int ok = linux_libc_dirent64(field, &loff, &lsize) == 0 && off == loff &&
             (!has_size || size == lsize);
    expect(ok, what);
}
#define LIBC_FIELD(ours, f) \
    libc_field(offsetof(ours, f), sizeof(((ours *)0)->f), 1, #f, #ours "." #f " is struct dirent64's")
#define LIBC_OFFSET(ours, f) \
    libc_field(offsetof(ours, f), 0, 0, #f, #ours "." #f " starts where struct dirent64's does")

static void libc_const(long long ours, const char *theirs, const char *what) {
    long long v = 0;
    expect(linux_libc_const(theirs, &v) == 0 && v == ours, what);
}
#define LIBC_CONST(ours, theirs) libc_const((long long)(ours), theirs, #ours " is the C library's " theirs)

/* One of the C library's socket structures (docs/abi/ L5): a field, the size,
 * padding it leaves unnamed (ours ends where its next field starts), and a
 * last field of ours that runs to the end of its structure. */
static void libc_sfield(size_t off, size_t size, const char *st, const char *field, int how,
                        const char *what) {
    size_t loff = 0, lsize = 0, eoff = 0, esize = 0;
    int ok;

    if (how == 0) {
        ok = linux_libc_sfield(st, field, &loff, &lsize) == 0 && off == loff && size == lsize;
    } else if (how == 1) {
        ok = linux_libc_sfield(st, "", &eoff, &esize) == 0 && size == esize;
    } else if (how == 2) {
        ok = linux_libc_sfield(st, field, &loff, &lsize) == 0 && off + size == loff;
    } else {
        ok = linux_libc_sfield(st, "", &eoff, &esize) == 0 && off + size == esize;
    }
    expect(ok, what);
}
#define LIBC_SFIELD(ours, st, f) \
    libc_sfield(offsetof(ours, f), sizeof(((ours *)0)->f), #st, #f, 0, #ours "." #f " is struct " #st "'s")
#define LIBC_SFIELD2(ours, f, st, theirs) \
    libc_sfield(offsetof(ours, f), sizeof(((ours *)0)->f), #st, #theirs, 0, #ours "." #f " is struct " #st "'s " #theirs)
#define LIBC_SIZE(ours, st) libc_sfield(0, sizeof(ours), #st, "", 1, "sizeof " #ours " is struct " #st "'s")
#define LIBC_SPAD(ours, f, st, next) \
    libc_sfield(offsetof(ours, f), sizeof(((ours *)0)->f), #st, #next, 2, #ours "." #f " ends where " #next " starts")
#define LIBC_STAIL(ours, st, f) \
    libc_sfield(offsetof(ours, f), sizeof(((ours *)0)->f), #st, "", 3, #ours "." #f " runs to the end of struct " #st)

/* struct linux_dirent, the record of the getdents call before getdents64, is
 * declared by nobody: Linux keeps it to itself and no C library has used the
 * call in years. So the host's kernel is asked to list "/" with it and the
 * answer is read through our structure. If a field of ours were misplaced the
 * records would not chain - each one's length is where the next begins - and
 * "." and ".." would not be found with an inode and a directory's type in the
 * record's last byte. */
static int host_dirent_agrees(void) {
    static unsigned char buf[8192];
    long n = linux_host_getdents(buf, sizeof(buf)), off = 0;
    int dot = 0, dotdot = 0;

    if (n <= 0) {
        return 0;
    }
    while (off < n) {
        const linux_dirent_t *d = (const linux_dirent_t *)(const void *)(buf + off);
        size_t max, len;
        unsigned char type;

        if (d->d_reclen < offsetof(linux_dirent_t, d_name) + 2u || (d->d_reclen & 7u) != 0u ||
            off + (long)d->d_reclen > n) {
            return 0;
        }
        max = d->d_reclen - offsetof(linux_dirent_t, d_name) - 1u;
        for (len = 0; len < max && d->d_name[len]; len++) {
        }
        type = buf[off + d->d_reclen - 1];
        if (len == max || d->d_ino == 0u || d->d_off == 0u) {
            return 0;
        }
        if (strcmp(d->d_name, ".") == 0 && (type == 4u || type == 0u)) {
            dot = 1;
        }
        if (strcmp(d->d_name, "..") == 0 && (type == 4u || type == 0u)) {
            dotdot = 1;
        }
        off += d->d_reclen;
    }
    return dot && dotdot;
}
#define HOST_FIELD(ours, f) \
    expect(host_agrees, #ours "." #f " is where the host's kernel puts it")

int test_linux_layout(void) {
    int host_agrees = host_dirent_agrees();
    g_fail = 0;
    g_checked = 0;

    /* ---- structures ---- */
    /* what stat, fstat and newfstatat fill */
    SIZE(linux_stat_t, struct stat);
    FIELD(linux_stat_t, struct stat, st_dev);
    FIELD(linux_stat_t, struct stat, st_ino);
    FIELD(linux_stat_t, struct stat, st_nlink);
    FIELD(linux_stat_t, struct stat, st_mode);
    FIELD(linux_stat_t, struct stat, st_uid);
    FIELD(linux_stat_t, struct stat, st_gid);
    FIELD2(linux_stat_t, struct stat, pad0, __pad0);
    FIELD(linux_stat_t, struct stat, st_rdev);
    FIELD(linux_stat_t, struct stat, st_size);
    FIELD(linux_stat_t, struct stat, st_blksize);
    FIELD(linux_stat_t, struct stat, st_blocks);
    FIELD(linux_stat_t, struct stat, st_atime);
    FIELD(linux_stat_t, struct stat, st_atime_nsec);
    FIELD(linux_stat_t, struct stat, st_mtime);
    FIELD(linux_stat_t, struct stat, st_mtime_nsec);
    FIELD(linux_stat_t, struct stat, st_ctime);
    FIELD(linux_stat_t, struct stat, st_ctime_nsec);
    FIELD2(linux_stat_t, struct stat, unused, __unused);

    /* clock_gettime, nanosleep, utimensat */
    SIZE(linux_timespec_t, struct __kernel_timespec);
    FIELD(linux_timespec_t, struct __kernel_timespec, tv_sec);
    FIELD(linux_timespec_t, struct __kernel_timespec, tv_nsec);

    /* uname */
    SIZE(linux_utsname_t, struct new_utsname);
    FIELD(linux_utsname_t, struct new_utsname, sysname);
    FIELD(linux_utsname_t, struct new_utsname, nodename);
    FIELD(linux_utsname_t, struct new_utsname, release);
    FIELD(linux_utsname_t, struct new_utsname, version);
    FIELD(linux_utsname_t, struct new_utsname, machine);
    FIELD(linux_utsname_t, struct new_utsname, domainname);

    /* sysinfo */
    SIZE(linux_sysinfo_t, struct sysinfo);
    FIELD(linux_sysinfo_t, struct sysinfo, uptime);
    FIELD(linux_sysinfo_t, struct sysinfo, loads);
    FIELD(linux_sysinfo_t, struct sysinfo, totalram);
    FIELD(linux_sysinfo_t, struct sysinfo, freeram);
    FIELD(linux_sysinfo_t, struct sysinfo, sharedram);
    FIELD(linux_sysinfo_t, struct sysinfo, bufferram);
    FIELD(linux_sysinfo_t, struct sysinfo, totalswap);
    FIELD(linux_sysinfo_t, struct sysinfo, freeswap);
    FIELD(linux_sysinfo_t, struct sysinfo, procs);
    FIELD(linux_sysinfo_t, struct sysinfo, pad);
    FIELD(linux_sysinfo_t, struct sysinfo, totalhigh);
    FIELD(linux_sysinfo_t, struct sysinfo, freehigh);
    FIELD(linux_sysinfo_t, struct sysinfo, mem_unit);

    /* bind, connect, accept and the rest of the socket calls */
    SIZE(linux_sockaddr_in_t, struct sockaddr_in);
    FIELD(linux_sockaddr_in_t, struct sockaddr_in, sin_family);
    FIELD(linux_sockaddr_in_t, struct sockaddr_in, sin_port);
    FIELD(linux_sockaddr_in_t, struct sockaddr_in, sin_addr);
    FIELD(linux_sockaddr_in_t, struct sockaddr_in, sin_zero);

    /* readv and writev */
    SIZE(linux_iovec_t, struct iovec);
    FIELD(linux_iovec_t, struct iovec, iov_base);
    FIELD(linux_iovec_t, struct iovec, iov_len);

    /* a time inside statx's answer */
    SIZE(linux_statx_timestamp_t, struct statx_timestamp);
    FIELD(linux_statx_timestamp_t, struct statx_timestamp, tv_sec);
    FIELD(linux_statx_timestamp_t, struct statx_timestamp, tv_nsec);
    FIELD2(linux_statx_timestamp_t, struct statx_timestamp, pad, __reserved);

    /* statx */
    SIZE(linux_statx_t, struct statx);
    FIELD(linux_statx_t, struct statx, stx_mask);
    FIELD(linux_statx_t, struct statx, stx_blksize);
    FIELD(linux_statx_t, struct statx, stx_attributes);
    FIELD(linux_statx_t, struct statx, stx_nlink);
    FIELD(linux_statx_t, struct statx, stx_uid);
    FIELD(linux_statx_t, struct statx, stx_gid);
    FIELD(linux_statx_t, struct statx, stx_mode);
    FIELD2(linux_statx_t, struct statx, spare0, __spare0);
    FIELD(linux_statx_t, struct statx, stx_ino);
    FIELD(linux_statx_t, struct statx, stx_size);
    FIELD(linux_statx_t, struct statx, stx_blocks);
    FIELD(linux_statx_t, struct statx, stx_attributes_mask);
    FIELD(linux_statx_t, struct statx, stx_atime);
    FIELD(linux_statx_t, struct statx, stx_btime);
    FIELD(linux_statx_t, struct statx, stx_ctime);
    FIELD(linux_statx_t, struct statx, stx_mtime);
    FIELD(linux_statx_t, struct statx, stx_rdev_major);
    FIELD(linux_statx_t, struct statx, stx_rdev_minor);
    FIELD(linux_statx_t, struct statx, stx_dev_major);
    FIELD(linux_statx_t, struct statx, stx_dev_minor);
    TAIL(linux_statx_t, struct statx, rest);

    /* statfs and fstatfs */
    SIZE(linux_statfs_t, struct statfs);
    FIELD(linux_statfs_t, struct statfs, f_type);
    FIELD(linux_statfs_t, struct statfs, f_bsize);
    FIELD(linux_statfs_t, struct statfs, f_blocks);
    FIELD(linux_statfs_t, struct statfs, f_bfree);
    FIELD(linux_statfs_t, struct statfs, f_bavail);
    FIELD(linux_statfs_t, struct statfs, f_files);
    FIELD(linux_statfs_t, struct statfs, f_ffree);
    FIELD(linux_statfs_t, struct statfs, f_fsid);
    FIELD(linux_statfs_t, struct statfs, f_namelen);
    FIELD(linux_statfs_t, struct statfs, f_frsize);
    FIELD(linux_statfs_t, struct statfs, f_flags);
    FIELD(linux_statfs_t, struct statfs, f_spare);

    /* openat2's argument */
    SIZE(linux_open_how_t, struct open_how);
    FIELD(linux_open_how_t, struct open_how, flags);
    FIELD(linux_open_how_t, struct open_how, mode);
    FIELD(linux_open_how_t, struct open_how, resolve);

    /* utime */
    SIZE(linux_utimbuf_t, struct utimbuf);
    FIELD(linux_utimbuf_t, struct utimbuf, actime);
    FIELD(linux_utimbuf_t, struct utimbuf, modtime);

    /* utimes, futimesat, gettimeofday */
    SIZE(linux_timeval_t, struct __kernel_old_timeval);
    FIELD(linux_timeval_t, struct __kernel_old_timeval, tv_sec);
    FIELD(linux_timeval_t, struct __kernel_old_timeval, tv_usec);

    CONST(LINUX_AT_EACCESS, AT_EACCESS);
    CONST(LINUX_AT_SYMLINK_FOLLOW, AT_SYMLINK_FOLLOW);
    CONST(LINUX_AT_NO_AUTOMOUNT, AT_NO_AUTOMOUNT);
    CONST(LINUX_AT_STATX_SYNC_TYPE, AT_STATX_SYNC_TYPE);
    LIBC_CONST(LINUX_R_OK, "R_OK");
    LIBC_CONST(LINUX_W_OK, "W_OK");
    LIBC_CONST(LINUX_X_OK, "X_OK");
    CONST(LINUX_RENAME_NOREPLACE, RENAME_NOREPLACE);
    CONST(LINUX_RENAME_EXCHANGE, RENAME_EXCHANGE);
    CONST(LINUX_RENAME_WHITEOUT, RENAME_WHITEOUT);
    CONST(LINUX_STATX_BASIC_STATS, STATX_BASIC_STATS);
    CONST(LINUX_STATX_RESERVED, STATX__RESERVED);
    LIBC_CONST(LINUX_UTIME_NOW, "UTIME_NOW");
    LIBC_CONST(LINUX_UTIME_OMIT, "UTIME_OMIT");
    CONST(LINUX_OPEN_VALID, O_ACCMODE | O_CREAT | O_EXCL | O_NOCTTY | O_TRUNC | O_APPEND | O_NONBLOCK |
                            O_DSYNC | FASYNC | O_DIRECT | O_LARGEFILE | O_DIRECTORY | O_NOFOLLOW |
                            O_NOATIME | O_CLOEXEC | O_SYNC | O_PATH | O_TMPFILE);
    CONST(LINUX_RESOLVE_NO_XDEV, RESOLVE_NO_XDEV);
    CONST(LINUX_RESOLVE_NO_MAGICLINKS, RESOLVE_NO_MAGICLINKS);
    CONST(LINUX_RESOLVE_NO_SYMLINKS, RESOLVE_NO_SYMLINKS);
    CONST(LINUX_RESOLVE_BENEATH, RESOLVE_BENEATH);
    CONST(LINUX_RESOLVE_IN_ROOT, RESOLVE_IN_ROOT);
    CONST(LINUX_RESOLVE_CACHED, RESOLVE_CACHED);
    LIBC_CONST(LINUX_ST_RDONLY, "ST_RDONLY");
    LIBC_CONST(LINUX_ST_NOSUID, "ST_NOSUID");
    LIBC_CONST(LINUX_ST_NODEV, "ST_NODEV");
    LIBC_CONST(LINUX_ST_NOEXEC, "ST_NOEXEC");
    CONST(LINUX_MS_RDONLY, MS_RDONLY);
    CONST(LINUX_MS_NOSUID, MS_NOSUID);
    CONST(LINUX_MS_NODEV, MS_NODEV);
    CONST(LINUX_MS_NOEXEC, MS_NOEXEC);
    CONST(LINUX_MS_REMOUNT, MS_REMOUNT);
    CONST(LINUX_MS_SILENT, MS_SILENT);
    CONST(LINUX_MS_MGC_VAL, MS_MGC_VAL);
    CONST(LINUX_MS_MGC_MSK, MS_MGC_MSK);
    LIBC_CONST(LINUX_MNT_FORCE, "MNT_FORCE");
    LIBC_CONST(LINUX_MNT_DETACH, "MNT_DETACH");
    LIBC_CONST(LINUX_MNT_EXPIRE, "MNT_EXPIRE");
    LIBC_CONST(LINUX_UMOUNT_NOFOLLOW, "UMOUNT_NOFOLLOW");
    LIBC_CONST(VIBEOS_S_ISUID, "S_ISUID");
    LIBC_CONST(VIBEOS_S_ISGID, "S_ISGID");
    LIBC_CONST(VIBEOS_S_ISVTX, "S_ISVTX");

    /* fcntl's record locks */
    SIZE(linux_flock_t, struct flock);
    FIELD(linux_flock_t, struct flock, l_type);
    FIELD(linux_flock_t, struct flock, l_whence);
    FIELD(linux_flock_t, struct flock, l_start);
    FIELD(linux_flock_t, struct flock, l_len);
    FIELD(linux_flock_t, struct flock, l_pid);

    /* getdents, whose record no header has: the host's kernel is asked */
    HOST_FIELD(linux_dirent_t, d_ino);
    HOST_FIELD(linux_dirent_t, d_off);
    HOST_FIELD(linux_dirent_t, d_reclen);
    HOST_FIELD(linux_dirent_t, d_name);

    /* the locks that belong to an open file, and what a lock may be */
    CONST(LINUX_F_OFD_GETLK, F_OFD_GETLK);
    CONST(LINUX_F_OFD_SETLK, F_OFD_SETLK);
    CONST(LINUX_F_OFD_SETLKW, F_OFD_SETLKW);
    CONST(LINUX_F_RDLCK, F_RDLCK);
    CONST(LINUX_F_WRLCK, F_WRLCK);
    CONST(LINUX_F_UNLCK, F_UNLCK);
    CONST(LINUX_LOCK_SH, LOCK_SH);
    CONST(LINUX_LOCK_EX, LOCK_EX);
    CONST(LINUX_LOCK_NB, LOCK_NB);
    CONST(LINUX_LOCK_UN, LOCK_UN);
    CONST(LINUX_XATTR_CREATE, XATTR_CREATE);
    CONST(LINUX_XATTR_REPLACE, XATTR_REPLACE);
    CONST(LINUX_XATTR_NAME_MAX, XATTR_NAME_MAX);
    CONST(LINUX_XATTR_SIZE_MAX, XATTR_SIZE_MAX);
    CONST(LINUX_POSIX_ACL_XATTR_VERSION, POSIX_ACL_XATTR_VERSION);
    CONST(LINUX_ACL_USER_OBJ, ACL_USER_OBJ);
    CONST(LINUX_ACL_USER, ACL_USER);
    CONST(LINUX_ACL_GROUP_OBJ, ACL_GROUP_OBJ);
    CONST(LINUX_ACL_GROUP, ACL_GROUP);
    CONST(LINUX_ACL_MASK, ACL_MASK);
    CONST(LINUX_ACL_OTHER, ACL_OTHER);
    CONST(LINUX_ACL_ENTRY_SIZE, sizeof(struct posix_acl_xattr_entry));
    LIBC_CONST(LINUX_DT_LNK, "DT_LNK");
    CONST(VIBEOS_EDEADLK, EDEADLK);
    CONST(VIBEOS_EOVERFLOW, EOVERFLOW);
    CONST(VIBEOS_ESTALE, ESTALE);
    CONST(VIBEOS_ETIMEDOUT, ETIMEDOUT);
    CONST(VIBEOS_EAFNOSUPPORT, EAFNOSUPPORT);

    /* mmap */
    CONST(LINUX_MAP_SHARED, MAP_SHARED);
    CONST(LINUX_MAP_PRIVATE, MAP_PRIVATE);
    CONST(LINUX_MAP_SHARED_VALIDATE, MAP_SHARED_VALIDATE);
    CONST(LINUX_MAP_TYPE, MAP_TYPE);
    CONST(LINUX_MAP_FIXED_NOREPLACE, MAP_FIXED_NOREPLACE);
    CONST(LINUX_MAP_KNOWN, MAP_TYPE | MAP_FIXED | MAP_ANONYMOUS | MAP_32BIT | MAP_GROWSDOWN | MAP_DENYWRITE |
                           MAP_EXECUTABLE | MAP_LOCKED | MAP_NORESERVE | MAP_POPULATE | MAP_NONBLOCK |
                           MAP_STACK | MAP_HUGETLB | MAP_FIXED_NOREPLACE | MAP_UNINITIALIZED |
                           (0x3fu << 26 /* MAP_HUGE_SHIFT: the size, six bits */));
    CONST(LINUX_MAP_LOCKED, MAP_LOCKED);
    CONST(LINUX_MAP_NORESERVE, MAP_NORESERVE);
    CONST(LINUX_MAP_POPULATE, MAP_POPULATE);
    CONST(LINUX_CLOCK_REALTIME, CLOCK_REALTIME);
    CONST(LINUX_CLOCK_MONOTONIC, CLOCK_MONOTONIC);
    CONST(LINUX_CLOCK_BOOTTIME, CLOCK_BOOTTIME);
    CONST(LINUX_TIMER_ABSTIME, TIMER_ABSTIME);
    CONST(LINUX_CLOCK_PROCESS_CPUTIME_ID, CLOCK_PROCESS_CPUTIME_ID);
    CONST(LINUX_CLOCK_THREAD_CPUTIME_ID, CLOCK_THREAD_CPUTIME_ID);
    CONST(LINUX_CLOCK_MONOTONIC_RAW, CLOCK_MONOTONIC_RAW);
    CONST(LINUX_CLOCK_REALTIME_COARSE, CLOCK_REALTIME_COARSE);
    CONST(LINUX_CLOCK_MONOTONIC_COARSE, CLOCK_MONOTONIC_COARSE);
    CONST(LINUX_CLOCK_REALTIME_ALARM, CLOCK_REALTIME_ALARM);
    CONST(LINUX_CLOCK_BOOTTIME_ALARM, CLOCK_BOOTTIME_ALARM);
    CONST(LINUX_CLOCK_TAI, CLOCK_TAI);

    /* Timers (L2 step 3). */
    SIZE(linux_itimerval_t, struct itimerval);
    FIELD(linux_itimerval_t, struct itimerval, it_interval);
    FIELD(linux_itimerval_t, struct itimerval, it_value);
    SIZE(linux_itimerspec_t, struct __kernel_itimerspec);
    FIELD(linux_itimerspec_t, struct __kernel_itimerspec, it_interval);
    FIELD(linux_itimerspec_t, struct __kernel_itimerspec, it_value);
    SIZE(linux_sigevent_t, struct sigevent);
    FIELD(linux_sigevent_t, struct sigevent, sigev_value);
    FIELD(linux_sigevent_t, struct sigevent, sigev_signo);
    FIELD(linux_sigevent_t, struct sigevent, sigev_notify);
    FIELD2(linux_sigevent_t, struct sigevent, notify_tid, sigev_notify_thread_id);
    TAIL(linux_sigevent_t, struct sigevent, rest);
    SIZE(linux_tms_t, struct tms);
    FIELD(linux_tms_t, struct tms, tms_utime);
    FIELD(linux_tms_t, struct tms, tms_stime);
    FIELD(linux_tms_t, struct tms, tms_cutime);
    FIELD(linux_tms_t, struct tms, tms_cstime);
    SIZE(linux_timezone_t, struct timezone);
    FIELD(linux_timezone_t, struct timezone, tz_minuteswest);
    FIELD(linux_timezone_t, struct timezone, tz_dsttime);
    CONST(LINUX_ITIMER_REAL, ITIMER_REAL);
    CONST(LINUX_ITIMER_VIRTUAL, ITIMER_VIRTUAL);
    CONST(LINUX_ITIMER_PROF, ITIMER_PROF);
    CONST(LINUX_SIGEV_SIGNAL, SIGEV_SIGNAL);
    CONST(LINUX_SIGEV_NONE, SIGEV_NONE);
    CONST(LINUX_SIGEV_THREAD, SIGEV_THREAD);
    CONST(LINUX_SIGEV_THREAD_ID, SIGEV_THREAD_ID);
    CONST(LINUX_SI_TIMER, SI_TIMER);
    CONST(VIBEOS_SIGVTALRM, SIGVTALRM);
    CONST(VIBEOS_SIGPROF, SIGPROF);
    CONST(LINUX_MADV_NORMAL, MADV_NORMAL);
    CONST(LINUX_MADV_RANDOM, MADV_RANDOM);
    CONST(LINUX_MADV_SEQUENTIAL, MADV_SEQUENTIAL);
    CONST(LINUX_MADV_WILLNEED, MADV_WILLNEED);
    CONST(LINUX_MADV_DONTNEED, MADV_DONTNEED);
    CONST(LINUX_MADV_FREE, MADV_FREE);
    CONST(LINUX_MADV_DONTDUMP, MADV_DONTDUMP);
    CONST(LINUX_MADV_DODUMP, MADV_DODUMP);
    CONST(LINUX_MADV_COLD, MADV_COLD);
    CONST(LINUX_MADV_PAGEOUT, MADV_PAGEOUT);
    CONST(LINUX_MADV_POPULATE_READ, MADV_POPULATE_READ);
    CONST(LINUX_MADV_POPULATE_WRITE, MADV_POPULATE_WRITE);
    CONST(LINUX_MLOCK_ONFAULT, MLOCK_ONFAULT);
    CONST(LINUX_MCL_CURRENT, MCL_CURRENT);
    CONST(LINUX_MCL_FUTURE, MCL_FUTURE);
    CONST(LINUX_MCL_ONFAULT, MCL_ONFAULT);
    CONST(LINUX_MREMAP_MAYMOVE, MREMAP_MAYMOVE);
    CONST(LINUX_MREMAP_FIXED, MREMAP_FIXED);
    CONST(LINUX_MFD_CLOEXEC, MFD_CLOEXEC);
    CONST(LINUX_MFD_ALLOW_SEALING, MFD_ALLOW_SEALING);
    CONST(LINUX_MFD_NAME_MAX, NAME_MAX - 6);
    CONST(LINUX_MS_ASYNC, MS_ASYNC);
    CONST(LINUX_MS_INVALIDATE, MS_INVALIDATE);
    CONST(LINUX_MS_SYNC, MS_SYNC);
    CONST(VIBEOS_ENODEV, ENODEV);

    /* poll and select */
    SIZE(linux_pollfd_t, struct pollfd);
    FIELD(linux_pollfd_t, struct pollfd, fd);
    FIELD(linux_pollfd_t, struct pollfd, events);
    FIELD(linux_pollfd_t, struct pollfd, revents);
    CONST(LINUX_POLLIN, POLLIN);
    CONST(LINUX_POLLOUT, POLLOUT);
    CONST(LINUX_POLLERR, POLLERR);
    CONST(LINUX_POLLHUP, POLLHUP);
    CONST(LINUX_POLLNVAL, POLLNVAL);
    CONST(LINUX_POLLRDNORM, POLLRDNORM);
    CONST(LINUX_POLLWRNORM, POLLWRNORM);
    CONST(LINUX_POLLPRI, POLLPRI);
    CONST(LINUX_POLLRDBAND, POLLRDBAND);
    CONST(LINUX_POLLWRBAND, POLLWRBAND);
    CONST(LINUX_POLLRDHUP, POLLRDHUP);
    CONST(LINUX_FD_SETSIZE, __FD_SETSIZE);
    SIZE(linux_fd_set_t, __kernel_fd_set);
    FIELD(linux_fd_set_t, __kernel_fd_set, fds_bits);

    /* TCGETS and TCSETS */
    SIZE(linux_termios_t, struct termios);
    FIELD(linux_termios_t, struct termios, c_iflag);
    FIELD(linux_termios_t, struct termios, c_oflag);
    FIELD(linux_termios_t, struct termios, c_cflag);
    FIELD(linux_termios_t, struct termios, c_lflag);
    FIELD(linux_termios_t, struct termios, c_line);
    FIELD(linux_termios_t, struct termios, c_cc);
    SIZE(linux_winsize_t, struct winsize);
    FIELD(linux_winsize_t, struct winsize, ws_row);
    FIELD(linux_winsize_t, struct winsize, ws_col);
    FIELD(linux_winsize_t, struct winsize, ws_xpixel);
    FIELD(linux_winsize_t, struct winsize, ws_ypixel);
    SIZE(linux_drm_version_t, struct drm_version);
    FIELD(linux_drm_version_t, struct drm_version, version_major);
    FIELD(linux_drm_version_t, struct drm_version, version_minor);
    FIELD(linux_drm_version_t, struct drm_version, version_patchlevel);
    PAD(linux_drm_version_t, _pad, struct drm_version, name_len);
    FIELD(linux_drm_version_t, struct drm_version, name_len);
    FIELD(linux_drm_version_t, struct drm_version, name);
    FIELD(linux_drm_version_t, struct drm_version, date_len);
    FIELD(linux_drm_version_t, struct drm_version, date);
    FIELD(linux_drm_version_t, struct drm_version, desc_len);
    FIELD(linux_drm_version_t, struct drm_version, desc);
    SIZE(linux_drm_get_cap_t, struct drm_get_cap);
    FIELD(linux_drm_get_cap_t, struct drm_get_cap, capability);
    FIELD(linux_drm_get_cap_t, struct drm_get_cap, value);
    SIZE(linux_drm_set_client_cap_t, struct drm_set_client_cap);
    FIELD(linux_drm_set_client_cap_t, struct drm_set_client_cap, capability);
    FIELD(linux_drm_set_client_cap_t, struct drm_set_client_cap, value);
    SIZE(linux_drm_modeinfo_t, struct drm_mode_modeinfo);
    FIELD(linux_drm_modeinfo_t, struct drm_mode_modeinfo, clock);
    FIELD(linux_drm_modeinfo_t, struct drm_mode_modeinfo, hdisplay);
    FIELD(linux_drm_modeinfo_t, struct drm_mode_modeinfo, hsync_start);
    FIELD(linux_drm_modeinfo_t, struct drm_mode_modeinfo, hsync_end);
    FIELD(linux_drm_modeinfo_t, struct drm_mode_modeinfo, htotal);
    FIELD(linux_drm_modeinfo_t, struct drm_mode_modeinfo, hskew);
    FIELD(linux_drm_modeinfo_t, struct drm_mode_modeinfo, vdisplay);
    FIELD(linux_drm_modeinfo_t, struct drm_mode_modeinfo, vsync_start);
    FIELD(linux_drm_modeinfo_t, struct drm_mode_modeinfo, vsync_end);
    FIELD(linux_drm_modeinfo_t, struct drm_mode_modeinfo, vtotal);
    FIELD(linux_drm_modeinfo_t, struct drm_mode_modeinfo, vscan);
    FIELD(linux_drm_modeinfo_t, struct drm_mode_modeinfo, vrefresh);
    FIELD(linux_drm_modeinfo_t, struct drm_mode_modeinfo, flags);
    FIELD(linux_drm_modeinfo_t, struct drm_mode_modeinfo, type);
    FIELD(linux_drm_modeinfo_t, struct drm_mode_modeinfo, name);
    SIZE(linux_drm_card_res_t, struct drm_mode_card_res);
    FIELD(linux_drm_card_res_t, struct drm_mode_card_res, fb_id_ptr);
    FIELD(linux_drm_card_res_t, struct drm_mode_card_res, crtc_id_ptr);
    FIELD(linux_drm_card_res_t, struct drm_mode_card_res, connector_id_ptr);
    FIELD(linux_drm_card_res_t, struct drm_mode_card_res, encoder_id_ptr);
    FIELD(linux_drm_card_res_t, struct drm_mode_card_res, count_fbs);
    FIELD(linux_drm_card_res_t, struct drm_mode_card_res, count_crtcs);
    FIELD(linux_drm_card_res_t, struct drm_mode_card_res, count_connectors);
    FIELD(linux_drm_card_res_t, struct drm_mode_card_res, count_encoders);
    FIELD(linux_drm_card_res_t, struct drm_mode_card_res, min_width);
    FIELD(linux_drm_card_res_t, struct drm_mode_card_res, max_width);
    FIELD(linux_drm_card_res_t, struct drm_mode_card_res, min_height);
    FIELD(linux_drm_card_res_t, struct drm_mode_card_res, max_height);
    SIZE(linux_drm_crtc_t, struct drm_mode_crtc);
    FIELD(linux_drm_crtc_t, struct drm_mode_crtc, set_connectors_ptr);
    FIELD(linux_drm_crtc_t, struct drm_mode_crtc, count_connectors);
    FIELD(linux_drm_crtc_t, struct drm_mode_crtc, crtc_id);
    FIELD(linux_drm_crtc_t, struct drm_mode_crtc, fb_id);
    FIELD(linux_drm_crtc_t, struct drm_mode_crtc, x);
    FIELD(linux_drm_crtc_t, struct drm_mode_crtc, y);
    FIELD(linux_drm_crtc_t, struct drm_mode_crtc, gamma_size);
    FIELD(linux_drm_crtc_t, struct drm_mode_crtc, mode_valid);
    FIELD(linux_drm_crtc_t, struct drm_mode_crtc, mode);
    SIZE(linux_drm_get_encoder_t, struct drm_mode_get_encoder);
    FIELD(linux_drm_get_encoder_t, struct drm_mode_get_encoder, encoder_id);
    FIELD(linux_drm_get_encoder_t, struct drm_mode_get_encoder, encoder_type);
    FIELD(linux_drm_get_encoder_t, struct drm_mode_get_encoder, crtc_id);
    FIELD(linux_drm_get_encoder_t, struct drm_mode_get_encoder, possible_crtcs);
    FIELD(linux_drm_get_encoder_t, struct drm_mode_get_encoder, possible_clones);
    SIZE(linux_drm_get_connector_t, struct drm_mode_get_connector);
    FIELD(linux_drm_get_connector_t, struct drm_mode_get_connector, encoders_ptr);
    FIELD(linux_drm_get_connector_t, struct drm_mode_get_connector, modes_ptr);
    FIELD(linux_drm_get_connector_t, struct drm_mode_get_connector, props_ptr);
    FIELD(linux_drm_get_connector_t, struct drm_mode_get_connector, prop_values_ptr);
    FIELD(linux_drm_get_connector_t, struct drm_mode_get_connector, count_modes);
    FIELD(linux_drm_get_connector_t, struct drm_mode_get_connector, count_props);
    FIELD(linux_drm_get_connector_t, struct drm_mode_get_connector, count_encoders);
    FIELD(linux_drm_get_connector_t, struct drm_mode_get_connector, encoder_id);
    FIELD(linux_drm_get_connector_t, struct drm_mode_get_connector, connector_id);
    FIELD(linux_drm_get_connector_t, struct drm_mode_get_connector, connector_type);
    FIELD(linux_drm_get_connector_t, struct drm_mode_get_connector, connector_type_id);
    FIELD(linux_drm_get_connector_t, struct drm_mode_get_connector, connection);
    FIELD(linux_drm_get_connector_t, struct drm_mode_get_connector, mm_width);
    FIELD(linux_drm_get_connector_t, struct drm_mode_get_connector, mm_height);
    FIELD(linux_drm_get_connector_t, struct drm_mode_get_connector, subpixel);
    FIELD(linux_drm_get_connector_t, struct drm_mode_get_connector, pad);
    SIZE(linux_drm_get_plane_res_t, struct drm_mode_get_plane_res);
    FIELD(linux_drm_get_plane_res_t, struct drm_mode_get_plane_res, plane_id_ptr);
    FIELD(linux_drm_get_plane_res_t, struct drm_mode_get_plane_res, count_planes);
    TAIL(linux_drm_get_plane_res_t, struct drm_mode_get_plane_res, _pad);
    SIZE(linux_drm_get_plane_t, struct drm_mode_get_plane);
    FIELD(linux_drm_get_plane_t, struct drm_mode_get_plane, plane_id);
    FIELD(linux_drm_get_plane_t, struct drm_mode_get_plane, crtc_id);
    FIELD(linux_drm_get_plane_t, struct drm_mode_get_plane, fb_id);
    FIELD(linux_drm_get_plane_t, struct drm_mode_get_plane, possible_crtcs);
    FIELD(linux_drm_get_plane_t, struct drm_mode_get_plane, gamma_size);
    FIELD(linux_drm_get_plane_t, struct drm_mode_get_plane, count_format_types);
    FIELD(linux_drm_get_plane_t, struct drm_mode_get_plane, format_type_ptr);
    SIZE(linux_drm_obj_get_properties_t, struct drm_mode_obj_get_properties);
    FIELD(linux_drm_obj_get_properties_t, struct drm_mode_obj_get_properties, props_ptr);
    FIELD(linux_drm_obj_get_properties_t, struct drm_mode_obj_get_properties, prop_values_ptr);
    FIELD(linux_drm_obj_get_properties_t, struct drm_mode_obj_get_properties, count_props);
    FIELD(linux_drm_obj_get_properties_t, struct drm_mode_obj_get_properties, obj_id);
    FIELD(linux_drm_obj_get_properties_t, struct drm_mode_obj_get_properties, obj_type);
    TAIL(linux_drm_obj_get_properties_t, struct drm_mode_obj_get_properties, _pad);
    SIZE(linux_drm_property_enum_t, struct drm_mode_property_enum);
    FIELD(linux_drm_property_enum_t, struct drm_mode_property_enum, value);
    FIELD(linux_drm_property_enum_t, struct drm_mode_property_enum, name);
    SIZE(linux_drm_get_property_t, struct drm_mode_get_property);
    FIELD(linux_drm_get_property_t, struct drm_mode_get_property, values_ptr);
    FIELD(linux_drm_get_property_t, struct drm_mode_get_property, enum_blob_ptr);
    FIELD(linux_drm_get_property_t, struct drm_mode_get_property, prop_id);
    FIELD(linux_drm_get_property_t, struct drm_mode_get_property, flags);
    FIELD(linux_drm_get_property_t, struct drm_mode_get_property, name);
    FIELD(linux_drm_get_property_t, struct drm_mode_get_property, count_values);
    FIELD(linux_drm_get_property_t, struct drm_mode_get_property, count_enum_blobs);
    SIZE(linux_drm_create_dumb_t, struct drm_mode_create_dumb);
    FIELD(linux_drm_create_dumb_t, struct drm_mode_create_dumb, height);
    FIELD(linux_drm_create_dumb_t, struct drm_mode_create_dumb, width);
    FIELD(linux_drm_create_dumb_t, struct drm_mode_create_dumb, bpp);
    FIELD(linux_drm_create_dumb_t, struct drm_mode_create_dumb, flags);
    FIELD(linux_drm_create_dumb_t, struct drm_mode_create_dumb, handle);
    FIELD(linux_drm_create_dumb_t, struct drm_mode_create_dumb, pitch);
    FIELD(linux_drm_create_dumb_t, struct drm_mode_create_dumb, size);
    SIZE(linux_drm_map_dumb_t, struct drm_mode_map_dumb);
    FIELD(linux_drm_map_dumb_t, struct drm_mode_map_dumb, handle);
    FIELD(linux_drm_map_dumb_t, struct drm_mode_map_dumb, pad);
    FIELD(linux_drm_map_dumb_t, struct drm_mode_map_dumb, offset);
    /* a framebuffer, as the first request and the second describe it */
    SIZE(linux_drm_fb_cmd_t, struct drm_mode_fb_cmd);
    FIELD(linux_drm_fb_cmd_t, struct drm_mode_fb_cmd, fb_id);
    FIELD(linux_drm_fb_cmd_t, struct drm_mode_fb_cmd, width);
    FIELD(linux_drm_fb_cmd_t, struct drm_mode_fb_cmd, height);
    FIELD(linux_drm_fb_cmd_t, struct drm_mode_fb_cmd, pitch);
    FIELD(linux_drm_fb_cmd_t, struct drm_mode_fb_cmd, bpp);
    FIELD(linux_drm_fb_cmd_t, struct drm_mode_fb_cmd, depth);
    FIELD(linux_drm_fb_cmd_t, struct drm_mode_fb_cmd, handle);
    SIZE(linux_drm_fb_cmd2_t, struct drm_mode_fb_cmd2);
    FIELD(linux_drm_fb_cmd2_t, struct drm_mode_fb_cmd2, fb_id);
    FIELD(linux_drm_fb_cmd2_t, struct drm_mode_fb_cmd2, width);
    FIELD(linux_drm_fb_cmd2_t, struct drm_mode_fb_cmd2, height);
    FIELD(linux_drm_fb_cmd2_t, struct drm_mode_fb_cmd2, pixel_format);
    FIELD(linux_drm_fb_cmd2_t, struct drm_mode_fb_cmd2, flags);
    FIELD(linux_drm_fb_cmd2_t, struct drm_mode_fb_cmd2, handles);
    FIELD(linux_drm_fb_cmd2_t, struct drm_mode_fb_cmd2, pitches);
    FIELD(linux_drm_fb_cmd2_t, struct drm_mode_fb_cmd2, offsets);
    PAD(linux_drm_fb_cmd2_t, _pad, struct drm_mode_fb_cmd2, modifier);
    FIELD(linux_drm_fb_cmd2_t, struct drm_mode_fb_cmd2, modifier);
    SIZE(linux_drm_page_flip_t, struct drm_mode_crtc_page_flip);
    FIELD(linux_drm_page_flip_t, struct drm_mode_crtc_page_flip, crtc_id);
    FIELD(linux_drm_page_flip_t, struct drm_mode_crtc_page_flip, fb_id);
    FIELD(linux_drm_page_flip_t, struct drm_mode_crtc_page_flip, flags);
    FIELD(linux_drm_page_flip_t, struct drm_mode_crtc_page_flip, reserved);
    FIELD(linux_drm_page_flip_t, struct drm_mode_crtc_page_flip, user_data);
    SIZE(linux_drm_dirty_cmd_t, struct drm_mode_fb_dirty_cmd);
    FIELD(linux_drm_dirty_cmd_t, struct drm_mode_fb_dirty_cmd, fb_id);
    FIELD(linux_drm_dirty_cmd_t, struct drm_mode_fb_dirty_cmd, flags);
    FIELD(linux_drm_dirty_cmd_t, struct drm_mode_fb_dirty_cmd, color);
    FIELD(linux_drm_dirty_cmd_t, struct drm_mode_fb_dirty_cmd, num_clips);
    FIELD(linux_drm_dirty_cmd_t, struct drm_mode_fb_dirty_cmd, clips_ptr);
    SIZE(linux_drm_clip_rect_t, struct drm_clip_rect);
    FIELD(linux_drm_clip_rect_t, struct drm_clip_rect, x1);
    FIELD(linux_drm_clip_rect_t, struct drm_clip_rect, y1);
    FIELD(linux_drm_clip_rect_t, struct drm_clip_rect, x2);
    FIELD(linux_drm_clip_rect_t, struct drm_clip_rect, y2);
    SIZE(linux_drm_event_vblank_t, struct drm_event_vblank);
    FIELD2(linux_drm_event_vblank_t, struct drm_event_vblank, type, base.type);
    FIELD2(linux_drm_event_vblank_t, struct drm_event_vblank, length, base.length);
    FIELD(linux_drm_event_vblank_t, struct drm_event_vblank, user_data);
    FIELD(linux_drm_event_vblank_t, struct drm_event_vblank, tv_sec);
    FIELD(linux_drm_event_vblank_t, struct drm_event_vblank, tv_usec);
    FIELD(linux_drm_event_vblank_t, struct drm_event_vblank, sequence);
    FIELD(linux_drm_event_vblank_t, struct drm_event_vblank, crtc_id);
    CONST(LINUX_DRM_IOCTL_VERSION, DRM_IOCTL_VERSION);
    CONST(LINUX_DRM_IOCTL_GET_MAGIC, DRM_IOCTL_GET_MAGIC);
    CONST(LINUX_DRM_IOCTL_GET_CAP, DRM_IOCTL_GET_CAP);
    CONST(LINUX_DRM_IOCTL_SET_CLIENT_CAP, DRM_IOCTL_SET_CLIENT_CAP);
    CONST(LINUX_DRM_IOCTL_AUTH_MAGIC, DRM_IOCTL_AUTH_MAGIC);
    CONST(LINUX_DRM_IOCTL_GEM_CLOSE, DRM_IOCTL_GEM_CLOSE);
    CONST(LINUX_DRM_IOCTL_PRIME_HANDLE_TO_FD, DRM_IOCTL_PRIME_HANDLE_TO_FD);
    CONST(LINUX_DRM_IOCTL_PRIME_FD_TO_HANDLE, DRM_IOCTL_PRIME_FD_TO_HANDLE);
    CONST(LINUX_DRM_IOCTL_MODE_SETPROPERTY, DRM_IOCTL_MODE_SETPROPERTY);
    CONST(LINUX_DRM_IOCTL_MODE_OBJ_SETPROPERTY, DRM_IOCTL_MODE_OBJ_SETPROPERTY);
    CONST(LINUX_DRM_PRIME_CAP_IMPORT, DRM_PRIME_CAP_IMPORT);
    CONST(LINUX_DRM_PRIME_CAP_EXPORT, DRM_PRIME_CAP_EXPORT);
    CONST(LINUX_DRM_CLOEXEC, DRM_CLOEXEC);
    CONST(LINUX_DRM_RDWR, DRM_RDWR);
    CONST(LINUX_DRM_MODE_DPMS_ON, DRM_MODE_DPMS_ON);
    CONST(LINUX_DRM_MODE_DPMS_OFF, DRM_MODE_DPMS_OFF);
    CONST(LINUX_DMA_BUF_IOCTL_SYNC, DMA_BUF_IOCTL_SYNC);
    CONST(LINUX_DRM_MODE_CURSOR_BO, DRM_MODE_CURSOR_BO);
    CONST(LINUX_DRM_MODE_CURSOR_MOVE, DRM_MODE_CURSOR_MOVE);
    SIZE(linux_drm_mode_cursor_t, struct drm_mode_cursor);
    FIELD(linux_drm_mode_cursor_t, struct drm_mode_cursor, flags);
    FIELD(linux_drm_mode_cursor_t, struct drm_mode_cursor, crtc_id);
    FIELD(linux_drm_mode_cursor_t, struct drm_mode_cursor, x);
    FIELD(linux_drm_mode_cursor_t, struct drm_mode_cursor, y);
    FIELD(linux_drm_mode_cursor_t, struct drm_mode_cursor, width);
    FIELD(linux_drm_mode_cursor_t, struct drm_mode_cursor, height);
    FIELD(linux_drm_mode_cursor_t, struct drm_mode_cursor, handle);
    SIZE(linux_drm_prime_handle_t, struct drm_prime_handle);
    FIELD(linux_drm_prime_handle_t, struct drm_prime_handle, handle);
    FIELD(linux_drm_prime_handle_t, struct drm_prime_handle, flags);
    FIELD(linux_drm_prime_handle_t, struct drm_prime_handle, fd);
    SIZE(linux_drm_connector_set_property_t, struct drm_mode_connector_set_property);
    FIELD(linux_drm_connector_set_property_t, struct drm_mode_connector_set_property, value);
    FIELD(linux_drm_connector_set_property_t, struct drm_mode_connector_set_property, prop_id);
    FIELD(linux_drm_connector_set_property_t, struct drm_mode_connector_set_property, connector_id);
    SIZE(linux_drm_obj_set_property_t, struct drm_mode_obj_set_property);
    FIELD(linux_drm_obj_set_property_t, struct drm_mode_obj_set_property, value);
    FIELD(linux_drm_obj_set_property_t, struct drm_mode_obj_set_property, prop_id);
    FIELD(linux_drm_obj_set_property_t, struct drm_mode_obj_set_property, obj_id);
    FIELD(linux_drm_obj_set_property_t, struct drm_mode_obj_set_property, obj_type);
    TAIL(linux_drm_obj_set_property_t, struct drm_mode_obj_set_property, _pad);
    CONST(LINUX_DRM_IOCTL_SET_MASTER, DRM_IOCTL_SET_MASTER);
    CONST(LINUX_DRM_IOCTL_DROP_MASTER, DRM_IOCTL_DROP_MASTER);
    CONST(LINUX_DRM_IOCTL_MODE_GETRESOURCES, DRM_IOCTL_MODE_GETRESOURCES);
    CONST(LINUX_DRM_IOCTL_MODE_GETCRTC, DRM_IOCTL_MODE_GETCRTC);
    CONST(LINUX_DRM_IOCTL_MODE_SETCRTC, DRM_IOCTL_MODE_SETCRTC);
    CONST(LINUX_DRM_IOCTL_MODE_CURSOR, DRM_IOCTL_MODE_CURSOR);
    CONST(LINUX_DRM_IOCTL_MODE_GETENCODER, DRM_IOCTL_MODE_GETENCODER);
    CONST(LINUX_DRM_IOCTL_MODE_GETCONNECTOR, DRM_IOCTL_MODE_GETCONNECTOR);
    CONST(LINUX_DRM_IOCTL_MODE_GETPROPERTY, DRM_IOCTL_MODE_GETPROPERTY);
    CONST(LINUX_DRM_IOCTL_MODE_ADDFB, DRM_IOCTL_MODE_ADDFB);
    CONST(LINUX_DRM_IOCTL_MODE_RMFB, DRM_IOCTL_MODE_RMFB);
    CONST(LINUX_DRM_IOCTL_MODE_PAGE_FLIP, DRM_IOCTL_MODE_PAGE_FLIP);
    CONST(LINUX_DRM_IOCTL_MODE_DIRTYFB, DRM_IOCTL_MODE_DIRTYFB);
    CONST(LINUX_DRM_IOCTL_MODE_CREATE_DUMB, DRM_IOCTL_MODE_CREATE_DUMB);
    CONST(LINUX_DRM_IOCTL_MODE_MAP_DUMB, DRM_IOCTL_MODE_MAP_DUMB);
    CONST(LINUX_DRM_IOCTL_MODE_DESTROY_DUMB, DRM_IOCTL_MODE_DESTROY_DUMB);
    CONST(LINUX_DRM_IOCTL_MODE_GETPLANERESOURCES, DRM_IOCTL_MODE_GETPLANERESOURCES);
    CONST(LINUX_DRM_IOCTL_MODE_GETPLANE, DRM_IOCTL_MODE_GETPLANE);
    CONST(LINUX_DRM_IOCTL_MODE_ADDFB2, DRM_IOCTL_MODE_ADDFB2);
    CONST(LINUX_DRM_IOCTL_MODE_OBJ_GETPROPERTIES, DRM_IOCTL_MODE_OBJ_GETPROPERTIES);
    CONST(LINUX_DRM_IOCTL_MODE_CURSOR2, DRM_IOCTL_MODE_CURSOR2);
    CONST(LINUX_DRM_CAP_DUMB_BUFFER, DRM_CAP_DUMB_BUFFER);
    CONST(LINUX_DRM_CAP_VBLANK_HIGH_CRTC, DRM_CAP_VBLANK_HIGH_CRTC);
    CONST(LINUX_DRM_CAP_DUMB_PREFERRED_DEPTH, DRM_CAP_DUMB_PREFERRED_DEPTH);
    CONST(LINUX_DRM_CAP_DUMB_PREFER_SHADOW, DRM_CAP_DUMB_PREFER_SHADOW);
    CONST(LINUX_DRM_CAP_PRIME, DRM_CAP_PRIME);
    CONST(LINUX_DRM_CAP_TIMESTAMP_MONOTONIC, DRM_CAP_TIMESTAMP_MONOTONIC);
    CONST(LINUX_DRM_CAP_ASYNC_PAGE_FLIP, DRM_CAP_ASYNC_PAGE_FLIP);
    CONST(LINUX_DRM_CAP_CURSOR_WIDTH, DRM_CAP_CURSOR_WIDTH);
    CONST(LINUX_DRM_CAP_CURSOR_HEIGHT, DRM_CAP_CURSOR_HEIGHT);
    CONST(LINUX_DRM_CAP_ADDFB2_MODIFIERS, DRM_CAP_ADDFB2_MODIFIERS);
    CONST(LINUX_DRM_CAP_PAGE_FLIP_TARGET, DRM_CAP_PAGE_FLIP_TARGET);
    CONST(LINUX_DRM_CAP_CRTC_IN_VBLANK_EVENT, DRM_CAP_CRTC_IN_VBLANK_EVENT);
    CONST(LINUX_DRM_CAP_SYNCOBJ, DRM_CAP_SYNCOBJ);
    CONST(LINUX_DRM_CAP_SYNCOBJ_TIMELINE, DRM_CAP_SYNCOBJ_TIMELINE);
    CONST(LINUX_DRM_CAP_ATOMIC_ASYNC_PAGE_FLIP, DRM_CAP_ATOMIC_ASYNC_PAGE_FLIP);
    CONST(LINUX_DRM_CLIENT_CAP_STEREO_3D, DRM_CLIENT_CAP_STEREO_3D);
    CONST(LINUX_DRM_CLIENT_CAP_UNIVERSAL_PLANES, DRM_CLIENT_CAP_UNIVERSAL_PLANES);
    CONST(LINUX_DRM_CLIENT_CAP_ATOMIC, DRM_CLIENT_CAP_ATOMIC);
    CONST(LINUX_DRM_CLIENT_CAP_ASPECT_RATIO, DRM_CLIENT_CAP_ASPECT_RATIO);
    CONST(LINUX_DRM_MODE_TYPE_PREFERRED, DRM_MODE_TYPE_PREFERRED);
    CONST(LINUX_DRM_MODE_TYPE_DRIVER, DRM_MODE_TYPE_DRIVER);
    CONST(LINUX_DRM_MODE_ENCODER_VIRTUAL, DRM_MODE_ENCODER_VIRTUAL);
    CONST(LINUX_DRM_MODE_CONNECTOR_VIRTUAL, DRM_MODE_CONNECTOR_VIRTUAL);
    CONST(LINUX_DRM_MODE_OBJECT_CRTC, DRM_MODE_OBJECT_CRTC);
    CONST(LINUX_DRM_MODE_OBJECT_CONNECTOR, DRM_MODE_OBJECT_CONNECTOR);
    CONST(LINUX_DRM_MODE_OBJECT_PLANE, DRM_MODE_OBJECT_PLANE);
    CONST(LINUX_DRM_MODE_PROP_IMMUTABLE, DRM_MODE_PROP_IMMUTABLE);
    CONST(LINUX_DRM_MODE_PROP_ENUM, DRM_MODE_PROP_ENUM);
    CONST(LINUX_DRM_MODE_PAGE_FLIP_EVENT, DRM_MODE_PAGE_FLIP_EVENT);
    CONST(LINUX_DRM_MODE_FB_DIRTY_MAX_CLIPS, DRM_MODE_FB_DIRTY_MAX_CLIPS);
    CONST(LINUX_DRM_EVENT_FLIP_COMPLETE, DRM_EVENT_FLIP_COMPLETE);
    CONST(LINUX_DRM_FORMAT_XRGB8888, DRM_FORMAT_XRGB8888);
    CONST(LINUX_DRM_FORMAT_ARGB8888, DRM_FORMAT_ARGB8888);
    LIBC_SIZE(linux_input_event_t, input_event);
    LIBC_SFIELD2(linux_input_event_t, sec, input_event, input_event_sec);
    LIBC_SFIELD2(linux_input_event_t, usec, input_event, input_event_usec);
    LIBC_SFIELD(linux_input_event_t, input_event, type);
    LIBC_SFIELD(linux_input_event_t, input_event, code);
    LIBC_SFIELD(linux_input_event_t, input_event, value);
    LIBC_SIZE(linux_input_id_t, input_id);
    LIBC_SFIELD(linux_input_id_t, input_id, bustype);
    LIBC_SFIELD(linux_input_id_t, input_id, vendor);
    LIBC_SFIELD(linux_input_id_t, input_id, product);
    LIBC_SFIELD(linux_input_id_t, input_id, version);

    /* a terminal's requests */
    CONST(LINUX_TCGETS, TCGETS);
    CONST(LINUX_TCSETS, TCSETS);
    CONST(LINUX_TCSETSW, TCSETSW);
    CONST(LINUX_TCSETSF, TCSETSF);
    CONST(LINUX_TIOCGWINSZ, TIOCGWINSZ);
    CONST(LINUX_TIOCSWINSZ, TIOCSWINSZ);
    CONST(LINUX_KDGKBMODE, KDGKBMODE);
    CONST(LINUX_KDSKBMODE, KDSKBMODE);
    CONST(LINUX_K_RAW, K_RAW);
    CONST(LINUX_K_XLATE, K_XLATE);
    CONST(LINUX_K_MEDIUMRAW, K_MEDIUMRAW);
    CONST(LINUX_K_UNICODE, K_UNICODE);
    CONST(LINUX_K_OFF, K_OFF);
    CONST(LINUX_FIONREAD, FIONREAD);
    CONST(LINUX_GIO_CMAP, GIO_CMAP);
    CONST(LINUX_PIO_CMAP, PIO_CMAP);
    CONST(LINUX_SIOCGIFNAME, SIOCGIFNAME);
    CONST(LINUX_SIOCGIFCONF, SIOCGIFCONF);
    CONST(LINUX_SIOCGIFFLAGS, SIOCGIFFLAGS);
    CONST(LINUX_SIOCGIFADDR, SIOCGIFADDR);
    CONST(LINUX_SIOCGIFDSTADDR, SIOCGIFDSTADDR);
    CONST(LINUX_SIOCGIFBRDADDR, SIOCGIFBRDADDR);
    CONST(LINUX_SIOCGIFNETMASK, SIOCGIFNETMASK);
    CONST(LINUX_SIOCGIFMETRIC, SIOCGIFMETRIC);
    CONST(LINUX_SIOCGIFMTU, SIOCGIFMTU);
    CONST(LINUX_SIOCGIFHWADDR, SIOCGIFHWADDR);
    CONST(LINUX_SIOCGIFINDEX, SIOCGIFINDEX);
    CONST(LINUX_FS_IOC_GETFLAGS, FS_IOC_GETFLAGS);
    CONST(LINUX_FS_IOC_SETFLAGS, FS_IOC_SETFLAGS);
    CONST(LINUX_FS_IOC32_GETFLAGS, FS_IOC32_GETFLAGS);
    CONST(LINUX_FS_IOC32_SETFLAGS, FS_IOC32_SETFLAGS);
    CONST(LINUX_FS_CASEFOLD_FL, FS_CASEFOLD_FL);
    CONST(LINUX_FIONBIO, FIONBIO);
    CONST(LINUX_FIONCLEX, FIONCLEX);
    CONST(LINUX_FIOCLEX, FIOCLEX);
    /* The terminal's modes are kept in Linux's numbering (vibeos/tty.h). */
    CONST(VIBEOS_TTY_NCC, NCCS);
    CONST(VIBEOS_TTY_ICRNL, ICRNL);
    CONST(VIBEOS_TTY_IUTF8, IUTF8);
    CONST(VIBEOS_TTY_IXON, IXON);
    CONST(VIBEOS_TTY_OPOST, OPOST);
    CONST(VIBEOS_TTY_ONLCR, ONLCR);
    CONST(VIBEOS_TTY_CFLAG_DEFAULT, B38400 | CS8 | CREAD);
    CONST(VIBEOS_TTY_ISIG, ISIG);
    CONST(VIBEOS_TTY_ICANON, ICANON);
    CONST(VIBEOS_TTY_ECHO, ECHO);
    CONST(VIBEOS_TTY_ECHOE, ECHOE);
    CONST(VIBEOS_TTY_ECHOK, ECHOK);
    CONST(VIBEOS_TTY_ECHONL, ECHONL);
    CONST(VIBEOS_TTY_ECHOCTL, ECHOCTL);
    CONST(VIBEOS_TTY_ECHOKE, ECHOKE);
    CONST(VIBEOS_TTY_IEXTEN, IEXTEN);
    CONST(VIBEOS_TTY_VINTR, VINTR);
    CONST(VIBEOS_TTY_VQUIT, VQUIT);
    CONST(VIBEOS_TTY_VERASE, VERASE);
    CONST(VIBEOS_TTY_VKILL, VKILL);
    CONST(VIBEOS_TTY_VEOF, VEOF);
    CONST(VIBEOS_TTY_VTIME, VTIME);
    CONST(VIBEOS_TTY_VMIN, VMIN);
    SIZE(vibeos_tty_modes_t, struct termios);

    /* prlimit64 */
    SIZE(linux_rlimit64_t, struct rlimit64);
    FIELD(linux_rlimit64_t, struct rlimit64, rlim_cur);
    FIELD(linux_rlimit64_t, struct rlimit64, rlim_max);

    /* rt_sigaction */
    SIZE(linux_sigaction_t, struct sigaction);
    FIELD(linux_sigaction_t, struct sigaction, sa_handler);
    FIELD(linux_sigaction_t, struct sigaction, sa_flags);
    FIELD(linux_sigaction_t, struct sigaction, sa_restorer);
    FIELD(linux_sigaction_t, struct sigaction, sa_mask);

    /* The signal frame (L2). */
    SIZE(linux_stack_t, stack_t);
    FIELD(linux_stack_t, stack_t, ss_sp);
    FIELD(linux_stack_t, stack_t, ss_flags);
    FIELD(linux_stack_t, stack_t, ss_size);
    SIZE(linux_sigcontext_t, struct sigcontext);
    FIELD(linux_sigcontext_t, struct sigcontext, r8);
    FIELD(linux_sigcontext_t, struct sigcontext, r15);
    FIELD(linux_sigcontext_t, struct sigcontext, rdi);
    FIELD(linux_sigcontext_t, struct sigcontext, rsi);
    FIELD(linux_sigcontext_t, struct sigcontext, rbp);
    FIELD(linux_sigcontext_t, struct sigcontext, rbx);
    FIELD(linux_sigcontext_t, struct sigcontext, rdx);
    FIELD(linux_sigcontext_t, struct sigcontext, rax);
    FIELD(linux_sigcontext_t, struct sigcontext, rcx);
    FIELD(linux_sigcontext_t, struct sigcontext, rsp);
    FIELD(linux_sigcontext_t, struct sigcontext, rip);
    FIELD(linux_sigcontext_t, struct sigcontext, eflags);
    FIELD(linux_sigcontext_t, struct sigcontext, cs);
    FIELD(linux_sigcontext_t, struct sigcontext, gs);
    FIELD(linux_sigcontext_t, struct sigcontext, fs);
    FIELD(linux_sigcontext_t, struct sigcontext, ss);
    FIELD(linux_sigcontext_t, struct sigcontext, err);
    FIELD(linux_sigcontext_t, struct sigcontext, trapno);
    FIELD(linux_sigcontext_t, struct sigcontext, oldmask);
    FIELD(linux_sigcontext_t, struct sigcontext, cr2);
    FIELD(linux_sigcontext_t, struct sigcontext, fpstate);
    FIELD(linux_sigcontext_t, struct sigcontext, reserved1);
    SIZE(linux_fpx_sw_bytes_t, struct _fpx_sw_bytes);
    FIELD(linux_fpx_sw_bytes_t, struct _fpx_sw_bytes, magic1);
    FIELD(linux_fpx_sw_bytes_t, struct _fpx_sw_bytes, extended_size);
    FIELD(linux_fpx_sw_bytes_t, struct _fpx_sw_bytes, xfeatures);
    FIELD(linux_fpx_sw_bytes_t, struct _fpx_sw_bytes, xstate_size);
    FIELD(linux_fpx_sw_bytes_t, struct _fpx_sw_bytes, padding);
    SIZE(linux_ucontext_t, struct ucontext);
    FIELD(linux_ucontext_t, struct ucontext, uc_flags);
    FIELD(linux_ucontext_t, struct ucontext, uc_link);
    FIELD(linux_ucontext_t, struct ucontext, uc_stack);
    FIELD(linux_ucontext_t, struct ucontext, uc_mcontext);
    FIELD(linux_ucontext_t, struct ucontext, uc_sigmask);
    SIZE(linux_siginfo_t, siginfo_t);
    FIELD(linux_siginfo_t, siginfo_t, si_signo);
    FIELD(linux_siginfo_t, siginfo_t, si_errno);
    FIELD(linux_siginfo_t, siginfo_t, si_code);
    PAD(linux_siginfo_t, pad0, siginfo_t, si_pid);
    FIELD2(linux_siginfo_t, siginfo_t, pid, si_pid);
    FIELD2(linux_siginfo_t, siginfo_t, uid, si_uid);
    FIELD2(linux_siginfo_t, siginfo_t, value, si_value);
    FIELD2(linux_siginfo_t, siginfo_t, utime, si_utime);
    FIELD2(linux_siginfo_t, siginfo_t, stime, si_stime);
    TAIL(linux_siginfo_t, siginfo_t, rest);
    /* The two that overlay others, where the helpers put them. */
    expect(offsetof(linux_siginfo_t, pid) == offsetof(siginfo_t, si_addr) &&
           sizeof(((siginfo_t *)0)->si_addr) == 8u,
           "si_addr is the eight bytes from si_pid, as linux_si_set_addr writes it");
    expect(offsetof(linux_siginfo_t, value) == offsetof(siginfo_t, si_status) &&
           sizeof(((siginfo_t *)0)->si_status) == 4u,
           "si_status is si_value's low half, as linux_si_set_status writes it");
    expect(offsetof(linux_siginfo_t, pid) == offsetof(siginfo_t, si_tid) &&
           offsetof(linux_siginfo_t, uid) == offsetof(siginfo_t, si_overrun),
           "a timer's si_timerid and si_overrun are where si_pid and si_uid are");
    CONST(LINUX_SA_SIGINFO, SA_SIGINFO);
    CONST(LINUX_SA_ONSTACK, SA_ONSTACK);
    CONST(LINUX_SA_NODEFER, SA_NODEFER);
    CONST(LINUX_SA_RESETHAND, SA_RESETHAND);
    CONST(LINUX_SS_ONSTACK, SS_ONSTACK);
    CONST(LINUX_SS_DISABLE, SS_DISABLE);
    CONST(LINUX_SS_AUTODISARM, SS_AUTODISARM);
    CONST(LINUX_MINSIGSTKSZ, MINSIGSTKSZ);
    CONST(LINUX_SI_USER, SI_USER);
    CONST(LINUX_SI_KERNEL, SI_KERNEL);
    CONST(LINUX_SI_QUEUE, SI_QUEUE);
    CONST(LINUX_SI_TKILL, SI_TKILL);
    CONST(LINUX_SEGV_MAPERR, SEGV_MAPERR);
    CONST(LINUX_SEGV_ACCERR, SEGV_ACCERR);
    CONST(LINUX_BUS_ADRALN, BUS_ADRALN);
    CONST(LINUX_BUS_ADRERR, BUS_ADRERR);
    CONST(LINUX_FPE_INTDIV, FPE_INTDIV);
    CONST(LINUX_FPE_FLTINV, FPE_FLTINV);
    CONST(LINUX_ILL_ILLOPN, ILL_ILLOPN);
    CONST(LINUX_CLD_EXITED, CLD_EXITED);
    CONST(LINUX_CLD_KILLED, CLD_KILLED);
    CONST(LINUX_CLD_STOPPED, CLD_STOPPED);
    CONST(LINUX_CLD_CONTINUED, CLD_CONTINUED);
    CONST(LINUX_SA_NOCLDSTOP, SA_NOCLDSTOP);
    CONST(VIBEOS_SA_NOCLDSTOP, SA_NOCLDSTOP);
    CONST(VIBEOS_SIGTSTP, SIGTSTP);
    CONST(VIBEOS_SIGTTIN, SIGTTIN);
    CONST(VIBEOS_SIGTTOU, SIGTTOU);
    CONST(LINUX_UC_FP_XSTATE, UC_FP_XSTATE);
    CONST(LINUX_UC_SIGCONTEXT_SS, UC_SIGCONTEXT_SS);
    CONST(LINUX_FP_XSTATE_MAGIC1, FP_XSTATE_MAGIC1);
    CONST(LINUX_FP_XSTATE_MAGIC2, FP_XSTATE_MAGIC2);
    CONST(LINUX_FPX_SW_OFFSET, offsetof(struct _fpstate_64, sw_reserved));
    CONST(LINUX_UC_STRICT_RESTORE_SS, UC_STRICT_RESTORE_SS);

    /* getdents64, by the C library's structure */
    LIBC_FIELD(linux_dirent64_t, d_ino);
    LIBC_FIELD(linux_dirent64_t, d_off);
    LIBC_FIELD(linux_dirent64_t, d_reclen);
    LIBC_FIELD(linux_dirent64_t, d_type);
    LIBC_OFFSET(linux_dirent64_t, d_name);

    /* ---- errno: every value the kernel returns ---- */
    CONST(VIBEOS_EPERM, EPERM);
    CONST(VIBEOS_ENOENT, ENOENT);
    CONST(VIBEOS_ESRCH, ESRCH);
    CONST(VIBEOS_EINTR, EINTR);
    CONST(VIBEOS_EIO, EIO);
    CONST(VIBEOS_ENXIO, ENXIO);
    CONST(VIBEOS_E2BIG, E2BIG);
    CONST(VIBEOS_ENOEXEC, ENOEXEC);
    CONST(VIBEOS_EBADF, EBADF);
    CONST(VIBEOS_ECHILD, ECHILD);
    CONST(VIBEOS_EAGAIN, EAGAIN);
    CONST(VIBEOS_ENOMEM, ENOMEM);
    CONST(VIBEOS_EACCES, EACCES);
    CONST(VIBEOS_EFAULT, EFAULT);
    CONST(VIBEOS_EBUSY, EBUSY);
    CONST(VIBEOS_EXDEV, EXDEV);
    CONST(VIBEOS_EFBIG, EFBIG);
    CONST(VIBEOS_ENOSPC, ENOSPC);
    CONST(VIBEOS_EROFS, EROFS);
    CONST(VIBEOS_EMLINK, EMLINK);
    CONST(VIBEOS_ENOTEMPTY, ENOTEMPTY);
    CONST(VIBEOS_ELOOP, ELOOP);
    CONST(VIBEOS_ENOMSG, ENOMSG);
    CONST(VIBEOS_EIDRM, EIDRM);
    CONST(VIBEOS_EOPNOTSUPP, EOPNOTSUPP);
    CONST(VIBEOS_ENODATA, ENODATA);
    CONST(VIBEOS_EEXIST, EEXIST);
    CONST(VIBEOS_ENOTDIR, ENOTDIR);
    CONST(VIBEOS_EISDIR, EISDIR);
    CONST(VIBEOS_EINVAL, EINVAL);
    CONST(VIBEOS_ENFILE, ENFILE);
    CONST(VIBEOS_EMFILE, EMFILE);
    CONST(VIBEOS_ENOTTY, ENOTTY);
    CONST(VIBEOS_ETXTBSY, ETXTBSY);
    CONST(VIBEOS_ESPIPE, ESPIPE);
    CONST(VIBEOS_EPIPE, EPIPE);
    CONST(VIBEOS_ERANGE, ERANGE);
    CONST(VIBEOS_ENAMETOOLONG, ENAMETOOLONG);
    CONST(VIBEOS_ENOLCK, ENOLCK);
    CONST(VIBEOS_ENOSYS, ENOSYS);
    CONST(VIBEOS_ENOTSOCK, ENOTSOCK);
    CONST(VIBEOS_ENOPROTOOPT, ENOPROTOOPT);
    CONST(VIBEOS_ENOTCONN, ENOTCONN);
    CONST(VIBEOS_EDESTADDRREQ, EDESTADDRREQ);
    CONST(VIBEOS_EMSGSIZE, EMSGSIZE);
    CONST(VIBEOS_EPROTOTYPE, EPROTOTYPE);
    CONST(VIBEOS_EPROTONOSUPPORT, EPROTONOSUPPORT);
    CONST(VIBEOS_ESOCKTNOSUPPORT, ESOCKTNOSUPPORT);
    CONST(VIBEOS_EADDRINUSE, EADDRINUSE);
    CONST(VIBEOS_EADDRNOTAVAIL, EADDRNOTAVAIL);
    CONST(VIBEOS_ENETUNREACH, ENETUNREACH);
    CONST(VIBEOS_ECONNABORTED, ECONNABORTED);
    CONST(VIBEOS_ECONNRESET, ECONNRESET);
    CONST(VIBEOS_ENOBUFS, ENOBUFS);
    CONST(VIBEOS_EISCONN, EISCONN);
    CONST(VIBEOS_ECONNREFUSED, ECONNREFUSED);
    CONST(VIBEOS_EALREADY, EALREADY);
    CONST(VIBEOS_EINPROGRESS, EINPROGRESS);

    /* ---- signals and their dispositions ---- */
    CONST(VIBEOS_SIGHUP, SIGHUP);
    CONST(VIBEOS_SIGINT, SIGINT);
    CONST(VIBEOS_SIGQUIT, SIGQUIT);
    CONST(VIBEOS_SIGILL, SIGILL);
    CONST(VIBEOS_SIGABRT, SIGABRT);
    CONST(VIBEOS_SIGFPE, SIGFPE);
    CONST(VIBEOS_SIGKILL, SIGKILL);
    CONST(VIBEOS_SIGSEGV, SIGSEGV);
    CONST(VIBEOS_SIGBUS, SIGBUS);
    CONST(VIBEOS_SIGUSR1, SIGUSR1);
    CONST(VIBEOS_SIGUSR2, SIGUSR2);
    CONST(VIBEOS_SIGPIPE, SIGPIPE);
    CONST(VIBEOS_SIGALRM, SIGALRM);
    CONST(VIBEOS_SIGTERM, SIGTERM);
    CONST(VIBEOS_SIGCHLD, SIGCHLD);
    CONST(VIBEOS_SIGCONT, SIGCONT);
    CONST(VIBEOS_SIGSTOP, SIGSTOP);
    CONST(VIBEOS_SIGWINCH, SIGWINCH);
    CONST(SIG_DFL_ADDR, (unsigned long)SIG_DFL);
    CONST(SIG_IGN_ADDR, (unsigned long)SIG_IGN);
    CONST(VIBEOS_SA_RESTORER, SA_RESTORER);
    CONST(VIBEOS_SA_RESTART, SA_RESTART);
    /* In no header a program can include - it is Linux's own internal number,
     * and ours never leaves the kernel either. What can be held to the host is
     * the property it is chosen for: no errno a program may see is that large,
     * so a result carrying it cannot be mistaken for one. */
    expect(VIBEOS_RESTART_CALL > EHWPOISON, "VIBEOS_RESTART_CALL is above every errno the host defines");
    CONST(LINUX_SIG_BLOCK, SIG_BLOCK);
    CONST(LINUX_SIG_UNBLOCK, SIG_UNBLOCK);
    CONST(LINUX_SIG_SETMASK, SIG_SETMASK);

    /* ---- files: the file layer's flags are Linux's by decision ---- */
    CONST(VIBEOS_O_ACCMODE, O_ACCMODE);
    CONST(VIBEOS_O_RDONLY, O_RDONLY);
    CONST(VIBEOS_O_WRONLY, O_WRONLY);
    CONST(VIBEOS_O_RDWR, O_RDWR);
    CONST(VIBEOS_O_CREAT, O_CREAT);
    CONST(VIBEOS_O_EXCL, O_EXCL);
    CONST(VIBEOS_O_DIRECTORY, O_DIRECTORY);
    CONST(VIBEOS_O_NOFOLLOW, O_NOFOLLOW);
    CONST(VIBEOS_O_PATH, O_PATH);
    CONST(VIBEOS_O_TRUNC, O_TRUNC);
    CONST(VIBEOS_O_APPEND, O_APPEND);
    CONST(VIBEOS_O_NONBLOCK, O_NONBLOCK);
    CONST(VIBEOS_O_CLOEXEC, O_CLOEXEC);
    /* linux/stat.h withholds these when the C library is glibc. */
    LIBC_CONST(VIBEOS_S_IFMT, "S_IFMT");
    LIBC_CONST(VIBEOS_S_IFBLK, "S_IFBLK");
    LIBC_CONST(VIBEOS_S_IFLNK, "S_IFLNK");
    LIBC_CONST(VIBEOS_S_IFIFO, "S_IFIFO");
    LIBC_CONST(VIBEOS_S_IFCHR, "S_IFCHR");
    LIBC_CONST(VIBEOS_S_IFDIR, "S_IFDIR");
    LIBC_CONST(VIBEOS_S_IFREG, "S_IFREG");
    LIBC_CONST(VIBEOS_S_IFSOCK, "S_IFSOCK");
    CONST(VIBEOS_SEEK_SET, SEEK_SET);
    CONST(VIBEOS_SEEK_CUR, SEEK_CUR);
    CONST(VIBEOS_SEEK_END, SEEK_END);
    CONST(VIBEOS_FD_CLOEXEC, FD_CLOEXEC);
    CONST(VIBEOS_IOCTL_GET_PGRP, TIOCGPGRP);
    CONST(VIBEOS_IOCTL_SET_PGRP, TIOCSPGRP);
    CONST(VIBEOS_IOCTL_SCTTY, TIOCSCTTY);
    CONST(VIBEOS_IOCTL_NOTTY, TIOCNOTTY);
    CONST(VIBEOS_IOCTL_GSID, TIOCGSID);
    CONST(VIBEOS_IOCTL_GPTN, TIOCGPTN);
    CONST(VIBEOS_O_NOCTTY, O_NOCTTY);
    CONST(VIBEOS_IOCTL_SPTLCK, TIOCSPTLCK);
    CONST(VIBEOS_IOCTL_PKT, TIOCPKT);
    CONST(VIBEOS_IOCTL_GPKT, TIOCGPKT);
    CONST(VIBEOS_IOCTL_GPTPEER, TIOCGPTPEER);
    CONST(VIBEOS_IOCTL_BLKROGET, BLKROGET);
    CONST(VIBEOS_IOCTL_BLKRRPART, BLKRRPART);
    CONST(VIBEOS_IOCTL_BLKGETSIZE, BLKGETSIZE);
    CONST(VIBEOS_IOCTL_BLKFLSBUF, BLKFLSBUF);
    CONST(VIBEOS_IOCTL_BLKSSZGET, BLKSSZGET);
    CONST(VIBEOS_IOCTL_BLKGETSIZE64, BLKGETSIZE64);
    CONST(VIBEOS_IOCTL_BLKPBSZGET, BLKPBSZGET);
    LIBC_CONST(VIBEOS_EV_SYN, "EV_SYN");
    LIBC_CONST(VIBEOS_EV_KEY, "EV_KEY");
    LIBC_CONST(VIBEOS_EV_REL, "EV_REL");
    LIBC_CONST(VIBEOS_EV_REP, "EV_REP");
    LIBC_CONST(VIBEOS_EV_MAX, "EV_MAX");
    LIBC_CONST(VIBEOS_KEY_MAX, "KEY_MAX");
    LIBC_CONST(VIBEOS_KEY_SYSRQ, "KEY_SYSRQ");
    LIBC_CONST(VIBEOS_KEY_PAUSE, "KEY_PAUSE");
    LIBC_CONST(VIBEOS_BTN_LEFT, "BTN_LEFT");
    LIBC_CONST(VIBEOS_BTN_RIGHT, "BTN_RIGHT");
    LIBC_CONST(VIBEOS_BTN_MIDDLE, "BTN_MIDDLE");
    LIBC_CONST(VIBEOS_REL_X, "REL_X");
    LIBC_CONST(VIBEOS_REL_Y, "REL_Y");
    LIBC_CONST(VIBEOS_SYN_REPORT, "SYN_REPORT");
    LIBC_CONST(VIBEOS_SYN_DROPPED, "SYN_DROPPED");
    LIBC_CONST(VIBEOS_IOCTL_EVIOCGRAB, "EVIOCGRAB");
    LIBC_CONST(VIBEOS_IOCTL_EVIOCREVOKE, "EVIOCREVOKE");
    LIBC_CONST(LINUX_EV_VERSION, "EV_VERSION");
    LIBC_CONST(LINUX_BUS_I8042, "BUS_I8042");
    LIBC_CONST(LINUX_INPUT_PROP_POINTER, "INPUT_PROP_POINTER");
    LIBC_CONST(LINUX_EV_ABS, "EV_ABS");
    LIBC_CONST(LINUX_EV_MSC, "EV_MSC");
    LIBC_CONST(LINUX_EV_SW, "EV_SW");
    LIBC_CONST(LINUX_EV_LED, "EV_LED");
    LIBC_CONST(LINUX_EV_SND, "EV_SND");
    LIBC_CONST(LINUX_EV_FF, "EV_FF");
    LIBC_CONST(LINUX_EVIOCGVERSION, "EVIOCGVERSION");
    LIBC_CONST(LINUX_EVIOCGID, "EVIOCGID");
    LIBC_CONST(LINUX_EVIOCGREP, "EVIOCGREP");
    LIBC_CONST(LINUX_EVIOCSCLOCKID, "EVIOCSCLOCKID");
    LIBC_CONST(LINUX_EVIOC_NR_NAME, "_IOC_NR(EVIOCGNAME(0))");
    LIBC_CONST(LINUX_EVIOC_NR_PHYS, "_IOC_NR(EVIOCGPHYS(0))");
    LIBC_CONST(LINUX_EVIOC_NR_UNIQ, "_IOC_NR(EVIOCGUNIQ(0))");
    LIBC_CONST(LINUX_EVIOC_NR_PROP, "_IOC_NR(EVIOCGPROP(0))");
    LIBC_CONST(LINUX_EVIOC_NR_KEY, "_IOC_NR(EVIOCGKEY(0))");
    LIBC_CONST(LINUX_EVIOC_NR_LED, "_IOC_NR(EVIOCGLED(0))");
    LIBC_CONST(LINUX_EVIOC_NR_SND, "_IOC_NR(EVIOCGSND(0))");
    LIBC_CONST(LINUX_EVIOC_NR_SW, "_IOC_NR(EVIOCGSW(0))");
    LIBC_CONST(LINUX_EVIOC_NR_BIT, "_IOC_NR(EVIOCGBIT(0, 0))");
    CONST(VIBEOS_TTY_NOFLSH, NOFLSH);
    CONST(VIBEOS_TTY_TOSTOP, TOSTOP);
    CONST(VIBEOS_TTY_VSUSP, VSUSP);
    CONST(LINUX_AT_FDCWD, AT_FDCWD);
    CONST(LINUX_AT_SYMLINK_NOFOLLOW, AT_SYMLINK_NOFOLLOW);
    CONST(LINUX_AT_REMOVEDIR, AT_REMOVEDIR);
    CONST(LINUX_AT_EMPTY_PATH, AT_EMPTY_PATH);
    CONST(LINUX_F_DUPFD, F_DUPFD);
    CONST(LINUX_F_GETFD, F_GETFD);
    CONST(LINUX_F_SETFD, F_SETFD);
    CONST(LINUX_F_GETFL, F_GETFL);
    CONST(LINUX_F_SETFL, F_SETFL);
    CONST(LINUX_F_GETLK, F_GETLK);
    CONST(LINUX_F_SETLK, F_SETLK);
    CONST(LINUX_F_SETLKW, F_SETLKW);
    CONST(LINUX_F_DUPFD_CLOEXEC, F_DUPFD_CLOEXEC);
    CONST(LINUX_F_SETPIPE_SZ, F_SETPIPE_SZ);
    CONST(LINUX_F_GETPIPE_SZ, F_GETPIPE_SZ);
    CONST(LINUX_FALLOC_FL_KEEP_SIZE, FALLOC_FL_KEEP_SIZE);
    CONST(LINUX_FALLOC_FL_PUNCH_HOLE, FALLOC_FL_PUNCH_HOLE);
    CONST(LINUX_POSIX_FADV_NOREUSE, POSIX_FADV_NOREUSE);
    CONST(LINUX_CLOSE_RANGE_UNSHARE, CLOSE_RANGE_UNSHARE);
    CONST(LINUX_CLOSE_RANGE_CLOEXEC, CLOSE_RANGE_CLOEXEC);
    LIBC_CONST(LINUX_DT_DIR, "DT_DIR");
    LIBC_CONST(LINUX_DT_REG, "DT_REG");

    /* ---- processes, memory, threads ---- */
    CONST(LINUX_CLONE_VM, CLONE_VM);
    CONST(LINUX_CLONE_FS, CLONE_FS);
    CONST(LINUX_CLONE_FILES, CLONE_FILES);
    CONST(LINUX_CLONE_SIGHAND, CLONE_SIGHAND);
    CONST(LINUX_CLONE_THREAD, CLONE_THREAD);
    CONST(LINUX_CLONE_SYSVSEM, CLONE_SYSVSEM);
    CONST(LINUX_CLONE_SETTLS, CLONE_SETTLS);
    CONST(LINUX_CLONE_PARENT_SETTID, CLONE_PARENT_SETTID);
    CONST(LINUX_CLONE_NEWNS, CLONE_NEWNS);
    CONST(LINUX_CLONE_NEWTIME, CLONE_NEWTIME);
    CONST(LINUX_CLONE_NEWCGROUP, CLONE_NEWCGROUP);
    CONST(LINUX_CLONE_NEWUTS, CLONE_NEWUTS);
    CONST(LINUX_CLONE_NEWIPC, CLONE_NEWIPC);
    CONST(LINUX_CLONE_NEWUSER, CLONE_NEWUSER);
    CONST(LINUX_CLONE_NEWPID, CLONE_NEWPID);
    CONST(LINUX_CLONE_NEWNET, CLONE_NEWNET);
    CONST(LINUX_CSIGNAL, CSIGNAL);
    CONST(LINUX_CLONE_CHILD_CLEARTID, CLONE_CHILD_CLEARTID);
    CONST(LINUX_CLONE_CHILD_SETTID, CLONE_CHILD_SETTID);
    CONST(LINUX_CLONE_PIDFD, CLONE_PIDFD);
    CONST(LINUX_CLONE_INTO_CGROUP, CLONE_INTO_CGROUP);
    CONST(LINUX_CLONE_ARGS_SIZE_VER0, CLONE_ARGS_SIZE_VER0);
    SIZE(linux_clone_args_t, struct clone_args);
    FIELD(linux_clone_args_t, struct clone_args, flags);
    FIELD(linux_clone_args_t, struct clone_args, pidfd);
    FIELD(linux_clone_args_t, struct clone_args, child_tid);
    FIELD(linux_clone_args_t, struct clone_args, parent_tid);
    FIELD(linux_clone_args_t, struct clone_args, exit_signal);
    FIELD(linux_clone_args_t, struct clone_args, stack);
    FIELD(linux_clone_args_t, struct clone_args, stack_size);
    FIELD(linux_clone_args_t, struct clone_args, tls);
    FIELD(linux_clone_args_t, struct clone_args, set_tid);
    FIELD(linux_clone_args_t, struct clone_args, set_tid_size);
    FIELD(linux_clone_args_t, struct clone_args, cgroup);
    CONST(LINUX_P_ALL, P_ALL);
    CONST(LINUX_P_PID, P_PID);
    CONST(LINUX_P_PGID, P_PGID);
    CONST(LINUX_P_PIDFD, P_PIDFD);
    CONST(LINUX_WSTOPPED, WSTOPPED);
    CONST(LINUX_WEXITED, WEXITED);
    CONST(LINUX_WNOWAIT, WNOWAIT);
    CONST(LINUX_PIDFD_NONBLOCK, PIDFD_NONBLOCK);
    CONST(LINUX_GRND_NONBLOCK, GRND_NONBLOCK);
    CONST(LINUX_GRND_RANDOM, GRND_RANDOM);
    CONST(LINUX_GRND_INSECURE, GRND_INSECURE);
    CONST(LINUX_RB_MAGIC1, LINUX_REBOOT_MAGIC1);
    CONST(LINUX_RB_MAGIC2, LINUX_REBOOT_MAGIC2);
    CONST(LINUX_RB_MAGIC2A, LINUX_REBOOT_MAGIC2A);
    CONST(LINUX_RB_MAGIC2B, LINUX_REBOOT_MAGIC2B);
    CONST(LINUX_RB_MAGIC2C, LINUX_REBOOT_MAGIC2C);
    CONST(LINUX_RB_RESTART, LINUX_REBOOT_CMD_RESTART);
    CONST(LINUX_RB_HALT, LINUX_REBOOT_CMD_HALT);
    CONST(LINUX_RB_CAD_ON, LINUX_REBOOT_CMD_CAD_ON);
    CONST(LINUX_RB_CAD_OFF, LINUX_REBOOT_CMD_CAD_OFF);
    CONST(LINUX_RB_POWER_OFF, LINUX_REBOOT_CMD_POWER_OFF);
    CONST(LINUX_RB_RESTART2, LINUX_REBOOT_CMD_RESTART2);
    CONST(LINUX_RNDGETENTCNT, RNDGETENTCNT);
    CONST(LINUX_EFD_SEMAPHORE, EFD_SEMAPHORE);
    CONST(LINUX_EFD_NONBLOCK, EFD_NONBLOCK);
    CONST(LINUX_EFD_CLOEXEC, EFD_CLOEXEC);
    CONST(LINUX_TFD_TIMER_ABSTIME, TFD_TIMER_ABSTIME);
    CONST(LINUX_TFD_TIMER_CANCEL_ON_SET, TFD_TIMER_CANCEL_ON_SET);
    CONST(LINUX_TFD_NONBLOCK, TFD_NONBLOCK);
    CONST(LINUX_TFD_CLOEXEC, TFD_CLOEXEC);
    CONST(LINUX_SFD_NONBLOCK, SFD_NONBLOCK);
    CONST(LINUX_SFD_CLOEXEC, SFD_CLOEXEC);
    CONST(LINUX_EPOLL_CLOEXEC, EPOLL_CLOEXEC);
    CONST(LINUX_EPOLL_CTL_ADD, EPOLL_CTL_ADD);
    CONST(LINUX_EPOLL_CTL_DEL, EPOLL_CTL_DEL);
    CONST(LINUX_EPOLL_CTL_MOD, EPOLL_CTL_MOD);
    CONST(LINUX_EPOLLEXCLUSIVE, EPOLLEXCLUSIVE);
    CONST(LINUX_EPOLLWAKEUP, EPOLLWAKEUP);
    CONST(LINUX_EPOLLONESHOT, EPOLLONESHOT);
    CONST(LINUX_EPOLLET, EPOLLET);
    SIZE(linux_timex_t, struct timex);
    FIELD(linux_timex_t, struct timex, modes);
    FIELD(linux_timex_t, struct timex, offset);
    FIELD(linux_timex_t, struct timex, freq);
    FIELD(linux_timex_t, struct timex, maxerror);
    FIELD(linux_timex_t, struct timex, esterror);
    FIELD(linux_timex_t, struct timex, status);
    FIELD(linux_timex_t, struct timex, constant);
    FIELD(linux_timex_t, struct timex, precision);
    FIELD(linux_timex_t, struct timex, tolerance);
    FIELD(linux_timex_t, struct timex, time);
    FIELD(linux_timex_t, struct timex, tick);
    FIELD(linux_timex_t, struct timex, ppsfreq);
    FIELD(linux_timex_t, struct timex, jitter);
    FIELD(linux_timex_t, struct timex, shift);
    FIELD(linux_timex_t, struct timex, stabil);
    FIELD(linux_timex_t, struct timex, jitcnt);
    FIELD(linux_timex_t, struct timex, calcnt);
    FIELD(linux_timex_t, struct timex, errcnt);
    FIELD(linux_timex_t, struct timex, stbcnt);
    FIELD(linux_timex_t, struct timex, tai);
    PAD(linux_timex_t, pad0, struct timex, offset);
    PAD(linux_timex_t, pad1, struct timex, constant);
    PAD(linux_timex_t, pad2, struct timex, stabil);
    TAIL(linux_timex_t, struct timex, pad3);
    CONST(LINUX_ADJ_OFFSET_SS_READ, ADJ_OFFSET_SS_READ);
    CONST(LINUX_ADJ_OFFSET, ADJ_OFFSET);
    CONST(LINUX_ADJ_OFFSET_SINGLESHOT, ADJ_OFFSET_SINGLESHOT);
    CONST(LINUX_STA_UNSYNC, STA_UNSYNC);
    CONST(LINUX_TIME_ERROR, TIME_ERROR);
    SIZE(linux_epoll_event_t, struct epoll_event);
    FIELD(linux_epoll_event_t, struct epoll_event, events);
    FIELD(linux_epoll_event_t, struct epoll_event, data);
    CONST(LINUX_IN_ACCESS, IN_ACCESS);
    CONST(LINUX_IN_MODIFY, IN_MODIFY);
    CONST(LINUX_IN_ATTRIB, IN_ATTRIB);
    CONST(LINUX_IN_CLOSE_WRITE, IN_CLOSE_WRITE);
    CONST(LINUX_IN_CLOSE_NOWRITE, IN_CLOSE_NOWRITE);
    CONST(LINUX_IN_OPEN, IN_OPEN);
    CONST(LINUX_IN_MOVED_FROM, IN_MOVED_FROM);
    CONST(LINUX_IN_MOVED_TO, IN_MOVED_TO);
    CONST(LINUX_IN_CREATE, IN_CREATE);
    CONST(LINUX_IN_DELETE, IN_DELETE);
    CONST(LINUX_IN_DELETE_SELF, IN_DELETE_SELF);
    CONST(LINUX_IN_MOVE_SELF, IN_MOVE_SELF);
    CONST(LINUX_IN_UNMOUNT, IN_UNMOUNT);
    CONST(LINUX_IN_Q_OVERFLOW, IN_Q_OVERFLOW);
    CONST(LINUX_IN_IGNORED, IN_IGNORED);
    CONST(LINUX_IN_ONLYDIR, IN_ONLYDIR);
    CONST(LINUX_IN_DONT_FOLLOW, IN_DONT_FOLLOW);
    CONST(LINUX_IN_EXCL_UNLINK, IN_EXCL_UNLINK);
    CONST(LINUX_IN_MASK_CREATE, IN_MASK_CREATE);
    CONST(LINUX_IN_MASK_ADD, IN_MASK_ADD);
    CONST(LINUX_IN_ISDIR, IN_ISDIR);
    CONST(LINUX_IN_ONESHOT, IN_ONESHOT);
    CONST(LINUX_IN_NONBLOCK, IN_NONBLOCK);
    CONST(LINUX_IN_CLOEXEC, IN_CLOEXEC);
    SIZE(linux_inotify_event_t, struct inotify_event);
    FIELD(linux_inotify_event_t, struct inotify_event, wd);
    FIELD(linux_inotify_event_t, struct inotify_event, mask);
    FIELD(linux_inotify_event_t, struct inotify_event, cookie);
    FIELD(linux_inotify_event_t, struct inotify_event, len);
    SIZE(linux_signalfd_siginfo_t, struct signalfd_siginfo);
    FIELD(linux_signalfd_siginfo_t, struct signalfd_siginfo, ssi_signo);
    FIELD(linux_signalfd_siginfo_t, struct signalfd_siginfo, ssi_errno);
    FIELD(linux_signalfd_siginfo_t, struct signalfd_siginfo, ssi_code);
    FIELD(linux_signalfd_siginfo_t, struct signalfd_siginfo, ssi_pid);
    FIELD(linux_signalfd_siginfo_t, struct signalfd_siginfo, ssi_uid);
    FIELD(linux_signalfd_siginfo_t, struct signalfd_siginfo, ssi_fd);
    FIELD(linux_signalfd_siginfo_t, struct signalfd_siginfo, ssi_tid);
    FIELD(linux_signalfd_siginfo_t, struct signalfd_siginfo, ssi_band);
    FIELD(linux_signalfd_siginfo_t, struct signalfd_siginfo, ssi_overrun);
    FIELD(linux_signalfd_siginfo_t, struct signalfd_siginfo, ssi_trapno);
    FIELD(linux_signalfd_siginfo_t, struct signalfd_siginfo, ssi_status);
    FIELD(linux_signalfd_siginfo_t, struct signalfd_siginfo, ssi_int);
    FIELD(linux_signalfd_siginfo_t, struct signalfd_siginfo, ssi_ptr);
    FIELD(linux_signalfd_siginfo_t, struct signalfd_siginfo, ssi_utime);
    FIELD(linux_signalfd_siginfo_t, struct signalfd_siginfo, ssi_stime);
    FIELD(linux_signalfd_siginfo_t, struct signalfd_siginfo, ssi_addr);
    FIELD(linux_signalfd_siginfo_t, struct signalfd_siginfo, ssi_addr_lsb);
    FIELD(linux_signalfd_siginfo_t, struct signalfd_siginfo, ssi_syscall);
    FIELD(linux_signalfd_siginfo_t, struct signalfd_siginfo, ssi_call_addr);
    FIELD(linux_signalfd_siginfo_t, struct signalfd_siginfo, ssi_arch);
    FIELD2(linux_signalfd_siginfo_t, struct signalfd_siginfo, pad2, __pad2);
    FIELD2(linux_signalfd_siginfo_t, struct signalfd_siginfo, pad, __pad);
    CONST(LINUX_WNOHANG, WNOHANG);
    CONST(LINUX_WUNTRACED, WUNTRACED);
    CONST(LINUX_WCONTINUED, WCONTINUED);
    CONST(LINUX_WNOTHREAD, __WNOTHREAD);
    CONST(LINUX_WALL, __WALL);
    CONST(LINUX_WCLONE, __WCLONE);
    CONST(LINUX_RLIMIT_CPU, RLIMIT_CPU);
    CONST(LINUX_RLIMIT_FSIZE, RLIMIT_FSIZE);
    CONST(LINUX_RLIMIT_DATA, RLIMIT_DATA);
    CONST(LINUX_RLIMIT_STACK, RLIMIT_STACK);
    CONST(LINUX_RLIMIT_CORE, RLIMIT_CORE);
    CONST(LINUX_RLIMIT_RSS, RLIMIT_RSS);
    CONST(LINUX_RLIMIT_NPROC, RLIMIT_NPROC);
    CONST(LINUX_RLIMIT_NOFILE, RLIMIT_NOFILE);
    CONST(LINUX_RLIMIT_MEMLOCK, RLIMIT_MEMLOCK);
    CONST(LINUX_RLIMIT_AS, RLIMIT_AS);
    CONST(LINUX_RLIMIT_LOCKS, RLIMIT_LOCKS);
    CONST(LINUX_RLIMIT_SIGPENDING, RLIMIT_SIGPENDING);
    CONST(LINUX_RLIMIT_MSGQUEUE, RLIMIT_MSGQUEUE);
    CONST(LINUX_RLIMIT_NICE, RLIMIT_NICE);
    CONST(LINUX_RLIMIT_RTPRIO, RLIMIT_RTPRIO);
    CONST(LINUX_RLIMIT_RTTIME, RLIMIT_RTTIME);
    CONST(LINUX_RLIM_NLIMITS, RLIM_NLIMITS);
    CONST(LINUX_RLIM64_INFINITY, RLIM64_INFINITY);
    /* The kernel's own numbering of the ones it enforces is Linux's. */
    CONST(VIBEOS_RLIM_CPU, RLIMIT_CPU);
    CONST(VIBEOS_RLIM_FSIZE, RLIMIT_FSIZE);
    CONST(VIBEOS_RLIM_DATA, RLIMIT_DATA);
    CONST(VIBEOS_RLIM_STACK, RLIMIT_STACK);
    CONST(VIBEOS_RLIM_MEMLOCK, RLIMIT_MEMLOCK);
    CONST(VIBEOS_RLIM_AS, RLIMIT_AS);
    CONST(VIBEOS_RLIM_RSS, RLIMIT_RSS);
    CONST(VIBEOS_RLIM_NPROC, RLIMIT_NPROC);
    CONST(VIBEOS_RLIM_NOFILE, RLIMIT_NOFILE);
    CONST(VIBEOS_RLIM_NICE, RLIMIT_NICE);
    CONST(VIBEOS_RLIM_COUNT, RLIM_NLIMITS);
    CONST(LINUX_PRIO_PROCESS, PRIO_PROCESS);
    CONST(LINUX_PRIO_PGRP, PRIO_PGRP);
    CONST(LINUX_PRIO_USER, PRIO_USER);
    CONST(LINUX_RUSAGE_SELF, RUSAGE_SELF);
    CONST(LINUX_RUSAGE_CHILDREN, RUSAGE_CHILDREN);
    CONST(LINUX_RUSAGE_THREAD, RUSAGE_THREAD);
    CONST(VIBEOS_SIGXCPU, SIGXCPU);
    CONST(VIBEOS_SIGXFSZ, SIGXFSZ);
    SIZE(linux_rusage_t, struct rusage);
    FIELD(linux_rusage_t, struct rusage, ru_utime);
    FIELD(linux_rusage_t, struct rusage, ru_stime);
    FIELD(linux_rusage_t, struct rusage, ru_maxrss);
    FIELD(linux_rusage_t, struct rusage, ru_ixrss);
    FIELD(linux_rusage_t, struct rusage, ru_idrss);
    FIELD(linux_rusage_t, struct rusage, ru_isrss);
    FIELD(linux_rusage_t, struct rusage, ru_minflt);
    FIELD(linux_rusage_t, struct rusage, ru_majflt);
    FIELD(linux_rusage_t, struct rusage, ru_nswap);
    FIELD(linux_rusage_t, struct rusage, ru_inblock);
    FIELD(linux_rusage_t, struct rusage, ru_oublock);
    FIELD(linux_rusage_t, struct rusage, ru_msgsnd);
    FIELD(linux_rusage_t, struct rusage, ru_msgrcv);
    FIELD(linux_rusage_t, struct rusage, ru_nsignals);
    FIELD(linux_rusage_t, struct rusage, ru_nvcsw);
    FIELD(linux_rusage_t, struct rusage, ru_nivcsw);
    CONST(LINUX_PR_SET_PDEATHSIG, PR_SET_PDEATHSIG);
    CONST(LINUX_PR_GET_PDEATHSIG, PR_GET_PDEATHSIG);
    CONST(LINUX_PR_SET_NAME, PR_SET_NAME);
    CONST(LINUX_PR_GET_NAME, PR_GET_NAME);
    CONST(LINUX_PR_SET_NO_NEW_PRIVS, PR_SET_NO_NEW_PRIVS);
    CONST(LINUX_PR_GET_NO_NEW_PRIVS, PR_GET_NO_NEW_PRIVS);
    CONST(LINUX_ARCH_SET_GS, ARCH_SET_GS);
    CONST(LINUX_ARCH_SET_FS, ARCH_SET_FS);
    CONST(LINUX_ARCH_GET_FS, ARCH_GET_FS);
    CONST(LINUX_ARCH_GET_GS, ARCH_GET_GS);
    CONST(LINUX_PROT_NONE, PROT_NONE);
    CONST(LINUX_PROT_READ, PROT_READ);
    CONST(LINUX_PROT_WRITE, PROT_WRITE);
    CONST(LINUX_PROT_EXEC, PROT_EXEC);
    CONST(LINUX_PROT_SEM, PROT_SEM);
    CONST(LINUX_PROT_GROWSDOWN, PROT_GROWSDOWN);
    CONST(LINUX_PROT_GROWSUP, PROT_GROWSUP);
    CONST(LINUX_MAP_FIXED, MAP_FIXED);
    CONST(LINUX_MAP_ANONYMOUS, MAP_ANONYMOUS);
    CONST(LINUX_FUTEX_WAIT, FUTEX_WAIT);
    CONST(LINUX_FUTEX_WAKE, FUTEX_WAKE);
    CONST(LINUX_FUTEX_PRIVATE_FLAG, FUTEX_PRIVATE_FLAG);
    CONST(LINUX_FUTEX_REQUEUE, FUTEX_REQUEUE);
    CONST(LINUX_FUTEX_CMP_REQUEUE, FUTEX_CMP_REQUEUE);
    CONST(LINUX_FUTEX_WAKE_OP, FUTEX_WAKE_OP);
    CONST(LINUX_FUTEX_WAIT_BITSET, FUTEX_WAIT_BITSET);
    CONST(LINUX_FUTEX_WAKE_BITSET, FUTEX_WAKE_BITSET);
    CONST(LINUX_FUTEX_CLOCK_REALTIME, FUTEX_CLOCK_REALTIME);
    CONST(LINUX_FUTEX_BITSET_MATCH_ANY, FUTEX_BITSET_MATCH_ANY);
    CONST(LINUX_FUTEX_WAITERS, FUTEX_WAITERS);
    CONST(LINUX_FUTEX_OWNER_DIED, FUTEX_OWNER_DIED);
    CONST(LINUX_FUTEX_TID_MASK, FUTEX_TID_MASK);
    CONST(LINUX_ROBUST_LIST_LIMIT, ROBUST_LIST_LIMIT);
    CONST(LINUX_FUTEX_OP_SET, FUTEX_OP_SET);
    CONST(LINUX_FUTEX_OP_ADD, FUTEX_OP_ADD);
    CONST(LINUX_FUTEX_OP_OR, FUTEX_OP_OR);
    CONST(LINUX_FUTEX_OP_ANDN, FUTEX_OP_ANDN);
    CONST(LINUX_FUTEX_OP_XOR, FUTEX_OP_XOR);
    CONST(LINUX_FUTEX_OP_OPARG_SHIFT, FUTEX_OP_OPARG_SHIFT);
    CONST(LINUX_FUTEX_OP_CMP_EQ, FUTEX_OP_CMP_EQ);
    CONST(LINUX_FUTEX_OP_CMP_NE, FUTEX_OP_CMP_NE);
    CONST(LINUX_FUTEX_OP_CMP_LT, FUTEX_OP_CMP_LT);
    CONST(LINUX_FUTEX_OP_CMP_LE, FUTEX_OP_CMP_LE);
    CONST(LINUX_FUTEX_OP_CMP_GT, FUTEX_OP_CMP_GT);
    CONST(LINUX_FUTEX_OP_CMP_GE, FUTEX_OP_CMP_GE);
    CONST(LINUX_FUTEX2_SIZE_U32, FUTEX2_SIZE_U32);
    CONST(LINUX_FUTEX2_SIZE_MASK, FUTEX2_SIZE_MASK);
    CONST(LINUX_FUTEX2_NUMA, FUTEX2_NUMA);
    CONST(LINUX_FUTEX2_PRIVATE, FUTEX2_PRIVATE);
    CONST(LINUX_FUTEX_WAITV_MAX, FUTEX_WAITV_MAX);
    CONST(LINUX_CLONE_VFORK, CLONE_VFORK);
    CONST(LINUX_CLONE_PARENT, CLONE_PARENT);
    CONST(LINUX_SCHED_NORMAL, SCHED_NORMAL);
    CONST(LINUX_SCHED_FIFO, SCHED_FIFO);
    CONST(LINUX_SCHED_RR, SCHED_RR);
    CONST(LINUX_SCHED_BATCH, SCHED_BATCH);
    CONST(LINUX_SCHED_IDLE, SCHED_IDLE);
    CONST(LINUX_SCHED_DEADLINE, SCHED_DEADLINE);
    CONST(LINUX_SCHED_RESET_ON_FORK, SCHED_RESET_ON_FORK);
    CONST(LINUX_SCHED_FLAG_RESET_ON_FORK, SCHED_FLAG_RESET_ON_FORK);
    CONST(LINUX_SCHED_FLAG_KEEP_POLICY, SCHED_FLAG_KEEP_POLICY);
    CONST(LINUX_SCHED_FLAG_KEEP_PARAMS, SCHED_FLAG_KEEP_PARAMS);
    CONST(LINUX_SCHED_FLAG_UTIL_CLAMP_MIN, SCHED_FLAG_UTIL_CLAMP_MIN);
    CONST(LINUX_SCHED_FLAG_UTIL_CLAMP_MAX, SCHED_FLAG_UTIL_CLAMP_MAX);
    CONST(LINUX_SCHED_FLAG_ALL, SCHED_FLAG_ALL);
    CONST(LINUX_SCHED_ATTR_SIZE_VER0, SCHED_ATTR_SIZE_VER0);
    SIZE(linux_sched_attr_t, struct sched_attr);
    FIELD(linux_sched_attr_t, struct sched_attr, size);
    FIELD(linux_sched_attr_t, struct sched_attr, sched_policy);
    FIELD(linux_sched_attr_t, struct sched_attr, sched_flags);
    FIELD(linux_sched_attr_t, struct sched_attr, sched_nice);
    FIELD(linux_sched_attr_t, struct sched_attr, sched_priority);
    FIELD(linux_sched_attr_t, struct sched_attr, sched_runtime);
    FIELD(linux_sched_attr_t, struct sched_attr, sched_deadline);
    FIELD(linux_sched_attr_t, struct sched_attr, sched_period);
    FIELD(linux_sched_attr_t, struct sched_attr, sched_util_min);
    FIELD(linux_sched_attr_t, struct sched_attr, sched_util_max);
    CONST(LINUX_IOPRIO_CLASS_SHIFT, IOPRIO_CLASS_SHIFT);
    CONST(LINUX_IOPRIO_CLASS_NONE, IOPRIO_CLASS_NONE);
    CONST(LINUX_IOPRIO_CLASS_RT, IOPRIO_CLASS_RT);
    CONST(LINUX_IOPRIO_CLASS_BE, IOPRIO_CLASS_BE);
    CONST(LINUX_IOPRIO_CLASS_IDLE, IOPRIO_CLASS_IDLE);
    CONST(LINUX_IOPRIO_WHO_PROCESS, IOPRIO_WHO_PROCESS);
    CONST(LINUX_IPC_PRIVATE, IPC_PRIVATE);
    CONST(LINUX_IPC_CREAT, IPC_CREAT);
    CONST(LINUX_IPC_EXCL, IPC_EXCL);
    CONST(LINUX_IPC_NOWAIT, IPC_NOWAIT);
    CONST(LINUX_IPC_RMID, IPC_RMID);
    CONST(LINUX_IPC_SET, IPC_SET);
    CONST(LINUX_IPC_STAT, IPC_STAT);
    CONST(LINUX_IPC_INFO, IPC_INFO);
    CONST(LINUX_IPC_64, IPC_64);
    CONST(LINUX_MSG_STAT, MSG_STAT);
    CONST(LINUX_MSG_INFO, MSG_INFO);
    CONST(LINUX_MSG_STAT_ANY, MSG_STAT_ANY);
    CONST(LINUX_MSG_NOERROR, MSG_NOERROR);
    CONST(LINUX_MSG_EXCEPT, MSG_EXCEPT);
    CONST(LINUX_MSG_COPY, MSG_COPY);
    CONST(LINUX_GETPID, GETPID);
    CONST(LINUX_GETVAL, GETVAL);
    CONST(LINUX_GETALL, GETALL);
    CONST(LINUX_GETNCNT, GETNCNT);
    CONST(LINUX_GETZCNT, GETZCNT);
    CONST(LINUX_SETVAL, SETVAL);
    CONST(LINUX_SETALL, SETALL);
    CONST(LINUX_SEM_STAT, SEM_STAT);
    CONST(LINUX_SEM_INFO, SEM_INFO);
    CONST(LINUX_SEM_STAT_ANY, SEM_STAT_ANY);
    CONST(LINUX_SEM_UNDO, SEM_UNDO);
    CONST(LINUX_SHM_RDONLY, SHM_RDONLY);
    CONST(LINUX_SHM_RND, SHM_RND);
    CONST(LINUX_SHM_REMAP, SHM_REMAP);
    CONST(LINUX_SHM_EXEC, SHM_EXEC);
    CONST(LINUX_SHM_HUGETLB, SHM_HUGETLB);
    CONST(LINUX_SHM_NORESERVE, SHM_NORESERVE);
    CONST(LINUX_SHM_LOCK, SHM_LOCK);
    CONST(LINUX_SHM_UNLOCK, SHM_UNLOCK);
    CONST(LINUX_SHM_STAT, SHM_STAT);
    CONST(LINUX_SHM_INFO, SHM_INFO);
    CONST(LINUX_SHM_STAT_ANY, SHM_STAT_ANY);
    CONST(LINUX_MQ_PRIO_MAX, MQ_PRIO_MAX);
    CONST(LINUX_SI_MESGQ, SI_MESGQ);
    SIZE(linux_ipc64_perm_t, struct ipc64_perm);
    FIELD(linux_ipc64_perm_t, struct ipc64_perm, key);
    FIELD(linux_ipc64_perm_t, struct ipc64_perm, uid);
    FIELD(linux_ipc64_perm_t, struct ipc64_perm, gid);
    FIELD(linux_ipc64_perm_t, struct ipc64_perm, cuid);
    FIELD(linux_ipc64_perm_t, struct ipc64_perm, cgid);
    FIELD(linux_ipc64_perm_t, struct ipc64_perm, mode);
    FIELD(linux_ipc64_perm_t, struct ipc64_perm, seq);
    FIELD2(linux_ipc64_perm_t, struct ipc64_perm, pad2, __pad2);
    FIELD2(linux_ipc64_perm_t, struct ipc64_perm, unused1, __unused1);
    FIELD2(linux_ipc64_perm_t, struct ipc64_perm, unused2, __unused2);
    SIZE(linux_msqid64_ds_t, struct msqid64_ds);
    FIELD(linux_msqid64_ds_t, struct msqid64_ds, msg_perm);
    FIELD(linux_msqid64_ds_t, struct msqid64_ds, msg_stime);
    FIELD(linux_msqid64_ds_t, struct msqid64_ds, msg_rtime);
    FIELD(linux_msqid64_ds_t, struct msqid64_ds, msg_ctime);
    FIELD(linux_msqid64_ds_t, struct msqid64_ds, msg_cbytes);
    FIELD(linux_msqid64_ds_t, struct msqid64_ds, msg_qnum);
    FIELD(linux_msqid64_ds_t, struct msqid64_ds, msg_qbytes);
    FIELD(linux_msqid64_ds_t, struct msqid64_ds, msg_lspid);
    FIELD(linux_msqid64_ds_t, struct msqid64_ds, msg_lrpid);
    FIELD2(linux_msqid64_ds_t, struct msqid64_ds, unused4, __unused4);
    FIELD2(linux_msqid64_ds_t, struct msqid64_ds, unused5, __unused5);
    SIZE(linux_msginfo_t, struct msginfo);
    FIELD(linux_msginfo_t, struct msginfo, msgpool);
    FIELD(linux_msginfo_t, struct msginfo, msgmap);
    FIELD(linux_msginfo_t, struct msginfo, msgmax);
    FIELD(linux_msginfo_t, struct msginfo, msgmnb);
    FIELD(linux_msginfo_t, struct msginfo, msgmni);
    FIELD(linux_msginfo_t, struct msginfo, msgssz);
    FIELD(linux_msginfo_t, struct msginfo, msgtql);
    FIELD(linux_msginfo_t, struct msginfo, msgseg);
    SIZE(linux_sembuf_t, struct sembuf);
    FIELD(linux_sembuf_t, struct sembuf, sem_num);
    FIELD(linux_sembuf_t, struct sembuf, sem_op);
    FIELD(linux_sembuf_t, struct sembuf, sem_flg);
    SIZE(linux_semid64_ds_t, struct semid64_ds);
    FIELD(linux_semid64_ds_t, struct semid64_ds, sem_perm);
    FIELD(linux_semid64_ds_t, struct semid64_ds, sem_otime);
    FIELD(linux_semid64_ds_t, struct semid64_ds, sem_ctime);
    FIELD(linux_semid64_ds_t, struct semid64_ds, sem_nsems);
    FIELD2(linux_semid64_ds_t, struct semid64_ds, unused1, __unused1);
    FIELD2(linux_semid64_ds_t, struct semid64_ds, unused2, __unused2);
    FIELD2(linux_semid64_ds_t, struct semid64_ds, unused3, __unused3);
    FIELD2(linux_semid64_ds_t, struct semid64_ds, unused4, __unused4);
    SIZE(linux_seminfo_t, struct seminfo);
    FIELD(linux_seminfo_t, struct seminfo, semmap);
    FIELD(linux_seminfo_t, struct seminfo, semmni);
    FIELD(linux_seminfo_t, struct seminfo, semmns);
    FIELD(linux_seminfo_t, struct seminfo, semmnu);
    FIELD(linux_seminfo_t, struct seminfo, semmsl);
    FIELD(linux_seminfo_t, struct seminfo, semopm);
    FIELD(linux_seminfo_t, struct seminfo, semume);
    FIELD(linux_seminfo_t, struct seminfo, semusz);
    FIELD(linux_seminfo_t, struct seminfo, semvmx);
    FIELD(linux_seminfo_t, struct seminfo, semaem);
    SIZE(linux_shmid64_ds_t, struct shmid64_ds);
    FIELD(linux_shmid64_ds_t, struct shmid64_ds, shm_perm);
    FIELD(linux_shmid64_ds_t, struct shmid64_ds, shm_segsz);
    FIELD(linux_shmid64_ds_t, struct shmid64_ds, shm_atime);
    FIELD(linux_shmid64_ds_t, struct shmid64_ds, shm_dtime);
    FIELD(linux_shmid64_ds_t, struct shmid64_ds, shm_ctime);
    FIELD(linux_shmid64_ds_t, struct shmid64_ds, shm_cpid);
    FIELD(linux_shmid64_ds_t, struct shmid64_ds, shm_lpid);
    FIELD(linux_shmid64_ds_t, struct shmid64_ds, shm_nattch);
    FIELD2(linux_shmid64_ds_t, struct shmid64_ds, unused4, __unused4);
    FIELD2(linux_shmid64_ds_t, struct shmid64_ds, unused5, __unused5);
    SIZE(linux_shminfo64_t, struct shminfo64);
    FIELD(linux_shminfo64_t, struct shminfo64, shmmax);
    FIELD(linux_shminfo64_t, struct shminfo64, shmmin);
    FIELD(linux_shminfo64_t, struct shminfo64, shmmni);
    FIELD(linux_shminfo64_t, struct shminfo64, shmseg);
    FIELD(linux_shminfo64_t, struct shminfo64, shmall);
    FIELD2(linux_shminfo64_t, struct shminfo64, unused1, __unused1);
    FIELD2(linux_shminfo64_t, struct shminfo64, unused2, __unused2);
    FIELD2(linux_shminfo64_t, struct shminfo64, unused3, __unused3);
    FIELD2(linux_shminfo64_t, struct shminfo64, unused4, __unused4);
    SIZE(linux_shm_info_t, struct shm_info);
    FIELD(linux_shm_info_t, struct shm_info, used_ids);
    FIELD(linux_shm_info_t, struct shm_info, shm_tot);
    FIELD(linux_shm_info_t, struct shm_info, shm_rss);
    FIELD(linux_shm_info_t, struct shm_info, shm_swp);
    FIELD(linux_shm_info_t, struct shm_info, swap_attempts);
    FIELD(linux_shm_info_t, struct shm_info, swap_successes);
    SIZE(linux_mq_attr_t, struct mq_attr);
    FIELD(linux_mq_attr_t, struct mq_attr, mq_flags);
    FIELD(linux_mq_attr_t, struct mq_attr, mq_maxmsg);
    FIELD(linux_mq_attr_t, struct mq_attr, mq_msgsize);
    FIELD(linux_mq_attr_t, struct mq_attr, mq_curmsgs);
    FIELD2(linux_mq_attr_t, struct mq_attr, reserved, __reserved);
    LIBC_CONST(LINUX_SHM_DEST, "SHM_DEST");
    LIBC_CONST(LINUX_SHM_LOCKED, "SHM_LOCKED");
    LIBC_CONST(LINUX_SPLICE_F_MOVE, "SPLICE_F_MOVE");
    LIBC_CONST(LINUX_SPLICE_F_NONBLOCK, "SPLICE_F_NONBLOCK");
    LIBC_CONST(LINUX_SPLICE_F_MORE, "SPLICE_F_MORE");
    LIBC_CONST(LINUX_SPLICE_F_GIFT, "SPLICE_F_GIFT");
    LIBC_CONST(LINUX_SYNC_FILE_RANGE_WAIT_BEFORE, "SYNC_FILE_RANGE_WAIT_BEFORE");
    LIBC_CONST(LINUX_SYNC_FILE_RANGE_WRITE, "SYNC_FILE_RANGE_WRITE");
    LIBC_CONST(LINUX_SYNC_FILE_RANGE_WAIT_AFTER, "SYNC_FILE_RANGE_WAIT_AFTER");
    CONST(LINUX_IOPRIO_WHO_PGRP, IOPRIO_WHO_PGRP);
    CONST(LINUX_IOPRIO_WHO_USER, IOPRIO_WHO_USER);
    CONST(LINUX_MEMBARRIER_CMD_QUERY, MEMBARRIER_CMD_QUERY);
    CONST(LINUX_MEMBARRIER_CMD_GLOBAL, MEMBARRIER_CMD_GLOBAL);
    CONST(LINUX_MEMBARRIER_CMD_GLOBAL_EXPEDITED, MEMBARRIER_CMD_GLOBAL_EXPEDITED);
    CONST(LINUX_MEMBARRIER_CMD_REGISTER_GLOBAL_EXPEDITED, MEMBARRIER_CMD_REGISTER_GLOBAL_EXPEDITED);
    CONST(LINUX_MEMBARRIER_CMD_PRIVATE_EXPEDITED, MEMBARRIER_CMD_PRIVATE_EXPEDITED);
    CONST(LINUX_MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED, MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED);
    CONST(LINUX_MEMBARRIER_CMD_PRIVATE_EXPEDITED_SYNC_CORE, MEMBARRIER_CMD_PRIVATE_EXPEDITED_SYNC_CORE);
    CONST(LINUX_MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED_SYNC_CORE,
          MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED_SYNC_CORE);
    CONST(LINUX_MEMBARRIER_CMD_GET_REGISTRATIONS, MEMBARRIER_CMD_GET_REGISTRATIONS);
    SIZE(linux_futex_waitv_t, struct futex_waitv);
    FIELD(linux_futex_waitv_t, struct futex_waitv, val);
    FIELD(linux_futex_waitv_t, struct futex_waitv, uaddr);
    FIELD(linux_futex_waitv_t, struct futex_waitv, flags);
    FIELD(linux_futex_waitv_t, struct futex_waitv, __reserved);
    SIZE(linux_robust_list_head_t, struct robust_list_head);
    FIELD2(linux_robust_list_head_t, struct robust_list_head, next, list);
    FIELD(linux_robust_list_head_t, struct robust_list_head, futex_offset);
    FIELD(linux_robust_list_head_t, struct robust_list_head, list_op_pending);

    /* ---- sockets ---- */
    LIBC_CONST(LINUX_AF_INET, "AF_INET");
    LIBC_CONST(LINUX_SOCK_STREAM, "SOCK_STREAM");
    LIBC_CONST(LINUX_SOCK_DGRAM, "SOCK_DGRAM");
    LIBC_CONST(LINUX_SHUT_RD, "SHUT_RD");
    LIBC_CONST(LINUX_SHUT_WR, "SHUT_WR");
    LIBC_CONST(LINUX_SHUT_RDWR, "SHUT_RDWR");
    LIBC_CONST(LINUX_SOL_SOCKET, "SOL_SOCKET");
    LIBC_CONST(LINUX_SO_REUSEADDR, "SO_REUSEADDR");
    LIBC_CONST(LINUX_SO_KEEPALIVE, "SO_KEEPALIVE");
    LIBC_CONST(LINUX_IFF_UP, "IFF_UP");
    LIBC_CONST(LINUX_IFF_BROADCAST, "IFF_BROADCAST");
    LIBC_CONST(LINUX_IFF_LOOPBACK, "IFF_LOOPBACK");
    LIBC_CONST(LINUX_IFF_RUNNING, "IFF_RUNNING");
    LIBC_CONST(LINUX_ARPHRD_ETHER, "ARPHRD_ETHER");
    LIBC_CONST(LINUX_ARPHRD_LOOPBACK, "ARPHRD_LOOPBACK");
    LIBC_SIZE(linux_ifreq_t, ifreq);
    LIBC_SFIELD2(linux_ifreq_t, name, ifreq, ifr_ifrn);
    LIBC_SFIELD2(linux_ifreq_t, u, ifreq, ifr_ifru);
    LIBC_SFIELD2(linux_ifreq_t, u.addr, ifreq, ifr_ifru.ifru_addr);
    LIBC_SFIELD2(linux_ifreq_t, u.hw, ifreq, ifr_ifru.ifru_hwaddr);
    LIBC_SFIELD2(linux_ifreq_t, u.flags, ifreq, ifr_ifru.ifru_flags);
    LIBC_SFIELD2(linux_ifreq_t, u.value, ifreq, ifr_ifru.ifru_ivalue);
    LIBC_SIZE(linux_hwaddr_t, sockaddr);
    LIBC_SFIELD2(linux_hwaddr_t, family, sockaddr, sa_family);
    LIBC_SFIELD2(linux_hwaddr_t, data, sockaddr, sa_data);
    LIBC_SIZE(linux_ifconf_t, ifconf);
    LIBC_SFIELD2(linux_ifconf_t, len, ifconf, ifc_len);
    LIBC_SPAD(linux_ifconf_t, pad, ifconf, ifc_ifcu);
    LIBC_SFIELD2(linux_ifconf_t, req, ifconf, ifc_ifcu);
    LIBC_CONST(LINUX_AF_UNSPEC, "AF_UNSPEC");
    LIBC_CONST(LINUX_AF_UNIX, "AF_UNIX");
    LIBC_CONST(LINUX_AF_NETLINK, "AF_NETLINK");
    LIBC_CONST(LINUX_SOCK_RAW, "SOCK_RAW");
    LIBC_CONST(LINUX_SOCK_SEQPACKET, "SOCK_SEQPACKET");
    LIBC_CONST(LINUX_SOCK_NONBLOCK, "SOCK_NONBLOCK");
    LIBC_CONST(LINUX_SOCK_CLOEXEC, "SOCK_CLOEXEC");
    LIBC_CONST(LINUX_MSG_OOB, "MSG_OOB");
    LIBC_CONST(LINUX_MSG_PEEK, "MSG_PEEK");
    LIBC_CONST(LINUX_MSG_CTRUNC, "MSG_CTRUNC");
    LIBC_CONST(LINUX_MSG_TRUNC, "MSG_TRUNC");
    LIBC_CONST(LINUX_MSG_DONTWAIT, "MSG_DONTWAIT");
    LIBC_CONST(LINUX_MSG_ERRQUEUE, "MSG_ERRQUEUE");
    LIBC_CONST(LINUX_MSG_WAITALL, "MSG_WAITALL");
    LIBC_CONST(LINUX_MSG_NOSIGNAL, "MSG_NOSIGNAL");
    LIBC_CONST(LINUX_MSG_WAITFORONE, "MSG_WAITFORONE");
    LIBC_CONST(LINUX_MSG_CMSG_CLOEXEC, "MSG_CMSG_CLOEXEC");
    LIBC_CONST(LINUX_SCM_RIGHTS, "SCM_RIGHTS");
    LIBC_CONST(LINUX_SCM_CREDENTIALS, "SCM_CREDENTIALS");
    CONST(LINUX_UIO_MAXIOV, UIO_MAXIOV);
    CONST(LINUX_SO_DEBUG, SO_DEBUG);
    CONST(LINUX_SO_TYPE, SO_TYPE);
    CONST(LINUX_SO_ERROR, SO_ERROR);
    CONST(LINUX_SO_DONTROUTE, SO_DONTROUTE);
    CONST(LINUX_SO_BROADCAST, SO_BROADCAST);
    CONST(LINUX_SO_SNDBUF, SO_SNDBUF);
    CONST(LINUX_SO_RCVBUF, SO_RCVBUF);
    CONST(LINUX_SO_SNDBUFFORCE, SO_SNDBUFFORCE);
    CONST(LINUX_SO_RCVBUFFORCE, SO_RCVBUFFORCE);
    CONST(LINUX_SO_OOBINLINE, SO_OOBINLINE);
    CONST(LINUX_SO_LINGER, SO_LINGER);
    CONST(LINUX_SO_REUSEPORT, SO_REUSEPORT);
    CONST(LINUX_SO_PASSCRED, SO_PASSCRED);
    CONST(LINUX_SO_PEERCRED, SO_PEERCRED);
    CONST(LINUX_SO_RCVLOWAT, SO_RCVLOWAT);
    CONST(LINUX_SO_RCVTIMEO_OLD, SO_RCVTIMEO_OLD);
    CONST(LINUX_SO_SNDTIMEO_OLD, SO_SNDTIMEO_OLD);
    CONST(LINUX_SO_ACCEPTCONN, SO_ACCEPTCONN);
    CONST(LINUX_SO_PROTOCOL, SO_PROTOCOL);
    CONST(LINUX_SO_DOMAIN, SO_DOMAIN);
    CONST(LINUX_IPPROTO_IP, IPPROTO_IP);
    CONST(LINUX_IPPROTO_TCP, IPPROTO_TCP);
    CONST(LINUX_IPPROTO_ICMP, IPPROTO_ICMP);
    CONST(LINUX_IPPROTO_UDP, IPPROTO_UDP);
    CONST(LINUX_TCP_NODELAY, TCP_NODELAY);
    CONST(LINUX_IP_RECVERR, IP_RECVERR);
    CONST(VIBEOS_EDOM, EDOM);
    CONST(LINUX_UNIX_PATH_MAX, UNIX_PATH_MAX);
    CONST(LINUX_NETLINK_KOBJECT_UEVENT, NETLINK_KOBJECT_UEVENT);
    SIZE(linux_sockaddr_nl_t, struct sockaddr_nl);
    FIELD(linux_sockaddr_nl_t, struct sockaddr_nl, nl_family);
    FIELD(linux_sockaddr_nl_t, struct sockaddr_nl, nl_pad);
    FIELD(linux_sockaddr_nl_t, struct sockaddr_nl, nl_pid);
    FIELD(linux_sockaddr_nl_t, struct sockaddr_nl, nl_groups);
    SIZE(linux_sockaddr_un_t, struct sockaddr_un);
    FIELD(linux_sockaddr_un_t, struct sockaddr_un, sun_family);
    FIELD(linux_sockaddr_un_t, struct sockaddr_un, sun_path);
    /* sched_param is the C library's: uapi stopped exporting it (L6). */
    LIBC_SIZE(linux_sched_param_t, sched_param);
    LIBC_SFIELD(linux_sched_param_t, sched_param, sched_priority);
    LIBC_SIZE(linux_msghdr_t, msghdr);
    LIBC_SFIELD(linux_msghdr_t, msghdr, msg_name);
    LIBC_SFIELD(linux_msghdr_t, msghdr, msg_namelen);
    LIBC_SFIELD(linux_msghdr_t, msghdr, msg_iov);
    LIBC_SFIELD(linux_msghdr_t, msghdr, msg_iovlen);
    LIBC_SFIELD(linux_msghdr_t, msghdr, msg_control);
    LIBC_SFIELD(linux_msghdr_t, msghdr, msg_controllen);
    LIBC_SFIELD(linux_msghdr_t, msghdr, msg_flags);
    LIBC_SPAD(linux_msghdr_t, pad0, msghdr, msg_iov);
    LIBC_STAIL(linux_msghdr_t, msghdr, pad1);
    LIBC_SIZE(linux_mmsghdr_t, mmsghdr);
    LIBC_SFIELD(linux_mmsghdr_t, mmsghdr, msg_hdr);
    LIBC_SFIELD(linux_mmsghdr_t, mmsghdr, msg_len);
    LIBC_STAIL(linux_mmsghdr_t, mmsghdr, pad0);
    LIBC_SIZE(linux_cmsghdr_t, cmsghdr);
    LIBC_SFIELD(linux_cmsghdr_t, cmsghdr, cmsg_len);
    LIBC_SFIELD(linux_cmsghdr_t, cmsghdr, cmsg_level);
    LIBC_SFIELD(linux_cmsghdr_t, cmsghdr, cmsg_type);
    LIBC_SIZE(linux_ucred_t, ucred);
    LIBC_SFIELD(linux_ucred_t, ucred, pid);
    LIBC_SFIELD(linux_ucred_t, ucred, uid);
    LIBC_SFIELD(linux_ucred_t, ucred, gid);
    LIBC_SIZE(linux_linger_t, linger);
    LIBC_SFIELD(linux_linger_t, linger, l_onoff);
    LIBC_SFIELD(linux_linger_t, linger, l_linger);

    if (!g_fail) {
        printf("  linux_layout: %d comparisons against the host's Linux headers\n", g_checked);
    }
    return g_fail ? -1 : 0;
}

#endif
