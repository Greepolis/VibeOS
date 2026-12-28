/* SPDX-License-Identifier: GPL-3.0-or-later */
/* What the portable layers cost by themselves, on the host (issue #85): the
 * cases a boot cannot be put in on purpose - swap all but full, memory in
 * pieces, a log disk of any size - and the filesystems the boot only reads one
 * small file from. Beside each time, the commands the device was given, which
 * do not depend on the machine it runs on.
 *
 * Usage: bench_layers <exfat image> <ntfs image> <ntfs image, 200 names>;
 * scripts/dev/bench-layers.sh makes them. No time is a failure; a wrong answer is. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "vibeos/backing.h"
#include "vibeos/blockdev.h"
#include "vibeos/exfat.h"
#include "vibeos/frame.h"
#include "vibeos/logsink.h"
#include "vibeos/ntfs.h"
#include "vibeos/ptimer.h"
#include "vibeos/swapmap.h"
#include "vibeos/vfs.h"

#define SAMPLES 101u

static uint8_t *g_disk;
static uint64_t g_sectors;
static uint64_t g_cmds;
static int g_bad;

static uint64_t now_ns(void) {
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

static int by_value(const void *a, const void *b) {
    double x = *(const double *)a, y = *(const double *)b;

    return (x > y) - (x < y);
}

/* The median and the p95 of an operation done `ops` times a sample. */
static void measure(const char *name, uint64_t param, uint32_t ops, int (*work)(uint32_t ops)) {
    static double t[SAMPLES];
    uint64_t cmds;
    uint32_t i;
    int ok = work(ops) == 0;

    cmds = g_cmds;
    for (i = 0; ok && i < SAMPLES; i++) {
        uint64_t began = now_ns();

        ok = work(ops) == 0;
        t[i] = (double)(now_ns() - began) / ops;
    }
    if (!ok) {
        printf("%-28s %10llu WRONG\n", name, (unsigned long long)param);
        g_bad = 1;
        return;
    }
    qsort(t, SAMPLES, sizeof(t[0]), by_value);
    printf("%-28s %10llu %12.0f %12.0f %10.2f\n", name, (unsigned long long)param, t[SAMPLES / 2u],
           t[SAMPLES * 95u / 100u], (double)(g_cmds - cmds) / SAMPLES / ops);
}

/* ---- the disk: memory, and a count of commands ---- */
static int disk_read_many(void *ctx, uint64_t lba, void *buf, uint32_t n) {
    (void)ctx;
    g_cmds++;
    if (lba + n > g_sectors) {
        return -1;
    }
    memcpy(buf, g_disk + lba * 512u, (size_t)n * 512u);
    return 0;
}

static int disk_read(void *ctx, uint64_t lba, void *buf) {
    return disk_read_many(ctx, lba, buf, 1);
}

static int disk_write(void *ctx, uint64_t lba, const void *buf) {
    (void)ctx;
    g_cmds++;
    if (lba >= g_sectors) {
        return -1;
    }
    memcpy(g_disk + lba * 512u, buf, 512u);
    return 0;
}

/* ---- swap ---- */
#define SLOTS (1u << 18)   /* 1 GiB */
static int no_io(void *ctx, uint32_t slot, void *page, int write) {
    (void)ctx, (void)slot, (void)page, (void)write;
    return 0;
}

static int swap_pair(uint32_t ops) {
    uint32_t slot;

    while (ops--) {
        if (vibeos_swap_alloc(&slot) != 0 || vibeos_swap_free(slot) != 0) {
            return -1;
        }
    }
    return 0;
}

static int swap_refused(uint32_t ops) {
    uint32_t slot;

    while (ops--) {
        if (vibeos_swap_alloc(&slot) == 0) {
            return -1;
        }
    }
    return 0;
}

