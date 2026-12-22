# SPDX-License-Identifier: MPL-2.0
import numpy as np
import pytest

from sim import FS
from sim.channel import ChannelConfig
from sim.harness import run_duplex
from sim.native import (CALLF_DATA, DONE, FAILED, V8Answer, V8Call, items, menu, menu_decode,
                        menu_encode, sequence_bits)

V90_SERVER = menu(modn=items(1, 2), has_pcm=1, pcm_digital=1, has_access=1, acc_digital=1)
V90_CLIENT = menu(modn=items(0, 1, 2, 3, 4, 12), has_pcm=1, pcm_analog=1, has_access=1)
V34_CLIENT = menu(modn=items(1, 3, 4, 12))
V34_SERVER = menu(modn=items(1, 2))
V32_ONLY_CLIENT = menu(modn=items(3, 4))


# ------------------------------------------------------------ coding
def test_known_octets():
    # data call function: tag 0001 (b0=1), b6,b7 set => 0xC1; V.34 FD only: tag 5 | b6 => 0x45
    o = menu_encode(menu(modn=items(1)))
    assert o[0] == 0xC1 and o[1] == 0x45 and len(o) == 2
    # PCM present (b5): 0x65; pcm0 digital: tag 7 | b6 => 0x47; access digital: tag 13 | b7 => 0x8D
    o = menu_encode(menu(modn=items(1), has_pcm=1, pcm_digital=1, has_access=1, acc_digital=1))
    assert list(o) == [0xC1, 0x65, 0x47, 0x8D]


def test_extension_octets():
    o = menu_encode(menu(modn=items(1, 3, 4, 12)))
    assert len(o) == 4  # callf, modn0, modn1, modn2
    assert o[2] & 0x10 and o[3] & 0x10  # extension octets have b4 = 1
    assert o[2] == 0x10 | 0b011  # items 3,4 -> b0,b1
    assert o[3] == 0x10 | (1 << 7)  # item 12 -> b7


def test_no_hdlc_flag_simulation():
    for m in (V90_SERVER, V90_CLIENT, V34_CLIENT, menu(modn=items(*range(1, 13)), has_pcm=1,
                                                       pcm_analog=1, pcm_digital=1, pcm_v91=1,
                                                       has_access=1, acc_call_cell=1, acc_digital=1,
                                                       has_prot=1, lapm=1)):
        bits = "".join(map(str, sequence_bits(menu_encode(m))[20:]))
        assert "01111110" not in bits


@pytest.mark.parametrize("m", [V90_SERVER, V90_CLIENT, V34_CLIENT, V32_ONLY_CLIENT,
                               menu(modn=items(1, 2), has_prot=1, lapm=1)])
def test_roundtrip(m):
    d = menu_decode(menu_encode(m))
    for k, v in m.items():
        if k in ("modn_octets",):
            continue
        if k == "modn":
            v |= 1 if m["has_pcm"] else 0
        assert d[k] == v, k


def test_sequence_framing():
    bits = sequence_bits(bytes([0xC1, 0x45]))
    assert list(bits[:10]) == [1] * 10
    assert list(bits[10:20]) == [0, 0, 0, 0, 0, 0, 1, 1, 1, 1]
    assert list(bits[20:30]) == [0] + [1, 0, 0, 0, 0, 0, 1, 1] + [1]  # 0xC1 LSB first


# ------------------------------------------------------------ procedure
def negotiate(server_caps, client_menu, cfg, te=4000, n=8000 * 12):
    srv, cli = V8Answer(server_caps), V8Call(client_menu, te=te)
    res = run_duplex(srv, cli, cfg, n)
    return srv, cli, res


PRESETS = {"ideal": ChannelConfig.ideal, "pi": ChannelConfig.pi_direct,
           "good": ChannelConfig.pstn_good, "poor": ChannelConfig.pstn_poor}


@pytest.mark.parametrize("name", list(PRESETS))
def test_v90_negotiation(name):
    srv, cli, _ = negotiate(V90_SERVER, V90_CLIENT, PRESETS[name]())
    assert srv.status == DONE and cli.status == DONE
    assert srv.selected[0] and cli.selected[0]  # PCM negotiated on both sides
    # server saw the client's CM; client saw the server's JM
    assert srv.peer["has_pcm"] and srv.peer["pcm_analog"]
    assert cli.peer["has_pcm"] and cli.peer["pcm_digital"] and not cli.peer["pcm_analog"]
    assert cli.peer["acc_digital"] == 1


