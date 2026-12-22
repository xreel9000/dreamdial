#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""SoftV90 <-> pppd over a pseudo-terminal: the line engine (line.py) answers the Dreamcast, and once
phase 4 reaches DATA, pppd is started on the pty slave. Upstream characters (Dreamcast -> us) are
written to the pty master; whatever pppd writes is queued as downstream async characters. No AT layer:
the pty is a plain 8-bit byte pipe, pppd does the async HDLC framing itself.

  Live (root; Apple modem + Dreamcast on the inducer):
      sudo python3 src/hw/pppbridge.py
  Offline replay of a recorded call (pppd needs root for /dev/ppp):
      sudo python3 src/hw/pppbridge.py --replay recordings/10-dreamcast-clean-connect-36k
  Scripted test with the Lenovo USB modem as the client (its own pppd in a network namespace, so the
  traffic really crosses the phone line), measuring throughput and ping with pppspeed.py:
      sudo python3 src/hw/pppbridge.py --caller lenovo --test
  Same through a SIP ATA (Cisco SPA112, set up by ataprov.py) instead of the inducer + Apple modem:
  the Lenovo on the ATA's Phone 1 dials, the ATA calls our SIP server, SoftV90 answers over RTP:
      sudo python3 src/hw/pppbridge.py --line ata --caller lenovo --test
  Retrain test with the Lenovo (no pppd, no root): it escapes (+++) and retrains (ATO1) on a timer
  while a test pattern is echoed end to end (ptyecho.py on our side) to check V.42 survives:
      python3 src/hw/pppbridge.py --caller lenovo --retrain-test 20:30:5
  Offline without pppd/root (any command that talks on the tty, {tty} = slave path):
      python3 src/hw/pppbridge.py --replay recordings/10-dreamcast-clean-connect-36k --peer-cmd 'cat {tty}'

