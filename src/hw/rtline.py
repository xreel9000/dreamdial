# SPDX-License-Identifier: MPL-2.0
"""Python side of build/librtline.so (dreamdial-core/src/modem/rtline.c): the live call loop in C.

RtModem replaces AppleModem (applemodem --pipe) for live calls. Before the answer it behaves the same
(read() 80-sample blocks, write() samples: dial tone, DTMF); attach(link) hands the SoftV90 session to
the C DSP thread, which then runs it on every 1 ms USB packet and exchanges the PPP bytes with pppd's
pty itself. Python keeps the recording (rec()), the sniffer copies (up() / down()) and a status
snapshot (SnapSession: the same info() / p3() / p4() / v42_info() / txq() calls as sim.native.Session,
read from a copy the DSP thread refreshes every 10 ms; the live session is not thread-safe).
"""
import ctypes as C
import os

import numpy as np

from sim.native import P4D_KEYS, SESS_INFO_KEYS, UP_KEYS, _cp_out, _v42_dict, v34p_info_dict, lib as _svlib  # noqa: F401 (loads libsoftv90 first)

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
_rt = None


def rtlib():
    global _rt
    if _rt is None:
        _rt = C.CDLL(os.path.join(ROOT, "build", "librtline.so"))
        _rt.rt_open.argtypes = [C.c_char_p, C.c_int, C.c_int, C.c_int, C.c_int, C.c_int]
        _rt.rt_read.argtypes = [C.c_void_p, C.c_int, C.c_int]
        _rt.rt_write.argtypes = [C.c_void_p, C.c_int]
        _rt.rt_attach.argtypes = [C.c_void_p, C.c_double]
        _rt.rt_rec.argtypes = [C.c_void_p, C.c_void_p, C.c_int, C.c_int]
        _rt.rt_up.argtypes = _rt.rt_down.argtypes = [C.c_void_p, C.c_int]
        _rt.rt_set_pty.argtypes = [C.c_int, C.c_int]
        _rt.rt_snap.argtypes = [C.c_void_p] * 10
        _rt.rt_snap_v34.argtypes = [C.c_void_p]
        _rt.rt_lc.argtypes = [C.POINTER(C.c_int), C.POINTER(C.c_long)]
        _rt.rt_stats.argtypes = [C.c_void_p]
        _rt.rt_slip.argtypes = [C.c_long]
        _rt.rt_fake_glitch.argtypes = [C.c_int]
        _rt.rt_clamp_zero.argtypes = [C.c_int]
        _rt.rt_glitch_comp.argtypes = [C.c_long, C.c_long]
    return _rt


STAT_KEYS = ["underrun", "dropped", "trimmed", "held", "armed", "level", "level_min", "level_max",
             "chunks", "dsp_max_us", "dsp_mean_us", "over1ms", "over4ms", "rx_over", "pty_drop", "alive",
             "zero_runs", "zero_at", "zero_len", "rec_empty", "rec_odd", "rec_bad", "usb_err", "rec_pkts",
             "clamped", "clamp_events"]


class _Snap:
    """One consistent copy of the DSP thread's status snapshot."""
    def __init__(self):
        self.info = (C.c_long * 11)(); self.p3 = (C.c_long * 9)(); self.p3d = (C.c_double * 1)()
        self.p4 = (C.c_long * 19)(); self.cp = (C.c_int * 21)(); self.masks = (C.c_uint8 * (12 * 128))()
        self.up = (C.c_double * 18)(); self.v42 = (C.c_long * 32)(); self.txq = (C.c_long * 2)(); self.n = C.c_long()
        self.cp_ok = rtlib().rt_snap(self.info, self.p3, self.p3d, self.p4, self.cp, self.masks, self.up,
                                     self.v42, self.txq, C.byref(self.n))


class _P3View:
    def __init__(self, s): self.s = s
    def info(self):
        keys = ["state", "n_s", "n_rev", "jd_sent", "dil_reps", "dil_syms", "rx_state", "dil_count", "trn1d_at"]
        r = dict(zip(keys, list(self.s.p3))); r["scale"] = self.s.p3d[0]
        return r


