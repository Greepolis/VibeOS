/* SPDX-License-Identifier: GPL-3.0-or-later */
/* An installed disk's layout from its text (hierarchy F4 step 1); see
 * vibeos/disklayout.h. No libc beyond what the freestanding kernel has: the
 * installer links this file too. */

#include <stdint.h>

#include "vibeos/disklayout.h"

const uint8_t vibeos_layout_guid_esp[16] = {
    0x28, 0x73, 0x2A, 0xC1, 0x1F, 0xF8, 0xD2, 0x11, 0xBA, 0x4B, 0x00, 0xA0, 0xC9, 0x3E, 0xC9, 0x3B
};
const uint8_t vibeos_layout_guid_system[16] = {
    0xE3, 0xBC, 0x68, 0x4F, 0xCD, 0xE8, 0xB1, 0x4D, 0x96, 0xE7, 0xFB, 0xCA, 0xF9, 0x84, 0xB7, 0x09
};
const uint8_t vibeos_layout_guid_data[16] = {
    0xAF, 0x3D, 0xC6, 0x0F, 0x83, 0x84, 0x72, 0x47, 0x8E, 0x79, 0x3D, 0x69, 0xD8, 0x47, 0x7D, 0xE4
};

#define ALIGN_SECTORS 2048u          /* one mebibyte */
#define GPT_TAIL_SECTORS 33u         /* the backup array and header */

static int is_space(char c) { return c == ' ' || c == '\t' || c == '\r'; }

/* The next word of the line at *p, NUL-free: its start and length. */
static uint32_t word(const char **p, const char **start) {
    uint32_t n = 0;

    while (is_space(**p)) {
        (*p)++;
    }
    *start = *p;
    while (**p != 0 && **p != '\n' && !is_space(**p)) {
        (*p)++;
        n++;
    }
    return n;
}

static int word_is(const char *w, uint32_t n, const char *lit) {
    uint32_t i;

    for (i = 0; i < n; i++) {
        if (lit[i] == 0 || lit[i] != w[i]) {
            return 0;
        }
    }
    return lit[n] == 0;
}

static int guid_eq(const uint8_t *a, const uint8_t *b) {
    uint32_t i;

    for (i = 0; i < 16u; i++) {
        if (a[i] != b[i]) {
            return 0;
        }
    }
    return 1;
}

vibeos_layout_role_t vibeos_disklayout_role(const vibeos_partition_t *p) {
    if (guid_eq(p->type_guid, vibeos_layout_guid_esp)) {
        return VIBEOS_LAYOUT_ESP;
    }
    return guid_eq(p->type_guid, vibeos_layout_guid_system) ? VIBEOS_LAYOUT_SYSTEM : VIBEOS_LAYOUT_DATA;
}

/* Read a layout file (scripts/disk-layout.txt) into the table for a disk of
 * `disk_sectors`: each partition aligned to 1 MiB, one "rest" taking what is
 * left, exactly one ESP, at least one system slot and one data volume. 0 on
 * success; -1 with `*why` naming the first thing wrong, and `out` then says
 * nothing. */
