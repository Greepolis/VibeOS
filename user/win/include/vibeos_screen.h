/* SPDX-License-Identifier: GPL-3.0-or-later */
/* user32 and the compositor (user/win/user32/screen.c, docs/abi/windows.md W9 step 3): what
 * window.c asks for, what it is told, and what both need from whoever holds them.
 *
 * Every us_ and user_ call here is made with user32's lock held, but for the two that say
 * otherwise. */
#ifndef VIBEOS_SCREEN_H
#define VIBEOS_SCREEN_H

#include <stddef.h>
#include <stdint.h>

/* A window's picture, 32 bits a pixel, as 0x00RRGGBB. It is the program's side: what is
 * shown is a copy, so a drawing that is not finished is not seen half-way through by the
 * compositor. Whoever draws holds a reference, and a window that changes size gets another. */
typedef struct {
    uint32_t refs;
    int32_t w, h;
    uint32_t px[];
} canvas_t;

typedef struct us us_t;              /* a top-level window as the compositor has it */

#define US_NORMAL    0
#define US_MAXIMIZED 1
#define US_MINIMIZED 2

int us_start(void);                  /* without the lock: 1 once there is a screen to draw on */
void us_input(const uint8_t *b, uint32_t n, const uint64_t *with, uint32_t k);   /* without the lock: what was read, and the handles that came along; 0 bytes is the end */

/* Where a window that pops up belongs: beside this place of its parent's picture, below it or
 * on its right. The compositor turns it to the other side, or along, where there is no room. */
typedef struct { int32_t x, y, w, h, right; } us_by_t;

us_t *us_new(uint64_t wnd, const uint16_t *title, int32_t w, int32_t h, int framed, int sizable, us_t *parent);
us_t *us_pop(uint64_t wnd, int32_t w, int32_t h, us_t *parent, const us_by_t *by);   /* one is made there and stays: another place is another one */
int us_stands(const us_t *s, int32_t w, int32_t h, const us_by_t *by);   /* still there, and so */
void us_free(us_t *s);
void us_title(us_t *s, const uint16_t *title);
void us_resize(us_t *s, int32_t w, int32_t h);
void us_state(us_t *s, int how);
void us_agree(us_t *s);              /* user_asked was dealt with, whatever came of it */
void us_touch(us_t *s, int32_t l, int32_t t, int32_t r, int32_t b);   /* drawn there: show it */
/* The pointer over our windows: one of the compositor's shapes, or a picture with how much it
 * covers in the top byte, or nothing. 0 when the compositor has no shapes. */
int us_cursor(uint32_t shape, const uint32_t *px, int32_t w, int32_t h, int32_t hx, int32_t hy);
canvas_t *us_canvas(us_t *s);        /* a reference */
void canvas_put(canvas_t *c);

/* The clipboard: that there is something of ours, and a handle to read somebody else's text
 * from, in UTF-8, or 0. */
#define US_CLIP_EMPTY 0
#define US_CLIP_OTHER 1              /* nothing that others could paste */
#define US_CLIP_TEXT  2
void us_clip_set(int what);
uint64_t us_clip_ask(void);

/* One character as UTF-8: how many bytes. */
static inline uint32_t us_utf8(uint32_t c, char *to) {
    const uint32_t more = c < 0x80u ? 0u : c < 0x800u ? 1u : c < 0x10000u ? 2u : 3u;
    static const uint8_t k_first[4] = {0, 0xC0, 0xE0, 0xF0};

    for (uint32_t i = more; i; i--) {
        to[i] = (char)(0x80u | (c & 0x3Fu));
        c >>= 6;
    }
    to[0] = (char)(k_first[more] | c);
    return more + 1u;
}

/* To clip.c: what somebody else put there, or that nobody has anything there; and somebody
 * reads ours, from this pipe, which is its own from here. */
void user_clip_theirs(int text);
void user_clip_wanted(uint64_t pipe);

/* What the compositor says, to window.c. */
void user_screen_size(int32_t w, int32_t h);
void user_asked(uint64_t wnd, int32_t w, int32_t h, int maximized);   /* 0 by 0: as it likes */
void user_close(uint64_t wnd);
void user_placed(uint64_t wnd, int32_t x, int32_t y);                 /* one that popped up, in its parent's picture */
void user_shown(uint64_t wnd);                                        /* for the first time: now others can pop up from it */
void user_dismissed(uint64_t wnd);                                    /* and is not to be seen any more */
void user_focus(uint64_t wnd, int on);
void user_locks(int caps, int num);
void user_repeat(int32_t rate, int32_t delay);                        /* a second; milliseconds */
void user_key(uint32_t code, int down);                               /* Linux's number */
void user_cursor_again(void);                                         /* icon.c: it came in, and has to be said again */
void user_pointer(uint64_t wnd, int32_t x, int32_t y);                /* 0: it left */
void user_button(uint32_t code, int down);
void user_wheel(int32_t delta, int sideways);                         /* 120 a notch, away from one */

/* From the machine. */
int uh_screen_open(void);            /* connects, and sees that us_input is called; 1 when it did */
int uh_screen_send(uint64_t shared, const void *msg, uint32_t n);     /* `shared` or 0 goes beside it */
uint64_t uh_screen_ask(const void *msg, uint32_t n);                  /* with the end of a new pipe beside it: the other end, or 0 */
uint64_t uh_shared(size_t n, void **at);                              /* memory to hand over, or 0 */
void uh_shared_free(uint64_t shared, void *at);

#endif
