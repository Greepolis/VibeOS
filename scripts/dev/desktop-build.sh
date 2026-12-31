#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Download, verify and build labwc, the first compositor (phase DE1 of
# docs/ui-design/desktop-environments.md), and all it stands on.
#
#   scripts/dev/desktop-build.sh <out dir>
#
# Sources are pinned in scripts/dev/desktop-sources.txt and cached outside the tree
# (${DESKTOP_CACHE:-~/.cache/giano-desktop}); a file whose SHA-512 differs from the pin
# is refused. Everything is static against musl, with no Mesa and no libelogind: wlroots
# draws with pixman, and seatd hands out the devices. Xwayland is there for the programs
# that speak X11, and draws in memory too; labwc starts it when one asks.
#
#   <out>/desktop/        what goes on a disk: labwc, seatd, Xwayland and xkbcomp, and the
#                         files they read, for a system where they are in /usr and /etc
#   <out>/log/<lib>.log   how each was built
#
# A step that is done is not done again: delete <out> to start over. Of the machine it
# asks musl-gcc, g++, ninja, pkg-config, gperf, bison, flex and python3; nothing is
# installed on it.
set -uo pipefail
cd "$(dirname "$0")/../.." || exit 2
[ $# = 1 ] || { sed -n '3,20s/^# \{0,1\}//p' "$0"; exit 2; }
REPO=$PWD
mkdir -p "$1" && X=$(cd "$1" && pwd) || exit 2
CACHE=${DESKTOP_CACHE:-$HOME/.cache/giano-desktop}
R=$X/root H=$X/host W=$X/work L=$X/log
J=$(( ($(nproc) + 1) / 2 ))
mkdir -p "$CACHE" "$R" "$H/bin" "$W" "$L" "$X/linux"
for t in musl-gcc g++ ninja pkg-config gperf bison flex python3 curl; do
    command -v $t > /dev/null || { echo "desktop-build=FAILED: no $t"; exit 2; }
done

source_of() {   # name -> its archive, downloaded once and held to its sum
    local name url sum file
    read -r name url sum < <(grep "^$1 " "$REPO/scripts/dev/desktop-sources.txt" | tr -d '\r')
    [ -n "$name" ] || { echo "no source $1" >&2; return 1; }
    file=$CACHE/$1-${url##*/}
    [ -f "$file" ] || { curl -fsSL --retry 3 -o "$file.$$" "$url" && mv "$file.$$" "$file"; } || return 1
    [ "$(sha512sum "$file" | cut -d' ' -f1)" = "$sum" ] || { echo "$file is not the pinned one" >&2; return 1; }
    echo "$file"
}

unpack() {      # source, folder: and be in it
    local a
    a=$(source_of "$1") || return 1
    rm -rf "${W:?}/$2" && mkdir -p "$W/$2" && tar xf "$a" -C "$W/$2" --strip-components=1 && cd "$W/$2"
}

# Linux's own headers, which musl does not carry, looked at after everything else.
for h in linux asm-generic; do ln -sfn /usr/include/$h "$X/linux/$h"; done
ln -sfn "/usr/include/$(gcc -print-multiarch)/asm" "$X/linux/asm"

# harfbuzz is C++ and there is no C++ compiler for musl here. It asks libstdc++ for
# headers only, so g++ is given those, musl's C library, and no library of its own.
gv=$(g++ -dumpversion | cut -d. -f1)
cat > "$H/bin/musl-g++" <<W
#!/bin/sh
exec g++ -isystem /usr/include/c++/$gv -isystem /usr/include/$(gcc -print-multiarch)/c++/$gv \\
    -specs=/usr/lib/x86_64-linux-musl/musl-gcc.specs '-D__GLIBC_PREREQ(a,b)=0' \\
    -fno-exceptions -fno-rtti -fno-threadsafe-statics -nostdlib++ "\$@"
W
chmod +x "$H/bin/musl-g++"

INC="-idirafter $X/linux -I$R/usr/include"
cat > "$X/cross.ini" <<C
[binaries]
c = 'musl-gcc'
cpp = 'musl-g++'
ar = 'ar'
strip = 'strip'
pkg-config = 'pkg-config'
[built-in options]
c_args = ['-O2','-idirafter','$X/linux','-I$R/usr/include']
c_link_args = ['-L$R/usr/lib','-static']
cpp_args = ['-O2','-idirafter','$X/linux','-I$R/usr/include']
cpp_link_args = ['-L$R/usr/lib','-static']
[properties]
needs_exe_wrapper = false
sys_root = '$R'
pkg_config_libdir = ['$R/usr/lib/pkgconfig','$R/usr/share/pkgconfig']
[host_machine]
system = 'linux'
cpu_family = 'x86_64'
cpu = 'x86_64'
endian = 'little'
C
export PATH=$H/bin:$PATH
# What is built for Giano OS is looked for in its own tree, and says /usr; what runs
# here while building (wayland-scanner, the lists of hwdata) in $H. Meson is told of the
# first in the cross file: of a sysroot in the environment it would tell both.
unset PKG_CONFIG_PATH PKG_CONFIG_LIBDIR PKG_CONFIG_SYSROOT_DIR
export PKG_CONFIG_PATH_FOR_BUILD=$H/lib/pkgconfig:$H/share/pkgconfig
meson() { python3 "$W/meson/meson.py" "$@"; }
native() { PKG_CONFIG_LIBDIR=$PKG_CONFIG_PATH_FOR_BUILD CC=gcc "$@"; }

with_configure() {   # source, options
    local s=$1
    shift
    unpack "$s" "$s" &&
        CC=musl-gcc CPPFLAGS="$INC" CFLAGS=-O2 LDFLAGS="-L$R/usr/lib ${LINK:--static}" \
            PKG_CONFIG="pkg-config --static" PKG_CONFIG_SYSROOT_DIR=$R PKG_CONFIG_LIBDIR=$R/usr/lib/pkgconfig:$R/usr/share/pkgconfig ./configure --host=x86_64-linux-musl --prefix=/usr --libdir=/usr/lib --disable-shared --enable-static "$@" &&
        make -j$J && make install DESTDIR="$R" && find "$R/usr/lib" -name '*.la' -delete
}

with_meson() {       # source, options
    local s=$1
    shift
    unpack "$s" "$s" || return 1
    case $s in
        # The two that are shared libraries whatever is asked for.
        libinput | libxcvt) find . -name meson.build -exec sed -i 's/shared_library(/library(/' {} + ;;
        # It would keep the path Xwayland has here, and look for it there on Giano OS.
        wlroots) sed -i "s|xwayland.get_variable('xwayland')|'/usr/bin/Xwayland'|" xwayland/meson.build ;;
        # labwc has functions of the same two names, and libseat is linked into it.
        seatd) grep -rlwE 'server_(init|finish)' . | xargs sed -i -E 's/\b(server_(init|finish))\b/seatd_\1/g' ;;
    esac
    meson setup b --cross-file "$X/cross.ini" --prefix=/usr --libdir=lib --default-library=static \
        --buildtype=release -Dwerror=false --wrap-mode=nodownload "$@" &&
        ninja -j$J -C b && DESTDIR=$R meson install -C b --no-rebuild
}

