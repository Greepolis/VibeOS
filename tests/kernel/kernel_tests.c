/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <stdio.h>
#include <string.h>

#include "vibeos/kernel.h"
#include "vibeos/klog.h"
#include "vibeos/bootloader.h"
#include "vibeos/driver_host.h"
#include "vibeos/drivers.h"
#include "vibeos/fs.h"
#include "vibeos/compat.h"
#include "vibeos/services.h"
#include "vibeos/userland.h"
#include "vibeos/security_model.h"
#include "vibeos/service_ipc.h"
#include "vibeos/policy.h"
#include "vibeos/timer.h"
#include "vibeos/net.h"
#include "vibeos/inet.h"
#include "vibeos/elf.h"
#include "vibeos/fat_chain.h"
#include "vibeos/blockdev.h"
#include "vibeos/partition.h"
#include "vibeos/procfs.h"
#include "vibeos/acl.h"
#include "vibeos/ext2.h"
#include "vibeos/mbz.h"
#include "vibeos/ceildiv.h"
#include "vibeos/abi.h"
#include "vibeos/abi_linux.h"
#include "vibeos/iso9660.h"
#include "vibeos/exfat.h"
#include "vibeos/ntfs.h"
#include "vibeos/journal.h"
#include "vibeos/storage.h"
#include "vibeos/mounttab.h"
#include "vibeos/tls.h"
#include "vibeos/net_policy.h"
#include "vibeos/trap.h"
#include "vibeos/user_api.h"
#include "vibeos/waitset.h"
#include "vibeos/ipc_transfer.h"

typedef struct handle_hook_stats {
    uint32_t alloc_events;
    uint32_t close_events;
    uint32_t revoke_events;
} handle_hook_stats_t;

static void handle_lifecycle_hook(vibeos_handle_lifecycle_event_t event, const vibeos_handle_entry_t *entry, void *ctx) {
    handle_hook_stats_t *stats = (handle_hook_stats_t *)ctx;
    (void)entry;
    if (!stats) {
        return;
    }
    if (event == VIBEOS_HANDLE_EVENT_ALLOC) {
        stats->alloc_events++;
    } else if (event == VIBEOS_HANDLE_EVENT_CLOSE) {
        stats->close_events++;
    } else if (event == VIBEOS_HANDLE_EVENT_REVOKE) {
        stats->revoke_events++;
    }
}

static int test_pmm(void) {
    vibeos_pmm_t pmm;
    vibeos_memory_region_t regions[3];
    vibeos_boot_info_t boot_info;
    uintptr_t picked_base = 0;
    size_t picked_size = 0;
    void *a;
    void *b;
    void *block;

    /* #135: a bigger region above the limit is not picked, and one that
     * crosses it is cut there. */
    regions[0].base = 0x100000;
    regions[0].length = 0x9000;
    regions[0].type = VIBEOS_MEMORY_REGION_USABLE;
    regions[0].reserved = 0;
    regions[1].base = 0x100000000ull;
    regions[1].length = 0x40000000ull;
    regions[1].type = VIBEOS_MEMORY_REGION_USABLE;
    regions[1].reserved = 0;
    regions[2].base = 0xFFFF0000ull;
    regions[2].length = 0x20000ull;
    regions[2].type = VIBEOS_MEMORY_REGION_USABLE;
    regions[2].reserved = 0;
    if (vibeos_bootloader_build_boot_info(&boot_info, regions, 3) != 0 ||
        vibeos_pmm_pick_usable_region(&boot_info, 4096, 0x100000000ull, &picked_base, &picked_size) != 0 ||
        picked_base != 0xFFFF0000ull || picked_size != 0x10000u) {
        return -2;
    }
    /* v7 review: an initrd at the start of that region leaves a suffix, and
     * the suffix was measured from the region's own end, past the limit. */
    boot_info.initrd_base = 0xFFFF0000ull;
    boot_info.initrd_size = 0x1000u;
    if (vibeos_pmm_pick_usable_region(&boot_info, 4096, 0x100000000ull, &picked_base, &picked_size) != 0 ||
        picked_base != 0xFFFF1000ull || picked_size != 0xF000u) {
        return -3;
    }
    boot_info.initrd_base = 0;
    boot_info.initrd_size = 0;
    if (vibeos_pmm_init(&pmm, 0x100000, 8192, 4096) != 0) {
        return -1;
    }
    if (vibeos_pmm_allocated_pages(&pmm) != 0) {
        return -1;
    }
    a = vibeos_pmm_alloc_page(&pmm);
    b = vibeos_pmm_alloc_page(&pmm);
    if (!a || !b || a == b) {
        return -1;
    }
    if (vibeos_pmm_allocated_pages(&pmm) != 2) {
        return -1;
    }
    if (vibeos_pmm_alloc_page(&pmm) != 0) {
        return -1;
    }
    regions[0].base = 0x100000;
    regions[0].length = 0x9000;
    regions[0].type = VIBEOS_MEMORY_REGION_USABLE;
    regions[0].reserved = 0;
    regions[1].base = 0x200000;
    regions[1].length = 0x3000;
    regions[1].type = VIBEOS_MEMORY_REGION_RESERVED;
    regions[1].reserved = 0;
    regions[2].base = 0x300000;
    regions[2].length = 0x6000;
    regions[2].type = VIBEOS_MEMORY_REGION_USABLE;
    regions[2].reserved = 0;
    if (vibeos_bootloader_build_boot_info(&boot_info, regions, 3) != 0) {
        return -1;
    }
    if (vibeos_bootloader_set_initrd(&boot_info, 0x100000, 0x4000) != 0) {
        return -1;
    }
    if (vibeos_pmm_pick_usable_region(&boot_info, 0x1000, 0, &picked_base, &picked_size) != 0) {
        return -1;
    }
    if (picked_base != 0x300000 || picked_size != 0x6000) {
        return -1;
    }
    if (vibeos_pmm_init_from_boot_info(&pmm, &boot_info, 0x1000, 0) != 0) {
        return -1;
    }
    if (pmm.base != 0x300000 || pmm.size_bytes != 0x6000) {
        return -1;
    }
    block = vibeos_pmm_alloc_pages(&pmm, 2);
    if (block == 0 || (uintptr_t)block != 0x300000) {
        return -1;
    }
    if (vibeos_pmm_allocated_pages(&pmm) != 2 || vibeos_pmm_remaining(&pmm) != 0x4000) {
        return -1;
    }
    if (vibeos_pmm_alloc_pages(&pmm, 5) != 0) {
        return -1;
    }
    return 0;
}

static int test_scheduler(void) {
    vibeos_scheduler_t sched;
    vibeos_thread_t t1 = { .id = 1, .cpu_hint = 0, .klass = VIBEOS_THREAD_NORMAL, .timeslice_ticks = 0 };
    vibeos_thread_t t2 = { .id = 2, .cpu_hint = 0, .klass = VIBEOS_THREAD_INTERACTIVE, .timeslice_ticks = 2 };
    vibeos_thread_t *out;
    uint64_t wait_begin = 0;
    uint64_t wait_end = 0;
    uint64_t requeues = 0;
    uint64_t requeue_failures = 0;
    uint32_t loads[4];
    uint32_t load_entries = 0;
    vibeos_sched_thread_runtime_state_t runtime_state = VIBEOS_SCHED_THREAD_ABSENT;
    uint32_t runtime_cpu = 0;
    if (vibeos_sched_init(&sched, 1) != 0) {
        return -1;
    }
    if (vibeos_sched_enqueue(&sched, &t1) != 0 || vibeos_sched_enqueue(&sched, &t2) != 0) {
        return -1;
    }
    if (t1.timeslice_ticks != 4) {
        return -1;
    }
    if (vibeos_sched_runqueue_depth(&sched, 0) != 2 || vibeos_sched_runnable_threads(&sched) != 2) {
        return -1;
    }
    if (vibeos_sched_load_snapshot(&sched, loads, 4, &load_entries) != 0 || load_entries != 1 || loads[0] != 2) {
        return -1;
    }
    out = vibeos_sched_next(&sched, 0);
    if (!out || out->id != 1) {
        return -1;
    }
    out = vibeos_sched_next(&sched, 0);
    if (!out || out->id != 2) {
        return -1;
    }
    if (vibeos_sched_runqueue_depth(&sched, 0) != 0 || vibeos_sched_runnable_threads(&sched) != 0) {
        return -1;
    }
    out = &t2;
    out->timeslice_ticks = 1;
    if (vibeos_sched_tick(&sched, out, 0) != 1) {
        return -1;
    }
    if (vibeos_sched_preemptions(&sched, 0) != 1) {
        return -1;
    }
    if (vibeos_sched_wait_begin(&sched, 2, 0) != 0) {
        return -1;
    }
    if (vibeos_sched_blocked_threads(&sched) != 1 || vibeos_sched_runqueue_depth(&sched, 0) != 0) {
        return -1;
    }
    if (vibeos_sched_wait_end(&sched, 2, 0, &runtime_cpu) != 0 || runtime_cpu != 0) {
        return -1;
    }
    if (vibeos_sched_thread_runtime_get(&sched, 2, &runtime_state, &runtime_cpu, &wait_begin, &wait_end, 0) != 0) {
        return -1;
    }
    if (runtime_state != VIBEOS_SCHED_THREAD_RUNNABLE || runtime_cpu != 0 || wait_begin != 1 || wait_end != 1) {
        return -1;
    }
    if (vibeos_sched_wait_transition_summary(&sched, &wait_begin, &wait_end, &requeues, &requeue_failures) != 0) {
        return -1;
    }
    if (wait_begin != 1 || wait_end != 1 || requeues != 1 || requeue_failures != 0) {
        return -1;
    }
    return 0;
}

static int test_scheduler_balanced(void) {
    vibeos_scheduler_t sched;
    vibeos_thread_t t1 = { .id = 11, .cpu_hint = 0, .klass = VIBEOS_THREAD_NORMAL, .timeslice_ticks = 3 };
    vibeos_thread_t t2 = { .id = 12, .cpu_hint = 0, .klass = VIBEOS_THREAD_NORMAL, .timeslice_ticks = 3 };
    vibeos_thread_t t3 = { .id = 13, .cpu_hint = 0, .klass = VIBEOS_THREAD_NORMAL, .timeslice_ticks = 3 };
    uint32_t cpu = 0;
    uint32_t aged = 0;
    if (vibeos_sched_init(&sched, 2) != 0) {
        return -1;
    }
    if (vibeos_sched_enqueue_balanced(&sched, &t1, &cpu) != 0 || cpu != 0) {
        return -1;
    }
    if (vibeos_sched_enqueue_balanced(&sched, &t2, &cpu) != 0 || cpu != 1) {
        return -1;
    }
    if (vibeos_sched_enqueue_balanced(&sched, &t3, &cpu) != 0 || cpu != 0) {
        return -1;
    }
    if (vibeos_sched_runqueue_depth(&sched, 0) != 2 || vibeos_sched_runqueue_depth(&sched, 1) != 1) {
        return -1;
    }
    if (vibeos_sched_least_loaded_cpu(&sched, &cpu) != 0 || cpu != 1) {
        return -1;
    }
    if (vibeos_sched_cpu_count(&sched, &cpu) != 0 || cpu != 2) {
        return -1;
    }
    if (vibeos_sched_age_cpu(&sched, 1, 2, 6, &aged) != 0 || aged != 1) {
        return -1;
    }
    if (t2.timeslice_ticks != 5) {
        return -1;
    }
    if (vibeos_sched_age_all(&sched, 4, 6, &aged) != 0 || aged != 3) {
        return -1;
    }
    if (t1.timeslice_ticks != 6 || t2.timeslice_ticks != 6 || t3.timeslice_ticks != 6) {
        return -1;
    }
    return 0;
}

static int test_scheduler_wait_runtime(void) {
    vibeos_scheduler_t sched;
    vibeos_thread_t t1 = { .id = 21, .cpu_hint = 0, .klass = VIBEOS_THREAD_NORMAL, .timeslice_ticks = 3 };
    vibeos_thread_t t2 = { .id = 22, .cpu_hint = 0, .klass = VIBEOS_THREAD_NORMAL, .timeslice_ticks = 3 };
    vibeos_sched_thread_runtime_state_t state = VIBEOS_SCHED_THREAD_ABSENT;
    uint32_t cpu = 0;
    uint64_t wait_begin = 0;
    uint64_t wait_end = 0;
    uint64_t migrations = 0;
    uint64_t total_wait_begin = 0;
    uint64_t total_wait_end = 0;
    uint64_t total_requeues = 0;
    uint64_t total_requeue_failures = 0;
    if (vibeos_sched_init(&sched, 2) != 0) {
        return -1;
    }
    if (vibeos_sched_enqueue(&sched, &t1) != 0 || vibeos_sched_enqueue(&sched, &t2) != 0) {
        return -1;
    }
    if (vibeos_sched_tracked_threads(&sched) != 2 || vibeos_sched_blocked_threads(&sched) != 0) {
        return -1;
    }
    if (vibeos_sched_wait_begin(&sched, t1.id, &cpu) != 0 || cpu != 0) {
        return -1;
    }
    if (vibeos_sched_blocked_threads(&sched) != 1 || vibeos_sched_runqueue_depth(&sched, 0) != 1) {
        return -1;
    }
    if (vibeos_sched_wait_end(&sched, t1.id, 1, &cpu) != 0 || cpu != 1) {
        return -1;
    }
    if (vibeos_sched_runqueue_depth(&sched, 0) != 1 || vibeos_sched_runqueue_depth(&sched, 1) != 1) {
        return -1;
    }
    if (vibeos_sched_thread_runtime_get(&sched, t1.id, &state, &cpu, &wait_begin, &wait_end, &migrations) != 0) {
        return -1;
    }
    if (state != VIBEOS_SCHED_THREAD_RUNNABLE || cpu != 1 || wait_begin != 1 || wait_end != 1 || migrations != 1) {
        return -1;
    }
    if (vibeos_sched_wait_transition_summary(&sched, &total_wait_begin, &total_wait_end, &total_requeues, &total_requeue_failures) != 0) {
        return -1;
    }
    if (total_wait_begin != 1 || total_wait_end != 1 || total_requeues != 1 || total_requeue_failures != 0) {
        return -1;
    }
    if (vibeos_sched_untrack_thread(&sched, t2.id) != 0 || vibeos_sched_tracked_threads(&sched) != 1) {
        return -1;
    }
    if (vibeos_sched_untrack_thread(&sched, t1.id) != 0 || vibeos_sched_tracked_threads(&sched) != 0) {
        return -1;
    }
    if (vibeos_sched_runnable_threads(&sched) != 0) {
        return -1;
    }
    return 0;
}

static int test_scheduler_qos_affinity(void) {
    vibeos_scheduler_t sched;
    vibeos_thread_t t1 = { .id = 31, .cpu_hint = 0, .klass = VIBEOS_THREAD_NORMAL, .timeslice_ticks = 3 };
    vibeos_thread_t t2 = { .id = 32, .cpu_hint = 1, .klass = VIBEOS_THREAD_NORMAL, .timeslice_ticks = 3 };
    vibeos_thread_t t3 = { .id = 33, .cpu_hint = 2, .klass = VIBEOS_THREAD_NORMAL, .timeslice_ticks = 3 };
    vibeos_thread_t t4 = { .id = 34, .cpu_hint = 2, .klass = VIBEOS_THREAD_NORMAL, .timeslice_ticks = 3 };
    vibeos_thread_t t5 = { .id = 35, .cpu_hint = 2, .klass = VIBEOS_THREAD_NORMAL, .timeslice_ticks = 3 };
    uint64_t affinity_mask = 0;
    uint32_t moved = 0;
    uint32_t boosted = 0;
    int32_t nice_level = 0;
    uint64_t rebalance_passes = 0;
    uint64_t rebalance_moves = 0;
    uint64_t affinity_misses = 0;
    uint64_t priority_boosts = 0;
    uint32_t wake_cpu = 0;
    if (vibeos_sched_init(&sched, 3) != 0) {
        return -1;
    }
    if (vibeos_sched_enqueue(&sched, &t1) != 0 || vibeos_sched_enqueue(&sched, &t2) != 0 || vibeos_sched_enqueue(&sched, &t3) != 0) {
        return -1;
    }
    if (vibeos_sched_set_thread_affinity(&sched, t1.id, (1ull << 2)) != 0) {
        return -1;
    }
    if (vibeos_sched_get_thread_affinity(&sched, t1.id, &affinity_mask) != 0 || affinity_mask != (1ull << 2)) {
        return -1;
    }
    if (vibeos_sched_wait_begin(&sched, t1.id, 0) != 0) {
        return -1;
    }
    if (vibeos_sched_wait_end(&sched, t1.id, 0, &wake_cpu) != 0 || wake_cpu != 2) {
        return -1;
    }
    if (vibeos_sched_set_thread_nice(&sched, t2.id, -10) != 0) {
        return -1;
    }
    if (vibeos_sched_get_thread_nice(&sched, t2.id, &nice_level) != 0 || nice_level != -10) {
        return -1;
    }
    if (vibeos_sched_enqueue(&sched, &t4) != 0 || vibeos_sched_enqueue(&sched, &t5) != 0) {
        return -1;
    }
    if (vibeos_sched_starvation_tick(&sched, 2) != 0 || vibeos_sched_starvation_tick(&sched, 2) != 0) {
        return -1;
    }
    if (vibeos_sched_boost_starving(&sched, 2, 2, 8, &boosted) != 0 || boosted == 0) {
        return -1;
    }
    if (vibeos_sched_rebalance(&sched, 4, &moved) != 0 || moved == 0) {
        return -1;
    }
    if (vibeos_sched_qos_summary(&sched, &rebalance_passes, &rebalance_moves, &affinity_misses, &priority_boosts) != 0) {
        return -1;
    }
    if (rebalance_passes == 0 || rebalance_moves == 0 || affinity_misses == 0 || priority_boosts == 0) {
        return -1;
    }
    return 0;
}

static int test_ipc(void) {
    vibeos_event_t event;
    vibeos_channel_t ch;
    vibeos_message_t send = { .code = 7, .payload = 0xAA55u };
    vibeos_message_t recv;
    uint32_t out_handle = 0;
    uint32_t out_rights = 0;

    vibeos_event_init(&event);
    if (vibeos_event_is_signaled(&event)) {
        return -1;
    }
    vibeos_event_signal(&event);
    if (!vibeos_event_is_signaled(&event)) {
        return -1;
    }
    vibeos_channel_init(&ch);
    if (vibeos_channel_send(&ch, send) != 0) {
        return -1;
    }
    if (vibeos_channel_recv(&ch, &recv) != 0) {
        return -1;
    }
    if (recv.code != send.code || recv.payload != send.payload) {
        return -1;
    }
    if (vibeos_channel_send_with_handle(&ch, 9, 0x55AAu, 17, VIBEOS_HANDLE_RIGHT_SIGNAL) != 0) {
        return -1;
    }
    if (vibeos_channel_recv_with_handle(&ch, &recv, &out_handle, &out_rights) != 0) {
        return -1;
    }
    if (recv.code != 9 || recv.payload != 0x55AAu || out_handle != 17 || out_rights != VIBEOS_HANDLE_RIGHT_SIGNAL) {
        return -1;
    }
    return 0;
}

static int test_kernel_log(void) {
    vibeos_log_t log;
    vibeos_log_event_t event;
    uint32_t count = 0;
    uint32_t dropped = 0;
    uint32_t i;

    if (vibeos_log_init(&log) != 0) {
        return -1;
    }
    if (vibeos_log_count(&log, &count) != 0 || count != 0) {
        return -1;
    }
    if (vibeos_log_record(&log, VIBEOS_LOG_INFO, 7, 11, 13, "boot_start") != 0) {
        return -1;
    }
    if (vibeos_log_latest(&log, &event) != 0) {
        return -1;
    }
    if (event.seq != 1 || event.level != VIBEOS_LOG_INFO || event.code != 7 || event.arg0 != 11 || event.arg1 != 13 || strcmp(event.message, "boot_start") != 0) {
        return -1;
    }
    for (i = 0; i < VIBEOS_LOG_CAPACITY + 3u; i++) {
        if (vibeos_log_record(&log, VIBEOS_LOG_WARN, 100u + i, i, 0, "fill") != 0) {
            return -1;
        }
    }
    if (vibeos_log_count(&log, &count) != 0 || count != VIBEOS_LOG_CAPACITY) {
        return -1;
    }
    if (vibeos_log_dropped(&log, &dropped) != 0 || dropped != 4u) {
        return -1;
    }
    if (vibeos_log_get(&log, 0, &event) != 0 || event.seq != 5u || event.code != 103u) {
        return -1;
    }
    if (vibeos_log_latest(&log, &event) != 0 || event.seq != VIBEOS_LOG_CAPACITY + 4u || event.code != 100u + VIBEOS_LOG_CAPACITY + 2u) {
        return -1;
    }
    if (strcmp(vibeos_log_level_name(VIBEOS_LOG_FATAL), "FATAL") != 0) {
        return -1;
    }
    return 0;
}

static int test_kmain(void) {
    vibeos_memory_region_t region;
    vibeos_boot_info_t boot;
    vibeos_kernel_t kernel;
    uint32_t health_flags = 0;
    uint32_t fatal_failure = 1;
    uint32_t log_count = 0;
    vibeos_log_event_t latest;

    memset(&kernel, 0, sizeof(kernel));
    memset(&boot, 0, sizeof(boot));
    region.base = 0x100000;
    region.length = 0x200000;
    region.type = 1;
    region.reserved = 0;

    boot.version = VIBEOS_BOOTINFO_VERSION;
    boot.flags = 0;
    boot.memory_map_entries = 1;
    boot.memory_map = &region;
    boot.acpi_rsdp = 0;
    boot.smbios_entry = 0;
    boot.initrd_base = 0;
    boot.initrd_size = 0;
    boot.framebuffer_base = 0;
    boot.framebuffer_width = 0;
    boot.framebuffer_height = 0;

    /* On the machine the architecture creates the kernel log and has already
     * logged into it by the time kmain runs. Stand in for that, so the test
     * can see kmain keep it instead of starting a log of its own. */
    vibeos_klog_set_lock(0, 0);
    vibeos_klog_set_context(0);
    vibeos_klog_reset();
    vibeos_klog(VIBEOS_LOG_INFO, 0, 0, 0, "logged by the architecture first");

    if (vibeos_kmain(&kernel, &boot) != 0) {
        return -1;
    }
    if (kernel.boot_state.stage != VIBEOS_BOOT_STAGE_CORE_READY) {
        return -1;
    }
    /* The boot event was signalled by vibeos_user_signal_boot_event, which
     * went with the dispatcher it called. Asserting it is signalled now
     * would be asserting the effect of a function that does not exist. */
    /* Read straight off the struct. vibeos_kernel_boot_health was an
     * accessor nothing reachable called - the CLI's status line reads the
     * field directly - so it went with the trap wrapper. */
    health_flags = kernel.boot_health_flags;
    fatal_failure = (uint32_t)kernel.boot_failure_fatal;
    if ((health_flags & VIBEOS_BOOT_HEALTH_BOOT_EVENT_SIGNALLED) == 0 || fatal_failure != 0) {
        return -1;
    }
    if ((health_flags & VIBEOS_BOOT_HEALTH_LOG_READY) == 0) {
        return -1;
    }
    if (vibeos_klog_count(&log_count, 0) != 0 || log_count < 6u) {
        return -1;
    }
    /* kmain logs into the one kernel log and keeps what was there: resetting a
     * log that exists would throw away the boot so far and unregister the
     * serial port. */
    if (vibeos_klog_get(0, &latest) != 0 ||
        strcmp(latest.message, "logged by the architecture first") != 0) {
        printf("FAIL:kmain reset the kernel log the architecture had created\n");
        return -1;
    }
    /* The boot order, asserted here rather than only in a serial log.
     *
     * This used to check that the last thing kmain logged was
     * "core_stage_ready", and that was right when kmain was the last thing to
     * run - the architecture layer had already executed the whole of userland
     * before kmain was ever entered, so BOOT_OK meant "everything finished".
     *
     * That inversion cost a full session of hunting a bootloader bug that did
     * not exist: the boot gate waits for BOOT_OK, so any userland hang was
     * reported against the last bootloader marker anyone had seen. The order is
     * now kernel first, then userland, and this is the cheapest place to keep
     * it that way - a host test, with no machine to boot.
     */
    if (vibeos_klog_get(log_count - 1u, &latest) != 0 ||
        strcmp(latest.message, "userland_finished") != 0) {
        return -1;
    }
    {
        /* core_stage_ready, then userland_starting, then userland_finished -
         * in that order and each exactly once. */
        uint32_t i;
        int core_at = -1, start_at = -1, done_at = -1;

        for (i = 0; i < log_count; i++) {
            vibeos_log_event_t ev;
            if (vibeos_klog_get(i, &ev) != 0) {
                return -1;
            }
            if (strcmp(ev.message, "core_stage_ready") == 0) {
                if (core_at >= 0) { return -1; }
                core_at = (int)i;
            } else if (strcmp(ev.message, "userland_starting") == 0) {
                if (start_at >= 0) { return -1; }
                start_at = (int)i;
            } else if (strcmp(ev.message, "userland_finished") == 0) {
                if (done_at >= 0) { return -1; }
                done_at = (int)i;
            }
        }
        if (core_at < 0 || start_at < 0 || done_at < 0) {
            return -1;
        }
        if (!(core_at < start_at && start_at < done_at)) {
            return -1;
        }
    }
    return 0;
}
/* test_syscalls went with kernel/core/syscall.c.
 * It was 687 lines, 263 of its references were to the dispatcher and 22 to
 * anything else - so it was a test of a switch statement no process could
 * reach, and its greenness was part of why this suite always passed. The
 * live syscall path is the arch layer's Linux table; C4 is where it gets a
 * vocabulary and a test worth having. */

static int test_process_relationships(void) {
    vibeos_process_table_t pt;
    uint32_t p1 = 0;
    uint32_t p2 = 0;
    uint32_t p3 = 0;
    uint32_t count = 0;
    uint64_t proc_transitions = 0;
    uint64_t thread_transitions = 0;
    uint64_t proc_terms = 0;
    uint64_t thread_exits = 0;
    if (vibeos_proc_init(&pt) != 0) {
        return -1;
    }
    if (vibeos_proc_spawn(&pt, 0, &p1) != 0) {
        return -1;
    }
    if (vibeos_proc_spawn(&pt, p1, &p2) != 0) {
        return -1;
    }
    if (vibeos_proc_spawn(&pt, 0, &p3) != 0) {
        return -1;
    }
    if (!vibeos_proc_are_related(&pt, p1, p2)) {
        return -1;
    }
    if (vibeos_proc_are_related(&pt, p2, p3)) {
        return -1;
    }
    if (vibeos_proc_live_count(&pt, &count) != 0 || count != 3) {
        return -1;
    }
    if (vibeos_proc_terminate(&pt, p2) != 0) {
        return -1;
    }
    if (vibeos_proc_live_count(&pt, &count) != 0 || count != 2) {
        return -1;
    }
    if (vibeos_proc_terminated_count(&pt, &count) != 0 || count != 1) {
        return -1;
    }
    if (vibeos_proc_count_in_state(&pt, VIBEOS_PROCESS_STATE_TERMINATED, &count) != 0 || count != 1) {
        return -1;
    }
    if (vibeos_proc_count_in_state(&pt, VIBEOS_PROCESS_STATE_NEW, &count) != 0 || count != 2) {
        return -1;
    }
    if (vibeos_proc_state_summary(&pt, &p1, &p2, &p3, &count) != 0) {
        return -1;
    }
    if (p1 != 2 || p2 != 0 || p3 != 0 || count != 1) {
        return -1;
    }
    if (vibeos_proc_transition_counters(&pt, &proc_transitions, &thread_transitions, &proc_terms, &thread_exits) != 0) {
        return -1;
    }
    if (proc_transitions != 1 || thread_transitions != 0 || proc_terms != 1 || thread_exits != 0) {
        return -1;
    }
    return 0;
}

static int test_services(void) {
    vibeos_init_state_t init_state;
    vibeos_devmgr_state_t devmgr_state;
    vibeos_vfs_state_t vfs_state;
    vibeos_net_state_t net_state;
    vibeos_init_node_t nodes[4];
    uint32_t started = 0;
    uint32_t failed = 0;
    uint32_t restart_allowed = 0;

    if (vibeos_init_start(&init_state) != 0) {
        return -1;
    }
    if (vibeos_devmgr_start(&devmgr_state) != 0) {
        return -1;
    }
    if (vibeos_vfs_start(&vfs_state) != 0) {
        return -1;
    }
    if (vibeos_net_start(&net_state) != 0) {
        return -1;
    }

    if (init_state.state != VIBEOS_SERVICE_RUNNING) {
        return -1;
    }
    if (devmgr_state.state != VIBEOS_SERVICE_RUNNING) {
        return -1;
    }
    if (vfs_state.state != VIBEOS_SERVICE_RUNNING) {
        return -1;
    }
    if (net_state.state != VIBEOS_SERVICE_RUNNING) {
        return -1;
    }
    nodes[0].service_id = 1;
    nodes[0].dependency_mask = 0;
    nodes[0].enabled = 1;
    nodes[0].restart_class = VIBEOS_INIT_SERVICE_CORE;
    nodes[1].service_id = 2;
    nodes[1].dependency_mask = 1u << 0;
    nodes[1].enabled = 1;
    nodes[1].restart_class = VIBEOS_INIT_SERVICE_CORE;
    nodes[2].service_id = 3;
    nodes[2].dependency_mask = 1u << 1;
    nodes[2].enabled = 1;
    nodes[2].restart_class = VIBEOS_INIT_SERVICE_OPTIONAL;
    nodes[3].service_id = 4;
    nodes[3].dependency_mask = 1u << 2;
    nodes[3].enabled = 1;
    nodes[3].restart_class = VIBEOS_INIT_SERVICE_OPTIONAL;
    if (vibeos_init_graph_start(&init_state, nodes, 4, &started, &failed) != 0 || started != 4 || failed != 0) {
        return -1;
    }
    nodes[3].enabled = 0;
    nodes[3].dependency_mask = 1u << 2;
    started = 0;
    failed = 0;
    if (vibeos_init_graph_start(&init_state, nodes, 4, &started, &failed) != 0 ||
        started != 3 || failed != 0) {
        return -1;
    }
    nodes[2].dependency_mask = (1u << 1) | (1u << 9);       /* there is no tenth */
    if (vibeos_init_graph_start(&init_state, nodes, 4, &started, &failed) == 0 || started != 2 || failed != 1) {
        return -1;
    }
    nodes[2].dependency_mask = 1u << 1;
    if (vibeos_init_restart_policy(&init_state, 2, 1) != 0) {
        return -1;
    }
    if (vibeos_init_restart_note(&init_state, VIBEOS_INIT_SERVICE_CORE) != 0) {
        return -1;
    }
    if (vibeos_init_restart_note(&init_state, VIBEOS_INIT_SERVICE_OPTIONAL) != 0) {
        return -1;
    }
    if (vibeos_init_restart_allowed(&init_state, VIBEOS_INIT_SERVICE_OPTIONAL, &restart_allowed) != 0 || restart_allowed != 0) {
        return -1;
    }
    if (vibeos_net_stop(&net_state) != 0 || net_state.state != VIBEOS_SERVICE_STOPPED) {
        return -1;
    }
    if (vibeos_vfs_stop(&vfs_state) != 0 || vfs_state.state != VIBEOS_SERVICE_STOPPED) {
        return -1;
    }
    if (vibeos_devmgr_stop(&devmgr_state) != 0 || devmgr_state.state != VIBEOS_SERVICE_STOPPED) {
        return -1;
    }
    if (vibeos_init_stop(&init_state) != 0 || init_state.state != VIBEOS_SERVICE_STOPPED) {
        return -1;
    }
    return 0;
}

static int test_servicemgr_and_drivers(void) {
    vibeos_servicemgr_state_t mgr;
    vibeos_init_state_t init_state;
    vibeos_devmgr_state_t devmgr_state;
    vibeos_vfs_state_t vfs_state;
    vibeos_net_state_t net_state;
    vibeos_driver_framework_t fw;
    vibeos_driver_state_t state;
    uint32_t running = 0;
    uint32_t can_restart = 0;
    uint32_t count_loaded = 0;
    uint32_t count_faulted = 0;
    if (vibeos_servicemgr_start(&mgr, &init_state, &devmgr_state, &vfs_state, &net_state) != 0) {
        return -1;
    }
    if (init_state.started_services != 4) {
        return -1;
    }
    if (mgr.supervised_count != 4 || mgr.state != VIBEOS_SERVICE_RUNNING) {
        return -1;
    }
    if (vibeos_servicemgr_set_restart_budget(&mgr, 2) != 0) {
        return -1;
    }
    if (vibeos_servicemgr_can_restart(&mgr, &can_restart) != 0 || can_restart != 1) {
        return -1;
    }
    if (vibeos_servicemgr_report_service_failure(&mgr) != 0) {
        return -1;
    }
    if (vibeos_servicemgr_report_service_failure(&mgr) != 0) {
        return -1;
    }
    if (vibeos_servicemgr_can_restart(&mgr, &can_restart) != 0 || can_restart != 0) {
        return -1;
    }
    if (vibeos_servicemgr_report_service_failure(&mgr) == 0) {
        return -1;
    }
    if (vibeos_driver_framework_init(&fw) != 0) {
        return -1;
    }
    if (vibeos_driver_framework_require_abi(&fw, 1) != 0) {
        return -1;
    }
    if (vibeos_driver_register(&fw, 100) != 0 || fw.count != 1) {
        return -1;
    }
    if (vibeos_driver_register_versioned(&fw, 200, 2, 0, 0x10) == 0) {
        return -1;
    }
    if (vibeos_driver_register_versioned(&fw, 101, 1, 2, 0x10) != 0 || fw.count != 2) {
        return -1;
    }
    if (vibeos_driver_register(&fw, 100) == 0) {
        return -1;
    }
    if (vibeos_driver_state(&fw, 100, &state) != 0 || state != VIBEOS_DRIVER_LOADED) {
        return -1;
    }
    if (vibeos_driver_mark_faulted(&fw, 101) != 0) {
        return -1;
    }
    if (vibeos_driver_state(&fw, 101, &state) != 0 || state != VIBEOS_DRIVER_FAULTED) {
        return -1;
    }
    if (vibeos_driver_count_state(&fw, VIBEOS_DRIVER_LOADED, &count_loaded) != 0 || count_loaded != 1) {
        return -1;
    }
    if (vibeos_driver_count_state(&fw, VIBEOS_DRIVER_FAULTED, &count_faulted) != 0 || count_faulted != 1) {
        return -1;
    }
    if (vibeos_servicemgr_health(&mgr, &init_state, &devmgr_state, &vfs_state, &net_state, &running) != 0 || running != 5) {
        return -1;
    }
    if (vibeos_driver_unregister(&fw, 100) != 0 || vibeos_driver_unregister(&fw, 101) != 0 || fw.count != 0) {
        return -1;
    }
    if (vibeos_servicemgr_stop(&mgr, &init_state, &devmgr_state, &vfs_state, &net_state) != 0) {
        return -1;
    }
    if (vibeos_servicemgr_health(&mgr, &init_state, &devmgr_state, &vfs_state, &net_state, &running) != 0 || running != 0) {
        return -1;
    }
    return 0;
}

/* Covers the user-facing API surface together with the bootloader contract:
 * boot_info construction, validation of malformed maps, memory summaries and
 * the region-type queries the kernel relies on at start-up.
 *
 * The test is intentionally end-to-end: it verifies that user-visible API
 * metadata and capability checks remain consistent with boot-time memory-map
 * handling assumptions used during kernel initialization. */
static int test_user_api_and_bootloader(void) {
    vibeos_kernel_t kernel;
    vibeos_user_context_t user_ctx;
    vibeos_user_api_caps_t caps;
    uint32_t api_major = 0;
    uint32_t api_minor = 0;
    uint32_t signal_handle = 0;
    uint32_t p1 = 0;
    uint32_t p2 = 0;
    vibeos_memory_region_t regions[2];
    vibeos_boot_info_t boot_info;
    uint64_t total = 0;
    uint64_t usable = 0;
    uint64_t usable_regions = 0;
    uint32_t has_overlap = 0;

    /* Build a minimal but representative memory map:
     * - one usable RAM region
     * - one MMIO region
     * This allows us to validate usable-only accounting and type filtering. */
    memset(&kernel, 0, sizeof(kernel));
    regions[0].base = 0x200000;
    regions[0].length = 0x100000;
    regions[0].type = 1;
    regions[0].reserved = 0;
    regions[1].base = 0x500000;
    regions[1].length = 0x080000;
    regions[1].type = 2;
    regions[1].reserved = 0;

    if (vibeos_user_context_init(&user_ctx, 10, 1) != 0) {
        return -1;
    }
    if (vibeos_user_api_contract(&api_major, &api_minor) != 0 || api_major != 1 || api_minor == 0) {
        return -1;
    }
    if (vibeos_user_api_capabilities(&caps) != 0) {
        return -1;
    }
    /* All four report 0 now: the functions behind them went with the
     * dispatcher they called in-process. Asserted rather than deleted,
     * because a capability flag that outlives its implementation is a claim
     * nothing backs, and this assertion is what noticed. */
    if (caps.supports_boot_event_signal != 0 || caps.supports_process_security_label != 0 || caps.supports_process_interaction_check != 0 || caps.supports_policy_summary != 0) {
        return -1;
    }
    if (user_ctx.pid != 10 || user_ctx.tid != 1) {
        return -1;
    }
    if (vibeos_bootloader_build_boot_info(&boot_info, regions, 2) != 0) {
        return -1;
    }
    if (boot_info.version != VIBEOS_BOOTINFO_VERSION || boot_info.memory_map_entries != 2) {
        return -1;
    }
    if (vibeos_bootloader_validate_boot_info(&boot_info) != 0) {
        return -1;
    }
    if (vibeos_bootloader_memory_summary(&boot_info, &total, &usable) != 0) {
        return -1;
    }
    if (total != (regions[0].length + regions[1].length) || usable != regions[0].length) {
        return -1;
    }
    if (vibeos_bootloader_count_region_type(&boot_info, 1, &usable_regions) != 0 || usable_regions != 1) {
        return -1;
    }
    if (vibeos_bootloader_has_overlap(&boot_info, &has_overlap) != 0 || has_overlap != 0) {
        return -1;
    }
    if (vibeos_bootloader_max_physical_address(&boot_info, &total) != 0 || total != (regions[1].base + regions[1].length)) {
        return -1;
    }
    if (vibeos_handle_table_init(&kernel.handles) != 0) {
        return -1;
    }
    if (vibeos_handle_alloc(&kernel.handles, VIBEOS_HANDLE_RIGHT_SIGNAL, &signal_handle) != 0) {
        return -1;
    }
    /* The security-label and boot-event calls went with the half of
     * user_api.c that reached the portable kernel by calling
     * vibeos_syscall_dispatch in-process - which is not how a syscall works
     * and not a path any ring-3 program took. What is left here is the
     * bootloader and handle coverage, which is live. */
    if (vibeos_proc_init(&kernel.proc_table) != 0 || vibeos_policy_init(&kernel.policy) != 0) {
        return -1;
    }
    if (vibeos_proc_spawn(&kernel.proc_table, 0, &p1) != 0 || vibeos_proc_spawn(&kernel.proc_table, p1, &p2) != 0) {
        return -1;
    }
    return 0;
}

static int test_native_userland_abi(void) {
    vibeos_process_start_info_t start = {0};
    vibeos_service_manifest_t manifest[2] = {0};
    vibeos_service_runtime_snapshot_t snapshot = {0};

    start.abi_major = VIBEOS_NATIVE_ABI_MAJOR;
    start.abi_minor = VIBEOS_NATIVE_ABI_MINOR;
    start.struct_size = sizeof(start);
    start.argc = 1;
    start.argv_ptr = 0x1000;
    strcpy(start.image_path, "/sbin/init");
    if (vibeos_process_start_info_validate(&start) != 0) {
        return -1;
    }
    start.abi_major++;
    if (vibeos_process_start_info_validate(&start) == 0) {
        return -1;
    }
    start.abi_major = VIBEOS_NATIVE_ABI_MAJOR;
    start.argv_ptr = 0;
    if (vibeos_process_start_info_validate(&start) == 0) {
        return -1;
    }

    manifest[0].abi_major = VIBEOS_NATIVE_ABI_MAJOR;
    manifest[0].struct_size = sizeof(manifest[0]);
    manifest[0].service_id = 1;
    manifest[0].restart_policy = VIBEOS_NATIVE_RESTART_ON_FAILURE;
    strcpy(manifest[0].name, "init");
    strcpy(manifest[0].image_path, "/sbin/init");
    manifest[1] = manifest[0];
    manifest[1].service_id = 2;
    manifest[1].dependency_mask = 1u;
    strcpy(manifest[1].name, "shell");
    strcpy(manifest[1].image_path, "/bin/sh");
    if (vibeos_service_manifest_validate(manifest, 2, 0) != 0 ||
        vibeos_service_manifest_validate(manifest, 2, 1) != 0) {
        return -1;
    }
    manifest[1].dependency_mask = 2u;
    if (vibeos_service_manifest_validate(manifest, 2, 1) == 0) {
        return -1;
    }

    snapshot.abi_major = VIBEOS_NATIVE_ABI_MAJOR;
    snapshot.struct_size = sizeof(snapshot);
    snapshot.service_id = 2;
    snapshot.state = VIBEOS_NATIVE_SERVICE_RUNNING;
    snapshot.last_exit_reason = VIBEOS_PROCESS_EXIT_NORMAL;
    if (vibeos_service_snapshot_validate(&snapshot) != 0) {
        return -1;
    }
    snapshot.state = 99;
    return vibeos_service_snapshot_validate(&snapshot) == 0 ? -1 : 0;
}

static int test_native_service_supervisor(void) {
    vibeos_service_supervisor_t supervisor;
    vibeos_service_manifest_t manifests[3] = {0};
    uint32_t running = 0, failed = 0;
    uint32_t i;
    for (i = 0; i < 3; i++) {
        manifests[i].abi_major = VIBEOS_NATIVE_ABI_MAJOR;
        manifests[i].struct_size = sizeof(manifests[i]);
        manifests[i].service_id = i + 1;
        manifests[i].restart_policy = VIBEOS_NATIVE_RESTART_ON_FAILURE;
        manifests[i].restart_limit = 2;
        strcpy(manifests[i].name, i == 0 ? "init" : (i == 1 ? "logd" : "shell"));
        strcpy(manifests[i].image_path, i == 0 ? "/sbin/init" : "/bin/service");
    }
    manifests[1].dependency_mask = 1u;
    manifests[2].dependency_mask = 3u;
    if (vibeos_service_supervisor_init(&supervisor) != 0 ||
        vibeos_service_supervisor_load(&supervisor, manifests, 3) != 0 ||
        vibeos_service_supervisor_start_ready(&supervisor) != 0 ||
        vibeos_service_supervisor_health(&supervisor, &running, &failed) != 0 ||
        running != 3 || failed != 0) {
        return -1;
    }
    if (vibeos_service_supervisor_bind_pid(&supervisor, 1, 100) != 0 ||
        vibeos_service_supervisor_bind_pid(&supervisor, 2, 100) == 0 ||
        vibeos_service_supervisor_service_for_pid(&supervisor, 100, &i) != 0 || i != 1 ||
        vibeos_service_supervisor_unbind_pid(&supervisor, 100) != 0 ||
        vibeos_service_supervisor_service_for_pid(&supervisor, 100, &i) == 0) {
        return -1;
    }
    if (vibeos_service_supervisor_bind_pid(&supervisor, 2, 200) != 0 ||
        vibeos_service_supervisor_report_exit_pid(&supervisor, 200, 7, VIBEOS_PROCESS_EXIT_FAULT) != 0 ||
        supervisor.runtime[1].state != VIBEOS_NATIVE_SERVICE_STARTING ||
        vibeos_service_supervisor_service_for_pid(&supervisor, 200, &i) == 0) {
        return -1;
    }
    manifests[2].service_id = manifests[1].service_id;
    if (vibeos_service_supervisor_load(&supervisor, manifests, 3) == 0) {
        return -1;
    }
    manifests[2].service_id = 3;
    if (vibeos_service_supervisor_report_exit(&supervisor, 2, 9, VIBEOS_PROCESS_EXIT_FAULT) != 0 ||
        vibeos_service_supervisor_tick(&supervisor, 16) != 0 ||
        supervisor.runtime[1].state != VIBEOS_NATIVE_SERVICE_RUNNING ||
        supervisor.runtime[1].restart_count != 2) {
        return -1;
    }
    if (vibeos_service_supervisor_report_exit(&supervisor, 2, 9, VIBEOS_PROCESS_EXIT_NORMAL) != 0 ||
        vibeos_service_supervisor_tick(&supervisor, 1) != 0 ||
        supervisor.runtime[1].state != VIBEOS_NATIVE_SERVICE_STOPPED) {
        return -1;
    }
    if (vibeos_service_supervisor_health(&supervisor, &running, &failed) != 0 || failed != 0) {
        return -1;
    }
    if (vibeos_service_supervisor_report_exit(&supervisor, 2, 11, VIBEOS_PROCESS_EXIT_FAULT) != 0 ||
        vibeos_service_supervisor_tick(&supervisor, 16) != 0 ||
        vibeos_service_supervisor_report_exit(&supervisor, 2, 12, VIBEOS_PROCESS_EXIT_FAULT) != 0 ||
        supervisor.runtime[1].state != VIBEOS_NATIVE_SERVICE_FAILED) {
        return -1;
    }
    manifests[1].service_id = 2;
    manifests[1].dependency_mask = 4u;
    manifests[2].dependency_mask = 2u;
    {
        int load_result = vibeos_service_supervisor_load(&supervisor, manifests, 3);
        int start_result = vibeos_service_supervisor_start_ready(&supervisor);
        if (load_result != 0 || start_result == 0) {
            return -1;
        }
    }
    return vibeos_service_supervisor_health(&supervisor, &running, &failed) == 0 &&
           running == 1 && failed == 0 ? 0 : -1;
}

static int native_supervisor_spawn(const vibeos_service_manifest_t *manifest, void *context, uint32_t *out_pid) {
    uint32_t *next_pid = (uint32_t *)context;
    if (!manifest || !out_pid || !next_pid || manifest->service_id == 0) {
        return -1;
    }
    *out_pid = (*next_pid)++;
    return 0;
}

static int test_native_service_spawn_hook(void) {
    vibeos_service_supervisor_t supervisor;
    vibeos_service_manifest_t manifest = {0};
    uint32_t next_pid = 401;
    if (vibeos_service_supervisor_init(&supervisor) != 0) {
        return -1;
    }
    manifest.abi_major = VIBEOS_NATIVE_ABI_MAJOR;
    manifest.struct_size = sizeof(manifest);
    manifest.service_id = 1;
    manifest.restart_policy = VIBEOS_NATIVE_RESTART_ON_FAILURE;
    manifest.restart_limit = 1;
    strcpy(manifest.name, "init");
    strcpy(manifest.image_path, "/sbin/init");
    if (vibeos_service_supervisor_load(&supervisor, &manifest, 1) != 0 ||
        vibeos_service_supervisor_set_hooks(&supervisor, native_supervisor_spawn, 0, &next_pid) != 0 ||
        vibeos_service_supervisor_start_ready(&supervisor) != 0 ||
        vibeos_service_supervisor_bind_pid(&supervisor, 1, 400) != 0) {
        return -1;
    }
    /* Initial activation is already running; after a fault, the hook owns the
     * transition and supplies the replacement PID. */
    if (vibeos_service_supervisor_report_exit_pid(&supervisor, 400, 1, VIBEOS_PROCESS_EXIT_FAULT) != 0 ||
        vibeos_service_supervisor_tick(&supervisor, 0) != 0 ||      /* before its time: waiting, not running */
        supervisor.runtime[0].pid != 0 || supervisor.runtime[0].state != VIBEOS_NATIVE_SERVICE_STARTING ||
        vibeos_service_supervisor_tick(&supervisor, 16) != 0 ||
        supervisor.runtime[0].pid != 401 ||
        supervisor.runtime[0].state != VIBEOS_NATIVE_SERVICE_RUNNING) {
        return -1;
    }
    return 0;
}

static int test_process_groups_and_sessions(void) {
    vibeos_process_table_t table;
    uint32_t leader, child, session;
    if (vibeos_proc_init(&table) != 0 ||
        vibeos_proc_spawn(&table, 0, &leader) != 0 ||
        vibeos_proc_spawn(&table, leader, &child) != 0 ||
        vibeos_proc_get_session(&table, child, &session) != 0 || session != leader ||
        vibeos_proc_set_process_group(&table, child, leader) != 0) {
        return -1;
    }
    if (vibeos_proc_set_process_group(&table, child, 9999) == 0 ||
        vibeos_proc_create_session(&table, child, &session) == 0 ||
        vibeos_proc_create_session(&table, leader, &session) != 0 || session != leader) {
        return -1;
    }
    return 0;
}

static int test_process_orphan_adoption(void) {
    vibeos_process_table_t table;
    uint32_t init_pid, parent_pid, child_pid;
    if (vibeos_proc_init(&table) != 0 ||
        vibeos_proc_spawn(&table, 0, &init_pid) != 0 || init_pid != 1 ||
        vibeos_proc_spawn(&table, init_pid, &parent_pid) != 0 ||
        vibeos_proc_spawn(&table, parent_pid, &child_pid) != 0 ||
        vibeos_proc_terminate(&table, parent_pid) != 0) {
        return -1;
    }
    if (table.entries[2].pid != child_pid || table.entries[2].parent_pid != init_pid) {
        return -1;
    }
    if (vibeos_proc_terminate(&table, init_pid) != 0 || table.entries[2].parent_pid != 0) {
        return -1;
    }
    return 0;
}

static int test_bootloader_sanitized_map(void) {
    vibeos_memory_region_t input[6];
    vibeos_memory_region_t scratch[6];
    vibeos_boot_info_t boot_info;
    uint64_t sanitized_count = 0;
    uint64_t count_usable = 0;
    uint32_t has_overlap = 0;

    memset(&boot_info, 0, sizeof(boot_info));
    memset(input, 0, sizeof(input));
    memset(scratch, 0, sizeof(scratch));

    input[0].base = 0x400000;
    input[0].length = 0x1000;
    input[0].type = VIBEOS_MEMORY_REGION_RESERVED;

    input[1].base = 0x100000;
    input[1].length = 0x2000;
    input[1].type = VIBEOS_MEMORY_REGION_USABLE;

    input[2].base = 0x102000;
    input[2].length = 0x1000;
    input[2].type = VIBEOS_MEMORY_REGION_USABLE;

    input[3].base = 0x800000;
    input[3].length = 0x1000;
    input[3].type = 99u;

    input[4].base = 0x500000;
    input[4].length = 0x3000;
    input[4].type = VIBEOS_MEMORY_REGION_MMIO;

    input[5].base = 0x200000;
    input[5].length = 0x1000;
    input[5].type = VIBEOS_MEMORY_REGION_ACPI_RECLAIMABLE;

    if (vibeos_bootloader_build_boot_info_sanitized(&boot_info, input, 6, scratch, 6, &sanitized_count) != 0) {
        return -1;
    }
    if (sanitized_count != 4 || boot_info.memory_map_entries != 4) {
        return -1;
    }
    if (boot_info.memory_map[0].base != 0x100000 || boot_info.memory_map[0].length != 0x3000 || boot_info.memory_map[0].type != VIBEOS_MEMORY_REGION_USABLE) {
        return -1;
    }
    if (boot_info.memory_map[1].base != 0x200000 || boot_info.memory_map[1].type != VIBEOS_MEMORY_REGION_ACPI_RECLAIMABLE) {
        return -1;
    }
    if (vibeos_bootloader_count_region_type(&boot_info, VIBEOS_MEMORY_REGION_USABLE, &count_usable) != 0 || count_usable != 1) {
        return -1;
    }
    if (vibeos_bootloader_has_overlap(&boot_info, &has_overlap) != 0 || has_overlap != 0) {
        return -1;
    }
    return 0;
}

/* M-060: the map the kernel gets must be the one taken after the loader's own
 * allocations. A refresh has to replace the regions - here a usable range the
 * loader has since taken part of - and keep every other field the loader set. */
static int test_bootloader_refresh_memory_map(void) {
    vibeos_memory_region_t early[1];
    vibeos_memory_region_t late[3];
    vibeos_memory_region_t array[4];
    vibeos_boot_info_t boot_info;
    uint64_t sanitized_count = 0;
    uint32_t region_type = 0;

    memset(&boot_info, 0, sizeof(boot_info));
    memset(early, 0, sizeof(early));
    memset(late, 0, sizeof(late));
    memset(array, 0, sizeof(array));

    early[0].base = 0x100000;
    early[0].length = 0x800000;
    early[0].type = VIBEOS_MEMORY_REGION_USABLE;
    if (vibeos_bootloader_build_boot_info_sanitized(&boot_info, early, 1, array, 4, &sanitized_count) != 0) {
        return -1;
    }
    boot_info.initrd_base = 0x500000;
    boot_info.initrd_size = 0x1000;
    boot_info.flags = 0x5u;

    /* The loader has since put a kernel at 0x400000 and INIT.ELF at 0x500000. */
    late[0].base = 0x100000;
    late[0].length = 0x300000;
    late[0].type = VIBEOS_MEMORY_REGION_USABLE;
    late[1].base = 0x400000;
    late[1].length = 0x200000;
    late[1].type = VIBEOS_MEMORY_REGION_RESERVED;
    late[2].base = 0x600000;
    late[2].length = 0x300000;
    late[2].type = VIBEOS_MEMORY_REGION_USABLE;
    if (vibeos_bootloader_refresh_memory_map(&boot_info, late, 3, 4) != 0) {
        return -1;
    }
    if (boot_info.memory_map != array || boot_info.memory_map_entries != 3) {
        return -1;
    }
    if (vibeos_bootloader_find_region_type_for_range(&boot_info, 0x400000, 0x1000, &region_type) != 0 ||
        region_type != VIBEOS_MEMORY_REGION_RESERVED) {
        return -1;
    }
    if (boot_info.initrd_base != 0x500000 || boot_info.initrd_size != 0x1000 || boot_info.flags != 0x5u) {
        return -1;
    }
    /* An array too small for the new map is refused, not overrun. */
    if (vibeos_bootloader_refresh_memory_map(&boot_info, late, 3, 2) == 0) {
        return -1;
    }
    return 0;
}

static int test_bootloader_handoff_metadata(void) {
    vibeos_memory_region_t regions[3];
    vibeos_boot_info_t boot_info;
    uint32_t region_type = 0;
    regions[0].base = 0x100000;
    regions[0].length = 0x400000;
    regions[0].type = VIBEOS_MEMORY_REGION_USABLE;
    regions[0].reserved = 0;
    regions[1].base = 0x90000000ull;
    regions[1].length = 0x300000;   /* 1024 x 768 x 4, as GOP reports it */
    regions[1].type = VIBEOS_MEMORY_REGION_MMIO;
    regions[1].reserved = 0;
    regions[2].base = 0xA0000000ull;
    regions[2].length = 0x100000;
    regions[2].type = VIBEOS_MEMORY_REGION_RESERVED;
    regions[2].reserved = 0;
    if (vibeos_bootloader_build_boot_info(&boot_info, regions, 3) != 0) {
        return -1;
    }
    if (vibeos_bootloader_set_firmware_tables(&boot_info, 0x101000ull, 0x102000ull) != 0) {
        return -1;
    }
    if (vibeos_bootloader_set_initrd(&boot_info, 0x200000ull, 0x100000ull) != 0) {
        return -1;
    }
    if (vibeos_bootloader_set_framebuffer(&boot_info, 0x90000000ull, 1024, 768) != 0) {
        return -1;
    }
    if (vibeos_bootloader_validate_boot_info(&boot_info) != 0) {
        return -1;
    }
    /* M-199: each range is the structure's whole size. 16 bytes before the
     * end of the usable region holds the old 16-byte check, not an RSDP's 20
     * or an SMBIOS entry's 24; a framebuffer one row taller than its region
     * is refused although its first page is inside. */
    boot_info.acpi_rsdp = 0x4FFFF0ull;
    if (vibeos_bootloader_validate_boot_info(&boot_info) == 0) {
        return -1;
    }
    boot_info.acpi_rsdp = 0x4FFFECull;
    if (vibeos_bootloader_validate_boot_info(&boot_info) != 0) {
        return -1;   /* exactly 20 bytes left: fits */
    }
    boot_info.acpi_rsdp = 0x101000ull;
    boot_info.smbios_entry = 0x4FFFECull;
    if (vibeos_bootloader_validate_boot_info(&boot_info) == 0) {
        return -1;
    }
    boot_info.smbios_entry = 0x4FFFE8ull;
    if (vibeos_bootloader_validate_boot_info(&boot_info) != 0) {
        return -1;   /* exactly 24: fits */
    }
    boot_info.smbios_entry = 0x102000ull;
    boot_info.framebuffer_height = 769;
    if (vibeos_bootloader_validate_boot_info(&boot_info) == 0) {
        return -1;
    }
    boot_info.framebuffer_height = 768;
    /* M-197: a framebuffer the firmware lists itself is held, a free one
     * is added, and one over anything else is refused. */
    {
        vibeos_memory_region_t fr[2];

        fr[0].base = 0x100000ull; fr[0].length = 0x100000ull;
        fr[0].type = VIBEOS_MEMORY_REGION_USABLE; fr[0].reserved = 0;
        fr[1].base = 0x80000000ull; fr[1].length = 0x1000000ull;
        fr[1].type = VIBEOS_MEMORY_REGION_MMIO; fr[1].reserved = 0;
        if (vibeos_bootloader_fb_region_place(fr, 2, 0x80000000ull, 0x400000ull) != 0 ||
            vibeos_bootloader_fb_region_place(fr, 2, 0x90000000ull, 0x400000ull) != 1 ||
            vibeos_bootloader_fb_region_place(fr, 2, 0x180000ull, 0x400000ull) != -1 ||
            vibeos_bootloader_fb_region_place(fr, 2, 0x80c00000ull, 0x800000ull) != -1) {
            return -1;
        }
    }
    /* M-192: either table alone is a machine, not an error - ACPI without
     * SMBIOS validates, and an SMBIOS outside the map is refused alone. */
    if (vibeos_bootloader_set_firmware_tables(&boot_info, 0x101000ull, 0) != 0 ||
        vibeos_bootloader_validate_boot_info(&boot_info) != 0) {
        return -1;
    }
    if (vibeos_bootloader_set_firmware_tables(&boot_info, 0, 0x102000ull) != 0 ||
        vibeos_bootloader_validate_boot_info(&boot_info) != 0) {
        return -1;
    }
    boot_info.smbios_entry = 0x4FFFECull;
    if (vibeos_bootloader_validate_boot_info(&boot_info) == 0) {
        return -1;
    }
    if (vibeos_bootloader_set_firmware_tables(&boot_info, 0x101000ull, 0x102000ull) != 0) {
        return -1;
    }
    if (vibeos_bootloader_set_initrd(&boot_info, 0, 0x1000) == 0) {
        return -1;
    }
    if (vibeos_bootloader_set_framebuffer(&boot_info, 0x90000000ull, 0, 768) == 0) {
        return -1;
    }
    if (vibeos_bootloader_find_region_type_for_range(&boot_info, 0x90000000ull, 0x1000, &region_type) != 0 || region_type != VIBEOS_MEMORY_REGION_MMIO) {
        return -1;
    }
    if (vibeos_bootloader_set_initrd(&boot_info, 0x90001000ull, 0x2000) != 0) {
        return -1;
    }
    if (vibeos_bootloader_validate_boot_info(&boot_info) == 0) {
        return -1;
    }
    return 0;
}

/* Covers firmware tag extraction (ACPI, SMBIOS, secure and measured boot)
 * and the kernel image load plan for both PE32+ and ELF64 inputs, including
 * the rejection of malformed headers. */
static int test_bootloader_firmware_tags_and_pe_plan(void) {
    vibeos_memory_region_t regions[2];
    vibeos_boot_info_t boot_info;
    vibeos_firmware_tag_t tags[4];
    vibeos_boot_image_plan_t plan;
    uint8_t image[1024];
    uint8_t elf_image[512];
    uint8_t elf_invalid[512];
    memset(&boot_info, 0, sizeof(boot_info));
    memset(tags, 0, sizeof(tags));
    memset(&plan, 0, sizeof(plan));
    memset(image, 0, sizeof(image));
    memset(elf_image, 0, sizeof(elf_image));
    memset(elf_invalid, 0, sizeof(elf_invalid));

    /* A usable region plus an MMIO region above it: firmware pointers that
     * land in MMIO must be rejected, which is what the tag checks below
     * depend on. */
    regions[0].base = 0x100000;
    regions[0].length = 0x800000;
    regions[0].type = VIBEOS_MEMORY_REGION_USABLE;
    regions[0].reserved = 0;
    regions[1].base = 0x90000000ull;
    regions[1].length = 0x200000;
    regions[1].type = VIBEOS_MEMORY_REGION_MMIO;
    regions[1].reserved = 0;
    if (vibeos_bootloader_build_boot_info(&boot_info, regions, 2) != 0) {
        return -1;
    }

    tags[0].type = VIBEOS_FIRMWARE_TAG_ACPI_RSDP;
    tags[0].value = 0x101000;
    tags[1].type = VIBEOS_FIRMWARE_TAG_SMBIOS;
    tags[1].value = 0x102000;
    tags[2].type = VIBEOS_FIRMWARE_TAG_SECURE_BOOT;
    tags[2].value = 1;
    tags[3].type = VIBEOS_FIRMWARE_TAG_MEASURED_BOOT;
    tags[3].value = 1;
    if (vibeos_bootloader_apply_firmware_tags(&boot_info, tags, 4) != 0) {
        return -1;
    }
    /* M-192: an ACPI tag without an SMBIOS one is applied, not refused. */
    tags[1].type = VIBEOS_FIRMWARE_TAG_SECURE_BOOT;
    boot_info.acpi_rsdp = 0;
    if (vibeos_bootloader_apply_firmware_tags(&boot_info, tags, 4) != 0 || boot_info.acpi_rsdp != 0x101000ull) {
        return -1;
    }
    tags[1].type = VIBEOS_FIRMWARE_TAG_SMBIOS;
    if ((boot_info.flags & VIBEOS_BOOT_FLAG_SECURE_BOOT) == 0 || (boot_info.flags & VIBEOS_BOOT_FLAG_MEASURED_BOOT) == 0) {
        return -1;
    }

    image[0] = 'M';
    image[1] = 'Z';
    image[0x3c] = 0x80;
    image[0x80] = 'P';
    image[0x81] = 'E';
    image[0x82] = 0;
    image[0x83] = 0;
    image[0x84] = 0x64;
    image[0x85] = 0x86;
    image[0x86] = 0x01;
    image[0x87] = 0x00;
    image[0x94] = 0xF0;
    image[0x95] = 0x00;
    image[0x98] = 0x0B;
    image[0x99] = 0x02;
    image[0xA8] = 0x00;
    image[0xA9] = 0x10;
    image[0xB0] = 0x00;
    image[0xB1] = 0x00;
    image[0xB2] = 0x40;
    image[0xB3] = 0x00;
    image[0xB4] = 0x00;
    image[0xB5] = 0x00;
    image[0xB6] = 0x00;
    image[0xB7] = 0x00;
    image[0x190] = 0x00;
    image[0x191] = 0x20;
    image[0x194] = 0x00;
    image[0x195] = 0x10;
    image[0x198] = 0x00;
    image[0x199] = 0x02;
    image[0x19C] = 0x00;
    image[0x19D] = 0x02;
    image[0x1AC] = 0x20;
    image[0x1AD] = 0x00;
    image[0x1AE] = 0x00;
    image[0x1AF] = 0x60;

    if (vibeos_bootloader_plan_pe_image(image, sizeof(image), &plan) != 0) {
        return -1;
    }
    if (plan.segment_count != 1 || plan.entry_point != 0x401000ull) {
        return -1;
    }
    if (plan.segments[0].image_address != 0x401000ull || plan.segments[0].file_offset != 0x200ull) {
        return -1;
    }
    if ((plan.segments[0].flags & VIBEOS_BOOT_IMAGE_SEGMENT_EXEC) == 0 || (plan.segments[0].flags & VIBEOS_BOOT_IMAGE_SEGMENT_READ) == 0) {
        return -1;
    }

    elf_image[0] = 0x7f;
    elf_image[1] = 'E';
    elf_image[2] = 'L';
    elf_image[3] = 'F';
    elf_image[4] = 2;
    elf_image[5] = 1;
    elf_image[6] = 1;
    elf_image[16] = 0x02;
    elf_image[18] = 0x3e;
    elf_image[20] = 0x01;
    elf_image[24] = 0x00;
    elf_image[25] = 0x10;
    elf_image[26] = 0x40;
    elf_image[32] = 0x40;
    elf_image[54] = 0x38;
    elf_image[56] = 0x01;
    elf_image[64] = 0x01;
    elf_image[68] = 0x05;
    elf_image[72] = 0x00;
    elf_image[73] = 0x01;
    elf_image[80] = 0x00;
    elf_image[81] = 0x10;
    elf_image[82] = 0x40;
    elf_image[88] = 0x00;
    elf_image[89] = 0x10;
    elf_image[90] = 0x40;
    elf_image[96] = 0x20;
    elf_image[104] = 0x40;

    if (vibeos_bootloader_plan_elf_image(elf_image, sizeof(elf_image), &plan) != 0) {
        return -1;
    }
    if (plan.segment_count != 1 || plan.entry_point != 0x401000ull || plan.image_base != 0x401000ull) {
        return -1;
    }
    if (plan.segments[0].file_offset != 0x100ull || plan.segments[0].file_size != 0x20ull || plan.segments[0].mem_size != 0x40ull) {
        return -1;
    }
    if ((plan.segments[0].flags & VIBEOS_BOOT_IMAGE_SEGMENT_EXEC) == 0 || (plan.segments[0].flags & VIBEOS_BOOT_IMAGE_SEGMENT_READ) == 0) {
        return -1;
    }


    /* #241: the same segment loaded at p_paddr 0x200000 while the entry is
     * still 0x401000 - inside p_vaddr's range only, where nothing is put. */
    elf_image[89] = 0x00;
    elf_image[90] = 0x20;
    if (vibeos_bootloader_plan_elf_image(elf_image, sizeof(elf_image), &plan) == 0) {
        return -1;
    }
    elf_image[89] = 0x10;
    elf_image[90] = 0x40;
    /* M-195: a shared object, and an executable for another machine. */
    elf_image[16] = 0x03;
    if (vibeos_bootloader_plan_elf_image(elf_image, sizeof(elf_image), &plan) == 0) {
        return -1;
    }
    elf_image[16] = 0x02;
    elf_image[18] = 0xb7;   /* AArch64 */
    if (vibeos_bootloader_plan_elf_image(elf_image, sizeof(elf_image), &plan) == 0) {
        return -1;
    }
    elf_image[18] = 0x3e;
    memcpy(elf_invalid, elf_image, sizeof(elf_invalid));
    elf_invalid[104] = 0x10;
    elf_invalid[105] = 0x00;
    if (vibeos_bootloader_plan_elf_image(elf_invalid, sizeof(elf_invalid), &plan) == 0) {
        return -1;
    }

    /* M-200: the file buffer against the segments' destinations, by page. */
    {
        vibeos_boot_image_segment_t s[2];

        memset(s, 0, sizeof(s));
        s[0].image_address = 0x100000u;
        s[0].mem_size = 0x1800u;          /* pages 0x100000 and 0x101000 */
        s[1].image_address = 0x200000u;
        s[1].mem_size = 0;                /* nothing to load: never in the way */
        if (vibeos_bootloader_image_overlaps(s, 2, 0x101800u, 16u) != 1 ||
            vibeos_bootloader_image_overlaps(s, 2, 0x0FF000u, 0x1001u) != 1 ||
            vibeos_bootloader_image_overlaps(s, 2, 0x102000u, 0x1000u) != 0 ||
            vibeos_bootloader_image_overlaps(s, 2, 0x0FF000u, 0x1000u) != 0 ||
            vibeos_bootloader_image_overlaps(s, 2, 0x200000u, 0x1000u) != 0 ||
            /* past the segment's last byte, inside its last page */
            vibeos_bootloader_image_overlaps(s, 2, 0x101C00u, 16u) != 1) {
            return -1;
        }
        s[0].image_address = 0x100800u;   /* starts mid-page: the page from 0x100000 is taken */
        s[0].mem_size = 0x100u;
        if (vibeos_bootloader_image_overlaps(s, 2, 0x100000u, 0x100u) != 1) {
            return -1;
        }
    }

    /* M-034: a valid segment table with an entry point outside every
     * executable segment must be refused, not jumped to. */
    memcpy(elf_invalid, elf_image, sizeof(elf_invalid));
    elf_invalid[26] = 0x50;   /* e_entry = 0x501000, segment is 0x401000+0x40 */
    if (vibeos_bootloader_plan_elf_image(elf_invalid, sizeof(elf_invalid), &plan) == 0) {
        return -1;
    }
    memcpy(elf_invalid, elf_image, sizeof(elf_invalid));
    elf_invalid[68] = 0x04;   /* segment loses PF_X: entry no longer executable */
    if (vibeos_bootloader_plan_elf_image(elf_invalid, sizeof(elf_invalid), &plan) == 0) {
        return -1;
    }
    image[0xA9] = 0x90;       /* PE entry rva 0x9000, outside the .text section */
    if (vibeos_bootloader_plan_pe_image(image, sizeof(image), &plan) == 0) {
        return -1;
    }
    /* #20: an ImageBase of 2^64 - 0x1000 wraps entry and section to 0, where
     * the section still holds the entry and nothing else wrapped. */
    image[0xA9] = 0x10;
    image[0xB1] = 0xF0;
    image[0xB2] = 0xFF; image[0xB3] = 0xFF; image[0xB4] = 0xFF;
    image[0xB5] = 0xFF; image[0xB6] = 0xFF; image[0xB7] = 0xFF;
    if (vibeos_bootloader_plan_pe_image(image, sizeof(image), &plan) == 0) {
        return -2;
    }
    return 0;
}

static int test_timer_and_idt(void) {
    vibeos_timer_t timer;
    vibeos_x86_64_idt_t idt;
    vibeos_timer_backend_t backend;
    uint32_t irq_vector = 0;
    uint32_t irq_divider = 0;
    int timer_vec;
    if (vibeos_timer_init(&timer, 1000) != 0) {
        return -1;
    }
    vibeos_timer_tick(&timer);
    vibeos_timer_tick(&timer);
    if (vibeos_timer_ticks(&timer) != 2) {
        return -1;
    }
    if (vibeos_timer_ticks_to_ms(&timer, 2) != 2 || vibeos_timer_ticks_to_ns(&timer, 1) != 1000000ull) {
        return -1;
    }
    if (vibeos_timer_arm_deadline(&timer, 3) != 0) {
        return -1;
    }
    if (vibeos_timer_deadline_expired(&timer, 2) != 0) {
        return -1;
    }
    if (vibeos_timer_deadline_expired(&timer, 3) != 1) {
        return -1;
    }
    if (vibeos_x86_64_idt_init(&idt) != 0) {
        return -1;
    }
    timer_vec = vibeos_x86_64_timer_vector();
    if (vibeos_x86_64_idt_set(&idt, (uint32_t)timer_vec) != 0) {
        return -1;
    }
    if (!idt.present[timer_vec]) {
        return -1;
    }
    if (vibeos_timer_bind_backend(&timer, VIBEOS_TIMER_BACKEND_IRQ,
                                  (uint32_t)timer_vec, 1) != 0) {
        return -1;
    }
    if (vibeos_timer_backend_info(&timer, &backend, &irq_vector, &irq_divider) != 0) {
        return -1;
    }
    if (backend != VIBEOS_TIMER_BACKEND_IRQ || irq_vector != (uint32_t)timer_vec || irq_divider != 1) {
        return -1;
    }
    if (vibeos_timer_bind_backend(&timer, VIBEOS_TIMER_BACKEND_IRQ, (uint32_t)timer_vec, 2) != 0) {
        return -1;
    }
    /* Driven straight at the timer. It used to go through the portable
     * interrupt controller, which was removed because nothing ever called
     * vibeos_intc_dispatch outside its own file - so the handler it bound
     * could not fire on the machine. vibeos_timer_on_irq is what that
     * handler called, and it is what the timer's own contract is about. */
    /* Less than zero, not non-zero: vibeos_timer_on_irq returns 1 when the
     * divider is satisfied and it ticks, 0 when it only accumulates. The
     * handler this replaced discarded the value with (void) and the test
     * checked vibeos_intc_dispatch instead, so the three-valued return was
     * never anyone's problem until it became the call being made. */
    if (vibeos_timer_on_irq(&timer, (uint32_t)timer_vec) < 0) {
        return -1;
    }
    if (vibeos_timer_ticks(&timer) != 2) {
        return -1;
    }
    if (vibeos_timer_on_irq(&timer, (uint32_t)timer_vec) < 0) {
        return -1;
    }
    if (vibeos_timer_ticks(&timer) != 3) {
        return -1;
    }
    if (vibeos_x86_64_validate_boot_environment(VIBEOS_X86_64_FEATURE_SSE2 | VIBEOS_X86_64_FEATURE_NX) != 0) {
        return -1;
    }
    if (vibeos_x86_64_validate_boot_environment(VIBEOS_X86_64_FEATURE_SSE2) == 0) {
        return -1;
    }
    return 0;
}

static int test_compat_runtime(void) {
    vibeos_compat_runtime_t rt;
    uint32_t native_id = 0;
    uint64_t translated = 0;
    uint64_t denied = 0;
    if (vibeos_compat_init(&rt) != 0) {
        return -1;
    }
    if (vibeos_compat_translate_syscall(&rt, VIBEOS_COMPAT_TARGET_LINUX, 39, &native_id) == 0) {
        return -1;
    }
    if (vibeos_compat_enable(&rt, VIBEOS_COMPAT_TARGET_LINUX, 1) != 0) {
        return -1;
    }
    if (vibeos_compat_translate_syscall(&rt, VIBEOS_COMPAT_TARGET_LINUX, 39, &native_id) != 0 || native_id == 0) {
        return -1;
    }
    /* 2 was the Windows placeholder; the NT personality replaced it, and the
     * number is refused rather than meaning anything. */
    if (vibeos_compat_enable(&rt, (vibeos_compat_target_t)2, 1) == 0) {
        return -1;
    }
    if (vibeos_compat_enable(&rt, VIBEOS_COMPAT_TARGET_MACOS, 1) != 0) {
        return -1;
    }
    if (vibeos_compat_translate_syscall(&rt, VIBEOS_COMPAT_TARGET_MACOS, 2u, &native_id) != 0 || native_id != 10u) {
        return -1;
    }
    if (vibeos_compat_stats(&rt, &translated, &denied) != 0) {
        return -1;
    }
    if (translated != 2 || denied < 1) {
        return -1;
    }
    return 0;
}

static int test_waitset(void) {
    vibeos_waitset_t waitset;
    vibeos_scheduler_t sched;
    vibeos_event_t ev;
    size_t count = 0;
    uint32_t registered = 0;
    uint32_t enabled = 0;
    uint32_t signaled = 0;
    vibeos_event_init(&ev);
    if (vibeos_sched_init(&sched, 1) != 0) {
        return -1;
    }
    if (vibeos_waitset_init(&waitset) != 0) {
        return -1;
    }
    if (vibeos_waitset_add(&waitset, &ev) != 0) {
        return -1;
    }
    if (vibeos_waitset_count(&waitset, &count) != 0 || count != 1) {
        return -1;
    }
    if (vibeos_waitset_contention_snapshot(&waitset, &registered, &enabled, &signaled) != 0) {
        return -1;
    }
    if (registered != 1 || enabled != 1 || signaled != 0) {
        return -1;
    }
    if (vibeos_waitset_wait_ex(&waitset, 1, &count, &sched, 0) == 0) {
        return -1;
    }
    if (vibeos_sched_wait_timeouts(&sched, 0) != 1) {
        return -1;
    }
    vibeos_event_signal(&ev);
    if (vibeos_waitset_wait_ex(&waitset, 1, &count, &sched, 0) != 0 || count != 0) {
        return -1;
    }
    if (vibeos_waitset_contention_snapshot(&waitset, &registered, &enabled, &signaled) != 0) {
        return -1;
    }
    if (registered != 1 || enabled != 1 || signaled != 1) {
        return -1;
    }
    if (vibeos_sched_wait_wakes(&sched, 0) != 1) {
        return -1;
    }
    return 0;
}

static int test_waitset_timed(void) {
    vibeos_waitset_t waitset;
    vibeos_scheduler_t sched;
    vibeos_timer_t timer;
    vibeos_event_t ev;
    size_t idx = 0;
    if (vibeos_sched_init(&sched, 1) != 0) {
        return -1;
    }
    if (vibeos_timer_init(&timer, 1000) != 0) {
        return -1;
    }
    vibeos_event_init(&ev);
    if (vibeos_waitset_init(&waitset) != 0) {
        return -1;
    }
    if (vibeos_waitset_add(&waitset, &ev) != 0) {
        return -1;
    }
    if (vibeos_waitset_wait_timed(&waitset, &timer, 3, &idx, &sched, 0) == 0) {
        return -1;
    }
    if (vibeos_timer_ticks(&timer) != 3 || vibeos_sched_wait_timeouts(&sched, 0) != 1) {
        return -1;
    }
    vibeos_event_signal(&ev);
    if (vibeos_waitset_wait_timed(&waitset, &timer, 3, &idx, &sched, 0) != 0) {
        return -1;
    }
    if (idx != 0 || vibeos_sched_wait_wakes(&sched, 0) != 1) {
        return -1;
    }
    return 0;
}

static int test_waitset_thread_integration(void) {
    vibeos_waitset_t waitset;
    vibeos_scheduler_t sched;
    vibeos_timer_t timer;
    vibeos_process_table_t pt;
    vibeos_event_t ev;
    vibeos_thread_t sched_thread = { .id = 0, .cpu_hint = 0, .klass = VIBEOS_THREAD_NORMAL, .timeslice_ticks = 0 };
    vibeos_process_state_t proc_state;
    vibeos_thread_state_t state;
    uint32_t wake_cpu = 0;
    uint64_t wait_begin = 0;
    uint64_t wait_end = 0;
    uint64_t requeues = 0;
    uint64_t requeue_failures = 0;
    uint32_t pid = 0;
    uint32_t tid = 0;
    size_t idx = 0;
    if (vibeos_sched_init(&sched, 1) != 0) {
        return -1;
    }
    if (vibeos_timer_init(&timer, 1000) != 0) {
        return -1;
    }
    if (vibeos_proc_init(&pt) != 0) {
        return -1;
    }
    if (vibeos_proc_spawn(&pt, 0, &pid) != 0 || vibeos_thread_create(&pt, pid, &tid) != 0) {
        return -1;
    }
    sched_thread.id = tid;
    if (vibeos_sched_enqueue(&sched, &sched_thread) != 0) {
        return -1;
    }
    if (vibeos_thread_state(&pt, tid, &state) != 0 || state != VIBEOS_THREAD_STATE_RUNNABLE) {
        return -1;
    }
    if (vibeos_proc_state(&pt, pid, &proc_state) != 0 || proc_state != VIBEOS_PROCESS_STATE_RUNNING) {
        return -1;
    }
    vibeos_event_init(&ev);
    if (vibeos_waitset_init(&waitset) != 0 || vibeos_waitset_add(&waitset, &ev) != 0) {
        return -1;
    }
    if (vibeos_waitset_wait_for_thread(&waitset, 0, &idx, &sched, 0, &pt, tid) == 0) {
        return -1;
    }
    if (vibeos_thread_state(&pt, tid, &state) != 0 || state != VIBEOS_THREAD_STATE_RUNNABLE) {
        return -1;
    }
    if (vibeos_proc_state(&pt, pid, &proc_state) != 0 || proc_state != VIBEOS_PROCESS_STATE_RUNNING) {
        return -1;
    }
    vibeos_event_signal(&ev);
    if (vibeos_waitset_wait_timed_for_thread_on_cpu(&waitset, &timer, 1, &idx, &sched, 0, &pt, tid, 0, &wake_cpu) != 0 || idx != 0) {
        return -1;
    }
    if (wake_cpu != 0) {
        return -1;
    }
    if (vibeos_thread_state(&pt, tid, &state) != 0 || state != VIBEOS_THREAD_STATE_RUNNABLE) {
        return -1;
    }
    if (vibeos_sched_blocked_threads(&sched) != 0) {
        return -1;
    }
    if (vibeos_sched_wait_transition_summary(&sched, &wait_begin, &wait_end, &requeues, &requeue_failures) != 0) {
        return -1;
    }
    if (wait_begin != 2 || wait_end != 2 || requeues != 2 || requeue_failures != 0) {
        return -1;
    }
    return 0;
}

static int test_waitset_ownership(void) {
    vibeos_waitset_t waitset;
    vibeos_event_t ev;
    uint32_t owner = 0;
    uint32_t enforced = 0;
    vibeos_event_init(&ev);
    if (vibeos_waitset_init_owned(&waitset, 42) != 0) {
        return -1;
    }
    if (vibeos_waitset_owner(&waitset, &owner, &enforced) != 0) {
        return -1;
    }
    if (owner != 42 || enforced != 1) {
        return -1;
    }
    if (vibeos_waitset_add_owned(&waitset, &ev, 7) == 0) {
        return -1;
    }
    if (vibeos_waitset_add_owned(&waitset, &ev, 42) != 0) {
        return -1;
    }
    return 0;
}

static int test_waitset_lifecycle(void) {
    vibeos_waitset_t waitset;
    vibeos_event_t ev1;
    vibeos_event_t ev2;
    size_t count = 0;
    vibeos_event_init(&ev1);
    vibeos_event_init(&ev2);
    if (vibeos_waitset_init(&waitset) != 0) {
        return -1;
    }
    if (vibeos_waitset_add(&waitset, &ev1) != 0 || vibeos_waitset_add(&waitset, &ev2) != 0) {
        return -1;
    }
    if (vibeos_waitset_remove(&waitset, 0) != 0) {
        return -1;
    }
    if (vibeos_waitset_count(&waitset, &count) != 0 || count != 1) {
        return -1;
    }
    if (vibeos_waitset_reset(&waitset) != 0) {
        return -1;
    }
    if (vibeos_waitset_count(&waitset, &count) != 0 || count != 0) {
        return -1;
    }
    if (vibeos_waitset_destroy(&waitset) != 0) {
        return -1;
    }
    if (vibeos_waitset_add(&waitset, &ev1) == 0) {
        return -1;
    }
    if (vibeos_waitset_count(&waitset, &count) == 0) {
        return -1;
    }
    if (vibeos_waitset_init(&waitset) != 0) {
        return -1;
    }
    if (vibeos_waitset_add(&waitset, &ev1) != 0) {
        return -1;
    }
    return 0;
}

static int test_waitset_wake_policy(void) {
    vibeos_waitset_t waitset;
    vibeos_scheduler_t sched;
    vibeos_event_t ev1;
    vibeos_event_t ev2;
    vibeos_waitset_wake_policy_t policy;
    size_t idx = 0;
    if (vibeos_sched_init(&sched, 1) != 0) {
        return -1;
    }
    vibeos_event_init(&ev1);
    vibeos_event_init(&ev2);
    vibeos_event_signal(&ev1);
    vibeos_event_signal(&ev2);
    if (vibeos_waitset_init(&waitset) != 0) {
        return -1;
    }
    if (vibeos_waitset_get_wake_policy(&waitset, &policy) != 0 || policy != VIBEOS_WAITSET_WAKE_FIFO) {
        return -1;
    }
    if (vibeos_waitset_add(&waitset, &ev1) != 0 || vibeos_waitset_add(&waitset, &ev2) != 0) {
        return -1;
    }
    if (vibeos_waitset_wait_ex(&waitset, 0, &idx, &sched, 0) != 0 || idx != 0) {
        return -1;
    }
    if (vibeos_waitset_set_wake_policy(&waitset, VIBEOS_WAITSET_WAKE_REVERSE) != 0) {
        return -1;
    }
    if (vibeos_waitset_get_wake_policy(&waitset, &policy) != 0 || policy != VIBEOS_WAITSET_WAKE_REVERSE) {
        return -1;
    }
    if (vibeos_waitset_wait_ex(&waitset, 0, &idx, &sched, 0) != 0 || idx != 1) {
        return -1;
    }
    if (vibeos_waitset_reset(&waitset) != 0) {
        return -1;
    }
    vibeos_event_clear(&ev1);
    vibeos_event_clear(&ev2);
    vibeos_event_signal(&ev1);
    vibeos_event_signal(&ev2);
    if (vibeos_waitset_add(&waitset, &ev1) != 0 || vibeos_waitset_add(&waitset, &ev2) != 0) {
        return -1;
    }
    if (vibeos_waitset_set_wake_policy(&waitset, VIBEOS_WAITSET_WAKE_ROUND_ROBIN) != 0) {
        return -1;
    }
    if (vibeos_waitset_wait_ex(&waitset, 0, &idx, &sched, 0) != 0 || idx != 0) {
        return -1;
    }
    if (vibeos_waitset_wait_ex(&waitset, 0, &idx, &sched, 0) != 0 || idx != 1) {
        return -1;
    }
    if (vibeos_waitset_set_wake_policy(&waitset, (vibeos_waitset_wake_policy_t)99) == 0) {
        return -1;
    }
    return 0;
}

static int test_waitset_stats(void) {
    vibeos_waitset_t ws;
    vibeos_waitset_t owned;
    vibeos_scheduler_t sched;
    vibeos_event_t ev;
    size_t idx = 0;
    uint64_t added = 0;
    uint64_t removed = 0;
    uint64_t waits = 0;
    uint64_t wakes = 0;
    uint64_t timeouts = 0;
    uint64_t denials = 0;
    if (vibeos_sched_init(&sched, 1) != 0) {
        return -1;
    }
    vibeos_event_init(&ev);
    if (vibeos_waitset_init(&ws) != 0) {
        return -1;
    }
    if (vibeos_waitset_add(&ws, &ev) != 0) {
        return -1;
    }
    if (vibeos_waitset_wait_ex(&ws, 0, &idx, &sched, 0) == 0) {
        return -1;
    }
    vibeos_event_signal(&ev);
    if (vibeos_waitset_wait_ex(&ws, 0, &idx, &sched, 0) != 0 || idx != 0) {
        return -1;
    }
    if (vibeos_waitset_remove(&ws, 0) != 0) {
        return -1;
    }
    if (vibeos_waitset_stats(&ws, &added, &removed, &waits, &wakes, &timeouts, &denials) != 0) {
        return -1;
    }
    if (added != 1 || removed != 1 || waits != 2 || wakes != 1 || timeouts != 1 || denials != 0) {
        return -1;
    }
    if (vibeos_waitset_init_owned(&owned, 77) != 0) {
        return -1;
    }
    if (vibeos_waitset_add_owned(&owned, &ev, 88) == 0) {
        return -1;
    }
    if (vibeos_waitset_stats(&owned, &added, &removed, &waits, &wakes, &timeouts, &denials) != 0) {
        return -1;
    }
    if (denials != 1) {
        return -1;
    }
    if (vibeos_waitset_stats_reset(&ws) != 0) {
        return -1;
    }
    if (vibeos_waitset_stats(&ws, &added, &removed, &waits, &wakes, &timeouts, &denials) != 0) {
        return -1;
    }
    if (added != 0 || removed != 0 || waits != 0 || wakes != 0 || timeouts != 0 || denials != 0) {
        return -1;
    }
    if (vibeos_waitset_add(&ws, &ev) != 0) {
        return -1;
    }
    if (vibeos_waitset_reset(&ws) != 0) {
        return -1;
    }
    if (vibeos_waitset_stats(&ws, &added, &removed, &waits, &wakes, &timeouts, &denials) != 0) {
        return -1;
    }
    if (added != 1 || removed != 1) {
        return -1;
    }
    return 0;
}

static int test_waitset_priority_and_batch(void) {
    vibeos_waitset_t ws;
    vibeos_event_t ev1;
    vibeos_event_t ev2;
    vibeos_event_t ev3;
    size_t idx = 0;
    size_t indices[3];
    size_t out_count = 0;
    uint8_t prio = 0;
    uint32_t enabled = 0;
    if (vibeos_waitset_init(&ws) != 0) {
        return -1;
    }
    vibeos_event_init(&ev1);
    vibeos_event_init(&ev2);
    vibeos_event_init(&ev3);
    if (vibeos_waitset_add_with_priority(&ws, &ev1, 2) != 0 ||
        vibeos_waitset_add_with_priority(&ws, &ev2, 9) != 0 ||
        vibeos_waitset_add_with_priority(&ws, &ev3, 5) != 0) {
        return -1;
    }
    if (vibeos_waitset_set_wake_policy(&ws, VIBEOS_WAITSET_WAKE_PRIORITY) != 0) {
        return -1;
    }
    vibeos_event_signal(&ev1);
    vibeos_event_signal(&ev2);
    vibeos_event_signal(&ev3);
    if (vibeos_waitset_wait_ex(&ws, 0, &idx, 0, 0) != 0 || idx != 1) {
        return -1;
    }
    if (vibeos_waitset_peek_signaled(&ws, indices, 3, &out_count) != 0 || out_count != 3) {
        return -1;
    }
    if (indices[0] != 1 || indices[1] != 2 || indices[2] != 0) {
        return -1;
    }
    if (vibeos_waitset_wait_batch(&ws, 0, indices, 3, &out_count) != 0 || out_count != 3) {
        return -1;
    }
    if (indices[0] != 1 || indices[1] != 2 || indices[2] != 0) {
        return -1;
    }
    if (vibeos_waitset_set_event_enabled(&ws, 1, 0) != 0) {
        return -1;
    }
    if (vibeos_waitset_get_event_enabled(&ws, 1, &enabled) != 0 || enabled != 0) {
        return -1;
    }
    if (vibeos_waitset_wait_ex(&ws, 0, &idx, 0, 0) != 0 || idx != 2) {
        return -1;
    }
    if (vibeos_waitset_set_event_priority(&ws, 0, 12) != 0) {
        return -1;
    }
    if (vibeos_waitset_get_event_priority(&ws, 0, &prio) != 0 || prio != 12) {
        return -1;
    }
    if (vibeos_waitset_wait_ex(&ws, 0, &idx, 0, 0) != 0 || idx != 0) {
        return -1;
    }
    if (vibeos_waitset_remove_event(&ws, &ev2) != 0) {
        return -1;
    }
    if (vibeos_waitset_count(&ws, &out_count) != 0 || out_count != 2) {
        return -1;
    }
    return 0;
}

static int test_waitset_wait_all_and_ext_stats(void) {
    vibeos_waitset_t ws;
    vibeos_event_t ev1;
    vibeos_event_t ev2;
    vibeos_waitset_ext_stats_t stats;
    size_t idx = 0;
    if (vibeos_waitset_init(&ws) != 0) {
        return -1;
    }
    vibeos_event_init(&ev1);
    vibeos_event_init(&ev2);
    if (vibeos_waitset_add(&ws, &ev1) != 0 || vibeos_waitset_add(&ws, &ev2) != 0) {
        return -1;
    }
    if (vibeos_waitset_wait_all(&ws, 0, 0) == 0) {
        return -1;
    }
    vibeos_event_signal(&ev1);
    if (vibeos_waitset_wait_all(&ws, 0, 0) == 0) {
        return -1;
    }
    vibeos_event_signal(&ev2);
    if (vibeos_waitset_wait_all(&ws, 0, 1) != 0) {
        return -1;
    }
    if (vibeos_waitset_wait_ex(&ws, 0, &idx, 0, 0) == 0) {
        return -1;
    }
    if (vibeos_waitset_stats_ext(&ws, &stats) != 0) {
        return -1;
    }
    if (stats.wait_all_calls < 3 || stats.wait_all_success < 1 || stats.wait_all_timeouts < 2) {
        return -1;
    }
    if (stats.wait_timeouts < 1) {
        return -1;
    }
    if (vibeos_waitset_stats_reset(&ws) != 0) {
        return -1;
    }
    if (vibeos_waitset_stats_ext(&ws, &stats) != 0) {
        return -1;
    }
    if (stats.wait_all_calls != 0 || stats.wait_batch_calls != 0 || stats.peek_calls != 0) {
        return -1;
    }
    return 0;
}

static int test_waitset_large_fan_in(void) {
    vibeos_waitset_t ws;
    vibeos_event_t events[VIBEOS_WAITSET_MAX_EVENTS];
    size_t indices[VIBEOS_WAITSET_MAX_EVENTS];
    size_t count = 0;
    uint32_t registered = 0;
    uint32_t enabled = 0;
    uint32_t signaled = 0;
    uint32_t i;

    if (vibeos_waitset_init(&ws) != 0 ||
        vibeos_waitset_set_wake_policy(&ws, VIBEOS_WAITSET_WAKE_ROUND_ROBIN) != 0) {
        return -1;
    }
    for (i = 0; i < VIBEOS_WAITSET_MAX_EVENTS; i++) {
        vibeos_event_init(&events[i]);
        if (vibeos_waitset_add(&ws, &events[i]) != 0) {
            return -1;
        }
        if ((i & 1u) == 0u) {
            vibeos_event_signal(&events[i]);
        }
    }
    if (vibeos_waitset_contention_snapshot(&ws, &registered, &enabled, &signaled) != 0 ||
        registered != VIBEOS_WAITSET_MAX_EVENTS || enabled != VIBEOS_WAITSET_MAX_EVENTS ||
        signaled != VIBEOS_WAITSET_MAX_EVENTS / 2u) {
        return -1;
    }
    if (vibeos_waitset_wait_batch(&ws, 0, indices, VIBEOS_WAITSET_MAX_EVENTS, &count) != 0 ||
        count != VIBEOS_WAITSET_MAX_EVENTS / 2u) {
        return -1;
    }
    for (i = 0; i < count; i++) {
        if ((indices[i] & 1u) != 0u) {
            return -1;
        }
    }
    return vibeos_waitset_destroy(&ws);
}

static int test_filesystem_runtime(void) {
    vibeos_vfs_runtime_t rt;
    vibeos_policy_state_t policy;
    vibeos_security_token_t token;
    uint8_t persist_in[16];
    uint8_t persist_out[16];
    size_t persist_len = 0;
    uint32_t persist_count = 0;
    uint32_t i;
    uint32_t mount_id;
    uint32_t fd;
    uint32_t active_mounts = 0;
    if (vibeos_vfs_runtime_init(&rt) != 0) {
        return -1;
    }
    if (vibeos_vfs_mount(&rt, &mount_id) != 0 || mount_id == 0) {
        return -1;
    }
    if (vibeos_vfs_active_mounts(&rt, &active_mounts) != 0 || active_mounts != 1) {
        return -1;
    }
    if (vibeos_vfs_open(&rt, mount_id, &fd) != 0 || fd < 3) {
        return -1;
    }
    if (vibeos_vfs_close(&rt, fd) != 0) {
        return -1;
    }
    if (vibeos_policy_init(&policy) != 0) {
        return -1;
    }
    if (vibeos_sec_token_init(&token, 1000, 1000, (1u << 0)) != 0) {
        return -1;
    }
    if (vibeos_vfs_open_secure(&rt, mount_id, &policy, &token, &fd) != 0) {
        return -1;
    }
    if (vibeos_vfs_close(&rt, fd) != 0) {
        return -1;
    }
    for (i = 0; i < sizeof(persist_in); i++) {
        persist_in[i] = (uint8_t)(i + 1u);
    }
    if (vibeos_vfs_persist_write(&rt, mount_id, 7, persist_in, sizeof(persist_in)) != 0) {
        return -1;
    }
    if (vibeos_vfs_persist_count(&rt, mount_id, &persist_count) != 0 || persist_count != 1) {
        return -1;
    }
    if (vibeos_vfs_persist_read(&rt, mount_id, 7, persist_out, sizeof(persist_out), &persist_len) != 0 || persist_len != sizeof(persist_in)) {
        return -1;
    }
    if (memcmp(persist_in, persist_out, sizeof(persist_in)) != 0) {
        return -1;
    }
    if (vibeos_vfs_persist_delete(&rt, mount_id, 7) != 0) {
        return -1;
    }
    if (vibeos_vfs_persist_count(&rt, mount_id, &persist_count) != 0 || persist_count != 0) {
        return -1;
    }
    if (vibeos_vfs_unmount(&rt, mount_id) != 0) {
        return -1;
    }
    if (vibeos_vfs_active_mounts(&rt, &active_mounts) != 0 || active_mounts != 0) {
        return -1;
    }
    if (vibeos_vfs_open(&rt, mount_id, &fd) == 0) {
        return -1;
    }
    return 0;
}

static int test_network_runtime(void) {
    vibeos_net_runtime_t rt;
    vibeos_policy_state_t policy;
    vibeos_security_token_t denied;
    vibeos_security_token_t allowed;
    uint32_t sock;
    uint32_t sock2;
    uint64_t total_tx = 0;
    uint64_t total_rx = 0;
    uint64_t sim_ticks = 0;
    uint64_t sim_drops = 0;
    uint64_t latency_ticks = 0;
    uint32_t delivered = 0;
    uint32_t open_sockets = 0;
    char recv_buf[8];
    size_t recv_len = 0;
    const char payload[] = "ping";
    if (vibeos_net_runtime_init(&rt) != 0) {
        return -1;
    }
    if (vibeos_policy_init(&policy) != 0) {
        return -1;
    }
    if (vibeos_sec_token_init(&denied, 1000, 1000, 0) != 0) {
        return -1;
    }
    if (vibeos_sec_token_init(&allowed, 1000, 1000, (1u << 1)) != 0) {
        return -1;
    }
    if (vibeos_socket_create(&rt, &sock) != 0 || sock == 0) {
        return -1;
    }
    if (vibeos_socket_bind_secure(&rt, sock, 1234, &policy, &denied) == 0) {
        return -1;
    }
    if (vibeos_socket_bind_secure(&rt, sock, 1234, &policy, &allowed) != 0) {
        return -1;
    }
    if (vibeos_socket_create(&rt, &sock2) != 0) {
        return -1;
    }
    if (vibeos_socket_bind(&rt, sock2, 1234) == 0) {
        return -1;
    }
    if (vibeos_socket_bind(&rt, sock2, 1235) != 0) {
        return -1;
    }
    if (vibeos_socket_send(&rt, sock, payload, sizeof(payload)) != 0) {
        return -1;
    }
    if (vibeos_socket_receive(&rt, sock, recv_buf, sizeof(recv_buf), &recv_len) != 0 || recv_len != sizeof(recv_buf)) {
        return -1;
    }
    if (vibeos_net_simulate_path(&rt, sock, 5, 2, 3, &delivered, &latency_ticks) != 0) {
        return -1;
    }
    if (delivered != 4 || latency_ticks != 8) {
        return -1;
    }
    if (vibeos_net_stats(&rt, &total_tx, &total_rx, &open_sockets) != 0) {
        return -1;
    }
    if (total_tx != 5 || total_rx != 5 || open_sockets != 2) {
        return -1;
    }
    if (vibeos_net_stats_ext(&rt, &total_tx, &total_rx, &open_sockets, &sim_ticks, &sim_drops) != 0) {
        return -1;
    }
    if (sim_ticks != 8 || sim_drops != 1) {
        return -1;
    }
    if (vibeos_socket_close(&rt, sock2) != 0) {
        return -1;
    }
    if (vibeos_socket_close(&rt, sock) != 0) {
        return -1;
    }
    return 0;
}

static int test_security_token(void) {
    vibeos_security_token_t token;
    vibeos_policy_state_t policy;
    uint32_t mac_enabled = 0;
    if (vibeos_sec_token_init(&token, 1000, 1000, (1u << 1) | (1u << 3)) != 0) {
        return -1;
    }
    if (!vibeos_sec_token_can(&token, 1) || vibeos_sec_token_can(&token, 2)) {
        return -1;
    }
    if (vibeos_policy_init(&policy) != 0) {
        return -1;
    }
    if (vibeos_policy_can_net_bind(&policy, token.capability_mask) != VIBEOS_POLICY_ALLOW) {
        return -1;
    }
    if (vibeos_policy_set_mac_enforced(&policy, 1) != 0) {
        return -1;
    }
    if (vibeos_policy_get_mac_enforced(&policy, &mac_enabled) != 0 || mac_enabled != 1) {
        return -1;
    }
    if (vibeos_policy_can_process_interact_mac(&policy, 7, 4, (1u << 1)) != VIBEOS_POLICY_DENY) {
        return -1;
    }
    if (vibeos_policy_can_process_interact_mac(&policy, 4, 7, token.capability_mask) != VIBEOS_POLICY_ALLOW) {
        return -1;
    }
    return 0;
}

static int test_security_audit_log(void) {
    vibeos_security_audit_log_t log;
    vibeos_sec_audit_event_t event;
    uint32_t count = 0;
    uint32_t total = 0;
    uint32_t success = 0;
    uint32_t fail = 0;
    if (vibeos_sec_audit_init(&log) != 0) {
        return -1;
    }
    if (vibeos_sec_audit_record(&log, VIBEOS_SEC_AUDIT_PROCESS_SPAWN, 1, 2, 0, 1) != 0) {
        return -1;
    }
    if (vibeos_sec_audit_record(&log, VIBEOS_SEC_AUDIT_POLICY_CAPABILITY_SET, 0, 0, 0, 0) != 0) {
        return -1;
    }
    if (vibeos_sec_audit_count(&log, &count) != 0 || count != 2) {
        return -1;
    }
    if (vibeos_sec_audit_count_action(&log, VIBEOS_SEC_AUDIT_PROCESS_SPAWN, &count) != 0 || count != 1) {
        return -1;
    }
    if (vibeos_sec_audit_count_success(&log, 1, &count) != 0 || count != 1) {
        return -1;
    }
    if (vibeos_sec_audit_count_success(&log, 0, &count) != 0 || count != 1) {
        return -1;
    }
    if (vibeos_sec_audit_summary(&log, &total, &success, &fail) != 0) {
        return -1;
    }
    if (total != 2 || success != 1 || fail != 1) {
        return -1;
    }
    if (vibeos_sec_audit_count_for_pid(&log, 1, &count) != 0 || count != 1) {
        return -1;
    }
    if (vibeos_sec_audit_get_for_pid(&log, 1, 0, &event) != 0) {
        return -1;
    }
    if (event.action != VIBEOS_SEC_AUDIT_PROCESS_SPAWN || event.target_pid != 2 || event.success != 1) {
        return -1;
    }
    if (vibeos_sec_audit_reset(&log) != 0) {
        return -1;
    }
    if (vibeos_sec_audit_count(&log, &count) != 0 || count != 0) {
        return -1;
    }
    return 0;
}

static int test_driver_host(void) {
    vibeos_driver_framework_t fw;
    vibeos_devmgr_state_t devmgr;
    vibeos_driver_state_t state;
    if (vibeos_driver_framework_init(&fw) != 0) {
        return -1;
    }
    if (vibeos_devmgr_start(&devmgr) != 0) {
        return -1;
    }
    if (vibeos_driver_host_probe(&fw, &devmgr, 55) != 0) {
        return -1;
    }
    if (fw.count != 1 || devmgr.discovered_devices != 1) {
        return -1;
    }
    if (vibeos_driver_state(&fw, 55, &state) != 0 || state != VIBEOS_DRIVER_LOADED) {
        return -1;
    }
    if (vibeos_driver_unregister(&fw, 55) != 0 || fw.count != 0) {
        return -1;
    }
    return 0;
}

static int test_service_ipc_contract(void) {
    vibeos_service_msg_t msg;
    if (vibeos_service_msg_build(&msg, VIBEOS_SERVICE_SERVICEMGR, VIBEOS_SERVICE_DEVMGR, VIBEOS_SERVICE_MSG_START, 42) != 0) {
        return -1;
    }
    if (vibeos_service_msg_validate(&msg) != 0) {
        return -1;
    }
    msg.msg_type = VIBEOS_SERVICE_MSG_ACK;
    if (vibeos_service_msg_set_reply(&msg, 9, 0) != 0) {
        return -1;
    }
    if (vibeos_service_msg_validate(&msg) != 0) {
        return -1;
    }
    msg.src_service = 99;
    if (vibeos_service_msg_validate(&msg) == 0) {
        return -1;
    }
    return 0;
}

static int test_trap_dispatch(void) {
    vibeos_trap_state_t state;
    vibeos_trap_frame_t frame;
    if (vibeos_trap_state_init(&state) != 0) {
        return -1;
    }
    frame.rip = 0x1000;
    frame.rsp = 0x2000;
    frame.rflags = 0x202;
    frame.error_code = 0;
    frame.cs = 0;
    frame.fault_address = 0;
    frame.vector = 14;
    if (vibeos_trap_dispatch(&state, &frame) != 0) {
        return -1;
    }
    if (state.last_vector != 14 || state.trap_count != 1 || state.class_counts[VIBEOS_TRAP_CLASS_FAULT] != 1) {
        return -1;
    }
    frame.vector = 0x80;
    if (vibeos_trap_dispatch(&state, &frame) != 0) {
        return -1;
    }
    if (vibeos_trap_classify(0x80) != VIBEOS_TRAP_CLASS_SYSCALL) {
        return -1;
    }
    return 0;
}

static int test_trap_fault_decisions(void) {
    vibeos_trap_state_t state;
    vibeos_trap_frame_t frame;
    vibeos_trap_decision_t decision;
    vibeos_log_t log;
    vibeos_log_event_t latest;

    if (vibeos_trap_state_init(&state) != 0 || vibeos_log_init(&log) != 0) {
        return -1;
    }

    memset(&frame, 0, sizeof(frame));
    frame.rip = 0x401000;
    frame.rsp = 0x7fff0000;
    frame.rflags = 0x202;
    frame.cs = VIBEOS_TRAP_X86_USER_CPL;
    frame.fault_address = 0xdeadbeef;
    frame.vector = VIBEOS_TRAP_VECTOR_PAGE_FAULT;

    if (vibeos_trap_dispatch_ex(&state, &frame, &log, 42, &decision) != 0) {
        return -1;
    }
    if (decision.action != VIBEOS_TRAP_ACTION_KILL_CURRENT || decision.user_mode != 1 || decision.current_pid != 42) {
        return -1;
    }
    if (state.last_action != VIBEOS_TRAP_ACTION_KILL_CURRENT || state.action_counts[VIBEOS_TRAP_ACTION_KILL_CURRENT] != 1) {
        return -1;
    }
    if (vibeos_log_latest(&log, &latest) != 0 || latest.level != VIBEOS_LOG_ERROR || strcmp(latest.message, "user_fault_kill_process") != 0) {
        return -1;
    }

    frame.cs = 0;
    frame.vector = VIBEOS_TRAP_VECTOR_GP_FAULT;
    frame.fault_address = 0;
    if (vibeos_trap_dispatch_ex(&state, &frame, &log, 0, &decision) != 0) {
        return -1;
    }
    if (decision.action != VIBEOS_TRAP_ACTION_PANIC || decision.user_mode != 0) {
        return -1;
    }
    if (state.last_action != VIBEOS_TRAP_ACTION_PANIC || state.action_counts[VIBEOS_TRAP_ACTION_PANIC] != 1) {
        return -1;
    }
    if (vibeos_log_latest(&log, &latest) != 0 || latest.level != VIBEOS_LOG_FATAL || strcmp(latest.message, "kernel_fault_panic") != 0) {
        return -1;
    }

    frame.vector = VIBEOS_TRAP_VECTOR_SYSCALL;
    frame.cs = VIBEOS_TRAP_X86_USER_CPL;
    if (vibeos_trap_dispatch_ex(&state, &frame, &log, 42, &decision) != 0) {
        return -1;
    }
    if (decision.action != VIBEOS_TRAP_ACTION_CONTINUE || state.action_counts[VIBEOS_TRAP_ACTION_CONTINUE] != 1) {
        return -1;
    }
    return 0;
}

static int test_trap_debug_resumable(void) {
    vibeos_trap_state_t state;
    vibeos_trap_frame_t frame;
    vibeos_trap_decision_t decision;
    /* #DB (1), #BP (3) and #OF (4) are resumable debug traps: even in kernel
     * mode (cs=0, pid=0) they must yield CONTINUE, not PANIC. They are still
     * FAULT-class for statistics. */
    uint32_t debug_vectors[3] = {1u, 3u, 4u};
    uint32_t i;

    if (vibeos_trap_state_init(&state) != 0) {
        return -1;
    }
    for (i = 0; i < 3u; i++) {
        memset(&frame, 0, sizeof(frame));
        frame.rip = 0x4000500;
        frame.cs = 0; /* kernel CPL */
        frame.vector = debug_vectors[i];
        if (vibeos_trap_dispatch_ex(&state, &frame, 0, 0, &decision) != 0) {
            return -1;
        }
        if (decision.action != VIBEOS_TRAP_ACTION_CONTINUE || decision.user_mode != 0) {
            return -1;
        }
        if (decision.trap_class != VIBEOS_TRAP_CLASS_FAULT) {
            return -1;
        }
    }
    if (state.trap_count != 3 || state.action_counts[VIBEOS_TRAP_ACTION_PANIC] != 0) {
        return -1;
    }
    if (state.action_counts[VIBEOS_TRAP_ACTION_CONTINUE] != 3) {
        return -1;
    }
    return 0;
}
/* test_kernel_trap_fault_handling is gone with vibeos_kernel_dispatch_trap.
 * It drove a wrapper the arch layer never called - faults go through
 * vibeos_trap_dispatch_ex and are killed by hw_fault_kill_current_user - so
 * the test was exercising a path no fault on the machine could take. */

static int test_ipc_handle_transfer(void) {
    vibeos_handle_table_t sender;
    vibeos_handle_table_t receiver;
    uint32_t src_handle = 0;
    uint32_t dst_handle = 0;
    uint32_t rights = 0;
    uint32_t active = 0;
    uint32_t quota = 0;
    uint64_t failures = 0;
    if (vibeos_handle_table_init(&sender) != 0 || vibeos_handle_table_init(&receiver) != 0) {
        return -1;
    }
    if (vibeos_handle_set_quota(&sender, 1) != 0) {
        return -1;
    }
    if (vibeos_handle_alloc(&sender, VIBEOS_HANDLE_RIGHT_READ | VIBEOS_HANDLE_RIGHT_SIGNAL, &src_handle) != 0) {
        return -1;
    }
    if (vibeos_handle_alloc(&sender, VIBEOS_HANDLE_RIGHT_READ, &dst_handle) == 0) {
        return -1;
    }
    if (vibeos_handle_stats(&sender, &active, &quota, &failures) != 0 || active != 1 || quota != 1 || failures < 1) {
        return -1;
    }
    if (vibeos_ipc_transfer_handle(&sender, &receiver, src_handle, VIBEOS_HANDLE_RIGHT_SIGNAL, &dst_handle) != 0) {
        return -1;
    }
    if (vibeos_handle_rights(&receiver, dst_handle, &rights) != 0 || rights != VIBEOS_HANDLE_RIGHT_SIGNAL) {
        return -1;
    }
    if (vibeos_ipc_transfer_handle(&sender, &receiver, src_handle, VIBEOS_HANDLE_RIGHT_WRITE, &dst_handle) == 0) {
        return -1;
    }
    if (vibeos_ipc_transfer_handle(&sender, &receiver, 0xFFFFFFFFu,
                                   VIBEOS_HANDLE_RIGHT_READ, &dst_handle) == 0) {
        return -1;
    }
    return 0;
}

static int test_handle_lifecycle_hooks(void) {
    vibeos_handle_table_t table;
    handle_hook_stats_t stats;
    uint32_t h1 = 0;
    uint32_t h2 = 0;
    uint32_t revoked = 0;
    memset(&stats, 0, sizeof(stats));
    if (vibeos_handle_table_init(&table) != 0) {
        return -1;
    }
    if (vibeos_handle_set_lifecycle_hook(&table, handle_lifecycle_hook, &stats) != 0) {
        return -1;
    }
    if (vibeos_handle_alloc_object(&table, VIBEOS_HANDLE_RIGHT_READ, VIBEOS_OBJECT_PROCESS, 11, &h1) != 0) {
        return -1;
    }
    if (vibeos_handle_set_provenance(&table, h1, 1, h1) != 0) {
        return -1;
    }
    if (vibeos_handle_alloc_object(&table, VIBEOS_HANDLE_RIGHT_SIGNAL, VIBEOS_OBJECT_THREAD, 12, &h2) != 0) {
        return -1;
    }
    if (vibeos_handle_set_provenance(&table, h2, 1, h1) != 0) {
        return -1;
    }
    if (stats.alloc_events != 2 || stats.close_events != 0 || stats.revoke_events != 0) {
        return -1;
    }
    if (vibeos_handle_close(&table, h1) != 0) {
        return -1;
    }
    if (stats.close_events != 1) {
        return -1;
    }
    if (vibeos_handle_revoke_origin(&table, 2, 1, h1, VIBEOS_OBJECT_NONE, 0, &revoked) != 0) {
        return -1;
    }
    if (revoked != 1 || stats.revoke_events != 1) {
        return -1;
    }
    return 0;
}

static int test_cross_process_handle_dup_policy(void) {
    vibeos_process_table_t pt;
    vibeos_handle_table_t *p1_handles = 0;
    uint32_t p1 = 0;
    uint32_t p2 = 0;
    uint32_t p3 = 0;
    uint32_t src_manage_handle = 0;
    uint32_t src_nomgr_handle = 0;
    uint32_t dup_handle = 0;
    uint32_t rights = 0;
    if (vibeos_proc_init(&pt) != 0) {
        return -1;
    }
    if (vibeos_proc_spawn(&pt, 0, &p1) != 0) {
        return -1;
    }
    if (vibeos_proc_spawn(&pt, p1, &p2) != 0) {
        return -1;
    }
    if (vibeos_proc_spawn(&pt, 0, &p3) != 0) {
        return -1;
    }
    if (vibeos_proc_handles(&pt, p1, &p1_handles) != 0) {
        return -1;
    }
    if (vibeos_handle_alloc(p1_handles, VIBEOS_HANDLE_RIGHT_SIGNAL | VIBEOS_HANDLE_RIGHT_MANAGE, &src_manage_handle) != 0) {
        return -1;
    }
    if (vibeos_handle_alloc(p1_handles, VIBEOS_HANDLE_RIGHT_SIGNAL, &src_nomgr_handle) != 0) {
        return -1;
    }
    if (vibeos_proc_duplicate_handle(&pt, p1, p2, src_manage_handle, VIBEOS_HANDLE_RIGHT_SIGNAL, &dup_handle) != 0) {
        return -1;
    }
    if (vibeos_proc_handles(&pt, p2, &p1_handles) != 0) {
        return -1;
    }
    if (vibeos_handle_rights(p1_handles, dup_handle, &rights) != 0 || rights != VIBEOS_HANDLE_RIGHT_SIGNAL) {
        return -1;
    }
    if (vibeos_proc_duplicate_handle(&pt, p1, p3, src_manage_handle, VIBEOS_HANDLE_RIGHT_SIGNAL, &dup_handle) == 0) {
        return -1;
    }
    if (vibeos_proc_duplicate_handle(&pt, p1, p2, src_nomgr_handle, VIBEOS_HANDLE_RIGHT_SIGNAL, &dup_handle) == 0) {
        return -1;
    }
    return 0;
}

static int test_handle_revocation_propagation(void) {
    vibeos_process_table_t pt;
    vibeos_handle_table_t *p1_handles = 0;
    vibeos_handle_table_t *p2_handles = 0;
    uint32_t p1 = 0;
    uint32_t p2 = 0;
    uint32_t src = 0;
    uint32_t dup = 0;
    uint32_t unrelated = 0;
    uint32_t rights = 0;
    if (vibeos_proc_init(&pt) != 0) {
        return -1;
    }
    if (vibeos_proc_spawn(&pt, 0, &p1) != 0) {
        return -1;
    }
    if (vibeos_proc_spawn(&pt, p1, &p2) != 0) {
        return -1;
    }
    if (vibeos_proc_handles(&pt, p1, &p1_handles) != 0 || vibeos_proc_handles(&pt, p2, &p2_handles) != 0) {
        return -1;
    }
    if (vibeos_handle_alloc(p1_handles, VIBEOS_HANDLE_RIGHT_SIGNAL | VIBEOS_HANDLE_RIGHT_MANAGE, &src) != 0) {
        return -1;
    }
    if (vibeos_handle_alloc(p1_handles, VIBEOS_HANDLE_RIGHT_SIGNAL, &unrelated) != 0) {
        return -1;
    }
    if (vibeos_proc_duplicate_handle(&pt, p1, p2, src, VIBEOS_HANDLE_RIGHT_SIGNAL, &dup) != 0) {
        return -1;
    }
    if (vibeos_handle_rights(p2_handles, dup, &rights) != 0 || rights != VIBEOS_HANDLE_RIGHT_SIGNAL) {
        return -1;
    }
    if (vibeos_proc_revoke_handle_lineage(&pt, p1, src) != 0) {
        return -1;
    }
    if (vibeos_handle_rights(p1_handles, src, &rights) == 0) {
        return -1;
    }
    if (vibeos_handle_rights(p2_handles, dup, &rights) == 0) {
        return -1;
    }
    if (vibeos_handle_rights(p1_handles, unrelated, &rights) != 0) {
        return -1;
    }
    return 0;
}

static int test_handle_revocation_scoped(void) {
    vibeos_process_table_t pt;
    vibeos_handle_table_t *p1_handles = 0;
    vibeos_handle_table_t *p2_handles = 0;
    uint32_t p1 = 0;
    uint32_t p2 = 0;
    uint32_t t2 = 0;
    uint32_t src_proc = 0;
    uint32_t src_thread = 0;
    uint32_t dup_proc = 0;
    uint32_t dup_thread = 0;
    uint32_t src_rights = 0;
    uint32_t dup_rights = 0;

    if (vibeos_proc_init(&pt) != 0) {
        return -1;
    }
    if (vibeos_proc_spawn(&pt, 0, &p1) != 0) {
        return -1;
    }
    if (vibeos_proc_spawn(&pt, p1, &p2) != 0) {
        return -1;
    }
    if (vibeos_thread_create(&pt, p2, &t2) != 0) {
        return -1;
    }
    if (vibeos_proc_handles(&pt, p1, &p1_handles) != 0 || vibeos_proc_handles(&pt, p2, &p2_handles) != 0) {
        return -1;
    }
    if (vibeos_proc_bind_process_handle(&pt, p1, p2, VIBEOS_HANDLE_RIGHT_READ | VIBEOS_HANDLE_RIGHT_MANAGE, &src_proc) != 0) {
        return -1;
    }
    if (vibeos_proc_bind_thread_handle(&pt, p1, t2, VIBEOS_HANDLE_RIGHT_READ | VIBEOS_HANDLE_RIGHT_MANAGE, &src_thread) != 0) {
        return -1;
    }
    if (vibeos_proc_duplicate_handle(&pt, p1, p2, src_proc, VIBEOS_HANDLE_RIGHT_READ, &dup_proc) != 0) {
        return -1;
    }
    if (vibeos_proc_duplicate_handle(&pt, p1, p2, src_thread, VIBEOS_HANDLE_RIGHT_READ, &dup_thread) != 0) {
        return -1;
    }
    if (vibeos_proc_revoke_handle_lineage_scoped(&pt, p1, src_proc, VIBEOS_OBJECT_PROCESS, VIBEOS_HANDLE_RIGHT_READ) != 0) {
        return -1;
    }
    if (vibeos_handle_rights(p1_handles, src_proc, &src_rights) == 0) {
        return -1;
    }
    if (vibeos_handle_rights(p2_handles, dup_proc, &dup_rights) == 0) {
        return -1;
    }
    if (vibeos_handle_rights(p1_handles, src_thread, &src_rights) != 0) {
        return -1;
    }
    if (vibeos_handle_rights(p2_handles, dup_thread, &dup_rights) != 0) {
        return -1;
    }
    return 0;
}

static int test_handle_revocation_audit(void) {
    vibeos_process_table_t pt;
    vibeos_handle_table_t *p1_handles = 0;
    vibeos_handle_table_t *p2_handles = 0;
    vibeos_proc_audit_event_t ev0;
    vibeos_proc_audit_event_t ev1;
    uint32_t p1 = 0;
    uint32_t p2 = 0;
    uint32_t src = 0;
    uint32_t dup = 0;
    uint32_t count = 0;
    if (vibeos_proc_init(&pt) != 0) {
        return -1;
    }
    if (vibeos_proc_spawn(&pt, 0, &p1) != 0 || vibeos_proc_spawn(&pt, p1, &p2) != 0) {
        return -1;
    }
    if (vibeos_proc_handles(&pt, p1, &p1_handles) != 0 || vibeos_proc_handles(&pt, p2, &p2_handles) != 0) {
        return -1;
    }
    if (vibeos_handle_alloc(p1_handles, VIBEOS_HANDLE_RIGHT_SIGNAL | VIBEOS_HANDLE_RIGHT_MANAGE, &src) != 0) {
        return -1;
    }
    if (vibeos_proc_duplicate_handle(&pt, p1, p2, src, VIBEOS_HANDLE_RIGHT_SIGNAL, &dup) != 0) {
        return -1;
    }
    if (vibeos_proc_revoke_handle_lineage(&pt, p1, src) != 0) {
        return -1;
    }
    if (vibeos_proc_revoke_handle_lineage_scoped(&pt, p1, src, VIBEOS_OBJECT_PROCESS, VIBEOS_HANDLE_RIGHT_READ) == 0) {
        return -1;
    }
    if (vibeos_proc_audit_count(&pt, &count) != 0 || count != 2) {
        return -1;
    }
    if (vibeos_proc_audit_get(&pt, 0, &ev0) != 0 || vibeos_proc_audit_get(&pt, 1, &ev1) != 0) {
        return -1;
    }
    if (ev0.action != VIBEOS_PROC_AUDIT_REVOKE_LINEAGE || ev0.success != 1 || ev0.revoked_count == 0) {
        return -1;
    }
    if (ev1.action != VIBEOS_PROC_AUDIT_REVOKE_LINEAGE_SCOPED || ev1.success != 0 || ev1.revoked_count != 0) {
        return -1;
    }
    return 0;
}

static int test_process_lifecycle(void) {
    vibeos_process_table_t pt;
    vibeos_process_state_t state;
    vibeos_handle_table_t *handles = 0;
    uint32_t pid = 0;
    uint32_t tid = 0;
    uint32_t h = 0;
    uint32_t rights = 0;
    if (vibeos_proc_init(&pt) != 0) {
        return -1;
    }
    if (vibeos_proc_spawn(&pt, 0, &pid) != 0) {
        return -1;
    }
    if (vibeos_proc_state(&pt, pid, &state) != 0 || state != VIBEOS_PROCESS_STATE_NEW) {
        return -1;
    }
    if (vibeos_thread_create(&pt, pid, &tid) != 0 || tid == 0) {
        return -1;
    }
    if (vibeos_proc_state(&pt, pid, &state) != 0 || state != VIBEOS_PROCESS_STATE_RUNNING) {
        return -1;
    }
    if (vibeos_proc_handles(&pt, pid, &handles) != 0) {
        return -1;
    }
    if (vibeos_handle_alloc(handles, VIBEOS_HANDLE_RIGHT_SIGNAL, &h) != 0) {
        return -1;
    }
    if (vibeos_proc_terminate(&pt, pid) != 0) {
        return -1;
    }
    if (vibeos_proc_state(&pt, pid, &state) != 0 || state != VIBEOS_PROCESS_STATE_TERMINATED) {
        return -1;
    }
    if (vibeos_handle_rights(handles, h, &rights) == 0) {
        return -1;
    }
    return 0;
}

static int test_process_thread_object_handles(void) {
    vibeos_process_table_t pt;
    vibeos_object_type_t type = VIBEOS_OBJECT_NONE;
    uint32_t object_id = 0;
    uint32_t p1 = 0;
    uint32_t p2 = 0;
    uint32_t p3 = 0;
    uint32_t tid2 = 0;
    uint32_t h_proc = 0;
    uint32_t h_thread = 0;
    if (vibeos_proc_init(&pt) != 0) {
        return -1;
    }
    if (vibeos_proc_spawn(&pt, 0, &p1) != 0) {
        return -1;
    }
    if (vibeos_proc_spawn(&pt, p1, &p2) != 0) {
        return -1;
    }
    if (vibeos_proc_spawn(&pt, 0, &p3) != 0) {
        return -1;
    }
    if (vibeos_thread_create(&pt, p2, &tid2) != 0) {
        return -1;
    }
    if (vibeos_proc_bind_process_handle(&pt, p1, p2, VIBEOS_HANDLE_RIGHT_READ, &h_proc) != 0) {
        return -1;
    }
    if (vibeos_proc_resolve_object_handle(&pt, p1, h_proc, &type, &object_id) != 0) {
        return -1;
    }
    if (type != VIBEOS_OBJECT_PROCESS || object_id != p2) {
        return -1;
    }
    if (vibeos_proc_bind_thread_handle(&pt, p1, tid2, VIBEOS_HANDLE_RIGHT_READ, &h_thread) != 0) {
        return -1;
    }
    if (vibeos_proc_resolve_object_handle(&pt, p1, h_thread, &type, &object_id) != 0) {
        return -1;
    }
    if (type != VIBEOS_OBJECT_THREAD || object_id != tid2) {
        return -1;
    }
    if (vibeos_proc_bind_process_handle(&pt, p1, p3, VIBEOS_HANDLE_RIGHT_READ, &h_proc) == 0) {
        return -1;
    }
    return 0;
}

static int test_process_security_tokens(void) {
    vibeos_process_table_t pt;
    vibeos_security_token_t parent_token;
    vibeos_security_token_t child_token;
    vibeos_security_token_t explicit_token;
    vibeos_security_token_t thread_token;
    uint32_t label = 0;
    uint32_t parent = 0;
    uint32_t child = 0;
    uint32_t sibling = 0;
    uint32_t tid = 0;
    if (vibeos_proc_init(&pt) != 0) {
        return -1;
    }
    if (vibeos_proc_spawn(&pt, 0, &parent) != 0) {
        return -1;
    }
    if (vibeos_proc_token_get(&pt, parent, &parent_token) != 0) {
        return -1;
    }
    parent_token.capability_mask = (1u << 4) | (1u << 6);
    if (vibeos_proc_token_set(&pt, parent, &parent_token) != 0) {
        return -1;
    }
    if (vibeos_proc_security_label_set(&pt, parent, 77) != 0) {
        return -1;
    }
    if (vibeos_thread_create(&pt, parent, &tid) != 0) {
        return -1;
    }
    if (vibeos_thread_token_get(&pt, tid, &thread_token) != 0 || thread_token.capability_mask != parent_token.capability_mask) {
        return -1;
    }
    parent_token.capability_mask |= (1u << 9);
    if (vibeos_proc_token_set(&pt, parent, &parent_token) != 0) {
        return -1;
    }
    if (vibeos_thread_token_get(&pt, tid, &thread_token) != 0 || thread_token.capability_mask != parent_token.capability_mask) {
        return -1;
    }
    if (vibeos_proc_spawn(&pt, parent, &child) != 0) {
        return -1;
    }
    if (vibeos_proc_token_get(&pt, child, &child_token) != 0) {
        return -1;
    }
    if (child_token.capability_mask != parent_token.capability_mask) {
        return -1;
    }
    if (vibeos_proc_security_label_get(&pt, child, &label) != 0 || label != 77) {
        return -1;
    }
    if (vibeos_sec_token_init(&explicit_token, 42, 43, (1u << 10)) != 0) {
        return -1;
    }
    if (vibeos_proc_spawn_with_token(&pt, 0, &explicit_token, &sibling) != 0) {
        return -1;
    }
    if (vibeos_proc_token_get(&pt, sibling, &child_token) != 0) {
        return -1;
    }
    if (child_token.uid != 42 || child_token.gid != 43 || child_token.capability_mask != (1u << 10)) {
        return -1;
    }
    return 0;
}

static int test_thread_lifecycle_controls(void) {
    vibeos_process_table_t pt;
    vibeos_thread_state_t state;
    uint32_t owner_pid = 0;
    uint64_t proc_transitions = 0;
    uint64_t thread_transitions = 0;
    uint64_t proc_terms = 0;
    uint64_t thread_exits = 0;
    uint32_t pid = 0;
    uint32_t tid = 0;
    if (vibeos_proc_init(&pt) != 0) {
        return -1;
    }
    if (vibeos_proc_spawn(&pt, 0, &pid) != 0) {
        return -1;
    }
    if (vibeos_thread_create(&pt, pid, &tid) != 0) {
        return -1;
    }
    if (vibeos_thread_state(&pt, tid, &state) != 0 || state != VIBEOS_THREAD_STATE_RUNNABLE) {
        return -1;
    }
    if (vibeos_thread_owner(&pt, tid, &owner_pid) != 0 || owner_pid != pid) {
        return -1;
    }
    if (vibeos_thread_set_state(&pt, tid, VIBEOS_THREAD_STATE_BLOCKED) != 0) {
        return -1;
    }
    if (vibeos_thread_state(&pt, tid, &state) != 0 || state != VIBEOS_THREAD_STATE_BLOCKED) {
        return -1;
    }
    if (vibeos_thread_exit(&pt, tid) != 0) {
        return -1;
    }
    if (vibeos_thread_state(&pt, tid, &state) == 0) {
        return -1;
    }
    if (pt.thread_count != 0) {
        return -1;
    }
    if (vibeos_proc_transition_counters(&pt, &proc_transitions, &thread_transitions, &proc_terms, &thread_exits) != 0) {
        return -1;
    }
    if (proc_transitions != 1 || thread_transitions != 3 || proc_terms != 0 || thread_exits != 1) {
        return -1;
    }
    return 0;
}

static int test_process_wait_state_aggregation(void) {
    vibeos_process_table_t pt;
    vibeos_process_state_t proc_state;
    uint32_t pid = 0;
    uint32_t tid1 = 0;
    uint32_t tid2 = 0;
    uint32_t count = 0;
    uint32_t has_runnable = 0;
    uint32_t fully_blocked = 0;
    if (vibeos_proc_init(&pt) != 0) {
        return -1;
    }
    if (vibeos_proc_spawn(&pt, 0, &pid) != 0) {
        return -1;
    }
    if (vibeos_thread_create(&pt, pid, &tid1) != 0 || vibeos_thread_create(&pt, pid, &tid2) != 0) {
        return -1;
    }
    if (vibeos_proc_state(&pt, pid, &proc_state) != 0 || proc_state != VIBEOS_PROCESS_STATE_RUNNING) {
        return -1;
    }
    if (vibeos_proc_thread_wait_begin(&pt, tid1) != 0) {
        return -1;
    }
    if (vibeos_proc_state(&pt, pid, &proc_state) != 0 || proc_state != VIBEOS_PROCESS_STATE_RUNNING) {
        return -1;
    }
    if (vibeos_proc_thread_wait_begin(&pt, tid2) != 0) {
        return -1;
    }
    if (vibeos_proc_state(&pt, pid, &proc_state) != 0 || proc_state != VIBEOS_PROCESS_STATE_BLOCKED) {
        return -1;
    }
    if (vibeos_proc_thread_count_for_process_in_state(&pt, pid, VIBEOS_THREAD_STATE_BLOCKED, &count) != 0 || count != 2) {
        return -1;
    }
    if (vibeos_proc_process_has_runnable_threads(&pt, pid, &has_runnable) != 0 || has_runnable != 0) {
        return -1;
    }
    if (vibeos_proc_process_fully_blocked(&pt, pid, &fully_blocked) != 0 || fully_blocked != 1) {
        return -1;
    }
    if (vibeos_proc_thread_wait_end(&pt, tid1) != 0) {
        return -1;
    }
    if (vibeos_proc_state(&pt, pid, &proc_state) != 0 || proc_state != VIBEOS_PROCESS_STATE_RUNNING) {
        return -1;
    }
    if (vibeos_proc_thread_count_for_process_in_state(&pt, pid, VIBEOS_THREAD_STATE_RUNNABLE, &count) != 0 || count != 1) {
        return -1;
    }
    if (vibeos_proc_process_has_runnable_threads(&pt, pid, &has_runnable) != 0 || has_runnable != 1) {
        return -1;
    }
    if (vibeos_proc_process_fully_blocked(&pt, pid, &fully_blocked) != 0 || fully_blocked != 0) {
        return -1;
    }
    if (vibeos_proc_thread_wait_end(&pt, tid2) != 0) {
        return -1;
    }
    if (vibeos_proc_thread_count_for_process_in_state(&pt, pid, VIBEOS_THREAD_STATE_RUNNABLE, &count) != 0 || count != 2) {
        return -1;
    }
    return 0;
}

static int test_proc_audit_retention_policy(void) {
    vibeos_process_table_t pt;
    vibeos_handle_table_t *p1_handles = 0;
    vibeos_proc_audit_event_t ev;
    uint32_t p1 = 0;
    uint32_t h = 0;
    uint32_t count = 0;
    uint32_t dropped = 0;
    uint32_t i;
    if (vibeos_proc_init(&pt) != 0) {
        return -1;
    }
    if (vibeos_proc_spawn(&pt, 0, &p1) != 0) {
        return -1;
    }
    if (vibeos_proc_handles(&pt, p1, &p1_handles) != 0) {
        return -1;
    }
    if (vibeos_handle_alloc(p1_handles, VIBEOS_HANDLE_RIGHT_SIGNAL | VIBEOS_HANDLE_RIGHT_MANAGE, &h) != 0) {
        return -1;
    }
    for (i = 0; i < VIBEOS_PROC_AUDIT_CAPACITY + 5; i++) {
        (void)vibeos_proc_revoke_handle_lineage(&pt, p1, h);
    }
    if (vibeos_proc_audit_count(&pt, &count) != 0 || count != VIBEOS_PROC_AUDIT_CAPACITY) {
        return -1;
    }
    if (vibeos_proc_audit_get_dropped(&pt, &dropped) != 0 || dropped != 0) {
        return -1;
    }
    if (vibeos_proc_audit_get(&pt, 0, &ev) != 0 || ev.seq != 6) {
        return -1;
    }

    if (vibeos_proc_init(&pt) != 0) {
        return -1;
    }
    if (vibeos_proc_spawn(&pt, 0, &p1) != 0) {
        return -1;
    }
    if (vibeos_proc_handles(&pt, p1, &p1_handles) != 0) {
        return -1;
    }
    if (vibeos_handle_alloc(p1_handles, VIBEOS_HANDLE_RIGHT_SIGNAL | VIBEOS_HANDLE_RIGHT_MANAGE, &h) != 0) {
        return -1;
    }
    if (vibeos_proc_audit_set_policy(&pt, VIBEOS_PROC_AUDIT_DROP_NEWEST) != 0) {
        return -1;
    }
    for (i = 0; i < VIBEOS_PROC_AUDIT_CAPACITY + 5; i++) {
        (void)vibeos_proc_revoke_handle_lineage(&pt, p1, h);
    }
    if (vibeos_proc_audit_count(&pt, &count) != 0 || count != VIBEOS_PROC_AUDIT_CAPACITY) {
        return -1;
    }
    if (vibeos_proc_audit_get_dropped(&pt, &dropped) != 0 || dropped != 5) {
        return -1;
    }
    if (vibeos_proc_audit_get(&pt, VIBEOS_PROC_AUDIT_CAPACITY - 1, &ev) != 0 || ev.seq != VIBEOS_PROC_AUDIT_CAPACITY) {
        return -1;
    }
    return 0;
}


/* ---- TCP/IP stack (kernel/net/inet.c) ------------------------------------
 *
 * The stack never touches hardware: it is driven entirely through
 * vibeos_inet_input(), the transmit callback and vibeos_inet_poll(). That makes
 * the whole protocol path - checksums, ARP, the TCP state machine - exercisable
 * here, on the same code that runs behind virtio-net on metal.
 */

#define INET_TEST_CAPTURE 16

typedef struct {
    uint8_t frame[INET_TEST_CAPTURE][1600];
    uint32_t len[INET_TEST_CAPTURE];
    uint32_t count;
} inet_capture_t;

static int inet_capture_tx(void *ctx, const void *frame, uint32_t len) {
    inet_capture_t *cap = (inet_capture_t *)ctx;
    if (cap->count < INET_TEST_CAPTURE && len <= sizeof(cap->frame[0])) {
        memcpy(cap->frame[cap->count], frame, len);
        cap->len[cap->count] = len;
        cap->count++;
    }
    return 0;
}

static const uint8_t inet_test_local_mac[6] = {0x52, 0x54, 0x00, 0x11, 0x22, 0x33};
static const uint8_t inet_test_peer_mac[6] = {0x52, 0x54, 0x00, 0xAA, 0xBB, 0xCC};

static void inet_wr16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static void inet_wr32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);  p[3] = (uint8_t)v;
}
static uint16_t inet_rd16(const uint8_t *p) { return (uint16_t)((p[0] << 8) | p[1]); }
static uint32_t inet_rd32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

/* Match the TCP/UDP pseudo-header checksum used by the portable stack. */
static uint16_t inet_l4_checksum(uint32_t src, uint32_t dst, uint8_t proto,
                                 const uint8_t *data, uint32_t len) {
    uint32_t sum = 0;
    uint32_t i;
    uint8_t pseudo[12];

    inet_wr32(pseudo + 0, src);
    inet_wr32(pseudo + 4, dst);
    pseudo[8] = 0;
    pseudo[9] = proto;
    inet_wr16(pseudo + 10, (uint16_t)len);
    for (i = 0; i < sizeof(pseudo); i += 2) {
        sum += ((uint32_t)pseudo[i] << 8) | pseudo[i + 1];
    }
    for (i = 0; i + 1 < len; i += 2) {
        sum += ((uint32_t)data[i] << 8) | data[i + 1];
    }
    if (len & 1u) {
        sum += (uint32_t)data[len - 1u] << 8;
    }
    while (sum >> 16) {
        sum = (sum & 0xFFFFu) + (sum >> 16);
    }
    return (uint16_t)~sum;
}

/* Build an Ethernet + IPv4 frame carrying `payload` and hand it to the stack. */
static void inet_deliver_frag(vibeos_inet_t *net, uint32_t src, uint32_t dst, uint8_t proto,
                              const uint8_t *payload, uint32_t plen, uint16_t frag);

static void inet_deliver(vibeos_inet_t *net, uint32_t src, uint32_t dst, uint8_t proto,
                         const uint8_t *payload, uint32_t plen) {
    inet_deliver_frag(net, src, dst, proto, payload, plen, 0);
}

/* The same, with the IPv4 flags-and-offset word as given. */
static void inet_deliver_frag(vibeos_inet_t *net, uint32_t src, uint32_t dst, uint8_t proto,
                              const uint8_t *payload, uint32_t plen, uint16_t frag) {
    uint8_t f[1600];
    uint8_t *ip = f + 14;
    uint32_t i;

    memcpy(f, inet_test_local_mac, 6);
    memcpy(f + 6, inet_test_peer_mac, 6);
    inet_wr16(f + 12, 0x0800);

    ip[0] = 0x45;
    ip[1] = 0;
    inet_wr16(ip + 2, (uint16_t)(20 + plen));
    inet_wr16(ip + 4, 1);
    inet_wr16(ip + 6, frag);
    ip[8] = 64;
    ip[9] = proto;
    inet_wr16(ip + 10, 0);
    inet_wr32(ip + 12, src);
    inet_wr32(ip + 16, dst);
    inet_wr16(ip + 10, vibeos_inet_checksum(ip, 20));
    for (i = 0; i < plen; i++) {
        ip[20 + i] = payload[i];
    }
    (void)vibeos_inet_input(net, f, 14 + 20 + plen);
}

/* Build a TCP segment towards us and deliver it. */
static uint16_t g_inet_test_window = 4096;   /* what inet_deliver_tcp advertises */
static uint16_t g_inet_test_mss = 1460;      /* what its SYNs say they take; 0 says nothing */

static void inet_deliver_tcp(vibeos_inet_t *net, uint32_t src, uint16_t sport, uint16_t dport,
                             uint32_t seq, uint32_t ack, uint8_t flags,
                             const uint8_t *data, uint32_t dlen) {
    uint8_t seg[600];
    uint8_t opt[8] = {1, 1, 2, 4, 0, 0, 0, 0};   /* two no-ops before it, one end after */
    uint32_t i;

    if ((flags & 0x02) && g_inet_test_mss != 0 && dlen == 0) {
        inet_wr16(opt + 4, g_inet_test_mss);
        data = opt;
        dlen = sizeof(opt);
    }
    inet_wr16(seg + 0, sport);
    inet_wr16(seg + 2, dport);
    inet_wr32(seg + 4, seq);
    inet_wr32(seg + 8, ack);
    seg[12] = data == opt ? 0x70 : 0x50;
    seg[13] = flags;
    inet_wr16(seg + 14, g_inet_test_window);
    inet_wr16(seg + 16, 0);
    inet_wr16(seg + 18, 0);
    for (i = 0; i < dlen; i++) {
        seg[20 + i] = data[i];
    }
    inet_wr16(seg + 16, inet_l4_checksum(src, net->ip, 6, seg, 20 + dlen));
    inet_deliver(net, src, net->ip, 6, seg, 20 + dlen);
}

static void inet_deliver_udp(vibeos_inet_t *net, uint32_t src, uint16_t sport, uint16_t dport,
                             const uint8_t *data, uint32_t dlen) {
    uint8_t seg[600];

    inet_wr16(seg + 0, sport);
    inet_wr16(seg + 2, dport);
    inet_wr16(seg + 4, (uint16_t)(8u + dlen));
    inet_wr16(seg + 6, 0);
    memcpy(seg + 8, data, dlen);
    inet_deliver(net, src, net->ip, 17, seg, 8u + dlen);
}

static void inet_seed_arp(vibeos_inet_t *net);

static int test_inet_checksum(void) {
    /* A header whose checksum field is already correct must sum to zero. */
    uint8_t ip[20];
    memset(ip, 0, sizeof(ip));
    ip[0] = 0x45;
    inet_wr16(ip + 2, 40);
    ip[8] = 64;
    ip[9] = 6;
    inet_wr32(ip + 12, 0x0A00020Fu);
    inet_wr32(ip + 16, 0x0A000202u);
    inet_wr16(ip + 10, vibeos_inet_checksum(ip, 20));
    if (vibeos_inet_checksum(ip, 20) != 0) {
        return -1;
    }
    if (vibeos_inet_parse_ip("10.0.2.15") != 0x0A00020Fu) {
        return -1;
    }
    if (vibeos_inet_parse_ip("10.0.2") != 0 || vibeos_inet_parse_ip("10.0.2.300") != 0) {
        return -1;
    }
    return 0;
}

/* The adapter must answer consistently in both build configurations, so this
 * test is meaningful whether or not the audited dependency is checked out. */
static int test_tls_dependency(void) {
#if defined(VIBEOS_TLS_MBEDTLS)
    /* Built against the dependency: it must be present and new enough. */
    if (!vibeos_tls_runtime_available()) {
        return -1;
    }
    return (vibeos_tls_library_version() >= VIBEOS_TLS_MIN_VERSION) ? 0 : -1;
#else
    /* Built without it: the adapter must say so plainly rather than claim a
     * version it does not have. */
    if (vibeos_tls_runtime_available()) {
        return -1;
    }
    return (vibeos_tls_library_version() == 0u) ? 0 : -1;
#endif
}

static int test_inet_arp_and_icmp(void) {
    static vibeos_inet_t net;
    static inet_capture_t cap;
    uint8_t arp[28];

    memset(&cap, 0, sizeof(cap));
    if (vibeos_inet_init(&net, inet_test_local_mac, inet_capture_tx, &cap) != 0) {
        return -1;
    }
    vibeos_inet_set_addr(&net, 0x0A00020Fu, 0xFFFFFF00u, 0x0A000202u, 0x0A000203u);

    /* An ARP request for our address must produce a reply carrying our MAC. */
    inet_wr16(arp + 0, 1);
    inet_wr16(arp + 2, 0x0800);
    arp[4] = 6;
    arp[5] = 4;
    inet_wr16(arp + 6, 1);
    memcpy(arp + 8, inet_test_peer_mac, 6);
    inet_wr32(arp + 14, 0x0A000202u);
    memset(arp + 18, 0, 6);
    inet_wr32(arp + 24, 0x0A00020Fu);
    {
        uint8_t f[64];
        memcpy(f, inet_test_local_mac, 6);
        memcpy(f + 6, inet_test_peer_mac, 6);
        inet_wr16(f + 12, 0x0806);
        memcpy(f + 14, arp, 28);
        if (vibeos_inet_input(&net, f, 14 + 28) != 0) {
            return -1;
        }
    }
    if (cap.count != 1 || inet_rd16(cap.frame[0] + 12) != 0x0806) {
        return -1;
    }
    if (inet_rd16(cap.frame[0] + 14 + 6) != 2) {          /* opcode = reply */
        return -1;
    }
    if (memcmp(cap.frame[0] + 14 + 8, inet_test_local_mac, 6) != 0) {
        return -1;
    }

    /* An ICMP echo request must be answered, using the ARP entry just learned
     * (so no further ARP traffic is generated). */
    cap.count = 0;
    {
        uint8_t icmp[16];
        memset(icmp, 0, sizeof(icmp));
        icmp[0] = 8;
        inet_wr16(icmp + 4, 0x1234);
        inet_wr16(icmp + 6, 1);
        inet_wr16(icmp + 2, vibeos_inet_checksum(icmp, sizeof(icmp)));
        inet_deliver(&net, 0x0A000202u, 0x0A00020Fu, 1, icmp, sizeof(icmp));
    }
    if (cap.count != 1) {
        return -1;
    }
    if (cap.frame[0][14 + 9] != 1 || cap.frame[0][14 + 20] != 0) {   /* ICMP echo reply */
        return -1;
    }
    if (vibeos_inet_checksum(cap.frame[0] + 14, 20) != 0) {          /* valid IP header */
        return -1;
    }
    /* M-281: the identification is not one counter for every destination.
     * A reply to another peer (through the gateway, whose address is known)
     * does not carry the next number after the first reply's. */
    {
        uint16_t id1 = inet_rd16(cap.frame[0] + 14 + 4), id2;
        uint8_t icmp[16];

        cap.count = 0;
        memset(icmp, 0, sizeof(icmp));
        icmp[0] = 8;
        inet_wr16(icmp + 4, 0x1234);
        inet_wr16(icmp + 6, 3);
        inet_wr16(icmp + 2, vibeos_inet_checksum(icmp, sizeof(icmp)));
        inet_deliver(&net, 0x08080808u, 0x0A00020Fu, 1, icmp, sizeof(icmp));
        if (cap.count != 1) {
            return -1;
        }
        id2 = inet_rd16(cap.frame[0] + 14 + 4);
        if ((uint16_t)(id2 - id1) == 1u) {
            return -1;
        }
        /* cap.count stays 1: the broadcast check below counts on it. */
    }
    /* M-281: a request from a source no host can have is a martian, and goes
     * unanswered - a multicast group, this network's broadcast, our own
     * address, 0.0.0.0. */
    {
        static const uint32_t martian[] = {0xE0000001u, 0x0A0002FFu, 0x0A00020Fu, 0x00000000u};
        uint32_t k;

        for (k = 0; k < sizeof(martian) / sizeof(martian[0]); k++) {
            uint8_t icmp[16];
            uint64_t dropped = net.rx_dropped;

            memset(icmp, 0, sizeof(icmp));
            icmp[0] = 8;
            inet_wr16(icmp + 4, 0x1234);
            inet_wr16(icmp + 6, 4);
            inet_wr16(icmp + 2, vibeos_inet_checksum(icmp, sizeof(icmp)));
            inet_deliver(&net, martian[k], 0x0A00020Fu, 1, icmp, sizeof(icmp));
            /* Dropped at the door, counted: a reply to our own address would
             * go round the loopback and never reach the capture. */
            if (cap.count != 1 || net.rx_dropped != dropped + 1u) {
                return -1;
            }
        }
    }
    /* The same request to the limited broadcast goes unanswered (M-182). */
    {
        uint8_t icmp[16];
        memset(icmp, 0, sizeof(icmp));
        icmp[0] = 8;
        inet_wr16(icmp + 4, 0x1234);
        inet_wr16(icmp + 6, 2);
        inet_wr16(icmp + 2, vibeos_inet_checksum(icmp, sizeof(icmp)));
        inet_deliver(&net, 0x0A000202u, 0xFFFFFFFFu, 1, icmp, sizeof(icmp));
    }
    if (cap.count != 1) {
        return -1;
    }
    /* Datagrams to a neighbour not yet known wait for its ARP reply and then
     * go, in order (M-274): refused, a resolver's first question was lost. */
    if (vibeos_inet_init(&net, inet_test_local_mac, inet_capture_tx, &cap) != 0) {
        return -1;
    }
    vibeos_inet_set_addr(&net, 0x0A00020Fu, 0xFFFFFF00u, 0x0A000202u, 0x08080808u);
    vibeos_inet_poll(&net, 1000);
    cap.count = 0;
    {
        int s = vibeos_inet_socket(&net, VIBEOS_INET_SOCK_UDP);
        uint8_t f[64];

        if (vibeos_inet_sendto(&net, s, "one", 3, 0x08080808u, 53) != 3 ||
            vibeos_inet_sendto(&net, s, "two", 3, 0x08080808u, 53) != 3 ||
            cap.count != 2 || inet_rd16(cap.frame[0] + 12) != 0x0806 ||
            inet_rd16(cap.frame[1] + 12) != 0x0806) {
            return -1;
        }
        inet_wr16(arp + 6, 2);                               /* the gateway's reply */
        memcpy(arp + 18, inet_test_local_mac, 6);
        memcpy(f, inet_test_local_mac, 6);
        memcpy(f + 6, inet_test_peer_mac, 6);
        inet_wr16(f + 12, 0x0806);
        memcpy(f + 14, arp, 28);
        (void)vibeos_inet_input(&net, f, 14 + 28);
        if (cap.count != 4 || inet_rd16(cap.frame[2] + 12) != 0x0800 ||
            memcmp(cap.frame[2], inet_test_peer_mac, 6) != 0 ||
            memcmp(cap.frame[2] + 14 + 28, "one", 3) != 0 ||
            memcmp(cap.frame[3] + 14 + 28, "two", 3) != 0 ||
            vibeos_inet_checksum(cap.frame[2] + 14, 20) != 0) {
            return -1;
        }
        (void)vibeos_inet_input(&net, f, 14 + 28);           /* and each goes once */
        if (cap.count != 4) {
            return -1;
        }
    }
    return 0;
}

/* A request for this host from `ip` teaches the cache that neighbour. */
static void inet_arp_learn(vibeos_inet_t *net, uint32_t ip) {
    uint8_t f[14 + 28];

    memset(f, 0, sizeof(f));
    memcpy(f, inet_test_local_mac, 6);
    memcpy(f + 6, inet_test_peer_mac, 6);
    inet_wr16(f + 12, 0x0806);
    inet_wr16(f + 14 + 0, 1);
    inet_wr16(f + 14 + 2, 0x0800);
    f[14 + 4] = 6;
    f[14 + 5] = 4;
    inet_wr16(f + 14 + 6, 1);
    memcpy(f + 14 + 8, inet_test_peer_mac, 6);
    inet_wr32(f + 14 + 14, ip);
    inet_wr32(f + 14 + 24, 0x0A00020Fu);
    (void)vibeos_inet_input(net, f, sizeof(f));
}

/* A full cache evicts what expires first, never the gateway (M-278): it
 * evicted slot 0, and a LAN that sent requests from nine addresses could make
 * that the gateway, so the next datagram out waited for an ARP reply that the
 * same host could keep from arriving. */
static int test_inet_arp_keeps_gateway(void) {
    static vibeos_inet_t net;
    static inet_capture_t cap;
    uint32_t k;
    int s;

    memset(&cap, 0, sizeof(cap));
    if (vibeos_inet_init(&net, inet_test_local_mac, inet_capture_tx, &cap) != 0) {
        return -1;
    }
    vibeos_inet_set_addr(&net, 0x0A00020Fu, 0xFFFFFF00u, 0x0A000202u, 0x08080808u);
    vibeos_inet_poll(&net, 1000);
    /* Seven neighbours, then the gateway as the eighth: slot 0 is the last
     * the cache fills. */
    for (k = 0; k < 7u; k++) {
        inet_arp_learn(&net, 0x0A000264u + k);
    }
    inet_arp_learn(&net, 0x0A000202u);
    vibeos_inet_poll(&net, 2000);
    inet_arp_learn(&net, 0x0A0002C8u);
    inet_arp_learn(&net, 0x0A0002C9u);

    s = vibeos_inet_socket(&net, VIBEOS_INET_SOCK_UDP);
    cap.count = 0;
    if (s < 0 || vibeos_inet_sendto(&net, s, "x", 1, 0x08080808u, 53) != 1) {
        return -1;
    }
    /* Known gateway: the datagram goes out as IP, to its MAC. An evicted one
     * sends an ARP request and holds the datagram. */
    if (cap.count != 1 || inet_rd16(cap.frame[0] + 12) != 0x0800 ||
        memcmp(cap.frame[0], inet_test_peer_mac, 6) != 0) {
        return -1;
    }
    return 0;
}

static int test_inet_udp(void) {
    static vibeos_inet_t net;
    static inet_capture_t cap;
    int s;
    uint8_t buf[64];
    uint32_t from_ip = 0;
    uint16_t from_port = 0;

    memset(&cap, 0, sizeof(cap));
    if (vibeos_inet_init(&net, inet_test_local_mac, inet_capture_tx, &cap) != 0) {
        return -1;
    }
    vibeos_inet_set_addr(&net, 0x0A00020Fu, 0xFFFFFF00u, 0x0A000202u, 0x0A000203u);

    s = vibeos_inet_socket(&net, VIBEOS_INET_SOCK_UDP);
    if (s < 0 || vibeos_inet_bind(&net, s, 4242) != 0) {
        return -1;
    }

    /* Nothing received yet. */
    if (vibeos_inet_recvfrom(&net, s, buf, sizeof(buf), &from_ip, &from_port) !=
        -VIBEOS_INET_EAGAIN) {
        return -1;
    }

    {
        uint8_t udp[8 + 5];
        inet_wr16(udp + 0, 9999);
        inet_wr16(udp + 2, 4242);
        inet_wr16(udp + 4, 8 + 5);
        inet_wr16(udp + 6, 0);
        memcpy(udp + 8, "hello", 5);
        inet_deliver(&net, 0x0A000202u, 0x0A00020Fu, 17, udp, sizeof(udp));
    }
    if (vibeos_inet_recvfrom(&net, s, buf, sizeof(buf), &from_ip, &from_port) != 5) {
        return -1;
    }
    if (memcmp(buf, "hello", 5) != 0 || from_ip != 0x0A000202u || from_port != 9999) {
        return -1;
    }

    /* Sending needs ARP first: the datagram is taken and waits behind a
     * request. This test held the refusal M-274 is about. */
    cap.count = 0;
    if (vibeos_inet_sendto(&net, s, "pong", 4, 0x0A000202u, 9999) != 4) {
        return -1;
    }
    if (cap.count != 1 || inet_rd16(cap.frame[0] + 12) != 0x0806) {
        return -1;   /* an ARP request, not the datagram */
    }
    return 0;
}

static int test_inet_dhcp_and_dns(void) {
    static vibeos_inet_t net;
    static inet_capture_t cap;
    uint8_t offer[300];
    uint8_t ack[300];
    uint8_t dns[96];
    uint32_t o;
    uint32_t answer_ip = 0xC0000201u;

    memset(&cap, 0, sizeof(cap));
    if (vibeos_inet_init(&net, inet_test_local_mac, inet_capture_tx, &cap) != 0 ||
        vibeos_inet_dhcp_start(&net) != 0 || cap.count != 1u) {
        return -1;
    }

    memset(offer, 0, sizeof(offer));
    offer[0] = 2; offer[1] = 1; offer[2] = 6;
    inet_wr32(offer + 4, net.dhcp_xid);
    memcpy(offer + 28, inet_test_local_mac, 6);   /* chaddr: this client */
    inet_wr32(offer + 16, 0x0A00020Fu);
    inet_wr32(offer + 236, 0x63825363u);
    o = 240;
    offer[o++] = 53; offer[o++] = 1; offer[o++] = 2;
    offer[o++] = 54; offer[o++] = 4; inet_wr32(offer + o, 0x0A000202u); o += 4;
    offer[o++] = 255;
    inet_deliver_udp(&net, 0x0A000202u, 67, 68, offer, o);
    if (net.dhcp_state != 2u || cap.count < 2u) {
        return -1;
    }

    memset(ack, 0, sizeof(ack));
    ack[0] = 2; ack[1] = 1; ack[2] = 6;
    inet_wr32(ack + 4, net.dhcp_xid);
    memcpy(ack + 28, inet_test_local_mac, 6);
    inet_wr32(ack + 16, 0x0A00020Fu);
    inet_wr32(ack + 236, 0x63825363u);
    o = 240;
    ack[o++] = 53; ack[o++] = 1; ack[o++] = 5;
    ack[o++] = 1; ack[o++] = 4; inet_wr32(ack + o, 0xFFFFFF00u); o += 4;
    ack[o++] = 3; ack[o++] = 4; inet_wr32(ack + o, 0x0A000202u); o += 4;
    ack[o++] = 6; ack[o++] = 4; inet_wr32(ack + o, 0x0A000203u); o += 4;
    /* RFC 2131 requires the server identifier in an ACK; this test omitted it,
     * which only worked because the client did not check whose ACK it was. */
    ack[o++] = 54; ack[o++] = 4; inet_wr32(ack + o, 0x0A000202u); o += 4;
    ack[o++] = 255;
    inet_deliver_udp(&net, 0x0A000202u, 67, 68, ack, o);
    if (!vibeos_inet_dhcp_bound(&net) || net.ip != 0x0A00020Fu || net.dns != 0x0A000203u) {
        return -1;
    }

    inet_seed_arp(&net);
    if (vibeos_inet_resolve(&net, "example.test") != 0) {
        return -1;
    }
    memset(dns, 0, sizeof(dns));
    inet_wr16(dns + 0, net.dns_id);
    inet_wr16(dns + 2, 0x8180u);
    inet_wr16(dns + 4, 1);
    inet_wr16(dns + 6, 1);
    o = 12;
    dns[o++] = 7; memcpy(dns + o, "example", 7); o += 7;
    dns[o++] = 4; memcpy(dns + o, "test", 4); o += 4;
    dns[o++] = 0;
    inet_wr16(dns + o, 1); o += 2;
    inet_wr16(dns + o, 1); o += 2;
    dns[o++] = 0xC0; dns[o++] = 0x0C;
    inet_wr16(dns + o, 1); o += 2;
    inet_wr16(dns + o, 1); o += 2;
    inet_wr32(dns + o, 60); o += 4;
    inet_wr16(dns + o, 4); o += 2;
    inet_wr32(dns + o, answer_ip); o += 4;
    inet_deliver_udp(&net, net.dns, 53, net.dns_port, dns, o);
    if (vibeos_inet_resolve_result(&net, &answer_ip) != 0 || answer_ip != 0xC0000201u) {
        return -1;
    }
    {
        uint32_t frames_before = cap.count;
        if (vibeos_inet_resolve(&net, "example.test") != 0 || cap.count != frames_before ||
            vibeos_inet_resolve_result(&net, &answer_ip) != 0 || answer_ip != 0xC0000201u) {
            return -1;
        }
    }
    return 0;
}

static int test_inet_l4_checksum_rejection(void) {
    static vibeos_inet_t net;
    static inet_capture_t cap;
    uint8_t tcp[20];
    uint8_t udp[8];
    uint8_t out[8];
    uint64_t dropped;
    int sock;

    memset(&cap, 0, sizeof(cap));
    if (vibeos_inet_init(&net, inet_test_local_mac, inet_capture_tx, &cap) != 0) {
        return -1;
    }
    vibeos_inet_set_addr(&net, 0x0A00020Fu, 0xFFFFFF00u, 0x0A000202u, 0x0A000203u);
    sock = vibeos_inet_socket(&net, VIBEOS_INET_SOCK_UDP);
    if (sock < 0 || vibeos_inet_bind(&net, sock, 4242) != 0) {
        return -1;
    }

    dropped = net.rx_dropped;
    inet_wr16(udp + 0, 9999);
    inet_wr16(udp + 2, 4242);
    inet_wr16(udp + 4, sizeof(udp));
    inet_wr16(udp + 6, 0x1234); /* Invalid non-zero checksum. */
    inet_deliver(&net, 0x0A000202u, net.ip, 17, udp, sizeof(udp));
    if (net.rx_dropped != dropped + 1u ||
        vibeos_inet_recvfrom(&net, sock, out, sizeof(out), 0, 0) != -VIBEOS_INET_EAGAIN) {
        return -1;
    }

    memset(tcp, 0, sizeof(tcp));
    inet_wr16(tcp + 0, 80);
    inet_wr16(tcp + 2, 4243);
    tcp[12] = 0x50;
    tcp[13] = 0x10;
    inet_wr16(tcp + 14, 4096);
    inet_wr16(tcp + 16, 0x1234); /* Invalid mandatory TCP checksum. */
    inet_deliver(&net, 0x0A000202u, net.ip, 6, tcp, sizeof(tcp));
    if (net.rx_dropped != dropped + 2u) {
        return -1;
    }
    return 0;
}

static int test_network_route_and_firewall_policy(void) {
    vibeos_net_policy_t policy;
    vibeos_net_route_t route;

    if (vibeos_net_policy_init(&policy) != 0) {
        return -1;
    }
    if (vibeos_net_route_add(&policy, 0u, 0u, 0x0A000202u, 1u, 100u) != 0 ||
        vibeos_net_route_add(&policy, 0x0A000000u, 8u, 0u, 1u, 50u) != 0 ||
        vibeos_net_route_add(&policy, 0x0A000200u, 24u, 0u, 1u, 10u) != 0) {
        return -1;
    }
    if (vibeos_net_route_lookup(&policy, 0x0A00020Fu, &route) != 0 || route.prefix_len != 24u ||
        vibeos_net_route_lookup(&policy, 0xC0000201u, &route) != 0 || route.prefix_len != 0u) {
        return -1;
    }

    /* Ingress is deny-by-default; an allowed egress flow permits its reply. */
    if (vibeos_net_policy_check(&policy, VIBEOS_NET_DIR_INGRESS, VIBEOS_NET_PROTO_TCP,
                                0x0A00020Fu, 8080u, 0x0A000202u, 40000u, 1u) != 0 ||
        policy.denied_packets != 1u) {
        return -1;
    }
    if (vibeos_net_rule_add(&policy, 1u, VIBEOS_NET_DIR_EGRESS, VIBEOS_NET_PROTO_TCP,
                            40000u, 8080u, 0x0A000200u, 24u) != 0 ||
        vibeos_net_policy_check(&policy, VIBEOS_NET_DIR_EGRESS, VIBEOS_NET_PROTO_TCP,
                                0x0A00020Fu, 40000u, 0x0A000202u, 8080u, 2u) != 1 ||
        vibeos_net_policy_check(&policy, VIBEOS_NET_DIR_INGRESS, VIBEOS_NET_PROTO_TCP,
                                0x0A00020Fu, 40000u, 0x0A000202u, 8080u, 3u) != 1) {
        return -1;
    }
    if (vibeos_net_policy_check(&policy, VIBEOS_NET_DIR_EGRESS, VIBEOS_NET_PROTO_UDP,
                                0x0A00020Fu, 40000u, 0xC0000201u, 53u, 4u) != 0) {
        return -1;
    }
    if (vibeos_net_policy_expire_flows(&policy, 60003u, 60000u) != 1 ||
        vibeos_net_policy_check(&policy, VIBEOS_NET_DIR_INGRESS, VIBEOS_NET_PROTO_TCP,
                                0x0A00020Fu, 40000u, 0x0A000202u, 8080u, 60004u) != 0) {
        return -1;
    }
    /* #281: a second packet of a tracked flow takes no new room, and with
     * every room taken a new flow is refused rather than sent untracked.
     * The rule does not look at the local address, so each local address
     * is a flow of its own. */
    {
        uint32_t k, before;

        for (k = 0; k < VIBEOS_NET_MAX_FLOWS; k++) {
            if (vibeos_net_policy_check(&policy, VIBEOS_NET_DIR_EGRESS, VIBEOS_NET_PROTO_TCP,
                                        0x0A000300u + k, 40000u, 0x0A000202u, 8080u, 70000u) != 1) {
                return -1;
            }
        }
        before = policy.flow_count;
        if (before != VIBEOS_NET_MAX_FLOWS ||
            vibeos_net_policy_check(&policy, VIBEOS_NET_DIR_EGRESS, VIBEOS_NET_PROTO_TCP,
                                    0x0A000300u, 40000u, 0x0A000202u, 8080u, 70001u) != 1 ||
            policy.flow_count != before) {
            return -1;
        }
        before = policy.denied_packets;
        if (vibeos_net_policy_check(&policy, VIBEOS_NET_DIR_EGRESS, VIBEOS_NET_PROTO_TCP,
                                    0x0A0004FFu, 40000u, 0x0A000202u, 8080u, 70002u) != 0 ||
            policy.denied_packets != before + 1u) {
            return -1;
        }
        (void)vibeos_net_policy_expire_flows(&policy, 200000u, 1u);
    }
    if (vibeos_net_rule_remove(&policy, 0u) != 0 || policy.rule_count != 0u ||
        vibeos_net_route_remove(&policy, 2u) != 0 || policy.route_count != 2u ||
        vibeos_net_route_lookup(&policy, 0x0A00020Fu, &route) != 0 || route.prefix_len != 8u) {
        return -1;
    }
    return 0;
}

static void inet_seed_arp(vibeos_inet_t *net);

static int test_network_policy_data_path(void) {
    vibeos_inet_t net;
    vibeos_net_policy_t policy;
    vibeos_inet_t allowed_net;
    vibeos_net_policy_t allowed_policy;
    inet_capture_t cap;
    inet_capture_t allowed_cap;
    uint8_t udp[8 + 2];
    int sock;
    uint32_t owner_pid = 0;
    uint64_t denied;

    memset(&cap, 0, sizeof(cap));
    if (vibeos_net_policy_init(&policy) != 0 ||
        vibeos_inet_init(&net, inet_test_local_mac, inet_capture_tx, &cap) != 0) {
        return -1;
    }
    vibeos_inet_set_addr(&net, 0x0A00020Fu, 0xFFFFFF00u, 0x0A000202u, 0x0A000203u);
    vibeos_inet_set_policy(&net, &policy);
    if (vibeos_net_route_add(&policy, 0x0A000200u, 24u, 0u, 1u, 1u) != 0 ||
        vibeos_net_rule_add(&policy, 1u, VIBEOS_NET_DIR_EGRESS, VIBEOS_NET_PROTO_UDP,
                             0u, 0u, 0x0A000200u, 24u) != 0) {
        return -1;
    }
    denied = policy.denied_packets;
    memset(udp, 0, sizeof(udp));
    inet_wr16(udp + 0, 9999u);
    inet_wr16(udp + 2, 4242u);
    inet_wr16(udp + 4, sizeof(udp));
    inet_deliver(&net, 0x0A000202u, net.ip, 17, udp, sizeof(udp));
    if (policy.denied_packets <= denied) {
        return -1;
    }

    memset(&allowed_cap, 0, sizeof(allowed_cap));
    if (vibeos_net_policy_init(&allowed_policy) != 0 ||
        vibeos_inet_init(&allowed_net, inet_test_local_mac, inet_capture_tx, &allowed_cap) != 0) {
        return -1;
    }
    vibeos_inet_set_addr(&allowed_net, 0x0A00020Fu, 0xFFFFFF00u, 0x0A000202u, 0x0A000203u);
    vibeos_inet_set_policy(&allowed_net, &allowed_policy);
    if (vibeos_net_route_add(&allowed_policy, 0x0A000200u, 24u, 0u, 1u, 1u) != 0 ||
        vibeos_net_rule_add(&allowed_policy, 1u, VIBEOS_NET_DIR_EGRESS, VIBEOS_NET_PROTO_UDP,
                            4242u, 9999u, 0x0A000200u, 24u) != 0) {
        return -1;
    }
    inet_seed_arp(&allowed_net);
    sock = vibeos_inet_socket(&allowed_net, VIBEOS_INET_SOCK_UDP);
    if (sock < 0 || vibeos_inet_bind(&allowed_net, sock, 4242u) != 0 ||
        vibeos_inet_socket_set_owner(&allowed_net, sock, 42u) != 0 ||
        vibeos_inet_socket_owner(&allowed_net, sock, &owner_pid) != 0 || owner_pid != 42u ||
        vibeos_inet_sendto(&allowed_net, sock, "ok", 2u, 0x0A000202u, 9999u) != 2) {
        return -1;
    }
    return 0;
}

/* Teach a stack the peer's MAC, so a test is not held up by ARP.
 *
 * A request from the gateway asking for this host, rather than a reply nobody
 * asked for: since M-008 an unsolicited reply does not enter the cache, and a
 * request addressed to us is the legitimate way to learn a neighbour unasked.
 * The stack answers it; callers reset the capture afterwards. */
static void inet_seed_arp(vibeos_inet_t *net) {
    uint8_t arp[28];
    uint8_t f[64];
    inet_wr16(arp + 0, 1);
    inet_wr16(arp + 2, 0x0800);
    arp[4] = 6;
    arp[5] = 4;
    inet_wr16(arp + 6, 1);                    /* request, for us */
    memcpy(arp + 8, inet_test_peer_mac, 6);
    inet_wr32(arp + 14, 0x0A000202u);
    memcpy(arp + 18, inet_test_local_mac, 6);
    inet_wr32(arp + 24, 0x0A00020Fu);
    memcpy(f, inet_test_local_mac, 6);
    memcpy(f + 6, inet_test_peer_mac, 6);
    inet_wr16(f + 12, 0x0806);
    memcpy(f + 14, arp, 28);
    (void)vibeos_inet_input(net, f, 14 + 28);
}


/* Deliver a BOOTP reply (DHCP OFFER/ACK/NAK) carrying the stack's own xid. */
static void inet_deliver_dhcp(vibeos_inet_t *net, uint8_t msg_type,
                              uint32_t yiaddr, uint32_t lease_secs) {
    uint8_t body[300];
    uint32_t o;
    uint32_t i;

    for (i = 0; i < sizeof(body); i++) {
        body[i] = 0;
    }
    body[0] = 2;                       /* BOOTREPLY                       */
    body[1] = 1;
    body[2] = 6;
    inet_wr32(body + 4, net->dhcp_xid);
    memcpy(body + 28, net->mac, 6);    /* chaddr: the client being answered */
    inet_wr32(body + 16, yiaddr);      /* yiaddr                          */
    inet_wr32(body + 236, 0x63825363u);/* magic cookie                    */

    o = 240u;
    body[o++] = 53; body[o++] = 1; body[o++] = msg_type;
    body[o++] = 1;  body[o++] = 4; inet_wr32(body + o, 0xFFFFFF00u); o += 4u;
    body[o++] = 3;  body[o++] = 4; inet_wr32(body + o, 0x0A000202u); o += 4u;
    body[o++] = 6;  body[o++] = 4; inet_wr32(body + o, 0x0A000203u); o += 4u;
    body[o++] = 54; body[o++] = 4; inet_wr32(body + o, 0x0A000202u); o += 4u;
    if (lease_secs) {
        body[o++] = 51; body[o++] = 4; inet_wr32(body + o, lease_secs); o += 4u;
    }
    body[o++] = 255;

    {
        uint8_t udp[600];
        uint32_t k;
        inet_wr16(udp + 0, 67);
        inet_wr16(udp + 2, 68);
        inet_wr16(udp + 4, (uint16_t)(8u + o));
        inet_wr16(udp + 6, 0);
        for (k = 0; k < o; k++) {
            udp[8 + k] = body[k];
        }
        inet_deliver(net, 0x0A000202u, 0xFFFFFFFFu, 17, udp, 8u + o);
    }
}

static int test_inet_tcp_connection(void) {
    static vibeos_inet_t net;
    static inet_capture_t cap;
    int s;
    uint32_t our_isn;
    uint32_t peer_isn = 0x50000000u;
    uint16_t our_port;
    uint8_t buf[64];

    memset(&cap, 0, sizeof(cap));
    if (vibeos_inet_init(&net, inet_test_local_mac, inet_capture_tx, &cap) != 0) {
        return -1;
    }
    vibeos_inet_set_addr(&net, 0x0A00020Fu, 0xFFFFFF00u, 0x0A000202u, 0x0A000203u);
    inet_seed_arp(&net);

    s = vibeos_inet_socket(&net, VIBEOS_INET_SOCK_TCP);
    if (s < 0) {
        return -1;
    }

    /* connect() emits a SYN. */
    cap.count = 0;
    if (vibeos_inet_connect(&net, s, 0x0A000202u, 80) != 0) {
        return -1;
    }
    if (cap.count != 1) {
        return -1;
    }
    if ((cap.frame[0][14 + 20 + 13] & 0x02) == 0) {         /* SYN set */
        return -1;
    }
    our_isn = inet_rd32(cap.frame[0] + 14 + 20 + 4);
    our_port = inet_rd16(cap.frame[0] + 14 + 20 + 0);
    if (vibeos_inet_socket_state(&net, s) != VIBEOS_TCP_SYN_SENT) {
        return -1;
    }

    /* SYN|ACK completes the handshake and must be acknowledged. */
    cap.count = 0;
    inet_deliver_tcp(&net, 0x0A000202u, 80, our_port, peer_isn, our_isn + 1, 0x12, 0, 0);
    if (vibeos_inet_socket_state(&net, s) != VIBEOS_TCP_ESTABLISHED) {
        return -1;
    }
    if (cap.count < 1 || (cap.frame[0][14 + 20 + 13] & 0x10) == 0) {
        return -1;   /* the ACK that finishes the three-way handshake */
    }

    /* Sending queues data and puts it on the wire with the right sequence. */
    cap.count = 0;
    if (vibeos_inet_send(&net, s, "GET /\n", 6) != 6) {
        return -1;
    }
    if (cap.count != 1) {
        return -1;
    }
    if (inet_rd32(cap.frame[0] + 14 + 20 + 4) != our_isn + 1) {
        return -1;
    }
    if (memcmp(cap.frame[0] + 14 + 20 + 20, "GET /\n", 6) != 0) {
        return -1;
    }

    /* Unacknowledged data must be retransmitted once the timer expires. */
    cap.count = 0;
    vibeos_inet_poll(&net, 10000);
    if (cap.count == 0 || net.tcp_retransmits == 0) {
        return -1;
    }

    /* The peer acknowledges, then sends data of its own. */
    inet_deliver_tcp(&net, 0x0A000202u, 80, our_port, peer_isn + 1, our_isn + 7, 0x10, 0, 0);
    cap.count = 0;
    inet_deliver_tcp(&net, 0x0A000202u, 80, our_port, peer_isn + 1, our_isn + 7, 0x18,
                     (const uint8_t *)"OK\n", 3);
    if (vibeos_inet_recv(&net, s, buf, sizeof(buf)) != 3 || memcmp(buf, "OK\n", 3) != 0) {
        return -1;
    }
    if (cap.count == 0) {
        return -1;   /* received data must be acknowledged */
    }

    /* A FIN from the peer moves us to CLOSE_WAIT and ends the stream. */
    inet_deliver_tcp(&net, 0x0A000202u, 80, our_port, peer_isn + 4, our_isn + 7, 0x11, 0, 0);
    if (vibeos_inet_socket_state(&net, s) != VIBEOS_TCP_CLOSE_WAIT) {
        return -1;
    }
    if (vibeos_inet_recv(&net, s, buf, sizeof(buf)) != 0) {
        return -1;   /* orderly shutdown reads as end of stream */
    }

    /* Closing sends our FIN and waits for the last acknowledgement. */
    cap.count = 0;
    if (vibeos_inet_close(&net, s) != 0) {
        return -1;
    }
    if (cap.count != 1 || (cap.frame[0][14 + 20 + 13] & 0x01) == 0) {
        return -1;
    }
    if (vibeos_inet_socket_state(&net, s) != VIBEOS_TCP_LAST_ACK) {
        return -1;
    }
    return 0;
}

static int test_inet_tcp_listen_accept(void) {
    static vibeos_inet_t net;
    static inet_capture_t cap;
    int srv, conn;
    uint32_t child_isn;

    memset(&cap, 0, sizeof(cap));
    if (vibeos_inet_init(&net, inet_test_local_mac, inet_capture_tx, &cap) != 0) {
        return -1;
    }
    vibeos_inet_set_addr(&net, 0x0A00020Fu, 0xFFFFFF00u, 0x0A000202u, 0x0A000203u);
    inet_seed_arp(&net);

    srv = vibeos_inet_socket(&net, VIBEOS_INET_SOCK_TCP);
    if (srv < 0 || vibeos_inet_bind(&net, srv, 8080) != 0) {
        return -1;
    }
    if (vibeos_inet_listen(&net, srv) != 0) {
        return -1;
    }
    if (vibeos_inet_accept(&net, srv) != -VIBEOS_INET_EAGAIN) {
        return -1;
    }

    /* An incoming SYN creates a child connection and answers SYN|ACK. */
    cap.count = 0;
    inet_deliver_tcp(&net, 0x0A000202u, 40000, 8080, 0x900u, 0, 0x02, 0, 0);
    if (cap.count != 1 || (cap.frame[0][14 + 20 + 13] & 0x12) != 0x12) {
        return -1;
    }
    child_isn = inet_rd32(cap.frame[0] + 14 + 20 + 4);
    if (vibeos_inet_accept(&net, srv) != -VIBEOS_INET_EAGAIN) {
        return -1;   /* not connected until the handshake completes */
    }

    /* The final ACK makes it acceptable. */
    inet_deliver_tcp(&net, 0x0A000202u, 40000, 8080, 0x901u, child_isn + 1, 0x10, 0, 0);
    conn = vibeos_inet_accept(&net, srv);
    if (conn < 0) {
        return -1;
    }
    if (vibeos_inet_socket_state(&net, conn) != VIBEOS_TCP_ESTABLISHED) {
        return -1;
    }
    if (vibeos_inet_accept(&net, srv) != -VIBEOS_INET_EAGAIN) {
        return -1;   /* the backlog held exactly one connection */
    }
    return 0;
}

/* What poll may say of a socket at each point of its life (docs/abi/ L4), as
 * Linux's tcp_poll says it: never connected is writable and hung up; a listener
 * is readable only with a connection to accept, and a half-made one is not one;
 * a connection is readable with data or after the peer's FIN, which is also
 * RDHUP; a reset is everything. A socket used to say "always ready" for all of
 * it, so nc - which waits in poll on its socket - never waited. */
static int test_inet_ready(void) {
    static vibeos_inet_t net;
    static inet_capture_t cap;
    const uint32_t IN = VIBEOS_INET_READY_IN, OUT = VIBEOS_INET_READY_OUT, HUP = VIBEOS_INET_READY_HUP;
    const uint32_t ERR = VIBEOS_INET_READY_ERR, RDHUP = VIBEOS_INET_READY_RDHUP;
    static const uint8_t data[5] = {'h', 'e', 'l', 'l', 'o'};
    uint8_t buf[16];
    int srv, conn, fresh_sock;
    uint32_t child_isn;

    memset(&cap, 0, sizeof(cap));
    if (vibeos_inet_init(&net, inet_test_local_mac, inet_capture_tx, &cap) != 0) {
        return -1;
    }
    vibeos_inet_set_addr(&net, 0x0A00020Fu, 0xFFFFFF00u, 0x0A000202u, 0x0A000203u);
    inet_seed_arp(&net);

    fresh_sock = vibeos_inet_socket(&net, VIBEOS_INET_SOCK_TCP);
    if (fresh_sock < 0 || vibeos_inet_ready(&net, fresh_sock) != (OUT | HUP)) {
        return -1;   /* never connected: Linux's TCP_CLOSE */
    }
    srv = vibeos_inet_socket(&net, VIBEOS_INET_SOCK_TCP);
    if (srv < 0 || vibeos_inet_bind(&net, srv, 8080) != 0 || vibeos_inet_listen(&net, srv) != 0 ||
        vibeos_inet_ready(&net, srv) != 0) {
        return -1;   /* a listener with nobody waiting says nothing */
    }
    cap.count = 0;
    inet_deliver_tcp(&net, 0x0A000202u, 40000, 8080, 0x900u, 0, 0x02, 0, 0);
    if (cap.count != 1 || vibeos_inet_ready(&net, srv) != 0) {
        return -1;   /* a handshake half made is not a connection to accept */
    }
    child_isn = inet_rd32(cap.frame[0] + 14 + 20 + 4);
    inet_deliver_tcp(&net, 0x0A000202u, 40000, 8080, 0x901u, child_isn + 1, 0x10, 0, 0);
    if (vibeos_inet_ready(&net, srv) != IN) {
        return -1;
    }
    conn = vibeos_inet_accept(&net, srv);
    if (conn < 0 || vibeos_inet_ready(&net, srv) != 0 || vibeos_inet_ready(&net, conn) != OUT) {
        return -1;   /* accepted: the listener is empty again; nothing to read yet */
    }
    inet_deliver_tcp(&net, 0x0A000202u, 40000, 8080, 0x901u, child_isn + 1, 0x18, data, sizeof(data));
    if (vibeos_inet_ready(&net, conn) != (IN | OUT)) {
        return -1;
    }
    if (vibeos_inet_recv(&net, conn, buf, sizeof(buf)) != (long)sizeof(data) ||
        vibeos_inet_ready(&net, conn) != OUT) {
        return -1;   /* read to empty: writable only */
    }
    inet_deliver_tcp(&net, 0x0A000202u, 40000, 8080, 0x901u + sizeof(data), child_isn + 1, 0x11, 0, 0);
    if (vibeos_inet_ready(&net, conn) != (IN | OUT | RDHUP)) {
        return -1;   /* the peer's FIN: readable for the end of the stream */
    }
    inet_deliver_tcp(&net, 0x0A000202u, 40000, 8080, 0x902u + sizeof(data), child_isn + 1, 0x04, 0, 0);
    if (vibeos_inet_ready(&net, conn) != (IN | OUT | ERR | HUP | RDHUP)) {
        return -1;   /* reset: everything */
    }
    return vibeos_inet_ready(&net, 999) == 0 ? 0 : -1;
}

/* Half a close (docs/abi/ L4 step 7), as httpd and nc use it: shutdown(SHUT_WR)
 * sends the FIN and the socket still reads what the peer sends; a send after it
 * is EPIPE; close after it leaves the exchange to finish instead of freeing the
 * slot under the peer's last FIN; SHUT_RD ends reads once the queue is empty. */
static int test_inet_shutdown(void) {
    static vibeos_inet_t net;
    static inet_capture_t cap;
    static const uint8_t data[3] = {'a', 'b', 'c'};
    uint8_t buf[16];
    int srv, conn, fresh_sock;
    uint32_t child_isn, i;
    int fin = 0;

    memset(&cap, 0, sizeof(cap));
    if (vibeos_inet_init(&net, inet_test_local_mac, inet_capture_tx, &cap) != 0) {
        return -1;
    }
    vibeos_inet_set_addr(&net, 0x0A00020Fu, 0xFFFFFF00u, 0x0A000202u, 0x0A000203u);
    inet_seed_arp(&net);

    fresh_sock = vibeos_inet_socket(&net, VIBEOS_INET_SOCK_TCP);
    if (vibeos_inet_shutdown(&net, fresh_sock, VIBEOS_INET_SHUT_WR) != -VIBEOS_INET_ENOTCONN ||
        vibeos_inet_shutdown(&net, fresh_sock, 0) != -VIBEOS_INET_EINVAL) {
        return -1;   /* never connected: ENOTCONN; no direction: EINVAL */
    }
    srv = vibeos_inet_socket(&net, VIBEOS_INET_SOCK_TCP);
    if (srv < 0 || vibeos_inet_bind(&net, srv, 8080) != 0 || vibeos_inet_listen(&net, srv) != 0) {
        return -1;
    }
    cap.count = 0;
    inet_deliver_tcp(&net, 0x0A000202u, 40000, 8080, 0x900u, 0, 0x02, 0, 0);
    child_isn = inet_rd32(cap.frame[0] + 14 + 20 + 4);
    inet_deliver_tcp(&net, 0x0A000202u, 40000, 8080, 0x901u, child_isn + 1, 0x10, 0, 0);
    conn = vibeos_inet_accept(&net, srv);
    if (conn < 0) {
        return -1;
    }

    /* SHUT_WR: a FIN goes out, and the socket is still open for reading. */
    cap.count = 0;
    if (vibeos_inet_shutdown(&net, conn, VIBEOS_INET_SHUT_WR) != 0) {
        return -1;
    }
    for (i = 0; i < cap.count; i++) {
        fin |= (cap.frame[i][14 + 20 + 13] & 0x01) != 0;
    }
    if (!fin || vibeos_inet_socket_state(&net, conn) != VIBEOS_TCP_FIN_WAIT_1) {
        return -1;
    }
    if (vibeos_inet_send(&net, conn, data, sizeof(data)) != -VIBEOS_INET_EPIPE) {
        return -1;   /* nothing more to send once the FIN is out */
    }
    if (vibeos_inet_shutdown(&net, conn, VIBEOS_INET_SHUT_WR) != 0 || cap.count != i) {
        return -1;   /* a second SHUT_WR sends nothing more */
    }
    /* The peer ACKs the FIN and goes on sending: it arrives. */
    inet_deliver_tcp(&net, 0x0A000202u, 40000, 8080, 0x901u, child_isn + 2, 0x10, 0, 0);
    inet_deliver_tcp(&net, 0x0A000202u, 40000, 8080, 0x901u, child_isn + 2, 0x18, data, sizeof(data));
    if (vibeos_inet_recv(&net, conn, buf, sizeof(buf)) != (long)sizeof(data) || buf[0] != 'a') {
        return -1;
    }
    /* Closed before the peer's FIN: the slot stays for the exchange to end. */
    if (vibeos_inet_close(&net, conn) != 0 || vibeos_inet_socket_state(&net, conn) != VIBEOS_TCP_FIN_WAIT_2) {
        return -1;
    }

    /* What nc does: write, and shut down at once, before the data is
     * acknowledged. The peer then acknowledges the data and not yet the FIN -
     * one sequence number more in flight than there are bytes - and the next
     * flush has to find nothing to send. It used to find four billion bytes and
     * never return, with the network lock held. */
    cap.count = 0;
    inet_deliver_tcp(&net, 0x0A000202u, 40002, 8080, 0x500u, 0, 0x02, 0, 0);
    child_isn = inet_rd32(cap.frame[0] + 14 + 20 + 4);
    inet_deliver_tcp(&net, 0x0A000202u, 40002, 8080, 0x501u, child_isn + 1, 0x10, 0, 0);
    conn = vibeos_inet_accept(&net, srv);
    cap.count = 0;
    if (conn < 0 || vibeos_inet_send(&net, conn, data, sizeof(data)) != (long)sizeof(data) ||
        vibeos_inet_shutdown(&net, conn, VIBEOS_INET_SHUT_WR) != 0 || cap.count != 2u ||
        (cap.frame[1][14 + 20 + 13] & 0x01) == 0 ||
        inet_rd32(cap.frame[1] + 14 + 20 + 4) != child_isn + 1u + sizeof(data)) {
        return -1;   /* the data, then the FIN right after its last byte */
    }
    inet_deliver_tcp(&net, 0x0A000202u, 40002, 8080, 0x501u, child_isn + 1u + sizeof(data), 0x10, 0, 0);
    inet_deliver_tcp(&net, 0x0A000202u, 40002, 8080, 0x501u, child_isn + 1u + sizeof(data), 0x18, data, 1);
    if (cap.count > 4u || vibeos_inet_socket_state(&net, conn) != VIBEOS_TCP_FIN_WAIT_1) {
        return -1;   /* an ACK for the byte that came, and nothing resent */
    }
    inet_deliver_tcp(&net, 0x0A000202u, 40002, 8080, 0x502u, child_isn + 2u + sizeof(data), 0x10, 0, 0);
    if (vibeos_inet_socket_state(&net, conn) != VIBEOS_TCP_FIN_WAIT_2) {
        return -1;   /* the FIN acknowledged too */
    }

    /* SHUT_RD on a second connection: what arrived is still read, then the end. */
    cap.count = 0;
    inet_deliver_tcp(&net, 0x0A000202u, 40001, 8080, 0x700u, 0, 0x02, 0, 0);
    child_isn = inet_rd32(cap.frame[0] + 14 + 20 + 4);
    inet_deliver_tcp(&net, 0x0A000202u, 40001, 8080, 0x701u, child_isn + 1, 0x10, 0, 0);
    conn = vibeos_inet_accept(&net, srv);
    inet_deliver_tcp(&net, 0x0A000202u, 40001, 8080, 0x701u, child_isn + 1, 0x18, data, sizeof(data));
    if (conn < 0 || vibeos_inet_shutdown(&net, conn, VIBEOS_INET_SHUT_RD) != 0 ||
        (vibeos_inet_ready(&net, conn) & VIBEOS_INET_READY_RDHUP) == 0) {
        return -1;
    }
    if (vibeos_inet_recv(&net, conn, buf, sizeof(buf)) != (long)sizeof(data) ||
        vibeos_inet_recv(&net, conn, buf, sizeof(buf)) != 0) {
        return -1;   /* the queue, then the end - not EAGAIN */
    }
    return 0;
}

/* H-028: a child in SYN_RECEIVED remembers its listener by slot index only. If
 * the listener is closed and its slot handed to an unrelated socket before the
 * final ACK arrives, the completed connection must NOT be delivered to that
 * stranger's accept queue. The old `used`-only check on the slot did exactly
 * that, letting one process accept a connection another had listened for. */
static int test_inet_tcp_accept_aba(void) {
    static vibeos_inet_t net;
    static inet_capture_t cap;
    int srv, victim;
    uint32_t child_isn;

    memset(&cap, 0, sizeof(cap));
    if (vibeos_inet_init(&net, inet_test_local_mac, inet_capture_tx, &cap) != 0) {
        return -1;
    }
    vibeos_inet_set_addr(&net, 0x0A00020Fu, 0xFFFFFF00u, 0x0A000202u, 0x0A000203u);
    inet_seed_arp(&net);

    srv = vibeos_inet_socket(&net, VIBEOS_INET_SOCK_TCP);
    if (srv < 0 || vibeos_inet_bind(&net, srv, 8080) != 0 ||
        vibeos_inet_listen(&net, srv) != 0) {
        return -1;
    }

    /* A SYN opens a child in SYN_RECEIVED whose parent is srv's slot. */
    cap.count = 0;
    inet_deliver_tcp(&net, 0x0A000202u, 40000, 8080, 0x900u, 0, 0x02, 0, 0);
    if (cap.count != 1 || (cap.frame[0][14 + 20 + 13] & 0x12) != 0x12) {
        return -1;
    }
    child_isn = inet_rd32(cap.frame[0] + 14 + 20 + 4);

    /* The listener goes and a new one opens on a different port. sock_alloc
     * scans low-to-high, so the new listener takes srv's just-freed slot - the
     * ABA the child's stale parent index now points straight at.
     *
     * Freed by hand, not closed: since H-050 a close (and its owner's exit)
     * resets and frees the children too, so no path in the module leaves this
     * orphan any more. The guard stays for the one that someday forgets, and
     * this is how it is still made to fire. */
    net.sockets[srv].used = 0;
    net.sockets[srv].state = VIBEOS_TCP_CLOSED;
    victim = vibeos_inet_socket(&net, VIBEOS_INET_SOCK_TCP);
    if (victim != srv) {
        return -1;   /* the test's whole point is that the slot is reused */
    }
    if (vibeos_inet_bind(&net, victim, 9999u) != 0 ||
        vibeos_inet_listen(&net, victim) != 0) {
        return -1;
    }

    /* The final ACK completes the orphaned child's handshake. */
    inet_deliver_tcp(&net, 0x0A000202u, 40000, 8080, 0x901u, child_isn + 1, 0x10, 0, 0);
    /* The orphan is refused and, since nothing can ever accept it, freed (M-023):
     * the child lived at slot 1 (srv at 0, the child allocated next). */
    if (vibeos_inet_socket_state(&net, 1) >= 0) {
        return -1;
    }
    if (vibeos_inet_accept(&net, victim) != -VIBEOS_INET_EAGAIN) {
        return -1;   /* RED without the fix: victim accepts a stranger's socket */
    }
    /* The drop is counted: sock_stale_parent is the net module's must-be-zero,
     * and this is the run that demonstrates it can be non-zero (C2). */
    if (net.sock_stale_parent == 0u) {
        return -1;
    }
    return 0;
}


/* M-023: the final ACK arrives after the listener is gone. The child can never
 * be accepted, and nothing else frees a kernel-owned socket, so it must be given
 * back rather than left ESTABLISHED forever. Repeated, the leak fills the table. */
static int test_inet_tcp_orphan_child_freed(void) {
    static vibeos_inet_t net;
    static inet_capture_t cap;
    int srv, round;
    uint32_t child_isn;

    memset(&cap, 0, sizeof(cap));
    if (vibeos_inet_init(&net, inet_test_local_mac, inet_capture_tx, &cap) != 0) {
        return -1;
    }
    vibeos_inet_set_addr(&net, 0x0A00020Fu, 0xFFFFFF00u, 0x0A000202u, 0x0A000203u);
    inet_seed_arp(&net);

    for (round = 0; round < (int)VIBEOS_INET_MAX_SOCKETS * 2; round++) {
        srv = vibeos_inet_socket(&net, VIBEOS_INET_SOCK_TCP);
        if (srv < 0 || vibeos_inet_bind(&net, srv, 8080) != 0 ||
            vibeos_inet_listen(&net, srv) != 0) {
            return -1;   /* RED without the fix: the table fills with orphans */
        }
        cap.count = 0;
        inet_deliver_tcp(&net, 0x0A000202u, 40000, 8080, 0x900u, 0, 0x02, 0, 0);
        if (cap.count != 1) {
            return -1;
        }
        child_isn = inet_rd32(cap.frame[0] + 14 + 20 + 4);
        if (vibeos_inet_close(&net, srv) != 0) {
            return -1;
        }
        inet_deliver_tcp(&net, 0x0A000202u, 40000, 8080, 0x901u, child_isn + 1, 0x10, 0, 0);
        /* Both the listener and the orphan are back in the table. */
        if (vibeos_inet_socket_state(&net, srv + 1) >= 0) {
            return -1;
        }
    }
    return 0;
}

/* H-050: a listener closed with unaccepted children. Closing it only cleared
 * `used`; an ESTABLISHED child in its backlog had no owner, no timer and no
 * listener to accept it, so each listen/connect/close round leaked one slot
 * and the table was full after sixteen - for the rest of the boot. */
static int test_inet_tcp_listener_close_frees_backlog(void) {
    static vibeos_inet_t net;
    static inet_capture_t cap;
    int srv, round;
    uint32_t child_isn;

    memset(&cap, 0, sizeof(cap));
    if (vibeos_inet_init(&net, inet_test_local_mac, inet_capture_tx, &cap) != 0) {
        return -1;
    }
    vibeos_inet_set_addr(&net, 0x0A00020Fu, 0xFFFFFF00u, 0x0A000202u, 0x0A000203u);
    inet_seed_arp(&net);

    for (round = 0; round < (int)VIBEOS_INET_MAX_SOCKETS * 2; round++) {
        srv = vibeos_inet_socket(&net, VIBEOS_INET_SOCK_TCP);
        if (srv < 0 || vibeos_inet_bind(&net, srv, 8080) != 0 ||
            vibeos_inet_listen(&net, srv) != 0) {
            return -1;   /* RED without the fix: the table is full of queued children */
        }
        cap.count = 0;
        inet_deliver_tcp(&net, 0x0A000202u, 40000, 8080, 0x900u, 0, 0x02, 0, 0);
        if (cap.count != 1) {
            return -1;
        }
        child_isn = inet_rd32(cap.frame[0] + 14 + 20 + 4);
        /* The handshake completes: the child is ESTABLISHED and queued. */
        inet_deliver_tcp(&net, 0x0A000202u, 40000, 8080, 0x901u, child_isn + 1, 0x10, 0, 0);
        if (vibeos_inet_socket_state(&net, srv + 1) != VIBEOS_TCP_ESTABLISHED) {
            return -1;
        }
        cap.count = 0;
        if (vibeos_inet_close(&net, srv) != 0) {
            return -1;
        }
        /* Freed, and the peer told: a reset went out for it. */
        if (vibeos_inet_socket_state(&net, srv + 1) >= 0 || cap.count != 1 ||
            (cap.frame[0][14 + 20 + 13] & 0x04) == 0) {
            return -1;
        }
    }
    return net.listener_children_reset == (uint64_t)VIBEOS_INET_MAX_SOCKETS * 2u ? 0 : -1;
}

/* H-053: the reserve. One listener's bound is its backlog, but four
 * listeners flooded at once would still take every slot; the last
 * VIBEOS_INET_RESERVED_SLOTS are never given to a SYN, so the machine can
 * still open its own sockets. */
static int test_inet_tcp_syn_reserve(void) {
    static vibeos_inet_t net;
    static inet_capture_t cap;
    int l, i, probe, opened = 0;

    memset(&cap, 0, sizeof(cap));
    if (vibeos_inet_init(&net, inet_test_local_mac, inet_capture_tx, &cap) != 0) {
        return -1;
    }
    vibeos_inet_set_addr(&net, 0x0A00020Fu, 0xFFFFFF00u, 0x0A000202u, 0x0A000203u);
    inet_seed_arp(&net);
    for (l = 0; l < 4; l++) {
        int srv = vibeos_inet_socket(&net, VIBEOS_INET_SOCK_TCP);
        if (srv < 0 || vibeos_inet_bind(&net, srv, (uint16_t)(8080 + l)) != 0 ||
            vibeos_inet_listen(&net, srv) != 0) {
            return -1;
        }
    }
    for (l = 0; l < 4; l++) {
        for (i = 0; i < (int)VIBEOS_INET_BACKLOG; i++) {
            inet_deliver_tcp(&net, 0x0A000202u, (uint16_t)(40000 + l * 16 + i),
                             (uint16_t)(8080 + l), 0x900u, 0, 0x02, 0, 0);
        }
    }
    while ((probe = vibeos_inet_socket(&net, VIBEOS_INET_SOCK_TCP)) >= 0) {
        opened++;
    }
    /* RED without the reserve: 4 listeners + 12 half-open = 16, none left. */
    return opened == (int)VIBEOS_INET_RESERVED_SLOTS && net.syn_refused != 0u ? 0 : -1;
}

/* H-030: SYNs that never complete. Each makes a kernel-owned SYN_RECEIVED child;
 * when its retries run out the slot must be freed, or a remote sender that never
 * finishes a handshake exhausts VIBEOS_INET_MAX_SOCKETS and no TCP works. */
/* The most a segment carries (M-281): said in both SYNs this side sends, read
 * from both it receives, 536 for a peer that says nothing and never a byte a
 * segment for one that says nonsense. */
static int test_inet_tcp_mss(void) {
    static const struct { uint16_t says; uint32_t want; } peer[] = {{300, 300}, {0, 536}, {1, 88}, {1460, 1024}};
    static uint8_t big[2000];
    static vibeos_inet_t net;
    static inet_capture_t cap;
    uint32_t k, side;
    int ok = 1;

    for (k = 0; k < sizeof(peer) / sizeof(peer[0]); k++) {
        for (side = 0; side < 2; side++) {
            const uint8_t *t = cap.frame[0] + 14 + 20;
            uint32_t isn;
            int s, c;

            memset(&cap, 0, sizeof(cap));
            (void)vibeos_inet_init(&net, inet_test_local_mac, inet_capture_tx, &cap);
            vibeos_inet_set_addr(&net, 0x0A00020Fu, 0xFFFFFF00u, 0x0A000202u, 0x0A000203u);
            inet_seed_arp(&net);
            g_inet_test_window = 4096;
            g_inet_test_mss = peer[k].says;
            cap.count = 0;
            c = s = vibeos_inet_socket(&net, VIBEOS_INET_SOCK_TCP);
            if (side == 0) {
                (void)vibeos_inet_connect(&net, s, 0x0A000202u, 80);
            } else {
                (void)vibeos_inet_bind(&net, s, 80);
                (void)vibeos_inet_listen(&net, s);
                inet_deliver_tcp(&net, 0x0A000202u, 40000, 80, 0x900u, 0, 0x02, 0, 0);
            }
            ok = ok && cap.count == 1 && t[12] == 0x60 && t[20] == 2 && t[21] == 4 && inet_rd16(t + 22) == VIBEOS_INET_TCP_MSS;
            isn = inet_rd32(t + 4);
            if (side == 0) {
                inet_deliver_tcp(&net, 0x0A000202u, 80, inet_rd16(t), 0x900u, isn + 1, 0x12, 0, 0);
            } else {
                inet_deliver_tcp(&net, 0x0A000202u, 40000, 80, 0x901u, isn + 1, 0x10, 0, 0);
                c = vibeos_inet_accept(&net, s);
            }
            cap.count = 0;
            ok = ok && vibeos_inet_send(&net, c, big, sizeof(big)) == (long)sizeof(big) &&
                 cap.count != 0 && cap.len[0] == 54u + peer[k].want;
            /* Nobody answers: what is sent again is no bigger. */
            cap.count = 0;
            vibeos_inet_poll(&net, 1000u);
            ok = ok && cap.count != 0 && cap.len[cap.count - 1u] == 54u + peer[k].want;
        }
    }
    g_inet_test_mss = 1460;
    return ok ? 0 : -1;
}

/* A FIN is sent until it is answered, and a close waits for what was written:
 * the peer's window is full, it drops the FIN, and reads ten seconds later. */
static int test_inet_tcp_fin_again(void) {
    static vibeos_inet_t net;
    static inet_capture_t cap;
    const uint8_t *t = cap.frame[0] + 14 + 20;
    uint64_t now = 1000u;
    uint32_t isn;
    int s, c, i, fins = 0;

    memset(&cap, 0, sizeof(cap));
    (void)vibeos_inet_init(&net, inet_test_local_mac, inet_capture_tx, &cap);
    vibeos_inet_set_addr(&net, 0x0A00020Fu, 0xFFFFFF00u, 0x0A000202u, 0x0A000203u);
    net.now_ms = now;
    inet_seed_arp(&net);
    g_inet_test_window = 4096;
    s = vibeos_inet_socket(&net, VIBEOS_INET_SOCK_TCP);
    (void)vibeos_inet_bind(&net, s, 80);
    (void)vibeos_inet_listen(&net, s);
    cap.count = 0;
    inet_deliver_tcp(&net, 0x0A000202u, 40000, 80, 0x900u, 0, 0x02, 0, 0);
    isn = inet_rd32(t + 4);
    inet_deliver_tcp(&net, 0x0A000202u, 40000, 80, 0x901u, isn + 1, 0x10, 0, 0);
    c = vibeos_inet_accept(&net, s);
    if (c < 0 || vibeos_inet_send(&net, c, "bye", 3) != 3 || vibeos_inet_close(&net, c) != 0) {
        return -1;
    }
    /* The data is taken; the FIN is not, and the peer keeps saying so. */
    inet_deliver_tcp(&net, 0x0A000202u, 40000, 80, 0x901u, isn + 4, 0x10, 0, 0);
    for (i = 0; i < 100; i++) {
        now += 100u;
        net.now_ms = now;
        inet_seed_arp(&net);
        cap.count = 0;
        vibeos_inet_poll(&net, now);
        if (cap.count == 1 && t[13] == 0x11 && inet_rd32(t + 4) == isn + 4) {
            fins++;
        }
    }
    if (fins < 3 || vibeos_inet_socket_state(&net, c) != VIBEOS_TCP_FIN_WAIT_1) {
        return -1;
    }
    inet_deliver_tcp(&net, 0x0A000202u, 40000, 80, 0x901u, isn + 5, 0x10, 0, 0);
    if (vibeos_inet_socket_state(&net, c) != VIBEOS_TCP_FIN_WAIT_2) {
        return -1;
    }
    vibeos_inet_poll(&net, now + 1000u);
    if (!net.sockets[c].used) {
        return -1;   /* the peer's own FIN has yet to come */
    }
    vibeos_inet_poll(&net, now + VIBEOS_INET_TIME_WAIT_MS + 1u);
    return net.sockets[c].used ? -1 : 0;
}

/* SO_KEEPALIVE (M-276): silence is asked about after two hours and not before,
 * an answer starts the two hours again, nine questions unanswered end the
 * connection, and a socket that did not ask for it is left alone. */
static int test_inet_tcp_keepalive(void) {
    static vibeos_inet_t net;
    static inet_capture_t cap;
    const uint8_t *t = cap.frame[0] + 14 + 20;
    uint64_t now = 1000u;
    uint32_t isn;
    int s, c, i;

    memset(&cap, 0, sizeof(cap));
    (void)vibeos_inet_init(&net, inet_test_local_mac, inet_capture_tx, &cap);
    vibeos_inet_set_addr(&net, 0x0A00020Fu, 0xFFFFFF00u, 0x0A000202u, 0x0A000203u);
    inet_seed_arp(&net);
    g_inet_test_window = 4096;
    vibeos_inet_poll(&net, now);
    s = vibeos_inet_socket(&net, VIBEOS_INET_SOCK_TCP);
    (void)vibeos_inet_bind(&net, s, 80);
    (void)vibeos_inet_listen(&net, s);
    vibeos_inet_set_keepalive(&net, s, 1);   /* its connections have it too */
    cap.count = 0;
    inet_deliver_tcp(&net, 0x0A000202u, 40000, 80, 0x900u, 0, 0x02, 0, 0);
    isn = inet_rd32(t + 4);
    inet_deliver_tcp(&net, 0x0A000202u, 40000, 80, 0x901u, isn + 1, 0x10, 0, 0);
    c = vibeos_inet_accept(&net, s);
    if (c < 0) {
        return -1;
    }
    cap.count = 0;
    vibeos_inet_poll(&net, now + 7199000u);
    if (cap.count != 0) {
        return -1;
    }
    now += 7200000u;
    net.now_ms = now;   /* the neighbour is known at the time of the poll */
    inet_seed_arp(&net);
    cap.count = 0;
    vibeos_inet_poll(&net, now);
    if (cap.count != 1 || cap.len[0] != 54u || inet_rd32(t + 4) != isn || t[13] != 0x10) {
        return -1;
    }
    inet_deliver_tcp(&net, 0x0A000202u, 40000, 80, 0x901u, isn + 1, 0x10, 0, 0);
    now += 7199000u;
    net.now_ms = now;   /* the neighbour is known at the time of the poll */
    inet_seed_arp(&net);
    cap.count = 0;
    vibeos_inet_poll(&net, now);
    if (cap.count != 0) {
        return -1;
    }
    now += 1000u;
    for (i = 0; i < 9; i++) {
        net.now_ms = now;
        inet_seed_arp(&net);
        cap.count = 0;
        vibeos_inet_poll(&net, now);
        vibeos_inet_poll(&net, now + 74000u);
        if (cap.count != 1 || vibeos_inet_socket_state(&net, c) != VIBEOS_TCP_ESTABLISHED) {
            return -1;
        }
        now += 75000u;
    }
    vibeos_inet_poll(&net, now);
    if (vibeos_inet_socket_state(&net, c) != VIBEOS_TCP_CLOSED ||
        vibeos_inet_send(&net, c, "x", 1) != -VIBEOS_INET_ECONNRESET) {
        return -1;
    }
    /* The same silence on one that did not ask. */
    vibeos_inet_set_keepalive(&net, s, 0);
    inet_seed_arp(&net);
    cap.count = 0;
    inet_deliver_tcp(&net, 0x0A000202u, 40001, 80, 0x900u, 0, 0x02, 0, 0);
    c = (int)(cap.count - 1u);
    inet_deliver_tcp(&net, 0x0A000202u, 40001, 80, 0x901u, inet_rd32(cap.frame[c] + 38) + 1, 0x10, 0, 0);
    c = vibeos_inet_accept(&net, s);
    /* Nothing is sent, not only nothing ended: one poll asks once, and one
     * question never closed a connection. */
    now += 100000000u;
    net.now_ms = now;
    inet_seed_arp(&net);
    cap.count = 0;
    vibeos_inet_poll(&net, now);
    return c >= 0 && cap.count == 0 && vibeos_inet_socket_state(&net, c) == VIBEOS_TCP_ESTABLISHED ? 0 : -1;
}

/* listen(2)'s number is the listener's (M-281): one more than it may wait, a
 * second listen changes it, and it is never above the stack's own. */
static int test_inet_tcp_backlog(void) {
    static const struct { int asked; uint32_t want; } b[] = {{0, 1}, {1, 2}, {128, VIBEOS_INET_BACKLOG}, {-1, VIBEOS_INET_BACKLOG}};
    static vibeos_inet_t net;
    static inet_capture_t cap;
    uint32_t k, i;

    for (k = 0; k < sizeof(b) / sizeof(b[0]); k++) {
        int s;

        memset(&cap, 0, sizeof(cap));
        (void)vibeos_inet_init(&net, inet_test_local_mac, inet_capture_tx, &cap);
        vibeos_inet_set_addr(&net, 0x0A00020Fu, 0xFFFFFF00u, 0x0A000202u, 0x0A000203u);
        inet_seed_arp(&net);
        s = vibeos_inet_socket(&net, VIBEOS_INET_SOCK_TCP);
        if (vibeos_inet_set_backlog(&net, s, 1) == 0) {
            return -1;   /* not a listener yet */
        }
        if (vibeos_inet_bind(&net, s, 8080) != 0 || vibeos_inet_listen(&net, s) != 0 ||
            vibeos_inet_set_backlog(&net, s, b[k].asked) != 0) {
            return -1;
        }
        for (i = 0; i < 8; i++) {
            inet_deliver_tcp(&net, 0x0A000202u, (uint16_t)(40000 + i), 8080, 0x900u, 0, 0x02, 0, 0);
        }
        if (net.syn_refused != 8u - b[k].want) {
            return -1;
        }
    }
    return 0;
}

/* A machine no DHCP server answers has no address, and answers for none. */
static int test_inet_no_address(void) {
    static vibeos_inet_t net;
    static inet_capture_t cap;
    uint8_t got[8];
    int s;

    memset(&cap, 0, sizeof(cap));
    (void)vibeos_inet_init(&net, inet_test_local_mac, inet_capture_tx, &cap);
    inet_seed_arp(&net);
    s = vibeos_inet_socket(&net, VIBEOS_INET_SOCK_TCP);
    if (vibeos_inet_bind(&net, s, 8080) != 0 || vibeos_inet_listen(&net, s) != 0) {
        return -1;
    }
    cap.count = 0;
    inet_deliver_tcp(&net, 0x0A000202u, 40000, 8080, 0x900u, 0, 0x02, 0, 0);
    if (cap.count != 0) {
        return -1;
    }
    /* Nor does a UDP socket hear anybody before the lease (#335) - and the
     * lease is heard, and the socket after it. */
    s = vibeos_inet_socket(&net, VIBEOS_INET_SOCK_UDP);
    if (vibeos_inet_bind(&net, s, 5353) != 0) {
        return -1;
    }
    inet_deliver_udp(&net, 0x0A000202u, 9, 5353, (const uint8_t *)"x", 1);
    if (vibeos_inet_recvfrom(&net, s, got, sizeof(got), 0, 0) != -VIBEOS_INET_EAGAIN) {
        return -1;
    }
    (void)vibeos_inet_dhcp_start(&net);
    inet_deliver_dhcp(&net, 2 /* OFFER */, 0x0A00020Fu, 100u);
    inet_deliver_dhcp(&net, 5 /* ACK */, 0x0A00020Fu, 100u);
    if (net.ip != 0x0A00020Fu) {
        return -1;
    }
    inet_deliver_udp(&net, 0x0A000202u, 9, 5353, (const uint8_t *)"x", 1);
    return vibeos_inet_recvfrom(&net, s, got, sizeof(got), 0, 0) == 1 ? 0 : -1;
}

static int test_inet_tcp_half_open_reclaimed(void) {
    static vibeos_inet_t net;
    static inet_capture_t cap;
    int srv, i, probe;
    uint64_t now;

    memset(&cap, 0, sizeof(cap));
    if (vibeos_inet_init(&net, inet_test_local_mac, inet_capture_tx, &cap) != 0) {
        return -1;
    }
    vibeos_inet_set_addr(&net, 0x0A00020Fu, 0xFFFFFF00u, 0x0A000202u, 0x0A000203u);
    inet_seed_arp(&net);
    srv = vibeos_inet_socket(&net, VIBEOS_INET_SOCK_TCP);
    if (srv < 0 || vibeos_inet_bind(&net, srv, 8080) != 0 ||
        vibeos_inet_listen(&net, srv) != 0) {
        return -1;
    }
    for (i = 0; i < (int)VIBEOS_INET_MAX_SOCKETS; i++) {
        inet_deliver_tcp(&net, 0x0A000202u, (uint16_t)(40000 + i), 8080, 0x900u, 0, 0x02, 0, 0);
    }
    /* H-053: the flood takes the listener's backlog and no more. It used to
     * take the whole table, so nothing else on the machine could open a
     * socket until the reaper ran. */
    if (net.syn_refused != (uint64_t)(VIBEOS_INET_MAX_SOCKETS - VIBEOS_INET_BACKLOG)) {
        return -1;
    }
    probe = vibeos_inet_socket(&net, VIBEOS_INET_SOCK_TCP);
    if (probe < 0) {
        return -1;   /* RED without H-053: the flood has every slot */
    }
    (void)vibeos_inet_close(&net, probe);
    /* H-030: the half-open children are reaped when their retries run out,
     * and the listener takes a new connection afterwards. */
    for (now = 10000u; now < 10000u + 20u * 10000u; now += 10000u) {
        vibeos_inet_poll(&net, now);
    }
    /* Every slot but the listener's is free again: a half-open child the
     * reaper only marked CLOSED would still hold one, and a single SYN-ACK
     * below cannot see that while other slots are free. */
    {
        int got[VIBEOS_INET_MAX_SOCKETS];
        int n = 0, k;
        while (n < (int)VIBEOS_INET_MAX_SOCKETS &&
               (got[n] = vibeos_inet_socket(&net, VIBEOS_INET_SOCK_TCP)) >= 0) {
            n++;
        }
        for (k = 0; k < n; k++) {
            (void)vibeos_inet_close(&net, got[k]);
        }
        if (n != (int)VIBEOS_INET_MAX_SOCKETS - 1) {
            return -1;   /* RED without the reaper (H-030) */
        }
    }
    inet_seed_arp(&net);   /* 200 s later the neighbour entry has expired (60 s) */
    cap.count = 0;
    inet_deliver_tcp(&net, 0x0A000202u, 41000, 8080, 0x900u, 0, 0x02, 0, 0);
    if (cap.count != 1 || (cap.frame[0][14 + 20 + 13] & 0x12) != 0x12) {
        return -1;   /* RED without the reaper: the backlog's half-open stay for ever */
    }
    return 0;
}

/* ---- Wave 1 reliability ---------------------------------------------------
 * Each of these covers a limit the stack used to have: one datagram per socket,
 * out-of-order segments dropped, closing connections never reclaimed, and a
 * DHCP lease that was never renewed or given up.
 */

static int test_inet_udp_datagram_queue(void) {
    static vibeos_inet_t net;
    static inet_capture_t cap;
    int s;
    uint8_t buf[64];
    uint32_t from_ip = 0;
    uint16_t from_port = 0;

    memset(&cap, 0, sizeof(cap));
    if (vibeos_inet_init(&net, inet_test_local_mac, inet_capture_tx, &cap) != 0) {
        return -1;
    }
    vibeos_inet_set_addr(&net, 0x0A00020Fu, 0xFFFFFF00u, 0x0A000202u, 0x0A000203u);
    s = vibeos_inet_socket(&net, VIBEOS_INET_SOCK_UDP);
    if (s < 0 || vibeos_inet_bind(&net, s, 4242) != 0) {
        return -1;
    }

    /* Three datagrams from two different senders, delivered back to back. */
    inet_deliver_udp(&net, 0x0A000202u, 1111, 4242, (const uint8_t *)"one", 3);
    inet_deliver_udp(&net, 0x0A000203u, 2222, 4242, (const uint8_t *)"two", 3);
    inet_deliver_udp(&net, 0x0A000202u, 1111, 4242, (const uint8_t *)"three", 5);

    /* Each recvfrom must return exactly one datagram, in order, with the
     * sender that actually sent it. */
    if (vibeos_inet_recvfrom(&net, s, buf, sizeof(buf), &from_ip, &from_port) != 3 ||
        memcmp(buf, (const uint8_t *)"one", 3) != 0 || from_ip != 0x0A000202u || from_port != 1111) {
        return -1;
    }
    if (vibeos_inet_recvfrom(&net, s, buf, sizeof(buf), &from_ip, &from_port) != 3 ||
        memcmp(buf, (const uint8_t *)"two", 3) != 0 || from_ip != 0x0A000203u || from_port != 2222) {
        return -1;
    }
    if (vibeos_inet_recvfrom(&net, s, buf, sizeof(buf), &from_ip, &from_port) != 5 ||
        memcmp(buf, (const uint8_t *)"three", 5) != 0) {
        return -1;
    }
    if (vibeos_inet_recvfrom(&net, s, buf, sizeof(buf), &from_ip, &from_port) !=
        -VIBEOS_INET_EAGAIN) {
        return -1;
    }

    /* A short buffer truncates the datagram and discards the rest; it must not
     * turn into a second, partial delivery. */
    inet_deliver_udp(&net, 0x0A000202u, 1111, 4242, (const uint8_t *)"abcdefgh", 8);
    if (vibeos_inet_recvfrom(&net, s, buf, 4, &from_ip, &from_port) != 4 ||
        memcmp(buf, "abcd", 4) != 0) {
        return -1;
    }
    if (vibeos_inet_recvfrom(&net, s, buf, sizeof(buf), &from_ip, &from_port) !=
        -VIBEOS_INET_EAGAIN) {
        return -1;
    }
    return 0;
}

static int test_inet_tcp_out_of_order(void) {
    static vibeos_inet_t net;
    static inet_capture_t cap;
    int s;
    uint32_t our_isn, peer_isn = 0x70000000u;
    uint16_t our_port;
    uint8_t buf[64];

    memset(&cap, 0, sizeof(cap));
    if (vibeos_inet_init(&net, inet_test_local_mac, inet_capture_tx, &cap) != 0) {
        return -1;
    }
    vibeos_inet_set_addr(&net, 0x0A00020Fu, 0xFFFFFF00u, 0x0A000202u, 0x0A000203u);
    inet_seed_arp(&net);

    s = vibeos_inet_socket(&net, VIBEOS_INET_SOCK_TCP);
    cap.count = 0;
    if (s < 0 || vibeos_inet_connect(&net, s, 0x0A000202u, 80) != 0) {
        return -1;
    }
    our_isn = inet_rd32(cap.frame[0] + 14 + 20 + 4);
    our_port = inet_rd16(cap.frame[0] + 14 + 20 + 0);
    inet_deliver_tcp(&net, 0x0A000202u, 80, our_port, peer_isn, our_isn + 1, 0x12, 0, 0);
    if (vibeos_inet_socket_state(&net, s) != VIBEOS_TCP_ESTABLISHED) {
        return -1;
    }

    /* Send the third chunk first, then the second: both are ahead of the gap
     * and must be held, not dropped and not delivered early. */
    inet_deliver_tcp(&net, 0x0A000202u, 80, our_port, peer_isn + 7, our_isn + 1, 0x18,
                     (const uint8_t *)"GHI", 3);
    inet_deliver_tcp(&net, 0x0A000202u, 80, our_port, peer_isn + 4, our_isn + 1, 0x18,
                     (const uint8_t *)"DEF", 3);
    if (vibeos_inet_recv(&net, s, buf, sizeof(buf)) != -VIBEOS_INET_EAGAIN) {
        return -1;   /* nothing is deliverable while the first chunk is missing */
    }

    /* The missing chunk arrives: everything must now be readable in order. */
    inet_deliver_tcp(&net, 0x0A000202u, 80, our_port, peer_isn + 1, our_isn + 1, 0x18,
                     (const uint8_t *)"ABC", 3);
    if (vibeos_inet_recv(&net, s, buf, sizeof(buf)) != 9 ||
        memcmp(buf, "ABCDEFGHI", 9) != 0) {
        return -1;
    }

    /* #245: a held segment whose front an in-order one overlaps. "MNOP" is
     * held at +14; "JKLMN" arrives at +10 and ends past its start. The tail
     * "OP" is new and was dropped with the duplicated "MN". */
    inet_deliver_tcp(&net, 0x0A000202u, 80, our_port, peer_isn + 13, our_isn + 1, 0x18,
                     (const uint8_t *)"MNOP", 4);
    inet_deliver_tcp(&net, 0x0A000202u, 80, our_port, peer_isn + 10, our_isn + 1, 0x18,
                     (const uint8_t *)"JKLMN", 5);
    if (vibeos_inet_recv(&net, s, buf, sizeof(buf)) != 7 ||
        memcmp(buf, "JKLMNOP", 7) != 0) {
        return -1;   /* RED without the fix: "JKLMN" alone, the tail lost */
    }
    return 0;
}

/* #121: a card with no room refuses a segment. With nothing in flight, nothing
 * would ever come to send it again but the timer, which was left unset. */
static int g_inet_refuse;
static int inet_refusing_tx(void *ctx, const void *frame, uint32_t len) {
    return g_inet_refuse ? -1 : inet_capture_tx(ctx, frame, len);
}

static int test_inet_tcp_refused_segment(void) {
    static vibeos_inet_t net;
    static inet_capture_t cap;
    uint32_t our_isn, was;
    uint16_t our_port;
    int s;

    memset(&cap, 0, sizeof(cap));
    g_inet_refuse = 0;
    if (vibeos_inet_init(&net, inet_test_local_mac, inet_refusing_tx, &cap) != 0) {
        return -1;
    }
    vibeos_inet_set_addr(&net, 0x0A00020Fu, 0xFFFFFF00u, 0x0A000202u, 0x0A000203u);
    inet_seed_arp(&net);
    s = vibeos_inet_socket(&net, VIBEOS_INET_SOCK_TCP);
    cap.count = 0;
    if (s < 0 || vibeos_inet_connect(&net, s, 0x0A000202u, 80) != 0) {
        return -1;
    }
    our_isn = inet_rd32(cap.frame[0] + 14 + 20 + 4);
    our_port = inet_rd16(cap.frame[0] + 14 + 20 + 0);
    inet_deliver_tcp(&net, 0x0A000202u, 80, our_port, 0x50000000u, our_isn + 1, 0x12, 0, 0);
    cap.count = 0;
    g_inet_refuse = 1;
    was = net.sockets[s].snd_nxt;
    if (vibeos_inet_send(&net, s, "xyz", 3) != 3 || cap.count != 0u || net.sockets[s].snd_nxt != was) {
        return -2;
    }
    g_inet_refuse = 0;
    vibeos_inet_poll(&net, net.now_ms + 5000u);
    return cap.count == 1u && net.sockets[s].snd_nxt == was + 3u ? 0 : -3;
}

/* #244: a window advertisement is taken only from a segment no older than
 * the last one it was taken from. Every segment used to overwrite it, so a
 * reordered old segment undid a newer advertisement. */
static int test_inet_tcp_stale_window(void) {
    static vibeos_inet_t net;
    static inet_capture_t cap;
    int s, ok;
    uint32_t our_isn, peer_isn = 0x50000000u;
    uint16_t our_port;

    memset(&cap, 0, sizeof(cap));
    if (vibeos_inet_init(&net, inet_test_local_mac, inet_capture_tx, &cap) != 0) {
        return -1;
    }
    vibeos_inet_set_addr(&net, 0x0A00020Fu, 0xFFFFFF00u, 0x0A000202u, 0x0A000203u);
    inet_seed_arp(&net);
    s = vibeos_inet_socket(&net, VIBEOS_INET_SOCK_TCP);
    cap.count = 0;
    if (s < 0 || vibeos_inet_connect(&net, s, 0x0A000202u, 80) != 0) {
        return -1;
    }
    our_isn = inet_rd32(cap.frame[0] + 14 + 20 + 4);
    our_port = inet_rd16(cap.frame[0] + 14 + 20 + 0);
    inet_deliver_tcp(&net, 0x0A000202u, 80, our_port, peer_isn, our_isn + 1, 0x12, 0, 0);
    /* A newer segment opens the window to 8000... */
    g_inet_test_window = 8000;
    inet_deliver_tcp(&net, 0x0A000202u, 80, our_port, peer_isn + 1, our_isn + 1, 0x10, 0, 0);
    ok = net.sockets[s].snd_wnd == 8000u;
    /* We send three bytes; the peer's ACK of them carries 9000... */
    ok = ok && vibeos_inet_send(&net, s, "xyz", 3) == 3;
    g_inet_test_window = 9000;
    inet_deliver_tcp(&net, 0x0A000202u, 80, our_port, peer_isn + 1, our_isn + 4, 0x10, 0, 0);
    ok = ok && net.sockets[s].snd_wnd == 9000u;
    /* ...and an older segment - same sequence, the earlier ACK - arrives late
     * with 100. In the window, so it is believed; but not for the window. */
    g_inet_test_window = 100;
    inet_deliver_tcp(&net, 0x0A000202u, 80, our_port, peer_isn + 1, our_isn + 1, 0x10, 0, 0);
    ok = ok && net.sockets[s].snd_wnd == 9000u && net.tcp_stale_window != 0u;   /* RED without #244 */
    /* A newer segment that shrinks the window is believed. */
    g_inet_test_window = 200;
    inet_deliver_tcp(&net, 0x0A000202u, 80, our_port, peer_isn + 1, our_isn + 4, 0x10, 0, 0);
    ok = ok && net.sockets[s].snd_wnd == 200u;
    g_inet_test_window = 4096;
    return ok ? 0 : -1;
}

/* M-275: what is in flight fits the peer's window, a shut one is probed and
 * not given up on, and what waited goes when it opens. M-276: reading from a
 * full buffer tells the peer there is room. */
static int test_inet_tcp_send_window(void) {
    static vibeos_inet_t net;
    static inet_capture_t cap;
    static uint8_t big[4096];
    static uint8_t got[4096];
    int s, i;
    uint32_t our_isn, peer_isn = 0x50000000u, sent;
    uint16_t our_port;
    uint64_t now = 0;

    memset(&cap, 0, sizeof(cap));
    for (i = 0; i < 4096; i++) {
        big[i] = (uint8_t)(i * 7);
    }
    if (vibeos_inet_init(&net, inet_test_local_mac, inet_capture_tx, &cap) != 0) {
        return -1;
    }
    vibeos_inet_set_addr(&net, 0x0A00020Fu, 0xFFFFFF00u, 0x0A000202u, 0x0A000203u);
    inet_seed_arp(&net);
    s = vibeos_inet_socket(&net, VIBEOS_INET_SOCK_TCP);
    cap.count = 0;
    if (s < 0 || vibeos_inet_connect(&net, s, 0x0A000202u, 80) != 0) {
        return -1;
    }
    our_isn = inet_rd32(cap.frame[0] + 14 + 20 + 4);
    our_port = inet_rd16(cap.frame[0] + 14 + 20 + 0);
    g_inet_test_window = 1500;
    inet_deliver_tcp(&net, 0x0A000202u, 80, our_port, peer_isn, our_isn + 1, 0x12, 0, 0);
    cap.count = 0;
    if (vibeos_inet_send(&net, s, big, 4000) != 4000) {
        return -1;
    }
    sent = 0;
    for (i = 0; i < (int)cap.count; i++) {
        sent += cap.len[i] - 54u;
    }
    if (cap.count != 2 || sent != 1500u) {
        return -1;                       /* all of 4000, before */
    }
    /* All of it acknowledged, and the window shut: nothing more goes... */
    g_inet_test_window = 0;
    cap.count = 0;
    inet_deliver_tcp(&net, 0x0A000202u, 80, our_port, peer_isn + 1, our_isn + 1501, 0x10, 0, 0);
    if (cap.count != 0) {
        return -1;
    }
    /* ...but a byte at a time from the timer, for as long as it is answered. */
    for (i = 0; i < 20; i++) {
        net.arp[VIBEOS_INET_ARP_ENTRIES - 1u].expires_ms = now + 60000u;   /* lasts a minute, this two */
        cap.count = 0;
        now += 7000u;
        vibeos_inet_poll(&net, now);
        if (cap.count < 1 || cap.len[cap.count - 1u] != 55u ||
            inet_rd32(cap.frame[cap.count - 1u] + 14 + 20 + 4) != our_isn + 1501u) {
            return -1;
        }
        inet_deliver_tcp(&net, 0x0A000202u, 80, our_port, peer_isn + 1, our_isn + 1501, 0x10, 0, 0);
    }
    if (net.sockets[s].state != VIBEOS_TCP_ESTABLISHED) {
        return -1;
    }
    /* Open: everything from the byte the peer dropped, at once. */
    g_inet_test_window = 4096;
    cap.count = 0;
    inet_deliver_tcp(&net, 0x0A000202u, 80, our_port, peer_isn + 1, our_isn + 1501, 0x10, 0, 0);
    sent = 0;
    for (i = 0; i < (int)cap.count; i++) {
        sent += cap.len[i] - 54u;
    }
    if (sent != 2500u || inet_rd32(cap.frame[0] + 14 + 20 + 4) != our_isn + 1501u ||
        memcmp(cap.frame[0] + 54, big + 1500, 1024) != 0) {
        return -1;
    }
    inet_deliver_tcp(&net, 0x0A000202u, 80, our_port, peer_isn + 1, our_isn + 4001, 0x10, 0, 0);
    if (net.sockets[s].tx_len != 0u) {
        return -1;
    }
    /* Our own buffer, filled and then read. */
    for (i = 0; i < 8; i++) {
        inet_deliver_tcp(&net, 0x0A000202u, 80, our_port, peer_isn + 1 + 512u * (uint32_t)i,
                         our_isn + 4001, 0x18, big + 512 * i, 512);
    }
    cap.count = 0;
    if (vibeos_inet_recv(&net, s, got, 1000) != 1000 || cap.count != 0 ||
        vibeos_inet_recv(&net, s, got, 1000) != 1000 || cap.count != 1 ||
        inet_rd16(cap.frame[0] + 14 + 20 + 14) != 2000u ||
        vibeos_inet_recv(&net, s, got, 2096) != 2096 || cap.count != 1) {
        return -1;
    }
    return 0;
}

/* #243, #232: a segment outside the receive window touches nothing. Its ACK
 * used to be applied first, so a stale segment with a plausible ACK freed
 * queued bytes; and a handshake's final ACK completed it whatever its
 * sequence. */
static int test_inet_tcp_unacceptable_segment(void) {
    static vibeos_inet_t net;
    static inet_capture_t cap;
    int s, srv, ok;
    uint32_t our_isn, child_isn, peer_isn = 0x48000000u;
    uint16_t our_port;

    g_inet_test_window = 4096;           /* whatever the test before left */
    memset(&cap, 0, sizeof(cap));
    if (vibeos_inet_init(&net, inet_test_local_mac, inet_capture_tx, &cap) != 0) {
        return -1;
    }
    vibeos_inet_set_addr(&net, 0x0A00020Fu, 0xFFFFFF00u, 0x0A000202u, 0x0A000203u);
    inet_seed_arp(&net);
    s = vibeos_inet_socket(&net, VIBEOS_INET_SOCK_TCP);
    cap.count = 0;
    if (s < 0 || vibeos_inet_connect(&net, s, 0x0A000202u, 80) != 0) {
        return -1;
    }
    our_isn = inet_rd32(cap.frame[0] + 14 + 20 + 4);
    our_port = inet_rd16(cap.frame[0] + 14 + 20 + 0);
    inet_deliver_tcp(&net, 0x0A000202u, 80, our_port, peer_isn, our_isn + 1, 0x12, 0, 0);
    ok = vibeos_inet_send(&net, s, "abcdef", 6) == 6 && net.sockets[s].tx_len == 6u;
    /* An ACK of all six from a sequence far outside the window. */
    cap.count = 0;
    inet_deliver_tcp(&net, 0x0A000202u, 80, our_port, peer_isn + 1u + 100000u, our_isn + 7, 0x10, 0, 0);
    ok = ok && net.sockets[s].tx_len == 6u && net.sockets[s].snd_una == our_isn + 1u &&
         net.tcp_unacceptable == 1u && cap.count == 1;   /* RED without #243 */
    /* The same ACK in the window is believed. */
    inet_deliver_tcp(&net, 0x0A000202u, 80, our_port, peer_isn + 1u, our_isn + 7, 0x10, 0, 0);
    ok = ok && net.sockets[s].tx_len == 0u;
    /* Data past the window takes none of the slots for what arrives early
     * (M-277): four such segments from anybody used to fill them. */
    inet_deliver_tcp(&net, 0x0A000202u, 80, our_port, peer_isn + 1u + 50000u, our_isn + 7, 0x18,
                     (const uint8_t *)"junk", 4);
    ok = ok && !net.sockets[s].ooo[0].used;

    /* #232: the final ACK of a handshake with the wrong sequence. */
    srv = vibeos_inet_socket(&net, VIBEOS_INET_SOCK_TCP);
    ok = ok && srv >= 0 && vibeos_inet_bind(&net, srv, 8080) == 0 && vibeos_inet_listen(&net, srv) == 0;
    cap.count = 0;
    inet_deliver_tcp(&net, 0x0A000202u, 41000, 8080, 0x900u, 0, 0x02, 0, 0);
    ok = ok && cap.count == 1;
    child_isn = inet_rd32(cap.frame[0] + 14 + 20 + 4);
    inet_deliver_tcp(&net, 0x0A000202u, 41000, 8080, 0x900u + 50000u, child_isn + 1, 0x10, 0, 0);
    ok = ok && net.sockets[srv].backlog_len == 0u;   /* RED without #232 */
    inet_deliver_tcp(&net, 0x0A000202u, 41000, 8080, 0x901u, child_isn + 1, 0x10, 0, 0);
    ok = ok && net.sockets[srv].backlog_len == 1u;
    return ok ? 0 : -1;
}

/* M-005: a RST is believed only when it could have come from the peer.
 *
 * tcp_input closed any connection a RST matched by address and ports, so anybody
 * able to put a packet on the path could end a connection without knowing where
 * its byte stream was. RFC 5961 section 3.2 is the rule used: in a synchronized
 * state a RST whose sequence number is exactly the next byte expected resets the
 * connection; one elsewhere in the receive window is answered with an ACK (a
 * genuine peer then sends the exact RST), and one outside it is dropped. In
 * SYN_SENT the RST must acknowledge our SYN. A listening socket has no
 * connection to reset, and used to be closed by any RST to its port.
 *
 * Each step asserts the state *and* what was sent, because "still established"
 * alone passes a stack that ignores every RST. */
static int test_inet_tcp_rst_needs_sequence(void) {
    static vibeos_inet_t net;
    static inet_capture_t cap;
    int s, srv;
    uint32_t our_isn, peer_isn = 0x60000000u;
    uint16_t our_port;

    memset(&cap, 0, sizeof(cap));
    if (vibeos_inet_init(&net, inet_test_local_mac, inet_capture_tx, &cap) != 0) {
        return -1;
    }
    vibeos_inet_set_addr(&net, 0x0A00020Fu, 0xFFFFFF00u, 0x0A000202u, 0x0A000203u);
    inet_seed_arp(&net);

    s = vibeos_inet_socket(&net, VIBEOS_INET_SOCK_TCP);
    cap.count = 0;
    if (s < 0 || vibeos_inet_connect(&net, s, 0x0A000202u, 80) != 0) {
        return -1;
    }
    our_isn = inet_rd32(cap.frame[0] + 14 + 20 + 4);
    our_port = inet_rd16(cap.frame[0] + 14 + 20 + 0);

    /* SYN_SENT: a RST|ACK acknowledging something other than our SYN is not an
     * answer to it. */
    cap.count = 0;
    inet_deliver_tcp(&net, 0x0A000202u, 80, our_port, 0, our_isn + 99, 0x14, 0, 0);
    if (vibeos_inet_socket_state(&net, s) != VIBEOS_TCP_SYN_SENT || cap.count != 0) {
        return -1;
    }

    inet_deliver_tcp(&net, 0x0A000202u, 80, our_port, peer_isn, our_isn + 1, 0x12, 0, 0);
    if (vibeos_inet_socket_state(&net, s) != VIBEOS_TCP_ESTABLISHED) {
        return -1;
    }
    /* rcv_nxt is now peer_isn + 1. */

    /* Far outside the window: dropped, and nothing sent. */
    cap.count = 0;
    inet_deliver_tcp(&net, 0x0A000202u, 80, our_port, peer_isn + 1 + 0x40000000u,
                     our_isn + 1, 0x04, 0, 0);
    if (vibeos_inet_socket_state(&net, s) != VIBEOS_TCP_ESTABLISHED || cap.count != 0) {
        return -1;
    }

    /* Behind rcv_nxt - a wrapped difference must not read as "in window". */
    cap.count = 0;
    inet_deliver_tcp(&net, 0x0A000202u, 80, our_port, peer_isn, our_isn + 1, 0x04, 0, 0);
    if (vibeos_inet_socket_state(&net, s) != VIBEOS_TCP_ESTABLISHED || cap.count != 0) {
        return -1;
    }

    /* In the window but not exact: a challenge ACK naming the byte expected. */
    cap.count = 0;
    inet_deliver_tcp(&net, 0x0A000202u, 80, our_port, peer_isn + 1 + 10,
                     our_isn + 1, 0x04, 0, 0);
    if (vibeos_inet_socket_state(&net, s) != VIBEOS_TCP_ESTABLISHED || cap.count != 1) {
        return -1;
    }
    if ((cap.frame[0][14 + 20 + 13] & 0x14) != 0x10 ||
        inet_rd32(cap.frame[0] + 14 + 20 + 8) != peer_isn + 1) {
        return -1;
    }

    /* Exactly rcv_nxt: the connection is reset. */
    inet_deliver_tcp(&net, 0x0A000202u, 80, our_port, peer_isn + 1, our_isn + 1, 0x04, 0, 0);
    if (vibeos_inet_socket_state(&net, s) != VIBEOS_TCP_CLOSED) {
        return -1;
    }

    /* SYN_SENT again: a RST|ACK that does acknowledge our SYN is the refusal it
     * looks like - this is how a connect to a closed port ends. */
    s = vibeos_inet_socket(&net, VIBEOS_INET_SOCK_TCP);
    cap.count = 0;
    if (s < 0 || vibeos_inet_connect(&net, s, 0x0A000202u, 81) != 0) {
        return -1;
    }
    our_isn = inet_rd32(cap.frame[0] + 14 + 20 + 4);
    our_port = inet_rd16(cap.frame[0] + 14 + 20 + 0);
    inet_deliver_tcp(&net, 0x0A000202u, 81, our_port, 0, our_isn + 1, 0x14, 0, 0);
    if (vibeos_inet_socket_state(&net, s) != VIBEOS_TCP_CLOSED) {
        return -1;
    }

    /* A listening socket: nothing to reset. */
    srv = vibeos_inet_socket(&net, VIBEOS_INET_SOCK_TCP);
    if (srv < 0 || vibeos_inet_bind(&net, srv, 8080) != 0 ||
        vibeos_inet_listen(&net, srv) != 0) {
        return -1;
    }
    cap.count = 0;
    inet_deliver_tcp(&net, 0x0A000202u, 40000, 8080, 0x1234u, 0, 0x04, 0, 0);
    if (vibeos_inet_socket_state(&net, srv) != VIBEOS_TCP_LISTEN || cap.count != 0) {
        return -1;
    }
    return 0;
}

/* H-008: an initial sequence number must not be computable from the clock.
 *
 * connect() used ISN = 0x1000 + now_ms and a listening socket 0x2000 + now_ms,
 * so anybody who could forge a packet could also forge the ACK that completes
 * a handshake - and then knew the sequence number the stack would accept data
 * at. RFC 6528: ISN = timer + F(connection 4-tuple, secret key).
 *
 * What a test can assert about that without asserting randomness:
 *   - the same key, time and tuple give the same ISN, so the checks below are
 *     about the inputs and not noise;
 *   - a different key gives a different ISN - the secret actually matters;
 *   - a different tuple gives a different ISN;
 *   - it is not the bare clock value any more.
 * Both directions: connect, and the SYN|ACK a listening socket answers with. */
static uint32_t inet_isn_after_connect(vibeos_inet_t *net, inet_capture_t *cap,
                                       uint64_t k0, uint64_t k1, uint16_t rport) {
    int s;

    memset(cap, 0, sizeof(*cap));
    if (vibeos_inet_init(net, inet_test_local_mac, inet_capture_tx, cap) != 0) {
        return 0;
    }
    vibeos_inet_set_addr(net, 0x0A00020Fu, 0xFFFFFF00u, 0x0A000202u, 0x0A000203u);
    vibeos_inet_set_secret(net, k0, k1);
    inet_seed_arp(net);
    net->now_ms = 5000u;
    s = vibeos_inet_socket(net, VIBEOS_INET_SOCK_TCP);
    if (s < 0 || vibeos_inet_bind(net, s, 5555) != 0) {
        return 0;
    }
    cap->count = 0;
    if (vibeos_inet_connect(net, s, 0x0A000202u, rport) != 0 || cap->count != 1) {
        return 0;
    }
    return inet_rd32(cap->frame[0] + 14 + 20 + 4);
}

static uint32_t inet_isn_after_syn(vibeos_inet_t *net, inet_capture_t *cap,
                                   uint64_t k0, uint64_t k1) {
    int srv;

    memset(cap, 0, sizeof(*cap));
    if (vibeos_inet_init(net, inet_test_local_mac, inet_capture_tx, cap) != 0) {
        return 0;
    }
    vibeos_inet_set_addr(net, 0x0A00020Fu, 0xFFFFFF00u, 0x0A000202u, 0x0A000203u);
    vibeos_inet_set_secret(net, k0, k1);
    inet_seed_arp(net);
    net->now_ms = 5000u;
    srv = vibeos_inet_socket(net, VIBEOS_INET_SOCK_TCP);
    if (srv < 0 || vibeos_inet_bind(net, srv, 8080) != 0 || vibeos_inet_listen(net, srv) != 0) {
        return 0;
    }
    cap->count = 0;
    inet_deliver_tcp(net, 0x0A000202u, 40000, 8080, 0x900u, 0, 0x02, 0, 0);
    if (cap->count != 1 || (cap->frame[0][14 + 20 + 13] & 0x12) != 0x12) {
        return 0;
    }
    return inet_rd32(cap->frame[0] + 14 + 20 + 4);
}

static int test_inet_tcp_isn_depends_on_secret(void) {
    static vibeos_inet_t net;
    static inet_capture_t cap;
    uint32_t a, a_again, other_key, other_port, syn_a, syn_b;

    a = inet_isn_after_connect(&net, &cap, 0x0123456789ABCDEFull, 0x1122334455667788ull, 80);
    a_again = inet_isn_after_connect(&net, &cap, 0x0123456789ABCDEFull, 0x1122334455667788ull, 80);
    other_key = inet_isn_after_connect(&net, &cap, 0xFEDCBA9876543210ull, 0x8877665544332211ull, 80);
    other_port = inet_isn_after_connect(&net, &cap, 0x0123456789ABCDEFull, 0x1122334455667788ull, 81);
    if (a == 0u || a_again != a) {
        return -1;   /* not deterministic in its inputs, or the setup failed */
    }
    if (a == 0x1000u + 5000u) {
        return -1;   /* the bare clock */
    }
    if (other_key == a || other_port == a) {
        return -1;
    }

    syn_a = inet_isn_after_syn(&net, &cap, 0x0123456789ABCDEFull, 0x1122334455667788ull);
    syn_b = inet_isn_after_syn(&net, &cap, 0xFEDCBA9876543210ull, 0x8877665544332211ull);
    if (syn_a == 0u || syn_b == 0u || syn_a == syn_b || syn_a == 0x2000u + 5000u) {
        return -1;
    }
    return 0;
}

/* M-007: a DNS answer is believed only if it answers the query that was sent.
 *
 * dns_input accepted any datagram to the fixed local port 0xC353 whose id
 * matched, and the id advanced by a constant - so an attacker who could put a
 * packet on the path, from anywhere, could answer before the server did and
 * the address went into the cache. udp_input did not even pass the source.
 *
 * The id and port are read from the query as captured on the wire, the way a
 * server - or an attacker - would see them, not from the stack's own fields. */
static uint32_t inet_dns_reply(uint8_t *dns, uint16_t id, const char *l1, const char *l2,
                               uint32_t answer) {
    uint32_t o = 12;
    uint32_t n1 = (uint32_t)strlen(l1), n2 = (uint32_t)strlen(l2);

    memset(dns, 0, 128);
    inet_wr16(dns + 0, id);
    inet_wr16(dns + 2, 0x8180u);
    inet_wr16(dns + 4, 1);
    inet_wr16(dns + 6, 1);
    dns[o++] = (uint8_t)n1; memcpy(dns + o, l1, n1); o += n1;
    dns[o++] = (uint8_t)n2; memcpy(dns + o, l2, n2); o += n2;
    dns[o++] = 0;
    inet_wr16(dns + o, 1); o += 2;
    inet_wr16(dns + o, 1); o += 2;
    dns[o++] = 0xC0; dns[o++] = 0x0C;
    inet_wr16(dns + o, 1); o += 2;
    inet_wr16(dns + o, 1); o += 2;
    inet_wr32(dns + o, 60); o += 4;
    inet_wr16(dns + o, 4); o += 2;
    inet_wr32(dns + o, answer); o += 4;
    return o;
}

static int inet_dns_query_ids(vibeos_inet_t *net, inet_capture_t *cap, uint64_t k0,
                              uint64_t k1, uint16_t *id, uint16_t *port) {
    memset(cap, 0, sizeof(*cap));
    if (vibeos_inet_init(net, inet_test_local_mac, inet_capture_tx, cap) != 0) {
        return -1;
    }
    /* The DNS server is the gateway here, because that is the one address
     * inet_seed_arp teaches the stack. With a separate server the one frame
     * captured was the ARP request for it, the "id" and "port" read from it
     * were zero, and the first version of this test was red for that reason
     * rather than for the defect. The frame is checked below so it cannot be
     * again. */
    vibeos_inet_set_addr(net, 0x0A00020Fu, 0xFFFFFF00u, 0x0A000202u, 0x0A000202u);
    vibeos_inet_set_secret(net, k0, k1);
    inet_seed_arp(net);
    net->now_ms = 5000u;
    cap->count = 0;
    if (vibeos_inet_resolve(net, "example.test") != 0 || cap->count != 1) {
        return -1;
    }
    if (inet_rd16(cap->frame[0] + 12) != 0x0800u || cap->frame[0][14 + 9] != 17u ||
        inet_rd16(cap->frame[0] + 14 + 20 + 2) != 53u) {
        return -1;   /* not a UDP datagram to port 53: not the query */
    }
    *port = inet_rd16(cap->frame[0] + 14 + 20 + 0);
    *id = inet_rd16(cap->frame[0] + 14 + 20 + 8);
    return 0;
}

/* An echo request, checksummed unless `bad`, delivered with `frag` as the IPv4
 * flags-and-offset word; 1 if it was answered. */
static int inet_echo_answered(vibeos_inet_t *net, inet_capture_t *cap, uint16_t frag, int bad) {
    uint8_t icmp[16];

    memset(icmp, 0, sizeof(icmp));
    icmp[0] = 8;
    inet_wr16(icmp + 4, 0x1234);
    inet_wr16(icmp + 6, 1);
    inet_wr16(icmp + 2, (uint16_t)(vibeos_inet_checksum(icmp, sizeof(icmp)) ^ (bad ? 0x0101u : 0u)));
    cap->count = 0;
    inet_deliver_frag(net, 0x0A000202u, 0x0A00020Fu, 1, icmp, sizeof(icmp), frag);
    return cap->count == 1 && cap->frame[0][14 + 9] == 1 && cap->frame[0][14 + 20] == 0;
}

/* The review's findings on the stack's input (#14, #15, #62, #63). */
static int test_inet_input_review(void) {
    static vibeos_inet_t net;
    static inet_capture_t cap;
    vibeos_inet_socket_t *s;
    uint8_t reply[16];
    uint16_t id, seq;
    int k;

    memset(&cap, 0, sizeof(cap));
    if (vibeos_inet_init(&net, inet_test_local_mac, inet_capture_tx, &cap) != 0) {
        return -1;
    }
    vibeos_inet_set_addr(&net, 0x0A00020Fu, 0xFFFFFF00u, 0x0A000202u, 0x0A000202u);
    inet_seed_arp(&net);
    if (!inet_echo_answered(&net, &cap, 0x4000u /* DF */, 0)) {
        return -1;   /* the control: a whole datagram is answered */
    }
    if (inet_echo_answered(&net, &cap, 0x2000u /* MF, offset 0 */, 0)) {
        return -2;   /* #15: a first fragment is not a datagram */
    }
    if (inet_echo_answered(&net, &cap, 0, 1)) {
        return -3;   /* #62: nor is a message with a wrong checksum answered */
    }

    /* #63: a reply to an earlier probe does not complete the current one. */
    cap.count = 0;
    if (vibeos_inet_ping(&net, 0x0A000202u) != 0 || cap.count != 1) {
        return -4;
    }
    id = inet_rd16(cap.frame[0] + 14 + 20 + 4);
    seq = inet_rd16(cap.frame[0] + 14 + 20 + 6);
    for (k = 0; k < 2; k++) {
        memset(reply, 0, sizeof(reply));
        inet_wr16(reply + 4, id);
        inet_wr16(reply + 6, (uint16_t)(k == 0 ? seq + 7u : seq));
        inet_wr16(reply + 2, vibeos_inet_checksum(reply, sizeof(reply)));
        inet_deliver(&net, 0x0A000202u, 0x0A00020Fu, 1, reply, sizeof(reply));
        if ((vibeos_inet_ping_result(&net, 0) == 0) != (k == 1)) {
            return -5 - k;
        }
    }

    /* #14: an ACK past snd_nxt is not taken. */
    k = vibeos_inet_socket(&net, VIBEOS_INET_SOCK_TCP);
    if (k < 0) {
        return -7;
    }
    s = &net.sockets[k];
    s->state = VIBEOS_TCP_ESTABLISHED;
    s->local_port = 7000;
    s->remote_ip = 0x0A000202u;
    s->remote_port = 5000;
    s->snd_una = s->snd_nxt = 1000u;
    s->rcv_nxt = 50u;
    s->tx_len = 0;
    inet_deliver_tcp(&net, 0x0A000202u, 5000, 7000, 50u, 1002u, 0x10 /* ACK */, 0, 0);
    if (s->snd_una != 1000u) {
        return -8;
    }

    /* #65: a datagram to this machine's address is not for a socket bound to
     * 127.0.0.1, and a connected socket hears only its peer. */
    {
        uint8_t buf[16];
        uint32_t from = 0;
        uint16_t fport = 0;
        int lo = vibeos_inet_socket(&net, VIBEOS_INET_SOCK_UDP);
        int cn = vibeos_inet_socket(&net, VIBEOS_INET_SOCK_UDP);

        if (lo < 0 || cn < 0 || vibeos_inet_bind_addr(&net, lo, 0x7F000001u, 6100) != 0 ||
            vibeos_inet_bind(&net, cn, 6101) != 0 || vibeos_inet_connect(&net, cn, 0x0A000202u, 53) != 0) {
            return -9;
        }
        inet_deliver_udp(&net, 0x0A000202u, 99, 6100, (const uint8_t *)"a", 1);
        if (vibeos_inet_recvfrom(&net, lo, buf, sizeof(buf), &from, &fport) != -VIBEOS_INET_EAGAIN) {
            return -10;
        }
        inet_deliver_udp(&net, 0x0A000202u, 99, 6101, (const uint8_t *)"b", 1);
        if (vibeos_inet_recvfrom(&net, cn, buf, sizeof(buf), &from, &fport) != -VIBEOS_INET_EAGAIN) {
            return -11;
        }
        inet_deliver_udp(&net, 0x0A000202u, 53, 6101, (const uint8_t *)"c", 1);
        if (vibeos_inet_recvfrom(&net, cn, buf, sizeof(buf), &from, &fport) != 1 || buf[0] != 'c') {
            return -12;
        }
    }

    /* #66: nor is a SYN for this machine's address answered by a listener
     * bound to 127.0.0.1. */
    {
        int l = vibeos_inet_socket(&net, VIBEOS_INET_SOCK_TCP);
        uint32_t i;

        if (l < 0 || vibeos_inet_bind_addr(&net, l, 0x7F000001u, 7100) != 0 || vibeos_inet_listen(&net, l) != 0) {
            return -13;
        }
        cap.count = 0;
        inet_deliver_tcp(&net, 0x0A000202u, 5100, 7100, 1u, 0u, 0x02 /* SYN */, 0, 0);
        for (i = 0; i < cap.count; i++) {
            if (cap.frame[i][14 + 9] == 6u && (cap.frame[i][14 + 20 + 13] & 0x12u) == 0x12u) {
                return -14;
            }
        }
    }

    /* #60: SO_REUSEPORT on both shares a port, listening too; on one only it
     * does not. */
    {
        int a1 = vibeos_inet_socket(&net, VIBEOS_INET_SOCK_TCP);
        int a2 = vibeos_inet_socket(&net, VIBEOS_INET_SOCK_TCP);
        int a3 = vibeos_inet_socket(&net, VIBEOS_INET_SOCK_TCP);

        if (a1 < 0 || a2 < 0 || a3 < 0 ||
            vibeos_inet_set_reuse(&net, a1, (int)VIBEOS_INET_REUSE_PORT, 0u) != 0 ||
            vibeos_inet_set_reuse(&net, a2, (int)VIBEOS_INET_REUSE_PORT, 0u) != 0 ||
            vibeos_inet_bind_addr(&net, a1, 0, 7200) != 0 || vibeos_inet_listen(&net, a1) != 0 ||
            vibeos_inet_bind_addr(&net, a2, 0, 7200) != 0 || vibeos_inet_listen(&net, a2) != 0) {
            return -15;
        }
        if (vibeos_inet_bind_addr(&net, a3, 0, 7200) == 0) {
            return -16;
        }
        /* M-130: asking is not enough when the socket is another user's. */
        if (vibeos_inet_set_reuse(&net, a3, (int)VIBEOS_INET_REUSE_PORT, 1000u) != 0 ||
            vibeos_inet_bind_addr(&net, a3, 0, 7200) == 0) {
            return -17;
        }
    }
    return 0;
}

/* A reply to example.test whose records are the bytes given after the question. */
static uint32_t inet_dns_records(uint8_t *dns, uint16_t id, uint16_t flags, uint16_t an,
                                 const uint8_t *rr, uint32_t rrlen) {
    static const uint8_t q[] = {7, 'e', 'x', 'a', 'm', 'p', 'l', 'e', 4, 't', 'e', 's', 't', 0, 0, 1, 0, 1};

    memset(dns, 0, 256);
    inet_wr16(dns + 0, id);
    inet_wr16(dns + 2, flags);
    inet_wr16(dns + 4, 1);
    inet_wr16(dns + 6, an);
    memcpy(dns + 12, q, sizeof(q));
    memcpy(dns + 12 + sizeof(q), rr, rrlen);
    return 12u + (uint32_t)sizeof(q) + rrlen;
}

/* The review's findings on DNS answers (#16, #69). */
static int test_inet_dns_answer_review(void) {
    static vibeos_inet_t net;
    static inet_capture_t cap;
    uint8_t dns[256];
    uint32_t n, ip = 0;
    uint16_t id, port;
    /* An A record for the name asked (a pointer to the question at 12). */
    static const uint8_t a_rec[] = {0xC0, 12, 0, 1, 0, 1, 0, 0, 0, 60, 0, 4, 192, 0, 2, 1};
    /* The same, class CH. */
    static const uint8_t ch_rec[] = {0xC0, 12, 0, 1, 0, 3, 0, 0, 0, 60, 0, 4, 192, 0, 2, 1};
    /* An A record for another name, "other". */
    static const uint8_t other[] = {5, 'o', 't', 'h', 'e', 'r', 0, 0, 1, 0, 1, 0, 0, 0, 60, 0, 4, 192, 0, 2, 1};
    /* A CNAME from the name asked to "alias.test", then an A record for the alias,
     * whose owner points at the CNAME's data (at 12 + 18 + 12 = 42). */
    static const uint8_t chain[] = {0xC0, 12, 0, 5, 0, 1, 0, 0, 0, 60, 0, 8, 5, 'a', 'l', 'i', 'a', 's', 0xC0, 20,
                                    0xC0, 42, 0, 1, 0, 1, 0, 0, 0, 60, 0, 4, 192, 0, 2, 9};
    struct {
        uint16_t flags, an;
        const uint8_t *rr;
        uint32_t rrlen;
        uint32_t want;
    } c[] = {
        { 0x8180u, 1, a_rec, sizeof(a_rec), 0xC0000201u },   /* the control */
        { 0x8380u, 1, a_rec, sizeof(a_rec), 0 },             /* #69: truncated */
        { 0x8183u, 1, a_rec, sizeof(a_rec), 0 },             /* #69: NXDOMAIN */
        { 0x8180u, 1, ch_rec, sizeof(ch_rec), 0 },           /* #16: not class IN */
        { 0x8180u, 1, other, sizeof(other), 0 },             /* #16: another name */
        { 0x8180u, 2, chain, sizeof(chain), 0xC0000209u },   /* #16: an alias, followed */
    };
    uint32_t i;

    for (i = 0; i < sizeof(c) / sizeof(c[0]); i++) {
        if (inet_dns_query_ids(&net, &cap, 0x0123456789ABCDEFull + i, 0x1122334455667788ull,
                               &id, &port) != 0) {
            return -1;
        }
        n = inet_dns_records(dns, id, c[i].flags, c[i].an, c[i].rr, c[i].rrlen);
        inet_deliver_udp(&net, 0x0A000202u, 53, port, dns, n);
        ip = 0;
        if (c[i].want != 0u ? (vibeos_inet_resolve_result(&net, &ip) != 0 || ip != c[i].want)
                            : vibeos_inet_resolve_result(&net, &ip) != -VIBEOS_INET_ETIMEDOUT) {
            return -2 - (int)i;
        }
    }
    return 0;
}

static int test_inet_dns_reply_must_match_query(void) {
    static vibeos_inet_t net;
    static inet_capture_t cap;
    uint8_t dns[128];
    uint32_t n, ip = 0;
    uint16_t id, port, id2, port2;

    if (inet_dns_query_ids(&net, &cap, 0x0123456789ABCDEFull, 0x1122334455667788ull,
                           &id, &port) != 0) {
        return -1;
    }

    /* Right id and port, wrong sender. */
    n = inet_dns_reply(dns, id, "example", "test", 0x06060606u);
    inet_deliver_udp(&net, 0x0A000209u, 53, port, dns, n);
    if (vibeos_inet_resolve_result(&net, &ip) != -VIBEOS_INET_EAGAIN) {
        return -1;
    }
    /* Right sender, not from port 53. */
    inet_deliver_udp(&net, 0x0A000202u, 5353, port, dns, n);
    if (vibeos_inet_resolve_result(&net, &ip) != -VIBEOS_INET_EAGAIN) {
        return -1;
    }
    /* Right sender and port, an answer to a different question. */
    n = inet_dns_reply(dns, id, "attacker", "test", 0x06060606u);
    inet_deliver_udp(&net, 0x0A000202u, 53, port, dns, n);
    if (vibeos_inet_resolve_result(&net, &ip) != -VIBEOS_INET_EAGAIN) {
        return -1;
    }
    /* The genuine answer: sender, port, id and question all match. */
    n = inet_dns_reply(dns, id, "example", "test", 0xC0000201u);
    inet_deliver_udp(&net, 0x0A000202u, 53, port, dns, n);
    if (vibeos_inet_resolve_result(&net, &ip) != 0 || ip != 0xC0000201u) {
        return -1;
    }

    /* Id and port come from the secret: another key, same name and time, gives
     * a different pair. The old scheme gave 0x1235 from 0xC353 every boot. */
    if (inet_dns_query_ids(&net, &cap, 0xFEDCBA9876543210ull, 0x8877665544332211ull,
                           &id2, &port2) != 0) {
        return -1;
    }
    if (id2 == id && port2 == port) {
        return -1;
    }
    if (port == 0xC353u && id == 0x1235u) {
        return -1;
    }
    return 0;
}

/* H-009: a DHCP reply is believed only if it belongs to this client's
 * transaction with the server it chose.
 *
 * The xid was 0x56494245 mixed with two bytes of the MAC, and dhcp_input
 * checked only that, the magic cookie and the state. Any host on the segment
 * could answer the DISCOVER, or send an ACK to a renewing client from nowhere,
 * and set the address, gateway and DNS; a NAK from anyone dropped the lease.
 *
 * The xid is read off the captured DISCOVER, as a server or an attacker would.
 * What a client cannot stop, and this does not pretend to: an attacker on the
 * segment sees the broadcast DISCOVER and can answer first with an OFFER that
 * is otherwise valid. The checks narrow the attack to that race. */
static uint32_t inet_dhcp_msg(uint8_t *b, uint32_t xid, uint8_t type, uint32_t yiaddr,
                              const uint8_t *chaddr, uint32_t server) {
    uint32_t o = 240u;

    memset(b, 0, 300);
    b[0] = 2; b[1] = 1; b[2] = 6;
    inet_wr32(b + 4, xid);
    inet_wr32(b + 16, yiaddr);
    memcpy(b + 28, chaddr, 6);
    inet_wr32(b + 236, 0x63825363u);
    b[o++] = 53; b[o++] = 1; b[o++] = type;
    if (server != 0u) {
        b[o++] = 54; b[o++] = 4; inet_wr32(b + o, server); o += 4;
    }
    b[o++] = 1; b[o++] = 4; inet_wr32(b + o, 0xFFFFFF00u); o += 4;
    b[o++] = 3; b[o++] = 4; inet_wr32(b + o, 0x0A000202u); o += 4;
    b[o++] = 255;
    return o;
}

static uint32_t inet_dhcp_start_xid(vibeos_inet_t *net, inet_capture_t *cap,
                                    uint64_t k0, uint64_t k1) {
    memset(cap, 0, sizeof(*cap));
    if (vibeos_inet_init(net, inet_test_local_mac, inet_capture_tx, cap) != 0) {
        return 0;
    }
    vibeos_inet_set_secret(net, k0, k1);
    net->now_ms = 5000u;
    cap->count = 0;
    if (vibeos_inet_dhcp_start(net) != 0 || cap->count != 1u) {
        return 0;
    }
    if (inet_rd16(cap->frame[0] + 14 + 20 + 2) != 67u) {
        return 0;   /* not the DISCOVER */
    }
    return inet_rd32(cap->frame[0] + 14 + 20 + 8 + 4);
}

static int test_inet_dhcp_reply_must_match_transaction(void) {
    static vibeos_inet_t net;
    static inet_capture_t cap;
    static const uint8_t other_mac[6] = {0x02, 0x00, 0x00, 0x00, 0x00, 0x99};
    uint8_t b[300];
    uint32_t n, xid, xid2;
    const uint32_t srv = 0x0A000202u, rogue = 0x0A000299u;

    xid2 = inet_dhcp_start_xid(&net, &cap, 0xFEDCBA9876543210ull, 0x8877665544332211ull);
    xid = inet_dhcp_start_xid(&net, &cap, 0x0123456789ABCDEFull, 0x1122334455667788ull);
    if (xid == 0u || xid2 == 0u || xid == xid2) {
        return -1;   /* the xid must depend on the secret */
    }

    /* OFFERs that are not for this client, not from a server port, or name no
     * server: ignored. */
    n = inet_dhcp_msg(b, xid, 2, 0x0A00020Fu, other_mac, srv);
    inet_deliver_udp(&net, srv, 67, 68, b, n);
    if (net.dhcp_state != 1u) {
        return -1;
    }
    n = inet_dhcp_msg(b, xid, 2, 0x0A00020Fu, inet_test_local_mac, srv);
    inet_deliver_udp(&net, srv, 5555, 68, b, n);
    if (net.dhcp_state != 1u) {
        return -1;
    }
    n = inet_dhcp_msg(b, xid, 2, 0x0A00020Fu, inet_test_local_mac, 0u);
    inet_deliver_udp(&net, srv, 67, 68, b, n);
    if (net.dhcp_state != 1u) {
        return -1;
    }

    /* The genuine OFFER. */
    n = inet_dhcp_msg(b, xid, 2, 0x0A00020Fu, inet_test_local_mac, srv);
    inet_deliver_udp(&net, srv, 67, 68, b, n);
    if (net.dhcp_state != 2u) {
        return -1;
    }

    /* An ACK from a server that was not chosen, and one for an address that was
     * not offered: neither binds. */
    n = inet_dhcp_msg(b, xid, 5, 0x0A00020Fu, inet_test_local_mac, rogue);
    inet_deliver_udp(&net, rogue, 67, 68, b, n);
    if (vibeos_inet_dhcp_bound(&net)) {
        return -1;
    }
    n = inet_dhcp_msg(b, xid, 5, 0x0A000263u, inet_test_local_mac, srv);
    inet_deliver_udp(&net, srv, 67, 68, b, n);
    if (vibeos_inet_dhcp_bound(&net)) {
        return -1;
    }

    /* The genuine ACK. */
    n = inet_dhcp_msg(b, xid, 5, 0x0A00020Fu, inet_test_local_mac, srv);
    inet_deliver_udp(&net, srv, 67, 68, b, n);
    if (!vibeos_inet_dhcp_bound(&net) || net.ip != 0x0A00020Fu) {
        return -1;
    }

    /* A NAK from somebody else must not drop the lease. */
    n = inet_dhcp_msg(b, xid, 6, 0u, inet_test_local_mac, rogue);
    inet_deliver_udp(&net, rogue, 67, 68, b, n);
    if (!vibeos_inet_dhcp_bound(&net) || net.ip != 0x0A00020Fu) {
        return -1;
    }
    return 0;
}

/* M-008: nobody can repoint a neighbour the stack already knows.
 *
 * arp_input inserted every sender it saw and arp_insert overwrote an existing
 * entry, so a gratuitous ARP from any host on the segment made itself the
 * gateway: every packet to the outside went to it. Now an entry's hardware
 * address changes only through a reply to a request the stack sent; a new
 * entry is learned from such a reply or from a request addressed to this host.
 *
 * The check is where the traffic actually goes: the destination MAC of the next
 * packet sent through the gateway. */
static void inet_arp_frame(vibeos_inet_t *net, uint16_t op, const uint8_t *sha,
                           uint32_t spa, uint32_t tpa) {
    uint8_t f[64];
    memset(f, 0, sizeof(f));
    memcpy(f, inet_test_local_mac, 6);
    memcpy(f + 6, sha, 6);
    inet_wr16(f + 12, 0x0806);
    inet_wr16(f + 14, 1);
    inet_wr16(f + 16, 0x0800);
    f[18] = 6;
    f[19] = 4;
    inet_wr16(f + 20, op);
    memcpy(f + 22, sha, 6);
    inet_wr32(f + 28, spa);
    inet_wr32(f + 38, tpa);
    (void)vibeos_inet_input(net, f, 14 + 28);
}

static int inet_ping_mac_is(vibeos_inet_t *net, inet_capture_t *cap, uint32_t dst,
                            const uint8_t *mac) {
    cap->count = 0;
    (void)vibeos_inet_ping(net, dst);
    if (cap->count < 1) {
        return 0;
    }
    return memcmp(cap->frame[cap->count - 1], mac, 6) == 0 &&
           inet_rd16(cap->frame[cap->count - 1] + 12) == 0x0800u;
}

static int test_inet_arp_cache_not_overwritten(void) {
    static vibeos_inet_t net;
    static inet_capture_t cap;
    static const uint8_t attacker[6] = {0x02, 0xBA, 0xDB, 0xAD, 0x00, 0x01};
    static const uint8_t host77[6] = {0x02, 0x77, 0x77, 0x77, 0x77, 0x77};

    memset(&cap, 0, sizeof(cap));
    if (vibeos_inet_init(&net, inet_test_local_mac, inet_capture_tx, &cap) != 0) {
        return -1;
    }
    vibeos_inet_set_addr(&net, 0x0A00020Fu, 0xFFFFFF00u, 0x0A000202u, 0x0A000203u);
    inet_seed_arp(&net);
    if (!inet_ping_mac_is(&net, &cap, 0x08080808u, inet_test_peer_mac)) {
        return -1;   /* the seed did not take: the test would prove nothing */
    }

    /* A gratuitous ARP claiming the gateway's address. */
    inet_arp_frame(&net, 2, attacker, 0x0A000202u, 0x0A000202u);
    if (!inet_ping_mac_is(&net, &cap, 0x08080808u, inet_test_peer_mac)) {
        return -1;
    }
    /* An unsolicited reply to this host claiming it. */
    inet_arp_frame(&net, 2, attacker, 0x0A000202u, 0x0A00020Fu);
    if (!inet_ping_mac_is(&net, &cap, 0x08080808u, inet_test_peer_mac)) {
        return -1;
    }
    /* A request for this host, sent in the gateway's name. */
    inet_arp_frame(&net, 1, attacker, 0x0A000202u, 0x0A00020Fu);
    if (!inet_ping_mac_is(&net, &cap, 0x08080808u, inet_test_peer_mac)) {
        return -1;
    }

    /* The legitimate path still works: ask for a new on-link host, get the
     * answer, and use it. */
    cap.count = 0;
    (void)vibeos_inet_ping(&net, 0x0A00024Du);      /* 10.0.2.77: unknown, sends a request */
    inet_arp_frame(&net, 2, host77, 0x0A00024Du, 0x0A00020Fu);
    if (!inet_ping_mac_is(&net, &cap, 0x0A00024Du, host77)) {
        return -1;
    }
    return 0;
}

static int test_inet_tcp_close_reclaims_socket(void) {
    static vibeos_inet_t net;
    static inet_capture_t cap;
    int s;
    uint32_t our_isn, peer_isn = 0x80000000u;
    uint16_t our_port;

    memset(&cap, 0, sizeof(cap));
    if (vibeos_inet_init(&net, inet_test_local_mac, inet_capture_tx, &cap) != 0) {
        return -1;
    }
    vibeos_inet_set_addr(&net, 0x0A00020Fu, 0xFFFFFF00u, 0x0A000202u, 0x0A000203u);
    inet_seed_arp(&net);

    s = vibeos_inet_socket(&net, VIBEOS_INET_SOCK_TCP);
    cap.count = 0;
    if (s < 0 || vibeos_inet_connect(&net, s, 0x0A000202u, 80) != 0) {
        return -1;
    }
    our_isn = inet_rd32(cap.frame[0] + 14 + 20 + 4);
    our_port = inet_rd16(cap.frame[0] + 14 + 20 + 0);
    inet_deliver_tcp(&net, 0x0A000202u, 80, our_port, peer_isn, our_isn + 1, 0x12, 0, 0);

    /* Close, then let the peer go silent: the slot must still come back. */
    if (vibeos_inet_close(&net, s) != 0) {
        return -1;
    }
    if (vibeos_inet_socket_state(&net, s) != VIBEOS_TCP_FIN_WAIT_1) {
        return -1;
    }
    {
        /* The FIN is repeated until the retries run out - half a minute, not the
         * four seconds it had while nothing repeated it (M-335). */
        uint64_t ms;

        for (ms = 1000u; ms <= 40000u; ms += 1000u) {
            vibeos_inet_poll(&net, ms);
        }
    }
    if (vibeos_inet_socket_state(&net, s) != -VIBEOS_INET_EINVAL) {
        return -1;   /* the socket is gone, so querying it is invalid */
    }
    /* And the freed slot is reusable. */
    if (vibeos_inet_socket(&net, VIBEOS_INET_SOCK_TCP) < 0) {
        return -1;
    }
    return 0;
}

static int test_inet_dhcp_lease_lifecycle(void) {
    static vibeos_inet_t net;
    static inet_capture_t cap;

    memset(&cap, 0, sizeof(cap));
    if (vibeos_inet_init(&net, inet_test_local_mac, inet_capture_tx, &cap) != 0) {
        return -1;
    }
    if (vibeos_inet_dhcp_start(&net) != 0) {
        return -1;
    }
    inet_deliver_dhcp(&net, 2 /* OFFER */, 0x0A00020Fu, 100u);
    inet_deliver_dhcp(&net, 5 /* ACK */, 0x0A00020Fu, 100u);
    if (!vibeos_inet_dhcp_bound(&net) || net.ip != 0x0A00020Fu) {
        return -1;
    }
    if (net.dhcp_lease_secs != 100u) {
        return -1;
    }

    /* Before T1 nothing is sent. */
    cap.count = 0;
    vibeos_inet_poll(&net, 10000);
    if (cap.count != 0) {
        return -1;
    }

    /* At T1 (half the lease) the client renews, and the ACK extends it. The
     * renewal is from the leased address, to the server, with the address in
     * ciaddr and no requested-address option after the message type (#64). */
    inet_seed_arp(&net);   /* the server's address: a unicast asks ARP first */
    vibeos_inet_poll(&net, 51000);
    if (cap.count == 0) {
        return -1;
    }
    {
        const uint8_t *f = cap.frame[cap.count - 1u];
        const uint8_t *d = f + 14 + 20 + 8;

        if (inet_rd16(f + 12) != 0x0800u || f[14 + 9] != 17u ||
            inet_rd32(f + 14 + 12) != 0x0A00020Fu || inet_rd32(f + 14 + 16) == 0xFFFFFFFFu ||
            inet_rd32(d + 12) != 0x0A00020Fu || d[243] == 50u) {
            return -2;
        }
    }
    inet_deliver_dhcp(&net, 5, 0x0A00020Fu, 100u);
    if (net.dhcp_renewals != 1u || !vibeos_inet_dhcp_bound(&net)) {
        return -1;
    }
    if (net.ip != 0x0A00020Fu) {
        return -1;
    }

    /* If nothing answers past the expiry, the address is given up and the
     * client goes back to discovering rather than using a dead lease. */
    vibeos_inet_poll(&net, 51000 + 200000);
    if (net.ip != 0u || vibeos_inet_dhcp_bound(&net)) {
        return -1;
    }
    return 0;
}

static int test_inet_dns_timeout_and_negative_cache(void) {
    static vibeos_inet_t net;
    static inet_capture_t cap;
    uint32_t ip = 0;

    memset(&cap, 0, sizeof(cap));
    if (vibeos_inet_init(&net, inet_test_local_mac, inet_capture_tx, &cap) != 0) {
        return -1;
    }
    vibeos_inet_set_addr(&net, 0x0A00020Fu, 0xFFFFFF00u, 0x0A000202u, 0x0A000203u);
    inet_seed_arp(&net);

    cap.count = 0;
    if (vibeos_inet_resolve(&net, "example.test") != 0) {
        return -1;
    }
    if (vibeos_inet_resolve_result(&net, &ip) != -VIBEOS_INET_EAGAIN) {
        return -1;
    }

    /* Nothing answers: the query is retried a bounded number of times and then
     * fails, instead of leaving the caller waiting forever. */
    {
        uint64_t t;
        int sends = (int)cap.count;
        for (t = 1000; t <= 6000; t += 1000) {
            vibeos_inet_poll(&net, t);
        }
        if ((int)cap.count <= sends) {
            return -1;   /* it must have retried at least once */
        }
    }
    if (vibeos_inet_resolve_result(&net, &ip) == -VIBEOS_INET_EAGAIN) {
        return -1;       /* it must have stopped waiting */
    }
    if (net.dns_timeouts == 0u) {
        return -1;
    }
    return 0;
}


/* ---- ELF program-image parser --------------------------------------------
 *
 * These build ELF headers by hand so the malformed cases can be expressed at
 * all: a compiler will not emit a segment whose filesz exceeds its memsz, or
 * a program header that runs off the end of the file, and those are exactly
 * the inputs the parser has to survive.
 */

#define ELFT_BASE 0x8000000000ull
#define ELFT_LIMIT 0x8000400000ull

static void elft_w16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void elft_w32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}
static void elft_w64(uint8_t *p, uint64_t v) {
    elft_w32(p, (uint32_t)v); elft_w32(p + 4, (uint32_t)(v >> 32));
}

typedef struct {
    uint32_t type;
    uint32_t flags;
    uint64_t off, vaddr, filesz, memsz;
} elft_seg_t;

/* Assemble a minimal but structurally valid ELF64 executable. */
static uint64_t elft_build(uint8_t *buf, uint64_t cap, uint64_t entry,
                           const elft_seg_t *segs, uint32_t nseg, uint16_t etype) {
    uint64_t phoff = 64;
    uint32_t i;
    uint64_t used = phoff + (uint64_t)nseg * 56u;

    for (i = 0; i < cap; i++) {
        buf[i] = 0;
    }
    buf[0] = 0x7F; buf[1] = 'E'; buf[2] = 'L'; buf[3] = 'F';
    buf[4] = 2;   /* ELFCLASS64  */
    buf[5] = 1;   /* little endian */
    buf[6] = 1;   /* version */
    elft_w16(buf + 16, etype);
    elft_w16(buf + 18, 62);          /* EM_X86_64 */
    elft_w32(buf + 20, 1);
    elft_w64(buf + 24, entry);
    elft_w64(buf + 32, phoff);
    elft_w16(buf + 52, 64);          /* e_ehsize    */
    elft_w16(buf + 54, 56);          /* e_phentsize */
    elft_w16(buf + 56, (uint16_t)nseg);

    for (i = 0; i < nseg; i++) {
        uint8_t *ph = buf + phoff + (uint64_t)i * 56u;
        elft_w32(ph + 0, segs[i].type);
        elft_w32(ph + 4, segs[i].flags);
        elft_w64(ph + 8, segs[i].off);
        elft_w64(ph + 16, segs[i].vaddr);
        elft_w64(ph + 24, segs[i].vaddr);
        elft_w64(ph + 32, segs[i].filesz);
        elft_w64(ph + 40, segs[i].memsz);
        elft_w64(ph + 48, 0x1000);
        if (segs[i].off + segs[i].filesz > used) {
            used = segs[i].off + segs[i].filesz;
        }
    }
    return used;
}

/* ---- FAT cluster-chain reader -------------------------------------------
 *
 * A fabricated volume, so the run-coalescing reader can be driven over chains
 * that are contiguous, fragmented, short, and failing - none of which can be
 * arranged on a real disk on demand. Sector contents are a function of the
 * sector number, so a request aimed at the wrong cluster shows up as wrong
 * bytes rather than as bytes that happen to match.
 */

#define FATT_MAX_CLUSTERS 64u
#define FATT_EOC 0x0FFFFFFFu
#define FATT_BASE_LBA 1000u

static uint32_t fatt_table[FATT_MAX_CLUSTERS];
static uint8_t fatt_owned[FATT_MAX_CLUSTERS];
static uint32_t fatt_spc;
static uint32_t fatt_requests;
static uint32_t fatt_largest_request;
static int fatt_stray_request;      /* a read touched a cluster the file does not own */
static long fatt_fail_after;        /* -1 never; otherwise fail once this many reads have run */

static uint8_t fatt_byte(uint32_t lba, uint32_t off) {
    return (uint8_t)(lba * 7u + off * 3u + 1u);
}

static uint32_t fatt_lba_of(void *ctx, uint32_t cluster) {
    (void)ctx;
    return FATT_BASE_LBA + (cluster - 2u) * fatt_spc;
}

static uint32_t fatt_next(void *ctx, uint32_t cluster) {
    (void)ctx;
    return (cluster < FATT_MAX_CLUSTERS) ? fatt_table[cluster] : FATT_EOC;
}

static int fatt_end(void *ctx, uint32_t cluster) {
    (void)ctx;
    return cluster >= 0x0FFFFFF8u;
}

static int fatt_serve(uint32_t lba, uint8_t *dst, uint32_t sectors, uint32_t bytes) {
    uint32_t s, i;

    fatt_requests++;
    if (sectors > fatt_largest_request) {
        fatt_largest_request = sectors;
    }
    if (fatt_fail_after >= 0) {
        if (fatt_fail_after == 0) {
            return -1;
        }
        fatt_fail_after--;
    }
    for (s = 0; s < sectors; s++) {
        uint32_t cluster = 2u + (lba + s - FATT_BASE_LBA) / fatt_spc;
        uint32_t n = (bytes < 512u) ? bytes : 512u;
        if (cluster >= FATT_MAX_CLUSTERS || !fatt_owned[cluster]) {
            fatt_stray_request = 1;
            return -1;
        }
        for (i = 0; i < n; i++) {
            dst[s * 512u + i] = fatt_byte(lba + s, i);
        }
    }
    return 0;
}

static int fatt_read_sectors(void *ctx, uint32_t lba, void *dst, uint32_t sectors) {
    (void)ctx;
    return fatt_serve(lba, (uint8_t *)dst, sectors, 512u);
}

static int fatt_read_partial(void *ctx, uint32_t lba, void *dst, uint32_t bytes) {
    (void)ctx;
    if (bytes == 0u || bytes >= 512u) {
        return -1;
    }
    return fatt_serve(lba, (uint8_t *)dst, 1u, bytes);
}

static void fatt_build(const uint32_t *chain, uint32_t n, uint32_t spc) {
    uint32_t i;
    fatt_spc = spc;
    for (i = 0; i < FATT_MAX_CLUSTERS; i++) {
        fatt_table[i] = FATT_EOC;
        fatt_owned[i] = 0;
    }
    for (i = 0; i < n; i++) {
        fatt_owned[chain[i]] = 1;
        fatt_table[chain[i]] = (i + 1u < n) ? chain[i + 1u] : FATT_EOC;
    }
    fatt_requests = 0;
    fatt_largest_request = 0;
    fatt_stray_request = 0;
    fatt_fail_after = -1;
}

/* What the reader replaced: one sector at a time, straight down the chain. */
static uint32_t fatt_reference(const uint32_t *chain, uint32_t n, uint32_t size, uint8_t *out) {
    uint32_t copied = 0, c, s, i;
    for (c = 0; c < n && copied < size; c++) {
        for (s = 0; s < fatt_spc && copied < size; s++) {
            uint32_t lba = FATT_BASE_LBA + (chain[c] - 2u) * fatt_spc + s;
            uint32_t take = size - copied;
            if (take > 512u) {
                take = 512u;
            }
            for (i = 0; i < take; i++) {
                out[copied + i] = fatt_byte(lba, i);
            }
            copied += take;
        }
    }
    return copied;
}

static void fatt_io(vibeos_fat_chain_io_t *io) {
    io->ctx = NULL;
    io->cluster_bytes = fatt_spc * 512u;
    io->next_cluster = fatt_next;
    io->chain_end = fatt_end;
    io->cluster_lba = fatt_lba_of;
    io->read_sectors = fatt_read_sectors;
    io->read_partial = fatt_read_partial;
}

static uint8_t fatt_got[FATT_MAX_CLUSTERS * 512u * 8u];
static uint8_t fatt_want[FATT_MAX_CLUSTERS * 512u * 8u];

static int fatt_case(const uint32_t *chain, uint32_t n, uint32_t spc, uint32_t size) {
    vibeos_fat_chain_io_t io;
    long got;

    fatt_build(chain, n, spc);
    fatt_io(&io);
    memset(fatt_got, 0xAA, size + 1u);
    memset(fatt_want, 0xBB, size + 1u);
    got = vibeos_fat_chain_read(&io, chain[0], size, fatt_got);
    if (got != (long)size || fatt_stray_request) {
        return -1;
    }
    if (fatt_reference(chain, n, size, fatt_want) != size) {
        return -1;
    }
    if (memcmp(fatt_got, fatt_want, size) != 0) {
        return -1;
    }
    /* One byte past the end must be untouched: the last sector of a file is
     * rarely full, and the run reader writes device sectors straight into the
     * caller's buffer. */
    if (fatt_got[size] != 0xAAu) {
        return -1;
    }
    return 0;
}

/* H-012: a cluster number from the disk names a sector of this partition, or
 * nothing.
 *
 * The driver computed data_lba + (cluster - 2) * sectors_per_cluster in 32 bits
 * for any cluster a directory entry held. Only chain links were range-checked;
 * a first cluster, or a subdirectory's, was used as it came. The block layer
 * bounds a request by the whole device, so a crafted entry read - and, through
 * a directory sector rewritten on create - wrote sectors of other partitions. */
static int test_fat_cluster_sector_bounds(void) {
    vibeos_fat_geometry_t g;
    uint32_t lba = 0;

    /* 1000 clusters of one sector each, right after 48 sectors of metadata. */
    g.data_lba = 2048u;
    g.sectors_per_cluster = 1u;
    g.max_clusters = 1000u;
    g.part_lba = 2000u;
    g.part_sectors = 48u + 1000u;

    if (vibeos_fat_cluster_sector(&g, 2u, &lba) != 0 || lba != 2048u) {
        return -1;
    }
    if (vibeos_fat_cluster_sector(&g, 1001u, &lba) != 0 || lba != 3047u) {
        return -1;   /* the last cluster this volume has */
    }
    if (vibeos_fat_cluster_sector(&g, 1002u, &lba) == 0) {
        return -1;   /* one past it */
    }
    if (vibeos_fat_cluster_sector(&g, 0u, &lba) == 0 ||
        vibeos_fat_cluster_sector(&g, 1u, &lba) == 0) {
        return -1;   /* 0 and 1 are not clusters; 1 - 2 wraps */
    }
    if (vibeos_fat_cluster_sector(&g, 2u + 1000000u, &lba) == 0) {
        return -1;   /* the reviewer's case: another partition's sectors */
    }

    /* A 32-bit wrap on its own: with a cluster count that does not refuse it,
     * 0x2000000 clusters of 128 sectors is 2^32 sectors, which wraps to the
     * first data sector. */
    g.sectors_per_cluster = 128u;
    g.max_clusters = 0x0FFFFFFFu;
    g.part_sectors = 0xFFFFF000u;
    if (vibeos_fat_cluster_sector(&g, 2u + 0x2000000u, &lba) == 0) {
        return -1;
    }

    /* The partition bound on its own: a boot sector whose cluster count is
     * larger than its partition. */
    g.sectors_per_cluster = 1u;
    g.max_clusters = 1000u;
    g.part_sectors = 500u;
    if (vibeos_fat_cluster_sector(&g, 900u, &lba) == 0) {
        return -1;
    }
    return 0;
}

static int test_fat_chain_layouts(void) {
    uint32_t chain[8];
    uint32_t spcs[3] = {1u, 2u, 8u};
    uint32_t si, n, pat, k, size;

    for (si = 0; si < 3u; si++) {
        uint32_t spc = spcs[si];
        uint32_t cb = spc * 512u;
        for (n = 1u; n <= 5u; n++) {
            for (pat = 0; pat < (1u << (n - 1u)); pat++) {
                uint32_t total = n * cb;
                uint32_t cur = 3u;
                chain[0] = cur;
                for (k = 1u; k < n; k++) {
                    /* Bit set: a gap in the chain, so the run cannot coalesce
                     * across it. Every arrangement of gaps is covered. */
                    cur += (pat & (1u << (k - 1u))) ? 7u : 1u;
                    chain[k] = cur;
                }
                for (size = 1u; size <= total; size += (cb <= 512u) ? 1u : 173u) {
                    if (fatt_case(chain, n, spc, size) != 0) {
                        return -1;
                    }
                }
                /* Every cluster and sector boundary, which is where a
                 * miscounted run shows up first. */
                for (k = 1u; k <= n; k++) {
                    if (fatt_case(chain, n, spc, k * cb) != 0 ||
                        fatt_case(chain, n, spc, k * cb - 1u) != 0) {
                        return -1;
                    }
                }
                if (fatt_case(chain, n, spc, total) != 0) {
                    return -1;
                }
            }
        }
    }
    return 0;
}

static int test_fat_chain_coalescing(void) {
    uint32_t contiguous[4] = {3u, 4u, 5u, 6u};
    uint32_t fragmented[4] = {3u, 9u, 4u, 20u};
    vibeos_fat_chain_io_t io;

    /* A contiguous file is the whole point of the run reader: four clusters
     * must cost one request, not four. This is what turned a two-megabyte
     * program from four thousand round trips into tens. */
    fatt_build(contiguous, 4u, 2u);
    fatt_io(&io);
    if (vibeos_fat_chain_read(&io, 3u, 4u * 1024u, fatt_got) != (long)(4u * 1024u)) {
        return -1;
    }
    if (fatt_requests != 1u || fatt_largest_request != 8u || fatt_stray_request) {
        return -1;
    }

    /* A fragmented chain must fall back to one request per cluster and must
     * not coalesce across the gap - the sectors after cluster 3 belong to
     * something else. */
    fatt_build(fragmented, 4u, 2u);
    fatt_io(&io);
    if (vibeos_fat_chain_read(&io, 3u, 4u * 1024u, fatt_got) != (long)(4u * 1024u)) {
        return -1;
    }
    if (fatt_requests != 4u || fatt_largest_request != 2u || fatt_stray_request) {
        return -1;
    }

    /* A run stops at the last cluster the file needs even when the chain runs
     * on contiguously past it: a file may hold fewer bytes than its chain. */
    fatt_build(contiguous, 4u, 2u);
    fatt_io(&io);
    if (vibeos_fat_chain_read(&io, 3u, 2048u, fatt_got) != 2048L) {
        return -1;
    }
    if (fatt_requests != 1u || fatt_largest_request != 4u || fatt_stray_request) {
        return -1;
    }

    /* A file that ends part way through a cluster still needs that cluster in
     * the run. Counting the whole clusters and stopping there leaves the
     * remainder to a request of its own - correct, but it is the shape of the
     * mistake this bound exists to prevent, so it is asserted against: 2560
     * bytes of an eight-sector chain is five sectors in one request. */
    fatt_build(contiguous, 4u, 2u);
    fatt_io(&io);
    if (vibeos_fat_chain_read(&io, 3u, 2560u, fatt_got) != 2560L) {
        return -1;
    }
    if (fatt_requests != 1u || fatt_largest_request != 5u || fatt_stray_request) {
        return -1;
    }
    return 0;
}

static int test_fat_chain_short_and_failed(void) {
    uint32_t chain[2] = {3u, 4u};
    vibeos_fat_chain_io_t io;
    long got;

    /* A chain shorter than the size the directory claims must report the
     * short count. Returning the claimed size here is what let execve parse a
     * buffer whose tail still held the previous program. */
    fatt_build(chain, 2u, 1u);
    fatt_io(&io);
    got = vibeos_fat_chain_read(&io, 3u, 4u * 512u, fatt_got);
    if (got != 2L * 512L || fatt_stray_request) {
        return -1;
    }

    /* A device error is an error, not a short file. */
    fatt_build(chain, 2u, 1u);
    fatt_io(&io);
    fatt_fail_after = 0;
    if (vibeos_fat_chain_read(&io, 3u, 2u * 512u, fatt_got) != -1L) {
        return -1;
    }

    /* Nothing to read is not a failure. */
    fatt_build(chain, 2u, 1u);
    fatt_io(&io);
    if (vibeos_fat_chain_read(&io, 3u, 0u, fatt_got) != 0L || fatt_requests != 0u) {
        return -1;
    }

    /* A cluster number below the first data cluster ends the walk rather than
     * indexing behind the data area. */
    fatt_build(chain, 2u, 1u);
    fatt_io(&io);
    if (vibeos_fat_chain_read(&io, 1u, 512u, fatt_got) != 0L) {
        return -1;
    }
    return 0;
}

static int test_elf_parse_valid(void) {
    static uint8_t img[8192];
    vibeos_elf_image_t out;
    elft_seg_t segs[2] = {
        {1u, VIBEOS_ELF_R | VIBEOS_ELF_X, 0x400, ELFT_BASE, 0x100, 0x100},
        {1u, VIBEOS_ELF_R | VIBEOS_ELF_W, 0x600, ELFT_BASE + 0x1000, 0x40, 0x200},
    };
    uint64_t len = elft_build(img, sizeof(img), ELFT_BASE + 0x10, segs, 2, 2);

    if (vibeos_elf_parse(img, len, ELFT_BASE, ELFT_LIMIT, &out) != VIBEOS_ELF_OK) {
        return -1;
    }
    if (out.count != 2 || out.entry != ELFT_BASE + 0x10) {
        return -1;
    }
    if (out.min_vaddr != ELFT_BASE || out.end_vaddr != ELFT_BASE + 0x2000) {
        return -1;
    }
    /* The program headers live inside the first segment, so AT_PHDR resolves. */
    if (out.phdr_vaddr != ELFT_BASE + (64 - 0x400)) {
        /* phoff 64 is before the segment's file offset, so it is not covered */
        if (out.phdr_vaddr != 0) {
            return -1;
        }
    }
    /* Permissions come from the segment covering each page. */
    if (vibeos_elf_page_flags(&out, ELFT_BASE) != (VIBEOS_ELF_R | VIBEOS_ELF_X)) {
        return -1;
    }
    if (vibeos_elf_page_flags(&out, ELFT_BASE + 0x1000) != (VIBEOS_ELF_R | VIBEOS_ELF_W)) {
        return -1;
    }
    if (vibeos_elf_page_flags(&out, ELFT_BASE + 0x8000) != 0) {
        return -1;   /* nothing there */
    }
    return 0;
}

/* The case the old loader got wrong: .text ending part way through the page
 * where .data begins. Mapping segment by segment allocated that page twice and
 * lost the first one's bytes. */
static int test_elf_shared_page(void) {
    static uint8_t img[8192];
    static uint8_t page[VIBEOS_ELF_PAGE_SIZE];
    vibeos_elf_image_t out;
    uint64_t len;
    uint32_t i;
    elft_seg_t segs[2] = {
        /* text: 0x000..0x800 of the page */
        {1u, VIBEOS_ELF_R | VIBEOS_ELF_X, 0x400, ELFT_BASE, 0x800, 0x800},
        /* data: 0x800..0xa00 of the SAME page, plus bss to 0xc00 */
        {1u, VIBEOS_ELF_R | VIBEOS_ELF_W, 0xC00, ELFT_BASE + 0x800, 0x200, 0x400},
    };

    len = elft_build(img, sizeof(img), ELFT_BASE, segs, 2, 2);
    for (i = 0; i < 0x800; i++) {
        img[0x400 + i] = 0xAA;          /* text bytes  */
    }
    for (i = 0; i < 0x200; i++) {
        img[0xC00 + i] = 0xBB;          /* data bytes  */
    }
    if (vibeos_elf_parse(img, len, ELFT_BASE, ELFT_LIMIT, &out) != VIBEOS_ELF_OK) {
        return -1;
    }
    /* One page, and it must carry the permissions of both segments. */
    if (out.min_vaddr != ELFT_BASE || out.end_vaddr != ELFT_BASE + 0x1000) {
        return -1;
    }
    if (vibeos_elf_page_flags(&out, ELFT_BASE) !=
        (VIBEOS_ELF_R | VIBEOS_ELF_W | VIBEOS_ELF_X)) {
        return -1;
    }
    /* And both segments' bytes have to survive in it. */
    vibeos_elf_fill_page(&out, img, ELFT_BASE, page);
    for (i = 0; i < 0x800; i++) {
        if (page[i] != 0xAA) {
            return -1;
        }
    }
    for (i = 0x800; i < 0xA00; i++) {
        if (page[i] != 0xBB) {
            return -1;
        }
    }
    for (i = 0xA00; i < VIBEOS_ELF_PAGE_SIZE; i++) {
        if (page[i] != 0x00) {
            return -1;   /* .bss and padding must be zero */
        }
    }
    return 0;
}

static int test_elf_rejects_malformed(void) {
    static uint8_t img[8192];
    vibeos_elf_image_t out;
    uint64_t len;
    elft_seg_t ok = {1u, VIBEOS_ELF_R | VIBEOS_ELF_X, 0x400, ELFT_BASE, 0x100, 0x100};

    /* Not an ELF at all. */
    len = elft_build(img, sizeof(img), ELFT_BASE, &ok, 1, 2);
    img[1] = 'X';
    if (vibeos_elf_parse(img, len, ELFT_BASE, ELFT_LIMIT, &out) != VIBEOS_ELF_ENOTELF) {
        return -1;
    }

    /* Wrong machine. */
    len = elft_build(img, sizeof(img), ELFT_BASE, &ok, 1, 2);
    elft_w16(img + 18, 40);
    if (vibeos_elf_parse(img, len, ELFT_BASE, ELFT_LIMIT, &out) != VIBEOS_ELF_EMACHINE) {
        return -1;
    }

    /* Dynamic executable: refused explicitly, not loaded half way. */
    len = elft_build(img, sizeof(img), ELFT_BASE, &ok, 1, 3 /* ET_DYN */);
    if (vibeos_elf_parse(img, len, ELFT_BASE, ELFT_LIMIT, &out) != VIBEOS_ELF_EDYNAMIC) {
        return -1;
    }

    /* Needs an interpreter. */
    {
        elft_seg_t segs[2] = {ok, {3u /* PT_INTERP */, 4u, 0x600, 0, 0x10, 0x10}};
        len = elft_build(img, sizeof(img), ELFT_BASE, segs, 2, 2);
        if (vibeos_elf_parse(img, len, ELFT_BASE, ELFT_LIMIT, &out) != VIBEOS_ELF_EDYNAMIC) {
            return -1;
        }
    }

    /* filesz beyond memsz. */
    {
        elft_seg_t bad = ok;
        bad.filesz = 0x200;
        bad.memsz = 0x100;
        len = elft_build(img, sizeof(img), ELFT_BASE, &bad, 1, 2);
        if (vibeos_elf_parse(img, len, ELFT_BASE, ELFT_LIMIT, &out) != VIBEOS_ELF_EMALFORMED) {
            return -1;
        }
    }

    /* Segment contents past the end of the file. */
    {
        elft_seg_t bad = ok;
        bad.off = 0x400;
        bad.filesz = 0x4000;
        bad.memsz = 0x4000;
        len = elft_build(img, sizeof(img), ELFT_BASE, &bad, 1, 2);
        if (vibeos_elf_parse(img, 0x500, ELFT_BASE, ELFT_LIMIT, &out) != VIBEOS_ELF_ETRUNCATED) {
            return -1;
        }
        (void)len;
    }

    /* Arithmetic that would wrap: vaddr + memsz overflows 64 bits. */
    {
        elft_seg_t bad = ok;
        bad.vaddr = 0xFFFFFFFFFFFFF000ull;
        bad.memsz = 0x2000;
        len = elft_build(img, sizeof(img), ELFT_BASE, &bad, 1, 2);
        if (vibeos_elf_parse(img, len, 0, 0xFFFFFFFFFFFFFFFFull, &out) !=
            VIBEOS_ELF_EMALFORMED) {
            return -1;
        }
    }

    /* Asking to be placed outside the region the caller permits. */
    {
        elft_seg_t bad = ok;
        bad.vaddr = 0x1000;         /* far below the user base */
        len = elft_build(img, sizeof(img), 0x1000, &bad, 1, 2);
        if (vibeos_elf_parse(img, len, ELFT_BASE, ELFT_LIMIT, &out) != VIBEOS_ELF_ERANGE) {
            return -1;
        }
    }

    /* An entry point outside every loaded segment. */
    {
        len = elft_build(img, sizeof(img), ELFT_BASE + 0x9000, &ok, 1, 2);
        if (vibeos_elf_parse(img, len, ELFT_BASE, ELFT_LIMIT, &out) !=
            VIBEOS_ELF_EMALFORMED) {
            return -1;
        }
    }
    return 0;
}

static int test_elf_bss_is_zeroed(void) {
    static uint8_t img[8192];
    static uint8_t page[VIBEOS_ELF_PAGE_SIZE];
    vibeos_elf_image_t out;
    uint32_t i;
    /* 0x40 bytes in the file, 0x1000 in memory: the rest is .bss and spills
     * into a second page that has no file backing at all. */
    elft_seg_t seg = {1u, VIBEOS_ELF_R | VIBEOS_ELF_W, 0x400, ELFT_BASE, 0x40, 0x1800};
    uint64_t len = elft_build(img, sizeof(img), ELFT_BASE, &seg, 1, 2);

    for (i = 0; i < 0x40; i++) {
        img[0x400 + i] = 0xCD;
    }
    if (vibeos_elf_parse(img, len, ELFT_BASE, ELFT_LIMIT, &out) != VIBEOS_ELF_OK) {
        return -1;
    }
    if (out.end_vaddr != ELFT_BASE + 0x2000) {
        return -1;
    }
    vibeos_elf_fill_page(&out, img, ELFT_BASE, page);
    for (i = 0; i < 0x40; i++) {
        if (page[i] != 0xCD) {
            return -1;
        }
    }
    for (i = 0x40; i < VIBEOS_ELF_PAGE_SIZE; i++) {
        if (page[i] != 0) {
            return -1;
        }
    }
    /* The second page is pure .bss: mapped, writable, and entirely zero. */
    if (vibeos_elf_page_flags(&out, ELFT_BASE + 0x1000) !=
        (VIBEOS_ELF_R | VIBEOS_ELF_W)) {
        return -1;
    }
    for (i = 0; i < VIBEOS_ELF_PAGE_SIZE; i++) {
        page[i] = 0xEE;
    }
    vibeos_elf_fill_page(&out, img, ELFT_BASE + 0x1000, page);
    for (i = 0; i < VIBEOS_ELF_PAGE_SIZE; i++) {
        if (page[i] != 0) {
            return -1;
        }
    }
    return 0;
}


/* The startup stack is what a real libc reads before it runs any of the
 * program, so these check the exact layout the System V ABI mandates rather
 * than merely that the builder returned something. */
#define STACKT_TOP 0x0000700000000000ull
#define STACKT_LEN 4096u

static uint8_t stackt_buf[STACKT_LEN];

/* Read the 64-bit word the program would see at virtual address `va`. */
static uint64_t stackt_word(uint64_t va) {
    uint64_t v = 0;
    uint32_t i;
    uint64_t off = va - (STACKT_TOP - STACKT_LEN);
    for (i = 0; i < 8u; i++) {
        v |= (uint64_t)stackt_buf[off + i] << (8u * i);
    }
    return v;
}

static const char *stackt_str(uint64_t va) {
    return (const char *)&stackt_buf[va - (STACKT_TOP - STACKT_LEN)];
}

static int test_elf_stack_layout(void) {
    static const char *const argv[] = {"/bin/sh", "-c", "echo", NULL};
    static const char *const envp[] = {"PATH=/bin", "HOME=/", NULL};
    static const uint8_t rnd[16] = {1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16};
    vibeos_elf_stack_desc_t d;
    uint64_t sp, p;
    int i;
    int seen_phdr = 0, seen_phent = 0, seen_phnum = 0;
    int seen_entry = 0, seen_pagesz = 0, seen_random = 0, seen_null = 0;

    memset(stackt_buf, 0xA5, sizeof(stackt_buf));
    memset(&d, 0, sizeof(d));
    d.argv = argv;
    d.envp = envp;
    d.entry = 0x400123ull;
    d.phdr_vaddr = 0x400040ull;
    d.phnum = 3;
    d.phentsize = 56;
    d.random16 = rnd;

    sp = vibeos_elf_build_stack(stackt_buf, STACKT_LEN, STACKT_TOP, &d);
    if (sp == 0) {
        return -1;
    }
    /* Misalignment here is not cosmetic: the first movaps in a real _start
     * faults on it. */
    if ((sp & 0xFu) != 0u) {
        return -1;
    }
    if (sp < STACKT_TOP - STACKT_LEN || sp >= STACKT_TOP) {
        return -1;
    }
    if (stackt_word(sp) != 3u) {
        return -1;
    }
    p = sp + 8u;
    for (i = 0; i < 3; i++) {
        uint64_t ptr = stackt_word(p + (uint64_t)i * 8u);
        if (ptr == 0 || strcmp(stackt_str(ptr), argv[i]) != 0) {
            return -1;
        }
    }
    if (stackt_word(p + 24u) != 0u) {   /* argv NULL terminator */
        return -1;
    }
    p += 32u;
    for (i = 0; i < 2; i++) {
        uint64_t ptr = stackt_word(p + (uint64_t)i * 8u);
        if (ptr == 0 || strcmp(stackt_str(ptr), envp[i]) != 0) {
            return -1;
        }
    }
    if (stackt_word(p + 16u) != 0u) {   /* envp NULL terminator */
        return -1;
    }
    p += 24u;

    for (i = 0; i < 32; i++) {
        uint64_t key = stackt_word(p);
        uint64_t val = stackt_word(p + 8u);
        p += 16u;
        if (key == VIBEOS_AT_PHDR)   { seen_phdr   = (val == 0x400040ull); }
        if (key == VIBEOS_AT_PHENT)  { seen_phent  = (val == 56u); }
        if (key == VIBEOS_AT_PHNUM)  { seen_phnum  = (val == 3u); }
        if (key == VIBEOS_AT_ENTRY)  { seen_entry  = (val == 0x400123ull); }
        if (key == VIBEOS_AT_PAGESZ) { seen_pagesz = (val == VIBEOS_ELF_PAGE_SIZE); }
        if (key == VIBEOS_AT_RANDOM) {
            const uint8_t *r = (const uint8_t *)stackt_str(val);
            int k, ok = 1;
            for (k = 0; k < 16; k++) {
                if (r[k] != rnd[k]) { ok = 0; }
            }
            seen_random = ok;
        }
        if (key == VIBEOS_AT_NULL) { seen_null = 1; break; }
    }
    if (!seen_phdr || !seen_phent || !seen_phnum || !seen_entry ||
        !seen_pagesz || !seen_random || !seen_null) {
        return -1;
    }
    return 0;
}

static int test_elf_stack_edges(void) {
    static const char *const argv[] = {"a", NULL};
    vibeos_elf_stack_desc_t d;
    static char big[3000];
    static const char *bigv[2];
    uint64_t sp;

    memset(&d, 0, sizeof(d));
    /* No argv, no envp, no auxv extras: still a valid stack with argc == 0. */
    sp = vibeos_elf_build_stack(stackt_buf, STACKT_LEN, STACKT_TOP, &d);
    if (sp == 0 || (sp & 0xFu) != 0u || stackt_word(sp) != 0u) {
        return -1;
    }
    if (stackt_word(sp + 8u) != 0u || stackt_word(sp + 16u) != 0u) {
        return -1;   /* empty argv and envp terminators */
    }

    /* A stack top that is not 16-byte aligned cannot produce an aligned sp,
     * so it is refused rather than silently rounded. */
    d.argv = argv;
    if (vibeos_elf_build_stack(stackt_buf, STACKT_LEN, STACKT_TOP + 8u, &d) != 0) {
        return -1;
    }
    if (vibeos_elf_build_stack(NULL, STACKT_LEN, STACKT_TOP, &d) != 0) {
        return -1;
    }
    if (vibeos_elf_build_stack(stackt_buf, 0, STACKT_TOP, &d) != 0) {
        return -1;
    }

    /* Arguments larger than the stack are refused, not written past the end. */
    memset(big, 'x', sizeof(big) - 1u);
    big[sizeof(big) - 1u] = 0;
    bigv[0] = big;
    bigv[1] = NULL;
    d.argv = (const char *const *)bigv;
    if (vibeos_elf_build_stack(stackt_buf, 2048u, STACKT_TOP, &d) != 0) {
        return -1;
    }
    return 0;
}

static int test_elf_stack_carries_phdr(void) {
    static uint8_t img[8192];
    vibeos_elf_image_t out;
    vibeos_elf_stack_desc_t d;
    /* A segment starting at file offset 0 maps the ELF header and the program
     * headers along with the code, which is what makes AT_PHDR answerable. */
    elft_seg_t seg = {1u, VIBEOS_ELF_R | VIBEOS_ELF_X, 0, ELFT_BASE, 0x800, 0x800};
    uint64_t len = elft_build(img, sizeof(img), ELFT_BASE, &seg, 1, 2);
    uint64_t sp, p, key, val;
    uint64_t got_phdr = 0;
    int i;

    if (vibeos_elf_parse(img, len, ELFT_BASE, ELFT_LIMIT, &out) != VIBEOS_ELF_OK) {
        return -1;
    }
    if (out.phdr_vaddr == 0u || out.phnum == 0u) {
        return -1;   /* headers are inside the segment; they must be reported */
    }
    memset(&d, 0, sizeof(d));
    d.entry = out.entry;
    d.phdr_vaddr = out.phdr_vaddr;
    d.phnum = out.phnum;
    d.phentsize = out.phentsize;

    sp = vibeos_elf_build_stack(stackt_buf, STACKT_LEN, STACKT_TOP, &d);
    if (sp == 0) {
        return -1;
    }
    p = sp + 8u + 8u + 8u;   /* argc, argv NULL, envp NULL */
    for (i = 0; i < 32; i++) {
        key = stackt_word(p);
        val = stackt_word(p + 8u);
        p += 16u;
        if (key == VIBEOS_AT_PHDR) {
            got_phdr = val;
        }
        if (key == VIBEOS_AT_NULL) {
            break;
        }
    }
    /* The address handed to the program must be the one the parser derived,
     * and it must fall inside the image that was mapped. */
    if (got_phdr != out.phdr_vaddr) {
        return -1;
    }
    if (got_phdr < out.min_vaddr || got_phdr >= out.end_vaddr) {
        return -1;
    }
    return 0;
}

/* ---- ET_DYN, PT_INTERP and AT_BASE ---------------------------------------
 *
 * A dynamically linked executable differs from a static one in three ways the
 * portable parser has to cope with: its addresses are relative to zero and the
 * kernel picks where they land, it names an interpreter to run instead of
 * itself, and that interpreter needs its own load address handed to it in the
 * auxiliary vector. Each of those is checked here rather than only on metal,
 * because each is arithmetic on untrusted input.
 */

#define ELFT_DYN_BIAS (ELFT_BASE + 0x20000ull)
#define ELFT_INTERP_PATH "/lib64/ld-linux-x86-64.so.2"

/* Drop a NUL-terminated string into the image at `off`, as the linker would. */
static void elft_put_str(uint8_t *buf, uint64_t off, const char *s) {
    uint64_t i = 0;
    do {
        buf[off + i] = (uint8_t)s[i];
    } while (s[i++]);
}

/* A PIE placed at a caller-chosen bias: everything reported must already
 * include it, because the caller maps what it is told and never adds the bias
 * a second time. */
static int test_elf_parse_dyn_bias(void) {
    static uint8_t img[8192];
    static uint8_t page[VIBEOS_ELF_PAGE_SIZE];
    vibeos_elf_image_t out, sized;
    uint32_t i;
    /* Zero-based, as a PIE's program headers really are. The first segment
     * starts at file offset 0 so it maps the program headers too. */
    elft_seg_t segs[2] = {
        {1u, VIBEOS_ELF_R | VIBEOS_ELF_X, 0, 0, 0x800, 0x800},
        {1u, VIBEOS_ELF_R | VIBEOS_ELF_W, 0x1000, 0x1000, 0x40, 0x200},
    };
    uint64_t len = elft_build(img, sizeof(img), 0x10, segs, 2, 3 /* ET_DYN */);

    img[0x100] = 0x5A;   /* a byte to prove the file offsets still line up */

    /* Without being asked to, the parser must still refuse: a caller that
     * cannot relocate would map these zero-based addresses literally. */
    if (vibeos_elf_parse(img, len, 0, ELFT_LIMIT, &out) != VIBEOS_ELF_EDYNAMIC) {
        return -1;
    }
    if (vibeos_elf_parse_ex(img, len, 0, 0, ELFT_LIMIT, 0, &out) !=
        VIBEOS_ELF_EDYNAMIC) {
        return -1;
    }

    /* The sizing pass: bias 0 is how a caller learns how much space to
     * reserve before it can choose where to put the image. */
    if (vibeos_elf_parse_ex(img, len, 0, 0, ELFT_LIMIT,
                            VIBEOS_ELF_ALLOW_DYN, &sized) != VIBEOS_ELF_OK) {
        return -1;
    }
    if (!sized.is_dyn || sized.load_bias != 0 || sized.image_span != 0x2000ull) {
        return -1;
    }
    if (sized.min_vaddr != 0 || sized.end_vaddr != 0x2000ull) {
        return -1;
    }

    /* And the placing pass. */
    if (vibeos_elf_parse_ex(img, len, ELFT_DYN_BIAS, ELFT_BASE, ELFT_LIMIT,
                            VIBEOS_ELF_ALLOW_DYN, &out) != VIBEOS_ELF_OK) {
        return -1;
    }
    if (!out.is_dyn || out.has_interp || out.load_bias != ELFT_DYN_BIAS) {
        return -1;
    }
    /* The span does not depend on the bias; if it did, a caller could not
     * reserve the right amount of space before choosing one. */
    if (out.image_span != sized.image_span) {
        return -1;
    }
    if (out.entry != ELFT_DYN_BIAS + 0x10ull) {
        return -1;
    }
    if (out.min_vaddr != ELFT_DYN_BIAS ||
        out.end_vaddr != ELFT_DYN_BIAS + 0x2000ull) {
        return -1;
    }
    if (out.count != 2 || out.seg[0].vaddr != ELFT_DYN_BIAS ||
        out.seg[1].vaddr != ELFT_DYN_BIAS + 0x1000ull) {
        return -1;
    }
    /* AT_PHDR after the bias, not before: an interpreter told the file-relative
     * address would read the program headers out of whatever is at 64. */
    if (out.phdr_vaddr != ELFT_DYN_BIAS + 64ull) {
        return -1;
    }
    /* Permissions and file bytes must still resolve at the biased addresses,
     * which is the whole point of reporting them biased. */
    if (vibeos_elf_page_flags(&out, ELFT_DYN_BIAS) !=
        (VIBEOS_ELF_R | VIBEOS_ELF_X)) {
        return -1;
    }
    if (vibeos_elf_page_flags(&out, ELFT_DYN_BIAS + 0x1000ull) !=
        (VIBEOS_ELF_R | VIBEOS_ELF_W)) {
        return -1;
    }
    if (vibeos_elf_page_flags(&out, 0) != 0) {
        return -1;   /* nothing is left behind at the unbiased address */
    }
    memset(page, 0xEE, sizeof(page));
    vibeos_elf_fill_page(&out, img, ELFT_DYN_BIAS, page);
    if (page[0x100] != 0x5A || page[0] != 0x7F) {
        return -1;
    }
    for (i = 0x800; i < VIBEOS_ELF_PAGE_SIZE; i++) {
        if (page[i] != 0) {
            return -1;   /* past filesz: padding, and it must be zeroed */
        }
    }
    return 0;
}

/* The bias is arithmetic on an address the file supplied, so every way it can
 * go wrong has to end in a refusal rather than a wrong mapping. */
static int test_elf_dyn_rejects_crafted(void) {
    static uint8_t img[8192];
    vibeos_elf_image_t out;
    uint64_t len;
    elft_seg_t dyn[2] = {
        {1u, VIBEOS_ELF_R | VIBEOS_ELF_X, 0, 0, 0x800, 0x800},
        {1u, VIBEOS_ELF_R | VIBEOS_ELF_W, 0x1000, 0x1000, 0x40, 0x200},
    };
    elft_seg_t exec = {1u, VIBEOS_ELF_R | VIBEOS_ELF_X, 0x400, ELFT_BASE, 0x100, 0x100};

    /* A sub-page bias would leave every segment straddling a page boundary the
     * caller maps whole. */
    len = elft_build(img, sizeof(img), 0x10, dyn, 2, 3);
    if (vibeos_elf_parse_ex(img, len, ELFT_BASE + 0x800ull, ELFT_BASE, ELFT_LIMIT,
                            VIBEOS_ELF_ALLOW_DYN, &out) != VIBEOS_ELF_EMALFORMED) {
        return -1;
    }

    /* Biased past the range the caller permits. The check has to happen on the
     * biased address; on the file's own it would pass. */
    len = elft_build(img, sizeof(img), 0x10, dyn, 2, 3);
    if (vibeos_elf_parse_ex(img, len, ELFT_BASE + 0x3FF000ull, ELFT_BASE,
                            ELFT_LIMIT, VIBEOS_ELF_ALLOW_DYN, &out) !=
        VIBEOS_ELF_ERANGE) {
        return -1;
    }

    /* vaddr + bias wrapping 64 bits. Only the second segment wraps, and the
     * entry point does not, so the refusal has to come from the segment's own
     * arithmetic - left unchecked, the wrapped address lands back at the
     * bottom of memory and looks perfectly reasonable. */
    {
        elft_seg_t wrap[2] = {
            {1u, VIBEOS_ELF_R | VIBEOS_ELF_X, 0x400, 0x1000, 0x100, 0x400},
            {1u, VIBEOS_ELF_R | VIBEOS_ELF_W, 0x600, 0x100000000ull, 0x100, 0x100},
        };
        /* The bias is chosen so the surviving segment stays well clear of the
         * top of memory: otherwise page_up rejects the image for its own
         * reasons and the segment check is never the thing under test. */
        len = elft_build(img, sizeof(img), 0x1000, wrap, 2, 3);
        if (vibeos_elf_parse_ex(img, len, 0xFFFFFFFF00000000ull, 0,
                                0xFFFFFFFFFFFFFFFFull, VIBEOS_ELF_ALLOW_DYN,
                                &out) != VIBEOS_ELF_EMALFORMED) {
            return -1;
        }
    }

    /* ET_EXEC is not relocatable: its addresses are absolute and biasing them
     * moves the pages out from under the program's own references. */
    len = elft_build(img, sizeof(img), ELFT_BASE, &exec, 1, 2);
    if (vibeos_elf_parse_ex(img, len, 0x1000, ELFT_BASE, ELFT_LIMIT,
                            VIBEOS_ELF_ALLOW_DYN, &out) != VIBEOS_ELF_EMALFORMED) {
        return -1;
    }
    /* ...but the same file with no bias is exactly what it was before. */
    len = elft_build(img, sizeof(img), ELFT_BASE, &exec, 1, 2);
    if (vibeos_elf_parse_ex(img, len, 0, ELFT_BASE, ELFT_LIMIT,
                            VIBEOS_ELF_ALLOW_DYN, &out) != VIBEOS_ELF_OK) {
        return -1;
    }
    if (out.is_dyn || out.load_bias != 0 || out.entry != ELFT_BASE) {
        return -1;
    }
    return 0;
}

/* PT_INTERP names the file the kernel must run instead of this one, so the
 * path is copied out whole or the file is refused - never truncated, because a
 * truncated path names a different file. */
static int test_elf_interp_reported(void) {
    static uint8_t img[8192];
    vibeos_elf_image_t out;
    uint64_t len;
    const uint64_t plen = sizeof(ELFT_INTERP_PATH);   /* includes the NUL */
    elft_seg_t segs[2] = {
        {1u, VIBEOS_ELF_R | VIBEOS_ELF_X, 0, 0, 0x800, 0x800},
        {3u /* PT_INTERP */, VIBEOS_ELF_R, 0x900, 0, 0, 0},
    };
    elft_seg_t three[3];

    segs[1].filesz = plen;
    segs[1].memsz = plen;

    /* Not asked for: still refused, so a caller that cannot load an
     * interpreter cannot be handed a file that needs one. */
    len = elft_build(img, sizeof(img), 0x10, segs, 2, 3);
    elft_put_str(img, 0x900, ELFT_INTERP_PATH);
    if (vibeos_elf_parse_ex(img, len, 0, 0, ELFT_LIMIT,
                            VIBEOS_ELF_ALLOW_DYN, &out) != VIBEOS_ELF_EDYNAMIC) {
        return -1;
    }

    /* Asked for: reported, alongside a perfectly normal biased image. */
    len = elft_build(img, sizeof(img), 0x10, segs, 2, 3);
    elft_put_str(img, 0x900, ELFT_INTERP_PATH);
    if (vibeos_elf_parse_ex(img, len, ELFT_DYN_BIAS, ELFT_BASE, ELFT_LIMIT,
                            VIBEOS_ELF_ALLOW_DYN | VIBEOS_ELF_ALLOW_INTERP,
                            &out) != VIBEOS_ELF_OK) {
        return -1;
    }
    if (!out.has_interp || strcmp(out.interp, ELFT_INTERP_PATH) != 0) {
        return -1;
    }
    /* PT_INTERP is not loadable, so it must not have become a segment or
     * stretched the span the caller reserves. */
    if (out.count != 1 || out.end_vaddr != ELFT_DYN_BIAS + 0x1000ull) {
        return -1;
    }

    /* A path the file never terminated. Terminating it here would turn a
     * malformed file into a request to open some prefix of a path. */
    segs[1].filesz = plen - 1u;
    len = elft_build(img, sizeof(img), 0x10, segs, 2, 3);
    elft_put_str(img, 0x900, ELFT_INTERP_PATH);
    if (vibeos_elf_parse_ex(img, len, 0, 0, ELFT_LIMIT,
                            VIBEOS_ELF_ALLOW_DYN | VIBEOS_ELF_ALLOW_INTERP,
                            &out) != VIBEOS_ELF_EMALFORMED) {
        return -1;
    }

    /* Longer than the buffer that holds it. */
    segs[1].filesz = VIBEOS_ELF_MAX_INTERP + 1u;
    segs[1].memsz = segs[1].filesz;
    len = elft_build(img, sizeof(img), 0x10, segs, 2, 3);
    memset(img + 0x900, 'a', (size_t)segs[1].filesz - 1u);
    img[0x900 + segs[1].filesz - 1u] = 0;
    if (vibeos_elf_parse_ex(img, len, 0, 0, ELFT_LIMIT,
                            VIBEOS_ELF_ALLOW_DYN | VIBEOS_ELF_ALLOW_INTERP,
                            &out) != VIBEOS_ELF_EMALFORMED) {
        return -1;
    }

    /* Empty. */
    segs[1].filesz = 0;
    segs[1].memsz = 0;
    len = elft_build(img, sizeof(img), 0x10, segs, 2, 3);
    if (vibeos_elf_parse_ex(img, len, 0, 0, ELFT_LIMIT,
                            VIBEOS_ELF_ALLOW_DYN | VIBEOS_ELF_ALLOW_INTERP,
                            &out) != VIBEOS_ELF_EMALFORMED) {
        return -1;
    }

    /* Running off the end of the file: read as-is this would walk past the
     * image the caller actually holds. */
    segs[1].filesz = plen;
    segs[1].memsz = plen;
    len = elft_build(img, sizeof(img), 0x10, segs, 2, 3);
    elft_put_str(img, 0x900, ELFT_INTERP_PATH);
    if (vibeos_elf_parse_ex(img, 0x905, 0, 0, ELFT_LIMIT,
                            VIBEOS_ELF_ALLOW_DYN | VIBEOS_ELF_ALLOW_INTERP,
                            &out) != VIBEOS_ELF_ETRUNCATED) {
        return -1;
    }

    /* Two interpreters is not a choice to make on the file's behalf. */
    three[0] = segs[0];
    three[1] = segs[1];
    three[2] = segs[1];
    three[2].off = 0xA00;
    len = elft_build(img, sizeof(img), 0x10, three, 3, 3);
    elft_put_str(img, 0x900, ELFT_INTERP_PATH);
    elft_put_str(img, 0xA00, ELFT_INTERP_PATH);
    if (vibeos_elf_parse_ex(img, len, 0, 0, ELFT_LIMIT,
                            VIBEOS_ELF_ALLOW_DYN | VIBEOS_ELF_ALLOW_INTERP,
                            &out) != VIBEOS_ELF_EMALFORMED) {
        return -1;
    }
    return 0;
}

/* AT_BASE is where the interpreter relocates itself from. Without it a
 * dynamic program faults on its very first relocation. */
static int test_elf_stack_at_base(void) {
    static const char *const argv[] = {"/bin/true", NULL};
    vibeos_elf_stack_desc_t d;
    uint64_t sp, p;
    int i;
    int seen_base = 0, seen_null = 0;

    memset(&d, 0, sizeof(d));
    d.argv = argv;
    d.entry = 0x400123ull;
    d.interp_base = 0x7FFFF7000000ull;

    sp = vibeos_elf_build_stack(stackt_buf, STACKT_LEN, STACKT_TOP, &d);
    if (sp == 0 || (sp & 0xFu) != 0u) {
        return -1;
    }
    /* The extra pair has to have been budgeted for, not just written: an
     * auxv one pair longer than the space reserved for it runs straight into
     * the argument strings sitting above. */
    if (strcmp(stackt_str(stackt_word(sp + 8u)), argv[0]) != 0) {
        return -1;
    }
    p = sp + 8u + 16u + 8u;   /* argc, argv[0] + NULL, envp NULL */
    for (i = 0; i < 32; i++) {
        uint64_t key = stackt_word(p);
        uint64_t val = stackt_word(p + 8u);
        p += 16u;
        if (key == VIBEOS_AT_BASE) {
            seen_base = (val == 0x7FFFF7000000ull);
        }
        if (key == VIBEOS_AT_NULL) {
            seen_null = 1;
            break;
        }
    }
    if (!seen_base || !seen_null) {
        return -1;
    }

    /* With no interpreter it must be absent, not zero: 0 is a legal load
     * address and a libc would believe it. */
    d.interp_base = 0;
    sp = vibeos_elf_build_stack(stackt_buf, STACKT_LEN, STACKT_TOP, &d);
    if (sp == 0) {
        return -1;
    }
    p = sp + 8u + 16u + 8u;
    for (i = 0; i < 32; i++) {
        uint64_t key = stackt_word(p);
        p += 16u;
        if (key == VIBEOS_AT_BASE) {
            return -1;
        }
        if (key == VIBEOS_AT_NULL) {
            return 0;
        }
    }
    return -1;   /* never terminated */
}

/* Reserving a physical range is what stops a kernel object from living at an
 * address a process can shadow, so the arithmetic is worth checking directly
 * rather than inferring it from a boot that happened not to crash. */
typedef struct {
    vibeos_pmm_range_t got[8];
    uint32_t n;
} ram_given_t;

static void ram_given(void *ctx, uint64_t base, uint64_t len) {
    ram_given_t *g = ctx;

    if (g->n < 8u) {
        g->got[g->n].base = base;
        g->got[g->n].end = base + len;
    }
    g->n++;
}

/* The RAM beside the pool: what the firmware's boot services held is RAM, what
 * they still hold - and the loader's memory - is not (M-198). */
static int test_pmm_ram(void) {
    static const vibeos_memory_region_t map[] = {
        { 0x0ull, 0x9F000ull, VIBEOS_MEMORY_REGION_USABLE, 0 },
        { 0x100000ull, 0x200000ull, VIBEOS_MEMORY_REGION_BOOT_SERVICES, 0 },
        { 0x300000ull, 0x100000ull, VIBEOS_MEMORY_REGION_RESERVED, 0 },
        { 0x400800ull, 0x10000ull, VIBEOS_MEMORY_REGION_USABLE, 0 },
        { 0x500000ull, 0x10000ull, VIBEOS_MEMORY_REGION_ACPI_RECLAIMABLE, 0 },
        { 0x700800ull, 0x1FF800ull, VIBEOS_MEMORY_REGION_BOOT_SERVICES, 0 },   /* from half a page */
        { 0xA00000ull, 0x100000ull, VIBEOS_MEMORY_REGION_USABLE, 0 },
    };
    static const vibeos_pmm_range_t keep[] = {
        { 0x240800ull, 0x241800ull },      /* touches two pages */
        { 0x180000ull, 0x200000ull },      /* before it, and listed after */
        { 0x3F0000ull, 0x402000ull },      /* the front of a region */
        { 0x900000ull, 0x900000ull },      /* nothing */
    };
    static const vibeos_pmm_range_t want[] = {
        { 0x120000ull, 0x180000ull }, { 0x200000ull, 0x240000ull }, { 0x242000ull, 0x300000ull },
        { 0x402000ull, 0x410000ull }, { 0x701000ull, 0x800000ull },
    };
    vibeos_boot_info_t bi;
    vibeos_pmm_range_t span;
    ram_given_t g;

    memset(&bi, 0, sizeof(bi));
    memset(&g, 0, sizeof(g));
    bi.memory_map = map;
    bi.memory_map_entries = sizeof(map) / sizeof(map[0]);
    if (vibeos_pmm_ram_span(&bi, 0x120000ull, 0x800000ull, &span) != 0 ||
        span.base != 0x120000ull || span.end != 0x800000ull ||
        vibeos_pmm_ram_span(&bi, 0xB00000ull, 0xC00000ull, &span) == 0) {
        printf("FAIL:the span of a map's RAM\n");
        return -1;
    }
    vibeos_pmm_ram_each(&bi, 0x120000ull, 0x800000ull, keep, 4u, ram_given, &g);
    if (g.n != 5u || memcmp(g.got, want, sizeof(want)) != 0) {
        printf("FAIL:the RAM beside the pool\n");
        return -1;
    }
    return 0;
}

static int test_pmm_reserve(void) {
    vibeos_pmm_t pmm;
    void *a;

    /* A reservation covering the front of the region moves the base past it. */
    if (vibeos_pmm_init(&pmm, 0x100000u, 0x100000u, 4096u) != 0) {
        return -1;
    }
    if (vibeos_pmm_reserve(&pmm, 0x100000u, 0x10000u) != 0) {
        return -1;
    }
    if (pmm.base != 0x110000u || pmm.size_bytes != 0xF0000u) {
        return -1;
    }
    a = vibeos_pmm_alloc_page(&pmm);
    if ((uintptr_t)a < 0x110000u) {
        return -1;   /* handed out a reserved page */
    }

    /* Covering the tail shrinks the region instead. */
    if (vibeos_pmm_init(&pmm, 0x100000u, 0x100000u, 4096u) != 0) {
        return -1;
    }
    if (vibeos_pmm_reserve(&pmm, 0x1F0000u, 0x20000u) != 0) {
        return -1;
    }
    if (pmm.base != 0x100000u || pmm.size_bytes != 0xF0000u) {
        return -1;
    }

    /* A range that splits the region keeps the larger side; the allocator is a
     * bump allocator over one range and cannot hold a hole. */
    if (vibeos_pmm_init(&pmm, 0x100000u, 0x100000u, 4096u) != 0) {
        return -1;
    }
    if (vibeos_pmm_reserve(&pmm, 0x120000u, 0x1000u) != 0) {
        return -1;
    }
    if (pmm.base != 0x121000u || pmm.size_bytes != 0xDF000u) {
        return -1;   /* the suffix is larger than the 0x20000 prefix */
    }

    /* No overlap at all is success and changes nothing. */
    if (vibeos_pmm_init(&pmm, 0x100000u, 0x100000u, 4096u) != 0) {
        return -1;
    }
    if (vibeos_pmm_reserve(&pmm, 0x400000u, 0x800000u) != 0) {
        return -1;
    }
    if (pmm.base != 0x100000u || pmm.size_bytes != 0x100000u) {
        return -1;
    }

    /* A reservation swallowing the whole region has to fail rather than leave
     * an allocator with nothing in it. */
    if (vibeos_pmm_init(&pmm, 0x100000u, 0x10000u, 4096u) != 0) {
        return -1;
    }
    if (vibeos_pmm_reserve(&pmm, 0x100000u, 0x10000u) == 0) {
        return -1;
    }

    /* Reserving after something has been handed out would be a lie: that page
     * may already be inside the range. */
    if (vibeos_pmm_init(&pmm, 0x100000u, 0x100000u, 4096u) != 0) {
        return -1;
    }
    if (vibeos_pmm_alloc_page(&pmm) == 0) {
        return -1;
    }
    if (vibeos_pmm_reserve(&pmm, 0x180000u, 0x1000u) == 0) {
        return -1;
    }
    return 0;
}

/* ---- block cache ---------------------------------------------------------
 *
 * Driven against an array rather than a disk, which is the point of the cache
 * living in kernel/fs: eviction order and write-back timing are exactly the
 * things that are invisible in a boot and obvious in a sweep.
 */
#define BCT_SECTORS 64u

typedef struct {
    uint8_t disk[BCT_SECTORS][VIBEOS_BLOCK_SIZE];
    uint32_t reads;
    uint32_t writes;
    int fail_writes;
    int fail_reads;
} bct_disk_t;

static bct_disk_t g_bct;

static int bct_read(void *ctx, uint64_t lba, void *buf) {
    bct_disk_t *d = (bct_disk_t *)ctx;
    if (d->fail_reads || lba >= BCT_SECTORS) {
        return -1;
    }
    memcpy(buf, d->disk[lba], VIBEOS_BLOCK_SIZE);
    d->reads++;
    return 0;
}

static int bct_write(void *ctx, uint64_t lba, const void *buf) {
    bct_disk_t *d = (bct_disk_t *)ctx;
    if (d->fail_writes || lba >= BCT_SECTORS) {
        return -1;
    }
    memcpy(d->disk[lba], buf, VIBEOS_BLOCK_SIZE);
    d->writes++;
    return 0;
}

static void bct_reset(void) {
    uint32_t i, j;
    memset(&g_bct, 0, sizeof(g_bct));
    for (i = 0; i < BCT_SECTORS; i++) {
        for (j = 0; j < VIBEOS_BLOCK_SIZE; j++) {
            g_bct.disk[i][j] = (uint8_t)(i * 7u + j);
        }
    }
}

#define BCT_SLOTS 4u
static uint8_t g_bct_storage[BCT_SLOTS][VIBEOS_BLOCK_SIZE];
static vibeos_block_slot_t g_bct_slots[BCT_SLOTS];

static void bct_setup(vibeos_blockcache_t *bc, vibeos_blockdev_t *dev, int writable) {
    uint32_t i;
    bct_reset();
    for (i = 0; i < BCT_SLOTS; i++) {
        g_bct_slots[i].data = g_bct_storage[i];
    }
    memset(dev, 0, sizeof(*dev));
    dev->read = bct_read;
    dev->write = writable ? bct_write : 0;
    dev->ctx = &g_bct;
    dev->sectors = BCT_SECTORS;
    (void)vibeos_blockcache_init(bc, dev, g_bct_slots, BCT_SLOTS);
}

static int test_blockcache_hits(void) {
    vibeos_blockcache_t bc;
    vibeos_blockdev_t dev;
    uint8_t buf[VIBEOS_BLOCK_SIZE];

    bct_setup(&bc, &dev, 1);
    if (vibeos_blockcache_read(&bc, 5, buf) != 0 || buf[0] != (uint8_t)(5u * 7u)) {
        return -1;
    }
    if (g_bct.reads != 1u) {
        return -1;
    }
    /* The second read of the same block must not reach the device - that is
     * the entire reason the cache exists. */
    if (vibeos_blockcache_read(&bc, 5, buf) != 0 || g_bct.reads != 1u) {
        return -1;
    }
    if (bc.hits != 1u || bc.misses != 1u) {
        return -1;
    }
    /* Out of range is refused rather than passed to the device. */
    if (vibeos_blockcache_read(&bc, BCT_SECTORS, buf) == 0) {
        return -1;
    }
    return 0;
}

/* M-230: a cache is locked by its own word, around everything it does, and let
 * go of on every way out - a refusal and a device's error among them. */
static volatile uint32_t *g_bcl_word;
static uint32_t g_bcl_taken, g_bcl_wrong;

static void bcl_lock(volatile uint32_t *word) {
    g_bcl_wrong += *word != 0u;
    *word = 1u;
    g_bcl_word = word;
    g_bcl_taken++;
}

static void bcl_unlock(volatile uint32_t *word) {
    g_bcl_wrong += *word != 1u;
    *word = 0u;
}

static int test_blockcache_lock(void) {
    static uint8_t mem[2][4][VIBEOS_BLOCK_SIZE], buf[2u * VIBEOS_BLOCK_SIZE];
    static vibeos_blockcache_t bc[2];
    vibeos_block_slot_t slots[2][4];
    vibeos_blockdev_t dev;
    uint32_t i, k, was;
    int bad = 0;

    memset(&dev, 0, sizeof(dev));
    dev.read = bct_read;
    dev.write = bct_write;
    dev.ctx = &g_bct;
    dev.sectors = BCT_SECTORS;
    bct_reset();
    for (k = 0; k < 2u; k++) {
        memset(slots[k], 0, sizeof(slots[k]));
        for (i = 0; i < 4u; i++) {
            slots[k][i].data = mem[k][i];
        }
        if (vibeos_blockcache_init(&bc[k], &dev, slots[k], 4u) != 0) {
            return -1;
        }
    }
    g_bcl_wrong = 0;
    vibeos_blockcache_set_lock(bcl_lock, bcl_unlock);
    for (k = 0; k < 2u; k++) {
        for (i = 0; i < 7u; i++) {
            was = g_bcl_taken;
            switch (i) {
            case 0: bad |= vibeos_blockcache_read(&bc[k], 1, buf) != 0; break;
            case 1: bad |= vibeos_blockcache_read_many(&bc[k], 2, buf, 2) != 0; break;
            case 2: bad |= vibeos_blockcache_write(&bc[k], 1, buf) != 0; break;
            case 3: bad |= vibeos_blockcache_flush(&bc[k]) != 0; break;
            case 4: vibeos_blockcache_invalidate(&bc[k]); break;
            case 5: g_bct.fail_reads = 1; bad |= vibeos_blockcache_read(&bc[k], 1, buf) == 0; break;
            default: bad |= vibeos_blockcache_read_many(&bc[k], 1, buf, 2) == 0; g_bct.fail_reads = 0; break;
            }
            bad |= g_bcl_taken != was + 1u || g_bcl_word != &bc[k].lock_word || bc[k].lock_word != 0u;
        }
    }
    vibeos_blockcache_set_lock(0, 0);
    return bad || g_bcl_wrong != 0u ? -1 : 0;
}

/* M-230: which slot is reused, and in which order a flush writes, against a
 * model that keeps the order of use as a plain list. */
static uint64_t g_bct_order[BCT_SECTORS];
static uint32_t g_bct_order_n;
static int bct_write_noting(void *ctx, uint64_t lba, const void *buf) {
    g_bct_order[g_bct_order_n++ % BCT_SECTORS] = lba;
    return bct_write(ctx, lba, buf);
}

static int test_blockcache_order(void) {
    static uint8_t mem[13][VIBEOS_BLOCK_SIZE];
    vibeos_block_slot_t slots[13];
    vibeos_blockcache_t bc;
    vibeos_blockdev_t dev;
    uint8_t buf[VIBEOS_BLOCK_SIZE];
    uint64_t used[13];               /* the model: the last used first */
    uint8_t dirty[BCT_SECTORS] = { 0 };
    uint32_t n = 0, i, k, step, rnd = 7u;

    memset(slots, 0, sizeof(slots));
    for (i = 0; i < 13u; i++) {
        slots[i].data = mem[i];
    }
    bct_setup(&bc, &dev, 1);
    dev.write = bct_write_noting;
    if (vibeos_blockcache_init(&bc, &dev, slots, 13u) != 0) {
        return -1;
    }
    g_bct_order_n = 0;
    for (step = 0; step < 4000u; step++) {
        const uint64_t lba = (rnd = rnd * 1103515245u + 12345u) >> 16 & (BCT_SECTORS - 1u);
        const uint32_t what = (rnd >> 8) % 16u;
        const uint64_t misses = bc.misses;
        int held;

        if (what == 0u) {
            uint32_t want = 0;

            g_bct_order_n = 0;
            if (vibeos_blockcache_flush(&bc) != 0) {
                return -2;
            }
            for (i = 0; i < BCT_SECTORS; i++) {
                if (dirty[i]) {
                    if (want >= g_bct_order_n || g_bct_order[want] != i) {
                        printf("FAIL:blockcache a flush did not write sector %u in its turn\n", i);
                        return -3;
                    }
                    want++;
                    dirty[i] = 0;
                }
            }
            if (want != g_bct_order_n) {
                printf("FAIL:blockcache a flush wrote %u sectors, %u were dirty\n", g_bct_order_n, want);
                return -4;
            }
            continue;
        }
        if (what == 1u && step % 5u == 0u) {
            if (vibeos_blockcache_flush(&bc) != 0) {
                return -2;
            }
            vibeos_blockcache_invalidate(&bc);
            memset(dirty, 0, sizeof(dirty));
            n = 0;
            continue;
        }
        for (k = 0; k < n && used[k] != lba; k++) {
        }
        held = k < n;
        if (!held && n < 13u) {
            n++;
        } else if (!held) {
            k = 12u;
            dirty[used[k]] = 0;      /* written out as it leaves */
        }
        memmove(&used[1], &used[0], k * sizeof(used[0]));
        used[0] = lba;
        if (what < 9u) {
            if (vibeos_blockcache_read(&bc, lba, buf) != 0) {
                return -5;
            }
        } else {
            memset(buf, (int)step, sizeof(buf));
            if (vibeos_blockcache_write(&bc, lba, buf) != 0) {
                return -5;
            }
            dirty[lba] = 1;
        }
        if ((bc.misses == misses) != held) {
            printf("FAIL:blockcache step %u: a block %s the thirteen last used was %s\n", step,
                   held ? "among" : "outside", held ? "gone" : "still there");
            return -6;
        }
    }
    return 0;
}

static int test_blockcache_writeback(void) {
    vibeos_blockcache_t bc;
    vibeos_blockdev_t dev;
    uint8_t buf[VIBEOS_BLOCK_SIZE];
    uint32_t i;

    bct_setup(&bc, &dev, 1);
    for (i = 0; i < VIBEOS_BLOCK_SIZE; i++) {
        buf[i] = 0xAB;
    }
    if (vibeos_blockcache_write(&bc, 9, buf) != 0) {
        return -1;
    }
    /* Write-back: the device must NOT have been touched yet. A cache that
     * writes through is a cache that cannot order anything, which is the
     * property a journal will need. */
    if (g_bct.writes != 0u || g_bct.disk[9][0] == 0xAB) {
        return -1;
    }
    /* Reading it back comes from the cache and sees the new bytes. */
    memset(buf, 0, sizeof(buf));
    if (vibeos_blockcache_read(&bc, 9, buf) != 0 || buf[0] != 0xAB) {
        return -1;
    }
    if (vibeos_blockcache_flush(&bc) != 0) {
        return -1;
    }
    if (g_bct.writes != 1u || g_bct.disk[9][0] != 0xAB) {
        return -1;
    }
    /* Flushing twice must not write twice: the block is no longer dirty. */
    if (vibeos_blockcache_flush(&bc) != 0 || g_bct.writes != 1u) {
        return -1;
    }
    return 0;
}

static int test_blockcache_eviction(void) {
    vibeos_blockcache_t bc;
    vibeos_blockdev_t dev;
    uint8_t buf[VIBEOS_BLOCK_SIZE];
    uint32_t i;

    bct_setup(&bc, &dev, 1);
    /* Dirty one block, then push it out by touching more blocks than there
     * are slots. Eviction must write it, not drop it - dropping would discard
     * a write the caller was told had succeeded. */
    for (i = 0; i < VIBEOS_BLOCK_SIZE; i++) {
        buf[i] = 0x5C;
    }
    if (vibeos_blockcache_write(&bc, 1, buf) != 0) {
        return -1;
    }
    for (i = 2; i < 2u + BCT_SLOTS; i++) {
        if (vibeos_blockcache_read(&bc, i, buf) != 0) {
            return -1;
        }
    }
    if (g_bct.disk[1][0] != 0x5C || bc.writebacks != 1u) {
        return -1;
    }
    /* And the evicted block really left the cache: reading it again costs a
     * device read. */
    {
        uint32_t before = g_bct.reads;
        if (vibeos_blockcache_read(&bc, 1, buf) != 0 || g_bct.reads != before + 1u) {
            return -1;
        }
        if (buf[0] != 0x5C) {
            return -1;   /* what came back must be what was written */
        }
    }
    return 0;
}

/* E4-017: consecutive dirty sectors go to write_many as one command - the
 * pair ext4's superblock is, above all - and the data is what was written. */
static uint32_t g_bct_runs, g_bct_run_lba[8], g_bct_run_n[8];

static int bct_write_many(void *ctx, uint64_t lba, const void *buf, uint32_t n) {
    bct_disk_t *d = (bct_disk_t *)ctx;
    uint32_t k;

    if (lba + n > BCT_SECTORS || g_bct_runs >= 8u) {
        return -1;
    }
    for (k = 0; k < n; k++) {
        memcpy(d->disk[lba + k], (const uint8_t *)buf + k * VIBEOS_BLOCK_SIZE, VIBEOS_BLOCK_SIZE);
    }
    g_bct_run_lba[g_bct_runs] = (uint32_t)lba;
    g_bct_run_n[g_bct_runs] = n;
    g_bct_runs++;
    return 0;
}

static int test_blockcache_runs(void) {
    vibeos_blockcache_t bc;
    vibeos_blockdev_t dev;
    uint8_t a[VIBEOS_BLOCK_SIZE], b[VIBEOS_BLOCK_SIZE], c[VIBEOS_BLOCK_SIZE];

    bct_setup(&bc, &dev, 1);
    dev.write_many = bct_write_many;
    g_bct_runs = 0;
    memset(a, 0xA1, sizeof(a));
    memset(b, 0xB2, sizeof(b));
    memset(c, 0xC3, sizeof(c));
    /* Out of order on purpose: the run is by sector, not by when or where. */
    if (vibeos_blockcache_write(&bc, 3, b) != 0 || vibeos_blockcache_write(&bc, 10, c) != 0 ||
        vibeos_blockcache_write(&bc, 2, a) != 0 || vibeos_blockcache_flush(&bc) != 0) {
        printf("FAIL: test_blockcache_runs setup\n");
        return 1;
    }
    if (g_bct_runs != 2u || g_bct_run_lba[0] != 2u || g_bct_run_n[0] != 2u || g_bct_run_lba[1] != 10u ||
        g_bct_run_n[1] != 1u) {
        printf("FAIL: test_blockcache_runs: %u commands, first at %u of %u sectors - wanted 2: 2+2 and 10+1\n",
               g_bct_runs, g_bct_run_lba[0], g_bct_run_n[0]);
        return 1;
    }
    if (memcmp(g_bct.disk[2], a, sizeof(a)) != 0 || memcmp(g_bct.disk[3], b, sizeof(b)) != 0 ||
        memcmp(g_bct.disk[10], c, sizeof(c)) != 0 || g_bct.writes != 0u || bc.runs != 2u) {
        printf("FAIL: test_blockcache_runs: the bytes, or a single-sector write made\n");
        return 1;
    }
    /* Clean afterwards: a second flush sends nothing. */
    if (vibeos_blockcache_flush(&bc) != 0 || g_bct_runs != 2u) {
        printf("FAIL: test_blockcache_runs: a flushed run went again\n");
        return 1;
    }
    return 0;
}

/* read_many (#89): every run of misses one device command, a block the cache
 * holds - dirty here, so newer than the disk - taken from the cache and
 * cutting the run, and what was read kept for the next read. */
static uint32_t g_bct_rruns, g_bct_rrun_lba[4], g_bct_rrun_n[4];

static int bct_read_many(void *ctx, uint64_t lba, void *buf, uint32_t n) {
    bct_disk_t *d = (bct_disk_t *)ctx;
    if (lba >= BCT_SECTORS || n > BCT_SECTORS - lba) {
        return -1;
    }
    memcpy(buf, d->disk[lba], (size_t)n * VIBEOS_BLOCK_SIZE);
    if (g_bct_rruns < 4u) {
        g_bct_rrun_lba[g_bct_rruns] = (uint32_t)lba;
        g_bct_rrun_n[g_bct_rruns] = n;
    }
    g_bct_rruns++;
    return 0;
}

static int test_blockcache_read_many(void) {
    vibeos_blockcache_t bc;
    vibeos_blockdev_t dev;
    uint8_t d5[VIBEOS_BLOCK_SIZE], got[6 * VIBEOS_BLOCK_SIZE];
    uint32_t i;

    bct_setup(&bc, &dev, 1);
    dev.read_many = bct_read_many;
    g_bct_rruns = 0;
    memset(d5, 0xD5, sizeof(d5));
    if (vibeos_blockcache_write(&bc, 5, d5) != 0 || vibeos_blockcache_read_many(&bc, 2, got, 6) != 0) {
        printf("FAIL: test_blockcache_read_many setup\n");
        return 1;
    }
    if (g_bct_rruns != 2u || g_bct_rrun_lba[0] != 2u || g_bct_rrun_n[0] != 3u || g_bct_rrun_lba[1] != 6u ||
        g_bct_rrun_n[1] != 2u || g_bct.reads != 0u || bc.read_runs != 2u) {
        printf("FAIL: test_blockcache_read_many: %u commands, first at %u of %u - wanted 2+3 and 6+2\n",
               g_bct_rruns, g_bct_rrun_lba[0], g_bct_rrun_n[0]);
        return 1;
    }
    for (i = 0; i < 6u; i++) {
        const uint8_t *want = (i == 3u) ? d5 : g_bct.disk[2u + i];
        if (memcmp(got + i * VIBEOS_BLOCK_SIZE, want, VIBEOS_BLOCK_SIZE) != 0) {
            printf("FAIL: test_blockcache_read_many: sector %u is not %s\n", 2u + i,
                   i == 3u ? "the cache's dirty copy" : "the disk's");
            return 1;
        }
    }
    /* The last two read are cached: reading them again asks the device nothing. */
    if (vibeos_blockcache_read_many(&bc, 6, got, 2) != 0 || g_bct_rruns != 2u || g_bct.reads != 0u ||
        memcmp(got, g_bct.disk[6], VIBEOS_BLOCK_SIZE) != 0) {
        printf("FAIL: test_blockcache_read_many: a block just read was not kept\n");
        return 1;
    }
    return 0;
}

static int test_blockcache_failures(void) {
    vibeos_blockcache_t bc;
    vibeos_blockdev_t dev;
    uint8_t buf[VIBEOS_BLOCK_SIZE];

    /* A read-only device refuses writes rather than accepting them and
     * failing later at flush, when the caller has moved on. */
    bct_setup(&bc, &dev, 0);
    if (vibeos_blockcache_write(&bc, 3, buf) == 0) {
        return -1;
    }

    /* A device that fails must produce a failed read, not a stale slot that
     * later looks valid. */
    bct_setup(&bc, &dev, 1);
    g_bct.fail_reads = 1;
    if (vibeos_blockcache_read(&bc, 4, buf) == 0) {
        return -1;
    }
    g_bct.fail_reads = 0;
    if (vibeos_blockcache_read(&bc, 4, buf) != 0 || buf[0] != (uint8_t)(4u * 7u)) {
        return -1;
    }

    /* A flush that cannot write must say so. Reporting success would let a
     * journal trust an ordering that never reached the disk. */
    bct_setup(&bc, &dev, 1);
    memset(buf, 0x11, sizeof(buf));
    if (vibeos_blockcache_write(&bc, 6, buf) != 0) {
        return -1;
    }
    g_bct.fail_writes = 1;
    if (vibeos_blockcache_flush(&bc) == 0) {
        return -1;
    }
    /* Still dirty, so a later successful flush still writes it. */
    g_bct.fail_writes = 0;
    if (vibeos_blockcache_flush(&bc) != 0 || g_bct.disk[6][0] != 0x11) {
        return -1;
    }

    /* Invalidate drops dirty data on purpose; the caller flushes first if it
     * wanted it kept. */
    bct_setup(&bc, &dev, 1);
    memset(buf, 0x22, sizeof(buf));
    if (vibeos_blockcache_write(&bc, 7, buf) != 0) {
        return -1;
    }
    vibeos_blockcache_invalidate(&bc);
    if (vibeos_blockcache_flush(&bc) != 0 || g_bct.writes != 0u) {
        return -1;
    }
    return 0;
}

/* ---- partition tables ----------------------------------------------------
 *
 * Fabricated tables rather than a disk image: every case below is a byte
 * layout, and a boot can only tell you that one particular real table worked.
 */
static uint8_t g_pt_sector[512];
static uint8_t g_pt_entries[128 * 4];

static void pt_wr32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

static void pt_wr64(uint8_t *p, uint64_t v) {
    pt_wr32(p, (uint32_t)v);
    pt_wr32(p + 4, (uint32_t)(v >> 32));
}

static void pt_mbr_entry(uint32_t idx, uint8_t type, uint32_t first, uint32_t count) {
    uint8_t *e = g_pt_sector + 446u + idx * 16u;
    memset(e, 0, 16);
    e[4] = type;
    pt_wr32(e + 8, first);
    pt_wr32(e + 12, count);
}

static int test_partition_mbr(void) {
    vibeos_parttable_t tbl;
    int protective = 0;

    memset(g_pt_sector, 0, sizeof(g_pt_sector));
    /* No signature: not a table, and saying so beats reporting zero
     * partitions, which is what an empty-but-valid table looks like. */
    if (vibeos_partition_parse_mbr(g_pt_sector, &tbl, &protective) == 0) {
        return -1;
    }
    g_pt_sector[510] = 0x55; g_pt_sector[511] = 0xAA;

    pt_mbr_entry(0, 0x0Cu, 2048u, 100000u);   /* FAT32 LBA */
    pt_mbr_entry(1, 0x83u, 200000u, 50000u);  /* Linux */
    pt_mbr_entry(2, 0x00u, 0u, 0u);           /* empty slot in the middle */
    pt_mbr_entry(3, 0x0Cu, 300000u, 0u);      /* zero length: not a partition */

    if (vibeos_partition_parse_mbr(g_pt_sector, &tbl, &protective) != 0) {
        return -1;
    }
    if (tbl.count != 2u || protective != 0 || tbl.is_gpt != 0) {
        return -1;
    }
    if (tbl.entry[0].first_lba != 2048u || tbl.entry[0].sector_count != 100000u) {
        return -1;
    }
    if (tbl.entry[0].kind != VIBEOS_PART_FAT || tbl.entry[0].mbr_type != 0x0Cu) {
        return -1;
    }
    if (tbl.entry[1].kind != VIBEOS_PART_LINUX) {
        return -1;
    }

    /* A protective entry is reported as such and not as a partition -
     * mounting it would hand a filesystem the whole disk including the GPT. */
    memset(g_pt_sector + 446, 0, 64);
    g_pt_sector[510] = 0x55; g_pt_sector[511] = 0xAA;
    pt_mbr_entry(0, 0xEEu, 1u, 0xFFFFFFFFu);
    if (vibeos_partition_parse_mbr(g_pt_sector, &tbl, &protective) != 0) {
        return -1;
    }
    if (tbl.count != 0u || protective != 1) {
        return -1;
    }

    /* A table is checked against the disk it is on (M-170): inside it, past
     * sector 0, and no range named twice - by either parser. Each refusal is
     * counted as a bad table. */
    uint64_t bad_before = vibeos_mbz_count(VIBEOS_MBZ_PARTITION_BAD_TABLE);
    memset(g_pt_sector + 446, 0, 64);
    pt_mbr_entry(0, 0x83u, 2048u, 1000u);
    pt_mbr_entry(1, 0x83u, 3048u, 1000u);   /* right after: apart */
    if (vibeos_partition_parse_mbr(g_pt_sector, &tbl, &protective) != 0 ||
        vibeos_partition_check(&tbl, 4048u) != 0) {
        return -1;   /* two partitions side by side, ending at the disk's end */
    }
    if (vibeos_partition_check(&tbl, 4047u) == 0) {
        return -1;   /* one sector past the end */
    }
    pt_mbr_entry(1, 0x83u, 3000u, 1000u);   /* its first 48 sectors are the first one's */
    if (vibeos_partition_parse_mbr(g_pt_sector, &tbl, &protective) != 0 ||
        vibeos_partition_check(&tbl, 0u) == 0) {
        return -1;
    }
    pt_mbr_entry(1, 0x83u, 0u, 10u);         /* over the table itself */
    if (vibeos_partition_parse_mbr(g_pt_sector, &tbl, &protective) != 0 ||
        vibeos_partition_check(&tbl, 0u) == 0) {
        return -1;
    }
    if (vibeos_mbz_count(VIBEOS_MBZ_PARTITION_BAD_TABLE) != bad_before + 3u) {
        return -1;
    }
    return 0;
}

/* Build a GPT header and entry array that check out, so a test can then break
 * exactly one thing and see it refused. */
static void pt_build_gpt(uint32_t entry_count, uint32_t entry_size) {
    uint8_t *h = g_pt_sector;
    uint32_t crc;

    memset(g_pt_sector, 0, sizeof(g_pt_sector));
    memset(g_pt_entries, 0, sizeof(g_pt_entries));
    memcpy(h, "EFI PART", 8);
    pt_wr32(h + 12, 92u);           /* header size */
    pt_wr64(h + 40, 34u);           /* first usable */
    pt_wr64(h + 48, 1000000u);      /* last usable  */
    pt_wr32(h + 80, entry_count);
    pt_wr32(h + 84, entry_size);

    /* One EFI system partition, one Linux one, named. */
    memcpy(g_pt_entries, "\x28\x73\x2A\xC1\x1F\xF8\xD2\x11\xBA\x4B\x00\xA0\xC9\x3E\xC9\x3B", 16);
    pt_wr64(g_pt_entries + 32, 2048u);
    pt_wr64(g_pt_entries + 40, 4095u);
    g_pt_entries[56] = 'E'; g_pt_entries[58] = 'S'; g_pt_entries[60] = 'P';

    memcpy(g_pt_entries + entry_size,
           "\xAF\x3D\xC6\x0F\x83\x84\x72\x47\x8E\x79\x3D\x69\xD8\x47\x7D\xE4", 16);
    pt_wr64(g_pt_entries + entry_size + 32, 4096u);
    pt_wr64(g_pt_entries + entry_size + 40, 8191u);

    pt_wr32(h + 88, vibeos_partition_crc32(g_pt_entries, entry_count * entry_size));
    pt_wr32(h + 16, 0);
    crc = vibeos_partition_crc32(h, 92u);
    pt_wr32(h + 16, crc);
}

static int test_partition_gpt(void) {
    vibeos_parttable_t tbl;

    pt_build_gpt(4u, 128u);
    if (vibeos_partition_parse_gpt(g_pt_sector, g_pt_entries, sizeof(g_pt_entries),
                                   1000000u, &tbl) != 0) {
        return -1;
    }
    if (!tbl.is_gpt || tbl.count != 2u) {
        return -1;
    }
    if (tbl.entry[0].first_lba != 2048u || tbl.entry[0].sector_count != 2048u) {
        return -1;
    }
    if (tbl.entry[0].kind != VIBEOS_PART_EFI_SYSTEM) {
        return -1;
    }
    if (strcmp(tbl.entry[0].name, "ESP") != 0) {
        return -1;
    }
    if (tbl.entry[1].kind != VIBEOS_PART_LINUX) {
        return -1;
    }
    return 0;
}

static int test_partition_gpt_refusals(void) {
    vibeos_parttable_t tbl;

    /* A corrupt header CRC. A table that fails its own checksum says where
     * other people's data begins, so using it cautiously is not an option. */
    pt_build_gpt(4u, 128u);
    g_pt_sector[20] ^= 0xFFu;
    if (vibeos_partition_parse_gpt(g_pt_sector, g_pt_entries, sizeof(g_pt_entries),
                                   1000000u, &tbl) == 0) {
        return -1;
    }

    /* A corrupt entry array, with the header still intact.
     *
     * The byte flipped is an attribute flag, chosen because nothing else in
     * the parser looks at it: corrupting a boundary field instead would be
     * refused for being an impossible partition, and the test would pass while
     * proving nothing about the checksum it names. */
    pt_build_gpt(4u, 128u);
    g_pt_entries[48] ^= 0xFFu;
    if (vibeos_partition_parse_gpt(g_pt_sector, g_pt_entries, sizeof(g_pt_entries),
                                   1000000u, &tbl) == 0) {
        return -1;
    }

    /* A header claiming more entries than the caller supplied bytes for.
     *
     * Everything stays consistent - the CRCs are correct over four entries -
     * and only the buffer handed in is short. Inflating the count instead
     * would make the checksum fail first, so the bounds check would never be
     * the reason for the refusal. */
    pt_build_gpt(4u, 128u);
    if (vibeos_partition_parse_gpt(g_pt_sector, g_pt_entries, 2u * 128u,
                                   1000000u, &tbl) == 0) {
        return -1;
    }

    /* A partition running off the end of the disk. */
    pt_build_gpt(4u, 128u);
    if (vibeos_partition_parse_gpt(g_pt_sector, g_pt_entries, sizeof(g_pt_entries),
                                   4000u, &tbl) == 0) {
        return -1;
    }

    /* A partition that ends before it begins. */
    pt_build_gpt(4u, 128u);
    pt_wr64(g_pt_entries + 40, 100u);
    pt_wr32(g_pt_sector + 88, vibeos_partition_crc32(g_pt_entries, 4u * 128u));
    pt_wr32(g_pt_sector + 16, 0);
    pt_wr32(g_pt_sector + 16, vibeos_partition_crc32(g_pt_sector, 92u));
    if (vibeos_partition_parse_gpt(g_pt_sector, g_pt_entries, sizeof(g_pt_entries),
                                   1000000u, &tbl) == 0) {
        return -1;
    }

    /* Not a GPT at all. */
    memset(g_pt_sector, 0, sizeof(g_pt_sector));
    if (vibeos_partition_parse_gpt(g_pt_sector, g_pt_entries, sizeof(g_pt_entries),
                                   1000000u, &tbl) == 0) {
        return -1;
    }
    return 0;
}

/* ---- ext2 ----------------------------------------------------------------
 *
 * A fabricated filesystem in an array. Building the image by hand is the point:
 * it is the only way to place a file's blocks exactly where the indirection
 * boundaries are, and those boundaries are what a real image almost never
 * exercises and a boot can never show you - a file simply reads back plausible
 * and wrong somewhere past its twelfth block.
 *
 * Layout, 1 KiB blocks, one group:
 *   block 0  padding (the superblock starts at byte 1024)
 *   block 1  superblock
 *   block 2  group descriptors
 *   block 3  inode table
 *   block 4  root directory data
 *   block 5+ file data
 */
#define E2_BLOCK 1024u
#define E2_BLOCKS 80u
#define E2_INODE_SIZE 128u

static uint8_t g_e2[E2_BLOCKS * E2_BLOCK];

static void e2_w16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void e2_w32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

static uint8_t *e2_block(uint32_t n) { return g_e2 + (uint64_t)n * E2_BLOCK; }

/* One inode, written into the table at block 3. */
/* An inode the fixture fills in, with the one link every file in use has: an
 * inode with none is a free one, and since E4-012 the reader refuses a node
 * whose inode has no links - the fixture used to leave i_links_count zero,
 * which no volume a real tool wrote ever does. */
static uint8_t *e2_inode(uint32_t ino) {
    uint8_t *p = e2_block(3) + (uint64_t)(ino - 1u) * E2_INODE_SIZE;

    p[0x1A] = 1u;
    return p;
}

static void e2_dirent(uint8_t *at, uint32_t ino, const char *name, uint16_t reclen) {
    uint32_t n = 0;
    while (name[n]) { n++; }
    e2_w32(at, ino);
    e2_w16(at + 4, reclen);
    at[6] = (uint8_t)n;
    at[7] = 0;
    memcpy(at + 8, name, n);
}

/* Build an image with:
 *   inode 2  root directory, containing "." ".." "small" "big"
 *   inode 11 "small", 100 bytes, one direct block
 *   inode 12 "big", spanning direct blocks and into single indirection, with a
 *            hole where a block pointer is zero
 */
static void e2_build(void) {
    uint8_t *sb, *gd, *root, *ino, *ind;
    uint32_t i;

    memset(g_e2, 0, sizeof(g_e2));
    /* Block zero is padding before the superblock, and it is filled with a
     * marker rather than left zeroed on purpose: a driver that treats a hole
     * as a real block reads block zero, and if that block were zeroes the
     * mistake would produce exactly the right answer. */
    memset(e2_block(0), 0xEE, E2_BLOCK);

    sb = e2_block(1);
    e2_w32(sb + 0, 32u);          /* inodes count      */
    e2_w32(sb + 4, E2_BLOCKS);    /* blocks count      */
    e2_w32(sb + 20, 1u);          /* first data block  */
    e2_w32(sb + 24, 0u);          /* log block size -> 1024 */
    e2_w32(sb + 32, E2_BLOCKS);   /* blocks per group  */
    e2_w32(sb + 40, 32u);         /* inodes per group  */
    e2_w16(sb + 56, 0xEF53u);     /* magic             */
    e2_w32(sb + 76, 0u);          /* revision 0 -> 128-byte inodes */

    gd = e2_block(2);
    e2_w32(gd + 8, 3u);           /* inode table starts at block 3 */

    /* Root directory: one block of entries. */
    ino = e2_inode(2);
    e2_w16(ino + 0, 0x41EDu);     /* directory, 0755 */
    e2_w32(ino + 4, E2_BLOCK);    /* size            */
    e2_w32(ino + 40, 4u);         /* first direct block */

    root = e2_block(4);
    e2_dirent(root + 0,   2u,  ".",     12u);
    e2_dirent(root + 12,  2u,  "..",    12u);
    e2_dirent(root + 24,  11u, "small", 16u);
    e2_dirent(root + 40,  12u, "big",   (uint16_t)(E2_BLOCK - 40u));

    /* "small": 100 bytes in block 5. */
    ino = e2_inode(11);
    /* 0600 and 1000's: neither what the VFS makes up for a node with no mode
     * (0644, root's), so the test below can tell the driver read them (M-143). */
    e2_w16(ino + 0, 0x8180u);     /* regular, 0600 */
    e2_w16(ino + 2, 1000u);       /* uid */
    e2_w16(ino + 0x18, 1000u);    /* gid */
    e2_w16(ino + 0x1A, 1u);       /* links */
    e2_w32(ino + 4, 100u);
    e2_w32(ino + 40, 5u);
    for (i = 0; i < 100u; i++) {
        e2_block(5)[i] = (uint8_t)(i + 1u);
    }

    /* "big": 14 blocks. Twelve direct (6..17, with 10 left as a hole), then
     * single indirection through block 20 for blocks 12 and 13. */
    ino = e2_inode(12);
    e2_w16(ino + 0, 0x81A4u);
    e2_w32(ino + 4, 14u * E2_BLOCK);
    for (i = 0; i < 12u; i++) {
        /* Block index 4 is deliberately left zero: a hole. */
        e2_w32(ino + 40 + i * 4u, (i == 4u) ? 0u : (6u + i));
    }
    e2_w32(ino + 40 + 12u * 4u, 20u);      /* single indirect block */
    ind = e2_block(20);
    e2_w32(ind + 0, 30u);
    e2_w32(ind + 4, 31u);

    /* Fill every data block with a byte identifying it, so a wrong mapping
     * produces the wrong marker rather than something that merely looks odd. */
    for (i = 0; i < 12u; i++) {
        if (i != 4u) {
            memset(e2_block(6u + i), (int)(0xA0u + i), E2_BLOCK);
        }
    }
    memset(e2_block(30), 0xC0, E2_BLOCK);
    memset(e2_block(31), 0xC1, E2_BLOCK);
}

static int e2_dev_read(void *ctx, uint64_t lba, void *buf) {
    (void)ctx;
    if (lba >= (uint64_t)E2_BLOCKS * (E2_BLOCK / VIBEOS_BLOCK_SIZE)) {
        return -1;
    }
    memcpy(buf, g_e2 + lba * VIBEOS_BLOCK_SIZE, VIBEOS_BLOCK_SIZE);
    return 0;
}

#define E2_SLOTS 8u
static uint8_t g_e2_cache_mem[E2_SLOTS][VIBEOS_BLOCK_SIZE];
static vibeos_block_slot_t g_e2_slots[E2_SLOTS];

static int e2_mount(vibeos_ext2_t *fs, vibeos_blockcache_t *bc,
                    vibeos_blockdev_t *dev) {
    uint32_t i;
    e2_build();
    for (i = 0; i < E2_SLOTS; i++) {
        g_e2_slots[i].data = g_e2_cache_mem[i];
    }
    memset(dev, 0, sizeof(*dev));
    dev->read = e2_dev_read;
    dev->write = 0;
    dev->ctx = 0;
    dev->sectors = (uint64_t)E2_BLOCKS * (E2_BLOCK / VIBEOS_BLOCK_SIZE);
    if (vibeos_blockcache_init(bc, dev, g_e2_slots, E2_SLOTS) != 0) {
        return -1;
    }
    return vibeos_ext2_mount(fs, bc, 0);
}

/* H-013: an ext2 block pointer names a block of this volume, or nothing.
 *
 * ext2_read_block turned any block number into part_lba + block * sectors, and
 * the mount did not even keep blocks_count, so nothing could have checked it.
 * The block layer bounds a read by the device, not by the volume - so a pointer
 * past the volume but inside the device read another partition's sectors.
 *
 * The test image's volume is exactly as large as its device, which would make a
 * pointer past the volume fail at the device and pass this test for the wrong
 * reason. So the superblock here declares half the device, and "small" points at
 * a block in the other half, filled with a marker. */
static int test_ext2_block_pointer_outside_volume(void) {
    vibeos_ext2_t fs;
    vibeos_blockcache_t bc;
    vibeos_blockdev_t dev;
    vibeos_fs_node_t node;
    vibeos_fsmount_t mnt;
    uint8_t buf[E2_BLOCK];
    long n;

    if (e2_mount(&fs, &bc, &dev) != 0) {
        return -1;
    }
    e2_w32(e2_block(1) + 4, E2_BLOCKS / 2u);        /* the volume: 40 blocks   */
    memset(e2_block(50), 0x5A, E2_BLOCK);            /* past it, on the device  */
    e2_w32(e2_inode(11) + 40, 50u);                  /* "small" points there    */
    vibeos_blockcache_invalidate(&bc);
    if (vibeos_ext2_mount(&fs, &bc, 0) != 0 ||
        vibeos_fs_mount(&mnt, vibeos_ext2_ops(), &fs, "ext2") != 0) {
        return -1;
    }
    if (vibeos_fs_lookup(&mnt, "/small", &node) != 0) {
        return -1;   /* the file itself is inside the volume and must be found */
    }
    memset(buf, 0, sizeof(buf));
    n = vibeos_fs_read_at(&mnt, &node, 0, buf, 100u);
    if (n > 0 || buf[0] == 0x5Au) {
        return -1;   /* read a block that is not part of this volume */
    }
    return 0;
}

static int test_ext2_mount_and_lookup(void) {
    vibeos_ext2_t fs;
    vibeos_blockcache_t bc;
    vibeos_blockdev_t dev;
    vibeos_fs_node_t node;
    vibeos_fsmount_t mnt;

    if (e2_mount(&fs, &bc, &dev) != 0) {
        return -1;
    }
    if (fs.block_size != 1024u || fs.inode_size != 128u) {
        return -1;
    }
    if (vibeos_fs_mount(&mnt, vibeos_ext2_ops(), &fs, "ext2") != 0) {
        return -1;
    }
    /* The root, and a file inside it, through the same interface FAT uses. */
    if (vibeos_fs_lookup(&mnt, "/", &node) != 0 || !node.is_dir) {
        return -1;
    }
    if (vibeos_fs_lookup(&mnt, "/small", &node) != 0) {
        return -1;
    }
    if (node.is_dir || node.size != 100u || node.id != 11u) {
        return -1;
    }
    if (vibeos_fs_lookup(&mnt, "missing", &node) == 0) {
        return -1;
    }
    /* Read-only: the wrapper must refuse rather than follow a null pointer. */
    if (vibeos_fs_write_file(&mnt, "/small", "x", 1u) >= 0) {
        return -1;
    }
    if (vibeos_fs_mkdir(&mnt, "/d") == 0) {
        return -1;
    }
    return 0;
}

/* ---- the VFS's own lock, for drivers that ask for it ------------------------
 *
 * A driver that sets `serialize` is entered holding its mount's lock, so it
 * needs none of its own. The fake driver below asserts the lock is held in
 * every operation it is asked; the counts say every call was bracketed, and a
 * driver that does not ask is entered without it. */

static int g_vl_held;
static int g_vl_taken;
static int g_vl_unheld_calls;

/* The names' word (#195) is counted apart: taken around every change to a
 * name, and always before the driver's. */
static const volatile uint32_t *g_vl_names;
static int g_vl_names_taken, g_vl_names_wrong;

static void vl_lock(volatile uint32_t *w) {
    if (w == g_vl_names) {
        g_vl_names_wrong += *w != 0u || g_vl_held != 0;
        g_vl_names_taken++;
    } else {
        g_vl_held++;
        g_vl_taken++;
    }
    *w = 1u;
}
static void vl_unlock(volatile uint32_t *w) {
    g_vl_names_wrong += w == g_vl_names && g_vl_held != 0;
    g_vl_held -= w != g_vl_names;
    *w = 0u;
}

static void vl_check(void) {
    if (g_vl_held != 1) {
        g_vl_unheld_calls++;
    }
}

static int vl_lookup(void *fs, const char *p, vibeos_fs_node_t *o) { (void)fs; (void)p; vl_check(); o->id = 1; return 0; }
static long vl_read_at(void *fs, const vibeos_fs_node_t *n, uint64_t off, void *b, uint32_t l) {
    (void)fs; (void)n; (void)off; (void)b; vl_check(); return (long)l;
}
static long vl_write_at(void *fs, const vibeos_fs_node_t *n, uint64_t off, const void *b, uint32_t l) {
    (void)fs; (void)n; (void)off; (void)b; vl_check(); return (long)l;
}
static int vl_path(void *fs, const char *p) { (void)fs; (void)p; vl_check(); return 0; }
static int vl_mkdir(void *fs, const char *p, const vibeos_fs_attr_t *as) { (void)as; return vl_path(fs, p); }
static int vl_create(void *fs, const char *p, uint32_t m, vibeos_fs_node_t *o) {
    (void)fs; (void)p; (void)m; vl_check(); o->id = 2; return 0;
}
static int vl_rename(void *fs, const char *a, const char *b, uint32_t f) { (void)fs; (void)a; (void)b; (void)f; vl_check(); return 0; }
static int vl_truncate(void *fs, const vibeos_fs_node_t *n, uint64_t s) { (void)fs; (void)n; (void)s; vl_check(); return 0; }
static int vl_statfs(void *fs, vibeos_fs_statfs_t *o) { (void)fs; (void)o; vl_check(); return 0; }
static int vl_sync(void *fs) { (void)fs; vl_check(); return 0; }

static int test_vfs_serializes(void) {
    static vibeos_fs_ops_t ops = {
        .lookup = vl_lookup, .read_at = vl_read_at, .write_at = vl_write_at, .unlink = vl_path,
        .mkdir = vl_mkdir, .rmdir = vl_path, .create = vl_create, .rename = vl_rename,
        .truncate = vl_truncate, .statfs = vl_statfs, .sync = vl_sync, .serialize = 1,
    };
    static vibeos_fsmount_t m;   /* g_vl_names points into it */
    vibeos_fs_node_t n;
    vibeos_fs_statfs_t st;
    char buf[8];
    int ok = 1;

    vibeos_fs_set_mount_lock(vl_lock, vl_unlock);
    g_vl_held = g_vl_taken = g_vl_unheld_calls = 0;
    g_vl_names = &m.names_word;
    g_vl_names_taken = g_vl_names_wrong = 0;
    ok &= vibeos_fs_mount(&m, &ops, 0, "serialised") == 0;
    ok &= vibeos_fs_lookup(&m, "/a", &n) == 0;
    ok &= vibeos_fs_read_at(&m, &n, 0, buf, 4) == 4;
    ok &= vibeos_fs_write_at(&m, &n, 0, buf, 4) == 4;
    ok &= vibeos_fs_create(&m, "/b", 0644u, &n) == 0;
    ok &= vibeos_fs_mkdir(&m, "/d") == 0 && vibeos_fs_rmdir(&m, "/d") == 0;
    ok &= vibeos_fs_rename(&m, "/b", "/c", 0) == 0 && vibeos_fs_unlink(&m, "/c") == 0;
    ok &= vibeos_fs_truncate(&m, &n, 0) == 0 && vibeos_fs_statfs(&m, &st) == 0 && vibeos_fs_sync(&m) == 0;
    ok &= vibeos_fs_read_file(&m, "/a", buf, sizeof(buf)) >= 0;
    if (!ok || g_vl_unheld_calls != 0 || g_vl_held != 0 || g_vl_taken != 12) {   /* read_file of an empty file is a lookup alone */
        fprintf(stderr, "FAIL:vfs_serializes ok=%d unheld=%d held=%d taken=%d\n", ok, g_vl_unheld_calls,
                g_vl_held, g_vl_taken);
        vibeos_fs_set_mount_lock(0, 0);
        return 1;
    }
    /* create, mkdir, rmdir, rename, unlink */
    if (g_vl_names_taken != 5 || g_vl_names_wrong != 0 || m.names_word != 0u) {
        fprintf(stderr, "FAIL:vfs_serializes names taken=%d wrong=%d\n", g_vl_names_taken, g_vl_names_wrong);
        vibeos_fs_set_mount_lock(0, 0);
        return 1;
    }
    /* A driver that does not ask is not locked by the VFS: a device's read
     * may wait for input, and must not hold its volume meanwhile. */
    ops.serialize = 0;
    g_vl_taken = 0;
    (void)vibeos_fs_lookup(&m, "/a", &n);
    /* Nor are names held that nobody changes through here, /proc's (M-427). */
    ops.names_by_kernel = 1;
    g_vl_names_taken = 0;
    ok = vibeos_fs_unlink(&m, "/c") == 0 && g_vl_names_taken == 0 && vibeos_procfs_ops()->names_by_kernel;
    ops.names_by_kernel = 0;
    vibeos_fs_set_mount_lock(0, 0);
    if (g_vl_taken != 0 || !ok) {
        fprintf(stderr, "FAIL:vfs_serializes a driver that did not ask was locked%s\n", ok ? "" : ", its names");
        return 1;
    }
    /* A copy of a mount carries a lock of its own, so two callers would be
     * inside one volume at once: it is named, and the mount itself is not. */
    {
        vibeos_fsmount_t copy = m;
        uint64_t before = vibeos_mbz_count(VIBEOS_MBZ_MOUNT_COPIED);

        (void)vibeos_fs_lookup(&m, "/a", &n);
        if (vibeos_mbz_count(VIBEOS_MBZ_MOUNT_COPIED) != before) {
            fprintf(stderr, "FAIL:vfs_serializes the mount itself was called a copy\n");
            return 1;
        }
        (void)vibeos_fs_lookup(&copy, "/a", &n);
        if (vibeos_mbz_count(VIBEOS_MBZ_MOUNT_COPIED) != before + 1u) {
            fprintf(stderr, "FAIL:vfs_serializes a copied mount went unnoticed\n");
            return 1;
        }
    }
    return 0;
}

/* Every length and every alignment, both ways the kernel has of computing it,
 * against the definition a bit at a time. */
static int test_ext2_crc32c(void) {
    static uint8_t buf[4096 + 16];
    uint32_t i, at, len, k;

    if (vibeos_ext2_crc32c(~0u, "123456789", 9u) != ~0xE3069283u ||
        vibeos_ext2_crc32c_table(~0u, "123456789", 9u) != ~0xE3069283u) {
        printf("FAIL:crc32c the published check value\n");
        return -1;
    }
    for (i = 0; i < sizeof(buf); i++) {
        buf[i] = (uint8_t)(i * 167u + (i >> 5));
    }
    for (at = 0; at < 9u; at++) {
        uint32_t want = 0x12345678u + at;

        for (len = 0; len <= 4096u; len++) {
            if (len < 70u || len > 4086u) {
                if (vibeos_ext2_crc32c(0x12345678u + at, buf + at, len) != want ||
                    vibeos_ext2_crc32c_table(0x12345678u + at, buf + at, len) != want) {
                    printf("FAIL:crc32c of %u bytes at %u\n", len, at);
                    return -1;
                }
            }
            want ^= buf[at + len];
            for (k = 0; k < 8u; k++) {
                want = (want >> 1) ^ (0x82F63B78u & (0u - (want & 1u)));
            }
        }
    }
    return 0;
}

static int test_ext2_read(void) {
    vibeos_ext2_t fs;
    vibeos_blockcache_t bc;
    vibeos_blockdev_t dev;
    vibeos_fs_node_t node;
    vibeos_fsmount_t mnt;
    uint8_t buf[E2_BLOCK * 2u];
    long n;
    uint32_t i;

    if (e2_mount(&fs, &bc, &dev) != 0 ||
        vibeos_fs_mount(&mnt, vibeos_ext2_ops(), &fs, "ext2") != 0) {
        return -1;
    }

    /* A short file out of one direct block. */
    if (vibeos_fs_lookup(&mnt, "small", &node) != 0) {
        return -1;
    }
    /* Its mode and owners, from the inode (M-143): the driver filled neither
     * and the VFS made up 0644 and root, so a root 0600 file on ext2 was
     * everybody's to read. */
    if (node.mode != (0100000u | 0600u) || node.uid != 1000u || node.gid != 1000u || node.nlink != 1u) {
        printf("FAIL:ext2 small has mode %o uid %u gid %u nlink %u, not 100600 1000 1000 1\n", node.mode,
               node.uid, node.gid, node.nlink);
        return -1;
    }
    n = vibeos_fs_read_at(&mnt, &node, 0, buf, sizeof(buf));
    if (n != 100) {
        return -1;   /* clamped to the file's size, not the buffer's */
    }
    for (i = 0; i < 100u; i++) {
        if (buf[i] != (uint8_t)(i + 1u)) {
            return -1;
        }
    }
    /* Reading past the end is end of file, not an error. */
    if (vibeos_fs_read_at(&mnt, &node, 100u, buf, 10u) != 0) {
        return -1;
    }

    if (vibeos_fs_lookup(&mnt, "big", &node) != 0 || node.size != 14u * E2_BLOCK) {
        return -1;
    }
    /* Direct block 0. */
    if (vibeos_fs_read_at(&mnt, &node, 0, buf, 16u) != 16 || buf[0] != 0xA0u) {
        return -1;
    }
    /* Direct block 11, the last one before indirection. */
    if (vibeos_fs_read_at(&mnt, &node, 11u * E2_BLOCK, buf, 16u) != 16 ||
        buf[0] != 0xABu) {
        return -1;
    }
    /* The first indirect block - the boundary that matters. */
    if (vibeos_fs_read_at(&mnt, &node, 12u * E2_BLOCK, buf, 16u) != 16 ||
        buf[0] != 0xC0u) {
        return -1;
    }
    if (vibeos_fs_read_at(&mnt, &node, 13u * E2_BLOCK, buf, 16u) != 16 ||
        buf[0] != 0xC1u) {
        return -1;
    }
    /* The hole reads as zeroes rather than failing: a sparse file is valid. */
    if (vibeos_fs_read_at(&mnt, &node, 4u * E2_BLOCK, buf, 16u) != 16) {
        return -1;
    }
    for (i = 0; i < 16u; i++) {
        if (buf[i] != 0u) {
            return -1;
        }
    }
    /* A read spanning the direct/indirect boundary must not repeat or skip. */
    n = vibeos_fs_read_at(&mnt, &node, 12u * E2_BLOCK - 8u, buf, 16u);
    if (n != 16) {
        return -1;
    }
    for (i = 0; i < 8u; i++) {
        if (buf[i] != 0xABu || buf[8u + i] != 0xC0u) {
            return -1;
        }
    }
    /* The next block of the same file: its inode and its pointer block come
     * from the caches, and the bytes are still the right ones (#108, #115). */
    {
        uint64_t hits = vibeos_ext2_cache_hits();

        if (vibeos_fs_read_at(&mnt, &node, 13u * E2_BLOCK, buf, 16u) != 16 || buf[0] != 0xC1u ||
            vibeos_ext2_cache_hits() < hits + 2u) {
            return -2;
        }
    }
    return 0;
}

static int test_ext2_list(void) {
    vibeos_ext2_t fs;
    vibeos_blockcache_t bc;
    vibeos_blockdev_t dev;
    vibeos_fsmount_t mnt;
    char name[VIBEOS_FS_NAME_MAX];
    uint64_t size = 0;
    int is_dir = 0;

    if (e2_mount(&fs, &bc, &dev) != 0 ||
        vibeos_fs_mount(&mnt, vibeos_ext2_ops(), &fs, "ext2") != 0) {
        return -1;
    }
    if (vibeos_fs_list(&mnt, "/", 0, name, sizeof(name), &size, &is_dir) != 0 ||
        strcmp(name, ".") != 0 || !is_dir) {
        return -1;
    }
    if (vibeos_fs_list(&mnt, "/", 2, name, sizeof(name), &size, &is_dir) != 0 ||
        strcmp(name, "small") != 0 || is_dir || size != 100u) {
        return -1;
    }
    if (vibeos_fs_list(&mnt, "/", 3, name, sizeof(name), &size, &is_dir) != 0 ||
        strcmp(name, "big") != 0) {
        return -1;
    }
    /* Past the last entry is a refusal, which is how a caller stops. */
    if (vibeos_fs_list(&mnt, "/", 4, name, sizeof(name), &size, &is_dir) == 0) {
        return -1;
    }
    /* Listing a file is not listing. */
    if (vibeos_fs_list(&mnt, "/small", 0, name, sizeof(name), &size, &is_dir) == 0) {
        return -1;
    }
    return 0;
}

/* M-049: readdir copies no more of a name than its record holds.
 *
 * ext2_dir_find checks `off + 8 + name_len` against the block; ext2_op_list, the
 * readdir path, did not, so a record whose name_len claims more than its own
 * record copied the bytes after it - the next records and, at the end of a
 * block, up to 254 bytes of the kernel stack array past it - into an ordinary
 * readdir(). Here "small"'s 16-byte record gets an 8-character name and a
 * name_len of 12: the four extra bytes are the next record's inode number, all
 * inside the block, so the unfixed driver returns a nine-character name
 * deterministically instead of depending on what the stack held. */
static int test_ext2_list_name_bounded(void) {
    vibeos_ext2_t fs;
    vibeos_blockcache_t bc;
    vibeos_blockdev_t dev;
    vibeos_fsmount_t mnt;
    char name[VIBEOS_FS_NAME_MAX];
    uint64_t size = 0;
    int is_dir = 0;
    uint8_t *rec;

    if (e2_mount(&fs, &bc, &dev) != 0) {
        return -1;
    }
    rec = e2_block(4) + 24;          /* "small": inode 11, record 16 bytes */
    rec[6] = 12u;                    /* name_len: four more than the record holds */
    memcpy(rec + 8, "abcdefgh", 8);  /* the name fills the record exactly */
    vibeos_blockcache_invalidate(&bc);
    if (vibeos_ext2_mount(&fs, &bc, 0) != 0 ||
        vibeos_fs_mount(&mnt, vibeos_ext2_ops(), &fs, "ext2") != 0) {
        return -1;
    }
    if (vibeos_fs_list(&mnt, "/", 2, name, sizeof(name), &size, &is_dir) == 0 &&
        strlen(name) > 8u) {
        printf("FAIL:ext2 readdir returned %u bytes of a name whose record holds 8\n",
               (unsigned)strlen(name));
        return -1;
    }
    return 0;
}

/* M-022: the directory size comes straight from the image, high half included.
 * (size + block - 1) / block wraps to zero for a size near 2^64, so a directory
 * whose size field says "enormous" scanned as empty and every name in it was
 * gone. The real blocks are still there and must still be found. */
static int test_ext2_dir_size_wrap(void) {
    vibeos_ext2_t fs;
    vibeos_blockcache_t bc;
    vibeos_blockdev_t dev;
    vibeos_fs_node_t node;
    vibeos_fsmount_t mnt;
    char name[VIBEOS_FS_NAME_MAX];
    uint64_t size = 0;
    int is_dir = 0;

    if (e2_mount(&fs, &bc, &dev) != 0) {
        return -1;
    }
    e2_w32(e2_inode(2) + 4, 0xFFFFFFFFu);       /* i_size                */
    e2_w32(e2_inode(2) + 108, 0xFFFFFFFFu);     /* i_dir_acl: high half  */
    vibeos_blockcache_invalidate(&bc);
    if (vibeos_ext2_mount(&fs, &bc, 0) != 0 ||
        vibeos_fs_mount(&mnt, vibeos_ext2_ops(), &fs, "ext2") != 0) {
        return -1;
    }
    if (vibeos_fs_lookup(&mnt, "/small", &node) != 0) {
        return -1;   /* RED without the fix: nblocks wrapped to 0 */
    }
    if (vibeos_fs_list(&mnt, "/", 2, name, sizeof(name), &size, &is_dir) != 0 ||
        strcmp(name, "small") != 0) {
        return -1;
    }
    return 0;
}

/* #202: a group's bitmap is one block, so a group has no more blocks or
 * inodes than a block has bits. The fixture's blocks are 1 KiB: 8192 bits. */
static int test_ext2_group_fits_bitmap(void) {
    vibeos_ext2_t fs;
    vibeos_blockcache_t bc;
    vibeos_blockdev_t dev;

    if (e2_mount(&fs, &bc, &dev) != 0) {
        return -1;
    }
    e2_w32(e2_block(1) + 32, 8193u);   /* blocks per group: one past the bitmap */
    vibeos_blockcache_invalidate(&bc);
    if (vibeos_ext2_mount(&fs, &bc, 0) == 0) {
        printf("FAIL:ext2 a group with more blocks than its bitmap has bits was mounted\n");
        return -1;
    }
    e2_w32(e2_block(1) + 32, E2_BLOCKS);
    e2_w32(e2_block(1) + 40, 8193u);   /* inodes per group, the same */
    vibeos_blockcache_invalidate(&bc);
    if (vibeos_ext2_mount(&fs, &bc, 0) == 0) {
        printf("FAIL:ext2 a group with more inodes than its bitmap has bits was mounted\n");
        return -1;
    }
    e2_w32(e2_block(1) + 40, 32u);
    vibeos_blockcache_invalidate(&bc);
    if (vibeos_ext2_mount(&fs, &bc, 0) != 0) {
        printf("FAIL:ext2 the fixture itself no longer mounts\n");
        return -1;
    }
    return 0;
}

/* Review v9, points 1-3, on the ext2/ext4 reader. */
uint32_t ext2_dir_nblocks(const vibeos_ext2_t *fs, uint64_t size);
uint32_t ext2_dir_blocks(const vibeos_ext2_t *fs, const uint8_t *inode);
int ext2_map_block(vibeos_ext2_t *fs, uint32_t ino, const uint8_t *inode, uint32_t n, uint64_t *out);
const vibeos_fs_driver_t *vibeos_ext2_fs_driver(void);

/* Pointers are read a sector at a time (M-178): one in the second sector of a
 * pointer block, at each of the three levels, and the first sector's again
 * after it, which the cache of the last sector must not answer for. */
static int test_ext2_pointer_sectors(void) {
    static const struct { uint64_t block; uint8_t want; } at[] = {
        {12u + 130u, 0xC1u}, {12u, 0xC0u}, {12u + 130u, 0xC1u},
        {12u + 256u + 200u * 256u + 140u, 0xC0u},
        {12u + 256u + 65536u + 130u * 65536u + 129u * 256u + 131u, 0xC1u}, {13u, 0xC1u},
    };
    vibeos_ext2_t fs;
    vibeos_blockcache_t bc;
    vibeos_blockdev_t dev;
    vibeos_fs_node_t node;
    vibeos_fsmount_t mnt;
    uint8_t buf[16];
    uint32_t i;

    if (e2_mount(&fs, &bc, &dev) != 0) {
        return -1;
    }
    e2_w32(e2_inode(12) + 108, 0x10u);   /* i_size_high: 64 GiB, so all of the tree is in it */
    e2_w32(e2_block(20) + 130u * 4u, 31u);
    e2_w32(e2_inode(12) + 40 + 13u * 4u, 40u);
    e2_w32(e2_block(40) + 200u * 4u, 41u);
    e2_w32(e2_block(41) + 140u * 4u, 30u);
    e2_w32(e2_inode(12) + 40 + 14u * 4u, 42u);
    e2_w32(e2_block(42) + 130u * 4u, 43u);
    e2_w32(e2_block(43) + 129u * 4u, 44u);
    e2_w32(e2_block(44) + 131u * 4u, 31u);
    vibeos_blockcache_invalidate(&bc);
    if (vibeos_ext2_mount(&fs, &bc, 0) != 0 ||
        vibeos_fs_mount(&mnt, vibeos_ext2_ops(), &fs, "ext2") != 0 ||
        vibeos_fs_lookup(&mnt, "big", &node) != 0) {
        return -1;
    }
    for (i = 0; i < sizeof(at) / sizeof(at[0]); i++) {
        if (vibeos_fs_read_at(&mnt, &node, at[i].block * E2_BLOCK, buf, 16u) != 16 || buf[0] != at[i].want) {
            printf("FAIL:ext2 the pointer to file block %u is read from its own sector\n", (unsigned)at[i].block);
            return -1;
        }
    }
    return 0;
}

/* Point 1: an index past the triple-indirect tree is refused before anything
 * is read. "big" gets a size far past per^3 blocks and a triple-indirect
 * pointer off the volume: a walker that goes into the tree for such an index
 * asks for that block, and the off-volume read is counted; one that knows the
 * tree's size asks for nothing. */
static int test_ext2_triple_indirect_bound(void) {
    vibeos_ext2_t fs;
    vibeos_blockcache_t bc;
    vibeos_blockdev_t dev;
    vibeos_fs_node_t node;
    vibeos_fsmount_t mnt;
    uint8_t buf[16];
    uint64_t before, at;

    if (e2_mount(&fs, &bc, &dev) != 0) {
        return -1;
    }
    e2_w32(e2_inode(12) + 108, 0x00100000u);           /* i_size_high: 2^52 bytes */
    e2_w32(e2_inode(12) + 40 + 14u * 4u, 0x00FFFFF0u); /* triple indirect, off the volume */
    vibeos_blockcache_invalidate(&bc);
    if (vibeos_ext2_mount(&fs, &bc, 0) != 0 ||
        vibeos_fs_mount(&mnt, vibeos_ext2_ops(), &fs, "ext2") != 0 ||
        vibeos_fs_lookup(&mnt, "big", &node) != 0) {
        return -1;
    }
    /* 1 KiB blocks: per = 256, the tree ends at 12 + 256 + 256^2 + 256^3. */
    at = (12ull + 256u + 65536u + 16777216u + 5u) * E2_BLOCK;
    before = vibeos_mbz_count(VIBEOS_MBZ_EXT2_BAD_METADATA);
    if (vibeos_fs_read_at(&mnt, &node, at, buf, sizeof(buf)) > 0) {
        return -1;
    }
    if (vibeos_mbz_count(VIBEOS_MBZ_EXT2_BAD_METADATA) != before) {
        printf("FAIL:ext2 an index past the triple-indirect tree was looked up in it\n");
        return -1;
    }
    return 0;
}

/* Point 2: a superblock that claims more blocks than its partition holds is
 * not mounted - reads are bounded by that claim, so they would reach the next
 * partition. */
static int test_ext2_partition_bound(void) {
    vibeos_ext2_t fs, state;
    vibeos_blockcache_t bc;
    vibeos_blockdev_t dev;
    vibeos_fsmount_t mnt;
    const uint64_t sectors = (uint64_t)E2_BLOCKS * (E2_BLOCK / VIBEOS_BLOCK_SIZE);

    if (e2_mount(&fs, &bc, &dev) != 0) {
        return -1;
    }
    memset(&state, 0, sizeof(state));
    if (vibeos_ext2_fs_driver()->mount(&mnt, &bc, 0, sectors - 1u, &state) == 0) {
        printf("FAIL:ext2 a volume larger than its partition was mounted\n");
        return -1;
    }
    memset(&state, 0, sizeof(state));
    if (vibeos_ext2_fs_driver()->mount(&mnt, &bc, 0, sectors, &state) != 0) {
        printf("FAIL:ext2 a volume that fits its partition exactly was refused\n");
        return -1;
    }
    /* H-043: a volume whose journal needs replaying is measured against its
     * partition before the replay, which writes wherever the journal's tags
     * say. Revision 1, so that it has feature words, with RECOVER set: one
     * sector short, it is refused without a replay being begun. */
    {
        uint8_t *sb = g_e2 + E2_BLOCK;

        e2_w32(sb + 76, 1u);          /* revision 1 */
        e2_w16(sb + 88, 128u);        /* inode size */
        e2_w32(sb + 0x60, 0x0004u);   /* INCOMPAT_RECOVER */
        vibeos_blockcache_invalidate(&bc);
        memset(&state, 0, sizeof(state));
        if (vibeos_ext2_fs_driver()->mount(&mnt, &bc, 0, sectors - 1u, &state) == 0 || state.replays != 0u) {
            printf("FAIL:ext2 a volume larger than its partition had its journal replayed (replays=%u)\n",
                   state.replays);
            return -1;
        }
        memset(&state, 0, sizeof(state));
        if (vibeos_ext2_fs_driver()->mount(&mnt, &bc, 0, sectors, &state) != 0 || state.replays != 0u) {
            printf("FAIL:ext2 a volume only looked at had its journal replayed (M-233)\n");
            return -1;
        }
        (void)vibeos_fs_reopen(&mnt, 1);
        if (state.replays != 1u) {
            printf("FAIL:ext2 a volume that fits and says RECOVER was not replayed\n");
            return -1;
        }
    }
    return 0;
}

/* Point 3: a directory count of 2^32 blocks, possible once blocks_count is
 * 64-bit, does not become 0 - a directory that scans as empty. */
/* M-144: an extent leaf out of order or overlapping is refused, as Linux's
 * ext4_valid_extent_entries refuses it: two extents claiming one file block
 * answered whichever came first. [0,2) at block 5 and [1,2) at block 7 overlap;
 * block 5 of the file, which neither covers, makes the search read both. */
static int test_ext2_extent_overlap(void) {
    vibeos_ext2_t fs;
    uint8_t ino[256];
    uint64_t out = 1;

    memset(&fs, 0, sizeof(fs));
    fs.block_size = 1024u;
    fs.blocks_count = 1000u;
    fs.incompat = 0x0040u;                                     /* extents */
    memset(ino, 0, sizeof(ino));
    ino[0] = 0xA4; ino[1] = 0x81;                              /* a regular file */
    ino[0x20 + 2] = 0x08;                                      /* EXT4_EXTENTS_FL */
    ino[40] = 0x0A; ino[41] = 0xF3;                            /* the header's magic */
    ino[42] = 2;                                               /* two entries */
    ino[44] = 4;                                               /* of four, depth 0 */
    ino[52] = 0; ino[56] = 2; ino[60] = 5;                     /* [0,2) at 5 */
    ino[64] = 1; ino[68] = 1; ino[72] = 7;                     /* [1,2) at 7 */
    if (ext2_map_block(&fs, 11u, ino, 5u, &out) != -1) {
        printf("FAIL:ext2 overlapping extents were read, block 5 mapped to %llu\n", (unsigned long long)out);
        return -1;
    }
    ino[64] = 2;                                               /* [2,3): in order */
    if (ext2_map_block(&fs, 11u, ino, 5u, &out) != 0 || out != 0u) {
        printf("FAIL:ext2 extents in order were refused\n");
        return -1;
    }
    return 0;
}

/* M-236: a tree with a level under its root - which had no fixture here - and
 * the extent the last block was in, kept for the next one and no longer than
 * the metadata it was read from. */
static int test_ext2_extent_kept(void) {
    vibeos_ext2_t fs;
    vibeos_blockcache_t bc;
    vibeos_blockdev_t dev;
    uint8_t ino[256], *leaf;
    uint64_t out = 0, hits;

    if (e2_mount(&fs, &bc, &dev) != 0) {
        return -1;
    }
    fs.incompat |= 0x0040u;
    memset(ino, 0, sizeof(ino));
    ino[0] = 0xA4; ino[1] = 0x81;
    ino[0x20 + 2] = 0x08;
    ino[40] = 0x0A; ino[41] = 0xF3;
    ino[42] = 1; ino[44] = 4; ino[46] = 1;                     /* one child, depth 1 */
    ino[56] = 60;                                              /* the leaf's block */
    leaf = e2_block(60);
    memset(leaf, 0, E2_BLOCK);
    leaf[0] = 0x0A; leaf[1] = 0xF3; leaf[2] = 2; leaf[4] = 84;
    leaf[12] = 0; leaf[16] = 3; leaf[20] = 5;                  /* [0,3) at 5 */
    leaf[24] = 3; leaf[28] = 1; leaf[32] = 20;                 /* [3,4) at 20 */
    vibeos_blockcache_invalidate(&bc);
    if (ext2_map_block(&fs, 11u, ino, 0u, &out) != 0 || out != 5u) {
        printf("FAIL:ext2 a block one level down the tree mapped to %llu\n", (unsigned long long)out);
        return -1;
    }
    hits = vibeos_ext2_cache_hits();
    leaf[20] = 9;                                              /* not looked at again */
    vibeos_blockcache_invalidate(&bc);
    if (ext2_map_block(&fs, 11u, ino, 2u, &out) != 0 || out != 7u || vibeos_ext2_cache_hits() != hits + 1u) {
        printf("FAIL:ext2 the next block of an extent walked the tree again\n");
        return -1;
    }
    if (ext2_map_block(&fs, 12u, ino, 2u, &out) != 0 || out != 11u) {
        printf("FAIL:ext2 a file was read from another's extent\n");
        return -1;
    }
    if (ext2_map_block(&fs, 12u, ino, 3u, &out) != 0 || out != 20u ||
        ext2_map_block(&fs, 12u, ino, 4u, &out) != 0 || out != 0u) {
        printf("FAIL:ext2 a block past the kept extent mapped to %llu\n", (unsigned long long)out);
        return -1;
    }
    leaf[32] = 21;
    vibeos_blockcache_invalidate(&bc);
    fs.meta_gen++;
    if (ext2_map_block(&fs, 12u, ino, 3u, &out) != 0 || out != 21u) {
        printf("FAIL:ext2 an extent was kept past a write of the metadata\n");
        return -1;
    }
    leaf[32] = 22;
    vibeos_blockcache_invalidate(&bc);
    ino[44] = 3;                                               /* the inode's own bytes */
    if (ext2_map_block(&fs, 12u, ino, 3u, &out) != 0 || out != 22u) {
        printf("FAIL:ext2 an extent was kept past a change of the inode\n");
        return -1;
    }
    return 0;
}

static int test_ext2_dir_nblocks_64(void) {
    vibeos_ext2_t fs;
    uint8_t ino[256];

    memset(&fs, 0, sizeof(fs));
    fs.block_size = 1024u;
    fs.blocks_count = 1ull << 40;
    if (ext2_dir_nblocks(&fs, (1ull << 32) * 1024u) != 0xFFFFFFFFu) {
        printf("FAIL:ext2 a directory of 2^32 blocks counted as %u\n",
               ext2_dir_nblocks(&fs, (1ull << 32) * 1024u));
        return -1;
    }
    /* M-141: a directory whose size says 2^40 bytes and which owns two
     * sectors - one 1 KiB block - is scanned for one block, not for the
     * volume's 2^32: what its size says beyond what it owns is holes. */
    memset(ino, 0, sizeof(ino));
    ino[0] = 0xED;
    ino[1] = 0x41;                  /* a directory */
    ino[0x6C + 1] = 1;              /* i_size_high: 2^40 bytes */
    ino[0x1C] = 2;                  /* i_blocks: two sectors */
    if (ext2_dir_blocks(&fs, ino) != 1u) {
        printf("FAIL:ext2 a directory owning one block is scanned for %u\n", ext2_dir_blocks(&fs, ino));
        return -1;
    }
    return 0;
}

static int test_ext2_refusals(void) {
    vibeos_ext2_t fs;
    vibeos_blockcache_t bc;
    vibeos_blockdev_t dev;

    /* A wrong magic is not an ext2 volume, and mounting one anyway would read
     * plausible bytes from the wrong offsets forever after. */
    if (e2_mount(&fs, &bc, &dev) != 0) {
        return -1;
    }
    e2_w16(e2_block(1) + 56, 0x1234u);
    vibeos_blockcache_invalidate(&bc);
    if (vibeos_ext2_mount(&fs, &bc, 0) == 0) {
        return -1;
    }

    /* A first data block past the end of the volume. These are unsigned, so
     * the subtraction that derives the group count does not go negative - it
     * wraps, and every bound derived from it afterwards is a bound against a
     * number that came out of a wrap. Refused at the source now rather than
     * surviving to be refused by the block cache at the far end, which would
     * be a refusal that says the wrong thing about why. */
    e2_build();
    e2_w32(e2_block(1) + 20, 0xFFFFFF00u);   /* s_first_data_block */
    vibeos_blockcache_invalidate(&bc);
    if (vibeos_ext2_mount(&fs, &bc, 0) == 0) {
        return -1;
    }

    /* And a volume claiming no blocks at all. */
    e2_build();
    e2_w32(e2_block(1) + 4, 0u);             /* s_blocks_count */
    vibeos_blockcache_invalidate(&bc);
    if (vibeos_ext2_mount(&fs, &bc, 0) == 0) {
        return -1;
    }

    /* A block size this driver does not support is refused rather than
     * approximated. */
    e2_build();
    e2_w32(e2_block(1) + 24, 5u);
    vibeos_blockcache_invalidate(&bc);
    if (vibeos_ext2_mount(&fs, &bc, 0) == 0) {
        return -1;
    }

    /* A directory record claiming zero length. Without the guard the scan
     * advances by zero and never terminates, so the failure mode here is a
     * hung test rather than a red one - which is why the guard exists at all
     * rather than being left to the caller. */
    {
        vibeos_fsmount_t mnt;
        vibeos_fs_node_t node;
        e2_build();
        e2_w16(e2_block(4) + 4, 0u);
        vibeos_blockcache_invalidate(&bc);
        if (vibeos_ext2_mount(&fs, &bc, 0) != 0 ||
            vibeos_fs_mount(&mnt, vibeos_ext2_ops(), &fs, "ext2") != 0) {
            return -1;
        }
        if (vibeos_fs_lookup(&mnt, "/small", &node) == 0) {
            return -1;   /* a corrupt directory cannot resolve a name */
        }
    }

    /* Zero inodes per group would divide by zero on the first lookup. */
    e2_build();
    e2_w32(e2_block(1) + 40, 0u);
    vibeos_blockcache_invalidate(&bc);
    if (vibeos_ext2_mount(&fs, &bc, 0) == 0) {
        return -1;
    }
    return 0;
}

/* ---- ISO9660 -------------------------------------------------------------
 *
 * A fabricated disc. The cases that matter are all about names: ISO9660 stores
 * them upper case with a version suffix, so "vmlinuz" is "VMLINUZ;1" on the
 * disc, and a driver that reports the stored form hands back a name its caller
 * cannot pass to open().
 */
#define ISO_SECTORS 40u
static uint8_t g_iso[ISO_SECTORS * VIBEOS_ISO_SECTOR];

static uint8_t *iso_sec(uint32_t n) { return g_iso + (uint64_t)n * VIBEOS_ISO_SECTOR; }

static void iso_w32both(uint8_t *p, uint32_t v) {
    /* Little-endian then big-endian, which is how ISO9660 stores every number
     * and the reason a naive 8-byte read produces an enormous wrong one. */
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
    p[4] = (uint8_t)(v >> 24); p[5] = (uint8_t)(v >> 16);
    p[6] = (uint8_t)(v >> 8); p[7] = (uint8_t)v;
}

/* The logical block size is a both-endian *16-bit* pair - four bytes, but two
 * copies of a 16-bit number rather than one 32-bit one. This fixture used to
 * write it with iso_w32both, and the driver used to read it with a 32-bit
 * little-endian load, so the two agreed with each other and this test passed
 * for months against a driver that refused every real ISO ever made. That is
 * the whole argument for I5 mounting an image the host's own mkisofs built:
 * a fixture this project writes can only prove the driver matches the fixture.
 */
static void iso_w16both(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}

/* One directory record. Returns its length. */
static uint32_t iso_rec(uint8_t *at, uint32_t extent, uint32_t len, int is_dir,
                        const char *name) {
    uint32_t nlen = 0, total;
    while (name[nlen]) { nlen++; }
    total = 33u + nlen;
    if (total & 1u) { total++; }   /* records are padded to an even length */
    memset(at, 0, total);
    at[0] = (uint8_t)total;
    iso_w32both(at + 2, extent);
    iso_w32both(at + 10, len);
    at[25] = is_dir ? 0x02u : 0x00u;
    at[32] = (uint8_t)nlen;
    memcpy(at + 33, name, nlen);
    return total;
}

/* Special "." / ".." records, whose names are a single byte 0 or 1. */
static uint32_t iso_rec_dot(uint8_t *at, uint32_t extent, uint8_t which) {
    memset(at, 0, 34);
    at[0] = 34u;
    iso_w32both(at + 2, extent);
    iso_w32both(at + 10, VIBEOS_ISO_SECTOR);
    at[25] = 0x02u;
    at[32] = 1u;
    at[33] = which;
    return 34u;
}

/* Root at sector 20 with "README.TXT;1", "NOEXT." and a directory "SUB";
 * SUB at 21 containing "INNER.BIN;1"; file data at 22 and 23. */
static void iso_build(void) {
    uint8_t *pvd, *root, *sub;
    uint32_t off;
    uint32_t i;

    memset(g_iso, 0, sizeof(g_iso));

    pvd = iso_sec(VIBEOS_ISO_PVD_SECTOR);
    pvd[0] = 1u;
    memcpy(pvd + 1, "CD001", 5);
    iso_w16both(pvd + 128, VIBEOS_ISO_SECTOR);
    iso_rec(pvd + 156, 20u, VIBEOS_ISO_SECTOR, 1, "\x00");
    /* iso_rec wrote a one-character name; fix it up to the root's form. */
    pvd[156 + 32] = 1u;
    pvd[156 + 33] = 0u;

    root = iso_sec(20);
    off = iso_rec_dot(root, 20u, 0u);
    off += iso_rec_dot(root + off, 20u, 1u);
    off += iso_rec(root + off, 22u, 300u, 0, "README.TXT;1");
    off += iso_rec(root + off, 23u, 2048u, 0, "NOEXT.");
    (void)iso_rec(root + off, 21u, VIBEOS_ISO_SECTOR, 1, "SUB");

    sub = iso_sec(21);
    off = iso_rec_dot(sub, 21u, 0u);
    off += iso_rec_dot(sub + off, 20u, 1u);
    (void)iso_rec(sub + off, 24u, 64u, 0, "INNER.BIN;1");

    for (i = 0; i < 300u; i++) {
        iso_sec(22)[i] = (uint8_t)(i & 0xFFu);
    }
    memset(iso_sec(23), 0x77, VIBEOS_ISO_SECTOR);
    memset(iso_sec(24), 0x5A, 64u);
}

static int iso_dev_read(void *ctx, uint64_t lba, void *buf) {
    (void)ctx;
    if (lba >= (uint64_t)ISO_SECTORS * (VIBEOS_ISO_SECTOR / VIBEOS_BLOCK_SIZE)) {
        return -1;
    }
    memcpy(buf, g_iso + lba * VIBEOS_BLOCK_SIZE, VIBEOS_BLOCK_SIZE);
    return 0;
}

#define ISO_SLOTS 8u
static uint8_t g_iso_cache_mem[ISO_SLOTS][VIBEOS_BLOCK_SIZE];
static vibeos_block_slot_t g_iso_slots[ISO_SLOTS];

static int iso_mount(vibeos_iso9660_t *fs, vibeos_blockcache_t *bc,
                     vibeos_blockdev_t *dev) {
    uint32_t i;
    iso_build();
    for (i = 0; i < ISO_SLOTS; i++) {
        g_iso_slots[i].data = g_iso_cache_mem[i];
    }
    memset(dev, 0, sizeof(*dev));
    dev->read = iso_dev_read;
    dev->write = 0;
    dev->ctx = 0;
    dev->sectors = (uint64_t)ISO_SECTORS * (VIBEOS_ISO_SECTOR / VIBEOS_BLOCK_SIZE);
    if (vibeos_blockcache_init(bc, dev, g_iso_slots, ISO_SLOTS) != 0) {
        return -1;
    }
    return vibeos_iso9660_mount(fs, bc, 0);
}

/* M-019: a root length near UINT32_MAX makes the 32-bit sector count
 * (length + 2047) / 2048 wrap to 0, so the directory reads as empty and a file
 * that is really in its first sector vanishes. It must still be found. */
/* #88: a directory listed by position gives what it gives by index, each entry
 * once, and the position is a place in the directory: a driver that has none is
 * handed the index itself, and moves by one every time. */
static int lists_by_position(vibeos_fsmount_t *mnt, const char *dir) {
    char want[VIBEOS_FS_NAME_MAX], got[VIBEOS_FS_NAME_MAX];
    uint64_t pos = 0, next = 0, size;
    uint32_t i, places = 0;
    int is_dir = 0, was_dir = 0;

    for (i = 0; vibeos_fs_list(mnt, dir, i, want, sizeof(want), &size, &was_dir) == 0; i++) {
        if (vibeos_fs_list_at(mnt, dir, pos, got, sizeof(got), &is_dir, &next, 0) != 0 ||
            strcmp(got, want) != 0 || is_dir != was_dir || next <= pos) {
            printf("FAIL:list %s entry %u by position is not %s\n", dir, i, want);
            return -1;
        }
        places += next != pos + 1u;
        pos = next;
    }
    if (vibeos_fs_list_at(mnt, dir, pos, got, sizeof(got), &is_dir, &next, 0) == 0 || places != i ||
        vibeos_fs_list_at(mnt, dir, 0x7FFFFFFFFFFFull, got, sizeof(got), &is_dir, &next, 0) == 0) {
        printf("FAIL:list %s by position does not end, or counts entries\n", dir);
        return -1;
    }
    return 0;
}

static int test_iso_dir_length_wrap(void) {
    vibeos_iso9660_t fs;
    vibeos_blockcache_t bc;
    vibeos_blockdev_t dev;
    vibeos_fsmount_t mnt;
    vibeos_fs_node_t node;

    if (iso_mount(&fs, &bc, &dev) != 0 ||
        vibeos_fs_mount(&mnt, vibeos_iso9660_ops(), &fs, "iso9660") != 0) {
        return -1;
    }
    fs.root_length = 0xFFFFFFFEu;   /* (0xFFFFFFFE + 2047) wraps -> sectors 0 */
    if (vibeos_fs_lookup(&mnt, "/readme.txt", &node) != 0) {
        return -1;   /* readme.txt is in the first root sector; it must be found */
    }
    return 0;
}

static int test_iso_lookup_and_read(void) {
    vibeos_iso9660_t fs;
    vibeos_blockcache_t bc;
    vibeos_blockdev_t dev;
    vibeos_fsmount_t mnt;
    vibeos_fs_node_t node;
    uint8_t buf[512];
    uint32_t i;

    if (iso_mount(&fs, &bc, &dev) != 0 ||
        vibeos_fs_mount(&mnt, vibeos_iso9660_ops(), &fs, "iso9660") != 0) {
        return -1;
    }

    /* Asked for in lower case and without the version suffix, which is how a
     * program would ask - and is not how the disc stores it. */
    if (vibeos_fs_lookup(&mnt, "/readme.txt", &node) != 0) {
        return -1;
    }
    if (node.is_dir || node.size != 300u) {
        return -1;
    }
    if (vibeos_fs_read_at(&mnt, &node, 0, buf, sizeof(buf)) != 300) {
        return -1;
    }
    for (i = 0; i < 300u; i++) {
        if (buf[i] != (uint8_t)(i & 0xFFu)) {
            return -1;
        }
    }
    /* A name with no extension is stored with a trailing dot. */
    if (vibeos_fs_lookup(&mnt, "NOEXT", &node) != 0 || node.size != 2048u) {
        return -1;
    }
    /* Down one level. */
    if (vibeos_fs_lookup(&mnt, "/sub", &node) != 0 || !node.is_dir) {
        return -1;
    }
    if (vibeos_fs_lookup(&mnt, "/sub/inner.bin", &node) != 0 || node.size != 64u) {
        return -1;
    }
    if (vibeos_fs_read_at(&mnt, &node, 0, buf, 64u) != 64 || buf[0] != 0x5Au) {
        return -1;
    }
    /* A component below a file is not a path. */
    if (vibeos_fs_lookup(&mnt, "/readme.txt/x", &node) == 0) {
        return -1;
    }
    if (vibeos_fs_lookup(&mnt, "/nope", &node) == 0) {
        return -1;
    }
    /* Read-only. */
    if (vibeos_fs_write_file(&mnt, "/x", "y", 1u) >= 0) {
        return -1;
    }
    return 0;
}

static int test_iso_list(void) {
    vibeos_iso9660_t fs;
    vibeos_blockcache_t bc;
    vibeos_blockdev_t dev;
    vibeos_fsmount_t mnt;
    char name[VIBEOS_FS_NAME_MAX];
    uint64_t size = 0;
    int is_dir = 0;

    if (iso_mount(&fs, &bc, &dev) != 0 ||
        vibeos_fs_mount(&mnt, vibeos_iso9660_ops(), &fs, "iso9660") != 0) {
        return -1;
    }
    /* "." and ".." are skipped, and the version suffix is not reported - a
     * name a caller cannot hand back to open() is not a useful answer. */
    if (vibeos_fs_list(&mnt, "/", 0, name, sizeof(name), &size, &is_dir) != 0 ||
        strcmp(name, "README.TXT") != 0 || is_dir || size != 300u) {
        return -1;
    }
    if (vibeos_fs_list(&mnt, "/", 1, name, sizeof(name), &size, &is_dir) != 0 ||
        strcmp(name, "NOEXT") != 0) {
        return -1;
    }
    if (vibeos_fs_list(&mnt, "/", 2, name, sizeof(name), &size, &is_dir) != 0 ||
        strcmp(name, "SUB") != 0 || !is_dir) {
        return -1;
    }
    if (vibeos_fs_list(&mnt, "/", 3, name, sizeof(name), &size, &is_dir) == 0) {
        return -1;
    }
    if (vibeos_fs_list(&mnt, "/sub", 0, name, sizeof(name), &size, &is_dir) != 0 ||
        strcmp(name, "INNER.BIN") != 0) {
        return -1;
    }
    return lists_by_position(&mnt, "/") != 0 || lists_by_position(&mnt, "/sub") != 0 ? -1 : 0;
}

/* M-253: a file of several extents is all of them when they follow one another
 * and nothing when they do not; a name is inside its record and has no slash. */
static int test_iso_extents_and_names(void) {
    vibeos_iso9660_t fs;
    vibeos_blockcache_t bc;
    vibeos_blockdev_t dev;
    vibeos_fsmount_t mnt;
    vibeos_fs_node_t node;
    char name[VIBEOS_FS_NAME_MAX];
    uint64_t size = 0;
    uint8_t buf[600], *sub, *r;
    uint32_t off;
    int is_dir = 0;

    if (iso_mount(&fs, &bc, &dev) != 0 ||
        vibeos_fs_mount(&mnt, vibeos_iso9660_ops(), &fs, "iso9660") != 0) {
        return -1;
    }
    sub = iso_sec(21);
    memset(sub, 0, VIBEOS_ISO_SECTOR);
    off = iso_rec_dot(sub, 21u, 0u);
    off += iso_rec_dot(sub + off, 20u, 1u);
    off += iso_rec(sub + off, 24u, 64u, 0, "A/B;1");
    r = sub + off;
    off += iso_rec(r, 26u, 2048u, 0, "BIG.BIN;1");
    r[25] = 0x80u;
    r = sub + off;
    off += iso_rec(r, 27u, 2048u, 0, "BIG.BIN;1");
    r[25] = 0x80u;
    off += iso_rec(sub + off, 28u, 100u, 0, "BIG.BIN;1");
    r = sub + off;
    off += iso_rec(r, 26u, 2048u, 0, "APART;1");
    r[25] = 0x80u;
    off += iso_rec(sub + off, 30u, 100u, 0, "APART;1");
    r = sub + off;
    (void)iso_rec(r, 24u, 64u, 0, "LAST;12");
    r[32] = 60u;   /* past the record's own end, into bytes that would do for a name */
    memset(r + r[0], 'X', 60u);
    memset(iso_sec(27), 0x27, VIBEOS_ISO_SECTOR);
    memset(iso_sec(28), 0x28, VIBEOS_ISO_SECTOR);
    vibeos_blockcache_invalidate(&bc);

    if (vibeos_fs_lookup(&mnt, "/sub/big.bin", &node) != 0 || node.size != 4196u ||
        vibeos_fs_read_at(&mnt, &node, 4000u, buf, sizeof(buf)) != 196 || buf[0] != 0x27u || buf[96] != 0x28u) {
        printf("FAIL:iso a file of three extents reads whole\n");
        return -1;
    }
    if (vibeos_fs_lookup(&mnt, "/sub/apart", &node) == 0) {
        printf("FAIL:iso extents that are apart are refused, not read as one\n");
        return -1;
    }
    if (vibeos_fs_list(&mnt, "/sub", 0, name, sizeof(name), &size, &is_dir) != 0 ||
        strcmp(name, "BIG.BIN") != 0 || size != 4196u ||
        vibeos_fs_list(&mnt, "/sub", 1, name, sizeof(name), &size, &is_dir) != 0 || strcmp(name, "APART") != 0 ||
        vibeos_fs_list(&mnt, "/sub", 2, name, sizeof(name), &size, &is_dir) == 0) {
        printf("FAIL:iso one entry a file, none with a slash or a name past its record\n");
        return -1;
    }
    return lists_by_position(&mnt, "/sub");
}

static int test_iso_refusals(void) {
    vibeos_iso9660_t fs;
    vibeos_blockcache_t bc;
    vibeos_blockdev_t dev;

    /* No CD001: not an ISO9660 volume. */
    if (iso_mount(&fs, &bc, &dev) != 0) {
        return -1;
    }
    iso_sec(VIBEOS_ISO_PVD_SECTOR)[2] = 'X';
    vibeos_blockcache_invalidate(&bc);
    if (vibeos_iso9660_mount(&fs, &bc, 0) == 0) {
        return -1;
    }

    /* Wrong descriptor type in the right place. */
    iso_build();
    iso_sec(VIBEOS_ISO_PVD_SECTOR)[0] = 2u;
    vibeos_blockcache_invalidate(&bc);
    if (vibeos_iso9660_mount(&fs, &bc, 0) == 0) {
        return -1;
    }

    /* A logical block size this driver does not handle. */
    iso_build();
    iso_w16both(iso_sec(VIBEOS_ISO_PVD_SECTOR) + 128, 512u);
    vibeos_blockcache_invalidate(&bc);
    if (vibeos_iso9660_mount(&fs, &bc, 0) == 0) {
        return -1;
    }
    return 0;
}

/* ---- exFAT ---------------------------------------------------------------
 *
 * The two cases worth building an image for: a file described by a set of
 * entries rather than one, and a file that is contiguous so the allocation
 * table says nothing about it. A driver that follows the chain anyway reads
 * whatever the table happens to contain - and on a real volume most files are
 * contiguous, so that mistake affects almost everything.
 */
#define XF_SECTORS 128u
static uint8_t g_xf[XF_SECTORS * VIBEOS_BLOCK_SIZE];

static uint8_t *xf_sec(uint32_t n) { return g_xf + (uint64_t)n * VIBEOS_BLOCK_SIZE; }

static void xf_w32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}
static void xf_w64(uint8_t *p, uint64_t v) {
    xf_w32(p, (uint32_t)v);
    xf_w32(p + 4, (uint32_t)(v >> 32));
}

/* Geometry: 512-byte sectors, one sector per cluster, FAT at sector 8,
 * cluster heap at sector 16 (so cluster 2 is sector 16). */
#define XF_FAT_SEC 8u
#define XF_HEAP_SEC 16u
static uint8_t *xf_cluster(uint32_t c) { return xf_sec(XF_HEAP_SEC + (c - 2u)); }

static void xf_fat_set(uint32_t cluster, uint32_t next) {
    xf_w32(xf_sec(XF_FAT_SEC + (cluster * 4u) / VIBEOS_BLOCK_SIZE)
           + ((cluster * 4u) % VIBEOS_BLOCK_SIZE), next);
}

/* Write one file entry set at `at`: a file entry, a stream entry, one name
 * entry. Returns the bytes used. */
/* A set's EntrySetChecksum, written where the file entry keeps it. */
static void xf_set_sum(uint8_t *at, uint32_t n) {
    uint16_t sum = 0;
    uint32_t i;

    for (i = 0; i < n * 32u; i++) {
        if (i != 2u && i != 3u) {
            sum = (uint16_t)(((sum & 1u) ? 0x8000u : 0u) + (sum >> 1) + at[i]);
        }
    }
    at[2] = (uint8_t)sum;
    at[3] = (uint8_t)(sum >> 8);
}

static uint32_t xf_entry(uint8_t *at, const char *name, uint32_t first_cluster,
                         uint64_t size, int is_dir, int contiguous) {
    uint32_t nlen = 0, i;
    while (name[nlen]) { nlen++; }

    memset(at, 0, 96);
    at[0] = 0x85u;                       /* file entry           */
    at[1] = 2u;                          /* two secondary entries */
    at[4] = (uint8_t)(is_dir ? 0x10u : 0x20u);

    at[32] = 0xC0u;                      /* stream entry */
    at[33] = (uint8_t)(contiguous ? 0x02u : 0x00u);
    at[35] = (uint8_t)nlen;
    xf_w32(at + 32 + 20, first_cluster);
    xf_w64(at + 32 + 8, size);           /* ValidDataLength: all of it */
    xf_w64(at + 32 + 24, size);

    at[64] = 0xC1u;                      /* name entry */
    for (i = 0; i < nlen && i < 15u; i++) {
        at[64 + 2 + i * 2] = (uint8_t)name[i];
    }
    xf_set_sum(at, 3u);
    return 96u;
}

/* Root directory in cluster 2. Contains:
 *   CONTIG.BIN  - 3 clusters starting at 5, marked contiguous, FAT left wrong
 *                 on purpose so a driver that follows it reads the wrong data
 *   CHAINED.BIN - 2 clusters, 8 then 20, joined through the table
 *   SUB         - a directory in cluster 30 containing DEEP.TXT
 */
static void xf_build(void) {
    uint8_t *boot, *root, *sub;
    uint32_t off;
    uint32_t i;

    memset(g_xf, 0, sizeof(g_xf));

    boot = xf_sec(0);
    memcpy(boot + 3, "EXFAT   ", 8);
    xf_w32(boot + 80, XF_FAT_SEC);       /* FatOffset          */
    xf_w32(boot + 84, 8u);               /* FatLength          */
    xf_w32(boot + 88, XF_HEAP_SEC);      /* ClusterHeapOffset  */
    xf_w32(boot + 92, 100u);             /* ClusterCount       */
    xf_w32(boot + 96, 2u);               /* root cluster       */
    boot[108] = 9u;                      /* 512-byte sectors   */
    boot[109] = 0u;                      /* one sector/cluster */

    root = xf_cluster(2);
    off = xf_entry(root, "CONTIG.BIN", 5u, 3u * VIBEOS_BLOCK_SIZE, 0, 1);
    off += xf_entry(root + off, "CHAINED.BIN", 8u, 2u * VIBEOS_BLOCK_SIZE, 0, 0);
    (void)xf_entry(root + off, "SUB", 30u, VIBEOS_BLOCK_SIZE, 1, 1);   /* one cluster long */

    sub = xf_cluster(30);
    (void)xf_entry(sub, "DEEP.TXT", 40u, 10u, 0, 0);   /* chained: two files walk the table (#106) */

    /* A malformed set at the end of the root: a file entry whose secondary is
     * not a stream entry. A driver that does not insist on the stream decodes
     * garbage as a file, so the check is what stops a corrupt directory from
     * inventing entries. */
    {
        uint8_t *bad = root + off + 96u;
        memset(bad, 0, 96);
        bad[0] = 0x85u;
        bad[1] = 2u;
        bad[32] = 0xC1u;   /* a name entry where the stream must be */
        bad[64] = 0xC1u;
    }

    /* The contiguous file's clusters, 5..7, each marked with its own byte. */
    for (i = 0; i < 3u; i++) {
        memset(xf_cluster(5u + i), (int)(0xB0u + i), VIBEOS_BLOCK_SIZE);
    }
    /* Deliberately wrong table entries for it: a driver that follows the chain
     * instead of honouring the contiguous flag lands on cluster 60. */
    xf_fat_set(5u, 60u);
    xf_fat_set(6u, 60u);
    memset(xf_cluster(60), 0xDD, VIBEOS_BLOCK_SIZE);

    /* The chained file: cluster 8 then 20. */
    memset(xf_cluster(8), 0xC8, VIBEOS_BLOCK_SIZE);
    memset(xf_cluster(20), 0xCA, VIBEOS_BLOCK_SIZE);
    xf_fat_set(8u, 20u);
    xf_fat_set(20u, 0xFFFFFFFFu);

    memset(xf_cluster(40), 0x77, 10u);
}

static uint32_t g_xf_reads;   /* sectors read from the device: M-098's measure */

static int xf_dev_read(void *ctx, uint64_t lba, void *buf) {
    (void)ctx;
    g_xf_reads++;
    if (lba >= XF_SECTORS) {
        return -1;
    }
    memcpy(buf, g_xf + lba * VIBEOS_BLOCK_SIZE, VIBEOS_BLOCK_SIZE);
    return 0;
}

#define XF_SLOTS 8u
static uint8_t g_xf_cache_mem[XF_SLOTS][VIBEOS_BLOCK_SIZE];
static vibeos_block_slot_t g_xf_slots[XF_SLOTS];

static int xf_mount(vibeos_exfat_t *fs, vibeos_blockcache_t *bc,
                    vibeos_blockdev_t *dev) {
    uint32_t i;
    xf_build();
    for (i = 0; i < XF_SLOTS; i++) {
        g_xf_slots[i].data = g_xf_cache_mem[i];
    }
    memset(dev, 0, sizeof(*dev));
    dev->read = xf_dev_read;
    dev->write = 0;
    dev->ctx = 0;
    dev->sectors = XF_SECTORS;
    if (vibeos_blockcache_init(bc, dev, g_xf_slots, XF_SLOTS) != 0) {
        return -1;
    }
    return vibeos_exfat_mount(fs, bc, 0);
}

/* M-009 and the read-path half of the H-011 audit, on exFAT.
 *
 * A contiguous file's cluster was `first + index` in 32 bits, with the first
 * cluster taken from the stream entry unchecked: 0xFFFFFFFE plus 4 is 2, a
 * cluster this volume really has, so the bytes of cluster 2 came back as the
 * file's. And read_at truncated the cluster index to 32 bits, so a file whose
 * declared size is past 2^32 clusters read cluster 0 of itself again at an
 * offset of 2^32 clusters - even with a valid first cluster.
 *
 * Each case is a read that must return nothing - an error or zero bytes - and
 * must never return a cluster's contents. */
/* H-029: a file's sectors must stay inside the partition, not just the device.
 * The image is 128 sectors but the partition is set to 18; the root (sector 16)
 * is inside it, CONTIG.BIN's data (cluster 5 -> sector 19) is past it. A read of
 * that file must return nothing, not the sectors of whatever lies beyond. */
static int test_exfat_partition_bound(void) {
    vibeos_exfat_t fs;
    vibeos_blockcache_t bc;
    vibeos_blockdev_t dev;
    vibeos_fsmount_t mnt;
    vibeos_fs_node_t node;
    uint8_t buf[VIBEOS_BLOCK_SIZE];

    if (xf_mount(&fs, &bc, &dev) != 0 ||
        vibeos_fs_mount(&mnt, vibeos_exfat_ops(), &fs, "exfat") != 0) {
        return -1;
    }
    fs.part_sectors = XF_HEAP_SEC + 2u;   /* 18: root readable, cluster 5 not */
    if (vibeos_fs_lookup(&mnt, "contig.bin", &node) != 0) {
        return -1;   /* the file is inside the volume; lookup must still work */
    }
    if (vibeos_fs_read_at(&mnt, &node, 0, buf, sizeof(buf)) > 0) {
        return -1;   /* read a sector past the partition */
    }
    return 0;
}

static int test_exfat_cluster_arithmetic_bounds(void) {
    vibeos_exfat_t fs;
    vibeos_blockcache_t bc;
    vibeos_blockdev_t dev;
    vibeos_fsmount_t mnt;
    vibeos_fs_node_t node;
    uint8_t buf[VIBEOS_BLOCK_SIZE];
    long got;

    if (xf_mount(&fs, &bc, &dev) != 0 ||
        vibeos_fs_mount(&mnt, vibeos_exfat_ops(), &fs, "exfat") != 0 ||
        vibeos_fs_lookup(&mnt, "contig.bin", &node) != 0) {
        return -1;
    }

    /* A contiguous file whose first cluster wraps onto cluster 2 at index 4. */
    {
        vibeos_fs_node_t forged = node;
        forged.id = (uint64_t)0xFFFFFFFEu | (1ull << 32);
        forged.size = 5u * VIBEOS_BLOCK_SIZE;
        got = vibeos_fs_read_at(&mnt, &forged, 4u * VIBEOS_BLOCK_SIZE, buf, sizeof(buf));
        if (got > 0) {
            return -1;
        }
    }
    /* A valid first cluster, and an index past 2^32 clusters that truncates
     * back to the file's own start. */
    {
        vibeos_fs_node_t forged = node;
        forged.size = ~0ull - 0xFFFull;
        got = vibeos_fs_read_at(&mnt, &forged, (1ull << 32) * VIBEOS_BLOCK_SIZE,
                                buf, sizeof(buf));
        if (got > 0) {
            return -1;
        }
    }
    /* offset + len wrapping past a size declared near 2^64: the length is not
     * trimmed, and the read runs past the declared end. */
    {
        vibeos_fs_node_t forged = node;
        forged.size = ~0ull;
        got = vibeos_fs_read_at(&mnt, &forged, ~0ull - 4u, buf, sizeof(buf));
        if (got > 4) {
            return -1;
        }
    }
    return 0;
}

/* M-098: a directory whose chain loops back on itself, with no end-of-directory
 * entry in it, was scanned for ever - the scan stopped only at an end marker or
 * at a chain that ended. The root here holds one chained directory, LOOP, whose
 * clusters 50 and 51 point at each other and hold nothing but deleted entries.
 * Looking a name up in it, and listing it, must end - with an error, and with
 * the bad metadata counted - instead of going round. A two-cluster loop and a
 * longer one that comes back to its second cluster, so that a check that only
 * compares a cluster with the first is not enough. */
static int xf_cycle_case(const uint32_t *chain, uint32_t n, uint32_t back_to) {
    vibeos_exfat_t fs;
    vibeos_blockcache_t bc;
    vibeos_blockdev_t dev;
    vibeos_fsmount_t mnt;
    vibeos_fs_node_t node;
    uint64_t before;
    uint32_t i, off;
    char name[32];

    if (xf_mount(&fs, &bc, &dev) != 0 ||
        vibeos_fs_mount(&mnt, vibeos_exfat_ops(), &fs, "exfat") != 0) {
        return -1;
    }
    memset(xf_cluster(2), 0, VIBEOS_BLOCK_SIZE);
    /* A length far past the chain (M-245 bounds a scan by it): the loop, not
     * the length, must be what ends this walk. */
    (void)xf_entry(xf_cluster(2), "LOOP", chain[0], (uint64_t)1 << 40, 1, 0);
    for (i = 0; i < n; i++) {
        uint8_t *c = xf_cluster(chain[i]);

        for (off = 0; off < VIBEOS_BLOCK_SIZE; off += 32u) {
            c[off] = 0x05u;   /* a deleted entry: neither a file nor the end */
        }
        xf_fat_set(chain[i], i + 1u < n ? chain[i + 1u] : back_to);
    }
    before = vibeos_mbz_count(VIBEOS_MBZ_EXFAT_BAD_METADATA);
    g_xf_reads = 0;
    /* EIO, the volume's fault - not ENOENT, which says the name is not there
     * and so trusts the directory it has just found to be broken. */
    if (vibeos_fs_lookup(&mnt, "/loop/anything", &node) != -VIBEOS_EIO) {
        return -1;
    }
    if (vibeos_fs_list(&mnt, "/loop", 0, name, sizeof(name), 0, 0) != -VIBEOS_EIO) {
        return -1;
    }
    if (vibeos_mbz_count(VIBEOS_MBZ_EXFAT_BAD_METADATA) == before) {
        return -1;   /* ended, but without saying the volume is bad */
    }
    /* And ended because the loop was seen, not because the walk ran out of
     * volume: a hundred clusters here, and the cycle check closes a loop of
     * two or four in a few links. The volume bound alone would read about a
     * hundred clusters for each call - and a real volume has millions. */
    if (g_xf_reads > 64u) {
        return -1;
    }
    return 0;
}

static int test_exfat_cyclic_directory(void) {
    static const uint32_t two[] = {50u, 51u};
    /* Twelve, more than the block cache's eight slots: each turn of the loop
     * then reads the device again, which is what lets the read count tell a
     * loop that was seen from a walk that merely ran out of volume. */
    static const uint32_t twelve[] = {50u, 51u, 52u, 53u, 54u, 55u, 56u, 57u, 58u, 59u, 60u, 61u};

    if (xf_cycle_case(two, 2u, 50u) != 0) {
        return -1;
    }
    return xf_cycle_case(twelve, 12u, 51u);
}

/* M-244: a file's chain that loops, read at a high offset. The walk to the
 * cluster holding that offset was bounded only by the volume's cluster count -
 * on a real volume four billion reads in one pread. Twelve clusters looping
 * back to the second, more than the cache holds, and a read about ninety
 * clusters in: it must fail, say the volume is bad, and stop near the loop. */
static int test_exfat_cyclic_file(void) {
    vibeos_exfat_t fs;
    vibeos_blockcache_t bc;
    vibeos_blockdev_t dev;
    vibeos_fsmount_t mnt;
    vibeos_fs_node_t node;
    uint8_t buf[16];
    uint64_t before;
    uint32_t i;

    if (xf_mount(&fs, &bc, &dev) != 0 ||
        vibeos_fs_mount(&mnt, vibeos_exfat_ops(), &fs, "exfat") != 0) {
        return -1;
    }
    memset(xf_cluster(2), 0, VIBEOS_BLOCK_SIZE);
    (void)xf_entry(xf_cluster(2), "LOOP.BIN", 50u, 96ull * VIBEOS_BLOCK_SIZE, 0, 0);
    for (i = 0; i < 12u; i++) {
        xf_fat_set(50u + i, i + 1u < 12u ? 51u + i : 51u);
    }
    if (vibeos_fs_lookup(&mnt, "/loop.bin", &node) != 0) {
        return -2;
    }
    before = vibeos_mbz_count(VIBEOS_MBZ_EXFAT_BAD_METADATA);
    g_xf_reads = 0;
    if (vibeos_fs_read_at(&mnt, &node, 90ull * VIBEOS_BLOCK_SIZE, buf, sizeof(buf)) > 0) {
        return -3;
    }
    if (vibeos_mbz_count(VIBEOS_MBZ_EXFAT_BAD_METADATA) == before) {
        return -4;
    }
    if (g_xf_reads > 40u) {
        return -5;   /* went round the loop instead of seeing it */
    }
    return 0;
}

/* M-245: a file whose ValidDataLength is short of its DataLength ends at the
 * valid length - the rest is clusters nobody wrote, holding what was there. */
static int test_exfat_valid_length(void) {
    vibeos_exfat_t fs;
    vibeos_blockcache_t bc;
    vibeos_blockdev_t dev;
    vibeos_fsmount_t mnt;
    vibeos_fs_node_t node;
    uint8_t buf[VIBEOS_BLOCK_SIZE * 2u];

    if (xf_mount(&fs, &bc, &dev) != 0 ||
        vibeos_fs_mount(&mnt, vibeos_exfat_ops(), &fs, "exfat") != 0) {
        return -1;
    }
    memset(xf_cluster(2), 0, VIBEOS_BLOCK_SIZE);
    (void)xf_entry(xf_cluster(2), "PRE.BIN", 60u, 2u * VIBEOS_BLOCK_SIZE, 0, 1);
    xf_w64(xf_cluster(2) + 32 + 8, 100u);           /* only 100 bytes written */
    xf_set_sum(xf_cluster(2), 3u);
    memset(xf_cluster(60), 0x41, VIBEOS_BLOCK_SIZE);
    memset(xf_cluster(61), 0x53, VIBEOS_BLOCK_SIZE); /* somebody else's, stale */
    if (vibeos_fs_lookup(&mnt, "/pre.bin", &node) != 0) {
        return -2;
    }
    if (node.size != 100u) {
        return -3;
    }
    if (vibeos_fs_read_at(&mnt, &node, 0, buf, sizeof(buf)) != 100 || buf[99] != 0x41u) {
        return -4;
    }
    return 0;
}

/* M-246: 16 KiB clusters. A directory longer than the piece it is read in,
 * with a set across two pieces, and a file read from inside one sector to
 * inside another over the border of its clusters. */
static int test_exfat_large_clusters(void) {
    vibeos_exfat_t fs;
    vibeos_blockcache_t bc;
    vibeos_blockdev_t dev;
    vibeos_fsmount_t mnt;
    vibeos_fs_node_t node;
    static uint8_t buf[20000];
    uint8_t *root, *data;
    uint32_t i;

    if (xf_mount(&fs, &bc, &dev) != 0) {
        return -1;
    }
    xf_sec(0)[109] = 5u;                     /* 32 sectors */
    xf_w32(xf_sec(0) + 92, 3u);              /* clusters 2, 3, 4 */
    root = xf_sec(XF_HEAP_SEC);
    memset(root, 0, 3u * 16384u);
    for (i = 0; i < 4096u / 32u + 60u; i++) {
        root[i * 32u] = 0x05u;               /* deleted */
    }
    (void)xf_entry(root + 4096u - 32u, "ACROSS.BIN", 3u, 32768u, 0, 1);
    (void)xf_entry(root + 9000u / 32u * 32u, "LATER.BIN", 3u, 10u, 0, 1);
    for (i = 4096u / 32u + 60u; i < 9000u / 32u; i++) {
        root[i * 32u] = 0x05u;
    }
    data = root + 16384u;
    for (i = 0; i < 32768u; i++) {
        data[i] = (uint8_t)(i * 7u + (i >> 8));
    }
    vibeos_blockcache_invalidate(&bc);
    if (vibeos_exfat_mount(&fs, &bc, 0) != 0 || fs.cluster_bytes != 16384u ||
        vibeos_fs_mount(&mnt, vibeos_exfat_ops(), &fs, "exfat") != 0) {
        return -2;
    }
    if (vibeos_fs_lookup(&mnt, "/later.bin", &node) != 0 || node.size != 10u ||
        vibeos_fs_lookup(&mnt, "/across.bin", &node) != 0 || node.size != 32768u) {
        return -3;
    }
    if (vibeos_fs_read_at(&mnt, &node, 5003u, buf, sizeof(buf)) != (long)sizeof(buf)) {
        return -4;
    }
    for (i = 0; i < sizeof(buf); i++) {
        uint32_t at = 5003u + i;

        if (buf[i] != (uint8_t)(at * 7u + (at >> 8))) {
            return -5;
        }
    }
    /* Past the specification's 32 MiB. */
    xf_sec(0)[109] = 17u;
    vibeos_blockcache_invalidate(&bc);
    return vibeos_exfat_mount(&fs, &bc, 0) == 0 ? -6 : 0;
}

/* M-245: names are UTF-16 on the volume and UTF-8 here. "CAFE" with its E
 * acute and "CAFE" with its E grave were both "CAF?", one name; a character
 * past the basic plane is a surrogate pair, one character, four bytes. */
static int test_exfat_unicode_names(void) {
    vibeos_exfat_t fs;
    vibeos_blockcache_t bc;
    vibeos_blockdev_t dev;
    vibeos_fsmount_t mnt;
    vibeos_fs_node_t node;
    uint8_t *root;

    if (xf_mount(&fs, &bc, &dev) != 0 ||
        vibeos_fs_mount(&mnt, vibeos_exfat_ops(), &fs, "exfat") != 0) {
        return -1;
    }
    root = xf_cluster(2);
    memset(root, 0, VIBEOS_BLOCK_SIZE);
    (void)xf_entry(root, "CAFX", 60u, 1u, 0, 1);
    root[64 + 2 + 3 * 2] = 0xE9u;          /* U+00E9 */
    xf_set_sum(root, 3u);
    (void)xf_entry(root + 96, "CAFX", 61u, 2u, 0, 1);
    root[96 + 64 + 2 + 3 * 2] = 0xE8u;     /* U+00E8 */
    xf_set_sum(root + 96, 3u);
    (void)xf_entry(root + 192, "XYZ", 62u, 3u, 0, 1);
    root[192 + 32 + 3] = 3u;               /* a, then the pair for U+1F600 */
    root[192 + 64 + 2] = 'a';
    root[192 + 64 + 4] = 0x3Du; root[192 + 64 + 5] = 0xD8u;
    root[192 + 64 + 6] = 0x00u; root[192 + 64 + 7] = 0xDEu;
    xf_set_sum(root + 192, 3u);
    if (vibeos_fs_lookup(&mnt, "/CAF\xC3\xA9", &node) != 0 || node.size != 1u) {
        return -2;
    }
    if (vibeos_fs_lookup(&mnt, "/CAF\xC3\xA8", &node) != 0 || node.size != 2u) {
        return -3;
    }
    if (vibeos_fs_lookup(&mnt, "/a\xF0\x9F\x98\x80", &node) != 0 || node.size != 3u) {
        return -4;
    }
    return 0;
}

/* M-245: a set whose checksum does not hold names nothing - one byte of its
 * size changed after it was summed, as a torn write would leave it. */
static int test_exfat_set_checksum(void) {
    vibeos_exfat_t fs;
    vibeos_blockcache_t bc;
    vibeos_blockdev_t dev;
    vibeos_fsmount_t mnt;
    vibeos_fs_node_t node;
    uint64_t before;

    if (xf_mount(&fs, &bc, &dev) != 0 ||
        vibeos_fs_mount(&mnt, vibeos_exfat_ops(), &fs, "exfat") != 0) {
        return -1;
    }
    memset(xf_cluster(2), 0, VIBEOS_BLOCK_SIZE);
    (void)xf_entry(xf_cluster(2), "GOOD.BIN", 60u, 10u, 0, 1);
    (void)xf_entry(xf_cluster(2) + 96, "TORN.BIN", 61u, 10u, 0, 1);
    xf_cluster(2)[96 + 32 + 24 + 4] = 0x7Fu;   /* TORN's size, after the sum */
    before = vibeos_mbz_count(VIBEOS_MBZ_EXFAT_BAD_METADATA);
    if (vibeos_fs_lookup(&mnt, "/good.bin", &node) != 0) {
        return -2;   /* summed: found */
    }
    if (vibeos_fs_lookup(&mnt, "/torn.bin", &node) == 0) {
        return -3;
    }
    if (vibeos_mbz_count(VIBEOS_MBZ_EXFAT_BAD_METADATA) == before) {
        return -4;
    }
    return 0;
}

/* M-245: a NoFatChain directory ends at its DataLength. SUB is one cluster,
 * filled to its end with deleted entries so nothing in it says "stop"; the
 * cluster after it holds a set that is not SUB's. */
static int test_exfat_dir_length(void) {
    vibeos_exfat_t fs;
    vibeos_blockcache_t bc;
    vibeos_blockdev_t dev;
    vibeos_fsmount_t mnt;
    vibeos_fs_node_t node;
    uint8_t *sub;
    uint32_t off;

    if (xf_mount(&fs, &bc, &dev) != 0 ||
        vibeos_fs_mount(&mnt, vibeos_exfat_ops(), &fs, "exfat") != 0) {
        return -1;
    }
    sub = xf_cluster(30);
    for (off = 96u; off + 32u <= VIBEOS_BLOCK_SIZE; off += 32u) {
        memset(sub + off, 0, 32);
        sub[off] = 0x05u;   /* a deleted file entry: skipped, not the end */
    }
    (void)xf_entry(xf_cluster(31), "GHOST.TXT", 40u, 10u, 0, 0);
    if (vibeos_fs_lookup(&mnt, "/sub/deep.txt", &node) != 0) {
        return -2;
    }
    if (vibeos_fs_lookup(&mnt, "/sub/ghost.txt", &node) == 0) {
        return -3;   /* a name from past the directory's end */
    }
    return 0;
}

static int test_exfat_lookup_and_read(void) {
    vibeos_exfat_t fs;
    vibeos_blockcache_t bc;
    vibeos_blockdev_t dev;
    vibeos_fsmount_t mnt;
    vibeos_fs_node_t node;
    uint8_t buf[VIBEOS_BLOCK_SIZE * 3u];

    if (xf_mount(&fs, &bc, &dev) != 0 ||
        vibeos_fs_mount(&mnt, vibeos_exfat_ops(), &fs, "exfat") != 0) {
        return -1;
    }
    if (fs.cluster_bytes != VIBEOS_BLOCK_SIZE || fs.root_cluster != 2u) {
        return -1;
    }

    /* The contiguous file. The allocation table points somewhere else on
     * purpose, so reading the right bytes proves the flag was honoured. */
    if (vibeos_fs_lookup(&mnt, "contig.bin", &node) != 0) {
        return -1;
    }
    if (node.is_dir || node.size != 3u * VIBEOS_BLOCK_SIZE) {
        return -1;
    }
    if (vibeos_fs_read_at(&mnt, &node, 0, buf, sizeof(buf)) != (long)sizeof(buf)) {
        return -1;
    }
    if (buf[0] != 0xB0u || buf[VIBEOS_BLOCK_SIZE] != 0xB1u ||
        buf[VIBEOS_BLOCK_SIZE * 2u] != 0xB2u) {
        return -1;
    }

    /* The chained file, which does need the table. */
    if (vibeos_fs_lookup(&mnt, "CHAINED.BIN", &node) != 0) {
        return -1;
    }
    if (vibeos_fs_read_at(&mnt, &node, 0, buf, VIBEOS_BLOCK_SIZE * 2u) !=
        (long)(VIBEOS_BLOCK_SIZE * 2u)) {
        return -1;
    }
    if (buf[0] != 0xC8u || buf[VIBEOS_BLOCK_SIZE] != 0xCAu) {
        return -1;
    }
    /* A piece at a time, forwards and back (#106): the walk goes on from where
     * the last one stopped, and never from past the index asked for. */
    if (vibeos_fs_read_at(&mnt, &node, VIBEOS_BLOCK_SIZE, buf, 1u) != 1 || buf[0] != 0xCAu ||
        fs.cur_index != 1u || fs.cur_cluster == 0u ||
        vibeos_fs_read_at(&mnt, &node, 0, buf, 1u) != 1 || buf[0] != 0xC8u ||
        vibeos_fs_read_at(&mnt, &node, VIBEOS_BLOCK_SIZE, buf, 1u) != 1 || buf[0] != 0xCAu) {
        return -2;
    }

    /* A directory, and a file inside it. */
    if (vibeos_fs_lookup(&mnt, "/sub", &node) != 0 || !node.is_dir) {
        return -1;
    }
    if (vibeos_fs_lookup(&mnt, "/sub/deep.txt", &node) != 0 || node.size != 10u) {
        return -1;
    }
    if (vibeos_fs_read_at(&mnt, &node, 0, buf, 10u) != 10 || buf[0] != 0x77u) {
        return -1;
    }
    /* Another file's first piece, after the cursor was left on CHAINED.BIN's
     * (#106): the cursor is that chain's, not this one's. */
    {
        vibeos_fs_node_t ch;

        if (vibeos_fs_lookup(&mnt, "CHAINED.BIN", &ch) != 0 ||
            vibeos_fs_read_at(&mnt, &ch, 0, buf, 1u) != 1 || buf[0] != 0xC8u ||
            vibeos_fs_read_at(&mnt, &node, 0, buf, 1u) != 1 || buf[0] != 0x77u) {
            return -3;
        }
    }
    /* Asking for more than the file holds returns the file, not the buffer.
     * An unclamped read walks into the next cluster and hands back bytes that
     * belong to something else. */
    if (vibeos_fs_read_at(&mnt, &node, 0, buf, 400u) != 10) {
        return -1;
    }
    if (vibeos_fs_lookup(&mnt, "/nothing", &node) == 0) {
        return -1;
    }
    if (vibeos_fs_write_file(&mnt, "/x", "y", 1u) >= 0) {
        return -1;
    }
    return 0;
}

static int test_exfat_list(void) {
    vibeos_exfat_t fs;
    vibeos_blockcache_t bc;
    vibeos_blockdev_t dev;
    vibeos_fsmount_t mnt;
    char name[VIBEOS_FS_NAME_MAX];
    uint64_t size = 0;
    int is_dir = 0;

    if (xf_mount(&fs, &bc, &dev) != 0 ||
        vibeos_fs_mount(&mnt, vibeos_exfat_ops(), &fs, "exfat") != 0) {
        return -1;
    }
    if (vibeos_fs_list(&mnt, "/", 0, name, sizeof(name), &size, &is_dir) != 0 ||
        strcmp(name, "CONTIG.BIN") != 0 || is_dir ||
        size != 3u * VIBEOS_BLOCK_SIZE) {
        return -1;
    }
    if (vibeos_fs_list(&mnt, "/", 1, name, sizeof(name), &size, &is_dir) != 0 ||
        strcmp(name, "CHAINED.BIN") != 0) {
        return -1;
    }
    if (vibeos_fs_list(&mnt, "/", 2, name, sizeof(name), &size, &is_dir) != 0 ||
        strcmp(name, "SUB") != 0 || !is_dir) {
        return -1;
    }
    /* The malformed set at the end contributes nothing: there is no fourth
     * entry, and a driver that accepted it would report a fourth with a name
     * made of whatever those bytes happened to be. */
    if (vibeos_fs_list(&mnt, "/", 3, name, sizeof(name), &size, &is_dir) == 0) {
        return -1;
    }
    if (vibeos_fs_list(&mnt, "/sub", 0, name, sizeof(name), &size, &is_dir) != 0 ||
        strcmp(name, "DEEP.TXT") != 0) {
        return -1;
    }
    return 0;
}

/* #159: a set that starts at the end of one cluster and ends in the next is
 * legal exFAT. The scan read it as the end of the directory, so that file and
 * every one after it disappeared from lookup and listing. The root goes on in
 * cluster 50; SPLIT.TXT has two entries in cluster 2 and its name in 50, and
 * AFTER.TXT follows it there. */
static int test_exfat_split_set(void) {
    vibeos_exfat_t fs;
    vibeos_blockcache_t bc;
    vibeos_blockdev_t dev;
    vibeos_fsmount_t mnt;
    vibeos_fs_node_t node;
    char name[VIBEOS_FS_NAME_MAX];
    uint64_t size = 0;
    int is_dir = 0;
    uint8_t set[96];
    uint8_t *root, *more;

    if (xf_mount(&fs, &bc, &dev) != 0 ||
        vibeos_fs_mount(&mnt, vibeos_exfat_ops(), &fs, "exfat") != 0) {
        return -1;
    }
    root = xf_cluster(2);
    more = xf_cluster(50);
    root[384] = 0x05u;   /* deleted entries between the malformed set and the split one */
    root[416] = 0x05u;
    memset(set, 0, sizeof(set));
    if (xf_entry(set, "SPLIT.TXT", 40u, 10u, 0, 0) != 96u) {
        return -1;
    }
    memcpy(root + 448, set, 64);
    memcpy(more, set + 64, 32);
    (void)xf_entry(more + 32, "AFTER.TXT", 40u, 10u, 0, 0);
    xf_fat_set(2u, 50u);
    xf_fat_set(50u, 0xFFFFFFFFu);

    if (vibeos_fs_lookup(&mnt, "split.txt", &node) != 0 || node.size != 10u ||
        vibeos_fs_lookup(&mnt, "after.txt", &node) != 0) {
        return -1;
    }
    if (vibeos_fs_list(&mnt, "/", 3, name, sizeof(name), &size, &is_dir) != 0 ||
        strcmp(name, "SPLIT.TXT") != 0 ||
        vibeos_fs_list(&mnt, "/", 4, name, sizeof(name), &size, &is_dir) != 0 ||
        strcmp(name, "AFTER.TXT") != 0) {
        return -1;
    }
    return lists_by_position(&mnt, "/") != 0 || lists_by_position(&mnt, "/sub") != 0 ? -1 : 0;
}

static int test_exfat_refusals(void) {
    vibeos_exfat_t fs;
    vibeos_blockcache_t bc;
    vibeos_blockdev_t dev;

    if (xf_mount(&fs, &bc, &dev) != 0) {
        return -1;
    }
    /* Not an exFAT volume. */
    xf_sec(0)[5] = 'X';
    vibeos_blockcache_invalidate(&bc);
    if (vibeos_exfat_mount(&fs, &bc, 0) == 0) {
        return -1;
    }

    /* A sector size the block cache cannot serve. Reading anyway would use the
     * wrong offsets from the first cluster onwards. */
    xf_build();
    xf_sec(0)[108] = 12u;
    vibeos_blockcache_invalidate(&bc);
    if (vibeos_exfat_mount(&fs, &bc, 0) == 0) {
        return -1;
    }

    /* A root cluster below 2 is not a cluster at all. */
    xf_build();
    xf_w32(xf_sec(0) + 96, 1u);
    vibeos_blockcache_invalidate(&bc);
    if (vibeos_exfat_mount(&fs, &bc, 0) == 0) {
        return -1;
    }
    return 0;
}

/* ---- NTFS ----------------------------------------------------------------
 *
 * Building the image is most of the work, and deliberately so: the fixups have
 * to be applied when writing it, which means the test image is only readable
 * if the test builder and the driver agree about them. A driver that skipped
 * fixups would read two wrong bytes per sector, and the only way to notice is
 * to have written the right ones in the first place.
 */
#define NT_SECTORS 256u
#define NT_RECORD 1024u
#define NT_MFT_LCN 4u          /* cluster 4, one sector per cluster */
static uint8_t g_nt[NT_SECTORS * VIBEOS_BLOCK_SIZE];

static uint8_t *nt_sec(uint32_t n) { return g_nt + (uint64_t)n * VIBEOS_BLOCK_SIZE; }

/* Readers to match the writers: the hostile-attribute cases have to walk the
 * record the way the driver does rather than assume an offset the fixture
 * could change. */
static uint16_t nt_r16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static uint32_t nt_r32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static void nt_w16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void nt_w32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}
static void nt_w64(uint8_t *p, uint64_t v) {
    nt_w32(p, (uint32_t)v);
    nt_w32(p + 4, (uint32_t)(v >> 32));
}

/* A record lives at MFT cluster + number * 1024, i.e. two sectors each. */
static uint8_t *nt_record(uint32_t number) {
    return nt_sec(NT_MFT_LCN + number * (NT_RECORD / VIBEOS_BLOCK_SIZE));
}

/* Write a UTF-16 name. */
static uint32_t nt_name(uint8_t *at, const char *name) {
    uint32_t n = 0;
    while (name[n]) {
        nt_w16(at + n * 2u, (uint16_t)name[n]);
        n++;
    }
    return n;
}

/* Apply the update sequence to a finished record: stash the last two bytes of
 * each sector into the array and write the sequence number in their place. */
static void nt_fixup_at(uint8_t *rec, uint32_t usa) {
    uint16_t seq = 0x0BAD;
    uint32_t sectors = NT_RECORD / VIBEOS_BLOCK_SIZE;
    uint32_t i;

    nt_w16(rec + 4, (uint16_t)usa);    /* update sequence array offset */
    nt_w16(rec + 6, (uint16_t)(sectors + 1u));
    nt_w16(rec + usa, seq);
    for (i = 1; i <= sectors; i++) {
        uint8_t *tail = rec + i * VIBEOS_BLOCK_SIZE - 2u;
        rec[usa + i * 2u] = tail[0];
        rec[usa + i * 2u + 1u] = tail[1];
        nt_w16(tail, seq);
    }
}

/* A record says its own number, just before the array (NTFS 3.1). */
static void nt_fixup(uint8_t *rec) {
    nt_w32(rec + 0x2C, (uint32_t)((rec - nt_sec(NT_MFT_LCN)) / NT_RECORD));
    nt_fixup_at(rec, 48u);
}

/* An index entry inside a directory's index root. Returns its length. */
static uint32_t nt_index_entry(uint8_t *at, uint64_t ref, const char *name,
                               uint64_t size, int is_dir, int dos_only) {
    uint32_t chars, len;

    memset(at, 0, 128);
    nt_w64(at, ref);
    nt_w64(at + 64, size);                          /* real size    */
    nt_w32(at + 72, is_dir ? 0x10000000u : 0u);     /* flags        */
    chars = nt_name(at + 82, name);
    at[80] = (uint8_t)chars;
    at[81] = (uint8_t)(dos_only ? 2u : 1u);         /* namespace    */
    len = 82u + chars * 2u;
    len = (len + 7u) & ~7u;                         /* eight-byte aligned */
    nt_w16(at + 8, (uint16_t)len);
    return len;
}

/* Records: 5 is the root directory, 6 a resident file, 7 a file with a run
 * list, 8 a subdirectory, 9 a file inside it. */
static void nt_build(void) {
    uint8_t *boot, *rec, *attr, *root_idx;
    uint32_t off, chars, i;

    memset(g_nt, 0, sizeof(g_nt));

    boot = nt_sec(0);
    memcpy(boot + 3, "NTFS    ", 8);
    nt_w16(boot + 11, VIBEOS_BLOCK_SIZE);
    boot[13] = 1u;                       /* one sector per cluster */
    nt_w64(boot + 0x30, NT_MFT_LCN);
    boot[0x40] = (uint8_t)(int8_t)(-10); /* 2^10 = 1024-byte records */

    /* ---- record 0: the table itself, twelve records in one run ---- */
    rec = nt_record(0);
    memcpy(rec, "FILE", 4);
    nt_w16(rec + 22, 0x0001u);
    nt_w16(rec + 0x14, 64u);
    attr = rec + 64;
    nt_w32(attr, 0x80u);
    attr[8] = 1u;
    nt_w16(attr + 0x20, 64u);
    nt_w64(attr + 0x30, 12u * NT_RECORD);
    nt_w64(attr + 0x38, 12u * NT_RECORD);
    attr[64] = 0x11u;
    attr[65] = 24u;
    attr[66] = (uint8_t)NT_MFT_LCN;
    nt_w32(attr + 4, 72u);
    nt_w32(attr + 72, 0xFFFFFFFFu);
    nt_fixup(rec);

    /* ---- record 5: the root directory ---- */
    rec = nt_record(5);
    memcpy(rec, "FILE", 4);
    nt_w16(rec + 22, 0x0003u);           /* in use + directory */
    nt_w16(rec + 0x14, 64u);             /* first attribute    */

    attr = rec + 64;
    nt_w32(attr, 0x90u);                 /* $INDEX_ROOT        */
    attr[8] = 0u;                        /* resident           */
    nt_w16(attr + 0x14, 32u);            /* value offset       */
    root_idx = attr + 32;
    nt_w32(root_idx + 16, 16u);          /* first entry, from the header */
    off = 16u + 16u;
    off += nt_index_entry(root_idx + off, 6u, "RESIDENT.TXT", 12u, 0, 0);
    off += nt_index_entry(root_idx + off, 7u, "BIG.BIN", 3u * VIBEOS_BLOCK_SIZE, 0, 0);
    off += nt_index_entry(root_idx + off, 8u, "SUB", 0u, 1, 0);
    /* A DOS short-name duplicate, which must not be reported twice. */
    off += nt_index_entry(root_idx + off, 6u, "RESIDE~1.TXT", 12u, 0, 1);
    {
        /* The end entry: no name, flag bit 1 set. */
        uint8_t *end = root_idx + off;
        memset(end, 0, 16);
        nt_w16(end + 8, 16u);
        nt_w32(end + 12, 0x02u);
        off += 16u;
    }
    nt_w32(attr + 0x10, off);            /* value length */
    nt_w32(attr + 4, 32u + off);         /* attribute length */
    nt_w32(rec + 64 + 32u + off, 0xFFFFFFFFu);   /* end of attributes */
    nt_fixup(rec);

    /* ---- record 6: a resident file ---- */
    rec = nt_record(6);
    memcpy(rec, "FILE", 4);
    nt_w16(rec + 22, 0x0001u);
    nt_w16(rec + 0x14, 64u);
    attr = rec + 64;
    nt_w32(attr, 0x80u);                 /* $DATA    */
    attr[8] = 0u;                        /* resident */
    nt_w32(attr + 0x10, 12u);            /* value length */
    nt_w16(attr + 0x14, 24u);            /* value offset */
    memcpy(attr + 24, "hello resid", 11);
    attr[24 + 11] = '!';
    nt_w32(attr + 4, 24u + 12u);
    nt_w32(rec + 64 + 24u + 12u, 0xFFFFFFFFu);
    nt_fixup(rec);

    /* ---- record 7: a file described by a run list ----
     * Two runs: three clusters from 100, then a sparse run, so both paths are
     * exercised by one file. */
    rec = nt_record(7);
    memcpy(rec, "FILE", 4);
    nt_w16(rec + 22, 0x0001u);
    nt_w16(rec + 0x14, 64u);
    attr = rec + 64;
    nt_w32(attr, 0x80u);
    attr[8] = 1u;                        /* non-resident */
    nt_w16(attr + 0x20, 64u);            /* mapping pairs offset */
    nt_w64(attr + 0x30, 5u * VIBEOS_BLOCK_SIZE);  /* data size */
    nt_w64(attr + 0x38, 5u * VIBEOS_BLOCK_SIZE);  /* all of it written */
    {
        uint8_t *runs = attr + 64;
        uint32_t r = 0;
        runs[r++] = 0x11u;               /* one length byte, one offset byte */
        runs[r++] = 3u;                  /* three clusters                   */
        runs[r++] = 100u;                /* starting at cluster 100          */
        runs[r++] = 0x01u;               /* one length byte, no offset: sparse */
        runs[r++] = 1u;                  /* one cluster                      */
        /* A run that starts *below* the previous one. The offset is a signed
         * delta stored in as few bytes as it fits, so 0xCE here means -50, and
         * a reader that does not sign-extend lands at cluster 306 instead of
         * 50 - off the end of this volume, and on a real one simply the wrong
         * data. */
        runs[r++] = 0x11u;
        runs[r++] = 1u;
        runs[r++] = 0xCEu;               /* -50 from cluster 100             */
        runs[r++] = 0x00u;               /* end of the run list              */
        nt_w32(attr + 4, 64u + r);
        nt_w32(attr + 64u + r, 0xFFFFFFFFu);
    }
    nt_fixup(rec);
    for (i = 0; i < 3u; i++) {
        memset(nt_sec(100u + i), (int)(0xE0u + i), VIBEOS_BLOCK_SIZE);
    }
    memset(nt_sec(50), 0xE5, VIBEOS_BLOCK_SIZE);   /* the backwards run */

    /* ---- record 8: a subdirectory holding record 9 ---- */
    rec = nt_record(8);
    memcpy(rec, "FILE", 4);
    nt_w16(rec + 22, 0x0003u);
    nt_w16(rec + 0x14, 64u);
    attr = rec + 64;
    nt_w32(attr, 0x90u);
    attr[8] = 0u;
    nt_w16(attr + 0x14, 32u);
    root_idx = attr + 32;
    nt_w32(root_idx + 16, 16u);
    off = 16u + 16u;
    off += nt_index_entry(root_idx + off, 9u, "INNER.DAT", 5u, 0, 0);
    off += nt_index_entry(root_idx + off, 10u, "BADATTR", 0u, 0, 0);
    {
        uint8_t *end = root_idx + off;
        memset(end, 0, 16);
        nt_w16(end + 8, 16u);
        nt_w32(end + 12, 0x02u);
        off += 16u;
    }
    nt_w32(attr + 0x10, off);
    nt_w32(attr + 4, 32u + off);
    nt_w32(rec + 64 + 32u + off, 0xFFFFFFFFu);
    nt_fixup(rec);

    /* ---- record 10: an attribute claiming zero length ----
     * Walking attributes by their own length is how the list is traversed, so
     * a zero length means the walk never advances. The guard turns that into
     * "no such attribute"; without it the search never returns. */
    rec = nt_record(10);
    memcpy(rec, "FILE", 4);
    nt_w16(rec + 22, 0x0001u);
    nt_w16(rec + 0x14, 64u);
    attr = rec + 64;
    nt_w32(attr, 0x30u);                 /* $FILE_NAME, not $DATA */
    nt_w32(attr + 4, 0u);                /* length zero           */
    nt_fixup(rec);

    /* ---- record 9 ---- */
    rec = nt_record(9);
    memcpy(rec, "FILE", 4);
    nt_w16(rec + 22, 0x0001u);
    nt_w16(rec + 0x14, 64u);
    attr = rec + 64;
    nt_w32(attr, 0x80u);
    attr[8] = 0u;
    nt_w32(attr + 0x10, 5u);
    nt_w16(attr + 0x14, 24u);
    memcpy(attr + 24, "inner", 5);
    nt_w32(attr + 4, 24u + 5u);
    nt_w32(rec + 64 + 24u + 5u, 0xFFFFFFFFu);
    nt_fixup(rec);
    (void)chars;
}

static int g_nt_unheld_reads;   /* device reads made with the volume's lock free (M-247) */
static int nt_dev_read(void *ctx, uint64_t lba, void *buf) {
    (void)ctx;
    g_nt_unheld_reads += g_vl_held != 1;
    if (lba >= NT_SECTORS) {
        return -1;
    }
    memcpy(buf, g_nt + lba * VIBEOS_BLOCK_SIZE, VIBEOS_BLOCK_SIZE);
    return 0;
}

#define NT_SLOTS 8u
static uint8_t g_nt_cache_mem[NT_SLOTS][VIBEOS_BLOCK_SIZE];
static vibeos_block_slot_t g_nt_slots[NT_SLOTS];

static int nt_mount(vibeos_ntfs_t *fs, vibeos_blockcache_t *bc,
                    vibeos_blockdev_t *dev) {
    uint32_t i;
    nt_build();
    for (i = 0; i < NT_SLOTS; i++) {
        g_nt_slots[i].data = g_nt_cache_mem[i];
    }
    memset(dev, 0, sizeof(*dev));
    dev->read = nt_dev_read;
    dev->write = 0;
    dev->ctx = 0;
    dev->sectors = NT_SECTORS;
    if (vibeos_blockcache_init(bc, dev, g_nt_slots, NT_SLOTS) != 0) {
        return -1;
    }
    return vibeos_ntfs_mount(fs, bc, 0);
}

static int test_ntfs_mount_and_read(void) {
    vibeos_ntfs_t fs;
    vibeos_blockcache_t bc;
    vibeos_blockdev_t dev;
    vibeos_fsmount_t mnt;
    vibeos_fs_node_t node;
    uint8_t buf[VIBEOS_BLOCK_SIZE * 4u];
    uint32_t i;

    if (nt_mount(&fs, &bc, &dev) != 0 ||
        vibeos_fs_mount(&mnt, vibeos_ntfs_ops(), &fs, "ntfs") != 0) {
        return -1;
    }
    if (fs.mft_record_bytes != NT_RECORD || fs.cluster_bytes != VIBEOS_BLOCK_SIZE) {
        return -1;
    }

    /* A resident file: its contents are inside its own record, so it occupies
     * no clusters at all. */
    if (vibeos_fs_lookup(&mnt, "/resident.txt", &node) != 0) {
        return -1;
    }
    if (node.is_dir || node.size != 12u) {
        return -1;
    }
    if (vibeos_fs_read_at(&mnt, &node, 0, buf, sizeof(buf)) != 12) {
        return -1;
    }
    if (memcmp(buf, "hello resid!", 12) != 0) {
        return -1;
    }

    /* A file with a run list: three real clusters then a sparse one. */
    if (vibeos_fs_lookup(&mnt, "BIG.BIN", &node) != 0 ||
        node.size != 5u * VIBEOS_BLOCK_SIZE) {
        return -1;
    }
    /* M-178: clusters are read a sector at a time, from where the chunk
     * starts inside one. Cluster 0 gets bytes that differ by position (its
     * first stays 0xE0 for the check below), and a read from the middle has
     * to come back as those bytes and not the sector's first ones. */
    for (i = 1; i < VIBEOS_BLOCK_SIZE; i++) {
        nt_sec(100u)[i] = (uint8_t)(i * 7u + 3u);
    }
    if (vibeos_fs_read_at(&mnt, &node, 37u, buf, 300u) != 300) {
        return -1;
    }
    for (i = 0; i < 300u; i++) {
        if (buf[i] != (uint8_t)((37u + i) * 7u + 3u)) {
            return -1;
        }
    }
    if (vibeos_fs_read_at(&mnt, &node, 0, buf, sizeof(buf)) != (long)sizeof(buf)) {
        return -1;
    }
    if (buf[0] != 0xE0u || buf[VIBEOS_BLOCK_SIZE] != 0xE1u ||
        buf[VIBEOS_BLOCK_SIZE * 2u] != 0xE2u) {
        return -1;
    }
    /* The sparse run reads as zeroes; treating it as cluster zero would hand
     * back the boot sector from the middle of the file. */
    for (i = 0; i < VIBEOS_BLOCK_SIZE; i++) {
        if (buf[VIBEOS_BLOCK_SIZE * 3u + i] != 0u) {
            return -1;
        }
    }
    /* The backwards run: cluster four of the file lives at a lower cluster
     * than cluster zero, which only works if the offset was read as a signed
     * delta. Read as unsigned it lands at cluster 306 - off this volume, and
     * on a real one simply somebody else's data. */
    /* The cursor (#107): the last read left it on BIG.BIN's run list, a read
     * of an earlier cluster does not take it, and a later one does. */
    if (fs.cur_id != node.id || vibeos_fs_read_at(&mnt, &node, 0, buf, 1u) != 1 ||
        fs.cur_seen != 0u) {
        return -7;
    }
    if (vibeos_fs_read_at(&mnt, &node, 4u * VIBEOS_BLOCK_SIZE, buf, 16u) != 16) {
        return -1;
    }
    if (buf[0] != 0xE5u) {
        return -1;
    }

    /* Down a level. */
    if (vibeos_fs_lookup(&mnt, "/sub", &node) != 0 || !node.is_dir) {
        return -1;
    }
    if (vibeos_fs_lookup(&mnt, "/sub/inner.dat", &node) != 0 || node.size != 5u) {
        return -1;
    }
    if (vibeos_fs_read_at(&mnt, &node, 0, buf, 5u) != 5 ||
        memcmp(buf, "inner", 5) != 0) {
        return -1;
    }
    /* A record whose attribute claims zero length: the walk must end rather
     * than never advance. Reaching this line at all is the assertion. */
    if (vibeos_fs_lookup(&mnt, "/sub/badattr", &node) != 0 || node.size != 0u) {
        return -1;
    }
    if (vibeos_fs_lookup(&mnt, "/absent", &node) == 0) {
        return -1;
    }
    if (vibeos_fs_write_file(&mnt, "/x", "y", 1u) >= 0) {
        return -1;
    }
    return 0;
}

static int test_ntfs_list(void) {
    vibeos_ntfs_t fs;
    vibeos_blockcache_t bc;
    vibeos_blockdev_t dev;
    vibeos_fsmount_t mnt;
    char name[VIBEOS_FS_NAME_MAX];
    uint64_t size = 0;
    int is_dir = 0;

    if (nt_mount(&fs, &bc, &dev) != 0 ||
        vibeos_fs_mount(&mnt, vibeos_ntfs_ops(), &fs, "ntfs") != 0) {
        return -1;
    }
    if (vibeos_fs_list(&mnt, "/", 0, name, sizeof(name), &size, &is_dir) != 0 ||
        strcmp(name, "RESIDENT.TXT") != 0 || is_dir || size != 12u) {
        return -1;
    }
    if (vibeos_fs_list(&mnt, "/", 1, name, sizeof(name), &size, &is_dir) != 0 ||
        strcmp(name, "BIG.BIN") != 0) {
        return -1;
    }
    if (vibeos_fs_list(&mnt, "/", 2, name, sizeof(name), &size, &is_dir) != 0 ||
        strcmp(name, "SUB") != 0 || !is_dir) {
        return -1;
    }
    /* The DOS short-name duplicate must not appear: every file would be listed
     * twice, under two names, and a caller has no way to tell which is which. */
    if (vibeos_fs_list(&mnt, "/", 3, name, sizeof(name), &size, &is_dir) == 0) {
        return -1;
    }
    if (vibeos_fs_list(&mnt, "/sub", 0, name, sizeof(name), &size, &is_dir) != 0 ||
        strcmp(name, "INNER.DAT") != 0) {
        return -1;
    }
    if (lists_by_position(&mnt, "/") != 0 || lists_by_position(&mnt, "/sub") != 0) {
        return -1;
    }
    /* The index block is the volume's, so nothing reads it - or anything
     * else - outside the volume's lock (M-247). */
    {
        vibeos_fs_node_t node;
        uint8_t buf[16];
        int ok;

        g_vl_names = 0;
        g_vl_held = g_vl_taken = g_nt_unheld_reads = 0;
        vibeos_blockcache_invalidate(&bc);
        vibeos_fs_set_mount_lock(vl_lock, vl_unlock);
        ok = vibeos_fs_list(&mnt, "/sub", 0, name, sizeof(name), &size, &is_dir) == 0 &&
             vibeos_fs_lookup(&mnt, "/BIG.BIN", &node) == 0 &&
             vibeos_fs_read_at(&mnt, &node, 0, buf, sizeof(buf)) == (long)sizeof(buf);
        vibeos_fs_set_mount_lock(0, 0);
        if (!ok || g_vl_taken != 3 || g_nt_unheld_reads != 0) {
            return -1;
        }
    }
    return 0;
}

/* H-011: an attribute length that wraps must not open the record up.
 *
 * ntfs_find_attr and ntfs_data_attr both checked `offset + attr_len > size` in
 * 32 bits. A length of 0xFFFFFFF0 at offset 64 sums to 48, passes, and makes
 * every later check that trusts attr_len meaningless - so a resident value of
 * 4096 bytes was accepted from a record of NT_RECORD bytes. The record is a
 * local array on the kernel stack in lookup and read_at, and read_at copies
 * the value to the caller: the bytes after the array went to user space.
 *
 * Asserted without depending on what the stack holds: refusing the file is a
 * correct answer, and if it is found, neither its size nor a read may exceed
 * what the record can contain. */
static int test_ntfs_attr_length_wrap(void) {
    vibeos_ntfs_t fs;
    vibeos_blockcache_t bc;
    vibeos_blockdev_t dev;
    vibeos_fsmount_t mnt;
    vibeos_fs_node_t node;
    static uint8_t buf[VIBEOS_BLOCK_SIZE * 16u];
    long got;

    if (nt_mount(&fs, &bc, &dev) != 0) {
        return -1;
    }
    /* Record 9 is /sub/inner.dat: a resident $DATA at offset 64 holding "inner". */
    nt_w32(nt_record(9) + 64 + 4, 0xFFFFFFF0u);     /* attr_len: 64 + this wraps to 48 */
    nt_w32(nt_record(9) + 64 + 0x10, 4096u);        /* value_len: longer than the record */
    vibeos_blockcache_invalidate(&bc);
    if (vibeos_ntfs_mount(&fs, &bc, 0) != 0 ||
        vibeos_fs_mount(&mnt, vibeos_ntfs_ops(), &fs, "ntfs") != 0) {
        return -1;
    }
    if (vibeos_fs_lookup(&mnt, "/sub/inner.dat", &node) != 0) {
        return 0;   /* refused outright */
    }
    if (node.size > NT_RECORD) {
        return -1;
    }
    got = vibeos_fs_read_at(&mnt, &node, 0, buf, sizeof(buf));
    if (got > (long)NT_RECORD) {
        return -1;
    }
    return 0;
}

/* M-039: $INDEX_ROOT's value_off/value_len must be checked against the
 * attribute the way ntfs_data_attr already checks them for $DATA (H-011) -
 * ntfs_index_scan read both straight from the attribute header and used them
 * to build the pointer and the length it hands to ntfs_index_walk. Reached by
 * any lookup or listing under a directory whose $INDEX_ROOT is corrupt: a
 * mounted volume, not a privileged path.
 *
 * Deliberately not an out-of-bounds pointer: value_off is 16 bits, at most
 * 65535 bytes past the attribute, which on a process with an 8 MiB stack may
 * or may not leave the mapped region depending on call depth - the first
 * version of this test relied on that and was not deterministic (it crashed
 * once under AddressSanitizer, then passed clean on an unrelated run with the
 * defect still in place). Instead a second, well-formed index blob is planted
 * later in the *same* record, still inside the buffer, well past where the
 * real $INDEX_ROOT attribute ends - so this proves the narrower and
 * sufficient claim: the driver must not read bytes that belong to no
 * attribute at all as if they were this one's. A fixed driver refuses
 * value_off past the attribute's own length before ever reaching that blob;
 * an unfixed one lists "HACKED", which is exactly the cross-attribute read
 * M-039 is. (The uncorrupted case - a normal listing still works - is already
 * covered by test_ntfs_list; this test only needs to show the corrupted one
 * is refused.) */
static int test_ntfs_index_root_wrap(void) {
    vibeos_ntfs_t fs;
    vibeos_blockcache_t bc;
    vibeos_blockdev_t dev;
    vibeos_fsmount_t mnt;
    uint8_t *rec, *attr, *decoy;
    char name[VIBEOS_FS_NAME_MAX];
    uint64_t size = 0;
    int is_dir = 0;

    if (nt_mount(&fs, &bc, &dev) != 0) {
        return -1;
    }
    /* Record 5 is the root directory; its $INDEX_ROOT is at offset 64, and its
     * real content (header + four entries + end marker) ends well before
     * offset 300 in a 1024-byte record. The decoy at 700 is a second,
     * unrelated index blob - not part of any attribute - naming a file
     * "HACKED" that points at record 6 (a real, resident file). */
    rec = nt_record(5);
    attr = rec + 64;
    decoy = rec + 700;
    nt_w32(decoy + 16, 16u);                          /* first entry, from the header */
    {
        uint32_t off = 16u + 16u;
        off += nt_index_entry(decoy + off, 6u, "HACKED", 12u, 0, 0);
        {
            uint8_t *end = decoy + off;
            memset(end, 0, 16);
            nt_w16(end + 8, 16u);
            nt_w32(end + 12, 0x02u);   /* the end entry: no name, flag bit 1 set */
        }
    }
    /* Point $INDEX_ROOT's value at the decoy instead of its own content -
     * still inside the record, past the real attribute's own length. */
    nt_w16(attr + 0x14, (uint16_t)(700u - 64u));   /* value offset */
    nt_w32(attr + 0x10, 200u);                     /* value length: covers the decoy */
    vibeos_blockcache_invalidate(&bc);
    if (vibeos_ntfs_mount(&fs, &bc, 0) != 0 ||
        vibeos_fs_mount(&mnt, vibeos_ntfs_ops(), &fs, "ntfs") != 0) {
        return -1;
    }
    if (vibeos_fs_list(&mnt, "/", 0, name, sizeof(name), &size, &is_dir) == 0) {
        printf("FAIL:ntfs listed \"%s\" from bytes outside $INDEX_ROOT's own attribute\n", name);
        return -1;
    }
    return 0;
}

/* M-047: an NTFS read stays inside its volume.
 *
 * exFAT and ISO9660 were bounded by their partition in H-029; NTFS was not given
 * even a field to hold the bound, so a run list pointing past the partition read
 * the neighbouring partition's sectors through an ordinary open() and read().
 * BIG.BIN's first run starts at cluster 100 and its fourth cluster is at 50 (the
 * backwards run): a bound of 80 sectors must refuse the first and still serve
 * the second, so an over-eager bound fails this too. Both limits are checked -
 * the partition table's, and the size the volume declares for itself. */
static int test_ntfs_read_bounded_by_volume(void) {
    vibeos_ntfs_t fs;
    vibeos_blockcache_t bc;
    vibeos_blockdev_t dev;
    vibeos_fsmount_t mnt;
    vibeos_fs_node_t node;
    uint8_t buf[16];
    int pass;

    for (pass = 0; pass < 2; pass++) {
        if (nt_mount(&fs, &bc, &dev) != 0) {
            return -1;
        }
        if (pass == 1) {
            /* The volume's own size, from its boot sector, with no table. */
            nt_w64(nt_sec(0) + 0x28, 80u);
            vibeos_blockcache_invalidate(&bc);
            if (vibeos_ntfs_mount(&fs, &bc, 0) != 0) {
                return -1;
            }
        } else {
            fs.part_sectors = 80u;   /* what storage.c takes from the table */
        }
        if (vibeos_fs_mount(&mnt, vibeos_ntfs_ops(), &fs, "ntfs") != 0 ||
            vibeos_fs_lookup(&mnt, "BIG.BIN", &node) != 0) {
            return -1;
        }
        if (vibeos_fs_read_at(&mnt, &node, 0, buf, sizeof(buf)) > 0) {
            printf("FAIL:ntfs read cluster 100 of a %s bounded at 80 sectors\n",
                   pass ? "volume" : "partition");
            return -1;
        }
        if (vibeos_fs_read_at(&mnt, &node, 4u * VIBEOS_BLOCK_SIZE, buf, sizeof(buf)) != 16 ||
            buf[0] != 0xE5u) {
            printf("FAIL:ntfs the bound refused cluster 50, inside it\n");
            return -1;
        }
    }
    return 0;
}

/* M-048: an index header's first-entry offset cannot wrap the walker.
 *
 * ntfs_index_walk checked `off + 16u <= value_len` with `off` read straight
 * from the index header: an offset within sixteen of 2^32 wraps the sum to a
 * small number, the check passes, and the entry is read from four gigabytes
 * past the node. The walker serves the resident root and every INDX block, so
 * both branches had it; M-039 bounded the root's value, not the offsets inside
 * it.
 *
 * There is no in-bounds way to see this: the only offsets that wrap point four
 * gigabytes away. Unfixed, this test does not fail - it crashes the suite, which
 * is red, and is the one way the defect can show on a 64-bit host. */
static int test_ntfs_index_offset_wrap(void) {
    vibeos_ntfs_t fs;
    vibeos_blockcache_t bc;
    vibeos_blockdev_t dev;
    vibeos_fsmount_t mnt;
    vibeos_fs_node_t node;
    uint64_t before;

    if (nt_mount(&fs, &bc, &dev) != 0) {
        return -1;
    }
    /* Record 5's $INDEX_ROOT: value at 64 + 32, header 16 bytes into it. */
    nt_w32(nt_record(5) + 64 + 32 + 16, 0xFFFFFFF8u);
    vibeos_blockcache_invalidate(&bc);
    before = vibeos_mbz_count(VIBEOS_MBZ_NTFS_BAD_METADATA);
    if (vibeos_ntfs_mount(&fs, &bc, 0) != 0 ||
        vibeos_fs_mount(&mnt, vibeos_ntfs_ops(), &fs, "ntfs") != 0) {
        return -1;
    }
    if (vibeos_fs_lookup(&mnt, "BIG.BIN", &node) == 0) {
        return -1;
    }
    if (vibeos_mbz_count(VIBEOS_MBZ_NTFS_BAD_METADATA) == before) {
        printf("FAIL:ntfs an impossible index offset was refused without being counted\n");
        return -1;
    }
    return 0;
}

/* #160: an index entry's name is bounded by the entry's own length. The root's
 * first entry, RESIDENT.TXT, is 112 bytes - room for fifteen characters after
 * its fixed part; claiming twenty takes the last ten bytes from BIG.BIN's
 * entry. Bounded only by the node, that was accepted and the walk went on.
 * It is a malformed index, refused and counted. */
static int test_ntfs_index_name_in_entry(void) {
    vibeos_ntfs_t fs;
    vibeos_blockcache_t bc;
    vibeos_blockdev_t dev;
    vibeos_fsmount_t mnt;
    vibeos_fs_node_t node;
    uint64_t before;
    uint8_t *first;

    if (nt_mount(&fs, &bc, &dev) != 0) {
        return -1;
    }
    first = nt_record(5) + 64 + 32 + 32;
    if (nt_r16(first + 8) != 112u) {
        printf("FAIL:ntfs the fixture's first index entry is not the 112 bytes this test assumes\n");
        return -1;
    }
    first[80] = 20u;
    vibeos_blockcache_invalidate(&bc);
    before = vibeos_mbz_count(VIBEOS_MBZ_NTFS_BAD_METADATA);
    if (vibeos_ntfs_mount(&fs, &bc, 0) != 0 ||
        vibeos_fs_mount(&mnt, vibeos_ntfs_ops(), &fs, "ntfs") != 0) {
        return -1;
    }
    if (vibeos_fs_lookup(&mnt, "BIG.BIN", &node) == 0) {
        printf("FAIL:ntfs an entry whose name outruns it was walked past\n");
        return -1;
    }
    if (vibeos_mbz_count(VIBEOS_MBZ_NTFS_BAD_METADATA) == before) {
        printf("FAIL:ntfs a name past its entry was refused without being counted\n");
        return -1;
    }
    return 0;
}

/* M-010: an NTFS run header cannot ask for more than eight bytes of a field.
 *
 * ntfs_next_run took the length and offset field sizes from the header nibbles,
 * up to 15 bytes each, and shifted each byte by 8 * i into a 64-bit value - a
 * shift past the width of the type from the ninth byte on, which is undefined.
 * The sign extension was already undefined at the largest legal size, 8. A run
 * list whose first header claims a nine-byte length must be refused, not
 * decoded into whatever the shifts happened to produce. */
static int test_ntfs_run_header_sizes(void) {
    vibeos_ntfs_t fs;
    vibeos_blockcache_t bc;
    vibeos_blockdev_t dev;
    vibeos_fsmount_t mnt;
    vibeos_fs_node_t node;
    static uint8_t buf[VIBEOS_BLOCK_SIZE * 4u];
    uint8_t *runs;
    long got;

    if (nt_mount(&fs, &bc, &dev) != 0) {
        return -1;
    }
    /* Record 7 is BIG.BIN; its run list starts at attribute + 64. Replace the
     * first run with a header claiming a nine-byte length and a one-byte offset,
     * all bytes present inside the attribute. */
    runs = nt_record(7) + 64 + 64;
    runs[0] = 0x19u;
    memset(runs + 1, 0x01u, 9);
    runs[10] = 100u;
    runs[11] = 0x00u;
    /* The attribute held eight run bytes; these are twelve. Lengthen it and move
     * the terminator, or the old "do the bytes fit" check refuses the header
     * for the wrong reason and the test passes on the defect. */
    nt_w32(nt_record(7) + 64 + 4, 64u + 12u);
    nt_w32(nt_record(7) + 64 + 64 + 12, 0xFFFFFFFFu);
    vibeos_blockcache_invalidate(&bc);
    if (vibeos_ntfs_mount(&fs, &bc, 0) != 0 ||
        vibeos_fs_mount(&mnt, vibeos_ntfs_ops(), &fs, "ntfs") != 0) {
        return -1;
    }
    if (vibeos_fs_lookup(&mnt, "BIG.BIN", &node) != 0) {
        return 0;   /* refused at lookup */
    }
    got = vibeos_fs_read_at(&mnt, &node, 0, buf, VIBEOS_BLOCK_SIZE);
    if (got > 0 && buf[0] == 0xE0u) {
        return -1;   /* decoded into cluster 100 through undefined shifts */
    }
    if (got > 0) {
        return -1;
    }
    return 0;
}

/* M-248: what a real volume does that the fixture above never did. Its master
 * file table is in pieces, a record can be free or somebody else's, a file's
 * extents can be in other records, and a stream is not always its contents. */
static int nt_again(vibeos_ntfs_t *fs, vibeos_blockcache_t *bc, vibeos_fsmount_t *mnt) {
    vibeos_blockcache_invalidate(bc);
    return vibeos_ntfs_mount(fs, bc, 0) != 0 ||
           vibeos_fs_mount(mnt, vibeos_ntfs_ops(), fs, "ntfs") != 0 ? -1 : 0;
}

static int test_ntfs_mft_in_pieces(void) {
    vibeos_ntfs_t fs;
    vibeos_blockcache_t bc;
    vibeos_blockdev_t dev;
    vibeos_fsmount_t mnt;
    vibeos_fs_node_t node;
    uint8_t buf[16];
    uint8_t *runs;

    if (nt_mount(&fs, &bc, &dev) != 0) {
        return -1;
    }
    /* Records 0 to 6 and the first sector of 7 stay; the rest goes to 150, so
     * a record is cut in two as well. What stays behind says something else. */
    memcpy(nt_sec(150u), nt_sec(NT_MFT_LCN + 15u), 9u * VIBEOS_BLOCK_SIZE);
    memset(nt_sec(NT_MFT_LCN + 15u), 0x5A, 9u * VIBEOS_BLOCK_SIZE);
    runs = nt_record(0) + 64 + 64;
    runs[0] = 0x11u; runs[1] = 15u; runs[2] = (uint8_t)NT_MFT_LCN;
    runs[3] = 0x21u; runs[4] = 9u; runs[5] = (uint8_t)(150u - NT_MFT_LCN); runs[6] = 0u;
    runs[7] = 0u;
    if (nt_again(&fs, &bc, &mnt) != 0) {
        return -2;
    }
    if (vibeos_fs_lookup(&mnt, "/sub/inner.dat", &node) != 0 || node.size != 5u ||
        vibeos_fs_read_at(&mnt, &node, 0, buf, 5u) != 5 || memcmp(buf, "inner", 5) != 0 ||
        vibeos_fs_lookup(&mnt, "/big.bin", &node) != 0 || node.size != 5u * VIBEOS_BLOCK_SIZE) {
        return -3;
    }

    /* A record nobody uses still holds the file that did. */
    nt_build();
    nt_w16(nt_record(6) + 22, 0u);
    if (nt_again(&fs, &bc, &mnt) != 0 || vibeos_fs_lookup(&mnt, "/resident.txt", &node) == 0) {
        return -4;
    }
    /* One that says it is another. */
    nt_build();
    nt_w32(nt_record(6) + 0x2C, 9u);
    if (nt_again(&fs, &bc, &mnt) != 0 || vibeos_fs_lookup(&mnt, "/resident.txt", &node) == 0) {
        return -5;
    }
    /* A reference from before the record was given to another file: the
     * directory's says 3, the record is on its fourth. And the right one. */
    nt_build();
    nt_w16(nt_record(5) + 64 + 32 + 32 + 6, 3u);
    nt_w16(nt_record(6) + 0x10, 4u);
    if (nt_again(&fs, &bc, &mnt) != 0 || vibeos_fs_lookup(&mnt, "/resident.txt", &node) == 0) {
        return -6;
    }
    nt_w16(nt_record(6) + 0x10, 3u);
    vibeos_blockcache_invalidate(&bc);
    if (vibeos_fs_lookup(&mnt, "/resident.txt", &node) != 0 || node.id != 6u) {
        return -7;
    }
    /* No table, no volume. */
    nt_build();
    memset(nt_record(0), 0, NT_RECORD);
    vibeos_blockcache_invalidate(&bc);
    return vibeos_ntfs_mount(&fs, &bc, 0) == 0 ? -8 : 0;
}

/* One entry of an $ATTRIBUTE_LIST: $DATA, unnamed, its extent from `low`. */
static void nt_list_entry(uint8_t *at, uint64_t low, uint64_t ref) {
    memset(at, 0, 32);
    nt_w32(at, 0x80u);
    nt_w16(at + 4, 32u);
    at[7] = 0x1Au;
    nt_w64(at + 8, low);
    nt_w64(at + 16, ref);
}

static int test_ntfs_attribute_list(void) {
    vibeos_ntfs_t fs;
    vibeos_blockcache_t bc;
    vibeos_blockdev_t dev;
    vibeos_fsmount_t mnt;
    vibeos_fs_node_t node;
    static uint8_t buf[VIBEOS_BLOCK_SIZE * 5u];
    uint8_t *rec, *a;
    int pass;

    if (nt_mount(&fs, &bc, &dev) != 0) {
        return -1;
    }
    for (pass = 0; pass < 3; pass++) {
        long want = pass == 2 ? 3 * (long)VIBEOS_BLOCK_SIZE : (long)sizeof(buf);

        nt_build();
        /* BIG.BIN again: clusters 0-2 described in its own record, 3-4 in
         * record 11, and a list saying so - in the record, then on a cluster
         * of its own. The third time record 11 belongs to another file. */
        rec = nt_record(7);
        memset(rec, 0, NT_RECORD);
        memcpy(rec, "FILE", 4);
        nt_w16(rec + 22, 1u);
        nt_w16(rec + 0x14, 64u);
        a = rec + 64;
        nt_w32(a, 0x20u);
        if (pass == 1) {
            a[8] = 1u;
            nt_w16(a + 0x20, 64u);
            nt_w64(a + 0x30, 64u);
            nt_w64(a + 0x38, 64u);
            a[64] = 0x11u; a[65] = 1u; a[66] = 120u; a[67] = 0u;
            nt_w32(a + 4, 72u);
            nt_list_entry(nt_sec(120u), 0u, 7u);
            nt_list_entry(nt_sec(120u) + 32, 3u, 11u);
            a += 72;
        } else {
            nt_w32(a + 0x10, 64u);
            nt_w16(a + 0x14, 24u);
            nt_w32(a + 4, 88u);
            nt_list_entry(a + 24, 0u, 7u);
            nt_list_entry(a + 56, 3u, 11u);
            a += 88;
        }
        nt_w32(a, 0x80u);
        a[8] = 1u;
        nt_w64(a + 0x18, 2u);                     /* clusters 0 to 2 */
        nt_w16(a + 0x20, 64u);
        nt_w64(a + 0x30, sizeof(buf));
        nt_w64(a + 0x38, sizeof(buf));
        a[64] = 0x11u; a[65] = 3u; a[66] = 100u; a[67] = 0u;
        nt_w32(a + 4, 72u);
        nt_w32(a + 72, 0xFFFFFFFFu);
        nt_fixup(rec);

        rec = nt_record(11);
        memcpy(rec, "FILE", 4);
        nt_w16(rec + 22, 1u);
        nt_w16(rec + 0x14, 64u);
        nt_w64(rec + 0x20, pass == 2 ? 6u : 7u);  /* whose extent this is */
        a = rec + 64;
        nt_w32(a, 0x80u);
        a[8] = 1u;
        nt_w64(a + 0x10, 3u);
        nt_w64(a + 0x18, 4u);
        nt_w16(a + 0x20, 64u);
        a[64] = 0x11u; a[65] = 2u; a[66] = 50u; a[67] = 0u;
        nt_w32(a + 4, 72u);
        nt_w32(a + 72, 0xFFFFFFFFu);
        nt_fixup(rec);
        memset(nt_sec(51u), 0xE6, VIBEOS_BLOCK_SIZE);

        memset(buf, 0, sizeof(buf));
        if (nt_again(&fs, &bc, &mnt) != 0 || vibeos_fs_lookup(&mnt, "/big.bin", &node) != 0 ||
            node.size != sizeof(buf)) {
            return -2 - pass * 10;
        }
        if (vibeos_fs_read_at(&mnt, &node, 0, buf, sizeof(buf)) != want ||
            buf[0] != 0xE0u || buf[2u * VIBEOS_BLOCK_SIZE] != 0xE2u) {
            return -3 - pass * 10;
        }
        if (pass < 2 && (buf[3u * VIBEOS_BLOCK_SIZE] != 0xE5u || buf[4u * VIBEOS_BLOCK_SIZE] != 0xE6u ||
                         vibeos_fs_read_at(&mnt, &node, 4u * VIBEOS_BLOCK_SIZE + 3u, buf, 9u) != 9 ||
                         buf[0] != 0xE6u)) {
            return -4 - pass * 10;
        }
        if (pass == 2 && vibeos_fs_read_at(&mnt, &node, 3u * VIBEOS_BLOCK_SIZE, buf, 9u) >= 0) {
            return -5;
        }
    }
    return 0;
}

static int test_ntfs_not_contents(void) {
    vibeos_ntfs_t fs;
    vibeos_blockcache_t bc;
    vibeos_blockdev_t dev;
    vibeos_fsmount_t mnt;
    vibeos_fs_node_t node;
    uint8_t buf[VIBEOS_BLOCK_SIZE * 2u];
    uint8_t *a;
    uint32_t i;

    if (nt_mount(&fs, &bc, &dev) != 0) {
        return -1;
    }
    /* Compressed, then encrypted: the clusters hold something, not the file. */
    for (i = 0; i < 2u; i++) {
        nt_build();
        nt_w16(nt_record(7) + 64 + 0x0C, i == 0u ? 0x0001u : 0x4000u);
        if (nt_again(&fs, &bc, &mnt) != 0 || vibeos_fs_lookup(&mnt, "/big.bin", &node) != 0 ||
            vibeos_fs_read_at(&mnt, &node, 0, buf, sizeof(buf)) != -VIBEOS_EOPNOTSUPP) {
            return -2;
        }
    }
    /* Written up to byte 600: what the clusters hold past it was never this
     * file's, and it reads as zeros to the file's end. */
    nt_build();
    nt_w64(nt_record(7) + 64 + 0x38, 600u);
    if (nt_again(&fs, &bc, &mnt) != 0 || vibeos_fs_lookup(&mnt, "/big.bin", &node) != 0 ||
        node.size != 5u * VIBEOS_BLOCK_SIZE ||
        vibeos_fs_read_at(&mnt, &node, 0, buf, sizeof(buf)) != (long)sizeof(buf)) {
        return -3;
    }
    if (buf[511] != 0xE0u || buf[599] != 0xE1u || buf[600] != 0u || buf[sizeof(buf) - 1u] != 0u) {
        return -4;
    }
    /* A named stream in front of the file's own. */
    nt_build();
    a = nt_record(6) + 64;
    memmove(a + 40, a, 64u);
    memset(a, 0, 40);
    nt_w32(a, 0x80u);
    nt_w32(a + 4, 40u);
    a[9] = 2u;
    nt_w16(a + 0x0A, 24u);
    nt_w32(a + 0x10, 4u);
    nt_w16(a + 0x14, 32u);
    memcpy(a + 32, "zone", 4);
    if (nt_again(&fs, &bc, &mnt) != 0 || vibeos_fs_lookup(&mnt, "/resident.txt", &node) != 0 ||
        node.size != 12u || vibeos_fs_read_at(&mnt, &node, 0, buf, 12u) != 12 ||
        memcmp(buf, "hello resid!", 12) != 0) {
        return -5;
    }
    /* M-249: "RESIDENT.TXT" with an e acute, a character and not a '?'. */
    nt_build();
    nt_w16(nt_record(5) + 64 + 32 + 32 + 82 + 2, 0x00E9u);
    if (nt_again(&fs, &bc, &mnt) != 0 ||
        vibeos_fs_lookup(&mnt, "/r\xC3\xA9sident.txt", &node) != 0 ||
        vibeos_fs_lookup(&mnt, "/r?sident.txt", &node) == 0 ||
        vibeos_fs_list(&mnt, "/", 0, (char *)buf, 64u, 0, 0) != 0 ||
        strcmp((char *)buf, "R\xC3\xA9SIDENT.TXT") != 0) {
        return -6;
    }
    /* And found by its capital, as Windows finds it; an e with no accent, or
     * the name cut short, is another. */
    if (vibeos_fs_lookup(&mnt, "/r\xC3\x89sident.txt", &node) != 0 ||
        vibeos_fs_lookup(&mnt, "/resident.txt", &node) == 0 ||
        vibeos_fs_lookup(&mnt, "/r\xC3\x89sident.tx", &node) == 0) {
        return -7;
    }
    return 0;
}

/* An entry with a node below it: the child's number is its last eight bytes. */
static uint32_t nt_index_node(uint8_t *at, uint64_t ref, const char *name, uint64_t child) {
    uint32_t len = 16u;

    if (name) {
        len = nt_index_entry(at, ref, name, 5u, 0, 0);
    } else {
        memset(at, 0, 24);
    }
    nt_w16(at + 8, (uint16_t)(len + 8u));
    nt_w32(at + 12, name ? 1u : 3u);
    nt_w64(at + len, child);
    return len + 8u;
}

/* #114: a lookup goes down the directory's tree. Three blocks of two clusters:
 * before MMM, after it, and one the tree does not name - a lookup that finds
 * what is in that one has read every block. */
static int test_ntfs_index_tree(void) {
    static const char *const in[3][3] = {
        { "BBB", "FIRST", 0 }, { "TTT", "ZED\xC3\x9A", "ZZZ" }, { "QUIET", "ZED\xC3\x9B", 0 } };
    vibeos_ntfs_t fs;
    vibeos_blockcache_t bc;
    vibeos_blockdev_t dev;
    vibeos_fsmount_t mnt;
    vibeos_fs_node_t node;
    uint8_t *a, *blk;
    uint32_t i, k, off;

    if (nt_mount(&fs, &bc, &dev) != 0) {
        return -1;
    }
    a = nt_record(5) + 64;
    nt_w32(a + 32 + 8, 1024u);
    nt_w32(a + 32 + 16, 16u);
    a[32 + 16 + 12] = 1u;        /* there are nodes below the root */
    off = 32u;
    off += nt_index_node(a + 32 + off, 9u, "MMM", 0u);
    off += nt_index_node(a + 32 + off, 0u, 0, 2u);
    nt_w32(a + 32 + 20, off - 16u);
    nt_w32(a + 0x10, off);
    off = (32u + off + 7u) & ~7u;
    nt_w32(a + 4, off);
    a += off;
    memset(a, 0, 80);
    nt_w32(a, 0xA0u);
    a[8] = 1u;
    nt_w16(a + 0x20, 64u);
    nt_w64(a + 0x30, 3072u);
    nt_w64(a + 0x38, 3072u);
    a[64] = 0x11u; a[65] = 6u; a[66] = 120u; a[67] = 0u;   /* clusters 120 to 125 */
    nt_w32(a + 4, 72u);
    nt_w32(a + 72, 0xFFFFFFFFu);
    for (i = 0; i < 3u; i++) {
        blk = nt_sec(120u) + i * 1024u;
        memset(blk, 0, 1024);
        memcpy(blk, "INDX", 4);
        nt_w64(blk + 16, 2u * i);
        nt_w32(blk + 24, 40u);
        off = 40u;
        for (k = 0; k < 3u && in[i][k]; k++) {
            uint32_t at = off;

            off += nt_index_entry(blk + 24 + off, 9u, i == 0u && k == 0u ? "BBB" : in[i][k], 5u, 0, 0);
            if (strncmp(in[i][k], "ZED", 3) == 0) {
                /* nt_name writes a unit a byte: the last character by hand. */
                nt_w16(blk + 24 + at + 82 + 6, i == 1u ? 0x00DAu : 0x00DBu);
                blk[24 + at + 80] = 4u;
            }
        }
        nt_w16(blk + 24 + off + 8, 16u);
        nt_w32(blk + 24 + off + 12, 2u);
        nt_w32(blk + 28, off + 16u);
        nt_fixup_at(blk, 40u);
    }
    if (nt_again(&fs, &bc, &mnt) != 0) {
        return -2;
    }
    if (vibeos_fs_lookup(&mnt, "/mmm", &node) != 0 || vibeos_fs_lookup(&mnt, "/bbb", &node) != 0 ||
        vibeos_fs_lookup(&mnt, "/First", &node) != 0 || vibeos_fs_lookup(&mnt, "/ttt", &node) != 0 ||
        vibeos_fs_lookup(&mnt, "/zzz", &node) != 0 || vibeos_fs_lookup(&mnt, "/zed\xC3\xBA", &node) != 0) {
        return -3;
    }
    if (vibeos_fs_lookup(&mnt, "/quiet", &node) == 0 || vibeos_fs_lookup(&mnt, "/aaa", &node) == 0 ||
        vibeos_fs_lookup(&mnt, "/firs", &node) == 0 || vibeos_fs_lookup(&mnt, "/zzzz", &node) == 0) {
        return -4;      /* every block was read, or a name not there was found */
    }
    /* Where the order rests on a character past ASCII the volume may order
     * otherwise, so its "not there" is not believed. */
    if (vibeos_fs_lookup(&mnt, "/zed\xC3\xBB", &node) != 0) {
        return -5;
    }
    if (lists_by_position(&mnt, "/") != 0) {
        return -7;      /* three blocks of several entries each */
    }
    /* A block that is not the one its parent named: every block is read. */
    nt_w64(nt_sec(120u) + 1024u + 16u, 4u);
    if (nt_again(&fs, &bc, &mnt) != 0 || vibeos_fs_lookup(&mnt, "/ttt", &node) != 0 ||
        vibeos_fs_lookup(&mnt, "/quiet", &node) != 0) {
        return -6;
    }
    return 0;
}

/* M-246: 16 KiB clusters, said both ways the boot sector can say it. The
 * table is cluster 1, BIG.BIN clusters 2 and 3, and the root's index blocks -
 * 1 KiB each - share cluster 4, sixteen to it. */
static int test_ntfs_large_clusters(void) {
    vibeos_ntfs_t fs;
    vibeos_blockcache_t bc;
    vibeos_blockdev_t dev;
    vibeos_fsmount_t mnt;
    vibeos_fs_node_t node;
    static uint8_t table[24u * VIBEOS_BLOCK_SIZE];
    static uint8_t buf[20000];
    char name[64];
    uint8_t *a, *blk, *rec;
    uint32_t i, pass, off;

    if (nt_mount(&fs, &bc, &dev) != 0) {
        return -1;
    }
    for (pass = 0; pass < 2u; pass++) {
        nt_build();
        a = nt_record(0) + 64;
        a[65] = 1u;
        a[66] = 1u;
        nt_w64(a + 0x30, 16384u);
        nt_w64(a + 0x38, 16384u);
        a = nt_record(7) + 64;
        nt_w64(a + 0x30, 32768u);
        nt_w64(a + 0x38, 32768u);
        a[64] = 0x11u; a[65] = 2u; a[66] = 2u; a[67] = 0u;
        /* The root keeps its entries and gains an allocation of three blocks,
         * the second of them unused. */
        a = nt_record(5) + 64;
        nt_w32(a + 32 + 8, 1024u);
        off = nt_r32(a + 4);
        off = (off + 7u) & ~7u;
        nt_w32(a + 4, off);
        a += off;
        memset(a, 0, 80);
        nt_w32(a, 0xA0u);
        a[8] = 1u;
        nt_w16(a + 0x20, 64u);
        nt_w64(a + 0x30, 3072u);
        nt_w64(a + 0x38, 3072u);
        a[64] = 0x11u; a[65] = 1u; a[66] = 4u; a[67] = 0u;
        nt_w32(a + 4, 72u);
        nt_w32(a + 72, 0xFFFFFFFFu);
        memcpy(table, nt_sec(NT_MFT_LCN), sizeof(table));
        memset(nt_sec(NT_MFT_LCN), 0, sizeof(table));
        memcpy(nt_sec(32u), table, sizeof(table));
        nt_sec(0)[13] = pass == 0u ? 32u : 0xFBu;     /* 2^5 */
        nt_w64(nt_sec(0) + 0x30, 1u);
        for (i = 0; i < 32768u; i++) {
            nt_sec(64u)[i] = (uint8_t)(i * 7u + (i >> 8));
        }
        for (i = 0; i < 4u; i += 2u) {                /* blocks 0 and 2; and a 4th past the end */
            blk = nt_sec(128u) + i * 1024u;
            memcpy(blk, "INDX", 4);
            nt_w32(blk + 24, 40u);
            off = 40u;
            off += nt_index_entry(blk + 24 + off, 9u, i == 0u ? "FIRST" : "THIRD", 5u, 0, 0);
            nt_w16(blk + 24 + off + 8, 16u);
            nt_w32(blk + 24 + off + 12, 2u);
            nt_w32(blk + 28, off + 16u);
            nt_fixup_at(blk, 40u);
        }
        memcpy(nt_sec(128u) + 3072u, nt_sec(128u), 1024u);
        if (nt_again(&fs, &bc, &mnt) != 0 || fs.cluster_bytes != 16384u) {
            return -2;
        }
        if (vibeos_fs_lookup(&mnt, "/third", &node) != 0 || node.size != 5u ||
            vibeos_fs_lookup(&mnt, "/first", &node) != 0) {
            return -3;
        }
        /* Three in the root, FIRST, THIRD, and the block past the end is not
         * the directory's. */
        if (vibeos_fs_list(&mnt, "/", 4, name, sizeof(name), 0, 0) != 0 ||
            strcmp(name, "THIRD") != 0 ||
            vibeos_fs_list(&mnt, "/", 5, name, sizeof(name), 0, 0) == 0 || lists_by_position(&mnt, "/") != 0) {
            return -4;
        }
        /* The third block freed: its entries are there still, and the
         * directory's bitmap, in the record or on a cluster, does not count it. */
        rec = nt_sec(32u) + (nt_record(5) - nt_sec(NT_MFT_LCN));
        for (a = rec + 64; nt_r32(a) != 0xA0u; a += nt_r32(a + 4)) {
            if (nt_r32(a + 4) == 0u || a > rec + NT_RECORD) {
                return -8;
            }
        }
        a += 72;
        if (a < rec + 512 && a + 80 > rec + 510) {
            return -9;      /* on the sector's fixup */
        }
        for (off = 5u;; off = 1u) {
            memset(a, 0, 72);
            nt_w32(a, 0xB0u);
            nt_w32(a + 4, pass == 0u ? 32u : 72u);
            if (pass == 0u) {
                nt_w32(a + 0x10, 8u);
                nt_w16(a + 0x14, 24u);
                a[24] = (uint8_t)off;
            } else {
                a[8] = 1u;
                nt_w16(a + 0x20, 64u);
                nt_w64(a + 0x30, 8u);
                nt_w64(a + 0x38, 8u);
                a[64] = 0x11u; a[65] = 1u; a[66] = 5u; a[67] = 0u;
                nt_sec(160u)[0] = (uint8_t)off;
            }
            nt_w32(a + nt_r32(a + 4), 0xFFFFFFFFu);
            if (nt_again(&fs, &bc, &mnt) != 0 || vibeos_fs_lookup(&mnt, "/first", &node) != 0 ||
                (vibeos_fs_lookup(&mnt, "/third", &node) == 0) != (off == 5u)) {
                return -7;
            }
            if (off == 1u) {
                break;
            }
        }
        /* From inside a sector, across the clusters' border, to inside another. */
        if (vibeos_fs_lookup(&mnt, "/big.bin", &node) != 0 ||
            vibeos_fs_read_at(&mnt, &node, 5003u, buf, sizeof(buf)) != (long)sizeof(buf)) {
            return -5;
        }
        for (i = 0; i < sizeof(buf); i++) {
            uint32_t at = 5003u + i;

            if (buf[i] != (uint8_t)(at * 7u + (at >> 8))) {
                return -6;
            }
        }
    }
    return 0;
}

static int test_ntfs_refusals(void) {
    vibeos_ntfs_t fs;
    vibeos_blockcache_t bc;
    vibeos_blockdev_t dev;
    vibeos_fsmount_t mnt;
    vibeos_fs_node_t node;
    uint8_t buf[VIBEOS_BLOCK_SIZE * 4u];

    if (nt_mount(&fs, &bc, &dev) != 0) {
        return -1;
    }
    /* Not NTFS. */
    nt_sec(0)[5] = 'X';
    vibeos_blockcache_invalidate(&bc);
    if (vibeos_ntfs_mount(&fs, &bc, 0) == 0) {
        return -1;
    }

    /* A sector size the block cache cannot serve. */
    nt_build();
    nt_w16(nt_sec(0) + 11, 4096u);
    vibeos_blockcache_invalidate(&bc);
    if (vibeos_ntfs_mount(&fs, &bc, 0) == 0) {
        return -1;
    }

    /* A record size out of range. */
    nt_build();
    nt_sec(0)[0x40] = (uint8_t)(int8_t)(-40);
    vibeos_blockcache_invalidate(&bc);
    if (vibeos_ntfs_mount(&fs, &bc, 0) == 0) {
        return -1;
    }

    /* A torn record: one sector of it carries a different sequence number, so
     * it was not written with the rest and its contents cannot be trusted. */
    nt_build();
    vibeos_blockcache_invalidate(&bc);
    if (vibeos_ntfs_mount(&fs, &bc, 0) != 0 ||
        vibeos_fs_mount(&mnt, vibeos_ntfs_ops(), &fs, "ntfs") != 0) {
        return -1;
    }
    nt_w16(nt_record(6) + 2u * VIBEOS_BLOCK_SIZE - 2u, 0x1234u);
    vibeos_blockcache_invalidate(&bc);
    if (vibeos_fs_lookup(&mnt, "/resident.txt", &node) == 0) {
        return -1;
    }

    /* A record that is not a record. Without the magic check the fixups are
     * applied to whatever those bytes are and the result is decoded as a file. */
    nt_build();
    vibeos_blockcache_invalidate(&bc);
    if (vibeos_ntfs_mount(&fs, &bc, 0) != 0 ||
        vibeos_fs_mount(&mnt, vibeos_ntfs_ops(), &fs, "ntfs") != 0) {
        return -1;
    }
    memcpy(nt_record(6), "XXXX", 4);
    vibeos_blockcache_invalidate(&bc);
    if (vibeos_fs_lookup(&mnt, "/resident.txt", &node) == 0) {
        return -1;
    }

    /* ---- an attribute whose own fields do not fit inside it ---------------
     *
     * From an external security review. ntfs_find_attr bounds an attribute's
     * total length inside the record and nothing more; every field *inside* the
     * attribute came off the volume and was used as it arrived.
     *
     * The resident read path copies from `rec` - a four-kilobyte buffer on the
     * kernel stack - into the buffer a user read() supplied, so a resident
     * length chosen by the volume chose how much kernel stack to hand to an
     * unprivileged process. And storage.c tries NTFS during filesystem
     * recognition, so a USB stick is enough to reach it.
     *
     * Record 6 is /resident.txt, and its $DATA attribute starts after the
     * $FILE_NAME one; rather than assume an offset, walk the record the way the
     * driver does. */
    nt_build();
    vibeos_blockcache_invalidate(&bc);
    if (vibeos_ntfs_mount(&fs, &bc, 0) != 0 ||
        vibeos_fs_mount(&mnt, vibeos_ntfs_ops(), &fs, "ntfs") != 0) {
        return -1;
    }
    {
        uint8_t *rec6 = nt_record(6);
        uint32_t off = nt_r16(rec6 + 0x14);
        uint8_t *data = 0;

        while (off + 8u <= NT_RECORD) {
            uint32_t type = nt_r32(rec6 + off);
            uint32_t alen = nt_r32(rec6 + off + 4);
            if (type == 0xFFFFFFFFu || alen < 8u || off + alen > NT_RECORD) {
                break;
            }
            if (type == 0x80u) {          /* $DATA */
                data = rec6 + off;
                break;
            }
            off += alen;
        }
        if (!data) {
            return -1;                    /* the fixture changed shape */
        }

        /* A resident value that claims to be far longer than the attribute
         * holding it. Before the fix this became a read of 4096 bytes of kernel
         * stack into a user buffer; now the attribute is refused, so the file
         * has no readable length and the read yields nothing. */
        nt_w32(data + 0x10, 4096u);
        vibeos_blockcache_invalidate(&bc);
        if (vibeos_fs_lookup(&mnt, "/resident.txt", &node) == 0 && node.size != 0u) {
            return -1;
        }
        if (vibeos_fs_read_at(&mnt, &node, 0, buf, sizeof(buf)) > 0) {
            return -1;
        }

        /* A value offset pointing outside the attribute. */
        nt_build();
        vibeos_blockcache_invalidate(&bc);
        rec6 = nt_record(6);
        nt_w16(data + 0x14, 0xFFFFu);
        vibeos_blockcache_invalidate(&bc);
        /* Asserted the way the case above is, and the first version of these
         * two was not: it read "if the lookup succeeded AND the read returned
         * something", which passes silently whenever the lookup fails for an
         * unrelated reason. Removing the bound under test left both cases
         * green - which is how a test comes to assert nothing at all. */
        if (vibeos_fs_lookup(&mnt, "/resident.txt", &node) == 0 &&
            node.size != 0u) {
            return -1;
        }

        /* A value offset inside the attribute header, which would let the value
         * overlap the fields describing it. */
        nt_build();
        vibeos_blockcache_invalidate(&bc);
        nt_w16(data + 0x14, 4u);
        vibeos_blockcache_invalidate(&bc);
        /* Asserted the way the case above is, and the first version of these
         * two was not: it read "if the lookup succeeded AND the read returned
         * something", which passes silently whenever the lookup fails for an
         * unrelated reason. Removing the bound under test left both cases
         * green - which is how a test comes to assert nothing at all. */
        if (vibeos_fs_lookup(&mnt, "/resident.txt", &node) == 0 &&
            node.size != 0u) {
            return -1;
        }
    }

    /* ---- a run-list offset past the attribute ----------------------------
     *
     * runs_len was computed as (attribute length - run-list offset) with no
     * check that the offset was inside the attribute. Unsigned, so an offset
     * past the end wrapped to a run list of nearly four gigabytes, walked out
     * of a 4 KiB stack buffer. BIG.BIN is the non-resident file. */
    nt_build();
    vibeos_blockcache_invalidate(&bc);
    {
        uint8_t *rec7 = nt_record(7);
        uint32_t off = nt_r16(rec7 + 0x14);
        uint8_t *data = 0;

        while (off + 8u <= NT_RECORD) {
            uint32_t type = nt_r32(rec7 + off);
            uint32_t alen = nt_r32(rec7 + off + 4);
            if (type == 0xFFFFFFFFu || alen < 8u || off + alen > NT_RECORD) {
                break;
            }
            if (type == 0x80u) {
                data = rec7 + off;
                break;
            }
            off += alen;
        }
        if (data && data[8] != 0u) {
            uint32_t alen = nt_r32(data + 4);
            nt_w16(data + 0x20, (uint16_t)(alen + 16u));
            vibeos_blockcache_invalidate(&bc);
            if (vibeos_fs_lookup(&mnt, "BIG.BIN", &node) == 0 &&
                node.size != 0u) {
                return -1;
            }
        }
    }

    return 0;
}

/* ---------------------------------------------------------------- journal --
 * The claim being tested is not "the journal writes a journal", it is that a
 * machine losing power part way through an update comes back holding either
 * the old contents or the new ones, and never a mixture. So the device below
 * can be told to stop accepting writes after exactly N of them, and the test
 * walks N across every write the transaction performs.
 */

#define JT_SECTORS 64u
#define JT_JOURNAL_BASE 32u
#define JT_JOURNAL_BLOCKS 8u
#define JT_TARGETS 3u

/* A drive with a volatile cache of its own, which is what real ones have.
 * A write is acknowledged immediately but sits in `pending` until a flush;
 * only then does it reach `platter`, and the flush applies the pending writes
 * in an order the test chooses rather than the order they were issued. That
 * second part matters more than it looks: a journal that survives a power cut
 * only because the cache happened to write its blocks in a helpful order has
 * not been shown to survive anything. */
#define JT_PENDING_MAX 32u

static uint8_t g_jt_platter[JT_SECTORS][VIBEOS_BLOCK_SIZE];
static uint64_t g_jt_pending_lba[JT_PENDING_MAX];
static uint8_t g_jt_pending_data[JT_PENDING_MAX][VIBEOS_BLOCK_SIZE];
static uint32_t g_jt_pending;
static uint32_t g_jt_landed;      /* writes that reached the platter */
static uint32_t g_jt_power_off;   /* let this many land, then the power goes */
static uint32_t g_jt_order;       /* which flush order to use */

static int jt_read(void *ctx, uint64_t lba, void *buf)
{
    uint32_t i;

    (void)ctx;
    if (lba >= JT_SECTORS) {
        return -1;
    }
    /* The drive answers from its own cache, so a block written but not yet
     * flushed still reads back as the new contents. */
    for (i = g_jt_pending; i > 0u; i--) {
        if (g_jt_pending_lba[i - 1u] == lba) {
            memcpy(buf, g_jt_pending_data[i - 1u], VIBEOS_BLOCK_SIZE);
            return 0;
        }
    }
    memcpy(buf, g_jt_platter[lba], VIBEOS_BLOCK_SIZE);
    return 0;
}

static int jt_write(void *ctx, uint64_t lba, const void *buf)
{
    (void)ctx;
    if (lba >= JT_SECTORS || g_jt_pending >= JT_PENDING_MAX) {
        return -1;
    }
    g_jt_pending_lba[g_jt_pending] = lba;
    memcpy(g_jt_pending_data[g_jt_pending], buf, VIBEOS_BLOCK_SIZE);
    g_jt_pending++;
    return 0;
}

static int jt_flush(void *ctx)
{
    uint32_t n = g_jt_pending;
    uint32_t k;

    (void)ctx;
    for (k = 0; k < n; k++) {
        /* The loop condition already established that n is not zero. */
        uint32_t i = (k + g_jt_order) % n;

        if (g_jt_landed >= g_jt_power_off) {
            /* The power went during the flush. Whatever has not landed is
             * gone, and so is everything the drive still held. */
            g_jt_pending = 0;
            return -1;
        }
        memcpy(g_jt_platter[g_jt_pending_lba[i]], g_jt_pending_data[i],
               VIBEOS_BLOCK_SIZE);
        g_jt_landed++;
    }
    g_jt_pending = 0;
    return 0;
}

/* The lights come back: the drive's cache did not survive. */
static void jt_power_restore(void)
{
    g_jt_pending = 0;
    g_jt_power_off = 0xFFFFFFFFu;
}

static const uint64_t g_jt_target_lba[JT_TARGETS] = { 4u, 9u, 17u };

/* The volume starts with 'O' in every target and the transaction puts 'N'
 * there. Two states are acceptable afterwards and nothing else is. */
static void jt_reset(void)
{
    uint32_t i;

    memset(g_jt_platter, 0, sizeof(g_jt_platter));
    for (i = 0; i < JT_TARGETS; i++) {
        memset(g_jt_platter[g_jt_target_lba[i]], 'O', VIBEOS_BLOCK_SIZE);
    }
    g_jt_pending = 0;
    g_jt_landed = 0;
    g_jt_power_off = 0xFFFFFFFFu;
}

static void jt_attach(vibeos_blockdev_t *dev, vibeos_blockcache_t *bc,
                      vibeos_block_slot_t *slots, uint8_t *storage,
                      uint32_t slot_count)
{
    uint32_t i;

    memset(dev, 0, sizeof(*dev));
    dev->read = jt_read;
    dev->write = jt_write;
    dev->flush = jt_flush;
    dev->ctx = 0;
    dev->sectors = JT_SECTORS;
    for (i = 0; i < slot_count; i++) {
        slots[i].data = storage + (size_t)i * VIBEOS_BLOCK_SIZE;
    }
    vibeos_blockcache_init(bc, dev, slots, slot_count);
}

/* 0 = all targets old, 1 = all targets new, -1 = a mixture, which is the
 * failure this whole layer exists to prevent. */
static int jt_volume_state(void)
{
    uint32_t i;
    uint32_t j;
    int old_count = 0;
    int new_count = 0;

    for (i = 0; i < JT_TARGETS; i++) {
        const uint8_t *b = g_jt_platter[g_jt_target_lba[i]];
        int all_old = 1;
        int all_new = 1;

        for (j = 0; j < VIBEOS_BLOCK_SIZE; j++) {
            if (b[j] != 'O') {
                all_old = 0;
            }
            if (b[j] != 'N') {
                all_new = 0;
            }
        }
        if (all_old) {
            old_count++;
        } else if (all_new) {
            new_count++;
        } else {
            return -1;   /* one block half updated */
        }
    }
    if (old_count == (int)JT_TARGETS) {
        return 0;
    }
    if (new_count == (int)JT_TARGETS) {
        return 1;
    }
    return -1;
}

static int jt_run_transaction_on(const uint64_t *lbas)
{
    vibeos_blockdev_t dev;
    vibeos_blockcache_t bc;
    vibeos_block_slot_t slots[8];
    static uint8_t storage[8][VIBEOS_BLOCK_SIZE];
    vibeos_journal_t j;
    uint64_t targets[JT_JOURNAL_BLOCKS];
    static uint8_t staging[JT_JOURNAL_BLOCKS][VIBEOS_BLOCK_SIZE];
    uint8_t block[VIBEOS_BLOCK_SIZE];
    uint32_t i;

    jt_attach(&dev, &bc, slots, &storage[0][0], 8u);
    if (vibeos_journal_init(&j, &bc, JT_JOURNAL_BASE, JT_JOURNAL_BLOCKS,
                            targets, &staging[0][0]) != 0) {
        return -1;
    }
    if (vibeos_journal_begin(&j) != 0) {
        return -1;
    }
    memset(block, 'N', sizeof(block));
    for (i = 0; i < JT_TARGETS; i++) {
        if (vibeos_journal_stage(&j, lbas[i], block) != 0) {
            return -1;
        }
    }
    return vibeos_journal_commit(&j);
}

static int jt_run_transaction(void)
{
    return jt_run_transaction_on(g_jt_target_lba);
}

/* Mount after the lights come back: recovery decides what the volume holds. */
static int jt_recover(void)
{
    vibeos_blockdev_t dev;
    vibeos_blockcache_t bc;
    vibeos_block_slot_t slots[8];
    static uint8_t storage[8][VIBEOS_BLOCK_SIZE];
    vibeos_journal_t j;
    uint64_t targets[JT_JOURNAL_BLOCKS];
    static uint8_t staging[JT_JOURNAL_BLOCKS][VIBEOS_BLOCK_SIZE];

    jt_attach(&dev, &bc, slots, &storage[0][0], 8u);
    return vibeos_journal_init(&j, &bc, JT_JOURNAL_BASE, JT_JOURNAL_BLOCKS,
                               targets, &staging[0][0]);
}

static int test_journal_commit(void)
{
    jt_reset();
    if (jt_run_transaction() != 0) {
        return -1;
    }
    if (jt_volume_state() != 1) {
        return -1;
    }
    /* The region must not still claim a transaction is in flight, or every
     * later mount would replay this one over whatever came after it. */
    if (g_jt_platter[JT_JOURNAL_BASE][0] != 0u) {
        return -1;
    }
    return 0;
}

static int test_journal_power_cut(void)
{
    uint32_t total;
    uint32_t cut;
    uint32_t order;
    int saw_old = 0;
    int saw_new = 0;

    /* How many blocks a clean transaction lands. Cutting the power at each of
     * them in turn, under each flush order, is the sweep. */
    jt_reset();
    if (jt_run_transaction() != 0) {
        return -1;
    }
    total = g_jt_landed;
    if (total < 4u) {
        return -1;   /* too few to be exercising the phases at all */
    }

    for (order = 0; order < 6u; order++) {
        for (cut = 0; cut <= total; cut++) {
            int state;

            jt_reset();
            g_jt_order = order;
            g_jt_power_off = cut;
            (void)jt_run_transaction();   /* expected to fail for most cuts */

            jt_power_restore();
            if (jt_recover() != 0) {
                return -1;
            }

            state = jt_volume_state();
            if (state < 0) {
                return -1;   /* a mixture: the property is broken */
            }
            if (state == 0) {
                saw_old = 1;
            } else {
                saw_new = 1;
            }

            /* Recovery must also leave the region retired, so that mounting
             * twice does not replay a transaction already checkpointed. */
            if (g_jt_platter[JT_JOURNAL_BASE][0] != 0u) {
                return -1;
            }
            /* And a second mount must not change its mind. */
            if (jt_recover() != 0 || jt_volume_state() != state) {
                return -1;
            }
        }
    }
    g_jt_order = 0;

    /* If every cut produced the same answer the sweep proved nothing about
     * the commit point - either it never got far enough to commit, or it
     * committed before writing anything. */
    if (!saw_old || !saw_new) {
        return -1;
    }
    return 0;
}

/* A commit record left behind by an earlier transaction, sitting where the
 * current one's would go. Its data happens to match, so only the sequence
 * number distinguishes it - and the transaction it belongs to is finished,
 * which makes replaying it a change nobody asked for. */
static int test_journal_stale_commit(void)
{
    static const uint64_t others[JT_TARGETS] = { 5u, 11u, 19u };
    uint8_t old_commit[VIBEOS_BLOCK_SIZE];
    uint32_t cut;
    uint32_t i;
    int staged = 0;

    jt_reset();
    if (jt_run_transaction() != 0) {
        return -1;
    }
    /* Keep the finished transaction's commit record. Retiring the region only
     * clears the descriptor, so on a real volume this block is still lying
     * there when the next transaction writes its own descriptor over the old
     * one - and it carries the same sequence number, because the counter
     * restarts at every mount. */
    memcpy(old_commit, g_jt_platter[JT_JOURNAL_BASE + 1u + JT_TARGETS],
           VIBEOS_BLOCK_SIZE);

    /* A second transaction, over different blocks with identical contents, cut
     * after its descriptor and data are durable but before its own commit
     * record lands. */
    for (cut = 1u; cut < 24u; cut++) {
        jt_power_restore();
        g_jt_landed = 0;
        memset(g_jt_platter[JT_JOURNAL_BASE], 0, VIBEOS_BLOCK_SIZE);
        memcpy(g_jt_platter[JT_JOURNAL_BASE + 1u + JT_TARGETS], old_commit,
               VIBEOS_BLOCK_SIZE);
        for (i = 0; i < JT_TARGETS; i++) {
            memset(g_jt_platter[others[i]], 'O', VIBEOS_BLOCK_SIZE);
        }

        g_jt_power_off = cut;
        (void)jt_run_transaction_on(others);
        jt_power_restore();

        if (g_jt_platter[JT_JOURNAL_BASE][0] == 0x56u &&
            g_jt_platter[JT_JOURNAL_BASE + 1u + JT_TARGETS][0] == 0x56u &&
            g_jt_platter[others[0]][0] == 'O') {
            staged = 1;
            break;
        }
    }
    if (!staged) {
        return -1;   /* never reached the state this test is about */
    }

    if (jt_recover() != 0) {
        return -1;
    }
    for (i = 0; i < JT_TARGETS; i++) {
        if (g_jt_platter[others[i]][0] != 'O') {
            return -1;   /* an uncommitted transaction was replayed */
        }
    }
    return 0;
}

/* A commit record whose every field is right except the four bytes that say
 * it is one. The region is reused by transactions of different sizes, so the
 * block a short transaction's commit record lands on is where a longer one
 * kept file data - and that data must not be mistaken for a commit. */
static int test_journal_commit_magic(void)
{
    uint8_t good_commit[VIBEOS_BLOCK_SIZE];
    uint32_t cut;
    uint32_t i;
    int staged = 0;

    /* A transaction that runs to the end produces the commit record belonging
     * to this exact descriptor; keep it. */
    jt_reset();
    if (jt_run_transaction() != 0) {
        return -1;
    }
    memcpy(good_commit, g_jt_platter[JT_JOURNAL_BASE + 1u + JT_TARGETS],
           VIBEOS_BLOCK_SIZE);

    /* Now stop the same transaction before its commit record lands. */
    for (cut = 1u; cut < 24u; cut++) {
        jt_reset();
        g_jt_power_off = cut;
        (void)jt_run_transaction();
        jt_power_restore();
        /* The descriptor and every staged block must be on the platter, so
         * that nothing but the commit record is missing - otherwise the
         * checksum would be what rejects the transaction and this test would
         * be about the checksum instead. */
        if (g_jt_platter[JT_JOURNAL_BASE][0] == 0x56u &&
            jt_volume_state() == 0) {
            int complete = 1;

            for (i = 0; i < JT_TARGETS; i++) {
                if (g_jt_platter[JT_JOURNAL_BASE + 1u + i][0] != 'N') {
                    complete = 0;
                }
            }
            if (complete) {
                staged = 1;
                break;
            }
        }
    }
    if (!staged) {
        return -1;
    }

    memcpy(g_jt_platter[JT_JOURNAL_BASE + 1u + JT_TARGETS], good_commit,
           VIBEOS_BLOCK_SIZE);
    g_jt_platter[JT_JOURNAL_BASE + 1u + JT_TARGETS][0] ^= 0xFFu;

    if (jt_recover() != 0) {
        return -1;
    }
    for (i = 0; i < JT_TARGETS; i++) {
        if (g_jt_platter[g_jt_target_lba[i]][0] != 'O') {
            return -1;   /* replayed a transaction that never committed */
        }
    }
    return 0;
}

/* A descriptor claiming more targets than the region could ever hold. It was
 * never committed, so the only correct response is to drop it - but a reader
 * that believes the count walks off the end of the region first. */
static int test_journal_absurd_count(void)
{
    uint8_t desc[VIBEOS_BLOCK_SIZE];

    jt_reset();
    memset(desc, 0, sizeof(desc));
    desc[0] = 0x56u; desc[1] = 0x42u; desc[2] = 0x4Au; desc[3] = 0x31u;
    desc[4] = 0xFFu; desc[5] = 0xFFu;   /* count far beyond the region */
    memcpy(g_jt_platter[JT_JOURNAL_BASE], desc, sizeof(desc));

    if (jt_recover() != 0) {
        return -1;
    }
    if (jt_volume_state() != 0) {
        return -1;
    }
    if (g_jt_platter[JT_JOURNAL_BASE][0] != 0u) {
        return -1;   /* the bad descriptor is still there for the next mount */
    }
    return 0;
}

static int test_journal_refusals(void)
{
    vibeos_blockdev_t dev;
    vibeos_blockcache_t bc;
    vibeos_block_slot_t slots[8];
    static uint8_t storage[8][VIBEOS_BLOCK_SIZE];
    vibeos_journal_t j;
    uint64_t targets[JT_JOURNAL_BLOCKS];
    static uint8_t staging[JT_JOURNAL_BLOCKS][VIBEOS_BLOCK_SIZE];
    uint8_t block[VIBEOS_BLOCK_SIZE];
    uint32_t i;

    jt_reset();
    jt_attach(&dev, &bc, slots, &storage[0][0], 8u);

    /* A region with no room for a single target is not a small journal, it is
     * an unusable one. */
    if (vibeos_journal_init(&j, &bc, JT_JOURNAL_BASE, 2u, targets,
                            &staging[0][0]) == 0) {
        return -1;
    }
    if (vibeos_journal_init(&j, &bc, JT_JOURNAL_BASE, JT_JOURNAL_BLOCKS,
                            targets, &staging[0][0]) != 0) {
        return -1;
    }
    /* Staging outside a transaction has nowhere to go. */
    memset(block, 'N', sizeof(block));
    if (vibeos_journal_stage(&j, 4u, block) == 0) {
        return -1;
    }
    if (vibeos_journal_commit(&j) == 0) {
        return -1;
    }
    if (vibeos_journal_begin(&j) != 0 || vibeos_journal_begin(&j) == 0) {
        return -1;
    }
    /* More targets than the region holds must be refused while nothing has
     * been written, not discovered half way through the commit. */
    for (i = 0; i < j.max_targets; i++) {
        if (vibeos_journal_stage(&j, 100u + i, block) != 0) {
            return -1;
        }
    }
    if (vibeos_journal_stage(&j, 999u, block) == 0) {
        return -1;
    }
    /* Re-staging one that is already there is not a new target, so it must
     * still be accepted at the limit. */
    if (vibeos_journal_stage(&j, 100u, block) != 0) {
        return -1;
    }
    vibeos_journal_abort(&j);
    if (jt_volume_state() != 0) {
        return -1;   /* an aborted transaction touched the volume */
    }

    /* A commit record whose data no longer matches it. Stop the machine at
     * the first cut that leaves a committed transaction not yet checkpointed,
     * then damage a block inside the region. Recovery must discard the whole
     * transaction rather than checkpoint bytes it cannot vouch for. */
    for (i = 0; i < 64u; i++) {
        jt_reset();
        jt_power_restore();
        g_jt_power_off = i;
        (void)jt_run_transaction();
        jt_power_restore();
        if (g_jt_platter[JT_JOURNAL_BASE][0] == 0x56u &&
            g_jt_platter[JT_JOURNAL_BASE + 1u + JT_TARGETS][0] == 0x56u &&
            jt_volume_state() == 0) {
            break;
        }
    }
    if (i == 64u) {
        return -1;   /* no such moment: the sweep below would prove nothing */
    }
    g_jt_platter[JT_JOURNAL_BASE + 1u][7] ^= 0xFFu;
    jt_power_restore();
    if (jt_recover() != 0) {
        return -1;
    }
    if (jt_volume_state() != 0) {
        return -1;   /* damaged data was checkpointed anyway */
    }
    return 0;
}

/* ---------------------------------------------------------------- storage --
 * Bring-up: the step that takes a disk and produces something mounted. Every
 * piece under it was already tested; what was never tested is that they join
 * up, because until now nothing joined them.
 *
 * The interesting claim is not "an ext2 partition mounts as ext2" but that the
 * three drivers which did *not* recognise it stayed quiet. Probing is only
 * safe if refusing is reliable, so a volume claimed by the wrong driver is the
 * failure this checks for by name.
 */

#define ST_PART_LBA 64u
#define ST_SECTORS (ST_PART_LBA + (uint64_t)E2_BLOCKS * (E2_BLOCK / VIBEOS_BLOCK_SIZE))

static int g_st_partitioned;   /* serve an MBR at sector 0 */
static int g_st_garbage;       /* serve a disk with no filesystem on it */

static int st_dev_read(void *ctx, uint64_t lba, void *buf)
{
    (void)ctx;
    if (lba >= ST_SECTORS) {
        return -1;
    }
    memset(buf, 0, VIBEOS_BLOCK_SIZE);

    if (g_st_garbage) {
        /* Not zeroes: a driver that reads a zeroed field as "absent" would be
         * let off by an empty disk. This is plausible-looking rubbish. */
        memset(buf, 0x5A, VIBEOS_BLOCK_SIZE);
        return 0;
    }

    if (g_st_partitioned) {
        if (lba == 0) {
            uint8_t *pe = (uint8_t *)buf + 446;

            pe[0] = 0x00;          /* not bootable          */
            pe[4] = 0x83;          /* Linux                 */
            pe[8] = (uint8_t)ST_PART_LBA;
            pe[12] = (uint8_t)(E2_BLOCKS * (E2_BLOCK / VIBEOS_BLOCK_SIZE));
            ((uint8_t *)buf)[510] = 0x55;
            ((uint8_t *)buf)[511] = 0xAA;
            return 0;
        }
        if (lba < ST_PART_LBA) {
            return 0;   /* the gap before the partition */
        }
        memcpy(buf, g_e2 + (lba - ST_PART_LBA) * VIBEOS_BLOCK_SIZE,
               VIBEOS_BLOCK_SIZE);
        return 0;
    }

    /* Unpartitioned: the filesystem starts at sector zero. */
    if (lba >= (uint64_t)E2_BLOCKS * (E2_BLOCK / VIBEOS_BLOCK_SIZE)) {
        return 0;
    }
    memcpy(buf, g_e2 + lba * VIBEOS_BLOCK_SIZE, VIBEOS_BLOCK_SIZE);
    return 0;
}

/* The four filesystems in kernel/fs/ declare themselves (VIBEOS_FS_DRIVER);
 * the kernel collects them from a linker section, which a host test does not
 * walk - so a test registers them, as the arch layer would. */
const vibeos_fs_driver_t *vibeos_ext2_fs_driver(void);
const vibeos_fs_driver_t *vibeos_ntfs_fs_driver(void);
const vibeos_fs_driver_t *vibeos_exfat_fs_driver(void);
const vibeos_fs_driver_t *vibeos_iso9660_fs_driver(void);

static void st_register_filesystems(void)
{
    vibeos_storage_reset_drivers();
    (void)vibeos_storage_register(vibeos_ext2_fs_driver());
    (void)vibeos_storage_register(vibeos_ntfs_fs_driver());
    (void)vibeos_storage_register(vibeos_exfat_fs_driver());
    (void)vibeos_storage_register(vibeos_iso9660_fs_driver());
}

static int st_scan(vibeos_storage_t *st, vibeos_blockcache_t *bc,
                   vibeos_blockdev_t *dev, vibeos_block_slot_t *slots,
                   uint8_t *storage, uint32_t slot_count)
{
    uint32_t i;

    e2_build();
    memset(dev, 0, sizeof(*dev));
    dev->read = st_dev_read;
    dev->sectors = ST_SECTORS;
    for (i = 0; i < slot_count; i++) {
        slots[i].data = storage + (size_t)i * VIBEOS_BLOCK_SIZE;
    }
    if (vibeos_blockcache_init(bc, dev, slots, slot_count) != 0) {
        return -1;
    }
    return vibeos_storage_scan(st, bc, ST_SECTORS);
}

static int st_scan_filesystems(vibeos_storage_t *st, vibeos_blockcache_t *bc,
                               vibeos_blockdev_t *dev, vibeos_block_slot_t *slots,
                               uint8_t *storage, uint32_t slot_count)
{
    st_register_filesystems();
    return st_scan(st, bc, dev, slots, storage, slot_count);
}

/* The storage driver table (C7): what the boot volume and the formatting
 * exercise ask for by name, and what the arch layer fills from a linker
 * section. A driver the scan could not call is refused whole. */
static int st_reg_probe(vibeos_blockcache_t *c, uint64_t l) { (void)c; (void)l; return -1; }
static int st_reg_mount(vibeos_fsmount_t *o, vibeos_blockcache_t *c, uint64_t l,
                        uint64_t n, void *st)
{
    (void)o; (void)c; (void)l; (void)n; (void)st;
    return -1;
}

/* A driver that claims anything - for asking which of two is asked first. */
static int st_claim_mount(vibeos_fsmount_t *o, vibeos_blockcache_t *c, uint64_t l,
                          uint64_t n, void *st)
{
    (void)o; (void)c; (void)l; (void)n; (void)st;
    return 0;
}

static int test_storage_driver_registry(void)
{
    static const vibeos_fs_driver_t fat = { "fat", st_reg_probe, st_reg_mount, 0 };
    static const vibeos_fs_driver_t fatx = { "fatx", st_reg_probe, st_reg_mount, 0 };
    static const vibeos_fs_driver_t no_mount = { "nomount", st_reg_probe, 0, 0 };
    int ok = 1;

    vibeos_storage_reset_drivers();
    ok &= vibeos_storage_register(&no_mount) == -1;
    ok &= vibeos_storage_driver("nomount") == 0;
    ok &= vibeos_storage_register(&fatx) == 0;
    ok &= vibeos_storage_register(&fat) == 0;
    /* Whole names: "fat" is not a prefix match for "fatx", nor the reverse. */
    ok &= vibeos_storage_driver("fat") == &fat;
    ok &= vibeos_storage_driver("fatx") == &fatx;
    ok &= vibeos_storage_driver("fa") == 0;
    ok &= vibeos_storage_driver("fatxy") == 0;
    ok &= vibeos_storage_driver(0) == 0;
    vibeos_storage_reset_drivers();
    ok &= vibeos_storage_driver("fat") == 0;

    /* The scan's order is each driver's `order`, not the order they were
     * registered in - the linker section they arrive in has none. Registered
     * late-first, the early one must still be asked first: that is what keeps
     * NTFS and exFAT ahead of FAT, whose probe would claim their volumes. */
    {
        static const vibeos_fs_driver_t late = { "late", 0, st_claim_mount, 0, 50u };
        static const vibeos_fs_driver_t early = { "early", 0, st_claim_mount, 0, 10u };
        static vibeos_storage_t st;
        vibeos_blockcache_t bc;
        vibeos_blockdev_t dev;
        vibeos_block_slot_t slots[8];
        static uint8_t mem[8][VIBEOS_BLOCK_SIZE];

        ok &= vibeos_storage_register(&late) == 0;
        ok &= vibeos_storage_register(&early) == 0;
        g_st_partitioned = 0;
        g_st_garbage = 1;
        ok &= st_scan(&st, &bc, &dev, slots, &mem[0][0], 8u) == 0;
        ok &= st.volume_count == 1u && st.volume[0].fs_name != 0 &&
              strcmp(st.volume[0].fs_name, "early") == 0;
        g_st_garbage = 0;
        vibeos_storage_reset_drivers();
    }
    return ok ? 0 : -1;
}

static int test_storage_partitioned(void)
{
    static vibeos_storage_t st;
    vibeos_blockcache_t bc;
    vibeos_blockdev_t dev;
    vibeos_block_slot_t slots[8];
    static uint8_t mem[8][VIBEOS_BLOCK_SIZE];
    vibeos_fsmount_t *root;
    vibeos_fs_node_t node;

    g_st_partitioned = 1;
    g_st_garbage = 0;
    if (st_scan_filesystems(&st, &bc, &dev, slots, &mem[0][0], 8u) != 0) {
        return -1;
    }
    if (st.volume_count != 1u || st.mounted_count != 1u) {
        return -1;
    }
    if (st.volume[0].first_lba != ST_PART_LBA) {
        return -1;
    }
    /* By name: the point is that the other three refused it. */
    if (st.volume[0].fs_name == 0 ||
        strcmp(st.volume[0].fs_name, "ext2") != 0) {
        return -1;
    }
    /* And the mount is usable, not merely reported. A scan that filled in the
     * fields without producing something readable would pass every check
     * above. */
    root = vibeos_storage_first(&st);
    if (root == 0 || vibeos_fs_lookup(root, "/small", &node) != 0) {
        return -1;
    }
    return 0;
}

static int test_storage_unpartitioned(void)
{
    static vibeos_storage_t st;
    vibeos_blockcache_t bc;
    vibeos_blockdev_t dev;
    vibeos_block_slot_t slots[8];
    static uint8_t mem[8][VIBEOS_BLOCK_SIZE];

    /* A bare filesystem from sector zero is ordinary on removable media, so it
     * must not need a partition table to be found. */
    g_st_partitioned = 0;
    g_st_garbage = 0;
    if (st_scan_filesystems(&st, &bc, &dev, slots, &mem[0][0], 8u) != 0) {
        return -1;
    }
    if (st.volume_count != 1u || st.mounted_count != 1u) {
        return -1;
    }
    if (st.volume[0].first_lba != 0u ||
        strcmp(st.volume[0].fs_name, "ext2") != 0) {
        return -1;
    }
    return 0;
}

/* The root by UUID and by nothing else (hierarchy F2 step 2): every refusal,
 * and above all that a UUID nobody has is no root at all rather than whichever
 * ext4 the scan found first. Built on a storage table filled by hand: the
 * decision is the function's, not the scan's. */
static int test_storage_pick_root(void)
{
    static vibeos_storage_t st;
    int ok = 1, why = -1;

    memset(&st, 0, sizeof(st));
    st.volume_count = 3;
    st.volume[0].fs_name = "fat";
    strcpy(st.volume[0].id.uuid, "ABCD-1234");
    st.volume[1].fs_name = "ext4";
    strcpy(st.volume[1].id.uuid, "0b3e9c4a-5d6f-4a1b-9c8d-7e6f5a4b3c2d");
    st.volume[2].fs_name = 0;   /* unmounted: never a root, whatever it says */
    strcpy(st.volume[2].id.uuid, "11111111-2222-3333-4444-555555555555");

    ok &= vibeos_storage_pick_root(&st, "UUID=0b3e9c4a-5d6f-4a1b-9c8d-7e6f5a4b3c2d\n", 42, &why) == 1 &&
          why == VIBEOS_ROOT_FOUND;
    /* blkid prints ext's lower case; somebody typing the file may not */
    ok &= vibeos_storage_pick_root(&st, "UUID=0B3E9C4A-5D6F-4A1B-9C8D-7E6F5A4B3C2D", 41, &why) == 1;
    ok &= vibeos_storage_pick_root(&st, "UUID=ffffffff-5d6f-4a1b-9c8d-7e6f5a4b3c2d\n", 42, &why) == -1 &&
          why == VIBEOS_ROOT_NOT_FOUND;
    ok &= vibeos_storage_pick_root(&st, "UUID=0b3e9c4a-5d6f", 18, &why) == -1 && why == VIBEOS_ROOT_NOT_FOUND;
    ok &= vibeos_storage_pick_root(&st, "UUID=11111111-2222-3333-4444-555555555555", 41, &why) == -1 &&
          why == VIBEOS_ROOT_NOT_FOUND;
    ok &= vibeos_storage_pick_root(&st, 0, -1, &why) == -1 && why == VIBEOS_ROOT_NO_SPEC;
    ok &= vibeos_storage_pick_root(&st, "LABEL=giano-root\n", 17, &why) == -1 && why == VIBEOS_ROOT_BAD_SPEC;
    ok &= vibeos_storage_pick_root(&st, "UUID=\n", 6, &why) == -1 && why == VIBEOS_ROOT_BAD_SPEC;
    ok &= vibeos_storage_pick_root(&st, "UUID=0b3e 9c4a", 14, &why) == -1 && why == VIBEOS_ROOT_BAD_SPEC;
    strcpy(st.volume[0].id.uuid, st.volume[1].id.uuid);   /* a cloned disk */
    ok &= vibeos_storage_pick_root(&st, "UUID=0b3e9c4a-5d6f-4a1b-9c8d-7e6f5a4b3c2d\n", 42, &why) == -1 &&
          why == VIBEOS_ROOT_AMBIGUOUS;
    return ok ? 0 : -1;   /* this file's tests answer 0 for a pass */
}

/* A manifest line by line (hierarchy F2 step 3). Each refusal is a whole
 * refusal: what parsed before the bad line is not kept. */
static int mt_refuses(const char *text, int why, uint32_t line)
{
    static vibeos_mounttab_t t;
    uint32_t bad = 0;
    int got = vibeos_mounttab_parse(text, (long)strlen(text), &t, &bad);
    return got == why && bad == line && t.count == 0u;
}

/* The mode an access list stands for, as Linux writes it: with a mask, the
 * group bits are the mask (posix_acl_equiv_mode / posix_acl_update_mode), on
 * disk too, which is what the ext4 torture compares against. Linux then
 * judges the owning group by group_obj & mask from the list; nothing here
 * judges by the list yet, so the owning group gets the mask (M-154, open
 * with ACL enforcement in the security milestone, E4-011). This pins the
 * mode, so that fixing M-154 in the mode instead of in the check - which was
 * tried, and breaks interchange with Linux - goes red here. */
static void acl_entry(uint8_t *e, uint16_t tag, uint16_t perm, uint32_t id) {
    e[0] = (uint8_t)tag;
    e[1] = (uint8_t)(tag >> 8);
    e[2] = (uint8_t)perm;
    e[3] = (uint8_t)(perm >> 8);
    e[4] = (uint8_t)id;
    e[5] = (uint8_t)(id >> 8);
    e[6] = (uint8_t)(id >> 16);
    e[7] = (uint8_t)(id >> 24);
}

static int test_acl_mode_mask(void) {
    uint8_t v[VIBEOS_ACL_HDR + 5u * VIBEOS_ACL_ENTRY];
    uint32_t perm = 0;

    memset(v, 0, sizeof(v));
    v[0] = (uint8_t)VIBEOS_ACL_VERSION;
    acl_entry(v + 4, VIBEOS_ACL_USER_OBJ, 6, VIBEOS_ACL_UNDEFINED_ID);
    acl_entry(v + 12, VIBEOS_ACL_USER, 6, 1000u);
    acl_entry(v + 20, VIBEOS_ACL_GROUP_OBJ, 4, VIBEOS_ACL_UNDEFINED_ID);
    acl_entry(v + 28, VIBEOS_ACL_MASK, 6, VIBEOS_ACL_UNDEFINED_ID);
    acl_entry(v + 36, VIBEOS_ACL_OTHER, 0, VIBEOS_ACL_UNDEFINED_ID);
    if (vibeos_acl_valid(v, sizeof(v)) != 0) {
        printf("FAIL:acl the test's own list is not valid\n");
        return -1;
    }
    (void)vibeos_acl_mode(v, sizeof(v), &perm);
    if (perm != 0660u) {
        printf("FAIL:acl u:bob:rw g::r-- mask::rw- gave group bits %o, not the mask's 6\n", (perm >> 3) & 7u);
        return -1;
    }
    return 0;
}

static int test_mounttab_parse(void)
{
    static vibeos_mounttab_t t;
    uint32_t bad = 99;
    int ok = 1;
    const char *good = "# written by make-boot-disk\n"
                       "giano-mounts 1\n"
                       "UUID=1A2B-3C4D  /boot/efi vfat rw required   # the ESP\n"
                       "\n"
                       "LABEL=Old\t/data ext2 ro,noexec optional\n"
                       "tmpfs /run tmpfs nosuid,nodev,mode=0755,size=4m required\r\n"
                       "tmpfs /tmp tmpfs defaults,size=512k optional";

    ok &= vibeos_mounttab_parse(good, (long)strlen(good), &t, &bad) == VIBEOS_MOUNTTAB_OK && t.count == 4u;
    ok &= strcmp(t.entry[0].what, "UUID=1A2B-3C4D") == 0 && strcmp(t.entry[0].at, "/boot/efi") == 0 &&
          strcmp(t.entry[0].type, "vfat") == 0 && t.entry[0].required == 1 && t.entry[0].is_volume == 1 &&
          t.entry[0].options == 0u;
    /* A label with a space cannot be written in a field: "LABEL=Old Data" is
     * two fields, and the line is refused rather than read as label "Old". */
    ok &= mt_refuses("giano-mounts 1\nLABEL=Old\tData /data ext2 ro optional\n", VIBEOS_MOUNTTAB_FIELDS, 2u);
    ok &= vibeos_mounttab_parse(good, (long)strlen(good), &t, &bad) == VIBEOS_MOUNTTAB_OK;
    ok &= t.entry[1].options == (VIBEOS_MNT_RO | VIBEOS_MNT_NOEXEC) && t.entry[1].required == 0;
    ok &= t.entry[2].options == (VIBEOS_MNT_NOSUID | VIBEOS_MNT_NODEV) && t.entry[2].mode == 0755u &&
          t.entry[2].size_kib == 4096u && t.entry[2].is_volume == 0;
    ok &= t.entry[3].size_kib == 512u && t.entry[3].mode == 0u;
    ok &= vibeos_mounttab_pages(5u) == 2u && vibeos_mounttab_pages(0xFFFFFFFCu) == 0x3FFFFFFFull &&
          vibeos_mounttab_pages(0xFFFFFFFFu) == 0x40000000ull;
    /* umask= (M-152): a FAT volume's nodes lose these bits. */
    {
        const char *um = "giano-mounts 1\nUUID=1A2B-3C4D /boot/efi vfat rw,umask=0077 required\n";

        ok &= vibeos_mounttab_parse(um, (long)strlen(um), &t, &bad) == VIBEOS_MOUNTTAB_OK &&
              t.entry[0].umask == 077u && t.entry[0].options == 0u;
    }
    ok &= mt_refuses("giano-mounts 1\nUUID=ab /x vfat umask=0778 required\n", VIBEOS_MOUNTTAB_OPTION, 2u);
    ok &= mt_refuses("giano-mounts 1\nUUID=ab /x vfat umask=1777 required\n", VIBEOS_MOUNTTAB_OPTION, 2u);
    ok &= vibeos_mounttab_parse(vibeos_mounttab_default(), (long)strlen(vibeos_mounttab_default()), &t, &bad) ==
              VIBEOS_MOUNTTAB_OK &&
          t.count == 7u;

    ok &= mt_refuses("", VIBEOS_MOUNTTAB_NO_VERSION, 0u);
    ok &= mt_refuses("giano-mounts 2\n", VIBEOS_MOUNTTAB_NO_VERSION, 1u);
    ok &= mt_refuses("tmpfs /tmp tmpfs rw required\n", VIBEOS_MOUNTTAB_NO_VERSION, 1u);
    ok &= mt_refuses("giano-mounts 1\ntmpfs /tmp tmpfs rw required\ntmpfs /tmp tmpfs rw required\n",
                     VIBEOS_MOUNTTAB_DUPLICATE, 3u);
    ok &= mt_refuses("giano-mounts 1\ntmpfs /tmp tmpfs rw\n", VIBEOS_MOUNTTAB_FIELDS, 2u);
    ok &= mt_refuses("giano-mounts 1\ntmpfs /tmp tmpfs noexce required\n", VIBEOS_MOUNTTAB_OPTION, 2u);
    ok &= mt_refuses("giano-mounts 1\ntmpfs /tmp tmpfs rw, required\n", VIBEOS_MOUNTTAB_OPTION, 2u);
    ok &= mt_refuses("giano-mounts 1\ntmpfs /tmp tmpfs mode=0789 required\n", VIBEOS_MOUNTTAB_OPTION, 2u);
    ok &= mt_refuses("giano-mounts 1\ntmpfs /tmp tmpfs size=4g required\n", VIBEOS_MOUNTTAB_OPTION, 2u);
    ok &= mt_refuses("giano-mounts 1\ntmpfs /tmp tmpfs rw requird\n", VIBEOS_MOUNTTAB_POLICY, 2u);
    ok &= mt_refuses("giano-mounts 1\ntmpfs tmp tmpfs rw required\n", VIBEOS_MOUNTTAB_PATH, 2u);
    ok &= mt_refuses("giano-mounts 1\nUUID=ab / ext4 rw required\n", VIBEOS_MOUNTTAB_PATH, 2u);
    ok &= mt_refuses("giano-mounts 1\ntmpfs /tmp/ tmpfs rw required\n", VIBEOS_MOUNTTAB_PATH, 2u);
    ok &= mt_refuses("giano-mounts 1\ntmpfs /a//b tmpfs rw required\n", VIBEOS_MOUNTTAB_PATH, 2u);
    ok &= mt_refuses("giano-mounts 1\ntmpfs /a/../b tmpfs rw required\n", VIBEOS_MOUNTTAB_PATH, 2u);
    ok &= mt_refuses("giano-mounts 1\nUUID= /x vfat rw required\n", VIBEOS_MOUNTTAB_WHAT, 2u);
    ok &= mt_refuses("giano-mounts 1\ntmpfs /a-path-much-longer-than-thirty-one tmpfs rw required\n",
                     VIBEOS_MOUNTTAB_TOO_LONG, 2u);
    return ok ? 0 : -1;
}

static int test_storage_find_label(void)
{
    static vibeos_storage_t st;
    int why = -1, ok = 1;

    memset(&st, 0, sizeof(st));
    st.volume_count = 2;
    st.volume[0].fs_name = "fat";
    strcpy(st.volume[0].id.label, "BOOT VOL");
    strcpy(st.volume[0].id.uuid, "1A2B-3C4D");
    st.volume[1].fs_name = "ext4";
    strcpy(st.volume[1].id.label, "data");
    ok &= vibeos_storage_find(&st, "LABEL=BOOT VOL", 14, 1, &why) == 0 && why == VIBEOS_ROOT_FOUND;
    ok &= vibeos_storage_find(&st, "LABEL=DATA", 10, 1, &why) == -1 && why == VIBEOS_ROOT_NOT_FOUND;
    ok &= vibeos_storage_find(&st, "UUID=1a2b-3c4d", 14, 1, &why) == 0;
    ok &= vibeos_storage_find(&st, "LABEL=data", 10, 0, &why) == -1 && why == VIBEOS_ROOT_BAD_SPEC;
    strcpy(st.volume[0].id.label, "data");
    ok &= vibeos_storage_find(&st, "LABEL=data", 10, 1, &why) == -1 && why == VIBEOS_ROOT_AMBIGUOUS;
    return ok ? 0 : -1;
}

static int test_storage_claims_nothing(void)
{
    static vibeos_storage_t st;
    vibeos_blockcache_t bc;
    vibeos_blockdev_t dev;
    vibeos_block_slot_t slots[8];
    static uint8_t mem[8][VIBEOS_BLOCK_SIZE];

    /* A disk holding no filesystem any of these drivers implements. Probing is
     * only safe because refusing is reliable, so a driver claiming this is the
     * failure that matters - and it would not look like a failure at the time,
     * it would look like a mounted volume returning wrong bytes. */
    g_st_partitioned = 0;
    g_st_garbage = 1;
    if (st_scan_filesystems(&st, &bc, &dev, slots, &mem[0][0], 8u) != 0) {
        return -1;   /* the scan itself must still complete */
    }
    if (st.mounted_count != 0u) {
        return -1;
    }
    if (vibeos_storage_first(&st) != 0) {
        return -1;
    }
    g_st_garbage = 0;
    return 0;
}

/*
 * Kernel test runner entry point.
 *
 * This function executes the full kernel/unit/integration test matrix in a
 * fixed order. Each test returns 0 on success and non-zero on failure.
 * Failures are counted and emitted as "FAIL:<test_name>" lines to make
 * diagnostics easy to parse in CI logs.
 *
 * Exit contract:
 *   - returns 0 and prints "ALL_TESTS_PASS" when no tests fail
 *   - returns 1 and prints "TEST_FAILURES=<n>" otherwise
 */
int test_mm_stats(void);
int test_frame(void);
int test_vmspace(void);
int test_vma(void);
int test_backing(void);
int test_rmap(void);
int test_reclaim(void);
int test_compact(void);
int test_swap(void);
int test_acceptance(void);
int test_swaparea(void);
int test_blkdev(void);
int test_mounttab(void);
int test_parttab(void);
int test_madt(void);
int test_acpi_power(void);
int test_mcfg(void);
int test_oom(void);
int test_logsink(void);
int test_gpt(void);
int test_blkfail(void);
int test_blkqueue(void);
int test_task(void);
int test_task_ident(void);
int test_fdtable(void);
int test_path(void);        /* path_tests.c: paths and the mount-table walk (A4) */
int test_tmpfs(void);       /* tmpfs_tests.c: the in-memory filesystem (L1) */
int test_filelock(void);    /* filelock_tests.c: advisory locks, by range and whole-file (L1) */
int test_sigqueue(void);    /* sigqueue_tests.c: real-time signals in line (M-271) */
int test_freestanding(void);   /* freestanding_tests.c: the kernel's own mem* */
int test_ptimer(void);      /* ptimer_tests.c: process timers - alarm, itimers, POSIX timers (L2) */
int test_random(void);      /* random_tests.c: ChaCha20 and the random pool (L2) */
int test_fat(void);         /* fat_tests.c: FAT's write path on an image in memory (L1) */
int test_pipe(void);
int test_linux_handlers(void);   /* linux_abi_tests.c: the handlers on ksvc_fake.c (A2) */
int test_linux_layout(void);     /* linux_layout_tests.c: layouts and numbers vs Linux's headers (A5) */
int test_linux_gaps(void);
int test_klog(void);
int test_crash(void);
int test_device(void);
int test_gui(void);
int test_vt(void);
int test_evdev(void);
int test_bootctl(void);
int test_script(void);
int test_runq(void);
int test_lifetime(void);
int test_loader(void);
int test_account(void);
int test_sched_policy(void);
int test_forkguard(void);
int test_pe(void);          /* pe_tests.c: the PE32+ parser (docs/abi/windows.md W1) */
int test_nt_abi(void);      /* nt_abi_tests.c: the NT personality on ksvc_fake.c (W1) */
int test_reg(void);         /* reg_tests.c: the registry's core (docs/abi/windows.md W8) */

/* M-037: st_blocks is ceil(size / 512) and must not wrap for a size a volume
 * can declare. The old (size + 511) / 512 gave 0 at UINT64_MAX. */
static int test_ceil_div_no_wrap(void) {
    if (vibeos_ceil_div_u64(0u, 512u) != 0u || vibeos_ceil_div_u64(1u, 512u) != 1u ||
        vibeos_ceil_div_u64(512u, 512u) != 1u || vibeos_ceil_div_u64(513u, 512u) != 2u) {
        return -1;
    }
    if (vibeos_ceil_div_u64(UINT64_MAX, 512u) != (UINT64_MAX / 512u) + 1u) {
        return -1;   /* RED with (n + 511) / 512: the sum wraps to 510, giving 0 */
    }
    if (vibeos_ceil_div_u64(UINT64_MAX - 510u, 512u) != (UINT64_MAX / 512u) + 1u &&
        vibeos_ceil_div_u64(UINT64_MAX - 510u, 512u) != (UINT64_MAX / 512u)) {
        return -1;
    }
    /* UINT64_MAX - 510 is 2^64 - 511: exactly 2^55 blocks, no remainder. */
    if (vibeos_ceil_div_u64(UINT64_MAX - 510u, 512u) != (1ull << 55)) {
        return -1;
    }
    return vibeos_ceil_div_u64(7u, 0u) == 0u ? 0 : -1;
}

/* C2: the three must-be-zero ids the suite reached last. Each drives its module
 * into the refusal on purpose - test_mbz_all_demonstrated fails if one is not. */
static uint32_t fatt_zero_lba(void *ctx, uint32_t cluster) {
    (void)ctx; (void)cluster;
    return 0;   /* how a driver says it refused the cluster */
}

static int test_mbz_fat_chain_refused_cluster(void) {
    vibeos_fat_chain_io_t io;
    uint32_t chain[2] = { 3u, 4u };
    uint64_t before = vibeos_mbz_count(VIBEOS_MBZ_FAT_CHAIN_BAD);

    fatt_build(chain, 2u, 1u);
    fatt_io(&io);
    io.cluster_lba = fatt_zero_lba;
    if (vibeos_fat_chain_read(&io, chain[0], 1024u, fatt_got) != -1) {
        return -1;
    }
    return vibeos_mbz_count(VIBEOS_MBZ_FAT_CHAIN_BAD) == before + 1u ? 0 : -1;
}

static int test_mbz_iso_corrupt_record(void) {
    vibeos_iso9660_t fs;
    vibeos_blockcache_t bc;
    vibeos_blockdev_t dev;
    vibeos_fsmount_t mnt;
    vibeos_fs_node_t node;
    uint64_t before = vibeos_mbz_count(VIBEOS_MBZ_ISO9660_BAD_METADATA);

    if (iso_mount(&fs, &bc, &dev) != 0 ||
        vibeos_fs_mount(&mnt, vibeos_iso9660_ops(), &fs, "iso9660") != 0) {
        return -1;
    }
    iso_sec(20)[68] = 10u;   /* the first real record: nonzero, shorter than any record can be */
    (void)vibeos_fs_lookup(&mnt, "/readme.txt", &node);
    return vibeos_mbz_count(VIBEOS_MBZ_ISO9660_BAD_METADATA) > before ? 0 : -1;
}

static int test_mbz_sched_requeue_failed(void) {
    vibeos_scheduler_t sched;
    vibeos_thread_t t1 = { .id = 61, .cpu_hint = 0, .klass = VIBEOS_THREAD_NORMAL, .timeslice_ticks = 3 };
    uint32_t cpu = 0;
    uint64_t before = vibeos_mbz_count(VIBEOS_MBZ_SCHED_REQUEUE_FAILED);

    if (vibeos_sched_init(&sched, 2) != 0 || vibeos_sched_enqueue(&sched, &t1) != 0) {
        return -1;
    }
    if (vibeos_sched_wait_begin(&sched, t1.id, 0) != 0) {
        return -1;
    }
    /* The run queue is sized to the thread table, so no public sequence can fill
     * it and this refusal is a broken invariant, not load. Break it by hand: a
     * queue that claims to be full leaves nowhere to put a woken thread, which is
     * exactly the thread that would then never run again. */
    memset(sched.runqueues[0].slots, 0, sizeof(sched.runqueues[0].slots));   /* init leaves the stack's old bytes there */
    sched.runqueues[0].count = VIBEOS_MAX_THREADS;
    if (vibeos_sched_wait_end(&sched, t1.id, 0, &cpu) == 0) {
        return -1;
    }
    return vibeos_mbz_count(VIBEOS_MBZ_SCHED_REQUEUE_FAILED) > before ? 0 : -1;
}

/* C4: the syscall vocabulary and the Linux registry, on the host.
 *
 *  - every operation in abi.h is declared with a name and only real checks, and
 *    the names are unique;
 *  - the registry refuses what would make the ABI ambiguous - a number claimed
 *    twice, a row with no handler - and leaves itself untouched when it does.
 *
 * What this cannot do is register the *real* tables: the files that hold them
 * are architecture code and are built only into the kernel image. That half -
 * every declared operation has a row, no number is claimed twice, and every row
 * carries the number its name has in syscall_64.tbl - is check-syscall-checks.py
 * (the registry, kernel/abi/linux_syscalls.def, is the authority), and the boot itself,
 * which stops with the reason if the same registry refuses the same tables. */
static long abi_test_handler(const vibeos_call_t *call) {
    (void)call;
    return 42;
}

/* The registry (kernel/abi/linux_syscalls.def, docs/abi/ phase A1): every Linux
 * x86-64 number exactly once, in order, with an answer that fits its state. The
 * rows are image-only and are held to the registry by the boot and by
 * check-syscall-checks.py; what the host can check is the registry itself. */
static int test_linux_registry(void) {
    uint32_t i, n = vibeos_linux_syscall_count();
    uint32_t linux_numbers = 0;

    if (n < 373u) {
        printf("registry: %u lines, fewer than Linux's 373 numbers\n", n);
        return -1;
    }
    for (i = 0; i < n; i++) {
        const vibeos_sys_entry_t *e = vibeos_linux_syscall_at(i);
        int has_row = e->state == VIBEOS_SYS_DONE || e->state == VIBEOS_SYS_PARTIAL;

        if (i > 0 && e->nr <= vibeos_linux_syscall_at(i - 1u)->nr) {
            printf("registry: %s (%u) is out of order or repeated\n", e->name, e->nr);
            return -1;   /* the lookup is a binary search: order is a correctness property */
        }
        if (!e->name || !e->name[0] || !e->phase || !e->why) {
            return -1;
        }
        if (vibeos_linux_syscall(e->nr) != e) {
            printf("registry: %s (%u) is not found by its number\n", e->name, e->nr);
            return -1;
        }
        /* A number with a row answers through the row; one without answers with
         * ENOSYS, or with EPERM when refusing is the point. */
        if (has_row ? e->err != 0 : (e->err != 38 && !(e->state == VIBEOS_SYS_REFUSED && e->err == 1))) {
            printf("registry: %s has errno %d for its state\n", e->name, e->err);
            return -1;
        }
        /* A gap and a refusal are claims, so they carry their sentence. */
        if ((e->state == VIBEOS_SYS_PARTIAL || e->state == VIBEOS_SYS_REFUSED ||
             e->state == VIBEOS_SYS_DEFERRED) && e->why[0] == '\0') {
            printf("registry: %s is %d with no reason\n", e->name, (int)e->state);
            return -1;
        }
        if (e->nr < 1000u) {
            linux_numbers++;
        }
    }
    if (linux_numbers != 373u) {
        printf("registry: %u Linux numbers, expected 373\n", linux_numbers);
        return -1;
    }
    /* Numbers Linux does not have are not in it: the gap between 334 and 424,
     * and the probe the boot uses on purpose. */
    if (vibeos_linux_syscall(335) || vibeos_linux_syscall(423) ||
        vibeos_linux_syscall(VIBEOS_ABI_PROBE_NR)) {
        return -1;
    }
    /* The boot's own refusal probe depends on these two lines. */
    if (!vibeos_linux_syscall(172) || strcmp(vibeos_linux_syscall(172)->name, "iopl") != 0 ||
        vibeos_linux_syscall(172)->state != VIBEOS_SYS_REFUSED ||
        vibeos_linux_syscall(172)->err != 1) {
        return -1;
    }
    if (!vibeos_linux_syscall(0) || strcmp(vibeos_linux_syscall(0)->name, "read") != 0 ||
        vibeos_linux_syscall(0)->state != VIBEOS_SYS_DONE) {
        return -1;
    }
    return 0;
}

static int test_abi_vocabulary_and_linux(void) {
    const vibeos_abi_t *linux_abi = vibeos_abi_linux();
    uint32_t id, k;

    if (!linux_abi || !linux_abi->lookup || strcmp(linux_abi->name, "linux-x86_64") != 0) {
        return -1;
    }
    if (vibeos_op_entry(VIBEOS_OP_NONE) != NULL || vibeos_op_entry(VIBEOS_OP_COUNT) != NULL ||
        vibeos_op_entry((vibeos_op_id_t)9999u) != NULL) {
        return -1;
    }
    for (id = 1; id < (uint32_t)VIBEOS_OP_COUNT; id++) {
        const vibeos_op_entry_t *e = vibeos_op_entry((vibeos_op_id_t)id);
        if (!e || e->id != (vibeos_op_id_t)id || !e->name || e->name[0] == '\0') {
            printf("abi: id %u has no declaration\n", id);
            return -1;
        }
        if ((e->checks & ~(VIBEOS_CHECK_USER_MEMORY | VIBEOS_CHECK_SIGNAL_PERMIT |
                           VIBEOS_CHECK_TASK_GUARD)) != 0u) {
            return -1;   /* a check that names nothing the kernel has */
        }
        for (k = id + 1u; k < (uint32_t)VIBEOS_OP_COUNT; k++) {
            if (strcmp(e->name, vibeos_op_entry((vibeos_op_id_t)k)->name) == 0) {
                printf("abi: name %s declared twice\n", e->name);
                return -1;
            }
        }
    }
    if ((vibeos_op_entry(VIBEOS_OP_KILL)->checks & VIBEOS_CHECK_SIGNAL_PERMIT) == 0u ||
        (vibeos_op_entry(VIBEOS_OP_FORK)->checks & VIBEOS_CHECK_TASK_GUARD) == 0u) {
        return -1;
    }

    /* ---- the registry, on its own rows ---------------------------------- */
    {
        static const vibeos_row_t good[] = {
            { 7, "seven", VIBEOS_OP_READ, abi_test_handler },
            { 700, "high", VIBEOS_OP_WRITE, abi_test_handler },
        };
        static const vibeos_row_t twice_inside[] = {
            { 8, "a", VIBEOS_OP_OPEN, abi_test_handler },
            { 8, "b", VIBEOS_OP_CLOSE, abi_test_handler },
        };
        static const vibeos_row_t twice_across[] = {
            { 7, "seven-again", VIBEOS_OP_OPEN, abi_test_handler },
        };
        static const vibeos_row_t no_handler[] = { { 9, "nine", VIBEOS_OP_OPEN, 0 } };
        static const vibeos_row_t no_op[] = { { 10, "ten", VIBEOS_OP_NONE, abi_test_handler } };
        vibeos_call_t call;

        vibeos_abi_linux_reset();
        if (vibeos_abi_linux_register(good, 2u) != 0) { return -1; }
        if (linux_abi->lookup(7)->handler(&call) != 42 || linux_abi->lookup(700) != &good[1] ||
            linux_abi->lookup(701) != NULL || linux_abi->lookup(~0ull) != NULL) { return -1; }
        /* Each refusal must leave what was registered exactly as it was. */
        if (vibeos_abi_linux_register(twice_inside, 2u) == 0) { return -1; }
        if (linux_abi->lookup(8) != NULL) {
            printf("abi: a refused table was partly registered\n");
            return -1;   /* RED if the duplicate check runs after taking rows */
        }
        if (vibeos_abi_linux_register(twice_across, 1u) == 0) { return -1; }
        if (vibeos_abi_linux_register(no_handler, 1u) == 0) { return -1; }
        if (vibeos_abi_linux_register(no_op, 1u) == 0) { return -1; }
        {
            /* A descriptor that names an argument the call does not have would read
             * past its six - refused at registration, not discovered at first use. */
            static vibeos_row_t bad_arg[1] = { { 11, "eleven", VIBEOS_OP_READ, abi_test_handler } };
            static vibeos_row_t bad_len[1] = { { 12, "twelve", VIBEOS_OP_READ, abi_test_handler } };
            static vibeos_row_t ok_ptr[1] = { { 13, "thirteen", VIBEOS_OP_READ, abi_test_handler } };
            bad_arg[0].ptr[0].flags = VIBEOS_PTR_LIVE;
            bad_arg[0].ptr[0].arg = 6;
            bad_len[0].ptr[0].flags = VIBEOS_PTR_LIVE;
            bad_len[0].ptr[0].len_arg = 7;
            ok_ptr[0].ptr[0].flags = VIBEOS_PTR_LIVE;
            ok_ptr[0].ptr[0].arg = 5;
            ok_ptr[0].ptr[0].len_arg = 6;
            if (vibeos_abi_linux_register(bad_arg, 1u) == 0) { return -1; }
            if (vibeos_abi_linux_register(bad_len, 1u) == 0) { return -1; }
            if (vibeos_abi_linux_register(ok_ptr, 1u) != 0) { return -1; }
            vibeos_abi_linux_reset();
            if (vibeos_abi_linux_register(good, 2u) != 0) { return -1; }
        }
        if (vibeos_abi_linux_row_count() != 2u || vibeos_abi_linux_row(2u) != NULL) { return -1; }
        /* Two rows cover two operations; the first one without a row is named. */
        if (vibeos_abi_linux_missing() == VIBEOS_OP_NONE) { return -1; }
    }

    /* Every declared operation implemented: nothing is missing. Then one taken
     * away: exactly that one is named. This is the check that turns a declared
     * operation with no handler into a failure. */
    {
        static vibeos_row_t every[VIBEOS_OP_COUNT];
        uint32_t op, gone = 5u;

        for (op = 1; op < (uint32_t)VIBEOS_OP_COUNT; op++) {
            every[op - 1u].nr = op;
            every[op - 1u].name = "synthetic";
            every[op - 1u].op = (vibeos_op_id_t)op;
            every[op - 1u].handler = abi_test_handler;
        }
        vibeos_abi_linux_reset();
        if (vibeos_abi_linux_register(every, (uint32_t)VIBEOS_OP_COUNT - 1u) != 0) { return -1; }
        if (vibeos_abi_linux_missing() != VIBEOS_OP_NONE) {
            printf("abi: every operation has a row and one is reported missing\n");
            return -1;
        }
        vibeos_abi_linux_reset();
        every[gone - 1u] = every[VIBEOS_OP_COUNT - 2u];   /* op `gone` now has no row */
        every[gone - 1u].nr = gone;
        if (vibeos_abi_linux_register(every, (uint32_t)VIBEOS_OP_COUNT - 2u) != 0) { return -1; }
        if (vibeos_abi_linux_missing() != (vibeos_op_id_t)gone) {
            printf("abi: operation %u has no row and %u was reported\n", gone,
                   (unsigned)vibeos_abi_linux_missing());
            return -1;
        }
    }

    return 0;
}

/* C2: every must-be-zero id has been seen non-zero. A counter that reads zero
 * proves nothing until it has been seen to move, and the ids here sit on damaged
 * -input refusals the suite exercises on purpose - so by the time this runs, at
 * the end, each one has been hit by a test that fed its module a bad image. An id
 * still at zero means the hook was removed, moved, or the test that reached it
 * stopped reaching it. The message names which. */
static int test_mbz_all_demonstrated(void) {
    uint32_t id;
    int missing = 0;

    for (id = 0; id < (uint32_t)VIBEOS_MBZ_COUNT; id++) {
        if (vibeos_mbz_count((vibeos_mbz_id_t)id) == 0u) {
            printf("mbz: %s was never hit by the suite\n",
                   vibeos_mbz_name((vibeos_mbz_id_t)id));
            missing++;
        }
    }
    if (vibeos_mbz_total() == 0u || vibeos_mbz_first() == VIBEOS_MBZ_COUNT) {
        return -1;
    }
    /* The registry itself: a hit moves the count and the witness, and an id out
     * of range is ignored rather than written past the table. */
    {
        uint64_t before = vibeos_mbz_count(VIBEOS_MBZ_ELF_MALFORMED);
        vibeos_mbz_hit(VIBEOS_MBZ_ELF_MALFORMED, 0xABCDu);
        if (vibeos_mbz_count(VIBEOS_MBZ_ELF_MALFORMED) != before + 1u ||
            vibeos_mbz_witness(VIBEOS_MBZ_ELF_MALFORMED) != 0xABCDu) {
            return -1;
        }
        vibeos_mbz_hit(VIBEOS_MBZ_COUNT, 1u);
        if (vibeos_mbz_count(VIBEOS_MBZ_COUNT) != 0u) {
            return -1;
        }
    }
    return missing == 0 ? 0 : -1;
}

int main(void) {
    int failures = 0;
    /* Unbuffered, so a crash in a later test cannot swallow the FAIL lines an
     * earlier one already printed. A sabotage of the descriptor table's page
     * clearing was caught by its own test and then lost, because the next
     * group segfaulted on the same garbage with the line still in the buffer -
     * the run said nothing at all about why (docs/abi/ A3). */
    setvbuf(stdout, NULL, _IONBF, 0);
    /* Run each test and accumulate failures while preserving full execution. */
#define RUN_TEST(fn) do { if ((fn)() != 0) { failures++; printf("FAIL:%s\n", #fn); } } while (0)
    /* Memory-management counters: defined in mm_stats_tests.c, kept out of
     * this file because it is already past eight thousand lines. */
    RUN_TEST(test_mm_stats);
    RUN_TEST(test_frame);
    RUN_TEST(test_vmspace);
    RUN_TEST(test_vma);
    RUN_TEST(test_backing);
    RUN_TEST(test_rmap);
    RUN_TEST(test_reclaim);
    RUN_TEST(test_compact);
    RUN_TEST(test_swap);
    RUN_TEST(test_acceptance);
    RUN_TEST(test_swaparea);
    RUN_TEST(test_blkdev);
    RUN_TEST(test_mounttab);
    RUN_TEST(test_parttab);
    RUN_TEST(test_madt);
    RUN_TEST(test_acpi_power);
    RUN_TEST(test_mcfg);
    RUN_TEST(test_oom);
    RUN_TEST(test_logsink);
    RUN_TEST(test_gpt);
    RUN_TEST(test_blkfail);
    RUN_TEST(test_blkqueue);
    RUN_TEST(test_task);
    RUN_TEST(test_task_ident);
    RUN_TEST(test_fdtable);
    RUN_TEST(test_path);
    RUN_TEST(test_tmpfs);
    RUN_TEST(test_fat);
    RUN_TEST(test_filelock);
    RUN_TEST(test_ptimer);
    RUN_TEST(test_sigqueue);
    RUN_TEST(test_freestanding);
    RUN_TEST(test_random);
    RUN_TEST(test_pipe);
    RUN_TEST(test_klog);
    RUN_TEST(test_crash);
    RUN_TEST(test_device);
    RUN_TEST(test_gui);
    RUN_TEST(test_vt);
    RUN_TEST(test_evdev);
    RUN_TEST(test_bootctl);
    RUN_TEST(test_script);
    RUN_TEST(test_runq);
    RUN_TEST(test_lifetime);
    RUN_TEST(test_loader);
    RUN_TEST(test_account);
    RUN_TEST(test_sched_policy);
    RUN_TEST(test_forkguard);
    RUN_TEST(test_pe);
    RUN_TEST(test_nt_abi);
    RUN_TEST(test_reg);
    RUN_TEST(test_pmm);
    RUN_TEST(test_pmm_reserve);
    RUN_TEST(test_pmm_ram);
    RUN_TEST(test_blockcache_hits);
    RUN_TEST(test_blockcache_order);
    RUN_TEST(test_blockcache_lock);
    RUN_TEST(test_blockcache_writeback);
    RUN_TEST(test_blockcache_eviction);
    RUN_TEST(test_blockcache_failures);
    RUN_TEST(test_blockcache_runs);
    RUN_TEST(test_blockcache_read_many);
    RUN_TEST(test_partition_mbr);
    RUN_TEST(test_partition_gpt);
    RUN_TEST(test_partition_gpt_refusals);
    RUN_TEST(test_ext2_mount_and_lookup);
    RUN_TEST(test_ext2_read);
    RUN_TEST(test_ext2_crc32c);
    RUN_TEST(test_vfs_serializes);
    RUN_TEST(test_ext2_list);
    RUN_TEST(test_ext2_list_name_bounded);
    RUN_TEST(test_ext2_dir_size_wrap);
    RUN_TEST(test_ext2_refusals);
    RUN_TEST(test_ext2_pointer_sectors);
    RUN_TEST(test_ext2_triple_indirect_bound);
    RUN_TEST(test_ext2_group_fits_bitmap);
    RUN_TEST(test_ext2_partition_bound);
    RUN_TEST(test_ext2_dir_nblocks_64);
    RUN_TEST(test_ext2_extent_overlap);
    RUN_TEST(test_ext2_extent_kept);
    RUN_TEST(test_ext2_block_pointer_outside_volume);
    RUN_TEST(test_iso_lookup_and_read);
    RUN_TEST(test_iso_dir_length_wrap);
    RUN_TEST(test_iso_list);
    RUN_TEST(test_iso_extents_and_names);
    RUN_TEST(test_iso_refusals);
    RUN_TEST(test_exfat_lookup_and_read);
    RUN_TEST(test_exfat_cyclic_directory);
    RUN_TEST(test_exfat_cyclic_file);
    RUN_TEST(test_exfat_valid_length);
    RUN_TEST(test_exfat_large_clusters);
    RUN_TEST(test_exfat_dir_length);
    RUN_TEST(test_exfat_set_checksum);
    RUN_TEST(test_exfat_unicode_names);
    RUN_TEST(test_exfat_list);
    RUN_TEST(test_exfat_refusals);
    RUN_TEST(test_exfat_split_set);
    RUN_TEST(test_exfat_cluster_arithmetic_bounds);
    RUN_TEST(test_exfat_partition_bound);
    RUN_TEST(test_ntfs_mount_and_read);
    RUN_TEST(test_ntfs_list);
    RUN_TEST(test_ntfs_refusals);
    RUN_TEST(test_ntfs_mft_in_pieces);
    RUN_TEST(test_ntfs_attribute_list);
    RUN_TEST(test_ntfs_not_contents);
    RUN_TEST(test_ntfs_large_clusters);
    RUN_TEST(test_ntfs_index_tree);
    RUN_TEST(test_ntfs_attr_length_wrap);
    RUN_TEST(test_ntfs_index_root_wrap);
    RUN_TEST(test_ntfs_read_bounded_by_volume);
    RUN_TEST(test_ntfs_index_offset_wrap);
    RUN_TEST(test_ntfs_index_name_in_entry);
    RUN_TEST(test_ntfs_run_header_sizes);
    RUN_TEST(test_journal_commit);
    RUN_TEST(test_journal_power_cut);
    RUN_TEST(test_journal_stale_commit);
    RUN_TEST(test_journal_commit_magic);
    RUN_TEST(test_journal_absurd_count);
    RUN_TEST(test_journal_refusals);
    RUN_TEST(test_storage_driver_registry);
    RUN_TEST(test_storage_partitioned);
    RUN_TEST(test_storage_unpartitioned);
    RUN_TEST(test_storage_claims_nothing);
    RUN_TEST(test_storage_pick_root);
    RUN_TEST(test_mounttab_parse);
    RUN_TEST(test_acl_mode_mask);
    RUN_TEST(test_storage_find_label);
    RUN_TEST(test_scheduler);
    RUN_TEST(test_scheduler_balanced);
    RUN_TEST(test_scheduler_wait_runtime);
    RUN_TEST(test_scheduler_qos_affinity);
    RUN_TEST(test_ipc);
    RUN_TEST(test_kernel_log);
    RUN_TEST(test_kmain);
    RUN_TEST(test_services);
    RUN_TEST(test_servicemgr_and_drivers);
    RUN_TEST(test_user_api_and_bootloader);
    RUN_TEST(test_native_userland_abi);
    RUN_TEST(test_native_service_supervisor);
    RUN_TEST(test_native_service_spawn_hook);
    RUN_TEST(test_process_groups_and_sessions);
    RUN_TEST(test_process_orphan_adoption);
    RUN_TEST(test_bootloader_sanitized_map);
    RUN_TEST(test_bootloader_refresh_memory_map);
    RUN_TEST(test_bootloader_handoff_metadata);
    RUN_TEST(test_bootloader_firmware_tags_and_pe_plan);
    RUN_TEST(test_timer_and_idt);
    RUN_TEST(test_compat_runtime);
    RUN_TEST(test_waitset);
    RUN_TEST(test_waitset_timed);
    RUN_TEST(test_waitset_thread_integration);
    RUN_TEST(test_waitset_ownership);
    RUN_TEST(test_waitset_lifecycle);
    RUN_TEST(test_waitset_wake_policy);
    RUN_TEST(test_waitset_stats);
    RUN_TEST(test_waitset_priority_and_batch);
    RUN_TEST(test_waitset_wait_all_and_ext_stats);
    RUN_TEST(test_waitset_large_fan_in);
    RUN_TEST(test_filesystem_runtime);
    RUN_TEST(test_network_runtime);
    RUN_TEST(test_inet_checksum);
    RUN_TEST(test_tls_dependency);
    RUN_TEST(test_inet_arp_and_icmp);
    RUN_TEST(test_inet_arp_keeps_gateway);
    RUN_TEST(test_inet_udp);
    RUN_TEST(test_inet_dhcp_and_dns);
    RUN_TEST(test_inet_l4_checksum_rejection);
    RUN_TEST(test_network_route_and_firewall_policy);
    RUN_TEST(test_network_policy_data_path);
    RUN_TEST(test_inet_tcp_connection);
    RUN_TEST(test_inet_tcp_listen_accept);
    RUN_TEST(test_inet_ready);
    RUN_TEST(test_inet_shutdown);
    RUN_TEST(test_inet_tcp_accept_aba);
    RUN_TEST(test_inet_tcp_listener_close_frees_backlog);
    RUN_TEST(test_inet_tcp_syn_reserve);
    RUN_TEST(test_inet_tcp_orphan_child_freed);
    RUN_TEST(test_inet_tcp_half_open_reclaimed);
    RUN_TEST(test_inet_tcp_mss);
    RUN_TEST(test_inet_tcp_backlog);
    RUN_TEST(test_inet_tcp_fin_again);
    RUN_TEST(test_inet_tcp_keepalive);
    RUN_TEST(test_inet_no_address);
    RUN_TEST(test_inet_udp_datagram_queue);
    RUN_TEST(test_inet_tcp_out_of_order);
    RUN_TEST(test_inet_tcp_stale_window);
    RUN_TEST(test_inet_tcp_refused_segment);
    RUN_TEST(test_inet_tcp_send_window);
    RUN_TEST(test_inet_tcp_unacceptable_segment);
    RUN_TEST(test_inet_tcp_rst_needs_sequence);
    RUN_TEST(test_inet_tcp_isn_depends_on_secret);
    RUN_TEST(test_inet_dns_reply_must_match_query);
    RUN_TEST(test_inet_input_review);
    RUN_TEST(test_inet_dns_answer_review);
    RUN_TEST(test_inet_dhcp_reply_must_match_transaction);
    RUN_TEST(test_inet_arp_cache_not_overwritten);
    RUN_TEST(test_inet_tcp_close_reclaims_socket);
    RUN_TEST(test_inet_dhcp_lease_lifecycle);
    RUN_TEST(test_inet_dns_timeout_and_negative_cache);
    RUN_TEST(test_fat_chain_layouts);
    RUN_TEST(test_fat_chain_coalescing);
    RUN_TEST(test_fat_chain_short_and_failed);
    RUN_TEST(test_fat_cluster_sector_bounds);
    RUN_TEST(test_elf_parse_valid);
    RUN_TEST(test_elf_shared_page);
    RUN_TEST(test_elf_rejects_malformed);
    RUN_TEST(test_elf_bss_is_zeroed);
    RUN_TEST(test_elf_stack_layout);
    RUN_TEST(test_elf_stack_edges);
    RUN_TEST(test_elf_stack_carries_phdr);
    RUN_TEST(test_elf_parse_dyn_bias);
    RUN_TEST(test_elf_dyn_rejects_crafted);
    RUN_TEST(test_elf_interp_reported);
    RUN_TEST(test_elf_stack_at_base);
    RUN_TEST(test_security_token);
    RUN_TEST(test_security_audit_log);
    RUN_TEST(test_driver_host);
    RUN_TEST(test_service_ipc_contract);
    RUN_TEST(test_trap_dispatch);
    RUN_TEST(test_trap_fault_decisions);
    RUN_TEST(test_trap_debug_resumable);
    RUN_TEST(test_ipc_handle_transfer);
    RUN_TEST(test_handle_lifecycle_hooks);
    RUN_TEST(test_cross_process_handle_dup_policy);
    RUN_TEST(test_process_lifecycle);
    RUN_TEST(test_process_relationships);
    RUN_TEST(test_thread_lifecycle_controls);
    RUN_TEST(test_process_wait_state_aggregation);
    RUN_TEST(test_process_thread_object_handles);
    RUN_TEST(test_process_security_tokens);
    RUN_TEST(test_handle_revocation_propagation);
    RUN_TEST(test_handle_revocation_scoped);
    RUN_TEST(test_handle_revocation_audit);
    RUN_TEST(test_proc_audit_retention_policy);
    RUN_TEST(test_abi_vocabulary_and_linux);
    RUN_TEST(test_linux_registry);
    RUN_TEST(test_linux_handlers);
    RUN_TEST(test_linux_layout);
    RUN_TEST(test_linux_gaps);
    RUN_TEST(test_ceil_div_no_wrap);
    RUN_TEST(test_mbz_fat_chain_refused_cluster);
    RUN_TEST(test_mbz_iso_corrupt_record);
    RUN_TEST(test_mbz_sched_requeue_failed);
    RUN_TEST(test_mbz_all_demonstrated);   /* last: it reads what every test before it did */
#undef RUN_TEST

    /* Emit a stable summary line and process exit code for automation. */
    if (failures == 0) {
        puts("ALL_TESTS_PASS");
        return 0;
    }
    printf("TEST_FAILURES=%d\n", failures);
    return 1;
}
