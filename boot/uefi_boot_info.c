/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "uefi_boot_info.h"
#include "uefi_serial.h"
#include "uefi_memory.h"

#define UEFI_PAGE_SIZE 4096ull
#define UEFI_KERNEL_STRUCT_PREFERRED 0x200000ull
#define UEFI_BOOT_INFO_PREFERRED 0x201000ull
#define UEFI_BOOT_MAP_PREFERRED 0x202000ull

/* The map array is sized for the early map plus this many entries, because the
 * map refreshed before handoff is longer: every allocation the loader makes
 * after the first map splits a free region. */
#define UEFI_BOOT_MAP_SLACK 64u

/* Entries the published map array can hold; the refresh must not exceed it. */
static uint64_t g_boot_map_capacity;
/* What the last refresh was given, so a failed ExitBootServices can take the
 * map again with the same scratch and the same framebuffer region (M-193). */
static vibeos_boot_info_t *g_refresh_info;
static vibeos_memory_region_t *g_refresh_scratch;
static uint64_t g_refresh_capacity;
static vibeos_memory_region_t g_refresh_extra;

static void uefi_zero_pages(void *base, uint64_t pages) {
    uint8_t *ptr = (uint8_t *)base;
    uint64_t i;
    if (!base || pages == 0) {
        return;
    }
    for (i = 0; i < pages * UEFI_PAGE_SIZE; i++) {
        ptr[i] = 0;
    }
}

static EFI_STATUS uefi_allocate_pages_with_fallback(EFI_SYSTEM_TABLE *st,
                                                    uint64_t preferred_address,
                                                    uint64_t pages,
                                                    uint64_t *out_address,
                                                    const char *label) {
    uint64_t address;
    EFI_STATUS status;

    if (!st || !st->BootServices || !st->BootServices->AllocatePages || !out_address) {
        return EFI_INVALID_PARAMETER;
    }

    address = preferred_address;
    status = st->BootServices->AllocatePages(AllocateAddress, EfiLoaderData, (size_t)pages, &address);
    if (status == EFI_SUCCESS) {
        *out_address = address;
        return EFI_SUCCESS;
    }

    if (label) {
        uefi_serial_puts("[WARN] Preferred allocation failed for ");
        uefi_serial_puts(label);
        uefi_serial_puts(", retrying AllocateAnyPages\n");
    }

    address = 0;
    status = st->BootServices->AllocatePages(AllocateAnyPages, EfiLoaderData, (size_t)pages, &address);
    if (status == EFI_SUCCESS) {
        *out_address = address;
    }
    return status;
}

static void uefi_free_pages_if_possible(EFI_SYSTEM_TABLE *st, uint64_t address, uint64_t pages) {
    if (!st || !st->BootServices || !st->BootServices->FreePages || address == 0 || pages == 0) {
        return;
    }
    (void)st->BootServices->FreePages(address, (size_t)pages);
}

/* Allocate and populate the structures handed to the kernel at entry.
 *
 * Three separate page allocations are made through boot services: a page for
 * the vibeos_kernel_t - which is far larger, so the kernel brings its own and
 * leaves this one alone (M-361); the entry point's first argument all the same -, the vibeos_boot_info_t, and the array its memory map points
 * at. All three must survive ExitBootServices, which is why they are pages of
 * loader-owned memory rather than pool allocations.
 *
 * The firmware memory map is sanitized before it is published - sorted, merged
 * and filtered to the region types the kernel understands - so the kernel never
 * sees overlapping or unordered entries. The ACPI and SMBIOS pointers are
 * attached afterwards and validated against that sanitized map.
 *
 * On failure every allocation made so far is released, so a partial failure
 * does not leak firmware memory. Returns 0 on success.
 */
