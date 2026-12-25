#!/bin/sh
# SPDX-License-Identifier: MPL-2.0
# DreamDial for Windows 10 and 11 (64-bit): one folder, zipped. The window is
# Microsoft's WebView2, a part of Windows. (Windows XP: tools/xp-browser.)
#
#   tools/package/package-win.sh [OUTDIR]
#
# Run DreamDial.exe from the folder. Builds dreamdial-core first.
set -eu
here=$(cd "$(dirname "$0")/../.." && pwd)
out=${1:-$here/dist}
b=$here/dreamdial-core/build/win64
make -s -C "$here/dreamdial-core" build/win64/dreamdial-gui.exe build/win64/dreamdial-core.exe build/win64/dreamdial-webview.exe
# Made in a new temporary folder: a DreamDial folder already in OUTDIR may be in use, with
# someone's settings and saves in its data folder. Only the zip goes to OUTDIR.
mkdir -p "$out"
out=$(cd "$out" && pwd)
stage=$(mktemp -d)
trap 'rm -rf "$stage"' EXIT
[ -z "$(git -C "$here" status --porcelain --untracked-files=no 2>/dev/null)" ] ||
    echo "warning: uncommitted changes: Settings > About will name the last commit. Commit before a release." >&2
version=$(sed -n 's/^#define DREAMDIAL_VERSION "\(.*\)"/\1/p' "$here/dreamdial-core/src/util/version.h")
pkg=$stage/DreamDial
mkdir -p "$pkg"
cp "$b/dreamdial-gui.exe" "$pkg/DreamDial.exe"          # the one to run gets the plain name
cp "$b/dreamdial-core.exe" "$b/dreamdial-webview.exe" "$b/WebView2Loader.dll" "$pkg/"
x86_64-w64-mingw32-strip "$pkg/DreamDial.exe" "$pkg/dreamdial-core.exe" "$pkg/dreamdial-webview.exe"
python3 "$here/tools/package/windowed.py" "$pkg/DreamDial.exe"
cp -r "$here/dreamdial/web" "$pkg/"
cp "$here/dreamdial/games.json" "$here/tools/xp-browser/cacert.pem" "$pkg/"
for f in logo.png dcnat.txt; do         # not in git (dreamdial/.gitignore)
    if [ -f "$here/dreamdial/$f" ]; then
        cp "$here/dreamdial/$f" "$pkg/"
    else
        echo "warning: dreamdial/$f is missing, the package goes without it" >&2
    fi
done
# the Lite app (Settings > Look), also used when the modern window can't open:
# the 32-bit build the XP package ships, which 64-bit Windows runs as it is
make -s -C "$here/dreamdial/native" dreamdial-legacy.exe
mkdir -p "$pkg/native"
cp "$here/dreamdial/native/dreamdial-legacy.exe" "$pkg/native/"
# portable: with this folder there, everything DreamDial keeps goes in it
mkdir "$pkg/data"
printf 'DreamDial keeps your settings, VMU saves, play history and logs in this\r\nfolder. Copy it into a newer version to keep them. Without this folder they\r\ngo in your Windows user folder instead.\r\n' > "$pkg/data/README.txt"
sh "$here/tools/package/licences.sh" "$pkg"
cat > "$pkg/README.txt" <<TXT
DreamDial - DreamPi and dial-up ISP for desktop          ($version)

For Windows 10 and 11 (64-bit).

1. Unzip the whole folder first (don't run it from inside the zip).
2. Start DreamDial.exe. Windows may say it protected your PC, because the
   program isn't signed: More info -> Run anyway.
3. If Windows Firewall asks about DreamDial, allow it. A phone adapter
   can't call this PC otherwise.
4. Plug in your USB modem, or set up your phone adapter in
   Settings > Phone adapter. Press Start, then dial from the Dreamcast.

The window uses Microsoft WebView2, which Windows 11 and nearly every
Windows 10 already have. Without it, DreamDial opens as the Lite app, a
lighter window you can also pick in Settings.

Portable: keep all these files and folders together. Your settings, VMU
saves and play history are in the data folder; copy it into a newer version
to keep them. (An earlier DreamDial kept them in the DreamDial folder of
%APPDATA% or %LOCALAPPDATA%: copy what's in there into data to bring them.)
TXT
sed -i 's/$/\r/' "$pkg/README.txt"
(cd "$stage" && python3 -c 'import shutil; shutil.make_archive("DreamDial-win64", "zip", ".", "DreamDial")')
# never ship without the Lite app: look inside the finished zip
python3 -I -c 'import sys, zipfile; sys.exit("DreamDial/native/dreamdial-legacy.exe" not in zipfile.ZipFile(sys.argv[1]).namelist())' \
    "$stage/DreamDial-win64.zip" || {
    echo "error: native/dreamdial-legacy.exe is missing from the package" >&2
    exit 1
}
mv -f "$stage/DreamDial-win64.zip" "$out/"
echo "$out/DreamDial-win64.zip: $(du -h "$out/DreamDial-win64.zip" | cut -f1)"
