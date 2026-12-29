# Working on Giano OS

Notes for whoever picks this up next, including me. Facts that were expensive
to learn and are not visible from the code.

The system was called VibeOS until 2026-12-29. What a user sees says Giano OS:
messages, `/etc/giano`, `/usr/lib/giano`, the `giano-*` volume labels,
`GIANOKR.ELF` and `GIANO.SIG`, the images. The `vibeos_` identifiers, the
`include/vibeos/` headers and the build targets keep the old name on purpose.

## Build and verify

Everything goes through `scripts/dev/` (see its README). The short version:

```bash
bash scripts/dev/check.sh all build-gcc-Release   # build, host tests, boot
bash scripts/dev/repeat-boot.sh build-gcc-Release 6
bash scripts/dev/trace-linux-binary.sh /usr/bin/busybox ls -1
python3 scripts/dev/catch-hang.py build-gcc-Release 5
python3 scripts/dev/screenshot.py build-gcc-Release screen.ppm 60
```

Builds live in `build-<compiler>-<config>`. On Windows, run them through WSL:
`wsl -d Ubuntu -e /bin/bash -c "cd /mnt/c/.../VibeOS; ..."`. The default WSL
distro here is docker-desktop, so `-d Ubuntu` is not optional.

## Commit messages

Every commit uses the Angular convention:

```
<type>(<scope>): <subject>

<body>

<footer>
```

- **type** is one of `feat`, `fix`, `docs`, `style`, `refactor`, `perf`,
  `test`, `build`, `ci`, `chore`, `revert`.
- **scope** names the area touched, in the project's own vocabulary: `mm`,
  `sched`, `fs`, `net`, `abi`, `arch`, `boot`, `gate`, `dev`, `docs`, ... A
  change across several may leave it out.
- **subject** is imperative, lower case, no final period, at most 72
  characters with the prefix: `fix(mm): hold the address-space lock across
  mprotect`, not `mm: mprotect held the lock for half the call`.
- **body** says why, the way the code's comments do; finding ids (`M-071`) go
  here or in the subject.
- **footer** carries `BREAKING CHANGE: ...`, references, and the co-author
  line.

A commit that does two things is two commits; if it cannot be split, pick the
type of the part a reviewer most needs to know about.

## Rules that were learned the hard way

**Verify under the same configuration CI uses.** Roughly twenty clean local
runs once validated a KVM-accelerated setup while CI ran pure TCG. Forcing
`-accel tcg` reproduced the failure in two runs out of three. Every dev script
here forces TCG for that reason.

`boots.sh` runs three at a time and CI runs one, and that is a configuration
too. A counter that moved five to twelve times on every local boot - M-146's
guard, a tick landing while a mount's lock is held - was zero on every CI boot,
because the contention came from the neighbours. Asserting it turned three CI
runs red. Before requiring a counter to move, ask whether it needs load.

**One clean boot proves nothing.** A lost TLS base, two CPUs on one task, and a
console deadlock each reproduced about one boot in three. Use `repeat-boot.sh`.

**Break the test before believing it.** Several "fixes" here were verified by
sabotaging the thing they fixed and confirming the gate went red.

**A green build is not a build.** Twice, a failing compile left a stale image
and the boot "passed" on the previous binary. `check.sh` prints the return code
first for this reason.

**A failed boot is evidence, not a score.** The instinct is to re-run and
compare counts; that is the slowest possible way to learn anything here, and it
has been done repeatedly. Every failed boot already leaves a trap dump with
`err`, `rip` and `cr2`, a crash record naming the program, the task
counters, `wedge_report` output in the summary, and the serial log kept by
`repeat-boot.sh`. Read those first. One failing log has repeatedly said more
than twenty-four boots of pass/fail.

A worked example: a phase measured 17/24 against a parent's 21/24 and was
treated as a possible regression. One line of the failure log - `err=0x14`,
`cr2 == rip`, a user instruction fetch on a missing page - identified it as the
*pre-existing* defect already written up in
`docs/implementation_progress/boot_repeatability.md`. The count said "maybe a
regression"; the log said "the known bug, again".

**Never delete the evidence before reading it.** `rm -f repeat-fail-*` at the
start of a run is convenient and has twice destroyed the logs of a failure that
then had to be reproduced. Read them, or move them aside; do not clear them
because the next run is about to start.

**Never rebuild while a boot run is in flight.** `repeat-boot.sh` does not hold
the binary it is testing, so a rebuild half-way through means the run measured
two different kernels and its number means nothing. This has invalidated three
separate runs, each about half an hour.

The gate is part of what is being run. Adding an assertion to
`qemu-cli-smoke-linux.py` mid-run failed the last two boots of an eight-boot run
with `threads_c5_files_did_not_report` - the new check, against a binary built
before the program that prints it. Edit the gate between runs, not during one.

**A counter that a sabotage corrupts can absorb its own symptom.** Removing the
increment that counts a thread into its process's descriptor table was expected
to close the table under a later test. It went NOT RED: the very first thread
exit took the count to zero, every exit after it wrapped it, and from then on
nothing closed anything. When a count can be driven past zero, refuse and count
the attempt - a must-be-zero on the mechanism fires every time; the symptom
fires once, wherever it happens to land.

**Check a criterion against the baseline before using it to judge a change.**
The memory manager's P2 was declared unfinished for a day and a half against
"48 boots with no failure", a number no revision of this project has ever met -
the machine has a pre-existing intermittent failure of roughly one boot in
eight, so the criterion measured the background rather than the phase. One
24-boot run of the parent commit settles it, and `scripts/dev/bisect-boot.sh`
exists to make that cheap.

**Read the CI log before theorising.** A hang I diagnosed twice from the wrong
end was named outright in the CI output: glibc printed the failing assertion.

**A panic prints a backtrace now.** `hw_backtrace` walks the frame pointers
and prints raw return addresses; `scripts/dev/symbolize.py` turns a serial log
into function names and source lines with addr2line. The addresses are raw on
purpose - nearest-preceding-symbol naming against a live guest is frequently
wrong here, and a confidently wrong name is worse than a number. The kernel
image is built `-fno-omit-frame-pointer -g` for this; the debug info never
reaches the guest.

**Instrument rather than infer.** `catch-hang.py` resolves a hung core's RIP,
but almost everything in `arch_hw.c` is `static`, so nearest-preceding-symbol
names are frequently wrong. When it matters, make the kernel print where it is.

**A panic must stop the machine, not a core.** `hw_panic` ended with
`for (;;) { cli; hlt; }`, and its own message said `halting on cpu 2` - which
was read for weeks as though it said `halting`. The other three cores carried
on, the log kept moving, and the guest went quiet seconds later somewhere with
no connection to the fault. That is the whole silent-wedge family, and it is why
so many investigations here ended at a plausible pointer with no mechanism
behind it: the evidence and the failure were separated by however long it took
the survivors to need the core that had died. A panic now parks every core on
its next timer interrupt, and the boot gate reports `guest_panicked` with the
reason rather than `guest_wedged`.

**A field written on one path and read on all of them will leak whatever was
there.** `p->interp_base` was set only when an interpreter was mapped and read
unconditionally when the startup block was built, so every program without an
interpreter was handed a stale kernel pointer as `AT_BASE` - uninitialised
kernel stack for an execve, the previous tenant's value for a recycled slot. A
static PIE relocates itself against `AT_BASE`, so musl dereferenced it. Clear
such a field in the function that owns the contract, not at each caller.

**Symbolise against the artifacts, not against a local rebuild.** The nightly
uploads the kernel ELF and every guest binary, which is the only way to follow
this file\'s own rule about naming an address - a local build has different
layout and the guest binaries are stripped. Two defects here were found in
minutes from an artifact bundle after days of local sweeps said nothing.

**A layer that is serialised by accident is not serialised.** `backing.c`
had no lock at all, and it did not matter for months because the page cache had
exactly one caller and that caller ran under `g_exec_lock`. Adding a
second caller turned a table with linear probing and a clock hand into a
concurrent one, and two cores placing entries at once left one entry's frame
beside another entry's key - so a lookup *hit* and returned the pages of a
different file. From outside it looked like a program handed somebody else's
text, and it took four attempts to find, three of which produced confident wrong
answers. When adding a caller to a layer, ask what was holding it together
before, not only what the layer does.

Fourth time this project has needed a `set_lock`: frames, the region
pool, and now the page cache. If a layer has mutable statics and more than one
possible caller, it locks itself - "remember to hold the lock" is not a property
a compiler checks. And give it **its own** lock: the cache allocates frames, so
handing it the frame layer's lock would have deadlocked on the first miss.

**The count was never the argument.** Mapping image pages from the page cache
measured 21/24 twice against an "off" baseline reported as 24/24 - which was
itself wrong, because the same baseline also measured 23 and 22. Two boots of
difference proves very little. What separated the two states was that a specific
fault appeared with the change and never without it: BusyBox, the same rip, the
same fault address, byte-identical twice. When comparing two states, look for a
signature that is present in one and absent in the other before reaching for the
ratio.

**A gcc build is not a build either.** gcc accepts an implicit function
declaration with a warning; clang rejects it. A file lifted out of
`arch_hw.c` that forgot `#include "vibeos/arch_x86_64.h"`
compiled green locally and failed the CI job that uses clang. `check.sh`
now builds the kernel with clang too, and breaking the include again reproduces
the CI errors exactly.

The tell was there and was read as noise: the local warning count moved from 0
to 4. A warning count that moves is the build telling you something. Treat
`warnings=` the way this file already says to treat `rc=`.

**A lock does not remove a wait, it shares it.** virtio-net's transmit spun up
to fifty million times for a completion - always far longer than the boot gate
waits for output, and for years that only stalled the core doing the
transmitting. Putting the queue behind a lock, which it needed, turned one stuck
transmit into every core parked in `hw_spin_lock` behind it. The wedge
report showed exactly that: one core in the driver, three queued.

When adding a lock around something that already waited, look at what the wait
costs now that others are behind it. The bound is two million now - still orders
of magnitude of headroom, and a failed frame instead of a failed machine.

