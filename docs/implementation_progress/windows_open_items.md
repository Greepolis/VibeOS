# Windows personality: open items

One register for what the NT personality leaves open, so that nothing named
in a step's write-up is lost in the next one. Each item has an ID that never
changes, the step that found it, where it shows, and a status. A step that
closes an item says so here and in its own section of
[../abi/windows.md](../abi/windows.md); a step that finds one adds a row.

Status: **open**, **closed** (with the commit), **out of plan** (named
deliberately, with the reason - not forgotten).

## Defects and gaps

| ID | Found | What | Where it shows | Status |
|---|---|---|---|---|
| WO-001 | W3 | No arena below four gigabytes: ZeroBits and address requirements are refused rather than honoured | `ntdll:virtual` (ten checks), `kernel32:virtual` test_VirtualProtect | closed 2026-12-25: the low window (4 to 12 MiB) is where ZeroBits and address requirements below the arena are met, for memory, views and thread stacks (`nt-low-boot.txt`, `mem-umem.txt`) |
| WO-002 | W3 | Write watches (MEM_WRITE_WATCH) are STATUS_NOT_SUPPORTED | `ntdll:virtual`, `kernel32:virtual` test_write_watch | open |
| WO-003 | W3 | PAGE_GUARD and PAGE_NOCACHE are recorded, not enforced | - | closed 2026-12-25: a guarded page is not there to be touched; the first touch takes the guard off and raises STATUS_GUARD_PAGE_VIOLATION, or grows the thread's stack by a page and moves the guard down, to STATUS_STACK_OVERFLOW at the end (`nt-memory.txt`, `nt-except.txt`; hello.exe). PAGE_NOCACHE stays recorded only: QEMU and a cached RAM page make no difference a program can see |
| WO-004 | W3 | RtlCreateUserStack is missing | - | closed 2026-12-24 (rtl/stack.c, with RtlFreeUserStack; and since 2026-12-25 a ZeroBits limit) |
| WO-005 | W4 | `ntdll:directory` fails 70 of 2,707 checks | `ntdll:directory` | open |
| WO-006 | W4 | NtLockFile neither waits nor honours its Key | `ntdll:file` | closed 2026-12-25: a lock is kept as it was taken, under its Key, and a transfer or an unlock gives the same one; a lock of no bytes, a handle's own exclusive lock and the order two on one range are given back in are Windows' (`fs-filelock.txt`, `nt-openfile.txt`) |
| WO-007 | W5 | Another thread's context (Get/SetThreadContext on a running thread) | `ntdll:exception`, `kernel32:thread` | closed 2026-12-25: a thread that runs is suspended for as long as the call takes, and its registers are read or replaced where the kernel keeps them (ks_suspended_regs; `nt-thread.txt`, `nt-thread-context-boot.txt`, hello.exe). The debug registers read as zero |
| WO-008 | W5 | Timer APC routines are not delivered | `kernel32:sync` | closed 2026-12-25: the routine runs in the setter's alertable wait, with its context and the time it was due; a cancel or a new due time takes back a call not made yet (`nt-timer-catchup.txt`) |
| WO-009 | W5 | A DLL's static TLS; FLS callbacks at a thread's end | `kernel32:thread` | closed 2026-12-25: every thread has a DLL's static TLS, those that were running when it was loaded too, and the DLLs are told of threads that begin and end (`nt-dll-tls-boot.txt`) |
| WO-010 | W5 | Single-stepping: the trap flag is neither cleared nor delivered | `ntdll:exception` (2 failures) | closed 2026-12-25: TF set by popf or in a CONTEXT steps one instruction and raises STATUS_SINGLE_STEP; a handler and an APC start without it (`nt-except.txt`, hello.exe) |
| WO-011 | W5 | Keyed events waited on by a second thread time out | `ntdll:sync` (5 failures) | **closed 2026-12-24**: a keyed event's handle keeps SYNCHRONIZE and its second waiter is woken; `ntdll:sync` ends with 250 tests and no failure (the case that hung it was an absolute deadline read against the wrong clock, `nt-sync.txt`) |
| WO-012 | W5 | SignalObjectAndWait: written in kernel32 as a signal then a wait, not atomic - NtSignalAndWaitForSingleObject is still MISSING | `kernel32:sync` 2808-2828 (4 failures) | closed (2026-12-24): NtSignalAndWaitForSingleObject signals once its caller is counted among the waiters, and kernel32 calls it |
| WO-013 | W5 | Named pipes and object directories | `ntdll:om` (20+ failures), `kernel32:pipe` | open, in part (2026-12-24): named pipes are there, of bytes and of messages, synchronous (`nt-pipe.txt`; CreatePipe and the CreateNamedPipe family stand on them). Left: object directories and symbolic links (`ntdll:om` stops counting there), and an asynchronous listen, which is WO-113's |
| WO-014 | W6 | Taking a handle *out of* another process (NtDuplicateObject with another source) | - | closed 2026-12-24 (needs PROCESS_DUP_HANDLE on the source; DUPLICATE_CLOSE_SOURCE closes it there) |
| WO-015 | W6 | NtQueryInformationProcess classes past ProcessBasicInformation | - | closed 2026-12-24 (times, debug port, priority class, handle count, session, WoW64 and the two image names; the rest answer STATUS_INVALID_INFO_CLASS) |
| WO-016 | W6 | NtCreateUserProcess ignores create_info and the attribute list; HIDE_FROM_DEBUGGER is not refused as Windows refuses it | `ntdll:thread` (3 failures) | closed 2026-12-25 (1705eb66): the image name and the client id of the attribute list, the create information, and a refusal for what is not done - a parent, a token, a debug port, a job, a list of handles while handles are inherited (`nt-spawn-attr.txt`) |
| WO-017 | W7 s1 | A suspended child has not exec'd its image yet (fork then exec), so memory written or a thread made in it before resume belongs to the forked copy and goes with the exec | nothing in the oracle asks | open |
| WO-018 | W7 s1 | NtRead/WriteVirtualMemory do not reach a view's untouched page or a page in swap: a partial copy | - | closed 2026-12-25: the page is brought back from swap or filled from its file for the reader, as its owner's fault would (ks_vm_bring_in; `nt-remote-memory-boot.txt`, hello.exe) |
| WO-019 | W7 s1 | `kernel32:virtual` reaches test_VirtualAllocEx with its address space already spent (ERROR_NOT_ENOUGH_MEMORY) after test_VirtualProtect | `kernel32:virtual` | closed 2026-12-25: two causes. The arena's cursor only moved up, so what was released was never used again (`mem-umem.txt`); and the test ran out of the 512 regions a process may have, because for each view we refused and Windows gives it called VirtualAlloc(NULL) and kept the page. Views follow Windows' rules (`nt-section.txt`, `nt-memory.txt`). It goes past that point now; what is left is WO-077 |
| WO-020 | W7 s2 | `kernel32:thread` prints no failure but its process dies of an access violation after the TLS tests: no summary. 2026-12-25: it hung at SuspendThread, which stopped the whole process; one thread is suspended now. Priorities, affinity, times, exit codes, the stack guarantee and the error mode answer since (`nt-thread.txt`), and activation contexts are carried about (actctx.c), which is where it stopped next. The thread pool's work items and registered waits are there too (pool_api.c; no timers, no cleanup groups). Left: the precision flag in MXCSR (15 failures of 903), thread descriptions | `kernel32:thread` | closed 2026-12-25: 954 tests, 0 failures. The precision flag was _control87 rewriting the x87 word (4b00e523), the MXCSR a program inherited from the one before it (M-338, 88717621), and thread descriptions are there (1cf048c1) |
| WO-021 | W7 s3 | `kernel32:environ` hung with nothing printed - in a boot after other tests, never alone: alone it stopped at SetEnvironmentVariableA, and in step 4's boots it ran. Whatever stopped it is not identified | `kernel32:environ` in sequence | **closed 2026-12-24**: not seen again; run in sequence, after six other tests in one boot, it ends with no failure (WO-075) |
| WO-022 | W7 s3 | `kernel32:module` hung with nothing printed, in sequence; in step 4's two boots it ran and stopped at AreFileApisANSI | `kernel32:module` in sequence | **closed 2026-12-24**: the hang is not seen again; in sequence it runs until LdrFindEntryForAddress, which is missing |

