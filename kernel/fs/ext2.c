/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ext2, read-only; and the reader ext4_write.c's ext4 writer is built on.
 *
 * Portable: every byte comes through the block cache, which comes through a
 * function pair, so a fabricated image in an array exercises the same code the
 * kernel runs. Indirect block arithmetic is the part that is easy to get
 * subtly wrong and impossible to see wrong from a boot - a file just comes
 * back with the wrong contents somewhere past the twelfth block.
 */

#include "vibeos/storage.h"
#include "vibeos/ext2.h"
#include "vibeos/klog.h"
#include "vibeos/mbz.h"
#include "vibeos/abi_linux.h"   /* VIBEOS_EIO, as ext4_write.c */
#include "vibeos/utf8fold.h"
#include "ext2_internal.h"

static uint16_t rd16(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* One filesystem block, assembled from the 512-byte sectors under it. The
 * caller supplies the buffer; this file has no allocator. */
int ext2_read_block(vibeos_ext2_t *fs, uint64_t block, uint8_t *out) {
    uint32_t sectors = fs->block_size / VIBEOS_BLOCK_SIZE;

    /* A block this volume has, or nothing (H-013). Every read goes through here -
     * direct and indirect pointers from an inode, the inode table from a group
     * descriptor - and every one of those numbers comes from the volume. The
     * block layer bounds a read by the device, not the partition, so a pointer
     * past blocks_count but inside the device used to read another partition's
     * sectors. The mount keeps blocks_count for exactly this check. */
    if (fs->block_size == 0u || sectors == 0u || block >= fs->blocks_count) {
        (void)ext2_fault(fs, block);   /* a pointer off the volume */
        return -1;
    }
    /* In one read of the cache, which gives the device the misses as one run
     * (#89); it was a cache call and, cold, a device command per sector. */
    return ext2_block_read(fs, block, out);
}

/* What this driver reads. Everything else in the incompat word changes where
 * or how something is stored - meta_bg moves the group descriptors, inline
 * data puts a file in its inode, casefold changes what a name matches - and
 * reading such a volume without knowing would return the wrong bytes, so it is
 * refused. RECOVER is not in the list: the journal holds metadata newer than
 * the volume, so the mount replays it first (ext4_j_recover, step 3) and
 * mounts what that leaves - or, on a device that takes no writes, refuses,
 * because reading past it reads the past. A ro_compat feature only matters
 * to a writer. */
#define INCOMPAT_KNOWN (INCOMPAT_FILETYPE | INCOMPAT_EXTENTS | INCOMPAT_64BIT | INCOMPAT_FLEX_BG | \
                        INCOMPAT_CSUM_SEED | INCOMPAT_LARGEDIR | INCOMPAT_CASEFOLD)

/* Every feature by the name dumpe2fs prints (hierarchy F3 step 6): a volume
 * refused, or mounted read-only, says which feature decided it, at the mount,
 * rather than failing the first write that meets one. `say` is the log line,
 * a literal, because the kernel log keeps the pointer. */
typedef struct {
    uint8_t word;   /* 0 compat, 1 incompat, 2 ro_compat */
    uint32_t bit;
    const char *name;
    const char *say;
} ext4_feature_t;

static const ext4_feature_t g_ext4_features[] = {
    { 0, 0x1u, "dir_prealloc", "ext4: read-only, the writer does not keep compat feature dir_prealloc" },
    { 0, 0x2u, "imagic_inodes", "ext4: read-only, the writer does not keep compat feature imagic_inodes" },
    { 0, 0x4u, "has_journal", "ext4: read-only, the writer does not keep compat feature has_journal" },
    { 0, 0x8u, "ext_attr", "ext4: read-only, the writer does not keep compat feature ext_attr" },
    { 0, 0x10u, "resize_inode", "ext4: read-only, the writer does not keep compat feature resize_inode" },
    { 0, 0x20u, "dir_index", "ext4: read-only, the writer does not keep compat feature dir_index" },
    { 0, 0x40u, "lazy_bg", "ext4: read-only, the writer does not keep compat feature lazy_bg" },
    { 0, 0x100u, "exclude_bitmap", "ext4: read-only, the writer does not keep compat feature exclude_bitmap" },
    { 0, 0x200u, "sparse_super2", "ext4: read-only, the writer does not keep compat feature sparse_super2" },
    { 0, 0x400u, "fast_commit", "ext4: read-only, the writer does not keep compat feature fast_commit" },
    { 0, 0x800u, "stable_inodes", "ext4: read-only, the writer does not keep compat feature stable_inodes" },
    { 0, 0x1000u, "orphan_file", "ext4: read-only, the writer does not keep compat feature orphan_file" },
    { 1, 0x1u, "compression", "ext4: mount refused, incompat feature not read: compression" },
    { 1, 0x2u, "filetype", "ext4: mount refused, incompat feature not read: filetype" },
    { 1, 0x4u, "needs_recovery", "ext4: mount refused, incompat feature not read: needs_recovery" },
    { 1, 0x8u, "journal_dev", "ext4: mount refused, incompat feature not read: journal_dev" },
    { 1, 0x10u, "meta_bg", "ext4: mount refused, incompat feature not read: meta_bg" },
    { 1, 0x40u, "extent", "ext4: mount refused, incompat feature not read: extent" },
    { 1, 0x80u, "64bit", "ext4: mount refused, incompat feature not read: 64bit" },
    { 1, 0x100u, "mmp", "ext4: mount refused, incompat feature not read: mmp" },
    { 1, 0x200u, "flex_bg", "ext4: mount refused, incompat feature not read: flex_bg" },
    { 1, 0x400u, "ea_inode", "ext4: mount refused, incompat feature not read: ea_inode" },
    { 1, 0x1000u, "dirdata", "ext4: mount refused, incompat feature not read: dirdata" },
    { 1, 0x2000u, "metadata_csum_seed", "ext4: mount refused, incompat feature not read: metadata_csum_seed" },
    { 1, 0x4000u, "large_dir", "ext4: mount refused, incompat feature not read: large_dir" },
    { 1, 0x8000u, "inline_data", "ext4: mount refused, incompat feature not read: inline_data" },
    { 1, 0x10000u, "encrypt", "ext4: mount refused, incompat feature not read: encrypt" },
    { 1, 0x20000u, "casefold", "ext4: mount refused, incompat feature not read: casefold" },
    { 2, 0x1u, "sparse_super", "ext4: read-only, the writer does not keep ro_compat feature sparse_super" },
    { 2, 0x2u, "large_file", "ext4: read-only, the writer does not keep ro_compat feature large_file" },
    { 2, 0x4u, "btree_dir", "ext4: read-only, the writer does not keep ro_compat feature btree_dir" },
    { 2, 0x8u, "huge_file", "ext4: read-only, the writer does not keep ro_compat feature huge_file" },
    { 2, 0x10u, "uninit_bg", "ext4: read-only, the writer does not keep ro_compat feature uninit_bg" },
    { 2, 0x20u, "dir_nlink", "ext4: read-only, the writer does not keep ro_compat feature dir_nlink" },
    { 2, 0x40u, "extra_isize", "ext4: read-only, the writer does not keep ro_compat feature extra_isize" },
    { 2, 0x80u, "snapshot", "ext4: read-only, the writer does not keep ro_compat feature snapshot" },
    { 2, 0x100u, "quota", "ext4: read-only, the writer does not keep ro_compat feature quota" },
    { 2, 0x200u, "bigalloc", "ext4: read-only, the writer does not keep ro_compat feature bigalloc" },
    { 2, 0x400u, "metadata_csum", "ext4: read-only, the writer does not keep ro_compat feature metadata_csum" },
    { 2, 0x800u, "replica", "ext4: read-only, the writer does not keep ro_compat feature replica" },
    { 2, 0x1000u, "read-only", "ext4: read-only, the writer does not keep ro_compat feature read-only" },
    { 2, 0x2000u, "project", "ext4: read-only, the writer does not keep ro_compat feature project" },
    { 2, 0x4000u, "shared_blocks", "ext4: read-only, the writer does not keep ro_compat feature shared_blocks" },
    { 2, 0x8000u, "verity", "ext4: read-only, the writer does not keep ro_compat feature verity" },
    { 2, 0x10000u, "orphan_present", "ext4: read-only, the writer does not keep ro_compat feature orphan_present" },
};

const char *vibeos_ext4_feature_name(uint32_t word, uint32_t bit) {
    uint32_t i;

    for (i = 0; i < sizeof(g_ext4_features) / sizeof(g_ext4_features[0]); i++) {
        if (g_ext4_features[i].word == word && g_ext4_features[i].bit == bit) {
            return g_ext4_features[i].name;
        }
    }
    return 0;
}

/* One line per feature in `bits`, by name; a bit nobody has named is said as
 * a number. Returns how many were said. */
uint32_t ext4_features_say(uint32_t word, uint32_t bits) {
    uint32_t b, n = 0, i;

    for (b = 1u; b != 0u; b <<= 1) {
        const char *say = 0;

        if ((bits & b) == 0u) {
            continue;
        }
        for (i = 0; i < sizeof(g_ext4_features) / sizeof(g_ext4_features[0]); i++) {
            if (g_ext4_features[i].word == word && g_ext4_features[i].bit == b) {
                say = g_ext4_features[i].say;
            }
        }
        vibeos_klog(VIBEOS_LOG_WARN, 0x455Cu, word, b,
                    say ? say : "ext4: a feature nobody has named (a0 = word 0 compat 1 incompat 2 ro_compat, a1 = bit)");
        n++;
    }
    return n;
}

static uint64_t g_ext2_hits;
static uint64_t g_ext2_csum_bad;
static uint32_t g_ext2_refused;

uint64_t vibeos_ext2_csum_failures(void) {
    return __atomic_load_n(&g_ext2_csum_bad, __ATOMIC_RELAXED);
}

uint32_t vibeos_ext2_last_refused_features(void) {
    return __atomic_load_n(&g_ext2_refused, __ATOMIC_RELAXED);
}

/* The checksum of every piece of metadata, asked again at each lookup: a
 * directory's block, 4 KiB, was thirty-two thousand steps, a bit each, and
 * finding a name spent its time here (#85's counters: the disk was not even
 * asked). The processor has an instruction for just this polynomial, on the
 * general registers, so the kernel may use it; one without it uses the table. */
