/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef VIBEOS_UEFI_AUTH_H
#define VIBEOS_UEFI_AUTH_H

#include <stdint.h>

#include "ed25519.h"
#include "uefi_firmware.h"

/* EFI/BOOT/VIBEOS.SIG, which tools/boot-sign.py writes: what the loader may
 * hand the machine to, and the build key's signature over it. Fixed offsets,
 * little-endian, no length the file chooses:
 *
 *   0    magic "VIBESIG1"
 *   8    number of entries (u32), 1 or 2
 *   12   zero (u32)
 *   16   entries, 88 bytes each: name (16, zero padded), size (u64),
 *        SHA-512 (64)
 *   192  Ed25519 signature of bytes 0 to 191
 */
#define VIBEOS_BOOT_SIG_SIZE 256u
#define VIBEOS_BOOT_SIG_SIGNED 192u
#define VIBEOS_BOOT_SIG_MAX_ENTRIES 2u

#define VIBEOS_BOOT_NAME_KERNEL "VIBEOSKR.ELF"
#define VIBEOS_BOOT_NAME_INIT "INIT.ELF"

typedef enum {
    VIBEOS_AUTH_OK = 0,
    VIBEOS_AUTH_NO_SIGNATURE,   /* no VIBEOS.SIG on the volume */
    VIBEOS_AUTH_MALFORMED,      /* not the format above */
    VIBEOS_AUTH_BAD_SIGNATURE,  /* not signed with this loader's key */
    VIBEOS_AUTH_NOT_LISTED,     /* signed, and says nothing of this file */
    VIBEOS_AUTH_MISMATCH        /* signed for another content */
} vibeos_auth_t;

/* Whether sig is a list this key signed. Asked before anything in it is used. */
vibeos_auth_t vibeos_boot_auth_open(const void *sig, uint64_t sig_size,
                                    const uint8_t key[VIBEOS_ED25519_KEY_SIZE]);

/* Whether the bytes at data are the ones sig lists under name. They are the
 * loader's own copy in memory, not the file: what is checked is what runs. */
vibeos_auth_t vibeos_boot_auth_check(const void *sig, uint64_t sig_size,
                                     const uint8_t key[VIBEOS_ED25519_KEY_SIZE],
                                     const char *name, const void *data, uint64_t size);

/* Whether a file with this result may be used. Only firmware that said it
 * enforces nothing lets an unverified one through; firmware that could not
 * answer is treated as enforcing. */
int vibeos_boot_auth_allows(vibeos_secure_boot_t secure_boot, vibeos_auth_t result);

const char *vibeos_boot_auth_name(vibeos_auth_t result);

#endif
