/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <stddef.h>

/* Eight bytes at a time, by the string instructions. The compiler calls these for
 * every local it has to clear (-ftrivial-auto-var-init, M-181), and at -O0 a loop
 * over bytes made that the most of a system call: clang's Debug kernel spent
 * twice the cycles on its cheapest one from the day the flag went in. The
 * direction flag is clear wherever this runs - the ABI says so, and both ways
 * into the kernel see to it. */
static void copy_up(unsigned char *d, const unsigned char *s, size_t n) {
    size_t words = n / 8u, rest = n % 8u;

    __asm__ __volatile__("rep movsq" : "+D"(d), "+S"(s), "+c"(words)::"memory");
    __asm__ __volatile__("rep movsb" : "+D"(d), "+S"(s), "+c"(rest)::"memory");
}

void *memcpy(void *dest, const void *src, size_t n) {
    unsigned char *d = (unsigned char *)dest;
    const unsigned char *s = (const unsigned char *)src;
    size_t i;

    if (!d || !s || n == 0 || d == s) {
        return dest;
    }

    /* Upwards unless the destination begins inside the source (it is also
     * memmove): below it, the difference wraps to more than any length. */
    if ((size_t)d - (size_t)s >= n) {
        copy_up(d, s, n);
        return dest;
    }

    for (i = n; i > 0; i--) {
        d[i - 1] = s[i - 1];
    }
    return dest;
}

void *memmove(void *dest, const void *src, size_t n) {
    return memcpy(dest, src, n);
}

void *memset(void *dest, int c, size_t n) {
    unsigned char *d = (unsigned char *)dest;
    unsigned long long v = 0x0101010101010101ull * (unsigned char)c;
    size_t words = n / 8u, rest = n % 8u;

    if (!d || n == 0) {
        return dest;
    }

    __asm__ __volatile__("rep stosq" : "+D"(d), "+c"(words) : "a"(v) : "memory");
    __asm__ __volatile__("rep stosb" : "+D"(d), "+c"(rest) : "a"(v) : "memory");
    return dest;
}

int memcmp(const void *a, const void *b, size_t n) {
    const unsigned char *x = (const unsigned char *)a;
    const unsigned char *y = (const unsigned char *)b;
    size_t i;

    if (n == 0 || x == y) {
        return 0;
    }

    for (i = 0; i < n; i++) {
        if (x[i] != y[i]) {
            return (int)x[i] - (int)y[i];
        }
    }
    return 0;
}
