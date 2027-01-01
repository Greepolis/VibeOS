/* SPDX-License-Identifier: GPL-3.0-or-later */
/* NT personality: the blocks a process finds in its own memory when it starts
 * (docs/abi/windows.md W1). See vibeos_nt_build_blocks in vibeos/abi_nt.h.
 *
 * On Windows the parent builds the process parameters and the kernel the PEB
 * and the TEB. Here a Windows program's parent is, for now, always a Linux one
 * - a shell, init - so the kernel builds all three from what exec was given:
 * the arguments become one command line, as Windows passes them, and the
 * standard handles name descriptors 0, 1 and 2. NtCreateUserProcess (W6) is
 * where an NT parent supplies its own. */

#include "nt_internal.h"

typedef struct {
    uint8_t *const *pages;
    uint64_t base;
} nt_blk_t;

/* A byte at block offset `off`, whichever page it falls in. */
static void put8(const nt_blk_t *b, uint32_t off, uint8_t v) {
    b->pages[off / 4096u][off % 4096u] = v;
}

static void put16(const nt_blk_t *b, uint32_t off, uint16_t v) {
    put8(b, off, (uint8_t)v);
    put8(b, off + 1u, (uint8_t)(v >> 8));
}

static void put32(const nt_blk_t *b, uint32_t off, uint32_t v) {
    put16(b, off, (uint16_t)v);
    put16(b, off + 2u, (uint16_t)(v >> 16));
}

static void put64(const nt_blk_t *b, uint32_t off, uint64_t v) {
    put32(b, off, (uint32_t)v);
    put32(b, off + 4u, (uint32_t)(v >> 32));
}

/* Append `s`, UTF-8, as UTF-16 at *at, ending before `end`: the number of bytes
 * written, or -1 if it does not fit. A byte that does not begin a well-formed
 * sequence is taken as U+FFFD, as Windows' own conversion does. */
static long put_utf16(const nt_blk_t *b, uint32_t *at, uint32_t end, const char *s) {
    uint32_t start = *at;
    const uint8_t *p = (const uint8_t *)s;

    while (*p) {
        uint32_t c = *p++, need = 0, i;

        if (c >= 0xF0u && c < 0xF8u) {
            c &= 0x07u;
            need = 3;
        } else if (c >= 0xE0u) {
            c &= 0x0Fu;
            need = 2;
        } else if (c >= 0xC0u) {
            c &= 0x1Fu;
            need = 1;
        } else if (c >= 0x80u) {
            c = 0xFFFDu;
        }
        for (i = 0; i < need; i++) {
            if ((*p & 0xC0u) != 0x80u) {
                c = 0xFFFDu;
                break;
            }
            c = (c << 6) | (*p++ & 0x3Fu);
        }
        if (c >= 0x10000u) {
            if (*at + 4u > end) {
                return -1;
            }
            c -= 0x10000u;
            put16(b, *at, (uint16_t)(0xD800u + (c >> 10)));
            put16(b, *at + 2u, (uint16_t)(0xDC00u + (c & 0x3FFu)));
            *at += 4u;
        } else {
            if (*at + 2u > end) {
                return -1;
            }
            put16(b, *at, (uint16_t)c);
            *at += 2u;
        }
    }
    return (long)(*at - start);
}

/* A UNICODE_STRING at `field` naming `len` bytes at block offset `at`, with its
 * terminating zero counted in MaximumLength but not in Length. */
static void put_ustr(const nt_blk_t *b, uint32_t field, uint32_t at, uint32_t len) {
    put16(b, field + VIBEOS_USTR_LENGTH, (uint16_t)len);
    put16(b, field + VIBEOS_USTR_MAXIMUM, (uint16_t)(len + 2u));
    put64(b, field + VIBEOS_USTR_BUFFER, b->base + at);
}

static int needs_quotes(const char *a) {
    if (!*a) {
        return 1;
    }
    for (; *a; a++) {
        if (*a == ' ' || *a == '\t') {
            return 1;
        }
    }
    return 0;
}

/* The program's path as Windows spells it: the kernel's own names are found
 * from drive C:, with the system's directory under its Windows name
 * (nt_vfs_path's inverse). What the kernel calls it went out as it was until
 * GetModuleFileName's answer was opened again and was no path at all
 * (ntdll:thread, WO-016). */
