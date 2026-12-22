# Tasks and scheduling

The decisions about tasks, as portable functions the host tests can torture.
The context switch that acts on them is `kernel/arch/x86_64/task_switch.c`.

| File | What it decides |
| --- | --- |
| `task.c`, `task_ident.c` | The states a task may move between, and what a task is |
| `sched_policy.c`, `runq.c` | Which task runs next: classes, nice, affinity, then round robin |
| `account.c` | What each task has cost |
| `lifetime.c` | Wait statuses and what a death involves |
| `forkguard.c` | Whether a task may create another |
| `cred.c` | Credentials, and the permission questions both personalities ask |
| `ptimer.c` | Process timers and alarms |
| `stats.c`, `view.c` | Counters, and the task table printed |
| `scheduler.c` | An older **model** with queues of its own; `kmain` initialises it and nothing runs from it |

Design: [docs/sched](../../docs/sched/README.md).
