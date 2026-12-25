/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The Rtl runtime's process-facing parts on the host (docs/abi/windows.md W2):
 * handle tables, PE headers, environment blocks, critical sections, DOS-to-NT
 * path conversion and DbgPrint. The process parameters they read are a byte block
 * (ntrtl_host.c) laid out with include/vibeos/nt_layout.h's offsets. */

#define _GNU_SOURCE
#include <stdarg.h>
#include <stddef.h>
#include <stdlib.h>

#include "ntrtl_test.h"

#define ST_BAD ((vibeos_ntstatus_t)VIBEOS_STATUS_INVALID_PARAMETER)

/* ---- handle tables ------------------------------------------------------------------------ */

static void t_handles(void) {
    size_t before = heap_used_bytes();
    vibeos_rtl_handle_table_t t;
    vibeos_rtl_handle_t *h[40], *got;
    uint32_t idx, i;

    CHECK(sizeof(t) == 0x30, "RTL_HANDLE_TABLE is 0x30 bytes");
    memset(&t, 0xCC, sizeof(t));
    RtlInitializeHandleTable(40, 24, &t);
    CHECK(t.MaxHandleCount == 40 && t.HandleSize == 24 && t.FreeHandles == 0 && t.CommittedHandles == 0 &&
              t.UnCommittedHandles == 0 && t.MaxReservedHandles == 0 && t.Reserved[0] == 0,
          "initialising fills in the counts and clears everything else");
    CHECK(heap_used_bytes() == before, "an unused table owns no memory");
    CHECK(RtlIsValidIndexHandle(&t, 0, &got) == 0, "nothing is valid in a table with no entries");

    for (i = 0; i < 40; i++) {
        idx = 0xFFFF;
        h[i] = RtlAllocateHandle(&t, &idx);
        CHECK(h[i] != 0 && idx == i, "allocation %u gives index %u (got %u)", i, i, idx);
        if (!h[i]) {
            return;
        }
        CHECK((uint8_t *)h[i] == (uint8_t *)t.CommittedHandles + (size_t)i * 24u,
              "entry %u is at base + %u * HandleSize", i, i);
    }
    CHECK(RtlAllocateHandle(&t, &idx) == 0, "the 41st allocation of a 40-entry table fails");
    CHECK(RtlAllocateHandle(&t, 0) == 0, "and again, without an index");

    /* The caller marks an entry allocated; until then it is not valid. */
    CHECK(RtlIsValidIndexHandle(&t, 3, &got) == 0, "an entry nobody marked is not valid");
    CHECK(RtlFreeHandle(&t, h[3]) == 0, "and cannot be freed");
    h[3]->Next = (vibeos_rtl_handle_t *)(uintptr_t)VIBEOS_RTL_HANDLE_ALLOCATED;
    got = 0;
    CHECK(RtlIsValidIndexHandle(&t, 3, &got) == 1 && got == h[3], "marked allocated: valid, and the entry is returned");
    CHECK(RtlIsValidIndexHandle(&t, 3, 0) == 1, "the handle pointer is optional");
    CHECK(RtlIsValidIndexHandle(&t, 40, &got) == 0 && RtlIsValidIndexHandle(&t, 0xFFFFFFFFu, &got) == 0,
          "an index past the end is not valid");
    CHECK(RtlFreeHandle(&t, (vibeos_rtl_handle_t *)((uint8_t *)h[3] + 8)) == 0,
          "a pointer into the middle of an entry cannot be freed");
    {
        vibeos_rtl_handle_t outside;

        outside.Next = (vibeos_rtl_handle_t *)(uintptr_t)1;
        CHECK(RtlFreeHandle(&t, &outside) == 0, "an entry of another table cannot be freed");
    }

    memset((uint8_t *)h[3] + 8, 0xAA, 16);
    CHECK(RtlFreeHandle(&t, h[3]) == 1, "freeing an allocated entry returns TRUE");
    CHECK(RtlIsValidIndexHandle(&t, 3, &got) == 0, "which is then not valid");
    CHECK(RtlFreeHandle(&t, h[3]) == 0, "and cannot be freed twice");
    {
        int clean = 1;

        for (i = 8; i < 24; i++) {
            clean &= ((uint8_t *)h[3])[i] == 0;
        }
        CHECK(clean, "a freed entry's contents are cleared");
    }
    got = RtlAllocateHandle(&t, &idx);
    CHECK(got == h[3] && idx == 3, "the freed entry is the next one allocated (index %u)", idx);
    CHECK(((uint8_t *)got)[8] == 0 && ((uintptr_t)got->Next & 1) == 0, "and comes back clean and not allocated");

    CHECK(RtlDestroyHandleTable(&t) == 0, "destroy returns STATUS_SUCCESS");
    CHECK(t.CommittedHandles == 0 && heap_used_bytes() == before, "and gives the reservation back");

    /* An entry that cannot hold the free-list link, and a table of none. */
    RtlInitializeHandleTable(8, 4, &t);
    CHECK(RtlAllocateHandle(&t, &idx) == 0, "entries too small to chain are refused");
    RtlInitializeHandleTable(0, 16, &t);
    CHECK(RtlAllocateHandle(&t, &idx) == 0, "a table of no entries gives none");
    /* More entries than one commit run, in a table too big to be full at once -
     * and small enough to be reserved from the arena, which is 512 KiB. */
    RtlInitializeHandleTable(20000, 16, &t);
    for (i = 0; i < 1000; i++) {
        got = RtlAllocateHandle(&t, &idx);
        if (!got || idx != i) {
            break;
        }
    }
    CHECK(i == 1000, "1000 allocations from a big table run on in order (stopped at %u)", i);
    RtlDestroyHandleTable(&t);
    RtlInitializeHandleTable(0x10000000u, 0x1000, &t);
    CHECK(RtlAllocateHandle(&t, &idx) == 0, "a reservation larger than the arena fails cleanly");
    RtlDestroyHandleTable(&t);
    CHECK(heap_used_bytes() == before, "nothing leaked");
}

/* ---- PE images ----------------------------------------------------------------------------- */

/* A minimal image written here: headers, a .text and a .data section, and two
 * data directories whose RVAs lie in different places. */
static uint8_t g_img[0x2000];

static void put16(uint8_t *p, uint16_t v) { memcpy(p, &v, 2); }
static void put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }

static void build_image(uint32_t lfanew, int pe32plus) {
    uint8_t *nt = g_img + lfanew, *opt = nt + 24, *sec;

    memset(g_img, 0, sizeof(g_img));
    put16(g_img, 0x5A4D);
    put32(g_img + 0x3C, lfanew);
    put32(nt, 0x4550);
    put16(nt + 4, 0x8664);
    put16(nt + 6, 2);                      /* sections */
    put16(nt + 20, pe32plus ? 240 : 224);  /* SizeOfOptionalHeader */
    put16(opt, pe32plus ? 0x20B : 0x10B);
    put32(opt + 60, 0x200);                /* SizeOfHeaders */
    put32(opt + (pe32plus ? 108 : 92), 16);
    /* directory 1: in .text's range, size 0x30; directory 2: in the headers;
     * directory 3: in .data; directory 4: points nowhere any section covers. */
    {
        uint8_t *dir = opt + (pe32plus ? 112 : 96);

        put32(dir + 1 * 8, 0x1100);
        put32(dir + 1 * 8 + 4, 0x30);
        put32(dir + 2 * 8, 0x80);
        put32(dir + 2 * 8 + 4, 0x10);
        put32(dir + 3 * 8, 0x3010);
        put32(dir + 3 * 8 + 4, 0x20);
        put32(dir + 4 * 8, 0x9000);
        put32(dir + 4 * 8 + 4, 0x8);
    }
    sec = opt + (pe32plus ? 240 : 224);
    memcpy(sec, ".text", 6);
    put32(sec + 8, 0x400);                 /* VirtualSize */
    put32(sec + 12, 0x1000);               /* VirtualAddress */
    put32(sec + 16, 0x200);                /* SizeOfRawData */
    put32(sec + 20, 0x400);                /* PointerToRawData */
    sec += 40;
    memcpy(sec, ".data", 6);
    put32(sec + 8, 0x100);
    put32(sec + 12, 0x3000);
    put32(sec + 16, 0x200);
    put32(sec + 20, 0x800);
}

/* One type by number (6, strings: block 1, in two languages) and one by name
 * ("BIN", a resource "A" in French), at RVA 0x1800. */
static void res_table(uint32_t at, uint32_t named, uint32_t ids) {
    put16(g_img + 0x1800 + at + 12, (uint16_t)named);
    put16(g_img + 0x1800 + at + 14, (uint16_t)ids);
}

static void res_entry(uint32_t at, uint32_t id, uint32_t to) {
    put32(g_img + 0x1800 + at, id);
    put32(g_img + 0x1800 + at + 4, to);
}

