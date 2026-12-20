/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "uefi_firmware.h"
#include "uefi_serial.h"
#include "uefi_boot.h"

/* ACPI Table GUID: 8868e871-e4f1-11d3-bc22-0080c73c8881 */
static const EFI_GUID acpi_table_guid = {
    0x8868e871,
    0xe4f1,
    0x11d3,
    {0xbc, 0x22, 0x00, 0x80, 0xc7, 0x3c, 0x88, 0x81}
};

/* ACPI 2.0 Table GUID: 8cc346f4-6cee-4c14-9b85-cdbab8ca5c16 */
static const EFI_GUID acpi2_table_guid = {
    0x8cc346f4,
    0x6cee,
    0x4c14,
    {0x9b, 0x85, 0xcd, 0xba, 0xb8, 0xca, 0x5c, 0x16}
};

/* SMBIOS Table GUID: eb9d2d31-2d88-11d3-9a16-0090273fc14d */
static const EFI_GUID smbios_table_guid = {
    0xeb9d2d31,
    0x2d88,
    0x11d3,
    {0x9a, 0x16, 0x00, 0x90, 0x27, 0x3f, 0xc1, 0x4d}
};

/* SMBIOS 3.0 Table GUID: f2fd1544-9794-4a2c-992e-e5bbcf20e394. A machine
 * may publish only this one (M-192); 2.x is preferred when both exist. */
static const EFI_GUID smbios3_table_guid = {
    0xf2fd1544,
    0x9794,
    0x4a2c,
    {0x99, 0x2e, 0xe5, 0xbb, 0xcf, 0x20, 0xe3, 0x94}
};

static int guid_equal(const EFI_GUID *a, const EFI_GUID *b) {
    if (!a || !b) {
        return 0;
    }
    return a->Data1 == b->Data1 &&
           a->Data2 == b->Data2 &&
           a->Data3 == b->Data3 &&
           a->Data4[0] == b->Data4[0] &&
           a->Data4[1] == b->Data4[1] &&
           a->Data4[2] == b->Data4[2] &&
           a->Data4[3] == b->Data4[3] &&
           a->Data4[4] == b->Data4[4] &&
           a->Data4[5] == b->Data4[5] &&
           a->Data4[6] == b->Data4[6] &&
           a->Data4[7] == b->Data4[7];
}

/* An RSDP is taken from firmware's configuration table on faith unless it is
 * read here (M-199). The kernel rejects a bad one later and then runs without
 * ACPI - one core, no IO-APIC - so a table that fails its signature or
 * checksum is refused in the loader, where an ACPI 1.0 entry may still be
 * there to fall back on. */
static int acpi_rsdp_valid(const uint8_t *rsdp) {
    static const uint8_t sig[8] = {'R', 'S', 'D', ' ', 'P', 'T', 'R', ' '};
    uint32_t len = 20u;
    uint32_t i;
    uint8_t sum = 0u;
    uint8_t sum20 = 0u;

    if (!rsdp) {
        return 0;
    }
    for (i = 0; i < 8u; i++) {
        if (rsdp[i] != sig[i]) {
            return 0;
        }
    }
    for (i = 0; i < 20u; i++) {
        sum20 = (uint8_t)(sum20 + rsdp[i]);
    }
    if (sum20 != 0u) {
        return 0;
    }
    if (rsdp[15] >= 2u) {
        /* The extended structure has its own length and its own checksum. */
        len = (uint32_t)rsdp[20] | ((uint32_t)rsdp[21] << 8) |
              ((uint32_t)rsdp[22] << 16) | ((uint32_t)rsdp[23] << 24);
        if (len < 36u || len > 4096u) {
            return 0;
        }
    }
    for (i = 0; i < len; i++) {
        sum = (uint8_t)(sum + rsdp[i]);
    }
    return sum == 0u;
}

