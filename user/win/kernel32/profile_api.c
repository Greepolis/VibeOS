/* SPDX-License-Identifier: GPL-3.0-or-later */
/* kernel32's profile files: sections of key=value lines in a text file, and
 * win.ini for the calls that name none.
 *
 * Nothing is kept between calls: a file is read whole for each, changed as text
 * and written back, so what a call does not touch - comments, blank lines, the
 * order of keys - stays as it was. A file that begins with a UTF-16 mark is
 * read and written as that, any other in the ANSI code page. */

#pragma GCC optimize("no-tree-loop-distribute-patterns")

#include "vibeos_ntdll.h"

typedef int32_t BOOL32;

#define INVALID_H   ((uint64_t)-1)
#define FILE_MAX    (16u << 20)
#define PATH_UNITS  1024u
#define E_NOT_FOUND 2u
#define E_ACCESS    5u
#define E_MEMORY    8u
#define E_DATA      13u   /* ERROR_INVALID_DATA */
#define E_LENGTH    24u   /* ERROR_BAD_LENGTH */
#define E_PARAMETER 87u
#define SHARE_ALL   7u

void SetLastError(uint32_t e);
BOOL32 CloseHandle(uint64_t h);
BOOL32 ReadFile(uint64_t h, void *buf, uint32_t len, uint32_t *got, void *overlapped);
BOOL32 WriteFile(uint64_t h, const void *buf, uint32_t len, uint32_t *written, void *overlapped);
BOOL32 GetFileSizeEx(uint64_t h, int64_t *size);
BOOL32 SetFilePointerEx(uint64_t h, int64_t distance, int64_t *new_pos, uint32_t method);
BOOL32 SetEndOfFile(uint64_t h);
uint64_t CreateFileW(const uint16_t *name, uint32_t access, uint32_t share, const void *sa, uint32_t disposition,
                     uint32_t flags, uint64_t template_file);
uint32_t GetWindowsDirectoryW(uint16_t *buf, uint32_t size);
int32_t MultiByteToWideChar(uint32_t cp, uint32_t flags, const char *s, int32_t n, uint16_t *out, int32_t cap);
int32_t WideCharToMultiByte(uint32_t cp, uint32_t flags, const uint16_t *s, int32_t n, char *out, int32_t cap,
                            const char *def, BOOL32 *used);

static uint32_t g_lock;   /* an SRW lock: a file is changed by one thread at a time */

static void *heap(void) {
    return (void *)(uintptr_t)vibeos_nt_rd64(vibeos_nt_rd64(vibeos_nt_teb() + VIBEOS_TEB_PEB) + VIBEOS_PEB_PROCESS_HEAP);
}

static void *take(uint64_t bytes) {
    void *p = RtlAllocateHeap(heap(), 0, bytes ? bytes : 1u);

    if (!p) {
        SetLastError(E_MEMORY);
    }
    return p;
}

static void give(void *p) {
    if (p) {
        (void)RtlFreeHeap(heap(), 0, p);
    }
}

static uint32_t len_w(const uint16_t *s) {
    uint32_t n = 0;

    while (s && s[n]) {
        n++;
    }
    return n;
}

static BOOL32 refuse(uint32_t e) {
    SetLastError(e);
    return 0;
}

/* ---- the text --------------------------------------------------------------------------- */

typedef struct {
    uint16_t *text;
    uint32_t len;
    int wide;        /* UTF-16 in the file, with its mark, which is not in `text` */
} file_t;

typedef struct {     /* part of a text */
    uint32_t at, end;
} span_t;

typedef struct {
    span_t line;     /* its end of line included */
    span_t key;      /* or a section's name */
    span_t value;
    enum { L_BLANK, L_SECTION, L_KEY, L_TEXT /* neither: no '=' */ } kind;
} line_t;

static int blank(uint16_t c) {
    return c <= ' ';
}

