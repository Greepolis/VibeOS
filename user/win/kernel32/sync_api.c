/* SPDX-License-Identifier: GPL-3.0-or-later */
/* kernel32's slim locks, condition variables, one-time initialisation and
 * waits on an address: ntdll's (rtl/waitaddr.c), under Win32's names, with its
 * milliseconds and its errors. */

#pragma GCC optimize("no-tree-loop-distribute-patterns")

#include "vibeos_ntdll.h"

typedef int32_t BOOL32;

void SetLastError(uint32_t e);

static BOOL32 answer(vibeos_ntstatus_t st) {
    if (st == 0) {
        return 1;
    }
    SetLastError(st == (vibeos_ntstatus_t)VIBEOS_STATUS_TIMEOUT ? 1460u /* ERROR_TIMEOUT */
                                                               : RtlNtStatusToDosError(st));
    return 0;
}

static const int64_t *wait_time(uint32_t ms, int64_t *t) {
    *t = -(int64_t)ms * 10000;
    return ms == 0xFFFFFFFFu ? 0 : t;
}

void InitializeSRWLock(uint32_t *lock) {
    RtlInitializeSRWLock(lock);
}

void AcquireSRWLockExclusive(uint32_t *lock) {
    RtlAcquireSRWLockExclusive(lock);
}

uint8_t TryAcquireSRWLockExclusive(uint32_t *lock) {
    return RtlTryAcquireSRWLockExclusive(lock);
}

void ReleaseSRWLockExclusive(uint32_t *lock) {
    RtlReleaseSRWLockExclusive(lock);
}

void AcquireSRWLockShared(uint32_t *lock) {
    RtlAcquireSRWLockShared(lock);
}

uint8_t TryAcquireSRWLockShared(uint32_t *lock) {
    return RtlTryAcquireSRWLockShared(lock);
}

void ReleaseSRWLockShared(uint32_t *lock) {
    RtlReleaseSRWLockShared(lock);
}

void InitializeConditionVariable(uint32_t *cv) {
    RtlInitializeConditionVariable(cv);
}

void WakeConditionVariable(uint32_t *cv) {
    RtlWakeConditionVariable(cv);
}

void WakeAllConditionVariable(uint32_t *cv) {
    RtlWakeAllConditionVariable(cv);
}

BOOL32 SleepConditionVariableCS(uint32_t *cv, void *cs, uint32_t ms) {
    int64_t t;

    return answer(RtlSleepConditionVariableCS(cv, cs, wait_time(ms, &t)));
}

BOOL32 SleepConditionVariableSRW(uint32_t *cv, uint32_t *lock, uint32_t ms, uint32_t flags) {
    int64_t t;

    return answer(RtlSleepConditionVariableSRW(cv, lock, wait_time(ms, &t), flags));
}

BOOL32 WaitOnAddress(const volatile void *address, const void *compare, size_t size, uint32_t ms) {
    int64_t t;

    return answer(RtlWaitOnAddress(address, compare, size, wait_time(ms, &t)));
}

void WakeByAddressSingle(const void *address) {
    RtlWakeAddressSingle(address);
}

void WakeByAddressAll(const void *address) {
    RtlWakeAddressAll(address);
}

void InitOnceInitialize(uint64_t *once) {
    RtlRunOnceInitialize(once);
}

BOOL32 InitOnceBeginInitialize(uint64_t *once, uint32_t flags, BOOL32 *pending, void **context) {
    vibeos_ntstatus_t st = RtlRunOnceBeginInitialize(once, flags, context);

    if (st == 0 || st == (vibeos_ntstatus_t)VIBEOS_STATUS_PENDING) {
        *pending = st != 0;
        return 1;
    }
    return answer(st);
}

BOOL32 InitOnceComplete(uint64_t *once, uint32_t flags, void *context) {
    return answer(RtlRunOnceComplete(once, flags, context));
}

/* A failure is the function's own, with whatever error it set. */
BOOL32 InitOnceExecuteOnce(uint64_t *once, vibeos_run_once_fn_t *fn, void *parameter, void **context) {
    return RtlRunOnceExecuteOnce(once, fn, parameter, context) == 0;
}
