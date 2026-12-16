"""test_gui.py - dreamdial-gui end to end, against tests/fake_engine.c.

    python3 -I tests/test_gui.py build/dreamdial-gui build/fake_engine
    WINEPREFIX=... python3 -I tests/test_gui.py --wine build/win64/dreamdial-gui.exe build/win64/fake_engine.exe

Runs the real program with throw-away user folders, talks to it like the page
does (HTTP + /events) and checks: the token and Host checks, the settings file
(shared with dreamdial_gui.py), starting/stopping the engine and what the page
is told, engine crashes and errors, the not-yet-ported endpoints, and that
SIGTERM stops the engine before quitting."""
import http.client
import json
import os
import signal
import socket
import stat
import subprocess
import sys
import tempfile
import threading
import time

HERE = os.path.dirname(os.path.abspath(__file__))
DREAMDIAL = os.path.normpath(os.path.join(HERE, "..", "..", "dreamdial"))
sys.path.insert(0, HERE)
import fake_spa  # noqa: E402

checks = fails = 0


def check(cond, what):
    global checks, fails
    checks += 1
    if not cond:
        fails += 1
        print("FAILED:", what)


class Events:
    """An /events stream read like EventSource does."""

    def __init__(self, port, token):
        self.s = socket.create_connection(("127.0.0.1", port), timeout=10)
        self.s.sendall(("GET /events?t=%s HTTP/1.1\r\nHost: 127.0.0.1:%d\r\n\r\n" % (token, port)).encode())
        self.buf = b""
        self.events = []
        self.headers_done = False

    def _pump(self, timeout):
        self.s.settimeout(timeout)
        try:
            chunk = self.s.recv(65536)
        except socket.timeout:
            return
        if not chunk:
            raise EOFError("stream closed")
        self.buf += chunk
        if not self.headers_done and b"\r\n\r\n" in self.buf:
            head, self.buf = self.buf.split(b"\r\n\r\n", 1)
            assert b"text/event-stream" in head, head
            self.headers_done = True
        while self.headers_done and b"\n\n" in self.buf:
            block, self.buf = self.buf.split(b"\n\n", 1)
            for line in block.decode().split("\n"):
                if line.startswith("data: "):
                    self.events.append(json.loads(line[6:]))

    def wait(self, pred, timeout=5.0, what="event"):
        """The first unseen event matching pred (events before it are consumed)."""
        end = time.time() + timeout
        while True:
            while self.events:
                ev = self.events.pop(0)
                if pred(ev):
                    return ev
            left = end - time.time()
            if left <= 0:
                check(False, "timed out waiting for " + what)
                return None
            self._pump(min(left, 0.5))

    def state(self, name, timeout=5.0):
        return self.wait(lambda e: e.get("type") == "state" and e.get("state") == name, timeout, "state " + name)

    def close(self):
        self.s.close()