static span_t trim(const uint16_t *t, uint32_t at, uint32_t end) {
    span_t s;

    while (at < end && blank(t[at])) {
        at++;
    }
    while (end > at && blank(t[end - 1u])) {
        end--;
    }
    s.at = at;
    s.end = end;
    return s;
}

/* The line at `at`; 0 past the last. */
static int line_at(const file_t *f, uint32_t at, line_t *l) {
    const uint16_t *t = f->text;
    uint32_t end = at, i;
    span_t s;

    if (at >= f->len) {
        return 0;
    }
    while (end < f->len && t[end] != '\n' && t[end] != '\r') {
        end++;
    }
    s = trim(t, at, end);
    if (end < f->len) {
        end += t[end] == '\r' && end + 1u < f->len && t[end + 1u] == '\n' ? 2u : 1u;
    }
    l->line.at = at;
    l->line.end = end;
    l->key = s;
    l->value.at = l->value.end = s.end;
    if (s.at == s.end || t[s.at] == ';') {
        l->kind = L_BLANK;
        return 1;
    }
    if (t[s.at] == '[') {
        for (i = s.end; i > s.at && t[i - 1u] != ']'; i--) {
        }
        l->kind = L_SECTION;
        l->key = trim(t, s.at + 1u, i > s.at ? i - 1u : s.end);
        return 1;
    }
    for (i = s.at; i < s.end && t[i] != '='; i++) {
    }
    l->kind = i < s.end ? L_KEY : L_TEXT;
    if (i < s.end) {
        l->key = trim(t, s.at, i);
        l->value = trim(t, i + 1u, s.end);
    }
    return 1;
}

static int same(const uint16_t *t, span_t s, const uint16_t *name, uint32_t n) {
    uint32_t i;

    if (s.end - s.at != n) {
        return 0;
    }
    for (i = 0; i < n; i++) {
        if (RtlUpcaseUnicodeChar(t[s.at + i]) != RtlUpcaseUnicodeChar(name[i])) {
            return 0;
        }
    }
    return 1;
}

/* The lines of section `name`, its header's not among them: from the end of
 * that to the next. Null `header` for no interest in it. 0 when there is none. */
static int section(const file_t *f, const uint16_t *name, span_t *body, span_t *header) {
    const span_t want = trim(name, 0, len_w(name));
    uint32_t at = 0;
    line_t l;
    int found = 0;

    while (line_at(f, at, &l)) {
        if (l.kind == L_SECTION) {
            if (found) {
                break;
            }
            if (same(f->text, l.key, name + want.at, want.end - want.at)) {
                found = 1;
                if (header) {
                    *header = l.line;
                }
                body->at = l.line.end;
            }
        }
        at = l.line.end;
    }
    body->end = found ? at : 0u;
    return found;
}

/* The line of `key` in `body`. */
static int key_line(const file_t *f, span_t body, const uint16_t *key, line_t *l) {
    const span_t want = trim(key, 0, len_w(key));
    uint32_t at = body.at;

    while (at < body.end && line_at(f, at, l)) {
        if (l->kind == L_KEY && same(f->text, l->key, key + want.at, want.end - want.at)) {
            return 1;
        }
        at = l->line.end;
    }
    return 0;
}

/* ---- the file --------------------------------------------------------------------------- */

/* A name without a directory is in Windows's own. */
static uint64_t open_profile(const uint16_t *name, uint32_t access, uint32_t disposition) {
    static const uint16_t win_ini[] = { 'w', 'i', 'n', '.', 'i', 'n', 'i', 0 };
    uint16_t *path;
    uint32_t i, n, dir = 0;
    uint64_t h;

    name = name ? name : win_ini;
    n = len_w(name);
    if (n == 0u) {
        SetLastError(E_ACCESS);   /* it would be the directory */
        return INVALID_H;
    }
    for (i = 0; i < n && name[i] != '\\' && name[i] != '/' && name[i] != ':'; i++) {
    }
    if (i < n) {
        return CreateFileW(name, access, SHARE_ALL, 0, disposition, 0x80u, 0);
    }
    path = (uint16_t *)take((PATH_UNITS + n + 2u) * 2u);
    if (!path) {
        return INVALID_H;
    }
    dir = GetWindowsDirectoryW(path, PATH_UNITS);
    path[dir++] = '\\';
    for (i = 0; i <= n; i++) {
        path[dir + i] = name[i];
    }
    h = CreateFileW(path, access, SHARE_ALL, 0, disposition, 0x80u, 0);
    give(path);
    return h;
}

