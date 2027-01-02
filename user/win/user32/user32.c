/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Our user32.dll (docs/abi/windows.md W8 step 5).
 *
 * wsprintf, the character case functions, strings out of resources, the handles there
 * is one of, device contexts of windows, and what window.c - classes, windows, messages -
 * and screen.c stand on. Exports are named in user32.def. */

#include "vibeos_ntdll.h"
#include "vibeos_con_input.h"   /* the en-US keyboard */
#include "vibeos_user32.h"
#include "vibeos_screen.h"

typedef int32_t BOOL32;

#define ERROR_INVALID_PARAMETER    87u
#define ERROR_CALL_NOT_IMPLEMENTED 120u

/* The handles there is one of. Windows' values are not documented and
 * programs compare them only with each other and with zero. */
#define DESKTOP_WINDOW  USER_DESKTOP
#define WINDOW_STATION  0x20u
#define DESKTOP_HANDLE  0x24u

#define WSPRINTF_MAX 1024u   /* Windows writes at most this many characters */

static void set_error(uint32_t e) {
    __asm__ __volatile__("movl %0, %%gs:%c1" : : "r"(e), "i"(VIBEOS_TEB_LAST_ERROR) : "memory");
}

/* ---- wsprintf ---------------------------------------------------------------------------- */

/* One formatter for both widths: the output is collected as UTF-16 and narrowed
 * at the end for the ANSI form, through the code page ntdll uses. */
typedef struct {
    uint16_t buf[WSPRINTF_MAX];
    uint32_t n;
} wsp_out_t;

static void put(wsp_out_t *o, uint16_t c) {
    if (o->n < WSPRINTF_MAX - 1u) {
        o->buf[o->n++] = c;
    }
}

static void pad(wsp_out_t *o, uint16_t c, int32_t count) {
    while (count-- > 0) {
        put(o, c);
    }
}

static uint16_t widen_char(char c) {
    uint16_t w = 0;
    uint32_t got = 0;

    (void)RtlMultiByteToUnicodeN(&w, 2u, &got, &c, 1u);
    return got ? w : (uint16_t)(uint8_t)c;
}

