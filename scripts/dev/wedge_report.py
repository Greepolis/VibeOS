#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Ask the emulator what a wedged guest is doing, and how it got there.

    python3 scripts/dev/wedge_report.py <monitor-socket> <kernel-elf>

A kernel that has stopped cannot report on itself. That is the whole difficulty
with the intermittent wedge here: the panic path prints a backtrace and dumps
the log ring, and none of it runs, because nothing panicked - the machine simply
went quiet. Every in-guest improvement to logging is invisible in exactly the
case that matters.

So this asks from outside. QEMU's monitor gives each vCPU's registers whether or
not the guest is willing, and its memory reads let the frame chain be walked
from the host side. The result is a real backtrace per core for a guest that has
not executed an instruction in a minute.

Two things make it worth more than it used to be. The kernel image is now built
with frame pointers and debug info, so the chain exists and the addresses
resolve to file and line through addr2line rather than through
nearest-preceding-symbol guessing - which, in a five-thousand-line file where
almost everything is static, is frequently wrong.
"""
import re
import socket
import subprocess
import sys
import time

MAX_FRAMES = 12
CODE_LO = 0x4000000
CODE_HI = 0x5000000


def monitor(path, command, settle=1.5):
    """Send one monitor command and return its output.

    The monitor is a terminal, not a pipe: it echoes what you type, one
    escape-laden keystroke at a time, and the answer arrives after all of that.
    Reading once after a sleep returns the echo, and a parser fed the echo
    produces confident nonsense - this reader first reported that the kernel
    was unmapped on a core that was visibly executing kernel code. So read
    until the prompt comes back, then strip the echo and the escapes.
    """
    del settle
    try:
        s = socket.socket(socket.AF_UNIX)
        s.settimeout(0.5)
        s.connect(path)
    except OSError as exc:
        return f"monitor unreachable: {exc}"

    def drain(deadline):
        buf = b""
        while time.monotonic() < deadline:
            try:
                chunk = s.recv(1 << 16)
            except socket.timeout:
                if buf.rstrip().endswith(b"(qemu)"):
                    break
                continue
            except OSError:
                break
            if not chunk:
                break
            buf += chunk
            if buf.rstrip().endswith(b"(qemu)"):
                break
        return buf

    drain(time.monotonic() + 2.0)          # banner and first prompt
    try:
        s.sendall(command.encode() + b"\n")
    except OSError as exc:
        s.close()
        return f"monitor unreachable: {exc}"
    raw = drain(time.monotonic() + 6.0).decode("utf-8", "replace")
    s.close()

    # Strip terminal escapes, then the echoed command line itself.
    text = re.sub(r"\x1b\[[0-9;]*[A-Za-z]", "", raw)
    text = text.replace("\r", "")
    lines = [ln for ln in text.splitlines()
             if ln.strip() and not ln.strip().startswith(command.split()[0])
             or ":" in ln]
    return "\n".join(lines)


def read_words(path, addr, count, cpu=None):
    """Read `count` 64-bit words of guest memory at a physical address.

    Physical rather than virtual because the kernel lives in the identity map,
    and `xp` does not depend on which CPU's page tables happen to be loaded.

    The monitor prints one line per group:

        0000000004000000: 0x00000000e85250d6 0x17adaf1200000018

    The address carries no 0x prefix and the values do, so every 0x-prefixed
    number on the line is a value. An earlier version of this treated the first
    match as the echoed address and dropped it, which silently shifted every
    word by one - and a frame walk fed shifted words does not fail, it invents
    a plausible-looking chain.

    With `cpu`, a virtual address as that core sees it: a task's kernel stack
    is mapped above the identity map, and read as physical it is nothing, so
    every core stopped inside a system call had "no frame chain".
    """
    if cpu is not None:
        monitor(path, f"cpu {cpu}")     # stays chosen for the next connection
    out = monitor(path, f"{'xp' if cpu is None else 'x'} /{count}gx 0x{addr:x}")
    values = []
    for line in out.splitlines():
        if ":" not in line:
            continue
        values.extend(int(n, 16) for n in re.findall(r"0x([0-9a-f]+)", line))
    return values[:count]


def plausible_code(addr):
    return CODE_LO <= addr < CODE_HI


def plausible_frame(rbp, prev):
    if rbp == 0 or rbp % 8 != 0:
        return False
    if rbp < 0x1000 or rbp >= 0x8000000000:
        return False
    return prev is None or rbp > prev


def walk(path, rbp, cpu):
    """Follow the saved frame pointers, from the host side."""
    frames = []
    prev = None
    for _ in range(MAX_FRAMES):
        if not plausible_frame(rbp, prev):
            break
        words = read_words(path, rbp, 2, cpu)
        if len(words) < 2:
            break
        saved_rbp, ret = words[0], words[1]
        if not plausible_code(ret):
            break
        frames.append(ret)
        prev, rbp = rbp, saved_rbp
    return frames


def symbolize(kernel, addrs):
    if not addrs:
        return {}
    try:
        out = subprocess.run(["addr2line", "-f", "-C", "-e", kernel] +
                             [f"0x{a:x}" for a in addrs],
                             capture_output=True, text=True, check=True).stdout
    except (OSError, subprocess.CalledProcessError):
        return {}
    lines = out.splitlines()
    res = {}
    for i, a in enumerate(addrs):
        name = lines[2 * i] if 2 * i < len(lines) else "?"
        where = lines[2 * i + 1] if 2 * i + 1 < len(lines) else "?"
        res[a] = (name, where.rsplit("/", 1)[-1])
    return res


def kernel_symbols(kernel):
    """name -> address for every symbol in the image, statics included.

    The kernel is identity-mapped, so an address here is also the physical
    address `xp` reads. nm rather than a parse of the ELF: it is already a
    dependency of the tools beside this one."""
    try:
        out = subprocess.run(["nm", kernel], capture_output=True, text=True,
                             check=False).stdout
    except OSError:
        return {}
    syms = {}
    for line in out.splitlines():
        parts = line.split()
        if len(parts) == 3:
            try:
                syms[parts[2]] = int(parts[0], 16)
            except ValueError:
                pass
    return syms


def mm_stats_fields():
    """The field names of vibeos_mm_stats_t, in order. Every field is a
    uint64_t - vibeos_mm_stats_reset clears the struct as an array of them - so
    the order is the layout."""
    import os
    root = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
    try:
        text = open(os.path.join(root, "include", "vibeos", "mm_stats.h"),
                    encoding="utf-8").read()
    except OSError:
        return []
    body = re.search(r"typedef struct[^{]*\{(.*?)\}\s*vibeos_mm_stats_t", text, re.S)
    if not body:
        return []
    fields = []
    for line in body.group(1).splitlines():
        m = re.match(r"\s*uint64_t\s+([a-z_0-9]+)\s*;", line)
        if m:
            fields.append(m.group(1))
    return fields


def symbol_addresses(kernel, name):
    """Every address `name` has in the image - a static defined in several
    files appears once per file, which kernel_symbols' dictionary cannot say."""
    try:
        out = subprocess.run(["nm", kernel], capture_output=True, text=True,
                             check=False).stdout
    except OSError:
        return []
    found = []
    for line in out.splitlines():
        parts = line.split()
        if len(parts) == 3 and parts[2] == name:
            try:
                found.append(int(parts[0], 16))
            except ValueError:
                pass
    return sorted(found)


