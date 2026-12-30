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
print("runners-tests=%s" % ("FAIL reason=" + ",".join(bad) if bad else "ok"))
sys.exit(1 if bad else 0)
