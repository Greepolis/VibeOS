/* SPDX-License-Identifier: GPL-3.0-or-later */
/* What a terminal sends, as the records Windows' console hands a program: see
 * vibeos_con_input.h. A terminal says keys as characters and VT sequences, the
 * mouse as SGR reports (mode 1006) and the focus as mode 1004's two. */

#include "vibeos_con_input.h"

typedef struct {
    uint8_t vk, scan;
    char plain, shifted;
} keycap_t;

static const keycap_t g_caps[] = {
    {'A', 0x1E, 'a', 'A'}, {'B', 0x30, 'b', 'B'}, {'C', 0x2E, 'c', 'C'}, {'D', 0x20, 'd', 'D'},
    {'E', 0x12, 'e', 'E'}, {'F', 0x21, 'f', 'F'}, {'G', 0x22, 'g', 'G'}, {'H', 0x23, 'h', 'H'},
    {'I', 0x17, 'i', 'I'}, {'J', 0x24, 'j', 'J'}, {'K', 0x25, 'k', 'K'}, {'L', 0x26, 'l', 'L'},
    {'M', 0x32, 'm', 'M'}, {'N', 0x31, 'n', 'N'}, {'O', 0x18, 'o', 'O'}, {'P', 0x19, 'p', 'P'},
    {'Q', 0x10, 'q', 'Q'}, {'R', 0x13, 'r', 'R'}, {'S', 0x1F, 's', 'S'}, {'T', 0x14, 't', 'T'},
    {'U', 0x16, 'u', 'U'}, {'V', 0x2F, 'v', 'V'}, {'W', 0x11, 'w', 'W'}, {'X', 0x2D, 'x', 'X'},
    {'Y', 0x15, 'y', 'Y'}, {'Z', 0x2C, 'z', 'Z'},
    {'1', 0x02, '1', '!'}, {'2', 0x03, '2', '@'}, {'3', 0x04, '3', '#'}, {'4', 0x05, '4', '$'},
    {'5', 0x06, '5', '%'}, {'6', 0x07, '6', '^'}, {'7', 0x08, '7', '&'}, {'8', 0x09, '8', '*'},
    {'9', 0x0A, '9', '('}, {'0', 0x0B, '0', ')'},
    {0xBD, 0x0C, '-', '_'}, {0xBB, 0x0D, '=', '+'}, {0xDB, 0x1A, '[', '{'}, {0xDD, 0x1B, ']', '}'},
    {0xDC, 0x2B, '\\', '|'}, {0xBA, 0x27, ';', ':'}, {0xDE, 0x28, '\'', '"'}, {0xC0, 0x29, '`', '~'},
    {0xBC, 0x33, ',', '<'}, {0xBE, 0x34, '.', '>'}, {0xBF, 0x35, '/', '?'}, {0x20, 0x39, ' ', ' '},
    /* The keypad's operators, and keys that make the same with and without shift. */
    {0x6A, 0x37, '*', '*'}, {0x6B, 0x4E, '+', '+'}, {0x6D, 0x4A, '-', '-'}, {0x6F, 0x35, '/', '/'},
    {0x1B, 0x01, 0x1B, 0x1B}, {0x08, 0x0E, 0x08, 0x08}, {0x09, 0x0F, 0x09, 0x09}, {0x0D, 0x1C, 0x0D, 0x0D},
    /* And those that make no character. */
    {0x26, 0x48, 0, 0}, {0x28, 0x50, 0, 0}, {0x25, 0x4B, 0, 0}, {0x27, 0x4D, 0, 0},
    {0x24, 0x47, 0, 0}, {0x23, 0x4F, 0, 0}, {0x21, 0x49, 0, 0}, {0x22, 0x51, 0, 0},
    {0x2D, 0x52, 0, 0}, {0x2E, 0x53, 0, 0},
    {0x70, 0x3B, 0, 0}, {0x71, 0x3C, 0, 0}, {0x72, 0x3D, 0, 0}, {0x73, 0x3E, 0, 0},
    {0x74, 0x3F, 0, 0}, {0x75, 0x40, 0, 0}, {0x76, 0x41, 0, 0}, {0x77, 0x42, 0, 0},
    {0x78, 0x43, 0, 0}, {0x79, 0x44, 0, 0}, {0x7A, 0x57, 0, 0}, {0x7B, 0x58, 0, 0},
    {0x10, 0x2A, 0, 0}, {0x11, 0x1D, 0, 0}, {0x12, 0x38, 0, 0}, {0x14, 0x3A, 0, 0},
};
#define CAPS (sizeof(g_caps) / sizeof(g_caps[0]))