zlib() {
    unpack zlib zlib && CC=musl-gcc CFLAGS=-O2 ./configure --static --prefix=/usr &&
        make -j$J libz.a && make install DESTDIR="$R"
}
udev() { unpack libudev-zero libudev-zero && make CC=musl-gcc CFLAGS="-O2 $INC" PREFIX=/usr DESTDIR="$R" install-static install-headers; }
host_tools() {
    unpack hwdata hwdata && ./configure --prefix="$H" --datadir="$H/share" && make install &&
        unpack expat expat-host &&
        native ./configure --prefix="$H" --disable-shared --without-docbook --without-examples --without-tests &&
        make -j$J && make install && unpack wayland wayland-host &&
        native python3 "$W/meson/meson.py" setup b --prefix="$H" --libdir=lib -Dlibraries=false -Dtests=false \
            -Ddocumentation=false -Ddtd_validation=false &&
        ninja -C b install
}
# Theirs name what they stand on for a static link only, or not at all, and meson does not ask.
xfont2() {
    with_configure libxfont2 --disable-freetype --disable-fc --disable-devel-docs &&
        sed -i 's/^Libs:.*/& -lfontenc -lz -lm/' "$R/usr/lib/pkgconfig/xfont2.pc"
}
xcb() {
    with_configure libxcb --disable-devel-docs --without-doxygen &&
        sed -i 's/^Libs:.*/& -lXau -lXdmcp/' "$R/usr/lib/pkgconfig/xcb.pc"
}
glib() {
    with_meson glib -Dtests=false -Dintrospection=disabled -Dselinux=disabled -Dlibmount=disabled -Dnls=disabled \
        -Dman-pages=disabled -Ddtrace=disabled -Dsystemtap=disabled -Dsysprof=disabled &&
        sed -i 's/ *-latomic//' "$R/usr/lib/pkgconfig/glib-2.0.pc" &&     # gcc's is a shared one
        cp "$R/usr/bin/glib-mkenums" "$R/usr/bin/glib-genmarshal" "$H/bin/"     # scripts, run while building
}

