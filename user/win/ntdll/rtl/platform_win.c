/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The Rtl core's five hooks, answered on Windows' side of the machine
 * (docs/abi/windows.md W2): the TEB and PEB through %gs, and the kernel through
 * NtWriteFile, NtTerminateProcess and NtAllocateVirtualMemory. tests/win/ntrtl_host.c answers the same
 * hooks on the Linux host; nothing else in rtl/ knows which it is running on. */

#include "rtl_internal.h"

uint8_t *vibeos_rtl_process_params(void) {
    uint64_t peb = 0;

    __asm__ __volatile__("movq %%gs:%c1, %0" : "=r"(peb) : "i"(VIBEOS_TEB_PEB));
    if (!peb) {
        return 0;
    }
    return (uint8_t *)(uintptr_t)vibeos_nt_rd64(peb + VIBEOS_PEB_PROCESS_PARAMS);
}

void *vibeos_rtl_current_thread(void) {
    uint64_t tid = 0;

    __asm__ __volatile__("movq %%gs:%c1, %0" : "=r"(tid) : "i"(VIBEOS_TEB_CLIENT_THREAD));
    return (void *)(uintptr_t)tid;
}

/* A critical section's sleepers, on the process's keyed event: the release
 * waits for the sleeper as the sleeper for the release, so none is lost. */
void vibeos_rtl_section_wait(void *cs) {
    (void)NtWaitForKeyedEvent(0, cs, 0, 0);
}

void vibeos_rtl_section_wake(void *cs) {
    (void)NtReleaseKeyedEvent(0, cs, 0, 0);
}

void vibeos_rtl_dbg_write(const char *buf, size_t len) {
    uint8_t *pp = vibeos_rtl_process_params();
    vibeos_nt_iosb_t iosb;
    uint64_t h;

    if (!pp || len == 0) {
        return;
    }
    h = rtl_rd64(pp, VIBEOS_RUPP_STD_ERROR);
    if (h == 0 || h == (uint64_t)-1) {
        return;                         /* no standard error to write to */
    }
    (void)NtWriteFile(h, 0, 0, 0, &iosb, buf, (uint32_t)len, 0, 0);
}

int vibeos_rtl_alert_wait(const int64_t *timeout) {
    NTSTATUS_T st = NtWaitForAlertByThreadId(0, timeout);

    return st == VIBEOS_STATUS_ALERTED ? 1 : st == VIBEOS_STATUS_TIMEOUT ? 0 : -1;
}

void vibeos_rtl_alert(void *thread) {
    (void)NtAlertThreadByThreadId((uint64_t)(uintptr_t)thread);
}

void vibeos_rtl_yield(void) {
    (void)NtYieldExecution();
}

/* Committed memory, made by the page fault when it is first touched (W3): a
 * segment the heap has not reached costs nothing. */
void *vibeos_rtl_pages(size_t bytes) { return vibeos_rtl_pages_under(bytes, 0u); }

void *vibeos_rtl_pages_under(size_t bytes, uint32_t zero_bits) {
    uint64_t base = 0, size = bytes;

    if (NtAllocateVirtualMemory(VIBEOS_NT_CURRENT_PROCESS, &base, zero_bits, &size,
                                VIBEOS_NT_MEM_RESERVE | VIBEOS_NT_MEM_COMMIT,
                                VIBEOS_NT_PAGE_READWRITE) != VIBEOS_STATUS_SUCCESS) {
        return 0;
    }
    return (void *)(uintptr_t)base;
}

void vibeos_rtl_pages_free(void *base, size_t bytes) {
    uint64_t at = (uint64_t)(uintptr_t)base, size = 0;   /* MEM_RELEASE takes the whole allocation */

    (void)bytes;
    (void)NtFreeVirtualMemory(VIBEOS_NT_CURRENT_PROCESS, &at, &size, VIBEOS_NT_MEM_RELEASE);
}

void vibeos_rtl_page_guard(void *base) {
    uint64_t at = (uint64_t)(uintptr_t)base, size = 0x1000u;
    uint32_t old = 0;

    (void)NtProtectVirtualMemory(VIBEOS_NT_CURRENT_PROCESS, &at, &size, VIBEOS_NT_PAGE_NOACCESS, &old);
}

void *vibeos_rtl_image_base(void) {
    return (void *)(uintptr_t)vibeos_nt_rd64(vibeos_nt_rd64(vibeos_nt_teb() + VIBEOS_TEB_PEB) + VIBEOS_PEB_IMAGE_BASE);
}

void **vibeos_rtl_fls_slot(void) {
    return (void **)(uintptr_t)(vibeos_nt_teb() + VIBEOS_TEB_FLS_SLOTS);
}

/* RtlCreateUserThread(Process, SecurityDescriptor, CreateSuspended, ZeroBits,
 * StackReserve, StackCommit, Start, Parameter, Thread, ClientId): not a hook,
 * and here because it asks the kernel. The descriptor is not kept, as no
 * thread's is. */
RTL_API NTSTATUS_T RtlCreateUserThread(uint64_t process, void *descriptor, uint8_t suspended, uint32_t zero_bits,
                                       size_t reserve, size_t commit, void *start, void *param, uint64_t *thread,
                                       uint64_t *client) {
    uint64_t h = 0, info[6] = { 0 };   /* THREAD_BASIC_INFORMATION: the client id is its third and fourth */
    NTSTATUS_T st;

    (void)descriptor;
    st = NtCreateThreadEx(&h, 0x001FFFFFu /* THREAD_ALL_ACCESS */, 0, process, start, param,
                          suspended ? 1u /* CREATE_SUSPENDED */ : 0u, zero_bits, commit, reserve, 0);
    if (st != VIBEOS_STATUS_SUCCESS) {
        return st;
    }
    if (client && NtQueryInformationThread(h, 0u, info, sizeof(info), 0) == VIBEOS_STATUS_SUCCESS) {
        client[0] = info[2];
        client[1] = info[3];
    }
    if (thread) {
        *thread = h;
    } else {
        (void)NtClose(h);
    }
    return st;
}
