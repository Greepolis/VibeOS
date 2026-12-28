# The first performance measurement this kernel has ever had

C0 of the core plan. Before this there was no benchmark, no timing, no budget
and no regression gate, so every statement anyone could make about this
kernel's speed — including a reassuring one — was invented.

The refactor adds indirect calls to the syscall, fault and switch paths. Without
a baseline it could not have been shown *not* to have cost anything, in either
direction, since an unmeasured reassurance is worth exactly what an unmeasured
alarm is.

## What is measured

Three hot paths, instrumented at one site each:

| Path | Where | What |
|---|---|---|
| syscall | `vibeos_x86_64_syscall_dispatch` | count, total cycles, **minimum** |
| page fault | the vector-14 call site in `vibeos_x86_64_isr_handler` | count, total cycles, **minimum** |
| context switch | `hw_task_load_cpu_state` | count only |

The syscall is timed at the *dispatch* rather than inside the handler, because
what the refactor changes is the classify/marshal step an ABI translator adds —
timing only the handler would miss precisely the thing being introduced.

The fault is timed at the call site rather than inside `hw_handle_cow_fault`,
which has five returns: at the call site the measurement is one pair of reads
and cannot miss an exit path. Only *resolved* faults are counted; an unresolved
one ends in a kill or a panic, and folding those in would make the number drift
with how often the machine crashed.

The switch is counted and not timed. That function *is* the switch — it ends by
installing `cr3` and returning into the next task — so there is no second point
at which to stop a clock.

## Two things the first measurements corrected

**The mean is not a baseline.** The first boot read **46 million cycles per
syscall**. That is not dispatch cost: a syscall that blocks is timed across the
block, so the number was reporting how long `waitpid` waited. It would have
moved with anything that changed scheduling — the opposite of what a performance
ratchet is for.

The **minimum** replaced it. A blocked task cannot lower a minimum, and an added
lookup or lock on the path raises it. The syscall minimum is around **600
cycles**, against a mean sixty thousand times larger.

**The counts are not deterministic.** They were going to be described as such,
and ratcheted on that basis, on the reasoning that the same boot does the same
work. Six boots:

| boot | syscalls | syscall min | faults | fault min | switches |
|---:|---:|---:|---:|---:|---:|
| 1 | 1416 | — | 396 | — | 516 |
| 2 | 1381 | 728 | 378 | 807,972 | 497 |
| 3 | 1383 | 517 | 366 | 736,387 | 461 |
| 4 | 1370 | 627 | 353 | 799,208 | 458 |
| 5 | 1352 | 602 | 335 | 622,106 | 426 |
| 6 | 1370 | 623 | 369 | 595,414 | 453 |

Syscalls move 4.7% across the range, faults 18%, switches 21%, and the syscall
minimum itself 41%. Nothing here can carry a tight ratchet, and a threshold
written from the first sample would have been wrong.

This is the memory manager's P2 mistake caught from the other side: that phase
was judged for a day and a half against "48 boots with no failure", a criterion
measured against a background nobody had characterised. Taking the second
measurement *before* writing the criterion is what this project's own rule asks
for, and it is the only reason the false claim did not ship.

## The trend that was not one

Worth recording in full, because it happened while this file was being written.

After five boots the counts were decreasing monotonically — 1416, 1381, 1383,
1370, 1352, and faults 396, 378, 366, 353, 335. A monotone run of five is not
what scatter looks like, and this file said so: it named a suspect
(`qemu-cli-logdisk.img`, the one piece of state I5b deliberately keeps across
boots, whose attach scan grows with it) and called for a five-boot sweep with
the image deleted to settle it.

The sixth boot went back up. Faults 335 → 369, switches 426 → 453.

So it was scatter, and the paragraph explaining it was a mechanism invented to
fit five points. Nothing was wrong with the reasoning except that it started.
The rule this project already has for detectors — *the first question is whether
the detector is right, and it is never answered by a count* — applies to a
baseline reading its own numbers, and five samples on a machine with 20% spread
is a count.

The log disk remains a reasonable thing to test for drift. It is no longer
evidence of any.

## What is gated

Only that the counts are non-zero.