## kernel32 functions the oracle stops at (W7 step 3)

Each is the first missing function of one test; writing it lets the test run
on to the next. Step 4's list.

| ID | Function(s) | Test | Status |
|---|---|---|---|
| WO-030 | SystemTimeToFileTime, FileTimeToSystemTime | time, timer | closed (W7 step 4) |
| WO-031 | GetVersionExA | version | closed (W7 step 4) |
| WO-032 | GetSystemPowerStatus | power | closed (W7 step 4) |
| WO-033 | Beep | process | closed (W7 step 4) - stubcall.exe imports SetFirmwareEnvironmentVariableA now |
| WO-034 | SetCurrentDirectoryA | directory, path | closed (W7 step 4) |
| WO-035 | GetLogicalDrives | drive | closed (W7 step 4) |
| WO-036 | QueryDosDeviceA | volume | closed (W7 step 4) |
| WO-037 | LocalAlloc | file | closed (W7 step 4) |
| WO-038 | GetProcessHeaps | heap | closed (W7 step 4) |
| WO-039 | GetShortPathNameA | loader | closed (W7 step 4) |
| WO-040 | FormatMessageA | format_msg | closed (W7 step 4) |
| WO-041 | WideCharToMultiByte | codepage | closed (W7 step 4) |
| WO-042 | EnumTimeFormatsA | locale | closed (W7 step 4) |