static void format(wsp_out_t *o, const void *fmt_v, int wide, __builtin_va_list ap) {
    const char *fa = (const char *)fmt_v;
    const uint16_t *fw = (const uint16_t *)fmt_v;
    uint32_t i = 0;

#define FC(k) (wide ? fw[(k)] : (uint16_t)(uint8_t)fa[(k)])
    o->n = 0;
    while (FC(i)) {
        int left = 0, zero = 0, alt = 0, prec = -1, size = 0;   /* size: 0 int, 1 short, 2 long, 3 64 */
        int32_t width = 0;
        uint16_t t;

        if (FC(i) != '%') {
            put(o, wide ? fw[i] : widen_char(fa[i]));
            i++;
            continue;
        }
        i++;
        for (;;) {
            if (FC(i) == '-') {
                left = 1;
            } else if (FC(i) == '0') {
                zero = 1;
            } else if (FC(i) == '#') {
                alt = 1;
            } else {
                break;
            }
            i++;
        }
        while (FC(i) >= '0' && FC(i) <= '9') {
            width = width * 10 + (int32_t)(FC(i) - '0');
            i++;
        }
        if (FC(i) == '.') {
            i++;
            prec = 0;
            while (FC(i) >= '0' && FC(i) <= '9') {
                prec = prec * 10 + (int)(FC(i) - '0');
                i++;
            }
        }
        if (FC(i) == 'h') {
            size = 1;
            i++;
        } else if (FC(i) == 'l') {
            size = 2;
            i++;
        } else if (FC(i) == 'w') {
            size = 2;   /* wide, for c and s */
            i++;
        } else if (FC(i) == 'I' && FC(i + 1u) == '6' && FC(i + 2u) == '4') {
            size = 3;
            i += 3u;
        } else if (FC(i) == 'I' && FC(i + 1u) == '3' && FC(i + 2u) == '2') {
            i += 3u;
        } else if (FC(i) == 'I') {
            size = 3;   /* pointer-sized, which is 64 bits here */
            i++;
        }
        t = FC(i);
        if (t == 0) {
            break;
        }
        i++;
        if (t == 'c' || t == 'C') {
            /* %c is the caller's width, %C the other one; h and l force narrow
             * and wide. */
            int as_wide = (t == 'c') ? wide : !wide;
            uint32_t v = __builtin_va_arg(ap, uint32_t);
            uint16_t c;

            if (size == 1) {
                as_wide = 0;
            } else if (size == 2) {
                as_wide = 1;
            }
            c = as_wide ? (uint16_t)v : widen_char((char)v);
            if (!left) {
                pad(o, zero ? '0' : ' ', width - 1);
            }
            put(o, c);
            if (left) {
                pad(o, ' ', width - 1);
            }
        } else if (t == 's' || t == 'S') {
            int as_wide = (t == 's') ? wide : !wide;
            const void *s = __builtin_va_arg(ap, const void *);
            int32_t len = 0;

            if (size == 1) {
                as_wide = 0;
            } else if (size == 2) {
                as_wide = 1;
            }
            if (!s) {
                s = as_wide ? (const void *)u"(null)" : (const void *)"(null)";
            }
            while ((as_wide ? ((const uint16_t *)s)[len] : (uint16_t)((const char *)s)[len]) &&
                   (prec < 0 || len < prec)) {
                len++;
            }
            if (!left) {
                pad(o, zero ? '0' : ' ', width - len);
            }
            for (int32_t k = 0; k < len; k++) {
                put(o, as_wide ? ((const uint16_t *)s)[k] : widen_char(((const char *)s)[k]));
            }
            if (left) {
                pad(o, ' ', width - len);
            }
        } else if (t == 'd' || t == 'i' || t == 'u' || t == 'x' || t == 'X' || t == 'p') {
            uint64_t v;
            int neg = 0;
            char digits[24];
            int nd = 0;
            const char *set = (t == 'X' || t == 'p') ? "0123456789ABCDEF" : "0123456789abcdef";
            uint32_t base = (t == 'x' || t == 'X' || t == 'p') ? 16u : 10u;
            int32_t body;
            int prefix;

            if (t == 'p') {
                v = (uint64_t)(uintptr_t)__builtin_va_arg(ap, void *);
                prec = 16;
            } else if (size == 3) {
                v = __builtin_va_arg(ap, uint64_t);
            } else {
                uint32_t w32 = __builtin_va_arg(ap, uint32_t);

                if (size == 1) {
                    w32 = (t == 'd' || t == 'i') ? (uint32_t)(int32_t)(int16_t)w32 : (w32 & 0xFFFFu);
                }
                v = (t == 'd' || t == 'i') ? (uint64_t)(int64_t)(int32_t)w32 : (uint64_t)w32;
            }
            if ((t == 'd' || t == 'i') && (int64_t)v < 0) {
                neg = 1;
                v = (uint64_t)(-(int64_t)v);
            }
            do {
                digits[nd++] = set[v % base];
                v /= base;
            } while (v != 0u);
            if (prec == 0 && nd == 1 && digits[0] == '0') {
                nd = 0;   /* ".0" of zero prints nothing, as C's printf */
            }
            prefix = (alt && base == 16u && t != 'p') ? 2 : 0;
            body = (nd > prec ? nd : prec) + neg + prefix;
            if (!left && !(zero && prec < 0)) {
                pad(o, ' ', width - body);
            }
            if (neg) {
                put(o, '-');
            }
            if (prefix) {
                put(o, '0');
                put(o, (uint16_t)t);
            }
            if (!left && zero && prec < 0) {
                pad(o, '0', width - body);
            }
            pad(o, '0', prec - nd);
            while (nd > 0) {
                put(o, (uint16_t)(uint8_t)digits[--nd]);
            }
            if (left) {
                pad(o, ' ', width - body);
            }
        } else {
            put(o, t);   /* %% and anything unknown: the character itself */
        }
    }
#undef FC
    o->buf[o->n] = 0;
}

int32_t wvsprintfW(uint16_t *out, const uint16_t *fmt, __builtin_va_list ap) {
    static wsp_out_t o;   /* 2 KiB: kept off a thread's first stack page */
    uint32_t k;

    if (!out || !fmt) {
        return -1;
    }
    format(&o, fmt, 1, ap);
    for (k = 0; k <= o.n; k++) {
        out[k] = o.buf[k];
    }
    return (int32_t)o.n;
}

int32_t wvsprintfA(char *out, const char *fmt, __builtin_va_list ap) {
    static wsp_out_t o;
    uint32_t k;

    if (!out || !fmt) {
        return -1;
    }
    format(&o, fmt, 0, ap);
    /* Back to Windows-1252: Latin-1 is the same bytes; anything else that
     * code page cannot spell is '?', as WideCharToMultiByte's default. */
    for (k = 0; k < o.n; k++) {
        uint16_t c = o.buf[k];

        out[k] = (char)(c < 0x100u ? c : (uint16_t)'?');
    }
    out[o.n] = 0;
    return (int32_t)o.n;
}

int32_t wsprintfW(uint16_t *out, const uint16_t *fmt, ...) {
    __builtin_va_list ap;
    int32_t r;

    __builtin_va_start(ap, fmt);
    r = wvsprintfW(out, fmt, ap);
    __builtin_va_end(ap);
    return r;
}

int32_t wsprintfA(char *out, const char *fmt, ...) {
    __builtin_va_list ap;
    int32_t r;

    __builtin_va_start(ap, fmt);
    r = wvsprintfA(out, fmt, ap);
    __builtin_va_end(ap);
    return r;
}