/* The text of an open file; `room` units are left after it. */
static int load(uint64_t h, file_t *f) {
    int64_t size = 0;
    uint32_t got = 0;
    uint8_t *raw;
    int32_t n = 0;

    f->text = 0;
    f->len = 0;
    f->wide = 0;
    if (!GetFileSizeEx(h, &size)) {
        return 0;
    }
    if (size > (int64_t)FILE_MAX) {
        return refuse(E_MEMORY);
    }
    raw = (uint8_t *)take((uint64_t)size);
    if (!raw) {
        return 0;
    }
    if (size != 0 && !ReadFile(h, raw, (uint32_t)size, &got, 0)) {
        give(raw);
        return 0;
    }
    if (got >= 2u && raw[0] == 0xFFu && raw[1] == 0xFEu) {
        uint32_t i;

        f->wide = 1;
        f->len = (got - 2u) / 2u;
        for (i = 0; i < f->len; i++) {   /* down by the mark, in place */
            ((uint16_t *)(void *)raw)[i] = ((uint16_t *)(void *)raw)[i + 1u];
        }
        f->text = (uint16_t *)(void *)raw;
        return 1;
    }
    f->text = (uint16_t *)take((uint64_t)got * 2u);
    if (f->text && got != 0u) {
        n = MultiByteToWideChar(0, 0, (const char *)raw, (int32_t)got, f->text, (int32_t)got);
    }
    give(raw);
    f->len = n > 0 ? (uint32_t)n : 0u;
    return f->text != 0;
}

static int read_profile(const uint16_t *name, file_t *f) {
    const uint64_t h = open_profile(name, 0x80000000u /* GENERIC_READ */, 3u /* OPEN_EXISTING */);
    int ok;

    f->text = 0;
    f->len = 0;
    if (h == INVALID_H) {
        return 0;
    }
    ok = load(h, f);
    (void)CloseHandle(h);
    return ok;
}

/* ---- reading ---------------------------------------------------------------------------- */

/* What a call gives back: `n` units counted, and every one asked for past the
 * buffer dropped. A list is ended by a second zero, and one that does not fit
 * keeps two for it. */
typedef struct {
    uint16_t *buf;
    uint32_t cap, n;
} out_t;

static void out_unit(out_t *o, uint16_t c) {
    if (o->n < o->cap) {
        o->buf[o->n] = c;
    }
    o->n++;
}

static void out_text(out_t *o, const uint16_t *t, uint32_t n) {
    uint32_t i;

    for (i = 0; i < n; i++) {
        out_unit(o, t[i]);
    }
}

/* The units returned; `zeros` more than those were written. */
static uint32_t out_string(out_t *o, uint32_t *zeros) {
    if (o->n >= o->cap) {
        o->n = o->cap - 1u;
    }
    o->buf[o->n] = 0;
    *zeros = 1;
    return o->n;
}

static uint32_t out_list(out_t *o, uint32_t *zeros) {
    if (o->n == 0u && o->cap >= 2u) {      /* a list of nothing ends twice too (#304) */
        o->buf[0] = o->buf[1] = 0;
        *zeros = 2;
        return 0;
    }
    if (o->n + 1u >= o->cap) {
        if (o->cap < 2u) {
            return out_string(o, zeros);
        }
        o->n = o->cap - 2u;
        o->buf[o->n] = o->buf[o->n + 1u] = 0;
        *zeros = 2;
        return o->n;
    }
    o->buf[o->n] = 0;
    *zeros = 1;
    return o->n;
}

