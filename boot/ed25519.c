/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SHA-512 (FIPS 180-4) and Ed25519 verification (RFC 8032), for the loader.
 *
 * The field and group arithmetic follows TweetNaCl, which is in the public
 * domain (Bernstein, van Gastel, Janssen, Lange, Schwabe, Smetsers:
 * "TweetNaCl: A crypto library in 100 tweets"): sixteen limbs of sixteen bits
 * in 64-bit integers, one ladder, no tables. It is small enough to read, and
 * a boot verifies one signature. Two changes: a carry is multiplied out
 * rather than shifted left, because shifting a negative number left is
 * undefined; and S is refused unless it is below the group's order, as
 * RFC 8032 asks and TweetNaCl does not. */
#include "ed25519.h"

#include "boot_mem.h"

static const uint64_t sha512_k[80] = {
    0x428a2f98d728ae22ull, 0x7137449123ef65cdull, 0xb5c0fbcfec4d3b2full,
    0xe9b5dba58189dbbcull, 0x3956c25bf348b538ull, 0x59f111f1b605d019ull,
    0x923f82a4af194f9bull, 0xab1c5ed5da6d8118ull, 0xd807aa98a3030242ull,
    0x12835b0145706fbeull, 0x243185be4ee4b28cull, 0x550c7dc3d5ffb4e2ull,
    0x72be5d74f27b896full, 0x80deb1fe3b1696b1ull, 0x9bdc06a725c71235ull,
    0xc19bf174cf692694ull, 0xe49b69c19ef14ad2ull, 0xefbe4786384f25e3ull,
    0x0fc19dc68b8cd5b5ull, 0x240ca1cc77ac9c65ull, 0x2de92c6f592b0275ull,
    0x4a7484aa6ea6e483ull, 0x5cb0a9dcbd41fbd4ull, 0x76f988da831153b5ull,
    0x983e5152ee66dfabull, 0xa831c66d2db43210ull, 0xb00327c898fb213full,
    0xbf597fc7beef0ee4ull, 0xc6e00bf33da88fc2ull, 0xd5a79147930aa725ull,
    0x06ca6351e003826full, 0x142929670a0e6e70ull, 0x27b70a8546d22ffcull,
    0x2e1b21385c26c926ull, 0x4d2c6dfc5ac42aedull, 0x53380d139d95b3dfull,
    0x650a73548baf63deull, 0x766a0abb3c77b2a8ull, 0x81c2c92e47edaee6ull,
    0x92722c851482353bull, 0xa2bfe8a14cf10364ull, 0xa81a664bbc423001ull,
    0xc24b8b70d0f89791ull, 0xc76c51a30654be30ull, 0xd192e819d6ef5218ull,
    0xd69906245565a910ull, 0xf40e35855771202aull, 0x106aa07032bbd1b8ull,
    0x19a4c116b8d2d0c8ull, 0x1e376c085141ab53ull, 0x2748774cdf8eeb99ull,
    0x34b0bcb5e19b48a8ull, 0x391c0cb3c5c95a63ull, 0x4ed8aa4ae3418acbull,
    0x5b9cca4f7763e373ull, 0x682e6ff3d6b2b8a3ull, 0x748f82ee5defb2fcull,
    0x78a5636f43172f60ull, 0x84c87814a1f0ab72ull, 0x8cc702081a6439ecull,
    0x90befffa23631e28ull, 0xa4506cebde82bde9ull, 0xbef9a3f7b2c67915ull,
    0xc67178f2e372532bull, 0xca273eceea26619cull, 0xd186b8c721c0c207ull,
    0xeada7dd6cde0eb1eull, 0xf57d4f7fee6ed178ull, 0x06f067aa72176fbaull,
    0x0a637dc5a2c898a6ull, 0x113f9804bef90daeull, 0x1b710b35131c471bull,
    0x28db77f523047d84ull, 0x32caab7b40c72493ull, 0x3c9ebe0a15c9bebcull,
    0x431d67c49c100d4cull, 0x4cc5d4becb3e42b6ull, 0x597f299cfc657e2aull,
    0x5fcb6fab3ad6faecull, 0x6c44198c4a475817ull
};

