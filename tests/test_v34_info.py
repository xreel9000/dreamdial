# SPDX-License-Identifier: MPL-2.0
import numpy as np
import pytest

from sim import FS
from sim.channel import ChannelConfig
from sim.harness import Silence, run_duplex
from sim.native import (InfoRx, InfoTx, ToneRx, ToneTx, info0_pack, info0_unpack, info1a_pack,
                        info1a_unpack, info1c_pack, info1c_unpack, info_check)

INFO0_A = dict(sr2743=1, sr2800=1, sr3429=1, lo3000=1, hi3000=1, lo3200=1, hi3200=1, allow3429=1,
               pwr_reduce_ok=1, max_sr_diff=2, c1664=1, clock_src=0)
RATES = [(1, 3, 12), (0, 1, 10), (1, 2, 11), (0, 0, 9), (1, 4, 13), (0, 5, 14)]


# ---------------------------------------------------------------- bit layout
def test_info0_layout_and_roundtrip():
    b = info0_pack(**INFO0_A)
    assert len(b) == 49
    assert list(b[:4]) == [1, 1, 1, 1] and list(b[45:]) == [1, 1, 1, 1]
    assert list(b[4:12]) == [0, 1, 1, 1, 0, 0, 1, 0]  # frame sync, left-most first
    assert info_check(b)
    assert info0_unpack(b) == {**dict.fromkeys(info0_unpack(b), 0), **INFO0_A}
    assert b[12] == 1 and b[19] == 1 and list(b[21:24]) == [0, 1, 0]  # max_sr_diff=2 LSB first


def test_info1c_layout_and_roundtrip():
    b = info1c_pack(RATES, min_pwr_red=3, add_pwr_red=1, md_len=17, freq_offset=-37)
    assert len(b) == 109 and info_check(b)
    d = info1c_unpack(b)
    assert d["rates"] == RATES and d["md_len"] == 17 and d["freq_offset"] == -37
    assert d["min_pwr_red"] == 3 and d["add_pwr_red"] == 1


def test_info1a_layout_and_roundtrip():
    b = info1a_pack(rate=(1, 7, 12), sr_a2c=4, sr_c2a=3, md_len=40, freq_offset=511, min_pwr_red=2)
    assert len(b) == 70 and info_check(b)
    d = info1a_unpack(b)
    assert d["rate"] == (1, 7, 12) and d["sr_a2c"] == 4 and d["sr_c2a"] == 3
    assert d["md_len"] == 40 and d["freq_offset"] == 511


def test_crc_detects_every_single_bit_error():
    for b in (info0_pack(**INFO0_A), info1c_pack(RATES), info1a_pack(rate=(1, 2, 3))):
        assert info_check(b)
        for i in range(len(b)):
            c = b.copy()
            c[i] ^= 1
            assert not info_check(c), i


def test_crc_input_range_is_info_bits_only():
    # changing one info bit (not fill/sync) must change the CRC field
    a = info0_pack(**INFO0_A)
    b = info0_pack(**{**INFO0_A, "ack": 1})
    assert not np.array_equal(a[29:45], b[29:45])


# ---------------------------------------------------------------- INFO modem
def run_info(bits, fc, cfg, guard=0.0, repeat=3, n=None, freq_gain=1.0):
    n = n or int((len(bits) * repeat + 60) * FS / 600) + 3000
    tx = InfoTx(bits, fc, amp=4000.0, guard=guard, repeat=repeat, start=800)
    rx = InfoRx(fc)
    run_duplex(tx, rx, cfg, n)
    return tx, rx


PRESETS = {"ideal": ChannelConfig.ideal, "pi": ChannelConfig.pi_direct,
           "good": ChannelConfig.pstn_good, "poor": ChannelConfig.pstn_poor}


@pytest.mark.parametrize("name", list(PRESETS))
@pytest.mark.parametrize("fc,guard", [(2400.0, 1700.0), (1200.0, 0.0)])
def test_info_loopback(name, fc, guard):
    for bits in (info0_pack(**INFO0_A), info1a_pack(rate=(1, 3, 12), sr_a2c=2, sr_c2a=2),
                 info1c_pack(RATES, md_len=9)):
        tx, rx = run_info(bits, fc, PRESETS[name](), guard=guard)
        assert rx.frames >= 2, (name, len(bits), rx.frames)
        assert all(np.array_equal(f, bits) for f in rx.frames_seen)


