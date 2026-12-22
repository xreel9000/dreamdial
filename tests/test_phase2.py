# SPDX-License-Identifier: MPL-2.0
"""Phase 2: INFO0 exchange, Tone A/B ranging, line probing and INFO1, V.34 11.2 / V.90 9.2."""
from pathlib import Path

import numpy as np
import pytest

from sim.channel import ChannelConfig
from sim.harness import run_duplex
from sim.native import (P2_ANSWER, P2_CALL, P2_DONE, Phase2, Session, ToneRx, info0_pack, info0_unpack,
                        info0d_pack, info0d_unpack, info1a_unpack, info1av_unpack, info1c_unpack,
                        info_check, items, menu)

PRESETS = {"ideal": ChannelConfig.ideal, "pi_direct": ChannelConfig.pi_direct,
           "pstn_good": ChannelConfig.pstn_good, "pstn_poor": ChannelConfig.pstn_poor}
BLOCK = 80  # run_duplex adds one block of latency per direction


def true_rtd(d):
    return 2 * (BLOCK + d)


def cfg_with(name, delay=0, seed=0):
    c = PRESETS[name]()
    c.delay, c.seed = delay, seed
    return c


# ------------------------------------------------------------------ INFO0d coding
def test_info0d_layout_and_roundtrip():
    v = dict(sr2743=1, sr3429=1, hi3200=1, allow3429=1, max_sr_diff=5, c1664=1, ack=1,
             tx_pwr=9, max_pwr=21, pwr_at_codec=1, alaw=0, up3429=1)
    b = info0d_pack(**v)
    assert len(b) == 62 and info_check(b)
    assert list(b[:4]) == [1] * 4 and list(b[58:]) == [1] * 4
    assert list(b[4:12]) == [0, 1, 1, 1, 0, 0, 1, 0]
    assert b[26] == 0 and b[27] == 0 and b[41] == 0  # reserved
    assert b[29:33].tolist() == [1, 0, 0, 1]          # 9, LSB first
    out = info0d_unpack(b)
    for k, x in v.items():
        assert out[k] == x, k


def test_info0d_reserved_clock_bits_forced_zero():
    b = info0d_pack(clock_src=3)
    assert b[26] == 0 and b[27] == 0 and info_check(b)


def test_info0d_single_bit_errors_detected():
    b = info0d_pack(sr2743=1, tx_pwr=5)
    for i in range(12, 58):
        e = b.copy()
        e[i] ^= 1
        assert not info_check(e)


# ------------------------------------------------------------------ error-free ranging
@pytest.mark.parametrize("name", list(PRESETS))
@pytest.mark.parametrize("v90", [False, True])
@pytest.mark.parametrize("delay", [0, 200, 1200])
def test_ranging(name, v90, delay):
    c, a = Phase2(P2_CALL, v90=v90), Phase2(P2_ANSWER, v90=v90)
    run_duplex(c, a, cfg_with(name, delay), 8000 * 4)
    ci, ai = c.info(), a.info()
    assert ci["ranged"] and ai["ranged"]
    assert ci["recoveries"] == 0 and ai["recoveries"] == 0
    assert ci["sent_frames"] == 1 and ai["sent_frames"] == 1
    # band-pass filters add a little group delay; 1 ms = 8 samples is plenty
    for x in (ci["rtd"], ai["rtd"]):
        assert abs(x - true_rtd(delay)) <= 8, (ci["rtd"], ai["rtd"])
    # each side decoded the other's INFO0 correctly
    assert len(ai["peer_bits"]) == (62 if v90 else 49)
    assert len(ci["peer_bits"]) == 49 and info0_unpack(ci["peer_bits"])["sr3429"] == 1


@pytest.mark.parametrize("seed", range(10))
def test_ranging_noise_seeds_poor_line(seed):
    c, a = Phase2(P2_CALL, v90=True), Phase2(P2_ANSWER, v90=True)
    run_duplex(c, a, cfg_with("pstn_poor", 300, seed), 8000 * 4)
    assert c.info()["ranged"] and a.info()["ranged"]
    assert abs(c.info()["rtd"] - true_rtd(300)) <= 8


