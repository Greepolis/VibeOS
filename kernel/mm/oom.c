/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Which process ends when memory does: see vibeos/oom.h. */
#include "vibeos/oom.h"

int vibeos_oom_pick(const vibeos_oom_candidate_t *c, uint32_t n, uint64_t self) {
    uint32_t i, most = 0;
    int pick = -1;

    for (i = 0; i < n; i++) {
        if (c[i].root == self && c[i].pages > most) {
            most = c[i].pages;   /* a tie is the asker's to lose */
        }
    }
    for (i = 0; i < n; i++) {
        if (c[i].root != self && !c[i].spared && c[i].pages > most) {
            most = c[i].pages;
            pick = (int)i;
        }
    }
    return pick;
}
