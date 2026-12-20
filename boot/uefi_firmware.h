/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef VIBEOS_UEFI_FIRMWARE_H
#define VIBEOS_UEFI_FIRMWARE_H

#include "uefi_protocol.h"
#include "vibeos/bootloader.h"

/* UEFI firmware table discovery (ACPI, SMBIOS) */
int uefi_firmware_discover_tables(EFI_SYSTEM_TABLE *st, uint64_t *out_acpi_rsdp, 
                                   uint64_t *out_smbios_entry);

/* What the firmware says of Secure Boot. UNKNOWN is firmware that could not
 * answer, which is not the same as OFF: nothing may be allowed on its word. */
typedef enum {
    VIBEOS_SECURE_BOOT_OFF = 0,
    VIBEOS_SECURE_BOOT_ON = 1,
    VIBEOS_SECURE_BOOT_UNKNOWN = 2
} vibeos_secure_boot_t;

/* The SecureBoot and SetupMode variables, read and logged. */
vibeos_secure_boot_t uefi_firmware_secure_boot(EFI_SYSTEM_TABLE *st);

/* UEFI firmware security settings discovery (Secure Boot, Measured Boot) */
int uefi_firmware_discover_security_settings(vibeos_secure_boot_t secure_boot,
                                              vibeos_firmware_tag_t *out_tags,
                                              uint32_t max_tags,
                                              uint32_t *out_tag_count);

#endif