class Gui:
    def __init__(self, exe, fake, tmp, wine, spa=None):
        self.tmp, self.wine = tmp, wine
        self.env = dict(os.environ,
                        HOME=tmp,
                        XDG_CONFIG_HOME=os.path.join(tmp, "config"),
                        XDG_STATE_HOME=os.path.join(tmp, "state"),
                        XDG_DATA_HOME=os.path.join(tmp, "data"),
                        FAKE_ENGINE_ARGS=os.path.join(tmp, "engine-args.txt"),
                        FAKE_ENGINE_MODE_FILE=os.path.join(tmp, "engine-mode.txt"))
        self.env.pop("DREAMDIAL_CORE_EXTRA", None)
        if spa:             # the phone adapter tests talk to tests/fake_spa.py
            self.env["DREAMDIAL_TEST_ATA_HTTP_PORT"] = str(spa.http_port)
            self.env["DREAMDIAL_TEST_ATA_SIP_PORT"] = str(spa.sip_port)
        cmd = [exe, "--no-window", "--home", DREAMDIAL, "--core", fake]
        if wine:
            # Wine keeps its own %LOCALAPPDATA% (the test prefix's profile)
            self.env["FAKE_ENGINE_ARGS"] = "Z:" + self.env["FAKE_ENGINE_ARGS"].replace("/", "\\")
            self.env["FAKE_ENGINE_MODE_FILE"] = "Z:" + self.env["FAKE_ENGINE_MODE_FILE"].replace("/", "\\")
            cmd = ["wine"] + cmd
        self.proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, env=self.env, text=True)
        line = self.proc.stdout.readline().strip()
        assert line.startswith("DreamDial UI: http://127.0.0.1:"), line
        url = line.split()[-1]
        self.port = int(url.split(":")[2].split("/")[0])
        self.token = url.split("?t=")[1]

    def unix(self, path):
        return path[2:].replace("\\", "/") if self.wine and path.startswith("Z:") else path

    def mode(self, m):
        with open(self.unix(self.env["FAKE_ENGINE_MODE_FILE"]), "w") as f:
            f.write(m)

    def engine_args(self):
        with open(self.unix(self.env["FAKE_ENGINE_ARGS"])) as f:
            return f.read().split("\n")

    def request(self, method, path, body=None, token=True, host=None, headers=None, timeout=10):
        c = http.client.HTTPConnection("127.0.0.1", self.port, timeout=timeout)
        h = dict(headers or {})
        if token:
            h["X-Token"] = self.token
        if host:
            c.putrequest(method, path, skip_host=True)
            c.putheader("Host", host)
            for k, v in h.items():
                c.putheader(k, v)
            data = json.dumps(body).encode() if body is not None else b""
            c.putheader("Content-Length", str(len(data)))
            c.endheaders(data)
        else:
            data = json.dumps(body) if body is not None else None
            if data is not None:
                h["Content-Type"] = "application/json"
            c.request(method, path, body=data, headers=h)
        r = c.getresponse()
        raw = r.read()
        c.close()
        try:
            return r.status, json.loads(raw)
        except ValueError:
            return r.status, raw

    def events(self):
        return Events(self.port, self.token)


def wine_appdata():
    """%LOCALAPPDATA%\\DreamDial inside the Wine prefix."""
    prefix = os.environ.get("WINEPREFIX") or os.path.expanduser("~/.wine")
    users = os.path.join(prefix, "drive_c", "users")
    for name in (os.environ.get("USER", ""), "steamuser"):
        d = os.path.join(users, name, "AppData", "Local")
        if name and os.path.isdir(d):
            return os.path.join(d, "DreamDial")
    raise SystemExit("can't find the Wine profile under " + users)


CONFIG = None       # the settings folder: set in main()


def write_settings(data):
    os.makedirs(CONFIG, exist_ok=True)
    with open(os.path.join(CONFIG, "settings.json"), "w") as f:
        json.dump(data, f)


def read_settings():
    p = os.path.join(CONFIG, "settings.json")
    with open(p) as f:
        return json.load(f), stat.S_IMODE(os.stat(p).st_mode)


def test_access(g):
    st, _ = g.request("GET", "/", token=False)
    check(st == 403, "no token -> 403")
    st, _ = g.request("GET", "/", token=False, headers={"X-Token": "x" * 32})
    check(st == 403, "wrong token -> 403")
    st, _ = g.request("GET", "/", token=False, headers={"X-Token": g.token[:-1]})
    check(st == 403, "short token -> 403")
    st, _ = g.request("GET", "/", host="evil.example:%d" % g.port)
    check(st == 403, "foreign Host (DNS rebinding) -> 403")
    st, page = g.request("GET", "/?t=" + g.token, token=False)
    check(st == 200 and isinstance(page, bytes), "page with ?t=")
    check(g.token.encode() in page and b"__TOKEN__" not in page, "token filled into the page")
    st, _ = g.request("GET", "/", host="localhost:%d" % g.port)
    check(st == 200, "Host localhost is fine")
    st, logo = g.request("GET", "/logo")
    check(st in (200, 404), "logo answers")
    st, r = g.request("DELETE", "/api/settings")
    check(st == 405, "other methods -> 405")
    st, r = g.request("GET", "/nope")
    check(st == 404, "unknown path -> 404")


