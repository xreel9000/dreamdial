# SPDX-License-Identifier: MPL-2.0
"""Reusable line engine: SoftV90 answering a Dreamcast through the Apple USB Modem (or a replayed recording).

Pieces (also used by v90call.py):
  AppleModem      applemodem --pipe subprocess: 8 kHz s16 in/out, loop-current polls, on-hook on close
  Dtmf, dial_tone DTMF detector and the 350+440 Hz dial tone
  DreamcastAnswer off-hook -> dial tone -> digits -> answer, and hang-up detection from loop current
  SoftV90Link     Session wrapper: answer, gain, data mode, upstream read(), downstream write(), end of call
  LineEngine      the per-block loop tying a line source, the answer logic and the link together
  AppleLine / ReplayLine  line sources: the real Apple modem, or line-rx.wav + softv90-tx.wav of a recording
                  (the replay uses the recorded transmit signal as echo reference, as tests/test_v34rx.py)

The engine knows nothing about PPP: the caller gets on_data_mode / on_upstream / on_end callbacks and
calls engine.link.write() for downstream bytes. See pppbridge.py.
"""
import os, re, select, signal, subprocess, sys, termios, threading, time, tty, wave
from dataclasses import dataclass, field

import collections
import numpy as np

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.insert(0, os.path.join(ROOT, "src"))
from sim.native import Session, items, menu  # noqa: E402

FS = 8000
BLOCK = 80
V90_SERVER = menu(modn=items(1, 2), has_pcm=1, pcm_digital=1, has_access=1, acc_digital=1)
V34_SERVER = menu(modn=items(1, 2))      # no PCM offered in V.8: the call goes V.34 (up to 33 600)
T0 = time.time()


LIVE_LOG = os.environ.get("SOFTV90_LIVE_LOG", "/tmp/softv90-live/live.log")   # read by liveview.py; '' = off
_live = None


def _live_write(line):
    """Mirror log lines to LIVE_LOG for the browser live view (src/hw/liveview.py).
    The first call of each process starts a new file, so the viewer sees one call at a time."""
    global _live, LIVE_LOG
    if not LIVE_LOG:
        return
    try:
        if _live is None:
            d = os.path.dirname(LIVE_LOG)
            if not os.path.isdir(d):
                os.makedirs(d, exist_ok=True)
                os.chmod(d, 0o777)            # not sticky: root (pppbridge) and user runs can replace each other's file
            tmp = f"{LIVE_LOG}.{os.getpid()}"
            _live = open(tmp, "w", buffering=1)
            try:
                os.chmod(tmp, 0o666)          # sudo runs and user runs share the file
            except OSError:
                pass
            os.replace(tmp, LIVE_LOG)         # new inode: a viewer finishes the old call first
            _live.write(f"=== start {time.strftime('%Y-%m-%d %H:%M:%S')} {' '.join(sys.argv)}\n")
        _live.write(line + "\n")
    except OSError:
        LIVE_LOG = ""                         # give up for this run; the console log is unaffected


_call_log = None


def start_call_log(path):
    """also write every log line to path (the run's console log next to its recording)"""
    global _call_log
    _call_log = open(path, "a", buffering=1)
    _call_log.write(f"=== {time.strftime('%Y-%m-%d %H:%M:%S')} {' '.join(sys.argv)}\n")


def log(msg):
    line = f"[{time.time() - T0:6.2f}s] {msg}"
    _live_write(line)
    if _call_log:
        try: _call_log.write(line + "\n")
        except OSError: pass
    try:
        print(line, flush=True)
    except OSError:                       # terminal closed mid-call: keep running, keep the recording
        pass


P3D_NAMES = ["rx", "wait", "Sd", "Sd-bar", "TRN1d", "Jd", "Jd'", "DIL", "DONE", "FAILED"]
P3RX_NAMES = ["search", "S", "S-bar", "PP", "TRN", "Ja", "DONE"]


@dataclass
class LineConfig:
    gain: float = 2.0            # SoftV90 output scale before the line (see staircase.py: 2.0 = no overshoot)
    max_pwr: float = -6.5        # INFO0d max transmit power, dBm0
    down_max: int = 0            # Jd downstream cap, bit/s (0 = up to 56 000)
    v34_only: bool = False       # don't offer V.90 at all: V.34 both ways
    up_max: int = 14             # manual upstream ceiling, x 2400 bit/s; per call the line probe decides
    up3429: bool = True          # INFO0d: let the client pick 3429 baud upstream (needed for 33 600)
    info1_pwr_red: int = 0       # experiment: INFO1d minimum power reduction for the client's transmitter (dB)
    info1_add_pwr_red: int = 0   # experiment: INFO1d bits 15:17, extra reduction we tolerate from the client (dB)
    info1_cap: tuple = ()        # experiment: ((sym rate idx 0-5, cap x 2400), ...) on INFO1d projected rates
    info1_carrier: tuple = ()    # experiment: ((sym rate idx 3 or 4, 1 low / 2 high), ...) INFO1d carrier choice
    reg26: str = "0xC2"          # DAA DC termination before off-hook ('' = leave)
    wait: float = 180.0          # max seconds to wait for the Dreamcast to pick up and dial
    dial_tone: bool = True
    dt_dbm0: float = -13.0       # level per tone (one-tone regions: callers add 3 dB, see dial_tone_args)
    dt_region: str = "north-america"
    digit_gap: float = 2.0       # silence that ends the number
    answer_delay: float = 0.5
    blind_after: float = 15.0    # answer anyway this long after off-hook without digits (0 = never)
    v42: bool = False            # V.42 error correction in data mode (detection, LAPM, async fallback)
    v42bis: bool = False         # ... and V.42bis compression when the client asks for it
    v42_monitor: bool = False    # replays: decode the client's I frames without checking acknowledgements
    # TRN1d length in symbols (0 = spec minimum 2040). 2026-11-29 Lenovo sweep (3 calls each): 2040 ->
    # 52 000 x3; 2 s -> 50 667 / 52 000 / 50 667; 3 s -> 2 of 3 at 52 000. A long TRN1d (two-level signal)
    # costs no time (the client waits ~4.2 s after Ja anyway) but did not help and may hurt; the one
    # 53 333 call with 2 s was chance.
    trn1d: int = 0
    trn2d: int = 0               # experiment: TRN2d symbols at start-up (0 = 4080, max 15996)
    rtrn2d: int = 0              # TRN2d symbols in a rate renegotiation (0 = 2040, max 15996 = 2 s)
    reneg_test: float = 0.0      # test: start a rate renegotiation from our side this many s into data mode
    retrain_test: float = 0.0    # test: start a retrain from our side this many s into data mode (V.90 / V.34)
    glitch_test: str = ""        # test "SECS[:nofix]": SECS into data mode fake the modem's 9 x 9-zero-sample glitch
    v34_auto_up: bool = True     # V.34 client: renegotiate once data mode shows the real SNR (v34p auto_up)
    auto_reneg: bool = True      # data mode: upstream SNR > 6 dB under its usual level for 3 s -> we renegotiate
    win_back: bool = False       # experiment: renegotiate when the line is clean again but the downstream stayed low
                                 # (off: the Dreamcast stepped DOWN even on a clean, completed renegotiation, 2026-11-30)
    glitch_comp: str = ""        # "PLAY[:CAP]": at each real modem glitch shift our playback by PLAY samples and
                                 # drop CAP more capture samples (experiment: which keeps the Dreamcast in sync)
    slip_test: str = ""          # test "SECS:N[:UNDO_MS]": SECS into data mode insert N zero samples into the
                                 # playback (downstream shift), optionally removing them again UNDO_MS later
    am_args: list = field(default_factory=list)
    # live calls: the call loop in C (build/librtline.so: USB + SoftV90 + pppd pty threads, ~1 ms chunks)
    # instead of applemodem --pipe + this Python loop (10 ms blocks); see src/hw/rtline.py
    rt: bool = True
    out: str = "/tmp/line"       # prefix for -rx.wav / -tx.wav / -applemodem.log


# ----------------------------------------------------------------------------- DTMF + dial tone
ROWS = (697.0, 770.0, 852.0, 941.0)
COLS = (1209.0, 1336.0, 1477.0, 1633.0)
KEYS = ("123A", "456B", "789C", "*0#D")