class _V34View:
    """stage 5 (V.34 answer mode): the v34p part of the snapshot"""
    def info(self):
        o = (C.c_long * 48)()
        rtlib().rt_snap_v34(o)
        return v34p_info_dict(o)


class _P4View:
    def __init__(self, s): self.s = s
    def info(self): return dict(zip(P4D_KEYS, list(self.s.p4)))
    def cp(self, which):
        if which != 1:
            raise ValueError("the live snapshot only holds the latest CP")
        return _cp_out(self.s.cp, self.s.masks) if self.s.cp_ok > 0 else None
    def up_info(self):
        return dict(zip(UP_KEYS, [float(v) if k in ("snr", "gain", "mp_snr", "delay_ms") else int(v) for k, v in zip(UP_KEYS, self.s.up)]))


class SnapSession:
    """Read-only stand-in for sim.native.Session while the C DSP thread owns the session."""
    def _s(self): return _Snap()
    def info(self):
        s = self._s()
        d = dict(zip(SESS_INFO_KEYS, list(s.info)))
        d["ranged"] = d["stage"] in (1, 3, 4, 5) and d["rtd"] >= 0 and d["status"] in (1, 3)
        return d
    def p3(self): return _P3View(self._s())
    def v34(self): return _V34View()
    def p4(self): return _P4View(self._s())
    def v42_info(self):
        s = self._s()
        return None if s.v42[0] < 0 else _v42_dict(s.v42)
    def txq(self):
        s = self._s()
        return dict(queued=s.txq[0], sent=s.txq[1])