static const uint64_t sha512_iv[8] = {
    0x6a09e667f3bcc908ull, 0xbb67ae8584caa73bull,
    0x3c6ef372fe94f82bull, 0xa54ff53a5f1d36f1ull,
    0x510e527fade682d1ull, 0x9b05688c2b3e6c1full,
    0x1f83d9abfb41bd6bull, 0x5be0cd19137e2179ull
};

static uint64_t rotr(uint64_t x, unsigned n) {
    return (x >> n) | (x << (64u - n));
}

static void sha512_block(uint64_t h[8], const uint8_t *p) {
    uint64_t w[80];
    uint64_t v[8];
    unsigned i;

    for (i = 0; i < 16u; i++) {
        uint64_t x = 0;
        unsigned j;
        for (j = 0; j < 8u; j++) {
            x = (x << 8) | p[8u * i + j];
        }
        w[i] = x;
    }
    for (i = 16; i < 80u; i++) {
        uint64_t s0 = rotr(w[i - 15u], 1) ^ rotr(w[i - 15u], 8) ^ (w[i - 15u] >> 7);
        uint64_t s1 = rotr(w[i - 2u], 19) ^ rotr(w[i - 2u], 61) ^ (w[i - 2u] >> 6);
        w[i] = w[i - 16u] + s0 + w[i - 7u] + s1;
    }
    for (i = 0; i < 8u; i++) {
        v[i] = h[i];
    }
    for (i = 0; i < 80u; i++) {
        uint64_t s1 = rotr(v[4], 14) ^ rotr(v[4], 18) ^ rotr(v[4], 41);
        uint64_t ch = (v[4] & v[5]) ^ (~v[4] & v[6]);
        uint64_t t1 = v[7] + s1 + ch + sha512_k[i] + w[i];
        uint64_t s0 = rotr(v[0], 28) ^ rotr(v[0], 34) ^ rotr(v[0], 39);
        uint64_t maj = (v[0] & v[1]) ^ (v[0] & v[2]) ^ (v[1] & v[2]);
        v[7] = v[6];
        v[6] = v[5];
        v[5] = v[4];
        v[4] = v[3] + t1;
        v[3] = v[2];
        v[2] = v[1];
        v[1] = v[0];
        v[0] = t1 + s0 + maj;
    }
    for (i = 0; i < 8u; i++) {
        h[i] += v[i];
    }
}

void vibeos_sha512_init(vibeos_sha512_t *s) {
    memset(s, 0, sizeof(*s));
    memcpy(s->h, sha512_iv, sizeof(s->h));
}

void vibeos_sha512_update(vibeos_sha512_t *s, const void *data, size_t size) {
    const uint8_t *p = (const uint8_t *)data;
    size_t have = (size_t)(s->length % 128u);

    s->length += size;
    while (size > 0) {
        size_t n;
        if (have == 0 && size >= 128u) {
            sha512_block(s->h, p);
            p += 128;
            size -= 128u;
            continue;
        }
        n = 128u - have < size ? 128u - have : size;
        memcpy(s->block + have, p, n);
        have += n;
        p += n;
        size -= n;
        if (have == 128u) {
            sha512_block(s->h, s->block);
            have = 0;
        }
    }
}

void vibeos_sha512_final(vibeos_sha512_t *s, uint8_t out[VIBEOS_SHA512_SIZE]) {
    uint64_t bits_low = s->length << 3;
    uint64_t bits_high = s->length >> 61;
    size_t have = (size_t)(s->length % 128u);
    unsigned i;

    s->block[have++] = 0x80u;
    if (have > 112u) {
        memset(s->block + have, 0, 128u - have);
        sha512_block(s->h, s->block);
        have = 0;
    }
    memset(s->block + have, 0, 112u - have);
    for (i = 0; i < 8u; i++) {
        s->block[112u + i] = (uint8_t)(bits_high >> (56u - 8u * i));
        s->block[120u + i] = (uint8_t)(bits_low >> (56u - 8u * i));
    }
    sha512_block(s->h, s->block);
    for (i = 0; i < 64u; i++) {
        out[i] = (uint8_t)(s->h[i / 8u] >> (56u - 8u * (i % 8u)));
    }
}

