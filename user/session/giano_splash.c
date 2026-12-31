/* SPDX-License-Identifier: GPL-3.0-or-later */
/* giano-splash (docs/ui-design/desktop-environments.md, DE3): that the desktop is
 * loading, between the compositor's first black frame and the desktop's own background.
 *
 * giano-session starts it beside a graphic session. It waits for the compositor's
 * socket, asks for a surface on the background layer (zwlr_layer_shell_v1) and draws
 * login's picture there with a bar that moves. The desktop's background comes later on
 * the same layer, and so in front. It ends when its frames are no longer shown, or
 * after two minutes, or with the session; and wherever it cannot be done, at once and
 * without a word: nobody needs it.
 *
 * It speaks the protocol itself, as tests/linux/wl_pattern.c does: the system's programs
 * are static and there is no library to link. */

#define _GNU_SOURCE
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

#include "../login/picture.h"

#define SOCKET_S 60         /* for the compositor's socket */
#define SHOW_S 120
#define HIDDEN_S 15         /* a frame not shown for this long is behind something */
#define BAR_W 320
#define BAR_H 6
#define RUNNER 120

enum { DISPLAY = 1, REGISTRY, COMPOSITOR, SHM, LAYERS, SURFACE, LAYER, POOL, BUFFER, FRAME };

static int g_sock = -1;
static uint32_t g_msg[64], g_len, g_name[SURFACE], g_serial;
static uint8_t g_in[8192];
static size_t g_have;
static int g_there, g_configured, g_shown;
static picture_t g_pic;

static long now(void) {
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (long)t.tv_sec;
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
    const uint32_t n = (uint32_t)strlen(s) + 1u;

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
        exit(0);
    }
}

static void bind_global(const char *iface, uint32_t id) {
    begin(REGISTRY, 0);
    u32(g_name[id]);
    str(iface);
    u32(1);
    u32(id);
    send_msg(-1);
}

static void event(uint32_t object, uint32_t op, const uint32_t *a) {
    if (object == DISPLAY && op == 0) {
        exit(0);                                   /* it takes none of this */
    } else if (object == DISPLAY && op == 1) {     /* a number that may be used again */
        g_shown |= a[0] == FRAME;
    } else if (object == REGISTRY && op == 0) {
        const char *name = (const char *)&a[2];
        const uint32_t id = strcmp(name, "wl_compositor") == 0         ? COMPOSITOR
                            : strcmp(name, "wl_shm") == 0              ? SHM
                            : strcmp(name, "zwlr_layer_shell_v1") == 0 ? LAYERS : 0u;

        if (id != 0u) {
            g_name[id] = a[0];
            g_there |= 1 << id;
        }
    } else if (object == LAYER && op == 0) {
        g_serial = a[0];
        if (!g_configured) {
            g_pic.w = (int)a[1];
            g_pic.h = (int)a[2];
        } else {                                   /* another size: this one is still drawn */
            begin(LAYER, 6);
            u32(g_serial);
            send_msg(-1);
        }
        g_configured = 1;
    } else if (object == LAYER && op == 1) {
        exit(0);
    }
}

/* What comes within `ms`. */
static void pump(int ms) {
    struct pollfd p = {.fd = g_sock, .events = POLLIN};
    size_t at = 0;
    ssize_t n;

    if (poll(&p, 1, ms) <= 0) {
        return;
    }
    n = read(g_sock, g_in + g_have, sizeof(g_in) - g_have);
    if (n <= 0) {
        exit(0);                                   /* the session is over */
    }
    g_have += (size_t)n;
    while (g_have - at >= 8u) {
        uint32_t h[2], body[1024], size;

        memcpy(h, g_in + at, 8);
        size = h[1] >> 16;
        if (size < 8u || size > sizeof(body) - 4u) {
            exit(0);
        }
        if (g_have - at < size) {
            break;
        }
        memset(body, 0, sizeof(body));
        memcpy(body, g_in + at + 8, size - 8u);
        event(h[0], h[1] & 0xFFFFu, body);
        at += size;
    }
    memmove(g_in, g_in + at, g_have - at);
    g_have -= at;
}

static void wait_for(const int *flag, int want) {
    const long end = now() + 30;

    while ((*flag & want) != want) {
        if (now() > end) {
            exit(0);
        }
        pump(200);
    }
}

/* The compositor's socket is the first of its names that answers: one the last session
 * left refuses. */
