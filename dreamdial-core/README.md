# dreamdial-core

DreamDial's app, in C. It answers the Dreamcast's call and shares the PC's internet
connection with it (or passes the call on to DCNet or a Saturn NetLink game), without pppd, iptables or admin rights. One code base for Linux and
Windows (7/10/11; XP as experimental).

Two programs:

- **`dreamdial-core`**, the engine: answers calls on a hardware (AT) modem, the Apple
  USB Modem (SoftV90) or a SIP phone adapter, runs PPP and the NAT, and reports to the
  GUI through `@@key value` lines on stdout (`--gui`).
- **`dreamdial-gui`**, the app: serves the interface (`../dreamdial/web/index.html`) on
  127.0.0.1 behind a secret token, runs the engine as a child program, keeps the
  settings, fetches the web feeds and opens the window.

C99 (C11 + pthreads for the softmodem parts). The only outside code is lwIP (BSD) and
mbedTLS (Apache-2.0), both vendored in `third_party/`. SoftV90 itself is built from
`../src` (`dsp/`, `modem/`, `api/`) into `build/libsoftv90.a`. Our own parsers read
packets through `src/util/buf.h`.

## Build and test

| Command | What |
|---|---|
| `make` | both programs (Linux; the Apple modem needs libusb-1.0) |
| `make test` | every test, with and without sanitizers, plus a whole fake call through the real program (`test_daemon --external`, driven only by its `@@` lines like the GUI) and the GUI end to end |
| `make win` | cross-builds 64- and 32-bit `.exe` files with MinGW-w64 |
| `make wintest` | the platform checks, a fake call and the GUI test under Wine |
| `make fuzz` | the libFuzzer targets (clang) |

`BUILD=/some/dir` puts the Linux build elsewhere, e.g. to test while the app runs.
The Windows builds link only to DLLs every Windows since XP has (msvcrt, kernel32,
ws2_32, iphlpapi, winmm, advapi32, crypt32), with headers at the XP API level.

## Layout

Headers are included by relative path (`"../util/json.h"`), so no `-I` is needed.

### `src/app/`: the engine program

