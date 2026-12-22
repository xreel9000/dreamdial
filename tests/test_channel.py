# SPDX-License-Identifier: MPL-2.0
import numpy as np

from sim import FS
from sim.channel import Channel, ChannelConfig, EchoConfig, PathConfig, rms_dbfs
from sim.harness import Silence, Tone, run_duplex


def tone(f, n=16000, amp=8000.0):
    return amp * np.sin(2 * np.pi * f * np.arange(n) / FS)


def gain_db(f, cfg):
    ch = Channel(cfg)
    x = tone(f)
    _, b_rx = ch.process(x, np.zeros_like(x))
    return rms_dbfs(b_rx[4000:]) - rms_dbfs(x[4000:])


def test_ideal_passthrough():
    ch = Channel(ChannelConfig.ideal())
    x = tone(1000)
    a_rx, b_rx = ch.process(x, x)
    assert np.allclose(b_rx, np.rint(x))
    assert np.allclose(a_rx, np.rint(x))


def test_bandlimit_response():
    cfg = ChannelConfig()
    assert abs(gain_db(1000, cfg)) < 1.0
    assert abs(gain_db(2000, cfg)) < 1.0
    assert gain_db(50, cfg) < -35
    assert gain_db(3900, cfg) < -25


def test_loss():
    cfg = ChannelConfig(down=PathConfig(loss_db=6.0), bandlimit=False)
    assert abs(gain_db(1000, cfg) + 6.0) < 0.1


def test_noise_level():
    cfg = ChannelConfig(down=PathConfig(noise_dbfs=-50.0), bandlimit=False)
    ch = Channel(cfg)
    z = np.zeros(80000)
    _, b_rx = ch.process(z, z)
    assert abs(rms_dbfs(b_rx) + 50.0) < 0.3


def test_echo_delay_and_level():
    cfg = ChannelConfig(bandlimit=False, echo_a=EchoConfig(erl_db=20.0, delay=7))
    ch = Channel(cfg)
    imp = np.zeros(100)
    imp[0] = 20000.0
    a_rx, _ = ch.process(imp, np.zeros(100))
    assert np.argmax(np.abs(a_rx)) == 7
    assert abs(a_rx[7] - 2000.0) <= 1


def test_block_size_invariance():
    cfg = ChannelConfig.pstn_good()
    x = tone(1200, 4000) + tone(2500, 4000, 3000)
    y = tone(700, 4000)
    # noise draws differ by call pattern, so compare with noise disabled
    cfg.down.noise_dbfs = cfg.up.noise_dbfs = None
    one = Channel(cfg).process(x, y)
    c = Channel(cfg)
    parts = [c.process(x[i:i + 80], y[i:i + 80]) for i in range(0, 4000, 80)]
    for k in (0, 1):
        assert np.array_equal(one[k], np.concatenate([p[k] for p in parts]))


def test_seed_determinism():
    x = tone(1000, 2000)
    a = Channel(ChannelConfig.pstn_poor()).process(x, x)
    b = Channel(ChannelConfig.pstn_poor()).process(x, x)
    assert np.array_equal(a[0], b[0]) and np.array_equal(a[1], b[1])


def test_harness_loopback_tone():
    res = run_duplex(Tone(1000), Silence(), ChannelConfig.pi_direct(), 16000)
    # steady state, phase-insensitive: least-squares fit of a 1 kHz sin/cos
    y = res.b_rx[4000:]
    t = np.arange(len(y)) / FS
    basis = np.stack([np.sin(2 * np.pi * 1000 * t), np.cos(2 * np.pi * 1000 * t)], axis=1)
    coef, *_ = np.linalg.lstsq(basis, y, rcond=None)
    fit = basis @ coef
    assert 10 * np.log10(np.sum(fit ** 2) / np.sum((y - fit) ** 2)) > 40
    assert len(res.b_rx) == 16000
