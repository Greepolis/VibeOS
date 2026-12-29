/* SPDX-License-Identifier: GPL-3.0-or-later */
/* /dev. See include/vibeos/devfs.h. */

#include "vibeos/devfs.h"
#include "vibeos/abi_linux.h"

typedef struct {
    const char *name;
    uint32_t mode;
    uint32_t rdev;
    const char *link;     /* a symbolic link's target, or 0 */
} devfs_entry_t;

/* Linux's permissions: anybody reads and writes the bit buckets and the random
 * devices, /dev/tty is everybody's own terminal, /dev/console is root's. */
static const devfs_entry_t g_dev[] = {
    {"null", VIBEOS_S_IFCHR | 0666u, VIBEOS_DEV_NULL, 0},
    {"zero", VIBEOS_S_IFCHR | 0666u, VIBEOS_DEV_ZERO, 0},
    {"full", VIBEOS_S_IFCHR | 0666u, VIBEOS_DEV_FULL, 0},
    {"random", VIBEOS_S_IFCHR | 0666u, VIBEOS_DEV_RANDOM, 0},
    {"urandom", VIBEOS_S_IFCHR | 0666u, VIBEOS_DEV_URANDOM, 0},
    {"tty", VIBEOS_S_IFCHR | 0666u, VIBEOS_DEV_TTY, 0},
    {"console", VIBEOS_S_IFCHR | 0600u, VIBEOS_DEV_CONSOLE, 0},
    {"ptmx", VIBEOS_S_IFCHR | 0666u, VIBEOS_DEV_PTMX, 0},
    {"fd", VIBEOS_S_IFLNK | 0777u, 0, "/proc/self/fd"},
    {"stdin", VIBEOS_S_IFLNK | 0777u, 0, "/proc/self/fd/0"},
    {"stdout", VIBEOS_S_IFLNK | 0777u, 0, "/proc/self/fd/1"},
    {"stderr", VIBEOS_S_IFLNK | 0777u, 0, "/proc/self/fd/2"},
};
#define DEVFS_ENTRIES ((uint32_t)(sizeof(g_dev) / sizeof(g_dev[0])))

/* And the directories in it. */
static const char *const g_dir[] = {"pts", "disk", "input", "dri"};
#define DEVFS_DIRS ((uint32_t)(sizeof(g_dir) / sizeof(g_dir[0])))

static int devfs_same(const char *a, const char *b) {
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return *a == 0 && *b == 0;
}

static uint32_t devfs_len(const char *s) {
    uint32_t n = 0;
    while (s[n]) {
        n++;
    }
    return n;
}

/* /dev/pts: a directory of the pairs that exist, which the file layer knows.
 * Asked rather than kept, as everything here is. */
static int (*g_pts_exists)(uint32_t n, uint32_t *uid, uint32_t *gid);
static uint32_t g_pts_max;

void vibeos_devfs_set_pts(int (*exists)(uint32_t n, uint32_t *uid, uint32_t *gid), uint32_t max) {
    g_pts_exists = exists;
    g_pts_max = max;
}

/* Whole disks: see vibeos_devfs_set_disks. */
static int (*g_disk)(uint32_t i, char *name, uint32_t cap, uint32_t *rdev);

void vibeos_devfs_set_disks(int (*disk)(uint32_t i, char *name, uint32_t cap, uint32_t *rdev)) {
    g_disk = disk;
}

static int (*g_partuuid)(uint32_t i, char *uuid, uint32_t ucap, char *dev, uint32_t dcap);

void vibeos_devfs_set_partuuids(int (*part)(uint32_t i, char *uuid, uint32_t ucap,
                                            char *dev, uint32_t dcap)) {
    g_partuuid = part;
}

