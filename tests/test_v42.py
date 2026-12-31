# SPDX-License-Identifier: MPL-2.0
"""V.42 (LAPM) error correction: two of our entities back to back over delayed bit pipes at the real
rates (31 200 up, 52 000 down), with bit errors; the async fallback for a client that sends no ODP;
and interoperability with spandsp's independent V.42 (both roles), when libspandsp is installed."""
import collections
import ctypes as C
import os

import numpy as np
import pytest

from sim.native import V42

UP, DOWN, DT = 31200, 52000, 0.01


class Pipe:
    """Bits in, bits out after `delay` s, with independent bit errors at `ber`."""
    def __init__(self, delay, ber, rng):
        self.q, self.delay, self.ber, self.rng = collections.deque(), delay, ber, rng

    def put(self, t, bits):
        if self.ber:
            bits = bits ^ (self.rng.random(len(bits)) < self.ber).astype(np.uint8)
        self.q.append((t + self.delay, bits))

    def get(self, t):
        while self.q and self.q[0][0] <= t:
            yield self.q.popleft()[1]


def link(orig, ans, secs, data_up=b"", data_down=b"", ber=0.0, delay=0.15, seed=1):
    """orig / ans: objects with set_time, tx_bits, rx_bits, write, read, phase()."""
    rng = np.random.default_rng(seed)
    p_up, p_dn = Pipe(delay, ber, rng), Pipe(delay, ber, rng)
    got_up, got_dn, su, sd, t = bytearray(), bytearray(), 0, 0, 0.0
    while t < secs:
        orig.set_time(t); ans.set_time(t)
        if orig.phase() == "data" and su < len(data_up): su += orig.write(data_up[su:su + 4096])
        if ans.phase() == "data" and sd < len(data_down): sd += ans.write(data_down[sd:sd + 4096])
        p_up.put(t, orig.tx_bits(int(UP * DT)))
        p_dn.put(t, ans.tx_bits(int(DOWN * DT)))
        for b in p_up.get(t): ans.rx_bits(b)
        for b in p_dn.get(t): orig.rx_bits(b)
        got_up += ans.read(); got_dn += orig.read()
        t += DT
    return bytes(got_up), bytes(got_dn)


class Ours:
    def __init__(self, originator): self.v = V42(originator)
    def __getattr__(self, k): return getattr(self.v, k)
    def phase(self): return self.v.info()["phase"]


def test_clean_link_negotiates_and_beats_async():
    up, dn = os.urandom(60000), os.urandom(120000)
    o, a = Ours(1), Ours(0)
    gu, gd = link(o, a, 20.0, up, dn)
    assert (o.phase(), a.phase()) == ("data", "data")
    ai = a.info()
    assert (ai["n401_tx"], ai["n401_rx"], ai["k_tx"]) == (256, 256, 15)      # originator asked for 256
    assert gu[:len(up)] == up[:len(gu)] and dn.startswith(gd)
    assert len(gu) == len(up)
    # 8 bits per byte instead of async's 10: downstream must beat 5.2 kB/s over the ~19 s of data
    assert len(gd) / 19.0 > 5600
    assert ai["frames_bad"] == 0 and ai["i_retx"] == 0


@pytest.mark.parametrize("ber,seed", [(1e-5, 1), (1e-5, 2), (1e-4, 3)])
def test_errors_are_corrected_never_corrupted(ber, seed):
    up, dn = os.urandom(40000), os.urandom(40000)
    o, a = Ours(1), Ours(0)
    gu, gd = link(o, a, 30.0, up, dn, ber=ber, seed=seed)
    assert up.startswith(gu) and dn.startswith(gd)                  # late is fine, wrong is not
    assert a.info()["frames_bad"] > 0                               # errors really happened
    if ber <= 1e-5:
        assert gu == up and gd == dn


