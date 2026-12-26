/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Which process ends when memory does (kernel/mm/oom.c), and the count it is
 * chosen by (vibeos_rmap_root_pages). */
#include <stdio.h>
#include <string.h>

#include "vibeos/oom.h"

static int g_bad;

static void expect(int ok, const char *what) {
    if (!ok) {
        printf("FAIL:oom %s\n", what);
        g_bad = 1;
    }
}

int test_oom(void) {
    const vibeos_oom_candidate_t c[] = {
        {0x1000u, 90000u, 1}, {0x2000u, 40u, 0}, {0x3000u, 7000u, 0}, {0x4000u, 7001u, 0}, {0x2000u, 40u, 0},
    };

    g_bad = 0;
    expect(vibeos_oom_pick(c, 5, 0x2000u) == 3, "the largest ends, not the one that asked");
    expect(vibeos_oom_pick(c, 3, 0x2000u) == 2 && vibeos_oom_pick(c, 1, 0x2000u) == -1, "and never init");
    expect(vibeos_oom_pick(c, 5, 0x4000u) == -1, "the one that asked, when it is the largest");
    {
        const vibeos_oom_candidate_t tie[] = {{0x1000u, 5u, 0}, {0x2000u, 5u, 0}};

        expect(vibeos_oom_pick(tie, 2, 0x2000u) == -1 && vibeos_oom_pick(tie, 2, 0x1000u) == -1,
               "of two alike, the one that asked: nobody ends for a page another had no more right to");
    }
    expect(vibeos_oom_pick(c, 0, 0x2000u) == -1, "nobody, of nobody");
    return g_bad ? -1 : 0;
}