int uefi_boot_info_allocate(EFI_SYSTEM_TABLE *st, 
                             const vibeos_memory_region_t *memory_regions,
                             uint32_t memory_count,
                             uint64_t acpi_rsdp,
                             uint64_t smbios_entry,
                             const uefi_kernel_load_plan_t *kernel_plan __attribute__((unused)),
                             vibeos_kernel_t **out_kernel,
                             vibeos_boot_info_t **out_boot_info) {
    EFI_STATUS status;
    vibeos_kernel_t *kernel = NULL;
    vibeos_boot_info_t *boot_info = NULL;
    vibeos_memory_region_t *boot_memory_map = NULL;
    uint64_t kernel_addr = 0;
    uint64_t boot_info_addr = 0;
    uint64_t memory_map_addr = 0;
    uint64_t kernel_pages = 1;
    uint64_t boot_info_pages = 1;
    uint64_t memory_map_pages = 0;
    uint64_t memory_map_entries_capacity = 0;
    uint64_t sanitized_count = 0;
    
    if (!st || !st->BootServices || !st->BootServices->AllocatePages || !memory_regions || !out_kernel || !out_boot_info) {
        uefi_serial_puts("[ERROR] uefi_boot_info_allocate: invalid parameters\n");
        return -1;
    }
    
    uefi_serial_puts("[BOOT] Allocating boot structures...\n");

    if (memory_count == 0) {
        uefi_serial_puts("[ERROR] No memory regions provided for boot_info\n");
        return -1;
    }

    /* Size the memory-map allocation from the region count, rounded up to
     * whole pages: this array is what boot_info->memory_map points at. */
    memory_map_pages = ((((uint64_t)memory_count + UEFI_BOOT_MAP_SLACK) * sizeof(vibeos_memory_region_t)) + (UEFI_PAGE_SIZE - 1ull)) / UEFI_PAGE_SIZE;
    if (memory_map_pages == 0) {
        memory_map_pages = 1;
    }

    status = uefi_allocate_pages_with_fallback(st, UEFI_KERNEL_STRUCT_PREFERRED, kernel_pages, &kernel_addr, "kernel_t");
    if (status != 0) {
        uefi_serial_puts("[ERROR] Failed to allocate kernel_t structure\n");
        return -1;
    }
    kernel = (vibeos_kernel_t *)kernel_addr;
    
    status = uefi_allocate_pages_with_fallback(st, UEFI_BOOT_INFO_PREFERRED, boot_info_pages, &boot_info_addr, "boot_info_t");
    if (status != 0) {
        uefi_serial_puts("[ERROR] Failed to allocate boot_info_t structure\n");
        uefi_free_pages_if_possible(st, kernel_addr, kernel_pages);
        return -1;
    }
    boot_info = (vibeos_boot_info_t *)boot_info_addr;
    
    status = uefi_allocate_pages_with_fallback(st, UEFI_BOOT_MAP_PREFERRED, memory_map_pages, &memory_map_addr, "boot memory map");
    if (status != 0) {
        uefi_serial_puts("[ERROR] Failed to allocate memory_map array\n");
        uefi_free_pages_if_possible(st, boot_info_addr, boot_info_pages);
        uefi_free_pages_if_possible(st, kernel_addr, kernel_pages);
        return -1;
    }
    boot_memory_map = (vibeos_memory_region_t *)memory_map_addr;
    
    uefi_serial_puts("[BOOT] kernel_t allocated at 0x");
    uint64_t temp = kernel_addr;
    for (int shift = 60; shift >= 0; shift -= 4) {
        uint64_t nibble = (temp >> shift) & 0xf;
        uefi_serial_putc(nibble < 10 ? '0' + nibble : 'a' + nibble - 10);
    }
    uefi_serial_puts("\n");
    
    uefi_serial_puts("[BOOT] boot_info_t allocated at 0x");
    temp = boot_info_addr;
    for (int shift = 60; shift >= 0; shift -= 4) {
        uint64_t nibble = (temp >> shift) & 0xf;
        uefi_serial_putc(nibble < 10 ? '0' + nibble : 'a' + nibble - 10);
    }
    uefi_serial_puts("\n");
    
    uefi_serial_puts("[BOOT] memory_map allocated at 0x");
    temp = memory_map_addr;
    for (int shift = 60; shift >= 0; shift -= 4) {
        uint64_t nibble = (temp >> shift) & 0xf;
        uefi_serial_putc(nibble < 10 ? '0' + nibble : 'a' + nibble - 10);
    }
    uefi_serial_puts("\n");
    
    /* Firmware pages arrive with whatever was in them; zero all three so
     * every field the kernel reads was written by us. */
    uefi_zero_pages(kernel, kernel_pages);
    uefi_zero_pages(boot_info, boot_info_pages);
    uefi_zero_pages(boot_memory_map, memory_map_pages);

    /* Sanitize into the freshly allocated array: sort, merge and filter the
     * firmware map so the kernel never sees overlapping or unordered
     * regions. Failure here releases everything allocated above. */
    memory_map_entries_capacity = (memory_map_pages * UEFI_PAGE_SIZE) / sizeof(vibeos_memory_region_t);
    g_boot_map_capacity = memory_map_entries_capacity;
    if (vibeos_bootloader_build_boot_info_sanitized(boot_info,
                                                    memory_regions,
                                                    memory_count,
                                                    boot_memory_map,
                                                    memory_map_entries_capacity,
                                                    &sanitized_count) != 0) {
        uefi_serial_puts("[ERROR] Failed to initialize boot_info contract\n");
        uefi_free_pages_if_possible(st, memory_map_addr, memory_map_pages);
        uefi_free_pages_if_possible(st, boot_info_addr, boot_info_pages);
        uefi_free_pages_if_possible(st, kernel_addr, kernel_pages);
        return -1;
    }
    (void)sanitized_count;
    
    /* Populate boot_info with firmware tables */
    boot_info->acpi_rsdp = acpi_rsdp;
    boot_info->smbios_entry = smbios_entry;
    
    uefi_serial_puts("[BOOT] boot_info populated: ");
    {
        char count_str[16];
        int j = 0;
        uint64_t entries = boot_info->memory_map_entries;
        if (entries == 0) {
            count_str[j++] = '0';
        }
        while (entries > 0) {
            count_str[j++] = '0' + (entries % 10);
            entries /= 10;
        }
        count_str[j] = '\0';
        for (int k = j - 1; k >= 0; k--) {
            uefi_serial_putc(count_str[k]);
        }
    }
    uefi_serial_puts(" memory regions, ACPI=");
    if (acpi_rsdp != 0) {
        uefi_serial_puts("yes");
    } else {
        uefi_serial_puts("no");
    }
    uefi_serial_puts(", SMBIOS=");
    if (smbios_entry != 0) {
        uefi_serial_puts("yes");
    } else {
        uefi_serial_puts("no");
    }
    uefi_serial_puts("\n");
    
    *out_kernel = kernel;
    *out_boot_info = boot_info;
    return 0;
}

