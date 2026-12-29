# Next Steps

The live roadmap: what comes next, in order. Updated every time something
changes; **when an item is done it is removed from here** and what it did is
recorded where it belongs (its plan, `implementation_progress.md`, the open
items registers). [roadmap.md](roadmap.md) keeps the history of how the order
was decided. What is still open in every register is gathered, generated, in
[open-items.md](open-items.md).

## Now

Order decided 2026-11-19, with the hierarchy's F0-F2 done ([filesystems/hierarchy/](filesystems/hierarchy/README.md); F2 on 2026-11-19, [f2.md](filesystems/hierarchy/f2.md): volumes by UUID, the root's `/etc/giano/mounts`, mount options, EBUSY, mount(2) and umount2(2)): the shell, then F3, then the installer. The shell is done (S1-S7, 2026-11-28; [shell/](shell/README.md), which keeps the decisions it was designed from).

1. **The rebrand** - done 2026-12-29: the operating system is **Giano OS**
   (the name chosen 2026-12-24). Giano is Janus, the god with two faces and of
   doors: one system, Linux's programs and Windows'. Changed: everything
   printed, `uname` and `/etc/os-release`, `/etc/giano` and `/usr/lib/giano`,
   the volume labels, the boot files (`GIANOKR.ELF`, `GIANO.SIG`), the images
   and the documentation. A disk made under the old name is not read by the new
   system. The
   repository is `Greepolis/GianoOS` since the same day. Kept: the `vibeos_`
   identifiers and build targets, which nobody using the system sees. The trademark registers are still to be checked.
2. **The command line restyled** (decided 2026-12-23) - a modern look, and a
   prompt that always says the directory you are in. `vsh` has
   its prompt since 2026-12-29 ([s4.md](shell/s4.md)); bash and the rest follow what is designed for it
   ([shell/](shell/README.md)).
3. **F4, install, verified boot and rollback** - planned 2026-12-09 in [f4.md](filesystems/hierarchy/f4.md), decisions approved the same day: A/B system slots and a data volume on GPT, the installer inside Giano OS, signed images and Secure Boot now. Steps 1-2 done; the loader verifies the kernel and INIT.ELF against GIANO.SIG and refuses them under Secure Boot (#168, 2026-12-20). The installer itself resumes after every other open tracker row (decided 2026-12-19) and after items 1 and 2. F3, the production root, was done 2026-12-09 ([f3.md](filesystems/hierarchy/f3.md)).

## Next

4. **The GUI** - decided 2026-11-03: an existing Wayland compositor on a
   minimal DRM/KMS (dumb buffers, one output) and evdev, as the README's "a
   desktop from Linux" said; extended later. The desktop and the shell stay
   ours. [ui-design/](ui-design/README.md)'s own `displayd` is set aside, its
   requirements (safe failure, observability) kept as the bar.
5. **Windows' window system** - user32 as a client of that compositor, as
   Wine's Wayland driver is, and gdi32 drawing into shared buffers. Open items
   WO-101 to WO-105.

## Later

6. Security, all of it (isolation, privilege, sandboxing; L9's capabilities,
   seccomp and Landlock), and POSIX ACLs acted on: ext4 stores them since
   2026-11-16 (E4-011), and nothing yet decides a permission by one or gives
   a new file its directory's default list.
7. The applications that manage the system.
8. The rest of networking.
9. System administration (L8).

## Proposed by the community, to be placed

Ideas from GitHub Discussions, all accepted as worth doing; each gets a place in
the order above when its prerequisites are close.

- **Selectable desktop environments** (GNOME, KDE Plasma, Xfce) -
  [#153](https://github.com/Greepolis/GianoOS/discussions/153). Follows the GUI
  (item 4): the same DRM/KMS and evdev, plus epoll, eventfd, timerfd, inotify,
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

- Which Wayland compositor (item 4), chosen when that step is planned.
