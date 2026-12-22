#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Live view of a SoftV90 call in the browser.

Every script that logs through line.log() (v90call.py, pppbridge.py) mirrors its
log to /tmp/softv90-live/live.log; this server streams that file to a page that draws
the handshake stage, SNR, rates and error counts while the call runs.

    python3 src/hw/liveview.py            # then open http://127.0.0.1:8090
    python3 src/hw/liveview.py --replay /tmp/lv1/out.txt   # show a saved log

Leave it running: each new call clears the page and starts over.
"""
import argparse, http.server, os, socketserver, time

HERE = os.path.dirname(os.path.abspath(__file__))
ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
ap.add_argument("--port", type=int, default=8090)
ap.add_argument("--log", default=os.environ.get("SOFTV90_LIVE_LOG", "/tmp/softv90-live/live.log"))
ap.add_argument("--replay", help="serve this saved log instead of the live file (whole file at once)")
ARGS = ap.parse_args()


class Handler(http.server.BaseHTTPRequestHandler):
    def log_message(self, *a):
        pass

    def do_GET(self):
        if self.path in ("/", "/index.html"):
            body = open(os.path.join(HERE, "liveview.html"), "rb").read()
            self.send_response(200)
            self.send_header("Content-Type", "text/html; charset=utf-8")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
        elif self.path == "/dump":          # whole log at once (liveview.html#sync)
            body = open(ARGS.replay or ARGS.log, "rb").read() if os.path.exists(ARGS.replay or ARGS.log) else b""
            self.send_response(200)
            self.send_header("Content-Type", "text/plain; charset=utf-8")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
        elif self.path == "/events":
            self.send_response(200)
            self.send_header("Content-Type", "text/event-stream")
            self.send_header("Cache-Control", "no-cache")
            self.end_headers()
            try:
                self.stream(ARGS.replay or ARGS.log, follow=not ARGS.replay)
            except (BrokenPipeError, ConnectionResetError):
                pass
        else:
            self.send_error(404)

    def send(self, event, data=""):
        self.wfile.write(f"event: {event}\ndata: {data}\n\n".encode())
        self.wfile.flush()

    def stream(self, path, follow):
        """Tail path; a new call truncates/recreates the file -> 'reset' and start over."""
        f = ino = None
        pos, buf, last_ping = 0, "", time.time()
        while True:
            try:
                st = os.stat(path)
            except FileNotFoundError:
                st = None
            if st is not None and (f is None or st.st_ino != ino or st.st_size < pos):
                if f:
                    for ln in (buf + f.read()).split("\n"):   # finish the previous call's file
                        if ln:
                            self.send("line", ln)
                    f.close()
                f, ino, pos, buf = open(path, "r", errors="replace"), st.st_ino, 0, ""
                self.send("reset")
            if f:
                chunk = f.read()
                if chunk:
                    pos += len(chunk.encode())
                    buf += chunk
                    *lines, buf = buf.split("\n")
                    for ln in lines:
                        self.send("line", ln)
            if not follow:
                self.send("replay-end")
                return
            if time.time() - last_ping > 10:
                self.wfile.write(b": ping\n\n"); self.wfile.flush(); last_ping = time.time()
            time.sleep(0.2)


class Server(socketserver.ThreadingMixIn, http.server.HTTPServer):
    daemon_threads = True
    allow_reuse_address = True


if __name__ == "__main__":
    print(f"live view: http://127.0.0.1:{ARGS.port}  (following {ARGS.replay or ARGS.log})", flush=True)
    Server(("127.0.0.1", ARGS.port), Handler).serve_forever()
