# SPDX-License-Identifier: MPL-2.0
"""https_server.py - local servers for tests/test_https.c.

Starts, on 127.0.0.1 with free ports:
  - a fake DNS server: dpc.test -> 127.0.0.1, anything else NXDOMAIN
  - HTTPS servers, one per certificate in tests/tls (ec, rsa, expired,
    wrongname, self) plus "tls12" (ec cert, TLS 1.2 only)
  - a plain HTTP server
Prints one JSON line {"pid":..., "dns":port, "ec":port, ...} and serves until
killed. Paths: /hello /chunked /redirect /redirect-abs /redirect-http /big
/slow /eof /headers-long, POST /echo.
"""
import http.server
import json
import os
import socket
import socketserver
import ssl
import struct
import sys
import threading
import time

HERE = os.path.dirname(os.path.abspath(__file__))
TLS = os.path.join(HERE, "tls")
PORTS = {}


class Handler(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, *a):
        pass

    def send_body(self, code, body, ctype="text/plain", extra=()):
        self.send_response(code)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(body)))
        for k, v in extra:
            self.send_header(k, v)
        self.send_header("Connection", "close")
        self.end_headers()
        self.wfile.write(body)
        self.close_connection = True

    def do_GET(self):
        p = self.path
        if p == "/hello":
            self.send_body(200, b"hello")
        elif p == "/chunked":
            self.send_response(200)
            self.send_header("Transfer-Encoding", "chunked")
            self.send_header("Connection", "close")
            self.end_headers()
            for part in (b"abc", b"defg", b"x" * 5000):
                self.wfile.write(b"%x;ext=1\r\n%s\r\n" % (len(part), part))
            self.wfile.write(b"0\r\nX-Trailer: 1\r\n\r\n")
            self.close_connection = True
        elif p == "/redirect":
            self.send_body(302, b"", extra=[("Location", "/hello")])
        elif p == "/redirect-abs":
            self.send_body(301, b"", extra=[("Location", "https://dpc.test:%d/hello" % PORTS["ec"])])
        elif p == "/redirect-http":
            self.send_body(302, b"", extra=[("Location", "http://127.0.0.1:%d/hello" % PORTS["plain"])])
        elif p == "/big":
            self.send_body(200, b"y" * (300 * 1024))
        elif p == "/slow":
            time.sleep(4)
            self.send_body(200, b"late")
        elif p == "/eof":
            # no length, no chunking: the body ends when the connection does
            self.wfile.write(b"HTTP/1.0 200 OK\r\nContent-Type: text/plain\r\n\r\nuntil-close")
            self.close_connection = True
        elif p == "/headers-long":
            self.send_body(200, b"ok", extra=[("X-Long", "z" * 6000)])
        else:
            self.send_body(404, b"nope")

    def do_HEAD(self):
        self.send_response(200)
        self.send_header("Content-Length", "12345")
        self.end_headers()

    def do_POST(self):
        n = int(self.headers.get("Content-Length", "0"))
        data = self.rfile.read(n)
        out = ("%s|%s|%s|" % (self.headers.get("Content-Type"), self.headers.get("User-Agent"),
                              self.headers.get("Host"))).encode() + data
        self.send_body(200, out)


class Server(socketserver.ThreadingMixIn, http.server.HTTPServer):
    daemon_threads = True
    allow_reuse_address = True

    def handle_error(self, request, client_address):
        pass    # the tests hang up on purpose (too big, too slow, bad cert)


def tls_server(cert, max12=False):
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    ctx.load_cert_chain(os.path.join(TLS, cert + ".crt"), os.path.join(TLS, cert + ".key"))
    if max12:
        ctx.maximum_version = ssl.TLSVersion.TLSv1_2
    srv = Server(("127.0.0.1", 0), Handler)
    srv.socket = ctx.wrap_socket(srv.socket, server_side=True)
    return srv


def dns_server():
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.bind(("127.0.0.1", 0))

    def run():
        while True:
            q, addr = s.recvfrom(1500)
            if len(q) < 12:
                continue
            qid = q[:2]
            i, labels = 12, []
            while i < len(q) and q[i]:
                labels.append(q[i + 1:i + 1 + q[i]].decode("ascii", "replace"))
                i += 1 + q[i]
            question = q[12:i + 5]
            name = ".".join(labels).lower()
            if name == "dpc.test":
                ans = b"\xc0\x0c" + struct.pack(">HHIH", 1, 1, 60, 4) + socket.inet_aton("127.0.0.1")
                s.sendto(qid + b"\x81\x80\x00\x01\x00\x01\x00\x00\x00\x00" + question + ans, addr)
            else:
                s.sendto(qid + b"\x81\x83\x00\x01\x00\x00\x00\x00\x00\x00" + question, addr)

    threading.Thread(target=run, daemon=True).start()
    return s.getsockname()[1]


def main():
    servers = {}
    for name in ("ec", "rsa", "expired", "wrongname", "self"):
        servers[name] = tls_server("server-" + name if name in ("ec", "rsa") else name)
    servers["tls12"] = tls_server("server-ec", max12=True)
    servers["plain"] = Server(("127.0.0.1", 0), Handler)
    for name, srv in servers.items():
        PORTS[name] = srv.server_address[1]
        threading.Thread(target=srv.serve_forever, daemon=True).start()
    PORTS["dns"] = dns_server()
    PORTS["pid"] = os.getpid()
    print(json.dumps(PORTS), flush=True)
    while True:
        time.sleep(3600)


if __name__ == "__main__":
    main()
