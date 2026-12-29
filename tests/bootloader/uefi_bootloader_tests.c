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
#include "uefi_slot.h"
#include "uefi_auth.h"
#include "boot_sig_fixture.h"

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
    /* The firmware's own value and not the loader's name for it (M-332). */
    ctx.exit_statuses[0] = 0x8000000000000002ull;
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
        '\\', 'E', 'F', 'I', '\\', 'B', 'O', 'O', 'T', '\\', 'G', 'I', 'A', 'N', 'O', 'K', 'R', '.', 'E', 'L', 'F', 0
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
        '\\', 'E', 'F', 'I', '\\', 'B', 'O', 'O', 'T', '\\', 'G', 'I', 'A', 'N', 'O', 'K', 'R', '.', 'E', 'L', 'F', 0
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
        '\\', 'E', 'F', 'I', '\\', 'B', 'O', 'O', 'T', '\\', 'G', 'I', 'A', 'N', 'O', 'K', 'R', '.', 'E', 'L', 'F', 0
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
        '\\', 'E', 'F', 'I', '\\', 'B', 'O', 'O', 'T', '\\', 'G', 'I', 'A', 'N', 'O', 'K', 'R', '.', 'E', 'L', 'F', 0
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
        '\\', 'E', 'F', 'I', '\\', 'B', 'O', 'O', 'T', '\\', 'G', 'I', 'A', 'N', 'O', 'K', 'R', '.', 'E', 'L', 'F', 0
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

/* M-332: what firmware returns, written out, as the specification has it. The
 * mocks above return the loader's own constants, so a wrong one agreed with
 * itself for as long as it existed. */
static int test_firmware_status_values(void) {
    if (EFI_INVALID_PARAMETER != 0x8000000000000002ull ||
        EFI_BUFFER_TOO_SMALL != 0x8000000000000005ull ||
        EFI_NOT_FOUND != 0x800000000000000eull ||
        EFI_SECURITY_VIOLATION != 0x800000000000001aull) {
        return -1;
    }
    return 0;
}

static struct {
    EFI_STATUS status;
    size_t size;
    uint8_t value;
} g_variable[2];   /* SecureBoot, SetupMode */

static EFI_STATUS EFIAPI mock_get_variable(const uint16_t *name, const EFI_GUID *vendor,
                                           uint32_t *attributes, size_t *size, void *data) {
    /* 8be4df61-93ca-11d2-aa0d-00e098032b8c as it lies in memory. */
    static const uint8_t global[16] = {0x61, 0xdf, 0xe4, 0x8b, 0xca, 0x93, 0xd2, 0x11,
                                       0xaa, 0x0d, 0x00, 0xe0, 0x98, 0x03, 0x2b, 0x8c};
    static const char *const names[2] = {"SecureBoot", "SetupMode"};
    size_t which;

    (void)attributes;
    if (memcmp(vendor, global, sizeof(global)) != 0) {
        return 0x800000000000000eull;
    }
    for (which = 0; which < 2u; which++) {
        size_t i = 0;
        while (names[which][i] != '\0' && name[i] == (uint16_t)names[which][i]) {
            i++;
        }
        if (names[which][i] != '\0' || name[i] != 0u) {
            continue;
        }
        if (g_variable[which].status == 0u) {
            if (*size < g_variable[which].size) {
                *size = g_variable[which].size;
                return 0x8000000000000005ull;
            }
            *size = g_variable[which].size;
            memcpy(data, &g_variable[which].value, 1);
        }
        return g_variable[which].status;
    }
    return 0x800000000000000eull;
}

