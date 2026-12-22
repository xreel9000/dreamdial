# SPDX-License-Identifier: MPL-2.0
"""Line probing L1/L2 (V.34 10.1.2.4): generator and receiver/analyser (src/modem/probe.c)."""
from pathlib import Path

import numpy as np
import pytest
from scipy import signal

from sim import native as N
from sim import wavio
from sim.channel import ChannelConfig

FS = 8000
PH180 = {300, 1650, 2250, 2700, 3000, 3150, 3300, 3450}   # Table 17: 180 degree tones
REC6 = Path(__file__).resolve().parents[1] / "recordings/6-dreamcast-v90-negotiated-phase2/line-rx.wav"
ALL_CAPS = dict(sr2743=1, sr2800=1, sr3429=1, lo3000=1, hi3000=1, lo3200=1, hi3200=1,
                allow3429=1, c1664=1)


def comb(n, amp=4000.0, df=0.0, ppm=0.0, l1_samples=1280, t0=0):
    """Reference L1 (first l1_samples) + L2 synthesised in Python: per-tone carrier offset df
    and a sample clock error of ppm (all frequencies scale by 1 + ppm*1e-6)."""
    t = (np.arange(n) + t0) / FS
    y = np.zeros(n)
    a = amp / np.sqrt(len(N.PROBE_FREQ))
    for f in N.PROBE_FREQ:
        ph = np.pi if f in PH180 else 0.0
        y += a * np.cos(2 * np.pi * (f * (1 + ppm * 1e-6) + df) * t + ph)
    y[:l1_samples] *= 2.0
    return y


def framed(sig, lead=400, tail=800):
    return np.concatenate([np.zeros(lead), sig, np.zeros(tail)])


def run_rx(x):
    r = N.ProbeRx()
    r.process(x)
    return r


