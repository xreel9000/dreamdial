# Session handoff (last updated 2026-11-23)

## Where we are
Planning only. No code written. Project skeleton, README and docs (PLAN, ARCHITECTURE, HARDWARE)
exist. DreamPi source cloned to `reference/dreampi/` (not yet read).

## Decisions made
- Goal: software V.90 *server* modem on a Pi replacing DreamPi's USB modem. Generic V.90, not
  Dreamcast-specific (DreamPi already solved Dreamcast quirks). V.92 optional, later.
- Upstream stays V.34 (<=33.6k); only downstream reaches 56k. So full-duplex V.34 is required first.
- Pico is NOT suitable for the modem DSP; Pi runs it. Software cannot replace the physical
  analog line interface: need full-duplex codec (I2S/USB audio) + hybrid + transformer, or a
  SLIC chip. No ringing needed (Dreamcast originates calls); never connect to the real PSTN.
- Any clean modern 16-bit codec works; no period codec needed. DAC/ADC must share one clock.
- Language: C for core/DSP, Python for tools/tests.
- Approach: software-only simulation testbed first (server + client modem + channel sim),
  hardware later.
- Benefit for Dreamcast is modest (PSO downloads, maybe Quake 3); wider era-PC compatibility is
  a motivation.

## M0 progress
- dreampi.py read; findings in `docs/DREAMPI_NOTES.md`. Still to read: `netlink.py`, `pppd_plugin/`.
- Line voltage is solved: DreamPi users use a line voltage inducer putting ~9 V on the line.
  Dial tone is generated in software (dial-tone.wav). Design idea: expose a pty speaking AT
  commands so dreampi.py runs unmodified.

## Open questions
- Availability/cost of ITU-T V.8, V.34, V.90 specs.
- Dreamcast model variants: NA/PAL are V.90; Japanese is 33.6k only.

## M1 status (2026-10-02): channel simulator DONE (basic)
- `src/sim/`: `mulaw.py` (G.711), `channel.py` (duplex channel: elliptic 300-3400 bandpass, loss, AWGN,
  optional mu-law codec per direction, hybrid echo each end, DC offset, seeded, block-size
  invariant; presets ideal/pi_direct/pstn_good/pstn_poor), `harness.py` (run_duplex, endpoints
  are `process(rx_block)->tx_block`), `metrics.py`, `wavio.py`, `plots.py` (spectrogram/psd/constellation).
- `tests/`: 12 pytest tests pass (`python3 -m pytest -q`, config in pyproject.toml).
- Not modelled yet: clock offset/jitter, far-end echo, group-delay distortion/loop tilt, digital pads,
  robbed-bit signalling, impulse noise, phase jitter. Add when V.34/V.90 work needs them.
- The server-side codec for the Pi (direct DAC/ADC) is linear 16-bit (`codec=None`); real PSTN
  uses `codec="mulaw"`.

## M2 status (2026-10-02): started
- C build: `Makefile` -> `build/libsoftv90.so` (`make`, `make test`). Layout: `src/dsp/` primitives,
  `src/modem/` protocol layers, `src/api/api.c` flat C API for ctypes. Python side: `src/sim/native.py`
  (builds on demand, wraps C objects as harness endpoints).
- Done: `dsp.c` (NCO, biquad, Goertzel); `v8.c` ANSam tx (2100 Hz, 15 Hz AM depth 0.2, phase reversal
  every 450 ms) and ANS/ANSam detector. 17 tests pass, including detection through all channel presets.
  ANSam constants verified against V.8 (11/2000) 7.2.
- SPECS OBTAINED: `reference/specs/` has V.8, V.21, V.34 (02/98), V.90, V.92, G.711, V.250, V.253, V.42 as
  PDF + .txt (see its README). Spec question is closed. Work from the .txt files, not memory.
- Hardware owned: Raspberry Pi 4 (2 GB), plus a working DreamPi (Lenovo USB modem + line voltage inducer); see HARDWARE.md. No USB sound card/codec yet; Pi's 3.5 mm jack is
  output-only PWM, so unsuitable. All work stays in simulation until a full-duplex codec is bought (M3).

## V.21 + V.8 (done, 2026-10-02)
- `src/modem/v21.c`: V.21 FSK tx/rx (ch1 980/1180 low band = call side, ch2 1650/1850 high band = answer
  side; 300 baud). Rx = sliding single-bin DFT pair, spectral-purity carrier detect, DPLL bit clock.
