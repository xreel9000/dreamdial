# SPDX-License-Identifier: MPL-2.0
"""LineEngine ending a V.34 call from our side (stop(), call limit): it must clear the call down (V.34 11.7)
before returning, so the client hangs up cleanly instead of seeing our carrier vanish (the Lenovo logged
RETRAIN FAILURE at every hang-up until 2026-11-30)."""
import sys
from pathlib import Path

import numpy as np

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "src" / "hw"))

from line import BLOCK, LineConfig, LineEngine  # noqa: E402
from sim.channel import Channel, ChannelConfig  # noqa: E402
from sim.native import Session, items, menu  # noqa: E402

V34_CLIENT = menu(modn=items(1, 3, 4, 12))
FS = 8000


class _Answer:
    state = "answer"
    def poll(self, n): pass
    def tx(self, rx, n): return np.zeros(BLOCK)
    def ready(self, n): return True
    def hung_up(self): return False


class SimV34Line:
    """the engine's line: a simulated 33.6k client (Session, V.34 only) behind a PSTN channel"""
    realtime = False

    def __init__(self, gain, secs):
        cfg = ChannelConfig.pstn_good()
        cfg.delay = 80
        self.ch, self.cli, self.gain = Channel(cfg), Session(False, V34_CLIENT), gain
        self.answer, self.left = _Answer(), int(secs * FS)
        self.our_tx, self.rx = np.zeros(BLOCK), np.zeros(BLOCK)

    def read(self):
        if self.left <= 0:
            return None
        self.left -= BLOCK
        cli_tx = self.cli.process(self.cli_rx) if hasattr(self, "cli_rx") else self.cli.process(np.zeros(BLOCK))
        self.rx, self.cli_rx = self.ch.process(self.our_tx, np.asarray(cli_tx, dtype=np.float64))
        return self.rx, None

    def write(self, tx):
        self.our_tx = np.asarray(tx, dtype=np.float64) / self.gain

    def close(self): pass


def _run(stop_after_data, secs=20.0):
    cfg = LineConfig()
    line = SimV34Line(cfg.gain, secs)
    eng = LineEngine(line, cfg, secs=60.0, record=False)
    seen = {}

    def on_block(e):
        if e.link and e.link.data and "data" not in seen:
            seen["data"] = e.n
        if "data" in seen and e.n - seen["data"] >= stop_after_data * FS:
            e.stop("test done")
    eng.on_block = on_block
    why = eng.run()
    return why, eng, line, seen


def test_stop_in_v34_data_mode_clears_down_first():
    why, eng, line, seen = _run(1.0)
    assert "data" in seen, "never reached V.34 data mode"
    assert why == "test done"
    ours, cli = eng.link._sess.v34().info(), line.cli.v34().info()
    assert ours["state"] == "FAILED" and ours["err"] == 7 and ours["clear"] == 1, ours
    assert cli["state"] == "FAILED" and cli["err"] == 7, cli           # the client saw a cleardown
    assert eng.n - eng._end_n < eng.CLEAR_TMO                          # acknowledged, not timed out


def test_stop_before_data_mode_ends_at_once():
    cfg = LineConfig()
    line = SimV34Line(cfg.gain, 10.0)
    eng = LineEngine(line, cfg, secs=60.0, record=False)
    eng.on_block = lambda e: e.stop("early") if e.n >= FS else None
    assert eng.run() == "early"
    assert eng.n <= FS + BLOCK
