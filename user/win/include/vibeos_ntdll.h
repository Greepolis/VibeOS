/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef VIBEOS_NTDLL_H
#define VIBEOS_NTDLL_H

/* What our ntdll exports, as our own programs call it (docs/abi/windows.md W1).
 *
 * Not windows.h: the programs of ours that run on the NT personality are built
 * freestanding with mingw-w64, against these declarations and the import
 * library our ntdll's link writes. Wine's tests and anybody else's programs use
 * their own headers; the names and argument orders are the same, which is the
 * whole contract a Windows DLL has. */

#include <stdint.h>

#include <stdarg.h>

#include "vibeos/nt_layout.h"
#include "vibeos_ntrtl.h"

typedef uint32_t NTSTATUS_T;

/* Inside ntdll the stubs are its own functions, called directly. */
#ifdef VIBEOS_BUILDING_NTDLL
#define NT_IMPORT
#else
#define NT_IMPORT __declspec(dllimport)
#endif

/* The Rtl functions are written in C, so unlike the stubs they are exported by
 * name here and not by a .drectve; x64 decorates nothing, so the export is the
 * Windows name. The same sources are compiled on the Linux host for the Rtl
 * tests, where there are no DLLs and the macro is empty. */
#ifndef _WIN32
#define RTL_API
#elif defined(VIBEOS_BUILDING_NTDLL)
#define RTL_API __declspec(dllexport)
#else
#define RTL_API __declspec(dllimport)
#endif

NT_IMPORT NTSTATUS_T NtTerminateProcess(uint64_t process, NTSTATUS_T status);
NT_IMPORT NTSTATUS_T NtCreateUserProcess(uint64_t *process, uint64_t *thread, uint32_t paccess,
                                         uint32_t taccess, void *poa, void *toa, uint32_t pflags,
                                         uint32_t tflags, void *params, void *create_info,
                                         void *attributes);
NT_IMPORT NTSTATUS_T NtOpenProcess(uint64_t *process, uint32_t access, void *oa, void *cid);
NT_IMPORT NTSTATUS_T NtTerminateThread(uint64_t thread, NTSTATUS_T status);
/* Threads, timers and keyed events (W5). */
NT_IMPORT NTSTATUS_T NtQueryInformationThread(uint64_t thread, uint32_t cls, void *buf, uint32_t len,
                                              uint32_t *ret);
NT_IMPORT NTSTATUS_T NtSetInformationThread(uint64_t thread, uint32_t cls, const void *buf, uint32_t len);
NT_IMPORT NTSTATUS_T NtSuspendThread(uint64_t thread, uint32_t *prev);
NT_IMPORT NTSTATUS_T NtQueueApcThread(uint64_t thread, void *routine, uint64_t a1, uint64_t a2, uint64_t a3);
NT_IMPORT NTSTATUS_T NtTestAlert(void);
NT_IMPORT NTSTATUS_T NtContinue(void *context, uint8_t test_alert);
NT_IMPORT NTSTATUS_T NtRaiseException(void *record, void *context, uint8_t first_chance);
/* The exception runtime (user/win/ntdll/except.c, W5 step 5), by Windows' names,
 * for those who import it: except.c declares them with Windows' own types. */
#ifndef VIBEOS_BUILDING_NTDLL
RTL_API void *RtlAddVectoredExceptionHandler(uint32_t first, void *handler);
RTL_API uint32_t RtlRemoveVectoredExceptionHandler(void *handle);
RTL_API void RtlRaiseException(void *record);
RTL_API void RtlCaptureContext(void *context);
#endif
NT_IMPORT NTSTATUS_T NtResumeThread(uint64_t thread, uint32_t *prev);
NT_IMPORT NTSTATUS_T NtOpenThread(uint64_t *thread, uint32_t access, void *attributes, const uint64_t *cid);
NT_IMPORT NTSTATUS_T NtGetContextThread(uint64_t thread, void *ctx);
NT_IMPORT NTSTATUS_T NtSetContextThread(uint64_t thread, const void *ctx);
NT_IMPORT NTSTATUS_T NtCreateTimer(uint64_t *timer, uint32_t access, void *attributes, uint32_t type);
NT_IMPORT NTSTATUS_T NtOpenTimer(uint64_t *timer, uint32_t access, void *attributes);
NT_IMPORT NTSTATUS_T NtSetTimer(uint64_t timer, const int64_t *due, void *apc, void *ctx, uint8_t resume,
                                int32_t period, uint8_t *prev);
NT_IMPORT NTSTATUS_T NtCancelTimer(uint64_t timer, uint8_t *cur);
NT_IMPORT NTSTATUS_T NtWaitForKeyedEvent(uint64_t handle, const void *key, uint8_t alertable,
                                         const int64_t *timeout);
NT_IMPORT NTSTATUS_T NtReleaseKeyedEvent(uint64_t handle, const void *key, uint8_t alertable,
                                         const int64_t *timeout);
NT_IMPORT NTSTATUS_T NtCreateIoCompletion(uint64_t *port, uint32_t access, void *attributes,
                                          uint32_t threads);
