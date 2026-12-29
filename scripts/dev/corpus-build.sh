#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Download, verify and build the corpus's third-party programs with musl.
#
#   scripts/dev/corpus-build.sh [build-dir] [--no-ltp]
#
# Sources are pinned in tests/corpus/sources.txt and cached outside the tree
# (${CORPUS_CACHE:-~/.cache/vibeos-corpus}); a file whose SHA-256 differs from
# the pin is refused, not built. Everything is static and linked against musl,
# like the test programs the boot gate already runs:
#
#   <build>/corpus/sqlite3        the SQLite shell
#   <build>/corpus/lua            the Lua interpreter
#   <build>/corpus/ltp/<test>     LTP's syscall tests that build against musl
#   <build>/corpus/ltp-built.txt  <syscall-dir>/<test> for each of them
#
# LTP's configure wants pkg-config for optional libraries; a stand-in that finds
# none is put on PATH, so those tests are simply left out. Linux's own headers
# are made visible *after* musl's (-idirafter), because the tests include
# <linux/...> and musl ships none.
set -uo pipefail
cd "$(dirname "$0")/../.."
ROOT=$(pwd)
BUILD=${1:-build-gcc-Release}
NO_LTP=0
[ "${2:-}" = "--no-ltp" ] && NO_LTP=1
case "$BUILD" in /*) ;; *) BUILD="$ROOT/$BUILD" ;; esac
CACHE=${CORPUS_CACHE:-$HOME/.cache/vibeos-corpus}
OUT="$BUILD/corpus"
SRC="$OUT/src"
mkdir -p "$CACHE" "$OUT" "$SRC"

command -v musl-gcc > /dev/null || { echo "corpus-build: musl-gcc not installed"; exit 2; }

fetch() {   # name -> path of the verified archive
    local line url sum file
    line=$(grep -E "^$1 \|" "$ROOT/tests/corpus/sources.txt") || { echo "no source $1" >&2; return 1; }
    url=$(echo "$line" | cut -d'|' -f2 | tr -d ' \r')
    sum=$(echo "$line" | cut -d'|' -f3 | tr -d ' \r')
    file="$CACHE/$(basename "$url")"
    if [ ! -f "$file" ]; then
        curl -sSfL -o "$file.part" "$url" && mv "$file.part" "$file" || return 1
    fi
    if [ "$(sha256sum "$file" | cut -d' ' -f1)" != "$sum" ]; then
        echo "corpus-build: $file does not match its pinned sha256 - refusing it" >&2
        return 1
    fi
    echo "$file"
}

rc=0

# ---- SQLite: the amalgamation and its shell ----
if f=$(fetch sqlite); then
    rm -rf "$SRC/sqlite" && mkdir -p "$SRC/sqlite"
    python3 -m zipfile -e "$f" "$SRC/sqlite"
    d=$(dirname "$(find "$SRC/sqlite" -name sqlite3.c | head -1)")
    # No extension loading (no dlopen in a static musl binary) and no threads
    # (the shell does not use them): the program as a single-threaded file user.
    if musl-gcc -O2 -static -DSQLITE_OMIT_LOAD_EXTENSION -DSQLITE_THREADSAFE=0 \
            "$d/shell.c" "$d/sqlite3.c" -o "$OUT/sqlite3" -lm > "$OUT/sqlite.log" 2>&1; then
        echo "corpus-build: sqlite3 ok"
    else
        echo "corpus-build: sqlite3 FAILED (see $OUT/sqlite.log)"; rc=1
    fi
    # And against glibc, dynamically linked (docs/abi/ L3 step 6): the host's
    # compiler and the host's C library, whose loader maps libc.so.6 with
    # MAP_FIXED over a range it reserved - the program L3 was for.
    if gcc -O2 -DSQLITE_OMIT_LOAD_EXTENSION -DSQLITE_THREADSAFE=0 \
            "$d/shell.c" "$d/sqlite3.c" -o "$OUT/sqlite3-glibc" -lm >> "$OUT/sqlite.log" 2>&1; then
        echo "corpus-build: sqlite3-glibc ok"
    else
        echo "corpus-build: sqlite3-glibc FAILED (see $OUT/sqlite.log)"; rc=1
    fi
else
    rc=1
fi

# ---- Lua ----
if f=$(fetch lua); then
    rm -rf "$SRC/lua" && mkdir -p "$SRC/lua"
    tar xzf "$f" -C "$SRC/lua"
    d=$(find "$SRC/lua" -maxdepth 1 -type d -name 'lua-*' | head -1)
    if make -s -C "$d" posix CC="musl-gcc -static" > "$OUT/lua.log" 2>&1; then
        cp "$d/src/lua" "$OUT/lua"
        echo "corpus-build: lua ok"
    else
        echo "corpus-build: lua FAILED (see $OUT/lua.log)"; rc=1
    fi
    if make -s -C "$d" clean >> "$OUT/lua.log" 2>&1 &&
            make -s -C "$d" posix CC=gcc >> "$OUT/lua.log" 2>&1; then
        cp "$d/src/lua" "$OUT/lua-glibc"
        echo "corpus-build: lua-glibc ok"
    else
        echo "corpus-build: lua-glibc FAILED (see $OUT/lua.log)"; rc=1
    fi
else
    rc=1
fi

# ---- bash (docs/shell/s5.md step 2): the real one, static against musl ----
if f=$(fetch bash); then
    rm -rf "$SRC/bash" && mkdir -p "$SRC/bash"
    tar xzf "$f" -C "$SRC/bash"
    d=$(find "$SRC/bash" -maxdepth 1 -type d -name 'bash-*' | head -1)
    # Its own malloc assumes things about sbrk that musl's static binary does
    # not promise, and no curses: readline falls back on its termcap stand-in.
    if (cd "$d" && CC=musl-gcc CFLAGS='-O2 -std=gnu17' LDFLAGS=-static ./configure \
            --without-bash-malloc --disable-nls --enable-static-link --without-curses &&
            make -j"$(nproc)") > "$OUT/bash.log" 2>&1; then
        cp "$d/bash" "$OUT/bash" && strip "$OUT/bash"
        echo "corpus-build: bash ok"
    else
        echo "corpus-build: bash FAILED (see $OUT/bash.log)"; rc=1
    fi
else
    rc=1
fi

# ---- e2fsprogs (docs/filesystems/hierarchy/f3.md step 4): e2fsck, mke2fs, and
# debugfs, with which giano-install writes the accounts (f4.md step 3) ----
# Static against musl, as bash is. Its configure insists on pkg-config, for
# libraries it then builds itself when they are not found - the same stand-in
# LTP's gets. No FUSE and no uuidd.
rm -f "$OUT/e2fsck" "$OUT/mke2fs" "$OUT/debugfs"
if f=$(fetch e2fsprogs); then
    rm -rf "$SRC/e2fsprogs" && mkdir -p "$SRC/e2fsprogs"
    tar xzf "$f" -C "$SRC/e2fsprogs"
    d=$(find "$SRC/e2fsprogs" -maxdepth 1 -type d -name 'e2fsprogs-*' | head -1)
    stub="$OUT/stub-bin"
    mkdir -p "$stub"
    printf '#!/bin/sh
case "$1" in --version) echo 0.29.2; exit 0 ;; --atleast-pkgconfig-version*) exit 0 ;; esac
exit 1
' > "$stub/pkg-config"
    chmod +x "$stub/pkg-config"
    if (cd "$d" && export PATH="$stub:$PATH" &&
            CC=musl-gcc CFLAGS='-O2 -idirafter /usr/include -idirafter /usr/include/x86_64-linux-gnu'             LDFLAGS=-static ./configure --disable-nls --disable-fuse2fs --disable-uuidd             --disable-elf-shlibs --disable-imager --disable-resizer             --disable-defrag --without-libarchive &&
            make -j"$(nproc)" libs && make -j"$(nproc)" -C e2fsck e2fsck &&
            make -j"$(nproc)" -C misc mke2fs && make -j"$(nproc)" -C debugfs debugfs) > "$OUT/e2fsprogs.log" 2>&1; then
        cp "$d/e2fsck/e2fsck" "$OUT/e2fsck" && strip "$OUT/e2fsck"
        cp "$d/misc/mke2fs" "$OUT/mke2fs" && strip "$OUT/mke2fs"
        cp "$d/debugfs/debugfs" "$OUT/debugfs" && strip "$OUT/debugfs"
        echo "corpus-build: e2fsprogs ok"
    else
        echo "corpus-build: e2fsprogs FAILED (see $OUT/e2fsprogs.log)"; rc=1
    fi
else
    rc=1
fi

# ---- FinalCommander (docs/shell/s7.md): the release binaries, not built here ----
# Rust, and no Rust toolchain is assumed; the source is the submodule
# third_party/FinalCommander, at the same tag, to read them against.
rm -f "$OUT/fcmd" "$OUT/fcmd.exe"
if f=$(fetch fcmd-linux); then
    tar xzf "$f" -C "$OUT" ./fcmd && chmod 755 "$OUT/fcmd" && echo "corpus-build: fcmd ok" ||
        { echo "corpus-build: fcmd FAILED"; rc=1; }
else
    rc=1
fi
if f=$(fetch fcmd-windows); then
    python3 -c 'import sys, zipfile; open(sys.argv[2], "wb").write(zipfile.ZipFile(sys.argv[1]).read("fcmd.exe"))' \
        "$f" "$OUT/fcmd.exe" && echo "corpus-build: fcmd.exe ok" || { echo "corpus-build: fcmd.exe FAILED"; rc=1; }
else
    rc=1
fi

# ---- cmd.exe (docs/shell/s6.md): Wine's, from its pinned source ----
# With our own entry point and no mingw runtime, so that what it imports is what
# our DLLs export. wine/debug.h is the one Wine header it needs, and tracing is
# all that header does.
if command -v x86_64-w64-mingw32-gcc > /dev/null && f=$(fetch wine); then
    rm -rf "$SRC/cmd" && mkdir -p "$SRC/cmd/stub/wine"
    tar xJf "$f" -C "$SRC/cmd" --strip-components=3 wine-9.0/programs/cmd
    cat > "$SRC/cmd/stub/wine/debug.h" <<'STUB'
#ifndef STUB_WINE_DEBUG_H
#define STUB_WINE_DEBUG_H
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define WINE_DEFAULT_DEBUG_CHANNEL(x) extern int wine_no_channel
#define WINE_TRACE(...) ((void)0)
#define WINE_FIXME(...) ((void)0)
#define WINE_WARN(...) ((void)0)
#define WINE_ERR(...) ((void)0)
#define TRACE WINE_TRACE
#define FIXME WINE_FIXME
#define WARN WINE_WARN
#define ERR WINE_ERR
#define wine_dbgstr_w(x) ""
#define wine_dbgstr_a(x) ""
#define wine_dbgstr_an(x, n) ""
#define wine_dbgstr_wn(x, n) ""
#define debugstr_w(x) ""
#define debugstr_a(x) ""
#define debugstr_wn(x, n) ""
#endif
STUB
    if (cd "$SRC/cmd" &&
        for c in batch builtins directory wcmdmain; do
            x86_64-w64-mingw32-gcc -O1 -municode -DUNICODE -D_UNICODE -DWINE_UNICODE_NATIVE -D__WINESRC__ \
                -D__USE_MINGW_ANSI_STDIO=0 -D_WIN32_WINNT=0x0A00 '-D__WINE_ALLOC_SIZE(...)=' \
                '-D__WINE_DEALLOC(...)=' -D__WINE_MALLOC= -Istub -fno-stack-protector -c $c.c -o $c.o || exit 1
        done &&
        x86_64-w64-mingw32-gcc -O1 -c "$ROOT/user/win/cmd/entry.c" -o entry.o &&
        x86_64-w64-mingw32-windres -I. -Istub -c 65001 cmd.rc -O coff -o cmd_res.o &&
        x86_64-w64-mingw32-gcc -nostdlib -e vibeos_cmd_start -mconsole -o "$OUT/cmd.exe" entry.o batch.o \
            builtins.o directory.o wcmdmain.o cmd_res.o -lshlwapi -lshell32 -luser32 -ladvapi32 -lntdll \
            -lkernel32 -lmsvcrt -lgcc) > "$OUT/cmd.log" 2>&1; then
        echo "corpus-build: cmd.exe ok"
    else
        echo "corpus-build: cmd.exe FAILED (see $OUT/cmd.log)"; rc=1
    fi
else
    echo "corpus-build: cmd.exe skipped (needs mingw-w64 and the wine source)"
fi

# ---- the thread pool (docs/abi/ L6 step 4): this project's own program ----
# tests/corpus/threadpool.c, against musl statically and against glibc
# dynamically, like the two above: two C libraries' threads - their condition
# variables, barriers, semaphores, cancellation and TLS - on one kernel.
if musl-gcc -O2 -static tests/corpus/threadpool.c -o "$OUT/threadpool" -lpthread > "$OUT/threadpool.log" 2>&1; then
    echo "corpus-build: threadpool ok"
else
    echo "corpus-build: threadpool FAILED (see $OUT/threadpool.log)"; rc=1
fi
if gcc -O2 -pthread tests/corpus/threadpool.c -o "$OUT/threadpool-glibc" >> "$OUT/threadpool.log" 2>&1; then
    echo "corpus-build: threadpool-glibc ok"
else
    echo "corpus-build: threadpool-glibc FAILED (see $OUT/threadpool.log)"; rc=1
fi

# ---- System V IPC and POSIX queues (docs/abi/ L7 step 6) ----
# tests/corpus/sysvipc.c: a producer and a consumer over a shared segment and
# three semaphores, then a round trip through each kind of message queue -
# under both C libraries, as the thread pool is.
if musl-gcc -O2 -static tests/corpus/sysvipc.c -o "$OUT/sysvipc" > "$OUT/sysvipc.log" 2>&1; then
    echo "corpus-build: sysvipc ok"
else
    echo "corpus-build: sysvipc FAILED (see $OUT/sysvipc.log)"; rc=1
fi
if gcc -O2 tests/corpus/sysvipc.c -o "$OUT/sysvipc-glibc" >> "$OUT/sysvipc.log" 2>&1; then
    echo "corpus-build: sysvipc-glibc ok"
else
    echo "corpus-build: sysvipc-glibc FAILED (see $OUT/sysvipc.log)"; rc=1
fi

# ---- glibc itself: the loader and the libraries the programs name ----
# Copied from this host, at the paths the programs ask for them by, into a tree
# the boot gate lays over the boot volume: <build>/corpus/glibc/lib64/... and
# .../lib/x86_64-linux-gnu/.... Whatever `ldd` lists, so a host whose glibc
# splits its libraries differently still stages what its binaries need.
rm -rf "$OUT/glibc"
for p in sqlite3-glibc lua-glibc threadpool-glibc sysvipc-glibc; do
    [ -x "$OUT/$p" ] || continue
    for lib in $(ldd "$OUT/$p" | awk '{ for (i = 1; i <= NF; i++) if ($i ~ /^\//) print $i }'); do
        mkdir -p "$OUT/glibc$(dirname "$lib")"
        cp -L "$lib" "$OUT/glibc$lib"
    done
done
# And what glibc opens for itself rather than links: pthread_cancel unwinds the
# cancelled thread through libgcc_s, loaded with dlopen the first time - so ldd
# does not list it, and without it glibc aborts the program instead (found by
# the thread pool, L6 step 4).
if [ -d "$OUT/glibc" ]; then
    g=$(gcc -print-file-name=libgcc_s.so.1)
    case "$g" in
        /*) mkdir -p "$OUT/glibc/lib/x86_64-linux-gnu" && cp -L "$g" "$OUT/glibc/lib/x86_64-linux-gnu/libgcc_s.so.1" ;;
        *) echo "corpus-build: libgcc_s.so.1 not found; glibc's pthread_cancel will abort"; rc=1 ;;
    esac
fi
[ -d "$OUT/glibc" ] && echo "corpus-build: glibc $(find "$OUT/glibc" -type f | wc -l) files: $(cd "$OUT/glibc" && find . -type f | sort | tr '\n' ' ')"

# ---- LTP: the syscall tests that build against musl ----
if [ $NO_LTP -eq 0 ]; then
    if f=$(fetch ltp); then
        rm -rf "$SRC/ltp" && mkdir -p "$SRC/ltp"
        tar xJf "$f" -C "$SRC/ltp"
        d=$(find "$SRC/ltp" -maxdepth 1 -type d -name 'ltp-*' | head -1)
        stub="$OUT/stub-bin"
        mkdir -p "$stub"
        printf '#!/bin/sh\ncase "$1" in --version) echo 0.29.2; exit 0 ;; --atleast-pkgconfig-version*) exit 0 ;; esac\nexit 1\n' > "$stub/pkg-config"
        chmod +x "$stub/pkg-config"
        (
            cd "$d" || exit 1
            export PATH="$stub:$PATH"
            ./configure CC=musl-gcc LDFLAGS=-static \
                CFLAGS='-O2 -idirafter /usr/include -idirafter /usr/include/x86_64-linux-gnu' \
                > "$OUT/ltp-configure.log" 2>&1 || exit 1
            make -j"$(nproc)" -C lib > "$OUT/ltp-lib.log" 2>&1 || exit 1
            # One make per syscall directory. The top-level target loops over the
            # directories and stops at the first that fails, -k or not, so a
            # single test that does not link against musl (fmtmsg01 does not)
            # silently dropped every directory after it in the alphabet - the
            # first build produced 378 tests of about 1,400. A directory that
            # fails is recorded and the others go on.
            : > "$OUT/ltp-syscalls.log"
            : > "$OUT/ltp-failed-dirs.txt"
            ls -d testcases/kernel/syscalls/*/ | xargs -P "$(nproc)" -I{} sh -c \
                'make -k -C "{}" > "{}/.corpus-build.log" 2>&1 || basename "{}" >> "'"$OUT"'/ltp-failed-dirs.txt"'
            cat testcases/kernel/syscalls/*/.corpus-build.log >> "$OUT/ltp-syscalls.log"
            sort -o "$OUT/ltp-failed-dirs.txt" "$OUT/ltp-failed-dirs.txt"
            exit 0
        ) || { echo "corpus-build: ltp configure or lib FAILED (see $OUT/ltp-*.log)"; rc=1; }
        rm -rf "$OUT/ltp" && mkdir -p "$OUT/ltp"
        : > "$OUT/ltp-built.txt"
        find "$d/testcases/kernel/syscalls" -type f -perm -u+x ! -name '*.sh' ! -name '*.py' \
                -newer "$d/configure" 2>/dev/null | while read -r t; do
            if file "$t" | grep -q 'ELF 64-bit'; then
                rel=${t#"$d/testcases/kernel/syscalls/"}
                echo "$(echo "$rel" | cut -d/ -f1)/$(basename "$t")" >> "$OUT/ltp-built.txt"
                cp "$t" "$OUT/ltp/"
            fi
        done
        sort -o "$OUT/ltp-built.txt" "$OUT/ltp-built.txt"
        echo "corpus-build: ltp $(wc -l < "$OUT/ltp-built.txt") syscall tests built"
    else
        rc=1
    fi
fi
exit $rc