int uefi_firmware_discover_tables(EFI_SYSTEM_TABLE *st, uint64_t *out_acpi_rsdp, 
                                   uint64_t *out_smbios_entry) {
    size_t i = 0;
    uint64_t rsdp_v1 = 0;
    uint64_t rsdp_v2 = 0;
    
    if (!st || !out_acpi_rsdp || !out_smbios_entry) {
        return -1;
    }
    
    *out_acpi_rsdp = 0;
    *out_smbios_entry = 0;
    
    if (!st->ConfigurationTable || st->NumberOfTableEntries == 0) {
        uefi_serial_puts("[BOOT] No configuration tables present\n");
        return 0;
    }
    
    uefi_serial_puts("[BOOT] Scanning configuration tables...\n");
    
    for (i = 0; i < st->NumberOfTableEntries; i++) {
        EFI_CONFIGURATION_TABLE_ENTRY *entry = &st->ConfigurationTable[i];
        
        if (!entry) {
            continue;
        }
        
        if (guid_equal(&entry->VendorGuid, &acpi2_table_guid)) {
            if (acpi_rsdp_valid((const uint8_t *)entry->VendorTable)) {
                rsdp_v2 = (uint64_t)(uintptr_t)entry->VendorTable;
                uefi_serial_puts("[BOOT] Found ACPI 2.0 RSDP\n");
            } else {
                uefi_serial_puts("[WARN] ACPI 2.0 RSDP failed validation\n");
            }
        } else if (guid_equal(&entry->VendorGuid, &acpi_table_guid)) {
            if (acpi_rsdp_valid((const uint8_t *)entry->VendorTable)) {
                rsdp_v1 = (uint64_t)(uintptr_t)entry->VendorTable;
                uefi_serial_puts("[BOOT] Found ACPI 1.0 RSDP\n");
            } else {
                uefi_serial_puts("[WARN] ACPI 1.0 RSDP failed validation\n");
            }
        } else if (guid_equal(&entry->VendorGuid, &smbios_table_guid)) {
            *out_smbios_entry = (uint64_t)(uintptr_t)entry->VendorTable;
            uefi_serial_puts("[BOOT] Found SMBIOS entry\n");
        } else if (guid_equal(&entry->VendorGuid, &smbios3_table_guid)) {
            if (*out_smbios_entry == 0) {
                *out_smbios_entry = (uint64_t)(uintptr_t)entry->VendorTable;
            }
            uefi_serial_puts("[BOOT] Found SMBIOS 3 entry\n");
        }
    }
    
    /* Prefer ACPI 2.0 */
    *out_acpi_rsdp = rsdp_v2 != 0 ? rsdp_v2 : rsdp_v1;
    if (*out_acpi_rsdp == 0) {
        uefi_serial_puts("[WARN] ACPI RSDP not found\n");
    }
    
    if (*out_smbios_entry == 0) {
        uefi_serial_puts("[WARN] SMBIOS entry not found\n");
    }
    
    return 0;
}

/* EFI_GLOBAL_VARIABLE: 8be4df61-93ca-11d2-aa0d-00e098032b8c */
static const EFI_GUID global_variable_guid = {
    0x8be4df61,
    0x93ca,
    0x11d2,
    {0xaa, 0x0d, 0x00, 0xe0, 0x98, 0x03, 0x2b, 0x8c}
};

/* One of the global variables that are a single byte, 0 or 1. Absent is an
 * answer - the firmware has no Secure Boot - and any other failure is not. */
static vibeos_secure_boot_t read_global_flag(EFI_SYSTEM_TABLE *st, const uint16_t *name) {
    uint8_t value = 0;
    size_t size = sizeof(value);
    EFI_STATUS status;

    if (!st || !st->RuntimeServices || !st->RuntimeServices->GetVariable) {
        return VIBEOS_SECURE_BOOT_UNKNOWN;
    }
    status = st->RuntimeServices->GetVariable(name, &global_variable_guid, 0, &size, &value);
    if (status == EFI_NOT_FOUND) {
        return VIBEOS_SECURE_BOOT_OFF;
    }
    if (status != EFI_SUCCESS || size != sizeof(value) || value > 1u) {
        return VIBEOS_SECURE_BOOT_UNKNOWN;
    }
    return value ? VIBEOS_SECURE_BOOT_ON : VIBEOS_SECURE_BOOT_OFF;
}

