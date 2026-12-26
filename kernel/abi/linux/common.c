/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Linux ABI: what several of the handlers share.
 *
 * Lifted out of arch_hw.c (C4 stage 3). The per-process address-space lock that
 * used to sit here went back to the architecture in A2 as ks_mm_lock: it opens
 * an interrupt window while it spins, which is a statement about the machine. */

#include "linux_internal.h"

/* Moved by every write to a file, from any core. An exec's lane keeps the bytes
 * of the last program it staged, and they are that program's for as long as
 * this has not moved since before they were read (#249). */
uint32_t g_exec_cache_gen;

void linux_exec_cache_drop(void) {
    __atomic_add_fetch(&g_exec_cache_gen, 1u, __ATOMIC_ACQ_REL);
}
