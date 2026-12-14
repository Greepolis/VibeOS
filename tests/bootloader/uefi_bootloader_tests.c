/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <stdlib.h>

#include "vibeos/boot.h"
#include "vibeos/kernel.h"
#include "vibeos/bootloader.h"
#include "uefi_boot.h"
#include "uefi_protocol.h"
#include "uefi_memory.h"
#include "uefi_boot_info.h"
#include "uefi_boot_handoff.h"
#include "uefi_firmware.h"
#include "uefi_file_io.h"

/* The firmware protocol types come from uefi_file_io.h. The tests used to
 * declare look-alike structs, which made every mock call go through a
 * function pointer of a different type - undefined behaviour, and caught by
 * the sanitizer job. */
typedef EFI_FILE_PROTOCOL mock_file_protocol_t;
typedef EFI_SIMPLE_FILE_SYSTEM_PROTOCOL mock_simple_fs_protocol_t;

typedef struct mock_efi_file_info {
    uint64_t Size;
    uint64_t FileSize;
    uint64_t PhysicalSize;
    EFI_TIME CreateTime;
    EFI_TIME LastAccessTime;
    EFI_TIME ModificationTime;
    uint64_t Attribute;
    uint16_t FileName[1];
} mock_efi_file_info_t;

typedef struct mock_uefi_ctx {
    EFI_BOOT_SERVICES boot_services;
    EFI_SYSTEM_TABLE system_table;
    mock_simple_fs_protocol_t fs_protocol;
    mock_file_protocol_t root_file;
    mock_file_protocol_t kernel_file;
    mock_efi_file_info_t file_info;
    EFI_MEMORY_DESCRIPTOR descriptors[4];
    size_t descriptor_count;
    size_t descriptor_size;
    size_t required_map_size;
    size_t map_keys[8];
    uint32_t map_key_count;
    uint32_t map_key_index;
    EFI_STATUS exit_statuses[8];
    uint32_t exit_status_count;
    uint32_t exit_status_index;
    uint32_t get_memory_map_calls;
    uint32_t grow_map_on_exit_fail;
    uint32_t exit_boot_services_calls;
    uint32_t alloc_address_calls;
    uint32_t alloc_any_calls;
    uint32_t free_pages_calls;
    uint32_t force_first_buffer_too_small;
    uint32_t allocate_address_fail_budget;
    uint32_t allocate_any_fail_budget;
    EFI_STATUS locate_protocol_status;
    EFI_STATUS open_volume_status;
    EFI_STATUS open_file_status;
    EFI_STATUS get_info_status;
    EFI_STATUS read_status;
    uint32_t force_short_read;
    uint32_t open_calls;
    uint32_t close_calls;
    size_t get_info_requested_size;
    uint64_t file_blob_size;
    size_t alloc_pool_offset;
    uint8_t alloc_pool[64u * 4096u];
    uint8_t file_blob[4096u];
} mock_uefi_ctx_t;

static mock_uefi_ctx_t *g_mock_ctx = NULL;

/* Serial stubs for host tests. */
int uefi_serial_init(EFI_SYSTEM_TABLE *st) {
    (void)st;
    return 0;
}

/* Serial stubs.
 *
 * These record what the code under test tried to print instead of discarding
 * it. Discarding made every uefi_serial_puts() call in the bootloader sources
 * genuinely side-effect free in these translation units, which is what the
 * static analysis reported - correctly - as dozens of statements with no
 * effect. Recording is also more useful: a test can assert on the log. */
static char g_serial_log[8192];
static size_t g_serial_log_len;

int uefi_serial_putc(int c) {
    if (g_serial_log_len + 1u < sizeof(g_serial_log)) {
        g_serial_log[g_serial_log_len++] = (char)c;
        g_serial_log[g_serial_log_len] = '\0';
    }
    return c;
}

int uefi_serial_puts(const char *str) {
    if (!str) {
        return -1;
    }
    for (const char *p = str; *p; ++p) {
        (void)uefi_serial_putc((int)(unsigned char)*p);
    }
    return 0;
}

int uefi_serial_printf(const char *fmt, ...) {
    return uefi_serial_puts(fmt);
}

