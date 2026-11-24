# Architecture

```
Dreamcast/PC modem <-> RJ11 <-> line interface <-> full-duplex codec <-> Pi
                                                                       |
   audio I/O (8 kHz, 16-bit) -> call control -> modem core (V.8/V.34/V.90) -> pty -> pppd -> network
```

## Modules

- **hw/**  Audio backend (ALSA full-duplex at 8 kHz, plus a file/simulator backend with the same
  interface). Optional SLIC control via SPI if a SLIC chip is used.
- **core/call**  Call control: wait for off-hook, dial tone, DTMF/pulse detection, answer.
  Borrows behaviour from DreamPi.
- **dsp/**  Primitives (filters, NCO, Hilbert, resampler, adaptive equalizers, echo canceller),
  then V.8, V.34, V.90 layers.
- **core/modem**  State machine across phases (V.8 -> training -> data), rate negotiation,
  retrain.
- **core/link**  Byte stream to a pty for pppd; optional V.42/MNP.
- **sim/**  Channel model and a software client modem for loopback tests.

## Design rules

- Every audio backend implements: `read(samples)`, `write(samples)` at 8 kHz, driven by the
  codec clock (the modem runs off the device clock; no resampling).
- DSP is sample-driven and deterministic (no wall-clock), so simulation and hardware share code.
- Float or fixed? Start with float (Pi has FPU); revisit if portability to small MCUs matters.