class Dtmf:
    """Goertzel DTMF detector: 205-sample window, re-evaluated every 80-sample block.
    A digit counts after 3 consecutive hits (~45 ms) and ends after 3 misses."""
    N = 205

    def __init__(self, min_rms=150.0):
        n = np.arange(self.N)
        self.basis = np.exp(-2j * np.pi * np.outer(ROWS + COLS, n) / FS)
        self.buf = np.zeros(self.N)
        self.min_rms = min_rms
        self.cand, self.hits, self.misses, self.current = None, 0, 0, None
        self.last_key_level = 0.0

    def classify(self, x):
        e_tot = float(np.dot(x, x))
        if e_tot < self.N * self.min_rms ** 2:
            return None
        e = 2.0 * np.abs(self.basis @ x) ** 2 / self.N   # ~= energy of each tone in the window
        r, c = e[:4], e[4:]
        ri, ci = int(np.argmax(r)), int(np.argmax(c))
        if r[ri] + c[ci] < 0.6 * e_tot:                  # most energy must be the two tones
            return None
        if np.sort(r)[-2] > r[ri] / 6 or np.sort(c)[-2] > c[ci] / 6:
            return None
        twist = r[ri] / c[ci]
        if not 1 / 8 < twist < 8:                        # within ~9 dB of each other
            return None
        self.last_key_level = 10 * np.log10(e_tot / self.N / 32768 ** 2 + 1e-12)
        return KEYS[ri][ci]

    def feed(self, block):
        """Returns a digit when one is first confirmed, else None."""
        self.buf = np.concatenate([self.buf[len(block):], block])
        k = self.classify(self.buf)
        if k is not None and k == self.cand:
            self.hits += 1
        else:
            self.cand, self.hits = k, (1 if k else 0)
        if k is None:
            self.misses += 1
            if self.misses >= 3:
                self.current = None
        else:
            self.misses = 0
        if self.cand and self.hits >= 3 and self.current != self.cand:
            self.current = self.cand
            return self.cand
        return None


# Dial tones by region (ITU-T E.180 / E.300 Suppl.); same list as dreamdial and dreamdial-core
DIAL_TONES = {"north-america": (350, 440), "uk": (350, 450), "europe": (425,), "france": (440,), "japan": (400,)}


def dial_tone(dbm0, region="north-america"):
    amp = 32767 * 0.6134 * 10 ** (dbm0 / 20)
    t = np.arange(FS) / FS                               # 1 s, whole cycles of every tone
    return amp * sum(np.sin(2 * np.pi * f * t) for f in DIAL_TONES.get(region, DIAL_TONES["north-america"]))


def dial_tone_level(region, dbm0=None):
    """Level per tone: the standard -13 dBm0, +3 dB for a one-tone region (same total power)."""
    if dbm0 is not None:
        return dbm0
    return -13.0 + (3.0 if len(DIAL_TONES.get(region, (0, 0))) == 1 else 0.0)


def dtmf_selftest():
    rng = np.random.default_rng(1)
    det, got = Dtmf(), ""
    seq = "5551234#"
    sig = [np.zeros(4000)]
    for k in seq:
        ri = [i for i, row in enumerate(KEYS) if k in row][0]; ci = KEYS[ri].index(k)
        t = np.arange(int(0.08 * FS)) / FS
        sig += [6000 * np.sin(2 * np.pi * ROWS[ri] * t) + 4500 * np.sin(2 * np.pi * COLS[ci] * t),
                np.zeros(int(0.07 * FS))]
    x = np.concatenate(sig + [np.zeros(4000)]) + rng.normal(0, 300, sum(map(len, sig)) + 4000)
    x[:4000] += dial_tone(-13)[:4000]                     # dial tone echo must not trigger
    for i in range(0, len(x) - BLOCK + 1, BLOCK):
        d = det.feed(x[i:i + BLOCK])
        if d: got += d
    print(f"sent {seq!r}, detected {got!r} ->", "OK" if got == seq else "FAIL")
    return got == seq


# ----------------------------------------------------------------------------- applemodem
class AppleModem:
    """build/applemodem --pipe: off-hook on start, 80-sample s16 blocks both ways, on-hook on close."""
    # playback queued ahead of the USB transfers, and transfers in flight (8 ms each). 2026-11-29 Lenovo
    # runs: 40 ms + 4 x 8 ms -> local loop 101 ms, ping 206 ms; 20 ms + 2 x 8 ms -> 63 ms, 172 ms;
    # 10 ms + 2 x 4 ms -> 43 ms, 156 ms (one underrun from the 15 ms PP alignment at the start of phase 3,
    # now 6.6 ms). The timeline is locked, so a stall costs a glitch / V.42 retransmission, not a slip.
    CUSHION = BLOCK
    XFERS = 2
    NPKT = 4

    def __init__(self, secs, lc_poll=True, reg26="0xC2", extra=(), out="/tmp/line"):
        cmd = [os.path.join(ROOT, "build", "applemodem"), "--pipe", "--pipe-target", str(self.CUSHION), "--xfers", str(self.XFERS),
               "--npkt", str(self.NPKT), "-t", str(secs)]
        if lc_poll:
            cmd += ["--lc-poll", "0.2"]
        if reg26:
            cmd += ["--reg-write", f"26={reg26}"]
        # own session: Ctrl+C in the terminal reaches only us; close() hangs up the modem in order
        self.p = subprocess.Popen(cmd + list(extra), stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                  stderr=subprocess.PIPE, bufsize=0, start_new_session=True)
        os.set_blocking(self.p.stdout.fileno(), True)
        self.lc, self.lc_seq = None, 0                    # latest loop current, poll counter
        self.logf = open(out + "-applemodem.log", "w")
        threading.Thread(target=self._stderr, daemon=True).start()
        self.p.stdin.write(bytes(2 * self.CUSHION))     # playback cushion against Python stalls
        # applemodem holds its playback ring at --pipe-target (= CUSHION) until the timeline locks, so
        # start-up stalls neither eat the cushion nor stay in the round trip (they used to add 40-135 ms;
        # the old one-off refill here added another 40 ms)

    def _stderr(self):
        for raw in self.p.stderr:
            line = raw.decode(errors="replace")
            self.logf.write(line); self.logf.flush()
            m = re.match(r"lc (\d+) fdt (\d)", line)
            if m:
                self.lc, self.lc_seq = int(m.group(1)), self.lc_seq + 1
            elif "loop current" in line or "hook:" in line or "error" in line.lower() or "underrun" in line \
                    or "latency trim" in line:
                log("applemodem: " + line.strip())

    def read(self):
        raw = b""
        while len(raw) < 2 * BLOCK:
            chunk = self.p.stdout.read(2 * BLOCK - len(raw))
            if not chunk: return None
            raw += chunk
        return raw

    def write(self, tx):
        try:
            self.p.stdin.write(np.clip(np.round(tx), -32767, 32767).astype("<i2").tobytes())
        except BrokenPipeError:                          # applemodem gone: read() returns None next
            pass

    def close(self):
        self.p.send_signal(signal.SIGINT)                 # goes on-hook and exits
        threading.Thread(target=lambda: self.p.stdout.read(), daemon=True).start()
        try: self.p.stdin.close()
        except BrokenPipeError: pass
        try: self.p.wait(timeout=5)
        except subprocess.TimeoutExpired: self.p.kill(); log("applemodem had to be killed")


