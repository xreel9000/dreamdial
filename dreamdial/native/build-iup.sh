#!/bin/sh
# SPDX-License-Identifier: MPL-2.0
# Fetch and build the IUP GUI toolkit (MIT licence) for the legacy DreamPi app.
# Result: third_party/iup/include + third_party/iup/lib/libiup.a (GTK 3 build).
# Needs: curl, make, a C compiler and the GTK 3 development headers.
#
#   build-iup.sh win32    the Windows one instead (needs mingw-w64): lib-win32/libiup.a,
#                         for Windows XP and later
set -eu
VER=3.31
SHA256=ad82f62b0782e46ff7d4ab16765df21cb17e67ac6b8e72c50cc8551ff54a1474
HERE=$(cd "$(dirname "$0")" && pwd)
DEST="$HERE/third_party/iup"
WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT

echo "Downloading IUP $VER sources..."
curl -fsSL -o "$WORK/iup.tar.gz" \
  "https://sourceforge.net/projects/iup/files/$VER/Docs%20and%20Sources/iup-${VER}_Sources.tar.gz/download"
echo "$SHA256  $WORK/iup.tar.gz" | sha256sum -c - >/dev/null || { echo "IUP: wrong checksum" >&2; exit 1; }
tar xzf "$WORK/iup.tar.gz" -C "$WORK"

if [ "${1:-}" = win32 ]; then
    echo "Building (Windows, XP and later)..."
    # IUP's own XP settings. Its drawing layer (win/wdl) finds Direct2D or GDI+ at run time.
    # The file list is the Makefile's: SRC up to the first ifdef, then the native Windows part.
    cd "$WORK/iup/src"
    common=$(awk '/^SRC = /{on=1} on{print} on&&!/\\$/{exit}' config.mak | sed 's/^SRC = //;s/\\$//')
    native=$(awk '/SRC \+= win\/iupwin_common.c/{on=1} on{print} on&&!/\\$/{exit}' config.mak | sed 's/.*SRC += //;s/\\$//')
    mkdir obj shim
    for h in ShlObj Windows CommCtrl ShellAPI; do       # some files use the Windows spelling
        echo "#include <$(echo $h | tr A-Z a-z).h>" > shim/$h.h
    done
    # touch gestures: a Windows 7 function, XP won't start a program that asks for it
    sed -i 's/^\( *\)if (!iupStrBoolean(value))$/\1if (0)/; /GESTURECONFIG config;/,/SetGestureConfig/d' win/iupwin_touch.c
    for f in $common $native win/iupwin_draw_wdl.c win/iupwin_draw_gdi.c win/iupwin_image_wdl.c win/wdl/*.c win/iupwindows_main.c win/iupwindows_help.c win/iupwindows_info.c; do
        echo "$f"
    done | xargs -P "$(nproc)" -I{} sh -c 'i686-w64-mingw32-gcc -O2 -mcrtdll=msvcrt-os -w -Wno-incompatible-pointer-types \
        -I../include -I. -Iwin -Iwin/wdl -Ishim -DCOBJMACROS -DUSE_NEW_DRAW -DSM_DIGITIZER=94 -DNID_READY=0x80 \
        -D_WIN32_WINNT=0x0501 -DWINVER=0x0501 -D_WIN32_IE=0x0600 -DNOTREEVIEW -DUNICODE -D_UNICODE \
        -c "$1" -o "obj/$(basename "$1" .c).o"' sh {} >"$WORK/build.log" 2>&1 || {
        grep -m 20 -E "error|undefined" "$WORK/build.log"; echo "IUP build failed"; exit 1; }
    mkdir -p "$DEST/lib-win32"
    rm -f "$DEST/lib-win32/libiup.a"
    i686-w64-mingw32-ar rcs "$DEST/lib-win32/libiup.a" obj/*.o
    [ -d "$DEST/include" ] || cp -r "$WORK/iup/include" "$DEST/include"
    cp "$WORK/iup/COPYRIGHT" "$DEST/COPYRIGHT"
    cp "$WORK/iup/src/win/wdl/COPYRIGHT" "$DEST/COPYRIGHT-windrawlib"
    echo "IUP $VER for Windows ready in $DEST"
    exit 0
fi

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