static void out_names(out_t *o, const file_t *f) {
    uint32_t at = 0;
    line_t l;

    for (; line_at(f, at, &l); at = l.line.end) {
        if (l.kind == L_SECTION) {
            out_text(o, f->text + l.key.at, l.key.end - l.key.at);
            out_unit(o, 0);
        }
    }
}

/* A section's names, those with a '=' after them; or all of its lines. */
static void out_lines(out_t *o, const file_t *f, span_t body, int names) {
    uint32_t at = body.at;
    line_t l;

    for (; at < body.end && line_at(f, at, &l); at = l.line.end) {
        if (l.kind == L_KEY || (l.kind == L_TEXT && !names)) {
            out_text(o, f->text + l.key.at, l.key.end - l.key.at);
            if (l.kind == L_KEY && !names) {
                out_unit(o, '=');
                out_text(o, f->text + l.value.at, l.value.end - l.value.at);
            }
            out_unit(o, 0);
        }
    }
}

static uint32_t get_string(const uint16_t *name, const uint16_t *key, const uint16_t *def, uint16_t *buf,
                           uint32_t cap, const uint16_t *file, uint32_t *zeros) {
    out_t o = { buf, cap, 0 };
    uint32_t n = len_w(def);
    file_t f;
    span_t body;
    line_t l;
    int read;

    *zeros = 0;
    if (!buf || cap == 0u) {
        return 0;
    }
    read = read_profile(file, &f);
    if (read && !name) {
        out_names(&o, &f);
        give(f.text);
        return out_list(&o, zeros);
    }
    if (read && section(&f, name, &body, 0)) {
        if (!key) {
            out_lines(&o, &f, body, 1);
            give(f.text);
            return out_list(&o, zeros);
        }
        if (key_line(&f, body, key, &l)) {
            const uint16_t *t = f.text;

            /* A value in quotation marks is what is between them. */
            if (l.value.end - l.value.at >= 2u && (t[l.value.at] == '"' || t[l.value.at] == '\'') &&
                t[l.value.end - 1u] == t[l.value.at]) {
                l.value.at++;
                l.value.end--;
            }
            out_text(&o, t + l.value.at, l.value.end - l.value.at);
            give(f.text);
            return out_string(&o, zeros);
        }
    }
    if (read) {
        SetLastError(E_NOT_FOUND);
    }
    give(f.text);
    while (n != 0u && def[n - 1u] == ' ') {
        n--;
    }
    out_text(&o, def, n);
    return out_string(&o, zeros);
}

uint32_t GetPrivateProfileStringW(const uint16_t *name, const uint16_t *key, const uint16_t *def, uint16_t *buf,
                                  uint32_t cap, const uint16_t *file) {
    uint32_t zeros;

    return get_string(name, key, def, buf, cap, file, &zeros);
}

/* A number as far as it goes, modulo 2^32: "42A" is 42 and "B4" is 0. */
uint32_t GetPrivateProfileIntW(const uint16_t *name, const uint16_t *key, int32_t def, const uint16_t *file) {
    uint16_t w[40];
    const uint32_t n = GetPrivateProfileStringW(name, key, 0, w, 40u, file);
    uint32_t v = 0, i = 0;
    int minus;

    if (n == 0u) {
        return (uint32_t)def;
    }
    minus = w[0] == '-';
    for (i = minus || w[0] == '+'; w[i] >= '0' && w[i] <= '9'; i++) {
        v = v * 10u + (w[i] - (uint32_t)'0');
    }
    return minus ? 0u - v : v;
}

static uint32_t get_section(const uint16_t *name, uint16_t *buf, uint32_t cap, const uint16_t *file, uint32_t *zeros) {
    out_t o = { buf, cap, 0 };
    file_t f;
    span_t body;

    *zeros = 0;
    if (!name || !buf || cap == 0u) {
        return (uint32_t)refuse(E_PARAMETER);
    }
    if (!read_profile(file, &f)) {
        return 0;
    }
    if (section(&f, name, &body, 0)) {
        out_lines(&o, &f, body, 0);
        SetLastError(0);
    } else {
        SetLastError(E_NOT_FOUND);
    }
    give(f.text);
    return out_list(&o, zeros);
}

