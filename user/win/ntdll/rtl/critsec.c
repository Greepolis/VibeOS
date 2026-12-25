/* SPDX-License-Identifier: GPL-3.0-or-later */
/* RTL_CRITICAL_SECTION (docs/abi/windows.md W2).
 *
 * The structure is Windows' (40 bytes on x64), because programs and Wine's tests
 * read its fields: LockCount is -1 while free and counts the owner's recursion
 * above that, RecursionCount is how many times the owner has entered, and
 * OwningThread is the TEB's ClientId.UniqueThread.
 *
 * A thread that finds the section held counts itself into LockCount and sleeps;
 * the owner that leaves finds the count and wakes one sleeper, whose section it
 * then is - nobody can slip in between, because LockCount never went back to -1
 * (platform_win.c: the process's keyed event, under the section's address, where
 * neither side can be too early for the other).
 *
 * Until 2026-12-25 a second thread here ended the process, a line from when a
 * process had one: kernel32 had been given a waiting section of its own in W5,
 * and this one was still what SleepConditionVariableCS left and entered - so a
 * program's first contended condition variable killed it, and a leave that woke
 * nobody left kernel32's sleepers asleep (M-339). There is one now, and
 * kernel32's calls are these. */

#include "rtl_internal.h"

vibeos_ntstatus_t RtlInitializeCriticalSection(vibeos_rtl_critical_section_t *cs) {
    vibeos_rtl_critical_section_debug_t *dbg;

    dbg = (vibeos_rtl_critical_section_debug_t *)vibeos_rtl_alloc(sizeof(*dbg));
    if (!dbg) {
        return VIBEOS_RTL_ST(VIBEOS_STATUS_NO_MEMORY);
    }
    memset(dbg, 0, sizeof(*dbg));
    dbg->CriticalSection = cs;
    dbg->ProcessLocksList.Flink = &dbg->ProcessLocksList;
    dbg->ProcessLocksList.Blink = &dbg->ProcessLocksList;
    cs->DebugInfo = dbg;
    cs->LockCount = -1;
    cs->RecursionCount = 0;
    cs->OwningThread = 0;
    cs->LockSemaphore = 0;
    cs->SpinCount = 0;
    return VIBEOS_RTL_ST(VIBEOS_STATUS_SUCCESS);
}

vibeos_ntstatus_t RtlDeleteCriticalSection(vibeos_rtl_critical_section_t *cs) {
    if (cs->DebugInfo && cs->DebugInfo != (void *)(uintptr_t)-1) {   /* -1: made without one */
        vibeos_rtl_free(cs->DebugInfo);
    }
    /* Windows leaves the structure unusable rather than zeroed; zeroed is
     * unusable too (LockCount 0 reads as held) and does not keep a pointer into
     * freed memory. */
    memset(cs, 0, sizeof(*cs));
    return VIBEOS_RTL_ST(VIBEOS_STATUS_SUCCESS);
}

vibeos_ntstatus_t RtlEnterCriticalSection(vibeos_rtl_critical_section_t *cs) {
    void *me = vibeos_rtl_current_thread();

    /* Only this thread ever stores its own id there, so reading it is no race. */
    if (__atomic_load_n(&cs->OwningThread, __ATOMIC_RELAXED) == me) {
        (void)__atomic_add_fetch(&cs->LockCount, 1, __ATOMIC_ACQ_REL);
        cs->RecursionCount++;
        return VIBEOS_RTL_ST(VIBEOS_STATUS_SUCCESS);
    }
    if (__atomic_add_fetch(&cs->LockCount, 1, __ATOMIC_ACQ_REL) != 0) {
        vibeos_rtl_section_wait(cs);
    }
    __atomic_store_n(&cs->OwningThread, me, __ATOMIC_RELAXED);
    cs->RecursionCount = 1;
    return VIBEOS_RTL_ST(VIBEOS_STATUS_SUCCESS);
}

vibeos_boolean_t RtlTryEnterCriticalSection(vibeos_rtl_critical_section_t *cs) {
    void *me = vibeos_rtl_current_thread();
    int32_t nobody = -1;

    if (__atomic_load_n(&cs->OwningThread, __ATOMIC_RELAXED) == me) {
        (void)__atomic_add_fetch(&cs->LockCount, 1, __ATOMIC_ACQ_REL);
        cs->RecursionCount++;
        return 1;
    }
    if (!__atomic_compare_exchange_n(&cs->LockCount, &nobody, 0, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        return 0;
    }
    __atomic_store_n(&cs->OwningThread, me, __ATOMIC_RELAXED);
    cs->RecursionCount = 1;
    return 1;
}

vibeos_ntstatus_t RtlLeaveCriticalSection(vibeos_rtl_critical_section_t *cs) {
    if (--cs->RecursionCount > 0) {
        (void)__atomic_sub_fetch(&cs->LockCount, 1, __ATOMIC_ACQ_REL);   /* still ours, one level less */
        return VIBEOS_RTL_ST(VIBEOS_STATUS_SUCCESS);
    }
    __atomic_store_n(&cs->OwningThread, (void *)0, __ATOMIC_RELAXED);
    if (__atomic_sub_fetch(&cs->LockCount, 1, __ATOMIC_ACQ_REL) >= 0) {
        vibeos_rtl_section_wake(cs);   /* somebody wanted it: hand it on */
    }
    return VIBEOS_RTL_ST(VIBEOS_STATUS_SUCCESS);
}
