/* SPDX-License-Identifier: GPL-3.0-or-later */
/* /sys, as much of it as a compositor reads to find its devices (phase DE1 of
 * docs/ui-design/desktop-environments.md).
 *
 * A program that wants the keyboard does not try /dev/input/event0: libudev walks
 * /sys/class or /sys/dev/char, follows each link to the device's directory, reads its
 * "uevent" for the name under /dev and its parent's "capabilities" for what it is.
 * libdrm does the same for a card. So the shape matters as much as the text: a class's
 * entries are links, a device's "subsystem" link names its class, and its parents are
 * the directories above it.
 *
 * The shape and the texts are a Linux 6.8 machine's with an i8042 and one display,
 * read on 2026-12-29. The table below is the whole tree; a node is there while its
 * device is. Nothing can be written, no device is found by its driver, and what a
 * node would say that this kernel does not know is not a node. */

#include "vibeos/abi_linux.h"
#include "vibeos/evdev.h"
#include "vibeos/sysfs.h"

typedef enum { N_DIR, N_LINK, N_TEXT, N_INPUT_UEVENT, N_NAME, N_PHYS, N_PROP, N_CAPS, N_ID, N_MODES } sys_kind_t;

/* Whose a node is. The input devices are their evdev number and one. */
enum { OF_ALL = 0, OF_KEYBOARD = 1, OF_MOUSE = 2, OF_SCREEN = 3 };

typedef struct {
    const char *path;     /* without a leading slash */
    uint8_t kind, of;
    uint8_t arg;          /* N_CAPS: the event type; N_ID: which of the four */
    const char *text;     /* N_TEXT: the content; N_LINK: the target */
} sys_node_t;

#define SERIO(n) "devices/platform/i8042/serio" n
#define INPUT(n) SERIO(n) "/input/input" n
#define EVENT(n) INPUT(n) "/event" n
#define PLATFORM "devices/platform/simple-framebuffer.0"
#define CARD PLATFORM "/drm/card0"
#define CONNECTOR CARD "/card0-Virtual-1"

/* An input device: its port, what it is, and the event node under it. */
#define INPUT_DEVICE(n, minor, of)                                                             \
    { SERIO(n), N_DIR, of, 0, 0 },                                                             \
    { SERIO(n) "/subsystem", N_LINK, of, 0, "../../../../bus/serio" },                         \
    { SERIO(n) "/input", N_DIR, of, 0, 0 },                                                    \
    { INPUT(n), N_DIR, of, 0, 0 },                                                             \
    { INPUT(n) "/device", N_LINK, of, 0, "../../../serio" n },                                 \
    { INPUT(n) "/subsystem", N_LINK, of, 0, "../../../../../../class/input" },                 \
    { INPUT(n) "/uevent", N_INPUT_UEVENT, of, 0, 0 },                                          \
    { INPUT(n) "/name", N_NAME, of, 0, 0 },                                                    \
    { INPUT(n) "/phys", N_PHYS, of, 0, 0 },                                                    \
    { INPUT(n) "/uniq", N_TEXT, of, 0, "\n" },                                                 \
    { INPUT(n) "/properties", N_PROP, of, 0, 0 },                                              \
    { INPUT(n) "/id", N_DIR, of, 0, 0 },                                                       \
    { INPUT(n) "/id/bustype", N_ID, of, 0, 0 },                                                \
    { INPUT(n) "/id/vendor", N_ID, of, 1, 0 },                                                 \
    { INPUT(n) "/id/product", N_ID, of, 2, 0 },                                                \
    { INPUT(n) "/id/version", N_ID, of, 3, 0 },                                                \
    { INPUT(n) "/capabilities", N_DIR, of, 0, 0 },                                             \
    { INPUT(n) "/capabilities/ev", N_CAPS, of, 0x00, 0 },                                      \
    { INPUT(n) "/capabilities/key", N_CAPS, of, 0x01, 0 },                                     \
    { INPUT(n) "/capabilities/rel", N_CAPS, of, 0x02, 0 },                                     \
    { INPUT(n) "/capabilities/abs", N_CAPS, of, 0x03, 0 },                                     \
    { INPUT(n) "/capabilities/msc", N_CAPS, of, 0x04, 0 },                                     \
    { INPUT(n) "/capabilities/sw", N_CAPS, of, 0x05, 0 },                                      \
    { INPUT(n) "/capabilities/led", N_CAPS, of, 0x11, 0 },                                     \
    { INPUT(n) "/capabilities/snd", N_CAPS, of, 0x12, 0 },                                     \
    { INPUT(n) "/capabilities/ff", N_CAPS, of, 0x15, 0 },                                      \
    { EVENT(n), N_DIR, of, 0, 0 },                                                             \
    { EVENT(n) "/dev", N_TEXT, of, 0, "13:" minor "\n" },                                      \
    { EVENT(n) "/device", N_LINK, of, 0, "../../input" n },                                    \
    { EVENT(n) "/subsystem", N_LINK, of, 0, "../../../../../../../class/input" },              \
    { EVENT(n) "/uevent", N_TEXT, of, 0, "MAJOR=13\nMINOR=" minor "\nDEVNAME=input/event" n "\n" }, \
    { "class/input/input" n, N_LINK, of, 0, "../../" INPUT(n) },                               \
    { "class/input/event" n, N_LINK, of, 0, "../../" EVENT(n) },                               \
    { "dev/char/13:" minor, N_LINK, of, 0, "../../" EVENT(n) }

