# SPDX-License-Identifier: MPL-2.0
"""fake_obi.py - a pretend Obihai OBi202 on 127.0.0.1, for test_gui.py.

Not checked against a real one: it follows what src/modem/ata_obi.c says about
its web page, with the strict parts on purpose:
- every page needs a Digest login
- a change is a list encoded twice, addressed by hash; the reply never says
  whether it took; a value it can't have is dropped
- "default" puts a setting back; "current" only shows once a setting differs
- no SIP answer (no phone service set up yet)
"""
import hashlib
import re
import threading
import time
import urllib.parse
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from xml.sax.saxutils import quoteattr

LINES = ["600", "900", "270+(750||150 nF)", "220+(820||120 nF)", "370+(620||310 nF)", "600+2.16 uF"]
TRUNKS = ["SP1 Service", "SP2 Service", "OBiTALK Service"]


def factory():
    """[page, object, name, default, choices or None, writable]"""
    s = [["DI_S_", "WAN Status", "MACAddress", " ", None, 0],
         ["DI_S_", "Product Information", "ModelName", "OBi100", None, 0],
         ["DI_S_", "Product Information", "MACAddress", " ", None, 0],
         ["DI_S_", "Product Information", "SoftwareVersion", " ", None, 0],
         ["DI_S_", "Product Information", "UpTime", " ", None, 0],
         ["DM_S_", "Auto Firmware Update", "Method", "Disabled", ["Disabled", "System Start"], 1],
         ["DM_S_", "ITSP Provisioning", "Method", "System Start", ["Disabled", "System Start"], 1],
         ["DM_S_", "ITSP Provisioning", "ConfigURL", "tftp://$DHCPOPT66/$DM.xml", None, 1]]
    s += [["DM_MISC_", "Web Server", "Port", "80", None, 1], ["DM_MISC_", "Web Server", "AdminPassword", "admin", None, 1],
          ["DM_MISC_", "Web Server", "AccessFromWAN", "false", "bool", 1]]
    for n in range(1, 5):
        p = "VS_1_VP_%d_" % n
        s += [[p, "General", "SignalingProtocol", "SIP", ["SIP", "Google Voice"], 1],
              [p, "General", "DigitMap", "(1xxxxxxxxxx|<1>[2-9]xxxxxxxxx|011xx.|xx.)", None, 1]]
        s += [[p + "SIP_", "SIP", k, v, c, 1] for k, v, c in (
            ("ProxyServer", "", None), ("ProxyServerPort", "5060", None),
            ("ProxyServerTransport", "UDP", ["UDP", "TCP", "TLS"]), ("OutboundProxy", "", None))]
        s += [["VS_1_VP_1_L_%d_" % n, "SP%d Service" % n, k, v, c, 1] for k, v, c in (
            ("Enable", "true", "bool"), ("X_ServProvProfile", "A", list("ABCD")), ("X_CodecProfile", "A", ["A", "B"]),
            ("X_RegisterEnable", "true", "bool"), ("X_NoRegNoCall", "false", "bool"), ("AuthUserName", "", None),
            ("AuthPassword", "", None))]
    for k, name in enumerate(("G711U", "G711A", "G729", "iLBC", "telephone-event")):
        o = name + " Codec"
        s += [["VS_1_CODEC_1_", o, "Codec", name, None, 0], ["VS_1_CODEC_1_", o, "BitRate", "64000", None, 0],
              ["VS_1_CODEC_1_", o, "Enable", "false" if name == "iLBC" else "true", "bool", 1]]
        if k < 4:
            s += [["VS_1_CODEC_1_", o, "SilenceSuppression", "false", "bool", 1],
                  ["VS_1_CODEC_1_", o, "PacketizationPeriod", "20", None, 1],
                  ["VS_1_CODEC_1_", o, "Priority", str(k + 1), None, 1]]
    s.append(["VS_1_CODEC_1_", "Codec Settings", "T38Enable", "true", "bool", 1])
    for n in (1, 2):
        p = "VS_1_X_FXS_%d_" % n
        s += [[p, "PHONE Port", "PrimaryLine", "SP%d Service" % n, TRUNKS, 1],
              [p, "Port Settings", "Impedance", "600", LINES, 1],
              [p, "Port Settings", "ChannelTxGain", "0", None, 1], [p, "Port Settings", "ChannelRxGain", "0", None, 1]]
        s.append(["PI_FXS_%d_Stats" % n, "Port Status", "State", " ", None, 0])
    return s