step() {        # name, command: once, its words in a log
    local n=$1 t=$SECONDS
    shift
    [ -e "$L/$n.ok" ] && return 0
    if ( "$@" ) > "$L/$n.log" 2>&1; then
        touch "$L/$n.ok"
        echo "$n ok $((SECONDS - t))s"
    else
        echo "$n FAILED: $L/$n.log"
        grep -aE 'ERROR|error:|undefined reference|multiple definition|not the pinned' "$L/$n.log" | head -5
    fi
}
together() {    # the steps of a wave are done, or that is the end
    local n
    wait
    for n in "$@"; do
        [ -e "$L/$n.ok" ] || { echo "desktop-build=FAILED: $n"; exit 1; }
    done
}

# The two programs are static and position-independent: labwc is nine megabytes, and one
# linked at 0x400000 has eight in Giano OS (docs/process_semantics.md).
PIE="-Dc_link_args=['-L$R/usr/lib','-static-pie']"

step meson unpack meson meson
together meson
step zlib zlib &
step libffi with_configure libffi --disable-docs --disable-exec-static-tramp &
step expat with_configure expat --without-docbook --without-examples --without-tests &
step pcre2 with_configure pcre2 &
step mtdev with_configure mtdev &
step host host_tools &
step udev udev &
step fribidi with_meson fribidi -Ddocs=false -Dtests=false -Dbin=false &
step pixman with_meson pixman -Dtests=disabled -Ddemos=disabled &
step xkbconfig with_meson xkeyboard-config &
step libdrm with_meson libdrm -Dintel=disabled -Dradeon=disabled -Damdgpu=disabled -Dnouveau=disabled -Dvmwgfx=disabled \
    -Dtests=false -Dman-pages=disabled -Dvalgrind=disabled -Dcairo-tests=disabled -Dudev=false &
together zlib libffi expat pcre2 mtdev host udev fribidi pixman xkbconfig libdrm
step xorgproto with_meson xorgproto &
step xtrans with_configure xtrans --disable-docs &
step xcbproto with_configure xcb-proto &
step libmd with_configure libmd &
step libxcvt with_meson libxcvt &
together xorgproto xtrans xcbproto libmd libxcvt
step libxau with_configure libxau &
step libxdmcp with_configure libxdmcp --disable-docs &
step libfontenc with_configure libfontenc &
step libxshmfence with_configure libxshmfence &
together libxau libxdmcp libfontenc libxshmfence
step libxfont2 xfont2 &
step libxcb xcb &
together libxfont2 libxcb
step xcbwm with_configure xcb-util-wm &
step libx11 with_configure libx11 --disable-specs --disable-xf86bigfont --without-xmlto &
together xcbwm libx11
step libxkbfile with_configure libxkbfile
together libxkbfile
LINK=-static-pie step xkbcomp with_configure xkbcomp --with-xkb-config-root=/usr/share/X11/xkb
together xkbcomp
step libxml2 with_configure libxml2 --without-python --without-lzma --without-icu &
step libpng with_configure libpng &
step wayland with_meson wayland -Dtests=false -Ddocumentation=false -Ddtd_validation=false &
step libevdev with_meson libevdev -Dtests=disabled -Ddocumentation=disabled &
step displayinfo with_meson libdisplay-info &
step seatd with_meson seatd "$PIE" -Dlibseat-logind=disabled -Dlibseat-seatd=enabled -Dlibseat-builtin=enabled \
    -Dserver=enabled -Dexamples=disabled -Dman-pages=disabled &