def test_settings(g):
    ev = g.events()
    snap = ev.wait(lambda e: e["type"] == "snapshot", what="snapshot")
    s = snap["settings"]
    check(snap["state"] == "stopped" and snap["running"] is False, "snapshot: stopped")
    check("ata_pass" not in s and s["ata_has_pass"] is True, "password never sent to the page")
    check(s["verbose"] is False, "wrong-typed value in the file ignored")
    check(s["modem"] == "at" and s["ata_gain"] == -3, "values from the file kept")
    check("zzz" not in s, "unknown key in the file dropped")
    check(len(snap["id"]) == 64 and snap["own_id"] is True, "Dreamcast Now ID")
    check(isinstance(snap["log"], list) and snap["connected_for"] is None, "snapshot fields")

    st, r = g.request("POST", "/api/settings", {
        "verbose": True, "friends": ["  Alice ", 3, "", "x" * 80], "ata_port": "2", "ata_ports": 2,
        "username": "  Kaz  ", "bogus": 1, "ata_gain": True})
    s = r["settings"]
    check(st == 200 and s["verbose"] is True, "setting saved")
    check(s["friends"] == ["Alice", "x" * 64], "friends cleaned (strip, non-strings, 64 chars)")
    check(s["ata_port"] == 1, "wrong type for ata_port ignored")
    check(s["ata_ports"] == 2, "ata_ports takes a number")
    check(s["ata_gain"] == -3, "a bool is not a number")
    check(s["username"] == "Kaz", "strings stripped")
    disk, mode = read_settings()
    check(disk["ata_pass"] == "secret" and disk["verbose"] is True, "file keeps the password and the change")
    check("bogus" not in disk and "zzz" not in disk, "file has known keys only")
    check(g.wine or mode == 0o600, "settings file is private (0600), got %o" % mode)
    st, r = g.request("POST", "/api/settings", {"ata_ports": None})
    check(r["settings"]["ata_ports"] is None, "ata_ports back to unknown")
    st, r = g.request("POST", "/api/settings", body=None)
    check(st == 200, "empty body is fine")
    ev.close()


def test_call(g):
    ev = g.events()
    ev.wait(lambda e: e["type"] == "snapshot")
    g.mode("call")
    st, r = g.request("POST", "/api/start", {})
    check(st == 200 and r == {"need_password": False}, "start answers")
    ev.wait(lambda e: e["type"] == "info_reset", what="info_reset")
    lf = ev.wait(lambda e: e["type"] == "info" and e["key"] == "logfile", what="logfile")
    check(lf and lf["value"].endswith("DreamDial\\dreamdial-core.log" if g.wine else
                                      os.path.join("state", "dreamdial", "dreamdial-core.log")), "log file path")
    log = ev.wait(lambda e: e["type"] == "log", what="start log line")
    check(log and log["line"].startswith("$ starting the engine"), "start written to the log")
    st0 = ev.state("starting")
    check(st0 and st0["running"] is True, "starting, running")
    m = ev.wait(lambda e: e["type"] == "info" and e["key"] == "modem", what="modem info")
    check(m and m["value"] == "Fake Modem 56k", "modem name passed on")
    ev.state("listening")
    ev.state("answering")
    sp = ev.wait(lambda e: e["type"] == "info" and e["key"] == "speed", what="speed")
    check(sp and sp["value"] == "46667", "speed")
    c = ev.state("connected")
    check(c and c["connected_for"] == 0, "connected_for starts at 0")
    ev.wait(lambda e: e["type"] == "info" and e["key"] == "lookup" and e["value"] == "ship.sylverant.net",
            what="lookup")
    game = ev.wait(lambda e: e["type"] == "info" and e["key"] == "game", what="game")
    check(game and game["value"] == "Phantasy Star Online (Sylverant)", "game from the DNS lookup")
    ev.wait(lambda e: e["type"] == "log" and "without a newline" in e["line"], what="plain log line")

    # a second window gets the whole picture
    ev2 = g.events()
    snap = ev2.wait(lambda e: e["type"] == "snapshot")
    check(snap["state"] == "connected" and snap["running"] is True, "snapshot while connected")
    check(snap["info"].get("game") == "Phantasy Star Online (Sylverant)", "snapshot info")
    check(any("waiting for a call" in l for l in snap["log"]), "snapshot log")
    ev2.close()

    args = g.engine_args()
    check(args[0] == "--gui", "engine gets --gui")
    check("--shape" in args and args[args.index("--shape") + 1] == "0", "shaper off by default")
    check("-v" in args, "verbose setting -> -v")
    check("--dial-tone" in args and args[args.index("--dial-tone") + 1] == "north-america", "dial tone region")
    vmu = os.path.join(CONFIG, "vmu") if g.wine else os.path.join(g.tmp, "data", "dreamdial", "vmu")
    got = args[args.index("--vmu-dir") + 1] if "--vmu-dir" in args else ""
    check(got.endswith("DreamDial\\vmu") if g.wine else got == vmu, "VMU folder: " + got)
    check(os.path.isdir(vmu), "VMU folder created")
    check("--modem" not in args and "--dcnow-id" not in args, "no ATA / foreign ID options")

    st, r = g.request("POST", "/api/start", {})
    check(st == 200, "start while running is harmless")
    st, r = g.request("POST", "/api/stop", {})
    check(st == 200 and r == {"ok": True}, "stop answers")
    s = ev.wait(lambda e: e["type"] == "state" and "Stopping" in e["detail"], what="stopping")
    check(s and s["running"] is True, "stopping, still running")
    ev.wait(lambda e: e["type"] == "log" and e["line"] == "partial\n", what="partial last line")
    end = ev.wait(lambda e: e["type"] == "state" and e["state"] == "stopped" and e["running"] is False,
                  what="stopped + not running")
    check(end is not None, "stopped after stop")
    check("got stop" in g.engine_args(), "engine was told to stop")
    ev.close()


