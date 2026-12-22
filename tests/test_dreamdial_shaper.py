# SPDX-License-Identifier: MPL-2.0
"""DreamDial download shaper for hardware modems: line speed from the CONNECT result."""
import importlib.util
import os

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
_spec = importlib.util.spec_from_file_location("dreamdial_engine", os.path.join(ROOT, "archive", "python-app", "dreamdial_engine.py"))
D = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(D)


def test_line_speed_from_connect():
    assert D.connect_line_rate(b"CONNECT 31200/ARQ/V34/LAPM/V42BIS") == 31200
    assert D.connect_line_rate(b"CONNECT 26400") == 26400
    assert D.connect_line_rate("CONNECT 33600") == 33600


def test_serial_speed_or_no_speed_is_not_a_line_speed():
    for line in (b"CONNECT", b"CONNECT 57600", b"CONNECT 115200", b"VCON", None):
        assert D.connect_line_rate(line) is None


def test_bandwidth_uses_fallback_when_speed_unknown():
    assert D.shaper_bandwidth(b"CONNECT 31200", 0.85) == (26520, 31200)
    assert D.shaper_bandwidth(b"CONNECT 115200", 0.85) == (int(D.SHAPE_FALLBACK_RATE * 0.85), D.SHAPE_FALLBACK_RATE)


def test_shaper_off_does_nothing():
    D.start_shaper(b"CONNECT 31200", 0, "192.168.2.1", pppd=None)   # returns before touching pppd
