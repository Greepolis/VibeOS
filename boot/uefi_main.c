/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "vibeos/boot.h"
#include "vibeos/bootloader.h"
#include "uefi_boot.h"
#include "uefi_protocol.h"
#include "uefi_serial.h"
#include "uefi_memory.h"
#include "uefi_firmware.h"
#include "uefi_pe_loader.h"
#include "uefi_file_io.h"
#include "uefi_boot_info.h"
#include "uefi_boot_handoff.h"
#include "uefi_auth.h"
#include "uefi_slot.h"
#include "boot_mem.h"
#include "boot_key.h"   /* generated: the public half of the build's key */

#ifdef _WIN32
/* One address to relocate. An image with none gets no relocation directory from
 * lld, and firmware may then load it only at the address it was linked for: the
 * clang Debug loader lost the last one it had when this file was taken apart. */
__attribute__((used)) static const void *const volatile g_somewhere = (const void *)&g_somewhere;
#endif

#define BOOT_INFO_MAX_REGIONS 192  /* the firmware map (which can be long) plus the framebuffer MMIO range */
#define MEMORY_MAP_MAX_ATTEMPTS 3u
#define EFI_VIBEOS_ERR_PHASE2 0x101ull
#define EFI_VIBEOS_ERR_KERNEL_FILE 0x102ull
#define EFI_VIBEOS_ERR_KERNEL_PARSE 0x103ull
#define EFI_VIBEOS_ERR_KERNEL_SEGMENTS 0x104ull
#define EFI_VIBEOS_ERR_BOOTINFO_ALLOC 0x105ull
#define EFI_VIBEOS_ERR_HANDOFF 0x106ull
#define EFI_VIBEOS_ERR_ENTRYPOINT 0x107ull

static const uint16_t VIBEOS_KERNEL_PATH_RELATIVE_BOOT[] = {
    'E', 'F', 'I', '\\', 'B', 'O', 'O', 'T', '\\', 'G', 'I', 'A', 'N', 'O', 'K', 'R', '.', 'E', 'L', 'F', 0
};
static const uint16_t VIBEOS_KERNEL_PATH_FALLBACK[] = {
    '\\', 'G', 'I', 'A', 'N', 'O', 'K', 'R', '.', 'E', 'L', 'F', 0
};
static const uint16_t VIBEOS_KERNEL_PATH_RELATIVE_ROOT[] = {
    'G', 'I', 'A', 'N', 'O', 'K', 'R', '.', 'E', 'L', 'F', 0
};

static void uefi_log_u64(uint64_t value) {
    int shift;
    for (shift = 60; shift >= 0; shift -= 4) {
        uint64_t nibble = (value >> (uint32_t)shift) & 0xf;
        uefi_serial_putc((int)(nibble < 10 ? ('0' + nibble) : ('a' + nibble - 10)));
    }
}

static int uefi_load_kernel_image(EFI_HANDLE image_handle, EFI_SYSTEM_TABLE *st, int slot, void **out_image, uint64_t *out_size) {
    uint16_t own[UEFI_SLOT_PATH_MAX];
    const uint16_t *paths[4] = {
        own,
        VIBEOS_KERNEL_PATH_RELATIVE_BOOT,
        VIBEOS_KERNEL_PATH_FALLBACK,
        VIBEOS_KERNEL_PATH_RELATIVE_ROOT
    };
    /* A slot's kernel is the slot's: another found elsewhere on the volume
     * would run with this slot's root. */
    uint32_t count = slot >= 0 ? 1u : 4u;
    uint32_t i;
    if (!out_image || !out_size) {
        return -1;
    }
    uefi_slot_path(slot, VIBEOS_BOOT_NAME_KERNEL, own);
    *out_image = 0;
    *out_size = 0;
    for (i = 0; i < count; i++) {
        if (uefi_file_read_all(image_handle, st, paths[i], out_image, out_size) == 0) {
            uefi_serial_puts("[BOOT] Kernel image loaded from EFI filesystem\n");
            return 0;
        }
        if (i + 1u < count) {
            uefi_serial_puts("[WARN] Kernel path open failed, trying next candidate\n");
        }
    }
    return -1;
}

