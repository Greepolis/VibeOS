# Kernel core

| File | What it does |
| --- | --- |
| `kmain.c` | `vibeos_kmain`: checks the boot information, initialises the portable subsystems, prints `BOOT_OK`, starts userland, and shuts the volumes down at the end |
| `elf.c`, `pe.c` | Parsers for program images; both give the loader the same list of segments |
| `log.c` | The ring of events under the kernel log, `kernel/diag/klog.c` |
| `mbz.c` | Counters that must stay zero; the boot gate reads them |
| `random.c` | The random-number generator behind `getrandom` and `/dev/urandom` |
| `policy.c`, `security.c` | **Models**: initialised at boot, and no program's call is judged by them |

Access is decided in `kernel/sched/cred.c` and by the handlers that ask it; see
[docs/security.md](../../docs/security.md). Design: [docs/core](../../docs/core/README.md).
