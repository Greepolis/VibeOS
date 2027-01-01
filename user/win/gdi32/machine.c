/* SPDX-License-Identifier: GPL-3.0-or-later */
/* What gdi32's other files ask of Windows: memory, the thread's last error, and a copy
 * that can be refused. Everything else of the DLL is portable (gdi.h). */

#include "gdi.h"
#include "vibeos_ntdll.h"

/* The compiler calls these for a structure; written out so that it cannot turn them into
 * calls of themselves. */
void *memset(void *d, int c, size_t n) {
    void *to = d;

    __asm__ __volatile__("rep stosb" : "+D"(to), "+c"(n) : "a"(c) : "memory");
    return d;
}

void *memcpy(void *d, const void *s, size_t n) {
    void *to = d;

    __asm__ __volatile__("rep movsb" : "+D"(to), "+S"(s), "+c"(n) : : "memory");
    return d;
}

static void *heap(void) {
    return (void *)(uintptr_t)vibeos_nt_rd64(vibeos_nt_rd64(vibeos_nt_teb() + VIBEOS_TEB_PEB) +
                                              VIBEOS_PEB_PROCESS_HEAP);
}

void *ga_alloc(size_t n) { return RtlAllocateHeap(heap(), 8u /* HEAP_ZERO_MEMORY */, n); }

void ga_free(void *p) {
    if (p) {
        (void)RtlFreeHeap(heap(), 0, p);
    }
}

void gh_error(uint32_t e) {
    __asm__ __volatile__("movl %0, %%gs:%c1" : : "r"(e), "i"(VIBEOS_TEB_LAST_ERROR) : "memory");
}

/* Windows copies under an exception handler and answers ERROR_NOACCESS for a buffer it
 * cannot write; gdiobj passes a small integer as the buffer on purpose. Here the kernel is
 * asked to copy, which refuses the same. */
int gh_copy_out(void *to, const void *from, uint32_t n) {
    return NtWriteVirtualMemory(VIBEOS_NT_CURRENT_PROCESS, (uint64_t)(uintptr_t)to, from, n, 0) == VIBEOS_STATUS_SUCCESS;
}

int vibeos_gdi32_main(uint64_t instance, uint32_t reason, void *reserved) {
    (void)instance;
    (void)reserved;
    if (reason == 1u) {   /* DLL_PROCESS_ATTACH */
        gdi_start();
    }
    return 1;
}