/* Not a table of names: a table of pointers needs relocating, and the image
 * has no section for it. */
static const char *flag_name(vibeos_secure_boot_t flag) {
    return flag == VIBEOS_SECURE_BOOT_OFF ? "off" : flag == VIBEOS_SECURE_BOOT_ON ? "on" : "unknown";
}

vibeos_secure_boot_t uefi_firmware_secure_boot(EFI_SYSTEM_TABLE *st) {
    static const uint16_t secure_boot_name[] = {'S', 'e', 'c', 'u', 'r', 'e', 'B', 'o', 'o', 't', 0};
    static const uint16_t setup_mode_name[] = {'S', 'e', 't', 'u', 'p', 'M', 'o', 'd', 'e', 0};
    vibeos_secure_boot_t secure_boot = read_global_flag(st, secure_boot_name);
    vibeos_secure_boot_t setup_mode = read_global_flag(st, setup_mode_name);

    /* SecureBoot decides. SetupMode only says why it is off: the machine has
     * no keys yet, or somebody turned it off with the keys in place. */
    uefi_serial_puts("[BOOT] SECURE_BOOT firmware=");
    uefi_serial_puts(flag_name(secure_boot));
    uefi_serial_puts(" setup_mode=");
    uefi_serial_puts(flag_name(setup_mode));
    uefi_serial_puts("\n");
    return secure_boot;
}

int uefi_firmware_discover_security_settings(vibeos_secure_boot_t secure_boot,
                                              vibeos_firmware_tag_t *out_tags,
                                              uint32_t max_tags,
                                              uint32_t *out_tag_count) {
    uint32_t tag_index = 0;
    
    if (!out_tags || !out_tag_count || max_tags == 0) {
        return -1;
    }
    
    *out_tag_count = 0;
    
    uefi_serial_puts("[BOOT] === PHASE 4: Security Settings Discovery ===\n");
    
    /* Create SECURE_BOOT tag. max_tags is known to be non-zero from the
     * parameter check above, so there is room for this first one. */
    {
        out_tags[tag_index].type = VIBEOS_FIRMWARE_TAG_SECURE_BOOT;
        out_tags[tag_index].reserved = 0;
        /* The kernel's flag says "on", so "unknown" is not it; the log says
         * which of the two it was. */
        out_tags[tag_index].value = secure_boot == VIBEOS_SECURE_BOOT_ON;
        tag_index++;
    }

    /* Create MEASURED_BOOT tag */
    if (tag_index < max_tags) {
        out_tags[tag_index].type = VIBEOS_FIRMWARE_TAG_MEASURED_BOOT;
        out_tags[tag_index].reserved = 0;
        /* Zero because nothing here measures: the loader extends no PCR. */
        out_tags[tag_index].value = 0;
        tag_index++;
    } else {
        uefi_serial_puts("[WARN] Out of tag space for MEASURED_BOOT\n");
        return -1;
    }
    
    *out_tag_count = tag_index;
    uefi_serial_puts("[BOOT] Security settings discovered: ");
    {
        char count_str[8];
        int j = 0;
        uint32_t temp = *out_tag_count;
        if (temp == 0) {
            count_str[j++] = '0';
        }
        while (temp > 0 && j < (int)(sizeof(count_str) - 1u)) {
            count_str[j++] = (char)('0' + (temp % 10u));
            temp /= 10u;
        }
        while (j > 0) {
            j--;
            uefi_serial_putc(count_str[j]);
        }
    }
    uefi_serial_puts(" tags\n");
    
    return 0;
}
