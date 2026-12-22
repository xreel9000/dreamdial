#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Si3054 register sweep against the series-inducer oscillation (~1650-1800 Hz).

The Apple modem goes off-hook and waits for the Dreamcast (other inducer port) to pick up. It plays
a dial tone for 3 s, waits until the Dreamcast has finished dialing, then steps through DAA
line-termination settings (registers 26, 16, 30), measuring the oscillation for each. If the
Dreamcast hangs up, dial again: the sweep resumes where it stopped. Original values are restored
at the end. Run:  sudo python3 src/hw/daasweep.py
"""
import argparse, os, re, signal, subprocess, threading, time, wave

import numpy as np

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
ap = argparse.ArgumentParser()
ap.add_argument("--settle", type=float, default=1.0, help="seconds after each write before measuring")
ap.add_argument("--measure", type=float, default=2.0, help="seconds measured per setting")
ap.add_argument("--wait", type=float, default=300.0, help="max seconds overall")
ap.add_argument("--groups", default="26,16,30", help="register groups to sweep, in order")
ap.add_argument("--out", default=None, help="default: a new folder captures/<date>/<time>-daasweep/call")
ARGS = ap.parse_args()
if ARGS.out is None:
    from captures import run_prefix
    ARGS.out = run_prefix("daasweep")

FS, BLOCK, FIFO = 8000, 80, "/tmp/am-ctl"
T0 = time.time()


def log(m): print(f"[{time.time() - T0:6.2f}s] {m}", flush=True)


def dial_tone():
    t = np.arange(FS) / FS
    return 32767 * 0.6134 * 10 ** (-13 / 20) * (np.sin(2 * np.pi * 350 * t) + np.sin(2 * np.pi * 440 * t))


def peak_db(x, lo, hi):
    """Level (dBFS, sine peak) and frequency of the strongest component in [lo, hi] Hz."""
    w = np.hanning(len(x))
    X = np.abs(np.fft.rfft((x - x.mean()) * w)) * 2 / w.sum()
    f = np.fft.rfftfreq(len(x), 1 / FS)
    m = (f >= lo) & (f <= hi)
    i = np.argmax(np.where(m, X, 0))
    return 20 * np.log10(X[i] / 32768 + 1e-9), f[i]


class Modem:
    def __init__(self):
        if os.path.exists(FIFO): os.unlink(FIFO)
        os.mkfifo(FIFO, 0o600)
        cmd = [os.path.join(ROOT, "build", "applemodem"), "--pipe", "-t", str(ARGS.wait + 10),
               "--lc-poll", "0.2", "--ctl-fifo", FIFO,
               "--reg-read", "16", "--reg-read", "26", "--reg-read", "30", "--reg-read", "31"]
        self.p = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE, bufsize=0)
        os.set_blocking(self.p.stdout.fileno(), True)
        self.lc, self.lc_seq, self.init = 0, 0, {}
        self.logf = open(ARGS.out + "-applemodem.log", "w")
        threading.Thread(target=self._stderr, daemon=True).start()
        self.p.stdin.write(bytes(4 * BLOCK))
        self.ctl = None

    def _stderr(self):
        for raw in self.p.stderr:
            line = raw.decode(errors="replace")
            self.logf.write(line); self.logf.flush()
            m = re.match(r"lc (\d+) fdt", line)
            if m: self.lc, self.lc_seq = int(m.group(1)), self.lc_seq + 1; continue
            m = re.match(r"daa: reg (\d+) = 0x([0-9a-f]+)", line)
            if m: self.init[int(m.group(1))] = int(m.group(2), 16)
            if "error" in line.lower() or "hook:" in line: log("applemodem: " + line.strip())

    def write_reg(self, reg, val):
        if self.ctl is None: self.ctl = open(FIFO, "w")
        self.ctl.write(f"w {reg} {val}\n"); self.ctl.flush()

    def read(self):
        raw = b""
        while len(raw) < 2 * BLOCK:
            c = self.p.stdout.read(2 * BLOCK - len(raw))
            if not c: return None
            raw += c
        return raw

    def send(self, tx):
        self.p.stdin.write(np.clip(np.round(tx), -32767, 32767).astype("<i2").tobytes())

    def close(self):
        self.p.send_signal(signal.SIGINT)
        threading.Thread(target=lambda: self.p.stdout.read(), daemon=True).start()
        try: self.p.stdin.close()
        except BrokenPipeError: pass
        try: self.p.wait(timeout=5)
        except subprocess.TimeoutExpired: self.p.kill()
        os.unlink(FIFO)


def build_settings(init):
    """List of (label, [(reg, val), ...]); each group ends by restoring its register."""
    s = [("baseline (as found)", [])]
    for g in ARGS.groups.split(","):
        g = int(g)
        if g == 26:
            for v in (0x00, 0x01, 0x02, 0x03, 0x10, 0x20, 0x30, 0x40, 0x80, 0xc0):
                s.append((f"26=0x{v:02x} (DCV {v >> 6}, MINI {(v >> 4) & 3}, ILIM {(v >> 1) & 1}, DCR {v & 1})", [(26, v)]))
            s.append((f"26 restored 0x{init[26]:02x}", [(26, init[26])]))
        elif g == 16:
            for bit, name in ((0x20, "ACT"), (0x10, "IIRE"), (0x40, "OHS")):
                v = init[16] ^ bit
                s.append((f"16=0x{v:02x} ({name} flipped)", [(16, v)]))
            s.append((f"16 restored 0x{init[16]:02x}", [(16, init[16])]))
        elif g == 30:
            for v in range(16):
                s.append((f"30=0x{v:02x} (ACIM {v})", [(30, v)]))
            s.append((f"30 restored 0x{init[30]:02x}", [(30, init[30])]))
    return s


def main():
    m = Modem()
    t_end = time.time() + 3
    while time.time() < t_end and not all(r in m.init for r in (16, 26, 30)):
        m.read(); m.send(np.zeros(BLOCK))
    if not all(r in m.init for r in (16, 26, 30)):
        log(f"could not read initial registers ({m.init}); see {ARGS.out}-applemodem.log"); m.close(); return
    log("initial: " + ", ".join(f"reg {r} = 0x{v:02x}" for r, v in sorted(m.init.items())))
    settings = build_settings(m.init)
    log(f"{len(settings)} settings, ~{len(settings) * (ARGS.settle + ARGS.measure):.0f} s of line time. "
        "Start a dial-up on the Dreamcast now (redial whenever it hangs up).")

    tone = dial_tone()
    state, idx, seen, on, off = "wait", 0, 0, 0, 0
    t_state, last_dtmf, tpos, n = 0, 0, 0, 0
    win, results, rec = [], [], []
    applied = False
    while time.time() - T0 < ARGS.wait and idx < len(settings):
        raw = m.read()
        if raw is None: log("applemodem ended"); break
        rx = np.frombuffer(raw, "<i2").astype(np.float64)
        rec.append(raw); n += BLOCK
        if m.lc_seq != seen:
            seen = m.lc_seq
            on, off = (on + 1, 0) if m.lc > 0 else (0, off + 1)
        tx = np.zeros(BLOCK)
        if state == "wait":
            if on >= 2:
                log(f"Dreamcast off-hook (loop current {m.lc}), dial tone for 3 s")
                state, t_state, last_dtmf = "tone", n, n
        elif off >= 5:
            log(f"Dreamcast hung up; redial to continue (next: {settings[idx][0]})")
            state, applied, win = "wait", False, []
        elif state == "tone":
            i = (tpos + np.arange(BLOCK)) % FS; tpos = (tpos + BLOCK) % FS; tx = tone[i]
            if n - t_state > 3 * FS: state, t_state = "dialing", n
        elif state == "dialing":
            win.append(rx)
            if len(win) >= 4:                               # 40 ms: any strong DTMF row tone?
                lvl, _ = peak_db(np.concatenate(win), 680, 960); win = []
                if lvl > -35: last_dtmf = n
            if n - last_dtmf > 3 * FS or n - t_state > 10 * FS:
                log("dialing over, sweeping"); state, applied, win = "sweep", False, []
        elif state == "sweep":
            label, writes = settings[idx]
            if not applied:
                for reg, val in writes: m.write_reg(reg, val)
                applied, t_state, win = True, n, []
            elif n - t_state > ARGS.settle * FS:
                win.append(rx)
                if len(win) * BLOCK >= ARGS.measure * FS:
                    x = np.concatenate(win)
                    segs = [peak_db(x[k:k + 2000], 1500, 2000) for k in range(0, len(x) - 1999, 2000)]
                    lvl = float(np.median([s[0] for s in segs])); f = float(np.median([s[1] for s in segs]))
                    rms = 20 * np.log10(np.sqrt(np.mean((x - x.mean()) ** 2)) / 32768 + 1e-9)
                    verdict = "CLEAN" if lvl < -40 else "weak" if lvl < -25 else "OSCILLATING"
                    log(f"{idx + 1:2d}/{len(settings)} {label:42s} osc {lvl:6.1f} dBFS @ {f:6.1f} Hz, "
                        f"rms {rms:6.1f}, DC {x.mean():7.0f}, lc {m.lc}  {verdict}")
                    results.append((label, lvl, f, m.lc))
                    idx, applied, win = idx + 1, False, []
        m.send(tx)

    for r, v in sorted(m.init.items()):                     # always put things back
        if r in (16, 26, 30): m.write_reg(r, v)
    time.sleep(0.3)
    with wave.open(ARGS.out + "-rx.wav", "wb") as w:
        w.setnchannels(1); w.setsampwidth(2); w.setframerate(FS); w.writeframes(b"".join(rec))
    m.close()
    clean = [r for r in results if r[1] < -40]
    log("summary: " + (", ".join(r[0] for r in clean) if clean else "no clean setting found")
        + f" | wrote {ARGS.out}-rx.wav, {ARGS.out}-applemodem.log")


if __name__ == "__main__":
    import hwaccess; hwaccess.require(getattr(ARGS, "tty", None))
    main()
