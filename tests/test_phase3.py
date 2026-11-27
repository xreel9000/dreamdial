"""V.90 phase 3, digital-modem receive side: S / S-bar / PP / TRN / Ja and the DIL descriptor."""
from pathlib import Path

import numpy as np
import pytest

from sim import native as N
from sim import wavio
from sim.channel import ChannelConfig
from sim.harness import run_duplex

REC7 = Path(__file__).resolve().parents[1] / "recordings/7-dreamcast-phase2-complete/line-rx.wav"
PRESETS = {"ideal": ChannelConfig.ideal, "pi_direct": ChannelConfig.pi_direct,
           "pstn_good": ChannelConfig.pstn_good, "pstn_poor": ChannelConfig.pstn_poor}
RATES = {3000: 3000 * 3 / 5, 3200: 3200 * 4 / 7, 3429: 8000 * 3 / 7 * 4 / 7}   # low carriers


def make_dil(n=119, seed=0):
    rng = np.random.default_rng(seed)
    return dict(n=n, lsp=127, ltp=126, h=[30, 30, 23, 23, 23, 23, 12, 9], ref=[93] * 8,
                ucode=[int(u) for u in rng.integers(0, 128, n)],
                sp=[int(b) for b in rng.integers(0, 2, 127)], tp=[int(b) for b in rng.integers(0, 2, 126)])


# ------------------------------------------------------------------ DIL descriptor
@pytest.mark.parametrize("n", [0, 1, 2, 119, 255])
def test_dil_roundtrip(n):
    d = make_dil(n, seed=n)
    if n == 0:
        d.update(lsp=1, ltp=1, sp=[0], tp=[0])
    bits = N.dil_pack(d)
    assert len(bits) % 2 == 0 and all(bits[:17] == 1) and bits[17] == 0
    ln, out = N.dil_parse(bits)
    assert ln == len(bits)
    assert out == d


def test_dil_parse_rejects_and_waits():
    bits = N.dil_pack(make_dil())
    assert len(bits) == 1498                       # same length as the Dreamcast's descriptor
    assert N.dil_parse(bits[:1000])[0] == 0        # needs more bits
    bad = bits.copy(); bad[600] ^= 1
    assert N.dil_parse(bad)[0] == -1               # CRC
    bad = bits.copy(); bad[17 + 17 * 5] = 1
    assert N.dil_parse(bad)[0] == -1               # start bit


# ------------------------------------------------------------------ real Dreamcast
@pytest.mark.skipif(not REC7.exists(), reason="recording not present")
def test_dreamcast_phase3_ja():
    rx = np.asarray(wavio.read(str(REC7)), float)
    s0 = int(17.15 * 8000)                         # just after its INFO1a
    r = N.P3Rx()
    r.process(rx[s0:])
    i = r.info()
    assert i["state"] == 6 and i["dil_count"] >= 3
    assert abs(17.15 + i["s_at"] / 6400 - 17.205) < 0.003
    assert abs(17.15 + i["st"] / 6400 - 17.253) < 0.002
    assert i["trn0"] == 289                        # the Dreamcast leaves one symbol after PP
    assert i["pp_snr"] > 38 and i["snr"] > 35
    d = r.dil()
    assert (d["n"], d["lsp"], d["ltp"]) == (119, 127, 126)
    assert d["h"] == [30, 30, 23, 23, 23, 23, 12, 9] and d["ref"] == [93] * 8
    assert d["ucode"] == list(range(1, 119)) + [0]


# ------------------------------------------------------------------ simulation
@pytest.mark.parametrize("name", list(PRESETS))
def test_sim_phase3_over_channels(name):
    dil = make_dil()
    cfg = PRESETS[name]()
    cfg.delay = 150
    rx, tx = N.P3Rx(), N.P3ATx(dil, amp=3000.0, ntrn=1024)
    run_duplex(rx, tx, cfg, 8000 * 3)
    i = rx.info()
    assert i["state"] == 6, i
    assert rx.dil() == dil
    assert i["trn0"] == 288
    # a linear equaliser lands a few dB under the probe's MMSE-DFE estimate for the same channel
    # (measured: ideal 49, pi_direct 39, pstn_good 28, pstn_poor 14.5 dB)
    assert i["snr"] > {"ideal": 40, "pi_direct": 33, "pstn_good": 24, "pstn_poor": 11}[name], i


@pytest.mark.parametrize("S", list(RATES))
def test_sim_phase3_symbol_rates(S):
    dil = make_dil(40, seed=S)
    rx, tx = N.P3Rx(S=float(S), fc=RATES[S]), N.P3ATx(dil, S=float(S), fc=RATES[S], ntrn=600)
    run_duplex(rx, tx, ChannelConfig.pi_direct(), 8000 * 2)
    assert rx.info()["state"] == 6 and rx.dil() == dil


def test_guard_tone_is_not_s():
    t = np.arange(8000) / 8000
    r = N.P3Rx()
    r.process(2000 * np.cos(2 * np.pi * 1800 * t) + 2000 * np.cos(2 * np.pi * 2400 * t))
    assert r.info()["state"] == 0
