# What a real dial-up ISP did, and where we stand (2026-12-07)

Reference model: a late-90s ISP point of presence. Modem bank / access server (Cisco AS5300, Ascend MAX,
Livingston PortMaster, USR Total Control) + RADIUS for login and per-user limits + the ISP's routers and DNS.
Our equivalent: SoftV90 (the modem bank) + pppbridge (modem-to-PPP glue) + pppd (the access server's PPP
side) + dreampi-linux (NAT, DNS, game fixes).

Status: DONE = we do it · FIXED TODAY · MISSING · CHECK = probably fine, not verified · N/A = not needed

## 1. Line / modem (the access server's modem cards)

| What the ISP's modems did | Status |
|---|---|
| V.90 answer, V.34 fallback, V.42 LAPM, V.42bis | DONE |
| Hang up when the caller hangs up (carrier / loop current; on an ATA the SIP BYE) | DONE |
| Retrain on a bad line, keep the V.42 link | DONE (but V.90 retrain phase 2 fails, falls to V.34: call 222430) |
| Rate renegotiation (step down/up without a full retrain) | BUGGY: timed out in call 222430 and 165916-era calls |
| Give up after N failed retrains in a row and hang up (no endless retrain loops) | CHECK |
| V.42 link failure (N400 retries used up) ends the call or drops to plain async | CHECK: we only log "released" |
| Small modem buffer with RTS/CTS flow control to the server (~1-3 KB, < 0.5 s of data) | MISSING by design: our pty holds ~27-64 KB; the shaper stands in for it (see 3) |

## 2. PPP session (the access server's PPP side + RADIUS limits)

| What the ISP did | Status |
|---|---|
| LCP, IPCP, address + DNS handed out (ms-dns) | DONE |
| PAP/CHAP login (RADIUS) | DONE as accept-anything PAP (fine for one home user) |
| VJ TCP header compression (RFC 1144) | DONE (pppd offers it, the Dreamcast accepts) |
| Async control-character map | DONE (Dreamcast asks 0x000a0000, only XON/XOFF escaped) |
| **Keepalive: LCP echo, drop a dead session** (Cisco default: every 10 s, down after 5 misses) | **FIXED TODAY**: 10 s x 3, adaptive. Was explicitly off (`lcp-echo-interval 0`), so call 222430 sat "connected" after the Dreamcast gave up |
| Idle timeout (RADIUS Idle-Timeout, typically 15-30 min with no traffic) | MISSING: optional, a GUI setting at most; a game lobby can be quiet |
| Session time limit (RADIUS Session-Timeout) | N/A for a home setup (GUI already runs with a 24 h ceiling) |
| End a session cleanly: LCP Terminate-Request first, then hang up | MISSING: we send pppd SIGHUP (modem-hangup, no Terminate); should be SIGTERM + wait ~2 s while the line is still up, then cleardown |
| PPP compression (CCP: Stac, MPPC, Deflate) | N/A: Dreamcast does not offer it; V.42bis does the job |

## 3. Latency / queueing (the ISP's routers + the access server's queues)

| What the ISP had | Status |
|---|---|
| Short queues per port (small modem buffer + small output queue on each async line) | Replaced by the shaper (cake) |
| Fair queueing on slow links (Cisco turned weighted fair queueing on by default on slow serial links) | DONE as cake `--shape`, needs a default and the GUI toggle ("Reduce latency") |
| Queue doesn't keep filling while the line is retraining | **FIXED TODAY**: cake held at 1 kbit/s + pty emptied while the line is stopped |
| Smaller packets for interactive users: MTU 576 was the classic dial-up tuning (Win9x dial-up tweaks; later `ip tcp adjust-mss` on access servers) | MISSING: a 1500 B packet ties up a 40k line for ~300 ms, so a game packet behind it waits that long even with cake. TCP MSS clamp to ~536 cuts that to ~110 ms at ~2-3 % cost (VJ keeps TCP headers to ~3-5 B). Worth a measured test |

## 4. Network side

| What the ISP had | Status |
|---|---|
| DNS servers | DONE (DreamPi's DNS, redirects for dead Sega servers) |
| Internet access | DONE by NAT (an ISP gave a public address) |
| Incoming connections (hosting a game, peer-to-peer) worked because of the public address | PARTIAL: game port forwards + UPnP in dreampi-linux; never works behind carrier NAT |
| Per-call accounting log (RADIUS start/stop: time, speed, bytes, why it ended) | DONE in spirit (call.log, play log); no single summary line per call yet |

## Short list, in order
1. Clean session end: LCP Terminate before hang-up (small).
2. Retrain loop limit + V.42 failure handling: read the code, add a limit if missing (small).
3. Renegotiation timeout bug + V.90 retrain phase 2 failure (modem work, the real cause of 222430's collapse).
4. MSS clamp test (one iptables rule + a ping-under-load call).
5. Shaper default + GUI toggle; later our own shaper in pppbridge for Windows/Android.
6. Optional idle timeout setting.