**A sequence number is not a byte.** The TCP flush counted what was left to
send as `snd_una + tx_len - snd_nxt`, unsigned - and a FIN takes a sequence
number with no byte behind it. Once the peer had acknowledged the data and not
yet the FIN, the count was minus one, four billion, and the flush sent the
buffer's neighbours for ever holding the network lock. A `close` with data in
flight could always have done it; nothing did until BusyBox nc, which writes
and shuts down in the same breath (L4 step 7). The wedge report named it
outright: one core in `tcp_flush`, the others queued on the lock. Where a
difference of unsigned counters can go below zero, compare before subtracting.

**A wait that hears no signal is a process nobody can stop.** The socket waits
looked again every tick and never asked whether a signal needed acting on, so
an httpd parked in `accept` could not be killed - and the machine leaves
userland only once every user task has ended, so the boot that started it
never finished. Every new wait loop asks `ks_signal_interrupts` and honours
O_NONBLOCK, the way the pipe's and poll's do.

**Section banners in `arch_hw.c` describe where somebody stopped
writing, not what follows.** The banner "delivering a signal" covers signals,
the memory-diagnostic walk, the panic summary, the crash dumper and the whole
Linux syscall table - 915 lines, of which the signal code is 185. Measure a
section by its functions before planning around its size.

**A wedge can be a starvation the gate's patience does not cover.** WO-116
looked like a machine that stopped - every core in hlt, FCMDT silent for 45 s.
An instrument that printed the task table when anything sat READY for five
seconds fired on every *healthy* boot too: FCMDT silent for 38 s there, behind
nine idle threads of the Windows build, because a wait's hlt was charged as
running and new threads enter at the minimum. The failing boots were the same
event on a slower host. When a failure is intermittent, look at what the
passing boots are doing just short of it.

**A lock inside a struct is copied with it.** `g_rootfs = volume->mount` gave
the root a second mount object, with its own lock word over the same ext4: exec
and the page cache took one, every system call the other. Two cores then took
the same slot of the journal and an inode table block read back as another
block's, about one boot in eight for twelve days (M-174). Each reading of the
log code found one lock and was right about the code it read. What named it was
asking *whose* the wrong bytes were - another block's, so two writers - and
then looking for a second lock instead of a missing one. Share such an object
by pointer; `mount_copied` counts an operation through a copy.

**Opening interrupts asks which stack you are on.** The first lock wait that
halted (M-241) checked for a task, no spin lock and no interrupt handler, and
stopped three boots in nine with nothing in the log. An exit makes its successor
current and then takes the old address space down, still on the old stack; a
wait there let a tick save the dying task's frame as the successor's, and that
task later returned into whatever the stack had become - one core reached the
AP trampoline that way and faulted three times over. Any new `sti` that is not
on the way out asks `hw_may_switch_here`. What named it was the core the wedge
report could *not* read: QEMU prints EIP and not RIP for a core outside 64-bit
code, and the report showed zeros; `VM status: paused (shutdown)` says it in
one line now.

**An interrupt that may switch tasks needs a stack of its own.** The look-again
IPI switched only away from idle tasks, on the interrupted stack, and an idle
task's stack is one core's. The day it could take any waiter off a core, another
core resumed that waiter while the first was still leaving its stack, and the
machine stopped - after three clean boots with the same defect in (M-346). And a
counter gated on "not zero" passed for a day with its path all but dead: it also
counted the case beside it. Count the path the gate asks about, alone.

## Sharp edges in the code

**A syscall handler reaches the kernel through `vibeos/ksvc.h` and nothing
else.** Since docs/abi/ A2 no file under `kernel/abi/` includes the
architecture or names its globals, which is what lets `linux_abi_tests.c` run
the handlers on `tests/kernel/ksvc_fake.c`. A handler that needs something new
gets a `ks_` function, defined in *both* `kernel/arch/x86_64/ksvc.c` and the
fake; `check-abi-layering.py` fails otherwise. The interface is deliberately not
Linux's - a Windows personality is meant to include the same header. The first
version of that check listed `g_tasks` by hand and a handler reading
`g_timer_ticks` walked through it: a check that names forbidden things one by
one forbids only those, so it reads them from `arch_hw_internal.h` now.

**A descriptor names a description, and releasing one does I/O.** Since
docs/abi/ A3 a table entry is a reference to a counted open file description,
and the last reference runs its type's release: a pipe's reader is woken, a
socket is closed. (A regular file used to be written back to the volume there
too; since L1 step 4 a write is in the file when write returns.) So never drop a
reference under a process's `files_lock` - take the description out of the
table under the lock and `vibeos_file_put` it after. And a call holds its own
reference for as long as it runs (`linux_file_get`), so a sibling's close takes
the number away and not the file under it.

**A Linux structure or constant is declared in `vibeos/linux_layout.h`, not
in the handler.** Since docs/abi/ A5 every layout a handler copies to or from
user memory and every number it compares an argument against lives there, and
`linux_layout_tests.c` compares each with the host's uapi headers.
`check-linux-layout.py` fails if one is declared and not compared, or if a
file under `kernel/abi/` defines a constant under Linux's own spelling. That
check's first run found `FUTEX_CMD_MASK` - Linux's name for a different value.

**A check scoped by directory stops watching when the code moves.**
`check-user-access.py` looked for raw user pointers in `kernel/abi/linux/`. A3
moved read, write, getdents64, the console and the sockets into
`kernel/abi/files/` - most of the sites the check was written after - and for
two phases nothing watched them, while the sabotage case for one of them still
named the file. It was found when that case was next run and went NOT RED. When
moving code, move the scope of whatever checks it, and run the cases that name
it.

**A description asks the filesystem for its size, every time.** The first
version of L1's write path decided from the access mode whether a description
was "direct", so a read-only descriptor on tmpfs reported a stale size from
fstat and SEEK_END while a writer grew the file - found because a sabotage of
ftruncate was refused by the wrong branch. The flag went with the whole-file
write path in step 4; the rule it stood for did not.

**A check the filesystem repeats cannot be seen through that filesystem.** The
Linux handlers decide what Linux's VFS decides before a filesystem is asked -
EEXIST under RENAME_NOREPLACE, ENOENT for an empty symlink target - and tmpfs
decides both again for itself. Removing the handler's check went NOT RED twice,
correctly: nothing a program could observe had changed. What the handler's
check is for is the filesystem that does *not* repeat it, which then answers
with its own refusal (EPERM from one that cannot rename at all) instead of
Linux's. Test such a check against the least capable filesystem available -
the fake kernel's root - not the most complete one.

**A directory entry's type is trusted, so it has to be true.** getdents64
reported every entry as a file or a directory with inode 0, names cut at
fifteen bytes, and no "." or "..". Nothing failed for months because `ls`
stats everything it prints. A program that walks a tree does not: it reads the
type out of the entry, and a symbolic link listed as a regular file is followed
where it should have been left. Each entry is looked up now for what stat would
say of it, and the file layer hands entries out by position
(`vibeos_dirent_t`) for the personality to format - `getdents`, `getdents64`
and whatever Windows will want are formats, not readers.

