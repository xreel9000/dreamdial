# Brief: why is the Dreamcast slower and less stable through a SIP ATA than through our direct line?

Paste this into another assistant as-is. All numbers are measured on real hardware unless marked otherwise.
Related briefs (more detail): docs/rate-limits-brief.md (direct-line 48k cap), docs/upstream-collapse-brief.md.

## The setup

- **Client:** Sega Dreamcast, stock 56k modem (Conexant/Rockwell RP56LD-family V.90 chip). Games: PSO,
  Quake III, Planetweb browser, all over PPP.
- **Server:** our own V.90 *digital* modem ("SoftV90"), written in C from the ITU specs (V.8, V.34, V.90,
  V.42/V.42bis). Downstream = V.90 PCM, upstream = V.34 QAM.
- **Path A (old, "direct"):** Apple USB modem (Si3054 DAA) used as a plain 8 kHz line interface + a
  home-made line-voltage inducer. The Apple DAC acts as the exchange codec.
- **Path B (current, "ATA"):** Cisco SPA112 (fw 1.3.2; DSP Group DVF8185 SoC + SiLabs Si3217x ProSLIC).
  Dreamcast in the phone port, our modem talks SIP/RTP G.711 mu-law to it over wired LAN. Settings:
  G.711u only, echo cancel off, fax/T.38 off, "Modem Line" = yes (turns off the DSP's noise suppressor and
  tone detector), jitter buffer fixed (no adapt), RTP 20 ms, FXS output gain -6 dB, 600 ohm.
- **Comparison client:** Lenovo USB modem (Conexant, V.92) on both paths.

## The issues

1. **Lower and less repeatable downstream on the ATA.**
   Dreamcast first connect: Path A 46 667-48 000 every call. Path B 40 000-45 333, varies call to call
   (e.g. 40 000 / 42 667 / 45 333). The Lenovo through the same ATA gets 44 000-49 333.
   Call-to-call the constellation's *quiet end is identical* (U24, 44, 54, 62, ...). The difference is
   how many *loud* levels the Dreamcast keeps (top Ucode 103 at 42.7k, 109 at 45.3k, 112 on Path A).
2. **Downstream "staircase" in long calls.** The Dreamcast steps down one rate notch per
   renegotiation (e.g. 42 667 -> 29 333 over 3 hours, 10 renegs) and never steps back up. The Dreamcast's
   upstream SNR (as we receive it) slides 35.9 -> 30.6 dB as an exact exponential, tau ~32 min. This
   started right after the Dreamcast was powered on, so we think it is the Dreamcast's analogue part
   warming up. Path A tolerates this drift; Path B has less margin, so it shows up as rate loss.
3. **Upstream collapses (mitigated).** Sudden ~9 dB drop of upstream SNR in data mode, then V.42 errors
   and a renegotiation. Our "burst guard" fixed it (3.6 h PSO test: 0 collapses, was 4 in 2.6 h).
4. **Retrains in phase 4.** Some calls retrain early in data mode (one stalled 31 s). Both engines (Python
   and C) give bit-identical output for identical input. The phase-4 retrains happened on different calls
   (on both engines) and can't be reproduced from a single recording. All three that
   night had a 44 000 downstream cap set. Not understood yet.

## What is ruled out (measured)

- **Network:** 0 RTP packets lost over hours, jitter < 1 ms, ATA decode latency a flat 60 ms, the ATA
  never skipped/repeated/concealed audio (3 h playout analysis).
- **ATA drifting over time:** Lenovo on a cold ATA (idle 12 h) and on a hot ATA: SNR flat 34-35 dB for
  45+ minutes. No adaptive parts left on (no jitter adapt, no EC, no AGC, no noise suppressor).
- **ATA DSP clipping our constellations:** the SPA112 has a DSP-internal overload (band-limit filter,
  then 16-bit saturation at ~0.94 full scale; proven with a SIP digital media loopback). But real 46-52k
  constellations pass that loopback with gain 1.000 on every code. Filtered peaks stay at 0.81-0.86 FS.
- **Analogue downstream quality:** Apple modem as a listener on the ATA phone port: signal/error 59-64 dB,
  flat +-0.4 dB 150-3300 Hz. With both sides talking (full duplex) it stays >= 47 dB.
- **Wire at the Dreamcast's port:** tapped during real calls: wire SNR > ~40 dB everywhere, yet the
  Dreamcast behaves as if it sees ~35-37 dB.
- **Impedance presets:** 600, 600+2.16 uF, 900 ohm tried (3 calls each): none higher or more repeatable.
- **Output level:** 0 dB vs -6 dB output gain: -6 dB gives the Dreamcast a better receive level (-14 dBm,
  its sweet spot ~-13) and cleaner starts, but the staircase still happens.
- **Our transmit/engine code:** the C and Python builds give bit-identical output on the same input.
- **Clock:** Dreamcast vs ATA ~+8.7 ppm, no sample slips.

## Our current theory

The impairment happens *inside the Dreamcast's modem* on this line, not on the wire or in the ATA DSP.
Most likely suspects are its own echo/hybrid balance against the ATA's line feed (ProSLIC termination,
loop current, DC feed), plus the warm-up drift. Path A (inducer + Apple DAA) happens to suit the Dreamcast's
hybrid better, which gives it more margin. The chip's own rate selection is also known to be conservative:
on Path A, forcing a lower EQM scale register (A29h 0100 -> 00C0) in training raised 48 000 to 49 333.

## Questions for you

1. What in a 1999-era Rockwell/Conexant V.90 client could make its downstream depend on the line *feed*
   (loop current, DC feed resistance, ProSLIC termination) while the wire itself measures clean? Think of
   near-end echo, hybrid mismatch, or DAA headroom with its own transmit present.
2. Why would the client only *step down* in renegotiations and never back up, even when the SNR it reports
   is steady? Is that known Rockwell ARA behaviour?
3. Which server-side knobs could buy margin on Path B? We control everything in DIL, INFO0d/INFO1d,
   CP/MP, the constellation, power levels, and when we request renegotiations.
4. Cheap experiments to tell "hybrid/echo inside the Dreamcast" apart from "warm-up drift" apart from
   "chip rate-selection caution"? We
   record both directions of every call, and we can change ATA settings (no loop-current setting on
   this firmware).

Constraint for answers: we can't take source code from GPL V.90 implementations. Spec references,
general explanations and published behaviour are welcome.