int vibeos_disklayout_parse(const char *text, uint64_t disk_sectors, vibeos_parttable_t *out,
                            const char **why) {
    const char *p = text;
    uint64_t next = ALIGN_SECTORS, last;
    uint32_t i, rest_seen = 0, esp = 0, system = 0, data = 0;
    const char *dummy;

    if (!why) {
        why = &dummy;
    }
    if (!text || !out || disk_sectors <= ALIGN_SECTORS + GPT_TAIL_SECTORS) {
        *why = "disk too small";
        return -1;
    }
    last = disk_sectors - GPT_TAIL_SECTORS - 1u;   /* the last usable sector */
    /* Cleared byte by byte: a failure leaves `out` saying nothing, and the
     * table has no constructor to call. */
    for (i = 0; i < sizeof(*out); i++) {
        ((uint8_t *)out)[i] = 0;
    }
    out->is_gpt = 1;
    while (*p != 0) {
        const char *w;
        uint32_t n = word(&p, &w), k;
        vibeos_partition_t *e;
        const char *tw, *sw;
        uint32_t tn, sn;
        uint64_t sectors = 0;

        /* One partition per line: name, type, size. A blank line or a '#'
         * line is skipped whole. */
        if (n == 0u || w[0] == '#') {
            while (*p != 0 && *p != '\n') {
                p++;
            }
            if (*p == '\n') {
                p++;
            }
            continue;
        }
        if (rest_seen) {
            *why = "rest not last";
            return -1;
        }
        if (out->count >= VIBEOS_PART_MAX || n > VIBEOS_PART_NAME_MAX) {
            *why = n > VIBEOS_PART_NAME_MAX ? "name too long" : "too many partitions";
            return -1;
        }
        /* GPT stores names as UTF-16; ASCII is what the writer converts
         * without a table, and all a layout file needs. */
        e = &out->entry[out->count];
        for (k = 0; k < n; k++) {
            if ((unsigned char)w[k] >= 0x80u) {
                *why = "name not ASCII";
                return -1;
            }
            e->name[k] = w[k];
        }
        /* The type decides the GUID, and is counted for the shape check at
         * the end. */
        tn = word(&p, &tw);
        sn = word(&p, &sw);
        if (word_is(tw, tn, "esp")) {
            for (k = 0; k < 16u; k++) {
                e->type_guid[k] = vibeos_layout_guid_esp[k];
            }
            e->kind = VIBEOS_PART_EFI_SYSTEM;
            esp++;
        } else if (word_is(tw, tn, "system")) {
            for (k = 0; k < 16u; k++) {
                e->type_guid[k] = vibeos_layout_guid_system[k];
            }
            e->kind = VIBEOS_PART_LINUX;
            system++;
        } else if (word_is(tw, tn, "data")) {
            for (k = 0; k < 16u; k++) {
                e->type_guid[k] = vibeos_layout_guid_data[k];
            }
            e->kind = VIBEOS_PART_LINUX;
            data++;
        } else {
            *why = "unknown type";
            return -1;
        }
        /* A size is "rest" - everything left, rounded down to the alignment
         * - or digits and one of K, M, G, rounded up to it. */
        if (word_is(sw, sn, "rest")) {
            rest_seen = 1;
            if (next > last) {
                *why = "does not fit";
                return -1;
            }
            sectors = (last + 1u - next) / ALIGN_SECTORS * ALIGN_SECTORS;
        } else {
            uint64_t v = 0, unit;

            for (k = 0; k + 1u < sn && sw[k] >= '0' && sw[k] <= '9' && v <= (1ull << 40); k++) {
                v = v * 10u + (uint64_t)(sw[k] - '0');
            }
            unit = sn < 2u ? 0u : sw[sn - 1u] == 'K' ? 2u : sw[sn - 1u] == 'M' ? 2048u
                 : sw[sn - 1u] == 'G' ? 2048u * 1024u : 0u;
            if (k + 1u != sn || v == 0u || unit == 0u || v > (1ull << 40) / unit) {
                *why = "bad size";
                return -1;
            }
            sectors = (v * unit + ALIGN_SECTORS - 1u) / ALIGN_SECTORS * ALIGN_SECTORS;
        }
        /* Partitions are laid end to end from the first aligned sector. */
        if (sectors == 0u || next + sectors - 1u > last) {
            *why = "does not fit";
            return -1;
        }
        e->first_lba = next;
        e->sector_count = sectors;
        next += sectors;
        out->count++;
        /* Whatever else is on the line is a mistake, not a comment. */
        if (word(&p, &w) != 0u && w[0] != '#') {
            *why = "extra words";
            return -1;
        }
        while (*p != 0 && *p != '\n') {
            p++;
        }
    }
    /* The A/B scheme (docs F4): one ESP, two system slots, one data volume. */
    if (esp != 1u || system != 2u || data != 1u) {
        *why = "not one esp, two system slots and one data volume";
        return -1;
    }
    return 0;
}
