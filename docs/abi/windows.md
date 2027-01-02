# The NT personality: Windows programs on Giano OS

The second ABI after Linux's. Decided on 2026-10-13, after the Linux plan's L7,
and first of the six things [../roadmap.md](../roadmap.md) puts before L8.

## What was decided, and why

**Our own `ntdll.dll`, and an NT personality in the kernel under it.** A Windows
program never makes a system call itself: it calls `ntdll.dll`, and the numbers
`ntdll` uses change with every Windows build. So "Windows system calls" is not a
table of someone else's numbers to honour, as Linux's was - it is a choice of who
writes `ntdll`. We do, from scratch, as ReactOS and Wine did: its `Nt*`
functions call a second table of rows in the kernel, numbered by us because our
`ntdll` is the only caller, and those rows reach the kernel through
`include/vibeos/ksvc.h` exactly as the Linux handlers do. That is what the
services interface was kept personality-neutral for since docs/abi/ A2. No
Microsoft binary is shipped or needed.

The alternatives, and why not: running Wine as a Linux program would bring
Win32 almost for free on L1-L7 and give the kernel no Windows personality at all;
honouring one real Windows build's syscall numbers under Microsoft's own `ntdll`
ties the system to a build and to binaries that cannot be distributed.

**Handles and objects live in the kernel.** A portable object manager, with a
handle table per process - the counterpart of A3's open file descriptions.
`WaitForMultipleObjects` over events, mutexes, semaphores, threads and processes
needs the kernel anyway, and a user-space subsystem service would be one more
moving part on every wait. [../compatibility.md](../compatibility.md) proposed a
service outside the kernel; what stays outside is what does not need it - the
registry, and later the window system.

**The oracle is Wine's conformance tests.** Wine's own tests of `ntdll` and
`kernel32` (`dlls/*/tests` in the Wine source), built with mingw-w64 into PE
executables. Each is run first under Wine on the build host, which is what the
answers are compared with - the corpus's rule, "compare with what the reference
printed, not with what you expect". They are LGPL and used only as an oracle:
nothing of Wine goes into Giano OS, which is GPLv3, and our `ntdll` and `kernel32`
are written without its code in front of us.

Unlike LTP, the tests cannot be the measure from the first day: they need a PE
loader, an `ntdll`, a `kernel32` and a C runtime before the first line runs. W1
gets a program of our own to print "hello"; from W2 on the tests measure.

## The pieces

| Piece | Where | Built with |
|---|---|---|
| PE32+ loader: map, relocate, resolve imports against our DLLs, TEB and PEB (GS base), first thread | the kernel's exec layer, beside ELF | the kernel's compiler |
| NT rows: `Nt*` services, our numbering, a registry like `linux_syscalls.def` | `kernel/abi/nt/` | the kernel's compiler |
| Object manager: object types, per-process handle tables, waits | `kernel/ob/`, portable, host-tested | the kernel's compiler |
| `ntdll.dll`, then `kernel32.dll` and a C runtime | `user/win/` | mingw-w64 |
| The oracle: Wine 9.0's `ntdll` and `kernel32` tests | `scripts/dev/winetest-build.sh`, cached outside the tree | mingw-w64 |

The NT handlers follow the Linux handlers' rules: nothing under `kernel/abi/nt/`
names the architecture, every user pointer is judged before it is used, and
`check-abi-layering.py` covers the directory from its first file.

## Steps

| Step | What | Measured by |
|---|---|---|
| W0 | This plan; the oracle built and run under Wine on the host, its results recorded; the registry's format | the list of tests per area, and Wine's own answers |
| W1 | PE32+ loader and process start; `ntdll` minimal (`NtWriteFile` to the console, `NtTerminateProcess`) | a program of ours prints "hello" |
| W2 | Object manager and handles: `NtClose`, `NtDuplicateObject`, events, mutants, semaphores, `NtWaitForSingleObject`/`Multiple` | `ntdll:om`, `ntdll:sync`, `kernel32:sync` |
| W3 | Memory: `NtAllocateVirtualMemory`, `Free`, `Protect`, `Query`; sections and views; and, from the reviews, an address space shared as one object between CLONE_VM processes (M-100), a page cache that knows files by node so a view maps from its handle (M-106), kernel stacks in a region of their own with guard pages and #PF/#DF on IST stacks (M-108) | `ntdll:virtual`, `kernel32:virtual` |
| W4 | Files: `NtCreateFile`, `Read`, `Write`, `QueryInformationFile`, directories; `\??\C:\` onto the VFS, names without case | `ntdll:file`, `ntdll:directory`, `kernel32:file` |
| W5 | Threads and exceptions: `NtCreateThreadEx`, TLS, SEH through `KiUserExceptionDispatcher`, APCs, alertable waits | `ntdll:exception`, `ntdll:thread`, `kernel32:thread` |
| W6 | Processes: `NtCreateUserProcess`, environment, command line, exit codes | `kernel32:process` |
| W7 | `kernel32` and the console, as far as the tests ask | the rest of `kernel32`'s tests |
| W8 | advapi32 with the registry in the NT personality, user32 and gdi32 without a window system; the personality optional | `ntdll:reg`, `advapi32:registry`, user32's and gdi32's tests |
| W9 | The window system: windows and messages, a GDI that draws, each program a client of the compositor | user32's and gdi32's tests; a Windows program in a window of the desktop |

Each step is closed as an L-step is: host tests, sabotage cases, check, six
boots, and the step's own tests from the oracle.

## What this plan does not do

No graphics until W9: the window system waited for the user interface, which is
there since 2026-12-31. The registry was to be a service outside the kernel; W8
reversed that (see W8). Originally: no registry in the kernel: when `kernel32`'s tests
need `advapi32`, the registry is a service of its own. No 32-bit programs (WoW64).
No driver model. Each of those is a later decision, made when a test or a program
asks for it.

## W0 (2026-10-13): done

- The oracle's source is Wine 9.0 (`tests/corpus/sources.txt`), the version Ubuntu
  24.04 packages as `wine64`, so the tests and the reference answering them are
  one release. Its sha256 is pinned on first use: WineHQ signs its tarballs with
  PGP and publishes no digest.
- `ntdll` has 25 test files and `kernel32` 34; `kernelbase` 4, `msvcrt` 13 and
  `ucrtbase` 8 come later, if a step needs them.
- Built by Wine's own build system (`scripts/dev/winetest-build.sh`), configured
  without X and without any host library, making only the two test executables.
  Compiling the test files alone against mingw-w64 was tried first and does not
  work: they include headers Wine generates from IDL, Wine's headers and mingw's
  disagree on basic types, and they link against helpers that live in Wine's own
  import libraries. Host needs: mingw-w64, flex, bison, and `wine64` for the
  answers.
- The executables import `user32` and `advapi32` besides `kernel32`, `ntdll` and
  `msvcrt`, though nothing W1-W6 measures calls into the first two. Giano OS will
  need stubs of both that load and answer nothing, before W2 runs a single test.
- Run under Wine on the host by `scripts/dev/winetest-run-host.sh`, which keeps
  every test's output and Wine's own summary line; a test's exit code is its
  failure count. The answers are kept in `tests/corpus/winetest-wine9.txt`.
- Every service the plan has to provide is listed, one by one, in
  [nt-services.md](nt-services.md): Wine 9.0's 237 `Nt*` system calls, each
  given to a step, to the registry service, to the security plan, or refused
  with its reason.

### What Wine answered (Wine 9.0 on WSL2, 2026-10-13)

58 tests: 25 of `ntdll`, 33 of `kernel32`. 52 end with no failure. Six do not,
and Giano OS is compared with the answer, not with a pass:

| Test | Wine's answer | What it means for the plan |
|---|---|---|
| `ntdll:exception` | stops at the 38th case of its fault table, no summary | W5 cannot take this file whole as its measure; its cases before the stop can |
| `kernel32:virtual` | stops; 679 failures printed, the process that printed them never summarised | On Giano OS since W3: no failure, then CreateProcessA (W6) |
| `kernel32:loader` | 48 failures, all one check of section protections (`got 0x4, expected 0x8`) | W1's loader is compared per check, not per file |
| `kernel32:process` | 44 failures: console modes, a standard handle of a GUI program, one error code | W6 |
| `ntdll:wow64` | 4 failures | 32-bit programs: not planned |
| `kernel32:console` | 1 failure | W7 |

A test that starts copies of itself prints one summary line per process; the
run script takes the parent's (the largest) and calls a log whose printed
failures outnumber its summaries incomplete - taking the last line, as the first
version did, reported `kernel32:virtual` as a child's "0 failures".

W0 is done. Next: W1, the loader and a program of ours that prints "hello".

## W1 (2026-10-14): done

A PE program built by mingw-w64 runs on our own `ntdll`, from a boot's shell
like any program: `/win/hello.exe` checks its TEB through `%gs`, its PEB, and
each W1 service, and prints `NT_HELLO_OK` through `NtWriteFile`. The gate
requires the line.

What it took, in the order it was built:

1. **A `%gs` for each task** (`0d83e8e`). The kernel kept its per-CPU block in
   GS.base for good and never ran `swapgs`; a Windows program reaches its TEB
   through `%gs`. Every entry swaps when GS.base is not inside the kernel image
   - deciding by GS.base, not the saved CS, so an `iretq` that faults after the
   exit's swap still finds the kernel's block - and every exit to ring 3 swaps
   back with interrupts off. Linux's `ARCH_SET_GS` works on top of it.
2. **A PE32+ parser** (`f2c598d`, `kernel/core/pe.c`) that describes an image in
   the ELF parser's segment form, so the architecture places it with the mapper
   it has. Tested against an image mingw-w64 linked, compared with what mingw's
   `objdump` says of it.
3. **The NT personality**: `kernel/abi/nt_services.def` (all 237 services, the
   number being the line), a registry checked against the rows at boot in both
   directions, a dispatcher that reads Windows' convention - four arguments in
   `r10`, `rdx`, `r8`, `r9`, the rest from the caller's stack at `+0x28`,
   judged before they are read - and the six W1 services. A service with no row
   is `STATUS_NOT_IMPLEMENTED`, counted and named on the console; the gate
   allows exactly one, the probe `hello.exe` asks for on purpose.
4. **Loading**: exec of a file that starts `MZ` maps the program below the
   stack, `/win/ntdll.dll` above the heap, and five pages for the PEB, the
   process parameters and the TEB just below the mapping area; binds the task to
   the NT personality; and starts the thread at ntdll's entry with the PEB in
   `rcx` and the TEB as its `%gs`. Our ntdll resolves the program's imports
   against its own exports and calls its entry.
5. **Our ntdll** (`user/win/ntdll`): one stub per service, generated from the
   same `.def` the kernel is checked against, and `layout_check.c`, which holds
   `include/vibeos/nt_layout.h` against mingw-w64's `winternl.h` and `winnt.h`
   at every build.

Decisions W1 made that later steps inherit, each said where it is made:

- **A handle is a descriptor** for now: `(fd + 1) * 4`, so the standard handles
  are 4, 8 and 12. W2's object manager decides whether NT handles get a table
  of their own or share the descriptor table, which already holds typed,
  counted objects.
- **No relocation**: an image is placed where its header says, inside the
  window it is allowed, or refused (`pe_needs_relocation`). Wine's test
  executables are linked at `0x140000000` and need it, so it is W2's first
  piece of work, before a single test runs.
- **`/win`** is where the DLL and the program live, provisionally: the
  filesystem's hierarchy is the roadmap's next item.
- **One process, one thread**: `NtTerminateProcess` and
  `NtQueryInformationProcess` answer for the caller only; the parent of an NT
  program is a Linux one, so the kernel builds the process parameters itself
  from `argv` until W6's `NtCreateUserProcess`.

Measured: host tests (`nt_abi_tests.c`, `pe_tests.c`), sabotage on the host
(`core-pe.txt` 8/8, `nt-dispatch.txt`, `nt-services.txt`, `nt-start.txt` 13/13)
and at boot (`arch-gs-boot.txt` 2/2, `nt-hello-boot.txt` 1/1), check, six boots.

Next: W2 - base relocation, stub `user32` and `advapi32` for the tests' imports,
then the object manager, handles and waits, measured by `ntdll:om`,
`ntdll:sync` and `kernel32:sync`.

## W2 (2026-10-15 to 2026-10-17): done

What W0's measurement says W2 has to be. Wine's `ntdll_test.exe` is an
eight-megabyte image linked at `0x140000000`, and it imports 318 functions
from five DLLs - 141 from `kernel32`, 113 from `ntdll` (most of them `Rtl*`,
not system calls), 44 from `msvcrt`, 13 from `advapi32`, 7 from `user32`;
`kernel32_test.exe` imports 612. So before the first test can run, three things
the plan placed later have to come first:

1. **Base relocation.** `0x140000000` is no user address here. The kernel
   places an image it cannot put where it asks at `USER_BASE + 8 MiB` (an NT
   process has no `brk`) and applies its relocations as each page is filled -
   one `.reloc` block per page, a value straddling two pages read from the file
   and written in halves. Tested against mingw's own image and `objdump`'s list
   of its relocations; `hello.exe` is linked at mingw's default base, so every
   boot relocates it.
2. **Loading DLLs from disk.** On Windows that is ntdll's loader calling
   `NtOpenFile`, `NtCreateSection(SEC_IMAGE)` and `NtMapViewOfSection` - so a
   minimal form of each comes forward from W3 and W4, and the image mapping is
   the kernel's, relocation included.
3. **DLLs that load before they are complete.** A missing export is bound to a
   stub that, when called, prints `unimplemented: kernel32.CreateFileA` and ends
   the process. The tests then say which function to write next, as LTP did for
   Linux. `msvcrt.dll` - formatting, strings, a heap, `argv` - is written in
   full now, being the test harness's own runtime.

**Handles are descriptors** (decided here; W1 left it open). An NT handle
names an entry of the process's existing descriptor table, `(fd + 1) * 4`;
the entry's spare 32 bits hold the handle's access mask. Events, mutants,
semaphores and sections become description types, as eventfd and pidfd already
are, with an NT extension to their operations: whether the object is signalled
for a waiter, and what acquiring it does. Reference counting, closing, fork and
the wait machinery are then the ones seven phases of Linux work have tested,
not a second set; named objects are a namespace of names onto descriptions.

Order: relocation; the object manager's core (types, `NtClose`,
`NtDuplicateObject`, the namespace); `NtOpenFile` and image sections; ntdll's
loader; events, mutants, semaphores and the waits; then `ntdll:om` and
`ntdll:sync` run.

### Done: base relocation (`8cdb675`)

`hello.exe` is linked at `0x140000000` and every boot moves it to
`USER_BASE + 8 MiB`; the kernel's log says `moved from 0x140000000`.

### Done: the object manager's core, events and waits (`f8dfd6f`)

`NtClose`, `NtDuplicateObject`, events and both waits, on the descriptor table
with access masks and a flat namespace of whole paths. Host-tested, 19 sabotage
cases red; no Windows program uses them at boot yet.

### Done: msvcrt.dll

Wine's test executables import their C runtime from `msvcrt.dll`, so Giano OS
ships one, written from the C standard and Microsoft's documentation and never
from another implementation: `user/win/msvcrt`, a freestanding x64 DLL
exporting exactly the 74 names the tests import (`msvcrt.def`), importing only
`NtWriteFile`, `NtTerminateProcess` and `NtQuerySystemTime` from our `ntdll`.
It is not loaded by anything yet.

- **The logic is portable C** (`crt_core.c`, `uint16_t` for a wide character,
  `int32_t` for msvcrt's `long`) that mingw-w64 builds into the DLL and the
  host builds into `vibeos_msvcrt_tests`; `msvcrt.c` is the Windows part -
  the exported names, the three standard streams (`__iob_func` returns an array
  whose element size is checked against mingw's `struct _iobuf`), the heap's
  16 MiB arena in `.bss`, the command line from the PEB.
- **msvcrt's printf, not C99's**: `%ld` is 32 bits, `%I64d`/`%Id` exist, `%p` is
  sixteen upper-case digits, `%n` is refused, exponents have three digits, a tie
  rounds away from zero, infinities are `1.#INF`, and `_vsnprintf` returns -1 for
  a truncated result and writes no NUL then. Where it agrees with C99 it is held
  against glibc's `snprintf` (about 5,950 generated cases per seed, the seed
  printed; floating point is expanded exactly and rounded once, which is the
  only way to agree at every precision).
