/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef VIBEOS_SIGQUEUE_H
#define VIBEOS_SIGQUEUE_H

#include <stdint.h>
#include "vibeos/siginfo.h"

/* Signals waiting behind one of the same number (M-271).
 *
 * A task's pending signals are a bit each with one record beside it, and for
 * the first thirty-one that is the contract: SIGCHLD raised twice before it is
 * taken is taken once. A real-time signal is a message: each one sent is taken,
 * in the order sent, with the value it was sent with. The first stays in the
 * bit's own record, where everything that looks at pending signals looks; the
 * ones after it wait here, and taking one brings up the next.
 *
 * One table for the machine with a lock of its own: a sender on any core adds,
 * the owner takes. It is called with the task's signal lock held, and encloses
 * no other. */

#define VIBEOS_SIG_RT_FIRST 32u      /* Linux's SIGRTMIN, before a C library takes its own */
#define VIBEOS_SIGQ_MAX 512u
#define VIBEOS_SIGQ_PER_TASK 128u    /* a quarter: no task's backlog is everybody's */

void vibeos_sigq_set_lock(void (*l)(void), void (*u)(void));
void vibeos_sigq_reset(void);

/* Put one behind the pending one; -1 if there is no room. An expiry of a timer
 * whose signal is waiting already is an overrun of that signal, not another. */
int vibeos_sigq_add(int slot, uint32_t sig, const vibeos_siginfo_t *info);
/* The oldest `sig` waiting for `slot`; 1 if there was one. */
int vibeos_sigq_take(int slot, uint32_t sig, vibeos_siginfo_t *out);
/* Forget what waits for `slot` among `mask` (bit n is signal n). */
void vibeos_sigq_drop(int slot, uint64_t mask);
/* How many wait for `slot`. */
uint32_t vibeos_sigq_count(int slot);

#endif
