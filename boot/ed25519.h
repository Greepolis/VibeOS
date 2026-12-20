/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef VIBEOS_BOOT_ED25519_H
#define VIBEOS_BOOT_ED25519_H

#include <stddef.h>
#include <stdint.h>

#define VIBEOS_SHA512_SIZE 64u
#define VIBEOS_ED25519_KEY_SIZE 32u
#define VIBEOS_ED25519_SIG_SIZE 64u

typedef struct {
    uint64_t h[8];
    uint64_t length;        /* bytes taken so far */
    uint8_t block[128];
} vibeos_sha512_t;

void vibeos_sha512_init(vibeos_sha512_t *s);
void vibeos_sha512_update(vibeos_sha512_t *s, const void *data, size_t size);
void vibeos_sha512_final(vibeos_sha512_t *s, uint8_t out[VIBEOS_SHA512_SIZE]);

/* 0 if sig is key's signature of message (RFC 8032, Ed25519), -1 otherwise.
 * Verification only: nothing here handles a secret, and nothing here runs in
 * constant time. Signing is the build's, with OpenSSL. */
int vibeos_ed25519_verify(const uint8_t sig[VIBEOS_ED25519_SIG_SIZE],
                          const uint8_t key[VIBEOS_ED25519_KEY_SIZE],
                          const void *message, size_t size);

#endif
