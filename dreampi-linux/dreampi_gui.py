#!/usr/bin/env python3
"""
dreampi_gui.py - modern UI for dreampi_linux.py, with Dreamcast Now built in.

Run it as your normal user (not with sudo):
    python3 dreampi_gui.py

It starts a small web server on 127.0.0.1 (random port, secret token) and opens
the UI in an app window (Chromium-family browsers) or a browser tab. Pressing
Start runs dreampi_linux.py as root via pkexec, or via sudo with a password
typed into the UI if the desktop's password dialog isn't available.
Closing the window stops DreamPi and quits. Standard library only.
"""

import hashlib
import html
import http.cookiejar
import json
import os
import queue
import re
import secrets
import shutil
import socket
import subprocess
import sys
import threading
import time
import urllib.parse
import urllib.request
import uuid
import webbrowser
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

HERE = os.path.dirname(os.path.abspath(__file__))
BACKEND = os.path.join(HERE, "dreampi_linux.py")
CONFIG_DIR = os.path.join(os.environ.get("XDG_CONFIG_HOME", os.path.expanduser("~/.config")),
                          "dreampi-linux")
CONFIG_FILE = os.path.join(CONFIG_DIR, "settings.json")

DCNOW_SITE = "http://dreamcast.online"   # the configure pages only work over http
DCNOW_LIST = "https://dreamcast.online/now/"
UA = "Mozilla/5.0 (X11; Linux x86_64) dreampi-linux"
IDLE_QUIT_SECONDS = 20   # no UI window connected for this long -> stop and quit

DEFAULTS = {
    "dcnow": True, "fixes": True, "redirects": True, "port_forwarding": False,
    "pap": False, "verbose": False, "recorded_tone": False,
    "device": "", "username": "", "email": "",
}


def dcnow_id():
    """Same ID dreampi_linux.py / DreamPi report: sha256 of this PC's MAC."""
    mac = "%012X" % uuid.getnode()
    return hashlib.sha256(":".join(mac[i:i + 2] for i in range(0, 12, 2)).encode()).hexdigest()


def load_settings():
    s = dict(DEFAULTS)
    try:
        with open(CONFIG_FILE) as f:
            s.update({k: v for k, v in json.load(f).items() if k in DEFAULTS})
    except (OSError, ValueError):
        pass
    return s


def save_settings(s):
    os.makedirs(CONFIG_DIR, exist_ok=True)
    with open(CONFIG_FILE, "w") as f:
        json.dump(s, f, indent=2)


# --------------------------------------------------------------------------- #
# Dreamcast Now website
# --------------------------------------------------------------------------- #

def dcnow_save_profile(dc_id, username, email):
    """Fill in the form dreamcast.online/now/configure/ shows after it detects
    a DreamPi - directly, so no network detection is needed."""
    url = "%s/now/configure/%s/" % (DCNOW_SITE, dc_id)
    jar = http.cookiejar.CookieJar()
    opener = urllib.request.build_opener(urllib.request.HTTPCookieProcessor(jar))
    opener.addheaders = [("User-Agent", UA)]
    page = opener.open(url, timeout=15).read().decode("utf-8", "replace")
    m = re.search(r'name="csrfmiddlewaretoken" value="([^"]+)"', page)
    if not m:
        raise RuntimeError("the Dreamcast Now page didn't contain the expected form")
    fields = {"csrfmiddlewaretoken": m.group(1), "username": username, "email_hash": ""}
    if email.strip():
        fields["email_hash"] = hashlib.md5(email.strip().encode()).hexdigest()
    req = urllib.request.Request(url, data=urllib.parse.urlencode(fields).encode(),
                                 headers={"Referer": url})
    resp = opener.open(req, timeout=15).read().decode("utf-8", "replace")
    errors = re.findall(r'<ul class="errorlist[^"]*">(.*?)</ul>', resp, re.S)
    if errors:
        raise RuntimeError(html.unescape(re.sub(r"<[^>]+>", " ", " ".join(errors))).strip())
    # The site answers 200 even when it doesn't store anything, so read it back.
    check = urllib.request.urlopen(urllib.request.Request(url, headers={"User-Agent": UA}), timeout=15)
    m = re.search(r'name="username" value="([^"]*)"', check.read().decode("utf-8", "replace"))
    stored = html.unescape(m.group(1)) if m else None
    if stored != username:
        raise RuntimeError("Dreamcast Now accepted the form but didn't store the name (it still "
                           "shows '%s'). This is on their side - the same happens from the "
                           "website itself. Try a different name, or ask the Dreamcast Now admins."
                           % stored)