uint32_t GetPrivateProfileSectionW(const uint16_t *name, uint16_t *buf, uint32_t cap, const uint16_t *file) {
    uint32_t zeros;

    return get_section(name, buf, cap, file, &zeros);
}

uint32_t GetPrivateProfileSectionNamesW(uint16_t *buf, uint32_t cap, const uint16_t *file) {
    return GetPrivateProfileStringW(0, 0, 0, buf, cap, file);
}

/* ---- writing ---------------------------------------------------------------------------- */

/* Put `with` where `cut` is, and write the file. */
static BOOL32 splice(uint64_t h, const file_t *f, span_t cut, const uint16_t *with, uint32_t n) {
    const uint32_t len = f->len - (cut.end - cut.at) + n;
    uint16_t *w = (uint16_t *)take((len + 1ull) * 2u);
    uint32_t i, at = 0, bytes, done = 0;
    uint8_t *raw = 0;
    BOOL32 ok;

    if (!w) {
        return 0;
    }
    w[at++] = 0xFEFFu;
    for (i = 0; i < cut.at; i++) {
        w[at++] = f->text[i];
    }
    for (i = 0; i < n; i++) {
        w[at++] = with[i];
    }
    for (i = cut.end; i < f->len; i++) {
        w[at++] = f->text[i];
    }
    bytes = at * 2u;
    if (!f->wide) {
        const int32_t need = len ? WideCharToMultiByte(0, 0, w + 1, (int32_t)len, 0, 0, 0, 0) : 0;

        raw = (uint8_t *)take((uint32_t)need);
        if (!raw) {
            give(w);
            return 0;
        }
        bytes = need ? (uint32_t)WideCharToMultiByte(0, 0, w + 1, (int32_t)len, (char *)raw, need, 0, 0) : 0u;
    }
    ok = SetFilePointerEx(h, 0, 0, 0) && (bytes == 0u || (WriteFile(h, raw ? (void *)raw : (void *)w, bytes, &done, 0) &&
                                                          done == bytes)) && SetEndOfFile(h);
    give(raw);
    give(w);
    return ok;
}

static uint32_t put(uint16_t *to, uint32_t at, const uint16_t *s, uint32_t n) {
    uint32_t i;

    for (i = 0; i < n; i++) {
        to[at + i] = s[i];
    }
    return at + n;
}

static uint32_t put_eol(uint16_t *to, uint32_t at) {
    to[at] = '\r';
    to[at + 1u] = '\n';
    return at + 2u;
}

/* Where a line is added to a section: after its last that is not blank. */
static uint32_t section_end(const file_t *f, span_t body) {
    uint32_t at = body.at, end = body.at;
    line_t l;

    for (; at < body.end && line_at(f, at, &l); at = l.line.end) {
        const uint16_t c = f->text[l.key.at < f->len ? l.key.at : f->len - 1u];

        if (l.kind != L_BLANK || c == ';') {
            end = l.line.end;
        }
    }
    return end;
}

/* Section `name`: its line for `key` made `value`, or taken away without one;
 * without a key all of it made `lines`, a list, or taken away without that. */
