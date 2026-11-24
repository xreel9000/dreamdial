# Hardware: line interface

The Pi produces PCM samples; something must put them on a two-wire pair for the client modem.

## Needed functions

- DAC + ADC on one clock (full duplex, 8 kHz, >=16 bit effective, flat 300-3400 Hz).
- Hybrid: separate TX and RX from the shared pair, ~600 ohm impedance match.
- Isolation (line transformer).
- Possibly loop current / line voltage, depending on what the Dreamcast requires (TO TEST).
- Ringing is NOT needed: the Dreamcast originates calls. No connection to the real PSTN, ever.

## Options

| Option | Parts | Pros | Cons |
|---|---|---|---|
| A. SLIC chip (ProSLIC-class) | SLIC+codec, SPI + PCM to Pi, low-voltage supply | integrated hybrid, impedance, hook detect | availability, SMD, config effort |
| B. Discrete | I2S/USB audio codec, 600:600 line transformer, op-amp hybrid, small DC feed | cheap, understandable | hybrid tuning, hook detect DIY |
| C. FXS ATA over LAN (prototype only) | commodity ATA, G.711 RTP | no hardware work | jitter/drift hurt V.90 |

## Open questions

1. ~~Loop current / line voltage~~ SOLVED: use a line voltage inducer, ~9 V on the line (as DreamPi users do).
2. Dial tone: DreamPi generates it in software (dial-tone.wav streamed over the modem's voice mode); we do the same.
3. Signal levels expected at the Dreamcast line port.
4. Which codec gives enough SNR; V.90 needs roughly 35+ dB end to end.

## Owned hardware (2026-11-23)
- Raspberry Pi 4 (2 GB).
- Working DreamPi setup: Lenovo USB modem + line voltage inducer + Dreamcast.
- Decision: SLIC module NOT needed. Use option B with the existing inducer providing DC:
  USB audio interface (line in/out) + 600:600 transformer with DC-blocking cap + op-amp/resistive hybrid.
  Hook detection is optional: dial tone can play continuously, DTMF detection in software finds dialing.
- The Lenovo modem serves as a test client (a second, loggable V.90 peer besides the Dreamcast).
- First build: passive high-impedance tap (cap + transformer into sound card line in) across the
  Dreamcast <-> DreamPi line, to record real V.8/V.34/V.90 handshakes for verification.