uint16_t con_key_of_char(uint32_t c, uint32_t *state) {
    uint32_t i;

    for (i = 0; c != 0u && i < CAPS; i++) {
        if ((uint8_t)g_caps[i].plain == c) {
            return g_caps[i].vk;
        }
        if ((uint8_t)g_caps[i].shifted == c) {
            *state |= CON_SHIFT;
            return g_caps[i].vk;
        }
    }
    return 0;
}

uint16_t con_scan_of_key(uint16_t vk) {
    uint32_t i;

    for (i = 0; i < CAPS; i++) {
        if (g_caps[i].vk == vk) {
            return g_caps[i].scan;
        }
    }
    return 0;
}

uint16_t con_char_of_key(uint16_t vk, uint32_t held, int caps) {
    int shift = (held & CON_SHIFT) != 0u;
    uint32_t i;

    if (held & CON_LEFT_CTRL) {
        if (vk >= 'A' && vk <= 'Z') {
            return (uint16_t)(vk - 'A' + 1u);
        }
        switch (vk) {
            case 0xDB: return shift ? 0u : 0x1Bu;   /* [ */
            case 0xDC: return shift ? 0u : 0x1Cu;   /* backslash */
            case 0xDD: return shift ? 0u : 0x1Du;   /* ] */
            case '6': return shift ? 0x1Eu : 0u;
            case 0xBD: return shift ? 0x1Fu : 0u;
            case 0x0D: return 0x0Au;
            case 0x08: return 0x7Fu;
            case 0x1B: return 0x1Bu;
            case 0x20: return 0x20u;
            default: return 0;
        }
    }
    if (caps && vk >= 'A' && vk <= 'Z') {
        shift = !shift;
    }
    for (i = 0; i < CAPS; i++) {
        if (g_caps[i].vk == vk) {
            return (uint8_t)(shift ? g_caps[i].shifted : g_caps[i].plain);
        }
    }
    if (vk >= 0x60u && vk <= 0x6Fu) {   /* the keypad */
        return (uint8_t)"0123456789*+\0-./"[vk - 0x60u];
    }
    return 0;
}

/* ---- records -------------------------------------------------------------- */

static void key(con_input_t *in, uint16_t vk, uint16_t ch, uint32_t state) {
    con_record_t r = {0};

    r.type = CON_KEY_EVENT;
    r.u.key.repeat = 1;
    r.u.key.vk = vk;
    r.u.key.scan = con_scan_of_key(vk);
    r.u.key.ch = ch;
    r.u.key.state = state;
    r.u.key.down = 1;
    in->put(in->ctx, &r);
    r.u.key.down = 0;
    in->put(in->ctx, &r);
}

/* A modifier parameter: 1 + shift(1) + alt(2) + ctrl(4). */
static uint32_t vt_mods(uint32_t m) {
    m = m >= 2u ? m - 1u : 0u;
    return ((m & 1u) ? CON_SHIFT : 0u) | ((m & 2u) ? CON_LEFT_ALT : 0u) | ((m & 4u) ? CON_LEFT_CTRL : 0u);
}

/* CSI n ~ numbers, xterm's. */
static uint16_t vk_tilde(uint32_t n) {
    static const uint8_t f[] = {
        0, 0x24, 0x2D, 0x2E, 0x23, 0x21, 0x22, 0x24, 0x23, 0, 0,   /* 1..8: home ins del end pgup pgdn home end */
        0x70, 0x71, 0x72, 0x73, 0x74, 0, 0x75, 0x76, 0x77, 0x78, 0x79, 0, 0x7A, 0x7B,   /* 11..24: F1..F12 */
    };

    return n < sizeof(f) ? f[n] : 0u;
}

