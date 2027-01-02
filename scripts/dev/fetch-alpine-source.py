#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Fetch the source of exact Alpine packages, for a release.

    scripts/dev/fetch-alpine-source.py <out-dir> <packages.txt>

The released images carry Xfce from Alpine's packages, and whoever gets a binary is owed the
source it was built from. packages.txt is what xfce-test.py fetch leaves: a package, its
version, the recipe it comes from and the commit of Alpine's aports it was built at. Each
recipe is taken at that commit, with its patches, and has to say that version. What it is
built from comes from Alpine's own store, or else from where the recipe says, and is held to
the recipe's SHA-512. A source that is missing is an error and not a warning: the images must
not go out without it.

A recipe is a shell script and is run to know what it names, with an empty environment; its
functions, which build, are not called. Prints alpine-source=ok."""

import concurrent.futures
import hashlib
import os
import re
import subprocess
import sys
import tempfile
import urllib.parse
import urllib.request

APORTS = "https://github.com/alpinelinux/aports.git"
STORE = "https://distfiles.alpinelinux.org/distfiles/%s/%s"
ASK = r"""
. ./APKBUILD > /dev/null 2>&1
printf '%s-r%s\n' "$pkgver" "$pkgrel"
printf '%s\n' "$license" | tr '\n' ' '; echo
echo "--"
printf '%s\n' $source
echo "--"
printf '%s\n' "$sha512sums"
"""


def recipes(path):
    """{(origin, commit): (version, packages)}, from packages.txt."""
    out = {}
    with open(path) as f:
        for line in f:
            name, version, origin, commit, _ = line.split()
            if not re.fullmatch("[0-9a-f]{40}", commit) or not re.fullmatch(r"[\w.+-]+", origin):
                raise SystemExit("packages.txt: %r" % line)
            was = out.setdefault((origin, commit), (version, []))
            if was[0] != version:
                raise SystemExit("%s: %s and %s of one commit" % (origin, was[0], version))
            was[1].append(name)
    if not out:
        raise SystemExit("packages.txt names nothing")
    return out


def git(repo, *args):
    return subprocess.run(["git", "-C", repo, *args], check=True, stdout=subprocess.PIPE, text=True).stdout


def take_recipe(repo, origin, commit, to):
    """The recipe's directory, as it was at that commit."""
    git(repo, "fetch", "-q", "--depth=1", "--filter=blob:none", "origin", commit)
    for part in ("main", "community"):
        if git(repo, "ls-tree", commit, "%s/%s" % (part, origin)):
            os.makedirs(to)
            # A checkout asks for all its files at once; an archive would ask for them one by one.
            git(repo, "--work-tree=" + os.path.abspath(to), "checkout", "-q", "-f", commit, "--", "%s/%s" % (part, origin))
            return os.path.join(to, part, origin)
    raise SystemExit("%s: no such recipe at %s" % (origin, commit))


def parse(text):
    """What ASK printed: the version, the licence, [(file, where or None)], {file: sha512}."""
    head, source, sums = text.split("\n--\n")
    version, licence = head.split("\n")[:2]
    files = []
    for s in source.split():
        name, _, url = s.rpartition("::")
        remote = re.match(r"[a-z+]+://", url)
        files.append((name or (url.rsplit("/", 1)[-1] if remote else url), url if remote else None))
    listed = {n: h for h, n in (line.split() for line in sums.strip().splitlines())}
    return version, licence.strip(), files, listed


def read(recipe):
    env = {"PATH": "/usr/bin:/bin", "CARCH": "x86_64", "CTARGET_ARCH": "x86_64", "srcdir": "/nonexistent"}
    # Alpine's own shell: one of them has a slip that BusyBox's takes, and bash stops reading there.
    return parse(subprocess.run(["busybox", "sh", "-c", ASK], cwd=recipe, env=env, check=True, stdout=subprocess.PIPE, text=True).stdout)


def download(name, url, want, releases):
    """The bytes the recipe's sum is of, from the first place that has them."""
    said = []
    for u in [STORE % (r, urllib.parse.quote(name)) for r in releases] + [url]:
        for _ in range(2):
            try:
                with urllib.request.urlopen(u, timeout=120) as r:
                    data = r.read()
            except (OSError, ValueError) as e:
                said.append("%s: %s" % (u, e))
                continue
            if hashlib.sha512(data).hexdigest() == want:
                return data
            said.append(u + ": not the file the recipe names")
            break
    raise LookupError("; ".join(said))


def one(key, want, recipe, releases):
    """Puts beside the recipe what it is built from. -> (bytes fetched, licence)"""
    version, licence, files, listed = read(recipe)
    if version != want:
        raise LookupError("the recipe is of %s and the package of %s" % (version, want))
    total = 0
    for name, url in files:
        if name not in listed:
            raise LookupError(name + " has no sum")
        path = os.path.join(recipe, name)
        if url is None:
            with open(path, "rb") as f:
                if hashlib.sha512(f.read()).hexdigest() != listed[name]:
                    raise LookupError(name + " is not the one the recipe names")
            continue
        data = download(name, url, listed[name], releases)
        with open(path, "wb") as f:
            f.write(data)
        total += len(data)
    return total, licence


def main(argv):
    if len(argv) != 3:
        raise SystemExit(__doc__.strip().splitlines()[2].strip())
    out, want = argv[1], recipes(argv[2])
    releases = ("v3.22", "v3.24", "edge")       # xfce-test.py's two, and where a file is first
    os.makedirs(out, exist_ok=True)
    with tempfile.TemporaryDirectory() as repo:
        git(repo, "init", "-q")
        git(repo, "remote", "add", "origin", APORTS)
        at = {k: take_recipe(repo, *k, os.path.join(out, "%s-%s" % (k[0], want[k][0]))) for k in sorted(want)}
    bad, total, lines = [], 0, []
    with concurrent.futures.ThreadPoolExecutor(8) as pool:
        jobs = {k: pool.submit(one, k, want[k][0], at[k], releases) for k in at}
        for (origin, commit), job in jobs.items():
            version, names = want[origin, commit]
            try:
                n, licence = job.result()
            except (LookupError, OSError, ValueError, subprocess.CalledProcessError) as e:
                bad.append("%s %s: %s" % (origin, version, e))
                continue
            total += n
            lines.append("%s %s\n    packages: %s\n    licence: %s\n    aports: %s\n" %
                         (origin, version, " ".join(sorted(names)), licence, commit))
    with open(os.path.join(out, "PACKAGES"), "w", newline="\n") as f:
        f.write("".join(lines))
    for b in bad:
        print(b)
    print("alpine-source=%s recipes=%d mb=%.1f missing=%d" % ("FAILED" if bad else "ok", len(at), total / 1048576, len(bad)))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
