/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Pages of questions on the screen (window.h). The keys are the terminal's, so the
 * keyboard's layout is the console's; the mouse is /dev/input's. What is asked is said
 * on the terminal too, never what is answered. */
#define _GNU_SOURCE 1

#include "window.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

#include "../login/ask.h"
#include "../login/picture.h"
#include "../login/screen.h"

#ifndef WINDOW_INPUT
#define WINDOW_INPUT "/dev/input"
#endif

#define CARD_W 720
#define CARD_H 400
#define PAD 32
#define INNER (CARD_W - 2 * PAD)
#define LINE_H 20
#define ROW_H 40
#define FIELD_H 44
#define FIELD_STEP 76
#define BUTTON_H 40
#define MICE 8
#define POINTER_W 12
#define POINTER_H 18

enum { K_NONE = 256, K_ENTER, K_FORWARD, K_BACKWARD, K_UP, K_DOWN, K_ERASE, K_CLEAR, K_END };

static picture_t g_back;            /* what is drawn on; the screen gets copies of it */
static struct termios g_was;
static int g_raw, g_stale;
static int g_mouse[MICE], g_mice, g_x, g_y;
/* What has the keys: the choices, a field, or a button. */
static int g_focus, g_first_row;

static int imin(int a, int b) { return a < b ? a : b; }
static int imax(int a, int b) { return a > b ? a : b; }

/* ---- the screen --------------------------------------------------------------- */

static void pointer(void) {
    static const char *const shape[POINTER_H] = {
        "#", "##", "#.#", "#..#", "#...#", "#....#", "#.....#", "#......#", "#.......#", "#........#", "#.........#",
        "#......####", "#...#..#", "#..##..#", "#.#  #..#", "##   #..#", "#     ##", "",
    };
    const picture_t *front = screen_picture();
    int r, c;

    for (r = 0; r < POINTER_H; r++) {
        for (c = 0; shape[r][c]; c++) {
            if (shape[r][c] != ' ') {
                picture_fill(front, g_x + c, g_y + r, 1, 1, shape[r][c] == '#' ? GROUND : TEXT);
            }
        }
    }
}

/* A part of what was drawn, onto the screen, with the pointer over it. */
static void show(int x, int y, int w, int h) {
    const picture_t *front = screen_picture();
    const int x1 = imin(x + w, g_back.w), y1 = imin(y + h, g_back.h);
    int i;

    x = imax(x, 0);
    y = imax(y, 0);
    if (x >= x1 || y >= y1) {
        return;
    }
    for (i = y; i < y1; i++) {
        memcpy(front->px + (size_t)i * (front->pitch / 4u) + x, g_back.px + (size_t)i * (g_back.pitch / 4u) + x,
               (size_t)(x1 - x) * 4u);
    }
    if (g_mice > 0 && g_x < x1 && g_x + POINTER_W > x && g_y < y1 && g_y + POINTER_H > y) {
        pointer();
    }
    screen_show(x, y, x1 - x, y1 - y);
}

static int left(void) { return (g_back.w - CARD_W) / 2; }
static int top(void) { return picture_top(&g_back); }

static void card(const char *title) {
    const int x = left(), y = top();

    picture_ground(&g_back);
    picture_fill(&g_back, x, y, CARD_W, CARD_H, EDGE);
    picture_fill(&g_back, x + 1, y + 1, CARD_W - 2, CARD_H - 2, CARD);
    picture_fill(&g_back, x, y, CARD_W, 3, CYAN);
    picture_words(&g_back, x + PAD, y + 18, 2, title, TEXT);
}

/* ---- a page's places ------------------------------------------------------------- */

static int lines_of(const char *s) {
    int n = s && *s ? 1 : 0;

    for (; s && *s; s++) {
        n += *s == '\n' && s[1];
    }
    return n;
}

static int body(const window_page_t *p) {
    const int n = lines_of(p->text);

    return top() + 64 + (n > 0 ? n * LINE_H + 12 : 0);
}

static int rows(const window_page_t *p) {
    return imin(p->choices, (top() + CARD_H - 92 - body(p)) / ROW_H);
}

static int field_y(const window_page_t *p, int n) { return body(p) + n * FIELD_STEP + 20; }
static int first_field(const window_page_t *p) { return p->choices > 0; }
static int next_at(const window_page_t *p) { return first_field(p) + p->fields; }
static int stops(const window_page_t *p) { return next_at(p) + 1 + (p->back != 0); }
static int button_y(void) { return top() + CARD_H - 56; }
static int button_w(const char *s) { return (int)strlen(s) * 16 + 40; }
static int next_x(const window_page_t *p) { return left() + CARD_W - PAD - button_w(p->next); }

/* ---- drawing it ------------------------------------------------------------------- */

