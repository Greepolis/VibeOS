/* SPDX-License-Identifier: GPL-3.0-or-later */
/* A Wayland client that shows a known pattern (phase DE1 of
 * docs/ui-design/desktop-environments.md): one window, four quarters of one colour
 * each, at the size the compositor gives it. Somebody outside reads them back from
 * the screen.
 *
 * It speaks the protocol itself, over the socket, with no library: what it needs is
 * nine objects and a dozen messages, and a client that shares libwayland with the
 * compositor would share its mistakes. It says "WL_SHOWN" when the compositor has
 * said the frame was shown, then answers pings for as many seconds as it is told
 * (default 6), and ends with "WL_OK". */

#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

enum { DISPLAY = 1, REGISTRY, COMPOSITOR, SHM, WM_BASE, DECORATIONS, SURFACE, XDG_SURFACE, TOPLEVEL, DECORATION, POOL, BUFFER, FRAME };

static int g_sock;
static uint32_t g_msg[256], g_len;                 /* the message being built, in words */
static uint8_t g_in[16384];
static size_t g_have;
static uint32_t g_w = 640, g_h = 480, g_serial;
static uint32_t g_name[SURFACE];                    /* what the registry calls each global */
static int g_there, g_configured, g_shown, g_closed;

static void say(const char *what, long a, long b) {
    char line[160];
    int n = snprintf(line, sizeof(line), "%s %ld %ld\n", what, a, b);

    (void)!write(1, line, (size_t)n);
}

static void die(const char *what) {
    char line[256];
    int n = snprintf(line, sizeof(line), "WL_FAIL: %s (errno %d)\n", what, errno);

    (void)!write(1, line, (size_t)n);
    exit(1);
}

static void begin(uint32_t object, uint32_t op) {
    g_msg[0] = object;
    g_msg[1] = op;
    g_len = 2;
}

static void u32(uint32_t v) {
    g_msg[g_len++] = v;
}

static void str(const char *s) {
    uint32_t n = (uint32_t)strlen(s) + 1u;

    u32(n);
    g_msg[g_len + (n - 1u) / 4u] = 0;
    memcpy(&g_msg[g_len], s, n);
    g_len += (n + 3u) / 4u;
}

/* The message, with a descriptor beside it when `fd` is one. */
static void send_msg(int fd) {
    struct iovec iov = {.iov_base = g_msg, .iov_len = g_len * 4u};
    union { char b[CMSG_SPACE(sizeof(int))]; struct cmsghdr h; } c = {0};
    struct msghdr m = {.msg_iov = &iov, .msg_iovlen = 1};

    g_msg[1] |= g_len * 4u << 16;
    if (fd >= 0) {
        m.msg_control = c.b;
        m.msg_controllen = sizeof(c.b);
        c.h.cmsg_level = SOL_SOCKET;
        c.h.cmsg_type = SCM_RIGHTS;
        c.h.cmsg_len = CMSG_LEN(sizeof(int));
        memcpy(CMSG_DATA(&c.h), &fd, sizeof(fd));
    }
    if (sendmsg(g_sock, &m, MSG_NOSIGNAL) != (ssize_t)iov.iov_len) {
        die("the compositor takes no message");
    }
}

/* In the order of the numbers: a new object takes the next one. */
static void bind_global(const char *iface, uint32_t id) {
    begin(REGISTRY, 0);
    u32(g_name[id]);
    str(iface);
    u32(1);
    u32(id);
    send_msg(-1);
}

static void event(uint32_t object, uint32_t op, const uint32_t *a, uint32_t bytes) {
    const char *text = (const char *)&a[2];

    if (object == DISPLAY && op == 0 && bytes >= 12u) {
        char line[200];

        snprintf(line, sizeof(line), "object %u, error %u: %.*s", a[0], a[1], (int)(bytes - 12u), (const char *)&a[3]);
        die(line);
    } else if (object == REGISTRY && op == 0) {
        const uint32_t id = strcmp(text, "wl_compositor") == 0 ? COMPOSITOR
                            : strcmp(text, "wl_shm") == 0      ? SHM
                            : strcmp(text, "xdg_wm_base") == 0 ? WM_BASE
                            : strcmp(text, "zxdg_decoration_manager_v1") == 0 ? DECORATIONS : 0u;

        if (id != 0u) {
            g_name[id] = a[0];
            g_there |= 1 << id;
        }
    } else if (object == WM_BASE && op == 0) {     /* ping */
        begin(WM_BASE, 3);
        u32(a[0]);
        send_msg(-1);
    } else if (object == TOPLEVEL && op == 0) {
        if (a[0] != 0u && a[1] != 0u) {
            g_w = a[0];
            g_h = a[1];
        }
    } else if (object == TOPLEVEL && op == 1) {
        g_closed = 1;
    } else if (object == XDG_SURFACE && op == 0) {
        g_serial = a[0];
        g_configured = 1;
    } else if (object == FRAME && op == 0) {
        g_shown = 1;
    }
}

