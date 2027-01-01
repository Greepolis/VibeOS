/* SPDX-License-Identifier: GPL-3.0-or-later */
/* See vibeos/vt.h. No state outside the structures the callers own, and no
 * hardware: the display and the keyboard driver each hold one. */

#include "vibeos/ucs.h"
#include "vibeos/vt.h"

/* ---- output -------------------------------------------------------------------- */

/* VT_STRING is an OSC, DCS, APC or PM: a string that ends at BEL or at
 * ESC \, of which nothing is used. Before S7 an OSC was text after its first
 * byte, and the window title FinalCommander sets was printed on the screen.
 * VT_SKIP1 is a character-set designation, ESC ( B and its kin, which is one
 * byte more. */
enum { VT_TEXT, VT_ESC, VT_CSI, VT_STRING, VT_STRING_ESC, VT_SKIP1, VT_UTF8 };

static void csi_start(vibeos_vt_t *vt) {
    uint32_t i;

    vt->state = VT_CSI;
    vt->count = 0;
    vt->priv = 0;
    vt->inter = 0;
    for (i = 0; i < VIBEOS_VT_PARAMS; i++) {
        vt->param[i] = 0;
    }
}

/* A byte that starts something, in text: the escape, or a UTF-8 lead. */
static vibeos_vt_op_t text_byte(vibeos_vt_t *vt, unsigned char u, uint32_t *n) {
    if (u == 0x1bu) {
        vt->state = VT_ESC;
        return VIBEOS_VT_NONE;
    }
    if (u < 0x80u) {
        *n = u;
        return VIBEOS_VT_PRINT;
    }
    /* C0 and C1 would be overlong for two bytes; F5 and above past U+10FFFF. */
    if (u >= 0xC2u && u <= 0xDFu) {
        vt->cp = u & 0x1Fu;
        vt->utf_need = vt->utf_len = 1;
    } else if (u >= 0xE0u && u <= 0xEFu) {
        vt->cp = u & 0x0Fu;
        vt->utf_need = vt->utf_len = 2;
    } else if (u >= 0xF0u && u <= 0xF4u) {
        vt->cp = u & 0x07u;
        vt->utf_need = vt->utf_len = 3;
    } else {
        *n = VIBEOS_VT_REPLACEMENT;   /* a stray continuation or an invalid lead */
        return VIBEOS_VT_PRINT;
    }
    vt->state = VT_UTF8;
    return VIBEOS_VT_NONE;
}

static vibeos_vt_op_t utf8_byte(vibeos_vt_t *vt, unsigned char u, uint32_t *n) {
    if ((u & 0xC0u) != 0x80u) {
        /* Cut short, and nobody asked vibeos_vt_cut_short, which keeps the
         * byte that did it: here only an escape is kept. */
        vt->state = u == 0x1bu ? VT_ESC : VT_TEXT;
        *n = VIBEOS_VT_REPLACEMENT;
        return VIBEOS_VT_PRINT;
    }
    vt->cp = (vt->cp << 6) | (u & 0x3Fu);
    if (--vt->utf_need != 0u) {
        return VIBEOS_VT_NONE;
    }
    vt->state = VT_TEXT;
    /* Overlong forms and surrogates are not characters. */
    if ((vt->utf_len == 2u && vt->cp < 0x800u) || (vt->utf_len == 3u && (vt->cp < 0x10000u || vt->cp > 0x10FFFFu)) ||
        (vt->cp >= 0xD800u && vt->cp <= 0xDFFFu)) {
        *n = VIBEOS_VT_REPLACEMENT;
    } else {
        *n = vt->cp;
    }
    return VIBEOS_VT_PRINT;
}

static vibeos_vt_op_t esc_byte(vibeos_vt_t *vt, unsigned char u) {
    vt->state = VT_TEXT;
    switch (u) {
        case '[': csi_start(vt); return VIBEOS_VT_NONE;
        case ']':
        case 'P':
        case '_':
        case '^':
            vt->state = VT_STRING;
            return VIBEOS_VT_NONE;
        case '(':
        case ')':
        case '*':
        case '+':
        case '-':
        case '.':
        case '/':
            vt->state = VT_SKIP1;
            return VIBEOS_VT_NONE;
        case 0x1bu: vt->state = VT_ESC; return VIBEOS_VT_NONE;
        case '7': return VIBEOS_VT_SAVE;
        case '8': return VIBEOS_VT_RESTORE;
        case 'D': return VIBEOS_VT_INDEX;
        case 'E': return VIBEOS_VT_NEXT_LINE;
        case 'M': return VIBEOS_VT_REVERSE_INDEX;
        case 'c': return VIBEOS_VT_RESET;
        default: return VIBEOS_VT_NONE;   /* a two-byte sequence nothing here uses */
    }
}

