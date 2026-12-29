# User space

| Directory | What is in it |
| --- | --- |
| `prog/` | The native programs of the boot: `init`, a small shell, and the services the boot gate starts, crashes and restarts |
| `login/` | The login program, and the questions it shares with `setup/` |
| `verify/` | `giano-verify`: whether the system's files are the ones the build signed |
| `setup/` | The guided installation, `giano-setup` |
| `bootctl/` | `giano-bootctl`: which of a disk's two systems starts |
| `vsh/` | The Giano OS shell ([docs/shell](../docs/shell)) |
| `win/` | The Windows personality's DLLs and `cmd` ([docs/abi/windows.md](../docs/abi/windows.md)) |
| `init/`, `lib/`, `compat/`, `servicemgr/`, `devmgr/`, `drivers/`, `fs/`, `net/` | Host-tested **models**: nothing in them runs on the machine |

Most programs in an image are not from here: BusyBox, bash and the others are
unmodified Linux binaries, run by the Linux personality in `kernel/abi/`.
