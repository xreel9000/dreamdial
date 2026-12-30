# SPDX-License-Identifier: MPL-2.0
"""V.34 primary-channel data receiver (upstream of V.90): tables, parameters, and an end-to-end check
against an independent Python V.34 encoder (clause 9: parser, shell mapper, differential encoder,
mapper, 16-state trellis with superframe bit inversions, no precoding)."""
import ctypes
from pathlib import Path

import numpy as np
import pytest

from sim import native as N, wavio


# ------------------------------------------------------------------ reference encoder
def quarter():
    pts = [(x, y) for x in range(-47, 50, 4) for y in range(-47, 50, 4)]
    pts.sort(key=lambda p: (p[0] ** 2 + p[1] ** 2, -p[1]))
    return pts[:416]


Q = quarter()

# Figure 9: rows y = 3, 1, -1, -3; columns x = -3, -1, 1, 3
F9 = {3: [0b001, 0b110, 0b101, 0b010], 1: [0b100, 0b011, 0b000, 0b111],
      -1: [0b101, 0b010, 0b001, 0b110], -3: [0b000, 0b111, 0b100, 0b011]}
T13 = [[0x0, 0x0, 0x1, 0x1, 0x8, 0x8, 0x9, 0x9], [0x3, 0x2, 0x2, 0x3, 0xB, 0xA, 0xA, 0xB],
       [0x5, 0x5, 0x4, 0x4, 0xD, 0xD, 0xC, 0xC], [0x6, 0x7, 0x7, 0x6, 0xE, 0xF, 0xF, 0xE],
       [0x8, 0x8, 0x9, 0x9, 0x0, 0x0, 0x1, 0x1], [0xB, 0xA, 0xA, 0xB, 0x3, 0x2, 0x2, 0x3],
       [0xD, 0xD, 0xC, 0xC, 0x5, 0x5, 0x4, 0x4], [0xE, 0xF, 0xF, 0xE, 0x6, 0x7, 0x7, 0x6]]
INV7 = [0, 1, 1, 1, 0, 1, 1, 1, 1, 1, 1, 1, 1, 0]          # Table 12, J = 7
INV8 = [0, 1, 1, 1, 0, 1, 1, 1, 1, 1, 1, 1, 1, 0, 1, 0]    # J = 8


def subset(x, y):
    red = lambda v: ((v + 3) % 8) - 3
    return F9[red(y)][[-3, -1, 1, 3].index(red(x))]


def rot_cw(p, r):
    x, y = p
    for _ in range(r & 3):
        x, y = y, -x
    return (x, y)


def shell_map(R0, M):
    g2 = lambda p: M - abs(p - M + 1) if 0 <= p <= 2 * (M - 1) else 0
    g4l = [sum(g2(k) * g2(p - k) for k in range(p + 1)) for p in range(4 * (M - 1) + 1)]
    g4 = lambda p: g4l[p] if 0 <= p < len(g4l) else 0
    g8 = [sum(g4(k) * g4(p - k) for k in range(p + 1)) for p in range(8 * (M - 1) + 1)]
    z8 = np.cumsum([0] + g8)
    A = max(a for a in range(len(g8)) if z8[a] <= R0)
    R1 = R0 - z8[A]
    B = 0
    while R1 - g4(B) * g4(A - B) >= 0:
        R1 -= g4(B) * g4(A - B); B += 1
    R2, R3 = R1 % g4(B), R1 // g4(B)
    C, R4 = 0, R2
    while R4 - g2(C) * g2(B - C) >= 0:
        R4 -= g2(C) * g2(B - C); C += 1
    D, R5 = 0, R3
    while R5 - g2(D) * g2(A - B - D) >= 0:
        R5 -= g2(D) * g2(A - B - D); D += 1
    E, F, G, H = R4 % g2(C), R4 // g2(C), R5 % g2(D), R5 // g2(D)

    def pair(s, v):
        if s < M:
            return (v, s - v)
        b = M - 1 - v
        return (s - b, b)
    return pair(C, E) + pair(B - C, F) + pair(D, G) + pair(A - B - D, H)


