"""Line engine + pty bridge on a replayed Dreamcast call (recordings/10), with a fake PPP peer instead of
pppd (no root needed): upstream LCP frames must reach the tty intact, and the peer's answers must be
queued and sent downstream by SoftV90."""
import sys, time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "src" / "hw"))

from line import LineConfig, LineEngine, ReplayLine  # noqa: E402
from pppbridge import HdlcSniffer, PtyBridge, fcs16_ok  # noqa: E402


class SlowStart(PtyBridge):
    """Wait for the peer to open the tty before data flows (the replay runs ~100x real time)."""
    def _start(self, why, eng):
        super()._start(why, eng)
        time.sleep(0.5)


import pytest


@pytest.mark.parametrize("v42", [False, True], ids=["async", "v42bis-default"])
def test_bridge_replay_recording_10(tmp_path, v42):
    got = tmp_path / "peer-rx.bin"
    peer = [sys.executable, str(ROOT / "tests" / "fake_ppp_peer.py"), "{tty}", str(got)]
    br = SlowStart(peer, max_queue=512)
    cfg = LineConfig(down_max=40000, up_max=12, up3429=False)   # as recording 10 was made
    if v42:                                           # pppbridge's default since V.42 + V.42bis went on:
        cfg.v42 = cfg.v42bis = cfg.v42_monitor = True  # this pre-V.42 call must still reach pppd as async
    eng = LineEngine(ReplayLine(str(ROOT / "recordings" / "10-dreamcast-clean-connect-36k")), cfg,
                     on_data_mode=br.on_data_mode, on_upstream=br.on_upstream, on_block=br.on_block,
                     record=False)
    try:
        why = eng.run()
        time.sleep(0.2)
    finally:
        br.close()
    assert "cleardown" in why                         # the Dreamcast's own cleardown ends the recording
    assert br.up.good >= 25 and br.up.bad == 0
    assert br.proc is not None                        # started on the first upstream frame
    # everything upstream reached the peer
    rx = HdlcSniffer("peer")
    rx.feed(got.read_bytes())
    assert rx.good >= 24 and rx.kinds == {"LCP Conf-Req": rx.good}
    # the peer's Conf-Req + Conf-Acks went downstream through SoftV90's async queue
    assert br.down.kinds.get("LCP Conf-Req") == 1 and br.down.kinds.get("LCP Conf-Ack", 0) >= 20
    assert eng.link.sess.txq()["sent"] == eng.link.down_bytes > 0


def test_sniffer_unescapes_and_checks_fcs():
    sys.path.insert(0, str(ROOT / "tests"))
    from fake_ppp_peer import hdlc
    s = HdlcSniffer("t", log_frames=0)
    s.feed(hdlc(b"\xff\x03\xc0\x21\x01\x01\x00\x04") + hdlc(b"\xff\x03\x80\x21\x02\x07\x00\x04"))
    bad = bytearray(hdlc(b"\xff\x03\xc0\x21\x09\x01\x00\x04")); bad[-3] ^= 1
    s.feed(bytes(bad))
    assert s.kinds == {"LCP Conf-Req": 1, "IPCP Conf-Ack": 1} and s.bad == 1
    assert not fcs16_ok(b"\xff\x03\xc0\x21\x01\x01\x00\x04\x00\x00")
