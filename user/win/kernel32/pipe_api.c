/* SPDX-License-Identifier: GPL-3.0-or-later */
/* kernel32's pipes (WO-013): NtCreateNamedPipeFile and the pipes' own controls
 * under Win32's names. An anonymous pipe is a named one, by a name nobody else
 * has, as Windows makes it. */

#pragma GCC optimize("no-tree-loop-distribute-patterns")

#include "vibeos_ntdll.h"

typedef int32_t BOOL32;

#define INVALID_HANDLE 0xFFFFFFFFFFFFFFFFull
#define OPEN_READ  (0x80000000u | VIBEOS_SYNCHRONIZE | 0x100u)   /* GENERIC_READ, and to set how it reads */
#define OPEN_WRITE (0x40000000u | VIBEOS_SYNCHRONIZE | 0x80u)    /* GENERIC_WRITE, and to ask */
#define DEFAULT_SIZE 4096u

void SetLastError(uint32_t e);
uint64_t CreateFileW(const uint16_t *name, uint32_t access, uint32_t share, const void *sa, uint32_t disposition,
                     uint32_t flags, uint64_t template_file);
BOOL32 CloseHandle(uint64_t h);
BOOL32 ReadFile(uint64_t h, void *buf, uint32_t len, uint32_t *read, void *overlapped);
BOOL32 WriteFile(uint64_t h, const void *buf, uint32_t len, uint32_t *written, void *overlapped);
uint32_t GetCurrentProcessId(void);

uint64_t GetProcessHeap(void);

static void *process_heap(void) { return (void *)(uintptr_t)GetProcessHeap(); }

static BOOL32 refuse(uint32_t e) {
    SetLastError(e);
    return 0;
}

static BOOL32 answer(vibeos_ntstatus_t st) {
    return st == 0 ? 1 : refuse(RtlNtStatusToDosError(st));
}

/* An ANSI name, in Unicode; false for one too long to be a pipe's. */
static int widen(const char *a, uint16_t *w, uint32_t cap) {
    vibeos_ustring_t u;
    vibeos_astring_t s;

    RtlInitAnsiString(&s, a);
    u.Length = 0;
    u.MaximumLength = (uint16_t)(2u * cap);
    u.Buffer = w;
    return RtlAnsiStringToUnicodeString(&u, &s, 0) == 0;
}

/* OBJECT_ATTRIBUTES for `name`: a pipe's name has no case. */
static void named(uint8_t oa[VIBEOS_OA_SIZE], vibeos_ustring_t *name, const void *sa) {
    uint32_t i;

    for (i = 0; i < VIBEOS_OA_SIZE; i++) {
        oa[i] = 0;
    }
    *(uint32_t *)(oa + VIBEOS_OA_LENGTH) = VIBEOS_OA_SIZE;
    *(uint64_t *)(oa + VIBEOS_OA_OBJECT_NAME) = (uint64_t)(uintptr_t)name;
    *(uint32_t *)(oa + VIBEOS_OA_ATTRIBUTES) =
        VIBEOS_OBJ_CASE_INSENSITIVE | (sa && ((const uint32_t *)sa)[4] ? VIBEOS_OBJ_INHERIT : 0u);
}

BOOL32 CreatePipe(uint64_t *rd, uint64_t *wr, const void *sa, uint32_t size) {
    static volatile uint32_t serial;
    uint16_t text[64];
    uint8_t oa[VIBEOS_OA_SIZE];
    vibeos_ustring_t name;
    vibeos_nt_iosb_t iosb;
    int64_t wait = -1200000000ll;
    vibeos_ntstatus_t st;
    uint32_t n[2], i, k, at = 0;
    static const char stem[] = "\\??\\pipe\\Win32.Pipes.";

    while (stem[at]) {
        text[at] = (uint16_t)stem[at];
        at++;
    }
    n[0] = GetCurrentProcessId();
    n[1] = __atomic_add_fetch(&serial, 1u, __ATOMIC_RELAXED);
    for (k = 0; k < 2u; k++) {
        for (i = 0; i < 8u; i++) {
            text[at++] = (uint16_t)"0123456789abcdef"[(n[k] >> (28u - 4u * i)) & 15u];
        }
        text[at++] = k ? 0 : '.';
    }
    RtlInitUnicodeString(&name, text);
    named(oa, &name, sa);
    size = size ? size : DEFAULT_SIZE;
    *rd = *wr = INVALID_HANDLE;
    /* The reader is the server; a client may only write. */
    st = NtCreateNamedPipeFile(rd, OPEN_READ, oa, &iosb, 2u, 2u /* FILE_CREATE */, 0x20u, 0, 0, 0, 1u, size, size,
                               &wait);
    if (st != 0) {
        *rd = INVALID_HANDLE;
        return answer(st);
    }
    st = NtCreateFile(wr, OPEN_WRITE, oa, &iosb, 0, 0, 0, 1u /* FILE_OPEN */, 0x60u, 0, 0);
    if (st != 0) {
        (void)NtClose(*rd);
        *rd = *wr = INVALID_HANDLE;
    }
    return answer(st);
}