def irq_rates(monitor_path, kernel):
    """Is a device's interrupt firing while the machine is stopped?

    Each block driver keeps `g_irq_count` beside its `g_vector`. Read twice a
    second apart: a line that nobody acknowledges fires as fast as the core can
    take it, and the count moves by hundreds of thousands while everything else
    stands still. A healthy wedged machine moves it by nothing."""
    import time
    counts = symbol_addresses(kernel, "g_irq_count")
    vectors = symbol_addresses(kernel, "g_vector")
    if not counts:
        return ["[BLACKBOX] irq counters not found"]
    first = [read_words(monitor_path, a & ~7, 1) for a in counts]
    time.sleep(1.0)
    second = [read_words(monitor_path, a & ~7, 1) for a in counts]
    lines = []
    for i, a in enumerate(counts):
        # The vector is the g_vector nearest above this counter, in the same
        # file's .bss - the two are declared together in both drivers.
        vec = [v for v in vectors if 0 < v - a < 0x100]
        vword = read_words(monitor_path, vec[0] & ~7, 1) if vec else []
        v0 = first[i][0] if first[i] else 0
        v1 = second[i][0] if second[i] else 0
        lines.append("[BLACKBOX] irq_count@0x%x vector=0x%x count=%d moved=%d in 1s"
                     % (a, (vword[0] & 0xFFFFFFFF) if vword else 0, v0, v1 - v0))
    return lines