/* CSI < b ; x ; y M, or m for a release: b is the button, with 4, 8 and 16 for
 * shift, alt and ctrl, 32 for a movement and 64 for the wheel. */
static void mouse(con_input_t *in, uint32_t b, uint32_t x, uint32_t y, int down) {
    static const uint8_t buttons[4] = {1u, 4u, 2u, 0u};   /* left, middle, right, none */
    con_record_t r = {0};
    uint32_t bit = buttons[b & 3u];

    r.type = CON_MOUSE_EVENT;
    r.u.mouse.x = (int16_t)(x ? x - 1u : 0u);
    r.u.mouse.y = (int16_t)(y ? y - 1u : 0u);
    r.u.mouse.state = ((b & 4u) ? CON_SHIFT : 0u) | ((b & 8u) ? CON_LEFT_ALT : 0u) |
                      ((b & 16u) ? CON_LEFT_CTRL : 0u);
    if (b & 64u) {
        /* The distance in the high word, a notch of 120: away and right are up. */
        int away = (b & 1u) == ((b & 2u) ? 1u : 0u);

        r.u.mouse.flags = (b & 2u) ? CON_MOUSE_HWHEELED : CON_MOUSE_WHEELED;
        r.u.mouse.buttons = in->buttons | (away ? 120u << 16 : (uint32_t)(-120 * 65536));
    } else if (b & 32u) {
        r.u.mouse.flags = CON_MOUSE_MOVED;
        r.u.mouse.buttons = in->buttons;
    } else {
        in->buttons = down ? in->buttons | bit : in->buttons & ~bit;
        r.u.mouse.buttons = in->buttons;
        if (down) {
            if (in->click_button == bit && in->click_x == r.u.mouse.x && in->click_y == r.u.mouse.y &&
                in->now - in->click_at <= 500u) {
                r.u.mouse.flags = CON_DOUBLE_CLICK;
                in->click_button = 0;   /* a third is a click again */
            } else {
                in->click_button = bit;
                in->click_x = r.u.mouse.x;
                in->click_y = r.u.mouse.y;
                in->click_at = in->now;
            }
        }
    }
    in->put(in->ctx, &r);
}

/* A sequence from its `[` or `O`; 0 when it has no end in what there is. */
static uint32_t sequence(con_input_t *in, const uint8_t *b, uint32_t n) {
    uint32_t p[4] = {0, 0, 0, 0}, np = 0, i = 2, state;
    uint8_t lead = 0;
    uint16_t vk = 0;

    if (i < n && b[1] == '[' && b[i] >= '<' && b[i] <= '?') {
        lead = b[i++];
    }
    for (; i < n && b[i] < 0x40u && b[i] >= 0x20u; i++) {
        if (b[i] >= '0' && b[i] <= '9') {
            p[np] = p[np] < 10000u ? p[np] * 10u + (uint32_t)(b[i] - '0') : p[np];
        } else if (b[i] == ';' && np < 3u) {
            np++;
        }
    }
    if (i >= n) {
        return 0;
    }
    if (lead == '<' && (b[i] == 'M' || b[i] == 'm')) {
        mouse(in, p[0], p[1], p[2], b[i] == 'M');
        return i + 1u;
    }
    if (lead == 0u && b[1] == '[' && i == 2u && (b[i] == 'I' || b[i] == 'O')) {
        con_record_t r = {0};

        r.type = CON_FOCUS_EVENT;
        r.u.focus = b[i] == 'I';
        in->put(in->ctx, &r);
        return i + 1u;
    }
    state = vt_mods(p[1]);
    switch (lead ? 0 : b[i]) {
        case 'A': vk = 0x26; break;   /* VK_UP */
        case 'B': vk = 0x28; break;   /* VK_DOWN */
        case 'C': vk = 0x27; break;   /* VK_RIGHT */
        case 'D': vk = 0x25; break;   /* VK_LEFT */
        case 'H': vk = 0x24; break;   /* VK_HOME */
        case 'F': vk = 0x23; break;   /* VK_END */
        case 'P': vk = 0x70; break;   /* F1..F4, SS3 or CSI 1;m */
        case 'Q': vk = 0x71; break;
        case 'R': vk = 0x72; break;
        case 'S': vk = 0x73; break;
        case 'Z': vk = 0x09; state |= CON_SHIFT; break;   /* back tab */
        case '~': vk = vk_tilde(p[0]); break;
        default: break;   /* an unknown sequence is consumed and dropped */
    }
    if (vk) {
        key(in, vk, vk == 0x09 ? 9u : 0u, state | (vk >= 0x21 && vk <= 0x2E ? CON_ENHANCED : 0u));
    }
    return i + 1u;
}

