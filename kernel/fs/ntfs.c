/* SPDX-License-Identifier: GPL-3.0-or-later */
/* NTFS, read-only.
 *
 * Bounded on purpose, and what is past a bound is an error rather than an end:
 * returning some of a directory's entries, or a file's first extent, is worse
 * than returning none, because a caller cannot tell which case it got.
 * Compressed and encrypted files are named and not read.
 */

#include "vibeos/storage.h"
#include "vibeos/ntfs.h"
#include "vibeos/nt_upcase.h"
#include "vibeos/mbz.h"
#include "vibeos/abi_linux.h"

static uint16_t rd16(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t rd64(const uint8_t *p) {
    return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32);
}

#define NTFS_ATTR_LIST      0x20u
#define NTFS_ATTR_DATA      0x80u
#define NTFS_ATTR_INDEX_ROOT 0x90u
#define NTFS_ATTR_INDEX_ALLOCATION 0xA0u
#define NTFS_ATTR_BITMAP    0xB0u
#define NTFS_ATTR_END       0xFFFFFFFFu
#define NTFS_MFT_ROOT       5u          /* the root directory's record */
#define NTFS_FLAG_IN_USE    0x0001u
#define NTFS_FLAG_DIRECTORY 0x0002u
#define NTFS_ATTR_COMPRESSED 0x0001u    /* an attribute's own flags */
#define NTFS_ATTR_ENCRYPTED  0x4000u
/* A reference is a record's number and, above it, its sequence number. */
#define NTFS_REF_NUMBER     0x0000FFFFFFFFFFFFull
#define NTFS_ANY_EXTENT     (~0ull)

/* Every sector this driver reads comes through here, so this is where a read is
 * held to the volume (M-047). exFAT and ISO9660 were bounded by their partition
 * in H-029; NTFS was not even given a field to hold the bound, and the block
 * cache checks only the whole disk - so a run list pointing past the partition
 * read the neighbouring one's sectors through an ordinary open() and read().
 *
 * Two limits, the tighter one wins: the partition table's (storage.c sets it
 * after the mount) and the size the volume declares for itself, which covers a
 * volume mounted with no table. Checked as `count > limit - sector` after
 * `sector < limit`, never as a sum that can wrap. */
static int ntfs_read_sectors(vibeos_ntfs_t *fs, uint64_t sector, uint8_t *out,
                             uint32_t count) {
    uint64_t limit = fs->part_sectors;

    if (fs->vol_sectors != 0u && (limit == 0u || fs->vol_sectors < limit)) {
        limit = fs->vol_sectors;
    }
    if (limit != 0u && (sector >= limit || (uint64_t)count > limit - sector)) {
        vibeos_mbz_hit(VIBEOS_MBZ_NTFS_BAD_METADATA, sector);
        return -1;
    }
    /* One read of the cache, the misses one device command (#89). */
    return vibeos_blockcache_read_many(fs->cache, fs->part_lba + sector, out, count);
}

/* Undo the update sequence. Every sector of a record has its last two bytes
 * replaced by a sequence number; the originals live in an array at the start.
 * A reader that skips this gets two wrong bytes every 512, which corrupts
 * quietly rather than failing - so the sequence number is also verified, and a
 * record whose sectors do not all carry it is refused as torn. */
static int ntfs_apply_fixups(uint8_t *rec, uint32_t size, uint32_t sector_size) {
    uint16_t usa_off = rd16(rec + 4);
    uint16_t usa_count = rd16(rec + 6);
    uint16_t seq;
    uint32_t i;

    if (usa_count == 0u || usa_off + (uint32_t)usa_count * 2u > size) {
        vibeos_mbz_hit(VIBEOS_MBZ_NTFS_BAD_METADATA, usa_count);
        return -1;
    }
    /* The count includes the sequence number itself, so there is one entry per
     * sector plus one. */
    if ((uint32_t)(usa_count - 1u) * sector_size != size) {
        return -1;
    }
    seq = rd16(rec + usa_off);
    for (i = 1; i < usa_count; i++) {
        uint8_t *tail = rec + i * sector_size - 2u;
        if (rd16(tail) != seq) {
            vibeos_mbz_hit(VIBEOS_MBZ_NTFS_BAD_METADATA, i);   /* a torn record */
            return -1;   /* this sector was not written with the rest */
        }
        tail[0] = rec[usa_off + i * 2u];
        tail[1] = rec[usa_off + i * 2u + 1u];
    }
    return 0;
}

/* Find an attribute of a given type in a record. Returns a pointer into `rec`
 * or NULL. */
/* A $DATA attribute, after its own internal fields have been checked.
 *
 * `ntfs_find_attr` below bounds an attribute's *total* length inside the MFT
 * record, and nothing more. Every field inside the attribute - where the
 * resident value starts, how long it is, where the run list starts - came off
 * the volume and was used as it arrived.
 *
 * That is a hole a USB stick walks through. `kernel/fs/storage.c` tries NTFS
 * during filesystem recognition, so simply plugging in a crafted image reaches
 * this code with no privilege at all, and the resident read path copies from
 * `rec` - a four-kilobyte buffer on the *kernel stack* - straight into the
 * buffer a user `read()` supplied. A resident length the volume chose therefore
 * chose how much kernel stack to hand to a user process.
 *
 * The non-resident path had an unsigned subtraction on top: run-list offset
 * beyond the attribute length wrapped to a near-4-gigabyte run list.
 *
 * So the fields are extracted once, here, or the attribute is refused. A
 * refused attribute is a file that cannot be read; an unrefused one was a
 * kernel memory disclosure. */
typedef struct {
    int resident;
    uint64_t size;            /* the file's length as the volume states it */
    const uint8_t *value;     /* resident bytes, valid for value_len       */
    uint32_t value_len;
    const uint8_t *runs;      /* non-resident run list, valid for runs_len */
    uint32_t runs_len;
    uint32_t flags;
    uint64_t written;         /* how much of `size` was ever written       */
    uint64_t low, high;       /* the clusters of the attribute it maps     */
} ntfs_data_attr_t;

/* `attr` must have come from ntfs_find_attr against the same `rec`/`size`, so
 * its total length is already known to fit. Returns 0 on success. */
static int ntfs_data_attr(const uint8_t *rec, uint32_t size,
                          const uint8_t *attr, ntfs_data_attr_t *out) {
    uint32_t attr_len;
    uint32_t at;

    if (!rec || !attr || !out || attr < rec) {
        return -1;
    }
    at = (uint32_t)(attr - rec);
    /* Every bound here is `length > size - offset` once `offset <= size` is
     * known, never `offset + length > size`: the sum is 32-bit, and an
     * attribute length from the volume wraps it (H-011). A length of
     * 0xFFFFFFF0 at offset 64 summed to 48 and passed, and the resident value
     * checks below then trusted it - a value longer than the record was
     * accepted, and read_at copied the bytes after the record, which is a
     * local array on the kernel stack, to user space. */
    if (at > size || size - at < 8u) {
        return -1;
    }
    attr_len = rd32(attr + 4);
    if (attr_len < 0x10u || attr_len > size - at) {
        return -1;   /* find_attr promised this; not trusting it costs nothing */
    }

    out->resident = (attr[8] == 0u) ? 1 : 0;
    out->value = 0;
    out->value_len = 0;
    out->runs = 0;
    out->runs_len = 0;
    out->size = 0;
    out->flags = rd16(attr + 0x0C);
    out->written = 0;
    out->low = 0;
    out->high = ~0ull;

    if (out->resident) {
        uint32_t value_off, value_len;

        /* A resident attribute's header is 0x18 bytes: below that, the offset
         * and length fields being read are not part of the attribute. */
        if (attr_len < 0x18u) {
            return -1;
        }
        value_len = rd32(attr + 0x10);
        value_off = rd16(attr + 0x14);
        if (value_off < 0x18u || value_off > attr_len) {
            return -1;
        }
        if (value_len > attr_len - value_off) {
            return -1;   /* the value claims to run past its own attribute */
        }
        out->value = attr + value_off;
        out->value_len = value_len;
        out->size = value_len;
        return 0;
    }

    {
        uint32_t runs_off;

        /* A non-resident header is 0x40 bytes, and the real size lives at
         * 0x30 - so reading it at all requires the attribute to be that long.
         * It was read unconditionally before, which is an eight-byte read past
         * a short attribute and into whatever follows it in the record. */
        if (attr_len < 0x40u) {
            return -1;
        }
        runs_off = rd16(attr + 0x20);
        if (runs_off < 0x40u || runs_off >= attr_len) {
            /* The subtraction below was unsigned and unguarded: an offset past
             * the attribute produced a run list of nearly four gigabytes. */
            return -1;
        }
        out->runs = attr + runs_off;
        out->runs_len = attr_len - runs_off;
        out->size = rd64(attr + 0x30);
        out->written = rd64(attr + 0x38);
        out->low = rd64(attr + 0x10);
        out->high = rd64(attr + 0x18);
        return 0;
    }
}