static void swap(void) {
    uint8_t *map = calloc(1, SLOTS / 8u);
    uint32_t slot, n = 0;

    if (!map || vibeos_swapmap_init(map, SLOTS, no_io, 0) != 0) {
        g_bad = 1;
        return;
    }
    measure("swap_pair_free_slots", vibeos_swap_free_slots(), 4, swap_pair);
    for (; n < SLOTS / 2u; n++) {
        (void)vibeos_swap_alloc(&slot);
    }
    measure("swap_pair_free_slots", vibeos_swap_free_slots(), 4, swap_pair);
    while (vibeos_swap_free_slots() > 1u) {
        (void)vibeos_swap_alloc(&slot);
    }
    measure("swap_pair_free_slots", vibeos_swap_free_slots(), 4, swap_pair);
    (void)vibeos_swap_alloc(&slot);
    measure("swap_refused_when_full", 0, 200, swap_refused);
    free(map);
}

/* ---- frames ---- */
#define FRAMES 32768u   /* 128 MiB */
#define FRAME_BASE 0x100000ull
static uint8_t *g_ram;
static uint32_t g_run;

static void *ram_at(uint64_t phys) {
    return g_ram + (phys - FRAME_BASE);
}

static int frame_pair(uint32_t ops) {
    while (ops--) {
        uint64_t f = vibeos_frame_alloc(VIBEOS_FRAME_ALLOCATED);

        if (!f) {
            return -1;
        }
        (void)vibeos_frame_put(f);
    }
    return 0;
}

static int run_pair(uint32_t ops) {
    while (ops--) {
        uint64_t f = vibeos_frame_alloc_contig(g_run, VIBEOS_FRAME_ALLOCATED);
        uint32_t i;

        if (!f) {
            return -1;
        }
        for (i = 0; i < g_run; i++) {
            (void)vibeos_frame_put(f + i * 4096ull);
        }
    }
    return 0;
}

static int run_refused(uint32_t ops) {
    while (ops--) {
        if (vibeos_frame_alloc_contig(g_run, VIBEOS_FRAME_ALLOCATED) != 0) {
            return -1;
        }
    }
    return 0;
}

static void frames(void) {
    vibeos_frame_t *table = calloc(FRAMES, sizeof(*table));
    uint64_t *all = calloc(FRAMES, sizeof(*all));
    uint32_t i, n;

    g_ram = malloc((size_t)FRAMES * 4096u);
    if (!table || !all || !g_ram ||
        vibeos_frame_init(FRAME_BASE, (uint64_t)FRAMES * 4096u, table, FRAMES, ram_at) != 0) {
        g_bad = 1;
        return;
    }
    memset(g_ram, 0, (size_t)FRAMES * 4096u);
    /* A frame handed out for the first time has no poison to look at; one that
     * was released has. The release's own fill is in the second only. */
    {
        uint64_t began = now_ns();

        for (n = 0; n < 4096u; n++) {
            all[n] = vibeos_frame_alloc(VIBEOS_FRAME_ALLOCATED);
        }
        printf("%-28s %10u %12.0f\n", "frame_never_used", n, (double)(now_ns() - began) / n);
        began = now_ns();
        for (i = 0; i < n; i++) {
            (void)vibeos_frame_put(all[i]);
        }
        printf("%-28s %10u %12.0f\n", "frame_put_with_poison", n, (double)(now_ns() - began) / n);
        began = now_ns();
        for (i = 0; i < n; i++) {
            all[i] = vibeos_frame_alloc(VIBEOS_FRAME_ALLOCATED);
        }
        printf("%-28s %10u %12.0f\n", "frame_checked_for_poison", n, (double)(now_ns() - began) / n);
        for (i = 0; i < n; i++) {
            (void)vibeos_frame_put(all[i]);
        }
    }
    measure("frame_pair", 1, 100, frame_pair);
    for (g_run = 2; g_run <= 64u; g_run *= 32u) {
        measure("run_pair_memory_whole", g_run, 5, run_pair);
    }
    /* Every other frame taken, but for a run of 64 at the far end. */
    for (n = 0; (all[n] = vibeos_frame_alloc(VIBEOS_FRAME_ALLOCATED)) != 0; n++) {
    }
    for (i = 0; i < n; i++) {
        uint32_t at = (uint32_t)((all[i] - FRAME_BASE) / 4096u);

        if ((at & 1u) != 0u || at >= FRAMES - 64u) {
            (void)vibeos_frame_put(all[i]);
        }
    }
    measure("frame_pair_in_pieces", 1, 100, frame_pair);
    for (g_run = 2; g_run <= 64u; g_run *= 32u) {
        measure("run_pair_at_the_far_end", g_run, 5, run_pair);
    }
    g_run = 128;
    measure("run_refused_in_pieces", g_run, 5, run_refused);
    free(table);
    free(all);
    free(g_ram);
}

