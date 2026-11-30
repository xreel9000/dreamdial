"""V.34 phases 3 and 4 (11.3.1 / 11.4.1) and data mode as the answer modem (v34p), against the same
state machine in the call role, alone and inside the Session after V.8 + a V.34 phase 2."""
import numpy as np
import pytest

from sim import native as N
from sim.channel import ChannelConfig
from sim.harness import run_duplex
from sim.native import Session, items, menu

V90_SERVER = menu(modn=items(1, 2), has_pcm=1, pcm_digital=1, has_access=1, acc_digital=1)
V34_CLIENT = menu(modn=items(1, 3, 4, 12))
FS = 8000


# ------------------------------------------------------------------ MP (Tables 20 / 21)
def test_mp_type0_layout_and_roundtrip():
    f = dict(type=0, c2a=13, a2c=11, aux=0, trellis=2, nonlin=1, shaping=1, ack=1, rates=0x3FFF, asym=1)
    b = N.v34mp_pack(**f)
    assert len(b) == 88
    assert all(b[:17] == 1) and b[17] == 0 and b[34] == 0 and b[51] == 0 and b[68] == 0
    assert list(b[85:88]) == [0, 0, 0]                       # fill
    assert b[18] == 0 and b[33] == 1 and b[50] == 1
    assert sum(int(b[20 + i]) << i for i in range(4)) == 13  # call -> answer rate, LSB first
    assert sum(int(b[24 + i]) << i for i in range(4)) == 11
    n, d = N.v34mp_parse(b)
    assert n == 85 and {k: d[k] for k in f} == f


def test_mp_type1_carries_signed_precoder_coefficients():
    h = [1000, -2000, 300, -4, 16383, -16384]
    b = N.v34mp_pack(type=1, c2a=12, a2c=12, trellis=0, rates=0x0FFF, h=h)
    assert len(b) == 188 and b[187] == 0
    n, d = N.v34mp_parse(b)
    assert n == 187 and d["h"] == h and d["type"] == 1


def test_mp_crc_catches_single_bit_errors():
    b = N.v34mp_pack(type=0, c2a=10, a2c=9, rates=0x1FF)
    for i in [18, 20, 30, 40, 55, 70, 84]:
        e = b.copy()
        e[i] ^= 1
        assert N.v34mp_parse(e)[0] <= 0, i               # bad, or (type bit) a longer frame
    assert N.v34mp_parse(b[:60])[0] == 0                     # incomplete: need more


# ------------------------------------------------------------------ answer vs call
class Trace:
    """records the transmit state per block (timing checks)"""
    def __init__(self, obj):
        self.o, self.n, self.states = obj, 0, []

    def process(self, rx):
        y = self.o.process(rx)
        self.n += len(rx)
        self.states.append((self.n, self.o.info()["state"]))
        return y

    def first(self, state):
        return next((n for n, s in self.states if s == state), None)


def pair(name, delay=80, secs=4.0, sidx=4, fc=1829.0, v42=False):
    cfg = getattr(ChannelConfig, name)()
    cfg.delay = delay
    rtd = 2 * delay + 20
    a = N.V34P(N.V34P_ANSWER, sidx, fc, sidx, fc, rtd=rtd)
    c = N.V34P(N.V34P_CALL, sidx, fc, sidx, fc, rtd=rtd)
    if v42:
        a.enable_v42()
        c.enable_v42()
    ta, tc = Trace(a), Trace(c)
    run_duplex(ta, tc, cfg, int(secs * FS))
    return a, c, ta, tc


@pytest.mark.parametrize("name", ["pi_direct", "pstn_good", "pstn_poor"])
def test_pair_reaches_data_mode_over_channels(name):
    a, c, ta, tc = pair(name)
    ia, ic = a.info(), c.info()
    for i in (ia, ic):
        assert i["state"] == "DATA" and i["err"] == 0, i
        assert i["peer_j"] == 4 and i["peer_mp"] >= 1 and i["peer_mpp"] >= 1 and i["peer_e"] == 1
        assert i["up_on"] and i["up_bad_frames"] == 0
    assert ia["jp"] == 1                                     # the call modem's J' was seen
    # rates agree across the link and follow the line
    assert ia["rate_tx"] == ic["rate_rx"] > 0 and ia["rate_rx"] == ic["rate_tx"] > 0
    lo = {"pi_direct": 16800, "pstn_good": 14400, "pstn_poor": 4800}[name]
    assert min(ia["rate_rx"], ia["rate_tx"]) >= lo, (ia, ic)
    # idle data: scrambled ones descramble to ones in both directions
    for o in (a, c):
        b = o.bits(4000)
        assert len(b) == 4000 and b.mean() == 1.0