static void button(int x, const char *s, int on) {
    const int w = button_w(s), y = button_y();

    picture_fill(&g_back, x, y, w, BUTTON_H, on ? CYAN : EDGE);
    picture_fill(&g_back, x + 2, y + 2, w - 4, BUTTON_H - 4, on ? CYAN : GROUND);
    picture_words(&g_back, x + 20, y + 4, 2, s, on ? GROUND : TEXT);
}

static size_t characters(const char *s) {
    size_t n = 0;

    for (; *s; s++) {
        n += ((unsigned char)*s & 0xC0u) != 0x80u;
    }
    return n;
}

/* At most `cells` of a line, which has no end of its own. */
static void words(int x, int y, int scale, const char *s, size_t cells, uint32_t colour) {
    size_t i;

    for (i = 0; i < cells && s[i] && s[i] != '\n'; i++) {
        picture_glyph(&g_back, x + (int)i * 8 * scale, y, scale, (unsigned char)s[i] < 0x80 ? (unsigned char)s[i] : '?',
                      colour);
    }
}

static void field(const window_page_t *p, int n) {
    const window_field_t *f = &p->field[n];
    const int x = left() + PAD, y = field_y(p, n), on = g_focus == first_field(p) + n;
    const size_t cells = (INNER - 32) / 16;
    size_t len = f->secret ? characters(f->value) : strlen(f->value), skip = len > cells ? len - cells : 0, i;

    picture_words(&g_back, x, y - 20, 1, f->label, on ? TEXT : DIM);
    picture_fill(&g_back, x, y, INNER, FIELD_H, on ? CYAN : EDGE);
    picture_fill(&g_back, x + 2, y + 2, INNER - 4, FIELD_H - 4, GROUND);
    len -= skip;
    if (f->secret) {
        for (i = 0; i < len; i++) {
            picture_fill(&g_back, x + 15 + (int)i * 16, y + 17, 10, 10, TEXT);
        }
    } else {
        words(x + 12, y + 6, 2, f->value + skip, cells, TEXT);
    }
    if (on) {
        picture_fill(&g_back, x + 12 + (int)len * 16, y + 8, 3, 28, CYAN);
    }
}

static void choices(const window_page_t *p) {
    const int x = left() + PAD, n = rows(p), on = g_focus == 0;
    int i;

    /* More than there is room for: the one picked is among those shown. */
    g_first_row = imin(imax(g_first_row, p->pick - n + 1), p->pick);
    for (i = 0; i < n; i++) {
        const int at = g_first_row + i, y = body(p) + i * ROW_H, is = at == p->pick;

        picture_fill(&g_back, x, y, INNER, ROW_H - 4, is && on ? CYAN : EDGE);
        picture_fill(&g_back, x + 2, y + 2, INNER - 4, ROW_H - 8, is ? EDGE : GROUND);
        picture_fill(&g_back, x + 12, y + 12, 12, 12, is ? CYAN : EDGE);
        words(x + 36, y + 2, 2, p->choice[at], (INNER - 44) / 16, is ? TEXT : DIM);
    }
}

static void draw(const window_page_t *p) {
    const int x = left() + PAD;
    const char *s;
    char of[32];
    int i;

    card(p->title);
    if (p->steps > 0) {
        snprintf(of, sizeof(of), "%d of %d", p->step, p->steps);
        picture_words(&g_back, left() + CARD_W - PAD - (int)strlen(of) * 8, top() + 26, 1, of, DIM);
    }
    for (i = 0, s = p->text; s && *s; i++) {
        words(x, top() + 64 + i * LINE_H, 1, s + (*s == '!'), INNER / 8, *s == '!' ? RED : TEXT);
        s = strchr(s, '\n');
        s = s ? s + 1 : 0;
    }
    if (p->choices > 0) {
        choices(p);
    }
    for (i = 0; i < p->fields; i++) {
        field(p, i);
    }
    if (p->wrong) {
        words(x, top() + CARD_H - 82, 1, p->wrong, INNER / 8, RED);
    }
    button(next_x(p), p->next, g_focus == next_at(p));
    if (p->back) {
        button(x, "Back", g_focus == next_at(p) + 1);
    } else if (p->text_key) {
        picture_words(&g_back, x, button_y() + 12, 1, "T: answer as text instead", DIM);
    }
    show(0, 0, g_back.w, g_back.h);
}

/* ---- the keys and the mouse ---------------------------------------------------------- */