static vibeos_secure_boot_t secure_boot_with(EFI_STATUS status, size_t size, uint8_t value) {
    static mock_uefi_ctx_t ctx;
    static EFI_RUNTIME_SERVICES runtime;

    init_mock(&ctx);
    memset(&runtime, 0, sizeof(runtime));
    runtime.GetVariable = mock_get_variable;
    ctx.system_table.RuntimeServices = &runtime;
    g_variable[0].status = status;
    g_variable[0].size = size;
    g_variable[0].value = value;
    g_variable[1].status = 0u;
    g_variable[1].size = 1u;
    g_variable[1].value = 0u;
    g_serial_log_len = 0;
    g_serial_log[0] = '\0';
    return uefi_firmware_secure_boot(&ctx.system_table);
}

static int test_secure_boot_variable(void) {
    static mock_uefi_ctx_t ctx;
    vibeos_firmware_tag_t tags[4];
    uint32_t count = 0;

    if (secure_boot_with(0u, 1u, 1u) != VIBEOS_SECURE_BOOT_ON ||
        strstr(g_serial_log, "firmware=on setup_mode=off") == NULL) {
        return -1;
    }
    if (secure_boot_with(0u, 1u, 0u) != VIBEOS_SECURE_BOOT_OFF) {
        return -1;
    }
    /* Firmware with no Secure Boot has no such variable. */
    if (secure_boot_with(0x800000000000000eull, 0u, 0u) != VIBEOS_SECURE_BOOT_OFF) {
        return -1;
    }
    /* Everything else is not an answer: a device error, a value that is
     * neither, a variable of another size, no runtime services. */
    if (secure_boot_with(0x8000000000000007ull, 0u, 0u) != VIBEOS_SECURE_BOOT_UNKNOWN ||
        strstr(g_serial_log, "firmware=unknown") == NULL ||
        secure_boot_with(0u, 1u, 2u) != VIBEOS_SECURE_BOOT_UNKNOWN ||
        secure_boot_with(0u, 4u, 0u) != VIBEOS_SECURE_BOOT_UNKNOWN ||
        secure_boot_with(0u, 0u, 0u) != VIBEOS_SECURE_BOOT_UNKNOWN) {
        return -1;
    }
    init_mock(&ctx);
    if (uefi_firmware_secure_boot(&ctx.system_table) != VIBEOS_SECURE_BOOT_UNKNOWN) {
        return -1;
    }

    /* And the kernel is told what was read. */
    if (uefi_firmware_discover_security_settings(VIBEOS_SECURE_BOOT_ON, tags, 4u, &count) != 0 ||
        count != 2u || tags[0].type != VIBEOS_FIRMWARE_TAG_SECURE_BOOT || tags[0].value != 1u) {
        return -1;
    }
    if (uefi_firmware_discover_security_settings(VIBEOS_SECURE_BOOT_OFF, tags, 4u, &count) != 0 ||
        tags[0].value != 0u) {
        return -1;
    }
    return 0;
}

static void from_hex(uint8_t *out, const char *hex) {
    size_t i;
    for (i = 0; hex[2u * i] != '\0'; i++) {
        char pair[3] = {hex[2u * i], hex[2u * i + 1u], '\0'};
        out[i] = (uint8_t)strtoul(pair, NULL, 16);
    }
}

