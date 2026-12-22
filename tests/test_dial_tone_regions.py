# SPDX-License-Identifier: MPL-2.0
"""Dial tone regions: dreamdial, the softmodem (src/hw/line.py) and dreamdial-core agree, and each
region's tone has the right frequencies and level."""
import importlib.util
import os
import re
import sys

import numpy as np

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
_spec = importlib.util.spec_from_file_location("dreamdial_engine", os.path.join(ROOT, "archive", "python-app", "dreamdial_engine.py"))
D = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(D)
sys.path.insert(0, os.path.join(ROOT, "src", "hw"))
import line as L  # noqa: E402


def core_regions():
    src = open(os.path.join(ROOT, "dreamdial-core", "src", "modem", "modem.c")).read()
    out = {}
    for name, f1, f2 in re.findall(r'\{\s*"([a-z-]+)",\s*"[^"]*",\s*([\d.]+),\s*([\d.]+)\s*\}', src):
        out[name] = tuple(float(f) for f in (f1, f2) if float(f) > 0)
    return out


def test_same_regions_everywhere():
    core = core_regions()
    assert core == {k: v[1] for k, v in D.DIAL_TONE_REGIONS.items()}
    assert core == {k: tuple(float(f) for f in v) for k, v in L.DIAL_TONES.items()}
    gui = open(os.path.join(ROOT, "archive", "python-app", "dreamdial_gui.py")).read()
    assert "DIAL_TONE_REGIONS = (%s)" % ", ".join('"%s"' % k for k in core) in gui


def test_old_names():
    assert D.dial_tone_region("standard") == "north-america"
    assert D.dial_tone_region("recording") == "north-america"
    assert D.dial_tone_region("japan") == "japan"
    assert D.dial_tone_region("mars") is None


def peaks(pcm8):
    x = np.frombuffer(pcm8, dtype=np.uint8).astype(float) - 128
    spec = np.abs(np.fft.rfft(x)) / len(x) * 2          # 1 s -> 1 Hz bins
    return {i for i in np.nonzero(spec > 1.0)[0]}, spec


def test_tones_have_region_frequencies_and_level():
    for name, (_, freqs) in D.DIAL_TONE_REGIONS.items():
        pcm = D.load_dial_tone(name)
        assert len(pcm) == 8000
        found, spec = peaks(pcm)
        assert found == {int(f) for f in freqs}, name
        dbm0 = -13.0 + (3.0 if len(freqs) == 1 else 0.0)
        amp = 127.5 * D.DBM0_FULL_SCALE * 10 ** (dbm0 / 20)
        for f in freqs:
            assert abs(spec[int(f)] - amp) < 1.0, name   # 8-bit rounding


def test_softmodem_tone_matches():
    for name, freqs in L.DIAL_TONES.items():
        lvl = L.dial_tone_level(name)
        assert lvl == (-10.0 if len(freqs) == 1 else -13.0)
        x = L.dial_tone(lvl, name)
        spec = np.abs(np.fft.rfft(x)) / len(x) * 2
        assert set(np.nonzero(spec > 10)[0]) == set(freqs), name
    assert L.dial_tone_level("uk", -20.0) == -20.0
