# SPDX-License-Identifier: MPL-2.0
"""V.34 primary-channel data transmitter (clause 9), for SoftV90 as a V.34 answer modem:
- 16-state / no precoding: identical to the independent Python encoder of test_v34rx, and decoded by
  the real-call-proven receiver v34rx at every rate and symbol rate (and with expanded shaping);
- the convolutional codes of Figures 10-12 have the free distances of Wei's 4D codes (4 / 4 / 5 in
  Z^4 units), which checks that the figures were read correctly;
- precoding (9.6.2), the modulo encoder C0 and all three trellis codes: an exact inverse (receiver-side
  reconstruction of y, c and u) gives the data back, and filtering x with 1 + sum h(p) z^-p gives y.
"""
import heapq
import itertools

import numpy as np
import pytest

from sim import native as N
from test_v34rx import Q, T13, INV7, INV8, V34Enc, rot_cw, subset

# rates each symbol rate supports (V.34 Table 10 rows with whole multiples of 2400)
RATES = {0: range(2400, 21601, 2400), 1: range(4800, 26401, 2400), 2: range(4800, 26401, 2400),
         3: range(4800, 28801, 2400), 4: range(4800, 31201, 2400), 5: range(4800, 33601, 2400)}
CASES = [(r, s) for s, rr in RATES.items() for r in rr]


def tx_bits(rate, sidx, nframes, seed=1, **kw):
    tx = N.V34Tx(rate, sidx, **kw)
    rng = np.random.default_rng(seed)
    data = rng.integers(0, 2, nframes * 80).astype(np.uint8)
    sym, n = tx.frames(data, nframes)
    return tx, data[:n], sym


# ------------------------------------------------------------------ 16-state, no precoding
@pytest.mark.parametrize("rate,sidx", [(28800, 4), (33600, 5), (9600, 4), (4800, 4), (21600, 3), (26400, 1)])
def test_matches_python_reference_encoder(rate, sidx):
    tx = N.V34Tx(rate, sidx)
    enc = V34Enc(N.V34Rx(rate, sidx).params())
    rng = np.random.default_rng(7)
    for _ in range(60):
        d = rng.integers(0, 2, enc.frame_bits()).astype(np.uint8)
        ref = enc.frame(d)
        sym, n = tx.frames(d, 1)
        assert n == len(d)
        assert [complex(*p) for p in ref] == list(sym)


@pytest.mark.parametrize("rate,sidx", CASES)
def test_v34rx_decodes_every_rate(rate, sidx):
    tx, data, sym = tx_bits(rate, sidx, 120)
    p = tx.params()
    rx = N.V34Rx(rate, sidx)
    assert rx.params()["b"] == p["b"] and rx.params()["M"] == p["M"]
    rx.run(sym / p["g"])
    out = rx.bits()
    assert len(out) > len(data) * 0.7
    assert np.array_equal(out[23:], data[23:len(out)])         # descrambler: 23 bits to sync


def test_parameters_expanded_shaping_match_table_10():
    for rate, sidx, M, L in [(28800, 4, 14, 896), (33600, 5, 13, 1664), (31200, 4, 12, 1536),
                             (9600, 4, 4, 16), (4800, 4, 1, 4), (21600, 3, 17, 272)]:
        p = N.V34Tx(rate, sidx, expanded=True).params()
        assert (p["M"], p["L"]) == (M, L), (rate, sidx)


def test_w_follows_b():
    assert N.V34Tx(31200, 4).params()["w"] == 2            # b = 78
    assert N.V34Tx(19200, 4).params()["w"] == 1            # b = 48


# ------------------------------------------------------------------ convolutional codes
def _subset_dist():
    """squared distance between 2D subsets of Figure 9, Z^2 units (odd grid / 2); 0 for the same subset"""
    pts = [(x, y) for x in range(-15, 16, 2) for y in range(-15, 16, 2)]
    D = np.full((8, 8), 1e9)
    for (x, y) in pts:
        a = subset(x, y)
        for (u, v) in pts:
            b = subset(u, v)
            d = ((x - u) ** 2 + (y - v) ** 2) / 4
            if a == b:
                d = 0
            D[a, b] = min(D[a, b], d)
    return D


