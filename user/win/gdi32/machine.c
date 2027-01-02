/* SPDX-License-Identifier: GPL-3.0-or-later */
/* What gdi32's other files ask of Windows: memory, the thread's last error, and a copy
 * that can be refused. Everything else of the DLL is portable (gdi.h). */

#include "fonts.h"
#include "vibeos_ntdll.h"

/* The compiler calls these for a structure; written out so that it cannot turn them into
 * calls of themselves. */
void *memset(void *d, int c, size_t n) {
    void *to = d;

    __asm__ __volatile__("rep stosb" : "+D"(to), "+c"(n) : "a"(c) : "memory");
    return d;
}

void *memcpy(void *d, const void *s, size_t n) {
    void *to = d;

    __asm__ __volatile__("rep movsb" : "+D"(to), "+S"(s), "+c"(n) : : "memory");
    return d;
}

static void *heap(void) {
    return (void *)(uintptr_t)vibeos_nt_rd64(vibeos_nt_rd64(vibeos_nt_teb() + VIBEOS_TEB_PEB) +
                                              VIBEOS_PEB_PROCESS_HEAP);
}

void *ga_alloc(size_t n) { return RtlAllocateHeap(heap(), 8u /* HEAP_ZERO_MEMORY */, n); }

void ga_free(void *p) {
    if (p) {
        (void)RtlFreeHeap(heap(), 0, p);
    }
}

void gh_error(uint32_t e) {
    __asm__ __volatile__("movl %0, %%gs:%c1" : : "r"(e), "i"(VIBEOS_TEB_LAST_ERROR) : "memory");
}

/* Windows copies under an exception handler and answers ERROR_NOACCESS for a buffer it
 * cannot write; gdiobj passes a small integer as the buffer on purpose. Here the kernel is
 * asked to copy, which refuses the same. */
int gh_copy_out(void *to, const void *from, uint32_t n) {
    return NtWriteVirtualMemory(VIBEOS_NT_CURRENT_PROCESS, (uint64_t)(uintptr_t)to, from, n, 0) == VIBEOS_STATUS_SUCCESS;
}

/* ---- font files -------------------------------------------------------------------------------- */

typedef struct { uint32_t len; uint64_t root; vibeos_ustring_t *name; uint32_t attributes; void *sd, *qos; } object_t;

/* A file's bytes, mapped: a font is read here and there, and its pages are every program's. */
static uint32_t map_font(vibeos_ustring_t *path, uint32_t from) {
    struct { uint64_t allocated, size; uint32_t links; uint8_t deleting, directory, rest[2]; } about = {0};
    object_t oa = {.len = sizeof(oa), .name = path, .attributes = 0x40u /* OBJ_CASE_INSENSITIVE */};
    vibeos_nt_iosb_t io = {0};
    uint64_t h = 0, section = 0, base = 0, view = 0;
    uint32_t done = 0;

    if (NtOpenFile(&h, 0x00100001u /* SYNCHRONIZE | FILE_READ_DATA */, &oa, &io, 5u,
                   0x60u /* FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE */) != VIBEOS_STATUS_SUCCESS) {
        return 0;
    }
    if (NtQueryInformationFile(h, &io, &about, sizeof(about), 5u /* FileStandardInformation */) == VIBEOS_STATUS_SUCCESS &&
        about.size > 0u && about.size <= 64u << 20 &&
        NtCreateSection(&section, 0xF0005u, 0, 0, 2u /* PAGE_READONLY */, 0x08000000u /* SEC_COMMIT */, h) == VIBEOS_STATUS_SUCCESS) {
        if (NtMapViewOfSection(section, VIBEOS_NT_CURRENT_PROCESS, &base, 0, 0, 0, &view, 2u /* ViewUnmap */, 0, 2u) == VIBEOS_STATUS_SUCCESS) {
            done = gf_add((const uint8_t *)(uintptr_t)base, (uint32_t)about.size, from);
            if (done != 1u) {
                (void)NtUnmapViewOfSection(VIBEOS_NT_CURRENT_PROCESS, base);
            }
        }
        (void)NtClose(section);
    }
    (void)NtClose(h);
    return done != 0u;
}

