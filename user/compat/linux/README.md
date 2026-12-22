# Linux translation model

`linux_compat.c` maps a few Linux system-call numbers for the model in
[`user/compat`](..). It does not run on the machine.

Linux programs run on [`kernel/abi/linux`](../../../kernel/abi/linux); which
calls exist is in [docs/abi/syscalls.md](../../../docs/abi/syscalls.md).