/* ---- character case ---------------------------------------------------------------------- */

/* Windows-1252 and the Latin-1 block of UTF-16: the two letters outside the
 * ASCII rules are the ones a code page puts above 0xC0. */
static uint16_t up_w(uint16_t c) {
    if ((c >= 'a' && c <= 'z') || (c >= 0xE0u && c <= 0xFEu && c != 0xF7u)) {
        return (uint16_t)(c - 0x20u);
    }
    return c == 0xFFu ? 0x178u : c;
}

static uint16_t low_w(uint16_t c) {
    if ((c >= 'A' && c <= 'Z') || (c >= 0xC0u && c <= 0xDEu && c != 0xD7u)) {
        return (uint16_t)(c + 0x20u);
    }
    return c == 0x178u ? 0xFFu : c;
}

static uint8_t up_a(uint8_t c) {
    return (c >= 'a' && c <= 'z') || (c >= 0xE0u && c <= 0xFEu && c != 0xF7u) ? (uint8_t)(c - 0x20u) : c;
}

static uint8_t low_a(uint8_t c) {
    return (c >= 'A' && c <= 'Z') || (c >= 0xC0u && c <= 0xDEu && c != 0xD7u) ? (uint8_t)(c + 0x20u) : c;
}

/* A pointer below 64 KiB is a character, not a string: the call converts the
 * one in the low word and gives it back the same way. */
#define IS_CHAR(p) ((uintptr_t)(p) < 0x10000u)

char *CharUpperA(char *s) {
    if (IS_CHAR(s)) {
        return (char *)(uintptr_t)up_a((uint8_t)(uintptr_t)s);
    }
    for (char *p = s; *p; p++) {
        *p = (char)up_a((uint8_t)*p);
    }
    return s;
}

char *CharLowerA(char *s) {
    if (IS_CHAR(s)) {
        return (char *)(uintptr_t)low_a((uint8_t)(uintptr_t)s);
    }
    for (char *p = s; *p; p++) {
        *p = (char)low_a((uint8_t)*p);
    }
    return s;
}

uint16_t *CharUpperW(uint16_t *s) {
    if (IS_CHAR(s)) {
        return (uint16_t *)(uintptr_t)up_w((uint16_t)(uintptr_t)s);
    }
    for (uint16_t *p = s; *p; p++) {
        *p = up_w(*p);
    }
    return s;
}

uint16_t *CharLowerW(uint16_t *s) {
    if (IS_CHAR(s)) {
        return (uint16_t *)(uintptr_t)low_w((uint16_t)(uintptr_t)s);
    }
    for (uint16_t *p = s; *p; p++) {
        *p = low_w(*p);
    }
    return s;
}

uint32_t CharUpperBuffA(char *s, uint32_t n) {
    for (uint32_t i = 0; s && i < n; i++) {
        s[i] = (char)up_a((uint8_t)s[i]);
    }
    return s ? n : 0u;
}

uint32_t CharLowerBuffA(char *s, uint32_t n) {
    for (uint32_t i = 0; s && i < n; i++) {
        s[i] = (char)low_a((uint8_t)s[i]);
    }
    return s ? n : 0u;
}

uint32_t CharUpperBuffW(uint16_t *s, uint32_t n) {
    for (uint32_t i = 0; s && i < n; i++) {
        s[i] = up_w(s[i]);
    }
    return s ? n : 0u;
}

uint32_t CharLowerBuffW(uint16_t *s, uint32_t n) {
    for (uint32_t i = 0; s && i < n; i++) {
        s[i] = low_w(s[i]);
    }
    return s ? n : 0u;
}

BOOL32 IsCharAlphaA(char c) { return low_a((uint8_t)c) != up_a((uint8_t)c); }
BOOL32 IsCharAlphaW(uint16_t c) { return low_w(c) != up_w(c); }
BOOL32 IsCharUpperA(char c) { return IsCharAlphaA(c) && up_a((uint8_t)c) == (uint8_t)c; }
BOOL32 IsCharUpperW(uint16_t c) { return IsCharAlphaW(c) && up_w(c) == c; }
BOOL32 IsCharLowerA(char c) { return IsCharAlphaA(c) && low_a((uint8_t)c) == (uint8_t)c; }
BOOL32 IsCharLowerW(uint16_t c) { return IsCharAlphaW(c) && low_w(c) == c; }

/* ---- the handles there is one of --------------------------------------------------------- */

uint64_t GetDesktopWindow(void) { return DESKTOP_WINDOW; }
uint64_t GetProcessWindowStation(void) { return WINDOW_STATION; }
uint64_t GetThreadDesktop(uint32_t tid) {
    (void)tid;
    return DESKTOP_HANDLE;
}