static void t_resources(void) {
    static const vibeos_wchar_t bin[] = { 'B', 'I', 'N', 0 }, bi[] = { 'B', 'I', 0 }, a[] = { 'A', 0 };
    uint64_t str[3] = { 6, 1, 0x410 }, own[3] = { (uint64_t)(uintptr_t)bin, (uint64_t)(uintptr_t)a, 0 };
    const void *e = 0;
    const vibeos_wchar_t *s;
    void *data = 0;
    uint32_t n = 0;

    memset(g_img, 0xEE, sizeof(g_img));
    build_image(0x80, 1);
    memset(g_img + 0x1800, 0, 0x200);
    put32(g_img + 0x80 + 24 + 56, 0x2000);         /* SizeOfImage */
    put32(g_img + 0x80 + 24 + 112 + 16, 0x1800);
    put32(g_img + 0x80 + 24 + 112 + 20, 0x200);
    res_table(0, 1, 1);
    res_entry(0x10, 0x80000180u, 0x80000060u);
    res_entry(0x18, 6, 0x80000020u);
    res_table(0x20, 0, 1);
    res_entry(0x30, 1, 0x80000040u);
    res_table(0x40, 0, 2);
    res_entry(0x50, 0x409, 0x100);
    res_entry(0x58, 0x410, 0x110);
    res_table(0x60, 1, 0);
    res_entry(0x70, 0x80000188u, 0x80000080u);
    res_table(0x80, 0, 1);
    res_entry(0x90, 0x40C, 0x120);
    res_entry(0x100, 0x1980, 10);                  /* leaves: an RVA and a size */
    res_entry(0x110, 0x1990, 8);
    res_entry(0x120, 0x1990, 0x1000);
    put16(g_img + 0x1980, 3);                      /* "BIN", and as strings: 0 is "BIN" */
    put16(g_img + 0x1982, 'B');
    put16(g_img + 0x1984, 'I');
    put16(g_img + 0x1986, 'N');
    put16(g_img + 0x1988, 1);
    put16(g_img + 0x198A, 'A');
    put16(g_img + 0x1990, 0);                      /* 0 is empty, 1 is "xy", 2 is cut off */
    put16(g_img + 0x1992, 2);
    put16(g_img + 0x1994, 'x');
    put16(g_img + 0x1996, 'y');
    put16(g_img + 0x1998, 1);

    CHECK(LdrFindResource_U(g_img, str, 3, &e) == 0 && e == g_img + 0x1910, "type, name and language lead to the leaf");
    CHECK(LdrAccessResource(g_img, e, &data, &n) == 0 && data == g_img + 0x1990 && n == 8, "which says where and how much");
    str[2] = 0x810;
    CHECK(LdrFindResource_U(g_img, str, 3, &e) == (vibeos_ntstatus_t)0xC0000204u, "a language it does not have");
    str[2] = 0;
    CHECK(LdrFindResource_U(g_img, str, 3, &e) == 0 && e == g_img + 0x1900, "no language in particular: English first");
    CHECK(LdrFindResource_U(g_img, own, 3, &e) == 0 && e == g_img + 0x1920, "by name, and then whatever language there is");
    CHECK(LdrAccessResource(g_img, e, &data, &n) == (vibeos_ntstatus_t)0xC0000089u, "a leaf that leaves the image is refused");
    own[0] = (uint64_t)(uintptr_t)bi;
    CHECK(LdrFindResource_U(g_img, own, 3, &e) == (vibeos_ntstatus_t)0xC000008Au, "the start of a name is not the name");
    str[1] = 2;
    CHECK(LdrFindResource_U(g_img, str, 3, &e) == (vibeos_ntstatus_t)0xC000008Bu, "a name it does not have");
    s = vibeos_ntdll_string(g_img, 0, &n);
    CHECK(s && n == 3 && s[0] == 'B' && s[2] == 'N', "string 0 of the English block");
    CHECK(vibeos_ntdll_string(g_img, 1, &n) == 0, "string 1 runs past the block's bytes");
    CHECK(vibeos_ntdll_string(g_img, 16, &n) == 0, "and there is no second block");
    res_table(0, 1, 0xFFFF);
    CHECK(LdrFindResource_U(g_img, own, 3, &e) != 0, "a table larger than the directory is not read");
    str[0] = 7;                                    /* an entry the directory's end is in front of */
    str[1] = 1;
    str[2] = 0x410;
    res_entry(0x200, 7, 0x80000020u);
    CHECK(LdrFindResource_U(g_img, str, 3, &e) != 0, "nor is what lies past the directory");
    put32(g_img + 0x80 + 24 + 112 + 16, 0);
    CHECK(LdrFindResource_U(g_img, str, 3, &e) == (vibeos_ntstatus_t)0xC0000089u, "no resources at all");
}

/* An image whose message table has ids 5 to 6 and 0x80000001: an ANSI one, a
 * wide one, and one whose length runs past the table. */
static void t_find_message(void) {
    const void *e = 0;
    uint8_t *m = g_img + 0x1980;

    memset(g_img, 0, sizeof(g_img));
    build_image(0x80, 1);
    put32(g_img + 0x80 + 24 + 56, 0x2000);         /* SizeOfImage */
    put32(g_img + 0x80 + 24 + 112 + 16, 0x1800);
    put32(g_img + 0x80 + 24 + 112 + 20, 0x200);
    res_table(0, 0, 1);
    res_entry(0x10, 11, 0x80000020u);
    res_table(0x20, 0, 1);
    res_entry(0x30, 1, 0x80000040u);
    res_table(0x40, 0, 1);
    res_entry(0x50, 0x409, 0x100);
    res_entry(0x100, 0x1980, 56);
    put32(m, 2);
    put32(m + 4, 5);
    put32(m + 8, 6);
    put32(m + 12, 28);
    put32(m + 16, 0x80000001u);
    put32(m + 20, 0x80000001u);
    put32(m + 24, 48);
    put16(m + 28, 8);
    memcpy(m + 32, "abc", 4);
    put16(m + 36, 8);
    put16(m + 38, 1);
    put16(m + 40, 'w');
    put16(m + 48, 10);
    CHECK(RtlFindMessage(g_img, 11, 0, 5, &e) == 0 && e == m + 28, "the first of a range");
    CHECK(RtlFindMessage(g_img, 11, 0, 6, &e) == 0 && e == m + 36, "the next is behind it");
    CHECK(RtlFindMessage(g_img, 11, 0, 7, &e) == (vibeos_ntstatus_t)0xC0000109u &&
              RtlFindMessage(g_img, 11, 0, 4, &e) == (vibeos_ntstatus_t)0xC0000109u, "an id between the ranges");
    CHECK(RtlFindMessage(g_img, 11, 0, 0x80000001u, &e) == (vibeos_ntstatus_t)0xC0000109u, "an entry that leaves the table");
    m[35] = 'd';
    CHECK(RtlFindMessage(g_img, 11, 0, 5, &e) == (vibeos_ntstatus_t)0xC0000109u, "a text that has no end");
    put32(m, 5);
    CHECK(RtlFindMessage(g_img, 11, 0, 6, &e) == (vibeos_ntstatus_t)0xC0000109u, "more ranges than the table holds");
    CHECK(RtlFindMessage(g_img, 12, 0, 6, &e) == (vibeos_ntstatus_t)0xC000008Au, "no table");
}

static vibeos_wchar_t g_msg[80];
static uint32_t g_msg_bytes;

/* Message `src` with `slots` for arguments, by width: as text it must be `want`. */
static int msg_is(const char *src, uint32_t width, int ignore, int array, const uint64_t *slots, const char *want) {
    vibeos_wchar_t w[80];
    const uint64_t *at = slots;
    uint32_t i, n = (uint32_t)strlen(want);

    for (i = 0; i < 79u && src[i]; i++) {
        w[i] = (vibeos_wchar_t)src[i];
    }
    w[i] = 0;
    memset(g_msg, 0x23, sizeof(g_msg));
    g_msg_bytes = 0;
    if (RtlFormatMessage(w, width, ignore != 0, 1, array != 0, array ? (void *)(uintptr_t)slots : (void *)&at, g_msg,
                         sizeof(g_msg), &g_msg_bytes) != 0 || g_msg_bytes != 2u * n + 2u) {
        return 0;
    }
    for (i = 0; i <= n; i++) {
        if (g_msg[i] != (vibeos_wchar_t)(unsigned char)want[i]) {
            return 0;
        }
    }
    return width != 0u || g_msg[n + 1u] == 0x2323;   /* a run of spaces gone leaves what was moved */
}