class RtModem:
    """The Apple USB Modem off-hook through librtline (same role as line.AppleModem).
    Latency: CUSHION samples of playback queued ahead + XFERS transfers of NPKT 1 ms packets in flight.
    The cushion only has to cover the DSP thread's worst chunk (0.66 ms on recordings 22/23 once the
    PP alignment was spread out), not Python."""
    CUSHION = 32
    XFERS = 3
    NPKT = 1

    def __init__(self, secs, lc_poll=True, reg26="0xC2", extra=(), out="/tmp/line", log=print):
        self.log, self.attached = log, False
        if extra:
            log(f"rtline: ignoring applemodem options {list(extra)} (use --no-rt for them)")
        r = rtlib().rt_open((out + "-applemodem.log").encode(), int(reg26, 0) if reg26 else -1,
                            200 if lc_poll else 0, self.NPKT, self.XFERS, self.CUSHION)
        if r:
            raise RuntimeError(f"rtline: could not open the Apple USB Modem (error {r}, see {out}-applemodem.log)")
        self.open = True
        self._buf = np.zeros(4096, np.int16); self._tx = np.zeros(4096, np.int16)
        self._by = (C.c_uint8 * 65536)()
        self._last = dict.fromkeys(STAT_KEYS, 0)
        self._lc_logged = None
        log("hook: off-hook (Apple modem)")
        log(f"rtline: Apple modem streaming in-process ({self.XFERS} x {self.NPKT} ms transfers, "
            f"cushion {self.CUSHION / 8:.0f} ms)")

    # --- before the answer (AppleModem interface)
    def read(self, n=80):
        for _ in range(5):
            k = rtlib().rt_read(self._buf.ctypes.data, n, 1000)
            if k == n:
                return self._buf[:n].tobytes()
            if k < 0:
                return None
        return None

    def write(self, tx):
        a = np.clip(np.round(tx), -32767, 32767).astype(np.int16)
        rtlib().rt_write(a.ctypes.data, len(a))

    @property
    def lc(self):
        v, s = C.c_int(), C.c_long(); rtlib().rt_lc(C.byref(v), C.byref(s))
        lc = v.value if v.value >= 0 else None
        if lc is not None and (self._lc_logged is None or (lc > 0) != (self._lc_logged > 0)):
            self.log(f"loop current {lc}")             # changes only (off-hook / hang-up), for the live view
            self._lc_logged = lc
        return lc

    @property
    def lc_seq(self):
        v, s = C.c_int(), C.c_long(); rtlib().rt_lc(C.byref(v), C.byref(s)); return s.value

    # --- answered: the DSP thread runs the session
    def attach(self, sess, gain):
        if rtlib().rt_attach(sess.h, float(gain)):
            raise RuntimeError("rtline: attach failed")
        self.attached = True

    def detach(self):
        if self.attached:
            rtlib().rt_detach()
            self.attached = False

    def rec(self, n=80):
        """-> (rx, tx) float arrays of the next n samples, or None at the end of the stream."""
        for _ in range(5):
            k = rtlib().rt_rec(self._buf.ctypes.data, self._tx.ctypes.data, n, 1000)
            if k == n:
                return self._buf[:n].astype(np.float64), self._tx[:n].astype(np.float64)
            if k < 0:
                return None
        return None

    def up(self):
        k = rtlib().rt_up(self._by, len(self._by)); return bytes(self._by[:k])

    def down(self):
        k = rtlib().rt_down(self._by, len(self._by)); return bytes(self._by[:k])

    def set_pty(self, fd, max_queue):
        rtlib().rt_set_pty(int(fd), int(max_queue))

    def slip(self, n):
        """test: shift the downstream by n samples (> 0 insert zeros, < 0 drop samples)"""
        rtlib().rt_slip(int(n))

    def fake_glitch(self, packets=9):
        """test: the next capture packets become 9 zero samples each, like the modem's glitch"""
        rtlib().rt_fake_glitch(int(packets))

    def glitch_comp(self, play, cap=0):
        """at each absorbed modem glitch: shift the playback by play samples, drop cap more capture samples"""
        rtlib().rt_glitch_comp(int(play), int(cap))

    def clamp_zero(self, on):
        """the glitch fix (default on): oversized all-zero capture packets count as 8 samples"""
        rtlib().rt_clamp_zero(int(bool(on)))

    def stats(self):
        o = (C.c_long * len(STAT_KEYS))(); rtlib().rt_stats(o)
        return dict(zip(STAT_KEYS, list(o)))

    def report(self):
        """log what changed since the last call (underruns, trims); call about once a second"""
        s = self.stats(); last, self._last = self._last, s
        if s["underrun"] != last["underrun"]:
            self.log(f"rtline: playback underrun {s['underrun'] - last['underrun']} samples (total {s['underrun']}), "
                     f"{s['dropped']} late samples dropped to keep the timeline; DSP worst {s['dsp_max_us'] / 1000:.2f} ms")
        if s["rx_over"] != last["rx_over"] or s["pty_drop"] != last["pty_drop"]:
            self.log(f"rtline: capture overflow {s['rx_over']}, pty bytes dropped {s['pty_drop']}")
        if s["clamp_events"] != last["clamp_events"]:
            self.log(f"rtline: modem glitch absorbed: ignored {s['clamped'] - last['clamped']} extra zero samples "
                     f"so the downstream keeps its timing (#{s['clamp_events']})")
        if s["zero_runs"] != last["zero_runs"]:
            self.log(f"rtline: CAPTURE DROPOUT: {s['zero_len']} zero samples from the modem at {s['zero_at'] / 8000:.2f} s "
                     f"of the stream (#{s['zero_runs']}; packets so far: {s['rec_empty']} empty, {s['rec_odd']} odd size, "
                     f"{s['rec_bad']} bad, {s['usb_err']} USB errors; details in -applemodem.log)")
        elif any(s[k] != last[k] for k in ("rec_empty", "rec_odd", "rec_bad", "usb_err")):
            self.log(f"rtline: USB capture packets: {s['rec_empty']} empty, {s['rec_odd']} odd size, {s['rec_bad']} bad, "
                     f"{s['usb_err']} USB errors (of {s['rec_pkts']})")
        if not s["alive"] and last["alive"]:
            self.log("rtline: USB streaming stopped")
        return s

    def close(self):
        if self.open:
            s = self.stats()
            self.detach()
            self.log(f"rtline: DSP {s['chunks']} chunks, mean {s['dsp_mean_us']} us, worst {s['dsp_max_us'] / 1000:.2f} ms "
                     f"({s['over1ms']} over 1 ms, {s['over4ms']} over 4 ms); playback level {s['level_min']}..{s['level_max']} "
                     f"samples while locked; underruns {s['underrun']} samples")
            rtlib().rt_close()
            self.open = False
            self.log("hook: on-hook (Apple modem)")
