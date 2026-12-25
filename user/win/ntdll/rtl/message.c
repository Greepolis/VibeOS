/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Messages: found in an image's message table, and made into text with their
 * inserts and line breaks (docs/abi/windows.md W8, WO-071). kernel32's
 * FormatMessage stands on both. */

#include "rtl_internal.h"

#define OVERFLOW  ((vibeos_ntstatus_t)VIBEOS_STATUS_BUFFER_OVERFLOW)
#define BAD       ((vibeos_ntstatus_t)VIBEOS_STATUS_INVALID_PARAMETER)
#define NOT_THERE ((vibeos_ntstatus_t)0xC0000109u)   /* MESSAGE_NOT_FOUND */

/* ---- the text being made ---- */

typedef struct {
    vibeos_wchar_t *b;
    size_t n, cap;     /* characters, and what there is room for with the end */
    size_t line;       /* where the last line starts */
    uint32_t width;    /* a line ends before this many; 0 for lines left alone */
} out_t;

/* A character that belongs to no line's length. */
static int put_raw(out_t *o, vibeos_wchar_t c) {
    if (o->n + 1u >= o->cap) {
        if (o->cap != 0u) {
            o->b[o->n] = 0;   /* what fitted, ended */
        }
        return 0;
    }
    o->b[o->n++] = c;
    return 1;
}

static int put_break(out_t *o) {
    const int ok = put_raw(o, '\r') && put_raw(o, '\n');

    o->line = o->n;
    return ok;
}

/* A character of a line. One that fills it breaks it: at the last space, whose
 * whole run goes, or after the character when there is no space. */
static int put(out_t *o, vibeos_wchar_t c) {
    size_t from, to, tail, i;

    if (!put_raw(o, c)) {
        return 0;
    }
    if (o->width == 0u || o->n - o->line < o->width) {
        return 1;
    }
    for (to = o->n; to > o->line && o->b[to - 1u] != ' '; to--) {
    }
    if (to == o->line) {
        return put_break(o);
    }
    for (from = to; from > o->line && o->b[from - 1u] == ' '; from--) {
    }
    tail = o->n - to;
    if (from + 2u + tail >= o->cap) {
        o->b[o->n] = 0;
        return 0;
    }
    memmove(&o->b[from + 2u], &o->b[to], tail * sizeof(o->b[0]));
    o->b[from] = '\r';
    o->b[from + 1u] = '\n';
    o->line = from + 2u;
    o->n = o->line + tail;
    for (i = o->line; i < o->n; i++) {
        if (o->b[i] == '\r' || o->b[i] == '\n') {
            o->line = i + 1u;   /* an insert's own line breaks */
        }
    }
    return 1;
}

static int put_many(out_t *o, vibeos_wchar_t c, uint32_t n) {
    while (n-- != 0u) {
        if (!put(o, c)) {
            return 0;
        }
    }
    return 1;
}

/* ---- the inserts ---- */

#define INSERTS 99u

/* An argument array, or a va_list - which on x64 is the address of the next
 * eight-byte slot, and is moved past what was taken. */
typedef struct {
    uint64_t **list;
    const uint64_t *array;
    uint64_t seen[INSERTS];
    uint32_t last;            /* the highest taken so far */
} args_t;

/* Argument `n`, or with 0 the one after the last taken. */
static int fetch(args_t *a, uint32_t n, uint64_t *v) {
    if (n == 0u) {
        n = a->last + 1u;
    }
    if (n > INSERTS || (!a->list && !a->array)) {
        return 0;
    }
    if (a->list) {
        while (a->last < n) {
            a->seen[a->last++] = *(*a->list)++;
        }
        *v = a->seen[n - 1u];
    } else {
        *v = a->array[n - 1u];
        a->last = a->last < n ? n : a->last;
    }
    return 1;
}

typedef struct {
    int left, zero, plus, space, alt, has_prec;
    int wide;                 /* of a string or a character */
    uint32_t width, prec;
    uint32_t bytes;           /* of a number */
    char conv;
} spec_t;

