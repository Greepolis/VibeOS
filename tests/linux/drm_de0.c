/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The screen, the keyboard and the mouse as a compositor takes them (phase DE0 of
 * docs/ui-design/desktop-environments.md): set a mode, show two dumb buffers, read a
 * key and a pointer move.
 *
 * Written against Linux's headers and nothing of this project's, so that the same
 * binary runs on Linux. It says what it did on lines of its own ("DE0_SHOWN 1") and
 * somebody outside looks at the screen and answers with a key; in the boot gate that
 * is QEMU's monitor (drive_screen in scripts/qemu-cli-smoke-linux.py). The keyboard is
 * grabbed, so the answer does not reach the console's reader. DE0_OK only if every
 * check held.
 *
 * The second buffer is made at another open of the card, drawn in through a
 * descriptor of it and handed over (PRIME), as wlroots does with every one of its. */

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <drm/drm.h>
#include <drm/drm_mode.h>
#include <linux/input.h>

#define WAIT_MS 30000

struct buffer {
    uint32_t fb, pitch, handle;
    uint64_t size;
    uint32_t *px;
};

static uint32_t g_w, g_h;

/* One write a line: other programs write to the same console. */
static void say(const char *what, long a) {
    char line[160];
    int n = snprintf(line, sizeof(line), "%s %ld\n", what, a);

    (void)!write(1, line, (size_t)n);
}

static int fail(const char *what) {
    char line[160];
    int n = snprintf(line, sizeof(line), "DE0_FAIL: %s (errno %d)\n", what, errno);

    (void)!write(1, line, (size_t)n);
    return 1;
}

static int has_bit(const unsigned char *bits, unsigned n) {
    return (bits[n / 8] >> (n % 8)) & 1;
}

/* The first input device that sends `code` of `type`: names and numbers differ
 * from machine to machine. */
static int input_with(int type, unsigned code) {
    int i;

    for (i = 0; i < 32; i++) {
        unsigned char bits[KEY_MAX / 8 + 1] = {0};
        char path[32];
        int fd;

        snprintf(path, sizeof(path), "/dev/input/event%d", i);
        fd = open(path, O_RDONLY | O_NONBLOCK);
        if (fd < 0) {
            continue;
        }
        if (ioctl(fd, EVIOCGBIT(type, sizeof(bits)), bits) >= 0 && has_bit(bits, code)) {
            return fd;
        }
        close(fd);
    }
    return -1;
}

/* A buffer made at `maker` as `card`'s: its descriptor mapped, its handle there, and
 * nothing left of it at the maker. */
static int hand_over(int maker, int card, struct buffer *b) {
    struct drm_prime_handle p = {.handle = b->handle, .flags = DRM_CLOEXEC | DRM_RDWR};
    struct drm_mode_destroy_dumb d = {.handle = b->handle};

    if (ioctl(maker, DRM_IOCTL_PRIME_HANDLE_TO_FD, &p) != 0) {
        return -1;
    }
    b->px = mmap(0, b->size, PROT_READ | PROT_WRITE, MAP_SHARED, p.fd, 0);
    if (b->px == MAP_FAILED || ioctl(card, DRM_IOCTL_PRIME_FD_TO_HANDLE, &p) != 0 || close(p.fd) != 0 ||
        ioctl(maker, DRM_IOCTL_MODE_DESTROY_DUMB, &d) != 0) {
        return -1;
    }
    b->handle = p.handle;
    return 0;
}

