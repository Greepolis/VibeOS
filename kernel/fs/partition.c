/* SPDX-License-Identifier: GPL-3.0-or-later */
/* MBR and GPT parsing.
 *
 * Pure byte layout over buffers the caller supplies, so the whole thing runs
 * under host tests against fabricated tables. That matters more here than
 * elsewhere: a partition table says where other people's data begins, and a
 * parser that is subtly wrong does not fail, it points somewhere plausible.
 */

#include "vibeos/partition.h"
#include "vibeos/mbz.h"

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

/* CRC-32, the ordinary reflected one, computed without a table. A 256-entry
 * table would be faster and this runs a handful of times per boot. */
/* The running form, for a CRC over more bytes than a caller can hold at once.
 * A GPT entry array is 16 KiB and the writer builds it a sector at a time, so
 * without this it would need either a 16 KiB buffer on a kernel stack or a
 * second copy of this loop - and a second copy of a checksum is a second
 * opinion about what the checksum is. */
uint32_t vibeos_partition_crc32_update(uint32_t crc, const void *data,
                                       uint32_t len) {
    const uint8_t *p = (const uint8_t *)data;
    uint32_t i, bit;

    for (i = 0; i < len; i++) {
        crc ^= p[i];
        for (bit = 0; bit < 8u; bit++) {
            crc = (crc >> 1) ^ (0xEDB88320u & (uint32_t)(-(int32_t)(crc & 1u)));
        }
    }
    return crc;
}

uint32_t vibeos_partition_crc32(const void *data, uint32_t len) {
    return vibeos_partition_crc32_update(0xFFFFFFFFu, data, len) ^ 0xFFFFFFFFu;
}

static vibeos_part_kind_t mbr_kind(uint8_t type) {
    switch (type) {
        case 0x01: case 0x04: case 0x06: case 0x0B: case 0x0C: case 0x0E:
            return VIBEOS_PART_FAT;
        case 0x83:
            return VIBEOS_PART_LINUX;
        case 0xEF:
            return VIBEOS_PART_EFI_SYSTEM;
        case 0x05: case 0x0F:
            return VIBEOS_PART_EXTENDED;
        default:
            return VIBEOS_PART_UNKNOWN;
    }
}

const char *vibeos_partition_kind_name(vibeos_part_kind_t k) {
    switch (k) {
        case VIBEOS_PART_UNKNOWN:    return "unknown";
        case VIBEOS_PART_FAT:        return "fat";
        case VIBEOS_PART_EFI_SYSTEM: return "efi-system";
        case VIBEOS_PART_LINUX:      return "linux";
        case VIBEOS_PART_EXTENDED:   return "extended";
        default:                     return "?";
    }
}

static void part_hex(char *at, uint64_t v, uint32_t digits);

int vibeos_partition_parse_mbr(const void *sector0, vibeos_parttable_t *out,
                               int *out_protective) {
    const uint8_t *s = (const uint8_t *)sector0;
    uint32_t i;

    if (!s || !out) {
        return -1;
    }
    out->count = 0;
    out->is_gpt = 0;
    if (out_protective) {
        *out_protective = 0;
    }
    if (rd16(s + 510) != 0xAA55u) {
        return -1;   /* no boot signature: not a partition table */
    }

    for (i = 0; i < 4u; i++) {
        const uint8_t *e = s + 446u + i * 16u;
        uint32_t sig = rd32(s + 440);
        uint8_t type = e[4];
        uint32_t first = rd32(e + 8);
        uint32_t count = rd32(e + 12);

        if (type == 0u || count == 0u) {
            continue;   /* an empty slot, which is not the same as the end */
        }
        if (type == 0xEEu) {
            /* The protective entry a GPT disk carries so that older tools see
             * one partition spanning the disk instead of empty space they
             * might offer to fill. Not a partition to report. */
            if (out_protective) {
                *out_protective = 1;
            }
            continue;
        }
        if (out->count >= VIBEOS_PART_MAX) {
            break;
        }
        {
            vibeos_partition_t *p = &out->entry[out->count++];
            uint32_t z;
            p->first_lba = first;
            p->sector_count = count;
            p->mbr_type = type;
            p->number = i + 1u;
            p->kind = mbr_kind(type);
            p->name[0] = 0;
            part_hex(p->partuuid, sig, 8u);
            p->partuuid[8] = '-';
            part_hex(p->partuuid + 9, i + 1u, 2u);
            p->partuuid[11] = 0;
            for (z = 0; z < 16u; z++) {
                p->type_guid[z] = 0;
            }
        }
    }
    return 0;
}

