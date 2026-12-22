# SPDX-License-Identifier: MPL-2.0
"""V.90 phase 4 (digital side): CP / MP sequences, the 5.4 PCM encoder, and the Ri .. B1d exchange."""
from pathlib import Path

import numpy as np
import pytest

from sim import native as N, wavio
from sim.channel import ChannelConfig
from sim.harness import run_duplex
from p4sim import AnalogSim4, FrameDecoder, default_cp, default_cpt
from test_phase3 import make_dil

REC8 = Path(__file__).resolve().parents[1] / "recordings/8-dreamcast-phase3-complete/line-rx.wav"
# The Dreamcast's CPt from recordings/8 (290 bits, bit 0 first, LSB-first bytes)
DC_CPT = "ffff9180f0ff0300020800000000000000000000000000004000000002202000000072f901"


def dc_cpt_bits():
    return np.unpackbits(np.frombuffer(bytes.fromhex(DC_CPT), np.uint8), bitorder="little")[:290]


def gpc_scrambled_ones(n):
    sr, out = 0, []
    for _ in range(n):
        b = (1 ^ (sr >> 17) ^ (sr >> 22)) & 1
        sr = ((sr << 1) | b) & 0x7FFFFF
        out.append(b)
    return np.array(out, np.uint8)


# ------------------------------------------------------------------ CP
def test_real_dreamcast_cpt():
    bits = dc_cpt_bits()
    r, c = N.cp_parse(bits)
    assert r == 289
    assert (c["is_cp"], c["drn"], c["sr"], c["ld"], c["ack"], c["alaw"]) == (0, 9, 1, 1, 0, 0)
    assert c["rates"] == 0x1FFF and c["rms"] == 8192                  # all upstream rates; RMS ratio 1.0
    assert (c["a1"], c["a2"], c["b1"], c["b2"]) == (64, 0, 0, 0)        # a1 = 1.0: spectral null at DC
    assert c["cidx"] == [0] * 6 and c["consts"] == [[58, 83, 95, 102]]
    assert np.array_equal(N.cp_pack(c)[:289], bits[:289])
    assert N.cp_parse(bits[:200])[0] == 0
    bad = bits.copy(); bad[150] ^= 1
    assert N.cp_parse(bad)[0] == -1


@pytest.mark.parametrize("codec_diff", [0, 1])
def test_cp_roundtrip_multi_constellation(codec_diff):
    c = default_cp(sr=2, ld=3)
    c.update(ack=1, codec_diff=codec_diff, a1=-37, b2=90, alaw=1, silence=1)
    if codec_diff:
        c["consts"] = c["consts"] + [[u - 1 for u in k] for k in c["consts"]]
    bits = N.cp_pack(c)
    g = 136 * (c["nconst"] - 1)
    assert len(bits) == 292 + (2 * g + 136 if codec_diff else g)
    r, out = N.cp_parse(bits)
    assert r == len(bits) - 3
    for k in ("is_cp", "drn", "sr", "ld", "ack", "alaw", "silence", "a1", "b2", "cidx", "consts", "codec_diff"):
        assert out[k] == c[k], k