step protocols with_meson wayland-protocols -Dtests=false &
step glib glib &
together libxml2 libpng wayland libevdev displayinfo seatd protocols glib
step freetype with_meson freetype -Dharfbuzz=disabled -Dbrotli=disabled -Dbzip2=disabled -Dtests=disabled &
step libinput with_meson libinput -Dlibwacom=false -Ddebug-gui=false -Dtests=false -Ddocumentation=false &
step xkbcommon with_meson xkbcommon -Denable-x11=false -Denable-docs=false -Denable-wayland=false -Denable-tools=false \
    -Dxkb-config-root=/usr/share/X11/xkb &
together freetype libinput xkbcommon
step fontconfig with_meson fontconfig -Ddoc=disabled -Dtests=disabled -Dtools=disabled -Dcache-build=disabled -Dnls=disabled &
step harfbuzz with_meson harfbuzz -Dtests=disabled -Ddocs=disabled -Dcairo=disabled -Dicu=disabled -Dutilities=disabled \
    -Dintrospection=disabled -Dglib=enabled -Dfreetype=enabled &
# Its keymap comes from xkbcomp, a program it runs, by way of a file.
step xwayland with_meson xwayland "$PIE" -Dglamor=false -Dglx=false -Dxvfb=false -Ddri3=false -Ddrm=false -Dxdmcp=false \
    -Dsecure-rpc=false -Dsha1=libmd -Dlibdecor=false -Dxwayland_ei=false -Dxselinux=false -Dsystemd_notify=false \
    -Dinput_thread=false -Dipv6=false -Ddocs=false -Ddevel-docs=false -Ddocs-pdf=false -Dxkb_dir=/usr/share/X11/xkb \
    -Dxkb_bin_dir=/usr/bin -Dxkb_output_dir=/tmp
together xwayland
step wlroots with_meson wlroots -Dexamples=false -Dxwayland=enabled -Drenderers= -Dallocators= -Dbackends=drm,libinput \
    -Dsession=enabled -Dcolor-management=disabled -Dxcb-errors=disabled &
together fontconfig harfbuzz wlroots
step cairo with_meson cairo -Dtests=disabled -Dxlib=disabled -Dxcb=disabled -Dgtk_doc=false -Dspectre=disabled \
    -Dsymbol-lookup=disabled
together cairo
step pango with_meson pango -Dintrospection=disabled -Dbuild-testsuite=false -Dbuild-examples=false -Dxft=disabled \
    -Dlibthai=disabled
together pango
step labwc with_meson labwc "$PIE" -Dxwayland=enabled -Dsvg=disabled -Dicon=disabled -Dnls=disabled -Dman-pages=disabled
together labwc

D=$X/desktop
rm -rf "$D" && mkdir -p "$D/usr/bin" "$D/usr/share/X11" "$D/etc" || exit 1
for p in labwc seatd Xwayland xkbcomp; do
    strip -o "$D/usr/bin/$p" "$R/usr/bin/$p" || exit 1
    dyn=$(readelf -d "$D/usr/bin/$p")
    if [[ $dyn != *PIE* || $dyn == *NEEDED* ]] || grep -qaF "$X" "$D/usr/bin/$p"; then
        echo "desktop-build=FAILED: $p is not a static PIE, or names $X"
        exit 1
    fi
done
cp -a "$R/usr/share/X11/xkb" "$D/usr/share/X11/" && cp -a "$R/usr/share/libinput" "$D/usr/share/" &&
    cp -a "$R/usr/share/wayland-sessions" "$D/usr/share/" &&
    cp -a "$R/usr/share/fontconfig" "$D/usr/share/" && cp -a "$R/etc/fonts" "$D/etc/" || exit 1
echo "desktop-build=ok files=$(find "$D" -type f | wc -l) kib=$(du -sk "$D" | cut -f1)"