NT_IMPORT NTSTATUS_T NtSetIoCompletion(uint64_t port, uint64_t key, uint64_t ctx, NTSTATUS_T status,
                                       uint64_t info);
NT_IMPORT NTSTATUS_T NtRemoveIoCompletion(uint64_t port, uint64_t *key, uint64_t *ctx,
                                          vibeos_nt_iosb_t *iosb, const int64_t *timeout);
NT_IMPORT NTSTATUS_T NtRemoveIoCompletionEx(uint64_t port, void *entries, uint32_t count,
                                            uint32_t *removed, const int64_t *timeout,
                                            uint8_t alertable);
NT_IMPORT NTSTATUS_T NtWriteFile(uint64_t file, uint64_t event, void *apc, void *apc_ctx,
                                 vibeos_nt_iosb_t *iosb, const void *buf, uint32_t len,
                                 const int64_t *offset, const uint32_t *key);
NT_IMPORT NTSTATUS_T NtQueryInformationProcess(uint64_t process, uint32_t cls, void *buf,
                                               uint32_t len, uint32_t *ret_len);
NT_IMPORT NTSTATUS_T NtQuerySystemInformation(uint32_t cls, void *buf, uint32_t len,
                                              uint32_t *ret_len);
NT_IMPORT NTSTATUS_T NtQuerySystemTime(int64_t *time);
NT_IMPORT NTSTATUS_T NtQueryPerformanceCounter(int64_t *counter, int64_t *frequency);
/* A service no step has implemented, which the kernel must answer
 * STATUS_NOT_IMPLEMENTED: hello.exe asks it on purpose, as the Linux self-test
 * asks for syscall 1999, so the count is seen moving. */
NT_IMPORT NTSTATUS_T NtYieldExecution(void);
NT_IMPORT NTSTATUS_T NtFlushProcessWriteBuffers(void);
NT_IMPORT NTSTATUS_T NtAlertThreadByThreadId(uint64_t tid);
NT_IMPORT NTSTATUS_T NtWaitForAlertByThreadId(const void *address, const int64_t *timeout);
/* W2's; declared so a sabotage case can make hello.exe ask a service nobody
 * wrote and watch the gate name it (scripts/dev/cases/nt-hello-boot.txt). */
NT_IMPORT NTSTATUS_T NtClose(uint64_t handle);
NT_IMPORT NTSTATUS_T NtQueryObject(uint64_t handle, uint32_t cls, void *info, uint32_t len, uint32_t *ret);
NT_IMPORT NTSTATUS_T NtSetInformationObject(uint64_t handle, uint32_t cls, const void *info, uint32_t len);
/* What ntdll's loader brings a DLL in with (W2). */
NT_IMPORT NTSTATUS_T NtOpenFile(uint64_t *file, uint32_t access, void *attributes,
                                vibeos_nt_iosb_t *iosb, uint32_t share, uint32_t options);
NT_IMPORT NTSTATUS_T NtCreateSection(uint64_t *section, uint32_t access, void *attributes,
                                     int64_t *max_size, uint32_t protection,
                                     uint32_t allocation, uint64_t file);
NT_IMPORT NTSTATUS_T NtMapViewOfSection(uint64_t section, uint64_t process, uint64_t *base,
                                        uint64_t zero_bits, uint64_t commit, int64_t *offset,
                                        uint64_t *size, uint32_t inherit, uint32_t allocation,
                                        uint32_t protection);
NT_IMPORT NTSTATUS_T NtMapViewOfSectionEx(uint64_t section, uint64_t process, uint64_t *base, int64_t *offset,
                                          uint64_t *size, uint32_t allocation, uint32_t protection,
                                          void *params, uint32_t count);

/* Virtual memory (W3). */
NT_IMPORT NTSTATUS_T NtAllocateVirtualMemory(uint64_t process, uint64_t *base, uint64_t zero_bits,
                                             uint64_t *size, uint32_t type, uint32_t protect);
NT_IMPORT NTSTATUS_T NtFreeVirtualMemory(uint64_t process, uint64_t *base, uint64_t *size,
                                         uint32_t type);
NT_IMPORT NTSTATUS_T NtProtectVirtualMemory(uint64_t process, uint64_t *base, uint64_t *size,
                                            uint32_t protect, uint32_t *old);
NT_IMPORT NTSTATUS_T NtQueryVirtualMemory(uint64_t process, uint64_t address, uint32_t cls,
                                          void *buf, uint64_t len, uint64_t *ret_len);
NT_IMPORT NTSTATUS_T NtGetWriteWatch(uint64_t process, uint32_t flags, const void *base, uint64_t size,
                                     void **list, uint64_t *count, uint32_t *page);
NT_IMPORT NTSTATUS_T NtResetWriteWatch(uint64_t process, const void *base, uint64_t size);
NT_IMPORT NTSTATUS_T NtSetInformationVirtualMemory(uint64_t process, uint32_t cls, uint64_t count,
                                                   const void *entries, const void *info, uint32_t len);
/* The registry (docs/abi/windows.md W8 step 3). */
NT_IMPORT NTSTATUS_T NtCreateKey(uint64_t *key, uint32_t access, void *attributes, uint32_t title_index,
                                 const void *class_name, uint32_t options, uint32_t *disposition);