# ----------------------------------------------------------------------------- answering the Dreamcast
class DreamcastAnswer:
    """Series inducer: loop current appears when the Dreamcast picks up. Plays a dial tone, collects
    DTMF digits, says when to answer (state 'answer'), and reports a hang-up (~1 s without current)."""
    def __init__(self, am, cfg):
        self.am, self.cfg, self.state = am, cfg, "wait"
        self.tone = dial_tone(cfg.dt_dbm0, cfg.dt_region) if cfg.dial_tone else np.zeros(FS)
        self.tpos, self.dtmf, self.digits = 0, Dtmf(), ""
        self.offhook_n = self.last_digit_n = self.end_n = None
        self.seen_seq, self.on_count, self.off_count = 0, 0, 0
        self.pulse_breaks = 0
        self.hangup_polls = 5            # loop-current polls (0.2 s) without current = hung up; 15 in data mode

    def start(self):
        log("Apple modem off-hook. Start a dial-up on the Dreamcast now "
            f"(waiting up to {self.cfg.wait:.0f} s for it to pick up)")

    def _poll_lc(self, n):
        if self.am.lc_seq == self.seen_seq: return
        self.seen_seq, lc = self.am.lc_seq, self.am.lc
        if lc > 0:
            self.on_count, self.off_count = self.on_count + 1, 0
        else:
            self.off_count, self.on_count = self.off_count + 1, 0
        if self.state == "wait" and n < 2 * FS and lc > 0:
            # loop current within 2 s of going off-hook: the Dreamcast is still off-hook from the last call
            # (its modem may still be in data mode, retraining). Not a new call: no dial tone, no
            # speaker, until it hangs up.
            self.state = "stale"
            log(f"Dreamcast still off-hook from the last call (loop current {lc}); "
                "waiting for it to hang up before answering again")
        elif self.state == "stale":
            if self.off_count >= 3:
                self.state, self.on_count = "wait", 0
                log("Dreamcast hung up; ready. Start a dial-up on the Dreamcast now")
        elif self.state == "wait" and self.on_count >= 2:
            self.offhook_n = n
            self.state = "dialtone"
            log(f"Dreamcast off-hook (loop current {lc}); "
                + ("playing dial tone" if self.cfg.dial_tone else "sending silence (no dial tone)"))
        elif self.state in ("dialtone", "digits") and self.off_count == 1:
            self.pulse_breaks += 1                        # short breaks could be pulse dialing
        if self.state not in ("wait", "stale"):
            if lc == 0 and self.off_count == 1:
                self._break_n = n
            elif lc > 0 and self.on_count == 1 and getattr(self, "_break_n", None) is not None:
                log(f"loop current back after {(n - self._break_n) / FS:.1f} s without it (line break, not a hang-up)")
                self._break_n = None

    poll = _poll_lc

    def hung_up(self):
        return self.state not in ("wait", "stale") and self.off_count >= self.hangup_polls

    def ready(self, n):
        return self.state == "answer"

    def finish(self):
        pass

    def tx(self, rx, n):
        self._poll_lc(n)
        if self.state in ("wait", "stale"):
            return np.zeros(BLOCK)
        d = self.dtmf.feed(rx)
        if d:
            if not self.digits:
                log("Hearing digits (dial tone stopped)")
            self.digits += d
            self.last_digit_n = n
            log(f"  DTMF '{d}' at {self.dtmf.last_key_level:.1f} dBFS -> number so far {self.digits}")
            self.state = "digits"
        if self.state == "dialtone":
            if self.cfg.blind_after and n - self.offhook_n > self.cfg.blind_after * FS:
                log(f"No digits after {self.cfg.blind_after:.0f} s off-hook "
                    f"(pulse dialing? {self.pulse_breaks} loop breaks seen); answering anyway")
                self.state = "answer"
                return np.zeros(BLOCK)
            i = (self.tpos + np.arange(BLOCK)) % FS
            self.tpos = (self.tpos + BLOCK) % FS
            return self.tone[i]
        if self.state == "digits" and n - self.last_digit_n > self.cfg.digit_gap * FS:
            if self.digits in ("*70", "*69"):
                log(f"Prefix {self.digits}, still listening"); self.digits = ""
                self.last_digit_n = n
            elif self.end_n is None:
                self.end_n = n
                log(f"Dialed number: {self.digits}")
        if self.end_n is not None and n - self.end_n >= self.cfg.answer_delay * FS:
            self.state = "answer"
        return np.zeros(BLOCK)