def test_fallback_to_async_without_odp():
    a = V42(0)
    ppp = bytes([0x7E, 0xFF, 0x7D, 0x23, 0xC0, 0x21, 0x7E]) * 4
    bits = np.array([b for c in ppp for b in [0] + [(c >> i) & 1 for i in range(8)] + [1]], np.uint8)
    a.write(b"from pppd")
    back, t = [], 0.0
    for step in range(250):
        a.set_time(t)
        a.rx_bits(bits if step == 10 else np.ones(312, np.uint8))
        back.append(a.tx_bits(520))
        t += DT
    assert a.info()["phase"] == "async"
    assert a.read() == ppp                                          # kept from the detection phase
    out, b, i = bytearray(), np.concatenate(back), 0
    while i < len(b) - 9:
        if b[i] == 0:
            out.append(sum(int(b[i + 1 + j]) << j for j in range(8))); i += 10
        else:
            i += 1
    assert bytes(out) == b"from pppd"


def _chars(cs, marks=0):
    return [b for c in cs for b in [0] + [(c >> i) & 1 for i in range(8)] + [1] + [1] * marks]


def test_dreamcast_back_to_back_dc1s_keep_the_adp_coming():
    """2026-12-29 00:20: 0.85 s of ODP, then DC1s with no marks between them for 0.34 s, cut in mid-character.
    We took those for data and went async in the middle of them. (No PPP follows here: the end is the timeout.)"""
    a = V42(0)
    stream = [1] * 400 + _chars([0x11, 0x91], 9) * 700 + [0, 1, 0] + _chars([0x11, 0x91]) * 500
    t, i, n = 0.0, 0, 312
    while i < len(stream):
        a.set_time(t); a.rx_bits(np.array(stream[i:i + n], np.uint8)); a.tx_bits(520); i += n; t += DT
    assert a.info()["phase"] == "detect"
    a.rx_bits(np.array([1] * 300 + _chars([0x7E, 0xFF, 0x7D, 0x23, 0xC0]), np.uint8))     # PPP: at once
    assert a.info()["phase"] == "async"
    assert a.read().endswith(bytes([0x7E, 0xFF, 0x7D, 0x23, 0xC0]))


def test_late_originator_still_gets_lapm():
    """an ODP that starts long after our detection time ran out"""
    o, a = Ours(1), Ours(0)
    t = 0.0
    while t < 6.0:
        a.set_time(t); a.rx_bits(np.ones(312, np.uint8)); a.tx_bits(520); t += DT
    assert a.phase() == "async"
    for _ in range(300):
        o.set_time(t); a.set_time(t)
        a.rx_bits(o.tx_bits(312)); o.rx_bits(a.tx_bits(520)); t += DT
    assert (o.phase(), a.phase()) == ("data", "data")


def test_disconnect_reaches_peer():
    o, a = Ours(1), Ours(0)
    link(o, a, 2.0)
    assert a.phase() == "data"
    a.disconnect()
    link(o, a, 1.0)
    assert o.info()["released"] == "DISC received"


# ------------------------------------------------------------------ spandsp (independent implementation)
try:
    SP = C.CDLL("libspandsp.so.4")
except OSError:
    SP = None

if SP:
    GET = C.CFUNCTYPE(C.c_int, C.c_void_p, C.POINTER(C.c_uint8), C.c_int)
    PUT = C.CFUNCTYPE(None, C.c_void_p, C.POINTER(C.c_uint8), C.c_int)
    SP.v42_init.restype = C.c_void_p
    SP.v42_init.argtypes = [C.c_void_p, C.c_bool, C.c_bool, GET, PUT, C.c_void_p]
    SP.v42_restart.argtypes = [C.c_void_p]
    SP.v42_tx_bit.argtypes = [C.c_void_p]
    SP.v42_rx_bit.argtypes = [C.c_void_p, C.c_int]
    SP.v42_free.argtypes = [C.c_void_p]
    STAT = C.CFUNCTYPE(None, C.c_void_p, C.c_int)
    SP.v42_set_status_callback.argtypes = [C.c_void_p, STAT, C.c_void_p]