/* Whether parameter `want` is among those of a private mode: ?1049;1006h sets
 * two at once. */
static int has_param(const vibeos_vt_t *vt, uint32_t want) {
    uint32_t i;

    for (i = 0; i <= vt->count && i < VIBEOS_VT_PARAMS; i++) {
        if (vt->param[i] == want) {
            return 1;
        }
    }
    return 0;
}

static vibeos_vt_op_t csi_final(vibeos_vt_t *vt, unsigned char u, uint32_t *n, uint32_t *m) {
    uint32_t a = vt->param[0], b = vt->param[1], one = a ? a : 1u;

    vt->state = VT_TEXT;
    if (vt->inter) {
        return VIBEOS_VT_NONE;   /* the cursor's shape, and the like */
    }
    if (vt->priv == '?') {
        if (u == 'h' || u == 'l') {
            const int cursor = has_param(vt, 25u);

            /* Both in one sequence is one operation that says both (#296). */
            if (has_param(vt, 1049u) || has_param(vt, 1047u) || has_param(vt, 47u)) {
                *n = !cursor ? 0u : u == 'h' ? (uint32_t)VIBEOS_VT_CURSOR_SHOW : (uint32_t)VIBEOS_VT_CURSOR_HIDE;
                return u == 'h' ? VIBEOS_VT_ALT_ON : VIBEOS_VT_ALT_OFF;
            }
            if (cursor) {
                return u == 'h' ? VIBEOS_VT_CURSOR_SHOW : VIBEOS_VT_CURSOR_HIDE;
            }
        }
        return VIBEOS_VT_NONE;   /* other modes, and queries such as ?u */
    }
    if (vt->priv) {
        return VIBEOS_VT_NONE;   /* `>`, `<`, `=`: keyboard modes and queries */
    }
    switch (u) {
        case 'A': *n = one; return VIBEOS_VT_UP;
        case 'B': *n = one; return VIBEOS_VT_DOWN;
        case 'C': *n = one; return VIBEOS_VT_RIGHT;
        case 'D': *n = one; return VIBEOS_VT_LEFT;
        case 'H':
        case 'f':
            *n = a ? a - 1u : 0u;
            *m = b ? b - 1u : 0u;
            return VIBEOS_VT_GOTO;
        case 'G':
        case '`':
            *n = a ? a - 1u : 0u;
            return VIBEOS_VT_COLUMN;
        case 'd':
            *n = a ? a - 1u : 0u;
            return VIBEOS_VT_ROW;
        case 'J':
            return a == 0u   ? VIBEOS_VT_ERASE_BELOW
                   : a == 1u ? VIBEOS_VT_ERASE_ABOVE
                   : a <= 3u ? VIBEOS_VT_ERASE_ALL
                             : VIBEOS_VT_NONE;
        case 'K':
            return a == 0u   ? VIBEOS_VT_ERASE_LINE
                   : a == 1u ? VIBEOS_VT_ERASE_LINE_LEFT
                   : a == 2u ? VIBEOS_VT_ERASE_LINE_ALL
                             : VIBEOS_VT_NONE;
        case 'X': *n = one; return VIBEOS_VT_ERASE_CHARS;
        case '@': *n = one; return VIBEOS_VT_INSERT_CHARS;
        case 'P': *n = one; return VIBEOS_VT_DELETE_CHARS;
        case 'L': *n = one; return VIBEOS_VT_INSERT_LINES;
        case 'M': *n = one; return VIBEOS_VT_DELETE_LINES;
        case 'S': *n = one; return VIBEOS_VT_SCROLL_UP;
        case 'T': *n = one; return VIBEOS_VT_SCROLL_DOWN;
        case 'r':
            *n = a;
            *m = b;
            return VIBEOS_VT_REGION;
        case 's': return VIBEOS_VT_SAVE;
        case 'u': return VIBEOS_VT_RESTORE;
        case 'm': return VIBEOS_VT_SGR;
        default: return VIBEOS_VT_NONE;   /* queries, window operations, ... */
    }
}