That is deliberately weak and it is the assertion this project keeps needing.
`VIBEOS_BLK_TIMEOUT` was defined, printed, asserted by the gate and produced by
no driver. A disk-interrupt counter read zero for an hour because its dispatcher
hook had never been added, and sent four measurements in the wrong direction.
**A counter nothing increments and a counter reporting nothing happening are
indistinguishable**, so before any of these numbers can be reasoned about,
something has to establish that they can move at all.

Also gated: cycles accumulated without events, or events without cycles — half a
pair is worse than neither, because a mean built from one of the two reads looks
like a measurement.

The ratchet is deliberately *not* here. It needs a characterised spread, and the
six boots above are the start of collecting one rather than the end.

## Cost of the instrumentation

Two `rdtsc` and one atomic add per event; the minimum uses a compare-exchange
loop, which by construction cannot spin, since each retry means the value
strictly decreased. Under TCG that is far below the cost of the event being
measured.

One boot in the sweep reported `stress_run_did_not_finish` before the minimum
tracking was added, and the boot before it had passed. Two boots decide nothing
on a machine with a known intermittent failure, and the four boots since have
all passed with the instrumentation in — so it is not attributed to the
instrumentation, and it is not attributed to anything else either.

## What this says about the next phases

`architecture.md` states that registration must be resolved once and not per
call, and that an indirect call may not be added to the three hot paths without
a measurement showing what it cost. That measurement now exists, and its first
lesson is about its own limits: on this machine, under TCG, the noise floor is
wide enough that a seam adding a handful of cycles will not be visible. What
*will* be visible is a lock or a per-call lookup, which is the failure the rule
was written for.

The fault minimum is around **700,000 cycles**, which is large. The copy-on-write
fault sends a TLB shootdown IPI and waits for the acknowledgements, so most of
that is likely the round trip. Likely, not measured — under TCG the emulated cost
of an IPI bears no fixed relation to a real one, and this project has a rule
against reasoning about a number like that without a second source.

## Startup time, measured (2026-12-04/05)

Time to `kernel_cli_ready`, gcc Release, TCG, one boot at a time. Three boots
in parallel (`boots.sh ... 3`) add about thirty seconds each and are not
comparable with these.

| What | Before | After | Where |
|---|---|---|---|
| ext4 read a whole block in one cache call | ~150 s | ~100 s | 402a37a3 |
| on-screen copy of the log turned off (experiment) | ~100 s | 103.7 / 111.0 s | not kept |
| COM1's 16-byte FIFO, one status read per 16 bytes (#131) | ~100 s | 104.7 / 103.8 s | kept |
| teardown's `vibeos_rmap_forget_root` | 0.27 % of the boot's cycles | | #136 |

The console is not where startup time goes under QEMU: removing the status
read altogether loses bytes (two boots of two without BOOT_OK), and spending it
once per sixteen bytes changes nothing measurable. The FIFO is kept because it
is what the hardware is for and costs nothing; `cases/serial-fifo.txt` shows the
gate notices a FIFO assumed deeper than it is. What did cost time was the ext4
reader taking a block eight sectors at a time, and every dynamic glibc program
paying it for its 2 MiB libc.

Teardown no longer visits every frame (#136): each holder is also on its
address space's own list, found through a 256-slot table of roots, and
`vibeos_rmap_forget_root` removes those and nothing else. A root that found the
table full has its holders counted in `g_unindexed`, and while any are, the old
walk over every frame runs as well (`forget_scans`). The node grew from 24 to
40 bytes, and the pool is sized from `vibeos_rmap_node_bytes()` so a frame still
gets two. `cases/mm-rmap-root-list.txt` goes red three ways; the second needed a
test of its own (`test_forget_root_after_remove`) before it did.

A disk wait halts only on the core the completion is routed to (2026-12-05).
virtio-blk's interrupt goes to APIC id 0 alone, so a request from any other
core that waited with `hlt` slept until that core's own timer tick - up to
10 ms at 100 Hz - for a transfer QEMU had long finished. The swap load showed
it: 4,105 page writes at about 5 M cycles (1.6 ms) each. With the others
pausing instead, SVC_RECL went from 17.5 s to 12.2 s and the CLI from 112 s to
101 s (one boot each). Not gated: a sabotage of it makes the boot slower, not
wrong. Moving the disk images off /mnt/c onto WSL's own filesystem was tried
the same day and changed nothing (106 s).

**Profile of FinalCommander and the glibc corpus (2026-12-05).** Time from one
program's exec to the next, summed by program (`.boot-evidence/profile-ab`,
`profile-fcmd-corpus`). The 141 s boot that started this was the host: an A/B
of the scheduler fix alternated with its parent measured 103 and 95 s against
108 and 117 s, and Linux fcmd at 5.7 s against 13-22 s - M-162's starvation, in
an ordinary boot. BusyBox is the largest bucket, 35 s over 181 runs; then
SVC_RECL (12-18 s, by design), the two FinalCommanders, and the corpus at about
12 s, where each glibc program costs 1-1.5 s more than its musl twin.