int vibeos_partition_check(const vibeos_parttable_t *t, uint64_t disk_sectors) {
    uint32_t i, j;

    if (!t) {
        return -1;
    }
    for (i = 0; i < t->count && i < VIBEOS_PART_MAX; i++) {
        const vibeos_partition_t *a = &t->entry[i];
        uint64_t end = a->first_lba + a->sector_count;

        if (a->first_lba == 0u || a->sector_count == 0u || end < a->first_lba ||
            (disk_sectors != 0u && end > disk_sectors)) {
            vibeos_mbz_hit(VIBEOS_MBZ_PARTITION_BAD_TABLE, a->first_lba);
            return -1;
        }
        for (j = 0; j < i; j++) {
            const vibeos_partition_t *b = &t->entry[j];

            if (a->first_lba < b->first_lba + b->sector_count && b->first_lba < end) {
                vibeos_mbz_hit(VIBEOS_MBZ_PARTITION_BAD_TABLE, a->first_lba);
                return -1;
            }
        }
    }
    return 0;
}

/* The two type GUIDs worth recognising, in on-disk byte order. GPT stores the
 * first three fields little-endian and the rest big-endian, which is why these
 * are written as bytes rather than as a readable GUID: transcribing the text
 * form is where this normally goes wrong. */
static const uint8_t GUID_EFI_SYSTEM[16] = {
    0x28, 0x73, 0x2A, 0xC1, 0x1F, 0xF8, 0xD2, 0x11,
    0xBA, 0x4B, 0x00, 0xA0, 0xC9, 0x3E, 0xC9, 0x3B
};
static const uint8_t GUID_LINUX_DATA[16] = {
    0xAF, 0x3D, 0xC6, 0x0F, 0x83, 0x84, 0x72, 0x47,
    0x8E, 0x79, 0x3D, 0x69, 0xD8, 0x47, 0x7D, 0xE4
};
/* Linux's root for x86-64 (the Discoverable Partitions Specification): what
 * an installed system's slots carry (hierarchy F4), so a Linux tool knows
 * them for roots and this reader for ext4 volumes. */
static const uint8_t GUID_LINUX_ROOT_X86_64[16] = {
    0xE3, 0xBC, 0x68, 0x4F, 0xCD, 0xE8, 0xB1, 0x4D,
    0x96, 0xE7, 0xFB, 0xCA, 0xF9, 0x84, 0xB7, 0x09
};
static const uint8_t GUID_MS_BASIC[16] = {
    0xA2, 0xA0, 0xD0, 0xEB, 0xE5, 0xB9, 0x33, 0x44,
    0x87, 0xC0, 0x68, 0xB6, 0xB7, 0x26, 0x99, 0xC7
};

static int guid_eq(const uint8_t *a, const uint8_t *b) {
    uint32_t i;
    for (i = 0; i < 16u; i++) {
        if (a[i] != b[i]) {
            return 0;
        }
    }
    return 1;
}

static int guid_zero(const uint8_t *g) {
    uint32_t i;
    for (i = 0; i < 16u; i++) {
        if (g[i] != 0u) {
            return 0;
        }
    }
    return 1;
}

/* The header at `h`: its signature and its own CRC. Out: the entry array's
 * count, size and CRC, and where it starts. 0 or -1. One place decides what a
 * GPT header is, for the whole-array parser and the streaming one. */
