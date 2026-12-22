# Architecture layer

One architecture, `x86_64/`. The rest of the kernel does not include it: a
personality reaches the machine through `include/vibeos/ksvc.h`, and the
portable layers through functions registered at boot.

| Files in `x86_64/` | What they do |
| --- | --- |
| `entry.s`, `ap_boot.S`, `isr.S`, `uaccess.S`, `kernel.ld` | Entry, the other cores' trampoline, interrupt stubs, fault-safe user copies, the link map |
| `arch_hw.c` | Descriptor tables, exceptions, system-call entry, what has not moved to a file of its own |
| `apic.c`, `smp.c` | ACPI, the local and IO APIC, waking the other cores |
| `mm_bridge.c` | The memory manager meets the page tables and the firmware's map |
| `task_switch.c`, `task_life.c` | The context switch; creating, signalling and ending tasks |
| `userland.c`, `io_bringup.c`, `net_bringup.c` | Starting programs, disks and mounts, the network |
| `ksvc.c` | The kernel services a personality may ask for |
| `personality.c`, `nt_glue.c`, `pe_load.c` | How NT is attached, and how a PE program is loaded |
| `pci.c`, `ahci.c`, `virtio_blk.c`, `virtio_net.c`, `blk.c`, `loopdev.c` | PCI and the disk and network drivers |
| `keyboard.c`, `mouse.c`, `fb.c`, `serial.c`, `rtc.c` | Input, the framebuffer console, the serial port, the clock |
| `diagnostics.c` | Panics, backtraces and lock reports |
| `idt.c`, `trap.c`, `boot_stub.c` | Host-testable models of the tables above; `trap.c` also classifies real faults |

Rules that were expensive to learn - the two user windows, what a page-table
entry's own bits mean - are in [CLAUDE.md](../../CLAUDE.md).
