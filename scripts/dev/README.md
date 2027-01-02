# Development Scripts

Tools for working on Giano OS, as opposed to building or gating it. The gates
live in `scripts/` and in `.github/workflows/`; these are for the loop between
"change something" and "know whether it worked".

| Script | Use |
| --- | --- |
| `check.sh [build\|tests\|smoke\|all] [dir]` | Build, run the host suites, boot. Prints the return code, the count of real warnings, the test verdict, and every ring-3 self-check line the guest produced. |
| `repeat-boot.sh [dir] [n]` | Boot `n` times and report each verdict. |
| `trace-linux-binary.sh <binary> [args]` | Trace a real Linux program with `strace` and list which of its syscalls Giano OS serves, serves in part, or lacks - with the phase that owns each. |
| `corpus-expect.sh [dir] [--check]` | Run `tests/corpus/run-l1.sh` under the host's BusyBox and write what Linux answered to `tests/corpus/l1-expected.txt` - the file the boot gate compares the guest's answers with. `--check` compares instead. Needs SQLite and Lua built (`corpus-build.sh`). |
| `bench.sh <dir>\|--host [boots] [suite ...]` | How long the kernel's ordinary work takes (`tests/bench/bench.c`): seven suites, one boot at a time, three by default, into one file in `<dir>/bench/`. `bench-compare.py <before> <after>` puts two side by side; no time is ever a failure. |
| `bench-vbox.sh <dir> [suite ...]` | The benchmark boot's disk in a VirtualBox machine made for it and deleted after. Over Hyper-V its times are VirtualBox's own (`core_perf_baseline.md` says why). |
| `bench-layers.sh <dir>` | What the portable layers cost by themselves, on the host in seconds (`tests/bench/bench_layers.c`): swap nearly full, memory in pieces, the disk log by its size, exFAT and NTFS, with the commands the device was given. |
| `ltp-run.sh <dir> <test>... \| --list <file>` | Stage LTP tests on the boot volume, thirty-two to a boot, and report each one's verdict; all of them go to `<dir>/ltp-results.txt`. Tests in `tests/corpus/ltp-hangs.txt` are left out and said (`VIBEOS_LTP_HANGS=none` runs them). `ltp-list.py <phase>` writes a phase's list. |
| `corpus-build.sh [dir] [--no-ltp]`, `corpus-measure.sh [dir] [out]`, `corpus-report.py [--check dir]` | Build the third-party corpus (SQLite, Lua, LTP) from pinned sources, measure every workload in `tests/corpus/`, and write `docs/abi/corpus.md`. |
| `catch-hang.py [dir] [attempts]` | Boot until it hangs, then ask the QEMU monitor where every core is, with symbols. |

The table above was the whole list for a long time while the directory grew to
fifty scripts, which is how a tool gets written twice. The rest, by what they
are for:

**Repeating a boot, and keeping the evidence**

| Script | Use |
| --- | --- |
| `hunt-boot.sh <dir> <n> <regex> [--stop]` | Boot until a signature appears; keep every log that matches *and* every boot that failed, under `.boot-evidence/hunt/`. The general form of the one-off hunts, which were deleted once it existed. |
| `boots.sh [dir] [n] [parallel]` | Several boots at once, each with its own image and logs - about two and a half times as many boots a minute. Everything the gate checks except the TCP echo. Exits 1 unless every boot passed, as `repeat-boot.sh` does; `test-runners.py` asks them. |
| `until-wedge.sh [dir] [n]` | Boot until one wedges and print what it said last. |
| `bisect-boot.sh <rev> [n] [dir]` | Build another revision, boot it n times, come back. The baseline a criterion has to be checked against. |
| `ci-apt.sh <package>...` | The apt-get install of every CI job. Gives the runners' mirror four minutes, then asks Ubuntu's archive for what is left. |
| `soak.sh`, `soak-report.py` | The memory soak, and the one definition of whether it passed. |

**When something went wrong**

