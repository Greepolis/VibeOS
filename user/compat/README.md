# Compatibility runtime model

`compat_runtime.c` models a runtime that translates foreign system calls in user
space, with one table for Linux and one for macOS. It is tested on the host and
does not run on the machine.

The project went another way: Linux and Windows programs are served by
personalities in the kernel, [`kernel/abi`](../../kernel/abi). See
[docs/compatibility.md](../../docs/compatibility.md).