# ----------------------------------------------------------------------------- SoftV90 link
class SoftV90Link:
    """One answered call. process(rx[, ref]) -> line samples (gain applied). Data mode = phase 4 DATA."""
    def __init__(self, cfg):
        self.cfg = cfg
        mp = max(0, min(31, round((-0.5 - cfg.max_pwr) / 0.5)))
        self.rt = None                                   # RtModem while its DSP thread owns the session
        self._snap = None
        self._sess = Session(True, V34_SERVER if cfg.v34_only else V90_SERVER, d0=dict(tx_pwr=3, max_pwr=mp, up3429=int(cfg.up3429)))
        self.sess.set_up_max(cfg.up_max)
        self.sess.set_down_max(cfg.down_max)
        if cfg.info1_pwr_red:
            self.sess.set_info1_pwr_red(cfg.info1_pwr_red)
            log(f"EXPERIMENT: INFO1d asks the client to lower its transmit power by at least {cfg.info1_pwr_red} dB")
        if cfg.info1_add_pwr_red:
            self.sess.set_info1_add_pwr_red(cfg.info1_add_pwr_red)
            log(f"EXPERIMENT: INFO1d lets the client transmit up to {cfg.info1_add_pwr_red} dB quieter (bits 15:17)")
        for sr, drn in cfg.info1_cap:
            self.sess.set_info1_cap(sr, drn if drn > 0 else -1)      # -1: "cannot be used" (0 = no cap in C)
            log(f"EXPERIMENT: INFO1d projected rate for symbol rate #{sr} "
                + (f"capped at {drn * 2400} bit/s" if drn > 0 else "marked unusable (0)"))
        for sr, which in cfg.info1_carrier:
            self.sess.set_info1_carrier(sr, which)
            log(f"EXPERIMENT: INFO1d tells the client to use the {'high' if which == 2 else 'low'} carrier at "
                f"{(2400, 2743, 2800, 3000, 3200, 3429)[sr]} baud")
        if cfg.trn1d:
            self.sess.set_trn1d(cfg.trn1d)
        if cfg.trn2d:
            self.sess.set_trn2d(cfg.trn2d)
        if cfg.rtrn2d:
            self._sess.set_rtrn2d(cfg.rtrn2d)
        self._sess.set_v34_auto(cfg.v34_auto_up)
        self._reneg_seen = (0, 6, 0, 0, 0)               # (renegs, state, cp_ok, cpp, e) last logged
        if cfg.v42 or cfg.v42bis:
            self.sess.set_v42(True, comp=cfg.v42bis)
            if cfg.v42_monitor:
                self.sess.set_v42_monitor(True)
        self.data, self.ended, self.end_reason = False, False, None
        self.up_bytes = self.down_bytes = 0
        log(f"SoftV90 answering: {'V.34 only (V.90 not offered)' if cfg.v34_only else 'V.90 server'}, INFO0d max power {-0.5 - 0.5 * mp:.1f} dBm0, gain {cfg.gain}"
            + (f", downstream cap {cfg.down_max}" if cfg.down_max else "") + (", V.42 + V.42bis" if cfg.v42bis else ", V.42 on" if cfg.v42 else ""))

    @property
    def sess(self):
        """the session; while the C DSP thread runs it, a read-only snapshot view (rtline.SnapSession)"""
        if self.rt is not None and self.rt.attached:
            if self._snap is None:
                from rtline import SnapSession
                self._snap = SnapSession()
            return self._snap
        return self._sess

    def attach_rt(self, rt):
        """hand the session to librtline's DSP thread (it applies the gain and talks to the pty)"""
        self.rt = rt
        rt.attach(self._sess, self.cfg.gain)

    def process(self, rx, ref=None):
        out = self._sess.process(rx) if ref is None else self._sess.process_ref(rx, ref)
        self._check()
        return out * self.cfg.gain

    RETRAIN_ERR = {-2: "phase 2 failed", -3: "phase 3 failed", -4: "V.34 INFOMARKS recovery got no INFO1c",
                   -5: "INFO1a asked for a mode / symbol rate we cannot run", 1: "bad CPt", 2: "phase 4 timeout", 3: "bad CP",
                   5: "renegotiation timeout"}
    STAGE_NAMES = {0: "V.8", 1: "phase 2 (probing / ranging)", 3: "phase 3 (training)", 4: "phase 4 (rates, then data)",
                   5: "V.34 phases 3-4 (training, rates, then data)"}
    V34_ERR = {1: "no S -> S-bar from the client after our J (phase 3)", 2: "no J from the client (phase 3)",
               3: "no S / S-bar (call role)", 4: "phase 4 timeout (no E from the client)",
               5: "no usable data rate / transmitter parameters", 6: "no usable upstream data rate",
               7: "cleardown (the call ended by V.34 11.7)", 8: "rate renegotiation timeout (no E)"}
    V34_SYM = (2400, 2743, 2800, 3000, 3200, 3429)

    def _check(self):
        i = self.sess.info()
        st = i["stage"]
        if st != getattr(self, "_stage", None):       # for the console and the live view (liveview.html)
            self._stage = st
            if st in (1, 3, 4):
                log(f"SoftV90: phase {2 if st == 1 else st}: {self.STAGE_NAMES[st]}")
            if st == 3:
                self._log_info1()
            elif st == 5:
                v = self.sess.v34().info()
                log(f"SoftV90: {self.STAGE_NAMES[5]}: we send {self.V34_SYM[v['sidx_tx']]} baud on {v['fc_tx']:.0f} Hz, "
                    f"client {self.V34_SYM[v['sidx_rx']]} baud on {v['fc_rx']:.0f} Hz")
            if st == 4:
                self._log_dil()
        rt = i.get("retrains", 0)
        if rt != getattr(self, "_retrains", 0):
            self._retrains = rt
            e = i["retrain_err"]
            err = (f"V.34 {self.V34_ERR.get(-100 - e, 'error %d' % (-100 - e))}" if e <= -100 else
                   self.RETRAIN_ERR.get(e, f"error {e}"))
            why = (f"the client asked (Tone {'B' if st == 1 and getattr(self, '_was_v34', False) else 'A'})"
                   if i["retrain_cause"] == 1 else "requested from our side" if e == 0 else f"ours, after {err}")
            log(f"SoftV90: RETRAIN #{rt} ({why}): back to phase 2 on the same call"
                + (", V.42 link kept" if self.data else ""))
        mk = i.get("marks", 0)
        if mk != getattr(self, "_marks", 0):
            self._marks = mk
            log(f"SoftV90: V.34 PHASE 3 RECOVERY #{mk} (INFOMARKS, 11.3.2): the client did not answer our phase 3, "
                f"asking for its INFO1c again")
        if st == 1 and rt and i["recoveries"] != getattr(self, "_p2_rec", i["recoveries"]):
            log(f"SoftV90: retrain phase 2 recovery #{i['recoveries']} (resent INFO0d / restarted Tone B)")
        self._p2_rec = i["recoveries"]
        if st == 2:
            self._end("V.8 failed / no common mode")
        elif st == 1 and i["status"] == 2:
            self._end("phase 2 failed")
        elif st == 3 and self.sess.p3().info()["state"] == 9:
            self._end("phase 3 failed")
        if st == 5:
            self._was_v34 = True
            self._check_v34()
        if st == 3:                                      # phase 3 step by step (where its ~8.6 s go)
            q = self.sess.p3().info()
            now = (q["state"], q["rx_state"])
            if now != getattr(self, "_p3_seen", None):
                self._p3_seen = now
                log(f"SoftV90: phase 3: we send {P3D_NAMES[q['state']] if q['state'] < len(P3D_NAMES) else q['state']}"
                    f", client {P3RX_NAMES[q['rx_state']] if 0 <= q['rx_state'] < len(P3RX_NAMES) else q['rx_state']}")
        elif st == 4:
            p = self.sess.p4().info()
            if p["state"] == 7:
                err = {1: "bad CPt", 2: "timeout", 3: "bad CP", 4: "cleardown",
                       5: "renegotiation timeout"}.get(p["err"], f"error {p['err']}")
                self._end(f"phase 4 ended: {err}")
            self._log_reneg(p)
            if p["state"] == 6 and self.data and getattr(self, "_data_rt", 0) != rt:
                self._data_rt = rt
                c = self.sess.p4().cp(1)
                rate = (c["drn"] + (20 if c["is_cp"] else 8)) * 8000 / 6 if c else 0
                up = self.sess.p4().up_info()
                log(f"SoftV90: back in DATA MODE after retrain #{rt}, downstream {rate:.0f} bit/s"
                    + (f", upstream {up['rate']} bit/s" if up.get("on") else ""))
            if p["state"] == 6 and not self.data:
                self.data = True
                self._data_rt = rt
                c = self.sess.p4().cp(1)
                rate = (c["drn"] + (20 if c["is_cp"] else 8)) * 8000 / 6 if c else 0
                up = self.sess.p4().up_info()
                log(f"SoftV90: DATA MODE, downstream {rate:.0f} bit/s"
                    + (f", upstream {up['rate']} bit/s" if up.get("on") else "")
                    + f" (receive SNR at MP {up['mp_snr']:.1f} dB -> up to {up['snr_cap'] * 2400} bit/s)")
                if c:                                    # the client's downstream constellations (gain tests)
                    cs = " ".join(f"{len(u)}pt U{u[0]}..{u[-1]}" if u else "0pt" for u in c["consts"])
                    log(f"SoftV90: client CP: drn {c['drn']}, {c['nconst']} constellation(s): {cs}, "
                        f"cidx {c['cidx']}, rates 0x{c['rates']:x}, codec {'A-law' if c['alaw'] else 'u-law'}")
                    for i, u in enumerate(c["consts"]):
                        log(f"SoftV90: client CP constellation {i} Ucodes: {list(u)}")

    def _check_v34(self):
        """V.34 answer mode (stage 5): one line per step, then data mode"""
        v = self.sess.v34().info()
        now = (v["state"], v["peer_j"], v["jp"], min(v["peer_mp"], 1), min(v["peer_mpp"], 1), v["peer_e"])
        last, self._v34_seen = getattr(self, "_v34_seen", None), now
        if now != last:
            what = []
            if last is None or now[0] != last[0]:
                what.append(f"we send {v['state']}")
                if v["state"] == "WAIT" and v["sbar_wait"]:
                    what.append(f"client S -> S-bar {v['sbar_wait'] / 8.0:.0f} ms after our J started (RTD {v['rtd'] / 8.0:.0f} ms)")
                if v["state"] == "FAILED":
                    what.append(f"client S detections so far: {v['rx_n_s']}")
            if v["peer_j"] and (last is None or not last[1]):
                what.append(f"client J ({v['peer_j']}-point phase 4 asked of us)")
            if v["jp"] and (last is None or not last[2]):
                what.append("client J'")
            if v["peer_mp"] and (last is None or not last[3]):
                what.append(f"client MP: max {v['peer_c2a'] * 2400} up / {v['peer_a2c'] * 2400} down, "
                            f"trellis {(16, 32, 64, 0)[v['peer_trellis'] & 3]}-state, "
                            f"{'precoding' if v['peer_type'] else 'no precoding'}, "
                            f"{'non-linear' if v['peer_nonlin'] else 'linear'}, "
                            f"{'expanded' if v['peer_shaping'] else 'minimum'} shaping")
            if v["peer_mpp"] and (last is None or not last[4]):
                what.append("client MP'")
            if v["peer_e"] and (last is None or not last[5]):
                what.append("client E")
            log("SoftV90: V.34: " + ", ".join(what))
        rn = (v["renegs"], v["reneg"])
        last_rn, self._v34_rn = getattr(self, "_v34_rn", (0, 0)), rn
        if rn[1] and not last_rn[1] and v["clear"] and rn[1] == 1:
            log("SoftV90: V.34 CLEARDOWN started by us (renegotiation with zero rates, 11.7)")
        elif rn[1] and not last_rn[1]:
            log(f"SoftV90: V.34 RATE RENEGOTIATION #{rn[0] + 1} started by "
                + ("us" + (" (auto: data-mode SNR allows another upstream rate)" if v["auto_done"] else "") if rn[1] == 1 else "the client")
                + f", upstream {v['rate_rx']} bit/s, downstream {v['rate_tx']} bit/s before")
        if rn[0] > last_rn[0]:
            log(f"SoftV90: back in DATA MODE after V.34 renegotiation #{rn[0]}: downstream {v['rate_tx']} bit/s, "
                f"upstream {v['rate_rx']} bit/s (our MP from data-mode SNR {v['snr_data']:.1f} dB offered "
                f"{v['mp_c2a'] * 2400} up; client MP max {v['peer_c2a'] * 2400} up / {v['peer_a2c'] * 2400} down)")
        if v["state"] == "FAILED":
            self._end("V.34 " + self.V34_ERR.get(v["err"], f"error {v['err']}"))
        elif v["state"] == "DATA" and v["up_on"] and self.data and getattr(self, "_data_rt", 0) != getattr(self, "_retrains", 0):
            self._data_rt = self._retrains
            log(f"SoftV90: back in V.34 DATA MODE after retrain #{self._retrains}: downstream {v['rate_tx']} bit/s, "
                f"upstream {v['rate_rx']} bit/s")
        elif v["state"] == "DATA" and v["up_on"] and not self.data:
            self._data_rt = getattr(self, "_retrains", 0)
            self.data = True
            log(f"SoftV90: DATA MODE, downstream {v['rate_tx']} bit/s, upstream {v['rate_rx']} bit/s (V.34, "
                f"receive SNR at MP {v['snr_mp']:.1f} dB, our MP offered up to {v['mp_c2a'] * 2400} up / "
                f"{v['mp_a2c'] * 2400} down)")

    P4_STATES = {0: "Ri", 1: "Ri-bar", 2: "TRN2d", 3: "MP", 4: "Ed", 5: "B1d", 6: "data", 7: "failed",
                 8: "Rd", 9: "Rd-bar", 10: "silence", 11: "Rt", 12: "Rt-bar"}

    def flowing(self):
        """True while data actually moves on the line: data mode, and not inside a retrain or a rate
        renegotiation (self.data stays True through those, because the V.42 link is kept)."""
        if not self.data or getattr(self, "_retrains", 0) != getattr(self, "_data_rt", 0):
            return False
        try:
            st = self.sess.info()["stage"]
            if st == 4:
                return self.sess.p4().info()["state"] == 6
            if st == 5:
                v = self.sess.v34().info()
                return v["state"] == "DATA" and bool(v["up_on"]) and not v["reneg"]
        except Exception:
            pass
        return False

    def _log_reneg(self, p):
        """rate renegotiation progress, one line per step (they used to show only as the final timeout)"""
        if not p["renegs"]:
            return
        now = (p["renegs"], p["state"], p["cp_ok"], int(p["cpp_at"] > 0), int(p["e_at"] > 0))
        last, self._reneg_seen = self._reneg_seen, now
        if now == last:
            return
        msgs = []
        if now[0] != last[0]:
            msgs.append(f"rate renegotiation #{now[0]} started (sending Rd)")
        elif now[1] != last[1] and now[1] != 3:
            msgs.append(f"renegotiation: sending {self.P4_STATES.get(now[1], now[1])}")
        if now[2] > last[2] and now[0] == last[0] and (now[2] - last[2] > 1 or not getattr(self, "_cp_logged", 0)):
            self._cp_logged = 1
            c = self.sess.p4().cp(1)
            msgs.append(f"renegotiation: CP from the client ({now[2]} so far"
                        + (f", drn {c['drn']}, silence {'yes' if c['silence'] else 'no'}" if c else "") + ")")
        if now[3] and not last[3]:
            msgs.append("renegotiation: CP' received (the client accepted our MP)")
        if now[4] and not last[4]:
            msgs.append("renegotiation: E received")
        if now[1] == 6 and last[1] != 6:
            c = self.sess.p4().cp(1)
            rate = (c["drn"] + (20 if c["is_cp"] else 8)) * 8000 / 6 if c else 0
            msgs.append(f"renegotiation #{now[0]} DONE: back in data mode, downstream {rate:.0f} bit/s")
            self._cp_logged = 0
        for m in msgs:
            log("SoftV90: " + m)

    def _log_info1(self):
        """The upstream symbol rate the client picked (its INFO1a) next to what our INFO1d projected per rate.
        Phase 2 is over, so its bits are fixed: safe to read while the DSP thread runs the session."""
        try:
            from sim import native as N
            p2 = N.lib.sv_sess_p2(self._sess.h)
            ours, theirs = N._p2_bits(p2, 1), N._p2_bits(p2, 2)
            if len(theirs) < 40 or len(ours) < 100:
                return
            a, d = N.info1av_unpack(theirs), N.info1c_unpack(ours)
            sr = a["sr_a2c"]
            proj = ", ".join(f"{b}: {r[2] * 2400}" for b, r in zip(self.V34_SYM, d["rates"]))
            log(f"SoftV90: client picked upstream {self.V34_SYM[sr] if 0 <= sr < 6 else sr} baud "
                f"(our INFO1d projected {proj})")
        except Exception as e:                       # diagnostics only
            log(f"INFO1 log failed: {e}")

    def _log_dil(self):
        """The client's Ja / DIL request (what it asked us to send in phase 3). Replays only for now: in a
        live rt call the session belongs to the DSP thread and the snapshot has no DIL."""
        rx = getattr(self.sess.p3(), "rx", None)
        if rx is None:
            return
        d = rx.dil()
        u = d["ucode"]
        log(f"SoftV90: client DIL request: N={d['n']} LSP={d['lsp']} LTP={d['ltp']} H={d['h']} REF={d['ref']}")
        log(f"SoftV90: client DIL Ucodes ({len(u)}): {u}")
        log(f"SoftV90: client DIL SP={d['sp']} TP={d['tp']}")

    def _end(self, why):
        if not self.ended:
            self.ended, self.end_reason = True, why
            log(f"SoftV90: call over: {why}")

    def read(self):
        """Upstream characters decoded since the last call (bytes; empty before data)."""
        if self.rt is not None and self.rt.attached:
            b = self.rt.up()                             # copies of what the DSP thread sent to the pty
            self.up_bytes += len(b)
            return b
        st = self.sess.info()["stage"]
        if st not in (4, 5):
            return b""
        b = self.sess.p4().read() if st == 4 else self.sess.read()
        self.up_bytes += len(b)
        return b

    def write(self, data):
        """Queue downstream bytes; returns how many were accepted (0 before phase 4)."""
        if self.rt is not None and self.rt.attached:
            raise RuntimeError("librtline feeds the downstream from the pty itself (LineEngine.rt_set_pty)")
        n = self.sess.write(data) if data else 0
        self.down_bytes += n
        return n

    def queued(self):
        return self.sess.txq()["queued"] if self.sess.info()["stage"] in (4, 5) else 0


