/* SPDX-License-Identifier: GPL-3.0-or-later */
/* FormatMessage (docs/abi/windows.md W8; WO-040, WO-071): a message - given, an
 * image's, or the system's - with its inserts, by ntdll's RtlFormatMessage. The
 * system's are the table here: what this system answers with and what programs
 * print most, in our words. An id that is not in it is ERROR_MR_MID_NOT_FOUND. */

#include "vibeos_ntdll.h"

typedef int32_t BOOL32;

void SetLastError(uint32_t e);
uint64_t GetProcessHeap(void);
void *HeapAlloc(uint64_t heap, uint32_t flags, size_t size);
BOOL32 HeapFree(uint64_t heap, uint32_t flags, void *p);
void *LocalAlloc(uint32_t flags, size_t size);
uint64_t GetModuleHandleA(const char *name);
int32_t MultiByteToWideChar(uint32_t cp, uint32_t flags, const char *s, int32_t n, uint16_t *out, int32_t cap);
int32_t WideCharToMultiByte(uint32_t cp, uint32_t flags, const uint16_t *s, int32_t n, char *out, int32_t cap,
                            const char *def, BOOL32 *used);

#define FM_ALLOCATE 0x0100u
#define FM_IGNORE   0x0200u
#define FM_STRING   0x0400u
#define FM_HMODULE  0x0800u
#define FM_SYSTEM   0x1000u
#define FM_ARRAY    0x2000u
#define FM_WIDTH    0x00FFu

#define ERR_NO_MEMORY     8u
#define ERR_PARAMETER     87u
#define ERR_BUFFER        122u
#define ERR_NO_WORK_DONE  235u
#define ERR_MID_NOT_FOUND 317u
#define RT_MESSAGETABLE   11u
#define ANSI_CHARS        32767u   /* the ANSI form's most, its end counted */

