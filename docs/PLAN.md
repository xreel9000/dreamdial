# Plan

## Scope

- Target: V.90 server (digital-end) modem in software on a Raspberry Pi.
- V.92 is a later, optional extension.
- Upstream is V.34 (max 33.6k); downstream V.90 PCM (max 56k, realistically 40-53k).
- Primary client: Dreamcast NA/PAL (56k) modem. Secondary: other era PCs with V.90 modems.
- Out of scope: connecting to the real PSTN; Japanese 33.6k Dreamcast gains nothing.

## Key facts / constraints

- V.90 requires the server end to emit exact 8 kHz PCM levels. A clean linear DAC producing
  the computed mu-law levels is sufficient; no period codec is needed.
- DAC and ADC must share one clock (single full-duplex device). The client locks to our
  symbol clock, so absolute accuracy vs 8000 Hz is not critical.
- No open-source V.90 server modem exists. Implement from ITU-T V.8, V.34, V.90 (and V.42/V.42bis
  or MNP as negotiated by the client; Dreamcast PPP may use plain async).
- Existing DreamPi logic (dial detection, PPP, DNS/port tricks) is reused where possible.

## Milestones

### M0 — Research (no code)
- Obtain ITU-T V.8, V.34, V.90 (verify availability; note any that are paywalled).
- Confirm Dreamcast model/modem variant supports V.90; record its handshake audio
  (via sound card or ATA) for reference.
- Test whether the Dreamcast requires loop current / line voltage / dial tone.
- Survey existing code: spandsp, DreamPi, Linux softmodem sources, for reusable pieces.

### M1 — Simulation testbed
- Channel simulator: mu-law quantization, 300-3400 Hz band limit, noise, hybrid echo.
- Test harness: WAV in/out, deterministic seeds, BER/throughput metrics.
- Python tools for spectrograms and constellation plots.

### M2 — V.8 + V.34 (33.6k) software modem, server and client
- V.8 answer (ANSam), V.34 phases 2-4, adaptive equalizer, echo canceller, shell mapping,
  trellis coding, precoding, rate renegotiation.
- Both server and client sides, so we can loop them in simulation.
- Exit: simulated link at 33.6k, then PPP over it.

### M3 — Audio hardware bring-up
- Full-duplex codec on the Pi (I2S HAT or USB audio) + line interface (see HARDWARE.md).
- Tone generation, dial tone, DTMF/pulse detection, hook handling.
- Exit: Dreamcast dials, Pi answers, V.34 connects (replicates today's DreamPi, no USB modem).

### M4 — V.90 downstream
- PCM constellation design, Ucode/spectral shaping, sign patterns, modulus encoder.
- Phase 2 probing and digital impairment learning, phase 3/4 training.
- Exit: simulated V.90 link, then real Dreamcast sync at >33.6k.

### M5 — Integration
- pty/PPP bridge and DreamPi service integration.
- Compatibility testing across client modems, retrain/rate handling, stability.

### M6 — Optional
- V.92 (quick connect, modem on hold, 48k upstream).
- Cheap PCB/HAT design.

## Risks

1. V.90 handshake complexity (probing, DIL, constellation design) — largest risk.
2. Client-modem quirks differ from the spec; Dreamcast behaviour must be observed empirically.
3. Analog front end noise/frequency response limiting achievable rate.
4. Spec availability and effort; mitigated by the simulation testbed.
5. Real-time scheduling on Pi (mitigated by low sample rate and DMA-based I2S).

## Tech choices

- Core modem and DSP: C (real-time, portable, easy to benchmark on a Pi).
- Tools and tests: Python (numpy/scipy/matplotlib).
- Build: CMake or plain Makefile. Target Linux aarch64/armv7.

## Scope note (2026-10-02)

The target is a standards-compliant V.90 server, not Dreamcast-specific behaviour. Dreamcast
quirks (dial detection, dial tone, PPP setup) are already solved by DreamPi, whose source is
cloned in `reference/dreampi/` (Kazade/dreampi) for reuse of call-control logic. The new work is
the V.90 modem itself, so any V.90 client (PCs of the era included) should work.
