#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Where does the line noise come from?  Both modems listen at the same time.

The Lenovo (Conexant, voice mode AT+FCLASS=8 / AT+VSM=133 / AT+VRX) records what it hears, which is
the 56k downstream ear.  The Apple modem records its own side and, after a quiet stretch, plays test
tones (1004 Hz, then 2800 Hz at rising levels, to find where its transmit path starts to clip).

Run it once per physical setup, with a label, e.g.
    sudo python3 src/hw/noisefloor.py normal          # inducer powered as usual
    sudo python3 src/hw/noisefloor.py nopower         # booster unplugged (no loop voltage at all)
and compare the printed noise numbers.  Recordings: /tmp/noisefloor/<label>-{lenovo,apple}.wav
    python3 src/hw/noisefloor.py --analyse normal nopower      # re-print from saved recordings
"""
import argparse, os, select, subprocess, sys, termios, time, tty, wave
import numpy as np

ap = argparse.ArgumentParser()
ap.add_argument("labels", nargs="+", help="name for this measurement (or several with --analyse)")
ap.add_argument("--tty", default="/dev/ttyACM0")
ap.add_argument("--reg26", default="0xC2", help="Apple DAA reg 26 (same default as v90call)")
ap.add_argument("--analyse", action="store_true", help="only analyse saved recordings")
ARGS = ap.parse_args()

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
TOOL = os.path.join(ROOT, "build", "applemodem")
from captures import tool_dir  # noqa: E402
OUT = tool_dir("noisefloor")
FS, DLE = 8000, 0x10
QUIET = 4.0
TONES = [(1004, 0.3), (2800, 0.3), (2800, 0.5), (2800, 0.7), (2800, 0.9), (400, 0.5)]
TONE_SECS, GAP = 1.5, 0.5


def make_signal(path):
    s = [np.zeros(int(QUIET * FS))]
    for f, a in TONES:
        n = np.arange(int(TONE_SECS * FS))
        ramp = np.minimum(1, np.minimum(n, n[::-1]) / 80)
        s += [a * ramp * np.sin(2 * np.pi * f * n / FS), np.zeros(int(GAP * FS))]
    s.append(np.zeros(int(1.0 * FS)))
    x = np.concatenate(s)
    with wave.open(path, "wb") as w:
        w.setnchannels(1); w.setsampwidth(2); w.setframerate(FS)
        w.writeframes((x * 32767).astype("<i2").tobytes())
    return len(x) / FS


class Port:
    def __init__(self, path):
        self.fd = os.open(path, os.O_RDWR | os.O_NOCTTY)
        tty.setraw(self.fd)
        a = termios.tcgetattr(self.fd); a[4] = a[5] = termios.B115200
        termios.tcsetattr(self.fd, termios.TCSANOW, a)
    def read(self, t):
        r, _, _ = select.select([self.fd], [], [], t)
        return os.read(self.fd, 4096) if r else b""
    def cmd(self, c, wait=b"OK", timeout=3.0):
        os.write(self.fd, c.encode() + b"\r")
        buf, end = b"", time.time() + timeout
        while time.time() < end:
            buf += self.read(0.1)
            if wait in buf or b"ERROR" in buf: break
        print(f"  lenovo {c:14s} -> {' '.join(buf.decode(errors='replace').split())}")
        return buf


def record(label):
    os.makedirs(OUT, exist_ok=True)
    sig = f"{OUT}/{label}-signal.wav"
    dur = make_signal(sig)
    p = Port(ARGS.tty)
    p.cmd("ATZ"); p.cmd("ATE0"); p.cmd("AT+FCLASS=8")
    if b"OK" not in p.cmd("AT+VSM=133,8000"): sys.exit("Lenovo refused AT+VSM=133,8000")
    p.cmd("AT+VLS=1")
    time.sleep(0.5)
    if b"CONNECT" not in p.cmd("AT+VRX", wait=b"CONNECT"):
        p.cmd("ATH0"); sys.exit("no CONNECT after AT+VRX")
    am = subprocess.Popen([TOOL, "-t", f"{dur + 0.5:.1f}", "-p", sig, "-o", f"{OUT}/{label}-apple.wav",
                           "--reg-write", f"26={ARGS.reg26}", "--reg-write", "16=0x00", "--lc-poll", "1"],
                          stderr=subprocess.PIPE, text=True)
    raw, esc = bytearray(), False
    end = time.time() + dur + 2.0
    while time.time() < end:
        for b in p.read(0.05):
            if esc:
                esc = False
                if b == DLE: raw.append(DLE)
            elif b == DLE: esc = True
            else: raw.append(b)
    os.write(p.fd, bytes([DLE, ord("!")]))
    time.sleep(0.3); p.read(0.3)
    p.cmd("ATH0"); p.cmd("ATZ")
    err = am.communicate()[1]
    lcs = [l.split()[1] for l in err.splitlines() if l.startswith("lc ")]
    print(f"  apple loop current readings: {' '.join(lcs) or '-'}")
    # AT+VSM=133 words carry a flag bit in each byte (low byte bit 0 = 1, high byte bit 0 = 0); the first
    # byte after CONNECT is sometimes eaten, so pick the byte alignment where the flags line up.
    def flags_ok(o):
        w = np.frombuffer(bytes(raw[o:o + 2 * ((len(raw) - o) // 2)]), "<u2")
        return np.mean((w & 1) == 1) + np.mean(((w >> 8) & 1) == 0)
    best = max((0, 1), key=flags_ok)
    data = bytes(raw[best:best + 2 * ((len(raw) - best) // 2)])
    with wave.open(f"{OUT}/{label}-lenovo.wav", "wb") as w:
        w.setnchannels(1); w.setsampwidth(2); w.setframerate(FS); w.writeframes(data)
    open(f"{OUT}/{label}-lc.txt", "w").write(" ".join(lcs))


def vsm133(w):
    """Conexant AT+VSM=133 word -> signed 14-bit sample: 7 data bits per byte above a flag bit."""
    w = w.astype(np.int64)
    v = ((w >> 9) << 7) | ((w & 0xFF) >> 1)
    return np.where(v >= 8192, v - 16384, v)


def load(path):
    w = wave.open(path)
    r = np.frombuffer(w.readframes(w.getnframes()), "<u2")
    if "-lenovo" in path and np.mean((r & 1) == 1) > 0.99:       # raw VSM 133 words: decode, 14-bit full scale
        return vsm133(r).astype(float) / 8192
    return r.view("<i2").astype(float) / 32768


def db(v): return 10 * np.log10(v + 1e-20)


def bands(x):
    """power (dBFS) of: everything 250-3400 Hz, the same without 60 Hz harmonics, and 60 Hz hum."""
    x = x - x.mean()
    n = len(x); win = np.hanning(n)
    S = np.abs(np.fft.rfft(x * win)) ** 2 / np.sum(win ** 2) / n * 2
    f = np.fft.rfftfreq(n, 1 / FS)
    hum = np.zeros_like(f, bool)
    for h in range(1, 60): hum |= np.abs(f - 60 * h) < 3
    band = (f > 250) & (f < 3400)
    return db(S[band].sum()), db(S[band & ~hum].sum() * band.sum() / max(1, (band & ~hum).sum())), \
        db(S[np.abs(f - 60) < 3].sum()), db(S[band & hum].sum())


def tone_fit(x, f0):
    """best sinusoid near f0; returns tone power, residual 250-3400 Hz power, H2, H3 (dB re tone), freq."""
    n = np.arange(len(x)); best = None
    for f in np.linspace(f0 - 2, f0 + 2, 81):
        c, s = np.cos(2 * np.pi * f * n / FS), np.sin(2 * np.pi * f * n / FS)
        A = np.column_stack([c, s, np.ones_like(c)])
        h, *_ = np.linalg.lstsq(A, x, rcond=None)
        r = x - A @ h
        if best is None or np.dot(r, r) < best[0]: best = (np.dot(r, r), f, h, r)
    _, f, h, r = best
    pt = (h[0] ** 2 + h[1] ** 2) / 2
    R = np.fft.rfft(r * np.hanning(len(r))); fr = np.fft.rfftfreq(len(r), 1 / FS)
    P = np.abs(R) ** 2
    def at(fc):
        fc = abs(((fc + FS / 2) % FS) - FS / 2)
        return P[np.abs(fr - fc) < 15].sum()
    band = (fr > 250) & (fr < 3400) & (np.abs(fr - f) > 15)
    for k in (2, 3): band &= np.abs(fr - abs(((k * f + FS / 2) % FS) - FS / 2)) > 15
    hum = np.zeros_like(fr, bool)
    for hh in range(1, 60): hum |= np.abs(fr - 60 * hh) < 3
    tot = P.sum()
    noise = np.var(r) * P[band & ~hum].sum() / tot * (band.sum() / max(1, (band & ~hum).sum()))
    return pt, noise, db(np.var(r) * at(2 * f) / tot / pt), db(np.var(r) * at(3 * f) / tot / pt), f


def find_start(x):
    """index where the first test tone starts (sharp level rise after the quiet stretch)."""
    X = np.fft.rfft(x); f = np.fft.rfftfreq(len(x), 1 / FS); X[(f < 250) | (f > 3400)] = 0
    x = np.fft.irfft(X, len(x))                     # hum would swamp the level detector
    blk = 80
    e = np.array([np.var(x[i:i + blk]) for i in range(0, len(x) - blk, blk)])
    a = int(1.5 * FS / blk)                        # skip the off-hook click at the very start
    q = np.median(e[a: int(3.5 * FS / blk)])
    idx = a + np.argmax(e[a:] > max(q * 100, 1e-9))
    return idx * blk


def analyse(label):
    lc = open(f"{OUT}/{label}-lc.txt").read() if os.path.exists(f"{OUT}/{label}-lc.txt") else "-"
    print(f"\n=== {label}   (Apple loop current readings: {lc})")
    print(f"{'ear':>7s} {'idle 250-3400':>14s} {'idle w/o hum':>13s} {'60 Hz':>7s} {'hum harm in band':>17s}   (dBFS of each modem's own scale; Lenovo = 14-bit voice samples)")
    rec = {}
    for ear in ("lenovo", "apple"):
        path = f"{OUT}/{label}-{ear}.wav"
        if not os.path.exists(path): continue
        x = load(path); rec[ear] = x
        st = find_start(x)
        q = x[max(0, st - int(3.0 * FS)): max(0, st - int(0.3 * FS))]
        if len(q) < FS: q = x[int(0.5 * FS): int(2.5 * FS)]
        a, b, c, d = bands(q)
        print(f"{ear:>7s} {a:14.1f} {b:13.1f} {c:7.1f} {d:17.1f}")
        rec[ear + "_start"] = st; rec[ear + "_idle"] = b
    for ear in ("lenovo", "apple"):
        if ear not in rec: continue
        x, st = rec[ear], rec[ear + "_start"]
        print(f"  {ear} hears the Apple's tones:   tone dBFS   SNR(w/o hum)  idle-SNR    H2      H3")
        t = st
        for f, a in TONES:
            seg = x[t + int(0.2 * FS): t + int((TONE_SECS - 0.2) * FS)]
            t += int((TONE_SECS + GAP) * FS)
            if len(seg) < FS // 2: break
            pt, noise, h2, h3, fe = tone_fit(seg, f)
            print(f"    {f:5d} Hz amp {a:.1f}          {db(pt):7.1f}   {db(pt) - db(noise):9.1f}   {db(pt) - rec[ear + '_idle']:9.1f}   {h2:6.1f}  {h3:6.1f}")
    print("  SNR = tone vs noise while the tone plays (hum removed); idle-SNR = tone vs the quiet line.\n"
          "  If SNR << idle-SNR, the noise appears only when the Apple transmits (its own path / clock).")


def main():
    if ARGS.analyse:
        for l in ARGS.labels: analyse(l)
        return
    import hwaccess; hwaccess.require(ARGS.tty)
    for l in ARGS.labels:
        record(l); analyse(l)


if __name__ == "__main__":
    main()