static vibeos_wchar_t widened(unsigned char c) {
    unsigned char *p = &c;

    return c < 0x80u ? (vibeos_wchar_t)c : RtlAnsiCharToUnicodeChar(&p);
}

static int put_string(out_t *o, const spec_t *s, uint64_t v) {
    static const char null_s[] = "(null)";
    const vibeos_wchar_t *w = (const vibeos_wchar_t *)(uintptr_t)v;
    const char *a = v ? (const char *)(uintptr_t)v : null_s;
    const int wide = v != 0u && s->wide;
    uint32_t n = 0, i, pad;

    while ((!s->has_prec || n < s->prec) && (wide ? w[n] != 0 : a[n] != 0)) {
        n++;
    }
    pad = s->width > n ? s->width - n : 0u;
    if (!s->left && !put_many(o, ' ', pad)) {
        return 0;
    }
    for (i = 0; i < n; i++) {
        if (!put(o, wide ? w[i] : widened((unsigned char)a[i]))) {
            return 0;
        }
    }
    return !s->left || put_many(o, ' ', pad);
}

static int put_number(out_t *o, const spec_t *s, uint64_t v) {
    const char *digits = s->conv == 'X' ? "0123456789ABCDEF" : "0123456789abcdef";
    const uint32_t base = s->conv == 'x' || s->conv == 'X' || s->conv == 'p' ? 16u : s->conv == 'o' ? 8u : 10u;
    const int is_signed = s->conv == 'd' || s->conv == 'i';
    char num[24], prefix[2];
    uint32_t n = 0, np = 0, zeros, pad, i;

    if (s->bytes < 8u) {
        v &= (1ull << (8u * s->bytes)) - 1u;
        if (is_signed && (v >> (8u * s->bytes - 1u)) != 0u) {
            v |= ~0ull << (8u * s->bytes);
        }
    }
    if (is_signed && (v >> 63) != 0u) {
        v = 0u - v;
        prefix[np++] = '-';
    } else if (is_signed && (s->plus || s->space)) {
        prefix[np++] = s->plus ? '+' : ' ';
    } else if (s->alt && base == 16u && v != 0u) {
        prefix[np++] = '0';
        prefix[np++] = s->conv == 'X' ? 'X' : 'x';
    }
    for (; v != 0u; v /= base) {
        num[n++] = digits[v % base];
    }
    zeros = s->has_prec ? s->prec : 1u;
    zeros = zeros > n ? zeros - n : 0u;
    pad = s->width > n + np + zeros ? s->width - n - np - zeros : 0u;
    if (s->zero && !s->left && !s->has_prec) {
        zeros += pad;
        pad = 0;
    }
    if (!s->left && !put_many(o, ' ', pad)) {
        return 0;
    }
    for (i = 0; i < np; i++) {
        if (!put(o, (vibeos_wchar_t)prefix[i])) {
            return 0;
        }
    }
    if (!put_many(o, '0', zeros)) {
        return 0;
    }
    while (n != 0u) {
        if (!put(o, (vibeos_wchar_t)num[--n])) {
            return 0;
        }
    }
    return !s->left || put_many(o, ' ', pad);
}

/* A width or a precision: digits, or a star for an argument. */
static int read_count(const vibeos_wchar_t **p, args_t *a, uint32_t *nr, int *stars, uint32_t *v) {
    uint64_t arg;

    *v = 0;
    if (**p == '*') {
        (*p)++;
        if (!fetch(a, *nr, &arg)) {
            return 0;
        }
        *nr = 0;
        *stars = 1;
        *v = (uint32_t)arg;
        return 1;
    }
    while (**p >= '0' && **p <= '9') {
        *v = *v * 10u + (uint32_t)(*(*p)++ - '0');
        if (*v > 0xFFFFu) {
            return 0;
        }
    }
    return 1;
}

/* Insert `nr`, whose format - what printf has after its % - starts at `p`, or
 * is a string's when `p` is null. */
