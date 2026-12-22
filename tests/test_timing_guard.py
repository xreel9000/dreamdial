# SPDX-License-Identifier: MPL-2.0
"""Data-mode timing loop vs a burst of in-band noise (recordings/24, Dreamcast through the Cisco ATA).

At 177.05 s (replay time) a ~3 s noise burst arrives on the upstream (decision SNR 34 -> 27 dB). Before
the collapse guard in phase3.c track_timing_frac, the distorted equaliser's group delay was taken for
clock drift: whole-tap jumps 10 times in 1.7 s, main tap 38 -> 31, and the receiver never recovered
(27.5 dB and +1064 shifts at the end of the call). With the guard the loop holds through the burst and
the upstream is back to ~36 dB after our renegotiation at ~180 s."""
import ctypes as C
import os
import sys

import pytest

ROOT = os.path.join(os.path.dirname(__file__), "..")
REC24 = os.path.join(ROOT, "recordings", "24-dreamcast-ata-upstream-noise-burst")


@pytest.mark.skipif(not os.path.exists(os.path.join(REC24, "line-rx.wav")), reason="recording 24 missing")
def test_recording_24_noise_burst_does_not_walk_the_equaliser():
    sys.path.insert(0, os.path.join(ROOT, "src", "hw"))
    import line as L
    from sim.native import lib
    lib.sv_p3rx_tguard.argtypes = [C.c_void_p, C.POINTER(C.c_long)]
    seen = {}

    def on_block(e):
        if not (e.link and e.link.data):
            return
        t = e.n / 8000
        u = e.link.sess.p4().up_info()
        if 175.0 <= t < 177.0:
            seen.setdefault("before", u["snr"])
        if t >= 195.0:
            g = (C.c_long * 3)()
            lib.sv_p3rx_tguard(e.link.sess.p4().rx.h, g)
            seen.setdefault("after", (u["snr"], u["t_shifts"], g[1]))

    eng = L.LineEngine(L.ReplayLine(REC24), L.LineConfig(up_max=14, up3429=True), 196.0,
                       on_block=on_block, record=False)
    eng.run()
    snr, shifts, freezes = seen["after"]
    assert seen["before"] > 33.5
    assert freezes >= 1                    # the burst froze the loop
    assert abs(shifts) <= 2                # no runaway walk (old code: dozens by now)
    assert snr > 34.0                      # recovered (old code: 27.5)