/* Whether this buffer may be used, and one line saying what was decided. */
static int uefi_authenticate(vibeos_secure_boot_t secure_boot, const void *sig, uint64_t sig_size,
                             const char *name, const void *data, uint64_t size) {
    vibeos_auth_t result = vibeos_boot_auth_check(sig, sig_size, vibeos_boot_key, name, data, size);
    int allowed = vibeos_boot_auth_allows(secure_boot, result);

    uefi_serial_puts(allowed ? "[BOOT] AUTH file=" : "[ERROR] AUTH file=");
    uefi_serial_puts(name);
    uefi_serial_puts(" result=");
    uefi_serial_puts(vibeos_boot_auth_name(result));
    uefi_serial_puts(result == VIBEOS_AUTH_OK ? " action=use\n"
                     : allowed                ? " action=use_unverified\n"
                                              : " action=refuse\n");
    return allowed;
}

/* What one system gives the loader, read and checked before any of it is put
 * where it runs - so that another can be taken instead. */
typedef struct {
    void *kernel;
    uint64_t kernel_size;
    void *init;
    uint64_t init_size;
    uefi_kernel_load_plan_t plan;
} uefi_system_t;

static void uefi_free_system(EFI_SYSTEM_TABLE *st, uefi_system_t *sys) {
    uefi_file_free_buffer(st, sys->kernel, sys->kernel_size);
    uefi_file_free_buffer(st, sys->init, sys->init_size);
    sys->kernel = 0;
    sys->init = 0;
}

static EFI_STATUS uefi_read_system(EFI_HANDLE image, EFI_SYSTEM_TABLE *st, vibeos_secure_boot_t secure_boot,
                                   int slot, const void *sig, uint64_t sig_size, uefi_system_t *sys) {
    uint16_t path[UEFI_SLOT_PATH_MAX];

    if (uefi_load_kernel_image(image, st, slot, &sys->kernel, &sys->kernel_size) != 0) {
        uefi_serial_puts("[ERROR] Kernel image could not be loaded from EFI filesystem\n");
        return EFI_VIBEOS_ERR_KERNEL_FILE;
    }
    uefi_serial_puts("[BOOT] BL_FS_OK\n");
    uefi_serial_puts("[BOOT] Kernel image size (bytes): 0x");
    uefi_log_u64(sys->kernel_size);
    uefi_serial_puts("\n");

    /* Before the first field of it is read: an ELF header is input too. */
    if (!uefi_authenticate(secure_boot, sig, sig_size, VIBEOS_BOOT_NAME_KERNEL, sys->kernel, sys->kernel_size)) {
        uefi_serial_puts("[ERROR] Kernel refused: not signed for this loader\n");
        return EFI_SECURITY_VIOLATION;
    }
    if (uefi_kernel_plan_load((const uint8_t *)sys->kernel, sys->kernel_size, &sys->plan) != 0) {
        uefi_serial_puts("[ERROR] Kernel image parsing failed\n");
        return EFI_VIBEOS_ERR_KERNEL_PARSE;
    }
    uefi_serial_puts("[BOOT] BL_PLAN_OK\n");

    /* The init program, handed to the kernel as the initrd module, so user
     * programs are filesystem artifacts instead of blobs compiled into it. Its
     * pages are loader data, which survives ExitBootServices. */
    uefi_slot_path(slot, VIBEOS_BOOT_NAME_INIT, path);
    if (uefi_file_read_all(image, st, path, &sys->init, &sys->init_size) != 0) {
        sys->init = 0;
        sys->init_size = 0;
        if (slot >= 0) {
            uefi_serial_puts("[ERROR] INIT.ELF not found in this slot\n");
            return EFI_VIBEOS_ERR_KERNEL_FILE;
        }
        uefi_serial_puts("[WARN] INIT.ELF not found; kernel will use its built-in program\n");
        return EFI_SUCCESS;
    }
    /* Refused like the kernel, not skipped: a machine that enforces does not
     * start around a file somebody changed. */
    if (!uefi_authenticate(secure_boot, sig, sig_size, VIBEOS_BOOT_NAME_INIT, sys->init, sys->init_size)) {
        uefi_serial_puts("[ERROR] INIT.ELF refused: not signed for this loader\n");
        return EFI_SECURITY_VIOLATION;
    }
    return EFI_SUCCESS;
}