class Spandsp:
    """spandsp's V.42 behind the same interface; it has no 'data' phase query, so it is always
    willing to take data (its iframe_get pulls from `pending`)."""
    def __init__(self, calling):
        self.pending, self.got = bytearray(), bytearray()
        self._get, self._put, self._st = GET(self._g), PUT(self._p), STAT(lambda *_: None)
        self.s = SP.v42_init(None, calling, True, self._get, self._put, None)
        SP.v42_set_status_callback(self.s, self._st, None)   # else status changes arrive as 'data'
        SP.v42_restart(self.s)

    def _g(self, _, msg, maxlen):
        n = min(maxlen, len(self.pending), 128)
        if n <= 0: return 0
        C.memmove(msg, bytes(self.pending[:n]), n); del self.pending[:n]
        return n

    def _p(self, _, msg, n):
        if n > 0: self.got += C.string_at(msg, n)

    def __del__(self):
        if getattr(self, "s", None): SP.v42_free(self.s)

    def set_time(self, t): pass                                     # spandsp counts transmitted bits
    def phase(self): return "data"
    def tx_bits(self, n): return np.array([SP.v42_tx_bit(self.s) for _ in range(n)], np.uint8)
    def rx_bits(self, bits):
        for b in bits: SP.v42_rx_bit(self.s, int(b))
    def write(self, data): self.pending += data; return len(data)
    def read(self):
        g = bytes(self.got); self.got.clear(); return g


@pytest.mark.skipif(SP is None, reason="libspandsp not installed")
@pytest.mark.parametrize("we_originate", [False, True])
@pytest.mark.parametrize("ber", [0.0, 1e-5])
def test_interop_with_spandsp(we_originate, ber):
    n = 20000
    d_us, d_them = os.urandom(n), os.urandom(n)
    us = Ours(1 if we_originate else 0)
    them = Spandsp(not we_originate)
    them.write(d_them)
    orig, ans = (us, them) if we_originate else (them, us)
    data_up, data_down = (d_us, b"") if we_originate else (b"", d_us)
    gu, gd = link(orig, ans, 15.0, data_up, data_down, ber=ber, delay=0.1, seed=7)
    got_us, got_them = (gd, gu) if we_originate else (gu, gd)
    assert us.phase() == "data"
    assert got_us == d_them                                         # spandsp -> us
    assert got_them == d_us                                         # us -> spandsp


def test_xid_reply_to_a_real_modem():
    """The Lenovo's (Conexant) XID command, as recorded on 2026-11-28; our response must use the
    parameter set ID "V42" in ASCII (the octets printed in V.42 12.2.2 are wrong), decline V.42bis
    and keep N401 / k."""
    X = bytes.fromhex("03af8280001303038a89000502040006020400070 10f08010ff0000f00035634320101030202020003"
                      "0120ff4003563434410100420103430202004402020045012046012047020400480204 00".replace(" ", ""))
    def fcs(f):
        v = 0xFFFF
        for c in f:
            v ^= c
            for _ in range(8): v = (v >> 1) ^ 0x8408 if v & 1 else v >> 1
        return v
    def bits(f):
        c = (~fcs(f)) & 0xFFFF
        out, ones = [], 0
        for byte in f + bytes([c & 0xFF, c >> 8]):
            for i in range(8):
                b = (byte >> i) & 1; out.append(b); ones = ones + 1 if b else 0
                if ones == 5: out.append(0); ones = 0
        return out
    flag = [0, 1, 1, 1, 1, 1, 1, 0]
    a = V42(0); a.set_time(0.0)
    a.rx_bits(np.array(flag * 20 + bits(X) + flag * 4, np.uint8))
    tx, ones, cur, frames = a.tx_bits(3000), 0, None, []
    for b in tx:
        if b:
            ones += 1
            if ones >= 7: cur = None; continue
        else:
            if ones == 6:
                if cur and len(cur) > 7:
                    bb = cur[:-7]
                    frames.append(bytes(sum(bb[i * 8 + j] << j for j in range(8)) for i in range(len(bb) // 8)))
                cur, ones = [], 0; continue
            if ones == 5: ones = 0; continue
            ones = 0
        if cur is not None: cur.append(int(b))
    assert len(frames) == 1 and fcs(frames[0]) == 0xF0B8
    r = frames[0][:-2]
    assert r[:3] == bytes([0x03, 0xAF, 0x82])                       # answerer response, XID, general FI
    assert bytes([3, 3, 0x8A, 0x89, 0x00, 5]) in r                  # optional functions: 3 octets, as asked
    assert b"\x00\x03V42\x01\x01\x00" in r                       # parameter set "V42", P0 = 0
    assert bytes([5, 2, 4, 0, 6, 2, 4, 0, 7, 1, 15, 8, 1, 15]) in r  # N401 128 / 128 (bits), k 15 / 15