/* The expectations are those of Wine's kernel32:format_msg, which Windows gave. */
static void t_format_message(void) {
    static const vibeos_wchar_t w_arg[] = { 'w', 'x', 0 }, two[] = { '%', '1', ' ', '%', '2', 0 }, end[] = { 'a', '%', 0 },
                                 open[] = { '%', '1', '!', 's', 0 };
    const uint64_t s[2] = { (uint64_t)(uintptr_t)"eaten", (uint64_t)(uintptr_t)"left" }, *at = s;
    const uint64_t v[6] = { 5, 3, 1, 6, 4, 2 }, v2[5] = { 5, 3, 1, 4, 2 }, ar[6] = { 6, 4, 2, 5, 3, 1 };
    const uint64_t neg[1] = { (uint64_t)-1 }, big[1] = { 0xFFFFFFFFFFFFFFFFull }, k[1] = { 0x1AB }, c[1] = { 'x' };
    const uint64_t w1[1] = { (uint64_t)(uintptr_t)w_arg }, null_[1] = { 0 };

    CHECK(msg_is("test", 0, 0, 0, s, "test") && msg_is("", 0, 0, 0, s, ""), "text");
    CHECK(msg_is("hi\n", 0, 0, 0, s, "hi\r\n") && msg_is("\r\r\n", 0, 1, 0, s, "\r\n\r\n"), "its line ends");
    CHECK(msg_is("a%n%r%t%%%.%!% %0z", 0, 0, 0, s, "a\r\n\r\t%.! "), "the escapes, and the end");
    CHECK(msg_is("%n%%% %.%1!s!%0z", 0, 1, 0, s, "\r\n%%% %.%1!s!"), "inserts ignored are left as they are");
    CHECK(msg_is("%1 %2!5.2s!|%2!-3.1s!|", 0, 0, 0, s, "eaten    le|l  |"), "strings");
    CHECK(msg_is("%1!S!%1!ls!%1!ws!", 0, 0, 0, w1, "wxwxwx") && msg_is("%1", 0, 0, 0, null_, "(null)"), "of the other form, and none");
    CHECK(msg_is("%1!4X!|%1!-4x!|%1!#x!|%1!05u!|%1!.4d!|%1!+d!", 0, 0, 0, k, " 1AB|1ab |0x1ab|00427|0427|+427"), "numbers");
    CHECK(msg_is("%1!d! %1!u! %1!hd! %1!I64d!", 0, 0, 0, neg, "-1 4294967295 -1 -1") &&
              msg_is("%1!I64u!", 0, 0, 0, big, "18446744073709551615") && msg_is("%1!3c!%1!-2c!|", 0, 0, 0, c, "  xx |"),
          "and their sizes");
    CHECK(msg_is("%1!*.*u!,%1!*.*u!", 0, 0, 0, v2, "  001, 0002") && msg_is("%1!*.*u!,%3!*.*u!", 0, 0, 0, v, "  001,  0002"),
          "stars take arguments, one fewer than they take");
    CHECK(msg_is("%1!*.*u!,%1!*.*u!", 0, 0, 1, ar, "  0002, 00003") && msg_is("%1!*.*u!,%4!*.*u!", 0, 0, 1, ar, "  0002,  001"),
          "but not out of an array");
    CHECK(msg_is("short long line", 20, 0, 0, s, "short long line") && msg_is("short long line", 11, 0, 0, s, "short long\r\nline") &&
              msg_is("short long line", 10, 0, 0, s, "short\r\nlong line"), "a line is shorter than the width");
    CHECK(msg_is("short long    line", 16, 0, 0, s, "short long\r\nline") &&
              msg_is("short long    wordlongerthanaline", 12, 0, 0, s, "short long\r\n\r\nwordlongerth\r\nanaline") &&
              msg_is("   shortlong line", 11, 0, 0, s, "\r\nshortlong\r\nline") &&
              msg_is("                ", 5, 0, 0, s, "\r\n\r\n\r\n "), "the spaces it breaks at go");
    CHECK(msg_is("shortlon", 8, 0, 0, s, "shortlon\r\n") && msg_is("shortlongline", 8, 0, 0, s, "shortlon\r\ngline"), "or inside a word");
    CHECK(msg_is("short%nlong line", 8, 0, 0, s, "short\r\nlong\r\nline") && msg_is("short%rlong line", 8, 0, 0, s, "short\rlong\r\nline") &&
              msg_is("short\nlong line", 11, 0, 0, s, "short long\r\nline") && msg_is("hi\r\n", ~0u, 0, 0, s, "hi "),
          "a break of its own starts a line, the source's is a space");
    memset(g_msg, 0x23, sizeof(g_msg));
    CHECK(RtlFormatMessage(two, 0, 0, 1, 0, &at, g_msg, 8, 0) == (vibeos_ntstatus_t)VIBEOS_STATUS_BUFFER_OVERFLOW && at == s + 1 &&
              g_msg[2] == 't' && g_msg[3] == 0 && g_msg[4] == 0x2323, "what does not fit is cut, the rest not taken");
    CHECK(RtlFormatMessage(two, 0, 0, 1, 0, &at, g_msg, 0, 0) == (vibeos_ntstatus_t)VIBEOS_STATUS_BUFFER_OVERFLOW &&
              g_msg[0] == 'e', "no room at all");
    CHECK(RtlFormatMessage(end, 0, 0, 1, 0, &at, g_msg, sizeof(g_msg), 0) == (vibeos_ntstatus_t)VIBEOS_STATUS_INVALID_PARAMETER &&
              RtlFormatMessage(open, 0, 0, 1, 0, &at, g_msg, sizeof(g_msg), 0) == (vibeos_ntstatus_t)VIBEOS_STATUS_INVALID_PARAMETER &&
              RtlFormatMessage(two, 0, 0, 1, 0, 0, g_msg, sizeof(g_msg), 0) == (vibeos_ntstatus_t)VIBEOS_STATUS_INVALID_PARAMETER,
          "an escape or a format cut off, and no arguments");
}

static void t_image_synthetic(void) {
    vibeos_image_nt_headers64_t *h;
    uint32_t sz;

    build_image(0x80, 1);
    h = RtlImageNtHeader(g_img);
    CHECK(h == (vibeos_image_nt_headers64_t *)(g_img + 0x80), "RtlImageNtHeader returns base + e_lfanew");
    CHECK(h && h->Signature == 0x4550 && h->OptionalHeader.Magic == 0x20B && h->FileHeader.NumberOfSections == 2,
          "and the structure reads through it");

    CHECK(RtlImageNtHeader(0) == 0, "NULL: no headers");
    g_img[0] = 'Z';
    CHECK(RtlImageNtHeader(g_img) == 0, "no MZ: no headers");
    g_img[0] = 'M';
    g_img[0x80] = 'X';
    CHECK(RtlImageNtHeader(g_img) == 0, "no PE signature: no headers");
    g_img[0x80] = 'P';
    CHECK(RtlImageNtHeader(g_img) != 0, "restored, they are found again");
    put32(g_img + 0x3C, 0x10000000u);
    CHECK(RtlImageNtHeader(g_img) == 0, "an e_lfanew of 256 MiB or more is refused");
    put32(g_img + 0x3C, 0xFFFFFFFFu);
    CHECK(RtlImageNtHeader(g_img) == 0, "and so is -1");
    build_image(0x1E00, 1);
    CHECK(RtlImageNtHeader(g_img) == (vibeos_image_nt_headers64_t *)(g_img + 0x1E00), "a far header is found");

    build_image(0x80, 1);
    sz = 0xDEAD;
    CHECK(RtlImageDirectoryEntryToData(g_img, 1, 1, &sz) == g_img + 0x1100 && sz == 0x30,
          "mapped as an image: base + RVA, and the size");
    sz = 0xDEAD;
    CHECK(RtlImageDirectoryEntryToData(g_img, 0, 1, &sz) == g_img + 0x400 + 0x100 && sz == 0x30,
          "as a file: RVA 0x1100 is 0x100 into .text, whose bytes start at 0x400");
    CHECK(RtlImageDirectoryEntryToData(g_img, 0, 3, &sz) == g_img + 0x800 + 0x10 && sz == 0x20,
          "as a file, in the second section");
    CHECK(RtlImageDirectoryEntryToData(g_img, 0, 2, &sz) == g_img + 0x80 && sz == 0x10,
          "as a file, an RVA in the headers is an offset from the start");
    sz = 0xDEAD;
    CHECK(RtlImageDirectoryEntryToData(g_img, 0, 4, &sz) == 0, "as a file, an RVA no section covers has no address");
    CHECK(RtlImageDirectoryEntryToData(g_img, 1, 4, &sz) == (void *)((uintptr_t)g_img + 0x9000), "though mapped it is just base + RVA");
    sz = 0xDEAD;
    CHECK(RtlImageDirectoryEntryToData(g_img, 1, 0, &sz) == 0 && sz == 0xDEAD,
          "an empty directory has no address, and the size is left alone");
    CHECK(RtlImageDirectoryEntryToData(g_img, 1, 16, &sz) == 0 && RtlImageDirectoryEntryToData(g_img, 1, 0xFFFF, &sz) == 0,
          "a directory index past the table has none");
    CHECK(RtlImageDirectoryEntryToData(g_img, 1, 1, 0) == g_img + 0x1100, "the size pointer is optional");
    put32(g_img + 0x80 + 24 + 108, 3);
    CHECK(RtlImageDirectoryEntryToData(g_img, 1, 3, &sz) == 0, "NumberOfRvaAndSizes bounds the directories");
    CHECK(RtlImageDirectoryEntryToData(g_img, 1, 2, &sz) != 0, "inside the bound they are found");
    g_img[0] = 0;
    CHECK(RtlImageDirectoryEntryToData(g_img, 1, 1, &sz) == 0, "not an image: no directories");

    build_image(0x80, 0);
    CHECK(RtlImageDirectoryEntryToData(g_img, 1, 1, &sz) == g_img + 0x1100 && sz == 0x30,
          "a PE32 image keeps its directories 16 bytes earlier, and is read there");
    CHECK(RtlImageDirectoryEntryToData(g_img, 0, 3, &sz) == g_img + 0x810, "also as a file");
    put32(g_img + 0x80 + 24 + 92, 3);
    CHECK(RtlImageDirectoryEntryToData(g_img, 1, 3, &sz) == 0 && RtlImageDirectoryEntryToData(g_img, 1, 2, &sz) != 0,
          "a PE32 image's NumberOfRvaAndSizes is read at its own offset and bounds the directories");
    put16(g_img + 0x80 + 24, 0x1234);
    CHECK(RtlImageDirectoryEntryToData(g_img, 1, 1, &sz) == 0, "an optional header of an unknown kind has none");
}

#ifdef VIBEOS_PE_FIXTURE_DIR
/* Only with the fixture: without mingw-w64 there is nothing to read, and the
 * function would be defined and unused - an error under -Werror, which is how
 * every CI job without mingw failed to build this file. */
static uint8_t *slurp(const char *name, size_t *len) {
    char path[512];
    FILE *f;
    uint8_t *b;

    snprintf(path, sizeof(path), "%s/%s", VIBEOS_PE_FIXTURE_DIR, name);
    f = fopen(path, "rb");
    if (!f) {
        return 0;
    }
    fseek(f, 0, SEEK_END);
    *len = (size_t)ftell(f);
    fseek(f, 0, SEEK_SET);
    b = (uint8_t *)malloc(*len + 1);
    if (b && fread(b, 1, *len, f) != *len) {
        free(b);
        b = 0;
    }
    if (b) {
        b[*len] = 0;
    }
    fclose(f);
    return b;
}
#endif

/* The same functions on an image mingw-w64's linker wrote, with objdump's account
 * of it - the directories' RVAs and sizes from -p, the sections' addresses and
 * file offsets from -h - as the answer neither the code nor this test produced. */
