/* SPDX-License-Identifier: GPL-3.0-or-later */
/* An X11 client with nothing under it (docs/ui-design/desktop-environments.md, DE2):
 * one window with a title and four coloured quarters, drawn by the X server.
 *
 *   x11_pattern [seconds]
 *
 * It speaks the protocol over the socket as wl_pattern.c speaks Wayland's, so what it
 * asks is what is written here. On Giano OS the server is Xwayland, which the
 * compositor starts when this connects. It says "X11_SHOWN" when the server has done
 * all it was asked after the window was first exposed, stays for the seconds given
 * (default 6), and ends with "X11_OK". */
#include <errno.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

enum { WIDTH = 480, HEIGHT = 320, EXPOSE = 12, STRING = 31, WM_NAME = 39 };

static int g_sock;

static void die(const char *what) {
    char line[200];
    int n = snprintf(line, sizeof(line), "X11_FAIL: %s (errno %d)\n", what, errno);

    (void)!write(1, line, (size_t)n);
    exit(1);
}

static void put(const void *data, size_t bytes) {
    const char *p = data;

    while (bytes != 0u) {
        ssize_t n = send(g_sock, p, bytes, MSG_NOSIGNAL);

        if (n <= 0) {
            die("the server takes no request");
        }
        p += n;
        bytes -= (size_t)n;
    }
}

static void get(void *data, size_t bytes) {
    char *p = data;

    while (bytes != 0u) {
        ssize_t n = read(g_sock, p, bytes);

        if (n <= 0) {
            die("the server went away");
        }
        p += n;
        bytes -= (size_t)n;
    }
}

/* A request: its number, the byte beside it, and its words. */
static void request(uint8_t op, uint8_t detail, const uint32_t *words, uint32_t count) {
    const uint32_t head = op | (uint32_t)detail << 8 | (count + 1u) << 16;

    put(&head, 4);
    put(words, 4u * count);
}

/* The next event or reply, of the kind asked for; an error is the end. */
static void wait_for(uint8_t kind) {
    uint8_t e[32];

    do {
        char what[64];

        get(e, sizeof(e));
        snprintf(what, sizeof(what), "error %u to request %u", e[1], e[10]);
        if (e[0] == 0u) {
            die(what);
        }
    } while ((e[0] & 0x7Fu) != kind);
}

int main(int argc, char **argv) {
    static const uint32_t colour[4] = {0xFF0000u, 0x00FF00u, 0x0000FFu, 0xFFFF00u};
    static const uint8_t hello[12] = {'l', 0, 11, 0};       /* little-endian, 11.0, no authority */
    static const char title[12] = "Giano X11";
    static uint32_t reply[16384];
    const char *display = getenv("DISPLAY");
    struct sockaddr_un to = {.sun_family = AF_UNIX};
    const time_t end = time(0) + (argc > 1 ? atoi(argv[1]) : 6);
    uint32_t base, root, i;
    uint8_t head[8];

    if (!display || display[0] != ':') {
        die("no display named");
    }
    snprintf(to.sun_path, sizeof(to.sun_path), "/tmp/.X11-unix/X%d", atoi(display + 1));
    g_sock = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (g_sock < 0 || connect(g_sock, (struct sockaddr *)&to, sizeof(to)) != 0) {
        die("no X server");
    }
    put(hello, sizeof(hello));
    get(head, sizeof(head));
    i = 4u * (head[6] | (uint32_t)head[7] << 8);
    if (i > sizeof(reply)) {
        die("a longer answer than there is room for");
    }
    get(reply, i);
    if (head[0] != 1u) {
        die("the server refused");
    }
    /* The vendor's name and the formats come before the first screen. */
    base = reply[1];
    i = 8u + ((reply[4] & 0xFFFFu) + 3u) / 4u + 2u * (reply[5] >> 8 & 0xFFu);
    if (i >= sizeof(reply) / 4u) {
        die("no screen");
    }
    root = reply[i];

    {   /* the window, which wants to hear when it has to be drawn */
        const uint32_t w[] = {base, root, 0, WIDTH | HEIGHT << 16, 1u << 16, 0, 1u << 1 | 1u << 11, 0, 1u << 15};
        const uint32_t name[] = {base, WM_NAME, STRING, 8, 9, 0, 0, 0};
        uint32_t n[8];

        memcpy(n, name, sizeof(n));
        memcpy(&n[5], title, 12);
        request(1, 0, w, 9);
        request(18, 0, n, 8);
        request(8, 0, &base, 1);
    }
    wait_for(EXPOSE);
    for (i = 0; i < 4u; i++) {
        const uint32_t gc[] = {base + 1u + i, base, 1u << 2, colour[i]};
        const uint32_t box[] = {base, base + 1u + i, (i % 2u) * (WIDTH / 2) | (i / 2u) * (HEIGHT / 2) << 16,
                                WIDTH / 2 | HEIGHT / 2 << 16};

        request(55, 0, gc, 4);
        request(70, 0, box, 4);
    }
    request(43, 0, 0, 0);                                    /* GetInputFocus: an answer, so all before it is done */
    wait_for(1);
    (void)!write(1, "X11_SHOWN\n", 10);
    while (time(0) < end) {
        struct pollfd p = {.fd = g_sock, .events = POLLIN};
        uint8_t e[32];

        if (poll(&p, 1, 200) > 0) {
            get(e, sizeof(e));
        }
    }
    (void)!write(1, "X11_OK\n", 7);
    return 0;
}
