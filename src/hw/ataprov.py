#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Configure a SIP ATA as a clean modem line for the softmodem, by provisioning instead of clicking.

Model-independent part: LineIntent says what the line must do (G.711u only, no echo canceller,
no fax switching, 0 dB gain, calls go to our SIP server without a provider, dialled digits sent
as-is). Model-specific part: a profile turns that intent into the ATA's own parameter names and
format. First profile: Cisco/Linksys "Sipura" family flat XML (SPA112/SPA122; the SPA2102, PAP2T and
SPA3102 use the same <flat-profile> format, names to be checked per model the same way: read
/admin/config.xml from the box).

How it works for the Sipura family (one-shot, nothing left pointing at this PC):
  1. serve the generated XML from a tiny HTTP server on this PC
  2. GET http://ATA/admin/resync?http://PC:PORT/file.xml  -> the ATA fetches and applies it
  3. read http://ATA/admin/config.xml back and check every value
Profile_Rule is not touched, so later periodic resyncs don't come back to this PC.

usage: python3 src/hw/ataprov.py [--ata 10.0.0.241] [--server-ip auto] [--line 1] [--dry-run]
       python3 src/hw/ataprov.py --check     (read back only, no change)
"""
import argparse, html, http.server, os, re, socket, sys, threading, time, urllib.parse, urllib.request
from dataclasses import dataclass
from xml.sax.saxutils import escape

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from captures import run_dir  # noqa: E402


@dataclass
class LineIntent:
    """what a modem line needs, independent of the ATA brand"""
    line: int = 1                   # FXS port
    server_ip: str = ""             # our SIP server (this PC)
    server_port: int = 5060
    gain_db: float = 0.0            # FXS input/output gain: 0 = don't touch the µ-law levels
    packet_ms: int = 20             # RTP packetisation
    modem_flag: bool = True         # the box's own "modem line" option, if it has one
    hotline: bool = False           # off-hook -> call our server at once; we play dial tone, collect digits


def spa_params(i: LineIntent):
    """Sipura-family flat-profile parameter names -> values (names read from SPA112 fw 1.3.2)"""
    n = f"_{i.line}_"
    proxy = i.server_ip if i.server_port == 5060 else f"{i.server_ip}:{i.server_port}"
    return {
        f"Modem_Line{n}": "Yes" if i.modem_flag else "No",
        f"Echo_Canc_Enable{n}": "No",
        f"Silence_Supp_Enable{n}": "No",
        f"Preferred_Codec{n}": "G711u",
        f"Use_Pref_Codec_Only{n}": "Yes",
        f"FAX_Enable_T38{n}": "No",
        f"FAX_Passthru_Method{n}": "None",
        f"FAX_CNG_Detect_Enable{n}": "No",
        f"FAX_V21_Detect_Enable{n}": "No",
        f"Network_Jitter_Level{n}": "very high",
        f"Jitter_Buffer_Adjustment{n}": "No",
        f"Proxy{n}": proxy,
        f"Register{n}": "No",
        f"Make_Call_Without_Reg{n}": "Yes",
        f"Ans_Call_Without_Reg{n}": "Yes",
        # hotline: the guide's "(P0 <:1000>)" = dial 1000 the moment the phone goes off-hook
        f"Dial_Plan{n}": "(P0 <:1000>)" if i.hotline else "(xx.)",
        # global on this model (both ports share them)
        "FXS_Port_Input_Gain": f"{i.gain_db:g}",
        "FXS_Port_Output_Gain": f"{i.gain_db:g}",
        "FXS_Port_Impedance": "600",    # factory value; 270+750||150nF made the Lenovo pick V.34 (2026-12-06)
        "RTP_Packet_Size": f"{i.packet_ms / 1000:.3f}",
    }


def spa_xml(params):
    rows = "\n".join(f'  <{k} ua="na">{escape(v)}</{k}>' for k, v in params.items())
    return f'<?xml version="1.0"?>\n<flat-profile>\n{rows}\n</flat-profile>\n'


def spa_login(ata, user="admin", pw="admin"):
    """Log in to the SPA web UI. The box then serves /admin/... to this address for a while; without it
    (e.g. after a reboot) /admin/config.xml returns the login page and every value reads as missing."""
    import hashlib
    b = pw + (f"0{len(pw)}" if len(pw) < 10 else str(len(pw)))          # the login page's en_value()
    enc = hashlib.md5("".join(b[i % len(b)] for i in range(64)).encode()).hexdigest()
    data = urllib.parse.urlencode(dict(submit_button="login", keep_name="0", enc="1", user=user, pwd=enc)).encode()
    urllib.request.urlopen(f"http://{ata}/login.cgi", data, timeout=10).read()


def spa_read_config(ata):
    """{name: value} from the ATA's /admin/config.xml"""
    t = urllib.request.urlopen(f"http://{ata}/admin/config.xml", timeout=15).read().decode("latin1")
    if "<flat-profile>" not in t:                    # login page: log in, then read again
        spa_login(ata)
        t = urllib.request.urlopen(f"http://{ata}/admin/config.xml", timeout=15).read().decode("latin1")
    return t, {k: html.unescape(v) for k, v in re.findall(r"<(\w[\w-]*)\s+ua=\"[^\"]*\">([^<]*)</\1>", t)}