static int test_sha512_and_ed25519_vectors(void) {
    /* RFC 8032, 7.1: tests 1 to 3. */
    static const struct {
        const char *key;
        const char *message;
        const char *sig;
    } v[3] = {
        {"d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a", "",
         "e5564300c360ac729086e2cc806e828a84877f1eb8e5d974d873e065224901555fb8821590a33bacc61e39701cf9b46b"
         "d25bf5f0595bbe24655141438e7a100b"},
        {"3d4017c3e843895a92b70aa74d1b7ebc9c982ccf2ec4968cc0cd55f12af4660c", "72",
         "92a009a9f0d4cab8720e820b5f642540a2b27b5416503f8fb3762223ebdb69da085ac1e43e15996e458f3613d0f11d8c"
         "387b2eaeb4302aeeb00d291612bb0c00"},
        {"fc51cd8e6218a1a38da47ed00230f0580816ed13ba3303ac5deb911548908025", "af82",
         "6291d657deec24024827e69c3abe01a30ce548a284743a445e3680d7db5ac3ac18ff9b538d16f290ae67f760984dc659"
         "4a7c15e9716ed28dc027beceea1ec40a"}};
    static const uint8_t order[32] = {0xed, 0xd3, 0xf5, 0x5c, 0x1a, 0x63, 0x12, 0x58,
                                      0xd6, 0x9c, 0xf7, 0xa2, 0xde, 0xf9, 0xde, 0x14,
                                      0,    0,    0,    0,    0,    0,    0,    0,
                                      0,    0,    0,    0,    0,    0,    0,    0x10};
    uint8_t want[64];
    uint8_t got[64];
    uint8_t million[1000];
    vibeos_sha512_t h;
    size_t i;

    /* FIPS 180-4's own examples: "abc", and a million times 'a' in pieces that
     * do not divide the block. */
    from_hex(want, "ddaf35a193617abacc417349ae20413112e6fa4e89a97ea20a9eeee64b55d39a"
                   "2192992a274fc1a836ba3c23a3feebbd454d4423643ce80e2a9ac94fa54ca49f");
    vibeos_sha512_init(&h);
    vibeos_sha512_update(&h, "abc", 3);
    vibeos_sha512_final(&h, got);
    if (memcmp(want, got, 64) != 0) {
        return -1;
    }
    from_hex(want, "e718483d0ce769644e2e42c7bc15b4638e1f98b13b2044285632a803afa973eb"
                   "de0ff244877ea60a4cb0432ce577c31beb009c5c2c49aa2e4eadb217ad8cc09b");
    memset(million, 'a', sizeof(million));
    vibeos_sha512_init(&h);
    for (i = 0; i < 1000u; i++) {
        vibeos_sha512_update(&h, million, sizeof(million));
    }
    vibeos_sha512_final(&h, got);
    if (memcmp(want, got, 64) != 0) {
        return -1;
    }

    for (i = 0; i < 3u; i++) {
        uint8_t key[32];
        uint8_t message[2];
        uint8_t sig[64];
        size_t size = strlen(v[i].message) / 2u;
        unsigned carry = 0;
        unsigned j;

        from_hex(key, v[i].key);
        from_hex(message, v[i].message);
        from_hex(sig, v[i].sig);
        if (vibeos_ed25519_verify(sig, key, message, size) != 0) {
            return -1;
        }
        for (j = 0; j < 64u; j++) {
            sig[j] ^= 4u;
            if (vibeos_ed25519_verify(sig, key, message, size) == 0) {
                return -1;
            }
            sig[j] ^= 4u;
        }
        key[7] ^= 1u;
        if (vibeos_ed25519_verify(sig, key, message, size) == 0) {
            return -1;
        }
        key[7] ^= 1u;
        /* The same signature with the group's order added to S: the equation
         * still holds, and it is not a signature anybody made. */
        for (j = 0; j < 32u; j++) {
            carry += (unsigned)sig[32u + j] + order[j];
            sig[32u + j] = (uint8_t)carry;
            carry >>= 8;
        }
        if (vibeos_ed25519_verify(sig, key, message, size) == 0) {
            return -1;
        }
    }
    return 0;
}

#define AUTH(sig, key, name, text) \
    vibeos_boot_auth_check(sig, sizeof(sig), key, name, text, sizeof(text) - 1u)