static const uint32_t g_crc32c[256] = {
    0x00000000u, 0xf26b8303u, 0xe13b70f7u, 0x1350f3f4u, 0xc79a971fu, 0x35f1141cu, 0x26a1e7e8u, 0xd4ca64ebu,
    0x8ad958cfu, 0x78b2dbccu, 0x6be22838u, 0x9989ab3bu, 0x4d43cfd0u, 0xbf284cd3u, 0xac78bf27u, 0x5e133c24u,
    0x105ec76fu, 0xe235446cu, 0xf165b798u, 0x030e349bu, 0xd7c45070u, 0x25afd373u, 0x36ff2087u, 0xc494a384u,
    0x9a879fa0u, 0x68ec1ca3u, 0x7bbcef57u, 0x89d76c54u, 0x5d1d08bfu, 0xaf768bbcu, 0xbc267848u, 0x4e4dfb4bu,
    0x20bd8edeu, 0xd2d60dddu, 0xc186fe29u, 0x33ed7d2au, 0xe72719c1u, 0x154c9ac2u, 0x061c6936u, 0xf477ea35u,
    0xaa64d611u, 0x580f5512u, 0x4b5fa6e6u, 0xb93425e5u, 0x6dfe410eu, 0x9f95c20du, 0x8cc531f9u, 0x7eaeb2fau,
    0x30e349b1u, 0xc288cab2u, 0xd1d83946u, 0x23b3ba45u, 0xf779deaeu, 0x05125dadu, 0x1642ae59u, 0xe4292d5au,
    0xba3a117eu, 0x4851927du, 0x5b016189u, 0xa96ae28au, 0x7da08661u, 0x8fcb0562u, 0x9c9bf696u, 0x6ef07595u,
    0x417b1dbcu, 0xb3109ebfu, 0xa0406d4bu, 0x522bee48u, 0x86e18aa3u, 0x748a09a0u, 0x67dafa54u, 0x95b17957u,
    0xcba24573u, 0x39c9c670u, 0x2a993584u, 0xd8f2b687u, 0x0c38d26cu, 0xfe53516fu, 0xed03a29bu, 0x1f682198u,
    0x5125dad3u, 0xa34e59d0u, 0xb01eaa24u, 0x42752927u, 0x96bf4dccu, 0x64d4cecfu, 0x77843d3bu, 0x85efbe38u,
    0xdbfc821cu, 0x2997011fu, 0x3ac7f2ebu, 0xc8ac71e8u, 0x1c661503u, 0xee0d9600u, 0xfd5d65f4u, 0x0f36e6f7u,
    0x61c69362u, 0x93ad1061u, 0x80fde395u, 0x72966096u, 0xa65c047du, 0x5437877eu, 0x4767748au, 0xb50cf789u,
    0xeb1fcbadu, 0x197448aeu, 0x0a24bb5au, 0xf84f3859u, 0x2c855cb2u, 0xdeeedfb1u, 0xcdbe2c45u, 0x3fd5af46u,
    0x7198540du, 0x83f3d70eu, 0x90a324fau, 0x62c8a7f9u, 0xb602c312u, 0x44694011u, 0x5739b3e5u, 0xa55230e6u,
    0xfb410cc2u, 0x092a8fc1u, 0x1a7a7c35u, 0xe811ff36u, 0x3cdb9bddu, 0xceb018deu, 0xdde0eb2au, 0x2f8b6829u,
    0x82f63b78u, 0x709db87bu, 0x63cd4b8fu, 0x91a6c88cu, 0x456cac67u, 0xb7072f64u, 0xa457dc90u, 0x563c5f93u,
    0x082f63b7u, 0xfa44e0b4u, 0xe9141340u, 0x1b7f9043u, 0xcfb5f4a8u, 0x3dde77abu, 0x2e8e845fu, 0xdce5075cu,
    0x92a8fc17u, 0x60c37f14u, 0x73938ce0u, 0x81f80fe3u, 0x55326b08u, 0xa759e80bu, 0xb4091bffu, 0x466298fcu,
    0x1871a4d8u, 0xea1a27dbu, 0xf94ad42fu, 0x0b21572cu, 0xdfeb33c7u, 0x2d80b0c4u, 0x3ed04330u, 0xccbbc033u,
    0xa24bb5a6u, 0x502036a5u, 0x4370c551u, 0xb11b4652u, 0x65d122b9u, 0x97baa1bau, 0x84ea524eu, 0x7681d14du,
    0x2892ed69u, 0xdaf96e6au, 0xc9a99d9eu, 0x3bc21e9du, 0xef087a76u, 0x1d63f975u, 0x0e330a81u, 0xfc588982u,
    0xb21572c9u, 0x407ef1cau, 0x532e023eu, 0xa145813du, 0x758fe5d6u, 0x87e466d5u, 0x94b49521u, 0x66df1622u,
    0x38cc2a06u, 0xcaa7a905u, 0xd9f75af1u, 0x2b9cd9f2u, 0xff56bd19u, 0x0d3d3e1au, 0x1e6dcdeeu, 0xec064eedu,
    0xc38d26c4u, 0x31e6a5c7u, 0x22b65633u, 0xd0ddd530u, 0x0417b1dbu, 0xf67c32d8u, 0xe52cc12cu, 0x1747422fu,
    0x49547e0bu, 0xbb3ffd08u, 0xa86f0efcu, 0x5a048dffu, 0x8ecee914u, 0x7ca56a17u, 0x6ff599e3u, 0x9d9e1ae0u,
    0xd3d3e1abu, 0x21b862a8u, 0x32e8915cu, 0xc083125fu, 0x144976b4u, 0xe622f5b7u, 0xf5720643u, 0x07198540u,
    0x590ab964u, 0xab613a67u, 0xb831c993u, 0x4a5a4a90u, 0x9e902e7bu, 0x6cfbad78u, 0x7fab5e8cu, 0x8dc0dd8fu,
    0xe330a81au, 0x115b2b19u, 0x020bd8edu, 0xf0605beeu, 0x24aa3f05u, 0xd6c1bc06u, 0xc5914ff2u, 0x37faccf1u,
    0x69e9f0d5u, 0x9b8273d6u, 0x88d28022u, 0x7ab90321u, 0xae7367cau, 0x5c18e4c9u, 0x4f48173du, 0xbd23943eu,
    0xf36e6f75u, 0x0105ec76u, 0x12551f82u, 0xe03e9c81u, 0x34f4f86au, 0xc69f7b69u, 0xd5cf889du, 0x27a40b9eu,
    0x79b737bau, 0x8bdcb4b9u, 0x988c474du, 0x6ae7c44eu, 0xbe2da0a5u, 0x4c4623a6u, 0x5f16d052u, 0xad7d5351u,
};

uint32_t vibeos_ext2_crc32c_table(uint32_t crc, const void *data, uint32_t len) {
    const uint8_t *p = (const uint8_t *)data;

    while (len-- > 0u) {
        crc = (crc >> 8) ^ g_crc32c[(crc ^ *p++) & 0xFFu];
    }
    return crc;
}

#if defined(__x86_64__)
/* 1 for a processor with SSE4.2, 2 for one without; asked once. */
static uint32_t g_crc32c_way;

static uint32_t crc32c_way(void) {
    uint32_t a = 1u, b, c = 0, d, way;

    __asm__ __volatile__("cpuid" : "+a"(a), "=b"(b), "+c"(c), "=d"(d));
    way = (c & (1u << 20)) ? 1u : 2u;
    __atomic_store_n(&g_crc32c_way, way, __ATOMIC_RELAXED);
    return way;
}

uint32_t vibeos_ext2_crc32c(uint32_t crc, const void *data, uint32_t len) {
    const uint8_t *p = (const uint8_t *)data;
    uint32_t way = __atomic_load_n(&g_crc32c_way, __ATOMIC_RELAXED);
    uint64_t c = crc;

    if ((way != 0u ? way : crc32c_way()) != 1u) {
        return vibeos_ext2_crc32c_table(crc, data, len);
    }
    for (; len >= 8u; len -= 8u, p += 8) {
        __asm__("crc32q %1, %0" : "+r"(c) : "m"(*(const uint8_t(*)[8])p));
    }
    crc = (uint32_t)c;
    for (; len > 0u; len--, p++) {
        __asm__("crc32b %1, %0" : "+r"(crc) : "m"(*p));
    }
    return crc;
}
#else
uint32_t vibeos_ext2_crc32c(uint32_t crc, const void *data, uint32_t len) {
    return vibeos_ext2_crc32c_table(crc, data, len);
}
#endif

uint32_t ext2_le32_crc(uint32_t crc, uint32_t v) {
    uint8_t b[4] = { (uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24) };

    return vibeos_ext2_crc32c(crc, b, 4u);
}

/* Metadata found wrong, by any check: the volume is told, not only the
 * must-be-zero counter (hierarchy F3 step 3). Recorded once per volume with
 * the check that found it, and the next operation that changes the volume
 * writes it down and stops (ext4_w_fault_apply). No I/O here - this is called
 * from reads, under whatever lock the caller holds. */
int ext2_fault_at(vibeos_ext2_t *fs, uint64_t what, const char *func, uint32_t line) {
    vibeos_mbz_hit(VIBEOS_MBZ_EXT2_BAD_METADATA, what);
    if (fs != 0) {
        if (__atomic_fetch_add(&fs->fault_n, 1u, __ATOMIC_RELAXED) == 0u) {
            fs->fault_first = what;
            fs->fault_first_func = func;
            fs->fault_first_line = line;
            vibeos_klog(VIBEOS_LOG_WARN, 0x4558u, what, line, "ext4: metadata found wrong (a1 = line)");
        }
        fs->fault_last = what;
        fs->fault_last_func = func;
        fs->fault_last_line = line;
    }
    return -1;
}

/* A checksum that did not match: counted as one, and a fault like any other.
 * The caller refuses what it covers - a metadata block with a wrong checksum
 * is the moment a corruption is cheapest to stop. */
int ext2_csum_bad_at(vibeos_ext2_t *fs, uint64_t what, const char *func, uint32_t line) {
    __atomic_add_fetch(&g_ext2_csum_bad, 1ull, __ATOMIC_RELAXED);
    return ext2_fault_at(fs, what, func, line);
}

uint64_t vibeos_ext2_cache_hits(void) {
    return __atomic_load_n(&g_ext2_hits, __ATOMIC_RELAXED);
}

/* Copy `n` bytes out of a cache slot if it holds `key`; 1 if it did. A slot
 * being written - its sequence odd, or moved while this copied - is a miss:
 * the caller reads the disk, which is never wrong. No lock, so nothing the
 * architecture has to register for a cache this small. */
static int ext2_cache_get(uint32_t *seq, const uint32_t *slot_key, uint32_t key,
                          const uint8_t *from, uint8_t *out, uint32_t n) {
    uint32_t s1, s2, i;

    if (key == 0u) {
        return 0;
    }
    s1 = __atomic_load_n(seq, __ATOMIC_ACQUIRE);
    if ((s1 & 1u) != 0u || __atomic_load_n(slot_key, __ATOMIC_RELAXED) != key) {
        return 0;
    }
    for (i = 0; i < n; i++) {
        out[i] = __atomic_load_n(&from[i], __ATOMIC_RELAXED);
    }
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    s2 = __atomic_load_n(seq, __ATOMIC_RELAXED);
    if (s1 != s2) {
        return 0;
    }
    __atomic_add_fetch(&g_ext2_hits, 1ull, __ATOMIC_RELAXED);
    return 1;
}

/* Fill a slot, unless another core is filling it: then this one is not
 * cached, which costs a read later and nothing now. */