static const struct {
    uint32_t id;
    const char *text;
} g_messages[] = {
    { 0u, "The operation completed successfully." },
    { 1u, "The function is not one this object has." },
    { 2u, "The file was not found." },
    { 3u, "The path was not found." },
    { 4u, "Too many files are open." },
    { 5u, "Access is denied." },
    { 6u, "The handle is not valid." },
    { 7u, "The memory's control blocks are damaged." },
    { 8u, "There is not enough memory for this command." },
    { 11u, "The program's format is not one that can be loaded." },
    { 13u, "The data is not valid." },
    { 14u, "There is not enough memory for this operation." },
    { 15u, "The drive was not found." },
    { 16u, "The current directory cannot be removed." },
    { 17u, "The file cannot be moved to another disk drive." },
    { 18u, "There are no more files." },
    { 19u, "The disk is write-protected." },
    { 21u, "The device is not ready." },
    { 24u, "The command's length is wrong." },
    { 29u, "The device cannot be written to." },
    { 30u, "The device cannot be read from." },
    { 31u, "A device of the system does not work." },
    { 32u, "The file is in use by another process." },
    { 33u, "Another process has locked a part of the file." },
    { 38u, "The end of the file was reached." },
    { 39u, "The disk is full." },
    { 50u, "The request is not supported." },
    { 80u, "The file exists." },
    { 87u, "A parameter is not correct." },
    { 109u, "The pipe has ended." },
    { 112u, "There is not enough space on the disk." },
    { 120u, "This function is not implemented on this system." },
    { 121u, "The time allowed for the wait has passed." },
    { 122u, "The buffer passed to the call is too small." },
    { 123u, "The name of the file, directory or volume is not a valid one." },
    { 126u, "The module was not found." },
    { 127u, "The procedure was not found." },
    { 131u, "The file pointer cannot be moved before the start of the file." },
    { 145u, "The directory is not empty." },
    { 158u, "The segment is already unlocked." },
    { 161u, "The path is not a valid one." },
    { 183u, "A file or an object of that name exists already." },
    { 193u, "%1 is not a program that this system can run." },
    { 203u, "The environment variable was not found." },
    { 206u, "The file's name or extension is too long." },
    { 230u, "The pipe's state is not right for this." },
    { 231u, "Every instance of the pipe is in use." },
    { 232u, "The pipe is being closed." },
    { 233u, "There is no process at the other end of the pipe." },
    { 234u, "There is more data." },
    { 235u, "There was nothing to do." },
    { 258u, "The wait timed out." },
    { 259u, "There is no more data." },
    { 267u, "The directory's name is not valid." },
    { 288u, "The mutex is released by somebody who does not own it." },
    { 298u, "The semaphore was released too many times." },
    { 299u, "Only a part of the memory was read or written." },
    { 317u, "There is no text for message number 0x%1." },
    { 487u, "The address is not a valid one." },
    { 535u, "There is a process at the other end of the pipe." },
    { 536u, "The pipe waits for a process to open its other end." },
    { 995u, "The operation was ended by a thread's exit or at a program's request." },
    { 996u, "The overlapped event is not signalled." },
    { 997u, "The overlapped operation is in progress." },
    { 998u, "The memory cannot be accessed that way." },
    { 1004u, "The flags are not valid." },
    { 1006u, "The file's volume was changed from outside; the open file is no longer valid." },
    { 1009u, "The registry's database is damaged." },
    { 1018u, "The registry key is marked for deletion." },
    { 1021u, "A permanent registry key cannot be made under a volatile one." },
    { 1114u, "The start routine of a dynamic library failed." },
    { 1132u, "The address or the offset is not aligned as it has to be." },
    { 1168u, "The element was not found." },
    { 1223u, "The user cancelled the operation." },
    { 1225u, "The other computer refused the connection." },
    { 1280u, "The thread is a fiber already." },
    { 1281u, "The thread is a thread already, not a fiber." },
    { 1314u, "The client does not hold a privilege this needs." },
    { 1400u, "The window's handle is not valid." },
    { 1450u, "The system has not the resources to do this." },
    { 1812u, "The image has no resources." },
    { 1813u, "The image has no resource of that type." },
    { 1814u, "The image has no resource of that name." },
    { 1815u, "The image has the resource in other languages only." },
    { 1816u, "The quota is used up." },
    { 10004u, "A blocking call was interrupted." },
    { 10013u, "The socket's permissions do not allow this." },
    { 10014u, "A pointer given to the call points nowhere." },
    { 10022u, "An argument is not valid." },
    { 10024u, "Too many sockets are open." },
    { 10035u, "The operation cannot be finished without waiting." },
    { 10036u, "A blocking operation is in progress." },
    { 10038u, "The operation was asked of something that is not a socket." },
    { 10040u, "The message is larger than the buffer it was read into." },
    { 10048u, "Only one use of an address, protocol and port is allowed at a time." },
    { 10049u, "The address is not one of this computer's." },
    { 10051u, "The network cannot be reached." },
    { 10053u, "The connection was broken by this computer." },
    { 10054u, "The connection was broken by the other computer." },
    { 10056u, "The socket is connected already." },
    { 10057u, "The socket is not connected." },
    { 10060u, "The other computer did not answer in time." },
    { 10061u, "The other computer refused the connection." },
    { 10065u, "The computer cannot be reached." },
    { 11001u, "There is no computer of that name." },
    { 0x80004001u, "Not implemented." },
    { 0x80004002u, "The interface is not supported." },
    { 0x80004003u, "The pointer is not valid." },
    { 0x80004004u, "The operation was given up." },
    { 0x80004005u, "Unspecified error." },
    { 0x8000FFFFu, "Something failed that should not have." },
    { 0x800B0100u, "The subject has no signature." },
    { 0x887A0001u, "The program made a call that is not valid; its parameters or an object's state are wrong." },
    { 0x887A0022u, "The resource is not available now, and may be later." },
};