## What step 4's functions let the tests reach (W7 step 4)

Each row is where a test stops *now*, past the function step 4 wrote.

| ID | What | Test | Status |
|---|---|---|---|
| WO-060 | DosDateTimeToFileTime | time | closed (2026-12-24): both directions |
| WO-061 | SetSystemTime | timer | closed (2026-12-24): judged, then refused with ERROR_PRIVILEGE_NOT_HELD - no program sets this machine's clock, a Linux one neither |
| WO-062 | VerSetConditionMask | version | closed (2026-12-24), with VerifyVersionInfo. GetVersionEx wrote the product type two bytes past its place, which for the EX structure is past its end: fixed with it |
| WO-063 | `kernel32:process` starts `winver.exe`, which is not on the volume, and ends without a summary | process | closed 2026-12-25: `winver.exe` is on the volume and CreateProcess looks for it where Windows does (`k32-find-program-boot.txt`). The test goes on to GetStartupInfoA and WritePrivateProfileStringA, which are missing (WO-121) |
| WO-064 | `kernel32:directory` runs to its end: 107 tests, 27 failures | directory | **closed 2026-12-24**: the same result as under Wine: directories opened with FILE_FLAG_BACKUP_SEMANTICS, their errors, and names with a trailing separator |
| WO-065 | GetLongPathNameA | path | closed (2026-12-24): no volume keeps 8.3 names, so it is the name as given |
| WO-066 | GetDriveTypeA | drive | closed (2026-12-24) |
| WO-067 | DefineDosDeviceA | volume | closed (2026-12-24): refused with ERROR_NOT_SUPPORTED, as there is no device namespace to add a drive to (WO-013) |
| WO-068 | `kernel32:file`: a read-only file can be deleted (file.c:341-346), then the process dies (rc 5) | file | closed (2026-12-24): the read-only attribute is kept - setting it was read and dropped - and a read-only file is not deleted. A file made read-only is so from the start, and nobody opens a read-only one to write. The process died on RtlInitAnsiString and RtlAnsiStringToUnicodeString, which ntdll did not have |
| WO-069 | HeapCreate | heap | closed (2026-12-24): every heap has its own record, segments and lock; HeapDestroy, HeapLock, HeapWalk and the size limit with it. A heap of executable blocks is refused |
| WO-070 | CreateHardLinkA, after 8 failures | loader | closed (2026-12-24): FileLinkInformation, never over a name that is there |
| WO-071 | `kernel32:format_msg` runs to its end: 1,551 tests, 319 failures - message tables, width wrapping and the rest FormatMessage does not do | format_msg | closed 2026-12-25 (c16b831c): 1,551 tests, 2 failures, both of a buffer Windows leaves alone when a message is empty; rtl/message.c and message_api.c (`win-ntrtl.txt`) |
| WO-072 | IsValidCodePage, after 10 failures | codepage | closed (2026-12-24): the function is exported since S6 |
| WO-073 | GetLocaleInfoA | locale | closed (2026-12-24), from a table of en-US, the one locale |
| WO-074 | OpenSemaphoreA | sync | closed (2026-12-24) |
| WO-075 | `kernel32:environ` ends without a summary (rc 5) after its first test passes | environ | **closed 2026-12-24**: 124 tests, no failure |
| WO-076 | AreFileApisANSI | module | closed (2026-12-24): the function is exported since S6 |
| WO-077 | `kernel32:virtual` runs to its end: 26,671 tests, 1,184 failures (1,454 before copy-on-write protections of a shared read-only view, 2026-12-25). `ntdll:virtual` has about ten, and stops at an image section of version.dll. Done: NtMapViewOfSectionEx, views of memory and files in another process, views in the low window. Left: an image's writable page, which Windows calls copy-on-write until it is written (nearly all of the 1,184); SEC_RESERVE sections; an image mapped at a base asked for or into another process; NtAreMappedFilesTheSame | virtual | open |

