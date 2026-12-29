# Canonical Filesystem Hierarchy

## 1. Root namespace

The installed system presents this hierarchy. Directories that are not yet
implemented are target mount points or reserved locations; their presence in
this tree is not a claim that their service already exists.

```text
/
|-- boot/efi/             EFI System Partition; firmware and recovery loaders
|-- dev/                  device nodes and pseudo-devices (devfs)
|-- etc/                  host configuration and identity policy
|   `-- giano/             Giano OS-owned configuration, versioned by schema
|-- home/<user>/           user-owned documents and per-user state (XDG layout)
|-- mnt/<name>/            administrator-controlled mounts
|-- opt/<vendor>/<app>/    optional third-party application trees
|-- proc/                  process and kernel view (procfs)
|-- root/                  root administrator's home directory
|-- run/                   volatile service/session state (tmpfs)
|   `-- media/<user>/<label>/  removable media, mounted for the session's user
|-- sys/                   devices, buses and kernel control view (sysfs)
|-- tmp/                   volatile, shared scratch space (tmpfs, mode 01777)
|-- usr/
|   |-- bin/               every command: user and administration alike
|   |-- lib/               shared libraries, runtime data, private helpers
|   |   `-- windows/       the NT personality's system files (C:\Windows)
|   `-- share/             architecture-independent data, docs, locales, fonts
`-- var/
    |-- cache/             recreatable caches
    |-- lib/               persistent service state and databases
    |   `-- windows/       NT machine state: the registry's hives
    |-- log/               bounded, rotated system/service logs
    `-- tmp/               temporary data that must survive reboot