static int test_boot_auth(void) {
    uint8_t sig[sizeof(fixture_sig)];
    char kernel[sizeof(fixture_kernel)];
    size_t i;

    if (AUTH(fixture_sig, fixture_key, "GIANOKR.ELF", fixture_kernel) != VIBEOS_AUTH_OK ||
        AUTH(fixture_sig, fixture_key, "INIT.ELF", fixture_init) != VIBEOS_AUTH_OK) {
        return -1;
    }
    /* A changed byte, a byte less, and the other file under this name. */
    memcpy(kernel, fixture_kernel, sizeof(kernel));
    kernel[sizeof(kernel) - 2u] ^= 1;
    if (AUTH(fixture_sig, fixture_key, "GIANOKR.ELF", kernel) != VIBEOS_AUTH_MISMATCH ||
        vibeos_boot_auth_check(fixture_sig, sizeof(fixture_sig), fixture_key, "GIANOKR.ELF",
                               fixture_kernel, sizeof(fixture_kernel) - 2u) != VIBEOS_AUTH_MISMATCH ||
        AUTH(fixture_sig, fixture_key, "GIANOKR.ELF", fixture_init) != VIBEOS_AUTH_MISMATCH) {
        return -1;
    }
    /* A name that is the beginning of a listed one, or goes on past it. */
    if (AUTH(fixture_sig, fixture_key, "GIANOKR", fixture_kernel) != VIBEOS_AUTH_NOT_LISTED ||
        AUTH(fixture_sig, fixture_key, "GIANOKR.ELF2", fixture_kernel) != VIBEOS_AUTH_NOT_LISTED ||
        AUTH(fixture_sig_kernel_only, fixture_key, "INIT.ELF", fixture_init) != VIBEOS_AUTH_NOT_LISTED) {
        return -1;
    }
    if (AUTH(fixture_sig, fixture_other_key, "GIANOKR.ELF", fixture_kernel) !=
        VIBEOS_AUTH_BAD_SIGNATURE) {
        return -1;
    }
    if (vibeos_boot_auth_check(NULL, 0, fixture_key, "GIANOKR.ELF", fixture_kernel,
                               sizeof(fixture_kernel) - 1u) != VIBEOS_AUTH_NO_SIGNATURE ||
        vibeos_boot_auth_check(fixture_sig, sizeof(fixture_sig) - 1u, fixture_key, "GIANOKR.ELF",
                               fixture_kernel, sizeof(fixture_kernel) - 1u) != VIBEOS_AUTH_MALFORMED ||
        AUTH(fixture_sig_three, fixture_key, "GIANOKR.ELF", fixture_kernel) != VIBEOS_AUTH_MALFORMED) {
        return -1;
    }
    /* No byte of the list can be changed, the padding included. */
    for (i = 0; i < sizeof(sig); i++) {
        memcpy(sig, fixture_sig, sizeof(sig));
        sig[i] ^= 0x10u;
        if (AUTH(sig, fixture_key, "GIANOKR.ELF", fixture_kernel) == VIBEOS_AUTH_OK) {
            return -1;
        }
    }
    return 0;
}

static int test_boot_auth_policy(void) {
    int r;
    for (r = VIBEOS_AUTH_OK; r <= VIBEOS_AUTH_MISMATCH; r++) {
        int verified = r == VIBEOS_AUTH_OK;
        if (vibeos_boot_auth_allows(VIBEOS_SECURE_BOOT_OFF, (vibeos_auth_t)r) != 1 ||
            vibeos_boot_auth_allows(VIBEOS_SECURE_BOOT_ON, (vibeos_auth_t)r) != verified ||
            vibeos_boot_auth_allows(VIBEOS_SECURE_BOOT_UNKNOWN, (vibeos_auth_t)r) != verified) {
            return -1;
        }
    }
    return 0;
}

/* ---- which system starts (uefi_slot.c) ---------------------------------------- */

/* EFI/GIANO/BOOTCTL as a firmware gives it: a position, and writes that a bad one
 * refuses or, worse, accepts and forgets. */
static struct {
    uint8_t bytes[2 * VIBEOS_BOOTCTL_SIZE];
    uint64_t at;
    int refuse_write, forget_write, refuse_read;
    uint32_t writes, flushes;
} g_ctl;

