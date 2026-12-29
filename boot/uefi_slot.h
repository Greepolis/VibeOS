/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef VIBEOS_UEFI_SLOT_H
#define VIBEOS_UEFI_SLOT_H

#include "uefi_protocol.h"
#include "vibeos/bootctl.h"

/* Which system the loader starts (docs/filesystems/hierarchy/f4.md step 3). An
 * installed disk's ESP has EFI/GIANO/BOOTCTL, the record's two copies, and a
 * directory for each system, EFI/GIANO/A and /B. */

#define UEFI_SLOT_NONE (-1)       /* no record: a disk with one system, in EFI/BOOT */

typedef struct {
    vibeos_bootctl_t record;
} uefi_slots_t;

/* The slot to start, its try counted on the disk already, or UEFI_SLOT_NONE. */
int uefi_slot_first(EFI_HANDLE image, EFI_SYSTEM_TABLE *st, uefi_slots_t *s);

/* The one to start instead of `failed`, whose files could not be used, or
 * UEFI_SLOT_NONE. For this boot only: nothing is stored. */
int uefi_slot_other(const uefi_slots_t *s, int failed);

/* The path of a system's file: EFI/GIANO/<slot>/<name>, or EFI/BOOT/<name>. */
#define UEFI_SLOT_PATH_MAX 48u
void uefi_slot_path(int slot, const char *name, uint16_t out[UEFI_SLOT_PATH_MAX]);

#endif