/* The directories of numbered devices, each there when its driver says so. */
static struct {
    const char *dir, *node;       /* "input" and "event": /dev/input/event0 */
    uint32_t major, minor, gid;
    int (*present)(uint32_t n);
} g_numbered[] = {
    { "input", "event", VIBEOS_DEV_INPUT_MAJOR, VIBEOS_DEV_EVENT_MINOR, VIBEOS_DEV_INPUT_GID, 0 },
    { "dri", "card", VIBEOS_DEV_DRM_MAJOR, 0, VIBEOS_DEV_VIDEO_GID, 0 },
};
#define DEVFS_NUMBERED ((int)(sizeof(g_numbered) / sizeof(g_numbered[0])))

void vibeos_devfs_set_inputs(int (*present)(uint32_t n)) {
    g_numbered[0].present = present;
}

void vibeos_devfs_set_screens(int (*present)(uint32_t n)) {
    g_numbered[1].present = present;
}

#define DEVFS_NUMBERED_MAX 10u    /* event0 to event9: one digit */
#define DEVFS_ID_NUMBERED 0x4000u

/* What follows `word` in `s`, or 0 when it does not start with it. */
static const char *devfs_after(const char *s, const char *word) {
    while (*word && *s == *word) {
        s++;
        word++;
    }
    return *word ? 0 : s;
}

/* A directory of g_numbered is 1, and a device in it 2 with *n set when there is
 * one, *which the row; -1 for a name in it that is nothing, 0 for any other path. */
static int devfs_numbered(const char *path, int *which, uint32_t *n) {
    int i;

    while (*path == '/') {
        path++;
    }
    for (i = 0; i < DEVFS_NUMBERED; i++) {
        const char *rest = devfs_after(path, g_numbered[i].dir);

        if (!rest || (*rest != 0 && *rest != '/')) {
            continue;
        }
        *which = i;
        if (*rest == 0 || rest[1] == 0) {
            return 1;
        }
        rest = devfs_after(rest + 1, g_numbered[i].node);
        if (!rest || *rest < '0' || *rest > '9' || rest[1] != 0) {
            return -1;
        }
        *n = (uint32_t)(*rest - '0');
        return g_numbered[i].present && g_numbered[i].present(*n) ? 2 : -1;
    }
    return 0;
}

#define DEVFS_DISK_MAX 64u   /* disks and their partitions (F4 step 2) */

/* The disk `path` names: its index, with its number; -1 for none. */
static int devfs_disk(const char *path, uint32_t *rdev) {
    uint32_t i;
    char name[16];

    while (*path == '/') {
        path++;
    }
    for (i = 0; g_disk && i < DEVFS_DISK_MAX; i++) {
        if (g_disk(i, name, sizeof(name), rdev) != 0) {
            break;
        }
        if (devfs_same(path, name)) {
            return (int)i;
        }
    }
    return -1;
}

#define DEVFS_ID_DISKDIR 0x3000u
#define DEVFS_ID_BYPART 0x3001u
#define DEVFS_ID_PARTLINK 0x3100u

/* "disk" is 1, "disk/by-partuuid" 2, and "disk/by-partuuid/X" 3 with *rest
 * at X; 0 for any other path. */
static int devfs_bypart(const char *path, const char **rest) {
    static const char a[] = "disk";
    static const char b[] = "by-partuuid";
    uint32_t k;

    while (*path == '/') {
        path++;
    }
    for (k = 0; a[k]; k++) {
        if (path[k] != a[k]) {
            return 0;
        }
    }
    path += k;
    if (*path == 0) {
        return 1;
    }
    if (*path++ != '/') {
        return 0;
    }
    for (k = 0; b[k]; k++) {
        if (path[k] != b[k]) {
            return 0;
        }
    }
    path += k;
    if (*path == 0) {
        return 2;
    }
    if (*path != '/' || path[1] == 0) {
        return 0;
    }
    path++;
    *rest = path;
    return 3;
}