def black_box(monitor_path, kernel):
    """What the memory detectors recorded, read out of a guest that can no longer
    print it (M-060).

    The detectors count and record whether or not the machine survives to
    report; the report is what needs the console, and a machine whose console
    lock is held by a dead core prints nothing. The records are still in
    memory, and the monitor reads memory."""
    lines = []
    syms = kernel_symbols(kernel)
    fields = mm_stats_fields()
    if "g_mm_stats" in syms and fields:
        words = read_words(monitor_path, syms["g_mm_stats"], len(fields))
        nonzero = ["%s=%d" % (f, v) for f, v in zip(fields, words) if v]
        lines.append("[BLACKBOX] mm_stats nonzero: " + (" ".join(nonzero) or "none"))
    else:
        lines.append("[BLACKBOX] mm_stats not found (symbol or header)")
    if "g_poison_reported" in syms and "g_poison_rec" in syms:
        n = read_words(monitor_path, syms["g_poison_reported"] & ~7, 1)
        count = (n[0] >> (8 * (syms["g_poison_reported"] & 7))) & 0xFFFFFFFF if n else 0
        lines.append("[BLACKBOX] poison records: %d" % count)
        if count:
            recs = read_words(monitor_path, syms["g_poison_rec"], 5 * min(count, 8))
            for i in range(0, len(recs) - 4, 5):
                phys, word, found, tag, owners = recs[i:i + 5]
                lines.append("[BLACKBOX]   frame=0x%x word=0x%x found=0x%x freed_by=0x%x owners=%d"
                             % (phys, word, found, tag, owners))
    return lines


def cores_now(monitor_path):
    """Every core's registers, or the reason there are none."""
    dump = monitor(monitor_path, "info registers -a", settle=2.0)
    if dump.startswith("monitor unreachable"):
        return dump

    # Split on the CPU# headings and parse each block on its own. A single
    # regex walking the whole dump with .*? silently skipped cores - it
    # reported two of four, and the two it dropped could have been the ones
    # that mattered. A report that quietly omits half the machine is worse
    # than no report, because it reads like a complete one.
    blocks = re.split(r"^CPU#(\d+)", dump, flags=re.M)
    cores = []
    for i in range(1, len(blocks) - 1, 2):
        num = int(blocks[i])
        body = blocks[i + 1]

        def field(name, text=body):
            m = re.search(name + r"=([0-9a-f]{8,16})", text)
            return int(m.group(1), 16) if m else None

        cores.append({
            "num": num,
            "rip": field("RIP"),
            "rsp": field("RSP"),
            "rbp": field("RBP"),
            "cr3": field("CR3"),
            "raw": body,
        })
    return cores


def place(names, rip):
    """Where a core is. A program's own code is not in the kernel's symbols, and its
    address is all that says which of its loops goes round (WO-127)."""
    name, where = names.get(rip, ("?", "?"))
    return "0x%x" % rip if rip and name.startswith("?") else "%s@%s" % (name, where)


