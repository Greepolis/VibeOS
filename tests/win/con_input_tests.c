/* SPDX-License-Identifier: GPL-3.0-or-later */
/* kernel32's reading of a terminal's input, on the host (WO-114): bytes in,
 * INPUT_RECORDs out. The sequences are xterm's, as ctlseqs.txt gives them. */

#include "ntrtl_test.h"
#include "../../user/win/include/vibeos_con_input.h"

static con_record_t g_got[64];
static uint32_t g_ngot;

static void got(void *ctx, const con_record_t *r) {
    (void)ctx;
    if (g_ngot < 64u) {
        g_got[g_ngot++] = *r;
    }
}

/* All of `s`, as one read with nothing after it; how many bytes were taken. */
static uint32_t feed(con_input_t *in, const char *s) {
    uint32_t n = (uint32_t)strlen(s), at = 0, used;

    g_ngot = 0;
    while (at < n && (used = con_input_parse(in, (const uint8_t *)s + at, n - at, 0)) != 0u) {
        at += used;
    }
    return at;
}

/* One key, down and up, and nothing else. */
static int one_key(con_input_t *in, const char *s, uint16_t vk, uint16_t ch, uint32_t state) {
    return feed(in, s) == strlen(s) && g_ngot == 2u && g_got[0].type == CON_KEY_EVENT &&
           g_got[0].u.key.down == 1 && g_got[1].u.key.down == 0 && g_got[0].u.key.vk == vk &&
           g_got[0].u.key.ch == ch && g_got[0].u.key.state == state && g_got[1].u.key.vk == vk &&
           g_got[0].u.key.repeat == 1 && g_got[0].u.key.scan == con_scan_of_key(vk);
}

static int one_mouse(con_input_t *in, const char *s, int x, int y, uint32_t buttons, uint32_t flags) {
    return feed(in, s) == strlen(s) && g_ngot == 1u && g_got[0].type == CON_MOUSE_EVENT &&
           g_got[0].u.mouse.x == x && g_got[0].u.mouse.y == y && g_got[0].u.mouse.buttons == buttons &&
           g_got[0].u.mouse.flags == flags;
}

static void t_keys(void) {
    con_input_t in = {.put = got};

    CHECK(sizeof(con_record_t) == 20, "INPUT_RECORD is 20 bytes");
    CHECK(one_key(&in, "a", 'A', 'a', 0), "a letter");
    CHECK(one_key(&in, "A", 'A', 'A', CON_SHIFT), "with shift");
    CHECK(one_key(&in, "!", '1', '!', CON_SHIFT), "a digit's other character");
    CHECK(one_key(&in, "/", 0xBF, '/', 0), "punctuation has its own key, not the keypad's");
    CHECK(one_key(&in, "\r", 0x0D, 13, 0) && one_key(&in, "\x7f", 8, 8, 0) && one_key(&in, "\t", 9, 9, 0),
          "enter, backspace, tab");
    CHECK(one_key(&in, "\x03", 'C', 3, CON_LEFT_CTRL), "Ctrl-C");
    CHECK(one_key(&in, "\x1c", 0xDC, 0x1C, CON_LEFT_CTRL), "Ctrl-backslash");
    CHECK(one_key(&in, "\x1f", 0xBD, 0x1F, CON_LEFT_CTRL | CON_SHIFT), "Ctrl-underscore takes shift");
    CHECK(one_key(&in, "\x1b", 0x1B, 0x1B, 0), "escape with nothing after it");
    CHECK(one_key(&in, "\x1bx", 'X', 'x', CON_LEFT_ALT), "Alt and a letter");
    CHECK(one_key(&in, "\x1bX", 'X', 'X', CON_LEFT_ALT | CON_SHIFT), "Alt, shift and a letter");
    CHECK(one_key(&in, "\x1b[A", 0x26, 0, CON_ENHANCED) && one_key(&in, "\x1bOA", 0x26, 0, CON_ENHANCED), "up, both ways");
    CHECK(one_key(&in, "\x1b[1;5C", 0x27, 0, CON_ENHANCED | CON_LEFT_CTRL), "Ctrl-right");
    CHECK(one_key(&in, "\x1b[3~", 0x2E, 0, CON_ENHANCED) && one_key(&in, "\x1b[6;2~", 0x22, 0, CON_ENHANCED | CON_SHIFT),
          "delete, shift-page down");
    CHECK(one_key(&in, "\x1bOP", 0x70, 0, 0) && one_key(&in, "\x1b[15~", 0x74, 0, 0) &&
              one_key(&in, "\x1b[24~", 0x7B, 0, 0), "F1, F5, F12");
    CHECK(one_key(&in, "\x1b[Z", 9, 9, CON_SHIFT), "back tab");
    CHECK(feed(&in, "\x1b[?25z") == 6u && g_ngot == 0u, "an unknown sequence is no typing");
    CHECK(one_key(&in, "\xc3\xa8", 0, 0xE8, 0) && one_key(&in, "\xe2\x82\xac", 0, 0x20AC, 0), "UTF-8 of two and three");
    CHECK(feed(&in, "\xf0\x9f\x98\x80") == 4u && g_ngot == 4u && g_got[0].u.key.ch == 0xD83D &&
              g_got[2].u.key.ch == 0xDE00, "a pair past the BMP");
    CHECK(feed(&in, "\xc3(") == 2u && g_ngot == 4u && g_got[0].u.key.ch == 0xFFFD && g_got[2].u.key.ch == '(',
          "a broken character does not take the next with it");
}