int vibeos_vt_cut_short(vibeos_vt_t *vt, char c) {
    if (vt->state != VT_UTF8 || ((unsigned char)c & 0xC0u) == 0x80u) {
        return 0;
    }
    vt->state = VT_TEXT;
    return 1;
}

vibeos_vt_op_t vibeos_vt_feed(vibeos_vt_t *vt, char c, uint32_t *n, uint32_t *m) {
    unsigned char u = (unsigned char)c;

    *n = *m = 0;
    switch (vt->state) {
        case VT_TEXT: return text_byte(vt, u, n);
        case VT_UTF8: return utf8_byte(vt, u, n);
        case VT_ESC: return esc_byte(vt, u);
        case VT_SKIP1:
            vt->state = VT_TEXT;
            return VIBEOS_VT_NONE;
        case VT_STRING:
            if (u == 0x07u) {
                vt->state = VT_TEXT;
            } else if (u == 0x1bu) {
                vt->state = VT_STRING_ESC;
            }
            return VIBEOS_VT_NONE;
        case VT_STRING_ESC:
            /* ESC \ ends it. Any other escape abandons the string and starts
             * what it starts, as xterm has it. */
            if (u == '\\') {
                vt->state = VT_TEXT;
                return VIBEOS_VT_NONE;
            }
            return esc_byte(vt, u);
        default:
            break;
    }
    /* VT_CSI */
    if (u >= '0' && u <= '9') {
        if (vt->count < VIBEOS_VT_PARAMS) {
            uint32_t v = vt->param[vt->count] * 10u + (u - '0');

            /* Saturated: a screen is not 65535 wide, and a number that wrapped
             * would move the cursor somewhere plausible. */
            vt->param[vt->count] = v > 0xFFFFu ? 0xFFFFu : (uint16_t)v;
        }
        return VIBEOS_VT_NONE;
    }
    if (u == ';' || u == ':') {
        /* A colon separates the parts of one parameter (38:2:r:g:b). Read as
         * a semicolon it lands the same numbers in the same order; the form
         * with an empty colour-space slot (38:2::r:g:b) is read one place off
         * and draws the wrong colour, which is written down rather than
         * handled - crossterm, ncurses and the C libraries write semicolons. */
        if (vt->count < VIBEOS_VT_PARAMS) {
            vt->count++;
        }
        return VIBEOS_VT_NONE;
    }
    if (u >= 0x3Cu && u <= 0x3Fu) {
        if (vt->count == 0u && vt->param[0] == 0u && !vt->priv) {
            vt->priv = u;
        }
        return VIBEOS_VT_NONE;
    }
    if (u >= 0x20u && u <= 0x2Fu) {
        vt->inter = 1;
        return VIBEOS_VT_NONE;
    }
    if (u < 0x40u || u > 0x7eu) {
        if (u == 0x18u || u == 0x1au || u == 0x1bu) {
            vt->state = u == 0x1bu ? VT_ESC : VT_TEXT;    /* abandoned */
        }
        return VIBEOS_VT_NONE;
    }
    if (vt->count >= VIBEOS_VT_PARAMS) {
        vt->count = VIBEOS_VT_PARAMS - 1u;   /* what was read is what is used */
    }
    return csi_final(vt, u, n, m);
}

/* ---- input --------------------------------------------------------------------- */

static const char g_plain[0x3A] = {
    0,   27,  '1', '2', '3', '4', '5', '6', '7', '8', '9', '0', '-', '=', '\b','\t',
    'q', 'w', 'e', 'r', 't', 'y', 'u', 'i', 'o', 'p', '[', ']', '\n', 0,  'a', 's',
    'd', 'f', 'g', 'h', 'j', 'k', 'l', ';', '\'','`', 0,   '\\','z', 'x', 'c', 'v',
    'b', 'n', 'm', ',', '.', '/', 0,   '*', 0,   ' '
};

