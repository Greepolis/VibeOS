#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# A line that defined no function is given back once it has run (#308): forty
# thousand of them in a shell that may have 32 MiB.
#   tests/vsh/memory.sh <vsh>
if grep -q __asan_init "$1"; then   # it reserves terabytes, and keeps what is freed
    echo "vsh-memory=skipped: built with AddressSanitizer"
    exit 77
fi
d=$(mktemp -d)
printf 'set x = "%s"\n' "$(printf '%0400d' 0)" > "$d/one"
echo 'func kept { echo kept }' > "$d/two"
out=$(ulimit -v 32768; "$1" -c "source $d/two; set i = 0; while \$i < 40000 { source $d/one; set i = \$(( \$i + 1 )) }; kept" 2>&1)
rm -r "$d"
[ "$out" = kept ] && echo "vsh-memory=ok" || { echo "FAIL:vsh-memory $out" | head -1; exit 1; }