/* Screen metrics of the one display gdi32 describes. */
#define SM_CXSCREEN 0
#define SM_CYSCREEN 1
#define SM_CXFULLSCREEN 16
#define SM_CYFULLSCREEN 17
#define SM_CXVIRTUALSCREEN 78
#define SM_CYVIRTUALSCREEN 79

/* Windows 10's at 96 dots an inch: scroll bars, the frame, icons, a mouse with a wheel. */
static const uint8_t g_metrics[][2] = {
    {2, 17}, {3, 17}, {4, 23}, {5, 1}, {6, 1}, {7, 3}, {8, 3}, {9, 17}, {10, 17}, {11, 32}, {12, 32}, {13, 32}, {14, 32}, {15, 20},
    {19, 1}, {20, 17}, {21, 17}, {28, 136}, {29, 39}, {30, 36}, {31, 22}, {32, 4}, {33, 4}, {34, 136}, {35, 39}, {36, 4}, {37, 4},
    {43, 3}, {45, 2}, {46, 2}, {49, 16}, {50, 16}, {51, 23}, {52, 22}, {53, 22}, {54, 19}, {55, 19}, {68, 4}, {69, 4}, {71, 15},
    {72, 15}, {75, 1}, {80, 1}, {81, 1}, {92, 4}};

int32_t GetSystemMetrics(int32_t index) {
    switch (index) {
    case SM_CXSCREEN:
    case SM_CXFULLSCREEN:
    case SM_CXVIRTUALSCREEN:
        (void)us_start();
        return user_screen().x;
    case SM_CYSCREEN:
    case SM_CYFULLSCREEN:
    case SM_CYVIRTUALSCREEN:
        (void)us_start();
        return user_screen().y;
    default:
        for (uint32_t i = 0; i < sizeof(g_metrics) / 2u; i++) {
            if (g_metrics[i][0] == index) {
                return g_metrics[i][1];
            }
        }
        return 0;
    }
}

/* A string out of the module's own RT_STRING resources. With size 0 the caller
 * gets a pointer to it, as Windows does. */
int32_t LoadStringW(uint64_t inst, uint32_t id, uint16_t *buf, int32_t size) {
    uint64_t peb = vibeos_nt_rd64(vibeos_nt_teb() + VIBEOS_TEB_PEB);
    uint32_t len = 0, i;
    const uint16_t *s;

    if (!buf || size < 0) {
        set_error(ERROR_INVALID_PARAMETER);
        return 0;
    }
    s = vibeos_ntdll_string((void *)(uintptr_t)(inst ? inst : vibeos_nt_rd64(peb + VIBEOS_PEB_IMAGE_BASE)), id, &len);
    if (size == 0) {
        *(const uint16_t **)(void *)buf = s;
    } else {
        len = len > (uint32_t)size - 1u ? (uint32_t)size - 1u : len;
        for (i = 0; i < len; i++) {
            buf[i] = s[i];
        }
        buf[len] = 0;
    }
    if (!s) {
        set_error(1814u);   /* ERROR_RESOURCE_NAME_NOT_FOUND */
    }
    return (int32_t)len;
}

int32_t LoadStringA(uint64_t inst, uint32_t id, char *buf, int32_t size) {
    const uint16_t *s = 0;
    vibeos_ustring_t from;
    vibeos_astring_t to;
    int32_t len;

    if (!buf || size <= 0) {
        set_error(ERROR_INVALID_PARAMETER);
        return size == 0 ? -1 : 0;
    }
    buf[0] = 0;
    len = LoadStringW(inst, id, (uint16_t *)(void *)&s, 0);
    if (len == 0) {
        return 0;
    }
    len = len > size - 1 ? size - 1 : len;   /* the ANSI code page has one byte for each */
    from.Buffer = (vibeos_wchar_t *)(uintptr_t)s;
    from.Length = from.MaximumLength = (uint16_t)(len * 2);
    to.Buffer = buf;
    to.Length = 0;
    to.MaximumLength = (uint16_t)(size > 0xFFFF ? 0xFFFF : size);
    if (RtlUnicodeStringToAnsiString(&to, &from, 0) != 0) {
        buf[0] = 0;
        return 0;
    }
    return to.Length;
}

char *CharNextExA(uint16_t codepage, const char *p, uint32_t flags) {
    (void)codepage, (void)flags;
    return (char *)(uintptr_t)(*p ? p + 1 : p);
}

/* Latin-1's letters too, without its two signs (U+00D7 and U+00F7). */
BOOL32 IsCharAlphaNumericW(uint16_t c) {
    return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
           (c >= 0xC0u && c <= 0xFFu && c != 0xD7u && c != 0xF7u) || c == 0xAAu || c == 0xB5u || c == 0xBAu;
}

