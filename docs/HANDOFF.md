# Session handoff (last updated 2026-11-27)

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

## Phase 2 completed: probing + INFO1 in phase2.c (2026-11-27, simulation + replay)
- phase2.c continues after ranging in both roles. Status: RUNNING -> RANGED (probing) -> DONE / FAILED.
  Digital/call: receive L1/L2 (16 L2 frames = 320 ms) -> Tone B -> Tone A + reversal -> Tone B reversal
  at 40 ms + 10 ms -> our L1 (160 ms) + L2 -> on Tone A send INFO1d (probe_fill_info1) -> receive INFO1a.
  Analogue/answer (simulation peer): L1/L2 after ranging -> on Tone B: Tone A 50 ms, reversal, 10 ms ->
  wait Tone B reversal -> receive L1/L2 -> Tone A -> on INFO1d send INFO1a (V.90 Table 10: best of
  3000/3200/3429 from INFO1d, UINFO 100; V.34 layout when not V.90).
- Tone presence during probing uses a 160-sample sliding DFT at 1200/2400 Hz (comb slots left empty by
  L1/L2, so it is blind to them). A reversal inside that window dips the bin: detection keeps the last
  presence run (on_from/on_to) instead of requiring the tone "now".
- Timeouts: 900 ms + RTD for the Tone A reversal (then reverse anyway), 650 ms + RTD for Tone A during
  our L2 (then FAILED, no retrain yet), INFO1d resent up to 3x, analogue L2 <= 550 ms + RTD.
- info.c: info1av_pack/unpack (V.90 INFO1a, Table 10) and info1a_mode (bits 37:39).
- API: sv_p2_info has 11 fields, sv_p2_bits (peer INFO0 / our INFO1 / peer INFO1), sv_p2_probe_rx,
  sv_sess_p2; Python Phase2/Session .bits/.p2_bits/.probe, info()["ranged"].
- Results: 80/80 runs DONE with no recoveries (4 presets x 10 seeds x 2 delays). Replay of
  recordings/6: ranging RTD 588, 16 L2 frames measured, Tone B starts at 18.41 s, before the
  Dreamcast's L2 ended (18.74 s), which is where it gave up in the real call.
- v90call.py: stops 3 s after DONE/FAILED (was: after RANGED), logs each phase 2 state, the probe
  measurement, INFO1d sent and INFO1a received.

## LIVE 2026-11-27: phase 2 complete with the real Dreamcast (recordings/7)
- DONE with no recoveries, RTD 607. Dreamcast INFO1a: mode 6 (V.90), upstream 3200 baud, UINFO 93,
  MD length 0, freq offset -1. INFO CRC convention now verified both ways (it accepted our INFO1d).
- The Dreamcast then starts phase 3: 70 ms silence, S 128T, S-bar 16T, PP, TRN, then Ja, all at 3200 baud
  QAM on the low carrier (1829 Hz, as our INFO1d said). It waits for our Sd (V.90 9.3.2.4).

## Phase 3 receive side (done 2026-11-27, offline on recordings/7 + simulation)
- `src/modem/qam.c/h`: QAM modulator (RRC evaluated at exact symbol instants, any V.34 rate), receive
  front end (mixer, 49-tap low-pass at 0.65 S, windowed-sinc interpolator to T/2), T/2 complex
  equaliser (least-squares Cholesky training + NLMS mu 0.25), V.34 scrambler (GPA/GPC), 4-point
  mapping (point 0 = (1,1), Z = clockwise quarter turns).
- `src/modem/phase3.c/h`: `p3rx` (digital side, V.90 9.3.1.1-3): S detection (DC term with a steady phase
  for 10 ms, so the INFO1a 1800 Hz guard, ~29 Hz from DC at 1829 Hz, cannot trigger it), S-bar by sign flip,
  PP alignment by least squares over +-6 symbols, TRN start searched 0..4 symbols after PP (the Dreamcast
  leaves one), 512 known TRN symbols, then decision-directed; Ja = differential decode + GPA descrambling,
  sync (17 ones + 0) and `dil_parse` with CRC. `p3a_tx`: analogue-side transmitter for simulation.