static EFI_STATUS uefi_load_system(EFI_HANDLE image, EFI_SYSTEM_TABLE *st, vibeos_secure_boot_t secure_boot,
                                   int slot, uefi_system_t *sys) {
    uint16_t path[UEFI_SLOT_PATH_MAX];
    void *sig = 0;
    uint64_t sig_size = 0;
    EFI_STATUS status;

    memset(sys, 0, sizeof(*sys));
    /* The signed list of what may be loaded (#168). Its absence is not an
     * error here: what follows from it is decided per file. */
    uefi_slot_path(slot, "GIANO.SIG", path);
    if (uefi_file_read_all(image, st, path, &sig, &sig_size) != 0) {
        uefi_serial_puts("[WARN] GIANO.SIG not found; nothing on this volume can be verified\n");
        sig = 0;
        sig_size = 0;
    }
    status = uefi_read_system(image, st, secure_boot, slot, sig, sig_size, sys);
    uefi_file_free_buffer(st, sig, sig_size);
    if (status != EFI_SUCCESS) {
        uefi_free_system(st, sys);
    }
    return status;
}

/* M-200: a file is read before the kernel's segments are known, and the
 * firmware may have put it where one is to be loaded - the segment's fixed
 * allocation then fails, or the copy reads what it is writing. Move it once,
 * while it is still held, so the new pages cannot be the old ones. */
static int uefi_move_off(EFI_SYSTEM_TABLE *st, const uefi_kernel_load_plan_t *plan, void **buffer, uint64_t size) {
    uint64_t moved = 0, k;

    if (!*buffer || !vibeos_bootloader_image_overlaps(plan->segments, plan->segment_count,
                                                      (uint64_t)(uintptr_t)*buffer, size)) {
        return 0;
    }
    if (st->BootServices->AllocatePages(AllocateAnyPages, EfiLoaderData, (size_t)((size + 4095u) / 4096u), &moved) !=
            EFI_SUCCESS ||
        vibeos_bootloader_image_overlaps(plan->segments, plan->segment_count, moved, size)) {
        return -1;
    }
    for (k = 0; k < size; k++) {
        ((uint8_t *)(uintptr_t)moved)[k] = ((const uint8_t *)*buffer)[k];
    }
    uefi_file_free_buffer(st, *buffer, size);
    *buffer = (void *)(uintptr_t)moved;
    uefi_serial_puts("[BOOT] file buffer moved off the kernel's load address\n");
    return 0;
}

