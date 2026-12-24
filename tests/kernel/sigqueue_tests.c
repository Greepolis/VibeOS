/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Host tests for the real-time signals in line (kernel/sched/sigqueue.c, M-271).
 *
 * The cases, then a long random run against a model that is nothing but a list
 * per task and signal. */

#include <stdio.h>
#include <string.h>

#include "vibeos/mbz.h"
#include "vibeos/sigqueue.h"

int test_sigqueue(void);

static int g_fail;
static int g_held;

static void expect(int cond, const char *what) {
    if (!cond) {
        printf("FAIL:sigqueue %s\n", what);
        g_fail = 1;
    }
}

static void t_lock(void) { g_held++; }
static void t_unlock(void) { g_held--; }

static vibeos_siginfo_t told(uint32_t from, int32_t code, uint64_t value) {
    vibeos_siginfo_t i;

    memset(&i, 0, sizeof(i));
    i.from = from;
    i.code = code;
    i.addr = value;
    return i;
}

static int put(int slot, uint32_t sig, uint64_t value) {
    vibeos_siginfo_t i = told(VIBEOS_SIG_FROM_QUEUE, -1, value);

    return vibeos_sigq_add(slot, sig, &i);
}

static uint64_t get(int slot, uint32_t sig) {
    vibeos_siginfo_t i;

    return vibeos_sigq_take(slot, sig, &i) ? i.addr : 0u;
}

static uint32_t rnd(uint64_t *s) {
    *s = *s * 6364136223846793005ull + 1442695040888963407ull;
    return (uint32_t)(*s >> 33);
}

static void against_a_model(uint64_t seed) {
    static uint64_t model[6][3][VIBEOS_SIGQ_PER_TASK];
    static uint32_t n[6][3];
    uint64_t s = seed, value = 0;
    uint32_t step, a, b;

    memset(n, 0, sizeof(n));
    vibeos_sigq_reset();
    for (step = 0; step < 20000u && !g_fail; step++) {
        uint32_t mine, all = 0;

        a = rnd(&s) % 6u;
        b = rnd(&s) % 3u;
        mine = n[a][0] + n[a][1] + n[a][2];
        {
            uint32_t k;
            for (k = 0; k < 6u; k++) {
                all += n[k][0] + n[k][1] + n[k][2];
            }
        }
        switch (rnd(&s) % 40u) {
        case 0:
            vibeos_sigq_drop((int)a, 1ull << (34u + b));
            n[a][b] = 0;
            break;
        case 1:
            vibeos_sigq_drop((int)a, ~0ull);
            n[a][0] = n[a][1] = n[a][2] = 0;
            break;
        default:
            if (rnd(&s) % 100u < 60u) {
                int room = mine < VIBEOS_SIGQ_PER_TASK && all < VIBEOS_SIGQ_MAX;

                value++;
                if ((put((int)a, 34u + b, value) == 0) != room) {
                    expect(0, "room is exactly the task's share and the table's");
                } else if (room) {
                    model[a][b][n[a][b]++] = value;
                }
            } else {
                uint64_t want = n[a][b] ? model[a][b][0] : 0u;

                expect(get((int)a, 34u + b) == want, "the oldest of that task and signal");
                if (n[a][b]) {
                    memmove(&model[a][b][0], &model[a][b][1], --n[a][b] * sizeof(uint64_t));
                }
            }
        }
        expect(vibeos_sigq_count((int)a) == n[a][0] + n[a][1] + n[a][2], "the count is the model's");
    }
    if (g_fail) {
        printf("FAIL:sigqueue seed=%llu step=%u\n", (unsigned long long)seed, step);
    }
}

int test_sigqueue(void) {
    vibeos_siginfo_t i, out;
    uint32_t k;

    g_fail = 0;
    vibeos_sigq_set_lock(t_lock, t_unlock);
    vibeos_sigq_reset();

    expect(put(3, 34, 1) == 0 && put(3, 34, 2) == 0 && put(3, 35, 3) == 0 && put(4, 34, 4) == 0, "four go in line");
    expect(get(3, 34) == 1 && get(3, 34) == 2 && get(3, 34) == 0, "one signal's come in the order sent");
    expect(get(3, 35) == 3 && get(4, 34) == 4, "another signal's and another task's are theirs");
    expect(put(3, 10, 1) == -1, "an ordinary signal is a bit, not a line");

    for (k = 0; k < VIBEOS_SIGQ_PER_TASK; k++) {
        expect(put(5, 40, k + 1u) == 0, "up to a task's share");
    }
    expect(put(5, 41, 9) == -1 && put(6, 40, 9) == 0, "past it is refused, to that task alone");
    vibeos_sigq_drop(5, ~0ull);
    expect(vibeos_sigq_count(5) == 0 && vibeos_sigq_count(6) == 1, "a task's end gives its places back");

    i = told(VIBEOS_SIG_FROM_TIMER, 2, 0);
    vibeos_sigq_reset();
    expect(vibeos_sigq_add(1, 34, &i) == 0 && vibeos_sigq_add(1, 34, &i) == 0 && vibeos_sigq_count(1) == 1 &&
           vibeos_sigq_take(1, 34, &out) == 1 && out.status == 1,
           "a timer whose signal is waiting has overrun, not queued another");
    expect(g_held == 0, "every lock taken is given back");

    {
        uint64_t before = vibeos_mbz_count(VIBEOS_MBZ_SIGQ_UNLOCKED);

        vibeos_sigq_set_lock(0, 0);
        (void)put(1, 34, 1);
        expect(vibeos_mbz_count(VIBEOS_MBZ_SIGQ_UNLOCKED) == before + 1u, "a call with no lock is counted as sigq_unlocked");
        vibeos_sigq_set_lock(t_lock, t_unlock);
    }
    for (k = 1; k <= 8u; k++) {
        against_a_model(k);
    }
    vibeos_sigq_reset();
    return g_fail;
}