@pytest.mark.parametrize("delay", [0, 400])
def test_pair_round_trip_delays(delay):
    a, c, _, _ = pair("pstn_good", delay=delay, secs=4.5)
    assert a.info()["state"] == "DATA" and c.info()["state"] == "DATA"
    assert a.info()["up_bad_frames"] == 0 and c.info()["up_bad_frames"] == 0


def _order(trace):
    seq = []
    for _, s in trace.states:
        if not seq or seq[-1] != s:
            seq.append(s)
    return seq


def test_phase3_4_signal_order():
    """11.3.1.2: 70 ms silence, S, S-bar, PP, TRN, J; silence until the call modem's J; 11.4.1.2: S,
    S-bar, TRN, MP ... (states sampled per 10 ms block: the 16T S-bar / E / J' may fall between)"""
    a, c, ta, tc = pair("pstn_good")
    want_a = ["SIL", "S", "PP", "TRN", "J", "WAIT", "S4", "TRN4", "MP", "B1", "DATA"]
    want_c = ["WAIT", "S", "PP", "TRN", "J", "TRN4", "MP", "B1", "DATA"]
    for seq, want in ((_order(ta), want_a), (_order(tc), want_c)):
        assert [s for s in seq if s in want] == want, seq
        assert "FAILED" not in seq
    # the call modem only starts after the answer modem's J, and the answer modem's phase 4 after the call's J
    assert tc.first("S") > ta.first("J") and ta.first("S4") > tc.first("J")
    # TRN: >= 512T in phase 3 (2048 here), phase 4 TRN >= 512T
    assert (ta.first("J") - ta.first("TRN")) / FS * 3200 >= 2000
    assert (ta.first("MP") - ta.first("TRN4")) / FS * 3200 >= 500


@pytest.mark.parametrize("sidx,fc", [(0, 1800.0), (1, 1646.0), (3, 2000.0), (4, 1920.0)])
def test_pair_symbol_rates(sidx, fc):
    a, c, _, _ = pair("pstn_good", sidx=sidx, fc=fc, secs=4.5)
    for o in (a, c):
        i = o.info()
        assert i["state"] == "DATA" and i["up_bad_frames"] == 0, i


def test_pair_v42_data_both_ways():
    cfg = ChannelConfig.pstn_good()
    cfg.delay = 80
    a = N.V34P(N.V34P_ANSWER, rtd=180)
    c = N.V34P(N.V34P_CALL, rtd=180)
    a.enable_v42()
    c.enable_v42()
    down, up = bytes(range(256)) * 4, b"33.6k client says hello " * 30

    class Feed:
        def __init__(s, o, msg):
            s.o, s.msg, s.sent, s.got = o, msg, 0, b""

        def process(s, rx):
            if s.o.info()["state"] == "DATA" and s.sent < len(s.msg):
                s.sent += s.o.write(s.msg[s.sent:])
            y = s.o.process(rx)
            s.got += s.o.read()
            return y

    fa, fc = Feed(a, down), Feed(c, up)
    run_duplex(fa, fc, cfg, 7 * FS)
    assert fc.got == down and fa.got == up
    assert a.info()["up_bad_frames"] == 0 and c.info()["up_bad_frames"] == 0