int uefi_boot_info_refresh_memory_map(EFI_SYSTEM_TABLE *st,
                                      vibeos_boot_info_t *boot_info,
                                      vibeos_memory_region_t *scratch,
                                      uint64_t scratch_capacity,
                                      const vibeos_memory_region_t *extra_region) {
    uint64_t count = 0;

    if (!st || !boot_info || !scratch || scratch_capacity < 2u || g_boot_map_capacity == 0) {
        return -1;
    }
    if (uefi_memory_map_acquire(st, scratch, scratch_capacity - 1u, &count) != 0) {
        return -1;
    }
    /* The firmware map does not list the framebuffer; the loader adds it, and
     * validation refuses a framebuffer the map does not account for. */
    if (extra_region && extra_region->length != 0) {
        int place = vibeos_bootloader_fb_region_place(scratch, count, extra_region->base,
                                                      extra_region->length);
        if (place == 1) {
            scratch[count++] = *extra_region;
        } else if (place < 0) {
            /* Something the firmware now lists overlaps it: the console
             * stays serial rather than the boot failing (M-197). */
            uefi_serial_puts("[WARN] framebuffer overlaps the firmware map; console stays serial-only\n");
            boot_info->framebuffer_base = 0;
            boot_info->framebuffer_width = 0;
            boot_info->framebuffer_height = 0;
        }
    }
    if (vibeos_bootloader_refresh_memory_map(boot_info, scratch, count, g_boot_map_capacity) != 0) {
        return -1;
    }
    g_refresh_info = boot_info;
    g_refresh_scratch = scratch;
    g_refresh_capacity = scratch_capacity;
    if (extra_region) {
        g_refresh_extra = *extra_region;
    } else {
        g_refresh_extra.length = 0;
    }
    uefi_serial_puts("[BOOT] memory map refreshed after loading: ");
    {
        char digits[24];
        int j = 0;
        uint64_t n = boot_info->memory_map_entries;
        do {
            digits[j++] = (char)('0' + (n % 10u));
            n /= 10u;
        } while (n > 0 && j < (int)sizeof(digits));
        while (j > 0) {
            uefi_serial_putc(digits[--j]);
        }
    }
    uefi_serial_puts(" regions\n");
    return 0;
}

/* ExitBootServices refused the key: the map changed since it was taken, so the
 * copy in boot_info is stale too, not only the key (M-193). Only
 * GetMemoryMap is called, which the firmware allows between a failed
 * ExitBootServices and the retry. 1 when there is nothing to refresh. */
int uefi_boot_info_refresh_again(EFI_SYSTEM_TABLE *st) {
    if (!g_refresh_info) {
        return 1;
    }
    return uefi_boot_info_refresh_memory_map(st, g_refresh_info, g_refresh_scratch,
                                             g_refresh_capacity, &g_refresh_extra);
}

int uefi_boot_info_finalize(vibeos_kernel_t *kernel, vibeos_boot_info_t *boot_info) {
    if (!kernel || !boot_info) {
        uefi_serial_puts("[ERROR] uefi_boot_info_finalize: invalid parameters\n");
        return -1;
    }
    
    uefi_serial_puts("[BOOT] Validating boot_info...\n");
    
    /* Validate boot_info structure */
    if (vibeos_bootloader_validate_boot_info(boot_info) != 0) {
        /* One table at a time, SMBIOS first (M-192): the kernel does not
         * read SMBIOS, and dropping ACPI with it costs the MADT - every
         * core but one - for a table nothing uses. */
        if (boot_info->smbios_entry != 0) {
            uefi_serial_puts("[WARN] SMBIOS entry is outside the sanitized memory map; clearing it\n");
            boot_info->smbios_entry = 0;
        }
        if (vibeos_bootloader_validate_boot_info(boot_info) != 0 && boot_info->acpi_rsdp != 0) {
            uefi_serial_puts("[WARN] ACPI RSDP is outside the sanitized memory map; clearing it\n");
            boot_info->acpi_rsdp = 0;
        }
        if (vibeos_bootloader_validate_boot_info(boot_info) != 0) {
            uefi_serial_puts("[ERROR] boot_info validation failed\n");
            return -1;
        }
    }
    
    uefi_serial_puts("[BOOT] boot_info validation passed\n");
    
    uefi_serial_puts("[BOOT] Boot structures finalized and ready for kernel handoff\n");
    return 0;
}