/* The partition whose PARTUUID is `uuid`: its index, and the device it is. */
static int devfs_partuuid(const char *uuid, char *dev, uint32_t dcap) {
    uint32_t i;
    char u[40];

    for (i = 0; g_partuuid && i < DEVFS_DISK_MAX; i++) {
        if (g_partuuid(i, u, sizeof(u), dev, dcap) != 0) {
            break;
        }
        if (devfs_same(uuid, u)) {
            return (int)i;
        }
    }
    return -1;
}

#define DEVFS_ID_PTS 0x1000u
#define DEVFS_ID_DISK 0x2000u
#define DEVFS_ID_PTS_N 0x1100u

/* "pts" is 1 and "pts/N" is 2 with *n set; 0 for any other path. */
static int devfs_pts(const char *path, uint32_t *n) {
    uint32_t v = 0, k = 4;

    while (*path == '/') {
        path++;
    }
    if (path[0] != 'p' || path[1] != 't' || path[2] != 's' || (path[3] != 0 && path[3] != '/')) {
        return 0;
    }
    if (path[3] == 0 || path[4] == 0) {
        return 1;
    }
    /* Digits only, and no leading zero: "00" is not the name of pair 0. */
    if (path[4] == '0' && path[5] != 0) {
        return -1;
    }
    for (; path[k]; k++) {
        if (path[k] < '0' || path[k] > '9' || v > 1000u) {
            return -1;
        }
        v = v * 10u + (uint32_t)(path[k] - '0');
    }
    *n = v;
    return 2;
}

/* The entry `path` names, or -1 for the directory itself, or -2 for nothing. */
static int devfs_find(const char *path) {
    uint32_t i;

    while (*path == '/') {
        path++;
    }
    if (*path == 0) {
        return -1;
    }
    for (i = 0; i < DEVFS_ENTRIES; i++) {
        if (devfs_same(path, g_dev[i].name)) {
            return (int)i;
        }
    }
    return -2;
}

/* Node ids: the directory is 1, an entry 2 + its place in the table. */
static int devfs_lookup(void *fs, const char *path, vibeos_fs_node_t *out) {
    int i = devfs_find(path);
    uint32_t n = 0, event = 0;
    int pts = devfs_pts(path, &n);
    int row = 0, in = devfs_numbered(path, &row, &event);

    const char *rest = 0;
    int bp = devfs_bypart(path, &rest);

    (void)fs;
    if (bp == 1 || bp == 2) {
        out->id = bp == 1 ? DEVFS_ID_DISKDIR : DEVFS_ID_BYPART;
        out->is_dir = 1;
        out->mode = VIBEOS_S_IFDIR | 0755u;
        out->nlink = 2u;
        return 0;
    }
    if (bp == 3) {
        char dev[16];
        int at = devfs_partuuid(rest, dev, sizeof(dev));

        if (at < 0) {
            return -VIBEOS_ENOENT;
        }
        out->id = DEVFS_ID_PARTLINK + (uint32_t)at;
        out->is_dir = 0;
        out->nlink = 1u;
        out->mode = VIBEOS_S_IFLNK | 0777u;
        out->size = 6u + devfs_len(dev);   /* "../../vdb3" */
        return 0;
    }
    if (in < 0) {
        return -VIBEOS_ENOENT;
    }
    if (in > 0) {
        out->id = DEVFS_ID_NUMBERED + (uint32_t)row * 16u + (in == 1 ? 0u : 1u + event);
        out->is_dir = in == 1;
        out->mode = in == 1 ? VIBEOS_S_IFDIR | 0755u : VIBEOS_S_IFCHR | 0660u;
        out->nlink = in == 1 ? 2u : 1u;
        if (in == 2) {
            out->rdev = VIBEOS_MKDEV(g_numbered[row].major, g_numbered[row].minor + event);
            out->gid = g_numbered[row].gid;
        }
        return 0;
    }
    if (pts == 1) {
        out->id = DEVFS_ID_PTS;
        out->is_dir = 1;
        out->mode = VIBEOS_S_IFDIR | 0755u;
        out->nlink = 2u;
        return 0;
    }
    if (pts == 2) {
        uint32_t uid = 0, gid = 0;

        if (!g_pts_exists || !g_pts_exists(n, &uid, &gid)) {
            return -VIBEOS_ENOENT;
        }
        out->id = DEVFS_ID_PTS_N + n;
        out->is_dir = 0;
        out->nlink = 1u;
        out->mode = VIBEOS_S_IFCHR | 0620u;
        out->rdev = VIBEOS_MKDEV(VIBEOS_DEV_PTS_MAJOR, n);
        out->uid = uid;
        out->gid = gid;
        return 0;
    }
    if (i == -2) {
        uint32_t rdev = 0;
        int d = devfs_disk(path, &rdev);

        if (d < 0) {
            return -VIBEOS_ENOENT;
        }
        out->id = DEVFS_ID_DISK + (uint32_t)d;
        out->is_dir = 0;
        out->nlink = 1u;
        out->mode = VIBEOS_S_IFBLK | 0660u;
        out->rdev = rdev;
        out->uid = 0;
        out->gid = VIBEOS_DEV_DISK_GID;
        out->size = 0;
        return 0;
    }
    out->nlink = 1u;
    if (i < 0) {
        out->id = 1u;
        out->is_dir = 1;
        out->mode = VIBEOS_S_IFDIR | 0755u;
        out->nlink = 2u;
        return 0;
    }
    out->id = 2u + (uint32_t)i;
    out->is_dir = 0;
    out->mode = g_dev[i].mode;
    out->rdev = g_dev[i].rdev;
    out->size = g_dev[i].link ? devfs_len(g_dev[i].link) : 0u;
    return 0;
}