static void find(void) {
    const char *dir = getenv("XDG_RUNTIME_DIR");
    const struct timespec fifth = {.tv_nsec = 200000000};
    const long end = now() + SOCKET_S;

    while (dir && now() < end) {
        int i;

        for (i = 0; i < 4; i++) {
            struct sockaddr_un to = {.sun_family = AF_UNIX};

            if (snprintf(to.sun_path, sizeof(to.sun_path), "%s/wayland-%d", dir, i) >= (int)sizeof(to.sun_path)) {
                exit(0);
            }
            g_sock = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
            if (g_sock >= 0 && connect(g_sock, (struct sockaddr *)&to, sizeof(to)) == 0) {
                return;
            }
            if (g_sock >= 0) {
                close(g_sock);
            }
        }
        (void)nanosleep(&fifth, 0);
    }
    exit(0);
}

static void surface(void) {
    uint32_t size;
    void *px;
    int fd;

    begin(COMPOSITOR, 0);
    u32(SURFACE);
    send_msg(-1);
    begin(LAYERS, 0);
    u32(LAYER);
    u32(SURFACE);
    u32(0);                                        /* whichever output */
    u32(0);                                        /* the background */
    str("giano-splash");
    send_msg(-1);
    begin(LAYER, 1);                               /* anchored to all four sides */
    u32(15);
    send_msg(-1);
    begin(LAYER, 2);                               /* and under what others keep free */
    u32((uint32_t)-1);
    send_msg(-1);
    begin(SURFACE, 6);
    send_msg(-1);
    wait_for(&g_configured, 1);
    if (g_pic.w < 640 || g_pic.h < 480 || g_pic.w > 8192 || g_pic.h > 8192) {
        exit(0);
    }
    begin(LAYER, 6);
    u32(g_serial);
    send_msg(-1);
    g_pic.pitch = (uint32_t)g_pic.w * 4u;
    size = g_pic.pitch * (uint32_t)g_pic.h;
    fd = memfd_create("splash", MFD_CLOEXEC);
    if (fd < 0 || ftruncate(fd, size) != 0) {
        exit(0);
    }
    px = mmap(0, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (px == MAP_FAILED) {
        exit(0);
    }
    g_pic.px = px;
    picture_loading(&g_pic);
    begin(SHM, 0);
    u32(POOL);
    u32(size);
    send_msg(fd);
    close(fd);
    begin(POOL, 0);
    u32(BUFFER);
    u32(0);
    u32((uint32_t)g_pic.w);
    u32((uint32_t)g_pic.h);
    u32(g_pic.pitch);
    u32(1);                                        /* XRGB8888 */
    send_msg(-1);
}

/* What was drawn in (x, y, w, h), and to be told when it was shown. */
static void commit(int x, int y, int w, int h) {
    g_shown = 0;
    begin(SURFACE, 1);
    u32(BUFFER);
    u32(0);
    u32(0);
    send_msg(-1);
    begin(SURFACE, 2);
    u32((uint32_t)x);
    u32((uint32_t)y);
    u32((uint32_t)w);
    u32((uint32_t)h);
    send_msg(-1);
    begin(SURFACE, 3);
    u32(FRAME);
    send_msg(-1);
    begin(SURFACE, 6);
    send_msg(-1);
}

int main(void) {
    const struct timespec tenth = {.tv_nsec = 100000000};
    long end, seen;
    int at = 0, x, y;

    find();
    begin(DISPLAY, 1);
    u32(REGISTRY);
    send_msg(-1);
    wait_for(&g_there, 1 << COMPOSITOR | 1 << SHM | 1 << LAYERS);
    bind_global("wl_compositor", COMPOSITOR);
    bind_global("wl_shm", SHM);
    bind_global("zwlr_layer_shell_v1", LAYERS);
    surface();
    x = (g_pic.w - BAR_W) / 2;
    y = picture_top(&g_pic) + 110;
    commit(0, 0, g_pic.w, g_pic.h);
    seen = now();
    for (end = seen + SHOW_S; now() < end && now() - seen < HIDDEN_S;) {
        pump(200);
        if (!g_shown) {
            continue;
        }
        seen = now();
        (void)nanosleep(&tenth, 0);
        picture_fill(&g_pic, x, y, BAR_W, BAR_H, EDGE);
        picture_fill(&g_pic, x + at, y, RUNNER, BAR_H, CYAN);
        at = (at + 20) % (BAR_W - RUNNER + 20);
        commit(x, y, BAR_W, BAR_H);
    }
    return 0;
}
