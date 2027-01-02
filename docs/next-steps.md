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
   (2027-01-01): a Windows program has its window on the desktop. So is
   the fourth (2027-01-02): controls, dialogs, menus and the clipboard. Of the fifth,
   cursors, icons, monitors and TrueType fonts are done (2027-01-02); the smaller calls
   programs still miss are next. Then release alpha 2 (user, 2027-01-02). Open items
   WO-101, WO-103 to WO-105, WO-130 to WO-132.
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
8. **Container images of Giano OS** (user, 2027-01-01), as Ubuntu and Alpine have theirs:
   `docker run` and one is at its shell. A container runs on its host's kernel, so to
   decide first which of two things it is:
   - **the userland alone**: the root volume's files as an image, with `vsh`, bash and our
     programs on the host's Linux. Small, and what Ubuntu's and Alpine's images are; but our
     kernel is not in it, and nor is the Windows side, which is that kernel's. To check:
     which of our programs ask something only our kernel answers.
   - **the whole system**: QEMU in the image, booting our kernel with its console on the
     container's terminal. All of Giano OS, larger, and slow where the host lends no KVM.

   **Its strong point is the languages** (user, 2027-01-01): they come with the system,
   ready in the image, with nothing to install first. They are the community's proposals
   below: Python (#156), Java (#155), and the HTML/CSS/JS runtime (#157) where there is a
   screen. So the languages come before the image, Python first: it is the nearest, built
   against musl as SQLite and Lua are. One image with all of them, or a small one and one
   for each language, is to decide when their sizes are known.

   Either is built and published by the release, signed as its other files are, with the
   sources its licences ask for. Running other people's containers *on* Giano OS is another
   matter: it wants namespaces, cgroups and overlayfs, and comes after item 3.

## Proposed by the community, to be placed

Ideas from GitHub Discussions, all accepted as worth doing; each gets a place in
the order above when its prerequisites are close.

- **Selectable desktop environments** (GNOME, KDE Plasma, Xfce) -
  [#153](https://github.com/Greepolis/GianoOS/discussions/153). Under way: it is what
  "Now" and item 2 do.
- **ARM64 (AArch64)** - [#154](https://github.com/Greepolis/GianoOS/discussions/154).
  A second architecture, and the test of `kernel/arch`'s boundary.
- **A native JDK** - [#155](https://github.com/Greepolis/GianoOS/discussions/155).
  OpenJDK through the Linux ABI first: a demanding compatibility workload. Wanted by item 8.
- **A native Python** - [#156](https://github.com/Greepolis/GianoOS/discussions/156).
  CPython built against musl, as SQLite and Lua are in the corpus today. Wanted by item 8,
  and the first of the languages.
- **An HTML/CSS/JS application runtime** -
  [#157](https://github.com/Greepolis/GianoOS/discussions/157). Needs the GUI;
  a distinctive application model of Giano OS's own.

## Decisions waiting

- The name Giano OS against the trademark registers: to be checked before the
  name is used beyond this project.
