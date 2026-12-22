# SPDX-License-Identifier: MPL-2.0
"""Simulated analogue modem for V.90 phase 4 tests (ideal channel), continuing tests/p3sim.py.

Independent Python decoder of the digital modem's PCM (5.4 seen from the receiver):
  magnitudes -> labels (label 0 = largest Ucode) -> R0 = sum K_i A_i -> K bits;
  signs -> d(k) = $(k) XOR $_prev(k) per shaping frame; e = d(0) (p'(0) = 0) corrects the even bits
  and the first odd bit (d(1) XOR d_prev(last odd) XOR e); later odd bits are d(k) XOR d(k-2).
  Sr = 0: s_i = $_i XOR $_{i-1}.
The decoder never looks at the shaper's choices, so a wrong trellis would show up as bit errors.

Phase 4 behaviour (9.4.2):
  after the DIL: CPt repeated, watch for Ri -> Ri-bar        9.4.2.1-2
  then SCR for scr_ms, CP repeated; decode TRN2d and MP       9.4.2.3
  after MP: CP' ; after MP' (or Ed) and a CP' sent: E, then SCR (stands in for B1)   9.4.2.4-5
  decode Ed and B1d (48 frames of scrambled ones, CP parameters)
Rate renegotiation (9.6.2.1), if reneg_after is set: after that many data-mode frames, send S 128T,
  S-bar 16T, SCR, then CP2; on the digital modem's Rd -> Rd-bar decode TRN2d / MP with the CPt
  constellations and K and the old CP's shaping (8.6), then CP2', E, and B1d with CP2.
"""
import numpy as np

from sim import native as N
from p3sim import AnalogSim, GpcDescrambler


def labels_of(const):
    return {u: i for i, u in enumerate(sorted(const, reverse=True))}


class FrameDecoder:
    def __init__(self, consts6, K, Sr):
        self.lab = [labels_of(c) for c in consts6]
        self.M = [len(c) for c in consts6]
        self.K, self.Sr, self.S = K, Sr, 6 - Sr
        self.L = 6 // Sr if Sr else 6
        self.sprev = [0] * 6            # previous shaping frame's signs (per position)
        self.dodd = 0                   # d of the last odd position
        self.s5 = 0

    def frame(self, ucodes, signs):
        R, A = 0, 1
        for i in range(6):
            R += self.lab[i][ucodes[i]] * A
            A *= self.M[i]
        b = [(R >> k) & 1 for k in range(self.K)]
        s = []
        if self.Sr == 0:
            prev = self.s5
            for i in range(6):
                s.append(signs[i] ^ prev)
                prev = signs[i]
            self.s5 = prev
        else:
            for f in range(self.Sr):
                sg = signs[f * self.L:(f + 1) * self.L]
                d = [sg[k] ^ self.sprev[k] for k in range(self.L)]
                e = d[0]
                for k in range(1, self.L):
                    if k % 2 == 0:
                        s.append(d[k] ^ e)
                    elif k == 1:
                        s.append(d[1] ^ self.dodd ^ e)
                    else:
                        s.append(d[k] ^ d[k - 2])
                self.dodd = d[self.L - 1] if (self.L - 1) % 2 else d[self.L - 2]
                self.sprev = list(sg)
        return s + b                    # D bits in transmission order


def default_cpt(sr=1, ld=1, drn=9, a1=64):
    return dict(is_cp=0, drn=drn, sr=sr, ld=ld, rates=0x1FFF, rms=8192, a1=a1, a2=0, b1=0, b2=0,
                cidx=[0] * 6, codec_diff=0, nconst=1, consts=[[58, 83, 95, 102]], ack=0, silence=0, alaw=0)


def default_cp(sr=1, ld=1):
    """Data-mode CP: two constellations (16 and 32 points) over the six intervals."""
    c16 = list(range(70, 118, 3))[:16]
    c32 = list(range(64, 128, 2))
    cidx = [0, 1, 0, 1, 0, 1]
    S = 6 - sr
    K = 3 * 4 + 3 * 5                    # floor(log2(16^3 * 32^3)) = 27
    return dict(is_cp=1, drn=K + S - 20, sr=sr, ld=ld, rates=0x1FFF, rms=8192, a1=64, a2=0, b1=0, b2=0,
                cidx=cidx, codec_diff=0, nconst=2, consts=[c16, c32], ack=0, silence=0, alaw=0)


