# dreamdial-core

The portable C core of DreamDial: it answers the Dreamcast's PPP and shares the PC's
internet connection, without pppd, iptables or admin rights. One code base for
Linux and Windows (7/10/11 first, XP later).

C99. The only outside code is lwIP (BSD licence) and mbedTLS (Apache-2.0), both
vendored in `third_party/` (credit them in the About tab). Our own parsers read
packets through `src/util/buf.h`.

## Layout

Our sources in `src/`, by subject:

| Folder | What |
|---|---|
| `src/app/` | the `dreamdial-core` program: options, call loops, advice, logger |
| `src/modem/` | modems: AT control, SoftV90, Apple USB Modem, phone adapter (SIP/ATA) |
| `src/net/` | PPP, NAT, shaper, DNS, UPnP, HTTP(S), lwIP glue |
| `src/services/` | Dreamcast Now, game feeds, VMU saves page, play log |
| `src/gui/` | `dreamdial-gui` (the app's backend), speaker, Windows window |
| `src/platform/` | the OS layer (`plat.h`, POSIX and Win32) |
| `src/util/` | JSON, MD5, `buf.h` |

Headers are included by relative path (`"../util/json.h"`), so no `-I` is needed.

| Path | What |
|---|---|
| `third_party/lwip/` | lwIP 2.2.1 (BSD licence): PPP server + TCP/IP stack |
| `third_party/patches/lwip-dreamdial.patch` | our small changes to lwIP, 21 lines (see below) |
| `port/` | lwIP settings (`lwipopts.h`), compiler glue, hooks into our code |
| `third_party/mbedtls/` | mbedTLS 4.1.2 LTS (Apache-2.0), unmodified, trimmed to the library sources |
| `port/mbedtls/` | our mbedTLS settings (TLS 1.2/1.3 client only), the OS random source, `mbedtls.mk` |
| `src/net/http.c` | HTTP/1.1 text side: URL parsing, requests (no header injection), an incremental reply reader (lengths, chunked, till-close; size caps) |
| `src/net/https.c` | the HTTP(S) client: non-blocking (DNS over UDP -> connect -> TLS -> request -> reply) in the event loop, or `https_fetch()` blocking at start-up; certificates checked against the OS's roots and the host name; GET redirects (never https -> http) |
| `tests/test_http.c`, `fuzz/fuzz_http.c` | the reply reader whole / byte by byte / hostile; URL and request checks |
| `tests/test_https.c`, `tests/https_server.py`, `tests/tls/` | real TLS against local Python servers with test certificates (EC, RSA, TLS 1.2 only, expired, wrong name, self-signed), fake DNS, redirects, limits, POST, two requests in one loop, the system roots. `build/test_https URL...` fetches real sites by hand |
| `src/services/dcnow.c` | Dreamcast Now: while a call is up, a POST every 15 s (after the last one ends) with the hashed name of the game's last lookup, from the call's event loop; ID = sha256 of the MAC, same as dreamdial_engine.py, or `--dcnow-id` |
| `tests/test_dcnow.c` | IDs (incl. same default as Python), update bodies, shared names, the interval, a dead server, offline, against `tests/https_server.py` |
| `src/net/dcnat.c` | parser for DreamPi's server redirect list (downloaded, so untrusted): strict IPv4, private targets skipped |
| `tests/test_dcnat.c`, `fuzz/fuzz_dcnat.c` | redirect list formats, broken lines, the shipped list; parser against anything |
| `src/util/buf.h` | bounds-checked byte reader/writer used by every parser of ours |
| `src/net/hdlc.c` | async HDLC framing (test harnesses; packet tools) |
| `src/net/nat.c` | user-space NAT: TCP relay via lwIP, UDP flows, ping, DNS, redirects, packet fixes, inbound game ports (UDP and TCP) |
| `src/net/upnp.c` | asks the home router (UPnP IGD) to forward the game ports to this PC; removes them on exit |
| `tests/test_upnp.c`, `fuzz/fuzz_upnp.c` | UPnP against a fake router on loopback; router answers into the parsers |
| `src/platform/plat.h`, `src/platform/plat_posix.c` | clock, non-blocking sockets, serial port, poll, stop requests (Linux) |
| `src/platform/plat_win32.c` | the same for Windows: Winsock + select(), COM port, ping via IcmpSendEcho worker threads, console Ctrl handler |
| `tests/test_plat.c` | platform layer checks, one file for both (Windows ones run under Wine) |
| `src/modem/modem.c` | AT modem control: reset, voice check, dial tone, DTMF digits, answer, blind answer, call report |
| `src/net/link.c` | one call: lwIP PPP server over the serial port + the NAT, ends on hang-up / carrier loss / silence |
| `src/net/shaper.c` | download shaper (`--shape`, default 0.85 x the CONNECT speed): paces packets to the serial port just under the line rate so the modem's buffer stays empty, with per-flow fair queueing so a game packet goes ahead of a download (fq_codel's scheduler, no CoDel). Sits on lwIP's PPP netif output; lwIP skips retransmitting segments still queued here |
| `tests/test_shaper.c`, `fuzz/fuzz_shaper.c` | pacing / game-packet / full-queue checks on a simulated line; random push/pump sequences (every packet back exactly once) |
| `src/app/daemon.c` | the call loop: listen, wait 8 s, answer, wait 5 s, PPP, hang up, repeat |
| `src/app/main.c`, `src/net/glue.c` | the `dreamdial-core` program: options, `@@status` lines, lwIP glue |
| `src/net/dnsq.c` | one DNS lookup (public IP for the Planet Ring voice fix) |
| `src/app/log.c` | the shared logger |
| `src/gui/gui_main.c`, `src/gui/gui_http.c`, `src/gui/gui_ctl.c` | `dreamdial-gui`: the app's backend in C (serves `dreamdial/web/index.html` on 127.0.0.1 behind a token, runs `dreamdial-core`, settings, window); plan in `docs/gui-c-backend-plan.md` |
| `src/util/json.c` | JSON reader/writer for the GUI backend (through buf.h; depth/size caps) |
| `tests/test_json.c`, `fuzz/fuzz_json.c` | JSON edge cases; anything in, what's accepted must write back out stably |
| `tests/test_gui.py`, `tests/fake_engine.c` | `dreamdial-gui` end to end against a scripted engine: token/Host checks, settings file, start/stop, crashes, quitting (also under Wine) |
| `src/services/vmu.c` | the VMU saves page for the Dreamcast's browser (http://vmu.local), a port of dreamdial_vmu.py's Dreamcast side; same save folder |
| `tests/test_vmu.c`, `tests/vmu_crosscheck.py` | page checks, and a byte-for-byte comparison with dreamdial_vmu.py (icons, page, downloads, VMI files) |
| `fuzz/fuzz_vmu.c` | libFuzzer: requests into the page, VMS bytes into the icon maker (`make fuzz-vmu-run`) |
| `tests/test_daemon.c` | the whole program against a fake modem on a pseudo-terminal (voice + data-only modems, stop while listening / in a call) |
| `tests/test_lwip_ppp.c` | lwIP's PPP server against a scripted Dreamcast |
| `tests/test_nat.c` | NAT end to end: scripted Dreamcast -> lwIP -> nat.c -> real local sockets |
| `fuzz/fuzz_lwip_ppp.c` | libFuzzer: Dreamcast-side bytes into lwIP PPP + TCP + nat.c |
| `fuzz/plat_fake.c` | fake sockets for the fuzzer (it must never touch the real network) |