- DIL descriptor CRC (found by search on the real Ja): INFO CRC over the descriptor bits after the
  17-bit sync with the start bits removed, LSB first. dil_pack/dil_parse in phase3.c.
- Real Dreamcast Ja (recordings/7): PP LS 42.5 dB, running SNR 39.5 dB, TRN ~2.06 s long, descriptor 1498
  bits: N = 119 segments, LSP 127, LTP 126, H = 30 30 23 23 23 23 12 9, REF = 93 x8 (= UINFO),
  Ucodes 1..118 then 0. Decoded 3 times with valid CRC.
- Simulation: DIL recovered on all presets (SNR 49 / 39 / 28 / 14.5 dB ideal / pi_direct / pstn_good /
  pstn_poor, 2-4 dB under the probe's MMSE-DFE estimate, as expected for a linear equaliser) and at
  3000 / 3200 / 3429 baud. Tests: tests/test_phase3.py (15; 180 total).
- Prototype scripts were in /tmp/p3 (temporary).

## Phase 3 transmit side + Session wiring (done 2026-11-27, simulation + replay)
- phase3.c: `ucode_linear` (Table 1 mu-law linear, 16-bit scale), `jd_pack/jd_parse` (Table 13; same
  framing/CRC as the DIL descriptor, all 22 rates enabled, lookahead 1, 4-point CP/E/SCR), and `p3d`, the
  digital modem's phase 3 (9.3.1): p3rx until Ja is decoded, 50 ms, Sd 384T {+W,+0,+W,-W,-0,-W} with
  W = Ucode UINFO+16, Sd-bar 48T, TRN1d 2040T (+-UINFO, signs = GPC-scrambled ones), Jd repeated until
  the analogue modem's S (then finish the frame), Jd' (12 zeros), DIL (8.4.1: segments of (H[chord]+1)*6
  symbols, SP/TP patterns restarted per segment, REF per chord) repeated until the 2nd S->S-bar after
  TRN1d, ending on a segment boundary. Jd / Jd' bits are GPC-scrambled and differentially encoded into the
  sign. Timeouts: no S 5100 ms + RTD after TRN1d -> FAILED; DIL > 6 s -> FAILED.
- PCM level: scale = amp / 8031 (8031 = peak of a -9 dBm0 sine on the mu-law linear scale; INFO0d
  tx_pwr 3 declares phase 2 at -9 dBm0), so tones and PCM keep the network's relationship.
  With amp 4000: TRN1d (Ucode 93) +-3696, Sd W +-7456, DIL Ucode 118 +-11400 (0.35 FS) before --gain.
- p3rx's S / S-bar detector now runs continuously (n_s, n_rev counters).
- Session: stage 3 = phase 3 after phase 2 DONE with INFO1a mode 6; symbol rate from INFO1a, carrier
  from our INFO1d for that rate, UINFO from INFO1a.
- v90call.py logs phase 3 (states, rx SNR, DIL request) and runs until phase 3 DONE/FAILED (+3 s).
- tests/p3sim.py: simulated analogue modem (C transmitter + Python PCM decoder that stops Ja on Sd-bar,
  answers Jd with S, Jd' with S-bar, and ends DIL with S + S-bar after checking it sample for sample).
- Replay of recordings/7 through the Session: Ja decoded at 19.66 s, Sd starts at 19.705 s (the
  Dreamcast's Ja began ~19.42 s; it retrains 1.5 s after starting Ja). 23 phase 3 tests, 188 total.

## LIVE 2026-11-27: phase 3 complete with the real Dreamcast (recordings/8)
- Jd accepted (CRC convention right), Dreamcast waited ~4 s, then S; Jd', DIL (one repetition, 2.1 s),
  its S + S-bar ended DIL on a segment boundary. SoftV90 phase 3 DONE. It stays silent during DIL.
- Then phase 4: the Dreamcast sends CPt (~2 s of QAM at 3200 baud) waiting for Ri, then retrains (Tone A).
  recordings/8 holds a real CPt to build the CP decoder offline.

## Phase 4 digital side (done 2026-11-27, simulation + replay; not yet run live)
- Real Dreamcast CPt (recordings/8, decoded offline with valid CRC, 40 repetitions): drn 9 (phase 4
  rate 22 667 bit/s, D = 17 -> K = 12, S = 5), Sr = 1, ld = 1, a1 = 1.0 (others 0: a DC null), one
  constellation {58, 83, 95, 102} for all six intervals (4^6 = 2^12), upstream mask 0x1fff, mu-law,
  RMS ratio 1.0. CRC convention = Jd / DIL (INFO CRC over payload groups without start bits). It pads CP
  to 290 bits (1 fill bit, Table 14 says 3).
- `src/modem/phase4.c/h`: cp_pack/cp_parse (Table 14, up to 6 constellations + codec constellations),
  mp_pack/mp_parse (Table 16, type 0/1, padded to whole data frames), `pcm_enc` (5.4: parser with sign
  bits first, modulus encoder, mapper with label 0 = largest Ucode, Sr = 0 differential signs, Sr = 1..3
  2-state trellis sign shaper with look-ahead ld over 2^(ld+1) rule sequences, metric filter 5.4.5.6),
  and `p4d` (9.4.1): Ri (+++--- of UINFO) until CPt and >= 192T, Ri-bar 24T, TRN2d 4080T (scrambled
  ones, CPt parameters), MP (type 0: up to 28 800 upstream by default, 16-state trellis, no precoding,
  no nonlinear / shaping) -> MP' after CP -> Ed (2 frames of zeros) after MP' + (CP' or E) -> B1d
  (48 frames, CP parameters, scrambler / differential / shaper reset) -> DATA (scrambled ones for now).
  The encoder runs ld frames ahead of the line; each queued frame carries its state tag so `state`
  follows what is actually being sent. Timeout 15 s + 5 RTD -> FAILED (no retrain yet).
- Sign-shaper conventions (the spec is ambiguous; chosen so the receiver decodes without knowing the
  shaper's choices): t_j = p'_j XOR t_{j-1} with the UNMODIFIED previous initial bits; trellis
  A 0->0, B 0->1, C 1->0, D 1->1. Receiver: d = $ XOR $_prev, e = d(0) fixes even bits and the first
  odd bit. Verified only against our own decoder (tests/p4sim.py); the live call is the real test.
- Receiver: p3rx keeps decoding the upstream 4-point stream after Ja. New: NLMS adaptation is frozen
  while the input power is < 1/4 of the PP level (the Dreamcast is silent for seconds during Jd / DIL
  and adapting on noise / our echo wrecked the equaliser); an external frame parser hook (CP) and a
  ones-run counter (E = 20 ones after CP').
- No echo canceller: our TRN2d/MP echo arrives ~16 dB under the Dreamcast's CP. Mixing recorded echo
  onto the real CPt: all frames decode at the real level, decoding breaks at ~-6 dB. Data mode upstream
  (up to 33.6k) will need an echo canceller.
- Session: stage 4 = phase 4, entered on the sample after phase 3 DONE (frame alignment from Sd kept).
  `sv_p34` / `native.P34D` = phase 3 + 4 without V.8 / phase 2 for simulation. v90call.py logs phase 4
  (CPt / CP contents, encoder parameters, states), `--up-max`, stays on line `--data-secs` (10 s)
  after DATA, `--secs` default 45.
- Replay of recordings/8: phase 4 starts at 28.395 s, CPt decoded 97 ms later, Ri-bar, TRN2d from
  28.50 s, MP from 29.01 s (the live Dreamcast sent CPt for ~2 s before retraining).
- Tests: tests/test_phase4.py (30; 218 total), tests/p4sim.py (simulated analogue modem: independent
  PCM decoder, CPt / CP / CP' / E replies; p3a_tx got P3A_BITS commands for arbitrary bit patterns).

## LIVE 2026-11-27: phase 4 complete, data mode reached (recordings/9)
- First try that evening failed in phase 3: the Dreamcast never stopped Ja after our (bit-identical) Sd
  and retrained 1.5 s after starting Ja (9.3.2.4). Second try went all the way: CPt as in recording 8,
  Dreamcast accepted TRN2d / MP (so the 5.4 encoder, the shaper convention and the MP CRC are right),
  CP = 42 667 bit/s (two constellations of 23 / 22 points), CP', E, our Ed / B1d / data.
- In data mode the Dreamcast showed garbage text and after 5.5 s asked for a rate renegotiation
  (S -> S-bar, SCR waiting for Rd), then retrained. Our data-mode samples decode cleanly with the CP
  parameters (all ones after 2 frames), so the cause is most likely downstream SNR (Apple modem transmit
  noise, the Dreamcast's own echo) at that aggressive rate; renegotiation should let it step down.
- Fixes after this call (simulation + replay):
  - Echo canceller `src/modem/ec.c`: rx high-pass 300 Hz (DC / hum of the Apple modem), bulk delay by
    cross-correlation (608 samples here = the USB round trip = phase 2 RTD), 128 taps, least-squares
    Toeplitz solve over Jd (NLMS failed: hum swamps it). CP decision SNR on recording 9: 15 -> 35 dB.
    In the Session and P34D; `use_ec`.
  - Rate renegotiation response (9.6.1.2): on S -> S-bar in data mode, re-acquire the carrier phase
    (p3rx_rephase, 4th power; +29 deg after 6 s of hold on recording 9), Rd 384T / Rd-bar 24T (largest
    code per interval of the data constellation), TRN2d 2040T and MP with the CPt constellations and K
    and the old CP's shaping (8.6), MP' after CP, Ed, B1d with the new CP. CPs (silence) path: MP' until
    CPs', Ed, Ucode-0 silence, then on CP with bit 30 clear Rt / Rt-bar and MP' (untested live). Cleardown
    (CP drn 0) -> FAILED err 4. The equaliser is held from E on (V.34 data upstream is not 4-point).
  - Replay offset fix: live Session starts 1601 samples before the first ANSam sample, not 1600.
  - tests: renegotiation loop and echo-canceller tests (221 total); p3sim `jd_wait`, p4sim reneg.

## LIVE 2026-11-27 night: clean CONNECT (recordings/10)
- With renegotiation: 42 667 -> 41 333 -> 40 000 bit/s; garbage on the Dreamcast screen at the first two,
  clean at 40 000. The 42.7k / 41.3k constellations put eight adjacent Ucodes at the top (96..103,
  spacing 512 on the 16-bit mu-law scale); 40k spaces them by two. --cidx-rev made no difference.
- `--down-max 40000` (Jd rate mask): the Dreamcast picked 36 000 (mixed 13 / 12-point constellations),
  printed CONNECT, no garbage, no renegotiation for 31 s, then cleardown (CP drn 0) after its PPP timed
  out. Downstream V.90 encoding is therefore verified, including mixed per-interval constellations.
- Downstream noise is the limit above ~40k (Apple modem transmit noise; the Dreamcast measures DIL while
  silent, then transmits in data mode). Levers: --gain, quieter inducer supply, constant-current inducer.

## LIVE 2026-11-27 night: Lenovo as the caller, data end to end (recordings/11-13)
- INFO receiver fix: the Lenovo's INFO1a ends after two of the four trailing fill ones; frames are now
  accepted on leading fill + sync + CRC (recording 11).
- Lenovo (Conexant, V.92-capable, RTD ~1370, echo delay ~880, clock +30 ppm, MD 0): full start-up worked,
  CONNECT 44000 (recording 12, AT+ES=0 = direct mode delivered no data), then 45 333 in buffered mode with
  text arriving in bursts of errors and a failed renegotiation (it never detected our Rd: Rd at Ucode
  117/118 = 0.46 FS on the Apple output; distortion suspected), then with --down-max 40000:
  CONNECT 40000 and 95.5 % of the text lines intact at full line rate (recording 13).
- Conclusions: downstream encoding verified byte-exact with a second modem (mixed constellations, K up to
  29); above ~40k both modems see random symbol errors on dense constellations = analogue noise of this
  setup (Apple modem transmit path / inducer), not a protocol bug. `--cidx-rev` is not needed.
- New: async 8N1 data source in data mode (Session.write), Lenovo byte test in v90call (plain mode AT
  setup, numbered test lines, ok / damaged / missing reports, +++ / ATH0, -lenovo-rx.bin / -tx.bin).

## LIVE 2026-11-27, last calls: what limits the rate (Lenovo byte tests)
- 41 333 bit/s: 34 % of test lines intact at gain 1.0 -> 95.5 % at gain 1.25 (5 damaged in 30 s). Errors
  were spread evenly over all constellation points (offline correlation of damaged lines with every
  Ucode / interval: no pattern), so it is additive noise added AFTER our digital output, not a mapping bug
  and not high-level distortion. `--gain` default is now 1.25.
- Loop current (inducer 17 -> 20 V, 12 -> ~19 mA) made no visible difference at 44k. The Apple's loop
  current reading varies 3..6 between calls; a DSL filter in front of the Apple drops it (coil DC
  resistance). DSL filter at 44k: inconclusive (both runs renegotiated after ~1 s).
- The Lenovo always picks 44-45k (its DIL estimate does not track our gain) and then renegotiates within
  1-3 s; our renegotiation never completes with it: it keeps sending SCR, i.e. it does not detect our Rd.
  Hypothesis: Rd uses the loudest code per interval (Ucode 117/118, ~0.57 FS at gain 1.25, near where the
  Apple clips). Experiment ready: `--rd-ucode 95` (Rd/Rt at the UINFO level). The Dreamcast's renegotiation
  (Rd at Ucode 103) works.
- 56k itself is out of reach on any analogue path (FCC cap 53.3k, real lines 44-50k); realistic aim here is
  the mid/high 40s.

## Upstream V.34 data decoder (done 2026-11-28, replay of recordings 10 / 13 / 14)
- `src/modem/v34rx.c/h`: the analogue modem's data mode as our MP configures it (V.90 6.5-6.7 = V.34
  clauses 7-9 with trellis 16-state, MP type 0 = no precoding, Θ = 0, minimum shaping, no aux channel).
  Parameters from the rate (Table 7 / 8 / 10 formulas: N, b, SWP, K, M, q, L), equaliser output scaled to
  the Figure 5 grid by sqrt(average constellation energy) (same power as the 4-point training), tentative
  slicer for decision-directed equaliser adaptation, 4D Viterbi (traceback 24), demapper (rotation class
  = low 2 bits of the Figure 9 subset label, so Z / I1 / U0 / Q / ring fall out of the points), shell
  demapper, parser (low frames: S_K = 0 dropped; b <= 12 grouping), GPA descrambler, V.14 async
  characters (a missing stop bit = deleted stop bit, next start).
- Found / verified on the real Dreamcast signal: the 16-state encoder of Figure 10 is
  Y0 = s4, s1' = Y0, s2' = s1^Y2^Y0, s3' = s2^Y2, s4' = s3^Y1 (equivalently Y0(m) = Y1(m-1) ^ Y2(m-2) ^
  Y2(m-3) ^ Y0(m-3) ^ Y0(m-4), solved over GF(2) from hard decisions); Y1 = rightmost bit of Table 13.
  Bit inversions V0 at m = k * 2P use Table 12 position (k + period - 2) mod period: half frames 0-1 are
  B1, the superframe starts after B1 (9.4.2.5). Mapping frame i = 0 is the first symbol after E
  (p3rx records where the 20th one of E fell: `ones20_m`).
- p3rx data mode: once E is seen, p4d starts the receiver (`up_start`, rate = highest rate in CP mask &
  MP mask <= MP drn) and sets `data_hook`; every equaliser output goes there, the decision comes back,
  NLMS adapts on it (`data_mu` 0.3: 0.1 let the SNR decay 37 -> 28 dB over 30 s on recording 14), with a
  2nd-order DD carrier loop (gains 0.02 / 0.0002; measured offset ~0 Hz on the Dreamcast, harmless).
- Echo canceller fix: EC_MAX_DELAY 1024 -> 2048. The USB round trip varies per call (575 on recording 10,
  1374 on recording 13); with 1024 the Lenovo calls trained on a false peak, ERLE 0, phase 4 SNR 18.5 dB.
  Now 33 dB.
- Results (replay, `Session.process_ref` feeds the recorded tx to the EC because the code changed since
  the calls): recording 10 (Dreamcast, 28 800 bit/s upstream): 1 s of V.42 ODP (DC1 even / odd parity),
  a second detection pattern, then PPP: LCP Configure-Request (ACCM 0, PFC, ACFC, magic 0x00003A86),
  retransmitted with id + 1; 29 / 29 frames good FCS, 0 bad mapping frames, SNR 33 dB. Recording 14:
  29 / 29 good, SNR 33-39 dB. Recording 13 (Lenovo): B1 and ~0.3 s of idle decode, then the data stops
  landing on the grid (not rotation, not the non-linear encoder: tested offline); its data-mode SNR is
  only ~30 dB at 28 800 (marginal). Open: try a lower upstream rate for the Lenovo (`--up-max`).
- v90call: `UpstreamMonitor` logs receiver start (rate, b, K, M, L), SNR / bad frames / ODP / PPP frame
  counts every ~1 s, the first 12 PPP frames decoded, and writes `<out>-upstream.bin`.
- Tests: tests/test_v34rx.py (28): Figure 5 / 9 tables, shell map vs a Python reference, Table 8 / 10
  parameters, an independent Python V.34 encoder decoded noiselessly at 9 rate / symbol-rate pairs (high +
  low frames, b <= 12), trellis gain at 31.5 dB (2 % hard symbol errors -> BER < 1e-4), inversions
  required, and the recording 10 replay (LCP frames with good FCS).

## Lenovo upstream "garbage" = rate too high for the SNR (2026-11-28, /tmp/lv1 live call)
- Not a decoder bug. Replay dump of the received points: Dreamcast (rec 20, 31 200) = clean grid, hard-decision
  SNR 38.5 dB, 16-state parity holds; Lenovo (31 200) = grid visible only for the first ~400 symbols at ~30 dB, then a
  Gaussian blob (decision-directed equaliser collapses within ~0.15 s). v34rx with an ideal static channel needs
  33 dB for 31 200 @ 3200 baud (28 800: 32, 26 400: 28; 3429: 33 600 33). The old "SNR 30" in the logs was the
  tentative slicer's saturation value (uniform residual), so it read 30 on pure garbage.
- Predictor: p3rx SNR in phase 4 just before data (Dreamcast 38-39 -> data 38-39; Lenovo 31.4 -> 29.7;
  rec 15 30.1 -> 30.8). The phase 3 end value is useless (measured during DIL).
- Fix: `p4d_snr_rate` caps the MP offer at floor((SNR - 7) / 3 * S / 2400) x 2400 bit/s, SNR measured when
  each MP sequence starts (MP' repeats it). Lenovo replay: 32.3 dB -> 26 400. Dreamcast: still 31 200.
  v34rx_snr now measures against the Viterbi decisions (dead link ~21-25 dB, clean ~38). up_info has
  mp_snr / snr_cap; v90call / line.py log them. NEEDS a live Lenovo call to confirm 26 400 decodes.

## Fractional timing recovery (2026-11-28)
- Data mode: `track_timing_frac` (p3rx) runs a 2nd-order loop every 16 symbols on the equaliser group-delay
  error and moves the front end's resampling phase (`fe.t_next`) instead of jumping whole T/2 taps
  (kp 0.003, ki kp^2/4; 0.01 oscillated on rec 10). T/2 jumps stay as a fallback at 1.5 taps.
  `TKP=0` in upreplay.py = old behaviour; `sv_p3rx_timing` = [phase moved, ppm].
- Phase 3 resamples at the client's clock from the L1/L2 probe (`probe.ppm`, Lenovo +30 ppm): untracked,
  that drifts ~2 T/2 between TRN and MP and the MP SNR read 30 dB instead of 35.
- Lenovo live (call 4): MP SNR 34.6 -> 28 800 up, data SNR 38.4-40.1 flat, 0 bad frames, idle marks; the
  Lenovo renegotiated after 24 s -> 31 200 up / 52 000 down, SNR 40, 0 bad. Call 3 before the fix: T/2 jump
  every ~5 s (2-3 s dips) and a collapse at 39 s. Dreamcast replays 10-21: no shifts, SNR 39.3-40.5
  (rec 10: 35.8), PPP frames equal or better. Open: ~60 chars of garbage decoded during a renegotiation
  (receiver keeps decoding while the line retrains); rate offset 7 dB may be conservative.

## V.34 answer mode for 33.6k clients (2026-11-30, simulation only)
- src/modem/v34p.c: V.34 phases 3 / 4 (11.3.1, 11.4.1) and data mode, both roles in one state machine
  (call role = simulated 33.6k client). Session stage 5 after a V.34 phase 2 (V.8 picked V.34).
  TX: S / S-bar / PP / TRN / J (4-point), phase 4 TRN / MP / E in 4 or 16 points as the client's J asks,
  B1 + data through v34tx with the client's MP options (trellis 16/32/64, precoder, Θ, shaping).
  RX: p3rx with the GPC descrambler (p3rx_set_gpc) and a bit hook for J / J' / E, MP via ext_parse,
  then v34rx (our MP asks for 16-state, no precoding, minimum shaping).
- Our MP's upstream rate = receive SNR - 8.5 dB at 3 dB per bit/symbol (V.90 path uses 7 dB; random data
  at 21 600 / 3200 baud on 27.4 dB gave bad frames in simulation).
- Phase 2 for V.34 projects rates with a linear-equaliser (harmonic mean) SNR (probe rate_le), not the
  MMSE-DFE bound used for V.90 INFO1d: our receiver does not ask for precoding, and the DFE bound put
  3429 baud on a 300-3400 Hz channel (15 dB, bad frames).
- The INFO1c minimum power reduction is applied to our V.34 transmitter (Lenovo asked for 5 dB).
- Not done: pre-emphasis (INFO1c preemph index), V.34 retrains / renegotiation (failure = hang-up),
  echo-canceller retraining in phase 4, INFOMARKS recovery. Next: Lenovo `AT+MS=V34` live test.

## Next steps
0. FIRST: `sudo python3 src/hw/v90call.py --caller lenovo --max-pwr -0.5 --rd-ucode 95 --data-secs 30`
   (no cap). Success = after RATE RENEGOTIATION a new CP' with a lower rate and DATA again, mostly ok
   lines. If it works, consider making a quieter Rd the default (non-standard but harmless), then use the
   rate the modem settles at for the DSL-filter and battery A/B tests. Other Lenovo items: error rate
   growing during a call, one ~43-line dropout at 41k, ~150 ms of data lost before its CONNECT.
1. Upstream data decoder: DONE (replay). NEXT: live call with the Dreamcast (`sudo python3
   src/hw/v90call.py --data-secs 30`, expect "upstream PPP frame: LCP Conf-Req"), then PPP into
   dreampi-linux: async HDLC framing both ways (downstream via Session.write), hand frames to pppd over a
   pty. The Dreamcast tries V.42 ODP for ~1 s and falls back to async on its own; answering with ADP /
   LAPM is optional. Lenovo upstream: see the decoder section (try `--up-max 10`).
2. Raise the clean downstream rate: `--gain 1.4`, quieter inducer supply; step --down-max up.
3. Respond to retrains (Tone A in phases 3/4 -> 9.5.1.2) so a missed Sd costs seconds, not the call.
   Treat CP cleardown (drn 0) as a normal hang-up in the log, not a failure.
2. Data mode: V.34 upstream decoder (trellis, 16-state as requested in MP, no precoding), echo
   canceller, then V.14 async / V.42 framing and PPP. The downstream encoder (5.4) is done.
3. Later roadmap (agreed order 2026-11-27): PPP into dreampi-linux with V.14 async framing first ->
   V.42 LAPM + V.42bis (Dreamcast CM offers LAPM) -> full V.34 fallback (QAM transmitter: trellis,
   precoding, shell mapping, V.34 phases 3/4; for the Japanese Dreamcast and plain V.34 modems; reuses
   the V.90 upstream receiver) -> optional older modulations (V.32bis, V.22bis, V.21/Bell 103; no V.8,
   separate small implementations). V.92 not needed (the Dreamcast is V.90).
4. Hardware (optional, any time): parallel constant-current inducer / battery supply to lower hum.