BOOL32 GetCursorPos(void *pt) {
    if (!pt) {
        set_error(ERROR_INVALID_PARAMETER);
        return 0;
    }
    *(upoint_t *)pt = user_cursor();
    return 1;
}

/* As far as the program's own windows are told of the keyboard. */
int16_t GetAsyncKeyState(int32_t vk) { return (user_key_held(vk) & 0x80) ? (int16_t)-0x8000 : 0; }

/* en-US, the one layout there is. */
uint64_t GetKeyboardLayout(uint32_t thread) {
    (void)thread;
    return 0x04090409u;
}

/* What a key makes under the layout, from GetKeyboardState's 256 bytes: how
 * many characters, 0 for a key that makes none. No key of en-US is dead. A
 * program asks with an empty state to know which key a Ctrl or Alt combination
 * was typed with, crossterm for one (WO-114). */
int32_t ToUnicodeEx(uint32_t vk, uint32_t scan, const uint8_t *state, uint16_t *out, int32_t cap,
                    uint32_t flags, uint64_t layout) {
    uint32_t held = 0;
    uint16_t c;

    (void)flags;
    (void)layout;
    if (cap <= 0 || !out || (scan & 0x8000u) != 0u) {   /* going up */
        return 0;
    }
    if (state) {
        held |= (state[0x10] & 0x80u) ? CON_SHIFT : 0u;
        held |= (state[0x11] & 0x80u) ? CON_LEFT_CTRL : 0u;
    }
    c = con_char_of_key((uint16_t)vk, held, state && (state[0x14] & 1u));
    if (c == 0u) {
        return 0;
    }
    out[0] = c;
    if (cap > 1) {
        out[1] = 0;
    }
    return 1;
}

int32_t ToUnicode(uint32_t vk, uint32_t scan, const uint8_t *state, uint16_t *out, int32_t cap, uint32_t flags) {
    return ToUnicodeEx(vk, scan, state, out, cap, flags, 0);
}

/* The key a character is typed with: the shift state in the high byte; -1. */
int16_t VkKeyScanW(uint16_t c) {
    uint32_t held = 0;
    uint16_t vk;

    if (c != 0u && c < 0x20u && c != 8u && c != 9u && c != 0x0Du && c != 0x1Bu) {
        vk = con_key_of_char(c <= 26u ? c + 0x60u : c + 0x40u, &held);
        return (int16_t)(vk | 0x200u | (held ? 0x100u : 0u));
    }
    vk = con_key_of_char(c, &held);
    return vk ? (int16_t)(vk | (held ? 0x100u : 0u)) : (int16_t)-1;
}

/* Between a virtual key, its scan code and its character. */
uint32_t MapVirtualKeyW(uint32_t code, uint32_t type) {
    uint32_t vk;
    uint16_t c;

    switch (type) {
        case 0u: case 4u:
            return con_scan_of_key((uint16_t)code);
        case 1u: case 3u:
            for (vk = 1; vk < 256u; vk++) {
                if (code != 0u && con_scan_of_key((uint16_t)vk) == code) {
                    return vk;
                }
            }
            return 0;
        case 2u:
            c = con_char_of_key((uint16_t)code, 0, 0);
            return c >= 'a' && c <= 'z' ? c - 0x20u : c;
        default:
            return 0;
    }
}

/* A resource's bytes, by number or name, in the program's own image unless another is said. */
const void *uh_resource_of(uint64_t inst, uint32_t type, const void *name, int wide, uint32_t *length) {
    const uint64_t image = inst ? inst : vibeos_nt_rd64(vibeos_nt_rd64(vibeos_nt_teb() + VIBEOS_TEB_PEB) + VIBEOS_PEB_IMAGE_BASE);
    uint16_t up[128];
    uint64_t info[3] = {type, (uint64_t)(uintptr_t)name, 0};
    const void *entry = 0;
    void *data = 0;
    uint32_t size = 0, n = 0;

    *length = 0;
    if ((uintptr_t)name >= 0x10000u) {
        for (; n < 127u; n++) {
            up[n] = up_w(wide ? ((const uint16_t *)name)[n] : (uint8_t)((const char *)name)[n]);
            if (!up[n]) {
                break;
            }
        }
        up[n] = 0;
        info[1] = (uint64_t)(uintptr_t)up;
        if (up[0] == '#') {          /* "#12" is the number 12 */
            info[1] = 0;
            for (n = 1; up[n] >= '0' && up[n] <= '9'; n++) {
                info[1] = (info[1] * 10u + (up[n] - '0')) & 0xFFFFu;
            }
        }
    }
    if (LdrFindResource_U((void *)(uintptr_t)image, info, 3u, &entry) != 0 ||
        LdrAccessResource((void *)(uintptr_t)image, entry, &data, &size) != 0) {
        return 0;
    }
    *length = size;
    return data;
}

