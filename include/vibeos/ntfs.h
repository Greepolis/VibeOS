/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef VIBEOS_NTFS_H
#define VIBEOS_NTFS_H

/* NTFS, read-only.
 *
 * The most involved driver here, and the one with the most ways to be subtly
 * wrong. Three of its ideas have no counterpart in the filesystems above.
 *
 * Everything is a file, including the index of files. The master file table is
 * itself a file described by a record inside itself, so mounting means reading
 * the table's own record before the table can be read.
 *
 * Records carry fixups. The last two bytes of every sector in a record are
 * replaced by a sequence number, and the real bytes are kept in an array at
 * the start. This exists so a torn write is detectable, and it means a reader
 * that does not undo it gets two wrong bytes per sector - not a crash, just
 * quietly corrupt data at 510-byte intervals.
 *
 * A file's contents are an attribute, and an attribute is either resident -
 * stored inside the record - or described by a run list of extents. Small
 * files have no clusters at all, which a reader expecting a cluster chain
 * cannot represent.
 *
 * Read-only, deliberately and permanently for now: see docs/archive/storage_plan.md
 * for why writing is a different size of problem.
 */

#include <stdint.h>

#include "vibeos/blockdev.h"
#include "vibeos/vfs.h"

#define VIBEOS_NTFS_MFT_RECORD_MAX 4096u

/* One index block. 4 KiB is what every mkntfs produces; a volume claiming
 * more is refused rather than read into a buffer that cannot hold it. */
#define VIBEOS_NTFS_INDEX_BLOCK_MAX 4096u

/* How many pieces the master file table may be in and still be read whole. */
#define VIBEOS_NTFS_MFT_RUNS_MAX 256u

/* The longest $ATTRIBUTE_LIST: some four hundred extents. */
#define VIBEOS_NTFS_LIST_MAX 16384u

typedef struct {
    vibeos_blockcache_t *cache;
    uint64_t part_lba;
    /* The volume's extent, from the partition table; 0 = no table. Set by
     * storage.c after the mount, as for exFAT and ISO9660 (H-029). M-047. */
    uint64_t part_sectors;
    /* The size the volume declares for itself (boot sector 0x28); 0 = none. */
    uint64_t vol_sectors;

    uint32_t bytes_per_sector;
    uint32_t sectors_per_cluster;
    uint32_t cluster_bytes;
    uint32_t mft_record_bytes;
    uint64_t mft_lcn;           /* first cluster of the master file table */
    int mounted;

    /* One index block, per mount rather than one static shared by every
     * mount: this kernel attaches several filesystems at once now, and a
     * shared buffer here would be the page cache defect again in a
     * smaller shape. */
    uint8_t index_block[VIBEOS_NTFS_INDEX_BLOCK_MAX];
    /* The record being worked on, its number, and another holding one of its
     * extents (M-248); the list that says which. Here and not on the kernel's
     * stack, where a record was 4 KiB of it (M-178): the driver asks to be
     * serialised, so a call has them to itself. */
    uint8_t bitmap[VIBEOS_NTFS_INDEX_BLOCK_MAX];   /* which index blocks are in use, a piece of it */
    uint8_t rec[VIBEOS_NTFS_MFT_RECORD_MAX];
    uint8_t ext[VIBEOS_NTFS_MFT_RECORD_MAX];
    uint8_t list[VIBEOS_NTFS_LIST_MAX];
    uint64_t rec_number;
    /* Where the master file table is, in its clusters and the volume's. */
    struct {
        uint64_t vcn, lcn, len;
    } mft_map[VIBEOS_NTFS_MFT_RUNS_MAX];
    uint32_t mft_runs;
    /* Where the last read stopped in a file's run list: the record, the
     * decoder's offset and running LCN after the run it was in, the cluster
     * that run begins at in the file, and the run itself. A read 4 KiB at a
     * time decoded the list from its first run for every cluster (#107). The
     * volume is read-only, so a record's runs stay where they are. `cur_seq`
     * is odd while a reader stores these; one that sees it move starts at the
     * first run, which is never wrong. */
    uint64_t cur_id;
    uint64_t cur_seen;
    uint64_t cur_len;
    int64_t cur_prev;
    int64_t cur_start;
    uint32_t cur_off;
    uint32_t cur_sparse;
    uint32_t cur_seq;
} vibeos_ntfs_t;

int vibeos_ntfs_mount(vibeos_ntfs_t *fs, vibeos_blockcache_t *cache,
                      uint64_t part_lba);

const vibeos_fs_ops_t *vibeos_ntfs_ops(void);

#endif
