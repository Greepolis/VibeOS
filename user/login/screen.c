/* SPDX-License-Identifier: GPL-3.0-or-later */
/* login's screen: one framebuffer of /dev/dri/card0 and the console's own font. It asks
 * and nothing else; who may log in is login's to say. The keys are the terminal's, so
 * the keyboard's layout is the console's. */
#define _GNU_SOURCE 1

#include "screen.h"

#include <drm/drm.h>
#include <drm/drm_mode.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#include "ask.h"
#include "picture.h"

#define CARD_W 560
#define CARD_H 330
#define PAD 32
#define FIELD_H 48
#define CELLS 29           /* of a field, at twice the font's size */

static int g_card = -1, g_active;
static picture_t g_pic;
static uint32_t g_fb;
static uint64_t g_size;
static char g_first[64];        /* what the first field holds while the second is asked, */
static size_t g_first_dots;     /* or how many dots: never a secret itself */

/* What was drawn, onto the screen. */
static void show(int x, int y, int w, int h) {
    struct drm_clip_rect r = {.x1 = (unsigned short)x, .y1 = (unsigned short)y, .x2 = (unsigned short)(x + w),
                              .y2 = (unsigned short)(y + h)};
    struct drm_mode_fb_dirty_cmd d = {.fb_id = g_fb, .num_clips = 1, .clips_ptr = (uintptr_t)&r};

    (void)ioctl(g_card, DRM_IOCTL_MODE_DIRTYFB, &d);
}

const picture_t *screen_picture(void) {
    return &g_pic;
}

void screen_show(int x, int y, int w, int h) {
    show(x, y, w, h);
}

static int left(void) {
    return (g_pic.w - CARD_W) / 2;
}

static int top(void) {
    return picture_top(&g_pic);
}

static int field_y(int n) {
    return top() + 64 + n * 104;
}

void screen_close(void) {
    if (g_pic.px) {
        (void)munmap(g_pic.px, g_size);
        g_pic.px = 0;
    }
    if (g_card >= 0) {
        close(g_card);          /* its framebuffer goes with it, and the console is back */
        g_card = -1;
    }
}

/* The first connector there is, its first mode and a CRTC: the kernel has one of each. */
static int take(void) {
    uint32_t crtcs[8], cons[8], encs[8];
    struct drm_mode_modeinfo modes[64];
    struct drm_mode_card_res res = {.crtc_id_ptr = (uintptr_t)crtcs, .connector_id_ptr = (uintptr_t)cons,
                                    .encoder_id_ptr = (uintptr_t)encs, .count_crtcs = 8, .count_connectors = 8,
                                    .count_encoders = 8};
    struct drm_mode_get_connector con = {.modes_ptr = (uintptr_t)modes, .count_modes = 64};
    struct drm_mode_create_dumb c = {.bpp = 32};
    struct drm_mode_map_dumb m = {0};
    struct drm_mode_fb_cmd f = {.bpp = 32, .depth = 24};
    struct drm_mode_crtc crtc = {0};
    void *px;

    if (ioctl(g_card, DRM_IOCTL_MODE_GETRESOURCES, &res) != 0 || res.count_crtcs < 1 || res.count_connectors < 1) {
        return 0;
    }
    con.connector_id = cons[0];
    if (ioctl(g_card, DRM_IOCTL_MODE_GETCONNECTOR, &con) != 0 || con.count_modes < 1 || con.count_modes > 64) {
        return 0;
    }
    g_pic.w = modes[0].hdisplay;
    g_pic.h = modes[0].vdisplay;
    if (g_pic.w < 640 || g_pic.h < 480) {
        return 0;               /* no room for the card */
    }
    c.width = f.width = (uint32_t)g_pic.w;
    c.height = f.height = (uint32_t)g_pic.h;
    if (ioctl(g_card, DRM_IOCTL_MODE_CREATE_DUMB, &c) != 0) {
        return 0;
    }
    m.handle = f.handle = c.handle;
    f.pitch = g_pic.pitch = c.pitch;
    if (ioctl(g_card, DRM_IOCTL_MODE_MAP_DUMB, &m) != 0) {
        return 0;
    }
    px = mmap(0, c.size, PROT_READ | PROT_WRITE, MAP_SHARED, g_card, (off_t)m.offset);
    if (px == MAP_FAILED) {
        return 0;
    }
    g_pic.px = px;
    g_size = c.size;
    picture_fill(&g_pic, 0, 0, g_pic.w, g_pic.h, GROUND);
    if (ioctl(g_card, DRM_IOCTL_MODE_ADDFB, &f) != 0) {
        return 0;
    }
    g_fb = f.fb_id;
    crtc.crtc_id = crtcs[0];
    crtc.fb_id = g_fb;
    crtc.set_connectors_ptr = (uintptr_t)cons;
    crtc.count_connectors = 1;
    crtc.mode = modes[0];
    crtc.mode_valid = 1;
    return ioctl(g_card, DRM_IOCTL_MODE_SETCRTC, &crtc) == 0;
}

