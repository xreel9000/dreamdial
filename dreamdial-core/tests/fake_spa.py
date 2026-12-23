# SPDX-License-Identifier: MPL-2.0
"""fake_spa.py - a pretend Cisco SPA112 phone adapter on 127.0.0.1, for test_gui.py.

What DreamDial's adapter setup uses of the real box (seen on the user's SPA112,
firmware 1.3.2):
- SIP OPTIONS on UDP: answers with "Server: Cisco/SPA112-..."
- POST /login.cgi with the login page's md5 password hash; after a good one,
  /admin/... pages are served to this address (before: the login page)
- GET /admin/config.xml (flat profile, <Name ua="na">value</Name>) and
  /admin/status.xml
- GET /admin/resync?URL: fetches URL (a flat profile), applies it, and
  "restarts" (uptime back to 0, logged out again)
"""
import hashlib
import html
import re
import socket
import threading
import time
import urllib.parse
import urllib.request
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

LOGIN_PAGE = "<html><head><title>Login Page</title></head><body>log in</body></html>"


def login_hash(pw):
    b = pw + (("0%d" % len(pw)) if len(pw) < 10 else str(len(pw)))
    return hashlib.md5("".join(b[i % len(b)] for i in range(64)).encode()).hexdigest()


def factory_config():
    c = {"Line_Enable_1_": "Yes", "Line_Enable_2_": "Yes", "Provision_Enable": "Yes",
         "Profile_Rule": "/spa$PSN.cfg", "FXS_Port_Input_Gain": "-3", "FXS_Port_Output_Gain": "-3",
         "FXS_Port_Impedance": "600", "RTP_Packet_Size": "0.030"}
    for n in (1, 2):
        c.update({
            "Modem_Line_%d_" % n: "No", "Echo_Canc_Enable_%d_" % n: "Yes", "Silence_Supp_Enable_%d_" % n: "No",
            "Preferred_Codec_%d_" % n: "G711u", "Use_Pref_Codec_Only_%d_" % n: "No",
            "FAX_Enable_T38_%d_" % n: "No", "FAX_Passthru_Method_%d_" % n: "NSE",
            "FAX_CNG_Detect_Enable_%d_" % n: "Yes", "FAX_V21_Detect_Enable_%d_" % n: "Yes",
            "Network_Jitter_Level_%d_" % n: "high", "Jitter_Buffer_Adjustment_%d_" % n: "up and down",
            "Proxy_%d_" % n: "", "Register_%d_" % n: "Yes", "User_ID_%d_" % n: "",
            "Make_Call_Without_Reg_%d_" % n: "No", "Ans_Call_Without_Reg_%d_" % n: "No",
            "Dial_Plan_%d_" % n: "(*xx|[3469]11|0|00|[2-9]xxxxxx|1xxx[2-9]xxxxxxS0|xxxxxxxxxxxx.)"})
    return c