static const char g_shifted[0x3A] = {
    0,   27,  '!', '@', '#', '$', '%', '^', '&', '*', '(', ')', '_', '+', '\b','\t',
    'Q', 'W', 'E', 'R', 'T', 'Y', 'U', 'I', 'O', 'P', '{', '}', '\n', 0,  'A', 'S',
    'D', 'F', 'G', 'H', 'J', 'K', 'L', ':', '"', '~', 0,   '|', 'Z', 'X', 'C', 'V',
    'B', 'N', 'M', '<', '>', '?', 0,   '*', 0,   ' '
};

#define SC_LCTRL 0x1Du
#define SC_LSHIFT 0x2Au
#define SC_RSHIFT 0x36u
#define SC_ALT 0x38u
#define SC_CAPS 0x3Au
#define SC_NUM    0x45u

int vibeos_kbd_ctrl(const vibeos_kbd_t *k) {
    return k->ctrl_l || k->ctrl_r;
}

/* The Italian layout's symbol keys, as Linux's "it" keymap has them: plain,
 * Shift, AltGr, AltGr and Shift. UTF-8. A key not here is a letter or a key
 * both layouts share, and is the common path's. */
/* The strings in the table itself, not pointers to them: a table of pointers
 * is relocated data, which the subsystem check rightly counts as state. Four
 * bytes of UTF-8 and the end are enough for every key. */
typedef struct {
    uint8_t code;
    char k[4][5];
} it_key_t;

static const it_key_t g_it[] = {
    { 0x29u, { "\\", "|", "\xc2\xac", "\xc2\xa6" } },
    { 0x02u, { "1", "!", "\xc2\xb9", "\xc2\xa1" } },
    { 0x03u, { "2", "\"", "\xc2\xb2", "" } },
    { 0x04u, { "3", "\xc2\xa3", "\xc2\xb3", "" } },
    { 0x05u, { "4", "$", "\xc2\xbc", "" } },
    { 0x06u, { "5", "%", "\xc2\xbd", "" } },
    { 0x07u, { "6", "&", "\xc2\xac", "" } },
    { 0x08u, { "7", "/", "{", "" } },
    { 0x09u, { "8", "(", "[", "" } },
    { 0x0Au, { "9", ")", "]", "" } },
    { 0x0Bu, { "0", "=", "}", "" } },
    { 0x0Cu, { "'", "?", "`", "" } },
    { 0x0Du, { "\xc3\xac", "^", "~", "" } },
    { 0x12u, { "e", "E", "\xe2\x82\xac", "" } },
    { 0x1Au, { "\xc3\xa8", "\xc3\xa9", "[", "{" } },
    { 0x1Bu, { "+", "*", "]", "}" } },
    { 0x27u, { "\xc3\xb2", "\xc3\xa7", "@", "" } },
    { 0x28u, { "\xc3\xa0", "\xc2\xb0", "#", "" } },
    { 0x2Bu, { "\xc3\xb9", "\xc2\xa7", "`", "" } },
    { 0x33u, { ",", ";", "", "" } },
    { 0x34u, { ".", ":", "", "" } },
    { 0x35u, { "-", "_", "", "" } },
    { 0x56u, { "<", ">", "\xc2\xab", "\xc2\xbb" } },
};

const char *vibeos_kbd_layout_name(uint32_t layout) {
    return layout == VIBEOS_KBD_US ? "us" : layout == VIBEOS_KBD_IT ? "it" : 0;
}

int vibeos_kbd_layout_of(const char *name, uint32_t n) {
    const char *is;
    uint32_t l, i;

    for (l = 0; (is = vibeos_kbd_layout_name(l)) != 0; l++) {
        for (i = 0; i < n && is[i] && is[i] == name[i]; i++) {
        }
        if (i == n && !is[i]) {
            return (int)l;
        }
    }
    return -1;
}

static const char *it_key(const vibeos_kbd_t *k, uint8_t code) {
    uint32_t i;
    int shifted = k->shift_l || k->shift_r;

    for (i = 0; i < sizeof(g_it) / sizeof(g_it[0]); i++) {
        if (g_it[i].code == code) {
            /* E without AltGr is a letter: Caps Lock and the rest are the
             * common path's. */
            if (code == 0x12u && !k->altgr) {
                return 0;
            }
            return g_it[i].k[(k->altgr ? 2 : 0) + (shifted ? 1 : 0)];
        }
    }
    return 0;
}

