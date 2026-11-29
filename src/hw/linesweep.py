#!/usr/bin/env python3
"""Compare Apple-modem (Si3054 + Si3018 line side) settings with real Lenovo calls.

Runs v90call.py --caller lenovo once per setting and prints one table: the rate the Lenovo chose,
its own line report (AT#UD / AT&V1: received level, noise estimate, line quality, EQM), the
renegotiations, and the share of damaged bytes in the first data the Lenovo received.
Logs and recordings go to captures/<date>/<time>-linesweep/<name>-* (or $LINESWEEP_OUT).  Run:  sudo python3 src/hw/linesweep.py
Register meanings (Si3056/18/19 data sheet rev 1.03, same register map as the Si3054):
  reg 26  DCV[7:6] TIP/RING voltage 3.1/3.2/3.35/3.5 V ("raising it improves signal headroom"),
          MINI[5:4] min loop current 10/12/14/16 mA, ILIM[1] current limit (our oscillation fix)
  reg 16  ACT2[7] ACT[5] ac termination: 00 = 600 ohm real, 01 = global complex, 10 = complex
          except NZ, 11 = NZ complex (Si3018). IIRE[4] = IIR filters (default FIR, linear phase)
(reg 30 ACIM, reg 31 FULL and regs 38-41 exist only with the Si3019; ours is an Si3018.)
"""
import argparse, os, re, subprocess, sys, time

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
V90CALL = os.path.join(ROOT, "src", "hw", "v90call.py")
OUT = os.environ.get("LINESWEEP_OUT") or None    # default: a new folder captures/<date>/<time>-linesweep
COMMON = ["--caller", "lenovo", "--max-pwr", "-0.5", "--gain", "1.5", "--data-secs", "15"]