static long put_image_path(const nt_blk_t *b, uint32_t *at, uint32_t end, const char *path) {
    static const char system[] = "/usr/lib/windows";
    const uint32_t start = *at;
    uint32_t i;

    if (path[0] == '/') {
        for (i = 0; system[i] && path[i] == system[i]; i++) {
        }
        if (system[i] == 0 && path[i] == '/') {
            path += i;
            i = put_utf16(b, at, end, "C:/Windows") < 0;
        } else {
            i = put_utf16(b, at, end, "C:") < 0;
        }
        if (i != 0u) {
            return -1;
        }
    }
    if (put_utf16(b, at, end, path) < 0) {
        return -1;
    }
    for (i = start; path[0] == '/' && i < *at; i += 2u) {
        uint8_t *c = &b->pages[i / 4096u][i % 4096u];

        if (c[0] == '/' && c[1] == 0u) {
            c[0] = '\\';
        }
    }
    return (long)(*at - start);
}

/* Is this entry of the environment the kernel's own, and which? 0 for one that
 * is the program's. */
static char carry_kind(const char *e) {
    static const char mark[] = VIBEOS_NT_CARRY;
    uint32_t i;

    for (i = 0; mark[i]; i++) {
        if (e[i] != mark[i]) {
            return 0;
        }
    }
    return e[i] && e[i + 1u] == '=' ? e[i] : '?';
}

/* `n` hex digits at `s`: 1 with their value, or 0. */
static int hex_word(const char *s, uint32_t n, uint32_t *out) {
    uint32_t v = 0, i;

    for (i = 0; i < n; i++) {
        const char c = s[i];

        if (c >= '0' && c <= '9') {
            v = v * 16u + (uint32_t)(c - '0');
        } else if (c >= 'a' && c <= 'f') {
            v = v * 16u + (uint32_t)(c - 'a') + 10u;
        } else {
            return 0;
        }
    }
    *out = v;
    return 1;
}

/* What the process that made this one sent under `kind`, or null. The entry
 * that says for whom is the first of the environment; without it, or meant for
 * another process, there is nothing. */
static const char *carried(const vibeos_nt_start_t *s, char kind) {
    const uint32_t skip = (uint32_t)sizeof(VIBEOS_NT_CARRY) + 1u;   /* the kind and '=' for the NUL */
    uint32_t i, pid;

    if (!s->envp || !s->envp[0] || carry_kind(s->envp[0]) != VIBEOS_NT_CARRY_FOR ||
        !hex_word(s->envp[0] + skip, 8u, &pid) || pid != s->pid) {
        return 0;
    }
    for (i = 0; s->envp[i]; i++) {
        if (carry_kind(s->envp[i]) == kind) {
            return s->envp[i] + skip;
        }
    }
    return 0;
}

/* Of a Linux program's environment, what says where the desktop is: user32 looks there. */
static int of_the_desktop(const char *e) {
    static const char *const names[] = {"WAYLAND_DISPLAY=", "XDG_RUNTIME_DIR="};
    uint32_t n, i;

    for (n = 0; n < 2u; n++) {
        for (i = 0; names[n][i] && e[i] == names[n][i]; i++) {
        }
        if (!names[n][i]) {
            return 1;
        }
    }
    return 0;
}

static uint32_t text_len(const char *s) {
    uint32_t n = 0;

    while (s && s[n]) {
        n++;
    }
    return n;
}

/* The bytes of UTF-8 are never fewer than the units they become. */
uint32_t vibeos_nt_block_pages(const vibeos_nt_start_t *s) {
    uint64_t bytes = VIBEOS_NT_BLOCK_PARAMS + VIBEOS_RUPP_SIZE + 2u * (text_len(s->image_path) + 16u);
    uint32_t i;

    for (i = 0; s->argv && s->argv[i]; i++) {
        bytes += 2u * (text_len(s->argv[i]) + 4u);
    }
    for (i = 0; s->envp && s->envp[i]; i++) {
        bytes += 2u * (text_len(s->envp[i]) + 1u);
    }
    bytes = (bytes + 8u + 4095u) / 4096u;
    return bytes <= VIBEOS_NT_BLOCK_PAGES ? (uint32_t)bytes : 0u;
}

