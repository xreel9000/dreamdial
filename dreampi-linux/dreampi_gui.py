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

import base64
import fcntl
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
import struct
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
# SoftV90 handshake audio: the root backend writes it here, we play it as the desktop user
HANDSHAKE_FIFO = os.path.join(os.environ.get("XDG_RUNTIME_DIR") or "/tmp",
                              "dreampi-linux-%d-handshake.fifo" % os.getuid())

DCNOW_SITE = "http://dreamcast.online"   # the configure pages only work over http
DCNOW_LIST = "https://dreamcast.online/now/"
UA = "Mozilla/5.0 (X11; Linux x86_64) dreampi-linux"
IDLE_QUIT_SECONDS = 20   # no UI window connected for this long -> stop and quit


def _load_vmu():
    import importlib.util
    spec = importlib.util.spec_from_file_location("dreampi_vmu", os.path.join(HERE, "dreampi_vmu.py"))
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


VMU = _load_vmu()
VMU_STORE = VMU.VmuStore(VMU.default_dir())

DEFAULTS = {
    "dcnow": True, "fixes": True, "port_forwarding": False,
    "pap": False, "verbose": False, "theme": "console",
    "discord": False, "discord_app_id": "",
    "device": "", "username": "", "email": "", "modem": "auto", "handshake_sound": True,
    "listen_always": False, "record_calls": False, "data_only": False,
    "dcnow_id": "",          # empty = this PC's own ID; else e.g. the ID of the user's Raspberry Pi DreamPi
}


def id_from_mac(mac):
    """DreamPi's Dreamcast Now ID: sha256 of the MAC written as AA:BB:CC:DD:EE:FF."""
    mac = "%012X" % mac if isinstance(mac, int) else re.sub(r"[^0-9A-Fa-f]", "", mac).upper()
    return hashlib.sha256(":".join(mac[i:i + 2] for i in range(0, 12, 2)).encode()).hexdigest()


def own_dcnow_id():
    """Same ID dreampi_linux.py / DreamPi report by default: from this PC's MAC."""
    return id_from_mac(uuid.getnode())


def valid_dcnow_id(v):
    return bool(re.fullmatch(r"[0-9a-f]{64}", v or ""))


def dcnow_id(settings):
    v = (settings.get("dcnow_id") or "").lower()
    return v if valid_dcnow_id(v) else own_dcnow_id()


def resolve_dcnow_id(text):
    """Turn what the user typed into a Dreamcast Now ID: the ID itself, a MAC address
    (AA:BB:CC:DD:EE:FF), or the address of a DreamPi on the network - DreamPi answers
    on port 1998 with its ID (that's how dreamcast.online/now/configure finds it)."""
    t = text.strip()
    if valid_dcnow_id(t.lower()):
        return t.lower(), "ID"
    if re.fullmatch(r"[0-9A-Fa-f]{2}([:-]?[0-9A-Fa-f]{2}){5}", t):
        return id_from_mac(t), "MAC address"
    host = t or "dreampi.local"
    if not re.fullmatch(r"[A-Za-z0-9.-]+", host):
        raise ValueError("Type the DreamPi's IP address (like 192.168.1.50), dreampi.local, "
                         "its MAC address or its ID.")
    # DreamPi's server only listens on IPv4, but dreampi.local often resolves to the Pi's
    # IPv6 address first (connection refused), so look up the IPv4 address ourselves.
    try:
        addr = socket.getaddrinfo(host, 1998, socket.AF_INET, socket.SOCK_STREAM)[0][4][0]
    except OSError:
        addr = host
    try:
        with urllib.request.urlopen("http://%s:1998/" % addr, timeout=6) as r:
            data = json.loads(r.read().decode("utf-8", "replace"))
    except (OSError, ValueError) as e:
        raise ValueError("Couldn't reach a DreamPi at %s (%s). Make sure the Pi is on and "
                         "connected to your network, or type its IP address." % (host, e))
    v = str(data.get("mac_address", "")).lower()
    if not valid_dcnow_id(v):
        raise ValueError("%s answered, but not like a DreamPi does." % host)
    return v, "DreamPi at " + (host if addr == host else "%s (%s)" % (host, addr))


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
        fields["email_hash"] = hashlib.md5(email.strip().lower().encode()).hexdigest()
    # Send it the way the site's own page does (jQuery $.ajax from /now/configure/).
    req = urllib.request.Request(url, data=urllib.parse.urlencode(fields).encode(),
                                 headers={"Referer": DCNOW_SITE + "/now/configure/",
                                          "Origin": DCNOW_SITE,
                                          "X-Requested-With": "XMLHttpRequest"})
    r = opener.open(req, timeout=15)
    resp = r.read().decode("utf-8", "replace")
    errors = re.findall(r'<ul class="errorlist[^"]*">(.*?)</ul>', resp, re.S)
    if errors:
        raise RuntimeError(html.unescape(re.sub(r"<[^>]+>", " ", " ".join(errors))).strip())
    # The site answers 200 even when it doesn't store anything, so read it back.
    check = urllib.request.urlopen(urllib.request.Request(url, headers={"User-Agent": UA}), timeout=15)
    m = re.search(r'name="username" value="([^"]*)"', check.read().decode("utf-8", "replace"))
    stored = html.unescape(m.group(1)) if m else None
    if stored != username:
        # The site silently drops a name another DreamPi already uses (no error shown).
        raise RuntimeError("Dreamcast Now didn't keep the name '%s' (it still shows '%s'). "
                           "That name is probably already taken by another DreamPi, maybe your "
                           "own Raspberry Pi DreamPi. Try a different name." % (username, stored))


def dcnow_get_profile(dc_id):
    """The name and avatar hash Dreamcast Now has for this ID (read from its configure form)."""
    url = "%s/now/configure/%s/" % (DCNOW_SITE, dc_id)
    page = urllib.request.urlopen(urllib.request.Request(url, headers={"User-Agent": UA}),
                                  timeout=15).read().decode("utf-8", "replace")
    name = re.search(r'name="username" value="([^"]*)"', page)
    if not name:
        raise RuntimeError("the Dreamcast Now page didn't contain the expected form")
    h = re.search(r'name="email_hash" value="([0-9a-f]{32})"', page)
    return {"username": html.unescape(name.group(1)), "email_hash": h.group(1) if h else ""}


def gravatar_check(email):
    """Dreamcast Now shows the Gravatar (gravatar.com) picture for the email's MD5 hash.
    d=404 makes Gravatar answer 404 instead of a default picture when none is registered."""
    h = hashlib.md5(email.strip().lower().encode()).hexdigest()
    url = "https://www.gravatar.com/avatar/%s?s=160&d=404" % h
    try:
        urllib.request.urlopen(urllib.request.Request(url, headers={"User-Agent": UA}), timeout=10).close()
        return {"registered": True, "image": url}
    except urllib.error.HTTPError as e:
        if e.code == 404:
            return {"registered": False}
        raise


DCNOW_JSON = "https://dreamcast.online/now/api/users.json"
SYLVERANT_STATUS = "https://account.sylverant.net/status"
LEARNED_FILE = os.path.join(CONFIG_DIR, "learned_games.json")

# Game servers we can recognise from the Dreamcast's DNS lookups straight away.
# Matched as hostname suffixes. More get learned from Dreamcast Now as you play.
KNOWN_GAME_HOSTS = {
    "sylverant.net": "Phantasy Star Online (Sylverant)",
    "schtserv.com": "Phantasy Star Online (Schthack)",
}
# Lookups that say nothing about which game is running.
GENERIC_HOSTS = ("appspot.com", "gamespy.com", "dreamcast.online", "dreamcastlive.net",
                 "google", "gstatic", "msftncsi", "ntp.")


def game_for_host(host, learned):
    host = host.lower().rstrip(".")
    for table in (KNOWN_GAME_HOSTS, learned):
        for suffix, game in table.items():
            if host == suffix or host.endswith("." + suffix):
                return game
    return None


def dcnow_online_json():
    req = urllib.request.Request(DCNOW_JSON, headers={"User-Agent": UA})
    return json.loads(urllib.request.urlopen(req, timeout=15).read()).get("users", [])


def sylverant_status():
    """{'total': n, 'ships': [(name, hunters, teams)], 'login': n} from Sylverant's status page."""
    req = urllib.request.Request(SYLVERANT_STATUS, headers={"User-Agent": UA})
    page = urllib.request.urlopen(req, timeout=15).read().decode("utf-8", "replace")
    text = re.sub(r"\s+", " ", html.unescape(re.sub(r"<[^>]+>", " ", re.sub(r"<script.*?</script>", "", page, flags=re.S))))
    ships = [(m.group(1), int(m.group(2)), int(m.group(3))) for m in
             re.finditer(r"([A-Z][A-Za-z]+) (\d+) hunters? online (\d+) teams? active", text)]
    total = re.search(r"Total Hunters Online: (\d+)", text)
    return {"total": int(total.group(1)) if total else sum(h for _, h, _ in ships), "ships": ships}


