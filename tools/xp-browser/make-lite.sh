#!/bin/sh
# SPDX-License-Identifier: MPL-2.0
# DreamDial's XP window: a trimmed copy of Supermium (Chromium for XP, 32-bit,
# SSE2) that only shows DreamDial's page. Nothing is recompiled: the official
# portable build is unpacked and what DreamDial never uses is left out.
#
#   tools/xp-browser/make-lite.sh supermium_NNN_32_nonsetup.zip OUTDIR
#
# OUTDIR gets browser/ (chrome.exe + its version folder). The zip is checked
# against SUPERMIUM_SHA256 if that is set.
set -eu
zip=$1
out=$2
[ -f "$zip" ] || { echo "no such zip: $zip" >&2; exit 2; }
if [ -n "${SUPERMIUM_SHA256:-}" ]; then
    echo "$SUPERMIUM_SHA256  $zip" | sha256sum -c - >/dev/null || { echo "checksum mismatch" >&2; exit 1; }
fi
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
unzip -q "$zip" -d "$tmp"
src="$tmp/Supermium"
ver=$(cd "$src" && ls -d [0-9]*.[0-9]*.[0-9]*.[0-9]* | sort -V | tail -1)
[ -n "$ver" ] || { echo "no version folder in the zip" >&2; exit 1; }
rm -rf "$out/browser"
mkdir -p "$out/browser/$ver/Locales"

# top level: the launcher and Supermium's XP compatibility DLLs
for f in "$src"/*; do
    b=$(basename "$f")
    case "$b" in
        *.cmd|uninstall.exe|chrome_proxy.exe|"$ver"|[0-9]*.[0-9]*.[0-9]*.[0-9]*) ;;  # shortcuts, PWA proxy, old versions
        *) cp -p "$f" "$out/browser/" ;;
    esac
done

# the version folder: the engine, its data, English, the graphics libraries
v="$src/$ver"
for f in chrome.dll chrome_elf.dll resources.pak chrome_100_percent.pak icudtl.dat v8_context_snapshot.bin \
         snapshot_blob.bin libEGL.dll libGLESv2.dll d3dcompiler_47.dll eventlog_provider.dll "$ver.manifest"; do
    [ -f "$v/$f" ] && cp -p "$v/$f" "$out/browser/$ver/"
done
cp -p "$v"/Locales/en-US.pak* "$out/browser/$ver/Locales/"
# emoji and flags for the page (XP has no emoji font); served by dreamdial-gui
[ -f "$tmp/NotoEmoji.ttf" ] && cp -p "$tmp/NotoEmoji.ttf" "$out/browser/"

echo "Supermium $ver lite: $(du -sh "$out/browser" | cut -f1) (full: $(du -sh "$src" | cut -f1))"