static int key(void) {
    static int escape, after_cr;            /* a CR LF is one end of line (#314) */
    const int was_cr = after_cr;
    unsigned char c;
    const ssize_t r = read(0, &c, 1);

    if (r < 0 && errno == EINTR) {
        return K_NONE;
    }
    if (r <= 0) {
        return K_END;
    }
    after_cr = c == '\r';
    if (c == '\n' && was_cr) {
        return K_NONE;
    }
    /* An arrow is ESC [ and a letter: none of it is typed. */
    if (escape == 1) {
        escape = c == '[' || c == 'O' ? 2 : 0;
        return K_NONE;
    }
    if (escape == 2) {
        if (c < '@' || c > '~') {
            return K_NONE;
        }
        escape = 0;
        return c == 'A' ? K_UP : c == 'B' ? K_DOWN : c == 'Z' ? K_BACKWARD : K_NONE;
    }
    switch (c) {
        case 27:
            escape = 1;
            return K_NONE;
        case '\r':
        case '\n':
            return K_ENTER;
        case '\t':
            return K_FORWARD;
        case 8:
        case 127:
            return K_ERASE;
        case 21:
            return K_CLEAR;
        default:
            return c >= ' ' ? c : K_NONE;
    }
}

static void edit(window_field_t *f, int k) {
    size_t n = strlen(f->value);

    if (k == K_CLEAR) {
        explicit_bzero(f->value, f->cap);
    } else if (k == K_ERASE) {
        while (n > 0 && ((unsigned char)f->value[n - 1] & 0xC0u) == 0x80u) {
            f->value[--n] = 0;
        }
        if (n > 0) {
            f->value[n - 1] = 0;
        }
    } else if (k < K_NONE && n + 1 < f->cap) {
        f->value[n] = (char)k;
        f->value[n + 1] = 0;
    }
}

/* What a key does: an answer, or -1 while there is none. */
static int pressed(window_page_t *p, int k) {
    const int n = stops(p), next = next_at(p), listed = p->choices > 0 && g_focus == 0;
    const int f = g_focus - first_field(p);

    if (k == K_END) {
        return WINDOW_END;
    }
    if (p->text_key && (k == 't' || k == 'T')) {
        return WINDOW_TEXT;
    }
    if (k == K_ENTER || (k == ' ' && g_focus >= next)) {
        if (g_focus > next) {
            return WINDOW_BACK;
        }
        if (f >= 0 && f + 1 < p->fields) {
            g_focus++;                      /* the next of them, and then the button */
            return -1;
        }
        return WINDOW_NEXT;
    }
    if (listed && (k == K_UP || k == K_DOWN)) {
        p->pick = imin(imax(p->pick + (k == K_UP ? -1 : 1), 0), p->choices - 1);
    } else if (listed && k >= '1' && k <= '9' && k - '1' < p->choices) {
        p->pick = k - '1';
    } else if (k == K_FORWARD || k == K_DOWN) {
        g_focus = (g_focus + 1) % n;
    } else if (k == K_BACKWARD || k == K_UP) {
        g_focus = (g_focus + n - 1) % n;
    } else if (f >= 0 && f < p->fields) {
        edit(&p->field[f], k);
    }
    return -1;
}

static int in(int x, int y, int w, int h) {
    return g_x >= x && g_x < x + w && g_y >= y && g_y < y + h;
}

static int clicked(window_page_t *p) {
    const int x = left() + PAD;
    int i;

    for (i = 0; i < rows(p); i++) {
        if (in(x, body(p) + i * ROW_H, INNER, ROW_H - 4)) {
            p->pick = g_first_row + i;
            g_focus = 0;
        }
    }
    for (i = 0; i < p->fields; i++) {
        if (in(x, field_y(p, i), INNER, FIELD_H)) {
            g_focus = first_field(p) + i;
        }
    }
    if (in(next_x(p), button_y(), button_w(p->next), BUTTON_H)) {
        return WINDOW_NEXT;
    }
    return p->back && in(x, button_y(), button_w("Back"), BUTTON_H) ? WINDOW_BACK : -1;
}

/* What mouse `m` did. 1 when its left button went down. */
static int moved(int m) {
    const int x = g_x, y = g_y;
    struct input_event e;
    ssize_t r;
    int down = 0;

    while (!down && (r = read(g_mouse[m], &e, sizeof(e))) == (ssize_t)sizeof(e)) {
        if (e.type == EV_REL && e.code == REL_X) {
            g_x = imin(imax(g_x + e.value, 0), g_back.w - 1);
        } else if (e.type == EV_REL && e.code == REL_Y) {
            g_y = imin(imax(g_y + e.value, 0), g_back.h - 1);
        } else if (e.type == EV_KEY && e.code == BTN_LEFT) {
            down = e.value == 1;
        }
    }
    if (!down && (r == 0 || (r < 0 && errno != EAGAIN && errno != EINTR))) {
        close(g_mouse[m]);                  /* gone: poll would say so for ever */
        g_mouse[m] = -1;
    }
    if (g_x != x || g_y != y) {
        show(x, y, POINTER_W, POINTER_H);
        show(g_x, g_y, POINTER_W, POINTER_H);
    }
    return down;
}