def test_failures(g):
    ev = g.events()
    ev.wait(lambda e: e["type"] == "snapshot")
    g.mode("crash")
    g.request("POST", "/api/start", {})
    e = ev.wait(lambda e: e["type"] == "state" and e["state"] == "error", what="crash error")
    check(e and "exited with an error" in e["detail"], "crash shown")
    check(e and e["running"] is False, "not running after a crash")

    g.mode("error")
    g.request("POST", "/api/start", {})
    e = ev.wait(lambda e: e["type"] == "log" and "ERROR   No modem found" in e["line"], what="error in log")
    check(e is not None, "error written to the log")
    e = ev.wait(lambda e: e["type"] == "state" and e["running"] is False, what="end of error run")
    check(e and e["state"] == "error" and e["detail"] == "No modem found", "error stays on the LCD")

    g.request("POST", "/api/settings", {"modem": "softv90"})
    g.request("POST", "/api/start", {})
    e = ev.state("error")
    check(e and "Apple USB Modem" in e["detail"] and e["running"] is False, "softmodem: not in C yet")

    g.request("POST", "/api/settings", {"modem": "ata", "ata_host": ""})
    g.request("POST", "/api/start", {})
    e = ev.state("error")
    check(e and "phone adapter first" in e["detail"], "ATA without an address")

    g.request("POST", "/api/settings", {"modem": "ata", "ata_host": "10.0.0.241", "ata_down_max": 44000})
    g.mode("crash")
    g.request("POST", "/api/start", {})
    ev.wait(lambda e: e["type"] == "state" and e["running"] is False, what="ata run")
    args = g.engine_args()
    check(args[args.index("--modem") + 1] == "ata" and args[args.index("--ata-host") + 1] == "10.0.0.241",
          "ATA options")
    check(args[args.index("--down-max") + 1] == "44000", "download cap")
    g.request("POST", "/api/settings", {"modem": "at", "ata_down_max": 0})
    ev.close()


