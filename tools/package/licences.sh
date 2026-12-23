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