static vibeos_ntstatus_t insert(out_t *o, args_t *a, uint32_t nr, const vibeos_wchar_t *p, int ansi) {
    spec_t s = { 0, 0, 0, 0, 0, 0, !ansi, 0, 0, 4u, 's' };
    int stars = 0, ok;
    uint64_t v = 0;

    if (p) {
        for (;; p++) {
            if (*p == '-') {
                s.left = 1;
            } else if (*p == '0') {
                s.zero = 1;
            } else if (*p == '+') {
                s.plus = 1;
            } else if (*p == ' ') {
                s.space = 1;
            } else if (*p == '#') {
                s.alt = 1;
            } else {
                break;
            }
        }
        if (!read_count(&p, a, &nr, &stars, &s.width)) {
            return BAD;
        }
        if (*p == '.') {
            p++;
            s.has_prec = 1;
            if (!read_count(&p, a, &nr, &stars, &s.prec)) {
                return BAD;
            }
        }
        if (p[0] == 'I' && p[1] == '6' && p[2] == '4') {
            s.bytes = 8u;
            p += 3;
        } else if (p[0] == 'I' && p[1] == '3' && p[2] == '2') {
            p += 3;
        } else if (p[0] == 'I' || (p[0] == 'l' && p[1] == 'l')) {
            s.bytes = 8u;
            p += p[0] == 'I' ? 1 : 2;
        } else if (p[0] == 'h') {
            s.bytes = 2u;
            s.wide = 0;
            p++;
        } else if (p[0] == 'l' || p[0] == 'w') {
            s.wide = 1;
            p++;
        }
        s.conv = *p > ' ' && *p < 0x7Fu && *p != '!' ? (char)*p : 's';
        if ((s.conv == 'S' || s.conv == 'C') && p[-1] != 'h' && p[-1] != 'l' && p[-1] != 'w') {
            s.wide = ansi;    /* the capital is the other form's */
        }
    }
    if (!fetch(a, nr, &v)) {
        return BAD;
    }
    /* Windows counts one argument fewer when stars took some of a va_list: the
     * insert numbered next is then the one that follows. */
    if (stars && a->list) {
        a->last--;
    }
    switch (s.conv) {
        case 's':
        case 'S':
            ok = put_string(o, &s, v);
            break;
        case 'c':
        case 'C': {
            const uint32_t pad = s.width > 1u ? s.width - 1u : 0u;

            ok = (s.left || put_many(o, ' ', pad)) &&
                 put(o, s.wide ? (vibeos_wchar_t)v : widened((unsigned char)v)) && (!s.left || put_many(o, ' ', pad));
            break;
        }
        case 'p':
            s.bytes = 8u;
            s.has_prec = 1;
            s.prec = 16u;
            ok = put_number(o, &s, v);
            break;
        case 'd':
        case 'i':
        case 'u':
        case 'x':
        case 'X':
        case 'o':
            ok = put_number(o, &s, v);
            break;
        default:
            return BAD;
    }
    return ok ? 0 : OVERFLOW;
}

/* RtlFormatMessage(Message, Width, IgnoreInserts, Ansi, Array, Arguments,
 * Buffer, Size, ReturnedSize), the sizes in bytes. The message's own line ends
 * are \r\n, or with a width spaces. %n %r %t, and %0 for an end with no line
 * break; %1 to %99 an insert, with a printf format between exclamation marks
 * if one is wanted; any other character after a % is itself, and when inserts
 * are ignored the % stays before it. Arguments is a va_list's address, or an
 * array's. Text that does not fit is cut, ended, and STATUS_BUFFER_OVERFLOW;
 * the va_list has then moved past what was used of it. */