- **Absent services are answered as a runtime with nothing behind it would**:
  no files until W4 (`fopen` fails, `fgets` finds nothing), no environment
  block (`getenv` finds nothing), no locking until W5 (the heap, `strtok`'s
  position and the generator's seed are statics).
- **Measured**: `vibeos_msvcrt_tests` (3.2 million checks), a layout check
  against mingw-w64's headers at every build, `check-msvcrt-exports.py`
  (exports equal the `.def`, imports are `ntdll.dll` alone), and sabotage
  (`cases/win-msvcrt.txt`, 20 of 20 red).

It runs: every Windows program at boot and every Wine test loads it (below).

### Done: image sections and ntdll's loader (`326cbfc`, `46a98a4`, `042f560`)

`NtOpenFile` maps `\??\C:\` onto the VFS root; `NtCreateSection(SEC_IMAGE)` and
`NtMapViewOfSection` place an image in the DLL window at 64 KiB granularity and
relocate it, answering `STATUS_IMAGE_NOT_AT_BASE` when it moved. ntdll's loader
brings DLLs in with them, depth first, runs `DllMain`, and binds an import no DLL
exports to one of 2048 stubs that prints `unimplemented: <dll>.<function>` and
ends the process. `stubcall.exe` calls one (`Beep`, which kernel32 will never
have) and the gate asserts the line. Wine's executables have seventeen sections,
so the image layout holds 24.

### Done: mutants, semaphores, Sleep (`45c97bc`, `a21935f`)

On the events' wait: a mutant is its owner's to take again and to release, its
count the signal state Windows reports; a semaphore refuses a release past its
maximum. `NtDelayExecution` waits on the same clock. Abandonment has its state and
status; the exit path that sets it is W5's.

### Done: our kernel32 (`3923ba0`, `ca080c1`, `395ae7c`)

`user/win/kernel32` replaces the placeholder: the Win32 calls as Nt calls -
named objects under `\Sessions\<n>\BaseNamedObjects` (the PEB says session 1, as
Wine's does), the waits in milliseconds, Sleep, the tick count, `GetModuleHandle`,
`GetProcAddress` and `LoadLibrary` through ntdll's `Ldr*`, the process heap
(`RtlAllocateHeap` and its family, on the Rtl arena), the TEB's 64 TLS slots, the
environment, the standard handles, `WriteFile`. Every failure sets the last error
through `RtlNtStatusToDosError`, whose pairs are the ones Wine's `error.c` checks
on Windows. Exports are `kernel32.def`'s, checked against the built DLL.

**Written ahead of the kernel, on purpose.** Wine's tests for W2 reach files and
threads early - `ntdll:om` a named pipe in its third test, both sync tests a thread
in their second - and a stub ends the test there. So `CreateFile` and
`CreateThread` exist now over `NtCreateFile` (W4) and `NtCreateThreadEx` (W5),
which the kernel answers `STATUS_NOT_IMPLEMENTED` and counts: the test is told the
call failed and goes on, its failures named, as a Linux program was told ENOSYS.
This is the rule for the steps after W2 as well: a kernel32 function may be written
before its service, never instead of it.

### What the oracle says at the end of W2

`scripts/dev/winetest-run.sh build-gcc-Release ntdll:om ntdll:sync kernel32:sync`
(2026-10-17):

| Test | Wine on Linux | Giano OS | Where it ends |
|---|---|---|---|
| `ntdll:om` | 7,347 tests, 0 failures | at least 38 failures | `CreateWaitableTimerA` (a timer object: W5's) |
| `ntdll:sync` | 250 tests, 0 failures | at least 39 failures | a segmentation fault after the keyed-event tests (keyed events: W5's) |
| `kernel32:sync` | 354,502 tests, 0 failures | at least 1 failure | `TerminateThread` (W5) |

The counts are lower bounds: the gate keeps the last forty lines of each test,
and a test that ends at a stub prints no summary. None of them finishes, and
none can in W2: each reaches threads, timers or keyed
events, which are W5's. What W2 promised - handles, events, mutants, semaphores,
the waits - is what they now exercise, and the failures they report before the
end are the work list for W5 together with the functions the stubs name.
`ntdll:rtlstr` runs far past W2's scope and reports `RtlDuplicateUnicodeString`
wrong for flags 2 and 3, then calls an Rtl function our ntdll does not export.

**What these boots also showed.** One winetest boot wedged after the tests, in
the corpus shell, with `SWAP_IN_FAILED` on a garbage slot and two
`SWAP_DOUBLE_RELEASE`: the open swap defect M-070
([review_findings_tracker.md](../implementation_progress/review_findings_tracker.md)),
not something W2 wrote. The NT processes make it likelier: an image's `.bss` is
filled when it is mapped, so `ntdll_test.exe` and its DLLs cost about ten
megabytes each before a line runs, and reclaim swaps under that. Lazy `.bss` and a
heap that grows are W3's, and W3 is where the pressure goes away. Evidence in
`.boot-evidence/w2-winetest/`.

### Closing W2

- CI: two defects that every CI job saw and no local check did - the Rtl host
  tests did not build without mingw-w64 (`41c2188`), and `stubcall.exe` called a
  function kernel32 had meanwhile been given (`0646d09`). check.sh ran neither
  path: it now runs the whole of ctest (`2a63723`), and the stub's function is one
  kernel32 is never going to have.
- Sabotage: host cases red for mutants, semaphores, delay, the heap functions and
  the status mapping; `nt-loader-boot.txt` run again after kernel32 - the stub
  returning goes red as named, unbound DLL imports red on the crash they cause, a
  missing export bound to address 0 hangs the boot instead of naming the fault.
- Boots: `check.sh all` green; `boots.sh` 6 runs, 5 clean and one in which the
  gate died before booting - three gates on one `efi_root` each taking the
  previous winetest run's executables off, two of them the same file. Fixed in
  the gate, then 6 of 6 with those executables put back on purpose.

## W3 (2026-10-20 to 2026-10-21): done

Measured by `ntdll:virtual` (Wine on Linux: 1,779 tests, 205 todo, 0 failures)
and `kernel32:virtual` (Wine itself does not finish it: 679 failures printed, no
summary - so the target there is to run as far as Wine does and fail where it
fails). Twenty-three services are W3's in the registry; the ones the tests reach
first are NtAllocateVirtualMemory, NtFreeVirtualMemory, NtProtectVirtualMemory,
NtQueryVirtualMemory, and the data sections.

**The mechanism W3 needs is one the memory manager was designed for and never
built.** `VIBEOS_BACKING_ANON` is documented as "zero-filled on first touch",
and only the user stack is: mmap maps every page at once. Windows' model has
two states mmap never needed:

- *reserved*: address space set aside with no pages and no access - a touch is
  an access violation, and the range is not free for anybody else's mapping;
- *committed*: pages promised, made on first touch.

Both are region states, not page-table states. CLAUDE.md records why: an
earlier attempt to reserve without backing could not be told apart from a range
munmap had just freed. A region that says what it is can be. And Windows asks
per region for what it was allocated as - its allocation base and protection -
which NtQueryVirtualMemory reports, and which therefore has to be kept.

Order, each a commit with host tests and sabotage cases:

1. **Demand-zero and reserved regions.** A region flag for "reserved" and one
   for "committed, made on touch"; the page fault maps a zeroed page in a
   committed region as `hw_stack_grow` does for the stack - which becomes one
   case of it - and refuses a reserved one. Every path that walks entries (fork,
   munmap, mprotect, page-out, the range check, mincore) is asked what it does
   with a region that has no pages yet. The allocation base and protection ride
   on the region, and regions of different allocations never merge.
   *Done:* `vibeos_vma_state_t` and `vibeos_vma_insert_alloc` /
   `vibeos_vma_set_state` in `kernel/mm/vma.c`; `hw_stack_grow` serves a
   DEMAND region with the region's own protection and leaves a RESERVED one to
   fault, and `hw_user_range_why` accepts an untouched DEMAND page as it does
   an untouched stack page. munmap, page-out and mincore skip empty entries
   already; mprotect changes the region and the page takes it when made; fork
   copies the region whole. Nothing creates such a region before step 2, so
   the boot cannot see it yet - host tests and sabotage cover the region list.
2. **The four services**, with their Windows rules: reservations at 64 KiB
   granularity, commits at page granularity inside a reservation, MEM_RESET,
   MEM_TOP_DOWN, release only of a whole reservation by its base, PAGE_* to
   region protection and back (PAGE_GUARD and PAGE_NOCACHE recorded), and
   MemoryBasicInformation as Windows fills it. kernel32's VirtualAlloc family
   over them.
   *Done:* `kernel/abi/nt/memory.c`, on `kernel/abi/mem/umem.c` - placing,
   releasing and RLIMIT_AS lifted out of Linux's mm.c, which asks the same
   questions. A region keeps the protection as Windows spelled it
   (`user_prot`), so PAGE_EXECUTE and PAGE_GUARD read back as given. kernel32
   has VirtualAlloc, VirtualFree, VirtualProtect and VirtualQuery with their
   `Ex` forms. The fake kernel makes a committed page on first touch as the
   machine does. hello.exe exercises it at boot: a store into a page nobody
   touched, the kernel's store into another, a reservation committed a page
   at a time, protected, decommitted and released; sabotaging either half of
   the demand fault turns the boot red. Not enforced: PAGE_GUARD and
   PAGE_NOCACHE (recorded and reported), MEM_TOP_DOWN (placed as anything
   else), MEM_WRITE_WATCH and
   MEM_LARGE_PAGES (STATUS_NOT_SUPPORTED).
3. **A heap that grows.** RtlCreateHeap and the process heap on
   NtAllocateVirtualMemory instead of ntdll's 512 KiB `.bss` arena; msvcrt's
   2 MiB arena likewise. This is what makes an NT process cost what it uses.
   *Done:* the heap takes segments of at least a megabyte from
   NtAllocateVirtualMemory (`vibeos_rtl_pages`) when nothing on its free list
   fits, and never gives them back; a pointer is the heap's only inside a
   segment. msvcrt's malloc is RtlAllocateHeap on the process heap, as
   Microsoft's is, and its own arena is gone - its randomised soak now runs
   against ntdll's heap, with segments handed out apart, below the others and
   not at all. hello.exe mallocs three megabytes at boot and frees a malloc'd
   block with HeapFree (`nt_heap_did_not_grow`). HeapCreate - a heap other
   than the process's - is still to come.
4. **Lazy `.bss` for images.** The mapper fills an image's zero-initialised
   tail as a committed demand-zero range instead of allocating it whole -
   ntdll_test.exe and its DLLs each cost about ten megabytes before a line ran,
   and the reclaim that caused is where the winetest boots met M-070.
   *Done:* a page no byte of the file reaches (`vibeos_elf_page_all_zero`) is a
   region made on first touch rather than a frame cleared at exec - in the high
   window only, where NT images and the native programs live. The low window,
   where Linux programs link, lies over the kernel's identity map: a page
   nobody mapped there is present for ring 0, a program's first store to it is
   a protection fault, and the first boot that deferred it there killed every
   static Linux program on its first store to .bss. A page a base relocation
   reaches is built at exec as before (`vibeos_pe_page_relocated`). mprotect
   takes an untouched page and mlock makes one, as Linux faults it in; the
   boot counts the pages left (`pages_deferred`) and fails at zero.
5. **Data sections.** SEC_COMMIT sections backed by an unnamed tmpfs file (as
   SysV shared memory is), file-backed views, NtOpenSection, NtQuerySection,
   NtUnmapViewOfSection.
   *Done:* a section of memory alone is a file on /tmp nothing names, and its
   views map that file's own pages - one memory, however many views. A file's
   section is read-only or copy-on-write, because NtOpenFile opens for reading
   alone until W4, and its views are the process's own copies: a later change
   to the file does not show through them, which is the gap. A view is an
   allocation based at itself, bounded by the section's protection and the
   handle's rights, placed at 64 KiB; NtUnmapViewOfSection takes it whole from
   any address in it, as Wine's does, and NtFreeVirtualMemory refuses it.
   kernel32 has CreateFileMapping, OpenFileMapping, MapViewOfFile(Ex) and
   UnmapViewOfFile. hello.exe stores through one view and reads through
   another at boot (`sec_shared`). Not yet: SectionImageInformation.
   A SEC_RESERVE section's view is address space until a page is committed
   through any view of it: the section's hidden file having the page is what
   says so, and each view learns of it when it is asked about or touched.
6. **Views from the handle's file (M-106's remainder).** The page cache learns
   files by mount and node, so a view is mapped from the description its handle
   holds and never goes back to the name.
   *Done:* the mapper reads an image by the description's node
   (`vibeos_file_node`, getattr, never a lookup by name), and the page cache's
   identity is given for that node (`hw_read_file_node`); the look at the name
   stays for FAT, whose nodes are directory slots (M-106, fixed). A boot of
   this step also found M-117: kill(pid, 0) answered for a process whose last
   thread was on its way out.
7. **One address space for CLONE_VM processes (M-100).** The region list, its
   lock and the break become one counted object that a CLONE_VM child shares
   with its parent instead of copying; threads already share it through the
   process state.
   *Done:* `vibeos_mm_t`, pointed at by the process state; 128 uses moved
   through it mechanically. A CLONE_VM child shares its parent's; exec makes a
   new one, as it always made a new process state (M-100, fixed).
8. **Kernel stacks with guard pages (M-108).** A region of their own in every
   address space's kernel half, an unmapped page below each stack, and #PF and
   #DF on IST stacks so that an overflow faults on a stack that exists and the
   panic names the task. The canary stays as a second line.
   *Done:* 16 KiB stacks in windows of a region at 256 GiB, four guard pages
   below each, the double fault on an IST stack of its own. Not the page
   fault: its handler can wait and be switched away from, and a second fault
   on the same core would land on the IST stack the first still uses - the
   double fault takes the case where the page fault cannot be pushed, as on
   Linux (M-108, fixed).
9. **The oracle.** `ntdll:virtual` and `kernel32:virtual` through
   `winetest-run.sh`, against Wine's answers; the work list they leave.
   *Done.* Its first run found three defects, fixed: ZeroBits refused an
   address the caller named before looking for the conflict there; a
   decommit of size zero was taken from anywhere in an allocation, where
   Windows takes it from the base's page alone and reports a size of zero;
   and kernel32's Create* read the new handle before the call that wrote it
   (C leaves the order of arguments to the compiler) - CreateFileMapping
   returned 0 having made its section. kernel32 gained GetSystemInfo.

   Where the two stand now:
   - `ntdll:virtual`: `test_NtAllocateVirtualMemory` passes whole; then
     `test_NtAllocateVirtualMemoryEx` fails seven checks on the placeholders
     (MEM_RESERVE_PLACEHOLDER, MEM_REPLACE_PLACEHOLDER,
     MEM_PRESERVE_PLACEHOLDER: Windows 10's way of splitting and refilling a
     reservation) and the process dies writing to memory a failed call did not
     give it.
   - `kernel32:virtual`: no failure, then CreateProcessA, which is W6's.

   The work list it leaves: NtAllocateVirtualMemoryEx and the placeholders;
   ZeroBits, which needs somewhere below four gigabytes for an NT process to
   allocate in (the low window since 2026-12-25, WO-001); CreateProcess with W6.
10. **NtAllocateVirtualMemoryEx and placeholders** (2026-10-22), the first
    item of that list, held to Wine's own implementation where its test reads
    the answer.
    *Done:* `nt_allocate` is the body both allocation services share.
    MEM_RESERVE_PLACEHOLDER reserves a placeholder - no access, reserved, filled
    only by MEM_REPLACE_PLACEHOLDER, in place and whole; NtFreeVirtualMemory's
    MEM_PRESERVE_PLACEHOLDER turns all or part of a placeholder's allocation
    back into one, and MEM_COALESCE_PLACEHOLDERS joins two or more side by
    side. A region keeps the marks in its allocation's protection, above every
    PAGE_* bit (`NT_ALLOC_PLACEHOLDER`, `NT_ALLOC_FREE_PLACEHOLDER`), and an
    allocation split in two is regions given a base of their own
    (`vibeos_vma_change_alloc`). MEM_RELEASE now takes any range of pages inside
    an allocation, as Windows 10 and Wine do - `test_NtFreeVirtualMemory` and
    the placeholder test both ask it: the part above is an allocation based at
    itself, the part below keeps its base. kernel32's VirtualFree still refuses
    a release with a size, as Windows' does. The extended parameters are read
    as Wine reads them: at most one of each type, MEM_ADDRESS_REQUIREMENTS
    honoured by placing between the floor and the ceiling
    (`vibeos_umem_place_in`), at the alignment asked.
    Not done: a requirement the arena cannot meet - anything ending below its
    start, above four gigabytes - is STATUS_NO_MEMORY (honoured since 2026-12-25, WO-001);
    MEM_WRITE_WATCH was STATUS_NOT_SUPPORTED until 2026-12-25 (WO-002);
    ARM64EC code is refused, as on an x86-64 Windows. VirtualAlloc2 is not
    added: Windows exports it from kernelbase through an API set, which our DLLs
    do not have.

    Where `ntdll:virtual` stands now: `test_NtAllocateVirtualMemory` passes
    whole; `test_NtAllocateVirtualMemoryEx` fails one check, the write watch
    (line 412); `test_NtAllocateVirtualMemoryEx_address_requirements` fails
    ten, every one an allocation asked to end below 0x30000000 (and the
    frees of what that did not allocate); `test_RtlCreateUserStack` is skipped
    (missing); `test_NtMapViewOfSection` cannot create its test file and the
    process stops at kernel32's SetFilePointer, which is W4's. The list left:
    a low arena for ZeroBits and address requirements (WO-001, done), write watches,
    RtlCreateUserStack, and files.

Steps 1 to 5 are the NT personality's; 6 to 8 are the reviews' findings that
need the same memory work, scheduled here on 2026-10-19.

What the step boots found that was not the step's: M-117 (kill(pid, 0) and a
thread on its way out, fixed in part and reopened when it recurred) and M-070
again, an end-of-boot swap slot in a swap regime the 16 KiB kernel stacks
moved the boot into; both in the tracker, the second now instrumented.

## W4 (from 2026-10-25): files

Measured by `ntdll:file`, `ntdll:directory` and `kernel32:file`. Twenty-six
services are W4's in the registry; before it, NtOpenFile opened an existing
file to read and NtWriteFile wrote at the file's own position, which is what
loading a DLL and printing to a console need.

**What W4 has to decide is how Windows' file model sits on the VFS.** A handle
is a description already (W2), so most of this is translation: dispositions
and options onto create and truncate, the information classes onto stat and
the description's position, and Windows' names onto the VFS's. The two places
where the models differ, and which each step below has to answer for:

- *names*: Windows compares without case, and a filesystem under C: may not;
  the walk has to find `Foo` when asked for `FOO` on tmpfs as FAT already does;
- *sharing*: Windows refuses an open that conflicts with another handle's share
  mode; nothing in the VFS keeps share modes yet.

Order, each a commit with host tests and sabotage cases:

1. **NtCreateFile, and NtOpenFile complete.** The six dispositions, the access
   rights onto the description's mode, DIRECTORY_FILE / NON_DIRECTORY_FILE,
   DELETE_ON_CLOSE, the synchronous-I/O options, and the status block's
   `Information` saying what happened (opened, created, overwritten,
   superseded).
2. **NtReadFile and NtWriteFile complete.** A byte offset, the two special
   offsets (the file's position; the end of the file), STATUS_END_OF_FILE, and
   an event set on completion. Completion is always synchronous here; an APC
   is W5's, with threads that can be alerted.
3. **NtQueryInformationFile and NtSetInformationFile.** Basic, Standard,
   Position, EndOfFile, Allocation, Disposition, Rename, Link, Name, Attribute
   tag, Network open, All.
4. **The small services.** NtQueryAttributesFile, NtQueryFullAttributesFile,
   NtQueryVolumeInformationFile, NtFlushBuffersFile, NtDeleteFile, and
   NtCancelIoFile* (nothing is ever pending).
5. **NtQueryDirectoryFile.** The directory classes, a mask with `*` and `?`,
   restart and single-entry.
6. **Names without case** on every filesystem under C:, and names beyond ASCII
   (UTF-16 to UTF-8 and back).
7. **Share modes and byte-range locks.** The share check at open, NtLockFile
   and NtUnlockFile on the record-lock table (`kernel/fs/filelock.c`).
8. **kernel32's file API** over the services: CreateFile, ReadFile, WriteFile,
   SetFilePointer(Ex), GetFileSize(Ex), the Find* family, DeleteFile, MoveFile,
   CreateDirectory, GetFileAttributes(Ex) and their A forms.
9. **The oracle.** The three tests staged and run at boot, and what they say
   recorded here.

**Done 2026-10-26** (`check.sh all` green with clang, 6/6 boots). Each step is a commit with host tests and sabotage
cases, all red. What the oracle says at the end of W4: `ntdll:directory` runs
to its end (2707 checks, 70 failures; Wine 4328 and none); `ntdll:file` stops
at QueueUserAPC, which is W5's; `kernel32:file` at LocalAlloc. What W4 left
open (it waits since 2026-12-24, WO-006): NtLockFile does not wait (LOCK_NOT_GRANTED whether or not the caller
would) and keeps no Key; names fold ASCII only; a DLL's GetModuleFileName is
refused until the loader's list is asked. Seventeen services the registry still gives W4 are MISSING and move on: named pipes and mailslots, I/O completion ports, extended attributes, scatter/gather, device and filesystem controls, change notification, NtCancelSynchronousIoFile and NtSetVolumeInformationFile - none of them was on the oracle's path. (Since 2026-12-25 pipes, mailslots, completion ports and change notification are there: WO-013, WO-054, WO-113, WO-118.)


## W5 (from 2026-10-27): threads, APCs, exceptions

Measured by `ntdll:thread`, `kernel32:thread` and `ntdll:exception` (the last as
far as its fault table goes: Wine itself stops there, see W0). Eighteen services
are W5's in the registry; before it a Windows process had one thread, a fault
in it ended the process, and every alertable wait was an ordinary one.

**What W5 has to decide is how an NT thread sits on a task.** A Linux thread is
already a task sharing its process's state, and that is what an NT thread
becomes too - the same slot allocator, kernel stack and address space, through
the same door clone uses. What differs is what the thread finds when it starts
and what it leaves when it ends:

- *start*: Windows starts every thread in ntdll (`RtlUserThreadStart`), with the
  routine and its parameter in registers. Here the first thread already starts
  at ntdll's entry with the PEB in rcx; a later one starts at the same entry
  with rcx zero and the routine and parameter in rdx and r8, so the kernel
  needs to know no export of ntdll. Each thread has its own TEB, in memory of
  the process's own, and its own stack, both made by the kernel as Windows'
  does.
- *end*: a thread is an object. Its handle is waited on, signalled when it
  ends, and asked for an exit code after the slot has gone to somebody else -
  so the object keeps the code and names the thread by slot and tenancy, never
  by slot alone.
- *user-mode callbacks*: an APC and an exception both enter user mode at a
  place in ntdll the kernel chose (`KiUserApcDispatcher`,
  `KiUserExceptionDispatcher`) with a context to go back to through
  `NtContinue`. The frame is the program's to change, as Linux's signal frame
  is (L2), and what decides privilege is forced on the way back, never read.

Order, each a commit with host tests and sabotage cases:

1. **NtCreateThreadEx and NtCreateThread, NtTerminateThread.** A task in the
   process, its TEB and stack, the thread object (waitable, with exit code and
   client id), the start in ntdll, the process's last thread ending the
   process; `CREATE_SUSPENDED` waits for step 3.
2. **The thread's information.** NtOpenThread, NtQueryInformationThread and
   NtSetInformationThread for the classes the tests ask (basic, times, TEB,
   priority, affinity, hide-from-debugger as a no-op), NtGetNextThread,
   NtGetCurrentProcessorNumber; thread ids that are thread ids.
3. **Suspend and resume.** NtSuspendThread, NtResumeThread, NtAlertThread,
   NtAlertResumeThread, `CREATE_SUSPENDED`; NtGetContextThread and
   NtSetContextThread on a suspended thread.
4. **APCs and alertable waits.** NtQueueApcThread, NtTestAlert, an alertable
   NtDelayExecution and NtWaitFor* returning STATUS_USER_APC after the APCs
   ran, through `KiUserApcDispatcher` and NtContinue.
5. **Exceptions.** A fault in ring 3 becomes an EXCEPTION_RECORD and a CONTEXT
   on the thread's stack and enters `KiUserExceptionDispatcher`; ntdll
   dispatches through vectored handlers and the image's unwind tables
   (`RtlLookupFunctionEntry`, `RtlVirtualUnwind`, `RtlUnwindEx`), and
   NtRaiseException and NtContinue complete the loop. An exception nobody
   handles ends the process with its code, as now.
6. **Thread-local storage.** The image's TLS directory (`_tls_index`, the
   template, the callbacks) for every thread, and the fiber-local slots.
7. **Timers and keyed events**, which W2's tests stopped at: waitable timers
   (NtCreateTimer, NtSetTimer, NtCancelTimer) and keyed events.
8. **kernel32's thread API** over the services: CreateThread,
   CreateRemoteThread on the current process, ExitThread, TerminateThread,
   GetExitCodeThread, Suspend/ResumeThread, QueueUserAPC, SleepEx,
   the Wait*Ex forms, GetThreadId, the TLS and FLS calls, critical sections
   that wait instead of counting.
9. **The oracle.** The three tests run at boot, and what they say recorded
   here.

**Done 2026-10-28** (`check.sh build` green with 0 warnings, 6/6 boots after
each step). Commits: step 1 `5b1c0e8`, steps 2, 3 and 7 `bae55a4`, step 8
`e1c546a`, step 4 `6b3539a`, step 5 `778c0a0`, step 6 `ef8960a`. ntdll's
exception runtime (`user/win/ntdll/except.c`) was written by the project's
author, adapted from Wine 9.0 under the LGPL 2.1.

What is left open, each said where it applies:

- NtGetContextThread and NtSetContextThread work on the current thread only;
  another thread's saved registers are not reachable through `ksvc.h` yet.
- A waitable timer's APC routine is refused with STATUS_NOT_IMPLEMENTED.
- Only the program's own TLS directory is honoured, not a DLL's; FLS
  callbacks run at FlsFree and not at a thread's end.
- Single-stepping (the trap flag) is not delivered as an exception.
- M-124, the AHCI wedge after RECLAIM_SWAP under host load, came back once,
  as 0/6 on a busy host and 6/6 for the same binary on a quiet one.

### What the oracle says at the end of W5

`scripts/dev/winetest-run.sh build-gcc-Release ntdll:thread kernel32:thread
ntdll:exception ntdll:sync kernel32:sync ntdll:om` (2026-10-28):

| Test | Wine on Linux | Giano OS | Where it ends |
|---|---|---|---|
| `ntdll:thread` | 23 tests, 0 failures | no failure printed | `RtlCreateProcessParametersEx` (a child process: W6) |
| `kernel32:thread` | 907 tests, 0 failures | 3 failures | `CreateProcessA` (W6); NtQueryInformationThread classes 0, 1 and 12 on another process's thread answer ACCESS_DENIED |
| `ntdll:exception` | rc=5, no summary on Wine either | 2 failures before the end | single-stepping: the trap flag is neither cleared nor delivered |
| `ntdll:sync` | 250 tests, 0 failures | 5 failures, no summary | keyed events waited on by a second thread time out |
| `kernel32:sync` | 354,502 tests, 0 failures | 4 failures | `SignalObjectAndWait` |
| `ntdll:om` | 7,347 tests, 0 failures | at least 20 failures | `CreateNamedPipeA`: named pipes and object directories |

Every test that stopped in W2 at a thread, a timer or a keyed event now runs
past it. What stops them is W6's processes, named pipes and object directories,
and the failures above, which are the work list.

## W6 (2026-10-29): processes

Done in one pass, at the user's request for speed; what it leaves is listed
below rather than planned in steps.

- **NtCreateUserProcess** (`kernel/abi/nt/process.c`, `1028049`). A new
  process is a fork of its creator whose child execs the image, because that
  is what the kernel underneath makes. The child does not return into its
  parent's code: `vibeos_linux_fork_win64` sets its start - ntdll's entry,
  rcx 3, the address of a block the parent wrote - before it is made ready.
  ntdll hands the block back to NtCreateUserProcess, which recognises it (a
  magic word, and the parent's pid matching the caller's parent) and execs
  the path with the command line split as a C runtime splits it and the
  environment converted. A first version made the child re-issue the call by
  rewinding the frame; the fork then wrote zero into rax and the child issued
  service 0 instead.
- **Process handles**: waitable, reporting the exit code's whole 32 bits
  (read from the zombie, not from the wait status, which keeps a byte);
  NtTerminateProcess and NtQueryInformationProcess take one; NtOpenProcess by
  client id. The last handle reaps an ended child: a Windows parent never
  waits, and an unreaped child holds its slot until the parent ends.
- **RtlCreateProcessParametersEx** and its family (`user/win/ntdll/rtl/process.c`,
  `6d11a65`), and kernel32's CreateProcessA/W, GetExitCodeProcess,
  GetProcessId, OpenProcess, TerminateProcess (`4302613`).
- hello.exe runs itself with "child" and reads back 42; the boot case
  `nt-process-boot.txt` goes red when the zombie's code is lost.

Closed in a second pass (2026-10-30):

- **Inheritance as asked.** A handle crosses only with
  PROCESS_CREATE_FLAGS_INHERIT_HANDLES (bInheritHandles) *and* OBJ_INHERIT
  on the handle, as on Windows: the child marks everything else to close at
  its exec. The standard handles always cross.
- **The standard handles** are the parameters' - STARTF_USESTDHANDLES's three
  from kernel32 - moved onto descriptors 0, 1 and 2 before the exec.
- **CREATE_SUSPENDED**: the child is stopped as NtSuspendThread stops a thread,
  before it reaches the image, with a suspend count of one; NtResumeThread on
  the thread handle lets it go. hello.exe's check waits a second: 20 ms did
  not tell a stopped child from a slow one under TCG, and its sabotage went
  NOT RED until it was a second.
- **An image that is not there** is the parent's STATUS_OBJECT_NAME_NOT_FOUND,
  before anything is made.
- **NtDuplicateObject into another process** with PROCESS_DUP_HANDLE: the
  target's process state is pinned by a reference taken under the
  scheduler's lock, and its table refused once its last thread has closed it.

Still open, and why:

- **CreateRemoteThread into another process** needs a TEB and a stack made in
  *that* address space and a task joined to it; every memory call the NT layer
  has works on the caller's. It belongs with reading and writing another
  process's memory (NtRead/WriteVirtualMemory), which is the same missing
  piece, and with them in W7.
- Taking a handle *out of* another process, and NtQueryInformationProcess
  classes past ProcessBasicInformation.

### What the oracle says at the end of W6

`scripts/dev/winetest-run.sh build-gcc-Release ntdll:thread kernel32:thread
kernel32:process ntdll:exception` (2026-10-29):

| Test | Wine on Linux | Giano OS | Where it ends |
|---|---|---|---|
| `ntdll:thread` | 23 tests, 0 failures | **20 tests, 3 failures, to its end** | - (two NOT_IMPLEMENTED, one INVALID_HANDLE from creating a thread in another process) |
| `kernel32:thread` | 907 tests, 0 failures | 15 failures, no summary | CreateRemoteThread and DuplicateHandle (error 6) |
| `kernel32:process` | 2,564 tests, 44 failures | 4 failures, no summary | `Beep` |
| `ntdll:exception` | rc=5, no summary on Wine either | 2 failures | single-stepping |


## W7 (from 2026-10-30): kernel32 and the console

What W6 moved here first, then what the rest of kernel32's tests stop at, in
the order they stop. The plan for steps 3 onward is the oracle's: each is
"run the tests, fix the first thing that stops one", so their contents are
written when they are measured, not guessed now.

1. **Another process's memory.** NtReadVirtualMemory and NtWriteVirtualMemory,
   and NtAllocate/Free/Protect/QueryVirtualMemory on a process handle rather
   than only the pseudo-handle for oneself; kernel32's ReadProcessMemory,
   WriteProcessMemory, VirtualProtectEx and VirtualQueryEx over them. Every NT
   memory helper works on the caller's address space today; what is missing is
   a copy that walks *another* task's page tables, making a page the region
   promises as the fault would, and an access check per right
   (PROCESS_VM_READ, _WRITE, _OPERATION, QUERY_INFORMATION).
2. **A thread in another process.** NtCreateThreadEx and CreateRemoteThread
   with a process handle: a TEB and a stack made in *that* address space with
   step 1's calls, and a task joined to that process rather than the caller's.
   Measured by `ntdll:thread`'s INVALID_HANDLE and `kernel32:thread`'s
   CreateRemoteThread failures.
3. **The rest of kernel32's tests, run once** - every test the oracle lists
   that no earlier step measured - and the table of where each stops, which
   is the work list for the steps after it.
4. **What stops them**, a step per cause in the order the table gives: the
   console (`kernel32:console`, and `Beep`, where `kernel32:process` ends
   at the end of W6), and each "unimplemented: KERNEL32.dll.X".

### Done: another process's memory (step 1, 2026-10-31)

- **Holding another address space.** Exit and exec free page tables only
  when nobody else holds them, and both ask in one place under the
  scheduler's lock (`hw_aspace_shared_by_other`). A pin there is one more
  holder: `ks_aspace_pin` checks the slot's tenancy under that lock, and an
  exit or exec meanwhile leaves the tables to the pin, whose last release
  frees them. Exit now frees from a copy with the task's pointer cleared under
  the lock, or a pin taken just after its decision would have read tables on
  their way to the allocator.
- **The copy** (`ks_vm_copy`) walks the other process's tables a page at a
  time; a store breaks copy-on-write as the fault would, and a committed page
  nobody has touched is made first (`ks_vm_map_anon`). Through a 512-byte
  bounce buffer, so neither process's mm lock is held while the other's
  memory is touched.
- **NtReadVirtualMemory, NtWriteVirtualMemory**, and
  NtAllocate/Free/Protect/QueryVirtualMemory on a process handle, each asking
  the right Windows asks (VM_READ, VM_WRITE, VM_OPERATION,
  QUERY_INFORMATION). A copy that stops at a page it cannot reach reports
  STATUS_PARTIAL_COPY and how far it got. kernel32's ReadProcessMemory and
  WriteProcessMemory, which makes a read-only page writable for the write and
  gives its protection back, as Wine's kernelbase does.
- `t_remote_memory` on the fake kernel, six sabotage cases
  (`nt-remote-memory.txt`), all red; hello.exe writes into a suspended child
  across a page boundary and reads it back, and `nt-remote-memory-boot.txt`
  goes red when the store goes nowhere.

Not reached, and named: a page of a view nobody has touched, and a page in
swap - the fault that would bring either is the owner's, and the copy reports
a partial one. A suspended child had not yet exec'd its image either (W6's
fork then exec), so what was written into it went with the exec; since
2026-12-26 its creator waits until the child is its own image (WO-017).

What the oracle says after step 1 (2026-10-31, `ntdll:thread kernel32:thread
kernel32:process kernel32:virtual`): `ntdll:thread` and `kernel32:process` as
at the end of W6; `kernel32:thread`'s failures are CreateRemoteThread (step 2)
and NtQueryInformationThread on another process's thread; `kernel32:virtual`
now reaches `test_VirtualAllocEx` and fails it before any remote call - the
test's own VirtualAllocEx on itself answers ERROR_NOT_ENOUGH_MEMORY after
`test_VirtualProtect`'s failures, so the address space is spent before it
starts. That is step 3's to read.

### Done: a thread in another process (step 2, 2026-10-31)

- **NtCreateThreadEx with a process handle**, asking PROCESS_CREATE_THREAD.
  The TEB and the stack are made in the target's memory through step 1's
  calls (`nt_mm_alloc_rw`, `nt_mm_write`), the thread starts at the target's
  ntdll entry with the target's PEB, and it joins the target through a task of
  it whose tenancy is asked again under the scheduler's lock as the registers
  are taken (`ks_thread_regs_of`): a process that ended meanwhile gets no
  thread. A thread made from outside starts with no signal blocked.
- **An orphaned pin is not freed while a task holds the tables**: a thread
  made into a process while it was pinned holds them from then on, and its
  exit frees them.
- The caller's own threads go the same way now - one path, the pseudo-handle
  being a process like any other.
- kernel32's CreateRemoteThread is CreateThread's body; CreateThread calls it
  with the current process.
- NtQueryInformationThread answers ThreadBasicInformation, ThreadTimes,
  ThreadAmILastThread and ThreadIsTerminated with
  THREAD_QUERY_LIMITED_INFORMATION, as Windows does (`kernel32:thread`'s
  test_thread_info). It had been read as "another process's thread" at the
  end of W5; it was the right, not the process.
- The fake kernel's threads share their creator's tables, as the machine's
  do; they did not, and a thread made elsewhere could not be seen running
  there.
- `t_remote_thread`, six sabotage cases (`nt-remote-thread.txt`), all red;
  hello.exe starts a child that sleeps and ends it with 77 from a thread it
  makes there, and `nt-remote-thread-boot.txt` goes red when the thread joins
  the caller instead.

Still open: a thread made in a *suspended* child runs in the forked copy that
the child's exec replaces (step 1's note). Nothing in the oracle asks for it.

What the oracle says after step 2 (2026-10-31, `ntdll:thread kernel32:thread
kernel32:process`): `kernel32:thread` prints no failure at all - the
CreateRemoteThread and thread-information failures are gone - but still ends
without a summary: the test process dies of an access violation after the TLS
tests. `ntdll:thread`'s three failures are NtCreateUserProcess's create-info
and attribute list (W6's, not this step's); `kernel32:process` stops at Beep.

### Step 3: the rest of kernel32's tests, run once (2026-10-31)

Three boots of `scripts/dev/winetest-run.sh build-gcc-Release kernel32:<test>
...`, because two tests hang and each took the rest of its boot with it. Every
other test ends at once, at the first function nobody has written:

| Test | Wine on Linux | Giano OS | Where it ends |
|---|---|---|---|
| `kernel32:actctx` | 3,195 tests | 0 tests, 1 skipped | skips itself: activation contexts are absent |
| `kernel32:atom` | 1,049,715 tests | stops | `user32.dll.GetDesktopWindow` |
| `kernel32:change` | 333 tests | stops | `FindFirstChangeNotificationA` |
| `kernel32:codepage` | 394,761 tests | stops | `WideCharToMultiByte` |
| `kernel32:comm` | 10,922 tests | stops | `GetDefaultCommConfigA` |
| `kernel32:console` | 4 tests, 1 failure | stops | `advapi32.dll.RegOpenKeyExA` |
| `kernel32:debugger` | 1,272 tests | stops | `advapi32.dll.RegCreateKeyExA` |
| `kernel32:directory` | 104 tests | stops | `SetCurrentDirectoryA` |
| `kernel32:drive` | 130 tests | stops | `GetLogicalDrives` |
| `kernel32:environ` | 130 tests | **hangs**, nothing printed | - |
| `kernel32:fiber` | 32,951 tests | 0 tests, 1 skipped | skips itself: no fiber API |
| `kernel32:format_msg` | 1,551 tests | stops | `FormatMessageA` |
| `kernel32:generated` | 0 tests | **as Wine** | - |
| `kernel32:heap` | 272,701 tests | stops | `GetProcessHeaps` |
| `kernel32:loader` | 17,345 tests, 48 failures | stops | `GetShortPathNameA` |
| `kernel32:locale` | 2,306,199 tests | stops | `EnumTimeFormatsA` |
| `kernel32:mailslot` | 90 tests | stops | `GetMailslotInfo` |
| `kernel32:module` | 639 tests | **hangs**, nothing printed | - |
| `kernel32:path` | 202,604 tests | stops | `SetCurrentDirectoryA` |
| `kernel32:pipe` | 38,466 tests | stops | `CreateNamedPipeA` |
| `kernel32:power` | 5 tests | stops | `GetSystemPowerStatus` |
| `kernel32:profile` | 578 tests | stops | `GetPrivateProfileIntA` |
| `kernel32:resource` | 485 tests | stops | `BeginUpdateResourceA` |
| `kernel32:time` | 2,344 tests | stops | `SystemTimeToFileTime` |
| `kernel32:timer` | 4 tests, 1 skipped | stops | `FileTimeToSystemTime` |
| `kernel32:toolhelp` | 104 tests | 0 tests, 1 skipped | skips itself: no toolhelp snapshot |
| `kernel32:version` | 146 tests | stops | `GetVersionExA` |
| `kernel32:volume` | 398 tests | stops | `QueryDosDeviceA` |
| `kernel32:file` | 563,523 tests | stops | `LocalAlloc` (as at the end of W4) |
| `kernel32:sync` | 354,502 tests | stops | `SignalObjectAndWait` (the end of W5's four failures) |

With step 2's three (`thread` dies after its TLS tests, `process` at `Beep`,
`virtual` with its address space spent before `test_VirtualAllocEx`), that is
every kernel32 test. The work list for step 4, grouped by what each needs:

- **Small, self-contained kernel32 functions**, one test each:
  `SystemTimeToFileTime`/`FileTimeToSystemTime` (time, timer),
  `GetVersionExA` (version), `GetSystemPowerStatus` (power), `Beep`
  (process), `SetCurrentDirectoryA` (directory, path), `GetLogicalDrives`
  (drive), `QueryDosDeviceA` (volume), `LocalAlloc` (file),
  `GetProcessHeaps` (heap), `GetShortPathNameA` (loader),
  `FormatMessageA` (format_msg), `WideCharToMultiByte` (codepage),
  `EnumTimeFormatsA` (locale), `SignalObjectAndWait` (sync).
- **The two hangs**, `environ` and `module`: read before anything is
  written - a test that hangs with no output is the kind this project
  learns most from.
- **Needs another DLL or subsystem**, outside W7 unless a test makes it
  cheap: advapi32's registry (console, debugger - the REG step),
  user32 (atom), change notifications, serial ports (comm), mailslots and
  named pipes (mailslot, pipe), profiles, resource updating, activation
  contexts, fibers, toolhelp.
- **kernel32:thread's access violation** after its TLS tests, and
  **kernel32:virtual's** address space spent by `test_VirtualProtect`.

Open points from every step are kept as rows (WO-NNN) in
[../implementation_progress/windows_open_items.md](../implementation_progress/windows_open_items.md).

### Step 4: what the table named (2026-10-31)

Written to Windows' behaviour as the tests check it (open-items WO-030 to
WO-042, all closed):

- **kernel32**: SystemTimeToFileTime and FileTimeToSystemTime; GetVersion and
  GetVersionExA/W (Windows 10 build 19045, Wine 9's default);
  GetSystemPowerStatus; Beep, which succeeds with no speaker as Windows does;
  SetCurrentDirectoryA/W into the process parameters; GetLogicalDrives and
  QueryDosDeviceA/W (one drive, C:); the Local and Global allocators over the
  process heap, a moveable block being a fixed one; GetProcessHeaps;
  GetShortPathNameA/W (the long name: no 8.3 names); WideCharToMultiByte and
  MultiByteToWideChar (UTF-8 and Windows-1252); EnumTimeFormatsA/W;
  FormatMessageA/W from a string, with inserts and printf formats from an
  argument array or a va_list; SetEnvironmentVariableA/W;
  SignalObjectAndWait as a signal then a wait - not atomic, because the
  kernel has no NtSignalAndWaitForSingleObject (WO-012 stays open for that).
- **The kernel**: a thread made in another process may start at an address
  that process has not mapped - Windows makes it, and it faults there
  (`test_TerminateProcess` starts one at 0xdeadbeef); ProcessBasicInformation
  answers PROCESS_QUERY_LIMITED_INFORMATION. Host tests and a sabotage case
  each (`nt-remote-thread.txt`, `nt-process-query.txt`).
- GetEnvironmentVariableA told an empty value from a missing one by nothing
  and reported both as missing; it reads the wide form's error now.
- **stubcall.exe**, the gate's proof that a missing import is named and ends
  the program, imported Beep. Writing Beep made the program run to its end
  and the gate red, as it did once with GetTickCount; it imports
  SetFirmwareEnvironmentVariableA now, which this personality will not offer.

The kernel32 functions have no host test of their own: kernel32 runs only on
the machine, and the oracle is what measures it - `power` is as Wine now,
`directory` and `format_msg` run to their ends.

The two hangs of step 3 (WO-021, WO-022) did not come back: alone, and in
both of step 4's boots, `environ` and `module` ran and stopped at a missing
function. They happened only after other tests in the same boot, and what
stopped them is not identified - left open, not closed.

### What the oracle says at the end of W7 (2026-10-31)

| Test | Wine on Linux | Giano OS | Where it ends |
|---|---|---|---|
| `ntdll:thread` | 23 tests, 0 failures | **20 tests, 0 failures** | - |
| `kernel32:thread` | 907 tests, 0 failures | **954 tests, 0 failures** | closed (WO-020) |
| `kernel32:process` | 2,564 tests, 44 failures | stops | WaitForDebugEvent; a process's creator once it has ended |
| `kernel32:virtual` | rc 5, no summary on Wine either | 29,367 tests, 1 failure, to its end | WO-077 |
| `kernel32:power` | 5 tests, 0 failures | **as Wine** | - |
| `kernel32:generated` | 0 tests | **as Wine** | - |
| `kernel32:directory` | 104 tests, 0 failures | **107 tests, 27 failures, to its end** | WO-064 |
| `kernel32:format_msg` | 1,551 tests, 0 failures | **1,551 tests, 0 failures** | closed (WO-071) |
| `kernel32:time` | 2,344 tests | stops | DosDateTimeToFileTime (WO-060) |
| `kernel32:timer` | 4 tests | stops | SetSystemTime (WO-061) |
| `kernel32:version` | 146 tests | stops | VerSetConditionMask (WO-062) |
| `kernel32:path` | 202,604 tests | stops | GetLongPathNameA (WO-065) |
| `kernel32:drive` | 130 tests | stops | GetDriveTypeA (WO-066) |
| `kernel32:volume` | 398 tests | stops | DefineDosDeviceA (WO-067) |
| `kernel32:file` | 563,523 tests | 4 failures, no summary | a read-only file deleted (WO-068) |
| `kernel32:heap` | 272,701 tests | stops | HeapCreate (WO-069) |
| `kernel32:loader` | 17,345 tests, 48 failures | 8 failures, stops | CreateHardLinkA (WO-070) |
| `kernel32:codepage` | 394,761 tests | 10 failures, stops | IsValidCodePage (WO-072) |
| `kernel32:locale` | 2,306,199 tests | stops | GetLocaleInfoA (WO-073) |
| `kernel32:sync` | 354,502 tests | 3,207,110 tests, 17 failures, to its end | waits on marked handles and on the caller itself; BindIoCompletionCallback |
| `kernel32:environ` | 130 tests | no summary | WO-075 |
| `kernel32:module` | 639 tests | stops | AreFileApisANSI (WO-076) |
| `kernel32:toolhelp` | 104 tests, 0 failures | **90 tests, 0 failures** | closed (WO-059) |
| `kernel32:actctx` | - | skips itself | out of plan (WO-057) |
| `kernel32:atom`, `change`, `comm`, `console`, `debugger`, `mailslot`, `pipe`, `profile`, `resource` | - | stop at another DLL or subsystem | out of plan (WO-050 to WO-056) |

W7 is closed here, as its row asked - kernel32 and the console as far as the
tests ask - with what remains written down rather than done: every row above
that is not as Wine is an open item in
[../implementation_progress/windows_open_items.md](../implementation_progress/windows_open_items.md),
and the console's own test cannot start before the registry (WO-050).

## W8 (from 2026-11-01): advapi32, user32, gdi32

The three DLLs "What this plan does not do" left out, done as a product: what
a Windows program meets in them works and survives a reboot, what is not done
is refused with Windows' own answer, and the oracle is Wine's tests of each DLL
(`scripts/dev/winetest-build.sh build-gcc-Release advapi32 user32 gdi32`).

**Where the registry lives** (decided 2026-11-01, reversing W0): in the NT
personality, `kernel/abi/nt/registry/`, not in a service of its own. Windows'
own registry is a kernel component; a service would first need a channel from
the kernel to a process, which nothing has yet - the window system will, and
the registry can move then without its interface (the `Nt*Key` rows)
changing. What matters is that the registry is Windows' and not the core's:
it is reached only through `ksvc.h` like every other NT handler, stores its
hives as ordinary files, and goes with the personality.

1. **The personality is optional, and that is checked.** A kernel built
   without the NT personality compiles, links and boots. Today the
   architecture names NT pieces directly (the PE loader, `vibeos_abi_nt`,
   the exec path's PE test); they move behind a registration so that the core
   knows a personality only as one of a list. `check.sh` builds the kernel
   without NT every time, and the step boots it once.
2. **The registry's core**: keys, values of every Windows type, names without
   case, volatile and non-volatile keys, limits Windows has (name and value
   sizes, depth). Portable and host-tested, with an intensive test against a
   model in the nightly, as every module here has. Hives persist as files
   written whole and atomically (a new file, then a rename), with a header,
   a version and a checksum: a hive that does not check is not loaded, and the
   last good one is kept beside it.
3. **The `Nt*Key` services**: keys as objects of the object manager with
   Windows' access rights, the roots `\Registry\Machine` and
   `\Registry\User`, create, open, delete, set, query, enumerate, flush,
   rename, and change notification if the tests reach it. Measured by
   `ntdll:reg`.
4. **advapi32**: the Reg* API over those services, the predefined handles
   (HKEY_LOCAL_MACHINE, HKEY_CURRENT_USER, HKEY_CLASSES_ROOT, HKEY_USERS),
   the default content programs read (the version under
   `Software\Microsoft\Windows NT\CurrentVersion`, agreeing with
   GetVersionEx), and what else advapi32's tests and kernel32's
   (`console`, `debugger`) stop at. Measured by `advapi32:registry` and
   those two.
5. **user32**: what programs and tests reach without a window system - the
   desktop window, atoms, strings, message boxes refused politely - measured
   first, then written. Windows and messages wait for the UI and are named.
6. **gdi32**: the same rule.

Each step is closed as W7's were: host tests, sabotage cases, `check.sh all`,
six boots, the oracle, and the open-items register.

### Done: the personality is optional (step 1, 2026-11-01)

- **A table of personalities** (`kernel/arch/x86_64/personality.c`). Linux is
  the machine's own; any other registers at boot with its hooks - its syscall
  convention, what a fault becomes, whether a staged header is its image, and
  exec's two halves for it. The core asks the table by the ABI bound to a task
  or by the image, and names no personality.
- **NT's glue** (`nt_glue.c`) holds what the core used to name: NT's syscall
  registers, `vibeos_nt_fault`, the PE test and loader, and the two `ks_`
  services for image sections. The mapper's relocation of a moved image is a
  callback the format supplies, so `mm_bridge.c` names no format but ELF.
- **`VIBEOS_PERSONALITY_NT`** (on by default) decides whether the NT handlers,
  the PE parser and loader, the glue, the Windows DLLs and programs are
  built. The image's list of personalities is one generated file
  (`generated/personalities.c`), the only place that names which were chosen.
- **Checked every time**: `check.sh` builds the kernel without NT
  (`nont-rc`) and asks `nm` that the image holds no NT symbol
  (`nont-symbols`). Both were broken on purpose: a call to
  `vibeos_nt_abi_init` put back into `arch_hw.c` fails the link, and the
  same `nm` on the kernel with NT counts 107 symbols.
- **Booted once without NT**: the full gate green, with `nt_absent` in the
  verdict as the gate prints a skip it allows.

### Done: the registry's core (step 2, 2026-11-01)

`kernel/abi/nt/registry/reg.c`, contract in `include/vibeos/ntreg.h`.

- **Keys** are slots of a static table (8,192), held by index and tenancy, so
  a key deleted while a handle holds it answers STATUS_KEY_DELETED and its
  slot goes back only with the last reference. Children are kept in name
  order, as Windows enumerates them; values in the order they were set.
- **Names** compare without case through Windows' upcase as far as Latin-1,
  Latin Extended-A, Greek and Cyrillic; the ASCII fold the file layer uses
  would not do for a registry. Windows' limits: 255 units a key name, 16,383
  a value name, 512 levels; a value's data is capped at a megabyte.
- **Memory** is pages the environment supplies: names, values and data in
  cells of seven size classes, anything past 2 KiB as a chain of pages given
  back when freed. Every byte counts against a quota, and a value set over an
  existing one is refused before the old data is let go.
- **Hives**: a 32-byte header - magic, version, record count, payload length,
  FNV-1a 64 checksum, and a reserved field that must be zero - then the keys
  depth first with their values; volatile keys are not written. A load checks
  the whole image first, builds the new keys detached, and swaps them in only
  when everything is built: an image with any byte changed, cut short, or one
  that runs out of room half way leaves the tree exactly as it was.
- `test_reg` (host), and `vibeos_reg_torture`, a randomised run against a flat
  model of paths and seeded values with saves and loads in the middle, in
  `verify-host.sh` and the nightly (100 seeds, sanitized). It does not claim
  `kernel/abi` for the nightly coverage check: it is one part of it.
- Ten sabotage cases (`nt-registry.txt`), all red. Two went NOT RED first, and
  both were the tests: the "load out of room" test was passing because the
  image length had been reset by an earlier failed save, so its load was
  refused as corrupt, not for room - and, once that was fixed, the hive
  turned out to fit in the quota anyway. A five-thousand-byte value now makes
  it need room it cannot have. The header test changed a byte every seven and
  never touched the record count; it changes every header byte now.

Nothing calls the registry yet: step 3 starts it in the NT personality and
gives it its services.

### Done: the Nt*Key services (step 3, 2026-11-02)

`kernel/abi/nt/key.c`, over step 2's core.

- **Keys are handles of their own type**, "Key", with Windows' rights
  (KEY_QUERY_VALUE, _SET_VALUE, _CREATE_SUB_KEY, _ENUMERATE_SUB_KEYS, DELETE
  for NtDeleteKey): a description holding the core's key in `nt_key`, not an
  object of the object manager's table, which is sized for events and threads.
- **NtCreateKey, NtOpenKey(Ex), NtDeleteKey, NtRenameKey, NtFlushKey,
  NtSetValueKey, NtQueryValueKey, NtEnumerateValueKey, NtDeleteValueKey,
  NtEnumerateKey, NtQueryKey**, with every information class Wine's tests
  read and Windows' rule for a short buffer: the length always reported,
  BUFFER_TOO_SMALL below the fixed part, BUFFER_OVERFLOW with as much as fits
  above it. Paths are `\Registry\...` or relative to a root key's handle;
  anything else is OBJECT_PATH_SYNTAX_BAD or OBJECT_TYPE_MISMATCH, as Windows
  answers.
- **Hives on the volume**: `\Windows\System32\config\MACHINE.HIV` and
  `USER.HIV`, read at the registry's first call (the personality starts before
  the filesystem is mounted), written behind - at most once a second, and at
  NtFlushKey - as .NEW, then the hive moved to .BAK and .NEW into its place.
  A hive that does not check is replaced by .BAK; a volume that cannot rename
  gets the hive written in place with .NEW kept whole beside it, which the load
  reads last. A fresh machine gets the default content: the version under
  CurrentVersion agreeing with GetVersionEx, Classes, the Wow6432Node keys
  Windows x64 has, `.DEFAULT` for the user.
- **ntdll's registry helpers** (`user/win/ntdll/rtl/registry.c`, in the DLL
  only): RtlOpenCurrentUser, RtlFormatCurrentUserKeyPath, RtlCheckRegistryKey,
  RtlQueryRegistryValues, RtlWriteRegistryValue, RtlDeleteRegistryValue,
  RtlCreateRegistryKey, RtlpNtQueryValueKey; and in the portable runtime
  RtlCreateUnicodeStringFromAsciiz, RtlAppendUnicodeToString,
  RtlUnicodeStringToAnsiString, RtlFreeAnsiString, RtlZeroMemory.
- `t_reg_keys` on the fake kernel, whose root volume cannot rename; eight
  sabotage cases (`nt-key.txt`), all red - two went NOT RED first, both the
  test's arrangement: a prefix like `\Reg\` was not tried, and the hive was
  already on the volume before the flush the test meant to prove. hello.exe
  makes, writes, reads back, names, flushes and deletes a key on every boot;
  `nt-key-boot.txt` goes red when a value set is not kept.

**A quiet boot that was the test's own loop.** With the Wow6432Node keys
added, ntdll:reg went quiet: one core inside the frame layer's page-table
audit, the timers still. Two causes were written and disproved before the
evidence was read the right way - the registry's page frees (a counter showed
none reached the frame layer) and a hive written on every key closed. What
named it was the kernel printing each registry call it served: 70,519, the
last tens of thousands all NtEnumerateKey. test_redirection counts a key's
subkeys with NtQueryKey and enumerates that many; the key it asked about,
`Software\Wow6432Node\Classes`, did not exist, the query failed, and the count
came from a buffer an earlier call had left. Windows x64 has that key; the
default content has it now. The two disproved changes are kept - a page cache
and the same second's limit at a key's close are sound on their own - with
comments that say they were not the cause.

What the oracle says after step 3 (2026-11-02): `ntdll:reg` runs to
`advapi32.dll.OpenProcessToken` (Wine: 3,762 tests, 0 failures). The failures
it prints before that are WoW64's redirection - a 64-bit program asking for
the 32-bit view, which is not planned - and the notification and object-name
services below.

### Done: advapi32 (step 4, 2026-11-02)

`user/win/advapi32/advapi32.c`, built like kernel32 with an import library of
its own name (`libvibeos_advapi32.a`, so that `-l` never finds mingw's).

- **The registry's Win32 face**: RegOpenKey(Ex), RegCreateKey(Ex) - which makes
  every missing key of the path, as Windows does - RegCloseKey, RegDeleteKey(Ex),
  RegDeleteTree, RegSetValue(Ex), RegQueryValue(Ex), RegGetValue, RegDeleteValue,
  RegDeleteKeyValue, RegSetKeyValue, RegEnumKey(Ex), RegEnumValue,
  RegQueryInfoKey, RegFlushKey, RegRenameKey, RegCopyTree, RegOpenCurrentUser,
  RegConnectRegistry for the local machine, RegLoadMUIString for plain
  strings; A and W forms, the A ones converting names and string data.
- **Predefined keys** are opened on first use and kept for the process;
  HKEY_CLASSES_ROOT is `Machine\Software\Classes`, HKEY_CURRENT_USER
  `User\.DEFAULT` (WO-086).
- **Windows' small rules the oracle checks**: a string set without its
  terminator is stored with one; a failed open leaves the handle NULL; a value
  name that does not fit leaves the caller's length alone and still reports
  the type and the data's size.
- **Security, as data and no further**: AllocateAndInitializeSid, FreeSid,
  InitializeSecurityDescriptor, SetSecurityDescriptorDacl and
  LookupPrivilegeValueA are written whole; OpenProcessToken and
  AdjustTokenPrivileges fail cleanly with ERROR_CALL_NOT_IMPLEMENTED and
  ERROR_INVALID_HANDLE, because there are no tokens yet (the security plan).
  Change notification, saving and loading hives, and key security are
  refused by name.
- msvcrt's `strspn`, which the oracle reached on the way, with its host check
  against the host's libc.
- hello.exe makes a two-level path under HKEY_CURRENT_USER, writes and reads a
  string through the A forms and deletes the tree on every boot;
  `advapi32-boot.txt`'s two cases go red when the middle key is not made and
  when the string is not converted.

What the oracle says after step 4 (2026-11-02): `ntdll:reg` **runs to its
end**, 839 tests and 246 failures against Wine's 3,762 and none - the tests
that needed a token now get its refusal and go on, and most failures are
WoW64's redirection and the services below. `advapi32:registry` stops at
`SetEntriesInAclA` (ACLs, the security plan) with 30 failures printed, mostly
REG_EXPAND_SZ expansion; `kernel32:console` at `FreeConsole`,
`kernel32:debugger` at `GetSystemWow64DirectoryW` - both past the registry,
which is what stopped them in W7.

### Done: user32 and gdi32 without a window system (steps 5 and 6, 2026-11-03)

`user/win/user32/user32.c` and `user/win/gdi32/gdi32.c`, built like advapi32
with import libraries of their own names (`libvibeos_user32.a`,
`libvibeos_gdi32.a`). user32 imports gdi32 for the screen's DC. hid, imm32 and
setupapi stay placeholders.

- **user32**: wsprintf and wvsprintf in both widths - flags, width,
  precision, `h`, `l`, `w`, `I`, `I32`, `I64`, `%c`/`%C`, `%s`/`%S`, `%p`, at
  most 1,024 characters as Windows writes; the character case functions
  (CharUpper/Lower and their Buff forms, IsCharAlpha/Upper/Lower) for
  Windows-1252, with a pointer below 64 KiB taken as a character; the handles
  there is one of - GetDesktopWindow, GetProcessWindowStation,
  GetThreadDesktop - and GetDC/GetWindowDC/ReleaseDC on gdi32's display DC;
  GetSystemMetrics for a 1024x768 screen.
- **What needs a window system fails, by name**: RegisterClass(Ex),
  CreateWindowEx, LoadCursor, LoadIcon, LoadString and
  RegisterClipboardFormat answer failure with ERROR_CALL_NOT_IMPLEMENTED
  instead of binding to a stub that ends the process, so a program can tell
  "no windows here" from a crash.
- **gdi32**: one handle table in Windows' shape (the index in the low 16
  bits, the type in bits 16-22, 0x00800000 for a stock object, a generation
  in bits 24-30, so a handle survives being passed through an int); the stock
  objects; solid, hatched and indirect brushes, pens, bitmaps that hold their
  bits (Get/SetBitmapBits), display and memory DCs; SelectObject with
  Windows' rules (a bitmap only into a memory DC and one DC at a time),
  GetCurrentObject, GetObject, GetObjectType, DeleteObject (a stock object is
  accepted and kept; a bitmap selected into a DC is refused), the DC's
  colours, background mode, character extra and brush origin, and
  GetDeviceCaps. Nothing is drawn: PatBlt, MoveToEx, LineTo and GetPixel fail
  with ERROR_CALL_NOT_IMPLEMENTED.
- **Windows' small rules the oracle checks**: a null handle fails without
  setting an error, except for GetObjectType, which sets
  ERROR_INVALID_HANDLE; GetObject into a buffer too small gets nothing; a
  hatch style past the six public ones makes a solid brush.
- **kernel32**, for the tests on the way: GetSystemDefaultLangID and its
  siblings (English (United States), the locale Windows-1252 belongs to),
  GetACP, GetOEMCP, IsWow64Process, GetCPInfo, GetCPInfoExW and
  IsDBCSLeadByte.
- hello.exe checks wsprintf, a refused CreateWindowEx, a pen selected into
  the screen's DC and described back by GetObject, and its deletion on every
  boot; `user32-boot.txt` and `gdi32-boot.txt` hold two cases each.

Found on the way: NtWriteVirtualMemory refuses a process's own main stack,
because it reaches only the regions in the personality's own list (WO-099).
gdi32 first copied GetObject's answer through it, to have the kernel judge the
pointer, and hello.exe's buffer on the stack was refused; it copies directly
now and refuses only a pointer below 64 KiB (WO-100).

Every DLL but ntdll is relocated: the kernel places DLLs between
`VIBEOS_HW_PE_DLL_BASE` and `VIBEOS_HW_NT_BLOCK`, 32 MiB from 0x8002000000, so
the image bases from 0x8004000000 up are never honoured. Relocation works; an
address from a fault has to be put back against the place the DLL was loaded,
not its image base.

What the oracle says after steps 5 and 6 (2026-11-03): `user32:wsprintf` is
**as Wine**, 58 tests and no failures. The others now run past the handles and
objects and stop at what is a window system or a real GDI: `user32:resource` at
CreateAcceleratorTableA, `user32:winstation` at OpenInputDesktop,
`user32:sysparams` at SystemParametersInfoA, `user32:monitor` at
EnumDisplayDevicesA, `user32:static` at ShowWindow, `user32:class` at
RegisterClassExA's refusal; `gdi32:gdiobj` at CreateRectRgn, `gdi32:dc` at
SetMapMode, `gdi32:brush` at CreatePatternBrush, `gdi32:pen` at ExtCreatePen,
`gdi32:bitmap` at CreateDIBitmap, `gdi32:font` at CreateFontIndirectA,
`gdi32:mapping` at SetGraphicsMode, `gdi32:palette` at CreatePalette,
`gdi32:path` at CreateDIBSection, `gdi32:clipping` at CreateRectRgn,
`gdi32:icm` at GetICMProfileA. Those are WO-101 to WO-105; W8 is closed.

## W9 (from 2027-01-01): the window system

A Windows program's windows, in the desktop there is. Each program is a client of the
compositor by itself, as a Linux one is: user32 keeps the windows, the queues and the
messages inside the process, gdi32 draws into memory, and what reaches the compositor is
the client area of each top-level window. The title bar is the compositor's. So nothing of
this is in the kernel, and there is no window server.

What that costs: no message crosses from one process to another, and FindWindow sees only
its own program's (WO-128). The clipboard and drag and drop go through the compositor,
later. Without a compositor - the text console, the tests - windows still exist and get
their messages, and are shown to nobody.

1. **Windows and messages**: classes, the tree of windows, a queue for each thread, sending
   across threads, timers, what has to be painted, DefWindowProc. Done, below.
2. **A GDI that draws**: bitmaps and DIB sections, regions and clipping, mapping modes, lines,
   fills, BitBlt, text with one built-in font. Done, below; what is left of WO-104 and WO-105
   is in their rows.
3. **On the screen**: the connection to the compositor; a surface for each top-level window,
   which GetDC then draws into, with user32's FillRect and DrawText; keyboard and mouse back as
   messages. Done, below; what is left is WO-130.
4. **Controls**: buttons, labels, edit fields, lists, scroll bars, menus, dialogs, and
   MessageBox, which is the first thing most programs ask (WO-101).
5. **The rest of the system's face**: SystemParametersInfo, monitors, cursors and icons out of
   the program's image, TrueType fonts (WO-103, WO-105).

Each is closed as W8's were, and measured by Wine's tests of user32 and gdi32.

### Done: windows and messages (step 1, 2027-01-01)

`user/win/user32/window.c`, with the structures in `include/vibeos_window.h`. It names nothing
of the machine: what it stands on - memory, one lock, the thread's number, a clock, an event to
wait on - is a dozen `uh_` calls, answered by ntdll in the DLL and by threads and a clock of
the host's in `tests/win/window_tests.c`, which therefore runs the file the DLL is built from.

- **Classes** by name or atom, in both widths, global or a module's; refused twice, and while a
  window is of them. Names of classes, registered messages and clipboard formats share one table.
- **Windows**: creation and its messages in Windows' order, children, owners, popups,
  message-only windows; a handle has the slot's generation in it, so one that is gone is nobody
  else's. Destroying tells the parent before its children and takes the children away first.
- **Messages**: posted, sent, sent from another thread and answered while waiting, with a limit of
  time, without waiting, ReplyMessage; GetMessage takes what was sent, what was posted, the end,
  painting and timers in that order, filtered by window and number.
- **Text** converted for a window of the other width, Windows-1252.
- **Place**: z-order with topmost windows, minimised, maximised and back, client areas with
  Windows 10's frame, so AdjustWindowRectEx gives a program the size it wants.
- No program's code runs under the lock, which the host test's lock would not forgive: it is not
  recursive.

What is not as Windows: one rectangle stands for the region to paint; a procedure taken from a
window of the other width is called as it is (WO-129); hooks, menus and dialogs are not there.
hello.exe makes a window, hears a timer, answers fifty messages from another thread and is
closed by it, on every boot. Cases: `user32-window.txt`, seventeen, by `verify-window.sh`.

### Done: a GDI that draws (step 2, 2027-01-01)

gdi32 in five files, of which only `machine.c` knows it is on Windows; the host tests are built
from the other four.

- `raster.c` has the regions and the pixels: regions as bands of rectangles in one form, so equal
  ones are equal arrays; polygons, ellipses and wide lines as regions; filling, copying and
  stretching through the 256 raster operations, in 1, 4, 8, 16, 24 and 32 bits.
  `raster_tests.c` draws by chance from a seed and compares every pixel with a model that shares
  nothing with it. It found a null brush treated as a hatch on its first run; and a sabotage that
  went unseen found that the test's own random choices were tied to each other.
- `dc.c` has the device context: SaveDC and RestoreDC, the eight mapping modes, regions as objects,
  clipping.
- `draw.c` has what is drawn: lines, rectangles, ellipses, polygons, regions, BitBlt and StretchBlt,
  DIB sections and every way in and out of a device-independent bitmap, pattern brushes, text.
- Text is Spleen, the console's font, at 8 by 16 and its whole multiples, whatever face a program
  asks for; GetTextFace says so.

What is not as Windows: the whole screen's DC takes everything and reads back black; a pen's dashes are not drawn round a curve; HALFTONE stretches as the other
modes do. hello.exe draws a rectangle and a line of text into a DIB section on every boot and looks
for them in the memory. Cases: `gdi32-raster.txt`, `gdi32-api.txt` and `gdi32-dc.txt`, forty.

### Done: on the screen (step 3, 2027-01-01)

A Windows program's window is a window of the desktop: it is moved, sized, minimised and closed
by its frame like any other, is drawn into with GDI and hears the keyboard and the mouse.

- **The way there** is a device of ours, `\??\GianoDisplay\<path of a local socket>`
  (`kernel/abi/nt/display.c`), since Windows has no call for a local socket that carries memory.
  Opening it connects, as the caller, with the permissions a Linux program would need; NtReadFile
  reads; NtFsControlFile with `VIBEOS_FSCTL_DISPLAY_SEND` sends, with a section of memory beside
  the bytes, which the compositor gets as a descriptor. With `.._DISPLAY_ASK` the descriptor is the
  writing end of a new pipe and the program keeps the other; `.._DISPLAY_HEAR` reads the bytes and
  the handles that came with them. It knows nothing of Wayland.
- **`screen.c`** speaks the protocol, and nothing else does: a surface for each top-level window
  that is shown, as large as its client area; the frame asked of the compositor. A program draws
  into a picture of its own memory, which is copied to one of two shared buffers when one is free
  and the last frame was shown, so drawing without pause costs one copy a frame, of what changed.
  A size the user gives is answered once the program has been told of it.
- **`window.c`** decides where a window is in that picture and what of it can be seen: siblings on
  top, parents around. What a child uncovers is painted again. Focus is activation; the mouse is
  hit-tested, captured, and its moves run together; keys have Windows' numbers and repeat as the
  compositor says.
- **gdi32** has one more kind of device context, with a window's pixels and its visible region.
  `paint.c` has FillRect, FrameRect, InvertRect, DrawText, the system's colours and the class
  brush.
- A thread of user32's own reads the socket. Without a compositor nothing of this runs: the
  connection is tried at the first top-level window, and only if `WAYLAND_DISPLAY` is set. That
  and `XDG_RUNTIME_DIR` are all a program started by a Linux one gets of its environment.

`tests/win/screen_tests.c` puts a compositor of its own at the other end, which refuses what a
real one would and keeps only the damaged part of each picture. Thirty-four cases in
`user32-screen.txt`, `user32-input.txt`, `gdi32-window.txt`; the device's seven are in
`nt-display.txt`. In the guest `compositor-test.py windows` starts `user/win/desk/desk.c` under
labwc, reads a line of its text back from the screen, types, clicks a child and closes it.

What is not as Windows (WO-130): the keyboard is en-US whatever the compositor's layout is; a
program is not told of the non-client area or asked for a cursor; a child's border is not drawn;
a window cannot place itself on the screen, which Wayland gives no client.

### Dialogs, buttons and labels (step 4, first part, 2027-01-01)

- **`controls.c`** has the classes Button (push, default, check, three states, radio, group box,
  owner drawn) and Static (text, rectangles, frames, owner drawn), and **`dialog.c`** the dialog
  itself: both kinds of template, from a resource or from memory; Tab, arrows within a group,
  Enter, Escape and Alt with a letter; the default button, which moves with the focus; modal
  dialogs, whose owner is off meanwhile; the calls that read and set a control's text, number and
  check mark; MessageBox.
- **Whom a mouse message is for** is settled when the program takes it, not when it arrives. A
  button captures the mouse in answer to the press; the release, already in the queue by then,
  went to whatever was under the pointer, and the button stayed down.
- A label and a group box let the mouse through. Windows asks them with WM_NCHITTEST; the thread
  that hears the mouse cannot ask, so they say so once, when they are made.
- A child goes under those made before it, a top-level window on top. Classes may be named by a
  number, as a dialog's `#32770` is.
- **MessageBox without a screen** writes its text to standard error and returns 0. Nobody could
  answer it, and a service would wait for ever.

`tests/win/dialog_tests.c` runs the DLL's own files and its own gdi32 on the host: keys and the
mouse go in where the compositor's do, and what is drawn is read pixel by pixel. Thirty-four cases
in `user32-controls.txt`, `user32-dialog.txt` and `user32-mouse.txt`. In the guest desk.exe asks
before it closes, `compositor-test.py windows` reads the question off the screen and answers it.

### Borders, scroll bars and the edit control (step 4, second part, 2027-01-01)

- **`scroll.c`** draws what is round a window's client area: a child's line or sunken edge, its
  scroll bars and the corner between them. Above it sits the compositor's frame, which only a
  top-level window has; so what a window of the program's own draws is called its *skin*, and the
  picture is exactly that. The mouse there is WM_NC*, and a press on a bar is followed until it
  is let go, as Windows does. The class ScrollBar and ScrollWindow are in the same file.
- **`edit.c`** is the class Edit, of one line or of many: selection with the keys and the mouse,
  words, undo of one step, the limit, passwords, digits only, read only, wrapping, tab stops,
  its bars. The text is one buffer and the lines are where each begins; a change lays out again
  the paragraph it is in, and the others move along.
- **`caret.c`** is the caret: one, drawn by inverting, out of the way while its window is painted.
- **EM_GETLINE's buffer says its own size** in its first word and gets no zero after the text, so
  it needed its own conversion between the calls for bytes and those for wide characters.

What is not as Windows: cut and copy reach this program only (WO-131); undo takes back one step and
then gives it again; a caret's bitmap is ignored; letters that join or run from right to left are
measured one by one.

The tests write, cut and undo at random four hundred times over twelve seeds and compare every
line's beginning with that of a control given the same text whole. The cases are
`user32-scroll.txt`, `user32-edit.txt`, `user32-caret.txt` and more of `user32-mouse.txt`. In the
guest, desk.exe has a text box: `compositor-test.py windows` writes in it and takes a letter back.

### Lists, combo boxes and what pops up (step 4, third part, 2027-01-01)

- **`list.c`** is the class ListBox: one row chosen or many, with the keys, the mouse, Shift and
  Ctrl; sorted; in columns; drawn by its owner, with rows of one height or each its own; tab
  stops; a list that keeps nothing but its length.
- **`combo.c`** is the class ComboBox, in its three forms. Its field is `edit.c`'s and its list is
  `list.c`'s. The focus stays in the field while the list is open: the list has the mouse, and is
  sent the keys.
- **What pops up is the compositor's `xdg_popup`**, placed below its parent or on its right; where
  there is no room the compositor turns it round, and tells the program where it is. It may be
  asked for only when its parent's picture is on the screen - before that, the protocol lets the
  compositor end the connection - so a list opened too early waits. It goes before its parent does.
  It takes no grab: the keyboard stays with the window, and losing the focus closes it.
- **A mouse message never said that Shift or Ctrl was down.** Nothing asked until a list wanted a
  range.

What is not as Windows: no lists of files (LB_DIR, CB_DIR); a press outside the program's own
windows closes a list because the focus goes, and not by itself.

The list is compared with a model at random, and the combo box by what it tells its parent, in
order. The dialog that is refused memory at each place had said it had two controls where four were
written, so the edit control and the list had never been refused any; it has five now, and says so
if the last is not there. The cases are `user32-list.txt`, `user32-combo.txt`, `user32-popup.txt`
and more of `user32-mouse.txt`, `user32-input.txt` and `user32-edit.txt`. In the guest, desk.exe
has a combo box: `compositor-test.py windows` opens it, reads its rows off the screen and chooses
one with the mouse.

Icons are signs drawn by MessageBox, since there are no icons yet; a dialog's frame has the
buttons the compositor gives every window.

### Menus and tables of keys (step 4, last part, 2027-01-01)

- **`menu.c`** keeps menus: handles, rows, both kinds of resource, and the accelerators. Any
  thread may change a menu while another shows it, so nothing outside the file holds a pointer to
  a row: it asks for a copy.
- **`menuloop.c`** is how they look and are used: the bar, the windows that pop up (class
  `#32768`, the compositor's `xdg_popup` as a list is) and the loop that has the mouse and the
  keys until something is chosen. The focus stays where it was, and losing it ends the menu.
- **The bar is inside the picture.** The title is the compositor's and the bar is ours: it takes
  its room in WM_NCCALCSIZE, over more rows where the words do not fit.
- **Alt is for the menu only alone.** DefWindowProc keeps whether anything came between its press
  and its release; F10 does the same, and Shift+F10 asks for the menu of the right button.
- **Destroying a menu destroys what is under it, and not under the lock.** The machine's lock may
  be taken twice by one thread and the tests' may not, on purpose: the first run stopped there.

What is not as Windows: the title bar's menu is the compositor's, so what a program puts in
GetSystemMenu is kept and not shown (WO-132); a menu higher than the screen does not scroll;
AppendMenu's old bitmaps for a check mark are kept and not drawn; the rectangle TrackPopupMenuEx
is asked not to cover is ignored.

The tests use one with the mouse alone and with the keys alone, and read the order of what the
window is told. The cases are `user32-menu.txt`, `user32-menuloop.txt` and
`user32-menuwindow.txt`. In the guest, `compositor-test.py windows` goes down the bar into a menu
in a menu and reads it off the screen, presses Ctrl+O, and chooses from a menu at the pointer.

### The clipboard (step 4, the end, 2027-01-02)

- **`clip.c`** is the whole of it as Windows has it: open for one window at a time, its owner,
  text in the four forms that are made from one another, what is put off until somebody asks
  (WM_RENDERFORMAT), the chain of viewers and the listeners. Edit's cut, copy and paste go through
  it, and Edit has its menu on the other button.
- **Between programs it is the compositor's**, `wl_data_device`, so it is also shared with the
  Linux programs of the desktop. Only text goes there, as UTF-8 with the lines ending as each side
  has them. What another program offers is fetched when it is offered a paste, in a thread of its
  own, and a silent one is given up after three seconds.
- **A pipe is the device's work**: the protocol sends the end of one, and reads from one it is
  sent, and a Windows program has handles, not descriptors. Hence the two controls above.
- **A Windows program hears no SIGPIPE.** Writing to who has gone is an error there and nothing
  else; the kernel asks the caller's personality before it raises it.

It found three defects older than itself. A plain read of a local socket dropped the files that had
come along without closing them, so every Windows program kept its keyboard's keymap open (M-429);
a typed letter was queued behind the keys pressed after it (M-430); and the focus was taken from a
window before WM_ACTIVATE said that the user goes elsewhere, so a program that keeps there what had
it, to give it back, kept nothing (M-431). Three names every old program imports were missing from
kernel32, lstrcpyA, lstrcatA and lstrcpynA, and a program ends where one is missing.

What is not as Windows: pictures and a program's own formats stay in the program; what was copied
goes with the program that copied it, as on any Wayland desktop with nobody to keep it.

The cases are `user32-clip.txt`, `user32-clipdesk.txt`, `nt-sigpipe.txt`, `unixsock-read.txt` and
more of `user32-screen.txt`, `user32-edit.txt`, `user32-input.txt` and `nt-display.txt`. In the
guest, `compositor-test.py windows` copies in one program, pastes in another, and brings it back.

### Icons, cursors and the machine (step 5, its first part, 2027-01-02)

- **`icon.c`** keeps every picture as 32-bit colours with how much each covers, whatever it came
  as: out of a program's resources or a file, from two bitmaps, from bits. Every size in it is
  compared with how many bytes there are, as a file may come from anybody. Windows' own icons are
  drawn here, by number.
- **The standard cursors are the compositor's shapes**, so they are the ones of the user's theme. A
  program's own is a picture on a surface of its own; a hidden one is no surface. A compositor
  without shapes is given an arrow. It is all said again each time the pointer comes in.
- **WM_SETCURSOR goes to the window the pointer is over**, when the message is taken and only for
  the machine's own; DefWindowProc asks the parents first and then sets the class' cursor.
- **`system.c`** is SystemParametersInfo, the one monitor and its one mode, 96 dots an inch, and the
  properties of a window. What is set is set for the program that set it.

The test's icon and bitmap were written by Windows. Its icon has zeros where the mask belongs; asked
to draw it, Windows draws it black there, and so does this.

What is not as Windows: a pixel that turns over what is below it, in an old cursor, is black; an
icon kept as a PNG is passed over for the next size, and there is none where all are; cursors do not
move (ANI); a program cannot move the pointer or hold it in a place, which the compositor lets
nobody do (SetCursorPos and ClipCursor succeed and change nothing); WM_MOUSEACTIVATE is not sent,
as it is the compositor that activates a window and it does not ask.

The cases are `user32-icon.txt`, `user32-pointer.txt`, `user32-cursor.txt` and `user32-system.txt`.
In the guest, desk.exe draws two icons, gives its button a cross of its own, and reads the machine
through the structures of Windows' own header.

### TrueType fonts (step 5, its second part, 2027-01-02)

- **`ttf.c`** reads the file and draws the characters, with no library. A font may come from
  anybody, so a number in it is read as 0 past the end and every loop has a bound of its own. Each
  pixel is as dark as the part of it that is covered; there is no hinting.
- **`fonts.c`** decides which font is meant. Files are looked for in `C:\Windows\Fonts` and
  `/usr/share/fonts` when a program first asks for one, and mapped, so their pages are every
  program's. Arial, Times New Roman, Courier New and the other names programs take for granted are
  given one of the same kind that is here, those with the same widths first. Where there is none,
  and for the stock fonts, it is the system's own font of pixels as before.
- **A character the font has not is taken from another that has it**, and a bold or an italic that a
  family has not is made.
- **`fontinfo.c`** is what programs ask: measures, lists, glyph numbers, single pictures, the
  file's tables, and fonts they add from a file or from memory.

The reader is judged by FreeType, not by us: `scripts/dev/ttf-oracle.py` has both draw the same
characters of real fonts. Glyphs and widths must be equal. A pixel may differ by 32 of 255, as
FreeType first puts every point on a 64th of a pixel.

What is not as Windows: no hinting and no ClearType, so small letters are softer; no kerning pairs
are reported; OpenType fonts with PostScript outlines (`.otf`) are refused; of a collection (`.ttc`)
only the first font is taken; text is not turned (`lfEscapement`); GetGlyphOutline gives no lines
and curves; the stock fonts stay the system's own.

The cases are `gdi32-ttf.txt`, `gdi32-fonts.txt` and `gdi32-fontinfo.txt`. In the guest, desk.exe
writes in "Arial" and checks that it is a TrueType font whose letters have widths of their own.

### Hooks and the small calls (step 5, its last part, 2027-01-02)

- **`hook.c`**: SetWindowsHookEx and CallNextHookEx, for the program's own threads. A hook is asked
  before a window is made, ended, sized, put in front or given the keyboard, and may say no; it sees
  messages sent, messages taken, keys and the mouse, and may stop the last two. The newest is asked
  first, without the lock, and one may take itself off while it runs.
- **Waiting** (the end of `window.c`): MsgWaitForMultipleObjects waits for a handle or a message,
  whichever is first. GetQueueStatus says what is there, TrackMouseEvent when the pointer rests or
  leaves, SendInput types and clicks within the program.
- **`misc.c`**: the edges and boxes controls are drawn with, text with tabs, regions to draw again,
  windows moved together, the names of keys, the DOS character set.
- Calls whose subject does not exist here answer as Windows does when there is nothing to do:
  a hot key cannot be registered, a window has no region.

A caret blinked on after its window was destroyed, and woke the program twice a second; the test of
the wait found it.

What is not as Windows: hooks and made input reach no other program, and the kinds that exist for
that (WH_KEYBOARD_LL and the rest) are refused; a wait for *all* handles and a message is refused;
DrawState, GrayString, DrawCaption, LockWindowUpdate, SendMessageCallback, AttachThreadInput,
UpdateLayeredWindow, PrintWindow, and the cascading and tiling of windows are missing.

The cases are `user32-hook.txt`, `user32-misc.txt` and `user32-asked.txt`. In the guest, desk.exe
makes a window through a hook and waits for an event, for nothing and for a timer.
