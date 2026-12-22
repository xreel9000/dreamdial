#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Scripted PPP speed test, run on the CLIENT side of a call (pppbridge --caller lenovo --test runs it
inside the Lenovo's network namespace). Talks to speedtest.py on the SoftV90 side.

  ping   small (56 B) and large (1000 B) echo round trip
  down   GET /text (compressible), /rand (random letters), /bin (random bytes)
  up     POST the same three kinds of data
  loaded 56 B ping while a /bin download runs, then while a bin upload runs (what a game feels
         while anything else is moving: queueing delay)

Rates are application bytes / wall time from request to last byte, kB = 1000 B. Each transfer also
pays one round trip for the request, which is small next to a 64 KB transfer at 3-6 kB/s.
"""
import argparse, http.client, json, os, random, re, string, subprocess, threading, time

ALNUM = string.ascii_letters + string.digits
LOREM = ("<p>The quick brown fox jumps over the lazy dog. Dial-up was the sound of the nineties, "
         "and the Dreamcast was the first console with a modem in the box.</p>\n")


def body(kind, n):
    if kind == "text":
        return (LOREM * (n // len(LOREM) + 1)).encode()[:n]
    if kind == "rand":
        r = random.Random(90)
        return "".join(r.choice(ALNUM) for _ in range(n)).encode()
    return os.urandom(n)


def ping(host, size, count):
    out = subprocess.run(["ping", "-n", "-c", str(count), "-i", "0.5", "-W", "10", "-s", str(size), host],
                         capture_output=True, text=True).stdout
    m = re.search(r"= ([\d.]+)/([\d.]+)/([\d.]+)/", out)
    loss = re.search(r"([\d.]+)% packet loss", out)
    return dict(size=size, count=count, loss=float(loss.group(1)) if loss else 100.0,
                min=float(m.group(1)) if m else None, avg=float(m.group(2)) if m else None,
                max=float(m.group(3)) if m else None)


def get(host, port, path):
    c = http.client.HTTPConnection(host, port, timeout=120)
    t = time.time()
    c.request("GET", path)
    r = c.getresponse()
    n = len(r.read())
    d = time.time() - t
    c.close()
    return dict(dir="down", what=path.strip("/"), bytes=n, secs=d, kBps=n / d / 1000)


def post(host, port, kind, n):
    data = body(kind, n)
    c = http.client.HTTPConnection(host, port, timeout=120)
    t = time.time()
    c.request("POST", "/up", body=data, headers={"Content-Type": "application/octet-stream"})
    c.getresponse().read()
    d = time.time() - t
    c.close()
    return dict(dir="up", what=kind, bytes=n, secs=d, kBps=n / d / 1000)


def loaded_ping(host, port, direction, kb, count):
    """Ping while a transfer runs in a thread; pings start 2 s in, once the queues have filled."""
    out = {}

    def xfer():
        try:
            out["x"] = get(host, port, "/bin") if direction == "down" else post(host, port, "bin", kb * 1024)
        except Exception as e:
            out["err"] = str(e)
    t = threading.Thread(target=xfer, daemon=True)
    t.start()
    time.sleep(2.0)
    p = ping(host, 56, count)
    t.join(timeout=180)
    p["dir"] = direction
    p["xfer"] = out.get("x")
    p["busy"] = t.is_alive() is False and out.get("x") is not None and out["x"]["secs"] > 2.0 + 0.5 * count
    return p


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--server", default="192.168.1.98")
    ap.add_argument("--port", type=int, default=8000)
    ap.add_argument("--kb", type=int, default=64, help="upload size, KB (downloads use speedtest.py's size)")
    ap.add_argument("--pings", type=int, default=10)
    ap.add_argument("--json", help="also write the results here")
    a = ap.parse_args()
    res = {"t": time.strftime("%Y-%m-%d %H:%M:%S"), "ping": [], "xfer": [], "loaded": []}

    def say(s): print(f"[pppspeed] {s}", flush=True)

    for size in (56, 1000):
        p = ping(a.server, size, a.pings)
        res["ping"].append(p)
        say(f"ping {size:4d} B: avg {p['avg']} ms (min {p['min']}, max {p['max']}), loss {p['loss']:.0f} %")
    for path in ("/text", "/rand", "/bin"):
        try:
            x = get(a.server, a.port, path)
        except Exception as e:
            say(f"GET {path} failed: {e}"); continue
        res["xfer"].append(x)
        say(f"down {x['what']:4s}: {x['bytes']} B in {x['secs']:5.1f} s = {x['kBps']:.2f} kB/s")
    for kind in ("text", "rand", "bin"):
        try:
            x = post(a.server, a.port, kind, a.kb * 1024)
        except Exception as e:
            say(f"POST {kind} failed: {e}"); continue
        res["xfer"].append(x)
        say(f"up   {x['what']:4s}: {x['bytes']} B in {x['secs']:5.1f} s = {x['kBps']:.2f} kB/s")
    for direction in ("down", "up"):
        p = loaded_ping(a.server, a.port, direction, a.kb, a.pings)
        res["loaded"].append(p)
        say(f"ping 56 B during {direction}load: avg {p['avg']} ms (min {p['min']}, max {p['max']}), "
            f"loss {p['loss']:.0f} %" + ("" if p["busy"] else " (transfer ended before the pings did)"))
    if a.json:
        with open(a.json, "w") as f:
            json.dump(res, f, indent=1)
        say(f"wrote {a.json}")


if __name__ == "__main__":
    main()
