# Server audit: what our V.90 server sends vs what a real ISP server did

Started 2026-12-15. Goal: find the handshake fields and levels where we send a "safe default" but a real
1999 ISP server (Rockwell/Conexant RP56D, Cisco MICA, USR/3Com, Lucent) made a better choice.

Sources:
- Rockwell designer's guide 1155 (ext/datasheets/rp56ld-guide/g.txt). It covers the RP56**D** server
  (digital modem) from the same family as the Dreamcast's RP56LD client.
- Cisco tech note 15380, "Understand the Transmit and Receive Levels on Modems".
  The MICA AT/register summary could not be fetched.
- ITU-T V.90 (ref/itu-v90/v90.txt).
- Our code: src/modem/{info,phase2,phase3,phase4,probe}.c, src/hw/line.py.
- Decoded from recordings: tools/scratch/dc_info0a.py, tools/scratch/dc_cp.py.

## A. Fields we leave at a default (ranked by likely effect on the Dreamcast's downstream)

| # | What | We send | Real servers / spec | Test |
|---|------|---------|---------------------|------|
| 1 | INFO1d bits 15:17, extra power reduction the server tolerates from the client | **always 0** (probe.c never sets add_pwr_red) | V.90 Table 10 Note 2: the analogue modem "may be able to achieve a higher downstream rate" if bits 15:17 allow lower power. The Dreamcast says it can reduce (INFO0a bit 20 = 1), and Sega's driver leaves TLDDIS cleared (S52 bit 1 = 1 after AT&F). | add_pwr_red = 7. Watch the DC's upstream level, the downstream rate and staircase bursts. |
| 2 | Downstream power: INFO0d max power | **-4.5 dBm0** (GUI / pppbridge; LineConfig default -6.5) | Rockwell server default 6B3h = 37h = **-12 dBm0** at the codec. Cisco: servers transmit **-13 dBm** by default; the client should ideally receive **-18 to -25 dBm**; too hot "causes distortion, receiver DSP overdrive and erratic connections". The DC gets about -14 dBm from us (ATA -6 dB), about -7 at 0 dB, and 0 dB was worse than -6 dB. | Lower the level: ATA gain -9 / -12 dB, or max power -9 / -12 dBm0. |
| 3 | Jd bits 49:50, maximum spectral-shaping lookahead | **1** (phase3.c p3d_init) | Allowed 1..3. Both clients pick ld = 1, our cap. Our encoder already supports ld up to 3 (phase4.c). | lookahead = 3. Check that the CP ld changes, and the downstream rate. |
| 4 | Rate changes after a DC step-down | Accept every normal reneg. Never a full retrain. | Rockwell 15.1.7: a normal reneg keeps the client's echo canceller stale, which leads to fallback cascades. All 64 DC renegs were "silence no". | After a step-down (or 2 within a few minutes), start a full retrain. Off when "Low lag for games" is on. |
| 5 | MP type (upstream precoder coefficients) | **type 0**, no precoding for the client's upstream | V.34/V.90 servers send MP type 1 with precoder coefficients h[]. | Upstream only (SNR 34 dB, 28.8k): low priority for the downstream issue. |
| 6 | Jd bits 47/48 (16-point CP/E during training / reneg) | 0 (4-point) | Robust choice. | Leave. |
| 7 | TRN1d / TRN2d length | spec minimum | Lenovo sweep 2026-11-29: no gain. | Leave. |
| 8 | DIL | the client's descriptor, followed as sent | The client decides. | Leave. |

## B. Not code: the line

- A real exchange line card: standard 600 ohm or complex termination, real battery, 20-50 mA loop current.
  The Dreamcast's hybrid was designed for that.
- Ours: the SPA112's ProSLIC synthesised feed, or the old inducer (battery through ~330 ohm).
  Test: a ~330 ohm series resistor at the DC jack. Alternatives: another ATA (HT801/HT802).

## C. Suggested test order (one change per call, short DC calls first, then one long call for the winner)

1. #1 INFO1d add_pwr_red = 7: BUILT 2026-12-15 (pppbridge / dreamdial-core --info1-add-pwr-red 7; GUI: DREAMDIAL_CORE_EXTRA="--info1-add-pwr-red 7").
2. #2 lower level (no code: ATA gain -9 then -12 dB in the GUI).
3. #3 Jd lookahead 3 (one-line option).
4. #4 retrain-after-step-down policy (only if bursts remain).
5. Series resistor at the jack.
