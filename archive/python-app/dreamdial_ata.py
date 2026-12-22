# SPDX-License-Identifier: MPL-2.0
"""DreamDial: phone adapter (ATA) helpers for the GUI.

Calls through an adapter are plain SIP + RTP (src/hw/sipline.py), so any SIP adapter works once it
sends its calls to this PC. Only the automatic setup is per model: the Cisco/Linksys "Sipura"
family (SPA112/SPA122) is the first profile (parameter names from src/hw/ataprov.py).

- find(): ask every address on the home network "who are you" (SIP OPTIONS) and list the answers
- Spa: log in, read the settings and status, set it up for the Dreamcast, undo
Safety: an adapter registered with a phone company (or managed remotely by one) is never changed.
"""
import hashlib, html, http.server, ipaddress, os, re, socket, sys, threading, time, urllib.parse, urllib.request, uuid

HW = os.path.join(os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", ".."), "src", "hw")
sys.path.insert(0, HW)
import ataprov  # noqa: E402  (spa_params, spa_xml, check, local_ip_towards)

SIP_PORT = 5060
# Server / User-Agent header -> automatic setup profile
KNOWN = [(re.compile(r"\b(?:Cisco|Linksys)/(SPA1[12]2)\b", re.I), "spa")]
MODEL_PORTS = {"Cisco SPA112": 2, "Cisco SPA122": 2}     # phone ports, before we can read its settings
MAX_PORTS = 16
IMPEDANCES = ("600", "900", "600+2.16uF", "900+2.16uF", "270+750||150nF", "220+820||120nF",
              "220+820||115nF", "370+620||310nF")
GAINS = (0, -3, -6, -9, -12)


class AtaError(Exception):
    """Something to show the player as is."""


def lan_ip(towards="192.0.2.1"):
    """This PC's address on the home network (no packet is sent)."""
    return ataprov.local_ip_towards(towards)


def profile_of(agent):
    for rx, prof in KNOWN:
        m = rx.search(agent or "")
        if m:
            return prof, "Cisco " + m.group(1).upper()
    return None, None


def _options(me, port, host, cid):
    return (f"OPTIONS sip:{host} SIP/2.0\r\nVia: SIP/2.0/UDP {me}:{port};branch=z9hG4bK{cid[:12]};rport\r\n"
            f"Max-Forwards: 70\r\nFrom: <sip:dreamdial@{me}>;tag={cid[:8]}\r\nTo: <sip:{host}>\r\n"
            f"Call-ID: {cid}@{me}\r\nCSeq: 1 OPTIONS\r\nUser-Agent: DreamDial\r\nContent-Length: 0\r\n\r\n").encode()


def find(hosts=None, timeout=2.5, user="admin", password="admin"):
    """[{host, agent, model, profile}] of everything that answered a SIP OPTIONS on port 5060.
    hosts=None: every address of this PC's /24 (home networks), except this PC."""
    me = lan_ip(hosts[0] if hosts else "192.0.2.1")
    if hosts is None:
        net = ipaddress.ip_network(me + "/24", strict=False)
        hosts = [str(h) for h in net.hosts() if str(h) != me]
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        s.bind((me, 0))
        port = s.getsockname()[1]
        for h in hosts:
            try:
                s.sendto(_options(me, port, h, uuid.uuid4().hex), (h, SIP_PORT))
            except OSError:
                pass
        found, end = {}, time.monotonic() + timeout
        while True:
            left = end - time.monotonic()
            if left <= 0:
                break
            s.settimeout(left)
            try:
                data, addr = s.recvfrom(4096)
            except (socket.timeout, OSError):
                break
            text = data.decode("latin1", "replace")
            if not text.startswith("SIP/2.0") or addr[0] in found:
                continue
            m = re.search(r"^(?:Server|User-Agent):\s*(.+?)\s*$", text, re.M | re.I)
            agent = m.group(1) if m else ""
            prof, model = profile_of(agent)
            found[addr[0]] = {"host": addr[0], "agent": agent, "model": model or agent or "SIP device",
                              "profile": prof, "ports": MODEL_PORTS.get(model)}
    finally:
        s.close()
    for d in found.values():                      # known models: ask the adapter itself how many ports
        if d["profile"] == "spa":
            try:
                d["ports"] = ports_in(Spa(d["host"], user, password).config()[1]) or d["ports"]
            except (OSError, AtaError):
                pass                              # locked with another password: the model table will do
    return sorted(found.values(), key=lambda d: ipaddress.ip_address(d["host"]))


def ports_in(cfg_or_xml):
    """How many phone ports a Sipura-style profile has (Line_Enable_1_, _2_, ...); None if unknown."""
    keys = cfg_or_xml if isinstance(cfg_or_xml, dict) else dict.fromkeys(re.findall(r"<(\w+)", cfg_or_xml))
    ns = [int(m.group(1)) for k in keys for m in [re.match(r"Line_Enable_(\d+)_$", k)] if m]
    return min(max(ns), MAX_PORTS) if ns else None


def parse_uptime(text):
    """'3 days and 22:44:37' / '22:44:37' -> seconds (None if unknown)."""
    m = re.search(r"(?:(\d+)\s*days?\D+)?(\d+):(\d\d):(\d\d)", text or "")
    if not m:
        return None
    d, h, mi, se = (int(x or 0) for x in m.groups())
    return ((d * 24 + h) * 60 + mi) * 60 + se


def wanted(port, server_ip, gain_db, impedance):
    p = ataprov.spa_params(ataprov.LineIntent(line=port, server_ip=server_ip))
    p["FXS_Port_Output_Gain"] = "%g" % gain_db          # to the Dreamcast; input stays 0
    p["FXS_Port_Impedance"] = impedance
    return p


class Spa:
    """One Sipura-family adapter (SPA112/SPA122)."""

    def __init__(self, host, user="admin", password="admin"):
        self.host, self.user, self.password = host, user, password
        self.opener = urllib.request.build_opener()

    def _get(self, path, timeout=10):
        return self.opener.open("http://%s%s" % (self.host, path), timeout=timeout).read().decode("latin1")

    def login(self):
        pw = self.password
        b = pw + (("0%d" % len(pw)) if len(pw) < 10 else str(len(pw)))      # the login page's en_value()
        enc = hashlib.md5("".join(b[i % len(b)] for i in range(64)).encode()).hexdigest() if pw else ""
        data = urllib.parse.urlencode(dict(submit_button="login", keep_name="0", enc="1",
                                           user=self.user, pwd=enc)).encode()
        t = self.opener.open("http://%s/login.cgi" % self.host, data, timeout=10).read().decode("latin1")
        if "<title>Login Page" in t:
            raise AtaError("The adapter refused the user name or password.")

    def _admin(self, path, marker):
        t = self._get(path)
        if marker not in t:                       # login page: log in, then read again
            self.login()
            t = self._get(path)
            if marker not in t:
                raise AtaError("The adapter didn't send its settings (is it a %s?)." % "Cisco SPA112/SPA122")
        return t

    def config(self):
        t = self._admin("/admin/config.xml", "<flat-profile>")
        return t, {k: html.unescape(v) for k, v in re.findall(r"<(\w[\w-]*)\s+ua=\"[^\"]*\">([^<]*)</\1>", t)}

    def status(self):
        t = self._admin("/admin/status.xml", "Elapsed_Time")
        return dict(re.findall(r"<(\w+)[^>]*>([^<]*)(?=<)", t))   # (?=<): don't eat the next tag

    def uptime(self):
        try:
            return parse_uptime(self.status().get("Elapsed_Time"))
        except (OSError, AtaError):
            return None

    # ----- safety -----
    @staticmethod
    def provider_use(cfg, server_ip):
        """Why this adapter belongs to a phone company, or None. Any registered port counts: the
        volume / line type / packet size are shared by both ports on this family."""
        for n in (1, 2):
            if (cfg.get("Register_%d_" % n, "").lower() == "yes" and cfg.get("User_ID_%d_" % n)
                    and cfg.get("Proxy_%d_" % n) and cfg.get("Proxy_%d_" % n).split(":")[0] != server_ip):
                return "Phone %d is signed in to a phone service (%s)." % (n, cfg.get("Proxy_%d_" % n))
        rule = cfg.get("Profile_Rule", "")
        if cfg.get("Provision_Enable", "").lower() == "yes" and re.match(r"\s*(\[.*\])?\s*(https?|tftp)://", rule, re.I):
            return "Its settings are managed remotely (%s)." % rule.split("?")[0][:60]
        return None

    def report(self, port, server_ip, gain_db, impedance):
        """Everything the Phone adapter tab shows."""
        self.login()                              # config.xml reads without one: check the password here
        _, cfg = self.config()
        want = wanted(port, server_ip, gain_db, impedance)
        bad = ataprov.check(want, cfg)
        st = {}
        try:
            st = self.status()
        except (OSError, AtaError):
            pass
        return {"host": self.host, "firmware": st.get("Software_Version", ""), "mac": st.get("MAC_Address", ""),
                "uptime": parse_uptime(st.get("Elapsed_Time")), "total": len(want), "bad": [k for k, _, _ in bad],
                "provider": self.provider_use(cfg, server_ip), "ports": ports_in(cfg),
                "factory_password": self.user == "admin" and self.password == "admin",
                "hook": st.get("Hook_State_%d_" % port, "")}

    # ----- changes -----
    def _resync(self, params, server_ip):
        """Hand the adapter a profile to load (it fetches it from a one-shot web server on this PC)."""
        body = ataprov.spa_xml(params).encode()
        path = "/dreamdial-%s.xml" % uuid.uuid4().hex[:8]
        fetched = threading.Event()

        class H(http.server.BaseHTTPRequestHandler):
            def do_GET(self):
                if self.path.split("?")[0] != path:
                    self.send_error(404)
                    return
                self.send_response(200)
                self.send_header("Content-Type", "text/xml")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)
                fetched.set()

            def log_message(self, *a):
                pass

        srv = http.server.HTTPServer((server_ip, 0), H)
        threading.Thread(target=srv.serve_forever, daemon=True).start()
        try:
            self._admin("/admin/config.xml", "<flat-profile>")      # make sure we're logged in
            self._get("/admin/resync?http://%s:%d%s" % (server_ip, srv.server_address[1], path), timeout=15)
            if not fetched.wait(30):
                raise AtaError("The adapter never picked up the new settings. A firewall on this PC may be "
                               "blocking it. Nothing was changed.")
            time.sleep(1)
        finally:
            srv.shutdown()
            srv.server_close()
        for _ in range(20):                       # applying can make it restart: wait until it answers
            time.sleep(3)
            try:
                _, cfg = self.config()
                return ataprov.check(params, cfg)
            except (OSError, AtaError):
                pass
        raise AtaError("The adapter didn't answer again within a minute. Check its lights, then press Check settings.")

    def setup(self, port, server_ip, gain_db, impedance, backup_dir):
        """Back up, refuse phone-company adapters, send the profile, read back.
        -> {"total", "bad", "uptime_before"}"""
        self.login()
        before, cfg = self.config()
        why = self.provider_use(cfg, server_ip)
        if why:
            raise AtaError("DreamDial won't change this adapter: it is in use by a phone company. " + why)
        mac = re.sub(r"\W", "", self.status().get("MAC_Address", "") or self.host).lower()
        os.makedirs(backup_dir, exist_ok=True)
        first = os.path.join(backup_dir, "%s-original.xml" % mac)
        if not os.path.exists(first):             # the state before DreamDial ever touched it = Undo target
            with open(first, "w") as f:
                f.write(before)
        with open(os.path.join(backup_dir, "%s-last.xml" % mac), "w") as f:
            f.write(before)
        up = self.uptime()
        want = wanted(port, server_ip, gain_db, impedance)
        bad = self._resync(want, server_ip)
        return {"total": len(want), "bad": [k for k, _, _ in bad], "uptime_before": up}

    def undo(self, server_ip, backup_dir):
        """Put back the values DreamDial changes (any port), from the first backup."""
        mac = re.sub(r"\W", "", self.status().get("MAC_Address", "") or self.host).lower()
        first = os.path.join(backup_dir, "%s-original.xml" % mac)
        if not os.path.exists(first):
            raise AtaError("There's no saved copy of this adapter's old settings.")
        old = {k: html.unescape(v) for k, v in
               re.findall(r"<(\w[\w-]*)\s+ua=\"[^\"]*\">([^<]*)</\1>", open(first, encoding="latin1").read())}
        keys = set()
        for n in range(1, (ports_in(old) or 2) + 1):
            keys |= set(wanted(n, server_ip, 0, "600"))
        params = {k: old[k] for k in sorted(keys) if k in old}
        bad = self._resync(params, server_ip)
        return {"total": len(params), "bad": [k for k, _, _ in bad], "uptime_before": None}


def manual_steps(server_ip, gain_db, impedance):
    """Written steps for adapters DreamDial can't set up itself (plain words + the usual menu names).
    No port number: we can't know how this model numbers them; calls work from any port."""
    return [
        "Open the adapter's web page (type its address in a browser) and log in as the administrator.",
        "Find the settings of the phone port the Dreamcast is plugged into (often called Line, Phone, Tel or "
        "FXS, with the number printed next to the port): turn off sign-in/registration, and set the proxy or "
        "SIP server to %s, port 5060. Allow calls without registration." % server_ip,
        "Dial plan for that port: accept any digits, e.g. (xx.) or x.T",
        "Audio: G.711 µ-law (PCMU) only. Turn off echo cancelling, silence suppression / VAD, comfort noise, "
        "and fax detection, T.38 and fax pass-through. If there's a 'modem line' or 'modem mode' option, turn it on.",
        "Jitter buffer: fixed and large (or 'very high'), not adaptive. RTP packet size 20 ms.",
        "Volume to the phone (output gain): %g dB is a good start. Line impedance: %s." % (gain_db, impedance),
        "Save, then restart the adapter.",
    ]
