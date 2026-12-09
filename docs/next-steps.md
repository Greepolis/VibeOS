# Next Steps

The live roadmap: what comes next, in order. Updated every time something
changes; **when an item is done it is removed from here** and what it did is
recorded where it belongs (its plan, `implementation_progress.md`, the open
items registers). [roadmap.md](roadmap.md) keeps the history of how the order
was decided. What is still open in every register is gathered, generated, in
[open-items.md](open-items.md).

## Now

Order decided 2026-11-19, with the hierarchy's F0-F2 done ([filesystems/hierarchy/](filesystems/hierarchy/README.md); F2 on 2026-11-19, [f2.md](filesystems/hierarchy/f2.md): volumes by UUID, the root's `/etc/vibeos/mounts`, mount options, EBUSY, mount(2) and umount2(2)): the shell, then F3, then the installer. The shell is done (S1-S7, 2026-11-28; [shell/](shell/README.md), which keeps the decisions it was designed from).

1. **F3, the production root** - the hierarchy's next phase, planned 2026-11-29 in [f3.md](filesystems/hierarchy/f3.md) ([implementation-phases.md](filesystems/hierarchy/implementation-phases.md)): the writable native root's format approved, host tools to make, inspect and repair it, persistent `/usr`, `/etc`, `/var` and `/home`, power cuts over its metadata. No installer in it. Steps 1 (a second boot on the same disk) and 2 (a clean shutdown against a cut) done 2026-11-30, step 3 (faults reported) 2026-12-05 for checksums and 2026-12-06 for every check, with the function and line in the superblock, step 4 (e2fsck inside the guest, on a disk the host damaged) 2026-12-08, steps 5 (power cuts under load at boot) and 6 (the root's format recorded on it, unsupported features named at the mount) 2026-12-09. **F3 done**; next, the installer.
2. **F4, install, verified boot and rollback** - planned 2026-12-09 in [f4.md](filesystems/hierarchy/f4.md), decisions approved the same day: A/B system slots and a data volume on GPT, the installer inside VibeOS, signed images and Secure Boot now.

## Next

3. **The GUI** - decided 2026-11-03: an existing Wayland compositor on a
   minimal DRM/KMS (dumb buffers, one output) and evdev, as the README's "a
   desktop from Linux" said; extended later. The desktop and the shell stay
   ours. [ui-design/](ui-design/README.md)'s own `displayd` is set aside, its
   requirements (safe failure, observability) kept as the bar.
4. **Windows' window system** - user32 as a client of that compositor, as
   Wine's Wayland driver is, and gdi32 drawing into shared buffers. Open items
   WO-101 to WO-105.

## Later

5. Security, all of it (isolation, privilege, sandboxing; L9's capabilities,
   seccomp and Landlock), and POSIX ACLs acted on: ext4 stores them since
   2026-11-16 (E4-011), and nothing yet decides a permission by one or gives
   a new file its directory's default list.
6. The applications that manage the system.
7. The rest of networking.
8. System administration (L8).

## Proposed by the community, to be placed

Ideas from GitHub Discussions, all accepted as worth doing; each gets a place in
the order above when its prerequisites are close.

- **Selectable desktop environments** (GNOME, KDE Plasma, Xfce) -
  [#153](https://github.com/Greepolis/VibeOS/discussions/153). Follows the GUI
  (item 3): the same DRM/KMS and evdev, plus epoll, eventfd, timerfd, inotify,
  `SCM_RIGHTS` and memfd at the Linux ABI. Proposed plan:
  [desktop-environments.md](ui-design/desktop-environments.md).
- **ARM64 (AArch64)** - [#154](https://github.com/Greepolis/VibeOS/discussions/154).
  A second architecture, and the test of `kernel/arch`'s boundary.
- **A native JDK** - [#155](https://github.com/Greepolis/VibeOS/discussions/155).
  OpenJDK through the Linux ABI first: a demanding compatibility workload.
- **A native Python** - [#156](https://github.com/Greepolis/VibeOS/discussions/156).
  CPython built against musl, as SQLite and Lua are in the corpus today.
- **An HTML/CSS/JS application runtime** -
  [#157](https://github.com/Greepolis/VibeOS/discussions/157). Needs the GUI;
  a distinctive application model of VibeOS's own.

## Decisions waiting

- Which Wayland compositor (item 3), chosen when that step is planned.
