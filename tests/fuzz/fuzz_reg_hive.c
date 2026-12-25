/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Coverage-guided fuzzing for the registry's hive reader (M-172). An input is
 * a hive's records; the header is made here, because its checksum would refuse
 * every mutation before a record was read - whoever writes a hive by hand
 * writes the checksum too.
 *
 * Besides not faulting, a hive that loads has one answer: saved, loaded again
 * and saved again it is the same bytes. */

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "vibeos/nt_layout.h"
#include "vibeos/ntreg.h"

#define HEADER 32u
#define MAX_INPUT 65536u
#define MAX_IMAGE (MAX_INPUT * 2u)   /* a save adds nothing a load did not read */

typedef struct {
    uint8_t bytes[MAX_IMAGE];
    uint32_t len;
} image_t;

static image_t g_first, g_again;
static vibeos_reg_key_t g_top;
static int g_ready;

static void *page_alloc(void) { return aligned_alloc(4096u, 4096u); }
static void page_free(void *p) { free(p); }
static void nothing(void) {}
static uint64_t now(void) { return 1u; }

static void put(uint8_t *b, uint64_t v, uint32_t n) {
    uint32_t i;

    for (i = 0; i < n; i++) {
        b[i] = (uint8_t)(v >> (8u * i));
    }
}

static int collect(void *ctx, const void *buf, uint32_t len) {
    image_t *o = (image_t *)ctx;

    if (len > MAX_IMAGE - o->len) {
        return -1;
    }
    memcpy(o->bytes + o->len, buf, len);
    o->len += len;
    return 0;
}

/* The records a well-formed input holds; whatever a malformed one gives, the
 * reader's own walk is what refuses it. */
static uint32_t count_records(const uint8_t *p, size_t size) {
    size_t at = 0;
    uint32_t n = 0;

    while (at < size) {
        n++;
        if (p[at] == 'V' && size - at >= 12u) {
            at += 12u + (size_t)(p[at + 2u] | ((uint32_t)p[at + 3u] << 8)) +
                  (size_t)(p[at + 8u] | ((uint32_t)p[at + 9u] << 8) | ((uint32_t)p[at + 10u] << 16) |
                           ((uint32_t)p[at + 11u] << 24));
        } else if (p[at] == 'K' && size - at >= 16u) {
            at += 16u + (size_t)(p[at + 4u] | ((uint32_t)p[at + 5u] << 8));
        } else {
            break;
        }
    }
    return n;
}

static void wrong(const char *what) {
    fprintf(stderr, "REG_HIVE_WRONG: %s\n", what);
    __builtin_trap();
}

static void save(image_t *o) {
    o->len = 0;
    if (vibeos_reg_save(g_top, collect, o) != VIBEOS_STATUS_SUCCESS) {
        wrong("a hive that loaded does not save");
    }
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    static const uint16_t machine[] = { 'M', 'a', 'c', 'h', 'i', 'n', 'e' };
    static const uint16_t name[] = { 'f' };
    uint64_t sum = 0xCBF29CE484222325ull;
    uint8_t *img;
    size_t i;

    if (!data || size > MAX_INPUT) {
        return 0;
    }
    if (!g_ready) {
        vibeos_reg_env_t env = { page_alloc, page_free, nothing, nothing, now, 0 };
        vibeos_reg_key_t m;
        uint32_t how;

        vibeos_reg_init(&env);
        if (vibeos_reg_open(vibeos_reg_root(), machine, 7u, &m) != VIBEOS_STATUS_SUCCESS ||
            vibeos_reg_create(m, name, 1u, 0u, &g_top, &how) != VIBEOS_STATUS_SUCCESS) {
            wrong("no key to load under");
        }
        g_ready = 1;
    }
    /* On its own, so that a byte past its end is the sanitizer's. */
    img = (uint8_t *)malloc(HEADER + size);
    if (!img) {
        return 0;
    }
    for (i = 0; i < size; i++) {
        sum = (sum ^ data[i]) * 0x100000001B3ull;
    }
    memcpy(img, "VREG", 4u);
    put(img + 4u, 1u, 4u);
    put(img + 8u, count_records(data, size), 4u);
    put(img + 12u, 0u, 4u);
    put(img + 16u, size, 8u);
    put(img + 24u, sum, 8u);
    memcpy(img + HEADER, data, size);
    if (vibeos_reg_load(g_top, img, HEADER + size) == VIBEOS_STATUS_SUCCESS) {
        save(&g_first);
        if (vibeos_reg_load(g_top, g_first.bytes, g_first.len) != VIBEOS_STATUS_SUCCESS) {
            wrong("a hive just saved does not load");
        }
        save(&g_again);
        if (g_again.len != g_first.len || memcmp(g_again.bytes, g_first.bytes, g_first.len) != 0) {
            wrong("saved twice, two answers");
        }
    }
    free(img);
    return 0;
}