static int make_buffer(int maker, int card, struct buffer *b) {
    struct drm_mode_create_dumb c = {.width = g_w, .height = g_h, .bpp = 32};
    struct drm_mode_map_dumb m = {0};
    struct drm_mode_fb_cmd f = {.width = g_w, .height = g_h, .bpp = 32, .depth = 24};

    if (ioctl(maker, DRM_IOCTL_MODE_CREATE_DUMB, &c) != 0) {
        return -1;
    }
    m.handle = b->handle = c.handle;
    f.pitch = b->pitch = c.pitch;
    b->size = c.size;
    if (maker != card) {
        if (hand_over(maker, card, b) != 0) {
            return -1;
        }
    } else {
        if (ioctl(card, DRM_IOCTL_MODE_MAP_DUMB, &m) != 0) {
            return -1;
        }
        b->px = mmap(0, c.size, PROT_READ | PROT_WRITE, MAP_SHARED, card, (off_t)m.offset);
    }
    f.handle = b->handle;
    if (b->px == MAP_FAILED || ioctl(card, DRM_IOCTL_MODE_ADDFB, &f) != 0) {
        return -1;
    }
    b->fb = f.fb_id;
    return 0;
}

/* Four quarters, each of one colour, the colours turned by `turn`: a wrong pitch, a
 * wrong pixel order and the other buffer all show in them. */
static void paint(const struct buffer *b, unsigned turn) {
    static const uint32_t colour[4] = {0xFF0000u, 0x00FF00u, 0x0000FFu, 0xFFFF00u};
    uint32_t x, y;

    for (y = 0; y < g_h; y++) {
        uint32_t *row = b->px + (uint64_t)y * (b->pitch / 4u);

        for (x = 0; x < g_w; x++) {
            row[x] = colour[((y >= g_h / 2u) * 2u + (x >= g_w / 2u) + turn) % 4u];
        }
    }
}

/* Reads until each of `want` (type, code) has come, for WAIT_MS at most. */
static int wait_events(int fd, const unsigned short (*want)[2], int n) {
    int seen = 0, i;

    while (seen != (1 << n) - 1) {
        struct pollfd p = {.fd = fd, .events = POLLIN};
        struct input_event e[16];
        ssize_t got;
        int k;

        if (poll(&p, 1, WAIT_MS) != 1) {
            return -1;
        }
        got = read(fd, e, sizeof(e));
        if (got < (ssize_t)sizeof(e[0]) || got % (ssize_t)sizeof(e[0]) != 0) {
            return -1;
        }
        for (i = 0; i < got / (ssize_t)sizeof(e[0]); i++) {
            for (k = 0; k < n; k++) {
                if (e[i].type == want[k][0] && e[i].code == want[k][1] && e[i].value != 0) {
                    seen |= 1 << k;
                }
            }
        }
    }
    return 0;
}

