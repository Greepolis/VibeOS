/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef VIBEOS_BOOT_MEM_H
#define VIBEOS_BOOT_MEM_H

#include <stddef.h>

/* freestanding_runtime.c's. Not <string.h>: Clang builds the loader for a
 * Windows target, for which this machine has no C library headers. */
void *memcpy(void *dest, const void *src, size_t n);
void *memset(void *dest, int c, size_t n);
int memcmp(const void *a, const void *b, size_t n);

#endif
