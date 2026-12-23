/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ext4, written (docs/filesystems/ext4/design.md step 2; no journal yet).
 *
 * The reader in ext2.c knows the format; this file changes it, and the whole
 * of what it promises is that the volume it leaves is one `e2fsck -fn` calls
 * clean - which scripts/dev/verify-ext4.sh asks. So everything the format
 * keeps twice is kept twice here: the free counts in the superblock and in
 * every group descriptor beside the bitmaps they count, the checksums over
 * the superblock, descriptors, bitmaps, inodes, extent blocks and directory
 * blocks, the link counts beside the directory entries, i_blocks beside the
 * extents.
 *
 * Only volumes with extents and metadata_csum are written, and only through
 * this file; ext2 stays read-only. A volume is "writable" for exactly what
 * this file keeps true (ext4_w_mount); anything else is mounted for reading.
 *
 * Scratch. The driver has no allocator and a volume is written while another
 * is (the VFS serialises calls into ONE volume, .serialize), so the scratch is
 * the volume's own state: wbuf is the operation's block - a directory block, a
 * data block being merged, an extent leaf being written - and wbuf2 is the
 * allocator's, for a bitmap. wbuf2 is never held across a call, so any
 * function may allocate or free with wbuf in use; and nothing that holds wbuf
 * calls something else that fills it. The list of a file's extents (fs->ext)
 * is the third piece: a file's tree is read into it, changed there, and
 * written back whole, which keeps merging and splitting out of the on-disk
 * format.
 *
 * The kernel stack is four pages, so nothing here puts a block on it; the
 * reader's own helpers that do (a directory scan, a tree descent) are called
 * one at a time and never from inside each other.
 */

/* The compiler's own, not <string.h>'s: with fortify on, a memset into a buffer
 * the compiler can size becomes a call to __memset_chk, which the freestanding
 * kernel image does not have. The plain calls it lowers these to are the
 * runtime's (boot/freestanding_runtime.c). */
#define memset(d, v, n) __builtin_memset((d), (v), (n))
#define memcpy(d, s, n) __builtin_memcpy((d), (s), (n))
#define memcmp(a, b, n) __builtin_memcmp((a), (b), (n))
#define memmove(d, s, n) __builtin_memmove((d), (s), (n))

#include "vibeos/storage.h"
#include "vibeos/ext2.h"
#include "vibeos/klog.h"
#include "vibeos/mbz.h"
#include "vibeos/abi_linux.h"
#include "ext2_internal.h"
#include "vibeos/acl.h"
#include "vibeos/utf8fold.h"

#define BG_INODE_UNINIT 0x0001u
#define BG_BLOCK_UNINIT 0x0002u
#define GD_MAX 64u            /* a descriptor is 32 or 64 bytes here */
#define NLINK_MAX 65000u      /* where ext4 stops counting a file's names (and, without dir_nlink, a directory's) */
#define DIR_TAIL 12u          /* the checksum entry that ends a directory block */
#define EXT_CAP_MAX 1360u     /* the volume state's extent list: four leaves of 340 */
#define WRITE_RUNS_MAX 64u    /* fresh runs one write takes before it returns short */
#define INODE_FLAG_HUGE 0x00040000u
#define S_ISDIR_(m) (((m) & VIBEOS_S_IFMT) == VIBEOS_S_IFDIR)

