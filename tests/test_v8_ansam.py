# SPDX-License-Identifier: MPL-2.0
import numpy as np

from sim import FS
from sim.channel import ChannelConfig
from sim.harness import Silence, Tone, run_duplex
from sim.native import AnsamTx, AnsRx


def gen(n):
    return AnsamTx(8000.0).process(np.zeros(n))


def test_ansam_spectrum_and_am():
    x = gen(3200)  # 0.4 s, before the first phase reversal
    spec = np.abs(np.fft.rfft(x * np.hanning(len(x))))
    f = np.fft.rfftfreq(len(x), 1 / FS)
    peak = spec[np.argmin(abs(f - 2100))]
    assert abs(f[np.argmax(spec)] - 2100) < 3
    side = max(spec[np.argmin(abs(f - 2085))], spec[np.argmin(abs(f - 2115))])
    # depth 0.2 -> each sideband is 0.1 of the carrier = -20 dB
    assert abs(20 * np.log10(side / peak) + 20) < 2.5


def test_ansam_envelope_depth():
    x = gen(8000)
    # envelope via 2100 Hz quadrature demod
    t = np.arange(len(x)) / FS
    i = x * np.cos(2 * np.pi * 2100 * t)
    q = x * np.sin(2 * np.pi * 2100 * t)
    k = np.ones(80) / 80
    env = 2 * np.hypot(np.convolve(i, k, "same"), np.convolve(q, k, "same"))
    env = env[400:3000]
    assert abs((env.max() - env.min()) / (env.max() + env.min()) - 0.2) < 0.03


def test_ansam_phase_reversal_every_450ms():
    x = gen(3600 * 3)
    t = np.arange(len(x)) / FS
    z = x * np.exp(-2j * np.pi * 2100 * t)
    k = np.ones(160) / 160
    ph = np.angle(np.convolve(z, k, "same"))
    def seg(a, b):
        return np.angle(np.mean(np.exp(1j * ph[a:b])))
    s0, s1, s2 = seg(1000, 2600), seg(3600 + 1000, 3600 + 2600), seg(7200 + 1000, 7200 + 2600)
    d = lambda a, b: abs(np.angle(np.exp(1j * (a - b))))
    assert abs(d(s0, s1) - np.pi) < 0.3
    assert abs(d(s1, s2) - np.pi) < 0.3


def test_detect_through_channels():
    for cfg in (ChannelConfig.ideal(), ChannelConfig.pi_direct(),
                ChannelConfig.pstn_good(), ChannelConfig.pstn_poor()):
        rx = AnsRx()
        run_duplex(AnsamTx(6000.0), rx, cfg, 4000)
        assert rx.detected


def test_no_false_detection():
    for src in (Silence(), Tone(1000), Tone(2300), Tone(2000)):
        rx = AnsRx()
        run_duplex(src, rx, ChannelConfig.pstn_poor(), 16000)
        assert not rx.detected
    # noise only
    rx = AnsRx()
    cfg = ChannelConfig.pstn_poor()
    cfg.down.noise_dbfs = -30.0
    run_duplex(Silence(), rx, cfg, 80000)
    assert not rx.detected