RTL_API vibeos_ntstatus_t RtlFormatMessage(const vibeos_wchar_t *src, uint32_t width, vibeos_boolean_t ignore,
                                           vibeos_boolean_t ansi, vibeos_boolean_t array, void *arguments,
                                           vibeos_wchar_t *buffer, uint32_t size, uint32_t *returned) {
    out_t o = { buffer, 0, size / 2u, 0, width };
    args_t a;

    a.list = array ? 0 : (uint64_t **)arguments;
    a.array = array ? (const uint64_t *)arguments : 0;
    a.last = 0;
    while (*src) {
        vibeos_wchar_t c = *src++;
        int ok;

        if (c == '\r' || c == '\n') {
            if (c == '\r' && *src == '\n') {
                src++;
            }
            ok = width ? put(&o, ' ') : put_break(&o);
        } else if (c != '%') {
            ok = put(&o, c);
        } else {
            c = *src;
            if (c == 0) {
                return BAD;
            }
            src++;
            if (c == '0') {
                break;
            }
            if (c == 'n') {
                ok = put_break(&o);
            } else if (c == 'r') {
                ok = put_raw(&o, '\r');
                o.line = o.n;
            } else if (c == 't') {
                ok = put(&o, '\t');
            } else if (ignore) {
                ok = put(&o, '%') && put(&o, c);
            } else if (c >= '1' && c <= '9') {
                uint32_t nr = (uint32_t)(c - '0');
                const vibeos_wchar_t *spec = 0;
                vibeos_ntstatus_t st;

                if (*src >= '0' && *src <= '9') {
                    nr = nr * 10u + (uint32_t)(*src++ - '0');
                }
                if (*src == '!') {
                    spec = ++src;
                    while (*src && *src != '!') {
                        src++;
                    }
                    if (!*src) {
                        return BAD;
                    }
                    src++;
                }
                st = insert(&o, &a, nr, spec, ansi);
                if (st != 0) {
                    return st;
                }
                ok = 1;
            } else {
                ok = put(&o, c);
            }
        }
        if (!ok) {
            return OVERFLOW;
        }
    }
    if (o.n >= o.cap) {
        return OVERFLOW;
    }
    o.b[o.n] = 0;
    if (returned) {
        *returned = (uint32_t)((o.n + 1u) * 2u);
    }
    return 0;
}

/* ---- a message table ---- */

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

/* RtlFindMessage(Module, Type, Language, Id, Entry): the entry of message `id`
 * - its length, itself and the flags counted, the flags (1: wide), the text -
 * in the image's message table: ranges of ids, and for each where its entries
 * start. Every offset and length is the file's: an entry is followed only
 * inside the resource, and its text is ended inside its length. */
RTL_API vibeos_ntstatus_t RtlFindMessage(void *module, uint32_t type, uint32_t lang, uint32_t id, const void **entry) {
    uint64_t info[3] = { type, 1u, lang };
    const void *leaf = 0;
    void *data = 0;
    const uint8_t *b;
    uint32_t size = 0, count, i;
    vibeos_ntstatus_t st = LdrFindResource_U(module, info, 3u, &leaf);

    if (st == 0) {
        st = LdrAccessResource(module, leaf, &data, &size);
    }
    if (st != 0) {
        return st;
    }
    b = (const uint8_t *)data;
    if (size < 4u || (size - 4u) / 12u < (count = rd32(b))) {
        return NOT_THERE;
    }
    for (i = 0; i < count; i++) {
        const uint32_t low = rd32(b + 4u + 12u * i), high = rd32(b + 8u + 12u * i);
        uint32_t at = rd32(b + 12u + 12u * i), k, len;

        if (id < low || id > high) {
            continue;
        }
        for (k = low;; k++) {
            if (at > size || size - at < 4u || (len = rd16(b + at)) < 6u || len > size - at) {
                return NOT_THERE;
            }
            if (k == id) {
                const uint32_t unit = rd16(b + at + 2u) & 1u ? 2u : 1u;

                if ((unit == 2u ? (len & 1u) != 0u || rd16(b + at + len - 2u) != 0u : b[at + len - 1u] != 0u)) {
                    return NOT_THERE;
                }
                *entry = b + at;
                return 0;
            }
            at += len;
        }
    }
    return NOT_THERE;
}