| File | What |
|---|---|
| `main.c` | options (`parse_options()`), one setup function per feature, `@@status` lines, log file, folders |
| `daemon.c` | hardware-modem call loop: wait, 8 s, answer, 5 s after CONNECT, PPP, hang up, repeat (DreamPi's timings) |
| `softdaemon.c` | softmodem call loop (phone adapter or Apple modem): answer with SoftV90, PPP, hang up, repeat |
| `advice.c` | what to tell the user when the modem can't be used: one place for the wording (LCD line, log ✖ / → lines) |
| `log.c` | the shared logger |

### `src/modem/`: the lines

| File | What |
|---|---|
| `modem.c` | AT modem control: reset, voice check, dial tone, DTMF digits, answer, call report |
| `softcall.c` | one softmodem call: the line, SoftV90 on its own DSP thread, data bytes handed to `link.c` |
| `softv90.h` | the part of SoftV90's session API the core uses |
| `apple.c`, `applemodem.c` | the Apple USB Modem (05ac:1401) through raw libusb: off-hook, dial tone, digits, then audio for softcall |
| `callsound.c` | the sound of a call from a Conexant USB modem, on Linux (experimental) |
| `rtline.c` | the live Apple modem + SoftV90 loop, also built as `librtline.so` for the Python research tools (`make rtline` at the top) |
| `sip.c` | the phone adapter as the line: a small SIP server and one G.711 µ-law RTP stream |
| `ata.c` | phone adapter setup (Cisco SPA112 / SPA122 / ATA 191 / ATA 192): find it, back up and change its settings |
| `ata_sipura.c` | the same setup for Linksys PAP2T / SPA2102 / SPA3102 (settings read off their web page) |
| `ata_gs.c` | the same setup for Grandstream HT801 V2 / HT802 V2 |
| `ata_obi.c` | the same setup for Obihai OBi200 / OBi202 |
| `ata_guide.c` | every setting explained, for setting up any other adapter by hand |

### `src/net/`: PPP and the internet connection

| File | What |
|---|---|
| `link.c` | one call: lwIP's PPP server on the line + the NAT; ends on hang-up, carrier loss or silence |
| `nat.c` | user-space NAT: TCP relayed through lwIP, UDP flows, ping, the DNS proxy, server redirects, DreamPi's game fixes (dcgamespy, dc2k2, dcvoip), inbound game ports |
| `dcnet.c` | a call to DCNet (`--dcnet`, or dialling `*69` first): the PPP server is at DCNet's end, we pass the modem's bytes on |
| `saturn.c` | Sega Saturn NetLink calls, known by the number dialled: finds the other player or the game's server and passes the bytes on (no PPP) |
| `shaper.c` | download shaper (`--shape`, off by default; the app's switch uses 0.85 x the CONNECT speed): paces packets just under the line rate so the modem's buffer stays empty, with per-flow fair queueing so a game packet goes ahead of a download |
| `upnp.c` | asks the home router (UPnP IGD) to forward the game ports to this PC; removes them on exit |
| `dcnat.c` | parser for DreamPi's server redirect list (downloaded, so untrusted): strict IPv4, private targets skipped |
| `dnsq.c` | one DNS lookup (the public IP, for the Planet Ring voice fix) |
| `http.c` | HTTP/1.1 text side: URLs, requests (no header injection), an incremental reply reader with size caps |
| `https.c` | the HTTP(S) client: non-blocking in the event loop, or blocking at start-up; certificates checked against the OS's roots and the host name; GET redirects (never https -> http) |
| `hdlc.c` | async HDLC framing (tests and packet tools) |
| `glue.c` | what lwIP needs from the program (the real clock) |

### `src/services/`: what runs around the calls

| File | What |
|---|---|
| `dcnow.c` | Dreamcast Now: while a call is up, a POST every 15 s with the hashed name of the game's last lookup |
| `dcnow_site.c` | the Dreamcast Now website for the app: profile name and picture |
| `vmu.c`, `vmu_page.c`, `vmu_app.c`, `vmu_format.c`, `vmu_util.c` | VMU saves: the store, the Dreamcast's page (`http://vmu`), the app's VMU tab, Sega's file formats, helpers |
| `feeds.c`, `feeds_sites.c`, `feeds_games.c`, `feeds_events.c`, `feeds_play.c`, `feeds_util.c` | the app's web feeds: fetching, Sylverant and Dreamcast Now, the games list, the Dreamcast Live events calendar, "My play", helpers |
| `feeds_news.c` | the News tab: the sites' RSS feeds |
| `feeds_update.c` | is there a newer release on GitHub? It only tells, nothing is downloaded |
| `playlog.c` | your own play sessions (`playtime.json`) |

### `src/gui/`: `dreamdial-gui`

| File | What |
|---|---|
| `gui_main.c` | the program: folders, token, windows, quitting |
| `gui_http.c` | the local web server, `/events`, the routes, the event loop |
| `gui_ctl.c` | settings, state, running the engine, what the page is told |
| `speaker.c` | the handshake speaker: plays the call audio the engine writes, like an old modem's |
| `win_webview.c` | `dreamdial-webview.exe`, the window on Windows 10 and 11 (WebView2) |
| `win_window.c` | `dreamdial-window.exe`, the window on other Windows |

### `src/platform/` and `src/util/`

| File | What |
|---|---|
| `plat.h`, `plat_posix.c`, `plat_win32.c` | the OS layer: clock, non-blocking sockets, serial port, poll, ping, stop requests, MAC address, CA roots |
| `buf.h` | bounds-checked byte reader/writer used by every parser of ours |
| `json.c` | JSON reader/writer (depth and size caps) |
| `file.c` | whole-file read and safe write |
| `version.h` | DreamDial's version, for the app, the engine and the update check |
| `logs.c` | the logs folder: one folder per day, old days cleaned up |
| `md5.c`, `civil.h` | MD5 (Gravatar names only), calendar maths |

### The rest

| Path | What |
|---|---|
| `third_party/lwip/` | lwIP 2.2.1 (BSD): PPP server + TCP/IP stack |
| `third_party/patches/lwip-dreamdial.patch` | our small changes to lwIP (see below) |
| `port/` | lwIP settings (`lwipopts.h`), compiler glue, hooks into our code |
| `third_party/mbedtls/` | mbedTLS 4.1.2 LTS (Apache-2.0), unmodified, trimmed to the library sources |
| `port/mbedtls/` | our mbedTLS settings (TLS 1.2/1.3 client only), the OS random source |
| `tests/` | `test_*.c` per subject; `test_gui.py` + `fake_engine.c` (the GUI end to end, also under Wine); `https_server.py` + `tls/` (real TLS against local servers); `vmu_crosscheck.py`, `feeds_crosscheck.py` (byte-for-byte against the archived Python app) |
| `fuzz/` | libFuzzer targets for every parser that reads outside input; `plat_fake.c` keeps them off the real network |
| `tools/` | generators for `html_entities.h`, `sjis_table.h` and the VMU fuzz seeds |

Comments that name `dreamdial_engine.py`, `dreamdial_gui.py`, `dreamdial_vmu.py`,
`dreamdial_ata.py` or `dreamdial_games.py` mean the first, Python version of the app,
now in `../archive/python-app/`; the C code was ported from it and keeps its behaviour
(same folders, settings keys and Dreamcast Now ID). `src/hw/*.py` and `src/sim/*.py`
are the Python research tools in `../src`.

## How it works

**PPP** (lwIP) matches what DreamPi asked pppd for: `local:remote`, `ms-dns`,
`noccp`, optional `require-pap`, LCP echo 10 s x 3.

**NAT**: lwIP ends the Dreamcast's TCP connections and our code relays each to an
ordinary PC socket (tun2socks style). UDP and ICMP never reach lwIP:
`LWIP_HOOK_IP4_INPUT` hands them to `nat.c`, which keeps the Dreamcast's source port
when the PC can bind it. lwIP can't listen on every TCP port, so the same hook opens a
listener for the destination of each new SYN just before lwIP looks for one.

**Port forwarding** (`--port-forwarding`, DreamPi's port list): during a call the PC
listens on the game ports. Each TCP connection a caller makes is opened toward the
Dreamcast by lwIP from the caller's own address and port. At start-up the router is
asked by UPnP to send those ports here (`--no-upnp` to skip), and the mappings are
removed on exit. They are asked for a day and renewed every 12 hours, so after a crash
the router drops them by itself. Routers that only take permanent ones keep them until
the next run, which takes them over and removes them when it exits.

**HTTPS** (mbedTLS) for Dreamcast Now, the redirect list and the app's feeds. Roots
come from the OS (Linux bundle file or `SSL_CERT_FILE`; Windows ROOT store via
crypt32), no bundle shipped. Random numbers: getrandom / RtlGenRandom (no bcrypt.dll,
so XP stays possible). If HTTPS can't start, those are off and calls work the same.

**Dial tone** is made in code, by region (`--dial-tone north-america` (default), `uk`,
`europe` (425 Hz), `france` (440 Hz), `japan` (400 Hz)).

**Permissions**: no root, only access to the modem. If the port can't be opened the
engine says so (`@@error No permission to use the modem ...`) and the log names the
fix (`../dreamdial/60-dreampi-modems.rules`, or the group to join).

### Files

On Windows, a `data` folder next to `DreamDial.exe` holds all of these (the zips have one).
The Windows column is where they go without it.

| What | Linux | Windows |
|---|---|---|
| Logs | `~/.local/state/dreamdial/logs/<day>/`: `session-HH-MM-SS.log` per run, `applemodem.log`, recorded calls (`--record-calls` only); old days cleaned up at start | `%LOCALAPPDATA%\DreamDial\logs` (XP: `%APPDATA%`) |
| VMU saves | `~/.local/share/dreamdial/vmu` | `%LOCALAPPDATA%\DreamDial\vmu` |
| Redirect list | `~/.local/share/dreamdial/dcnat.txt` | `%LOCALAPPDATA%\DreamDial\dcnat.txt` |

`--log-file PATH` / `--no-log-file`, `--vmu-dir`, `--no-vmu`, `--redirects FILE`,
`--no-redirects`. The redirect list is downloaded from shumania.ddns.net at start (5 s
limit) and saved only after a good download; that copy is used when the server is down.

**VMU page**: answered inside the program on the PC's end of the link (port 80), so no
port is opened on the PC and Windows shows no firewall prompt for it. `vmu`, `vmu.local`,
`vmu.dreampi` and `dreampi.vmu` are answered by the DNS proxy.

**Dreamcast Now**: on unless `--no-dcnow`. ID = sha256 of the PC's MAC address (the
same as DreamPi and the earlier versions of DreamDial), or `--dcnow-id`. `@@dcnow_id`
at start, `@@dcnow online/offline` per call.

### lwIP patches

1. `ip4.c`: `LWIP_HOOK_IP4_ACCEPT_ANY`: accept packets for any destination on the
   Dreamcast's link, so its TCP connections to internet hosts end in lwIP (the NAT).
2. `auth.c`: `PPP_AUTH_ACCEPT_ANY`: any PAP login works (DreamPi's `* * "" *`).
3. `lcp.c`, `ipcp.c`: `memcpy` on overlapping ranges -> `memmove` when moving
   rejected options (found by our fuzzer; the result depended on the C library).

## Not yet

- The Dreamcast's SYN is accepted before the PC's connect succeeds (reset if it
  fails); holding it until then would be closer to a real router.
- Windows: the COM port is checked every 1 ms while waiting (overlapped I/O would be
  better); the first game-port bind brings up a Windows Firewall prompt; the `.exe`
  files aren't signed (SmartScreen warning). XP builds are experimental.
- VJ header compression: lwIP has it, off until it has its own tests.
- Updating from inside the app, with signed downloads.
