/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Writes an installed disk's GPT into an image file with the kernel's own
 * writer and layout (hierarchy F4 step 1), so that somebody else's tool -
 * sfdisk, sgdisk - can say what it reads there (scripts/dev/verify-gpt-layout.sh).
 * A fixture this project writes can only prove the writer matches the
 * fixture; the ISO9660 driver refused every ISO for months behind one.
 * Built for the guest too, as /usr/sbin/vibeos-gpt, the installer's table
 * writer (F4 step 2): one writer, run where the disk is.
 *
 *   vibeos_gpt_layout <image> <layout.txt>
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "vibeos/blockdev.h"
#include "vibeos/disklayout.h"
#include "vibeos/parttab.h"

#define SLOTS 64u

static FILE *g_f;

static int img_read(void *ctx, uint64_t lba, void *buf) {
    (void)ctx;
    if (fseek(g_f, (long)(lba * 512u), SEEK_SET) != 0) {
        return -1;
    }
    return fread(buf, 1, 512, g_f) == 512 ? 0 : -1;
}

static int img_write(void *ctx, uint64_t lba, const void *buf) {
    (void)ctx;
    if (fseek(g_f, (long)(lba * 512u), SEEK_SET) != 0) {
        return -1;
    }
    return fwrite(buf, 1, 512, g_f) == 512 ? 0 : -1;
}

int main(int argc, char **argv) {
    static uint8_t data[SLOTS][512];
    static vibeos_block_slot_t slots[SLOTS];
    static char text[4096];
    vibeos_blockdev_t dev;
    vibeos_blockcache_t bc;
    vibeos_parttable_t table;
    vibeos_parttab_guard_t guard;
    vibeos_parttab_result_t r;
    uint8_t guid[16] = {0x56, 0x49, 0x42, 0x45, 0x4f, 0x53, 0x2d, 0x46,
                        0x34, 0x2d, 0x74, 0x65, 0x73, 0x74, 0x00, 0x01};
    const char *why = "";
    uint32_t sum, i;
    size_t n;
    long size;
    FILE *lf;

    if (argc != 3 || !(g_f = fopen(argv[1], "r+b")) || !(lf = fopen(argv[2], "rb"))) {
        fprintf(stderr, "usage: vibeos_gpt_layout <image> <layout.txt>\n");
        return 2;
    }
    /* The disk's GUID from the system's random source, as a version-4 UUID:
     * two installed disks in one machine must not share it. The fixed value
     * above stays only where there is no such source. */
    {
        FILE *rnd = fopen("/dev/urandom", "rb");

        if (rnd) {
            if (fread(guid, 1, sizeof(guid), rnd) == sizeof(guid)) {
                guid[7] = (uint8_t)((guid[7] & 0x0Fu) | 0x40u);
                guid[8] = (uint8_t)((guid[8] & 0x3Fu) | 0x80u);
            }
            fclose(rnd);
        }
    }
    n = fread(text, 1, sizeof(text) - 1u, lf);
    text[n] = 0;
    fclose(lf);
    fseek(g_f, 0, SEEK_END);
    size = ftell(g_f);
    if (vibeos_disklayout_parse(text, (uint64_t)size / 512u, &table, &why) != 0) {
        printf("layout refused: %s\n", why);
        return 1;
    }
    memset(&dev, 0, sizeof(dev));
    dev.read = img_read;
    dev.write = img_write;
    dev.sectors = (uint64_t)size / 512u;
    for (i = 0; i < SLOTS; i++) {
        slots[i].data = data[i];
    }
    memset(&guard, 0, sizeof(guard));
    if (vibeos_blockcache_init(&bc, &dev, slots, SLOTS) != 0 ||
        vibeos_parttab_checksum(&bc, dev.sectors, &sum) != 0) {
        printf("cannot read the image\n");
        return 1;
    }
    r = vibeos_parttab_write_gpt(&bc, dev.sectors, &table, &guard, guid, sum);
    if (r != VIBEOS_PARTTAB_OK || vibeos_blockcache_flush(&bc) != 0) {
        printf("write refused: %s\n", vibeos_parttab_result_name(r));
        return 1;
    }
    for (i = 0; i < table.count; i++) {
        printf("part %u name=%s first=%llu sectors=%llu role=%d\n", i + 1u, table.entry[i].name,
               (unsigned long long)table.entry[i].first_lba,
               (unsigned long long)table.entry[i].sector_count,
               (int)vibeos_disklayout_role(&table.entry[i]));
    }
    fclose(g_f);
    return 0;
}