In a replay the Dreamcast cannot hear pppd (the recording is fixed), so expect pppd to receive the
Dreamcast's LCP Configure-Requests and answer them (Conf-Req + Conf-Ack queued downstream), and LCP to
never come up. pppd is not given a default route or NAT here; DreamDial does that.
"""
import argparse, array, fcntl, os, shlex, signal, socket, subprocess, sys, termios, threading, time, tty

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from line import (FS, AppleLine, LenovoLine, LenovoModem, LineConfig, LineEngine, ReplayLine,  # noqa: E402
                  DIAL_TONES, dial_tone_level, dtmf_selftest, log, start_call_log)
from captures import run_prefix  # noqa: E402
from sipline import SipLine, SipServer  # noqa: E402
import sipline as _sipline  # noqa: E402
_sipline.log = log                                     # SIP / RTP lines go to the call log too
import numpy as np  # noqa: E402

HERE = os.path.dirname(os.path.abspath(__file__))
NETNS = "softv90-client"

PPP_PROTO = {0xC021: "LCP", 0xC023: "PAP", 0xC223: "CHAP", 0x8021: "IPCP", 0x0021: "IP", 0x80FD: "CCP",
             0x8057: "IPV6CP"}
LCP_CODE = {1: "Conf-Req", 2: "Conf-Ack", 3: "Conf-Nak", 4: "Conf-Rej", 5: "Term-Req", 6: "Term-Ack",
            7: "Code-Rej", 8: "Proto-Rej", 9: "Echo-Req", 10: "Echo-Reply"}


def fcs16_ok(f):
    v = 0xFFFF
    for c in f:
        v ^= c
        for _ in range(8):
            v = (v >> 1) ^ 0x8408 if v & 1 else v >> 1
    return v == 0xF0B8


def describe_frame(f):
    """f = unescaped HDLC frame incl. FCS. Handles address/control and protocol field compression."""
    body = f[:-2]
    if body[:2] == b"\xff\x03":
        body = body[2:]
    if body and body[0] & 1:                             # PFC: one-byte protocol
        proto, body = body[0], body[1:]
    else:
        proto, body = int.from_bytes(body[:2], "big"), body[2:]
    what = PPP_PROTO.get(proto, f"proto 0x{proto:04x}")
    if proto in (0xC021, 0x8021, 0x80FD) and len(body) >= 2:
        what += f" {LCP_CODE.get(body[0], body[0])} id {body[1]}"
    elif proto == 0x0021 and len(body) >= 20:
        what += f" {'.'.join(map(str, body[12:16]))} -> {'.'.join(map(str, body[16:20]))} ({len(body)} B)"
    return what


class HdlcSniffer:
    """Watches one direction of the async PPP byte stream; logs the first frames and counts FCS results."""
    def __init__(self, name, log_frames=20):
        self.name, self.left = name, log_frames
        self.frame, self.esc, self.in_frame = bytearray(), False, False
        self.good = self.bad = self.bytes = 0
        self.kinds = {}

    def feed(self, data):
        self.bytes += len(data)
        for c in data:
            if c == 0x7E:
                if self.in_frame and len(self.frame) >= 4:
                    self._frame(bytes(self.frame))
                self.frame, self.esc, self.in_frame = bytearray(), False, True
            elif self.in_frame:
                if c == 0x7D:
                    self.esc = True
                    continue
                self.frame.append(c ^ 0x20 if self.esc else c)
                self.esc = False
                if len(self.frame) > 4000:
                    self.in_frame = False

    def _frame(self, f):
        if not fcs16_ok(f):
            self.bad += 1
            return
        self.good += 1
        what = describe_frame(f)
        key = what.split(" id ")[0]
        self.kinds[key] = self.kinds.get(key, 0) + 1
        if self.left > 0:
            self.left -= 1
            log(f"  {self.name}: {what}")

    def summary(self):
        kinds = ", ".join(f"{k} x{v}" for k, v in self.kinds.items())
        return f"{self.name}: {self.bytes} bytes, frames ok {self.good} / bad FCS {self.bad}" + (f" ({kinds})" if kinds else "")


class PtyBridge:
    """Owns the pty and the peer process (pppd). Hooked into LineEngine through its callbacks."""
    def __init__(self, peer_argv, max_queue, start_timeout=5.0, shape=0.0, local_ip=None):
        self.master, self.slave = os.openpty()
        tty.setraw(self.slave)
        a = termios.tcgetattr(self.slave)
        a[4] = a[5] = termios.B115200
        termios.tcsetattr(self.slave, termios.TCSANOW, a)
        os.set_blocking(self.master, False)
        self.path = os.ttyname(self.slave)
        self.peer_argv = [x.replace("{tty}", self.path) for x in peer_argv]
        self.max_queue, self.start_timeout = max_queue, start_timeout
        self.proc, self.pending, self.data_n = None, b"", None
        self.up, self.down = HdlcSniffer("upstream (Dreamcast -> pppd)"), HdlcSniffer("downstream (pppd -> Dreamcast)")
        self.bl = dict(pty_max=0, q_max=0, pty_sum=0, q_sum=0, n=0)   # downstream backlog, per 5 s window
        self.bl_all = dict(pty_max=0, q_max=0)
        self.shape, self.local_ip = shape, local_ip        # shaper on ppp0: fraction of the downstream rate
        self.shape_dev, self.shape_rate, self.shape_t = None, 0, 0.0
        self.pingload, self.pingload_args, self.pl_t, self.dev_t = -1.0, [], 0.0, 0.0
        self.dc_ip, self.out = None, None

    @staticmethod
    def down_rate(eng):
        """Current downstream line rate, bit/s (0 = not known yet)."""
        try:
            if eng.link.sess.info()["stage"] == 5:
                return int(eng.link.sess.v34().info()["rate_tx"])
            c = eng.link.sess.p4().cp(1)
            return int((c["drn"] + (20 if c["is_cp"] else 8)) * 8000 / 6) if c else 0
        except Exception:
            return 0

    def _find_dev(self):
        """The ppp interface pppd brought up for this call (None until IPCP is done)."""
        if self.shape_dev is None:
            try:
                out = subprocess.run(["ip", "-o", "-4", "addr", "show"], capture_output=True, text=True,
                                     timeout=2).stdout
            except Exception:
                return None
            for ln in out.splitlines():
                f = ln.split()
                if len(f) > 3 and f[1].startswith("ppp") and f" {self.local_ip} " in f" {ln} ".replace("/", " "):
                    self.shape_dev = f[1]
                    self.dev_t = time.monotonic()
        return self.shape_dev

    def _pingload(self):
        """Start pingload.py once, `pingload` s after ppp is up; its lines go to the call log."""
        now = time.monotonic()
        if now - self.pl_t < 1.0:
            return
        self.pl_t = now
        if not self._find_dev() or now - self.dev_t < self.pingload:
            return
        self.pingload = -1.0                               # once per call
        argv = [sys.executable, os.path.join(HERE, "pingload.py"), "--host", self.dc_ip, "--json",
                self.out + "-pingload.json"] + self.pingload_args
        log(f"pingload: {' '.join(argv[1:])}")

        def run():
            try:
                p = subprocess.Popen(argv, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
                for ln in p.stdout:
                    log(ln.rstrip())
            except Exception as e:
                log(f"pingload failed: {e}")
        threading.Thread(target=run, daemon=True).start()

    def _shape(self, eng):
        """Keep the downstream queue in the kernel, where it can be managed: cake on ppp0 shaped just
        under the line rate, so the pty (up to ~64 KB, FIFO) and our queue stay nearly empty and a ping
        or game packet does not wait behind a whole download. Re-shapes after a rate change."""
        now = time.monotonic()
        if now - self.shape_t < 2.0:
            return
        self.shape_t = now
        if not self._find_dev():
            return
        rate = self.down_rate(eng)
        if rate <= 0 or rate == self.shape_rate:
            return
        bw = int(rate * self.shape)
        if self._cake(bw):
            self.shape_rate = rate
            log(f"shaper: cake on {self.shape_dev} at {bw} bit/s ({self.shape:.2f} x downstream {rate})")

    PAUSE_BW = 1000                                        # bit/s while the line carries no data

    def _cake(self, bw):
        r = subprocess.run(["tc", "qdisc", "replace", "dev", self.shape_dev, "root", "cake", "bandwidth",
                            f"{bw}bit", "besteffort", "overhead", "10"], capture_output=True, text=True, timeout=2)
        if r.returncode != 0:
            log(f"shaper: tc failed: {r.stderr.strip()}")
            self.shape = 0.0
        return r.returncode == 0

    def _shape_pause(self, eng):
        """During a retrain or rate renegotiation the line moves nothing, but cake would keep feeding
        pppd's output into the pty at the old rate; after an 18 s retrain the pty held ~27 KB and every
        packet waited 10 s behind it (call 222430). So: throttle cake to almost nothing while the line is
        stopped (it drops the excess, as a full router queue would), and throw away what is already in
        the pty when the line stops and again when it moves again; that data is stale by then, and TCP
        resends what it needs. The normal rate comes back through _shape at the new line rate."""
        now = time.monotonic()
        if self.shape_dev is None or now - getattr(self, "pause_t", 0.0) < 0.1:
            return                                         # _shape finds the device (throttled there)
        self.pause_t = now
        flowing = eng.link.flowing()
        if flowing == getattr(self, "shape_flowing", True):
            return
        self.shape_flowing = flowing
        try:
            termios.tcflush(self.master, termios.TCIFLUSH)
        except OSError:
            pass
        if flowing:
            log("shaper: line moving again, pty emptied, back to the line rate")
            self.shape_rate, self.shape_t = 0, 0.0         # _shape re-applies at the current rate
        elif self._cake(self.PAUSE_BW):
            self.shape_rate = -1
            log(f"shaper: line stopped (retrain / renegotiation): pty emptied, cake held at {self.PAUSE_BW} bit/s")

    def _backlog(self, eng):
        """Downstream bytes waiting: in the pty (written by pppd, not yet taken) and in SoftV90's queue."""
        b = array.array("i", [0])
        try:
            fcntl.ioctl(self.master, termios.FIONREAD, b, True)
        except OSError:
            return
        q = eng.link.queued() if eng.link else 0
        d = self.bl
        d["pty_max"] = max(d["pty_max"], b[0]); d["q_max"] = max(d["q_max"], q)
        d["pty_sum"] += b[0]; d["q_sum"] += q; d["n"] += 1

    # The peer is started once the Dreamcast is talking PPP (first good upstream frame), or after
    # start_timeout s of data mode, as DreamPi waits after CONNECT. (The first live calls failed for a
    # different reason: Python stalls underran the playback and shifted the echo; see applemodem --pipe.)
    def _start(self, why, eng):
        log(f"{why}; starting peer on {self.path}: {' '.join(self.peer_argv)}")
        self.proc = subprocess.Popen(self.peer_argv)
        if eng.rt:                                         # live: the C DSP thread moves the bytes
            eng.rt_set_pty(self.master, self.max_queue)

    # --- LineEngine callbacks
    def on_data_mode(self, eng):
        self.data_n = eng.n
        if self.start_timeout <= 0:
            self._start("data mode", eng)

    def on_upstream(self, eng, data):
        self.up.feed(data)
        if self.proc is None:
            if self.up.good:
                self._start("first PPP frame from the Dreamcast", eng)
            return                                         # it repeats its Conf-Req; pppd catches the next
        if eng.rt:
            return                                         # already written to the pty by the DSP thread
        try:
            os.write(self.master, data)
        except BlockingIOError:
            log(f"pty full, dropped {len(data)} upstream bytes")

    def on_block(self, eng):
        if eng.link and eng.link.data:
            v = eng.link.sess.v42_info()
            if v and v["phase"] != getattr(self, "v42_phase", None):
                self.v42_phase = v["phase"]
                log(f"V.42: {v['phase']}" + {"estab": " (ODP seen / flags: LAPM starting)",
                                              "data": f" - LAPM connected, N401 {v['n401_tx']}/{v['n401_rx']}, k {v['k_tx']}/{v['k_rx']}"
                                                      + (f", V.42bis {'down' if v['comp_tx'] else ''}{'+' if v['comp_tx'] and v['comp_rx'] else ''}{'up' if v['comp_rx'] else ''} N2 {v['n2']} N7 {v['n7']}" if v['comp_tx'] or v['comp_rx'] else ", no compression"),
                                              "async": " - no V.42 from the client, plain async",
                                              "down": f" - released: {v['released']}"}.get(v["phase"], ""))
        if self.proc is not None:
            self._backlog(eng)
            if self.shape > 0 and eng.link and eng.link.data:
                self._shape_pause(eng)
                if self.shape > 0 and getattr(self, "shape_flowing", True):
                    self._shape(eng)
            if self.pingload >= 0:
                self._pingload()
        if self.data_n is not None and (eng.n - self.data_n) % (5 * FS) == 0 and eng.n > self.data_n:
            d = self.bl
            if d["n"]:
                log(f"downstream backlog: pty avg {d['pty_sum'] / d['n']:.0f} / max {d['pty_max']} B, "
                    f"SoftV90 queue avg {d['q_sum'] / d['n']:.0f} / max {d['q_max']} B")
                self.bl_all["pty_max"] = max(self.bl_all["pty_max"], d["pty_max"])
                self.bl_all["q_max"] = max(self.bl_all["q_max"], d["q_max"])
                self.bl = dict(pty_max=0, q_max=0, pty_sum=0, q_sum=0, n=0)
            if eng.link.sess.info()["stage"] == 5:    # V.34 client: the v34p receiver
                w = eng.link.sess.v34().info()
                u = dict(rate=w["rate_rx"], snr=w["snr_now"], bad_frames=w["up_bad_frames"], chars=w["up_chars"],
                         framing=w["up_framing"])
            else:
                p4 = eng.link.sess.p4()
                u = p4.up_info()
                # counters persist across renegotiations; the Apple modem's live snapshot view has none
                g = p4.guard_info() if hasattr(p4, "guard_info") else None
                if g and g["events"] != getattr(self, "bg_seen", 0):
                    log(f"upstream burst guard: rode through {g['events'] - getattr(self, 'bg_seen', 0)} burst(s) "
                        f"(total {g['events']}, tap rollbacks {g['rollbacks']}, longer than 0.5 s {g['giveups']})")
                    self.bg_seen = g["events"]
            if u: log(f"upstream {u['rate']} bit/s: SNR {u['snr']:.1f} dB, shell errors {u['bad_frames']}, {u['chars']} chars "
                f"(no stop bit {u['framing']}), "
                + (f"Viterbi delay {u['delay_ms']:.1f} ms, " if u.get('delay_ms') else "")
                + f"PPP frames ok {self.up.good} / bad {self.up.bad}; "
                f"downstream {eng.link.down_bytes} B")
            v = eng.link.sess.v42_info()
            if v:
                log(f"V.42 {v['phase']}" + (f" ({v['released']})" if v['released'] else "")
                    + f": N401 {v['n401_tx']}/{v['n401_rx']} k {v['k_tx']}/{v['k_rx']}, frames ok {v['frames_ok']} / bad "
                    f"{v['frames_bad']}, I sent {v['i_tx']} (+{v['i_retx']} again) / received {v['i_rx']}, REJ sent "
                    f"{v['rej_tx']} / received {v['rej_rx']}, T401 {v['t401_exp']}, bytes in {v['bytes_in']} out {v['bytes_out']}"
                    + (f"; line bytes in {v['coded_in']} out {v['coded_out']} (ratio down {v['bytes_out'] / max(1, v['coded_out']):.2f}, "
                       f"up {v['bytes_in'] / max(1, v['coded_in']):.2f})" if v['comp_tx'] or v['comp_rx'] else ""))
        if self.proc is None:
            if self.data_n is not None and eng.n - self.data_n >= self.start_timeout * FS:
                self._start(f"no PPP frame from the Dreamcast after {self.start_timeout:.0f} s", eng)
            return
        if self.proc.poll() is not None:
            eng.stop(f"peer exited ({self.proc.returncode})")
            return
        if eng.rt:
            self.down.feed(eng.rt_down)                    # what the DSP thread took from the pty
            return
        if len(self.pending) < 4096:
            try:
                self.pending += os.read(self.master, 4096)
            except (BlockingIOError, OSError):
                pass
        room = self.max_queue - eng.link.queued()
        if self.pending and room > 0:
            n = eng.link.write(self.pending[:room])
            self.down.feed(self.pending[:n])
            self.pending = self.pending[n:]

    def close(self):
        if self.proc is not None:
            log(f"downstream backlog over the call: pty max {self.bl_all['pty_max']} B, "
                f"SoftV90 queue max {self.bl_all['q_max']} B")
        if self.proc and self.proc.poll() is None:
            self.proc.send_signal(signal.SIGHUP)          # pppd: modem hangup -> exits
            try: self.proc.wait(timeout=3)
            except subprocess.TimeoutExpired:
                self.proc.terminate()
                try: self.proc.wait(timeout=3)
                except subprocess.TimeoutExpired: self.proc.kill()
        for fd in (self.master, self.slave):
            try: os.close(fd)
            except OSError: pass


