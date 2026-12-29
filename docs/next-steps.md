# Next Steps

The live roadmap: what comes next, in order. Updated every time something
changes; **when an item is done it is removed from here** and what it did is
recorded where it belongs (its plan, `implementation_progress.md`, the open
items registers). [roadmap.md](roadmap.md) keeps the history of how the order
was decided. What is still open in every register is gathered, generated, in
[open-items.md](open-items.md).

## Now

The rebrand and the command line are done (2026-12-29; [roadmap.md](roadmap.md),
[s4.md](shell/s4.md)). `grep` in colours is left out: the guest's BusyBox has no
option for it.

1. **F4, install, verified boot and rollback** - the plan is
   [f4.md](filesystems/hierarchy/f4.md), its decisions approved 2026-12-09: A/B
   system slots and a data volume on GPT, the installer inside Giano OS, signed
   images and Secure Boot. Done: steps 1 to 3 (the layout, the unsigned
   installer, two systems and the way back from one that does not start), the
   loader's half of step 4, and step 5 with test keys. In
   order from here:
   - **a guided installation**, as a Linux distribution's, from the command line
     (user, 2026-12-29): the disk, the root password, a user, a summary, the
     disk's name typed, then how far it is. Keyboard, time zone and host name
     join the questions when the system can keep them (M-364, M-365, M-366);
   - the rest of **step 4**: a signed manifest of every file in a slot, checked
     by the installer; with it what is left of M-305 (`auto` asks nothing, and a
     failed install leaves half a disk);
   - **steps 6 and 7**: `giano-update`, rollback and recovery.

## Next

2. **The GUI** - decided 2026-11-03: an existing Wayland compositor on a
   minimal DRM/KMS (dumb buffers, one output) and evdev, as the README's "a
   desktop from Linux" said; extended later. The desktop and the shell stay
   ours. [ui-design/](ui-design/README.md)'s own `displayd` is set aside, its
   requirements (safe failure, observability) kept as the bar.
3. **The graphical installer** (user, 2026-12-29) - the same questions in the
   desktop, over the same `giano-install`, which asks nothing and reports each
   step.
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
  [#153](https://github.com/Greepolis/GianoOS/discussions/153). Follows the GUI
  (item 2): the same DRM/KMS and evdev, plus epoll, eventfd, timerfd, inotify,
  `SCM_RIGHTS` and memfd at the Linux ABI. Proposed plan:
  [desktop-environments.md](ui-design/desktop-environments.md).
- **ARM64 (AArch64)** - [#154](https://github.com/Greepolis/GianoOS/discussions/154).
  A second architecture, and the test of `kernel/arch`'s boundary.
- **A native JDK** - [#155](https://github.com/Greepolis/GianoOS/discussions/155).
  OpenJDK through the Linux ABI first: a demanding compatibility workload.
- **A native Python** - [#156](https://github.com/Greepolis/GianoOS/discussions/156).
  CPython built against musl, as SQLite and Lua are in the corpus today.
- **An HTML/CSS/JS application runtime** -
  [#157](https://github.com/Greepolis/GianoOS/discussions/157). Needs the GUI;
  a distinctive application model of Giano OS's own.

## Decisions waiting

- Which Wayland compositor (item 2), chosen when that step is planned.
- The name Giano OS against the trademark registers: to be checked before the
  name is used beyond this project.
