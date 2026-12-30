# Security

> What is enforced comes first. Everything from "Security model" on is design
> intent, written before the code.

## What the machine enforces

- **Ring 3 and address spaces.** A process reaches its own pages only. A pointer
  it hands the kernel is judged before it is used and copied through one
  fault-safe path (`vibeos_uaccess_copy`); `check-user-access.py` and
  `check-nt-user-copy.py` refuse any other.
- **No-execute pages.** The kernel stops at boot on a CPU without NX. A program
  may still ask for a page that is both writable and executable.
- **The kernel's own memory.** Nothing in its map is both written and run: its
  code is read-only, its data and all other memory no-execute (M-207). On a CPU
  that has them, SMEP keeps it from running a program's pages and UMIP keeps
  programs from reading its descriptor tables. Its stacks have canaries and an
  unmapped page below them (M-176, M-108).
- **Credentials.** User, group and supplementary groups as Linux has them, asked
  on every walk, open, creation, removal and change of a file, and before a
  signal. Privileged means effective uid 0: there are no capabilities.
- **Mount options.** `ro` in the file layer, `noexec`, `nodev` and `nosuid` where
  files are opened and run.
- **Quotas** on descriptors, processes and the shared tables.

Not there: SMAP, address-space randomisation and separate page tables for the
kernel and programs (KPTI) (M-176). Open gaps are rows of the
[review tracker](implementation_progress/review_findings_tracker.md).

## What is a model and enforces nothing

These are portable C with host tests. No system call of a running program goes
through them, so they must not be counted as protection (M-302):

- `kernel/core/policy.c` and `kernel/core/security.c`: capability masks, policy
  targets, the `mac_enforced` switch, the security-audit ring. `kmain`
  initialises them and nothing on the machine asks them again.
- the tokens and labels in `kernel/proc/process.c`'s process table, which is not
  the table the scheduler runs.
- `user/servicemgr`, `user/devmgr`, `user/drivers`, `user/fs` and `user/net`: the
  service, device, filesystem and socket models. The services that run are
  started by `user/init`.
- the native call table of [syscalls.md](syscalls.md) that names them
  (`PROCESS_TOKEN_*`, `POLICY_CAPABILITY_*`).

## Security model

Giano OS uses a layered security model combining isolation, rights-based access, system policy, and hardening.

## Core principles

- least privilege by default
- small trusted computing base
- explicit privilege transitions
- defense in depth
- auditable security decisions

## Trust domains

- kernel core
- privileged system services
- standard system services
- compatibility runtimes
- sandboxed applications
- guest or VM environments

## Access control

### Baseline mechanism

- handles with rights masks
- capability-aware object access
- service-mediated access to sensitive resources
- per-process security tokens (`uid`, `gid`, `capability_mask`) with token inheritance on process spawn

### Policy layer

The system should support a mandatory policy engine for:

- filesystem access
- device access
- network permissions
- process interaction rules
- compatibility subsystem restrictions

This policy layer can evolve toward a MAC framework.

Of this, nothing is enforced today: see the two sections at the top.

## Sandboxing

Application sandboxes may restrict:

- filesystem view
- network access
- device classes
- IPC peers
- memory execution permissions

Compatibility runtimes should run inside restricted containers unless explicitly trusted.

## Hardening

- kernel ASLR where supported
- W^X and executable mapping controls: a program's pages follow its
  permissions, and in the kernel's own map nothing is both written and run
  (M-207, 2026-12-30)
- stack canaries (in the kernel since 2026-12-27) and compiler hardening
- structured syscall validation
- guarded kernel memory regions
- control-flow protection where toolchains allow

## Identity and authentication

Early phases should support local user and service identities with secure credential storage. Network and enterprise identity integration is explicitly deferred.

## Secure boot and integrity

What is enforced (issue #168, 2026-12-20):

- The build signs a list of the kernel and `INIT.ELF` (size and SHA-512) with
  an Ed25519 key, in `EFI/BOOT/GIANO.SIG` (`tools/boot-sign.py`,
  `boot/uefi_auth.h` has the format). The loader carries the public half and
  checks its own copy of each file, in memory, before it reads a field of it.
- The loader reads the firmware's `SecureBoot` and `SetupMode` variables. With
  Secure Boot on, or with firmware that could not say, a file that does not
  verify stops the boot. With it off the file is used and the log says
  `action=use_unverified`: whoever could change it could change the loader.
- Without `-DVIBEOS_BOOT_KEY=<key.pem>` each build directory makes its own key,
  so its loader believes only what was built with it. An image that a later
  build must be able to update needs a key kept outside the tree.
- `scripts/dev/secure-boot-test.py` boots it under OVMF with Secure Boot on:
  the image as built starts; a changed kernel, a changed `INIT.ELF`, no
  signature, somebody else's signature and an unsigned loader do not.

What it does not cover:

- The published images carry a loader that is not signed for Secure Boot: a
  machine that enforces it refuses them until its owner signs the loader
  (`tools/efi-sign.py`) with a key the machine has.
- The root partition is not verified: the programs on it, `init` included, are
  as trusted as the disk.
- An older kernel signed with the same key still verifies; nothing refuses a
  step back.
- Nothing is measured into a TPM.

The design should permit:

- measured boot
- verified system partitions
- runtime attestation experiments in later phases

## Observability and audit

- auditable permission denials
- security event logging
- crash and tamper diagnostics
- trace correlation for compatibility subsystem behavior

The kernel log and the crash records are what exists of this; no audit of
permission decisions is kept.