## Out of plan for W7

Named so that they are a decision, not an omission. Each needs another DLL
or a subsystem of its own.

| ID | What | Test | Why not W7 |
|---|---|---|---|
| WO-050 | advapi32's registry (RegOpenKeyExA, RegCreateKeyExA) | console, debugger | moved into W8 (WO-080) |
| WO-051 | user32 (GetDesktopWindow) | atom | moved into W8 (WO-081) |
| WO-052 | Change notifications (FindFirstChangeNotificationA) | change | closed (2026-12-25), with WO-118 |
| WO-053 | Serial ports (GetDefaultCommConfigA) | comm | no serial device for NT |
| WO-054 | Mailslots (GetMailslotInfo) | mailslot | with named pipes (WO-013) |
| WO-055 | Profiles (GetPrivateProfileIntA) | profile | an INI layer of its own |
| WO-056 | Resource updating (BeginUpdateResourceA) | resource | writes PE images |
| WO-057 | Activation contexts | actctx (skips itself) | SxS manifests |
| WO-058 | Fibers | fiber (skips itself) | closed 2026-12-24 (kernel32/fiber_api.c): `kernel32:fiber` has no failure up to CreateActCtxW, where it stops |
| WO-059 | Toolhelp snapshots | toolhelp (skips itself) | a process/thread walk API |

## W8 (from 2026-11-01)