def dcnow_players():
    """{'online': [...], 'offline': [...]}: online players from the Dreamcast Now JSON
    feed (with their current game), offline ones from the public page."""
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

    online = []
    try:
        for u in dcnow_online_json():
            av = u.get("avatar") or ""
            online.append({"name": u.get("username", ""), "activity": ("Playing " + u["current_game_display"])
                           if u.get("current_game_display") else "Online",
                           "game": u.get("current_game_display") or "", "flag": u.get("flag") or "",
                           "cover": urllib.parse.urljoin(DCNOW_LIST, "/static/img/games/covers/US/%s.jpg" % u["current_game"])
                           if u.get("current_game") else "",
                           "avatar": "https:" + av if av.startswith("//") else av})
    except Exception:
        online = section("online")
    return {"online": online, "offline": section("offline")[:150]}


# --------------------------------------------------------------------------- #
# Discord Rich Presence over the local IPC socket (Discord, Vesktop/arRPC, flatpak, snap)
# --------------------------------------------------------------------------- #

class DiscordPresence:
    def __init__(self):
        self.sock = None
        self.client_id = None
        self.lock = threading.Lock()

    @staticmethod
    def _socket_paths():
        run = os.environ.get("XDG_RUNTIME_DIR") or "/run/user/%d" % os.getuid()
        bases = [run, os.path.join(run, "app", "com.discordapp.Discord"),
                 os.path.join(run, "app", "dev.vencord.Vesktop"), os.path.join(run, "snap.discord"),
                 os.environ.get("TMPDIR", "/tmp")]
        return [os.path.join(b, "discord-ipc-%d" % i) for b in bases for i in range(10)]

    def _send(self, op, payload):
        data = json.dumps(payload).encode()
        self.sock.sendall(struct.pack("<ii", op, len(data)) + data)
        hdr = self._recv_exact(8)
        rop, length = struct.unpack("<ii", hdr)
        resp = json.loads(self._recv_exact(length) or b"{}")
        if rop == 2:   # CLOSE
            raise ConnectionError(resp.get("message", "Discord closed the connection"))
        return resp

    def _recv_exact(self, n):
        buf = b""
        while len(buf) < n:
            chunk = self.sock.recv(n - len(buf))
            if not chunk:
                raise ConnectionError("Discord closed the connection")
            buf += chunk
        return buf

    def _connect(self, client_id):
        self.close()
        for path in self._socket_paths():
            if not os.path.exists(path):
                continue
            s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            s.settimeout(5)
            try:
                s.connect(path)
            except OSError:
                s.close()
                continue
            self.sock = s
            try:
                resp = self._send(0, {"v": 1, "client_id": client_id})
                if resp.get("evt") == "READY" or resp.get("cmd") == "DISPATCH":
                    self.client_id = client_id
                    return True
            except (OSError, ConnectionError, ValueError):
                pass
            self.close()
        return False

    def set(self, client_id, activity):
        """activity=None clears it. Returns an error string or None."""
        with self.lock:
            if not client_id:
                return "no Discord application ID set"
            try:
                if self.sock is None or self.client_id != client_id:
                    if not self._connect(client_id):
                        return "Discord isn't running (or doesn't accept Rich Presence)"
                resp = self._send(1, {"cmd": "SET_ACTIVITY", "nonce": str(uuid.uuid4()),
                                      "args": {"pid": os.getpid(), "activity": activity}})
                if resp.get("evt") == "ERROR":
                    return (resp.get("data") or {}).get("message", "Discord refused the status")
                return None
            except (OSError, ConnectionError, ValueError) as e:
                self.close()
                return str(e)

    def close(self):
        if self.sock:
            try:
                self.sock.close()
            except OSError:
                pass
        self.sock = None
        self.client_id = None


# --------------------------------------------------------------------------- #
# Backend process control + state shared with the UI
# --------------------------------------------------------------------------- #

def audio_player_cmd():
    """A raw 8 kHz mono s16le player for this desktop, low latency."""
    if shutil.which("paplay"):
        return ["paplay", "--raw", "--format=s16le", "--rate=8000", "--channels=1",
                "--latency-msec=100", "--client-name=DreamPi", "--stream-name=Modem handshake"]
    if shutil.which("pw-cat"):
        return ["pw-cat", "--playback", "--format", "s16", "--rate", "8000", "--channels", "1",
                "--latency", "100ms", "-"]
    if shutil.which("aplay"):
        return ["aplay", "-q", "-t", "raw", "-f", "S16_LE", "-r", "8000", "-c", "1"]
    return None