static const sys_node_t g_node[] = {
    { "", N_DIR, OF_ALL, 0, 0 },
    { "bus", N_DIR, OF_ALL, 0, 0 },
    { "bus/platform", N_DIR, OF_ALL, 0, 0 },
    { "bus/serio", N_DIR, OF_ALL, 0, 0 },
    { "class", N_DIR, OF_ALL, 0, 0 },
    { "class/drm", N_DIR, OF_ALL, 0, 0 },
    { "class/input", N_DIR, OF_ALL, 0, 0 },
    { "dev", N_DIR, OF_ALL, 0, 0 },
    { "dev/block", N_DIR, OF_ALL, 0, 0 },
    { "dev/char", N_DIR, OF_ALL, 0, 0 },
    { "devices", N_DIR, OF_ALL, 0, 0 },
    { "devices/platform", N_DIR, OF_ALL, 0, 0 },
    { "devices/platform/i8042", N_DIR, OF_ALL, 0, 0 },
    { "devices/platform/i8042/subsystem", N_LINK, OF_ALL, 0, "../../../bus/platform" },
    INPUT_DEVICE("0", "64", OF_KEYBOARD),
    INPUT_DEVICE("1", "65", OF_MOUSE),
    /* The firmware's framebuffer: a device of the platform, as Linux's own driver
     * for one has it. */
    { PLATFORM, N_DIR, OF_SCREEN, 0, 0 },
    { PLATFORM "/subsystem", N_LINK, OF_SCREEN, 0, "../../../bus/platform" },
    { PLATFORM "/uevent", N_TEXT, OF_SCREEN, 0, "DRIVER=simple-framebuffer\nMODALIAS=platform:simple-framebuffer\n" },
    { PLATFORM "/drm", N_DIR, OF_SCREEN, 0, 0 },
    { CARD, N_DIR, OF_SCREEN, 0, 0 },
    { CARD "/dev", N_TEXT, OF_SCREEN, 0, "226:0\n" },
    { CARD "/device", N_LINK, OF_SCREEN, 0, "../../../simple-framebuffer.0" },
    { CARD "/subsystem", N_LINK, OF_SCREEN, 0, "../../../../../class/drm" },
    { CARD "/uevent", N_TEXT, OF_SCREEN, 0, "MAJOR=226\nMINOR=0\nDEVNAME=dri/card0\nDEVTYPE=drm_minor\n" },
    { CONNECTOR, N_DIR, OF_SCREEN, 0, 0 },
    { CONNECTOR "/device", N_LINK, OF_SCREEN, 0, "../../card0" },
    { CONNECTOR "/subsystem", N_LINK, OF_SCREEN, 0, "../../../../../../class/drm" },
    { CONNECTOR "/uevent", N_TEXT, OF_SCREEN, 0, "DEVTYPE=drm_connector\n" },
    { CONNECTOR "/status", N_TEXT, OF_SCREEN, 0, "connected\n" },
    { CONNECTOR "/modes", N_MODES, OF_SCREEN, 0, 0 },
    { "class/drm/card0", N_LINK, OF_SCREEN, 0, "../../" CARD },
    { "class/drm/card0-Virtual-1", N_LINK, OF_SCREEN, 0, "../../" CONNECTOR },
    { "dev/char/226:0", N_LINK, OF_SCREEN, 0, "../../" CARD },
};
#define SYS_NODES ((uint32_t)(sizeof(g_node) / sizeof(g_node[0])))

static int (*g_screen)(uint32_t *w, uint32_t *h);

void vibeos_sysfs_set_screen(int (*size)(uint32_t *w, uint32_t *h)) {
    g_screen = size;
}

/* ---- text ---------------------------------------------------------------------------- */

/* What a file says, of which only the bytes from `skip` on are wanted. */
typedef struct {
    char *buf;
    uint32_t cap;
    uint64_t skip, len;
} sys_out_t;