NT_IMPORT NTSTATUS_T NtOpenKey(uint64_t *key, uint32_t access, void *attributes);
NT_IMPORT NTSTATUS_T NtOpenKeyEx(uint64_t *key, uint32_t access, void *attributes, uint32_t options);
NT_IMPORT NTSTATUS_T NtDeleteKey(uint64_t key);
NT_IMPORT NTSTATUS_T NtRenameKey(uint64_t key, const void *new_name);
NT_IMPORT NTSTATUS_T NtFlushKey(uint64_t key);
NT_IMPORT NTSTATUS_T NtSaveKey(uint64_t key, uint64_t file);
NT_IMPORT NTSTATUS_T NtRestoreKey(uint64_t key, uint64_t file, uint32_t flags);
NT_IMPORT NTSTATUS_T NtLoadKey(void *target, void *file);
NT_IMPORT NTSTATUS_T NtLoadKeyEx(void *target, void *file, uint32_t flags, uint64_t trust, uint64_t event,
                                 uint32_t access, uint64_t *key, void *iosb);
NT_IMPORT NTSTATUS_T NtUnloadKey(void *target);
NT_IMPORT NTSTATUS_T NtNotifyChangeDirectoryFile(uint64_t file, uint64_t event, void *apc, void *apc_ctx,
                                                 vibeos_nt_iosb_t *iosb, void *buf, uint32_t len,
                                                 uint32_t filter, uint8_t subtree);
NT_IMPORT NTSTATUS_T NtCancelIoFile(uint64_t file, vibeos_nt_iosb_t *iosb);
NT_IMPORT NTSTATUS_T NtCancelIoFileEx(uint64_t file, vibeos_nt_iosb_t *which, vibeos_nt_iosb_t *iosb);
NT_IMPORT NTSTATUS_T NtNotifyChangeKey(uint64_t key, uint64_t event, void *apc, void *apc_ctx, void *iosb,
                                       uint32_t filter, uint8_t subtree, void *buf, uint32_t len, uint8_t async);
NT_IMPORT NTSTATUS_T NtSetValueKey(uint64_t key, const void *name, uint32_t title_index, uint32_t type,
                                   const void *data, uint32_t size);
NT_IMPORT NTSTATUS_T NtQueryValueKey(uint64_t key, const void *name, uint32_t cls, void *info,
                                     uint32_t len, uint32_t *result_len);
NT_IMPORT NTSTATUS_T NtEnumerateValueKey(uint64_t key, uint32_t index, uint32_t cls, void *info,
                                         uint32_t len, uint32_t *result_len);
NT_IMPORT NTSTATUS_T NtDeleteValueKey(uint64_t key, const void *name);
NT_IMPORT NTSTATUS_T NtEnumerateKey(uint64_t key, uint32_t index, uint32_t cls, void *info, uint32_t len,
                                    uint32_t *result_len);
NT_IMPORT NTSTATUS_T NtQueryKey(uint64_t key, uint32_t cls, void *info, uint32_t len, uint32_t *result_len);
NT_IMPORT NTSTATUS_T NtReadVirtualMemory(uint64_t process, uint64_t address, void *buf,
                                         uint64_t size, uint64_t *done);
NT_IMPORT NTSTATUS_T NtWriteVirtualMemory(uint64_t process, uint64_t address, const void *buf,
                                          uint64_t size, uint64_t *done);
NT_IMPORT NTSTATUS_T NtOpenSection(uint64_t *section, uint32_t access, void *attributes);
NT_IMPORT NTSTATUS_T NtUnmapViewOfSection(uint64_t process, uint64_t base);
NT_IMPORT NTSTATUS_T NtQuerySection(uint64_t section, uint32_t cls, void *buf, uint64_t len,
                                    uint64_t *ret_len);

/* What kernel32 is written on (W2): the synchronisation objects, the waits and
 * Sleep. */
NT_IMPORT NTSTATUS_T NtCreateEvent(uint64_t *event, uint32_t access, void *attributes,
                                   uint32_t type, uint8_t initial);
NT_IMPORT NTSTATUS_T NtOpenEvent(uint64_t *event, uint32_t access, void *attributes);
NT_IMPORT NTSTATUS_T NtSetEvent(uint64_t event, int32_t *previous);
NT_IMPORT NTSTATUS_T NtResetEvent(uint64_t event, int32_t *previous);
NT_IMPORT NTSTATUS_T NtPulseEvent(uint64_t event, int32_t *previous);
NT_IMPORT NTSTATUS_T NtCreateMutant(uint64_t *mutant, uint32_t access, void *attributes,
                                    uint8_t initial_owner);
NT_IMPORT NTSTATUS_T NtOpenMutant(uint64_t *mutant, uint32_t access, void *attributes);
NT_IMPORT NTSTATUS_T NtReleaseMutant(uint64_t mutant, int32_t *previous);
NT_IMPORT NTSTATUS_T NtCreateSemaphore(uint64_t *semaphore, uint32_t access, void *attributes,
                                       int32_t initial, int32_t maximum);
