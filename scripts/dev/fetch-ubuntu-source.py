#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Fetch the source of exact Ubuntu package versions, for a release.

    scripts/dev/fetch-ubuntu-source.py <out-dir> <source>=<version>...

The images carry Ubuntu's static BusyBox, which has glibc linked into it, and
whoever gets the binary is owed the source of that version. Not from apt: the
archive keeps only the newest one, and a binary names the glibc it was built
with, not the one that replaced it. Launchpad keeps them all. Every file is
checked against the SHA-256 its .dsc lists.
"""

import hashlib
import json
import os
import re
import sys
import urllib.parse
import urllib.request

API = "https://api.launchpad.net/1.0/ubuntu/+archive/primary"


def get(url):
    with urllib.request.urlopen(url, timeout=120) as r:
        return r.read()


def fetch(out, name, version):
    q = urllib.parse.urlencode({"ws.op": "getPublishedSources", "source_name": name,
                                "version": version, "exact_match": "true"})
    entries = json.loads(get(API + "?" + q))["entries"]
    if not entries:
        raise SystemExit("no source published for %s %s" % (name, version))
    files = {}
    for url in json.loads(get(entries[0]["self_link"] + "?ws.op=sourceFileUrls")):
        files[os.path.basename(urllib.parse.unquote(urllib.parse.urlparse(url).path))] = get(url)
    dsc = next(n for n in files if n.endswith(".dsc"))
    text = files[dsc].decode("utf-8")
    sums = re.search(r"^Checksums-Sha256:\n((?: .*\n)+)", text, re.M)
    listed = {f: h for h, _, f in (line.split() for line in sums.group(1).splitlines())}
    if set(listed) != set(files) - {dsc}:
        raise SystemExit("%s: the files are not the ones the .dsc lists" % name)
    for f, h in listed.items():
        if hashlib.sha256(files[f]).hexdigest() != h:
            raise SystemExit("%s: wrong checksum" % f)
    for f, data in files.items():
        with open(os.path.join(out, f), "wb") as o:
            o.write(data)
        print("%s %d" % (f, len(data)))


def main():
    if len(sys.argv) < 3:
        raise SystemExit(__doc__.strip().splitlines()[2].strip())
    os.makedirs(sys.argv[1], exist_ok=True)
    for spec in sys.argv[2:]:
        name, _, version = spec.partition("=")
        fetch(sys.argv[1], name, version)


if __name__ == "__main__":
    main()
