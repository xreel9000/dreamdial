#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Ping the Dreamcast over a live pppbridge call, idle and with the downstream full. No root needed:
run it on the host (it talks over ppp0) while the call is up.

  idle   56 B and 1000 B echo round trips
  loaded 56 B pings while a UDP stream of random bytes (incompressible, so V.42bis cannot help) goes
         to the Dreamcast faster than the line can carry it: every queue on the way fills, which is
         what a game feels when a page or a download is coming in at the same time.

The Dreamcast drops the UDP (discard port 9); it may answer with ICMP port-unreachable, a little upstream.

      python3 src/hw/pingload.py                 # DC at 192.168.1.99
      python3 src/hw/pingload.py --rate 8 --secs 25 --json out.json
"""
import argparse, json, os, re, socket, subprocess, threading, time


def ping(host, size, count, interval=0.5):
    out = subprocess.run(["ping", "-n", "-c", str(count), "-i", str(interval), "-W", "10", "-s", str(size), host],
                         capture_output=True, text=True).stdout
    rtts = [float(x) for x in re.findall(r"time=([\d.]+) ms", out)]
    loss = re.search(r"([\d.]+)% packet loss", out)
    r = dict(size=size, count=count, loss=float(loss.group(1)) if loss else 100.0, rtts=rtts)
    if rtts:
        s = sorted(rtts)
        r.update(min=s[0], avg=sum(s) / len(s), med=s[len(s) // 2], max=s[-1])
    return r


def flood(host, rate_kBps, secs, size=512, stop=None):
    """Send `size`-byte UDP datagrams at rate_kBps (kB = 1000 B) for secs. -> bytes sent."""
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    gap = size / (rate_kBps * 1000.0)
    t0 = time.monotonic()
    n = 0
    while time.monotonic() - t0 < secs and not (stop and stop.is_set()):
        try:
            s.sendto(os.urandom(size), (host, 9))
            n += size
        except OSError:                       # ENOBUFS / port-unreachable echoes: keep going
            pass
        nxt = t0 + n / (rate_kBps * 1000.0)
        d = nxt - time.monotonic()
        if d > 0:
            time.sleep(min(d, gap))
    s.close()
    return n


def fmt(p):
    if not p.get("rtts"):
        return f"no replies (loss {p['loss']:.0f} %)"
    return (f"median {p['med']:.0f} ms, avg {p['avg']:.0f} (min {p['min']:.0f}, max {p['max']:.0f}), "
            f"loss {p['loss']:.0f} %")


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--host", default="192.168.1.99", help="the Dreamcast's PPP address")
    ap.add_argument("--pings", type=int, default=20)
    ap.add_argument("--rate", type=float, default=8.0, help="loaded: UDP rate, kB/s (line ~5.5 kB/s at 44k)")
    ap.add_argument("--secs", type=float, default=25.0, help="loaded: how long the UDP stream runs")
    ap.add_argument("--json", help="also write the results here")
    a = ap.parse_args()

    def say(s): print(f"[pingload] {time.strftime('%H:%M:%S')} {s}", flush=True)

    res = {"t": time.strftime("%Y-%m-%d %H:%M:%S"), "host": a.host}
    res["idle56"] = p = ping(a.host, 56, a.pings)
    say(f"idle 56 B:   {fmt(p)}")
    res["idle1000"] = p = ping(a.host, 1000, max(5, a.pings // 2))
    say(f"idle 1000 B: {fmt(p)}")

    stop, sent = threading.Event(), {}
    t = threading.Thread(target=lambda: sent.update(n=flood(a.host, a.rate, a.secs, stop=stop)), daemon=True)
    say(f"loaded: UDP {a.rate:g} kB/s for {a.secs:g} s, pings start after 3 s")
    t.start()
    time.sleep(3.0)
    n = max(4, int((a.secs - 4.0) / 0.5))
    res["loaded56"] = p = ping(a.host, 56, n)
    stop.set(); t.join()
    say(f"loaded 56 B: {fmt(p)} (sent {sent.get('n', 0) / 1000:.0f} kB of UDP)")
    say("after load: waiting for the queues to drain ...")
    t0 = time.monotonic()
    while time.monotonic() - t0 < 30:
        q = ping(a.host, 56, 1)
        if q.get("rtts") and q["rtts"][0] < 2.5 * res["idle56"].get("med", 1e9):
            break
    res["drain_s"] = time.monotonic() - t0
    say(f"drained after {res['drain_s']:.1f} s")
    if a.json:
        with open(a.json, "w") as f:
            json.dump(res, f, indent=1)
        say(f"wrote {a.json}")


if __name__ == "__main__":
    main()
