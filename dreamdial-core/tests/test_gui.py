# SPDX-License-Identifier: MPL-2.0
"""test_gui.py - dreamdial-gui end to end, against tests/fake_engine.c.

    python3 -I tests/test_gui.py build/dreamdial-gui build/fake_engine
    WINEPREFIX=... python3 -I tests/test_gui.py --wine build/win64/dreamdial-gui.exe build/win64/fake_engine.exe

Runs the real program with throw-away user folders, talks to it like the page
does (HTTP + /events) and checks: the token and Host checks, the settings file
(shared with dreamdial_gui.py), starting/stopping the engine and what the page
is told, engine crashes and errors, the VMU tab (against dreamdial_vmu.py),
the not-yet-ported endpoints, and that SIGTERM stops the engine before quitting."""
import hashlib
import html
import http.client
import json
import ntpath
import struct
import os
import re
import signal
import socket
import stat
import subprocess
import sys
import tempfile
import threading
import time
import urllib.parse

HERE = os.path.dirname(os.path.abspath(__file__))
DREAMDIAL = os.path.normpath(os.path.join(HERE, "..", "..", "dreamdial"))
PYAPP = os.path.normpath(os.path.join(HERE, "..", "..", "archive", "python-app"))   # the archived Python app, to compare
sys.path.insert(0, HERE)
with open(os.path.join(HERE, "..", "src", "util", "version.h")) as _f:
    VERSION = re.search(r'DREAMDIAL_VERSION "(.*)"', _f.read()).group(1)
import fake_gs  # noqa: E402
import fake_obi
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
                        XDG_RUNTIME_DIR=tmp,    # own speaker FIFO: a running DreamDial can't take it
                        FAKE_ENGINE_ARGS=os.path.join(tmp, "engine-args.txt"),
                        FAKE_ENGINE_MODE_FILE=os.path.join(tmp, "engine-mode.txt"),
                        DREAMDIAL_SPEAKER_FILE=os.path.join(tmp, "speaker.raw"))
        self.env.pop("DREAMDIAL_CORE_EXTRA", None)
        if spa:             # the phone adapter tests talk to tests/fake_spa.py
            self.env["DREAMDIAL_TEST_ATA_HTTP_PORT"] = str(spa.http_port)
            self.env["DREAMDIAL_TEST_ATA_SIP_PORT"] = str(spa.sip_port)
            self.env["DREAMDIAL_TEST_ATA_FETCH_MS"] = "4000"
            if hasattr(spa, "https_port"):      # tests/fake_gs.py
                self.env["DREAMDIAL_TEST_ATA_HTTPS_PORT"] = str(spa.https_port)
                self.env["DREAMDIAL_TEST_ATA_MAC"] = "ec:74:d7:00:00:01"
            elif isinstance(spa, fake_obi.FakeObi):
                self.env["DREAMDIAL_TEST_ATA_MAC"] = "9c:ad:ef:00:00:01"
                self.env["DREAMDIAL_TEST_ATA_LAN"] = "127.0.0.1"
        cmd = [exe, "--no-window", "--home", DREAMDIAL, "--core", fake]
        if wine:
            # Wine keeps its own %LOCALAPPDATA% (the test prefix's profile)
            self.env["FAKE_ENGINE_ARGS"] = "Z:" + self.env["FAKE_ENGINE_ARGS"].replace("/", "\\")
            self.env["FAKE_ENGINE_MODE_FILE"] = "Z:" + self.env["FAKE_ENGINE_MODE_FILE"].replace("/", "\\")
            self.env["DREAMDIAL_SPEAKER_FILE"] = "Z:" + self.env["DREAMDIAL_SPEAKER_FILE"].replace("/", "\\")
            cmd = ["wine"] + cmd
        self.proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, env=self.env, text=True)
        line = self.proc.stdout.readline().strip()
        assert line.startswith("DreamDial UI: http://127.0.0.1:"), line
        url = line.split()[-1]
        self.port = int(url.split(":")[2].split("/")[0])
        self.token = url.split("?t=")[1]
        # the window: an /events stream open all along, or the GUI quits after 20 s
        # without one (slow runs under Wine got there mid-test)
        self.window = socket.create_connection(("127.0.0.1", self.port), timeout=10)
        self.window.sendall(("GET /events?t=%s HTTP/1.1\r\nHost: 127.0.0.1:%d\r\n\r\n"
                             % (self.token, self.port)).encode())
        threading.Thread(target=self._read_window, daemon=True).start()

    def _read_window(self):
        self.window.settimeout(None)
        try:
            while self.window.recv(65536):
                pass
        except OSError:
            pass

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
    prefix = os.environ.get("WINEPREFIX", "")
    if not prefix or not os.path.exists(os.path.join(prefix, "dreamdial-tests-only")):
        raise SystemExit("--wine deletes DreamDial's settings and saves in the Wine prefix: use `make wintest`, or set\n"
                         "WINEPREFIX to a prefix made for tests, with a file named dreamdial-tests-only in it")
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
    check(s["setup_done"] is True, "an existing settings file: no first-time setup")
    check(s["vmu_dead_sites"] is False, "in-game browser redirect never carried over from the last session")
    check(len(snap["id"]) == 64 and snap["own_id"] is True, "Dreamcast Now ID")
    check(isinstance(snap["log"], list) and snap["connected_for"] is None, "snapshot fields")
    check(s["hear_retrains"] is False and s["log_layout"] == "list", "new settings' defaults")
    check(s["ata_down_max"] == 33600 and s["modem_volume"] == "medium", "ATA: V.34 by default; USB modem volume")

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
    today = time.strftime("%Y-%m-%d")
    day = ("DreamDial\\logs\\%s\\" % today) if g.wine else os.path.join("state", "dreamdial", "logs", today) + os.sep
    v = (lf or {}).get("value") or ""
    check(day in v and re.search(r"session-\d\d-\d\d-\d\d(-\d+)?\.log$", v),
          "log file path: logs/<today>/session-HH-MM-SS.log, %s" % v)
    log = ev.wait(lambda e: e["type"] == "log", what="start log line")
    check(log and log["line"].startswith("$ starting the engine"), "start written to the log")
    st0 = ev.state("starting")
    check(st0 and st0["running"] is True, "starting, running")
    m = ev.wait(lambda e: e["type"] == "info" and e["key"] == "modem", what="modem info")
    check(m and m["value"] == "Fake Modem 56k", "modem name passed on")
    args = g.engine_args()
    check(lf and args[args.index("--log-file") + 1] == lf["value"], "the engine writes where the app says")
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
    check("--dcnet" not in args, "DCNet off by default")
    check(args[args.index("--modem-speaker") + 1] == "off" and args[args.index("--modem-volume") + 1] == "2",
          "hardware modem's speaker: off by default")
    vmu = os.path.join(CONFIG, "vmu") if g.wine else os.path.join(g.tmp, "data", "dreamdial", "vmu")
    got = args[args.index("--vmu-dir") + 1] if "--vmu-dir" in args else ""
    check(got.endswith("DreamDial\\vmu") if g.wine else got == vmu, "VMU folder: " + got)
    check(os.path.isdir(vmu), "VMU folder created")
    check("--modem" not in args and "--dcnow-id" not in args, "no ATA / foreign ID options")

    # "Game website -> VMU Cloud": reaches the running engine live, off again at hang-up
    st, r = g.request("POST", "/api/settings", {"vmu_dead_sites": True})
    check(st == 200 and r["settings"].get("vmu_dead_sites") is True, "dead-sites switch on")
    for _ in range(50):
        if "dead-sites 1" in g.engine_args():
            break
        time.sleep(0.05)
    check("dead-sites 1" in g.engine_args(), "engine told dead-sites 1 mid-call")
    for style, line in (("real", "vmu-2d 0"), ("flat", "vmu-2d 1")):
        g.request("POST", "/api/settings", {"vmu_style": style})
        for _ in range(50):
            if line in g.engine_args():
                break
            time.sleep(0.05)
        check(line in g.engine_args(), "engine told the VMU style mid-call: " + style)

    st, r = g.request("POST", "/api/start", {})
    check(st == 200, "start while running is harmless")
    st, r = g.request("POST", "/api/stop", {})
    check(st == 200 and r == {"ok": True}, "stop answers")
    s = ev.wait(lambda e: e["type"] == "state" and "Stopping" in e["detail"], what="stopping")
    check(s and s["running"] is True, "stopping, still running")
    ev.wait(lambda e: e["type"] == "log" and e["line"] == "partial\n", what="partial last line")
    off = ev.wait(lambda e: e["type"] == "info" and e["key"] == "dead_sites", what="dead-sites off at hang-up")
    check(off and off["value"] == "off", "dead-sites switch turns itself off when the call ends")
    end = ev.wait(lambda e: e["type"] == "state" and e["state"] == "stopped" and e["running"] is False,
                  what="stopped + not running")
    check(end is not None, "stopped after stop")
    check("got stop" in g.engine_args(), "engine was told to stop")
    st, r = g.request("POST", "/api/settings", {})
    check(st == 200 and r["settings"].get("vmu_dead_sites") is False, "dead-sites setting saved off")
    ev.close()