static EFI_STATUS EFIAPI mock_get_memory_map(size_t *memory_map_size,
                                             EFI_MEMORY_DESCRIPTOR *memory_map,
                                             size_t *map_key,
                                             size_t *descriptor_size,
                                             uint32_t *descriptor_version) {
    size_t needed_size;
    if (!g_mock_ctx || !memory_map_size || !map_key || !descriptor_size || !descriptor_version) {
        return EFI_INVALID_PARAMETER;
    }

    g_mock_ctx->get_memory_map_calls++;
    needed_size = g_mock_ctx->required_map_size;

    if (g_mock_ctx->force_first_buffer_too_small && g_mock_ctx->get_memory_map_calls == 1u) {
        *memory_map_size = needed_size;
        return EFI_BUFFER_TOO_SMALL;
    }

    if (!memory_map || *memory_map_size < needed_size) {
        *memory_map_size = needed_size;
        return EFI_BUFFER_TOO_SMALL;
    }

    memcpy(memory_map, g_mock_ctx->descriptors, needed_size);
    *memory_map_size = needed_size;
    *descriptor_size = g_mock_ctx->descriptor_size;
    *descriptor_version = 1u;
    if (g_mock_ctx->map_key_index < g_mock_ctx->map_key_count) {
        *map_key = g_mock_ctx->map_keys[g_mock_ctx->map_key_index++];
    } else {
        *map_key = 0x55u;
    }
    return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI mock_allocate_pages(uint32_t type,
                                             EFI_MEMORY_TYPE memory_type,
                                             size_t pages,
                                             uint64_t *memory) {
    size_t bytes;
    size_t new_offset;
    uint8_t *base;
    (void)memory_type;
    if (!g_mock_ctx || !memory || pages == 0) {
        return EFI_INVALID_PARAMETER;
    }

    if (type == AllocateAddress) {
        g_mock_ctx->alloc_address_calls++;
        if (g_mock_ctx->allocate_address_fail_budget > 0u) {
            g_mock_ctx->allocate_address_fail_budget--;
            return EFI_OUT_OF_RESOURCES;
        }
        bytes = pages * 4096u;
        new_offset = g_mock_ctx->alloc_pool_offset + bytes;
        if (new_offset > sizeof(g_mock_ctx->alloc_pool)) {
            return EFI_OUT_OF_RESOURCES;
        }
        base = &g_mock_ctx->alloc_pool[g_mock_ctx->alloc_pool_offset];
        g_mock_ctx->alloc_pool_offset = new_offset;
        *memory = (uint64_t)(uintptr_t)base;
        return EFI_SUCCESS;
    }

    if (type == AllocateAnyPages) {
        g_mock_ctx->alloc_any_calls++;
        if (g_mock_ctx->allocate_any_fail_budget > 0u) {
            g_mock_ctx->allocate_any_fail_budget--;
            return EFI_OUT_OF_RESOURCES;
        }
        bytes = pages * 4096u;
        new_offset = g_mock_ctx->alloc_pool_offset + bytes;
        if (new_offset > sizeof(g_mock_ctx->alloc_pool)) {
            return EFI_OUT_OF_RESOURCES;
        }
        base = &g_mock_ctx->alloc_pool[g_mock_ctx->alloc_pool_offset];
        g_mock_ctx->alloc_pool_offset = new_offset;
        *memory = (uint64_t)(uintptr_t)base;
        return EFI_SUCCESS;
    }

    return EFI_UNSUPPORTED;
}

static EFI_STATUS EFIAPI mock_free_pages(uint64_t memory, size_t pages) {
    (void)memory;
    (void)pages;
    if (!g_mock_ctx) {
        return EFI_INVALID_PARAMETER;
    }
    g_mock_ctx->free_pages_calls++;
    return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI mock_exit_boot_services(EFI_HANDLE image_handle, size_t map_key) {
    (void)image_handle;
    (void)map_key;
    if (!g_mock_ctx) {
        return EFI_INVALID_PARAMETER;
    }
    g_mock_ctx->exit_boot_services_calls++;
    if (g_mock_ctx->exit_status_index < g_mock_ctx->exit_status_count) {
        EFI_STATUS st = g_mock_ctx->exit_statuses[g_mock_ctx->exit_status_index++];
        if (st != EFI_SUCCESS && g_mock_ctx->grow_map_on_exit_fail) {
            g_mock_ctx->descriptors[0].NumberOfPages += 16u;   /* the map moved */
        }
        return st;
    }
    return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI mock_locate_protocol(EFI_GUID *protocol, void *registration, void **interface) {
    (void)protocol;
    (void)registration;
    if (!g_mock_ctx || !interface) {
        return EFI_INVALID_PARAMETER;
    }
    if (g_mock_ctx->locate_protocol_status != EFI_SUCCESS) {
        return g_mock_ctx->locate_protocol_status;
    }
    *interface = &g_mock_ctx->fs_protocol;
    return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI mock_open_volume(mock_simple_fs_protocol_t *This, mock_file_protocol_t **root) {
    (void)This;
    if (!g_mock_ctx || !root) {
        return EFI_INVALID_PARAMETER;
    }
    if (g_mock_ctx->open_volume_status != EFI_SUCCESS) {
        return g_mock_ctx->open_volume_status;
    }
    *root = &g_mock_ctx->root_file;
    return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI mock_file_open(mock_file_protocol_t *This,
                                        mock_file_protocol_t **new_handle,
                                        const uint16_t *file_name,
                                        uint64_t open_mode,
                                        uint64_t attributes) {
    (void)This;
    (void)file_name;
    (void)open_mode;
    (void)attributes;
    if (!g_mock_ctx || !new_handle) {
        return EFI_INVALID_PARAMETER;
    }
    g_mock_ctx->open_calls++;
    if (g_mock_ctx->open_file_status != EFI_SUCCESS) {
        return g_mock_ctx->open_file_status;
    }
    *new_handle = &g_mock_ctx->kernel_file;
    return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI mock_file_close(mock_file_protocol_t *This) {
    (void)This;
    if (!g_mock_ctx) {
        return EFI_INVALID_PARAMETER;
    }
    g_mock_ctx->close_calls++;
    return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI mock_file_getinfo(mock_file_protocol_t *This,
                                           EFI_GUID *info_type,
                                           size_t *buffer_size,
                                           void *buffer) {
    size_t needed = sizeof(mock_efi_file_info_t);
    mock_efi_file_info_t *info = (mock_efi_file_info_t *)buffer;
    (void)This;
    (void)info_type;
    if (!g_mock_ctx || !buffer_size) {
        return EFI_INVALID_PARAMETER;
    }
    g_mock_ctx->get_info_requested_size = *buffer_size;
    if (g_mock_ctx->get_info_status != EFI_SUCCESS) {
        return g_mock_ctx->get_info_status;
    }
    if (!buffer || *buffer_size < needed) {
        *buffer_size = needed;
        return EFI_BUFFER_TOO_SMALL;
    }
    memset(info, 0, needed);
    info->Size = (uint64_t)needed;
    info->FileSize = g_mock_ctx->file_blob_size;
    *buffer_size = needed;
    return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI mock_file_read(mock_file_protocol_t *This, size_t *buffer_size, void *buffer) {
    size_t requested;
    size_t to_copy;
    (void)This;
    if (!g_mock_ctx || !buffer_size || !buffer) {
        return EFI_INVALID_PARAMETER;
    }
    if (g_mock_ctx->read_status != EFI_SUCCESS) {
        return g_mock_ctx->read_status;
    }
    requested = *buffer_size;
    to_copy = requested;
    if ((uint64_t)to_copy > g_mock_ctx->file_blob_size) {
        to_copy = (size_t)g_mock_ctx->file_blob_size;
    }
    if (g_mock_ctx->force_short_read && to_copy > 0u) {
        to_copy--;
    }
    if (to_copy > 0u) {
        memcpy(buffer, g_mock_ctx->file_blob, to_copy);
    }
    *buffer_size = to_copy;
    return EFI_SUCCESS;
}

static void init_mock(mock_uefi_ctx_t *ctx) {
    uint32_t i;
    memset(ctx, 0, sizeof(*ctx));
    ctx->descriptor_size = sizeof(EFI_MEMORY_DESCRIPTOR);
    ctx->required_map_size = ctx->descriptor_size;
    ctx->locate_protocol_status = EFI_SUCCESS;
    ctx->open_volume_status = EFI_SUCCESS;
    ctx->open_file_status = EFI_SUCCESS;
    ctx->get_info_status = EFI_SUCCESS;
    ctx->read_status = EFI_SUCCESS;
    ctx->file_blob_size = 64u;
    for (i = 0; i < (uint32_t)ctx->file_blob_size; i++) {
        ctx->file_blob[i] = (uint8_t)(0x40u + i);
    }

    ctx->boot_services.GetMemoryMap = mock_get_memory_map;
    ctx->boot_services.AllocatePages = mock_allocate_pages;
    ctx->boot_services.FreePages = mock_free_pages;
    ctx->boot_services.ExitBootServices = mock_exit_boot_services;
    ctx->boot_services.LocateProtocol = mock_locate_protocol;

    ctx->fs_protocol.OpenVolume = mock_open_volume;
    ctx->root_file.Open = mock_file_open;
    ctx->root_file.Close = mock_file_close;
    ctx->kernel_file.Close = mock_file_close;
    ctx->kernel_file.GetInfo = mock_file_getinfo;
    ctx->kernel_file.Read = mock_file_read;

    ctx->system_table.BootServices = &ctx->boot_services;
    g_mock_ctx = ctx;
}

static int test_memory_map_retry_and_conversion(void) {
    /* Static: setup_mock_context() publishes its address in a file-scope
     * pointer that outlives this function, so it must not be a stack local. */
    static mock_uefi_ctx_t ctx;
    vibeos_memory_region_t regions[8];
    uint64_t out_count = 0;
    int rc;

    init_mock(&ctx);
    ctx.force_first_buffer_too_small = 1u;
    ctx.descriptor_count = 2u;
    ctx.required_map_size = ctx.descriptor_count * ctx.descriptor_size;
    ctx.map_keys[0] = 101u;
    ctx.map_key_count = 1u;

    ctx.descriptors[0].Type = EfiConventionalMemory;
    ctx.descriptors[0].PhysicalStart = 0x100000ull;
    ctx.descriptors[0].NumberOfPages = 16u;
    ctx.descriptors[1].Type = EfiACPIReclaimMemory;
    ctx.descriptors[1].PhysicalStart = 0x200000ull;
    ctx.descriptors[1].NumberOfPages = 2u;

    rc = uefi_memory_map_acquire(&ctx.system_table, regions, 8u, &out_count);
    if (rc != 0) {
        return -1;
    }
    if (ctx.get_memory_map_calls < 2u) {
        return -1;
    }
    if (out_count != 2u) {
        return -1;
    }
    if (regions[0].type != VIBEOS_MEMORY_REGION_USABLE || regions[1].type != VIBEOS_MEMORY_REGION_ACPI_RECLAIMABLE) {
        return -1;
    }
    return 0;
}

static int test_boot_info_allocation_fallback(void) {
    /* Static: setup_mock_context() publishes its address in a file-scope
     * pointer that outlives this function, so it must not be a stack local. */
    static mock_uefi_ctx_t ctx;
    vibeos_memory_region_t in_regions[3];
    vibeos_kernel_t *kernel = NULL;
    vibeos_boot_info_t *boot_info = NULL;
    int rc;

    init_mock(&ctx);
    ctx.allocate_address_fail_budget = 3u;
    ctx.descriptor_count = 1u;
    ctx.required_map_size = ctx.descriptor_size;

    memset(in_regions, 0, sizeof(in_regions));
    in_regions[0].base = 0x100000ull;
    in_regions[0].length = 0x1000ull;
    in_regions[0].type = VIBEOS_MEMORY_REGION_USABLE;
    in_regions[1].base = 0x200000ull;
    in_regions[1].length = 0x1000ull;
    in_regions[1].type = VIBEOS_MEMORY_REGION_ACPI_RECLAIMABLE;
    in_regions[2].base = 0x90000000ull;
    in_regions[2].length = 0x2000ull;
    in_regions[2].type = VIBEOS_MEMORY_REGION_MMIO;

    rc = uefi_boot_info_allocate(&ctx.system_table,
                                 in_regions,
                                 3u,
                                 0x1234000ull,
                                 0x5678000ull,
                                 NULL,
                                 &kernel,
                                 &boot_info);
    if (rc != 0 || !kernel || !boot_info) {
        return -1;
    }
    if (ctx.alloc_address_calls < 3u || ctx.alloc_any_calls < 3u) {
        return -1;
    }
    if (boot_info->memory_map_entries != 3u) {
        return -1;
    }
    if (boot_info->memory_map[2].base != in_regions[2].base) {
        return -1;
    }
    if (boot_info->acpi_rsdp != 0x1234000ull || boot_info->smbios_entry != 0x5678000ull) {
        return -1;
    }
    return 0;
}

static int test_exit_boot_services_retry_policy(void) {
    /* Static: setup_mock_context() publishes its address in a file-scope
     * pointer that outlives this function, so it must not be a stack local. */
    static mock_uefi_ctx_t ctx;
    int rc;

    init_mock(&ctx);
    ctx.descriptor_count = 1u;
    ctx.required_map_size = ctx.descriptor_size;
    ctx.map_keys[0] = 77u;
    ctx.map_keys[1] = 78u;
    ctx.map_key_count = 2u;
    ctx.exit_statuses[0] = EFI_INVALID_PARAMETER;
    ctx.exit_statuses[1] = EFI_SUCCESS;
    ctx.exit_status_count = 2u;

    rc = uefi_boot_exit_services(&ctx.system_table, (EFI_HANDLE)(uintptr_t)0x1u, 3u);
    if (rc != 0) {
        return -1;
    }
    if (ctx.exit_boot_services_calls != 2u) {
        return -1;
    }
    if (ctx.get_memory_map_calls < 2u) {
        return -1;
    }
    return 0;
}

/* M-193: the retry hands over the map that goes with the key it used. The
 * mock's map grows when the first ExitBootServices fails; the boot_info the
 * kernel receives must say so. */
static int test_exit_boot_services_retry_refreshes_map(void) {
    static mock_uefi_ctx_t ctx;
    static vibeos_memory_region_t scratch[8];
    vibeos_memory_region_t in_regions[1];
    vibeos_kernel_t *kernel = NULL;
    vibeos_boot_info_t *boot_info = NULL;
    uint64_t i, conv = 0;

    init_mock(&ctx);
    ctx.descriptor_count = 1u;
    ctx.descriptors[0].Type = 7u;   /* EfiConventionalMemory */
    ctx.descriptors[0].PhysicalStart = 0x100000ull;
    ctx.descriptors[0].NumberOfPages = 16u;
    memset(in_regions, 0, sizeof(in_regions));
    in_regions[0].base = 0x100000ull;
    in_regions[0].length = 0x10000ull;
    in_regions[0].type = VIBEOS_MEMORY_REGION_USABLE;
    if (uefi_boot_info_allocate(&ctx.system_table, in_regions, 1u, 0, 0, NULL, &kernel, &boot_info) != 0 ||
        !boot_info) {
        return -1;
    }
    if (uefi_boot_info_refresh_memory_map(&ctx.system_table, boot_info, scratch, 8u, NULL) != 0) {
        return -1;
    }
    ctx.exit_statuses[0] = EFI_INVALID_PARAMETER;
    ctx.exit_statuses[1] = EFI_SUCCESS;
    ctx.exit_status_count = 2u;
    ctx.grow_map_on_exit_fail = 1u;
    if (uefi_boot_exit_services(&ctx.system_table, (EFI_HANDLE)(uintptr_t)0x1u, 3u) != 0) {
        return -1;
    }
    for (i = 0; i < boot_info->memory_map_entries; i++) {
        if (boot_info->memory_map[i].type == VIBEOS_MEMORY_REGION_USABLE) {
            conv += boot_info->memory_map[i].length;
        }
    }
    return conv == 32u * 4096u ? 0 : -1;
}

static int test_exit_boot_services_non_retryable_failure(void) {
    /* Static: setup_mock_context() publishes its address in a file-scope
     * pointer that outlives this function, so it must not be a stack local. */
    static mock_uefi_ctx_t ctx;
    int rc;

    init_mock(&ctx);
    ctx.descriptor_count = 1u;
    ctx.required_map_size = ctx.descriptor_size;
    ctx.map_keys[0] = 77u;
    ctx.map_key_count = 1u;
    ctx.exit_statuses[0] = EFI_DEVICE_ERROR;
    ctx.exit_status_count = 1u;

    rc = uefi_boot_exit_services(&ctx.system_table, (EFI_HANDLE)(uintptr_t)0x1u, 3u);
    if (rc == 0) {
        return -1;
    }
    if (ctx.exit_boot_services_calls != 1u) {
        return -1;
    }
    return 0;
}

/* Builds an RSDP whose checksums are right: 20 bytes for revision 0, and the
 * extended 36 bytes (own length, own checksum) for revision 2. */
static void make_rsdp(uint8_t *buf, uint8_t revision) {
    uint32_t len = revision >= 2u ? 36u : 20u;
    uint32_t i;
    uint8_t sum = 0u;

    memset(buf, 0, 36u);
    memcpy(buf, "RSD PTR ", 8u);
    buf[15] = revision;
    if (revision >= 2u) {
        buf[20] = 36u;
        for (i = 0; i < 20u; i++) {
            sum = (uint8_t)(sum + buf[i]);
        }
        buf[8] = (uint8_t)(0u - sum);
        sum = 0u;
        for (i = 0; i < len; i++) {
            sum = (uint8_t)(sum + buf[i]);
        }
        buf[32] = (uint8_t)(0u - sum);
    } else {
        for (i = 0; i < len; i++) {
            sum = (uint8_t)(sum + buf[i]);
        }
        buf[8] = (uint8_t)(0u - sum);
    }
}

static int test_firmware_table_discovery_paths(void) {
    /* Static: setup_mock_context() publishes its address in a file-scope
     * pointer that outlives this function, so it must not be a stack local. */
    static mock_uefi_ctx_t ctx;
    /* Static for the same reason ctx is: ctx.system_table points at this
     * array and outlives the call, so a stack array would leave a dangling
     * pointer behind. */
    static EFI_CONFIGURATION_TABLE_ENTRY tables[3];
    /* Real bytes: the loader reads an RSDP now, so an invented address would
     * be dereferenced. */
    static uint8_t rsdp1[36];
    static uint8_t rsdp2[36];
    uint64_t acpi_rsdp = 0;
    uint64_t smbios_entry = 0;

    static const EFI_GUID acpi_guid = {
        0x8868e871u, 0xe4f1u, 0x11d3u, {0xbcu, 0x22u, 0x00u, 0x80u, 0xc7u, 0x3cu, 0x88u, 0x81u}
    };
    static const EFI_GUID acpi2_guid = {
        0x8cc346f4u, 0x6ceeu, 0x4c14u, {0x9bu, 0x85u, 0xcdu, 0xbau, 0xb8u, 0xcau, 0x5cu, 0x16u}
    };
    static const EFI_GUID smbios_guid = {
        0xeb9d2d31u, 0x2d88u, 0x11d3u, {0x9au, 0x16u, 0x00u, 0x90u, 0x27u, 0x3fu, 0xc1u, 0x4du}
    };

    init_mock(&ctx);
    make_rsdp(rsdp1, 0u);
    make_rsdp(rsdp2, 2u);
    memset(tables, 0, sizeof(tables));
    tables[0].VendorGuid = acpi_guid;
    tables[0].VendorTable = rsdp1;
    tables[1].VendorGuid = smbios_guid;
    tables[1].VendorTable = (void *)(uintptr_t)0x2000u;
    tables[2].VendorGuid = acpi2_guid;
    tables[2].VendorTable = rsdp2;

    ctx.system_table.ConfigurationTable = tables;
    ctx.system_table.NumberOfTableEntries = 3u;

    if (uefi_firmware_discover_tables(&ctx.system_table, &acpi_rsdp, &smbios_entry) != 0) {
        return -1;
    }
    if (acpi_rsdp != (uint64_t)(uintptr_t)rsdp2) {
        return -1;
    }
    if (smbios_entry != 0x2000u) {
        return -1;
    }

    /* A 2.0 RSDP whose extended checksum is wrong is refused, and the valid
     * 1.0 one is used instead (M-199). */
    rsdp2[32] = (uint8_t)(rsdp2[32] + 1u);
    if (uefi_firmware_discover_tables(&ctx.system_table, &acpi_rsdp, &smbios_entry) != 0 ||
        acpi_rsdp != (uint64_t)(uintptr_t)rsdp1) {
        return -1;
    }

    /* Both bad: no RSDP at all rather than one the kernel cannot use. */
    rsdp1[8] = (uint8_t)(rsdp1[8] + 1u);
    if (uefi_firmware_discover_tables(&ctx.system_table, &acpi_rsdp, &smbios_entry) != 0 ||
        acpi_rsdp != 0u) {
        return -1;
    }

    /* A 2.0 RSDP whose whole length sums to zero but whose first twenty bytes
     * do not is refused: a 1.0 reader checks only those twenty. */
    make_rsdp(rsdp1, 0u);
    make_rsdp(rsdp2, 2u);
    rsdp2[8] = (uint8_t)(rsdp2[8] + 1u);
    rsdp2[32] = (uint8_t)(rsdp2[32] - 1u);
    if (uefi_firmware_discover_tables(&ctx.system_table, &acpi_rsdp, &smbios_entry) != 0 ||
        acpi_rsdp != (uint64_t)(uintptr_t)rsdp1) {
        return -1;
    }
    rsdp1[8] = (uint8_t)(rsdp1[8] + 1u);

    /* A wrong signature with correct checksums is refused too. */
    make_rsdp(rsdp2, 2u);
    rsdp2[0] = 'X';
    rsdp2[8] = (uint8_t)(rsdp2[8] - ('X' - 'R'));
    if (uefi_firmware_discover_tables(&ctx.system_table, &acpi_rsdp, &smbios_entry) != 0 ||
        acpi_rsdp != 0u) {
        return -1;
    }
    return 0;
}

static int test_file_read_all_success(void) {
    /* Static: setup_mock_context() publishes its address in a file-scope
     * pointer that outlives this function, so it must not be a stack local. */
    static mock_uefi_ctx_t ctx;
    static const uint16_t kernel_path[] = {
        '\\', 'E', 'F', 'I', '\\', 'B', 'O', 'O', 'T', '\\', 'V', 'I', 'B', 'E', 'O', 'S', 'K', 'R', '.', 'E', 'L', 'F', 0
    };
    void *buffer = NULL;
    uint64_t size = 0;
    int rc;
    uint32_t i;

    init_mock(&ctx);
    ctx.file_blob_size = 32u;
    for (i = 0; i < (uint32_t)ctx.file_blob_size; i++) {
        ctx.file_blob[i] = (uint8_t)(i + 1u);
    }

    rc = uefi_file_read_all((EFI_HANDLE)(uintptr_t)0x1u, &ctx.system_table, kernel_path, &buffer, &size);
    if (rc != 0 || !buffer || size != 32u) {
        return -1;
    }
    if (memcmp(buffer, ctx.file_blob, (size_t)size) != 0) {
        return -1;
    }
    uefi_file_free_buffer(&ctx.system_table, buffer, size);
    if (ctx.open_calls != 1u || ctx.close_calls < 2u || ctx.alloc_any_calls < 2u || ctx.free_pages_calls < 2u) {
        return -1;
    }
    return 0;
}

static EFI_STATUS EFIAPI mock_handle_protocol_refuse(void *handle, EFI_GUID *protocol, void **interface) {
    (void)handle;
    (void)protocol;
    (void)interface;
    return EFI_UNSUPPORTED;
}

/* M-194: a firmware that can name the loader's volume, whose volume does not
 * open, gets a refusal - not the first filesystem it lists. */
static int test_file_read_own_volume_only(void) {
    static mock_uefi_ctx_t ctx;
    static const uint16_t kernel_path[] = {'K', 0};
    void *buffer = NULL;
    uint64_t size = 0;

    init_mock(&ctx);
    ctx.boot_services.HandleProtocol = mock_handle_protocol_refuse;
    if (uefi_file_read_all((EFI_HANDLE)(uintptr_t)0x1u, &ctx.system_table, kernel_path, &buffer, &size) == 0) {
        return -1;
    }
    return ctx.open_calls == 0u ? 0 : -1;
}

static int test_file_read_all_missing_file(void) {
    /* Static: setup_mock_context() publishes its address in a file-scope
     * pointer that outlives this function, so it must not be a stack local. */
    static mock_uefi_ctx_t ctx;
    static const uint16_t kernel_path[] = {
        '\\', 'E', 'F', 'I', '\\', 'B', 'O', 'O', 'T', '\\', 'V', 'I', 'B', 'E', 'O', 'S', 'K', 'R', '.', 'E', 'L', 'F', 0
    };
    void *buffer = NULL;
    uint64_t size = 0;

    init_mock(&ctx);
    ctx.open_file_status = EFI_NOT_READY;
    if (uefi_file_read_all((EFI_HANDLE)(uintptr_t)0x1u, &ctx.system_table, kernel_path, &buffer, &size) == 0) {
        return -1;
    }
    return 0;
}

static int test_file_read_all_empty_file(void) {
    /* Static: setup_mock_context() publishes its address in a file-scope
     * pointer that outlives this function, so it must not be a stack local. */
    static mock_uefi_ctx_t ctx;
    static const uint16_t kernel_path[] = {
        '\\', 'E', 'F', 'I', '\\', 'B', 'O', 'O', 'T', '\\', 'V', 'I', 'B', 'E', 'O', 'S', 'K', 'R', '.', 'E', 'L', 'F', 0
    };
    void *buffer = NULL;
    uint64_t size = 0;

    init_mock(&ctx);
    ctx.file_blob_size = 0u;
    if (uefi_file_read_all((EFI_HANDLE)(uintptr_t)0x1u, &ctx.system_table, kernel_path, &buffer, &size) == 0) {
        return -1;
    }
    return 0;
}

static int test_file_read_all_alloc_failure(void) {
    /* Static: setup_mock_context() publishes its address in a file-scope
     * pointer that outlives this function, so it must not be a stack local. */
    static mock_uefi_ctx_t ctx;
    static const uint16_t kernel_path[] = {
        '\\', 'E', 'F', 'I', '\\', 'B', 'O', 'O', 'T', '\\', 'V', 'I', 'B', 'E', 'O', 'S', 'K', 'R', '.', 'E', 'L', 'F', 0
    };
    void *buffer = NULL;
    uint64_t size = 0;

    init_mock(&ctx);
    ctx.allocate_any_fail_budget = 1u;
    if (uefi_file_read_all((EFI_HANDLE)(uintptr_t)0x1u, &ctx.system_table, kernel_path, &buffer, &size) == 0) {
        return -1;
    }
    return 0;
}

static int test_file_read_all_short_read(void) {
    /* Static: setup_mock_context() publishes its address in a file-scope
     * pointer that outlives this function, so it must not be a stack local. */
    static mock_uefi_ctx_t ctx;
    static const uint16_t kernel_path[] = {
        '\\', 'E', 'F', 'I', '\\', 'B', 'O', 'O', 'T', '\\', 'V', 'I', 'B', 'E', 'O', 'S', 'K', 'R', '.', 'E', 'L', 'F', 0
    };
    void *buffer = NULL;
    uint64_t size = 0;

    init_mock(&ctx);
    ctx.file_blob_size = 16u;
    ctx.force_short_read = 1u;
    if (uefi_file_read_all((EFI_HANDLE)(uintptr_t)0x1u, &ctx.system_table, kernel_path, &buffer, &size) == 0) {
        return -1;
    }
    return 0;
}

/* #167: a GOP mode whose surface is larger than its framebuffer is not used. */
static int test_framebuffer_fits(void) {
    if (!vibeos_bootloader_fb_fits(0x80000000ull, 1920u * 1080u * 4u, 1920u, 1080u)) {
        return -1;   /* exactly enough */
    }
    if (vibeos_bootloader_fb_fits(0x80000000ull, 4096u, 1920u, 1080u)) {
        return -1;   /* the issue's example: a page for 8 MiB of pixels */
    }
    if (vibeos_bootloader_fb_fits(0x80000000ull, ~0ull, 0xFFFFFFFFu, 0xFFFFFFFFu) ||
        vibeos_bootloader_fb_fits(0x80000000ull, 4096u, 0u, 1080u) ||
        vibeos_bootloader_fb_fits(0u, 1u << 30, 1024u, 768u)) {
        return -1;   /* absurd sizes, no width, no base */
    }
    if (vibeos_bootloader_fb_fits(0xFFFFFFFFFFFFF000ull, 0x10000u, 64u, 64u)) {
        return -1;   /* a range that wraps */
    }
    return 0;
}

int main(void) {
    int failures = 0;

#define RUN_TEST(fn) do { if ((fn)() != 0) { failures++; printf("FAIL:%s\n", #fn); } } while (0)
    RUN_TEST(test_memory_map_retry_and_conversion);
    RUN_TEST(test_boot_info_allocation_fallback);
    RUN_TEST(test_exit_boot_services_retry_policy);
    RUN_TEST(test_file_read_own_volume_only);
    RUN_TEST(test_exit_boot_services_retry_refreshes_map);
    RUN_TEST(test_exit_boot_services_non_retryable_failure);
    RUN_TEST(test_firmware_table_discovery_paths);
    RUN_TEST(test_file_read_all_success);
    RUN_TEST(test_file_read_all_missing_file);
    RUN_TEST(test_file_read_all_empty_file);
    RUN_TEST(test_file_read_all_alloc_failure);
    RUN_TEST(test_file_read_all_short_read);
    RUN_TEST(test_framebuffer_fits);
#undef RUN_TEST

    if (failures != 0) {
        printf("bootloader-test-failures=%d\n", failures);
        return 1;
    }

    printf("bootloader-tests=pass\n");
    return 0;
}
