# SPDX-License-Identifier: MPL-2.0
"""Retrains (V.90 9.5.1): instead of giving up, the digital modem goes back to phase 2 on the same call.
It responds when the analogue modem sends Tone A during phases 3 / 4 (9.5.1.2), and starts one itself
(9.5.1.1) when phase 2 / 3 / 4 fails, e.g. a rate renegotiation the client can no longer follow after a
line hit."""
from pathlib import Path

import numpy as np
import pytest

from sim import native as N, wavio
from sim.channel import Channel, ChannelConfig
from sim.native import P2_DONE, Phase2, Session, ToneADetector, ToneRx, items, menu, lib

V90_SERVER = menu(modn=items(1, 2), has_pcm=1, pcm_digital=1, has_access=1, acc_digital=1)
V90_CLIENT = menu(modn=items(0, 1, 2, 3, 4, 12), has_pcm=1, pcm_analog=1, has_access=1)
ROOT = Path(__file__).resolve().parents[1]
FS = 8000


def tone(f, secs, amp, phase=0.0):
    t = np.arange(int(secs * FS)) / FS
    return amp * np.cos(2 * np.pi * f * t + phase)


# ------------------------------------------------------------------ Tone A detector
@pytest.mark.parametrize("guard", [0.0, 0.4467])
def test_tone_a_is_detected_within_80_ms(guard):
    x = np.concatenate([np.zeros(1000), tone(2400, 0.3, 2000) + tone(1800, 0.3, 2000 * guard)])
    on = ToneADetector().run(x)
    assert len(on) == 1 and 1000 + 400 <= on[0] <= 1000 + 640, on      # > 50 ms, at most 80 ms


def test_tone_a_detector_ignores_other_signals():
    rng = np.random.default_rng(1)
    qam_like = np.convolve(rng.normal(0, 3000, 4 * FS), np.hanning(5), "same")    # wideband
    for x in (qam_like, tone(1200, 1, 3000), tone(1800, 1, 3000), tone(2400, 1, 100),
              tone(2400, 1, 2000) + rng.normal(0, 2000, FS)):                     # Tone A under noise
        assert ToneADetector().run(x) == []


@pytest.mark.parametrize("rec", ["18-dreamcast-ppp-300s-stable", "23-dreamcast-v42bis-browsing"])
def test_no_tone_a_in_long_dreamcast_data_mode(rec):
    """Minutes of real data mode (and of our echo) must not look like a retrain request; the only
    Tone A in these calls is the one of the initial phase 2."""
    p = ROOT / "recordings" / rec / "line-rx.wav"
    if not p.exists():
        pytest.skip("recording not present")
    x = np.asarray(wavio.read(str(p)), float)
    on = [t / FS for t in ToneADetector().run(x)]
    assert on and max(on) < 25.0, on


# ------------------------------------------------------------------ retrain against a simulated client
class _P2View(Phase2):
    """the phase 2 object inside a Session (owned by it)"""
    def __init__(self, h):
        self.h, self.start, self.n = h, 0, 0

    def __del__(self):
        pass


class RetrainingClient:
    """V.90 analogue side, V.8 + phase 2 only (it never starts phase 3). After phase 2 it either
    initiates a retrain at `initiate_at` (9.5.2.1: silence, Tone A) or responds to the digital modem's
    Tone B once it lasted 50 ms (9.5.2.2)."""
    def __init__(self, initiate_at=None):
        self.sess, self.n, self.initiate_at = Session(False, V90_CLIENT), 0, initiate_at
        self.toneb, self.b_run, self.p2, self.retrained_at = ToneRx(1200.0), 0, None, None

    def process(self, rx):
        self.n += len(rx)
        if self.p2 is None:
            out = self.sess.process(rx)
            if self.sess.info()["status"] == P2_DONE:
                self.p2 = _P2View(lib.sv_sess_p2(self.sess.h))
            return out
        out = self.p2.process(rx)
        if self.retrained_at is None:
            self.toneb.process(rx)
            self.b_run = self.b_run + len(rx) if self.toneb.present else 0
            if (self.n >= self.initiate_at) if self.initiate_at else self.b_run > 400:
                self.p2.retrain()
                self.retrained_at = self.n
        return out


def run_call(srv, cli, secs, on_block=None, delay=160):
    cfg = ChannelConfig.pstn_good()
    cfg.delay = delay
    ch, a_rx, b_rx, n, trace = Channel(cfg), np.zeros(80), np.zeros(80), 0, []
    while n < secs * FS:
        a_tx, b_tx = srv.process(a_rx), cli.process(b_rx)
        a_rx, b_rx = ch.process(a_tx, b_tx)
        n += 80
        i = srv.info()
        key = (i["stage"], i["status"], i["retrains"])
        if not trace or trace[-1][1] != key:
            trace.append((n, key))
        if on_block:
            on_block(n, i)
    return trace


