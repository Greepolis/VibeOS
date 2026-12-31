/* SPDX-License-Identifier: GPL-3.0-or-later */
/* giano-powerd (docs/ui-design/desktop-environments.md, DE3): Restart and Shut Down for a
 * desktop.
 *
 * A desktop asks for them on the system's message bus, of logind or of ConsoleKit, and
 * leaves its buttons grey when neither is there. This is the part of ConsoleKit's manager
 * they are asked of, and nothing else of it: whether the machine can be turned off or
 * started again, and doing so by asking init, as poweroff and reboot do. The machine does
 * not sleep, and it says so.
 *
 * Who may ask is the bus's to decide, by the policy make-root-tree.py writes: the users in
 * group seat, who have the screen and the keyboard in front of them. So whoever is heard
 * here may; but what they say is still a stranger's, and is read with that in mind. */

#include <errno.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#ifndef SYSTEM_BUS
#define SYSTEM_BUS "/run/dbus/system_bus_socket"
#endif
#ifndef INIT_PID
#define INIT_PID 1
#endif
#define NAME "org.freedesktop.ConsoleKit"
#define IFACE NAME ".Manager"
#define OBJECT "/org/freedesktop/ConsoleKit/Manager"
#define WAIT_FOR_BUS 30     /* seconds */

enum { CALL = 1, RETURN = 2, ERROR = 3 };
enum { F_PATH = 1, F_IFACE = 2, F_MEMBER = 3, F_ERROR = 4, F_REPLY_TO = 5, F_DEST = 6, F_SENDER = 7, F_SIGNATURE = 8 };

/* The answer to each question, `s` a word and `b` yes or no; or the signal init is asked by. */
static const struct {
    const char *member;
    char type;
    const char *word;
    int sig;
} g_methods[] = {
    {"CanPowerOff", 's', "yes", 0},   {"CanReboot", 's', "yes", 0},    {"CanSuspend", 's', "no", 0},
    {"CanHibernate", 's', "no", 0},   {"CanHybridSleep", 's', "no", 0}, {"CanStop", 'b', 0, 0},
    {"CanRestart", 'b', 0, 0},        {"PowerOff", 0, 0, SIGUSR2},     {"Stop", 0, 0, SIGUSR2},
    {"Reboot", 0, 0, SIGTERM},        {"Restart", 0, 0, SIGTERM},
};

typedef struct {
    unsigned type, flags;
    uint32_t serial;
    const char *path, *iface, *member, *sender;
} msg_t;

/* A message being made. What is written here is ours or a name the bus gave, at most 255
 * bytes each, and it is checked all the same. */
typedef struct {
    unsigned char b[2048];
    size_t n;
    int bad;
} out_t;

static int g_bus = -1;
static uint32_t g_serial;
static unsigned char g_in[8192];

static void fail(const char *what) {
    fprintf(stderr, "giano-powerd: %s: %s\n", what, strerror(errno));
    exit(1);
}

static void read_all(void *to, size_t n) {
    unsigned char *p = to;

    while (n > 0u) {
        ssize_t r = read(g_bus, p, n);

        if (r < 0 && errno == EINTR) {
            continue;
        }
        if (r <= 0) {
            errno = r == 0 ? ECONNRESET : errno;
            fail("the bus");
        }
        p += r;
        n -= (size_t)r;
    }
}

static void write_all(const void *from, size_t n) {
    const unsigned char *p = from;

    while (n > 0u) {
        ssize_t r = send(g_bus, p, n, MSG_NOSIGNAL);

        if (r < 0 && errno == EINTR) {
            continue;
        }
        if (r <= 0) {
            fail("the bus");
        }
        p += r;
        n -= (size_t)r;
    }
}

/* ---- making a message ------------------------------------------------------------ */

static void add(out_t *o, const void *p, size_t n) {
    if (n > sizeof(o->b) - o->n) {
        o->bad = 1;
        return;
    }
    memcpy(o->b + o->n, p, n);
    o->n += n;
}

static void align(out_t *o, size_t to) {
    static const unsigned char zero[8];

    add(o, zero, (to - o->n % to) % to);
}

static void add_u32(out_t *o, uint32_t v) {
    align(o, 4);
    add(o, &v, 4);
}