def free_distance(trellis):
    """min squared distance (Z^4 units) between two code sequences that differ somewhere: Dijkstra
    over state pairs (the 64-state code is non-linear, so all start states are tried)."""
    D = _subset_dist()
    pairs = {}                                            # 5-bit label Y4..Y0 -> the two subset pairs
    for a in range(8):
        for b in range(8):
            pairs.setdefault((T13[a][b] << 1) | ((a ^ b) & 1), []).append((a, b))
    L = np.full((32, 32), 1e9)
    for A, pa in pairs.items():
        for B, pb in pairs.items():
            L[A, B] = min(D[a0, b0] + D[a1, b1] for a0, a1 in pa for b0, b1 in pb)
    intra = min(D[pa[0][0], pa[1][0]] + D[pa[0][1], pa[1][1]] for pa in pairs.values())
    best = min(intra, 8.0)                                # same 4D subset, other point (2D intra = 8)
    ns = trellis
    nxt = [[N.v34_conv_next(trellis, s, y) for y in range(16)] for s in range(ns)]
    lab = [[(y << 1) | N.v34_conv_y0(trellis, s) for y in range(16)] for s in range(ns)]
    dist, heap = {}, []
    for s in range(ns):
        for ya, yb in itertools.permutations(range(16), 2):
            c = L[lab[s][ya], lab[s][yb]]
            na, nb = nxt[s][ya], nxt[s][yb]
            if na == nb:
                best = min(best, c)
            elif c < dist.get((na, nb), 1e9):
                dist[(na, nb)] = c
                heapq.heappush(heap, (c, na, nb))
    while heap:
        c, a, b = heapq.heappop(heap)
        if c >= best:
            break
        if c > dist.get((a, b), 1e9):
            continue
        for ya in range(16):
            for yb in range(16):
                cc = c + L[lab[a][ya], lab[b][yb]]
                na, nb = nxt[a][ya], nxt[b][yb]
                if na == nb:
                    best = min(best, cc)
                elif cc < dist.get((na, nb), 1e9) and cc < best:
                    dist[(na, nb)] = cc
                    heapq.heappush(heap, (cc, na, nb))
    return best


@pytest.mark.parametrize("trellis,d2", [(16, 4), (32, 4), (64, 5)])
def test_trellis_free_distance_matches_wei_codes(trellis, d2):
    assert free_distance(trellis) == d2


def test_16_state_matches_v34rx_trellis():
    for s in range(16):
        Y0, s1, s2, s3 = (s >> 3) & 1, s & 1, (s >> 1) & 1, (s >> 2) & 1
        assert N.v34_conv_y0(16, s) == Y0
        for y in range(16):
            Y1, Y2 = y & 1, (y >> 1) & 1
            assert N.v34_conv_next(16, s, y) == Y0 | ((s1 ^ Y2 ^ Y0) << 1) | ((s2 ^ Y2) << 2) | ((s3 ^ Y1) << 3)


