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
import os, re, signal, subprocess, sys, threading, time, wave
from dataclasses import dataclass, field

import numpy as np

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.insert(0, os.path.join(ROOT, "src"))
from sim.native import Session, items, menu  # noqa: E402

FS = 8000
BLOCK = 80
V90_SERVER = menu(modn=items(1, 2), has_pcm=1, pcm_digital=1, has_access=1, acc_digital=1)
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


def log(msg):
    line = f"[{time.time() - T0:6.2f}s] {msg}"
    _live_write(line)
    try:
        print(line, flush=True)
    except OSError:                       # terminal closed mid-call: keep running, keep the recording
        pass


@dataclass
class LineConfig:
    gain: float = 2.0            # SoftV90 output scale before the line (see staircase.py: 2.0 = no overshoot)
    max_pwr: float = -6.5        # INFO0d max transmit power, dBm0
    down_max: int = 0            # Jd downstream cap, bit/s (0 = up to 56 000)
    up_max: int = 14             # manual upstream ceiling, x 2400 bit/s; per call the line probe decides
    up3429: bool = True          # INFO0d: let the client pick 3429 baud upstream (needed for 33 600)
    reg26: str = "0xC2"          # DAA DC termination before off-hook ('' = leave)
    wait: float = 180.0          # max seconds to wait for the Dreamcast to pick up and dial
    dial_tone: bool = True
    dt_dbm0: float = -13.0
    digit_gap: float = 2.0       # silence that ends the number
    answer_delay: float = 0.5
    blind_after: float = 15.0    # answer anyway this long after off-hook without digits (0 = never)
    am_args: list = field(default_factory=list)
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


def dial_tone(dbm0):
    amp = 32767 * 0.6134 * 10 ** (dbm0 / 20)
    t = np.arange(FS) / FS                               # 1 s, whole cycles of both tones
    return amp * (np.sin(2 * np.pi * 350 * t) + np.sin(2 * np.pi * 440 * t))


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
    CUSHION = 4 * BLOCK                                   # 40 ms of playback queued ahead (was 20 ms)

    def __init__(self, secs, lc_poll=True, reg26="0xC2", extra=(), out="/tmp/line"):
        cmd = [os.path.join(ROOT, "build", "applemodem"), "--pipe", "-t", str(secs)]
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
        self.t_start, self.refill = time.time(), False    # see the cushion note below
        threading.Thread(target=self._stderr, daemon=True).start()
        self.p.stdin.write(bytes(2 * self.CUSHION))     # playback cushion against Python stalls
        # applemodem's start-up stall (~140 samples at 1.4 s, every call) eats the cushion before the
        # timeline keeping arms, and then every later hiccup drops downstream samples (2026-11-28
        # 31 200 call: 25-sample losses every second for 5 s, every ~69 s). Refill it once after that.

    def _stderr(self):
        for raw in self.p.stderr:
            line = raw.decode(errors="replace")
            self.logf.write(line); self.logf.flush()
            if "underrun" in line and time.time() - self.t_start < 5.0:
                self.refill = True
            m = re.match(r"lc (\d+) fdt (\d)", line)
            if m:
                self.lc, self.lc_seq = int(m.group(1)), self.lc_seq + 1
            elif "loop current" in line or "hook:" in line or "error" in line.lower() or "underrun" in line:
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
            if self.refill:
                self.refill = False
                self.p.stdin.write(bytes(2 * self.CUSHION))
                log(f"playback cushion refilled ({self.CUSHION} samples) after the start-up underrun")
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
        self.tone = dial_tone(cfg.dt_dbm0) if cfg.dial_tone else np.zeros(FS)
        self.tpos, self.dtmf, self.digits = 0, Dtmf(), ""
        self.offhook_n = self.last_digit_n = self.end_n = None
        self.seen_seq, self.on_count, self.off_count = 0, 0, 0
        self.pulse_breaks = 0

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
        if self.state == "wait" and self.on_count >= 2:
            self.offhook_n = n
            self.state = "dialtone"
            log(f"Dreamcast off-hook (loop current {lc}); "
                + ("playing dial tone" if self.cfg.dial_tone else "sending silence (no dial tone)"))
        elif self.state in ("dialtone", "digits") and self.off_count == 1:
            self.pulse_breaks += 1                        # short breaks could be pulse dialing

    poll = _poll_lc

    def hung_up(self):
        return self.state != "wait" and self.off_count >= 5      # ~1 s without loop current

    def ready(self, n):
        return self.state == "answer"

    def finish(self):
        pass

    def tx(self, rx, n):
        self._poll_lc(n)
        if self.state == "wait":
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
        self.sess = Session(True, V90_SERVER, d0=dict(tx_pwr=3, max_pwr=mp, up3429=int(cfg.up3429)))
        self.sess.set_up_max(cfg.up_max)
        self.sess.set_down_max(cfg.down_max)
        self.data, self.ended, self.end_reason = False, False, None
        self.up_bytes = self.down_bytes = 0
        log(f"SoftV90 answering: V.90 server, INFO0d max power {-0.5 - 0.5 * mp:.1f} dBm0, gain {cfg.gain}"
            + (f", downstream cap {cfg.down_max}" if cfg.down_max else ""))

    def process(self, rx, ref=None):
        out = self.sess.process(rx) if ref is None else self.sess.process_ref(rx, ref)
        self._check()
        return out * self.cfg.gain

    def _check(self):
        i = self.sess.info()
        st = i["stage"]
        if st == 2:
            self._end("V.8 failed / no common mode")
        elif st == 1 and i["status"] == 2:
            self._end("phase 2 failed")
        elif st == 3 and self.sess.p3().info()["state"] == 9:
            self._end("phase 3 failed")
        elif st == 4:
            p = self.sess.p4().info()
            if p["state"] == 7:
                err = {1: "bad CPt", 2: "timeout", 3: "bad CP", 4: "cleardown",
                       5: "renegotiation timeout"}.get(p["err"], f"error {p['err']}")
                self._end(f"phase 4 ended: {err}")
            elif p["state"] == 6 and not self.data:
                self.data = True
                c = self.sess.p4().cp(1)
                rate = (c["drn"] + (20 if c["is_cp"] else 8)) * 8000 / 6 if c else 0
                up = self.sess.p4().up_info()
                log(f"SoftV90: DATA MODE, downstream {rate:.0f} bit/s"
                    + (f", upstream {up['rate']} bit/s" if up.get("on") else "")
                    + f" (receive SNR at MP {up['mp_snr']:.1f} dB -> up to {up['snr_cap'] * 2400} bit/s)")

    def _end(self, why):
        if not self.ended:
            self.ended, self.end_reason = True, why
            log(f"SoftV90: call over: {why}")

    def read(self):
        """Upstream characters decoded since the last call (bytes; empty before data)."""
        if self.sess.info()["stage"] != 4:
            return b""
        b = self.sess.p4().read()
        self.up_bytes += len(b)
        return b

    def write(self, data):
        """Queue downstream bytes; returns how many were accepted (0 before phase 4)."""
        n = self.sess.write(data) if data else 0
        self.down_bytes += n
        return n

    def queued(self):
        return self.sess.txq()["queued"] if self.sess.info()["stage"] == 4 else 0


