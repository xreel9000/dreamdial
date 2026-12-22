# SPDX-License-Identifier: MPL-2.0
import numpy as np
import pytest

from sim import FS
from sim.channel import ChannelConfig
from sim.harness import Silence, run_duplex
from sim.native import V21Rx, V21Tx

PRESETS = {"ideal": ChannelConfig.ideal, "pi": ChannelConfig.pi_direct,
           "good": ChannelConfig.pstn_good, "poor": ChannelConfig.pstn_poor}


def payload(n, seed=1):
    rng = np.random.default_rng(seed)
    return np.concatenate([np.ones(10, np.uint8), rng.integers(0, 2, n).astype(np.uint8)])


def find_offset(sent, got, max_off=40):
    """Receiver may miss the first bits; find where `got` starts inside `sent`."""
    probe = got[20:120]
    for off in range(max_off):
        if np.array_equal(sent[off + 20: off + 120], probe):
            return off
    return None


@pytest.mark.parametrize("high", [False, True])
def test_tone_frequencies(high):
    t = V21Tx(np.array([1] * 400 + [0] * 400), high)
    x = t.process(np.zeros(8000))
    f = np.fft.rfftfreq(2000, 1 / FS)
    # first 1.0 s -> mark for the first 400 bits=1.33 s: look at 0.1..0.9 s
    seg = x[800:7200]
    spec = np.abs(np.fft.rfft(seg * np.hanning(len(seg))))
    f = np.fft.rfftfreq(len(seg), 1 / FS)
    assert abs(f[np.argmax(spec)] - (1650 if high else 980)) < 3


@pytest.mark.parametrize("high", [False, True])
@pytest.mark.parametrize("name", list(PRESETS))
def test_loopback_ber(name, high):
    bits = payload(600)
    tx, rx = V21Tx(bits, high), V21Rx(high)
    n = int(len(bits) * FS / 300) + 4000
    run_duplex(tx, rx, PRESETS[name](), n)
    got = rx.bits
    assert rx.carrier_events >= 1
    off = find_offset(bits, got)
    assert off is not None, "could not align received bits"
    m = min(len(got), len(bits) - off) - 25
    assert m > 400
    assert np.array_equal(got[:m], bits[off:off + m])


def test_no_carrier_on_silence_and_noise():
    rx = V21Rx(False)
    cfg = ChannelConfig.pstn_poor()
    run_duplex(Silence(), rx, cfg, 40000)
    assert rx.carrier_events == 0 and len(rx.bits) == 0


def test_wrong_band_ignored():
    # low-band signal must not be seen by a high-band receiver
    bits = payload(300)
    rx = V21Rx(True)
    run_duplex(V21Tx(bits, False), rx, ChannelConfig.pstn_good(), 30000)
    assert rx.carrier_events == 0


def test_bit_rate_and_timing_drift():
    # long run: no bit slips over ~6 s of data
    bits = payload(1800, seed=7)
    tx, rx = V21Tx(bits, False), V21Rx(False)
    run_duplex(tx, rx, ChannelConfig.pstn_good(), int(len(bits) * FS / 300) + 4000)
    got = rx.bits
    off = find_offset(bits, got)
    m = min(len(got), len(bits) - off) - 25
    assert m > 1700 and np.array_equal(got[:m], bits[off:off + m])