uint32_t con_input_parse(con_input_t *in, const uint8_t *b, uint32_t n, int more) {
    uint32_t c = b[0], state = 0, need, j;
    uint16_t vk;

    if (c == 0x1Bu) {
        if (n == 1u && more) {
            return 0;
        }
        if (n >= 2u && (b[1] == '[' || b[1] == 'O')) {
            uint32_t used = sequence(in, b, n);

            if (used != 0u || (more && n < 32u)) {
                return used;
            }
        } else if (n >= 2u && b[1] >= 0x20u && b[1] < 0x7Fu) {
            state = CON_LEFT_ALT;
            vk = con_key_of_char(b[1], &state);
            key(in, vk, b[1], state);   /* Alt and a character: ESC first, as xterm sends it */
            return 2;
        }
        key(in, 0x1B, 0x1Bu, 0);   /* VK_ESCAPE */
        return 1;
    }
    if (c == 0x0Du || c == 0x0Au) {
        key(in, 0x0D, 0x0Du, 0);   /* VK_RETURN */
        return 1;
    }
    if (c == 0x7Fu || c == 0x08u) {
        key(in, 0x08, 0x08u, 0);   /* VK_BACK */
        return 1;
    }
    if (c == 0x09u) {
        key(in, 0x09, 0x09u, 0);
        return 1;
    }
    if (c < 0x20u) {
        /* Ctrl and the key: its control code is the character, as conhost
         * reports it. 1 to 26 are letters; the rest are keys of their own, two
         * of them with shift. */
        state = CON_LEFT_CTRL;
        vk = con_key_of_char(c == 0u ? '2' : c <= 26u ? c + 0x60u : c == 0x1Eu ? '^' : c == 0x1Fu ? '_' : c + 0x40u,
                             &state);
        key(in, vk, (uint16_t)c, state);
        return 1;
    }
    if (c < 0x80u) {
        vk = con_key_of_char(c, &state);
        key(in, vk, (uint16_t)c, state);
        return 1;
    }
    /* UTF-8: the character, two records for one past the BMP. */
    need = c >= 0xF0u ? 3u : c >= 0xE0u ? 2u : c >= 0xC0u ? 1u : 0u;
    if (need != 0u && n < 1u + need && more) {
        return 0;
    }
    c &= 0x3Fu >> need;
    for (j = 1; j <= need; j++) {
        if (j >= n || (b[j] & 0xC0u) != 0x80u) {
            need = 0;   /* broken: the byte alone, and the rest read again */
            break;
        }
        c = (c << 6) | (b[j] & 0x3Fu);
    }
    if (need == 0u || c > 0x10FFFFu) {
        key(in, 0, 0xFFFDu, 0);
        return 1;
    }
    if (c >= 0x10000u) {
        key(in, 0, (uint16_t)(0xD800u + ((c - 0x10000u) >> 10)), 0);
        key(in, 0, (uint16_t)(0xDC00u + ((c - 0x10000u) & 0x3FFu)), 0);
    } else {
        key(in, 0, (uint16_t)c, 0);
    }
    return 1u + need;
}