static const uint8_t *ntfs_find_attr(const uint8_t *rec, uint32_t size, uint32_t type,
                                     uint64_t low) {
    uint32_t off = rd16(rec + 0x14);

    while (off <= size && size - off >= 8u) {
        const uint8_t *a = rec + off;
        uint32_t attr_type = rd32(a);
        uint32_t attr_len;

        if (attr_type == NTFS_ATTR_END) {
            return 0;
        }
        attr_len = rd32(a + 4);
        /* A zero or overlong length would loop forever or read past the
         * record; a corrupt record must end the walk. */
        if (attr_len < 8u || attr_len > size - off) {   /* not off + attr_len: it wraps (H-011) */
            vibeos_mbz_hit(VIBEOS_MBZ_NTFS_BAD_METADATA, attr_len);
            return 0;
        }
        /* A named $DATA is another stream - "Zone.Identifier" on whatever a
         * browser saved - and not the file. `low` picks one extent of an
         * attribute cut in several; a resident one begins at 0. */
        if (attr_type == type && attr_len >= 0x18u &&
            (type != NTFS_ATTR_DATA || a[9] == 0u) &&
            (low == NTFS_ANY_EXTENT || (a[8] == 0u ? 0u : rd64(a + 0x10)) == low)) {
            return a;
        }
        off += attr_len;
    }
    return 0;
}

/* Where cluster `vcn` of the master file table is, from the map the mount
 * made of the table's own runs. */
static int64_t ntfs_mft_lcn(const vibeos_ntfs_t *fs, uint64_t vcn) {
    uint32_t i;

    for (i = 0; i < fs->mft_runs; i++) {
        if (vcn >= fs->mft_map[i].vcn && vcn - fs->mft_map[i].vcn < fs->mft_map[i].len) {
            return (int64_t)(fs->mft_map[i].lcn + (vcn - fs->mft_map[i].vcn));
        }
    }
    return -1;
}

/* Read one master file table record, fixups applied. The table is a file and
 * is as fragmented as one: a record is found through the table's runs, piece
 * by piece, never by counting from its first cluster (M-248). */
static int ntfs_read_record(vibeos_ntfs_t *fs, uint64_t number, uint8_t *out) {
    uint64_t byte = number * fs->mft_record_bytes;   /* 48 bits by at most 4096 */
    uint32_t done = 0;

    if (fs->mft_record_bytes > VIBEOS_NTFS_MFT_RECORD_MAX || number > NTFS_REF_NUMBER) {
        return -1;
    }
    while (done < fs->mft_record_bytes) {
        uint64_t pos = byte + done;
        uint32_t within = (uint32_t)(pos % fs->cluster_bytes);
        uint32_t n = fs->cluster_bytes - within;
        int64_t lcn = ntfs_mft_lcn(fs, pos / fs->cluster_bytes);

        if (n > fs->mft_record_bytes - done) {
            n = fs->mft_record_bytes - done;
        }
        if (lcn < 0) {
            vibeos_mbz_hit(VIBEOS_MBZ_NTFS_BAD_METADATA, number);
            return -1;   /* past the table, or past what the mount could map */
        }
        if (ntfs_read_sectors(fs, (uint64_t)lcn * fs->sectors_per_cluster + within / fs->bytes_per_sector,
                              out + done, n / fs->bytes_per_sector) != 0) {
            return -1;
        }
        done += n;
    }
    if (out[0] != 'F' || out[1] != 'I' || out[2] != 'L' || out[3] != 'E') {
        return -1;
    }
    if (ntfs_apply_fixups(out, fs->mft_record_bytes, fs->bytes_per_sector) != 0) {
        return -1;
    }
    /* A record nobody uses still holds the file that did, and one that says it
     * is another's was read from the wrong place (M-248). The number is there
     * since NTFS 3.1, whose fixup array starts after it. */
    if (!(rd16(out + 22) & NTFS_FLAG_IN_USE) ||
        (rd16(out + 4) >= 0x30u && rd32(out + 0x2C) != (uint32_t)number)) {
        vibeos_mbz_hit(VIBEOS_MBZ_NTFS_BAD_METADATA, number);
        return -1;
    }
    return 0;
}

/* The record a reference names, into fs->rec. A reference carries the
 * record's sequence number, which changes each time the record is given to
 * another file: a stale one names a file that is gone (M-248). */
static int ntfs_read_base(vibeos_ntfs_t *fs, uint64_t ref) {
    uint32_t seq = (uint32_t)(ref >> 48);

    if (ntfs_read_record(fs, ref & NTFS_REF_NUMBER, fs->rec) != 0) {
        return -1;
    }
    if (seq != 0u && seq != rd16(fs->rec + 0x10)) {
        vibeos_mbz_hit(VIBEOS_MBZ_NTFS_BAD_METADATA, ref);
        return -1;
    }
    return 0;
}

/* A run list entry: a length and a starting cluster, both variable width, with
 * the start stored as a signed delta from the previous run. Sparse runs have
 * no start at all. */
typedef struct {
    uint64_t length;      /* in clusters */
    int64_t start;        /* absolute cluster, or 0 when sparse */
    int sparse;
} ntfs_run_t;

/* Decode the run at `*off`, advancing it. Returns 0 at the end of the list. */
static int ntfs_next_run(const uint8_t *runs, uint32_t len, uint32_t *off,
                         int64_t *prev_start, ntfs_run_t *out) {
    uint8_t header;
    uint32_t len_size, off_size, i;
    uint64_t run_len = 0;
    uint64_t run_off = 0;

    if (*off >= len) {
        return 0;
    }
    header = runs[*off];
    if (header == 0u) {
        return 0;   /* the list ends with a zero byte */
    }
    len_size = header & 0x0Fu;
    off_size = (header >> 4) & 0x0Fu;
    /* Each field is at most eight bytes: a 64-bit value holds no more, and the
     * header nibbles allow fifteen. Shifting a ninth byte by 8 * i is past the
     * width of the type, which is undefined (M-010). */
    if (len_size == 0u || len_size > 8u || off_size > 8u ||
        *off + 1u + len_size + off_size > len) {
        return 0;
    }
    for (i = 0; i < len_size; i++) {
        run_len |= (uint64_t)runs[*off + 1u + i] << (8u * i);
    }
    if (off_size == 0u) {
        /* No offset field: the run is sparse, a hole in the file. Treating it
         * as "starts at cluster zero" reads the boot sector into the middle of
         * the file. */
        out->sparse = 1;
        out->start = 0;
    } else {
        for (i = 0; i < off_size; i++) {
            run_off |= (uint64_t)runs[*off + 1u + len_size + i] << (8u * i);
        }
        /* The offset is signed and stored in as few bytes as it fits, so the
         * sign bit is the top bit of the last byte, not of a 64-bit word.
         * Extended in unsigned arithmetic: `(int64_t)1 << 64` at the largest
         * legal size was undefined, and so was shifting a byte into the sign
         * bit of an int64_t (M-010). An eight-byte field needs no extension. */
        if (off_size < 8u && (runs[*off + 1u + len_size + off_size - 1u] & 0x80u)) {
            run_off |= ~0ull << (8u * off_size);
        }
        /* The running start, also unsigned: a signed sum of volume-supplied
         * deltas can overflow, and a signed overflow is undefined. */
        *prev_start = (int64_t)((uint64_t)*prev_start + run_off);
        out->sparse = 0;
        out->start = *prev_start;
    }
    out->length = run_len;
    *off += 1u + len_size + off_size;
    return 1;
}