static void find_mice(void) {
    char path[64];
    int i;

    for (i = 0; i < 16 && g_mice < MICE; i++) {
        unsigned long types = 0;
        int fd;

        snprintf(path, sizeof(path), WINDOW_INPUT "/event%d", i);
        fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) {
            continue;
        }
#ifdef SETUP_TEST
        types = 1ul << EV_REL;              /* a pipe, which has no bits */
#else
        if (ioctl(fd, EVIOCGBIT(0, sizeof(types)), &types) < 0) {
            types = 0;
        }
#endif
        if (!(types & (1ul << EV_REL))) {
            close(fd);
            continue;
        }
        g_mouse[g_mice++] = fd;
    }
}

/* ---- what the installation calls --------------------------------------------------------- */

int window_open(void) {
    const picture_t *front;
    struct termios keys;

    if (!screen_open()) {
        return 0;
    }
    front = screen_picture();
    g_back = *front;
    g_back.pitch = (uint32_t)g_back.w * 4u;
    g_back.px = g_back.w >= 800 && g_back.h >= 600 ? malloc((size_t)g_back.pitch * (size_t)g_back.h) : 0;
    if (!g_back.px) {
        screen_close();
        return 0;
    }
    g_x = g_back.w / 2;
    g_y = g_back.h - 60;
    g_mice = 0;
    find_mice();
    g_raw = tcgetattr(0, &g_was) == 0;
    if (g_raw) {
        keys = g_was;
        keys.c_lflag &= ~(tcflag_t)(ICANON | ECHO | ECHOE | ECHOK | ECHONL | ISIG | IEXTEN);
        keys.c_cc[VMIN] = 1;
        keys.c_cc[VTIME] = 0;
        (void)tcsetattr(0, TCSANOW, &keys);
    }
    return 1;
}

void window_close(void) {
    int i;

    for (i = 0; i < g_mice; i++) {
        if (g_mouse[i] >= 0) {
            close(g_mouse[i]);
        }
    }
    g_mice = 0;
    if (g_raw) {
        (void)tcsetattr(0, TCSANOW, &g_was);
        g_raw = 0;
    }
    free(g_back.px);
    g_back.px = 0;
    screen_close();
}

int window_page(window_page_t *p) {
    struct pollfd fds[MICE + 1];
    char said[256];
    int answer = -1, i;

    g_focus = g_first_row = 0;
    if (g_stale) {                          /* typed while it was busy, at nothing */
        (void)tcflush(0, TCIFLUSH);
        g_stale = 0;
    }
    draw(p);
    /* In one write: on the serial line it is then one line. */
    snprintf(said, sizeof(said), "[%s]\n", p->title);
    ask_say(said);
    if (p->wrong) {
        snprintf(said, sizeof(said), "%s\n", p->wrong);
        ask_say(said);
    }
    if (p->text_key) {
        ask_say("It is on the screen. Press T to answer as text instead.\n");
    }
    while (answer < 0) {
        fds[0] = (struct pollfd){.fd = 0, .events = POLLIN};
        for (i = 0; i < g_mice; i++) {
            fds[i + 1] = (struct pollfd){.fd = g_mouse[i], .events = POLLIN};
        }
        if (poll(fds, (nfds_t)g_mice + 1u, -1) < 0) {
            if (errno != EINTR) {
                return WINDOW_END;
            }
            continue;
        }
        for (i = 0; i < g_mice && answer < 0; i++) {
            if (fds[i + 1].revents && moved(i)) {
                answer = clicked(p);
                draw(p);
            }
        }
        if (fds[0].revents && answer < 0) {
            answer = pressed(p, key());
            draw(p);
        }
    }
    return answer;
}

void window_progress(const char *title, const char *const *step, int steps, int at, int percent) {
    const int x = left() + PAD, y = top() + 72;
    char said[96];
    int i;

    if (percent < 0) {
        snprintf(said, sizeof(said), "%s\n", step[at]);
        ask_say(said);
    }
    g_stale = 1;
    card(title);
    for (i = 0; i < steps; i++) {
        picture_fill(&g_back, x, y + i * 32 + 2, 12, 12, i < at ? CYAN : i == at ? PINK : EDGE);
        picture_words(&g_back, x + 28, y + i * 32, 1, step[i], i == at ? TEXT : DIM);
    }
    if (percent >= 0) {
        picture_fill(&g_back, x, y + 220, INNER, 16, EDGE);
        picture_fill(&g_back, x, y + 220, INNER * imin(percent, 100) / 100, 16, CYAN);
    }
    show(0, 0, g_back.w, g_back.h);
}