@pytest.mark.parametrize("delay", [0, 400])
def test_turnaround_is_40ms_at_the_line(delay):
    """Measure reversal times on the clean transmit signals with an independent detector."""
    c, a = Phase2(P2_CALL), Phase2(P2_ANSWER)
    res = run_duplex(c, a, cfg_with("ideal", delay), 8000 * 3)
    # the detector stores 16 reversals and DPSK INFO flips would fill them: feed tone segments only
    st = 1000  # after both INFO0 frames (49 bits at 600 baud = 653 samples + tails)
    rb, ra = ToneRx(1200.0), ToneRx(2400.0)
    rb.process(res.a_tx[st:])  # call modem transmit (Tone B)
    ra.process(res.b_tx[st:])  # answer modem transmit (Tone A)
    one_way = BLOCK + delay
    a_revs = [r - 1 + st for r in ra.reversals]
    b_revs = [r - 1 + st for r in rb.reversals]
    # later entries come from L1/L2, which follows ranging now: keep the ranging reversals
    assert len(a_revs) >= 2 and len(b_revs) >= 1, (a_revs, b_revs)
    a1, a2 = a_revs[:2]
    b1 = b_revs[0]
    assert abs((b1 - (a1 + one_way)) - 320) <= 8   # call: Tone B reversal 40 +- 1 ms after A arrives
    assert abs((a2 - (b1 + one_way)) - 320) <= 8   # answer: second Tone A reversal 40 +- 1 ms after B


def test_answer_tone_a_at_least_50ms_before_reversal():
    c, a = Phase2(P2_CALL), Phase2(P2_ANSWER)
    res = run_duplex(c, a, cfg_with("pstn_good"), 8000 * 3)
    x = res.b_tx
    # INFO0a = 49 bits at 600 baud + pulse tails; Tone A then runs >= 50 ms before the reversal
    info_end = int((1 + 49 + 8) * 8000 / 600) + 10
    assert a.info()["my_rev_at"] - info_end >= 400 - 10


# ------------------------------------------------------------------ recovery (Figures 17, 18)
class Deaf:
    """Wraps an endpoint, zeroing its receive input for samples [t0, t1)."""
    def __init__(self, inner, t0, t1):
        self.inner, self.t0, self.t1, self.n = inner, t0, t1, 0

    def process(self, rx):
        idx = self.n + np.arange(len(rx))
        rx = np.where((idx >= self.t0) & (idx < self.t1), 0.0, rx)
        self.n += len(rx)
        return self.inner.process(rx)

    def info(self):
        return self.inner.info()


@pytest.mark.parametrize("v90", [False, True])
def test_recovery_answer_misses_info0c(v90):
    """Figure 17/V.34: answer modem does not receive INFO0c."""
    c = Phase2(P2_CALL, v90=v90)
    a = Deaf(Phase2(P2_ANSWER, v90=v90), 0, 1400)  # hears nothing for the first INFO0c
    run_duplex(c, a, cfg_with("pstn_good", 100), 8000 * 5)
    ci, ai = c.info(), a.info()
    assert ci["ranged"] and ai["ranged"]
    assert ai["sent_frames"] >= 2 and ci["sent_frames"] >= 2  # both repeated INFO0
    assert ai["recoveries"] >= 1
    assert abs(ci["rtd"] - true_rtd(100)) <= 8 and abs(ai["rtd"] - true_rtd(100)) <= 8


@pytest.mark.parametrize("v90", [False, True])
def test_recovery_call_misses_info0a(v90):
    """Figure 18/V.34: call modem does not receive INFO0a."""
    c = Deaf(Phase2(P2_CALL, v90=v90), 0, 1400)
    a = Phase2(P2_ANSWER, v90=v90)
    run_duplex(c, a, cfg_with("pstn_good", 100), 8000 * 5)
    ci, ai = c.info(), a.info()
    assert ci["ranged"] and ai["ranged"]
    assert ci["sent_frames"] >= 2 and ai["sent_frames"] >= 2
    assert ci["recoveries"] >= 1
    assert abs(ci["rtd"] - true_rtd(100)) <= 8 and abs(ai["rtd"] - true_rtd(100)) <= 8


def test_lost_tone_b_reversal_times_out_and_retries():
    """11.2.2.2.2 / 11.2.2.1.3: answer misses the Tone B reversal; both sides retry after 2 s."""
    c = Phase2(P2_CALL)
    # deafen the answer modem around when the Tone B reversal arrives (~0.15-0.3 s in)
    a = Deaf(Phase2(P2_ANSWER), 1600, 4000)
    run_duplex(c, a, cfg_with("pstn_good"), 8000 * 8)
    ci, ai = c.info(), a.info()
    assert ci["ranged"] and ai["ranged"]
    assert ai["recoveries"] >= 1
    assert abs(ci["rtd"] - true_rtd(0)) <= 8 and abs(ai["rtd"] - true_rtd(0)) <= 8


def test_alone_never_ranges():
    from sim.harness import Silence
    c = Phase2(P2_CALL, v90=True)
    run_duplex(c, Silence(), cfg_with("pstn_poor"), 8000 * 4)
    assert not c.info()["ranged"] and c.info()["peer_frames"] == 0


