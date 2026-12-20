/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The loader's half of the chain of trust (#168). Firmware verifies the
 * loader under Secure Boot; the kernel and INIT.ELF are read as files and
 * copied by hand, so firmware never sees them and somebody has to ask. */
#include "uefi_auth.h"

#include "boot_mem.h"

#define SIG_ENTRIES 16u
#define SIG_ENTRY_SIZE 88u
#define SIG_NAME_SIZE 16u

static uint32_t read_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t read_le64(const uint8_t *p) {
    return (uint64_t)read_le32(p) | ((uint64_t)read_le32(p + 4) << 32);
}

vibeos_auth_t vibeos_boot_auth_open(const void *sig, uint64_t sig_size,
                                    const uint8_t key[VIBEOS_ED25519_KEY_SIZE]) {
    static const uint8_t magic[8] = {'V', 'I', 'B', 'E', 'S', 'I', 'G', '1'};
    const uint8_t *p = (const uint8_t *)sig;
    uint32_t count;

    if (!p || !key) {
        return VIBEOS_AUTH_NO_SIGNATURE;
    }
    if (sig_size != VIBEOS_BOOT_SIG_SIZE || memcmp(p, magic, sizeof(magic)) != 0) {
        return VIBEOS_AUTH_MALFORMED;
    }
    if (vibeos_ed25519_verify(p + VIBEOS_BOOT_SIG_SIGNED, key, p, VIBEOS_BOOT_SIG_SIGNED) != 0) {
        return VIBEOS_AUTH_BAD_SIGNATURE;
    }
    count = read_le32(p + 8);
    if (count == 0 || count > VIBEOS_BOOT_SIG_MAX_ENTRIES) {
        return VIBEOS_AUTH_MALFORMED;
    }
    return VIBEOS_AUTH_OK;
}

static int name_is(const uint8_t *field, const char *name) {
    uint32_t i;
    for (i = 0; i < SIG_NAME_SIZE; i++) {
        if (field[i] != (uint8_t)name[i]) {
            return 0;
        }
        if (name[i] == '\0') {
            return 1;
        }
    }
    return 0;
}

vibeos_auth_t vibeos_boot_auth_check(const void *sig, uint64_t sig_size,
                                     const uint8_t key[VIBEOS_ED25519_KEY_SIZE],
                                     const char *name, const void *data, uint64_t size) {
    const uint8_t *p = (const uint8_t *)sig;
    vibeos_auth_t opened = vibeos_boot_auth_open(sig, sig_size, key);
    uint32_t count;
    uint32_t i;

    if (opened != VIBEOS_AUTH_OK) {
        return opened;
    }
    if (!name || !data) {
        return VIBEOS_AUTH_NOT_LISTED;
    }
    count = read_le32(p + 8);
    for (i = 0; i < count; i++) {
        const uint8_t *entry = p + SIG_ENTRIES + (size_t)i * SIG_ENTRY_SIZE;
        vibeos_sha512_t hash;
        uint8_t digest[VIBEOS_SHA512_SIZE];

        if (!name_is(entry, name)) {
            continue;
        }
        if (read_le64(entry + SIG_NAME_SIZE) != size) {
            return VIBEOS_AUTH_MISMATCH;
        }
        vibeos_sha512_init(&hash);
        vibeos_sha512_update(&hash, data, (size_t)size);
        vibeos_sha512_final(&hash, digest);
        return memcmp(digest, entry + SIG_NAME_SIZE + 8u, sizeof(digest)) == 0 ? VIBEOS_AUTH_OK
                                                                              : VIBEOS_AUTH_MISMATCH;
    }
    return VIBEOS_AUTH_NOT_LISTED;
}

int vibeos_boot_auth_allows(vibeos_secure_boot_t secure_boot, vibeos_auth_t result) {
    return result == VIBEOS_AUTH_OK || secure_boot == VIBEOS_SECURE_BOOT_OFF;
}

const char *vibeos_boot_auth_name(vibeos_auth_t result) {
    switch (result) {
        case VIBEOS_AUTH_OK:
            return "ok";
        case VIBEOS_AUTH_NO_SIGNATURE:
            return "no_signature";
        case VIBEOS_AUTH_MALFORMED:
            return "malformed_signature";
        case VIBEOS_AUTH_BAD_SIGNATURE:
            return "bad_signature";
        case VIBEOS_AUTH_NOT_LISTED:
            return "not_listed";
        case VIBEOS_AUTH_MISMATCH:
            return "content_mismatch";
    }
    return "unknown";
}