const void *uh_resource(uint64_t inst, uint32_t type, const void *name, int wide) {
    uint32_t size;

    return uh_resource_of(inst, type, name, wide, &size);
}

static void say_text(const uint16_t *s) {
    const uint64_t params = vibeos_nt_rd64(vibeos_nt_rd64(vibeos_nt_teb() + VIBEOS_TEB_PEB) + VIBEOS_PEB_PROCESS_PARAMS);
    char out[192];
    vibeos_nt_iosb_t io;
    uint32_t n = 0;

    for (; *s || n; s += *s != 0u) {
        const uint32_t c = *s;

        if (n > sizeof(out) - 3u || !c) {
            if (NtWriteFile(vibeos_nt_rd64(params + VIBEOS_RUPP_STD_ERROR), 0, 0, 0, &io, out, n, 0, 0) != 0 || !c) {
                return;
            }
            n = 0;
        }
        if (c < 0x80u) {
            out[n++] = (char)c;
        } else if (c < 0x800u) {
            out[n++] = (char)(0xC0u | c >> 6);
            out[n++] = (char)(0x80u | (c & 0x3Fu));
        } else {                     /* half of a pair is a mark for what cannot be said */
            const uint32_t v = c >= 0xD800u && c < 0xE000u ? 0xFFFDu : c;

            out[n++] = (char)(0xE0u | v >> 12);
            out[n++] = (char)(0x80u | (v >> 6 & 0x3Fu));
            out[n++] = (char)(0x80u | (v & 0x3Fu));
        }
    }
}

void uh_say(const uint16_t *title, const uint16_t *text) {
    say_text(title);
    say_text(u": ");
    say_text(text);
    say_text(u"\n");
}

/* ---- what window.c stands on ------------------------------------------------------------- */

static vibeos_rtl_critical_section_t g_lock;

static void *heap(void) {
    return (void *)(uintptr_t)vibeos_nt_rd64(vibeos_nt_rd64(vibeos_nt_teb() + VIBEOS_TEB_PEB) + VIBEOS_PEB_PROCESS_HEAP);
}

void *uh_alloc(size_t n) { return RtlAllocateHeap(heap(), 8u /* HEAP_ZERO_MEMORY */, n); }

void uh_free(void *p) {
    if (p) {
        (void)RtlFreeHeap(heap(), 0, p);
    }
}

void uh_lock(void) { (void)RtlEnterCriticalSection(&g_lock); }
void uh_unlock(void) { (void)RtlLeaveCriticalSection(&g_lock); }
uint32_t uh_pid(void) { return (uint32_t)vibeos_nt_rd64(vibeos_nt_teb() + 0x40u); }   /* ClientId */
uint32_t uh_tid(void) { return (uint32_t)vibeos_nt_rd64(vibeos_nt_teb() + 0x48u); }

uint32_t uh_now(void) {
    int64_t c = 0, f = 0;

    (void)NtQueryPerformanceCounter(&c, &f);
    return f > 0 ? (uint32_t)(c / f * 1000 + c % f * 1000 / f) : 0u;
}

uint64_t uh_event(void) {
    uint64_t ev = 0;

    return NtCreateEvent(&ev, 0x1F0003u, 0, 1u /* SynchronizationEvent */, 0) == 0 ? ev : 0u;
}

void uh_event_close(uint64_t ev) { (void)NtClose(ev); }
void uh_wake(uint64_t ev) { (void)NtSetEvent(ev, 0); }

void uh_wait(uint64_t ev, uint32_t ms) {
    int64_t t = -(int64_t)ms * 10000;

    (void)NtWaitForSingleObject(ev, 0, ms == 0xFFFFFFFFu ? 0 : &t);
}

uint32_t uh_wait_any(const uint64_t *h, uint32_t n, uint64_t ev, uint32_t ms) {
    int64_t t = -(int64_t)ms * 10000;
    uint64_t all[64];
    uint32_t r;

    if (n > 63u) {
        set_error(ERROR_INVALID_PARAMETER);
        return WAIT_FAILED_;
    }
    for (uint32_t i = 0; i < n; i++) {
        all[i] = h[i];
    }
    all[n] = ev;
    r = (uint32_t)NtWaitForMultipleObjects(n + 1u, all, 1u /* WaitAny */, 0, ms == 0xFFFFFFFFu ? 0 : &t);
    if (r > WAIT_TIMEOUT_) {
        set_error(6u);               /* ERROR_INVALID_HANDLE */
        return WAIT_FAILED_;
    }
    return r;
}

void uh_error(uint32_t e) { set_error(e); }

typedef struct { void (*run)(void *); void *arg; } thread_t;

static void __attribute__((ms_abi)) begun(void *arg) {
    const thread_t t = *(thread_t *)arg;

    uh_free(arg);
    t.run(t.arg);
    RtlExitUserThread(0);
}