# ----------------------------------------------------------------------------- line sources
class AppleLine:
    """Live: the Apple modem off-hook, waiting for the Dreamcast."""
    realtime = True

    def __init__(self, cfg, secs):
        self.am = AppleModem(cfg.wait + secs + 5, lc_poll=True, reg26=cfg.reg26, extra=cfg.am_args, out=cfg.out)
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


# ----------------------------------------------------------------------------- engine
class LineEngine:
    """Runs one call: line source -> answer logic -> SoftV90Link. Callbacks (all optional):
      on_data_mode(engine)        once, when phase 4 DATA is reached
      on_upstream(engine, bytes)  upstream characters from the Dreamcast (data mode)
      on_block(engine)            after every 10 ms block (feed downstream with engine.link.write here)
    run() returns the reason the call ended. stop() ends it from another callback / thread."""
    def __init__(self, line, cfg, secs=600.0, on_data_mode=None, on_upstream=None, on_block=None,
                 record=True):
        self.line, self.cfg, self.secs = line, cfg, secs
        self.on_data_mode, self.on_upstream, self.on_block = on_data_mode, on_upstream, on_block
        self.link, self.n, self.answer_n = None, 0, None
        self.record, self.rx_all, self.tx_all = record, [], []
        self._stop = None

    def stop(self, why):
        if self._stop is None:
            self._stop = why

    def run(self):
        try:
            return self._run()
        finally:
            self.line.close()

    def _run(self):
        ans, data_seen, end_at = self.line.answer, False, None
        while True:
            got = self.line.read()
            if got is None:
                return self._stop or "line stream ended"
            rx, ref = got
            if self.link is None and ans.ready(self.n):
                self.link, self.answer_n = SoftV90Link(self.cfg), self.n
            tx = self.link.process(rx, ref) if self.link else ans.tx(rx, self.n)
            self.line.write(tx)
            if self.record:
                self.rx_all.append(rx); self.tx_all.append(tx)
            self.n += BLOCK
            ans.poll(self.n)
            if ans.hung_up():
                return "Dreamcast hung up (no loop current)"
            if self.link is None and ans.state == "wait" and self.n > self.cfg.wait * FS:
                return "Dreamcast never picked up"
            if self.answer_n is not None and self.n - self.answer_n > self.secs * FS:
                return f"{self.secs:.0f} s call limit reached"
            if self.link:
                if self.link.data and not data_seen:
                    data_seen = True
                    if self.on_data_mode: self.on_data_mode(self)
                up = self.link.read()
                if up and self.on_upstream: self.on_upstream(self, up)
                if self.link.ended and end_at is None:
                    end_at = self.n                       # let the last tones out (~0.5 s), then go
                if end_at is not None and self.n - end_at > FS // 2:
                    return self.link.end_reason
            if self.on_block: self.on_block(self)
            if self._stop:
                return self._stop

    def save(self, prefix=None):
        prefix = prefix or self.cfg.out
        if not self.rx_all:
            return
        for name, data in (("rx", np.concatenate(self.rx_all)), ("tx", np.concatenate(self.tx_all))):
            with wave.open(f"{prefix}-{name}.wav", "wb") as w:
                w.setnchannels(1); w.setsampwidth(2); w.setframerate(FS)
                w.writeframes(np.clip(np.round(data), -32767, 32767).astype("<i2").tobytes())
        try:
            from combine import combine   # src/hw/combine.py: stereo, left = line, right = SoftV90
            combine(f"{prefix}-rx.wav", f"{prefix}-tx.wav", f"{prefix}-both.wav")
            log(f"wrote {prefix}-rx.wav, {prefix}-tx.wav, {prefix}-both.wav (stereo)")
        except Exception as e:            # never lose the call over the extra file
            log(f"wrote {prefix}-rx.wav, {prefix}-tx.wav (no -both.wav: {e})")