# ------------------------------------------------------------------ V.8 -> phase 2 session
V90_SERVER = menu(modn=items(1, 2), has_pcm=1, pcm_digital=1, has_access=1, acc_digital=1)
V90_CLIENT = menu(modn=items(0, 1, 2, 3, 4, 12), has_pcm=1, pcm_analog=1, has_access=1)
V34_CLIENT = menu(modn=items(1, 3, 4, 12))


@pytest.mark.parametrize("name", ["pi_direct", "pstn_good", "pstn_poor"])
def test_session_v90(name):
    srv, cli = Session(True, V90_SERVER), Session(False, V90_CLIENT)
    res = run_duplex(srv, cli, cfg_with(name, 160), 8000 * 9)
    s, c = srv.info(), cli.info()
    assert s["stage"] in (1, 3) and c["stage"] == 1      # server goes on to phase 3 after phase 2
    assert s["v90"] == 1 and c["v90"] == 1
    assert s["role"] == P2_CALL and c["role"] == P2_ANSWER  # server = digital modem = call role
    assert s["ranged"] and c["ranged"]
    assert abs(s["rtd"] - true_rtd(160)) <= 8 and abs(c["rtd"] - true_rtd(160)) <= 8
    # 75 +- 5 ms of silence between the end of JM and the start of INFO0d (V.8 7.4 / V.34 11.1)
    x = np.abs(res.a_tx)
    p = s["p2_start"]
    last_v8 = np.nonzero(x[:p] > 10.0)[0][-1]
    first_p2 = p + np.nonzero(x[p:] > 10.0)[0][0]
    assert 560 <= first_p2 - last_v8 <= 680


def test_session_v34_fallback():
    srv, cli = Session(True, V90_SERVER), Session(False, V34_CLIENT)
    run_duplex(srv, cli, cfg_with("pstn_good", 80), 8000 * 9)
    s, c = srv.info(), cli.info()
    assert s["v90"] == 0 and c["v90"] == 0
    assert s["role"] == P2_ANSWER and c["role"] == P2_CALL  # plain V.34: V.8 roles carry over
    assert s["ranged"] and c["ranged"]
    assert abs(s["rtd"] - true_rtd(80)) <= 8


# ------------------------------------------------------------------ real-modem behaviour
@pytest.mark.parametrize("delay", [0, 200, 600])
def test_call_side_ranges_when_answer_starts_l1(delay):
    """A real V.90 analogue modem (Dreamcast, 2026-11-27) starts L1 right after its 10 ms of Tone A
    following the second reversal; our answer side now does the same."""
    c, a = Phase2(P2_CALL, v90=True), Phase2(P2_ANSWER, v90=True)
    run_duplex(c, a, cfg_with("pstn_good", delay), 8000 * 4)
    ci = c.info()
    assert ci["ranged"] and ci["recoveries"] == 0
    assert abs(ci["rtd"] - true_rtd(delay)) <= 8, ci["rtd"]


# ------------------------------------------------------------------ probing + INFO1 (V.90 9.2.x.1.5-9)
@pytest.mark.parametrize("name", list(PRESETS))
@pytest.mark.parametrize("delay", [0, 400])
def test_full_phase2_v90(name, delay):
    c, a = Phase2(P2_CALL, v90=True), Phase2(P2_ANSWER, v90=True)
    run_duplex(c, a, cfg_with(name, delay), 8000 * 6)
    ci, ai = c.info(), a.info()
    assert ci["status"] == P2_DONE and ai["status"] == P2_DONE, (ci, ai)
    assert ci["recoveries"] == 0 and ai["recoveries"] == 0
    assert ci["probe_ok"] and ci["probe_frames"] == 16       # 320 ms of L2, within the 500 ms limit
    assert ai["probe_ok"] and ai["probe_frames"] == 16
    # INFO1d as sent equals INFO1d as received, and the analogue side's INFO1a as received
    assert np.array_equal(c.bits(1), a.bits(2)) and info_check(c.bits(1))
    assert np.array_equal(a.bits(1), c.bits(2)) and info_check(c.bits(2))
    i1a = info1av_unpack(c.bits(2))
    assert i1a["mode"] == 6 and i1a["uinfo"] == 100 and 3 <= i1a["sr_a2c"] <= 5
    i1d = info1c_unpack(c.bits(1))
    assert all(r[2] > 0 for r in i1d["rates"])
    assert abs(i1d["freq_offset"]) <= 2


def test_full_phase2_rates_follow_the_line():
    rates = {}
    for name in ("ideal", "pstn_good", "pstn_poor"):
        c, a = Phase2(P2_CALL, v90=True), Phase2(P2_ANSWER, v90=True)
        run_duplex(c, a, cfg_with(name), 8000 * 6)
        rates[name] = info1c_unpack(c.bits(1))["rates"][5][2]       # 3429 baud, projected
    assert rates["ideal"] == 14 and rates["ideal"] >= rates["pstn_good"] > rates["pstn_poor"] > 0