**When nobody declares a layout, ask the host's kernel.** `struct
linux_dirent` - the record of the getdents call before getdents64 - is in no
uapi header and no C library. Declaring it here and testing it against a
record built here would have been the ISO9660 fixture again. The layout test
makes the host's own kernel answer that syscall for "/" and reads the bytes
through our structure: the one artefact neither side of the test controls,
when there is no header to be that artefact.

**POSIX's locks belong to the process and die with any close.** Closing *any*
descriptor a process has for a file drops every record lock the process holds
on that file, whichever descriptor took them; flock and OFD locks belong to the
open file description instead and go when it does. Both rules are in
`kernel/abi/linux/fs.c` (`linux_locks_on_close`) and `kernel/fs/file.c`, and the
table under them (`kernel/fs/filelock.c`) knows neither - an owner is a number.
The table never waits: a handler that waits asks it first whether the wait
could end (`vibeos_flk_wait`).

**Making something true changes every program that asks.** The console
answered ENOTTY for months, and every program buffered and behaved
accordingly. The day it answered TCGETS (L1 step 7), five gate assertions
failed on correct output - a C library buffers a terminal by lines and writes
each as a two-piece `writev`, which arrived as two log lines - `ls` printed
columns, and BusyBox's shell went interactive and called `poll()`, which did
not exist, once per keystroke of the self-test. None of that is a bug in the
terminal. When a capability is added that programs *probe for*, expect the
programs to change, and read the first boot's log before touching anything.

**A line that only moves the reported phase is not asserted.** The gate looked
for "persistent hello" to decide which phase a failure report should name, and
that was its only use. When the file behind it went empty - the native shell's
`write` opened with O_CREAT alone, read-only, from L1 step 4 - every `cat`
printed nothing for three steps and every boot was green. This is "a line in
the serial log is not a check" a second time, in the shape that is hardest to
see: the string *is* in the gate's source, so a grep for it says it is covered.
And the program that wrote the file said "written" without looking at what
write returned.

**Compare with what Linux printed, not with what you expect.** The corpus
script (`tests/corpus/run-l1.sh`) runs under the same BusyBox on Linux and in
the guest, and the gate compares the two outputs line for line. Nobody chose a
marker. On its first run that found four defects none of which was in a
syscall the phase had written: execve refusing `/proc/self/exe`, fork leaving
the child with another program's path, a 16 KiB stack, FAT files that were not
executable. A sabotaged `rename` comes back as exactly the three workloads that
move files. To refresh the expectation, run `scripts/dev/corpus-expect.sh`; do
not edit the file.

**Fork copied one field of the image.** `ks_fork_regs` set the child's entry
point and left the rest of `vibeos_image_t` - the path the program was started
from above all - as the slot's last tenant had it. readlink of
`/proc/self/exe` in a forked child had been answering with the name of a
program that had exited, for as long as it existed, and nothing asked. This is
`interp_base` again, to the letter; the fix is to copy the structure and keep
the one field that must differ, not to add the next field to the list.

**"Absent" has to be in the verdict, or it is a pass.** The gate accepts a
corpus program that is not staged, because a plain build does not build SQLite.
The first green boot after that had all three third-party workloads absent -
they were on the volume, and `[ -x ]` said no - and it was seen only because
the verdict line says `corpus_absent=`. A skip that is allowed must be printed
where the result is read.

**An exchange only protects against the changes somebody writes.** The
address-space layer does everything by compare-exchange on the entry, and the
rule that follows - "anything that touched the entry meanwhile makes the
exchange fail" - is true only of operations that *write* the entry. Fork does
not write a read-only entry; it shares the page as it stands. A page-out does
not mark a read-only page; nobody can store to it. So the two ran through each
other untouched: fork read "frame F", the page-out evicted the page and
released F, and fork mapped F into the child. When two operations each
decide from an entry and neither changes it, the entry is not what serialises
them - take a reference that can fail (`vibeos_frame_try_get`) and read the
entry again.

**Know what every field of a diagnostic line is before building on it.**
`SWAP_DOUBLE_RELEASE ... before_by=swap-in pid=5` was read as "a page-in in
process 5 gave the slot back first". The pid is printed by the *second*
release - it is whoever is running now - and says nothing about the first. A
theory was built on that reading (two address spaces naming one slot), a real
race was found by looking where it pointed, fixed, and written up as the cause;
the next failed boot had the fix in and its counters at zero. The race was
real. The diagnosis was a field misread. When a line is the evidence, read the
code that prints it, and when a fix is claimed for an intermittent failure,
give it a counter that says whether it was ever hit.

**Memory nobody touches is not free, it is what reclaim takes first.** L1 step
8 fixed a stack overflow by mapping sixty-four pages of stack at exec instead
of four. Every process then had sixty pages it never used - read-only and
copy-on-write after any fork, cold, single-owner - and reclaim swapped them out
by the hundred. An open defect in the swap path (M-070) that had not shown in
ninety boots showed in one of twenty. The fix for "the program needs more
stack" was a stack that grows when reached (L3 step 5), not a bigger one mapped
in advance; when a number is raised to make a failure go away, ask what the
machine now does with the difference.

**The compiler touches a large frame before your test does.** Ubuntu's gcc
builds with stack-clash protection, so a function with a hundred-kilobyte
array probes every page of it on entry. A test that had the kernel `read()`
into the middle of that array to prove the kernel can store into an untouched
stack page was storing into a page ring 3 had touched a microsecond earlier,
and the sabotage that should have broken it went NOT RED.

**A build that has already compiled a file does not warn about it again.**
`check.sh` printed `warnings=1` and, run again a minute later, `warnings=0` with
nothing changed: the object was up to date, so the compiler never ran and the
warning never repeated. It was an implicit declaration in a test - the kind
clang rejects and the kind that returned a truncated pointer from `fdopen` the
same day. The count that matters is the first one after the edit; a later zero
is silence, not a pass. Touch the file, or read the first run.

**Boots run three at a time.** `scripts/dev/boots.sh <build> <n>` runs them in
parallel - about forty seconds a boot on eight host threads against a hundred
one after another - and it works again since each run has its own boot image
(the image was shared, from the day the boot disk stopped being a host
directory, and two boots at once were two machines writing one disk). A run
with an id skips the TCP echo and nothing else; `repeat-boot.sh` is still the
full gate. For sabotage cases aimed at the host tests,
`verify-host-quick.sh` is three seconds where `verify-host.sh` is nine.

**A sabotage that hangs the suite left the suite running.** `sabotage.py`
scored such a case HUNG and moved on, and the timeout killed the verifier's
shell but not the test binary under it. Two of them spun at full speed for an
afternoon, and every boot measured meanwhile - a parent commit's baseline too -
wedged or ran out of time and was read for an hour as a kernel defect. The
verifier runs in a process group of its own now and the group is killed. Before
blaming a boot count on the code, `ps` the WSL side: `uptime` there said a load
of eight on an idle desktop.

**A slow boot is the host's until shown otherwise.** A boot alone takes about
ninety seconds. One took nearly four minutes and was written down as "the boot
has become slower", with a limit raised to match - while a recursive grep over
the build tree, started a minute earlier and forgotten, was reading the same
disk. Run the gate with its output showing (`phase=... elapsed=...`) and look
at what else the machine is doing before explaining a number.

**A call that returns nothing a caller checks can be missing for years.**
`nanosleep` did not exist. Every `sleep` and `usleep` in every program returned
at once with ENOSYS, the C library's wrappers hide what they return, and the
boot was green - until a test put a `usleep` between a fork and a signal and
needed the time to pass. The gate's "unimplemented syscall" check named it on
the first boot that called it; it had simply never been called by anything that
cared. An absent call is found by the first program whose *behaviour* depends
on it, not by the first that calls it.

**The fake kernel's copy was stricter than the machine's, and hid a hole.**
`vibeos_uaccess_copy` on the machine is fault-tolerant, not permission-checked:
ring 0 reads any mapped page, user bit or not. The fake's refused a page not
mapped for the user, so a handler that copied from a pointer nobody had judged
(M-082) passed every host test and leaked on the machine. A stand-in that is
more careful than the thing it stands in for makes the tests above it unable
to fail. When a sabotage goes NOT RED on the fake, ask whether the fake would
let the defect happen at all.

**LTP is the oracle now.** `scripts/dev/ltp-run.sh <build> --list
tests/corpus/ltp-l1.txt` runs a phase's tests thirty-two to a boot and leaves
`<build>/ltp-results.txt`. A test that hangs is not stopped - LTP's timeout is
`alarm()`, which is L2's - so read "did not run" as "the test before the first
of these hung". Most of what does not pass is one of three things, none a
defect in the call under test: credentials (L2), a loop device, a missing file
under /proc or /dev.

**`st_dev` was 0 for every filesystem.** `cp` and `mv` compare st_dev and
st_ino to refuse copying a file onto itself, so a file in /tmp and one on the
boot volume with equal inode numbers were the same file. Nothing failed,
because nothing had yet tried; it is the mount's place in the table now.

**The host test runner's stdout is unbuffered for a reason.** A sabotage was
named by its test and then a later group crashed on the same garbage; the
FAIL line was still in the buffer and the run printed nothing at all. A crash
is the moment a message most needs to have already left.

**Syscall arguments typed `int` arrive zero-extended.** `mov $-100, %edi`
delivers `0x00000000ffffff9c`. Read them through `VIBEOS_ARG_INT()`; comparing
all 64 bits against `AT_FDCWD` or `-1` never matches.

**Linux `sigset_t` bits are numbered from zero**: bit 0 is signal 1. This
kernel numbers them by signal. Convert only at the boundary
(`linux_sigset_from_user` / `linux_sigset_to_user`).

**A wait status is not an exit code.** Exit code in the high byte, signal
number in the low seven bits. `128 + sig` is what a shell prints, not what the
kernel stores.

**Copy-on-write touches three places that do not look related**: the fault
handler must accept kernel-mode writes (the kernel writes user buffers with
CR0.WP set), `hw_user_range_ok` must treat a COW page as writable, and a second
fork must preserve the COW bit rather than treating the page as plain
read-only.

**The user stack is two megabytes of which four pages exist.** Exec maps four
pages below `VIBEOS_HW_USER_STACK_TOP` and one region for the whole growth area;
`hw_stack_grow` in the page fault gives a zeroed page to any address in that
region nothing maps, from ring 3 or from a kernel store, and
`hw_user_range_why` accepts such an address for the same reason. A new path
that walks page tables to decide whether user memory is "there" has to know
this, as it had to learn copy-on-write and swap.

**A shared page of a file has three kinds of holder, and only two are
mappings.** Since docs/abi/ L3 a `MAP_SHARED` mapping of a tmpfs file maps the
filesystem's own page: the filesystem holds one reference to the frame, each
mapping one, and `share_page` hands the page out with one more that the mapper
gives back. So such a frame has more owners than reverse-map holders, on
purpose - which is why page-out and compaction refuse it without being told
(`owners != holders`) - and tmpfs's `page_free` is a put, not a free. The mark
in the entry (`VIBEOS_PTE_SHARED`, bit 53) is what fork reads; anything new
that rebuilds an entry has to carry it or say why not, as page-out does.

**Three marks in a page's entry are the kernel's own, and each has a list.**
Bits 52, 53 and 54: a swap-out in progress, a shared page, a locked one
(`VIBEOS_PTE_SWAPOUT`, `_SHARED`, `_LOCKED`). Whatever rebuilds an entry -
fork, the copy-on-write fault, mprotect, page-out, `vibeos_vmspace_move` - has
to say what it does with each: the fault keeps the lock and never sees the
shared mark, fork keeps the shared mark and drops the lock, a move keeps all of
them. A new mark means reading every one of those five again.

**A file handler asks who is asking, and root is not looked up.** Since
docs/abi/ L2 a process has credentials (`ps->cred`, under `files_lock`) and the
Linux handlers put four questions to them (`linux_may`, `linux_may_add`,
`linux_may_remove`, `linux_may_own` in `fs.c`), with search permission asked
inside the walk (`vibeos_path_walk_as`). Each returns at once for the
superuser, so a boot - all of which is root - does no more lookups than before.
A new handler that makes, removes or changes a file needs the matching
question before it touches the filesystem; `abi-cred*.txt` is where a missing
one shows. The kernel walking a path for itself passes no credentials and is
never refused.

**The third field that exec, fork or a recycled slot forgot.** `interp_base`,
the image's path, and now the credentials: fork copied them, exec did not, and
`hw_procstate_new` left whatever the slot's last tenant had. The fake kernel
memsets a new process state, so every host test was green; five boots of six
were too, because the slot a shell landed in was usually one root had held. A
field added to the process state has three writers to visit - new, fork, exec -
and the fake's memset is why no host test will say which was missed.

**A signal frame is a program's to change.** Since docs/abi/ L2 the frame on
the user stack is Linux's (`siginfo_t`, `ucontext`, an FXSAVE area
and, with AVX, the rest of XSAVE's behind it), and
`rt_sigreturn` resumes from whatever the handler left in it - which is the
point: a handler that recovers from a fault moves the saved rip, musl's thread
cancellation does too. So everything read back is untrusted, and what decides
privilege is forced by `ks_regs_set`, not checked by the Linux layer. The
vector registers are saved with `xsave` straight from the CPU because the
kernel is built without SSE: while it runs on a task's behalf the registers
are still the task's. A kernel built with SSE would make that a lie.

**A processor nobody sells finds defects nobody has.** The gate's machine was
given AVX by adding `+avx,+avx2` to `qemu64`, and stopped twice for reasons that
were not the kernel's: QEMU 8.2 without XSAVEOPT takes CR4.OSXSAVE for a
reserved bit and runs the `mov` to CR4 for ever, with no exception logged, and
glibc uses BMI2 where it finds AVX2 without asking, so BusyBox died of SIGILL.
Give an emulated processor what the real one with that feature has.

**A timer fires from an interrupt, and raising its signal takes the
scheduler's lock.** So the process-timer table (`kernel/sched/ptimer.c`)
collects what is due under its own lock and calls back after releasing it -
the table is reached from code holding the scheduler's lock, and the other
order deadlocks. A timer that outlives its process is counted
(`ptimer_orphan`), not fired at the next owner of the pid; the exit path is
what takes it, and SIGNAL.ELF has a child that arms an alarm and exits to keep
that true.

**The fake kernel charged CPU time to a task that was waiting.** Its `ks_idle`
is a wait - the machine's core has given the task away and charges it nothing -
and the first version of the timer code charged a tick there, which would have
made a sleeping process's CPU timers fire. CPU time in the host tests is
`kf_cpu(ticks, user)` now, said explicitly; a wait moves only the clock.

**A layer the host tortures can be one the machine never started.** The
scheduler's policy - classes, nice weights, affinity - had host tests, a
randomised torture against a model and a nightly job, and on the machine it
had zero slots: `vibeos_sched_policy_init` was never called, every admission
was refused with a return value nobody read, and the picker fell back to round
robin on every tick for a month. Nor was it charged. Every check that existed
asked whether the policy was *right*; none asked whether it was *running*.
Found because `setpriority` returned 0 and changed nothing (M-084). When a
layer is wired into the machine, gate that it ran - a counter that must move,
a refusal that must be zero - not only that it is correct when it does.

**"Present" in a page-fault error code means present for anybody.** A Linux
program's low window lies over the kernel's identity map, so its null page is
present, for ring 0, and a null dereference is a protection fault to the CPU.
Linux maps nothing there and says `SEGV_MAPERR`; the fault path asks whether
the *program* had a mapping before it says which. Anything new that reads the
error code on behalf of a program has the same question to ask.

**The core names no personality but Linux.** Since docs/abi/windows.md W8
step 1 the architecture reaches NT - and any later personality - only through
the table in `kernel/arch/x86_64/personality.c`, filled at boot by the
personality's own glue (`nt_glue.c`). `VIBEOS_PERSONALITY_NT=OFF` builds a
kernel without it, and `check.sh` builds that kernel every run and asks `nm`
that it holds no NT symbol. A new hook a personality needs goes into
`hw_personality_t`, not into an `if (abi == vibeos_abi_nt())` in the core.

**Two user windows exist.** Giano OS programs link at `0x8000000000`; Linux
programs link at `0x400000`, inside the kernel's identity map. The low window's
physical range is reserved out of the allocator so nothing of the kernel's can
live where a process shadows it. Address policy lives in `hw_user_addr_ok`.

**`argv[0]` is not the path.** BusyBox becomes twenty commands by looking up
the name it was invoked under, and FAT stores names upper case with an
extension. The shell supplies the name; the path only opens the file. exec
resolves a relative path against the working directory and leaves `argv[0]`
exactly as given - resolving the name too would turn every applet into
`/EFI/BOOT/BUSYBOX.ELF`.

**A long name belongs to the short entry after it only if the checksum says
so.** VFAT stores a long name as entries in front of an 8.3 one, and a tool
that does not know VFAT can delete or rename the short entry and leave them
orphaned. `fat.c` checks each run against the short name's checksum and falls
back to the 8.3 name otherwise. The test image is written by mtools, not by
this project's writer, for the ISO9660 reason below.

**A FAT file is its directory entry, and nothing else names it.** Since
docs/abi/ L1 step 4 the driver (`kernel/fs/fat.c`, portable, host-tested)
writes in place, and a node's id is where its 32-byte entry sits. Every
operation reloads the entry from there. So a description held across an unlink
or a rename lost its file, and once the slot was reused it named another. FAT
has no inode, so the driver keeps one in memory for exactly those files: open
while their entry moves or goes (`fat_held_t`, M-250). A directory gets none -
nobody asks whether one is open - so its number is only as good as its slot.

**A volume that is zero wherever nobody wrote forgives every missing memset.**
Three FAT sabotage cases went NOT RED under mtools at once - an unzeroed gap
before a write past the end, an unzeroed directory cluster, a missing
end-of-directory marker - because mformat's image was zeros and each defect
left exactly the bytes a correct driver would have written. The test volume is
filled with a letter before it is formatted now (0xE7 in the host tests; not
0xE5 or anything with the volume-label bit, which a directory reader skips).
Two of those defects were also hiding each other: the marker made the unzeroed
cluster unreachable, so the marker's own case had been written down as
unverifiable until the other one refused to go red. Same family as vvfat:
when storage is involved, make the background hostile.

**mtools reads a volume; it does not check one.** It follows whatever the
entries and the table say, so lost clusters, a chain longer than its size and
orphaned long names all read back perfectly. `scripts/dev/fat-fsck.py` checks
consistency, is run on mformat's own output first so that it is not believed
before it has been wrong about nothing, and the boot gate runs it on the image
the guest leaves behind - a truncate that kept its chain went red there and
nowhere inside the guest.

**Typed input is in the serial log too.** The shell echoes what the self-test
types, so a marker the command itself contains is present whether or not the
command worked. `shell_cd_did_not_work` reads `CD_OK` off the program's
`write(ring3)` line for that reason.

**Spinlocks mask interrupts.** Anything slow under one is slow with the timer
off. The 2 MB FAT read under `g_exec_lock` was indistinguishable from a hang
until the block driver learned multi-sector transfers.

**A failed FAT lookup used to look like the end of a file.** `fat_next_cluster`
has to return a cluster number, so it reported a failed table read as the
end-of-chain marker - the same value a healthy last cluster returns - and the
reader then returned the size the directory claimed. A single flaky sector
therefore produced a short file that said it was complete, and execve parsed
whatever the previous program had left in the shared staging buffer.
`g_fat_chain_error` and a byte count that reflects what was actually copied
are what stop that; do not go back to returning the declared size.

**One virtqueue, one request struct, no lock.** `virtio_blk_rw_n` used a
single global header, status byte, descriptor chain and used-index for every
request. Two cores reading at once did not race over a window, they overwrote
each other: one core's sector number landed in the other's request, so a read
returned somebody else's data and succeeded. And whichever core took the used
index first left the other spinning on a completion already consumed. It has
a lock now, with interrupts left on - nothing in an interrupt handler touches
the disk.

**The intermittent boot wedge was exit announcing before it tore down.**
Found and fixed. Roughly one boot in three used to go completely silent; the
fix took sixteen boots with one unrelated failure, and putting the old ordering
back reproduced it immediately with the same signature. Worth reading if a
similar silence ever returns, because almost nothing about it was visible from
the code.

`hw_task_exit` used to set the dying task ZOMBIE and wake its parent *first*,
and destroy the address space several steps later. Between those two, the
parent can reap the slot - that is what a zombie is for - and a fork on another
core can take it and build a new address space in it. The late teardown then
frees the *new* tenant's page tables. The new process keeps running on a CR3
whose top-level page has gone back to the allocator, and `hw_free_page` stores
its freelist link at offset zero of the page it reclaims, which in a PML4 is
the kernel's own entry. The next core to install that CR3 stops on the
instruction that loads it, with no kernel mapped to fault from - so no panic,
no output, nothing. Exit now tears down first and announces afterwards, and
clears `cr3` while it is at it.

The same shape was fixed in the reaper: it published a slot as FREE and then
kept writing to the task. Publish last, take what you need first.

How it was actually found, since three careful readings of the code were wrong:

1. A guest that has stopped cannot report on itself, so ask QEMU's monitor.
   `scripts/dev/wedge_report.py` runs on every wedge and gives per-core RIP,
   CR3 and a frame walk done from the host, symbolised with addr2line.
2. That put a core on the CR3 write in `hw_task_load_cpu_state` every time,
   holding a PML4 with no kernel in it. A guard there turned the silence into a
   named panic.
3. The guard was widened until it stopped being ambiguous: task state, whether
   the slot had been recycled, where the cr3 was last set, and finally which
   caller last destroyed which address space. That last field named
   `hw_task_exit` and printed a page identical to the live task's cr3.

Keep the guard. It costs one read per context switch and it is the difference
between a machine that stops and a machine that says why.

**Anything the kernel writes on a task's behalf must happen before the
context switch.** exit clears the word a joiner sleeps on; that word lives in
the dying task's address space, so once exit has picked the next task and
loaded its CR3, the write goes somewhere else and the range check refuses it
for the honest reason that there is no current user task. pthread_join then
waits forever on a wake the kernel politely declined to send. The range check
says which of its reasons it hit now - `hw_user_range_why` - because "not
writable" without a reason is a dead end.

**Two log lines are not one fact.** A diagnostic split across two hw_log calls
came back interleaved from different cores and read as a contradiction: a page
table walk that found nothing wrong, printed next to a refusal. Anything meant
to be read together has to be written in one call.

**Threads work; the console lock is why finding out took so long.** Neither
`hw_log_emit` nor the `read()` echo path held it, so lines from two cores
interleaved mid-word - which split the very markers the boot gate matches on
and reported failures that had not happened. Twice I measured instability that
was really corrupted output, and once I measured a stale image because I tailed
`check.sh` to two lines and cut off the `rc=1`. Sixteen boots out of sixteen
pass with four threads running.

**A PROT_NONE mapping is a mapping, not a refusal.** A C library builds a
thread stack by asking for stack plus guard as one PROT_NONE region and then
mprotecting the usable part - so refusing PROT_NONE makes pthread_create fail
before it ever reaches clone(). The pages are allocated and mapped without
PTE_USER, which faults from ring 3 exactly as a guard should. Reserving address
space without backing it was tried first and could not be told apart from a
range munmap had just freed: both are "unmapped inside the arena", and mprotect
began accepting an address the ABI self-test requires it to refuse. The region
list tells them apart, so since M-264 no page of a private anonymous mapping is
allocated before it is touched, a guard's never: `VIBEOS_VMA_DEMAND` in the
region, and `hw_stack_grow` makes the page.

**A line in the serial log is not a check.** The ring-3 ABI self-test printed
"abi: mmap/mprotect/munmap wrong" for an entire session while the boot gate
stayed green, because the line was collected into the summary and never
asserted on. It is asserted now, and the assertion was confirmed to go red by
removing the check it protects.

**A weak symbol only works in the same file as its caller.** The Windows CI
job builds the portable core with mingw, and PE/COFF does not resolve a weak
definition living in a different object from the code that calls it: the Linux
build linked and said nothing, the Windows one failed with `undefined`
`reference`. Every weak stub that works in this kernel - in `serial.c`,
`kmain.c`, `usage.c` - happens to sit in the same translation unit as
its caller, which is why the pattern looked safe when it was copied. Use a
registration function instead, as `vibeos_frame_set_lock` and
`vibeos_task_view_set_source` do: it is portable, and it says who supplies
what rather than leaving it to link order.

**Definition order bites repeatedly.** `arch_hw.c` is still one 1,792-line C
file (12,174 before C4; on 2026-09-28/29 the memory bridge, the context switch,
AP bring-up, the userland start, the diagnostics and the network bring-up left
for their own files); a helper used above its definition compiles
as an implicit declaration and then fails with a confusing "static declaration
follows non-static declaration". The same goes for a variable: a torture used a
global forty lines above its declaration, the build failed, and the stale binary
from the previous build ran and passed - which is "a green build is not a
build" again, one directory over.

**A service that exits is not a service that crashes.** The supervisor's
manifest had a service that exits zero and one that exits non-zero every time,
which covered clean stops and bounded restarts, and the boot gate asserted all
of it. What none of them did was fault. A cooperative death never reaches the
trap handler, so "the kernel stays up after a service crashes" was gated, green
and false: the trap handler panicked on *any* fault, under a comment saying
KILL_CURRENT had no meaning because there were no user processes on metal. That
had been true when it was written. One null dereference from any unprivileged
program halted the machine.

It surfaced sideways. A boot wedged in the BusyBox phase; the trap dump gave a
#GP at a ring-3 address, and addr2line against the right binary put it on the
`hlt` inside musl's `__stack_chk_fail` stub - a stack-check failure taking the
whole machine down instead of one process. (Against the *wrong* binary it named
`fflush`, confidently, because every Linux program here links at 0x400000.
Check which program the task was running before believing an address.)

The fix is one branch - a ring-3 fault kills the task with the signal Linux
reports for that vector - and the service that proves it, `svc-crash`,
dereferences null. Removing the branch turns the boot from green to wedged,
which is how it was confirmed.

That fix then exposed one in init: a task killed by a signal carries the signal
in the low seven bits of the wait status and leaves the exit-code byte zero, so
an init that reads only the code byte reports a segfault as a clean stop. The
crashing service came back STOPPED. The wait-status rule above is not trivia.

**A `#define` anchor in a sabotage case was a comment.** `sabotage.py` drops
lines starting with `#`, so an anchor that was a preprocessor line vanished,
the case ran with an empty anchor, changed nothing, and - because "" is in
every file - the anchor check passed it too. Two cases had never tested
anything since they were written (`core-dispatcher.txt`'s fence,
`services.txt`'s single-service manifest); A5's errno cases came back NOT RED
for the same reason while the test they aimed at was right. Write such a line
`\#define`; an empty anchor is refused now by both tools.

**A sabotage run whose verify script is missing scores every case red**, which
is indistinguishable from every case working. The verify script lived in /tmp,
WSL cleaned it, and eight cases "passed" having proved nothing - the tell was
that the reason lines had gone quiet. It lives in `scripts/dev/verify-boot.sh`
now, it prints the gate's own reason, and a sabotage run should start by
checking that the unmodified tree still passes.

**The driver nobody runs is the one that ships broken.** The kernel could
only talk to virtio-blk, which is what QEMU offers and no desktop hypervisor
does. The VM images imported, booted, and then every exec failed - the files
were on the disk and there was no way to read them. UEFI does the reading up to
ExitBootServices, so the bootloader worked and hid it, and what was left was an
absence rather than a failure, which is quieter. CI ran one controller, so the
gap was invisible for as long as nobody tried the artifact by hand.

There is an AHCI driver now, and the smoke test takes `VIBEOS_SMOKE_DISK=ahci`
so both controllers are gated. Match a controller by PCI class, not by device
id: VirtualBox emulates an ICH8, QEMU an ICH9, VMware something else again.

Two of its five sabotage cases turn the boot red. The other three - the AHCI
mode bit, a PRDT count that must be one less than the byte count, and marking
the register window uncacheable - are requirements on real hardware that QEMU
does not enforce, so they are correct and unverifiable here. They are kept in
the case file as a comment saying so, because "no case exists" and "the case
exists and this environment cannot tell" are different things.

**Drive the real tool rather than reasoning about its format.** Three separate
defects kept the OVA from importing into VirtualBox, and all three were found
by running VBoxManage: making it write a .vbox settled where StorageControllers
belongs, and exporting an appliance from it revealed that vbox:uuid on the Disk
is written bare while the machine's Image uuid is written in braces. No amount
of reading the OVF specification would have produced that asymmetry. Also:
uuids sliced out of a SHA-256 digest are not uuids - VirtualBox parses the
malformed value to null instead of rejecting it, and then reports that an image
it can see does not exist.

**An unmatched unlock hands away a lock this core does not hold.**
`hw_log_emit` ended with `vibeos_x86_64_serial_unlock()` and never took the
lock. Two defects came out of that one missing line, and the second is far
worse than the first.

The log line itself was interleavable, because `serial_puts` and
`serial_print_hex` each lock and release on their own - a line assembled from
eight of them is eight critical sections, not one. That is the ordinary bug.

The real one: `__sync_lock_release` on a lock held by *another* core freed it
mid-line, a third writer walked in, and `irq_restore` re-enabled interrupts
inside somebody else's critical section. Output interleaved mid-word and split
the very markers the boot gate matches on, so the gate reported failures that
had not happened - about one boot in fourteen. That is the most expensive kind
of bug to chase, because every piece of evidence it produces is a lie: two of
the crashes investigated before finding it were not crashes at all, just a
marker cut in half.

If a lock is recursive and tracks an owner, count the lock and unlock calls per
file. `grep -c` found this in one command after three sessions of reasoning
about it did not.

**A core that cannot say who it is will claim to be core 0.**
`vibeos_x86_64_cpu_id` read the per-CPU pointer out of KERNEL_GS_BASE and
returned 0 when that MSR was still zero - which it is on every core until its
per-CPU area is installed. So several cores answered "cpu 0" at once and the
console lock's `owner == me` recursion check believed them. The initial APIC id
from CPUID leaf 1 is unique and valid from the first instruction.

**boots.sh does not rebuild.** Sixteen green boots once "confirmed" a fix whose
source had never been compiled. Build first, and check `rc=` - the same trap as
`check.sh`, wearing different clothes.

**A refcount that several cores touch has to be atomic.** The
copy-on-write frame counters were `(*slot)++` and `(*slot)--` on a byte, called
from every core: two processes forking at the same moment share frames their
common ancestor left copy-on-write, while a teardown elsewhere decrements the
same byte. A lost increment leaves the count one owner short, and one owner
short means the frame is freed while somebody is still running from it. From
outside that is a musl program tripping over its own malloc free list, about
one boot in thirty-two, in a different program each time.

Compare-exchange now, saturating at 255 rather than wrapping: a frame that is
never reclaimed is a leak you can measure, and one freed early is not.

**Symbolise against the binary the faulting task was actually running.** The
same fault was attributed to three different things before that rule was
followed: `fflush` (wrong binary), then argv/auxv construction (right binary,
but the address was read as if it were in startup code), and finally
`nontrivial_free` - musl's own free list, which is a completely different bug
from the first two guesses. Every Linux program here links at 0x400000, so an
address alone identifies nothing.

**invlpg is one core's opinion.** `hw_share_user_leaf` revokes write
permission to mark a page copy-on-write and then invalidated the calling core's
TLB - which is complete only if no other core is running that address space.
Threads make that false: a thread of the same process on another core keeps a
cached writable entry and writes straight through into the page the child has
just been given a share of. No fault, no copy, and the damage appears much
later in whatever program the page ends up serving.

fork sends an IPI (vector 0xFE) and waits for each target to reload CR3 - once
per fork, not once per page. The wait is the point: when it returns, nobody can
still be writing through the permission just revoked.

Send it only to the cores running that address space. Broadcasting to all of
them timed out about three boots in thirty-two, and the reason is worth
remembering: `syscall` clears IF (SFMASK is 0x200), so a core inside a syscall
cannot answer an IPI until it returns to ring 3 - and with this much serial
output, that is most cores most of the time. A single-threaded fork now sends
nothing at all, which is nearly all of them.

The copy-on-write fault needs it too, and for a different reason: the copy
changes the page's *physical address*, so a thread on another core keeps the
old frame and silently stops sharing memory with the rest of its process. That
one hangs rather than corrupts - a worker spinning on a flag never sees the
store that sets it.

It has a second half that is easy to miss. Once one core resolves the
copy-on-write fault, another thread can still fault on a stale entry for a page
that is now plainly writable. The fault handler saw no COW bit and let the task
be killed for a violation it had not committed, so it has to recognise the
already-writable case and just invalidate.

**Gate the mechanism when you cannot gate the bug.** A corruption that appears
one boot in thirty cannot be asserted on in a single boot, and every earlier
claim here that it was "fixed" rested on a handful of green boots. What a boot
*can* assert is that fork told the other cores at all: `COW_STATS` carries
`tlb_shootdowns` and `tlb_acks`, and the gate fails if the count is zero, if
acknowledgements come back short, or if a shootdown timed out. A shootdown that
silently never fires leaves the bug exactly as it was, with every boot green -
which is the failure this counter exists to make impossible.

**A freed page keeps its old contents, so a use-after-free reads plausible
data.** That is why every hard memory bug here surfaced a long way from its
cause: musl tripping over its own malloc free list, init printing a pointer
where a pid belonged. Freed pages are poisoned now with a non-canonical
pattern, so the first dereference faults instead of the tenth one corrupting
something, and the poison is re-checked when the page is handed out again -
which catches a write to a page that was already free, at the moment it is
discovered rather than whenever it happens to matter.

**Refuse an unlock from a core that does not hold the lock, and count it.**
The console lock now does, and the boot gate asserts the count is zero. One
missing `serial_lock()` cost two investigations into crashes that were a marker
cut in half.

**Take the crash state at the crash.** A faulting process used to leave two
numbers behind, rip and cr2. Every hard bug here was then diagnosed by going
back for the registers, the stack, and which binary the task was running - and
by then the process is gone. `hw_fault_kill_current_user` records all of it
into a ring of four, and `crash` on the kernel console prints the last one.
The record names the executable, because an address alone identifies nothing
when every Linux program links at 0x400000.

**Check the log is trustworthy before concluding anything from it.** Every
assertion in the boot gate reads the serial log, so one write cut into another
can invent a failure or hide a real one - and for a session it did, costing two
investigations into crashes that were a marker cut in half. `interleaved_lines`
now runs first, before any other check. On its first run it found four
multi-part kernel messages assembled without bracketing.

The check carries self-tests, including a line it must *not* flag: a ring-3
write with no trailing newline leaves the physical line open, and the next
kernel line legitimately continues it. The first version called that a defect
and cried wolf immediately. A detector that reports healthy behaviour is a
detector people learn to ignore.

**A multi-part message is several critical sections unless it is bracketed.**
`serial_puts` and `serial_print_hex` each take the console lock on their own,
so a line built from six of them is six of them. The tell in the log is a hex
field cut off right after its `0x`.

**Randomised churn is only useful if the seed is printed.** `svc-stress` runs
120 rounds of fork, mmap, copy-on-write and pipe work in an order that differs
every boot, checks the result of each one, and prints the seed on its first
line so a failure can be replayed with `EFI/BOOT/SVC_STRS.ELF <seed>`. It found
a copy-on-write defect on its first serious run - the first bug here to arrive
with a reproduction recipe rather than a story.

**A gate that crashes leaves the last run's verdict lying around.**
`check.sh` runs the boot gate as `python3 ... > /dev/null 2>&1` and then greps
`qemu-cli-summary.txt`. A syntax error in the gate therefore reads as a pass:
the script dies, the summary file still holds the previous run's
`reason=cli_and_network_verified`, and `check.sh` prints it. Three runs passed
here having executed nothing. Same family as "a green build is not a build",
and the tell was the same - a timestamp that had not moved. Check that
`qemu-cli-serial.log` is newer than the change being tested.

**Everything gets tracked in the docs.** Not "significant work" - anything.
A macro-area row in `docs/implementation_progress.md`, a detail file under
`docs/implementation_progress/` - or, for a filesystem, in its folder under
`docs/filesystems/`, where its design and progress live together since
2026-11-17 - and `scripts/dev/make-book-summary.py` re-run
so the new file reaches `docs/SUMMARY.md` and the published book. A detail file
that is not in SUMMARY.md exists for whoever finds it by accident.

The table and its detail files have drifted apart twice, and the second time
the table contradicted a file it linked to - it said dynamically linked Linux
binaries were refused while the file recorded them running and gated. Whoever
changes a status changes both.

**munmap has to consult the reference count, like teardown does.** It freed
the frame behind every page it unmapped, outright. That is correct only for a
page nobody else has, and after a fork that is the rare case - so unmapping a
copy-on-write page put it back on the freelist while another process was still
running from it.

This one defect had been chased three times from the far end and presented as
something different each time: a musl program tripping over its own malloc
bins, init printing a pointer where a pid belonged, a forked child reading back
a value it had not written. Every investigation ended at a plausible-looking
garbage pointer with no mechanism behind it.

What closed it was two detectors meeting. The stress run produced the failure
on demand instead of one boot in thirty, and the free-page poison said what the
wrong bytes *were*, so the message named the mechanism: "this is the kernel's
free-page poison: the page was reclaimed while still mapped here". The fix was
one call. That is the argument for building detectors before chasing the next
rare bug by hand.

**BOOT_OK used to be printed after userland had finished, not before it
started.** `entry.s` calls `vibeos_x86_64_hw_early_init`, and despite the name
that function used to run the whole machine - descriptor tables, paging, SMP,
drivers, filesystem, init, every service, the shell - and only then was
`vibeos_kmain` entered to bring up the portable subsystems and print `BOOT_OK`.

The cost of not knowing this was high and was paid in full: the boot gate waits
for `BOOT_OK`, so until it arrives the reported phase stays at the last
*bootloader* marker. A hang anywhere in userland therefore read as
`phase=bootloader_exit_boot_services`, and a whole session went into looking
for a firmware bug that did not exist. `phase=busybox_cat` was the same
illusion - the guest was stuck in `ping`, several commands later.

The order is fixed now, and this paragraph described the old one for a while
after it was: `hw_early_init` brings up the machine and stops; `vibeos_kmain`
prints `BOOT_OK` and *then* calls `vibeos_x86_64_hw_start_userland`, logging
`userland_starting` and `userland_finished` around it. The host test
`test_kmain` asserts that order, and the gate has `kernel_early_init`,
`userland_running` and `userland_finished` phases. What is still true: most of
what `kmain` initialises in `kernel/core/` - the process table, the scheduler
model, the security policy - shadows structures the arch layer actually uses,
which is why it can be host-tested and have no runtime role. The kernel log is
the exception since C6: the arch creates it before `kmain` runs and `kmain`
logs into it.

**A thread has no reaper, so it must not be left as a zombie.** `waitpid`
matches on `ppid`, and a thread inherits its *creator's* parent rather than
becoming its child - so the thing that joins it cannot wait for it, and nothing
else is looking. Every thread that exited held its slot for the rest of the
boot. The failure surfaced nowhere near the threads: a program that created and
joined eight of them leaked eight slots, and several commands later the shell's
fork was refused on a machine with plenty of memory. Joining never needed the
zombie - exit clears the word the joiner sleeps on and wakes the futex.

Two things that cost more than the fix:

*A slot released outside the transition table stays RUNNING.* Calling
`hw_task_release` directly is `running -> free`, which the table refuses -
correctly - and logs one `ILLEGAL` line per thread. So the first attempt
replaced a leaked zombie with a task stuck RUNNING, which is worse and quieter.
Go through ZOMBIE. Without that table the change would have looked like it
worked.

*One boot argued the opposite of the truth.* Raising the task table from 24 to
32 measured a broken boot and 24 measured a working one, so 32 was written down
as the cause. It was not - the leak was, and with the leak fixed 32 boots clean
8/8. Two single boots on a machine with a known intermittent failure decided a
question they cannot decide. That is this file's own rule about counts, applied
to a sample of one, and it was applied by the person who wrote the rule down.

**Assert on a program having *started*, not on its binary being present.**
A test binary ships on the media whether or not the boot script runs it, so a
gate keyed on the file reported a missing result as a failure while nothing had
been asked to produce one.

**A test can be right about the outcome and wrong about the mechanism.**
Three times in one stretch of memory-manager work, a sabotage case walked
straight through a green test - and each time the test was asserting the
correct property about an arrangement in which the defect could not show:

- "only the first holder is checked for writability" passed, because the test
  mapped the writable holder last and the reverse map inserts at the head, so
  the writable one was examined first anyway. It maps in both orders now.
- "page-in accepts a present entry" passed, because with the guard removed
  page-in derives a slot number from the frame address, which is far outside
  the swap area, so the transfer failed for a different reason. The test now
  asserts that no read was *attempted*.
- "the anonymous tier is asked for the whole amount, not the shortfall" passed,
  because with no clean tier in the harness the shortfall and the request were
  the same number. The harness now supplies part of the request from the clean
  tier so the two differ.

None of these were found by reading. A test whose arrangement hides the defect
is indistinguishable from a test that works, and only breaking the code on
purpose tells them apart. This is why the sabotage cases are worth their cost:
they test the tests.

**The free count and the free list are separate things.** A release that
decrements one without linking into the other leaves a machine that believes it
has memory and cannot hand any out. An exhaustion test that checked only the
count passed a sabotage that broke the list - "the count came back exactly" was
true and meant nothing. Allocate everything a second time.

**"Configured and consulted by nobody" is the defect this project produces most
often.** Three separate instances in one session: the scheduler computed a time
slice and re-picked on every tick so nothing read it; the memory watermarks
were set at boot and never consulted from the allocation path; and reclaim grew
an anonymous tier that nothing called. Each mechanism was correct in isolation
and connected to nothing.

The tell is the same every time: a number that is written and never read. When
adding one, write the assertion that would fail if the caller disappeared -
`ticks > runs` for the quantum, an admission refusal for the watermarks, an
end-to-end test for the tier.

**A sabotage case that turns the suite red is not the same as one your test
caught.** Breaking the frame free list segfaults an earlier test group, so the
suite fails loudly and `FAIL:test_acceptance` never prints. That is worth
recording as what it is rather than counting among the cases that pass - the
same distinction the AHCI cases carry between "no case exists" and "this
environment cannot tell".

**A detector that reads uninitialised state invents the bug it was looking
for.** The frame layer poisons a page on release and checks it on hand-out, and
`frame_check_poison` correctly skips a frame that has never been freed - it
asks the descriptor's `VIBEOS_FRAME_WAS_FREED` flag. But `vibeos_frame_init`
never initialised `flags`, and `frame_push_free` preserves that one bit on
purpose, so on a table full of the bump allocator's leftovers it preserved
*garbage*: every frame whose stale byte had bit 0x10 set claimed a release that
never happened, and the check then judged its virgin contents. 3019 reported
use-after-frees in a boot with none.

It cost a phase because the symptom moved with something that looks like a
memory bug and is not. Shrinking the two exec staging buffers made it appear on
every boot; shrinking either alone was clean; wasting the freed six megabytes
made it vanish with the buffers still small. All true, and all explained by
those sizes deciding where the descriptor table lands in physical memory. Three
readings concluded "something writes to a frame it has already released", and
that was written into the source beside the constant.

What closed it was making the detector say *what* rather than *how often*. The
counter reports a number; a watch reporting which frame, which word, what value
and who released it answered on the first boot: `found=0 freed_by=0`, at
`base + reserved_prefix` exactly - the pool's very first frames. A frame nobody
released is not a use-after-free. **When a detector fires, the first question is
whether the detector is right**, and it cannot be answered by a count.

The existing test for this had the property exactly right and could not see the
defect, because its `setup()` memsets the descriptor table and the kernel does
not. Fourth instance of "right about the outcome, wrong about the mechanism".
The new one fills the table with 0xFF instead - not with the bit the layer uses,
so the test does not encode the implementation it is checking.

Two smaller traps in the same session, both of which this file already warns
about and both of which were walked into anyway: the diagnostic deadlocked the
machine it was explaining, because a watch that runs inside a layer's lock
called the public accessor that takes it (the boot stopped mid-line, at
`owners=0x`); and `[HW] exec staging buffer: 4 MiB` was a string literal, so it
kept saying 4 MiB with the constant set to 64 KiB, and the first run briefly
read as "the built image did not boot". **A banner that names a number a
constant decides will eventually name the wrong one** - print the constant.

**A check that has been red since before you arrived is a check nobody is
reading.** `check-mm-layering.sh` allows three calls to the bootstrap allocator.
The reverse map's node pool was deliberately moved ahead of `vibeos_frame_init`
a phase earlier, making it four, and the limit was never raised - so the guard
sat failing and unread until a full `check.sh all`. Raise such a limit as a
decision, in the same change that earns it.

**Every module gets an intensive test in the nightly.** Not the host tests -
every module has those and they check the cases somebody thought of. Intensive
means long, randomised, and checked against something other than the code under
test: many seeds against a reference model, a soak whose length is the point, a
fuzzer.

The reason is the same one that made both existing torture harnesses worth
writing. A subsystem asked whether it is correct answers from the numbers it
used to decide, so the defects that survive are the *self-consistent* ones -
a frame the allocator believed nobody owned while a process ran from it, and a
task class derived from `is_idle` that collapsed KERNEL into NORMAL and stayed
consistent with itself for months. No amount of asserting a subsystem against
itself finds those. A separate model does.

`check-nightly-coverage.py` enforces it: a job declares what it covers with a
`# module: <names>` comment, and the count of uncovered modules may only go
down. Seven of thirteen had nothing when the rule was written.

**Five analysers read the tree in CI, and each was let in on evidence.**
CodeQL (patterns across files), clang's static analyzer (paths through one
function; `scripts/dev/clang-analyze.sh`), Semgrep (C, the Python, the
workflows), Cppcheck (its own parser and value tracking; `cppcheck.sh`) and
clang-tidy (`bugprone-*`, `cert-*`; `clang-tidy.sh`), with OpenSSF Scorecard
for the repository itself. The last two were admitted on a plant in
2026-12-10, and the plant was also what showed clang-tidy's first script
keeping nothing - it compared relative paths with absolute ones and called
133 files clean. clang's found, on
its first run, a function's failure thrown away and its outputs then used; a
planted null dereference is reported. GCC's `-fanalyzer` was tried before any
of them and missed a planted fault, which is why it is not there. What an
analyser reports and is not a defect is written down with its reason
(`clang-analyze-known.txt`, `cppcheck-known.txt`, `clang-tidy-known.txt`,
`.github/codeql/codeql-config.yml`), never just
filtered.

