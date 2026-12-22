# SPDX-License-Identifier: MPL-2.0
"""V.90 phase 2 ending in a V.34 INFO1a (V.90 9.2.1.1.8 / 9.2.2.1.9): the digital modem goes on as the
V.34 call modem, the analogue modem as the answer modem. Before the fix the server sat in phase 2 for
ever (Lenovo through the SPA112 at 270+750||150nF, captures 2026-12-05 232148, 2026-12-06 101612 / 103813)."""
import numpy as np

from sim import native as N
from sim.channel import ChannelConfig
from sim.harness import run_duplex
from sim.native import P2_ANSWER, P2_CALL, Session, info1av_unpack, items, menu

V90_SERVER = menu(modn=items(1, 2), has_pcm=1, pcm_digital=1, has_access=1, acc_digital=1)
V90_CLIENT = menu(modn=items(0, 1, 2, 3, 4, 12), has_pcm=1, pcm_analog=1, has_access=1)
FS = 8000


def cfg(delay=100):
    c = ChannelConfig.pstn_good()
    c.delay = delay
    return c


class Rec:
    """keeps what the session transmitted"""
    def __init__(s, o):
        s.o, s.tx = o, []

    def process(s, rx):
        y = s.o.process(rx)
        s.tx.append(np.array(y, float))
        return y


def test_v90_request_still_takes_the_v90_path():
    srv, cli = Session(True, V90_SERVER), Session(False, V90_CLIENT)
    run_duplex(srv, cli, cfg(), 10 * FS)
    s = srv.info()
    assert info1av_unpack(srv.p2_bits(2))["mode"] == 6
    assert s["v90"] == 1 and s["role"] == P2_CALL
    assert s["stage"] == 3 and s["retrains"] == 0


def test_v34_request_enters_v34_and_reaches_data():
    srv, cli = Session(True, V90_SERVER), Session(False, V90_CLIENT)
    cli.set_client_v34()
    run_duplex(srv, cli, cfg(80), 14 * FS)
    s, c = srv.info(), cli.info()
    assert s["v90"] == 1 and c["v90"] == 1                  # phase 2 was V.90
    assert info1av_unpack(srv.p2_bits(2))["mode"] <= 5       # the client asked for V.34
    assert s["role"] == P2_CALL and c["role"] == P2_ANSWER   # digital = V.34 call modem
    assert s["stage"] == 5 and c["stage"] == 5, (s, c)
    vs, vc = srv.v34().info(), cli.v34().info()
    assert vs["state"] == "DATA" and vc["state"] == "DATA", (vs, vc)
    assert s["retrains"] == 0 and c["retrains"] == 0
    assert vs["rate_tx"] >= 14400 and vs["rate_rx"] >= 2400
    # (upstream: INFO1d carries the V.90 upstream projection, so the client may pick 3429 baud, which our
    # V.34 linear-equaliser receiver carries only slowly on a 300-3400 Hz channel - known, see api.c)


def test_invalid_info1a_fails_cleanly_without_retrains():
    srv, cli = Session(True, V90_SERVER), Session(False, V90_CLIENT)
    cli.set_client_v34(2)                                    # bits 37:39 = 7
    srv.set_max_retrains(0)
    run_duplex(srv, cli, cfg(), 10 * FS)
    s = srv.info()
    assert info1av_unpack(srv.p2_bits(2))["mode"] == 7
    assert s["stage"] == 1 and s["status"] == N.P2_FAILED    # line.py ends this as "phase 2 failed"


def test_invalid_info1a_retrains_instead_of_hanging():
    srv, cli = Session(True, V90_SERVER), Session(False, V90_CLIENT)
    cli.set_client_v34(2)
    run_duplex(srv, cli, cfg(), 10 * FS)
    s = srv.info()
    assert s["retrains"] >= 1 and s["retrain_cause"] == 2 and s["retrain_err"] == -5, s


def test_fallback_switch_does_not_touch_the_v90_path():
    """the switch belongs to the analogue side: set on the digital side, the V.90 call is sample-identical"""
    runs = []
    for on in (0, 1):
        srv, cli = Session(True, V90_SERVER), Session(False, V90_CLIENT)
        if on:
            srv.set_client_v34()
        a = Rec(srv)
        run_duplex(a, cli, cfg(), 10 * FS)
        runs.append((np.concatenate(a.tx), srv.info()["stage"], srv.p3_config()))
    assert runs[0][1] == runs[1][1] == 3
    assert runs[0][2] == runs[1][2]
    assert np.array_equal(runs[0][0], runs[1][0])