def moving(monitor_path, kernel, samples=8):
    """Is the machine stopped, or going round?

    One look says where each core is and not whether it leaves: a core reading
    the disk for ever looks like one waiting for the disk. So the clock's tick
    and each core's place, a few times a quarter of a second apart."""
    lines, seen = [], []
    syms = kernel_symbols(kernel)
    for _ in range(samples):
        cores = cores_now(monitor_path)
        tick = read_words(monitor_path, syms["g_timer_ticks"], 1) if "g_timer_ticks" in syms else []
        seen.append((tick[0] if tick else 0, cores if isinstance(cores, list) else []))
        time.sleep(0.25)
    names = symbolize(kernel, [c["rip"] for _, cores in seen for c in cores if c["rip"]])
    for tick, cores in seen:
        lines.append("[WEDGE] tick=%d " % tick +
                     " ".join("%d:%s/%x" % (c["num"], place(names, c["rip"]), c["cr3"] or 0)
                              for c in cores))
    return lines


def report(monitor_path, kernel):
    lines = []
    for _ in range(3):
        cores = cores_now(monitor_path)
        if isinstance(cores, str):
            return [f"[WEDGE] {cores}"]
        if cores and all(c["rip"] is not None for c in cores):
            break                      # a dump cut short leaves a core out
    if not cores:
        return ["[WEDGE] monitor gave no CPU state"]

    wanted = [c["rip"] for c in cores if c["rip"] is not None]
    chains = {}
    for c in cores:
        chain = walk(monitor_path, c["rbp"] or 0, c["num"])
        chains[c["num"]] = chain
        wanted.extend(chain)

    names = symbolize(kernel, wanted)

    lines.append("[WEDGE] where each core stopped, and how it got there")
    for ln in monitor(monitor_path, "info status").splitlines():
        if "status:" in ln:
            lines.append("[WEDGE] " + ln.strip())   # paused: the emulator stopped it, not the guest
    for c in cores:
        num, rip, cr3 = c["num"], c["rip"], c["cr3"]
        name, where = names.get(rip, ("?", "?"))
        # rsp too: a core stopped in a recursion, or on a stack it should not
        # be on, says so here and nowhere else (M-108's first boot did).
        lines.append(f"[WEDGE] CPU#{num} rip=0x{(rip or 0):016x} rsp=0x{(c['rsp'] or 0):016x} "
                     f"{name} {where}")
        if rip is None:
            # Not in 64-bit code, so the monitor calls it EIP: a core that
            # faulted three times over, or was reset. All it has to say.
            lines.extend("[WEDGE]    " + ln.strip() for ln in c["raw"].splitlines()[:32] if ln.strip())
        if cr3 is not None:
            # The kernel lives at 0x4000000, which is PML4 entry 0.
            entry = read_words(monitor_path, cr3 & ~0xFFF, 1)
            present = (entry[0] & 1) if entry else -1
            verdict = ("kernel mapped" if present == 1 else
                       "KERNEL NOT MAPPED" if present == 0 else
                       "could not read the table")
            lines.append(f"[WEDGE]    cr3=0x{cr3:016x} pml4[0]={verdict}")
        for depth, ret in enumerate(chains.get(num, [])):
            n2, w2 = names.get(ret, ("?", "?"))
            lines.append(f"[WEDGE]    #{depth} 0x{ret:016x} {n2} {w2}")
        if not chains.get(num):
            lines.append("[WEDGE]    (no frame chain: idle, or stopped in "
                         "assembly with no frame set up)")
    lines.extend(moving(monitor_path, kernel))
    lines.extend(black_box(monitor_path, kernel))
    lines.extend(irq_rates(monitor_path, kernel))
    return lines


def main():
    if len(sys.argv) < 3:
        print(__doc__)
        return 2
    for line in report(sys.argv[1], sys.argv[2]):
        print(line)
    return 0


if __name__ == "__main__":
    sys.exit(main())