uint64_t CreateNamedPipeW(const uint16_t *path, uint32_t open, uint32_t mode, uint32_t instances, uint32_t out,
                          uint32_t in, uint32_t wait_ms, const void *sa) {
    uint32_t direction = open & 3u, access = VIBEOS_SYNCHRONIZE | (open & 0x000C0000u), share = 0;
    uint8_t oa[VIBEOS_OA_SIZE];
    vibeos_ustring_t name;
    vibeos_nt_iosb_t iosb;
    int64_t wait = -(int64_t)(wait_ms ? wait_ms : 50u) * 10000;
    vibeos_ntstatus_t st;
    uint64_t h = INVALID_HANDLE;

    if (!path) {
        SetLastError(3u);   /* ERROR_PATH_NOT_FOUND */
        return INVALID_HANDLE;
    }
    if (direction == 0u || instances == 0u || instances > 255u || (mode & ~0xFu) != 0u ||
        (mode & 6u) == 2u /* reads messages of a pipe of bytes */) {
        SetLastError(87u);
        return INVALID_HANDLE;
    }
    if (direction & 1u) {   /* PIPE_ACCESS_INBOUND: the client writes */
        access |= 0x80000000u;
        share |= 2u;
    }
    if (direction & 2u) {
        access |= 0x40000000u;
        share |= 1u;
    }
    if (!RtlDosPathNameToNtPathName_U(path, &name, 0, 0)) {
        SetLastError(3u);
        return INVALID_HANDLE;
    }
    named(oa, &name, sa);
    st = NtCreateNamedPipeFile(&h, access, oa, &iosb, share, (open & 0x00080000u) ? 2u : 3u /* FIRST_PIPE_INSTANCE */,
                               (open & 0x40000000u) ? 0u : 0x20u, (mode & 4u) != 0u, (mode & 2u) != 0u, mode & 1u,
                               instances == 255u ? 0xFFFFFFFFu : instances, in, out, &wait);
    RtlFreeUnicodeString(&name);
    if (st != 0) {
        /* A name that is a path, and no pipe's. */
        SetLastError(st == (vibeos_ntstatus_t)VIBEOS_STATUS_OBJECT_NAME_INVALID ? 123u : RtlNtStatusToDosError(st));
        return INVALID_HANDLE;
    }
    SetLastError(iosb.information == 1u ? 183u /* ERROR_ALREADY_EXISTS */ : 0u);
    return h;
}

uint64_t CreateNamedPipeA(const char *path, uint32_t open, uint32_t mode, uint32_t instances, uint32_t out,
                          uint32_t in, uint32_t wait_ms, const void *sa) {
    uint16_t w[260];

    if (path && !widen(path, w, 260u)) {
        SetLastError(123u);
        return INVALID_HANDLE;
    }
    return CreateNamedPipeW(path ? w : 0, open, mode, instances, out, in, wait_ms, sa);
}

/* A control of `code`, its status block the caller's OVERLAPPED when there is
 * one. Over when it returns, unless the answer is PENDING: a listen's, on an end
 * that does not wait, with an OVERLAPPED to be told by. */
