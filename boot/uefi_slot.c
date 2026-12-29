/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The loader's half of boot control (uefi_slot.h). What to start is
 * kernel/io/bootctl.c's to say; here it is read, stored and read again. */
#include "uefi_slot.h"

#include "boot_mem.h"
#include "uefi_file_io.h"
#include "uefi_serial.h"

static void put_path(const char *text, uint16_t *out, uint32_t *n) {
    while (*text && *n + 1u < UEFI_SLOT_PATH_MAX) {
        out[(*n)++] = (uint8_t)*text++;
    }
    out[*n] = 0;
}

void uefi_slot_path(int slot, const char *name, uint16_t out[UEFI_SLOT_PATH_MAX]) {
    uint32_t n = 0;

    put_path(slot == 0 ? "\\EFI\\GIANO\\A\\" : slot == 1 ? "\\EFI\\GIANO\\B\\" : "\\EFI\\BOOT\\", out, &n);
    put_path(name, out, &n);
}

static void say(const char *what, int slot) {
    uefi_serial_puts(what);
    uefi_serial_puts(slot == 0 ? "a" : "b");
}

/* Stored, and seen to be: a firmware whose write does nothing would otherwise
 * start a broken system for ever with three tries left. */
static int store(EFI_HANDLE image, EFI_SYSTEM_TABLE *st, const uint16_t *path, const vibeos_bootctl_t *r,
                 uint32_t spare) {
    static uint8_t want[VIBEOS_BOOTCTL_SIZE], got[VIBEOS_BOOTCTL_SIZE];
    uint64_t at = (uint64_t)spare * VIBEOS_BOOTCTL_SIZE;

    vibeos_bootctl_encode(r, want);
    if (uefi_file_write_at(image, st, path, at, want, sizeof(want)) != UEFI_FILE_DONE ||
        uefi_file_read_at(image, st, path, at, got, sizeof(got)) != UEFI_FILE_DONE) {
        return -1;
    }
    return memcmp(want, got, sizeof(want)) == 0 ? 0 : -1;
}

int uefi_slot_first(EFI_HANDLE image, EFI_SYSTEM_TABLE *st, uefi_slots_t *s) {
    static const uint16_t path[] = {
        '\\', 'E', 'F', 'I', '\\', 'G', 'I', 'A', 'N', 'O', '\\', 'B', 'O', 'O', 'T', 'C', 'T', 'L', 0
    };
    static uint8_t copy[2][VIBEOS_BOOTCTL_SIZE];
    int got[2], changed = 0, slot;
    uint32_t spare = 0, i;
    vibeos_bootctl_t was;

    for (i = 0; i < 2u; i++) {
        got[i] = uefi_file_read_at(image, st, path, (uint64_t)i * VIBEOS_BOOTCTL_SIZE, copy[i],
                                   VIBEOS_BOOTCTL_SIZE);
        if (got[i] == UEFI_FILE_ABSENT) {
            return UEFI_SLOT_NONE;
        }
    }
    if (vibeos_bootctl_pick(got[0] == UEFI_FILE_DONE ? copy[0] : 0, got[1] == UEFI_FILE_DONE ? copy[1] : 0,
                            &s->record, &spare) != 0) {
        /* Two systems and nobody to say which. Trying them in turn beats
         * stopping, and what is not known is not written down. */
        uefi_serial_puts("[WARN] SLOT record=unreadable; trying a, then b\n");
        memset(&s->record, 0, sizeof(s->record));
        s->record.state[0] = s->record.state[1] = (uint8_t)VIBEOS_SLOT_GOOD;
        return 0;
    }
    was = s->record;
    slot = vibeos_bootctl_choose(&s->record, &changed);
    if (slot < 0) {
        /* A first install switched off three times before it was up has nothing
         * to go back to: it is started again, and not counted. */
        s->record = was;
        slot = (int)was.active;
        if (was.state[slot] == (uint8_t)VIBEOS_SLOT_EMPTY) {
            slot = 1 - slot;
        }
        say("[WARN] SLOT start=", slot);
        uefi_serial_puts(" reason=nothing_else\n");
        return slot;
    }
    if (changed && store(image, st, path, &s->record, spare) != 0) {
        int other = uefi_slot_other(s, slot);

        uefi_serial_puts("[WARN] SLOT record=not_stored\n");
        if (s->record.state[slot] == (uint8_t)VIBEOS_SLOT_TRIAL && other >= 0 &&
            s->record.state[other] == (uint8_t)VIBEOS_SLOT_GOOD) {
            slot = other;    /* a try nobody counted would be the first of many */
        }
    }
    say("[BOOT] SLOT start=", slot);
    if (s->record.state[slot] == (uint8_t)VIBEOS_SLOT_TRIAL) {
        uefi_serial_puts(" state=trial tries_left=");
        uefi_serial_putc('0' + (int)(s->record.tries[slot] % 10u));
        uefi_serial_puts("\n");
    } else {
        uefi_serial_puts(" state=good\n");
    }
    return slot;
}

int uefi_slot_other(const uefi_slots_t *s, int failed) {
    int other = 1 - failed;

    return failed < 0 || s->record.state[other] == (uint8_t)VIBEOS_SLOT_EMPTY ? UEFI_SLOT_NONE : other;
}
