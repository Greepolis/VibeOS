/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef VIBEOS_CON_INPUT_H
#define VIBEOS_CON_INPUT_H

/* A terminal's input as Windows' console records, and the en-US keyboard both
 * kernel32 and user32 answer from (WO-114). No system call in it: the host
 * tests it (tests/win/con_input_tests.c). */

#include <stdint.h>

/* dwControlKeyState */
#define CON_RIGHT_ALT 0x1u
#define CON_LEFT_ALT 0x2u
#define CON_LEFT_CTRL 0x8u
#define CON_SHIFT 0x10u
#define CON_ENHANCED 0x100u   /* the arrows' block, not the keypad's */

/* EventType */
#define CON_KEY_EVENT 1u
#define CON_MOUSE_EVENT 2u
#define CON_SIZE_EVENT 4u
#define CON_FOCUS_EVENT 0x10u

/* dwEventFlags of a mouse record */
#define CON_MOUSE_MOVED 1u
#define CON_DOUBLE_CLICK 2u
#define CON_MOUSE_WHEELED 4u
#define CON_MOUSE_HWHEELED 8u

/* INPUT_RECORD, 20 bytes. */
typedef struct {
    uint16_t type;
    uint16_t pad;
    union {
        struct {
            int32_t down;
            uint16_t repeat, vk, scan, ch;
            uint32_t state;
        } key;
        struct {
            int16_t x, y;
            uint32_t buttons, state, flags;
        } mouse;
        struct {
            int16_t cols, rows;
        } size;
        int32_t focus;
    } u;
} con_record_t;

typedef struct {
    void (*put)(void *ctx, const con_record_t *r);
    void *ctx;
    uint32_t now;        /* milliseconds, for a double click; the caller's */
    uint32_t buttons;    /* held, as a mouse record says them */
    uint32_t click_at;
    uint32_t click_button;
    int16_t click_x, click_y;
} con_input_t;

/* The records of what `b[0..n)` starts with; how many bytes that was. 0: a
 * sequence that has not ended, when `more` says that more may follow - without
 * it the escape is a key somebody pressed. */
uint32_t con_input_parse(con_input_t *in, const uint8_t *b, uint32_t n, int more);

/* The key of a character, with shift in *state if it takes it; 0 for none. */
uint16_t con_key_of_char(uint32_t c, uint32_t *state);
/* The key's scan code, or 0. */
uint16_t con_scan_of_key(uint16_t vk);
/* The character a key makes, or 0: what is held is CON_SHIFT, CON_LEFT_CTRL. */
uint16_t con_char_of_key(uint16_t vk, uint32_t held, int caps);

#endif
