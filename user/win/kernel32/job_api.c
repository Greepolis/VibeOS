/* SPDX-License-Identifier: GPL-3.0-or-later */
/* kernel32's job objects: the NT services under Win32's names. Making and
 * opening one by name is kernel32.c's, with the other objects'. */

#include "vibeos_ntdll.h"

typedef int32_t BOOL32;

#define NAME_CHARS 260u

void SetLastError(uint32_t e);
uint64_t CreateJobObjectW(const void *sa, const uint16_t *name);
uint64_t OpenJobObjectW(uint32_t access, BOOL32 inherit, const uint16_t *name);

static BOOL32 done(NTSTATUS_T st) {
    if ((uint32_t)st >= 0x80000000u) {
        SetLastError(RtlNtStatusToDosError(st));
        return 0;
    }
    return 1;
}

/* `name` as wide characters in `w`; 0, and the error, for one too long. */
static int wide(const char *name, uint16_t *w) {
    uint32_t n = 0, got = 0;

    while (name[n]) {
        n++;
    }
    if (n >= NAME_CHARS) {
        SetLastError(206u /* ERROR_FILENAME_EXCED_RANGE */);
        return 0;
    }
    (void)RtlMultiByteToUnicodeN(w, 2u * (NAME_CHARS - 1u), &got, name, n);
    w[got / 2u] = 0;
    return 1;
}

uint64_t CreateJobObjectA(const void *sa, const char *name) {
    uint16_t w[NAME_CHARS];

    return name && !wide(name, w) ? 0 : CreateJobObjectW(sa, name ? w : 0);
}

uint64_t OpenJobObjectA(uint32_t access, BOOL32 inherit, const char *name) {
    uint16_t w[NAME_CHARS];

    return name && !wide(name, w) ? 0 : OpenJobObjectW(access, inherit, name ? w : 0);
}

BOOL32 AssignProcessToJobObject(uint64_t job, uint64_t process) {
    return done(NtAssignProcessToJobObject(job, process));
}

BOOL32 IsProcessInJob(uint64_t process, uint64_t job, BOOL32 *in) {
    const NTSTATUS_T st = NtIsProcessInJob(process, job);

    if (!done(st)) {
        return 0;
    }
    *in = (uint32_t)st == VIBEOS_STATUS_PROCESS_IN_JOB;
    return 1;
}

BOOL32 TerminateJobObject(uint64_t job, uint32_t code) { return done(NtTerminateJobObject(job, code)); }

BOOL32 QueryInformationJobObject(uint64_t job, uint32_t cls, void *buf, uint32_t len, uint32_t *ret) {
    return done(NtQueryInformationJobObject(job, cls, buf, len, ret));
}

BOOL32 SetInformationJobObject(uint64_t job, uint32_t cls, const void *buf, uint32_t len) {
    return done(NtSetInformationJobObject(job, cls, buf, len));
}
