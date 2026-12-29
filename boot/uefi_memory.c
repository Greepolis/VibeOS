/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "uefi_memory.h"
#include "uefi_serial.h"
#include "uefi_boot.h"

/* 256 KiB: about 5,000 descriptors of 48 bytes. It was 32 KiB, and a machine
 * with a long map failed GetMemoryMap outright (M-197). Static, not on the
 * stack: the loader's stack is the firmware's and not large. The two users
 * never run at once. */
#define UEFI_MEMORY_MAP_SCRATCH_SIZE (256u * 1024u)
static uint64_t g_efi_map_scratch[UEFI_MEMORY_MAP_SCRATCH_SIZE / 8u];

/* Convert UEFI memory type to vibeos memory region type */
static uint32_t uefi_type_to_vibeos(uint32_t uefi_type) {
    switch (uefi_type) {
        case EfiConventionalMemory:
            return VIBEOS_MEMORY_REGION_USABLE;
        case EfiACPIReclaimMemory:
            return VIBEOS_MEMORY_REGION_ACPI_RECLAIMABLE;
        case EfiACPIMemoryNVS:
            return VIBEOS_MEMORY_REGION_ACPI_NVS;
        case EfiMemoryMappedIO:
            return VIBEOS_MEMORY_REGION_MMIO;
        case EfiBootServicesCode:
        case EfiBootServicesData:
            return VIBEOS_MEMORY_REGION_BOOT_SERVICES;
        /* Persistent memory stays reserved on purpose: it is storage, and a
         * frame zeroed there is somebody's data gone. Unaccepted memory - a
         * confidential guest's - cannot be touched before it is accepted, and
         * nothing here knows how to: reserved is what is safe (M-198). */
        case EfiLoaderCode:
        case EfiLoaderData:
        case EfiRuntimeServicesCode:
        case EfiRuntimeServicesData:
        case EfiReservedMemoryType:
        case EfiUnusableMemory:
        case EfiPalCode:
        default:
            return VIBEOS_MEMORY_REGION_RESERVED;
    }
}

static EFI_STATUS uefi_memory_map_read(EFI_SYSTEM_TABLE *st,
                                       EFI_MEMORY_DESCRIPTOR *buffer,
                                       size_t buffer_size,
                                       size_t *out_map_size,
                                       size_t *out_map_key,
                                       size_t *out_descriptor_size,
                                       uint32_t *out_descriptor_version) {
    size_t map_size = buffer_size;
    size_t map_key = 0;
    size_t descriptor_size = 0;
    uint32_t descriptor_version = 0;
    EFI_STATUS status;

    if (!st || !st->BootServices || !st->BootServices->GetMemoryMap ||
        !buffer || !out_map_size || !out_map_key || !out_descriptor_size || !out_descriptor_version) {
        return EFI_INVALID_PARAMETER;
    }

    status = st->BootServices->GetMemoryMap(&map_size, buffer, &map_key, &descriptor_size, &descriptor_version);
    if (status == EFI_BUFFER_TOO_SMALL) {
        if (map_size > buffer_size) {
            return EFI_BUFFER_TOO_SMALL;
        }
        status = st->BootServices->GetMemoryMap(&map_size, buffer, &map_key, &descriptor_size, &descriptor_version);
    }

    if (status == EFI_SUCCESS) {
        *out_map_size = map_size;
        *out_map_key = map_key;
        *out_descriptor_size = descriptor_size;
        *out_descriptor_version = descriptor_version;
    }

    return status;
}

