/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef VIBEOS_MBZ_H
#define VIBEOS_MBZ_H

#include <stdint.h>

/* Must-be-zero counters for modules with no state of their own to report from.
 *
 * C2 (docs/core/phases.md) asks every module to say whether it is broken. The
 * parsers, the journal and the block cache have no stats struct to hang a
 * counter on, and giving each its own would be nine copies of the same eight
 * lines. One registry instead: an id per harm, a count, and the *witness* - the
 * last value that tripped it - because a count says how often and this project's
 * history is that a count alone leaves the question open.
 *
 * Each id is a claim that a healthy boot never reaches that line. The boot gate
 * asserts the total is zero; the host suite runs the same code against damaged
 * input on purpose and asserts every id was seen non-zero at least once
 * (test_mbz_all_demonstrated), which is the proof a counter can move.
 */
typedef enum {
    VIBEOS_MBZ_ELF_MALFORMED = 0,   /* a structurally impossible ELF, not merely the wrong kind */
    VIBEOS_MBZ_EXFAT_BAD_METADATA,
    VIBEOS_MBZ_EXT2_BAD_METADATA,
    VIBEOS_MBZ_FAT_CHAIN_BAD,
    VIBEOS_MBZ_ISO9660_BAD_METADATA,
    VIBEOS_MBZ_NTFS_BAD_METADATA,
    VIBEOS_MBZ_PARTITION_BAD_TABLE,
    VIBEOS_MBZ_PARTTAB_BAD_TABLE,
    VIBEOS_MBZ_JOURNAL_BAD_RECORD,
    VIBEOS_MBZ_LOGSINK_BAD_RECORD,
    VIBEOS_MBZ_SCHED_REQUEUE_FAILED,
    VIBEOS_MBZ_PIPE_END_UNDERFLOW,  /* a pipe end released with none held: a count that was wrong */
    VIBEOS_MBZ_PIPE_BAD_SLOT,       /* a descriptor named a pipe that does not exist or is free  */
    VIBEOS_MBZ_KLOG_LINE_LOST,      /* a log sink refused a line: evidence missing, not wrong      */
    VIBEOS_MBZ_DEVICE_AFTER_SEAL,   /* the device table changed after lock-free readers began      */
    VIBEOS_MBZ_MOUNT_UNLOCKED,      /* the mount table was used with no lock registered            */
    VIBEOS_MBZ_FILE_PUT_UNDERFLOW,  /* a file description released with no reference left (A3)     */
    VIBEOS_MBZ_TMPFS_BAD_RECORD,    /* a tmpfs directory record naming a free inode, or unbacked (L1) */
    VIBEOS_MBZ_FILELOCK_UNLOCKED,   /* the file-lock table was used with no lock registered (L1)  */
    VIBEOS_MBZ_PTIMER_UNLOCKED,     /* the process-timer table was used with no lock registered (L2) */
    VIBEOS_MBZ_PTIMER_ORPHAN,       /* a timer fired for a process that no longer exists (L2)      */
    VIBEOS_MBZ_SCHED_ADMIT_REFUSED, /* a task admitted past the scheduler policy's table (L2)       */
    VIBEOS_MBZ_RANDOM_UNLOCKED,     /* the random pool was used with no lock registered (L2)       */
    VIBEOS_MBZ_PE_MALFORMED,        /* a structurally impossible PE image (docs/abi/windows.md W1) */
    VIBEOS_MBZ_MOUNT_COPIED,        /* a filesystem entered through a copy of its mount (M-174)    */
    VIBEOS_MBZ_DISK_IN_INTERRUPT,   /* a disk was asked for from an interrupt handler (M-300) */
    VIBEOS_MBZ_SIGQ_UNLOCKED,       /* the queued signals were used with no lock registered (M-271) */
    VIBEOS_MBZ_COUNT
} vibeos_mbz_id_t;

/* Record one occurrence. `witness` is whatever names the offender: an error
 * code, a sector, a slot - one number, the last one wins. Safe from any core. */
void vibeos_mbz_hit(vibeos_mbz_id_t id, uint64_t witness);

uint64_t vibeos_mbz_count(vibeos_mbz_id_t id);
uint64_t vibeos_mbz_witness(vibeos_mbz_id_t id);
const char *vibeos_mbz_name(vibeos_mbz_id_t id);

/* Sum over every id, and the lowest id that is non-zero (or VIBEOS_MBZ_COUNT). */
uint64_t vibeos_mbz_total(void);
vibeos_mbz_id_t vibeos_mbz_first(void);

#endif
