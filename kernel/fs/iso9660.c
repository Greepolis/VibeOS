/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ISO9660, read-only.
 *
 * Files are contiguous, so the interesting code here is name handling rather
 * than block mapping - which is a pleasant change after ext2, and is why this
 * driver is a fraction of the size.
 */

#include "vibeos/storage.h"
#include "vibeos/iso9660.h"
#include "vibeos/mbz.h"

static uint32_t rd16le(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8);
}

static uint32_t rd32le(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* One 2048-byte logical sector, assembled from the 512-byte sectors under it. */
static int iso_read_sector(vibeos_iso9660_t *fs, uint32_t lb, uint8_t *out) {
    const uint32_t per = VIBEOS_ISO_SECTOR / VIBEOS_BLOCK_SIZE;
    uint64_t rel = (uint64_t)lb * per;

    /* Bounded by the partition, not just the device (H-029): an extent from
     * the image must not read past the volume into a neighbour. */
    if (fs->part_sectors != 0u && (rel >= fs->part_sectors || per > fs->part_sectors - rel)) {
        return -1;
    }
    /* One read of the cache, the misses one device command (#89). */
    return vibeos_blockcache_read_many(fs->cache, fs->part_lba + rel, out, per);
}

int vibeos_iso9660_mount(vibeos_iso9660_t *fs, vibeos_blockcache_t *cache,
                         uint64_t part_lba) {
    uint8_t sec[VIBEOS_ISO_SECTOR];

    if (!fs || !cache) {
        return -1;
    }
    fs->cache = cache;
    fs->part_lba = part_lba;
    fs->part_sectors = 0u;   /* set by the storage layer after mount */
    fs->mounted = 0;

    if (iso_read_sector(fs, VIBEOS_ISO_PVD_SECTOR, sec) != 0) {
        return -1;
    }
    /* Type 1 is the primary volume descriptor; "CD001" is what makes this an
     * ISO9660 volume rather than a disc that happens to have bytes there. */
    if (sec[0] != 1u || sec[1] != 'C' || sec[2] != 'D' || sec[3] != '0' ||
        sec[4] != '0' || sec[5] != '1') {
        return -1;
    }
    /* Numbers are stored twice, little-endian then big-endian. Reading the
     * little-endian half is correct and reading the pair as one number is the
     * classic way to get an enormous wrong answer. */
    /* The logical block size is a both-endian *16-bit* pair, not a 32-bit one:
     * four bytes at offset 128, but they are LE-then-BE of the same 16-bit
     * number. Reading them as one little-endian 32-bit value gave 0x00080800
     * for the 2048 every ISO in existence uses, so this mount refused every
     * image ever handed to it - which nothing noticed, because until I5 no
     * image ever was. The comment two lines up warned about exactly this trap
     * for the fields that really are 32-bit, and the code below it walked into
     * the 16-bit version. */
    if (rd16le(sec + 128) != VIBEOS_ISO_SECTOR) {
        return -1;   /* a logical block size this driver does not handle */
    }
    /* The root directory record sits inside the descriptor at offset 156. */
    fs->root_extent = rd32le(sec + 156 + 2);
    fs->root_length = rd32le(sec + 156 + 10);
    if (fs->root_length == 0u) {
        return -1;
    }
    fs->mounted = 1;
    return 0;
}

static char iso_upper(char c) {
    return (c >= 'a' && c <= 'z') ? (char)(c - 'a' + 'A') : c;
}

/* The stored length of a name once the version suffix is dropped. ";1" is
 * present on files and absent on directories, and a caller that saw it would
 * have to strip it before passing the name to open(). */
static uint32_t iso_visible_len(const uint8_t *name, uint32_t len) {
    uint32_t i;
    for (i = 0; i < len; i++) {
        if (name[i] == ';') {
            return i;
        }
    }
    /* A trailing dot is how a name with no extension is stored. */
    if (len > 0u && name[len - 1u] == '.') {
        return len - 1u;
    }
    return len;
}

static int iso_name_eq(const uint8_t *stored, uint32_t stored_len,
                       const char *want, uint32_t want_len) {
    uint32_t vis = iso_visible_len(stored, stored_len);
    uint32_t i;

    if (vis != want_len) {
        return 0;
    }
    for (i = 0; i < vis; i++) {
        if (iso_upper((char)stored[i]) != iso_upper(want[i])) {
            return 0;
        }
    }
    return 1;
}

/* A directory being read, and one entry of it. */
typedef struct {
    uint8_t sec[VIBEOS_ISO_SECTOR];
    uint32_t extent;
    uint32_t sectors;
    uint32_t next;   /* the sector to read next */
    uint32_t off;    /* in sec; past its end when a sector is due */
} iso_walk_t;

typedef struct {
    uint8_t name[256];
    uint32_t name_len;
    uint32_t extent;
    uint64_t size;
    int is_dir;
    int whole;       /* 0: its bytes are laid out in a way not read here */
} iso_ent_t;

static void iso_walk_start(iso_walk_t *w, uint32_t extent, uint32_t length) {
    w->extent = extent;
    /* 64-bit: length near UINT32_MAX must not wrap to 0 (M-019) */
    w->sectors = (uint32_t)(((uint64_t)length + VIBEOS_ISO_SECTOR - 1u) / VIBEOS_ISO_SECTOR);
    w->next = 0;
    w->off = VIBEOS_ISO_SECTOR;
}

/* The next record: 1 with *rec inside w->sec, 0 at the end, -1 if unreadable. */
static int iso_record(vibeos_iso9660_t *fs, iso_walk_t *w, const uint8_t **rec) {
    for (;;) {
        const uint8_t *r;

        if (w->off >= VIBEOS_ISO_SECTOR) {
            if (w->next >= w->sectors) {
                return 0;
            }
            if (w->next > 0xFFFFFFFFu - w->extent || iso_read_sector(fs, w->extent + w->next, w->sec) != 0) {
                return -1;
            }
            w->next++;
            w->off = 0;
        }
        r = w->sec + w->off;
        /* A zero length means "no more records in this sector"; records
         * never straddle a sector boundary, which is what makes that
         * padding legal rather than corrupt. */
        if (r[0] == 0u) {
            w->off = VIBEOS_ISO_SECTOR;
            continue;
        }
        /* The name inside its own record, not only inside the sector: one that
         * ran on was read out of the next record (M-253). */
        if (r[0] < 34u || w->off + r[0] > VIBEOS_ISO_SECTOR || 33u + r[32] > r[0]) {
            vibeos_mbz_hit(VIBEOS_MBZ_ISO9660_BAD_METADATA, r[0]);
            w->off = VIBEOS_ISO_SECTOR;   /* corrupt: leave the sector rather than walk out */
            continue;
        }
        w->off += r[0];
        *rec = r;
        return 1;
    }
}

/* Can a program name it? A '/' or a NUL out of the image would be a path, or a
 * shorter name than the one stored (M-253). */
static int iso_name_usable(const uint8_t *name, uint32_t len) {
    uint32_t i;

    for (i = 0; i < len; i++) {
        if (name[i] == '/' || name[i] == 0u) {
            return 0;
        }
    }
    return len != 0u;
}

/* The next entry a program may see: 1, 0 at the end, -1 if unreadable. A file
 * past 4 GiB is several records of one name, each but the last with the
 * multi-extent bit; the first alone used to be taken for the file, which came
 * out short with no error (M-253). */
static int iso_next(vibeos_iso9660_t *fs, iso_walk_t *w, iso_ent_t *e) {
    const uint8_t *r = 0;
    uint32_t i, n;
    int got, more;

    do {
        if ((got = iso_record(fs, w, &r)) != 1) {
            return got;
        }
        /* The first two records of every directory are "." and "..", stored as
         * single bytes 0x00 and 0x01 rather than as text. Bit 2 is an
         * associated file: another stream of the name that follows. */
    } while ((r[32] == 1u && r[33] <= 1u) || (r[25] & 0x04u) != 0u || !iso_name_usable(r + 33, r[32]));
    n = r[32];
    for (i = 0; i < n; i++) {
        e->name[i] = r[33u + i];
    }
    e->name_len = n;
    e->extent = rd32le(r + 2);
    e->size = rd32le(r + 10);
    e->is_dir = (r[25] & 0x02u) ? 1 : 0;
    e->whole = r[26] == 0u && r[27] == 0u;   /* not interleaved */
    for (more = r[25] & 0x80u; more; more = r[25] & 0x80u) {
        if ((got = iso_record(fs, w, &r)) != 1) {
            e->whole = 0;   /* the rest of it is missing */
            return got < 0 ? -1 : 1;
        }
        /* One run after another, each full: what every writer of one makes,
         * and all that the first block and a length can say. */
        e->whole &= e->size % VIBEOS_ISO_SECTOR == 0u && r[26] == 0u && r[27] == 0u &&
                    rd32le(r + 2) == e->extent + e->size / VIBEOS_ISO_SECTOR;
        e->size += rd32le(r + 10);
    }
    return 1;
}

/* 1 when `want` was found, with the entry in *e. */
static int iso_dir_find(vibeos_iso9660_t *fs, uint32_t extent, uint32_t length,
                        const char *want, uint32_t want_len, iso_ent_t *e) {
    iso_walk_t w;
    int got;

    iso_walk_start(&w, extent, length);
    while ((got = iso_next(fs, &w, e)) == 1) {
        if (iso_name_eq(e->name, e->name_len, want, want_len)) {
            return 1;
        }
    }
    return got;
}

static int iso_resolve(vibeos_iso9660_t *fs, const char *path,
                       uint32_t *out_extent, uint64_t *out_len, int *out_is_dir) {
    iso_ent_t e = {0};
    uint32_t extent = fs->root_extent;
    uint64_t length = fs->root_length;
    int is_dir = 1;
    uint32_t i = 0;

    while (path[i] == '/') {
        i++;
    }
    while (path[i]) {
        uint32_t start = i;
        uint32_t seg;
        while (path[i] && path[i] != '/') {
            i++;
        }
        seg = i - start;
        if (seg > 0u) {
            if (!is_dir) {
                return -1;   /* a component below something that is not a directory */
            }
            if (iso_dir_find(fs, extent, (uint32_t)length, path + start, seg, &e) != 1 || !e.whole ||
                (e.is_dir && e.size > 0xFFFFFFFFull)) {
                return -1;
            }
            extent = e.extent;
            length = e.size;
            is_dir = e.is_dir;
        }
        while (path[i] == '/') {
            i++;
        }
    }
    *out_extent = extent;
    *out_len = length;
    *out_is_dir = is_dir;
    return 0;
}

/* ---- the filesystem interface --------------------------------------------*/

static int iso_op_lookup(void *fsv, const char *path, vibeos_fs_node_t *out) {
    vibeos_iso9660_t *fs = (vibeos_iso9660_t *)fsv;
    uint32_t extent = 0;
    uint64_t length = 0;
    int is_dir = 0;

    if (!fs || !fs->mounted) {
        return -1;
    }
    if (iso_resolve(fs, path, &extent, &length, &is_dir) != 0) {
        return -1;
    }
    /* The extent is enough to read the file, so unlike ext2 no second lookup
     * is needed later - the node identity carries everything. */
    out->id = extent;
    out->size = length;
    out->is_dir = is_dir;
    return 0;
}

static long iso_op_read_at(void *fsv, const vibeos_fs_node_t *node,
                           uint64_t offset, void *buf, uint32_t len) {
    vibeos_iso9660_t *fs = (vibeos_iso9660_t *)fsv;
    uint8_t sec[VIBEOS_ISO_SECTOR];
    uint8_t *dst = (uint8_t *)buf;
    uint32_t done = 0;

    if (!fs || !fs->mounted || node->is_dir) {
        return -1;
    }
    if (offset >= node->size) {
        return 0;
    }
    /* Not offset + len > size: offset is below size here, but a size near
     * 2^64 from the volume makes the sum wrap and the length stay untrimmed
     * (found by the H-011 audit). The difference cannot wrap. */
    if (len > node->size - offset) {
        len = (uint32_t)(node->size - offset);
    }
    while (done < len) {
        uint64_t lb64 = node->id + (offset + done) / VIBEOS_ISO_SECTOR;
        uint32_t lb = (uint32_t)lb64;
        uint32_t within = (uint32_t)((offset + done) % VIBEOS_ISO_SECTOR);
        uint32_t chunk = VIBEOS_ISO_SECTOR - within;
        uint32_t i;

        /* An extent near 2^32 plus an offset is past any sector a 32-bit
         * number names; narrowed, it wrapped to the start of the partition,
         * which the bounds check below then passed (#21). */
        if (lb64 > 0xFFFFFFFFull) {
            return (done > 0u) ? (long)done : -1;
        }

        if (chunk > len - done) {
            chunk = len - done;
        }
        if (iso_read_sector(fs, lb, sec) != 0) {
            return (done > 0u) ? (long)done : -1;
        }
        for (i = 0; i < chunk; i++) {
            dst[done + i] = sec[within + i];
        }
        done += chunk;
    }
    return (long)done;
}

/* The entry at `index`, or with `pos` the first that ends past that byte of the
 * directory, and *pos moved to where it ends (#88). The sector is walked from
 * its start, so a position nobody handed out still falls on a record. */
static int iso_list(void *fsv, const char *path, uint32_t index, uint64_t *pos, char *name,
                    uint32_t name_cap, uint64_t *out_size, int *out_is_dir) {
    vibeos_iso9660_t *fs = (vibeos_iso9660_t *)fsv;
    iso_walk_t w;
    iso_ent_t e = {0};
    uint32_t extent = 0, seen = 0, vis, i;
    uint64_t length = 0;
    int is_dir = 0;

    if (!fs || !fs->mounted || name_cap == 0u) {
        return -1;
    }
    if (iso_resolve(fs, path, &extent, &length, &is_dir) != 0 || !is_dir) {
        return -1;
    }
    iso_walk_start(&w, extent, (uint32_t)length);
    if (pos) {
        if (*pos / VIBEOS_ISO_SECTOR >= w.sectors) {
            return -1;
        }
        w.next = (uint32_t)(*pos / VIBEOS_ISO_SECTOR);
    }
    while (iso_next(fs, &w, &e) == 1) {
        const uint64_t end = (uint64_t)(w.next - 1u) * VIBEOS_ISO_SECTOR + w.off;

        if (pos ? end <= *pos : seen++ != index) {
            continue;
        }
        if (pos) {
            *pos = end;
        }
        vis = iso_visible_len(e.name, e.name_len);
        for (i = 0; i + 1u < name_cap && i < vis; i++) {
            name[i] = (char)e.name[i];
        }
        name[i] = 0;
        if (out_size) {
            *out_size = e.size;
        }
        if (out_is_dir) {
            *out_is_dir = e.is_dir;
        }
        return 0;
    }
    return -1;
}

static int iso_op_list(void *fsv, const char *path, uint32_t index, char *name,
                       uint32_t name_cap, uint64_t *out_size, int *out_is_dir) {
    return iso_list(fsv, path, index, 0, name, name_cap, out_size, out_is_dir);
}

static int iso_op_list_from(void *fsv, const char *path, uint64_t pos, char *name,
                            uint32_t name_cap, int *out_is_dir, uint64_t *next) {
    *next = pos;
    return iso_list(fsv, path, 0, next, name, name_cap, 0, out_is_dir);
}

/* A disc is read-only: every writing operation is absent, and the wrappers
 * say EROFS. */
static const vibeos_fs_ops_t g_iso_ops = {
    .lookup = iso_op_lookup,
    .read_at = iso_op_read_at,
    .list = iso_op_list,
    .list_from = iso_op_list_from,
};

const vibeos_fs_ops_t *vibeos_iso9660_ops(void) {
    return &g_iso_ops;
}

/* ---- the storage scan's view of this driver (C7) -------------------------
 *
 * This file is the whole of what adding iso9660 cost: the scan used to name it
 * in a probe table of its own, with a mount wrapper and a member of
 * vibeos_volume_t for its state. Now it declares itself, the volume supplies
 * the state, and the order it is tried in is the number below. */
_Static_assert(sizeof(vibeos_iso9660_t) <= VIBEOS_FS_STATE_BYTES,
               "iso9660's state must fit the storage a volume supplies");

static int iso9660_driver_mount(vibeos_fsmount_t *out, vibeos_blockcache_t *bc,
                              uint64_t first_lba, uint64_t sectors, void *state)
{
    vibeos_iso9660_t *fs = (vibeos_iso9660_t *)state;

    if (fs == 0 || vibeos_iso9660_mount(fs, bc, first_lba) != 0) {
        return -1;
    }
    fs->part_sectors = sectors;   /* the authoritative bound (H-029) */
    return vibeos_fs_mount(out, vibeos_iso9660_ops(), fs, "iso9660");
}

/* The primary volume descriptor, at 2048-byte sector 16: the volume
 * identifier at 40 is the label, and blkid makes a UUID of the volume's
 * creation date at 813 - YYYYMMDDHHMMSSCC - written YYYY-MM-DD-HH-MM-SS-CC. */
static int iso9660_identify(vibeos_blockcache_t *bc, uint64_t first_lba, vibeos_volume_id_t *out)
{
    uint8_t s[VIBEOS_BLOCK_SIZE], t[VIBEOS_BLOCK_SIZE];
    uint32_t i, o = 0;

    if (vibeos_blockcache_read(bc, first_lba + 64u, s) != 0 ||
        vibeos_blockcache_read(bc, first_lba + 65u, t) != 0 || s[0] != 1u) {
        return -1;
    }
    vibeos_volid_text(out->label, sizeof(out->label), s + 40u, 32u);
    for (i = 0; i < 16u; i++) {
        uint8_t c = t[813u - 512u + i];

        if (c < '0' || c > '9') {
            out->uuid[0] = 0;
            return 0;   /* no date: no uuid */
        }
        if (i == 4u || i == 6u || i == 8u || i == 10u || i == 12u || i == 14u) {
            out->uuid[o++] = '-';
        }
        out->uuid[o++] = (char)c;
    }
    out->uuid[o] = 0;
    return 0;
}

static const vibeos_fs_driver_t g_iso9660_driver = {
    "iso9660", 0, iso9660_driver_mount, 0, 40u, iso9660_identify
};
VIBEOS_FS_DRIVER(g_iso9660_driver);

/* For a host test, which does not walk the linker section and registers the
 * drivers itself. A function rather than an exported object, so the
 * descriptor stays this file's own state. */
const vibeos_fs_driver_t *vibeos_iso9660_fs_driver(void)
{
    return &g_iso9660_driver;
}