/* What comes within `ms`; 0 when nothing did. */
static int pump(int ms) {
    struct pollfd p = {.fd = g_sock, .events = POLLIN};
    size_t at = 0;
    ssize_t n;

    if (poll(&p, 1, ms) <= 0) {
        return 0;
    }
    n = read(g_sock, g_in + g_have, sizeof(g_in) - g_have);
    if (n <= 0) {
        die("the compositor went away");
    }
    g_have += (size_t)n;
    while (g_have - at >= 8u) {
        uint32_t h[2], body[1024];
        uint32_t size;

        memcpy(h, g_in + at, 8);
        size = h[1] >> 16;
        if (size < 8u || size > sizeof(body)) {
            die("a message of no size");
        }
        if (g_have - at < size) {
            break;
        }
        memset(body, 0, sizeof(body));
        memcpy(body, g_in + at + 8, size - 8u);
        event(h[0], h[1] & 0xFFFFu, body, size - 8u);
        at += size;
    }
    memmove(g_in, g_in + at, g_have - at);
    g_have -= at;
    return 1;
}

static void wait_for(const int *flag, int want, const char *what) {
    int i;

    for (i = 0; i < 100 && (*flag & want) != want; i++) {
        (void)pump(200);
    }
    if ((*flag & want) != want) {
        die(what);
    }
}

static void draw(void) {
    static const uint32_t colour[4] = {0xFF0000u, 0x00FF00u, 0x0000FFu, 0xFFFF00u};
    const uint32_t size = g_w * g_h * 4u;
    uint32_t x, y, *px;
    int fd = memfd_create("pattern", MFD_CLOEXEC);

    if (fd < 0 || ftruncate(fd, size) != 0 ||
        (px = mmap(0, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0)) == MAP_FAILED) {
        die("memory to draw in");
    }
    for (y = 0; y < g_h; y++) {
        for (x = 0; x < g_w; x++) {
            px[y * g_w + x] = colour[(y >= g_h / 2u) * 2u + (x >= g_w / 2u)];
        }
    }
    begin(SHM, 0);
    u32(POOL);
    u32(size);
    send_msg(fd);
    begin(POOL, 0);
    u32(BUFFER);
    u32(0);
    u32(g_w);
    u32(g_h);
    u32(g_w * 4u);
    u32(1);                                        /* XRGB8888 */
    send_msg(-1);
    begin(SURFACE, 1);                             /* attach */
    u32(BUFFER);
    u32(0);
    u32(0);
    send_msg(-1);
    begin(SURFACE, 2);                             /* damage */
    u32(0);
    u32(0);
    u32(g_w);
    u32(g_h);
    send_msg(-1);
    begin(SURFACE, 3);                             /* say when it was shown */
    u32(FRAME);
    send_msg(-1);
    begin(SURFACE, 6);                             /* commit */
    send_msg(-1);
    close(fd);
}

int main(int argc, char **argv) {
    const char *dir = getenv("XDG_RUNTIME_DIR"), *name = getenv("WAYLAND_DISPLAY");
    struct sockaddr_un to = {.sun_family = AF_UNIX};
    const time_t stay = argc > 1 ? atoi(argv[1]) : 6;
    time_t end;

    if (!dir || !name || snprintf(to.sun_path, sizeof(to.sun_path), "%s/%s", dir, name) >= (int)sizeof(to.sun_path)) {
        die("no display named");
    }
    g_sock = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (g_sock < 0 || connect(g_sock, (struct sockaddr *)&to, sizeof(to)) != 0) {
        die("no compositor");
    }
    begin(DISPLAY, 1);
    u32(REGISTRY);
    send_msg(-1);
    wait_for(&g_there, 1 << COMPOSITOR | 1 << SHM | 1 << WM_BASE | 1 << DECORATIONS,
             "a compositor without wl_shm, xdg_wm_base or decorations");
    bind_global("wl_compositor", COMPOSITOR);
    bind_global("wl_shm", SHM);
    bind_global("xdg_wm_base", WM_BASE);
    bind_global("zxdg_decoration_manager_v1", DECORATIONS);
    begin(COMPOSITOR, 0);
    u32(SURFACE);
    send_msg(-1);
    begin(WM_BASE, 2);
    u32(XDG_SURFACE);
    u32(SURFACE);
    send_msg(-1);
    begin(XDG_SURFACE, 1);
    u32(TOPLEVEL);
    send_msg(-1);
    begin(TOPLEVEL, 2);
    str("Giano OS");
    send_msg(-1);
    begin(DECORATIONS, 1);
    u32(DECORATION);
    u32(TOPLEVEL);
    send_msg(-1);
    begin(DECORATION, 1);                          /* the compositor draws the title */
    u32(2);
    send_msg(-1);
    begin(SURFACE, 6);
    send_msg(-1);
    wait_for(&g_configured, 1, "the window was never given a size");
    begin(XDG_SURFACE, 4);
    u32(g_serial);
    send_msg(-1);
    draw();
    wait_for(&g_shown, 1, "the frame was never shown");
    say("WL_SHOWN", (long)g_w, (long)g_h);
    for (end = time(0) + stay; time(0) < end && !g_closed;) {
        (void)pump(200);
    }
    say("WL_OK", (long)g_w, (long)g_h);
    return 0;
}