typedef int64_t gf[16];

static const gf gf0 = {0};
static const gf gf1 = {1};
static const gf ed_d = {
    0x78a3, 0x1359, 0x4dca, 0x75eb, 0xd8ab, 0x4141, 0x0a4d, 0x0070,
    0xe898, 0x7779, 0x4079, 0x8cc7, 0xfe73, 0x2b6f, 0x6cee, 0x5203
};
static const gf ed_d2 = {
    0xf159, 0x26b2, 0x9b94, 0xebd6, 0xb156, 0x8283, 0x149a, 0x00e0,
    0xd130, 0xeef3, 0x80f2, 0x198e, 0xfce7, 0x56df, 0xd9dc, 0x2406
};
static const gf ed_x = {
    0xd51a, 0x8f25, 0x2d60, 0xc956, 0xa7b2, 0x9525, 0xc760, 0x692c,
    0xdc5c, 0xfdd6, 0xe231, 0xc0a4, 0x53fe, 0xcd6e, 0x36d3, 0x2169
};
static const gf ed_y = {
    0x6658, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666,
    0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666
};
static const gf ed_sqrtm1 = {
    0xa0b0, 0x4a0e, 0x1b27, 0xc4ee, 0xe478, 0xad2f, 0x1806, 0x2f43,
    0xd7a7, 0x3dfb, 0x0099, 0x2b4d, 0xdf0b, 0x4fc1, 0x2480, 0x2b83
};
static const uint8_t ed_order[32] = {
    0xed, 0xd3, 0xf5, 0x5c, 0x1a, 0x63, 0x12, 0x58,
    0xd6, 0x9c, 0xf7, 0xa2, 0xde, 0xf9, 0xde, 0x14,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10
};

static void gf_copy(gf r, const gf a) {
    unsigned i;
    for (i = 0; i < 16u; i++) {
        r[i] = a[i];
    }
}

static void gf_carry(gf o) {
    unsigned i;
    for (i = 0; i < 16u; i++) {
        int64_t c;
        o[i] += 65536;
        c = o[i] >> 16;
        if (i < 15u) {
            o[i + 1u] += c - 1;
        } else {
            o[0] += 38 * (c - 1);
        }
        o[i] -= c * 65536;
    }
}

static void gf_swap(gf p, gf q, int b) {
    unsigned i;
    if (!b) {
        return;
    }
    for (i = 0; i < 16u; i++) {
        int64_t t = p[i];
        p[i] = q[i];
        q[i] = t;
    }
}

static void gf_pack(uint8_t o[32], const gf n) {
    gf m;
    gf t;
    unsigned i;
    unsigned j;

    gf_copy(t, n);
    gf_carry(t);
    gf_carry(t);
    gf_carry(t);
    for (j = 0; j < 2u; j++) {
        int borrow;
        m[0] = t[0] - 0xffed;
        for (i = 1; i < 15u; i++) {
            m[i] = t[i] - 0xffff - ((m[i - 1u] >> 16) & 1);
            m[i - 1u] &= 0xffff;
        }
        m[15] = t[15] - 0x7fff - ((m[14] >> 16) & 1);
        borrow = (int)((m[15] >> 16) & 1);
        m[14] &= 0xffff;
        gf_swap(t, m, 1 - borrow);
    }
    for (i = 0; i < 16u; i++) {
        o[2u * i] = (uint8_t)(t[i] & 0xff);
        o[2u * i + 1u] = (uint8_t)((t[i] >> 8) & 0xff);
    }
}

static void gf_unpack(gf o, const uint8_t n[32]) {
    unsigned i;
    for (i = 0; i < 16u; i++) {
        o[i] = (int64_t)n[2u * i] + (int64_t)n[2u * i + 1u] * 256;
    }
    o[15] &= 0x7fff;
}