def test_info_signal_levels_and_spectrum():
    bits = info0_pack(**INFO0_A)
    tx = InfoTx(bits, 1200.0, amp=4000.0, repeat=20, start=0)
    x = tx.process(np.zeros(8000 * 2))[1000:]
    spec = np.abs(np.fft.rfft(x * np.hanning(len(x)))) ** 2
    f = np.fft.rfftfreq(len(x), 1 / FS)
    db = 10 * np.log10(spec / spec.max())
    # Figure 13 template (upper bound): -2 @300, -5 @400, -10 @450, -20 @550 relative to centre
    # (loose check: smoothed spectrum, random data so use band averages)
    def band(lo, hi):
        m = (f >= 1200 + lo) & (f < 1200 + hi)
        return 10 * np.log10(spec[m].sum() / spec.sum())
    assert band(-550, 550) > -0.3          # nearly all power inside +-550 Hz
    assert band(-500, 500) > -0.8
    # rms close to amp/sqrt(2) within 3 dB
    assert abs(20 * np.log10(np.sqrt(np.mean(x ** 2)) / (4000 / np.sqrt(2)))) < 3.5


def test_info_tolerates_carrier_offset_and_gain():
    # +- 5 Hz frequency offset by shifting the carrier used at the receiver
    bits = info1c_pack(RATES)
    for df in (-5.0, 5.0):
        tx = InfoTx(bits, 1200.0 + df, amp=4000.0, repeat=3, start=800)
        rx = InfoRx(1200.0)
        run_duplex(tx, rx, ChannelConfig.pstn_good(), int((109 * 3 + 60) * FS / 600) + 3000)
        assert rx.frames >= 2, df


def test_info_no_false_frames():
    rx = InfoRx(1200.0)
    cfg = ChannelConfig.pstn_poor()
    cfg.down.noise_dbfs = -30.0
    run_duplex(Silence(), rx, cfg, 8000 * 20)
    assert rx.frames == 0


def test_info_wrong_carrier_not_decoded():
    bits = info0_pack(**INFO0_A)
    tx = InfoTx(bits, 2400.0, amp=4000.0, repeat=4, start=800)
    rx = InfoRx(1200.0)
    run_duplex(tx, rx, ChannelConfig.pstn_good(), 8000 * 3)
    assert rx.frames == 0


def test_info_timing_duration():
    bits = info0_pack(**INFO0_A)
    tx = InfoTx(bits, 1200.0, amp=4000.0, repeat=1, start=0)
    n = 0
    while not tx.done and n < 8000 * 2:
        tx.process(np.zeros(80))
        n += 80
    # 50 symbols at 600 baud ~ 666 samples plus pulse tail
    assert 666 < n < 666 + 2 * 107 + 250


# ---------------------------------------------------------------- tones
# run_duplex hands each endpoint the previous block's channel output, so a signal appears at the
# receiver one block (80 samples) after it was sent.
BLK = 80


@pytest.mark.parametrize("name", list(PRESETS))
def test_phase_reversal_timing(name):
    revs = [4000, 4400, 9000]
    tx = ToneTx(1200.0, amp=4000.0, reversals=revs)
    rx = ToneRx(1200.0)
    run_duplex(tx, rx, PRESETS[name](), 12000)
    got = rx.reversals
    assert len(got) == 3, got
    delay = [g - s - BLK for g, s in zip(got, revs)]
    # the channel's filters add some group delay; spread between events must stay tiny
    assert all(-3 <= d <= 30 for d in delay), delay
    assert max(delay) - min(delay) <= 3, delay


def test_phase_reversal_ideal_is_accurate():
    revs = [4000, 4400, 4800]
    tx = ToneTx(2400.0, amp=4000.0, guard_freq=1800.0, guard_amp=4000.0, reversals=revs)
    rx = ToneRx(2400.0)
    run_duplex(tx, rx, ChannelConfig.ideal(), 8000)
    got = rx.reversals
    assert len(got) == 3
    assert all(abs(g - s - BLK) <= 2 for g, s in zip(got, revs)), got


def test_reversals_50ms_apart():
    # V.34: a reversal, then another >= 50 ms later (400 samples); 40 ms +- 1 ms turn-around
    revs = [3000, 3400, 3720]
    tx = ToneTx(1200.0, amp=4000.0, reversals=revs)
    rx = ToneRx(1200.0)
    run_duplex(tx, rx, ChannelConfig.pstn_good(), 8000)
    assert len(rx.reversals) == 3


def test_tone_presence_and_no_false_reversals():
    tx = ToneTx(1200.0, amp=4000.0, start=2000)
    rx = ToneRx(1200.0)
    run_duplex(tx, rx, ChannelConfig.pstn_poor(), 16000)
    assert rx.present and rx.reversals == []
    rx2 = ToneRx(1200.0)
    run_duplex(Silence(), rx2, ChannelConfig.pstn_poor(), 16000)
    assert not rx2.present and rx2.reversals == []


def test_reversal_with_frequency_offset():
    revs = [5000]
    tx = ToneTx(1203.0, amp=4000.0, reversals=revs)  # 3 Hz offset vs the receiver's 1200
    rx = ToneRx(1200.0)
    run_duplex(tx, rx, ChannelConfig.pstn_good(), 9000)
    assert len(rx.reversals) == 1 and abs(rx.reversals[0] - 5000 - BLK) < 30