int screen_open(void) {
    const struct timespec tenth = {.tv_nsec = 100000000};
    int i;

    screen_close();
    g_card = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
    if (g_card < 0) {
        return 0;
    }
    /* The last session's compositor may still be going. */
    for (i = 0; ioctl(g_card, DRM_IOCTL_SET_MASTER, 0) != 0; i++) {
        if (i == 30) {
            screen_close();
            return 0;
        }
        (void)nanosleep(&tenth, 0);
    }
    if (!take()) {
        screen_close();
        return 0;
    }
    return 1;
}

/* A field and what is in it: its last cells, where it is longer than they are. */
static void field(int n, const char *value, size_t dots) {
    const int x = left() + PAD, y = field_y(n), w = CARD_W - 2 * PAD;
    const int on = n == g_active;
    size_t len = value ? strlen(value) : dots, i;

    picture_fill(&g_pic, x, y, w, FIELD_H, on ? CYAN : EDGE);
    picture_fill(&g_pic, x + 2, y + 2, w - 4, FIELD_H - 4, GROUND);
    if (len > CELLS - 1) {
        value = value ? value + (len - (CELLS - 1)) : 0;
        len = CELLS - 1;
    }
    for (i = 0; i < len; i++) {
        const int at = x + 12 + (int)i * 16;

        if (value) {
            picture_glyph(&g_pic, at, y + 8, 2, (unsigned char)value[i] < 0x80 ? (unsigned char)value[i] : '?', TEXT);
        } else {
            picture_fill(&g_pic, at + 3, y + 19, 10, 10, TEXT);
        }
    }
    if (on) {
        picture_fill(&g_pic, x + 12 + (int)len * 16, y + 10, 3, 28, CYAN);
    }
    show(x, y, w, FIELD_H);
}

void screen_message(const char *message) {
    const int x = left() + PAD, y = top() + CARD_H - 34;

    picture_fill(&g_pic, x, y, CARD_W - 2 * PAD, 16, CARD);
    picture_words(&g_pic, x, y, 1, message ? message : "", RED);
    show(x, y, CARD_W - 2 * PAD, 16);
}

void screen_form(const char *title, const char *label0, const char *label1, const char *message) {
    const int x = left(), y = top();

    picture_ground(&g_pic);
    picture_fill(&g_pic, x, y, CARD_W, CARD_H, EDGE);
    picture_fill(&g_pic, x + 1, y + 1, CARD_W - 2, CARD_H - 2, CARD);
    picture_fill(&g_pic, x, y, CARD_W, 3, CYAN);
    picture_words(&g_pic, x + PAD, y + 14, 1, title, DIM);
    picture_words(&g_pic, x + PAD, field_y(0) - 20, 1, label0, TEXT);
    picture_words(&g_pic, x + PAD, field_y(1) - 20, 1, label1, TEXT);
    g_active = 0;
    field(0, "", 0);
    field(1, "", 0);
    screen_message(message);
    show(0, 0, g_pic.w, g_pic.h);
}

/* Characters, not bytes: one dot a key, whatever the key is. */
static size_t characters(const char *s) {
    size_t n = 0;

    for (; *s; s++) {
        n += ((unsigned char)*s & 0xC0u) != 0x80u;
    }
    return n;
}