- `src/modem/v8.c`: ANSam tx/detect; V.8 menu coding (call function, modulation modes incl. extension
  octets, PCM availability, PSTN access, LAPM protocol octet); sequence parser (sync pattern, framing,
  CJ detect, identical-sequence counting); `v8_answer` (server: 0.2 s silence, ANSam, wait 2 identical
  CM, JM until CJ, 75 ms gap) and `v8_call` (client: 1 s silence, wait ANSam, Te, CM until 2 identical
  JM, finish octet, CJ, 75 ms gap). `v8_build_jm` implements 7.4/8.2.3 selection; PCM is only offered
  when CM has the analogue-modem bit and V.34 is common (V.90 9.1.1).
- Python: `sim.native` has V21Tx/V21Rx/V8Answer/V8Call + menu_encode/decode helpers.
- Verified: 52 tests; V.8 exchange succeeds on all channel presets, 80/80 noise seeds on good/poor.
  V.8 runs ~3.3 s total in sim. Not implemented: CI sending, ANS (non-AM) fallback to V.32bis/T.30,
  V.8 bis, call-function mismatch beyond 'no common mode', NS field, T.66. Receiver is only tested
  with simulated echo, not yet with real hardware.
- After V.8 the next phase is V.34 phase 2 (INFO0 exchange); V.90 9.2 / V.34 sections describe it.

## V.34 start-up signals (done 2026-10-02)
- `src/dsp/dsp.c`: `dsp_rrc` (root raised cosine).
- `src/modem/info.c`: INFO0 / INFO1c / INFO1a pack+unpack (Tables 14-16, bit 0 first), CRC-16 (Fig. 14:
  reflected, init 0xFFFF, taps 0x8408, output LSB first, NO final complement), frame check; DPSK
  modulator (600 baud, RRC beta=2/3 = band edges 100/500 Hz, derived from the Fig. 13 template; 1800 Hz guard
  tone option) and demodulator (matched filter + 16 parallel symbol-timing candidates, accepts a frame when
  fill+sync+CRC all check; robust on all presets, 160/160 seeds incl. single-shot frames).
- `src/modem/tones.c`: tone A/B generator with phase reversals; reversal detector (fast vs delayed slow
  reference phasor), timing accurate to +-2 samples (0.25 ms) on ideal, <=3 samples spread on others.
- Python: `sim.native` InfoTx/InfoRx/ToneTx/ToneRx, info0/1c/1a pack/unpack helpers. 78 tests pass.
- RISKS / unverified: (1) CRC convention (complement? bit order?) is from my reading of Fig. 14 + text, no
  known-answer vector from a real modem. Verify against a captured INFO0 from real hardware or a reference
  implementation. (2) Pulse shape is inferred from the spectrum template, not specified exactly.
  (3) Signal levels ("nominal transmit power", V.2) not yet calibrated. (4) V.34 has IPR notices (patents may
  apply): fine for personal/learning use, relevant if you ever distribute.
- NOTE for test authors: `run_duplex` gives each endpoint the previous block's channel output, so signals
  arrive one block (80 samples) late. Account for it in timing assertions.

## Phase 2 ranging (done 2026-11-23)
- KEY SPEC FACT: in V.90 phase 2 the DIGITAL modem (our server) plays the V.34 *call* role (INFO0d on
  1200 Hz, Tone B), even though it answered the call; the analogue client plays the answer role
  (INFO0a on 2400 Hz + 1800 Hz guard, Tone A). V.90 9.2 / 8.2.3.1.
- `info.c`: INFO0d (V.90 Table 7, 62 bits; tx power fields, A-law bit, 3429 upstream). The DPSK receiver
  now accepts 49/62/70/109-bit frames.
- `src/modem/phase2.c`: INFO0 exchange + Tone A/B ranging for both roles, V.34 11.2.1.x.1-4/5 and the
  V.90 equivalents. Recovery: INFO0 repeat with ack bit 28 (Figures 17/18), 2000 ms reversal timeouts.
  Ends with status P2_RANGED where L1/L2 would start. 40 +- 1 ms turnarounds verified externally.