| Script | Use |
| --- | --- |
| `symbolize.py [dir] < serial.log` | Kernel backtraces to functions and lines, with addr2line. |
| `symbolize-user.sh <binary> <rip> [va] [dirs]` | A ring-3 address named against the guest binary that was running it - every Linux program links at 0x400000, so an address alone names nothing. |
| `wedge-now.sh [out] [dir]` | Ask a guest that is stuck *right now* (under the boot gate in another terminal) what every core is doing, before whatever drives it gives up. |
| `wedge_report.py <sock> <kernel>` | The monitor-side report the gate runs on every wedge; the two above call it. |
| `report-crash.py` | Crashes in a serial log gathered into one issue. |
| `desktop-build.sh <dir>` | labwc, seatd, Xwayland and all the libraries under them, from pinned sources (`desktop-sources.txt`), static against musl. Ten minutes the first time; what is done is not done again. |
| `verify-session.sh`, `verify-desktop.sh` | `giano-session` on the host: which session it picks, and that every failure ends at the shell with a reason. Two seconds. The second builds and runs `compositor-test.py session`, for a sabotage case. |
| `verify-powerd.sh` | `giano-powerd` on the host, over a message bus of its own: what a desktop asks to restart or shut down, and that only the group allowed is heard. Six seconds. |
| `xfce-test.py run <build dir> <desktop> <dir>` | Xfce, from Alpine's packages (`fetch <dir>` gets them), on our labwc: an ordinary user logs in, a terminal opens and runs a command, the session logs out and leaves nothing running, and Shut Down in it turns the machine off. Two minutes. |
| `fetch-alpine-source.py <out> <packages.txt>` | The source of the Alpine packages a release carries: each recipe at the commit its package was built at, and what it names, held to its sums. One that is missing is an error. The release job runs it; about 500 MB. |
| `compositor-test.py built <build dir> <dir>` | Boots that labwc on an image of the test's own: a window on the screen, its client killed, the compositor still there. Two minutes. `x11` does it with a program that speaks X11, through Xwayland; `windows` with a Windows one, which it also types to, clicks, closes and answers. `session` logs in at the keyboard instead: a graphic session, then one that fails and leaves the shell. `fetch` and `run` do the same with Alpine's cage and labwc. |
| `de0-on-linux.py <tree> [dir]` | The boot's screen and input test, the same binary, on an unpacked Linux kernel package. |
| `screenshot.py [dir] [out] [s]` | The screen, since the GUI's pixels are not in any log. |

**Verifiers for `sabotage.py`** (`SABOTAGE_VERIFY=...`; without one it runs the host suite)

| Script | Scores a case by |
| --- | --- |
| `verify-boot.sh [dir]` | Building and booting; prints the gate's own reason. |
| `verify-boot-keep.sh [dir]` | The same, keeping each case's serial log as `.boot-evidence/sab-<n>.log` - the log of a case that went red for the wrong reason is the one to read. |
| `verify-host.sh [dir]` | The host suite and short runs of the memory-manager, GUI and file-lock tortures. |
| `verify-bootloader.sh [dir]` | The loader's host tests alone: the verifier for a sabotage case in `boot/`. |
| `setup-test.py` | The guided installation's questions through a pseudo-terminal, on the host, with files for disks, and as pages on a screen that is a file. Ten seconds. `verify-setup.sh` is the same for a sabotage case. |
| `verify-window.sh` | user32's windows and messages on the host, under the sanitizers: what `cases/user32-window.txt` is judged by; with `screen`, as a client of a compositor of the test's own (`cases/user32-screen.txt`, `user32-input.txt`, `user32-popup.txt`); with `dialog`, its controls and dialogs (`cases/user32-controls.txt`, `user32-dialog.txt`, `user32-mouse.txt`, `user32-scroll.txt`, `user32-edit.txt`, `user32-caret.txt`, `user32-list.txt`, `user32-combo.txt`, `user32-menu.txt`, `user32-menuloop.txt`, `user32-menuwindow.txt`); with `raster` or `gdi`, gdi32's pixels or all of it (`cases/gdi32-*.txt`). Five seconds. |
| `verify-tree-test.py` | `giano-verify` on the host, against a tree signed and then spoiled one thing at a time. Two seconds; `verify-setup.sh verify-tree-test` for a sabotage case. |
| `guided-install-test.py <dir>` | The guided installation answered on the keyboard in QEMU, then a login as the user it made. Needs e2fsprogs in the image (`corpus-build.sh`). Two minutes. |
| `install-boot-test.py <dir>` | Install onto a blank disk in QEMU, boot it, give it a second system that does not work and see the machine come back. Two minutes and a half. `verify-install-boot.sh` is the same for a sabotage case. |
| `update-boot-test.py <dir>` | `giano-update` on an installed disk in QEMU, every write of it recorded and the disk put back together as a power cut would leave it; then the way back to the system before. About six minutes; logs in `<dir>/update-boot-*.log`. `verify-update.sh` is the same for a sabotage case. |
| `reinstall-boot-test.py <dir>` | `giano-reinstall` from the install medium onto a disk whose system was ruined, with the power cut in the middle: the accounts are there, and the data volume is the same byte for byte. Six minutes. `verify-reinstall.sh` is the same for a sabotage case. |
| `slot-boot-test.py <dir> [case ...]` | Boot the loader from an ESP with two systems: one that never comes up, one with files missing or spoiled, a record nobody can read. Twenty seconds; logs in `<dir>/slot-boot-<case>.log`. |
| `secure-boot-test.py <dir> [case ...]` | Boot the loader in a firmware with Secure Boot on: as built, with each signed thing changed, and unsigned. Fifteen seconds; logs in `<dir>/secure-boot-<case>.log`. |
| `verify-host-quick.sh [dir]` | The host suite alone, in a third of the time: the verifier for a sabotage case aimed at a test in it. |
| `verify-fat-mtools.sh [dir]` | mformat makes a FAT volume, the driver works on it, mdir and mcopy say what is there, `fat-fsck.py` says whether it is consistent. Run by `check.sh`; skips without mtools. |
| `fat-fsck.py <image>` | An independent consistency check of a FAT volume - lost and cross-linked clusters, chains against sizes, "..", orphaned long names. The boot gate runs it on the volume the guest left behind. `--dirty` overwrites what follows each directory's end marker. |
| `verify-gui-torture.sh [dir]` | The GUI torture on three seeds, threads included. |
| `clang-analyze.sh [--sarif dir] [file...]` | clang's static analyzer over the portable kernel (two and a half minutes for all of it): paths through a function, where CodeQL reports patterns. Findings read and judged not defects are in `clang-analyze-known.txt`, by file and checker. `sarif-merge.py` makes its per-file reports one for code scanning. |
| `cppcheck.sh [--sarif file] [file...]` | Cppcheck over the same files (about four minutes): its own parser and value tracking, a second opinion rather than a third clang. Known non-defects in `cppcheck-known.txt`. |
| `clang-tidy.sh [--sarif file] [file...]` | clang-tidy's `bugprone-*` and `cert-*` over the same files; `clang-analyzer-*` is `clang-analyze.sh`'s. Checks turned off are listed in the script with their reasons, single findings in `clang-tidy-known.txt`. `findings-to-sarif.py` turns either script's output into SARIF. |
| `verify-host-sanitized.sh` | The CI "clang Debug" job as CI runs it - ASan and UBSan, its own build directory. For what only a sanitizer sees. |