static int gpt_header(const uint8_t *h, uint32_t *count, uint32_t *size, uint32_t *array_crc,
                      uint64_t *array_lba) {
    uint32_t header_size, stored_crc, i;
    uint8_t copy[92];

    if (h[0] != 'E' || h[1] != 'F' || h[2] != 'I' || h[3] != ' ' ||
        h[4] != 'P' || h[5] != 'A' || h[6] != 'R' || h[7] != 'T') {
        return -1;
    }
    header_size = rd32(h + 12);
    /* The header CRC covers header_size bytes with the CRC field itself zeroed.
     * Bounding it matters: a crafted header claiming a huge size would other-
     * wise read past the sector it lives in. */
    if (header_size < 92u || header_size > sizeof(copy)) {
        vibeos_mbz_hit(VIBEOS_MBZ_PARTITION_BAD_TABLE, header_size);
        return -1;
    }
    stored_crc = rd32(h + 16);
    for (i = 0; i < header_size; i++) {
        copy[i] = h[i];
    }
    copy[16] = 0; copy[17] = 0; copy[18] = 0; copy[19] = 0;
    if (vibeos_partition_crc32(copy, header_size) != stored_crc) {
        vibeos_mbz_hit(VIBEOS_MBZ_PARTITION_BAD_TABLE, stored_crc);
        return -1;
    }
    *count = rd32(h + 80);
    *size = rd32(h + 84);
    *array_crc = rd32(h + 88);
    *array_lba = rd64(h + 72);
    if (*size < 128u || *count == 0u) {
        return -1;
    }
    return 0;
}

/* One entry into `out`, if it is used. 0 (taken or unused) or -1 (wrong). */
/* `digits` lower-case hex digits of `v` at `at`. */
static void part_hex(char *at, uint64_t v, uint32_t digits) {
    while (digits-- > 0u) {
        at[digits] = "0123456789abcdef"[v & 0xFu];
        v >>= 4;
    }
}

/* A GUID as text: 8-4-4-4-12, the first three fields stored little-endian. */
static void part_guid_text(char *out, const uint8_t *g) {
    uint32_t k;

    part_hex(out, rd32(g), 8u);
    out[8] = '-';
    part_hex(out + 9, rd16(g + 4), 4u);
    out[13] = '-';
    part_hex(out + 14, rd16(g + 6), 4u);
    out[18] = '-';
    part_hex(out + 19, ((uint32_t)g[8] << 8) | g[9], 4u);
    out[23] = '-';
    for (k = 0; k < 6u; k++) {
        part_hex(out + 24 + k * 2u, g[10 + k], 2u);
    }
    out[36] = 0;
}

static int gpt_take(const uint8_t *ent, uint32_t number, uint64_t disk_sectors, vibeos_parttable_t *out) {
    uint64_t first, last;
    vibeos_partition_t *p;
    uint32_t z;

    if (guid_zero(ent)) {
        return 0;   /* an unused entry; the array is sparse by design */
    }
    if (out->count >= VIBEOS_PART_MAX) {
        return 0;
    }
    first = rd64(ent + 32);
    last = rd64(ent + 40);
    if (last < first) {
        return -1;   /* a partition that ends before it starts */
    }
    if (disk_sectors != 0u && last >= disk_sectors) {
        return -1;   /* off the end of the disk */
    }
    p = &out->entry[out->count++];
    p->first_lba = first;
    p->sector_count = last - first + 1u;
    p->mbr_type = 0;
    p->number = number;
    for (z = 0; z < 16u; z++) {
        p->type_guid[z] = ent[z];
    }
    part_guid_text(p->partuuid, ent + 16);   /* the entry's unique GUID */
    if (guid_eq(ent, GUID_EFI_SYSTEM)) {
        p->kind = VIBEOS_PART_EFI_SYSTEM;
    } else if (guid_eq(ent, GUID_LINUX_DATA) || guid_eq(ent, GUID_LINUX_ROOT_X86_64)) {
        p->kind = VIBEOS_PART_LINUX;
    } else if (guid_eq(ent, GUID_MS_BASIC)) {
        p->kind = VIBEOS_PART_FAT;
    } else {
        p->kind = VIBEOS_PART_UNKNOWN;
    }
    /* The name is UTF-16. Anything outside ASCII becomes '?' rather than
     * being truncated at the first wide character - a name is for a human
     * to recognise, and half a name is worse than a marked one. */
    for (z = 0; z < VIBEOS_PART_NAME_MAX; z++) {
        uint16_t wc = rd16(ent + 56u + z * 2u);
        if (wc == 0u) {
            break;
        }
        p->name[z] = (wc < 0x80u) ? (char)wc : '?';
    }
    p->name[z] = 0;
    return 0;
}

