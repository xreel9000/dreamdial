#!/bin/sh
# SPDX-License-Identifier: MPL-2.0
# DreamDial for Windows XP and up (32-bit): the C programs, the page and the
# bundled lite browser in one folder, zipped.
#
#   tools/xp-browser/package-xp.sh supermium_NNN_32_nonsetup.zip [OUTDIR]
#   tools/xp-browser/package-xp.sh --lite [OUTDIR]     no browser: a small zip that opens the Lite app
#
# Run DreamDial.exe from the folder. Builds dreamdial-core first.
set -eu
here=$(cd "$(dirname "$0")/../.." && pwd)
if [ "$1" = --lite ]; then
    zip_in=
    name=DreamDial-winxp-lite
else
    zip_in=$(cd "$(dirname "$1")" && pwd)/$(basename "$1")
    name=DreamDial-winxp
fi
out=${2:-$here/dist}
make -s -C "$here/dreamdial-core" build/win32/dreamdial-gui.exe build/win32/dreamdial-core.exe build/win32/dreamdial-window.exe
# Made in a new temporary folder: a DreamDial folder already in OUTDIR may be in use, with
# someone's settings and saves in its data folder. Only the zip goes to OUTDIR.
mkdir -p "$out"
out=$(cd "$out" && pwd)
stage=$(mktemp -d)
trap 'rm -rf "$stage"' EXIT
[ -z "$(git -C "$here" status --porcelain --untracked-files=no 2>/dev/null)" ] ||
    echo "warning: uncommitted changes: Settings > About will name the last commit. Commit before a release." >&2
version=$(sed -n 's/^#define DREAMDIAL_VERSION "\(.*\)"/\1/p' "$here/dreamdial-core/src/util/version.h")
pkg="$stage/$name"
mkdir -p "$pkg"
# the one to run gets the plain name
cp "$here/dreamdial-core/build/win32/dreamdial-gui.exe" "$pkg/DreamDial.exe"
cp "$here/dreamdial-core/build/win32/dreamdial-core.exe" "$pkg/"
# a windowed program, not a console one: no command window when double-clicked
# (PE optional header Subsystem 3 -> 2; the build itself stays a console
# program for the tests)
i686-w64-mingw32-strip "$pkg/DreamDial.exe"
python3 "$here/tools/package/windowed.py" "$pkg/DreamDial.exe"
cp -r "$here/dreamdial/web" "$pkg/"
i686-w64-mingw32-strip "$pkg/dreamdial-core.exe"
# shipped data read from the app folder: the games list, the server redirect list.
# logo.png and dcnat.txt aren't in git (dreamdial/.gitignore): put them in
# dreamdial/ by hand; the package still builds without them, with a warning.
cp "$here/dreamdial/games.json" "$pkg/"
for f in logo.png dcnat.txt; do
    if [ -f "$here/dreamdial/$f" ]; then
        cp "$here/dreamdial/$f" "$pkg/"
    else
        echo "warning: dreamdial/$f is missing, the package goes without it" >&2
    fi
done
# trusted website certificates (Mozilla's list, from certifi): XP's own are too old for
# today's sites. Refresh: cp <python>/site-packages/pip/_vendor/certifi/cacert.pem tools/xp-browser/
cp "$here/tools/xp-browser/cacert.pem" "$pkg/"
cp -r "$here/tools/xp-browser/drivers" "$pkg/"
if [ "$zip_in" ]; then
    cp "$here/dreamdial-core/build/win32/dreamdial-window.exe" "$pkg/"
    "$here/tools/xp-browser/make-lite.sh" "$zip_in" "$pkg"
    needs='Windows XP SP3 or newer and a Pentium 4 or newer CPU (the window is a
trimmed Supermium browser in browser\, which needs SSE2).'
else
    needs='Windows XP SP3 or newer. This is the Lite version: a lighter window
that does not use a browser.'
fi
# the legacy window (Settings > Look), also used when the browser one can't start
make -s -C "$here/dreamdial/native" dreamdial-legacy.exe
mkdir -p "$pkg/native"
cp "$here/dreamdial/native/dreamdial-legacy.exe" "$pkg/native/"
# portable: with this folder there, everything DreamDial keeps goes in it
mkdir "$pkg/data"
printf 'DreamDial keeps your settings, VMU saves, play history and logs in this\r\nfolder. Copy it into a newer version to keep them. Without this folder they\r\ngo in your Windows user folder instead.\r\n' > "$pkg/data/README.txt"
sh "$here/tools/package/licences.sh" "$pkg"
cat > "$pkg/README.txt" <<TXT
DreamDial - DreamPi and dial-up ISP for desktop          ($version)

Needs $needs

1. Plug in the USB modem. Conexant-based USB modems (Lenovo USB Modem and
   other RD02-D400 / CX93010 ones) need this driver on XP first:
   Device Manager -> the "USB Modem" with a yellow mark -> Update Driver ->
   "No, not this time" -> "Install from a list or specific location" ->
   "Don't search. I will choose" -> Have Disk -> this folder's drivers\\
   -> conexant-usb-modem.inf -> Continue Anyway. It shows up as a COM port.
   If you installed a Dell or Conexant driver for it, remove that first in
   Add or Remove Programs, then restart the PC.
2. Start DreamDial.exe and press Start. The dial tone plays.
3. Dial from the Dreamcast.

Portable: keep all these files and folders together. Your settings, VMU
saves and play history are in the data folder; copy it into a newer version
to keep them. (An earlier DreamDial kept them in the DreamDial folder of
%APPDATA% or %LOCALAPPDATA%: copy what's in there into data to bring them.)
TXT
(cd "$stage" && python3 -c "import shutil, sys; n = sys.argv[1]; shutil.make_archive(n, 'zip', '.', n)" "$name")
zip=$out/DreamDial-$version-${name#DreamDial-}.zip
mv -f "$stage/$name.zip" "$zip"
echo "$zip: $(du -h "$zip" | cut -f1)"
