# SPDX-License-Identifier: MPL-2.0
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


# ------------------------------------------------------------------ retrain (11.5) inside the Session
class _Talker:
    """a Session that writes msg once in V.34 data mode, collects what it reads, and calls do(session)
    once, `after` seconds into its first data mode"""
    def __init__(s, o, msg, do=None, after=1.0):
        s.o, s.msg, s.sent, s.got, s.do, s.after = o, msg, 0, b"", do, after
        s.n, s.data_n, s.done = 0, None, None

    def process(s, rx):
        data = s.o.info()["stage"] == 5 and s.o.v34().info()["state"] == "DATA"
        if data and s.data_n is None:
            s.data_n = s.n
        if s.do and s.done is None and s.data_n is not None and s.n - s.data_n >= s.after * FS:
            s.done = s.do(s.o)
        if data and s.sent < len(s.msg):
            rest = s.msg[s.sent:]
            s.sent += N.lib.sv_sess_write(s.o.h, (N.C.c_uint8 * len(rest)).from_buffer_copy(rest), len(rest))
        y = s.o.process(rx)
        s.got += s.o.read()
        s.n += len(rx)
        return y


@pytest.mark.parametrize("who", ["server", "client"])
def test_session_v34_retrain_back_to_data_keeps_v42(who):
    """V.34 11.5: either side retrains in data mode (answer: silence + Tone A, call: silence + Tone B), the
    other responds; phase 2 again, phases 3 / 4, data - and the V.42 link carries on across it"""
    srv, cli = Session(True, V90_SERVER), Session(False, V34_CLIENT)
    N.lib.sv_sess_set_v42(srv.h, 1)
    N.lib.sv_sess_set_v42(cli.h, 1)
    down, up = bytes(range(256)) * 24, b"the 33.6k client keeps talking " * 200
    do = lambda o: o.retrain()
    a = _Talker(srv, down, do if who == "server" else None)
    b = _Talker(cli, up, do if who == "client" else None)
    cfg = ChannelConfig.pstn_good()
    cfg.delay = 80
    run_duplex(a, b, cfg, 30 * FS)
    assert (a if who == "server" else b).done is True
    s, c = srv.info(), cli.info()
    assert s["retrains"] == 1 and c["retrains"] == 1, (s, c)
    init, resp = (s, c) if who == "server" else (c, s)
    assert init["retrain_cause"] == 2 and resp["retrain_cause"] == 1, (init, resp)   # ours / the peer's tone
    assert s["stage"] == 5 and c["stage"] == 5
    vs, vc = srv.v34().info(), cli.v34().info()
    assert vs["state"] == "DATA" and vc["state"] == "DATA", (vs, vc)
    assert a.got == up and b.got == down


def test_session_v34_reneg_timeout_retrains():
    """11.6.2: no E after our renegotiation -> retrain, not a dropped call (the peer here never answers
    the renegotiation: its receiver is held off for a moment)"""
    srv, cli = Session(True, V90_SERVER), Session(False, V34_CLIENT)

    class Deaf(_Talker):
        """the client ignores the line for 1.5 s once the server's renegotiation starts"""
        def process(s, rx):
            if srv.info()["stage"] == 5 and srv.v34().info()["reneg"] == 1 and not hasattr(s, "deaf_at"):
                s.deaf_at = s.n
            if hasattr(s, "deaf_at") and s.n - s.deaf_at < 1.5 * FS:
                rx = np.zeros(len(rx))
            return super().process(rx)

    a = _Talker(srv, b"", lambda o: o.reneg())
    b = Deaf(cli, b"")
    cfg = ChannelConfig.pstn_good()
    cfg.delay = 80
    run_duplex(a, b, cfg, 30 * FS)
    s = srv.info()
    assert s["retrains"] >= 1 and s["retrain_cause"] == 2 and s["retrain_err"] == -108, s
    assert s["stage"] == 5 and srv.v34().info()["state"] == "DATA"
    assert cli.info()["stage"] == 5 and cli.v34().info()["state"] == "DATA"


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