**Two more checks watch the checks**, for the two failure shapes that are
mechanical rather than a matter of judgement. `check-assertions-covered.py`
matches every name the boot gate can put in `reason=` against the sabotage
cases; 115 assertions had 7 cases. `check-counters-produced.py` matches every
reported counter against every `++` in the tree. Both exist because
`VIBEOS_BLK_TIMEOUT` was defined, printed, asserted by the gate and produced by
no driver - green by construction, and found only by reading. The second check
found `rmap_cycles` in the same state on its first run, and the walks it was
declared for turned out to be unbounded.

**When a check you just wrote fires, suspect the check.** Three times in one
session: the scheduler torture reported nine seeds of unfair weighting that
were its own model holding a stale `nice`; the counter check reported
`bc->clock` unproduced because it looked only for a postfix `++`; and a scan
for unbracketed log messages reported forty-nine sites of which most were
correctly bracketed, because it counted an `unlock` in an early-return branch
as ending the critical section. Only the first question - "is the detector
right?" - separates those from real defects, and it is never answered by a
count.

**A test that cannot fail is not a test, and only sabotage tells you which you
have.** The scheduler torture's weighting check asserted exactly the right
property and could not observe it: removing the weight from the charge
entirely, so `nice` stopped mattering at all, was caught on **zero** seeds out
of a hundred and fifty, because it waited for two slots to arrive by chance
with equal charges and different nice. Constructing the comparison instead of
hoping for it took that to 150 of 150. The three picker properties in the same
harness were caught 40 out of 40 - which is what made the fourth's silence
worth chasing rather than dismissing.