/* ---- the page cache, by how full it is ---- */
#define PAGES 8192u
static uint32_t g_resident;

static int page_from_nowhere(void *ctx, uint32_t file, uint64_t off, uint64_t phys) {
    (void)ctx, (void)file, (void)off, (void)phys;
    g_cmds++;
    return 0;
}

static int page_found(uint32_t ops) {
    static uint32_t at;

    while (ops--) {
        uint64_t phys;

        at = (at + 7919u) % g_resident;
        if (vibeos_cache_get_ref(1u + at % 16u, (uint64_t)(at / 16u) * 4096u, &phys) != 0) {
            return -1;
        }
        (void)vibeos_frame_put(phys);
    }
    return 0;
}

static void pages(void) {
    vibeos_frame_t *table = calloc(FRAMES, sizeof(*table));
    vibeos_cache_entry_t *cache = calloc(PAGES, sizeof(*cache));

    g_ram = calloc(FRAMES, 4096u);
    if (!table || !cache || !g_ram ||
        vibeos_frame_init(FRAME_BASE, (uint64_t)FRAMES * 4096u, table, FRAMES, ram_at) != 0) {
        g_bad = 1;
        return;
    }
    vibeos_cache_init(cache, PAGES, page_from_nowhere, 0);
    for (g_resident = PAGES / 8u; g_resident < PAGES; g_resident *= 7u) {
        uint32_t i;

        for (i = 0; i < g_resident; i++) {
            uint64_t phys;

            (void)vibeos_cache_get(1u + i % 16u, (uint64_t)(i / 16u) * 4096u, &phys);
        }
        measure("page_found_of_8192_held", vibeos_cache_resident(), 1000, page_found);
    }
    vibeos_cache_init(cache, PAGES, page_from_nowhere, 0);
    free(table);
    free(cache);
    free(g_ram);
}

/* ---- the timers' part of a tick ---- */
static uint64_t g_now;

static int fired(const vibeos_ptimer_fire_t *f) {
    (void)f;
    return 0;
}

static int tick(uint32_t ops) {
    while (ops--) {
        vibeos_ptimer_tick(++g_now, fired);
    }
    return 0;
}

static void timers(void) {
    uint64_t left, every;
    uint32_t i;
    int32_t id;

    vibeos_ptimer_reset();
    measure("tick_timers_armed", 0, 1000, tick);
    for (i = 0; i < VIBEOS_PTIMER_MAX; i++) {
        if (vibeos_ptimer_create(1u + i / 16u, VIBEOS_PCLOCK_REAL, VIBEOS_PTIMER_SIGNAL, 0, 0, 14u, 0, &id) != 0 ||
            vibeos_ptimer_set(1u + i / 16u, id, 1ull << 40, 0, 0, g_now, &left, &every) != 0) {
            g_bad = 1;
            return;
        }
        if (i == 0u) {
            measure("tick_timers_armed", 1, 1000, tick);
        }
    }
    measure("tick_timers_armed", i, 1000, tick);
    vibeos_ptimer_reset();
}

