# SPDX-License-Identifier: MPL-2.0
"""V.42bis data compression: round trips through our encoder and decoder (all modes, escape cycling,
flushes, parameter corners), interoperability with spandsp's independent V.42bis codec in both
directions, the XID negotiation against the Lenovo's recorded XID, and LAPM + V.42bis back to back."""
import ctypes as C
import os
import random

import numpy as np
import pytest

from sim.native import V42, V42bisDecoder, V42bisEncoder
import test_v42 as T

R = random.Random(42)
WORDS = "the quick brown fox jumps over lazy dog dreamcast modem dial up planetweb html body".split()


def text(n):
    return " ".join(R.choice(WORDS) for _ in range(n)).encode()


HTML = b"".join(b'<tr><td class="c%d"><a href="/game/%d.html">Game %d</a></td></tr>\n' % (i % 7, i, i)
                for i in range(2500))
MIXED = text(2500) + os.urandom(6000) + text(2500) + bytes([0, 51, 102, 153, 204, 255]) * 400 + text(1500)
CORPUS = dict(text=text(12000), html=HTML, mixed=MIXED, random=os.urandom(40000),
              all256=bytes(range(256)) * 100, escapes=bytes([0, 51, 102, 153, 204, 255, 50]) * 2000)


def roundtrip(data, n2, n7, force, seed):
    e, d = V42bisEncoder(n2, n7, force), V42bisDecoder(n2, n7)
    r = random.Random(seed)
    coded, out, i = 0, bytearray(), 0
    while i < len(data):
        k = r.randrange(1, 2500)
        c = e.encode(data[i:i + k]) + (e.flush() if r.random() < 0.3 else b"")
        g = d.decode(c)
        assert g is not None, "C-ERROR"
        coded += len(c); out += g; i += k
    f = e.flush()
    coded += len(f); out += d.decode(f)
    return bytes(out), coded, e.info()


@pytest.mark.parametrize("name", list(CORPUS))
@pytest.mark.parametrize("n2,n7", [(512, 6), (512, 32), (2048, 32), (4096, 250)])
@pytest.mark.parametrize("force", [0, 1, 2])
def test_roundtrip(name, n2, n7, force):
    data = CORPUS[name]
    out, coded, info = roundtrip(data, n2, n7, force, seed=n2 + n7 + force)
    assert out == data
    if force == 0 and name == "random":
        assert coded <= len(data) * 1.01                            # the test keeps it transparent
    if force == 0 and name in ("text", "html"):
        assert len(data) / coded > 3.0


def test_mixed_data_switches_modes_both_ways():
    out, coded, info = roundtrip(MIXED, 512, 32, 0, seed=1)
    assert out == MIXED
    assert info["ecm"] >= 2 and info["etm"] >= 1


def test_decoder_reports_errors():
    d = V42bisDecoder(512, 6)
    assert d.decode(bytes([0, 7])) is None                          # escape + reserved command (5.8 d)
    d = V42bisDecoder(512, 6)
    assert d.decode(bytes([0, 0]) + bytes([0xFF, 0xFF, 0x01])) is None   # ECM, then codeword 511: empty entry


# ------------------------------------------------------------------ spandsp's codec
try:
    SP = C.CDLL("libspandsp.so.4")
except OSError:
    SP = None
if SP:
    PUT = C.CFUNCTYPE(None, C.c_void_p, C.POINTER(C.c_uint8), C.c_int)
    SP.v42bis_init.restype = C.c_void_p
    SP.v42bis_init.argtypes = [C.c_void_p, C.c_int, C.c_int, C.c_int, PUT, C.c_void_p, C.c_int, PUT, C.c_void_p, C.c_int]
    for f in ("v42bis_compress", "v42bis_decompress"):
        getattr(SP, f).argtypes = [C.c_void_p, C.c_char_p, C.c_int]
    for f in ("v42bis_compress_flush", "v42bis_decompress_flush", "v42bis_free"):
        getattr(SP, f).argtypes = [C.c_void_p]


class Spandsp:
    def __init__(self, n2, n7):
        self.eo, self.do = bytearray(), bytearray()
        self._e = PUT(lambda u, m, n: self.eo.extend(C.string_at(m, n)) if n > 0 else None)
        self._d = PUT(lambda u, m, n: self.do.extend(C.string_at(m, n)) if n > 0 else None)
        self.s = SP.v42bis_init(None, 3, n2, n7, self._e, None, 1024, self._d, None, 1024)

    def __del__(self):
        if getattr(self, "s", None): SP.v42bis_free(self.s)

    def encode(self, b):
        SP.v42bis_compress(self.s, b, len(b)); o = bytes(self.eo); self.eo.clear(); return o

    def flush(self):
        SP.v42bis_compress_flush(self.s); o = bytes(self.eo); self.eo.clear(); return o

    def decode(self, b):
        r = SP.v42bis_decompress(self.s, b, len(b)); o = bytes(self.do); self.do.clear()
        return o if r >= 0 else None

    def decode_flush(self):                                         # spandsp buffers decoded output
        SP.v42bis_decompress_flush(self.s); o = bytes(self.do); self.do.clear(); return o