**A fixture this project writes can only prove the driver matches the fixture.**
ISO9660's mount read the logical block size at offset 128 of the primary volume
descriptor as a 32-bit little-endian number. That field is a both-endian pair of
*16-bit* numbers - four bytes, two copies of one 16-bit value - so for the 2048
every ISO uses it read 0x00080800 and refused the image. The driver had refused
every ISO ever made, for months.

There was a host test. It mounted, walked a directory, read a file and compared
the bytes, and it passed - because the fixture wrote that field with the same
32-bit helper. The two halves of the test shared one misreading of the format,
and a fixture that shares the code's assumption cannot contradict it. What
found this in one boot was an image built by the host's own `xorriso`: the one
artefact neither side of the test controls.

The comment two lines above the defect warns about the both-endian trap for the
fields that really are 32-bit. The code below it walked into the 16-bit version.

Fifth instance of "right about the outcome, wrong about the mechanism", and the
rule that follows is narrower than the others: for anything with an external
format - a filesystem, an executable, a partition table, a wire protocol - at
least one test must use an artefact produced by somebody else's tool.

**Two counters behind two locks are not one comparison.** The fork audit read
`vibeos_rmap_count(phys)` and `vibeos_frame_owners(phys)` and reported a
disagreement as `rmap_mismatch`. Those live behind different locks, so that is
two samples at two instants, and between them a thread of the parent on another
core can exec, exit, munmap or fork again and move both. The clang Debug job -
the slow build, which is exactly what widens such a window - reported
`rmap_mismatch=1` on a boot whose every other MUSTBEZERO counter was clean while
both Release jobs were green.