def check(params, actual):
    """list of (name, wanted, actual) that don't match (case-insensitive, numbers compared as numbers)"""
    bad = []
    for k, want in params.items():
        got = actual.get(k)
        same = got is not None and got.strip().lower() == want.lower()
        if not same and got is not None:
            try: same = float(got) == float(want)
            except ValueError: pass
        if not same:
            bad.append((k, want, got))
    return bad


def local_ip_towards(host):
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        s.connect((host, 9)); return s.getsockname()[0]
    finally:
        s.close()


def serve_once(body: bytes, path: str, port: int):
    """HTTP server in a thread that serves `body` at `path`; returns (server, event set on fetch)"""
    fetched = threading.Event()

    class H(http.server.BaseHTTPRequestHandler):
        def do_GET(self):
            if self.path.split("?")[0] != path:
                self.send_error(404); return
            self.send_response(200)
            self.send_header("Content-Type", "text/xml")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
            print(f"  ATA {self.client_address[0]} fetched {self.path}")
            fetched.set()

        def log_message(self, *a): pass

    srv = http.server.HTTPServer(("0.0.0.0", port), H)
    threading.Thread(target=srv.serve_forever, daemon=True).start()
    return srv, fetched


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--ata", default="10.0.0.241")
    ap.add_argument("--server-ip", default="auto", help="our SIP server address (default: this PC's LAN IP)")
    ap.add_argument("--line", type=int, default=1)
    ap.add_argument("--port", type=int, default=8099, help="HTTP port the ATA fetches the profile from")
    ap.add_argument("--hotline", action="store_true",
                    help="call our server on off-hook (we do dial tone + digits, incl. pulse experiments)")
    ap.add_argument("--output-gain", type=float, default=None,
                    help="phone-port output gain in dB (ATA -> phone, our downstream); default = same as input (0)")
    ap.add_argument("--impedance", default=None,
                    help="FXS port impedance, exactly as the ATA lists it: 600 (default), 900, 600+2.16uF, "
                         "900+2.16uF, 270+750||150nF, 220+820||120nF, 220+820||115nF, 370+620||310nF")
    ap.add_argument("--dry-run", action="store_true", help="print the profile, change nothing")
    ap.add_argument("--check", action="store_true", help="only read the ATA back and compare")
    a = ap.parse_args()

    me = local_ip_towards(a.ata) if a.server_ip == "auto" else a.server_ip
    intent = LineIntent(line=a.line, server_ip=me, hotline=a.hotline)
    params = spa_params(intent)
    if a.output_gain is not None:
        params["FXS_Port_Output_Gain"] = f"{a.output_gain:g}"
    if a.impedance is not None:
        params["FXS_Port_Impedance"] = a.impedance
    xml = spa_xml(params)
    if a.dry_run:
        print(xml); return

    out = run_dir("ataprov")
    before, actual = spa_read_config(a.ata)
    open(os.path.join(out, "config-before.xml"), "w").write(before)
    bad = check(params, actual)
    print(f"ATA {a.ata}: {len(params) - len(bad)}/{len(params)} settings already as wanted")
    if a.check or not bad:
        for k, w, g in bad: print(f"  {k}: is {g!r}, want {w!r}")
        return
    open(os.path.join(out, "profile.xml"), "w").write(xml)

    path = f"/dreampi-{a.line}.xml"
    srv, fetched = serve_once(xml.encode(), path, a.port)
    url = f"http://{me}:{a.port}{path}"
    print(f"asking the ATA to load {url}")
    r = urllib.request.urlopen(f"http://{a.ata}/admin/resync?{url}", timeout=15)
    print(f"  resync request: HTTP {r.status}")
    if not fetched.wait(30):
        srv.shutdown()
        sys.exit("the ATA never fetched the profile (firewall on this PC? check port "
                 f"{a.port}/tcp is open) - nothing was changed")
    time.sleep(1)
    srv.shutdown()

    for attempt in range(20):           # applying may reboot the box: wait until it answers again
        time.sleep(3)
        try:
            after, actual = spa_read_config(a.ata); break
        except OSError:
            print("  waiting for the ATA...")
    else:
        sys.exit("the ATA didn't come back within a minute - check its lights, then run --check")
    open(os.path.join(out, "config-after.xml"), "w").write(after)
    bad = check(params, actual)
    print(f"read back: {len(params) - len(bad)}/{len(params)} settings correct  (files in {out})")
    for k, w, g in bad:
        print(f"  {k}: is {g!r}, want {w!r}")
    # 2026-12-05: the read-back shows the NEW values at once, but the SPA112 keeps using the old ones until it
    # restarts - and it restarts only after the phone port goes off-hook and back on-hook once (it then
    # reboots within ~10 s). A test call made before that runs on the old settings.
    print("NOTE: the ATA uses the new settings only after its restart, which it does after the phone on its port\n"
          "      is lifted and hung up once (or: build/applemodem -t 2 with the Apple modem on the port).\n"
          "      Check: ATA status page uptime (Elapsed_Time) back near 0.")
    sys.exit(1 if bad else 0)


if __name__ == "__main__":
    main()