NT_IMPORT NTSTATUS_T NtOpenSemaphore(uint64_t *semaphore, uint32_t access, void *attributes);
NT_IMPORT NTSTATUS_T NtCreateJobObject(uint64_t *job, uint32_t access, void *attributes);
NT_IMPORT NTSTATUS_T NtOpenJobObject(uint64_t *job, uint32_t access, void *attributes);
NT_IMPORT NTSTATUS_T NtAssignProcessToJobObject(uint64_t job, uint64_t process);
NT_IMPORT NTSTATUS_T NtIsProcessInJob(uint64_t process, uint64_t job);
NT_IMPORT NTSTATUS_T NtTerminateJobObject(uint64_t job, uint32_t status);
NT_IMPORT NTSTATUS_T NtQueryInformationJobObject(uint64_t job, uint32_t cls, void *buf, uint32_t len, uint32_t *ret);
NT_IMPORT NTSTATUS_T NtSetInformationJobObject(uint64_t job, uint32_t cls, const void *buf, uint32_t len);
NT_IMPORT NTSTATUS_T NtReleaseSemaphore(uint64_t semaphore, int32_t count, int32_t *previous);
NT_IMPORT NTSTATUS_T NtSignalAndWaitForSingleObject(uint64_t signal, uint64_t wait, uint8_t alertable,
                                                    const int64_t *timeout);
NT_IMPORT NTSTATUS_T NtWaitForSingleObject(uint64_t handle, uint8_t alertable,
                                           const int64_t *timeout);
NT_IMPORT NTSTATUS_T NtWaitForMultipleObjects(uint32_t count, const uint64_t *handles,
                                              uint32_t wait_type, uint8_t alertable,
                                              const int64_t *timeout);
/* Written over before the kernel has them (W2): until W4 and W5 they answer
 * STATUS_NOT_IMPLEMENTED, counted, and a program is told the call failed. */
NT_IMPORT NTSTATUS_T NtCreateFile(uint64_t *file, uint32_t access, void *attributes,
                                  vibeos_nt_iosb_t *iosb, int64_t *allocation, uint32_t file_attributes,
                                  uint32_t share, uint32_t disposition, uint32_t options, void *ea,
                                  uint32_t ea_length);
/* The file services (W4). */
NT_IMPORT NTSTATUS_T NtReadFile(uint64_t file, uint64_t event, void *apc, void *apc_ctx,
                                vibeos_nt_iosb_t *iosb, void *buf, uint32_t len,
                                const int64_t *offset, const uint32_t *key);
NT_IMPORT NTSTATUS_T NtQueryInformationFile(uint64_t file, vibeos_nt_iosb_t *iosb, void *buf,
                                            uint32_t len, uint32_t cls);
NT_IMPORT NTSTATUS_T NtSetInformationFile(uint64_t file, vibeos_nt_iosb_t *iosb, const void *buf,
                                          uint32_t len, uint32_t cls);
NT_IMPORT NTSTATUS_T NtQueryDirectoryFile(uint64_t file, uint64_t event, void *apc, void *apc_ctx,
                                          vibeos_nt_iosb_t *iosb, void *buf, uint32_t len,
                                          uint32_t cls, uint8_t single, const vibeos_ustring_t *mask,
                                          uint8_t restart);
NT_IMPORT NTSTATUS_T NtQueryAttributesFile(void *attributes, void *basic);
NT_IMPORT NTSTATUS_T NtQueryFullAttributesFile(void *attributes, void *full);
NT_IMPORT NTSTATUS_T NtDeleteFile(void *attributes);
NT_IMPORT NTSTATUS_T NtFlushBuffersFile(uint64_t file, vibeos_nt_iosb_t *iosb);
NT_IMPORT NTSTATUS_T NtQueryVolumeInformationFile(uint64_t file, vibeos_nt_iosb_t *iosb, void *buf,
                                                  uint32_t len, uint32_t cls);
NT_IMPORT NTSTATUS_T NtCreateThreadEx(uint64_t *thread, uint32_t access, void *attributes,
                                      uint64_t process, void *start, void *param, uint32_t flags,
                                      uint64_t zero_bits, uint64_t stack_size, uint64_t max_stack,
                                      void *attribute_list);
NT_IMPORT NTSTATUS_T NtCreateNamedPipeFile(uint64_t *file, uint32_t access, void *attributes, vibeos_nt_iosb_t *iosb,
                                           uint32_t share, uint32_t disposition, uint32_t options, uint32_t type,
                                           uint32_t mode, uint32_t completion, uint32_t instances, uint32_t in,
                                           uint32_t out, const int64_t *wait);
NT_IMPORT NTSTATUS_T NtCreateMailslotFile(uint64_t *file, uint32_t access, void *attributes, vibeos_nt_iosb_t *iosb,
                                          uint32_t options, uint32_t quota, uint32_t max, const int64_t *wait);
NT_IMPORT NTSTATUS_T NtFsControlFile(uint64_t file, uint64_t event, void *apc, void *context, vibeos_nt_iosb_t *iosb,
                                     uint32_t code, const void *in, uint32_t in_len, void *out, uint32_t out_len);
