/* SPDX-License-Identifier: GPL-3.0-or-later */
/* A DLL with thread-local storage of its own (WO-009): hello.exe loads it with
 * LoadLibrary, when the process has threads already, and asks what each of its
 * threads finds. No C runtime supplies _tls_used, so the directory is written
 * here, as hello.c's is. */

#include "vibeos_ntdll.h"

__attribute__((section(".tls$AAA"))) volatile uint64_t g_var = 0xD115u;
__attribute__((section(".tls$ZZZ"))) uint8_t g_end;
uint32_t _tls_index = 0xFFFFFFFFu;

/* How often each was called with each reason: the TLS callback, then DllMain. */
static volatile uint32_t g_heard[2][4];

static void callback(uint64_t base, uint32_t reason, void *unused) {
    (void)base;
    (void)unused;
    (void)__atomic_add_fetch(&g_heard[0][reason & 3u], 1u, __ATOMIC_RELAXED);
}

static void (*const g_callbacks[2])(uint64_t, uint32_t, void *) = { callback, 0 };
const struct {
    uint64_t start, end, index, callbacks;
    uint32_t zero, flags;
} _tls_used = {
    (uint64_t)(uintptr_t)&g_var, (uint64_t)(uintptr_t)&g_end,
    (uint64_t)(uintptr_t)&_tls_index, (uint64_t)(uintptr_t)g_callbacks, 0, 0,
};

/* The calling thread's variable: what it holds, and then `value` in it. */
__declspec(dllexport) uint64_t tlsdll_swap(uint64_t value) {
    uint64_t *array = (uint64_t *)(uintptr_t)vibeos_nt_rd64(vibeos_nt_teb() + VIBEOS_TEB_TLS_POINTER);
    volatile uint64_t *v = (volatile uint64_t *)(uintptr_t)(array[_tls_index] +
                                                            ((uint64_t)(uintptr_t)&g_var - _tls_used.start));
    const uint64_t was = *v;

    *v = value;
    return was;
}

__declspec(dllexport) uint32_t tlsdll_heard(uint32_t who, uint32_t reason) {
    return g_heard[who & 1u][reason & 3u];
}

int vibeos_tlsdll_main(uint64_t instance, uint32_t reason, void *reserved) {
    (void)instance;
    (void)reserved;
    (void)__atomic_add_fetch(&g_heard[1][reason & 3u], 1u, __ATOMIC_RELAXED);
    /* Its block is there before it is asked anything. */
    return reason != 1u || tlsdll_swap(0xD115u) == 0xD115u;
}
