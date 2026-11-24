# SoftV90 — a software V.90 server modem for DreamPi-style dial-up

Goal: replace the USB modem in DreamPi with a software modem running on a Raspberry Pi,
so a V.90 client (primarily the NA/PAL Dreamcast, also period PCs) can connect at up to
56k downstream. Upstream remains V.34 (up to 33.6k) as in real V.90.

The Pi acts as the *digital* end of the call (what an ISP's modem bank did). A simple
analog line interface turns its PCM samples into a phone-line signal.

## Layout

- `docs/PLAN.md`       roadmap, milestones, risks
- `docs/ARCHITECTURE.md` system design (software + hardware)
- `docs/HARDWARE.md`   line-interface options and open questions
- `src/core/`          modem state machine, PPP/pty glue, call control
- `src/dsp/`           V.8, V.34, V.90 signal processing (C)
- `src/sim/`           simulated channel (mu-law, filters, noise, echo) and software client modem
- `src/hw/`            audio device / codec / line-interface drivers
- `tools/`             Python analysis tools (spectrograms, handshake capture decoding)
- `tests/`             deterministic loopback tests

## Status

Simulation only (no hardware yet). Working in sim: channel simulator, V.21, full V.8 negotiation,
V.34/V.90 phase 2 INFO0 exchange and round-trip-delay ranging (with recovery), V.8 -> phase 2 hand-off.
Next: line probing (L1/L2). See `docs/HANDOFF.md`. Build/test: `make test`.
