#!/usr/bin/env python3
"""Real-hardware V.90 start-up: SoftV90 answers through the Apple USB Modem (applemodem --pipe)
and runs V.8 + phase 2 against a real analogue modem.

Callers:
  --caller dreamcast (default): the Dreamcast is on the other inducer port. We hold the Apple
      modem off-hook and wait for loop current (series inducer: current only flows once the
      Dreamcast picks up), play a dial tone, listen for its DTMF digits, then answer.
  --caller lenovo: the Lenovo AT modem dials blind (ATX3DT1) and we answer after --answer-at s.
      Note: on the series inducer the Lenovo oscillates (1778 Hz) in originate mode.

SoftV90 currently stops after phase 2 ranging, so the call cannot reach data mode; this shows
how far a real modem gets with our code. Run as root:  sudo python3 src/hw/v90call.py
Build first as your user: make && make applemodem
"""
import argparse, ctypes as C, math, os, re, select, signal, subprocess, sys, termios, threading, time, tty, wave

import numpy as np

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.insert(0, os.path.join(ROOT, "src"))
from sim.native import (P2_RANGED, P3D_STATES, P3RX_STATES, P4D_STATES, PROBE_FREQ, SYM_RATES,  # noqa: E402,F401
                        Session, info1av_unpack, info1c_unpack, items, menu, lib)
lib.sv_sess_v8dbg.argtypes = [C.c_void_p, C.POINTER(C.c_long), C.POINTER(C.c_uint8)]

ap = argparse.ArgumentParser()
ap.add_argument("--caller", choices=("dreamcast", "lenovo"), default="dreamcast")
ap.add_argument("--tty", default="/dev/ttyACM0", help="Lenovo serial port (--caller lenovo)")
ap.add_argument("--secs", type=float, default=60.0, help="max seconds of call after answering starts")
ap.add_argument("--data-secs", type=float, default=20.0, help="seconds to stay on line once data mode is reached")
ap.add_argument("--max-pwr", type=float, default=-6.5,
                help="max digital-modem transmit power declared in INFO0d, dBm0 (-0.5 .. -16); the analogue "
                     "modem keeps its constellations' average power under the matching V.90 Table 15 limit")
ap.add_argument("--down-max", type=int, default=0,
                help="cap the downstream rate offered in Jd, bit/s (e.g. 40000; 0 = all up to 56000)")
ap.add_argument("--rd-ucode", type=int, default=0,
                help="experiment: Ucode for Rd/Rt during rate renegotiation (0 = largest code, per V.90 8.6.4)")
ap.add_argument("--cidx-rev", action="store_true",
                help="experiment: apply the CP per-interval constellation indices in reverse interval order")
ap.add_argument("--up-max", type=int, default=12,
                help="max upstream rate offered in MP, in units of 2400 bit/s (12 = 28 800)")
ap.add_argument("--wait", type=float, default=180.0, help="dreamcast: max seconds to wait for off-hook + dialing")
ap.add_argument("--answer-at", type=float, default=2.0, help="lenovo: seconds after dialing to start answering")
ap.add_argument("--answer-delay", type=float, default=0.5,
                help="dreamcast: seconds after the end of dialing before answering")
ap.add_argument("--digit-gap", type=float, default=2.0, help="dreamcast: silence that ends the number (as DreamPi)")
ap.add_argument("--blind-after", type=float, default=15.0,
                help="dreamcast: answer anyway this long after off-hook if no digits were heard (0 = never)")
ap.add_argument("--no-dial-tone", action="store_true", help="dreamcast: send silence instead (blind-dial setting)")
ap.add_argument("--dt-dbm0", type=float, default=-13.0,
                help="dial tone level per tone, assuming G.711 full scale (default -13, as DreamPi)")
ap.add_argument("--reg26", default="0xC2",
                help="DAA reg 26 (DC termination) before off-hook; ILIM (0x02) stops the series-inducer oscillation, "
                     "DCV = 3.5 V (0xC0) adds headroom; '' = leave")