/* xterm's numbering: 1, plus 1 for Shift, 2 for Alt, 4 for Control. */
static uint32_t modifier(const vibeos_kbd_t *k) {
    return 1u + ((k->shift_l || k->shift_r) ? 1u : 0u) + (k->alt ? 2u : 0u) +
           (vibeos_kbd_ctrl(k) ? 4u : 0u);
}

static uint32_t arrow(const vibeos_kbd_t *k, char last, char *out) {
    uint32_t mod = modifier(k), n = 0;

    out[n++] = 27;
    out[n++] = '[';
    if (mod > 1u) {
        out[n++] = '1';
        out[n++] = ';';
        out[n++] = (char)('0' + mod);
    }
    out[n++] = last;
    return n;
}

static uint32_t tilde(const vibeos_kbd_t *k, char code, char *out) {
    uint32_t mod = modifier(k), n = 0;

    out[n++] = 27;
    out[n++] = '[';
    out[n++] = code;
    if (mod > 1u) {
        out[n++] = ';';
        out[n++] = (char)('0' + mod);
    }
    out[n++] = '~';
    return n;
}

uint32_t vibeos_kbd_key(vibeos_kbd_t *k, uint8_t sc, char out[VIBEOS_KBD_MAX]) {
    int extended, release;
    uint8_t code;
    char c;
    uint32_t n = 0;

    if (k->skip > 0u) {
        k->skip--;
        return 0;
    }
    if (sc == 0xE1u) {
        k->skip = 5u;   /* Pause: no release, and its bytes look like Ctrl and NumLock */
        k->e0 = 0;
        return 0;
    }
    if (sc == 0xE0u) {
        k->e0 = 1;
        return 0;
    }
    extended = k->e0;
    k->e0 = 0;
    release = (sc & 0x80u) != 0u;
    code = sc & 0x7Fu;

    /* Print Screen and a few others wrap themselves in a false Shift, E0 2A. It
     * is not the Shift key, and believing it leaves Shift held. */
    if (extended && (code == SC_LSHIFT || code == SC_RSHIFT)) {
        return 0;
    }
    if (code == SC_LCTRL) {
        if (extended) {
            k->ctrl_r = !release;
        } else {
            k->ctrl_l = !release;
        }
        return 0;
    }
    if (code == SC_LSHIFT) {
        k->shift_l = !release;
        return 0;
    }
    if (code == SC_RSHIFT) {
        k->shift_r = !release;
        return 0;
    }
    if (code == SC_ALT) {
        /* The right one is AltGr: the third character on an Italian key. */
        if (!extended) {
            k->alt = !release;
        } else {
            k->altgr = !release;
        }
        return 0;
    }
    if (release) {
        return 0;
    }
    if (code == SC_CAPS) {
        k->caps = !k->caps;
        return 0;
    }
    if (!extended && code == SC_NUM) {
        k->num = !k->num;
        return 0;
    }
    if (!extended && code >= 0x47u && code <= 0x53u) {
        const char pad = "789-456+1230."[code - 0x47u];

        /* NumLock is the keypad's alone: the arrows beside it come behind E0. */
        if (k->num || pad == '-' || pad == '+') {
            if (k->alt) {
                out[n++] = 27;
            }
            out[n++] = pad;
            return n;
        }
    }
    /* The navigation keys, and the keypad's with NumLock off: same codes. */
    switch (code) {
        case 0x48u: return arrow(k, 'A', out);
        case 0x50u: return arrow(k, 'B', out);
        case 0x4Du: return arrow(k, 'C', out);
        case 0x4Bu: return arrow(k, 'D', out);
        case 0x47u: return arrow(k, 'H', out);
        case 0x4Fu: return arrow(k, 'F', out);
        case 0x52u: return tilde(k, '2', out);
        case 0x53u: return tilde(k, '3', out);
        case 0x49u: return tilde(k, '5', out);
        case 0x51u: return tilde(k, '6', out);
        default: break;
    }
    if (extended) {
        if (code == 0x1Cu) {
            out[0] = '\n';      /* keypad Enter */
            return 1;
        }
        if (code == 0x35u) {
            out[0] = '/';       /* keypad slash */
            return 1;
        }
        return 0;
    }
    /* F1 to F12, as xterm sends them. Before S7 they sent nothing at all, and
     * FinalCommander is driven by them. */
    if ((code >= 0x3Bu && code <= 0x44u) || code == 0x57u || code == 0x58u) {
        static const char fkey[12][3] = { "OP", "OQ", "OR", "OS", "15", "17", "18", "19", "20", "21", "23", "24" };
        uint32_t f = code <= 0x44u ? code - 0x3Bu : code - 0x57u + 10u;
        const char *s = fkey[f];

        uint32_t mod = modifier(k);

        out[n++] = 27;
        if (s[0] == 'O') {      /* F1 to F4: SS3, no modifier form here */
            out[n++] = 'O';
            out[n++] = s[1];
            return n;
        }
        out[n++] = '[';
        out[n++] = s[0];
        out[n++] = s[1];
        if (mod > 1u) {
            out[n++] = ';';
            out[n++] = (char)('0' + mod);
        }
        out[n++] = '~';
        return n;
    }
    /* The Italian layout's symbol keys. Letters, digits' positions, space,
     * Enter and Control stay with the common path below, which already knows
     * Caps Lock and control characters. */
    if (k->layout == VIBEOS_KBD_IT && !vibeos_kbd_ctrl(k)) {
        const char *s = it_key(k, code);

        if (s) {
            if (k->alt && *s) {
                out[n++] = 27;
            }
            while (*s && n < VIBEOS_KBD_MAX) {
                out[n++] = *s++;
            }
            return n;   /* "" is a key with nothing in this state */
        }
    }
    if (code >= 0x3Au) {
        return 0;
    }
    {
        int shifted = k->shift_l || k->shift_r;
        char base = g_plain[code];

        /* Caps Lock is for letters: it does not turn 1 into !. */
        if (k->caps && base >= 'a' && base <= 'z') {
            shifted = !shifted;
        }
        c = shifted ? g_shifted[code] : base;
    }
    if (c == 0) {
        return 0;
    }
    /* Control and a letter is a control character, whichever case. */
    if (vibeos_kbd_ctrl(k)) {
        char low = g_plain[code];

        if (low >= 'a' && low <= 'z') {
            c = (char)(low - 'a' + 1);
        } else if (low == '\\') {
            c = 28;
        }
    }
    /* Alt is an ESC in front of the key, as a terminal sends it. */
    if (k->alt) {
        out[n++] = 27;
    }
    out[n++] = c;
    return n;
}

