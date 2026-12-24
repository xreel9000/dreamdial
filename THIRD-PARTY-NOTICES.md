# Third-party notices

DreamDial is free software under the Mozilla Public License, version 2.0
(MPL-2.0). See `LICENSE`.

It contains, links with or ships the following works. Each keeps its own
licence; the full texts are in the folders named below (or, for parts
fetched at build time, in their own packages).

## Code in this repository

| Part | Licence | Where |
|---|---|---|
| **DreamPi** by Kazade (Luke Benstead), the project DreamDial grew from: game fixes, server redirects, Dreamcast Now support | MIT | re-implemented in the C core (`dreamdial-core/`); its licence text is below |
| **lwIP** (PPP server and TCP/IP for the C core) | BSD 3-clause | `dreamdial-core/third_party/lwip/COPYING` (patched: `dreamdial-core/third_party/patches/`) |
| **Mbed TLS** 4.1 (HTTPS client) | Apache 2.0 or GPL 2.0-or-later, used under Apache 2.0 | `dreamdial-core/third_party/mbedtls/LICENSE` |
| **Microsoft WebView2 SDK** (Windows 10/11 window: WebView2Loader.dll and its header, unmodified) | BSD 3-clause style | `dreamdial-core/third_party/webview2/LICENSE.txt` |
| **cJSON** (Retro app) | MIT | `dreamdial/native/third_party/cjson/LICENSE` |
| **stb_image** (Retro app) | MIT or public domain | end of `dreamdial/native/third_party/stb/stb_image.h` |
| **certifi / Mozilla CA list** (`tools/xp-browser/cacert.pem`, shipped with the XP package) | MPL 2.0 | header of the file; https://mozilla.org/MPL/2.0/ |
| **DejaVu Sans Mono** font, fewer characters (`dreamdial/web/font/`) | Bitstream Vera / DejaVu licence | `dreamdial/web/font/LICENSE.txt` |

## Fetched at build time, shipped in packages

| Part | Licence | Notes |
|---|---|---|
| **IUP** (Tecgraf/PUC-Rio), the Retro app's toolkit | MIT | downloaded by `dreamdial/native/build-iup.sh`, linked into `dreamdial-legacy` |
| **Supermium** (Chromium-based browser), the window of the Windows XP package | BSD 3-clause (Chromium and its own third-party parts) | repackaged unmodified by `tools/xp-browser/make-lite.sh`; its licence and credits files stay in its folder |
| **libusb** 1.0 (Linux packages) | LGPL 2.1 or later | Ubuntu 20.04's unmodified library, in `lib/`; can be replaced with another build. Source: https://packages.ubuntu.com/source/focal/libusb-1.0 |
| **Noto Emoji** font (XP package) | SIL Open Font License 1.1 | shipped as `browser/NotoEmoji.ttf` |

## Following the design of

- **The packet-fix helpers by Jonas Karlsson** (dcgamespy, dc2k2, dcvoip; MIT,
  © 2016-2018 Jonas Karlsson), shipped with DreamPi: DreamDial's game fixes
  (`dreamdial-core/src/net/nat.c`) do the same job. No code copied (DreamPi ships them
  only as binary packages).

- **dreamcast-cloud-vmu** by Robert Dale Smith and **dreamuploader** by ticky
  (both MIT): the VMU save layout and upload format. No code copied.

## Artwork

- **2D VMU drawings** (`dreamdial/web/vmu/vmu-flat-*.png`) by **DecyGenus**, drawn for
  DreamDial and used with permission.

- **Setup photos** (`dreamdial/web/setup/`), resized; from Wikimedia Commons unless noted:
  - Dreamcast (`dreamcast.jpg`): Evan-Amos, modified by Gunnar; public domain.
    https://commons.wikimedia.org/wiki/File:Sega-Dreamcast-Console-FL.png
  - Phone adapter (`ata.jpg`, "Linksys PAP2T Internet Phone Adapter"): Антон Пищулин,
    [CC BY-SA 4.0](https://creativecommons.org/licenses/by-sa/4.0/).
    https://commons.wikimedia.org/wiki/File:Linksys_PAP2T_Internet_Phone_Adapter.jpg
  - USB modem (`usb.jpg`) and Apple USB Modem (`apple.jpg`): found on the web, not from
    Wikimedia Commons; source and licence not known.

## Online services (not bundled)

Dreamcast Now (dreamcast.online), Dreamcast Live (dreamcastlive.net),
Sylverant and the DreamPi DNS/redirect lists are used over the network;
their data stays theirs.

## DreamPi licence

```
The MIT License (MIT)

Copyright (c) 2015 Luke Benstead

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
```