static void t_image_mingw(void) {
#ifdef VIBEOS_PE_FIXTURE_DIR
    size_t flen = 0, hlen = 0, plen = 0;
    uint8_t *file = slurp("pe_fixture.exe", &flen);
    char *htxt = (char *)slurp("pe_fixture.h.txt", &hlen);
    char *ptxt = (char *)slurp("pe_fixture.p.txt", &plen);
    struct { uint64_t rva, size, off; } sec[16];
    struct { uint32_t rva, size; } dir[16];
    int nsec = 0, ndir = 0, i;
    uint64_t image_base = 0, entry = 0, size_of_image = 0;
    char *line, *save;
    vibeos_image_nt_headers64_t *nt;
    uint8_t *mapped;

    if (!file || !htxt || !ptxt) {
        printf("  ntrtl: the mingw-w64 fixture's files were not found; RtlImageNtHeader is tested on images "
               "written here only\n");
        free(file);
        free(htxt);
        free(ptxt);
        return;
    }
    memset(dir, 0, sizeof(dir));
    /* objdump -h: one line per section - index, name, size, VMA, LMA, file
     * offset - and continuation lines of flags, which do not parse. */
    for (line = strtok_r(htxt, "\n", &save); line; line = strtok_r(0, "\n", &save)) {
        int idx;
        char name[32];
        unsigned long long size, vma, lma, off;

        if (sscanf(line, " %d %31s %llx %llx %llx %llx", &idx, name, &size, &vma, &lma, &off) == 6 && nsec < 16) {
            sec[nsec].rva = vma;          /* still with the base on */
            sec[nsec].size = size;
            sec[nsec].off = off;
            nsec++;
        }
    }
    /* objdump -p: the optional header's fields by name, and the data
     * directory as "Entry <n> <rva> <size>". */
    for (line = strtok_r(ptxt, "\n", &save); line; line = strtok_r(0, "\n", &save)) {
        unsigned long long v;
        unsigned e, sz;
        unsigned long long rva;

        if (sscanf(line, "ImageBase %llx", &v) == 1) image_base = v;
        if (sscanf(line, "AddressOfEntryPoint %llx", &v) == 1) entry = v;
        if (sscanf(line, "SizeOfImage %llx", &v) == 1) size_of_image = v;
        if (sscanf(line, "Entry %x %llx %x", &e, &rva, &sz) == 3 && e < 16) {
            dir[e].rva = (uint32_t)rva;
            dir[e].size = sz;
            ndir++;
        }
    }
    CHECK(nsec >= 5 && ndir == 16 && image_base != 0, "objdump's sections and directories were read (%d, %d)", nsec, ndir);
    for (i = 0; i < nsec; i++) {
        sec[i].rva -= image_base;
    }

    nt = RtlImageNtHeader(file);
    CHECK(nt != 0, "RtlImageNtHeader finds the headers of mingw-w64's image");
    if (nt) {
        CHECK(nt->OptionalHeader.ImageBase == image_base && nt->OptionalHeader.AddressOfEntryPoint == entry &&
                  nt->OptionalHeader.SizeOfImage == size_of_image && nt->OptionalHeader.Magic == 0x20B &&
                  nt->FileHeader.NumberOfSections == nsec,
              "ImageBase, entry point, SizeOfImage and section count agree with objdump");
    }

    /* The image as the loader would map it: headers, then each section at its RVA. */
    mapped = (uint8_t *)calloc(1, (size_t)size_of_image);
    memcpy(mapped, file, 0x400);
    for (i = 0; i < nsec; i++) {
        if (sec[i].off != 0 && sec[i].off + sec[i].size <= flen) {
            memcpy(mapped + sec[i].rva, file + sec[i].off, (size_t)sec[i].size);
        }
    }
    /* Each directory asked of the file as it lies on disk and of the image as
     * mapped: two addresses objdump's numbers predict, and the same bytes at
     * both. */
    for (i = 0; i < 16; i++) {
        uint32_t sz = 0xDEAD;
        void *flat = RtlImageDirectoryEntryToData(file, 0, (uint16_t)i, &sz);
        void *map = RtlImageDirectoryEntryToData(mapped, 1, (uint16_t)i, &sz);
        int s;

        if (dir[i].rva == 0) {
            CHECK(flat == 0 && map == 0, "directory %d is empty in the image: no address either way", i);
            continue;
        }
        CHECK(map == mapped + dir[i].rva, "directory %d mapped: base + RVA 0x%x", i, dir[i].rva);
        for (s = 0; s < nsec; s++) {
            if (dir[i].rva >= sec[s].rva && dir[i].rva < sec[s].rva + sec[s].size) {
                CHECK(flat == file + sec[s].off + (dir[i].rva - sec[s].rva),
                      "directory %d in the file: section %d's offset + %llu", i, s,
                      (unsigned long long)(dir[i].rva - sec[s].rva));
                break;
            }
        }
        sz = 0xDEAD;
        (void)RtlImageDirectoryEntryToData(file, 0, (uint16_t)i, &sz);
        CHECK(sz == dir[i].size, "directory %d: size 0x%x as objdump says (got 0x%x)", i, dir[i].size, sz);
        if (flat && map) {
            CHECK(!memcmp(flat, map, dir[i].size), "directory %d: the same bytes in the file and in the mapped image", i);
        }
    }
    free(mapped);
    free(file);
    free(htxt);
    free(ptxt);
#else
    printf("  ntrtl: mingw-w64 fixture absent (x86_64-w64-mingw32-gcc not found): PE reading is tested only "
           "on images this file writes\n");
#endif
}

/* ---- environment ---------------------------------------------------------------------------- */

static void set_process_env(vibeos_wchar_t *e) {
    uint64_t v = (uint64_t)(uintptr_t)e;

    memcpy(g_host_params + VIBEOS_RUPP_ENVIRONMENT, &v, 8);
}

static vibeos_wchar_t *get_process_env(void) {
    uint64_t v;

    memcpy(&v, g_host_params + VIBEOS_RUPP_ENVIRONMENT, 8);
    return (vibeos_wchar_t *)(uintptr_t)v;
}

/* True if the block is exactly spec, whose '|' stand for the NULs between strings;
 * the block's own terminating NUL follows the last. */
static int block_is(const vibeos_wchar_t *e, const char *spec) {
    size_t i, n = strlen(spec);

    if (!e) {
        return 0;
    }
    for (i = 0; i < n; i++) {
        if (e[i] != (spec[i] == '|' ? 0 : (unsigned char)spec[i])) {
            return 0;
        }
    }
    return e[n] == 0;
}

static vibeos_ntstatus_t setvar(vibeos_wchar_t **env, const char *name, const char *value) {
    vibeos_wchar_t nb[64], vb[64];
    vibeos_ustring_t n, v;

    ustr(&n, nb, name);
    if (!value) {
        return RtlSetEnvironmentVariable(env, &n, 0);
    }
    ustr(&v, vb, value);
    return RtlSetEnvironmentVariable(env, &n, &v);
}

static vibeos_ntstatus_t getvar(vibeos_wchar_t *env, const char *name, vibeos_wchar_t *out, unsigned cap_bytes,
                                uint16_t *len) {
    vibeos_wchar_t nb[64];
    vibeos_ustring_t n, v;
    vibeos_ntstatus_t st;

    ustr(&n, nb, name);
    v.Buffer = out;
    v.Length = 0xFFFF;
    v.MaximumLength = (uint16_t)cap_bytes;
    st = RtlQueryEnvironmentVariable_U(env, &n, &v);
    *len = v.Length;
    return st;
}

