/* SPDX-License-Identifier: GPL-3.0-or-later */
/* UTF-7 (RFC 2152), code page 65000, as Windows converts it. Ours, for
 * kernel32's WideCharToMultiByte and MultiByteToWideChar (WO-119).
 *
 * Both return how many units the whole result takes, and set *full if `cap` is
 * not zero and it did not fit; what fitted is written all the same. With `cap`
 * zero nothing is. */

#include "rtl_internal.h"

static const char g_b64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

/* Written as itself: letters, digits, white space, NUL and Set D's punctuation. */
static int direct(uint32_t c) {
    static const char set[] = "\t\n\r '(),-./:?";
    uint32_t i;

    if (c == 0u || (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')) {
        return 1;
    }
    for (i = 0; set[i]; i++) {
        if ((uint32_t)(unsigned char)set[i] == c) {
            return 1;
        }
    }
    return 0;
}

static int b64_value(uint32_t c) {
    uint32_t i;

    for (i = 0; i < 64u; i++) {
        if ((uint32_t)(unsigned char)g_b64[i] == c) {
            return (int)i;
        }
    }
    return -1;
}

typedef struct {
    char *out;
    uint32_t cap, n;
    int full;
} sink_t;

/* `k` characters that go in together or not at all. */
static void put(sink_t *s, const char *c, uint32_t k) {
    uint32_t i;

    if (s->cap != 0u && (s->full || s->cap - s->n < k)) {
        s->full = 1;
        return;
    }
    for (i = 0; i < k; i++) {
        if (s->cap != 0u) {
            s->out[s->n] = c[i];
        }
        s->n++;
    }
}

static void put1(sink_t *s, char c) {
    put(s, &c, 1u);
}

/* The end of a base64 run: the bits left over, padded, and the '-'. */
static void run_end(sink_t *s, uint32_t bits, uint32_t have) {
    char c[2];

    if (have != 0u) {
        c[0] = g_b64[(bits << (6u - have)) & 63u];
        c[1] = '-';
        put(s, c, 2u);
    } else {
        put1(s, '-');
    }
}

RTL_API uint32_t vibeos_ntdll_to_utf7(const vibeos_wchar_t *w, uint32_t wn, char *out, uint32_t cap, int *full) {
    sink_t s = { out, cap, 0, 0 };
    uint32_t i, bits = 0, have = 0;
    int in = 0;

    for (i = 0; i < wn && !s.full; i++) {
        uint32_t c = w[i];

        if (direct(c) || c == '+') {
            if (in) {
                run_end(&s, bits, have);
                in = 0;
            }
            put1(&s, (char)c);
            if (c == '+') {
                put1(&s, '-');
            }
            continue;
        }
        if (!in) {
            put1(&s, '+');
            in = 1;
            bits = have = 0;
        }
        bits = (bits << 16) | c;
        for (have += 16u; have >= 6u; have -= 6u) {
            put1(&s, g_b64[(bits >> (have - 6u)) & 63u]);
        }
    }
    if (in && !s.full) {
        run_end(&s, bits, have);
    }
    *full = s.full;
    return s.n;
}

/* A '-' ends a run and is dropped; so are the bits of half a character then,
 * and at any other ASCII character that ends one. After a byte past 0x7F,
 * which stands for itself, Windows goes on with them in the next run. */
RTL_API uint32_t vibeos_ntdll_from_utf7(const char *in, uint32_t n, vibeos_wchar_t *out, uint32_t cap, int *full) {
    uint32_t i, made = 0, bits = 0, have = 0;
    int run = 0, empty = 0;

    *full = 0;
    for (i = 0; i < n; i++) {
        uint32_t c = (unsigned char)in[i], u = c;
        int v = run ? b64_value(c) : -1;

        if (run && c == '-') {
            run = 0;
            bits = have = 0;
            if (!empty) {
                continue;
            }
            u = '+';
        } else if (v >= 0) {
            empty = 0;
            bits = (bits << 6) | (uint32_t)v;
            have += 6u;
            if (have < 16u) {
                continue;
            }
            have -= 16u;
            u = (bits >> have) & 0xFFFFu;
        } else if (!run && c == '+') {
            run = empty = 1;
            continue;
        } else if (run) {
            run = 0;
            if (c < 0x80u) {
                bits = have = 0;
            }
        }
        if (cap != 0u) {
            if (made == cap) {
                *full = 1;
                return made;
            }
            out[made] = (vibeos_wchar_t)u;
        }
        made++;
    }
    return made;
}