static int gf_equal(const gf a, const gf b) {
    uint8_t c[32];
    uint8_t d[32];
    gf_pack(c, a);
    gf_pack(d, b);
    return memcmp(c, d, sizeof(c)) == 0;
}

static int gf_parity(const gf a) {
    uint8_t d[32];
    gf_pack(d, a);
    return d[0] & 1;
}

static void gf_add(gf o, const gf a, const gf b) {
    unsigned i;
    for (i = 0; i < 16u; i++) {
        o[i] = a[i] + b[i];
    }
}

static void gf_sub(gf o, const gf a, const gf b) {
    unsigned i;
    for (i = 0; i < 16u; i++) {
        o[i] = a[i] - b[i];
    }
}

static void gf_mul(gf o, const gf a, const gf b) {
    int64_t t[31] = {0};
    unsigned i;
    unsigned j;

    for (i = 0; i < 16u; i++) {
        for (j = 0; j < 16u; j++) {
            t[i + j] += a[i] * b[j];
        }
    }
    for (i = 0; i < 15u; i++) {
        t[i] += 38 * t[i + 16u];
    }
    for (i = 0; i < 16u; i++) {
        o[i] = t[i];
    }
    gf_carry(o);
    gf_carry(o);
}

static void gf_invert(gf o, const gf i) {
    gf c;
    int a;

    gf_copy(c, i);
    for (a = 253; a >= 0; a--) {
        gf_mul(c, c, c);
        if (a != 2 && a != 4) {
            gf_mul(c, c, i);
        }
    }
    gf_copy(o, c);
}

static void gf_pow2523(gf o, const gf i) {
    gf c;
    int a;

    gf_copy(c, i);
    for (a = 250; a >= 0; a--) {
        gf_mul(c, c, c);
        if (a != 1) {
            gf_mul(c, c, i);
        }
    }
    gf_copy(o, c);
}

static void ge_add(gf p[4], gf q[4]) {
    gf a, b, c, d, t, e, f, g, h;

    gf_sub(a, p[1], p[0]);
    gf_sub(t, q[1], q[0]);
    gf_mul(a, a, t);
    gf_add(b, p[0], p[1]);
    gf_add(t, q[0], q[1]);
    gf_mul(b, b, t);
    gf_mul(c, p[3], q[3]);
    gf_mul(c, c, ed_d2);
    gf_mul(d, p[2], q[2]);
    gf_add(d, d, d);
    gf_sub(e, b, a);
    gf_sub(f, d, c);
    gf_add(g, d, c);
    gf_add(h, b, a);
    gf_mul(p[0], e, f);
    gf_mul(p[1], h, g);
    gf_mul(p[2], g, f);
    gf_mul(p[3], e, h);
}

static void ge_swap(gf p[4], gf q[4], int b) {
    unsigned i;
    for (i = 0; i < 4u; i++) {
        gf_swap(p[i], q[i], b);
    }
}

static void ge_pack(uint8_t r[32], gf p[4]) {
    gf tx, ty, zi;

    gf_invert(zi, p[2]);
    gf_mul(tx, p[0], zi);
    gf_mul(ty, p[1], zi);
    gf_pack(r, ty);
    r[31] = (uint8_t)(r[31] ^ (gf_parity(tx) << 7));
}

static void ge_scalarmult(gf p[4], gf q[4], const uint8_t s[32]) {
    int i;

    gf_copy(p[0], gf0);
    gf_copy(p[1], gf1);
    gf_copy(p[2], gf1);
    gf_copy(p[3], gf0);
    for (i = 255; i >= 0; i--) {
        int b = (s[i / 8] >> (i & 7)) & 1;
        ge_swap(p, q, b);
        ge_add(q, p);
        ge_add(p, p);
        ge_swap(p, q, b);
    }
}