/* Where a walk down a run list stands: after the run `run`, which begins at
 * the file's cluster `seen`; `off` and `prev` are the decoder's. `have` is 0
 * before the first run. */
typedef struct {
    uint32_t off;
    int64_t prev;
    uint64_t seen;
    ntfs_run_t run;
    int have;
} ntfs_cursor_t;

/* Where in the volume a file's cluster `vcn` lives. Returns 0 when the file has
 * no such cluster, and sets `*sparse` when it is a hole. From the cursor when
 * it is at or before `vcn` - a read moves forwards - and from the first run
 * otherwise; the cursor is left on the run that answered. */
static int64_t ntfs_map_vcn(const uint8_t *runs, uint32_t runs_len, uint64_t vcn,
                            int *sparse, ntfs_cursor_t *cur) {
    ntfs_cursor_t c;

    if (cur->have && vcn >= cur->seen) {
        c = *cur;
    } else {
        c.off = 0;
        c.prev = 0;
        c.seen = 0;
        c.have = 0;
    }
    for (;;) {
        if (!c.have) {
            if (!ntfs_next_run(runs, runs_len, &c.off, &c.prev, &c.run)) {
                return -1;
            }
            c.have = 1;
        }
        /* vcn >= seen here, so the difference is exact; `vcn < seen + length`
         * wrapped on a crafted length (the review's second NTFS candidate). */
        if (vcn - c.seen < c.run.length) {
            *cur = c;
            *sparse = c.run.sparse;
            return c.run.sparse ? 0 : (int64_t)((uint64_t)c.run.start + (vcn - c.seen));
        }
        if (c.run.length > ~0ull - c.seen) {
            return -1;   /* a run list longer than any volume */
        }
        c.seen += c.run.length;
        c.have = 0;
    }
}