**A moved image's pages are left to the fault.** Every Windows program is
moved - the user window starts at 0x8000000000 and a PE32+ asks for
0x140000000 - and the mapper filled and relocated every page of it at exec:
2.1-3.6 s before fcmd.exe started, for 6,397 pages of which a boot touches
1,073. They are DEMAND regions now (`backing_offset` = `HW_IMAGE_RVA_TAG` |
rva, positional, so a split keeps it), filled by the personality's
`fill_image_page` from a cache of placements keyed by file and base, rebuilt
from the file when evicted (`pe_rec_rebuilt`). fcmd.exe's exec went from 2.1 s
to 0.1 s and its whole run from 6.4 to 5.3 s. Gated by
`exec_image_pages_not_deferred`; `exec-pe-lazy.txt` 2/2 red.

**What an exec costs, and what the boot is doing (2026-12-05).** Measured with
rdtsc wrappers (temporary, `.boot-evidence/exec-prof/prof_tmp.c`) over a whole
boot: building an image 7.1 ms an exec (256 of them, 1.8 s), mapping it 5.1 ms,
tearing an address space down 2.4 ms (1,111, 2.7 s), a fork's copy 1.2 ms
(862, 1.0 s), page faults 1.8 s for 34,548. About 7 s of kernel time in a 96 s
boot: the exec's fixed cost is not where the time goes. A BusyBox command
averages 190 ms and the kernel spends about 15 of it.

Every timer tick classified by what its core was running, between 15 s and
94 s of the boot: idle 41.8 %, **asleep in a wait 52.4 %**, user 4.2 %,
kernel 1.6 %. About 17 CPU-seconds of work in 79 seconds of wall time - the
machine is latency-bound, not CPU-bound. The serial log's timestamps cannot
show this below 50 ms (the gate reads every 0.05 s, so gaps cluster at 50-60 ms
by construction). What the waits are waiting for - a wake that only comes on
the next tick, a test's own sleep, the host - is the next measurement.

**The waits are long, not late (2026-12-06).** Per wait site, the asleep
core-time is nanosleep 32.6 s, poll 25, the NT waits 13.7, futex 9.6, pipe
reads 8.9, wait-for-child 5.9, the pty master 4.4. Calls are about equal to
ticks there, which was first read as "every wait costs a tick because its wake
is only seen on the next interrupt". It means the opposite: those are waits
that last many ticks and look again once a tick. Tried anyway - an IPI (vector
0xFD, a bare EOI) to every core parked in a wait or idle, sent from
`ks_wake_waiters`, BLOCKED to READY, ZOMBIE and every signal: 91,000 kicks a
boot and CLI_READY at 101.4 s, inside the 95-103 s of the boots before it. Not
committed; the diff and both logs are in `.boot-evidence/wake-kick`. (Kicking
on every READY, preemption included, was 163,000 kicks and 102.5 s.)

What the 100 s is, by shell command (the timed log, one boot): the BusyBox
session 38 s - of which the L4/L5 programs about 8 s, mostly their own
`sleep 1`s, and the corpus 20 s, where `bb-timeout`, `bb-kill-wait` and
`sysvipc` are each 2.3-2.8 s of mostly deliberate sleeping - then SVC_RECL
19 s, the two FinalCommanders 5.9 and 5.3 s, VSHJOBS 5.9, SIGNAL 5.3, LOGINT
4.6, cmdcheck 3.2, THREADS 2.9. Every one of those is a test that waits on a
clock by design. Getting under 60 s is a question of what the tests wait for,
not of how the kernel wakes.