static const char *system_message(uint32_t id) {
    uint32_t i;

    if ((id >> 16) == 0x8007u) {
        id &= 0xFFFFu;   /* a Win32 error made an HRESULT */
    }
    for (i = 0; i < sizeof(g_messages) / sizeof(g_messages[0]); i++) {
        if (g_messages[i].id == id) {
            return g_messages[i].text;
        }
    }
    return 0;
}

/* `s`, wide, `end` after it, on the heap. */
static uint16_t *widened(const char *s, const char *end) {
    const int32_t n = MultiByteToWideChar(0, 0, s, -1, 0, 0);
    uint32_t i;
    uint16_t *w = (uint16_t *)HeapAlloc(GetProcessHeap(), 0, ((size_t)n + 2u) * 2u);

    if (w) {
        (void)MultiByteToWideChar(0, 0, s, -1, w, n);
        for (i = 0; end[i]; i++) {   /* two characters at most */
            w[(uint32_t)n - 1u + i] = (uint16_t)(unsigned char)end[i];
        }
        w[(uint32_t)n - 1u + i] = 0;
    }
    return w;
}

/* The message's text, wide, on the heap; or null, and a Windows error. */
static uint16_t *message_text(uint32_t flags, const void *source, uint32_t id, uint32_t lang, uint32_t *err) {
    const char *text;
    uint16_t *w;

    if (flags & FM_HMODULE) {
        void *module = (void *)(source ? (uintptr_t)source & ~(uintptr_t)3u : (uintptr_t)GetModuleHandleA(0));
        const uint8_t *entry = 0;
        const vibeos_ntstatus_t st = RtlFindMessage(module, RT_MESSAGETABLE, lang, id, (const void **)&entry);

        if (st == 0) {
            const uint32_t bytes = *(const uint16_t *)(const void *)entry - 4u;
            uint32_t i;

            if ((entry[2] & 1u) == 0u) {
                w = widened((const char *)entry + 4, "");
            } else if ((w = (uint16_t *)HeapAlloc(GetProcessHeap(), 0, bytes)) != 0) {
                for (i = 0; i < bytes / 2u; i++) {
                    w[i] = ((const uint16_t *)(const void *)(entry + 4))[i];
                }
            }
            *err = ERR_NO_MEMORY;
            return w;
        }
        *err = RtlNtStatusToDosError(st);
    }
    if (flags & FM_SYSTEM) {
        text = system_message(id);
        if (text) {
            *err = ERR_NO_MEMORY;
            return widened(text, "\r\n");
        }
        *err = ERR_MID_NOT_FOUND;
    }
    return 0;
}

static vibeos_ntstatus_t formatted(uint32_t flags, const uint16_t *src, int ansi, void *args, uint16_t *out,
                                   uint32_t chars, uint32_t *n) {
    const uint32_t width = (flags & FM_WIDTH) == FM_WIDTH ? 0xFFFFFFFFu : flags & FM_WIDTH;
    uint32_t bytes = 2u;
    const vibeos_ntstatus_t st = RtlFormatMessage(src, width, (flags & FM_IGNORE) != 0u, ansi != 0,
                                                  (flags & FM_ARRAY) != 0u, args, out,
                                                  chars > 0x7FFFFFFFu ? 0xFFFFFFFEu : chars * 2u, &bytes);

    *n = bytes / 2u - 1u;
    return st;
}

static uint32_t refused(uint32_t e) {
    SetLastError(e);
    return 0;
}