- Reversal discrimination (the tricky part): the peer's DPSK INFO uses the same carrier as its tone,
  so INFO phase flips look like tone reversals. A reversal is accepted only if (a) >= 40 ms of steady
  tone preceded it, and (b) during the next 35 ms no DPSK signature appears (2.5 ms energy persists
  while the 8 ms coherent average collapses). Steady-tone detection uses the same signature.
- `tones.c`: tone_rx now records `last_rev`.
- api.c `sv_sess_*` / Python `Session`: V.8 then phase 2 in one sample loop (75 ms gap exact). Role
  mapping: V.90 negotiated -> server = call role; V.34 -> V.8 roles carry over.
- Channel sim: `ChannelConfig.delay` = bulk one-way delay (samples). True RTD in tests = 2*(80+delay)
  (80 = run_duplex block latency per direction).
- Tests: `tests/test_phase2.py` (50). Stress: 80/80 clean runs (worst RTD error 3 samples), 108/108
  recovery runs, all ranged within 1.4 s.
- Open: Tone A guard level (V.34 text says nominal for Tone A, -7 dB for INFO; we use -7 dB for both).

## Line probing L1/L2 (done 2026-11-27, offline)
- `src/modem/probe.c/h`: L1/L2 generator (one 160-sample table = 3 periods of the 150 Hz comb; L2 power =
  amp^2/2, L1 +6 dB) and receiver. The receiver cuts the input into 160-sample frames (every tone lands on
  its own 50 Hz bin for any alignment), detects the comb (purity >= 0.7, >= 15 tones present), splits
  L1 / L2 by the 6 dB step (the straddling frame is dropped), stores up to 48 L2 frames.
- `probe_analyse`: drift model dF(f) = c0 + c1 f (carrier offset + clock ppm), per-frame joint
  least-squares fit of DC + 21 cos/sin pairs at the corrected frequencies (plain correlation leaks via
  the negative-frequency images once there is an offset), derotation, per-tone gain and SNR (50 Hz bin).
  Per symbol rate/carrier: MMSE-DFE SNR (geometric mean over the Nyquist band, density = tone SNR - 4.77 dB),
  rate = floor(S log2(1 + SNR/gap) / 2400) with gap 8 dB, pre-emphasis = flattest received spectrum using
  Figure 1/2 shapes (alpha*f/S for 0-5; 0 below 0.8 S then beta..gamma at 1.2 S for 6-10).
  `probe_fill_info1` fills INFO1c/INFO1d bits 25:88 from the result + peer INFO0a capabilities.
- Real Dreamcast L2 (recordings/6, from 17.8 s): L1 17.92 s, L2 18.10-18.74 s (32 frames), offset +0.005 Hz,
  clock drift 6.4 ppm, response flat +-1 dB 150-3150 Hz then -13 dB at 3750, SNR 45-56 dB mid-band
  (35 dB at 150 Hz: hum), equalised SNR ~45 dB -> every symbol rate projects to its V.34 maximum (33.6k at
  3429). Note this measures upstream with us silent; full duplex adds echo-canceller residual.
- Python: `native.ProbeTx`, `ProbeRx` (state/analyse/info1). Tests: `tests/test_probe.py` (18; 151 total).
- Heuristics to revisit with real phase 3 results: the 8 dB gap, pre-emphasis criterion, carrier tie-break.

## Next steps
1. Wire probing into phase2.c (digital modem, V.90 9.2.1.1.5-8): after RANGED keep a probe_rx running,
   once L1 + enough L2 (<= 500 ms) is in, send Tone B; detect Tone A + its reversal, reverse Tone B at
   40 ms, 10 ms tail, send our L1 (160 ms) + L2 (ProbeTx exists), wait for Tone A, send INFO1d built by
   probe_fill_info1, then receive INFO1a. Needs a V.90 INFO1a unpack (Table 10: MD length, UINFO,
   upstream symbol rate 3..5, code 6, freq offset) - the current info1a_unpack is the V.34 layout.
   Recording 6 shows the Dreamcast sending a 2400 Hz burst at 18.75 s and re-starting Tone A at 21.05 s
   because we never sent Tone B. Also check why phase 2 needed recoveries=1 in the last live run.
2. Phase 3/4 DSP: QAM modulator at fractional symbol rates, adaptive equalizer, echo canceller.
3. Data mode / PPP.
4. Hardware (optional, any time): USB sound card + 600:600 transformer as a passive tap to record a
   real Dreamcast/Lenovo handshake (verifies INFO CRC convention and levels). See HARDWARE.md.
