#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""What the boot runners and the benchmark reader answer when what they ran
failed or said nothing (#302, #305): a script that asks them reads the exit
status, not the text."""
import os
import shutil
import subprocess
import sys
import tempfile
from xml.etree import ElementTree  # nosemgrep: python.lang.security.use-defused-xml.use-defused-xml

HERE = os.path.dirname(os.path.abspath(__file__))
# The gate's stand-in: boot N fails, says nothing, or passes, as WANT has it.
GATE = """import os
n = os.environ.get("VIBEOS_SMOKE_ID")
count = open("boots", "a"); count.write("x"); count.close()
k = int(n) if n else os.path.getsize("boots")
want = os.environ["WANT"][k - 1]
if want != "-":
    s = "-" + n if n else ""
    open("qemu-cli-serial%s.log" % s, "w").close()
    with open("qemu-cli-summary%s.txt" % s, "w") as f:
        f.write("reason=%s\\n" % ("cli_and_network_verified" if want == "p" else "guest_wedged"))
elif not n and os.path.exists("qemu-cli-summary.txt"):
    os.remove("qemu-cli-summary.txt")
"""
bad = []


def runner(name, want, args):
    with tempfile.TemporaryDirectory() as d:
        os.makedirs(d + "/scripts/dev")
        shutil.copy(os.path.join(HERE, name), d + "/scripts/dev/")
        with open(d + "/scripts/qemu-cli-smoke-linux.py", "w") as f:
            f.write(GATE)
        r = subprocess.run(["bash", d + "/scripts/dev/" + name, "build", str(len(want))] + args, capture_output=True,
                           text=True, env=dict(os.environ, WANT=want))
        clean = "clean=%d/%d\n" % (want.count("p"), len(want))
        if (r.returncode == 0) != (set(want) == {"p"}) or clean not in r.stdout:
            bad.append("%s_%s_answered_%d" % (name, want, r.returncode))


def collect(log, ok):
    with tempfile.TemporaryDirectory() as d:
        with open(d + "/log", "w") as f:
            f.write(log)
        r = subprocess.run([sys.executable, HERE + "/bench-compare.py", "--collect", d + "/out", "commit=x", "sched",
                            d + "/log"], capture_output=True, text=True)
        if (r.returncode == 0) != ok:
            bad.append("collect_answered_%d_to:%s" % (r.returncode, log.split()[0] + log.split()[-1]))
        if not log.count(" ok=1 p50"):
            r = subprocess.run([sys.executable, HERE + "/bench-compare.py", d + "/out"], capture_output=True)
            if r.returncode == 0:
                bad.append("an_empty_series_was_printed")


for want in ("pp", "pf", "p-", "ff"):
    runner("boots.sh", want, ["2"])
    runner("repeat-boot.sh", want, [])
ROW = "BENCH suite=sched name=a param=1 ok=1 p50=1 p95=1 p99=1 mbps=0\n"
DONE = "BENCH_DONE suite=sched ok=1\n"
collect(ROW + DONE, True)
collect("BENCH suite=sched name=a param=1 ok=skip\n" + DONE, True)
collect(DONE, False)
collect(ROW.replace("sched", "fs") + DONE, False)
collect(ROW, False)


# The readers and drivers of 2026-12-30's review (#310 to #333): what each
# answers when there was nothing to answer from.
def tool(name, args, want, stdin="", env=None, says=""):
    r = subprocess.run([sys.executable if name.endswith(".py") else "bash", os.path.join(HERE, name)] + args,
                       input=stdin, capture_output=True, text=True, timeout=60, env=dict(os.environ, **(env or {})))
    if r.returncode != want or says not in r.stdout + r.stderr:
        bad.append("%s_answered_%d_not_%d:%s" % (name, r.returncode, want, " ".join((r.stdout + r.stderr).split())[-160:]))


def series(path, name):
    logs = []
    for i in range(3):
        logs.append("%s.%d" % (path, i))
        with open(logs[-1], "w") as f:
            f.write(ROW.replace("name=a", "name=" + name) + DONE)
    tool("bench-compare.py", ["--collect", path, "commit=x", "sched"] + logs, 0)


def soak_log(path, rounds, lost):
    with open(path, "w") as f:
        f.write("FRAMES_AT_USERLAND_START=0x%016x\nSTRESS_OK rounds=%d\n" % (1000, rounds) +
                "FRAMES_AT_USERLAND_DONE=0x%016x cache_resident=0x%016x\n" % (1000 - lost, 0) +
                "[MM] SWAP slots=0x%016x allocated=0x%016x peak=0x%016x\n" % (8, 0, 1) +
                "[MM] SWAP_ROUNDTRIP swap round trip OK\n" +
                "[MM] SWAP MUSTBEZERO double_free=0x%016x out_of_range=0x%016x slot_leaked=0x%016x\n" % (0, 0, 0) +
                "[CONSOLE] MUSTBEZERO bad_unlocks=0x%016x stuck=0x%016x\n" % (0, 0))
    return path


# A QEMU that says `STUB_ERR`, serves the socket it was given and does as told.
QEMU = """#!%s
import os, socket, sys, time
a = " ".join(sys.argv)
sys.stderr.write(os.environ["STUB_ERR"] + "\\n"); sys.stderr.flush()
mon = "unix:" in a
path = a.split("unix:" if mon else "path=")[1].split(",")[0]
s = socket.socket(socket.AF_UNIX); s.bind(path); s.listen(1)
c = s.accept()[0]
if mon:
    c.sendall(b"QEMU monitor\\r\\n(qemu) ")
    while True:
        line = c.recv(4096)
        if not line:
            break
        if b"screendump" in line and os.environ["STUB_DUMP"] == "1":
            with open(line.split()[1], "wb") as f:
                f.write(b"P6 64 64 255\\n" + bytes(range(256)) * 48)
        c.sendall(b"" if b"screendump" not in line or os.environ["STUB_DUMP"] == "1" else b"Error: no\\r\\n")
        c.sendall(b"(qemu) ")
    time.sleep(30)
c.sendall(b"early words\\n")
c.close()
sys.exit(3)
""" % sys.executable

with tempfile.TemporaryDirectory() as d:
    series(d + "/a", "one")
    series(d + "/b", "two")
    tool("bench-compare.py", [d + "/a", d + "/b"], 2, says="no_measurement_in_common")
    tool("bench-compare.py", [d + "/a", d + "/a"], 0, says="same=1")

    low, high = soak_log(d + "/low", 120, 20), soak_log(d + "/high", 12000, 24)
    tool("soak-report.py", [low, high], 0)
    tool("soak-report.py", [low], 3)
    tool("soak-report.py", [low, low], 3)
    tool("soak-report.py", [low, soak_log(d + "/leak", 12000, 900)], 1)

    tool("symbolize.py", [d + "/no-build"], 2, stdin="[BT] rip=0x1234\n", says="0x1234")
    for n in ("0", "00", "-1", "two"):
        tool("ltp-run.sh", [d, "open01"], 2, env={"VIBEOS_LTP_BATCH": n}, says="from 1 up")

    os.makedirs(d + "/bin")
    with open(d + "/bin/qemu-system-x86_64", "w") as f:
        f.write(QEMU)
    shutil.copymode(os.path.realpath(sys.executable), d + "/bin/qemu-system-x86_64")
    env = {"PATH": d + "/bin:" + os.environ["PATH"], "STUB_ERR": "a word from qemu", "STUB_DUMP": "1"}
    picture = d + "/out.ppm"
    tool("screenshot.py", [d, picture, "1"], 0, env=env, says="has content")
    tool("screenshot.py", [d, picture, "1"], 1, env=dict(env, STUB_DUMP="0"), says="Error: no")

    sys.path.insert(0, os.path.dirname(HERE))
    with open(d + "/img", "w") as f:
        f.write("x")
    # Its firmware is looked for before the stub runs: any file will do here.
    code = ("import importlib.util, sys\n"
            "s = importlib.util.spec_from_file_location('m', %r)\n"
            "m = importlib.util.module_from_spec(s); s.loader.exec_module(m)\n"
            "m.find_ovmf_pair = lambda: (%r, %r)\n"
            "sys.argv = ['x', %r, 'NEVER', '40']; sys.exit(m.main())\n"
            % (os.path.dirname(HERE) + "/qemu-boot-image-linux.py", d + "/img", d + "/img", d + "/img"))
    r = subprocess.run([sys.executable, "-c", code], capture_output=True, text=True, timeout=60,
                       env=dict(os.environ, **env))
    if r.returncode != 1 or "qemu exited 3" not in r.stderr or "a word from qemu" not in r.stderr:
        bad.append("an_image_boot_that_died_said:" + " ".join(r.stderr.split())[-160:])

import make_ova  # noqa: E402  (found beside the scripts, above)

odd = 'Research & "Test" <1>|'
tree = ElementTree.fromstring(make_ova.OVF_TEMPLATE.format(
    name=make_ova.xml(odd), disk_name="d", disk_size=1, machine_uuid="u", disk_uuid="u", disk_uuid_plain="u",
    capacity=1, cpus=1, memory=1).encode())
if not any(e.text == odd for e in tree.iter()) or not any(odd in e.attrib.values() for e in tree.iter()):
    bad.append("an_ova_name_was_not_kept")
if make_ova.vmx(odd) != 'Research & |22Test|22 <1>|7C' or make_ova.slug("../R&D x") != "rd":
    bad.append("a_vmx_name_or_file_name:" + make_ova.vmx(odd) + make_ova.slug("../R&D x"))

print("runners-tests=%s" % ("FAIL reason=" + ",".join(bad) if bad else "ok"))
sys.exit(1 if bad else 0)