# ------------------------------------------------------------------ the Session: V.8 -> phase 2 -> V.34
def test_session_v34_client_reaches_data_and_carries_v42():
    srv, cli = Session(True, V90_SERVER), Session(False, V34_CLIENT)
    N.lib.sv_sess_set_v42(srv.h, 1)
    N.lib.sv_sess_set_v42(cli.h, 1)
    down, up = bytes(range(256)) * 4, b"hello from the 33.6k client " * 20

    class P:
        def __init__(s, o, msg):
            s.o, s.msg, s.sent, s.got = o, msg, 0, b""

        def process(s, rx):
            y = s.o.process(rx)
            if s.o.info()["stage"] == 5 and s.o.v34().info()["state"] == "DATA" and s.sent < len(s.msg):
                rest = s.msg[s.sent:]
                s.sent += N.lib.sv_sess_write(s.o.h, (N.C.c_uint8 * len(rest)).from_buffer_copy(rest), len(rest))
            s.got += s.o.read()
            return y

    cfg = ChannelConfig.pstn_good()
    cfg.delay = 80
    a, b = P(srv, down), P(cli, up)
    run_duplex(a, b, cfg, 11 * FS)
    s, c = srv.info(), cli.info()
    assert s["stage"] == 5 and c["stage"] == 5
    assert s["role"] == N.P2_ANSWER and s["v90"] == 0
    vs, vc = srv.v34().info(), cli.v34().info()
    assert vs["state"] == "DATA" and vc["state"] == "DATA"
    # the linear-equaliser projection keeps 3429 baud off a 300-3400 Hz channel
    assert vs["sidx_tx"] <= 4 and vs["sidx_rx"] <= 4
    assert vs["rate_rx"] >= 14400 and vs["rate_tx"] >= 14400 and vs["up_bad_frames"] == 0
    assert a.got == up and b.got == down


# ------------------------------------------------------------------ 16-point phase 4 (the peer's J asks for it)
QUARTER = {}
for _x in (-3, 1):
    for _y in (-3, 1):
        QUARTER[(_x, _y)] = N.v34_quarter_label(_x, _y)


def _split16(p):
    """grid point -> (rotation I, quarter label q): p = quarter point q rotated clockwise by I * 90"""
    x, y = int(round(p.real * np.sqrt(10))), int(round(p.imag * np.sqrt(10)))
    for r in range(4):
        if (x, y) in QUARTER:
            return r, QUARTER[(x, y)]
        x, y = -y, x                                         # undo one clockwise step
    raise AssertionError(p)


def _descramble(bits, tap=5):
    sr, out = 0, []
    for b in bits:
        out.append((b ^ (sr >> (tap - 1)) ^ (sr >> 22)) & 1)
        sr = ((sr << 1) | b) & 0xFFFFFFFF
    return out


def test_answer_sends_16_point_trn_and_mp_when_asked():
    """10.1.3.8 / 10.1.3.9: TRN and MP in the 16-point constellation (Q bits pick the quarter point,
    differential rotation for MP) when the call modem's J is the 16-point pattern of Table 18."""
    cfg = ChannelConfig.pstn_good()
    cfg.delay = 80
    a = N.V34P(N.V34P_ANSWER, rtd=180)
    c = N.V34P(N.V34P_CALL, rtd=180)
    c.want16()
    a.slog_enable()
    run_duplex(a, c, cfg, int(3.0 * FS))
    assert a.info()["peer_j"] == 16 and a.info()["c16"] == 1
    sym, st = a.slog()
    trn = sym[st == N.V34T_STATES.index("TRN4")]
    mp = sym[st == N.V34T_STATES.index("MP")]
    assert len(trn) >= 512 and len(mp) >= 3 * 22
    # every symbol on the 16-point grid at the 4-point signals' power
    pts = np.concatenate([trn, mp])
    grid = np.sqrt(10) * pts
    assert np.allclose(grid, np.round(grid), atol=1e-9)
    assert abs(np.mean(np.abs(pts) ** 2) - 1.0) < 0.1
    # TRN: scrambled ones, no differential coding; MP: rotation differentially coded from the last TRN symbol
    bits, zprev = [], None
    for k, p in enumerate(np.concatenate([trn, mp])):
        I, q = _split16(p)
        if k >= len(trn):
            I, zprev = (I - zprev) & 3, I
        else:
            zprev = I
        bits += [I & 1, I >> 1, q & 1, q >> 1]
    d = _descramble(bits)                                    # GPA: the answer modem's scrambler
    assert all(d[23:4 * len(trn)])
    mpb = np.array(d[4 * len(trn):], np.uint8)               # MP starts with its 17-one frame sync
    n, f = N.v34mp_parse(mpb)
    assert n == 85 and f["type"] == 0 and f["ack"] == 0 and f["trellis"] == 0 and f["asym"] == 1
    assert 1 <= f["c2a"] <= 14 and 1 <= f["a2c"] <= 14