@pytest.mark.parametrize("typ", [0, 1])
def test_mp_roundtrip_and_padding(typ):
    m = dict(type=typ, drn=12, trellis=1, nonlin=1, shaping=1, ack=1, rates=0x7FF,
             h=[1, -2 & 0xFFFF, 300, 4, 5, 0xFFFF] if typ else [0] * 6)
    for D in (0, 17, 30):
        bits = N.mp_pack(m, D)
        base = 188 if typ else 86
        assert len(bits) == (base if D == 0 else -(-base // D) * D)
        r, out = N.mp_parse(bits)
        assert r == base - 1 and out == m


# ------------------------------------------------------------------ encoder
CONSTS = [list(range(60, 124, 4))] * 3 + [list(range(64, 128, 2))] * 3    # 16 / 32 points -> K <= 27


@pytest.mark.parametrize("Sr", [0, 1, 2, 3])
@pytest.mark.parametrize("ld", [0, 1, 2, 3])
def test_encoder_decodes_without_knowing_the_shaper(Sr, ld):
    """An independent receiver-side decoder recovers every bit, whatever the shaper chose."""
    rng = np.random.default_rng(10 * Sr + ld)
    K = 27
    e = N.PcmEncoder(K, Sr, ld, CONSTS, a1=64, b1=-20, a2=30)
    D = K + 6 - Sr
    bits = rng.integers(0, 2, D * 300).astype(np.uint8)
    u, s = e.encode(bits)
    assert len(u) == 6 * 300
    dec = FrameDecoder(CONSTS, K, Sr)
    out = np.concatenate([dec.frame(list(u[6 * f:6 * f + 6]), list(s[6 * f:6 * f + 6])) for f in range(300)])
    assert np.array_equal(out, bits)


def test_shaping_lowers_dc():
    """a1 = 1 (the Dreamcast's CPt) makes the metric a running sum: shaping keeps it near zero."""
    rng = np.random.default_rng(5)
    bits = rng.integers(0, 2, 2000 * 17).astype(np.uint8)
    lev = {}
    for Sr in (0, 1):
        K = 12 if Sr else 11
        e = N.PcmEncoder(K, Sr, 1, [[58, 83, 95, 102]] * 6, a1=64)
        u, s = e.encode(bits[:len(bits) // (K + 6 - Sr) * (K + 6 - Sr)])
        x = np.where(s, 1, -1) * np.array([N.ucode_linear(k) for k in u])
        lev[Sr] = np.sqrt(np.mean(np.cumsum(x) ** 2))
    assert lev[1] < lev[0] / 5, lev


def test_first_trn2d_frame_magnitudes():
    """8.6.5: frame 0 maps the first D scrambled ones; sign bits first, then the K modulus bits."""
    K, Sr = 12, 1
    e = N.PcmEncoder(K, Sr, 1, [[58, 83, 95, 102]] * 6, a1=64)
    bits = gpc_scrambled_ones(17 * 4)
    u, _ = e.encode(bits)
    b = bits[5:17]
    R = sum(int(v) << k for k, v in enumerate(b))
    want = []
    for _ in range(6):
        want.append([102, 95, 83, 58][R % 4])      # label 0 = largest Ucode
        R //= 4
    assert list(u[:6]) == want


def test_encoder_rejects_too_many_bits():
    with pytest.raises(ValueError):
        N.PcmEncoder(13, 1, 1, [[58, 83, 95, 102]] * 6)            # 2^13 > 4^6


# ------------------------------------------------------------------ phase 3 + 4 loop
def run_p34(secs=6.0, cpt=None, cp=None, n_dil=12, **kw):
    srv = N.P34D(93)
    cli = AnalogSim4(make_dil(n_dil, seed=n_dil), 93, srv.p3.info()["scale"], cpt=cpt, cp=cp, **kw)
    res = run_duplex(srv, cli, ChannelConfig.ideal(), int(8000 * secs))
    return srv, cli, res


@pytest.fixture(scope="module")
def loop():
    return run_p34()


def test_full_phase4_reaches_data(loop):
    srv, cli, res = loop
    i = srv.p4.info()
    assert N.P4D_STATES[i["state"]] == "DATA", i
    assert i["cpt_ok"] and i["cp_ok"] and i["cpp_at"] and i["e_at"]
    assert cli.mps[0]["ack"] == 0 and cli.mps[-1]["ack"] == 1
    assert cli.mp == dict(type=0, drn=12, trellis=0, nonlin=0, shaping=0, ack=0, rates=0x7FF, h=[0] * 6)
    assert "mp_bad" not in cli.events
    assert srv.p4.enc() == dict(K=27, S=5, Sr=1, ld=1, M=[16, 32, 16, 32, 16, 32])   # the CP's (data mode)


def test_phase4_signal_structure(loop):
    srv, cli, res = loop
    x, p0 = res.a_tx, srv.p4_start()
    sc = srv.p3.info()["scale"]
    U = N.ucode_linear(93) * sc
    i = srv.p4.info()
    ribar = cli.events["ribar"] - 80          # run_duplex delivers one 80-sample block late
    n_ri = ribar - p0
    assert n_ri >= 192 and n_ri % 6 == 0
    pat = np.array([1, 1, 1, -1, -1, -1])
    assert np.allclose(x[p0:ribar], np.tile(pat, n_ri // 6) * U)                 # Ri
    assert np.allclose(x[ribar:ribar + 24], -np.tile(pat, 4) * U)                # Ri-bar 24T
    sd0 = np.nonzero(np.abs(x) > 0)[0][0]                                         # first Sd symbol
    assert (p0 - sd0) % 6 == 0                                                    # frame alignment kept
    mp_at = p0 + i["mp_at"]
    assert mp_at - (ribar + 24) == 4080                                           # TRN2d
    assert mp_at - (ribar + 24) < 16000                                           # MP within 2 s
    trn = x[ribar + 24:mp_at]
    assert set(np.round(np.abs(trn) / sc).astype(int)) <= {N.ucode_linear(u) for u in (58, 83, 95, 102)}


def test_b1d_and_data_decode_as_scrambled_ones(loop):
    srv, cli, res = loop
    b1 = [b for _, t, b in cli.frames if t == "B1d"]
    assert len(b1) > 48
    assert np.mean(np.concatenate(b1[2:])) == 1.0       # after descrambler / differential sync


def test_cpt_without_shaping_and_cp_with_sr2():
    cpt = default_cpt(sr=0, ld=0, drn=10, a1=0)
    cpt["consts"] = [[40, 60, 80, 100]]                # K = 18 - 6 = 12 = 4^6
    srv, cli, _ = run_p34(cpt=cpt, cp=default_cp(sr=2, ld=2))
    i = srv.p4.info()
    assert N.P4D_STATES[i["state"]] == "DATA", i
    assert srv.p4.enc()["Sr"] == 2
    b1 = [b for _, t, b in cli.frames if t == "B1d"]
    assert np.mean(np.concatenate(b1[2:])) == 1.0


def test_no_cp_keeps_sending_mp():
    srv, cli, _ = run_p34(secs=4.0, mute_cp=True)
    i = srv.p4.info()
    assert N.P4D_STATES[i["state"]] == "MP" and i["mp_sent"] > 20 and i["mpp_sent"] == 0
    assert all(m["ack"] == 0 for m in cli.mps) and len(cli.mps) > 20


# ------------------------------------------------------------------ real Dreamcast
@pytest.mark.skipif(not REC8.exists(), reason="recording not present")
def test_dreamcast_rec8_replay_decodes_cpt():
    """Replay recordings/8 through the Session: phase 4 starts as the DIL ends, the Dreamcast's CPt is
    decoded within ~100 ms (it sent CPt for ~2 s waiting for Ri) and TRN2d starts with its parameters."""
    tx = np.asarray(wavio.read(str(REC8.parent / "softv90-tx.wav")), float)
    rx = np.asarray(wavio.read(str(REC8)), float)
    start = np.nonzero(np.abs(tx[12 * 8000:]) > 0)[0][0] + 12 * 8000 - 1600
    s = N.Session(True, N.menu(modn=N.items(1, 2), has_pcm=1, pcm_digital=1, has_access=1, acc_digital=1))
    end = int(29.2 * 8000)
    for i in range(start, end, 80):
        s.process(rx[i:i + 80])
    assert s.info()["stage"] == 4
    p4s = (s.p4_start() + start) / 8000
    assert 28.35 < p4s < 28.45, p4s
    i = s.p4().info()
    assert i["cpt_ok"] and i["cpt_at"] < 0.15 * 8000, i
    assert N.P4D_STATES[i["state"]] in ("TRN2d", "MP")
    assert s.p4().cp(0)["consts"] == [[58, 83, 95, 102]]
    assert s.p4().enc() == dict(K=12, S=5, Sr=1, ld=1, M=[4] * 6)


# ------------------------------------------------------------------ rate renegotiation (9.6.1.2)
def test_rate_renegotiation_from_the_analogue_modem():
    cp2 = default_cp(sr=1, ld=1)
    cp2["consts"] = [cp2["consts"][0]] * 2              # 16 points in every interval: K = 24
    cp2["drn"] = 24 + 5 - 20
    srv, cli, res = run_p34(secs=8.0, reneg_after=200, cp2=cp2)
    i = srv.p4.info()
    assert N.P4D_STATES[i["state"]] == "DATA" and i["renegs"] == 1, i
    assert srv.p4.enc() == dict(K=24, S=5, Sr=1, ld=1, M=[16] * 6)
    for k in ("reneg", "rdbar", "mp2", "ed2", "b1d2"):
        assert k in cli.events, cli.events
    x = res.a_tx
    rdbar = cli.events["rdbar"] - 80
    tops = [max(default_cp()["consts"][c]) for c in default_cp()["cidx"]]
    sc = srv.p3.info()["scale"]
    rd = np.array([N.ucode_linear(u) * sc for u in tops]) * np.array([1, 1, 1, -1, -1, -1])
    assert np.allclose(x[rdbar - 384:rdbar], np.tile(rd, 64))                    # Rd 384T
    assert np.allclose(x[rdbar:rdbar + 24], -np.tile(rd, 4))                     # Rd-bar 24T
    b = [f[2] for f in cli.frames if f[1] == "B1d"]
    assert np.mean(np.concatenate(b[-100:])) == 1.0


# ------------------------------------------------------------------ echo canceller
class Echoing:
    """Wraps the digital modem: adds a delayed, filtered copy of its own transmission to its input
    (a hybrid echo through a USB-like round trip)."""
    def __init__(self, inner, delay=400, gain=0.4):
        self.inner, self.d, self.g = inner, delay, gain
        self.hist = np.zeros(delay + 8)
        self.h = np.array([0.3, 1.0, -0.5, 0.2, -0.1]) * gain

    def process(self, rx):
        n = len(rx)
        past = np.concatenate([self.hist, np.zeros(n)])
        echo = np.convolve(past, self.h)[len(self.hist) - self.d:len(self.hist) - self.d + n]
        out = self.inner.process(rx + echo)
        self.hist = np.concatenate([self.hist, out])[-(self.d + 8):]
        return out


@pytest.mark.parametrize("use_ec", [False, True])
def test_echo_canceller_lets_cp_through_strong_echo(use_ec):
    srv = N.P34D(93)
    if not use_ec:
        N.lib.sv_p34_set_ec(srv.h, 0)
    cli = AnalogSim4(make_dil(12, seed=12), 93, srv.p3.info()["scale"], jd_wait=3200)   # 1 s of Jd to train on
    run_duplex(Echoing(srv), cli, ChannelConfig.ideal(), 8000 * 7)
    i = srv.p4.info()
    d = np.zeros(3); N.lib.sv_p34_ec(srv.h, N._ptr(d))
    if use_ec:
        assert N.P4D_STATES[i["state"]] == "DATA", i
        assert abs(d[0] + 32 - 401) <= 2                 # bulk delay found (tap 0 is 32 before the peak)
    else:
        assert i["cp_ok"] == 0                          # echo ~ as loud as the CP: undecodable


def test_two_rate_renegotiations_in_a_row():
    """recordings/10: the Dreamcast renegotiated twice ~5 s apart; the second one must not inherit the
    first one's timeout."""
    cp2 = default_cp(sr=1, ld=1)
    cp2["consts"] = [cp2["consts"][0]] * 2
    cp2["drn"] = 24 + 5 - 20
    # > 5 s of data between them (the live gap was 4.6 s of data, 5.4 s after the first Rd-bar)
    srv, cli, _ = run_p34(secs=17.0, reneg_after=6800, cp2=cp2, n_renegs=2)
    i = srv.p4.info()
    assert N.P4D_STATES[i["state"]] == "DATA" and i["renegs"] == 2 and i["err"] == 0, i
    assert "b1d3" in cli.events, cli.events


# ------------------------------------------------------------------ data mode: async characters
def async_decode(bits):
    """V.14-style async: idle ones, start bit 0, 8 data bits LSB first, stop bit 1."""
    out, i = bytearray(), 0
    while i + 10 <= len(bits):
        if bits[i] == 0:
            ch = sum(int(bits[i + 1 + k]) << k for k in range(8))
            if bits[i + 9] == 1:
                out.append(ch)
            i += 10
        else:
            i += 1
    return bytes(out)


class Writer:
    """Queues text into the digital modem once it reaches data mode."""
    def __init__(self, srv, text):
        self.srv, self.text, self.done = srv, text, False

    def process(self, rx):
        out = self.srv.process(rx)
        if not self.done and N.P4D_STATES[self.srv.p4.info()["state"]] == "DATA":
            assert self.srv.write(self.text) == len(self.text)
            self.done = True
        return out


def test_data_mode_carries_async_text():
    text = b"".join(b"%04d THE QUICK BROWN FOX JUMPS OVER THE LAZY DOG\r\n" % i for i in range(40))
    srv = N.P34D(93)
    cli = AnalogSim4(make_dil(12, seed=12), 93, srv.p3.info()["scale"])
    run_duplex(Writer(srv, text), cli, ChannelConfig.ideal(), 8000 * 6)
    bits = np.concatenate([f[2] for f in cli.frames if f[1] == "B1d"][2:])
    assert async_decode(bits) == text


# ------------------------------------------------------------------ data mode: V.42 frames downstream
def hdlc_frames(bits):
    """Frames (without FCS check) between flags in a bit stream; zero deletion, aborts on 7 ones."""
    frames, cur, ones = [], None, 0
    for b in bits:
        if b:
            ones += 1
            if ones >= 7:
                cur = None
                continue
        else:
            if ones == 6:
                if cur and len(cur) > 7 and (len(cur) - 7) % 8 == 0:
                    bb = cur[:-7]
                    frames.append(bytes(sum(bb[i * 8 + j] << j for j in range(8)) for i in range(len(bb) // 8)))
                cur, ones = [], 0
                continue
            if ones == 5:
                ones = 0
                continue
            ones = 0
        if cur is not None:
            cur.append(int(b))
    return frames


def fcs16(f):
    v = 0xFFFF
    for c in f:
        v ^= c
        for _ in range(8):
            v = (v >> 1) ^ 0x8408 if v & 1 else v >> 1
    return v


def hdlc_bits(f):
    c = (~fcs16(f)) & 0xFFFF
    out, ones = [], 0
    for byte in f + bytes([c & 0xFF, c >> 8]):
        for i in range(8):
            b = (byte >> i) & 1
            out.append(b)
            ones = ones + 1 if b else 0
            if ones == 5:
                out.append(0)
                ones = 0
    return out


LENOVO_XID = bytes.fromhex("03af8280001303038a89000502040006020400070 10f08010ff0000f000356343201010302020200030120"
                           "ff40035634344101004201034302020044020200450120460120470204004802 0400".replace(" ", ""))


class XidInjector:
    """Once in data mode, feeds the Lenovo's flags + XID command into the server's V.42 receiver."""
    def __init__(self, srv):
        self.srv, self.done = srv, False

    def process(self, rx):
        out = self.srv.process(rx)
        if not self.done and N.P4D_STATES[self.srv.p4.info()["state"]] == "DATA":
            flag = [0, 1, 1, 1, 1, 1, 1, 0]
            self.srv.v42_inject(flag * 20 + hdlc_bits(LENOVO_XID) + flag * 4)
            self.done = True
        return out


def test_v42_xid_response_survives_the_downstream_encoder():
    srv = N.P34D(93)
    srv.set_v42(True)
    cli = AnalogSim4(make_dil(12, seed=12), 93, srv.p3.info()["scale"])
    inj = XidInjector(srv)
    run_duplex(inj, cli, ChannelConfig.ideal(), 8000 * 6)
    assert srv.v42_info()["frames_tx"] >= 1
    bits = np.concatenate([f[2] for f in cli.frames if f[1] == "B1d"][2:])
    frames = [f for f in hdlc_frames(bits) if len(f) >= 4]
    assert frames, "no HDLC frame reached the analogue modem"
    f = frames[0]
    assert fcs16(f) == 0xF0B8
    assert f[:3] == bytes([0x03, 0xAF, 0x82])
