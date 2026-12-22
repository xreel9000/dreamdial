# SPDX-License-Identifier: MPL-2.0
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


# ------------------------------------------------------------------ PCM side (V.90 8.4)
def test_ucode_linear_matches_table1():
    table = {0: 0, 1: 8, 15: 120, 16: 132, 31: 372, 32: 396, 47: 876, 48: 924, 63: 1884, 64: 1980,
             79: 3900, 80: 4092, 93: 7420, 95: 7932, 96: 8316, 111: 15996, 112: 16764, 127: 32124}
    assert {u: N.ucode_linear(u) for u in table} == table


def test_jd_frame():
    b = N.jd_pack(rates=0b1010101010101010101011, cp16=1, reneg16=0, lookahead=3)
    assert len(b) == 72 and all(b[:17] == 1) and all(b[68:] == 0)
    assert N.jd_parse(b) == (72, dict(rates=0b1010101010101010101011, cp16=1, reneg16=0, lookahead=3))
    bad = b.copy(); bad[40] ^= 1
    assert N.jd_parse(bad)[0] == -1


def run_p3_loop(n_dil, secs, uinfo=93, name="ideal"):
    from p3sim import AnalogSim
    dil = make_dil(n_dil, seed=n_dil)
    srv = N.P3D(uinfo)
    cli = AnalogSim(dil, uinfo, srv.info()["scale"])
    res = run_duplex(srv, cli, PRESETS[name](), int(8000 * secs))
    return srv, cli, res


def test_sd_trn1d_structure():
    srv, cli, res = run_p3_loop(12, 1.2)
    x = res.a_tx
    sc = srv.info()["scale"]
    k0 = np.nonzero(np.abs(x) > 0)[0][0]
    W = N.ucode_linear(93 + 16) * sc
    pat = np.array([1, 0, 1, -1, 0, -1])
    assert np.allclose(x[k0:k0 + 384], np.tile(pat, 64) * W)                 # Sd
    assert np.allclose(x[k0 + 384:k0 + 432], -np.tile(pat, 8) * W)           # Sd-bar
    trn = x[k0 + 432:k0 + 432 + 2040]
    assert np.allclose(np.abs(trn), N.ucode_linear(93) * sc)                 # TRN1d: +-UINFO
    sr, signs = 0, []                                                        # GPC scrambled ones
    for _ in range(2040):
        b = (1 ^ (sr >> 17) ^ (sr >> 22)) & 1
        sr = ((sr << 1) | b) & 0x7FFFFF
        signs.append(b)
    assert np.array_equal(trn > 0, np.array(signs, bool))


@pytest.mark.parametrize("n_dil,secs", [(0, 2.0), (12, 2.5), (119, 5.0)])
def test_full_phase3_loop(n_dil, secs):
    srv, cli, _ = run_p3_loop(n_dil, secs)
    i = srv.info()
    assert N.P3D_STATES[i["state"]] == "DONE", i
    assert cli.jd == dict(rates=(1 << 22) - 1, cp16=0, reneg16=0, lookahead=1)
    assert "jdp" in cli.events
    if n_dil:
        assert cli.dil_ok and i["dil_reps"] >= 1
        assert i["n_rev"] == 3          # S-bar after S (start), after Jd', after the DIL


def test_phase3_fails_without_s():
    """9.3.1.5: no S within 5100 ms + RTD of TRN1d -> retrain (FAILED here)."""
    from p3sim import AnalogSim

    class Mute(AnalogSim):
        def _bits_event(self, n):
            pass                        # never answers Jd

    srv = N.P3D(93)
    cli = Mute(make_dil(12), 93, srv.info()["scale"])
    run_duplex(srv, cli, ChannelConfig.ideal(), 8000 * 8)
    i = srv.info()
    assert N.P3D_STATES[i["state"]] == "FAILED" and i["jd_sent"] > 100


@pytest.mark.skipif(not REC7.exists(), reason="recording not present")
def test_dreamcast_session_replay_answers_ja_in_time():
    """Replay the real call through the whole Session: phase 3 must decode the Dreamcast's Ja and
    start Sd well inside the 1.5 s the Dreamcast waits after starting Ja (Ja began ~19.42 s)."""
    tx = np.asarray(wavio.read(str(REC7.parent / "softv90-tx.wav")), float)
    rx = np.asarray(wavio.read(str(REC7)), float)
    start = np.nonzero(np.abs(tx[12 * 8000:]) > 0)[0][0] + 12 * 8000 - 1600   # ANSam - 200 ms
    s = N.Session(True, N.menu(modn=N.items(1, 2), has_pcm=1, pcm_digital=1, has_access=1, acc_digital=1))
    out = np.concatenate([s.process(rx[i:i + 80]) for i in range(start, len(rx) - 80, 80)])
    assert s.info()["stage"] == 3
    cfg = s.p3_config()
    assert cfg["S"] == 3200 and cfg["uinfo"] == 93 and abs(cfg["fc"] - 3200 * 4 / 7) < 1e-6
    assert s.p3().rx.dil()["n"] == 119
    m = int(19.0 * 8000) - start
    sd_at = (start + m + np.nonzero(np.abs(out[m:]) > 0)[0][0]) / 8000
    assert 19.6 < sd_at < 19.9, sd_at


def test_p3d_gives_up_on_silence():
    """No S..Ja from the client (an ATA keeps sending silent RTP): phase 3 must fail after
    P3D_RX_MAX (10 s), so the session retrains or ends instead of waiting for ever."""
    P3D_FAILED, P3D_RX = 9, 0
    srv = N.P3D(93)
    srv.process(np.zeros(79000))
    assert srv.info()["state"] == P3D_RX
    srv.process(np.zeros(2000))
    assert srv.info()["state"] == P3D_FAILED