# ----------------------------------------------------------------------------- line sources
def _modem(cfg):
    """the Apple modem driver for a live line: librtline in-process (default) or applemodem --pipe"""
    if not cfg.rt:
        return AppleModem
    from rtline import RtModem

    def make(secs, **kw):                                # secs: the Python engine enforces the limits
        return RtModem(secs, log=log, **kw)
    return make


class AppleLine:
    """Live: the Apple modem off-hook, waiting for the Dreamcast."""
    realtime = True

    def __init__(self, cfg, secs):
        self.am = _modem(cfg)(cfg.wait + secs + 5, lc_poll=True, reg26=cfg.reg26, extra=cfg.am_args, out=cfg.out)
        self.rt = self.am if cfg.rt else None
        self.answer = DreamcastAnswer(self.am, cfg)
        self.answer.start()

    def read(self):
        """-> (rx block, echo reference or None) or None at the end of the stream."""
        raw = self.am.read()
        return None if raw is None else (np.frombuffer(raw, "<i2").astype(np.float64), None)

    def write(self, tx): self.am.write(tx)
    def close(self): self.am.close()


class ReplayLine:
    """Offline: a recording's line-rx.wav, answered where SoftV90 originally answered (the ANSam start
    in softv90-tx.wav); the recorded transmit signal stays the echo reference, our own output is dropped."""
    realtime = False

    def __init__(self, rec_dir, pace=False):
        from sim import wavio
        self.rx = wavio.read(os.path.join(rec_dir, "line-rx.wav"))
        self.ref = wavio.read(os.path.join(rec_dir, "softv90-tx.wav"))
        idx = np.nonzero(self.ref)[0]
        seg = self.ref[idx[0]:idx[0] + 800]
        if np.sum(np.diff(np.signbit(seg)) != 0) * 10 > 3000:   # ANSam first (Lenovo calls)
            first = idx[0]
        else:                                                    # dial tone, silence, ANSam
            first = idx[np.nonzero(np.diff(idx) > 4000)[0][0] + 1]
        self.pos = max(0, first - 1601)
        self.answer = _ReplayAnswer()
        self.realtime, self.t_start = pace, None
        log(f"replaying {rec_dir}: {len(self.rx) / FS:.1f} s, answering at {self.pos / FS:.2f} s")

    def read(self):
        if self.pos + BLOCK > len(self.rx):
            return None
        if self.realtime:                                # pace like a real line (pppd timers)
            if self.t_start is None:
                self.t_start = time.monotonic() - self.pos / FS
            ahead = self.pos / FS - (time.monotonic() - self.t_start)
            if ahead > 0:
                time.sleep(ahead)
        i = self.pos
        self.pos += BLOCK
        return self.rx[i:i + BLOCK], self.ref[i:i + BLOCK]

    def write(self, tx): pass
    def close(self): pass