int main(void) {
    static const unsigned short key[1][2] = {{EV_KEY, KEY_A}};
    static const unsigned short pointer[3][2] = {{EV_REL, REL_X}, {EV_REL, REL_Y}, {EV_KEY, BTN_LEFT}};
    struct drm_mode_card_res res = {0};
    struct drm_mode_get_connector con = {0};
    struct drm_mode_modeinfo modes[64];
    struct drm_mode_crtc crtc = {0}, was = {0};
    struct drm_mode_crtc_page_flip flip = {0};
    struct drm_get_cap cap = {.capability = DRM_CAP_DUMB_BUFFER};
    struct drm_event_vblank ev;
    struct buffer b[2];
    struct pollfd p;
    uint32_t crtcs[8], cons[8], encs[8], i;
    int card = open("/dev/dri/card0", O_RDWR | O_CLOEXEC), other = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
    int kbd = input_with(EV_KEY, KEY_A), mouse = input_with(EV_REL, REL_X);

    if (card < 0 || other < 0) {
        return fail("/dev/dri/card0 does not open");
    }
    if (kbd < 0 || mouse < 0) {
        return fail("no keyboard or no mouse under /dev/input");
    }
    if (ioctl(card, DRM_IOCTL_GET_CAP, &cap) != 0 || cap.value != 1) {
        return fail("no dumb buffers");
    }
    res.crtc_id_ptr = (uintptr_t)crtcs;
    res.connector_id_ptr = (uintptr_t)cons;
    res.encoder_id_ptr = (uintptr_t)encs;
    res.count_crtcs = res.count_connectors = res.count_encoders = 8;
    if (ioctl(card, DRM_IOCTL_MODE_GETRESOURCES, &res) != 0 || res.count_crtcs == 0 || res.count_crtcs > 8 ||
        res.count_connectors == 0 || res.count_connectors > 8) {
        return fail("GETRESOURCES");
    }
    for (i = 0; i < res.count_connectors; i++) {
        memset(&con, 0, sizeof(con));
        con.connector_id = cons[i];
        con.count_modes = 64;
        con.modes_ptr = (uintptr_t)modes;
        if (ioctl(card, DRM_IOCTL_MODE_GETCONNECTOR, &con) == 0 && con.connection == 1 && con.count_modes != 0) {
            break;
        }
    }
    if (i == res.count_connectors) {
        return fail("no screen is connected");
    }
    g_w = modes[0].hdisplay;
    g_h = modes[0].vdisplay;
    was.crtc_id = crtcs[0];
    if (ioctl(card, DRM_IOCTL_MODE_GETCRTC, &was) != 0) {
        return fail("GETCRTC");
    }
    if (make_buffer(card, card, &b[0]) != 0 || make_buffer(other, card, &b[1]) != 0 || close(other) != 0) {
        return fail("two dumb buffers, each a framebuffer and mapped, one handed over");
    }
    paint(&b[0], 0);
    paint(&b[1], 1);
    if (ioctl(kbd, EVIOCGRAB, 1) != 0) {
        return fail("the keyboard is not to be had");
    }
    if (open("/dev/input/none", O_RDONLY) >= 0 || errno != ENOENT) {
        return fail("a device that is not there");
    }

    /* The first buffer, by setting the mode. */
    crtc.crtc_id = crtcs[0];
    crtc.fb_id = b[0].fb;
    crtc.set_connectors_ptr = (uintptr_t)&con.connector_id;
    crtc.count_connectors = 1;
    crtc.mode = modes[0];
    crtc.mode_valid = 1;
    if (ioctl(card, DRM_IOCTL_MODE_SETCRTC, &crtc) != 0) {
        return fail("SETCRTC");
    }
    say("DE0_SHOWN", 1);
    if (wait_events(kbd, key, 1) != 0) {
        return fail("the key never came");
    }

    /* The second, by a flip, whose event comes when it is on the screen. */
    flip.crtc_id = crtcs[0];
    flip.fb_id = b[1].fb;
    flip.flags = DRM_MODE_PAGE_FLIP_EVENT;
    flip.user_data = 0xDE0DE0DE0ull;
    p.fd = card;
    p.events = POLLIN;
    if (ioctl(card, DRM_IOCTL_MODE_PAGE_FLIP, &flip) != 0 || poll(&p, 1, WAIT_MS) != 1 ||
        read(card, &ev, sizeof(ev)) != (ssize_t)sizeof(ev) || ev.base.type != DRM_EVENT_FLIP_COMPLETE ||
        ev.user_data != flip.user_data) {
        return fail("a flip and its event");
    }
    say("DE0_SHOWN", 2);
    if (wait_events(mouse, pointer, 3) != 0) {
        return fail("the pointer never moved and clicked");
    }

    (void)ioctl(kbd, EVIOCGRAB, 0);
    for (i = 0; i < 2; i++) {
        struct drm_mode_destroy_dumb d = {.handle = b[i].handle};

        if (munmap(b[i].px, b[i].size) != 0 || ioctl(card, DRM_IOCTL_MODE_RMFB, &b[i].fb) != 0 ||
            ioctl(card, DRM_IOCTL_MODE_DESTROY_DUMB, &d) != 0) {
            return fail("giving a buffer back");
        }
    }
    close(card);
    say("DE0_OK: a mode, two buffers, a key and a pointer; screen", (long)g_w);
    return 0;
}
