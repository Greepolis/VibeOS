# Subsystem Rewrites: Order and Scope

What is planned, what is deliberately sketched rather than planned, and why.
This file is the history of how the order was decided; **what comes next is in
[next-steps.md](next-steps.md)**, kept current.

The memory manager is being rebuilt to a written plan with layers, invariants,
host tests and sabotage cases. That treatment came from one decision - stopping
to plan before writing code - and it is the only part of this kernel that has
it. Everything else lives in `kernel/arch/x86_64/arch_hw.c`: 8312 lines, 267
static functions, holding the scheduler, syscalls, program loading, pipes,
signals, the network glue, the interrupt controllers and the console, with no
boundary between any of them.

## Order

| # | Subsystem | Plan | Why here |
| --- | --- | --- | --- |
| 1 | Memory manager | [docs/mm/](mm/README.md) | In progress: P0-P3 done, P4 at steps 1-2 |
| 2 | Tasks and scheduling | [docs/sched/](sched/README.md) | Full plan. Where the most expensive defects have been, and P4 step 3 needs its ownership layer |
| 3 | Program loading | [docs/exec/](exec/README.md) | Full plan. **Blocks memory P4 step 3**: execve cannot fault pages in while it copies through a staging buffer |
| 4 | Syscalls and the Linux ABI | [docs/abi/](abi/README.md) | Planned 2026-09-29: every one of the 373 numbers assigned, and the refactor underneath first |
| 5 | Network and pipes | sketched below | Least entangled with memory and lifetime; least urgent |

## After the Linux ABI's L7 (decided 2026-10-12)

L1 to L7 of [docs/abi/](abi/phases.md) are closed. Before L8 (system
administration), in this order:

1. **The Windows system calls** - the second personality, over the same
   `include/vibeos/ksvc.h` every Linux handler reaches the kernel through.
   Planned in [abi/windows.md](abi/windows.md): our own `ntdll`, an object
   manager in the kernel, Wine's conformance tests as the oracle.