static uint16_t le16(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void st16(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static void st32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static int bit_get(const uint8_t *b, uint32_t i) {
    return (b[i >> 3] >> (i & 7u)) & 1;
}

static void bit_set(uint8_t *b, uint32_t i) {
    b[i >> 3] = (uint8_t)(b[i >> 3] | (1u << (i & 7u)));
}

static void bit_clr(uint8_t *b, uint32_t i) {
    b[i >> 3] = (uint8_t)(b[i >> 3] & ~(1u << (i & 7u)));
}

static uint32_t crc32c(uint32_t seed, const void *p, uint32_t n) {
    return vibeos_ext2_crc32c(seed, p, n);
}

#define NS 1000000000ull

/* ---- mount ---------------------------------------------------------------- */

/* What the writer keeps true is a short list, and a volume outside it is read
 * and not written: a feature the writer does not know is a structure it would
 * leave stale (a quota file, a project id, the second superblock of
 * sparse_super2). The compat and ro_compat words are the ones that matter for
 * a writer; the incompat ones are already the reader's. */
static void orphans_at_mount(vibeos_ext2_t *fs);
static void mount_count(vibeos_ext2_t *fs);
static void pa_drop(vibeos_ext2_t *fs, uint32_t ino);

/* Is this a volume the writer keeps true? Reads only. */
static int w_keeps(vibeos_ext2_t *fs) {
    uint32_t compat, known_ro;

    fs->writable = 0;
    fs->shut = 0;
    fs->cold = 0;
    fs->orphan_n = 0;
    pa_drop(fs, 0);
    fs->pa_next = 0;
    fs->alloc_ino = 0;
    if (vibeos_blockcache_read(fs->cache, fs->part_lba + 2u, fs->sb) != 0 ||
        vibeos_blockcache_read(fs->cache, fs->part_lba + 3u, fs->sb + VIBEOS_BLOCK_SIZE) != 0) {
        return 0;
    }
    compat = le32(fs->sb + 0x5Cu);
    known_ro = RO_COMPAT_SPARSE_SUPER | RO_COMPAT_LARGE_FILE | RO_COMPAT_HUGE_FILE | RO_COMPAT_DIR_NLINK |
               RO_COMPAT_EXTRA_ISIZE | RO_COMPAT_METADATA_CSUM;
    /* Said at the mount, by name (hierarchy F3 step 6): a volume this writer
     * will not keep is read-only from its first operation, and the reason is
     * the feature, not whichever write meets it first. */
    fs->w_unkept_ro = fs->ro_compat & ~known_ro;
    fs->w_unkept_compat = compat & ~(COMPAT_HAS_JOURNAL | COMPAT_EXT_ATTR | COMPAT_RESIZE_INODE | COMPAT_DIR_INDEX);
    (void)ext4_features_say(0u, fs->w_unkept_compat);
    (void)ext4_features_say(2u, fs->w_unkept_ro);
    if ((fs->incompat & INCOMPAT_EXTENTS) == 0u || (fs->incompat & INCOMPAT_FILETYPE) == 0u || !fs->csum ||
        (fs->ro_compat & ~known_ro) != 0u ||
        (compat & ~(COMPAT_HAS_JOURNAL | COMPAT_EXT_ATTR | COMPAT_RESIZE_INODE | COMPAT_DIR_INDEX)) != 0u ||
        fs->inode_size != 256u || fs->desc_size > GD_MAX || fs->block_size > 4096u ||
        (le16(fs->sb + 0x3Au) & 0x2u) != 0u ||   /* the volume says it has errors: e2fsck first */
        fs->cache == 0 || fs->cache->dev == 0 || fs->cache->dev->write == 0) {
        return 0;
    }
    return 1;
}

/* What a mount writes: the journal's features, the count, the orphans. */
static int w_start(vibeos_ext2_t *fs) {
    /* With a journal, every change goes through it (ext4_journal.c); one
     * this driver will not write leaves the volume read-only. */
    if (ext4_j_load(fs) != 0) {
        return -1;
    }
    fs->writable = 1;
    fs->written_pending = 0;
    mount_count(fs);
    orphans_at_mount(fs);
    return 0;
}

void ext4_w_mount(vibeos_ext2_t *fs) {
    if (w_keeps(fs)) {
        (void)w_start(fs);
    }
}

void ext4_w_look(vibeos_ext2_t *fs) {
    if (w_keeps(fs)) {
        fs->cold = 1;
        fs->shut = 1;
        fs->j.dead = 1;
    }
}

/* ---- the superblock ------------------------------------------------------- */

static int sb_store(vibeos_ext2_t *fs) {
    uint64_t now = vibeos_fs_now_ns() / NS, kb;

    /* What Linux keeps in the superblock as it goes (E4-013): when it was
     * last written, and how much has been written to the volume in its life.
     * The time only once the clock is set: a mount stores the superblock
     * before anything has told it the date. */
    if (now != 0u) {
        st32(fs->sb + 0x30u, (uint32_t)now);
    }
    kb = fs->written_pending / 1024u;
    if (kb != 0u) {
        uint64_t life = (uint64_t)le32(fs->sb + 0x178u) | ((uint64_t)le32(fs->sb + 0x17Cu) << 32);

        life += kb;
        st32(fs->sb + 0x178u, (uint32_t)life);
        st32(fs->sb + 0x17Cu, (uint32_t)(life >> 32));
        fs->written_pending -= kb * 1024u;
    }
    st32(fs->sb + 0x3FCu, crc32c(~0u, fs->sb, 0x3FCu));
    if (ext4_j_meta_write(fs, fs->part_lba + 2u, fs->sb) != 0 ||
        ext4_j_meta_write(fs, fs->part_lba + 3u, fs->sb + VIBEOS_BLOCK_SIZE) != 0) {
        return -VIBEOS_EIO;
    }
    return 0;
}

static uint64_t sb_free_blocks(const vibeos_ext2_t *fs) {
    uint64_t v = le32(fs->sb + 0x0Cu);

    if ((fs->incompat & INCOMPAT_64BIT) != 0u) {
        v |= (uint64_t)le32(fs->sb + 0x158u) << 32;
    }
    return v;
}

static int sb_free_add(vibeos_ext2_t *fs, int64_t blocks, int32_t inodes) {
    uint64_t fb = sb_free_blocks(fs) + (uint64_t)blocks;

    st32(fs->sb + 0x0Cu, (uint32_t)fb);
    if ((fs->incompat & INCOMPAT_64BIT) != 0u) {
        st32(fs->sb + 0x158u, (uint32_t)(fb >> 32));
    }
    st32(fs->sb + 0x10u, le32(fs->sb + 0x10u) + (uint32_t)inodes);
    return sb_store(fs);
}

/* ---- blocks --------------------------------------------------------------- */

static int blk_write(vibeos_ext2_t *fs, uint64_t block, const uint8_t *buf) {
    uint32_t sectors = fs->block_size / VIBEOS_BLOCK_SIZE, i;

    if (block >= fs->blocks_count || block < fs->first_data_block) {
        (void)ext2_fault(fs, block);
        return -VIBEOS_EIO;
    }
    fs->written_pending += fs->block_size;
    for (i = 0; i < sectors; i++) {
        int rc = ext4_j_meta_write(fs, fs->part_lba + block * sectors + i, buf + (uint64_t)i * VIBEOS_BLOCK_SIZE);

        if (rc != 0) {
            return rc;
        }
    }
    return 0;
}

/* A file's data: in place, ahead of the commit that names it (ordered mode),
 * through the journal only where that would overwrite what the last commit
 * still calls metadata (ext4_j_data_write). Bounded as blk_write is. */
/* The n-th data write from now fails, once: the host exerciser's way to reach
 * a write that fails half-way through a run (E4-009), which a device that
 * fails at commit time never does. 0 is off, and nothing on the machine sets it. */
static uint32_t g_data_fail_after;

void vibeos_ext4_fail_data_after(uint32_t n) {
    g_data_fail_after = n;
}

static int blk_data(vibeos_ext2_t *fs, uint64_t block, const uint8_t *buf) {
    if (block >= fs->blocks_count || block < fs->first_data_block) {
        (void)ext2_fault(fs, block);
        return -VIBEOS_EIO;
    }
    if (g_data_fail_after != 0u && --g_data_fail_after == 0u) {
        return -VIBEOS_EIO;
    }
    fs->written_pending += fs->block_size;
    return ext4_j_data_write(fs, block, buf);
}

/* ---- group descriptors ---------------------------------------------------- */

static uint16_t gd_csum(const vibeos_ext2_t *fs, uint32_t g, const uint8_t *d) {
    static const uint8_t zero[2] = { 0, 0 };
    uint32_t c = ext2_le32_crc(fs->csum_seed, g);

    c = crc32c(c, d, 0x1Eu);
    c = crc32c(c, zero, 2u);
    if (fs->desc_size > 0x20u) {
        c = crc32c(c, d + 0x20u, fs->desc_size - 0x20u);
    }
    return (uint16_t)c;
}

static int gd_read(vibeos_ext2_t *fs, uint32_t g, uint8_t *d) {
    uint64_t at = (uint64_t)g * fs->desc_size;

    /* fs->block_size is zero only on a volume that never mounted; a caller
     * that reaches here without one gets EIO, not a division by zero. */
    if (g >= fs->group_count || fs->block_size == 0u ||
        ext2_read_part(fs, fs->group_desc_block + at / fs->block_size, (uint32_t)(at % fs->block_size), d,
                       fs->desc_size) != 0) {
        return -VIBEOS_EIO;
    }
    if (gd_csum(fs, g, d) != le16(d + 0x1Eu)) {
        ext2_csum_bad(fs, g);
        return -VIBEOS_EIO;
    }
    return 0;
}

static int gd_write(vibeos_ext2_t *fs, uint32_t g, uint8_t *d) {
    uint8_t sector[VIBEOS_BLOCK_SIZE];
    uint64_t at = (uint64_t)g * fs->desc_size, lba;
    uint32_t off = (uint32_t)(at % fs->block_size), i;

    st16(d + 0x1Eu, gd_csum(fs, g, d));
    lba = fs->part_lba + (fs->group_desc_block + at / fs->block_size) * (fs->block_size / VIBEOS_BLOCK_SIZE) +
          off / VIBEOS_BLOCK_SIZE;
    if (ext2_sec_read(fs, lba, sector) != 0) {
        return -VIBEOS_EIO;
    }
    for (i = 0; i < fs->desc_size; i++) {
        sector[off % VIBEOS_BLOCK_SIZE + i] = d[i];
    }
    return ext4_j_meta_write(fs, lba, sector);
}

/* The descriptor's counts are split in two halves with 64-bit volumes. */
static int gd_wide(const vibeos_ext2_t *fs) {
    return fs->desc_size >= 64u;
}

static uint32_t gd_get16x2(const vibeos_ext2_t *fs, const uint8_t *d, uint32_t lo, uint32_t hi) {
    uint32_t v = le16(d + lo);

    if (gd_wide(fs)) {
        v |= (uint32_t)le16(d + hi) << 16;
    }
    return v;
}

static void gd_put16x2(const vibeos_ext2_t *fs, uint8_t *d, uint32_t lo, uint32_t hi, uint32_t v) {
    st16(d + lo, v);
    if (gd_wide(fs)) {
        st16(d + hi, v >> 16);
    }
}

#define GD_FREE_BLOCKS(fs, d)     gd_get16x2(fs, d, 0x0Cu, 0x2Cu)
#define GD_FREE_INODES(fs, d)     gd_get16x2(fs, d, 0x0Eu, 0x2Eu)
#define GD_USED_DIRS(fs, d)       gd_get16x2(fs, d, 0x10u, 0x30u)
#define GD_ITABLE_UNUSED(fs, d)   gd_get16x2(fs, d, 0x1Cu, 0x32u)

static uint64_t gd_get64(const vibeos_ext2_t *fs, const uint8_t *d, uint32_t lo, uint32_t hi) {
    uint64_t v = le32(d + lo);

    if (gd_wide(fs)) {
        v |= (uint64_t)le32(d + hi) << 32;
    }
    return v;
}

/* ---- bitmaps -------------------------------------------------------------- */

static uint64_t g_start(const vibeos_ext2_t *fs, uint32_t g) {
    return (uint64_t)fs->first_data_block + (uint64_t)g * fs->blocks_per_group;
}

/* How many blocks the group really has: the last one is short. */
static uint32_t g_blocks(const vibeos_ext2_t *fs, uint32_t g) {
    uint64_t left = fs->blocks_count - g_start(fs, g);

    return left < fs->blocks_per_group ? (uint32_t)left : fs->blocks_per_group;
}

/* sparse_super keeps a copy of the superblock and the descriptors in groups 0,
 * 1 and the powers of 3, 5 and 7. */
static int group_has_super(const vibeos_ext2_t *fs, uint32_t g) {
    uint32_t p;

    if ((fs->ro_compat & RO_COMPAT_SPARSE_SUPER) == 0u || g <= 1u) {
        return 1;
    }
    for (p = 3u; p <= 7u; p += 2u) {
        uint64_t x = p;

        while (x < g) {
            x *= p;
        }
        if (x == g) {
            return 1;
        }
    }
    return 0;
}

static void bitmap_pad(const vibeos_ext2_t *fs, uint8_t *buf, uint32_t valid_bits, uint32_t group_bits) {
    uint32_t i;

    /* Bits for blocks or inodes the group does not have are set, and so is
     * everything in the block after the bitmap's own bytes. */
    for (i = valid_bits; i < group_bits; i++) {
        bit_set(buf, i);
    }
    for (i = group_bits / 8u; i < fs->block_size; i++) {
        buf[i] = 0xFFu;
    }
}

/* The block bitmap of a group nobody has allocated from (BLOCK_UNINIT): what
 * mkfs left unwritten and Linux builds on first use - the copy of the
 * superblock and descriptors the group carries, and whatever of ANY group's
 * bitmaps and inode table lies inside it (flex_bg puts sixteen groups' worth
 * in group 0, and a group can hold another's). */
static int build_block_bitmap(vibeos_ext2_t *fs, uint32_t g, uint8_t *buf) {
    uint8_t d[GD_MAX];
    uint64_t gs = g_start(fs, g);
    uint32_t nb = g_blocks(fs, g), h, i;
    uint32_t itable_blocks = (fs->inodes_per_group * fs->inode_size + fs->block_size - 1u) / fs->block_size;

    memset(buf, 0, fs->block_size);
    if (group_has_super(fs, g)) {
        uint32_t gdt = (uint32_t)(((uint64_t)fs->group_count * fs->desc_size + fs->block_size - 1u) / fs->block_size);
        uint32_t n = 1u + gdt + le16(fs->sb + 0xCEu);

        for (i = 0; i < n && i < nb; i++) {
            bit_set(buf, i);
        }
    }
    for (h = 0; h < fs->group_count; h++) {
        uint64_t at[3];
        uint32_t k;

        if (gd_read(fs, h, d) != 0) {
            return -VIBEOS_EIO;
        }
        at[0] = gd_get64(fs, d, 0x00u, 0x20u);
        at[1] = gd_get64(fs, d, 0x04u, 0x24u);
        at[2] = gd_get64(fs, d, 0x08u, 0x28u);
        for (k = 0; k < 3u; k++) {
            uint32_t len = k == 2u ? itable_blocks : 1u;

            for (i = 0; i < len; i++) {
                uint64_t b = at[k] + i;

                if (b >= gs && b < gs + nb) {
                    bit_set(buf, (uint32_t)(b - gs));
                }
            }
        }
    }
    bitmap_pad(fs, buf, nb, fs->blocks_per_group);
    return 0;
}

static uint32_t bitmap_csum_get(const vibeos_ext2_t *fs, const uint8_t *d, uint32_t lo, uint32_t hi) {
    return gd_get16x2(fs, d, lo, hi);
}

/* A group's block bitmap into `buf` (wbuf2), checked against the descriptor. */
static int bb_load(vibeos_ext2_t *fs, uint32_t g, const uint8_t *d, uint8_t *buf) {
    uint32_t want, got;

    if ((le16(d + 0x12u) & BG_BLOCK_UNINIT) != 0u) {
        return build_block_bitmap(fs, g, buf);
    }
    if (ext2_read_block(fs, gd_get64(fs, d, 0x00u, 0x20u), buf) != 0) {
        return -VIBEOS_EIO;
    }
    got = crc32c(fs->csum_seed, buf, fs->blocks_per_group / 8u);
    want = bitmap_csum_get(fs, d, 0x18u, 0x38u);
    if (!gd_wide(fs)) {
        got &= 0xFFFFu;
    }
    if (got != want) {
        ext2_csum_bad(fs, g);
        return -VIBEOS_EIO;
    }
    return 0;
}

static int bb_store(vibeos_ext2_t *fs, uint8_t *d, const uint8_t *buf) {
    uint32_t c = crc32c(fs->csum_seed, buf, fs->blocks_per_group / 8u);

    gd_put16x2(fs, d, 0x18u, 0x38u, c);
    return blk_write(fs, gd_get64(fs, d, 0x00u, 0x20u), buf);
}

static int ib_load(vibeos_ext2_t *fs, uint32_t g, const uint8_t *d, uint8_t *buf) {
    uint32_t want, got;

    if ((le16(d + 0x12u) & BG_INODE_UNINIT) != 0u) {
        memset(buf, 0, fs->block_size);
        bitmap_pad(fs, buf, fs->inodes_per_group, fs->inodes_per_group);
        return 0;
    }
    if (ext2_read_block(fs, gd_get64(fs, d, 0x04u, 0x24u), buf) != 0) {
        return -VIBEOS_EIO;
    }
    got = crc32c(fs->csum_seed, buf, fs->inodes_per_group / 8u);
    want = bitmap_csum_get(fs, d, 0x1Au, 0x3Au);
    if (!gd_wide(fs)) {
        got &= 0xFFFFu;
    }
    if (got != want) {
        ext2_csum_bad(fs, g);
        return -VIBEOS_EIO;
    }
    return 0;
}

static int ib_store(vibeos_ext2_t *fs, uint8_t *d, const uint8_t *buf) {
    uint32_t c = crc32c(fs->csum_seed, buf, fs->inodes_per_group / 8u);

    gd_put16x2(fs, d, 0x1Au, 0x3Au, c);
    return blk_write(fs, gd_get64(fs, d, 0x04u, 0x24u), buf);
}

/* ---- allocating and freeing blocks ---------------------------------------- */

/* A run of free blocks in group `g` at or after `start_bit`, up to `want`.
 * 0 with the run; 1 when the group has none there; negative on a failure. */
/* The end of the reservation of another file that holds `blk`, or 0. */
static uint64_t pa_other(const vibeos_ext2_t *fs, uint64_t blk) {
    uint32_t i;

    for (i = 0; i < sizeof(fs->pa) / sizeof(fs->pa[0]); i++) {
        if (fs->pa[i].ino != 0u && fs->pa[i].ino != fs->alloc_ino && blk >= fs->pa[i].start &&
            blk - fs->pa[i].start < fs->pa[i].len) {
            return fs->pa[i].start + fs->pa[i].len;
        }
    }
    return 0;
}

static void pa_drop(vibeos_ext2_t *fs, uint32_t ino) {
    uint32_t i;

    for (i = 0; i < sizeof(fs->pa) / sizeof(fs->pa[0]); i++) {
        if (ino == 0u || fs->pa[i].ino == ino) {
            fs->pa[i].ino = 0;
        }
    }
}

/* `ino` has just been given blocks up to `end` at the end of a file of
 * `blocks`: keep what follows for it, as many as the file has - so a file that
 * keeps growing keeps a window in proportion, as Linux's normalised request -
 * from 16 to 2048. */
static void pa_set(vibeos_ext2_t *fs, uint32_t ino, uint64_t end, uint64_t blocks) {
    uint32_t i, len = 16;

    while (len < blocks && len < 2048u) {
        len <<= 1;
    }
    for (i = 0; i < sizeof(fs->pa) / sizeof(fs->pa[0]) && fs->pa[i].ino != ino; i++) {
    }
    if (i == sizeof(fs->pa) / sizeof(fs->pa[0])) {
        i = fs->pa_next++ % (uint32_t)(sizeof(fs->pa) / sizeof(fs->pa[0]));
    }
    fs->pa[i].ino = ino;
    fs->pa[i].start = end;
    fs->pa[i].len = len;
}

static int balloc_group(vibeos_ext2_t *fs, uint32_t g, uint32_t start_bit, uint32_t want, uint64_t *first,
                        uint32_t *got) {
    uint8_t d[GD_MAX];
    uint8_t *bm = fs->wbuf2;
    uint32_t nb = g_blocks(fs, g), b, n;

    if (gd_read(fs, g, d) != 0) {
        return -VIBEOS_EIO;
    }
    if (GD_FREE_BLOCKS(fs, d) == 0u) {
        return 1;
    }
    if (bb_load(fs, g, d, bm) != 0) {
        return -VIBEOS_EIO;
    }
    b = start_bit;
    while (b < nb) {
        uint64_t skip;

        if (bit_get(bm, b)) {
            b++;
            continue;
        }
        skip = pa_other(fs, g_start(fs, g) + b);
        if (skip == 0u) {
            break;   /* free and nobody's reservation */
        }
        /* Past the reservation, which ends after this block. */
        b = skip - g_start(fs, g) < nb ? (uint32_t)(skip - g_start(fs, g)) : nb;
    }
    if (b >= nb) {
        return 1;
    }
    for (n = 0; n < want && b + n < nb && !bit_get(bm, b + n) && pa_other(fs, g_start(fs, g) + b + n) == 0u; n++) {
        bit_set(bm, b + n);
    }
    if (bb_store(fs, d, bm) != 0) {
        return -VIBEOS_EIO;
    }
    gd_put16x2(fs, d, 0x0Cu, 0x2Cu, GD_FREE_BLOCKS(fs, d) - n);
    /* The bitmap is on the volume now, so the group is no longer one whose
     * bitmap is implied. */
    st16(d + 0x12u, le16(d + 0x12u) & ~BG_BLOCK_UNINIT);
    if (gd_write(fs, g, d) != 0) {
        return -VIBEOS_EIO;
    }
    *first = g_start(fs, g) + b;
    *got = n;
    return sb_free_add(fs, -(int64_t)n, 0) == 0 ? 0 : -VIBEOS_EIO;
}

/* Up to `want` contiguous blocks, as near `goal` as there are: the group of the
 * goal from the goal on, then the groups after it, then the start of its own.
 * A file's next block is asked for at the end of its last, so an append that
 * can extend the extent does. */
/* The blocks the volume keeps for the superuser (s_r_blocks_count, M-159),
 * so that a user who fills it leaves room for root to repair it - mkfs keeps
 * five percent. They were handed to anybody. */
static uint64_t sb_reserved_blocks(const vibeos_ext2_t *fs) {
    uint64_t r = le32(fs->sb + 0x08u);

    if ((fs->incompat & INCOMPAT_64BIT) != 0u) {
        r |= (uint64_t)le32(fs->sb + 0x154u) << 32;
    }
    return r;
}

static int balloc(vibeos_ext2_t *fs, uint64_t goal, uint32_t want, uint64_t *start, uint32_t *got) {
    uint32_t g0, b0, k;

    if (sb_free_blocks(fs) == 0u ||
        (sb_free_blocks(fs) <= sb_reserved_blocks(fs) && !vibeos_fs_privileged())) {
        return -VIBEOS_ENOSPC;
    }
    if (want == 0u || want > 32768u) {
        want = want == 0u ? 1u : 32768u;
    }
    if (goal < fs->first_data_block || goal >= fs->blocks_count) {
        goal = fs->first_data_block;
    }
    g0 = (uint32_t)((goal - fs->first_data_block) / fs->blocks_per_group);
    b0 = (uint32_t)((goal - fs->first_data_block) % fs->blocks_per_group);
    for (k = 0; k <= fs->group_count; k++) {
        uint32_t g = (g0 + k) % fs->group_count;
        int r;

        if (k == fs->group_count && b0 == 0u) {
            break;
        }
        r = balloc_group(fs, g, k == 0u ? b0 : 0u, want, start, got);
        if (r <= 0) {
            return r;
        }
    }
    /* What is left is reserved: the reservations go, and the blocks with them. */
    for (k = 0; k < sizeof(fs->pa) / sizeof(fs->pa[0]) && fs->pa[k].ino == 0u; k++) {
    }
    if (k < sizeof(fs->pa) / sizeof(fs->pa[0])) {
        pa_drop(fs, 0);
        return balloc(fs, goal, want, start, got);
    }
    return -VIBEOS_ENOSPC;
}

static int bfree(vibeos_ext2_t *fs, uint64_t start, uint64_t count) {
    uint8_t d[GD_MAX];
    uint8_t *bm = fs->wbuf2;

    ext4_j_freed(fs, start, count);

    while (count > 0u) {
        uint32_t g, bit, nb, n, freed = 0, i;

        if (start < fs->first_data_block || start >= fs->blocks_count) {
            (void)ext2_fault(fs, start);
            return -VIBEOS_EIO;
        }
        g = (uint32_t)((start - fs->first_data_block) / fs->blocks_per_group);
        bit = (uint32_t)((start - fs->first_data_block) % fs->blocks_per_group);
        nb = g_blocks(fs, g);
        n = count < (uint64_t)(nb - bit) ? (uint32_t)count : nb - bit;
        if (gd_read(fs, g, d) != 0) {
            return -VIBEOS_EIO;
        }
        if ((le16(d + 0x12u) & BG_BLOCK_UNINIT) != 0u) {
            /* Nothing was ever allocated in this group: a block named inside
             * it is a pointer from a corrupt tree, and freeing it would write
             * a bitmap the group was never meant to have. */
            (void)ext2_fault(fs, start);
            return -VIBEOS_EIO;
        }
        if (bb_load(fs, g, d, bm) != 0) {
            return -VIBEOS_EIO;
        }
        for (i = 0; i < n; i++) {
            if (bit_get(bm, bit + i)) {
                bit_clr(bm, bit + i);
                freed++;
            }
        }
        if (bb_store(fs, d, bm) != 0) {
            return -VIBEOS_EIO;
        }
        gd_put16x2(fs, d, 0x0Cu, 0x2Cu, GD_FREE_BLOCKS(fs, d) + freed);
        if (gd_write(fs, g, d) != 0 || sb_free_add(fs, (int64_t)freed, 0) != 0) {
            return -VIBEOS_EIO;
        }
        start += n;
        count -= n;
    }
    return 0;
}

/* ---- inodes: allocating, reading, writing --------------------------------- */

/* Where a new directory starts looking (E4-011), after Linux's Orlov
 * allocator: a directory under the root is a new tree of its own and goes to
 * the group with the fewest directories among those with at least the
 * average of free inodes and free blocks - the count of directories is what
 * spreads them, so the search needs no random start as Linux's has; a deeper
 * directory stays in its
 * parent's group while that group is not crowded - fewer directories than the
 * average plus a sixteenth of a group's inodes, and no less than the average
 * of free inodes and blocks less a quarter of a group - else the next group
 * from there that is not. Files stay with their directory, which is what puts
 * a tree's files near each other and different trees apart. -1: no group is
 * better than first-fit from the parent's. */
static int64_t orlov_group(vibeos_ext2_t *fs, uint32_t parent, uint32_t pg) {
    uint8_t d[GD_MAX];
    uint32_t n = fs->group_count, k, best_dirs = 0xFFFFFFFFu;
    uint64_t free_i = le32(fs->sb + 0x10u), free_b = sb_free_blocks(fs), dirs = 0;
    uint64_t avg_i = free_i / n, avg_b = free_b / n;
    int64_t best = -1;

    if (n < 2u) {
        return -1;
    }
    for (k = 0; k < n; k++) {
        if (gd_read(fs, k, d) != 0) {
            return -1;
        }
        dirs += GD_USED_DIRS(fs, d);
    }
    if (parent == 2u) {
        for (k = 0; k < n; k++) {
            uint32_t g = k;

            if (gd_read(fs, g, d) != 0) {
                return -1;
            }
            if (GD_FREE_INODES(fs, d) >= avg_i && GD_FREE_INODES(fs, d) > 0u && GD_FREE_BLOCKS(fs, d) >= avg_b &&
                GD_USED_DIRS(fs, d) < best_dirs) {
                best_dirs = GD_USED_DIRS(fs, d);
                best = g;
            }
        }
        return best;
    }
    {
        uint64_t max_dirs = dirs / n + fs->inodes_per_group / 16u;
        uint64_t min_i = avg_i > fs->inodes_per_group / 4u ? avg_i - fs->inodes_per_group / 4u : 1u;
        uint64_t min_b = avg_b > fs->blocks_per_group / 4u ? avg_b - fs->blocks_per_group / 4u : 1u;

        for (k = 0; k < n; k++) {
            uint32_t g = (pg + k) % n;

            if (gd_read(fs, g, d) != 0) {
                return -1;
            }
            if (GD_USED_DIRS(fs, d) < max_dirs && GD_FREE_INODES(fs, d) >= min_i &&
                GD_FREE_BLOCKS(fs, d) >= min_b) {
                return g;
            }
        }
    }
    return -1;
}

static int ialloc(vibeos_ext2_t *fs, uint32_t parent, int is_dir, uint32_t *out) {
    uint8_t d[GD_MAX];
    uint8_t *bm = fs->wbuf2;
    uint32_t g0, k, first;

    if (le32(fs->sb + 0x10u) == 0u) {
        return -VIBEOS_ENOSPC;
    }
    /* Inodes below s_first_ino are the filesystem's own - 2 is the root, 8
     * the journal - whatever the bitmap says of them (M-237): a bitmap that
     * leaves one clear handed it out. Revision 0 has no field and means 11. */
    first = le32(fs->sb + 0x4Cu) >= 1u ? le32(fs->sb + 0x54u) : 11u;
    if (first < 11u) {
        first = 11u;
    }
    g0 = parent > 0u ? (parent - 1u) / fs->inodes_per_group : 0u;
    if (g0 >= fs->group_count) {
        g0 = 0u;
    }
    if (is_dir) {
        int64_t og = orlov_group(fs, parent, g0);

        if (og >= 0) {
            g0 = (uint32_t)og;
        }
    }
    for (k = 0; k < fs->group_count; k++) {
        uint32_t g = (g0 + k) % fs->group_count, i, used_to;

        if (gd_read(fs, g, d) != 0) {
            return -VIBEOS_EIO;
        }
        if (GD_FREE_INODES(fs, d) == 0u) {
            continue;
        }
        if (ib_load(fs, g, d, bm) != 0) {
            return -VIBEOS_EIO;
        }
        i = 0;
        if ((uint64_t)g * fs->inodes_per_group + 1u < first) {
            uint64_t skip = first - 1u - (uint64_t)g * fs->inodes_per_group;

            i = skip >= fs->inodes_per_group ? fs->inodes_per_group : (uint32_t)skip;
        }
        for (; i < fs->inodes_per_group && bit_get(bm, i); i++) {
        }
        if (i >= fs->inodes_per_group) {
            continue;
        }
        bit_set(bm, i);
        if (ib_store(fs, d, bm) != 0) {
            return -VIBEOS_EIO;
        }
        gd_put16x2(fs, d, 0x0Eu, 0x2Eu, GD_FREE_INODES(fs, d) - 1u);
        if (is_dir) {
            gd_put16x2(fs, d, 0x10u, 0x30u, GD_USED_DIRS(fs, d) + 1u);
        }
        /* The tail of the table nobody has used is not read by Linux or
         * e2fsck, so the count of it moves down past this inode. */
        used_to = fs->inodes_per_group - GD_ITABLE_UNUSED(fs, d);
        if (i + 1u > used_to) {
            gd_put16x2(fs, d, 0x1Cu, 0x32u, fs->inodes_per_group - (i + 1u));
        }
        st16(d + 0x12u, le16(d + 0x12u) & ~BG_INODE_UNINIT);
        if (gd_write(fs, g, d) != 0 || sb_free_add(fs, 0, -1) != 0) {
            return -VIBEOS_EIO;
        }
        *out = g * fs->inodes_per_group + i + 1u;
        return 0;
    }
    return -VIBEOS_ENOSPC;
}

static int ifree(vibeos_ext2_t *fs, uint32_t ino, int is_dir) {
    uint8_t d[GD_MAX];
    uint8_t *bm = fs->wbuf2;
    uint32_t g = (ino - 1u) / fs->inodes_per_group, i = (ino - 1u) % fs->inodes_per_group;

    if (g >= fs->group_count || gd_read(fs, g, d) != 0 || ib_load(fs, g, d, bm) != 0) {
        return -VIBEOS_EIO;
    }
    if (!bit_get(bm, i)) {
        (void)ext2_fault(fs, ino);   /* freeing an inode that was free: must be zero, and the volume is told */
        return -VIBEOS_EIO;
    }
    bit_clr(bm, i);
    if (ib_store(fs, d, bm) != 0) {
        return -VIBEOS_EIO;
    }
    gd_put16x2(fs, d, 0x0Eu, 0x2Eu, GD_FREE_INODES(fs, d) + 1u);
    if (is_dir && GD_USED_DIRS(fs, d) > 0u) {
        gd_put16x2(fs, d, 0x10u, 0x30u, GD_USED_DIRS(fs, d) - 1u);
    }
    if (gd_write(fs, g, d) != 0 || sb_free_add(fs, 0, 1) != 0) {
        return -VIBEOS_EIO;
    }
    return 0;
}

/* The inode's checksum, over the whole inode with both halves read as zero
 * (the reader's piecewise sum is exactly this). */
static void inode_csum_set(const vibeos_ext2_t *fs, uint32_t ino, uint8_t *inode) {
    uint32_t c;

    st16(inode + 0x7Cu, 0);
    st16(inode + 0x82u, 0);
    c = crc32c(ext2_inode_seed(fs, ino, inode), inode, fs->inode_size);
    st16(inode + 0x7Cu, c);
    st16(inode + 0x82u, c >> 16);
}

static int inode_put(vibeos_ext2_t *fs, uint32_t ino, uint8_t *inode) {
    uint8_t sector[VIBEOS_BLOCK_SIZE];
    uint64_t table, blk;
    uint32_t group = (ino - 1u) / fs->inodes_per_group, index = (ino - 1u) % fs->inodes_per_group;
    uint32_t per = fs->block_size / fs->inode_size, off, i;
    uint64_t lba;

    if (le16(inode + 0x80u) < 4u) {
        return -VIBEOS_EOPNOTSUPP;   /* an inode whose checksum is 16 bits wide */
    }
    if (group >= fs->group_count || ext2_inode_table(fs, group, &table) != 0) {
        return -VIBEOS_EIO;
    }
    inode_csum_set(fs, ino, inode);
    blk = table + index / per;
    off = (index % per) * fs->inode_size;
    if (blk >= fs->blocks_count) {
        return -VIBEOS_EIO;
    }
    lba = fs->part_lba + blk * (fs->block_size / VIBEOS_BLOCK_SIZE) + off / VIBEOS_BLOCK_SIZE;
    if (ext2_sec_read(fs, lba, sector) != 0) {
        return -VIBEOS_EIO;
    }
    for (i = 0; i < fs->inode_size; i++) {
        sector[off % VIBEOS_BLOCK_SIZE + i] = inode[i];
    }
    /* What the reader holds of this inode is the old one. */
    __atomic_store_n(&fs->cached_ino, 0u, __ATOMIC_RELEASE);
    return ext4_j_meta_write(fs, lba, sector);
}

static int inode_get(vibeos_ext2_t *fs, uint32_t ino, uint8_t *inode) {
    return ext2_read_inode(fs, ino, inode) == 0 ? 0 : -VIBEOS_EIO;
}

/* ---- times ---------------------------------------------------------------- */


/* i_atime, i_ctime, i_mtime and their _extra words (nanoseconds in the top 30
 * bits, two more bits of seconds below). The extra words exist when the
 * inode's extra size reaches them. */
static void time_set(uint8_t *inode, uint32_t off, uint32_t extra, uint64_t ns) {
    uint64_t secs = ns / NS;

    st32(inode + off, (uint32_t)secs);
    if (le16(inode + 0x80u) >= extra + 4u - 0x80u) {
        st32(inode + extra, (uint32_t)(((ns % NS) << 2) | ((secs >> 32) & 3u)));
    }
}

static uint64_t time_get(const uint8_t *inode, uint32_t off, uint32_t extra) {
    uint64_t secs = le32(inode + off), nsec = 0;

    if (le16(inode + 0x80u) >= extra + 4u - 0x80u) {
        uint32_t x = le32(inode + extra);

        secs |= (uint64_t)(x & 3u) << 32;
        nsec = x >> 2;
    }
    return secs * NS + nsec;
}

#define T_ATIME 0x08u, 0x8Cu
#define T_CTIME 0x0Cu, 0x84u
#define T_MTIME 0x10u, 0x88u

/* A change to a file's data or its directory entries: mtime and ctime. */
static void touch_mc(uint8_t *inode) {
    uint64_t now = vibeos_fs_now_ns();

    time_set(inode, T_MTIME, now);
    time_set(inode, T_CTIME, now);
}

static void touch_c(uint8_t *inode) {
    time_set(inode, T_CTIME, vibeos_fs_now_ns());
}

/* ---- extents: a file's tree as a list ------------------------------------- */

static uint32_t e_len(const vibeos_ext2_t *fs, uint32_t i) {
    uint32_t l = fs->ext[i].len;

    return l > 32768u ? l - 32768u : l;
}

static int e_uninit(const vibeos_ext2_t *fs, uint32_t i) {
    return fs->ext[i].len > 32768u;
}

static uint64_t e_start(const vibeos_ext2_t *fs, uint32_t i) {
    return ((uint64_t)fs->ext[i].start_hi << 32) | fs->ext[i].start_lo;
}

static void e_put(vibeos_ext2_t *fs, uint32_t i, uint32_t lblk, uint32_t len, int uninit, uint64_t start) {
    fs->ext[i].lblk = lblk;
    fs->ext[i].len = (uint16_t)(uninit ? len + 32768u : len);
    fs->ext[i].start_hi = (uint16_t)(start >> 32);
    fs->ext[i].start_lo = (uint32_t)start;
}

/* What fits: four extents in the inode, or four leaf blocks of (bs-12)/12
 * under it. A deeper tree is not written; one this long is EFBIG. */
static uint32_t ext_per_leaf(const vibeos_ext2_t *fs) {
    return (fs->block_size - 12u) / 12u;
}

static uint32_t ext_cap(const vibeos_ext2_t *fs) {
    uint32_t c = 4u * ext_per_leaf(fs);

    return c > EXT_CAP_MAX ? EXT_CAP_MAX : c;
}

static int leaf_csum_ok(vibeos_ext2_t *fs, uint32_t ino, const uint8_t *inode, const uint8_t *leaf) {
    uint32_t at = 12u + le16(leaf + 4u) * 12u;

    return at + 4u <= fs->block_size &&
           crc32c(ext2_inode_seed(fs, ino, inode), leaf, at) == le32(leaf + at);
}

/* ---- the tree's index levels (E4-008) -------------------------------------
 * A node is the root (60 bytes in the inode, four entries) or a block; an index
 * entry is a key - the first file block under it - and the child's block. */
static uint64_t x_child(const uint8_t *x) {
    return le32(x + 4u) | ((uint64_t)le16(x + 8u) << 32);
}

static void x_put(uint8_t *x, uint32_t key, uint64_t child) {
    st32(x, key);
    st32(x + 4u, (uint32_t)child);
    st16(x + 8u, (uint32_t)(child >> 32));
    st16(x + 10u, 0);
}

/* The entry whose key is the last at or below `lblk`; the first if none is. */
static uint32_t node_slot(const uint8_t *n, uint32_t lblk) {
    uint32_t e = le16(n + 2u), j = 0;

    while (j + 1u < e && le32(n + 12u + (j + 1u) * 12u) <= lblk) {
        j++;
    }
    return j;
}

static void node_csum_set(vibeos_ext2_t *fs, uint32_t ino, const uint8_t *inode, uint8_t *blk) {
    uint32_t at = 12u + le16(blk + 4u) * 12u;

    st32(blk + at, crc32c(ext2_inode_seed(fs, ino, inode), blk, at));
}

/* An index block read into `b`: its header, its depth and its checksum. */
static int index_read(vibeos_ext2_t *fs, uint32_t ino, const uint8_t *inode, uint64_t blk, uint8_t *b) {
    if (ext2_read_block(fs, blk, b) != 0) {
        return -VIBEOS_EIO;
    }
    if (le16(b) != EXTENT_MAGIC || le16(b + 6u) != 1u || le16(b + 2u) == 0u || le16(b + 2u) > le16(b + 4u) ||
        12u + (uint32_t)le16(b + 4u) * 12u + 4u > fs->block_size || !leaf_csum_ok(fs, ino, inode, b)) {
        ext2_csum_bad(fs, blk);
        return -VIBEOS_EIO;
    }
    return 0;
}

/* Read the file's extents into fs->ext: all of them when they sit in the inode,
 * else the window around file block `lblk` (fs->win). Uses wbuf. */
static int ext_load(vibeos_ext2_t *fs, uint32_t ino, const uint8_t *inode, uint32_t lblk) {
    const uint8_t *r = inode + 40u;
    uint32_t entries = le16(r + 2u), depth = le16(r + 6u), n = 0, i, k;
    uint8_t *leaf = fs->wbuf;

    fs->ext_n = 0;
    fs->win.on = 0;
    if ((le32(inode + 0x20u) & INODE_FLAG_EXTENTS) == 0u) {
        return -VIBEOS_EOPNOTSUPP;
    }
    if (le16(r) != EXTENT_MAGIC || entries > 4u || le16(r + 4u) < entries) {
        return -VIBEOS_EIO;
    }
    if (depth > 2u) {
        return -VIBEOS_EFBIG;   /* three index levels: more than any file this writer is given */
    }
    if (depth > 0u) {
        uint64_t keys_child[3], next = 0x100000000ull, lo = 0;
        uint32_t pe, j, first, count, rslot = 0, kfirst;
        uint64_t parent = 0;
        const uint8_t *pn = r;

        if (entries == 0u) {
            return -VIBEOS_EIO;
        }
        if (depth == 2u) {
            rslot = node_slot(r, lblk);
            parent = x_child(r + 12u + rslot * 12u);
            if (rslot + 1u < entries) {
                next = le32(r + 12u + (rslot + 1u) * 12u);
            }
            if (rslot > 0u) {
                lo = le32(r + 12u + rslot * 12u);
            }
            if (index_read(fs, ino, inode, parent, leaf) != 0) {
                return -VIBEOS_EIO;
            }
            pn = leaf;
        }
        pe = le16(pn + 2u);
        j = node_slot(pn, lblk);
        first = j > 0u ? j - 1u : 0u;
        count = pe - first < 3u ? pe - first : 3u;
        if (first > 0u) {
            lo = le32(pn + 12u + first * 12u);
        }
        if (first + count < pe) {
            next = le32(pn + 12u + (first + count) * 12u);
        }
        kfirst = le32(pn + 12u + first * 12u);
        for (k = 0; k < count; k++) {
            keys_child[k] = x_child(pn + 12u + (first + k) * 12u);
        }
        /* pn may be wbuf: everything needed from it is copied out above. */
        for (k = 0; k < count; k++) {
            uint64_t child = keys_child[k];
            uint32_t cnt;

            if (ext2_read_block(fs, child, leaf) != 0) {
                return -VIBEOS_EIO;
            }
            cnt = le16(leaf + 2u);
            if (le16(leaf) != EXTENT_MAGIC || le16(leaf + 6u) != 0u || cnt > le16(leaf + 4u) ||
                12u + (uint32_t)le16(leaf + 4u) * 12u + 4u > fs->block_size || !leaf_csum_ok(fs, ino, inode, leaf)) {
                ext2_csum_bad(fs, child);
                return -VIBEOS_EIO;
            }
            for (i = 0; i < cnt; i++) {
                const uint8_t *e = leaf + 12u + i * 12u;

                if (n >= ext_cap(fs)) {
                    return -VIBEOS_EIO;
                }
                fs->ext[n].lblk = le32(e);
                fs->ext[n].len = le16(e + 4u);
                fs->ext[n].start_hi = le16(e + 6u);
                fs->ext[n].start_lo = le32(e + 8u);
                n++;
            }
            fs->win.leaf[k] = child;
        }
        fs->win.on = 1;
        fs->win.ino = ino;
        fs->win.depth = depth;
        fs->win.parent = parent;
        fs->win.rslot = rslot;
        fs->win.first = first;
        fs->win.count = count;
        fs->win.first_key = kfirst;
        fs->win.lo = lo;
        fs->win.hi = next;
        fs->win.data = 0;
        for (i = 0; i < n; i++) {
            fs->win.data += (uint64_t)(fs->ext[i].len > 32768u ? fs->ext[i].len - 32768u : fs->ext[i].len);
            if (fs->ext[i].lblk < lo || (uint64_t)fs->ext[i].lblk + (fs->ext[i].len > 32768u ? fs->ext[i].len - 32768u : fs->ext[i].len) > next) {
                (void)ext2_fault(fs, ino);
                return -VIBEOS_EIO;   /* an extent outside what its parent says the leaf holds */
            }
        }
    } else {
        for (i = 0; i < entries; i++) {
            const uint8_t *e = r + 12u + i * 12u;

            fs->ext[n].lblk = le32(e);
            fs->ext[n].len = le16(e + 4u);
            fs->ext[n].start_hi = le16(e + 6u);
            fs->ext[n].start_lo = le32(e + 8u);
            n++;
        }
    }
    /* Sorted and not overlapping, or the list is not a file's. */
    for (i = 0; i < n; i++) {
        if (e_len(fs, i) == 0u || (i > 0u && fs->ext[i].lblk < fs->ext[i - 1u].lblk + e_len(fs, i - 1u))) {
            (void)ext2_fault(fs, ino);
            return -VIBEOS_EIO;
        }
    }
    fs->ext_n = n;
    return 0;
}

static void set_blocks(uint8_t *inode, uint64_t blocks512) {
    st32(inode + 0x1Cu, (uint32_t)blocks512);
    st16(inode + 0x74u, (uint32_t)(blocks512 >> 32));
}

/* Write the list back as the file's tree: in the inode if it is four extents or
 * fewer, else as leaf blocks under a root of index entries. The new leaves are
 * allocated and written before the inode names them, and the old ones freed
 * after, so a failure to find room leaves the tree as it was. Sets i_blocks
 * from the list (data, leaves, the attribute block if there is one). The caller
 * writes the inode. Uses wbuf. */
/* i_blocks moved by `delta` volume blocks: a window's store knows what it
 * changed, not what the whole file holds. */
static void add_blocks(vibeos_ext2_t *fs, uint8_t *inode, int64_t delta) {
    uint64_t cur = le32(inode + 0x1Cu) | ((uint64_t)le16(inode + 0x74u) << 32);

    set_blocks(inode, (uint64_t)((int64_t)cur + delta * (int64_t)(fs->block_size / VIBEOS_BLOCK_SIZE)));
}

/* Room in the window's parent for `need` entries more (E4-008). A full root
 * becomes an index block under a root of one entry - the tree one level
 * deeper - and a full index block is split in two under the root, at a point
 * that keeps the window's leaves on one side. The tree is whole after each
 * step; only where the window's leaves are listed moves. */
static int tree_make_room(vibeos_ext2_t *fs, uint32_t ino, uint8_t *inode, uint32_t need) {
    uint8_t *r = inode + 40u, *b = fs->wbuf;
    uint32_t ipb = ext_per_leaf(fs), bs = fs->block_size, pe, re, h, got;
    uint64_t x, ykey;
    int rc;

    if (fs->win.depth == 1u) {
        pe = le16(r + 2u);
        if (pe + need <= 4u) {
            return 0;
        }
        rc = balloc(fs, fs->win.leaf[0], 1u, &x, &got);
        if (rc != 0) {
            return rc;
        }
        memset(b, 0, bs);
        st16(b, EXTENT_MAGIC);
        st16(b + 2u, pe);
        st16(b + 4u, ipb);
        st16(b + 6u, 1u);
        memcpy(b + 12u, r + 12u, pe * 12u);
        node_csum_set(fs, ino, inode, b);
        if (blk_write(fs, x, b) != 0) {
            return -VIBEOS_EIO;
        }
        memset(r + 12u, 0, 48u);
        st16(r + 2u, 1u);
        st16(r + 6u, 2u);
        x_put(r + 12u, le32(b + 12u), x);
        add_blocks(fs, inode, 1);
        fs->win.depth = 2u;
        fs->win.parent = x;
        fs->win.rslot = 0;
        return 0;
    }
    rc = index_read(fs, ino, inode, fs->win.parent, b);
    if (rc != 0) {
        return rc;
    }
    pe = le16(b + 2u);
    if (pe + need <= ipb) {
        return 0;
    }
    re = le16(r + 2u);
    if (re >= 4u) {
        return -VIBEOS_EFBIG;   /* the root is full of full index blocks: a third level is not written */
    }
    h = fs->win.first >= pe / 2u ? fs->win.first : fs->win.first + fs->win.count;
    if (h == 0u || h >= pe) {
        h = pe / 2u;
    }
    rc = balloc(fs, fs->win.parent, 1u, &x, &got);
    if (rc != 0) {
        return rc;
    }
    /* The upper half into the new block, then the lower half written back:
     * one buffer, so the parent is read twice. */
    ykey = le32(b + 12u + h * 12u);
    memmove(b + 12u, b + 12u + h * 12u, (pe - h) * 12u);
    memset(b + 12u + (pe - h) * 12u, 0, h * 12u);
    st16(b + 2u, pe - h);
    node_csum_set(fs, ino, inode, b);
    if (blk_write(fs, x, b) != 0) {
        return -VIBEOS_EIO;
    }
    rc = index_read(fs, ino, inode, fs->win.parent, b);
    if (rc != 0) {
        return rc;
    }
    memset(b + 12u + h * 12u, 0, (pe - h) * 12u);
    st16(b + 2u, h);
    node_csum_set(fs, ino, inode, b);
    if (blk_write(fs, fs->win.parent, b) != 0) {
        return -VIBEOS_EIO;
    }
    memmove(r + 12u + (fs->win.rslot + 2u) * 12u, r + 12u + (fs->win.rslot + 1u) * 12u,
            (re - fs->win.rslot - 1u) * 12u);
    x_put(r + 12u + (fs->win.rslot + 1u) * 12u, (uint32_t)ykey, x);
    st16(r + 2u, re + 1u);
    add_blocks(fs, inode, 1);
    if (fs->win.first >= h) {
        fs->win.parent = x;
        fs->win.rslot++;
        fs->win.first -= h;
    }
    return 0;
}

/* A window written back (E4-008): its extents as new leaves, spread evenly, in
 * the place of the leaves it was loaded from, and the parent's entries for
 * them - keyed, as Linux keys them, by each child's first file block, the
 * root's entry for an index block too. A parent left empty goes, and a root
 * left empty is a tree of depth 0 again. The list is stale after: whoever
 * changes the file again loads it again. */
static int ext_store_win(vibeos_ext2_t *fs, uint32_t ino, uint8_t *inode) {
    uint32_t bs = fs->block_size, per = ext_per_leaf(fs), n = fs->ext_n, nl, i, k, pe, total, tail, at;
    uint64_t newl[4], goal, data = 0;
    uint32_t firstof[5];
    uint8_t *r = inode + 40u, *b = fs->wbuf, *pn;
    int rc;

    nl = n == 0u ? 0u : (n + per - 1u) / per;
    if (nl > 4u) {
        return -VIBEOS_EFBIG;
    }
    if (nl > fs->win.count) {
        rc = tree_make_room(fs, ino, inode, nl - fs->win.count);
        if (rc != 0) {
            return rc;
        }
    }
    for (k = 0; k <= nl; k++) {   /* even shares: no leaf left nearly empty beside a full one */
        firstof[k] = nl == 0u ? 0u : (uint32_t)(((uint64_t)n * k) / nl);
    }
    goal = n > 0u ? e_start(fs, 0) : fs->win.leaf[0];
    for (k = 0; k < nl; k++) {
        uint32_t got;

        rc = balloc(fs, goal, 1u, &newl[k], &got);
        if (rc != 0) {
            for (i = 0; i < k; i++) {
                (void)bfree(fs, newl[i], 1u);
            }
            return rc;
        }
        goal = newl[k] + 1u;
    }
    for (k = 0; k < nl; k++) {
        uint32_t cnt = firstof[k + 1u] - firstof[k];

        at = 12u + per * 12u;
        memset(b, 0, bs);
        st16(b, EXTENT_MAGIC);
        st16(b + 2u, cnt);
        st16(b + 4u, per);
        for (i = 0; i < cnt; i++) {
            uint8_t *e = b + 12u + i * 12u;
            uint32_t j = firstof[k] + i;

            st32(e, fs->ext[j].lblk);
            st16(e + 4u, fs->ext[j].len);
            st16(e + 6u, fs->ext[j].start_hi);
            st32(e + 8u, fs->ext[j].start_lo);
        }
        st32(b + at, crc32c(ext2_inode_seed(fs, ino, inode), b, at));
        if (blk_write(fs, newl[k], b) != 0) {
            return -VIBEOS_EIO;
        }
    }
    if (fs->win.depth == 2u) {
        rc = index_read(fs, ino, inode, fs->win.parent, b);
        if (rc != 0) {
            return rc;
        }
        pn = b;
    } else {
        pn = r;
    }
    pe = le16(pn + 2u);
    if (fs->win.first + fs->win.count > pe) {
        return -VIBEOS_EIO;
    }
    tail = pe - fs->win.first - fs->win.count;
    total = pe - fs->win.count + nl;
    memmove(pn + 12u + (fs->win.first + nl) * 12u, pn + 12u + (fs->win.first + fs->win.count) * 12u, tail * 12u);
    for (k = 0; k < nl; k++) {
        x_put(pn + 12u + (fs->win.first + k) * 12u, fs->ext[firstof[k]].lblk, newl[k]);
    }
    if (total < pe) {
        memset(pn + 12u + total * 12u, 0, (pe - total) * 12u);
    }
    st16(pn + 2u, total);
    if (fs->win.depth == 2u) {
        uint32_t re = le16(r + 2u);

        if (total == 0u) {
            /* The index block is empty: it goes, and its entry in the root. */
            rc = bfree(fs, fs->win.parent, 1u);
            if (rc != 0) {
                return rc;
            }
            add_blocks(fs, inode, -1);
            memmove(r + 12u + fs->win.rslot * 12u, r + 12u + (fs->win.rslot + 1u) * 12u,
                    (re - fs->win.rslot - 1u) * 12u);
            memset(r + 12u + (re - 1u) * 12u, 0, 12u);
            st16(r + 2u, re - 1u);
            if (re == 1u) {
                st16(r + 6u, 0);   /* nothing left under the root */
            }
        } else {
            node_csum_set(fs, ino, inode, b);
            if (blk_write(fs, fs->win.parent, b) != 0) {
                return -VIBEOS_EIO;
            }
            st32(r + 12u + fs->win.rslot * 12u, le32(b + 12u));
        }
    } else if (total == 0u) {
        st16(r + 6u, 0);
    }
    for (k = 0; k < fs->win.count; k++) {
        rc = bfree(fs, fs->win.leaf[k], 1u);
        if (rc != 0) {
            return rc;
        }
    }
    for (i = 0; i < n; i++) {
        data += e_len(fs, i);
    }
    add_blocks(fs, inode, (int64_t)data - (int64_t)fs->win.data + (int64_t)nl - (int64_t)fs->win.count);
    fs->win.on = 0;
    fs->ext_n = 0;
    return 0;
}

static int ext_store(vibeos_ext2_t *fs, uint32_t ino, uint8_t *inode) {
    uint32_t bs = fs->block_size, per = ext_per_leaf(fs), n = fs->ext_n, nleaves = 0, nold = 0, i, k;
    uint64_t oldl[4], newl[4], data = 0, goal, blocks;
    uint8_t *r = inode + 40u, *leaf = fs->wbuf;

    /* A window is stored as one only for the file it was loaded from: a list
     * built by hand for a new inode once went to the windowed store of the
     * deep file loaded before it, and a mkdir failed. */
    if (fs->win.on && fs->win.ino == ino) {
        return ext_store_win(fs, ino, inode);
    }
    fs->win.on = 0;

    if (le16(r + 6u) == 1u) {
        nold = le16(r + 2u);
        if (nold > 4u) {
            return -VIBEOS_EIO;
        }
        for (i = 0; i < nold; i++) {
            oldl[i] = le32(r + 12u + i * 12u + 4u) | ((uint64_t)le16(r + 12u + i * 12u + 8u) << 32);
        }
    }
    if (n > 4u) {
        nleaves = (n + per - 1u) / per;
        if (nleaves > 4u) {
            return -VIBEOS_EFBIG;
        }
    }
    goal = n > 0u ? e_start(fs, 0) : g_start(fs, (ino - 1u) / fs->inodes_per_group);
    for (k = 0; k < nleaves; k++) {
        uint32_t got;
        int rc = balloc(fs, goal, 1u, &newl[k], &got);

        if (rc != 0) {
            uint32_t j;

            for (j = 0; j < k; j++) {   /* the leaves already taken go back */
                (void)bfree(fs, newl[j], 1u);
            }
            return rc;
        }
        goal = newl[k] + 1u;
    }
    for (k = 0; k < nleaves; k++) {
        uint32_t first = k * per, cnt = n - first < per ? n - first : per;
        uint32_t at = 12u + per * 12u;

        memset(leaf, 0, bs);
        st16(leaf, EXTENT_MAGIC);
        st16(leaf + 2u, cnt);
        st16(leaf + 4u, per);
        for (i = 0; i < cnt; i++) {
            uint8_t *e = leaf + 12u + i * 12u;

            st32(e, fs->ext[first + i].lblk);
            st16(e + 4u, fs->ext[first + i].len);
            st16(e + 6u, fs->ext[first + i].start_hi);
            st32(e + 8u, fs->ext[first + i].start_lo);
        }
        st32(leaf + at, crc32c(ext2_inode_seed(fs, ino, inode), leaf, at));
        if (blk_write(fs, newl[k], leaf) != 0) {
            for (i = 0; i < nleaves; i++) {
                (void)bfree(fs, newl[i], 1u);
            }
            return -VIBEOS_EIO;
        }
    }
    memset(r, 0, 60u);
    st16(r, EXTENT_MAGIC);
    st16(r + 4u, 4u);
    if (nleaves > 0u) {
        st16(r + 2u, nleaves);
        st16(r + 6u, 1u);
        for (k = 0; k < nleaves; k++) {
            uint8_t *x = r + 12u + k * 12u;

            st32(x, fs->ext[k * per].lblk);
            st32(x + 4u, (uint32_t)newl[k]);
            st16(x + 8u, (uint32_t)(newl[k] >> 32));
        }
    } else {
        st16(r + 2u, n);
        for (i = 0; i < n; i++) {
            uint8_t *e = r + 12u + i * 12u;

            st32(e, fs->ext[i].lblk);
            st16(e + 4u, fs->ext[i].len);
            st16(e + 6u, fs->ext[i].start_hi);
            st32(e + 8u, fs->ext[i].start_lo);
        }
    }
    for (i = 0; i < n; i++) {
        data += e_len(fs, i);
    }
    blocks = (data + nleaves + (le32(inode + 0x68u) != 0u ? 1u : 0u)) * (bs / VIBEOS_BLOCK_SIZE);
    set_blocks(inode, blocks);
    for (i = 0; i < nold; i++) {
        if (bfree(fs, oldl[i], 1u) != 0) {
            return -VIBEOS_EIO;
        }
    }
    return 0;
}

/* The first extent whose end is above `lblk`: the one that holds it, or the next
 * one after the hole it is in. */
static uint32_t ext_search(const vibeos_ext2_t *fs, uint32_t lblk) {
    uint32_t lo = 0, hi = fs->ext_n;

    while (lo < hi) {
        uint32_t mid = (lo + hi) / 2u;

        if ((uint64_t)fs->ext[mid].lblk + e_len(fs, mid) > lblk) {
            hi = mid;
        } else {
            lo = mid + 1u;
        }
    }
    return lo;
}

/* The volume block behind a file block, 0 for a hole; *uninit for an extent
 * that has not been written (it reads as zeros and holds whatever was there). */
static uint64_t ext_map(const vibeos_ext2_t *fs, uint32_t lblk, int *uninit) {
    uint32_t i = ext_search(fs, lblk);

    *uninit = 0;
    if (i < fs->ext_n && fs->ext[i].lblk <= lblk) {
        *uninit = e_uninit(fs, i);
        return e_start(fs, i) + (lblk - fs->ext[i].lblk);
    }
    return 0;
}

static void ext_remove(vibeos_ext2_t *fs, uint32_t i) {
    for (; i + 1u < fs->ext_n; i++) {
        fs->ext[i] = fs->ext[i + 1u];
    }
    fs->ext_n--;
}

/* Join extent `i` with its neighbours where they run on: the same kind
 * (written or not), contiguous in the file and on the volume, and not past what
 * one extent can say. This is what keeps a file written block by block one
 * extent. */
static void ext_merge_at(vibeos_ext2_t *fs, uint32_t i) {
    if (i + 1u < fs->ext_n && !e_uninit(fs, i) == !e_uninit(fs, i + 1u) &&
        fs->ext[i].lblk + e_len(fs, i) == fs->ext[i + 1u].lblk &&
        e_start(fs, i) + e_len(fs, i) == e_start(fs, i + 1u) &&
        e_len(fs, i) + e_len(fs, i + 1u) <= (e_uninit(fs, i) ? 32767u : 32768u)) {
        e_put(fs, i, fs->ext[i].lblk, e_len(fs, i) + e_len(fs, i + 1u), e_uninit(fs, i), e_start(fs, i));
        ext_remove(fs, i + 1u);
    }
    if (i > 0u) {
        ext_merge_at(fs, i - 1u);
    }
}

/* A new run into a hole: written, or unwritten (fallocate's, E4-011: blocks
 * taken that read as zeros until something is written there). */
static int ext_add_kind(vibeos_ext2_t *fs, uint32_t lblk, uint32_t count, uint64_t phys, int uninit) {
    uint32_t i = ext_search(fs, lblk), k, max = uninit ? 32767u : 32768u;

    if (fs->ext_n >= ext_cap(fs)) {
        /* Full: it still fits if it runs onto a neighbour of its kind. */
        int joins = (i > 0u && !e_uninit(fs, i - 1u) == !uninit && fs->ext[i - 1u].lblk + e_len(fs, i - 1u) == lblk &&
                     e_start(fs, i - 1u) + e_len(fs, i - 1u) == phys && e_len(fs, i - 1u) + count <= max) ||
                    (i < fs->ext_n && !e_uninit(fs, i) == !uninit && lblk + count == fs->ext[i].lblk &&
                     phys + count == e_start(fs, i) && count + e_len(fs, i) <= max);

        if (!joins) {
            return -VIBEOS_EFBIG;
        }
    }
    for (k = fs->ext_n; k > i; k--) {
        fs->ext[k] = fs->ext[k - 1u];
    }
    fs->ext_n++;
    e_put(fs, i, lblk, count, uninit, phys);
    ext_merge_at(fs, i);
    return 0;
}

static int ext_add(vibeos_ext2_t *fs, uint32_t lblk, uint32_t count, uint64_t phys) {
    return ext_add_kind(fs, lblk, count, phys, 0);
}

/* Make the one block `lblk` of an unwritten extent a written one: the extent
 * becomes up to three, and the middle - a block this write is about to fill,
 * from zeros - runs on into a written neighbour if there is one. The rest of
 * the unwritten extent keeps its blocks, and keeps reading as zeros. */
static int ext_make_init(vibeos_ext2_t *fs, uint32_t lblk) {
    uint32_t i = ext_search(fs, lblk), f, len, before, after, extra, k;
    uint64_t s;

    if (i >= fs->ext_n || fs->ext[i].lblk > lblk || !e_uninit(fs, i)) {
        return -VIBEOS_EIO;
    }
    f = fs->ext[i].lblk;
    len = e_len(fs, i);
    s = e_start(fs, i);
    before = lblk - f;
    after = len - before - 1u;
    extra = (before > 0u ? 1u : 0u) + (after > 0u ? 1u : 0u);
    if (fs->ext_n + extra > ext_cap(fs)) {
        return -VIBEOS_EFBIG;
    }
    for (k = fs->ext_n + extra; k > i + extra; k--) {
        fs->ext[k] = fs->ext[k - extra];
    }
    fs->ext_n += extra;
    k = i;
    if (before > 0u) {
        e_put(fs, k++, f, before, 1, s);
    }
    e_put(fs, k, lblk, 1u, 0, s + before);
    if (after > 0u) {
        e_put(fs, k + 1u, lblk + 1u, after, 1, s + before + 1u);
    }
    ext_merge_at(fs, k);
    return 0;
}

/* Drop every block of the file from `keep` on, freeing them. */
static int ext_truncate(vibeos_ext2_t *fs, uint32_t keep) {
    while (fs->ext_n > 0u) {
        uint32_t i = fs->ext_n - 1u, len = e_len(fs, i);

        if (fs->ext[i].lblk >= keep) {
            if (bfree(fs, e_start(fs, i), len) != 0) {
                return -VIBEOS_EIO;
            }
            fs->ext_n--;
            continue;
        }
        if (fs->ext[i].lblk + len > keep) {
            uint32_t kept = keep - fs->ext[i].lblk;

            if (bfree(fs, e_start(fs, i) + kept, len - kept) != 0) {
                return -VIBEOS_EIO;
            }
            e_put(fs, i, fs->ext[i].lblk, kept, e_uninit(fs, i), e_start(fs, i));
        }
        break;
    }
    return 0;
}

/* Take blocks [lblk, lblk + count) out of the file and give them back (E4-009):
 * what an extent covering part of the range keeps is trimmed, one that covers
 * it whole goes, and one the range falls inside is split - which needs a free
 * slot in the list, or -EFBIG and nothing changed. A block of the range that
 * no extent holds is already a hole. */
static int ext_punch(vibeos_ext2_t *fs, uint32_t lblk, uint32_t count) {
    uint32_t end = lblk + count, i = 0;

    while (i < fs->ext_n) {
        uint32_t a = fs->ext[i].lblk, len = e_len(fs, i), b = a + len;
        uint64_t s = e_start(fs, i);
        int un = e_uninit(fs, i);

        if (b <= lblk || a >= end) {
            i++;
            continue;
        }
        if (a < lblk && b > end) {   /* inside: split in two */
            uint32_t k;

            if (fs->ext_n >= ext_cap(fs)) {
                return -VIBEOS_EFBIG;
            }
            if (bfree(fs, s + (lblk - a), count) != 0) {
                return -VIBEOS_EIO;
            }
            for (k = fs->ext_n; k > i + 1u; k--) {
                fs->ext[k] = fs->ext[k - 1u];
            }
            fs->ext_n++;
            e_put(fs, i, a, lblk - a, un, s);
            e_put(fs, i + 1u, end, b - end, un, s + (end - a));
            return 0;
        }
        if (a < lblk) {              /* the range takes the extent's tail */
            if (bfree(fs, s + (lblk - a), b - lblk) != 0) {
                return -VIBEOS_EIO;
            }
            e_put(fs, i, a, lblk - a, un, s);
            i++;
            continue;
        }
        if (b > end) {               /* the range takes the extent's head */
            if (bfree(fs, s, end - a) != 0) {
                return -VIBEOS_EIO;
            }
            e_put(fs, i, end, b - end, un, s + (end - a));
            i++;
            continue;
        }
        if (bfree(fs, s, len) != 0) {   /* the whole extent */
            return -VIBEOS_EIO;
        }
        {
            uint32_t k;

            for (k = i; k + 1u < fs->ext_n; k++) {
                fs->ext[k] = fs->ext[k + 1u];
            }
            fs->ext_n--;
        }
    }
    return 0;
}

/* ---- the node as the VFS sees it ------------------------------------------ */

static void node_fill(uint32_t ino, const uint8_t *inode, vibeos_fs_node_t *out) {
    uint32_t mode = le16(inode);

    out->id = ino;
    out->gen = ext2_inode_gen(inode);
    out->size = ext2_inode_size(inode);
    out->mode = mode;
    out->is_dir = S_ISDIR_(mode);
    out->nlink = le16(inode + 0x1Au);
    out->uid = le16(inode + 0x02u) | ((uint32_t)le16(inode + 0x78u) << 16);
    out->gid = le16(inode + 0x18u) | ((uint32_t)le16(inode + 0x7Au) << 16);
    out->atime_ns = time_get(inode, T_ATIME);
    out->mtime_ns = time_get(inode, T_MTIME);
    out->ctime_ns = time_get(inode, T_CTIME);
}

/* ---- paths ---------------------------------------------------------------- */

static uint32_t cstr_len(const char *s) {
    uint32_t n = 0;

    while (s[n]) {
        n++;
    }
    return n;
}

/* `path` cut at its last name: the directory it is in is path[0..*plen) and the
 * name is *name[0..*nlen). A trailing slash is not a name. */
static int path_split(const char *path, uint32_t *plen, const char **name, uint32_t *nlen) {
    uint32_t n = cstr_len(path), i;

    while (n > 0u && path[n - 1u] == '/') {
        n--;
    }
    if (n == 0u) {
        return -VIBEOS_EINVAL;   /* the root has no name and no parent */
    }
    for (i = n; i > 0u && path[i - 1u] != '/'; i--) {
    }
    *name = path + i;
    *nlen = n - i;
    *plen = i;
    if (*nlen > 255u) {
        return -VIBEOS_ENAMETOOLONG;
    }
    return 0;
}

static int name_is_dot(const char *name, uint32_t nlen) {
    return (nlen == 1u && name[0] == '.') || (nlen == 2u && name[0] == '.' && name[1] == '.');
}

/* ext2_resolve for the first `len` bytes of a path. */
static uint32_t resolve_n(vibeos_ext2_t *fs, const char *path, uint32_t len, uint8_t *inode) {
    uint32_t ino = VIBEOS_EXT2_ROOT_INO, i = 0;

    if (ext2_read_inode(fs, ino, inode) != 0) {
        return 0;
    }
    while (i < len) {
        uint32_t start;

        while (i < len && path[i] == '/') {
            i++;
        }
        start = i;
        while (i < len && path[i] != '/') {
            i++;
        }
        if (i > start) {
            if (!ext2_inode_is_dir(inode)) {
                return 0;
            }
            ino = ext2_dir_find(fs, ino, inode, path + start, i - start);
            /* M-239: a directory that could not be read is not one where the
             * name is absent - say so, and let the caller answer EIO. */
            if (ino == EXT2_DIR_ERROR) {
                return EXT2_DIR_ERROR;
            }
            if (ino == 0u || ext2_read_inode(fs, ino, inode) != 0) {
                return 0;
            }
        }
    }
    return ino;
}

/* ---- directories ---------------------------------------------------------- */

static uint32_t rec_size(uint32_t nlen) {
    return (8u + nlen + 3u) & ~3u;
}

static void dirblk_csum_set(const vibeos_ext2_t *fs, uint32_t dir_ino, const uint8_t *dir, uint8_t *b) {
    uint8_t *t = b + fs->block_size - DIR_TAIL;

    st32(t, 0);
    st16(t + 4u, DIR_TAIL);
    t[6] = 0;
    t[7] = 0xDEu;
    st32(t + 8u, crc32c(ext2_inode_seed(fs, dir_ino, dir), b, fs->block_size - DIR_TAIL));
}

/* One block of a directory, by its number in the directory; 0 phys is a hole. */
static int dir_phys(vibeos_ext2_t *fs, uint32_t dir_ino, const uint8_t *dir, uint32_t bi, uint64_t *phys) {
    return ext2_map_block(fs, dir_ino, dir, bi, phys) == 0 ? 0 : -VIBEOS_EIO;
}

static void set_size(uint8_t *inode, uint64_t size) {
    st32(inode + 4u, (uint32_t)size);
    st32(inode + 0x6Cu, (uint32_t)(size >> 32));
}

/* A directory with an htree is a directory with index blocks the writer does not
 * keep. The first change to one turns it back into the linear directory every
 * reader accepts: block 0, which holds "." and ".." with the index root inside
 * ".."'s record, becomes a leaf; each interior index block becomes an empty
 * leaf; and the flag goes. Leaves are untouched - they were leaves already, and
 * carry their checksums. e2fsck -D rebuilds the index when somebody wants one. */
static int dir_dedex(vibeos_ext2_t *fs, uint32_t dir_ino, uint8_t *dir) {
    uint32_t bs = fs->block_size, nblocks, bi;
    uint8_t *b = fs->wbuf;

    if ((le32(dir + 0x20u) & INODE_FLAG_INDEX) == 0u) {
        return 0;
    }
    nblocks = (uint32_t)(ext2_inode_size(dir) / bs);
    for (bi = 0; bi < nblocks; bi++) {
        uint64_t phys;

        if (dir_phys(fs, dir_ino, dir, bi, &phys) != 0 || phys == 0u || ext2_read_block(fs, phys, b) != 0) {
            return -VIBEOS_EIO;
        }
        if (bi == 0u) {
            /* "." is 12 bytes; ".." runs to the end of the block with the
             * index root inside its record. */
            memset(b + 24u, 0, bs - 24u);
            st16(b + 12u + 4u, bs - 12u - DIR_TAIL);
        } else if (le32(b) == 0u && le16(b + 4u) == bs) {
            memset(b, 0, bs);
            st16(b + 4u, bs - DIR_TAIL);
        } else {
            continue;
        }
        dirblk_csum_set(fs, dir_ino, dir, b);
        if (blk_write(fs, phys, b) != 0) {
            return -VIBEOS_EIO;
        }
    }
    st32(dir + 0x20u, le32(dir + 0x20u) & ~INODE_FLAG_INDEX);
    return inode_put(fs, dir_ino, dir);
}

/* Walk the live entries of directory block `b` that hold names: calls `fn`-less,
 * so the callers below each spell the loop. This is the check they share: the
 * record is whole, aligned, and holds its name. */
static int rec_ok(const vibeos_ext2_t *fs, const uint8_t *b, uint32_t off, uint32_t limit) {
    uint32_t reclen = le16(b + off + 4u);

    (void)fs;
    return reclen >= 8u && (reclen & 3u) == 0u && off + reclen <= limit && b[off + 6u] <= reclen - 8u;
}

static int bm_migrate(vibeos_ext2_t *fs, uint32_t ino, uint8_t *inode);

static int dir_add_entry(vibeos_ext2_t *fs, uint32_t dir_ino, const char *name, uint32_t nlen, uint32_t ino,
                         uint32_t ftype) {
    uint8_t dir[EXT2_MAX_INODE_SIZE];
    uint8_t *b = fs->wbuf;
    uint32_t bs = fs->block_size, need = rec_size(nlen), nblocks, bi, limit = bs - DIR_TAIL;
    uint64_t goal, nb;
    uint32_t got;
    int rc;

    if (inode_get(fs, dir_ino, dir) != 0) {
        return -VIBEOS_EIO;
    }
    if (!ext2_inode_is_dir(dir)) {
        return -VIBEOS_ENOTDIR;
    }
    rc = dir_dedex(fs, dir_ino, dir);
    if (rc != 0) {
        return rc;
    }
    nblocks = (uint32_t)(ext2_inode_size(dir) / bs);
    for (bi = 0; bi < nblocks; bi++) {
        uint64_t phys;
        uint32_t off = 0;

        if (dir_phys(fs, dir_ino, dir, bi, &phys) != 0 || phys == 0u) {
            return -VIBEOS_EIO;
        }
        if (ext2_dir_block(fs, dir_ino, dir, phys, b) != 0) {
            return -VIBEOS_EIO;
        }
        while (off < limit) {
            uint32_t reclen, used, at, room;

            if (!rec_ok(fs, b, off, limit)) {
                return -VIBEOS_EIO;
            }
            reclen = le16(b + off + 4u);
            used = le32(b + off) != 0u ? rec_size(b[off + 6u]) : 0u;
            if (reclen - used >= need) {
                at = off + used;
                room = reclen - used;
                if (used > 0u) {
                    st16(b + off + 4u, used);
                }
                st32(b + at, ino);
                st16(b + at + 4u, room);
                b[at + 6u] = (uint8_t)nlen;
                b[at + 7u] = (uint8_t)ftype;
                memcpy(b + at + 8u, name, nlen);
                dirblk_csum_set(fs, dir_ino, dir, b);
                if (blk_write(fs, phys, b) != 0) {
                    return -VIBEOS_EIO;
                }
                touch_mc(dir);
                return inode_put(fs, dir_ino, dir);
            }
            off += reclen;
        }
    }
    /* Every block is full: the directory grows by one. A block-mapped one -
     * from before the volume was upgraded - becomes extent-mapped first, as a
     * file does before it is written (E4-008). */
    rc = 0;
    if ((le32(dir + 0x20u) & INODE_FLAG_EXTENTS) == 0u) {
        rc = bm_migrate(fs, dir_ino, dir);
    }
    if (rc == 0) {
        rc = ext_load(fs, dir_ino, dir, (uint32_t)(ext2_inode_size(dir) / fs->block_size));
    }
    if (rc != 0) {
        return rc;
    }
    goal = fs->ext_n > 0u ? e_start(fs, fs->ext_n - 1u) + e_len(fs, fs->ext_n - 1u)
                          : g_start(fs, (dir_ino - 1u) / fs->inodes_per_group);
    rc = balloc(fs, goal, 1u, &nb, &got);
    if (rc != 0) {
        return rc;
    }
    rc = ext_add(fs, nblocks, 1u, nb);
    if (rc == 0) {
        rc = ext_store(fs, dir_ino, dir);
    }
    if (rc != 0) {
        (void)bfree(fs, nb, 1u);
        return rc;
    }
    memset(b, 0, bs);
    st32(b, ino);
    st16(b + 4u, limit);
    b[6] = (uint8_t)nlen;
    b[7] = (uint8_t)ftype;
    memcpy(b + 8u, name, nlen);
    dirblk_csum_set(fs, dir_ino, dir, b);
    if (blk_write(fs, nb, b) != 0) {
        return -VIBEOS_EIO;
    }
    set_size(dir, ext2_inode_size(dir) + bs);
    touch_mc(dir);
    return inode_put(fs, dir_ino, dir);
}

/* Find `name` in a directory and, with `mode` 1, take its record out (merged
 * into the one before it, or emptied when it starts a block), or with 2 point it
 * at another inode. 0 and the inode it named, or -ENOENT. */
static int dir_edit(vibeos_ext2_t *fs, uint32_t dir_ino, const char *name, uint32_t nlen, int mode,
                    uint32_t new_ino, uint32_t new_type, uint32_t *found) {
    uint8_t dir[EXT2_MAX_INODE_SIZE];
    uint8_t *b = fs->wbuf;
    uint32_t bs = fs->block_size, nblocks, bi, limit = bs - DIR_TAIL;
    int rc;

    if (inode_get(fs, dir_ino, dir) != 0) {
        return -VIBEOS_EIO;
    }
    if (mode != 0) {
        rc = dir_dedex(fs, dir_ino, dir);
        if (rc != 0) {
            return rc;
        }
    }
    nblocks = (uint32_t)(ext2_inode_size(dir) / bs);
    for (bi = 0; bi < nblocks; bi++) {
        uint64_t phys;
        uint32_t off = 0, prev = 0xFFFFFFFFu;

        if (dir_phys(fs, dir_ino, dir, bi, &phys) != 0 || phys == 0u ||
            ext2_dir_block(fs, dir_ino, dir, phys, b) != 0) {
            return -VIBEOS_EIO;
        }
        while (off < limit) {
            uint32_t reclen;

            if (!rec_ok(fs, b, off, limit)) {
                return -VIBEOS_EIO;
            }
            reclen = le16(b + off + 4u);
            if (le32(b + off) != 0u && ext2_name_match(fs, dir, b + off + 8u, b[off + 6u], name, nlen)) {
                *found = le32(b + off);
                if (mode == 0) {
                    return 0;
                }
                if (mode == 1) {
                    if (prev != 0xFFFFFFFFu) {
                        st16(b + prev + 4u, le16(b + prev + 4u) + reclen);
                    } else {
                        st32(b + off, 0);
                    }
                } else {
                    st32(b + off, new_ino);
                    b[off + 7u] = (uint8_t)new_type;
                }
                dirblk_csum_set(fs, dir_ino, dir, b);
                if (blk_write(fs, phys, b) != 0) {
                    return -VIBEOS_EIO;
                }
                touch_mc(dir);
                return inode_put(fs, dir_ino, dir);
            }
            prev = off;
            off += reclen;
        }
    }
    return -VIBEOS_ENOENT;
}

/* 1 when a directory holds nothing but "." and "..". */
/* A strict casefold volume takes no name in a casefolded directory that does
 * not fold - invalid UTF-8, or a code point Unicode 12.1 does not assign - as
 * Linux refuses it, with EINVAL (E4-030). Asked before anything is allocated.
 * A lookup of such a name is ENOENT here where Linux says EINVAL: the reader
 * answers "absent", and nothing can be found under a name nothing could have
 * been made with. */
static int name_refused(const vibeos_ext2_t *fs, const uint8_t *dir, const char *name, uint32_t nlen) {
    return fs->casefold_strict && (le32(dir + 0x20u) & INODE_FLAG_CASEFOLD) != 0u && !vibeos_utf8_folds(name, nlen);
}

static int dir_empty(vibeos_ext2_t *fs, uint32_t dir_ino) {
    uint8_t dir[EXT2_MAX_INODE_SIZE];
    uint8_t *b = fs->wbuf;
    uint32_t bs = fs->block_size, nblocks, bi;

    if (inode_get(fs, dir_ino, dir) != 0) {
        return 0;
    }
    nblocks = (uint32_t)(ext2_inode_size(dir) / bs);
    for (bi = 0; bi < nblocks; bi++) {
        uint64_t phys;
        uint32_t off = 0;

        if (dir_phys(fs, dir_ino, dir, bi, &phys) != 0 || phys == 0u ||
            ext2_dir_block(fs, dir_ino, dir, phys, b) != 0) {
            return 0;
        }
        while (off < bs) {
            if (!rec_ok(fs, b, off, bs)) {
                return 0;
            }
            if (le32(b + off) != 0u && !name_is_dot((const char *)b + off + 8u, b[off + 6u])) {
                return 0;
            }
            off += le16(b + off + 4u);
        }
    }
    return 1;
}

/* A directory's ".." (its second record, in block 0), read or pointed elsewhere. */
static int dir_dotdot(vibeos_ext2_t *fs, uint32_t dir_ino, uint32_t set_to, uint32_t *parent) {
    uint8_t dir[EXT2_MAX_INODE_SIZE];
    uint8_t *b = fs->wbuf;
    uint64_t phys;
    uint32_t off;

    if (inode_get(fs, dir_ino, dir) != 0 || dir_phys(fs, dir_ino, dir, 0, &phys) != 0 || phys == 0u ||
        ext2_dir_block(fs, dir_ino, dir, phys, b) != 0) {
        return -VIBEOS_EIO;
    }
    off = le16(b + 4u);
    if (le32(b) != dir_ino || off < 12u || off + 12u > fs->block_size || b[off + 6u] != 2u || b[off + 8u] != '.' ||
        b[off + 9u] != '.') {
        return -VIBEOS_EIO;
    }
    if (set_to == 0u) {
        *parent = le32(b + off);
        return 0;
    }
    /* Pointing ".." elsewhere is a change to the directory, and the first
     * change to an indexed one makes it linear (dir_dedex): block 0 of an
     * htree is the index root, whose checksum lives in its dx tail, and
     * dirblk_csum_set below would stamp a leaf's tail on it instead. The
     * next change to the directory used to dedex it and hide that, so it
     * showed only to a power cut in between (nightly seeds 1000017949 and
     * others, 2026-11-19): e2fsck, "root node fails checksum". */
    if (le32(dir + 0x20u) & INODE_FLAG_INDEX) {
        if (dir_dedex(fs, dir_ino, dir) != 0 || ext2_dir_block(fs, dir_ino, dir, phys, b) != 0) {
            return -VIBEOS_EIO;
        }
    }
    st32(b + off, set_to);
    dirblk_csum_set(fs, dir_ino, dir, b);
    return blk_write(fs, phys, b) == 0 ? 0 : -VIBEOS_EIO;
}

/* A directory's link count: one for its own name, one for ".", one for each
 * subdirectory's "..". Past what 16 bits count, ext4 with dir_nlink stops
 * counting and says 1; without it, the subdirectory is refused. */
static int dir_links_adjust(vibeos_ext2_t *fs, uint32_t dir_ino, int delta) {
    uint8_t dir[EXT2_MAX_INODE_SIZE];
    uint32_t links;

    if (inode_get(fs, dir_ino, dir) != 0) {
        return -VIBEOS_EIO;
    }
    links = le16(dir + 0x1Au);
    if (delta > 0) {
        if (links >= NLINK_MAX || links == 1u) {
            if ((fs->ro_compat & RO_COMPAT_DIR_NLINK) == 0u) {
                return -VIBEOS_EMLINK;
            }
            links = 1u;
        } else {
            links++;
        }
    } else if (links > 2u) {
        links--;
    }
    st16(dir + 0x1Au, links);
    touch_c(dir);
    return inode_put(fs, dir_ino, dir);
}

/* ---- new inodes ----------------------------------------------------------- */

static void inode_init(vibeos_ext2_t *fs, uint32_t ino, uint8_t *inode, uint32_t mode, int extents) {
    uint64_t now = vibeos_fs_now_ns();

    memset(inode, 0, fs->inode_size);
    st16(inode, mode);
    st16(inode + 0x1Au, 1u);
    st16(inode + 0x80u, 32u);   /* i_extra_isize: through i_projid */
    time_set(inode, T_ATIME, now);
    time_set(inode, T_CTIME, now);
    time_set(inode, T_MTIME, now);
    time_set(inode, 0x90u, 0x94u, now);   /* i_crtime */
    st32(inode + 0x64u, ino * 2654435761u + (uint32_t)(now / 1000u));
    if (extents) {
        st32(inode + 0x20u, INODE_FLAG_EXTENTS);
        st16(inode + 40u, EXTENT_MAGIC);
        st16(inode + 44u, 4u);
    }
}

/* The file type a directory record carries. */
static uint32_t ftype_of(uint32_t mode) {
    switch (mode & VIBEOS_S_IFMT) {
    case VIBEOS_S_IFREG: return 1u;
    case VIBEOS_S_IFDIR: return 2u;
    case VIBEOS_S_IFCHR: return 3u;
    case VIBEOS_S_IFBLK: return 4u;
    case VIBEOS_S_IFIFO: return 5u;
    case VIBEOS_S_IFSOCK: return 6u;
    case VIBEOS_S_IFLNK: return 7u;
    default: return 0u;
    }
}

/* Take away what an inode owns and give the inode back: its blocks (and the
 * tree's), then the inode itself, with the deletion time e2fsck wants to see on
 * an inode that is free but not zero. */
static int orphan_list_add(vibeos_ext2_t *fs, uint32_t ino, uint8_t *inode);
static int orphan_unlink(vibeos_ext2_t *fs, uint32_t ino, uint32_t next);

/* A file's blocks from the end down to `keep`, in pieces (E4-018). One
 * transaction logs at most fs->j.cap blocks, and freeing a large file touches
 * a bitmap and a descriptor block in every group it lies in - a few hundred
 * groups was enough to make an unlink fail half done. So once a piece leaves
 * the transaction half full it is committed and another begun; before the
 * first such commit the file goes on the orphan list (*listed), so a machine
 * stopped between pieces has its next mount finish the job, as Linux's does.
 * Each commit leaves the inode consistent: its tree names exactly the blocks
 * it still has. The caller has a transaction open and finds one open after. */
static int free_tail(vibeos_ext2_t *fs, uint32_t ino, uint8_t *inode, uint32_t keep, int *listed) {
    uint32_t step = fs->blocks_per_group * (fs->j.cap / 16u > 1u ? fs->j.cap / 16u : 1u);
    int rc;

    /* Loaded afresh for every piece: in a tree with an index level the list is
     * a window, the last few leaves, and a piece that empties them makes the
     * next load the window before (E4-008). */
    for (;;) {
        uint32_t i, end, cut;

        rc = ext_load(fs, ino, inode, 0xFFFFFFFFu);
        if (rc != 0) {
            return rc;
        }
        if (fs->ext_n == 0u) {
            return fs->win.on ? -VIBEOS_EIO : 0;   /* a leaf with nothing in it is not a tree */
        }
        i = fs->ext_n - 1u;
        end = fs->ext[i].lblk + e_len(fs, i);
        if (end <= keep) {
            return 0;
        }
        /* More to do and the transaction half full: commit, the file on the
         * orphan list first so a cut from here on is finished by a mount. */
        if (fs->j.on && fs->j.open && fs->j.n > fs->j.cap / 2u) {
            if (!*listed) {
                rc = orphan_list_add(fs, ino, inode);
                if (rc != 0) {
                    return rc;
                }
                *listed = 1;
            }
            rc = ext4_j_commit(fs);
            if (rc == 0) {
                rc = ext4_j_begin(fs);
            }
            if (rc != 0) {
                return rc;
            }
        }
        cut = end - keep > step ? end - step : keep;
        if (cut < fs->ext[i].lblk && fs->ext[i].lblk >= keep) {
            cut = fs->ext[i].lblk;   /* a whole extent past a hole: one piece */
        }
        rc = ext_truncate(fs, cut);
        if (rc == 0) {
            rc = ext_store(fs, ino, inode);
        }
        if (rc == 0) {
            rc = inode_put(fs, ino, inode);
        }
        if (rc != 0) {
            return rc;
        }
    }
}

/* ---- block-mapped files (E4-008) --------------------------------------------
 * A volume that began as ext2 or ext3 keeps the files written then in the old
 * form: twelve direct block numbers in the inode, then a single, a double and a
 * triple indirect tree. The reader always read them; removing one was
 * EOPNOTSUPP, so a file from before the upgrade could never be deleted. These
 * free every block such a file holds. Each pointer is read on its own
 * (ext2_read_part, through the block cache), so no block is held while blocks
 * are freed: bfree has wbuf2, and a buffer per level was 12 KiB of kernel stack
 * - the shape E4-014 was. Freed as runs, since what ext3 wrote is mostly
 * contiguous. */
typedef struct {
    uint64_t start, len;
} bm_run_t;

static int bm_put(vibeos_ext2_t *fs, bm_run_t *r, uint64_t b) {
    int rc;

    if (b == 0u) {
        return 0;
    }
    if (b >= fs->blocks_count || b < fs->first_data_block) {
        (void)ext2_fault(fs, b);
        return -VIBEOS_EIO;
    }
    if (r->len != 0u && r->start + r->len == b) {
        r->len++;
        return 0;
    }
    if (r->len != 0u) {
        rc = bfree(fs, r->start, r->len);
        if (rc != 0) {
            return rc;
        }
    }
    r->start = b;
    r->len = 1;
    return 0;
}

/* Every block under the indirect block `blk`, `level` levels deep, then `blk`
 * itself: it is read until its last pointer has been. */
static int bm_tree(vibeos_ext2_t *fs, uint64_t blk, uint32_t level, bm_run_t *r) {
    uint32_t i, ppb = fs->block_size / 4u;
    int rc;

    if (blk == 0u) {
        return 0;
    }
    if (blk >= fs->blocks_count || blk < fs->first_data_block) {
        (void)ext2_fault(fs, blk);
        return -VIBEOS_EIO;
    }
    for (i = 0; i < ppb; i++) {
        uint8_t p[4];
        uint32_t ptr;

        if (ext2_read_part(fs, blk, i * 4u, p, 4u) != 0) {
            return -VIBEOS_EIO;
        }
        ptr = le32(p);
        if (ptr == 0u) {
            continue;
        }
        rc = level > 1u ? bm_tree(fs, ptr, level - 1u, r) : bm_put(fs, r, ptr);
        if (rc != 0) {
            return rc;
        }
    }
    return bm_put(fs, r, blk);
}

static int bm_free(vibeos_ext2_t *fs, uint8_t *inode) {
    bm_run_t r = {0, 0};
    uint32_t i;
    int rc = 0;

    for (i = 0; i < 12u && rc == 0; i++) {
        rc = bm_put(fs, &r, le32(inode + 0x28u + i * 4u));
    }
    for (i = 0; i < 3u && rc == 0; i++) {
        rc = bm_tree(fs, le32(inode + 0x28u + (12u + i) * 4u), i + 1u, &r);
    }
    if (rc == 0 && r.len != 0u) {
        rc = bfree(fs, r.start, r.len);
    }
    if (rc == 0) {
        memset(inode + 0x28u, 0, 60u);
    }
    return rc;
}

static int is_block_mapped(vibeos_ext2_t *fs, const uint8_t *inode) {
    return (le32(inode + 0x20u) & INODE_FLAG_EXTENTS) == 0u && !ext2_inode_is_fast_symlink(fs, inode) &&
           le32(inode + 0x1Cu) != 0u;
}

/* Where a block-mapped file's data blocks go as the walk finds them, in file
 * order (E4-008): joined into runs, and the runs counted (first pass) or laid
 * into leaves one after another (second). A leaf is built in wbuf and written
 * when full; fs->ext keeps one entry per leaf - its first file block and its
 * block - not one per extent, so a file is held to what two index levels
 * hold, not to what ext[] holds. */
typedef struct {
    int build;                /* 0: count only; 1: into leaves; 2: into fs->ext */
    uint64_t lblk, phys;      /* the run being gathered */
    uint32_t len;
    uint32_t runs, leaves, fill, ind;
    uint64_t data;
    uint32_t ino;
    const uint8_t *inode;
} bm_sink_t;

static int sink_leaf_flush(vibeos_ext2_t *fs, bm_sink_t *k) {
    uint32_t per = ext_per_leaf(fs), at = 12u + per * 12u, got;
    uint64_t blk;
    int rc;

    if (k->fill == 0u) {
        return 0;
    }
    st16(fs->wbuf + 2u, k->fill);
    st32(fs->wbuf + at, crc32c(ext2_inode_seed(fs, k->ino, k->inode), fs->wbuf, at));
    rc = balloc(fs, fs->ext[k->leaves].start_lo | ((uint64_t)fs->ext[k->leaves].start_hi << 32), 1u, &blk, &got);
    if (rc != 0) {
        return rc;
    }
    if (blk_write(fs, blk, fs->wbuf) != 0) {
        return -VIBEOS_EIO;
    }
    e_put(fs, k->leaves, fs->ext[k->leaves].lblk, 1u, 0, blk);
    k->leaves++;
    k->fill = 0;
    return 0;
}

static int sink_emit(vibeos_ext2_t *fs, bm_sink_t *k) {
    uint32_t per = ext_per_leaf(fs);
    uint8_t *e;
    int rc;

    if (k->len == 0u) {
        return 0;
    }
    k->runs++;
    k->data += k->len;
    if (k->build == 0) {
        return 0;
    }
    if (k->build == 2) {   /* four runs or fewer: the root's own extents */
        if (fs->ext_n >= 4u) {
            return -VIBEOS_EIO;
        }
        e_put(fs, fs->ext_n, (uint32_t)k->lblk, k->len, 0, k->phys);
        fs->ext_n++;
        return 0;
    }
    if (k->fill == per) {
        rc = sink_leaf_flush(fs, k);
        if (rc != 0) {
            return rc;
        }
    }
    if (k->fill == 0u) {
        if (k->leaves >= ext_cap(fs)) {
            return -VIBEOS_EFBIG;
        }
        memset(fs->wbuf, 0, fs->block_size);
        st16(fs->wbuf, EXTENT_MAGIC);
        st16(fs->wbuf + 4u, per);
        /* The leaf's key, and a goal for its block: beside its first run. */
        e_put(fs, k->leaves, (uint32_t)k->lblk, 1u, 0, k->phys);
    }
    e = fs->wbuf + 12u + k->fill * 12u;
    st32(e, (uint32_t)k->lblk);
    st16(e + 4u, k->len);
    st16(e + 6u, (uint32_t)(k->phys >> 32));
    st32(e + 8u, (uint32_t)k->phys);
    k->fill++;
    return 0;
}

static int sink_add(vibeos_ext2_t *fs, bm_sink_t *k, uint64_t lblk, uint64_t phys) {
    if (phys == 0u) {
        return 0;
    }
    if (phys >= fs->blocks_count || phys < fs->first_data_block || lblk > 0xFFFFFFFFull) {
        (void)ext2_fault(fs, phys);
        return -VIBEOS_EIO;
    }
    if (k->len != 0u && k->len < 32768u && k->lblk + k->len == lblk && k->phys + k->len == phys) {
        k->len++;
        return 0;
    }
    {
        int rc = sink_emit(fs, k);

        if (rc != 0) {
            return rc;
        }
    }
    k->lblk = lblk;
    k->phys = phys;
    k->len = 1u;
    return 0;
}

/* The data blocks under indirect block `blk`, `level` deep, whose first covers
 * file block `base`: into the sink, or (no sink) the indirect blocks
 * themselves freed and nothing else. Pointers read one at a time, as bm_tree. */
static int bm_walk(vibeos_ext2_t *fs, uint64_t blk, uint32_t level, uint64_t base, bm_sink_t *sink, bm_run_t *r) {
    uint32_t i, ppb = fs->block_size / 4u;
    uint64_t span = 1u;
    int rc;

    if (blk == 0u) {
        return 0;
    }
    if (blk >= fs->blocks_count || blk < fs->first_data_block) {
        (void)ext2_fault(fs, blk);
        return -VIBEOS_EIO;
    }
    if (sink) {
        sink->ind++;
    }
    for (i = 1; i < level; i++) {
        span *= ppb;
    }
    for (i = 0; i < ppb; i++) {
        uint8_t p[4];
        uint32_t ptr;

        if (ext2_read_part(fs, blk, i * 4u, p, 4u) != 0) {
            return -VIBEOS_EIO;
        }
        ptr = le32(p);
        if (ptr == 0u) {
            continue;
        }
        if (level > 1u) {
            rc = bm_walk(fs, ptr, level - 1u, base + (uint64_t)i * span, sink, r);
        } else {
            rc = sink ? sink_add(fs, sink, base + i, ptr) : 0;
        }
        if (rc != 0) {
            return rc;
        }
    }
    return sink ? 0 : bm_put(fs, r, blk);
}

/* Every data block of the block-mapped inode, in file order, into the sink. */
static int bm_scan(vibeos_ext2_t *fs, const uint8_t *inode, bm_sink_t *k) {
    uint64_t ppb = fs->block_size / 4u;
    uint32_t i;
    int rc = 0;

    for (i = 0; i < 12u && rc == 0; i++) {
        rc = sink_add(fs, k, i, le32(inode + 0x28u + i * 4u));
    }
    if (rc == 0) {
        rc = bm_walk(fs, le32(inode + 0x28u + 12u * 4u), 1u, 12u, k, 0);
    }
    if (rc == 0) {
        rc = bm_walk(fs, le32(inode + 0x28u + 13u * 4u), 2u, 12u + ppb, k, 0);
    }
    if (rc == 0) {
        rc = bm_walk(fs, le32(inode + 0x28u + 14u * 4u), 3u, 12u + ppb + ppb * ppb, k, 0);
    }
    if (rc == 0) {
        rc = sink_emit(fs, k);   /* the last run */
        k->len = 0;
    }
    return rc;
}

/* A block-mapped regular file or directory becomes extent-mapped before it is
 * changed (E4-008): the same blocks holding the same bytes, described as runs,
 * and its indirect blocks given back - what `chattr +e` does on Linux
 * (ext4_ext_migrate). This writer changes extents and nothing else, and a file
 * from before the upgrade could not be changed at all.
 *
 * One transaction: there is no state between the two forms that ext4 allows,
 * so a cut must find the file as it was or converted, never half. The first
 * pass counts what the tree will take - leaves, index blocks, the indirect
 * blocks to free - and a conversion the log could not hold is refused with
 * ENOSPC before anything changes. The second lays the runs into leaves as the
 * walk finds them, so a file is held to two index levels (EFBIG past that)
 * rather than to what fs->ext holds; the block numbers are read from the inode
 * until the root is written over them, last. Leaves fs->ext stale. */
static int bm_migrate(vibeos_ext2_t *fs, uint32_t ino, uint8_t *inode) {
    uint32_t per = ext_per_leaf(fs), ipb = per, nleaves, nidx = 0, k, i, got;
    bm_sink_t cnt = {0}, b = {0};
    bm_run_t r = {0, 0};
    uint64_t idx[4];
    uint8_t *root = inode + 40u;
    int rc;

    fs->ext_n = 0;
    fs->win.on = 0;   /* fs->ext is the leaves' list here, not anybody's window */
    cnt.ino = b.ino = ino;
    cnt.inode = b.inode = inode;
    rc = bm_scan(fs, inode, &cnt);
    if (rc != 0) {
        return rc;
    }
    nleaves = cnt.runs <= 4u ? 0u : (cnt.runs + per - 1u) / per;
    if (nleaves > 4u) {
        nidx = (nleaves + ipb - 1u) / ipb;
    }
    if (nidx > 4u) {
        return -VIBEOS_EFBIG;   /* more than two index levels hold */
    }
    /* What the log takes: each new leaf and index block, the bitmaps and
     * descriptors of where they and the freed indirect blocks lie - counted
     * as one each, the most they can be - and the inode and superblock. */
    if (fs->j.on && fs->j.n + 2u * (nleaves + nidx) + 2u * cnt.ind + 8u > fs->j.cap) {
        return -VIBEOS_ENOSPC;
    }
    b.build = nleaves == 0u ? 2 : 1;
    rc = bm_scan(fs, inode, &b);
    if (rc == 0 && b.build == 1) {
        rc = sink_leaf_flush(fs, &b);
    }
    if (rc != 0) {
        return rc;
    }
    /* The index blocks, from the leaves' list. */
    for (k = 0; k < nidx; k++) {
        uint32_t first = k * ipb, n = nleaves - first < ipb ? nleaves - first : ipb;

        memset(fs->wbuf, 0, fs->block_size);
        st16(fs->wbuf, EXTENT_MAGIC);
        st16(fs->wbuf + 2u, n);
        st16(fs->wbuf + 4u, ipb);
        st16(fs->wbuf + 6u, 1u);
        for (i = 0; i < n; i++) {
            x_put(fs->wbuf + 12u + i * 12u, fs->ext[first + i].lblk, e_start(fs, first + i));
        }
        node_csum_set(fs, ino, inode, fs->wbuf);
        rc = balloc(fs, e_start(fs, first), 1u, &idx[k], &got);
        if (rc != 0) {
            return rc;
        }
        if (blk_write(fs, idx[k], fs->wbuf) != 0) {
            return -VIBEOS_EIO;
        }
    }
    for (i = 0; i < 3u && rc == 0; i++) {   /* now the indirect blocks themselves */
        rc = bm_walk(fs, le32(inode + 0x28u + (12u + i) * 4u), i + 1u, 0, 0, &r);
    }
    if (rc == 0 && r.len != 0u) {
        rc = bfree(fs, r.start, r.len);
    }
    if (rc != 0) {
        return rc;
    }
    /* Last, the root, where the block numbers were. */
    memset(root, 0, 60u);
    st16(root, EXTENT_MAGIC);
    st16(root + 4u, 4u);
    if (nidx > 0u) {
        st16(root + 2u, nidx);
        st16(root + 6u, 2u);
        for (k = 0; k < nidx; k++) {
            x_put(root + 12u + k * 12u, fs->ext[k * ipb].lblk, idx[k]);
        }
    } else if (nleaves > 0u) {
        st16(root + 2u, nleaves);
        st16(root + 6u, 1u);
        for (k = 0; k < nleaves; k++) {
            x_put(root + 12u + k * 12u, fs->ext[k].lblk, e_start(fs, k));
        }
    } else {
        st16(root + 2u, fs->ext_n);
        for (k = 0; k < fs->ext_n; k++) {
            uint8_t *e = root + 12u + k * 12u;

            st32(e, fs->ext[k].lblk);
            st16(e + 4u, fs->ext[k].len);
            st16(e + 6u, fs->ext[k].start_hi);
            st32(e + 8u, fs->ext[k].start_lo);
        }
    }
    st32(inode + 0x20u, le32(inode + 0x20u) | INODE_FLAG_EXTENTS);
    set_blocks(inode, (cnt.data + nleaves + nidx + (le32(inode + 0x68u) != 0u ? 1u : 0u)) *
                          (fs->block_size / VIBEOS_BLOCK_SIZE));
    fs->ext_n = 0;
    return inode_put(fs, ino, inode);
}

/* inode_release for a file that is on the orphan list already (`listed`): it
 * leaves the list in the transaction that frees it. */
/* ---- extended attributes (E4-011) -------------------------------------------
 *
 * In Linux's format, so a volume written here is Linux's to read and e2fsck's
 * to pass. An inode's attributes live in two places: the space after
 * i_extra_isize - a magic word, then entries, values packed down from the end
 * of the inode - and one external block named by i_file_acl, with a 32-byte
 * header, entries sorted by (index, name length, name), and values from the
 * block's end. An entry is 16 bytes and its name, padded to four; a zero word
 * ends the list. The block may be shared - Linux deduplicates identical ones
 * and counts holders in h_refcount - so a shared block is never changed: the
 * file gets a copy, and the old one loses a holder.
 *
 * A change rebuilds both places from what they held: the inode's entries stay
 * in the inode and the block's in the block, and the one being set goes where
 * Linux would put it - the inode if it fits, else the block - or ENOSPC.
 * Values in another inode (ea_inode) are a feature this driver refuses at
 * mount, so an entry naming one is corruption. */
#define XA_MAGIC 0xEA020000u
#define XA_HDR 32u
#define XA_ENTRY(nlen) ((16u + (nlen) + 3u) & ~3u)
#define XA_VSIZE(len) (((len) + 3u) & ~3u)

/* An area of entries: inode body or block. Value offsets are relative to `rel`. */
typedef struct {
    uint8_t *b;
    uint32_t first, end, rel;
    uint32_t eoff, voff;   /* the next entry; the lowest value so far */
} xa_area_t;

typedef struct {
    uint32_t index, nlen, vlen;
    const uint8_t *name, *val;
} xa_ent_t;

static uint32_t xa_hash(const xa_ent_t *e) {
    uint32_t h = 0, i;

    for (i = 0; i < e->nlen; i++) {
        h = (h << 5) ^ (h >> 27) ^ e->name[i];
    }
    for (i = 0; i < e->vlen; i += 4u) {
        uint32_t w = 0, k;

        for (k = 0; k < 4u && i + k < e->vlen; k++) {
            w |= (uint32_t)e->val[i + k] << (8u * k);
        }
        h = (h << 16) ^ (h >> 16) ^ w;
    }
    return h;
}

/* The inode's area, when it has one: 0 if it does not. */
static int xa_ibody(const vibeos_ext2_t *fs, uint8_t *inode, xa_area_t *a) {
    uint32_t extra = le16(inode + 0x80u);

    if (fs->inode_size <= 128u || 128u + extra + 4u + 4u > fs->inode_size || (extra & 3u) != 0u) {
        return 0;
    }
    a->b = inode;
    a->first = 128u + extra + 4u;
    a->end = fs->inode_size;
    a->rel = a->first;
    return 1;
}

static void xa_block_area(const vibeos_ext2_t *fs, uint8_t *blk, xa_area_t *a) {
    a->b = blk;
    a->first = XA_HDR;
    a->end = fs->block_size;
    a->rel = 0;
}

/* The entry at *off, and *off moved past it: 1, 0 at the end, -EIO for one
 * that does not fit its area. */
static int xa_next(const xa_area_t *a, uint32_t *off, xa_ent_t *e) {
    const uint8_t *p = a->b + *off;
    uint32_t vo;

    if (*off + 4u > a->end) {
        return -VIBEOS_EIO;
    }
    if (le32(p) == 0u) {
        return 0;
    }
    /* A name may be empty only for the ACLs, which Linux stores as index 2
     * and 3 with no name. */
    if (*off + 16u > a->end || (p[0] == 0u && p[1] != 2u && p[1] != 3u) || *off + XA_ENTRY(p[0]) + 4u > a->end ||
        le32(p + 4u) != 0u) {
        return -VIBEOS_EIO;
    }
    e->nlen = p[0];
    e->index = p[1];
    vo = le16(p + 2u);
    e->vlen = le32(p + 8u);
    e->name = p + 16u;
    if (e->vlen > a->end || (e->vlen != 0u && (a->rel + vo < *off + XA_ENTRY(p[0]) ||
                                               a->rel + vo + e->vlen > a->end))) {
        return -VIBEOS_EIO;
    }
    e->val = a->b + a->rel + vo;
    *off += XA_ENTRY(p[0]);
    return 1;
}

static int xa_cmp(const xa_ent_t *x, uint32_t index, const char *name, uint32_t nlen) {
    uint32_t i;

    if (x->index != index) {
        return x->index < index ? -1 : 1;
    }
    if (x->nlen != nlen) {
        return x->nlen < nlen ? -1 : 1;
    }
    for (i = 0; i < nlen; i++) {
        if (x->name[i] != (uint8_t)name[i]) {
            return x->name[i] < (uint8_t)name[i] ? -1 : 1;
        }
    }
    return 0;
}

static void xa_begin(xa_area_t *a) {
    memset(a->b + a->first, 0, a->end - a->first);
    a->eoff = a->first;
    a->voff = a->end;
}

static int xa_put(xa_area_t *a, const xa_ent_t *e) {
    uint32_t need = XA_ENTRY(e->nlen), vs = XA_VSIZE(e->vlen);
    uint8_t *p;

    if (a->eoff + need + 4u > a->voff - (vs > a->voff ? a->voff : vs) || vs > a->voff) {
        return -VIBEOS_ENOSPC;
    }
    a->voff -= vs;
    memcpy(a->b + a->voff, e->val, e->vlen);
    p = a->b + a->eoff;
    p[0] = (uint8_t)e->nlen;
    p[1] = (uint8_t)e->index;
    st16(p + 2u, e->vlen != 0u ? a->voff - a->rel : 0u);
    st32(p + 8u, e->vlen);
    st32(p + 12u, xa_hash(e));
    memcpy(p + 16u, e->name, e->nlen);
    a->eoff += need;
    return 0;
}

static uint64_t xa_block_no(const uint8_t *inode) {
    return (uint64_t)le32(inode + 0x68u) | ((uint64_t)le16(inode + 0x76u) << 32);
}

static void xa_block_set(uint8_t *inode, uint64_t blk) {
    st32(inode + 0x68u, (uint32_t)blk);
    st16(inode + 0x76u, (uint32_t)(blk >> 32));
}

static uint32_t xa_block_csum(const vibeos_ext2_t *fs, uint64_t blk, uint8_t *b) {
    uint8_t nr[8];
    uint32_t c, saved = le32(b + 0x10u), i;

    for (i = 0; i < 8u; i++) {
        nr[i] = (uint8_t)(blk >> (8u * i));
    }
    st32(b + 0x10u, 0);
    c = crc32c(crc32c(fs->csum_seed, nr, 8u), b, fs->block_size);
    st32(b + 0x10u, saved);
    return c;
}

static int xa_block_sorted(const vibeos_ext2_t *fs, uint8_t *b);

/* The inode's block into `buf`: 0, 1 when it has none, -EIO. */
static int xa_block_read(vibeos_ext2_t *fs, const uint8_t *inode, uint8_t *buf, uint64_t *blk) {
    *blk = xa_block_no(inode);
    if (*blk == 0u) {
        return 1;
    }
    if (*blk >= fs->blocks_count || *blk < fs->first_data_block || ext2_read_block(fs, *blk, buf) != 0 ||
        le32(buf) != XA_MAGIC || le32(buf + 8u) != 1u || le32(buf + 4u) == 0u ||
        (fs->csum && xa_block_csum(fs, *blk, buf) != le32(buf + 0x10u)) || !xa_block_sorted(fs, buf)) {
        return -VIBEOS_EIO;
    }
    return 0;
}

/* A block's entries must be in order: Linux stops its search of a block at the
 * first entry past the name, so an entry out of place is one Linux cannot
 * find. Refused here as corruption, which is what makes the order a property
 * a test can see - e2fsck does not check it. */
static int xa_block_sorted(const vibeos_ext2_t *fs, uint8_t *b) {
    xa_area_t a;
    xa_ent_t e, prev;
    uint32_t off;
    int r, have = 0;

    xa_block_area(fs, b, &a);
    off = a.first;
    while ((r = xa_next(&a, &off, &e)) > 0) {
        if (have && xa_cmp(&prev, e.index, (const char *)e.name, e.nlen) >= 0) {
            return 0;
        }
        prev = e;
        have = 1;
    }
    return r == 0;
}

static int xa_block_store(vibeos_ext2_t *fs, uint64_t blk, uint8_t *b) {
    st32(b + 0x10u, xa_block_csum(fs, blk, b));
    return blk_write(fs, blk, b);
}

/* One holder fewer for the inode's block, which the inode no longer names
 * afterwards: freed with its last. Uses wbuf. */
static int xa_drop(vibeos_ext2_t *fs, uint8_t *inode) {
    uint64_t blk;
    uint32_t ref;
    int rc = xa_block_read(fs, inode, fs->wbuf, &blk);

    if (rc != 0) {
        return rc > 0 ? 0 : rc;
    }
    xa_block_set(inode, 0);
    add_blocks(fs, inode, -1);
    ref = le32(fs->wbuf + 4u);
    if (ref > 1u) {
        st32(fs->wbuf + 4u, ref - 1u);
        return xa_block_store(fs, blk, fs->wbuf);
    }
    return bfree(fs, blk, 1);
}

/* Find (index, name) in an area: 1 and the entry, 0, -EIO. */
static int xa_find(const xa_area_t *a, uint32_t index, const char *name, uint32_t nlen, xa_ent_t *out) {
    uint32_t off = a->first;
    int r;

    while ((r = xa_next(a, &off, out)) > 0) {
        if (xa_cmp(out, index, name, nlen) == 0) {
            return 1;
        }
    }
    return r;
}

static int xa_node(vibeos_ext2_t *fs, const vibeos_fs_node_t *node, uint8_t *inode) {
    if (node->id == 0u || node->id > 0xFFFFFFFFull || inode_get(fs, (uint32_t)node->id, inode) != 0 ||
        ext2_node_stale(fs, node, inode)) {
        return -VIBEOS_ENOENT;
    }
    return 0;
}

/* ext4 keeps an ACL in a format of its own, version 1: the four entries that
 * name nobody are four bytes (tag, permissions), a named user or group eight.
 * The VFS's is version 2 with every entry eight (vibeos/acl.h). Each answers
 * the length written, or -EIO for a list that does not convert. */
#define EXT4_ACL_VERSION 1u

static long acl_to_disk(const uint8_t *v, uint32_t len, uint8_t *out, uint32_t cap) {
    uint32_t i, o = 4, n;

    if (len < VIBEOS_ACL_HDR || (len - VIBEOS_ACL_HDR) % VIBEOS_ACL_ENTRY != 0u || cap < 4u) {
        return -VIBEOS_EINVAL;
    }
    n = (len - VIBEOS_ACL_HDR) / VIBEOS_ACL_ENTRY;
    st32(out, EXT4_ACL_VERSION);
    for (i = 0; i < n; i++) {
        const uint8_t *e = v + VIBEOS_ACL_HDR + i * VIBEOS_ACL_ENTRY;
        uint32_t tag = le16(e), full = tag == VIBEOS_ACL_USER || tag == VIBEOS_ACL_GROUP;

        if (o + (full ? 8u : 4u) > cap) {
            return -VIBEOS_ENOSPC;
        }
        st16(out + o, tag);
        st16(out + o + 2u, le16(e + 2u));
        if (full) {
            st32(out + o + 4u, le32(e + 4u));
        }
        o += full ? 8u : 4u;
    }
    return (long)o;
}

static long acl_from_disk(const uint8_t *d, uint32_t len, uint8_t *out, uint32_t cap) {
    uint32_t o = 0, w = VIBEOS_ACL_HDR;

    if (len < 4u || le32(d) != EXT4_ACL_VERSION) {
        return -VIBEOS_EIO;
    }
    o = 4;
    while (o < len) {
        uint32_t tag, full;

        if (o + 4u > len) {
            return -VIBEOS_EIO;
        }
        tag = le16(d + o);
        full = tag == VIBEOS_ACL_USER || tag == VIBEOS_ACL_GROUP;
        if (full && o + 8u > len) {
            return -VIBEOS_EIO;
        }
        if (out) {
            if (w + VIBEOS_ACL_ENTRY > cap) {
                return -VIBEOS_ERANGE;
            }
            st16(out + w, tag);
            st16(out + w + 2u, le16(d + o + 2u));
            st32(out + w + 4u, full ? le32(d + o + 4u) : VIBEOS_ACL_UNDEFINED_ID);
        }
        w += VIBEOS_ACL_ENTRY;
        o += full ? 8u : 4u;
    }
    if (out) {
        st32(out, VIBEOS_ACL_VERSION);
    }
    return (long)w;
}

static long x_getxattr_raw(void *fsv, const vibeos_fs_node_t *node, uint32_t index, const char *name, uint32_t nlen,
                           void *buf, uint32_t cap);

static long x_getxattr(void *fsv, const vibeos_fs_node_t *node, uint32_t index, const char *name, uint32_t nlen,
                       void *buf, uint32_t cap) {
    uint8_t disk[VIBEOS_ACL_HDR + 64u * VIBEOS_ACL_ENTRY];
    long r;

    if (index != VIBEOS_XATTR_ACL_ACCESS && index != VIBEOS_XATTR_ACL_DEFAULT) {
        return x_getxattr_raw(fsv, node, index, name, nlen, buf, cap);
    }
    if (nlen != 0u) {
        return -VIBEOS_ENODATA;
    }
    r = x_getxattr_raw(fsv, node, index, "", 0, disk, sizeof(disk));
    if (r < 0) {
        return r == -VIBEOS_ERANGE ? -VIBEOS_EIO : r;
    }
    return acl_from_disk(disk, (uint32_t)r, cap ? (uint8_t *)buf : 0, cap);
}

static long x_getxattr_raw(void *fsv, const vibeos_fs_node_t *node, uint32_t index, const char *name, uint32_t nlen,
                           void *buf, uint32_t cap) {
    vibeos_ext2_t *fs = (vibeos_ext2_t *)fsv;
    uint8_t inode[EXT2_MAX_INODE_SIZE];
    xa_area_t a;
    xa_ent_t e;
    uint64_t blk;
    int r;

    /* xa_node answers 0 or ENOENT; said so, since a positive answer here
     * would read as a value's length that nothing has copied. */
    if (xa_node(fs, node, inode) != 0) {
        return -VIBEOS_ENOENT;
    }
    r = 0;
    if (xa_ibody(fs, inode, &a) && le32(inode + a.first - 4u) == XA_MAGIC) {
        r = xa_find(&a, index, name, nlen, &e);
    }
    if (r == 0) {
        r = xa_block_read(fs, inode, fs->wbuf, &blk);
        if (r == 0) {
            xa_block_area(fs, fs->wbuf, &a);
            r = xa_find(&a, index, name, nlen, &e);
        } else if (r > 0) {
            r = 0;
        }
    }
    if (r <= 0) {
        return r < 0 ? r : -VIBEOS_ENODATA;
    }
    if (cap == 0u) {
        return (long)e.vlen;
    }
    if (cap < e.vlen) {
        return -VIBEOS_ERANGE;
    }
    memcpy(buf, e.val, e.vlen);
    return (long)e.vlen;
}

static int x_listxattr(void *fsv, const vibeos_fs_node_t *node, uint32_t k, uint32_t *index, char *name,
                       uint32_t cap, uint32_t *nlen) {
    vibeos_ext2_t *fs = (vibeos_ext2_t *)fsv;
    uint8_t inode[EXT2_MAX_INODE_SIZE];
    xa_area_t a;
    xa_ent_t e;
    uint64_t blk;
    uint32_t off, seen = 0;
    int r = xa_node(fs, node, inode), pass;

    if (r != 0) {
        return r;
    }
    for (pass = 0; pass < 2; pass++) {
        if (pass == 0) {
            if (!xa_ibody(fs, inode, &a) || le32(inode + a.first - 4u) != XA_MAGIC) {
                continue;
            }
        } else {
            r = xa_block_read(fs, inode, fs->wbuf, &blk);
            if (r != 0) {
                return r > 0 ? 1 : r;
            }
            xa_block_area(fs, fs->wbuf, &a);
        }
        off = a.first;
        while ((r = xa_next(&a, &off, &e)) > 0) {
            if (seen++ == k) {
                if (e.nlen > cap) {
                    return -VIBEOS_ERANGE;
                }
                *index = e.index;
                *nlen = e.nlen;
                memcpy(name, e.name, e.nlen);
                return 0;
            }
        }
        if (r < 0) {
            return r;
        }
    }
    return 1;
}

/* Set (value != 0 or len 0 with set) or remove (remove 1) one attribute. */
static int xa_change(vibeos_ext2_t *fs, const vibeos_fs_node_t *node, uint32_t index, const char *name,
                     uint32_t nlen, const void *value, uint32_t len, uint32_t flags, int remove, int32_t perm) {
    uint8_t old[EXT2_MAX_INODE_SIZE], inode[EXT2_MAX_INODE_SIZE];
    xa_area_t oi = {0}, ni = {0}, ob = {0}, nb = {0};
    xa_ent_t e, want;
    uint64_t blk = 0, nblk;
    uint32_t off, nb_count = 0, got, ino = (uint32_t)node->id;
    int has_i, has_b, in_i = 0, in_b = 0, placed = remove, block_changed, r;

    if ((nlen == 0u && index != VIBEOS_XATTR_ACL_ACCESS && index != VIBEOS_XATTR_ACL_DEFAULT) || nlen > 255u ||
        index == 0u || index > 255u) {
        return -VIBEOS_EINVAL;
    }
    r = xa_node(fs, node, old);
    if (r != 0) {
        return r;
    }
    memcpy(inode, old, fs->inode_size);
    has_i = xa_ibody(fs, old, &oi) && le32(old + oi.first - 4u) == XA_MAGIC;
    r = xa_block_read(fs, old, fs->wbuf, &blk);
    if (r < 0) {
        return r;
    }
    has_b = r == 0;
    if (has_b) {
        xa_block_area(fs, fs->wbuf, &ob);
    }
    if (has_i && (r = xa_find(&oi, index, name, nlen, &e)) != 0) {
        if (r < 0) {
            return r;
        }
        in_i = 1;
    }
    if (!in_i && has_b && (r = xa_find(&ob, index, name, nlen, &e)) != 0) {
        if (r < 0) {
            return r;
        }
        in_b = 1;
    }
    if (remove || (flags & VIBEOS_XATTR_REPLACE) != 0u) {
        if (!in_i && !in_b && perm >= 0) {
            /* Nothing to remove, and the mode to set all the same: an access
             * list the mode says all of, set on a file that had none. */
            st16(inode, (le16(inode) & ~0777u) | (uint32_t)perm);
            touch_c(inode);
            return inode_put(fs, ino, inode);
        }
        if (!in_i && !in_b) {
            return -VIBEOS_ENODATA;
        }
    } else if ((flags & VIBEOS_XATTR_CREATE) != 0u && (in_i || in_b)) {
        return -VIBEOS_EEXIST;
    }
    want.index = index;
    want.nlen = nlen;
    want.name = (const uint8_t *)name;
    want.val = (const uint8_t *)value;
    want.vlen = len;

    /* The inode's area: its own entries but the one changing, and the new one
     * if it fits. */
    if (xa_ibody(fs, inode, &ni)) {
        int pass;

        for (pass = placed ? 1 : 0; pass < 2; pass++) {
            int bad = 0;

            xa_begin(&ni);
            if (has_i) {
                off = oi.first;
                while ((r = xa_next(&oi, &off, &e)) > 0) {
                    if (xa_cmp(&e, index, name, nlen) != 0 && xa_put(&ni, &e) != 0) {
                        return -VIBEOS_EIO;   /* it fitted before */
                    }
                }
                if (r < 0) {
                    return r;
                }
            }
            if (pass == 0) {
                bad = xa_put(&ni, &want) != 0;
                if (!bad) {
                    placed = 1;
                    break;
                }
            }
        }
        st32(inode + ni.first - 4u, ni.eoff != ni.first ? XA_MAGIC : 0u);
    }

    /* The block: its entries but the one changing, and the new one in order
     * if the inode had no room. */
    block_changed = in_b || !placed;
    if (block_changed) {
        xa_block_area(fs, fs->xbuf, &nb);
        xa_begin(&nb);
        memset(fs->xbuf, 0, XA_HDR);
        if (has_b) {
            off = ob.first;
            while ((r = xa_next(&ob, &off, &e)) > 0) {
                if (xa_cmp(&e, index, name, nlen) == 0) {
                    continue;
                }
                if (!placed && xa_cmp(&e, index, name, nlen) > 0) {
                    if (xa_put(&nb, &want) != 0) {
                        return -VIBEOS_ENOSPC;
                    }
                    placed = 1;
                    nb_count++;
                }
                if (xa_put(&nb, &e) != 0) {
                    return -VIBEOS_EIO;
                }
                nb_count++;
            }
            if (r < 0) {
                return r;
            }
        }
        if (!placed) {
            if (xa_put(&nb, &want) != 0) {
                return -VIBEOS_ENOSPC;
            }
            nb_count++;
        }
        if (nb_count == 0u) {
            r = xa_drop(fs, inode);   /* nothing left in it */
        } else {
            uint32_t h = 0;

            st32(fs->xbuf, XA_MAGIC);
            st32(fs->xbuf + 4u, 1u);
            st32(fs->xbuf + 8u, 1u);
            off = nb.first;
            while (xa_next(&nb, &off, &e) > 0) {
                h = (h << 16) ^ (h >> 16) ^ le32(fs->xbuf + off - XA_ENTRY(e.nlen) + 12u);
            }
            st32(fs->xbuf + 0xCu, h);
            if (has_b && le32(fs->wbuf + 4u) == 1u) {
                r = xa_block_store(fs, blk, fs->xbuf);
            } else {
                r = balloc(fs, g_start(fs, (ino - 1u) / fs->inodes_per_group), 1, &nblk, &got);
                if (r == 0) {
                    r = xa_block_store(fs, nblk, fs->xbuf);
                }
                if (r == 0 && has_b) {
                    r = xa_drop(fs, inode);   /* the shared one: a holder fewer */
                }
                if (r == 0) {
                    xa_block_set(inode, nblk);
                    add_blocks(fs, inode, 1);
                }
            }
        }
        if (r != 0) {
            return r;
        }
    }
    if ((le32(fs->sb + 0x5Cu) & COMPAT_EXT_ATTR) == 0u) {
        st32(fs->sb + 0x5Cu, le32(fs->sb + 0x5Cu) | COMPAT_EXT_ATTR);
        r = sb_store(fs);
        if (r != 0) {
            return r;
        }
    }
    if (perm >= 0) {
        st16(inode, (le16(inode) & ~0777u) | (uint32_t)perm);
    }
    touch_c(inode);
    return inode_put(fs, ino, inode);
}

static int x_setxattr(void *fsv, const vibeos_fs_node_t *node, uint32_t index, const char *name, uint32_t nlen,
                      const void *value, uint32_t len, uint32_t flags) {
    uint8_t disk[VIBEOS_ACL_HDR + 64u * VIBEOS_ACL_ENTRY];
    int32_t perm = -1;

    if (index == VIBEOS_XATTR_ACL_ACCESS || index == VIBEOS_XATTR_ACL_DEFAULT) {
        uint32_t p;
        long d;

        if (nlen != 0u || vibeos_acl_valid((const uint8_t *)value, len) != 0) {
            return -VIBEOS_EINVAL;
        }
        /* An access list sets the mode, in this transaction; one the mode
         * says all of is not kept (Linux's posix_acl_update_mode). */
        if (index == VIBEOS_XATTR_ACL_ACCESS) {
            int equiv = vibeos_acl_mode((const uint8_t *)value, len, &p);

            perm = (int32_t)p;
            if (equiv) {
                return xa_change((vibeos_ext2_t *)fsv, node, index, "", 0, 0, 0, 0, 1, perm);
            }
        }
        d = acl_to_disk((const uint8_t *)value, len, disk, sizeof(disk));
        if (d < 0) {
            return (int)d;
        }
        value = disk;
        len = (uint32_t)d;
    }
    if (len > ((vibeos_ext2_t *)fsv)->block_size - XA_HDR - 4u - XA_ENTRY(nlen)) {
        return -VIBEOS_ENOSPC;
    }
    return xa_change((vibeos_ext2_t *)fsv, node, index, name, nlen, value, len, flags, 0, perm);
}

static int x_removexattr(void *fsv, const vibeos_fs_node_t *node, uint32_t index, const char *name, uint32_t nlen) {
    return xa_change((vibeos_ext2_t *)fsv, node, index, name, nlen, 0, 0, 0, 1, -1);
}

/* ---- flags, for chattr (E4-030) -------------------------------------------
 * ext4's i_flags are Linux's FS_*_FL. What lsattr may see is ext4's
 * EXT4_FL_USER_VISIBLE; what this changes is casefold alone, under Linux's
 * rules (ext4_ioctl_check_casefold): a volume with the feature, a directory,
 * and an empty one. Any other flag changed is EOPNOTSUPP: immutable or
 * append-only stored and not enforced would be a promise nobody keeps. */
#define EXT4_FL_USER_VISIBLE 0x705BDFFFu

static int x_getflags(void *fsv, const vibeos_fs_node_t *node, uint32_t *flags) {
    vibeos_ext2_t *fs = (vibeos_ext2_t *)fsv;
    uint8_t inode[EXT2_MAX_INODE_SIZE];

    if (xa_node(fs, node, inode) != 0) {
        return -VIBEOS_ENOENT;
    }
    *flags = le32(inode + 0x20u) & EXT4_FL_USER_VISIBLE;
    return 0;
}

static int x_setflags(void *fsv, const vibeos_fs_node_t *node, uint32_t flags) {
    vibeos_ext2_t *fs = (vibeos_ext2_t *)fsv;
    uint8_t inode[EXT2_MAX_INODE_SIZE];
    uint32_t old, diff;

    if (xa_node(fs, node, inode) != 0) {
        return -VIBEOS_ENOENT;
    }
    old = le32(inode + 0x20u);
    diff = (flags ^ old) & EXT4_FL_USER_VISIBLE;
    if (diff == 0u) {
        touch_c(inode);
        return inode_put(fs, (uint32_t)node->id, inode);
    }
    if ((diff & ~INODE_FLAG_CASEFOLD) != 0u || !fs->casefold) {
        return -VIBEOS_EOPNOTSUPP;
    }
    if (!ext2_inode_is_dir(inode)) {
        return -VIBEOS_ENOTDIR;
    }
    if (!dir_empty(fs, (uint32_t)node->id)) {
        return -VIBEOS_ENOTEMPTY;
    }
    st32(inode + 0x20u, old ^ INODE_FLAG_CASEFOLD);
    touch_c(inode);
    return inode_put(fs, (uint32_t)node->id, inode);
}

static int inode_release_listed(vibeos_ext2_t *fs, uint32_t ino, uint8_t *inode, int listed) {
    int is_dir = ext2_inode_is_dir(inode), rc;
    uint32_t dtime;

    /* No names from here, whatever a commit between pieces shows. */
    st16(inode + 0x1Au, 0);
    if ((le32(inode + 0x20u) & INODE_FLAG_EXTENTS) != 0u) {
        rc = free_tail(fs, ino, inode, 0, &listed);
        if (rc != 0) {
            return rc;
        }
    } else if (is_block_mapped(fs, inode)) {
        /* In one transaction: a block-mapped tree is not cut in pieces the
         * way free_tail cuts extents, so a file whose bitmaps outgrow one is
         * refused with ENOSPC as every large release was before E4-018. */
        rc = bm_free(fs, inode);
        if (rc != 0) {
            return rc;
        }
    }
    if (listed) {
        rc = orphan_unlink(fs, ino, le32(inode + 0x14u));
        if (rc != 0) {
            return rc;
        }
    }
    st16(inode + 0x1Au, 0);
    pa_drop(fs, ino);
    /* Its attribute block, which may be shared: a holder fewer. */
    rc = xa_drop(fs, inode);
    if (rc != 0) {
        return rc;
    }
    set_size(inode, 0);
    set_blocks(inode, 0);
    /* A deleted inode's dtime is a time, and e2fsck says what is not: 0 is
     * "never deleted", and anything below the inode count is a link of the
     * orphan list. A mount frees orphans before anything has set the clock
     * (E4-019), so then it is the volume's last write time. */
    dtime = (uint32_t)(vibeos_fs_now_ns() / NS);
    if (dtime < le32(fs->sb + 0x00u)) {
        dtime = le32(fs->sb + 0x30u);
    }
    if (dtime < le32(fs->sb + 0x00u)) {
        dtime = le32(fs->sb + 0x00u);
    }
    st32(inode + 0x14u, dtime);
    rc = inode_put(fs, ino, inode);
    if (rc != 0) {
        return rc;
    }
    return ifree(fs, ino, is_dir);
}

static int inode_release(vibeos_ext2_t *fs, uint32_t ino, uint8_t *inode) {
    return inode_release_listed(fs, ino, inode, 0);
}

/* ---- the orphan list (E4-019) ----------------------------------------------
 * A file whose last name goes while a description still reads it keeps its
 * inode and its blocks until that description goes. If the machine stops
 * first, nothing would ever free them: so the inode is put on the volume's
 * orphan list - the superblock's s_last_orphan (0xE8) names the first, each
 * one's i_dtime names the next - in the same transaction that removes the
 * name, and taken off it in the one that frees the inode. A mount frees
 * whatever is still on it, as Linux and e2fsck do. */
#define SB_LAST_ORPHAN 0xE8u
#define SB_STATE 0x3Au          /* s_state */
#define SB_STATE_VALID 0x0001u  /* EXT4_VALID_FS: unmounted cleanly */

/* The last name of a regular file or a symlink has gone (its links are being
 * taken to zero). */
static int last_name_gone(vibeos_ext2_t *fs, uint32_t ino, uint8_t *inode) {
    int rc;

    if (!vibeos_fs_node_is_open(fs, ino)) {
        return inode_release(fs, ino, inode);
    }
    st16(inode + 0x1Au, 0);
    touch_c(inode);
    rc = orphan_list_add(fs, ino, inode);
    if (rc == 0) {
        fs->orphan_n++;
    }
    return rc;
}

/* Put `ino` at the head of the on-disk list, in the open transaction. */
static int orphan_list_add(vibeos_ext2_t *fs, uint32_t ino, uint8_t *inode) {
    int rc;

    st32(inode + 0x14u, le32(fs->sb + SB_LAST_ORPHAN));
    rc = inode_put(fs, ino, inode);
    if (rc == 0) {
        st32(fs->sb + SB_LAST_ORPHAN, ino);
        rc = sb_store(fs);
    }
    return rc;
}

/* Take `ino`, whose i_dtime is `next`, off the on-disk list. */
static int orphan_unlink(vibeos_ext2_t *fs, uint32_t ino, uint32_t next) {
    uint8_t prev[EXT2_MAX_INODE_SIZE];
    uint32_t cur = le32(fs->sb + SB_LAST_ORPHAN), steps;

    if (cur == ino) {
        st32(fs->sb + SB_LAST_ORPHAN, next);
        return sb_store(fs);
    }
    /* Bounded by the inodes there are: a list that goes round ends. */
    for (steps = le32(fs->sb + 0x00u); cur != 0u && steps != 0u; steps--) {
        if (ext2_read_inode(fs, cur, prev) != 0) {
            return -VIBEOS_EIO;
        }
        if (le32(prev + 0x14u) == ino) {
            st32(prev + 0x14u, next);
            return inode_put(fs, cur, prev);
        }
        cur = le32(prev + 0x14u);
    }
    return -VIBEOS_EIO;   /* not on the list it was put on */
}

static int x_release_node(void *fsv, uint64_t id) {
    vibeos_ext2_t *fs = (vibeos_ext2_t *)fsv;
    uint8_t inode[EXT2_MAX_INODE_SIZE];
    uint32_t ino = (uint32_t)id;

    if (ext2_read_inode(fs, ino, inode) != 0) {
        return -VIBEOS_EIO;
    }
    fs->orphan_n--;
    return inode_release_listed(fs, ino, inode, 1);
}

/* A mount, as Linux counts one (E4-013): s_mnt_count, and s_mtime once the
 * clock is set. Its own transaction; a failure leaves the count as it was. */
static void mount_count(vibeos_ext2_t *fs) {
    uint64_t now = vibeos_fs_now_ns() / NS;

    if (ext4_j_begin(fs) != 0) {
        return;
    }
    st16(fs->sb + 0x34u, (uint16_t)(le16(fs->sb + 0x34u) + 1u));
    /* In use, as Linux marks it: VALID_FS comes back only with a clean
     * shutdown (w_shutdown), so a volume found without it was cut. */
    st16(fs->sb + SB_STATE, (uint16_t)(le16(fs->sb + SB_STATE) & ~SB_STATE_VALID));
    if (now != 0u) {
        st32(fs->sb + 0x2Cu, (uint32_t)now);
    }
    (void)sb_store(fs);
    (void)ext4_j_end(fs);
}

/* What a stopped machine left on the list: one transaction per inode, so a
 * long list never outgrows one. Whatever this driver cannot free (a
 * block-mapped file) stays on the list for e2fsck. */
static void orphans_at_mount(vibeos_ext2_t *fs) {
    uint8_t inode[EXT2_MAX_INODE_SIZE];
    uint32_t head = le32(fs->sb + SB_LAST_ORPHAN), count = le32(fs->sb + 0x00u), steps, next;
    int rc, end;

    for (steps = 0; head != 0u && steps < count; steps++) {
        if (head > count || ext2_read_inode(fs, head, inode) != 0) {
            return;
        }
        if (le16(inode + 0x1Au) != 0u && is_block_mapped(fs, inode)) {
            return;   /* a block-mapped truncate: only e2fsck finishes that */
        }
        if (ext4_j_begin(fs) != 0) {
            return;
        }
        next = le32(inode + 0x14u);
        if (le16(inode + 0x1Au) == 0u) {
            rc = inode_release_listed(fs, head, inode, 1);
        } else {
            /* A file with names: a truncate cut short (E4-018). Its size is
             * already the new one; the blocks past it go, then the list. */
            int listed = 1;

            rc = 0;
            if ((le32(inode + 0x20u) & INODE_FLAG_EXTENTS) != 0u) {
                rc = free_tail(fs, head, inode,
                               (uint32_t)((ext2_inode_size(inode) + fs->block_size - 1u) / fs->block_size), &listed);
            }
            if (rc == 0) {
                rc = orphan_unlink(fs, head, next);
            }
            if (rc == 0) {
                st32(inode + 0x14u, 0);
                rc = inode_put(fs, head, inode);
            }
        }
        end = ext4_j_end(fs);
        if (rc != 0 || end != 0) {
            return;
        }
        head = next;
    }
}

/* mkdir, create and symlink: a name in a directory for a new inode of `mode`. */
static int node_create(vibeos_ext2_t *fs, const char *path, uint32_t mode, const char *target, uint32_t tlen,
                       const vibeos_fs_attr_t *as, uint32_t *out_ino) {
    uint8_t parent[EXT2_MAX_INODE_SIZE], inode[EXT2_MAX_INODE_SIZE];
    uint32_t plen, nlen, pino, ino, bs = fs->block_size, got;
    const char *name;
    int rc, is_dir = S_ISDIR_(mode), fast = 0;
    uint64_t blk = 0;

    rc = path_split(path, &plen, &name, &nlen);
    if (rc != 0) {
        return rc;
    }
    if (name_is_dot(name, nlen)) {
        return -VIBEOS_EEXIST;
    }
    pino = resolve_n(fs, path, plen, parent);
    if (pino == EXT2_DIR_ERROR) {
        return -VIBEOS_EIO;
    }
    if (pino == 0u) {
        return -VIBEOS_ENOENT;
    }
    if (!ext2_inode_is_dir(parent)) {
        return -VIBEOS_ENOTDIR;
    }
    if (name_refused(fs, parent, name, nlen)) {
        return -VIBEOS_EINVAL;
    }
    {
        /* A directory that cannot be read is not one the name is in
         * (M-239): EIO, not EEXIST. */
        uint32_t there = ext2_dir_find(fs, pino, parent, name, nlen);

        if (there == EXT2_DIR_ERROR) {
            return -VIBEOS_EIO;
        }
        if (there != 0u) {
            return -VIBEOS_EEXIST;
        }
    }
    if (is_dir && le16(parent + 0x1Au) >= NLINK_MAX && (fs->ro_compat & RO_COMPAT_DIR_NLINK) == 0u) {
        return -VIBEOS_EMLINK;
    }
    if ((mode & VIBEOS_S_IFMT) == VIBEOS_S_IFLNK) {
        if (tlen == 0u) {
            return -VIBEOS_ENOENT;
        }
        if (tlen >= bs) {
            return -VIBEOS_ENAMETOOLONG;
        }
        fast = tlen < 60u;
    }
    rc = ialloc(fs, pino, is_dir, &ino);
    if (rc != 0) {
        return rc;
    }
    /* A FIFO, a socket or a device has no data and no tree: Linux makes them
     * without the extents flag, and e2fsck calls one that has it an illegal
     * node (E4-011). */
    {
        uint32_t t = mode & VIBEOS_S_IFMT;
        int special = t == VIBEOS_S_IFIFO || t == VIBEOS_S_IFSOCK || t == VIBEOS_S_IFCHR || t == VIBEOS_S_IFBLK;

        inode_init(fs, ino, inode, mode, !fast && !special);
    }
    if (as) {   /* the owner it is born with (M-263) */
        st16(inode + 0x02u, as->uid);
        st16(inode + 0x78u, as->uid >> 16);
        st16(inode + 0x18u, as->gid);
        st16(inode + 0x7Au, as->gid >> 16);
    }
    /* A directory made in a casefolded one is casefolded too (E4-030). */
    if (is_dir && (le32(parent + 0x20u) & INODE_FLAG_CASEFOLD) != 0u) {
        st32(inode + 0x20u, le32(inode + 0x20u) | INODE_FLAG_CASEFOLD);
    }
    if (is_dir || (!fast && (mode & VIBEOS_S_IFMT) == VIBEOS_S_IFLNK)) {
        /* The one block it has: ". " and ".." and the checksum entry, or the
         * target's bytes. */
        rc = balloc(fs, g_start(fs, (ino - 1u) / fs->inodes_per_group), 1u, &blk, &got);
        if (rc == 0) {
            uint8_t *b = fs->wbuf;

            memset(b, 0, bs);
            if (is_dir) {
                st32(b, ino);
                st16(b + 4u, 12u);
                b[6] = 1;
                b[7] = 2;
                b[8] = '.';
                st32(b + 12u, pino);
                st16(b + 16u, bs - 12u - DIR_TAIL);
                b[18] = 2;
                b[19] = 2;
                b[20] = '.';
                b[21] = '.';
                dirblk_csum_set(fs, ino, inode, b);
                st16(inode + 0x1Au, 2u);
                set_size(inode, bs);
            } else {
                memcpy(b, target, tlen);
                set_size(inode, tlen);
            }
            rc = blk_write(fs, blk, b);
            if (rc == 0) {
                fs->ext_n = 0;
                fs->win.on = 0;   /* a new inode's list, not anybody's window */
                rc = ext_add(fs, 0, 1u, blk);
            }
            if (rc == 0) {
                rc = ext_store(fs, ino, inode);
            }
        }
    } else if (fast) {
        memcpy(inode + 40u, target, tlen);
        set_size(inode, tlen);
    }
    if (rc == 0) {
        rc = inode_put(fs, ino, inode);
    }
    if (rc == 0) {
        rc = dir_add_entry(fs, pino, name, nlen, ino, ftype_of(mode));
    }
    if (rc == 0 && is_dir) {
        rc = dir_links_adjust(fs, pino, 1);
    }
    if (rc != 0) {
        /* Best effort: give back what was taken. A failure on this path is a
         * volume that cannot be written, and the checker will say what is left. */
        if (blk != 0u) {
            (void)bfree(fs, blk, 1u);
        }
        (void)ifree(fs, ino, is_dir);
        return rc;
    }
    *out_ino = ino;
    return 0;
}

/* ---- the filesystem interface --------------------------------------------- */

static int w_lookup(void *fsv, const char *path, vibeos_fs_node_t *out) {
    vibeos_ext2_t *fs = (vibeos_ext2_t *)fsv;
    uint8_t inode[EXT2_MAX_INODE_SIZE];
    uint32_t ino;

    if (!fs || !fs->mounted) {
        return -1;
    }
    ino = ext2_resolve(fs, path, inode);
    if (ino == EXT2_DIR_ERROR) {
        return -VIBEOS_EIO;   /* M-231: not "absent" - the walk must not create */
    }
    if (ino == 0u) {
        return -1;
    }
    node_fill(ino, inode, out);
    return 0;
}

static int w_getattr(void *fsv, const vibeos_fs_node_t *node, vibeos_fs_node_t *out) {
    vibeos_ext2_t *fs = (vibeos_ext2_t *)fsv;
    uint8_t inode[EXT2_MAX_INODE_SIZE];

    if (!fs || !fs->mounted || node->id == 0u || node->id > 0xFFFFFFFFull) {
        return -VIBEOS_ENOENT;
    }
    if (ext2_read_inode(fs, (uint32_t)node->id, inode) != 0) {
        return -VIBEOS_EIO;
    }
    /* A node whose last name has gone, or whose inode has since gone to
     * another file: its generation says which (E4-012). */
    if (ext2_node_stale(fs, node, inode)) {
        return -VIBEOS_ENOENT;
    }
    node_fill((uint32_t)node->id, inode, out);
    out->unlinked = ext2_is_orphan(fs, inode);
    return 0;
}

static int w_statfs(void *fsv, vibeos_fs_statfs_t *out) {
    vibeos_ext2_t *fs = (vibeos_ext2_t *)fsv;

    out->magic = VIBEOS_EXT2_MAGIC;
    out->block_size = fs->block_size;
    out->blocks = fs->blocks_count;
    out->blocks_free = sb_free_blocks(fs);
    out->blocks_avail = sb_free_blocks(fs) > sb_reserved_blocks(fs) ? sb_free_blocks(fs) - sb_reserved_blocks(fs) : 0u;
    out->files = le32(fs->sb);
    out->files_free = le32(fs->sb + 0x10u);
    out->name_max = 255u;
    out->read_only = !fs->writable;
    return 0;
}

static int w_sync(void *fsv) {
    vibeos_ext2_t *fs = (vibeos_ext2_t *)fsv;

    if (fs->shut) {
        return 0;   /* everything went out with the shutdown */
    }
    if (ext4_j_sync(fs) != 0) {
        return -VIBEOS_EIO;
    }
    return vibeos_blockcache_flush(fs->cache) == 0 ? 0 : -VIBEOS_EIO;
}

static int w_settle(void *fsv) {
    vibeos_ext2_t *fs = (vibeos_ext2_t *)fsv;

    if (fs->shut) {
        return 0;
    }
    if (ext4_j_settle(fs) != 0) {
        return -VIBEOS_EIO;
    }
    return vibeos_blockcache_flush(fs->cache) == 0 ? 0 : -VIBEOS_EIO;
}

/* ---- faults (hierarchy F3 step 3) ----------------------------------------
 * What the driver met and Linux records: s_state's ERROR_FS, the count, and
 * the first and last error's time and block (the failing check's own number:
 * an inode, a group, a block). Written through the journal by the next
 * operation that would change the volume, after which the volume is stopped,
 * as Linux's errors=remount-ro. "continue" is not honoured: mkfs writes it by
 * default, and a checksum fault that does not end writing lets one bad block
 * spread. A volume that already says ERROR_FS never mounts writable
 * (ext4_w_mount), so the mark outlasts the boot until e2fsck clears it. */
#define SB_ERROR_FS 0x0002u
#define SB_ERROR_COUNT 0x194u
#define SB_FIRST_ERR_TIME 0x198u
#define SB_FIRST_ERR_BLOCK 0x1A0u
#define SB_LAST_ERR_TIME 0x1CCu
#define SB_LAST_ERR_BLOCK 0x1D8u
#define SB_FIRST_ERR_FUNC 0x1A8u
#define SB_FIRST_ERR_LINE 0x1C8u
#define SB_LAST_ERR_LINE 0x1D4u
#define SB_LAST_ERR_FUNC 0x1E0u

/* s_*_error_func: 32 bytes, as Linux's strncpy leaves them - zero-filled after
 * the name, and no terminator when the name takes all 32. */
static void sb_put_func(vibeos_ext2_t *fs, uint32_t at, const char *func) {
    uint32_t i = 0;

    for (; func != 0 && i < 32u && func[i] != '\0'; i++) {
        fs->sb[at + i] = (uint8_t)func[i];
    }
    for (; i < 32u; i++) {
        fs->sb[at + i] = 0;
    }
}

void ext4_w_fault_apply(vibeos_ext2_t *fs) {
    uint64_t now = vibeos_fs_now_ns() / NS;
    uint32_t n = __atomic_load_n(&fs->fault_n, __ATOMIC_RELAXED);

    if (!fs->writable || ext4_j_begin(fs) != 0) {
        return;
    }
    st16(fs->sb + SB_STATE, (uint16_t)(le16(fs->sb + SB_STATE) | SB_ERROR_FS));
    st32(fs->sb + SB_ERROR_COUNT, le32(fs->sb + SB_ERROR_COUNT) + n);
    if (le32(fs->sb + SB_FIRST_ERR_TIME) == 0u) {
        st32(fs->sb + SB_FIRST_ERR_TIME, (uint32_t)now);
        st32(fs->sb + SB_FIRST_ERR_BLOCK, (uint32_t)fs->fault_first);
        st32(fs->sb + SB_FIRST_ERR_BLOCK + 4u, (uint32_t)(fs->fault_first >> 32));
        sb_put_func(fs, SB_FIRST_ERR_FUNC, fs->fault_first_func);
        st32(fs->sb + SB_FIRST_ERR_LINE, fs->fault_first_line);
    }
    st32(fs->sb + SB_LAST_ERR_TIME, (uint32_t)now);
    st32(fs->sb + SB_LAST_ERR_BLOCK, (uint32_t)fs->fault_last);
    st32(fs->sb + SB_LAST_ERR_BLOCK + 4u, (uint32_t)(fs->fault_last >> 32));
    sb_put_func(fs, SB_LAST_ERR_FUNC, fs->fault_last_func);
    st32(fs->sb + SB_LAST_ERR_LINE, fs->fault_last_line);
    (void)sb_store(fs);
    (void)ext4_j_end(fs);
    /* Settled, not only committed: the mark must be on the disk itself, not
     * in a log a stopped volume will never replay or empty. */
    (void)ext4_j_settle(fs);
    (void)vibeos_blockcache_flush(fs->cache);
    fs->writable = 0;
    fs->j.dead = 1;
    vibeos_klog(VIBEOS_LOG_WARN, 0x4559u, fs->fault_last, n, "ext4: errors recorded, volume is read-only");
}

/* The VFS's view: how many faults, and bit 31 when the volume was stopped for
 * them. */
static uint32_t w_errors(void *fsv) {
    const vibeos_ext2_t *fs = (const vibeos_ext2_t *)fsv;

    return (__atomic_load_n(&fs->fault_n, __ATOMIC_RELAXED) & 0x7FFFFFFFu) | (fs->j.dead && !fs->shut ? 0x80000000u : 0u);
}

/* Clean, and said so: VALID_FS back in the superblock through the journal,
 * then the log emptied - so what the host finds is a volume that needs
 * neither replay nor a check (hierarchy F3 step 2). Read-only after: the
 * machine is stopping and nothing may write past the mark. */
static int w_shutdown(void *fsv) {
    vibeos_ext2_t *fs = (vibeos_ext2_t *)fsv;
    int rc = 0;

    if (!fs->writable) {
        return 0;
    }
    if (ext4_j_begin(fs) != 0) {
        return -VIBEOS_EIO;
    }
    st16(fs->sb + SB_STATE, (uint16_t)(le16(fs->sb + SB_STATE) | SB_STATE_VALID));
    if (sb_store(fs) != 0) {
        rc = -VIBEOS_EIO;
    }
    if (ext4_j_end(fs) != 0) {
        rc = -VIBEOS_EIO;
    }
    if (rc == 0) {
        rc = w_settle(fsv);
    }
    /* Read-only from here: every write begins a transaction, and a stopped
     * journal answers that with EROFS. */
    fs->writable = 0;
    fs->j.dead = 1;
    fs->shut = rc == 0;
    return rc;
}

/* An unmounted volume mounted again (M-261). The driver's state was kept, and
 * the log is empty, so what a mount does and this does not have to is read;
 * what it does have to is take VALID_FS off before the first write, or a cut
 * after it would read as clean. */
static int w_reopen(void *fsv, int ro) {
    vibeos_ext2_t *fs = (vibeos_ext2_t *)fsv;

    if (fs->recover_due) {
        int was = fs->cold;

        if (vibeos_ext2_recover_due(fs) != 0) {
            return -VIBEOS_EIO;
        }
        /* The superblock is the replayed one now. The operations were chosen
         * by the one before it, so a different answer means read-only. */
        ext4_w_look(fs);
        if (fs->cold != was) {
            fs->cold = 2;
            fs->shut = 1;
            fs->j.dead = 1;
        }
    }
    if (ro || !fs->shut || fs->cold == 2u) {
        return 0;
    }
    if (fs->cold == 1u) {
        fs->cold = 0;
        fs->shut = 0;
        fs->j.dead = 0;
        if (w_start(fs) != 0) {   /* which forgets fs->j: stopped again, for good */
            fs->cold = 2;
            fs->shut = 1;
            fs->j.dead = 1;
        }
        return 0;
    }
    fs->shut = 0;
    fs->j.dead = 0;
    fs->writable = 1;
    mount_count(fs);
    return w_sync(fsv);
}

static int w_tick(void *fsv) {
    return ext4_j_tick((vibeos_ext2_t *)fsv);
}

static long w_readlink(void *fsv, const char *path, char *buf, uint32_t cap) {
    vibeos_ext2_t *fs = (vibeos_ext2_t *)fsv;
    uint8_t inode[EXT2_MAX_INODE_SIZE];
    vibeos_fs_node_t node;
    uint32_t ino;
    long got;

    ino = ext2_resolve(fs, path, inode);
    if (ino == EXT2_DIR_ERROR) {
        return -VIBEOS_EIO;
    }
    if (ino == 0u) {
        return -VIBEOS_ENOENT;
    }
    if ((le16(inode) & VIBEOS_S_IFMT) != VIBEOS_S_IFLNK) {
        return -VIBEOS_EINVAL;
    }
    node_fill(ino, inode, &node);
    if (node.size < cap) {
        cap = (uint32_t)node.size;
    }
    got = ext2_op_read_at(fs, &node, 0, buf, cap);
    return got < 0 ? -VIBEOS_EIO : got;
}

/* A regular file the writer can change: an extent inode, in units of blocks. */
static int file_check(const uint8_t *inode) {
    uint32_t mode = le16(inode) & VIBEOS_S_IFMT;

    if (mode == VIBEOS_S_IFDIR) {
        return -VIBEOS_EISDIR;
    }
    if (mode != VIBEOS_S_IFREG) {
        return -VIBEOS_EINVAL;
    }
    if ((le32(inode + 0x20u) & INODE_FLAG_EXTENTS) == 0u || (le32(inode + 0x20u) & INODE_FLAG_HUGE) != 0u) {
        return -VIBEOS_EOPNOTSUPP;
    }
    return 0;
}

/* A regular file the writer can change only once it is extent-mapped: a
 * block-mapped one is converted first (bm_migrate), in the operation's own
 * transaction. A huge_file inode counts its blocks in another unit and stays
 * refused. */
static int file_migrate(vibeos_ext2_t *fs, uint32_t ino, uint8_t *inode) {
    uint32_t flags = le32(inode + 0x20u);

    if ((le16(inode) & VIBEOS_S_IFMT) != VIBEOS_S_IFREG || (flags & INODE_FLAG_EXTENTS) != 0u ||
        (flags & INODE_FLAG_HUGE) != 0u) {
        return 0;
    }
    return bm_migrate(fs, ino, inode);
}

/* write_at: `len` bytes at `off`, the file growing as needed.
 *
 * The file's extents are loaded into the volume's list once, and each block of
 * the write is mapped through it:
 *  - a hole takes, in one allocation, as many blocks as the rest of the write
 *    reaches before the next extent, asked for right after the extent before -
 *    so a large or appending write stays one extent instead of one per block;
 *  - a block inside an unwritten extent is split out of it and made written,
 *    and only that block - the rest still reads as zeros;
 *  - a block the write covers whole is written straight from the caller; a
 *    part of one is read, patched and written back, or zero-filled first when
 *    the block is new, since a fresh block holds whatever its last owner left.
 * The tree is written back only if the list changed, and the inode last, so it
 * never names a block that is not there yet. A failure part-way returns the
 * bytes done, as write(2) does; the blocks taken for the part not written stay
 * the file's (E4-009). */
static long x_write_at(void *fsv, const vibeos_fs_node_t *node, uint64_t off, const void *buf, uint32_t len) {
    vibeos_ext2_t *fs = (vibeos_ext2_t *)fsv;
    uint8_t inode[EXT2_MAX_INODE_SIZE];
    const uint8_t *src = (const uint8_t *)buf;
    uint32_t bs = fs->block_size, ino = (uint32_t)node->id, done = 0;
    uint64_t size, end, fresh_from = 0, fresh_to = 0;
    int rc = 0, dirty = 0;
    /* The runs this call took, so that a failure can give them back (E4-009).
     * Bounded: past it the write is short, which POSIX allows. */
    struct {
        uint32_t lblk, count;
    } runs[WRITE_RUNS_MAX];
    uint32_t nruns = 0;

    if (node->id == 0u || node->id > 0xFFFFFFFFull || inode_get(fs, ino, inode) != 0 ||
        ext2_node_stale(fs, node, inode)) {
        return -VIBEOS_ENOENT;   /* not into a file that took a gone file's number (E4-012) */
    }
    rc = file_migrate(fs, ino, inode);
    if (rc == 0) {
        rc = file_check(inode);
    }
    if (rc != 0) {
        return rc;
    }
    if (len == 0u) {
        return 0;
    }
    if (off > 0xFFFFFFFFull * bs || len > 0xFFFFFFFFull * bs - off) {
        return -VIBEOS_EFBIG;
    }
    size = ext2_inode_size(inode);
    end = off + len;
    if (end > 0x7FFFFFFFull && (fs->ro_compat & RO_COMPAT_LARGE_FILE) == 0u) {
        return -VIBEOS_EFBIG;
    }
    rc = ext_load(fs, ino, inode, (uint32_t)(off / bs));
    if (rc != 0) {
        return rc;
    }
    while (done < len) {
        uint64_t pos = off + done;
        uint32_t bi = (uint32_t)(pos / bs), within = (uint32_t)(pos % bs), chunk = bs - within;
        uint64_t phys;
        int uninit, fresh;

        if (chunk > len - done) {
            chunk = len - done;
        }
        /* Past the window's leaves the list knows nothing: a short write, and
         * the caller's next call loads the window there (E4-008). */
        if (fs->win.on && (bi < fs->win.lo || bi >= fs->win.hi)) {
            break;
        }
        phys = ext_map(fs, bi, &uninit);
        if (phys == 0u) {
            /* A hole: take as many blocks as the rest of this write reaches
             * before the next extent, so a big write is a few extents. */
            uint32_t last = (uint32_t)((end - 1u) / bs), want, got, nexti = ext_search(fs, bi);
            uint64_t goal, start;
            int at_end;

            want = last - bi + 1u;
            if (nexti < fs->ext_n && fs->ext[nexti].lblk - bi < want) {
                want = fs->ext[nexti].lblk - bi;
            }
            if (want > 32768u) {
                want = 32768u;
            }
            if (fs->win.on && (uint64_t)bi + want > fs->win.hi) {
                want = (uint32_t)(fs->win.hi - bi);
            }
            goal = nexti > 0u ? e_start(fs, nexti - 1u) + e_len(fs, nexti - 1u) : g_start(fs, (ino - 1u) / fs->inodes_per_group);
            if (nruns == WRITE_RUNS_MAX) {
                break;   /* a short write: every run this call took can still be given back */
            }
            at_end = nexti >= fs->ext_n;
            fs->alloc_ino = ino;
            rc = balloc(fs, goal, want, &start, &got);
            fs->alloc_ino = 0;
            if (rc == 0) {
                rc = ext_add(fs, bi, got, start);
                if (rc != 0) {
                    (void)bfree(fs, start, got);
                } else if (at_end) {
                    /* At the end of the file: what follows is kept for it. */
                    pa_set(fs, ino, start + got, (uint64_t)bi + got);
                }
            }
            if (rc != 0) {
                break;
            }
            dirty = 1;
            fresh_from = bi;
            fresh_to = (uint64_t)bi + got;
            runs[nruns].lblk = bi;
            runs[nruns].count = got;
            nruns++;
            phys = start;
        } else if (uninit) {
            rc = ext_make_init(fs, bi);
            if (rc != 0) {
                break;
            }
            dirty = 1;
            fresh_from = bi;
            fresh_to = (uint64_t)bi + 1u;
        }
        fresh = bi >= fresh_from && bi < fresh_to;
        if (done > 0u && ext4_j_low(fs)) {
            /* A short write, which the caller's next call continues in a new
             * transaction. Through the failure path below: the rest of a run
             * taken for this write has not been written and must leave the file. */
            rc = -VIBEOS_ENOSPC;
        } else if (chunk == bs) {
            rc = blk_data(fs, phys, src + done);
        } else {
            if (fresh) {
                memset(fs->wbuf, 0, bs);
            } else if (ext2_read_block(fs, phys, fs->wbuf) != 0) {
                rc = -VIBEOS_EIO;
                break;
            }
            memcpy(fs->wbuf + within, src + done, chunk);
            rc = blk_data(fs, phys, fs->wbuf);
        }
        if (rc != 0) {
            /* A block of a run this call took, not written: the rest of the
             * run would read as whatever those blocks last held - another
             * file's bytes, perhaps (E4-009). Out of the file, back to the
             * volume; and if the list cannot be split to do it, zeros. */
            if (fresh && bi < fresh_to) {
                if (ext_punch(fs, bi, (uint32_t)(fresh_to - bi)) != 0) {
                    uint64_t k;

                    memset(fs->wbuf, 0, bs);
                    for (k = bi; k < fresh_to; k++) {
                        int un = 0;
                        uint64_t p = ext_map(fs, (uint32_t)k, &un);

                        if (p != 0u && blk_data(fs, p, fs->wbuf) != 0) {
                            (void)ext2_fault(fs, k);
                        }
                    }
                }
            }
            break;
        }
        done += chunk;
    }
    if (dirty) {
        int rs = ext_store(fs, ino, inode);

        if (rs != 0) {
            /* The tree could not take the new extents - no room for a leaf.
             * The file is as it was, so the blocks this call took go back:
             * they were leaked, marked in use and named by nothing (E4-009). */
            uint32_t r;

            for (r = 0; r < nruns; r++) {
                (void)ext_punch(fs, runs[r].lblk, runs[r].count);
            }
            return rs;
        }
    }
    if (done > 0u) {
        if (off + done > size) {
            set_size(inode, off + done);
        }
        touch_mc(inode);
        if (inode_put(fs, ino, inode) != 0) {
            return -VIBEOS_EIO;
        }
    }
    return done > 0u ? (long)done : rc;
}

static int x_truncate(void *fsv, const vibeos_fs_node_t *node, uint64_t new_size) {
    vibeos_ext2_t *fs = (vibeos_ext2_t *)fsv;
    uint8_t inode[EXT2_MAX_INODE_SIZE];
    uint32_t bs = fs->block_size, ino = (uint32_t)node->id;
    uint64_t size;
    int rc;

    if (node->id == 0u || node->id > 0xFFFFFFFFull || inode_get(fs, ino, inode) != 0 ||
        ext2_node_stale(fs, node, inode)) {
        return -VIBEOS_ENOENT;   /* E4-012 */
    }
    pa_drop(fs, ino);   /* its end moves: what was kept after the old one is not after the new */
    rc = file_migrate(fs, ino, inode);
    if (rc == 0) {
        rc = file_check(inode);
    }
    if (rc != 0) {
        return rc;
    }
    if (new_size > 0xFFFFFFFFull * bs || (new_size > 0x7FFFFFFFull && (fs->ro_compat & RO_COMPAT_LARGE_FILE) == 0u)) {
        return -VIBEOS_EFBIG;
    }
    size = ext2_inode_size(inode);
    if (new_size < size) {
        uint32_t keep = (uint32_t)((new_size + bs - 1u) / bs);

        rc = ext_load(fs, ino, inode, (uint32_t)(new_size / bs));
        if (rc != 0) {
            return rc;
        }
        /* The bytes of the last block past the new end must read as zeros when
         * the file grows again: a block can be partly kept. Through the
         * journal (blk_write), not in place: zeroed ahead of the commit, a
         * power cut left the old size over bytes already gone - Linux closes
         * that with its orphan list, and this driver has none. Found by the
         * power-cut sweep. */
        if (new_size % bs != 0u) {
            int uninit;
            uint64_t phys = ext_map(fs, (uint32_t)(new_size / bs), &uninit);

            if (phys != 0u && !uninit) {
                if (ext2_read_block(fs, phys, fs->wbuf) != 0) {
                    return -VIBEOS_EIO;
                }
                memset(fs->wbuf + new_size % bs, 0, bs - (uint32_t)(new_size % bs));
                if (blk_write(fs, phys, fs->wbuf) != 0) {
                    return -VIBEOS_EIO;
                }
            }
        }
        /* The new size first, so that a commit between pieces - and a mount
         * that finishes the job from the orphan list - frees past it. */
        int listed = 0;

        set_size(inode, new_size);
        touch_mc(inode);
        rc = free_tail(fs, ino, inode, keep, &listed);
        if (rc == 0 && listed) {
            rc = orphan_unlink(fs, ino, le32(inode + 0x14u));
            st32(inode + 0x14u, 0);
        }
        if (rc != 0) {
            return rc;
        }
    }
    set_size(inode, new_size);
    touch_mc(inode);
    return inode_put(fs, ino, inode);
}

/* fallocate (E4-011). Allocation walks [first, last] a window at a time and
 * gives every hole an unwritten extent; a punch zeroes the partial blocks at
 * its ends - those that hold written bytes - and takes the whole blocks out,
 * a window at a time, with ext_punch. One transaction, as every operation. */
static int fa_zero_part(vibeos_ext2_t *fs, uint32_t ino, uint8_t *inode, uint64_t pos, uint32_t from, uint32_t to) {
    uint32_t bs = fs->block_size;
    uint64_t phys;
    int uninit, rc;

    rc = ext_load(fs, ino, inode, (uint32_t)(pos / bs));
    if (rc != 0) {
        return rc;
    }
    phys = ext_map(fs, (uint32_t)(pos / bs), &uninit);
    if (phys == 0u || uninit) {
        return 0;   /* a hole, or not written: it reads as zeros already */
    }
    if (ext2_read_block(fs, phys, fs->wbuf) != 0) {
        return -VIBEOS_EIO;
    }
    memset(fs->wbuf + from, 0, to - from);
    return blk_data(fs, phys, fs->wbuf);
}

static int x_fallocate(void *fsv, const vibeos_fs_node_t *node, uint32_t mode, uint64_t off, uint64_t len) {
    vibeos_ext2_t *fs = (vibeos_ext2_t *)fsv;
    uint8_t inode[EXT2_MAX_INODE_SIZE];
    uint32_t bs = fs->block_size, ino = (uint32_t)node->id;
    uint64_t end = off + len, size, b, last;
    int rc;

    if (node->id == 0u || node->id > 0xFFFFFFFFull || inode_get(fs, ino, inode) != 0 ||
        ext2_node_stale(fs, node, inode)) {
        return -VIBEOS_ENOENT;
    }
    rc = file_migrate(fs, ino, inode);
    if (rc == 0) {
        rc = file_check(inode);
    }
    if (rc != 0) {
        return rc;
    }
    if (len == 0u || end < off || end > 0xFFFFFFFFull * bs ||
        (end > 0x7FFFFFFFull && (fs->ro_compat & RO_COMPAT_LARGE_FILE) == 0u)) {
        return -VIBEOS_EFBIG;
    }
    size = ext2_inode_size(inode);
    if ((mode & VIBEOS_FALLOC_PUNCH) != 0u) {
        uint64_t whole_from, whole_to;

        /* As Linux's: nothing past the end of the file is punched, and a punch
         * that starts there changes nothing, its times included. */
        if (off >= size) {
            return 0;
        }
        if (end > size) {
            end = size;
        }
        {
            /* The blocks the punch covers whole are freed; the bytes of a block
             * it covers in part are zeroed. A block it reaches to the end of
             * the file is whole, the bytes past the end being nobody's. */
            uint64_t hb = off / bs, tb = (end - 1u) / bs, head_end = (hb + 1u) * bs;
            int head_part = off % bs != 0u || (end < head_end && end != size);

            whole_from = head_part ? hb + 1u : hb;
            if (head_part) {
                rc = fa_zero_part(fs, ino, inode, off, (uint32_t)(off % bs),
                                  (uint32_t)((end < head_end ? end : head_end) - hb * bs));
            }
            if (end == size) {
                whole_to = (end + bs - 1u) / bs;
            } else if (end % bs != 0u && tb != hb) {
                whole_to = tb;
                if (rc == 0) {
                    rc = fa_zero_part(fs, ino, inode, end, 0, (uint32_t)(end % bs));
                }
            } else {
                whole_to = end / bs;
            }
        }
        for (b = whole_from; rc == 0 && b < whole_to;) {
            uint64_t stop = whole_to;

            rc = ext_load(fs, ino, inode, (uint32_t)b);
            if (rc != 0) {
                break;
            }
            if (fs->win.on && stop > fs->win.hi) {
                stop = fs->win.hi;
            }
            rc = ext_punch(fs, (uint32_t)b, (uint32_t)(stop - b));
            if (rc == 0) {
                rc = ext_store(fs, ino, inode);
            }
            b = stop;
        }
        if (rc != 0) {
            return rc;
        }
        touch_mc(inode);
        return inode_put(fs, ino, inode);
    }
    last = (end - 1u) / bs;
    for (b = off / bs; b <= last;) {
        uint64_t lim = last;
        int dirty = 0;

        rc = ext_load(fs, ino, inode, (uint32_t)b);
        if (rc != 0) {
            return rc;
        }
        if (fs->win.on && fs->win.hi - 1u < lim) {
            lim = fs->win.hi - 1u;
        }
        while (b <= lim && fs->ext_n + 2u < ext_cap(fs)) {
            uint32_t i = ext_search(fs, (uint32_t)b), want, got;
            uint64_t hole_end = lim, start, goal;

            if (i < fs->ext_n && fs->ext[i].lblk <= b) {
                b = (uint64_t)fs->ext[i].lblk + e_len(fs, i);   /* there already */
                continue;
            }
            if (i < fs->ext_n && fs->ext[i].lblk - 1u < hole_end) {
                hole_end = fs->ext[i].lblk - 1u;
            }
            want = hole_end - b + 1u > 32767u ? 32767u : (uint32_t)(hole_end - b + 1u);
            goal = i > 0u ? e_start(fs, i - 1u) + e_len(fs, i - 1u) : g_start(fs, (ino - 1u) / fs->inodes_per_group);
            rc = balloc(fs, goal, want, &start, &got);
            if (rc == 0) {
                rc = ext_add_kind(fs, (uint32_t)b, got, start, 1);
                if (rc != 0) {
                    (void)bfree(fs, start, got);
                }
            }
            if (rc != 0) {
                if (dirty) {
                    (void)ext_store(fs, ino, inode);
                    (void)inode_put(fs, ino, inode);
                }
                return rc;
            }
            dirty = 1;
            b += got;
        }
        if (dirty) {
            rc = ext_store(fs, ino, inode);
            if (rc != 0) {
                return rc;
            }
        }
        if (b <= lim) {
            continue;   /* the window's list filled: store, load again from here */
        }
        b = lim + 1u;
    }
    if ((mode & VIBEOS_FALLOC_KEEP_SIZE) == 0u && end > size) {
        set_size(inode, end);
        touch_mc(inode);
    } else {
        touch_c(inode);
    }
    return inode_put(fs, ino, inode);
}

static int x_create(void *fsv, const char *path, uint32_t mode, vibeos_fs_node_t *out) {
    vibeos_ext2_t *fs = (vibeos_ext2_t *)fsv;
    uint8_t inode[EXT2_MAX_INODE_SIZE];
    uint32_t ino = 0;
    int rc = node_create(fs, path, VIBEOS_S_IFREG | (mode & 07777u), 0, 0, 0, &ino);

    if (rc != 0) {
        return rc;
    }
    if (inode_get(fs, ino, inode) != 0) {
        return -VIBEOS_EIO;
    }
    node_fill(ino, inode, out);
    return 0;
}

/* A node that is not a file, a directory or a link: a socket's name, a FIFO
 * (E4-011). Devices too, by type - their number is left 0, as nothing in this
 * kernel hands one through the VFS. */
static int x_mknod(void *fsv, const char *path, uint32_t mode, vibeos_fs_node_t *out) {
    vibeos_ext2_t *fs = (vibeos_ext2_t *)fsv;
    uint8_t inode[EXT2_MAX_INODE_SIZE];
    uint32_t ino = 0, t = mode & VIBEOS_S_IFMT;
    int rc;

    if (t != VIBEOS_S_IFIFO && t != VIBEOS_S_IFSOCK && t != VIBEOS_S_IFCHR && t != VIBEOS_S_IFBLK) {
        return -VIBEOS_EINVAL;
    }
    rc = node_create(fs, path, mode, 0, 0, 0, &ino);
    if (rc != 0) {
        return rc;
    }
    if (inode_get(fs, ino, inode) != 0) {
        return -VIBEOS_EIO;
    }
    node_fill(ino, inode, out);
    return 0;
}

static int x_mkdir(void *fsv, const char *path, const vibeos_fs_attr_t *as) {
    uint32_t ino, mode = VIBEOS_S_IFDIR | (as ? as->mode & 07777u : 0755u);

    /* node_create's errno as it is (#282): EEXIST, ENOSPC, ENOTDIR and EIO
     * were all -1, and the Linux handler could only guess EIO. */
    return node_create((vibeos_ext2_t *)fsv, path, mode, 0, 0, as, &ino);
}

static int x_symlink(void *fsv, const char *target, const char *path, const vibeos_fs_attr_t *as) {
    uint32_t ino;

    return node_create((vibeos_ext2_t *)fsv, path, VIBEOS_S_IFLNK | 0777u, target, cstr_len(target), as,
                       &ino);
}

/* unlink and rmdir: the name goes, the link count drops, and a last name takes
 * the inode and its blocks with it. */
static int remove_name(vibeos_ext2_t *fs, const char *path, int want_dir) {
    uint8_t parent[EXT2_MAX_INODE_SIZE], inode[EXT2_MAX_INODE_SIZE];
    uint32_t plen, nlen, pino, ino = 0, links;
    const char *name;
    int rc;

    rc = path_split(path, &plen, &name, &nlen);
    if (rc != 0) {
        return want_dir ? -VIBEOS_EBUSY : rc;
    }
    if (name_is_dot(name, nlen)) {
        return nlen == 1u ? -VIBEOS_EINVAL : -VIBEOS_ENOTEMPTY;
    }
    pino = resolve_n(fs, path, plen, parent);
    if (pino == EXT2_DIR_ERROR) {
        return -VIBEOS_EIO;
    }
    if (pino == 0u) {
        return -VIBEOS_ENOENT;
    }
    ino = ext2_dir_find(fs, pino, parent, name, nlen);
    if (ino == EXT2_DIR_ERROR) {
        return -VIBEOS_EIO;   /* M-239: not "no such name" */
    }
    if (ino == 0u || ext2_read_inode(fs, ino, inode) != 0) {
        return -VIBEOS_ENOENT;
    }
    if (want_dir && !ext2_inode_is_dir(inode)) {
        return -VIBEOS_ENOTDIR;
    }
    if (!want_dir && ext2_inode_is_dir(inode)) {
        return -VIBEOS_EISDIR;
    }
    if (want_dir && !dir_empty(fs, ino)) {
        return -VIBEOS_ENOTEMPTY;
    }
    rc = dir_edit(fs, pino, name, nlen, 1, 0, 0, &links);
    if (rc != 0) {
        return rc;
    }
    if (want_dir) {
        rc = dir_links_adjust(fs, pino, -1);
        if (rc == 0) {
            rc = inode_release(fs, ino, inode);
        }
        return rc;
    }
    links = le16(inode + 0x1Au);
    if (links > 1u) {
        st16(inode + 0x1Au, links - 1u);
        touch_c(inode);
        return inode_put(fs, ino, inode);
    }
    return last_name_gone(fs, ino, inode);
}

static int x_unlink(void *fsv, const char *path) {
    return remove_name((vibeos_ext2_t *)fsv, path, 0) == 0 ? 0 : -1;
}

static int x_rmdir(void *fsv, const char *path) {
    return remove_name((vibeos_ext2_t *)fsv, path, 1);
}

static int x_link(void *fsv, const char *existing, const char *path) {
    vibeos_ext2_t *fs = (vibeos_ext2_t *)fsv;
    uint8_t src[EXT2_MAX_INODE_SIZE], parent[EXT2_MAX_INODE_SIZE];
    uint32_t sino, plen, nlen, pino;
    const char *name;
    int rc;

    sino = ext2_resolve(fs, existing, src);
    if (sino == EXT2_DIR_ERROR) {
        return -VIBEOS_EIO;
    }
    if (sino == 0u) {
        return -VIBEOS_ENOENT;
    }
    if (ext2_inode_is_dir(src)) {
        return -VIBEOS_EPERM;
    }
    rc = path_split(path, &plen, &name, &nlen);
    if (rc != 0) {
        return rc;
    }
    if (name_is_dot(name, nlen)) {
        return -VIBEOS_EEXIST;
    }
    pino = resolve_n(fs, path, plen, parent);
    if (pino == EXT2_DIR_ERROR) {
        return -VIBEOS_EIO;
    }
    if (pino == 0u) {
        return -VIBEOS_ENOENT;
    }
    if (!ext2_inode_is_dir(parent)) {
        return -VIBEOS_ENOTDIR;
    }
    if (name_refused(fs, parent, name, nlen)) {
        return -VIBEOS_EINVAL;
    }
    {
        /* A directory that cannot be read is not one the name is in
         * (M-239): EIO, not EEXIST. */
        uint32_t there = ext2_dir_find(fs, pino, parent, name, nlen);

        if (there == EXT2_DIR_ERROR) {
            return -VIBEOS_EIO;
        }
        if (there != 0u) {
            return -VIBEOS_EEXIST;
        }
    }
    if (le16(src + 0x1Au) >= NLINK_MAX) {
        return -VIBEOS_EMLINK;
    }
    rc = dir_add_entry(fs, pino, name, nlen, sino, ftype_of(le16(src)));
    if (rc != 0) {
        return rc;
    }
    st16(src + 0x1Au, le16(src + 0x1Au) + 1u);
    touch_c(src);
    return inode_put(fs, sino, src);
}

/* rename: the target's name is pointed at the source (or a name made), the
 * source's name removed, and the counts and ".." that follow from a directory
 * having moved are put right. */
static int x_rename(void *fsv, const char *from, const char *to, uint32_t flags) {
    vibeos_ext2_t *fs = (vibeos_ext2_t *)fsv;
    uint8_t p1[EXT2_MAX_INODE_SIZE], p2[EXT2_MAX_INODE_SIZE], src[EXT2_MAX_INODE_SIZE], dst[EXT2_MAX_INODE_SIZE];
    uint32_t plen1, plen2, nlen1, nlen2, pino1, pino2, sino, dino = 0, scratch;
    const char *name1, *name2;
    int rc, src_dir, have_dst;

    if (path_split(from, &plen1, &name1, &nlen1) != 0 || path_split(to, &plen2, &name2, &nlen2) != 0) {
        return -VIBEOS_EINVAL;
    }
    if (name_is_dot(name1, nlen1) || name_is_dot(name2, nlen2)) {
        return -VIBEOS_EINVAL;
    }
    pino1 = resolve_n(fs, from, plen1, p1);
    pino2 = resolve_n(fs, to, plen2, p2);
    if (pino1 == EXT2_DIR_ERROR || pino2 == EXT2_DIR_ERROR) {
        return -VIBEOS_EIO;
    }
    if (pino1 == 0u || pino2 == 0u) {
        return -VIBEOS_ENOENT;
    }
    if (!ext2_inode_is_dir(p1) || !ext2_inode_is_dir(p2)) {
        return -VIBEOS_ENOTDIR;
    }
    if (name_refused(fs, p1, name1, nlen1) || name_refused(fs, p2, name2, nlen2)) {
        return -VIBEOS_EINVAL;
    }
    sino = ext2_dir_find(fs, pino1, p1, name1, nlen1);
    if (sino == EXT2_DIR_ERROR) {
        return -VIBEOS_EIO;   /* M-239 */
    }
    if (sino == 0u || ext2_read_inode(fs, sino, src) != 0) {
        return -VIBEOS_ENOENT;
    }
    src_dir = ext2_inode_is_dir(src);
    dino = ext2_dir_find(fs, pino2, p2, name2, nlen2);
    if (dino == EXT2_DIR_ERROR) {
        return -VIBEOS_EIO;   /* M-239 */
    }
    have_dst = dino != 0u;
    if (have_dst && ext2_read_inode(fs, dino, dst) != 0) {
        return -VIBEOS_EIO;
    }
    if (have_dst && dino == sino) {
        return 0;   /* two names for one file: POSIX does nothing */
    }
    if (have_dst && (flags & VIBEOS_RENAME_NOREPLACE) != 0u) {
        return -VIBEOS_EEXIST;
    }
    if (src_dir) {
        /* A directory goes nowhere below itself: walk the target's parents up. */
        uint32_t x = pino2, steps = 0;

        while (x != VIBEOS_EXT2_ROOT_INO) {
            if (x == sino) {
                return -VIBEOS_EINVAL;
            }
            /* A volume whose ".." leads round in a circle never reaches the
             * root: no path is longer than the volume has directories. */
            if (++steps > le32(fs->sb) || dir_dotdot(fs, x, 0, &x) != 0) {
                return -VIBEOS_EIO;
            }
        }
        if (sino == VIBEOS_EXT2_ROOT_INO) {
            return -VIBEOS_EINVAL;
        }
    }
    if (have_dst) {
        if (src_dir && !ext2_inode_is_dir(dst)) {
            return -VIBEOS_ENOTDIR;
        }
        if (!src_dir && ext2_inode_is_dir(dst)) {
            return -VIBEOS_EISDIR;
        }
        if (src_dir && !dir_empty(fs, dino)) {
            return -VIBEOS_ENOTEMPTY;
        }
        rc = dir_edit(fs, pino2, name2, nlen2, 2, sino, ftype_of(le16(src)), &scratch);
    } else {
        if (src_dir && pino1 != pino2 && le16(p2 + 0x1Au) >= NLINK_MAX && (fs->ro_compat & RO_COMPAT_DIR_NLINK) == 0u) {
            return -VIBEOS_EMLINK;
        }
        rc = dir_add_entry(fs, pino2, name2, nlen2, sino, ftype_of(le16(src)));
    }
    if (rc != 0) {
        return rc;
    }
    /* The old name goes. In one directory the add above has already moved
     * things in its block, which is why this looks the name up afresh. */
    rc = dir_edit(fs, pino1, name1, nlen1, 1, 0, 0, &scratch);
    if (rc != 0) {
        return rc;
    }
    if (src_dir && pino1 != pino2) {
        rc = dir_dotdot(fs, sino, pino2, &scratch);
        if (rc == 0) {
            rc = dir_links_adjust(fs, pino1, -1);
        }
        if (rc == 0 && !have_dst) {
            rc = dir_links_adjust(fs, pino2, 1);
        }
        if (rc != 0) {
            return rc;
        }
    }
    if (have_dst) {
        if (src_dir) {
            /* The replaced directory's ".." counted against pino2, and so
             * did the moved one's: the target's goes, the source's stays
             * (pino1 == pino2) or came in just above. */
            if (pino1 == pino2) {
                rc = dir_links_adjust(fs, pino2, -1);
            }
            if (rc == 0) {
                rc = inode_release(fs, dino, dst);
            }
        } else if (le16(dst + 0x1Au) > 1u) {
            st16(dst + 0x1Au, le16(dst + 0x1Au) - 1u);
            touch_c(dst);
            rc = inode_put(fs, dino, dst);
        } else {
            rc = last_name_gone(fs, dino, dst);
        }
        if (rc != 0) {
            return rc;
        }
    }
    if (ext2_read_inode(fs, sino, src) != 0) {
        return -VIBEOS_EIO;
    }
    touch_c(src);
    return inode_put(fs, sino, src);
}

/* A chmod of a file with an access list changes the list too, in the same
 * transaction (Linux's posix_acl_chmod). */
static int acl_follow_mode(vibeos_ext2_t *fs, uint32_t ino, const uint8_t *inode, uint32_t mode) {
    uint8_t disk[VIBEOS_ACL_HDR + 64u * VIBEOS_ACL_ENTRY], v[VIBEOS_ACL_HDR + 64u * VIBEOS_ACL_ENTRY];
    vibeos_fs_node_t node = {0};
    long n, w;

    node.id = ino;
    node.gen = ext2_inode_gen(inode);
    n = x_getxattr_raw(fs, &node, VIBEOS_XATTR_ACL_ACCESS, "", 0, disk, sizeof(disk));
    if (n == -VIBEOS_ENODATA) {
        return 0;
    }
    if (n < 0 || (w = acl_from_disk(disk, (uint32_t)n, v, sizeof(v))) < 0 || vibeos_acl_valid(v, (uint32_t)w) != 0) {
        return -VIBEOS_EIO;
    }
    vibeos_acl_chmod(v, (uint32_t)w, mode);
    n = acl_to_disk(v, (uint32_t)w, disk, sizeof(disk));
    return n < 0 ? (int)n : xa_change(fs, &node, VIBEOS_XATTR_ACL_ACCESS, "", 0, disk, (uint32_t)n, 0, 0, -1);
}

static int attr_apply(vibeos_ext2_t *fs, uint32_t ino, uint8_t *inode, const vibeos_fs_attr_t *a) {
    int rc;

    if ((a->valid & VIBEOS_ATTR_MODE) != 0u) {
        st16(inode, (le16(inode) & VIBEOS_S_IFMT) | (a->mode & 07777u));
    }
    if ((a->valid & VIBEOS_ATTR_UID) != 0u) {
        st16(inode + 0x02u, a->uid);
        st16(inode + 0x78u, a->uid >> 16);
    }
    if ((a->valid & VIBEOS_ATTR_GID) != 0u) {
        st16(inode + 0x18u, a->gid);
        st16(inode + 0x7Au, a->gid >> 16);
    }
    if ((a->valid & VIBEOS_ATTR_ATIME) != 0u) {
        time_set(inode, T_ATIME, a->atime_ns);
    }
    if ((a->valid & VIBEOS_ATTR_MTIME) != 0u) {
        time_set(inode, T_MTIME, a->mtime_ns);
    }
    touch_c(inode);
    rc = inode_put(fs, ino, inode);
    if (rc == 0 && (a->valid & VIBEOS_ATTR_MODE) != 0u) {
        rc = acl_follow_mode(fs, ino, inode, a->mode);
    }
    return rc;
}

static int x_setattr(void *fsv, const char *path, const vibeos_fs_attr_t *attr) {
    vibeos_ext2_t *fs = (vibeos_ext2_t *)fsv;
    uint8_t inode[EXT2_MAX_INODE_SIZE];
    uint32_t ino = ext2_resolve(fs, path, inode);

    if (ino == EXT2_DIR_ERROR) {
        return -VIBEOS_EIO;
    }
    if (ino == 0u) {
        return -VIBEOS_ENOENT;
    }
    return attr_apply(fs, ino, inode, attr);
}

static int x_setattr_node(void *fsv, const vibeos_fs_node_t *node, const vibeos_fs_attr_t *attr) {
    vibeos_ext2_t *fs = (vibeos_ext2_t *)fsv;
    uint8_t inode[EXT2_MAX_INODE_SIZE];

    if (node->id == 0u || node->id > 0xFFFFFFFFull || inode_get(fs, (uint32_t)node->id, inode) != 0 ||
        ext2_node_stale(fs, node, inode)) {
        return -VIBEOS_ENOENT;
    }
    return attr_apply(fs, (uint32_t)node->id, inode, attr);
}

/* Replace a file's contents, creating it: the original shape, for callers that
 * have a whole file. */
static long x_write_file(void *fsv, const char *path, const void *buf, uint32_t len) {
    vibeos_ext2_t *fs = (vibeos_ext2_t *)fsv;
    vibeos_fs_node_t node;
    long r;

    if (w_lookup(fs, path, &node) != 0) {
        if (x_create(fs, path, 0644u, &node) != 0) {
            return -1;
        }
    } else if (node.is_dir || x_truncate(fs, &node, 0) != 0) {
        return -1;
    }
    /* A write may be short by design - past the extent window, or past the
     * runs one call may take back (E4-008, E4-009) - and its caller is meant
     * to go on from there. This one did not, so a file whose free space came
     * in many pieces was replaced by its first 114 KiB, reported as written
     * in part: the nightly torture's seed 132903 (2026-11-28). */
    {
        uint32_t done = 0;

        while (done < len) {
            r = x_write_at(fs, &node, done, (const uint8_t *)buf + done, len - done);
            if (r <= 0) {
                return done ? (long)done : (r < 0 ? -1 : 0);
            }
            done += (uint32_t)r;
        }
        r = (long)done;
    }
    return r;
}

/* ---- one operation, one transaction (ext4_journal.c) ------------------- */

#define J_OP_INT(name, params, args)                                                            static int w_##name params {                                                                    vibeos_ext2_t *fs_ = (vibeos_ext2_t *)fsv;                                                 int rc_ = ext4_j_begin(fs_), end_;                                                          if (rc_ != 0) {                                                                                 return rc_;                                                                             }                                                                                           rc_ = x_##name args;                                                                        end_ = ext4_j_end(fs_);                                                                     return end_ != 0 ? end_ : rc_;                                                          }
#define J_OP_LONG(name, params, args)                                                           static long w_##name params {                                                                   vibeos_ext2_t *fs_ = (vibeos_ext2_t *)fsv;                                                 long r_;                                                                                    int rc_ = ext4_j_begin(fs_), end_;                                                          if (rc_ != 0) {                                                                                 return rc_;                                                                             }                                                                                           r_ = x_##name args;                                                                         end_ = ext4_j_end(fs_);                                                                     return end_ != 0 ? end_ : r_;                                                           }

J_OP_LONG(write_at, (void *fsv, const vibeos_fs_node_t *node, uint64_t off, const void *buf, uint32_t len),
          (fsv, node, off, buf, len))
J_OP_INT(truncate, (void *fsv, const vibeos_fs_node_t *node, uint64_t new_size), (fsv, node, new_size))
J_OP_INT(create, (void *fsv, const char *path, uint32_t mode, vibeos_fs_node_t *out), (fsv, path, mode, out))
J_OP_INT(mkdir, (void *fsv, const char *path, const vibeos_fs_attr_t *as), (fsv, path, as))
J_OP_INT(mknod, (void *fsv, const char *path, uint32_t mode, vibeos_fs_node_t *out), (fsv, path, mode, out))
J_OP_INT(fallocate, (void *fsv, const vibeos_fs_node_t *node, uint32_t mode, uint64_t off, uint64_t len),
         (fsv, node, mode, off, len))
J_OP_INT(symlink, (void *fsv, const char *target, const char *path, const vibeos_fs_attr_t *as),
         (fsv, target, path, as))
J_OP_INT(unlink, (void *fsv, const char *path), (fsv, path))
J_OP_INT(rmdir, (void *fsv, const char *path), (fsv, path))
J_OP_INT(link, (void *fsv, const char *existing, const char *path), (fsv, existing, path))
J_OP_INT(rename, (void *fsv, const char *from, const char *to, uint32_t flags), (fsv, from, to, flags))
J_OP_INT(setattr, (void *fsv, const char *path, const vibeos_fs_attr_t *attr), (fsv, path, attr))
J_OP_INT(setxattr, (void *fsv, const vibeos_fs_node_t *node, uint32_t index, const char *name, uint32_t nlen,
                    const void *value, uint32_t len, uint32_t flags), (fsv, node, index, name, nlen, value, len, flags))
J_OP_INT(removexattr, (void *fsv, const vibeos_fs_node_t *node, uint32_t index, const char *name, uint32_t nlen),
         (fsv, node, index, name, nlen))
J_OP_INT(setflags, (void *fsv, const vibeos_fs_node_t *node, uint32_t flags), (fsv, node, flags))
J_OP_INT(setattr_node, (void *fsv, const vibeos_fs_node_t *node, const vibeos_fs_attr_t *attr), (fsv, node, attr))
/* A read, and atime as Linux's default (relatime) keeps it (E4-013): set when
 * it is not after the last change, or is a day old - so a file read again and
 * again is written once, not on every read. A clock that went backwards is not
 * a day. The read's answer is the read's; a failed update loses only the time. */
static long w_read_at(void *fsv, const vibeos_fs_node_t *node, uint64_t off, void *buf, uint32_t len) {
    vibeos_ext2_t *fs = (vibeos_ext2_t *)fsv;
    uint8_t inode[EXT2_MAX_INODE_SIZE];
    long r = ext2_op_read_at(fsv, node, off, buf, len);
    uint64_t now = vibeos_fs_now_ns(), at;

    if (r < 0 || now == 0u || fs->j.dead || node->id == 0u || node->id > 0xFFFFFFFFull ||
        ext2_read_inode(fs, (uint32_t)node->id, inode) != 0 || ext2_node_stale(fs, node, inode)) {
        return r;
    }
    at = time_get(inode, T_ATIME);
    if (at > time_get(inode, T_MTIME) && at > time_get(inode, T_CTIME) && (now < at || now - at < 86400ull * NS)) {
        return r;
    }
    if (ext4_j_begin(fs) != 0) {
        return r;
    }
    time_set(inode, T_ATIME, now);
    (void)inode_put(fs, (uint32_t)node->id, inode);
    (void)ext4_j_end(fs);
    return r;
}

/* Every close of an ext4 file comes here: one that kept nothing opens no
 * transaction. */
static int w_release_node(void *fsv, uint64_t id) {
    vibeos_ext2_t *fs = (vibeos_ext2_t *)fsv;
    uint8_t inode[EXT2_MAX_INODE_SIZE];
    int rc, end;

    if (fs->orphan_n == 0u || id == 0u || id > 0xFFFFFFFFull) {
        return 0;
    }
    if (ext2_read_inode(fs, (uint32_t)id, inode) != 0) {
        return -VIBEOS_EIO;
    }
    if (!ext2_is_orphan(fs, inode)) {
        return 0;   /* a file with a name, or one already given back */
    }
    rc = ext4_j_begin(fs);
    if (rc != 0) {
        return rc;
    }
    rc = x_release_node(fsv, id);
    end = ext4_j_end(fs);
    return end != 0 ? end : rc;
}
J_OP_LONG(write_file, (void *fsv, const char *path, const void *buf, uint32_t len), (fsv, path, buf, len))

static const vibeos_fs_ops_t g_ext4_rw = {
    .lookup = w_lookup,
    .read_at = w_read_at,
    .write_file = w_write_file,
    .list = ext2_op_list,
    .list_from = ext2_op_list_from,
    .unlink = w_unlink,
    .mkdir = w_mkdir,
    .write_at = w_write_at,
    .truncate = w_truncate,
    .create = w_create,
    .mknod = w_mknod,
    .fallocate = w_fallocate,
    .getxattr = x_getxattr,
    .setxattr = w_setxattr,
    .removexattr = w_removexattr,
    .listxattr = x_listxattr,
    .getflags = x_getflags,
    .setflags = w_setflags,
    .rmdir = w_rmdir,
    .rename = w_rename,
    .link = w_link,
    .symlink = w_symlink,
    .readlink = w_readlink,
    .setattr = w_setattr,
    .getattr = w_getattr,
    .setattr_node = w_setattr_node,
    .statfs = w_statfs,
    .sync = w_sync,
    .settle = w_settle,
    .tick = w_tick,
    .shutdown = w_shutdown,
    .reopen = w_reopen,
    .errors = w_errors,
    .release_node = w_release_node,
    .serialize = 1,
};

/* A volume the writer does not keep (a device that takes no writes, a feature
 * it would leave stale) is read through the same node description. Its
 * attributes are read through wbuf, as on a written volume, so its calls are
 * serialised too: two cores reading attributes at once would share the one
 * buffer (E4-011). */
static const vibeos_fs_ops_t g_ext4_ro = {
    .lookup = w_lookup,
    .read_at = ext2_op_read_at,
    .list = ext2_op_list,
    .list_from = ext2_op_list_from,
    .readlink = w_readlink,
    .getattr = w_getattr,
    .statfs = w_statfs,
    .getxattr = x_getxattr,
    .listxattr = x_listxattr,
    .getflags = x_getflags,
    .errors = w_errors,
    .reopen = w_reopen,
    .serialize = 1,
};

const vibeos_fs_ops_t *ext4_ops(const vibeos_ext2_t *fs) {
    return fs->writable || fs->cold == 1u ? &g_ext4_rw : &g_ext4_ro;
}
