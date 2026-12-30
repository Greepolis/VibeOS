#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Read what scripts/dev/bench.sh measured.

    bench-compare.py <series.jsonl>                 one series
    bench-compare.py <before.jsonl> <after.jsonl>   two, side by side

A series is several runs. A measurement's figure is the median of its runs'
medians, and its spread is how far apart those are: a change is only called one
when both series have three runs or more, no run of one is as good as any run of
the other, and the medians are a tenth apart. From fewer runs only the figures
are printed. Two series not made on the same thing are not compared. What
is slower is said and is never a failure: exit 0, or 2 for files that cannot be
read or compared.
"""
import json
import re
import statistics
import sys

# What may differ between two series that are compared.
FREE = ("commit",)
ENOUGH = 3   # runs of a series, before a difference is called one


def fail(why):
    print("bench-compare=FAIL reason=%s" % why)
    sys.exit(2)


def collect(out, meta, suites, logs):
    """The BENCH lines of the logs, as one file; fails on what is missing or wrong."""
    bad = []
    rows = []
    for run, path in enumerate(logs, 1):
        said = set()        # suites that said anything of a measurement, a skip too
        with open(path, encoding="utf-8", errors="replace") as f:
            text = f.read()
        for line in re.findall(r"BENCH (suite=[^\r\n]*)", text):
            rec = dict(p.split("=", 1) for p in line.split() if "=" in p)
            said.add(rec.get("suite"))
            if rec.get("ok") == "skip":
                continue
            if rec.get("ok") != "1":
                bad.append("run_%d:%s_%s" % (run, rec.get("name"), rec.get("param")))
                continue
            row = {"run": run}
            for k, v in rec.items():
                if k == "ok":
                    continue
                row[k] = v if k in ("suite", "name") else float(v)
            rows.append(row)
        # What the kernel counted meanwhile, beside the times it goes with.
        for line in re.findall(r"BENCH_COUNT (suite=[^\r\n]*)", text):
            rec = dict(p.split("=", 1) for p in line.split() if "=" in p)
            for row in rows:
                if row["run"] == run and all(str(rec.get(k)) == str(row[k]) for k in ("suite", "name")) and \
                        float(rec.get("param", -1)) == row["param"]:
                    row["counted"] = {k: int(v) for k, v in rec.items() if k not in ("suite", "name", "param")}
        for s in suites.split():
            if "BENCH_DONE suite=%s ok=1" % s not in text:
                bad.append("run_%d:%s_did_not_finish" % (run, s))
            elif s not in said:
                bad.append("run_%d:%s_measured_nothing" % (run, s))
    with open(out, "w", encoding="utf-8", newline="\n") as f:
        f.write(json.dumps({"meta": dict(p.split("=", 1) for p in meta.split("|"))}) + "\n")
        for r in rows:
            f.write(json.dumps(r) + "\n")
    if bad:
        fail("wrong_or_missing:%s file=%s" % (",".join(bad), out))


def load(path):
    try:
        with open(path, encoding="utf-8") as f:
            lines = [json.loads(line) for line in f if line.strip()]
        meta = lines[0]["meta"]
    except (OSError, ValueError, IndexError, KeyError) as e:
        fail("unreadable:%s:%s" % (path, e))
    figures = {}
    for r in lines[1:]:
        figures.setdefault((r["suite"], r["name"], int(r["param"])), []).append(r)
    return meta, figures


def ns(v):
    for unit, by in (("ms", 1e6), ("us", 1e3)):
        if v >= by:
            return "%.1f %s" % (v / by, unit)
    return "%.0f ns" % v


def medians(rows):
    return [r["p50"] for r in rows]


def one(path):
    meta, figures = load(path)
    if not figures:
        fail("no_measurements_in:%s" % path)
    print("  ".join("%s=%s" % kv for kv in meta.items()))
    print("%-44s %10s %10s %10s %8s %9s" % ("", "median", "p95", "p99", "spread", "MB/s"))
    for (suite, name, param), rows in figures.items():
        m = statistics.median(medians(rows))
        rate = statistics.median(r["mbps"] for r in rows)
        print("%-44s %10s %10s %10s %7.0f%% %9s" % (
            "%s %s %d" % (suite, name, param), ns(m), ns(statistics.median(r["p95"] for r in rows)),
            ns(statistics.median(r["p99"] for r in rows)),
            100.0 * (max(medians(rows)) - min(medians(rows))) / m if m else 0.0,
            "%.1f" % rate if rate else ""))
        said = counted(rows)
        if said:
            print("    " + said)


def counted(rows):
    """What the kernel counted during a measurement, a run on average."""
    seen = [r["counted"] for r in rows if r.get("counted")]
    total = {}
    for c in seen:
        for k, v in c.items():
            total[k] = total.get(k, 0) + v
    out = []
    for k, v in total.items():
        if k.endswith("_ns"):
            continue
        n = v / len(seen)
        if k.endswith("_n") and v:
            out.append("%s %.0f x %s" % (k[:-2], n, ns(total.get(k + "s", 0) / v)))
        else:
            out.append("%s %.0f" % (k, n))
    return ", ".join(out)


def verdict(before, after):
    """'slower', 'faster' or '' for two lists of medians."""
    a, b = statistics.median(before), statistics.median(after)
    if min(len(before), len(after)) < ENOUGH:
        return ""
    if min(after) > max(before) and b > a * 1.1:
        return "slower"
    if max(after) < min(before) and b < a * 0.9:
        return "faster"
    return ""


def two(a, b):
    (ma, fa), (mb, fb) = load(a), load(b)
    differ = ["%s:%s/%s" % (k, ma.get(k), mb.get(k)) for k in sorted(set(ma) | set(mb))
              if k not in FREE and ma.get(k) != mb.get(k)]
    if differ:
        fail("not_measured_on_the_same_thing:%s" % ",".join(differ).replace(" ", "_"))
    for p, f in ((a, fa), (b, fb)):
        if not any(f.values()):
            fail("no_measurements_in:%s" % p)
    if not set(fa) & set(fb):
        fail("no_measurement_in_common")
    print("%s -> %s" % (ma.get("commit"), mb.get("commit")))
    count = {"slower": 0, "faster": 0, "": 0}
    for key in fa:
        if key not in fb:
            print("%-44s only before" % ("%s %s %d" % key))
            continue
        x, y = medians(fa[key]), medians(fb[key])
        v = verdict(x, y)
        count[v] += 1
        p, q = statistics.median(x), statistics.median(y)
        print("%-44s %10s %10s %+6.0f%% %s" % ("%s %s %d" % key, ns(p), ns(q),
                                               100.0 * (q - p) / p if p else 0.0, v))
    for key in fb:
        if key not in fa:
            print("%-44s only after" % ("%s %s %d" % key))
    runs = min(max(r["run"] for rows in f.values() for r in rows) for f in (fa, fb))
    if runs < ENOUGH:
        print("no_verdict=too_few_runs:%d_of_%d" % (runs, ENOUGH))
    else:
        print("slower=%d faster=%d same=%d" % (count["slower"], count["faster"], count[""]))


def main(argv):
    if len(argv) > 5 and argv[1] == "--collect":
        collect(argv[2], argv[3], argv[4], argv[5:])
    elif len(argv) == 2:
        one(argv[1])
    elif len(argv) == 3:
        two(argv[1], argv[2])
    else:
        print(__doc__)
        sys.exit(2)


if __name__ == "__main__":
    main(sys.argv)