def test_full_phase2_v34():
    c, a = Phase2(P2_CALL), Phase2(P2_ANSWER)
    run_duplex(c, a, cfg_with("pstn_good", 100), 8000 * 6)
    assert c.info()["status"] == P2_DONE and a.info()["status"] == P2_DONE
    i1a = info1a_unpack(c.bits(2))                                   # V.34 layout, Table 16
    assert 0 <= i1a["sr_a2c"] <= 5 and 0 <= i1a["sr_c2a"] <= 5 and i1a["rate"][2] > 0


@pytest.mark.parametrize("delay", [0, 400])
def test_second_tone_handshake_turnaround(delay):
    """9.2.1.1.6: Tone B reversal 40 +- 1 ms after the Tone A reversal that follows probing.
    my_rev_at ends up holding the latest reversal of each side."""
    c, a = Phase2(P2_CALL, v90=True), Phase2(P2_ANSWER, v90=True)
    run_duplex(c, a, cfg_with("ideal", delay), 8000 * 6)
    one_way = BLOCK + delay
    assert abs(c.info()["my_rev_at"] - (a.info()["my_rev_at"] + one_way) - 320) <= 8


def test_session_v90_completes_phase2():
    s, c = Session(True, V90_SERVER), Session(False, V90_CLIENT)
    run_duplex(s, c, cfg_with("pstn_good", 100), 8000 * 10)
    assert s.info()["status"] == P2_DONE and c.info()["status"] == P2_DONE
    i1a = info1av_unpack(s.p2_bits(2))
    assert i1a["mode"] == 6
    assert s.probe()["ok"]
    # phase 3 starts with the analogue modem's choice: upstream symbol rate and UINFO
    assert s.info()["stage"] == 3
    cfg = s.p3_config()
    assert abs(cfg["S"] - [0, 0, 0, 3000, 3200, 8000 * 3 / 7][i1a["sr_a2c"]]) < 1e-6
    assert cfg["uinfo"] == i1a["uinfo"] == 100


REC6 = Path(__file__).resolve().parents[1] / "recordings/6-dreamcast-v90-negotiated-phase2"


@pytest.mark.skipif(not REC6.exists(), reason="recording not present")
def test_dreamcast_recording_gets_tone_b_in_time():
    """Replay the real call: after ranging, SoftV90 must measure the Dreamcast's L1/L2 and start
    Tone B before the Dreamcast's L2 ends (18.74 s; it gave up there because we never answered)."""
    from sim import wavio
    tx = np.asarray(wavio.read(str(REC6 / "softv90-tx.wav")), float)
    rx = np.asarray(wavio.read(str(REC6 / "line-rx.wav")), float)
    start = np.nonzero(np.abs(tx[12 * 8000:]) > 0)[0][0] + 12 * 8000 - 1600   # ANSam - 200 ms
    s = Session(True, V90_SERVER)
    out = np.concatenate([s.process(rx[i:i + 80]) for i in range(start, int(18.8 * 8000), 80)])
    p = s.p2_info()
    assert abs(p["rtd"] - 588) <= 8
    pr = s.probe()
    assert pr["ok"] and pr["nframes"] == 16 and abs(pr["freq_off"]) < 0.05
    m = int(17.95 * 8000) - start
    tone_b = (start + m + np.nonzero(np.abs(out[m:]) > 0)[0][0]) / 8000
    assert 18.3 < tone_b < 18.6, tone_b


def test_info1a_continues_tone_a_without_a_seam():
    """INFO1a must start as the continuation of Tone A (same carrier phase, pulse shaper pre-filled). It
    used to start from an empty shaper at an arbitrary phase: a ~10 ms hole after Tone A (envelope down to
    ~7 %), a 90 deg step, weak first fill bits."""
    c, a = Phase2(P2_CALL), Phase2(P2_ANSWER)
    out = []

    class Cap:
        def __init__(s, o): s.o = o
        def info(s): return s.o.info()
        def process(s, rx):
            y = s.o.process(rx)
            out.append(np.array(y, float))
            return y

    run_duplex(c, Cap(a), cfg_with("pstn_good", 100), 8000 * 6)
    assert c.info()["status"] == P2_DONE and a.info()["status"] == P2_DONE
    tx = np.concatenate(out)
    end = np.nonzero(np.abs(tx) > 1)[0][-1]                 # INFO1a is the answer modem's last signal
    env = np.sqrt(np.convolve(tx ** 2, np.ones(40) / 40, "same"))
    seam = env[end - 933 - 400:end - 150]                   # Tone A, the switch, most of INFO1a
    assert seam.min() > 0.5 * np.median(seam), (seam.min(), np.median(seam))