#define PATH_MAX_ 260u

static int is_font(const wch *name, uint32_t n) {
    const wch *e = name + n - 4;

    return n > 4u && e[0] == '.' && (e[1] | 32) == 't' && (e[2] | 32) == 't' && ((e[3] | 32) == 'f' || (e[3] | 32) == 'c');
}

/* The fonts of a directory and of those in it. `path` has room for PATH_MAX_, and is given back
 * as it was. */
static uint32_t directory(wch *path, uint32_t n, uint32_t depth) {
    uint64_t at[(64u + 2u * PATH_MAX_) / 8u];        /* FILE_DIRECTORY_INFORMATION, one */
    const uint8_t *e = (const uint8_t *)at;
    vibeos_ustring_t name = {.Length = (uint16_t)(2u * n), .MaximumLength = (uint16_t)(2u * n), .Buffer = path};
    object_t oa = {.len = sizeof(oa), .name = &name, .attributes = 0x40u};
    vibeos_nt_iosb_t io = {0};
    uint32_t found = 0;
    uint64_t h = 0;

    if (NtOpenFile(&h, 0x00100001u, &oa, &io, 7u, 0x21u /* FILE_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT */) != VIBEOS_STATUS_SUCCESS) {
        return 0;
    }
    for (uint32_t i = 0; i < 1024u && NtQueryDirectoryFile(h, 0, 0, 0, &io, at, sizeof(at), 1u, 1, 0, i == 0u) == VIBEOS_STATUS_SUCCESS; i++) {
        const uint32_t kind = *(const uint32_t *)(const void *)(e + 56), len = *(const uint32_t *)(const void *)(e + 60) / 2u;
        const wch *s = (const wch *)(const void *)(e + 64);

        if (len >= PATH_MAX_ - 1u - n || (s[0] == '.' && (len == 1u || (len == 2u && s[1] == '.')))) {
            continue;
        }
        path[n] = '\\';
        for (uint32_t k = 0; k < len; k++) {
            path[n + 1u + k] = s[k];
        }
        if ((kind & 0x10u) && depth) {
            found += directory(path, n + 1u + len, depth - 1u);
        } else if (!(kind & 0x10u) && is_font(s, len)) {
            vibeos_ustring_t file = {.Length = (uint16_t)(2u * (n + 1u + len)), .MaximumLength = (uint16_t)(2u * (n + 1u + len)), .Buffer = path};

            found += map_font(&file, 0);
        }
    }
    (void)NtClose(h);
    return found;
}

/* Windows' own directory first, and then where the desktop's programs have theirs. */
uint32_t gh_fonts(const wch *name, uint32_t from) {
    static const char *const places[] = {"\\??\\C:\\Windows\\Fonts", "\\??\\C:\\usr\\share\\fonts"};
    vibeos_ustring_t path = {0};
    wch at[PATH_MAX_];
    uint32_t n = 0;

    if (name) {
        if (RtlDosPathNameToNtPathName_U(name, &path, 0, 0)) {
            n = map_font(&path, from);
            RtlFreeUnicodeString(&path);
        }
        return n;
    }
    for (uint32_t i = 0; i < 2u; i++) {
        uint32_t k = 0;

        for (; places[i][k]; k++) {
            at[k] = (wch)(uint8_t)places[i][k];
        }
        n += directory(at, k, 3);
    }
    return n;
}

int vibeos_gdi32_main(uint64_t instance, uint32_t reason, void *reserved) {
    (void)instance;
    (void)reserved;
    if (reason == 1u) {   /* DLL_PROCESS_ATTACH */
        gdi_start();
    }
    return 1;
}