ap.add_argument("--gain", type=float, default=2.0,
                help="scale SoftV90 output before the line (2.0: no intersample overshoot past full scale on the "
                     "52k set, coarse-set calls error-free; 2.5 overloads on top Ucodes, see staircase.py)")
ap.add_argument("--am-arg", action="append", default=[],
                help="extra applemodem argument, repeatable (e.g. --am-arg=--reg-write --am-arg=26=0x00)")
ap.add_argument("--lenovo-at", action="append", default=[],
                help="lenovo: extra AT command sent after the init string, repeatable (e.g. --lenovo-at AT+GCI=B5)")
ap.add_argument("--out", default="/tmp/v90call", help="prefix for -rx.wav / -tx.wav / -applemodem.log")
ap.add_argument("--selftest", action="store_true", help="test the DTMF detector on synthetic audio and exit")
ARGS = ap.parse_args()

FS = 8000
BLOCK = 80
V8_STATES = {0: "silence", 1: "ANSam, waiting for CM", 2: "sending JM", 3: "final gap", 4: "done", 5: "failed"}
V90_SERVER = menu(modn=items(1, 2), has_pcm=1, pcm_digital=1, has_access=1, acc_digital=1)
T0 = time.time()


P2_STATUS = {0: "running", 1: "RANGED (probing)", 2: "FAILED", 3: "DONE"}
P2_STATES = ["INFO0", "Tone B", "Tone B reversal", "wait 2nd Tone A reversal", "wait Tone A",
             "Tone A", "wait Tone B reversal", "Tone A tail", "done",
             "receiving L1/L2", "Tone B, wait Tone A + reversal", "Tone B reversal 2", "sending L1/L2",
             "sending INFO1d", "wait INFO1a",
             "sending L1/L2", "Tone A + reversal", "wait Tone B reversal", "receiving L1/L2",
             "Tone A, wait INFO1d", "sending INFO1a"]


def log_phase2_result(sess):
    p = sess.p2_info()
    pr = sess.probe()
    if pr["ok"]:
        log(f"  L1/L2 from the caller: {pr['nframes']} frames, level {pr['level_dbfs']:.1f} dBFS, "
            f"offset {pr['freq_off']:+.3f} Hz, clock {pr['ppm']:+.1f} ppm")
        log("  gain dB: " + " ".join(f"{f}:{g:+.1f}" for f, g in zip(PROBE_FREQ, pr["gain_db"])))
        log("  SNR dB:  " + " ".join(f"{f}:{v:.0f}" for f, v in zip(PROBE_FREQ, pr["snr_db"])))
        log("  upstream projection: " + ", ".join(
            f"{s}: {max(pr['rate'][i]) * 2400} ({max(pr['snr_eq'][i]):.1f} dB)" for i, s in enumerate(SYM_RATES)))
    else:
        log(f"  no usable L1/L2 measurement ({pr['nframes']} frames)")
    if p["info1_tries"]:
        d = info1c_unpack(sess.p2_bits(1))
        log(f"  INFO1d sent ({p['info1_tries']}x): rates " +
            ", ".join(f"{s}:{r[2] * 2400}{'H' if r[0] else ''}/pre{r[1]}" for s, r in zip(SYM_RATES, d["rates"])) +
            f", freq offset {d['freq_offset']}")
    if p["peer1_frames"]:
        a = info1av_unpack(sess.p2_bits(2))
        log(f"  INFO1a received: mode {a['mode']} ({'V.90' if a['mode'] == 6 else 'V.34'}), "
            f"upstream symbol rate {SYM_RATES[a['sr_a2c']] if a['sr_a2c'] < 6 else a['sr_a2c']}, "
            f"UINFO {a['uinfo']}, MD length {a['md_len']}, freq offset {a['freq_offset']}")


