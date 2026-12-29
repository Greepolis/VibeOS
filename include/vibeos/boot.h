/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef VIBEOS_BOOT_H
#define VIBEOS_BOOT_H

#include <stddef.h>
#include <stdint.h>

#define VIBEOS_BOOTINFO_VERSION 1u
#define VIBEOS_BOOT_FLAG_SECURE_BOOT (1u << 0)
#define VIBEOS_BOOT_FLAG_MEASURED_BOOT (1u << 1)
/* Which of an installed disk's two systems this is (hierarchy F4 step 3); neither
 * on a disk with one. */
#define VIBEOS_BOOT_FLAG_SLOT_A (1u << 2)
#define VIBEOS_BOOT_FLAG_SLOT_B (1u << 3)

typedef enum vibeos_boot_stage {
    VIBEOS_BOOT_STAGE_EARLY = 0,
    VIBEOS_BOOT_STAGE_MEMORY_READY = 1,
    VIBEOS_BOOT_STAGE_SCHED_READY = 2,
    VIBEOS_BOOT_STAGE_CORE_READY = 3
} vibeos_boot_stage_t;

typedef struct vibeos_memory_region {
    uint64_t base;
    uint64_t length;
    uint32_t type;
    uint32_t reserved;
} vibeos_memory_region_t;

enum {
    VIBEOS_MEMORY_REGION_USABLE = 1u,
    VIBEOS_MEMORY_REGION_RESERVED = 2u,
    VIBEOS_MEMORY_REGION_ACPI_RECLAIMABLE = 3u,
    VIBEOS_MEMORY_REGION_ACPI_NVS = 4u,
    VIBEOS_MEMORY_REGION_MMIO = 5u,
    /* What the firmware's boot services lived in: RAM like any other once they
     * have ended, and not before the last processor has left the page tables
     * and the wait loop it finds there (M-198). Never picked for the first
     * pool, and given to the frame layer by hw_firmware_memory_give. */
    VIBEOS_MEMORY_REGION_BOOT_SERVICES = 6u
};

typedef struct vibeos_boot_info {
    uint32_t version;
    uint32_t flags;
    uint64_t memory_map_entries;
    const vibeos_memory_region_t *memory_map;
    uint64_t acpi_rsdp;
    uint64_t smbios_entry;
    uint64_t initrd_base;
    uint64_t initrd_size;
    uint64_t framebuffer_base;
    uint32_t framebuffer_width;
    uint32_t framebuffer_height;
} vibeos_boot_info_t;

typedef struct vibeos_boot_state {
    vibeos_boot_stage_t stage;
    size_t last_error_code;
} vibeos_boot_state_t;

#endif