`sabotage.py` refuses to start while a `<source>.sabotage-backup` exists: that
file means an earlier run stopped with a case applied, the source holds the
sabotage, and carrying on would overwrite the only good copy with it.

In a case file a line starting with `#` is a comment, even inside a case. An
anchor or replacement that is a preprocessor line is written `\#define ...`;
the backslash is removed. A case whose anchor comes out empty is refused, by
`sabotage.py` and by `check-sabotage-anchors.py` - it used to run, change
nothing and score NOT RED.

**Other**

`vbox-run.py` and `check-vm-images.py` (the shipped appliance, on VirtualBox and
as an importable file), `mm-torture.sh` (many seeds), `post-finding.sh` and
`make-book-summary.py` (the docs), `make-syscall-table.py` (`docs/abi/syscalls.md`,
every Linux syscall with its state read from the kernel's rows), and the
`check-*.py`/`check-*.sh` family,
which `check.sh` runs and each of which says in its own header what it guards.

## Why each exists

**`repeat-boot.sh`** — one clean boot proves very little. A lost TLS base, two
CPUs running one task, and a console deadlock each reproduced in roughly one
boot out of three. A single green run and a broken kernel look identical.

**`trace-linux-binary.sh`** — this is the method behind every syscall in the
kernel's Linux layer. The set a program needs is a property of its libc and of
what it does, not of the kernel, so it cannot be derived by reasoning about
the kernel. Guessing produces stubs nobody calls sitting next to gaps that
stop everything. Running the binary on Linux under `strace` produces the truth
in one command.

**`catch-hang.py`** — a hung guest has stopped producing serial output, which
is this system's only diagnostic channel. `info registers -a` on the QEMU
monitor dumps every core's state, and resolving each RIP through `nm` turns
"it froze" into a function name. Two intermittent hangs were diagnosed this
way that no amount of added logging would have found, because the stuck code
held the lock the logger needed.

Note that it forces `-accel tcg`. Verifying under KVM while CI runs pure
emulation once produced about twenty clean local runs against a hang CI was
hitting two times in three - local verification and CI must exercise the same
configuration or the local result means nothing.

## Verifying a fix

Green is a claim. Before believing one:

1. Break the thing the test covers and watch it go red. A test that has never
   failed has not been shown to work.
2. Check the effect, not the return code. A syscall reporting a success it did
   not perform is worse than one that fails.
3. If the bug was intermittent, repeat. `repeat-boot.sh` exists for this.

The kernel sources contain several bugs found exactly this way, and at least
one wrong diagnosis that was only caught because the evidence was checked
against the hypothesis rather than the other way round.