class HandshakeSpeaker(threading.Thread):
    """Plays what the backend writes to HANDSHAKE_FIFO: one stream per call (dial tone, DTMF,
    handshake), ending when the backend closes the FIFO at data mode."""
    def __init__(self, enabled):
        super().__init__(daemon=True)
        self.enabled = enabled            # callable: read the setting at each call
        self.cmd = audio_player_cmd()

    def ready(self):
        if self.cmd is None:
            return False
        try:
            if not os.path.exists(HANDSHAKE_FIFO):
                os.mkfifo(HANDSHAKE_FIFO, 0o600)
            return True
        except OSError:
            return False

    PIPE_SZ = 4096          # bytes = 128 ms of 8 kHz s16: Linux pipes default to 64 KB = 4 s of backlog

    @staticmethod
    def _small_pipe(fd):
        try:
            fcntl.fcntl(fd, 1031, HandshakeSpeaker.PIPE_SZ)          # F_SETPIPE_SZ
        except OSError:
            pass

    def run(self):
        """Live, not late: both pipes (backend -> us -> player) are kept at the minimum size and audio that
        does not fit is dropped instead of queued (the default 64 KB pipes let ~3-4 s pile up while the
        player started, and the whole handshake then played that late)."""
        while True:
            try:
                fd = os.open(HANDSHAKE_FIFO, os.O_RDONLY)            # blocks until a call starts writing
            except OSError:
                time.sleep(5); continue
            self._small_pipe(fd)
            player = None
            try:
                while True:
                    chunk = os.read(fd, self.PIPE_SZ)
                    if not chunk:
                        break                                        # data mode (or the call ended)
                    if player and not self.enabled():
                        try:
                            player.stdin.close()
                        except OSError:
                            pass
                        player.kill()
                        player = None
                    if player is None and self.enabled():
                        try:
                            player = subprocess.Popen(self.cmd, stdin=subprocess.PIPE,
                                                      stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
                            self._small_pipe(player.stdin.fileno())
                            os.set_blocking(player.stdin.fileno(), False)
                        except OSError:
                            self.cmd = None
                            break
                    if player:
                        try:
                            os.write(player.stdin.fileno(), chunk)
                        except BlockingIOError:
                            pass                                     # player busy (starting): drop, stay live
                        except OSError:
                            player = None
            finally:
                os.close(fd)
            if player:
                try:
                    player.stdin.close()
                    player.wait(5)
                except (OSError, subprocess.TimeoutExpired):
                    player.kill()


class Controller:
    def __init__(self):
        self.lock = threading.Lock()
        self.settings = load_settings()
        self.id = dcnow_id(self.settings)
        self.proc = None
        self.state = "stopped"
        self.detail = ""
        self.last_drop = ""         # "Call dropped: ..." shown while waiting for the next call
        self.info = {}
        self.connected_since = None
        self.log = []
        self.clients = []           # one queue per open UI window
        self.last_client_seen = time.monotonic()
        self.saw_status = False
        self.last_game_host = None
        try:
            with open(LEARNED_FILE) as f:
                self.learned = json.load(f)
        except (OSError, ValueError):
            self.learned = {}
        self.discord = DiscordPresence()
        self.game_cover = ""
        self.speaker = HandshakeSpeaker(lambda: self.settings.get("handshake_sound"))
        if self.speaker.ready():
            self.speaker.start()
        threading.Thread(target=self._dcnow_watch, daemon=True).start()

    def me_names(self):
        return {(self.settings.get("username") or "").lower(), ("unnamed_" + self.id[:6]).lower()} - {""}

    def _saw_lookup(self, host):
        self.set_info("lookup", host)
        if any(g in host.lower() for g in GENERIC_HOSTS):
            return
        self.last_game_host = host
        game = game_for_host(host, self.learned)
        if game:
            if "Phantasy Star Online" in game:
                self.game_cover = urllib.parse.urljoin(DCNOW_LIST, "/static/img/games/covers/US/PSO.jpg")
            self.set_info("game", game)

    def _dcnow_watch(self):
        """While connected, ask Dreamcast Now what we're playing; remember which
        server address that game used, so next time it's recognised instantly."""
        while True:
            time.sleep(30)
            if self.state != "connected" or not self.settings.get("dcnow"):
                continue
            try:
                me = next((u for u in dcnow_online_json()
                           if u.get("username", "").lower() in self.me_names()), None)
            except Exception:
                continue
            game = (me or {}).get("current_game_display")
            if not game:
                continue
            if me.get("current_game"):
                cover = urllib.parse.urljoin(DCNOW_LIST, "/static/img/games/covers/US/%s.jpg" % me["current_game"])
                if cover != self.game_cover:
                    self.game_cover = cover
                    self.update_discord()
            if not self.info.get("game"):
                self.set_info("game", game)
            host = self.last_game_host
            if host and not game_for_host(host, self.learned):
                host = host.lower().rstrip(".")
                self.learned[host] = game
                try:
                    os.makedirs(CONFIG_DIR, exist_ok=True)
                    with open(LEARNED_FILE, "w") as f:
                        json.dump(self.learned, f, indent=2)
                    self.add_log("(learned: %s = %s)\n" % (host, game))
                except OSError:
                    pass

    # ----- broadcasting -----
    def snapshot(self):
        return {"type": "snapshot", "state": self.state, "detail": self.detail,
                "info": self.info, "settings": self.settings, "id": self.id, "own_id": self.id == own_dcnow_id(),
                "connected_for": self._connected_for(), "log": self.log[-400:],
                "running": self.running()}

    def _connected_for(self):
        return int(time.time() - self.connected_since) if self.connected_since else None

    def emit(self, event):
        for q in list(self.clients):
            q.put(event)

    def set_state(self, state, detail=""):
        if state == "dropped":
            self.last_drop = detail
        elif state in ("answering", "connected", "stopped"):
            self.last_drop = ""
        elif state == "listening" and not detail and self.last_drop:
            detail = self.last_drop + " Connect again from the Dreamcast."
        self.state, self.detail = state, detail
        if state == "connected":
            self.connected_since = time.time()
            threading.Thread(target=self._push_profile, daemon=True).start()
        elif state in ("listening", "stopped", "ended", "dropped", "error"):
            self.connected_since = None
            if self.info.get("game"):
                self.info.pop("game", None)
                self.emit({"type": "info", "key": "game", "value": ""})
            self.last_game_host = None
            self.game_cover = ""
        self.emit({"type": "state", "state": state, "detail": detail,
                   "connected_for": self._connected_for(), "running": self.running()})
        if state in ("connected", "listening", "stopped", "ended", "dropped", "error"):
            self.update_discord()

    def _push_profile(self):
        """Dreamcast Now seems to keep a name only while that DreamPi is online, so
        send the saved name/avatar again once the connection has been reported."""
        name = (self.settings.get("username") or "").strip()
        if not name or not self.settings.get("dcnow"):
            return
        time.sleep(45)
        if self.state != "connected":
            return
        try:
            dcnow_save_profile(self.id, name, self.settings.get("email") or "")
            self.add_log("Dreamcast Now: your name '%s' is saved.\n" % name)
        except Exception as e:
            self.add_log("WARNING Dreamcast Now didn't take your name: %s\n" % e)

    def add_log(self, line):
        self.log.append(line)
        del self.log[:-1000]
        self.emit({"type": "log", "line": line})

    def set_info(self, key, value):
        self.info[key] = value
        self.emit({"type": "info", "key": key, "value": value})
        if key == "game":
            self.update_discord()

    def update_discord(self):
        """Show 'Playing <app name>' with the game and connection time on Discord."""
        s = self.settings
        if not s.get("discord"):
            return
        activity = None
        if self.state == "connected":
            game = self.info.get("game")
            activity = {"details": game or "Online on Dreamcast",
                        "state": "Dial-up via DreamPi for Linux",
                        "timestamps": {"start": int(self.connected_since or time.time())},
                        "assets": {"large_image": self.game_cover or "dreamcast",
                                   "large_text": game or "Sega Dreamcast"}}

        def work():
            err = self.discord.set(s.get("discord_app_id", "").strip(), activity)
            msg = ("Discord: " + err) if err else ("Discord: showing %s" % (activity["details"] if activity else "nothing"))
            if msg != self.info.get("discord"):
                self.set_info("discord", msg)
        threading.Thread(target=work, daemon=True).start()

    def running(self):
        return self.proc is not None and self.proc.poll() is None

    # ----- process -----
    def backend_args(self):
        s = self.settings
        args = [sys.executable, "-u", "-I", BACKEND, "--gui"]
        if not s["dcnow"]:
            args.append("--no-dcnow")
        elif self.id != own_dcnow_id():
            args += ["--dcnow-id", self.id]
        if not s["fixes"]:                        # one switch for all of DreamPi's game patches
            args += ["--no-fixes", "--no-redirects"]
        if s["port_forwarding"]:
            args.append("--port-forwarding")
        if s["pap"]:
            args.append("--pap")
        if s["verbose"]:
            args.append("-v")
        if s["modem"] in ("at", "softv90"):
            args += ["--modem", s["modem"]]
        if self.speaker.is_alive():               # always fed: the sound button mutes/unmutes live
            args += ["--listen", HANDSHAKE_FIFO]
            if s["listen_always"]:
                args.append("--listen-always")
        if s["record_calls"]:
            args.append("--record-calls")
        if s["data_only"] and s["modem"] != "softv90":
            args.append("--data-only")
        if s["device"]:
            args += ["--device", s["device"]]
        VMU_STORE.ensure()       # created as you, so the backend's files stay yours
        args += ["--vmu-dir", VMU_STORE.path]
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
        elif key == "dropped":
            self.set_state("dropped", value)
        elif key == "modem":
            self.set_info("modem", value)
        elif key == "speed":
            self.set_info("speed", value)
        elif key == "dns":
            self._saw_lookup(value)
        elif key == "dcnow":
            self.set_info("dcnow", value)
        elif key == "fixes":
            self.set_info("fixes", "Active" if value == "on" else "Unavailable on this kernel")
        elif key == "vmu_url":
            self.set_info("vmu", value)
        elif key == "vmu":
            self.emit({"type": "vmu", "what": value})

    def update_settings(self, new):
        for k, v in new.items():
            if k in DEFAULTS and isinstance(v, type(DEFAULTS[k])):
                self.settings[k] = v.strip() if isinstance(v, str) else v
        try:
            save_settings(self.settings)
        except OSError:
            pass
        if "discord" in new or "discord_app_id" in new:
            if self.settings.get("discord"):
                self.update_discord()
            else:
                threading.Thread(target=lambda: (self.discord.set(self.settings.get("discord_app_id", ""), None),
                                                 self.discord.close()), daemon=True).start()
                self.set_info("discord", "")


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

    def _send(self, code, body, ctype="application/json", download=None):
        data = body if isinstance(body, bytes) else json.dumps(body).encode()
        self.send_response(code)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(data)))
        self.send_header("Cache-Control", "no-store")
        if download:
            self.send_header("Content-Disposition", 'attachment; filename="%s"' % download)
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
        if path == "/api/sylverant":
            try:
                return self._send(200, sylverant_status())
            except Exception as e:
                return self._send(200, {"error": str(e)})
        if path == "/api/players":
            try:
                return self._send(200, dcnow_players())
            except Exception as e:
                return self._send(200, {"error": str(e)})
        if path == "/api/vmu":
            saves = VMU_STORE.entries()
            return self._send(200, {"dir": VMU_STORE.path, "saves": saves,
                                    "blocks": sum(e["blocks"] for e in saves)})
        m = re.fullmatch(r"/vmu/icon/([A-Za-z0-9_\-]+)\.gif", path)
        if m:
            gif = VMU_STORE.icon(m.group(1))
            return self._send(200, gif, "image/gif") if gif else self._send(404, {"error": "no icon"})
        m = re.fullmatch(r"/vmu/file/([A-Za-z0-9_\-]+)\.(vms|vmi|dci)", path)
        if m:
            got = VMU_STORE.export(m.group(1), m.group(2))
            if not got:
                return self._send(404, {"error": "no such save"})
            name, mime, data = got
            return self._send(200, data, mime, download=name)
        self._send(404, {"error": "not found"})

    def do_POST(self):
        if not self._authorized():
            return self._send(403, {"error": "forbidden"})
        path = urllib.parse.urlparse(self.path).path
        try:
            length = int(self.headers.get("Content-Length") or 0)
            if length > 32 * 1024 * 1024:
                return self._send(413, {"error": "too large"})
            body = json.loads(self.rfile.read(length) or b"{}")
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
        if path == "/api/vmu/import":
            files = []
            for f in body.get("files") or []:
                try:
                    files.append((str(f["name"]), base64.b64decode(f["data"])))
                except (KeyError, TypeError, ValueError):
                    pass
            added, errors = VMU_STORE.import_files(files)
            return self._send(200, {"added": added, "errors": errors})
        if path == "/api/vmu/delete":
            return self._send(200, {"ok": VMU_STORE.delete(str(body.get("id", "")))})
        if path == "/api/vmu/folder":
            VMU_STORE.ensure()
            opener = shutil.which("xdg-open")
            if opener:
                subprocess.Popen([opener, VMU_STORE.path], stdout=subprocess.DEVNULL,
                                 stderr=subprocess.DEVNULL, start_new_session=True)
            return self._send(200, {"ok": bool(opener), "dir": VMU_STORE.path})
        if path == "/api/gravatar":
            email = str(body.get("email", "")).strip()
            if not email:
                return self._send(200, {"error": "Enter an email first."})
            try:
                return self._send(200, gravatar_check(email))
            except Exception as e:
                return self._send(200, {"error": "couldn't reach gravatar.com (%s)" % e})
        if path == "/api/dcnow/id":
            if body.get("reset"):
                new, src = "", "this PC"
            else:
                try:
                    new, src = resolve_dcnow_id(str(body.get("from", "")))
                except ValueError as e:
                    return self._send(200, {"error": str(e)})
                if new == own_dcnow_id():
                    new = ""
            CTRL.update_settings({"dcnow_id": new})
            CTRL.id = dcnow_id(CTRL.settings)
            # Take over the name that ID already has, so "Save profile" doesn't overwrite it.
            prof = None
            try:
                prof = dcnow_get_profile(CTRL.id)
                if not prof["username"].startswith("Unnamed_"):
                    CTRL.update_settings({"username": prof["username"]})
            except Exception:
                pass
            return self._send(200, {"id": CTRL.id, "own_id": not new, "source": src,
                                    "running": CTRL.proc is not None, "profile": prof,
                                    "settings": CTRL.settings})
        if path == "/api/dcnow/profile":
            try:
                return self._send(200, dcnow_get_profile(CTRL.id))
            except Exception as e:
                return self._send(200, {"error": "couldn't reach Dreamcast Now (%s)" % e})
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
    CTRL.discord.close()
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
  box-shadow:inset 0 2px 5px rgba(0,0,0,.35),inset 0 0 0 2px var(--lcdedge,#7f977c);
  transition:background .3s,color .3s;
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
/* status colours: gray = offline, blue = ready for the call, yellow = getting connected, green = connected, red = failed */
.lcd[data-tone=off]{--lcd:#c9cbc9;--lcd2:#b1b3b1;--lcdink:#2a2c2a;--lcdedge:#8f918f}
.lcd[data-tone=ready]{--lcd:#b4cde6;--lcd2:#93b4d6;--lcdink:#0f2a47;--lcdedge:#6688ad}
.lcd[data-tone=busy]{--lcd:#ecd88f;--lcd2:#dcc266;--lcdink:#3a2e05;--lcdedge:#a8913f}
.lcd[data-tone=err]{--lcd:#eaa9a6;--lcd2:#d98682;--lcdink:#4a1110;--lcdedge:#a85a57}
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
.syl{flex:none;margin-top:8px;padding-top:7px;border-top:1px dashed var(--edge);font-size:12px;color:var(--muted)}
.syl b{color:var(--ink)}
.btn{border:1px solid var(--edge);background:var(--plastic);color:var(--ink);border-radius:10px;padding:8px 14px;font:inherit;font-weight:650;cursor:pointer;box-shadow:0 1px 0 #fff inset}
.btn:hover{background:#fff}.btn.pri{background:var(--orange);color:#fff;border-color:#cf5714;box-shadow:0 2px 0 #b44610}
.btn.pri:hover{filter:brightness(1.05)} .btn:disabled{opacity:.55;cursor:default}
.view{display:none}.view.on{display:flex;flex-direction:column}
.sgrid{display:grid;grid-template-columns:minmax(0,1fr) minmax(0,1fr);gap:10px;overflow:auto;min-height:0;align-items:start}
label.f{display:block;font-size:12px;color:var(--muted);font-weight:650;margin:9px 0 4px}
input[type=text],input[type=email],input[type=password],select{width:100%;background:#fff;border:1px solid var(--edge);border-radius:10px;padding:9px 11px;font:inherit;color:var(--ink);outline:none}
input:focus{border-color:var(--orange);box-shadow:0 0 0 3px rgba(240,102,28,.15)}
.idrow{display:flex;gap:8px}.idrow code{flex:1;min-width:0;background:var(--plastic);border:1px solid var(--edge);border-radius:10px;padding:9px 11px;font:12px ui-monospace,monospace;color:var(--muted);overflow:hidden;text-overflow:ellipsis;white-space:nowrap}
.row{display:flex;gap:10px;align-items:center;margin-top:14px;flex-wrap:wrap}
.msg{font-size:12.5px;color:var(--muted)}.msg.ok{color:var(--green)}.msg.err{color:var(--red)}
.hint{font-size:12px;color:var(--muted);margin-top:10px}
.scol{display:flex;flex-direction:column;gap:10px;min-width:0}.gmsg{margin-top:6px;min-height:16px;font-size:12px}
.idrow input{flex:1;min-width:0}
.idgrid{display:grid;grid-template-columns:minmax(0,1fr) auto;column-gap:8px;align-items:center}.idgrid .span{grid-column:1/-1}.idgrid .btn{width:100%}.idrow .btn{flex:none}
.tg{display:flex;justify-content:space-between;align-items:center;gap:14px;padding:7px 0;border-bottom:1px dashed var(--edge)}
.tg:last-child{border-bottom:0}.tg .d{font-size:12px;color:var(--muted)}
.sw{position:relative;width:44px;height:24px;flex:none}.sw input{opacity:0;width:0;height:0}
.sw span{position:absolute;inset:0;background:#c9c6bd;border-radius:999px;cursor:pointer;transition:.2s;box-shadow:inset 0 1px 2px rgba(0,0,0,.2)}
.sw span::before{content:"";position:absolute;width:18px;height:18px;left:3px;top:3px;background:#fff;border-radius:50%;transition:.2s;box-shadow:0 1px 2px rgba(0,0,0,.3)}
.sw input:checked+span{background:var(--orange)}.sw input:checked+span::before{transform:translateX(20px)}
.stabs{display:flex;flex:none;margin-bottom:10px}.stabs .seg{margin-left:0}
.spage{display:none}.spage.on{display:grid}.sgrid .wide{grid-column:1/-1}
.tg.sub{padding-left:16px}.tg.off{opacity:.5}
.snd{flex:none;align-self:center;width:42px;height:38px;border:1px solid var(--edge);border-radius:10px;background:var(--plastic);color:var(--ink);cursor:pointer;
  display:grid;place-items:center;box-shadow:0 2px 0 var(--edge)}
.snd:hover{background:#fff}.snd svg{width:20px;height:20px}.snd .x{display:none}.snd.mute .w{display:none}.snd.mute .x{display:inline}
.snd.mute{color:var(--muted)}
.modal{position:fixed;inset:0;background:rgba(40,35,25,.45);display:none;place-items:center;backdrop-filter:blur(2px)}
.modal.on{display:grid}.modal .panel{width:min(420px,92vw)}
@media (max-width:760px){.main,.sgrid{grid-template-columns:1fr}}
/* VMU saves */
.vbar{display:flex;gap:8px;align-items:center;flex:none;flex-wrap:wrap}
.vbar .msg{margin-right:auto}
.vhint{flex:none;font-size:12px;color:var(--muted);margin:8px 2px}
.vhint b{color:var(--ink)} .vhint code{font:12px ui-monospace,monospace;background:var(--plastic);border:1px solid var(--edge);border-radius:6px;padding:1px 5px}
.vgrid{flex:1;min-height:0;overflow:auto;display:grid;grid-template-columns:repeat(auto-fill,minmax(250px,1fr));gap:8px;align-content:start;
  border-radius:12px;padding:2px;outline:2px dashed transparent;outline-offset:-2px;transition:outline-color .15s}
.vgrid.drop{outline-color:var(--orange);background:rgba(240,102,28,.06)}
.sv{display:flex;gap:10px;background:#fff;border:1px solid var(--edge);border-radius:10px;padding:8px;min-width:0}
.sv .ico{width:64px;height:64px;flex:none;border-radius:8px;background:var(--plastic);image-rendering:pixelated;object-fit:contain}
.sv .bd{min-width:0;flex:1;display:flex;flex-direction:column;gap:1px}
.sv .t{font-weight:650;white-space:nowrap;overflow:hidden;text-overflow:ellipsis}
.sv .n{font:12px ui-monospace,monospace;color:var(--muted);white-space:nowrap;overflow:hidden;text-overflow:ellipsis}
.sv .m{font-size:12px;color:var(--muted)}
.sv .tag{font-size:10px;font-weight:750;letter-spacing:.6px;border-radius:5px;padding:0 5px;margin-left:4px;background:var(--plastic);border:1px solid var(--edge);color:var(--muted)}
.sv .tag.game{color:var(--blue)} .sv .tag.lock{color:var(--red)}
.sv .acts{display:flex;gap:4px;margin-top:auto;padding-top:4px}
.sv .acts button{border:1px solid var(--edge);background:var(--plastic);color:var(--ink);border-radius:7px;padding:2px 8px;font:inherit;font-size:11.5px;font-weight:650;cursor:pointer}
.sv .acts button:hover{background:#fff} .sv .acts .del{margin-left:auto;color:var(--red)}
body[data-theme=midnight] .sv{background:#1d212b} body[data-theme=midnight] .sv .acts button:hover{background:#262b37}
body[data-theme=vmu] .sv{background:#a9c1a5;border-radius:4px} body[data-theme=vmu] .sv .ico{filter:grayscale(1) contrast(1.2) sepia(.4) hue-rotate(60deg)}
body[data-theme=classic] .sv,body[data-theme=classic] .sv .acts button{border-radius:2px}
body[data-theme=bios] .sv{background:rgba(255,255,255,.9)}
/* ===================== themes ===================== */
/* Classic: plain desktop-app look, like the first Tk version */
body[data-theme=classic]{--plastic:#d9d9d9;--plastic2:#e4e4e4;--edge:#a3a3a3;--shadow:none;--ink:#111;--muted:#555;--orange:#e8641b;
  background:#d9d9d9;font:12.5px/1.4 "DejaVu Sans","Noto Sans",Arial,sans-serif}
body[data-theme=classic] .panel{border-radius:3px;background:#e4e4e4}
body[data-theme=classic] .panel h2{text-transform:none;letter-spacing:0;font-size:13px;color:#111}
body[data-theme=classic] .panel h2::before{display:none}
body[data-theme=classic] .nav,body[data-theme=classic] .seg{border-radius:3px;padding:2px;box-shadow:none}
body[data-theme=classic] .nav button,body[data-theme=classic] .seg button{border-radius:2px}
body[data-theme=classic] .nav button.on,body[data-theme=classic] .seg button.on{background:#fff;box-shadow:inset 0 0 0 1px #a3a3a3}
body[data-theme=classic] .lcd{background:#e4e4e4;box-shadow:none;border-radius:2px;color:#111;font-family:inherit;padding:4px 6px}
body[data-theme=classic] .lcd::after{display:none}
body[data-theme=classic] .lcd .st{text-transform:none;letter-spacing:0;font-size:17px}
body[data-theme=classic] .lcd .ic i{border-radius:50%}
body[data-theme=classic] .go,body[data-theme=classic] .btn{border-radius:3px;background:#ececec;color:#111;border:1px solid #8c8c8c;box-shadow:inset 1px 1px 0 #fff;font-weight:500}
body[data-theme=classic] .go:hover,body[data-theme=classic] .btn:hover{background:#f6f6f6;filter:none}
body[data-theme=classic] .btn.pri{background:#ececec;color:#111;border-color:#8c8c8c}
body[data-theme=classic] .screen{border-radius:0;border:1px solid #777;background:#111;box-shadow:none}
body[data-theme=classic] .p{border-radius:2px}
body[data-theme=classic] .p .av,body[data-theme=classic] .p .cv{border-radius:2px}
body[data-theme=classic] input[type=text],body[data-theme=classic] input[type=email],body[data-theme=classic] input[type=password],body[data-theme=classic] select,
body[data-theme=classic] .idrow code{border-radius:2px}
body[data-theme=classic] .sw span{border-radius:3px}body[data-theme=classic] .sw span::before{border-radius:2px}
body[data-theme=classic] .sw input:checked+span{background:#3a75c4}

/* System Menu: bright blue sky and white panels, like the console's menu screens */
body[data-theme=bios]{--plastic:#eaf2fc;--plastic2:rgba(255,255,255,.82);--edge:#b9cfe9;--ink:#13315c;--muted:#5874a0;--orange:#f0661c;
  --shadow:0 4px 16px rgba(20,60,120,.15);
  background:radial-gradient(1200px 600px at 20% -10%,#ffffff,transparent 60%),linear-gradient(170deg,#3f7fd4 0%,#86b4ea 45%,#dcebfb 100%) fixed}
body[data-theme=bios] .panel{backdrop-filter:blur(6px);border-radius:16px}
body[data-theme=bios] header h1{color:#13315c}
body[data-theme=bios] header .sub{color:#3d5f93}
body[data-theme=bios] .lcd{background:linear-gradient(180deg,#ffffff,#dbe9fa);color:#13315c;box-shadow:inset 0 0 0 1px #b9cfe9,inset 0 -8px 16px rgba(60,120,200,.12);
  font-family:inherit;border-radius:12px}
body[data-theme=bios] .lcd::after{display:none}
body[data-theme=bios] .lcd .st{letter-spacing:.5px;text-transform:none;font-size:19px}
body[data-theme=bios] .lcd .ic i{background:#2f6fd0;border-radius:50%}
body[data-theme=bios] .go{border-radius:999px}
body[data-theme=bios] .screen{background:#0e2140;border-color:#1d3a66;color:#d6e6ff}
body[data-theme=bios] .p{background:rgba(255,255,255,.9)}
body[data-theme=bios] .sw input:checked+span{background:#2f6fd0}

/* Midnight: dark, with an amber status display */
body[data-theme=midnight]{--plastic:#1d212b;--plastic2:#161920;--edge:#2a2f3c;--ink:#e6e8ee;--muted:#8b92a3;--orange:#ff7a1a;
  --shadow:0 1px 0 rgba(255,255,255,.03) inset;background:#0d0f14}
body[data-theme=midnight] .lcd{background:#120d05;color:#ffb347;box-shadow:inset 0 0 0 1px #3a2a12,inset 0 0 18px rgba(255,140,0,.12);text-shadow:0 0 6px rgba(255,160,40,.45)}
body[data-theme=midnight] .lcd::after{opacity:.5}
body[data-theme=midnight] .lcd .ic i{background:#ffb347}
body[data-theme=midnight] .go.stop{background:#262b37;color:#e6e8ee;border-color:#353b4a;box-shadow:0 2px 0 #11141a}
body[data-theme=midnight] .p{background:#1d212b}
body[data-theme=midnight] .seg button.on,body[data-theme=midnight] .nav button.on{background:#2a2f3c;color:#fff}
body[data-theme=midnight] .btn:hover{background:#262b37}
body[data-theme=midnight] .btn.pri{color:#1a0d00}
body[data-theme=midnight] input[type=text],body[data-theme=midnight] input[type=email],body[data-theme=midnight] input[type=password],body[data-theme=midnight] select{background:#0d0f14;color:#e6e8ee}
body[data-theme=midnight] .screen{background:#090b10;border-color:#1d212b;box-shadow:none}
body[data-theme=midnight] .sw span{background:#3a4050}

/* VMU: everything on the memory card's green LCD */
body[data-theme=vmu]{--plastic:#9fb79b;--plastic2:#a9c1a5;--edge:#1e2b1f;--ink:#1e2b1f;--muted:#3f5540;--orange:#1e2b1f;--green:#1e2b1f;--red:#5a1d1d;
  --shadow:none;background:#8fa78b;font:13px/1.4 ui-monospace,"DejaVu Sans Mono","Liberation Mono",monospace}
body[data-theme=vmu] .panel{border-width:2px;border-radius:6px}
body[data-theme=vmu] .panel h2::before{border-radius:1px}
body[data-theme=vmu] .lcd{box-shadow:none;border:2px solid #1e2b1f;border-radius:4px}
body[data-theme=vmu] .go,body[data-theme=vmu] .btn.pri{background:#1e2b1f;color:#a9c1a5;border-color:#1e2b1f;box-shadow:none;border-radius:4px}
body[data-theme=vmu] .go.stop{background:#a9c1a5;color:#1e2b1f;border:2px solid #1e2b1f}
body[data-theme=vmu] .btn{border-radius:4px;box-shadow:none}
body[data-theme=vmu] .screen{background:#a9c1a5;color:#1e2b1f;border:2px solid #1e2b1f;box-shadow:none;border-radius:4px}
body[data-theme=vmu] .screen .w,body[data-theme=vmu] .screen .e,body[data-theme=vmu] .screen .c,body[data-theme=vmu] .screen .g{color:#1e2b1f;font-weight:700}
body[data-theme=vmu] .p{background:#a9c1a5;border-radius:4px}
body[data-theme=vmu] .p .av,body[data-theme=vmu] .p .cv{filter:grayscale(1) contrast(1.2) sepia(.4) hue-rotate(60deg);border-radius:3px}
body[data-theme=vmu] .seg button.on,body[data-theme=vmu] .nav button.on{background:#1e2b1f;color:#a9c1a5}
body[data-theme=vmu] input[type=text],body[data-theme=vmu] input[type=email],body[data-theme=vmu] input[type=password],body[data-theme=vmu] select{background:#b6ccb2;border-radius:4px}
body[data-theme=vmu] .sw span{background:#7f977c}body[data-theme=vmu] .sw input:checked+span{background:#1e2b1f}
body[data-theme=vmu] .sw span::before{background:#b6ccb2}
/* theme picker */
.themes{display:flex;gap:8px;flex-wrap:wrap}
.th{border:1px solid var(--edge);background:var(--plastic);color:var(--ink);border-radius:10px;padding:6px 10px 6px 6px;cursor:pointer;font:inherit;
  display:flex;align-items:center;gap:8px}
.th.on{outline:2px solid var(--orange);outline-offset:1px}
.th i{width:30px;height:20px;border-radius:5px;display:block;border:1px solid rgba(0,0,0,.2)}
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
  <nav class="nav"><button class="on" data-v="home">Home</button><button data-v="vmu">VMU</button><button data-v="sylverant">Sylverant</button><button data-v="settings">Settings</button></nav>
</header>

<section class="view on" id="v-home" style="gap:10px">
  <div class="panel" style="flex:none">
    <div class="status">
      <div class="lcd" id="lcd" data-tone="off">
        <div class="txt"><div class="st" id="state">Stopped</div><div class="dt" id="detail"></div></div>
        <div class="tm" id="timer"></div>
        <div class="ic"><i id="ic-modem" title="Modem"></i><i id="ic-call" title="Call"></i><i id="ic-net" title="Online"></i></div>
      </div>
      <button class="snd" id="snd" title="Hear the handshake" aria-label="Hear the handshake" aria-pressed="true"><svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><path d="M4 9h4l5-4v14l-5-4H4z" fill="currentColor" stroke-linejoin="round"/><path class="w" d="M16.5 8.5a5 5 0 0 1 0 7M19 6a8.5 8.5 0 0 1 0 12"/><path class="x" d="M17 9l5 6M22 9l-5 6"/></svg></button>
      <button class="go" id="go">Start</button>
    </div>
    <div class="info">
      <span>Playing: <b id="i-game">-</b></span><span>Modem: <b id="i-modem">-</b></span><span>Speed: <b id="i-speed">-</b></span><span>Last lookup: <b id="i-lookup">-</b></span>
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
      <div class="syl" id="syl" title="Sylverant (PSO server) - includes players Dreamcast Now doesn't see"></div>
    </div>
  </div>
  </div>
</section>

<section class="view" id="v-vmu">
  <div class="panel" style="flex:1;min-height:0;display:flex;flex-direction:column">
    <h2>VMU saves</h2>
    <div class="vbar">
      <span class="msg" id="vsum">Loading…</span>
      <button class="btn pri" id="vadd">Add saves…</button>
      <button class="btn" id="vfolder">Open folder</button>
      <input type="file" id="vfile" multiple accept=".vms,.vmi,.dci,.VMS,.VMI,.DCI" style="display:none">
    </div>
    <div class="vhint" id="vhint"></div>
    <div class="vgrid" id="vgrid"></div>
  </div>
</section>

<section class="view" id="v-sylverant" style="gap:8px">
  <div class="flex" style="display:flex;gap:6px;align-items:center;flex:none">
    <button class="btn" data-syl="https://sylverant.net/">Home</button>
    <button class="btn" data-syl="https://account.sylverant.net/status">Server status</button>
    <button class="btn" data-syl="https://sylverant.net/quest-list/">Quests</button>
    <button class="btn" data-syl="https://sylverant.net/server-commands/">Commands</button>
    <button class="btn" data-syl="https://account.sylverant.net/">Account</button>
    <span class="msg" id="sylcount" style="margin-left:auto"></span>
  </div>
  <iframe id="sylframe" style="flex:1;min-height:0;width:100%;border:1px solid var(--edge);border-radius:12px;background:#fff" referrerpolicy="no-referrer"></iframe>
</section>

<section class="view" id="v-settings">
  <div class="stabs"><div class="seg" id="stabs">
    <button class="on" data-p="general">General</button><button data-p="online">Online profiles</button><button data-p="advanced">Advanced</button>
  </div></div>
  <div class="spage sgrid on" id="sp-general">
    <div class="panel">
      <h2>Sound</h2>
      <div id="tg-sound"></div>
    </div>
    <div class="panel">
      <h2>Modem</h2>
      <select id="modemsel" aria-label="Modem">
        <option value="auto">Auto (Apple USB Modem as a softmodem if it is plugged in)</option>
        <option value="softv90">Apple USB Modem - softmodem (up to 48k on the Dreamcast)</option>
        <option value="at">Voice modem (AT commands, like DreamPi)</option>
      </select>
      <div id="devrow">
        <label class="f" for="device">Modem device</label>
        <input type="text" id="device" placeholder="Auto-detect (e.g. /dev/ttyACM0)">
      </div>
      <div class="hint">Modem changes apply the next time you press Start.</div>
    </div>
    <div class="panel wide"><h2>Look</h2><div class="themes" id="themes"></div></div>
  </div>
  <div class="spage sgrid" id="sp-online">
    <div class="panel">
      <h2>Dreamcast Now</h2>
      <div id="tg-dcnow"></div>
      <div class="idgrid">
        <label class="f span" for="idfrom">Use your Raspberry Pi DreamPi's ID <span style="font-weight:500">(same player on both)</span></label>
        <input type="text" id="idfrom" placeholder="dreampi.local, IP, MAC or ID"><button class="btn" id="idimport">Use DreamPi's ID</button>
        <div class="msg gmsg span" id="idmsg" style="min-height:0"></div>
        <label class="f span" for="user">Username</label>
        <input type="text" id="user" maxlength="500" placeholder="Shown on Dreamcast Now"><button class="btn" id="idreset" style="visibility:hidden" title="Go back to this PC's own ID">Use this PC's ID</button>
      </div>
      <label class="f" for="email">Gravatar email <span style="font-weight:500">(optional picture; only a hash is sent)</span></label>
      <input type="email" id="email" placeholder="you@example.com">
      <div class="row"><button class="btn pri" id="save">Save profile</button><button class="btn" id="gcheck">Check Gravatar</button><button class="btn" id="gchange" title="Opens gravatar.com in a new tab; log in with the same email">Change picture</button><span id="grow" style="display:none"><img id="gimg" alt="Your Gravatar" width="34" height="34" style="border-radius:6px;display:block"></span></div>
      <div class="msg gmsg" id="gmsg"></div>
    </div>
    <div class="scol">
      <div class="panel">
        <h2>Your ID</h2>
        <div class="idrow"><code id="dcid"></code><button class="btn" id="idshow" style="width:72px">Show</button><button class="btn" id="copy">Copy</button></div>
        <div class="hint"><span id="idwho"></span> · name: <b id="idname">…</b><br>Keep it private: anyone with it can rename you.</div>
      </div>
      <div class="panel">
        <h2>Discord</h2>
        <div id="tg-discord"></div>
        <div id="discordrow">
          <label class="f" for="discordid">Discord application ID <span style="font-weight:500">(for "Playing …")</span></label>
          <input type="text" id="discordid" placeholder="e.g. 1234567890123456789">
          <div class="hint" id="discordmsg"></div>
        </div>
      </div>
    </div>
  </div>
  <div class="spage sgrid" id="sp-advanced">
    <div class="panel wide"><div class="hint" style="margin:0">The defaults suit almost everyone. Change these only to troubleshoot a game or a modem.</div></div>
    <div class="panel"><h2>Connection</h2><div id="tg-conn"></div></div>
    <div class="panel"><h2>Diagnosis</h2><div id="tg-diag"></div></div>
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
  answering:["Connecting","The Dreamcast is calling. Answering…"],
  connected:["Connected","Have fun!"],
  ended:["Hung up","Resetting the modem…"],
  dropped:["Call dropped","The connection was lost."],
  hangup_wait:["Hang up","The Dreamcast is still on the last call. Cancel or hang up on the Dreamcast, then connect again."],
  error:["Error","Check the log below."]
};
const TOGGLES={
  sound:[
    ["handshake_sound","Hear the handshake (softmodem only)","Play the dial tone and modem handshake through your PC speakers, like an old modem. Also the speaker button next to Start."],
    ["listen_always","Keep listening during the call (softmodem only)","Leave the modem sound on for the whole call, so you hear retrains and renegotiations.","handshake_sound"]],
  dcnow:[
    ["dcnow","Report to Dreamcast Now","Show up on dreamcast.online/now while you play."]],
  discord:[
    ["discord","Show on Discord","Your game as your Discord status."]],
  conn:[
    ["fixes","DreamPi game fixes","DreamPi's patches: packet fixes for GameSpy games, NBA 2K2 and Planet Ring, and redirects from dead game servers to their replacements. Only turn off if you have a reason to, e.g. when you connect something other than a Dreamcast, like an old PC."],
    ["port_forwarding","Port forwarding","For peer-to-peer games. Uses UPnP on your router if available."],
    ["pap","Ask for a login (PAP)","Try this if a game fails while logging in."],
    ["data_only","Data-only answer (blind dial)","No dial tone, the modem just answers. Set the Dreamcast to blind dial. Games that can't blind dial (e.g. Quake III Arena) won't connect. Turns on by itself for modems without voice mode."]],
  diag:[
    ["record_calls","Record calls","Save every call's line audio (last 30 min) and logs in the captures folder, to find out why a call dropped (softmodem only)."],
    ["verbose","Verbose log","Show every modem command and pppd's debug output in the log."]]
};
let S={settings:{},running:false,id:""}, since=null, me=new Set(), list="online", PL={online:[],offline:[]};
let siteNameFor=null, siteName="";

function setState(st,detail,cf,running){
  const [label,hint]=STATES[st]||[st,""];
  $("state").textContent=label; $("state").classList.toggle("blink",st==="answering");
  $("detail").textContent=detail||hint; $("detail").title=detail||hint;
  $("lcd").dataset.tone={connected:"on",listening:(detail&&/^Call dropped/.test(detail))?"err":"ready",starting:"busy",
    answering:"busy",error:"err",dropped:"err",hangup_wait:"busy"}[st]||"off";
  since=(cf!=null)?Date.now()-cf*1000:null; tick();
  $("ic-modem").classList.toggle("on",["listening","answering","connected","ended"].includes(st));
  $("ic-call").classList.toggle("on",["answering","connected"].includes(st));
  $("ic-net").classList.toggle("on",st==="connected");
  S.state=st; showGame();
  S.running=running; $("go").classList.toggle("stop",running);
  $("go").textContent=running?"Stop":"Start"; vmuHint();
}
function tick(){
  if(since==null){$("timer").textContent="";return}
  const s=Math.floor((Date.now()-since)/1000);
  $("timer").textContent=[Math.floor(s/3600),Math.floor(s/60)%60,s%60].map((n,i)=>i?String(n).padStart(2,"0"):n).join(":");
}
setInterval(tick,1000);
function setInfo(k,v){const el=$("i-"+k); if(el){el.textContent=v||"-"; el.title=v||""}
  if(k==="discord") $("discordmsg").textContent=v||"";}
function showGame(){ const g=(S.info||{}).game;
  if(S.state==="connected"){ $("detail").textContent=g?("Playing "+g):"Have fun!"; $("state").textContent="Connected"; } }
function addLog(line){
  const el=$("log"), atEnd=el.scrollTop+el.clientHeight>=el.scrollHeight-24, sp=document.createElement("span");
  sp.textContent=line;
  if(/ERROR|Traceback|Error /.test(line)) sp.className="e"; else if(/WARNING/.test(line)) sp.className="w";
  else if(line.startsWith("$")) sp.className="c"; else if(/connected|Hearing digits|dialled/i.test(line)) sp.className="g";
  el.appendChild(sp); while(el.childNodes.length>2000) el.removeChild(el.firstChild);
  if(atEnd) el.scrollTop=el.scrollHeight;
}
const THEMES=[
  ["console","Console","linear-gradient(135deg,#f6f5f1 50%,#a9c1a5 50%)"],
  ["classic","Classic","linear-gradient(135deg,#d9d9d9 50%,#111 50%)"],
  ["bios","System Menu","linear-gradient(135deg,#3f7fd4 50%,#ffffff 50%)"],
  ["midnight","Midnight","linear-gradient(135deg,#161920 50%,#ffb347 50%)"],
  ["vmu","VMU","linear-gradient(135deg,#a9c1a5 50%,#1e2b1f 50%)"]
];
function applyTheme(t){document.body.dataset.theme=t||"console";
  document.querySelectorAll(".th").forEach(b=>b.classList.toggle("on",b.dataset.t===document.body.dataset.theme))}
function renderThemes(){
  $("themes").innerHTML=THEMES.map(([k,n,sw])=>`<button class="th" data-t="${k}"><i style="background:${sw}"></i>${n}</button>`).join("");
  document.querySelectorAll(".th").forEach(b=>b.onclick=()=>{applyTheme(b.dataset.t); S.settings.theme=b.dataset.t; api("/api/settings",{theme:b.dataset.t})});
  applyTheme(S.settings.theme);
}
function tgRow([k,t,d,parent],s){
  let on=!!s[k], cls="tg";
  if(parent){cls+=" sub"; if(!s[parent]) cls+=" off";}
  return `<div class="${cls}"><div><div class="t">${t}</div><div class="d">${d}</div></div>
    <label class="sw"><input type="checkbox" data-k="${k}" ${on?"checked":""} ${parent&&!s[parent]?"disabled":""}><span></span></label></div>`;
}
function setSetting(patch){
  Object.assign(S.settings,patch); renderSettings();
  return api("/api/settings",patch).then(r=>{S.settings=r.settings; renderSettings(); vmuHint()});
}
function renderSettings(){
  const s=S.settings; renderThemes();
  for(const g in TOGGLES) $("tg-"+g).innerHTML=TOGGLES[g].map(r=>tgRow(r,s)).join("");
  document.querySelectorAll("#v-settings .tg input").forEach(i=>i.onchange=()=>{
    setSetting({[i.dataset.k]:i.checked});
  });
  const sv=(s.modem||"auto")==="softv90";
  $("devrow").style.display=sv?"none":""; $("discordrow").style.display=s.discord?"":"none";
  const snd=$("snd"), on=!!s.handshake_sound; snd.classList.toggle("mute",!on); snd.setAttribute("aria-pressed",on);
  snd.title=(on?"Handshake sound on (click to mute)":"Handshake sound off (click to hear it)")+" (softmodem only)";
  if(document.activeElement!==$("modemsel")) $("modemsel").value=s.modem||"auto";
  for(const [id,k] of [["device","device"],["user","username"],["email","email"],["discordid","discord_app_id"]])
    if(document.activeElement!==$(id)) $(id).value=s[k]||"";
  me=new Set([(s.username||"").toLowerCase(),("unnamed_"+(S.id||"").slice(0,6)),siteName.toLowerCase()]);
}
document.querySelectorAll("#stabs button").forEach(t=>t.onclick=()=>{
  document.querySelectorAll("#stabs button").forEach(x=>x.classList.toggle("on",x===t));
  document.querySelectorAll(".spage").forEach(p=>p.classList.toggle("on",p.id==="sp-"+t.dataset.p));
});
$("snd").onclick=()=>setSetting({handshake_sound:!S.settings.handshake_sound});
$("device").onchange=()=>api("/api/settings",{device:$("device").value});
$("modemsel").onchange=()=>setSetting({modem:$("modemsel").value});
$("discordid").onchange=()=>api("/api/settings",{discord_app_id:$("discordid").value.trim()}).then(r=>S.settings=r.settings);

function connect(){
  const es=new EventSource("/events?t="+T);
  es.onmessage=e=>{
    const m=JSON.parse(e.data);
    if(m.type==="snapshot"){
      S=m; showId(); renderSettings(); renderPlayers();
      $("log").textContent=""; m.log.forEach(addLog);
      ["game","modem","speed","lookup","dcnow","fixes","discord"].forEach(k=>setInfo(k,m.info[k])); vmuHint();
      setState(m.state,m.detail,m.connected_for,m.running);
    } else if(m.type==="state"){ setState(m.state,m.detail,m.connected_for,m.running); if(m.state==="connected") setTimeout(loadPlayers,20000) }
    else if(m.type==="log") addLog(m.line);
    else if(m.type==="info"){ setInfo(m.key,m.value); if(m.key==="vmu"){S.info=Object.assign(S.info||{},{vmu:m.value}); vmuHint();} if(m.key==="game"||m.key==="discord") S.info=Object.assign(S.info||{},{[m.key]:m.value}); showGame(); }
    else if(m.type==="info_reset") ["game","modem","speed","lookup","dcnow","fixes"].forEach(k=>setInfo(k,""));
    else if(m.type==="need_password") askPassword(m.reason);
    else if(m.type==="vmu") loadVmu();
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
let idShown=false;
function idText(){ return idShown?S.id:(S.id||"").slice(0,6)+"••••••••••••" }
function showId(){
  $("dcid").textContent=idText();
  $("idwho").textContent=S.own_id?"This PC's own ID":"Your DreamPi's ID";
  $("idreset").style.visibility=S.own_id?"hidden":"visible";
  loadSiteName();
}

async function loadSiteName(force){
  if(!S.id||(siteNameFor===S.id&&!force)) return;
  siteNameFor=S.id; $("idname").textContent="…";
  const r=await api("/api/dcnow/profile",{}).catch(e=>({error:String(e)}));
  showSiteName(r);
}
function showSiteName(r){
  if(!r||r.error){$("idname").textContent="(couldn't check)"; return}
  const n=r.username||"", unnamed=n.startsWith("Unnamed_");
  $("idname").textContent=unnamed?n+" (no name saved yet)":n;
  siteName=unnamed?"":n; if(siteName) me.add(siteName.toLowerCase());
}
async function setId(body){
  const m=$("idmsg"); m.className="msg gmsg span"; m.textContent=body.reset?"":"Looking…";
  $("idimport").disabled=$("idreset").disabled=true;
  const r=await api("/api/dcnow/id",body).catch(e=>({error:String(e)}));
  $("idimport").disabled=$("idreset").disabled=false;
  if(r.error){m.className="msg gmsg span err"; m.textContent=r.error; return}
  S.id=r.id; S.own_id=r.own_id; if(r.settings) S.settings=r.settings;
  siteNameFor=S.id; $("dcid").textContent=idText(); showSiteName(r.profile);
  $("idwho").textContent=S.own_id?"This PC's own ID":"Your DreamPi's ID";
  $("idreset").style.visibility=S.own_id?"hidden":"visible";
  renderSettings(); renderPlayers();
  m.className="msg gmsg span ok"; m.textContent=(body.reset?"Back to this PC's ID.":"Done, using your DreamPi's ID.")+(r.running?" Applies at next Start.":""); m.title=r.source||"";
  if(!body.reset) $("idfrom").value="";
}
$("idimport").onclick=()=>setId({from:$("idfrom").value});
$("idfrom").onkeydown=e=>{if(e.key==="Enter")$("idimport").click()};
$("idreset").onclick=()=>setId({reset:true});
$("idshow").onclick=()=>{idShown=!idShown; $("idshow").textContent=idShown?"Hide":"Show"; $("dcid").textContent=idText()};
$("copy").onclick=()=>navigator.clipboard.writeText(S.id).then(()=>{$("copy").textContent="Copied";setTimeout(()=>$("copy").textContent="Copy",1500)});
$("gchange").onclick=()=>window.open("https://gravatar.com/profile/avatars","_blank","noopener");
$("gcheck").onclick=async()=>{
  const m=$("gmsg"); m.className="msg gmsg"; m.textContent="Checking…"; $("grow").style.display="none"; $("gcheck").disabled=true;
  const r=await api("/api/gravatar",{email:$("email").value}).catch(e=>({error:String(e)}));
  $("gcheck").disabled=false;
  if(r.error){m.className="msg gmsg err"; m.textContent=r.error}
  else if(r.registered){m.className="msg gmsg ok"; m.textContent="This picture shows on Dreamcast Now."; $("gimg").src=r.image; $("grow").style.display=""}
  else {m.className="msg gmsg err"; m.innerHTML='No picture for this email yet: add one at <a href="https://gravatar.com" target="_blank" rel="noopener">gravatar.com</a>.'}
};
$("save").onclick=async()=>{
  const m=$("gmsg"); m.className="msg gmsg"; m.textContent="Saving…"; $("grow").style.display="none"; $("save").disabled=true;
  const r=await api("/api/profile",{username:$("user").value,email:$("email").value}).catch(e=>({error:String(e)}));
  loadSiteName(true);
  $("save").disabled=false;
  if(r.ok){m.className="msg gmsg ok"; m.textContent="Saved! Your name shows on Dreamcast Now."}
  else {m.className="msg gmsg err"; m.textContent="Couldn't save: "+r.error}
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
document.querySelectorAll(".seg button[data-l]").forEach(b=>b.onclick=()=>{
  list=b.dataset.l; document.querySelectorAll(".seg button[data-l]").forEach(x=>x.classList.toggle("on",x===b)); renderPlayers();
});
loadPlayers(); setInterval(loadPlayers,60000);
async function loadSylverant(){
  const r=await api("/api/sylverant").catch(e=>({error:String(e)})), el=$("syl");
  if(r.error){el.textContent="Sylverant: status unavailable"; return}
  const ships=r.ships.filter(x=>x[1]>0).map(x=>`${x[0]} ${x[1]}`).join(" · ");
  el.innerHTML=`<b>Sylverant (PSO):</b> ${r.total} hunter${r.total===1?"":"s"} online${ships?" - "+ships:""}`;
  $("sylcount").innerHTML=el.innerHTML;
}
loadSylverant(); setInterval(loadSylverant,60000);
document.querySelectorAll("[data-syl]").forEach(b=>b.onclick=()=>{$("sylframe").src=b.dataset.syl});
// ---- VMU saves ----
let VS={saves:[],dir:""};
function vmuHint(){
  const url=S.running&&(S.info||{}).vmu;
  $("vhint").innerHTML=url?`Dreamcast page is up: open <code>${url.replace(/[<>&]/g,"")}</code> in the Dreamcast's web browser to back up or restore saves.`
    :'While the Dreamcast is connected, open <code>http://vmu.local</code> in its web browser to back up or restore saves. Or drop <b>.VMS</b>/<b>.VMI</b>/<b>.DCI</b> files here.';
}
async function loadVmu(){
  const r=await api("/api/vmu").catch(e=>({error:String(e)}));
  if(r.error){$("vsum").textContent="Couldn't read the saves folder"; return}
  VS=r; renderVmu();
}
function renderVmu(){
  const n=VS.saves.length;
  $("vsum").textContent=n?`${n} save${n===1?"":"s"} · ${VS.blocks} blocks (a VMU holds 200)`:"No saves yet";
  $("vsum").title=VS.dir;
  const g=$("vgrid"); g.innerHTML="";
  if(!n){g.innerHTML='<div class="empty" style="grid-column:1/-1">No saves yet. Upload one from the Dreamcast\'s browser, or drop save files here.</div>'; return}
  VS.saves.forEach(s=>{
    const d=document.createElement("div"); d.className="sv";
    const img=document.createElement("img"); img.className="ico"; img.alt="";
    if(s.frames) img.src=`/vmu/icon/${s.id}.gif?t=${T}&v=${s.mtime}`;
    const bd=document.createElement("div"); bd.className="bd";
    const t=document.createElement("div"); t.className="t"; t.textContent=s.long||s.short||s.vmu_name; t.title=t.textContent;
    const nm=document.createElement("div"); nm.className="n"; nm.textContent=s.vmu_name;
    const tag=document.createElement("span"); tag.className="tag"+(s.type==="game"?" game":""); tag.textContent=s.type.toUpperCase(); nm.append(tag);
    if(s.protected){const l=document.createElement("span"); l.className="tag lock"; l.textContent="NO COPY"; l.title="Copy-protected: the game may refuse it on another VMU"; nm.append(l)}
    const m=document.createElement("div"); m.className="m"; m.textContent=`${s.date} · ${s.blocks} block${s.blocks===1?"":"s"}`;
    const a=document.createElement("div"); a.className="acts";
    const b=(label,title,fn,cls)=>{const x=document.createElement("button"); x.textContent=label; x.title=title; if(cls) x.className=cls; x.onclick=fn; a.append(x)};
    const dl=f=>{const l=document.createElement("a"); l.href=`/vmu/file/${s.id}.${f}?t=${T}`; l.download=""; document.body.append(l); l.click(); l.remove()};
    b("DCI","Download as .DCI (DreamShell, emulators)",()=>dl("dci"));
    b("VMS+VMI","Download the .VMS and .VMI pair",()=>{dl("vms"); setTimeout(()=>dl("vmi"),300)});
    b("Delete","Delete from this PC",async()=>{ if(!confirm(`Delete ${s.vmu_name} (${t.textContent}) from this PC?`)) return;
      await api("/api/vmu/delete",{id:s.id}); loadVmu(); },"del");
    bd.append(t,nm,m,a); d.append(img,bd); g.append(d);
  });
}
async function importFiles(list){
  const files=await Promise.all([...list].map(f=>f.arrayBuffer().then(buf=>{
    let bin=""; const u=new Uint8Array(buf); for(let i=0;i<u.length;i+=8192) bin+=String.fromCharCode.apply(null,u.subarray(i,i+8192));
    return {name:f.name,data:btoa(bin)};})));
  if(!files.length) return;
  $("vsum").textContent="Adding…";
  const r=await api("/api/vmu/import",{files}).catch(e=>({errors:[String(e)],added:[]}));
  await loadVmu();
  if(r.errors&&r.errors.length) alert((r.added.length?`Added ${r.added.length}. `:"")+"Couldn't add:\n"+r.errors.join("\n"));
}
$("vadd").onclick=()=>$("vfile").click();
$("vfile").onchange=()=>{importFiles($("vfile").files); $("vfile").value=""};
$("vfolder").onclick=()=>api("/api/vmu/folder",{}).then(r=>{if(!r.ok) alert("Saves folder: "+r.dir)});
(()=>{const g=$("vgrid");
  g.ondragover=e=>{e.preventDefault(); g.classList.add("drop")};
  g.ondragleave=e=>{if(!g.contains(e.relatedTarget)) g.classList.remove("drop")};
  g.ondrop=e=>{e.preventDefault(); g.classList.remove("drop"); importFiles(e.dataTransfer.files)};
})();
loadVmu();

document.querySelectorAll(".nav button").forEach(t=>t.onclick=()=>{
  document.querySelectorAll(".nav button").forEach(x=>x.classList.toggle("on",x===t));
  document.querySelectorAll(".view").forEach(v=>v.classList.toggle("on",v.id==="v-"+t.dataset.v));
  if(t.dataset.v==="sylverant" && !$("sylframe").src) $("sylframe").src="https://sylverant.net/";
  if(t.dataset.v==="vmu") loadVmu();
});
if(location.hash.length>1){const b=document.querySelector(`.nav button[data-v="${location.hash.slice(1)}"]`); if(b) b.click();}
</script>
</body></html>
"""

if __name__ == "__main__":
    main()
