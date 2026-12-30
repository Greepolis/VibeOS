/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Input events (vibeos/evdev.h): what a scan code and a packet become, and who is
 * told. What a program sees through /dev/input is in linux_abi_tests.c. */

#include <stdio.h>
#include <string.h>

#include "vibeos/evdev.h"

int test_evdev(void);

#define NEED(cond, what)                    \
    do {                                    \
        if (!(cond)) {                      \
            printf("FAIL:evdev %s\n", what); \
            return 1;                       \
        }                                   \
    } while (0)

/* The next event of a client is this one. */
static int next(int c, uint32_t type, uint32_t code, int32_t value) {
    vibeos_evdev_event_t e;

    return vibeos_evdev_read(c, &e, 1) == 1 && e.type == type && e.code == code && e.value == value;
}

static int key_is(int c, uint32_t code, int32_t value) {
    return next(c, VIBEOS_EV_KEY, code, value) && next(c, VIBEOS_EV_SYN, VIBEOS_SYN_REPORT, 0);
}

static int nothing(int c) {
    return vibeos_evdev_ready(c) == 0;
}

static void type(const char *codes, uint32_t n) {
    while (n--) {
        (void)vibeos_evdev_scancode((uint8_t)*codes++, 7);
    }
}
#define TYPE(s) type(s, sizeof(s) - 1u)

