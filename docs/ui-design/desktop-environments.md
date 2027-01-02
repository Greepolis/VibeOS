# Selectable desktop environments

**Status:** proposed, for the maintainer's review. Nothing here is implemented.
**Origin:** [discussion #153](https://github.com/Greepolis/GianoOS/discussions/153).
**Place in the order:** after the GUI, in
[next-steps.md](../next-steps.md). This document does not move it earlier.

## The proposal in short

- **Wayland first.** X11 programs arrive through Xwayland. Giano OS does not ship
  a bare X server as a first target.
- **One display path for every session.** Minimal DRM/KMS with dumb buffers and
  evdev, the interface the GUI step already decided. No desktop gets a private route
  to the hardware.
- **The order follows the cost.** A wlroots compositor first, then Xfce, then
  KDE Plasma, then GNOME. Each step has its own exit criteria and can be the
  place the work stops.
- **A session is a file.** The standard `wayland-sessions` entries list what is
  installed. Giano OS's own desktop stays the default.
- **The text console is never removed.** It is where a failed session lands,
  and serial stays independent of all of it.

## What exists today

Checked against the tree at `7cef7466`. `kernel/abi/linux_syscalls.def` is the
source for each system call's state.

| Need | State | Evidence or gap |
|---|---|---|
| Dynamic programs, threads, futexes | present | musl and glibc run; `futex` lacks only priority inheritance |
| `epoll`, `poll`, `eventfd`, `timerfd`, `inotify` | present | marked DONE |
| Unix sockets, `SCM_RIGHTS`, `SO_PEERCRED` | present | `kernel/abi/files/unixsock.c`, `kernel/abi/linux/net.c` |
| `SCM_CREDENTIALS` | partial | read past on send, never delivered |
| `memfd_create` | partial | `F_ADD_SEALS` refused |
| Shared file mappings | partial | refused on FAT with `ENODEV`, so a desktop cannot live on today's boot root |
| `/dev/dri/card*`, DRM ioctls | present (DE0) | one card, legacy mode setting, dumb buffers, PRIME (`kernel/abi/files/drm.c`); no atomic |
| `/dev/input/event*`, evdev ioctls | present (DE0) | the PS/2 keyboard and mouse (`kernel/io/evdev.c`) |
| `/dev/fb0` | **absent** | the framebuffer is reached only by `kernel/io/gui.c` |
| VT and KD ioctls (`VT_SETMODE`, `KDSETMODE`) | **absent** | `ioctl` covers the console's modes, size, process group and descriptor requests |
| `/sys` | the screen and the input devices (DE1) | read-only (`kernel/fs/sysfs.c`, [inventory](../filesystems/hierarchy/inventory.md)) |
| `AF_NETLINK` | device news only | `NETLINK_KOBJECT_UEVENT` opens and stays silent: no device comes or goes after boot (`devnews.c`) |
| Capabilities, namespaces, `seccomp` | **absent** | `capget`, `capset`, `seccomp` MISSING (L9); `unshare`, `setns` DEFERRED |
| A persistent root with a real `/usr` | **absent** | F3 (done) and the installer |

The list in #153 was close, and most of its system calls are already there. The
larger gaps are the ones it did not name: `/sys`, device discovery, VT
switching and a root that can hold a desktop.

## The stack

```text
 session chooser: /usr/share/wayland-sessions/*.desktop
 ------------------------------------------------------
 Giano OS desktop | Xfce | KDE Plasma | GNOME
 ------------------------------------------------------
 Xwayland (X11 programs)       D-Bus, session services
 libwayland, libinput, libseat, libdrm, libudev
 ------------------------------------------------------
 Linux ABI: DRM/KMS, evdev, minimal /sys, seat support
 ------------------------------------------------------
 GOP framebuffer, PS/2 (later virtio-gpu, virtio-input)
```

Everything above the Linux ABI line is existing software. The kernel gains only
the interfaces below that line, each one used by more than one desktop.

## Choices

### Wayland or X11

**Wayland first.** The GUI step has already chosen it, Windows' window system
is planned as a client of the same compositor, and KDE and GNOME both treat it
as their main path. Xwayland covers X11 applications without a second display
stack in the system.

The cost falls on Xfce, whose Wayland support is the youngest of the three. If
it proves insufficient, its fallback is an X11 session hosted by Xwayland, not
a native X server on KMS.

### The compositor for the GUI step

**labwc on wlroots**, decided by the maintainer on 2026-12-29.

| Candidate | For | Against |
|---|---|---|
| **labwc** (wlroots) | stacking windows, as Giano OS's desktop is designed; layer-shell lets our panel stay a separate client; software rendering through pixman | follows wlroots' API changes |
| Weston | reference compositor, pixman renderer | a less natural host for a desktop of our own |
| Sway (wlroots) | mature, same base as labwc | tiling is not the designed interaction |
| cage (wlroots) | very small, one full-screen client | not a desktop; useful as the first bring-up test |

The dependencies, their versions and the calls they really make must be
measured when the GUI is planned. The table is a starting position, not a
result.

### Device discovery

libinput and wlroots discover devices through libudev. A full udev daemon would
need netlink and a faithful sysfs. The proposal is **libudev-zero** with a
small read-only `/sys` for `drm` and `input` devices, and no `AF_NETLINK` until
a program in the plan proves it cannot run without it. Hotplug is out of scope
for the first output and the first input devices.

The program was libudev-zero itself: it opens the netlink socket before it lists
anything. What it got is a socket with no news (2026-12-30).

### Seat

**seatd**, with `libseat`, rather than a logind replacement. Bring-up may use
libseat's no-op backend with the compositor holding the devices directly, as a
development configuration only: it does not meet the least-privilege
requirement of the [design](README.md). KDE and GNOME expect logind, so
**elogind** is evaluated at those phases and not before.

### The built-in GUI

`kernel/io/gui.c` stays until the Wayland desktop has passed its own gate, then
shrinks to a boot and panic console. The kernel does not keep a second desktop.
A drawn console is still needed for a machine with no serial port.

### Choosing a session

- Installed sessions are the `.desktop` files in
  `/usr/share/wayland-sessions`. A desktop's normal packaging already provides
  them.
- The Giano OS desktop is the GUI step's compositor with our panel and shell as its
  clients. That compositor alone is a session for bring-up and tests, not one
  offered to users.
- The system default is in `/etc/giano/session`; a user's choice is in
  `~/.config/giano/session` and wins over it.
- `login` stays as [the shell's design](../shell/design.md) has it. A graphical
  greeter is a later, separate decision.
- `text` is always a valid session and needs nothing from the graphics stack.
- A session that exits with failure twice within 30 seconds is not restarted:
  the user lands on the text console with the reason printed. The numbers are
  initial values, from the "bounded restart" in [architecture.md](architecture.md).

### Shipping them

No image should carry every desktop. The base image holds the Giano OS desktop
and the compositor stack, and each further desktop is an optional tree on the
F3 root.

- **The compositor stack** is built from pinned sources against musl, as
  `scripts/dev/corpus-build.sh` does for bash, SQLite and Lua.
- **Xfce, KDE and GNOME** are first evaluated from a distribution's binary
  packages, because building them from source in CI is a project of its own.
  Alpine is the natural candidate since it is musl-based. A glibc distribution
  is the comparison when a failure may be a musl difference.

Whether users get them through a package manager is not decided here.

## Phases

Each phase depends on the one before it. DE0 and DE1 are also the delivery of
the GUI step, and belong to its plan once that is written.

| Phase | What | Exit criteria |
|---|---|---|
| **DE0** Display and input, **done** 2026-12-29 | `/dev/dri/card0` with one connector, one CRTC and dumb buffers over the GOP framebuffer; evdev for PS/2 keyboard and mouse | A test program in the guest sets a mode, flips two dumb buffers and reads injected key and pointer events; the same program passes on Linux |
| **DE1** First compositor, **done** 2026-12-30 | Minimal `/sys`, libudev-zero, libseat, cage and then labwc under pixman | A Wayland client commits a known pattern and it is read back; killing the client leaves the compositor running |
| **DE2** Session selection, **done** 2026-12-31 | Session files, defaults, the failure path, Xwayland | Each of `text` and a bare labwc session starts from its setting; a session made to crash reaches the text console; an X11 client displays |
| **DE3** Xfce | D-Bus, session services, the desktop on the F3 root | The session starts, a terminal opens and runs a command, the session logs out and returns cleanly |
| **DE4** KDE Plasma | elogind, Mesa llvmpipe, Qt | The same scenario as DE3 |
| **DE5** GNOME | Whatever DE4 left open, and its service dependencies | The same scenario as DE3, or a written decision not to support it |

### DE0, as it stands

**Input is done** (2026-12-29). `/dev/input/event0` is the keyboard and `event1`
the mouse, each there when its device is, `root:input` and 0660: whoever may read
them reads what is typed. The drivers report from their interrupts to
`kernel/io/evdev.c`, which keeps a queue for each open description;
`kernel/abi/files/evdev.c` is the file, with the requests libevdev makes. The
console goes on taking its characters from the keyboard's driver, until a program
takes the keyboard for itself (`EVIOCGRAB`). A reader that does not read is told
`SYN_DROPPED`, as on Linux. Not there: absolute axes, lights, and setting the
repeat rate. Host tests `test_evdev` and `t_evdev`, sabotage `io-evdev.txt` and
`abi-evdev.txt`.

**The screen is done** (2026-12-29). `/dev/dri/card0`, `root:video` and 0660, is
the firmware's framebuffer as a DRM device (`kernel/abi/files/drm.c`): one
connector, one encoder, one CRTC, one primary plane and the one mode there is. A
program makes dumb buffers, maps them and draws; what it shows is copied to the
screen at `SETCRTC`, at a page flip and at `DIRTYFB`, and a flip's event comes at
the end of its frame, sixty to a second. The console keeps what it is told while a
program has the screen and draws itself again whole when the last framebuffer goes,
so a program that dies leaves a usable machine. Not there: atomic mode setting, a
hardware cursor, PRIME, and a vertical blank to wait for, since the firmware's
framebuffer has none. Host tests `t_drm` and the lending part of `test_gui`,
sabotage `abi-drm.txt` and `io-gui-lend.txt`.

**The gate looks at the screen.** `DE0.ELF` (`tests/linux/drm_de0.c`, written
against Linux's headers alone) shows two buffers and waits for a key and a pointer
move; the gate reads each buffer back from QEMU's screen dump, by the colours of its
quarters, sends the key and the move through QEMU's monitor, and looks once more to
see that the console is back (`de0_screen_not_shown`, `de0_console_not_back`,
`de0_program_failed`; `abi-drm-boot.txt`).

**The same program passes on Linux** (2026-12-29), which closes DE0: the same
binary on Ubuntu's 6.8 kernel with virtio-gpu, i8042 and psmouse, sent the same key
and move, with the same two buffers read back from the screen. It is
`scripts/dev/de0-on-linux.py`, run by hand on an unpacked kernel package when the
program changes; WSL's own kernel has no display driver.

### DE1, as it stands

**`/sys` is there** (2026-12-29), read-only, mounted by the manifest: the keyboard,
the mouse and the card with its connector, under `/sys/class`, `/sys/dev/char` and
`/sys/devices`, with the links, `uevent` files and capability bitmaps libudev-zero
and libdrm read, in the shape a Linux 6.8 machine with an i8042 gives them
(`kernel/fs/sysfs.c`, one table). A node is there while its device is, and what the
kernel does not know is not a node. Host test `t_sysfs`, which follows every link in
the tree; the gate reads two files through BusyBox (`sysfs_devices_not_found`);
sabotage `fs-sysfs.txt` and `fs-sysfs-boot.txt`.

**A buffer goes from one open of the card to another, and the screen sleeps**
(2026-12-29), the two things wlroots asks of a card that DE0's program did not:
PRIME, a buffer as a descriptor that maps and holds it, taken back as a handle by
any client that is given it; and the connector's `DPMS` property, where asleep is
black, a mode set wakes it and so does the program's end. Host test `t_drm_prime`,
sabotage `abi-drm-prime.txt`. In the boot, `drm_de0.c` makes its second buffer at
another open of the card, draws in it through the descriptor and hands it over, and
the gate sees it on the screen (`abi-drm-boot.txt`). With this change the program
has not been run again on Linux.

**cage and labwc run** (2026-12-30), from Alpine Linux's packages: musl like our own
programs, so what the kernel lacked showed before anything was built here. seatd
hands out the card and the input devices, wlroots draws with pixman into dumb
buffers, and a client puts a window on the screen; killed, it leaves the compositor
running. `scripts/dev/compositor-test.py` fetches the packages, checks their
signatures, boots an image of its own and looks for the pattern on the screen. It is
run by hand: nothing of Alpine's is in an image that is shipped.

The client is `tests/linux/wl_pattern.c`, which speaks the protocol over the socket
with no library. What the first runs found, each fixed:

| Asked for by | What was missing |
|---|---|
| libudev-zero, before it lists a device | a netlink socket for device news |
| libxkbcommon, for the keymap | a shared, read-only mapping of a file on ext4, which was `ENODEV` |
| wlroots, with every mode and frame | hiding the hardware cursor; the refusal lost the frame |

Host tests `t_devnews`, `t_drm_prime` and the mapping's; sabotage `abi-devnews.txt`,
`abi-mmap-shown.txt`, `abi-drm-prime.txt`.

**labwc is built here** (2026-12-30), by `scripts/dev/desktop-build.sh` from
forty-five pinned sources (`desktop-sources.txt`, each held to its SHA-512): labwc
0.8.4, wlroots 0.18, seatd, Xwayland (since 2026-12-31) and all they stand on, static against musl, without
Mesa and libelogind. What goes on a disk is four programs and the files they
read, 19 MB with libinput's quirks and the keyboard layouts. No library is loaded at
run time, so there is no dynamic loader to find and no version to match.
`compositor-test.py built` boots it, looks for the client's window on the screen,
kills the client and asks that labwc be there still; the nightly's *Desktop* job
builds and boots it every night. Its first runs were red twice, for reasons that were
the build's: a program at a fixed address has eight megabytes and labwc is nine, so it
is a static PIE; and libxkbcommon carried the path of the machine that built it, which
the script now refuses.

**DE1 is done.** It is not in the image that is shipped: that comes with DE2, which
gives it a session to start from.

### DE2, as it stands

**Logging in starts a session** (2026-12-30). `login` makes the user's
`/run/user/<uid>` and hands over to `giano-session` (`user/session/giano_session.c`),
which runs as the user. It reads their choice, then the system's; `text`, or no
choice, is the shell as before, and that is the default. Any other name is a file in
`/usr/share/wayland-sessions`, whose `Exec` it runs, with what the session says going
to `/run/user/<uid>/session.log`. A session that ends well is a logout. One that fails
is started again once; a second failure within thirty seconds leaves the user at the
shell with the last thing it said on the screen. If `giano-session` itself is killed
the compositor ends with it (`PR_SET_PDEATHSIG`, added for this).

**The console does not hear a graphic session's keys.** They go to `/dev/input` and
went to the shell's terminal as well, so a password typed in a window would have been
waiting at the next prompt, and Ctrl+C would have killed the compositor.
`giano-session` turns the console's keyboard off with Linux's own request (`KDSKBMODE`,
`K_OFF`), and the next session on the console finds it on, however the last one ended.

**seatd opens the devices**, started by init from a script of the root's, for whoever is
in group `seat`. The user is in `video` too, as with seatd on Linux: wlroots opens the
screen a second time by itself. The accounts the installer makes are in both.

`make-root-tree.py --desktop=<dir>` puts it all on a root. Host test
`verify-session.sh` (ctest `vibeos-session`), `t_evdev`'s and the terminal's; sabotage
`session.txt`, `tty-keyboard.txt`, and cases in `io-evdev.txt` and `abi-tty-fs.txt`.
In the guest, `compositor-test.py session`: an ordinary user logs in, the window is on
the screen, Ctrl+C does nothing to it, the session ends and login asks again; the
second login's session fails twice and the shell answers.

**The font is the console's.** `scripts/make-desktop-font.py` makes a TrueType file of
Spleen, a rectangle for each run of pixels, so the desktop needs no other font and is
drawn as the console is. labwc is given it at twelve points, which are sixteen pixels:
there it is exact, and `compositor-test.py` reads the window's title back from the
screen, letter by letter.

**The released images carry the desktop.** `make-vm-images-linux.sh` takes it from
`GIANO_DESKTOP`, `make-install-image.py` and `make-update.py` from `--desktop`; the
release builds it from the pinned sources and publishes those beside the images, since
the programs are static. The nightly makes the same disk and logs in to it. A user
still gets the shell until they ask: `labwc` in `~/.config/giano/session`, or in
`/etc/giano/session` for everybody.

**X11 programs run through Xwayland** (2026-12-31), which labwc starts when the first of
them connects and which draws in memory, as the rest does. The keyboard's layout goes
to it through `xkbcomp`, a program it runs. `compositor-test.py x11` has a client that
speaks the protocol by itself (`tests/linux/x11_pattern.c`): its window and its title
are read back from the screen, and labwc is there after the client is killed. Without
Xwayland on the disk that test is red. wlroots keeps the path of Xwayland it finds
while being built, which would have been the builder's: the script gives it the disk's,
and refuses a program that names the builder's folder.

**DE2 is done.** Next is DE3.

### DE3, as it stands

**Xfce runs** (2026-12-31), and `xfce-test.py` checks it every night. Its programs are Alpine's own
packages, signatures checked, laid over a production root beside our labwc:
`xfce4-session`, the panel, `xfdesktop`, Thunar, the settings service, `xfce4-terminal`
and D-Bus. An ordinary user logs in, the panel, its menu and the icons are on the
screen, the terminal opens and our shell in it answers `uname -a` and `ls /`, and Log
Out in the menu ends the session with nothing left running and login asking again.
The keyboard is Italian because `startxfce4` reads `/etc/vconsole.conf`.

It asked three things of the kernel (M-417 to M-419): room in tables sized for a
console, `/proc/<pid>/fdinfo`, and packet mode on pseudo-terminals. Its test found a
fourth, that programs had no name in `ps` (M-420).

Its wallpaper stayed black at first, for a reason that is Xfce's: `libxfce4windowing`
before 4.20.4 drops the word that the workspaces are on a screen when it comes before the
screen itself does, and `xfdesktop` then never asks for its picture. Alpine 3.22 has
4.20.3, so that library, and the one it is linked with, are taken from Alpine 3.24. The
test looks for the wallpaper, and was red with the older one.

Under VirtualBox it took 75 seconds from login to the panel; 40 since M-423 to M-425.

**Restart and Shut Down answer** (2026-12-31). Xfce asks them of logind or ConsoleKit on
the system's message bus. init starts that bus, as a user of its own (`messagebus`), and
`giano-powerd` (`user/session/giano_powerd.c`), which is the part of ConsoleKit they are
asked of and no more: whether the machine can be turned off or started again, and doing it
by asking init, as `poweroff` does. The bus lets nobody ask but the users in group `seat`
and root. Root was left out until 2027-01-02, and is the only user of an image just
downloaded: there Restart only logged out, which a trial in VirtualBox showed.
`verify-first-boot.py --desktop` asks for Shut Down as root.
Both are started only where the packages bring a `dbus-daemon`. `verify-powerd.sh` tries it
on the build machine over a real bus, someone outside the group included; `xfce-test.py`
asks Xfce for Shut Down and wants the machine off. Sabotage `session-powerd.txt`. KDE
Plasma will want more of logind than this: elogind, at DE4.

**Logging in is graphic too** (2026-12-31). Where `/etc/giano/session` names a desktop,
`login` draws its questions itself, the first boot's new passwords included
(`user/login/screen.c`): one framebuffer of `/dev/dri/card0`, the console's font, and the
console's keyboard. The terminal is asked at the same time, and is all there is where the
screen cannot be taken. A greeter from a package was the alternative: another program to
trust with the password, and a session of its own to draw one form.
Then the screen says that the desktop is loading, until the compositor takes it; and
`giano-splash` (`user/session/giano_splash.c`), which `giano-session` starts beside every
graphic session, goes on with the same picture on the compositor's background layer, where
the desktop's own background comes in front of it. Black is what is left between the two,
a second and a half under QEMU; the picture costs the start two seconds in sixty.
`xfce-test.py` looks for each of them, and types a wrong password first.

What is missing and only said in the log: the accessibility bus, thumbnails, and
suspending.

Left to do: how users get Xfce. One image with it (user, 2027-01-01). `giano-setup` asks
"Desktop" or "Text only" when the medium's system has Xfce and the answer is
`/etc/giano/session`, kept by a reinstallation. No released image has it yet: that wants
the sources of Alpine's packages published beside it.

**Stopping at DE5 is a legitimate outcome.** GNOME is the most tightly bound to
systemd of the three. If it needs an init system Giano OS does not intend to be,
this document should record that and the discussion should say so. It should not
be pursued through a growing set of stubs.

Software rendering is the expected limit for DE4 and DE5 until there is a GPU
path. Their criteria measure whether the session works, and its frame time is
reported rather than gated.

## How it is gated

The GUI is not gated today, and #153 asks how that changes. The rule from
[graphics.md](../graphics.md) stands: no comparison of whole screens, which
would break on every font or theme change.

1. **State, as the boot gate already does.** The compositor is up, its socket
   accepts a client, the session reports ready, no client crashed.
2. **A known pattern, read back.** A small client draws fixed colours in a
   fixed rectangle. The gate reads that rectangle from QEMU's screen dump and
   compares it within a tolerance. This catches black screens, a wrong pixel
   format and a wrong pitch, the failures `graphics.md` says nothing would
   catch now.
3. **Injected input.** QEMU sends a key and a pointer move; the client reports
   receiving them.
4. **Differential.** The DE0 program prints what the DRM and evdev interfaces
   answered, and the output is compared with the same program on Linux, the way
   the corpus compares workloads.

DE0 to DE2 belong on every push once they exist. DE3 to DE5 are too heavy for
that and belong in the nightly. Each gate is shown red by sabotage before it is
trusted: swap the pixel format, drop an input event, make the session crash.

## Not in scope

- GPU acceleration, multiple outputs, HiDPI, multi-seat, remote desktop.
- Hotplug of displays or input devices.
- Display managers and graphical login.
- A native X server on KMS.
- systemd as Giano OS's init.
- Applications' own sandboxes (Flatpak and similar), which wait for the security step.

## Decisions for the maintainer

1. Accept Wayland first, with X11 only through Xwayland?
2. Accept labwc on wlroots as the GUI step's compositor? **Yes, 2026-12-29.**
3. Accept libudev-zero and seatd, so no netlink or logind for the first phases?
4. Should the kernel desktop shrink to a console after DE2, as proposed?
5. Is it acceptable that GNOME may end in a decision not to support it?