The audit now brackets the rmap read with two reads of the owner count and
counts a moved sample as `rmap_audit_torn` instead. Which of the two the CI
failure was is **not yet known**: four local Debug boots reported zero of both,
so the change has been shown not to fire spuriously and nothing more. If the
next Debug run reports torn and no mismatch, it was the detector; if it reports
a mismatch with the owners held still, the defect is real and now says so.


**A task exits standing on its own kernel stack.** The reaper freed that stack
the moment it saw the zombie, and between publishing the zombie and switching
away there are a handful of instructions - which push. So the frame was written
after being poisoned, went back on the freelist, and was handed out again; in
the run this was caught on it became a page table, and a core executed
`0xdead0000dead0000`. From outside: a wedge at `busybox_cat` with cores queued
on the console lock, pointing nowhere near exit.

Publishing the slot last was already being done, deliberately, after an earlier
bug of this family - and it is not enough, because the danger is not the slot.
The stack is parked on the exiting core and freed by that core once it is
provably on another, with a panic if a drain ever finds `rsp` inside the stack
it is about to free.

Three careful readings of the exit path missed it. What named it was the poison
report's `freed_by` tag - **which is the address of a string literal**, the
`__func__` of whoever released the frame. Read out of `.rodata` it says
`hw_free_kstack_pages` outright; read with addr2line, as it was first, it names
whatever function precedes that address and is simply wrong. The detector was
right and was being read wrongly, which is worth remembering next time this
file's own rule about suspecting the detector gets applied too eagerly.