static BOOL32 change(const uint16_t *name, const uint16_t *key, const uint16_t *value, const uint16_t *lines,
                     const uint16_t *file) {
    const int adds = key ? value != 0 : lines != 0;
    const uint32_t nn = len_w(name), nk = len_w(key), nv = len_w(value);
    uint32_t total = nn + nk + nv + 16u, at = 0, i;
    span_t body = { 0, 0 }, header = { 0, 0 }, cut;
    uint16_t *w = 0;
    BOOL32 ok = 1;
    line_t l;
    file_t f;
    uint64_t h;
    int there;

    for (i = 0; lines && lines[i]; i += len_w(lines + i) + 1u) {
        total += len_w(lines + i) + 2u;
    }
    /* Made if it is not there, to take something away from too: as Windows. */
    h = open_profile(file, 0xC0000000u, 4u /* OPEN_ALWAYS */);
    if (h == INVALID_H) {
        return 0;
    }
    if (!load(h, &f) || !(w = (uint16_t *)take(total * 2ull))) {
        give(f.text);
        (void)CloseHandle(h);
        return 0;
    }
    there = section(&f, name, &body, &header);
    cut.at = cut.end = f.len;
    if (there && key && key_line(&f, body, key, &l)) {
        cut = l.line;
    } else if (there && key) {
        cut.at = cut.end = section_end(&f, body);
    } else if (there) {
        cut.at = lines ? body.at : header.at;
        cut.end = lines ? section_end(&f, body) : body.end;
    }
    if (adds) {
        if (cut.at != 0u && f.text[cut.at - 1u] != '\n' && f.text[cut.at - 1u] != '\r') {
            at = put_eol(w, at);   /* the line before had no end */
        }
        if (!there) {
            w[at++] = '[';
            at = put(w, at, name, nn);
            w[at++] = ']';
            at = put_eol(w, at);
        }
        if (key) {
            at = put(w, at, key, nk);
            w[at++] = '=';
            at = put(w, at, value, nv);
            at = put_eol(w, at);
        }
        for (i = 0; lines && lines[i]; i += len_w(lines + i) + 1u) {
            at = put(w, at, lines + i, len_w(lines + i));
            at = put_eol(w, at);
        }
    }
    if (adds || cut.at != cut.end) {
        ok = splice(h, &f, cut, w, at);
    }
    give(w);
    give(f.text);
    (void)CloseHandle(h);
    return ok;
}

BOOL32 WritePrivateProfileStringW(const uint16_t *name, const uint16_t *key, const uint16_t *value,
                                  const uint16_t *file) {
    BOOL32 ok;

    if (!name) {
        /* With nothing named it empties a cache, which there is none of. */
        return key || value ? refuse(E_NOT_FOUND) : 0;
    }
    RtlAcquireSRWLockExclusive(&g_lock);
    ok = change(name, key, value, 0, file);
    RtlReleaseSRWLockExclusive(&g_lock);
    return ok;
}

BOOL32 WritePrivateProfileSectionW(const uint16_t *name, const uint16_t *lines, const uint16_t *file) {
    BOOL32 ok;

    if (!name) {
        return lines ? refuse(E_NOT_FOUND) : 0;
    }
    RtlAcquireSRWLockExclusive(&g_lock);
    ok = change(name, 0, 0, lines, file);
    RtlReleaseSRWLockExclusive(&g_lock);
    return ok;
}

/* ---- a structure: its bytes in hexadecimal, and their sum --------------------------------- */

static int hex(uint16_t c) {
    return c >= '0' && c <= '9' ? c - '0' : c >= 'A' && c <= 'F' ? c - 'A' + 10 : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
}

BOOL32 WritePrivateProfileStructW(const uint16_t *name, const uint16_t *key, const void *data, uint32_t size,
                                  const uint16_t *file) {
    static const char digits[] = "0123456789ABCDEF";
    const uint8_t *b = (const uint8_t *)data;
    uint8_t sum = 0;
    uint16_t *w;
    uint32_t i;
    BOOL32 ok;

    if (!data) {
        return WritePrivateProfileStringW(name, key, 0, file);
    }
    if (size > FILE_MAX) {
        return refuse(E_PARAMETER);
    }
    w = (uint16_t *)take((size * 2ull + 3u) * 2u);
    if (!w) {
        return 0;
    }
    for (i = 0; i <= size; i++) {
        const uint8_t v = i < size ? b[i] : sum;

        w[2u * i] = (uint16_t)digits[v >> 4];
        w[2u * i + 1u] = (uint16_t)digits[v & 15u];
        sum = (uint8_t)(sum + v);
    }
    w[2u * size + 2u] = 0;
    ok = WritePrivateProfileStringW(name, key, w, file);
    give(w);
    return ok;
}

