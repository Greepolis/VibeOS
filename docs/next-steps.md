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

F4, the installation, is done too (2026-12-29;
[f4.md](filesystems/hierarchy/f4.md)): A/B slots and a data volume, the guided
installation, signed lists of files, `giano-update`, the way back, and putting a
system back from the medium. Secure Boot is tried with test keys only. Keyboard,
time zone and host name join the installation's questions when the system can keep
them (M-364, M-365, M-366).

## Next

1. **The GUI** - decided 2026-11-03, and labwc on 2026-12-29 (phases DE0 to DE2
   of [desktop-environments.md](ui-design/desktop-environments.md)): an existing Wayland compositor on a
   minimal DRM/KMS (dumb buffers, one output) and evdev, as the README's "a
   desktop from Linux" said; extended later. The desktop and the shell stay
   ours. [ui-design/](ui-design/README.md)'s own `displayd` is set aside, its
   requirements (safe failure, observability) kept as the bar. DE0, the screen
   and the input devices, is done (2026-12-29), and DE1: labwc, built
   here from pinned sources, puts a window on the screen (2026-12-30). DE2 is done
   too (2026-12-31): logging in starts a graphic session and falls back to the console
   when it fails, X11 programs run through Xwayland, and the shipped images carry it.
   Xfce on top of it, DE3, runs and is tested every night (2026-12-31); how users get it is next.
2. **The graphical installer** (user, 2026-12-29) - the same questions in the
   desktop, over the same `giano-install`, which asks nothing and reports each
   step.
3. **Windows' window system** - user32 as a client of that compositor, as
   Wine's Wayland driver is, and gdi32 drawing into shared buffers. Open items
   WO-101 to WO-105.

## Later

4. Security, all of it (isolation, privilege, sandboxing; L9's capabilities,
   seccomp and Landlock), and POSIX ACLs acted on: ext4 stores them since
   2026-11-16 (E4-011), and nothing yet decides a permission by one or gives
   a new file its directory's default list.
5. The applications that manage the system.
6. The rest of networking.
7. System administration (L8).

## Proposed by the community, to be placed

Ideas from GitHub Discussions, all accepted as worth doing; each gets a place in
the order above when its prerequisites are close.

- **Selectable desktop environments** (GNOME, KDE Plasma, Xfce) -
  [#153](https://github.com/Greepolis/GianoOS/discussions/153). Follows the GUI
  (item 1): the same DRM/KMS and evdev, plus epoll, eventfd, timerfd, inotify,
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

- The name Giano OS against the trademark registers: to be checked before the
  name is used beyond this project.
