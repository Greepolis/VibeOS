/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Code pages and case (docs/abi/windows.md W2).
 *
 * The ANSI code page is Windows-1252 and nothing else is offered: DBCS lead bytes
 * do not exist in it, so one character is always one byte. Case mapping covers
 * what W2's callers and the Wine tests of these functions need, not Unicode: see
 * RtlUpcaseUnicodeChar. */

#include "rtl_internal.h"

/* 0x80-0x9F of Windows-1252. The five bytes it leaves undefined (81 8D 8F 90 9D)
 * map to the control character of the same value, as Windows maps them. */
static const vibeos_wchar_t g_cp1252_high[32] = {
    0x20AC, 0x0081, 0x201A, 0x0192, 0x201E, 0x2026, 0x2020, 0x2021,
    0x02C6, 0x2030, 0x0160, 0x2039, 0x0152, 0x008D, 0x017D, 0x008F,
    0x0090, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014,
    0x02DC, 0x2122, 0x0161, 0x203A, 0x0153, 0x009D, 0x017E, 0x0178,
};

vibeos_wchar_t vibeos_rtl_ansi_to_wchar(unsigned char c) {
    if (c >= 0x80 && c <= 0x9F) {
        return g_cp1252_high[c - 0x80];
    }
    return c;                      /* 00-7F and A0-FF are Latin-1 as they stand */
}

unsigned char vibeos_rtl_upcase_ansi(unsigned char c) {
    if (c >= 'a' && c <= 'z') {
        return (unsigned char)(c - 0x20);
    }
    if (c >= 0xE0 && c <= 0xFE && c != 0xF7) {
        return (unsigned char)(c - 0x20);
    }
    switch (c) {
    case 0xFF: return 0x9F;        /* y diaeresis -> Y diaeresis, which Latin-1 lacks */
    case 0x9A: return 0x8A;        /* s caron */
    case 0x9C: return 0x8C;        /* oe ligature */
    case 0x9E: return 0x8E;        /* z caron */
    default:   return c;
    }
}

/* The subset W2 needs: ASCII, and Latin-1's lower-case letters (U+00E0-U+00FE
 * except the division sign U+00F7, each 0x20 down) with U+00FF going up to
 * U+0178. Windows also maps U+00B5, Greek, Cyrillic and the rest of Latin
 * Extended; those wait for a caller that needs them, and a string compared
 * case-insensitively here is therefore wrong for them. */
vibeos_wchar_t RtlUpcaseUnicodeChar(vibeos_wchar_t c) {
    if (c >= 'a' && c <= 'z') {
        return (vibeos_wchar_t)(c - 0x20);
    }
    if (c >= 0xE0 && c <= 0xFE && c != 0xF7) {
        return (vibeos_wchar_t)(c - 0x20);
    }
    if (c == 0xFF) {
        return 0x0178;
    }
    return c;
}

vibeos_wchar_t RtlAnsiCharToUnicodeChar(unsigned char **src) {
    vibeos_wchar_t w = vibeos_rtl_ansi_to_wchar(**src);

    (*src)++;
    return w;
}

vibeos_ntstatus_t RtlMultiByteToUnicodeN(vibeos_wchar_t *dest, uint32_t dest_size,
                                         uint32_t *result_size, const char *src,
                                         uint32_t src_size) {
    uint32_t i, n;

    if (!dest) {
        /* A query for the size the whole string needs. */
        if (result_size) {
            *result_size = src_size * 2u;
        }
        return VIBEOS_RTL_ST(VIBEOS_STATUS_SUCCESS);
    }
    /* The destination is counted in bytes and holds whole characters; what does
     * not fit is dropped and reported in ResultSize, not as a failure. */
    n = dest_size / 2u;
    if (n > src_size) {
        n = src_size;
    }
    for (i = 0; i < n; i++) {
        dest[i] = vibeos_rtl_ansi_to_wchar((unsigned char)src[i]);
    }
    if (result_size) {
        *result_size = n * 2u;
    }
    return VIBEOS_RTL_ST(VIBEOS_STATUS_SUCCESS);
}