```

`/bin`, `/sbin`, `/lib` and `/usr/sbin` MUST resolve to `/usr/bin` and
`/usr/lib` for the Linux personality's merged-`/usr` expectation. Implement them
as aliases only after symlink and secure path-walk behavior is proven; do not
duplicate mutable binaries in two locations. `/var/tmp` is persistent temporary
storage and MUST not alias `/tmp`.

### Simplifications decided 2026-11-03

Taken while nothing depends on the tree yet, each one a directory Linux keeps
for history or for a case Giano OS does not have:

- **No `sbin`.** Administration commands live in `/usr/bin` beside the rest,
  as Fedora and Arch do: whether a command needs privilege is decided by the
  credential checks, not by where it sits. `/sbin` and `/usr/sbin` exist only
  as aliases for programs that name them.
- **No `/usr/libexec`.** A program's private helpers live under
  `/usr/lib/<program>/`, as Arch does: one place per program, not two.
- **No `/usr/local`.** Software the administrator installs outside the OS
  goes to `/opt/<vendor>/<app>`; one location, not two that differ only by
  convention.
- **No `/srv`.** A service's data is its state, in `/var/lib/<service>`.
- **No `/media`.** Removable media is mounted per user under
  `/run/media/<user>/`, which is volatile (a stale mount point cannot outlive a
  reboot) and private to the session that mounted it.
- **No `/var/spool`.** Queued work is a service's state, under
  `/var/lib/<service>`.
- **One home for both personalities.** A Windows program's profile,
  `C:\Users\<name>`, is the user's `/home/<name>`, not a second tree: a file
  saved from a Windows program is in the same place the shell sees.
- **One place for Windows' system files.** Today they are in three: the DLLs
  in `/win`, the registry's hives in `/windows/system32/config`, and kernel32
  answers `C:\win` for the system directory. They move to `/usr/lib/windows`
  (read-only, ours, updated with the OS; `C:\Windows`) and
  `/var/lib/windows` (the machine's registry, which survives updates), in
  one change with the loader, the hive paths and the Wine test harness.
  **Done 2026-11-10**: the DLLs are in `/usr/lib/windows/system32`, the kernel
  maps `C:\Windows` onto `/usr/lib/windows`, kernel32 answers `C:\Windows` and
  `C:\Windows\System32`, and the hives are in `/var/lib/windows`. `/win`
  holds only the Windows test programs, on the boot gate's media.
- **Per-user state follows XDG.** `~/.config`, `~/.local/share`,
  `~/.local/state` and `~/.cache`, decided now so the shell and the GUI do
  not each invent their own.

### Decided 2026-11-18: users' folders and installed software

Four gaps the hierarchy left open, each needed before there are users and
installers - proposed and approved the same day. Nothing implements it yet:
there are no users and no installer.

1. **A user's folders.** Made when the user is made: `~/Desktop`,
   `~/Documents`, `~/Downloads`, `~/Music`, `~/Pictures`, `~/Videos`,
   `~/Templates`, `~/Public` - XDG's names, written to
   `~/.config/user-dirs.dirs`, which is where Linux programs look for them.
   The names on disk are English whatever the language: a GUI shows them
   translated, as GNOME and Windows both do, so a path in a script means the
   same on every machine. Windows' known folders are the same directories -
   `C:\Users\<name>\Documents` is `/home/<name>/Documents` - and `/home` is
   casefolded, so a Windows program's `DOCUMENTS` finds them.

2. **Software the administrator installs for everyone** (outside the OS, which
   is `/usr`): the program's files in `/opt/<vendor>/<app>`, read-only to
   users; its configuration in `/etc/opt/<app>`; what it changes as it runs
   in `/var/opt/<app>` - the three places the Filesystem Hierarchy Standard
   gives an `/opt` package, so `/opt` stays a payload that an update can
   replace. A Windows program: `C:\Program Files` is
   `/opt/windows/program-files` and `C:\ProgramData` is
   `/var/lib/windows/programdata`, as already decided.

3. **Software a user installs for himself alone**, without the
   administrator: the program's files in `~/.local/opt/<app>` - `/opt`'s
   shape inside the home - and its commands as links in `~/.local/bin`,
   which is on that user's `PATH`; its data and configuration in XDG's places
   as any program's. A Windows program installed per user goes where Windows
   puts it, `AppData\Local\Programs`, which is that same `~/.local/opt/windows`.

4. **Windows' AppData.** `AppData\Roaming` (settings that follow the user) is
   `~/.config/windows`; `AppData\Local` (this machine's data and caches) is
   `~/.local/share/windows`; `AppData\LocalLow` is
   `~/.local/share/windows/LocalLow`. One home, two personalities, and a
   backup of `~/.config` takes a Windows program's settings with it.

And who makes them: the user-management tool (next-steps.md, "The applications that manage the system", the
applications that manage the system), from a skeleton in `/etc/skel` that the
OS ships and the administrator may change - Linux's convention, so the tools
that already know it keep working.

## 2. Directory contract

| Path | Backing / mutability | Owner and baseline access | Contract |
| --- | --- | --- | --- |
| `/` | verified system root; normally read-only | `root:root`, `0755` | Contains the hierarchy and mount points; not a user scratch area |
| `/boot/efi` | ESP, FAT, read-only during normal operation | `root:root`, `0755` | UEFI executables, signed manifests and recovery assets only; no user data |
| `/dev` | devfs | per-node policy | Device access is capability/permission checked, not granted by path visibility alone |
| `/etc` | persistent machine configuration | `root:root`, usually `0755`; secrets stricter | Human/admin configuration, not generated package payloads |
| `/home/<user>` | persistent data volume | user-owned, usually `0700` initially | User files and explicit per-user configuration |
| `/mnt` | administrator-managed mounts | root-owned | Not an implicit automount namespace |
| `/opt` | verified application payload or managed app volume | root-owned | Optional vendor trees; mutable app state lives elsewhere |
| `/proc` | procfs | per-object visibility | Process/runtime diagnostics, not a durable filesystem |
| `/root` | persistent or encrypted admin state | `root:root`, `0700` | Never exposed to unprivileged sessions |
| `/run` | tmpfs, cleared at boot | root-owned, service subdirs | PIDs, sockets, locks and ephemeral credentials; no durable configuration. `/run/media/<user>` holds removable media, owned by that user, mounted `nodev,nosuid,noexec` by default |
| `/sys` | sysfs/control service | capability/policy gated | Device and kernel controls are not writable by ordinary users |
| `/tmp` | tmpfs, cleared at boot | `root:root`, `01777` | Sticky bit mandatory; apply per-process quotas and `nosuid,nodev` |
| `/usr` | verified system slot, read-only | `root:root`, `0755` | OS executables/libraries/data; ordinary applications cannot replace files |
| `/var` | persistent state volume | root and service-owned subtrees | Logs, databases, package/update state; quotas and retention policy required |
| `/var/tmp` | persistent state volume | sticky, policy-controlled | Not executable by default for untrusted writes |

Modes above are defaults; ACLs/capabilities and service identities refine them.
There MUST be no general writable path in the verified system tree for a
non-administrator. Ownership and permission metadata must be representable by
every writable production filesystem.

## 3. Path and name semantics

- Native Giano OS and Linux paths use `/` and preserve valid UTF-8 byte
  sequences. Whether a directory compares names with or without case is
  decided per directory (below, decided 2026-11-11); names are always stored
  as written. Invalid UTF-8 is rejected at user-facing creation and
  import boundaries; the filesystem MUST NOT silently normalize names into a
  collision.
- The VFS MUST preserve the existing bounded component/path checks, make limits
  explicit in the native ABI, and return deterministic `ENAMETOOLONG`, `ELOOP`,
  `ENOTDIR`, `ENOENT` or access errors. Linux personality limits remain Linux
  ABI-compatible even if the internal representation permits more.
- `.` and `..`, repeated separators, process root, working directory, dirfd and
  mount crossings are handled by one path-walk implementation. `..` cannot
  escape a process root or namespace root.
- Security-sensitive opens MUST support no-follow and beneath/in-root
  resolution semantics; a caller cannot validate a string and later follow a
  different symlink target in a second walk.
- **Case: like Windows where people and Windows live, like Linux where the
  system lives** (decided 2026-11-11, replacing "the on-disk namespace is not
  globally case-folded" as the whole rule). Names are case-insensitive and
  case-preserving - `Foo.txt` is opened as `FOO.TXT` and listed as `Foo.txt`,
  and two names that differ only in case cannot share a directory - in
  `/home`, `/usr/lib/windows` and `/var/lib/windows`, and in whatever is made
  under them. Everywhere else - `/usr` but its Windows directory, `/etc`,
  `/var` but its Windows state, `/opt`, `/tmp` - names are case-sensitive as
  Linux programs expect: `Makefile` and `makefile` are two files, as git
  repositories, the Linux sources and LTP need them to be.
  - The mechanism is ext4's own casefold (the `casefold` feature at mkfs, the
    `+F` attribute per directory, inherited by what is made in it; Unicode
    folding as Linux does it), so a volume written here reads the same on Linux
    and the reverse. Android and Steam's Proton draw the same line.
  - The FAT ESP is case-insensitive by its format, as it always was.
  - The NT path translator keeps folding only where the filesystem does not:
    in a case-sensitive directory a Windows program still finds `FOO.TXT` as
    `foo.txt`. If two names there collide under its folding rule, lookup MUST
    fail deterministically rather than select an arbitrary entry.
  - Not implemented yet: the ext4 driver neither reads nor writes casefolded
    directories (E4-030), and the root is made without the feature.

## 4. Boot and test payload separation

The ESP's production tree is intentionally small:

```text
EFI/BOOT/BOOTX64.EFI
EFI/VIBEOS/<release-id>/kernel.elf
EFI/VIBEOS/<release-id>/manifest.json
EFI/VIBEOS/recovery/...
```

Actual paths may retain firmware-required naming, but loader, kernel, hashes,
signatures and version must be described by a verified manifest. The boot
volume MUST NOT become the package repository or general user home.

QEMU fixtures, `TASK.ELF`, `BUSYBOX.ELF`, `DOCS/NOTES.TXT` and synthetic
filesystem images belong to test-only media or a dedicated test mount. A
production build MUST omit them unless a separately signed diagnostic/recovery
image explicitly includes them. Tests should use stable test fixture paths and
never define the installed system hierarchy by accident.