uint32_t FormatMessageW(uint32_t flags, const void *source, uint32_t id, uint32_t lang, uint16_t *buf, uint32_t size,
                        void *args) {
    const uint16_t *src = (const uint16_t *)source;
    uint16_t *own = 0, *made = 0;
    uint32_t n = 0, err = ERR_PARAMETER, cap;
    vibeos_ntstatus_t st;

    if (!buf) {
        return refused(ERR_PARAMETER);
    }
    if (flags & FM_ALLOCATE) {
        *(uint16_t **)buf = 0;
    }
    if (!(flags & FM_STRING)) {
        src = own = message_text(flags, source, id, lang, &err);
    }
    if (!src) {
        return refused(err);
    }
    if (flags & FM_ALLOCATE) {
        /* Twice as large until it fits. The arguments are read again each time. */
        for (cap = size > 256u ? size : 256u;; cap *= 2u) {
            uint64_t *at = args && !(flags & FM_ARRAY) ? *(uint64_t **)args : 0;

            made = (uint16_t *)LocalAlloc(0, (size_t)cap * 2u);
            if (!made) {
                st = (vibeos_ntstatus_t)VIBEOS_STATUS_NO_MEMORY;
                break;
            }
            st = formatted(flags, src, 0, at ? (void *)&at : args, made, cap, &n);
            if (st != (vibeos_ntstatus_t)VIBEOS_STATUS_BUFFER_OVERFLOW || cap > 0x20000000u) {
                break;
            }
            HeapFree(GetProcessHeap(), 0, made);
        }
    } else {
        st = formatted(flags, src, 0, args, buf, size, &n);
    }
    HeapFree(GetProcessHeap(), 0, own);
    err = st == (vibeos_ntstatus_t)VIBEOS_STATUS_BUFFER_OVERFLOW ? ERR_BUFFER : st != 0 ? RtlNtStatusToDosError(st)
          : n == 0u                                              ? ERR_NO_WORK_DONE
                                                                 : 0u;
    if (err != 0u) {
        HeapFree(GetProcessHeap(), 0, made);
        return refused(err);
    }
    if (made) {
        *(uint16_t **)buf = made;
    }
    return n;
}

uint32_t FormatMessageA(uint32_t flags, const void *source, uint32_t id, uint32_t lang, char *buf, uint32_t size,
                        void *args) {
    uint16_t *src, *w;
    uint32_t n = 0, err = ERR_PARAMETER;
    int32_t bytes;
    vibeos_ntstatus_t st;

    if (flags & FM_ALLOCATE) {
        if (!buf) {
            return refused(ERR_NO_MEMORY);
        }
        *(char **)buf = 0;
    }
    if ((flags & FM_STRING) && source) {
        src = widened((const char *)source, "");
        err = ERR_NO_MEMORY;
    } else {
        src = flags & FM_STRING ? 0 : message_text(flags, source, id, lang, &err);
    }
    if (!src) {
        return refused(err);
    }
    w = (uint16_t *)HeapAlloc(GetProcessHeap(), 0, ANSI_CHARS * 2u);
    if (!w) {
        HeapFree(GetProcessHeap(), 0, src);
        return refused(ERR_NO_MEMORY);
    }
    st = formatted(flags, src, 1, args, w, ANSI_CHARS, &n);
    HeapFree(GetProcessHeap(), 0, src);
    if (st != 0) {
        HeapFree(GetProcessHeap(), 0, w);
        return refused(st == (vibeos_ntstatus_t)VIBEOS_STATUS_BUFFER_OVERFLOW ? ERR_PARAMETER : RtlNtStatusToDosError(st));
    }
    bytes = WideCharToMultiByte(0, 0, w, (int32_t)n + 1, 0, 0, 0, 0);
    err = n == 0u ? ERR_NO_WORK_DONE : 0u;
    if ((flags & FM_ALLOCATE) && n != 0u) {
        char *made = (char *)LocalAlloc(0, (uint32_t)bytes > size ? (uint32_t)bytes : size);

        *(char **)buf = made;
        size = made ? (uint32_t)bytes : 0u;
        buf = made;
        err = made ? 0u : ERR_NO_MEMORY;
    } else if (!(flags & FM_ALLOCATE) && size < (uint32_t)bytes) {
        err = ERR_BUFFER;
    }
    if (err == 0u) {   /* with nothing to say the buffer is left as it was */
        (void)WideCharToMultiByte(0, 0, w, (int32_t)n + 1, buf, (int32_t)size, 0, 0);
    }
    HeapFree(GetProcessHeap(), 0, w);
    return err != 0u ? refused(err) : (uint32_t)bytes - 1u;
}