NT_IMPORT NTSTATUS_T NtLockFile(uint64_t file, uint64_t event, void *apc, void *context, vibeos_nt_iosb_t *iosb,
                                const uint64_t *offset, const uint64_t *length, uint32_t key, uint8_t immediately,
                                uint8_t exclusive);
NT_IMPORT NTSTATUS_T NtUnlockFile(uint64_t file, vibeos_nt_iosb_t *iosb, const uint64_t *offset,
                                  const uint64_t *length, uint32_t key);
NT_IMPORT NTSTATUS_T NtDelayExecution(uint8_t alertable, const int64_t *interval);
NT_IMPORT NTSTATUS_T NtDuplicateObject(uint64_t source_process, uint64_t source,
                                       uint64_t target_process, uint64_t *target,
                                       uint32_t access, uint32_t attributes, uint32_t options);

/* ---- the Rtl runtime (user/win/ntdll/rtl/, docs/abi/windows.md W2) -------------------
 * Windows' prototypes, with the structures under our own names (vibeos_ntrtl.h). */
RTL_API void RtlInitString(vibeos_astring_t *dest, const char *src);
RTL_API void RtlInitAnsiString(vibeos_astring_t *dest, const char *src);
RTL_API vibeos_ntstatus_t RtlAnsiStringToUnicodeString(vibeos_ustring_t *dest, const vibeos_astring_t *src,
                                                       vibeos_boolean_t alloc);
RTL_API void RtlInitUnicodeString(vibeos_ustring_t *dest, const vibeos_wchar_t *src);
RTL_API vibeos_boolean_t RtlCreateUnicodeString(vibeos_ustring_t *dest, const vibeos_wchar_t *src);
RTL_API vibeos_boolean_t RtlCreateUnicodeStringFromAsciiz(vibeos_ustring_t *dest, const char *src);
RTL_API vibeos_ntstatus_t RtlAppendUnicodeToString(vibeos_ustring_t *dest, const vibeos_wchar_t *src);
RTL_API vibeos_ntstatus_t RtlUnicodeStringToAnsiString(vibeos_astring_t *dest, const vibeos_ustring_t *src,
                                                       vibeos_boolean_t alloc);
RTL_API void RtlFreeAnsiString(vibeos_astring_t *str);
RTL_API void RtlZeroMemory(void *dest, size_t len);
/* The registry's Rtl helpers (rtl/registry.c, W8 step 3). */
RTL_API vibeos_ntstatus_t RtlCreateRegistryKey(uint32_t relative, const vibeos_wchar_t *path);
RTL_API vibeos_ntstatus_t RtlpNtQueryValueKey(uint64_t key, uint32_t *type, void *data, uint32_t *len,
                                              uint32_t unused);
RTL_API vibeos_ntstatus_t RtlFormatCurrentUserKeyPath(vibeos_ustring_t *out);
RTL_API vibeos_ntstatus_t RtlOpenCurrentUser(uint32_t access, uint64_t *key);
RTL_API vibeos_ntstatus_t RtlCheckRegistryKey(uint32_t relative, const vibeos_wchar_t *path);
RTL_API vibeos_ntstatus_t RtlQueryRegistryValues(uint32_t relative, const vibeos_wchar_t *path, void *table,
                                                 void *context, void *environment);
RTL_API vibeos_ntstatus_t RtlWriteRegistryValue(uint32_t relative, const vibeos_wchar_t *path,
                                                const vibeos_wchar_t *name, uint32_t type, const void *data,
                                                uint32_t len);
RTL_API vibeos_ntstatus_t RtlDeleteRegistryValue(uint32_t relative, const vibeos_wchar_t *path,
                                                 const vibeos_wchar_t *name);
RTL_API void RtlFreeUnicodeString(vibeos_ustring_t *str);
RTL_API vibeos_ntstatus_t RtlDuplicateUnicodeString(uint32_t flags, const vibeos_ustring_t *src,
                                                    vibeos_ustring_t *dest);
RTL_API int32_t RtlCompareString(const vibeos_astring_t *a, const vibeos_astring_t *b,
                                 vibeos_boolean_t case_insensitive);
RTL_API int32_t RtlCompareUnicodeString(const vibeos_ustring_t *a, const vibeos_ustring_t *b,
                                        vibeos_boolean_t case_insensitive);
RTL_API void RtlUpperString(vibeos_astring_t *dest, const vibeos_astring_t *src);
RTL_API vibeos_wchar_t RtlUpcaseUnicodeChar(vibeos_wchar_t c);
RTL_API vibeos_wchar_t RtlAnsiCharToUnicodeChar(unsigned char **src);
RTL_API vibeos_ntstatus_t RtlMultiByteToUnicodeN(vibeos_wchar_t *dest, uint32_t dest_size,
                                                 uint32_t *result_size, const char *src,
                                                 uint32_t src_size);
RTL_API size_t RtlCompareMemoryUlong(const void *src, size_t length, uint32_t pattern);
RTL_API uint32_t RtlComputeCrc32(uint32_t initial, const uint8_t *buf, int32_t length);
RTL_API uint32_t RtlRandom(uint32_t *seed);
RTL_API uint32_t RtlNtStatusToDosError(vibeos_ntstatus_t status);
RTL_API vibeos_ntstatus_t RtlGetVersion(void *info);
/* The loader's answers to GetModuleHandle and GetProcAddress (ntdll/start.c). */
RTL_API NTSTATUS_T LdrGetDllHandle(const uint16_t *path, const uint32_t *flags,
                                   const vibeos_ustring_t *name, void **handle);