**Three times in one session the thing being protected was not the thing doing
the protecting.** The GPT writer's header-before-array ordering: sabotaged,
caught by nothing - the entry-array CRC is what protects a reader, and the
ordering protects the relationship between the two *copies*. The journal's
flush before the commit record: same, the commit checksum catches it. The log
sink's checksum over the sequence number: it does not stop a stale slot after a
wrap, as the comment claimed - the reader's own comparison does that - it stops
a torn sequence being adopted at attach.

Each time the sabotage came before the claim was written down, so none of them
became folklore. That ordering is the whole technique: **write the sabotage
first, then the sentence it justifies.**

**A struct filled field by field silently gains a hole the day somebody adds a
field.** `vibeos_logsink_dev_t` gained `read_many`; the test helper that built
one by assigning each member was not updated, so that field held whatever was
on the stack. gcc left zero, clang did not, and the host tests segfaulted in CI
on a call through an uninitialised function pointer while every local run was
green. Same shape as `interp_base`. Memset the struct, or write it with a
designated initialiser.

**A test runner that reports the wrong failure hides the right one.** The
Windows job printed `CMake failed, attempting manual GCC fallback` and a wall of
undefined references to every test symbol. CMake had not failed - it linked 119
of 119. The test binary ran, returned non-zero, the script read that as a build
failure, and the fallback compiles a hand-written file list that no longer
matches the project. The undefined references belong to the fallback and they
buried the one line that mattered.

