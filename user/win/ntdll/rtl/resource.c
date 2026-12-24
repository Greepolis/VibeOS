/* SPDX-License-Identifier: GPL-3.0-or-later */
/* What a program carries inside its image: strings, icons, dialogs, versions
 * (docs/abi/windows.md W8). The resource directory is a tree of three levels -
 * type, name, language - whose tables hold offsets from its start, and whose
 * leaves hold an RVA and a size.
 *
 * Every offset is the file's, so each is compared with the directory's size
 * before it is followed, and a leaf with the image's. */

#include "rtl_internal.h"

#define NOT_FOUND(level) \
    ((vibeos_ntstatus_t)((level) == 0u ? 0xC000008Au : (level) == 1u ? 0xC000008Bu : 0xC0000204u))
#define SUBDIR 0x80000000u

static uint32_t rd32(const uint8_t *p) {
    uint32_t v;

    memcpy(&v, p, sizeof(v));
    return v;
}

static uint32_t rd16(const uint8_t *p) {
    uint16_t v;

    memcpy(&v, p, sizeof(v));
    return v;
}

/* Whether the counted name at `off` is `want`, which is terminated. */
static int name_is(const uint8_t *root, uint32_t size, uint32_t off, const vibeos_wchar_t *want) {
    uint32_t n, i;

    if (off > size || size - off < 2u) {
        return 0;
    }
    n = rd16(root + off);
    if ((size - off - 2u) / 2u < n) {
        return 0;
    }
    for (i = 0; i < n; i++) {
        if (want[i] == 0 || rd16(root + off + 2u + i * 2u) != want[i]) {
            return 0;
        }
    }
    return want[n] == 0;
}

#define ANY (~0ull)

/* The entry of the table at `dir` for `want`: a number below 65536, a name's
 * address, or ANY for the first there is. What it leads to, in *to. */
static int find_entry(const uint8_t *root, uint32_t size, uint32_t dir, uint64_t want, uint32_t *to) {
    uint32_t named, count, i;

    if (dir > size || size - dir < 16u) {
        return 0;
    }
    named = rd16(root + dir + 12u);
    count = named + rd16(root + dir + 14u);
    if ((size - dir - 16u) / 8u < count) {
        return 0;
    }
    for (i = 0; i < count; i++) {
        const uint8_t *e = root + dir + 16u + i * 8u;
        uint32_t id = rd32(e);

        if (want == ANY ||
            (i < named ? want >= 0x10000u && name_is(root, size, id & ~SUBDIR,
                                                     (const vibeos_wchar_t *)(uintptr_t)want)
                       : id == want)) {
            *to = rd32(e + 4);
            return 1;
        }
    }
    return 0;
}

/* The language asked for, then its neutral form, then no language; and for a
 * caller that asked for none in particular, English and then whatever there is. */
static int find_language(const uint8_t *root, uint32_t size, uint32_t dir, uint32_t lang, uint32_t *to) {
    if (find_entry(root, size, dir, lang & 0xFFFFu, to) || find_entry(root, size, dir, lang & 0x3FFu, to) ||
        find_entry(root, size, dir, 0, to)) {
        return 1;
    }
    return (lang & 0x3FFu) == 0u &&
           (find_entry(root, size, dir, 0x409u, to) || find_entry(root, size, dir, ANY, to));
}

/* LdrFindResource_U(Module, {Type, Name, Language}, Level, Entry): the leaf. A
 * type and a name are numbers or the addresses of terminated names, compared as
 * they are. Fewer than three levels - a directory for an answer - is refused. */
RTL_API vibeos_ntstatus_t LdrFindResource_U(void *module, const uint64_t *info, uint32_t level, const void **entry) {
    uint32_t size = 0, at = 0, i;
    const uint8_t *root;

    if (!module || !info || !entry || level != 3u) {
        return (vibeos_ntstatus_t)VIBEOS_STATUS_INVALID_PARAMETER;
    }
    root = (const uint8_t *)RtlImageDirectoryEntryToData(module, 1, 2u, &size);
    if (!root) {
        return (vibeos_ntstatus_t)0xC0000089u;   /* RESOURCE_DATA_NOT_FOUND */
    }
    for (i = 0; i < 3u; i++) {
        if (!(i < 2u ? find_entry(root, size, at, info[i], &at) : find_language(root, size, at, (uint32_t)info[2], &at)) ||
            ((at & SUBDIR) != 0u) != (i < 2u)) {
            return NOT_FOUND(i);
        }
        at &= ~SUBDIR;
    }
    if (at > size || size - at < 16u) {
        return (vibeos_ntstatus_t)0xC0000089u;
    }
    *entry = root + at;
    return 0;
}

/* LdrAccessResource(Module, Entry, Data, Size): where the leaf's bytes are. */
RTL_API vibeos_ntstatus_t LdrAccessResource(void *module, const void *entry, void **data, uint32_t *size) {
    const vibeos_image_nt_headers64_t *nt = RtlImageNtHeader(module);
    uint32_t rva, n, image;

    if (!nt || !entry) {
        return (vibeos_ntstatus_t)VIBEOS_STATUS_INVALID_PARAMETER;
    }
    rva = rd32((const uint8_t *)entry);
    n = rd32((const uint8_t *)entry + 4);
    image = nt->OptionalHeader.SizeOfImage;
    if (rva > image || image - rva < n) {
        return (vibeos_ntstatus_t)0xC0000089u;
    }
    if (data) {
        *data = (uint8_t *)module + rva;
    }
    if (size) {
        *size = n;
    }
    return 0;
}

/* A string of the RT_STRING resources, which come in blocks of sixteen, each
 * string counted: its characters, not terminated, and how many there are - or
 * null. Ours, for user32. */
RTL_API const vibeos_wchar_t *vibeos_ntdll_string(void *module, uint32_t id, uint32_t *count) {
    uint64_t info[3] = { 6u, (id & 0xFFFFu) / 16u + 1u, 0 };
    const void *entry;
    void *data = 0;
    uint32_t size = 0, at = 0, i;

    if (LdrFindResource_U(module, info, 3u, &entry) != 0 || LdrAccessResource(module, entry, &data, &size) != 0) {
        return 0;
    }
    for (i = 0; size - at >= 2u; i++) {
        uint32_t n = rd16((const uint8_t *)data + at);

        if ((size - at - 2u) / 2u < n) {
            return 0;
        }
        if (i == (id & 15u)) {
            *count = n;
            return (const vibeos_wchar_t *)(const void *)((const uint8_t *)data + at + 2u);
        }
        at += 2u + n * 2u;
    }
    return 0;
}