RTL_API NTSTATUS_T LdrLoadDll(const uint16_t *path, const uint32_t *flags,
                              const vibeos_ustring_t *name, void **handle);
/* Waiting on an address, and the locks made of it (ntdll/rtl/waitaddr.c). An
 * SRW lock and a condition variable are eight zero bytes, given here as the
 * words they are. */
typedef int32_t vibeos_run_once_fn_t(uint64_t *once, void *parameter, void **context);
RTL_API vibeos_ntstatus_t RtlWaitOnAddress(const volatile void *address, const void *compare, size_t size,
                                           const int64_t *timeout);
RTL_API void RtlWakeAddressSingle(const void *address);
RTL_API void RtlWakeAddressAll(const void *address);
RTL_API void RtlInitializeSRWLock(uint32_t *lock);
RTL_API vibeos_boolean_t RtlTryAcquireSRWLockExclusive(uint32_t *lock);
RTL_API void RtlAcquireSRWLockExclusive(uint32_t *lock);
RTL_API void RtlReleaseSRWLockExclusive(uint32_t *lock);
RTL_API vibeos_boolean_t RtlTryAcquireSRWLockShared(uint32_t *lock);
RTL_API void RtlAcquireSRWLockShared(uint32_t *lock);
RTL_API void RtlReleaseSRWLockShared(uint32_t *lock);
RTL_API void RtlInitializeConditionVariable(uint32_t *cv);
RTL_API void RtlWakeConditionVariable(uint32_t *cv);
RTL_API void RtlWakeAllConditionVariable(uint32_t *cv);
RTL_API vibeos_ntstatus_t RtlSleepConditionVariableCS(uint32_t *cv, void *cs, const int64_t *timeout);
RTL_API vibeos_ntstatus_t RtlSleepConditionVariableSRW(uint32_t *cv, uint32_t *lock, const int64_t *timeout,
                                                       uint32_t flags);
RTL_API void RtlRunOnceInitialize(uint64_t *once);
RTL_API vibeos_ntstatus_t RtlRunOnceBeginInitialize(uint64_t *once, uint32_t flags, void **context);
RTL_API vibeos_ntstatus_t RtlRunOnceComplete(uint64_t *once, uint32_t flags, void *context);
RTL_API vibeos_ntstatus_t RtlRunOnceExecuteOnce(uint64_t *once, vibeos_run_once_fn_t *fn, void *parameter,
                                                void **context);
/* RTL_RESOURCE, 96 bytes of the caller's, from before SRW locks: many readers or
 * one writer, who may take it again either way. */
typedef struct {
    uint8_t unused[68];
    int32_t active;          /* readers, or minus how often the writer has it */
    void *owner;
    uint8_t unused2[16];
} vibeos_rtl_resource_t;
RTL_API void RtlInitializeResource(vibeos_rtl_resource_t *r);
RTL_API void RtlDeleteResource(vibeos_rtl_resource_t *r);
RTL_API vibeos_boolean_t RtlAcquireResourceExclusive(vibeos_rtl_resource_t *r, vibeos_boolean_t wait);
RTL_API vibeos_boolean_t RtlAcquireResourceShared(vibeos_rtl_resource_t *r, vibeos_boolean_t wait);
RTL_API void RtlReleaseResource(vibeos_rtl_resource_t *r);
RTL_API NTSTATUS_T LdrGetDllFullName(void *module, vibeos_ustring_t *name);
RTL_API NTSTATUS_T LdrGetProcedureAddress(void *module, const vibeos_astring_t *name,
                                          uint32_t ordinal, void **address);
/* RtlWalkHeap's entry. */
typedef struct {
    void *data;
    size_t bytes;
    uint8_t overhead;
    uint8_t region_index;
    uint16_t flags;
    union {
        struct {
            void *mem;
            uint32_t reserved[3];
        } block;
        struct {
            uint32_t committed, uncommitted;
            void *first, *last;
        } region;
    } u;
} vibeos_heap_entry_t;
#define VIBEOS_HEAP_ENTRY_BUSY      0x0001u
#define VIBEOS_HEAP_ENTRY_REGION    0x0002u
#define VIBEOS_HEAP_ENTRY_BLOCK     0x0010u
#define VIBEOS_HEAP_ENTRY_COMMITTED 0x4000u
RTL_API void *RtlCreateHeap(uint32_t flags, void *base, size_t reserve, size_t commit, void *lock,
                            void *parameters);
