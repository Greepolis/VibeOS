/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The caret: a block of inverted pixels that blinks where somebody writes (docs/abi/windows.md
 * W9 step 4). There is one, as there is one keyboard; drawing it twice takes it away. */

#include "vibeos_user32.h"

ubool_t InvertRect(uint64_t dc, const urect_t *r);

#define BLINK 530u

static struct {
    uint64_t wnd, timer;
    uint32_t tid;
    int32_t x, y, w, h;
    uint32_t hidden, blink;          /* drawn when nobody hides it and it is its turn */
    uint8_t lit, drawn;
} g_caret;
static uint32_t g_blink = BLINK;

/* Makes the picture agree with what is wanted. Of the caret's own thread, as its window is. */
static void settle(void) {
    urect_t r;
    uint64_t wnd = 0, dc;

    uh_lock();
    if (g_caret.wnd && g_caret.drawn != (g_caret.lit && !g_caret.hidden)) {
        g_caret.drawn ^= 1u;
        wnd = g_caret.wnd;
        r = (urect_t){g_caret.x, g_caret.y, g_caret.x + g_caret.w, g_caret.y + g_caret.h};
    }
    uh_unlock();
    if (wnd) {
        dc = GetDC(wnd);
        (void)InvertRect(dc, &r);
        (void)ReleaseDC(wnd, dc);
    }
}

static void light(int on) {
    uh_lock();
    g_caret.lit = on != 0;
    uh_unlock();
    settle();
}

static void blink(uint64_t wnd, uint32_t msg, uint64_t id, uint32_t time) {
    (void)wnd, (void)msg, (void)time;
    if (id == g_caret.timer) {
        light(!g_caret.lit);
    }
}

static int mine(void) { return g_caret.wnd && g_caret.tid == uh_tid(); }

ubool_t DestroyCaret(void) {
    uint64_t timer;

    if (!mine()) {
        return 0;
    }
    light(0);
    uh_lock();
    timer = g_caret.timer;
    g_caret.wnd = 0;
    uh_unlock();
    (void)KillTimer(0, timer);
    return 1;
}

ubool_t CreateCaret(uint64_t wnd, uint64_t bitmap, int32_t w, int32_t h) {
    (void)bitmap;                    /* a grey or a drawn one is a plain one here */
    if (!user_is_window(wnd)) {
        uh_error(UERR_INVALID_WINDOW);
        return 0;
    }
    (void)DestroyCaret();
    uh_lock();
    g_caret.wnd = wnd;
    g_caret.tid = uh_tid();
    g_caret.x = g_caret.y = 0;
    g_caret.w = w > 0 ? w : 1;
    g_caret.h = h > 0 ? h : 1;
    g_caret.hidden = 1;
    g_caret.lit = 1;
    g_caret.drawn = 0;
    uh_unlock();
    g_caret.timer = SetTimer(0, 0, g_blink, blink);
    return 1;
}

static ubool_t hide(uint64_t wnd, int by) {
    if (!mine() || (wnd && wnd != g_caret.wnd)) {
        return 0;
    }
    uh_lock();
    g_caret.hidden = by > 0 ? g_caret.hidden + 1u : g_caret.hidden ? g_caret.hidden - 1u : 0u;
    uh_unlock();
    settle();
    return 1;
}

ubool_t HideCaret(uint64_t wnd) { return hide(wnd, 1); }
ubool_t ShowCaret(uint64_t wnd) { return hide(wnd, -1); }

/* Where it goes it is seen at once, and for a whole turn. */
ubool_t SetCaretPos(int32_t x, int32_t y) {
    if (!mine()) {
        return 0;
    }
    if (x != g_caret.x || y != g_caret.y) {
        light(0);
        uh_lock();
        g_caret.x = x;
        g_caret.y = y;
        uh_unlock();
        (void)KillTimer(0, g_caret.timer);
        g_caret.timer = SetTimer(0, 0, g_blink, blink);
        light(1);
    }
    return 1;
}

ubool_t GetCaretPos(upoint_t *p) {
    if (!p) {
        return 0;
    }
    *p = mine() ? (upoint_t){g_caret.x, g_caret.y} : (upoint_t){0, 0};
    return 1;
}

void uh_caret(uint64_t wnd, int on) {
    if (wnd && wnd == g_caret.wnd) {
        (void)hide(wnd, on ? -1 : 1);
    }
}

/* Nobody tells a window that is destroyed that it lost the keyboard: its caret blinked on, and
 * woke a program that waited for something to do twice a second. */
void uh_caret_gone(uint64_t wnd) {
    if (wnd && wnd == g_caret.wnd) {
        (void)DestroyCaret();
    }
}

uint32_t GetCaretBlinkTime(void) { return g_blink; }

ubool_t SetCaretBlinkTime(uint32_t ms) {
    g_blink = ms ? ms : BLINK;
    return 1;
}