SETTINGS = {
    # round 11 (2026-11-29): phase 3 / 4 training lengths. TRN1d is free (the client waits ~4.2 s after Ja
    # anyway); TRN2d lengthens phase 4. t1 = TRN1d seconds, t2 = TRN2d seconds (0.5 = our old default).
    **{f"t1-{t1}-t2-{t2}-{r}": ["--reg26", "0xC2", "--gain", "2.5", "--max-pwr", "-6.5", "--data-secs", "12",
                                 "--trn1d", str(int(float(t1) * 8000) // 6 * 6 if t1 != "0.25" else 2040),
                                 "--trn2d", str(int(float(t2) * 8000) // 6 * 6)]
       for r in "abc" for t1, t2 in (("0.25", "0.5"), ("2", "0.5"), ("3", "0.5"), ("2", "1"), ("2", "2"))},
    "base":        ["--reg26", "0x02"],
    "dcv35":       ["--reg26", "0xC2"],
    "dcv35-again": ["--reg26", "0xC2"],
    "dcv35-mini12": ["--reg26", "0xD2"],
    "dcv35-mini14": ["--reg26", "0xE2"],
    "dcv35-gain2": ["--reg26", "0xC2", "--gain", "2.0"],
    "dcv35-cplx":  ["--reg26", "0xC2", "--am-arg=--reg-write", "--am-arg=16=0x20"],
    # round 3: 3.5 V + louder; capped rates test whether the Lenovo renegotiates to go *up*
    "g2":          ["--reg26", "0xC2", "--gain", "2.0", "--data-secs", "30"],
    "g2-cap46":    ["--reg26", "0xC2", "--gain", "2.0", "--data-secs", "30", "--down-max", "46667"],
    "g2-cap48":    ["--reg26", "0xC2", "--gain", "2.0", "--data-secs", "30", "--down-max", "48000"],
    "g25":         ["--reg26", "0xC2", "--gain", "2.5", "--data-secs", "30"],
    "g25-cap48":   ["--reg26", "0xC2", "--gain", "2.5", "--data-secs", "30", "--down-max", "48000"],
    # round 4: aim past 48k (49 333 / 50 667), and gain 3.0 (peaks ~0.9 FS)
    "g25-cap49":   ["--reg26", "0xC2", "--gain", "2.5", "--data-secs", "30", "--down-max", "49333"],
    "g25-cap50":   ["--reg26", "0xC2", "--gain", "2.5", "--data-secs", "30", "--down-max", "50667"],
    "g3-cap48":    ["--reg26", "0xC2", "--gain", "3.0", "--data-secs", "30", "--down-max", "48000"],
    "g3-cap50":    ["--reg26", "0xC2", "--gain", "3.0", "--data-secs", "30", "--down-max", "50667"],
    # round 5 (power bank): past 50 667, and gain either side of 2.5 at 52 000
    "g25-cap50b":  ["--reg26", "0xC2", "--gain", "2.5", "--data-secs", "30", "--down-max", "50667"],
    "g25-cap52":   ["--reg26", "0xC2", "--gain", "2.5", "--data-secs", "30", "--down-max", "52000"],
    "g25-cap53":   ["--reg26", "0xC2", "--gain", "2.5", "--data-secs", "30", "--down-max", "53333"],
    "g25-cap54":   ["--reg26", "0xC2", "--gain", "2.5", "--data-secs", "30", "--down-max", "54667"],
    "g225-cap52":  ["--reg26", "0xC2", "--gain", "2.25", "--data-secs", "30", "--down-max", "52000"],
    "g275-cap52":  ["--reg26", "0xC2", "--gain", "2.75", "--data-secs", "30", "--down-max", "52000"],
    # round 6: Lenovo country (AT+GCI) -> its PCM power cap (US B5 holds constellations under -6 dBm0)
    **{f"gci-{c}": ["--reg26", "0xC2", "--gain", "2.5", "--data-secs", "30", "--lenovo-at", f"AT+GCI={c}"]
       for c in ("B5", "20", "00", "04", "B4", "09", "3D")},
    # round 7: inducer booster voltage (set by hand between groups; name = volts). Uncapped lets the
    # Lenovo pick from its own noise estimate; cap52 checks whether it accepts anything above 50 667.
    **{f"v{v}-{k}{r}": ["--reg26", "0xC2", "--gain", "2.5", "--data-secs", "30"]
       + (["--down-max", "52000"] if k == "cap52" else [])
       for v in ("20", "21", "22", "24", "cc") for k in ("g25", "cap52") for r in ("a", "b")},
    # (v"cc" = 7805 constant-current feed instead of the resistor)
    # long cap52 calls: the up-renegotiation to 52 000 lands ~25 s in, so 30 s windows end right after it
    **{f"v{v}-cap52long{r}": ["--reg26", "0xC2", "--gain", "2.5", "--data-secs", "75", "--down-max", "52000"]
       for v in ("21", "22", "24") for r in ("a", "b")},
    # round 8 (22.5 V, lc 4 state): repeats of the 52 000 result, and the next rate steps (53 333, 54 667)
    **{f"v{v}-{k}long{r}": ["--reg26", "0xC2", "--gain", "2.5", "--data-secs", "75", "--down-max", c]
       for v in ("22", "24") for k, c in (("cap53", "53333"), ("cap54", "54667"), ("uncapped", "56000"))
       for r in ("a", "b")},
    # round 10 (22.5 V): a little louder, so the fixed noise is relatively lower. The Lenovo's 52 000 set
    # is min distance 256 (Table 1 x4) up to Ucode 115; 53 333 needs ~57 points (d ~192 and top 118).
    # Gain 2.75 keeps Ucode 118 at 0.96 FS (3.0 clipped it: 1.05 FS, why gain 3.0 was worse before).
    **{f"v22-g{g.replace('.', '')}-cap54long{r}": ["--reg26", "0xC2", "--gain", g, "--data-secs", "75",
                                                   "--down-max", "54667"]
       for g in ("2.65", "2.75") for r in ("a", "b")},
    # round 11 (22.5 V): staircase.py found that the distortion at the Lenovo tracks the INTERSAMPLE peak of
    # what we send (band-limited reconstruction > 1.0 FS overloads the Apple DAC / line side, ~12 ms recovery),
    # not the sample peak. Gain 2.5 overshoots in the coarse set (top 118: up to 1.58 FS); the quiet-level
    # noise margin is ~50x, so quieter costs ~nothing. Does the Lenovo pick a finer set when we stop overloading?
    **{f"v22-g{g.replace('.', '')}-cap54long{r}": ["--reg26", "0xC2", "--gain", g, "--data-secs", "75",
                                                   "--down-max", "54667"]
       for g in ("2.0", "2.25") for r in ("a", "b")},
}
DEFAULT_RUN_OLD = ["g25-cap50b", "g25-cap52", "g25-cap53", "g25-cap54", "g225-cap52", "g275-cap52"]

DEFAULT_RUN = ["gci-B5", "gci-20", "gci-00", "gci-04", "gci-B4", "gci-09", "gci-3D"]

ap = argparse.ArgumentParser()
ap.add_argument("only", nargs="*", help=f"settings to run (default: {' '.join(DEFAULT_RUN)}): {', '.join(SETTINGS)}")
ap.add_argument("--pause", type=float, default=8.0, help="seconds between calls (let both modems reset)")
ARGS = ap.parse_args()


def first(pat, txt, default="-"):
    m = re.search(pat, txt)
    return m.group(1) if m else default


def garbage(path, nbytes=6000):
    ok = set(b"0123456789 THEQUICKBROWNFOXJUMPSOVERLAZYDOG\r\n")
    try:
        d = open(path, "rb").read()[:nbytes]
    except OSError:
        return "-"
    return f"{100 * sum(c not in ok for c in d) / len(d):.0f}%" if d else "-"


def clean_kb(path, block=2000):
    """kB received before the first 2 kB block with more than 5 % damaged bytes."""
    ok = set(b"0123456789 THEQUICKBROWNFOXJUMPSOVERLAZYDOG\r\n")
    try:
        d = open(path, "rb").read()
    except OSError:
        return "-"
    n = 0
    for i in range(0, len(d) - block + 1, block):
        if sum(c not in ok for c in d[i:i + block]) > 0.05 * block: break
        n += 1
    return str(n * block // 1000)


def summarize(name, log):
    cps = re.findall(r"CP' drn \d+ = (\d+) bit/s", log)
    return dict(
        name=name,
        connect=first(r"CONNECT (\d+)", log),
        rates="->".join(cps) or "-",
        reneg_req=str(len(re.findall(r"RATE RENEGOTIATION #", log))),
        reneg_ok=str(max(0, len(cps) - 1)),
        rx_dbm=first(r"rx signal power -dBm = (\d+)", log),
        noise=first(r"noise level -dBm = (\d+)", log),
        lq=first(r"Line QUALITY\.+ (\d+)", log),
        eqm=first(r"EQM Sum\.+ (\w+)", log),
        bad=garbage(f"{OUT}/{name}-lenovo-rx.bin"),
        clean_kB=clean_kb(f"{OUT}/{name}-lenovo-rx.bin"),
        top=first(r"CP' drn \d+ = \d+ bit/s.*?pts \d+\.\.(\d+)", log),
        pwr=first(r"CP' drn \d+ = \d+ bit/s.*?avg power ([-+\d.]+) dBm0", log),
        gci=first(r"'AT\+GCI\?' -> .*?\+GCI: (\w+)", log.split("AT+MS?")[-1]),
        lc=first(r"loop current (\d+)", re.split(r"SoftV90 answering", log)[-1]),
    )


def main():
    global OUT
    if OUT is None:
        from captures import run_dir
        OUT = run_dir("linesweep")
    os.makedirs(OUT, exist_ok=True)
    names = ARGS.only or DEFAULT_RUN
    rows = []
    for i, name in enumerate(names):
        if i: time.sleep(ARGS.pause)
        extra = SETTINGS[name]
        if not any("16=" in a for a in extra):     # DAA registers survive between runs: reset reg 16
            extra = extra + ["--am-arg=--reg-write", "--am-arg=16=0x00"]
        cmd = [sys.executable, V90CALL] + COMMON + extra + ["--out", f"{OUT}/{name}"]
        print(f"=== {name}: {' '.join(cmd[2:])}", flush=True)
        p = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        open(f"{OUT}/{name}.log", "w").write(p.stdout)
        rows.append(summarize(name, p.stdout))
        print("    " + "  ".join(f"{k}={v}" for k, v in rows[-1].items() if k != "name"), flush=True)
        if rows[-1].get("lc") == "0" and rows[-1].get("connect") == "-":
            print("ABORT: loop current 0 and no connection = no line voltage (inducer power bank off?)", flush=True)
            break
    cols = ["name", "connect", "rates", "reneg_req", "reneg_ok", "rx_dbm", "noise", "lq", "eqm", "bad", "clean_kB", "top", "pwr", "gci", "lc"]
    print("\n" + "  ".join(f"{c:>12s}" for c in cols))
    for r in rows:
        print("  ".join(f"{r[c]:>12s}" for c in cols))
    print(f"\nlogs + recordings: {OUT}/   (rx_dbm / noise are -dBm: bigger noise number = quieter line; "
          "lq / eqm: lower is better; bad = damaged bytes in the first 6000 received; "
          "clean_kB = data received before errors start; top = largest Ucode in the first data-mode constellation)")


if __name__ == "__main__":
    main()