/* `text` and its zero at *at, named by the UNICODE_STRING at `field`. 0, or -1
 * if it does not fit there or is longer than such a string can say. */
static int put_string(const nt_blk_t *b, uint32_t field, uint32_t *at, uint32_t end, const char *text) {
    const uint32_t from = *at;
    const long n = put_utf16(b, at, end - 2u, text);

    if (n < 0 || n > 0xFFFC) {
        return -1;
    }
    put16(b, *at, 0);
    *at += 2u;
    put_ustr(b, field, from, (uint32_t)n);
    return 0;
}

int vibeos_nt_build_blocks(uint8_t *const *pages, uint32_t npages, uint64_t base, const vibeos_nt_start_t *s) {
    static const struct {
        char kind;
        uint16_t field;
    } strings[] = { { VIBEOS_NT_CARRY_DIR, VIBEOS_RUPP_CURDIR_PATH },
                    { VIBEOS_NT_CARRY_TITLE, VIBEOS_RUPP_WINDOW_TITLE },
                    { VIBEOS_NT_CARRY_DESKTOP, VIBEOS_RUPP_DESKTOP_INFO },
                    { VIBEOS_NT_CARRY_SHELL, VIBEOS_RUPP_SHELL_INFO } };
    const char *line = carried(s, VIBEOS_NT_CARRY_LINE), *text;
    nt_blk_t b;
    const uint32_t peb = VIBEOS_NT_BLOCK_PEB;
    const uint32_t rupp = VIBEOS_NT_BLOCK_PARAMS;
    const uint32_t teb = VIBEOS_NT_BLOCK_TEB;
    const uint32_t strings_end = npages * 4096u;
    int ours, desktop = 0;
    uint32_t at = rupp + VIBEOS_RUPP_SIZE;
    uint32_t path_at, cmd_at, i;
    long n;

    b.pages = pages;
    b.base = base;

    /* The strings first: they are what can fail to fit. Each ends with a zero
     * the length does not count, as Windows' do. */
    path_at = at;
    n = put_image_path(&b, &at, strings_end - 2u, s->image_path ? s->image_path : "");
    if (n < 0) {
        return -1;
    }
    put16(&b, at, 0);
    at += 2u;
    put_ustr(&b, rupp + VIBEOS_RUPP_IMAGE_PATH, path_at, (uint32_t)n);

    /* The command line: what the Windows program that made this one wrote, to
     * the letter (WO-122). From a Linux one there are only arguments: joined
     * by spaces, each with spaces in it quoted - what a C runtime splits back
     * into argv. */
    cmd_at = at;
    if (line && put_utf16(&b, &at, strings_end - 2u, line) < 0) {
        return -1;
    }
    for (i = 0; !line && s->argv && s->argv[i]; i++) {
        int q = needs_quotes(s->argv[i]);

        if ((i > 0u && put_utf16(&b, &at, strings_end - 2u, " ") < 0) ||
            (q && put_utf16(&b, &at, strings_end - 2u, "\"") < 0) ||
            put_utf16(&b, &at, strings_end - 2u, s->argv[i]) < 0 ||
            (q && put_utf16(&b, &at, strings_end - 2u, "\"") < 0)) {
            return -1;
        }
    }
    if (at - cmd_at > 0xFFFCu) {
        return -1;   /* longer than a UNICODE_STRING says, and than Windows takes */
    }
    put_ustr(&b, rupp + VIBEOS_RUPP_COMMAND_LINE, cmd_at, at - cmd_at);
    put16(&b, at, 0);
    at += 2u;

    /* The rest of what its creator said of it. */
    for (i = 0; i < sizeof(strings) / sizeof(strings[0]); i++) {
        text = carried(s, strings[i].kind);
        if (text && put_string(&b, rupp + strings[i].field, &at, strings_end, text) != 0) {
            return -1;
        }
    }
    text = carried(s, VIBEOS_NT_CARRY_WINDOW);
    for (i = 0; text && i < VIBEOS_RUPP_WINDOW_WORDS; i++) {
        uint32_t v;

        if (!hex_word(text + 8u * i, 8u, &v)) {
            break;
        }
        put32(&b, rupp + VIBEOS_RUPP_WINDOW + 4u * i, v);
    }
    /* And the environment it was given: NAME=value strings and an empty one.
     * One started by a Linux program gets where the desktop is and no more,
     * and none without: that one's PATH is not Windows'. ntdll moves it to the
     * heap, where it can change. */
    ours = carried(s, VIBEOS_NT_CARRY_FOR) != 0;
    for (i = 0; !ours && s->envp && s->envp[i]; i++) {
        desktop |= of_the_desktop(s->envp[i]);
    }
    if (ours || desktop) {
        const uint32_t from = at;

        for (i = 0; s->envp[i]; i++) {
            if (carry_kind(s->envp[i]) || (!ours && !of_the_desktop(s->envp[i]))) {
                continue;
            }
            if (put_utf16(&b, &at, strings_end - 2u, s->envp[i]) < 0) {
                return -1;
            }
            put16(&b, at, 0);
            at += 2u;
        }
        if (at + 4u > strings_end) {
            return -1;
        }
        put16(&b, at, 0);
        put16(&b, at + 2u, 0);   /* an empty one ends with two as well */
        at += at == from ? 4u : 2u;
        put64(&b, rupp + VIBEOS_RUPP_ENVIRONMENT, base + from);
        put64(&b, rupp + VIBEOS_RUPP_ENVIRONMENT_SIZE, at - from);
    }

    /* RTL_USER_PROCESS_PARAMETERS: normalised - its pointers are addresses, not
     * offsets from the block - with the standard handles. */
    put32(&b, rupp + VIBEOS_RUPP_MAXIMUM_LENGTH, at - rupp);
    put32(&b, rupp + VIBEOS_RUPP_LENGTH, at - rupp);
    put32(&b, rupp + VIBEOS_RUPP_FLAGS, VIBEOS_RUPP_FLAG_NORMALIZED);
    put64(&b, rupp + VIBEOS_RUPP_STD_INPUT, s->std_handle[0]);
    put64(&b, rupp + VIBEOS_RUPP_STD_OUTPUT, s->std_handle[1]);
    put64(&b, rupp + VIBEOS_RUPP_STD_ERROR, s->std_handle[2]);

    /* The PEB. The loader's list (Ldr) and the heap are our ntdll's to set up
     * as it grows; the version is Windows 10's, which is what Wine 9.0
     * reports by default and what its tests expect. */
    put64(&b, peb + VIBEOS_PEB_IMAGE_BASE, s->image_base);
    put64(&b, peb + VIBEOS_PEB_PROCESS_PARAMS, base + rupp);
    put32(&b, peb + VIBEOS_PEB_NUMBER_OF_PROCESSORS, s->processors);
    put32(&b, peb + VIBEOS_PEB_OS_MAJOR, 10u);
    put32(&b, peb + VIBEOS_PEB_OS_MINOR, 0u);
    put16(&b, peb + VIBEOS_PEB_OS_BUILD, 19045u);
    put32(&b, peb + VIBEOS_PEB_OS_PLATFORM, 2u);   /* VER_PLATFORM_WIN32_NT */
    /* Session 1, an interactive user's, as Wine gives every process: the
     * session is where a program's named objects live
     * (\Sessions\1\BaseNamedObjects), and Wine's tests build that path from
     * this field. Session 0 is the services'. */
    put32(&b, peb + VIBEOS_PEB_SESSION_ID, 1u);

    /* The TEB: its own address at 0x30, which is what gs:[0x30] reads, the
     * stack it runs on, who it is, and the PEB. */
    put64(&b, teb + VIBEOS_TEB_EXCEPTION_LIST, ~0ull);   /* no handler: -1 */
    put64(&b, teb + VIBEOS_TEB_STACK_BASE, s->stack_base);
    put64(&b, teb + VIBEOS_TEB_STACK_LIMIT, s->stack_limit);
    put64(&b, teb + VIBEOS_TEB_DEALLOCATION_STACK, s->stack_low);   /* where the reservation begins */
    put64(&b, teb + VIBEOS_TEB_SELF, base + teb);
    put64(&b, teb + VIBEOS_TEB_CLIENT_PROCESS, s->pid);
    put64(&b, teb + VIBEOS_TEB_CLIENT_THREAD, s->tid);
    put64(&b, teb + VIBEOS_TEB_PEB, base + peb);
    return 0;
}
