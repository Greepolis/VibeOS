# Next Steps

The live roadmap: what comes next, in order. Updated every time something
changes; **when an item is done it is removed from here** and what it did is
recorded where it belongs (its plan, `implementation_progress.md`, the open
items registers). [roadmap.md](roadmap.md) keeps the history of how the order
was decided. What is still open in every register is gathered, generated, in
[open-items.md](open-items.md).

## Now

**Xfce, phase DE3** of [desktop-environments.md](ui-design/desktop-environments.md).
It runs from login to logout and is tried every night (2026-12-31). What is left:

how a user gets it: one image with Xfce in it (user, 2027-01-01). The installation asks
"Desktop" or "Text only" where its medium has Xfce (`make-install-image.py --packages`).
Left: the released images carry it, and a release publishes its packages' sources, which
are Alpine's, as it does the compositor's. Logging in from a graphic
screen and something to look at while it loads were the other two, and are done (2026-12-31).

The compositor is labwc, and the desktop and the shell stay ours;
[ui-design/](ui-design/README.md)'s own `displayd` is set aside, its requirements (safe
failure, observability) kept as the bar.

## Next

1. **Windows' window system** - user32 as a client of that compositor, as
   Wine's Wayland driver is, and gdi32 drawing into shared buffers. Plan: W9
   of [windows.md](abi/windows.md), five steps; the first three are done
   (2027-01-01): a Windows program has its window on the desktop. Of the fourth,
   dialogs, buttons, labels, MessageBox, scroll bars, the edit control, lists and combo
   boxes are done; menus are next. Open items WO-101, WO-103 to WO-105, WO-130, WO-131.
2. **KDE Plasma and GNOME** (DE4, DE5), each on what the one before left.
- **The old name inside the code** (user, 2026-12-31). Nothing a user sees says VibeOS any
  more; the identifiers (`vibeos_`), `include/vibeos/`, the build targets and the files
  they make still do, about 45,000 times in 1,270 files. One mechanical change by itself,
  with nothing else open, so it can be read and undone as one.

## Later

3. Security, all of it (isolation, privilege, sandboxing; L9's capabilities,
   seccomp and Landlock), and POSIX ACLs acted on: ext4 stores them since
   2026-11-16 (E4-011), and nothing yet decides a permission by one or gives
   a new file its directory's default list.
4. The applications that manage the system.
5. The rest of networking.
6. System administration (L8).
7. **Package managers: apt and winget** (user, 2026-12-31). The licences allow both:
   apt and dpkg are GPL-2 or later, winget's client and its public catalogue are MIT
   (checked 2026-12-31). Each package keeps a licence of its own.
   - **apt**, with dpkg, for Linux programs. To decide first: whose packages, and where
     they go, since the system is on A/B slots that an update replaces whole. It would
     also be a way to get Xfce, so it may come before the rest of this list.
   - **winget**, for Windows programs, after item 2: its installers have windows. The
     client stands on parts of Windows we do not have (WinRT, app packages), so to
     decide whether to run it or to write one that reads the same catalogue.
   - Both need name resolution, HTTPS and signature checks to hold (item 6).

## Proposed by the community, to be placed

Ideas from GitHub Discussions, all accepted as worth doing; each gets a place in
the order above when its prerequisites are close.

- **Selectable desktop environments** (GNOME, KDE Plasma, Xfce) -
  [#153](https://github.com/Greepolis/GianoOS/discussions/153). Under way: it is what
  "Now" and item 3 do.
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