/* Entry point for UEFI bootloader */
EFI_STATUS EFIAPI efi_main(EFI_HANDLE ImageHandle, EFI_SYSTEM_TABLE *SystemTable) {
    /* Static: a failed ExitBootServices takes the map again into this same
     * scratch (M-193), after this frame has handed it over. */
    static vibeos_memory_region_t memory_regions[BOOT_INFO_MAX_REGIONS];
    uint64_t fb_base = 0;
    uint32_t fb_width = 0, fb_height = 0;
    uint64_t memory_count = 0;
    uint64_t acpi_rsdp = 0;
    uint64_t smbios_entry = 0;
    static uefi_system_t sys;
    uefi_slots_t slots;
    int slot;
    vibeos_kernel_t *kernel_struct = NULL;
    vibeos_boot_info_t *boot_info = NULL;
    
    if (!SystemTable || !SystemTable->BootServices) {
        return EFI_INVALID_PARAMETER;
    }
    
    /* Initialize serial for debugging */
    uefi_serial_init(SystemTable);
    uefi_serial_puts("\n");
    uefi_serial_puts("========================================\n");
    uefi_serial_puts("[BOOT] Giano OS UEFI Bootloader M2\n");
    uefi_serial_puts("========================================\n");
    uefi_serial_puts("[BOOT] Entry: efi_main()\n");
    uefi_serial_puts("[BOOT] BL_EFI_OK\n");
    uefi_serial_puts("\n");
    
    /* PHASE 2: Acquire UEFI Memory Map */
    uefi_serial_puts("[BOOT] === PHASE 2: Memory & Firmware ===\n");
    {
        uint32_t attempt;
        int memory_map_ok = -1;
        for (attempt = 0; attempt < MEMORY_MAP_MAX_ATTEMPTS; attempt++) {
            memory_map_ok = uefi_acquire_memory_map(SystemTable, memory_regions, BOOT_INFO_MAX_REGIONS - 1u, &memory_count);
            if (memory_map_ok == 0) {
                break;
            }
            uefi_serial_puts("[WARN] Memory map acquisition failed, retrying\n");
        }
        if (memory_map_ok != 0) {
            uefi_serial_puts("[ERROR] Failed to acquire UEFI memory map\n");
            return EFI_VIBEOS_ERR_PHASE2;
        }
    }
    
    uefi_serial_puts("[BOOT] Memory regions acquired: ");
    {
        char count_str[24];
        int j = 0;
        uint64_t temp = memory_count;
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
    uefi_serial_puts(" regions\n");
    
    /* Discover Firmware Tables */
    if (uefi_discover_firmware_tables(SystemTable, &acpi_rsdp, &smbios_entry) != 0) {
        uefi_serial_puts("[WARN] Firmware table discovery had issues\n");
    }
    
    /* Discover Security Settings (Secure Boot, Measured Boot) */
    vibeos_firmware_tag_t security_tags[4];
    uint32_t security_tag_count = 0;
    vibeos_secure_boot_t secure_boot = uefi_firmware_secure_boot(SystemTable);
    if (uefi_firmware_discover_security_settings(secure_boot, security_tags, 4u, &security_tag_count) != 0) {
        uefi_serial_puts("[WARN] Security settings discovery had issues\n");
    }
    
    uefi_serial_puts("[BOOT] ACPI/SMBIOS: ");
    if (acpi_rsdp != 0 && smbios_entry != 0) {
        uefi_serial_puts("found\n");
    } else {
        uefi_serial_puts("partial/not found\n");
    }
    
    /* PHASE 3: Load and Parse Kernel Image */
    uefi_serial_puts("\n[BOOT] === PHASE 3: Kernel Loading ===\n");

    slot = uefi_slot_first(ImageHandle, SystemTable, &slots);
    {
        EFI_STATUS status = uefi_load_system(ImageHandle, SystemTable, secure_boot, slot, &sys);

        if (status != EFI_SUCCESS && (slot = uefi_slot_other(&slots, slot)) >= 0) {
            uefi_serial_puts(slot == 0 ? "[WARN] SLOT fallback=a\n" : "[WARN] SLOT fallback=b\n");
            status = uefi_load_system(ImageHandle, SystemTable, secure_boot, slot, &sys);
        }
        if (status != EFI_SUCCESS) {
            return status;
        }
    }
    if (uefi_move_off(SystemTable, &sys.plan, &sys.kernel, sys.kernel_size) != 0 ||
        uefi_move_off(SystemTable, &sys.plan, &sys.init, sys.init_size) != 0) {
        uefi_serial_puts("[ERROR] a file's buffer lies where the kernel is to be loaded\n");
        uefi_free_system(SystemTable, &sys);
        return EFI_VIBEOS_ERR_KERNEL_SEGMENTS;
    }
    if (uefi_kernel_load_segments(SystemTable, (const uint8_t *)sys.kernel, sys.kernel_size, &sys.plan) != 0) {
        uefi_serial_puts("[ERROR] Kernel segment loading failed\n");
        uefi_free_system(SystemTable, &sys);
        return EFI_VIBEOS_ERR_KERNEL_SEGMENTS;
    }
    uefi_serial_puts("[BOOT] Kernel segments loaded to memory\n");
    uefi_serial_puts("[BOOT] BL_LOAD_OK\n");
    uefi_file_free_buffer(SystemTable, sys.kernel, sys.kernel_size);
    sys.kernel = 0;

    
    uefi_serial_puts("\n");
    uefi_serial_puts("[BOOT] === PHASE 3 COMPLETE ===\n");
    uefi_serial_puts("[BOOT] Kernel source: filesystem image\n");
    uefi_serial_puts("\n");
    
    /* PHASE 4: Allocate and Build boot_info */
    uefi_serial_puts("[BOOT] === PHASE 4: Boot Info Building ===\n");
    
    /* Discover the Graphics Output Protocol framebuffer before the memory map is
     * handed to boot_info, and record its range as an MMIO region: boot_info
     * validation only accepts a framebuffer that the map accounts for. */
    {
        typedef struct {
            uint32_t Version, HorizontalResolution, VerticalResolution, PixelFormat;
            uint32_t PixelInformation[4];
            uint32_t PixelsPerScanLine;
        } GOP_MODE_INFO;
        typedef struct {
            uint32_t MaxMode, Mode;
            GOP_MODE_INFO *Info;
            uint64_t SizeOfInfo, FrameBufferBase, FrameBufferSize;
        } GOP_MODE;
        typedef struct {
            void *QueryMode, *SetMode, *Blt;
            GOP_MODE *Mode;
        } GOP;
        EFI_GUID gop_guid = {0x9042a9de, 0x23dc, 0x4a38,
                             {0x96, 0xfb, 0x7a, 0xde, 0xd0, 0x80, 0x51, 0x6a}};
        GOP *gop = 0;

        if (SystemTable->BootServices->LocateProtocol(&gop_guid, 0, (void **)&gop) == EFI_SUCCESS &&
            gop && gop->Mode && gop->Mode->Info &&
            gop->Mode->Info->PixelsPerScanLine == gop->Mode->Info->HorizontalResolution &&
            vibeos_bootloader_fb_fits(gop->Mode->FrameBufferBase, gop->Mode->FrameBufferSize,
                                      gop->Mode->Info->HorizontalResolution,
                                      gop->Mode->Info->VerticalResolution) &&
            memory_count < BOOT_INFO_MAX_REGIONS &&
            vibeos_bootloader_fb_region_place(memory_regions, memory_count, gop->Mode->FrameBufferBase,
                                              gop->Mode->FrameBufferSize) >= 0) {
            fb_base = gop->Mode->FrameBufferBase;
            fb_width = gop->Mode->Info->HorizontalResolution;
            fb_height = gop->Mode->Info->VerticalResolution;
            /* A firmware that lists the framebuffer itself already accounts
             * for it; adding it again overlapped and failed the boot
             * (M-197). One that lists something else there gets no
             * framebuffer, above, and boots on the serial console. */
            if (vibeos_bootloader_fb_region_place(memory_regions, memory_count, fb_base,
                                                  gop->Mode->FrameBufferSize) == 1) {
                memory_regions[memory_count].base = fb_base;
                memory_regions[memory_count].length = gop->Mode->FrameBufferSize;
                memory_regions[memory_count].type = VIBEOS_MEMORY_REGION_MMIO;
                memory_regions[memory_count].reserved = 0;
                memory_count++;
            }
            uefi_serial_puts("[BOOT] framebuffer: ");
            uefi_log_u64(fb_width);
            uefi_serial_puts(" x ");
            uefi_log_u64(fb_height);
            uefi_serial_puts("\n");
        } else {
            uefi_serial_puts("[WARN] no usable GOP framebuffer; console stays serial-only\n");
        }
    }

    if (uefi_boot_info_allocate(SystemTable, memory_regions, memory_count,
                                 acpi_rsdp, smbios_entry, &sys.plan,
                                 &kernel_struct, &boot_info) != 0) {
        uefi_serial_puts("[ERROR] Boot info allocation failed\n");
        return EFI_VIBEOS_ERR_BOOTINFO_ALLOC;
    }
    
    if (sys.init) {
        if (vibeos_bootloader_set_initrd(boot_info, (uint64_t)(uintptr_t)sys.init, sys.init_size) == 0) {
            uefi_serial_puts("[BOOT] init program loaded from filesystem (INIT.ELF), size: ");
            uefi_log_u64(sys.init_size);
            uefi_serial_puts("\n");
        } else {
            uefi_serial_puts("[WARN] INIT.ELF rejected by boot_info validation\n");
        }
    }
    if (slot >= 0) {
        boot_info->flags |= slot == 0 ? VIBEOS_BOOT_FLAG_SLOT_A : VIBEOS_BOOT_FLAG_SLOT_B;
    }

    /* Publish the framebuffer discovered before the memory map was handed over.
     * Its MMIO range was added to the map above, so validation accepts it. */
    if (fb_base != 0 &&
        vibeos_bootloader_set_framebuffer(boot_info, fb_base, fb_width, fb_height) != 0) {
        uefi_serial_puts("[WARN] framebuffer rejected by boot_info; console stays serial-only\n");
    }

    /* The map in boot_info was taken in phase 2, before the kernel's segments,
     * boot_info and INIT.ELF were allocated, so it calls all of them free. Take
     * it again now that the loader has allocated everything it will (M-060):
     * nothing between here and ExitBootServices allocates, and a firmware
     * allocation in that window would be boot-services memory, which is the
     * kernel's to reuse anyway. Failing is fatal - handing over a map that calls
     * the kernel free is how the kernel ends up giving away its own IDT. */
    {
        vibeos_memory_region_t fb_region;

        fb_region.base = fb_base;
        fb_region.length = 0;
        fb_region.type = VIBEOS_MEMORY_REGION_MMIO;
        fb_region.reserved = 0;
        if (fb_base != 0) {
            uint64_t i;
            for (i = 0; i < memory_count; i++) {
                if (memory_regions[i].base == fb_base &&
                    memory_regions[i].type == VIBEOS_MEMORY_REGION_MMIO) {
                    fb_region.length = memory_regions[i].length;
                }
            }
        }
        if (uefi_boot_info_refresh_memory_map(SystemTable, boot_info, memory_regions,
                                              BOOT_INFO_MAX_REGIONS, &fb_region) != 0) {
            uefi_serial_puts("[ERROR] Could not refresh the memory map after loading\n");
            return EFI_VIBEOS_ERR_BOOTINFO_ALLOC;
        }
    }

    /* Finalize and validate boot_info */
    if (uefi_boot_info_finalize(kernel_struct, boot_info) != 0) {
        uefi_serial_puts("[WARN] Boot info finalization had issues\n");
    }
    
    /* Apply security settings to boot_info */
    if (vibeos_bootloader_apply_firmware_tags(boot_info, security_tags, security_tag_count) != 0) {
        uefi_serial_puts("[WARN] Failed to apply security tags to boot_info\n");
    }
    
    /* Phase 4 telemetry: Log security settings summary */
    {
        uint32_t measured_boot_enabled = (boot_info->flags & VIBEOS_BOOT_FLAG_MEASURED_BOOT) ? 1u : 0u;
        uefi_serial_puts("[BOOT] Security telemetry: SecureBoot=");
        uefi_serial_puts((boot_info->flags & VIBEOS_BOOT_FLAG_SECURE_BOOT) ? "enabled"
                         : secure_boot == VIBEOS_SECURE_BOOT_UNKNOWN       ? "unknown"
                                                                           : "disabled");
        uefi_serial_puts(", MeasuredBoot=");
        uefi_serial_puts(measured_boot_enabled ? "enabled" : "disabled");
        uefi_serial_puts("\n");
    }
    
    uefi_serial_puts("\n");
    uefi_serial_puts("[BOOT] === PHASE 4 COMPLETE ===\n");
    uefi_serial_puts("[BOOT] Boot structures ready for kernel handoff\n");
    uefi_serial_puts("\n");
    
    /* PHASE 5: Boot Handoff to Kernel */
    if (sys.plan.kernel_entry_point == 0) {
        uefi_serial_puts("[ERROR] Kernel entry point not available\n");
        return EFI_VIBEOS_ERR_ENTRYPOINT;
    }
    
    kernel_entry_fn entry = (kernel_entry_fn)sys.plan.kernel_entry_point;
    uefi_serial_puts("[BOOT] handoff acpi_rsdp: ");
    uefi_log_u64(boot_info->acpi_rsdp);
    uefi_serial_puts("\n");
    uefi_serial_puts("[BOOT] BL_HANDOFF_START\n");
    
    if (uefi_boot_handoff(SystemTable, ImageHandle, kernel_struct, boot_info, entry) != 0) {
        uefi_serial_puts("[ERROR] Boot handoff failed\n");
        return EFI_VIBEOS_ERR_HANDOFF;
    }
    
    /* Should not reach here - kernel should take over */
    uefi_serial_puts("[ERROR] Returned from kernel (should not happen)\n");
    return EFI_SUCCESS;
}