# ------------------------------------------------------------------ rate renegotiation (11.6) / cleardown (11.7)
class Act:
    """runs a v34p, calls do(obj) once when its transmitter has been in data mode for `after` seconds,
    feeds / collects data if given; records the transmit state per block"""
    def __init__(s, o, after=None, do=None, msg=b""):
        s.o, s.after, s.do, s.msg, s.sent, s.got = o, after, do, msg, 0, b""
        s.n, s.states, s.done, s.data_n = 0, [], None, None

    def process(s, rx):
        i = s.o.info()
        if i["state"] == "DATA" and s.data_n is None:
            s.data_n = s.n
        if s.do and s.done is None and s.data_n is not None and s.n - s.data_n >= s.after * FS:
            s.done = s.do(s.o)
        if i["state"] == "DATA" and s.sent < len(s.msg):
            s.sent += s.o.write(s.msg[s.sent:])
        y = s.o.process(rx)
        s.got += s.o.read()
        s.n += len(rx)
        s.states.append(s.o.info()["state"])
        return y


def reneg_pair(name="pstn_good", secs=7.0, a_do=None, c_do=None, after=1.5, v42=False, msgs=(b"", b""), delay=80):
    cfg = getattr(ChannelConfig, name)()
    cfg.delay = delay
    rtd = 2 * delay + 20
    a = N.V34P(N.V34P_ANSWER, rtd=rtd)
    c = N.V34P(N.V34P_CALL, rtd=rtd)
    if v42:
        a.enable_v42()
        c.enable_v42()
    fa, fc = Act(a, after, a_do, msgs[0]), Act(c, after, c_do, msgs[1])
    run_duplex(fa, fc, cfg, int(secs * FS))
    return a, c, fa, fc


@pytest.mark.parametrize("who", ["answer", "call"])
def test_reneg_either_side_back_to_data(who):
    do = lambda o: o.reneg()
    a, c, fa, fc = reneg_pair(a_do=do if who == "answer" else None, c_do=do if who == "call" else None)
    assert (fa if who == "answer" else fc).done is True
    ia, ic = a.info(), c.info()
    for i in (ia, ic):
        assert i["state"] == "DATA" and i["err"] == 0 and i["up_on"], i
        assert i["renegs"] == 1 and i["reneg"] == 0, i
        assert i["up_bad_frames"] == 0, i
        assert i["snr_data"] > 20, i                         # our MP used the data-mode SNR
    assert ia["rate_tx"] == ic["rate_rx"] > 0 and ia["rate_rx"] == ic["rate_tx"] > 0
    # 11.6: data -> S -> S-bar -> TRN -> MP -> E -> B1 -> data, in both transmitters
    for f in (fa, fc):
        seq = [s for k, s in enumerate(f.states) if k == 0 or f.states[k - 1] != s]
        d = seq.index("DATA")
        assert [s for s in seq[d:] if s in ("DATA", "S4", "TRN4", "MP", "B1")] == ["DATA", "S4", "TRN4", "MP", "B1", "DATA"], seq
    for o in (a, c):                                         # idle ones after the new B1
        b = o.bits(4000)
        assert len(b) == 4000 and b.mean() == 1.0


def test_reneg_carries_v42_across():
    down, up = bytes(range(256)) * 12, b"33.6k client keeps talking " * 100
    do = lambda o: o.reneg()
    a, c, fa, fc = reneg_pair(secs=11.0, a_do=do, after=1.0, v42=True, msgs=(down, up))
    assert a.info()["renegs"] == 1 and c.info()["renegs"] == 1
    assert fc.got == down and fa.got == up


def test_auto_up_raises_the_receive_rate():
    """pi_direct: the call modem's phase 4 SNR is well under its data-mode SNR, so its MP asked for less
    than the line carries; auto_up renegotiates once data mode shows the real SNR"""
    before = {}

    def arm(o):
        before.update(o.info())
        o.auto_up(True)
        return True
    a, c, fa, fc = reneg_pair("pi_direct", secs=12.0, c_do=arm, after=0.1)
    ic, ia = c.info(), a.info()
    assert before["rate_rx"] < 31200, before                # the phase 4 estimate held it back
    assert ic["auto_done"] == 1 and ic["renegs"] == 1 and ia["renegs"] == 1, ic
    assert ic["state"] == "DATA" and ia["state"] == "DATA" and ic["err"] == 0
    assert ic["rate_rx"] > before["rate_rx"], (before["rate_rx"], ic["rate_rx"])
    assert ic["rate_rx"] == ia["rate_tx"] and ic["up_bad_frames"] == 0 and ia["up_bad_frames"] == 0