static void add_str(out_t *o, const char *s) {
    add_u32(o, (uint32_t)strlen(s));
    add(o, s, strlen(s) + 1u);
}

static void field(out_t *o, unsigned char code, char type, const char *s, uint32_t v) {
    const unsigned char head[4] = {code, 1, (unsigned char)type, 0};

    align(o, 8);
    add(o, head, 4);
    if (type == 'u') {
        add_u32(o, v);
    } else if (type == 'g') {
        const unsigned char n = (unsigned char)strlen(s);

        add(o, &n, 1);
        add(o, s, n + 1u);
    } else {
        add_str(o, s);
    }
}

static void begin(out_t *o, unsigned type, unsigned flags) {
    const unsigned char head[4] = {'l', (unsigned char)type, (unsigned char)flags, 1};
    const uint32_t none = 0;

    memset(o, 0, sizeof(*o));
    ++g_serial;
    add(o, head, 4);
    add(o, &none, 4);           /* the body's length and the fields', filled in at the end */
    add(o, &g_serial, 4);
    add(o, &none, 4);
}

static size_t fields_end(out_t *o) {
    const uint32_t n = (uint32_t)(o->n - 16u);

    memcpy(o->b + 12, &n, 4);
    align(o, 8);
    return o->n;
}

static void finish(out_t *o, size_t body) {
    const uint32_t n = (uint32_t)(o->n - body);

    memcpy(o->b + 4, &n, 4);
    if (!o->bad) {
        write_all(o->b, o->n);
    }
}

/* ---- reading one ------------------------------------------------------------------- */

static uint32_t u32(const unsigned char *p) {
    uint32_t v;

    memcpy(&v, p, 4);
    return v;
}

/* The next message; 0 for one that is passed over: too long, or not made as it should be. */
static int next(msg_t *m) {
    size_t fields, end, total, p = 16;

    read_all(g_in, 16);
    /* A body can be 128 MB. In the other byte order the lengths are not known, and the
     * next message could not be found. */
    if (g_in[0] != 'l' || u32(g_in + 4) > (128u << 20) || u32(g_in + 12) > (64u << 20)) {
        errno = EPROTO;
        fail("a message");
    }
    fields = u32(g_in + 12);
    end = 16u + fields;
    total = ((end + 7u) & ~(size_t)7u) + u32(g_in + 4);
    if (total > sizeof(g_in)) {
        for (total -= 16u; total > 0u;) {
            const size_t n = total < sizeof(g_in) ? total : sizeof(g_in);

            read_all(g_in, n);
            total -= n;
        }
        return 0;
    }
    read_all(g_in + 16, total - 16u);
    memset(m, 0, sizeof(*m));
    m->type = g_in[1];
    m->flags = g_in[2];
    m->serial = u32(g_in + 8);
    while (p < end) {
        unsigned code, type;
        const char *s = 0;

        p = (p + 7u) & ~(size_t)7u;
        if (p + 6u > end || g_in[p + 1] != 1u || g_in[p + 3] != 0u) {
            return 0;
        }
        code = g_in[p];
        type = g_in[p + 2];
        p += 4u;
        if (type == 'u') {
            p += 4u;
        } else if (type == 'g') {
            p += g_in[p] + 2u;
        } else if ((type == 's' || type == 'o') && end - p > 4u) {
            const size_t n = u32(g_in + p);

            if (n >= end - p - 4u || g_in[p + 4u + n] != 0u) {
                return 0;
            }
            s = (const char *)g_in + p + 4u;
            p += 4u + n + 1u;
        } else {
            return 0;
        }
        if (p > end) {
            return 0;
        }
        if (s) {
            m->path = code == F_PATH ? s : m->path;
            m->iface = code == F_IFACE ? s : m->iface;
            m->member = code == F_MEMBER ? s : m->member;
            m->sender = code == F_SENDER ? s : m->sender;
        }
    }
    return 1;
}

/* ---- the bus ------------------------------------------------------------------------- */

static void line(const char *starts) {
    char got[256];
    size_t n = 0;

    do {
        read_all(got + n, 1);
    } while (got[n] != '\n' && ++n < sizeof(got));
    if (n >= sizeof(got) || strncmp(got, starts, strlen(starts)) != 0) {
        errno = EACCES;
        fail("the bus's greeting");
    }
}