def dcnow_players():
    """{'online': [...], 'offline': [...]} scraped from the public Dreamcast Now page."""
    req = urllib.request.Request(DCNOW_LIST, headers={"User-Agent": UA})
    page = urllib.request.urlopen(req, timeout=15).read().decode("utf-8", "replace")

    def text(pattern, card):
        m = re.search(pattern, card, re.S)
        return html.unescape(re.sub(r"\s+", " ", re.sub(r"<[^>]+>", "", m.group(1)))).strip() if m else ""

    def url(pattern, card):
        m = re.search(pattern, card)
        if not m:
            return ""
        u = m.group(1)
        return "https:" + u if u.startswith("//") else urllib.parse.urljoin(DCNOW_LIST, u)

    def section(name):
        start = page.find('id="player-list-%s"' % name)
        if start < 0:
            return []
        end = page.find('id="player-list-', start + 10)
        players = []
        for card in page[start:end if end > 0 else len(page)].split('class="player-card group')[1:]:
            players.append({
                "name": text(r"<h3[^>]*>(.*?)</h3>", card),
                "activity": text(r'<span class="font-medium text-white">(.*?)</span>', card)
                            or text(r"(Last seen[^<]*)", card),
                "cover": url(r'<img src="([^"]*/covers/[^"]*)"', card),
                "avatar": url(r'<img src="([^"]*gravatar[^"]*)"', card),
            })
        return players

    return {"online": section("online"), "offline": section("offline")[:150]}


# --------------------------------------------------------------------------- #
# Backend process control + state shared with the UI
# --------------------------------------------------------------------------- #

class Controller:
    def __init__(self):
        self.lock = threading.Lock()
        self.settings = load_settings()
        self.id = dcnow_id()
        self.proc = None
        self.state = "stopped"
        self.detail = ""
        self.info = {}
        self.connected_since = None
        self.log = []
        self.clients = []           # one queue per open UI window
        self.last_client_seen = time.monotonic()
        self.saw_status = False

    # ----- broadcasting -----
    def snapshot(self):
        return {"type": "snapshot", "state": self.state, "detail": self.detail,
                "info": self.info, "settings": self.settings, "id": self.id,
                "connected_for": self._connected_for(), "log": self.log[-400:],
                "running": self.running()}

    def _connected_for(self):
        return int(time.time() - self.connected_since) if self.connected_since else None

    def emit(self, event):
        for q in list(self.clients):
            q.put(event)

    def set_state(self, state, detail=""):
        self.state, self.detail = state, detail
        if state == "connected":
            self.connected_since = time.time()
        elif state in ("listening", "stopped", "ended", "error"):
            self.connected_since = None
        self.emit({"type": "state", "state": state, "detail": detail,
                   "connected_for": self._connected_for(), "running": self.running()})

    def add_log(self, line):
        self.log.append(line)
        del self.log[:-1000]
        self.emit({"type": "log", "line": line})

    def set_info(self, key, value):
        self.info[key] = value
        self.emit({"type": "info", "key": key, "value": value})

    def running(self):
        return self.proc is not None and self.proc.poll() is None

    # ----- process -----
    def backend_args(self):
        s = self.settings
        args = [sys.executable, "-u", "-I", BACKEND, "--gui"]
        for key, flag in (("dcnow", "--no-dcnow"), ("fixes", "--no-fixes"),
                          ("redirects", "--no-redirects")):
            if not s[key]:
                args.append(flag)
        if s["port_forwarding"]:
            args.append("--port-forwarding")
        if s["pap"]:
            args.append("--pap")
        if s["verbose"]:
            args.append("-v")
        if s["recorded_tone"]:
            args += ["--dial-tone", "recording"]
        if s["device"]:
            args += ["--device", s["device"]]
        return args

    def start(self, password=None):
        """Returns None on success, or 'need_password'."""
        with self.lock:
            if self.running():
                return None
            args = self.backend_args()
            if os.geteuid() == 0:
                cmd, mode = args, "root"
            elif password is not None:
                cmd, mode = ["sudo", "-S", "-k", "-p", ""] + args, "sudo"
            elif shutil.which("pkexec"):
                cmd, mode = ["pkexec"] + args, "pkexec"
            else:
                return "need_password"
            self.info = {}
            self.saw_status = False
            self.emit({"type": "info_reset"})
            self.add_log("$ starting dreampi_linux.py as root (%s)\n" % mode)
            try:
                self.proc = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                             stderr=subprocess.STDOUT, text=True, bufsize=1)
            except OSError as e:
                self.set_state("error", "Could not start: %s" % e)
                return None
            if password is not None:
                try:
                    self.proc.stdin.write(password + "\n")
                    self.proc.stdin.flush()
                except OSError:
                    pass
            self.set_state("starting", "Waiting for the password…" if mode == "pkexec" else "")
            threading.Thread(target=self._reader, args=(self.proc, mode), daemon=True).start()
            return None

    def stop(self):
        if self.running():
            self.detail = "Stopping and cleaning up…"
            self.emit({"type": "state", "state": self.state, "detail": self.detail,
                       "connected_for": self._connected_for(), "running": True})
            try:
                self.proc.stdin.write("stop\n")
                self.proc.stdin.close()
            except (OSError, ValueError):
                pass

    def _reader(self, proc, mode):
        for line in proc.stdout:
            if line.startswith("@@"):
                self.saw_status = True
                self._status(line[2:].strip())
                continue
            if mode == "sudo" and not self.saw_status and "Sorry, try again" in line:
                self.add_log("Wrong password.\n")
                try:
                    proc.stdin.close()   # makes sudo give up
                except OSError:
                    pass
                self.emit({"type": "need_password", "reason": "Wrong password, try again."})
                continue
            self.add_log(line)
        code = proc.wait()
        with self.lock:
            if self.proc is proc:
                self.proc = None
        if not self.saw_status:
            if mode == "pkexec" and code in (126, 127):
                self.set_state("stopped", "The desktop password prompt failed - enter your password here instead")
                self.emit({"type": "need_password",
                           "reason": "Your desktop's password dialog didn't work. "
                                     "Enter your password to start with sudo instead."})
                return
            if mode == "sudo" and code != 0:
                self.set_state("stopped", "sudo failed")
                return
        if code not in (0, None) and self.state not in ("stopped", "error"):
            self.set_state("error", "DreamPi exited with an error - see the log")
        elif self.state != "error":
            self.set_state("stopped")
        else:
            self.emit({"type": "state", "state": self.state, "detail": self.detail,
                       "connected_for": None, "running": False})

    def _status(self, text):
        key, _, value = text.partition(" ")
        if key == "state":
            self.set_state(value)
        elif key == "error":
            self.set_state("error", value)
        elif key == "modem":
            self.set_info("modem", value)
        elif key == "dns":
            self.set_info("lookup", value)
        elif key == "dcnow":
            self.set_info("dcnow", value)
        elif key == "fixes":
            self.set_info("fixes", "Active" if value == "on" else "Unavailable on this kernel")

    def update_settings(self, new):
        for k, v in new.items():
            if k in DEFAULTS and isinstance(v, type(DEFAULTS[k])):
                self.settings[k] = v.strip() if isinstance(v, str) else v
        try:
            save_settings(self.settings)
        except OSError:
            pass