def test_auto_up_leaves_a_well_estimated_rate_alone():
    a, c, fa, fc = reneg_pair("pstn_good", secs=10.0, a_do=lambda o: o.auto_up(True) or True, after=0.1)
    ia = a.info()
    assert ia["state"] == "DATA" and ia["renegs"] == 0 and ia["auto_done"] == 0, ia


@pytest.mark.parametrize("who", ["answer", "call"])
def test_cleardown_ends_both_sides(who):
    do = lambda o: o.cleardown()
    a, c, fa, fc = reneg_pair(secs=5.0, a_do=do if who == "answer" else None, c_do=do if who == "call" else None)
    for i in (a.info(), c.info()):
        assert i["state"] == "FAILED" and i["err"] == 7 and i["clear"] == 1, i


@pytest.mark.parametrize("gain", [1.03, 0.97])
def test_data_start_fits_a_peer_with_another_power_model(gain):
    """live Lenovo 2026-11-30: its 33 600 data (3429 baud, q = 5) came 3 % larger than our power model;
    with +-1 grid unit of margin at the outer rings every decision was wrong and the equaliser followed.
    The receiver now fits scale / rotation to the lattice on the first symbols before deciding."""
    cfg = ChannelConfig.ideal()
    cfg.delay = 80
    a = N.V34P(N.V34P_ANSWER, 5, 1959.0, 5, 1959.0, rtd=180)
    c = N.V34P(N.V34P_CALL, 5, 1959.0, 5, 1959.0, rtd=180)
    N.lib.sv_v34p_test_dgain(c.core, gain)
    run_duplex(a, c, cfg, 5 * FS)
    i = a.info()
    assert i["state"] == "DATA" and i["rate_rx"] == 33600, i
    assert abs(i["acq_scale"] - 1.0 / gain) < 0.006, i
    assert i["snr_now"] > 38 and i["up_bad_frames"] == 0, i
    b = a.bits(20000)
    assert len(b) == 20000 and b.mean() == 1.0


@pytest.mark.parametrize("late", [0.0, 0.05])
def test_session_v34_missed_phase3_recovers_with_infomarks(late):
    """11.3.2: the live Lenovo (~1 call in 3) went silent after our INFO1a. Either it lost INFO1a (late 0:
    the deaf window clips its tail; the client resends INFO1c, 11.2.2.1.6) or it missed our S (late 50 ms:
    it waits for J, then for INFOMARKSa, 11.3.2.1.1). Either way: no S -> S-bar 600 ms + RTD after our J
    -> INFOMARKSa -> the client's INFO1c -> INFO1a -> phase 3 again, without a full retrain"""
    srv, cli = Session(True, V90_SERVER), Session(False, V34_CLIENT)
    N.lib.sv_sess_set_v42(srv.h, 1)
    N.lib.sv_sess_set_v42(cli.h, 1)
    down, up = bytes(range(256)) * 4, b"the client missed our S " * 20
    for o in (srv, cli):
        N.lib.sv_sess_set_v34_auto(o.h, 0)         # no up-shift renegotiation in the middle of the check

    class Deaf(_Talker):
        """the client hears nothing for 300 ms from `late` after the server's first phase 3 start"""
        def process(s, rx):
            if srv.info()["stage"] == 5 and not hasattr(s, "deaf_at"):
                s.deaf_at = s.n + late * FS
            if hasattr(s, "deaf_at") and 0 <= s.n - s.deaf_at < 0.3 * FS:
                rx = np.zeros(len(rx))
            return super().process(rx)

    a, b = _Talker(srv, down), Deaf(cli, up)
    cfg = ChannelConfig.pstn_good()
    cfg.delay = 80
    run_duplex(a, b, cfg, 16 * FS)
    s, c = srv.info(), cli.info()
    assert s["marks"] == 1 and s["retrains"] == 0 and c["retrains"] == 0, (s, c)
    assert c["marks"] == (1 if late else 0), c     # (B): the client went through its INFOMARKSa wait
    vs, vc = srv.v34().info(), cli.v34().info()
    assert vs["state"] == "DATA" and vc["state"] == "DATA", (vs, vc)
    assert a.got == up and b.got == down