static EFI_STATUS EFIAPI ctl_seek(mock_file_protocol_t *This, uint64_t at) {
    (void)This;
    g_ctl.at = at;
    return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI ctl_read(mock_file_protocol_t *This, size_t *n, void *buf) {
    (void)This;
    if (g_ctl.refuse_read) {
        return EFI_NOT_READY;
    }
    if (g_ctl.at + *n > sizeof(g_ctl.bytes)) {
        *n = 0;
        return EFI_SUCCESS;
    }
    memcpy(buf, g_ctl.bytes + g_ctl.at, *n);
    g_ctl.at += *n;
    return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI ctl_write(mock_file_protocol_t *This, size_t *n, const void *buf) {
    (void)This;
    if (g_ctl.refuse_write || g_ctl.at + *n > sizeof(g_ctl.bytes)) {
        return EFI_NOT_READY;
    }
    if (!g_ctl.forget_write) {
        memcpy(g_ctl.bytes + g_ctl.at, buf, *n);
    }
    g_ctl.writes++;
    return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI ctl_flush(mock_file_protocol_t *This) {
    (void)This;
    g_ctl.flushes++;
    return EFI_SUCCESS;
}

static void ctl_init(mock_uefi_ctx_t *ctx, uint8_t active, int a, uint8_t at, int b, uint8_t bt) {
    vibeos_bootctl_t r = {9u, active, {(uint8_t)a, (uint8_t)b}, {at, bt}};

    init_mock(ctx);
    memset(&g_ctl, 0, sizeof(g_ctl));
    memset(g_ctl.bytes, 0xE7, sizeof(g_ctl.bytes));
    vibeos_bootctl_encode(&r, g_ctl.bytes);
    ctx->kernel_file.SetPosition = ctl_seek;
    ctx->kernel_file.Read = ctl_read;
    ctx->kernel_file.Write = ctl_write;
    ctx->kernel_file.Flush = ctl_flush;
}

static int test_slot_choice(void) {
    static mock_uefi_ctx_t ctx;
    EFI_HANDLE image = (EFI_HANDLE)(uintptr_t)0x1u;
    uefi_slots_t s;
    uint8_t first[VIBEOS_BOOTCTL_SIZE];
    uint32_t spare, i;

#define SLOT_NEED(c) do { if (!(c)) { printf("slot line %d\n", __LINE__); return -1; } } while (0)
    /* No record: a disk with one system, and nothing is touched. */
    ctl_init(&ctx, 0, VIBEOS_SLOT_GOOD, 0, VIBEOS_SLOT_EMPTY, 0);
    ctx.open_file_status = EFI_NOT_READY;
    SLOT_NEED(uefi_slot_first(image, &ctx.system_table, &s) == UEFI_SLOT_NONE && g_ctl.writes == 0u);
    SLOT_NEED(uefi_slot_other(&s, UEFI_SLOT_NONE) == UEFI_SLOT_NONE);

    /* A good one starts and nothing is written. */
    ctl_init(&ctx, 0, VIBEOS_SLOT_GOOD, 0, VIBEOS_SLOT_EMPTY, 0);
    SLOT_NEED(uefi_slot_first(image, &ctx.system_table, &s) == 0 && g_ctl.writes == 0u);
    SLOT_NEED(uefi_slot_other(&s, 0) == UEFI_SLOT_NONE);

    /* One on trial starts three times, each counted on the disk over the older
     * copy and flushed; then the other does. */
    ctl_init(&ctx, 1, VIBEOS_SLOT_GOOD, 0, VIBEOS_SLOT_TRIAL, 3);
    memcpy(first, g_ctl.bytes, sizeof(first));
    for (i = 0; i < 3u; i++) {
        SLOT_NEED(uefi_slot_first(image, &ctx.system_table, &s) == 1 && s.record.tries[1] == 2u - i);
        SLOT_NEED(g_ctl.writes == i + 1u && g_ctl.flushes == i + 1u);
        SLOT_NEED(i != 0u || memcmp(first, g_ctl.bytes, sizeof(first)) == 0);
    }
    SLOT_NEED(uefi_slot_other(&s, 1) == 0);
    SLOT_NEED(uefi_slot_first(image, &ctx.system_table, &s) == 0);
    SLOT_NEED(vibeos_bootctl_pick(g_ctl.bytes, g_ctl.bytes + VIBEOS_BOOTCTL_SIZE, &s.record, &spare) == 0 &&
              s.record.active == 0u && s.record.state[1] == VIBEOS_SLOT_BAD);

    /* A try that cannot be counted is not made while there is a good system. */
    ctl_init(&ctx, 1, VIBEOS_SLOT_GOOD, 0, VIBEOS_SLOT_TRIAL, 3);
    g_ctl.refuse_write = 1;
    SLOT_NEED(uefi_slot_first(image, &ctx.system_table, &s) == 0);
    ctl_init(&ctx, 1, VIBEOS_SLOT_GOOD, 0, VIBEOS_SLOT_TRIAL, 3);
    g_ctl.forget_write = 1;
    SLOT_NEED(uefi_slot_first(image, &ctx.system_table, &s) == 0);
    /* And is made when there is not. */
    ctl_init(&ctx, 0, VIBEOS_SLOT_TRIAL, 3, VIBEOS_SLOT_EMPTY, 0);
    g_ctl.refuse_write = 1;
    SLOT_NEED(uefi_slot_first(image, &ctx.system_table, &s) == 0);

    /* A first install whose tries ran out has nothing else to start. */
    ctl_init(&ctx, 0, VIBEOS_SLOT_TRIAL, 0, VIBEOS_SLOT_EMPTY, 0);
    SLOT_NEED(uefi_slot_first(image, &ctx.system_table, &s) == 0 && g_ctl.writes == 0u);
    ctl_init(&ctx, 0, VIBEOS_SLOT_EMPTY, 0, VIBEOS_SLOT_BAD, 0);
    SLOT_NEED(uefi_slot_first(image, &ctx.system_table, &s) == 1 && g_ctl.writes == 0u);

    /* A record nobody can read: a, then b, and nothing written. */
    ctl_init(&ctx, 1, VIBEOS_SLOT_GOOD, 0, VIBEOS_SLOT_GOOD, 0);
    g_ctl.bytes[10] ^= 1u;
    SLOT_NEED(uefi_slot_first(image, &ctx.system_table, &s) == 0 && uefi_slot_other(&s, 0) == 1);
    ctl_init(&ctx, 1, VIBEOS_SLOT_GOOD, 0, VIBEOS_SLOT_GOOD, 0);
    g_ctl.refuse_read = 1;
    SLOT_NEED(uefi_slot_first(image, &ctx.system_table, &s) == 0 && g_ctl.writes == 0u);
    return 0;
}

static int path_is(int slot, const char *name, const char *want) {
    uint16_t p[UEFI_SLOT_PATH_MAX];
    uint32_t i;

    uefi_slot_path(slot, name, p);
    for (i = 0; want[i] && p[i] == (uint16_t)want[i]; i++) {
    }
    return want[i] == 0 && p[i] == 0u;
}

static int test_slot_paths(void) {
    SLOT_NEED(path_is(UEFI_SLOT_NONE, "INIT.ELF", "\\EFI\\BOOT\\INIT.ELF"));
    SLOT_NEED(path_is(0, "GIANOKR.ELF", "\\EFI\\GIANO\\A\\GIANOKR.ELF"));
    SLOT_NEED(path_is(1, "GIANO.SIG", "\\EFI\\GIANO\\B\\GIANO.SIG"));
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
    RUN_TEST(test_firmware_status_values);
    RUN_TEST(test_secure_boot_variable);
    RUN_TEST(test_sha512_and_ed25519_vectors);
    RUN_TEST(test_boot_auth);
    RUN_TEST(test_boot_auth_policy);
    RUN_TEST(test_slot_choice);
    RUN_TEST(test_slot_paths);
#undef RUN_TEST

    if (failures != 0) {
        printf("bootloader-test-failures=%d\n", failures);
        return 1;
    }

    printf("bootloader-tests=pass\n");
    return 0;
}
