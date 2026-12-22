#!/bin/sh
# SPDX-License-Identifier: MPL-2.0
# Fetch and build the IUP GUI toolkit (MIT licence) for the legacy DreamPi app.
# Result: third_party/iup/include + third_party/iup/lib/libiup.a (GTK 3 build).
# Needs: curl, make, a C compiler and the GTK 3 development headers.
set -eu
VER=3.31
HERE=$(cd "$(dirname "$0")" && pwd)
DEST="$HERE/third_party/iup"
WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT

echo "Downloading IUP $VER sources..."
curl -fsSL -o "$WORK/iup.tar.gz" \
  "https://sourceforge.net/projects/iup/files/$VER/Docs%20and%20Sources/iup-${VER}_Sources.tar.gz/download"
tar xzf "$WORK/iup.tar.gz" -C "$WORK"

# Patch: IUP paints every tab title with the window colour, which shows as dark boxes on
# themes whose tab bar is a different shade (e.g. Breeze Dark). Leave tab titles to the theme.
sed -i 's|^\(\s*\)iupgtkSetBgColor(tab_label, r, g, b);|\1/* dreamdial: keep the theme'"'"'s tab colours */|' \
  "$WORK/iup/src/gtk/iupgtk_tabs.c"

echo "Building (GTK 3)..."
# Newer distros keep harfbuzz headers in their own folder, which IUP's makefiles don't add.
CPATH="/usr/include/harfbuzz${CPATH:+:$CPATH}" make -C "$WORK/iup/src" USE_GTK3=Yes -j"$(nproc)" >"$WORK/build.log" 2>&1 || {
  tail -30 "$WORK/build.log"; echo "IUP build failed"; exit 1; }

mkdir -p "$DEST/lib"
rm -rf "$DEST/include"
cp -r "$WORK/iup/include" "$DEST/include"
cp "$WORK"/iup/lib/*/libiup.a "$DEST/lib/"
cp "$WORK/iup/COPYRIGHT" "$DEST/COPYRIGHT"
echo "IUP $VER ready in $DEST"