static vibeos_ntstatus_t control(uint64_t h, void *overlapped, uint32_t code, const void *in, uint32_t in_len,
                                 void *out, uint32_t out_len) {
    vibeos_nt_iosb_t own, *iosb = overlapped ? (vibeos_nt_iosb_t *)overlapped : &own;
    uint64_t event = overlapped ? ((const uint64_t *)overlapped)[3] & ~1ull : 0u;

    vibeos_ntstatus_t st;

    iosb->status = VIBEOS_STATUS_PENDING;
    st = NtFsControlFile(h, event, 0, overlapped && !(((const uint64_t *)overlapped)[3] & 1u) ? overlapped : 0, iosb, code, in, in_len, out, out_len);
    if (st == VIBEOS_STATUS_PENDING && !overlapped) {
        while ((*(const volatile uint64_t *)&own.status & 0xFFFFFFFFu) == VIBEOS_STATUS_PENDING) {
            (void)NtWaitForSingleObject(h, 0, 0);
        }
        st = (vibeos_ntstatus_t)own.status;
    }
    return st;
}

BOOL32 ConnectNamedPipe(uint64_t h, void *overlapped) {
    return answer(control(h, overlapped, VIBEOS_FSCTL_PIPE_LISTEN, 0, 0, 0, 0));
}

BOOL32 DisconnectNamedPipe(uint64_t h) {
    return answer(control(h, 0, VIBEOS_FSCTL_PIPE_DISCONNECT, 0, 0, 0, 0));
}

BOOL32 WaitNamedPipeW(const uint16_t *path, uint32_t ms) {
    struct {
        int64_t timeout;
        uint32_t bytes;
        uint8_t given;
        uint8_t pad;
        uint16_t name[128];
    } w;
    static const uint16_t root[] = { '\\', '\\', '.', '\\', 'p', 'i', 'p', 'e', '\\', 0 };
    vibeos_ustring_t name;
    vibeos_ntstatus_t st;
    uint64_t h;
    uint32_t i, n;

    if (!path || !RtlDosPathNameToNtPathName_U(path, &name, 0, 0)) {
        return refuse(3u);
    }
    n = name.Length / 2u;
    /* \??\pipe\ and something. */
    if (n <= 9u || n - 9u > 128u || (name.Buffer[4] | 32u) != 'p' || (name.Buffer[5] | 32u) != 'i' ||
        (name.Buffer[6] | 32u) != 'p' || (name.Buffer[7] | 32u) != 'e' || name.Buffer[8] != '\\') {
        RtlFreeUnicodeString(&name);
        return refuse(3u);
    }
    for (i = 9u; i < n; i++) {
        w.name[i - 9u] = name.Buffer[i];
    }
    RtlFreeUnicodeString(&name);
    w.bytes = 2u * (n - 9u);
    w.given = ms != 0u;   /* NMPWAIT_USE_DEFAULT_WAIT is the pipe's own */
    w.pad = 0;
    w.timeout = ms == 0xFFFFFFFFu ? INT64_MIN : ms == 1u ? 0 : -(int64_t)ms * 10000;   /* 1: NMPWAIT_NOWAIT */
    h = CreateFileW(root, 0x80u, 3u, 0, 3u, 0, 0);
    if (h == INVALID_HANDLE) {
        return 0;
    }
    st = control(h, 0, VIBEOS_FSCTL_PIPE_WAIT, &w, VIBEOS_NT_PIPE_WAIT_NAME + w.bytes, 0, 0);
    (void)NtClose(h);
    return answer(st);
}

BOOL32 WaitNamedPipeA(const char *path, uint32_t ms) {
    uint16_t w[260];

    return !path || !widen(path, w, 260u) ? refuse(3u) : WaitNamedPipeW(w, ms);
}

