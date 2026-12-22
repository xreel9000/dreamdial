#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Ucode staircase: how much noise does the 56k client hear at each signal level, and where does it come from?

The Apple modem plays V.90-style PCM (Table 1 values x 0.498 x gain, exactly what SoftV90 sends) in steps:
silence, the 52k constellation, each single Ucode 16..118 with random signs, the 52k set at other gains, the
coarse 49k set, silence.  Each step repeats one 125 ms random period 24 times.  The Lenovo records in voice
mode (AT+VSM=133) and the Apple records its own line at the same time.

Analysis per step, per ear (after correcting the clock drift between the two modems):
  noise      = what changes from one period to the next (random: line hiss, ADC noise, clock jitter)
  distortion = what repeats but is not a linear filter of what we sent (DAC / DAA / codec nonlinearity)
  sig_in/n_in = noise referred back to the sender, in mulaw_table1 units (same units as the Ucode spacing:
               d = 256 is the Lenovo's 52k spacing at quiet levels; 53333 needs d ~ 160-192)
If the noise is the same in silence and at quiet levels, it is additive (line or Lenovo ADC) and our DAC is
not the problem; if it grows with level, it comes with our signal (DAC, clock, distortion).

    sudo python3 src/hw/staircase.py run1                  # record + analyse (/tmp/staircase/run1-*)
    python3 src/hw/staircase.py --analyse run1             # re-analyse saved recordings

ATA mode (Cisco SPA112 etc.): the Lenovo, on the ATA's phone port, goes off-hook in voice mode and dials
--dial; our SIP server answers and sends the steps as EXACT mu-law codes over RTP (no DAC of ours, no Apple
modem, no inducer). Same Lenovo ear, so the result compares 1:1 with the Apple-path runs (2026-11-28 run3/run4):
    python3 src/hw/staircase.py --ata ata1                 # no root needed (SIP port 5060, tty in plugdev)
"""
import argparse, json, os, select, subprocess, sys, termios, time, tty, wave
import numpy as np

ap = argparse.ArgumentParser()
ap.add_argument("labels", nargs="+")
ap.add_argument("--tty", default="/dev/ttyACM0")
ap.add_argument("--reg26", default="0xC2", help="Apple DAA reg 26 (same default as v90call)")
ap.add_argument("--gain", type=float, default=2.5, help="main gain (v90call default 2.5)")
ap.add_argument("--vgr", default=None, help="Lenovo AT+VGR receive gain (default: leave alone)")
ap.add_argument("--analyse", action="store_true", help="only analyse saved recordings")
ap.add_argument("--profile", choices=("full", "top", "ata"), default="full",
                help="full = staircase; top = coarse set (top Ucode 118) x3 sequences at gains 2.25/2.5/2.75 vs 52k set")
ap.add_argument("--ata", action="store_true", help="send through a SIP ATA (exact mu-law codes) instead of the Apple modem")
ap.add_argument("--dial", default="1234", help="--ata: digits dialed into the ATA")
ap.add_argument("--am-reg", action="append", default=[], metavar="REG=VAL",
                help="--ata --ear apple: extra Apple DAA register write (repeatable), e.g. 31=0xA0")
ap.add_argument("--ear", choices=("apple", "lenovo"), default="apple",
                help="--ata: which modem sits on the ATA phone port and records (Lenovo voice mode is a poor ear)")
ARGS = ap.parse_args()
if ARGS.ata:
    ARGS.profile = "ata"
    ARGS.gain = 1 / 0.498               # x = Table-1 values exactly (one Table-1 unit = 1 int16 unit)
    if ARGS.vgr is None: ARGS.vgr = "16"   # run4: no recorder clipping at the Lenovo's ~-7 dBm level

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
TOOL = os.path.join(ROOT, "build", "applemodem")
from captures import tool_dir  # noqa: E402
OUT = tool_dir("staircase")
FS, DLE = 8000, 0x10
P, R, SKIP = 1000, 24, 2            # period (samples, 8 Hz bins), periods per step, periods skipped per step
NP = R - SKIP - 1                   # periods analysed (the last one is dropped too: next step leaks into it)
LEAD, TAIL = 4.0, 1.5
PCM_SCALE = 0.498                   # SoftV90 PCM out = Table 1 x 0.498 x gain
D52 = 256                           # quiet-level spacing of the Lenovo's 52000 set
SET52 = [16, 32, 40, 48, 52, 56, 60, 64] + list(range(66, 80, 2)) + list(range(80, 116))
SET49 = [19, 37, 48, 54, 60, 65, 68, 71, 74, 77, 80] + list(range(82, 96, 2)) + list(range(96, 119))
SINGLE = (16, 24, 32, 48, 64, 80, 96, 104, 110, 115, 118)
BAND = (300, 3400)
SUBBANDS = ((300, 1000), (1000, 2000), (2000, 3000), (3000, 3400))
LENOVO_RAIL = 2048 / 8192          # the Lenovo's voice samples saturate at +-2048 (of 14-bit 8192)
ANCHOR = 1                          # step used for alignment and as the reference channel


def table1(u):
    u = np.asarray(u)
    s, q = u >> 4, u & 15
    return 4 * (((2 * q + 33) << s) - 33)


SET56 = list(range(16, 128, 2)) + [127]          # wide set up to full scale: how far up does the path stay clean?
SINGLE_ATA = SINGLE + (122, 127)


def step_list(g, profile="full"):
    if profile == "ata":                # one gain only: every sample must stay an exact mu-law level
        st = [("silence", [], g), ("52k set", SET52, g)]
        st += [(f"Ucode {u}", [u], g) for u in SINGLE_ATA]
        return st + [("49k coarse set", SET49, g), ("wide set ..127", SET56, g), ("52k set (repeat)", SET52, g),
                     ("silence", [], g)]
    if profile == "top":
        st = [("silence", [], g), ("52k set", SET52, g)]
        for gg in (2.25, 2.5, 2.75):
            st += [("49k coarse set", SET49, gg)] * 3
        return st + [("52k set (repeat)", SET52, g), ("52k set (repeat)", SET52, 2.75), ("silence", [], g)]
    st = [("silence", [], g), ("52k set", SET52, g)]
    st += [(f"Ucode {u}", [u], g) for u in SINGLE]
    st += [("52k set", SET52, 2.0), ("52k set", SET52, 2.75), ("49k coarse set", SET49, g),
           ("49k coarse set", SET49, 2.75), ("52k set (repeat)", SET52, g), ("silence", [], g)]
    return st


def make_signal(path, g, profile="full"):
    """returns the int16-domain float signal and the step table"""
    parts, steps, pos = [np.zeros(int(LEAD * FS))], [], int(LEAD * FS)
    for i, (name, codes, gg) in enumerate(step_list(g, profile)):
        rng = np.random.default_rng(1000 + i)
        if codes:
            sign, code = rng.choice([-1, 1], P), rng.choice(codes, P)
            per = sign * table1(code) * PCM_SCALE * gg
        else:
            per = np.zeros(P)
        parts.append(np.tile(per, R))
        steps.append(dict(name=name, gain=gg, start=pos, silent=not codes,
                          code=(sign * code).tolist() if len(codes) > 1 else None))
        pos += R * P
    parts.append(np.zeros(int(TAIL * FS)))
    x = np.concatenate(parts)
    assert np.max(np.abs(x)) < 32767, "staircase clips"
    with wave.open(path, "wb") as w:
        w.setnchannels(1); w.setsampwidth(2); w.setframerate(FS)
        w.writeframes(np.round(x).astype("<i2").tobytes())
    return x, steps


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
        print(f"  lenovo {c:16s} -> {' '.join(buf.decode(errors='replace').split())}")
        return buf


def record(label):
    os.makedirs(OUT, exist_ok=True)
    sig = f"{OUT}/{label}-signal.wav"
    x, steps = make_signal(sig, ARGS.gain, ARGS.profile)
    json.dump(dict(steps=steps, gain=ARGS.gain, reg26=ARGS.reg26, vgr=ARGS.vgr, profile=ARGS.profile), open(f"{OUT}/{label}-meta.json", "w"))
    dur = len(x) / FS
    print(f"  {len(steps)} steps, {dur:.0f} s")
    p = Port(ARGS.tty)
    p.cmd("ATZ"); p.cmd("ATE0"); p.cmd("AT+FCLASS=8")
    if b"OK" not in p.cmd("AT+VSM=133,8000"): sys.exit("Lenovo refused AT+VSM=133,8000")
    p.cmd("AT+VGR=?"); p.cmd("AT+VGR?")
    if ARGS.vgr is not None: p.cmd(f"AT+VGR={ARGS.vgr}"); p.cmd("AT+VGR?")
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
    def flags_ok(o):      # VSM 133: low byte bit 0 = 1, high byte bit 0 = 0; first byte is sometimes eaten
        w = np.frombuffer(bytes(raw[o:o + 2 * ((len(raw) - o) // 2)]), "<u2")
        return np.mean((w & 1) == 1) + np.mean(((w >> 8) & 1) == 0)
    best = max((0, 1), key=flags_ok)
    data = bytes(raw[best:best + 2 * ((len(raw) - best) // 2)])
    with wave.open(f"{OUT}/{label}-lenovo.wav", "wb") as w:
        w.setnchannels(1); w.setsampwidth(2); w.setframerate(FS); w.writeframes(data)
    open(f"{OUT}/{label}-lc.txt", "w").write(" ".join(lcs))


def record_ata(label):
    """Lenovo dials into the ATA in voice mode and records; we answer over SIP and play exact mu-law codes"""
    import threading
    sys.path.insert(0, os.path.join(ROOT, "src"))
    from sim import mulaw
    from sipline import SipServer
    os.makedirs(OUT, exist_ok=True)
    sig = f"{OUT}/{label}-signal.wav"
    x, steps = make_signal(sig, ARGS.gain, ARGS.profile)
    xi = np.round(x)
    codes = mulaw.encode(xi)
    assert np.array_equal(mulaw.decode(codes), xi), "ATA staircase is not exact mu-law"
    json.dump(dict(steps=steps, gain=ARGS.gain, reg26=None, vgr=ARGS.vgr, profile=ARGS.profile, path="ata"),
              open(f"{OUT}/{label}-meta.json", "w"))
    dur = len(x) / FS
    print(f"  {len(steps)} steps, {dur:.0f} s, through the ATA")
    got, box = threading.Event(), {}
    server = SipServer(on_call=lambda number, call: (box.update(call=call), got.set()))
    p = Port(ARGS.tty)
    try:
        p.cmd("ATZ"); p.cmd("ATE0"); p.cmd("AT+FCLASS=8")
        if b"OK" not in p.cmd("AT+VSM=133,8000"): sys.exit("Lenovo refused AT+VSM=133,8000")
        if ARGS.vgr is not None: p.cmd(f"AT+VGR={ARGS.vgr}"); p.cmd("AT+VGR?")
        # off-hook, then one AT+VTS per digit (a comma list got no reply; ATDT..; dials but AT+VRX then
        # gives ERROR, 2026-12-05)
        p.cmd("AT+VLS=1"); p.cmd("AT+VTD=12")              # 120 ms tones
        time.sleep(1.5)                                   # ATA dial tone
        for d in ARGS.dial:
            if b"OK" not in p.cmd(f"AT+VTS={d}", timeout=3.0): sys.exit(f"Lenovo refused AT+VTS={d}")
            time.sleep(0.1)
        if not got.wait(20):
            sys.exit("no INVITE from the ATA in 20 s (Lenovo DTMF stuck? replug it)")
        rtp = box["call"]["rtp"]
        for pre in ((), ("AT+VLS=1",), ("AT+VSM=133,8000", "AT+VLS=1")):
            for c in pre: p.cmd(c)
            if b"CONNECT" in p.cmd("AT+VRX", wait=b"CONNECT"): break
        else:
            sys.exit("no CONNECT after AT+VRX")
        raw, esc, rx, pos = bytearray(), False, [], 0
        rtp.flush()
        while pos < len(codes) + int(1.0 * FS):           # paced by the ATA's own clock (one block in, one out)
            b = rtp.read_ulaw(80, timeout=2.0)
            if b is None: print("  RTP stopped (call ended?)"); break
            rx.append(b)
            blk = codes[pos:pos + 80]
            if len(blk) < 80: blk = np.concatenate([blk, np.full(80 - len(blk), 0xFF, np.uint8)])
            rtp.write_ulaw(blk.tobytes()); pos += 80
            for c in p.read(0):
                if esc:
                    esc = False
                    if c == DLE: raw.append(DLE)
                elif c == DLE: esc = True
                else: raw.append(c)
        end = time.time() + 1.0
        while time.time() < end:
            for c in p.read(0.05):
                if esc:
                    esc = False
                    if c == DLE: raw.append(DLE)
                elif c == DLE: esc = True
                else: raw.append(c)
        os.write(p.fd, bytes([DLE, ord("!")]))
        time.sleep(0.3); p.read(0.3)
        s_, warn = rtp.report(); print("  " + s_); [print("  WARNING: " + w) for w in warn]
    finally:
        p.cmd("ATH0"); p.cmd("ATZ")
        server.close()
    def flags_ok(o):
        w = np.frombuffer(bytes(raw[o:o + 2 * ((len(raw) - o) // 2)]), "<u2")
        return np.mean((w & 1) == 1) + np.mean(((w >> 8) & 1) == 0)
    best = max((0, 1), key=flags_ok)
    data = bytes(raw[best:best + 2 * ((len(raw) - best) // 2)])
    with wave.open(f"{OUT}/{label}-lenovo.wav", "wb") as w:
        w.setnchannels(1); w.setsampwidth(2); w.setframerate(FS); w.writeframes(data)
    with wave.open(f"{OUT}/{label}-ata-rx.wav", "wb") as w:        # what the ATA sent us (Lenovo side, echo)
        w.setnchannels(1); w.setsampwidth(2); w.setframerate(FS)
        w.writeframes(mulaw.decode(np.frombuffer(b"".join(rx), np.uint8)).astype("<i2").tobytes())


def record_ata_apple(label):
    """The Apple modem on the ATA's phone port: off-hook, DTMF, then it only listens (16-bit, no echo of
    ours on it). We answer over SIP and play the steps as exact mu-law codes, clocked by the ATA."""
    import threading
    sys.path.insert(0, os.path.join(ROOT, "src"))
    from sim import mulaw
    from sipline import SipServer
    from line import ROWS, COLS, KEYS
    os.makedirs(OUT, exist_ok=True)
    sig = f"{OUT}/{label}-signal.wav"
    x, steps = make_signal(sig, ARGS.gain, ARGS.profile)
    xi = np.round(x)
    codes = mulaw.encode(xi)
    assert np.array_equal(mulaw.decode(codes), xi), "ATA staircase is not exact mu-law"
    json.dump(dict(steps=steps, gain=ARGS.gain, reg26=ARGS.reg26, vgr=None, profile=ARGS.profile, path="ata",
                   ear="apple", am_reg=ARGS.am_reg), open(f"{OUT}/{label}-meta.json", "w"))
    dur = len(x) / FS
    total = dur + 30.0                                    # dial tone + digits + ATA digit timer + margin
    # what the Apple modem plays: 1.5 s quiet (dial tone), the digits, then silence (the file must not loop)
    parts = [np.zeros(int(1.5 * FS))]
    t = np.arange(int(0.12 * FS)) / FS
    for k in ARGS.dial:
        ri = [i for i, row in enumerate(KEYS) if k in row][0]; ci = KEYS[ri].index(k)
        parts += [7000 * np.sin(2 * np.pi * ROWS[ri] * t) + 5500 * np.sin(2 * np.pi * COLS[ci] * t),
                  np.zeros(int(0.12 * FS))]
    play = np.concatenate(parts); play = np.concatenate([play, np.zeros(int((total + 2) * FS) - len(play))])
    pw_ = f"{OUT}/{label}-apple-play.wav"
    with wave.open(pw_, "wb") as w:
        w.setnchannels(1); w.setsampwidth(2); w.setframerate(FS); w.writeframes(play.astype("<i2").tobytes())
    got, box = threading.Event(), {}
    server = SipServer(on_call=lambda number, call: (box.update(call=call), got.set()))
    raw_out = f"{OUT}/{label}-apple-raw.wav"
    am = subprocess.Popen([TOOL, "-t", f"{total:.1f}", "-p", pw_, "-o", raw_out, "--reg-write", f"26={ARGS.reg26}",
                           "--reg-write", "16=0x00", "--lc-poll", "1"]
                          + [a for r in ARGS.am_reg for a in ("--reg-write", r)], stderr=subprocess.PIPE, text=True)
    t_am = time.monotonic()
    try:
        if not got.wait(25):
            sys.exit("no INVITE from the ATA in 25 s (Apple modem on Phone 1? digits heard?)")
        rtp = box["call"]["rtp"]
        rtp.flush()
        t_play, pos = None, 0
        while pos < len(codes) + int(1.0 * FS):
            b = rtp.read_ulaw(80, timeout=2.0)
            if b is None: print("  RTP stopped (call ended?)"); break
            if t_play is None: t_play = time.monotonic()
            blk = codes[pos:pos + 80]
            if len(blk) < 80: blk = np.concatenate([blk, np.full(80 - len(blk), 0xFF, np.uint8)])
            rtp.write_ulaw(blk.tobytes()); pos += 80
        s_, warn = rtp.report(); print("  " + s_); [print("  WARNING: " + w) for w in warn]
    finally:
        server.close()
        am.send_signal(2)
        err = am.communicate(timeout=10)[1]
    lcs = [l.split()[1] for l in err.splitlines() if l.startswith("lc ")]
    print(f"  apple loop current readings: {' '.join(lcs) or '-'}")
    open(f"{OUT}/{label}-lc.txt", "w").write(" ".join(lcs))
    # cut the recording so the steps start about where they were sent (align() searches -0.2 .. +4 s)
    w = wave.open(raw_out); y = w.readframes(w.getnframes())
    cut = max(0, int((t_play - t_am - 1.0) * FS)) * 2
    with wave.open(f"{OUT}/{label}-apple.wav", "wb") as o:
        o.setnchannels(1); o.setsampwidth(2); o.setframerate(FS); o.writeframes(y[cut:])


def load(path, lenovo):
    w = wave.open(path)
    r = np.frombuffer(w.readframes(w.getnframes()), "<u2")
    if lenovo:
        bad = np.mean((r & 1) != 1)
        if bad > 0.01: print(f"  WARNING: {bad:.1%} Lenovo words with a wrong flag bit (lost bytes?)")
        v = ((r.astype(np.int64) >> 9) << 7) | ((r.astype(np.int64) & 0xFF) >> 1)
        return np.where(v >= 8192, v - 16384, v).astype(float) / 8192      # 14-bit full scale
    return r.view("<i2").astype(float) / 32768


def db(v): return 10 * np.log10(np.maximum(v, 1e-30))


F = np.fft.rfftfreq(P, 1 / FS)
INB = (F >= BAND[0]) & (F <= BAND[1])
HUM = np.zeros_like(F, bool)
for _h in range(1, 60): HUM |= np.abs(F - 60 * _h) < 5


def pw(S2, mask=INB):
    """per-sample variance contributed by one-sided |rfft|^2 bins in mask"""
    return 2 * np.sum(S2[mask]) / P ** 2


def pw_nohum(S2, mask=INB):
    m = mask & ~HUM
    return pw(S2, m) * mask.sum() / max(1, m.sum())


def periods(y, start, off):
    a = start + off + SKIP * P
    blk = y[a: a + NP * P]
    if a < 0 or len(blk) < NP * P: return None
    return blk.reshape(NP, P)


def warp(y, a, b, n, K=24, beta=8.0):
    """z[s] = y(s + a + b*s) by Kaiser-windowed sinc interpolation"""
    t = np.arange(n) * (1 + b) + a
    out = np.zeros(n)
    for c in range(0, n, 1 << 16):
        tt = t[c:c + (1 << 16)]
        i0 = np.floor(tt).astype(np.int64); fr = tt - i0
        acc = np.zeros(len(tt))
        for k in range(-K + 1, K + 1):
            idx = i0 + k; d = fr - k
            w = np.sinc(d) * np.i0(beta * np.sqrt(np.clip(1 - (d / K) ** 2, 0, 1))) / np.i0(beta)
            ok = (idx >= 0) & (idx < len(y))
            acc += np.where(ok, y[np.clip(idx, 0, len(y) - 1)], 0) * w
        out[c:c + len(tt)] = acc
    return out


def align(y, x, steps, ear):
    """find delay(s) = a + b*s mapping sent sample s to received position; returns warped y"""
    st = steps[ANCHOR]["start"]
    s1 = x[st: st + R * P]
    lo, hi = -int(0.2 * FS), int(4 * FS)
    seg = y[max(0, st + lo): st + hi + R * P]
    n = 1 << int(np.ceil(np.log2(len(seg) + len(s1))))
    c = np.fft.irfft(np.fft.rfft(seg, n) * np.conj(np.fft.rfft(s1, n)), n)[: len(seg) - len(s1)]
    d0 = int(np.argmax(np.abs(c))) + max(0, st + lo) - st
    sref = np.fft.rfft(x[st: st + P])
    pref = periods(y, st, d0)
    Href = np.fft.rfft(pref.mean(0)) / sref
    ts, ds, ws, slope, last = [], [], [], 0.0, None
    for i, s in enumerate(steps):
        if s["silent"]: continue
        tmid = s["start"] + (SKIP + NP / 2) * P
        pred = d0 + slope * (tmid - (steps[ANCHOR]["start"] + (SKIP + NP / 2) * P)) if last else d0
        off = int(round(pred))
        blk = periods(y, s["start"], off)
        if blk is None: continue
        m = blk.mean(0)
        S = np.fft.rfft(x[s["start"]: s["start"] + P])
        H = np.fft.rfft(m) / S
        nz = np.mean(np.abs(np.fft.rfft(blk - m, axis=1)) ** 2, 0) / (NP - 1) / NP
        snr = np.abs(np.fft.rfft(m)) ** 2 / np.maximum(nz, 1e-30)
        w = INB * np.abs(Href) ** 2 * snr / (1 + snr)
        ph = np.angle(H * np.conj(Href))
        tau = -np.sum(w * F * ph) / (2 * np.pi / FS * np.sum(w * F ** 2))
        if 10 * np.log10(np.median(snr[INB])) < 6: continue
        ts.append(tmid); ds.append(off + tau); ws.append(np.median(snr[INB]))
        if len(ts) >= 2:
            slope = np.polyfit(ts, ds, 1)[0]
        last = True
    ts, ds = np.array(ts), np.array(ds)
    b, a = np.polyfit(ts, ds, 1)
    res = ds - (a + b * ts)
    print(f"  {ear}: delay {a / FS * 1000:.1f} ms, clock offset {b * 1e6:+.2f} ppm, "
          f"per-step residual max {np.max(np.abs(res)):.3f} samples ({len(ts)} steps used)")
    if np.max(np.abs(res)) > 0.1:
        print(f"  WARNING: {ear} timing not linear (lost samples?): residuals " + " ".join(f"{r:+.2f}" for r in res))
    return warp(y, a, b, len(x))


def code_errors(sc, xp, m, X, taps, g):
    """level error of each Ucode (Table-1 units) on top of the best linear channel: fit the received period
    with the linear filter plus one extra column per Ucode (that code's symbols, filtered by the channel)"""
    h, *_ = np.linalg.lstsq(X, m, rcond=None)
    hc = np.zeros(P); hc[taps % P] = h
    Hf = np.fft.rfft(hc)
    us = sorted(set(np.abs(sc)))
    cols = [np.fft.irfft(np.fft.rfft(np.where(np.abs(sc) == u, np.sign(sc), 0.0) * PCM_SCALE * g) * Hf, P) for u in us]
    sol, *_ = np.linalg.lstsq(np.column_stack([X] + cols), m, rcond=None)
    return dict(zip((int(u) for u in us), (float(e) for e in sol[len(taps):])))


def analyse_ear(z, x, steps, g, ear, pure=False):
    st = steps[ANCHOR]["start"]
    Sref = np.fft.rfft(x[st: st + P])
    taps = np.arange(-24, 72)
    out = []
    Href = None
    for i, s in enumerate(steps):
        blk = periods(z, s["start"], 0)
        m = blk.mean(0); dev = blk - m
        Nsingle = np.mean(np.abs(np.fft.rfft(dev, axis=1)) ** 2, 0) * NP / (NP - 1)   # noise in one period
        xp = x[s["start"]: s["start"] + P]
        r = dict(name=s["name"], gain=s["gain"], tx_rms=db(np.mean(xp ** 2) / 32768 ** 2),
                 tx_peak=np.max(np.abs(xp)) / 32768, rx_peak=float(np.max(np.abs(blk))),
                 clip=float(np.mean(np.abs(blk) >= LENOVO_RAIL * 0.98)) if ear == "lenovo"
                 else float(np.mean(np.abs(blk) >= 0.98)))
        if not s["silent"]:
            X = np.column_stack([np.roll(xp, k) for k in taps])
            h, *_ = np.linalg.lstsq(X, m, rcond=None)
            fit = X @ h
            Fit, Dist = np.fft.rfft(fit), np.fft.rfft(m - fit)
            if i == ANCHOR: Href = Fit / Sref
            r.update(sig=db(pw(np.abs(Fit) ** 2)), dist=db(pw(np.abs(Dist) ** 2)))
            r["_dist2"] = np.abs(Dist) ** 2
            if s.get("code") and (ear == "lenovo" or pure):   # Apple on our own line: its echo path is too nonlinear
                r["code_err"] = code_errors(np.array(s["code"]), xp, m, X, taps, s["gain"])
        r.update(noise=db(pw(Nsingle)), noise_nohum=db(pw_nohum(Nsingle)),
                 sub=[db(pw(Nsingle, INB & (F >= a) & (F < b))) for a, b in SUBBANDS])
        r["_n2"] = Nsingle
        out.append(r)
    # refer noise and distortion back to the sender through the anchor channel (zero-forcing over the band)
    # x is in int16 units, z in full-scale units -> Href is FS per int16; one Table-1 unit = PCM_SCALE * g int16
    G = np.abs(Href) ** 2 * (PCM_SCALE * g) ** 2
    for r in out:
        m = INB & ~HUM
        r["n_in"] = np.sqrt(pw(r["_n2"] / np.maximum(G, 1e-30), m) * INB.sum() / m.sum())
        if "_dist2" in r:
            r["d_in"] = np.sqrt(pw(r["_dist2"] / np.maximum(G, 1e-30), m) * INB.sum() / m.sum())
    return out


def report(ear, res, lc):
    print(f"\n=== {ear} ear  (dB re its own full scale, {BAND[0]}-{BAND[1]} Hz; n_in/d_in = noise/distortion "
          f"referred to the sender in Table-1 units, Lenovo 52k spacing d = {D52})")
    print(f"{'step':>18s} {'gain':>5s} {'tx rms':>7s} {'txpk':>5s} {'rxpk':>5s} {'signal':>7s} {'noise':>7s} "
          f"{'w/o hum':>7s} {'dist':>7s} {'SNR':>6s} {'SDR':>6s} {'n_in':>6s} {'d_in':>6s} {'d/n_in':>6s} {'clip%':>6s}")
    for r in res:
        sig = r.get("sig")
        print(f"{r['name']:>18s} {r['gain']:5.2f} {r['tx_rms']:7.1f} {r['tx_peak']:5.2f} {r['rx_peak']:5.2f} "
              + (f"{sig:7.1f} " if sig is not None else f"{'-':>7s} ")
              + f"{r['noise']:7.1f} {r['noise_nohum']:7.1f} "
              + (f"{r['dist']:7.1f} {sig - r['noise_nohum']:6.1f} {sig - r['dist']:6.1f} " if sig is not None
                 else f"{'-':>7s} {'-':>6s} {'-':>6s} ")
              + f"{r['n_in']:6.1f} " + (f"{r['d_in']:6.1f} " if 'd_in' in r else f"{'-':>6s} ")
              + f"{D52 / r['n_in']:6.1f} {100 * r['clip']:6.2f}" + ("  <- CLIPPED, invalid" if r["clip"] > 1e-4 else ""))
    print("  per-Ucode level error in mixed steps (Table-1 units; adjacent-code spacing is 1024 at Ucodes 112-127, "
          "512 at 96-111; |err| > half the spacing = wrong decision):")
    for r in res:
        if "code_err" not in r: continue
        ce = r["code_err"]; rms = np.sqrt(np.mean(np.square(list(ce.values()))))
        worst = sorted(ce.items(), key=lambda kv: -abs(kv[1]))[:5]
        print(f"{r['name']:>18s} {r['gain']:5.2f}   rms {rms:5.0f}   worst " + "  ".join(f"{u}:{e:+.0f}" for u, e in worst))
    print(f"  noise by sub-band (dB): " + "  ".join(f"{a}-{b}" for a, b in SUBBANDS))
    for r in res:
        print(f"{r['name']:>18s} {r['gain']:5.2f}   " + "  ".join(f"{v:8.1f}" for v in r["sub"]))


def analyse(label):
    meta = json.load(open(f"{OUT}/{label}-meta.json"))
    steps, g = meta["steps"], meta["gain"]
    w = wave.open(f"{OUT}/{label}-signal.wav")
    x = np.frombuffer(w.readframes(w.getnframes()), "<i2").astype(float)
    lc = open(f"{OUT}/{label}-lc.txt").read() if os.path.exists(f"{OUT}/{label}-lc.txt") else "-"
    print(f"\n##### {label}: path {meta.get('path', 'apple')}, gain {g}, reg26 {meta['reg26']}, Lenovo VGR {meta['vgr']}, Apple loop current: {lc}")
    summary = {}
    for ear in ("lenovo", "apple"):
        path = f"{OUT}/{label}-{ear}.wav"
        if not os.path.exists(path): continue
        y = load(path, ear == "lenovo")
        z = align(y, x, steps, ear)
        res = analyse_ear(z, x, steps, g, ear, pure=meta.get("path") == "ata")
        report(ear, res, lc)
        summary[ear] = [{k: v for k, v in r.items() if not k.startswith("_")} for r in res]
    json.dump(summary, open(f"{OUT}/{label}-results.json", "w"), indent=1, default=float)
    print("\n  noise = random part (changes period to period); dist = repeats but is not a linear filter of what we sent."
          "\n  Same n_in in silence and at quiet Ucodes -> additive noise (line / Lenovo ADC), not our DAC."
          "\n  n_in growing with level -> noise comes with our signal (DAC, clocks, jitter).")


def main():
    if ARGS.analyse:
        for l in ARGS.labels: analyse(l)
        return
    if ARGS.ata:
        for l in ARGS.labels:
            if ARGS.ear == "apple":
                import hwaccess; hwaccess.require(None, "the Apple modem")
                record_ata_apple(l)
            else:
                if not os.access(ARGS.tty, os.R_OK | os.W_OK): sys.exit(f"no access to {ARGS.tty}")
                record_ata(l)
            analyse(l)
        return
    import hwaccess; hwaccess.require(ARGS.tty)
    for l in ARGS.labels:
        record(l); analyse(l)


if __name__ == "__main__":
    main()
