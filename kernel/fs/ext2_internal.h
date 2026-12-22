/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef VIBEOS_FS_EXT2_INTERNAL_H
#define VIBEOS_FS_EXT2_INTERNAL_H

/* What ext2.c (the reader) shares with ext4_write.c (the writer): the same
 * volume, so one definition of every on-disk number and one set of read
 * helpers. Not a public interface - nothing outside kernel/fs/ includes this,
 * and vibeos/ext2.h is what the rest of the kernel and the tests see. */

#include <stdint.h>

#include "vibeos/ext2.h"
#include "vibeos/ext4_write.h"
#include "vibeos/vfs.h"

/* Blocks are up to 4 KiB here. A larger block size is legal in ext2 but rare,
 * and refusing it is honest: reading with the wrong size returns bytes from
 * the wrong place rather than failing. */
#define EXT2_MAX_BLOCK 4096u
#define EXT2_MAX_INODE_SIZE 256u

/* The superblock's feature words (docs/filesystems/ext4/design.md). */
#define COMPAT_HAS_JOURNAL 0x0004u
#define COMPAT_EXT_ATTR    0x0008u
#define COMPAT_RESIZE_INODE 0x0010u
#define COMPAT_DIR_INDEX   0x0020u
#define INCOMPAT_FILETYPE  0x0002u
#define INCOMPAT_RECOVER   0x0004u
#define INCOMPAT_EXTENTS   0x0040u
#define INCOMPAT_64BIT     0x0080u
#define INCOMPAT_FLEX_BG   0x0200u
#define INCOMPAT_CSUM_SEED 0x2000u
#define INCOMPAT_LARGEDIR  0x4000u
#define INCOMPAT_CASEFOLD  0x20000u
#define RO_COMPAT_SPARSE_SUPER 0x0001u
#define RO_COMPAT_LARGE_FILE   0x0002u
#define RO_COMPAT_HUGE_FILE    0x0008u
#define RO_COMPAT_DIR_NLINK    0x0020u
#define RO_COMPAT_EXTRA_ISIZE  0x0040u
#define RO_COMPAT_METADATA_CSUM 0x0400u

#define INODE_FLAG_INDEX   0x00001000u   /* a directory with an htree */
#define INODE_FLAG_EXTENTS 0x00080000u
#define INODE_FLAG_CASEFOLD 0x40000000u   /* a directory whose names are compared folded (E4-030) */
#define EXTENT_MAGIC 0xF30Au
#define EXTENT_MAX_DEPTH 5u   /* what ext4 itself allows; deeper is a loop or garbage */

/* ---- the reader's helpers, shared (ext2.c) ---- */
int ext2_read_block(vibeos_ext2_t *fs, uint64_t block, uint8_t *out);
int ext2_inode_table(vibeos_ext2_t *fs, uint32_t group, uint64_t *out);
uint32_t ext2_inode_seed(const vibeos_ext2_t *fs, uint32_t ino, const uint8_t *inode);
int ext2_inode_csum_ok(const vibeos_ext2_t *fs, uint32_t ino, const uint8_t *inode);
int ext2_read_inode(vibeos_ext2_t *fs, uint32_t ino, uint8_t *out);
int ext2_map_block(vibeos_ext2_t *fs, uint32_t ino, const uint8_t *inode, uint32_t n, uint64_t *out);
uint64_t ext2_inode_size(const uint8_t *inode);
int ext2_inode_is_dir(const uint8_t *inode);
uint32_t ext2_dir_nblocks(const vibeos_ext2_t *fs, uint64_t size);
uint32_t ext2_dir_blocks(const vibeos_ext2_t *fs, const uint8_t *inode);

/* What ext2_dir_find answers when a block of the directory could not be read
 * (M-144): not "no such name", which let a create make a second entry of a
 * name that was there. Every caller takes it as "there", which is the
 * careful side - EEXIST to a create, and no inode of this number reads. */
#define EXT2_DIR_ERROR 0xFFFFFFFFu
int ext2_dir_block(vibeos_ext2_t *fs, uint32_t ino, const uint8_t *dir, uint64_t phys, uint8_t *block);
uint32_t ext2_dir_find(vibeos_ext2_t *fs, uint32_t dir_ino, const uint8_t *dir, const char *name,
                       uint32_t name_len);
uint32_t ext2_resolve(vibeos_ext2_t *fs, const char *path, uint8_t *inode);
/* Whether a stored name is `name` in the directory `dir`: byte for byte, or,
 * in a casefolded directory of a casefold volume, folded (E4-030). */
int ext2_name_match(const vibeos_ext2_t *fs, const uint8_t *dir, const uint8_t *stored, uint32_t slen,
                    const char *name, uint32_t nlen);
uint32_t ext2_le32_crc(uint32_t crc, uint32_t v);
/* Metadata the driver found wrong (hierarchy F3 step 3): counted on the
 * volume with the check that found it, and on the must-be-zero registry
 * (VIBEOS_MBZ_EXT2_BAD_METADATA). The next change writes it into the
 * superblock before stopping the volume. Always -1, for the caller to return.
 * ext2_csum_bad is the same for a checksum that did not match, and is also
 * counted as one. */
int ext2_fault_at(vibeos_ext2_t *fs, uint64_t what, const char *func, uint32_t line);
int ext2_csum_bad_at(vibeos_ext2_t *fs, uint64_t what, const char *func, uint32_t line);
#define ext2_fault(fs, what) ext2_fault_at((fs), (what), __func__, (uint32_t)__LINE__)
#define ext2_csum_bad(fs, what) ext2_csum_bad_at((fs), (what), __func__, (uint32_t)__LINE__)
/* A volume that met a fault is marked on disk and made read-only by the next
 * operation that would change it (ext4_write.c, called from ext4_j_begin). */
