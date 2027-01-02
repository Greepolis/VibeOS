# Giano OS — Experimental x86-64 Operating System

[![OpenSSF Best Practices](https://www.bestpractices.dev/projects/18426/badge)](https://www.bestpractices.dev/projects/18426)
[![Giano OS CI](https://github.com/Greepolis/GianoOS/actions/workflows/cmake-multi-platform.yml/badge.svg?branch=main)](https://github.com/Greepolis/GianoOS/actions/workflows/cmake-multi-platform.yml)
[![CodeQL](https://github.com/Greepolis/GianoOS/actions/workflows/codeql.yml/badge.svg?branch=main)](https://github.com/Greepolis/GianoOS/actions/workflows/codeql.yml)
[![Static Analysis](https://github.com/Greepolis/GianoOS/actions/workflows/static-analysis.yml/badge.svg?branch=main)](https://github.com/Greepolis/GianoOS/actions/workflows/static-analysis.yml)
[![License: GPL-3.0-or-later](https://img.shields.io/badge/license-GPL--3.0--or--later-blue)](LICENSE)
[![REUSE status](https://api.reuse.software/badge/github.com/Greepolis/GianoOS)](https://api.reuse.software/info/github.com/Greepolis/GianoOS)
[![SLSA 3](https://slsa.dev/images/gh-badge-level3.svg)](https://github.com/Greepolis/GianoOS/releases)

Giano OS is an open-source operating system built from scratch for **x86-64 PCs**.
It was called VibeOS until December 2026, and the names inside the code still
are.
It boots through **UEFI**, brings up multiple CPU cores (**SMP**), and runs
ELF64 programs in **ring 3** through a Linux-compatible system-call ABI.

The project explores kernel architecture, memory management, preemptive
multitasking, Linux userspace compatibility, filesystems, TCP/IP networking, and
a graphic desktop on top of them.
It can be booted and tested with **QEMU + OVMF**, without physical hardware.

> **Project status:** alpha - the first release, `v0.1.0-alpha.1`, boots to
> a working command line; the graphic desktop came after it and is on `main`. Experimental and actively developed. This is not a
> general-purpose replacement for Linux or Windows; see [What runs today](#what-runs-today)
> for implemented features and [Current Focus](#current-focus) for work in progress.

> [!WARNING]
> **Use it at your own risk.** Giano OS is experimental and comes with no
> warranty of any kind. To the extent the law allows, its authors and
> contributors are not liable for any damage, including lost data and damaged
> hardware. Installing it **erases the whole disk** you choose: try it in a
> virtual machine first, and keep a backup of anything you care about. The full
> terms are sections 15 and 16 of the [LICENSE](LICENSE).

**Key areas:** x86-64 kernel · UEFI boot · SMP · ELF64 · Linux syscall ABI ·
copy-on-write fork · filesystems · TCP/IP · Wayland desktop · Xfce · Windows
programs · QEMU


## What runs today

- **Boot**: a UEFI bootloader hands off to the kernel, which sets up its own
  GDT/IDT, page tables and TSS.
- **SMP**: ACPI/MADT is parsed, the local and I/O APICs are programmed, and the
  application processors are started with INIT-SIPI-SIPI. Every core runs the
  scheduler against a shared run queue.
- **Preemptive multitasking**: per-process address spaces, a private kernel
  stack per task so a task can block inside a syscall, and `fork`, `execve`,
  `wait4` and `exit`.
- **Linux ABI in ring 3**: programs are loaded by a host-tested ELF64 parser and
  entered on a real System V startup stack - `argc`, `argv`, `envp` and an
  auxiliary vector carrying `AT_PHDR`/`AT_PHNUM`/`AT_PHENT`. Thread-local
  storage works: `arch_prctl(ARCH_SET_FS)` writes the MSR and the base is
  restored on every context switch.
- **Unmodified static Linux programs**: a static musl binary and a static
  BusyBox, neither built by this project, run from the root volume. BusyBox
  dispatches on its own name, reads and lists files, and its shell parses
  scripts, searches `PATH`, forks and execs.
- **Copy-on-write fork**: `fork` shares the parent's pages read-only instead of
  copying them, and a write faults and duplicates just that page. The boot
  reports how many were shared and how many copied, a small part of them.
- **Signals**: raised, masked, queued, and delivered on the way back to user
  space with the frame built on the process's own stack below the red zone;
  `rt_sigreturn` restores it. Verified by a program built against a real C
  library, so the handler returns through that library's own trampoline.
- **Pipes**: `pipe2`, `dup`, `dup2`, descriptors inherited across `fork` and
  released on exit, and `SIGPIPE` for a write with no reader. The boot
  self-test runs `ls /usr/bin | wc -l` in BusyBox's shell, and the gate fails
  if the pipeline does not complete.
- **Linux programs, including dynamic ones**: static, position-independent and
  dynamically linked binaries all run - the last of those has its interpreter
  mapped alongside it and entered first, which is what lets ordinary Linux
  software run rather than only specially built software.
- **Storage, with a native root**: the system's root is an ext4 volume on its
  own partition - every program runs from `/usr/bin`, the ESP is mounted at
  `/boot/efi`, `/run` and `/tmp` are tmpfs, and volumes are named by UUID in
  `/etc/giano/mounts`. ext4 is read with every checksum checked and written
  through its own journal (group commit, `fsync` durable, replay at mount),
  proved by a power cut at every write and a nightly torture against the
  host's Linux; the host's `e2fsck` must call the volume clean after every
  boot. A second boot on the same disk must find what the first wrote, and a
  halted machine leaves the volume clean while a cut does not, as `dumpe2fs`
  reads it. FAT is read and written on the ESP; ext2, ISO9660, exFAT and NTFS
  are read, each gated on images the host's own tools built; MBR and GPT
  partition tables.
- **Networking**: a portable TCP/IP stack over virtio-net - ARP, IPv4, ICMP,
  UDP, TCP, DHCP and DNS - verified end to end against a host echo server in
  CI on every push.
- **Threads and synchronisation**: `clone` threads with TLS, futexes (private
  and shared, `futex_waitv`, robust lists), pthreads in musl and glibc, a
  per-process descriptor table shared by its threads.
- **Processes as Linux defines them**: credentials and permission checks,
  process groups and sessions, resource limits, POSIX timers, `signalfd`,
  `timerfd`, `eventfd`, `epoll`, `inotify`, `/proc`, record and OFD locks,
  SysV IPC and POSIX message queues, Unix and INET sockets with descriptor
  passing.
- **Memory**: demand paging with swap and reclaim, shared and file mappings,
  `mremap`, `mlock`, a page cache, guarded kernel stacks.
- **Measured against Linux itself**: LTP's own tests run in the guest, and a
  corpus of eighteen workloads - SQLite and Lua among them, built against musl
  and against glibc - is compared line for line with what the same BusyBox
  prints on Linux.
- **A Windows personality**: an NT system-call layer with our own `ntdll`,
  `kernel32`, `msvcrt` and `advapi32`; Wine's own conformance tests run on
  Giano OS for every implemented area (W1-W8: objects and handles,
  synchronisation, virtual memory and sections, files, threads and APCs and
  exceptions, processes, another process's memory, the registry with hives on
  the volume). A kernel built without the personality holds none of it.
- **Verified boot**: the UEFI loader checks the kernel and `INIT.ELF` against
  an Ed25519 signature before running them, and under Secure Boot refuses
  anything unsigned or changed - gated by booting six tampered variants under
  OVMF with Secure Boot on.
- **Storage drivers**: virtio-blk and AHCI (SATA), so the importable
  VirtualBox and VMware images read their disk too.
- **Shells and a terminal**: pseudo-terminals and job control, a login, and
  three shells - `vsh`, Giano OS's own with its line editor, bash built against
  musl, and Wine's `cmd` through the NT personality - with scripts run by their
  type. FinalCommander, a two-panel file manager, is driven at a
  pseudo-terminal at every boot in both its Linux and its Windows build.
  `Ctrl-C` on the console becomes a real `SIGINT`.
- **The console on the screen**: without a desktop, a framebuffer screen with a
  pointer and a window that mirrors the console.

Everything above is asserted by the boot gate unless it says otherwise: the
console's pixels are checked by hand with `scripts/dev/screenshot.py`, and the
copy-on-write page counts are reported rather than asserted.

## The Desktop

The desktop is Linux's own software, running on Giano OS's kernel through the
interfaces it expects: a minimal DRM/KMS for the screen, evdev for the keyboard
and the mouse, and `/sys` to find them. Everything is drawn in memory; there is
no GPU driver.

- **Wayland, with labwc**: the compositor is built from pinned sources. Windows
  are moved, resized and closed, and a program that dies does not take the
  desktop with it.
- **X11 programs** run through Xwayland.
- **Xfce**: the panel and its menu, the icons, the Thunar file manager, the
  terminal and the settings, from Alpine Linux's packages. Log Out, Restart and
  Shut Down in its menu do what they say.
- **Logging in on the screen**: where a desktop is the system's session, the
  login form is graphic, and a picture is shown while the desktop loads.
- **Sessions**: each user has one, the shell or a desktop. A desktop that fails
  twice leaves its user at the shell, with the reason on the screen.
- **A graphic guided installation**, with the mouse or the keyboard, which asks
  "Desktop" or "Text only" where its medium has Xfce.
- **Windows programs in a window**: our own `user32` and `gdi32` are clients of
  the same compositor. Windows, dialogs, message boxes, buttons, edit controls,
  lists, combo boxes, scroll bars and menus work, and text is copied between them
  and the other programs. They have their own icons and cursors, and
  write with the system's TrueType fonts.

The [nightly job](.github/workflows/nightly.yml) starts labwc, an X11 program, a
Windows program and Xfce, types, clicks, and reads the result back from the
screen. That is too slow for every push, so the boot gate does not cover it.

**Getting it.** Images built from `main` can carry labwc; the shell stays the
default until a user puts `labwc` in `~/.config/giano/session`, or an
administrator in `/etc/giano/session`. **No released image has Xfce yet**: that
waits for its packages' sources to be published beside it. Which desktops are
planned, and how each one is checked, is in
[desktop-environments.md](docs/ui-design/desktop-environments.md).

## Current Focus

The live order is [docs/next-steps.md](docs/next-steps.md); everything still
open is gathered in [docs/open-items.md](docs/open-items.md).

- **Installing it** is done: a guided installation, on the screen with a mouse or
  as text, onto two system slots and a data volume, `giano-update` for the next version beside
  the running one, the way back from one that does not start, and putting the
  system back without touching `/home`. All of it from signed files
  ([f4.md](docs/filesystems/hierarchy/f4.md))
- **The desktop**: Xfce runs from login to logout. What is left is a released
  image that carries it. KDE Plasma and GNOME come later
- **Windows' window system**: `user32` and `gdi32` as clients of the same
  compositor. The planned parts are there; what is left is what real programs
  still miss
  ([windows.md](docs/abi/windows.md), W9)

## Build and Test

### Windows (PowerShell)

```powershell
cmake -S . -B build -DVIBEOS_BUILD_TESTS=ON -DVIBEOS_BUILD_KERNEL_IMAGE=ON
cmake --build build
powershell -ExecutionPolicy Bypass -File scripts\run-tests.ps1 -BuildDir build -Generator Ninja -Profile agent
# Optional OVMF smoke (if QEMU+OVMF firmware are available on host):
powershell -ExecutionPolicy Bypass -File scripts\run-qemu-ovmf.ps1 -BuildDir build -ExpectToken BOOT_OK -Timeout 60 -Strict
```

### Linux/WSL

```bash
cmake -S . -B build -G Ninja -DVIBEOS_BUILD_TESTS=ON -DVIBEOS_BUILD_KERNEL_IMAGE=ON
cmake --build build
ctest --test-dir build --output-on-failure
# Required UEFI smoke gate (boots EFI/BOOT/BOOTX64.EFI from artifacts/efi_root):
./scripts/qemu-smoke-ovmf-linux.sh build "BOOT_OK" 60
# Interactive boot-to-CLI gate:
./scripts/qemu-smoke-cli-linux.sh build 90
# Informational direct-loader probe:
./scripts/qemu-smoke-linux.sh build
```

Notes:
- CI uses required boot gates: host tests + OVMF smoke + boot-to-CLI smoke, while the direct-loader probe is informational. Filesystem-sensitive changes additionally run the targeted Filesystem Runtime Gate.
- The boot-to-CLI gate (`scripts/qemu-cli-smoke-linux.py`) is not a token grep: it boots four vCPUs under pure TCG, asserts state invariants (a non-zero DHCP lease, all cores online, no unexpected fault, no panic) and completes a TCP round trip to a host echo server. It also asserts that the programs did their work: the unmodified Linux binary ran with the right `argv`, BusyBox dispatched an applet and touched files, its interactive shell ran a builtin and exec'd through `PATH`, a pipeline completed, signals were delivered, and the on-screen terminal was not empty. It distinguishes "produced nothing", "went quiet" and "still talking" so a hang is diagnosable from the log alone.
- Beyond the boot gates, CI runs a gcc/clang x Debug/Release matrix, the host suites under AddressSanitizer and UndefinedBehaviorSanitizer, five static analysers (CodeQL, clang's analyzer, Semgrep, Cppcheck, clang-tidy), a libFuzzer harness over the network receive path, and a nightly job that boots repeatedly and fuzzes for longer. Dependabot tracks the actions and the submodules.
- `qemu-system-x86_64 -kernel` has known compatibility limits with ELF64/Multiboot2 images in newer QEMU builds. The direct-loader probe classifies these loader-side incompatibilities separately from real boot regressions.
- Bootloader artifacts use a validated EFI conversion flow (`bootloader.elf` -> `bootloader.efi`) with fail-fast PE32+ and relocation checks.
- OVMF smoke emits structured diagnostics (`qemu-ovmf-summary.txt`) with explicit status reasons, selected boot profile, and last observed boot phase.
- EFI media generation includes `startup.nsh` fallback in `artifacts/efi_root` to make firmware-shell boot path deterministic.
- Boot-to-CLI smoke waits for `BOOT_OK`, verifies `CLI_READY`, sends `help`, `status`, `echo vibeos`, and `halt`, and stores `qemu-cli-summary.txt`.

## Bootable VM Images (VirtualBox / VMware)

After a Linux/WSL image build, generate importable disk/CD images:

```bash
./scripts/make-vm-images-linux.sh build
# or: cmake --build build --target vibeos_vm_images
```

This produces, in `build/artifacts/`:

| File | Use |
| --- | --- |
| `vibeos_esp.img` | Raw FAT16 UEFI EFI System Partition (boots directly in QEMU+OVMF) |
| `giano.vdi` | VirtualBox disk |
| `giano.vmdk` | VMware disk |
| `giano.iso` | UEFI El Torito CD image (needs `xorriso`; the most portable option) |

`giano.ova` is the one to reach for: **VirtualBox** File -> Import Appliance,
**VMware** Workstation/Player File -> Open. It carries its own configuration,
including the setting that matters - Giano OS boots through UEFI and has no
legacy path, so a VM left on default BIOS firmware does not report an error, it
shows a blank window. `giano.vmx` is the same machine for people who prefer to
open a VMware config directly, and the plain `.vdi`/`.vmdk`/`.iso` remain for
anyone wiring up a VM by hand (enable EFI when you do).

The ESP image is built by a self-contained FAT16 writer (`scripts/make_esp_image.py`, no `mtools` required); `.vdi`/`.vmdk` are produced with `qemu-img`. The images are boot-tested under QEMU+OVMF by `scripts/qemu-boot-image-linux.py`, and CI boot-tests the generated `.iso`.

**Importing (UEFI is required — Giano OS has no legacy BIOS boot):**
- **VirtualBox**: New VM → Type *Other/Unknown (64-bit)* → in *Settings → System → Motherboard* tick **Enable EFI**. Then either attach `giano.vdi` as the hard disk, or attach `giano.iso` to the optical drive.
- **VMware**: create a VM with firmware type **UEFI**, then attach `giano.vmdk` as the disk (or `giano.iso` as a CD/DVD).
  There is no network there yet: VMware offers cards this kernel has no driver for.
- The console is on the VM's screen and on the **first serial port** (COM1). The kernel's own messages (`[BOOT]`/`[CLI]`) are on the serial port: enable one in the VM to read them.

## Project Structure

- `boot/`: bootloader and firmware handoff code (UEFI path + helpers)
- [`kernel/`](kernel/README.md): the kernel - the x86-64 layer (`arch`), memory
  (`mm`), tasks (`sched`), filesystems (`fs`), block devices and the terminal
  (`io`), the network (`net`), and the Linux and NT personalities (`abi`)
- [`user/`](user/README.md): the native programs (`prog`), the login, the
  Giano OS shell (`vsh`) and the Windows DLLs (`win`)
- `include/`: public/internal subsystem headers
- [`tests/`](tests/README.md): the host suite, fuzzers, guest programs and the
  corpus compared with Linux
- `scripts/`: building images and booting them; [`scripts/dev/`](scripts/dev/README.md)
  is what a developer runs
- [`tools/`](tools/README.md): programs the build calls (signing, embedding)
- `third_party/`: vendored dependencies, each under its own licence
- `docs/`: architecture specs and progress tracking, published as a site by
  the Pages workflow (its table of contents is generated from the directory, so
  a new document appears without anyone remembering to list it)

Some directories hold host-tested models that nothing on the machine runs; the
README in each says so.

## Development Tools

What to install and what each thing is for - including the tools used to answer
questions rather than to build: [docs/development_tools.md](docs/development_tools.md).

## Star History

<a href="https://www.star-history.com/?repos=greepolis%2Fgianoos&type=date&legend=top-left">
 <picture>
   <source media="(prefers-color-scheme: dark)" srcset="https://api.star-history.com/chart?repos=greepolis/gianoos&type=date&theme=dark&legend=top-left" />
   <source media="(prefers-color-scheme: light)" srcset="https://api.star-history.com/chart?repos=greepolis/gianoos&type=date&legend=top-left" />
   <img alt="Star History Chart" src="https://api.star-history.com/chart?repos=greepolis/gianoos&type=date&legend=top-left" />
 </picture>
</a>

## License

GNU General Public License, version 3 or (at your option) any later version -
see [LICENSE](LICENSE). Releases before this change were published under MIT
and stay so for whoever took them. What is under `third_party/` keeps its own
license: mbedTLS, Apache-2.0, which GPLv3 accepts, and the console's font,
[Spleen](https://github.com/fcambus/spleen) by Frederic Cambus, BSD-2-Clause.

## Progress Tracking

Implementation progress is tracked by macro area:

- [docs/next-steps.md](docs/next-steps.md) - what comes next, in order
- [docs/open-items.md](docs/open-items.md) - every open item, from every
  register
- [docs/filesystems/overview.md](docs/filesystems/overview.md) - the storage stack and the
  filesystems behind it
- [docs/filesystems/hierarchy/](docs/filesystems/hierarchy/README.md) - the
  directory hierarchy and the native root, phase by phase
- [docs/shell/](docs/shell/README.md) - the shells, the terminal and the
  programs at it
- [docs/ui-design/desktop-environments.md](docs/ui-design/desktop-environments.md) -
  the desktops, phase by phase
- [docs/graphics.md](docs/graphics.md) - the framebuffer path, and what no gate
  would catch if it broke
- [docs/process_semantics.md](docs/process_semantics.md) - fork, exec, signals
  and wait, and where matching Linux meant something other than it first looked
- [docs/implementation_progress.md](docs/implementation_progress.md)
- [docs/implementation_progress/bootloader.md](docs/implementation_progress/bootloader.md)
- [docs/implementation_progress/kernel_core.md](docs/implementation_progress/kernel_core.md)
- [docs/implementation_progress/process_scheduler.md](docs/implementation_progress/process_scheduler.md)
- [docs/implementation_progress/memory_manager.md](docs/implementation_progress/memory_manager.md)
- [docs/implementation_progress/interrupt_handling.md](docs/implementation_progress/interrupt_handling.md)
- [docs/implementation_progress/system_call_interface.md](docs/implementation_progress/system_call_interface.md)
- [docs/implementation_progress/ipc_subsystem.md](docs/implementation_progress/ipc_subsystem.md)
- [docs/implementation_progress/driver_framework.md](docs/implementation_progress/driver_framework.md)
- [docs/filesystems/layer.md](docs/filesystems/layer.md)
- [docs/implementation_progress/networking_stack.md](docs/implementation_progress/networking_stack.md)
- [docs/implementation_progress/user_space_interface.md](docs/implementation_progress/user_space_interface.md)
- [docs/implementation_progress/init_system.md](docs/implementation_progress/init_system.md)
- [docs/implementation_progress/linux_compatibility.md](docs/implementation_progress/linux_compatibility.md)
- [docs/implementation_progress/windows_compatibility.md](docs/implementation_progress/windows_compatibility.md)
- [docs/implementation_progress/macos_compatibility.md](docs/implementation_progress/macos_compatibility.md)

## Contributing

See [CONTRIBUTING.md](CONTRIBUTING.md) for contribution workflow and coding standards.
