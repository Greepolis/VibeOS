/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef VIBEOS_DEVFS_H
#define VIBEOS_DEVFS_H

#include <stdint.h>

#include "vibeos/vfs.h"

/* /dev (docs/abi/ L2 step 6).
 *
 * The names programs open without asking whether they exist: /dev/null,
 * /dev/zero, /dev/full, /dev/random, /dev/urandom, /dev/tty and
 * /dev/console, and the links /dev/fd, /dev/stdin, /dev/stdout and
 * /dev/stderr into /proc/self/fd. A read-only filesystem with no state, like
 * /proc: it only names things.
 *
 * A node here is a character device, which is a type and a number and nothing
 * else. What opening one gives is decided by the number, in the file types
 * (vibeos_open_chrdev, kernel/abi/files/chrdev.c) - wherever the node is, so a
 * filesystem that keeps device nodes will open the same devices. None does
 * yet: mknod refuses a device node (kernel/abi/linux/names.c).
 *
 * Numbers are Linux's, encoded as Linux encodes a small one: major in bits 8
 * and up, minor in the low byte. The kernel's errors are numbered as Linux's for
 * the same reason; a personality with other numbers translates them. */

#define VIBEOS_MKDEV(major, minor) (((uint32_t)(major) << 8) | (uint32_t)(minor))
#define VIBEOS_DEV_MAJOR(d) ((uint32_t)(d) >> 8)
#define VIBEOS_DEV_MINOR(d) ((uint32_t)(d) & 0xffu)

#define VIBEOS_DEV_NULL    VIBEOS_MKDEV(1, 3)
#define VIBEOS_DEV_ZERO    VIBEOS_MKDEV(1, 5)
#define VIBEOS_DEV_FULL    VIBEOS_MKDEV(1, 7)
#define VIBEOS_DEV_RANDOM  VIBEOS_MKDEV(1, 8)
#define VIBEOS_DEV_URANDOM VIBEOS_MKDEV(1, 9)
#define VIBEOS_DEV_TTY     VIBEOS_MKDEV(5, 0)
#define VIBEOS_DEV_CONSOLE VIBEOS_MKDEV(5, 1)
#define VIBEOS_DEV_PTMX    VIBEOS_MKDEV(5, 2)
/* The groups the nodes belong to, numbered as Alpine's group file does. */
#define VIBEOS_DEV_DISK_GID 6u
#define VIBEOS_DEV_INPUT_GID 23u
#define VIBEOS_DEV_VIDEO_GID 27u
#define VIBEOS_DEV_DRM_MAJOR 226u    /* /dev/dri/cardN is (226, N) */
#define VIBEOS_DEV_INPUT_MAJOR 13u
#define VIBEOS_DEV_EVENT_MINOR 64u  /* /dev/input/eventN is (13, 64 + N) */
#define VIBEOS_DEV_PTS_MAJOR 136u   /* /dev/pts/N is (136, N) */

/* Whole disks (F3 step 4): /dev/vda, /dev/sda, ... Whoever knows the disks
 * says, for disk `i`, its name and number and 0 - or -1 past the last. Asked
 * rather than kept, as the pseudo-terminals are. Root's and group disk's
 * (6), as Linux's udev leaves them. */
void vibeos_devfs_set_disks(int (*disk)(uint32_t i, char *name, uint32_t cap, uint32_t *rdev));

/* /dev/disk/by-partuuid (M-297): a partition's name that does not depend on
 * the order the adapters were found in, as Linux's udev makes it. Whoever
 * knows the partitions says, for partition `i` that has one, its PARTUUID and
 * the device it is (vdb3) and 0 - or -1 past the last. */
void vibeos_devfs_set_partuuids(int (*part)(uint32_t i, char *uuid, uint32_t ucap,
                                            char *dev, uint32_t dcap));

/* /dev/input: whether there is an eventN. Root's and group input's (23), who can
 * read what is typed. Asked, as the disks are. */
void vibeos_devfs_set_inputs(int (*present)(uint32_t n));
/* And /dev/dri: whether there is a cardN. Root's and group video's (27). */
void vibeos_devfs_set_screens(int (*present)(uint32_t n));

/* The operations, for vibeos_fs_mount. No state: `fs` is unused. */
const vibeos_fs_ops_t *vibeos_devfs_ops(void);

/* Who says which /dev/pts/N exist (docs/shell/s1.md step 4): the file layer,
 * which holds the pairs, and how many numbers there can be. */
void vibeos_devfs_set_pts(int (*exists)(uint32_t n, uint32_t *uid, uint32_t *gid), uint32_t max);

/* Giano OS's own, not Linux's (hierarchy F3 step 5): _IOWR(0x12, 0xF0, u32),
 * a number Linux's block ioctls leave unused. In: the write to cut before,
 * 0 to count only. Out: what the previous arming counted. Superuser only. */
#define VIBEOS_BLKCUT 0xC00412F0u

#endif