@pytest.mark.parametrize("name", list(PRESETS))
def test_v34_fallback_for_non_pcm_client(name):
    srv, cli, _ = negotiate(V90_SERVER, V34_CLIENT, PRESETS[name]())
    assert srv.status == DONE and cli.status == DONE
    assert srv.selected == (False, 1) and cli.selected == (False, 1)
    assert not cli.peer["has_pcm"]


def test_v90_client_but_v34_only_server():
    srv, cli, _ = negotiate(V34_SERVER, V90_CLIENT, ChannelConfig.pstn_good())
    assert srv.status == DONE and cli.status == DONE
    assert cli.selected == (False, 1)


def test_no_common_mode_fails():
    srv, cli, _ = negotiate(V90_SERVER, V32_ONLY_CLIENT, ChannelConfig.pstn_good())
    assert srv.status == FAILED and cli.status == FAILED
    assert srv.selected == (False, -1)


def test_timing_matches_v8():
    # Te = 0.5 s minimum; whole exchange should finish within a few seconds
    srv, cli, res = negotiate(V90_SERVER, V90_CLIENT, ChannelConfig.pstn_good(), te=4000)
    assert srv.status == DONE
    a = res.a_tx
    nz = np.nonzero(np.abs(a) > 1)[0]
    assert nz[0] >= 1600 - 1  # silent >= 0.2 s before ANSam
    assert nz[0] < 1700
    # call side silent for >= 1 s then Te before CM
    b = res.b_tx
    nzb = np.nonzero(np.abs(b) > 1)[0]
    assert nzb[0] >= 8000 + 4000
    # both ends silent at the end (75 ms gap, then handed to next phase)
    assert np.max(np.abs(a[-4000:])) == 0 and np.max(np.abs(b[-4000:])) == 0


def test_server_alone_times_out():
    srv = V8Answer(V90_SERVER)
    for _ in range(0, 8000 * 8, 80):
        srv.process(np.zeros(80))
    assert srv.status == FAILED


def test_ansam_has_phase_reversals_in_v8_exchange():
    srv, cli, res = negotiate(V90_SERVER, V90_CLIENT, ChannelConfig.ideal())
    a = res.a_tx[1600:1600 + 3600 * 2]
    t = np.arange(len(a)) / FS
    z = a * np.exp(-2j * np.pi * 2100 * t)
    k = np.ones(160) / 160
    ph = np.angle(np.convolve(z, k, "same"))
    s0 = np.angle(np.mean(np.exp(1j * ph[1000:2600])))
    s1 = np.angle(np.mean(np.exp(1j * ph[3600 + 1000:3600 + 2600])))
    assert abs(abs(np.angle(np.exp(1j * (s0 - s1)))) - np.pi) < 0.3


# ------------------------------------------------------------ real-caller quirks
DREAMCAST_CM = bytes.fromhex("c16513940d2710")   # captured from a NA Dreamcast, 2026-11-27


def _frames(octets):
    return [b for o in octets for b in [0] + [(o >> i) & 1 for i in range(8)] + [1]]


def _scripted_caller(stretched_sync=True, cj=True, n_cm=6):
    """CM with the sync zero run stretched to 7 bits (as a Dreamcast's V.21 arrived through the
    Apple modem), followed directly by CJ."""
    sync = [0] * (7 if stretched_sync else 6) + [1] * 4
    bits = [1] * 300
    for _ in range(n_cm):
        bits += [1] * 10 + sync + _frames(DREAMCAST_CM)
    if cj:
        bits += _frames([0, 0, 0])
    return np.array(bits, dtype=np.uint8)


def _run_answer(bits, secs=8.0, stop_carrier=False):
    from sim.native import V21Tx
    srv, cli = V8Answer(V90_SERVER), V21Tx(bits)
    for n in range(0, int(secs * FS), 80):
        tx = cli.process(np.zeros(80))
        if stop_carrier and cli.sent >= len(bits):
            tx = np.zeros(80)                             # caller goes silent after its last bit
        srv.process(tx)
    return srv


def test_stretched_sync_and_cj_are_accepted():
    srv = _run_answer(_scripted_caller())
    assert srv.status == DONE
    assert srv.selected == (True, 1)                      # V.90 (PCM) with V.34 duplex
    assert srv.peer["pcm_analog"] == 1


def test_cm_carrier_loss_ends_jm_without_cj():
    srv = _run_answer(_scripted_caller(cj=False), stop_carrier=True)
    assert srv.status == DONE