int screen_ask(int n, const char *prompt, int secret, char *buf, size_t cap) {
    static int after_cr;                  /* a CR LF is one end of line (#314) */
    static int back;                      /* come from the second field: what the first held stays */
    struct termios keys, was;
    const int have = tcgetattr(0, &was) == 0;
    size_t len = 0;
    int escape = 0, ok = 0;

    g_active = n;
    if (n == 0 && back) {
        len = strlen(buf);
    }
    back = 0;
    buf[len] = 0;
    if (n == 0) {
        g_first[0] = 0;
        g_first_dots = 0;
    } else {
        field(0, g_first_dots ? 0 : g_first, g_first_dots);
    }
    field(n, secret ? 0 : buf, characters(buf));
    /* The keys one at a time and the echo off, and then the prompt (ask_password). */
    if (have) {
        keys = was;
        keys.c_lflag &= ~(tcflag_t)(ICANON | ECHO | ECHOE | ECHOK | ECHONL | ISIG | IEXTEN);
        keys.c_cc[VMIN] = 1;
        keys.c_cc[VTIME] = 0;
        (void)tcsetattr(0, TCSAFLUSH, &keys);
    }
    ask_say(prompt);
    for (;;) {
        char c;
        const ssize_t r = read(0, &c, 1);

        if (r < 0 && errno == EINTR) {
            continue;
        }
        if (r <= 0 || (c == 4 && len == 0)) {
            break;
        }
        if (c == '\n' && after_cr) {
            after_cr = 0;
            continue;
        }
        after_cr = c == '\r';
        if (c == '\n' || c == '\r') {
            ok = 1;
            break;
        }
        /* An arrow is ESC [ and a letter: none of it is typed. */
        if (escape) {
            escape = escape == 1 ? (c == '[' || c == 'O' ? 2 : 0) : (c >= '@' && c <= '~' ? 0 : 2);
            continue;
        }
        if (c == 27) {
            escape = 1;
            continue;
        }
        /* Tab goes to the other field. It was typed into the name, which then was
         * nobody's. */
        if (c == '\t') {
            if (n == 0 && len == 0) {
                continue;
            }
            ok = 1;
            if (n != 0) {
                back = 1;
                ok = 2;
                explicit_bzero(buf, cap);
            }
            break;
        }
        if (c == 8 || c == 127) {
            while (len > 0 && ((unsigned char)buf[len - 1] & 0xC0u) == 0x80u) {
                len--;
            }
            len -= len > 0;
        } else if (c == 21) {
            len = 0;
        } else if ((unsigned char)c >= ' ' && len + 1 < cap) {
            buf[len++] = c;
            if (!secret) {
                (void)!write(1, &c, 1);
            }
        }
        buf[len] = 0;
        field(n, secret ? 0 : buf, characters(buf));
    }
    if (n == 0 && secret) {
        g_first_dots = characters(buf);
    } else if (n == 0) {
        (void)snprintf(g_first, sizeof(g_first), "%s", buf);
    }
    ask_say("\n");
    if (have) {
        (void)tcsetattr(0, TCSANOW, &was);
    }
    return ok;
}

void screen_loading(int until) {
    struct pollfd p = {.fd = until, .events = POLLIN};
    struct drm_mode_card_res res = {0};
    uint32_t crtcs[8];

    picture_loading(&g_pic);
    show(0, 0, g_pic.w, g_pic.h);
    /* The desktop can take the screen from here on, and this draws no more: only who
     * holds it may. */
    (void)ioctl(g_card, DRM_IOCTL_DROP_MASTER, 0);
    res.crtc_id_ptr = (uintptr_t)crtcs;
    res.count_crtcs = 8;
    if (ioctl(g_card, DRM_IOCTL_MODE_GETRESOURCES, &res) != 0 || res.count_crtcs < 1) {
        return;
    }
    while (poll(&p, 1, 100) == 0) {
        struct drm_mode_crtc c = {.crtc_id = crtcs[0]};

        if (ioctl(g_card, DRM_IOCTL_MODE_GETCRTC, &c) != 0 || c.fb_id != g_fb) {
            return;                      /* the desktop has it */
        }
    }
}