### lwIP patches

1. `ip4.c`: `LWIP_HOOK_IP4_ACCEPT_ANY`: accept packets for any destination on the
   Dreamcast's link, so its TCP connections to internet hosts end in lwIP (the NAT).
2. `auth.c`: `PPP_AUTH_ACCEPT_ANY`: any PAP login works (DreamPi's `* * "" *`).
3. `lcp.c`, `ipcp.c`: `memcpy` on overlapping ranges -> `memmove` when moving
   rejected options (found by our fuzzer; the result depended on the C library).

UDP and ICMP from the Dreamcast never reach lwIP: `LWIP_HOOK_IP4_INPUT` hands them to
our NAT code. lwIP can't listen on every TCP port, so the same hook opens a listener
for the destination of each new SYN just before lwIP looks for one.

## Plan

1. **PPP** (done, lwIP): matches what dreamdial_engine.py asked pppd for:
   `local:remote`, `ms-dns`, `noccp`, optional `require-pap`, LCP echo 10 s x 3.
2. **User-space NAT** (first version done; see "NAT: not yet" below): lwIP ends the Dreamcast's TCP connections; our code
   relays each to an ordinary PC socket (tun2socks style). UDP and ICMP are relayed
   by our own code. Covers: TCP, UDP (keep the Dreamcast's source port when the
   PC can bind it), ICMP echo, the DNS proxy on the link address, the dcnat server
   redirects, the packet fixes (dcgamespy, dc2k2, dcvoip), inbound game ports.
3. **Platform layer** (POSIX done): serial port, sockets, clock, poll, stop requests.
4. **Program** `dreamdial-core` (first version done): AT modem control (dial tone,
   DTMF, answer, same 8 s / 5 s timings), PPP + NAT per call, the GUI's `@@status`
   lines and stdin "stop". Needs no root, only access to the serial port (Linux:
   the `uucp` or `dialout` group). Not tried on a real modem or Dreamcast yet.
   Takes dreamdial_engine.py's options; the ones it can't do yet are ignored with a
   note (`--listen`, `--listen-always` ...).
5. **Windows** (first version done): `make win` cross-builds 64- and 32-bit
   `dreamdial-core.exe` with MinGW-w64. They link only to DLLs every Windows since
   XP has (msvcrt, kernel32, ws2_32, iphlpapi, winmm, advapi32, crypt32), and the headers
   are at the XP API level. `make wintest` runs the platform checks and a whole
   fake call against both .exe files under Wine. Not tried on real Windows yet.
6. **HTTPS client** (done, mbedTLS): for Dreamcast Now, the dcnat redirect list,
   later GUI data and updates. Roots come from the OS (Linux bundle file or
   `SSL_CERT_FILE`; Windows ROOT store via crypt32), no bundle shipped. Random
   numbers: getrandom / RtlGenRandom (no bcrypt.dll, so XP stays possible).
   Used by the program for Dreamcast Now and the redirect list download; if
   HTTPS can't start, both are off and calls work the same.
7. The ATA (SIP/RTP) path.

Building: `make` / `make test` (Linux), `make win` / `make wintest` (needs
`mingw-w64-gcc` and Wine). `make test` also runs the real program through a whole
fake call (`test_daemon --external`), driven only by its `@@` lines like the GUI.

Windows, not yet: the COM port is checked every 1 ms while waiting (simple, a
little CPU; overlapped I/O + WaitForMultipleObjects would be better). The first
game-port bind will bring up a Windows Firewall prompt. The .exe isn't signed
(SmartScreen warning). XP: build is ready but untested.

Dial tone: made in code, by region (`--dial-tone north-america` (default), `uk`,
`europe` (425 Hz), `france` (440 Hz), `japan` (400 Hz)). No recordings.

Log file: a full debug log of each run goes to `~/.local/state/dreamdial/dreamdial-core.log`
(Windows: `%LOCALAPPDATA%\DreamDial\`, XP: `%APPDATA%`), the run before as `.1`;
`--log-file PATH` / `--no-log-file`.

VMU page: answered inside the program on the PC's end of the link (port 80), so
no port is opened on the PC and Windows shows no firewall prompt for it.
`vmu.local`, `vmu.dreampi` and `dreampi.vmu` are answered by the DNS proxy.
Saves go to the same folder as dreamdial_engine.py (`~/.local/share/dreamdial/vmu`;
Windows `%LOCALAPPDATA%\DreamDial\vmu`); `--vmu-dir`, `--no-vmu`.

Dreamcast Now: on unless `--no-dcnow`; `@@dcnow_id` at start (the GUI shows it),
`@@dcnow online/offline` per call. Redirect list: downloaded from
shumania.ddns.net at start (5 s limit), kept in `~/.local/share/dreamdial/dcnat.txt`
(Windows `%LOCALAPPDATA%\DreamDial\dcnat.txt`) only after a good download (200, at least
one usable line), that copy used when the server is down; `--redirects FILE`, `--no-redirects`.

GUI: `dreamdial_gui.py` runs this program for hardware modems (as you, no password); only the
softmodem (Apple USB Modem) still goes through the Python engine. If the modem port can't be
opened it says so (`@@error No permission to use the modem ...`) and logs the group to join.

Port forwarding (`--port-forwarding`, same port list as DreamPi): during a call the
PC listens on the game ports. UDP is relayed as usual; each TCP connection a
caller makes is opened toward the Dreamcast by lwIP from the caller's own address
and port (a caller on this PC shows as the PC's end of the link). At start-up the
router is asked by UPnP to send those ports to this PC (`--no-upnp` to skip), and
the mappings are removed on exit. Mappings are permanent leases like DreamPi's: after a
crash they stay on the router; the next run takes them over (same ports, same PC)
and removes them when it exits.

NAT, not yet: ping on Windows (IcmpSendEcho2), shaper,
holding the Dreamcast's SYN until the PC's connect succeeds (today: accept first,
reset if the connect fails), a live test with ping (needs network).

Later: VJ header compression (lwIP has it; off until tested, lwIP warns some
optimisation levels break it), shaper,
signed updates + data pack.