class _ReplayAnswer:
    state = "answer"
    def poll(self, n): pass
    def tx(self, rx, n): return np.zeros(BLOCK)
    def ready(self, n): return True
    def hung_up(self): return False


# ----------------------------------------------------------------------------- Lenovo (AT modem) as the caller
class Port:
    def __init__(self, path):
        self.fd = os.open(path, os.O_RDWR | os.O_NOCTTY)
        tty.setraw(self.fd)
        a = termios.tcgetattr(self.fd); a[4] = a[5] = termios.B115200
        termios.tcsetattr(self.fd, termios.TCSANOW, a)
        self.lines, self.stop = [], False

    def write(self, s): os.write(self.fd, s.encode())

    def read(self, t):
        r, _, _ = select.select([self.fd], [], [], t)
        return os.read(self.fd, 4096) if r else b""

    def cmd(self, c, timeout=3.0):
        self.write(c + "\r")
        buf, end = b"", time.time() + timeout
        while time.time() < end and b"OK" not in buf and b"ERROR" not in buf:
            buf += self.read(0.1)
        txt = " ".join(buf.decode(errors="replace").split())
        log(f"lenovo {c!r} -> {txt}")
        return txt

    def monitor(self, handoff=False):
        """Log result lines; after CONNECT, keep every byte (the data the Lenovo received) in self.raw.
        handoff=True: stop reading at CONNECT (someone else, e.g. pppd, takes over the tty)."""
        buf = b""
        self.raw, self.connected = bytearray(), False
        while not self.stop:
            if self.connected and handoff:
                return
            chunk = self.read(0.1)
            if self.connected:
                self.raw += chunk
                continue
            buf += chunk
            while not self.connected and (b"\r" in buf or b"\n" in buf):
                i = min(x for x in (buf.find(b"\r"), buf.find(b"\n")) if x >= 0)
                line, buf = buf[:i].strip(), buf[i + 1:]
                if line:
                    log(f"lenovo says: {line.decode(errors='replace')}")
                    self.lines.append(line)
                    if line.startswith(b"CONNECT"):
                        self.connected = True
                        self.raw += buf.lstrip(b"\r\n")
                        buf = b""



# AT#UD keys (Conexant AT command manual 102184B, table 3-5); values are hex
UD_KEYS = {"1": "call setup result", "2": "multimedia mode", "4": "V.8 CM", "5": "V.8 JM",
           "10": "rx signal power -dBm", "11": "tx signal power -dBm", "12": "noise level -dBm",
           "17": "round trip delay ms", "18": "V.34 INFO bits",
           "20": "tx modulation", "21": "rx modulation", "22": "tx symbol rate", "23": "rx symbol rate",
           "24": "tx carrier Hz", "25": "rx carrier Hz", "26": "initial tx bit/s", "27": "initial rx bit/s",
           "30": "carrier losses", "31": "rate renegotiations", "32": "retrains requested",
           "33": "retrains granted", "34": "final tx bit/s", "35": "final rx bit/s",
           "40": "error control", "41": "EC frame size", "42": "EC timeouts", "43": "EC NAKs",
           "44": "compression", "52": "chars from DTE", "53": "chars to DTE",
           "54": "tx chars lost", "55": "rx chars lost", "60": "termination cause"}
UD_MOD = {"A": "V.32", "B": "V.32bis", "C": "V.34", "E": "V.90/V.92", "1": "V.21", "3": "V.22bis"}


def decode_ud(txt):
    """'DIAG <2A4D3263 0=10 1=0 ...>' -> readable 'name = value' lines (unknown keys kept raw)."""
    out = []
    for m in re.finditer(r"\b([0-9A-Fa-f]{1,2})=(\"[^\"]*\"|[0-9A-Fa-f]+)", txt):
        k, v = m.group(1).upper(), m.group(2)
        name = UD_KEYS.get(k, f"key {k}")
        if v.startswith('"'): val = v
        elif k in ("20", "21"): val = UD_MOD.get(v.upper(), v)
        elif k in ("4", "5", "18", "1", "2", "40", "44", "60"): val = v
        else: val = str(int(v, 16))
        out.append(f"{name} = {val}")
    return out



LENOVO_PLAIN = ("AT\\N0", "AT%C0")          # no V.42, no V.42bis (what the Dreamcast gets from SoftV90 today)
LENOVO_EC = ("AT\\N3", "AT%C1")             # V.42 with fallback, V.42bis


class LenovoModem:
    """The Lenovo USB modem (Conexant, /dev/ttyACM0) dialing blind into the inducer line, for scripted
    tests without a Dreamcast. After CONNECT the tty is left to someone else (pppd); hang_up() escapes,
    hangs up and logs the Lenovo's own view of the call (AT#UD)."""
    def __init__(self, path="/dev/ttyACM0", ec=False, extra=()):
        self.path, self.p = path, Port(path)
        self.p.cmd("ATZ"); self.p.cmd("ATE0V1")
        m = re.search(r"\+GCI:\s*([0-9A-F]{2})", self.p.cmd("AT+GCI?"))
        self.gci0 = m.group(1) if m else None
        self.extra = list(extra)
        for c in self.extra:                           # first: AT+GCI=.. resets settings such as ATW2
            self.p.cmd(c)
        # buffered mode (+ES=1, not 0 = direct mode, which delivered nothing over USB); long carrier wait
        # (our start-up takes ~17 s); report the DCE rate on CONNECT; RTS/CTS flow control
        for c in (LENOVO_EC if ec else LENOVO_PLAIN) + ("AT+ES=%d,0,1" % (3 if ec else 1), "AT+DS=%d" % (3 if ec else 0),
                                                         "AT&K3", "ATS7=120", "ATW2", "AT+ES?"):
            self.p.cmd(c)
        self.p.cmd("AT+MS?")

    def dial(self, number="1"):
        time.sleep(0.5)
        log(f"Lenovo dialing (ATX3DT{number}, blind dial)")
        self.p.write(f"ATX3DT{number}\r")
        threading.Thread(target=self.p.monitor, kwargs=dict(handoff=True), daemon=True).start()

    @property
    def connected(self):
        return getattr(self.p, "connected", False)

    def hang_up(self):
        # pppd had the tty: reopen it fresh (the old descriptor gave EAGAIN after pppd let go of it)
        self.p.stop = True; time.sleep(0.2)
        connected = self.connected
        try: os.close(self.p.fd)
        except OSError: pass
        self.p = Port(self.path)
        self.p.connected = connected
        if self.connected:
            time.sleep(1.2); self.p.write("+++"); time.sleep(1.5)
        else:
            self.p.write("\r"); time.sleep(0.5)          # any character aborts the Lenovo's handshake
        self.p.stop = True; time.sleep(0.2)
        termios.tcflush(self.p.fd, termios.TCIFLUSH)
        self.p.cmd("ATH0")
        if self.gci0 and any(c.upper().startswith("AT+GCI=") for c in self.extra):
            self.p.cmd(f"AT+GCI={self.gci0}")
        ud = self.p.cmd("AT#UD", timeout=5.0)
        for line in decode_ud(ud): log("  lenovo diag: " + line)
        self.p.cmd("AT&V1", timeout=5.0)
        os.close(self.p.fd)


