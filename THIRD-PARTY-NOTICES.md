# Third-party notices

It contains, links with or ships the following works. Each keeps its own
licence; the full texts are in the folders named below (or, for parts
fetched at build time, in their own packages).

## Code in this repository

| Part | Licence | Where |
|---|---|---|
| **DreamPi** by Kazade (Luke Benstead), the project DreamDial grew from: game fixes, server redirects, Dreamcast Now support | MIT | ported into `dreamdial/dreamdial_engine.py` and the C core; notice kept in the source |
| **lwIP** (PPP server and TCP/IP for the C core) | BSD 3-clause | `dreamdial-core/third_party/lwip/COPYING` (patched: `dreamdial-core/third_party/patches/`) |
| **Mbed TLS** 4.1 (HTTPS client) | Apache 2.0 or GPL 2.0-or-later, used under Apache 2.0 | `dreamdial-core/third_party/mbedtls/LICENSE` |
| **cJSON** (legacy app) | MIT | `dreamdial/native/third_party/cjson/LICENSE` |
| **certifi / Mozilla CA list** (`tools/xp-browser/cacert.pem`, shipped with the XP package) | MPL 2.0 | header of the file; https://mozilla.org/MPL/2.0/ |

## Fetched at build time, shipped in packages

| Part | Licence | Notes |
|---|---|---|
| **IUP** (Tecgraf/PUC-Rio), the legacy app's toolkit | MIT | downloaded by `dreamdial/native/build-iup.sh`, linked into `dreamdial-legacy` |
| **Supermium** (Chromium-based browser), the window of the Windows XP package | BSD 3-clause (Chromium and its own third-party parts) | repackaged unmodified by `tools/xp-browser/make-lite.sh`; its licence and credits files stay in its folder |
| **Noto Emoji** font (XP package) | SIL Open Font License 1.1 | shipped as `browser/NotoEmoji.ttf` |

## Following the design of

- **dreamcast-cloud-vmu** by Robert Dale Smith and **dreamuploader** by ticky
  (both MIT): the VMU save layout and upload format. No code copied.

## Online services (not bundled)

Dreamcast Now (dreamcast.online), Dreamcast Live (dreamcastlive.net),
Sylverant and the DreamPi DNS/redirect lists are used over the network;
their data stays theirs.