**What the tests wait for, side by side (2026-12-06).** The self-test now
starts what only waits on its own clock together: SIGNAL, login, vsh's job
control and both FinalCommanders from `tests/selftest/pty-group.sh` (FCMDT ends
its verdict with the build it drove, and the gate reads it by that,
`fcmd-verdict-tag.txt` red); L4's and L5's programs in the background while the
corpus runs; and the corpus's thirty workloads six at a time, each in its own
directory, answers printed afterwards in listed order - Linux's output is
unchanged. Readiness sleeps went from 1 s to 0.5. Six boots, all green:
CLI_READY at 64.6-73.0 s against about 100 s before.

Three things that did not work, and why. All thirty workloads at once ran the
guest out of its 64 task slots (`can't fork`, the corpus never finished, and
224 frames were left in /tmp). Eight at a time measured 88 s with pauses of
7-15 s inside the corpus, one boot, not explained. THREADS in the group took
15 s instead of 3 - its race rounds are what contend - so it runs alone.

What remains on the path, per boot: the BusyBox session 22-27 s (the corpus
about 10 of it), SVC_RECL 14-16 s, the group 10-11 s, cmdcheck 3-4, THREADS 3.

## Repeatable benchmarks (issue #85, 2026-12-27)

`tests/bench/bench.c` is an ordinary static Linux program, so the same binary
measures this kernel and Linux. Seven suites: `sched`, `vm`, `tmpfs`, `root`,
`fat`, `net`, `event`. Each measurement warms up, takes up to 400 samples, checks
the result of every operation and prints the median, p95 and p99. It times with
the processor's counter, since the clock here moves ten milliseconds at a time.

`scripts/dev/bench.sh <build> [boots] [suite ...]` runs it in the guest, one boot
at a time, and `--host` on the host's Linux. A series is one file whose first
line says what it was measured on. `bench-compare.py <before> <after>` refuses
two series made on different things, and calls a difference one only from three
runs of each. No time fails anything, and no gate runs it.

What the first run found, on one boot under TCG with four cores:

- A futex handed from one thread to another took 13.4 ms, and a pipe 0.15. A
  task made ready was told to nobody: it waited for an idle core's next tick.
  `hw_task_set_state` tells one now (`hw_ready_note`), and the futex takes 6 us.
  The gate asks that it happens (`no_idle_core_was_told`,
  `sched-ready-wake-boot.txt`).
- That wake turned a wedge seen once in weeks into one boot in three, and so
  found its cause: a core let go of a task before leaving its page tables
  (H-054, fixed).
- A packet to this machine itself waited for the next tick: 11 ms a datagram,
  20 ms a TCP round trip. The call that sends it delivers it now: 14 and 29 us.
- Looking a name up on the ext4 root took 1.3 ms, and listing 300 names with
  their inodes 577, against 0.02 and 1.8 on tmpfs: every entry passed read a
  whole sector again, and a path was searched from the root for each component.
  Now 0.2 to 0.4 ms, and 245 ms.
- A pipe's round trip beside sixteen sleeping processes took over 4.6 ms one
  time in twenty, and beside sixteen polls over 11.9. A core stood in hlt for a
  waiter to the end of the tick with the task the event was for ready beside it;
  it runs that one now (M-346): 0.25 and 2.6 ms. Every event still lets every
  held poll look once (M-272).

### What the kernel waits for (2026-12-28)

`/proc/vibeos/counters` (`kernel/diag/latency.c`) is a `name value` a line, for
root and everybody. A time is three lines: how many, how long together and the
longest, in nanoseconds since the boot.

| Lines | What is timed |
|---|---|
| `wait_sched`, `wait_mm`, `wait_net`, `wait_spin` | the scheduler's, the frames', the network's lock, and every other spin lock |
| `wait_disk`, `wait_mount`, `wait_long` | a block cache's lock, a mount's, and exec's |
| `hold_net`, `hold_disk` | how long the network's is held, and a task's block-cache locks from its first to its last |
| `shootdown_1` to `shootdown_4` | telling that many other cores (four or more) to forget a translation, until all have |
| `block_hits`, `block_misses`, `page_hits`, `page_misses` | the block caches', and the page cache's |
| `log_serial`, `log_disk`, `log_attach` | one log line to the serial port and the screen, one to the log disk, and finding that log's end at boot |
| `screen_scroll` | moving the text console up |
| `boot_lease`, `boot_keyboard` | what the boot stood waiting for an address, and for the keyboard's interrupt |