class HandshakeSpeaker:
    """Like an old modem's speaker (ATM1): the line - our dial tone, the Dreamcast's DTMF and the
    whole V.8/V.90 handshake - is written as 8 kHz mono s16le to a FIFO from the dial tone until
    data mode, then it goes quiet. Whoever reads the FIFO plays it (dreamdial_gui.py runs a player as
    the desktop user). Nothing before the dial tone (no off-hook clicks while waiting), nothing for a
    Dreamcast left off-hook by the last call, fades in and out (no pops), and a level cap so a
    full-power modem carrier is never loud.
    Never blocks the call: no reader -> retry every second; full pipe -> the block is dropped."""
    CAP_RMS = 2500.0          # ~ -22 dBFS: a comfortable modem-speaker level whatever the line does
    FADE = 0.03               # s of fade-in / fade-out

    def __init__(self, path, mute_after=0.5):
        self.path, self.fd, self.retry, self.done = path, None, 0, False
        self.mute_after, self.data_n = mute_after, None
        self.gain, self.started = 1.0, False

    def feed(self, eng, rx, tx):
        if self.done:
            return
        st = getattr(eng.line.answer, "state", "answer")
        if not self.started:
            if st in ("wait", "stale"):                  # waiting for the Dreamcast: stay silent
                return
            self.started = True
        last = False
        ans = eng.line.answer
        gone = ans.hung_up() if hasattr(ans, "hung_up") else getattr(ans, "off_count", 0) >= 2
        if eng.link and eng.link.ended or gone:
            last = True                                   # call over / Dreamcast hung up (the call's own
                                                          # test: a cable pull or line break is not a hang-up)
        elif eng.link and eng.link.data:
            if self.data_n is None:
                self.data_n = eng.n
            elif eng.n - self.data_n > self.mute_after * FS:
                last = True
        if self.fd is None:
            if last:
                self.done = True; return
            if eng.n < self.retry:
                return
            self.retry = eng.n + FS
            try:
                self.fd = os.open(self.path, os.O_WRONLY | os.O_NONBLOCK)
            except OSError:
                return
            ramp = np.minimum(1.0, np.arange(len(rx)) / (self.FADE * FS))   # first block: fade in
        else:
            ramp = None
        # both sides, like a speaker on the line (rx already carries some of our own echo)
        mix = np.asarray(rx, np.float32) + 0.5 * np.asarray(tx, np.float32)
        rms = float(np.sqrt(np.mean(mix * mix))) + 1e-9
        want = min(1.0, self.CAP_RMS / rms)
        # down fast (one block), up slowly (~0.3 s), so loud bursts never get through
        g0, g1 = self.gain, (want if want < self.gain else self.gain + (want - self.gain) * 0.03)
        self.gain = g1
        env = np.linspace(g0, g1, len(mix), dtype=np.float32)
        if ramp is not None:
            env *= ramp
        if last:
            env *= np.linspace(1.0, 0.0, len(mix), dtype=np.float32)        # fade out, then close
        out = np.clip(mix * env, -32767, 32767).astype("<i2").tobytes()
        try:
            os.write(self.fd, out)
        except BlockingIOError:
            pass
        except OSError:
            self.close()
        if last:
            self.close(); self.done = True

    def close(self):
        if self.fd is not None:
            try: os.close(self.fd)
            except OSError: pass
            self.fd = None