void ext4_w_fault_apply(vibeos_ext2_t *fs);
int ext2_op_lookup(void *fsv, const char *path, vibeos_fs_node_t *out);
long ext2_op_read_at(void *fsv, const vibeos_fs_node_t *node, uint64_t offset, void *buf, uint32_t len);
int ext2_op_list_from(void *fsv, const char *path, uint64_t pos, char *name, uint32_t name_cap, int *out_is_dir,
                      uint64_t *next);
int ext2_op_list(void *fsv, const char *path, uint32_t index, char *name, uint32_t name_cap,
                 uint64_t *out_size, int *out_is_dir);
/* `n` bytes at byte `off` inside a block, read through the sectors under them: a piece
 * of a block, for what needs a descriptor or an inode and not 4 KiB. */
int ext2_read_part(vibeos_ext2_t *fs, uint64_t block, uint32_t off, uint8_t *out, uint32_t n);
/* 1 for a symbolic link whose target is in i_block (docs filesystems/ext4/progress.md E4-001). */
int ext2_inode_is_fast_symlink(const vibeos_ext2_t *fs, const uint8_t *inode);

/* ---- the journal (ext4_journal.c) ----
 * Every sector the reader or the writer reads goes through ext2_sec_read, and
 * every sector of metadata the writer writes through ext4_j_meta_write: while
 * a transaction is open they are the journal's copy of the block. A file's
 * data goes through ext4_j_data_write, which writes it in place (ordered
 * mode) unless the block was freed by this same transaction - then what was
 * there on the disk may still be metadata the last commit names, and the data
 * is logged instead. */
int ext2_sec_read(vibeos_ext2_t *fs, uint64_t lba, void *buf);
int ext2_block_read(vibeos_ext2_t *fs, uint64_t block, void *buf);
/* Where an open transaction keeps its copy of `block`, as an absolute lba of
 * the block's first sector; 0 when reads of it go to its home (M-174). */
int ext4_j_meta_write(vibeos_ext2_t *fs, uint64_t lba, const void *buf);
int ext4_j_data_write(vibeos_ext2_t *fs, uint64_t block, const uint8_t *buf);
int ext4_j_low(const vibeos_ext2_t *fs);
void ext4_j_freed(vibeos_ext2_t *fs, uint64_t start, uint64_t count);
/* At mount, for the writer: find the journal and decide whether writes go
 * through it. 0, or -1 for a journal this driver will not write (the volume
 * is then read-only). Leaves fs->j.on 0 for a volume without one. */
int ext4_j_load(vibeos_ext2_t *fs);
/* At mount, for a volume whose superblock says RECOVER: replay what was
 * committed and leave the journal empty and the flag clear. */
int ext4_j_recover(vibeos_ext2_t *fs);
/* Around every operation that changes the volume. end commits whatever the
 * operation logged, whether it succeeded or not, and returns 0 or -EIO. */
int ext4_j_begin(vibeos_ext2_t *fs);
int ext4_j_end(vibeos_ext2_t *fs);
/* Group commit (E4-016): commit the running transaction now - mid-operation,
 * for a release cut in pieces; for fsync (ext4_j_sync); when it is older than
 * the commit interval and nothing else did (ext4_j_tick, from the idle loop).
 * ext4_j_settle commits and empties the log: the volume clean as it stands. */
int ext4_j_commit(vibeos_ext2_t *fs);
int ext4_j_sync(vibeos_ext2_t *fs);
int ext4_j_tick(vibeos_ext2_t *fs);
int ext4_j_settle(vibeos_ext2_t *fs);

/* A node found before its inode was freed, or before the inode went to
 * another file (E4-012): the inode has no links or no type, or its
 * i_generation is not the one the node was found with. A node with gen 0 was
 * made by somebody who did not ask (an id built by hand) and is judged by the
 * links and type alone. */
static inline uint32_t ext2_rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* A file without links that this mount keeps for an open description, as its
 * inode says: on the orphan list i_dtime is the next inode's number, or 0 at
 * the end, and in a freed inode it is a time - never below the inode count,
 * which inode_release_listed sees to and e2fsck reads the same way. */
static inline int ext2_is_orphan(const vibeos_ext2_t *fs, const uint8_t *inode) {
    return fs->orphan_n != 0u && inode[0x1A] == 0u && inode[0x1B] == 0u && (inode[0] | inode[1]) != 0u &&
           ext2_rd32(inode + 0x14) < ext2_rd32(fs->sb);
}

/* A node is stale when its inode is free or another file's. No links is free
 * unless the file is one this mount kept for an open description (E4-019). */
static inline int ext2_node_stale(const vibeos_ext2_t *fs, const vibeos_fs_node_t *node, const uint8_t *inode) {
    uint32_t gen = ext2_rd32(inode + 0x64);
    uint32_t links = (uint32_t)inode[0x1A] | ((uint32_t)inode[0x1B] << 8);
    uint32_t mode = (uint32_t)inode[0] | ((uint32_t)inode[1] << 8);

    return (links == 0u && !ext2_is_orphan(fs, inode)) || mode == 0u || (node->gen != 0u && node->gen != gen);
}

static inline uint32_t ext2_inode_gen(const uint8_t *inode) {
    return (uint32_t)inode[0x64] | ((uint32_t)inode[0x65] << 8) |
           ((uint32_t)inode[0x66] << 16) | ((uint32_t)inode[0x67] << 24);
}

/* Say each feature in `bits` of feature word `word` by name (ext2.c). */
uint32_t ext4_features_say(uint32_t word, uint32_t bits);

#endif