/* ---- the log kept on disk ---- */
static vibeos_logsink_dev_t g_log;

static int log_attach(uint32_t ops) {
    while (ops--) {
        vibeos_logsink_reset();
        if (vibeos_logsink_attach(&g_log) != 0) {
            return -1;
        }
    }
    return 0;
}

static int log_line(uint32_t ops) {
    static const char line[] = "[INFO] a line of the length most of them have, a0=0x0000000000000001";

    while (ops--) {
        if (vibeos_logsink_write(line, sizeof(line) - 1u) != 0) {
            return -1;
        }
    }
    return 0;
}

static void logs(void) {
    uint32_t mib;

    g_log.read = disk_read;
    g_log.read_many = disk_read_many;
    g_log.write = disk_write;
    for (mib = 1; mib <= 64u; mib *= 4u) {
        g_sectors = mib * 2048ull;
        g_log.sectors = g_sectors;
        g_disk = calloc(g_sectors, 512u);
        if (!g_disk) {
            g_bad = 1;
            return;
        }
        measure("log_attach_mib", mib, 1, log_attach);
        if (mib == 4u) {
            measure("log_line", 1, 100, log_line);
        }
        free(g_disk);
    }
}

/* ---- the filesystems the boot reads a file from ---- */
#define CACHE_SLOTS 512u   /* the boot disk's */
static vibeos_blockcache_t g_bc;
static vibeos_blockdev_t g_dev;
static vibeos_block_slot_t g_slots[CACHE_SLOTS];
static uint8_t g_slot_data[CACHE_SLOTS][VIBEOS_BLOCK_SIZE];
static vibeos_fsmount_t g_mnt;
static vibeos_fs_node_t g_file;
static const char *g_name;
static uint32_t g_piece;
static int g_random;
static uint8_t g_buf[65536];
#define FILE_BYTES (4u << 20)

static uint8_t byte_at(uint64_t off) {
    return (uint8_t)((off * 7u) ^ (off >> 12));
}

static int load(const char *path) {
    FILE *f = fopen(path, "rb");
    long n;
    uint32_t i;

    if (!f) {
        return -1;
    }
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    rewind(f);
    g_sectors = (uint64_t)n / 512u;
    g_disk = malloc((size_t)n);
    if (!g_disk || fread(g_disk, 1, (size_t)n, f) != (size_t)n) {
        fclose(f);
        return -1;
    }
    fclose(f);
    memset(&g_dev, 0, sizeof(g_dev));
    g_dev.read = disk_read;
    g_dev.read_many = disk_read_many;
    g_dev.sectors = g_sectors;
    for (i = 0; i < CACHE_SLOTS; i++) {
        g_slots[i].data = g_slot_data[i];
    }
    return vibeos_blockcache_init(&g_bc, &g_dev, g_slots, CACHE_SLOTS);
}

static int read_pieces(uint32_t ops) {
    static uint64_t at;
    static uint32_t rnd = 12345u;

    while (ops--) {
        if (g_random) {
            rnd = rnd * 1103515245u + 12345u;
            at = (uint64_t)((rnd >> 8) % (FILE_BYTES / g_piece)) * g_piece;
        } else if (at + g_piece > FILE_BYTES) {
            at = 0;
        }
        if (vibeos_fs_read_at(&g_mnt, &g_file, at, g_buf, g_piece) != (long)g_piece ||
            g_buf[0] != byte_at(at) || g_buf[g_piece - 1u] != byte_at(at + g_piece - 1u)) {
            return -1;
        }
        at += g_piece;
    }
    return 0;
}

static int look_up(uint32_t ops) {
    vibeos_fs_node_t n;

    while (ops--) {
        if (vibeos_fs_lookup(&g_mnt, g_name, &n) != 0) {
            return -1;
        }
    }
    return 0;
}