/* A wide character as the ANSI code page's byte, '?' - Windows' default
 * character - for one it has none for. */
static char rtl_narrow(vibeos_wchar_t w) {
    unsigned c;

    if (w < 0x80u || (w >= 0xA0u && w <= 0xFFu)) {
        return (char)w;
    }
    for (c = 0x80u; c < 0xA0u; c++) {
        if (g_cp1252_high[c - 0x80u] == w) {
            return (char)c;
        }
    }
    return '?';
}

/* RtlAnsiStringToUnicodeString(Unicode, Ansi, Allocate): the other way. Unlike
 * it, a text the caller's buffer does not hold is not written at all, and
 * Length then says what it takes. */
vibeos_ntstatus_t RtlAnsiStringToUnicodeString(vibeos_ustring_t *dest, const vibeos_astring_t *src,
                                               vibeos_boolean_t alloc) {
    uint32_t bytes = 2u * src->Length, got = 0;

    if (bytes + 2u > 0xFFFFu) {
        return (vibeos_ntstatus_t)VIBEOS_STATUS_INVALID_PARAMETER_2;
    }
    dest->Length = (uint16_t)bytes;
    if (alloc) {
        dest->Buffer = (vibeos_wchar_t *)vibeos_rtl_alloc(bytes + 2u);
        if (!dest->Buffer) {
            return (vibeos_ntstatus_t)VIBEOS_STATUS_NO_MEMORY;
        }
        dest->MaximumLength = (uint16_t)(bytes + 2u);
    } else if (bytes + 2u > dest->MaximumLength) {
        return (vibeos_ntstatus_t)VIBEOS_STATUS_BUFFER_OVERFLOW;
    }
    (void)RtlMultiByteToUnicodeN(dest->Buffer, bytes, &got, src->Buffer, src->Length);
    dest->Buffer[bytes / 2u] = 0;
    return (vibeos_ntstatus_t)VIBEOS_STATUS_SUCCESS;
}

/* RtlUnicodeStringToAnsiString(Ansi, Unicode, Allocate) (W8 step 3: ntdll:reg
 * asks for it): into the caller's buffer, or a new one when `alloc`; a
 * terminator after the text when there is room. A text longer than the
 * caller's buffer is cut to it, with STATUS_BUFFER_OVERFLOW, as Windows does. */
vibeos_ntstatus_t RtlUnicodeStringToAnsiString(vibeos_astring_t *dest, const vibeos_ustring_t *src,
                                               vibeos_boolean_t alloc) {
    uint32_t n = src->Length / 2u, i, take = n;
    vibeos_ntstatus_t st = VIBEOS_STATUS_SUCCESS;

    if (n + 1u > 0xFFFFu) {
        return VIBEOS_STATUS_INVALID_PARAMETER_2;
    }
    if (alloc) {
        dest->Buffer = (char *)vibeos_rtl_alloc(n + 1u);
        if (!dest->Buffer) {
            return VIBEOS_STATUS_NO_MEMORY;
        }
        dest->MaximumLength = (uint16_t)(n + 1u);
    } else if (n + 1u > dest->MaximumLength) {
        take = dest->MaximumLength ? dest->MaximumLength - 1u : 0u;
        st = VIBEOS_STATUS_BUFFER_OVERFLOW;
    }
    for (i = 0; i < take; i++) {
        dest->Buffer[i] = rtl_narrow(src->Buffer[i]);
    }
    if (dest->MaximumLength > take) {
        dest->Buffer[take] = 0;
    }
    dest->Length = (uint16_t)take;
    return st;
}

void RtlFreeAnsiString(vibeos_astring_t *str) {
    if (str && str->Buffer) {
        vibeos_rtl_free(str->Buffer);
        str->Buffer = 0;
        str->Length = 0;
        str->MaximumLength = 0;
    }
}

void RtlZeroMemory(void *dest, size_t len) {
    memset(dest, 0, len);
}