def test_other_routes(g):
    st, body = g.request("GET", "/api/games")
    check(st == 501, "games: not yet (page shows its 'couldn't load')")
    st, r = g.request("POST", "/api/profile", {"username": "x"})
    check(st == 200 and "C version" in r.get("error", ""), "profile: not yet, with a message")
    # a port that isn't there, so About never sends AT commands to a real modem on this PC
    g.request("POST", "/api/settings", {"device": "COM99" if g.wine else "/nonexistent/ttyTEST0"})
    st, r = g.request("GET", "/api/about")
    check(r.get("modem", "").startswith("Modem on "), "about: modem from the settings, " + r.get("modem", ""))
    g.request("POST", "/api/settings", {"device": ""})
    check(st == 200 and r["version"] == "0.1" and r["dreampi"].startswith("2.1"), "about")
    for k in ("build", "modem", "engine", "os", "games", "servers", "logs", "config", "vmu"):
        check(k in r, "about has " + k)
    check(r["games"].endswith(")") is False and "games, updated" in r["games"], "about: games list counted")
    st, r = g.request("POST", "/api/relaunch", {"interface": "fancy"})
    check(r.get("error") == "unknown interface", "relaunch checks the name")
    st, r = g.request("POST", "/api/about/folder", {"which": "elsewhere"})
    check(st == 400, "folder: only ours")

    # oversized requests
    s = socket.create_connection(("127.0.0.1", g.port), timeout=10)
    s.sendall(b"GET / HTTP/1.0\r\nX-Pad: " + b"a" * 20000 + b"\r\n\r\n")
    reply = s.recv(200)
    check(reply.startswith(b"HTTP/1.0 400"), "huge header -> 400")
    s.close()
    s = socket.create_connection(("127.0.0.1", g.port), timeout=10)
    s.sendall(("POST /api/settings HTTP/1.0\r\nHost: 127.0.0.1\r\nX-Token: %s\r\nContent-Length: 999999999\r\n\r\n"
               % g.token).encode())
    reply = s.recv(200)
    check(reply.startswith(b"HTTP/1.0 413"), "huge body -> 413")
    s.close()
    # a body sent in pieces
    s = socket.create_connection(("127.0.0.1", g.port), timeout=10)
    body = json.dumps({"theme": "classic"}).encode()
    s.sendall(("POST /api/settings HTTP/1.0\r\nHost: 127.0.0.1\r\nX-Token: %s\r\nContent-Length: %d\r\n\r\n"
               % (g.token, len(body))).encode() + body[:5])
    time.sleep(0.2)
    s.sendall(body[5:])
    reply = b""
    while True:
        chunk = s.recv(4096)
        if not chunk:
            break
        reply += chunk
    check(b'"theme":"classic"' in reply, "body in pieces")
    s.close()

def ata(g, cmd, body=None, timeout=10):
    st, r = g.request("POST", "/api/ata/" + cmd, body or {}, timeout=timeout)
    check(st == 200, "ata %s: HTTP 200 (got %s)" % (cmd, st))
    return r if isinstance(r, dict) else {}


def python_report(spa, port, me, gain, imp):
    """The Python version's report on the same fake adapter (to compare)."""
    sys.path.insert(0, DREAMDIAL)
    sys.path.insert(0, os.path.join(DREAMDIAL, "..", "src", "hw"))
    import dreamdial_ata
    return dreamdial_ata.Spa("127.0.0.1:%d" % spa.http_port, spa.user, spa.password).report(port, me, gain, imp)


