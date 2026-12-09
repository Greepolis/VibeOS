/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef VIBEOS_DISKLAYOUT_H
#define VIBEOS_DISKLAYOUT_H

/* An installed disk's layout (docs/filesystems/hierarchy/f4.md step 1).
 *
 * One text file says it - /usr/lib/vibeos/disk-layout on the system,
 * scripts/disk-layout.txt in the tree - and the installer, the build and the
 * boot gate all read that file, so there is no second copy to disagree with:
 *
 *     # name     type     size
 *     esp        esp      64M
 *     vibeos-a   system   768M
 *     vibeos-b   system   768M
 *     data       data     rest
 *
 * Sizes are K, M or G of 1024, or `rest` for the last entry. Every partition
 * starts on a mebibyte; the first at 1 MiB, the last ends before the backup
 * GPT. Portable: it is compiled into the kernel's host tests and into the
 * installer, which is a program and not the kernel. */

#include <stdint.h>

#include "vibeos/partition.h"

typedef enum {
    VIBEOS_LAYOUT_ESP = 0,
    VIBEOS_LAYOUT_SYSTEM,
    VIBEOS_LAYOUT_DATA
} vibeos_layout_role_t;

/* The type GUIDs, on-disk byte order: the ESP's, Linux's root for x86-64
 * for a system slot, Linux's filesystem data for the data volume. */
extern const uint8_t vibeos_layout_guid_esp[16];
extern const uint8_t vibeos_layout_guid_system[16];
extern const uint8_t vibeos_layout_guid_data[16];

/* Fill `out` for a disk of `disk_sectors` 512-byte sectors from the layout's
 * text. 0, or -1 with `*why` a reason that names the line's problem:
 * "unknown type", "bad size", "rest not last", "does not fit", ... */
int vibeos_disklayout_parse(const char *text, uint64_t disk_sectors, vibeos_parttable_t *out,
                            const char **why);

/* The role of entry `i` of a table this parsed (by its type GUID). */
vibeos_layout_role_t vibeos_disklayout_role(const vibeos_partition_t *p);

#endif