**Ask a refusal who was asking.** `at=argv:pml4_absent_or_not_user` was a stable
signature that stayed open for a whole session, because the reason names a
mechanism and not a situation: it cannot distinguish a kernel task that never
had page tables from a user task whose mapping is missing for one address. One
line carrying the task, whether it is a user task, and its cr3 settled the first
half in a single reproduction. A reason is not a diagnosis.

**The instruments were never locked.** Moving the kernel log and the crash
records into `kernel/diag` (C6) found that neither ring had a lock. `hw_log`
recorded from every core and then asked the ring for "the latest" event to print
- which, with two cores logging, is the other core's: one line printed twice, one
never. The crash ring claimed, filled and advanced its slot in three steps. Two
more instances of "a layer serialised by accident", and the two every other
phase was verified *with*. A log is state with many writers like any other, and
the day it is the evidence is the day it is least trusted to be wrong.

**A sabotage that goes NOT RED is evidence too - read why before tuning it.**
Twice in C6 the answer was not "the test is weak". "The serial sink drops one
line in sixteen" went green because a boot hands that sink about a dozen live
lines and the sixteenth call was a console *replay*, which the `ln=` detector
does not number: a real blind spot, closed with its own check
(`replay_incomplete`) rather than by moving the sabotage until it hit.
"Leave an aborted TCP child in its listener's backlog" went green because no
path ever aborts a queued child: the code is unreachable, and that is written
beside it now. Tuning a sabotage until it fires teaches nothing about either.

**A ring read by index while others write to it shows the wrong events.** The
console's `log` fixed a range of ring indices and re-read them one lock at a
time. Once the ring is full - every boot past 2,048 events - each event another
core logs moves every index by one, and the dump shows a neighbour instead,
silently. Fix the range by sequence number under one lock and fetch by number;
say when one was overwritten.

**A token searched for anywhere in the log is not a check on a line.** The
gate asked whether `"result=OK"` appeared in the serial log to decide whether
the FAT format exercise passed. Later the same day, the log sink started printing
`[IO] LOGSINK result=OK` on every boot, and from then on no format failure could
reach the gate. That lasted seventeen days. A C7 sabotage found it: the exercise
printed `result=FAILED: also on the root` and the boot passed. Read the verdict
off the line that carries it.

**`n += snprintf(buf + n, cap - n, ...)` is an overflow waiting for a long
line.** snprintf returns what it *would* have written, so after one truncation
`n` passes `cap` and `cap - n` wraps to an enormous size_t. Code scanning called
it high severity in a test harness where no line came near its buffer, and it was
right: nothing stopped the next longer one. Append through one bounded helper.


**A memory map is a snapshot, and the loader was handing over the first one.**
The UEFI map was taken before the loader allocated the kernel's segments,
boot_info and INIT.ELF, so all of them were listed as free - and the largest
free region, which becomes the frame pool, contained the kernel. Nothing
allocated the ~40 MiB it took to reach the image, until a load did: the
allocator handed out the page holding the IDT and the timer's interrupt stack,
and every core faulted at a garbage rip inside the timer interrupt. Five guards
in the timer path did not fire, because the CPU faulted on the way *into* it.

What cracked it was arithmetic, not another guard: `frames_allocated` from the
stopped guest's memory, plus the pool base, landed on the frame index of the
kernel's first page exactly. When a machine dies after a fixed amount of
allocation, work out *what is at that address*.

**vvfat is not a disk.** The gate's boot disk was QEMU presenting a host
directory as FAT, and swap - which writes pages into the middle of an existing
file - got slot 0's contents back for every even slot and slot 1's for every odd
one. The boot's swap round trip used one slot and passed every boot for as long
as nothing paged in. The first load that did cost a day in the wrong layers,
because the symptom was processes killed by each other's data. What settled it
was going down one layer at a time with the same question - does it give back
what it was given? - until a raw write and read at one LBA, below everything the
kernel does, still said no. The gate boots a real FAT image now.

**A comment that says something does not exist is a claim about the future.**
futex.c keyed every waiter by process and said why: "there are no shared
mappings in this kernel". True when written; false from L3, and nobody
re-read it when shared mappings arrived. LTP synchronises a parent and child
through a futex on a MAP_SHARED page (its checkpoint), so every test that did
waited out its timeout - and init said, in a comment, that it reaped "an
orphan we adopted" while the kernel had never given it one, so each killed
test's children stayed zombies until fork was EAGAIN for everything after.
Both were found by one LTP run in L2 step 5, neither by reading. When a
capability arrives, grep for the sentences that say it is missing; and a
receiver written for something nobody sends is "configured and consulted by
nobody" from the other side.

**A wrapper that sets three registers passes six.** The native programs'
`sys3` put its arguments in rdi, rsi and rdx and left r10, r8 and r9 holding
whatever the compiler had there - harmless for as long as no call read a
fourth argument. wait4 started filling its rusage (L2 step 5), FUTEX_WAIT
started reading its timeout (step 6), and the two programs that called them
with three arguments broke on the day the kernel became more correct: hello.c
with EFAULT, init by having its service table overwritten - and only under
clang, which happened to keep a pointer in r10, so every local boot was green
and CI's clang Release boots were red. A wrapper passes zero for what it does
not set; a call that gains an argument changes every caller that left it out.

**A rule that stood in for a missing mechanism outlives it.** kill refused a
signal across sessions because, when it was written, there was nothing else to
decide by. Credentials arrived in L2 step 1 and were added "on top of the
session rule" instead of replacing it, and the stand-in stayed a rule Linux
does not have until BusyBox's `timeout`, whose watcher lives in a session of
its own, believed every program it watched had already ended. When the real
mechanism arrives, delete the stand-in, or write down why it stays.

**A mechanism proved alone has not met the others.** Page-out and page-in were
host-tested for weeks. Nobody asked what fork, munmap, teardown or mprotect did
to a page that was on disk, and the answer to all four was "nothing" - found in
the first hour of a load that sent pages there. When something new can happen
to a page table entry, list every operation that walks one.

**A program that talks to itself needs a loopback, and nothing had asked.**
The stack served the host and the boot's programs for a year and never had
127.0.0.1: a SYN to it went to the gateway and the retries ended as
ECONNREFUSED, which reads as a socket defect in whichever call the test was
about. Ten of L5's sixty-four LTP tests failed through that one absence. A
loopback packet waits for the timer's poll rather than being delivered inside
the send, because the sender is half-way through changing the socket the
answer is matched against.

**A sabotage anchor that occurs twice breaks the first occurrence.**
`sabotage.py` replaces once, so "getsockname takes a null length" broke the
same condition in a helper above it and went NOT RED with the test right.
`check-sabotage-anchors.py` counts anchors found more than once in their
target; give such an anchor a line of context.

**A rule that lives in a sentence is rewritten wrong in the next new code.**
M-105 found NtOpenFile asking no permissions; three weeks later W4's rename,
disposition and delete paths asked none either, NtQueryDirectoryFile copied
from a pointer nobody had judged, and no file service asked what its handle
was granted - in two days of new code, every class this file already
described. The review said so: the classes recur. What stopped them recurring
in the Linux layer was never the paragraph but the check (`check-user-access`,
the row's pointer table, `linux_may_*` in one place). So the NT personality
has its own now: every copy goes through `nt_copy_in`/`nt_copy_out` and
`check-nt-user-copy.py` refuses any other; every function that changes the
filesystem asks a credential question or `check-nt-fs-permission.py` fails;
the questions themselves live in `cred.c`, shared by both personalities;
and `nt_file_get` cannot be called without naming the rights a service needs.
When a new personality or layer starts, port the checks before the code.

## Verification that exists

The boot gate (`scripts/qemu-cli-smoke-linux.py`) asserts state, not markers:
DHCP lease non-zero, four cores online, no unexpected fault, a TCP round trip
to a host echo server, the unmodified Linux binary ran, BusyBox dispatched an
applet and did file work, the interactive shell ran, signals were delivered.

It also checks the log it reads everything else from. The first check is
`interleaved_lines`; then every live serial log line carries `ln=0x..` and every
number up to the `[KLOG]` count must be present (`klog_line_missing`), every
console replay must have the lines it announced (`replay_incomplete`), and a line
a sink refused is `klog_line_lost` in the must-be-zero registry. A gate whose
evidence can silently lose lines is asserting on a sample.

It waits for `VIBEOS_SELFTEST_DONE` before driving the kernel CLI, because the
two run concurrently and a slower build used to get its script cut short.

The shell part of the self-test is an interactive BusyBox session since L1
step 7: the console is a terminal, so ash prints its prompt, switches to raw
mode and reads the injected script a key at a time, echoing each itself. In the
serial log a typed command is therefore a run of one-character writes on one
physical line, and a command's output starts on the next.

The corpus (docs/abi/ L1 step 8, L3 step 6): eighteen workloads run by
`/corpus/run.sh` in the guest, compared with `tests/corpus/l1-expected.txt`.
SQLite and Lua - built against musl statically and against glibc dynamically,
with glibc's loader and libraries copied from the host - are staged only if
`scripts/dev/corpus-build.sh` has been run for the build directory; otherwise
the verdict carries `corpus_absent=...`.
LTP tests are run by hand with `scripts/dev/ltp-run.sh`; since L3 step 3 they
run, and L1's 382 are listed in `tests/corpus/ltp-l1.txt`.

The GUI is **not** gated - `screenshot.py` is run by hand.

Static, position-independent and dynamically linked Linux binaries all run and
are all gated. A dynamic one has its interpreter mapped into the same address
space and entered first; `AT_ENTRY` stays the program's own entry, which is how
the interpreter knows where to jump when it is done. The loader lives at
/lib/ld-musl-x86_64.so.1 on the boot volume and is opened at the path PT_INTERP
names. It used to be translated to EFI/BOOT/LDMUSL.SO because FAT could not
hold that name; FAT reads long names since docs/abi/ A4, and the substitution
was deleted rather than generalised, as this paragraph said it should be.

## Tone of the code

Comments explain why, not what. If a line exists because of a specific failure,
the comment says which failure. Several of them are the only record of a bug
that took hours to find.