# --------------------------------------------------------------------------- #
# HTTP server
# --------------------------------------------------------------------------- #

CTRL = Controller()
TOKEN = secrets.token_urlsafe(24)


class Handler(BaseHTTPRequestHandler):
    server_version = "dreampi-linux"

    def log_message(self, *a):
        pass

    def _authorized(self):
        q = urllib.parse.parse_qs(urllib.parse.urlparse(self.path).query)
        tok = self.headers.get("X-Token") or (q.get("t") or [""])[0]
        host = (self.headers.get("Host") or "").split(":")[0]
        return secrets.compare_digest(tok, TOKEN) and host in ("127.0.0.1", "localhost")

    def _send(self, code, body, ctype="application/json"):
        data = body if isinstance(body, bytes) else json.dumps(body).encode()
        self.send_response(code)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(data)))
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        self.wfile.write(data)

    def do_GET(self):
        path = urllib.parse.urlparse(self.path).path
        if not self._authorized():
            return self._send(403, {"error": "forbidden"})
        if path == "/":
            return self._send(200, PAGE.replace("__TOKEN__", TOKEN).encode(), "text/html; charset=utf-8")
        if path == "/events":
            return self._events()
        if path == "/logo":
            for name, ctype in (("logo.svg", "image/svg+xml"), ("logo.png", "image/png"),
                                ("logo.webp", "image/webp")):
                f = os.path.join(HERE, name)
                if os.path.isfile(f):
                    with open(f, "rb") as fh:
                        return self._send(200, fh.read(), ctype)
            return self._send(404, {"error": "no logo"})
        if path == "/api/players":
            try:
                return self._send(200, dcnow_players())
            except Exception as e:
                return self._send(200, {"error": str(e)})
        self._send(404, {"error": "not found"})

    def do_POST(self):
        if not self._authorized():
            return self._send(403, {"error": "forbidden"})
        path = urllib.parse.urlparse(self.path).path
        try:
            body = json.loads(self.rfile.read(int(self.headers.get("Content-Length") or 0)) or b"{}")
        except ValueError:
            body = {}
        if path == "/api/start":
            res = CTRL.start(body.get("password"))
            return self._send(200, {"need_password": res == "need_password"})
        if path == "/api/stop":
            CTRL.stop()
            return self._send(200, {"ok": True})
        if path == "/api/settings":
            CTRL.update_settings(body)
            return self._send(200, {"settings": CTRL.settings})
        if path == "/api/profile":
            name = str(body.get("username", "")).strip()
            email = str(body.get("email", "")).strip()
            CTRL.update_settings({"username": name, "email": email})
            if not name:
                return self._send(200, {"error": "Enter a username first."})
            try:
                dcnow_save_profile(CTRL.id, name, email)
                return self._send(200, {"ok": True})
            except Exception as e:
                return self._send(200, {"error": str(e)})
        self._send(404, {"error": "not found"})

    def _events(self):
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        q = queue.Queue()
        CTRL.clients.append(q)
        q.put(CTRL.snapshot())
        try:
            while True:
                try:
                    ev = q.get(timeout=10)
                    self.wfile.write(("data: %s\n\n" % json.dumps(ev)).encode())
                except queue.Empty:
                    self.wfile.write(b": keepalive\n\n")
                self.wfile.flush()
        except (BrokenPipeError, ConnectionResetError, OSError):
            pass
        finally:
            CTRL.clients.remove(q)
            CTRL.last_client_seen = time.monotonic()