/* ---- the cursor, for a terminal drawn elsewhere (WO-114) ------------------ */

static void cur_move(vibeos_vt_cursor_t *cur, uint32_t row, uint32_t col, uint32_t rows, uint32_t cols) {
    cur->row = row < rows ? row : rows - 1u;
    cur->col = col < cols ? col : cols - 1u;
    cur->wrap = 0;
}

/* The region as rows from zero, its last one included. */
static uint32_t cur_bottom(const vibeos_vt_cursor_t *cur, uint32_t rows) {
    return cur->bottom != 0u && cur->bottom <= rows ? cur->bottom - 1u : rows - 1u;
}

static uint32_t cur_top(const vibeos_vt_cursor_t *cur) {
    return cur->top != 0u ? cur->top - 1u : 0u;
}

/* Down one; at the region's last row it is the region that moves. */
static void cur_down(vibeos_vt_cursor_t *cur, uint32_t rows) {
    if (cur->row != cur_bottom(cur, rows) && cur->row + 1u < rows) {
        cur->row++;
    }
}

static void cur_print(vibeos_vt_cursor_t *cur, uint32_t cp, uint32_t rows, uint32_t cols) {
    uint32_t w;

    switch (cp) {
        case '\r': cur->col = 0; cur->wrap = 0; return;
        case '\n': case 0x0Bu: case 0x0Cu: cur_down(cur, rows); cur->wrap = 0; return;
        case '\b': cur->col -= cur->col ? 1u : 0u; cur->wrap = 0; return;
        case '\t': cur_move(cur, cur->row, (cur->col | 7u) + 1u, rows, cols); return;
        default: break;
    }
    w = vibeos_ucs_width(cp);
    if (cp < 0x20u || cp == 0x7Fu || w == 0u) {
        return;   /* draws no cell of its own */
    }
    if (cur->wrap || cur->col + w > cols) {
        cur->col = 0;
        cur->wrap = 0;
        cur_down(cur, rows);
    }
    cur->col += w;
    if (cur->col >= cols) {
        cur->col = cols - 1u;
        cur->wrap = 1;
    }
}