A wait is counted only when the lock was taken. The benchmarks print what moved
during each measurement on a `BENCH_COUNT` line, and `bench-compare.py` shows it
under the times. The boot prints the lot on its `[LAT]` line, and the gate fails
if nothing feeds them (`latency_not_counted`, `latency-boot.txt`).

The suites also measure now: a file grown in pieces beside another, `statfs`, a
write beside inotify's watches, a descriptor's price with 200 open, and an epoll
watched through another.

What the first run with them says, one boot under TCG with four cores:

- Telling two other cores costs 35 us, and three 51: an `mprotect` pair takes
  70 us beside threads and 9 without.
- Listing 300 names on ext4 takes 99 ms and 11,000 blocks found in the cache:
  it is lookups in memory, not the disk. On FAT, 20 ms and 9,700.
  Three causes, fixed (M-353): the block's checksum was computed a bit at a
  time at each lookup, entries were read a byte at a time, and the boot disk's
  cache held 64 sectors. Now 51 ms on ext4, and a `stat` among 300 takes 0.14 ms
  where it took 0.28.
- The network's lock is hardly waited for: 34 times in a TCP bulk run.
- Beside sixteen polls a pipe's round trip is 2.0 ms, and the scheduler's lock
  was waited for 14,149 times, 77 us each: every event lets every held poll look
  (M-272).
- Over a whole boot the mounts' locks cost the most, 2.7 s in 6,161 waits.

Not covered here: the boot and the log's own cost, exFAT and NTFS, swap nearly
full and frames in pieces - the next section has them.

### The layers by themselves (2026-12-28)

`scripts/dev/bench-layers.sh <build>` measures on the host, in seconds, what a
boot cannot be put in on purpose (`tests/bench/bench_layers.c`). Its times are
the host's and not TCG's; the commands the device is given are the same anywhere.
What it said:

- The last free slot of 1 GiB of swap took 1.2 ms to find, now 4 us (M-355).
- Two contiguous frames of 128 MiB took 58 us, and 46 with every other frame
  taken; now 0.4, and 24 when the search has to pass all of it (M-356).
- A released frame costs 0.1 us more to hand out than one never used: the probes
  for the free-page poison.
- A page found in the page cache takes 16 ns with an eighth of the table held
  and 33 with four fifths. The timers' part of a tick is 2 ns with none armed
  and 0.1 us with one or 128.
- Finding the end of the disk log takes 64 commands a MiB. A line is one.
- exFAT and NTFS read 64 KiB in order as sixteen commands, one a cluster of
  4 KiB, in one run or in 64. A random 4 KiB in exFAT walks the chain from the
  file's start: 11 us in the middle of 4 MiB, against 0.5 in order.
- A name in an NTFS directory of 200 costs what one of two does: 0.7 us.

And from the counters of one boot of the gate, under TCG: a log line costs 4 ms
on the serial port (64 of them, a quarter of a second) and 1 ms on the log disk,
whose end took 21 ms to find; the address came in 4.6 ms and the keyboard's
interrupt in 0.4. The text console did not scroll: the desktop was up by then.
On a network where nobody answers, the boot waits a tenth of a second for an
address and goes on; the keyboard's wait has the same bound (`kbd_probe`).

### In VirtualBox (2026-12-28)

`scripts/dev/bench-vbox.sh <build> [suite ...]` boots the disk of a benchmark
boot in a VirtualBox machine of its own. It was written to have times from the
processor and not from an emulator, and it does not give them where WSL is: with
Hyper-V on, VirtualBox runs on Hyper-V's interface, and whatever leaves the
guest costs tens of microseconds. A system call takes 21 us there and 1.4 under
TCG, a page made on first touch 438 us against 21, a fork and its end 43 ms
against 3. So these numbers compare VirtualBox with itself, and TCG's stay the
baseline.

VirtualBox there also stops firing every timer while one processor spins in a
program that makes no call: its virtual clock stood 45 seconds behind and the
guest with it, until something read a processor's registers. Three boots of
three stopped that way in the signal tests, which looked like a wedge of ours;
the local timers were armed and overdue in VirtualBox's own list
(`debugvm <vm> info activetimers`). The script reads a register when the serial
log falls silent.