BOOL32 PeekNamedPipe(uint64_t h, void *buf, uint32_t len, uint32_t *read, uint32_t *there, uint32_t *left) {
    uint8_t small[256], *b = small;
    vibeos_nt_iosb_t iosb = { 0, 0 };
    vibeos_ntstatus_t st;
    uint32_t i, got, size = VIBEOS_NT_PIPE_PEEK_DATA + (buf ? len : 0u);

    if (size > sizeof(small)) {
        b = (uint8_t *)RtlAllocateHeap(process_heap(), 0, size);
        if (!b) {
            return refuse(8u);
        }
    }
    st = NtFsControlFile(h, 0, 0, 0, &iosb, VIBEOS_FSCTL_PIPE_PEEK, 0, 0, b, size);
    if (st == (vibeos_ntstatus_t)VIBEOS_STATUS_BUFFER_OVERFLOW) {
        st = 0;   /* more than was asked to see: Win32 says so in the counts alone */
    }
    if (st == 0) {
        got = (uint32_t)iosb.information - VIBEOS_NT_PIPE_PEEK_DATA;
        for (i = 0; buf && i < got; i++) {
            ((uint8_t *)buf)[i] = b[VIBEOS_NT_PIPE_PEEK_DATA + i];
        }
        if (read) {
            *read = got;
        }
        if (there) {
            *there = *(const uint32_t *)(const void *)(b + 4);
        }
        if (left) {
            uint32_t message = *(const uint32_t *)(const void *)(b + 12);

            *left = message > got ? message - got : 0u;
        }
    }
    if (b != small) {
        (void)RtlFreeHeap(process_heap(), 0, b);
    }
    return answer(st);
}

BOOL32 SetNamedPipeHandleState(uint64_t h, const uint32_t *mode, const uint32_t *collect, const uint32_t *collect_ms) {
    vibeos_nt_iosb_t iosb;
    uint32_t how[2];

    (void)collect;      /* a remote pipe's; every one here is local */
    (void)collect_ms;
    if (!mode) {
        return 1;
    }
    if (*mode & ~3u) {
        return refuse(87u);
    }
    how[0] = (*mode & 2u) != 0u;
    how[1] = *mode & 1u;
    return answer(NtSetInformationFile(h, &iosb, how, sizeof(how), VIBEOS_NT_FILE_PIPE));
}

BOOL32 GetNamedPipeInfo(uint64_t h, uint32_t *flags, uint32_t *out, uint32_t *in, uint32_t *instances) {
    vibeos_nt_iosb_t iosb;
    uint32_t b[10];
    vibeos_ntstatus_t st = NtQueryInformationFile(h, &iosb, b, sizeof(b), VIBEOS_NT_FILE_PIPE_LOCAL);

    if (st != 0) {
        return answer(st);
    }
    if (flags) {
        *flags = (b[9] ? 1u : 0u) | (b[0] ? 4u : 0u);
    }
    if (in) {
        *in = b[4];
    }
    if (out) {
        *out = b[6];
    }
    if (instances) {
        *instances = b[2] > 255u ? 255u : b[2];
    }
    return 1;
}

BOOL32 GetNamedPipeHandleStateW(uint64_t h, uint32_t *state, uint32_t *instances, uint32_t *collect,
                                uint32_t *collect_ms, uint16_t *user, uint32_t cap) {
    vibeos_nt_iosb_t iosb;
    uint32_t b[10];
    vibeos_ntstatus_t st;

    if (collect || collect_ms || (user && cap)) {
        return refuse(87u);   /* a remote pipe's, and an impersonated client's */
    }
    st = NtQueryInformationFile(h, &iosb, b, 8u, VIBEOS_NT_FILE_PIPE);
    if (st == 0 && state) {
        *state = (b[0] ? 2u : 0u) | (b[1] ? 1u : 0u);
    }
    if (st == 0 && instances) {
        st = NtQueryInformationFile(h, &iosb, b, sizeof(b), VIBEOS_NT_FILE_PIPE_LOCAL);
        *instances = b[3];
    }
    return answer(st);
}

BOOL32 GetNamedPipeHandleStateA(uint64_t h, uint32_t *state, uint32_t *instances, uint32_t *collect,
                                uint32_t *collect_ms, char *user, uint32_t cap) {
    return GetNamedPipeHandleStateW(h, state, instances, collect, collect_ms, (uint16_t *)(void *)user, cap);
}

/* A question and its answer, on a pipe of messages. */
BOOL32 TransactNamedPipe(uint64_t h, const void *in, uint32_t in_len, void *out, uint32_t out_len, uint32_t *read,
                         void *overlapped) {
    uint32_t n;

    return WriteFile(h, in, in_len, &n, 0) && ReadFile(h, out, out_len, read ? read : &n, overlapped);
}

