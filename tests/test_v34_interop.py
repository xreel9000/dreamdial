# SPDX-License-Identifier: MPL-2.0
"""V.34-only callers that differ from our own simulated client: pre-emphasis (5.4), MD (10.1.3.5),
symbol-rate limits (INFO0), 28.8k modems, symmetric-only rates, precoding requests (MP type 1),
callers with no V.42 or no V.42bis."""
import numpy as np
import pytest

from sim import native as N
from sim.channel import ChannelConfig
from sim.harness import run_duplex
from sim.native import Session, items, menu

V90_SERVER = menu(modn=items(1, 2), has_pcm=1, pcm_digital=1, has_access=1, acc_digital=1)
V34_CLIENT = menu(modn=items(1, 2))
FS = 8000
SYM = [2400.0, 8 / 7 * 2400, 2800.0, 3000.0, 3200.0, 10 / 7 * 2400]
DP = N.C.POINTER(N.C.c_double)

N.lib.sv_qam_mod.argtypes = [N.C.c_double, N.C.c_double, N.C.c_int, DP, N.C.c_int, DP, N.C.c_int]
N.lib.sv_preemph_db.restype = N.C.c_double
N.lib.sv_preemph_db.argtypes = [N.C.c_int, N.C.c_double]
for f in ("sv_v34p_set_line", "sv_v34p_test_peer", "sv_v34p_tx_opts", "sv_v34p_limits"):
    getattr(N.lib, f).restype = None
N.lib.sv_v34p_set_line.argtypes = [N.C.c_void_p, N.C.c_int, N.C.c_int]
N.lib.sv_v34p_test_peer.argtypes = [N.C.c_void_p, N.C.c_int, N.C.c_int, N.C.POINTER(N.C.c_int)]
N.lib.sv_v34p_tx_opts.argtypes = [N.C.c_void_p, N.C.POINTER(N.C.c_long)]


def cfg(delay=80):
    c = ChannelConfig.pstn_good()
    c.delay = delay
    return c