/* The cursor the last read of record `id` left, if nobody is storing one. */
static void ntfs_cursor_load(vibeos_ntfs_t *fs, uint64_t id, ntfs_cursor_t *c) {
    uint32_t s1 = __atomic_load_n(&fs->cur_seq, __ATOMIC_ACQUIRE);

    c->have = 0;
    if ((s1 & 1u) != 0u || __atomic_load_n(&fs->cur_id, __ATOMIC_RELAXED) != id || id == 0u) {
        return;
    }
    c->off = __atomic_load_n(&fs->cur_off, __ATOMIC_RELAXED);
    c->prev = __atomic_load_n(&fs->cur_prev, __ATOMIC_RELAXED);
    c->seen = __atomic_load_n(&fs->cur_seen, __ATOMIC_RELAXED);
    c->run.length = __atomic_load_n(&fs->cur_len, __ATOMIC_RELAXED);
    c->run.start = __atomic_load_n(&fs->cur_start, __ATOMIC_RELAXED);
    c->run.sparse = (int)__atomic_load_n(&fs->cur_sparse, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    c->have = s1 == __atomic_load_n(&fs->cur_seq, __ATOMIC_RELAXED);
}

static void ntfs_cursor_store(vibeos_ntfs_t *fs, uint64_t id, const ntfs_cursor_t *c) {
    uint32_t s = __atomic_load_n(&fs->cur_seq, __ATOMIC_RELAXED);

    if (!c->have || (s & 1u) != 0u ||
        !__atomic_compare_exchange_n(&fs->cur_seq, &s, s + 1u, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
        return;
    }
    __atomic_store_n(&fs->cur_id, id, __ATOMIC_RELAXED);
    __atomic_store_n(&fs->cur_off, c->off, __ATOMIC_RELAXED);
    __atomic_store_n(&fs->cur_prev, c->prev, __ATOMIC_RELAXED);
    __atomic_store_n(&fs->cur_seen, c->seen, __ATOMIC_RELAXED);
    __atomic_store_n(&fs->cur_len, c->run.length, __ATOMIC_RELAXED);
    __atomic_store_n(&fs->cur_start, c->run.start, __ATOMIC_RELAXED);
    __atomic_store_n(&fs->cur_sparse, (uint32_t)c->run.sparse, __ATOMIC_RELAXED);
    __atomic_store_n(&fs->cur_seq, s + 2u, __ATOMIC_RELEASE);
}

/* $ATTRIBUTE_LIST, into fs->list; its length, or -1. */
static int ntfs_load_list(vibeos_ntfs_t *fs, const uint8_t *attr) {
    ntfs_data_attr_t d;
    ntfs_cursor_t cur;
    uint32_t done = 0, i;

    if (ntfs_data_attr(fs->rec, fs->mft_record_bytes, attr, &d) != 0 ||
        d.size > sizeof(fs->list)) {
        vibeos_mbz_hit(VIBEOS_MBZ_NTFS_BAD_METADATA, NTFS_ATTR_LIST);
        return -1;
    }
    if (d.resident) {
        for (i = 0; i < d.value_len; i++) {
            fs->list[i] = d.value[i];
        }
        return (int)d.value_len;
    }
    cur.have = 0;
    while (done < d.size) {
        uint32_t within = done % fs->cluster_bytes;
        uint32_t n = fs->cluster_bytes - within;
        uint32_t room = (uint32_t)sizeof(fs->list) - done;
        int sparse = 0;
        int64_t lcn = ntfs_map_vcn(d.runs, d.runs_len, done / fs->cluster_bytes, &sparse, &cur);

        if (n > room) {
            n = room;
        }
        if (lcn < 0 || sparse ||
            ntfs_read_sectors(fs, (uint64_t)lcn * fs->sectors_per_cluster + within / fs->bytes_per_sector,
                              fs->list + done, n / fs->bytes_per_sector) != 0) {
            return -1;
        }
        done += n;
    }
    return (int)d.size;
}

/* The extent of attribute `type` that holds cluster `vcn` of it, of the file
 * whose record is in fs->rec: 1 and `out`, 0 when there is none, -1 when what
 * is there cannot be believed.
 *
 * A file whose attributes outgrew its record keeps them in other records, and
 * $ATTRIBUTE_LIST says which holds what: without it a fragmented file ended
 * at its first extent, or had no contents at all (M-248). `out` points into
 * fs->rec or fs->ext, so it is good until the next call. */
static int ntfs_attr_at(vibeos_ntfs_t *fs, uint32_t type, uint64_t vcn, ntfs_data_attr_t *out) {
    const uint8_t *list = ntfs_find_attr(fs->rec, fs->mft_record_bytes, NTFS_ATTR_LIST,
                                         NTFS_ANY_EXTENT);
    const uint8_t *rec = fs->rec;
    const uint8_t *attr;
    uint64_t best_low = 0, best_ref = 0;
    int len, found = 0;
    uint32_t off = 0;

    if (!list) {
        attr = ntfs_find_attr(rec, fs->mft_record_bytes, type, NTFS_ANY_EXTENT);
        if (!attr) {
            return 0;
        }
        if (ntfs_data_attr(rec, fs->mft_record_bytes, attr, out) != 0 || out->low != 0u) {
            return -1;
        }
        out->high = ~0ull;   /* all of it: the run list's own end is the end */
        return 1;
    }
    len = ntfs_load_list(fs, list);
    if (len < 0) {
        return -1;
    }
    while ((uint32_t)len - off >= 0x1Au) {
        const uint8_t *e = fs->list + off;
        uint32_t elen = rd16(e + 4);

        if (elen < 0x1Au || elen > (uint32_t)len - off) {
            vibeos_mbz_hit(VIBEOS_MBZ_NTFS_BAD_METADATA, elen);
            return -1;
        }
        if (rd32(e) == type && (type != NTFS_ATTR_DATA || e[6] == 0u) &&
            rd64(e + 8) <= vcn && (!found || rd64(e + 8) > best_low)) {
            best_low = rd64(e + 8);
            best_ref = rd64(e + 16);
            found = 1;
        }
        off += elen;
    }
    if (!found) {
        return 0;
    }
    if ((best_ref & NTFS_REF_NUMBER) != fs->rec_number) {
        /* The other record says whose it is: one that belongs to another file
         * would give this one that file's clusters. */
        if (ntfs_read_record(fs, best_ref & NTFS_REF_NUMBER, fs->ext) != 0 ||
            (rd64(fs->ext + 0x20) & NTFS_REF_NUMBER) != fs->rec_number) {
            vibeos_mbz_hit(VIBEOS_MBZ_NTFS_BAD_METADATA, best_ref);
            return -1;
        }
        rec = fs->ext;
    }
    attr = ntfs_find_attr(rec, fs->mft_record_bytes, type, best_low);
    if (!attr || ntfs_data_attr(rec, fs->mft_record_bytes, attr, out) != 0) {
        vibeos_mbz_hit(VIBEOS_MBZ_NTFS_BAD_METADATA, best_ref);
        return -1;
    }
    return 1;
}

/* The master file table's own runs, from its record 0. Its first cluster is
 * in the boot sector, which is enough to read that record and no more. */
static int ntfs_map_mft(vibeos_ntfs_t *fs) {
    ntfs_data_attr_t a;
    uint64_t vcn = 0;

    fs->mft_map[0].vcn = 0;
    fs->mft_map[0].lcn = fs->mft_lcn;
    fs->mft_map[0].len = (fs->mft_record_bytes + fs->cluster_bytes - 1u) / fs->cluster_bytes;
    fs->mft_runs = 1;
    fs->rec_number = 0;
    if (ntfs_read_record(fs, 0, fs->rec) != 0) {
        return -1;
    }
    for (;;) {
        uint32_t off = 0;
        int64_t prev = 0;
        uint64_t before = vcn;
        ntfs_run_t run;
        int r = ntfs_attr_at(fs, NTFS_ATTR_DATA, vcn, &a);

        if (r < 0 || (r == 0 && vcn == 0u) || (r > 0 && a.resident)) {
            return -1;
        }
        if (r == 0 || a.low != vcn) {
            return 0;    /* the extent after the last is the last again */
        }
        if (vcn == 0u) {
            fs->mft_runs = 0;
        }
        while (ntfs_next_run(a.runs, a.runs_len, &off, &prev, &run)) {
            if (run.sparse || run.length == 0u || run.length > ~0ull - vcn) {
                return -1;
            }
            /* More pieces than the map holds: the records in the rest are
             * refused one by one, not read from the wrong place. */
            if (fs->mft_runs == VIBEOS_NTFS_MFT_RUNS_MAX) {
                return 0;
            }
            fs->mft_map[fs->mft_runs].vcn = vcn;
            fs->mft_map[fs->mft_runs].lcn = (uint64_t)run.start;
            fs->mft_map[fs->mft_runs].len = run.length;
            fs->mft_runs++;
            vcn += run.length;
        }
        if (vcn == before) {
            return -1;
        }
    }
}

int vibeos_ntfs_mount(vibeos_ntfs_t *fs, vibeos_blockcache_t *cache,
                      uint64_t part_lba) {
    uint8_t sec[VIBEOS_BLOCK_SIZE];
    int8_t clusters_per_record;

    if (!fs || !cache) {
        return -1;
    }
    fs->cache = cache;
    fs->part_lba = part_lba;
    fs->part_sectors = 0;   /* storage.c sets it from the partition table */
    fs->vol_sectors = 0;
    fs->mounted = 0;
    fs->cur_id = 0;
    fs->cur_seq = 0;

    if (vibeos_blockcache_read(cache, part_lba, sec) != 0) {
        return -1;
    }
    if (sec[3] != 'N' || sec[4] != 'T' || sec[5] != 'F' || sec[6] != 'S' ||
        sec[7] != ' ' || sec[8] != ' ' || sec[9] != ' ' || sec[10] != ' ') {
        return -1;
    }
    fs->bytes_per_sector = rd16(sec + 11);
    fs->sectors_per_cluster = sec[13];
    if (fs->bytes_per_sector != VIBEOS_BLOCK_SIZE) {
        return -1;   /* the block cache serves 512-byte sectors */
    }
    /* Up to 128 as it stands, past that a power of two: 0xF4 is 2^12 sectors,
     * the 2 MiB that is NTFS's largest. Anything over 4 KiB was refused, and
     * Windows formats a large volume with 8 to 64 KiB (M-246). */
    if (fs->sectors_per_cluster >= 0xF4u) {
        fs->sectors_per_cluster = 1u << (256u - fs->sectors_per_cluster);
    }
    if (fs->sectors_per_cluster == 0u ||
        (fs->sectors_per_cluster & (fs->sectors_per_cluster - 1u)) != 0u) {
        return -1;
    }
    fs->cluster_bytes = fs->bytes_per_sector * fs->sectors_per_cluster;
    fs->mft_lcn = rd64(sec + 0x30);
    /* The volume's own size. The count excludes the backup boot sector, which
     * sits in the volume's last sector - so the volume is one sector more. 0
     * means the field was not set, and then only the partition bounds it. */
    fs->vol_sectors = rd64(sec + 0x28);
    if (fs->vol_sectors != 0u && fs->vol_sectors != ~0ull) {
        fs->vol_sectors += 1u;
    }

    /* A positive value counts clusters per record; a negative one is a power
     * of two in bytes. Reading it as unsigned gives 246 clusters per record
     * for the ordinary 1 KiB case, which is not a subtle error but does not
     * announce itself either. */
    clusters_per_record = (int8_t)sec[0x40];
    if (clusters_per_record > 0) {
        fs->mft_record_bytes = (uint32_t)clusters_per_record * fs->cluster_bytes;
    } else if (clusters_per_record >= -31 && clusters_per_record <= -9) {
        fs->mft_record_bytes = 1u << (uint32_t)(-clusters_per_record);
    } else {
        return -1;
    }
    if (fs->mft_record_bytes < fs->bytes_per_sector ||
        fs->mft_record_bytes > VIBEOS_NTFS_MFT_RECORD_MAX ||
        (fs->mft_record_bytes % fs->bytes_per_sector) != 0u) {
        return -1;
    }
    if (ntfs_map_mft(fs) != 0) {
        return -1;
    }
    fs->mounted = 1;
    return 0;
}

/* ---- name handling --------------------------------------------------------*/

/* The next character of a UTF-16 name as UTF-8, and its length (M-249, as
 * exFAT's in M-245): every one outside ASCII used to be '?' in a listing and
 * unequal to anything in a lookup. Half a surrogate pair is not a character. */
static uint32_t ntfs_name_next(const uint8_t *utf16, uint32_t chars, uint32_t *at, uint8_t u8[4]) {
    uint32_t cp = rd16(utf16 + (*at)++ * 2u);

    if (cp >= 0xD800u && cp < 0xE000u) {
        uint32_t lo = *at < chars ? rd16(utf16 + *at * 2u) : 0u;

        if (cp < 0xDC00u && lo >= 0xDC00u && lo < 0xE000u) {
            cp = 0x10000u + ((cp - 0xD800u) << 10) + (lo - 0xDC00u);
            (*at)++;
        } else {
            cp = '?';
        }
    }
    if (cp < 0x80u) {
        u8[0] = (uint8_t)cp;
        return 1;
    }
    if (cp < 0x800u) {
        u8[0] = (uint8_t)(0xC0u | (cp >> 6));
        u8[1] = (uint8_t)(0x80u | (cp & 0x3Fu));
        return 2;
    }
    if (cp < 0x10000u) {
        u8[0] = (uint8_t)(0xE0u | (cp >> 12));
        u8[1] = (uint8_t)(0x80u | ((cp >> 6) & 0x3Fu));
        u8[2] = (uint8_t)(0x80u | (cp & 0x3Fu));
        return 3;
    }
    u8[0] = (uint8_t)(0xF0u | (cp >> 18));
    u8[1] = (uint8_t)(0x80u | ((cp >> 12) & 0x3Fu));
    u8[2] = (uint8_t)(0x80u | ((cp >> 6) & 0x3Fu));
    u8[3] = (uint8_t)(0x80u | (cp & 0x3Fu));
    return 4;
}

/* The character a UTF-8 name goes on with, folded to upper case: by Windows'
 * own table, which is the one Windows writes to a volume's $UpCase, and so for
 * more than ASCII (M-249). Past the 16-bit characters there is no case. */
static uint32_t ntfs_folded(const uint8_t *s, uint32_t len, uint32_t *at) {
    uint32_t c = s[(*at)++], more = c >= 0xF0u ? 3u : c >= 0xE0u ? 2u : c >= 0xC0u ? 1u : 0u;

    if (more != 0u) {
        c &= 0x3Fu >> more;
        while (more-- != 0u && *at < len && (s[*at] & 0xC0u) == 0x80u) {
            c = (c << 6) | (s[(*at)++] & 0x3Fu);
        }
    }
    return c < 0x10000u ? vibeos_nt_upcase((uint16_t)c) : c;
}

static int ntfs_name_eq(const uint8_t *utf16, uint32_t chars,
                        const char *want, uint32_t want_len) {
    uint32_t i = 0, pos = 0;

    while (i < chars && pos < want_len) {
        uint8_t u8[4];
        uint32_t m = ntfs_name_next(utf16, chars, &i, u8), k = 0;

        if (ntfs_folded(u8, m, &k) != ntfs_folded((const uint8_t *)want, want_len, &pos)) {
            return 0;
        }
    }
    return i == chars && pos == want_len;
}

/* ---- directories ----------------------------------------------------------*/

/* Walk one node of a directory index.
 *
 * `base` is the index header; entries start at its first-entry offset,
 * measured from the header. That is true of the resident index root and of an
 * INDX block alike, which is why this is a function rather than two copies of
 * a loop.
 *
 * Returns 1 when found, 0 when this node did not contain it, -1 when the node
 * is malformed. `seen` is carried across nodes so that listing by index runs
 * over a whole directory rather than restarting in each node.
 */
static int ntfs_index_walk(const uint8_t *base, uint32_t value_len,
                           const char *want, uint32_t want_len,
                           uint32_t want_index, uint32_t *seen,
                           uint64_t *out_ref, char *out_name, uint32_t name_cap,
                           uint64_t *out_size, int *out_is_dir, uint32_t *from) {
    uint32_t off;

    if (value_len < 16u) {
        return -1;
    }
    /* From the header, not from the attribute value. The first version of this
     * refactor kept the `16u +` that belonged to the old root-relative form
     * and then read the first-entry offset from base + 16 as well - wrong
     * twice, and the existing host test said so on the first run. Which is the
     * argument for having had it. */
    off = rd32(base);
    {
        uint32_t used = rd32(base + 4);
        if (used >= 16u && used <= value_len) {
            value_len = used;   /* the header knows better than the caller */
        }
    }
    /* A first entry that cannot fit in the node is a malformed node, said as
     * such - not a node that happens to hold nothing, which is what the loop
     * below would otherwise conclude in silence. */
    if (off > value_len || value_len - off < 16u) {
        vibeos_mbz_hit(VIBEOS_MBZ_NTFS_BAD_METADATA, off);
        return -1;
    }
    /* Every bound below is `need > len - off` after `off <= len`, never
     * `off + need > len` (M-048). `off` starts as a volume-controlled field:
     * within sixteen of 2^32 the sum wraps to a small number, the check passes,
     * and the entry is read from four gigabytes past the node. This walker
     * serves the resident root and every INDX block, so both had it - M-039
     * bounded the root's value, not the offsets inside it. */
    while (off <= value_len && value_len - off >= 16u) {
        const uint8_t *entry = base + off;
        uint16_t entry_len = rd16(entry + 8);
        uint32_t flags = rd32(entry + 12);
        uint8_t name_chars;

        if (entry_len < 16u || entry_len > value_len - off) {
            vibeos_mbz_hit(VIBEOS_MBZ_NTFS_BAD_METADATA, entry_len);
            return -1;
        }
        /* Bit 1 marks the end entry, which has no name. */
        if (flags & 0x02u) {
            break;
        }
        /* The key is the entry's own: bounded by the length it declares, not
         * by the node. Against the node, an entry too short for its name
         * borrowed the next entry's bytes for it, and a lookup of the next
         * entry's name returned this one's reference (issue #160).
         * entry_len <= value_len - off was checked above. */
        if (entry_len < 82u) {
            vibeos_mbz_hit(VIBEOS_MBZ_NTFS_BAD_METADATA, off);
            return -1;
        }
        name_chars = entry[80];
        if ((uint32_t)name_chars * 2u > (uint32_t)entry_len - 82u) {
            vibeos_mbz_hit(VIBEOS_MBZ_NTFS_BAD_METADATA, name_chars);
            return -1;
        }
        {
            uint64_t ref = rd64(entry);   /* with its sequence number */
            const uint8_t *name = entry + 82;
            uint64_t fsize = rd64(entry + 64);
            int is_dir = (rd32(entry + 72) & 0x10000000u) ? 1 : 0;

            /* Every directory also lists a short-name duplicate of each entry,
             * and reporting both would show every file twice. Names in the
             * DOS-only namespace are marked in the byte after the length. */
            if (entry[81] == 2u) {
                off += entry_len;
                continue;
            }
            if (want) {
                if (ntfs_name_eq(name, name_chars, want, want_len)) {
                    *out_ref = ref;
                    return 1;
                }
            } else if (from ? off >= *from : *seen == want_index) {
                uint32_t i = 0, pos = 0;

                while (i < name_chars) {
                    uint8_t u8[4];
                    uint32_t m = ntfs_name_next(name, name_chars, &i, u8), k;

                    if (m >= name_cap - pos) {
                        break;   /* never half a character */
                    }
                    for (k = 0; k < m; k++) {
                        out_name[pos++] = (char)u8[k];
                    }
                }
                out_name[pos] = 0;
                if (out_size) {
                    *out_size = fsize;
                }
                if (out_is_dir) {
                    *out_is_dir = is_dir;
                }
                *out_ref = ref;
                if (from) {
                    *from = off + entry_len;
                }
                return 1;
            } else {
                (*seen)++;
            }
        }
        off += entry_len;
    }
    return 0;
}

/* How many index blocks one directory may have.
 *
 * A bound rather than trust: a run list that loops, or one this reader has
 * misparsed, would otherwise walk forever inside a filesystem call. 65536
 * blocks of 4 KiB is a 256 MiB directory; one past it is an error.
 */
#define NTFS_MAX_INDEX_BLOCKS 65536u

/* `len` bytes at `at` of attribute `type`, whose extent `a` is one of; whole
 * sectors, and `a` and `cur` move on with it. 0, or -1. */
static int ntfs_attr_bytes(vibeos_ntfs_t *fs, uint32_t type, ntfs_data_attr_t *a, ntfs_cursor_t *cur,
                           uint64_t at, uint8_t *out, uint32_t len) {
    uint32_t done = 0;

    while (done < len) {
        uint64_t vcn = (at + done) / fs->cluster_bytes;
        uint32_t within = (uint32_t)((at + done) % fs->cluster_bytes);
        uint32_t n = fs->cluster_bytes - within;
        int sparse = 0;
        int64_t lcn;

        if (vcn > a->high) {
            if (ntfs_attr_at(fs, type, vcn, a) != 1 || a->resident) {
                return -1;
            }
            cur->have = 0;
        }
        if (n > len - done) {
            n = len - done;
        }
        lcn = vcn < a->low ? -1 : ntfs_map_vcn(a->runs, a->runs_len, vcn - a->low, &sparse, cur);
        if (lcn < 0 || sparse ||
            ntfs_read_sectors(fs, (uint64_t)lcn * fs->sectors_per_cluster + within / fs->bytes_per_sector,
                              out + done, n / fs->bytes_per_sector) != 0) {
            return -1;      /* an index has no holes, and no block past its runs */
        }
        done += n;
    }
    return 0;
}

/* Index blocks one fs->bitmap says of. */
#define NTFS_BITMAP_BLOCKS (VIBEOS_NTFS_INDEX_BLOCK_MAX * 8u)

/* The `piece`-th part of the directory's $BITMAP into fs->bitmap: 1, 0 when it
 * has none, -1. A block Windows freed keeps its entries and its "INDX", and
 * was listed with files deleted since (M-249). What the bitmap does not reach
 * is not in use. */
static int ntfs_index_bitmap(vibeos_ntfs_t *fs, uint64_t piece) {
    const uint64_t at = piece * VIBEOS_NTFS_INDEX_BLOCK_MAX;
    ntfs_data_attr_t b;
    ntfs_cursor_t cur;
    uint32_t i, n = VIBEOS_NTFS_INDEX_BLOCK_MAX;
    int r = ntfs_attr_at(fs, NTFS_ATTR_BITMAP, 0, &b);

    if (r <= 0) {
        return r;
    }
    for (i = 0; i < VIBEOS_NTFS_INDEX_BLOCK_MAX; i++) {
        fs->bitmap[i] = 0;
    }
    if (b.resident) {
        for (i = 0; i < n && at + i < b.value_len; i++) {
            fs->bitmap[i] = b.value[at + i];
        }
        return 1;
    }
    if (at >= b.size) {
        return 1;
    }
    if (b.size - at < n) {
        n = (uint32_t)(b.size - at);
    }
    cur.have = 0;
    if (ntfs_attr_bytes(fs, NTFS_ATTR_BITMAP, &b, &cur, at, fs->bitmap,
                        (n + fs->bytes_per_sector - 1u) / fs->bytes_per_sector * fs->bytes_per_sector) != 0) {
        return -1;
    }
    for (i = n; i < VIBEOS_NTFS_INDEX_BLOCK_MAX; i++) {
        fs->bitmap[i] = 0;
    }
    return 1;
}

/* `want` against an entry's name in the order a directory is kept in: UTF-16
 * units, each folded. Below, at or above zero.
 *
 * The order is that of the volume's own case table, and this driver folds by
 * Windows' (ntfs_folded). They agree on ASCII; a volume another tool made may
 * carry another table for the rest, so an order that rests on a character past
 * ASCII sets *doubt. */
static int ntfs_collate(const uint16_t *want, uint32_t want_chars, const uint8_t *name, uint32_t chars,
                        int *doubt) {
    uint32_t i;

    for (i = 0; i < want_chars && i < chars; i++) {
        uint16_t n = rd16(name + i * 2u);
        uint16_t a = vibeos_nt_upcase(want[i]), b = vibeos_nt_upcase(n);

        if (want[i] != n && (want[i] >= 0x80u || n >= 0x80u)) {
            *doubt = 1;
        }
        if (a != b) {
            return a < b ? -1 : 1;
        }
    }
    return want_chars == chars ? 0 : want_chars < chars ? -1 : 1;
}

/* One node of a lookup: 1 and *out_ref when the name is in it, 2 and *child when
 * it can only be below, 0 when it is nowhere, -1 when this cannot say. The
 * bounds are ntfs_index_walk's, which says what each is for; a node that breaks
 * one is left to it, to be counted. */
static int ntfs_index_step(const uint8_t *base, uint32_t value_len, const uint16_t *want, uint32_t want_chars,
                           uint64_t *out_ref, uint64_t *child) {
    uint32_t off = rd32(base), used = rd32(base + 4);
    int doubt = 0;

    if (used >= 16u && used <= value_len) {
        value_len = used;
    }
    while (off <= value_len && value_len - off >= 16u) {
        const uint8_t *entry = base + off;
        uint32_t entry_len = rd16(entry + 8), flags = rd32(entry + 12);
        int order = -1;

        if (entry_len < 16u || entry_len > value_len - off) {
            return -1;
        }
        if (!(flags & 0x02u)) {
            if (entry_len < 82u || (uint32_t)entry[80] * 2u > entry_len - 82u) {
                return -1;
            }
            order = ntfs_collate(want, want_chars, entry + 82, entry[80], &doubt);
        }
        if (order == 0) {
            if (entry[81] == 2u) {
                return -1;      /* a short name, which is not looked up by */
            }
            *out_ref = rd64(entry);
            return 1;
        }
        if (order < 0) {
            if (doubt) {
                return -1;
            }
            if (!(flags & 0x01u)) {
                return 0;
            }
            if (entry_len < 24u) {
                return -1;
            }
            *child = rd64(entry + entry_len - 8u);
            return 2;
        }
        off += entry_len;
    }
    return -1;      /* no end entry */
}

/* Look a name up by the directory's tree: 1 and *out_ref, 0 when it is not there,
 * -1 when the tree does not say - it is small, or odd, or the order is in doubt -
 * and every block has to be read (#114). */
#define NTFS_INDEX_DEPTH 16u

static int ntfs_index_seek(vibeos_ntfs_t *fs, const char *name, uint32_t len, uint64_t *out_ref) {
    uint16_t want[255];
    uint32_t chars = 0, at = 0, block_bytes, vcn_bytes, depth;
    uint64_t child = 0;
    ntfs_data_attr_t a;
    int r;

    while (at < len) {
        uint32_t c = (uint8_t)name[at++], more = c >= 0xF0u ? 3u : c >= 0xE0u ? 2u : c >= 0xC0u ? 1u : 0u;

        if (c >= 0x80u && more == 0u) {
            return -1;
        }
        if (more != 0u) {
            c &= 0x3Fu >> more;
            while (more-- != 0u) {
                if (at >= len || ((uint8_t)name[at] & 0xC0u) != 0x80u) {
                    return -1;
                }
                c = (c << 6) | ((uint8_t)name[at++] & 0x3Fu);
            }
        }
        if (chars + 2u > 255u) {
            return -1;
        }
        if (c >= 0x10000u) {
            c -= 0x10000u;
            want[chars++] = (uint16_t)(0xD800u | (c >> 10 & 0x3FFu));
            c = 0xDC00u | (c & 0x3FFu);
        }
        want[chars++] = (uint16_t)c;
    }
    /* Only an index whose root says it has nodes below it. */
    if (ntfs_attr_at(fs, NTFS_ATTR_INDEX_ROOT, 0, &a) != 1 || !a.resident || a.value_len < 32u ||
        !(a.value[16 + 12] & 1u)) {
        return -1;
    }
    block_bytes = rd32(a.value + 8);
    if (block_bytes == 0u || block_bytes > VIBEOS_NTFS_INDEX_BLOCK_MAX || block_bytes % fs->bytes_per_sector != 0u) {
        return -1;
    }
    r = ntfs_index_step(a.value + 16, a.value_len - 16u, want, chars, out_ref, &child);
    /* A child is numbered in clusters, or in 512 bytes when a block is smaller
     * than a cluster. */
    vcn_bytes = block_bytes < fs->cluster_bytes ? 512u : fs->cluster_bytes;
    for (depth = 0; r == 2 && depth < NTFS_INDEX_DEPTH; depth++) {
        ntfs_cursor_t cur;
        uint64_t pos;

        if (child > (uint64_t)NTFS_MAX_INDEX_BLOCKS * block_bytes / vcn_bytes) {
            return -1;
        }
        pos = child * vcn_bytes;
        if (ntfs_attr_at(fs, NTFS_ATTR_INDEX_ALLOCATION, pos / fs->cluster_bytes, &a) != 1 || a.resident) {
            return -1;
        }
        cur.have = 0;
        if (ntfs_attr_bytes(fs, NTFS_ATTR_INDEX_ALLOCATION, &a, &cur, pos, fs->index_block, block_bytes) != 0 ||
            rd32(fs->index_block) != 0x58444E49u /* "INDX" */ ||
            ntfs_apply_fixups(fs->index_block, block_bytes, fs->bytes_per_sector) != 0 ||
            rd64(fs->index_block + 16) != child) {
            return -1;      /* not the block the parent named */
        }
        r = ntfs_index_step(fs->index_block + 24, block_bytes - 24u, want, chars, out_ref, &child);
    }
    return r == 2 ? -1 : r;
}

/* Walk a directory index: the root first, then its allocation.
 *
 * The allocation half is why this driver could not read a single real NTFS
 * volume. It refused any directory with an $INDEX_ALLOCATION, which sounds
 * like a large-directory limitation and is not: mkntfs gives the *root*
 * directory one, because a fresh volume already holds sixteen metadata files.
 * So every volume made by anything other than this project failed at the first
 * lookup, and the synthetic image in the host test was the only shape it could
 * read. Fifth time this phase has found code that worked only in the one
 * arrangement it was written against.
 *
 * Linearly, which is what a listing wants: every entry appears in exactly one
 * node. A lookup goes down the tree first (ntfs_index_seek) and comes here only
 * when that could not answer.
 *
 * `pos`, when given, says where a listing goes on from in place of want_index,
 * and is moved past the entry returned (#88): the node in the high half - 0 the
 * root, then the blocks from 1 - and the byte in it in the low.
 */
static int ntfs_index_scan(vibeos_ntfs_t *fs,
                           const char *want, uint32_t want_len,
                           uint32_t want_index,
                           uint64_t *out_ref, char *out_name, uint32_t name_cap,
                           uint64_t *out_size, int *out_is_dir, uint64_t *pos) {
    ntfs_data_attr_t a;
    uint32_t seen = 0;
    uint32_t block_bytes;
    uint64_t node = pos ? *pos >> 32 : 0u, first;
    uint32_t from = pos ? (uint32_t)*pos : 0u;
    uint64_t bytes, at;
    ntfs_cursor_t idx_cur;
    int r, mapped = 0;

    r = ntfs_attr_at(fs, NTFS_ATTR_INDEX_ROOT, 0, &a);
    if (r <= 0) {
        return r;    /* 0: not a directory, so nothing in it has that name */
    }
    /* The value is bounded by its own attribute in ntfs_data_attr, as $DATA's
     * is (H-011): value_off and value_len were read and used straight from
     * the attribute header here, and a lookup could be made to read an index
     * that belonged to no attribute at all (M-039). */
    if (!a.resident || a.value_len < 32u) {
        return -1;
    }

    /* The index block size is in the root value, ahead of the header. */
    block_bytes = rd32(a.value + 8);

    if (node == 0u) {
        r = ntfs_index_walk(a.value + 16, a.value_len - 16u, want, want_len, want_index,
                            &seen, out_ref, out_name, name_cap, out_size,
                            out_is_dir, pos ? &from : 0);
        if (r != 0) {
            if (pos) {
                *pos = from;
            }
            return r;
        }
    }

    r = ntfs_attr_at(fs, NTFS_ATTR_INDEX_ALLOCATION, 0, &a);
    if (r <= 0) {
        return r;
    }
    if (a.resident || block_bytes == 0u || block_bytes > VIBEOS_NTFS_INDEX_BLOCK_MAX ||
        (block_bytes % fs->bytes_per_sector) != 0u) {
        return -1;
    }
    /* The blocks are packed one after another, whatever a cluster is: on a
     * volume of 64 KiB clusters sixteen of them share one, and a block may
     * equally cross clusters that are not neighbours (M-246). The attribute's
     * size says how many there are; the rest of its last cluster is not part
     * of it. */
    bytes = a.size;
    idx_cur.have = 0;   /* the blocks are visited in order: one walk */
    first = node != 0u ? (node - 1u) * block_bytes : 0u;
    for (at = first; at < bytes && bytes - at >= block_bytes; at += block_bytes) {
        const uint64_t block = at / block_bytes;

        if (block >= NTFS_MAX_INDEX_BLOCKS) {
            vibeos_mbz_hit(VIBEOS_MBZ_NTFS_BAD_METADATA, at);
            return -1;   /* said, not a directory that ends early (M-249) */
        }
        if (block % NTFS_BITMAP_BLOCKS == 0u || at == first) {
            mapped = ntfs_index_bitmap(fs, block / NTFS_BITMAP_BLOCKS);
            /* The bitmap may have been read through the record `a` points into. */
            if (mapped < 0 || ntfs_attr_at(fs, NTFS_ATTR_INDEX_ALLOCATION, at / fs->cluster_bytes, &a) != 1 ||
                a.resident) {
                return -1;
            }
            idx_cur.have = 0;
        }
        if (mapped && !(fs->bitmap[block % NTFS_BITMAP_BLOCKS / 8u] & (1u << (block % 8u)))) {
            continue;
        }
        if (ntfs_attr_bytes(fs, NTFS_ATTR_INDEX_ALLOCATION, &a, &idx_cur, at, fs->index_block, block_bytes) != 0) {
            return -1;
        }
        if (fs->index_block[0] != 'I' || fs->index_block[1] != 'N' ||
            fs->index_block[2] != 'D' || fs->index_block[3] != 'X') {
            continue;           /* an unused block in the allocation */
        }
        /* An INDX block carries fixups exactly as an MFT record does, and
         * a reader that skips them gets two wrong bytes per sector - which
         * here land in the middle of entry lengths. */
        if (ntfs_apply_fixups(fs->index_block, block_bytes,
                              fs->bytes_per_sector) != 0) {
            return -1;
        }
        if (block + 1u != node) {
            from = 0;   /* only the node the listing stopped in is entered half-way */
        }
        /* The header sits at offset 24 of the block, and the walker
         * measures everything from the header. */
        r = ntfs_index_walk(fs->index_block + 24, block_bytes - 24u,
                            want, want_len, want_index, &seen, out_ref,
                            out_name, name_cap, out_size, out_is_dir, pos ? &from : 0);
        if (r != 0) {
            if (pos) {
                *pos = (block + 1u) << 32 | from;
            }
            return r;
        }
    }
    return 0;
}

/* ---- the filesystem interface --------------------------------------------*/

/* The record `path` names, left in fs->rec with its number: 0, -1 when there
 * is no such name, -2 when the volume's metadata cannot be believed. */
static int ntfs_resolve(vibeos_ntfs_t *fs, const char *path) {
    uint32_t i = 0;

    fs->rec_number = NTFS_MFT_ROOT;
    if (ntfs_read_base(fs, NTFS_MFT_ROOT) != 0) {
        return -2;
    }
    while (path[i] == '/') {
        i++;
    }
    while (path[i]) {
        uint32_t start = i, seg;
        uint64_t next = 0;
        while (path[i] && path[i] != '/') {
            i++;
        }
        seg = i - start;
        if (seg > 0u) {
            int r = ntfs_index_seek(fs, path + start, seg, &next);

            if (r < 0) {
                r = ntfs_index_scan(fs, path + start, seg, 0, &next, 0, 0, 0, 0, 0);
            }
            if (r != 1) {
                return r < 0 ? -2 : -1;
            }
            fs->rec_number = next & NTFS_REF_NUMBER;
            if (ntfs_read_base(fs, next) != 0) {
                return -2;
            }
        }
        while (path[i] == '/') {
            i++;
        }
    }
    return 0;
}

static int ntfs_op_lookup(void *fsv, const char *path, vibeos_fs_node_t *out) {
    vibeos_ntfs_t *fs = (vibeos_ntfs_t *)fsv;
    ntfs_data_attr_t d;
    int r;

    if (!fs || !fs->mounted) {
        return -1;
    }
    if ((r = ntfs_resolve(fs, path)) != 0) {
        return r == -2 ? -VIBEOS_EIO : -1;
    }
    out->id = fs->rec_number;
    out->is_dir = (rd16(fs->rec + 22) & NTFS_FLAG_DIRECTORY) ? 1 : 0;
    out->size = 0;
    /* A directory has no data attribute at all, and an attribute whose own
     * fields do not fit inside it is a file with no readable length rather
     * than a length to believe. */
    if (ntfs_attr_at(fs, NTFS_ATTR_DATA, 0, &d) == 1) {
        out->size = d.size;
    }
    return 0;
}

static long ntfs_op_read_at(void *fsv, const vibeos_fs_node_t *node,
                            uint64_t offset, void *buf, uint32_t len) {
    vibeos_ntfs_t *fs = (vibeos_ntfs_t *)fsv;
    uint8_t *dst = (uint8_t *)buf;
    ntfs_data_attr_t attr;
    ntfs_cursor_t cur;
    uint64_t written;
    uint32_t done = 0;
    uint32_t i;
    int whole;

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
    fs->rec_number = node->id;
    if (ntfs_read_base(fs, node->id) != 0 || ntfs_attr_at(fs, NTFS_ATTR_DATA, 0, &attr) != 1) {
        return -VIBEOS_EIO;
    }
    if (attr.resident) {
        /* Resident: the file is inside its own record, and there are no
         * clusters to map. A small file on NTFS occupies no space on the
         * volume at all.
         *
         * Bounded against the *validated* value length rather than against the
         * size the volume claimed. The two disagree exactly when somebody is
         * trying to read past the record this value sits in. */
        if (offset >= attr.value_len) {
            return 0;
        }
        if (len > attr.value_len - (uint32_t)offset) {
            len = attr.value_len - (uint32_t)offset;
        }
        for (i = 0; i < len; i++) {
            dst[i] = attr.value[offset + i];
        }
        return (long)len;
    }
    /* What is on the clusters of a compressed or encrypted file is not its
     * contents, and was handed out as if it were (M-248). */
    if (attr.flags & (NTFS_ATTR_COMPRESSED | NTFS_ATTR_ENCRYPTED)) {
        return -VIBEOS_EOPNOTSUPP;
    }
    /* Past the initialised size the clusters were given and never written:
     * they hold what was there before, and the file reads as zeros. */
    written = attr.written;
    whole = attr.high == ~0ull;   /* one extent: the cursor's offsets mean this list */
    cur.have = 0;
    if (whole) {
        ntfs_cursor_load(fs, node->id, &cur);
    }
    while (done < len) {
        uint64_t pos = offset + done;
        uint64_t vcn = pos / fs->cluster_bytes;
        uint32_t within = (uint32_t)(pos % fs->cluster_bytes);
        uint32_t chunk = fs->cluster_bytes - within;
        int sparse = 0;
        int64_t lcn = 0;

        if (chunk > len - done) {
            chunk = len - done;
        }
        if (pos >= written) {
            sparse = 1;
        } else {
            if (chunk > written - pos) {
                chunk = (uint32_t)(written - pos);
            }
            if (vcn > attr.high) {
                if (ntfs_attr_at(fs, NTFS_ATTR_DATA, vcn, &attr) != 1 || attr.resident) {
                    return done > 0u ? (long)done : -VIBEOS_EIO;
                }
                cur.have = 0;
            }
            lcn = vcn < attr.low ? -1 : ntfs_map_vcn(attr.runs, attr.runs_len, vcn - attr.low, &sparse, &cur);
            if (lcn < 0) {
                return done > 0u ? (long)done : -VIBEOS_EIO;
            }
            if (whole) {
                ntfs_cursor_store(fs, node->id, &cur);
            }
        }
        if (sparse) {
            for (i = 0; i < chunk; i++) {
                dst[done + i] = 0;
            }
        } else {
            uint64_t first = (uint64_t)lcn * fs->sectors_per_cluster + within / 512u;
            uint32_t s_off = within % 512u;

            if (s_off == 0u && chunk >= 512u) {
                /* Whole sectors go where they are wanted, in one read. */
                chunk &= ~511u;
                if (ntfs_read_sectors(fs, first, dst + done, chunk / 512u) != 0) {
                    return done > 0u ? (long)done : -VIBEOS_EIO;
                }
            } else {
                uint8_t sec[512];

                if (chunk > 512u - s_off) {
                    chunk = 512u - s_off;
                }
                if (ntfs_read_sectors(fs, first, sec, 1u) != 0) {
                    return done > 0u ? (long)done : -VIBEOS_EIO;
                }
                for (i = 0; i < chunk; i++) {
                    dst[done + i] = sec[s_off + i];
                }
            }
        }
        done += chunk;
    }
    return (long)done;
}

static int ntfs_list(void *fsv, const char *path, uint32_t index, uint64_t *pos, char *name,
                     uint32_t name_cap, uint64_t *out_size, int *out_is_dir) {
    vibeos_ntfs_t *fs = (vibeos_ntfs_t *)fsv;
    uint64_t entry_ref = 0;
    int r;

    if (!fs || !fs->mounted || name_cap == 0u) {
        return -1;
    }
    if ((r = ntfs_resolve(fs, path)) != 0) {
        return r == -2 ? -VIBEOS_EIO : -1;
    }
    if (!(rd16(fs->rec + 22) & NTFS_FLAG_DIRECTORY)) {
        return -1;
    }
    r = ntfs_index_scan(fs, 0, 0, index, &entry_ref, name, name_cap,
                        out_size, out_is_dir, pos);
    if (r != 1) {
        return r < 0 ? -VIBEOS_EIO : -1;
    }
    return 0;
}

static int ntfs_op_list(void *fsv, const char *path, uint32_t index, char *name,
                        uint32_t name_cap, uint64_t *out_size, int *out_is_dir) {
    return ntfs_list(fsv, path, index, 0, name, name_cap, out_size, out_is_dir);
}

static int ntfs_op_list_from(void *fsv, const char *path, uint64_t pos, char *name,
                             uint32_t name_cap, int *out_is_dir, uint64_t *next) {
    *next = pos;
    return ntfs_list(fsv, path, 0, next, name, name_cap, 0, out_is_dir);
}

/* Read-only: every writing operation is absent, and the wrappers say EROFS. */
static const vibeos_fs_ops_t g_ntfs_ops = {
    .lookup = ntfs_op_lookup,
    .read_at = ntfs_op_read_at,
    .list = ntfs_op_list,
    .list_from = ntfs_op_list_from,
    /* Records and index blocks are read into the volume's own buffers: two
     * lookups at once overwrote it, and one could be answered from the other's
     * directory (M-247). */
    .serialize = 1,
};

const vibeos_fs_ops_t *vibeos_ntfs_ops(void) {
    return &g_ntfs_ops;
}

/* ---- the storage scan's view of this driver (C7) -------------------------
 *
 * This file is the whole of what adding ntfs cost: the scan used to name it
 * in a probe table of its own, with a mount wrapper and a member of
 * vibeos_volume_t for its state. Now it declares itself, the volume supplies
 * the state, and the order it is tried in is the number below. */
_Static_assert(sizeof(vibeos_ntfs_t) <= VIBEOS_FS_STATE_BYTES,
               "ntfs's state must fit the storage a volume supplies");

static int ntfs_driver_mount(vibeos_fsmount_t *out, vibeos_blockcache_t *bc,
                              uint64_t first_lba, uint64_t sectors, void *state)
{
    vibeos_ntfs_t *fs = (vibeos_ntfs_t *)state;

    if (fs == 0 || vibeos_ntfs_mount(fs, bc, first_lba) != 0) {
        return -1;
    }
    fs->part_sectors = sectors;   /* the authoritative bound (H-029, M-047) */
    return vibeos_fs_mount(out, vibeos_ntfs_ops(), fs, "ntfs");
}

/* NTFS's serial is the eight bytes at 0x48 of its boot sector; its label is
 * in $Volume, which is not read here. */
static int ntfs_identify(vibeos_blockcache_t *bc, uint64_t first_lba, vibeos_volume_id_t *out)
{
    uint8_t s[VIBEOS_BLOCK_SIZE];
    uint64_t v = 0;
    uint32_t i;

    if (vibeos_blockcache_read(bc, first_lba, s) != 0) {
        return -1;
    }
    for (i = 0; i < 8u; i++) {
        v |= (uint64_t)s[0x48 + i] << (8u * i);
    }
    vibeos_volid_serial64(out, v);
    return 0;
}

static const vibeos_fs_driver_t g_ntfs_driver = {
    "ntfs", 0, ntfs_driver_mount, 0, 10u, ntfs_identify
};
VIBEOS_FS_DRIVER(g_ntfs_driver);

/* For a host test, which does not walk the linker section and registers the
 * drivers itself. A function rather than an exported object, so the
 * descriptor stays this file's own state. */
const vibeos_fs_driver_t *vibeos_ntfs_fs_driver(void)
{
    return &g_ntfs_driver;
}
