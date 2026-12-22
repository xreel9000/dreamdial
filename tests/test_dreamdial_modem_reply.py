# SPDX-License-Identifier: MPL-2.0
"""DreamDial Python engine: AT replies must be read as whole lines. Matching on a half-arrived line
cut the Lenovo's "CONNECT 33600" down to "CONNECT" (seen 2026-12-12: the C engine got the speed,
the Python engine never had), so the download shaper fell back to 28800."""
import importlib.util
import os

import pytest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
_spec = importlib.util.spec_from_file_location("dreamdial_engine", os.path.join(ROOT, "archive", "python-app", "dreamdial_engine.py"))
D = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(D)


class FakePort:
    """Hands out one chunk per read(), like a modem that sends a reply in pieces."""

    def __init__(self, chunks):
        self.chunks = list(chunks)
        self.written = b""

    def write(self, data):
        self.written += data

    def read(self, timeout):
        return self.chunks.pop(0) if self.chunks and timeout else b""


def modem(chunks):
    m = D.Modem.__new__(D.Modem)
    m.port = FakePort(chunks)
    return m


def test_connect_speed_split_across_reads():
    m = modem([b"\r\nCONNECT", b" 33600", b"\r\n"])
    assert m.command("ATA", timeout=2, ignore=(b"OK",)) == b"CONNECT 33600"
    assert D.connect_line_rate(b"CONNECT 33600") == 33600


def test_ok_and_error_still_end_commands():
    assert modem([b"\r\nO", b"K\r\n"]).command("ATZ0", timeout=2) == b"OK"
    with pytest.raises(IOError, match="ERROR"):
        modem([b"\r\nERR", b"OR\r\n"]).command("ATZ0", timeout=2)


def test_unfinished_line_times_out():
    with pytest.raises(IOError, match="timeout"):
        modem([b"\r\nCONNECT 336"]).command("ATA", timeout=0.3)
