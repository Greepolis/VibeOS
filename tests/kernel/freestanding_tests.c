/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The mem* the kernel and the bootloader are linked with, against the host's own,
 * for every short length, every alignment and every overlap: nothing else here
 * runs them, because a host program is linked with the C library's. */
#include <stdio.h>
#include <string.h>

int test_freestanding(void);

#define memcpy fr_memcpy
#define memmove fr_memmove
#define memset fr_memset
#define memcmp fr_memcmp
void *fr_memcpy(void *dest, const void *src, size_t n);
void *fr_memmove(void *dest, const void *src, size_t n);
void *fr_memset(void *dest, int c, size_t n);
int fr_memcmp(const void *a, const void *b, size_t n);
#include "../../boot/freestanding_runtime.c"
#undef memcpy
#undef memmove
#undef memset
#undef memcmp

#define ROOM 160u

static void fill(unsigned char *a, unsigned char *b) {
    unsigned i;

    for (i = 0; i < ROOM; i++) {
        a[i] = b[i] = (unsigned char)(i * 7u + 3u);
    }
}

int test_freestanding(void) {
    unsigned char ours[ROOM], theirs[ROOM];
    unsigned d, s, n;

    for (n = 0; n <= 70u; n++) {
        for (d = 0; d < 17u; d++) {
            fill(ours, theirs);
            if (fr_memset(ours + d, 0x1A5, n) != ours + d) {
                printf("FAIL:freestanding memset returns where it wrote\n");
                return -1;
            }
            memset(theirs + d, 0xA5, n);
            if (memcmp(ours, theirs, ROOM) != 0) {
                printf("FAIL:freestanding memset of %u at %u\n", n, d);
                return -1;
            }
            for (s = 0; s < 40u; s++) {
                fill(ours, theirs);
                (void)fr_memmove(ours + d * 3u, ours + s, n);
                memmove(theirs + d * 3u, theirs + s, n);
                if (memcmp(ours, theirs, ROOM) != 0) {
                    printf("FAIL:freestanding %u bytes from %u to %u, overlapping or not\n", n, s, d * 3u);
                    return -1;
                }
            }
        }
    }
    if (fr_memcmp("abc", "abd", 3) >= 0 || fr_memcmp("abc", "abd", 2) != 0 ||
        fr_memcmp("\xff", "\x01", 1) <= 0) {
        printf("FAIL:freestanding memcmp compares unsigned bytes\n");
        return -1;
    }
    return 0;
}