2. **The filesystem's hierarchy** - what lives where, from the boot volume to
   `/tmp`, `/proc` and `/dev`, decided rather than accumulated. With it, the
   VFS hands out references to directories and files, not paths (issue #181).
   Since 2026-12-20 a name is changed only where permission was asked (#195)
   and a working directory is the one entered, but both are still paths
   checked against an identity: a rename that rewrites a path while somebody
   copies it is the window left, and the reference is what removes it.
3. **The user interface** - designed, not grown from the boot console.
4. **Security, all of it** - isolation, privilege, sandboxing; L9's
   capabilities, seccomp and Landlock are its Linux-facing part. The NT
   personality's half includes security descriptors for its objects (issue
   #170): a named object is opened by anyone who knows its name, with any
   rights the type has, and NtDuplicateObject grants what it is asked for,
   because there is no DACL to ask.
5. **The applications that manage the system.**
6. **The rest of networking.**
7. **System administration (L8)**, last, once what it administers is defined.
8. **An authenticated boot** (added 2026-11-07, issue #168). The loader's part
   is done (2026-12-20, [security.md](security.md)): the kernel and `INIT.ELF`
   are checked against the build's signature and, under Secure Boot, refused
   without it. What is left: the root partition verified too, a refusal to go
   back to an older signed kernel, and optionally the digests measured into a
   TPM.

Implementation sequencing is refined when a subsystem is next, for the reason
the following section gives. By maintainer request on 2026-10-17, the filesystem
namespace and desktop/UI architecture have been designed ahead of their
implementation slot: see [filesystems/hierarchy/](filesystems/hierarchy/README.md) and
[ui-design/](ui-design/README.md). This is planning-only work; it does not
reorder the active runtime milestones or authorize a format/ABI freeze.

## Test infrastructure, open to contributors (added 2026-11-07)

Three pieces of work that make the existing tests stronger rather than add a
feature. None is tied to a slot in the order above, and each is a good place
to start contributing: the rule that applies (CLAUDE.md, "Every module gets an
intensive test in the nightly") already says what done looks like.

- **Coverage-guided fuzzing of the parsers** (issue #199, done 2026-11-07):
  `fuzz_exec_images` (ELF, PE), `fuzz_ext2_image` (ext2/ext4, the writer
  included) and `fuzz_fs_images` (FAT, exFAT, NTFS, ISO9660, MBR, GPT), seeded
  by `tests/fuzz/make_seed_corpus.py` from what mke2fs, mformat, mkfs.exfat,
  mkntfs, xorriso, sfdisk, sgdisk and real linkers write. Ten minutes a target
  in the nightly; in pull-request CI, two production-source cases each fuzzer
  must catch (`ext4-bitmap-geometry.txt`, `fuzz-gpt-header-size.txt` - the
  second found by the fuzzer itself from sgdisk's image).
- **Deterministic concurrency torture for object lifetimes and user mappings**
  (issue #200): the races of 2026-11-06 - a slot reused between a lookup and
  its use, a reference dropped under the wrong lock - reproduced on purpose
  under a seeded scheduler on the host, rather than waited for at boot.
- **The uncovered-module debt in the nightly** (issue #201):
  `check-nightly-coverage.py` counts the modules no nightly job exercises
  intensively, and that count may only go down. Each module taken off it is
  a job that is long, randomised and checked against something other than
  the code under test.

## Why 4 and 5 are sketched and not planned

A plan written for work that starts in a month is a prediction, not a design.
The memory plan has already been corrected twice at contact with reality - the
ownership bit it specified was already taken by `PTE_COW`, and its completion
criterion measured a pre-existing flakiness rather than the phase. Both were
found by executing, not by planning harder.

So the two furthest subsystems get their objective, their invariants and their
boundaries recorded now, while the knowledge is fresh, and the phase-level
detail when they are next.

### 4. Syscalls and the Linux ABI

Planned in full on 2026-09-29 - [docs/abi/](abi/README.md). The objective and
invariants below are carried into it unchanged; they are kept here as the
sketch it started from.

**Objective.** One dispatch table, one place that validates arguments, and a
translation layer that says what it does not implement.

**Invariants worth writing down now**

1. Every syscall argument that names user memory is validated in one place, and
   the reason for a refusal is reported (`hw_user_range_why` exists for this).
2. An `int` argument arrives zero-extended; comparisons happen through
   `VIBEOS_ARG_INT` and never against all 64 bits. This has bitten and is
   recorded in CLAUDE.md.
3. A `sigset_t` is converted at the boundary and nowhere else.
4. An unimplemented syscall is refused and counted, never silently succeeded.
5. A wait status carries the signal in the low seven bits and the exit code in
   the high byte - and every producer and consumer agrees.

**Boundaries.** Dispatch and validation are portable; the register ABI and the
`syscall` entry are not.

### 5. Network and pipes

**Objective.** The receive path stops being reachable from two contexts without
a stated rule.

**Invariants worth writing down now**

1. The stack is entered from syscalls and from the timer interrupt; exactly one
   lock covers both, and nothing slow happens under it.
2. A pipe's end count is a refcount, not a flag: a descriptor can be duplicated
   and inherited, and end-of-file depends on getting that right.
3. Buffers handed to the device are owned by exactly one side at a time.

## The rule that applies to all of them

**Check a criterion against the baseline before using it to judge a change.**
Written here because it cost two days on the memory manager: a phase was
declared unfinished for a day and a half against a boot count that no revision
of this project has ever met.

## Closed: the second syscall layer (deferred 2026-09-02, deleted in C3)

Settled by the core plan's C3: `kernel/core/syscall.c` was deleted and its
vocabulary with it (2026-09-20); what remains of the question -
`kernel/proc/process.c` - is recorded in `scripts/dev/cases/core-dispatcher.txt`.
The text below is the deferral as it was written.

`kernel/core/syscall.c` and `kernel/proc/process.c` are a
complete syscall dispatcher and process table that **nothing in ring 3 reaches**.
The real path is `vibeos_x86_64_syscall_entry`, wired through MSR_LSTAR
into the `hw_sys_*` functions in `arch_hw.c`; the portable
dispatcher is called only from `user/lib/user_api.c`, which nothing else
in `user/` uses, and from the host tests.

An external review found three real defects in it, all latent for that reason:

- `vibeos_thread_create` takes a raw pid with no caller/target
  relationship check, unlike `PROCESS_TERMINATE` beside it - a thread
  created that way inherits the target process's security token.
- `vibeos_proc_terminate` marks a slot TERMINATED and never clears
  `in_use`, so after 32 process creations every further one fails
  permanently.
- The caller id used for every privilege check comes from
  `frame->arg2`, supplied by the caller: passing 0 impersonates the
  kernel.

**Deferred until the memory-manager plan is finished, deliberately.** The
question is not "are these bugs" - they are - but whether that layer should
exist at all, and that depends on what the memory manager ends up exposing.
Deciding now means deciding with less information than we will have in two
phases.

The risk of deferring is bounded and worth stating plainly: none of it is
reachable from ring 3 today, so this is a decision about architecture rather
than an open hole. The risk of *not writing the deferral down* is the real one -
a month from now this is simply code that is there, and nobody remembers it was
a choice.

**When it is taken, the options are:** remove it, wire it and fix it first, or
keep it as the host-tested model it currently is with a comment saying so. What
must not happen is that it becomes reachable before the three defects above are
fixed.

## The rebrand (2026-12-29)

VibeOS became **Giano OS**, decided 2026-12-23, named 2026-12-24 and done before
the installer so that no disk is installed under the old name. Giano is Janus,
the god with two faces and of doors: one system, Linux's programs and Windows'.
No operating system of that name was found; the trademark registers have not
been checked.

- **Changed**: everything printed, `uname` and `/etc/os-release`, `/etc/giano`,
  `/usr/lib/giano`, `/proc/giano`, the volume labels, the boot files
  (`GIANOKR.ELF`, `GIANO.SIG`), the images, the documentation, and the
  repository, `Greepolis/GianoOS` since the same day. GitHub redirects the old
  address; the documentation site's old one is gone.
- **Kept**: the `vibeos_` identifiers, `include/vibeos/` and the build targets,
  which nobody using the system sees.
- **Not compatible**: a disk or an image made under the old name.

With it the command line got its new look, done the same day: a font, two
themes and a banner at login ([s2.md](shell/s2.md)); a prompt in fields, colours
while typing, suggestions, a menu for Tab, the nearest command to one mistyped,
and `help` ([s4.md](shell/s4.md)).