# ------------------------------------------------------------------ generator
def test_generator_levels_and_phases():
    amp = 4000.0
    tx = N.ProbeTx(amp)
    l2 = tx.generate(1600)
    assert np.mean(l2 ** 2) == pytest.approx(amp ** 2 / 2, rel=1e-9)
    l1 = N.ProbeTx(amp).generate(1600, l1=True)
    assert np.mean(l1 ** 2) == pytest.approx(4 * amp ** 2 / 2, rel=1e-9)
    X = np.fft.rfft(l2[:160])
    tone_bins = [f // 50 for f in N.PROBE_FREQ]
    other = np.delete(np.abs(X), tone_bins)
    assert other.max() < 1e-6 * np.abs(X).max()
    for f in N.PROBE_FREQ:
        ph = np.angle(X[f // 50])
        want = np.pi if f in PH180 else 0.0
        assert abs(np.angle(np.exp(1j * (ph - want)))) < 1e-9, f
    # matches the independent Python synthesis sample for sample
    assert np.allclose(l2, comb(1600, amp, l1_samples=0), atol=1e-6)


# ------------------------------------------------------------------ receiver
def test_clean_loopback_segments_and_flat_response():
    tx = N.ProbeTx(4000.0)
    sig = np.concatenate([tx.generate(1280, l1=True), tx.generate(4000)])
    r = run_rx(framed(sig, lead=400))
    st = r.state()
    assert st["state"] == N.PR_END
    assert 400 - 160 < st["l1_at"] <= 400 + 160
    assert 400 + 1280 <= st["l2_at"] <= 400 + 1280 + 320
    assert 400 + 5280 - 160 <= st["end_at"] <= 400 + 5280 + 160
    assert st["n2"] >= 22
    a = r.analyse()
    assert a["ok"] and not a["from_l1"]
    assert abs(a["freq_off"]) < 0.01 and abs(a["ppm"]) < 1
    assert np.abs(a["gain_db"]).max() < 0.05
    assert a["snr_db"].min() > 80
    assert a["level_dbfs"] == pytest.approx(10 * np.log10(4000.0 ** 2 / 32767 ** 2), abs=0.05)
    assert (a["rate"][:, 0] == [9, 11, 11, 12, 13, 14]).all()


@pytest.mark.parametrize("snr_bin_db", [20.0, 30.0, 40.0])
def test_snr_estimate_with_white_noise(snr_bin_db):
    amp = 4000.0
    a_tone = amp / np.sqrt(21)
    # per-tone SNR in a 50 Hz bin = (a^2/2) / (sigma^2 / 80)
    sigma = np.sqrt(a_tone ** 2 / 2 * 80 / 10 ** (snr_bin_db / 10))
    rng = np.random.default_rng(1)
    x = framed(comb(1280 + 4800, amp))
    x = x + rng.normal(0, sigma, len(x))
    a = run_rx(x).analyse()
    assert a["ok"]
    assert np.median(a["snr_db"]) == pytest.approx(snr_bin_db, abs=1.5)
    assert a["snr_eq"][3, 0] == pytest.approx(snr_bin_db - 10 * np.log10(3), abs=1.5)


@pytest.mark.parametrize("df,ppm", [(0.0, 0.0), (0.37, 0.0), (-1.5, 0.0), (0.0, 25.0), (0.2, -10.0), (5.0, 0.0), (-10.0, 40.0)])
def test_frequency_offset_and_drift(df, ppm):
    x = framed(comb(1280 + 4400, df=df, ppm=ppm))
    a = run_rx(x).analyse()
    want = df + 1050 * ppm * 1e-6
    assert a["freq_off"] == pytest.approx(want, abs=0.02)
    assert a["ppm"] == pytest.approx(ppm, abs=1.0)
    # drift must not leak into the noise estimate
    assert a["snr_db"].min() > 60


def test_rolloff_gain_and_preemphasis():
    b, a_ = signal.butter(4, 2600, fs=FS)                  # strong high-frequency loss
    x = signal.lfilter(b, a_, framed(comb(1280 + 4800)))
    a = run_rx(x).analyse()
    w, h = signal.freqz(b, a_, worN=np.array(N.PROBE_FREQ, float), fs=FS)
    want = 20 * np.log10(np.abs(h))
    ref = np.mean([want[i] for i, f in enumerate(N.PROBE_FREQ) if 1050 <= f <= 2100])
    assert np.allclose(a["gain_db"], want - ref, atol=0.2)
    assert a["preemph"][5, 0] > 0 and a["preemph"][0, 0] > 0
    # a flat channel needs none
    flat = run_rx(framed(comb(1280 + 4800))).analyse()
    assert (flat["preemph"][:5] == 0).all()


def test_single_tones_are_not_probing():
    t = np.arange(8000) / FS
    for f in (2100.0, 1050.0, 1200.0):          # ANSam, an in-set tone, Tone B
        st = run_rx(4000 * np.cos(2 * np.pi * f * t)).state()
        assert st["state"] == N.PR_IDLE, f


def test_l2_only_and_l1_fallback():
    # L1 only (L2 missing): analysis falls back to the L1 frames
    tx = N.ProbeTx(4000.0)
    a = run_rx(framed(tx.generate(1280, l1=True))).analyse()
    assert a["ok"] and a["from_l1"] and a["nframes"] >= 4
    # nothing at all
    a = run_rx(np.zeros(4000)).analyse()
    assert not a["ok"]


def test_info1_fill_respects_capabilities():
    x = framed(comb(1280 + 4800))
    r = run_rx(x)
    full = N.info1c_unpack(r.info1(ALL_CAPS))
    assert [rt[2] for rt in full["rates"]] == [9, 11, 11, 12, 13, 14]
    assert full["freq_offset"] == 0
    caps = dict(ALL_CAPS, sr3429=0, sr2743=0, lo3200=0, hi3200=0, c1664=0)
    lim = N.info1c_unpack(r.info1(caps))
    assert [rt[2] for rt in lim["rates"]] == [9, 0, 11, 12, 0, 0]
    assert N.info_check(r.info1(caps))
    # no measurement: frequency offset flagged as unknown, rates are a conservative guess
    nothing = N.info1c_unpack(run_rx(np.zeros(4000)).info1(ALL_CAPS))
    assert nothing["freq_offset"] == -512
    assert all(0 < rt[2] <= 10 for rt in nothing["rates"])


def test_through_channel_simulator():
    from sim.harness import run_duplex

    class Src:
        def __init__(self):
            self.tx, self.n = N.ProbeTx(4000.0), 0

        def process(self, rx):
            out = np.zeros(len(rx))
            for i in range(len(rx)):
                k = self.n + i
                if 800 <= k < 800 + 1280:
                    out[i] = self.tx.generate(1, l1=True)[0]
                elif 2080 <= k < 2080 + 4400:
                    out[i] = self.tx.generate(1)[0]
            self.n += len(rx)
            return out

    rx = N.ProbeRx()
    run_duplex(Src(), rx, ChannelConfig.pstn_good(), 8000)
    a = rx.analyse()
    assert a["ok"] and a["nframes"] >= 20
    assert a["rate"][3].max() >= 10            # >= 24 kbit/s at 3000 baud on a good line


# ------------------------------------------------------------------ real Dreamcast L1/L2
@pytest.mark.skipif(not REC6.exists(), reason="recording not present")
def test_dreamcast_recording():
    x = np.asarray(wavio.read(str(REC6)), float)
    s = int(17.80 * FS)
    r = run_rx(x[s:])
    st = r.state()
    assert abs((st["l1_at"] + s) / FS - 17.92) < 0.03
    assert abs((st["l2_at"] - st["l1_at"]) / FS - 0.18) < 0.03     # 160 ms L1 + straddling frame
    assert st["n2"] >= 28
    a = r.analyse()
    assert a["ok"]
    assert abs(a["freq_off"]) < 0.05
    assert 3 < a["ppm"] < 10                                        # Apple vs Dreamcast clocks
    mid = [s_ for f, s_ in zip(N.PROBE_FREQ, a["snr_db"]) if 1000 <= f <= 3000]
    assert min(mid) > 42
    assert a["gain_db"][-1] < -10                                   # 3750 Hz roll-off
    assert a["rate"][5].max() == 14                                 # 33.6k projected at 3429