static void t_environment(void) {
    size_t before = heap_used_bytes();
    vibeos_wchar_t *env = 0, *old, out[32];
    vibeos_ntstatus_t st;
    uint16_t len;
    void *prev;

    memset(g_host_params, 0, sizeof(g_host_params));
    g_host_params_present = 1;

    /* The process has no block: every query comes back "not found". */
    st = getvar(0, "PATH", out, sizeof(out), &len);
    CHECK(st == (vibeos_ntstatus_t)VIBEOS_STATUS_VARIABLE_NOT_FOUND, "no environment: STATUS_VARIABLE_NOT_FOUND (%08x)",
          (unsigned)st);

    CHECK(RtlCreateEnvironment(0, &env) == 0 && env && env[0] == 0 && env[1] == 0, "a new block is empty and doubly terminated");
    CHECK(getvar(env, "A", out, sizeof(out), &len) == (vibeos_ntstatus_t)VIBEOS_STATUS_VARIABLE_NOT_FOUND,
          "an empty block has no variables");
    CHECK(RtlCreateEnvironment(0, 0) == ST_BAD, "a NULL result pointer is refused");

    CHECK(setvar(&env, "Path", "C:\\bin") == 0 && block_is(env, "Path=C:\\bin|"), "one variable");
    CHECK(setvar(&env, "TEMP", "C:\\tmp") == 0 && block_is(env, "Path=C:\\bin|TEMP=C:\\tmp|"), "a second goes on the end");
    CHECK(setvar(&env, "PATH", "D:\\x") == 0 && block_is(env, "Path=D:\\x|TEMP=C:\\tmp|"),
          "setting an existing name (any case) replaces its value where it stands, keeping the name as first written");
    CHECK(setvar(&env, "e", "") == 0 && block_is(env, "Path=D:\\x|TEMP=C:\\tmp|e=|"), "an empty value is a value");
    CHECK(setvar(&env, "=C:", "C:\\dir") == 0 && block_is(env, "Path=D:\\x|TEMP=C:\\tmp|e=|=C:=C:\\dir|"),
          "a name may begin with '='");

    memset(out, 0xEE, sizeof(out));
    st = getvar(env, "path", out, sizeof(out), &len);
    CHECK(st == 0 && len == 8 && out[0] == 'D' && out[3] == 'x' && out[4] == 0,
          "query: any case matches, Length is bytes without a terminator, a NUL follows when it fits");
    memset(out, 0xEE, sizeof(out));
    st = getvar(env, "Path", out, 8, &len);
    CHECK(st == 0 && len == 8 && out[3] == 'x' && out[4] == 0xEEEE, "a buffer of exactly Length bytes succeeds without the NUL");
    memset(out, 0xEE, sizeof(out));
    st = getvar(env, "Path", out, 6, &len);
    CHECK(st == (vibeos_ntstatus_t)VIBEOS_STATUS_BUFFER_TOO_SMALL && len == 8 && out[0] == 0xEEEE,
          "too small: STATUS_BUFFER_TOO_SMALL, Length says what is needed, nothing copied (%08x, %u)", (unsigned)st, len);
    st = getvar(env, "e", out, 0, &len);
    CHECK(st == 0 && len == 0, "an empty value fits an empty buffer");
    CHECK(getvar(env, "TE", out, sizeof(out), &len) == (vibeos_ntstatus_t)VIBEOS_STATUS_VARIABLE_NOT_FOUND &&
              getvar(env, "TEMPS", out, sizeof(out), &len) == (vibeos_ntstatus_t)VIBEOS_STATUS_VARIABLE_NOT_FOUND,
          "a name must match whole: neither a prefix nor a longer name");
    CHECK(getvar(env, "=C:", out, sizeof(out), &len) == 0 && len == 12, "the '='-named variable is found by its name");
    CHECK(getvar(env, "", out, sizeof(out), &len) == (vibeos_ntstatus_t)VIBEOS_STATUS_VARIABLE_NOT_FOUND,
          "an empty name is not found");
    {
        vibeos_ustring_t n;
        vibeos_wchar_t nb[4];

        ustr(&n, nb, "A");
        CHECK(RtlQueryEnvironmentVariable_U(env, 0, &n) == ST_BAD && RtlQueryEnvironmentVariable_U(env, &n, 0) == ST_BAD,
              "NULL name or value is refused");
    }
    {
        vibeos_wchar_t sb[64], db[32];
        vibeos_ustring_t s, d;
        uint32_t need = 0;

        /* WO-087, WO-094: what a REG_EXPAND_SZ goes through. */
        ustr(&s, sb, "<%PATH%>%no%%");
        d.Buffer = db;
        d.Length = 0;
        d.MaximumLength = (uint16_t)sizeof(db);
        st = RtlExpandEnvironmentStrings_U(env, &s, &d, &need);
        CHECK(st == 0 && d.Length == 22 && need == 24 && db[0] == '<' && db[1] == 'D' && db[4] == 'x' &&
                  db[5] == '>' && db[6] == '%' && db[10] == '%' && db[11] == 0,
              "expand: a value for a name in any case, an unknown name and a lone %% as written (%08x, %u, %u)",
              (unsigned)st, d.Length, need);
        d.MaximumLength = 22;
        need = 0;
        st = RtlExpandEnvironmentStrings_U(env, &s, &d, &need);
        CHECK(st == (vibeos_ntstatus_t)VIBEOS_STATUS_BUFFER_TOO_SMALL && need == 24,
              "expand: no room for the terminator is too small, and says what is needed (%08x, %u)", (unsigned)st, need);
    }

    CHECK(setvar(&env, "temp", 0) == 0 && block_is(env, "Path=D:\\x|e=|=C:=C:\\dir|"), "a NULL value deletes");
    CHECK(setvar(&env, "TEMP", 0) == (vibeos_ntstatus_t)VIBEOS_STATUS_VARIABLE_NOT_FOUND &&
              block_is(env, "Path=D:\\x|e=|=C:=C:\\dir|"),
          "deleting what is not there is STATUS_VARIABLE_NOT_FOUND and changes nothing");
    CHECK(setvar(&env, "A=B", "x") == ST_BAD && setvar(&env, "=", "x") == ST_BAD && setvar(&env, "AB=", "x") == ST_BAD,
          "a name with '=' in it, but not first, is refused");
    CHECK(setvar(&env, "", "x") == ST_BAD, "an empty name is refused");
    {
        vibeos_ustring_t v;
        vibeos_wchar_t vb[4];

        ustr(&v, vb, "x");
        CHECK(RtlSetEnvironmentVariable(&env, 0, &v) == ST_BAD, "a NULL name is refused");
    }
    CHECK(block_is(env, "Path=D:\\x|e=|=C:=C:\\dir|"), "refusals changed nothing");

    /* The process's own block, through the parameters. */
    set_process_env(env);
    env = 0;
    st = getvar(0, "path", out, sizeof(out), &len);
    CHECK(st == 0 && len == 8, "with Environment NULL a query reads the process's block");
    CHECK(setvar(0, "NEW", "1") == 0 && block_is(get_process_env(), "Path=D:\\x|e=|=C:=C:\\dir|NEW=1|"),
          "and a set changes the process's block, and stores the new one in the parameters");
    CHECK(setvar(0, "NEW", 0) == 0 && block_is(get_process_env(), "Path=D:\\x|e=|=C:=C:\\dir|"), "a delete too");

    /* Inheriting copies it. */
    CHECK(RtlCreateEnvironment(1, &env) == 0 && env != get_process_env() && block_is(env, "Path=D:\\x|e=|=C:=C:\\dir|"),
          "an inherited block is a copy of the process's");
    setvar(&env, "COPY", "y");
    CHECK(block_is(get_process_env(), "Path=D:\\x|e=|=C:=C:\\dir|"), "changing the copy leaves the process's alone");

    /* Swapping the process's block for another. */
    prev = 0;
    RtlSetCurrentEnvironment(env, &prev);
    CHECK(get_process_env() == env && prev != env && block_is(prev, "Path=D:\\x|e=|=C:=C:\\dir|"),
          "RtlSetCurrentEnvironment installs the block and hands back the old one");
    old = prev;
    RtlSetCurrentEnvironment(old, 0);
    CHECK(get_process_env() == old, "the previous-pointer is optional");
    CHECK(RtlDestroyEnvironment(env) == 0, "destroy returns STATUS_SUCCESS");
    CHECK(RtlDestroyEnvironment(old) == 0, "also for the other");
    set_process_env(0);

    /* A process with no parameters at all. */
    g_host_params_present = 0;
    CHECK(setvar(0, "X", "1") == ST_BAD, "no parameters: nowhere to store the process's block");
    CHECK(getvar(0, "X", out, sizeof(out), &len) == (vibeos_ntstatus_t)VIBEOS_STATUS_VARIABLE_NOT_FOUND, "and nothing to find");
    prev = (void *)1;
    RtlSetCurrentEnvironment(0, &prev);
    CHECK(prev == 0, "RtlSetCurrentEnvironment reports no previous block");
    {
        vibeos_wchar_t *e2 = 0;

        CHECK(RtlCreateEnvironment(1, &e2) == 0 && e2[0] == 0 && e2[1] == 0, "inheriting from nothing is an empty block");
        RtlDestroyEnvironment(e2);
    }
    g_host_params_present = 1;
    memset(g_host_params, 0, sizeof(g_host_params));
    CHECK(heap_used_bytes() == before, "no environment block leaked");
}

/* ---- critical sections ------------------------------------------------------------------------ */

/* What happens while the second thread sleeps: the owner leaves. */
extern void (*g_host_section_sleep)(void *cs);
extern int g_host_section_wakes;
static int g_slept_count;
static void *g_slept_owner;

static void owner_leaves(void *section) {
    vibeos_rtl_critical_section_t *cs = (vibeos_rtl_critical_section_t *)section;
    void *sleeper = g_host_thread;

    g_slept_count = cs->LockCount;
    g_slept_owner = cs->OwningThread;
    g_host_thread = cs->OwningThread;
    (void)RtlLeaveCriticalSection(cs);
    g_host_thread = sleeper;
}

static void t_critsec(void) {
    size_t before = heap_used_bytes();
    vibeos_rtl_critical_section_t cs;
    void *me = (void *)(uintptr_t)0x1234, *other = (void *)(uintptr_t)0x5678;
    vibeos_ntstatus_t st;

    CHECK(sizeof(cs) == 40 && offsetof(vibeos_rtl_critical_section_t, LockCount) == 8 &&
              offsetof(vibeos_rtl_critical_section_t, RecursionCount) == 12 &&
              offsetof(vibeos_rtl_critical_section_t, OwningThread) == 16 &&
              offsetof(vibeos_rtl_critical_section_t, LockSemaphore) == 24 &&
              offsetof(vibeos_rtl_critical_section_t, SpinCount) == 32,
          "RTL_CRITICAL_SECTION is 40 bytes with Windows' offsets");
    CHECK(sizeof(vibeos_rtl_critical_section_debug_t) == 48, "its debug record is 48 bytes");

    g_host_thread = me;
    g_host_contention = 0;
    memset(&cs, 0x77, sizeof(cs));
    CHECK(RtlInitializeCriticalSection(&cs) == 0, "initialise returns STATUS_SUCCESS");
    CHECK(cs.LockCount == -1 && cs.RecursionCount == 0 && cs.OwningThread == 0 && cs.LockSemaphore == 0 &&
              cs.SpinCount == 0,
          "a new section is free: LockCount -1, no owner");
    CHECK(cs.DebugInfo && cs.DebugInfo->CriticalSection == &cs && cs.DebugInfo->ProcessLocksList.Flink ==
              &cs.DebugInfo->ProcessLocksList,
          "it has a debug record that points back at it");

    CHECK(RtlEnterCriticalSection(&cs) == 0 && cs.LockCount == 0 && cs.RecursionCount == 1 && cs.OwningThread == me,
          "first entry: LockCount 0, RecursionCount 1, owned by the calling thread");
    CHECK(RtlEnterCriticalSection(&cs) == 0 && cs.LockCount == 1 && cs.RecursionCount == 2 && cs.OwningThread == me,
          "the owner enters again: both counts go up");
    CHECK(RtlEnterCriticalSection(&cs) == 0 && cs.LockCount == 2 && cs.RecursionCount == 3, "and again");
    CHECK(RtlLeaveCriticalSection(&cs) == 0 && cs.LockCount == 1 && cs.RecursionCount == 2 && cs.OwningThread == me,
          "leaving once leaves it owned");
    CHECK(RtlLeaveCriticalSection(&cs) == 0 && cs.LockCount == 0 && cs.RecursionCount == 1 && cs.OwningThread == me,
          "and again");

    g_host_thread = other;
    CHECK(!RtlTryEnterCriticalSection(&cs) && cs.LockCount == 0 && cs.OwningThread == me && g_host_contention == 0,
          "another thread trying a held section is told no, and changes nothing");
    g_host_section_wakes = 0;
    g_host_section_sleep = owner_leaves;
    st = RtlEnterCriticalSection(&cs);
    g_host_section_sleep = 0;
    CHECK(st == 0 && g_host_contention == 1, "another thread entering a held section sleeps (%d)", g_host_contention);
    CHECK(g_slept_count == 1 && g_slept_owner == me, "counted in LockCount, the owner's still");
    CHECK(g_host_section_wakes == 1, "the owner's leave wakes it (%d)", g_host_section_wakes);
    CHECK(cs.LockCount == 0 && cs.RecursionCount == 1 && cs.OwningThread == other, "and the section is the sleeper's");
    CHECK(RtlLeaveCriticalSection(&cs) == 0 && cs.LockCount == -1 && cs.RecursionCount == 0 && cs.OwningThread == 0 &&
              g_host_section_wakes == 1,
          "the last leave frees it - LockCount -1, no owner - and wakes nobody");
    g_host_thread = me;
    CHECK(RtlTryEnterCriticalSection(&cs) && cs.LockCount == 0 && cs.OwningThread == me, "trying a free one enters it");
    CHECK(RtlTryEnterCriticalSection(&cs) && cs.LockCount == 1 && cs.RecursionCount == 2, "and again for its owner");
    CHECK(RtlLeaveCriticalSection(&cs) == 0 && RtlLeaveCriticalSection(&cs) == 0 && cs.LockCount == -1, "and left");

    CHECK(RtlDeleteCriticalSection(&cs) == 0, "delete returns STATUS_SUCCESS");
    CHECK(cs.DebugInfo == 0 && heap_used_bytes() == before, "and releases the debug record");
    g_host_thread = (void *)(uintptr_t)0x1234;
}