def test_ata(g, spa):
    # what the page may save
    for body, err in (({"ata_gain": -5}, "unknown volume"), ({"ata_gain": "-6"}, "unknown volume"),
                      ({"ata_impedance": "601"}, "unknown line type"), ({"ata_port": 0}, "unknown phone port"),
                      ({"ata_port": True}, "unknown phone port"), ({"ata_ports": 17}, "unknown number of phone ports")):
        check(ata(g, "save", body).get("error") == err, "save refuses %s" % body)
    r = ata(g, "save", {"ata_ports": None, "ata_gain": -3})
    check("settings" in r and r["settings"].get("ata_gain") == -3, "save: settings back")
    check(ata(g, "nonsense").get("error") == "unknown request", "unknown command")
    r = ata(g, "save", {"ata_host": ""})
    check(ata(g, "report").get("error") == "No phone adapter set up yet.", "report without an adapter")

    # find it (only this address: the test mustn't scan the real network)
    r = ata(g, "find", {"host": " 127.0.0.1 "})
    f = r.get("found") or [{}]
    check(len(r.get("found", [])) == 1 and f[0].get("host") == "127.0.0.1", "find: found it, %s" % r)
    check(f[0].get("model") == "Cisco SPA112" and f[0].get("profile") == "spa" and f[0].get("ports") == 2,
          "find: model, profile, ports from its settings")
    check(f[0].get("agent") == spa.agent and r.get("me") == "127.0.0.1", "find: agent + me")
    check("Type the adapter" in ata(g, "find", {"host": "spa.local"}).get("error", ""), "find: numbers only")

    r = ata(g, "save", {"ata_host": "127.0.0.1", "ata_model": "Cisco SPA112", "ata_profile": "spa", "ata_port": 1,
                        "modem": "ata"})
    check(r.get("settings", {}).get("ata_host") == "127.0.0.1", "save the adapter")
    r = ata(g, "steps")
    check(len(r.get("steps", [])) == 7 and "127.0.0.1" in r["steps"][1] and "-3 dB" in r["steps"][5],
          "manual steps")

    # report, same as the Python version's
    r = ata(g, "report")
    py = python_report(spa, 1, "127.0.0.1", -3, "600")
    check(r.get("total") == 20 and r.get("bad") == py["bad"] and len(r["bad"]) > 5, "report: bad list as Python's")
    for k in ("firmware", "mac", "provider", "ports", "factory_password", "hook"):
        check(r.get(k) == py.get(k), "report %s: %r vs Python %r" % (k, r.get(k), py.get(k)))
    check(isinstance(r.get("uptime"), int) and abs(r["uptime"] - py["uptime"]) <= 2, "report uptime")
    check(r.get("me") == "127.0.0.1" and r.get("host") == "127.0.0.1", "report me/host")
    check(isinstance(ata(g, "uptime").get("uptime"), int), "uptime")

    # set it up
    t0 = time.time()
    r = ata(g, "setup", timeout=90)
    check(r.get("total") == 20 and r.get("bad") == [] and isinstance(r.get("uptime_before"), int),
          "setup: all 20 took, %s" % r)
    check(spa.resyncs == 1 and spa.cfg["Modem_Line_1_"] == "Yes" and spa.cfg["Proxy_1_"] == "127.0.0.1" and
          spa.cfg["FXS_Port_Output_Gain"] == "-3" and spa.cfg["Modem_Line_2_"] == "No", "setup: adapter changed")
    check(time.time() - t0 < 30, "setup took %.1f s" % (time.time() - t0))
    first = os.path.join(CONFIG, "ata", "34dbfd000001-original.xml")
    last = os.path.join(CONFIG, "ata", "34dbfd000001-last.xml")
    check(os.path.exists(first) and os.path.exists(last), "setup: backups saved")
    if os.path.exists(first):
        check("<Modem_Line_1_ ua=\"na\">No</Modem_Line_1_>" in open(first).read(), "backup = before")
        if not g.wine:
            check(stat.S_IMODE(os.stat(first).st_mode) == 0o600, "backup owner-only")
    r = ata(g, "report")
    check(r.get("bad") == [], "report after setup: nothing to fix")
    ata(g, "save", {"ata_gain": -6})
    r = ata(g, "setup", timeout=90)
    check(r.get("bad") == [] and spa.cfg["FXS_Port_Output_Gain"] == "-6", "setup again with -6 dB")
    if os.path.exists(first):
        check("<Modem_Line_1_ ua=\"na\">No</Modem_Line_1_>" in open(first).read(), "first backup kept")
        check("<Modem_Line_1_ ua=\"na\">Yes</Modem_Line_1_>" in open(last).read(), "last backup updated")

    # one change at a time, and never during a call
    out = {}
    th = threading.Thread(target=lambda: out.update(r=ata(g, "undo", timeout=90)))
    th.start()
    time.sleep(0.3)
    check(ata(g, "setup").get("error") == "Already changing the adapter, wait for it to finish.", "busy")
    check(isinstance(ata(g, "uptime").get("uptime"), int), "reading still works while changing")
    th.join()
    check(out.get("r", {}).get("bad") == [] and spa.cfg["Modem_Line_1_"] == "No" and spa.cfg["Proxy_1_"] == "" and
          spa.cfg["FXS_Port_Output_Gain"] == "-3" and spa.cfg["RTP_Packet_Size"] == "0.030", "undo: put back")
    check(out.get("r", {}).get("total") == 36 and out["r"].get("uptime_before") is None, "undo: 2 ports' names")
    ev = g.events()
    ev.wait(lambda e: e["type"] == "snapshot")
    g.mode("call")
    g.request("POST", "/api/start", {})
    ev.state("connected")
    check(ata(g, "setup").get("error") == "Press Stop first: changing the adapter would cut a call.", "not in a call")
    g.request("POST", "/api/stop", {})
    ev.state("stopped", 10)
    ev.close()

    # never a phone company's adapter
    spa.cfg.update({"User_ID_2_": "5551234", "Proxy_2_": "voip.example.com:5060"})
    r = ata(g, "setup")
    check("in use by a phone company" in r.get("error", "") and "voip.example.com" in r["error"], "refuses provider")
    check("Phone 2 is signed in" in (ata(g, "report").get("provider") or ""), "report shows provider")
    check(spa.resyncs == 3, "provider adapter untouched")
    spa.cfg.update({"User_ID_2_": "", "Proxy_2_": ""})

    # the adapter never fetches (firewall)
    spa.fetch_ok = False
    t0 = time.time()
    r = ata(g, "setup", timeout=90)
    check("never picked up the new settings" in r.get("error", ""), "firewall message, %s" % r)
    spa.fetch_ok = True

    # wrong password, nobody there, undo without a backup
    ata(g, "save", {"ata_pass": "wrong"})
    check(ata(g, "report").get("error") == "The adapter refused the user name or password.", "wrong password")
    ata(g, "save", {"ata_pass": "secret"})
    ata(g, "save", {"ata_host": "127.0.0.2"})
    r = ata(g, "report")
    check(r.get("error", "").startswith("Can't reach the adapter at 127.0.0.2 ("), "nobody there: %s" % r)
    ata(g, "save", {"ata_host": "127.0.0.1"})
    for name in os.listdir(os.path.join(CONFIG, "ata")):
        os.remove(os.path.join(CONFIG, "ata", name))
    check(ata(g, "undo").get("error") == "There's no saved copy of this adapter's old settings.", "undo needs a backup")

    # an adapter DreamDial can't set up: report only says if it's there
    ata(g, "save", {"ata_profile": ""})
    r = ata(g, "report")
    check(r.get("manual") is True and r.get("reachable") is True and r.get("me") == "127.0.0.1", "manual report")
    ata(g, "save", {"ata_profile": "spa", "modem": "at"})