def log_phase3(sess, last):
    """Log phase 3 progress; returns the new (state, rx state) key."""
    p3 = sess.p3()
    i = p3.info()
    key = (i["state"], i["rx_state"], i["n_s"], i["n_rev"])
    if key != last:
        r = p3.rx.info()
        log(f"SoftV90: phase 3 | tx {P3D_STATES[i['state']]}, rx {P3RX_STATES[r['state']]}, "
            f"S seen {i['n_s']}, S->S-bar {i['n_rev']}, rx SNR {r['snr']:.1f} dB (PP {r['pp_snr']:.1f}), "
            f"Jd sent {i['jd_sent']}, DIL reps {i['dil_reps']}")
        if last is None:
            c = sess.p3_config()
            log(f"  phase 3 config: upstream {c['S']:.0f} baud, carrier {c['fc']:.1f} Hz, UINFO {c['uinfo']}")
        if r["dil_count"] and (last is None or last[1] < 6 <= key[1]):
            d = p3.rx.dil()
            log(f"  Ja / DIL request: N={d['n']} LSP={d['lsp']} LTP={d['ltp']} H={d['h']} REF={d['ref']}")
            log(f"  Ucodes: {d['ucode']}")
    return key


def mulaw_table1(u):
    """V.90 Table 1 linear value of mu-law Ucode u (0 .. 32124)."""
    s, q = u >> 4, u & 15
    return 4 * (((2 * q + 33) << s) - 33)