# ------------------------------------------------------------------ pre-emphasis
def spectrum(idx, S, fc):
    rng = np.random.default_rng(3)
    sym = np.exp(1j * (np.pi / 4 + np.pi / 2 * rng.integers(0, 4, 40000)))
    reim = np.ascontiguousarray(np.column_stack([sym.real, sym.imag]).ravel())
    out = np.zeros(8 * FS)
    N.lib.sv_qam_mod(S, fc, idx, reim.ctypes.data_as(DP), len(sym), out.ctypes.data_as(DP), len(out))
    x = out[800:]
    n = 512
    w = np.hanning(n)
    P = sum(np.abs(np.fft.rfft(w * x[i:i + n])) ** 2 for i in range(0, len(x) - n, n // 2))
    return np.fft.rfftfreq(n, 1 / FS), P, np.mean(x ** 2)


@pytest.mark.parametrize("sidx,fc", [(0, 1600.0), (4, 1829.0), (4, 1920.0), (5, 1959.0)])
def test_preemphasis_follows_the_templates_at_unchanged_power(sidx, fc):
    S = SYM[sidx]
    f, P0, pw0 = spectrum(0, S, fc)
    for idx in range(1, 11):
        _, P, pw = spectrum(idx, S, fc)
        u = f / S
        inside = (np.abs(f - fc) <= 0.45 * S) & (f < 3900)
        if idx > 5:                                   # Figure 2 leaves 0.4 < f/S < 0.8 open
            inside &= (u <= 0.4) | (u >= 0.8)
        want = np.array([N.lib.sv_preemph_db(idx, v) for v in u[inside]])
        err = 10 * np.log10(P[inside] / P0[inside]) - want
        err -= np.median(err)                         # a template fixes the shape, not the level
        assert np.abs(err).max() < 0.5, (idx, np.abs(err).max())
        assert abs(10 * np.log10(pw / pw0)) < 0.3, (idx, 10 * np.log10(pw / pw0))


def test_preemphasis_values_from_the_spec():
    """Figures 1 / 2 with Tables 3 / 4: alpha at f/S = 1; beta at 0.8, beta + gamma at 1.2"""
    for idx, alpha in zip(range(6), (0, 2, 4, 6, 8, 10)):
        assert abs(N.lib.sv_preemph_db(idx, 1.0) - alpha) < 1e-9
    for idx, beta, gamma in ((6, .5, 1), (7, 1, 2), (8, 1.5, 3), (9, 2, 4), (10, 2.5, 5)):
        assert N.lib.sv_preemph_db(idx, 0.4) == 0
        assert abs(N.lib.sv_preemph_db(idx, 0.8) - beta) < 1e-9
        assert abs(N.lib.sv_preemph_db(idx, 1.2) - (beta + gamma)) < 1e-9


def test_preemphasis_off_and_reserved_indices_change_nothing():
    a = spectrum(0, 3200.0, 1829.0)[1]
    for idx in (11, 15, -1):
        assert np.array_equal(a, spectrum(idx, 3200.0, 1829.0)[1])


# ------------------------------------------------------------------ phase 3 / 4 pairs
class Feed:
    def __init__(s, o, msg):
        s.o, s.msg, s.sent, s.got = o, msg, 0, b""

    def process(s, rx):
        if s.o.info()["state"] == "DATA" and s.sent < len(s.msg):
            s.sent += s.o.write(s.msg[s.sent:])
        y = s.o.process(rx)
        s.got += s.o.read()
        return y


def pair(setup=None, secs=8.0, v42=None, msgs=(b"", b""), sidx=4):
    a = N.V34P(N.V34P_ANSWER, rtd=180, sidx_tx=sidx, sidx_rx=sidx)
    c = N.V34P(N.V34P_CALL, rtd=180, sidx_tx=sidx, sidx_rx=sidx)
    if v42:
        for o, comp in ((a, v42[0]), (c, v42[1])):
            if comp is not None:
                N.lib.sv_v34p_enable_v42(N.lib.sv_v34p_core(o.h), comp)
    if setup:
        setup(a, c, N.lib.sv_v34p_core(a.h), N.lib.sv_v34p_core(c.h))
    fa, fc = Feed(a, msgs[0]), Feed(c, msgs[1])
    run_duplex(fa, fc, cfg(), int(secs * FS))
    return a, c, fa, fc


def assert_data(a, c, fa, fc, msgs):
    ia, ic = a.info(), c.info()
    assert ia["state"] == "DATA" and ic["state"] == "DATA", (ia, ic)
    assert fc.got == msgs[0] and fa.got == msgs[1]


MSGS = (bytes(range(256)) * 3, b"a different caller says hello " * 20)


@pytest.mark.parametrize("idx", [3, 5, 8, 10])
def test_pair_with_preemphasis_both_ways(idx):
    def setup(a, c, pa, pc):
        N.lib.sv_v34p_set_line(pa, idx, 0)
        N.lib.sv_v34p_set_line(pc, idx, 0)
    a, c, fa, fc = pair(setup, v42=(0, 0), msgs=MSGS)
    assert_data(a, c, fa, fc, MSGS)


@pytest.mark.parametrize("who,md_len", [("call", 3), ("call", 20), ("answer", 3)])
def test_pair_with_manufacturer_defined_signal(who, md_len):
    """the announced MD (35 ms units) comes between S-bar and a second S, S-bar, PP"""
    def setup(a, c, pa, pc):
        send, hear = (pc, pa) if who == "call" else (pa, pc)
        N.lib.sv_v34p_test_peer(send, int(0.035 * md_len * 3200), 0, None)
        N.lib.sv_v34p_set_line(hear, 0, md_len)
    a, c, fa, fc = pair(setup, secs=9.0, v42=(0, 0), msgs=MSGS)
    assert_data(a, c, fa, fc, MSGS)


def test_symmetric_only_peer_gets_one_rate_both_ways():
    def setup(a, c, pa, pc):
        N.lib.sv_v34p_test_peer(pc, 0, 1, None)
        N.lib.sv_v34p_limits(pc, 6, 0, 1)             # the caller transmits at most 14 400
    a, c, fa, fc = pair(setup, v42=(0, 0), msgs=MSGS)
    assert_data(a, c, fa, fc, MSGS)
    ia, ic = a.info(), c.info()
    assert ia["rate_tx"] == ia["rate_rx"] == ic["rate_tx"] == ic["rate_rx"] <= 14400, (ia, ic)


def test_zero_rates_in_phase4_ends_the_call():
    a, c, fa, fc = pair(lambda a, c, pa, pc: N.lib.sv_v34p_test_peer(pc, 0, 2, None), secs=6.0)
    ia = a.info()
    assert ia["state"] == "FAILED" and ia["err"] == 7, ia      # cleared down, not a fault


@pytest.mark.parametrize("mp", [[1, 2, 1, 1, 6000, -1500, -2500, 700, 900, -300],
                                [0, 1, 0, 1, 0, 0, 0, 0, 0, 0],
                                [1, 0, 0, 0, -4000, 2000, 1000, 0, 0, 500]])
def test_answer_transmitter_follows_the_peer_mp(mp):
    """precoding (MP type 1), 32 / 64 states, non-linear encoder, expanded shaping: our receiver cannot
    decode them (we never ask), so only the answer side's transmitter and receiver are checked"""
    def setup(a, c, pa, pc):
        N.lib.sv_v34p_test_peer(pc, 0, 0, (N.C.c_int * 10)(*mp))
    a, c, fa, fc = pair(setup, secs=6.0, msgs=(b"", MSGS[1]))
    ia = a.info()
    assert ia["state"] == "DATA" and ia["up_bad_frames"] == 0 and fa.got == MSGS[1], ia
    o = (N.C.c_long * 10)()
    N.lib.sv_v34p_tx_opts(N.lib.sv_v34p_core(a.h), o)
    assert list(o[:3]) == [[16, 32, 64][mp[1]], mp[3], mp[2]]
    assert list(o[3:9]) == mp[4:]


@pytest.mark.parametrize("mp", [[0, 0, 1, 1, 0, 0, 0, 0, 0, 0], [1, 0, 1, 0, 9000, -2000, -3000, 900, 800, -300]])
def test_non_linear_encoder_keeps_the_training_power(mp):
    """10.1.3 note: data mode goes out at the power of phases 3 / 4 whatever the peer's MP asks"""
    def setup(a, c, pa, pc):
        N.lib.sv_v34p_test_peer(pc, 0, 0, (N.C.c_int * 10)(*mp))
        a.slog_enable()
    a, c, fa, fc = pair(setup, secs=6.0, msgs=(bytes(range(256)) * 8, b""))
    sym, st = a.slog()
    data, trn = np.mean(np.abs(sym[st == st.max()]) ** 2), np.mean(np.abs(sym[st == 4]) ** 2)
    assert a.info()["tstate"] == st.max() and len(sym[st == st.max()]) > 3000
    assert abs(10 * np.log10(data / trn)) < 0.2, 10 * np.log10(data / trn)


@pytest.mark.parametrize("comp", [(1, 0), (0, 1)])
def test_pair_v42_without_v42bis_on_one_side(comp):
    a, c, fa, fc = pair(v42=comp, msgs=MSGS)
    assert_data(a, c, fa, fc, MSGS)
    for o in (a, c):
        v = v42_of(o)
        assert v[0] == 2 and v[24] == 0 and v[25] == 0, list(v)     # LAPM, no compression


@pytest.mark.parametrize("sidx", [0, 4])
def test_pair_v42bis_compresses(sidx):
    msgs = (b"the quick brown fox jumps over the lazy dog " * 200, b"x" * 2000)
    a, c, fa, fc = pair(secs=9.0, v42=(1, 1), msgs=msgs, sidx=sidx)
    assert_data(a, c, fa, fc, msgs)
    v = v42_of(a)
    assert v[0] == 2 and v[24] == 1 and v[25] == 1 and v[28] < v[15] // 2, list(v)


def v42_of(o):
    N.lib.sv_v34p_v42_info.argtypes = [N.C.c_void_p, N.C.POINTER(N.C.c_long)]
    out = (N.C.c_long * 32)()
    N.lib.sv_v34p_v42_info(N.lib.sv_v34p_core(o.h), out)
    return out


# ------------------------------------------------------------------ through the Session (V.8, phase 2)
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


def call(info0=None, server_v42=True, client_v42=True, comp=False, secs=12.0, down=MSGS[0], up=MSGS[1],
         channel=None, tilt=0.0):
    srv, cli = Session(True, V90_SERVER), Session(False, V34_CLIENT, info0=info0)
    if server_v42:
        srv.set_v42(True, comp=comp)
    if client_v42:
        cli.set_v42(True, comp=comp)
    a, b = P(srv, down), P(cli, up)
    if tilt:                    # the client's receive path loses the high end: y[n] = x[n] + tilt x[n-1]
        b = Tilted(b, tilt)
    c = channel or cfg()
    c.delay = 80
    run_duplex(a, b, c, int(secs * FS))
    if tilt:
        b = b.o
    s = srv.info()
    assert s["stage"] == 5 and s["retrains"] == 0, s
    vs = srv.v34().info()
    assert vs["state"] == "DATA" and vs["up_bad_frames"] == 0, vs
    if client_v42:
        assert a.got == up and b.got == down
    else:           # plain async: the auto renegotiation's S decodes as a few stray characters (PPP's FCS drops them)
        assert a.got[:len(up)] == up and len(a.got) < len(up) + 64 and b.got[:len(down)] == down
    return srv, cli, vs


class Tilted:
    def __init__(s, o, k):
        s.o, s.k, s.last = o, k, 0.0

    def process(s, rx):
        x = np.asarray(rx, float)
        y = (x + s.k * np.concatenate([[s.last], x[:-1]])) / (1 + s.k)
        s.last = x[-1]
        return s.o.process(y)


def tx_opts(o):
    x = (N.C.c_long * 10)()
    N.lib.sv_v34p_tx_opts(N.lib.sv_sess_v34(o.h), x)
    return list(x)


def test_session_applies_the_pre_emphasis_the_caller_asked_for():
    srv, cli, vs = call(tilt=0.5)
    assert 1 <= tx_opts(srv)[9] <= 10, tx_opts(srv)


BASE = dict(sr2743=1, sr2800=1, sr3429=1, lo3000=1, hi3000=1, lo3200=1, hi3200=1, allow3429=1,
            pwr_reduce_ok=1, max_sr_diff=5, c1664=1)


def test_session_28800_caller():
    """1994 V.34: no 1664-point constellations (INFO0 bit 25), mandatory symbol rates only"""
    _, _, vs = call(info0=dict(BASE, sr2743=0, sr2800=0, sr3429=0, allow3429=0, c1664=0))
    assert 14400 <= vs["rate_rx"] <= 28800 and 14400 <= vs["rate_tx"] <= 28800, vs
    assert vs["sidx_tx"] in (0, 3, 4) and vs["sidx_rx"] in (0, 3, 4), vs


@pytest.mark.parametrize("rates", [dict(lo3000=0, hi3000=0, lo3200=0, hi3200=0, sr2743=0, sr2800=0, sr3429=0),
                                   dict(lo3200=0, hi3200=0, sr3429=0),
                                   dict(lo3000=0, lo3200=0)])
def test_session_caller_with_few_symbol_rates(rates):
    _, _, vs = call(info0=dict(BASE, **rates))
    ok = {0} | ({1} if rates.get("sr2743", 1) else set()) | ({2} if rates.get("sr2800", 1) else set()) \
        | ({3} if rates.get("lo3000", 1) or rates.get("hi3000", 1) else set()) \
        | ({4} if rates.get("lo3200", 1) or rates.get("hi3200", 1) else set()) \
        | ({5} if rates.get("sr3429", 1) else set())
    assert vs["sidx_rx"] in ok, vs


@pytest.mark.parametrize("diff", [0, 1])
def test_session_limited_symbol_rate_difference(diff):
    """on this noisy line the unlimited choice differs by one step (3200 / 3000)"""
    _, _, vs = call(info0=dict(BASE, max_sr_diff=diff), channel=ChannelConfig.pstn_poor())
    assert abs(vs["sidx_tx"] - vs["sidx_rx"]) <= diff, vs


def test_session_caller_without_v42_falls_back_to_async():
    srv, _, _ = call(client_v42=False, secs=13.0)
    assert srv.v42_info()["phase"] == "async"


def test_session_v42_and_v42bis_in_a_v34_call():
    text = b"GET /index.html HTTP/1.0\r\nHost: dream.example\r\n\r\n" * 100
    srv, cli, _ = call(comp=True, secs=13.0, down=text, up=text[:1500])
    for o in (srv, cli):
        i = o.v42_info()
        assert i["phase"] == "data" and i["comp_tx"] and i["comp_rx"], i
