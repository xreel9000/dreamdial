# SPDX-License-Identifier: MPL-2.0
"""Simulated analogue modem for V.90 phase 3 tests (ideal channel only): the C transmitter (P3ATx)
plus a Python decoder of the digital modem's PCM that drives the analogue side's replies:

    Ja ... Sd -> Sd-bar seen: stop Ja (silence)        9.3.2.4
    TRN1d, Jd decoded (CRC ok): send S                  9.3.2.7
    Jd' seen: S-bar 16T, then silence                   9.3.2.8
    one full DIL received: S 128T + S-bar 16T           9.3.2.10
"""
import numpy as np

from sim import native as N

PAT = np.array([1, 0, 1, -1, 0, -1])


def expected_dil(d, uinfo_scale):
    """The DIL sequence (one repetition) as linear samples, V.90 8.4.1."""
    out = []
    for u in d["ucode"]:
        c = (u >> 4) & 7
        L = (d["h"][c] + 1) * 6
        for j in range(L):
            code = u if d["tp"][j % d["ltp"]] else d["ref"][c]
            v = N.ucode_linear(code) * uinfo_scale
            out.append(v if d["sp"][j % d["lsp"]] else -v)
    return np.array(out)


class GpcDescrambler:
    def __init__(self):
        self.sr = 0

    def __call__(self, bit):
        out = (bit ^ (self.sr >> 17) ^ (self.sr >> 22)) & 1
        self.sr = ((self.sr << 1) | bit) & 0x7FFFFF
        return out


class AnalogSim:
    def __init__(self, dil, uinfo, scale, ntrn=1024, dil_reps_before_end=1, jd_wait=0):
        self.tx = N.P3ATx(dil, ntrn=ntrn)
        self.dil, self.uinfo, self.scale = dil, uinfo, scale
        self.W = N.ucode_linear(uinfo + 16) * scale
        self.reps = dil_reps_before_end
        self.jd_wait = jd_wait          # symbols of silence after Jd before S (the Dreamcast waits ~4 s)
        self.x = []
        self.n = 0                    # next sample to examine
        self.state = 0
        self.ph = None
        self.run = 0
        self.events = {}
        self.bits = []
        self.prev = None
        self.dsc = GpcDescrambler()
        self.jd = None
        self.dil_ok = None

    def process(self, rx):
        self.x.extend(rx.tolist())
        while self.n < len(self.x):
            self._step(self.n)
            self.n += 1
        return self.tx.process(rx)

    def _q(self, n):                  # Sd symbol in {-1, 0, 1}
        return int(np.clip(np.round(self.x[n] / self.W), -1, 1))

    def _step(self, n):
        x = self.x
        if self.state == 0:           # look for 12 samples of +Sd
            if n >= 11:
                w = [self._q(k) for k in range(n - 11, n + 1)]
                for ph in range(6):
                    if all(w[i] == PAT[(i + ph) % 6] for i in range(12)):
                        self.base = n - 11 - ph            # pattern index of sample m: (m - base) % 6
                        self.state = 1
                        self.events["sd"] = n
                        self.tx.cmd(N.P3A_SILENCE, 1)      # stop Ja
                        break
        elif self.state == 1:         # Sd-bar: the pattern inverted
            want = -PAT[(n - self.base) % 6]
            self.run = self.run + 1 if self._q(n) == want else 0
            if self.run >= 6:
                sdbar = n - 5
                self.events["sdbar"] = sdbar
                self.trn_at = sdbar + 48
                self.state = 2
        elif self.state >= 2 and n >= getattr(self, "trn_at", 1 << 60):
            if self.state == 5:
                return
            sign = 1 if x[n] > 0 else 0
            if self.prev is not None and self.state in (2, 3):
                self.bits.append(self.dsc(sign ^ self.prev))
                self._bits_event(n)
            self.prev = sign
            if self.state == 4 and n >= self.dil_at:
                k = n - self.dil_at
                self.got.append(x[n])
                if k + 1 == len(self.want):
                    self.dil_ok = bool(np.allclose(self.got, self.want, atol=1.0))
                    self.events["dil_end"] = n
                    self.tx.cmd(N.P3A_S, 128)
                    self.tx.cmd(N.P3A_SBAR, 16)
                    self.state = 5

    def _bits_event(self, n):
        b = self.bits
        if self.state == 2:
            if len(b) >= 72:
                r, v = N.jd_parse(np.array(b[-72:], dtype=np.uint8))
                if r > 0:
                    self.jd = v
                    self.jd_end = len(b)
                    self.events["jd"] = n
                    if self.jd_wait:
                        self.tx.cmd(N.P3A_SILENCE, self.jd_wait)
                    self.tx.cmd(N.P3A_S, 4000)             # S until Jd' is seen
                    self.state = 3
        elif self.state == 3 and (len(b) - self.jd_end) % 72 == 12:
            start = len(b) - 12
            if all(v == 0 for v in b[start:]):
                self.events["jdp"] = n
                self.tx.cmd(N.P3A_SBAR, 16, flush=True)
                self.dil_at = n + 1
                self.want = np.tile(expected_dil(self.dil, self.scale), self.reps)
                self.got = []
                self.state = 4 if len(self.want) else 5      # N = 0: no DIL (Figure 6)