def cp_power_dbm0(c):
    """Average power of a CP's constellation set per V.90 8.5.2 (modulus-encoder weights), expressed as
    the dBm0 value it corresponds to on the Table 15 scale (-0.5 dBm0 = 15124^2, -6 dBm0 = 8028^2)."""
    ms = [c["consts"][k] for k in c["cidx"]]
    if not all(ms):
        return None
    K = c["drn"] + (20 if c["is_cp"] else 8) - (6 - c["sr"])
    R, A, tot = [(1 << K) - 1], 1, 0
    for u in ms: R.append(R[-1] // len(u))
    for i, u in enumerate(ms):
        Ki = R[i] % len(u)
        for j, code in enumerate(u):          # labels in increasing magnitude
            n = A * (R[i + 1] + 1) if j < Ki else ((1 << K) - A * (R[i] - R[i + 1]) if j == Ki else A * R[i + 1])
            tot += mulaw_table1(code) ** 2 * n
        A *= len(u)
    return -0.5 + 10 * math.log10(tot / (6 << K) / 15124 ** 2)


def fmt_cp(c):
    rate = (c["drn"] + (20 if c["is_cp"] else 8)) * 8000 / 6
    shp = f"Sr {c['sr']} ld {c['ld']} a1 {c['a1'] / 64:+.3f} a2 {c['a2'] / 64:+.3f} b1 {c['b1'] / 64:+.3f} b2 {c['b2'] / 64:+.3f}"
    consts = "; ".join(f"#{k}: {len(u)} pts {u[0]}..{u[-1]}" for k, u in enumerate(c["consts"]) if u)
    pwr = cp_power_dbm0(c)
    pts = "".join(f"\n      #{k} Ucodes: {u}" for k, u in enumerate(c["consts"]) if u and c["is_cp"])
    return (f"{'CP' if c['is_cp'] else 'CPt'}{chr(39) if c['ack'] else ''} drn {c['drn']} = {rate:.0f} bit/s, {shp}, "
            f"intervals {c['cidx']}, {consts}, upstream mask {c['rates']:#06x}, {'A' if c['alaw'] else 'mu'}-law"
            + (f", avg power {pwr:+.2f} dBm0 (V.90 8.5.2)" if pwr is not None else "") + pts)


def log_phase4(sess, last):
    p4 = sess.p4()
    i = p4.info()
    key = (i["state"], i["cpt_ok"], min(i["cp_ok"], 1), i["cpp_at"] > 0, i["e_at"] > 0, i["renegs"])
    if key != last:
        if last is None:
            e = sess.ec()
            log(f"  echo canceller: bulk delay {e['delay'] + 32} samples, trained on {e['trained']} samples of Jd")
        if last is not None and i["renegs"] != last[5]:
            log(f"SoftV90: RATE RENEGOTIATION #{i['renegs']} requested by the Dreamcast (S -> S-bar); "
                f"carrier phase re-acquired {i['rephase_x10'] / 10:+.1f} deg, sending Rd")
        log(f"SoftV90: phase 4 | tx {P4D_STATES[i['state']]}, CPt {'yes' if i['cpt_ok'] else 'no'}, "
            f"CP {i['cp_ok']}, CP' {'yes' if i['cpp_at'] else 'no'}, E {'yes' if i['e_at'] else 'no'}, "
            f"MP sent {i['mp_sent']}, MP' sent {i['mpp_sent']}, rx SNR {p4.rx.info()['snr']:.1f} dB"
            + (f", renegotiations {i['renegs']}" if i["renegs"] else "")
            + (f", error {i['err']} ({ {1: 'bad CPt', 2: 'timeout', 3: 'bad CP', 4: 'cleardown', 5: 'renegotiation timeout'}.get(i['err'], '?') })" if i["err"] else ""))
        if i["cpt_ok"] and (last is None or not last[1]):
            log("  " + fmt_cp(p4.cp(0)))
        if i["state"] == 2 and (last is None or last[0] != 2) and not i["renegs"]:
            e = p4.enc()
            log(f"  phase 4 encoder: K {e['K']}, S {e['S']}, Sr {e['Sr']}, ld {e['ld']}, M {e['M']}")
        if i["cp_ok"] and (last is None or not last[2] or (i["state"] == 6 and last[0] != 6)):
            log("  " + fmt_cp(p4.cp(1)))
    return key


def log(msg):
    print(f"[{time.time() - T0:6.2f}s] {msg}", flush=True)


def ppp_fcs_ok(f):
    v = 0xFFFF
    for c in f:
        v ^= c
        for _ in range(8):
            v = (v >> 1) ^ 0x8408 if v & 1 else v >> 1
    return v == 0xF0B8


PPP_PROTO = {0xC021: "LCP", 0xC023: "PAP", 0xC223: "CHAP", 0x8021: "IPCP", 0x0021: "IP", 0x80FD: "CCP"}
LCP_CODE = {1: "Conf-Req", 2: "Conf-Ack", 3: "Conf-Nak", 4: "Conf-Rej", 5: "Term-Req", 6: "Term-Ack",
            9: "Echo-Req", 10: "Echo-Reply"}


class UpstreamMonitor:
    """Upstream V.34 data from the analogue modem: decoder state, V.42 ODP detection, async PPP frames
    (HDLC-like framing, FCS-16). Saves every decoded character to <out>-upstream.bin."""
    def __init__(self):
        self.chars = bytearray()
        self.frame, self.esc, self.in_frame = bytearray(), False, False
        self.good = self.bad = self.odp = 0
        self.last_key, self.logged_frames, self.starts = None, 0, 0

    def feed(self, sess):
        p4 = sess.p4()
        new = p4.read()
        self.chars += new
        for c in new:
            if c in (0x11, 0x91):
                self.odp += 1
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
                if len(self.frame) > 2000:
                    self.in_frame = False

    def _frame(self, f):
        if not ppp_fcs_ok(f):
            self.bad += 1
            return
        self.good += 1
        if self.logged_frames < 12:
            self.logged_frames += 1
            body = f[2:-2] if f[:2] == b"\xff\x03" else f[:-2]
            proto = int.from_bytes(body[:2], "big") if len(body) >= 2 else 0
            what = PPP_PROTO.get(proto, f"proto 0x{proto:04x}")
            if proto in (0xC021, 0x8021) and len(body) >= 4:
                what += f" {LCP_CODE.get(body[2], body[2])} id {body[3]}"
            log(f"  upstream PPP frame: {what}: {f[:-2].hex(' ')}")

    def report(self, sess):
        u = sess.p4().up_info()
        if not u["on"]:
            return
        if u["starts"] != self.starts:
            self.starts = u["starts"]
            log(f"SoftV90: upstream data receiver started: {u['rate']} bit/s (b {u['b']}, K {u['K']}, "
                f"M {u['M']}, {u['L']} points), 16-state trellis")
        log(f"  upstream: SNR {u['snr']:.1f} dB, {u['bits']} bits, bad frames {u['bad_frames']}, "
            f"{len(self.chars)} chars, V.42 ODP chars {self.odp}, PPP frames ok {self.good} / bad {self.bad}")

    def save(self):
        with open(f"{ARGS.out}-upstream.bin", "wb") as f:
            f.write(bytes(self.chars))
        log(f"wrote {ARGS.out}-upstream.bin ({len(self.chars)} upstream characters)")


def v8dbg(sess):
    out = (C.c_long * 8)(); oct_ = (C.c_uint8 * 16)()
    n = lib.sv_sess_v8dbg(sess.h, out, oct_)
    return dict(state=out[0], status=out[1], frames=out[2], identical=out[3], last_n=out[4],
                sel_pcm=out[5], sel_item=out[6], carrier=out[7], last=bytes(oct_[:n]).hex(" "))


# ----------------------------------------------------------------------------- DTMF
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


def selftest():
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
    def __init__(self, secs):
        cmd = [os.path.join(ROOT, "build", "applemodem"), "--pipe", "-t", str(secs)]
        if ARGS.caller == "dreamcast":
            cmd += ["--lc-poll", "0.2"]
        if ARGS.reg26:
            cmd += ["--reg-write", f"26={ARGS.reg26}"]
        self.p = subprocess.Popen(cmd + ARGS.am_arg, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                  stderr=subprocess.PIPE, bufsize=0)
        os.set_blocking(self.p.stdout.fileno(), True)
        self.lc, self.lc_seq = None, 0                    # latest loop current, poll counter
        self.logf = open(ARGS.out + "-applemodem.log", "w")
        threading.Thread(target=self._stderr, daemon=True).start()
        self.p.stdin.write(bytes(2 * 2 * BLOCK))         # 20 ms playback cushion

    def _stderr(self):
        for raw in self.p.stderr:
            line = raw.decode(errors="replace")
            self.logf.write(line); self.logf.flush()
            m = re.match(r"lc (\d+) fdt (\d)", line)
            if m:
                self.lc, self.lc_seq = int(m.group(1)), self.lc_seq + 1
            elif "loop current" in line or "hook:" in line or "error" in line.lower():
                log("applemodem: " + line.strip())

    def read(self):
        raw = b""
        while len(raw) < 2 * BLOCK:
            chunk = self.p.stdout.read(2 * BLOCK - len(raw))
            if not chunk: return None
            raw += chunk
        return raw

    def write(self, tx):
        self.p.stdin.write(np.clip(np.round(tx), -32767, 32767).astype("<i2").tobytes())

    def close(self):
        self.p.send_signal(signal.SIGINT)                 # goes on-hook and exits
        threading.Thread(target=lambda: self.p.stdout.read(), daemon=True).start()
        try: self.p.stdin.close()
        except BrokenPipeError: pass
        try: self.p.wait(timeout=5)
        except subprocess.TimeoutExpired: self.p.kill(); log("applemodem had to be killed")


# ----------------------------------------------------------------------------- Lenovo (AT modem)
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

    def monitor(self):
        """Log result lines; after CONNECT, keep every byte (the data the Lenovo received) in self.raw."""
        buf = b""
        self.raw, self.connected = bytearray(), False
        while not self.stop:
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


# ----------------------------------------------------------------------------- call
class Caller:
    """Decides when SoftV90 should answer. tx(rx, n) returns the samples to send before answering."""
    def ready(self, n): raise NotImplementedError
    def tx(self, rx, n): return np.zeros(BLOCK)
    def hung_up(self): return False
    def finish(self): pass


def test_line(i):
    return b"%06d THE QUICK BROWN FOX JUMPS OVER THE LAZY DOG 0123456789\r\n" % i


def compare_lines(sent_lines, raw):
    """Match received text against the numbered test lines: (lines ok, lines damaged, lines missing)."""
    got = {}
    for ln in raw.split(b"\n"):
        ln = ln + b"\n"
        if len(ln) >= 7 and ln[:6].isdigit():
            got.setdefault(int(ln[:6]), ln)
    ok = bad = 0
    for i in range(sent_lines):
        if i in got:
            ok += got[i] == test_line(i)
            bad += got[i] != test_line(i)
    return ok, bad, sent_lines - ok - bad


class LenovoCaller(Caller):
    def __init__(self):
        self.p = Port(ARGS.tty)
        self.p.cmd("ATZ"); self.p.cmd("ATE0V1")
        # plain data path: buffered mode without V.42 error correction (\N0; +ES=1 = buffered only,
        # NOT +ES=0, which is V.250 "direct mode" and delivered nothing over USB), no compression,
        # long carrier wait (our start-up takes ~17 s), report the DCE rate on CONNECT
        m = re.search(r"\+GCI:\s*([0-9A-F]{2})", self.p.cmd("AT+GCI?"))
        self.gci0 = m.group(1) if m else None          # restored in finish() if --lenovo-at changes it
        for c in ARGS.lenovo_at:                       # first: AT+GCI=.. resets settings such as ATW2
            self.p.cmd(c)
        for c in ("AT\\N0", "AT%C0", "AT+ES=1,0,1", "AT+DS=0", "ATS7=120", "ATW2", "AT+ES?"):
            self.p.cmd(c)
        self.p.cmd("AT+MS?"); self.p.cmd("AT+GCI?")
        self.sent_lines = 0

    def start(self):
        time.sleep(0.5)
        log("Lenovo dialing (ATX3DT1, blind dial)")
        self.p.write("ATX3DT1\r")
        threading.Thread(target=self.p.monitor, daemon=True).start()

    def ready(self, n): return n >= int((0.5 + ARGS.answer_at) * FS)

    def feed(self, sess):
        """Data mode: keep SoftV90's async queue topped up with numbered test lines."""
        while sess.txq()["queued"] < 1500:
            if sess.write(test_line(self.sent_lines)) == 0:
                break
            self.sent_lines += 1

    def report(self):
        raw = bytes(getattr(self.p, "raw", b""))
        ok, bad, miss = compare_lines(self.sent_lines, raw)
        return f"Lenovo received {len(raw)} bytes; test lines sent {self.sent_lines}: ok {ok}, damaged {bad}, missing {miss}"

    def finish(self):
        if getattr(self.p, "connected", False):
            time.sleep(1.2); self.p.write("+++"); time.sleep(1.5)    # escape to command mode
        else:
            self.p.write("\r"); time.sleep(0.5)           # any character aborts the Lenovo's handshake
        self.p.stop = True; time.sleep(0.2)
        raw = bytes(getattr(self.p, "raw", b""))
        with open(f"{ARGS.out}-lenovo-rx.bin", "wb") as f: f.write(raw)
        with open(f"{ARGS.out}-lenovo-tx.bin", "wb") as f: f.write(b"".join(test_line(i) for i in range(self.sent_lines)))
        log(self.report())
        log(f"wrote {ARGS.out}-lenovo-rx.bin (received) and -lenovo-tx.bin (sent)")
        self.p.cmd("ATH0")
        if self.gci0 and any(c.upper().startswith("AT+GCI=") for c in ARGS.lenovo_at):
            self.p.cmd(f"AT+GCI={self.gci0}")
        # the Lenovo's own view of the call (Conexant; Microsoft Unimodem AT#UD last-call report)
        ud = self.p.cmd("AT#UD", timeout=5.0)
        for line in decode_ud(ud): log("  lenovo diag: " + line)
        for c in ("AT&V1", "AT#UG"): self.p.cmd(c, timeout=5.0)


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


class DreamcastCaller(Caller):
    def __init__(self, am):
        self.am, self.state = am, "wait"
        self.tone = np.zeros(FS) if ARGS.no_dial_tone else dial_tone(ARGS.dt_dbm0)
        self.tpos, self.dtmf, self.digits = 0, Dtmf(), ""
        self.offhook_n = self.last_digit_n = self.end_n = None
        self.seen_seq, self.on_count, self.off_count = 0, 0, 0
        self.pulse_breaks = 0

    def start(self):
        log("Apple modem off-hook. Start a dial-up on the Dreamcast now "
            f"(waiting up to {ARGS.wait:.0f} s for it to pick up)")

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
                + ("sending silence (--no-dial-tone)" if ARGS.no_dial_tone else "playing dial tone"))
        elif self.state in ("dialtone", "digits") and self.off_count == 1:
            self.pulse_breaks += 1                        # short breaks could be pulse dialing

    def hung_up(self):
        return self.state != "wait" and self.off_count >= 5      # ~1 s without loop current

    def ready(self, n):
        return self.state == "answer"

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
            if ARGS.blind_after and n - self.offhook_n > ARGS.blind_after * FS:
                log(f"No digits after {ARGS.blind_after:.0f} s off-hook "
                    f"(pulse dialing? {self.pulse_breaks} loop breaks seen); answering anyway")
                self.state = "answer"
                return np.zeros(BLOCK)
            i = (self.tpos + np.arange(BLOCK)) % FS
            self.tpos = (self.tpos + BLOCK) % FS
            return self.tone[i]
        if self.state == "digits" and n - self.last_digit_n > ARGS.digit_gap * FS:
            if self.digits in ("*70", "*69"):
                log(f"Prefix {self.digits}, still listening"); self.digits = ""
                self.last_digit_n = n
            elif self.end_n is None:
                self.end_n = n
                log(f"Dialed number: {self.digits}")
        if self.end_n is not None and n - self.end_n >= ARGS.answer_delay * FS:
            self.state = "answer"
        return np.zeros(BLOCK)


