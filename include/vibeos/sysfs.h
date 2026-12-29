/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef VIBEOS_SYSFS_H
#define VIBEOS_SYSFS_H

/* A small read-only /sys (kernel/fs/sysfs.c; phase DE1 of
 * docs/ui-design/desktop-environments.md): the screen and the input devices, where
 * libudev and libdrm look for them, and nothing else. */

#include <stdint.h>

#include "vibeos/vfs.h"

const vibeos_fs_ops_t *vibeos_sysfs_ops(void);

/* The size of the screen a program may draw on, or -1 when there is none; without
 * it /sys has no display. */
void vibeos_sysfs_set_screen(int (*size)(uint32_t *w, uint32_t *h));

#endif