def speaker_call(g, settings, mode="speaker", seen=None):
    """One fake call with handshake audio; the samples the speaker would have played.
    seen: a list that gets the call's events."""
    raw = g.unix(g.env["DREAMDIAL_SPEAKER_FILE"])
    if os.path.exists(raw):
        os.remove(raw)
    st, r = g.request("POST", "/api/settings", dict(settings, modem="ata", ata_host="127.0.0.1"))
    check(st == 200, "speaker settings saved")
    ev = g.events()
    ev.wait(lambda e: e["type"] == "snapshot")
    g.mode(mode)
    g.request("POST", "/api/start", {})
    if mode == "retrain":               # the second speed: after the retrain
        ev.wait(lambda e: (seen.append(e) if seen is not None else 0,
                           e["type"] == "info" and e["key"] == "speed" and e["value"].startswith("46667"))[1],
                15, "speed after the retrain")
        time.sleep(2.5)                 # the rest of its audio
    else:
        ev.state("connected", 15)       # the fake says it after the last of its audio
    time.sleep(0.8)                     # the speaker reads the end and closes its output
    g.request("POST", "/api/stop", {})
    ev.state("stopped", 10)
    ev.close()
    if not os.path.exists(raw):
        return []
    with open(raw, "rb") as f:
        data = f.read()
    return list(struct.unpack("<%dh" % (len(data) // 2), data[:len(data) // 2 * 2]))


def test_speaker(g):
    """The handshake speaker: heard until 0.5 s after data mode, the whole call with
    "keep listening", nothing with the sound off (the engine always sends it all).
    Dreamcast Now off meanwhile: these calls stay connected long enough for the
    test-mode profile push, which would change test_dcnow's fake site."""
    dcnow = g.request("POST", "/api/settings", {})[1]["settings"]["dcnow"]
    g.request("POST", "/api/settings", {"dcnow": False})
    v = speaker_call(g, {"handshake_sound": True, "listen_always": False})
    args = g.engine_args()
    check("--listen" in args and "--listen-always" in args, "engine sends the whole call to the speaker")
    heard = [x for x in v if x]
    pre = sum(1 for x in v if x == 1000)
    post = sum(1 for x in v if x == 2000)
    last = max((i for i, x in enumerate(v) if x), default=-1)
    check(11500 <= len(heard) <= 12800, "handshake + 0.5 s of data mode heard: %d samples" % len(heard))
    check(pre >= 7500 and 3000 <= post <= 4300, "before %d / after CONNECT %d" % (pre, post))
    check(last < 13500, "silent after the cut (last sound at sample %d)" % last)

    v = speaker_call(g, {"handshake_sound": True, "listen_always": True})
    heard = sum(1 for x in v if x)
    check(heard >= 23000, "keep listening: the whole call heard (%d samples)" % heard)

    v = speaker_call(g, {"handshake_sound": False, "listen_always": True})
    check(not any(v), "sound off: nothing played (%d samples)" % sum(1 for x in v if x))

    # a retrain mid-call: the display says so until the next speed; heard with "Hear retrains"
    seen = []
    v = speaker_call(g, {"handshake_sound": True, "listen_always": False, "hear_retrains": True}, "retrain", seen)
    lines = [(e["key"], e["value"]) for e in seen if e["type"] == "info" and e["key"] == "line"]
    check(lines == [("line", "retraining"), ("line", "")], "display: retraining, then connected again: %s" % lines)
    n = {k: sum(1 for x in v if x == k) for k in (1000, 2000, 3000, 4000)}
    check(n[1000] >= 7500 and 3000 <= n[2000] <= 5600, "hear retrains: handshake + 0.5 s of data mode: %s" % n)
    check(n[3000] >= 6000, "hear retrains: the retrain heard: %s" % n)
    check(2500 <= n[4000] <= 5600, "hear retrains: quiet again 0.5 s after its CONNECT: %s" % n)
    v = speaker_call(g, {"handshake_sound": True, "listen_always": False, "hear_retrains": False}, "retrain")
    n = {k: sum(1 for x in v if x == k) for k in (1000, 3000, 4000)}
    check(n[1000] >= 7500 and n[3000] == 0 and n[4000] == 0, "retrains not heard by default: %s" % n)
    g.request("POST", "/api/settings", {"modem": "at", "handshake_sound": True, "listen_always": False,
                                        "hear_retrains": False, "dcnow": dcnow})
    # a hardware modem's own speaker: the same two switches and its volume
    # (experimental, off by default: silent and no sound channel until it's turned on)
    check(g.request("POST", "/api/settings", {})[1]["settings"]["hw_modem_sound"] is False, "hardware modem sounds off by default")
    for ch, want in (({"record_calls": True}, ("off", "2")),
                     ({"record_calls": False, "hw_modem_sound": True, "handshake_sound": False, "listen_always": True,
                       "modem_volume": "low"}, ("off", "1")),
                     ({"handshake_sound": True, "listen_always": True, "modem_volume": "high"}, ("always", "3")),
                     ({"handshake_sound": True, "listen_always": False, "modem_volume": "loud"}, ("connect", "2")),
                     ({"modem_volume": "medium"}, ("connect", "2"))):
        g.request("POST", "/api/settings", ch)
        g.mode("call")
        ev = g.events()
        ev.wait(lambda e: e["type"] == "snapshot")
        g.request("POST", "/api/start", {})
        ev.state("connected")
        a = g.engine_args()
        got = (a[a.index("--modem-speaker") + 1], a[a.index("--modem-volume") + 1])
        check(got == want, "hardware modem's speaker for %s: %s" % (ch, got))
        if "record_calls" in ch and ch["record_calls"]:
            check("--listen" not in a and "--record-calls" not in a, "hardware modem sounds off: its sound channel isn't used")
        g.request("POST", "/api/stop", {})
        ev.wait(lambda e: e["type"] == "state" and e["running"] is False, what="stopped")
        ev.close()


def test_failures(g):
    ev = g.events()
    ev.wait(lambda e: e["type"] == "snapshot")

    # a modem that repeats itself: "(x12)" takes the place of the line before, nothing else does
    g.mode("repeat")
    g.request("POST", "/api/start", {})
    seen = []
    ev.wait(lambda e: (seen.append(e), e["type"] == "log" and "a line after it" in e["line"])[1], what="repeats")
    reps = [(x["line"].split("reports: ")[1].strip(), x.get("again", False)) for x in seen
            if x["type"] == "log" and "Modem reports" in x["line"]]
    check(reps == [("dial tone detected", False), ("loop current interrupted", False),
                   ("loop current interrupted (x4)", True), ("loop current interrupted (x12)", True),
                   ("silence (x2)", False)], "repeats marked: %r" % reps)
    ev2 = g.events()
    snap = ev2.wait(lambda e: e["type"] == "snapshot")
    reps = [l.split("reports: ")[1].strip() for l in snap["log"] if "Modem reports" in l]
    check(reps[-3:] == ["dial tone detected", "loop current interrupted (x12)", "silence (x2)"], "repeats kept once: %r" % reps)
    g.request("POST", "/api/stop", {})
    ev.wait(lambda e: e["type"] == "state" and e["running"] is False, what="end of repeats")
    g.mode("crash")
    g.request("POST", "/api/start", {})
    seen = []
    e = ev.wait(lambda e: (seen.append(e), e["type"] == "state" and e["state"] == "error")[1], what="crash error")
    check(e and e["detail"] == "Engine crashed: This is a bug in DreamDial. Press Start to go on.", "crash shown")
    check(e and e["running"] is False, "not running after a crash")
    lines = [x["line"] for x in seen if x["type"] == "log"]
    check(any("ERROR   DreamDial's engine crashed" in l for l in lines), "crash: said in the log")
    check(any("INFO    -> Press Start to go on" in l for l in lines), "crash: what to do in the log")
    check(any("INFO    details: dreamdial-core " in l for l in lines), "crash: details in the log")

    # stopped with a problem it didn't explain: say we don't know, show its last error, no made-up fix
    g.mode("fail")
    g.request("POST", "/api/start", {})
    seen = []
    e = ev.wait(lambda e: (seen.append(e), e["type"] == "state" and e["state"] == "error")[1], what="unknown error")
    check(e and e["detail"] == "Error: Network start-up failed Press Start to try again.", "unknown: its last error shown")
    lines = [x["line"] for x in seen if x["type"] == "log"]
    check(any("ERROR   DreamDial stopped because of an unknown problem." in l for l in lines),
          "unknown: says it doesn't know")
    check(any("details: dreamdial-core exit code 2; its last error: Network start-up failed" in l for l in lines),
          "unknown: details in the log")

    g.mode("error")
    g.request("POST", "/api/start", {})
    seen = []
    e = ev.wait(lambda e: (seen.append(e), e["type"] == "log" and "ERROR   No modem found" in e["line"])[1],
                what="error in log")
    check(e is not None, "error written to the log")
    e = ev.wait(lambda e: (seen.append(e), e["type"] == "state" and e["running"] is False)[1], what="end of error run")
    check(e and e["state"] == "error" and e["detail"] == "No modem: Plug in the modem, then press Start.",
          "error stays on the LCD")
    check(not any(x["type"] == "log" and "No modem: Plug in" in x["line"] for x in seen),
          "the display text isn't copied into the log")

    # an engine that reports an error but is slow to end: Disconnect, then the display says Offline
    g.mode("linger")
    g.request("POST", "/api/start", {})
    e = ev.wait(lambda e: e["type"] == "state" and e["state"] == "error", what="linger error")
    check(e and e["running"] is True, "linger: still running after its error")
    g.request("POST", "/api/stop", {})
    e = ev.wait(lambda e: e["type"] == "state" and e["running"] is False, what="linger end")
    check(e and e["state"] == "stopped" and "Stopping" not in (e.get("detail") or ""),
          "Disconnect after an error ends in Offline, not 'Stopping and cleaning up'")

    g.request("POST", "/api/settings", {"modem": "softv90", "dial_tone": "uk", "record_calls": True, "dcnet": True})
    g.mode("crash")
    g.request("POST", "/api/start", {})
    ev.wait(lambda e: e["type"] == "state" and e["running"] is False, what="apple run")
    args = g.engine_args()
    check(args[args.index("--modem") + 1] == "apple", "Apple USB Modem: the C engine's softmodem")
    check(args[args.index("--dial-tone") + 1] == "uk", "Apple USB Modem: our dial tone, the chosen region")
    check("--record-calls" in args and "--captures-dir" in args, "Apple USB Modem: call recordings")
    check("--dcnet" in args, "Play on DCNet")
    path = ntpath if g.wine else os.path         # the GUI passes Windows paths under Wine
    check(args[args.index("--captures-dir") + 1] ==
          path.dirname(path.dirname(args[args.index("--log-file") + 1])), "recorded calls in the logs folder")
    check("--ata-host" not in args and "--device" not in args and "--up-max" not in args, "Apple USB Modem: no adapter or port options")
    g.request("POST", "/api/settings", {"dial_tone": "north-america", "record_calls": False, "dcnet": False})

    g.request("POST", "/api/settings", {"modem": "ata", "ata_host": ""})
    g.request("POST", "/api/start", {})
    e = ev.state("error")
    check(e and "phone adapter (ATA) in Settings first" in e["detail"], "ATA without an address")

    g.request("POST", "/api/settings", {"modem": "ata", "ata_host": "192.0.2.241", "ata_down_max": 44000})
    g.mode("crash")
    g.request("POST", "/api/start", {})
    ev.wait(lambda e: e["type"] == "state" and e["running"] is False, what="ata run")
    args = g.engine_args()
    check(args[args.index("--modem") + 1] == "ata" and args[args.index("--ata-host") + 1] == "192.0.2.241",
          "ATA options")
    check(args[args.index("--down-max") + 1] == "44000", "download cap")
    check(args[args.index("--up-max") + 1] == "26400", "ATA: upload cap by default")
    check(args[args.index("--max-pwr") + 1] == "-8", "ATA: quieter V.90 signal by default")
    for bad in (-7, 1, "-8", True, -8.5):
        check(ata(g, "save", {"ata_level": bad}).get("error") == "unknown signal level", "ATA: signal level %r refused" % (bad,))
    r = ata(g, "save", {"ata_level": -10, "ata_down_max": 46667})
    check(r.get("settings", {}).get("ata_level") == -10, "ATA: signal level saved")
    for cap in (46667, 0, 33600):
        ata(g, "save", {"ata_down_max": cap})
        g.request("POST", "/api/start", {})
        ev.wait(lambda e: e["type"] == "state" and e["running"] is False, what="ATA power test")
        args = g.engine_args()
        check(("--down-max" not in args if not cap else args[args.index("--down-max") + 1] == str(cap))
              and args[args.index("--up-max") + 1] == "26400", "ATA: signal level preserves speeds")
        check(("--max-pwr" not in args if cap == 33600 else args[args.index("--max-pwr") + 1] == "-10"),
              "ATA: lower power only for V.90")
    g.request("POST", "/api/settings", {"ata_level": -50, "ata_down_max": 0})     # not checked on this way in
    g.request("POST", "/api/start", {})
    ev.wait(lambda e: e["type"] == "state" and e["running"] is False, what="ATA odd level")
    args = g.engine_args()
    check(args[args.index("--max-pwr") + 1] == "-8", "ATA: an odd level in the file means the default")
    ata(g, "save", {"ata_level": 0, "ata_down_max": 44000})
    check(ata(g, "save", {"ata_up_max": 27000}).get("error") == "unknown upload speed", "save refuses an odd upload speed")
    r = ata(g, "save", {"ata_up_max": 0})
    check(r.get("settings", {}).get("ata_up_max") == 0, "upload cap off")
    check("--step-down-retrain" not in args, "ATA: no retrain on a speed step-down by default")
    r = ata(g, "save", {"ata_step_retrain": True})
    check(r.get("settings", {}).get("ata_step_retrain") is True, "ATA: step-down retrain saved on")
    g.request("POST", "/api/start", {})
    ev.wait(lambda e: e["type"] == "state" and e["running"] is False, what="ata run 2")
    check("--step-down-retrain" in g.engine_args(), "ATA: step-down retrain on")
    args = g.engine_args()
    check(args[args.index("--max-pwr") + 1] == "-4.5", "ATA: loudest signal level")
    check("--up-max" not in g.engine_args(), "ATA: no upload cap when set to the highest")
    ata(g, "save", {"ata_up_max": 24000})
    check(ata(g, "save", {"ata_step_retrain": "yes"}).get("error") == "ata_step_retrain: true or false",
          "save refuses a non-bool step-down setting")
    ata(g, "save", {"ata_step_retrain": False})
    g.request("POST", "/api/settings", {"modem": "at", "ata_down_max": 0})
    ev.close()


def test_other_routes(g):
    # a port that isn't there, so About never sends AT commands to a real modem on this PC
    g.request("POST", "/api/settings", {"device": "COM99" if g.wine else "/nonexistent/ttyTEST0"})
    st, r = g.request("GET", "/api/about")
    check(r.get("modem", "").startswith("Modem on "), "about: modem from the settings, " + r.get("modem", ""))
    g.request("POST", "/api/settings", {"device": ""})
    check(st == 200 and r["version"] == VERSION and r["dreampi"].startswith("2.1"), "about")
    for path, magic in (("/setup/dreamcast.jpg", b"\xff\xd8"), ("/font/mono.woff2", b"wOF2"), ("/font/mono-bold.woff2", b"wOF2")):
        c = http.client.HTTPConnection("127.0.0.1", g.port, timeout=10)
        c.request("GET", path + "?t=" + g.token)
        a = c.getresponse()
        check(a.status == 200 and a.read().startswith(magic), "the page's " + path)
        c.close()
    st, m = g.request("POST", "/api/modem/check", {})
    check("No modem port" in m.get("error", ""), "modem check: no port")
    st, m = g.request("POST", "/api/modem/check", {"port": "COM250" if os.name == "nt" else "/dev/ttyNOPE"})
    check(st == 200 and m.get("opened") is False and m.get("answers") is False, "modem check: no such port, %s" % m)
    for k in ("build", "modem", "engine", "os", "games", "servers", "logs", "config", "vmu"):
        check(k in r, "about has " + k)
    check(r["games"].endswith(")") is False and "games, updated" in r["games"], "about: games list counted")
    st, r = g.request("GET", "/api/modems")
    check(st == 200 and isinstance(r.get("modems"), list), "modems: a list")
    for m in r.get("modems", []):
        check(set(m) - {"access"} == {"name", "id", "port", "driver", "bus"} and len(m["id"]) == 9, "modems: entry " + str(m))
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
    sys.path.insert(0, PYAPP)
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
    check(ata(g, "report").get("error") == "No phone adapter (ATA) set up yet.", "report without an adapter")

    r = ata(g, "steps", {"model": "Grandstream", "port": 2})
    check("FXS Port 2" in json.dumps(r), "guide: before an adapter is set up")

    # find it (only this address: the test mustn't scan the real network)
    r = ata(g, "find", {"host": " 127.0.0.1 "})
    f = r.get("found") or [{}]
    check(len(r.get("found", [])) == 1 and f[0].get("host") == "127.0.0.1", "find: found it, %s" % r)
    check(f[0].get("model") == "Cisco SPA112" and f[0].get("profile") == "spa" and f[0].get("ports") == 2,
          "find: model, profile, ports by the model")
    check(spa.logins == 0, "find: no login sent to an adapter that isn't ours")
    check(f[0].get("agent") == spa.agent and r.get("me") == "127.0.0.1", "find: agent + me")
    check("mac" in f[0] and f[0]["mac"] is None, "find: no network card address here")
    check("Type the adapter" in ata(g, "find", {"host": "spa.local"}).get("error", ""), "find: numbers only")

    r = ata(g, "save", {"ata_host": "127.0.0.1", "ata_model": "Cisco SPA112", "ata_profile": "spa", "ata_port": 1,
                        "modem": "ata"})
    check(r.get("settings", {}).get("ata_host") == "127.0.0.1", "save the adapter")
    check(r["settings"]["ata_has_pass"] is False, "another adapter: the old one's password is forgotten")
    check("ata_pass_for" not in r["settings"] and not read_settings()[0]["ata_pass"], "... in the file too")
    r = ata(g, "save", {"ata_pass": "secret"})
    check(r["settings"]["ata_has_pass"] is True, "its own password")
    f = ata(g, "find", {"host": "127.0.0.1"}).get("found") or [{}]
    check(f[0].get("ports") == 2 and spa.logins > 0, "find: ports from our own adapter's settings, %s" % f)
    r = ata(g, "steps")
    sets = {x["name"]: x for st in r.get("steps", []) for x in st["set"]}
    check(sets.get("Proxy", {}).get("value") == "127.0.0.1" and sets["FXS Port Output Gain"]["value"] == "-3" and
          all(x["why"] for x in sets.values()) and all(st["title"] and st["text"] for st in r["steps"]), "guide: Cisco")
    sets = {x["name"]: x["value"] for st in ata(g, "steps", {"model": "Other"})["steps"] for x in st["set"]}
    check(sets.get("SIP server (or Proxy)") == "127.0.0.1", "guide: another brand")

    # report, same as the Python version's
    r = ata(g, "report")
    py = python_report(spa, 1, "127.0.0.1", -3, "600")
    check(r.get("total") == 20 and r.get("bad") == py["bad"] and len(r["bad"]) > 5, "report: bad list as Python's")
    for k in ("firmware", "mac", "provider", "ports", "factory_password", "hook"):
        check(r.get(k) == py.get(k), "report %s: %r vs Python %r" % (k, r.get(k), py.get(k)))
    check(isinstance(r.get("uptime"), int) and abs(r["uptime"] - py["uptime"]) <= 2, "report uptime")
    check(r.get("me") == "127.0.0.1" and r.get("host") == "127.0.0.1", "report me/host")
    check(isinstance(ata(g, "uptime").get("uptime"), int), "uptime")

    # Start before it's set up: it runs, with a warning
    def start_waiting():
        ev = g.events()
        g.mode("wait")
        g.request("POST", "/api/start", {})
        return ev
    n = spa.resyncs
    ev = start_waiting()
    ev.wait(lambda e: e.get("type") == "state" and e.get("state") == "listening" and
            e.get("detail", "").startswith("Adapter not set up: "), 15, "the warning after Start")
    check(spa.resyncs == n, "the check after Start changes nothing")
    g.request("POST", "/api/stop", {})
    ev.state("stopped")
    ev.close()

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
    check(ata(g, "setup").get("error") == "Press Disconnect first: changing the adapter would cut a call.", "not in a call")
    check("A call is on" in ata(g, "report").get("error", ""), "the adapter is left alone during a call")
    check("A call is on" in ata(g, "find", {"host": "127.0.0.1"}).get("error", ""), "no search during a call")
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
    r = ata(g, "save", {"ata_host": ""})
    r = ata(g, "save", {"ata_host": "127.0.0.1"})
    check(r["settings"]["ata_has_pass"] is False, "password gone after another address")
    ata(g, "save", {"ata_pass": "secret"})
    r = ata(g, "save", {"ata_host": ""})
    r = ata(g, "save", {"ata_host": "127.0.0.1"})
    check(r["settings"]["ata_has_pass"] is True, "password kept when the same adapter is picked again")
    for name in os.listdir(os.path.join(CONFIG, "ata")):
        os.remove(os.path.join(CONFIG, "ata", name))
    check(ata(g, "undo").get("error") == "There's no saved copy of this adapter's old settings.", "undo needs a backup")

    # an adapter DreamDial can't set up: report only says if it's there
    ata(g, "save", {"ata_profile": ""})
    r = ata(g, "report")
    check(r.get("manual") is True and r.get("reachable") is True and r.get("me") == "127.0.0.1", "manual report")
    ata(g, "save", {"ata_profile": "spa", "modem": "at"})


def test_ata_19x(g, spa):
    """Cisco ATA 192 (multiplatform firmware): the SPA112's settings; both ways to log in."""
    first = os.path.join(CONFIG, "ata", "34dbfd000001-original.xml")
    for in_url in (False, True):
        spa.in_url = in_url
        spa.cfg = fake_spa.factory_config()
        spa.cfg["Line_Enable_2_"] = "No"
        spa.logged_in = False
        if os.path.exists(first):
            os.remove(first)
        before = dict(spa.cfg)
        f = (ata(g, "find", {"host": "127.0.0.1"}, timeout=30).get("found") or [{}])[0]
        check(f.get("model") == "Cisco ATA 192" and f.get("profile") == "spa" and f.get("far") is False, "192 find: %s" % f)
        ata(g, "save", {"ata_host": "127.0.0.1", "ata_model": f.get("model"), "ata_profile": "spa", "ata_port": 2,
                        "ata_gain": -3, "ata_impedance": "370+620||310nF", "ata_pass": "s&c =t", "modem": "ata"})
        r = ata(g, "report", timeout=30)
        check(r.get("total") == 21 and "Line_Enable_2_" in r.get("bad", []), "192 report: port 2 is off, %s" % r)
        r = ata(g, "setup", timeout=90)
        check(r.get("bad") == [] and spa.cfg["Proxy_2_"] == "127.0.0.1" and spa.cfg["Line_Enable_2_"] == "Yes" and
              spa.cfg["FXS_Port_Impedance"] == "270+750||150nF" and spa.cfg["Proxy_1_"] == "", "192 setup: %s" % r)
        r = ata(g, "undo", timeout=90)
        check(r.get("bad") == [] and spa.cfg == before, "192 undo: as before, %s" % r)
        spa.logged_in = False
        ata(g, "save", {"ata_pass": "wrong"})
        check("password" in ata(g, "report", timeout=30).get("error", ""), "192: wrong password")


def test_ata_closed(g, spa):
    """The models whose web page may be closed to the home network: the search says so."""
    agent = spa.agent
    find = lambda: (ata(g, "find", {"host": "127.0.0.1"}, timeout=40).get("found") or [{}])[0]
    for name, closes in (("Cisco/SPA112-1.3.2(014)", False), ("Cisco/SPA122-1.4.1(002)", True),
                         ("Cisco/ATA191-MPP-11.2.2", True), ("Cisco/ATA192-MPP-11.2.2", True),
                         ("Linksys/SPA2102-5.2.13", True), ("Linksys/SPA3102-5.1.10", True)):
        spa.agent = name
        for spa.web_off in (True, False):
            f = find()
            check(f.get("profile") == "spa" and f.get("locked", False) is (closes and spa.web_off),
                  "closed page: %s, off %s, %s" % (name, spa.web_off, f))
    spa.agent = agent


def test_ata_sipura(g, spa):
    """Linksys PAP2T / SPA2102 / SPA3102: the web page is read, the profile resynced; web server login."""
    mac = os.path.join(CONFIG, "ata", "687f74000001-original.xml")
    for model, password, basic, port in (("PAP2T", "", False, 2), ("SPA2102", "s:c r", False, 1),
                                         ("SPA3102", "secret", True, 1)):
        spa.sipura, spa.password, spa.basic = model, password, basic
        spa.agent = "Linksys/%s-5.1.6(LS)" % model
        spa.cfg = fake_spa.sipura_config(model)
        spa.cfg["Line_Enable_%d_" % port] = "No"
        if os.path.exists(mac):
            os.remove(mac)
        before, name, tries = dict(spa.cfg), "Linksys " + model, spa.logins
        ata(g, "save", {"ata_gain": -6, "ata_impedance": "900"})
        f = (ata(g, "find", {"host": "127.0.0.1"}, timeout=30).get("found") or [{}])[0]
        ports = 1 if model == "SPA3102" else 2
        check(f.get("model") == name and f.get("profile") == "spa" and f.get("ports") == ports and spa.logins == tries,
              "%s find, without a login: %s" % (model, f))
        ata(g, "save", {"ata_host": "127.0.0.1", "ata_model": name, "ata_profile": "spa", "ata_port": port,
                        "ata_pass": password or "admin", "ata_user": "admin", "modem": "ata"})
        f = (ata(g, "find", {"host": "127.0.0.1"}, timeout=30).get("found") or [{}])[0]
        check(f.get("ports") == ports, "%s find: its ports, %s" % (model, f))
        r = ata(g, "report", timeout=30)
        total = 21 if model == "PAP2T" else 22
        check(r.get("total") == total and "Proxy_%d_" % port in r.get("bad", []) and r.get("ports") == ports and
              r.get("factory_password") is (not password) and r.get("mac") == "687F74000001" and
              r.get("firmware") == "5.1.6(LS)" and isinstance(r.get("uptime"), int) and r.get("hook") ==
              ("On" if port == 1 else ""), "%s report: %s" % (model, r))
        n = spa.resyncs
        r = ata(g, "setup", timeout=90)
        check(r.get("bad") == [] and r.get("total") == total and spa.resyncs == n + 1 and
              spa.cfg["Proxy_%d_" % port] == "127.0.0.1" and spa.cfg["Line_Enable_%d_" % port] == "Yes" and
              spa.cfg["Echo_Supp_Enable_%d_" % port] == "No" and
              spa.cfg["Jitter_Buffer_Adjustment_%d_" % port] == "disable" and
              spa.cfg["FXS_Port_Impedance"] == "900" and spa.cfg["FXS_Port_Output_Gain"] == "-6",
              "%s setup: %s" % (model, r))
        check(all(spa.cfg[k] == v for k, v in before.items() if k.endswith("_%d_" % (3 - port))),
              "%s setup: the other port untouched" % model)
        check(os.path.exists(mac) and "<Proxy_%d_ ua=\"na\"></Proxy_%d_>" % (port, port) in open(mac).read(),
              "%s setup: backup = before" % model)
        r = ata(g, "undo", timeout=90)
        same = {k: v.lower() for k, v in spa.cfg.items()} == {k: v.lower() for k, v in before.items()}
        check(r.get("bad") == [] and same, "%s undo: as before, %s" % (model, r))

        # a setting the page doesn't have: say so, change nothing, save nothing
        os.remove(mac)
        spa.cfg = dict(before)
        del spa.cfg["Echo_Canc_Enable_%d_" % port]
        before, n = dict(spa.cfg), spa.resyncs
        for cmd in ("report", "setup"):
            r = ata(g, cmd, timeout=30)
            check('no "Echo Canc Enable" setting' in r.get("error", ""), "%s %s: missing setting, %s" % (model, cmd, r))
        check(spa.cfg == before and spa.resyncs == n and not os.path.exists(mac), "%s: nothing changed" % model)
        del spa.cfg["FXS_Port_Impedance"]
        check("couldn't read this adapter's settings page" in ata(g, "setup", timeout=30).get("error", ""),
              "%s: an unknown page" % model)
        spa.cfg = fake_spa.sipura_config(model)
        if password:
            ata(g, "save", {"ata_pass": "wrong"})
            r = ata(g, "setup", timeout=30)
            check(r.get("error") == "The adapter refused the user name or password." and spa.resyncs == n,
                  "%s: wrong password, %s" % (model, r))
        if model == "SPA3102":
            ata(g, "save", {"ata_pass": password, "ata_port": 2})
            check("doesn't have that phone port" in ata(g, "setup", timeout=30).get("error", ""), "3102: no port 2")
            ata(g, "save", {"ata_port": 1})
            spa.cfg.update({"Provision_Enable": "Yes", "Profile_Rule": "https://prov.example.com/x"})
            check("in use by a phone company" in ata(g, "setup", timeout=30).get("error", ""), "3102: provisioned")
    sets = {x["name"] for st in ata(g, "steps")["steps"] for x in st["set"]}
    check("Echo Supp Enable" in sets and "Modem Line" not in sets, "guide: the older Linksys")


def test_ata_gs(g, gs):
    """The Grandstream profile (src/modem/ata_gs.c) against tests/fake_gs.py."""
    r = ata(g, "find", {"host": "127.0.0.1"}, timeout=30)
    f = (r.get("found") or [{}])[0]
    check(f.get("model") == "Grandstream adapter" and f.get("profile") == "gs", "gs find: by its network card, %s" % r)
    check(gs.logins == 0, "gs find: no login")
    check(f.get("mac") == "EC:74:D7:00:00:01", "gs find: network card address")
    ata(g, "save", {"ata_host": "127.0.0.1", "ata_model": f.get("model"), "ata_profile": "gs", "ata_port": 1,
                    "ata_gain": -3, "ata_impedance": "600", "ata_pass": "secret", "modem": "ata"})
    before = dict(gs.cfg)
    r = ata(g, "report", timeout=30)
    check(r.get("fresh") is True and r.get("sound") is False and r.get("ports") == 2 and r.get("provider") is None,
          "gs report: not set up yet, %s" % r)
    check(r.get("firmware") == "1.0.15.7" and r.get("uptime") == 2 * 86400 + 3 * 3600 + 4 * 60 and
          r.get("me") == "127.0.0.1" and "SIP server" in r.get("bad", []), "gs report: details, %s" % r)
    check(gs.logins == 1 and gs.saves == 0 and gs.cfg == before, "gs report: one login, changes nothing")

    r = ata(g, "setup", timeout=60)
    check(r.get("bad") == [] and r.get("total") == 30 and r.get("restarting") is True, "gs setup: all took, %s" % r)
    want = {"P271": "1", "P47": "127.0.0.1", "P31": "0", "P249": "14", "P854": "0", "P824": "1", "P228": "1",
            "P133": "0", "P132": "2", "P46": "0", "P98": "0", "P20501": "0"}
    check(all(gs.cfg[k] == v for k, v in want.items()), "gs setup: values")
    check(gs.cfg["P763"] == "0" and all(gs.cfg[k] == before[k] for k in ("P401", "P747", "P283", "P237", "P4503")),
          "gs setup: the other port and the rest untouched")
    check(gs.restarts == 1 and gs.logins == 2, "gs setup: restarted once, one login")
    check(ata(g, "uptime", timeout=30).get("uptime", 1) is None, "gs: gone while it restarts")
    time.sleep(2.2)
    check(ata(g, "uptime", timeout=30).get("uptime") == 0 and gs.logins == 2, "gs: back, asked without a login")
    first = os.path.join(CONFIG, "ata", "ec74d7000001-original.xml")
    check(os.path.exists(first) and re.search("<P47(></P47|/)>", open(first).read()), "gs setup: first backup")
    r = ata(g, "report", timeout=30)
    check(r.get("bad") == [] and r.get("fresh") is False and r.get("sound") is False, "gs report: ready, %s" % r)
    ata(g, "save", {"ata_gain": -9, "ata_impedance": "270+750||150nF"})
    r = ata(g, "report", timeout=30)
    check(r.get("sound") is True and r.get("bad") == ["Line type", "Volume to the phone"], "gs report: sound, %s" % r)

    # says it saved, but didn't
    gs.ignore = {"P249"}
    r = ata(g, "setup", timeout=60)
    check(r.get("bad") == ["Volume to the phone"] and gs.cfg["P854"] == "4", "gs setup: read back catches it, %s" % r)
    gs.ignore = set()
    time.sleep(2.2)
    r = ata(g, "undo", timeout=60)
    check(r.get("bad") == [] and gs.cfg == before, "gs undo: exactly as before, %s" % r)
    time.sleep(2.2)

    # the second port
    ata(g, "save", {"ata_port": 2, "ata_gain": -6})
    r = ata(g, "setup", timeout=60)
    check(r.get("bad") == [] and gs.cfg["P747"] == "127.0.0.1" and gs.cfg["P814"] == "0" and gs.cfg["P47"] == "" and
          gs.cfg["P763"] == "0", "gs setup: port 2")
    time.sleep(2.2)
    ata(g, "undo", timeout=60)
    time.sleep(2.2)
    check(gs.cfg == before, "gs undo: port 2")

    # hands off: a phone company's, another model, the older web page
    saves = gs.saves
    gs.cfg.update({"P271": "1", "P35": "5551234", "P47": "voip.example.com"})
    r = ata(g, "setup", timeout=30)
    check("in use by a phone company" in r.get("error", "") and "voip.example.com" in r["error"], "gs: provider, %s" % r)
    gs.cfg = dict(before, P237="https://config.example.com/x")
    check("managed remotely" in ata(g, "setup", timeout=30).get("error", ""), "gs: managed remotely")
    gs.cfg = dict(before)
    del gs.cfg["P825"]         # port 2 is picked
    check("aren't the ones DreamDial knows" in ata(g, "setup", timeout=30).get("error", ""), "gs: a setting is missing")
    gs.cfg = dict(before)
    gs.product = "HT813"
    check('says "HT813"' in ata(g, "setup", timeout=30).get("error", ""), "gs: another model")
    gs.product = "HT801V2"
    check("only has one phone port" in ata(g, "setup", timeout=30).get("error", ""), "gs: HT801 has no port 2")
    gs.product = "HT802V2"
    gs.older = True
    check("older kind of web page" in ata(g, "setup", timeout=30).get("error", ""), "gs: older web page")
    f = (ata(g, "find", {"host": "127.0.0.1"}, timeout=30).get("found") or [{}])[0]
    check(f.get("profile") is None and "older" in f.get("model", ""), "gs find: older web page = written steps")
    gs.older = False
    check(gs.saves == saves, "gs: none of those changed anything")

    # HT81x V2: port 2 (still picked) gets profile 2, the other ports stay as they are
    gs.product, gs.cfg = "HT814V2", fake_gs.factory_config(True)
    os.remove(first)            # the same network card as the HT802 above: not its backup
    old = dict(gs.cfg)
    r = ata(g, "report", timeout=30)
    check(r.get("fresh") is True and r.get("ports") == 2 and "Enable port" in r.get("bad", []), "ht81x report: %s" % r)
    r = ata(g, "setup", timeout=60)
    want = {"P401": "1", "P747": "127.0.0.1", "P4061": "dreamcast", "P4151": "1", "P4596": "1"}
    check(r.get("bad") == [] and all(gs.cfg[k] == v for k, v in want.items()), "ht81x setup: port 2, %s" % r)
    check(all(gs.cfg[k] == old[k] for k in ("P47", "P271", "P4060", "P4150", "P4595", "P4062", "P4152", "P4597")),
          "ht81x setup: the other ports untouched")
    time.sleep(2.2)
    r = ata(g, "report", timeout=30)
    check(r.get("bad") == [] and r.get("fresh") is False, "ht81x report: ready, %s" % r)
    saves = gs.saves
    gs.cfg.update({"P271": "1", "P47": "voip.example.com", "P4062": "5551234"})     # port 3, profile 1
    r = ata(g, "setup", timeout=30)
    check("Profile 1 is signed in" in r.get("error", "") and gs.saves == saves, "ht81x: provider on port 3, %s" % r)
    kept = dict(gs.cfg)
    gs.cfg.update({"P271": "0", "P47": "", "P401": "1", "P731": "1", "P747": "voip.example.com", "P4061": ""})
    del gs.cfg["P4152"]         # port 3 doesn't say which profile it uses
    r = ata(g, "setup", timeout=30)
    check("Profile 2 is signed in" in r.get("error", "") and gs.saves == saves, "ht81x: port 3, no profile, %s" % r)
    gs.cfg = kept
    gs.cfg.update({"P271": "0", "P47": "", "P4062": ""})
    undone = ata(g, "undo", timeout=60)
    check(undone.get("bad") == [] and all(gs.cfg[k] == old[k] for k in want), "ht81x undo: %s" % undone)
    time.sleep(2.2)
    gs.product, gs.cfg = "HT802V2", dict(before)

    # wrong password: one try per request, and it says so
    n = gs.logins
    ata(g, "save", {"ata_pass": "wrong"})
    check("locks itself after 5" in ata(g, "report", timeout=30).get("error", ""), "gs: wrong password")
    check(gs.logins == n + 1, "gs: tried it once")
    gs.wrong = 5
    check("locked after too many" in ata(g, "report", timeout=30).get("error", ""), "gs: locked")
    gs.wrong = 0

    # written steps with Grandstream's names
    ata(g, "save", {"ata_profile": ""})
    s = ata(g, "steps").get("steps", [])
    s = {x["name"]: x["value"] for st in s for x in st["set"]}
    check(s.get("Primary SIP Server") == "127.0.0.1" and s.get("RX Gain") == "-6 dB", "gs: guide")


def test_ata_obi(g, obi):
    """The Obihai profile (src/modem/ata_obi.c) against tests/fake_obi.py."""
    sip, sp1, codec, fxs = "VS_1_VP_1_SIP_", "VS_1_VP_1_L_1_", "VS_1_CODEC_1_", "VS_1_X_FXS_%d_"
    r = ata(g, "find", {"host": "127.0.0.1"}, timeout=30)
    f = (r.get("found") or [{}])[0]
    check(f.get("model") == "Obihai OBi adapter" and f.get("profile") == "obi", "obi find: by its network card, %s" % r)
    ata(g, "save", {"ata_host": "127.0.0.1", "ata_model": f.get("model"), "ata_profile": "obi", "ata_port": 1,
                    "ata_gain": -3, "ata_impedance": "600", "ata_pass": "secret", "modem": "ata"})
    before = dict(obi.cur)
    r = ata(g, "report", timeout=30)
    check(r.get("fresh") is True and r.get("sound") is False and r.get("ports") == 2 and r.get("provider") is None,
          "obi report: not set up yet, %s" % r)
    check(r.get("firmware", "").startswith("3.2.2") and r.get("uptime") == 2 * 86400 + 3 * 3600 + 4 * 60 + 5 and
          r.get("hook") == "On Hook" and r.get("me") == "127.0.0.1", "obi report: details, %s" % r)
    names = {x["name"] for st in ata(g, "steps")["steps"] for x in st["set"]}
    missing = [b for b in r.get("bad", []) if b not in names and not b.startswith("Enable (")]
    check("ProxyServer" in r.get("bad", []) and not missing, "obi report: named as in the guide, %s" % missing)
    check(obi.saves == 0 and obi.cur == before and obi.wrong == 0, "obi report: changes nothing")

    r = ata(g, "setup", timeout=60)
    check(r.get("bad") == [] and r.get("restarting") is True, "obi setup: all took, %s" % r)
    for page, name, obj, v in ((sip, "ProxyServer", None, "127.0.0.1"), (sp1, "X_RegisterEnable", None, "false"),
                               (sp1, "AuthUserName", None, "dreamcast"), (codec, "Enable", "G711U Codec", "true"),
                               (codec, "Enable", "G711A Codec", "false"), (codec, "Enable", "G729 Codec", "false"),
                               (codec, "Enable", "telephone-event Codec", "true"), (codec, "T38Enable", None, "false"),
                               (fxs % 1, "ChannelTxGain", None, "-3"), (fxs % 2, "ChannelTxGain", None, "0")):
        check(obi.get(page, name, obj) == v, "obi setup: %s %s = %s" % (page, name, obi.get(page, name, obj)))
    check(obi.restarts == 1 and ata(g, "uptime", timeout=30).get("uptime", 1) is None, "obi: gone while it restarts")
    time.sleep(2.2)
    check(ata(g, "uptime", timeout=30).get("uptime") == 0, "obi: back")
    check(os.path.exists(os.path.join(CONFIG, "ata", "9cadef000001-original.xml")), "obi setup: first backup")
    r = ata(g, "report", timeout=30)
    check(r.get("bad") == [] and r.get("fresh") is False and r.get("sound") is False, "obi report: ready, %s" % r)
    n = obi.saves
    ata(g, "save", {"ata_gain": -9, "ata_impedance": "270+750||150nF"})
    r = ata(g, "report", timeout=30)
    check(r.get("sound") is True and r.get("bad") == ["Impedance", "ChannelTxGain"], "obi report: sound, %s" % r)
    obi.ignore = {"ChannelTxGain"}
    r = ata(g, "setup", timeout=60)
    check(r.get("bad") == ["ChannelTxGain"] and obi.get(fxs % 1, "Impedance") == "270+(750||150 nF)" and
          obi.saves == n + 1, "obi setup: read back catches it, one page sent, %s" % r)
    obi.ignore = set()
    time.sleep(2.2)
    r = ata(g, "undo", timeout=60)
    check(r.get("bad") == [] and obi.cur == before, "obi undo: exactly as before, %s" % r)
    time.sleep(2.2)

    # the second port: its calls go out on SP1 too
    ata(g, "save", {"ata_port": 2, "ata_gain": -6})
    r = ata(g, "setup", timeout=60)
    check(r.get("bad") == [] and obi.get(fxs % 2, "PrimaryLine") == "SP1 Service" and
          obi.get(fxs % 2, "ChannelTxGain") == "-6" and obi.get(fxs % 1, "ChannelTxGain") == "0", "obi setup: port 2")
    time.sleep(2.2)
    ata(g, "undo", timeout=60)
    time.sleep(2.2)
    check(obi.cur == before, "obi undo: port 2")

    # hands off
    n = obi.saves
    obi.set("VS_1_VP_1_", "SignalingProtocol", "Google Voice")
    obi.set(sp1, "AuthUserName", "${DSN}_1")
    r = ata(g, "setup", timeout=30).get("error", "")
    check("Google Voice" in r and "factory settings" in r, "obi: Google Voice, %s" % r)
    obi.cur = dict(before)
    obi.set("VS_1_VP_1_L_3_", "X_ServProvProfile", "C")
    obi.set("VS_1_VP_1_L_3_", "AuthUserName", "555")
    obi.set("VS_1_VP_3_SIP_", "ProxyServer", "voip.example.com")
    r = ata(g, "setup", timeout=30).get("error", "")
    check("SP3 is signed in" in r and "voip.example.com" in r, "obi: a phone service on SP3, %s" % r)
    obi.cur = dict(before)
    obi.cur["DM_S_", "ITSP Provisioning", "ConfigURL"] = "https://config.example.com/x"
    check("managed remotely" in ata(g, "setup", timeout=30).get("error", ""), "obi: managed remotely")
    obi.cur = dict(before)
    obi.gone = {codec}
    check("aren't the ones DreamDial knows" in ata(g, "setup", timeout=30).get("error", ""), "obi: a page is missing")
    for page in ("VS_1_VP_1_L_3_", "DM_S_"):            # another phone service, who manages it: can't tell
        obi.gone = {page}
        r = ata(g, "setup", timeout=30).get("error", "")
        check("aren't the ones DreamDial knows" in r, "obi: %s is missing, %s" % (page, r))
    obi.gone = {"VS_1_VP_3_SIP_"}
    obi.set("VS_1_VP_1_L_3_", "X_ServProvProfile", "C")
    obi.set("VS_1_VP_1_L_3_", "AuthUserName", "555")
    r = ata(g, "setup", timeout=30).get("error", "")
    check("aren't the ones DreamDial knows" in r, "obi: the page of SP3's phone service is missing, %s" % r)
    obi.cur = dict(before)
    obi.gone = set()
    obi.set("DI_S_", "ModelName", "OBi110")
    check('says "OBi110"' in ata(g, "setup", timeout=30).get("error", ""), "obi: another model")
    obi.cur = dict(before)
    menu, obi.menu = obi.menu, [p for p in obi.menu if "FXS_2" not in p]
    check("only has one phone port" in ata(g, "setup", timeout=30).get("error", ""), "obi: OBi200 has no port 2")
    obi.menu = menu
    ata(g, "save", {"ata_pass": "wrong"})
    check("refused the user name or password" in ata(g, "report", timeout=30).get("error", "") and obi.wrong == 1,
          "obi: wrong password, tried once")
    check(obi.saves == n and obi.cur == before, "obi: none of those changed anything")
    test_ata_unlock(g, obi)
    obi.close()
    check("AccessFromWAN" in ata(g, "report", timeout=30).get("error", ""), "obi: web page closed, says how to open it")


def test_ata_unlock(g, obi):
    """An OBi202 whose web page is closed on the Internet jack, unlocked from its LAN jack."""
    login = {"user": "admin", "pass": "secret"}
    find = lambda: (ata(g, "find", {"host": "127.0.0.1"}, timeout=40).get("found") or [{}])[0]
    before, n = dict(obi.cur), obi.saves
    obi.cable = obi.open = False
    f = find()
    check(f.get("profile") == "obi" and f.get("locked") is True, "obi locked: the search says so, %s" % f)
    check(ata(g, "lanside", timeout=30).get("there") is False, "obi locked: not on its LAN jack")
    check("LAN jack" in ata(g, "unlock", login, timeout=30).get("error", ""), "obi unlock: needs the cable")
    obi.cable = True
    check(ata(g, "lanside", timeout=30).get("there") is True, "obi unlock: the cable is noticed")
    obi.wrong = 0
    r = ata(g, "unlock", {"user": "admin", "pass": "nope"}, timeout=30)
    check(r.get("login") is True and obi.wrong == 1, "obi unlock: wrong login, tried once, %s" % r)
    obi.set("VS_1_VP_1_", "SignalingProtocol", "Google Voice")
    obi.set("VS_1_VP_1_L_1_", "AuthUserName", "${DSN}_1")
    r = ata(g, "unlock", login, timeout=30)
    check("Google Voice" in r.get("provider", "") and obi.saves == n, "obi unlock: Google Voice, left alone, %s" % r)
    obi.cur = dict(before)
    for page in ("VS_1_VP_1_L_2_", "DM_S_"):
        obi.gone = {page}
        r = ata(g, "unlock", login, timeout=30)
        check("aren't the ones DreamDial knows" in r.get("error", "") and obi.saves == n,
              "obi unlock: %s is missing, left alone, %s" % (page, r))
        obi.cur, obi.gone = dict(before), set()
        time.sleep(2.2 if time.time() < obi.down_until else 0)
    obi.ignore = {"AccessFromWAN"}
    restarts = obi.restarts
    check("didn't accept" in ata(g, "unlock", login, timeout=30).get("error", "") and obi.restarts == restarts,
          "obi unlock: read back catches it")
    obi.ignore = set()
    r = ata(g, "unlock", login, timeout=30)
    after = {k: v for k, v in obi.cur.items() if k[2] != "AccessFromWAN"}
    check(r.get("restarting") is True and obi.get("DM_MISC_", "AccessFromWAN") == "true" and after == before,
          "obi unlock: only that setting, %s" % r)
    check(ata(g, "lanside", timeout=30).get("there") is False, "obi unlock: gone while it restarts")
    time.sleep(2.2)
    check(ata(g, "unlock", login, timeout=30).get("already") is True and obi.restarts == restarts + 1,
          "obi unlock: twice is fine")
    obi.cable = False
    f = find()
    check(f.get("profile") == "obi" and "locked" not in f, "obi unlocked: open from the home network, %s" % f)
    folder = os.path.join(CONFIG, "ata")
    text = "".join(open(os.path.join(folder, x), errors="replace").read() for x in os.listdir(folder))
    check("AdminPassword" not in text, "obi: its password page is never in a backup")


# ---------------------------------------------------------------- VMU tab

def vmu_py_api(store, path, body):
    """dreamdial_gui.py's /api/vmu/* handlers, on a VmuStore of our own."""
    import base64
    V = sys.modules["dreamdial_vmu"]
    if path == "/api/vmu/import":
        files = []
        for f in body.get("files") or []:
            try:
                files.append((str(f["name"]), base64.b64decode(f["data"])))
            except (KeyError, TypeError, ValueError):
                pass
        vmu = str(body.get("vmu") or "")
        if vmu and store.vmu_meta(vmu) is None:
            return {"added": [], "errors": ["That VMU is gone."]}
        images = [f for f in files if os.path.splitext(f[0])[1].lower() in (".bin", ".vmu", ".dcm")]
        files = [f for f in files if f not in images]
        added, errors = store.import_files(files, vmu) if files else ([], [])
        vmus = []
        for name, data in images:
            try:
                vid, got, errs = store.import_image(name, data)
                vmus.append(vid)
                added += got
                errors += ["%s: %s" % (name, e) for e in errs]
            except ValueError as e:
                errors.append("%s: %s" % (name, e))
        return {"added": added, "errors": errors, "vmus": vmus}
    if path == "/api/vmu/delete":
        vmu, stem = V.split_id(body.get("id"))
        return {"ok": bool(stem) and store.delete(stem, vmu)}
    if path == "/api/vmu/new":
        return {"id": store.create_vmu(body.get("name"), body.get("colour"))}
    if path == "/api/vmu/edit":
        size = body.get("size")
        err = store.edit_vmu(str(body.get("vmu") or ""), name=body.get("name"), colour=body.get("colour"),
                             size=size if isinstance(size, int) and not isinstance(size, bool) else
                             (None if size is None else -1))
        return {"error": err} if err else {"ok": True, "id": body.get("vmu")}
    if path == "/api/vmu/remove":
        return {"ok": store.remove_vmu(str(body.get("vmu") or ""))}
    if path == "/api/vmu/transfer":
        return store.transfer(body.get("id"), str(body.get("to") or ""), body.get("mode"), bool(body.get("replace")))
    raise KeyError(path)


def vmu_norm(x):
    """An overview / reply with the parts that can't match taken out: the folder,
    float vs whole-second times, and the dates of saves stamped 'now'."""
    if isinstance(x, list):
        return [vmu_norm(i) for i in x]
    if not isinstance(x, dict):
        return x
    out = {}
    for k, v in x.items():
        if k == "dir":
            continue
        if k in ("sort", "mtime"):
            v = int(v)
        out[k] = vmu_norm(v)
    # stamped "now" by each side on its own, so the minute (or day) can differ
    # when a slow run crosses a boundary; the test saves' own dates are years old
    stamped_now = isinstance(out.get("sort"), int) and abs(out["sort"] - time.time()) < 2 * 86400
    if out.get("vmu_name") in ("NOVMI", "BIG", "LATE") or stamped_now:
        for k in ("date", "weekday", "sort"):
            out.pop(k, None)
    out.pop("mtime", None)
    return out


def vmu_get_raw(g, path):
    c = http.client.HTTPConnection("127.0.0.1", g.port, timeout=10)
    c.request("GET", path, headers={"X-Token": g.token})
    r = c.getresponse()
    data = r.read()
    c.close()
    return r.status, r.getheader("Content-Type"), r.getheader("Content-Disposition") or "", data


def test_vmu(g):
    import base64
    import datetime
    import shutil
    import struct
    sys.path.insert(0, PYAPP)
    import dreamdial_vmu as V
    cdir = os.path.join(CONFIG, "vmu") if g.wine else os.path.join(g.tmp, "data", "dreamdial", "vmu")
    pdir = os.path.join(g.tmp, "py-vmu")
    shutil.rmtree(cdir, ignore_errors=True)
    py = V.VmuStore(pdir)
    py.ensure()

    def both(path, body, what):
        st, c = g.request("POST", path, body, timeout=30)
        p = vmu_py_api(py, path, json.loads(json.dumps(body)))
        p = json.loads(json.dumps(p))
        if c.get("ok") is False:        # the C one also says why
            check(c.pop("error", ""), "%s: says why" % what)
        check(st == 200 and vmu_norm(c) == vmu_norm(p), "%s: C %s, Python %s" % (what, c, p))
        return c

    def same_times():
        """Each side stamps its own files "now": a run crossing a second would sort and
        date them differently. Give both the C side's time, in whole seconds."""
        for d, _, names in os.walk(cdir):
            for n in names:
                a = os.path.join(d, n)
                b = os.path.join(pdir, os.path.relpath(a, cdir))
                t = int(os.stat(a).st_mtime)
                os.utime(a, (t, t))
                if os.path.exists(b):
                    os.utime(b, (t, t))

    def same_overview(what):
        same_times()
        st, c = g.request("GET", "/api/vmu")
        p = json.loads(json.dumps(py.overview()))
        check(st == 200 and vmu_norm(c) == vmu_norm(p), "overview after %s:\n C %s\n P %s" % (what, c, p))
        return c

    st, r = g.request("GET", "/api/vmu")
    check(st == 200 and r["vmus"] == [] and r["saves"] == [] and r["blocks"] == 0, "empty overview %s" % r)

    # files from the PC
    saves = os.path.join(HERE, "vmu-saves")

    def f(name, data):
        return {"name": name, "data": base64.b64encode(data).decode()}

    def rd(name):
        with open(os.path.join(saves, name), "rb") as fh:
            return fh.read()

    def header(short, long, frames=0):
        h = bytearray(0x80)
        h[0:16] = short.ljust(16, b" ")
        h[16:48] = long.ljust(32, b" ")
        struct.pack_into("<HHH", h, 0x40, frames, 8, 0)
        return bytes(h) + bytes(512 * frames)

    when = datetime.datetime(2026, 12, 17, 9, 5, 7)
    jp = header("ﾃｽﾄ　セーブ".encode("shift_jis"), b"\x82\xa0\x82\xa2\x81\x3f\x85\x40 \xff end", 1) + bytes(600)
    big = header(b"BIG", b"a big one") + bytes(150 * 512)
    game2 = bytes(512) + header(b"GAME TWO", b"another mini-game") + bytes(1024)
    dci = V.make_dci(jp, "JAPAN", when)
    image = V.make_vmu_image([
        {"vms": header(b"IMG ONE", b"in an image"), "vmu_name": "IMGONE", "when": when, "game": False, "protected": True},
        {"vms": game2, "vmu_name": "IMGGAME", "when": when, "game": True, "protected": False}])
    dcm = V._swap32(image)
    files = [f("ANIMSAVE.VMS", rd("ANIMSAVE.VMS")), f("ANIMSAVE.VMI", rd("ANIMSAVE.VMI")),
             f("icondata.vms", rd("ICONDATA.VMS")), f("ICONDATA.VMI", rd("ICONDATA.VMI")),
             f("MYGAME.VMI", rd("MYGAME.VMI")), f("MYGAME.VMS", rd("MYGAME.VMS")),
             f("japan.dci", dci), f("NOVMI.VMS", header(b"NO VMI", b"guessed")),
             f("LONELY.VMI", rd("MYGAME.VMI")), f("notes.txt", b"hello"), f("short.dci", b"\x33" * 40),
             f("bad.dci", b"\x44" * 600), f("SHORTVMI.VMS", b"x" * 600), f("SHORTVMI.VMI", b"x" * 10),
             {"name": "broken.VMS", "data": "QQ"}, f("BIG.VMS", big),
             f("GAME2.VMS", game2), f("GAME2.VMI", V.make_vmi("GAME2", "GAME2", len(game2), when, True)),
             f("My_Old__Card.bin", image), f("nexus.DCM", dcm), f("half.bin", image[:1000])]
    r = both("/api/vmu/import", {"files": files, "vmu": ""}, "import into Unsorted")
    check(len(r.get("added", [])) == 11 and len(r.get("vmus", [])) == 2 and len(r.get("errors", [])) == 6,
          "import counts %s" % r)
    # a .VMS on its own is added, marked; its .VMI added later puts the real name back
    late = header(b"LATE", b"vmi comes later") + bytes(512)
    r = both("/api/vmu/import", {"files": [f("LATE.VMS", late)], "vmu": ""}, "lone .VMS")
    ov = same_overview("lone .VMS")
    got = [s for s in ov["saves"] if s["vmu_name"] == "LATE"]
    check(got and got[0]["no_vmi"] is True, "lone .VMS marked: missing .VMI")
    r = both("/api/vmu/import", {"files": [f("LATE.VMI", V.make_vmi("LATE", "LATE_REAL_01", len(late), when))],
                                 "vmu": ""}, "its .VMI later")
    ov = same_overview("its .VMI later")
    got = [s for s in ov["saves"] if s["vmu_name"] == "LATE_REAL_01"]
    check(len(r.get("added", [])) == 1 and got and got[0]["no_vmi"] is False and got[0]["date"] == "2026-12-17 09:05"
          and not [s for s in ov["saves"] if s["vmu_name"] == "LATE"], "the .VMI put the real name and date back")
    both("/api/vmu/delete", {"id": got[0]["id"] if got else "x"}, "delete the late one")
    ov = same_overview("import")
    jps = [s for s in ov["saves"] if s["vmu_name"] == "JAPAN"]
    check(jps and jps[0]["short"] == "ﾃｽﾄ セーブ" and jps[0]["long"].startswith("あい\ufffd?\ufffd@"),
          "Shift-JIS text: %s" % (jps[:1],))
    both("/api/vmu/import", {"files": files[:2], "vmu": "Nowhere"}, "import into a missing VMU")

    # VMUs
    both("/api/vmu/new", {"name": "  Main   card!\u00e9 ", "colour": "blue"}, "new VMU")
    # a name in use gets a number (the Python version allowed two the same)
    st, r = g.request("POST", "/api/vmu/new", {"name": "main card!", "colour": "purple"})
    check(st == 200 and r == {"id": "main-card-2"}, "new VMU, same name: %s" % r)
    check(py.create_vmu("main card! 2", "purple") == "main-card-2", "same folder on the Python side")
    both("/api/vmu/new", {}, "new VMU, no name")
    # a rename takes the folder along (the Python version left it)
    st, r = g.request("POST", "/api/vmu/edit", {"vmu": "VMU", "name": "Spare", "colour": "rose"})
    check(r == {"ok": True, "id": "Spare"} and not os.path.exists(os.path.join(cdir, "VMU")), "rename + colour: %s" % r)
    py.edit_vmu("VMU", name="Spare", colour="rose")
    os.rename(os.path.join(pdir, "VMU"), os.path.join(pdir, "Spare"))
    both("/api/vmu/edit", {"vmu": "Spare", "colour": "plaid"}, "bad colour")
    both("/api/vmu/edit", {"vmu": "Spare", "size": 201}, "bad size")
    both("/api/vmu/edit", {"vmu": "Spare", "size": True}, "size true")
    both("/api/vmu/edit", {"vmu": "nope", "name": "x"}, "edit a missing VMU")
    both("/api/vmu/edit", {"vmu": "Spare", "size": 241}, "size 241")
    same_overview("VMUs")
    st, r = g.request("POST", "/api/vmu/edit", {"vmu": "Spare", "name": "MAIN CARD!"})
    check(r == {"ok": True, "id": "MAIN-CARD-3"} or r == {"ok": True, "id": "MAIN-CARD"}, "rename to a used name: %s" % r)
    st, ov = g.request("GET", "/api/vmu")
    check("MAIN CARD! 3" in [v["name"] for v in ov["vmus"]], "it got a number: %s" % [v["name"] for v in ov["vmus"]])
    st, r = g.request("POST", "/api/vmu/edit", {"vmu": r.get("id"), "name": "Spare"})
    check(r == {"ok": True, "id": "Spare"}, "and back: %s" % r)
    st, r = g.request("POST", "/api/vmu/edit", {"vmu": "Spare", "name": "spare"})
    low = "Spare" if g.wine else "spare"        # Windows: the same folder, so it stays
    check(r == {"ok": True, "id": low}, "only the case changed: %s" % r)
    st, ov = g.request("GET", "/api/vmu")
    check("spare" in [v["name"] for v in ov["vmus"]], "the name's case changed")
    st, r = g.request("POST", "/api/vmu/edit", {"vmu": low, "name": "Spare"})
    check(r == {"ok": True, "id": "Spare"}, "case back: %s" % r)
    if not g.wine and os.getuid():
        os.chmod(cdir, 0o555)
        st, r = g.request("POST", "/api/vmu/edit", {"vmu": "Spare", "name": "Other"})
        os.chmod(cdir, 0o755)
        check("rename the VMU's folder" in r.get("error", ""), "folder can't move: %s" % r)
    same_overview("renames")

    # moving and copying
    both("/api/vmu/transfer", {"id": "ANIMSAVE", "to": "Main-card", "mode": "copy"}, "copy")
    both("/api/vmu/transfer", {"id": "ANIMSAVE", "to": "Main-card", "mode": "copy"}, "copy: clash")
    both("/api/vmu/transfer", {"id": "ANIMSAVE", "to": "Main-card", "mode": "move", "replace": True}, "move, replace")
    both("/api/vmu/transfer", {"id": "MYGAME", "to": "Main-card", "mode": "move"}, "game in")
    both("/api/vmu/transfer", {"id": "GAME2", "to": "Main-card", "mode": "copy"}, "second game refused")
    both("/api/vmu/transfer", {"id": "BIG", "to": "Main-card", "mode": "copy"}, "big copy in")
    both("/api/vmu/import", {"files": [f("BIG2.VMS", big)], "vmu": "Main-card"}, "doesn't fit")
    both("/api/vmu/edit", {"vmu": "Main-card", "size": 0}, "no limit")
    both("/api/vmu/import", {"files": [f("BIG2.VMS", big)], "vmu": "Main-card"}, "fits now")
    both("/api/vmu/edit", {"vmu": "Main-card", "size": 200}, "too full to shrink")
    both("/api/vmu/transfer", {"id": "Main-card/BIG", "to": "", "mode": "move"}, "back to Unsorted")
    both("/api/vmu/transfer", {"id": "Main-card/BIG", "to": "Main-card", "mode": "move"}, "gone save")
    both("/api/vmu/transfer", {"id": "JAPAN", "to": "JAPAN", "mode": "copy"}, "to == from")
    both("/api/vmu/transfer", {"id": "JAPAN", "to": "Gone", "mode": "copy"}, "missing VMU")
    both("/api/vmu/transfer", {"id": "../JAPAN", "to": "", "mode": "copy"}, "bad id")
    both("/api/vmu/transfer", {"id": "JAPAN", "to": "Main-card", "mode": "teleport"}, "bad mode")
    both("/api/vmu/delete", {"id": "NOVMI"}, "delete")
    both("/api/vmu/delete", {"id": "NOVMI"}, "delete again")
    ov = same_overview("moves")

    # downloads
    def py_file(sid, fmt):
        vmu, stem = V.split_id(sid)
        return py.export(stem, fmt, vmu)

    same_times()
    for s in ov["saves"]:
        for fmt in ("vms", "vmi", "dci"):
            st, ctype, disp, data = vmu_get_raw(g, "/vmu/file/%s.%s" % (s["id"], fmt))
            name, mime, pdata = py_file(s["id"], fmt)
            check(st == 200 and data == pdata and ctype == mime and disp == 'attachment; filename="%s"' % name,
                  "download %s.%s (%s %s)" % (s["id"], fmt, ctype, disp))
        st, ctype, _, data = vmu_get_raw(g, "/vmu/icon/%s.gif" % s["id"])
        vmu, stem = V.split_id(s["id"])
        pgif = py.icon(stem, vmu=vmu)
        check((st == 200 and data == pgif and ctype == "image/gif") if pgif else st == 404,
              "icon %s: %s" % (s["id"], st))
    check(vmu_get_raw(g, "/vmu/file/NOVMI.vms")[0] == 404, "missing save -> 404")
    check(vmu_get_raw(g, "/vmu/file/JAPAN.exe")[0] == 404, "unknown format -> 404")

    def mask(img):          # the root block's "formatted at" time is now
        b = bytearray(img)
        b[255 * 512 + 0x30:255 * 512 + 0x38] = bytes(8)
        return bytes(b)

    for v in ov["vmus"]:
        st, ctype, disp, data = vmu_get_raw(g, "/vmu/image/%s.bin" % v["id"])
        try:
            pname, pdata = py.export_image(v["id"])
            check(st == 200 and mask(data) == mask(pdata) and disp == 'attachment; filename="%s"' % pname,
                  "whole VMU %s (%s)" % (v["id"], disp))
        except ValueError as e:
            check(st == 409 and json.loads(data) == {"error": str(e)}, "whole VMU %s refused: %s" % (v["id"], data))
    check(vmu_get_raw(g, "/vmu/image/Nope.bin")[0] == 404, "missing VMU image -> 404")
    st, _, _, img = vmu_get_raw(g, "/vmu/image/My-Old-Card.bin")
    both("/api/vmu/import", {"files": [f("round trip.vmu", img)]}, "whole VMU back in")

    st, ctype, _, png = vmu_get_raw(g, "/vmu-art/vmu-aqua.png")
    check(st == 200 and ctype == "image/png" and png[:4] == b"\x89PNG", "VMU picture")
    check(vmu_get_raw(g, "/vmu-art/vmu-plaid.png")[0] == 404, "unknown VMU picture -> 404")

    both("/api/vmu/remove", {"vmu": "Main-card"}, "remove a VMU")
    both("/api/vmu/remove", {"vmu": "Main-card"}, "remove it again")
    same_overview("remove")
    check(not os.path.exists(os.path.join(cdir, "Main-card")), "VMU folder gone")


def test_twice(g, exe, fake):
    """Started again: the one that's open stays the only one."""
    cmd = (["wine"] if g.wine else []) + [exe, "--no-window", "--home", DREAMDIAL, "--core", fake]
    r = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, env=g.env, text=True, timeout=40)
    check(r.returncode == 0 and "DreamDial is already open." in r.stdout and "DreamDial UI" not in r.stdout,
          "a second start: %r" % r.stdout)
    st, r = g.request("POST", "/api/show", {"window": False})
    check(st == 200 and r.get("ok") is True, "show: answers")
    check(g.request("POST", "/api/show", {}, token=False)[0] == 403, "show: needs the token")


def test_unsaved(g):
    """Settings that can't be written: said, not hidden."""
    if g.wine or os.geteuid() == 0:
        return
    os.chmod(CONFIG, 0o500)
    try:
        st, r = g.request("POST", "/api/settings", {"verbose": False})
        check("can't be saved" in r.get("error", "") and r["settings"].get("unsaved") is True, "unsaved: %s" % r.get("error"))
    finally:
        os.chmod(CONFIG, 0o700)
    st, r = g.request("POST", "/api/settings", {"verbose": True})
    check("error" not in r and "unsaved" not in r["settings"] and read_settings()[0]["verbose"] is True, "saved again")


def test_damaged(exe, fake, tmp, wine, spa):
    """Damaged settings and play history: kept under another name, never written over."""
    broken = {"settings.json": b'{"dcnow_name": "Tester", "dial_tone": "uk", "verb',
              "playtime.json": b'{"sessions": [{"start": 1700000000, "end": 1700003600, "game": "Quake III'}
    for name, data in broken.items():
        with open(os.path.join(CONFIG, name), "wb") as f:
            f.write(data)
    g = Gui(exe, fake, tmp, wine, spa)
    try:
        ev = g.events()
        snap = ev.wait(lambda e: e["type"] == "snapshot")
        log = json.dumps(snap["log"])
        check("settings file was damaged" in log and "play history was damaged" in log, "damaged files: said in the log")
        check(snap["settings"]["setup_done"] is True, "damaged settings: no first-time setup")
        g.request("POST", "/api/settings", {"accent": "blue"})
        g.mode("call")
        g.request("POST", "/api/start", {})
        ev.state("connected")
        check("--vmu-blue" in g.engine_args(), "blue: told to the engine")
        g.request("POST", "/api/settings", {"accent": "orange"})
        time.sleep(0.5)
        check("vmu-blue 0" in g.engine_args(), "back to orange during a call: told at once")
        g.request("POST", "/api/settings", {"accent": "blue"})
        g.request("POST", "/api/stop", {})
        ev.state("stopped", 10)
        ev.close()
        for name, data in broken.items():
            with open(os.path.join(CONFIG, name + ".damaged"), "rb") as f:
                check(f.read() == data, name + ": the damaged file is kept as it was")
        check(read_settings()[0]["accent"] == "blue", "settings are saved again after that")
    finally:
        g.proc.kill()
        g.proc.wait()
    # a folder with no room for it: nothing is written over
    if not wine and os.geteuid() != 0:
        path = os.path.join(CONFIG, "settings.json")
        with open(path, "wb") as f:
            f.write(broken["settings.json"])
        for i in range(1, 100):
            open(path + ".damaged" + (str(i) if i > 1 else ""), "ab").close()
        g = Gui(exe, fake, tmp, wine, spa)
        try:
            st, r = g.request("POST", "/api/settings", {"verbose": True})
            check(r["settings"].get("unsaved") is True, "damaged and in the way: says it isn't saved")
            with open(path, "rb") as f:
                check(f.read() == broken["settings.json"], "damaged and in the way: left alone")
        finally:
            g.proc.kill()
            g.proc.wait()


def test_tab(exe, fake, tmp, wine, spa):
    """A browser tab: asleep in a call = the call goes on; closed = DreamDial stops."""
    if wine:
        return
    def one(closed):
        home = os.path.join(tmp, "tab-closed" if closed else "tab-asleep")      # its own settings: two at once
        os.mkdir(home)
        t0 = time.time()
        g = Gui(exe, fake, home, wine, spa)
        try:
            ev = g.events()
            ev.wait(lambda e: e["type"] == "snapshot")
            g.mode("call")
            g.request("POST", "/api/start", {})
            ev.state("connected")
            time.sleep(max(0, t0 + 31 - time.time()))       # START_GRACE_MS
            if closed:
                st, r = g.request("POST", "/api/bye?t=" + g.token, {}, token=False)
                check(st == 200, "goodbye taken (got %s)" % st)
            ev.close()
            g.window.shutdown(socket.SHUT_RDWR)
            try:
                g.proc.communicate(timeout=30)              # IDLE_QUIT_MS + 10 s
                quit_ = True
            except subprocess.TimeoutExpired:
                quit_ = False
            check(quit_ == closed, "tab %s in a call: quit = %s" % ("closed" if closed else "asleep", quit_))
        finally:
            if g.proc.poll() is None:
                g.proc.kill()
                g.proc.wait()

    both = [threading.Thread(target=one, args=(c,)) for c in (False, True)]
    for t in both:
        t.start()
    for t in both:
        t.join()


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


class FakeFeeds:
    """The four web feeds, made up (no real players), on 127.0.0.1."""
    ICS = "\r\n".join([
        "BEGIN:VCALENDAR", "BEGIN:VTIMEZONE", "TZID:America/New_York", "BEGIN:DAYLIGHT", "TZOFFSETFROM:-0500",
        "TZOFFSETTO:-0400", "DTSTART:19700308T020000", "RRULE:FREQ=YEARLY;BYMONTH=3;BYDAY=2SU", "END:DAYLIGHT",
        "BEGIN:STANDARD", "TZOFFSETFROM:-0400", "TZOFFSETTO:-0500", "DTSTART:19701101T020000",
        "RRULE:FREQ=YEARLY;BYMONTH=11;BYDAY=1SU", "END:STANDARD", "END:VTIMEZONE",
        "BEGIN:VEVENT", "DTSTART;TZID=America/New_York:20261104T210000",
        "DTEND;TZID=America/New_York:20261104T223000", "RRULE:FREQ=WEEKLY;BYDAY=WE", "UID:night@x",
        "SUMMARY:Game Night: Quake III Arena",
        "DESCRIPTION:Join us <a href=\"https://www.google.com/url?q=https%3A%2F%2Fexample.com%2Fq3&amp;sa=D\">here</a>",
        "END:VEVENT", "END:VCALENDAR", ""])
    PAGE = ('<div id="player-list-offline"><div class="player-card group x">'
            '<img src="/static/gravatar/a.png" alt="" class="h-14" /><h3 class="truncate">Tester_One</h3>'
            '<span class="shrink-0">ca</span><p class="player-card__level truncate">Addict</p>'
            '<p>Last seen 5 minutes ago</p>'
            '<img src="/static/img/games/covers/US/Q3.jpg" alt="Quake III Arena" title="Quake III Arena" />'
            '<img src="/static/img/games/covers/US/NEWONE.jpg" alt="A New One" title="A New One" />'
            '</div></div>')
    USERS = {"users": [{"username": "Tester_Two", "current_game": "Q3", "current_game_display": "Quake III Arena",
                        "flag": "gb", "level": "Regular", "avatar": "//example.com/b.png",
                        "recent_games": [{"id": "Q3", "description": "Quake"}]}]}
    SYL = "<html><b>Altimira</b> 2 hunters online 1 team active<br>Total Hunters Online: 2</html>"
    PI_ID = "ab" * 32           # what the fake DreamPi on "port 1998" answers
    GRAVATAR_EMAIL = "me@example.com"

    def __init__(self):
        from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
        feeds = self
        self.down = False
        self.page_down = False  # only the Dreamcast Now page, as on 2026-12-27
        self.releases = None    # GitHub's list for the update check; None = 404, like a repo without releases
        self.hits = {}
        self.profiles = {}      # Dreamcast Now ID -> {"username", "email_hash"}
        self.posts = []

        class H(BaseHTTPRequestHandler):
            def log_message(self, *a):
                pass

            def reply(self, st, body, cookie=None):
                data = (body or "nope").encode()
                self.send_response(st)
                if cookie:
                    self.send_header("Set-Cookie", cookie)
                self.send_header("Content-Length", str(len(data)))
                self.end_headers()
                self.wfile.write(data)

            def do_GET(self):
                name = self.path.lstrip("/")
                feeds.hits[name] = feeds.hits.get(name, 0) + 1
                if feeds.down or (feeds.page_down and name == "dcnow"):
                    return self.reply(500, "down")
                if name.startswith("configure/"):
                    p = feeds.profile(name.split("/")[1])
                    form = ('<form><input type="hidden" name="csrfmiddlewaretoken" value="TOK123">'
                            '<input type="text" name="username" value="%s">'
                            '<input type="hidden" name="email_hash" value="%s"></form>'
                            % (html.escape(p["username"]), p["email_hash"]))
                    return self.reply(200, form, "csrftoken=COOKIE1; expires=Thu, 16 Dec 2027 10:00:00 GMT; Path=/")
                if name.startswith("gravatar/"):
                    good = hashlib.md5(feeds.GRAVATAR_EMAIL.encode()).hexdigest()
                    return self.reply(200 if name == "gravatar/" + good else 404, "img")
                if name == "dreampi":
                    return self.reply(200, json.dumps({"mac_address": feeds.PI_ID.upper()}))
                body = {"sylverant": feeds.SYL, "dcnow": feeds.PAGE, "users.json": json.dumps(feeds.USERS),
                        "events.ics": feeds.ICS,
                        "releases.json": None if feeds.releases is None else json.dumps(feeds.releases)}.get(name)
                self.reply(200 if body is not None else 404, body)

            def do_POST(self):
                name = self.path.lstrip("/")
                n = int(self.headers.get("Content-Length") or 0)
                form = urllib.parse.parse_qs(self.rfile.read(n).decode(), keep_blank_values=True)
                feeds.posts.append((name, dict(self.headers), form))
                ok = ("csrftoken=COOKIE1" in (self.headers.get("Cookie") or "")
                      and self.headers.get("X-Requested-With") == "XMLHttpRequest"
                      and self.headers.get("Origin") == "http://dreamcast.online"
                      and self.headers.get("Referer") == "http://dreamcast.online/now/configure/"
                      and form.get("csrfmiddlewaretoken") == ["TOK123"])
                if not name.startswith("configure/") or not ok:
                    return self.reply(403, "CSRF verification failed")
                user = form.get("username", [""])[0]
                if user == "bad":
                    return self.reply(200, '<ul class="errorlist nonfield"><li>Name not allowed &amp; such</li></ul>')
                if user != "taken":         # the real site silently keeps the old name
                    feeds.profiles[name.split("/")[1]] = {"username": user,
                                                          "email_hash": form.get("email_hash", [""])[0]}
                self.reply(200, "{}")

        self.srv = ThreadingHTTPServer(("127.0.0.1", 0), H)
        self.base = "http://127.0.0.1:%d" % self.srv.server_address[1]
        threading.Thread(target=self.srv.serve_forever, daemon=True).start()

    def profile(self, dc_id):
        return self.profiles.get(dc_id, {"username": "Unnamed_" + dc_id[:6], "email_hash": ""})

    def close(self):
        self.srv.shutdown()
        self.srv.server_close()


PLAY_SESSIONS = []          # written as playtime.json before the app starts (see main)


def make_play_sessions():
    now = int(time.time())
    out = []
    for days, secs, game, gid, speed in ((0, 1800, "Quake III Arena", "Q3", "44000"), (1, 600, "ChuChu Rocket!", "", ""),
                                         (1, 20, "Too Short", "", ""), (3, 7200, "Phantasy Star Online", "PSO", " 31200"),
                                         (40, 900, "", "", ""), (400, 100, "Old One", "", "")):
        start = now - days * 86400 - 4 * 3600
        out.append({"start": start, "end": start + secs, "game": game, "gid": gid, "speed": speed, "how": "ended"})
    return out


def test_dcnow(g, feeds):
    sys.path.insert(0, PYAPP)
    import dreamdial_games as GAMES
    st, r = g.request("GET", "/api/playtime")
    want = json.loads(json.dumps(GAMES.playtime_summary(PLAY_SESSIONS)))
    check(st == 200 and r == want, "playtime: same as Python's summary\n  C: %s\n  P: %s" % (
        json.dumps(r)[:600], json.dumps(want)[:600]))

    st, r = g.request("POST", "/api/gravatar", {"email": "  "})
    check(r == {"error": "Enter an email first."}, "gravatar: asks for an email")
    st, r = g.request("POST", "/api/gravatar", {"email": " Me@Example.com "})
    h = hashlib.md5(b"me@example.com").hexdigest()
    check(r == {"registered": True, "image": "https://www.gravatar.com/avatar/%s?s=160&d=404" % h},
          "gravatar: registered, %r" % (r,))
    st, r = g.request("POST", "/api/gravatar", {"email": "nobody@example.com"})
    check(r == {"registered": False}, "gravatar: none -> 404 -> not registered")
    # a player's picture for the legacy window: 302 while it's fetched, then the picture
    for hsh, want in ((h, 200), ("0" * 32, 404), ("../x", 404)):
        for _ in range(50):
            got = vmu_get_raw(g, "/avatar/" + hsh)
            if got[0] != 302:
                break
            time.sleep(0.1)
        check(got[0] == want and (want != 200 or got[3] == b"img"), "avatar %s: %r" % (hsh, got))

    st, r = g.request("POST", "/api/dcnow/profile", {})
    check(st == 200 and r.get("username", "").startswith("Unnamed_") and r.get("email_hash") == "",
          "profile: read from the configure page, %r" % (r,))

    st, r = g.request("POST", "/api/profile", {"username": "  ", "email": "x@y.z"})
    check(r == {"error": "Enter a username first."} and read_settings()[0].get("email") == "x@y.z",
          "save profile: needs a name (email still kept)")
    st, r = g.request("POST", "/api/profile", {"username": " DreamFan ", "email": "Me@Example.com"})
    check(r == {"ok": True}, "save profile: ok %r" % (r,))
    saved = [p for p in feeds.profiles.values() if p["username"] == "DreamFan"]
    check(saved and saved[0]["email_hash"] == h, "save profile: the site got the name and the email's MD5")
    check(read_settings()[0].get("username") == "DreamFan", "save profile: kept in settings")
    st, r = g.request("POST", "/api/profile", {"username": "", "email": ""})
    check(r == {"error": "Enter a username first."} and read_settings()[0].get("username") == "DreamFan"
          and read_settings()[0].get("email") == "Me@Example.com", "save profile: empty boxes don't wipe what's saved")
    g.request("POST", "/api/settings", {"username": ""})
    st, r = g.request("POST", "/api/dcnow/profile", {})
    check(r.get("username") == "DreamFan" and r.get("settings", {}).get("username") == "DreamFan"
          and read_settings()[0].get("username") == "DreamFan", "profile: a name only the site knows is saved here too")
    st, r = g.request("POST", "/api/dcnow/profile", {})
    check(r.get("username") == "DreamFan" and "settings" not in r, "profile: a saved name is left alone")
    st, r = g.request("POST", "/api/profile", {"username": "taken", "email": ""})
    check("didn't keep the name 'taken' (it still shows 'DreamFan')" in r.get("error", ""), "save profile: name taken, %r" % (r,))
    st, r = g.request("POST", "/api/profile", {"username": "bad", "email": ""})
    check(r == {"error": "Name not allowed & such"}, "save profile: the form's error, %r" % (r,))

    mac_id = hashlib.sha256(b"AA:BB:CC:DD:EE:F0").hexdigest()
    feeds.profiles[mac_id] = {"username": "PiUser", "email_hash": ""}
    st, r = g.request("POST", "/api/dcnow/id", {"from": "aa-bb-cc-dd-ee-f0"})
    check(r.get("id") == mac_id and r.get("own_id") is False and r.get("source") == "MAC address"
          and r.get("profile") == {"username": "PiUser", "email_hash": ""} and r.get("running") is False,
          "ID from a MAC, %r" % ({k: v for k, v in r.items() if k != "settings"},))
    check(r.get("settings", {}).get("username") == "PiUser" and read_settings()[0].get("dcnow_id") == mac_id,
          "ID from a MAC: its name taken over, saved")
    st, r = g.request("POST", "/api/dcnow/id", {"from": "127.0.0.1"})
    check(r.get("id") == feeds.PI_ID and r.get("source") == "DreamPi at 127.0.0.1"
          and r["settings"]["username"] == "PiUser", "ID from a DreamPi (Unnamed_ name not taken), %r" % (r.get("source"),))
    st, r = g.request("POST", "/api/dcnow/id", {"from": "my pi!"})
    check(r.get("error", "").startswith("Type the DreamPi's IP address"), "ID: a bad address")
    st, r = g.request("POST", "/api/dcnow/id", {"reset": True})
    check(r.get("own_id") is True and r.get("source") == "this PC" and read_settings()[0].get("dcnow_id") == "",
          "ID: back to this PC's")
    own = r.get("id")

    feeds.down = True
    st, r = g.request("POST", "/api/gravatar", {"email": "a@b.c"})
    check(r == {"error": "couldn't reach gravatar.com (HTTP Error 500)"}, "gravatar down: %r" % (r,))
    st, r = g.request("POST", "/api/dcnow/profile", {})
    check(r == {"error": "couldn't reach Dreamcast Now (HTTP Error 500)"}, "Dreamcast Now down: %r" % (r,))
    feeds.down = False

    # a call: the name goes to Dreamcast Now, which also says what we play
    g.request("POST", "/api/profile", {"username": "Tester_Two", "email": ""})
    ev = g.events()
    ev.wait(lambda e: e["type"] == "snapshot")
    g.mode("quake")
    g.request("POST", "/api/start", {})
    ev.state("connected")
    seen = {"games": [], "lines": []}      # the game, the learning and the push come in any order

    def note(e):
        if e["type"] == "info" and e["key"] == "game":
            seen["games"].append(e["value"])
        elif e["type"] == "log":
            seen["lines"].append(e["line"])
        return (seen["games"] and any(l.startswith("(learned") for l in seen["lines"])
                and any("your name" in l for l in seen["lines"]))
    ev.wait(note, what="game + learned + profile push")
    check(seen["games"][:1] == ["Quake III Arena"], "watch: the game from Dreamcast Now %r" % (seen["games"],))
    check("(learned: master.q3.example.net = Quake III Arena)\n" in seen["lines"], "watch: server learned")
    check("Dreamcast Now: your name 'Tester_Two' is saved.\n" in seen["lines"],
          "profile pushed after connecting %r" % (seen["lines"],))
    check(feeds.profiles.get(own, {}).get("username") == "Tester_Two", "pushed for this PC's ID")
    cfg = g.unix(CONFIG) if g.wine else CONFIG
    with open(os.path.join(cfg, "learned_games.json")) as f:
        check(json.load(f).get("master.q3.example.net") == "Quake III Arena", "learned_games.json saved")
    with open(os.path.join(cfg, "playtime.json")) as f:
        last = json.load(f)["sessions"][-1]
    check(last["game"] == "Quake III Arena" and last["gid"] == "Q3" and last["speed"] == "46667" and last["how"] == "",
          "play log: the open session, %r" % (last,))
    g.request("POST", "/api/stop", {})
    ev.wait(lambda e: e["type"] == "state" and e["state"] == "stopped" and e["running"] is False, what="stopped")
    ev.close()
    with open(os.path.join(cfg, "playtime.json")) as f:
        ss = json.load(f)["sessions"]
    check(len(ss) == len(PLAY_SESSIONS), "play log: a call under 30 s isn't kept (%d sessions)" % len(ss))
    g.mode("call")


def test_feeds(g, feeds):
    feeds.hits = {}
    st, r = g.request("GET", "/api/sylverant")
    check(st == 200 and r == {"total": 2, "ships": [["Altimira", 2, 1]]}, "sylverant: ships and total, %r" % (r,))

    st, r = g.request("GET", "/api/games")
    rows = {x["id"]: x for x in r.get("games", [])}
    check(st == 200 and r.get("popularity") is True, "games: live popularity")
    check(r.get("updated") == "2026-12-02" and len(rows) > 100, "games: the shipped list (%d)" % len(rows))
    q3 = rows.get("Q3", {})
    check(q3.get("now") == 1 and q3.get("day") == 2 and q3.get("week") == 2, "games: Quake counts %r" % (
        [q3.get(k) for k in ("now", "day", "week", "month")],))
    check(rows.get("NEWONE", {}).get("name") == "A New One", "games: a game only Dreamcast Now knows")
    check(r.get("tracking_since"), "games: tracking since " + str(r.get("tracking_since")))
    hist = os.path.join(g.unix(CONFIG) if g.wine else CONFIG, "popularity.json")
    check(os.path.exists(hist) and "Q3" in open(hist).read(), "games: popularity history saved")

    st, r = g.request("GET", "/api/players")
    on, off = r.get("online", []), r.get("offline", [])
    check(len(on) == 1 and on[0]["name"] == "Tester_Two" and on[0]["activity"] == "Playing Quake III Arena"
          and on[0]["flag"] == "\U0001F1EC\U0001F1E7" and on[0]["avatar"] == "https://example.com/b.png",
          "players: online from users.json, %r" % (on[:1],))
    check(len(off) == 1 and off[0]["name"] == "Tester_One" and off[0]["avatar"] == "https://dreamcast.online/static/gravatar/a.png"
          and off[0]["cover"].endswith("/Q3.jpg") and len(off[0].get("days", [])) == 1, "players: offline cards, %r" % (off[:1],))
    check(feeds.hits.get("dcnow") == 1 and feeds.hits.get("users.json") == 1, "players: the page reused (cached) %r" % feeds.hits)

    st, r = g.request("GET", "/api/events?from=2026-11-01T00:00:00Z&to=2026-11-20T00:00:00%2B00:00")
    evs = r.get("events", [])
    check([e["start"] for e in evs] == ["2026-11-05T02:00:00+00:00", "2026-11-12T02:00:00+00:00",
                                        "2026-11-19T02:00:00+00:00"], "events: weekly over the clock change %r" % (
        [e.get("start") for e in evs],))
    check(evs and evs[0]["game"] == "Q3" and evs[0]["links"] == [{"text": "here", "url": "https://example.com/q3"}]
          and evs[0]["repeat"] is True and r.get("source") == "Dreamcast Live calendar", "events: game + link")
    st, r = g.request("GET", "/api/events?from=junk")
    check(st == 200 and isinstance(r.get("events"), list) and "error" not in r, "events: a bad date = the default window")

    feeds.down = True
    st, r = g.request("GET", "/api/sylverant")
    check(st == 200 and r.get("error") == "HTTP Error 500", "sylverant down: " + str(r))
    st, r = g.request("GET", "/api/events?from=2026-11-01T00:00:00Z&to=2026-11-20T00:00:00Z")
    check(len(r.get("events", [])) == 3, "events: the calendar is kept an hour")
    feeds.down = False


def test_players_page_down(exe, fake, tmp, wine, spa, feeds):
    """The Dreamcast Now page fails but users.json answers: the online players still show."""
    feeds.page_down = True
    g = Gui(exe, fake, tmp, wine, spa)
    try:
        st, r = g.request("GET", "/api/players")
        check("error" not in r and [p["name"] for p in r.get("online", [])] == ["Tester_Two"]
              and r.get("offline") == [] and r.get("offline_down") is True, "players: page down, %r" % r)
    finally:
        feeds.page_down = False
        g.proc.kill()
        g.proc.wait()
    feeds.down = True
    g = Gui(exe, fake, tmp, wine, spa)
    try:
        st, r = g.request("GET", "/api/players")
        check(r.get("error") == "HTTP Error 500", "players: both down, %r" % r)
    finally:
        feeds.down = False
        g.proc.kill()
        g.proc.wait()


def test_update(exe, fake, tmp, wine, spa, feeds):
    """The look for a newer DreamDial: at start, from About, and with the setting off."""
    def start():
        feeds.hits = {}
        return Gui(exe, fake, tmp, wine, spa)

    def stop(g):
        g.proc.kill()
        g.proc.wait()

    def said(g):
        ev = g.events()
        s = ev.wait(lambda e: e.get("type") == "snapshot", 10, "snapshot")["log"]
        ev.close()
        return [x[9:].split(None, 1)[1].strip() for x in s if "Update available" in x or "-> " in x]

    opened = os.path.join(tmp, "opened")
    if not wine:                            # a stand-in for the program that opens web pages
        os.makedirs(os.path.join(tmp, "bin"), exist_ok=True)
        with open(os.path.join(tmp, "bin", "xdg-open"), "w") as f:
            f.write('#!/bin/sh\necho "$*" >> "%s"\n' % opened)
        os.chmod(f.name, 0o755)
    path = os.environ["PATH"]
    os.environ["PATH"] = os.path.join(tmp, "bin") + os.pathsep + path
    feeds.releases = [{"tag_name": "v0.2-beta", "prerelease": True, "html_url": "https://evil.example/",
                       "body": "## New\n- **Added** modem support <b>x</b>\n- more"}, {"tag_name": "v0.1"}]
    write_settings({"modem": "at"})
    g = start()
    try:
        st, r = g.request("GET", "/api/about")
        check(r.get("update", 0) is None, "update: nothing known yet")
        end = time.time() + 20
        while time.time() < end and not said(g):
            time.sleep(0.2)
        want = ["Update available: DreamDial 0.2-beta (you have %s)" % VERSION, "-> Added modem support <b>x</b>",
                "-> Get it in Settings \u203a About."]
        check(said(g) == want, "update: the log at start, %r" % said(g))
        st, r = g.request("GET", "/api/about")
        u = r.get("update") or {}
        check(u.get("newer") is True and u.get("latest") == "0.2-beta" and "url" not in u, "update: about, %r" % u)
        st, r = g.request("POST", "/api/update/check", {})
        check(st == 200 and r.get("newer") is True and feeds.hits.get("releases.json") == 2, "update: asked again")
        check(said(g) == want, "update: but logged once")
        ev = g.events()
        g.request("POST", "/api/update/check", {})
        e = ev.wait(lambda e: e.get("type") == "update", 10, "update event")
        ev.close()
        check(bool(e) and e["found"].get("latest") == "0.2-beta", "update: the windows are told")
        if not wine:
            st, r = g.request("POST", "/api/update/open", {"url": "https://evil.example/"})
            for _ in range(50):
                if os.path.exists(opened):
                    break
                time.sleep(0.1)
            check(r.get("ok") is True and open(opened).read() == "https://github.com/xreel9000/dreamdial/releases\n",
                  "update: opens our page, whatever the reply or the request say")
        feeds.releases = [{"tag_name": "v" + VERSION, "body": "x"}]
        st, r = g.request("POST", "/api/update/check", {})
        check(r.get("newer") is False and r.get("current") == VERSION and "error" not in r, "update: up to date, %r" % r)
        feeds.releases = None
        st, r = g.request("POST", "/api/update/check", {})
        check(r.get("error") == "no version has been published yet", "update: no releases, %r" % r)
        feeds.releases = {"message": "hi"}
        st, r = g.request("POST", "/api/update/check", {})
        check(r.get("error") == "GitHub sent something unexpected", "update: odd reply, %r" % r)
        feeds.down = True
        st, r = g.request("POST", "/api/update/check", {})
        check(r.get("error") == "GitHub answered with error 500", "update: down, %r" % r)
        feeds.down = False
    finally:
        stop(g)
    feeds.releases = [{"tag_name": "v0.2"}]
    write_settings({"modem": "at", "update_check": False})
    g = start()
    try:
        time.sleep(8)
        check(not said(g) and "releases.json" not in feeds.hits, "update: off = no look at start")
        st, r = g.request("POST", "/api/update/check", {})
        check(r.get("newer") is True, "update: the button still works")
    finally:
        stop(g)
        feeds.releases = None
        os.environ["PATH"] = path


def test_setup(exe, fake, tmp, wine, spa):
    """The first-time setup: a fresh install only, never after an update, gone once skipped."""
    def seen():                             # one start: the snapshot's setup_done, and the running GUI
        g = Gui(exe, fake, tmp, wine, spa)
        ev = g.events()
        s = ev.wait(lambda e: e["type"] == "snapshot", what="snapshot")["settings"]
        ev.close()
        return s["setup_done"], g

    def stop(g):
        g.proc.kill()
        g.proc.wait()

    def clear():
        for name in ("settings.json", "playtime.json", "learned_games.json"):
            if os.path.exists(os.path.join(CONFIG, name)):
                os.remove(os.path.join(CONFIG, name))

    clear()
    done, g = seen()
    check(done is False, "setup: shown on a fresh install")
    g.request("POST", "/api/settings", {"accent": "orange"})     # what the page saves by itself
    stop(g)
    done, g = seen()
    check(done is False, "setup: still shown if the app closed before it was finished")
    st, r = g.request("POST", "/api/settings", {"setup_done": True})       # Skip
    check(st == 200 and r["settings"]["setup_done"] is True, "setup: skipped")
    stop(g)
    done, g = seen()
    check(done is True, "setup: not shown again after Skip")
    stop(g)
    clear()
    write_settings({"modem": "at"})
    done, g = seen()
    check(done is True, "setup: not shown to an existing user (settings without the key)")
    g.request("POST", "/api/settings", {"verbose": True})
    check(read_settings()[0]["setup_done"] is True, "setup: written to the old settings file")
    stop(g)
    clear()
    with open(os.path.join(CONFIG, "playtime.json"), "w") as f:
        json.dump({"sessions": []}, f)
    done, g = seen()
    check(done is True, "setup: not shown to someone who has played but never changed a setting")
    stop(g)


def main():
    global CONFIG
    args = sys.argv[1:]
    wine = args[:1] == ["--wine"]
    if wine:
        args = args[1:]
    part = None                 # --part 0..7: one of the independent parts (not two at once in one Wine prefix)
    if args[:1] == ["--part"]:
        part, args = int(args[1]), args[2:]
    exe, fake = os.path.abspath(args[0]), os.path.abspath(args[1])
    os.environ["DREAMDIAL_TEST_FEEDS"] = "http://127.0.0.1:1"      # never the real sites
    with tempfile.TemporaryDirectory(prefix="dd-gui-test-") as tmp:
        if wine:
            import shutil
            CONFIG = wine_appdata()
            shutil.rmtree(CONFIG, ignore_errors=True)
        else:
            CONFIG = os.path.join(tmp, "config", "dreamdial")
        write_settings({"ata_pass": "secret", "modem": "at", "zzz": 1, "verbose": "yes", "ata_gain": -3,
                        "vmu_dead_sites": True})   # left on by an app closed mid-call
        PLAY_SESSIONS[:] = make_play_sessions()
        with open(os.path.join(CONFIG, "playtime.json"), "w") as f:
            json.dump({"sessions": PLAY_SESSIONS}, f)
        if part in (None, 0):
            spa = fake_spa.FakeSpa()
            feeds = FakeFeeds()
            os.environ["DREAMDIAL_TEST_FEEDS"] = feeds.base
            g = Gui(exe, fake, tmp, wine, spa)
            try:
                test_access(g)
                test_settings(g)
                test_call(g)
                test_failures(g)
                test_other_routes(g)
                test_ata(g, spa)
                test_speaker(g)
                test_vmu(g)
                test_feeds(g, feeds)
                test_dcnow(g, feeds)
                test_unsaved(g)
                test_twice(g, exe, fake)
                test_quit(g)
            finally:
                spa.close()
                feeds.close()
                if g.proc.poll() is None:
                    g.proc.kill()
                    g.proc.wait()
        if part in (None, 1):
            ata19 = fake_spa.FakeSpa(password="s&c =t", agent="Cisco/ATA192-MPP-11-1-0MPP-16")
            g = Gui(exe, fake, tmp, wine, ata19)
            try:
                test_ata_19x(g, ata19)
            finally:
                ata19.close()
                g.proc.kill()
                g.proc.wait()
        if part in (None, 2):
            older = fake_spa.FakeSpa()
            g = Gui(exe, fake, tmp, wine, older)
            try:
                test_ata_closed(g, older)
                test_ata_sipura(g, older)
            finally:
                older.close()
                g.proc.kill()
                g.proc.wait()
        if part in (None, 3):
            gs = fake_gs.FakeGs()
            g = Gui(exe, fake, tmp, wine, gs)
            try:
                test_ata_gs(g, gs)
            finally:
                gs.close()
                g.proc.kill()
                g.proc.wait()
            obi = fake_obi.FakeObi()
            g = Gui(exe, fake, tmp, wine, obi)
            try:
                test_ata_obi(g, obi)
            finally:
                g.proc.kill()
                g.proc.wait()
        if part in (None, 4):
            spa = fake_spa.FakeSpa()
            try:
                test_setup(exe, fake, tmp, wine, spa)
            finally:
                spa.close()
        if part in (None, 5):
            spa, feeds = fake_spa.FakeSpa(), FakeFeeds()
            os.environ["DREAMDIAL_TEST_FEEDS"] = feeds.base
            try:
                test_players_page_down(exe, fake, tmp, wine, spa, feeds)
                test_update(exe, fake, tmp, wine, spa, feeds)
            finally:
                spa.close()
                feeds.close()
        for k, fn in ((6, test_damaged), (7, test_tab)):
            if part in (None, k):
                spa = fake_spa.FakeSpa()
                try:
                    fn(exe, fake, tmp, wine, spa)
                finally:
                    spa.close()
    print("test_gui (%s): %d checks, %d failed" % (os.path.basename(exe), checks, fails))
    sys.exit(1 if fails else 0)


if __name__ == "__main__":
    main()
