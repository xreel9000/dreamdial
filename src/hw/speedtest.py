#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Throughput meter for Dreamcast calls (runs next to pppbridge.py, no root needed).

Serves a few test pages for the Dreamcast browser on port 8000 and samples the ppp0 byte counters.
Transfers are reported as bursts (contiguous activity on ppp0) with their size and IP-level rate in
kB/s, so the numbers are what really crossed the line, whatever the browser shows.

  /        index with links
  /text    64 KB of repetitive HTML (easy for V.42bis)
  /rand    64 KB of random text (hard to compress: ~6 bits/char)
  /bin     64 KB of random bytes (incompressible; for pppspeed.py)
  /up      form with ~4 KB of prefilled random text; pressing Send POSTs it = upstream test

Pings are run separately (ping 192.168.1.99, ping -s 1000 ...); the burst log shows them too.
"""
import argparse, os, random, string, threading, time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

T0 = time.time()
LOG = None


def log(msg):
    line = f"[{time.time() - T0:7.2f}s] {msg}"
    print(line, flush=True)
    if LOG:
        LOG.write(line + "\n"); LOG.flush()


def page(title, body):
    return f"<html><head><title>{title}</title></head><body>{body}</body></html>".encode("latin-1")


rng = random.Random(56)
ALNUM = string.ascii_letters + string.digits
LOREM = ("<p>The quick brown fox jumps over the lazy dog. Dial-up was the sound of the nineties, "
         "and the Dreamcast was the first console with a modem in the box.</p>\n")


def make_text(n):
    s = "<h3>text 64 KB (compressible)</h3>\n"
    while len(s) < n - 40:
        s += LOREM
    return page("text", s + "<p>END</p>")


def make_rand(n, width=60):
    lines, size = [], 0
    while size < n - 120:
        l = "".join(rng.choice(ALNUM) for _ in range(width))
        lines.append(l); size += width + 1
    return page("rand", "<h3>random 64 KB</h3><pre>\n" + "\n".join(lines) + "\n</pre><p>END</p>")


PAGES = {}


def build(kb):
    PAGES["/text"] = make_text(kb * 1024)
    PAGES["/rand"] = make_rand(kb * 1024)
    PAGES["/bin"] = os.urandom(kb * 1024)          # incompressible (scripted tests; not for the browser)
    fill = "".join(rng.choice(ALNUM) for _ in range(4000))
    PAGES["/up"] = page("up", "<h3>upstream test</h3><form method=post action=/up>"
                        f"<textarea name=t rows=8 cols=40>{fill}</textarea><br>"
                        "<input type=submit value=Send></form><p><a href=/>back</a></p>")
    PAGES["/"] = page("speedtest", "<h2>SoftV90 speed test</h2><p><a href=/text>text 64 KB</a></p>"
                      "<p><a href=/rand>random 64 KB</a></p><p><a href=/up>upstream form</a></p>")


class H(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.0"

    def _send(self, body):
        self.send_response(200)
        self.send_header("Content-Type", "application/octet-stream" if self.path == "/bin" else "text/html")
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        t = time.time()
        self.wfile.write(body)
        log(f"HTTP {self.command} {self.path}: sent {len(body)} B (socket accepted in {time.time() - t:.2f} s)")

    def do_GET(self):
        log(f"HTTP GET {self.path} from {self.client_address[0]} ({self.headers.get('User-Agent', '?')})")
        self._send(PAGES.get(self.path.split("?")[0], PAGES["/"]))

    def do_POST(self):
        n = int(self.headers.get("Content-Length", 0))
        t = time.time()
        data = self.rfile.read(n)
        log(f"HTTP POST {self.path}: received {len(data)} B body in {time.time() - t:.2f} s after headers")
        self._send(page("ok", f"<p>got {len(data)} bytes</p><p><a href=/>back</a></p>"))

    def log_message(self, *a):
        pass


def counters(dev):
    d = f"/sys/class/net/{dev}/statistics/"
    try:
        return int(open(d + "rx_bytes").read()), int(open(d + "tx_bytes").read())
    except OSError:
        return None


def sampler(dev, dt, idle):
    """Bursts: activity separated by >= idle s of silence. rx = upstream (DC -> us), tx = downstream."""
    prev, burst, quiet = None, None, 0.0
    while True:
        time.sleep(dt)
        c, now = counters(dev), time.time()
        if c is None:
            if prev is not None:
                log(f"{dev} gone")
            prev, burst = None, None
            continue
        if prev is None:
            log(f"{dev} up"); prev = c; continue
        drx, dtx = c[0] - prev[0], c[1] - prev[1]
        prev = c
        if drx or dtx:
            if burst is None:
                burst = {"t0": now - dt, "rx": 0, "tx": 0, "t1": now}
            burst["rx"] += drx; burst["tx"] += dtx; burst["t1"] = now; quiet = 0.0
        elif burst:
            quiet += dt
            if quiet >= idle:
                d = max(burst["t1"] - burst["t0"], dt)
                if burst["rx"] + burst["tx"] >= 2000:
                    log(f"BURST {d:6.2f} s: down {burst['tx']:6d} B = {burst['tx'] / d / 1000:5.2f} kB/s, "
                        f"up {burst['rx']:6d} B = {burst['rx'] / d / 1000:5.2f} kB/s")
                burst = None


def main():
    global LOG
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--port", type=int, default=8000)
    ap.add_argument("--dev", default="ppp0")
    ap.add_argument("--kb", type=int, default=64, help="size of /text and /rand")
    ap.add_argument("--dt", type=float, default=0.25, help="counter sample period, s")
    ap.add_argument("--idle", type=float, default=1.5, help="silence that ends a burst, s")
    ap.add_argument("--log", default=None, help="default: captures/<date>/<time>-speedtest/speedtest.log")
    a = ap.parse_args()
    if a.log is None:
        import captures
        a.log = os.path.join(captures.run_dir("speedtest"), "speedtest.log")
    LOG = open(a.log, "a")
    build(a.kb)
    log(f"speedtest on :{a.port}, watching {a.dev}; pages " +
        ", ".join(f"{p} {len(b)} B" for p, b in PAGES.items()))
    threading.Thread(target=sampler, args=(a.dev, a.dt, a.idle), daemon=True).start()
    ThreadingHTTPServer(("0.0.0.0", a.port), H).serve_forever()


if __name__ == "__main__":
    main()