BOOL32 GetPrivateProfileStructW(const uint16_t *name, const uint16_t *key, void *data, uint32_t size,
                                const uint16_t *file) {
    uint8_t *b = (uint8_t *)data, sum = 0;
    uint16_t *w;
    uint32_t i, n;

    if (!data || size > FILE_MAX) {
        return refuse(E_PARAMETER);
    }
    w = (uint16_t *)take((size * 2ull + 4u) * 2u);
    if (!w) {
        return 0;
    }
    n = GetPrivateProfileStringW(name, key, 0, w, size * 2u + 4u, file);
    for (i = 0; n == size * 2u + 2u && i <= size; i++) {
        const int hi = hex(w[2u * i]), lo = hex(w[2u * i + 1u]);

        if (hi < 0 || lo < 0 || (i == size && (uint8_t)(hi * 16 + lo) != sum)) {
            break;
        }
        sum = (uint8_t)(sum + hi * 16 + lo);
    }
    if (i <= size) {
        give(w);
        return refuse(n == size * 2u + 2u ? E_DATA : E_LENGTH);
    }
    for (i = 0; i < size; i++) {
        b[i] = (uint8_t)(hex(w[2u * i]) * 16 + hex(w[2u * i + 1u]));
    }
    give(w);
    return 1;
}

/* ---- the same in the ANSI code page ------------------------------------------------------- */

/* `s` as UTF-16, `bytes` of it or up to its end (0); null for null. */
static uint16_t *wide(const char *s, uint32_t bytes, int *bad) {
    int32_t n;
    uint16_t *w;

    if (!s) {
        return 0;
    }
    n = MultiByteToWideChar(0, 0, s, bytes ? (int32_t)bytes : -1, 0, 0);
    w = (uint16_t *)take((uint32_t)(n > 0 ? n : 0) * 2ull + 2u);
    if (!w) {
        *bad = 1;
        return 0;
    }
    w[0] = 0;
    if (n > 0) {
        (void)MultiByteToWideChar(0, 0, s, bytes ? (int32_t)bytes : -1, w, n);
    }
    return w;
}

/* A character is a byte of the code page, so counts are the same in both. */
static void narrow(const uint16_t *w, uint32_t n, char *out) {
    if (n != 0u) {
        (void)WideCharToMultiByte(0, 0, w, (int32_t)n, out, (int32_t)n, 0, 0);
    }
}

typedef struct {
    uint16_t *name, *key, *value, *file, *buf;
    int bad;
} args_t;

static args_t args(const char *name, const char *key, const char *value, const char *file, uint32_t cap) {
    args_t a = { 0, 0, 0, 0, 0, 0 };

    a.name = wide(name, 0, &a.bad);
    a.key = wide(key, 0, &a.bad);
    a.value = wide(value, 0, &a.bad);
    a.file = wide(file, 0, &a.bad);
    if (cap != 0u) {
        a.buf = (uint16_t *)take(cap * 2ull);
        a.bad |= !a.buf;
    }
    return a;
}

static void done(const args_t *a) {
    give(a->name);
    give(a->key);
    give(a->value);
    give(a->file);
    give(a->buf);
}

uint32_t GetPrivateProfileStringA(const char *name, const char *key, const char *def, char *buf, uint32_t cap,
                                  const char *file) {
    const args_t a = args(name, key, def, file, buf ? cap : 0u);
    uint32_t n = 0, zeros = 0;

    if (!a.bad) {
        n = get_string(a.name, a.key, a.value, a.buf, cap, a.file, &zeros);
        narrow(a.buf, n + zeros, buf);
    }
    done(&a);
    return n;
}

uint32_t GetPrivateProfileIntA(const char *name, const char *key, int32_t def, const char *file) {
    const args_t a = args(name, key, 0, file, 0);
    const uint32_t v = a.bad ? (uint32_t)def : GetPrivateProfileIntW(a.name, a.key, def, a.file);

    done(&a);
    return v;
}

