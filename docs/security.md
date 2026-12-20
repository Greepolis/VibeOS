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
- **Credentials.** User, group and supplementary groups as Linux has them, asked
  on every walk, open, creation, removal and change of a file, and before a
  signal. Privileged means effective uid 0: there are no capabilities.
- **Mount options.** `ro` in the file layer, `noexec`, `nodev` and `nosuid` where
  files are opened and run.
- **Quotas** on descriptors, processes and the shared tables.

Not there: SMEP, SMAP, address-space randomisation and stack canaries in the
kernel (M-176). Open gaps are rows of the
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

VibeOS uses a layered security model combining isolation, rights-based access, system policy, and hardening.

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
- W^X and executable mapping controls
- stack canaries and compiler hardening
- structured syscall validation
- guarded kernel memory regions
- control-flow protection where toolchains allow

## Identity and authentication

Early phases should support local user and service identities with secure credential storage. Network and enterprise identity integration is explicitly deferred.

## Secure boot and integrity

The design should permit:

- measured boot
- signed kernel and core service images
- verified system partitions
- runtime attestation experiments in later phases

## Observability and audit

- auditable permission denials
- security event logging
- crash and tamper diagnostics
- trace correlation for compatibility subsystem behavior

The kernel log and the crash records are what exists of this; no audit of
permission decisions is kept.
