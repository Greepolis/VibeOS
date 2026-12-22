# Object model

`handle_table.c`: handles with rights, duplication and revocation. It is a
**model**: `kmain` and `kernel/proc/process.c` create tables, and no running
program holds one of these handles.

Programs hold file descriptors (`kernel/abi/files/`) or, under the Windows
personality, NT handles (`kernel/abi/nt/`).
