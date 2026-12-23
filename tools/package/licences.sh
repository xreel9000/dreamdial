#!/bin/sh
# SPDX-License-Identifier: MPL-2.0
# Puts DreamDial's licence and those of the parts it ships into a package.
#   licences.sh PACKAGE_DIR
set -eu
here=$(cd "$(dirname "$0")/../.." && pwd)
t=$here/dreamdial-core/third_party
cp "$here/LICENSE" "$1/LICENSE.txt"
cp "$here/THIRD-PARTY-NOTICES.md" "$1/THIRD-PARTY-NOTICES.txt"
mkdir -p "$1/licences"
cp "$t/lwip/COPYING" "$1/licences/lwIP.txt"
cp "$t/mbedtls/LICENSE" "$1/licences/MbedTLS.txt"
if [ -f "$1/WebView2Loader.dll" ]; then
    cp "$t/webview2/LICENSE.txt" "$1/licences/WebView2.txt"
fi
if [ -f "$1/native/dreamdial-legacy.exe" ]; then
    n=$here/dreamdial/native/third_party
    cp "$n/iup/COPYRIGHT" "$1/licences/IUP.txt"
    cp "$n/iup/COPYRIGHT-windrawlib" "$1/licences/WinDrawLib.txt"
    cp "$n/cjson/LICENSE" "$1/licences/cJSON.txt"
    sed -n '/^This software is available under 2 licenses/,/^\*\//p' "$n/stb/stb_image.h" | sed '$d' > "$1/licences/stb_image.txt"
fi