class RetrainTester:
    """--retrain-test FIRST:EVERY:N with the Lenovo as caller. After CONNECT we own the Lenovo's tty:
    numbered lines are sent every 0.25 s and must come back from ptyecho.py on our side of the call
    (proves V.42 + data path); FIRST s into the call, then every EVERY s, the Lenovo is escaped to
    command mode (+++) and told ATO1 (return online with a retrain); we time CONNECT and check the
    echo resumes. N retrains, then the call ends."""
    def __init__(self, spec, modem, eng_ref):
        v = [float(x) for x in spec.split(":")]
        self.first, self.every, self.n = v[0], (v[1] if len(v) > 1 else 30.0), int(v[2] if len(v) > 2 else 3)
        self.modem, self.eng_ref = modem, eng_ref
        self.sent, self.got, self.lost, self.results = {}, set(), [], []
        self.stop = False

    def start(self):
        threading.Thread(target=self._run, daemon=True).start()

    def _read(self, t):
        p = self.modem.p
        return p.read(t)

    def _wait_for(self, words, timeout):
        buf, end = b"", time.time() + timeout
        while time.time() < end:
            buf += self._read(0.1)
            for w in words:
                if w in buf:
                    return w, buf
        return None, buf

    def _echo(self, secs):
        """Send numbered lines for secs, collect echoes."""
        import re
        p, end, nxt, rx = self.modem.p, time.time() + secs, 0.0, b""
        while time.time() < end and not self.stop:
            if time.time() >= nxt:
                i = len(self.sent)
                self.sent[i] = time.time()
                p.write(f"<{i:05d}:the quick brown fox jumps over the lazy dog>\n")
                nxt = time.time() + 0.25
            rx += self._read(0.05)
            for m in re.finditer(rb"<(\d{5}):the quick brown fox jumps over the lazy dog>", rx):
                self.got.add(int(m.group(1)))
            rx = rx[-200:]
        time.sleep(0.5)                                  # last echoes
        rx += self._read(0.5)
        for m in re.finditer(rb"<(\d{5}):the quick brown fox jumps over the lazy dog>", rx):
            self.got.add(int(m.group(1)))

    def _report_echo(self, tag):
        missing = [i for i in self.sent if i not in self.got]
        new = [i for i in missing if i not in self.lost]
        self.lost += new
        log(f"retrain test {tag}: echo {len(self.got)}/{len(self.sent)} lines back"
            + (f", missing {new[:12]}{' ...' if len(new) > 12 else ''}" if new else ", none missing"))

    def _run(self):
        time.sleep(1.0)
        termios.tcflush(self.modem.p.fd, termios.TCIFLUSH)
        self._echo(self.first)
        self._report_echo("before retrain #1")
        for k in range(1, self.n + 1):
            if self.stop:
                return
            time.sleep(1.3)                              # escape guard time (S12 = 1 s)
            self.modem.p.write("+++")
            w, buf = self._wait_for([b"OK"], 3.0)
            if not w:
                log(f"retrain test #{k}: no OK after +++ ({buf[-80:]!r})"); break
            t0 = time.time()
            log(f"retrain test #{k}: Lenovo in command mode, sending ATO1")
            self.modem.p.write("ATO1\r")
            w, buf = self._wait_for([b"CONNECT", b"NO CARRIER", b"ERROR"], 60.0)
            dt = time.time() - t0
            txt = " ".join(buf.decode(errors="replace").split())
            log(f"retrain test #{k}: {w.decode() if w else 'TIMEOUT'} after {dt:.1f} s ({txt[-60:]})")
            self.results.append((k, w.decode() if w else "TIMEOUT", round(dt, 1)))
            if w != b"CONNECT":
                break
            self._echo(self.every if k < self.n else 8.0)
            self._report_echo(f"after retrain #{k}")
        log(f"retrain test results: {self.results}; lost lines {len(self.lost)} of {len(self.sent)}")
        self.modem.p.connected = True
        self.eng_ref[0].stop("retrain test done")