| ID | What | Status |
|---|---|---|
| WO-080 | advapi32's registry moves into W8 (was WO-050, out of plan) | closed (W8 steps 2-4); what is left is WO-085 onward |
| WO-081 | user32 and gdi32 as far as programs reach without a window system (was WO-051) | closed (W8 steps 5-6); what is left is WO-101 onward |
| WO-082 | A kernel built without the NT personality is not known to build or boot | closed (W8 step 1): check.sh builds it and checks its symbols every run; booted once |
| WO-083 | The registry's small-cell pages are kept once carved: after many values are deleted the memory is reused, not given back (W8 step 2) | closed (2026-11-04, M-134): a page goes back when its last cell is freed |
| WO-084 | The registry folds case for Latin, Greek and Cyrillic only; Windows' upcase table covers all of Unicode (W8 step 2) | closed 2026-12-25: the whole table, generated from Unicode by `make-nt-upcase.py` and equal to Wine's l_intl.nls on all 65,536 units; the registry, NT object names and ntdll's Rtl functions share it (`nt-registry.txt`, `win-ntrtl.txt`) |
| WO-085 | Symbolic keys (REG_OPTION_CREATE_LINK) are NOT_SUPPORTED (W8 step 3) | open |
| WO-086 | Every process's current user is `\Registry\User\.DEFAULT`: there are no tokens to name another (W8 step 3; with SEC) | open |
| WO-087 | RtlQueryRegistryValues hands a REG_EXPAND_SZ over unexpanded (W8 step 3) | closed (2026-12-24): RtlExpandEnvironmentStrings_U |
| WO-088 | A registry change made in the last second before nothing else calls the registry waits for the next call: no flush at shutdown or when idle (W8 step 3) | **closed 2026-12-24**: any NT service writes it once its time has come, and a process's end at once (`nt-key.txt`). One killed by a signal inside that second leaves it for the next NT program |
| WO-089 | NtNotifyChangeKey and NtNotifyChangeMultipleKeys are MISSING (ntdll:reg's test_notify) | **closed 2026-12-25**: test_notify has no failure (`nt-key.txt`). An APC and a second key are refused, the status block is not written after the call, and a watch outlives the thread that asked |
| WO-090 | NtQueryObject does not answer for a key handle (ntdll:reg's test_NtDeleteKey) | closed (2026-12-24): the basic, name, type and handle-flag classes, for every kind of handle |
| WO-091 | WoW64 registry redirection (KEY_WOW64_32KEY views) is not done: ntdll:reg's test_redirection fails, as WoW64 is not planned | out of plan |
| WO-092 | Registry keys have no ACLs: any process may open any key (with SEC) | open |
| WO-093 | A hive larger than the 1 MiB staging buffer is not saved, nor could it be loaded: both take the whole image in one buffer (W8 step 3). Since M-138 a refused save is retried after a minute and said once | closed (2026-12-23, with M-285): both go through a window of the buffer |
| WO-094 | REG_EXPAND_SZ is not expanded by RegGetValue or RegQueryValue (no environment expansion in advapi32 yet) | closed (2026-12-24) for RegGetValue; RegQueryValue hands over what is stored |
| WO-095 | RegLoadMUIString does not load "@file,-id" resource strings | **closed 2026-12-24**: "@file,-id" loads the file and reads the string (`win-ntrtl.txt`) |
| WO-096 | RegSaveKey, RegLoadKey, RegUnLoadKey, RegLoadAppKey, RegSetKeySecurity are refused | open |
| WO-097 | No access tokens: OpenProcessToken fails, AdjustTokenPrivileges has nothing to adjust, SetEntriesInAcl and the ACL API are missing (advapi32:registry stops there) | open (with SEC) |
| WO-098 | kernel32:console stops at FreeConsole; kernel32:debugger at GetSystemWow64DirectoryW | open: GetSystemWow64DirectoryW answers ERROR_CALL_NOT_IMPLEMENTED since 2026-12-24, as a Windows without WoW64 does, and FreeConsole, AllocConsole and AttachConsole are there; kernel32:console then runs 4 tests and fails 2, opening CONOUT$ and asking for its screen buffer. 2026-12-25: it stops at SetConsoleScreenBufferSize |
| WO-099 | NtWriteVirtualMemory and NtReadVirtualMemory reach only the regions in the NT personality's list, so a process's own main stack is refused (W8 step 6) | closed (2026-11-03): a PRESENT region is reached too, host-tested |
| WO-100 | gdi32's GetObject refuses only a buffer below 64 KiB; any other bad pointer faults, where Windows answers ERROR_NOACCESS from under an exception handler (W8 step 6) | **closed 2026-12-24**: the copy goes through NtWriteVirtualMemory, and a refusal is ERROR_NOACCESS |
| WO-101 | No window system: classes, windows, messages, cursors, icons, menus, accelerators, desktops (user32:class, static, resource, winstation stop there) | open (with the UI) |
| WO-102 | Resources are not read from an image: LoadString and the Load* family fail | **closed 2026-12-24**: LdrFindResource_U and LdrAccessResource read the image's directory, with every offset compared with its size, and LoadString and the Load* family stand on them |
| WO-103 | SystemParametersInfo and EnumDisplayDevices are missing (user32:sysparams, monitor) | open (with the UI) |
| WO-104 | GDI regions, mapping modes, graphics modes and paths are missing (gdi32:gdiobj, clipping, dc, mapping stop at CreateRectRgn, SetMapMode, SetGraphicsMode) | open |
| WO-105 | Pattern and DIB brushes, ExtCreatePen, DIBs and DIB sections, palettes, fonts and ICM are missing, and nothing is drawn (gdi32:brush, pen, bitmap, path, palette, font, icm) | open |
| WO-107 | S6: A directory listing is kept by position, so a program that deletes entries while it walks one skips the next entry. `SHFileOperationW` asks for the listing again after each removal; any other program would still see it | `rmdir /s` before the workaround | **closed 2026-12-24**: every filesystem gives positions that keep their place since 2026-12-22 (`list_from`); tested through NtQueryDirectoryFile, and SHFileOperationW lists once |
| WO-108 | S6: cmd ended with an access violation at address 0x8000400000 on two boots, on the `if exist "dir\nul"` after a `rmdir` of a non-empty directory. The same lines ran clean on another boot, so it is intermittent and its cause is not known. The `[SIG]` line now carries the faulting `rip`, to name it the next time. Separately, `NUL` is not recognised as a device, so that test is false where Windows says true | cmd.exe | open, in part (2026-12-24): `NUL` is a device in every directory. The access violation has not been seen since and stays unexplained |
| WO-109 | S7: An MSVC program's import address table is in .rdata, read-only, and ntdll's loader stored into it: FinalCommander's Windows build died on its first import (an access violation in ntdll). | **closed 2026-11-27**: the loader makes each descriptor's table writable while it fills it and gives the page its protection back, as Windows' loader does; fcmd.exe then ran to its first missing function |
| WO-110 | S7: No entropy device for a Windows program: Windows' bcrypt, bcryptprimitives and RtlGenRandom read the kernel's pool through an ioctl on \\Device\\CNG, and this kernel has no device namespace and no NtDeviceIoControlFile | **stand-in 2026-11-27**: a private NtQuerySystemInformation class (0xF000, `VIBEOS_NT_SYSTEM_VIBEOS_RANDOM`) reads the pool /dev/urandom reads; our three DLLs use it. It stays until the device namespace exists, then the DLLs move to the ioctl and the class goes; a second private class (0xF001, `VIBEOS_NT_FILE_VIBEOS_CONSOLE`) stands in for condrv's console ioctls the same way - a terminal's input mode, pending bytes and size |
| WO-111 | S7: FinalCommander's Windows build imports 174 functions no DLL here exports and 12 DLLs that are placeholders | **closed 2026-11-28**: everything it calls on the way to its panels, F7 and F10 is written (S7 step 3.2-3.3) and FCMDT gates it; what it imports and does not call - services, certificates, sockets, OLE, toolhelp - is still bound to named stubs and says so if a later path reaches it |
| WO-112 | S7: WaitOnAddress polled once a millisecond and its wakes did nothing - a tick per hand-over of every Rust lock | **closed 2026-11-28**: a waiter sleeps on an alert to its thread id (NtWaitForAlertByThreadId, NtAlertThreadByThreadId) and a wake takes it off the list and alerts it, as Windows' RtlWaitOnAddress does |
| WO-113 | S7: A file associated with an I/O completion port: overlapped I/O does not complete into a port, so CreateIoCompletionPort with a file handle is refused with ERROR_NOT_SUPPORTED, and SetFileCompletionNotificationModes, ReadFileEx and WriteFileEx are not written | open: needs overlapped I/O in the NT file layer, and is what Rust's socket and pipe I/O on Windows uses |
| WO-114 | S7: The console's input records are keys only: no mouse, focus, menu or window-size events; a cursor position GetConsoleScreenBufferInfo does not know; ToUnicodeEx and the layout are en-US and translate nothing, so a Ctrl or Alt key is named by its virtual code alone | open |
| WO-115 | S7: FinalCommander's Windows build takes some forty seconds for its first listing of `C:\` on the gate's machine, where the Linux build takes a few: not yet measured where the time goes (the per-tick polling of every NT wait is the first suspect) | open |
| WO-116 | S7/F3: run three at a time (2026-11-30), boots go silent at FinalCommander's Windows build - every core in ks_wait_tick, FCMDT's last line `FCMD_READING 0 bytes`, then nothing for 45 s - in five boots of six, with and without F3 step 1's script; single boots pass, and six of six passed on 2026-11-28. FCMDT's read is not where it waits (a non-blocking master changed nothing). Suspect, from reading (not yet tested): hw_schedule ends a slice early only when the task is no longer RUNNING, and a task waiting in ks_block_point stays RUNNING - it only sets `id.sleeping`, which nothing in the scheduler reads - so each of the Windows build's ten waiting threads holds its core in hlt for a whole slice (task_switch.c, the slice check in hw_schedule). Next: end the slice of a sleeping task when another is runnable, and see whether the six boots come back. Evidence in .boot-evidence/f3-step1-wedge* | **closed 2026-11-30**: so it was, in part. A sleeping task now ends its slice as a blocked one does (`hw_schedule`); six boots three at a time went from 0-2 of 6 to 5 of 6, every second boot `bad=none`, and the sixth stopped on M-146's mount-lock instrument, a different open defect. A second run of six, with M-146's guard, was 5 of 6 again, and the sixth was this signature once more - every core waiting at the Windows build's start (.boot-evidence/wo116-after-fix). Less often, not gone. **Closed 2026-11-30**: a `[SCHED] STARVED` instrument (task_life.c, the clock owner once a second: a task READY five seconds with no core prints the whole table) fired on all six healthy boots too - FCMDT READY with `vrt=0x1a9400` behind nine Windows-build threads at `0x54800`, its `FCMD_WAITING` jumping from 20 s to 58 s. The machine charges a task for every tick it holds a core, asleep in a wait's hlt included, so FCMDT, which mostly polls, carried 1,363 ticks of history, and new threads enter at the minimum: it waited until nine idle threads had each caught up, 38 s on a healthy boot and past the gate's 45 on a slower one. A waiter taken off its core now rejoins no further ahead than one slice above the lowest runnable of its class (`vibeos_sched_policy_rejoin`, called from `hw_schedule`); a task that never waits is never moved. Six boots three at a time: 6 of 6, no STARVED line for FCMDT, `FCMD_WAITING` only during the exec. Host test in sched_policy_tests.c, cases in sched-rejoin.txt both red. Still printed every boot, and not this defect: slot 3 (pid 4), busy and never waiting, READY for five seconds once or twice - which was the kernel task, waiting for userland with a bare hlt that never said it was a wait, so charged as work; it marks itself asleep there now and is no longer reported. The slice rule of the morning (5d4bd9dc) is gated by `slice_ended_asleep`, counted only where being asleep is the whole reason; removing the rule turns a boot red with `sched_slice_never_ended_asleep` (sched-wait-slice.txt). 2026-12-05: STARVED came back once with the four programs of the group started together under `thread=multi` - the Windows build's threads READY five seconds *above* the waiters, not behind them - and `F7 made no directory`. A second mechanism: admission and rejoin read the floor off blocked tasks too; fixed with a per-class floor that only rises (M-162, sched-floor.txt). 2026-12-10: `F7 made no directory` once in six boots again, and this time with **no** STARVED line - the main thread of fcmd.exe parked in its syscall 59, its workers idle. Not the starvation mechanism, or one the instrument does not see. Evidence `build-gcc-Release/evidence/wo116-f7-1210/` |
| WO-106 | Windows' files were in three places (`/win`, `/windows/system32/config`, kernel32's `C:\win`) | **closed 2026-11-10** (E4-023): `C:\Windows` is `/usr/lib/windows`, the DLLs are in its `system32`, the hives in `/var/lib/windows`; only C: is mapped, and only that one directory of it |
| WO-117 | W7 step 2's remote-thread check failed once (2026-12-10, 1 boot of 6 on the #224-#226 fixes, which touch neither NT nor thread creation): hello.exe printed `NT_HELLO_FAIL remote_thread_ran` - the child it made did not end with the 77 the remote thread passes - and the gate also reported `nt_dll_not_loaded`. The check gives the child a fixed 200 ms to get past its loader before the thread is made in it, which a loaded host can exceed; not yet shown to be that. Evidence `build-gcc-Release/evidence/wo117-remote-thread/` | closed 2026-12-24: the check waits for an event the child sets once it is up, for up to 15 s. That the 200 ms were the cause was never shown; a new failure would be another one |
| WO-118 | Watching a directory: ReadDirectoryChangesW is refused with ERROR_INVALID_FUNCTION (2026-12-24). It was missing, which ended FinalCommander once a directory could be opened with FILE_FLAG_BACKUP_SEMANTICS. The kernel's inotify is what it would stand on | **closed 2026-12-25**: NtNotifyChangeDirectoryFile (kernel/abi/nt/change.c) stands beside inotify on the same hook of the file layer; `kernel32:change` and `ntdll:change` run to their end (`nt-change.txt`). A handle has the filter of its first call, 1 KiB of what happened between two, and past that is told to look |
| WO-119 | UTF-7 (code page 65000) is not converted: WideCharToMultiByte and MultiByteToWideChar take it for Windows-1252, so `kernel32:codepage`, which tries every character of the BMP twice, prints a failure for each and does not reach its end in a boot (2026-12-24) | closed 2026-12-24 (rtl/utf7.c): its UTF-7 tests pass, and it goes on to GetThreadLocale, which is missing |
| WO-120 | A thread's stack is one committed reservation of 4 MiB with no guard page, where Windows commits the first pages, puts a guard below them and grows; VirtualQuery finds the first thread's stack free. The guard and the growth themselves are there (WO-003) - `ntdll:virtual` (about 40 failures) | closed 2026-12-25: a megabyte or what the program's header says, the first pages committed, a guard page, growth from the program and from a service, and stack and TEB given back when the thread ends, which nobody did (`nt-thread.txt`, `nt-memory.txt`, hello.exe). The first thread's stack is still the kernel's, with no allocation base of its own |
| WO-121 | `kernel32:process` stops at GetStartupInfoA and WritePrivateProfileStringA, which are missing (2026-12-25) | open |