def main():
    lenovo = LenovoCaller() if ARGS.caller == "lenovo" else None
    am = AppleModem((ARGS.wait if not lenovo else 0) + ARGS.secs + 5)
    caller = lenovo or DreamcastCaller(am)
    caller.start()

    sess, rx_all, tx_all, last, n, answer_n, done_at, dk = None, [], [], None, 0, None, None, None
    p2_logged, p3key, p4key, linger = False, None, None, 3.0
    upmon = UpstreamMonitor()
    limit = (ARGS.wait if not lenovo else 0) + ARGS.secs
    while n < limit * FS:
        raw = am.read()
        if raw is None: log("applemodem stream ended"); break
        rx = np.frombuffer(raw, "<i2").astype(np.float64)
        if sess is None and caller.ready(n):
            log("SoftV90 answering (V.8 server, offering V.90 digital)")
            mp = max(0, min(31, round((-0.5 - ARGS.max_pwr) / 0.5)))
            sess, answer_n = Session(True, V90_SERVER, d0=dict(tx_pwr=3, max_pwr=mp)), n
            log(f"INFO0d: max transmit power {-0.5 - 0.5 * mp:.1f} dBm0 (field {mp})")
            sess.set_up_max(ARGS.up_max)
            sess.set_cidx_rev(ARGS.cidx_rev)
            sess.set_down_max(ARGS.down_max)
            sess.set_rd_ucode(ARGS.rd_ucode)
            if ARGS.rd_ucode: log(f"EXPERIMENT: Rd/Rt sent with Ucode {ARGS.rd_ucode}")
            if ARGS.down_max: log(f"downstream capped at {ARGS.down_max} bit/s (Jd rate mask)")
            if ARGS.cidx_rev: log("EXPERIMENT: CP constellation indices applied in reverse interval order")
        tx = sess.process(rx) * ARGS.gain if sess else caller.tx(rx, n)
        am.write(tx)
        rx_all.append(raw); tx_all.append(tx)
        n += BLOCK
        if not lenovo:
            caller._poll_lc(n)
            if caller.hung_up():
                log("Dreamcast hung up (no loop current)"); break
            if sess is None and caller.state == "wait" and n > ARGS.wait * FS:
                log("Dreamcast never picked up"); break
        if answer_n is not None and n - answer_n > ARGS.secs * FS:
            log(f"{ARGS.secs:.0f} s call limit reached"); break
        if sess:
            i = sess.info()
            p2s = sess.p2_info()["state"] if i["stage"] in (1, 3) else -1
            key = (i["stage"], i["v90"], i["status"], i["role"], p2s)
            if key != last:
                stage = {0: "V.8", 1: "phase 2", 2: "V.8 failed / no common mode", 3: "phase 2 done -> phase 3",
                         4: "phase 3 done -> phase 4"}[i["stage"]]
                extra = ""
                if i["stage"] in (1, 3):
                    extra = (f" | {'V.90 (PCM)' if i['v90'] else 'V.34'} negotiated, role "
                             f"{'call/digital' if i['role'] == 0 else 'answer'}, p2 status "
                             f"{P2_STATUS[i['status']]}, rtd {i['rtd']} samples, "
                             f"state: {P2_STATES[p2s] if 0 <= p2s < len(P2_STATES) else p2s}")
                log(f"SoftV90: {stage}{extra}")
                last = key
            d = v8dbg(sess)
            dkey = (d["state"], d["frames"], d["identical"], d["carrier"])
            if i["stage"] == 0 and dkey != dk:
                dk = dkey
                log(f"  V.8 rx: {V8_STATES.get(d['state'], d['state'])}, V.21 carrier {'ON' if d['carrier'] else 'off'}, "
                    f"sequences {d['frames']}, identical {d['identical']}, last [{d['last']}]")
            if i["stage"] == 3 and not p2_logged:
                log_phase2_result(sess)
                p2_logged = True
            if i["stage"] in (3, 4):
                p3key = log_phase3(sess, p3key)
            if i["stage"] == 4:
                p4key = log_phase4(sess, p4key)
            p3_end = i["stage"] == 3 and sess.p3().info()["state"] == 9      # phase 3 FAILED
            p4i = sess.p4().info() if i["stage"] == 4 else None
            if p4i:
                upmon.feed(sess)
                if (n // BLOCK) % 100 == 0 or sess.p4().up_info()["starts"] != upmon.starts:
                    upmon.report(sess)
            if lenovo and p4i and p4i["state"] == 6:
                lenovo.feed(sess)
                if (n // BLOCK) % 250 == 0:
                    log("  " + lenovo.report())
            if done_at is None and p4i and p4i["state"] == 6:
                done_at, linger = n, ARGS.data_secs
                log(f"SoftV90: DATA MODE reached; staying on line {linger:.0f} s, decoding the upstream")
            if done_at is None and (i["stage"] == 2 or (i["stage"] == 1 and i["status"] in (2, 3)) or p3_end
                                    or (p4i and p4i["state"] == 7)):
                done_at, linger = n, 3.0
                if i["stage"] == 1:
                    log_phase2_result(sess)
            if done_at is not None and n - done_at > linger * FS:
                break

    # save first, so a problem below can't lose the recordings
    for name, data in (("rx", b"".join(rx_all)),
                       ("tx", np.clip(np.round(np.concatenate(tx_all)), -32767, 32767).astype("<i2").tobytes())):
        with wave.open(f"{ARGS.out}-{name}.wav", "wb") as w:
            w.setnchannels(1); w.setsampwidth(2); w.setframerate(FS); w.writeframes(data)
    try:
        from combine import combine   # src/hw/combine.py: stereo, left = line, right = SoftV90
        combine(f"{ARGS.out}-rx.wav", f"{ARGS.out}-tx.wav", f"{ARGS.out}-both.wav")
    except Exception as e:  # never lose the call over the extra file
        log(f"could not write {ARGS.out}-both.wav: {e}")
    if sess:
        log(f"final SoftV90 state: {sess.info()} | V.8: {v8dbg(sess)}")
        if sess.info()["stage"] == 4:
            upmon.report(sess)
        upmon.save()
    caller.finish()
    am.close()
    log(f"wrote {ARGS.out}-rx.wav, {ARGS.out}-tx.wav, {ARGS.out}-both.wav (stereo), {ARGS.out}-applemodem.log")


if __name__ == "__main__":
    if ARGS.selftest:
        sys.exit(0 if selftest() else 1)
    if os.geteuid() != 0: sys.exit("run with sudo (USB" + (" + serial port)" if ARGS.caller == "lenovo" else ")"))
    main()