def test_quit(g):
    if g.wine:          # a Unix signal doesn't reach a Windows program as a console event
        return
    ev = g.events()
    ev.wait(lambda e: e["type"] == "snapshot")
    g.mode("call")
    g.request("POST", "/api/start", {})
    ev.state("connected")
    g.proc.send_signal(signal.SIGTERM)
    try:
        out, _ = g.proc.communicate(timeout=15)
    except subprocess.TimeoutExpired:
        g.proc.kill()
        out = ""
        check(False, "quits after SIGTERM")
    check(g.proc.returncode == 0, "exit code 0 (got %s)" % g.proc.returncode)
    check("got stop" in g.engine_args(), "engine stopped before quitting")
    check("Stopping DreamDial" in out, "says it is stopping")
    ev.close()


def main():
    global CONFIG
    args = sys.argv[1:]
    wine = args[:1] == ["--wine"]
    if wine:
        args = args[1:]
    exe, fake = os.path.abspath(args[0]), os.path.abspath(args[1])
    with tempfile.TemporaryDirectory(prefix="dd-gui-test-") as tmp:
        if wine:
            import shutil
            CONFIG = wine_appdata()
            shutil.rmtree(CONFIG, ignore_errors=True)
        else:
            CONFIG = os.path.join(tmp, "config", "dreamdial")
        write_settings({"ata_pass": "secret", "modem": "at", "zzz": 1, "verbose": "yes", "ata_gain": -3})
        spa = fake_spa.FakeSpa()
        g = Gui(exe, fake, tmp, wine, spa)
        try:
            test_access(g)
            test_settings(g)
            test_call(g)
            test_failures(g)
            test_other_routes(g)
            test_ata(g, spa)
            test_quit(g)
        finally:
            spa.close()
            if g.proc.poll() is None:
                g.proc.kill()
                g.proc.wait()
    print("test_gui (%s): %d checks, %d failed" % (os.path.basename(exe), checks, fails))
    sys.exit(1 if fails else 0)


if __name__ == "__main__":
    main()
