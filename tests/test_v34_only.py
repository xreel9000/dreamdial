# SPDX-License-Identifier: MPL-2.0
"""V.34-only answering (GUI speed "33.6k (V.34)"): the softmodem leaves PCM out of its V.8 menu, so even a
V.90-capable caller (the Dreamcast) gets a V.34 call."""
import importlib.util
import os
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "src" / "hw"))

from line import V34_SERVER, V90_SERVER  # noqa: E402
from sim.channel import ChannelConfig  # noqa: E402
from sim.harness import run_duplex  # noqa: E402
from sim.native import Session, items, menu  # noqa: E402

V90_CLIENT = menu(modn=items(0, 1, 2, 3, 4, 12), has_pcm=1, pcm_analog=1, has_access=1)
FS = 8000


def test_v34_menu_offers_no_pcm():
    assert V90_SERVER["has_pcm"] == 1 and V34_SERVER["has_pcm"] == 0
    assert V34_SERVER["modn"] == V90_SERVER["modn"]


def test_v90_caller_gets_a_v34_call():
    c = ChannelConfig.pstn_good()
    c.delay = 100
    srv, cli = Session(True, V34_SERVER), Session(False, V90_CLIENT)
    run_duplex(srv, cli, c, 20 * FS)
    s = srv.info()
    assert s["v90"] == 0 and s["retrains"] == 0
    assert s["stage"] == 5                      # data mode


def test_engine_turns_33600_into_v34_only():
    spec = importlib.util.spec_from_file_location("dreamdial_engine", ROOT / "archive" / "python-app" / "dreamdial_engine.py")
    E = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(E)
    v34 = E.SoftV90Call("10.0.0.1", "10.0.0.2", [], False, False, ata_host="10.0.0.9", down_max=33600).argv
    v90 = E.SoftV90Call("10.0.0.1", "10.0.0.2", [], False, False, ata_host="10.0.0.9", down_max=44000).argv
    assert "--v34-only" in v34 and "--down-max" not in v34
    assert "--v34-only" not in v90 and v90[v90.index("--down-max") + 1] == "44000"