def open_window(url):
    """App-style window if a Chromium-family browser is installed, else a tab."""
    for b in ("chromium", "google-chrome-stable", "google-chrome", "brave", "brave-browser",
              "microsoft-edge-stable", "vivaldi-stable"):
        exe = shutil.which(b)
        if exe:
            subprocess.Popen([exe, "--app=" + url, "--new-window", "--window-size=960,640"],
                             stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                             start_new_session=True)
            return
    webbrowser.open(url)


def main():
    if os.geteuid() == 0 and os.environ.get("SUDO_USER"):
        print("Tip: run the GUI as your normal user; it asks for the password itself.")
    srv = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
    srv.daemon_threads = True
    url = "http://127.0.0.1:%d/?t=%s" % (srv.server_address[1], TOKEN)
    threading.Thread(target=srv.serve_forever, daemon=True).start()
    print("DreamPi UI: %s" % url)
    print("(closing the window stops DreamPi; Ctrl+C here does too)")
    if "--no-browser" not in sys.argv:
        open_window(url)
    CTRL.last_client_seen = time.monotonic() + 30   # give the browser time to start
    try:
        while True:
            time.sleep(1)
            if CTRL.clients:
                CTRL.last_client_seen = time.monotonic()
            elif time.monotonic() - CTRL.last_client_seen > IDLE_QUIT_SECONDS:
                print("UI window closed.")
                break
    except KeyboardInterrupt:
        pass
    if CTRL.running():
        print("Stopping DreamPi…")
        CTRL.stop()
        deadline = time.monotonic() + 25
        while CTRL.running() and time.monotonic() < deadline:
            time.sleep(0.3)
    srv.shutdown()


# --------------------------------------------------------------------------- #
# The page
# --------------------------------------------------------------------------- #