class FakeObi:
    def __init__(self, password="secret", model="OBi202"):
        self.password = password
        self.settings = factory()
        self.hash = {(p, o, n): "%08x" % (0x324f6700 + i) for i, (p, o, n, *_) in enumerate(self.settings)}
        self.cur = {}
        for n, v in (("ModelName", model), ("MACAddress", "9CADEF000001"), ("SoftwareVersion", "3.2.2 (Build: 8680EX)"),
                     ("UpTime", " 2 Days 3:04:05    (4)")):
            self.cur["DI_S_", "Product Information", n] = v
        self.cur["DI_S_", "WAN Status", "MACAddress"] = "9CADEF000001"
        for n in (1, 2):
            self.cur["PI_FXS_%d_Stats" % n, "Port Status", "State"] = "On Hook"
        self.menu = [s[0] for s in self.settings if s[0] != "DM_S_"]      # served, but not listed
        self.gone = set()           # pages it doesn't have
        self.ignore = set()         # names it drops without a word
        self.cable = True           # the PC is on its LAN jack
        self.open = True            # as it started up; AccessFromWAN counts after a restart
        self.wrong = self.saves = self.restarts = 0
        self.down_until = 0
        obi = self

        class H(BaseHTTPRequestHandler):
            def log_message(self, *a):
                pass

            def _send(self, code, text, extra=()):
                data = text.encode()
                self.send_response(code)
                self.send_header("Content-Type", "text/xml")
                self.send_header("Content-Length", str(len(data)))
                self.send_header("Connection", "close")
                for k, v in extra:
                    self.send_header(k, v)
                self.end_headers()
                self.wfile.write(data)

            def _ok(self):
                if time.time() < obi.down_until or not (obi.cable or obi.open):
                    self.close_connection = True
                    self.connection.close()
                    return False
                a = dict(re.findall(r'(\w+)="?([^",]*)"?', self.headers.get("Authorization") or ""))
                md5 = lambda t: hashlib.md5(t.encode()).hexdigest()
                if a:
                    good = md5(":".join((md5("admin:obi:" + obi.password), "n0nce", a.get("nc", ""),
                                         a.get("cnonce", ""), "auth", md5(self.command + ":" + self.path))))
                    if a.get("username") == "admin" and a.get("uri") == self.path and a.get("response") == good:
                        return True
                    obi.wrong += 1
                self._send(401, "no", [("WWW-Authenticate", 'Digest realm="obi", qop="auth", nonce="n0nce"')])
                return False

            def do_GET(self):
                if not self._ok():
                    return None
                if self.path == "/menu.htm":
                    return self._send(200, "".join("<a onclick=\"e('%s.xml')\">x</a>" % p
                                                   for p in dict.fromkeys(obi.menu)))
                if self.path == "/rebootgetconfig.htm":
                    obi.restarts += 1
                    obi.open = obi.get("DM_MISC_", "AccessFromWAN") == "true"
                    obi.down_until = time.time() + 2
                    self.close_connection = True        # hangs up in the middle of its answer
                    return self.connection.close()
                page = self.path[1:].replace(".xml", "")
                if page in obi.gone or not any(s[0] == page for s in obi.settings):
                    return self._send(404, "no")
                return self._send(200, obi.xml(page))

            def do_POST(self):
                body = self.rfile.read(int(self.headers.get("Content-Length") or 0)).decode()
                if not self._ok():
                    return None
                inner = urllib.parse.parse_qs(body)["ParameterList"][0]
                for pair in inner.split("&"):
                    h, _, v = pair.partition("=")
                    obi.write(h, urllib.parse.unquote(v))
                obi.saves += 1
                return self._send(200, "<html>ok</html>")

        self.http = ThreadingHTTPServer(("127.0.0.1", 0), H)
        self.http_port = self.sip_port = self.http.server_address[1]    # UDP: nobody there
        threading.Thread(target=self.http.serve_forever, daemon=True).start()

    def write(self, h, v):
        for p, o, n, d, c, rw in self.settings:
            if self.hash[p, o, n] == h and rw and n not in self.ignore:
                if v == "default":
                    self.cur.pop((p, o, n), None)
                elif not c or v in (("true", "false") if c == "bool" else c):
                    self.cur[p, o, n] = v

    def get(self, page, name, obj=None):
        for p, o, n, d, c, rw in self.settings:
            if p == page and n == name and obj in (None, o):
                return self.cur.get((p, o, n), d)
        raise KeyError(name)

    def set(self, page, name, value):
        for p, o, n, *_ in self.settings:
            if p == page and n == name:
                self.cur[p, o, n] = value
                return
        raise KeyError(name)

    def xml(self, page):
        out, last = ['<?xml version="1.0" encoding="UTF-8"?>\n<model reboot_req="true" >\n'], None
        for p, o, n, d, c, rw in self.settings:
            if p != page:
                continue
            if o != last:
                out.append(('</object>\n' if last else "") + '<object name=%s access="readWrite" >\n<pagetitle >\n%s\n'
                           '</pagetitle>\n' % (quoteattr(o), p))
                last = o
            kind = "<boolean >\n</boolean>" if c == "bool" else "<string >\n%s</string>" % "".join(
                '<enumeration value=%s >\n</enumeration>\n' % quoteattr(x) for x in c or ())
            cur = " current=" + quoteattr(self.cur[p, o, n]) if (p, o, n) in self.cur else ""
            out.append('<parameter name="%s" access="%s" >\n<description >\nx > y\n</description>\n<syntax >\n%s\n'
                       '</syntax>\n<value hash="%s" type="input" default=%s%s >\n</value>\n</parameter>\n'
                       % (n, "readWrite" if rw else "readOnly", kind, self.hash[p, o, n], quoteattr(d), cur))
        return "".join(out) + "</object>\n</model>\n"

    def close(self):
        self.http.shutdown()
        self.http.server_close()
