# SPDX-License-Identifier: MPL-2.0
"""fake_gs.py - a pretend Grandstream HT802 V2 (or HT81x V2) on 127.0.0.1, for test_gui.py.

Not checked against a real one: it follows what src/modem/ata_gs.c says about
its web page (JSON replies under /cgi-bin/), with the strict parts on purpose:
- http only redirects to https, which has its own (self-signed) certificate
- both the session_id cookie and the session_token are needed
- one session: a new login ends the old one; a save hands out a new token
- 5 wrong logins lock it
- no SIP answer (its phone accounts start out turned off)
"""
import base64
import os
import ssl
import threading
import time
import urllib.parse
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from xml.sax.saxutils import escape

TLS = os.path.join(os.path.dirname(os.path.abspath(__file__)), "tls")


def factory_config(profiles=False):
    c = {"P237": "fm.grandstream.com/gs", "P4503": "https://acs.gdms.cloud", "P1409": "1", "P763": "0", "P85": "4"}
    dial = "{ x+ | \\+x+ | *x+ | *xx*x+ }"
    for keys in ("271 47 48 35 31 109 52 130 20501 29 4200 57 58 59 60 61 62 46 98 37 50 228 4416 133 132 183 824 "
                 "854 247 249",
                 "401 747 748 735 731 813 730 830 20502 729 4201 757 758 759 760 761 762 814 815 737 750 710 4417 831 "
                 "832 443 825 864 248 283"):
        vals = ["0", "", "", "", "1", "1", "0", "0", "1", "0", dial, "0", "8", "4", "18", "2", "97", "123", "9", "2",
                "0", "0", "1", "1", "1", "0", "0", "0", "0", "6"]
        c.update(zip(["P" + k for k in keys.split()], vals))
    if profiles:                # HT81x V2: the accounts are on the 8 phone ports, not in the profiles
        del c["P35"], c["P735"]
        for p in range(8):
            c.update({"P%d" % (4060 + p): "", "P%d" % (4150 + p): "0", "P%d" % (4595 + p): "0"})
    return c


class FakeGs:
    def __init__(self, password="secret", product="HT802V2"):
        self.password, self.product = password, product
        self.cfg = factory_config()
        self.cookie = self.token = None
        self.wrong = self.logins = self.saves = self.restarts = self.count = 0
        self.older = False          # True: the older web page (no JSON)
        self.ignore = set()         # settings it says it saved but doesn't
        self.down_until = 0
        gs = self

        class H(BaseHTTPRequestHandler):
            def log_message(self, *a):
                pass

            def _send(self, code, text, ctype="text/html", extra=()):
                data = text.encode()
                self.send_response(code)
                self.send_header("Content-Type", ctype)
                self.send_header("Content-Length", str(len(data)))
                self.send_header("Connection", "close")
                for k, v in extra:
                    self.send_header(k, v)
                self.end_headers()
                self.wfile.write(data)

            def _json(self, ok, body, extra=()):
                import json
                self._send(200, json.dumps({"response": "success" if ok else "error", "body": body}),
                           "application/json", extra)

            def _down(self):
                if time.time() < gs.down_until:
                    self.close_connection = True
                    self.connection.close()
                    return True
                return False

            def _session(self, token):
                return (gs.token and token == gs.token and
                        ("session_id=%s" % gs.cookie) in (self.headers.get("Cookie") or "").split("; "))

            def do_GET(self):
                if self._down():
                    return
                if self.server is gs.http:
                    return self._send(301, "", extra=[("Location", "https://127.0.0.1/")])
                path, _, query = self.path.partition("?")
                if path == "/":
                    return self._send(200, '<form action="/cgi-bin/dologin"><input name="gnkey"></form>' if gs.older
                                      else "<html><div id=app></div></html>")
                if path == "/cgi-bin/download_cfg_xml":
                    if not self._session(urllib.parse.parse_qs(query).get("session_token", [""])[0]):
                        return self._json(False, {"reason": "invalid session"})
                    rows = "".join("    <%s>%s</%s>\n" % (k, escape(v), k) if v or gs.count % 2 else "    <%s/>\n" % k
                                   for k, v in gs.cfg.items())
                    return self._send(200, '<?xml version="1.0" encoding="UTF-8"?>\n<gs_provision version="1">\n  '
                                           '<mac>ec74d7000001</mac>\n  <config version="1">\n%s  </config>\n'
                                           '</gs_provision>\n' % rows, "application/octet-stream")
                return self._send(404, "no")

            def do_POST(self):
                body = self.rfile.read(int(self.headers.get("Content-Length") or 0)).decode()
                if self._down():
                    return
                form = dict(urllib.parse.parse_qsl(body, keep_blank_values=True))
                if gs.older:
                    return self._send(200, "<html>older page</html>")
                if self.server is gs.http:
                    return self._send(301, "", extra=[("Location", "https://127.0.0.1/")])
                cmd = self.path.rsplit("/", 1)[-1]
                if cmd == "dologin":
                    gs.logins += 1
                    if gs.wrong >= 5:
                        return self._json(False, "locked")
                    if form.get("username") != "admin" or \
                            form.get("P2") != base64.b64encode(gs.password.encode()).decode():
                        gs.wrong += 1
                        return self._json(False, "remain%d" % (5 - gs.wrong))
                    gs.wrong = 0
                    gs.count += 1
                    gs.cookie, gs.token = "c%d" % gs.count, "t%dabc" % gs.count
                    return self._json(True, {"session_token": gs.token, "role": "admin", "default_auth": "false"},
                                      extra=[("Set-Cookie", "session_id=%s;" % gs.cookie)])
                if not self._session(form.pop("session_token", "")):
                    return self._json(False, {"reason": "invalid session"})
                if cmd == "api.values.get":
                    status = {"P89": gs.product, "P68": "1.0.15.7", "P67": "EC:74:D7:00:00:01",
                              "P199": "21:06:47 up 2 days,  3:04", "P4901": "On Hook", "P4902": "On Hook"}
                    return self._json(True, {k: status.get(k, gs.cfg.get(k, "")) for k in form["request"].split(":")})
                if cmd == "api.values.post":
                    if form.pop("apply", "") != "1":
                        return self._json(False, {})
                    gs.cfg.update({k: v for k, v in form.items() if k not in gs.ignore})
                    gs.saves += 1
                    gs.token += "x"
                    return self._json(True, {"reason": "no error", "token": gs.token})
                if cmd == "rs":
                    gs.restarts += 1
                    self._json(True, {"reason": "no error"})
                    gs.token = None
                    gs.down_until = time.time() + 2
                    return None
                return self._send(404, "no")

        self.http = ThreadingHTTPServer(("127.0.0.1", 0), H)
        self.https = ThreadingHTTPServer(("127.0.0.1", 0), H)
        ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        ctx.load_cert_chain(os.path.join(TLS, "self.crt"), os.path.join(TLS, "self.key"))
        self.https.socket = ctx.wrap_socket(self.https.socket, server_side=True)
        self.http_port, self.https_port = self.http.server_address[1], self.https.server_address[1]
        self.sip_port = self.http_port      # UDP: nobody there
        for s in (self.http, self.https):
            threading.Thread(target=s.serve_forever, daemon=True).start()

    def close(self):
        for s in (self.http, self.https):
            s.shutdown()
            s.server_close()