# ------------------------------------------------------------------ precoder + exact inverse
def _rnd(v, step):
    """nearest multiple of 2^step, ties to the smaller magnitude (integers in fixed point)"""
    S = 1 << step
    a = -v if v < 0 else v
    r = ((a + S // 2 - 1) >> step) << step
    return -r if v < 0 else r


def rot_class(x, y):
    return next(r for r in range(4) if rot_cw((x, y), -r & 3)[0] % 4 == 1 and rot_cw((x, y), -r & 3)[1] % 4 == 1)


QL = {q: i for i, q in enumerate(Q)}


def exact_decode(sym, p, h, trellis):
    """Receiver side of 9.6 without noise: rebuild p(n), c(n) from past x, y = x + p, u = y - c, then
    undo mapper, trellis (U0 = Y0 ^ C0 ^ V0), differential encoder, shell mapper and the GPA scrambler."""
    hq = [(h[2 * k], h[2 * k + 1]) for k in range(3)]
    w, P, K, M, q = p["w"], p["P"], p["K"], p["M"], p["q"]
    inv = INV7 if p["J"] == 7 else INV8
    xh = [(0, 0)] * 3
    out, us, cs, ys = [], [], [], []
    for z in sym:
        X = (int(round(z.real * 128)), int(round(z.imag * 128)))
        qr = sum(xh[k][0] * hq[k][0] - xh[k][1] * hq[k][1] for k in range(3))
        qi = sum(xh[k][0] * hq[k][1] + xh[k][1] * hq[k][0] for k in range(3))
        pr, pi = _rnd(qr, 14) >> 14, _rnd(qi, 14) >> 14
        cr, ci = _rnd(pr, w + 7), _rnd(pi, w + 7)
        Y = (X[0] + pr, X[1] + pi)
        assert Y[0] % 128 == 0 and Y[1] % 128 == 0
        y = (Y[0] // 128, Y[1] // 128)
        ys.append(y); cs.append((cr // 256, ci // 256)); us.append((y[0] - cr // 128, y[1] - ci // 128))
        xh = [X] + xh[:2]
    st, zprev, sr = 0, 0, 0
    y0 = lambda s: N.v34_conv_y0(trellis, s)
    nfr = len(sym) // 8
    for i in range(nfr):
        hi = (p["swp"] >> (P - 1 - i % P)) & 1
        I1, I2, I3, Qa, Qb, ring = [], [], [], [], [], []
        for j in range(4):
            m = 4 * i + j
            u0, u1 = us[8 * i + 2 * j], us[8 * i + 2 * j + 1]
            c0, c1 = cs[8 * i + 2 * j], cs[8 * i + 2 * j + 1]
            C0 = ((c0[0] + c0[1]) ^ (c1[0] + c1[1])) & 1
            V0 = inv[(m // (2 * P) + len(inv) - 2) % len(inv)] if m % (2 * P) == 0 else 0
            U0 = y0(st) ^ C0 ^ V0
            Z = rot_class(*u0)
            d = (rot_class(*u1) - Z - U0) & 3
            assert d in (0, 2)
            I1.append(d >> 1)
            di = (Z - zprev) & 3
            zprev = Z
            I2.append(di & 1); I3.append(di >> 1)
            l0 = QL[rot_cw(u0, -Z & 3)]
            l1 = QL[rot_cw(u1, -(Z + d + U0) & 3)]
            Qa.append(l0 & ((1 << q) - 1)); Qb.append(l1 & ((1 << q) - 1))
            ring += [l0 >> q, l1 >> q]
            yy = T13[subset(*ys[2 * m])][subset(*ys[2 * m + 1])]
            st = N.v34_conv_next(trellis, st, yy)
        bits = []
        if K > 0:
            R0 = N.v34_shell_unmap(ring, M)
            bits += [(R0 >> k) & 1 for k in range(K if hi else K - 1)]
            for j in range(4):
                bits += [I1[j], I2[j], I3[j]] + [(Qa[j] >> k) & 1 for k in range(q)] + [(Qb[j] >> k) & 1 for k in range(q)]
        else:
            nb = p["b"] if hi else p["b"] - 1
            for j in range(4):
                bits += [I1[j], I2[j]] + ([I3[j]] if j < nb - 8 else [])
        for b in bits:                                   # GPA descrambler
            out.append(b ^ ((sr >> 4) & 1) ^ ((sr >> 22) & 1))
            sr = ((sr << 1) | b) & 0x7FFFFF
    return np.array(out, np.uint8), ys


H_TYPICAL = [int(v * 16384) for v in (0.62, -0.21, -0.18, 0.09, 0.05, -0.03)]


@pytest.mark.parametrize("trellis", [16, 32, 64])
@pytest.mark.parametrize("rate,sidx,expanded", [(28800, 4, False), (33600, 5, True), (31200, 4, False),
                                                (14400, 3, False), (9600, 4, True), (4800, 4, False)])
def test_exact_inverse_with_precoding(trellis, rate, sidx, expanded):
    tx, data, sym = tx_bits(rate, sidx, 100, seed=3, trellis=trellis, expanded=expanded, h=H_TYPICAL)
    p = tx.params()
    out, ys = exact_decode(sym, p, H_TYPICAL, trellis)
    assert np.array_equal(out, data[:len(out)])
    assert max(max(abs(a), abs(b)) for a, b in ys) <= 255
    # the channel the precoder was designed for undoes it: x * (1 + sum h(p) z^-p) = y (+ rounding)
    hc = [1.0] + [complex(H_TYPICAL[2 * k], H_TYPICAL[2 * k + 1]) / 16384 for k in range(3)]
    yy = np.convolve(sym, hc)[:len(sym)]
    err = np.abs(yy - np.array([complex(*y) for y in ys]))
    assert err.max() < 2.0 ** -7 * 1.01


@pytest.mark.parametrize("trellis", [32, 64])
def test_exact_inverse_no_precoding(trellis):
    tx, data, sym = tx_bits(26400, 4, 100, seed=5, trellis=trellis)
    out, ys = exact_decode(sym, tx.params(), [0] * 6, trellis)
    assert np.array_equal(out, data[:len(out)])
    assert all(complex(*y) == s for y, s in zip(ys, sym))   # no precoding: x = y = u


def test_nonlinear_encoder_expands_outer_points():
    _, _, lin = tx_bits(28800, 4, 40, seed=9)
    tx, _, nl = tx_bits(28800, 4, 40, seed=9, nonlin=True)
    e = tx.params()["e_avg"]
    z = 0.3125 * np.abs(lin) ** 2 / e
    assert np.allclose(nl, lin * (1 + z / 6 + z * z / 120), rtol=1e-6)


def rotation_invariant(trellis):
    """The code is transparent to 90-degree rotations (with the differential encoder): there is a
    state map f such that rotating both points of every branch from s gives a branch from f(s) to
    f(next). Rotating a point by 90 degrees maps subset labels with a fixed permutation."""
    rs = {}
    for x in range(-7, 8, 2):
        for y in range(-7, 8, 2):
            a, (u, v) = subset(x, y), rot_cw((x, y), 1)
            rs.setdefault(a, set()).add(subset(u, v))
    rs = {a: b.pop() for a, b in rs.items()}
    lab = lambda s0, s1: (T13[s0][s1] << 1) | ((s0 ^ s1) & 1)
    pair_of = {}
    for a in range(8):
        for b in range(8):
            pair_of.setdefault(lab(a, b), (a, b))
    rotl = {L: lab(rs[a], rs[b]) for L, (a, b) in pair_of.items()}
    ns = trellis
    for t0 in range(ns):
        f, todo, ok = {0: t0}, [0], True
        while todo and ok:
            s = todo.pop()
            for y in range(16):
                L = rotl[(y << 1) | N.v34_conv_y0(trellis, s)]
                if (L & 1) != N.v34_conv_y0(trellis, f[s]):
                    ok = False; break
                y2 = L >> 1
                a, b = N.v34_conv_next(trellis, s, y), N.v34_conv_next(trellis, f[s], y2)
                if a in f:
                    if f[a] != b:
                        ok = False; break
                else:
                    f[a] = b; todo.append(a)
        if ok and len(f) == ns:
            return True
    return False


@pytest.mark.parametrize("trellis", [16, 32, 64])
def test_trellis_codes_are_rotation_invariant(trellis):
    assert rotation_invariant(trellis)
