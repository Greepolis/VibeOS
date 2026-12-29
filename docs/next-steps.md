# Next Steps

The live roadmap: what comes next, in order. Updated every time something
changes; **when an item is done it is removed from here** and what it did is
recorded where it belongs (its plan, `implementation_progress.md`, the open
items registers). [roadmap.md](roadmap.md) keeps the history of how the order
was decided. What is still open in every register is gathered, generated, in
[open-items.md](open-items.md).

## Now

The rebrand is done (2026-12-29; [roadmap.md](roadmap.md)). The command line
comes next, then the installer.

1. **The command line modernised** (decided 2026-12-23) - begun 2026-12-29 with
   the banner at login ([s2.md](shell/s2.md)) and the prompt that says the
   directory, in `vsh` and bash ([s4.md](shell/s4.md)). Proposed for the rest,
   to be agreed before it is written:
   - colours while typing: a command that exists, one that does not, strings;
   - the rest of the line suggested from the history, taken with the right arrow;
   - the list Tab shows in columns and colours, chosen with the arrows;
   - `ls`, `grep` and the shells' own messages in the same colours.
2. **F4, install, verified boot and rollback** - the plan is
   [f4.md](filesystems/hierarchy/f4.md), its decisions approved 2026-12-09: A/B
   system slots and a data volume on GPT, the installer inside Giano OS, signed
   images and Secure Boot. Done: steps 1 and 2 (the layout, the unsigned
   installer), the loader's half of step 4, and step 5 with test keys. In
   order from here:
   - **step 3, boot control**: which slot is active and how many tries a new
     one has left, so that a slot that does not start gives way to the other;
   - the rest of **step 4**: a signed manifest of every file in a slot, checked
     by the installer; with it what is left of M-305 (`auto` asks nothing, and a
     failed install leaves half a disk);
   - **steps 6 and 7**: `giano-update`, rollback and recovery.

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
  [#153](https://github.com/Greepolis/GianoOS/discussions/153). Follows the GUI
  (item 3): the same DRM/KMS and evdev, plus epoll, eventfd, timerfd, inotify,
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

- Which Wayland compositor (item 3), chosen when that step is planned.
- The name Giano OS against the trademark registers: to be checked before the
  name is used beyond this project.