static void put_char(sys_out_t *o, char c) {
    if (o->len >= o->skip && o->len - o->skip < o->cap) {
        o->buf[o->len - o->skip] = c;
    }
    o->len++;
}

static void put_text(sys_out_t *o, const char *s) {
    while (*s) {
        put_char(o, *s++);
    }
}

static void put_number(sys_out_t *o, uint64_t v, uint32_t base, uint32_t width) {
    char d[20];
    uint32_t n = 0;

    do {
        d[n++] = "0123456789abcdef"[v % base];
        v /= base;
    } while (v != 0u);
    while (width > n) {
        put_char(o, '0');
        width--;
    }
    while (n > 0u) {
        put_char(o, d[--n]);
    }
}

/* The codes of a type as Linux prints a bitmap: words of 64 bits, the highest first,
 * and none in front that is zero. */
static void put_codes(sys_out_t *o, uint32_t dev, uint32_t type) {
    uint8_t map[VIBEOS_EVDEV_KEY_BYTES] = {0};
    uint32_t word, k;
    int begun = 0;

    vibeos_evdev_codes(dev, type, map);
    for (word = VIBEOS_EVDEV_KEY_BYTES / 8u; word-- > 0u;) {
        uint64_t v = 0;

        for (k = 0; k < 8u; k++) {
            v |= (uint64_t)map[word * 8u + k] << (8u * k);
        }
        if (v == 0u && !begun && word != 0u) {
            continue;
        }
        if (begun) {
            put_char(o, ' ');
        }
        begun = 1;
        put_number(o, v, 16u, 0);
    }
}

static void put_input_uevent(sys_out_t *o, uint32_t dev, const vibeos_evdev_ident_t *id) {
    static const struct { const char *name; uint8_t type; } has[] = {
        { "\nEV=", 0 }, { "\nKEY=", VIBEOS_EV_KEY }, { "\nREL=", VIBEOS_EV_REL }
    };
    uint8_t types[VIBEOS_EVDEV_KEY_BYTES] = {0};
    uint32_t k;

    vibeos_evdev_codes(dev, 0, types);
    put_text(o, "PRODUCT=");
    for (k = 0; k < 4u; k++) {
        put_number(o, id->id[k], 16u, 0);
        put_text(o, k < 3u ? "/" : "\nNAME=\"");
    }
    put_text(o, id->name);
    put_text(o, "\"\nPHYS=\"");
    put_text(o, id->phys);
    put_text(o, "\"\nPROP=");
    put_number(o, id->properties, 16u, 0);
    for (k = 0; k < 3u; k++) {
        if (k == 0u || (types[0] >> has[k].type & 1u) != 0u) {
            put_text(o, has[k].name);
            put_codes(o, dev, has[k].type);
        }
    }
    put_char(o, '\n');
}

static void sys_text(const sys_node_t *n, sys_out_t *o) {
    const uint32_t dev = n->of == OF_MOUSE ? VIBEOS_EVDEV_MOUSE : VIBEOS_EVDEV_KEYBOARD;
    const vibeos_evdev_ident_t *id = vibeos_evdev_ident(dev);
    uint32_t w = 0, h = 0;

    switch (n->kind) {
        case N_INPUT_UEVENT: put_input_uevent(o, dev, id); return;
        case N_NAME: put_text(o, id->name); break;
        case N_PHYS: put_text(o, id->phys); break;
        case N_PROP: put_number(o, id->properties, 16u, 0); break;
        case N_CAPS: put_codes(o, dev, n->arg); break;
        case N_ID: put_number(o, id->id[n->arg], 16u, 4u); break;
        case N_MODES:
            if (g_screen && g_screen(&w, &h) == 0) {
                put_number(o, w, 10u, 0);
                put_char(o, 'x');
                put_number(o, h, 10u, 0);
            }
            break;
        default: put_text(o, n->text); return;
    }
    put_char(o, '\n');
}

/* ---- the operations ------------------------------------------------------------------ */

static int sys_there(const sys_node_t *n) {
    uint32_t w, h;

    switch (n->of) {
        case OF_KEYBOARD: return vibeos_evdev_present(VIBEOS_EVDEV_KEYBOARD);
        case OF_MOUSE: return vibeos_evdev_present(VIBEOS_EVDEV_MOUSE);
        case OF_SCREEN: return g_screen != 0 && g_screen(&w, &h) == 0;
        default: return 1;
    }
}

/* What follows directory `dir` and a slash in `path`, or 0 when it is not in it. */
static const char *sys_below(const char *path, const char *dir) {
    const int root = *dir == 0;

    while (*dir && *path == *dir) {
        path++;
        dir++;
    }
    if (*dir != 0 || *path == 0) {
        return 0;
    }
    return root ? path : *path == '/' ? path + 1 : 0;
}