/* Never reached for a device - opening one is the device's - and a link is
 * read with readlink. Asked anyway, a device has no contents to give. */
static long devfs_read_at(void *fs, const vibeos_fs_node_t *node, uint64_t off, void *buf, uint32_t len) {
    (void)fs;
    (void)off;
    (void)buf;
    (void)len;
    return node->is_dir ? -VIBEOS_EISDIR : -VIBEOS_ENODEV;
}

static int devfs_list(void *fs, const char *path, uint32_t index, char *name, uint32_t cap,
                      uint64_t *out_size, int *out_is_dir) {
    int row = 0;
    uint32_t k, n = 0;
    int pts = devfs_pts(path, &n);
    const char *rest = 0;
    int bp = devfs_bypart(path, &rest);

    (void)fs;
    /* What nearly every entry is; a directory says so below. Nobody reads either
     * when there is no entry. */
    if (out_size) {
        *out_size = 0;
    }
    if (out_is_dir) {
        *out_is_dir = 0;
    }
    /* /dev/disk and /dev/disk/by-partuuid */
    if (bp == 1 || bp == 2) {
        char dev[16];
        static const char sub_dir[] = "by-partuuid";

        if (cap == 0u) {
            return -1;
        }
        if (bp == 1) {   /* "disk" holds one directory */
            if (index != 0u) {
                return -1;
            }
            for (k = 0; k + 1u < cap && sub_dir[k]; k++) {
                name[k] = sub_dir[k];
            }
            name[k] = 0;
        } else if (!g_partuuid || index >= DEVFS_DISK_MAX ||
                   g_partuuid(index, name, cap, dev, sizeof(dev)) != 0) {
            return -1;
        }
        if (out_is_dir) {
            *out_is_dir = bp == 1;
        }
        return 0;
    }
    if (bp == 3) {
        return -VIBEOS_ENOTDIR;
    }
    /* /dev/input and /dev/dri: the devices their drivers say are there */
    if (devfs_numbered(path, &row, &n) == 1) {
        const char *node = g_numbered[row].node;
        uint32_t seen = 0;

        for (n = 0; n < DEVFS_NUMBERED_MAX; n++) {
            if (g_numbered[row].present && g_numbered[row].present(n) && seen++ == index && cap > 6u) {
                for (k = 0; node[k]; k++) {
                    name[k] = node[k];
                }
                name[k++] = (char)('0' + n);
                name[k] = 0;
                return 0;
            }
        }
        return -1;
    }
    /* /dev/pts: the terminals that are open */
    if (pts == 1) {
        uint32_t seen = 0;

        for (n = 0; n < g_pts_max && g_pts_exists; n++) {
            if (g_pts_exists(n, 0, 0) && seen++ == index) {
                char d[12];
                uint32_t w = 0, v = n;

                do {
                    d[w++] = (char)('0' + v % 10u);
                    v /= 10u;
                } while (v != 0u);
                for (k = 0; k < w && k + 1u < cap; k++) {
                    name[k] = d[w - 1u - k];
                }
                name[k] = 0;
                return 0;
            }
        }
        return -1;
    }
    if (devfs_find(path) != -1) {
        return -VIBEOS_ENOTDIR;
    }
    if (cap == 0u) {
        return -1;
    }
    /* /dev itself: the fixed devices, then the directories, then the disks */
    if (index >= DEVFS_ENTRIES && index < DEVFS_ENTRIES + DEVFS_DIRS) {
        const char *dir = g_dir[index - DEVFS_ENTRIES];

        for (k = 0; k + 1u < cap && dir[k]; k++) {
            name[k] = dir[k];
        }
        name[k] = 0;
        if (out_is_dir) {
            *out_is_dir = 1;
        }
        return 0;
    }
    if (index >= DEVFS_ENTRIES + DEVFS_DIRS) {
        const uint32_t disk = index - DEVFS_ENTRIES - DEVFS_DIRS;   /* the disks come last */
        uint32_t rdev = 0;

        if (!g_disk || disk >= DEVFS_DISK_MAX || g_disk(disk, name, cap, &rdev) != 0) {
            return -1;
        }
        return 0;
    }
    for (k = 0; k + 1u < cap && g_dev[index].name[k]; k++) {
        name[k] = g_dev[index].name[k];
    }
    name[k] = 0;
    return 0;
}