void vibeos_vt_cursor_feed(vibeos_vt_cursor_t *cur, char c, uint32_t rows, uint32_t cols) {
    uint32_t n = 0, m = 0, top, bottom;
    const int cut = vibeos_vt_cut_short(&cur->vt, c);
    vibeos_vt_op_t op = vibeos_vt_feed(&cur->vt, c, &n, &m);

    if (rows == 0u || cols == 0u) {
        return;   /* a terminal nobody gave a size */
    }
    if (cur->row >= rows || cur->col >= cols) {
        cur_move(cur, cur->row, cur->col, rows, cols);   /* it shrank */
    }
    if (cut) {
        cur_print(cur, VIBEOS_VT_REPLACEMENT, rows, cols);
    }
    top = cur_top(cur);
    bottom = cur_bottom(cur, rows);
    switch (op) {
        case VIBEOS_VT_PRINT: cur_print(cur, n, rows, cols); break;
        /* Up and down stop at the region's edge, if they start inside it. */
        case VIBEOS_VT_UP:
            top = cur->row >= top ? top : 0u;
            cur_move(cur, n < cur->row - top ? cur->row - n : top, cur->col, rows, cols);
            break;
        case VIBEOS_VT_DOWN:
            bottom = cur->row <= bottom ? bottom : rows - 1u;
            cur_move(cur, n < bottom - cur->row ? cur->row + n : bottom, cur->col, rows, cols);
            break;
        case VIBEOS_VT_RIGHT: cur_move(cur, cur->row, n < cols ? cur->col + n : cols, rows, cols); break;
        case VIBEOS_VT_LEFT: cur_move(cur, cur->row, n < cur->col ? cur->col - n : 0u, rows, cols); break;
        case VIBEOS_VT_GOTO: cur_move(cur, n, m, rows, cols); break;
        case VIBEOS_VT_COLUMN: cur_move(cur, cur->row, n, rows, cols); break;
        case VIBEOS_VT_ROW: cur_move(cur, n, cur->col, rows, cols); break;
        case VIBEOS_VT_INSERT_LINES:
        case VIBEOS_VT_DELETE_LINES:
            if (cur->row >= top && cur->row <= bottom) {
                cur_move(cur, cur->row, 0u, rows, cols);
            }
            break;
        case VIBEOS_VT_REGION:
            n = n ? n : 1u;
            m = m && m < rows ? m : rows;
            if (n < m) {
                cur->top = n;
                cur->bottom = m;
                cur_move(cur, 0u, 0u, rows, cols);
            }
            break;
        case VIBEOS_VT_SAVE: cur->saved_row = cur->row; cur->saved_col = cur->col; break;
        case VIBEOS_VT_RESTORE: cur_move(cur, cur->saved_row, cur->saved_col, rows, cols); break;
        case VIBEOS_VT_NEXT_LINE: cur_move(cur, cur->row, 0u, rows, cols); cur_down(cur, rows); break;
        case VIBEOS_VT_INDEX: cur_down(cur, rows); cur->wrap = 0; break;
        case VIBEOS_VT_REVERSE_INDEX:
            if (cur->row != top && cur->row > 0u) {
                cur->row--;
            }
            cur->wrap = 0;
            break;
        case VIBEOS_VT_ALT_ON:
            if (!cur->alt) {
                cur->main_row = cur->row;
                cur->main_col = cur->col;
                cur->alt = 1;
            }
            break;
        case VIBEOS_VT_ALT_OFF:
            if (cur->alt) {
                cur->alt = 0;
                cur_move(cur, cur->main_row, cur->main_col, rows, cols);
            }
            break;
        case VIBEOS_VT_RESET:
            cur->top = cur->bottom = 0;
            cur->saved_row = cur->saved_col = 0;
            cur->alt = 0;
            cur_move(cur, 0u, 0u, rows, cols);
            break;
        default: break;   /* colours and erasing leave it where it is */
    }
}
