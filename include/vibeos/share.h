/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef VIBEOS_SHARE_H
#define VIBEOS_SHARE_H

#include <stdint.h>

/* May user `uid`, holding `mine` of a machine-wide pool of `max` in which the
 * users but root hold `users` together, not have `want` more? A share a process
 * is no bound - a program forks - so a user stops at half, and an eighth is
 * root's (M-266, M-284). Root has only the process's share. */
static inline int vibeos_share_refused(uint32_t uid, uint32_t mine, uint32_t users, uint32_t want, uint32_t max) {
    return uid != 0u && (mine + want > max / 2u || users + want > max - max / 8u);
}

#endif