class _TimedAnswer:
    """Answer a fixed time after the start (the Lenovo dials blind, nothing to detect on the line)."""
    def __init__(self, at):
        self.at, self.state = at, "dialing"
    def poll(self, n): pass
    def tx(self, rx, n): return np.zeros(BLOCK)
    def ready(self, n):
        if n >= self.at * FS: self.state = "answer"
        return self.state == "answer"
    def hung_up(self): return False


class LenovoLine:
    """Live: the Apple modem off-hook, the Lenovo dials in, SoftV90 answers after answer_at s."""
    realtime = True

    def __init__(self, cfg, secs, lenovo, answer_at=2.5):
        self.am = _modem(cfg)(secs + 5, lc_poll=False, reg26=cfg.reg26, extra=cfg.am_args, out=cfg.out)
        self.rt = self.am if cfg.rt else None
        self.answer = _TimedAnswer(answer_at)
        lenovo.dial()

    def read(self):
        raw = self.am.read()
        return None if raw is None else (np.frombuffer(raw, "<i2").astype(np.float64), None)

    def write(self, tx): self.am.write(tx)
    def close(self): self.am.close()


def echo_lag_ms(rx, tx, at=None):
    """Our own audio loop (playback + capture, without the line): the lag of our transmit signal's
    near-end echo in what we record, from a whitened cross-correlation over 1 s of broadband data.
    Returns (ms, quality) or None."""
    if len(tx) < 3 * FS:
        return None
    a = int(at * FS) if at is not None else max(0, len(tx) - 6 * FS)
    a = min(a, len(tx) - 2 * FS)
    x, y = tx[a:a + FS], rx[a:a + FS + 6000]
    if np.max(np.abs(x)) < 50:
        return None
    n = 1 << 15
    g = np.fft.rfft(y, n) * np.conj(np.fft.rfft(x, n))
    c = np.fft.irfft(g / (np.abs(g) + 1e-9), n)[:6000]
    k = int(np.argmax(c))
    return k / 8.0, float(c[k] / (np.median(np.abs(c)) + 1e-12))