RTL_API void *RtlDestroyHeap(void *heap);
RTL_API uint32_t RtlGetProcessHeaps(uint32_t count, void **heaps);
RTL_API vibeos_boolean_t RtlLockHeap(void *heap);
RTL_API vibeos_boolean_t RtlUnlockHeap(void *heap);
RTL_API vibeos_boolean_t RtlValidateHeap(void *heap, uint32_t flags, const void *p);
RTL_API vibeos_ntstatus_t RtlWalkHeap(void *heap, vibeos_heap_entry_t *entry);
RTL_API void *RtlAllocateHeap(void *heap, uint32_t flags, size_t size);
RTL_API vibeos_boolean_t RtlFreeHeap(void *heap, uint32_t flags, void *p);
RTL_API void *RtlReAllocateHeap(void *heap, uint32_t flags, void *p, size_t size);
RTL_API size_t RtlSizeHeap(void *heap, uint32_t flags, const void *p);
RTL_API uint32_t RtlUniform(uint32_t *seed);
RTL_API char *RtlIpv4AddressToStringA(const vibeos_in_addr_t *addr, char *str);
RTL_API vibeos_ntstatus_t RtlIpv4StringToAddressA(const char *str, vibeos_boolean_t strict,
                                                  const char **terminator, vibeos_in_addr_t *addr);
RTL_API char *RtlIpv6AddressToStringA(const vibeos_in6_addr_t *addr, char *str);
RTL_API vibeos_ntstatus_t RtlIpv6StringToAddressA(const char *str, const char **terminator,
                                                  vibeos_in6_addr_t *addr);
RTL_API vibeos_ntstatus_t RtlIpv6StringToAddressW(const vibeos_wchar_t *str,
                                                  const vibeos_wchar_t **terminator,
                                                  vibeos_in6_addr_t *addr);
RTL_API void RtlInitializeHandleTable(uint32_t max_handle_count, uint32_t handle_size,
                                      vibeos_rtl_handle_table_t *table);
RTL_API vibeos_rtl_handle_t *RtlAllocateHandle(vibeos_rtl_handle_table_t *table, uint32_t *index);
RTL_API vibeos_boolean_t RtlFreeHandle(vibeos_rtl_handle_table_t *table, vibeos_rtl_handle_t *handle);
RTL_API vibeos_boolean_t RtlIsValidIndexHandle(const vibeos_rtl_handle_table_t *table, uint32_t index,
                                               vibeos_rtl_handle_t **handle);
RTL_API vibeos_ntstatus_t RtlDestroyHandleTable(vibeos_rtl_handle_table_t *table);
RTL_API vibeos_image_nt_headers64_t *RtlImageNtHeader(void *base);
RTL_API void *RtlImageDirectoryEntryToData(void *base, vibeos_boolean_t mapped_as_image,
                                           uint16_t directory_entry, uint32_t *size);
/* An image's resources (ntdll/rtl/resource.c): type, name and language, each a
 * number or the first two a terminated name. The last is ours, for user32. */
RTL_API vibeos_ntstatus_t LdrFindResource_U(void *module, const uint64_t *info, uint32_t level, const void **entry);
RTL_API vibeos_ntstatus_t LdrAccessResource(void *module, const void *entry, void **data, uint32_t *size);
RTL_API const vibeos_wchar_t *vibeos_ntdll_string(void *module, uint32_t id, uint32_t *count);
/* Messages (ntdll/rtl/message.c). */
RTL_API vibeos_ntstatus_t RtlFormatMessage(const vibeos_wchar_t *src, uint32_t width, vibeos_boolean_t ignore,
                                           vibeos_boolean_t ansi, vibeos_boolean_t array, void *arguments,
                                           vibeos_wchar_t *buffer, uint32_t size, uint32_t *returned);
RTL_API vibeos_ntstatus_t RtlFindMessage(void *module, uint32_t type, uint32_t lang, uint32_t id, const void **entry);
/* Fiber-local storage and a program's own stacks (ntdll/rtl/fls.c, stack.c),
 * and a thread's end with what it owes (ntdll/start.c). */
RTL_API vibeos_ntstatus_t RtlFlsAlloc(void *callback, uint32_t *index);
RTL_API vibeos_ntstatus_t RtlFlsFree(uint32_t index);
RTL_API vibeos_ntstatus_t RtlFlsGetValue(uint32_t index, void **value);
RTL_API vibeos_ntstatus_t RtlFlsSetValue(uint32_t index, void *value);
RTL_API void RtlProcessFlsData(void *data, uint32_t flags);
RTL_API vibeos_ntstatus_t RtlCreateUserStack(size_t commit, size_t reserve, uint32_t zero_bits, size_t commit_align,
                                             size_t reserve_align, void *initial_teb);
RTL_API void RtlFreeUserStack(void *allocation);
RTL_API NTSTATUS_T RtlCreateUserThread(uint64_t process, void *descriptor, uint8_t suspended, uint32_t zero_bits,
                                       size_t reserve, size_t commit, void *start, void *param, uint64_t *thread,
                                       uint64_t *client);