class FakeSpa:
    def __init__(self, user="admin", password="secret", agent="Cisco/SPA112-1.3.2(014)"):
        self.user, self.password, self.agent = user, password, agent
        self.cfg = factory_config()
        self.logged_in = False
        self.booted = time.time() - (2 * 86400 + 3600)
        self.resyncs = 0
        self.fetch_ok = True        # False: never fetch (a firewall on the PC)
        self.in_url = False         # an ATA 192 without the login page: ...&xuser=..&xpassword=..
        self.lock = threading.Lock()
        spa = self

        class H(BaseHTTPRequestHandler):
            def log_message(self, *a):
                pass

            def _send(self, code, text, ctype="text/html", extra=()):
                data = text.encode("latin1")
                self.send_response(code)
                self.send_header("Content-Type", ctype)
                self.send_header("Content-Length", str(len(data)))
                for k, v in extra:
                    self.send_header(k, v)
                self.end_headers()
                self.wfile.write(data)

            def do_POST(self):
                n = int(self.headers.get("Content-Length") or 0)
                form = urllib.parse.parse_qs(self.rfile.read(n).decode())
                if self.path != "/login.cgi" or spa.in_url:
                    return self._send(404, "no")
                good = (form.get("user", [""])[0] == spa.user and
                        form.get("pwd", [""])[0] == login_hash(spa.password) and form.get("enc") == ["1"])
                with spa.lock:
                    spa.logged_in = good
                if good:        # the real box answers with a redirect to its start page
                    return self._send(302, "", extra=[("Location", "/Status_Router.asp")])
                return self._send(200, LOGIN_PAGE)

            def do_GET(self):
                url, asked = self.path, False
                if spa.in_url:
                    url, _, who = url.partition("&xuser=")
                    asked = who == "%s&xpassword=%s" % (spa.user, urllib.parse.quote(spa.password, safe=""))
                    if not asked:
                        return self._send(401, "no")
                path, _, query = url.partition("?")
                if path == "/Status_Router.asp":
                    return self._send(200, "<html><title>Router Status</title></html>")
                with spa.lock:
                    logged = spa.logged_in or asked
                if not path.startswith("/admin/"):
                    return self._send(404, "no")
                if not logged:
                    return self._send(200, LOGIN_PAGE)
                if path == "/admin/config.xml":
                    with spa.lock:
                        rows = "".join('<%s ua="na">%s</%s>\n' % (k, html.escape(v, quote=False), k) if v or not spa.in_url
                                       else '<%s ua="na"/>\n' % k
                                       for k, v in spa.cfg.items())
                    return self._send(200, "<flat-profile>\n" + rows + "</flat-profile>\n", "text/xml")
                if path == "/admin/status.xml":
                    up = int(time.time() - spa.booted)
                    d, r = divmod(up, 86400)
                    return self._send(200, "<flat-status>\n<Software_Version>1.3.2(014)</Software_Version>\n"
                                           "<MAC_Address>34:DB:FD:00:00:01</MAC_Address>\n"
                                           "<Elapsed_Time>%d days and %02d:%02d:%02d</Elapsed_Time>\n"
                                           "<Hook_State_1_>On</Hook_State_1_>\n</flat-status>\n"
                                      % (d, r // 3600, r // 60 % 60, r % 60), "text/xml")
                if path == "/admin/resync":
                    threading.Thread(target=spa._resync, args=(urllib.parse.unquote(query),), daemon=True).start()
                    return self._send(200, "<html>ok</html>")
                return self._send(404, "no")

        self.http = ThreadingHTTPServer(("127.0.0.1", 0), H)
        self.http_port = self.http.server_address[1]
        threading.Thread(target=self.http.serve_forever, daemon=True).start()
        self.sip = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.sip.bind(("127.0.0.1", 0))
        self.sip_port = self.sip.getsockname()[1]
        threading.Thread(target=self._sip_loop, daemon=True).start()

    def _sip_loop(self):
        while True:
            try:
                data, addr = self.sip.recvfrom(4096)
            except OSError:
                return
            text = data.decode("latin1")
            if not text.startswith("OPTIONS "):
                continue
            hdr = {k: v for k, v in re.findall(r"^(Via|From|To|Call-ID|CSeq):\s*(.*?)\r$", text, re.M)}
            reply = ("SIP/2.0 200 OK\r\nVia: %s\r\nFrom: %s\r\nTo: %s;tag=fake\r\nCall-ID: %s\r\nCSeq: %s\r\n"
                     "Server: %s\r\nContent-Length: 0\r\n\r\n"
                     % (hdr.get("Via", ""), hdr.get("From", ""), hdr.get("To", ""), hdr.get("Call-ID", ""),
                        hdr.get("CSeq", ""), self.agent))
            self.sip.sendto(reply.encode(), addr)

    def _resync(self, url):
        if not self.fetch_ok:
            return
        time.sleep(0.2)
        xml = urllib.request.urlopen(url, timeout=5).read().decode("latin1")
        new = {k: html.unescape(v) for k, v in re.findall(r"<(\w[\w-]*)\s+ua=\"[^\"]*\">([^<]*)</\1>", xml)}
        with self.lock:
            self.cfg.update(new)
            self.resyncs += 1
            self.logged_in = False      # it restarts
            self.booted = time.time()

    def close(self):
        self.http.shutdown()
        self.http.server_close()
        self.sip.close()
