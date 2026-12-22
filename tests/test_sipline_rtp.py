# SPDX-License-Identifier: MPL-2.0
"""sipline.Rtp receive statistics: arrival gaps are logged with their place in the received stream."""
import os
import socket
import sys
import time

sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", "src", "hw"))
import sipline  # noqa: E402


def _pkt(seq, ts):
    return bytes([0x80, sipline.PCMU]) + seq.to_bytes(2, "big") + ts.to_bytes(4, "big") + b"\0\0\0\1" + bytes(160)


def test_gap_is_logged_at_its_stream_position(monkeypatch):
    lines = []
    monkeypatch.setattr(sipline, "log", lines.append)
    r = sipline.Rtp("127.0.0.1", 0)
    port = r.sock.getsockname()[1]
    tx = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        for i in range(10):                                   # 10 packets queued before the "answer"
            tx.sendto(_pkt(i, 160 * i), ("127.0.0.1", port))
        time.sleep(0.2)
        assert r.flush() == 1600                              # pre-answer backlog dropped
        for i in range(10, 35):                               # 25 packets = 0.5 s, then a 120 ms hole
            tx.sendto(_pkt(i, 160 * i), ("127.0.0.1", port))
            time.sleep(0.001)
        time.sleep(0.12)
        tx.sendto(_pkt(35, 160 * 35), ("127.0.0.1", port))
        time.sleep(0.2)
    finally:
        tx.close()
        r.close()
    gaps = [l for l in lines if "arrival gap" in l]
    # the pause before the answer is a gap too (at stream 0: its packets were flushed), then the hole
    assert len(gaps) == 2 and r.gaps == 2, lines
    assert gaps[0].endswith("at rx stream 0.00 s"), gaps[0]
    assert gaps[1].endswith("at rx stream 0.50 s"), gaps[1]  # after the 25 packets kept, not the 35 sent
    s, _ = r.report()
    assert "(2 over 40 ms)" in s