int uh_thread(void (*run)(void *), void *arg) {
    thread_t *t = uh_alloc(sizeof(*t));
    uint64_t h = 0;

    if (!t) {
        return 0;
    }
    t->run = run;
    t->arg = arg;
    if (RtlCreateUserThread(VIBEOS_NT_CURRENT_PROCESS, 0, 0, 0, 0, 0, (void *)(uintptr_t)begun, t, &h, 0) != VIBEOS_STATUS_SUCCESS) {
        uh_free(t);
        return 0;
    }
    (void)NtClose(h);
    return 1;
}

uint32_t uh_read(uint64_t h, void *b, uint32_t n) {
    vibeos_nt_iosb_t io = {0};

    return NtReadFile(h, 0, 0, 0, &io, b, n, 0, 0) == VIBEOS_STATUS_SUCCESS ? (uint32_t)io.information : 0u;
}

uint32_t uh_write(uint64_t h, const void *b, uint32_t n) {
    vibeos_nt_iosb_t io = {0};

    return NtWriteFile(h, 0, 0, 0, &io, b, n, 0, 0) == VIBEOS_STATUS_SUCCESS ? (uint32_t)io.information : 0u;
}

void uh_close(uint64_t h) { (void)NtClose(h); }

void *uh_file(const void *name, int wide, uint32_t *size) {
    struct { uint64_t allocated, size; uint32_t links; uint8_t deleting, directory, rest[2]; } about = {0};
    vibeos_nt_iosb_t io = {0};
    vibeos_ustring_t path = {0};
    struct { uint32_t len; uint64_t root; vibeos_ustring_t *name; uint32_t attributes; void *sd, *qos; } oa = {0};
    uint16_t given[260];
    uint8_t *b = 0;
    uint64_t h = 0;
    uint32_t n = 0, st;

    for (*size = 0; n < 259u && (wide ? ((const uint16_t *)name)[n] : (uint8_t)((const char *)name)[n]); n++) {
        given[n] = wide ? ((const uint16_t *)name)[n] : widen_char(((const char *)name)[n]);
    }
    given[n] = 0;
    if (!RtlDosPathNameToNtPathName_U(given, &path, 0, 0)) {
        set_error(3u);               /* ERROR_PATH_NOT_FOUND */
        return 0;
    }
    oa.len = sizeof(oa);
    oa.name = &path;
    oa.attributes = 0x40u;           /* OBJ_CASE_INSENSITIVE */
    st = (uint32_t)NtOpenFile(&h, 0x00100001u /* SYNCHRONIZE | FILE_READ_DATA */, &oa, &io, 1u,
                              0x60u /* FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE */);
    RtlFreeUnicodeString(&path);
    if (st != VIBEOS_STATUS_SUCCESS) {
        set_error(RtlNtStatusToDosError(st));
        return 0;
    }
    if (NtQueryInformationFile(h, &io, &about, sizeof(about), 5u /* FileStandardInformation */) == VIBEOS_STATUS_SUCCESS &&
        about.size > 0u && about.size <= 64u << 20) {
        b = uh_alloc((size_t)about.size);
        while (b && *size < about.size && (n = uh_read(h, b + *size, (uint32_t)about.size - *size)) != 0u) {
            *size += n;
        }
    }
    (void)NtClose(h);
    if (!b) {
        set_error(13u);              /* ERROR_INVALID_DATA */
    }
    return b;
}

uint64_t uh_global(size_t n) { return (uint64_t)(uintptr_t)uh_alloc(n); }
size_t uh_global_size(uint64_t h) {
    const size_t n = RtlSizeHeap(heap(), 0, (void *)(uintptr_t)h);

    return n == (size_t)-1 ? 0u : n;
}
void uh_global_free(uint64_t h) { uh_free((void *)(uintptr_t)h); }

/* ---- the compositor's socket --------------------------------------------------------------- */

static uint64_t g_display;

static uint32_t environment(const uint16_t *name, uint16_t *to, uint32_t cap) {
    vibeos_ustring_t n, v = {.MaximumLength = (uint16_t)(cap * 2u), .Buffer = to};

    RtlInitUnicodeString(&n, name);
    return RtlQueryEnvironmentVariable_U(0, &n, &v) == VIBEOS_STATUS_SUCCESS ? v.Length / 2u : 0u;
}

static void __attribute__((ms_abi)) listen_to(void *arg) {
    static struct { vibeos_display_heard_t with; uint8_t b[16384]; } in;

    (void)arg;
    for (;;) {
        vibeos_nt_iosb_t io = {0};
        NTSTATUS_T st = NtFsControlFile(g_display, 0, 0, 0, &io, VIBEOS_FSCTL_DISPLAY_HEAR, 0, 0, &in, sizeof(in));
        uint32_t n = st == VIBEOS_STATUS_SUCCESS ? (uint32_t)io.information : 0u;

        us_input(in.b, n, in.with.h, n ? in.with.n : 0u);
        if (n == 0u) {
            RtlExitUserThread(0);
        }
    }
}