static long devfs_readlink(void *fs, const char *path, char *buf, uint32_t cap) {
    int i = devfs_find(path);
    uint32_t k;
    const char *rest = 0;

    (void)fs;
    if (devfs_bypart(path, &rest) == 3) {
        char dev[16];
        char t[24] = "../../";
        uint32_t m;

        if (devfs_partuuid(rest, dev, sizeof(dev)) < 0) {
            return -VIBEOS_ENOENT;
        }
        for (m = 0; dev[m] && m + 7u < sizeof(t); m++) {
            t[6 + m] = dev[m];
        }
        t[6 + m] = 0;
        for (k = 0; k < cap && t[k]; k++) {
            buf[k] = t[k];
        }
        return (long)k;
    }
    if (i < 0) {
        return i == -1 ? -VIBEOS_EINVAL : -VIBEOS_ENOENT;
    }
    if (!g_dev[i].link) {
        return -VIBEOS_EINVAL;
    }
    for (k = 0; k < cap && g_dev[i].link[k]; k++) {
        buf[k] = g_dev[i].link[k];
    }
    return (long)k;
}

static int devfs_statfs(void *fs, vibeos_fs_statfs_t *out) {
    (void)fs;
    out->magic = 0x01021994u;   /* TMPFS_MAGIC, which Linux's devtmpfs reports */
    out->block_size = 4096u;
    out->name_max = 255u;
    out->read_only = 1;
    return 0;
}

/* No lock: nothing here changes. The table is constant and every answer is
 * computed from it. */
static const vibeos_fs_ops_t g_devfs_ops = {
    .lookup = devfs_lookup,
    .read_at = devfs_read_at,
    .list = devfs_list,
    .readlink = devfs_readlink,
    .statfs = devfs_statfs,
};

const vibeos_fs_ops_t *vibeos_devfs_ops(void) {
    return &g_devfs_ops;
}