BOOL32 CallNamedPipeW(const uint16_t *path, const void *in, uint32_t in_len, void *out, uint32_t out_len,
                      uint32_t *read, uint32_t ms) {
    static const uint32_t messages = 2u;
    uint64_t h;
    BOOL32 ok;

    for (;;) {
        h = CreateFileW(path, 0xC0000000u, 0, 0, 3u, 0, 0);
        if (h != INVALID_HANDLE) {
            break;
        }
        if (!WaitNamedPipeW(path, ms)) {
            return 0;
        }
    }
    ok = SetNamedPipeHandleState(h, &messages, 0, 0) && TransactNamedPipe(h, in, in_len, out, out_len, read, 0);
    if (ok) {
        return CloseHandle(h);
    }
    (void)NtClose(h);   /* the last error is the failure's */
    return 0;
}

BOOL32 CallNamedPipeA(const char *path, const void *in, uint32_t in_len, void *out, uint32_t out_len, uint32_t *read,
                      uint32_t ms) {
    uint16_t w[260];

    return !path || !widen(path, w, 260u) ? refuse(3u) : CallNamedPipeW(w, in, in_len, out, out_len, read, ms);
}

/* ---- mailslots (WO-054) -------------------------------------------------------------- */

#define FOR_EVER 0xFFFFFFFFu   /* MAILSLOT_WAIT_FOREVER */

static int64_t slot_wait(uint32_t ms) { return ms == FOR_EVER ? -1 : -(int64_t)ms * 10000; }

uint64_t CreateMailslotW(const uint16_t *path, uint32_t max, uint32_t wait_ms, const void *sa) {
    const int64_t wait = slot_wait(wait_ms);
    uint8_t oa[VIBEOS_OA_SIZE];
    vibeos_ustring_t name;
    vibeos_nt_iosb_t iosb;
    vibeos_ntstatus_t st;
    uint64_t h = INVALID_HANDLE;

    if (!path || !RtlDosPathNameToNtPathName_U(path, &name, 0, 0)) {
        SetLastError(3u);   /* ERROR_PATH_NOT_FOUND */
        return INVALID_HANDLE;
    }
    named(oa, &name, sa);
    st = NtCreateMailslotFile(&h, 0x80000000u | 0x00040000u | VIBEOS_SYNCHRONIZE, oa, &iosb,
                              0x20u /* FILE_SYNCHRONOUS_IO_NONALERT */, 0, max, &wait);
    RtlFreeUnicodeString(&name);
    if (st != 0) {
        /* A name that is a path, and no mailslot's. */
        SetLastError(st == (vibeos_ntstatus_t)VIBEOS_STATUS_OBJECT_NAME_INVALID ? 123u : RtlNtStatusToDosError(st));
        return INVALID_HANDLE;
    }
    return h;
}

uint64_t CreateMailslotA(const char *path, uint32_t max, uint32_t wait_ms, const void *sa) {
    uint16_t w[260];

    if (path && !widen(path, w, 260u)) {
        SetLastError(123u);
        return INVALID_HANDLE;
    }
    return CreateMailslotW(path ? w : 0, max, wait_ms, sa);
}

BOOL32 GetMailslotInfo(uint64_t h, uint32_t *max, uint32_t *next, uint32_t *count, uint32_t *wait_ms) {
    vibeos_nt_mailslot_info_t m;
    vibeos_nt_iosb_t iosb;
    vibeos_ntstatus_t st = NtQueryInformationFile(h, &iosb, &m, sizeof(m), VIBEOS_NT_FILE_MAILSLOT_QUERY);

    if (st != 0) {
        return answer(st);
    }
    if (max) {
        *max = m.max;
    }
    if (next) {
        *next = m.next;
    }
    if (count) {
        *count = m.messages;
    }
    if (wait_ms) {
        *wait_ms = m.wait == -1 ? FOR_EVER : (uint32_t)(-m.wait / 10000);
    }
    return 1;
}

BOOL32 SetMailslotInfo(uint64_t h, uint32_t wait_ms) {
    int64_t wait = slot_wait(wait_ms);
    vibeos_nt_iosb_t iosb;

    return answer(NtSetInformationFile(h, &iosb, &wait, sizeof(wait), VIBEOS_NT_FILE_MAILSLOT_SET));
}
