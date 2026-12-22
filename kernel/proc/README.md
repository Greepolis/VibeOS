# Process model

`process.c` is the portable process table, a **model**: `kmain` initialises it
and no system call reaches it - `scripts/dev/check-reachable.py` fails if the
architecture layer, the loader or user space ever names it.

The tasks that run are in `kernel/arch/x86_64/task_life.c` and `task_switch.c`,
under the rules of `kernel/sched/`. How processes behave:
[docs/process_semantics.md](../../docs/process_semantics.md).