@pytest.mark.skipif(SP is None, reason="libspandsp not installed")
@pytest.mark.parametrize("name", ["text", "html", "mixed", "escapes"])
@pytest.mark.parametrize("n2,n7", [(512, 6), (512, 32), (2048, 32)])
def test_interop_with_spandsp(name, n2, n7):
    data = CORPUS[name]
    r = random.Random(7)
    ours_e, sp_d = V42bisEncoder(n2, n7), Spandsp(n2, n7)            # ours -> spandsp
    sp_e, ours_d = Spandsp(n2, n7), V42bisDecoder(n2, n7)            # spandsp -> ours
    got1, got2 = bytearray(), bytearray()
    for i in range(0, len(data), 700):
        flush = r.random() < 0.3
        c1 = ours_e.encode(data[i:i + 700]) + (ours_e.flush() if flush else b"")
        c2 = sp_e.encode(data[i:i + 700]) + (sp_e.flush() if flush else b"")
        got1 += sp_d.decode(c1)
        g = ours_d.decode(c2)
        assert g is not None
        got2 += g
    got1 += sp_d.decode(ours_e.flush()) + sp_d.decode_flush()
    got2 += ours_d.decode(sp_e.flush())
    assert bytes(got1) == data
    assert bytes(got2) == data


# ------------------------------------------------------------------ negotiation and LAPM
def frames_from(tx):
    frames, ones, cur = [], 0, None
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
    return frames


LENOVO_XID = bytes.fromhex("03af8280001303038a89000502040006020400070 10f08010ff0000f000356343201010302020200030120"
                           "ff40035634344101004201034302020044020200450120460120470204004802 0400".replace(" ", ""))


def test_xid_accepts_the_lenovos_v42bis_request():
    import test_phase4 as P4
    a = V42(0, comp=True)
    a.set_time(0.0)
    flag = [0, 1, 1, 1, 1, 1, 1, 0]
    a.rx_bits(np.array(flag * 20 + P4.hdlc_bits(LENOVO_XID) + flag * 4, np.uint8))
    (r,) = frames_from(a.tx_bits(3000))
    # private parameters: "V42", P0 = 3 (both directions), P1 = 512 (the lower), P2 = 32
    assert b"\x00\x03V42\x01\x01\x03\x02\x02\x02\x00\x03\x01\x20" in r
    i = a.info()
    assert (i["comp_tx"], i["comp_rx"], i["n2"], i["n7"]) == (1, 1, 512, 32)


class Ours(T.Ours):
    def __init__(self, originator, **kw):
        self.v = V42(originator, **kw)


@pytest.mark.parametrize("ber", [0.0, 1e-5])
def test_lapm_with_compression(ber):
    o, a = Ours(1, comp=True, max_n2=512, max_n7=32), Ours(0, comp=True)
    gu, gd = T.link(o, a, 12.0, HTML, HTML, ber=ber, seed=4)
    assert gu == HTML and gd == HTML                                # 175 KB each way in < 12 s
    ai = a.info()
    assert (ai["comp_tx"], ai["comp_rx"]) == (1, 1)
    assert ai["bytes_out"] / ai["coded_out"] > 4


def test_no_compression_when_one_side_declines():
    o, a = Ours(1, comp=True), Ours(0, comp=False)
    data = text(3000)
    gu, gd = T.link(o, a, 8.0, data, data)
    assert gu == data and gd == data
    assert (a.info()["comp_tx"], o.info()["comp_tx"]) == (0, 0)


REC23 = os.path.join(os.path.dirname(__file__), "..", "recordings", "23-dreamcast-v42bis-browsing")


@pytest.mark.skipif(not os.path.isdir(REC23), reason="recording 23 not present")
def test_dreamcast_recording_23_decodes_like_the_live_call():
    """The first Dreamcast call with V.42 + V.42bis (7 min browsing): replayed in monitor mode, the
    upstream must decode to exactly what the live call delivered to pppd."""
    import sys
    sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", "src", "hw"))
    import line as L
    got = bytearray()
    eng = L.LineEngine(L.ReplayLine(REC23), L.LineConfig(v42bis=True, v42_monitor=True), 900,
                       on_upstream=lambda e, d: got.extend(d), record=False)
    eng.run()
    v = eng.link.sess.v42_info()
    assert (v["n401_rx"], v["n2"], v["n7"]) == (256, 1024, 32)
    assert (v["frames_ok"], v["frames_bad"], v["i_rx"]) == (8157, 0, 3589)
    assert (len(got), v["coded_in"]) == (170909, 96775)