int vibeos_partition_parse_gpt(const void *header, const void *entries,
                               uint32_t entries_len, uint64_t disk_sectors,
                               vibeos_parttable_t *out) {
    const uint8_t *h = (const uint8_t *)header;
    const uint8_t *e = (const uint8_t *)entries;
    uint32_t entry_count, entry_size, array_crc, i;
    uint64_t array_lba;

    if (!h || !e || !out) {
        return -1;
    }
    out->count = 0;
    out->is_gpt = 0;
    if (gpt_header(h, &entry_count, &entry_size, &array_crc, &array_lba) != 0) {
        return -1;
    }
    if (entry_size > entries_len || entry_count > entries_len / entry_size) {
        return -1;   /* the header describes more than the caller supplied */
    }
    if (vibeos_partition_crc32(e, entry_count * entry_size) != array_crc) {
        return -1;
    }
    out->is_gpt = 1;
    for (i = 0; i < entry_count; i++) {
        if (gpt_take(e + (uint64_t)i * entry_size, i + 1u, disk_sectors, out) != 0) {
            return -1;
        }
    }
    return 0;
}

/* One copy of the GPT - its header at `at` and the array it names - into
 * `out`. 0, or -1 with out->count 0. */
static int gpt_read_copy(vibeos_partition_read_fn read, void *ctx, uint64_t disk_sectors,
                         uint64_t at, uint8_t *h, uint8_t *sec, vibeos_parttable_t *out) {
    uint32_t count, size, array_crc, crc = 0xFFFFFFFFu, i, per;
    uint64_t lba, bytes, done = 0;

    out->count = 0;
    if (read(ctx, at, h) != 0 || gpt_header(h, &count, &size, &array_crc, &lba) != 0) {
        return -1;
    }
    /* Whole entries in whole sectors only: every tool writes 128-byte
     * entries, and a size that does not divide a sector is refused rather
     * than reassembled across sector boundaries. */
    if (512u % size != 0u || count > 4096u || lba < 2u ||
        (disk_sectors != 0u && lba + ((uint64_t)count * size + 511u) / 512u > disk_sectors)) {
        return -1;
    }
    per = 512u / size;
    bytes = (uint64_t)count * size;
    while (done < bytes) {
        uint32_t n = bytes - done < 512u ? (uint32_t)(bytes - done) : 512u;

        if (read(ctx, lba + done / 512u, sec) != 0) {
            out->count = 0;
            return -1;
        }
        crc = vibeos_partition_crc32_update(crc, sec, n);
        for (i = 0; i < per && i * size < n; i++) {
            if (gpt_take(sec + i * size, (uint32_t)(done / size) + i + 1u, disk_sectors, out) != 0) {
                out->count = 0;
                return -1;
            }
        }
        done += n;
    }
    if ((crc ^ 0xFFFFFFFFu) != array_crc) {
        out->count = 0;
        return -1;
    }
    return 0;
}

int vibeos_partition_read(vibeos_partition_read_fn read, void *ctx, uint64_t disk_sectors,
                          uint8_t scratch[1024], vibeos_parttable_t *out) {
    uint8_t *h, *sec;
    int protective = 0;

    /* h and sec are derived after this check: arithmetic on a null scratch
     * is undefined, and the compiler may drop the check it precedes (M-315). */
    if (!read || !scratch || !out) {
        return -1;
    }
    h = scratch;
    sec = scratch + 512;
    if (read(ctx, 0, sec) != 0) {
        return -1;
    }
    if (vibeos_partition_parse_mbr(sec, out, &protective) != 0) {
        return -1;
    }
    if (protective) {
        out->is_gpt = 0;
        /* The primary, and when it does not check the backup in the disk's
         * last sector, as Linux and every firmware fall back (M-296): a torn
         * primary array used to read as a disk with no partitions. */
        if (gpt_read_copy(read, ctx, disk_sectors, 1u, h, sec, out) != 0 &&
            (disk_sectors < 3u ||
             gpt_read_copy(read, ctx, disk_sectors, disk_sectors - 1u, h, sec, out) != 0)) {
            return -1;
        }
        out->is_gpt = 1;
    }
    return vibeos_partition_check(out, disk_sectors);
}