int test_evdev(void) {
    static vibeos_evdev_event_t all[VIBEOS_EVDEV_QUEUE + 8u];
    uint8_t held[VIBEOS_EVDEV_KEY_BYTES], codes[VIBEOS_EVDEV_KEY_BYTES];
    vibeos_evdev_stats_t st;
    int a, b, m, i, n;

    vibeos_evdev_reset();
    NEED(vibeos_evdev_open(VIBEOS_EVDEV_KEYBOARD) == -1, "a device that is not there cannot be opened");
    vibeos_evdev_attach(VIBEOS_EVDEV_KEYBOARD);
    vibeos_evdev_attach(VIBEOS_EVDEV_MOUSE);
    a = vibeos_evdev_open(VIBEOS_EVDEV_KEYBOARD);
    b = vibeos_evdev_open(VIBEOS_EVDEV_KEYBOARD);
    m = vibeos_evdev_open(VIBEOS_EVDEV_MOUSE);
    NEED(a >= 0 && b >= 0 && m >= 0 && a != b, "two programs may read one keyboard");

    TYPE("\x1E\x1E\x9E");
    NEED(key_is(a, 30, 1) && key_is(a, 30, 2) && key_is(a, 30, 0) && nothing(a), "A is pressed, held and released");
    NEED(key_is(b, 30, 1) && key_is(b, 30, 2) && key_is(b, 30, 0) && nothing(b) && nothing(m),
         "every reader of the keyboard has it all, and a reader of the mouse none of it");
    TYPE("\xE0\x48\xE0\xC8\x48\xC8");
    NEED(key_is(a, 103, 1) && key_is(a, 103, 0) && key_is(a, 72, 1) && key_is(a, 72, 0),
         "the arrow and the keypad's 8 share a code and are two keys");
    TYPE("\xE0\x2A\xE0\x37\xE0\xB7\xE0\xAA");
    NEED(key_is(a, VIBEOS_KEY_SYSRQ, 1) && key_is(a, VIBEOS_KEY_SYSRQ, 0) && nothing(a),
         "Print Screen comes without the Shift it wraps itself in");
    TYPE("\xE1\x1D\x45\xE1\x9D\xC5\x1D");
    NEED(key_is(a, VIBEOS_KEY_PAUSE, 1) && key_is(a, VIBEOS_KEY_PAUSE, 0) && key_is(a, 29, 1),
         "Pause is one key, and the Ctrl after it is a Ctrl");
    vibeos_evdev_held(VIBEOS_EVDEV_KEYBOARD, held);
    NEED(held[3] == 1u << 5 && held[0] == 0u, "what is held is asked for: the Ctrl, and nothing else");
    TYPE("\x9D\x9D");
    NEED(key_is(a, 29, 0) && nothing(a), "a key is released once");
    vibeos_evdev_flush(a);
    vibeos_evdev_flush(b);

    /* The mouse. */
    NEED(vibeos_evdev_pointer(5, -3, 1, 9) == 1 && next(m, VIBEOS_EV_KEY, VIBEOS_BTN_LEFT, 1) &&
             next(m, VIBEOS_EV_REL, VIBEOS_REL_X, 5) && next(m, VIBEOS_EV_REL, VIBEOS_REL_Y, -3) &&
             next(m, VIBEOS_EV_SYN, 0, 0) && nothing(m), "a movement with a button is one packet");
    NEED(vibeos_evdev_pointer(0, 0, 1, 9) == 0 && nothing(m), "a button still held is not news");
    NEED(vibeos_evdev_pointer(0, 0, 6, 9) == 1 && next(m, VIBEOS_EV_KEY, VIBEOS_BTN_LEFT, 0) &&
             next(m, VIBEOS_EV_KEY, VIBEOS_BTN_RIGHT, 1) && next(m, VIBEOS_EV_KEY, VIBEOS_BTN_MIDDLE, 1),
         "right and middle are the second and the third");

    /* One reader takes it for itself, and the console is told. */
    NEED(vibeos_evdev_grab(a, 1) == 0 && vibeos_evdev_grab(b, 1) == -1 && vibeos_evdev_grab(b, 0) == -2,
         "one client has the keyboard to itself, and only it gives it back");
    NEED(vibeos_evdev_scancode(0x1F, 7) == 1 && key_is(a, 31, 1) && nothing(b), "nobody else hears a key then");
    vibeos_evdev_close(a);
    NEED(vibeos_evdev_scancode(0x9F, 7) == 0 && key_is(b, 31, 0), "a closed client leaves the keyboard to the others");

    vibeos_evdev_console_set(0);
    NEED(vibeos_evdev_scancode(0x1F, 7) == 1 && key_is(b, 31, 1) && vibeos_evdev_console() == 0,
         "a console told to hear nothing hears nothing, and a reader still does");
    vibeos_evdev_console_set(1);
    NEED(vibeos_evdev_scancode(0x9F, 7) == 0 && key_is(b, 31, 0), "and hears again");

    /* A reader that does not read. */
    for (i = 0; i < 200; i++) {
        (void)vibeos_evdev_scancode((i & 1) ? 0x9Eu : 0x1Eu, 7);
    }
    n = vibeos_evdev_read(b, all, VIBEOS_EVDEV_QUEUE + 8u);
    NEED(n > 1 && n <= (int)VIBEOS_EVDEV_QUEUE && all[0].type == VIBEOS_EV_SYN && all[0].code == VIBEOS_SYN_DROPPED,
         "a queue that filled starts by saying that something was lost");
    NEED(all[n - 1].type == VIBEOS_EV_SYN && all[n - 2].code == 30 && all[n - 2].value == 0,
         "and ends with the last thing that happened");

    vibeos_evdev_revoke(b);
    (void)vibeos_evdev_scancode(0x1E, 7);
    NEED(vibeos_evdev_ready(b) == -1 && vibeos_evdev_read(b, all, 1) == -1, "a revoked client reads no more");
    vibeos_evdev_close(b);
    vibeos_evdev_stats(&st);
    NEED(st.bad_client == 0u && st.overflowed >= 1u, "every client asked about was open");
    NEED(vibeos_evdev_ready(b) == -1 && (vibeos_evdev_stats(&st), st.bad_client == 1u), "and one that is not is counted");
    for (i = 0, n = 0; i < (int)VIBEOS_EVDEV_CLIENTS + 1; i++) {
        n += vibeos_evdev_open(VIBEOS_EVDEV_KEYBOARD) >= 0;
    }
    NEED(n == (int)VIBEOS_EVDEV_CLIENTS - 1, "there is room for so many and no more");

    vibeos_evdev_codes(VIBEOS_EVDEV_KEYBOARD, VIBEOS_EV_KEY, codes);
    NEED(codes[0] == 0xFEu && (codes[103 / 8] >> (103 % 8) & 1) && !(codes[0x110 / 8] & 7u),
         "a keyboard has keys from 1 on, the arrows, and no buttons");
    vibeos_evdev_reset();
    return 0;
}