class V34Enc:
    """V.34 primary channel transmitter, mapping part only (no aux channel, no precoding, Θ = 0)."""
    def __init__(self, p):
        self.p = p
        self.sr = 0          # GPA scrambler
        self.Z = 0
        self.st = 0          # convolutional encoder state: bit0 s1 .. bit3 s4 (= Y0)
        self.m = 0
        self.i = 0
        self.inv = INV7 if p["J"] == 7 else INV8

    def scramble(self, b):
        o = (b ^ (self.sr >> 4) ^ (self.sr >> 22)) & 1
        self.sr = ((self.sr << 1) | o) & 0x7FFFFF
        return o

    def frame_bits(self):
        p = self.p
        hi = (p["swp"] >> (p["P"] - 1 - self.i % p["P"])) & 1
        return p["b"] if hi else p["b"] - 1

    def frame(self, data):
        """one mapping frame of (unscrambled) data bits -> 8 grid points"""
        p = self.p
        K, M, q = p["K"], p["M"], p["q"]
        hi = (p["swp"] >> (p["P"] - 1 - self.i % p["P"])) & 1
        s = [self.scramble(int(b)) for b in data]
        k = 0
        if K > 0:
            sb = s[:K] if hi else s[:K - 1] + [0]
            k = K if hi else K - 1
            rings = shell_map(sum(b << n for n, b in enumerate(sb)), M)
        else:
            rings = [0] * 8
        pts = []
        nb = len(s)
        for j in range(4):
            I1, I2 = s[k], s[k + 1]
            k += 2
            if K > 0 or j < nb - 8:
                I3 = s[k]; k += 1
            else:
                I3 = 0
            Qa = sum(s[k + n] << n for n in range(q)); k += q
            Qb = sum(s[k + n] << n for n in range(q)); k += q
            self.Z = (self.Z + I2 + 2 * I3) & 3
            u0 = rot_cw(Q[Qa + (rings[2 * j] << q)], self.Z)
            V0 = 0
            if self.m % (2 * p["P"]) == 0:
                V0 = self.inv[(self.m // (2 * p["P"]) + len(self.inv) - 2) % len(self.inv)]
            Y0 = (self.st >> 3) & 1
            U0 = Y0 ^ V0
            u1 = rot_cw(Q[Qb + (rings[2 * j + 1] << q)], self.Z + 2 * I1 + U0)
            y = T13[subset(*u0)][subset(*u1)]
            Y1, Y2 = y & 1, (y >> 1) & 1
            s1, s2, s3 = self.st & 1, (self.st >> 1) & 1, (self.st >> 2) & 1
            self.st = Y0 | ((s1 ^ Y2 ^ Y0) << 1) | ((s2 ^ Y2) << 2) | ((s3 ^ Y1) << 3)
            pts += [u0, u1]
            self.m += 1
        assert k == nb
        self.i += 1
        return pts


def encode(rate, sidx, nframes, seed=1):
    rx = N.V34Rx(rate, sidx)
    p = rx.params()
    enc = V34Enc(p)
    rng = np.random.default_rng(seed)
    data, pts = [], []
    for _ in range(nframes):
        d = rng.integers(0, 2, enc.frame_bits())
        data.append(d)
        pts += enc.frame(d)
    return rx, p, np.concatenate(data), np.array([complex(*q) for q in pts])


# ------------------------------------------------------------------ tables
def test_quarter_constellation_matches_figure5():
    # spot checks read off Figure 5/V.34
    for (x, y), lab in {(1, 1): 0, (-3, 1): 1, (1, -3): 2, (-3, -3): 3, (1, 5): 4, (5, 1): 5,
                        (45, 9): 415, (-43, -11): 388, (5, -43): 368, (-7, -43): 374, (1, 45): 394,
                        (-15, -43): 411, (13, 9): 49, (21, 9): 101, (-31, 25): 310, (-27, 25): 263}.items():
        assert N.v34_quarter_label(x, y) == lab
    assert N.v34_quarter_label(3, 1) == -1                     # not a quarter point
    for lab, (x, y) in enumerate(Q):
        assert N.v34_quarter_label(x, y) == lab


def test_subset_labels_match_figure9_and_rotation():
    for yv, row in F9.items():
        for xv, lab in zip([-3, -1, 1, 3], row):
            for dx in (-8, 0, 8, 16):
                assert N.v34_subset(xv + dx, yv) == lab
    # the two low bits of the subset label are the rotation class of the point
    for x in range(-15, 16, 2):
        for y in range(-15, 16, 2):
            r = next(r for r in range(4) if rot_cw((x, y), -r & 3)[0] % 4 == 1
                     and rot_cw((x, y), -r & 3)[1] % 4 == 1)
            assert N.v34_subset(x, y) & 3 == r


@pytest.mark.parametrize("M,K", [(12, 28), (14, 28), (8, 24), (5, 18), (2, 6), (18, 31)])
def test_shell_map_matches_reference_and_inverts(M, K):
    rng = np.random.default_rng(M)
    for R0 in [0, 1, (1 << K) - 1] + list(rng.integers(0, 1 << K, 40)):
        ring = N.v34_shell_map(int(R0), M)
        assert ring == list(shell_map(int(R0), M))
        assert N.v34_shell_unmap(ring, M) == R0


@pytest.mark.parametrize("rate,sidx,b,K,M,L,swp", [
    (28800, 4, 72, 28, 12, 768, 0xFFFF), (26400, 4, 66, 30, 14, 448, 0xFFFF),
    (24000, 4, 60, 24, 8, 256, 0xFFFF), (9600, 4, 24, 12, 3, 12, 0xFFFF),
    (4800, 4, 12, 0, 1, 4, 0xFFFF), (33600, 5, 79, 27, 11, 1408, 0x14A5),
    (28800, 3, 77, 25, 9, 1152, 0x3DEF), (21600, 3, 58, 30, 14, 224, 0x2D6B)])
def test_parameters_match_tables_8_and_10(rate, sidx, b, K, M, L, swp):
    p = N.V34Rx(rate, sidx).params()
    assert (p["b"], p["K"], p["M"], p["L"], p["swp"]) == (b, K, M, L, swp)


# ------------------------------------------------------------------ end to end
@pytest.mark.parametrize("rate,sidx", [(28800, 4), (24000, 4), (14400, 4), (9600, 4), (4800, 4),
                                       (33600, 5), (31200, 5), (31200, 4), (21600, 3), (26400, 3)])
def test_decodes_reference_encoder_noiseless(rate, sidx):
    rx, p, data, pts = encode(rate, sidx, 160)
    rx.run(pts / p["g"])
    out = rx.bits()
    assert len(out) > len(data) // 2
    assert np.array_equal(out, data[:len(out)])


def test_trellis_corrects_errors_hard_decisions_would_make():
    rate, sidx = 28800, 4
    rx, p, data, pts = encode(rate, sidx, 700, seed=3)
    rng = np.random.default_rng(7)
    snr_db = 31.5                     # 768 points: ~2 % symbol errors without the code
    sigma = np.sqrt(p["e_avg"] / 10 ** (snr_db / 10) / 2)
    noisy = pts + sigma * (rng.standard_normal(len(pts)) + 1j * rng.standard_normal(len(pts)))
    hard = np.array([complex(2 * np.floor(z.real / 2) + 1, 2 * np.floor(z.imag / 2) + 1) for z in noisy])
    assert np.mean(hard != pts) > 0.01
    rx.run(noisy / p["g"])
    out = rx.bits()
    assert np.mean(out != data[:len(out)]) < 1e-4    # the 16-state code removes them


def test_viterbi_decides_early_where_survivors_merge():
    """Latency: decisions leave where all 16 survivors meet (~4 4D symbols = 2.5 ms at 3200 baud on a
    clean line), not after the full V34RX_TB traceback (24 = 15 ms), and still decode cleanly."""
    import ctypes
    N.lib.sv_v34rx_delay.restype = ctypes.c_double
    N.lib.sv_v34rx_delay.argtypes = [ctypes.c_void_p]
    rx, p, data, pts = encode(31200, 4, 300, seed=4)
    rng = np.random.default_rng(2)
    sigma = np.sqrt(p["e_avg"] / 10 ** (36 / 10) / 2)
    rx.run((pts + sigma * (rng.standard_normal(len(pts)) + 1j * rng.standard_normal(len(pts)))) / p["g"])
    out = rx.bits()
    assert np.array_equal(out, data[:len(out)])
    assert len(out) >= len(data) - 31200 * 0.005      # held back: merge + one mapping frame (was 17.5 ms)
    assert 3.9 < N.lib.sv_v34rx_delay(rx.h) < 4.6


def test_bit_inversions_are_required():
    """With V0 removed from the encoder the Viterbi path metric is worse at every inversion, so a
    noiseless stream with wrong inversions decodes with errors: the inversion pattern is exercised."""
    rx, p, data, pts = encode(28800, 4, 200)
    saved = INV7[:]
    try:
        INV7[:] = [0] * 14
        rx2, p2, data2, pts2 = encode(28800, 4, 200)
    finally:
        INV7[:] = saved
    rx2.run(pts2 / p2["g"])
    out = rx2.bits()
    assert np.mean(out != data2[:len(out)]) > 0.01


# ------------------------------------------------------------------ real call
REC = Path(__file__).resolve().parents[1] / "recordings"
REC10 = REC / "10-dreamcast-clean-connect-36k"
V90_MENU = dict(modn=(1, 2), has_pcm=1, pcm_digital=1, has_access=1, acc_digital=1)


def replay_upstream(name, down_max=0, max_pwr=0, up_max=12):
    """Replay a recorded call through the Session (echo canceller fed with the recorded transmit
    signal) and return the async characters decoded from the analogue modem's upstream data."""
    rx = wavio.read(REC / name / "line-rx.wav")
    tx = wavio.read(REC / name / "softv90-tx.wav")
    idx = np.nonzero(tx)[0]
    seg = tx[idx[0]:idx[0] + 800]
    if np.sum(np.diff(np.signbit(seg)) != 0) * 10 > 3000:       # ANSam first (Lenovo calls)
        first = idx[0]
    else:                                                        # dial tone, silence, ANSam
        first = idx[np.nonzero(np.diff(idx) > 4000)[0][0] + 1]
    s = N.Session(True, N.menu(modn=N.items(*V90_MENU["modn"]), has_pcm=1, pcm_digital=1, has_access=1,
                               acc_digital=1), d0=dict(tx_pwr=3, max_pwr=max_pwr))
    s.set_down_max(down_max)
    s.set_up_max(up_max)                  # recordings 10-19 were made with the old fixed 28 800 offer
    chars = b""
    for i in range(first - 1601, len(rx) - 80, 80):
        s.process_ref(rx[i:i + 80], tx[i:i + 80])
        if s.info()["stage"] == 4:
            chars += s.p4().read()
    return chars, s.p4().up_info()


def ppp_frames(by):
    out, cur, esc = [], None, False
    for c in by:
        if c == 0x7E:
            if cur is not None and len(cur) >= 4:
                out.append(bytes(cur))
            cur, esc = bytearray(), False
        elif cur is not None:
            if c == 0x7D:
                esc = True
                continue
            cur.append(c ^ 0x20 if esc else c)
            esc = False
    return out


def fcs_ok(f):
    v = 0xFFFF
    for c in f:
        v ^= c
        for _ in range(8):
            v = (v >> 1) ^ 0x8408 if v & 1 else v >> 1
    return v == 0xF0B8


@pytest.mark.skipif(not REC10.exists(), reason="recording not present")
def test_real_dreamcast_upstream_ppp():
    """recordings/10: the Dreamcast sends V.42 ODP, then PPP LCP Configure-Requests at 28 800 bit/s."""
    chars, up = replay_upstream("10-dreamcast-clean-connect-36k", down_max=40000)
    assert up["rate"] == 28800 and up["bad_frames"] == 0 and up["snr"] > 30
    frames = ppp_frames(chars)
    good = [f for f in frames if fcs_ok(f)]
    assert len(good) >= 25 and len(frames) - len(good) <= 1   # (the first may start inside ODP)
    for f in good:     # LCP Configure-Request: ACCM 0, PFC, ACFC, magic number
        assert f[:5] == b"\xff\x03\xc0\x21\x01" and f[6:8] == b"\x00\x14"
        assert f[8:14] == b"\x02\x06\x00\x00\x00\x00" and f[14:18] == b"\x07\x02\x08\x02"
    ids = [f[5] for f in good]
    assert all((b - a) & 0xFF == 1 for a, b in zip(ids, ids[1:]))     # retransmissions count up


# Offset 7.75 dB (2026-12-05): since the phase 3 / 4 carrier loop the MP SNR reads 0-2 dB above the
# data-mode SNR (it read below before, which the old 7 dB offset was calibrated on); 8.5 was too cautious.
@pytest.mark.parametrize("snr, sym, drn", [
    (36.0, 3200.0, 12),    # Lenovo through the SPA112 ATA: MP 34.8-36.3, data 33.5-35.5 -> 28 800
    (34.8, 3200.0, 12),    # ... from MP 34.75: 28 800 (data ~34, runs clean)
    (34.6, 3200.0, 11),    # ... just under: 26 400
    (36.9, 3200.0, 12),    # ... 31 200 needs MP 37.0
    (37.2, 3200.0, 13),    # 31 200 (mu-law limit of the ATA line)
    (38.5, 3200.0, 13),    # 31 200
    (44.8, 3200.0, 14),    # Lenovo via the Apple modem: MP 44.8, data 39.6 (p4d caps 14 -> 13 at 3200 baud)
    (31.4, 3200.0, 10),
    (36.5, 3429.0, 13),
    (0.0, 3200.0, 14),     # no measurement: no cap
])
def test_upstream_rate_from_receive_snr(snr, sym, drn):
    lib = N.lib
    lib.sv_p4d_snr_rate.argtypes = [ctypes.c_double, ctypes.c_double]
    assert lib.sv_p4d_snr_rate(ctypes.c_double(snr), ctypes.c_double(sym)) == drn


# ------------------------------------------------------------------ the other two codes
@pytest.mark.parametrize("trellis", [32, 64])
@pytest.mark.parametrize("rate,sidx", [(31200, 4), (33600, 5), (4800, 4), (21600, 3)])
def test_decodes_32_and_64_states(trellis, rate, sidx):
    tx = N.V34Tx(rate, sidx, trellis=trellis)
    data = np.random.default_rng(11).integers(0, 2, 160 * 80).astype(np.uint8)
    sym, n = tx.frames(data, 160)
    p = tx.params()
    rng = np.random.default_rng(5)
    sigma = np.sqrt(p["e_avg"] / 10 ** (37 / 10) / 2)
    rx = N.V34Rx(rate, sidx, trellis=trellis)
    rx.run((sym + sigma * (rng.standard_normal(len(sym)) + 1j * rng.standard_normal(len(sym)))) / p["g"])
    out = rx.bits()
    assert len(out) > n * 0.6
    assert np.array_equal(out[23:], data[23:len(out)])