/* ---- DOS paths to NT paths ---------------------------------------------------------------------- */

static vibeos_wchar_t g_cwd_buf[512];

static void set_cwd(const char *s) {
    uint16_t len = 0, max = 0;
    uint64_t buf = 0;

    if (s) {
        wide(g_cwd_buf, s);
        len = (uint16_t)(strlen(s) * 2u);
        max = (uint16_t)(len + 2u);
        buf = (uint64_t)(uintptr_t)g_cwd_buf;
    }
    memcpy(g_host_params + VIBEOS_RUPP_CURDIR_PATH, &len, 2);
    memcpy(g_host_params + VIBEOS_RUPP_CURDIR_PATH + 2, &max, 2);
    memcpy(g_host_params + VIBEOS_RUPP_CURDIR_PATH + 8, &buf, 8);
}

static int ws_is(const vibeos_wchar_t *w, size_t n, const char *s) {
    size_t i;

    if (strlen(s) != n) {
        return 0;
    }
    for (i = 0; i < n; i++) {
        if (w[i] != (unsigned char)s[i]) {
            return 0;
        }
    }
    return 1;
}

typedef struct {
    const char *cwd;       /* NULL: no current directory */
    const char *dos;
    const char *nt;        /* NULL: the conversion fails */
    const char *file;      /* the file part, or NULL if there is none */
} pathcase_t;

/* RtlDosPathNameToNtPathName_U over a table of DOS paths, each with the
 * current directory it is resolved against: the NT path, the file part, and
 * the heap given back. */
static void t_paths(void) {
    static const pathcase_t cases[] = {
        {"C:\\Dir\\Sub", "C:\\x", "\\??\\C:\\x", "x"},
        {"C:\\Dir\\Sub", "c:\\a\\b.txt", "\\??\\c:\\a\\b.txt", "b.txt"},
        {"C:\\Dir\\Sub", "C:/a/b", "\\??\\C:\\a\\b", "b"},
        {"C:\\Dir\\Sub", "C:\\a\\.\\b\\..\\c", "\\??\\C:\\a\\c", "c"},
        {"C:\\Dir\\Sub", "C:\\a\\..\\..\\b", "\\??\\C:\\b", "b"},
        {"C:\\Dir\\Sub", "C:\\..", "\\??\\C:\\", 0},
        {"C:\\Dir\\Sub", "C:\\a\\\\b\\\\\\c", "\\??\\C:\\a\\b\\c", "c"},
        {"C:\\Dir\\Sub", "C:\\a\\", "\\??\\C:\\a\\", 0},
        {"C:\\Dir\\Sub", "C:\\a\\.", "\\??\\C:\\a", "a"},
        {"C:\\Dir\\Sub", "C:\\", "\\??\\C:\\", 0},
        {"C:\\Dir\\Sub", "C:\\a b\\c d.e", "\\??\\C:\\a b\\c d.e", "c d.e"},
        {"C:\\Dir\\Sub", "C:", "\\??\\C:\\Dir\\Sub", "Sub"},
        {"C:\\Dir\\Sub", "c:rel\\f", "\\??\\C:\\Dir\\Sub\\rel\\f", "f"},
        {"C:\\Dir\\Sub", "D:x", "\\??\\D:\\x", "x"},
        {"C:\\Dir\\Sub", "x.txt", "\\??\\C:\\Dir\\Sub\\x.txt", "x.txt"},
        {"C:\\Dir\\Sub\\", "x.txt", "\\??\\C:\\Dir\\Sub\\x.txt", "x.txt"},
        {"C:\\Dir\\Sub\\", "..\\y", "\\??\\C:\\Dir\\y", "y"},
        {"C:\\Dir\\Sub\\", "..\\..\\..\\y", "\\??\\C:\\y", "y"},
        {"C:\\Dir\\Sub", ".", "\\??\\C:\\Dir\\Sub", "Sub"},
        {"C:\\Dir\\Sub", "sub/dir/", "\\??\\C:\\Dir\\Sub\\sub\\dir\\", 0},
        {"C:\\Dir\\Sub", "\\z", "\\??\\C:\\z", "z"},
        {"C:\\Dir\\Sub", "/z/w", "\\??\\C:\\z\\w", "w"},
        {"E:\\", "x", "\\??\\E:\\x", "x"},
        {"\\\\srv\\sh\\d", "\\x", "\\??\\UNC\\srv\\sh\\x", "x"},
        {"\\\\srv\\sh\\d", "y\\z", "\\??\\UNC\\srv\\sh\\d\\y\\z", "z"},
        {"\\\\srv\\sh\\d", "..\\..\\..\\q", "\\??\\UNC\\srv\\sh\\q", "q"},
        {"C:\\Dir", "\\\\server\\share\\dir\\f", "\\??\\UNC\\server\\share\\dir\\f", "f"},
        {"C:\\Dir", "//server/share/f", "\\??\\UNC\\server\\share\\f", "f"},
        {"C:\\Dir", "\\\\server\\share", "\\??\\UNC\\server\\share", "share"},
        {"C:\\Dir", "\\\\server\\share\\a\\..\\..\\b", "\\??\\UNC\\server\\share\\b", "b"},
        {"C:\\Dir", "\\\\?\\C:\\a\\..\\b", "\\??\\C:\\a\\..\\b", "b"},
        {"C:\\Dir", "\\\\?\\C:\\a/b\\.", "\\??\\C:\\a/b\\.", "."},
        {"C:\\Dir", "\\\\?\\UNC\\s\\sh\\f", "\\??\\UNC\\s\\sh\\f", "f"},
        {"C:\\Dir", "\\\\?\\", "\\??\\", 0},
        {"C:\\Dir", "\\??\\C:\\x\\y", "\\??\\C:\\x\\y", "y"},
        {"C:\\Dir", "\\\\.\\COM1", "\\??\\COM1", 0},
        {"C:\\Dir", "\\\\.\\PIPE\\a\\..\\b", "\\??\\PIPE\\b", "b"},
        {"C:\\Dir", "nul", "\\??\\NUL", 0},
        {"C:\\Dir", "a\\Nul: ", "\\??\\NUL", 0},
        {"C:\\Dir", "C:NUL", "\\??\\NUL", 0},
        {"C:\\Dir", "annul", "\\??\\C:\\Dir\\annul", "annul"},
        {"C:\\Dir", "\\\\?\\C:\\nul", "\\??\\C:\\nul", "nul"},
        {"C:\\Dir", "x. .", "\\??\\C:\\Dir\\x", "x"},
        {"C:\\Dir", "C:\\a.\\b..\\c ", "\\??\\C:\\a\\b.\\c", "c"},
        {0, "a", "\\??\\C:\\a", "a"},
        {0, "..\\a", "\\??\\C:\\a", "a"},
        {0, "\\a", "\\??\\C:\\a", "a"},
        {0, "C:", "\\??\\C:\\", 0},
        {"", "a", "\\??\\C:\\a", "a"},
        {"C:\\Dir", "", 0, 0},
        {"C:\\Dir", "x", "\\??\\C:\\Dir\\x", "x"},
    };
    unsigned i;
    size_t before = heap_used_bytes();

    g_host_params_present = 1;
    memset(g_host_params, 0, sizeof(g_host_params));
    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        const pathcase_t *c = &cases[i];
        vibeos_wchar_t in[512];
        vibeos_ustring_t nt;
        vibeos_wchar_t *fp = (vibeos_wchar_t *)(uintptr_t)1;
        vibeos_rtl_relative_name_u_t rel;
        vibeos_boolean_t ok;

        set_cwd(c->cwd);
        /* Filled with garbage first: an output the function forgets to set
         * must not pass for one it set to zero. */
        memset(&nt, 0xEE, sizeof(nt));
        memset(&rel, 0xFF, sizeof(rel));
        ok = RtlDosPathNameToNtPathName_U(wide(in, c->dos), &nt, &fp, &rel);
        if (!c->nt) {
            CHECK(ok == 0, "\"%s\": the conversion fails", c->dos);
            continue;
        }
        CHECK(ok == 1, "\"%s\" (cwd %s): converts", c->dos, c->cwd ? c->cwd : "none");
        if (!ok) {
            continue;
        }
        CHECK(ws_is(nt.Buffer, nt.Length / 2u, c->nt), "\"%s\" (cwd %s) -> expected \"%s\", got length %u first %04x",
              c->dos, c->cwd ? c->cwd : "none", c->nt, nt.Length, nt.Buffer[0]);
        /* The check above says which case; this says what came back instead. */
        if (!ws_is(nt.Buffer, nt.Length / 2u, c->nt)) {
            char got[300];
            size_t k;

            for (k = 0; k < nt.Length / 2u && k < 299; k++) got[k] = (char)nt.Buffer[k];
            got[k] = 0;
            printf("    got \"%s\"\n", got);
        }
        CHECK(nt.Length % 2 == 0 && nt.MaximumLength == nt.Length + 2 && nt.Buffer[nt.Length / 2u] == 0,
              "\"%s\": Length %u, MaximumLength %u, and a NUL after the text", c->dos, nt.Length, nt.MaximumLength);
        if (c->file) {
            CHECK(fp && fp >= nt.Buffer && fp < nt.Buffer + nt.Length / 2u &&
                      ws_is(fp, (size_t)(nt.Buffer + nt.Length / 2u - fp), c->file),
                  "\"%s\": the file part is \"%s\"", c->dos, c->file);
        } else {
            CHECK(fp == 0, "\"%s\": there is no file part", c->dos);
        }
        CHECK(rel.RelativeName.Buffer == 0 && rel.RelativeName.Length == 0 && rel.ContainingDirectory == 0 &&
                  rel.CurDirRef == 0,
              "\"%s\": the relative name is zeroed", c->dos);
        RtlFreeUnicodeString(&nt);
    }
    CHECK(heap_used_bytes() == before, "RtlFreeUnicodeString gives every result buffer back");

    {
        vibeos_wchar_t in[40];
        vibeos_ustring_t nt;
        static vibeos_wchar_t huge[40000];
        size_t k;

        set_cwd("C:\\Dir");
        CHECK(RtlDosPathNameToNtPathName_U(0, &nt, 0, 0) == 0, "NULL: fails");
        CHECK(RtlDosPathNameToNtPathName_U(wide(in, "C:\\a"), &nt, 0, 0) == 1, "FilePart and RelativeName are optional");
        RtlFreeUnicodeString(&nt);
        for (k = 0; k < 39999; k++) huge[k] = 'a';
        huge[0] = 'C'; huge[1] = ':'; huge[2] = '\\';
        huge[39999] = 0;
        CHECK(RtlDosPathNameToNtPathName_U(huge, &nt, 0, 0) == 0, "a path that cannot be a UNICODE_STRING fails");
        for (k = 0; k < 16370; k++) huge[k] = 'a';
        huge[0] = 'C'; huge[1] = ':'; huge[2] = '\\';
        huge[16370] = 0;
        CHECK(RtlDosPathNameToNtPathName_U(huge, &nt, 0, 0) == 1 && nt.Length == (16370 + 4) * 2,
              "one that just fits does (%u)", nt.Length);
        RtlFreeUnicodeString(&nt);
    }
    g_host_params_present = 0;
    {
        vibeos_wchar_t in[40];
        vibeos_ustring_t nt;

        CHECK(RtlDosPathNameToNtPathName_U(wide(in, "q"), &nt, 0, 0) == 1 && ws_is(nt.Buffer, nt.Length / 2u, "\\??\\C:\\q"),
              "a process with no parameters is on C:\\");
        RtlFreeUnicodeString(&nt);
    }
    g_host_params_present = 1;
    memset(g_host_params, 0, sizeof(g_host_params));
    CHECK(heap_used_bytes() == before, "nothing leaked");
}

