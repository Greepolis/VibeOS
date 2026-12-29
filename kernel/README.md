# Kernel

The privileged half of Giano OS. Portable code, tested on the host, sits in the
directories below; what touches the machine is in `arch/x86_64/`.

| Directory | What is in it |
| --- | --- |
| `abi/` | The system-call personalities, Linux and NT, and the open-file layer they share ([docs/abi](../docs/abi/README.md)) |
| `arch/` | x86-64: boot entry, traps, drivers, the context switch |
| `core/` | `vibeos_kmain`, the ELF and PE parsers, random numbers, must-be-zero counters |
| `diag/` | The kernel log and the crash records |
| `exec/` | `#!` scripts and the counters of program loading ([docs/exec](../docs/exec)) |
| `fs/` | The VFS and the filesystem drivers ([docs/filesystems](../docs/filesystems)) |
| `io/` | The block layer, partition tables, the terminal, the log sink ([docs/io](../docs/io)) |
| `ipc/` | Pipes, and the native IPC model |
| `mm/` | The memory manager ([docs/mm](../docs/mm/README.md)) |
| `net/` | The TCP/IP stack (`inet.c`) and a firewall policy nothing calls yet |
| `object/` | The handle-table model |
| `proc/` | The portable process-table model |
| `sched/` | Task states, the picker, credentials, process timers ([docs/sched](../docs/sched/README.md)) |
| `time/` | The portable timer model |
| `txn/` | A write-ahead journal ([docs/io](../docs/io)) |

Some files are **models**: `kmain` initialises them or only the host tests call
them, and no running program depends on them. The README of their directory
says which.