static void join(void) {
    struct sockaddr_un a = {.sun_family = AF_UNIX, .sun_path = SYSTEM_BUS};
    char uid[16], hello[64] = "";
    size_t n = 0, i;
    out_t o;
    int tries;

    for (tries = 0;; ++tries) {
        const struct timespec tenth = {0, 100000000};

        g_bus = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (g_bus < 0) {
            fail("a socket");
        }
        if (connect(g_bus, (struct sockaddr *)&a, sizeof(a)) == 0) {
            break;
        }
        if (tries == WAIT_FOR_BUS * 10) {
            fail(SYSTEM_BUS);
        }
        close(g_bus);
        nanosleep(&tenth, 0);
    }
    snprintf(uid, sizeof(uid), "%u", (unsigned)getuid());
    for (i = 0; uid[i]; ++i) {
        n += (size_t)snprintf(hello + n, sizeof(hello) - n, "%02x", (unsigned)uid[i]);
    }
    write_all("\0AUTH EXTERNAL ", 15);
    write_all(hello, n);
    write_all("\r\n", 2);
    line("OK ");
    write_all("BEGIN\r\n", 7);
    for (i = 0; i < 2u; ++i) {
        size_t body;
        msg_t m;

        begin(&o, CALL, 0);
        field(&o, F_PATH, 'o', "/org/freedesktop/DBus", 0);
        field(&o, F_IFACE, 's', "org.freedesktop.DBus", 0);
        field(&o, F_MEMBER, 's', i == 0u ? "Hello" : "RequestName", 0);
        field(&o, F_DEST, 's', "org.freedesktop.DBus", 0);
        if (i == 1u) {
            field(&o, F_SIGNATURE, 'g', "su", 0);
        }
        body = fields_end(&o);
        if (i == 1u) {
            add_str(&o, NAME);
            add_u32(&o, 4);     /* not to wait for it, if somebody has it */
        }
        finish(&o, body);
        while (!next(&m) || (m.type != RETURN && m.type != ERROR)) {
        }
        /* RequestName answers 1 to whoever has the name now. */
        if (m.type == ERROR || (i == 1u && u32(g_in + ((16u + u32(g_in + 12) + 7u) & ~7u)) != 1u)) {
            errno = EACCES;
            fail(i == 0u ? "the bus" : NAME);
        }
    }
}

static void answer(const msg_t *m) {
    const size_t count = sizeof(g_methods) / sizeof(g_methods[0]);
    size_t i = 0, body;
    out_t o;

    if (!m->path || !m->member || !m->sender || strcmp(m->path, OBJECT) != 0 ||
        (m->iface && strcmp(m->iface, IFACE) != 0)) {
        i = count;
    }
    while (i < count && strcmp(m->member, g_methods[i].member) != 0) {
        ++i;
    }
    if (!(m->flags & 1u) && m->sender) {
        const char type = i < count ? g_methods[i].type : 's';
        const char sig[2] = {type, 0};

        begin(&o, i < count ? RETURN : ERROR, 1);
        field(&o, F_REPLY_TO, 'u', 0, m->serial);
        field(&o, F_DEST, 's', m->sender, 0);
        if (i == count) {
            field(&o, F_ERROR, 's', "org.freedesktop.DBus.Error.UnknownMethod", 0);
        }
        if (type) {
            field(&o, F_SIGNATURE, 'g', sig, 0);
        }
        body = fields_end(&o);
        if (type == 'b') {
            add_u32(&o, 1);
        } else if (type == 's') {
            add_str(&o, i < count ? g_methods[i].word : "giano-powerd only turns the machine off or starts it again");
        }
        finish(&o, body);
    }
    if (i < count && g_methods[i].sig) {
        fprintf(stderr, "giano-powerd: %s, asked by %s\n", g_methods[i].member, m->sender);
        if (kill(INIT_PID, g_methods[i].sig) != 0) {
            fprintf(stderr, "giano-powerd: init: %s\n", strerror(errno));
        }
    }
}

int main(void) {
    msg_t m;

    join();
    for (;;) {
        if (next(&m) && m.type == CALL) {
            answer(&m);
        }
    }
}