def test_we_initiate_a_retrain_and_train_again():
    srv, cli = Session(True, V90_SERVER), RetrainingClient()
    asked = []

    def ask(n, i):
        if not asked and n >= 9 * FS and i["stage"] == 3:
            asked.append(srv.retrain())
    trace = run_call(srv, cli, 14, ask)
    i = srv.info()
    assert asked == [True]
    assert i["retrains"] == 1 and i["retrain_cause"] == 2 and i["retrain_err"] == 0
    assert i["stage"] == 3 and srv.p2_info()["status"] == P2_DONE, trace     # phase 2 again, then phase 3
    assert abs(i["rtd"] - 2 * (80 + 160)) <= 8                               # ranging redone
    # 70 ms of silence, then Tone B (9.5.1.1)
    back = [n for n, k in trace if k == (1, 0, 1)][0]
    assert cli.retrained_at is not None and back <= cli.retrained_at


def test_client_tone_a_makes_us_retrain():
    srv, cli = Session(True, V90_SERVER), RetrainingClient(initiate_at=9 * FS)
    trace = run_call(srv, cli, 14)
    i = srv.info()
    assert i["retrains"] == 1 and i["retrain_cause"] == 1, trace
    assert i["stage"] == 3 and srv.p2_info()["status"] == P2_DONE, trace
    back = [n for n, k in trace if k == (1, 0, 1)][0]
    # Tone A starts 70 ms after the client's retrain and arrives one path delay later; > 50 ms of it
    assert 0.11 * FS < back - cli.retrained_at < 0.35 * FS, (back, cli.retrained_at)


def test_retrains_can_be_turned_off():
    srv, cli = Session(True, V90_SERVER), RetrainingClient(initiate_at=9 * FS)
    srv.set_max_retrains(0)
    run_call(srv, cli, 11)
    assert srv.info()["retrains"] == 0 and srv.info()["stage"] == 3
    assert not srv.retrain()


# ------------------------------------------------------------------ real Dreamcast
REC8 = ROOT / "recordings/8-dreamcast-phase3-complete"


@pytest.mark.skipif(not REC8.exists(), reason="recording not present")
def test_dreamcast_rec8_tone_a_starts_a_retrain():
    """recordings/8: the Dreamcast sent CPt for ~2 s waiting for our Ri (phase 4 was not written yet),
    then asked for a retrain with Tone A at ~30.5 s. The Session now answers it."""
    tx = np.asarray(wavio.read(str(REC8 / "softv90-tx.wav")), float)
    rx = np.asarray(wavio.read(str(REC8 / "line-rx.wav")), float)
    start = np.nonzero(np.abs(tx[12 * 8000:]) > 0)[0][0] + 12 * 8000 - 1600
    s = N.Session(True, V90_SERVER)
    at = None
    for i in range(start, len(rx) - 80, 80):
        s.process(rx[i:i + 80])
        if at is None and s.info()["retrains"]:
            at = (i + 80) / FS
    assert at is not None and 30.4 < at < 30.75, at
    assert s.info()["retrain_cause"] == 1


class SteadyToneA:
    """a client stuck in Tone A that never reverses it (the Dreamcast after a failed phase 3, 2026-11-29)"""
    def __init__(self, after):
        self.n, self.after = 0, after

    def process(self, rx):
        t = (self.n + np.arange(len(rx))) / FS
        self.n += len(rx)
        return np.where(t > self.after, 3000 * np.cos(2 * np.pi * 2400 * t), 0.0)


def test_stuck_retrain_falls_back_to_info0d_and_fresh_tone_b():
    srv = Session(True, V90_SERVER)
    cli = RetrainingClient()
    stuck = SteadyToneA(9.5)
    asked, sent0 = [], []

    class Switch:                      # normal client up to phase 3, then only steady Tone A
        def process(self, rx):
            return stuck.process(rx) if asked else cli.process(rx)

    def ask(n, i):
        if not asked and n >= 9 * FS and i["stage"] == 3:
            asked.append(srv.retrain())
            sent0.append(srv.p2_info()["sent_frames"])
    run_call(srv, Switch(), 18, ask)
    p = srv.p2_info()
    assert asked == [True] and srv.info()["stage"] == 1 and srv.info()["retrains"] == 1
    assert p["recoveries"] >= 2                      # INFO0d, then a fresh Tone B (3 s each)
    assert p["sent_frames"] >= 1                     # INFO0d went out again (not in a normal retrain)