/* $XDG_RUNTIME_DIR/$WAYLAND_DISPLAY, or the latter alone when it is a whole path. */
int uh_screen_open(void) {
    static const uint16_t dev[] = u"\\??\\GianoDisplay";
    uint16_t path[400];
    uint32_t n = 0, k;
    vibeos_ustring_t name;
    struct { uint32_t len; uint64_t root; vibeos_ustring_t *name; uint32_t attributes; void *sd, *qos; } oa = {0};
    vibeos_nt_iosb_t io = {0};
    uint64_t thread = 0;

    for (; dev[n]; n++) {
        path[n] = dev[n];
    }
    k = environment(u"WAYLAND_DISPLAY", path + n, 190);
    if (!k) {
        return 0;
    }
    if (path[n] != '/') {
        k = environment(u"XDG_RUNTIME_DIR", path + n, 190);
        if (!k || path[n] != '/') {
            return 0;
        }
        n += k;
        path[n++] = '/';
        k = environment(u"WAYLAND_DISPLAY", path + n, 190);
    }
    n += k;
    path[n] = 0;
    for (k = 0; k < n; k++) {
        path[k] = path[k] == '/' ? '\\' : path[k];
    }
    RtlInitUnicodeString(&name, path);
    oa.len = sizeof(oa);
    oa.name = &name;
    if (NtOpenFile(&g_display, 0x00100001u /* SYNCHRONIZE | FILE_READ_DATA */, &oa, &io, 7u,
                   0x20u /* FILE_SYNCHRONOUS_IO_NONALERT */) != VIBEOS_STATUS_SUCCESS) {
        return 0;
    }
    if (RtlCreateUserThread(VIBEOS_NT_CURRENT_PROCESS, 0, 0, 0, 0, 0, (void *)(uintptr_t)listen_to, 0, &thread, 0) !=
        VIBEOS_STATUS_SUCCESS) {
        (void)NtClose(g_display);
        return 0;
    }
    (void)NtClose(thread);
    return 1;
}

int uh_screen_send(uint64_t shared, const void *msg, uint32_t n) {
    struct { uint64_t shared; uint8_t b[1024]; } out;
    const uint8_t *from = msg;

    while (n) {
        vibeos_nt_iosb_t io = {0};

        if (n > sizeof(out.b)) {
            return 0;
        }
        out.shared = shared;
        for (uint32_t i = 0; i < n; i++) {
            out.b[i] = from[i];
        }
        if (NtFsControlFile(g_display, 0, 0, 0, &io, VIBEOS_FSCTL_DISPLAY_SEND, &out, n + 8u, 0, 0) != VIBEOS_STATUS_SUCCESS ||
            io.information == 0u || io.information > n) {
            return 0;
        }
        from += io.information;
        n -= (uint32_t)io.information;
        shared = 0;
    }
    return 1;
}

uint64_t uh_screen_ask(const void *msg, uint32_t n) {
    vibeos_nt_iosb_t io = {0};
    uint64_t h = 0;

    return NtFsControlFile(g_display, 0, 0, 0, &io, VIBEOS_FSCTL_DISPLAY_ASK, (void *)(uintptr_t)msg, n, &h, sizeof(h)) ==
                   VIBEOS_STATUS_SUCCESS ? h : 0u;
}

uint64_t uh_shared(size_t n, void **at) {
    int64_t size = (int64_t)n;
    uint64_t h = 0, base = 0, view = 0;

    if (NtCreateSection(&h, 0xF0007u, 0, &size, VIBEOS_NT_PAGE_READWRITE, 0x08000000u /* SEC_COMMIT */, 0) !=
        VIBEOS_STATUS_SUCCESS) {
        return 0;
    }
    if (NtMapViewOfSection(h, VIBEOS_NT_CURRENT_PROCESS, &base, 0, 0, 0, &view, 2u /* ViewUnmap */, 0,
                           VIBEOS_NT_PAGE_READWRITE) != VIBEOS_STATUS_SUCCESS) {
        (void)NtClose(h);
        return 0;
    }
    *at = (void *)(uintptr_t)base;
    return h;
}

void uh_shared_free(uint64_t shared, void *at) {
    (void)NtUnmapViewOfSection(VIBEOS_NT_CURRENT_PROCESS, (uint64_t)(uintptr_t)at);
    (void)NtClose(shared);
}

int vibeos_user32_main(uint64_t instance, uint32_t reason, void *reserved) {
    (void)instance;
    (void)reserved;
    if (reason == 1u) {
        return RtlInitializeCriticalSection(&g_lock) == 0 && user_start() && controls_start();
    }
    if (reason == 3u) {
        user_thread_gone();
    }
    return 1;
}