# ----------------------------------------------------------------------------- engine
class LineEngine:
    """Runs one call: line source -> answer logic -> SoftV90Link. Callbacks (all optional):
      on_data_mode(engine)        once, when phase 4 DATA is reached
      on_upstream(engine, bytes)  upstream characters from the Dreamcast (data mode)
      on_block(engine)            after every 10 ms block (feed downstream with engine.link.write here)
    run() returns the reason the call ended. stop() ends it from another callback / thread."""
    def __init__(self, line, cfg, secs=600.0, on_data_mode=None, on_upstream=None, on_block=None,
                 record=True, ring=0.0):
        self.line, self.cfg, self.secs = line, cfg, secs
        # ring > 0 (and no full recording): keep only the last `ring` seconds, for save_ring() after a drop
        self.ring = collections.deque(maxlen=int(ring * FS) // BLOCK) if ring > 0 and not record else None
        self.on_data_mode, self.on_upstream, self.on_block = on_data_mode, on_upstream, on_block
        self.link, self.n, self.answer_n = None, 0, None
        self.record, self.rx_all, self.tx_all = record, [], []
        self._stop = None
        self._end_why = None              # we are ending the call (V.34: clearing down first, see _ending)
        self._end_n, self._clearing, self._clear_started = 0, False, False
        self.rt = None                    # the line's RtModem once the C DSP thread runs the session
        self.rt_down = b""                # live (rt): downstream bytes the DSP thread took from the pty this block
        self.on_audio = None              # on_audio(engine, rx, tx) every block (e.g. the handshake speaker)

    def rt_set_pty(self, fd, max_queue):
        """live (rt): let the DSP thread exchange PPP bytes with this pty from now on"""
        self.rt.set_pty(fd, max_queue)

    def stop(self, why):
        if self._stop is None:
            self._stop = why

    CLEAR_TMO = 4 * FS                    # V.34 cleardown from our side: S, S-bar, MP, MP' (~0.5 s + round trips)

    def _ending(self, why):
        """We end the call (stop(), call limit). In V.34 data mode clear it down first (V.34 11.7: a
        renegotiation whose MP asks for zero rates) so the client hangs up cleanly - without it the
        Lenovo saw our carrier vanish and logged RETRAIN FAILURE at every hang-up. Returns the reason to
        end with now, or None while the cleardown runs (the link then ends with err 7)."""
        if self._end_why is None:
            self._end_why, self._end_n = why, self.n
            lk = self.link
            if not (lk and lk.data and not lk.ended and lk.sess.info()["stage"] in (4, 5)):
                return why
            self._clearing = True
        if not self._clearing:
            return self._end_why
        if not self._clear_started:          # not while a renegotiation runs: ask again every block
            self._clear_started = self.link._sess.cleardown()
            if self._clear_started:
                log(f"ending the call ({self._end_why}): cleardown to the client")
        if self.n - self._end_n > self.CLEAR_TMO:
            log("cleardown not acknowledged in time: hanging up anyway")
            return self._end_why
        return None

    def run(self):
        try:
            return self._run()
        finally:
            if self.rt:
                self.rt.detach()          # the session is ours again (end-of-call reports)
            self.line.close()

    def _run(self):
        ans, data_seen, end_at = self.line.answer, False, None
        data_n, reneg_asked, retrain_asked = 0, False, False
        slip = [float(x) for x in self.cfg.slip_test.split(":")] if self.cfg.slip_test else None
        slip_done, slip_undo_at = False, None
        ar_base, ar_low, ar_last, ar_next, ar_renegs = None, 0, -10**9, 0, 0
        # speed win-back: best downstream / cleanest upstream SNR of the call, seconds the line has looked
        # clean again while the downstream is still low, last attempt, attempts, (renegs, retrains) seen
        wb_best, wb_snr, wb_ok, wb_last, wb_tries, wb_key, wb_next = 0, 0.0, 0, -10**9, 0, None, 0
        gl = self.cfg.glitch_test.split(":") if self.cfg.glitch_test else None
        gl_done = False
        rt_line, last_report = getattr(self.line, "rt", None), 0
        while True:
            if self.rt:                   # the DSP thread runs the call: follow its recording copy
                got = self.rt.rec(BLOCK)
                if got is None:
                    return self._stop or "line stream ended"
                rx, tx = got
                self.rt_down = self.rt.down()
                self.link.down_bytes += len(self.rt_down)
                self.link._check()
                if self.n - last_report >= FS:
                    self.rt.report(); last_report = self.n
            else:
                got = self.line.read()
                if got is None:
                    return self._stop or (getattr(ans, "hangup_why", None) if ans.hung_up() else None) \
                        or "line stream ended"
                rx, ref = got
                if self.link is None and ans.ready(self.n):
                    self.link, self.answer_n = SoftV90Link(self.cfg), self.n
                    if rt_line:
                        # hand over before processing: the DSP thread takes the session from the next
                        # captured sample on; this block's tx is the last one Python plays
                        self.link.attach_rt(rt_line)
                        self.rt = rt_line
                        if self.cfg.glitch_comp:
                            gc = [int(x) for x in self.cfg.glitch_comp.split(":")] + [0]
                            rt_line.glitch_comp(gc[0], gc[1])
                            log(f"glitch compensation armed: playback {gc[0]:+d}, capture -{max(gc[1], 0)} samples per glitch")
                tx = ans.tx(rx, self.n) if self.link is None or self.rt else self.link.process(rx, ref)
                self.line.write(tx)
            if self.record:
                self.rx_all.append(rx); self.tx_all.append(tx)
            elif self.ring is not None:          # int16: a long ring stays small (save() clips the same way)
                self.ring.append((np.clip(np.round(rx), -32767, 32767).astype(np.int16),
                                  np.clip(np.round(tx), -32767, 32767).astype(np.int16)))
            if self.on_audio:
                self.on_audio(self, rx, tx)
            self.n += BLOCK
            ans.poll(self.n)
            if ans.hung_up():
                return getattr(ans, "hangup_why", "Dreamcast hung up (no loop current)")
            if self.link is None and ans.state == "wait" and self.n > self.cfg.wait * FS:
                return "Dreamcast never picked up"
            if self.answer_n is not None and self.n - self.answer_n > self.secs * FS:
                r = self._ending(f"{self.secs:.0f} s call limit reached")
                if r: return r
            if self.link:
                if self.link.data and not data_seen:
                    data_seen = True
                    data_n = self.n
                    if hasattr(ans, "hangup_polls"):
                        ans.hangup_polls = 15         # data mode: a short loop break (line hit, loose plug) is not a hang-up
                    if self.on_data_mode: self.on_data_mode(self)
                # automatic recovery: after a line hit (Apple modem glitch, plug bump) the upstream can stay
                # broken without anyone renegotiating (2026-11-29 20:54: SNR 39 -> 29.8, no data for 60 s,
                # then the Dreamcast hung up); a renegotiation from our side retrains both directions
                if self.cfg.auto_reneg and data_seen and self.n >= ar_next and self.link.sess.info()["stage"] == 4:
                    ar_next = self.n + FS
                    p4 = self.link.sess.p4()
                    pi = p4.info()
                    if pi["renegs"] != ar_renegs:            # after any renegotiation: new baseline
                        ar_renegs, ar_base, ar_low = pi["renegs"], None, 0
                        ar_next = self.n + 5 * FS
                    elif pi["state"] == 6:
                        snr = p4.up_info()["snr"]
                        if os.environ.get("LINE_SNR_TRACE"):    # debug: per-second upstream SNR
                            log(f"snr-trace {snr:.2f} base {ar_base}")
                        if ar_base is None:
                            ar_base = snr
                        elif snr > ar_base - 3:
                            ar_base, ar_low = 0.9 * ar_base + 0.1 * snr, 0
                        elif snr < ar_base - 6:
                            ar_low += 1
                            if ar_low >= 3 and self.n - ar_last > 15 * FS:
                                # first collapse since the last one: assume the receiver got upset (the
                                # line is usually fine, 2026-12-06 204952), so the renegotiation keeps the
                                # clean SNR; a second collapse within 60 s trusts the fresh measurement.
                                # +0.5: the MP measurement reads ~1 dB above the data-mode SNR (phase4.c
                                # UP_SNR_OFFSET_DB), so this gives back the rate the call had
                                if self.n - ar_last > 60 * FS:
                                    p4.set_up_snr_floor(ar_base + 0.5)
                                ar_last, ar_low = self.n, 0
                                ok = self.link._sess.reneg()
                                log(f"upstream collapsed (SNR {snr:.1f} dB, usually {ar_base:.1f}): asking for a "
                                    f"rate renegotiation to recover ({'requested' if ok else 'not possible now'})")
                # Speed win-back: a retrain / renegotiation while the line was bad (phone off-hook, a shout
                # into it) leaves the downstream low for good - the Dreamcast never asks to go back up, and
                # the recovery above only reacts to things getting worse. Once the upstream SNR is back at
                # the call's clean level for 20 s with the downstream well under its best, renegotiate:
                # the Dreamcast picks its rate again (2026-11-30: stuck at 30 667 after a retrain, best 46 667).
                if self.cfg.win_back and data_seen and self.n >= wb_next and self.link.sess.info()["stage"] == 4:
                    wb_next = self.n + FS
                    si, p4 = self.link.sess.info(), self.link.sess.p4()
                    pi = p4.info()
                    key = (pi["renegs"], si.get("retrains", 0))
                    if key != wb_key:                        # something changed the rates: start counting again
                        wb_key, wb_ok = key, 0
                    if pi["state"] == 6:
                        c = p4.cp(1)
                        down = (c["drn"] + (20 if c["is_cp"] else 8)) * 8000 / 6 if c else 0
                        snr = p4.up_info()["snr"]
                        if down >= wb_best:                  # the cleanest SNR seen at the best rate = "clean"
                            wb_best, wb_tries = down, 0
                            wb_snr = max(wb_snr, snr) if down == wb_best else snr
                        if down and down < wb_best - 2000 and snr >= wb_snr - 2.5:
                            wb_ok += 1
                        else:
                            wb_ok = 0
                        if wb_ok >= 20 and wb_tries < 3 and self.n - wb_last > 60 * FS:
                            wb_ok, wb_tries, wb_last = 0, wb_tries + 1, self.n
                            ok = self.link._sess.reneg()
                            log(f"line clean again (upstream SNR {snr:.1f} dB, best {wb_snr:.1f}) but downstream "
                                f"{down:.0f} < {wb_best:.0f} bit/s: renegotiating to win the speed back "
                                f"(try {wb_tries}/3, {'requested' if ok else 'not possible now'})")
                if gl and self.rt and data_seen and not gl_done and self.n - data_n > float(gl[0]) * FS:
                    gl_done = True
                    fix = "nofix" not in gl[1:]
                    self.rt.clamp_zero(fix)
                    self.rt.fake_glitch(9)
                    log(f"TEST: faking the modem glitch (9 packets of 9 zero samples), glitch fix {'ON' if fix else 'OFF'}")
                if slip and self.rt and data_seen and not slip_done and self.n - data_n > slip[0] * FS:
                    slip_done = True
                    self.rt.slip(int(slip[1]))
                    log(f"TEST: inserted {int(slip[1])} extra samples into our downstream"
                        + (f", removing them again in {slip[2]:.0f} ms" if len(slip) > 2 else " (left in: shifted for good)"))
                    if len(slip) > 2:
                        slip_undo_at = self.n + int(slip[2] / 1000 * FS)
                if slip_undo_at is not None and self.n >= slip_undo_at:
                    slip_undo_at = None
                    self.rt.slip(-int(slip[1]))
                    log(f"TEST: removed the {int(slip[1])} samples again (downstream back in place)")
                if (self.cfg.reneg_test and data_seen and not reneg_asked
                        and self.n - data_n > self.cfg.reneg_test * FS):
                    reneg_asked = True
                    ok = self.link._sess.reneg()
                    log(f"TEST: asking for a rate renegotiation from our side ({'requested' if ok else 'not in data mode'})")
                if (self.cfg.retrain_test and data_seen and not retrain_asked
                        and self.n - data_n > self.cfg.retrain_test * FS):
                    retrain_asked = True
                    ok = self.link._sess.retrain()
                    log(f"TEST: asking for a retrain from our side ({'requested' if ok else 'not possible now'})")
                up = self.link.read()
                if up and self.on_upstream: self.on_upstream(self, up)
                if self.link.ended and end_at is None:
                    end_at = self.n                       # let the last tones out (~0.5 s), then go
                if end_at is not None and self.n - end_at > FS // 2:
                    if self._clearing:
                        log(f"cleardown complete after {(self.n - self._end_n) / FS:.2f} s")
                    return self._end_why or self.link.end_reason
            if self.on_block: self.on_block(self)
            if self._stop:
                r = self._ending(self._stop)
                if r: return r

    def save_ring(self, prefix=None):
        """Write the rolling buffer (the last seconds of the call) like save() writes a full recording."""
        if not self.ring:
            return False
        self.rx_all = [b[0].astype(float) for b in self.ring]
        self.tx_all = [b[1].astype(float) for b in self.ring]
        self.save(prefix)
        return True

    def save(self, prefix=None):
        prefix = prefix or self.cfg.out
        if not self.rx_all:
            return
        for name, data in (("rx", np.concatenate(self.rx_all)), ("tx", np.concatenate(self.tx_all))):
            with wave.open(f"{prefix}-{name}.wav", "wb") as w:
                w.setnchannels(1); w.setsampwidth(2); w.setframerate(FS)
                w.writeframes(np.clip(np.round(data), -32767, 32767).astype("<i2").tobytes())
        try:
            r = echo_lag_ms(np.concatenate(self.rx_all), np.concatenate(self.tx_all))
            if r:
                log(f"local audio loop (playback + capture, from our echo): {r[0]:.1f} ms (quality {r[1]:.0f})")
        except Exception as e:
            log(f"echo lag: {e}")
        try:
            from combine import combine   # src/hw/combine.py: stereo, left = line, right = SoftV90
            combine(f"{prefix}-rx.wav", f"{prefix}-tx.wav", f"{prefix}-both.wav")
            log(f"wrote {prefix}-rx.wav, {prefix}-tx.wav, {prefix}-both.wav (stereo)")
        except Exception as e:            # never lose the call over the extra file
            log(f"wrote {prefix}-rx.wav, {prefix}-tx.wav (no -both.wav: {e})")