/* ---- DbgPrint --------------------------------------------------------------------------------- */

static void dbg_reset(void) {
    g_host_dbg_len = 0;
    g_host_dbg[0] = 0;
    g_host_dbg_writes = 0;
}

static int dbg_is(const char *s) {
    return strcmp(g_host_dbg, s) == 0;
}

static uint32_t call_v(uint32_t comp, uint32_t lvl, const char *fmt, ...) {
    va_list ap;
    uint32_t st;

    va_start(ap, fmt);
    st = vDbgPrintEx(comp, lvl, fmt, ap);
    va_end(ap);
    return st;
}

static uint32_t call_vp(const char *prefix, const char *fmt, ...) {
    va_list ap;
    uint32_t st;

    va_start(ap, fmt);
    st = vDbgPrintExWithPrefix(prefix, 3, 1, fmt, ap);
    va_end(ap);
    return st;
}

#define DBG(expect, ...)                                                      \
    do {                                                                      \
        dbg_reset();                                                          \
        DbgPrint(__VA_ARGS__);                                                \
        CHECK(dbg_is(expect), "%s -> \"%s\", want \"%s\"", #__VA_ARGS__, g_host_dbg, expect); \
    } while (0)

static void t_dbgprint(void) {
    vibeos_wchar_t w1[8], w2[8];
    int i;

    dbg_reset();
    CHECK(DbgPrint("hello %s %d\n", "w", -5) == 0, "DbgPrint returns STATUS_SUCCESS");
    CHECK(dbg_is("hello w -5\n") && g_host_dbg_writes == 1, "one write holding the formatted text");

    DBG("42", "%d", 42);
    DBG("-2147483648", "%d", (int)0x80000000);
    DBG("4294967295", "%u", 0xFFFFFFFFu);
    DBG("ff FF 000000ff 0xff", "%x %X %08x %#x", 255, 255, 255, 255);
    DBG("deadbeef", "%lx", 0xDEADBEEFu);
    DBG("4294967295", "%lu", 0xFFFFFFFFu);
    DBG("-9000000000", "%lld", (long long)-9000000000ll);
    DBG("18446744073709551615", "%I64u", (unsigned long long)~0ull);
    DBG("5000000000", "%zu", (size_t)5000000000ull);
    DBG("-5000000000", "%Id", (long long)-5000000000ll);
    DBG("123456789abcdef0", "%llx", 0x123456789abcdef0ull);
    DBG("0000000000001234", "%p", (void *)(uintptr_t)0x1234);
    DBG("0000000000000000", "%p", (void *)0);
    DBG("FFFFFFFFFFFFFFFF", "%p", (void *)(uintptr_t)~(uintptr_t)0);
    DBG("ab", "%c%c", 'a', 'b');
    DBG("Z", "%C", (int)L'Z');
    DBG("?", "%lc", 0x4E2D);
    DBG("\xE9", "%c", 0xE9);
    DBG("hi", "%s", "hi");
    DBG("(null)", "%s", (char *)0);
    DBG("(null)", "%S", (vibeos_wchar_t *)0);
    for (i = 0; i < 4; i++) {
        w1[i] = (vibeos_wchar_t)"wide"[i];
    }
    w1[4] = 0;
    DBG("wide", "%S", w1);
    DBG("wide", "%ls", w1);
    DBG("wide", "%ws", w1);
    DBG("narrow", "%hs", "narrow");
    DBG("narrow", "%hS", "narrow");
    w2[0] = 'a';
    w2[1] = 0x4E2D;
    w2[2] = 0xE9;
    w2[3] = 0;
    DBG("a?\xE9", "%ls", w2);
    DBG("[   42]", "[%5d]", 42);
    DBG("[42   ]", "[%-5d]", 42);
    DBG("[-0042]", "[%05d]", -42);
    DBG("[+7]", "[%+d]", 7);
    DBG("[ 7]", "[% d]", 7);
    DBG("[abc]", "[%.3s]", "abcdef");
    DBG("[     abc]", "[%8.3s]", "abcdef");
    DBG("[abc     ]", "[%-8.3s]", "abcdef");
    DBG("[     7]", "[%*d]", 6, 7);
    DBG("[7     ]", "[%*d]", -6, 7);
    DBG("[abc]", "[%.*s]", 3, "abcdef");
    DBG("[00042]", "[%.5d]", 42);
    DBG("[   00042]", "[%8.5d]", 42);
    DBG("[]", "[%.0d]", 0);
    DBG("[4464]", "[%hd]", 70000);
    DBG("[1]", "[%hhu]", 257);
    DBG("[10]", "[%o]", 8);
    wide(w2, "ab");
    DBG("[ab    ]", "[%-6ls]", w2);
    DBG("[    ab]", "[%6ls]", w2);
    DBG("100%", "100%%");
    DBG("%q", "%q");
    DBG("a   b", "a%3sb", "");
    DBG("[0]", "[%#x]", 0);

    /* The 512-byte limit: 511 characters and the terminator. */
    {
        char longfmt[700];

        memset(longfmt, 'x', 600);
        longfmt[600] = 0;
        dbg_reset();
        DbgPrint(longfmt);
        CHECK(g_host_dbg_len == 511, "a long message is cut at 511 characters (%zu)", g_host_dbg_len);
        dbg_reset();
        DbgPrint("%s", longfmt);
        CHECK(g_host_dbg_len == 511, "also when it comes from an argument (%zu)", g_host_dbg_len);
    }

    dbg_reset();
    CHECK(DbgPrintEx(77, 3, "c=%d l=%u", 77, 3) == 0 && dbg_is("c=77 l=3"),
          "DbgPrintEx writes whatever the component and level");
    dbg_reset();
    CHECK(call_v(0xFFFFFFFFu, 0xFFFFFFFFu, "v %s %d", "args", 9) == 0 && dbg_is("v args 9"), "vDbgPrintEx takes a va_list");
    dbg_reset();
    CHECK(call_vp("PFX: ", "n=%d", 4) == 0 && dbg_is("PFX: n=4"), "vDbgPrintExWithPrefix puts the prefix first");
    dbg_reset();
    CHECK(call_vp(0, "n=%d", 4) == 0 && dbg_is("n=4"), "and a NULL prefix is none");
    dbg_reset();
    CHECK(DbgPrint(0) == 0 && g_host_dbg_len == 0, "a NULL format writes nothing");
}

/* ---- fiber-local storage, stacks, UTF-7 ---------------------------------------------- */

extern uint8_t *g_host_guarded, *g_host_image, *g_host_pages_last;
extern void *g_host_fls;

static uint32_t g_fls_calls, g_fls_again;
static uintptr_t g_fls_sum;

static void __attribute__((ms_abi)) fls_gone(void *v) {
    g_fls_calls++;
    g_fls_sum += (uintptr_t)v;
    if (g_fls_again != 0u) {
        RtlFlsSetValue(g_fls_again, v);   /* a callback that sets the value again */
    }
}

static void *fls_get(uint32_t i) {
    void *v = (void *)(uintptr_t)0xBAD;

    return RtlFlsGetValue(i, &v) == 0 ? v : (void *)(uintptr_t)0xBAD;
}

/* More waits than there are records, each made and ended: none is kept. */
static void t_wait_records(void) {
    static uint32_t word = 1u;
    const uint32_t other = 2u, same = 1u;
    const int64_t now = 0;
    uint32_t i, late = 0;

    for (i = 0; i < 600u; i++) {
        (void)RtlWaitOnAddress(&word, &other, sizeof(word), &now);
        late += RtlWaitOnAddress(&word, &same, sizeof(word), &now) == (vibeos_ntstatus_t)VIBEOS_STATUS_TIMEOUT;
    }
    CHECK(late == 600u, "a wait gives its record back (%u)", late);
}

static void t_fls(void) {
    uint32_t i, a = 0, b = 0, more = 0, last = 0;
    void *one, *two;

    g_host_fls = 0;
    CHECK(RtlFlsAlloc((void *)(uintptr_t)fls_gone, &a) == 0 && a == 1, "index 0 is never given");
    CHECK(RtlFlsAlloc(0, &b) == 0 && b == 2, "then the next");
    CHECK(fls_get(a) == 0 && fls_get(b) == 0, "nulls, to the fiber that asked for them");
    CHECK(RtlFlsSetValue(a, (void *)(uintptr_t)5) == 0 && fls_get(a) == (void *)(uintptr_t)5 && fls_get(b) == 0, "a value is its index's");
    CHECK(RtlFlsSetValue(0, (void *)(uintptr_t)5) != 0 && RtlFlsSetValue(128, (void *)(uintptr_t)5) != 0 && RtlFlsSetValue(127, 0) == 0, "indices 1 to 127");
    one = g_host_fls;
    g_host_fls = 0;                                /* another fiber */
    CHECK(RtlFlsGetValue(a, &two) == (vibeos_ntstatus_t)VIBEOS_STATUS_INVALID_PARAMETER, "one that set nothing has no values");
    CHECK(RtlFlsSetValue(a, (void *)(uintptr_t)7) == 0 && fls_get(a) == (void *)(uintptr_t)7, "and its fiber's");
    two = g_host_fls;
    RtlFlsSetValue(b, (void *)(uintptr_t)100);
    g_host_fls = one;
    CHECK(fls_get(a) == (void *)(uintptr_t)5 && fls_get(b) == 0, "each its own");
    RtlProcessFlsData(two, 1);
    CHECK(g_fls_calls == 1 && g_fls_sum == 7, "a fiber gone: a callback for what it held, where there is one");
    RtlProcessFlsData(two, 2);
    g_host_fls = 0;
    RtlFlsSetValue(a, (void *)(uintptr_t)11);
    two = g_host_fls;
    g_fls_calls = 0;
    g_fls_sum = 0;
    CHECK(RtlFlsFree(a) == 0 && g_fls_calls == 2 && g_fls_sum == 16, "an index gone: a callback for every fiber's");
    CHECK(RtlFlsFree(a) == (vibeos_ntstatus_t)VIBEOS_STATUS_INVALID_PARAMETER && fls_get(a) == 0, "once");
    RtlFlsSetValue(a, (void *)(uintptr_t)3);       /* works without being given */
    CHECK(RtlFlsAlloc((void *)(uintptr_t)fls_gone, &a) == 0 && a == 1 && fls_get(a) == 0, "given again, it is empty");
    g_fls_again = a;
    g_fls_calls = 0;
    RtlFlsSetValue(a, (void *)(uintptr_t)1);
    CHECK(RtlFlsFree(a) == 0 && g_fls_calls == 1, "a callback that sets it again is not called for ever");
    g_fls_again = 0;
    for (i = 0; RtlFlsAlloc(0, &last) == 0; i++) {
        more = last;
    }
    CHECK(i == 126 && more == 127, "127 of them (%u, %u)", i + 1u, more);
    for (i = 1; i < 128; i++) {
        RtlFlsFree(i);
    }
    RtlProcessFlsData(one, 3);
    RtlProcessFlsData(two, 3);
    g_host_fls = 0;
}

static void t_user_stack(void) {
    uint8_t *s[5];

    build_image(0x80, 1);
    put32(g_img + 0x80 + 24 + 72, 0x200000);       /* SizeOfStackReserve, SizeOfStackCommit */
    put32(g_img + 0x80 + 24 + 76, 0);
    put32(g_img + 0x80 + 24 + 80, 0x3000);
    put32(g_img + 0x80 + 24 + 84, 0);
    g_host_image = g_img;
    CHECK(RtlCreateUserStack(0, 0, 0, 1, 1, s) == 0 && !s[0] && !s[1] && s[2] - s[4] == 0x200000 && s[2] - s[3] == 0x3000 &&
              s[4] == g_host_pages_last && g_host_guarded == s[4], "the program's own sizes, and a page that is none at the end");
    CHECK(RtlCreateUserStack(0x11000, 0x110000, 0, 0x4000, 0x40000, s) == 0 && s[2] - s[4] == 0x140000 &&
              s[2] - s[3] == 0x14000, "aligned as asked");
    CHECK(RtlCreateUserStack(0x120000, 0x1000, 0, 1, 1, s) == 0 && s[2] - s[4] == 0x120000 &&
              RtlCreateUserStack(1, 1, 0, 1, 1, s) == 0 && s[2] - s[4] == 0x100000, "no less than is committed, nor a megabyte");
    CHECK(RtlCreateUserStack(1, 1, 3, 1, 1, s) == 0 && g_host_zero_bits == 3u, "below what ZeroBits says (WO-001)");
    CHECK(RtlCreateUserStack(1, 1, 0, 0, 1, s) == (vibeos_ntstatus_t)VIBEOS_STATUS_INVALID_PARAMETER &&
              RtlCreateUserStack(1, (size_t)-1, 0, 1, 1, s) == (vibeos_ntstatus_t)VIBEOS_STATUS_NO_MEMORY,
          "no alignment, and more than there is");
}

static int to7(const vibeos_wchar_t *w, uint32_t n, uint32_t cap, const char *want, uint32_t wrote, uint32_t need) {
    char out[32];
    int full = 9;
    uint32_t got;

    memset(out, '#', sizeof(out));
    got = vibeos_ntdll_to_utf7(w, n, out, cap, &full);
    return memcmp(out, want, wrote) == 0 && out[wrote] == '#' && full == (need == 0) && (full || got == need);
}

static int from7(const char *in, uint32_t n, uint32_t cap, const vibeos_wchar_t *want, uint32_t wrote, uint32_t need) {
    vibeos_wchar_t out[16];
    int full = 9;
    uint32_t got;

    memset(out, 0x23, sizeof(out));
    got = vibeos_ntdll_from_utf7(in, n, out, cap, &full);
    return memcmp(out, want, wrote * 2u) == 0 && out[wrote] == 0x2323 && full == (need == 0) && (full || got == need);
}

/* The expectations are those of Wine's kernel32:codepage, which Windows gave. */
static void t_utf7(void) {
    static const vibeos_wchar_t ni[] = { 0x4F60, 0x597D, 0x5417, 0 }, a1[] = { 0x4F60, 1, 0 }, plus[] = { '+', 0 },
                                 mix[] = { 0x2672, '+', 0x2672 }, tilde[] = { '~', 'a' }, hi[] = { 0x4F60, 0x597D, 0 },
                                 stray[] = { 0x80, 0x0400, 0 }, half[] = { 0x4F60, 'h' }, zero[] = { '%', 0, 0 };

    CHECK(to7(ni, 4, 31, "+T2BZfVQX-", 11, 11) && to7(ni, 4, 0, "", 0, 11), "three characters and their end; and only counted");
    CHECK(to7(ni, 2, 31, "+T2BZfQ-", 8, 8), "the bits left over are padded");
    CHECK(to7(mix, 3, 31, "+JnI-+-+JnI-", 12, 12) && to7(tilde, 2, 31, "+AH4-a", 6, 6), "a plus, and a tilde, which is not direct");
    CHECK(to7(a1, 3, 4, "+T2A", 4, 0) && to7(ni, 4, 9, "+T2BZfVQX", 9, 0) && to7(plus, 2, 1, "+", 1, 0), "what fits is written");
    CHECK(to7(ni, 1, 4, "+T2", 3, 0), "the last character and the minus go together");
    CHECK(from7("+T2BZfQ-", 9, 15, hi, 3, 3) && from7("+T2BZfQ-", 9, 0, hi, 0, 3) && from7("+T2BZfQ-", 9, 1, hi, 1, 0), "and back");
    CHECK(from7("+-hi", 2, 15, plus, 1, 1) && from7("+", 1, 15, plus, 0, 0) == 0, "an escaped plus");
    CHECK(from7("+T2B-h", 6, 15, half, 2, 2), "half a character is dropped");
    CHECK(from7("+B%+AAA", 8, 15, zero, 3, 3), "also where a character ends the run");
    CHECK(from7("+B\x80+AAA", 8, 15, stray, 3, 3), "but kept past a byte that is not ASCII");
}

void ntrtl_run_system(void) {
    t_wait_records();
    t_fls();
    t_user_stack();
    t_utf7();
    t_handles();
    t_image_synthetic();
    t_resources();
    t_find_message();
    t_format_message();
    t_image_mingw();
    t_environment();
    t_critsec();
    t_paths();
    t_dbgprint();
}
