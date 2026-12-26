#!/bin/sh
# SPDX-License-Identifier: MPL-2.0
# DreamDial for Linux (x86_64): an AppImage, and the same files as a tar.gz.
#
#   tools/package/package-linux.sh [--local] [OUTDIR]
#
# Builds in an Ubuntu 20.04 container (docker, or podman), so the result also
# starts on older distros. --local uses this PC's compiler instead: the package
# then needs a glibc about as new as this PC's.
# Needs appimagetool: in PATH, or APPIMAGETOOL=/path/to/it.
#   https://github.com/AppImage/appimagetool/releases
# Everything is built in a new temporary folder, which is left there (its name
# is printed at the end); the project's build/ isn't touched.
set -eu
here=$(cd "$(dirname "$0")/../.." && pwd)

# --- the compiling part; runs in the container (or here, with --local) ---
#   --build WORK IUP_DIR
if [ "${1:-}" = --build ]; then
    w=$2
    core=$here/dreamdial-core
    # our own copy of libusb is found in lib/ next to the engine ($$ is for make)
    # (-U: Ubuntu's gcc sets _FORTIFY_SOURCE itself, and warns about ours)
    CC="${CC:-cc} -U_FORTIFY_SOURCE" LDFLAGS="-Wl,-rpath,'\$\$ORIGIN/lib'" make -s -j"$(nproc)" -C "$core" BUILD="$w/core" \
        GUI_INFO="${GUI_INFO:-}" "$w/core/dreamdial-gui" "$w/core/dreamdial-core"
    mkdir -p "$w/native/third_party"
    n=$here/dreamdial/native
    cp "$n"/*.c "$n"/*.h "$n/Makefile" "$n/build-iup.sh" "$w/native/"
    cp -r "$n/third_party/cjson" "$n/third_party/stb" "$w/native/third_party/"
    if [ -d "$3" ]; then                # else its Makefile downloads and builds IUP
        cp -r "$3" "$w/native/third_party/iup"
    fi
    make -s -C "$w/native" dreamdial-web dreamdial-legacy
    mkdir "$w/bin" "$w/bin/lib" "$w/bin/native"
    cp "$w/core/dreamdial-gui" "$w/core/dreamdial-core" "$w/bin/"
    cp "$w/native/dreamdial-web" "$w/native/dreamdial-legacy" "$w/bin/native/"
    usb=$(ldd "$w/core/dreamdial-core" | awk '$1 == "libusb-1.0.so.0" {print $3}')
    [ -f "$usb" ] || { echo "error: the engine was built without libusb (install its development files)" >&2; exit 1; }
    cp -L "$usb" "$w/bin/lib/"
    strip "$w/bin/dreamdial-gui" "$w/bin/dreamdial-core" "$w/bin/native/dreamdial-web" "$w/bin/native/dreamdial-legacy"
    echo "libusb 1.0 (https://libusb.info), LGPL 2.1 or later: see LGPL-2.1.txt" > "$w/libusb.txt"
    for f in /usr/share/doc/libusb-1.0-0/copyright /usr/share/licenses/libusb/COPYING; do
        [ ! -f "$f" ] || cp "$f" "$w/libusb.txt"
    done
    for f in /usr/share/common-licenses/LGPL-2.1 /usr/share/licenses/spdx/LGPL-2.1-or-later.txt; do
        [ ! -f "$f" ] || cp "$f" "$w/LGPL-2.1.txt"
    done
    # the newest glibc version any of the programs asks for
    find "$w/bin" -type f -exec objdump -T {} + | grep -o 'GLIBC_[0-9.]*' | sort -Vu | tail -n 1 | sed 's/GLIBC_//' > "$w/glibc"
    exit 0
fi

local=
if [ "${1:-}" = --local ]; then
    local=1
    shift
fi
out=${1:-$here/dist}
mkdir -p "$out"
out=$(cd "$out" && pwd)
tool=${APPIMAGETOOL:-$(command -v appimagetool || true)}
if [ -z "$tool" ] || ! command -v "$tool" >/dev/null; then
    echo "error: appimagetool not found. Download appimagetool-x86_64.AppImage from" >&2
    echo "  https://github.com/AppImage/appimagetool/releases" >&2
    echo "make it executable, and run: APPIMAGETOOL=/path/to/it $0" >&2
    exit 1
fi
[ "$(uname -m)" = x86_64 ] || { echo "error: this makes the x86_64 package, on an x86_64 PC" >&2; exit 1; }
[ -f "$here/dreamdial/logo.png" ] || { echo "error: dreamdial/logo.png is missing (the AppImage's icon)" >&2; exit 1; }
version=$(sed -n 's/^#define DREAMDIAL_VERSION "\(.*\)"/\1/p' "$here/dreamdial-core/src/util/version.h")
info=$(git -C "$here" log -1 --format='%h %cd' --date=short 2>/dev/null || true)

w=$(mktemp -d)
build_failed() {
    tail -n 40 "$1" >&2
    echo "error: the build failed; the whole log is $1" >&2
    exit 1
}
if [ -n "$local" ]; then
    echo "Building with this PC's compiler..."
    GUI_INFO=$info sh "$0" --build "$w" "$here/dreamdial/native/third_party/iup" \
        > "$w/build.log" 2>&1 || build_failed "$w/build.log"
else
    box=
    for b in docker podman; do
        if command -v $b >/dev/null && $b info >/dev/null 2>&1; then box=$b; break; fi
    done
    if [ -z "$box" ]; then
        echo "error: no working docker or podman. Set one up, or use --local (the package then" >&2
        echo "only starts on distros with a glibc as new as this PC's)." >&2
        exit 1
    fi
    echo "Building in Ubuntu 20.04 ($box; the first time it downloads the compiler)..."
    mkdir "$w/image"
    cp "$here/dreamdial/native/build-iup.sh" "$w/image/"
    cat > "$w/image/Dockerfile" <<'TXT'
FROM docker.io/library/ubuntu:20.04
RUN apt-get update && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
    g++ make pkg-config curl ca-certificates libgtk-3-dev libusb-1.0-0-dev
COPY build-iup.sh /iup/
RUN sh /iup/build-iup.sh
TXT
    $box build -t dreamdial-linux-build "$w/image" > "$w/image.log" 2>&1 || build_failed "$w/image.log"
    # the files it makes must be ours, not root's
    user="--user $(id -u):$(id -g)"
    [ "$box" = docker ] || user=--userns=keep-id
    # shellcheck disable=SC2086
    $box run --rm $user --network none -e "GUI_INFO=$info" -v "$here:/src:ro" -v "$w:/work" \
        dreamdial-linux-build sh /src/tools/package/package-linux.sh --build /work /iup/third_party/iup \
        > "$w/build.log" 2>&1 || build_failed "$w/build.log"
fi

# --- the folder, the same for both packages ---
pkg=$w/DreamDial
cp -r "$w/bin" "$pkg"
cp -r "$here/dreamdial/web" "$pkg/"
cp "$here/dreamdial/games.json" "$here/dreamdial/logo.png" "$here/dreamdial/60-dreampi-modems.rules" "$pkg/"
if [ -f "$here/dreamdial/dcnat.txt" ]; then     # not in git (dreamdial/.gitignore)
    cp "$here/dreamdial/dcnat.txt" "$pkg/"
else
    echo "warning: dreamdial/dcnat.txt is missing, the package goes without it" >&2
fi
# without GTK 3 neither window can start: this folder has no native/, so
# dreamdial-gui --home browser-only opens the web browser instead
mkdir "$pkg/browser-only"
for f in web games.json logo.png dcnat.txt; do
    [ ! -e "$pkg/$f" ] || ln -s "../$f" "$pkg/browser-only/$f"
done

sh "$here/tools/package/licences.sh" "$pkg"
n=$w/native/third_party                 # licences.sh only adds these for the Windows Lite app
cp "$n/iup/COPYRIGHT" "$pkg/licences/IUP.txt"
cp "$n/cjson/LICENSE" "$pkg/licences/cJSON.txt"
sed -n '/^This software is available under 2 licenses/,/^\*\//p' "$n/stb/stb_image.h" | sed '$d' > "$pkg/licences/stb_image.txt"
cp "$w/libusb.txt" "$w/LGPL-2.1.txt" "$pkg/licences/"

cat > "$pkg/DreamDial" <<'TXT'
#!/bin/sh
# SPDX-License-Identifier: MPL-2.0
# Starts DreamDial.
#   --install-modem-rule   let your account use USB modems (asks for your password)
#   anything else goes to dreamdial-gui (--help)
here=$(dirname "$(readlink -f "$0")")
rule=60-dreampi-modems.rules
dest=/etc/udev/rules.d/$rule

if [ "${1:-}" = --install-modem-rule ]; then
    if cmp -s "$here/$rule" "$dest"; then
        echo "DreamDial's modem rule is already installed ($dest)."
        echo "If the modem still isn't allowed, unplug it and plug it back in."
        exit 0
    fi
    echo "This lets your account use dial-up modems. As administrator, it will:"
    echo "  1. copy $rule to /etc/udev/rules.d/"
    echo "  2. reload the udev rules"
    echo "To undo it later, delete $dest."
    if command -v pkexec >/dev/null 2>&1; then
        as_root=pkexec
    elif [ -t 0 ] && command -v sudo >/dev/null 2>&1; then
        as_root=sudo
    else
        echo "error: needs pkexec, or sudo in a terminal." >&2
        exit 1
    fi
    # root can't open files inside a running AppImage: the rule goes through a pipe
    # shellcheck disable=SC2002
    if cat "$here/$rule" | $as_root /bin/sh -c 'umask 022 && mkdir -p /etc/udev/rules.d && cat > "$1" &&
        chmod 644 "$1" && udevadm control --reload &&
        udevadm trigger --subsystem-match=tty --subsystem-match=usb' sh "$dest"; then
        echo "Done. Unplug the modem, plug it back in, then press Start in DreamDial."
        exit 0
    fi
    echo "error: the modem rule wasn't installed." >&2
    exit 1
fi

if ldd "$here/native/dreamdial-legacy" 2>/dev/null | grep -q 'not found'; then
    echo "GTK 3 isn't installed, so DreamDial opens in your web browser." >&2
    exec "$here/dreamdial-gui" --home "$here/browser-only" "$@"
fi
exec "$here/dreamdial-gui" "$@"
TXT

cat > "$pkg/README.txt" <<TXT
DreamDial - DreamPi and dial-up ISP for desktop          ($version)

For 64-bit Linux (x86_64) with glibc $(cat "$w/glibc") or later.

1. AppImage: make it executable (file properties, or
   chmod +x DreamDial-$version-linux-x86_64.AppImage), then double-click it.
   tar.gz: extract it, then start DreamDial from the folder.
2. USB modem: let your account use it, one time only. In a terminal:
     ./DreamDial-$version-linux-x86_64.AppImage --install-modem-rule
   or, from the tar.gz folder:
     ./DreamDial --install-modem-rule
   It asks for your password. Then unplug the modem and plug it back in.
3. Phone adapter: set it up in Settings > Phone adapter. If you use a
   firewall, allow UDP ports 5060 and 40000-40001.
4. Press Start, then dial from the Dreamcast.

The window uses GTK 3 and WebKitGTK from your system (libwebkit2gtk-4.1).
Without WebKitGTK, DreamDial opens as the Lite app, a lighter window you
can also pick in Settings. Without GTK 3, it opens in your web browser.

If the AppImage says it needs FUSE, install the fuse3 package, start it with
--appimage-extract-and-run, or use the tar.gz.

Your settings are in ~/.config/dreamdial, VMU saves in
~/.local/share/dreamdial/vmu and logs in ~/.local/state/dreamdial/logs. A
newer version keeps using them.
TXT
find "$pkg" -type d -exec chmod 755 {} +
find "$pkg" -type f -exec chmod 644 {} +
chmod 755 "$pkg/DreamDial" "$pkg/dreamdial-gui" "$pkg/dreamdial-core" "$pkg/native/dreamdial-web" "$pkg/native/dreamdial-legacy"
# never ship without a part of the app
for f in dreamdial-gui dreamdial-core native/dreamdial-web native/dreamdial-legacy lib/libusb-1.0.so.0 \
    web/index.html web/font/mono.woff2 web/setup/dreamcast.jpg games.json; do
    [ -s "$pkg/$f" ] || { echo "error: $f is missing from the package" >&2; exit 1; }
done

tar -C "$w" --sort=name --owner=0 --group=0 --numeric-owner -czf "$w/DreamDial-$version-linux-x86_64.tar.gz" DreamDial

# --- the AppImage: the same folder plus a menu entry and an icon ---
mv "$pkg/DreamDial" "$pkg/AppRun"
cat > "$pkg/dreamdial.desktop" <<TXT
[Desktop Entry]
Type=Application
Name=DreamDial
Comment=Get your Dreamcast online
Exec=dreamdial
Icon=dreamdial
Categories=Network;Dialup;
StartupWMClass=dreamdial
X-AppImage-Version=$version
TXT
chmod 644 "$pkg/dreamdial.desktop"
cp "$pkg/logo.png" "$pkg/dreamdial.png"
ln -s dreamdial.png "$pkg/.DirIcon"
# (it downloads the small AppImage starter itself, unless APPIMAGE_RUNTIME names a file)
ARCH=x86_64 "$tool" --no-appstream ${APPIMAGE_RUNTIME:+--runtime-file "$APPIMAGE_RUNTIME"} \
    "$pkg" "$w/DreamDial-$version-linux-x86_64.AppImage" > "$w/appimage.log" 2>&1 || build_failed "$w/appimage.log"
chmod 755 "$w/DreamDial-$version-linux-x86_64.AppImage"
for f in "DreamDial-$version-linux-x86_64.AppImage" "DreamDial-$version-linux-x86_64.tar.gz"; do
    cp "$w/$f" "$out/$f.new"            # a copy of the old one may be running: replace, don't overwrite
    mv -f "$out/$f.new" "$out/$f"
    echo "$out/$f: $(du -h "$out/$f" | cut -f1)"
done
echo "Needs glibc $(cat "$w/glibc") or later. Build files: $w"