/* The node of a path, 0 and *why when there is none: under a file or a link that is
 * no directory, or nothing by that name. */
static const sys_node_t *sys_find(const char *path, int *why) {
    uint32_t i, k;

    while (*path == '/') {
        path++;
    }
    *why = -VIBEOS_ENOENT;
    for (i = 0; i < SYS_NODES; i++) {
        const sys_node_t *n = &g_node[i];

        for (k = 0; path[k] && path[k] == n->path[k]; k++) {
        }
        if (path[k] != 0 && !(path[k] == '/' && path[k + 1u] == 0)) {
            if (n->path[k] == 0 && path[k] == '/' && n->kind != N_DIR && sys_there(n)) {
                *why = -VIBEOS_ENOTDIR;
            }
            continue;
        }
        if (n->path[k] == 0 && sys_there(n)) {
            return n;
        }
    }
    return 0;
}

static int sys_lookup(void *fs, const char *path, vibeos_fs_node_t *out) {
    int why;
    const sys_node_t *n = sys_find(path, &why);

    (void)fs;
    if (!n) {
        return why;
    }
    out->id = (uint64_t)(n - g_node) + 1u;
    out->is_dir = n->kind == N_DIR;
    /* A page, whatever it holds: Linux's answer, and a reader reads to the end. */
    out->size = n->kind == N_DIR || n->kind == N_LINK ? 0u : 4096u;
    out->nlink = out->is_dir ? 2u : 1u;
    out->mode = n->kind == N_DIR ? VIBEOS_S_IFDIR | 0555u : n->kind == N_LINK ? VIBEOS_S_IFLNK | 0777u : VIBEOS_S_IFREG | 0444u;
    return 0;
}

static long sys_read_at(void *fs, const vibeos_fs_node_t *node, uint64_t off, void *buf, uint32_t len) {
    sys_out_t o = {(char *)buf, len, off, 0};
    const sys_node_t *n;

    (void)fs;
    if (node->id == 0u || node->id > SYS_NODES) {
        return -VIBEOS_EINVAL;
    }
    n = &g_node[node->id - 1u];
    if (n->kind == N_DIR) {
        return -VIBEOS_EISDIR;
    }
    if (n->kind == N_LINK) {
        return -VIBEOS_EINVAL;
    }
    sys_text(n, &o);
    if (o.len <= off) {
        return 0;
    }
    return (long)(o.len - off < len ? o.len - off : len);
}

static long sys_readlink(void *fs, const char *path, char *buf, uint32_t cap) {
    int why;
    const sys_node_t *n = sys_find(path, &why);
    sys_out_t o = {buf, cap, 0, 0};

    (void)fs;
    if (!n) {
        return why;
    }
    if (n->kind != N_LINK) {
        return -VIBEOS_EINVAL;
    }
    put_text(&o, n->text);
    return (long)(o.len < cap ? o.len : cap);
}

static int sys_list(void *fs, const char *path, uint32_t index, char *name, uint32_t cap,
                    uint64_t *out_size, int *out_is_dir) {
    int why;
    const sys_node_t *dir = sys_find(path, &why);
    uint32_t i, k;

    (void)fs;
    if (!dir) {
        return why;
    }
    if (dir->kind != N_DIR) {
        return -VIBEOS_ENOTDIR;
    }
    if (cap == 0u) {
        return -1;
    }
    for (i = 1; i < SYS_NODES; i++) {
        const char *rest = sys_below(g_node[i].path, dir->path);

        for (k = 0; rest && rest[k] && rest[k] != '/'; k++) {
        }
        if (!rest || rest[k] != 0 || !sys_there(&g_node[i]) || index-- != 0u) {
            continue;                     /* elsewhere, deeper, gone, or before the one asked for */
        }
        for (k = 0; k + 1u < cap && rest[k]; k++) {
            name[k] = rest[k];
        }
        name[k] = 0;
        if (out_size) {
            *out_size = 0;
        }
        if (out_is_dir) {
            *out_is_dir = g_node[i].kind == N_DIR;
        }
        return 0;
    }
    return -1;
}

static int sys_statfs(void *fs, vibeos_fs_statfs_t *out) {
    (void)fs;
    out->magic = 0x62656572u;   /* SYSFS_MAGIC */
    out->block_size = 4096u;
    out->name_max = 255u;
    out->read_only = 1;
    return 0;
}

static const vibeos_fs_ops_t g_sysfs_ops = {
    .lookup = sys_lookup,
    .read_at = sys_read_at,
    .list = sys_list,
    .readlink = sys_readlink,
    .statfs = sys_statfs,
};

const vibeos_fs_ops_t *vibeos_sysfs_ops(void) {
    return &g_sysfs_ops;
}
