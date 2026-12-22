#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Transmit-path test: the Apple USB Modem plays a test signal into the line,
a voice-capable AT modem (e.g. the Lenovo/Conexant on /dev/ttyACM0) records it.

Run as root (serial port + libusb):  sudo python3 src/hw/txtest.py
Writes /tmp/am-tx-signal.wav (what was played) and /tmp/lenovo-rx.wav (what
the AT modem heard). Uses V.253 voice mode: AT+FCLASS=8, AT+VSM, AT+VLS=1, AT+VRX.
"""
import math, os, select, subprocess, sys, termios, time, tty, wave

import argparse
ap = argparse.ArgumentParser()
ap.add_argument("--tty", default="/dev/ttyACM0")
ap.add_argument("--vsm", type=int, default=1, help="AT+VSM format: 1 = 8-bit unsigned, 133 = 14-bit PCM")
ap.add_argument("--amp", type=float, default=0.3, help="test tone amplitude 0..1")
ARGS = ap.parse_args()
TTY = ARGS.tty
ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
TOOL = os.path.join(ROOT, "build", "applemodem")
from captures import tool_dir  # noqa: E402
_D = tool_dir("txtest")
SIG, OUT = f"{_D}/am-tx-signal.wav", f"{_D}/lenovo-rx.wav"
FS, DLE, ETX = 8000, 0x10, 0x03

def make_signal():
    """2 s silence, 1004 Hz 2 s, 400 Hz 1 s, 2800 Hz 1 s, 1 s silence (amp --amp)."""
    parts = [(0, 2.0), (1004, 2.0), (400, 1.0), (2800, 1.0), (0, 1.0)]
    s = []
    for f, d in parts:
        n = int(d * FS)
        s += [int(ARGS.amp * 32767 * math.sin(2 * math.pi * f * i / FS)) if f else 0 for i in range(n)]
    with wave.open(SIG, "wb") as w:
        w.setnchannels(1); w.setsampwidth(2); w.setframerate(FS)
        w.writeframes(b"".join(v.to_bytes(2, "little", signed=True) for v in s))
    return len(s) / FS

class Port:
    def __init__(self, path):
        self.fd = os.open(path, os.O_RDWR | os.O_NOCTTY)
        tty.setraw(self.fd)
        a = termios.tcgetattr(self.fd); a[4] = a[5] = termios.B115200
        termios.tcsetattr(self.fd, termios.TCSANOW, a)
    def write(self, b): os.write(self.fd, b)
    def read(self, t):
        r, _, _ = select.select([self.fd], [], [], t)
        return os.read(self.fd, 4096) if r else b""
    def cmd(self, c, wait=b"OK", timeout=3.0):
        self.write(c.encode() + b"\r")
        buf, end = b"", time.time() + timeout
        while time.time() < end:
            buf += self.read(0.1)
            if wait in buf or b"ERROR" in buf: break
        txt = buf.decode(errors="replace").replace("\r", " ").replace("\n", " ").strip()
        print(f"  {c:16s} -> {txt}")
        return buf

def main():
    dur = make_signal()
    p = Port(TTY)
    p.cmd("ATZ"); p.cmd("ATE0")
    p.cmd("AT+FCLASS=8")
    p.cmd("AT+VSM=?")
    if b"OK" not in p.cmd(f"AT+VSM={ARGS.vsm},8000"):
        sys.exit(f"modem refused AT+VSM={ARGS.vsm},8000")
    p.cmd("AT+VLS=1")                       # off-hook on the line (closes the series loop)
    time.sleep(0.5)
    if b"CONNECT" not in p.cmd("AT+VRX", wait=b"CONNECT"):
        p.cmd("ATH0"); sys.exit("no CONNECT after AT+VRX")

    am = subprocess.Popen([TOOL, "-t", str(dur + 1), "-p", SIG, "-o", f"{_D}/am-tx-echo.wav"],
                          stderr=subprocess.PIPE, text=True)
    raw, esc, events = bytearray(), False, []
    end = time.time() + dur + 2.5
    while time.time() < end:
        for b in p.read(0.05):
            if esc:
                esc = False
                if b == DLE: raw.append(DLE)
                else: events.append(chr(b) if 32 <= b < 127 else hex(b))
            elif b == DLE: esc = True
            else: raw.append(b)
    p.write(bytes([DLE, ord("!")]))         # stop voice receive
    time.sleep(0.3); p.read(0.3)
    p.cmd("ATH0"); p.cmd("ATZ")
    err = am.communicate()[1]
    print("applemodem:", " | ".join(l for l in err.splitlines() if "notify" not in l and "rate feedback" not in l)[-600:])
    if events: print("modem events:", " ".join(events[:40]))
    with wave.open(OUT, "wb") as w:
        width = 2 if ARGS.vsm == 133 else 1      # 14-bit PCM arrives as 16-bit LE words
        if width == 2 and len(raw) % 2: raw = raw[:-1]
        w.setnchannels(1); w.setsampwidth(width); w.setframerate(FS); w.writeframes(bytes(raw))
    print(f"wrote {OUT}: {len(raw)//width} samples ({len(raw)/width/FS:.2f} s), format {ARGS.vsm}")
    if width == 2:
        import array; a = array.array("h", bytes(raw)); print("first words:", list(a[200:210]))

if __name__ == "__main__":
    import hwaccess; hwaccess.require(ARGS.tty)
    main()