class AnalogSim4(AnalogSim):
    def __init__(self, dil, uinfo, scale, cpt=None, cp=None, scr_ms=100, mute_cp=False,
                 reneg_after=None, cp2=None, n_renegs=1, **kw):
        super().__init__(dil, uinfo, scale, **kw)
        self.cpt = cpt or default_cpt()
        self.cp = cp or default_cp()
        self.scr_ms = scr_ms
        self.mute_cp = mute_cp
        self.p4 = 0                       # phase 4 sub-state
        self.ri_run = 0
        self.mp = None
        self.mpp = False
        self.ed_frame = None
        self.frames = []                  # decoded (descrambled) bits per frame, with tags
        self.mps = []
        self.U = N.ucode_linear(uinfo) * scale
        self.reneg_after, self.cp2 = reneg_after, cp2
        self.renegs = 0
        self.n_renegs = n_renegs
        self.b1d_from = 0                 # index in frames where the current data mode started

    # ----- phase 3 end -> CPt
    def _step(self, n):
        if self.state < 5:
            return super()._step(n)
        if self.p4 == 0:
            self.events["p4_start"] = n
            self.tx.set_bits(0, N.cp_pack(self.cpt)[:290])
            self.tx.cmd(N.P3A_BITS + 0, 40000)           # CPt until Ri-bar
            self.p4 = 1
            self.sign_hist = []
        if self.p4 in (1, 2):
            self._watch_ri(n)
        elif self.p4 >= 3:
            self._pcm(n)

    def _watch_ri(self, n):
        x = self.x[n]
        if abs(abs(x) - self.U) > 1.0:
            self.ri_run = 0
            self.sign_hist = []
            return
        self.sign_hist.append(1 if x > 0 else 0)
        h = self.sign_hist
        if self.p4 == 1:
            # Ri: +++--- ; need 24 samples consistent
            if len(h) >= 24:
                for ph in range(6):
                    if all(h[-24 + i] == (1 if (i + ph) % 6 < 3 else 0) for i in range(24)):
                        self.ri_phase = (n - (ph + 23) % 6) % 6     # n0 with sample m in phase (m - n0) % 6
                        self.events["ri"] = n
                        self.p4 = 2
                        break
        else:
            want = 1 if (n - self.ri_phase) % 6 < 3 else 0
            if h[-1] != want:
                self.ri_run += 1
                if self.ri_run == 6:                     # Ri-bar for a whole repetition
                    ribar = n - 5
                    self.events["ribar"] = ribar
                    self.trn_at = ribar + 24
                    self.p4 = 3
                    self.fbuf_u, self.fbuf_s = [], []
                    self.dec = FrameDecoder([self.cpt["consts"][c] for c in self.cpt["cidx"]],
                                            self._K(self.cpt), self.cpt["sr"])
                    self.dsc4 = GpcDescrambler()
                    self.bits4 = []
                    # complete CPt, then SCR, then CP (9.4.2.2-3)
                    self.tx.cmd(N.P3A_SCR, int(self.scr_ms * 3.2), flush=True)
                    if not self.mute_cp:
                        self.tx.set_bits(1, N.cp_pack(self.cp)[:290 + self._delta(self.cp)])
                        self.tx.cmd(N.P3A_BITS + 1, 40000)
            else:
                self.ri_run = 0

    @staticmethod
    def _delta(c):
        g = 136 * (c["nconst"] - 1)
        return 2 * g + 136 if c["codec_diff"] else g

    @staticmethod
    def _K(c):
        D = c["drn"] + (20 if c["is_cp"] else 8)
        return D - (6 - c["sr"])

    def _pcm(self, n):
        if n < self.trn_at:
            return
        x = self.x[n]
        u = min(range(128), key=lambda k: abs(N.ucode_linear(k) * self.scale - abs(x)))
        self.fbuf_u.append(u)
        self.fbuf_s.append(1 if x > 0 else 0)
        if len(self.fbuf_u) < 6:
            return
        us, sg = self.fbuf_u, self.fbuf_s
        fr = self.dec.frame(us, sg) if self.p4 != 6 else [0] * (self.dec.K + self.dec.S)
        self.fbuf_u, self.fbuf_s = [], []
        bits = [self.dsc4(b) for b in fr]
        tag = {3: "TRN2d/MP", 4: "Ed?", 5: "B1d", 6: "reneg"}.get(self.p4, "data")
        self.frames.append((n, tag, bits))
        self.bits4.extend(bits)
        if self.p4 == 3:
            self._look_mp(n)
        elif self.p4 == 5 and self.reneg_after and self.renegs < self.n_renegs:
            if sum(1 for f in self.frames[self.b1d_from:] if f[1] == "B1d") >= self.reneg_after:
                self._start_reneg(n)
        elif self.p4 == 6:
            self._watch_rd(n, us, sg)

    def _start_reneg(self, n):
        self.renegs += 1
        self.events["reneg" if self.renegs == 1 else f"reneg{self.renegs}"] = n
        self.tx.cmd(N.P3A_S, 128, flush=True)
        self.tx.cmd(N.P3A_SBAR, 16)
        self.tx.cmd(N.P3A_SCR, int(self.scr_ms * 3.2))
        self.tx.set_bits(1, N.cp_pack(self.cp2)[:290 + self._delta(self.cp2)])
        self.tx.cmd(N.P3A_BITS + 1, 40000)
        self.tops = [max(self.cp["consts"][c]) for c in self.cp["cidx"]]
        self.rd_seen, self.rdbar = 0, 0
        self.p4 = 6

    def _watch_rd(self, n, us, sg):
        if list(us) != self.tops:
            return
        if list(sg) == [1, 1, 1, 0, 0, 0]:
            self.rd_seen += 1
        elif list(sg) == [0, 0, 0, 1, 1, 1] and self.rd_seen >= 32:
            self.rdbar += 1
            if self.rdbar == 4:                           # Rd-bar 24T done: TRN2d from the next frame
                self.events["rdbar"] = n - 23
                old = self.cp
                self.dec = FrameDecoder([self.cpt["consts"][c] for c in self.cpt["cidx"]], self._K(self.cpt), old["sr"])
                self.dsc4 = GpcDescrambler()
                self.bits4 = []
                self.frames_reneg_from = len(self.frames)
                del self._seq
                self.mp, self.mpp = None, False
                self.cp = self.cp2
                self.p4 = 3

    def _to_b1d(self, n, first):
        """After Ed: B1d with the CP parameters (frames decoded beyond `first` are redone)."""
        redo = self.frames[first:]
        del self.frames[first:]
        self.p4 = 5
        old = self.dec
        self.dec = FrameDecoder([self.cp["consts"][c] for c in self.cp["cidx"]], self._K(self.cp), self.cp["sr"])
        self.dec.sprev, self.dec.dodd, self.dec.s5 = old.sprev, old.dodd, old.s5
        self.events["b1d" if not self.renegs else f"b1d{self.renegs + 1}"] = (redo[0][0] - 5) if redo else n + 1
        self.b1d_from = len(self.frames)
        assert not redo, "B1d frames decoded with the wrong parameters"

    def _look_mp(self, n):
        """Walk MP sequences block by block (each padded to whole frames); Ed = 2 zero frames at a
        block boundary after MP'."""
        b, D = self.bits4, self.dec.K + self.dec.S
        if not hasattr(self, "_seq"):
            for j in range(0, len(b) - 17):
                if b[j + 17] == 0 and all(b[j:j + 17]):      # (TRN2d ones run straight into the sync)
                    r, m = N.mp_parse(np.array(b[j:], dtype=np.uint8))
                    if r > 0:
                        self._seq = j
                        break
            else:
                return
        while True:
            j = self._seq
            if self.mpp and len(b) >= j + 2 * D and not any(b[j:j + 2 * D]):
                self.ed_frame = j // D + getattr(self, "frames_reneg_from", 0)
                self.events["ed" if not self.renegs else "ed2"] = self.frames[self.ed_frame][0] - 5
                self._to_b1d(n, self.ed_frame + 2)
                return
            r, m = N.mp_parse(np.array(b[j:], dtype=np.uint8))
            if r == 0:
                return
            if r < 0:
                if len(b) >= j + 2 * D:
                    self.events.setdefault("mp_bad", n)
                    self._seq += D                       # resync on the next frame
                    continue
                return
            self._seq = j + (r + 1 + D - 1) // D * D
            self.mps.append(m)
            if self.mp is None:
                self.mp = m
                self.events["mp" if not self.renegs else "mp2"] = n
                if not self.mute_cp:
                    cpp = dict(self.cp, ack=1)            # 9.4.2.3: CP' after MP
                    nb = 290 + self._delta(cpp)
                    self.tx.set_bits(2, N.cp_pack(cpp)[:nb])
                    self.tx.cmd(N.P3A_BITS + 2, 3 * nb // 2, flush=True)   # 3 x CP'
                    self.tx.cmd(N.P3A_BITS + 3, 10)            # E: 20 ones
                    self.tx.cmd(N.P3A_SCR, 40000)              # stands in for B1 / data
                    self.tx.set_bits(3, np.ones(20, np.uint8))
            if m["ack"] and not self.mpp:
                self.mpp = True
                self.events["mpp"] = n