uint32_t GetPrivateProfileSectionA(const char *name, char *buf, uint32_t cap, const char *file) {
    const args_t a = args(name, 0, 0, file, buf ? cap : 0u);
    uint32_t n = 0, zeros = 0;

    if (!a.bad) {
        n = get_section(a.name, a.buf, cap, a.file, &zeros);
        narrow(a.buf, n + zeros, buf);
    }
    done(&a);
    return n;
}

uint32_t GetPrivateProfileSectionNamesA(char *buf, uint32_t cap, const char *file) {
    return GetPrivateProfileStringA(0, 0, 0, buf, cap, file);
}

BOOL32 WritePrivateProfileStringA(const char *name, const char *key, const char *value, const char *file) {
    const args_t a = args(name, key, value, file, 0);
    const BOOL32 ok = !a.bad && WritePrivateProfileStringW(a.name, a.key, a.value, a.file);

    done(&a);
    return ok;
}

BOOL32 WritePrivateProfileSectionA(const char *name, const char *lines, const char *file) {
    args_t a = args(name, 0, 0, file, 0);
    uint32_t n = 0;
    BOOL32 ok;

    while (lines && lines[n]) {
        while (lines[n]) {
            n++;
        }
        n++;
    }
    a.value = lines ? wide(lines, n + 1u, &a.bad) : 0;
    ok = !a.bad && WritePrivateProfileSectionW(a.name, a.value, a.file);
    done(&a);
    return ok;
}

BOOL32 WritePrivateProfileStructA(const char *name, const char *key, const void *data, uint32_t size,
                                  const char *file) {
    const args_t a = args(name, key, 0, file, 0);
    const BOOL32 ok = !a.bad && WritePrivateProfileStructW(a.name, a.key, data, size, a.file);

    done(&a);
    return ok;
}

BOOL32 GetPrivateProfileStructA(const char *name, const char *key, void *data, uint32_t size, const char *file) {
    const args_t a = args(name, key, 0, file, 0);
    const BOOL32 ok = !a.bad && GetPrivateProfileStructW(a.name, a.key, data, size, a.file);

    done(&a);
    return ok;
}

/* ---- win.ini ------------------------------------------------------------------------------ */

uint32_t GetProfileStringW(const uint16_t *name, const uint16_t *key, const uint16_t *def, uint16_t *buf, uint32_t cap) {
    return GetPrivateProfileStringW(name, key, def, buf, cap, 0);
}

uint32_t GetProfileStringA(const char *name, const char *key, const char *def, char *buf, uint32_t cap) {
    return GetPrivateProfileStringA(name, key, def, buf, cap, 0);
}

uint32_t GetProfileIntW(const uint16_t *name, const uint16_t *key, int32_t def) {
    return GetPrivateProfileIntW(name, key, def, 0);
}

uint32_t GetProfileIntA(const char *name, const char *key, int32_t def) {
    return GetPrivateProfileIntA(name, key, def, 0);
}

uint32_t GetProfileSectionW(const uint16_t *name, uint16_t *buf, uint32_t cap) {
    return GetPrivateProfileSectionW(name, buf, cap, 0);
}

uint32_t GetProfileSectionA(const char *name, char *buf, uint32_t cap) {
    return GetPrivateProfileSectionA(name, buf, cap, 0);
}

BOOL32 WriteProfileStringW(const uint16_t *name, const uint16_t *key, const uint16_t *value) {
    return WritePrivateProfileStringW(name, key, value, 0);
}

BOOL32 WriteProfileStringA(const char *name, const char *key, const char *value) {
    return WritePrivateProfileStringA(name, key, value, 0);
}

BOOL32 WriteProfileSectionW(const uint16_t *name, const uint16_t *lines) {
    return WritePrivateProfileSectionW(name, lines, 0);
}

BOOL32 WriteProfileSectionA(const char *name, const char *lines) {
    return WritePrivateProfileSectionA(name, lines, 0);
}