RTL_API __attribute__((noreturn)) void RtlExitUserThread(NTSTATUS_T status);
RTL_API uint32_t RtlGetThreadErrorMode(void);
RTL_API void LdrShutdownProcess(void);
RTL_API NTSTATUS_T LdrDisableThreadCalloutsForDll(void *module);
RTL_API uint8_t RtlDllShutdownInProgress(void);
RTL_API NTSTATUS_T RtlSetThreadErrorMode(uint32_t mode, uint32_t *old);
/* UTF-7, for kernel32 (ntdll/rtl/utf7.c). */
RTL_API uint32_t vibeos_ntdll_to_utf7(const vibeos_wchar_t *w, uint32_t wn, char *out, uint32_t cap, int *full);
RTL_API uint32_t vibeos_ntdll_from_utf7(const char *in, uint32_t n, vibeos_wchar_t *out, uint32_t cap, int *full);
/* Interlocked lists (ntdll/rtl/slist.c): the header is sixteen bytes. */
RTL_API uint64_t *RtlInterlockedPushListSList(volatile uint64_t *head, uint64_t *first, uint64_t *last, uint32_t count);
RTL_API uint64_t *RtlInterlockedPushListSListEx(volatile uint64_t *head, uint64_t *first, uint64_t *last, uint32_t count);
RTL_API uint64_t *RtlInterlockedPushEntrySList(volatile uint64_t *head, uint64_t *entry);
RTL_API uint64_t *RtlInterlockedPopEntrySList(volatile uint64_t *head);
RTL_API uint64_t *RtlInterlockedFlushSList(volatile uint64_t *head);
RTL_API uint16_t RtlQueryDepthSList(const volatile uint64_t *head);
RTL_API vibeos_ntstatus_t RtlCreateEnvironment(vibeos_boolean_t inherit, vibeos_wchar_t **environment);
RTL_API vibeos_ntstatus_t RtlDestroyEnvironment(void *environment);
RTL_API void RtlSetCurrentEnvironment(void *environment, void **previous);
RTL_API vibeos_ntstatus_t RtlSetEnvironmentVariable(vibeos_wchar_t **environment,
                                                    const vibeos_ustring_t *name,
                                                    const vibeos_ustring_t *value);
RTL_API vibeos_ntstatus_t RtlQueryEnvironmentVariable_U(vibeos_wchar_t *environment,
                                                        const vibeos_ustring_t *name,
                                                        vibeos_ustring_t *value);
RTL_API vibeos_ntstatus_t RtlExpandEnvironmentStrings_U(const vibeos_wchar_t *environment,
                                                        const vibeos_ustring_t *src,
                                                        vibeos_ustring_t *dst, uint32_t *need);
RTL_API vibeos_ntstatus_t RtlInitializeCriticalSection(vibeos_rtl_critical_section_t *cs);
RTL_API vibeos_ntstatus_t RtlDeleteCriticalSection(vibeos_rtl_critical_section_t *cs);
RTL_API vibeos_ntstatus_t RtlEnterCriticalSection(vibeos_rtl_critical_section_t *cs);
RTL_API vibeos_boolean_t RtlTryEnterCriticalSection(vibeos_rtl_critical_section_t *cs);
RTL_API vibeos_ntstatus_t RtlLeaveCriticalSection(vibeos_rtl_critical_section_t *cs);
RTL_API vibeos_boolean_t RtlDosPathNameToNtPathName_U(const vibeos_wchar_t *dos_name,
                                                      vibeos_ustring_t *nt_name,
                                                      vibeos_wchar_t **file_part,
                                                      vibeos_rtl_relative_name_u_t *relative);
/* Process parameters (rtl/process.c, W6). */
RTL_API NTSTATUS_T RtlCreateProcessParametersEx(void **result, const vibeos_ustring_t *image,
                                                const vibeos_ustring_t *dllpath,
                                                const vibeos_ustring_t *curdir,
                                                const vibeos_ustring_t *cmdline, void *env,
                                                const vibeos_ustring_t *title,
                                                const vibeos_ustring_t *desktop,
                                                const vibeos_ustring_t *shell,
                                                const vibeos_ustring_t *runtime, uint32_t flags);
RTL_API NTSTATUS_T RtlCreateProcessParameters(void **result, const vibeos_ustring_t *image,
                                              const vibeos_ustring_t *dllpath,
                                              const vibeos_ustring_t *curdir,
                                              const vibeos_ustring_t *cmdline, void *env,
                                              const vibeos_ustring_t *title,
                                              const vibeos_ustring_t *desktop,
                                              const vibeos_ustring_t *shell,
                                              const vibeos_ustring_t *runtime);
RTL_API void RtlDestroyProcessParameters(void *params);
RTL_API void *RtlNormalizeProcessParams(void *params);
RTL_API void *RtlDeNormalizeProcessParams(void *params);
RTL_API uint32_t DbgPrint(const char *format, ...);
RTL_API uint32_t DbgPrintEx(uint32_t component, uint32_t level, const char *format, ...);
RTL_API uint32_t vDbgPrintEx(uint32_t component, uint32_t level, const char *format, va_list args);
RTL_API uint32_t vDbgPrintExWithPrefix(const char *prefix, uint32_t component, uint32_t level,
                                       const char *format, va_list args);

/* The TEB, through %gs, as every Windows program reaches it. */
static inline uint64_t vibeos_nt_teb(void) {
    uint64_t t;
    __asm__ __volatile__("movq %%gs:0x30, %0" : "=r"(t));
    return t;
}

static inline uint64_t vibeos_nt_rd64(uint64_t at) {
    return *(volatile const uint64_t *)(uintptr_t)at;
}

#endif