static void read_file(const char *fs, const char *name) {
    char what[64];

    if (vibeos_fs_lookup(&g_mnt, name, &g_file) != 0 || g_file.size != FILE_BYTES) {
        printf("%s: no %s of the size it was made\n", fs, name);
        g_bad = 1;
        return;
    }
    for (g_random = 0; g_random < 2; g_random++) {
        for (g_piece = 4096; g_piece <= 65536u; g_piece *= 16u) {
            snprintf(what, sizeof(what), "%s_%s_%s", fs, name, g_random ? "random" : "in_order");
            measure(what, g_piece, 16, read_pieces);
        }
    }
}

static uint32_t le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void put32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

/* No tool puts a file into an exFAT image without mounting it, so this does:
 * its clusters `stride` apart, chained in the table, and its three entries at
 * the end of the root. The volume is the real mkfs.exfat's. */
static int exfat_put(const char *name, uint32_t first, uint32_t stride) {
    uint32_t fat = le32(g_disk + 80), heap = le32(g_disk + 88), root = le32(g_disk + 96);
    uint32_t cluster = 512u << g_disk[109], n = FILE_BYTES / cluster, i, k;
    uint8_t *e = g_disk + heap * 512ull + (uint64_t)(root - 2u) * cluster;
    uint16_t sum = 0;

    if (g_disk[108] != 9u || (first + n * stride) > le32(g_disk + 92)) {
        return -1;
    }
    for (i = 0; i < n; i++) {
        uint32_t c = first + i * stride;
        uint8_t *at = g_disk + heap * 512ull + (uint64_t)(c - 2u) * cluster;

        put32(g_disk + fat * 512ull + c * 4ull, i + 1u < n ? c + stride : 0xFFFFFFFFu);
        for (k = 0; k < cluster; k++) {
            at[k] = byte_at((uint64_t)i * cluster + k);
        }
    }
    while (e[0] != 0u) {
        e += 32;
    }
    memset(e, 0, 96);
    e[0] = 0x85;
    e[1] = 2;
    e[4] = 0x20;
    e[32] = 0xC0;
    e[33] = 1;            /* allocated, and its clusters are in the table */
    e[35] = (uint8_t)strlen(name);
    put32(e + 40, FILE_BYTES);
    put32(e + 52, first);
    put32(e + 56, FILE_BYTES);
    e[64] = 0xC1;
    for (i = 0; name[i]; i++) {
        e[66 + 2u * i] = (uint8_t)name[i];
    }
    for (i = 0; i < 96u; i++) {
        if (i != 2u && i != 3u) {
            sum = (uint16_t)(((sum & 1u) ? 0x8000u : 0u) + (sum >> 1) + e[i]);
        }
    }
    e[2] = (uint8_t)sum;
    e[3] = (uint8_t)(sum >> 8);
    return 0;
}

/* The one run of `file`'s data told as 64 adjacent ones: the same bytes in the
 * same place, and a list of runs as long as a file in pieces has. ntfscp lays a
 * file in one, and nothing here can make it do otherwise. */