/* The point a key encodes, negated. -1 if it encodes none. */
static int ge_unpack_negated(gf r[4], const uint8_t p[32]) {
    gf t, chk, num, den, den2, den4, den6;

    gf_copy(r[2], gf1);
    gf_unpack(r[1], p);
    gf_mul(num, r[1], r[1]);
    gf_mul(den, num, ed_d);
    gf_sub(num, num, r[2]);
    gf_add(den, r[2], den);
    gf_mul(den2, den, den);
    gf_mul(den4, den2, den2);
    gf_mul(den6, den4, den2);
    gf_mul(t, den6, num);
    gf_mul(t, t, den);
    gf_pow2523(t, t);
    gf_mul(t, t, num);
    gf_mul(t, t, den);
    gf_mul(t, t, den);
    gf_mul(r[0], t, den);
    gf_mul(chk, r[0], r[0]);
    gf_mul(chk, chk, den);
    if (!gf_equal(chk, num)) {
        gf_mul(r[0], r[0], ed_sqrtm1);
    }
    gf_mul(chk, r[0], r[0]);
    gf_mul(chk, chk, den);
    if (!gf_equal(chk, num)) {
        return -1;
    }
    if (gf_parity(r[0]) == (p[31] >> 7)) {
        gf_sub(r[0], gf0, r[0]);
    }
    gf_mul(r[3], r[0], r[1]);
    return 0;
}

/* A 512-bit number, little-endian, modulo the group's order. */
static void sc_reduce(uint8_t r[32], const uint8_t h[64]) {
    int64_t x[64];
    int64_t carry;
    int i;
    int j;

    for (i = 0; i < 64; i++) {
        x[i] = h[i];
    }
    for (i = 63; i >= 32; i--) {
        carry = 0;
        for (j = i - 32; j < i - 12; j++) {
            x[j] += carry - 16 * x[i] * ed_order[j - (i - 32)];
            carry = (x[j] + 128) >> 8;
            x[j] -= carry * 256;
        }
        x[j] += carry;
        x[i] = 0;
    }
    carry = 0;
    for (j = 0; j < 32; j++) {
        x[j] += carry - (x[31] >> 4) * ed_order[j];
        carry = x[j] >> 8;
        x[j] &= 255;
    }
    for (j = 0; j < 32; j++) {
        x[j] -= carry * ed_order[j];
    }
    for (i = 0; i < 32; i++) {
        if (i < 31) {
            x[i + 1] += x[i] >> 8;
        }
        r[i] = (uint8_t)(x[i] & 255);
    }
}

static int sc_below_order(const uint8_t s[32]) {
    int i;
    for (i = 31; i >= 0; i--) {
        if (s[i] != ed_order[i]) {
            return s[i] < ed_order[i];
        }
    }
    return 0;
}

int vibeos_ed25519_verify(const uint8_t sig[VIBEOS_ED25519_SIG_SIZE],
                          const uint8_t key[VIBEOS_ED25519_KEY_SIZE],
                          const void *message, size_t size) {
    vibeos_sha512_t hash;
    uint8_t digest[VIBEOS_SHA512_SIZE];
    uint8_t h[32];
    uint8_t t[32];
    gf p[4];
    gf q[4];
    gf base[4];

    if (!sig || !key || (!message && size != 0)) {
        return -1;
    }
    if (!sc_below_order(sig + 32) || ge_unpack_negated(q, key) != 0) {
        return -1;
    }
    vibeos_sha512_init(&hash);
    vibeos_sha512_update(&hash, sig, 32);
    vibeos_sha512_update(&hash, key, VIBEOS_ED25519_KEY_SIZE);
    if (size != 0) {
        vibeos_sha512_update(&hash, message, size);
    }
    vibeos_sha512_final(&hash, digest);
    sc_reduce(h, digest);

    /* S*B - h*A, which is R for a signature made with the key. */
    ge_scalarmult(p, q, h);
    gf_copy(base[0], ed_x);
    gf_copy(base[1], ed_y);
    gf_copy(base[2], gf1);
    gf_mul(base[3], ed_x, ed_y);
    ge_scalarmult(q, base, sig + 32);
    ge_add(p, q);
    ge_pack(t, p);
    return memcmp(sig, t, sizeof(t)) == 0 ? 0 : -1;
}