static void t_cut(void) {
    con_input_t in = {.put = got};

    g_ngot = 0;
    CHECK(con_input_parse(&in, (const uint8_t *)"\x1b", 1, 1) == 0 && con_input_parse(&in, (const uint8_t *)"\x1b[1;", 4, 1) == 0 &&
              con_input_parse(&in, (const uint8_t *)"\x1b[<0;1", 6, 1) == 0 && con_input_parse(&in, (const uint8_t *)"\xe2\x82", 2, 1) == 0 &&
              g_ngot == 0u, "one that goes on in the next read waits for it");
    CHECK(con_input_parse(&in, (const uint8_t *)"\x1b[", 2, 0) == 1 && g_ngot == 2u && g_got[0].u.key.vk == 0x1B,
          "and is a key when nothing follows");
}

static void t_mouse(void) {
    con_input_t in = {.put = got};

    in.now = 1000;
    CHECK(one_mouse(&in, "\x1b[<0;10;5M", 9, 4, 1, 0), "the left button, from zero");
    CHECK(one_mouse(&in, "\x1b[<32;11;5M", 10, 4, 1, CON_MOUSE_MOVED), "dragged");
    CHECK(one_mouse(&in, "\x1b[<0;11;5m", 10, 4, 0, 0), "let go");
    CHECK(one_mouse(&in, "\x1b[<35;12;6M", 11, 5, 0, CON_MOUSE_MOVED), "moved with none held");
    CHECK(one_mouse(&in, "\x1b[<2;1;1M", 0, 0, 2, 0) && one_mouse(&in, "\x1b[<1;1;1M", 0, 0, 6, 0), "right, then middle too");
    CHECK(feed(&in, "\x1b[<2;1;1m\x1b[<1;1;1m") != 0 && in.buttons == 0u, "both let go");
    CHECK(one_mouse(&in, "\x1b[<64;1;1M", 0, 0, 0x00780000u, CON_MOUSE_WHEELED) &&
              one_mouse(&in, "\x1b[<65;1;1M", 0, 0, 0xFF880000u, CON_MOUSE_WHEELED), "the wheel, away and back");
    CHECK(one_mouse(&in, "\x1b[<67;1;1M", 0, 0, 0x00780000u, CON_MOUSE_HWHEELED), "and to the right");
    CHECK(one_mouse(&in, "\x1b[<0;3;3M", 2, 2, 1, 0) && one_mouse(&in, "\x1b[<0;3;3m", 2, 2, 0, 0), "a click");
    in.now += 200;
    CHECK(one_mouse(&in, "\x1b[<0;3;3M", 2, 2, 1, CON_DOUBLE_CLICK) && one_mouse(&in, "\x1b[<0;3;3m", 2, 2, 0, 0), "a second soon after");
    CHECK(one_mouse(&in, "\x1b[<0;3;3M", 2, 2, 1, 0) && one_mouse(&in, "\x1b[<0;3;3m", 2, 2, 0, 0), "a third is a click again");
    in.now += 900;
    CHECK(one_mouse(&in, "\x1b[<0;3;3M", 2, 2, 1, 0), "and one much later");
    CHECK(feed(&in, "\x1b[<20;3;3M") != 0 && g_got[0].u.mouse.state == (CON_SHIFT | CON_LEFT_CTRL), "shift and Ctrl held");
    CHECK(feed(&in, "\x1b[I\x1b[O") == 6u && g_ngot == 2u && g_got[0].type == CON_FOCUS_EVENT &&
              g_got[0].u.focus == 1 && g_got[1].u.focus == 0, "the focus comes and goes");
}

static void t_keyboard(void) {
    uint32_t c, held, bad = 0;

    for (c = 0x20; c < 0x7Fu; c++) {
        uint16_t vk;

        held = 0;
        vk = con_key_of_char(c, &held);
        bad += vk == 0u || con_scan_of_key(vk) == 0u || con_char_of_key(vk, held, 0) != c;
    }
    CHECK(bad == 0u, "%u characters do not come back from their key", bad);
    CHECK(con_char_of_key('A', 0, 1) == 'A' && con_char_of_key('A', CON_SHIFT, 1) == 'a' && con_char_of_key('1', 0, 1) == '1',
          "caps lock is for letters");
    CHECK(con_char_of_key('C', CON_LEFT_CTRL, 0) == 3 && con_char_of_key('1', CON_LEFT_CTRL, 0) == 0, "Ctrl");
    CHECK(con_char_of_key(0x26, 0, 0) == 0 && con_char_of_key(0xFF, 0, 0) == 0, "an arrow makes none, nor an unknown key");
}

void ntrtl_run_console_input(void) {
    t_keys();
    t_cut();
    t_mouse();
    t_keyboard();
}