int uefi_memory_map_acquire(EFI_SYSTEM_TABLE *st, vibeos_memory_region_t *out_regions, 
                             uint64_t max_regions, uint64_t *out_count) {
    EFI_MEMORY_DESCRIPTOR *efi_map = (EFI_MEMORY_DESCRIPTOR *)g_efi_map_scratch;
    size_t efi_map_size = 0;
    size_t descriptor_size = 0;
    uint32_t descriptor_version = 0;
    size_t map_key = 0;
    uint64_t vibeos_count = 0;
    uint64_t i = 0;
    EFI_STATUS status;
    
    if (!st || !st->BootServices || !out_regions || !out_count || max_regions == 0) {
        uefi_serial_puts("[ERROR] uefi_memory_map_acquire: invalid parameters\n");
        return -1;
    }
    
    if (!st->BootServices->GetMemoryMap) {
        uefi_serial_puts("[ERROR] uefi_memory_map_acquire: GetMemoryMap not available\n");
        return -1;
    }
    
    uefi_serial_puts("[BOOT] Acquiring UEFI memory map...\n");
    
    status = uefi_memory_map_read(st,
                                  efi_map,
                                  sizeof(g_efi_map_scratch),
                                  &efi_map_size,
                                  &map_key,
                                  &descriptor_size,
                                  &descriptor_version);
    if (status == EFI_BUFFER_TOO_SMALL) {
        uefi_serial_puts("[ERROR] GetMemoryMap requires more scratch buffer\n");
        return -1;
    }
    if (status != EFI_SUCCESS) {
        uefi_serial_puts("[ERROR] GetMemoryMap failed\n");
        return -1;
    }
    
    if (descriptor_size == 0) {
        uefi_serial_puts("[ERROR] Invalid descriptor size\n");
        return -1;
    }
    
    /* Convert EFI descriptors to vibeos regions */
    uint64_t efi_entry_count = efi_map_size / descriptor_size;
    
    uint64_t dropped = 0;
    for (i = 0; i < efi_entry_count; i++) {
        EFI_MEMORY_DESCRIPTOR *desc = (EFI_MEMORY_DESCRIPTOR *)((uint8_t *)efi_map + (i * descriptor_size));
        
        if (desc->NumberOfPages == 0) {
            continue; /* Skip zero-length regions */
        }
        /* A descriptor that continues the last region with the same type is
         * folded into it: firmware splits memory by attributes the kernel
         * does not read, and every split used to cost one of max_regions
         * (#242). */
        if (vibeos_count > 0u) {
            vibeos_memory_region_t *last = &out_regions[vibeos_count - 1u];
            if (last->type == uefi_type_to_vibeos(desc->Type) &&
                last->base + last->length == desc->PhysicalStart) {
                last->length += desc->NumberOfPages * 4096;
                continue;
            }
        }
        if (vibeos_count >= max_regions) {
            dropped++;   /* said below, not silently left out (#242) */
            continue;
        }
        
        vibeos_memory_region_t *region = &out_regions[vibeos_count];
        region->base = desc->PhysicalStart;
        region->length = desc->NumberOfPages * 4096; /* 4KB per page */
        region->type = uefi_type_to_vibeos(desc->Type);
        region->reserved = 0;
        
        vibeos_count++;
    }
    
    if (vibeos_count == 0) {
        uefi_serial_puts("[ERROR] No memory regions found\n");
        return -1;
    }
    if (dropped != 0u) {
        /* The map is incomplete: memory past the table is not handed to the
         * kernel. Booting on the rest beats not booting, and the line says
         * what was lost. */
        uefi_serial_puts("[WARN] memory map truncated: descriptors left out=");
        {
            char d[21];
            int k = 20;
            uint64_t v = dropped;

            d[k] = 0;
            do {
                d[--k] = (char)('0' + v % 10u);
                v /= 10u;
            } while (v != 0u);
            uefi_serial_puts(d + k);
        }
        uefi_serial_puts("\n");
    }
    
    (void)map_key;
    (void)descriptor_version;
    *out_count = vibeos_count;
    return 0;
}

int uefi_memory_map_fetch_key(EFI_SYSTEM_TABLE *st, size_t *out_map_key) {
    size_t efi_map_size = 0;
    size_t descriptor_size = 0;
    uint32_t descriptor_version = 0;
    size_t map_key = 0;
    EFI_STATUS status;

    if (!st || !out_map_key) {
        return -1;
    }

    status = uefi_memory_map_read(st,
                                  (EFI_MEMORY_DESCRIPTOR *)g_efi_map_scratch,
                                  sizeof(g_efi_map_scratch),
                                  &efi_map_size,
                                  &map_key,
                                  &descriptor_size,
                                  &descriptor_version);
    if (status != EFI_SUCCESS) {
        return -1;
    }

    (void)efi_map_size;
    (void)descriptor_size;
    (void)descriptor_version;
    *out_map_key = map_key;
    return 0;
}