static void ext2_cache_put(uint32_t *seq, uint32_t *slot_key, uint32_t key, uint8_t *to,
                           const uint8_t *from, uint32_t n) {
    uint32_t s = __atomic_load_n(seq, __ATOMIC_RELAXED), i;

    if ((s & 1u) != 0u ||
        !__atomic_compare_exchange_n(seq, &s, s + 1u, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
        return;
    }
    __atomic_store_n(slot_key, key, __ATOMIC_RELAXED);
    for (i = 0; i < n; i++) {
        __atomic_store_n(&to[i], from[i], __ATOMIC_RELAXED);
    }
    __atomic_store_n(seq, s + 2u, __ATOMIC_RELEASE);
}

static int ext2_mount_once(vibeos_ext2_t *fs, vibeos_blockcache_t *cache, uint64_t part_lba, int *recover);

static int ext2_fits_partition(const vibeos_ext2_t *fs, uint64_t sectors);

int vibeos_ext2_look(vibeos_ext2_t *fs, vibeos_blockcache_t *cache, uint64_t part_lba, uint64_t sectors) {
    int recover = 0;

    if (ext2_mount_once(fs, cache, part_lba, &recover) != 0) {
        return -1;
    }
    /* Before anything is written (H-043): the replay below writes the
     * journal's blocks where its tags say, and is bounded only by the
     * volume's own blocks_count. M-140 asked this after the mount, which was
     * after the replay. */
    if (!ext2_fits_partition(fs, sectors)) {
        fs->mounted = 0;
        return -1;
    }
    fs->sectors = sectors;
    fs->recover_due = recover != 0;
    return 0;
}

int vibeos_ext2_recover_due(vibeos_ext2_t *fs) {
    int recover = 0;

    if (!fs->recover_due) {
        return 0;
    }
    fs->recover_due = 0;
    /* Replayed, the volume is mounted again from its superblock as the
     * journal left it; one that still says RECOVER after that is refused,
     * and so is one that the replay made claim more than its partition. */
    fs->replays++;
    if (ext4_j_recover(fs) != 0 || ext2_mount_once(fs, fs->cache, fs->part_lba, &recover) != 0 || recover ||
        !ext2_fits_partition(fs, fs->sectors)) {
        fs->mounted = 0;
        return -1;
    }
    return 0;
}

int vibeos_ext2_mount_within(vibeos_ext2_t *fs, vibeos_blockcache_t *cache,
                             uint64_t part_lba, uint64_t sectors) {
    return vibeos_ext2_look(fs, cache, part_lba, sectors) != 0 || vibeos_ext2_recover_due(fs) != 0 ? -1 : 0;
}

int vibeos_ext2_mount(vibeos_ext2_t *fs, vibeos_blockcache_t *cache,
                      uint64_t part_lba) {
    return vibeos_ext2_mount_within(fs, cache, part_lba, 0u);
}

static int ext2_mount_once(vibeos_ext2_t *fs, vibeos_blockcache_t *cache, uint64_t part_lba, int *recover) {
    uint8_t sb[VIBEOS_BLOCK_SIZE * 2u];
    uint32_t log_bs;
    uint64_t blocks_count, groups;

    if (!fs || !cache) {
        return -1;
    }
    fs->cache = cache;
    fs->part_lba = part_lba;
    fs->mounted = 0;
    fs->cached_ino = 0;
    fs->cached_ptr_sector = 0;
    fs->ino_seq = 0;
    fs->ptr_seq = 0;
    fs->ext_ino = 0;
    fs->ext_seq = 0;
    fs->list_dir = 0;   /* no listing cursor (#88) */
    fs->csum = 0;
    fs->writable = 0;
    __builtin_memset(&fs->j, 0, sizeof(fs->j));   /* no transaction: every read is of the volume */
    __atomic_store_n(&g_ext2_refused, 0u, __ATOMIC_RELAXED);

    /* The superblock is at byte 1024, whatever the block size, which is why it
     * is read as sectors rather than as a block: the block size is what we are
     * about to learn. */
    if (vibeos_blockcache_read(cache, part_lba + 2u, sb) != 0 ||
        vibeos_blockcache_read(cache, part_lba + 3u, sb + VIBEOS_BLOCK_SIZE) != 0) {
        return -1;
    }
    if (rd16(sb + 56) != VIBEOS_EXT2_MAGIC) {
        return -1;
    }
    log_bs = rd32(sb + 24);
    if (log_bs > 2u) {
        return -1;   /* larger than 4 KiB; see EXT2_MAX_BLOCK */
    }
    fs->block_size = 1024u << log_bs;
    fs->blocks_per_group = rd32(sb + 32);
    fs->inodes_per_group = rd32(sb + 40);
    fs->first_data_block = rd32(sb + 20);
    {
        uint32_t k;

        for (k = 0; k < 4u; k++) {
            fs->hash_seed[k] = rd32(sb + 0xECu + k * 4u);
        }
        fs->hash_unsigned = (rd32(sb + 0x160u) & 0x2u) != 0u;
    }

    /* The feature words exist from revision 1; revision 0 has none. */
    fs->incompat = rd32(sb + 76) >= 1u ? rd32(sb + 0x60) : 0u;
    fs->ro_compat = rd32(sb + 76) >= 1u ? rd32(sb + 0x64) : 0u;
    *recover = (fs->incompat & INCOMPAT_RECOVER) != 0u;
    /* casefold names its encoding: utf8-12.1 (1) is the only one Linux has,
     * and folding by any other table would find the wrong files. */
    fs->casefold = (fs->incompat & INCOMPAT_CASEFOLD) != 0u;
    fs->casefold_strict = 0;
    if (fs->casefold) {
        if (rd16(sb + 0x27Cu) != 1u) {
            return -1;
        }
        fs->casefold_strict = (rd16(sb + 0x27Eu) & 1u) != 0u;
    }
    fs->incompat &= ~INCOMPAT_RECOVER;
    if ((fs->incompat & ~INCOMPAT_KNOWN) != 0u) {
        __atomic_store_n(&g_ext2_refused, fs->incompat & ~INCOMPAT_KNOWN, __ATOMIC_RELAXED);
        (void)ext4_features_say(1u, fs->incompat & ~INCOMPAT_KNOWN);
        return -1;
    }
    /* metadata_csum: the superblock checks itself, and every other checksum
     * is seeded from the uuid - or from a seed stored beside it, so that the
     * uuid can change without rewriting every piece of metadata. */
    if ((fs->ro_compat & RO_COMPAT_METADATA_CSUM) != 0u) {
        if (vibeos_ext2_crc32c(~0u, sb, 0x3FCu) != rd32(sb + 0x3FC)) {
            return ext2_csum_bad(fs, 0);
        }
        fs->csum = 1;
        fs->csum_seed = (fs->incompat & INCOMPAT_CSUM_SEED) != 0u ? rd32(sb + 0x270)
                                                                 : vibeos_ext2_crc32c(~0u, sb + 0x68, 16u);
    }
    /* A 64-bit volume keeps the high half of its length beside the low one,
     * and its group descriptors grow to s_desc_size. */
    blocks_count = rd32(sb + 4);
    fs->desc_size = 32u;
    if ((fs->incompat & INCOMPAT_64BIT) != 0u) {
        blocks_count |= (uint64_t)rd32(sb + 0x150) << 32;
        fs->desc_size = rd16(sb + 0xFE);
        if (fs->desc_size < 64u || fs->desc_size > 1024u || (fs->desc_size & (fs->desc_size - 1u)) != 0u) {
            return -1;
        }
    }
    fs->blocks_count = blocks_count;

    /* s_inode_size only exists from revision 1; revision 0 always used 128. */
    fs->inode_size = (rd32(sb + 76) >= 1u) ? rd16(sb + 88) : 128u;
    if (fs->inode_size < 128u || fs->inode_size > EXT2_MAX_INODE_SIZE ||
        (fs->inode_size & (fs->inode_size - 1u)) != 0u) {
        return -1;
    }
    if (fs->blocks_per_group == 0u || fs->inodes_per_group == 0u) {
        return -1;
    }
    /* A group's bitmaps are one block each, so a group cannot have more
     * blocks or inodes than a block has bits - Linux's "blocks per group too
     * big". The writer sizes its bitmap scratch by the block and the
     * checksums and the padding of a fresh bitmap by these counts, so a
     * superblock claiming more had it read and write past that block
     * (issue #202). block_size is at most 4 KiB by the check on its log
     * above, so the product has room in 32 bits. */
    if (fs->blocks_per_group > fs->block_size * 8u || fs->inodes_per_group > fs->block_size * 8u) {
        return -1;
    }
    /* Checked before the subtraction, not after it.
     *
     * These are unsigned, so a superblock claiming a first data block past the
     * end of the volume does not produce a negative group count - it produces
     * an enormous one, and every later bound derived from it is then a bound
     * against a number that came out of a wrap. A corrupt or hostile image is
     * the only way to reach this, which is exactly the case a mount has to
     * survive: the block cache refuses the reads further down, so nothing has
     * gone wrong yet, but a refusal at the far end of a wrapped calculation is
     * a refusal that says the wrong thing about why.
     *
     * s_first_data_block is 1 on a 1 KiB filesystem and 0 on every larger one,
     * so it is always inside the volume on anything well-formed. */
    if (blocks_count == 0u || fs->first_data_block >= blocks_count) {
        return -1;
    }
    groups = (blocks_count - fs->first_data_block + fs->blocks_per_group - 1u) / fs->blocks_per_group;
    if (groups == 0u || groups > 0xFFFFFFFFull) {
        return -1;
    }
    fs->group_count = (uint32_t)groups;
    /* The group descriptors live in the block after the superblock, which is
     * block 1 for a 1 KiB filesystem and block 1 as well for larger ones -
     * because the superblock still starts at byte 1024, inside block 0. */
    fs->group_desc_block = (fs->block_size == 1024u) ? 2u : 1u;
    fs->mounted = 1;
    return 0;
}

/* `n` bytes at byte `off` inside a block, read through the sectors that hold
 * them and no more. A descriptor or an inode is a few dozen bytes, and the
 * kernel stack is four pages: the whole block on the stack for each of them
 * was a quarter of it, under every lookup the writer makes. */
int ext2_read_part(vibeos_ext2_t *fs, uint64_t block, uint32_t off, uint8_t *out, uint32_t n) {
    uint8_t sector[VIBEOS_BLOCK_SIZE];
    uint32_t sectors = fs->block_size / VIBEOS_BLOCK_SIZE, done = 0;

    if (fs->block_size == 0u || sectors == 0u || block >= fs->blocks_count || off >= fs->block_size ||
        n > fs->block_size - off) {
        (void)ext2_fault(fs, block);
        return -1;
    }
    if (off == 0u && n == fs->block_size) {
        /* A whole block, which is every block of a file read from its start:
         * straight into the caller's buffer in one cache call. Sector by
         * sector through a buffer here was a cache call and two copies per
         * 512 bytes, and mapping glibc's 2 MiB libc took a second and a half
         * under TCG. */
        return ext2_block_read(fs, block, out);
    }
    while (done < n) {
        uint32_t at = off + done, in = at % VIBEOS_BLOCK_SIZE, take = VIBEOS_BLOCK_SIZE - in, i;

        if (ext2_sec_read(fs, fs->part_lba + block * sectors + at / VIBEOS_BLOCK_SIZE, sector) != 0) {
            return -1;
        }
        if (take > n - done) {
            take = n - done;
        }
        for (i = 0; i < take; i++) {
            out[done + i] = sector[in + i];
        }
        done += take;
    }
    return 0;
}

/* Where group `group`'s inode table starts. A descriptor is 32 bytes, or
 * s_desc_size with 64bit, which also keeps the high half of each block number
 * at +0x20 past the low one; with metadata_csum it checks itself. */
int ext2_inode_table(vibeos_ext2_t *fs, uint32_t group, uint64_t *out) {
    uint8_t d[1024];
    uint64_t at = (uint64_t)group * fs->desc_size;

    /* The mount makes it 32 or a power of two from 64; said here as well, so
     * that no path reads a descriptor of which nothing was copied. */
    if (fs->desc_size < 32u || fs->desc_size > sizeof(d) ||
        ext2_read_part(fs, fs->group_desc_block + at / fs->block_size, (uint32_t)(at % fs->block_size), d,
                       fs->desc_size) != 0) {
        return -1;
    }
    if (fs->csum) {
        static const uint8_t zero[2] = { 0, 0 };
        uint32_t c = ext2_le32_crc(fs->csum_seed, group);

        c = vibeos_ext2_crc32c(c, d, 0x1Eu);
        c = vibeos_ext2_crc32c(c, zero, 2u);
        c = vibeos_ext2_crc32c(c, d + 0x20u, fs->desc_size - 0x20u);
        if ((c & 0xFFFFu) != rd16(d + 0x1Eu)) {
            return ext2_csum_bad(fs, group);
        }
    }
    *out = rd32(d + 8u);
    if (fs->desc_size >= 64u) {
        *out |= (uint64_t)rd32(d + 0x28u) << 32;
    }
    return 0;
}

/* metadata_csum's per-inode seed: the volume's seed, then the inode's number
 * and generation, so that a block moved to another file no longer checks. */
uint32_t ext2_inode_seed(const vibeos_ext2_t *fs, uint32_t ino, const uint8_t *inode) {
    return ext2_le32_crc(ext2_le32_crc(fs->csum_seed, ino), rd32(inode + 100u));
}

/* An inode's checksum: crc32c over the whole inode with its two checksum
 * halves read as zero - the low half at 0x7C, the high one at 0x82 when the
 * inode's extra size reaches it. */
int ext2_inode_csum_ok(const vibeos_ext2_t *fs, uint32_t ino, const uint8_t *inode) {
    static const uint8_t zero[2] = { 0, 0 };
    uint32_t c = ext2_inode_seed(fs, ino, inode), want = rd16(inode + 0x7Cu);
    int hi = 0;

    c = vibeos_ext2_crc32c(c, inode, 0x7Cu);
    c = vibeos_ext2_crc32c(c, zero, 2u);
    c = vibeos_ext2_crc32c(c, inode + 0x7Eu, 2u);
    if (fs->inode_size > 128u) {
        hi = rd16(inode + 0x80u) >= 4u;   /* i_extra_isize covers i_checksum_hi */
        c = vibeos_ext2_crc32c(c, inode + 0x80u, 2u);
        if (hi) {
            c = vibeos_ext2_crc32c(c, zero, 2u);
            want |= (uint32_t)rd16(inode + 0x82u) << 16;
        }
        c = vibeos_ext2_crc32c(c, inode + (hi ? 0x84u : 0x82u), fs->inode_size - (hi ? 0x84u : 0x82u));
    }
    return hi ? c == want : (c & 0xFFFFu) == want;
}

/* Fill `out` with one whole inode, inode_size bytes. */
int ext2_read_inode(vibeos_ext2_t *fs, uint32_t ino, uint8_t *out) {
    uint8_t raw[EXT2_MAX_INODE_SIZE];
    uint32_t group, index, offset, per_block, i;
    uint64_t table_block;

    if (ino == 0u || ino == EXT2_DIR_ERROR) {
        return -1;   /* inode zero does not exist; it means "no entry" - nor the search's error */
    }
    /* The whole buffer, a constant: the bytes past a 128-byte inode are zeros
     * the read below writes, so a hit returns exactly what a miss would. */
    if (ext2_cache_get(&fs->ino_seq, &fs->cached_ino, ino, fs->cached_inode, out, EXT2_MAX_INODE_SIZE)) {
        return 0;
    }
    group = (ino - 1u) / fs->inodes_per_group;
    index = (ino - 1u) % fs->inodes_per_group;
    if (group >= fs->group_count || ext2_inode_table(fs, group, &table_block) != 0) {
        return -1;
    }
    per_block = fs->block_size / fs->inode_size;
    if (per_block == 0u) {
        return -1;
    }
    offset = (index % per_block) * fs->inode_size;
    if (ext2_read_part(fs, table_block + index / per_block, offset, raw, fs->inode_size) != 0) {
        return -1;
    }
    for (i = 0; i < EXT2_MAX_INODE_SIZE; i++) {
        out[i] = i < fs->inode_size ? raw[i] : 0u;
    }
    if (fs->csum && !ext2_inode_csum_ok(fs, ino, out)) {
        /* Refused, and counted. M-174's diagnostics stood here - a second
         * read, the device read past the cache's lock, the journal's copy -
         * and went with the fix (M-234): three reads and four lines per bad
         * inode, from anyone who could hand the machine a damaged volume. The
         * volume's first fault is still logged, with where it was found. */
        return ext2_csum_bad(fs, ino);
    }
    ext2_cache_put(&fs->ino_seq, &fs->cached_ino, ino, fs->cached_inode, out, EXT2_MAX_INODE_SIZE);
    return 0;
}

/* The last level of pointers a block number is mapped through: the block of
 * pointers that consecutive data blocks share, kept between calls. */
/* Only the sector the pointer is in is read, and only the pointer copied out of
 * the cache: a whole block of them went through a buffer on the stack, 4 KiB of
 * the sixteen there are, for each block of a file (M-178). */
static int ext2_read_ptr(vibeos_ext2_t *fs, uint32_t block, uint32_t index, int last, uint32_t *out) {
    uint8_t s[VIBEOS_BLOCK_SIZE], one[4];
    uint32_t sector = index * 4u / VIBEOS_BLOCK_SIZE, at = index * 4u % VIBEOS_BLOCK_SIZE;
    uint64_t wide = (uint64_t)block * (fs->block_size / VIBEOS_BLOCK_SIZE) + sector;
    uint32_t key = last && wide <= 0xFFFFFFFFull ? (uint32_t)wide : 0u;   /* 0: not kept */

    if (ext2_cache_get(&fs->ptr_seq, &fs->cached_ptr_sector, key, fs->cached_ptrs + at, one, 4u)) {
        *out = rd32(one);
        return 0;
    }
    if (ext2_read_part(fs, block, sector * VIBEOS_BLOCK_SIZE, s, sizeof(s)) != 0) {
        return -1;
    }
    if (key != 0u) {
        ext2_cache_put(&fs->ptr_seq, &fs->cached_ptr_sector, key, fs->cached_ptrs, s, sizeof(s));
    }
    *out = rd32(s + at);
    return 0;
}

/* Which filesystem block holds a file's block number `n`.
 *
 * Twelve direct entries, then one, two and three levels of indirection. The
 * boundaries are where this goes wrong, so they are computed rather than
 * unrolled: an off-by-one here returns a real block from the wrong offset, and
 * the file reads back plausible and wrong. */
static int ext2_map_indirect(vibeos_ext2_t *fs, const uint8_t *inode, uint32_t n, uint32_t *out);

/* An extent tree's node: a 12-byte header, then `entries` 12-byte entries -
 * index entries above the leaves, extents in them. `room` is the bytes the node
 * occupies, which bounds `max` before anything is read through it. */
static int extent_header_ok(const uint8_t *node, uint32_t room, uint32_t *entries, uint32_t *depth) {
    uint32_t max = rd16(node + 4u);

    *entries = rd16(node + 2u);
    *depth = rd16(node + 6u);
    if (rd16(node) != EXTENT_MAGIC || max == 0u || 12u + max * 12u > room || *entries > max ||
        *depth > EXTENT_MAX_DEPTH) {
        vibeos_mbz_hit(VIBEOS_MBZ_EXT2_BAD_METADATA, rd16(node));   /* no volume here: the caller refuses it */
        return -1;
    }
    return 0;
}

/* Which block holds a file's block `n`, through its extent tree. The root is the
 * inode's sixty bytes of i_block; each level down is a block with its own
 * checksum in a tail after its entries, seeded by the inode that owns it. A
 * block nobody wrote - past every extent, or in an extent marked
 * uninitialised - reads as a hole: 0.
 *
 * A level below the root is read a piece at a time - its header, the entries
 * one by one, its checksum a sector at a time - and never whole onto the
 * stack. It used to be a 4 KiB buffer in this frame, under a directory scan's
 * own 4 KiB, under exec: once ext4 was the root, a Debug build's NT process
 * creation ran into the guard page below its kernel stack here (E4-014). */
static int extent_entry(vibeos_ext2_t *fs, const uint8_t *root, uint64_t blk, uint32_t i, uint8_t e[12]) {
    uint32_t k;

    if (blk == 0u) {
        for (k = 0; k < 12u; k++) {
            e[k] = root[12u + i * 12u + k];
        }
        return 0;
    }
    return ext2_read_part(fs, blk, 12u + i * 12u, e, 12u);
}

static int extent_block_csum_ok(vibeos_ext2_t *fs, uint32_t ino, const uint8_t *inode, uint64_t blk,
                                uint32_t at) {
    uint8_t piece[VIBEOS_BLOCK_SIZE], tail[4];
    uint32_t crc = ext2_inode_seed(fs, ino, inode), off = 0;

    while (off < at) {
        uint32_t take = at - off < VIBEOS_BLOCK_SIZE ? at - off : VIBEOS_BLOCK_SIZE;

        if (ext2_read_part(fs, blk, off, piece, take) != 0) {
            return 0;
        }
        crc = vibeos_ext2_crc32c(crc, piece, take);
        off += take;
    }
    return ext2_read_part(fs, blk, at, tail, 4u) == 0 && crc == rd32(tail);
}

/* From the extent the last block was in; 0 when it is not in that one. */
static int extent_kept(vibeos_ext2_t *fs, uint32_t ino, const uint8_t *root, uint32_t n, uint64_t *out) {
    __typeof__(fs->cached_ext) x;

    if (!ext2_cache_get(&fs->ext_seq, &fs->ext_ino, ino, (const uint8_t *)&fs->cached_ext, (uint8_t *)&x,
                        sizeof(x)) ||
        x.gen != fs->meta_gen || n < x.first || n - x.first >= x.len ||
        __builtin_memcmp(x.root, root, sizeof(x.root)) != 0) {
        return 0;
    }
    *out = x.start + (n - x.first);
    return 1;
}

static void extent_keep(vibeos_ext2_t *fs, uint32_t ino, const uint8_t *root, uint32_t first, uint32_t len,
                        uint64_t start) {
    __typeof__(fs->cached_ext) x;

    __builtin_memset(&x, 0, sizeof(x));
    x.start = start;
    x.gen = fs->meta_gen;
    x.first = first;
    x.len = len;
    __builtin_memcpy(x.root, root, sizeof(x.root));
    ext2_cache_put(&fs->ext_seq, &fs->ext_ino, ino, (uint8_t *)&fs->cached_ext, (const uint8_t *)&x, sizeof(x));
}

static int ext2_map_extent(vibeos_ext2_t *fs, uint32_t ino, const uint8_t *inode, uint32_t n,
                           uint64_t *out) {
    uint8_t hdr[12], e[12];
    const uint8_t *root = inode + 40u;
    uint64_t blk = 0;   /* the node being walked: 0 is the root in the inode */
    uint32_t entries, depth, level, i;

    if (extent_header_ok(root, 60u, &entries, &depth) != 0) {
        return -1;
    }
    if (depth > 0u && extent_kept(fs, ino, root, n, out)) {
        return 0;
    }
    for (level = 0; depth > 0u; level++) {
        uint64_t child;
        uint32_t want_depth = depth - 1u;

        if (entries == 0u || level >= EXTENT_MAX_DEPTH) {
            *out = 0;
            return 0;
        }
        /* The last index whose first block is at or below n. */
        if (extent_entry(fs, root, blk, 0u, e) != 0) {
            return -1;
        }
        child = rd32(e + 4u) | ((uint64_t)rd16(e + 8u) << 32);
        {
            uint32_t prev = rd32(e);

            for (i = 1; i < entries; i++) {
                if (extent_entry(fs, root, blk, i, e) != 0) {
                    return -1;
                }
                /* In order, each after the last, as Linux checks them
                 * (ext4_valid_extent_entries): a search over an index out of
                 * order finds the wrong child (M-144). */
                if (rd32(e) <= prev) {
                    (void)ext2_fault(fs, ino);
                    return -1;
                }
                prev = rd32(e);
                if (rd32(e) > n) {
                    break;
                }
                child = rd32(e + 4u) | ((uint64_t)rd16(e + 8u) << 32);
            }
        }
        if (child == 0u || child >= fs->blocks_count || ext2_read_part(fs, child, 0u, hdr, 12u) != 0) {
            return -1;
        }
        blk = child;
        if (extent_header_ok(hdr, fs->block_size, &entries, &depth) != 0 || depth != want_depth) {
            return -1;   /* a child that is not one level below its parent: a loop, or garbage */
        }
        if (fs->csum) {
            uint32_t at = 12u + rd16(hdr + 4u) * 12u;

            if (at + 4u > fs->block_size || !extent_block_csum_ok(fs, ino, inode, child, at)) {
                return ext2_csum_bad(fs, child);
            }
        }
    }
    {
        uint64_t prev_end = 0;

    for (i = 0; i < entries; i++) {
        uint32_t first, len;

        if (extent_entry(fs, root, blk, i, e) != 0) {
            return -1;
        }
        first = rd32(e);
        len = rd16(e + 4u);
        /* A leaf in order and without overlap (M-144): two extents claiming
         * the same file block answered whichever came first. */
        if ((uint64_t)first < prev_end) {
            (void)ext2_fault(fs, ino);
            return -1;
        }
        prev_end = (uint64_t)first + (len > 32768u ? len - 32768u : len);
        if (len > 32768u) {
            len -= 32768u;   /* uninitialised: allocated, and reads as zeros */
            if (n >= first && n - first < len) {
                *out = 0;
                return 0;
            }
            continue;
        }
        if (n >= first && n - first < len) {
            const uint64_t start = ((uint64_t)rd16(e + 6u) << 32) | rd32(e + 8u);

            *out = start + (n - first);
            if (blk != 0u) {
                extent_keep(fs, ino, root, first, len, start);
            }
            return 0;
        }
    }
    }
    *out = 0;
    return 0;
}

/* Which filesystem block holds a file's block `n`: through the extent tree on
 * an inode that has one, through ext2's pointers otherwise. */
int ext2_map_block(vibeos_ext2_t *fs, uint32_t ino, const uint8_t *inode, uint32_t n,
                          uint64_t *out) {
    uint32_t b = 0;

    if ((rd32(inode + 32u) & INODE_FLAG_EXTENTS) != 0u) {
        if ((fs->incompat & INCOMPAT_EXTENTS) == 0u) {
            (void)ext2_fault(fs, ino);
            return -1;   /* an extent inode on a volume that says it has none */
        }
        return ext2_map_extent(fs, ino, inode, n, out);
    }
    if (ext2_map_indirect(fs, inode, n, &b) != 0) {
        return -1;
    }
    *out = b;
    return 0;
}

static int ext2_map_indirect(vibeos_ext2_t *fs, const uint8_t *inode, uint32_t n,
                             uint32_t *out) {
    uint32_t per = fs->block_size / 4u;

    if (n < 12u) {
        *out = rd32(inode + 40u + n * 4u);
        return 0;
    }
    n -= 12u;
    if (n < per) {
        uint32_t ind = rd32(inode + 40u + 12u * 4u);

        return ind == 0u ? -1 : ext2_read_ptr(fs, ind, n, 1, out);
    }
    n -= per;
    if (n < per * per) {
        uint32_t dind = rd32(inode + 40u + 13u * 4u);
        uint32_t mid;
        if (dind == 0u || ext2_read_ptr(fs, dind, n / per, 0, &mid) != 0 || mid == 0u) {
            return -1;
        }
        return ext2_read_ptr(fs, mid, n % per, 1, out);
    }
    n -= per * per;
    /* The triple-indirect tree holds per^3 blocks and no more. Without this
     * an index past it read the pointer block's neighbours on the stack -
     * 256 KB past it with 1 KiB blocks, through the guard page - and used
     * what it found as a block number (review v9, point 1). */
    if ((uint64_t)n >= (uint64_t)per * per * per) {
        return -1;
    }
    {
        uint32_t tind = rd32(inode + 40u + 14u * 4u);
        uint32_t a, b;
        if (tind == 0u || ext2_read_ptr(fs, tind, n / (per * per), 0, &a) != 0 || a == 0u ||
            ext2_read_ptr(fs, a, (n / per) % per, 0, &b) != 0 || b == 0u) {
            return -1;
        }
        return ext2_read_ptr(fs, b, n % per, 1, out);
    }
}

uint64_t ext2_inode_size(const uint8_t *inode) {
    /* The high half of a regular file's size lives in what was a directory ACL
     * field. Ignoring it silently truncates every file over 4 GiB to its low
     * 32 bits, which reads as a shorter file rather than as an error. */
    uint64_t low = rd32(inode + 4);
    uint64_t high = rd32(inode + 108);
    return low | (high << 32);
}

int ext2_inode_is_dir(const uint8_t *inode) {
    return (rd16(inode) & 0xF000u) == 0x4000u;
}

/* A symbolic link short enough to live in the inode's sixty bytes of i_block,
 * which hold its target and not block numbers (E4-001): Linux's own test, no
 * blocks of its own - an attribute block excepted - rather than a guess from
 * the length, because a long link written by ext4 has the extents flag and an
 * ext2 one has pointers, and either may be short. Read through
 * ext2_map_block, the target's first four bytes were a block number. */
int ext2_inode_is_fast_symlink(const vibeos_ext2_t *fs, const uint8_t *inode) {
    uint64_t blocks = rd32(inode + 0x1Cu);
    uint32_t acl = rd32(inode + 0x68u);

    if ((rd16(inode) & 0xF000u) != 0xA000u || ext2_inode_size(inode) >= 60u) {
        return 0;
    }
    if (acl != 0u) {
        blocks = blocks >= fs->block_size / VIBEOS_BLOCK_SIZE ? blocks - fs->block_size / VIBEOS_BLOCK_SIZE : 1u;
    }
    return blocks == 0u && (rd32(inode + 0x20u) & INODE_FLAG_EXTENTS) == 0u;
}

/* Blocks a directory of `size` bytes spans, without the overflow. The classic
 * (size + bs - 1) / bs wraps to 0 for a size near UINT64_MAX and the whole
 * directory then scans as empty (M-022); and a directory cannot own more blocks
 * than the filesystem has, so a corrupt size also stops bounding a long scan. */
uint32_t ext2_dir_nblocks(const vibeos_ext2_t *fs, uint64_t size) {
    uint64_t n = size / fs->block_size + ((size % fs->block_size) != 0u ? 1u : 0u);
    if (n > fs->blocks_count) {
        n = fs->blocks_count;
    }
    /* blocks_count is 64-bit with ext4: a count of 2^32 cast to 32 bits was
     * 0, a directory that scanned as empty (M-022 again, review v9 point 3).
     * The largest the scan can say is the largest it can count. */
    if (n > 0xFFFFFFFFull) {
        n = 0xFFFFFFFFull;
    }
    return (uint32_t)n;
}

/* The blocks to scan of directory `inode`: what its size spans, and no more
 * than it has been given (i_blocks, sectors of 512 bytes, or blocks with
 * HUGE_FILE). A corrupt size past the blocks a directory owns describes only
 * holes, and walking them cost a block lookup each - up to the volume's own
 * block count, which with ext4 is 2^32 turns in ring 0 (M-141, M-098's
 * class). A directory kept in its inode (inline data) has no blocks and is not
 * bounded by them. */
uint32_t ext2_dir_blocks(const vibeos_ext2_t *fs, const uint8_t *inode) {
    uint32_t n = ext2_dir_nblocks(fs, ext2_inode_size(inode));
    uint32_t flags = rd32(inode + 0x20u);
    uint64_t sectors = rd32(inode + 0x1Cu) | ((uint64_t)rd16(inode + 0x74u) << 32);
    uint64_t owned;

    if (flags & 0x10000000u) {   /* EXT4_INLINE_DATA_FL */
        return n;
    }
    owned = (flags & 0x40000u)   /* EXT4_HUGE_FILE_FL: counted in blocks */
                ? sectors
                : (sectors * VIBEOS_BLOCK_SIZE + fs->block_size - 1u) / fs->block_size;
    if (owned == 0u) {
        owned = 1u;   /* a directory always has its first block; a fixture may not count it */
    }
    return owned < (uint64_t)n ? (uint32_t)owned : n;
}

/* One block of directory `ino`, read and, with metadata_csum, checked. A leaf
 * block ends in a twelve-byte entry that names no inode (file type 0xDE) and
 * holds crc32c of everything before it; that entry is skipped by the scan like
 * any other with inode 0. An htree node keeps its checksum elsewhere and has no
 * such tail: it is read as the empty block it looks like to a linear scan,
 * which is what htree was designed to be, and not checked here. */
int ext2_dir_block(vibeos_ext2_t *fs, uint32_t ino, const uint8_t *dir, uint64_t phys,
                          uint8_t *block) {
    const uint8_t *t;

    if (ext2_read_block(fs, phys, block) != 0) {
        return -1;
    }
    if (!fs->csum) {
        return 0;
    }
    t = block + fs->block_size - 12u;
    if (!(rd32(t) == 0u && rd16(t + 4u) == 12u && t[6] == 0u && t[7] == 0xDEu)) {
        /* No tail. An htree node has none - but only an indexed directory
         * has htree nodes: in any other a leaf whose last entry covers the
         * tail's place is a block whose checksum was never asked (M-144). */
        return (rd32(dir + 0x20u) & 0x1000u) ? 0 : ext2_csum_bad(fs, phys);
    }
    if (vibeos_ext2_crc32c(ext2_inode_seed(fs, ino, dir), block, fs->block_size - 12u) != rd32(t + 8u)) {
        return ext2_csum_bad(fs, phys);
    }
    return 0;
}

/* A directory block read a piece at a time, never whole (E4-014): the
 * entries' headers and the names asked for, through the block cache, and the
 * leaf checksum streamed a sector at a time. Directory scans used to hold a
 * 4 KiB block in their frame - two of them nested, from list through resolve -
 * and once C:\Windows was mapped onto ext4 every DLL an NT program loaded
 * listed a directory that way and a Clang Release kernel ran into the guard
 * page below its stack (CI, 2026-11-10). */
static int dir_block_ok(vibeos_ext2_t *fs, uint32_t ino, const uint8_t *dir, uint64_t phys) {
    uint8_t tail[12], piece[VIBEOS_BLOCK_SIZE];
    uint32_t crc, off = 0, end;

    if (!fs->csum) {
        return 0;
    }
    if (ext2_read_part(fs, phys, fs->block_size - 12u, tail, 12u) != 0) {
        return -1;
    }
    if (!(rd32(tail) == 0u && rd16(tail + 4u) == 12u && tail[6] == 0u && tail[7] == 0xDEu)) {
        /* An htree node, whose checksum is elsewhere (ext2_dir_block) - in an
         * indexed directory. In any other, a leaf with no tail (M-144). */
        return (rd32(dir + 0x20u) & 0x1000u) ? 0 : ext2_csum_bad(fs, phys);
    }
    crc = ext2_inode_seed(fs, ino, dir);
    end = fs->block_size - 12u;
    while (off < end) {
        uint32_t take = end - off < VIBEOS_BLOCK_SIZE ? end - off : VIBEOS_BLOCK_SIZE;

        if (ext2_read_part(fs, phys, off, piece, take) != 0) {
            return -1;
        }
        crc = vibeos_ext2_crc32c(crc, piece, take);
        off += take;
    }
    return crc == rd32(tail + 8u) ? 0 : ext2_csum_bad(fs, phys);
}

/* The sector of a directory block a scan is in. Every entry's header and every
 * name was a call into the block cache and a copy of the whole sector, forty
 * times over for the same one (M-346). */
typedef struct {
    uint64_t lba;                 /* ~0: none yet */
    uint8_t b[VIBEOS_BLOCK_SIZE];
} dir_sector_t;

static int dir_read(vibeos_ext2_t *fs, dir_sector_t *s, uint64_t phys, uint32_t off, uint8_t *out, uint32_t n) {
    if (fs->block_size == 0u || phys >= fs->blocks_count || off >= fs->block_size || n > fs->block_size - off) {
        (void)ext2_fault(fs, phys);
        return -1;
    }
    /* A sector's worth at a time: which sector was worked out for every byte. */
    while (n > 0u) {
        uint64_t lba = fs->part_lba + phys * (fs->block_size / VIBEOS_BLOCK_SIZE) + off / VIBEOS_BLOCK_SIZE;
        uint32_t in = off % VIBEOS_BLOCK_SIZE, take = VIBEOS_BLOCK_SIZE - in, i;

        if (s->lba != lba) {
            s->lba = ~0ull;
            if (ext2_sec_read(fs, lba, s->b) != 0) {
                return -1;
            }
            s->lba = lba;
        }
        take = take < n ? take : n;
        for (i = 0; i < take; i++) {
            out[i] = s->b[in + i];
        }
        out += take;
        off += take;
        n -= take;
    }
    return 0;
}

/* The entry at `off`: its inode, record length and name length, judged as a
 * scan must judge them. 1 for an entry, 0 for the end of the block (a corrupt
 * record ends it, counted), -1 for a read that failed. */
static int dir_entry_at(vibeos_ext2_t *fs, dir_sector_t *s, uint64_t phys, uint32_t off, uint32_t *ino,
                        uint32_t *reclen, uint32_t *nlen) {
    uint8_t h[8];

    if (off + 8u > fs->block_size) {
        return 0;
    }
    if (dir_read(fs, s, phys, off, h, 8u) != 0) {
        return -1;
    }
    *ino = rd32(h);
    *reclen = rd16(h + 4u);
    *nlen = h[6];
    /* A zero or unaligned record length would loop forever or walk out of the
     * block; a corrupt directory must end the scan, not hang the kernel.
     * Removing this guard does not make a test fail, it makes the test suite
     * hang - which is the whole reason it lives here rather than being left to
     * the caller. */
    if (*reclen < 8u || (*reclen & 3u) != 0u || off + *reclen > fs->block_size) {
        (void)ext2_fault(fs, *reclen);
        return 0;
    }
    /* Bounded by the record, as readdir is (M-049): a name longer than its
     * record would run into the next records. */
    if (*nlen > *reclen - 8u) {
        (void)ext2_fault(fs, *nlen);
        return 0;
    }
    return 1;
}

/* Find `name` in directory `dir_ino`. Returns the inode number, or 0. */
static int dx_find(vibeos_ext2_t *fs, uint32_t dir_ino, const uint8_t *dir, const char *name, uint32_t len,
                   uint32_t *out);
static uint64_t g_dx_lookups;   /* lookups the index answered: the exerciser asks */

uint64_t vibeos_ext2_dx_lookups(void) {
    return g_dx_lookups;
}

int ext2_name_match(const vibeos_ext2_t *fs, const uint8_t *dir, const uint8_t *stored, uint32_t slen,
                    const char *name, uint32_t nlen) {
    uint32_t i;

    if (fs->casefold && (rd32(dir + 0x20u) & INODE_FLAG_CASEFOLD) != 0u) {
        return vibeos_utf8_fold_eq((const char *)stored, slen, name, nlen);
    }
    if (slen != nlen) {
        return 0;
    }
    for (i = 0; i < nlen && stored[i] == (uint8_t)name[i]; i++) {
    }
    return i == nlen;
}

uint32_t ext2_dir_find(vibeos_ext2_t *fs, uint32_t dir_ino, const uint8_t *dir,
                              const char *name, uint32_t name_len) {
    dir_sector_t sec = {.lba = ~0ull};
    uint8_t got[255];
    uint32_t nblocks = ext2_dir_blocks(fs, dir);
    uint32_t bi, found;

    if (name_len == 0u || name_len > sizeof(got)) {
        return 0;
    }
    /* The index first: a few blocks instead of all of them (E4-005). */
    if (dx_find(fs, dir_ino, dir, name, name_len, &found)) {
        g_dx_lookups++;
        return found;
    }
    for (bi = 0; bi < nblocks; bi++) {
        uint64_t phys = 0;
        uint32_t off = 0, ino, reclen, nlen;
        int r;

        /* A hole is a block with nothing in it; a block that cannot be mapped
         * or read is not "no such name" (M-144). */
        if (ext2_map_block(fs, dir_ino, dir, bi, &phys) != 0) {
            return EXT2_DIR_ERROR;
        }
        if (phys == 0u) {
            continue;
        }
        if (dir_block_ok(fs, dir_ino, dir, phys) != 0) {
            return EXT2_DIR_ERROR;
        }
        while ((r = dir_entry_at(fs, &sec, phys, off, &ino, &reclen, &nlen)) == 1) {
            if (ino != 0u && (nlen == name_len || fs->casefold) && nlen <= sizeof(got)) {
                if (dir_read(fs, &sec, phys, off + 8u, got, nlen) != 0) {
                    return EXT2_DIR_ERROR;
                }
                if (ext2_name_match(fs, dir, got, nlen, name, name_len)) {
                    return ino;
                }
            }
            off += reclen;
        }
        if (r < 0) {
            return EXT2_DIR_ERROR;
        }
    }
    return 0;
}

/* ---- htree: a directory's index (E4-005) -----------------------------------
 * A directory with INODE_FLAG_INDEX carries a hashed index in its first block,
 * and a lookup reads the few blocks the name's hash leads to rather than every
 * block. The hashes are Linux's (fs/ext4/hash.c): legacy, half-MD4 and TEA,
 * each with names read as signed or unsigned chars as the superblock says.
 * Whatever the index looks like, a lookup that cannot use it falls back to the
 * linear scan below, which is always right: the leaves are ordinary blocks with
 * their own checksums. */
#define DX_LEGACY 0u
#define DX_HALF_MD4 1u
#define DX_TEA 2u

static uint32_t dx_legacy(const char *name, uint32_t len, int unsig) {
    uint32_t h0 = 0x12a3fe2du, h1 = 0x37abe8f9u, i;

    for (i = 0; i < len; i++) {
        int32_t c = unsig ? (int32_t)(uint8_t)name[i] : (int32_t)(int8_t)name[i];
        uint32_t h = h1 + (h0 ^ (uint32_t)(c * 7152373));

        if ((h & 0x80000000u) != 0u) {
            h -= 0x7fffffffu;
        }
        h1 = h0;
        h0 = h;
    }
    return h0 << 1;
}

/* str2hashbuf: the name packed into `num` words, padded with its length. */
/* `num` is signed, as Linux's is: its last decrement goes below zero, and an
 * unsigned one wrapped there and filled memory past the buffer. */
static void dx_pack(const char *msg, uint32_t len, uint32_t *buf, int num, int unsig) {
    uint32_t pad, val, i;

    pad = len | (len << 8);
    pad |= pad << 16;
    val = pad;
    if (len > (uint32_t)num * 4u) {
        len = (uint32_t)num * 4u;
    }
    for (i = 0; i < len; i++) {
        int32_t c = unsig ? (int32_t)(uint8_t)msg[i] : (int32_t)(int8_t)msg[i];

        val = (uint32_t)c + (val << 8);
        if ((i % 4u) == 3u) {
            *buf++ = val;
            val = pad;
            num--;
        }
    }
    if (num-- > 0) {
        *buf++ = val;
    }
    while (num-- > 0) {
        *buf++ = pad;
    }
}

#define DX_ROTL(x, n) (((x) << (n)) | ((x) >> (32u - (n))))
#define DX_F(x, y, z) ((z) ^ ((x) & ((y) ^ (z))))
#define DX_G(x, y, z) (((x) & (y)) + (((x) ^ (y)) & (z)))
#define DX_H(x, y, z) ((x) ^ (y) ^ (z))
#define DX_ROUND(f, a, b, c, d, x, s) ((a) += f((b), (c), (d)) + (x), (a) = DX_ROTL((a), (s)))
#define DX_K2 0x5A827999u
#define DX_K3 0x6ED9EBA1u

static void dx_half_md4(uint32_t *buf, const uint32_t *in) {
    uint32_t a = buf[0], b = buf[1], c = buf[2], d = buf[3];

    DX_ROUND(DX_F, a, b, c, d, in[0], 3);
    DX_ROUND(DX_F, d, a, b, c, in[1], 7);
    DX_ROUND(DX_F, c, d, a, b, in[2], 11);
    DX_ROUND(DX_F, b, c, d, a, in[3], 19);
    DX_ROUND(DX_F, a, b, c, d, in[4], 3);
    DX_ROUND(DX_F, d, a, b, c, in[5], 7);
    DX_ROUND(DX_F, c, d, a, b, in[6], 11);
    DX_ROUND(DX_F, b, c, d, a, in[7], 19);
    DX_ROUND(DX_G, a, b, c, d, in[1] + DX_K2, 3);
    DX_ROUND(DX_G, d, a, b, c, in[3] + DX_K2, 5);
    DX_ROUND(DX_G, c, d, a, b, in[5] + DX_K2, 9);
    DX_ROUND(DX_G, b, c, d, a, in[7] + DX_K2, 13);
    DX_ROUND(DX_G, a, b, c, d, in[0] + DX_K2, 3);
    DX_ROUND(DX_G, d, a, b, c, in[2] + DX_K2, 5);
    DX_ROUND(DX_G, c, d, a, b, in[4] + DX_K2, 9);
    DX_ROUND(DX_G, b, c, d, a, in[6] + DX_K2, 13);
    DX_ROUND(DX_H, a, b, c, d, in[3] + DX_K3, 3);
    DX_ROUND(DX_H, d, a, b, c, in[7] + DX_K3, 9);
    DX_ROUND(DX_H, c, d, a, b, in[2] + DX_K3, 11);
    DX_ROUND(DX_H, b, c, d, a, in[6] + DX_K3, 15);
    DX_ROUND(DX_H, a, b, c, d, in[1] + DX_K3, 3);
    DX_ROUND(DX_H, d, a, b, c, in[5] + DX_K3, 9);
    DX_ROUND(DX_H, c, d, a, b, in[0] + DX_K3, 11);
    DX_ROUND(DX_H, b, c, d, a, in[4] + DX_K3, 15);
    buf[0] += a;
    buf[1] += b;
    buf[2] += c;
    buf[3] += d;
}

static void dx_tea(uint32_t *buf, const uint32_t *in) {
    uint32_t sum = 0, b0 = buf[0], b1 = buf[1], n = 16;

    while (n-- > 0u) {
        sum += 0x9E3779B9u;
        b0 += ((b1 << 4) + in[0]) ^ (b1 + sum) ^ ((b1 >> 5) + in[1]);
        b1 += ((b0 << 4) + in[2]) ^ (b0 + sum) ^ ((b0 >> 5) + in[3]);
    }
    buf[0] += b0;
    buf[1] += b1;
}

/* A name's major hash, low bit clear, as ext4fs_dirhash computes it. */
static uint32_t dx_hash(const vibeos_ext2_t *fs, uint32_t version, const char *name, uint32_t len, int *ok) {
    uint32_t buf[4] = {0x67452301u, 0xefcdab89u, 0x98badcfeu, 0x10325476u}, in[8], h, i;
    int unsig = fs->hash_unsigned;

    if (version >= 3u && version <= 5u) {
        version -= 3u;   /* the unsigned variants, said outright */
        unsig = 1;
    }

    *ok = 1;
    if (fs->hash_seed[0] | fs->hash_seed[1] | fs->hash_seed[2] | fs->hash_seed[3]) {
        for (i = 0; i < 4u; i++) {
            buf[i] = fs->hash_seed[i];
        }
    }
    switch (version) {
    case DX_LEGACY:
        h = dx_legacy(name, len, unsig);
        break;
    case DX_HALF_MD4:
        for (i = 0; i < len; i += 32u, name += 32) {
            dx_pack(name, len - i, in, 8u, unsig);
            dx_half_md4(buf, in);
        }
        h = buf[1];
        break;
    case DX_TEA:
        for (i = 0; i < len; i += 16u, name += 16) {
            dx_pack(name, len - i, in, 4u, unsig);
            dx_tea(buf, in);
        }
        h = buf[0];
        break;
    default:
        *ok = 0;   /* siphash, for casefolded and encrypted names: not read here */
        return 0;
    }
    return h & ~1u;
}

/* One leaf: the inode of `name`, 0 if absent, -1 if the block is bad. */
static int64_t dir_block_find(vibeos_ext2_t *fs, uint32_t dir_ino, const uint8_t *dir, uint64_t phys,
                              const char *name, uint32_t name_len) {
    dir_sector_t sec = {.lba = ~0ull};
    uint8_t got[255];
    uint32_t off = 0, ino, reclen, nlen;
    int r;

    if (dir_block_ok(fs, dir_ino, dir, phys) != 0) {
        return -1;
    }
    while ((r = dir_entry_at(fs, &sec, phys, off, &ino, &reclen, &nlen)) == 1) {
        if (ino != 0u && (nlen == name_len || fs->casefold) && nlen <= sizeof(got)) {
            if (dir_read(fs, &sec, phys, off + 8u, got, nlen) != 0) {
                return -1;
            }
            if (ext2_name_match(fs, dir, got, nlen, name, name_len)) {
                return ino;
            }
        }
        off += reclen;
    }
    return r < 0 ? -1 : 0;
}

/* An htree node's checksum (M-239): with metadata_csum, the eight bytes after
 * the node's `limit` entries hold crc32c of the node up to its last used
 * entry, then of the tail's reserved word and a zero for the checksum itself,
 * as ext4_dx_csum. Unchecked, a node whose hashes were altered sent a lookup
 * to the wrong leaf and the name was "absent" - from a directory that held
 * it. 0 when it holds or nothing is to be checked. */
static int dx_node_ok(vibeos_ext2_t *fs, uint32_t dir_ino, const uint8_t *dir, uint64_t phys, uint32_t at,
                      uint32_t count, uint32_t limit) {
    static const uint8_t zero[4] = {0, 0, 0, 0};
    uint8_t piece[VIBEOS_BLOCK_SIZE], tail[8];
    uint32_t crc, off = 0, end = at + count * 8u, t = at + limit * 8u;

    if (!fs->csum) {
        return 0;
    }
    if (t + 8u > fs->block_size || ext2_read_part(fs, phys, t, tail, 8u) != 0) {
        return -1;   /* no room for the tail Linux requires, or unreadable */
    }
    crc = ext2_inode_seed(fs, dir_ino, dir);
    while (off < end) {
        uint32_t take = end - off < VIBEOS_BLOCK_SIZE ? end - off : VIBEOS_BLOCK_SIZE;

        if (ext2_read_part(fs, phys, off, piece, take) != 0) {
            return -1;
        }
        crc = vibeos_ext2_crc32c(crc, piece, take);
        off += take;
    }
    crc = vibeos_ext2_crc32c(crc, tail, 4u);
    crc = vibeos_ext2_crc32c(crc, zero, 4u);
    return crc == rd32(tail + 4u) ? 0 : ext2_csum_bad(fs, phys);
}

/* The index, read: 1 and *out (an inode, or 0 for "not in this directory")
 * when it could be used; 0 when it could not, and the caller scans. */
static int dx_find(vibeos_ext2_t *fs, uint32_t dir_ino, const uint8_t *dir, const char *name, uint32_t len,
                   uint32_t *out) {
    uint8_t w[8];
    uint32_t bs = fs->block_size, version, levels, h, at, count, limit, i, lblk = 0, level;
    uint64_t phys;
    int ok;

    if ((rd32(dir + 0x20u) & INODE_FLAG_INDEX) == 0u || ext2_map_block(fs, dir_ino, dir, 0, &phys) != 0 ||
        phys == 0u || ext2_read_part(fs, phys, 24u, w, 8u) != 0) {
        return 0;
    }
    version = w[4];
    levels = w[6];
    if (rd32(w) != 0u || w[5] != 8u || levels > 2u) {
        return 0;
    }
    /* A casefolded directory is hashed by the folded name - or by the name
     * itself when it does not fold, as Linux on a volume that is not strict.
     * A name of 255 bytes folds to under three times that. */
    {
        char folded[1024];
        int32_t fl = fs->casefold && (rd32(dir + 0x20u) & INODE_FLAG_CASEFOLD) != 0u
                         ? vibeos_utf8_fold(name, len, (uint8_t *)folded, sizeof(folded))
                         : -1;

        h = fl >= 0 ? dx_hash(fs, version, folded, (uint32_t)fl, &ok) : dx_hash(fs, version, name, len, &ok);
    }
    if (!ok) {
        return 0;
    }
    at = 32u;   /* the root's count and limit, past "." and ".." and its info */
    for (level = 0; ; level++) {
        uint32_t pick = 0, next_hash = 0, have_next = 0;

        if (ext2_read_part(fs, phys, at, w, 4u) != 0) {
            return 0;
        }
        limit = rd16(w);
        count = rd16(w + 2u);
        if (count == 0u || count > limit || at + limit * 8u > bs) {
            return 0;
        }
        if (dx_node_ok(fs, dir_ino, dir, phys, at, count, limit) != 0) {
            return 0;   /* the index cannot be trusted: the caller scans every leaf */
        }
        for (i = 1; i < count; i++) {
            if (ext2_read_part(fs, phys, at + i * 8u, w, 4u) != 0) {
                return 0;
            }
            if (rd32(w) > h) {
                next_hash = rd32(w);
                have_next = 1;
                break;
            }
            pick = i;
        }
        if (ext2_read_part(fs, phys, at + pick * 8u + 4u, w, 4u) != 0) {
            return 0;
        }
        lblk = rd32(w) & 0x0FFFFFFFu;
        if (level == levels) {
            int64_t r;

            if (ext2_map_block(fs, dir_ino, dir, lblk, &phys) != 0 || phys == 0u) {
                return 0;
            }
            r = dir_block_find(fs, dir_ino, dir, phys, name, len);
            if (r < 0) {
                return 0;
            }
            if (r > 0) {
                *out = (uint32_t)r;
                return 1;
            }
            /* Not in its leaf. Absent - unless the next entry's hash is this
             * one with the low bit set, which says names of this hash ran on
             * into the next leaf: that rare case is scanned linearly. */
            if (have_next && (next_hash & 1u) != 0u && (next_hash & ~1u) == h) {
                return 0;
            }
            *out = 0;
            return 1;
        }
        if (ext2_map_block(fs, dir_ino, dir, lblk, &phys) != 0 || phys == 0u ||
            ext2_read_part(fs, phys, 0u, w, 8u) != 0 || rd32(w) != 0u || rd16(w + 4u) != bs) {
            return 0;   /* an interior node starts with an empty entry the size of the block */
        }
        at = 8u;   /* then its count and limit */
    }
}

/* Walk a '/'-separated path from the root. */
/* How much of `path` a directory walked through before names, and which. */
static uint32_t walked_find(const vibeos_ext2_t *fs, const char *path, uint32_t *ino) {
    uint32_t k, n, best = 0;

    for (k = 0; k < sizeof(fs->walked) / sizeof(fs->walked[0]); k++) {
        uint32_t len = fs->walked[k].len;

        if (fs->walked[k].ino == 0u || fs->walked[k].gen != fs->meta_gen || len <= best) {
            continue;
        }
        for (n = 0; n < len && path[n] == fs->walked[k].path[n]; n++) {
        }
        if (n == len && (path[n] == '/' || path[n] == 0)) {
            best = len;
            *ino = fs->walked[k].ino;
        }
    }
    if (best != 0u) {
        __atomic_add_fetch(&g_ext2_hits, 1ull, __ATOMIC_RELAXED);
    }
    return best;
}

static void walked_keep(vibeos_ext2_t *fs, const char *path, uint32_t len, uint32_t ino) {
    uint32_t k = fs->walked_next % (uint32_t)(sizeof(fs->walked) / sizeof(fs->walked[0])), n;

    if (len > sizeof(fs->walked[0].path)) {
        return;
    }
    for (n = 0; n < len; n++) {
        fs->walked[k].path[n] = path[n];
    }
    fs->walked[k].len = len;
    fs->walked[k].gen = fs->meta_gen;
    fs->walked[k].ino = ino;
    fs->walked_next = k + 1u;
}

uint32_t ext2_resolve(vibeos_ext2_t *fs, const char *path, uint8_t *inode) {
    uint32_t ino = VIBEOS_EXT2_ROOT_INO;
    uint32_t i = 0, base;

    while (path[i] == '/') {
        i++;
    }
    base = i;
    i += walked_find(fs, path + base, &ino);
    if (ext2_read_inode(fs, ino, inode) != 0) {
        return 0;
    }
    while (path[i] == '/') {
        i++;
    }
    while (path[i]) {
        uint32_t start = i;
        uint32_t len;
        while (path[i] && path[i] != '/') {
            i++;
        }
        len = i - start;
        if (len > 0u) {
            if (!ext2_inode_is_dir(inode)) {
                return 0;   /* a path component that is not a directory */
            }
            ino = ext2_dir_find(fs, ino, inode, path + start, len);
            /* M-239: a directory that could not be read is not one where the
             * name is absent - say so, and let the caller answer EIO. */
            if (ino == EXT2_DIR_ERROR) {
                return EXT2_DIR_ERROR;
            }
            if (ino == 0u || ext2_read_inode(fs, ino, inode) != 0) {
                return 0;
            }
            if (ext2_inode_is_dir(inode)) {
                walked_keep(fs, path + base, i - base, ino);
            }
        }
        while (path[i] == '/') {
            i++;
        }
    }
    return ino;
}

/* ---- the filesystem interface --------------------------------------------*/

/* A time as ext4's writer stores it (M-240): the seconds field, and when the
 * inode is large enough to hold it, an _extra word with two more bits of
 * seconds and the nanoseconds. Read as whole seconds only, one inode showed
 * one time through this path and another through the writer's. */
static uint64_t ext2_time_ns(const vibeos_ext2_t *fs, const uint8_t *inode, uint32_t off, uint32_t extra) {
    uint64_t secs = rd32(inode + off), nsec = 0;

    if (fs->inode_size >= extra + 4u && rd16(inode + 0x80u) >= extra + 4u - 0x80u) {
        uint32_t x = rd32(inode + extra);

        secs |= (uint64_t)(x & 3u) << 32;
        nsec = x >> 2;
    }
    return secs * 1000000000ull + nsec;
}

int ext2_op_lookup(void *fsv, const char *path, vibeos_fs_node_t *out) {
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
    out->id = ino;
    out->gen = ext2_inode_gen(inode);
    out->size = ext2_inode_size(inode);
    out->is_dir = ext2_inode_is_dir(inode);
    /* What the inode says of who may do what with it, as ext4's node_fill
     * reads it (M-143): left out, the VFS made up 0644 or 0755 and root, so
     * a root 0600 file was everybody's to read and a FIFO or a symbolic link
     * looked like a regular file. The high halves of the ids are Linux's
     * (l_i_uid_high, l_i_gid_high). */
    out->mode = rd16(inode);
    out->nlink = rd16(inode + 0x1Au);
    out->uid = rd16(inode + 0x02u) | ((uint32_t)rd16(inode + 0x78u) << 16);
    out->gid = rd16(inode + 0x18u) | ((uint32_t)rd16(inode + 0x7Au) << 16);
    out->atime_ns = ext2_time_ns(fs, inode, 0x08u, 0x8Cu);
    out->ctime_ns = ext2_time_ns(fs, inode, 0x0Cu, 0x84u);
    out->mtime_ns = ext2_time_ns(fs, inode, 0x10u, 0x88u);
    return 0;
}

long ext2_op_read_at(void *fsv, const vibeos_fs_node_t *node,
                            uint64_t offset, void *buf, uint32_t len) {
    vibeos_ext2_t *fs = (vibeos_ext2_t *)fsv;
    uint8_t inode[EXT2_MAX_INODE_SIZE];
    uint8_t *dst = (uint8_t *)buf;
    uint64_t size;
    uint32_t done = 0;

    if (!fs || !fs->mounted || node->is_dir) {
        return -1;
    }
    /* The node carries an inode number, not the block pointers, so the inode
     * is fetched again here. See the header: this is the cost of a node
     * identity that cannot hold driver-private data. */
    if (ext2_read_inode(fs, (uint32_t)node->id, inode) != 0) {
        return -1;
    }
    if (ext2_node_stale(fs, node, inode)) {
        return -1;   /* the file is gone, whatever has its number now (E4-012) */
    }
    size = ext2_inode_size(inode);
    if (offset >= size) {
        return 0;   /* end of file, which is not a failure */
    }
    /* len > size - offset, not offset + len > size: the sum wraps for a
     * size near 2^64 (H-011 audit). */
    if (len > size - offset) {
        len = (uint32_t)(size - offset);
    }
    if (ext2_inode_is_fast_symlink(fs, inode)) {
        for (; done < len; done++) {
            dst[done] = inode[40u + offset + done];
        }
        return (long)done;
    }
    while (done < len) {
        uint64_t bi64 = (offset + done) / fs->block_size;
        uint32_t bi = (uint32_t)bi64;
        uint32_t within = (uint32_t)((offset + done) % fs->block_size);
        uint32_t chunk = fs->block_size - within;
        uint64_t phys = 0;
        uint32_t i;

        /* A size from the volume can reach past the 2^32 blocks a block
         * number names: the narrowing would wrap to an earlier block of the
         * same file and read it as this one (#19). */
        if (bi64 > 0xFFFFFFFFull) {
            return (done > 0u) ? (long)done : -1;
        }

        if (chunk > len - done) {
            chunk = len - done;
        }
        if (ext2_map_block(fs, (uint32_t)node->id, inode, bi, &phys) != 0) {
            return (done > 0u) ? (long)done : -1;
        }
        if (phys == 0u) {
            /* A hole: ext2 stores nothing for a run of zeroes, and a reader
             * that treated this as an error would fail on a sparse file that
             * is perfectly valid. */
            for (i = 0; i < chunk; i++) {
                dst[done + i] = 0;
            }
        } else {
            /* Into the caller's buffer, not through a block on the stack
             * (E4-014). */
            if (ext2_read_part(fs, phys, within, dst + done, chunk) != 0) {
                return (done > 0u) ? (long)done : -1;
            }
        }
        done += chunk;
    }
    return (long)done;
}

/* A name a listing can hand out (M-239): no '/' and no NUL in it. Linux's
 * getdents refuses such an entry as corruption (verify_dirent_name); handed
 * on, "a/b" names a path that is not there and a NUL cuts the name short,
 * so it is left out of the listing - consistently, so indices do not move.
 * 1 for a name to list, 0 for one to skip, -1 when it cannot be read. */
static int dir_name_listable(vibeos_ext2_t *fs, dir_sector_t *s, uint64_t phys, uint32_t off, uint32_t nlen) {
    uint8_t got[255];
    uint32_t i;

    if (nlen > sizeof(got)) {
        return 0;
    }
    if (dir_read(fs, s, phys, off + 8u, got, nlen) != 0) {
        return -1;
    }
    for (i = 0; i < nlen; i++) {
        if (got[i] == '/' || got[i] == 0u) {
            return 0;
        }
    }
    return 1;
}

int ext2_op_list(void *fsv, const char *path, uint32_t index, char *name,
                        uint32_t name_cap, uint64_t *out_size, int *out_is_dir) {
    dir_sector_t sec = {.lba = ~0ull};
    vibeos_ext2_t *fs = (vibeos_ext2_t *)fsv;
    uint8_t dir[EXT2_MAX_INODE_SIZE];
    uint32_t nblocks, bi, seen = 0, dir_ino, start_off = 0;

    if (!fs || !fs->mounted || name_cap == 0u || (dir_ino = ext2_resolve(fs, path, dir)) == 0u || dir_ino == EXT2_DIR_ERROR) {
        return -1;
    }
    if (!ext2_inode_is_dir(dir)) {
        return -1;
    }
    nblocks = ext2_dir_blocks(fs, dir);
    bi = 0;
    if (fs->list_dir == dir_ino && fs->list_gen == fs->meta_gen && fs->list_index <= index &&
        fs->list_bi < nblocks) {
        bi = fs->list_bi;          /* resume at the entry the last call found */
        seen = fs->list_index;
        start_off = fs->list_off;
    }
    for (; bi < nblocks; bi++, start_off = 0) {
        uint64_t phys = 0;
        uint32_t off = start_off, ino, reclen, nlen;
        int r;

        /* An unmappable block ends the listing with an error rather than a
         * shorter list that looks complete (M-144). */
        if (ext2_map_block(fs, dir_ino, dir, bi, &phys) != 0) {
            return -1;
        }
        if (phys == 0u) {
            continue;
        }
        if (dir_block_ok(fs, dir_ino, dir, phys) != 0) {
            return -1;
        }
        while ((r = dir_entry_at(fs, &sec, phys, off, &ino, &reclen, &nlen)) == 1) {
            int listable = ino != 0u && nlen > 0u ? dir_name_listable(fs, &sec, phys, off, nlen) : 0;

            if (listable < 0) {
                return -1;
            }
            if (listable) {
                if (seen == index) {
                    uint32_t take = nlen < name_cap - 1u ? nlen : name_cap - 1u;

                    /* The name inside its own record (M-049), and no more of
                     * it than the caller has room for. */
                    if (dir_read(fs, &sec, phys, off + 8u, (uint8_t *)name, take) != 0) {
                        return -1;
                    }
                    name[take] = 0;
                    fs->list_dir = dir_ino;
                    fs->list_gen = fs->meta_gen;
                    fs->list_index = index;
                    fs->list_bi = bi;
                    fs->list_off = off;
                    if (out_size || out_is_dir) {
                        uint8_t child[EXT2_MAX_INODE_SIZE];
                        if (ext2_read_inode(fs, ino, child) == 0) {
                            if (out_size) {
                                *out_size = ext2_inode_size(child);
                            }
                            if (out_is_dir) {
                                *out_is_dir = ext2_inode_is_dir(child);
                            }
                        }
                    }
                    return 0;
                }
                seen++;
            }
            off += reclen;
        }
        if (r < 0) {
            return -1;
        }
    }
    return -1;   /* past the last entry */
}

/* The same by position, which is the byte in the directory where the record
 * starts (M-258): removing an entry moves no other, so `rm -r` meets them all,
 * and a call reads on from where the last one stopped instead of counting from
 * the first. A record that went is part of the one before it now, and `pos` is
 * then inside that: the block is walked from its start to the first record at
 * or past `pos`, as ext4_readdir does when the directory changed. */
int ext2_op_list_from(void *fsv, const char *path, uint64_t pos, char *name, uint32_t name_cap, int *out_is_dir,
                      uint64_t *next) {
    dir_sector_t sec = {.lba = ~0ull};
    vibeos_ext2_t *fs = (vibeos_ext2_t *)fsv;
    uint8_t dir[EXT2_MAX_INODE_SIZE], child[EXT2_MAX_INODE_SIZE];
    uint32_t nblocks, bi, dir_ino, want;

    if (!fs || !fs->mounted || name_cap == 0u || (dir_ino = ext2_resolve(fs, path, dir)) == 0u ||
        dir_ino == EXT2_DIR_ERROR || !ext2_inode_is_dir(dir)) {
        return -1;
    }
    nblocks = ext2_dir_blocks(fs, dir);
    if (pos / fs->block_size >= nblocks) {
        return -1;
    }
    want = (uint32_t)(pos % fs->block_size);
    for (bi = (uint32_t)(pos / fs->block_size); bi < nblocks; bi++, want = 0) {
        uint64_t phys = 0;
        uint32_t off = 0, ino, reclen, nlen;
        int r;

        if (fs->at_dir == dir_ino && fs->at_gen == fs->meta_gen &&
            fs->at_pos == (uint64_t)bi * fs->block_size + want) {
            off = want;
        }
        /* Unmappable is an error, not the end (M-144). */
        if (ext2_map_block(fs, dir_ino, dir, bi, &phys) != 0) {
            return -1;
        }
        if (phys == 0u) {
            continue;
        }
        if (dir_block_ok(fs, dir_ino, dir, phys) != 0) {
            return -1;
        }
        for (; (r = dir_entry_at(fs, &sec, phys, off, &ino, &reclen, &nlen)) == 1; off += reclen) {
            uint32_t take = nlen < name_cap - 1u ? nlen : name_cap - 1u;
            int listable = off >= want && ino != 0u && nlen > 0u ? dir_name_listable(fs, &sec, phys, off, nlen) : 0;

            if (listable < 0) {
                return -1;
            }
            if (!listable) {
                continue;
            }
            if (dir_read(fs, &sec, phys, off + 8u, (uint8_t *)name, take) != 0) {
                return -1;
            }
            name[take] = 0;
            *next = (uint64_t)bi * fs->block_size + off + reclen;
            fs->at_dir = dir_ino;
            fs->at_gen = fs->meta_gen;
            fs->at_pos = *next;
            if (out_is_dir && ext2_read_inode(fs, ino, child) == 0) {
                *out_is_dir = ext2_inode_is_dir(child);
            }
            return 0;
        }
        if (r < 0) {
            return -1;
        }
    }
    return -1;   /* past the last entry */
}

/* Read-only: every writing operation is absent, and the wrappers say EROFS. */
static int ext2_op_reopen(void *fsv, int ro) {
    (void)ro;
    return vibeos_ext2_recover_due((vibeos_ext2_t *)fsv) != 0 ? -VIBEOS_EIO : 0;
}

static const vibeos_fs_ops_t g_ext2_ops = {
    .reopen = ext2_op_reopen,
    .lookup = ext2_op_lookup,
    .read_at = ext2_op_read_at,
    .list = ext2_op_list,
    .list_from = ext2_op_list_from,
    .serialize = 1,   /* the listing cursor is the volume's (#88) */
};

const vibeos_fs_ops_t *vibeos_ext2_ops(void) {
    return &g_ext2_ops;
}

/* ---- the storage scan's view of this driver (C7) -------------------------
 *
 * This file is the whole of what adding ext2 cost: the scan used to name it
 * in a probe table of its own, with a mount wrapper and a member of
 * vibeos_volume_t for its state. Now it declares itself, the volume supplies
 * the state, and the order it is tried in is the number below. */
_Static_assert(sizeof(vibeos_ext2_t) <= VIBEOS_FS_STATE_BYTES,
               "ext2's state must fit the storage a volume supplies");

/* The volume must fit the partition it was found in. Reads are bounded by the
 * superblock's blocks_count, which is the volume's own claim: a 100 MiB
 * partition whose superblock says more read the next partition (review v9
 * point 2, H-029's ext2 half). Checked by division, so a 64-bit
 * blocks_count cannot wrap the product. With no partition length known
 * (`sectors` 0) the product is still kept inside 64 bits, or part_lba +
 * block * sectors_per_block wraps for a block number past 2^61. */
static int ext2_fits_partition(const vibeos_ext2_t *fs, uint64_t sectors) {
    uint64_t spb = fs->block_size / VIBEOS_BLOCK_SIZE;

    if (spb == 0u) {
        return 0;
    }
    if (sectors != 0u) {
        return fs->blocks_count <= sectors / spb;
    }
    return fs->blocks_count <= (0xFFFFFFFFFFFFFFFFull - fs->part_lba) / spb;
}

static int ext2_driver_mount(vibeos_fsmount_t *out, vibeos_blockcache_t *bc,
                              uint64_t first_lba, uint64_t sectors, void *state)
{
    vibeos_ext2_t *fs = (vibeos_ext2_t *)state;

    if (fs == 0 || vibeos_ext2_look(fs, bc, first_lba, sectors) != 0) {
        return -1;
    }
    /* Under its own name only: a volume with extents or 64-bit numbers is
     * ext4's, and the ext4 descriptor below takes it, so what the storage scan
     * and /proc/mounts report says what the volume is. */
    if ((fs->incompat & (INCOMPAT_EXTENTS | INCOMPAT_64BIT)) != 0u) {
        fs->mounted = 0;
        return -1;
    }
    return vibeos_fs_mount(out, vibeos_ext2_ops(), fs, "ext2");
}

static int ext4_driver_mount(vibeos_fsmount_t *out, vibeos_blockcache_t *bc,
                             uint64_t first_lba, uint64_t sectors, void *state)
{
    vibeos_ext2_t *fs = (vibeos_ext2_t *)state;

    if (fs == 0 || vibeos_ext2_look(fs, bc, first_lba, sectors) != 0) {
        return -1;
    }
    /* The writer decides here, once, whether this volume is one it keeps true:
     * the operations it gets are the writing set or the reading one. Nothing
     * is written until the volume is used (M-233). */
    ext4_w_look(fs);
    return vibeos_fs_mount(out, ext4_ops(fs), fs, "ext4");
}

static int ext2_identify(vibeos_blockcache_t *bc, uint64_t first_lba, vibeos_volume_id_t *out) {
    uint8_t s[VIBEOS_BLOCK_SIZE];

    /* Byte 1024 of the volume, sector 2: the superblock's first half holds both. */
    if (vibeos_blockcache_read(bc, first_lba + 2u, s) != 0) {
        return -1;
    }
    vibeos_volid_uuid16(out, s + 0x68u);
    vibeos_volid_text(out->label, sizeof(out->label), s + 0x78u, 16u);
    return 0;
}

static const vibeos_fs_driver_t g_ext2_driver = {
    "ext2", 0, ext2_driver_mount, 0, 30u, ext2_identify
};
VIBEOS_FS_DRIVER(g_ext2_driver);

/* The same reader and, for a volume it can keep true, the writer
 * (ext4_write.c), tried after ext2 so that a plain ext2 volume keeps ext2's
 * name. */
static const vibeos_fs_driver_t g_ext4_driver = {
    "ext4", 0, ext4_driver_mount, 0, 31u, ext2_identify
};
VIBEOS_FS_DRIVER(g_ext4_driver);

/* For a host test, which does not walk the linker section and registers the
 * drivers itself. A function rather than an exported object, so the
 * descriptor stays this file's own state. */
const vibeos_fs_driver_t *vibeos_ext2_fs_driver(void)
{
    return &g_ext2_driver;
}

/* And the ext4 one, for the exerciser that mounts a volume mkfs.ext4 made the
 * way the storage scan does - through the driver - because the choice between
 * reading it and writing it is made there. */
const vibeos_fs_driver_t *vibeos_ext4_fs_driver(void)
{
    return &g_ext4_driver;
}