static int ntfs_split(const char *file) {
    uint64_t at;
    uint32_t len = (uint32_t)strlen(file), i;

    for (at = 0; at + 1024u <= g_sectors * 512u; at += 1024u) {
        uint8_t *r = g_disk + at, *a, *data = 0;
        uint32_t usa = r[4] | ((uint32_t)r[5] << 8), off = r[20] | ((uint32_t)r[21] << 8);
        int named = 0;

        if (memcmp(r, "FILE", 4) != 0 || usa > 64u || off > 512u) {
            continue;
        }
        for (i = 0; i < 2u; i++) {
            memcpy(r + 510u + 512u * i, r + usa + 2u + 2u * i, 2);
        }
        for (a = r + off; a < r + 960 && le32(a) != 0xFFFFFFFFu && le32(a + 4) >= 24u; a += le32(a + 4)) {
            if (le32(a) == 0x30u && a[24 + 64] == len) {
                for (named = 1, i = 0; i < len; i++) {
                    named &= a[24 + 66 + 2u * i] == (uint8_t)file[i];
                }
            }
            data = le32(a) == 0x80u && a[8] == 1u ? a : data;
        }
        if (named && data) {
            uint8_t *run = data + (data[32] | ((uint32_t)data[33] << 8));
            uint32_t ln = run[0] & 15u, on = run[0] >> 4, pos = 0, start = 0, size;

            for (i = 0; i < on; i++) {
                start |= (uint32_t)run[1u + ln + i] << (8u * i);
            }
            run[pos++] = 0x41;
            run[pos++] = 16;
            put32(run + pos, start);
            for (pos += 4, i = 1; i < 64u; i++) {
                run[pos++] = 0x11;
                run[pos++] = 16;
                run[pos++] = 16;
            }
            run[pos++] = 0;
            size = ((uint32_t)(run + pos - data) + 7u) & ~7u;
            if (data + size + 8 > r + 1022) {
                return -1;
            }
            put32(data + 4, size);
            put32(data + size, 0xFFFFFFFFu);
            put32(r + 24, (uint32_t)(data + size + 8 - r));
        }
        for (i = 0; i < 2u; i++) {
            memcpy(r + usa + 2u + 2u * i, r + 510u + 512u * i, 2);
            memcpy(r + 510u + 512u * i, r + usa, 2);
        }
        if (named && data) {
            return 0;
        }
    }
    return -1;
}

static int ntfs_open(vibeos_ntfs_t *ntfs, const char *path, int split) {
    memset(&g_mnt, 0, sizeof(g_mnt));
    if (load(path) == 0 && (!split || ntfs_split("pieces") == 0) && vibeos_ntfs_mount(ntfs, &g_bc, 0) == 0 &&
        vibeos_fs_mount(&g_mnt, vibeos_ntfs_ops(), ntfs, "ntfs") == 0) {
        return 0;
    }
    printf("ntfs: %s was not mounted\n", path);
    g_bad = 1;
    return -1;
}

int main(int argc, char **argv) {
    static vibeos_exfat_t exfat;
    static vibeos_ntfs_t ntfs;

    if (argc != 4) {
        fprintf(stderr, "usage: %s <exfat image> <ntfs image> <ntfs image, 200 names>\n", argv[0]);
        return 2;
    }
    setvbuf(stdout, 0, _IOLBF, 0);
    printf("%-28s %10s %12s %12s %10s\n", "what", "of", "median ns", "p95 ns", "commands");
    swap();
    frames();
    pages();
    timers();
    logs();

    if (load(argv[1]) != 0 || exfat_put("whole", 100, 1) != 0 || exfat_put("pieces", 3001, 2) != 0 ||
        vibeos_exfat_mount(&exfat, &g_bc, 0) != 0 ||
        vibeos_fs_mount(&g_mnt, vibeos_exfat_ops(), &exfat, "exfat") != 0) {
        printf("exfat: the image was not mounted\n");
        g_bad = 1;
    } else {
        read_file("exfat", "whole");
        read_file("exfat", "pieces");
    }
    free(g_disk);

    if (ntfs_open(&ntfs, argv[2], 1) == 0) {
        read_file("ntfs", "whole");
        read_file("ntfs", "pieces");
        g_name = "whole";
        measure("ntfs_lookup_among", 2, 20, look_up);
    }
    free(g_disk);
    if (ntfs_open(&ntfs, argv[3], 0) == 0) {
        g_name = "f1";
        measure("ntfs_lookup_first_among", 202, 20, look_up);
        g_name = "whole";
        measure("ntfs_lookup_last_among", 202, 20, look_up);
    }
    free(g_disk);
    printf("bench_layers=%s\n", g_bad ? "FAIL" : "ran");
    return g_bad;
}