PAGE = r"""<!doctype html>
<html lang="en"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>DreamPi for Linux</title>
<style>
:root{
  --plastic:#e9e7e1; --plastic2:#f6f5f1; --edge:#cfccc3; --shadow:0 1px 0 #fff inset,0 2px 6px rgba(60,50,30,.12);
  --ink:#2a2a2c; --muted:#7a776f; --orange:#f0661c; --orange2:#ff8a3d; --blue:#2f6fd0;
  --lcd:#a9c1a5; --lcd2:#93ad8f; --lcdink:#1e2b1f; --green:#2e9d4f; --red:#d23b3b; --yellow:#c99a06;
}
*{box-sizing:border-box}
html,body{margin:0;height:100%;overflow:hidden;color:var(--ink);background:linear-gradient(#efeee9,#dddbd4) fixed;
  font:13px/1.4 system-ui,-apple-system,"Segoe UI",Roboto,"Noto Sans",sans-serif}
.wrap{height:100vh;display:flex;flex-direction:column;gap:10px;padding:10px 12px 12px;max-width:1200px;margin:0 auto}
header{display:flex;align-items:center;gap:10px;flex:none}
.logo{width:28px;height:28px;filter:drop-shadow(0 1px 1px rgba(0,0,0,.15))}
header h1{margin:0;font-size:15px;font-weight:750;letter-spacing:.3px}
header h1 span{color:var(--orange)}
header .sub{color:var(--muted);font-size:11.5px}
.nav{margin-left:auto;display:flex;background:var(--plastic);border:1px solid var(--edge);border-radius:999px;padding:3px;box-shadow:var(--shadow)}
.nav button{border:0;background:none;font:inherit;font-weight:650;color:var(--muted);padding:5px 14px;border-radius:999px;cursor:pointer}
.nav button.on{background:var(--plastic2);color:var(--ink);box-shadow:0 1px 3px rgba(0,0,0,.15)}
.panel{background:var(--plastic2);border:1px solid var(--edge);border-radius:12px;box-shadow:var(--shadow);padding:10px 12px}
.panel h2{margin:0 0 8px;font-size:12px;letter-spacing:1.2px;text-transform:uppercase;color:var(--muted);font-weight:750;display:flex;align-items:center;gap:8px}
.panel h2::before{content:"";width:8px;height:8px;border-radius:50%;background:var(--orange)}
/* status bar */
.status{display:flex;gap:10px;align-items:stretch;flex:none}
.lcd{flex:1;min-width:0;border-radius:9px;padding:8px 14px;position:relative;overflow:hidden;display:flex;align-items:center;gap:14px;
  background:linear-gradient(160deg,var(--lcd),var(--lcd2));color:var(--lcdink);
  box-shadow:inset 0 2px 5px rgba(0,0,0,.35),inset 0 0 0 2px #7f977c;
  font-family:ui-monospace,"DejaVu Sans Mono","Liberation Mono",monospace}
.lcd::after{content:"";position:absolute;inset:0;pointer-events:none;
  background:repeating-linear-gradient(0deg,rgba(0,0,0,.05) 0 1px,transparent 1px 3px),repeating-linear-gradient(90deg,rgba(0,0,0,.04) 0 1px,transparent 1px 3px)}
.lcd .txt{flex:1;min-width:0}
.lcd .st{font-size:18px;font-weight:800;letter-spacing:1px;text-transform:uppercase;line-height:1.2}
.lcd .dt{font-size:12px;opacity:.85;white-space:nowrap;overflow:hidden;text-overflow:ellipsis}
.lcd .tm{font-size:17px;font-weight:800;letter-spacing:1px}
.lcd .ic{display:flex;gap:5px}
.lcd .ic i{width:9px;height:9px;border-radius:2px;background:var(--lcdink);opacity:.18}
.lcd .ic i.on{opacity:.85}
.blink{animation:blink 1.1s steps(2,start) infinite}@keyframes blink{to{visibility:hidden}}
.go{flex:none;align-self:center;min-width:96px;border:1px solid #cf5714;border-radius:10px;padding:9px 16px;cursor:pointer;
  font:inherit;font-weight:700;color:#fff;background:var(--orange);box-shadow:0 2px 0 #b44610}
.go:hover{filter:brightness(1.06)} .go:active{transform:translateY(1px);box-shadow:0 1px 0 #b44610}
.go.stop{background:var(--plastic);color:var(--ink);border-color:var(--edge);box-shadow:0 2px 0 var(--edge)}
.info{display:flex;flex-wrap:wrap;gap:4px 16px;margin-top:6px;padding:0 2px;font-size:12px;color:var(--muted)}
.info b{color:var(--ink);font-weight:650}
.view{flex:1;min-height:0}
.main{display:grid;grid-template-columns:1.4fr 1fr;gap:10px;height:100%}
.main>.panel{display:flex;flex-direction:column;min-height:0}
.screen{background:#14161b;border-radius:10px;border:4px solid #2b2c30;box-shadow:inset 0 0 0 1px #000,0 1px 0 #fff;
  flex:1;min-height:0;overflow:auto;padding:8px 10px;font:12px/1.5 ui-monospace,"DejaVu Sans Mono",monospace;color:#cfd6e2;white-space:pre-wrap}
.screen .w{color:#f5c542}.screen .e{color:#ff7b7b}.screen .c{color:var(--orange2)}.screen .g{color:#7ee2a0}
.seg{display:flex;background:var(--plastic);border:1px solid var(--edge);border-radius:999px;padding:3px;margin-left:auto}
.seg button{border:0;background:none;font:inherit;font-size:12px;font-weight:700;color:var(--muted);padding:4px 12px;border-radius:999px;cursor:pointer}
.seg button.on{background:#fff;color:var(--ink);box-shadow:0 1px 2px rgba(0,0,0,.15)}
.players{display:flex;flex-direction:column;gap:6px;flex:1;min-height:0;overflow:auto;padding-right:2px}
.p{display:flex;gap:9px;align-items:center;background:#fff;border:1px solid var(--edge);border-radius:10px;padding:5px 8px;flex:none}
.p.me{border-color:var(--orange);box-shadow:0 0 0 1px var(--orange) inset}
.p .av{width:30px;height:30px;border-radius:9px;object-fit:cover;background:var(--plastic);flex:none}
.p .dot{width:8px;height:8px;border-radius:50%;flex:none;background:#b9b6ad}.p .dot.on{background:var(--green)}
.p .n{font-weight:650;white-space:nowrap;overflow:hidden;text-overflow:ellipsis}
.p .a{color:var(--muted);font-size:12px;white-space:nowrap;overflow:hidden;text-overflow:ellipsis}
.p .cv{margin-left:auto;width:28px;height:28px;border-radius:6px;object-fit:cover;flex:none}
.empty{color:var(--muted);text-align:center;padding:40px 0}
.btn{border:1px solid var(--edge);background:var(--plastic);color:var(--ink);border-radius:10px;padding:8px 14px;font:inherit;font-weight:650;cursor:pointer;box-shadow:0 1px 0 #fff inset}
.btn:hover{background:#fff}.btn.pri{background:var(--orange);color:#fff;border-color:#cf5714;box-shadow:0 2px 0 #b44610}
.btn.pri:hover{filter:brightness(1.05)} .btn:disabled{opacity:.55;cursor:default}
.view{display:none}.view.on{display:flex;flex-direction:column}
.sgrid{display:grid;grid-template-columns:1fr 1fr;gap:10px;overflow:auto;min-height:0;align-items:start}
label.f{display:block;font-size:12px;color:var(--muted);font-weight:650;margin:9px 0 4px}
input[type=text],input[type=email],input[type=password]{width:100%;background:#fff;border:1px solid var(--edge);border-radius:10px;padding:9px 11px;font:inherit;color:var(--ink);outline:none}
input:focus{border-color:var(--orange);box-shadow:0 0 0 3px rgba(240,102,28,.15)}
.idrow{display:flex;gap:8px}.idrow code{flex:1;min-width:0;background:var(--plastic);border:1px solid var(--edge);border-radius:10px;padding:9px 11px;font:12px ui-monospace,monospace;color:var(--muted);overflow:hidden;text-overflow:ellipsis;white-space:nowrap}
.row{display:flex;gap:10px;align-items:center;margin-top:14px;flex-wrap:wrap}
.msg{font-size:12.5px;color:var(--muted)}.msg.ok{color:var(--green)}.msg.err{color:var(--red)}
.hint{font-size:12px;color:var(--muted);margin-top:10px}
.tg{display:flex;justify-content:space-between;align-items:center;gap:14px;padding:7px 0;border-bottom:1px dashed var(--edge)}
.tg:last-child{border-bottom:0}.tg .d{font-size:12px;color:var(--muted)}
.sw{position:relative;width:44px;height:24px;flex:none}.sw input{opacity:0;width:0;height:0}
.sw span{position:absolute;inset:0;background:#c9c6bd;border-radius:999px;cursor:pointer;transition:.2s;box-shadow:inset 0 1px 2px rgba(0,0,0,.2)}
.sw span::before{content:"";position:absolute;width:18px;height:18px;left:3px;top:3px;background:#fff;border-radius:50%;transition:.2s;box-shadow:0 1px 2px rgba(0,0,0,.3)}
.sw input:checked+span{background:var(--orange)}.sw input:checked+span::before{transform:translateX(20px)}
.modal{position:fixed;inset:0;background:rgba(40,35,25,.45);display:none;place-items:center;backdrop-filter:blur(2px)}
.modal.on{display:grid}.modal .panel{width:min(420px,92vw)}
@media (max-width:760px){.main,.sgrid{grid-template-columns:1fr}}
</style></head>
<body><div class="wrap">
<header>
  <img class="logo" id="userlogo" alt="" style="display:none;object-fit:contain">
  <svg class="logo" id="deflogo" viewBox="0 0 48 48" aria-hidden="true">
    <circle cx="24" cy="24" r="22" fill="#f6f5f1" stroke="#cfccc3" stroke-width="1.5"/>
    <path d="M24 24c0-2 1.6-3.4 3.4-3.2 2.8.3 4.3 3.3 3.6 5.9-1 3.8-5.3 5.7-8.9 4.8-4.9-1.2-7.5-6.6-6.2-11.3 1.6-6 8.3-9.2 14.1-7.4 7.1 2.2 10.7 10.1 8.5 16.9" fill="none" stroke="#f0661c" stroke-width="3.2" stroke-linecap="round"/>
    <circle cx="37.4" cy="38.3" r="2.6" fill="#2f6fd0"/>
  </svg>
  <div><h1>Dream<span>Pi</span> for Linux</h1><div class="sub">Dreamcast dial-up from your PC</div></div>
  <nav class="nav"><button class="on" data-v="home">Home</button><button data-v="settings">Settings</button></nav>
</header>

<section class="view on" id="v-home" style="gap:10px">
  <div class="panel" style="flex:none">
    <div class="status">
      <div class="lcd">
        <div class="txt"><div class="st" id="state">Stopped</div><div class="dt" id="detail"></div></div>
        <div class="tm" id="timer"></div>
        <div class="ic"><i id="ic-modem" title="Modem"></i><i id="ic-call" title="Call"></i><i id="ic-net" title="Online"></i></div>
      </div>
      <button class="go" id="go">Start</button>
    </div>
    <div class="info">
      <span>Modem: <b id="i-modem">-</b></span><span>Last lookup: <b id="i-lookup">-</b></span>
      <span>Dreamcast Now: <b id="i-dcnow">-</b></span><span>Game fixes: <b id="i-fixes">-</b></span>
    </div>
  </div>
  <div style="flex:1;min-height:0">
  <div class="main">
    <div class="panel">
      <h2>Log <span style="margin-left:auto;text-transform:none;letter-spacing:0;font-weight:500;font-size:11px" class="msg">/tmp/dreampi-linux.log</span></h2>
      <div class="screen" id="log"></div>
    </div>
    <div class="panel">
      <h2>Dreamcast Now
        <div class="seg"><button class="on" data-l="online" id="seg-on">Online</button><button data-l="offline" id="seg-off">Offline</button></div>
      </h2>
      <div class="players" id="players"><div class="empty">Loading…</div></div>
    </div>
  </div>
  </div>
</section>

<section class="view" id="v-settings">
  <div class="sgrid">
    <div class="panel">
      <h2>Dreamcast Now profile</h2>
      <label class="f">Your ID</label>
      <div class="idrow"><code id="dcid"></code><button class="btn" id="copy">Copy</button></div>
      <label class="f" for="user">Username</label>
      <input type="text" id="user" maxlength="500" placeholder="Shown on dreamcast.online/now">
      <label class="f" for="email">Gravatar email <span style="font-weight:500">(optional, for your avatar - only an MD5 hash is sent)</span></label>
      <input type="email" id="email" placeholder="you@example.com">
      <div class="row"><button class="btn pri" id="save">Save profile</button><span class="msg" id="pmsg"></span></div>
      <div class="hint">You only need to do this once. It fills in the same form as dreamcast.online/now/configure, without the network detection step.</div>
    </div>
    <div class="panel">
      <h2>Features</h2>
      <div id="toggles"></div>
      <label class="f" for="device">Modem device</label>
      <input type="text" id="device" placeholder="Auto-detect (e.g. /dev/ttyACM0)">
      <div class="hint">Changes apply the next time you press Start.</div>
    </div>
  </div>
</section>
</div>

<div class="modal" id="pw"><div class="panel">
  <h2>Administrator password</h2>
  <div class="hint" id="pwreason" style="margin-top:0"></div>
  <input type="password" id="pwin" placeholder="Your password" style="margin-top:12px" autocomplete="current-password">
  <div class="row"><button class="btn pri" id="pwgo">Start</button><button class="btn" id="pwcancel">Cancel</button></div>
</div></div>

<script>
const T="__TOKEN__", $=id=>document.getElementById(id);
(()=>{const l=$("userlogo"); l.onload=()=>{l.style.display="";$("deflogo").style.display="none"}; l.src="/logo?t="+T})();
const api=(p,b)=>fetch(p,{method:b===undefined?"GET":"POST",headers:{"X-Token":T,"Content-Type":"application/json"},
  body:b===undefined?undefined:JSON.stringify(b)}).then(r=>r.json());
const STATES={
  stopped:["Stopped","Press Start, then connect from the Dreamcast."],
  starting:["Starting","Getting the modem ready…"],
  listening:["Ready","Connect from the Dreamcast now - any number works."],
  answering:["Ringing","The Dreamcast is calling. Answering…"],
  connected:["Online","Have fun!"],
  ended:["Hung up","Resetting the modem…"],
  error:["Error","Check the log below."]
};
const TOGGLES=[
  ["dcnow","Report to Dreamcast Now","Show up on dreamcast.online/now while you play."],
  ["fixes","Game packet fixes","GameSpy games, NBA 2K2 challenges and Planet Ring voice chat."],
  ["redirects","Redirect old game servers","Points dead server addresses at their replacements."],
  ["port_forwarding","Port forwarding","For peer-to-peer games. Uses UPnP on your router if available."],
  ["pap","Ask for a login (PAP)","Try this if a game fails while logging in."],
  ["recorded_tone","DreamPi's recorded dial tone","Play DreamPi's recording instead of the standard 350 + 440 Hz tone."],
  ["verbose","Verbose log","Show every modem command and pppd's debug output here."]
];
let S={settings:{},running:false,id:""}, since=null, me=new Set(), list="online", PL={online:[],offline:[]};

function setState(st,detail,cf,running){
  const [label,hint]=STATES[st]||[st,""];
  $("state").textContent=label; $("state").classList.toggle("blink",st==="answering");
  $("detail").textContent=detail||hint;
  since=(cf!=null)?Date.now()-cf*1000:null; tick();
  $("ic-modem").classList.toggle("on",["listening","answering","connected","ended"].includes(st));
  $("ic-call").classList.toggle("on",["answering","connected"].includes(st));
  $("ic-net").classList.toggle("on",st==="connected");
  S.running=running; $("go").classList.toggle("stop",running);
  $("go").textContent=running?"Stop":"Start";
}
function tick(){
  if(since==null){$("timer").textContent="";return}
  const s=Math.floor((Date.now()-since)/1000);
  $("timer").textContent=[Math.floor(s/3600),Math.floor(s/60)%60,s%60].map((n,i)=>i?String(n).padStart(2,"0"):n).join(":");
}
setInterval(tick,1000);
function setInfo(k,v){const el=$("i-"+k); if(el){el.textContent=v||"-"; el.title=v||""}}
function addLog(line){
  const el=$("log"), atEnd=el.scrollTop+el.clientHeight>=el.scrollHeight-24, sp=document.createElement("span");
  sp.textContent=line;
  if(/ERROR|Traceback|Error /.test(line)) sp.className="e"; else if(/WARNING/.test(line)) sp.className="w";
  else if(line.startsWith("$")) sp.className="c"; else if(/connected|Hearing digits|dialled/i.test(line)) sp.className="g";
  el.appendChild(sp); while(el.childNodes.length>2000) el.removeChild(el.firstChild);
  if(atEnd) el.scrollTop=el.scrollHeight;
}
function renderSettings(){
  const s=S.settings;
  $("toggles").innerHTML=TOGGLES.map(([k,t,d])=>`<div class="tg"><div><div>${t}</div><div class="d">${d}</div></div>
    <label class="sw"><input type="checkbox" data-k="${k}" ${s[k]?"checked":""}><span></span></label></div>`).join("");
  document.querySelectorAll("#toggles input").forEach(i=>i.onchange=()=>api("/api/settings",{[i.dataset.k]:i.checked}).then(r=>S.settings=r.settings));
  $("device").value=s.device||""; $("user").value=s.username||""; $("email").value=s.email||"";
  me=new Set([(s.username||"").toLowerCase(),("unnamed_"+(S.id||"").slice(0,6))]);
}
$("device").onchange=()=>api("/api/settings",{device:$("device").value});

function connect(){
  const es=new EventSource("/events?t="+T);
  es.onmessage=e=>{
    const m=JSON.parse(e.data);
    if(m.type==="snapshot"){
      S=m; $("dcid").textContent=m.id; renderSettings(); renderPlayers();
      $("log").textContent=""; m.log.forEach(addLog);
      ["modem","lookup","dcnow","fixes"].forEach(k=>setInfo(k,m.info[k]));
      setState(m.state,m.detail,m.connected_for,m.running);
    } else if(m.type==="state"){ setState(m.state,m.detail,m.connected_for,m.running); if(m.state==="connected") setTimeout(loadPlayers,20000) }
    else if(m.type==="log") addLog(m.line);
    else if(m.type==="info") setInfo(m.key,m.value);
    else if(m.type==="info_reset") ["modem","lookup","dcnow","fixes"].forEach(k=>setInfo(k,""));
    else if(m.type==="need_password") askPassword(m.reason);
  };
  es.onerror=()=>{es.close(); setTimeout(connect,2000)};
}
connect();

$("go").onclick=async()=>{
  if(S.running){api("/api/stop",{});return}
  const r=await api("/api/start",{}); if(r.need_password) askPassword("Enter your password to start DreamPi.");
};
function askPassword(reason){$("pwreason").textContent=reason||""; $("pwin").value=""; $("pw").classList.add("on"); setTimeout(()=>$("pwin").focus(),50)}
$("pwcancel").onclick=()=>$("pw").classList.remove("on");
$("pwgo").onclick=()=>{const p=$("pwin").value; $("pw").classList.remove("on"); api("/api/start",{password:p})};
$("pwin").onkeydown=e=>{if(e.key==="Enter")$("pwgo").click(); if(e.key==="Escape")$("pwcancel").click()};
$("copy").onclick=()=>navigator.clipboard.writeText(S.id).then(()=>{$("copy").textContent="Copied";setTimeout(()=>$("copy").textContent="Copy",1500)});
$("save").onclick=async()=>{
  const m=$("pmsg"); m.className="msg"; m.textContent="Saving…"; $("save").disabled=true;
  const r=await api("/api/profile",{username:$("user").value,email:$("email").value}).catch(e=>({error:String(e)}));
  $("save").disabled=false;
  if(r.ok){m.className="msg ok"; m.textContent="Saved! Your name shows on Dreamcast Now."}
  else {m.className="msg err"; m.textContent="Couldn't save: "+r.error}
  S.settings.username=$("user").value; renderSettings(); loadPlayers();
};

function renderPlayers(err){
  const box=$("players"), arr=PL[list]||[];
  $("seg-on").textContent="Online · "+PL.online.length; $("seg-off").textContent="Offline · "+PL.offline.length;
  if(err){box.innerHTML='<div class="empty">Couldn\'t load the list</div>'; return}
  if(!arr.length){box.innerHTML=`<div class="empty">${list==="online"?"Nobody online right now":"No one here"}</div>`; return}
  box.innerHTML="";
  arr.forEach(p=>{
    const mine=me.has(p.name.toLowerCase()), d=document.createElement("div"); d.className="p"+(mine?" me":"");
    const dot=document.createElement("span"); dot.className="dot"+(list==="online"?" on":"");
    const av=document.createElement("img"); av.className="av"; av.src=p.avatar||""; av.onerror=()=>av.style.visibility="hidden";
    const t=document.createElement("div"); t.style.minWidth="0";
    const n=document.createElement("div"); n.className="n"; n.textContent=p.name+(mine?"  · you":"");
    const a=document.createElement("div"); a.className="a"; a.textContent=p.activity;
    t.append(n,a); d.append(dot,av,t);
    if(p.cover){const c=document.createElement("img"); c.className="cv"; c.src=p.cover; c.title=p.activity; d.append(c)}
    box.append(d);
  });
}
async function loadPlayers(){
  const r=await api("/api/players").catch(e=>({error:String(e)}));
  if(r.error){renderPlayers(true); return}
  PL={online:r.online||[],offline:r.offline||[]}; renderPlayers();
}
document.querySelectorAll(".seg button").forEach(b=>b.onclick=()=>{
  list=b.dataset.l; document.querySelectorAll(".seg button").forEach(x=>x.classList.toggle("on",x===b)); renderPlayers();
});
loadPlayers(); setInterval(loadPlayers,60000);
document.querySelectorAll(".nav button").forEach(t=>t.onclick=()=>{
  document.querySelectorAll(".nav button").forEach(x=>x.classList.toggle("on",x===t));
  document.querySelectorAll(".view").forEach(v=>v.classList.toggle("on",v.id==="v-"+t.dataset.v));
});
</script>
</body></html>
"""

if __name__ == "__main__":
    main()
