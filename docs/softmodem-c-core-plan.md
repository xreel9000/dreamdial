# Softmodem calls in dreamdial-core (C) — plan

Started 2026-12-13. Goal: adapter (SIP/RTP) and Apple-modem softmodem calls run inside
`dreamdial-core`, as the user, with no password prompt and no Python in the call. This is the
main step toward the Windows build.

The Python path (`dreamdial_engine.py` → `pppbridge.py` → `line.py` / `sipline.py` → pppd)
stays working the whole time. It is the reference: every C call is compared against it.

## What is already C

- The modem itself: `src/modem/*.c`, `src/dsp/*.c`, and the `sv_sess_*` session API in `src/api/api.c`.
- The Apple modem USB driver: `dreamdial-core/src/applemodem.c`. `dreamdial-core/src/rtline.c` already runs Apple USB and
  the session on a DSP thread, and only hands bytes to pppd.
- PPP, NAT, shaper, DC Now and VMU: `dreamdial-core` (lwIP), used today for hardware modems.

## What moves

| Python today | C target |
|---|---|
| `sipline.py`: SIP answer (INVITE / ACK / BYE), RTP in/out, backlog drop | `dreamdial-core/src/sip.c` (+ `rtp.c`) on plat sockets |
| `line.py` `DreamcastAnswer` + `Dtmf`: dial tone, digits, answer timing | `src/softcall.c` (the dial tone already exists in modem.c) |
| `line.py` `SoftV90Link`: drive the session, renegotiation / end checks, log lines | `src/softcall.c` DSP loop |
| `pppbridge.py`: pty ↔ pppd, shaper, burst-guard / upstream log | gone: bytes go straight into lwIP via `link.c` |
| `rtline.c` Apple USB thread | reused as the Apple line backend |

## Design

- **Line backend** (`softline_t`): `read 8 kHz µ-law/linear samples`, `write samples`, `hung up?`.
  Two backends: ATA (RTP, paced by the adapter's 20 ms packets) and Apple (USB iso, rtline-style).
- **DSP thread**: owns the session, so audio timing never waits on PPP/NAT/HTTPS work.
  It must never stall more than ~60 ms (the adapter's jitter buffer, measured 2026-12-13).
- **Byte path to PPP**: the DSP thread and `link.c`'s event loop talk through a loopback socket
  pair (`plat_sockpair`: socketpair on POSIX, loopback TCP on Windows), so `link.c` polls it like the
  serial port: `plat_serial_from_sock` wraps one end, with a carrier callback; `link_run` is unchanged.
- **Status**: same `@@status` lines as today (state, speed, renegotiations, drop reason), so the GUI
  needs no change apart from choosing the C engine for softmodem lines.

## Steps

1. ✅ Byte transport: `plat_sockpair` + `plat_serial_from_sock` (link_run unchanged). Tests on Linux and Wine (win32/win64).
2. ✅ `build/libsoftv90.a` from ../src in the core build, `src/softv90.h` (+ menus in `src/softv90.c`).
   `tests/test_softv90_loop.c`: our answerer ↔ a V.90 caller in one process → V.34 data in 6.9 s,
   bytes both ways. Still to do inside step 4: the same with PPP up through link_run.
3. SIP/RTP answerer in C: `src/sip.[ch]` done, `tests/test_sip.c` (fake ATA on loopback: REGISTER,
   OPTIONS, 488 without PCMU, 200 OK + retransmit until ACK, 486 when busy, RTP both ways with loss /
   late / comfort noise / seq wrap, BYE both ways, CANCEL, no-ACK timeout, re-INVITE, garbage; plain +
   ASan/UBSan). TODO: a small live tool for the real SPA112 (Apple modem listening), Wine run, fuzz target.
4. `softcall.c` (ATA part done 2026-12-14): DSP thread (`plat_thread_*`, real-time priority when allowed)
   owns line + session; answer delay + backlog drop, V.90/V.34 stage checks, retrain / renegotiation /
   cleardown logic, upstream-collapse auto renegotiation, 5 s upstream report + burst-guard lines (same
   wording as Python), bytes to link.c through the sockpair, log + `@@status` through one lock-free queue
   the owner drains (a slow GUI pipe can't stall the audio). `softline_ata` = the adapter backend; G.711
   quantiser identical to src/sim/mulaw.py. `tests/test_softcall.c`: loop line with an in-process caller:
   data both ways, our stop + V.34 cleardown, caller hang-up, PPP side closing, stop before the answer;
   plain, ASan/UBSan, TSan; MinGW 32/64 compile. Still to do: dial tone + DTMF (only needed for the Apple
   backend, step 6: the adapter does both itself).
5. ATA calls with the C engine. Done 2026-12-14: `src/softdaemon.c` (the call loop: SIP wait ->
   softcall -> link_run on the sockpair, log drained through link's task hooks, same @@status keys as
   daemon.c); `dreamdial-core --modem ata --ata-host IP [--down-max BPS]` (the GUI's options; <= 33600 =
   V.34 only); SoftV90 linked into the core and the Windows builds. Live smoke test on the SPA112 with
   the Lenovo (tools/scratch/core_ata_smoke.py, captures/2026-12-14/171409-core-ata-smoke): V.90
   46667/28800, LAPM + V.42bis, SNR 34.5-35.2, slowest block 3 ms. Still to do: live Dreamcast call
   (PPP + NAT, no root needed), GUI switch to the C engine for ATA (option to fall back to Python),
   then the PSO comparison.
6. Apple modem backend. Code done 2026-12-19, **not yet tried on a real call**: `src/apple.c`
   (line.py's DreamcastAnswer + Dtmf: off-hook, stale-call wait, dial tone, digits, *70 / *69, blind
   answer after 15 s; `softline_apple` with hang-up after 3 s without loop current) on `src/rtline.c` /
   `src/applemodem.c` (moved here from src/hw; pass mode + `rt_answer`, which arms the 9-zero glitch
   clamp). softcall now runs SoftV90 in the line's chunk size: 1 ms for the Apple modem (as librtline),
   10 ms for the adapter; the 10 ms work (checks, data, speaker, ring) stays on the 10 ms grid.
   `dreamdial-core --modem apple`, chosen by the GUI for the softv90 / auto-with-Apple setting. Runs as
   the user (udev rule), no root. libusb-1.0 via pkg-config (none: apple.c says so). Tests: test_softcall
   in 1 ms chunks (plain, ASan/UBSan, TSan), test_apple (DTMF), test_gui; 10 s live open/off-hook/on-hook
   smoke on the real modem. The dial tone and digits play in the PC speaker
   as in the Python path. To do: Dreamcast calls vs the Python path (speed, retrains, drops), Windows (libusbK / WinUSB, iso transfers).
7. Windows: plat_win32 pieces (sockpair, threads), then the adapter path first.

## Not moving (diagnostics stay Python)

Captures / recordings, liveview, HandshakeSpeaker, RetrainTester, the Lenovo client, replays.
The C engine writes the same capture files (rx/tx wav, call log) so the analysis tools still work.