class LenovoClient:
    """The Lenovo as the Dreamcast stand-in: after its CONNECT, a client pppd runs on its tty inside
    network namespace NETNS (else the kernel would route 192.168.1.98 <-> .99 locally, not over the
    line). With --test, pppspeed.py runs in the namespace once the client's address is up, then the
    call ends."""
    def __init__(self, a, eng_ref):
        self.a, self.eng_ref = a, eng_ref
        self.modem = LenovoModem(a.tty, ec=a.lenovo_ec, extra=a.lenovo_at)
        self.proc = self.test = None
        self.result = None
        self.retrain = RetrainTester(a.retrain_test, self.modem, eng_ref) if a.retrain_test else None
        if self.retrain:
            return                                       # no client pppd, no namespace (no root needed)
        subprocess.run(["ip", "netns", "del", NETNS], stderr=subprocess.DEVNULL)
        subprocess.run(["ip", "netns", "add", NETNS], check=True)
        subprocess.run(["ip", "-n", NETNS, "link", "set", "lo", "up"], check=True)
        log(f"network namespace {NETNS} ready for the client pppd")

    def argv(self):
        a = self.a
        v = ["ip", "netns", "exec", NETNS, "pppd", a.tty, str(a.client_baud), "nodetach", "local", "crtscts", "noauth",
             "noipdefault", "ipcp-accept-local", "ipcp-accept-remote", "nodefaultroute", "noccp", "noipv6",
             "nopersist", "maxfail", "1", "lcp-echo-interval", "0", "lcp-max-terminate", "1", "logfile", f"{a.out}-client-pppd.log"]
        return v + (["debug"] if a.debug else []) + a.client_opt

    def on_block(self, eng):
        if self.retrain:
            if self.modem.connected and not getattr(self, "rt_started", False):
                self.rt_started = True
                log("Lenovo connected; retrain test starting")
                self.retrain.start()
            return
        if self.proc is None:
            if self.modem.connected:
                v = self.argv()
                log(f"Lenovo connected; client pppd: {' '.join(v)}")
                self.proc = subprocess.Popen(v, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
                threading.Thread(target=self._watch, daemon=True).start()
            return
        if self.proc.poll() is not None and self.test is None:
            eng.stop(f"client pppd exited ({self.proc.returncode})")

    def _watch(self):
        """Wait for the client's IP address, then run the test (or just report the link)."""
        t0 = time.time()
        while time.time() - t0 < 90 and self.proc.poll() is None:
            out = subprocess.run(["ip", "-n", NETNS, "-4", "addr"], capture_output=True, text=True).stdout
            if f"inet {self.a.dc_ip}" in out:
                break
            time.sleep(0.5)
        else:
            log("client PPP link never came up"); return
        log(f"client PPP link up after {time.time() - t0:.1f} s ({self.a.dc_ip} in {NETNS})")
        if not self.a.test:
            return
        cmd = ["ip", "netns", "exec", NETNS, sys.executable, os.path.join(HERE, "pppspeed.py"),
               "--server", self.a.local_ip, "--json", f"{self.a.out}-speed.json"]
        self.test = subprocess.Popen(cmd, stdout=subprocess.PIPE, text=True)
        for line in self.test.stdout:
            log(line.rstrip())
        self.test.wait()
        self.eng_ref[0].stop("speed test done")

    def close(self):
        if self.retrain:
            self.retrain.stop = True; time.sleep(0.3)
        for p in (self.test, self.proc):
            if p and p.poll() is None:
                p.send_signal(signal.SIGHUP if p is self.proc else signal.SIGTERM)
                try: p.wait(timeout=8)
                except subprocess.TimeoutExpired: p.kill(); p.wait()
        try:
            self.modem.hang_up()
        except Exception as e:
            log(f"Lenovo hang-up/diag failed: {e}")
        if not self.retrain:
            subprocess.run(["ip", "netns", "del", NETNS], stderr=subprocess.DEVNULL)


def ensure_speedtest(port=8000):
    """Start speedtest.py (the server side of pppspeed) unless something already listens on the port."""
    with socket.socket() as s:
        if s.connect_ex(("127.0.0.1", port)) == 0:
            return None
    log("starting speedtest.py on port %d" % port)
    p = subprocess.Popen([sys.executable, os.path.join(HERE, "speedtest.py"), "--port", str(port)],
                         stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    time.sleep(1.0)
    return p


# Dead-session check, as an ISP's access server does: if the Dreamcast stops answering LCP echoes for
# ~30-40 s, pppd ends the session and the call is hung up. Adaptive = only when it sent us nothing, so
# it adds no traffic during play. 3 x 10 s rides out a retrain (~20 s). Off in a replay (no live peer).
LCP_ECHO = ["lcp-echo-interval", "10", "lcp-echo-failure", "3", "lcp-echo-adaptive"]


def pppd_argv(a):
    argv = ["pppd", "{tty}", "115200", "nodetach", "local", "logfd", "2", "logfile", f"{a.out}-pppd.log",
            f"{a.local_ip}:{a.dc_ip}", "noproxyarp", "nodefaultroute", "noccp", "nopersist", "maxfail", "1",
            "noipv6"] + (["lcp-echo-interval", "0"] if a.replay else LCP_ECHO)
    for d in a.dns:
        argv += ["ms-dns", d]
    argv += ["noauth"]
    if a.debug:
        argv += ["debug"]
    return argv + a.pppd_opt


def ata_line_status(ata):
    """Read-only look at the SPA's Phone 1 state (admin/status.xml) to say why no call came."""
    try:
        import ataprov, re as _re, urllib.request as _u
        ataprov.spa_login(ata)
        t = _u.urlopen(f"http://{ata}/admin/status.xml", timeout=5).read().decode("latin1")
        d = dict(_re.findall(r"<(\w+)[^>]*>([^<]*)<", t))
        hook, st, tone = d.get("Hook_State_1_"), d.get("Call_1_State_1_"), d.get("Call_1_Tone_1_")
        why = ""
        if hook == "Off" and tone in ("Dial", "Reorder") or st == "Invalid":
            why = " -> the ATA got no dialed digits: the Lenovo's tones are stuck, unplug and replug it"
        elif hook == "On":
            why = " -> the ATA never saw the line go off-hook (cord in Phone 1?)"
        return f"hook {hook}, call {st}, tone {tone}{why}"
    except Exception as e:
        return f"unavailable ({e})"


def ata_call(a, lenovo_mode, eng_ref):
    """Start our SIP server and wait for the ATA's INVITE. Lenovo: it dials into the ATA's Phone 1
    first (the ATA gives dial tone, collects the DTMF digits, then calls us). -> (server, call or None)"""
    got, box = threading.Event(), {}

    def on_call(number, call):
        box["call"] = call; got.set()
    server = SipServer(port=a.sip_port, rtp_port=a.rtp_port, on_call=on_call)
    server.client = None
    log(f"SIP server on UDP {a.sip_port} (RTP {a.rtp_port}), waiting for the ATA to call")
    wait = a.wait
    if lenovo_mode:
        server.client = LenovoClient(a, eng_ref)
        server.client.modem.dial(a.dial)
        wait = 30.0
    else:
        log("Pick up / start a dial-up on the phone port of the ATA now")
    if not got.wait(wait):
        log(f"no INVITE from the ATA in {wait:.0f} s (registered? dial plan? cable on Phone 1?)")
        if a.ata_host:
            log("ATA line status: " + ata_line_status(a.ata_host))
        return server, None
    c = box["call"]
    log(f"ATA call for number {c['number']!r}: SoftV90 answers in {a.answer_at:.1f} s")
    return server, c


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--replay", help="recording directory (line-rx.wav + softv90-tx.wav) instead of the live line")
    ap.add_argument("--fast", action="store_true", help="replay: run as fast as possible (default: real time)")
    ap.add_argument("--peer-cmd", help="run this instead of pppd ({tty} = pty slave path)")
    ap.add_argument("--local-ip", default="192.168.1.98")
    ap.add_argument("--dc-ip", default="192.168.1.99")
    ap.add_argument("--dns", action="append", default=[], help="ms-dns for the Dreamcast (repeatable)")
    ap.add_argument("--nat", action="store_true",
                    help="live: share this PC's internet with the Dreamcast (temporary NAT rules from "
                         "DreamDial, removed on exit); default DNS = DreamPi's servers")
    ap.add_argument("--no-rt", dest="rt", action="store_false",
                    help="live: old call loop (applemodem --pipe + Python 10 ms blocks) instead of librtline")
    ap.add_argument("--pppd-opt", action="append", default=[], help="extra pppd option (repeatable)")
    ap.add_argument("--no-debug", dest="debug", action="store_false", help="no pppd debug log")
    ap.add_argument("--max-queue", type=int, default=512,
                    help="downstream bytes allowed in SoftV90's queue (latency: 512 B ~ 0.1 s at 48k)")
    ap.add_argument("--shape", type=float, default=0.0, metavar="FRACTION",
                    help="latency: shape ppp0 with cake at FRACTION x the downstream line rate (e.g. 0.85), "
                         "so a download does not queue in the pty in front of pings / game packets; 0 = off")
    ap.add_argument("--pingload", type=float, default=-1.0, metavar="SECS",
                    help="latency: run pingload.py (idle + loaded ping to the Dreamcast) SECS after ppp is up, "
                         "results in the call log and <out>-pingload.json; -1 = off")
    ap.add_argument("--pingload-arg", action="append", default=[], help="extra pingload.py argument (repeatable)")
    ap.add_argument("--start-timeout", type=float, default=5.0,
                    help="start pppd at the first upstream PPP frame, or after this many s of data mode "
                         "(0 = at once, as the first live call did)")
    ap.add_argument("--secs", type=float, default=600.0, help="max call length after answering")
    ap.add_argument("--wait", type=float, default=180.0, help="live: max seconds to wait for the Dreamcast")
    ap.add_argument("--gain", type=float, default=None, help="default 1.4 (Dreamcast), 2.5 (Lenovo)")
    ap.add_argument("--max-pwr", type=float, default=None, help="INFO0d max power, dBm0: default -4.5 (Dreamcast), -6.5 (Lenovo)")
    ap.add_argument("--down-max", type=int, default=0)
    ap.add_argument("--v34-only", action="store_true", help="don't offer V.90: answer as a V.34 modem (up to 33 600)")
    ap.add_argument("--up-max", type=int, default=14,
                    help="manual upstream ceiling, units of 2400 bit/s (default 14 = 33 600: the line probe "
                         "and the client's symbol rate decide per call)")
    ap.add_argument("--up3429", dest="up3429", action="store_true", default=True, help=argparse.SUPPRESS)
    ap.add_argument("--no-up3429", dest="up3429", action="store_false",
                    help="do not let the client choose 3429 baud upstream")
    ap.add_argument("--info1-pwr-red", type=int, default=0, metavar="DB",
                    help="experiment: INFO1d minimum power reduction (0-7 dB) the client must apply to its transmitter")
    ap.add_argument("--info1-add-pwr-red", type=int, default=0, metavar="DB",
                    help="experiment: INFO1d bits 15:17, extra power reduction (0-7 dB) the client may apply "
                         "(V.90 Table 10 Note 2: may give a faster downstream)")
    ap.add_argument("--info1-carrier", action="append", default=[], metavar="SR:lo|hi",
                    help="experiment: which carrier INFO1d tells the client to use at symbol rate SR (3 = 3000, "
                         "4 = 3200 baud), e.g. 4:hi = 1920 Hz instead of 1829 Hz (only if the client has it)")
    ap.add_argument("--info1-cap", action="append", default=[], metavar="SR:DRN",
                    help="experiment: cap the INFO1d projected rate of symbol rate SR (0-5 = 2400 2743 2800 3000 "
                         "3200 3429) at DRN x 2400; DRN 0 marks the rate unusable (Table 9/V.90), e.g. 3:0 + 4:0 "
                         "leaves 3429 as the only upstream choice the client may make")
    ap.add_argument("--add-noise", type=float, default=None, metavar="DBFS",
                    help="ata experiment: add white noise at this level (dBFS, mu-law full scale) to our downstream")
    ap.add_argument("--no-dial-tone", action="store_true")
    ap.add_argument("--dial-tone", default="north-america", choices=sorted(DIAL_TONES), metavar="REGION",
                    help="dial tone of a region: " + ", ".join(DIAL_TONES))
    ap.add_argument("--tone-level", type=float, default=None, metavar="DBM0",
                    help="dial tone level per tone (default -13; one-tone regions +3 dB)")
    ap.add_argument("--am-arg", action="append", default=[])
    ap.add_argument("--out", default=None,
                    help="prefix for recordings and logs (default: a new folder captures/<date>/<time>-pppbridge-<caller>/call)")
    ap.add_argument("--no-record", dest="record", action="store_false")
    ap.add_argument("--ring", type=float, default=0.0, metavar="SECS",
                    help="with --no-record: keep the last SECS of line audio and save them only if the "
                         "call drops (the modem link fails rather than a normal hang-up)")
    ap.add_argument("--listen", metavar="FIFO",
                    help="write the line audio (dial tone, DTMF, handshake) as 8 kHz mono s16le to "
                         "this FIFO until data mode, like an old modem speaker")
    ap.add_argument("--win-back", action="store_true",
                    help="experiment: renegotiate once the line is clean again while the downstream stayed low "
                         "after a retrain (the Dreamcast may step down instead)")
    ap.add_argument("--listen-always", action="store_true",
                    help="with --listen: keep the speaker on for the whole call (hear retrains / renegotiations)")
    ap.add_argument("--ring-save-always", action="store_true",
                    help="with --ring: save the last SECS of every answered call, not only dropped ones")
    ap.add_argument("--no-v42bis", dest="v42bis", action="store_false",
                    help="V.42 without V.42bis compression (default: V.42 + V.42bis, async fallback without an ODP)")
    ap.add_argument("--no-v42", dest="v42", action="store_false", help="plain async only: no V.42, no V.42bis")
    ap.add_argument("--v42", action="store_true", default=True, help=argparse.SUPPRESS)      # old flags, now the default
    ap.add_argument("--v42bis", action="store_true", default=True, help=argparse.SUPPRESS)
    ap.add_argument("--trn1d", type=int, default=0, help="experiment: TRN1d symbols (2040 .. 32000; 0 = 2040)")
    ap.add_argument("--trn2d", type=int, default=0, help="experiment: TRN2d symbols at start-up (0 = 4080)")
    ap.add_argument("--reneg-trn2d", type=int, default=0,
                    help="TRN2d symbols in a rate renegotiation (0 = 2040; up to 15996 = 2 s)")
    ap.add_argument("--no-v34-auto-up", dest="v34_auto_up", action="store_false",
                    help="V.34 client: do not renegotiate when the data-mode SNR allows a higher upstream rate")
    ap.add_argument("--no-auto-reneg", dest="auto_reneg", action="store_false",
                    help="do not renegotiate by ourselves when the upstream collapses in data mode")
    ap.add_argument("--glitch-comp", default="", metavar="PLAY[:CAP]",
                    help="experiment: at each real Apple modem glitch shift our playback by PLAY samples "
                         "(+ = later) and drop CAP more capture samples")
    ap.add_argument("--glitch-test", default="", metavar="SECS[:nofix]",
                    help="test: SECS into data mode fake the Apple modem's glitch (9 packets of 9 zero samples); "
                         ":nofix turns the fix off for that call")
    ap.add_argument("--slip-test", default="", metavar="SECS:N[:UNDO_MS]",
                    help="test: SECS into data mode insert N zero samples into the downstream (like the Apple "
                         "modem's 9-sample zero packets), optionally removing them again UNDO_MS later")
    ap.add_argument("--our-retrain-test", type=float, default=0.0, metavar="SECS",
                    help="test: start a retrain from our side SECS into data mode (back to phase 2)")
    ap.add_argument("--reneg-test", type=float, default=0.0, metavar="SECS",
                    help="test: start a rate renegotiation from our side SECS into data mode")
    ap.add_argument("--caller", choices=("dreamcast", "lenovo"), default="dreamcast",
                    help="lenovo: the Lenovo USB modem dials in and runs its own pppd (no Dreamcast needed)")
    ap.add_argument("--tty", default="/dev/ttyACM0", help="Lenovo serial port")
    ap.add_argument("--line", choices=("apple", "ata"), default="apple",
                    help="ata: the caller is on a SIP ATA's phone port (sipline.py) instead of the inducer + Apple modem")
    ap.add_argument("--dial", default=None, help="lenovo: number to dial (default 1; ata: 1234)")
    ap.add_argument("--ata-host", default=None, help="ata: the adapter's address (for the 'why no call' check)")
    ap.add_argument("--sip-port", type=int, default=5060, help="ata: our SIP server port")
    ap.add_argument("--rtp-port", type=int, default=40000, help="ata: our RTP port")
    ap.add_argument("--answer-at", type=float, default=2.5,
                    help="lenovo: seconds after dialing to answer (ata: seconds after the SIP answer)")
    ap.add_argument("--lenovo-plain", dest="lenovo_ec", action="store_false",
                    help="lenovo: plain async, no V.42 / V.42bis (default: ask for both)")
    ap.add_argument("--lenovo-ec", action="store_true", default=True, help=argparse.SUPPRESS)  # old flag, now the default
    ap.add_argument("--lenovo-at", action="append", default=[], help="lenovo: extra AT command (repeatable)")
    ap.add_argument("--client-opt", action="append", default=[], help="lenovo: extra client pppd option")
    ap.add_argument("--client-baud", type=int, default=460800,
                    help="lenovo: DTE rate of the Lenovo's port (115200 capped V.42bis downloads near 9 kB/s)")
    ap.add_argument("--test", action="store_true",
                    help="lenovo: run pppspeed.py once the link is up, then end the call")
    ap.add_argument("--retrain-test", default="", metavar="FIRST[:EVERY[:N]]",
                    help="lenovo: no pppd; echo a test pattern, retrain from the Lenovo (+++ ATO1) FIRST s after "
                         "CONNECT, then every EVERY s (default 30), N times (default 3)")
    a = ap.parse_args()
    if a.retrain_test:
        a.caller = "lenovo"
        a.peer_cmd = a.peer_cmd or shlex.join([sys.executable, os.path.join(HERE, "ptyecho.py"), "{tty}"])
        a.start_timeout = 0
    lenovo_mode = a.caller == "lenovo" and not a.replay
    ata = a.line == "ata" and not a.replay
    if a.dial is None:
        a.dial = "1234" if ata else "1"          # ATA dial plan (xx.): any digits, sent after the short timer
    if a.out is None:
        a.out = "/tmp/pppbridge-replay" if a.replay else \
            run_prefix("pppbridge", ("lenovo" if lenovo_mode else "dreamcast")
                       + ("-ata" if ata else "" if a.rt else "-oldloop"))
    if not a.replay:
        start_call_log(a.out + ".log")
        log(f"recording + logs: {os.path.dirname(os.path.abspath(a.out))}/")
    if ata and a.gain is None:
        # digital µ-law path: the session puts out ucode_linear(u) x amp / P3_NOM_PEAK = x 4000 / 8031, so
        # gain 8031 / 4000 makes every PCM sample an exact µ-law level and SipLine's encode sends the very
        # Ucode the client trained on. (Gain 1.0 until 2026-12-06 re-quantized the downstream ~6 dB lower:
        # 52k set Ucodes 16..102 went out as 8..86, quiet end squeezed - the ~48k ATA ceiling suspect.)
        a.gain = 8031.0 / 4000.0
    if a.caller == "lenovo" and a.gain is None:
        a.gain = 2.5                                   # the Lenovo's best (52 000) setting, see linesweep
    # Dreamcast: less analog gain + a higher digital power cap gave the cleanest signal at the DC's 48k
    # ceiling (sweep 2026-11-29: same rate at 2.0/-6.5 but a cleaner signal at 1.4/-4.5; the Apple
    # modem's analog path adds error at gain 2.0).
    if a.gain is None:
        a.gain = 1.4
    if a.max_pwr is None:
        a.max_pwr = -6.5 if a.caller == "lenovo" else -4.5
    hostnet = None
    if a.nat:
        import logging
        sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "archive", "python-app"))
        import dreamdial_engine as DL
        logging.basicConfig(level=logging.INFO, format="[nat] %(message)s")
        if not a.dns:
            a.dns = list(DL.DEFAULT_DNS)

    if not a.v42:
        a.v42bis = False                               # --no-v42 also turns compression off
    cfg = LineConfig(trn1d=a.trn1d, trn2d=a.trn2d, rtrn2d=a.reneg_trn2d, reneg_test=a.reneg_test, retrain_test=a.our_retrain_test, slip_test=a.slip_test,
                     glitch_test=a.glitch_test, glitch_comp=a.glitch_comp, auto_reneg=a.auto_reneg, v34_auto_up=a.v34_auto_up, win_back=a.win_back, v42=a.v42, v42bis=a.v42bis, gain=a.gain, max_pwr=a.max_pwr, down_max=a.down_max, v34_only=a.v34_only, up_max=a.up_max, up3429=a.up3429, wait=a.wait,
                     info1_cap=tuple(tuple(int(x) for x in c.split(":")) for c in a.info1_cap), info1_pwr_red=a.info1_pwr_red, info1_add_pwr_red=a.info1_add_pwr_red,
                     info1_carrier=tuple((int(c.split(":")[0]), 2 if c.split(":")[1].lower().startswith("h") else 1) for c in a.info1_carrier),
                     dial_tone=not a.no_dial_tone, dt_region=a.dial_tone, dt_dbm0=dial_tone_level(a.dial_tone, a.tone_level),
                     am_args=a.am_arg, out=a.out, rt=a.rt)
    peer = shlex.split(a.peer_cmd) if a.peer_cmd else pppd_argv(a)
    if peer[0] == "pppd" and os.geteuid() != 0:
        sys.exit("pppd needs root (/dev/ppp): run with sudo, or use --peer-cmd for a dry run")
    if not a.replay:
        import hwaccess
        if not ata:
            hwaccess.require(what="the live line")
        if lenovo_mode:
            hwaccess.require(a.tty, apple=not ata)    # ATA path: only the Lenovo's tty
        if not lenovo_mode and not ata and not dtmf_selftest():
            sys.exit("DTMF self-test failed")

    if a.replay:
        line = ReplayLine(a.replay, pace=not a.fast)
        cfg.v42_monitor = True                         # the recorded client acknowledges the live call's frames
        if a.down_max == 0 and "10-dreamcast" in a.replay:
            cfg.down_max = 40000                       # recording 10 was made with a 40 000 cap
    br = PtyBridge(peer, a.max_queue, a.start_timeout, 0.0 if a.replay else a.shape, a.local_ip)
    if not a.replay:
        br.pingload, br.pingload_args, br.dc_ip, br.out = a.pingload, a.pingload_arg, a.dc_ip, a.out
    client, st_server, eng_ref, sip = None, None, [None], None
    on_block = br.on_block
    if ata:
        if lenovo_mode and a.test:
            st_server = ensure_speedtest()        # before dialing: its 1 s start-up wait must not stall the call
        sip, call = ata_call(a, lenovo_mode, eng_ref)
        if lenovo_mode:
            client = sip.client
        if call is None:
            if client: client.close()
            sip.close()
            sys.exit("no call from the ATA")
        line = SipLine(call, sip, a.answer_at)
        if a.add_noise is not None:
            line.noise_rms = 32124 * 10 ** (a.add_noise / 20)
            log(f"EXPERIMENT: adding white noise at {a.add_noise:g} dBFS to the downstream")
        if lenovo_mode:
            def both(eng):
                br.on_block(eng); client.on_block(eng)
            on_block = both
    elif lenovo_mode:
        if a.test:
            st_server = ensure_speedtest()
        client = LenovoClient(a, eng_ref)
        line = LenovoLine(cfg, a.secs, client.modem, a.answer_at)

        def both(eng):
            br.on_block(eng); client.on_block(eng)
        on_block = both
    elif not a.replay:
        line = AppleLine(cfg, a.secs)
    eng = LineEngine(line, cfg, a.secs, on_data_mode=br.on_data_mode, on_upstream=br.on_upstream,
                     on_block=on_block, record=a.record and not a.replay,
                     ring=0.0 if a.replay else a.ring)
    eng_ref[0] = eng
    speaker = HandshakeSpeaker(a.listen, mute_after=float("inf") if a.listen_always else 0.5) if a.listen else None
    if speaker:
        eng.on_audio = speaker.feed
    signal.signal(signal.SIGINT, lambda *_: eng.stop("interrupted"))
    signal.signal(signal.SIGTERM, lambda *_: eng.stop("terminated"))
    signal.signal(signal.SIGHUP, lambda *_: eng.stop("terminal closed"))
    why = "error"
    try:
        if a.nat and not a.replay:
            hostnet = DL.HostNet(a.dc_ip)
            hostnet.setup()
            log(f"NAT up for {a.dc_ip}, DNS {' '.join(a.dns)}")
        why = eng.run()
    finally:
        if speaker:
            speaker.close()
        if client:
            client.close()                # client pppd, Lenovo hang-up + its AT#UD report, namespace
        br.close()
        if sip:
            sip.close()
        if st_server:
            st_server.terminate()
        if hostnet:
            hostnet.teardown()
            log("NAT rules removed")
        if eng.record:
            eng.save()                    # first: the call recording must survive whatever follows
        elif eng.link and eng.link.ended and eng.save_ring():
            log(f"call dropped: saved its last {a.ring:.0f} s of line audio for diagnosis")
        elif eng.link and a.ring_save_always and eng.save_ring():
            log(f"call recording: saved its last {a.ring:.0f} s of line audio")
    log(f"call ended: {why}")
    if eng.link:
        log(f"SoftV90: {eng.link.up_bytes} bytes upstream, {eng.link.down_bytes} bytes queued downstream, "
            f"{eng.link.sess.txq()['sent'] if eng.link.sess.info()['stage'] in (4, 5) else 0} sent")
    v = eng.link.sess.v42_info() if eng.link else None
    if v:
        log("V.42 final: " + ", ".join(f"{k} {v[k]}" for k in v))
    log(br.up.summary())
    log(br.down.summary())
    return 0


if __name__ == "__main__":
    sys.exit(main())
