# SPDX-License-Identifier: MPL-2.0
"""Replay a recording and trace the upstream (V.34) receiver in data mode.

Prints SNR, timing shifts, equaliser group delay / centroid / peak tap and the carrier loop state
every STEP seconds, then PPP frame counts (good/bad FCS) of the decoded upstream.

    python3 src/hw/upreplay.py recordings/17-dreamcast-ppp-carrier-loop-150s [STEP] 
    TKP=0 python3 src/hw/upreplay.py ...               # old whole-T/2 shifts (default: fractional timing)
    NOEC=1 python3 src/hw/upreplay.py ...             # turn the echo canceller off once data mode starts
    MU=0.3 LEAK=3e-5 python3 src/hw/upreplay.py ...   # override data-mode NLMS step / tap leakage
    UPMAX=13 [UP3429=1] python3 src/hw/upreplay.py ... # must match the call's --up-max / --up3429
                                                       # (default 12/0 = recordings 10-19; from 22 on: UPMAX=14 UP3429=1)
"""
import os, sys
from pathlib import Path
HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent)); sys.path.insert(0, str(HERE))
import ctypes as C
import numpy as np
import line as L
from line import LineEngine, ReplayLine, LineConfig
import pppbridge as PB
from sim.native import lib

L.log = PB.log = lambda m: None
rec = sys.argv[1] if len(sys.argv) > 1 else "recordings/17-dreamcast-ppp-carrier-loop-150s"
step = float(sys.argv[2]) if len(sys.argv) > 2 else 5
MU, LEAK = os.environ.get("MU"), os.environ.get("LEAK")
TKP, TKI = os.environ.get("TKP"), os.environ.get("TKI")
lib.sv_p3rx_pll.argtypes = [C.c_void_p, C.POINTER(C.c_double)]
lib.sv_p3rx_eq_taps.argtypes = [C.c_void_p, C.POINTER(C.c_double), C.c_int]
lib.sv_p4d_set_up_leak.argtypes = [C.c_void_p, C.c_double]
lib.sv_p4d_set_up_timing.argtypes = [C.c_void_p, C.c_double, C.c_double]
lib.sv_p3rx_timing.argtypes = [C.c_void_p, C.POINTER(C.c_double)]

eng = LineEngine(ReplayLine(rec), LineConfig(up_max=int(os.environ.get("UPMAX", 12)),
                                             up3429=bool(int(os.environ.get("UP3429", 0)))), record=False)
S = int(8000 * step)
rows = []
ec_off = False


def on_block(e):
    if not e.link:
        return
    if not e.link.data:
        try:
            p4 = e.link.sess.p4()
            if MU: lib.sv_p4d_set_up_mu(p4.h, float(MU))
            if LEAK: lib.sv_p4d_set_up_leak(p4.h, float(LEAK))
            if TKP or TKI: lib.sv_p4d_set_up_timing(p4.h, float(TKP or -1), float(TKI or -1))
        except Exception:
            pass
        return
    global ec_off
    if os.environ.get("NOEC") and not ec_off:          # data mode without the (frozen) echo canceller
        lib.sv_sess_use_ec.argtypes = [C.c_void_p, C.c_int]
        lib.sv_sess_use_ec(e.link.sess.h, 0); ec_off = True
    if e.n % S:
        return
    p4 = e.link.sess.p4(); u = p4.up_info()
    pll = (C.c_double * 2)(); lib.sv_p3rx_pll(p4.rx.h, pll)
    buf = (C.c_double * 200)(); n = lib.sv_p3rx_eq_taps(p4.rx.h, buf, 100)
    w = np.array(buf[:2 * n:2]) + 1j * np.array(buf[1:2 * n:2]); i = np.arange(n)
    W0 = w.sum(); gd = np.real(np.sum(i * w) * np.conj(W0)) / abs(W0) ** 2
    cen = np.sum(i * abs(w) ** 2) / np.sum(abs(w) ** 2)
    tm = (C.c_double * 2)(); lib.sv_p3rx_timing(p4.rx.h, tm)
    rows.append(f"{e.n / 8000:6.1f}s SNR {u['snr']:5.1f} sh {u['t_shifts']:+3d} ta {tm[0]:+6.2f} ppm {tm[1]:+6.1f} gd {gd:6.2f} cen {cen:5.2f} "
                f"pk {np.argmax(abs(w)):2d} ph {pll[0]:+8.2f} fr {pll[1] * 1e6:8.1f} urad/sym")


sn = PB.HdlcSniffer("up", 0)
eng.on_upstream = lambda e, data: sn.feed(data)
eng.on_block = on_block
eng.run()
print("\n".join(rows))
print(sn.summary())
