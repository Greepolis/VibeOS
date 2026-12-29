# SPDX-License-Identifier: GPL-3.0-or-later
# Programs, most of which drive another through a pseudo-terminal of their own,
# run side by side by the boot's self-test (kernel/arch/x86_64/userland.c) as
# /usr/lib/giano/test/PTYGRP.SH: login (docs/shell/s2.md), vsh's job control
# (s4.md), and FinalCommander's two builds (S7, the Windows one through the NT
# personality). One after another they took about 22 s, nearly all of it each
# waiting on its own clock (2026-12-06).
#
# A script rather than one typed line because the native shell cuts a line
# that long into two commands. None of them reads the console: a background
# job of a non-interactive sh has /dev/null for input, so the self-test's
# keystrokes stay for the commands after this one. FCMDT names the build it
# drove at the end of its verdict, which is how the gate tells them apart.
T=/usr/lib/giano/test
# The signal tests too: they drive no terminal, and the gate reads them by
# their own lines. Not THREADS: its race rounds took 3 s alone and 15 s here,
# and the group waits for the slowest.
$T/SIGNAL.ELF &
# The screen and the input devices (DE0): it mostly waits for the gate to look at
# the screen and press a key. Where nobody does, it gives up after 30 s.
[ -x $T/DE0.ELF ] && $T/DE0.ELF &
# What a compositor reads to find them (DE1), as the gate compares it.
B=/usr/bin/busybox
echo "DE1_SYS $($B cat /sys/class/input/event0/device/capabilities/ev /sys/dev/char/226:0/uevent | $B tr '\n' ' ')"
$T/LOGINT.ELF &
$T/VSHJOBS.ELF /usr/bin/vsh &
$T/FCMDT.ELF /usr/bin/fcmd &
$T/FCMDT.ELF /usr/lib/windows/system32/fcmd.exe &
wait
