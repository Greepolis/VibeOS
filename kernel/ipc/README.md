# IPC

`pipe.c` is what programs use: pipes and FIFOs, a list of pages per pipe, with
Linux's sizes and semantics.

The rest is a **model** of a native IPC, tested on the host and used by no
program: `channel.c` (messages), `event.c`, `waitset.c` and `handle_transfer.c`.

System V IPC, POSIX queues and Unix sockets are not here: they belong to the
Linux personality, in `kernel/abi/`. Design: [docs/ipc.md](../../docs/ipc.md).
