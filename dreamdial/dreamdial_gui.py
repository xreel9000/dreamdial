#!/usr/bin/env python3
"""
dreamdial_gui.py - modern UI for dreamdial_engine.py, with Dreamcast Now built in.

Run it as your normal user (not with sudo):
    python3 dreamdial_gui.py

It starts a small web server on 127.0.0.1 (random port, secret token) and opens
the UI in an app window (Chromium-family browsers) or a browser tab. Pressing
Start runs dreamdial_engine.py as root via pkexec, or via sudo with a password
typed into the UI if the desktop's password dialog isn't available.
Closing the window stops DreamDial and quits. Standard library only.
"""

import base64
import datetime
import fcntl
import hashlib
import html
import platform
import http.cookiejar
import json
import os
import queue
import re
import secrets
import shutil
import shlex
import signal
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
BACKEND = os.path.join(HERE, "dreamdial_engine.py")   # Python engine: only for the softmodem now
_EXE = ".exe" if os.name == "nt" else ""
# The C engine (../dreamdial-core, `make -C dreamdial-core`): hardware modems, no root needed.
# A packaged app puts it next to this file.
CORE_CANDIDATES = (os.path.join(HERE, "dreamdial-core" + _EXE),
                   os.path.join(HERE, "..", "dreamdial-core", "build", "dreamdial-core" + _EXE))
PPPBRIDGE = os.path.join(HERE, "..", "src", "hw", "pppbridge.py")
APPLE_MODEM = ("05ac", "1401")
# Native windows (native/, built with `make -C native`): the modern interface in a plain
# WebKitGTK window, and the legacy interface (C + IUP).
WEB_APP = os.path.join(HERE, "native", "dreamdial-web" + _EXE)
LEGACY_APP = os.path.join(HERE, "native", "dreamdial-legacy" + _EXE)
CONFIG_DIR = os.path.join(os.environ.get("XDG_CONFIG_HOME", os.path.expanduser("~/.config")),
                          "dreamdial")
CONFIG_FILE = os.path.join(CONFIG_DIR, "settings.json")


def _move_old_folders():
    """The app was called "DreamPi for Linux" before DreamDial: move its settings, VMU saves,
    play history and window data over once. Merges, so a folder the C core already made is fine;
    a file that exists in both places keeps the new one."""
    config = os.environ.get("XDG_CONFIG_HOME") or os.path.expanduser("~/.config")
    data = os.environ.get("XDG_DATA_HOME") or os.path.expanduser("~/.local/share")
    pairs = [(os.path.join(config, "dreampi-linux"), CONFIG_DIR),
             (os.path.join(data, "dreampi-linux"), os.path.join(data, "dreamdial")),
             (os.path.join(data, "dreampi"), os.path.join(data, "dreamdial"))]   # WebKit window data
    def merge(old, new):
        os.makedirs(new, exist_ok=True)
        for name in os.listdir(old):
            o, n = os.path.join(old, name), os.path.join(new, name)
            if not os.path.lexists(n):
                shutil.move(o, n)
            elif os.path.isdir(o) and not os.path.islink(o) and os.path.isdir(n) and not os.path.islink(n):
                merge(o, n)      # e.g. vmu/ that the C core already created
        os.rmdir(old)            # only if everything moved; else the leftovers stay put

    for old, new in pairs:
        if os.path.isdir(old) and not os.path.islink(old):
            try:
                merge(old, new)
            except OSError:
                pass
    try:
        os.remove(os.path.join(data, "applications", "dreampi.desktop"))   # replaced by dreamdial.desktop
    except OSError:
        pass


_move_old_folders()
# SoftV90 handshake audio: the root backend writes it here, we play it as the desktop user
HANDSHAKE_FIFO = os.path.join(os.environ.get("XDG_RUNTIME_DIR") or "/tmp",
                              "dreamdial-%d-handshake.fifo" % os.getuid())

DCNOW_SITE = "http://dreamcast.online"   # the configure pages only work over http
DCNOW_LIST = "https://dreamcast.online/now/"
UA = "Mozilla/5.0 (X11; Linux x86_64) dreamdial"
IDLE_QUIT_SECONDS = 20   # no UI window connected for this long -> stop and quit


def _load(name):
    import importlib.util
    spec = importlib.util.spec_from_file_location(name, os.path.join(HERE, name + ".py"))
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


VMU = _load("dreamdial_vmu")
VMU_STORE = VMU.VmuStore(VMU.default_dir())
GAMES = _load("dreamdial_games")
ATA = _load("dreamdial_ata")
ATA_BACKUP_DIR = os.path.join(CONFIG_DIR, "ata")    # adapter settings before DreamDial changed them
# dial tone regions the backend knows (dreamdial_engine.DIAL_TONE_REGIONS, dreamdial-core's list)
DIAL_TONE_REGIONS = ("north-america", "uk", "europe", "france", "japan")

DEFAULTS = {
    "dcnow": True, "fixes": True, "low_lag": True, "port_forwarding": False,
    "pap": False, "verbose": False, "theme": "console",
    "discord": False, "discord_app_id": "",
    "device": "", "username": "", "email": "", "modem": "auto", "handshake_sound": True,
    "listen_always": False, "record_calls": False, "data_only": False,
    "dial_tone": "north-america",   # region (dreamdial_engine.DIAL_TONE_REGIONS)
    "friends": [],           # Dreamcast Now names starred in the player list
    "dcnow_id": "",          # empty = this PC's own ID; else e.g. the ID of the user's Raspberry Pi DreamPi
    "interface": "modern",   # "modern" = this web UI in an app window, "legacy" = the native C window
    # phone adapter (ATA), modem = "ata"
    "ata_host": "", "ata_model": "", "ata_profile": "",   # address, what it said it is, setup profile ("spa" / "")
    "ata_user": "admin", "ata_pass": "",
    "ata_port": 1,            # the adapter's phone port the Dreamcast is on
    "ata_ports": None,        # how many phone ports it has (None = unknown: let the player type any)
    "ata_gain": -6,           # volume to the Dreamcast, dB (shared by both ports on the SPA112)
    "ata_impedance": "600",
    "ata_down_max": 0,        # highest V.90 download speed to offer (0 = whatever the line allows)
}
SECRET_SETTINGS = ("ata_pass",)       # never sent to the page


def id_from_mac(mac):
    """DreamPi's Dreamcast Now ID: sha256 of the MAC written as AA:BB:CC:DD:EE:FF."""
    mac = "%012X" % mac if isinstance(mac, int) else re.sub(r"[^0-9A-Fa-f]", "", mac).upper()
    return hashlib.sha256(":".join(mac[i:i + 2] for i in range(0, 12, 2)).encode()).hexdigest()


APP_VERSION = "0.1"
# DreamPi our port was last compared with: release + the build date in dreampi.py's version stamp
# (v2.1 = 202608171113; master had no code changes after it as of 2026-12-14). If we ever compare
# with newer unreleased source, keep the release and change the date.
DREAMPI_COMPARED = "2.1 (2026-08-17 build)"
STATE_DIR = os.path.join(os.environ.get("XDG_STATE_HOME") or os.path.expanduser("~/.local/state"), "dreamdial")


def _build_info():
    """Commit and date when running from the git checkout; empty in a packaged app."""
    try:
        out = subprocess.run(["git", "-C", HERE, "log", "-1", "--format=%h %cd", "--date=short"],
                             capture_output=True, text=True, timeout=3)
        return out.stdout.strip() if out.returncode == 0 else ""
    except (OSError, subprocess.SubprocessError):
        return ""


def _os_name():
    try:
        with open("/etc/os-release") as f:
            kv = dict(l.rstrip("\n").split("=", 1) for l in f if "=" in l)
        name = kv.get("PRETTY_NAME", "").strip('"')
    except OSError:
        name = ""
    return "%s (%s %s)" % (name or platform.system(), platform.system(), platform.release())


def _count_lines(path):
    try:
        with open(path) as f:
            return sum(1 for l in f if l.strip() and not l.startswith("#"))
    except OSError:
        return 0


def about_info(ctrl):
    """What the Settings > About tab shows."""
    s = ctrl.settings
    core = next((p for p in CORE_CANDIDATES if os.access(p, os.X_OK)), None)
    modem = modem_model(ctrl)
    if ctrl.uses_softmodem() and not ctrl.ata_on_core():
        engine = "Python engine (needs your password to start)"
    else:
        engine = ("C engine (dreamdial-core %s)" % APP_VERSION) if core else "C engine: not built yet"
    try:
        games = GAMES.load_games(os.path.join(CONFIG_DIR, "games.json"), os.path.join(HERE, "games.json"))
        games_txt = "%d games, updated %s" % (len(games["games"]), games.get("updated", "?"))
    except Exception:
        games_txt = "?"
    dcnat = os.path.join(HERE, "dcnat.txt")
    try:
        dcnat_date = datetime.date.fromtimestamp(os.path.getmtime(dcnat)).isoformat()
    except OSError:
        dcnat_date = "?"
    return {
        "version": APP_VERSION,
        "build": _build_info(),
        "dreampi": DREAMPI_COMPARED,
        "modem": modem,
        "engine": engine,
        "os": _os_name(),
        "python": platform.python_version(),
        "games": games_txt,
        "servers": "%d server addresses, updated %s" % (_count_lines(dcnat), dcnat_date),
        "logs": STATE_DIR,
        "config": CONFIG_DIR,
        "vmu": VMU_STORE.path,
    }


def _sysfs(path):
    try:
        with open(path) as f:
            return f.read().strip()
    except OSError:
        return ""


def _usb_parent(dev):
    """The USB device (folder with idVendor) above a sysfs device, or None."""
    dev = os.path.realpath(dev)
    while dev not in ("/", "/sys"):
        if os.path.exists(os.path.join(dev, "idVendor")):
            return dev
        dev = os.path.dirname(dev)
    return None


def _at_identify(path, budget=6.0):
    """Ask a modem who it is (ATI3, AT+GMM). Only while DreamDial isn't using it.
    Returns {command: reply} for the commands it answered."""
    import termios
    out = {}
    try:
        fd = os.open(path, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
    except OSError as e:
        return {"error": "can't open %s (%s)" % (path, e.strerror)}
    try:
        t = termios.tcgetattr(fd)
        t[0] = t[1] = t[3] = 0
        t[2] = termios.CS8 | termios.CREAD | termios.CLOCAL
        t[4] = t[5] = termios.B115200
        termios.tcsetattr(fd, termios.TCSANOW, t)
        termios.tcflush(fd, termios.TCIOFLUSH)
        end = time.time() + budget

        def cmd(c, wait=1.0):
            os.write(fd, (c + "\r").encode())
            buf, stop = b"", min(end, time.time() + wait)
            while time.time() < stop:
                try:
                    chunk = os.read(fd, 512)
                except BlockingIOError:
                    chunk = b""
                if chunk:
                    buf += chunk
                    if re.search(rb"\r\n(OK|ERROR)\r\n$", buf):
                        break
                else:
                    time.sleep(0.03)
            text = buf.decode("ascii", "replace")
            if not re.search(r"(^|\n)OK\s*$", text.replace("\r", "")):
                return None
            lines = [l.strip() for l in text.replace("\r", "\n").split("\n")]
            return " | ".join(l for l in lines if l and l not in ("OK", c))
        if cmd("ATE0") is None:
            return {"error": "no reply to AT commands"}
        for c in ("ATI3", "AT+GMM"):
            if time.time() >= end:
                break
            r = cmd(c)
            if r:
                out[c] = r[:200]
    except OSError as e:
        out["error"] = str(e)
    finally:
        os.close(fd)
    return out


def _clean_at(r):
    return re.sub(r"^\+\w+:\s*", "", r or "").strip()


_MODEL_CACHE = {}


def _first_modem_port():
    """The port dreamdial-core's auto-detection would pick (first ttyACM*, then ttyUSB*)."""
    for pat in (r"ttyACM\d+", r"ttyUSB\d+"):
        try:
            names = sorted((n for n in os.listdir("/sys/class/tty") if re.fullmatch(pat, n)),
                           key=lambda n: int(re.sub(r"\D", "", n)))
        except OSError:
            return None
        if names:
            return "/dev/" + names[0]
    return None


def modem_model(ctrl):
    """The modem in plain words, with its chip when it told us (asked once, only while stopped)."""
    s = ctrl.settings
    if s["modem"] == "ata":
        return "%s phone adapter (softmodem)" % (s.get("ata_model") or "SIP")
    if s["modem"] == "softv90" or (s["modem"] == "auto" and ctrl.uses_softmodem()):
        return "Apple USB Modem (softmodem)"
    port = s["device"] or _first_modem_port()
    if not port:
        return "No modem found"
    name = ""
    usb = _usb_parent(os.path.join("/sys/class/tty", os.path.basename(port), "device"))
    if usb:
        name = " ".join(x for x in (_sysfs(os.path.join(usb, "manufacturer")),
                                    _sysfs(os.path.join(usb, "product"))) if x)
    if port not in _MODEL_CACHE and not ctrl.running() and os.name != "nt":
        ident = _at_identify(port, budget=3.0)
        chip = _clean_at(ident.get("ATI3") or ident.get("AT+GMM")) if "error" not in ident else ""
        _MODEL_CACHE[port] = chip
    chip = _MODEL_CACHE.get(port, "")
    if chip:
        chip = chip.split("-")[0] if re.match(r"[A-Z]{1,4}\d", chip) else chip   # CX93001-EIS_V0.2002-V92 -> CX93001
    text = name or "Modem"
    if chip and chip.lower() not in text.lower():
        text += " (%s)" % chip
    return "%s on %s" % (text, port)


def open_folder(path):
    os.makedirs(path, exist_ok=True)
    opener = shutil.which("xdg-open")
    if opener:
        subprocess.Popen([opener, path], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                         start_new_session=True)
    return bool(opener)


def own_dcnow_id():
    """Same ID dreamdial_engine.py / DreamPi report by default: from this PC's MAC."""
    return id_from_mac(uuid.getnode())


def apple_modem_present():
    """Apple USB Modem (the softmodem's line interface) plugged in? Linux sysfs; elsewhere no."""
    base = "/sys/bus/usb/devices"
    try:
        names = os.listdir(base)
    except OSError:
        return False
    for name in names:
        try:
            with open(os.path.join(base, name, "idVendor")) as f, open(os.path.join(base, name, "idProduct")) as g:
                if (f.read().strip(), g.read().strip()) == APPLE_MODEM:
                    return True
        except OSError:
            continue
    return False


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
    fd = os.open(CONFIG_FILE, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)   # holds the adapter password
    os.fchmod(fd, 0o600)
    with os.fdopen(fd, "w") as f:
        json.dump(s, f, indent=2)


def public_settings(s):
    out = {k: v for k, v in s.items() if k not in SECRET_SETTINGS}
    out["ata_has_pass"] = bool(s.get("ata_pass"))
    return out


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


_CACHE = {}
_FAILED = {}             # key -> (time, error) of the last failed fetch
_CACHE_LOCK = threading.Lock()
RETRY_AFTER_FAIL = 60    # seconds: when a site is down, don't make every refresh wait for its timeout


def cached(key, ttl, fetch):
    """fetch() at most once per ttl seconds; a failed fetch falls back to the last good value,
    and isn't tried again for RETRY_AFTER_FAIL seconds."""
    with _CACHE_LOCK:
        hit = _CACHE.get(key)
        if hit and time.time() - hit[0] < ttl:
            return hit[1]
        failed = _FAILED.get(key)
    if failed and time.time() - failed[0] < RETRY_AFTER_FAIL:
        if hit:
            return hit[1]
        raise failed[1]
    try:
        val = fetch()
    except Exception as e:
        with _CACHE_LOCK:
            _FAILED[key] = (time.time(), e)
        if hit:
            return hit[1]
        raise
    with _CACHE_LOCK:
        _FAILED.pop(key, None)
    with _CACHE_LOCK:
        _CACHE[key] = (time.time(), val)
    return val


def http_text(url, timeout=8):
    req = urllib.request.Request(url, headers={"User-Agent": UA})
    return urllib.request.urlopen(req, timeout=timeout).read().decode("utf-8", "replace")


def dcnow_online_json(fresh=False):
    get = lambda: json.loads(http_text(DCNOW_JSON)).get("users", [])
    return get() if fresh else cached("dcnow_json", 50, get)


def dcnow_page():
    return cached("dcnow_page", 50, lambda: http_text(DCNOW_LIST))


HISTORY_FILE = os.path.join(CONFIG_DIR, "popularity.json")
_HISTORY = {"saved": 0.0}


def load_history():
    try:
        with open(HISTORY_FILE, encoding="utf-8") as f:
            return json.load(f)
    except (OSError, ValueError):
        return {}


def games_list():
    """Our games list with popularity from Dreamcast Now (if reachable)."""
    data = GAMES.load_games(os.path.join(CONFIG_DIR, "games.json"), os.path.join(HERE, "games.json"))
    hist = load_history()
    try:
        page = dcnow_page()
        try:
            online = dcnow_online_json()
        except Exception:
            online = []
        offline = GAMES.page_players(page)
        now = datetime.datetime.now()
        hist = GAMES.record_history(hist, online, offline, now)
        if time.time() - _HISTORY["saved"] > 600:      # write at most every 10 minutes
            try:
                os.makedirs(CONFIG_DIR, exist_ok=True)
                tmp = HISTORY_FILE + ".tmp"
                with open(tmp, "w", encoding="utf-8") as f:
                    json.dump(hist, f)
                os.replace(tmp, HISTORY_FILE)
                _HISTORY["saved"] = time.time()
            except OSError:
                pass
        pop = GAMES.popularity(online, offline, hist, now.date())
        rows = GAMES.games_with_popularity(data["games"], pop, GAMES.dcnow_names(page))
        live = True
    except Exception:
        rows = GAMES.games_with_popularity(data["games"], {})
        live = False
    return {"updated": data["updated"], "games": rows, "popularity": live,
            "tracking_since": hist.get("since", "")}


def events_list(start=None, end=None):
    """Online events from the Dreamcast Live calendar between start and end
    (ISO dates; default: the next three weeks), with the game each is about."""
    ics = cached("events_ics", 3600, lambda: http_text(GAMES.EVENTS_ICS, timeout=10))
    now = datetime.datetime.now(datetime.timezone.utc)

    def when(v, default):
        try:
            d = datetime.datetime.fromisoformat(v.replace("Z", "+00:00"))
            return d if d.tzinfo else d.replace(tzinfo=datetime.timezone.utc)
        except (AttributeError, ValueError):
            return default
    a = when(start, now - datetime.timedelta(hours=4))
    b = when(end, now + datetime.timedelta(days=21))
    b = min(b, a + datetime.timedelta(days=62))
    evs = GAMES.parse_events(ics, a, b)
    games = GAMES.load_games(os.path.join(CONFIG_DIR, "games.json"), os.path.join(HERE, "games.json"))["games"]
    for e in evs:
        e["game"] = GAMES.event_game(e["title"], games, e["about"])
    return {"events": evs, "source": "Dreamcast Live calendar"}


def sylverant_status():
    """{'total': n, 'ships': [(name, hunters, teams)], 'login': n} from Sylverant's status page."""
    req = urllib.request.Request(SYLVERANT_STATUS, headers={"User-Agent": UA})
    page = urllib.request.urlopen(req, timeout=8).read().decode("utf-8", "replace")
    text = re.sub(r"\s+", " ", html.unescape(re.sub(r"<[^>]+>", " ", re.sub(r"<script.*?</script>", "", page, flags=re.S))))
    ships = [(m.group(1), int(m.group(2)), int(m.group(3))) for m in
             re.finditer(r"([A-Z][A-Za-z]+) (\d+) hunters? online (\d+) teams? active", text)]
    total = re.search(r"Total Hunters Online: (\d+)", text)
    return {"total": int(total.group(1)) if total else sum(h for _, h, _ in ships), "ships": ships}


def dcnow_players():
    """{'online': [...], 'offline': [...]}: online players from the Dreamcast Now JSON
    feed (with their current game), offline ones from the public page. Each player
    carries what a player card needs: flag, level (+ rank 1..7), recent games and the
    days this PC saw them play (from our own popularity history)."""
    page = dcnow_page()
    absurl = lambda u: ("https:" + u if u.startswith("//") else urllib.parse.urljoin(DCNOW_LIST, u)) if u else ""
    cover = lambda gid: GAMES.COVER_URL % gid

    def finish(p):
        p["avatar"] = absurl(p.get("avatar") or "")
        p["rank"] = GAMES.level_rank(p.get("level"))
        p["recent"] = [dict(r, cover=cover(r["id"])) for r in p.get("recent", [])][:6]
        p["cover"] = p["recent"][0]["cover"] if p["recent"] else ""
        return p

    online = []
    try:
        for u in dcnow_online_json():
            recent = [{"id": u["current_game"], "name": u.get("current_game_display") or ""}] if u.get("current_game") else []
            for g in u.get("recent_games") or []:
                if isinstance(g, dict) and g.get("id") and g["id"] not in [r["id"] for r in recent]:
                    recent.append({"id": g["id"], "name": g.get("description") or ""})
            online.append(finish({
                "name": u.get("username", ""), "flag": GAMES.flag_emoji(u.get("flag")), "level": u.get("level") or "",
                "activity": ("Playing " + u["current_game_display"]) if u.get("current_game_display") else "Online",
                "game": u.get("current_game_display") or "", "avatar": u.get("avatar") or "", "recent": recent}))
    except Exception:
        online = [finish(p) for p in GAMES.page_cards(page, "online")]
    offline = [finish(p) for p in GAMES.page_cards(page, "offline")[:150]]
    hist = load_history()
    act = GAMES.player_activity(hist)
    for p in online + offline:
        a = act.get(p["name"].lower())
        if a:
            p["days"], p["games_days"] = a["days"], a["games"]
    return {"online": online, "offline": offline, "tracking_since": hist.get("since", "")}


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
                "--latency-msec=100", "--client-name=DreamDial", "--stream-name=Modem handshake"]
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


PLAYTIME_FILE = os.path.join(CONFIG_DIR, "playtime.json")


class PlayLog:
    """Your own play sessions (one per call, split when the game changes), kept in
    playtime.json. The open session is saved every tick so a crash loses little."""

    def __init__(self, path=PLAYTIME_FILE):
        self.path, self.lock, self.cur = path, threading.Lock(), None
        try:
            with open(path, encoding="utf-8") as f:
                self.sessions = json.load(f).get("sessions", [])
        except (OSError, ValueError, AttributeError):
            self.sessions = []

    def _save(self):
        try:
            os.makedirs(os.path.dirname(self.path), exist_ok=True)
            tmp = self.path + ".tmp"
            with open(tmp, "w", encoding="utf-8") as f:
                json.dump({"sessions": self.sessions}, f)
            os.replace(tmp, self.path)
        except OSError:
            pass

    def start(self, speed=""):
        with self.lock:
            now = int(time.time())
            if self.cur:                     # already counting this call
                return
            self.cur = {"start": now, "end": now, "game": "", "gid": "", "speed": speed or "", "how": ""}
            self.sessions.append(self.cur)

    def game(self, name, gid=""):
        """The game being played; a different game than before starts a new session."""
        with self.lock:
            c = self.cur
            if not c or not name:
                return
            if c["game"] and c["game"] != name:
                c["end"] = int(time.time())
                self.cur = c = dict(c, start=c["end"], game="", gid="", how="")
                self.sessions.append(c)
            c["game"] = name
            if gid:
                c["gid"] = gid
            self._save()

    def tick(self, speed=""):
        with self.lock:
            if self.cur:
                self.cur["end"] = int(time.time())
                if speed and not self.cur["speed"]:
                    self.cur["speed"] = speed
                self._save()

    def stop(self, how):
        with self.lock:
            if not self.cur:
                return
            self.cur["end"], self.cur["how"] = int(time.time()), how
            if self.cur["end"] - self.cur["start"] < 30:     # never really played
                self.sessions.remove(self.cur)
            self.cur = None
            self._save()

    def summary(self):
        with self.lock:
            if self.cur:
                self.cur["end"] = int(time.time())
            return GAMES.playtime_summary([dict(s) for s in self.sessions])


class Controller:
    def __init__(self):
        self.play = PlayLog()
        self.lock = threading.Lock()
        self.settings = load_settings()
        self.id = dcnow_id(self.settings)
        self.proc = None
        self.state = "stopped"
        self.detail = ""
        self.last_drop = ""         # "Call dropped: ..." shown while waiting for the next call
        self.stop_asked = False     # the user pressed Stop (else an error stays on the LCD)
        self.info = {"logfile": self.log_file()}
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
            pso = "Phantasy Star Online" in game
            if pso:
                self.game_cover = urllib.parse.urljoin(DCNOW_LIST, "/static/img/games/covers/US/PSO.jpg")
            self.set_info("game", game)
            self.play.game(game, "PSO" if pso else "")

    def _dcnow_watch(self):
        """While connected, ask Dreamcast Now what we're playing; remember which
        server address that game used, so next time it's recognised instantly."""
        while True:
            time.sleep(30)
            self.play.tick(self.info.get("speed", ""))
            if self.state != "connected" or not self.settings.get("dcnow"):
                continue
            try:
                me = next((u for u in dcnow_online_json(fresh=True)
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
            # Dreamcast Now's name wins for the log: it comes with the game's ID
            self.play.game(self.info.get("game") or game, me.get("current_game") or "")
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
                "info": self.info, "settings": public_settings(self.settings), "id": self.id, "own_id": self.id == own_dcnow_id(),
                "connected_for": self._connected_for(), "log": self.log[-400:],
                "running": self.running(), "legacy_available": legacy_available()}

    def _connected_for(self):
        return int(time.time() - self.connected_since) if self.connected_since else None

    def emit(self, event):
        for q in list(self.clients):
            q.put(event)

    def set_state(self, state, detail=""):
        if state == "stopped" and self.state == "error" and not self.stop_asked:
            # The engine cleans up and reports "stopped" right after an error; keep the error on
            # the LCD so it doesn't vanish in a fraction of a second.
            state, detail = "error", self.detail
        if state == "error" and detail and (state, detail) != (self.state, self.detail):
            self.add_log("%s ERROR   %s\n" % (time.strftime("%H:%M:%S"), detail))   # LCD text, kept in red
        if state == "dropped":
            self.last_drop = detail
        elif state in ("answering", "connected", "stopped"):
            self.last_drop = ""
        if state == "answering" and self.info.get("speed"):
            self.set_info("speed", "")    # a new call: don't show (or record) the last call's speed
        elif state == "listening" and not detail and self.last_drop:
            detail = self.last_drop + " Connect again from the Dreamcast."
        self.state, self.detail = state, detail
        if state == "connected":
            self.connected_since = time.time()
            self.play.start(self.info.get("speed", ""))
            threading.Thread(target=self._push_profile, daemon=True).start()
        elif state in ("listening", "stopped", "ended", "dropped", "error"):
            self.connected_since = None
            self.play.stop("dropped" if state in ("dropped", "error") else "ended")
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
                        "state": "Dial-up via DreamDial",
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
    def ata_on_core(self):
        """Phone adapter calls in the C engine (no password). Test switch until the Dreamcast
        has been through it: DREAMDIAL_ATA_ENGINE=c."""
        return self.settings["modem"] == "ata" and os.environ.get("DREAMDIAL_ATA_ENGINE", "").lower() == "c"

    def uses_softmodem(self):
        """Same choice as dreamdial_engine.py's --modem auto: the softmodem when the Apple
        USB Modem is plugged in (and no voice modem port was picked by hand)."""
        s = self.settings
        if s["modem"] in ("softv90", "ata"):
            return True
        return s["modem"] == "auto" and not s["device"] and os.path.exists(PPPBRIDGE) and apple_modem_present()

    def log_file(self):
        if not self.uses_softmodem() or self.ata_on_core():
            state = os.environ.get("XDG_STATE_HOME") or os.path.expanduser("~/.local/state")
            return os.path.join(state, "dreamdial", "dreamdial-core.log")
        return "/tmp/dreamdial.log"

    def core_args(self, exe):
        """The C engine takes the same options (and prints the same @@ lines) as the Python one."""
        s = self.settings
        args = [exe, "--gui"]
        if not s["dcnow"]:
            args.append("--no-dcnow")
        elif self.id != own_dcnow_id():
            args += ["--dcnow-id", self.id]
        if not s["fixes"]:
            args += ["--no-fixes", "--no-redirects"]
        if not s["low_lag"]:                      # download shaper off: the full line for downloads
            args += ["--shape", "0"]
        if s["port_forwarding"]:
            args.append("--port-forwarding")
        if s["pap"]:
            args.append("--pap")
        if s["verbose"]:
            args.append("-v")
        if s["modem"] == "ata":                    # the adapter plays the dial tone and hears the number
            args += ["--modem", "ata", "--ata-host", s["ata_host"]]
            if s["ata_down_max"]:
                args += ["--down-max", str(s["ata_down_max"])]
            if self.speaker.is_alive():           # always fed: the sound button mutes/unmutes live
                args += ["--listen", HANDSHAKE_FIFO]
                if s["listen_always"]:
                    args.append("--listen-always")
            if s["record_calls"]:
                args.append("--record-calls")
            if os.path.isdir(os.path.dirname(PPPBRIDGE)):     # a source checkout: captures/ like the Python path
                args += ["--captures-dir", os.path.normpath(os.path.join(HERE, "..", "captures"))]
            # test switch like DREAMDIAL_ATA_ENGINE: extra engine options for experiments,
            # e.g. DREAMDIAL_CORE_EXTRA="--info1-add-pwr-red 7"
            args += shlex.split(os.environ.get("DREAMDIAL_CORE_EXTRA", ""))
        else:
            if s["data_only"]:
                args.append("--data-only")
            if s["dial_tone"] in DIAL_TONE_REGIONS:
                args += ["--dial-tone", s["dial_tone"]]
            if s["device"]:
                args += ["--device", s["device"]]
        VMU_STORE.ensure()
        args += ["--vmu-dir", VMU_STORE.path]
        return args

    def backend_args(self):
        s = self.settings
        args = [sys.executable, "-u", "-I", BACKEND, "--gui"]
        if not s["dcnow"]:
            args.append("--no-dcnow")
        elif self.id != own_dcnow_id():
            args += ["--dcnow-id", self.id]
        if not s["fixes"]:                        # one switch for all of DreamPi's game patches
            args += ["--no-fixes", "--no-redirects"]
        if not s["low_lag"]:                      # download shaper off: the full line for downloads
            args += ["--shape", "0"]
        if s["port_forwarding"]:
            args.append("--port-forwarding")
        if s["pap"]:
            args.append("--pap")
        if s["verbose"]:
            args.append("-v")
        if s["modem"] in ("at", "softv90", "ata"):
            args += ["--modem", s["modem"]]
        if s["modem"] == "ata":
            args += ["--ata-host", s["ata_host"]]
            if s["ata_down_max"]:
                args += ["--down-max", str(s["ata_down_max"])]
        if self.speaker.is_alive():               # always fed: the sound button mutes/unmutes live
            args += ["--listen", HANDSHAKE_FIFO]
            if s["listen_always"]:
                args.append("--listen-always")
        if s["record_calls"]:
            args.append("--record-calls")
        if s["data_only"] and s["modem"] not in ("softv90", "ata"):
            args.append("--data-only")
        if s["dial_tone"] in DIAL_TONE_REGIONS:
            args += ["--dial-tone", s["dial_tone"]]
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
            if not self.uses_softmodem():
                return self._start_core()
            if self.settings["modem"] == "ata" and not self.settings["ata_host"]:
                self.set_state("error", "Set up the phone adapter first (Settings › Phone adapter)")
                return None
            if self.ata_on_core():
                return self._start_core()
            args = self.backend_args()
            if os.geteuid() == 0:
                cmd, mode = args, "root"
            elif password is not None:
                cmd, mode = ["sudo", "-S", "-k", "-p", ""] + args, "sudo"
            elif shutil.which("pkexec"):
                cmd, mode = ["pkexec"] + args, "pkexec"
            else:
                return "need_password"
            self._reset_for_start()
            self.add_log("$ starting the softmodem engine as root (%s)\n" % mode)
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

    def _reset_for_start(self):
        self.info = {"logfile": self.log_file()}
        self.saw_status = False
        self.stop_asked = False
        self.emit({"type": "info_reset"})
        self.set_info("logfile", self.info["logfile"])

    def _start_core(self):
        """Hardware modem (or the phone adapter, ata_on_core): the C engine, run as you (no password)."""
        exe = next((p for p in CORE_CANDIDATES if os.access(p, os.X_OK)), None)
        self._reset_for_start()
        if not exe:
            self.add_log("The C engine isn't built yet: run  make -C dreamdial-core  in the project folder.\n")
            self.set_state("error", "The engine is missing - see the log")
            return None
        self.add_log("$ starting the engine (%s)\n" % os.path.basename(exe))
        try:
            # own session: a signal to the GUI's process group (a kill, a closing terminal) must not cut the
            # engine off mid-call. It stops by itself when the GUI goes away (its stdin closes) and hangs up first.
            self.proc = subprocess.Popen(self.core_args(exe), stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                         stderr=subprocess.STDOUT, text=True, bufsize=1, start_new_session=True)
        except OSError as e:
            self.set_state("error", "Could not start: %s" % e)
            return None
        self.set_state("starting", "")
        threading.Thread(target=self._reader, args=(self.proc, "user"), daemon=True).start()
        return None

    def stop(self):
        if self.running():
            self.stop_asked = True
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
            self.set_state("error", "DreamDial's engine exited with an error - see the log")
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
                if isinstance(v, list):
                    v = [x.strip()[:64] for x in v if isinstance(x, str) and x.strip()][:500]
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
# Phone adapter (ATA): Settings › Phone adapter
# --------------------------------------------------------------------------- #

ATA_LOCK = threading.Lock()      # one change at a time


def ata_api(cmd, body):
    """POST /api/ata/<cmd>. Always returns a dict; problems come back as {"error": text}."""
    s = CTRL.settings
    host = str(body.get("host") or s["ata_host"]).strip()
    try:
        if cmd == "find":
            found = ATA.find([host] if body.get("host") else None,
                             user=s.get("ata_user") or "admin", password=s.get("ata_pass") or "admin")
            return {"found": found, "me": ATA.lan_ip(found[0]["host"]) if found else ATA.lan_ip()}
        if cmd == "save":                 # what the page picked (adapter, login, port, sound, speed)
            new = {k: body[k] for k in ("ata_host", "ata_model", "ata_profile", "ata_user", "ata_port", "ata_ports",
                                        "ata_gain", "ata_impedance", "ata_down_max", "modem") if k in body}
            if body.get("ata_pass") is not None:
                new["ata_pass"] = str(body["ata_pass"])
            if "ata_gain" in new and new["ata_gain"] not in ATA.GAINS:
                return {"error": "unknown volume"}
            if "ata_impedance" in new and new["ata_impedance"] not in ATA.IMPEDANCES:
                return {"error": "unknown line type"}
            okn = lambda v: isinstance(v, int) and not isinstance(v, bool) and 1 <= v <= ATA.MAX_PORTS
            if "ata_port" in new and not okn(new["ata_port"]):
                return {"error": "unknown phone port"}
            if "ata_ports" in new and new["ata_ports"] is not None and not okn(new["ata_ports"]):
                return {"error": "unknown number of phone ports"}
            CTRL.update_settings(new)
            return {"settings": public_settings(CTRL.settings)}
        if not host:
            return {"error": "No phone adapter set up yet."}
        me = ATA.lan_ip(host)
        if cmd == "steps":
            return {"steps": ATA.manual_steps(me, s["ata_gain"], s["ata_impedance"]), "me": me}
        if cmd == "report" and s["ata_profile"] != "spa":
            found = ATA.find([host], timeout=2)
            return {"host": host, "manual": True, "reachable": bool(found), "me": me}
        spa = ATA.Spa(host, s["ata_user"], s["ata_pass"] or "admin")
        if cmd == "report":
            r = spa.report(s["ata_port"], me, s["ata_gain"], s["ata_impedance"])
            r["me"] = me
            return r
        if cmd == "uptime":
            return {"uptime": spa.uptime()}
        if cmd in ("setup", "undo"):
            if CTRL.running():
                return {"error": "Press Stop first: changing the adapter would cut a call."}
            if not ATA_LOCK.acquire(blocking=False):
                return {"error": "Already changing the adapter, wait for it to finish."}
            try:
                if cmd == "setup":
                    return spa.setup(s["ata_port"], me, s["ata_gain"], s["ata_impedance"], ATA_BACKUP_DIR)
                return spa.undo(me, ATA_BACKUP_DIR)
            finally:
                ATA_LOCK.release()
        return {"error": "unknown request"}
    except ATA.AtaError as e:
        return {"error": str(e)}
    except (OSError, ValueError) as e:
        return {"error": "Can't reach the adapter at %s (%s)." % (host or "?", getattr(e, "reason", None) or e)}


# --------------------------------------------------------------------------- #
# HTTP server
# --------------------------------------------------------------------------- #

CTRL = Controller()
TOKEN = secrets.token_urlsafe(24)


class Handler(BaseHTTPRequestHandler):
    server_version = "dreamdial"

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
        if path == "/api/games":
            return self._send(200, games_list())
        if path == "/api/events":
            q = urllib.parse.parse_qs(urllib.parse.urlparse(self.path).query)
            try:
                return self._send(200, events_list((q.get("from") or [None])[0], (q.get("to") or [None])[0]))
            except Exception as e:
                return self._send(200, {"error": str(e), "events": []})
        if path == "/api/playtime":
            return self._send(200, CTRL.play.summary())
        if path == "/api/players":
            try:
                return self._send(200, dcnow_players())
            except Exception as e:
                return self._send(200, {"error": str(e)})
        if path == "/api/about":
            return self._send(200, about_info(CTRL))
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
        if path == "/api/relaunch":
            iface = body.get("interface")
            if iface not in ("modern", "legacy"):
                return self._send(200, {"error": "unknown interface"})
            if iface == "legacy" and not legacy_available():
                return self._send(200, {"error": "The legacy app isn't built yet (run: make -C legacy)."})
            CTRL.update_settings({"interface": iface})
            CTRL.last_client_seen = time.monotonic() + 30   # don't quit while the other window starts
            open_frontend(SERVER_PORT[0])
            return self._send(200, {"ok": True})
        if path == "/api/settings":
            CTRL.update_settings(body)
            return self._send(200, {"settings": public_settings(CTRL.settings)})
        if path.startswith("/api/ata/"):
            return self._send(200, ata_api(path[9:], body))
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
        if path == "/api/about/folder":
            where = {"logs": STATE_DIR, "config": CONFIG_DIR}.get(body.get("which"))
            if not where:
                return self._send(400, {"error": "unknown folder"})
            return self._send(200, {"ok": open_folder(where), "dir": where})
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
                                    "settings": public_settings(CTRL.settings)})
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


SERVER_PORT = [0]


def _runnable(path):
    return os.path.isfile(path) and os.access(path, os.X_OK)


def legacy_available():
    return _runnable(LEGACY_APP)


def web_window_available():
    """The plain window needs the system's WebKitGTK (it isn't bundled: too big and fragile)."""
    import ctypes.util
    return _runnable(WEB_APP) and any(ctypes.util.find_library(n) for n in ("webkit2gtk-4.1", "webkit2gtk-4.0"))


def _launch(cmd, env):
    # secrets go through the environment, not the command line (other users can read that in ps)
    proc = subprocess.Popen(cmd, env=dict(os.environ, **env), stdout=subprocess.DEVNULL,
                            stderr=subprocess.DEVNULL, start_new_session=True)
    threading.Thread(target=proc.wait, daemon=True).start()   # collect it when it closes
    return proc


def _icon():
    for name in ("logo.svg", "logo.png", "logo-dreamcast.svg"):
        f = os.path.join(HERE, name)
        if os.path.isfile(f):
            return f
    return None


def _desktop_quote(arg):
    """Quote an Exec argument the way the desktop entry spec wants (double quotes)."""
    return '"%s"' % re.sub(r'(["`$\\])', r'\\\1', arg)


def desktop_entry():
    """On Wayland a window can't set its own icon: the desktop finds it through a .desktop
    file named after the window's app ID ("dreamdial"). NoDisplay keeps it out of the app menu."""
    icon = _icon()
    if not icon:
        return
    apps = os.path.join(os.environ.get("XDG_DATA_HOME") or os.path.expanduser("~/.local/share"), "applications")
    path = os.path.join(apps, "dreamdial.desktop")
    text = ("[Desktop Entry]\nType=Application\nName=DreamDial\n"
            "Comment=Dreamcast dial-up from your PC\nIcon=%s\nExec=%s %s\n"
            "StartupWMClass=dreamdial\nNoDisplay=true\n") % (icon, sys.executable, _desktop_quote(os.path.abspath(__file__)))
    try:
        with open(path) as f:
            if f.read() == text:
                return
    except OSError:
        pass
    try:
        os.makedirs(apps, exist_ok=True)
        with open(path, "w") as f:
            f.write(text)
    except OSError:
        pass


def open_frontend(port):
    """Open the interface the user picked. Modern: a plain WebKitGTK window, else the legacy
    window, and a browser only as the last resort. Legacy: the native C window."""
    url = "http://127.0.0.1:%d/?t=%s" % (port, TOKEN)
    icon = _icon()
    desktop_entry()
    legacy = lambda: _launch([LEGACY_APP, "--port", str(port)] + (["--icon", icon] if icon else []),
                             {"DREAMDIAL_TOKEN": TOKEN})
    if CTRL.settings.get("interface") == "legacy" and legacy_available():
        legacy()
        return
    if web_window_available():
        proc = _launch([WEB_APP] + (["--icon", icon] if icon else []), {"DREAMDIAL_URL": url})

        def fallback():                    # exit code 3 = WebKitGTK couldn't be loaded after all
            try:
                if proc.wait(timeout=5) == 3:
                    legacy() if legacy_available() else open_window(url)
            except subprocess.TimeoutExpired:
                pass
        threading.Thread(target=fallback, daemon=True).start()
        return
    if legacy_available():
        legacy()
        return
    open_window(url)


WINDOW_PROFILE = os.path.join(CONFIG_DIR, "window")


def window_profile():
    """A browser profile only for DreamDial's window, so it never shows the browser's own
    bits: no save-password bubble, translate bar, first-run pages or extensions."""
    prefs = os.path.join(WINDOW_PROFILE, "Default", "Preferences")
    if not os.path.isfile(prefs):
        try:
            os.makedirs(os.path.dirname(prefs), exist_ok=True)
            with open(prefs, "w") as f:
                json.dump({"credentials_enable_service": False, "credentials_enable_autosignin": False,
                           "profile": {"password_manager_enabled": False},
                           "autofill": {"profile_enabled": False, "credit_card_enabled": False},
                           "translate": {"enabled": False}, "browser": {"check_default_browser": False},
                           "search": {"suggest_enabled": False}}, f)
        except OSError:
            pass
    return WINDOW_PROFILE


def open_window(url):
    """App-style window if a Chromium-family browser is installed, else a tab."""
    for b in ("chromium", "google-chrome-stable", "google-chrome", "brave", "brave-browser",
              "microsoft-edge-stable", "vivaldi-stable"):
        exe = shutil.which(b)
        if exe:
            subprocess.Popen([exe, "--app=" + url, "--new-window", "--window-size=960,640",
                              "--user-data-dir=" + window_profile(), "--no-first-run",
                              "--no-default-browser-check", "--disable-extensions", "--disable-sync",
                              "--disable-features=Translate,PasswordManagerOnboarding,MediaRouter"],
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
    SERVER_PORT[0] = srv.server_address[1]
    threading.Thread(target=srv.serve_forever, daemon=True).start()
    print("DreamDial UI: %s" % url)
    print("(closing the window stops DreamDial; Ctrl+C here does too)")
    if "--no-browser" not in sys.argv:
        open_frontend(SERVER_PORT[0])
    CTRL.last_client_seen = time.monotonic() + 30   # give the browser time to start

    def polite_exit(sig, frame):                    # logout / kill: stop the engine (it hangs up) like Ctrl+C
        raise KeyboardInterrupt
    for sig in (signal.SIGTERM, getattr(signal, "SIGHUP", None)):
        if sig is not None:
            signal.signal(sig, polite_exit)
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
        print("Stopping DreamDial…")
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
<title>DreamDial</title>
<link rel="icon" href="/logo?t=__TOKEN__">
<style>
:root{
  --plastic:#e9e7e1; --plastic2:#f6f5f1; --edge:#cfccc3; --shadow:0 1px 0 #fff inset,0 2px 6px rgba(60,50,30,.12);
  --ink:#2a2a2c; --muted:#7a776f; --orange:#f0661c; --orange2:#ff8a3d; --blue:#2f6fd0;
  --lcd:#a9c1a5; --lcd2:#93ad8f; --lcdink:#1e2b1f; --green:#2e9d4f; --red:#d23b3b; --yellow:#c99a06;
}
*{box-sizing:border-box}
html,body{margin:0;height:100%;overflow:hidden;color:var(--ink);background:linear-gradient(#efeee9,#dddbd4) fixed;
  font:13px/1.4 system-ui,-apple-system,"Segoe UI",Roboto,"Noto Sans",sans-serif}
.wrap{height:100vh;display:flex;flex-direction:column;gap:10px;padding:10px 12px 12px;max-width:1200px;margin:0 auto;min-width:0;overflow-x:clip}
header{display:flex;align-items:center;gap:10px;flex:none}
.logo{width:28px;height:28px;filter:drop-shadow(0 1px 1px rgba(0,0,0,.15))}
#userlogo{width:34px;height:34px;margin:-3px 0}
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
.main{display:grid;grid-template-columns:minmax(0,1.4fr) minmax(0,1fr);gap:10px;height:100%}
.main>.panel{display:flex;flex-direction:column;min-height:0;min-width:0}
.screen{background:#14161b;border-radius:10px;border:4px solid #2b2c30;box-shadow:inset 0 0 0 1px #000,0 1px 0 #fff;
  flex:1;min-height:0;overflow:auto;padding:8px 10px;font:12px/1.5 ui-monospace,"DejaVu Sans Mono",monospace;color:#cfd6e2;white-space:pre-wrap;overflow-wrap:anywhere}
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
select{-webkit-appearance:none;appearance:none;background-image:url("data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='10' height='6'%3E%3Cpath d='M0 0h10L5 6z' fill='%23555'/%3E%3C/svg%3E");background-repeat:no-repeat;background-position:right 12px center;padding-right:30px!important;cursor:pointer}
input[type=text],input[type=email],input[type=password],select{width:100%;background-color:#fff;border:1px solid var(--edge);border-radius:10px;padding:9px 11px;font:inherit;color:var(--ink);outline:none}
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
.abrow{display:grid;grid-template-columns:110px minmax(0,1fr);gap:4px 10px;font-size:13px}
.abrow dt{color:var(--muted)}.abrow dd{margin:0;overflow-wrap:anywhere}
.abhead{display:flex;align-items:center;gap:12px;margin-bottom:8px}.abhead img{width:48px;height:48px;object-fit:contain}
.abhead .t{font-size:20px;font-weight:750}.abhead .v{font-size:12px;color:var(--muted)}
.abcred{margin:0;padding-left:18px;font-size:13px;line-height:1.55}.abcred span{color:var(--muted)}
.abbtns{display:flex;gap:8px;flex-wrap:wrap;margin-top:10px}
.spage{display:none}.spage.on{display:grid}.sgrid .wide{grid-column:1/-1}
.tg.sub{padding-left:16px}.tg.off{opacity:.5}
.snd{flex:none;align-self:center;width:42px;height:38px;border:1px solid var(--edge);border-radius:10px;background:var(--plastic);color:var(--ink);cursor:pointer;
  display:grid;place-items:center;box-shadow:0 2px 0 var(--edge)}
.snd:hover{background:#fff}.snd svg{width:20px;height:20px}.snd .x{display:none}.snd.mute .w{display:none}.snd.mute .x{display:inline}
.snd.mute{color:var(--muted)}
.modal{position:fixed;inset:0;background:rgba(40,35,25,.45);display:none;place-items:center;backdrop-filter:blur(2px)}
.modal.on{display:grid}.modal{z-index:50}.modal .panel{width:min(420px,92vw)}
@media (max-width:760px){.main,.sgrid{grid-template-columns:minmax(0,1fr)}}
/* Player cards */
.p{cursor:pointer;transition:border-color .15s}.p:hover{border-color:var(--orange2)}
.p .nr{display:flex;align-items:center;gap:5px;min-width:0}.p .nr .n{min-width:0}
.p .fl{flex:none;font-size:12px}.p .st{flex:none;color:#e5a400;font-size:12px}
.p .lv{flex:none;font-size:9.5px;font-weight:750;letter-spacing:.6px;text-transform:uppercase;color:var(--orange);opacity:.85}
.p.fr{background:color-mix(in srgb,#f5b301 8%,var(--cellbg,#fff))}
.modal .panel.pm{width:min(540px,94vw);position:relative;padding:0;max-height:90vh;overflow:auto}
.pmh{display:flex;gap:16px;align-items:center;padding:18px 18px 16px;border-bottom:1px solid var(--edge);
  background:linear-gradient(135deg,color-mix(in srgb,var(--orange) 20%,transparent),transparent 70%)}
.pmh .bav{width:104px;height:104px;border-radius:18px;object-fit:cover;flex:none;border:3px solid var(--plastic2,#fff);box-shadow:0 4px 12px rgba(0,0,0,.25);background:var(--plastic)}
.pmh h3{margin:0 26px 0 0;font-size:21px;display:flex;align-items:center;gap:8px;flex-wrap:wrap}
.pmh h3 .you{font-size:10.5px;letter-spacing:.8px;text-transform:uppercase;background:var(--orange);color:#fff;border-radius:999px;padding:2px 8px}
.lvl{display:flex;align-items:center;gap:9px;margin-top:6px;flex-wrap:wrap}
.lvl b{font-size:11.5px;letter-spacing:1.1px;text-transform:uppercase;color:var(--orange)}
.pips{display:flex;gap:3px}.pips i{width:16px;height:7px;border-radius:4px;background:color-mix(in srgb,var(--ink) 14%,transparent)}
.pips i.f{background:linear-gradient(90deg,var(--orange),var(--orange2))}
.lvl .nx{font-size:11px;color:var(--muted)}
.pst{margin-top:9px;font-size:13px;display:flex;align-items:center;gap:7px}
.pst .dot{width:9px;height:9px;border-radius:50%;background:#b9b6ad;flex:none}.pst .dot.on{background:var(--green);box-shadow:0 0 0 3px color-mix(in srgb,var(--green) 25%,transparent)}
.pact{margin-top:11px}.pact .btn{padding:5px 12px;font-size:12.5px}.pact .btn.fr{color:#b07d00;border-color:#e5b400}
.pmb{padding:14px 18px 18px}
.psec{font-size:11px;letter-spacing:1.2px;text-transform:uppercase;color:var(--muted);font-weight:750;margin:2px 0 8px;display:flex;justify-content:space-between;gap:8px}
.psec span{text-transform:none;letter-spacing:0;font-weight:500}
.prec{display:grid;grid-template-columns:repeat(6,minmax(0,1fr));gap:9px;margin-bottom:16px}
.prec>div{cursor:pointer;min-width:0}.prec>div:hover .cov{box-shadow:0 0 0 2px var(--orange2)}
.prec .cov{position:relative;aspect-ratio:1;border-radius:10px;overflow:hidden;border:1px solid var(--edge);background:var(--plastic)}
.prec .cov img{position:absolute;inset:0;width:100%;height:100%;object-fit:cover;z-index:1}.prec .ph{font-size:9.5px;padding:4px}
.prec .nm{font-size:11px;line-height:1.2;margin-top:4px;display:-webkit-box;-webkit-line-clamp:2;-webkit-box-orient:vertical;overflow:hidden}
.prec .now{position:absolute;z-index:2;left:4px;top:4px;background:var(--green);color:#fff;font-size:9px;font-weight:800;border-radius:999px;padding:1px 6px}
.strip{display:grid;grid-template-columns:repeat(30,minmax(0,1fr));gap:3px}
.strip i{aspect-ratio:1;border-radius:3px;background:color-mix(in srgb,var(--ink) 9%,transparent)}
.strip i.on{background:var(--green)}.strip i.na{background:none;outline:1px dashed color-mix(in srgb,var(--ink) 18%,transparent);outline-offset:-1px}
.strip i.td{box-shadow:0 0 0 1.5px var(--orange)}
.pnote{font-size:12.5px;margin-top:8px}.pnote b{color:var(--ink)}.pnote .m{color:var(--muted)}
.gpl{display:flex;flex-wrap:wrap;gap:6px;margin-top:12px}
.gpl div{display:flex;align-items:center;gap:6px;border:1px solid var(--edge);background:var(--plastic);border-radius:999px;padding:2px 10px 2px 2px;font-size:12px;cursor:pointer}
.gpl div:hover{border-color:var(--orange2)}.gpl img{width:22px;height:22px;border-radius:50%;object-fit:cover;background:var(--edge)}
.gpl .on{width:7px;height:7px;border-radius:50%;background:var(--green)}
body[data-theme=classic] .pmh .bav,body[data-theme=classic] .prec .cov{border-radius:2px}
/* My play */
#gp-me.on{display:grid;grid-template-columns:262px minmax(0,1fr);gap:10px}
.mel{overflow:auto;min-height:0}.mer{min-height:0;display:flex;flex-direction:column}
.mel .p{margin-bottom:5px}
.mecard{display:flex;gap:11px;align-items:center;padding:2px 0 12px;cursor:pointer}
.mecard img{width:56px;height:56px;border-radius:12px;object-fit:cover;background:var(--plastic);flex:none}
.mecard .n{font-weight:750;font-size:14.5px;white-space:nowrap;overflow:hidden;text-overflow:ellipsis}.mecard .pips i{width:11px;height:5px}
.mecard .lv{font-size:10.5px;letter-spacing:.8px;text-transform:uppercase;color:var(--orange);font-weight:750}
.melcd{display:block;padding:7px 12px}
.melcd .big{display:flex;justify-content:space-between;align-items:baseline;border-bottom:1px dashed currentColor;padding-bottom:3px;margin-bottom:3px}
.melcd .big span{font-size:9.5px;letter-spacing:1.5px;font-weight:700;opacity:.8}.melcd .big b{font-size:19px;font-weight:800;letter-spacing:1px}
.melcd .lr{display:flex;justify-content:space-between;gap:8px;font-size:10.5px;font-weight:700;letter-spacing:.3px;line-height:1.4;text-transform:uppercase}
.melcd .lr span{opacity:.75}
.merh{display:flex;align-items:center;gap:6px;margin-bottom:8px;flex:none}.merh b{font-size:14px;min-width:120px;text-align:center}
.merh .seg{margin-left:auto}
#mebody{flex:1;min-height:0;display:flex;flex-direction:column}
.mcal{display:grid;grid-template-columns:repeat(7,minmax(0,1fr));gap:4px;flex:none}
.mcal .hd{font-size:9.5px;color:var(--muted);font-weight:700;text-align:center}
.mcal .d{height:52px;border:1px solid var(--edge);border-radius:7px;background:var(--cellbg,#fff);position:relative;padding:3px 5px;font-size:11px;font-weight:700;cursor:pointer}
.mcal .d.o{opacity:.4}.mcal .d.pl{background:color-mix(in srgb,var(--orange) 7%,var(--cellbg,#fff));border-color:color-mix(in srgb,var(--orange) 40%,var(--edge))}
.mcal .d.td{box-shadow:inset 0 0 0 2px var(--ink)}.mcal .d.sel{box-shadow:0 0 0 2px var(--orange)}
.mcal .d small{position:absolute;right:5px;top:3px;font-size:10px;color:var(--orange);font-weight:750}
.mcal .d img{position:absolute;bottom:4px;width:20px;height:20px;border-radius:4px;object-fit:cover}
.meday{border-top:1px solid var(--edge);margin-top:8px;padding-top:4px;flex:1;min-height:0;overflow:auto}
.dh{display:flex;justify-content:space-between;font-weight:750;font-size:12px;margin:8px 0 3px}.dh span{color:var(--muted);font-weight:600}
.se,.axis{display:grid;grid-template-columns:32px minmax(0,1fr) 34% 54px;gap:10px;align-items:center}
.se{padding:3px 0}.se img{width:32px;height:32px;border-radius:6px;object-fit:cover;background:var(--plastic)}
.se .nm{font-weight:650;font-size:12.5px;white-space:nowrap;overflow:hidden;text-overflow:ellipsis}.se .sb{font-size:11px;color:var(--muted);font-weight:400}.se .dr{color:var(--red);font-weight:700}
.tl{position:relative;height:12px;border-radius:6px;background:repeating-linear-gradient(90deg,color-mix(in srgb,var(--ink) 9%,transparent) 0 1px,transparent 1px 25%),color-mix(in srgb,var(--ink) 4%,transparent)}
.tl i{position:absolute;top:2px;bottom:2px;border-radius:4px;background:var(--orange);min-width:3px}.tl i.x{background:var(--red)}.se .d{text-align:right;font-size:12.5px;font-weight:700}
.axis{font-size:9.5px;color:var(--muted)}.axis div{display:flex;justify-content:space-between}
.melist{display:grid;grid-template-columns:minmax(0,1fr) 196px;gap:14px;flex:1;min-height:0}.melist>div:first-child{overflow:auto;min-height:0}
.mmini{display:grid;grid-template-columns:repeat(7,1fr);gap:3px;text-align:center}
.mmini .hd{font-size:9.5px;color:var(--muted);font-weight:700}
.mmini i{font-style:normal;aspect-ratio:1;border-radius:6px;font-size:10.5px;display:grid;place-items:center;background:color-mix(in srgb,var(--ink) 4%,transparent);cursor:pointer}
.mmini i.o{opacity:.35}.mmini i.l1{background:#fbd9c4}.mmini i.l2{background:#f8b48a}.mmini i.l3{background:#f48a4c;color:#fff}.mmini i.l4{background:#e0560f;color:#fff;font-weight:700}
.mmini i.td{box-shadow:inset 0 0 0 2px var(--ink)}
.rk{display:flex;gap:8px;align-items:center;margin-bottom:6px;font-size:12px;cursor:pointer}.rk img{width:26px;height:26px;border-radius:5px;object-fit:cover;background:var(--plastic)}
.rk .n{font-weight:650;flex:1;min-width:0;white-space:nowrap;overflow:hidden;text-overflow:ellipsis}.rk .x{font-weight:800;color:var(--muted);width:12px}
.meempty{border:2px dashed var(--edge);border-radius:14px;padding:26px;text-align:center;color:var(--muted);margin-top:10px}
.meempty b{display:block;color:var(--ink);font-size:15px;margin-bottom:4px}
.myline{font-size:12.5px;margin-top:10px;padding:7px 10px;border-radius:10px;background:color-mix(in srgb,var(--orange) 10%,transparent)}
@media (max-width:760px){#gp-me.on{grid-template-columns:minmax(0,1fr)}}
/* Games & Events */
#v-games .stabs{margin-bottom:8px}
.gpage{display:none;flex:1;min-height:0}.gpage.on{display:flex}#gp-cal.on{display:grid}
.gpanel{flex:1;min-height:0;display:flex;flex-direction:column}
.gbar{display:flex;gap:8px;align-items:center;flex:none;margin-bottom:8px}.gbar .seg{margin-left:0;flex:none}
.gbar input{flex:1;min-width:90px;padding:6px 10px}
.gscroll{flex:1;min-height:0;overflow:auto;overflow-x:hidden;padding:2px 4px 2px 2px}
.gsec{display:flex;align-items:center;gap:10px;font-size:12px;letter-spacing:1.2px;text-transform:uppercase;color:var(--muted);font-weight:750;margin:2px 0 8px}
.gsec .seg{margin-left:0;text-transform:none;letter-spacing:0}.gnote{text-transform:none;letter-spacing:0;font-weight:500;font-size:11.5px}
/* most played: its own tinted band, bigger fixed-size covers at any window size */
.topband{background:color-mix(in srgb,var(--orange) 9%,transparent);border:1px solid color-mix(in srgb,var(--orange) 35%,transparent);
  border-radius:14px;padding:10px 12px 8px;margin-bottom:14px}
.toprow{display:grid;grid-template-columns:repeat(6,minmax(0,170px));justify-content:space-between;gap:12px}
.toprow .gc .nm{font-size:13.5px}
.ggrid{display:grid;grid-template-columns:repeat(auto-fill,minmax(100px,114px));justify-content:space-between;gap:14px 10px}
.ggrid.list{display:flex;flex-direction:column;gap:6px}
.gc{cursor:pointer;min-width:0;border-radius:12px;padding:4px;transition:background .15s}
.gc:hover{background:rgba(0,0,0,.05)}
.gc .cov{position:relative;aspect-ratio:1;border-radius:10px;overflow:hidden;background:var(--plastic);border:1px solid var(--edge);box-shadow:0 2px 6px rgba(0,0,0,.18)}
.gc .cov img,.gmh .cov img,.gl-row .cov img{position:absolute;inset:0;width:100%;height:100%;object-fit:cover;display:block;z-index:1}
.gc .badge{z-index:2}
.ph{position:absolute;inset:0;display:flex;align-items:center;justify-content:center;text-align:center;padding:8px;color:#fff;
  font-weight:800;font-size:13px;line-height:1.15;text-shadow:0 1px 2px rgba(0,0,0,.35);overflow:hidden;word-break:break-word}
.gc.off .cov img,.gc.off .ph,.gl-row.off .cov img,.gl-row.off .ph{filter:grayscale(1);opacity:.6}
.gc .nm{font-weight:700;font-size:12.5px;line-height:1.25;margin-top:6px;display:-webkit-box;-webkit-line-clamp:2;-webkit-box-orient:vertical;overflow:hidden}
.gc .gn{font-size:11.5px;color:var(--muted);white-space:nowrap;overflow:hidden;text-overflow:ellipsis}
.gc .st{font-size:11.5px;color:var(--muted)}
.badge{position:absolute;font-size:10.5px;font-weight:800;border-radius:6px;padding:1px 6px;box-shadow:0 1px 3px rgba(0,0,0,.3);white-space:nowrap}
.badge.rank{top:6px;left:6px;background:var(--orange);color:#fff;font-size:15px;padding:1px 8px}
.badge.live{top:6px;right:6px;background:#1f9d55;color:#fff}
.badge.ev{bottom:6px;left:6px;background:rgba(20,20,25,.82);color:#ffb37a}
.badge.offb{bottom:6px;left:6px;background:rgba(20,20,25,.82);color:#ff9a9a}
/* list view */
.gl-row{display:flex;gap:10px;align-items:center;background:var(--cellbg,#fff);border:1px solid var(--edge);border-radius:10px;padding:5px 10px 5px 5px;cursor:pointer;min-width:0}
.gl-row:hover{border-color:var(--orange)}
.gl-row .cov{position:relative;width:46px;height:46px;flex:none;border-radius:8px;overflow:hidden;background:var(--plastic)}
.gl-row .ph{font-size:9px;padding:3px}
.gl-row .bd{flex:1;min-width:0}.gl-row .nm{font-weight:700;white-space:nowrap;overflow:hidden;text-overflow:ellipsis}
.gl-row .mt{font-size:12px;color:var(--muted);white-space:nowrap;overflow:hidden;text-overflow:ellipsis}
.gl-row .pop{flex:none;text-align:right;font-size:12px;color:var(--muted);line-height:1.35}.gl-row .pop b{color:var(--green)}
.pill{font-size:10px;font-weight:750;letter-spacing:.4px;border-radius:5px;padding:0 5px;margin-right:6px;border:1px solid var(--edge);background:var(--plastic);white-space:nowrap}
.pill.ev{color:var(--orange)}.pill.off{color:var(--red)}
.gfoot{flex:none;margin-top:8px;padding-top:7px;border-top:1px dashed var(--edge);font-size:12px;color:var(--muted)}
.gfoot a{color:inherit}
/* game details */
.modal .panel.gm{width:min(560px,94vw);position:relative;padding:16px;max-height:90vh;overflow:auto}
.gx{position:absolute;top:8px;right:10px;border:0;background:none;font-size:22px;line-height:1;color:var(--muted);cursor:pointer}
.gmh{display:flex;gap:16px}.gmh .cov{width:150px;flex:none;position:relative;aspect-ratio:1;border-radius:12px;overflow:hidden;border:1px solid var(--edge);background:var(--plastic)}
.gmh h3{margin:0 24px 2px 0;font-size:18px}.gmh .gn{color:var(--muted);margin-bottom:8px}
.chips{display:flex;flex-wrap:wrap;gap:5px;margin-bottom:8px}.chips span{font-size:11.5px;border:1px solid var(--edge);background:var(--plastic);border-radius:999px;padding:1px 9px}
.chips .on{color:var(--green);font-weight:700}.chips .off{color:var(--red);font-weight:700}
.gstats{display:grid;grid-template-columns:repeat(4,1fr);gap:6px;margin:12px 0 4px}
.gstats div{background:var(--plastic);border:1px solid var(--edge);border-radius:10px;padding:6px;text-align:center;font-size:11px;color:var(--muted)}
.gstats b{display:block;font-size:18px;color:var(--ink)}
.gmev{margin-top:10px;font-size:12.5px}.gmev div{padding:5px 0;border-top:1px dashed var(--edge);cursor:pointer}.gmev b{color:var(--orange)}
/* calendar */
.calwrap{grid-template-columns:minmax(0,1fr) 236px;gap:10px}
.calp{display:flex;flex-direction:column;min-height:0;overflow:hidden}
.calbar{display:flex;align-items:center;gap:6px;flex:none;margin-bottom:6px}
.btn.sm{padding:3px 10px;font-size:13px;border-radius:8px}
.calt{font-weight:800;font-size:16px;min-width:150px;text-align:center}
.legend{margin-left:auto;display:flex;gap:3px 10px;flex-wrap:wrap;justify-content:flex-end;font-size:11px;color:var(--muted)}
.legend span::before{content:"";display:inline-block;width:8px;height:8px;border-radius:2px;background:var(--c);margin-right:4px}
.calhead{display:grid;grid-template-columns:repeat(7,minmax(0,1fr));gap:4px;flex:none;font-size:11px;font-weight:750;color:var(--muted);text-transform:uppercase;letter-spacing:1px;padding:0 2px 3px}
.calgrid{flex:1;min-height:0;display:grid;grid-template-columns:repeat(7,minmax(0,1fr));grid-auto-rows:minmax(0,1fr);gap:4px;overflow:hidden}
.cell{background:var(--cellbg,#fff);border:1px solid var(--edge);border-radius:8px;padding:3px 4px;min-width:0;min-height:0;overflow:hidden;cursor:pointer;display:flex;flex-direction:column;gap:2px}
.cell.out{opacity:.45}.cell.sel{outline:2px solid var(--orange);outline-offset:-1px}
.cell .dn{font-size:11.5px;font-weight:700;color:var(--muted);line-height:16px;flex:none}
.cell.today .dn span{background:var(--orange);color:#fff;border-radius:999px;padding:0 5px}
.chip{font-size:10.5px;line-height:13px;border-left:3px solid var(--c);background:color-mix(in srgb,var(--c) 16%,transparent);border-radius:3px;padding:1px 3px;
  overflow:hidden;display:-webkit-box;-webkit-line-clamp:2;-webkit-box-orient:vertical;overflow-wrap:anywhere;flex:none}
.chip b{font-weight:750}.cell.tight .chip{-webkit-line-clamp:1;display:block;white-space:nowrap;text-overflow:ellipsis}
.chip.tba,.de.tba{opacity:.55;border-left-style:dashed;background:transparent;font-style:italic}
.cell .more{font-size:10.5px;color:var(--muted);flex:none;line-height:13px}
.calday{display:flex;flex-direction:column;min-height:0;overflow:hidden}
.dayev{flex:1;min-height:0;overflow-y:auto;overflow-x:hidden;display:flex;flex-direction:column;gap:8px}
.de{border:1px solid var(--edge);border-left:4px solid var(--c);background:var(--cellbg,#fff);border-radius:8px;padding:7px 9px;min-width:0;flex:none}
.de .tm{font-size:12px;font-weight:750;color:var(--muted)}.de .t{font-weight:750;margin:1px 0 3px;overflow-wrap:anywhere}
.de .d{font-size:12px;color:var(--muted);white-space:pre-line;overflow-wrap:anywhere}
.de .lk{color:var(--blue);overflow-wrap:anywhere;cursor:pointer;text-decoration:underline}
.de .gl{display:flex;gap:8px;align-items:center;margin-top:6px;cursor:pointer;font-size:12px;font-weight:650}
.de .gl img{width:44px;height:44px;border-radius:7px;object-fit:cover;border:1px solid var(--edge)}
.tbakey{opacity:.6;font-style:italic}
body[data-theme=midnight]{--cellbg:#1d212b} body[data-theme=midnight] .gc:hover{background:rgba(255,255,255,.05)}
body[data-theme=bios]{--cellbg:rgba(255,255,255,.9)}
body[data-theme=classic] .gc .cov,body[data-theme=classic] .cell,body[data-theme=classic] .de,body[data-theme=classic] .gl-row,body[data-theme=classic] .topband{border-radius:2px}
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
body[data-theme=classic] .sv,body[data-theme=classic] .sv .acts button{border-radius:2px}
body[data-theme=bios] .sv{background:rgba(255,255,255,.9)}
/* ===================== themes ===================== */
/* Classic: a Windows 98/2000 desktop program - grey 3D bevels, navy title bar, square corners */
body[data-theme=classic]{--plastic:#c0c0c0;--plastic2:#c0c0c0;--edge:#808080;--shadow:none;--ink:#000;--muted:#404040;
  --orange:#000080;--orange2:#000080;--cellbg:#fff;
  --raised:inset -1px -1px #404040,inset 1px 1px #fff,inset -2px -2px #808080,inset 2px 2px #dfdfdf;
  --sunken:inset 1px 1px #808080,inset -1px -1px #fff,inset 2px 2px #404040,inset -2px -2px #dfdfdf;
  background:#008080;font:12px/1.35 Tahoma,"MS Sans Serif","Liberation Sans","DejaVu Sans",Arial,sans-serif}
body[data-theme=classic] *{border-radius:0!important}
body[data-theme=classic] .wrap{background:#c0c0c0;box-shadow:var(--raised);padding:3px 6px 6px;gap:6px}
body[data-theme=classic] header{background:linear-gradient(90deg,#000080,#1084d0);color:#fff;margin:0 -3px;padding:3px 4px}
body[data-theme=classic] header h1,body[data-theme=classic] header h1 span{color:#fff;font-size:12.5px;font-weight:700}
body[data-theme=classic] header .sub{color:#d8e4ff;font-size:11px}
body[data-theme=classic] .logo{width:18px;height:18px;filter:none}
body[data-theme=classic] .nav,body[data-theme=classic] .seg{background:none;border:0;padding:0;gap:2px;box-shadow:none}
body[data-theme=classic] .nav button,body[data-theme=classic] .seg button,body[data-theme=classic] .go,body[data-theme=classic] .btn,
body[data-theme=classic] .btn.pri,body[data-theme=classic] .go.stop,body[data-theme=classic] .snd{
  background:#c0c0c0;color:#000;border:0;box-shadow:var(--raised);font-weight:400;padding:4px 12px;filter:none;transform:none}
body[data-theme=classic] .nav button.on,body[data-theme=classic] .seg button.on,body[data-theme=classic] .go:active,
body[data-theme=classic] .btn:active,body[data-theme=classic] .snd:active,body[data-theme=classic] .nav button:active{
  box-shadow:var(--sunken);background:#c0c0c0;padding:5px 11px 3px 13px}
body[data-theme=classic] .nav button.on,body[data-theme=classic] .seg button.on{background:#dcdcdc;font-weight:700}
body[data-theme=classic] .go:hover,body[data-theme=classic] .btn:hover,body[data-theme=classic] .snd:hover{background:#c0c0c0;filter:none}
body[data-theme=classic] .go{font-weight:700;min-width:88px;padding:6px 14px;outline:1px solid #000}
body[data-theme=classic] .btn:focus-visible,body[data-theme=classic] .go:focus-visible{outline:1px dotted #000;outline-offset:-5px}
body[data-theme=classic] .panel{background:#c0c0c0;border:1px solid #808080;box-shadow:1px 1px 0 #fff,inset 1px 1px 0 #fff;padding:8px 9px}
body[data-theme=classic] .panel h2{text-transform:none;letter-spacing:0;font-size:12px;font-weight:700;color:#000}
body[data-theme=classic] .panel h2::before{display:none}
body[data-theme=classic] .lcd{background:#fff;color:#000;box-shadow:var(--sunken);font-family:inherit;padding:5px 9px}
body[data-theme=classic] .lcd::after{display:none}
body[data-theme=classic] .lcd .st{text-transform:none;letter-spacing:0;font-size:16px;font-weight:700}
body[data-theme=classic] .lcd .tm{font-family:"Courier New",monospace;font-size:15px}
body[data-theme=classic] .lcd[data-tone=err] .st{color:#c00000} body[data-theme=classic] .lcd[data-tone=on] .st{color:#008000}
body[data-theme=classic] .lcd[data-tone=busy] .st{color:#806000} body[data-theme=classic] .lcd[data-tone=ready] .st{color:#000080}
body[data-theme=classic] .lcd .ic i{background:#808080;opacity:1;box-shadow:inset 1px 1px #404040}
body[data-theme=classic] .lcd .ic i.on{background:#00c000;box-shadow:inset -1px -1px #006000}
body[data-theme=classic] .lcd[data-tone=err] .ic i.on{background:#e00000}
body[data-theme=classic] .info,body[data-theme=classic] .info b{color:#000}
body[data-theme=classic] .screen{background:#fff;color:#000;border:0;box-shadow:var(--sunken);padding:6px 8px;
  font:12px/1.4 "Lucida Console","Courier New","DejaVu Sans Mono",monospace}
body[data-theme=classic] .screen .e{color:#c00000;font-weight:700}body[data-theme=classic] .screen .w{color:#806000}
body[data-theme=classic] .screen .c{color:#000080}body[data-theme=classic] .screen .g{color:#008000}
body[data-theme=classic] .p{background:#fff;border:0;box-shadow:inset 0 0 0 1px #808080}
body[data-theme=classic] .p:hover{box-shadow:inset 0 0 0 1px #000080;background:#e8eef8}
body[data-theme=classic] input[type=text],body[data-theme=classic] input[type=email],body[data-theme=classic] input[type=password],
body[data-theme=classic] select,body[data-theme=classic] .idrow code{background-color:#fff;color:#000;border:0;box-shadow:var(--sunken);padding:5px 7px}
body[data-theme=classic] input:focus{box-shadow:var(--sunken)}
/* toggle switches become checkboxes */
body[data-theme=classic] .sw{width:13px;height:13px;align-self:center}
body[data-theme=classic] .sw span{background:#fff;box-shadow:var(--sunken)}
body[data-theme=classic] .sw span::before{display:none}
body[data-theme=classic] .sw input:checked+span{background:#fff}
body[data-theme=classic] .sw input:checked+span::after{content:"";position:absolute;left:4px;top:1px;width:3px;height:7px;
  border:solid #000;border-width:0 2px 2px 0;transform:rotate(45deg)}
body[data-theme=classic] .sw input:disabled+span{background:#c0c0c0}
body[data-theme=classic] .modal .panel{box-shadow:var(--raised),2px 2px 0 #000;border:0}
body[data-theme=classic] ::-webkit-scrollbar{width:16px;height:16px}
body[data-theme=classic] ::-webkit-scrollbar-track{background:repeating-conic-gradient(#c0c0c0 0 25%,#fff 0 50%) 0 0/2px 2px}
body[data-theme=classic] ::-webkit-scrollbar-thumb{background:#c0c0c0;box-shadow:var(--raised)}
body[data-theme=classic] ::-webkit-scrollbar-button:single-button{background:#c0c0c0;box-shadow:var(--raised);height:16px;width:16px}
body[data-theme=classic] ::-webkit-scrollbar-corner{background:#c0c0c0}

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
body[data-theme=midnight]{color-scheme:dark;--plastic:#1d212b;--plastic2:#161920;--edge:#2a2f3c;--ink:#e6e8ee;--muted:#8b92a3;--orange:#ff7a1a;
  --shadow:0 1px 0 rgba(255,255,255,.03) inset;background:#0d0f14}
body[data-theme=midnight] .lcd{background:#120d05;color:#ffb347;box-shadow:inset 0 0 0 1px #3a2a12,inset 0 0 18px rgba(255,140,0,.12);text-shadow:0 0 6px rgba(255,160,40,.45)}
body[data-theme=midnight] .lcd::after{opacity:.5}
body[data-theme=midnight] .lcd .ic i{background:#ffb347}
body[data-theme=midnight] .go.stop{background:#262b37;color:#e6e8ee;border-color:#353b4a;box-shadow:0 2px 0 #11141a}
body[data-theme=midnight] .p{background:#1d212b}
body[data-theme=midnight] .seg button.on,body[data-theme=midnight] .nav button.on{background:#2a2f3c;color:#fff}
body[data-theme=midnight] .btn:hover{background:#262b37}
body[data-theme=midnight] .btn.pri{color:#1a0d00}
body[data-theme=midnight] input[type=text],body[data-theme=midnight] input[type=email],body[data-theme=midnight] input[type=password],body[data-theme=midnight] select{background-color:#0d0f14;color:#e6e8ee}
body[data-theme=midnight] select{background-image:url("data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='10' height='6'%3E%3Cpath d='M0 0h10L5 6z' fill='%23aab0bf'/%3E%3C/svg%3E")}
body[data-theme=midnight] select option{background:#161920;color:#e6e8ee}
body[data-theme=midnight] .snd:hover{background:#262b37}
body[data-theme=midnight] .screen{background:#090b10;border-color:#1d212b;box-shadow:none}
body[data-theme=midnight] .sw span{background:#3a4050}

/* theme picker */
.themes{display:flex;gap:8px;flex-wrap:wrap}
.th{border:1px solid var(--edge);background:var(--plastic);color:var(--ink);border-radius:10px;padding:6px 10px 6px 6px;cursor:pointer;font:inherit;
  display:flex;align-items:center;gap:8px}
.th.on{outline:2px solid var(--orange);outline-offset:1px}
.th i{width:30px;height:20px;border-radius:5px;display:block;border:1px solid rgba(0,0,0,.2)}
/* Settings › Phone adapter */
#sp-ata .ata-a,#sp-ata .ata-b,#sp-ata .ata-h{display:none}
#sp-ata[data-v=find] .ata-a,#sp-ata[data-v=ready] .ata-b,#sp-ata[data-v=help] .ata-h{display:block}
#sp-ata[data-v=ready]:not([data-p=spa]) .ata-spa,#sp-ata[data-v=ready][data-p=spa] .ata-man{display:none}
/* everyday view: login sits under Speed, beside the taller Sound panel; warnings and Undo after */
#sp-ata[data-v=ready] #ata-login{order:1}#sp-ata[data-v=ready] .ata-man,#sp-ata[data-v=ready] #ata-undo{order:2}
@media (min-width:761px){#sp-ata[data-v=ready] #ata-sound{grid-row:span 2}#sp-ata[data-v=ready] #ata-login{grid-column:2}}
.qh{margin-left:auto;padding:7px 16px;font-size:13px;text-transform:none;letter-spacing:0}
.note{margin-top:10px;font-size:13px}.note a,#sp-ata a{color:var(--blue);cursor:pointer}
.found{display:flex;flex-direction:column;gap:6px;margin-top:10px}
.fr{display:flex;align-items:center;gap:10px;padding:8px 10px;border:1px solid var(--edge);border-radius:10px;background:var(--plastic2);cursor:pointer}
.fr>div{flex:1}.fr.on{border-color:var(--orange);box-shadow:0 0 0 1px var(--orange) inset}
.tag{font-size:11px;padding:2px 8px;border-radius:999px;border:1px solid var(--edge);color:var(--muted);white-space:nowrap}.tag.ok{color:var(--green);border-color:var(--green)}.tag.no{color:var(--red);border-color:var(--red)}
.chg{margin:6px 0;padding-left:20px;font-size:13px}.chg li{margin:3px 0}
.steps{padding-left:22px;font-size:13.5px}.steps li{margin:7px 0;color:var(--muted)}
.steps li.done{color:var(--green)}.steps li.done::marker{content:"✓  "}.steps li.now{color:var(--ink)}.steps li.now::marker{content:"▶  ";color:var(--orange)}
.steps li.bad{color:var(--red)}.steps li.bad::marker{content:"✗  "}
.adrow{display:flex;align-items:center;gap:8px;flex-wrap:wrap}.adrow>div:first-child{flex:1;min-width:220px}
.adst{display:flex;align-items:center;gap:10px}.dot{width:12px;height:12px;border-radius:50%;flex:none;background:var(--muted)}
.dot.ok{background:var(--green);box-shadow:0 0 0 3px rgba(46,157,79,.2)}.dot.wa{background:var(--yellow)}.dot.bad{background:var(--red)}
.warn{border-left:4px solid var(--yellow)}
.hp{font-size:13px;margin:6px 0}ol.hp,ul.hp{padding-left:20px}ol.hp li,ul.hp li{margin:5px 0}
.cab{display:flex;flex-direction:column;align-items:center;margin:6px 0}.cab .bx{border:2px solid var(--edge);border-radius:10px;padding:6px 14px;text-align:center;background:var(--plastic2);font-weight:600;font-size:13px;min-width:150px}
.cab .bx span{font-weight:400;color:var(--muted);font-size:11.5px}.cab .bx.or{border-color:var(--orange)}.cab .ln{font-size:11px;color:var(--muted);border-left:2px dashed var(--edge);padding:4px 0 4px 8px;margin:2px 0}
details.det summary{cursor:pointer;font-size:12.5px;margin-top:6px}details.det code{display:block;font-size:11px;line-height:1.6;margin-top:6px;word-break:break-word;color:var(--muted)}
</style></head>
<body><div class="wrap">
<header>
  <img class="logo" id="userlogo" alt="" style="display:none;object-fit:contain">
  <svg class="logo" id="deflogo" viewBox="0 0 48 48" aria-hidden="true">
    <circle cx="24" cy="24" r="22" fill="#f6f5f1" stroke="#cfccc3" stroke-width="1.5"/>
    <path d="M24 24c0-2 1.6-3.4 3.4-3.2 2.8.3 4.3 3.3 3.6 5.9-1 3.8-5.3 5.7-8.9 4.8-4.9-1.2-7.5-6.6-6.2-11.3 1.6-6 8.3-9.2 14.1-7.4 7.1 2.2 10.7 10.1 8.5 16.9" fill="none" stroke="#f0661c" stroke-width="3.2" stroke-linecap="round"/>
    <circle cx="37.4" cy="38.3" r="2.6" fill="#2f6fd0"/>
  </svg>
  <div><h1>Dream<span>Dial</span></h1><div class="sub">Dreamcast dial-up from your PC</div></div>
  <nav class="nav"><button class="on" data-v="home">Home</button><button data-v="games">Games &amp; Events</button><button data-v="vmu">VMU Cloud</button><button data-v="sylverant">Sylverant</button><button data-v="settings">Settings</button></nav>
</header>

<section class="view on" id="v-home" style="gap:10px">
  <div class="panel" style="flex:none">
    <div class="status">
      <div class="lcd" id="lcd" data-tone="off">
        <div class="txt"><div class="st" id="state">Offline</div><div class="dt" id="detail"></div></div>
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
      <h2>Log <span style="margin-left:auto;text-transform:none;letter-spacing:0;font-weight:500;font-size:11px" class="msg" id="i-logfile"></span></h2>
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

<section class="view" id="v-games">
  <div class="stabs"><div class="seg" id="gtabs">
    <button data-p="me">My play</button><button class="on" data-p="games">Games</button><button data-p="cal">Calendar</button>
  </div></div>
  <div class="gpage on" id="gp-games">
  <div class="panel gpanel">
    <div class="gbar">
      <div class="seg" id="gseg"><button class="on" data-f="online">Online</button><button data-f="wip">Being revived</button><button data-f="offline">Offline</button><button data-f="all">All</button></div>
      <input type="text" id="gsearch" placeholder="Find a game or genre" aria-label="Find a game">
      <div class="seg" id="gview" title="How to show the games"><button class="on" data-m="grid" aria-label="Covers">&#9638; Covers</button><button data-m="list" aria-label="List">&#9776; List</button></div>
    </div>
    <div class="gscroll" id="gscroll">
      <div class="topband" id="gtop">
        <div class="gsec">Most played <div class="seg" id="gper"><button class="on" data-p="week">This week</button><button data-p="month">This month</button></div>
          <span class="gnote" id="gnote"></span></div>
        <div class="toprow" id="toprow"></div>
      </div>
      <div class="gsec" id="gallt">All online games</div>
      <div class="ggrid" id="ggrid"><div class="empty">Loading…</div></div>
    </div>
    <div class="gfoot" id="gfoot"></div>
  </div>
  </div>
  <div class="gpage" id="gp-me">
    <div class="panel mel">
      <div id="mecard"></div>
      <div class="lcd melcd" data-tone="off" id="melcd"></div>
      <div class="psec" style="margin-top:12px">Friends <span id="mefrn"></span></div><div id="mefriends"></div>
    </div>
    <div class="panel mer">
      <div class="merh"><button class="btn sm" id="meprev" aria-label="Previous month">&#8249;</button><b id="metitle"></b>
        <button class="btn sm" id="menext" aria-label="Next month">&#8250;</button>
        <div class="seg sm" id="meview"><button data-v="month">Month</button><button data-v="list">List</button></div></div>
      <div id="mebody"></div>
    </div>
  </div>
  <div class="gpage calwrap" id="gp-cal">
    <div class="panel calp">
      <div class="calbar">
        <button class="btn sm" id="calprev" aria-label="Previous month">&#8249;</button>
        <div class="calt" id="caltitle"></div>
        <button class="btn sm" id="calnext" aria-label="Next month">&#8250;</button>
        <button class="btn sm" id="caltoday">Today</button>
        <div class="legend" id="legend"></div>
      </div>
      <div class="calhead"><div>Sun</div><div>Mon</div><div>Tue</div><div>Wed</div><div>Thu</div><div>Fri</div><div>Sat</div></div>
      <div class="calgrid" id="calgrid"></div>
    </div>
    <div class="panel calday">
      <h2 id="caldayt">Today</h2>
      <div class="dayev" id="dayev"></div>
      <div class="gfoot">From the <a href="https://dreamcastlive.net/" data-ext>Dreamcast Live</a> calendar, in your time zone. <span class="tbakey">Pale</span> = repeats every week, game not announced yet.</div>
    </div>
  </div>
</section>

<section class="view" id="v-vmu">
  <div class="panel" style="flex:1;min-height:0;display:flex;flex-direction:column">
    <h2>VMU Cloud</h2>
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
  <div id="syldown" class="empty" hidden style="flex:1;display:flex;flex-direction:column;align-items:center;justify-content:center;gap:10px;border:1px solid var(--edge);border-radius:12px;text-align:center;padding:20px">
    <b>Can't reach sylverant.net right now</b>
    <span>No internet connection, or the Sylverant site is down. This page tries again every minute.</span>
    <button class="btn" id="sylretry">Try again</button>
  </div>
  <iframe id="sylframe" style="flex:1;min-height:0;width:100%;border:1px solid var(--edge);border-radius:12px;background:#fff" referrerpolicy="no-referrer"></iframe>
</section>

<section class="view" id="v-settings">
  <div class="stabs"><div class="seg" id="stabs">
    <button class="on" data-p="general">General</button><button data-p="ata">Phone adapter</button><button data-p="online">Online profiles</button><button data-p="advanced">Advanced</button><button data-p="about">About</button>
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
        <option value="ata">Phone adapter (ATA) - softmodem, the adapter powers the line</option>
      </select>
      <div class="note" id="atanote" style="display:none"></div>
      <div id="devrow">
        <label class="f" for="device">Modem device</label>
        <input type="text" id="device" placeholder="Auto-detect (e.g. /dev/ttyACM0)">
      </div>
      <div id="tonerow"><label class="f" for="tonesel">Dial tone</label>
      <select id="tonesel" aria-label="Dial tone">
        <option value="north-america">North America (350 + 440 Hz)</option>
        <option value="uk">United Kingdom (350 + 450 Hz)</option>
        <option value="europe">Europe (425 Hz)</option>
        <option value="france">France (440 Hz)</option>
        <option value="japan">Japan (400 Hz)</option>
      </select></div>
      <div class="hint">Modem changes apply the next time you press Start. Pick the dial tone of the Dreamcast's region if it won't dial.</div>
    </div>
    <div class="panel wide"><h2>Look</h2><div class="themes" id="themes"></div>
      <div id="legacyrow" style="display:none;margin-top:10px;align-items:center;gap:10px">
        <button class="btn" id="golegacy">Switch to the legacy app</button>
        <span class="msg">A plain desktop window instead of this one, like old PC programs. A call in progress keeps going.</span>
      </div></div>
  </div>
  <div class="spage sgrid" id="sp-ata">
    <!-- not set up yet: find the adapter -->
    <div class="panel wide ata-a" id="ata-find">
      <h2>Phone adapter <button class="btn pri qh" data-help>Setup help</button></h2>
      <div class="hint" style="margin-top:0">A phone adapter (ATA) replaces the inducer: it powers the line and plays the dial tone, and the softmodem talks to it over your home network. Plug the Dreamcast into the adapter's phone port and the adapter into your router, then:</div>
      <div class="row" style="margin-top:10px"><button class="btn pri" id="atafind">Find my adapter</button><span class="msg" id="atafmsg"></span></div>
      <div class="found" id="atafound"></div>
      <div class="idgrid" style="margin-top:8px">
        <label class="f span" for="atahost">Not in the list? Type its address</label>
        <input type="text" id="atahost" placeholder="e.g. 192.168.1.20"><button class="btn" id="atalook">Look</button>
      </div>
    </div>
    <div class="panel" id="ata-login">
      <h2>Adapter login</h2>
      <label class="f" for="atauser">User</label><input type="text" id="atauser" autocomplete="off">
      <label class="f" for="atapass">Password</label><input type="password" id="atapass" autocomplete="new-password" placeholder="Often on a sticker underneath">
      <div class="hint">Only used to change the adapter's settings. Saved on this PC (readable by your user only).</div>
      <div class="hint" id="atasafe" style="display:none">Still the factory password. Fine on a home network you trust (DreamDial notices if its settings get changed); if other people share your network, change it in the adapter's web page (Administration › Management) and save the new one here.</div>
      <div class="row" id="atalogr" style="margin-top:10px"><button class="btn" id="atalogsave" disabled>Save login</button><span class="msg" id="atalogmsg"></span></div>
    </div>
    <div class="panel ata-a" id="ata-portp">
      <div class="row"><button class="btn pri" id="atago" disabled>Set it up for the Dreamcast…</button><button class="btn" id="atamanual" disabled>Show the steps instead</button></div>
    </div>
    <!-- set up: everyday view -->
    <div class="panel wide ata-b">
      <h2>Phone adapter <button class="btn pri qh" data-help>Setup help</button></h2>
      <div class="adrow">
        <div class="adst"><i class="dot" id="atadot"></i><div><b>Phone adapter</b> · <span id="atawhere"></span> <span class="msg" id="atamodel"></span><br><span class="msg" id="atastate">…</span></div></div>
        <button class="btn" id="atacheck">Check settings</button><button class="btn" id="ataweb">Open its web page</button><button class="btn" id="atachange">Change adapter…</button>
      </div>
      <div class="msg" id="atafix" style="display:none;margin-top:8px"></div>
    </div>
    <div class="panel ata-b ata-spa" id="ata-sound">
      <h2>Sound to the Dreamcast</h2>
      <label class="f" for="atagain">Volume</label>
      <select id="atagain"><option value="0">0 dB</option><option value="-3">-3 dB</option><option value="-6">-6 dB (recommended)</option><option value="-9">-9 dB</option><option value="-12">-12 dB</option></select>
      <label class="f" for="ataimp">Line type (impedance)</label>
      <select id="ataimp"><option value="600">600 Ω (North America)</option><option value="900">900 Ω</option><option value="600+2.16uF">600 Ω + 2.16 µF</option><option value="900+2.16uF">900 Ω + 2.16 µF</option><option value="270+750||150nF">270 Ω + 750 Ω ‖ 150 nF (Europe)</option><option value="220+820||120nF">220 Ω + 820 Ω ‖ 120 nF</option><option value="220+820||115nF">220 Ω + 820 Ω ‖ 115 nF</option><option value="370+620||310nF">370 Ω + 620 Ω ‖ 310 nF</option></select>
      <div class="row" style="margin-top:10px"><button class="btn" id="atasound" disabled>Send to the adapter</button></div>
      <div class="hint"><span id="atashared">Shared by all phone ports on this adapter. </span>Sending them means restarting the adapter. Lower the volume if calls keep slowing down.</div>
    </div>
    <div class="panel ata-b">
      <h2>Speed</h2>
      <label class="f" for="ataspeed">Fastest download speed to offer</label>
      <select id="ataspeed"><option value="0">Highest the line allows (default)</option><option value="52000">52k (V.90)</option><option value="48000">48k (V.90)</option><option value="44000">44k (V.90)</option><option value="40000">40k (V.90)</option><option value="33600">33.6k (V.34)</option></select>
      <div class="hint">Leave it on the highest unless calls drop or slow down after a minute. A slightly slower call that stays up is better for games. Applies from the next call.</div>
    </div>
    <div class="panel ata-b ata-man">
      <h2>Set it up by hand</h2>
      <div class="hint" style="margin-top:0">DreamDial can't change this model itself. In the adapter's web page:</div>
      <ol class="hp" id="atasteps"></ol>
    </div>
    <div class="panel wide ata-b ata-spa" id="ata-undo"><div class="adrow"><div class="msg">Want the adapter back the way it was before DreamDial set it up?</div><button class="btn" id="ataundo">Undo DreamDial's changes…</button></div></div>
    <!-- help -->
    <div class="ata-h panel wide"><div class="adrow"><b style="flex:1">Setting up a phone adapter</b><button class="btn" id="atahelpx">‹ Back</button></div></div>
    <div class="panel ata-h"><h2>What is a phone adapter?</h2>
      <p class="hp">A small box that turns your home network into a phone line. Internet phone companies hand them out; you'll also see them called an <b>ATA</b> or a <b>VoIP adapter</b>. It has a phone jack (often two) and a network jack.</p>
      <p class="hp">For the Dreamcast it does what the inducer did, but better: it powers the line, plays the dial tone, and sends the modem sounds to this PC over the network. Nothing to power by hand, no USB modem.</p>
      <p class="hp"><b>Which ones work?</b> Any adapter that supports <b>SIP</b> (almost all of them do). Some models can be set up automatically by DreamDial (Cisco SPA112 and SPA122 so far); the rest you set up yourself with written steps.</p>
      <p class="hp"><b>Use an adapter of your own</b>, not one your phone company gave you for your home phone. Those are usually locked, the company can change their settings remotely at any time, and changing them could break your home phone, including emergency calls. DreamDial won't set up an adapter that is in use by a phone company.</p>
    </div>
    <div class="panel ata-h"><h2>Plugging it in</h2>
      <div class="cab">
        <div class="bx">Dreamcast<br><span>modem port</span></div><div class="ln">phone cord</div>
        <div class="bx or">Phone adapter<br><span>Phone 1</span></div><div class="ln">network cable</div>
        <div class="bx">Router<br><span>any port</span></div><div class="ln">network / Wi-Fi</div>
        <div class="bx">This PC<br><span>DreamDial</span></div>
      </div>
      <p class="hp">The PC and the adapter must be on the same home network. Wi-Fi on the PC is fine; the adapter is best on a cable.</p>
    </div>
    <div class="panel ata-h"><h2>Setting it up</h2>
      <ol class="hp">
        <li>Plug everything in as shown and wait a minute for the adapter to start.</li>
        <li>Settings › Phone adapter › <b>Find my adapter</b>.</li>
        <li>If it says <b>Automatic setup</b>: enter its login (often on a sticker underneath) and press <b>Set it up for the Dreamcast</b>.</li>
        <li>If it says <b>Written steps</b>: pick it, press <b>Show the steps instead</b> and copy the settings into the adapter's web page.</li>
        <li>Restart the adapter when asked. DreamDial switches its modem to <b>Phone adapter</b> for you (Settings › General). Press Start on Home and dial from the Dreamcast as usual.</li>
      </ol>
    </div>
    <div class="panel ata-h"><h2>If it doesn't work</h2>
      <ul class="hp">
        <li><b>No dial tone on the Dreamcast:</b> the adapter isn't powered, or the cord is in the wrong jack (use the phone jack, not Line/Internet).</li>
        <li><b>Dials but nothing answers:</b> DreamDial isn't started, or the adapter's address changed. Press Find my adapter again; reserving its address in your router stops this. A firewall on this PC must let in UDP 5060 and 40000-40001.</li>
        <li><b>Connects but slow or drops:</b> lower the volume one step, or pick a lower fastest speed.</li>
      </ul>
    </div>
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
  <div class="spage sgrid" id="sp-about">
    <div class="panel">
      <div class="abhead"><img src="/logo?t=__TOKEN__" alt="" onerror="this.remove()"><div><div class="t">DreamDial</div><div class="v" id="ab-ver">-</div></div></div>
      <dl class="abrow">
        <dt>Based on</dt><dd>DreamPi <span id="ab-dreampi">-</span> by Kazade</dd>
        <dt>Game list</dt><dd id="ab-games">-</dd>
        <dt>Server list</dt><dd id="ab-servers">-</dd>
      </dl>
    </div>
    <div class="panel">
      <h2>This computer</h2>
      <dl class="abrow">
        <dt>Modem</dt><dd id="ab-modem">-</dd>
        <dt>Engine</dt><dd id="ab-engine">-</dd>
        <dt>System</dt><dd id="ab-os">-</dd>
        <dt>Logs</dt><dd id="ab-logs">-</dd>
        <dt>Settings</dt><dd id="ab-config">-</dd>
      </dl>
      <div class="abbtns"><button class="btn" id="ab-openlogs">Open logs folder</button></div>
    </div>
    <div class="panel wide">
      <h2>Credits</h2>
      <ul class="abcred">
        <li><b>DreamPi</b> by Kazade (Luke Benstead) <span>· MIT licence · the project DreamDial grew from: game fixes, server redirects and Dreamcast Now support</span></li>
        <li><b>Dreamcast Now</b> <span>· dreamcast.online · who's online, player profiles, events</span></li>
        <li><b>dreamcast-cloud-vmu</b> by Robert Dale Smith and <b>dreamuploader</b> by ticky <span>· MIT licence · the VMU saves page (vmu.local) follows their work</span></li>
        <li><b>Sylverant</b> <span>· Phantasy Star Online server status</span></li>
        <li><b>lwIP</b> <span>· BSD licence · the network stack in the C engine</span></li>
        <li><b>Mbed TLS</b> <span>· Apache 2.0 licence · secure connections in the C engine</span></li>
        <li><b>IUP</b> <span>· MIT licence · the Legacy app's windows</span></li>
        <li><b>WebKitGTK</b> <span>· LGPL · the app window (system library)</span></li>
        <li>And everyone keeping the Dreamcast online: the server, game and community volunteers.</li>
      </ul>
    </div>
  </div>
</section>
</div>

<div class="modal" id="pmodal"><div class="panel pm">
  <button class="gx" id="pmx" aria-label="Close">&times;</button>
  <div id="pmbody"></div>
</div></div>
<div class="modal" id="gmodal"><div class="panel gm">
  <button class="gx" id="gmx" aria-label="Close">&times;</button>
  <div id="gmbody"></div>
</div></div>

<div class="modal" id="atadlg"><div class="panel" style="width:min(620px,94vw)">
  <h2 id="atadt"></h2>
  <div id="atadb"></div>
  <div class="row" style="margin-top:12px" id="atadr"></div>
</div></div>
<div class="modal" id="ask"><div class="panel">
  <h2 id="askt"></h2>
  <div class="hint" id="askm" style="margin-top:0;white-space:pre-wrap"></div>
  <div class="row"><button class="btn pri" id="askok">OK</button><button class="btn" id="askno">Cancel</button></div>
</div></div>

<div class="modal" id="pw"><div class="panel">
  <h2>Administrator password</h2>
  <div class="hint" id="pwreason" style="margin-top:0"></div>
  <!-- a text field drawn as dots: browsers don't offer to save it like a password field -->
  <input type="text" id="pwin" placeholder="Your password" style="margin-top:12px;-webkit-text-security:disc"
    autocomplete="off" spellcheck="false" autocapitalize="off" data-lpignore="true" data-1p-ignore>
  <div class="row"><button class="btn pri" id="pwgo">Start</button><button class="btn" id="pwcancel">Cancel</button></div>
</div></div>

<script>
const T="__TOKEN__", $=id=>document.getElementById(id);
(()=>{const l=$("userlogo"); l.onload=()=>{l.style.display="";$("deflogo").style.display="none"}; l.src="/logo?t="+T})();
const api=(p,b)=>fetch(p,{method:b===undefined?"GET":"POST",headers:{"X-Token":T,"Content-Type":"application/json"},
  body:b===undefined?undefined:JSON.stringify(b)}).then(r=>r.json());
const STATES={
  stopped:["Offline","Press Start, then connect from the Dreamcast."],
  starting:["Initializing","Getting the modem ready…"],
  listening:["Ready","Waiting for call."],
  answering:["Connecting","The Dreamcast is calling. Answering…"],
  connected:["Connected","Have fun!"],
  ended:["Disconnected","Resetting the modem…"],
  dropped:["Call dropped","The connection was lost."],
  hangup_wait:["Line in use","The Dreamcast is still on the last call. Cancel or hang up on the Dreamcast, then connect again."],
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
    ["low_lag","Low lag for games","Keeps downloads just under the line speed, so game packets never wait behind a web page or a download. Turn off for the fastest browsing and downloads."],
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
  $("lcd").dataset.tone={connected:"on",listening:(detail&&/^(Call dropped|Couldn't)/.test(detail))?"err":"ready",starting:"busy",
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
// Red: error-level lines, tracebacks (the whole block) and anything that says it failed.
// A word followed by a number is a counter ("shell errors 0", "lost 3"), not an error.
const ERR_WORDS=/(?<![-\w])(error|errors|failed|failure|fail|could ?n[o']t|can ?n[o']t|unable|not found|no modem|denied|refused|timed? ?out|dropped|lost|exited|exception|abort(ed)?|no carrier|sorry, try again|wrong password)\b(?![\s=:]*\d)(?! control| OK)/i;
let inTrace=false;
function isErr(line){
  if(/^Traceback/.test(line)){inTrace=true; return true}
  if(inTrace){ if(/^\s/.test(line)) return true; inTrace=false; if(/^\w+(\.\w+)*(Error|Exception|Exit)\b/.test(line)) return true }
  if(/^\d\d:\d\d:\d\d (ERROR|CRITICAL)/.test(line)) return true;
  if(/^\d\d:\d\d:\d\d DEBUG/.test(line)) return false;   // verbose chatter, e.g. AT echoes
  if(/RETRAIN|renegotiation #/.test(line)) return false;   // the modems recovering, not an error
  return ERR_WORDS.test(line);
}
// The log follows new lines unless the user scrolled up. Remember that choice instead of measuring
// "at the bottom?" on every line: while the log is hidden (other tab) or being resized it can't
// scroll, which used to leave it short of the end and stop the follow until the user scrolled down.
let logFollow=true, logInit=false;
function logToEnd(el){ el.scrollTop=el.scrollHeight }
function logSetup(el){
  logInit=true;
  el.addEventListener("scroll",()=>{ if(el.clientHeight) logFollow=el.scrollTop+el.clientHeight>=el.scrollHeight-24 });
  if(window.ResizeObserver) new ResizeObserver(()=>{ if(logFollow) logToEnd(el) }).observe(el);
}
function addLog(line){
  const el=$("log"), sp=document.createElement("span");
  if(!logInit) logSetup(el);
  sp.textContent=line;
  if(isErr(line)) sp.className="e"; else if(/WARNING/.test(line)) sp.className="w";
  else if(line.startsWith("$")) sp.className="c"; else if(/connected|Hearing digits|dialled/i.test(line)) sp.className="g";
  el.appendChild(sp); while(el.childNodes.length>2000) el.removeChild(el.firstChild);
  if(logFollow) logToEnd(el);
}
const THEMES=[
  ["console","Console","linear-gradient(135deg,#f6f5f1 50%,#a9c1a5 50%)"],
  ["classic","Classic","linear-gradient(135deg,#c0c0c0 50%,#000080 50%)"],
  ["bios","System Menu","linear-gradient(135deg,#3f7fd4 50%,#ffffff 50%)"],
  ["midnight","Midnight","linear-gradient(135deg,#161920 50%,#ffb347 50%)"]
];
function applyTheme(t){document.body.dataset.theme=THEMES.some(x=>x[0]===t)?t:"console";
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
  const sv=(s.modem||"auto")==="softv90", isAta=(s.modem||"auto")==="ata";
  $("devrow").style.display=sv||isAta?"none":""; $("tonerow").style.display=isAta?"none":"";
  ataView(); $("discordrow").style.display=s.discord?"":"none";
  const snd=$("snd"), on=!!s.handshake_sound; snd.classList.toggle("mute",!on); snd.setAttribute("aria-pressed",on);
  snd.title=(on?"Handshake sound on (click to mute)":"Handshake sound off (click to hear it)")+" (softmodem only)";
  if(document.activeElement!==$("modemsel")) $("modemsel").value=s.modem||"auto";
  if(document.activeElement!==$("tonesel")) $("tonesel").value=s.dial_tone||"north-america";
  for(const [id,k] of [["device","device"],["user","username"],["email","email"],["discordid","discord_app_id"]])
    if(document.activeElement!==$(id)) $(id).value=s[k]||"";
  me=new Set([(s.username||"").toLowerCase(),("unnamed_"+(S.id||"").slice(0,6)),siteName.toLowerCase()]);
}
document.querySelectorAll("#stabs button").forEach(t=>t.onclick=()=>{
  document.querySelectorAll("#stabs button").forEach(x=>x.classList.toggle("on",x===t));
  document.querySelectorAll(".spage").forEach(p=>p.classList.toggle("on",p.id==="sp-"+t.dataset.p));
  if(t.dataset.p==="about") loadAbout();
});
let ABOUT=null;
async function loadAbout(){
  const a=await api("/api/about").catch(()=>null); if(!a) return; ABOUT=a;
  $("ab-ver").textContent="Version "+a.version+(a.build?" · build "+a.build:"");
  for(const k of ["dreampi","games","servers","modem","engine","os","logs","config"]) $("ab-"+k).textContent=a[k]||"-";
}
$("ab-openlogs").onclick=async()=>{
  const r=await api("/api/about/folder",{which:"logs"}).catch(()=>({}));
  if(!r.ok) tell("Couldn't open the folder","The logs are in "+(r.dir||ABOUT&&ABOUT.logs||"?")+".");
};
$("snd").onclick=()=>setSetting({handshake_sound:!S.settings.handshake_sound});
$("golegacy").onclick=async()=>{
  if(!await ask("Switch to the legacy app?","This window closes and the plain desktop window opens. A call in progress keeps going.","Switch","Cancel")) return;
  const r=await api("/api/relaunch",{interface:"legacy"}).catch(e=>({error:String(e)}));
  if(!r.ok){tell("Couldn't switch",r.error||"DreamDial couldn't open the legacy app."); return}
  window.close();   // browsers may refuse; then say so instead
  setTimeout(()=>{document.body.innerHTML='<p style="padding:40px;font-size:15px">The legacy app is open. You can close this window.</p>'},400);
};
$("device").onchange=()=>api("/api/settings",{device:$("device").value});
$("modemsel").onchange=()=>setSetting({modem:$("modemsel").value});
$("tonesel").onchange=()=>setSetting({dial_tone:$("tonesel").value});
$("discordid").onchange=()=>api("/api/settings",{discord_app_id:$("discordid").value.trim()}).then(r=>S.settings=r.settings);

// ----- Settings › Phone adapter -----
const AT={view:null,found:[],pick:null,report:null,busy:false,help:false,port:null};
const fmtUp=sec=>sec==null?"":sec<120?sec+" s":sec<7200?Math.round(sec/60)+" min":sec<172800?Math.round(sec/3600)+" h":Math.round(sec/86400)+" days";
const ataApi=(cmd,b)=>api("/api/ata/"+cmd,b||{}).catch(e=>({error:"DreamDial didn't answer ("+e+")"}));
function ataView(){
  const s=S.settings, pg=$("sp-ata");
  pg.dataset.v=AT.help?"help":(s.ata_host?"ready":"find"); pg.dataset.p=s.ata_profile||"";
  if(document.activeElement!==$("atauser")) $("atauser").value=s.ata_user||"admin";
  $("atapass").placeholder=s.ata_has_pass?"(saved)":"Often on a sticker underneath";
  $("atago").disabled=!AT.pick||AT.pick.profile!=="spa"; $("atamanual").disabled=!AT.pick;
  if($("atasound").disabled){$("atagain").value=String(s.ata_gain); $("ataimp").value=s.ata_impedance}
  if(document.activeElement!==$("ataspeed")) $("ataspeed").value=String(s.ata_down_max||0);
  // the port only means something for adapters DreamDial set up itself and that have more than one
  const portTxt=s.ata_profile==="spa"&&s.ata_ports!==1?", Phone "+(s.ata_port||1):"";
  $("atawhere").textContent=(s.ata_host||"")+portTxt.replace(",", " ·");
  const v=pg.dataset.v;
  $("ata-login").style.display=(v==="find"?AT.pick&&AT.pick.profile==="spa":v==="ready"&&s.ata_profile==="spa")?"block":"none";
  $("atalogr").style.display=v==="ready"?"":"none";
  $("atashared").style.display=s.ata_ports===1?"none":"";
  $("atamodel").textContent=s.ata_model?"(detected: "+s.ata_model+")":"";
  const isAta=(s.modem||"auto")==="ata";
  $("atanote").style.display=isAta?"":"none";
  $("atanote").innerHTML=s.ata_host?`Adapter: <b>${esc(s.ata_host+portTxt)}</b> · <a data-goata>Phone adapter tab</a>`:`Adapter: <b>not set up yet</b> · <a data-goata>Set it up in the Phone adapter tab</a>`;
  document.querySelectorAll("[data-goata]").forEach(a=>a.onclick=()=>document.querySelector('#stabs button[data-p=ata]').click());
}
function ataFound(){
  $("atafound").innerHTML=AT.found.map((f,i)=>`<label class="fr${AT.pick&&AT.pick.host===f.host?" on":""}" data-i="${i}"><input type="radio" name="atafr" ${AT.pick&&AT.pick.host===f.host?"checked":""}>
    <div><b>${esc(f.model)}</b> · ${esc(f.host)}<br><span class="msg">${f.profile?"Known model: DreamDial can set it up for you":"Works for calls; DreamDial shows you what to type in its web page"}</span></div>
    <span class="tag${f.profile?" ok":""}">${f.profile?"Automatic setup":"Written steps"}</span></label>`).join("");
  document.querySelectorAll("#atafound .fr").forEach(el=>el.onclick=()=>{AT.pick=AT.found[+el.dataset.i]; ataFound(); ataView()});
}
async function ataFind(host){
  $("atafmsg").textContent=host?"Asking "+host+"…":"Looking on your home network (takes a few seconds)…";
  // an adapter that was just plugged in, reset or restarted answers only after a minute or two:
  // keep looking for up to 2 minutes before saying nothing is there
  let r, t0=Date.now(); $("atafind").disabled=$("atalook").disabled=true;
  for(;;){
    r=await ataApi("find",host?{host}:{});
    if(r.error||r.found.length||Date.now()-t0>120000) break;
    $("atafmsg").textContent="Still looking… an adapter that was just plugged in or reset takes a minute or two to start ("+Math.round((Date.now()-t0)/1000)+" s)";
    await new Promise(z=>setTimeout(z,4000));
  }
  $("atafind").disabled=$("atalook").disabled=false;
  if(r.error){$("atafmsg").textContent=r.error; return}
  if(host&&!r.found.length) r.found=[{host,model:"Didn't answer, maybe not a SIP adapter",profile:null}];
  const seen=new Set(AT.found.map(f=>f.host)); r.found.forEach(f=>{if(!seen.has(f.host)) AT.found.push(f)});
  if(!AT.pick&&AT.found.length) AT.pick=AT.found.find(f=>f.profile)||AT.found[0];
  $("atafmsg").textContent=host?"":(r.found.length?`Found ${r.found.length}`:"Found nothing. Is it plugged in? You can type its address below.");
  ataFound(); ataView();
}
async function ataSavePick(){
  const b={ata_host:AT.pick.host,ata_model:AT.pick.profile?AT.pick.model:(AT.pick.model||"").slice(0,60),ata_profile:AT.pick.profile||"",
           ata_user:$("atauser").value.trim()||"admin",ata_ports:AT.pick.ports||null,
           ata_port:AT.pick.ports?Math.min(S.settings.ata_port||1,AT.pick.ports):(S.settings.ata_port||1)};
  if($("atapass").value) b.ata_pass=$("atapass").value;
  const r=await ataApi("save",b); if(r.settings){S.settings=r.settings; $("atapass").value=""} return r;
}
function dlg(title,body,buttons){
  $("atadt").textContent=title; $("atadb").innerHTML=body;
  $("atadr").innerHTML=buttons.map((b,i)=>`<button class="btn${b.pri?" pri":""}" data-i="${i}">${esc(b.t)}</button>`).join("");
  $("atadlg").classList.add("on");
  return new Promise(res=>$("atadr").querySelectorAll("button").forEach(el=>el.onclick=()=>{const b=buttons[+el.dataset.i]; if(b.keep) return b.keep(); $("atadlg").classList.remove("on"); res(b.v)}));
}
function changeList(s,me,n){
  const one=s.ata_ports===1;
  return `<div class="hint" style="margin-top:0">On <b>Phone ${n}</b>${one?"":" (the other ports keep their own settings)"}:</div><ul class="chg">
  <li>Calls from Phone ${n} come to this PC (${esc(me||"")}); no phone company account needed. Any number the Dreamcast dials is accepted.</li>
  <li>Modem mode on; echo cancelling, silence removal and fax detection off (they break modem sounds).</li>
  <li>Plain phone-quality sound only (G.711 µ-law), steadier timing.</li></ul>
  <div class="hint">${one?"For the whole adapter:":"Shared by all ports on this adapter (a phone on another port gets them too):"}</div>
  <ul class="chg"><li>Volume to the phone <b>${s.ata_gain} dB</b>, line type ${esc(s.ata_impedance)}, 20 ms packets.</li></ul>
  <details class="det"><summary>Details (20 settings)</summary><code>Modem_Line · Echo_Canc_Enable=No · Silence_Supp_Enable=No · Preferred_Codec=G711u · Use_Pref_Codec_Only=Yes · FAX_Enable_T38=No · FAX_Passthru_Method=None · FAX_CNG_Detect_Enable=No · FAX_V21_Detect_Enable=No · Network_Jitter_Level=very high · Jitter_Buffer_Adjustment=No · Proxy=${esc(me||"")} · Register=No · Make_Call_Without_Reg=Yes · Ans_Call_Without_Reg=Yes · Dial_Plan=(xx.) · FXS_Port_Input_Gain=0 · FXS_Port_Output_Gain=${s.ata_gain} · FXS_Port_Impedance=${esc(s.ata_impedance)} · RTP_Packet_Size=0.020</code></details>
  <div class="hint">A copy of the adapter's settings is saved on this PC first, so <b>Undo</b> can put them back.</div>`;
}
async function ataApply(kind,samePort){
  // kind: "setup" (first time / again) or "undo"
  const s=S.settings;
  if(S.running){tell("Press Stop first","Changing the adapter would cut a call."); return}
  const rep=await ataApi("report");
  if(rep.error){tell("Can't change the adapter",rep.error); return}
  if(rep.provider){tell("DreamDial won't change this adapter","It is in use by a phone company. "+rep.provider+" Use an adapter of your own for the Dreamcast."); return}
  const ok=kind==="undo"
    ? await dlg("Undo DreamDial's changes?",`<div class="hint" style="margin-top:0">The settings DreamDial changed go back to how they were the first time it set up this adapter (both ports). The adapter will need a restart.</div>`,[{t:"Undo",v:true,pri:true},{t:"Cancel",v:false}])
    : await ataAskSetup(s,rep,samePort);
  if(!ok) return;
  // the player restarts it (a self-restart after loading settings isn't reliable); if it did restart
  // by itself anyway, the uptime check below notices and finishes without waiting
  const steps=(a,b,c,d)=>`<ol class="steps"><li class="${a}">Save a copy of the old settings</li><li class="${b}">Send the new settings and read them back</li><li class="${c}">Restart the adapter${c==="now"?": <b>unplug its power for 5 seconds</b>, then plug it back in":""}<br><span class="msg" id="atawait"></span></li><li class="${d}">Check that it answers again</li></ol>`;
  const t0=Date.now(), secs=()=>Math.round((Date.now()-t0)/1000)+" s";
  const busy=()=>`<div class="hint"><b>Please wait, nothing to do yet.</b> This takes up to a minute; the adapter's lights may blink. Keep the Dreamcast hung up. <span id="atatick">${secs()}</span></div>`;
  dlg("Setting up the adapter…",steps("now","now","","")+busy(),[]);
  const tick=setInterval(()=>{const e=$("atatick"); if(e) e.textContent=secs()},1000);
  const r=await ataApi(kind,{});
  if(r.error){ clearInterval(tick); $("atadb").innerHTML=steps("done","bad","","")+`<div class="msg" style="color:var(--red)">${esc(r.error)}</div>`;
    $("atadr").innerHTML=`<button class="btn" onclick="document.getElementById('atadlg').classList.remove('on')">Close</button>`; return }
  const read=r.bad.length?`<span style="color:var(--red)">read back: ${r.total-r.bad.length} of ${r.total} OK (${esc(r.bad.join(", "))})</span>`:`read back: ${r.total} of ${r.total} OK`;
  let stop=false;
  const body=c=>steps("done","done",c,"")+`<div class="hint">${read}</div><div class="hint"><b>Your turn:</b> unplug the adapter's power, wait 5 seconds, plug it back in. DreamDial notices when it's back.</div>`;
  clearInterval(tick); $("atadt").textContent="Almost done"; $("atadb").innerHTML=body("now");
  $("atadr").innerHTML=`<button class="btn" id="ataskip">Skip, I'll do it later</button>`;
  $("ataskip").onclick=()=>{stop=true; clearInterval(tick); $("atadlg").classList.remove("on"); ataReport()};
  let before=r.uptime_before, gone=false;
  while(!stop){
    await new Promise(z=>setTimeout(z,3000)); if(stop) break;
    const u=await ataApi("uptime");
    if(u.uptime==null){gone=true; $("atawait").textContent="The adapter is off or restarting…"; continue}
    if(before==null) before=u.uptime;
    if(gone||u.uptime<before){
      clearInterval(tick); $("atadt").textContent="Done"; $("atadb").innerHTML=steps("done","done","done","done")+`<div class="hint">${read}. The adapter is back and using the new settings.</div>`;
      $("atadr").innerHTML=`<button class="btn pri" id="atadone">OK</button>`; $("atadone").onclick=()=>{$("atadlg").classList.remove("on"); ataReport()}; return;
    }
    $("atawait").textContent="Waiting for the restart… (on for "+fmtUp(u.uptime)+")"; before=Math.min(before,u.uptime);
  }
}
async function ataReport(){
  const s=S.settings; if(!s.ata_host) return;
  $("atastate").textContent="Checking…"; $("atadot").className="dot";
  if(!s.ata_profile){
    const st=await ataApi("steps"); $("atasteps").innerHTML=(st.steps||[]).map(x=>`<li>${esc(x)}</li>`).join("");
  }
  const r=await ataApi("report"); AT.report=r;
  const fix=$("atafix"); fix.style.display="none"; $("atasafe").style.display="none";
  if(r.error){ $("atadot").className="dot bad"; $("atastate").textContent=r.error; return }
  if(r.manual){ $("atadot").className="dot "+(r.reachable?"ok":"bad");
    $("atastate").textContent=r.reachable?"Answers on the network · set up by hand (DreamDial can't check its settings)":"Not answering on the network"; return }
  if(r.provider){ $("atadot").className="dot bad"; $("atastate").textContent="In use by a phone company: DreamDial won't change it";
    fix.style.display=""; fix.textContent=r.provider+" Use an adapter of your own for the Dreamcast."; return }
  if(r.ports&&r.ports!==s.ata_ports){            // the adapter's own count beats the model table
    const sv=await ataApi("save",{ata_ports:r.ports}); if(sv.settings){S.settings=sv.settings; ataView()}
    if((s.ata_port||1)>r.ports){$("atadot").className="dot bad"; $("atastate").textContent=`This adapter only has ${r.ports} phone port${r.ports>1?"s":""}: press Set it up and pick the one the Dreamcast is plugged into`;
      fix.style.display=""; fix.innerHTML=`<div class="row"><button class="btn pri" id="atafixgo">Set it up for the Dreamcast…</button></div>`; $("atafixgo").onclick=()=>ataApply("setup"); return}
  }
  const ok=!r.bad.length;
  $("atadot").className="dot "+(ok?"ok":"wa");
  // never set up (or reset, or set up for another PC): it doesn't send its calls to this PC
  const fresh=!ok&&r.bad.includes(`Proxy_${s.ata_port}_`);
  $("atastate").textContent=(ok?"Ready · settings match":fresh?"Not set up for the Dreamcast yet":`${r.bad.length} of ${r.total} settings were changed since it was set up`)+(r.uptime!=null?" · on for "+fmtUp(r.uptime):"")+(r.firmware?" · firmware "+r.firmware:"");
  if(ok&&s.ata_profile==="spa"){ fix.style.display="";
    fix.innerHTML=`<div class="row"><button class="btn" id="atafixgo">Set it up again…</button></div>`; $("atafixgo").onclick=()=>ataApply("setup") }
  if(!ok){ fix.style.display="";
    fix.innerHTML=`<div class="row"><button class="btn pri" id="atafixgo">${fresh?"Set it up for the Dreamcast…":"Put DreamDial's settings back…"}</button></div>`
      +`<details class="det"><summary>Which settings (${r.bad.length})</summary><code>${esc(r.bad.map(k=>k.replace(/_\d?_?$/,"")).join(" · "))}</code></details>`;
    $("atafixgo").onclick=()=>ataApply("setup") }
  $("atasafe").style.display=r.factory_password?"":"none";
}
$("atafind").onclick=()=>ataFind();
$("atalook").onclick=()=>{const h=$("atahost").value.trim(); if(h) ataFind(h)};
$("atahost").onkeydown=e=>{if(e.key==="Enter")$("atalook").click()};
$("atago").onclick=async()=>{const r=await ataSavePick(); if(r.error){tell("Couldn't save",r.error);return}
  await ataApi("save",{modem:"ata"}).then(x=>{if(x.settings)S.settings=x.settings}); renderSettings(); ataView(); await ataApply("setup"); ataReport()};
$("atamanual").onclick=async()=>{const r=await ataSavePick(); if(r.error){tell("Couldn't save",r.error);return}
  await ataApi("save",{modem:"ata"}).then(x=>{if(x.settings)S.settings=x.settings}); renderSettings(); ataView(); ataReport()};
$("atacheck").onclick=()=>ataReport();
// the Set up dialog asks which port first (only when the adapter has more than one); the other
// ports keep their settings, Undo covers all of them
async function ataAskSetup(s,rep,samePort){
  const ports=rep.ports||s.ata_ports||1; let n=Math.min(s.ata_port||1,ports);
  const ask=ports>1&&!samePort;
  const pr=dlg("Set up your phone adapter for the Dreamcast?","",[{t:"Set it up",v:true,pri:true},{t:"Cancel",v:false}]);
  const draw=()=>{
    $("atadb").innerHTML=(ask?`<div class="hint" style="margin-top:0"><b>Which phone port is the Dreamcast plugged into?</b></div>
      <div class="seg" style="margin:6px 0 12px;width:max-content;flex-wrap:wrap">${Array.from({length:ports},(_,i)=>`<button data-n="${i+1}" class="${i+1===n?"on":""}">Phone ${i+1}</button>`).join("")}</div>`:"")
      +changeList(s,rep.me,n);
    $("atadb").querySelectorAll(".seg button").forEach(b=>b.onclick=()=>{n=+b.dataset.n; draw()});
  };
  draw();
  if(!await pr) return false;
  if(n!==(s.ata_port||1)||ports!==s.ata_ports){
    const r=await ataApi("save",{ata_port:n,ata_ports:ports}); if(r.error){tell("Couldn't save",r.error); return false}
    S.settings=r.settings; ataView();
  }
  return true;
}
$("ataweb").onclick=()=>window.open("http://"+S.settings.ata_host+"/","_blank","noopener");
$("atachange").onclick=async()=>{ if(!await ask("Change adapter?","You'll pick the adapter again. The current one isn't changed.","Change","Cancel")) return;
  const r=await ataApi("save",{ata_host:"",ata_model:"",ata_profile:""}); if(r.settings) S.settings=r.settings; AT.pick=null; AT.found=[]; ataFound(); ataView()};
$("ataundo").onclick=()=>ataApply("undo");
const atalog=()=>{$("atalogsave").disabled=!$("atapass").value&&$("atauser").value.trim()===(S.settings.ata_user||"admin")};
$("atauser").oninput=atalog; $("atapass").oninput=atalog;
$("atalogsave").onclick=async()=>{
  const b={ata_user:$("atauser").value.trim()||"admin"}; if($("atapass").value) b.ata_pass=$("atapass").value;
  const r=await ataApi("save",b); if(r.error){tell("Couldn't save",r.error); return}
  S.settings=r.settings; $("atapass").value=""; $("atalogsave").disabled=true; ataView();
  $("atalogmsg").textContent="Checking…"; await ataReport();
  $("atalogmsg").textContent=AT.report&&AT.report.error?"":"Saved, the adapter accepted it."};
const atasound=()=>{$("atasound").disabled=($("atagain").value===String(S.settings.ata_gain)&&$("ataimp").value===S.settings.ata_impedance)};
$("atagain").onchange=atasound; $("ataimp").onchange=atasound;
$("atasound").onclick=async()=>{const r=await ataApi("save",{ata_gain:+$("atagain").value,ata_impedance:$("ataimp").value});
  if(r.error){tell("Couldn't save",r.error);return} S.settings=r.settings; $("atasound").disabled=true; await ataApply("setup",true); ataReport()};
$("ataspeed").onchange=()=>ataApi("save",{ata_down_max:+$("ataspeed").value}).then(r=>{if(r.settings)S.settings=r.settings});
document.querySelectorAll("[data-help]").forEach(b=>b.onclick=()=>{AT.help=true; ataView()});
$("atahelpx").onclick=()=>{AT.help=false; ataView()};
document.querySelector('#stabs button[data-p=ata]').addEventListener("click",()=>{ if(S.settings.ata_host&&!AT.report) ataReport() });

function connect(){
  const es=new EventSource("/events?t="+T);
  es.onmessage=e=>{
    const m=JSON.parse(e.data);
    if(m.type==="snapshot"){
      $("legacyrow").style.display=m.legacy_available?"flex":"none";
      S=m; showId(); renderSettings(); renderPlayers();
      $("log").textContent=""; m.log.forEach(addLog);
      ["game","modem","speed","lookup","dcnow","fixes","discord","logfile"].forEach(k=>setInfo(k,m.info[k])); vmuHint();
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
  const r=await api("/api/start",{}); if(r.need_password) askPassword("Enter your password to start DreamDial.");
};
// In-page replacements for the browser's alert()/confirm(), which show "127.0.0.1 says".
function ask(title,msg,ok="OK",cancel="Cancel"){
  return new Promise(res=>{
    $("askt").textContent=title; $("askm").textContent=msg||"";
    $("askok").textContent=ok; $("askno").textContent=cancel||""; $("askno").style.display=cancel?"":"none";
    const done=v=>{$("ask").classList.remove("on"); document.removeEventListener("keydown",key,true); res(v)};
    const key=e=>{if(e.key==="Escape"){e.preventDefault();done(false)} else if(e.key==="Enter"){e.preventDefault();done(true)}};
    $("askok").onclick=()=>done(true); $("askno").onclick=()=>done(false);
    document.addEventListener("keydown",key,true);
    $("ask").classList.add("on"); setTimeout(()=>$("askok").focus(),30);
  });
}
const tell=(title,msg)=>ask(title,msg,"OK",null);
// No browser right-click menu (Back, Reload, Inspect...) except where copy/paste is useful.
document.addEventListener("contextmenu",e=>{if(!e.target.closest("input,textarea,.screen")) e.preventDefault()});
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

const friendSet=()=>new Set((S.settings.friends||[]).map(x=>x.toLowerCase()));
function toggleFriend(name){
  const f=(S.settings.friends||[]).filter(x=>x.toLowerCase()!==name.toLowerCase());
  if(f.length===(S.settings.friends||[]).length) f.push(name);
  S.settings.friends=f; api("/api/settings",{friends:f}); renderPlayers();
}
function renderPlayers(err){
  const box=$("players"), fr=friendSet();
  const arr=[...(PL[list]||[])].sort((a,b)=>fr.has(b.name.toLowerCase())-fr.has(a.name.toLowerCase()));
  $("seg-on").textContent="Online · "+PL.online.length; $("seg-off").textContent="Offline · "+PL.offline.length;
  if(err){box.innerHTML='<div class="empty">Couldn\'t load the list</div>'; return}
  if(!arr.length){box.innerHTML=`<div class="empty">${list==="online"?"Nobody online right now":"No one here"}</div>`; return}
  box.innerHTML="";
  arr.forEach(p=>{
    const mine=me.has(p.name.toLowerCase()), isFr=fr.has(p.name.toLowerCase()), d=document.createElement("div");
    d.className="p"+(mine?" me":"")+(isFr?" fr":""); d.title="Show "+p.name+"'s player card"; d.onclick=()=>openPlayer(p.name);
    const dot=document.createElement("span"); dot.className="dot"+(list==="online"?" on":"");
    const av=document.createElement("img"); av.className="av"; av.src=p.avatar||""; av.onerror=()=>av.style.visibility="hidden";
    const t=document.createElement("div"); t.style.minWidth="0";
    const nr=document.createElement("div"); nr.className="nr";
    const n=document.createElement("div"); n.className="n"; n.textContent=p.name+(mine?"  · you":""); nr.append(n);
    if(p.flag){const f=document.createElement("span"); f.className="fl"; f.textContent=p.flag; nr.append(f)}
    if(isFr){const f=document.createElement("span"); f.className="st"; f.textContent="★"; f.title="Friend"; nr.append(f)}
    if(p.level){const l=document.createElement("span"); l.className="lv"; l.textContent=p.level; nr.append(l)}
    const a=document.createElement("div"); a.className="a"; a.textContent=p.activity;
    t.append(nr,a); d.append(dot,av,t);
    if(p.cover){const c=document.createElement("img"); c.className="cv"; c.src=p.cover; c.title=(p.recent&&p.recent[0]&&p.recent[0].name)||""; c.onerror=()=>c.remove(); d.append(c)}
    box.append(d);
  });
}
const LEVELS=["Newbie","Occasional Gamer","Enthusiastic Gamer","Addict","Heroic Player","Frickin' Jedi!","Master of the Universe"];
function findPlayer(name){const k=name.toLowerCase(); for(const l of ["online","offline"]){const p=PL[l].find(x=>x.name.toLowerCase()===k); if(p) return [p,l==="online"]} return [null,false]}
function gameFor(id){return (GL.games||[]).find(g=>g.id===id||(g.dcnow||[]).includes(id))}
function bigAvatar(u){return u?u.split("?")[0]+"?s=208":""}
function isoDay(d){return d.getFullYear()+"-"+String(d.getMonth()+1).padStart(2,"0")+"-"+String(d.getDate()).padStart(2,"0")}
function openPlayer(name){
  const [p,on]=findPlayer(name); if(!p) return;
  if(!(GL.games||[]).length&&!openPlayer.tried){openPlayer.tried=1; loadGames().then(()=>{if($("pmodal").classList.contains("on")) openPlayer(name)})}
  const mine=me.has(p.name.toLowerCase()), isFr=friendSet().has(p.name.toLowerCase()), rank=p.rank||0;
  const pips=Array.from({length:7},(_,i)=>`<i class="${i<rank?"f":""}"></i>`).join("");
  const lvl=p.level?`<div class="lvl" title="Dreamcast Now levels: ${esc(LEVELS.join(" › "))}"><b>${esc(p.level)}</b>${rank?`<span class="pips">${pips}</span><span class="nx">${rank<7?"Next: "+esc(LEVELS[rank]):"Top level!"}</span>`:""}</div>`:"";
  const recent=(p.recent||[]).map((r,i)=>{const g=gameFor(r.id), nm=(g&&g.name)||r.name||r.id;
    return `<div data-g="${esc(g?g.id:"")}" title="${esc(nm)}"><div class="cov">${coverHtml({name:nm,cover:r.cover})}${on&&i===0?'<span class="now">NOW</span>':""}</div><div class="nm">${esc(nm)}</div></div>`}).join("");
  // 30-day strip from this PC's own history
  const since=PL.tracking_since?new Date(PL.tracking_since+"T00:00"):new Date(), days=new Set(p.days||[]), today=new Date(new Date().toDateString());
  let cells="", tracked=0;
  for(let i=29;i>=0;i--){const d=new Date(today); d.setDate(d.getDate()-i); const k=isoDay(d), na=d<since; if(!na) tracked++;
    cells+=`<i class="${days.has(k)?"on":na?"na":""}${i===0?" td":""}" title="${esc(fmtDay(d))}${na?" (not counted yet)":days.has(k)?": played":""}"></i>`}
  const gd=p.games_days||{}, fav=Object.keys(gd).sort((a,b)=>gd[b]-gd[a])[0], favName=fav?((gameFor(fav)||{}).name||((p.recent||[]).find(r=>r.id===fav)||{}).name||fav):"";
  const nd=(p.days||[]).length;
  const note=nd?`<b>Played on ${nd} of the last ${tracked} day${tracked===1?"":"s"}</b>${favName?` · mostly <b>${esc(favName)}</b>`:""}`
    :`<span class="m">This PC hasn't seen ${esc(p.name)} play yet.</span>`;
  $("pmbody").innerHTML=`<div class="pmh"><img class="bav" src="${esc(bigAvatar(p.avatar))}" alt="" onerror="this.style.visibility='hidden'"><div style="min-width:0">
      <h3>${esc(p.name)}${p.flag?`<span>${esc(p.flag)}</span>`:""}${mine?'<span class="you">You</span>':""}</h3>${lvl}
      <div class="pst"><span class="dot${on?" on":""}"></span>${esc(on?(p.activity||"Online"):(p.activity||"Offline"))}</div>
      ${mine?"":`<div class="pact"><button class="btn${isFr?" fr":""}" id="pfr">${isFr?"★ Friend":"☆ Add to friends"}</button></div>`}</div></div>
    <div class="pmb">${recent?`<div class="psec">Recent games</div><div class="prec">${recent}</div>`:""}
      <div class="psec">Last 30 days<span>${tracked<30?"counted while DreamDial is open":""}</span></div><div class="strip">${cells}</div>
      <div class="pnote">${note}</div></div>`;
  $("pmodal").classList.add("on");
  if($("pfr")) $("pfr").onclick=()=>{toggleFriend(p.name); openPlayer(p.name)};
  $("pmbody").querySelectorAll(".prec [data-g]").forEach(d=>d.onclick=()=>{if(d.dataset.g){closePlayer(); openGame(d.dataset.g)}});
}
function closePlayer(){$("pmodal").classList.remove("on")}
$("pmx").onclick=closePlayer; $("pmodal").onclick=e=>{if(e.target===$("pmodal")) closePlayer()};
document.addEventListener("keydown",e=>{if(e.key==="Escape") closePlayer()});
function gamePlayers(g){
  const ids=new Set([g.id,...(g.dcnow||[])]), out=[];
  for(const [l,on] of [["online",true],["offline",false]]) for(const p of PL[l]||[]){
    const r=(p.recent||[]).map(x=>x.id);
    if(on?ids.has(r[0]):(r.some(x=>ids.has(x))||Object.keys(p.games_days||{}).some(x=>ids.has(x)))) out.push([p,on&&ids.has(r[0])]);
  }
  const fr=friendSet(), un=n=>/^unnamed_/i.test(n);
  return out.sort((a,b)=>(b[1]-a[1])||(fr.has(b[0].name.toLowerCase())-fr.has(a[0].name.toLowerCase()))||(un(a[0].name)-un(b[0].name)));
}
async function loadPlayers(){
  const r=await api("/api/players").catch(e=>({error:String(e)}));
  if(r.error){renderPlayers(true); return}
  PL={online:r.online||[],offline:r.offline||[],tracking_since:r.tracking_since||""}; renderPlayers();
  if(gpage==="me"&&MY) renderMe();
}
document.querySelectorAll(".seg button[data-l]").forEach(b=>b.onclick=()=>{
  list=b.dataset.l; document.querySelectorAll(".seg button[data-l]").forEach(x=>x.classList.toggle("on",x===b)); renderPlayers();
});
loadPlayers(); setInterval(loadPlayers,60000);
let sylUrl="https://sylverant.net/";
function sylDown(down){
  $("syldown").hidden=!down; $("syldown").style.display=down?"flex":"none"; $("sylframe").style.display=down?"none":"";
}
async function openSyl(url){       // check the site answers first: a frame that can't load just stays blank
  sylUrl=url;
  const r=await api("/api/sylverant").catch(e=>({error:String(e)}));
  if(r.error){sylDown(true); return}
  sylDown(false); $("sylframe").src=url;
}
async function loadSylverant(){
  const r=await api("/api/sylverant").catch(e=>({error:String(e)})), el=$("syl");
  if(r.error){el.textContent="Sylverant: status unavailable"; $("sylcount").textContent=""; return}
  if(!$("syldown").hidden) openSyl(sylUrl);      // it's back
  const ships=r.ships.filter(x=>x[1]>0).map(x=>`${x[0]} ${x[1]}`).join(" · ");
  el.innerHTML=`<b>Sylverant (PSO):</b> ${r.total} hunter${r.total===1?"":"s"} online${ships?" - "+ships:""}`;
  $("sylcount").innerHTML=el.innerHTML;
}
loadSylverant(); setInterval(loadSylverant,60000);
document.querySelectorAll("[data-syl]").forEach(b=>b.onclick=()=>openSyl(b.dataset.syl));
$("sylretry").onclick=()=>openSyl(sylUrl);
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
    b("Delete","Delete from this PC",async()=>{ if(!await ask("Delete this save?",`${s.vmu_name} (${t.textContent}) will be removed from this PC.`,"Delete","Cancel")) return;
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
  if(r.errors&&r.errors.length) tell("Some files weren't added",(r.added.length?`Added ${r.added.length}. `:"")+"Couldn't add:\n"+r.errors.join("\n"));
}
$("vadd").onclick=()=>$("vfile").click();
$("vfile").onchange=()=>{importFiles($("vfile").files); $("vfile").value=""};
$("vfolder").onclick=()=>api("/api/vmu/folder",{}).then(r=>{if(!r.ok) tell("VMU saves folder",r.dir)});
(()=>{const g=$("vgrid");
  g.ondragover=e=>{e.preventDefault(); g.classList.add("drop")};
  g.ondragleave=e=>{if(!g.contains(e.relatedTarget)) g.classList.remove("drop")};
  g.ondrop=e=>{e.preventDefault(); g.classList.remove("drop"); importFiles(e.dataTransfer.files)};
})();
loadVmu();

// ---- My play ----
let MY=null;
function fmtDur(s){s=Math.round(s/60); if(s<1) return "<1m"; const h=Math.floor(s/60), m=s%60; return h?`${h}h ${String(m).padStart(2,"0")}m`:`${m}m`}
const nrm=x=>(x||"").toLowerCase().replace(/&/g,"and").replace(/[^a-z0-9]/g,"");
function myGame(e){ // a session / game total -> {name, cover, id}
  const g=(e.gid&&gameFor(e.gid))||(GL.games||[]).find(x=>[x.name,...(x.aka||[])].some(n=>nrm(n)===nrm(e.game)));
  return {name:e.game||(g&&g.name)||"Unknown game", cover:(g&&g.cover)||(e.gid?GAMES_COVER(e.gid):""), id:g?g.id:""};
}
const GAMES_COVER=id=>`https://dreamcast.online/static/img/games/covers/US/${encodeURIComponent(id)}.jpg`;
function myFor(g){ if(!MY) return null; const ids=new Set([g.id,...(g.dcnow||[])]);
  const hit=MY.games.filter(x=>(x.gid&&ids.has(x.gid))||[g.name,...(g.aka||[])].some(n=>nrm(n)===nrm(x.game)||nrm(x.game).startsWith(nrm(n))));
  return hit.length?{secs:hit.reduce((a,x)=>a+x.secs,0),sessions:hit.reduce((a,x)=>a+x.sessions,0),last:Math.max(...hit.map(x=>x.last))}:null}
async function loadMe(){
  const r=await api("/api/playtime").catch(e=>null); if(!r) return;
  MY=r; if(!(GL.games||[]).length) await loadGames(); renderMe();
}
let meMonth=new Date(new Date().getFullYear(),new Date().getMonth(),1), meSel=null, meView=localStorage.getItem("meview")||"month";
const hm=secs=>{const m=Math.round((secs||0)/60); return Math.floor(m/60)+":"+String(m%60).padStart(2,"0")};
function meSessions(){ // local day -> sessions (oldest first)
  const by={}; for(const x of (MY&&MY.recent)||[]){const k=isoDay(new Date(x.start*1000)); (by[k]=by[k]||[]).unshift(x)} return by}
function seRow(x){const m=myGame(x), d=new Date(x.start*1000), sp=parseInt(x.speed)||0;
  const h=d.getHours()+d.getMinutes()/60, w=Math.max(.8,100*x.secs/86400);
  return `<div class="se"${m.id?` data-id="${esc(m.id)}"`:""}><img src="${esc(m.cover)}" alt="" onerror="this.style.visibility='hidden'"><div class="nm">${esc(m.name)}
    <div class="sb">${esc(fmtTime(d))}${sp?" · "+(sp/1000).toFixed(1).replace(/\.0$/,"")+"k":""}${x.how==="dropped"?' · <span class="dr">dropped</span>':""}</div></div>
    <div class="tl" title="${esc(fmtTime(d))} – ${esc(fmtTime(new Date(x.end*1000)))}"><i class="${x.how==="dropped"?"x":""}" style="left:${(100*h/24).toFixed(2)}%;width:${Math.min(w,100-100*h/24).toFixed(2)}%"></i></div><b class="d">${fmtDur(x.secs)}</b></div>`}
const AXIS='<div class="axis"><span></span><span></span><div><span>12a</span><span>6a</span><span>12p</span><span>6p</span><span>12a</span></div><span></span></div>';
function dayBlock(k,ss){const d=new Date(k+"T00:00"), today=isoDay(new Date());
  return `<div class="dh">${k===today?"Today":esc(fmtDay(d))}<span>${fmtDur(ss.reduce((a,x)=>a+x.secs,0))}</span></div>${ss.map(seRow).join("")}`}
function monthCells(){const y=meMonth.getFullYear(), mo=meMonth.getMonth(), first=new Date(y,mo,1), start=new Date(first); start.setDate(1-first.getDay());
  const out=[]; for(let d=new Date(start); out.length<42; d.setDate(d.getDate()+1)){ if(out.length%7===0&&d.getMonth()!==mo&&out.length>=28) break; out.push(new Date(d)) } return out}
function renderMe(){
  const r=MY||{games:[],recent:[],days:{},count:0}, lg=r.longest;
  $("melcd").innerHTML=`<div class="big"><span>ALL TIME</span><b>${hm(r.total)}</b></div>`+
    [["This week",hm(r.week)],["Last 30 days",hm(r.month)],["Sessions",r.count||0],["Longest",lg?hm(lg.secs):"-"],
     ["Consecutive days",r.consecutive||0],["Top speed",r.top_speed?(r.top_speed/1000).toFixed(1).replace(/\.0$/,"")+"K":"-"]]
    .map(([t,v])=>`<div class="lr"><span>${esc(t)}</span><b>${esc(v)}</b></div>`).join("");
  document.querySelectorAll("#meview button").forEach(b=>b.classList.toggle("on",b.dataset.v===meView));
  $("metitle").textContent=meMonth.toLocaleDateString([], {month:"long",year:"numeric"});
  const by=meSessions(), today=isoDay(new Date()), mo=meMonth.getMonth(), cells=monthCells();
  if(!r.count){
    $("mebody").innerHTML=`<div class="meempty"><b>No play time yet</b>Start DreamDial and play online. Every session shows up here: which game, how long, and when.</div>`;
  } else if(meView==="month"){
    if(!meSel||new Date(meSel+"T00:00").getMonth()!==mo){ // default: today, else the last day played this month
      const inMo=Object.keys(by).filter(k=>new Date(k+"T00:00").getMonth()===mo&&new Date(k+"T00:00").getFullYear()===meMonth.getFullYear()).sort();
      meSel=(by[today]&&new Date().getMonth()===mo)?today:(inMo.pop()||null)}
    const head=["S","M","T","W","T","F","S"].map(x=>`<div class="hd">${x}</div>`).join("");
    const grid=cells.map(d=>{const k=isoDay(d), v=r.days[k]||0, gs=[...new Map((by[k]||[]).map(x=>{const m=myGame(x); return [m.name,m]})).values()].slice(0,3);
      return `<div class="d${d.getMonth()!==mo?" o":""}${v?" pl":""}${k===today?" td":""}${k===meSel?" sel":""}" data-k="${k}" title="${esc(fmtDay(d))}${v?": "+fmtDur(v):""}">${d.getDate()}${v?`<small>${fmtDur(v)}</small>`:""}${gs.map((m,i)=>`<img src="${esc(m.cover)}" alt="" style="left:${5+i*24}px" onerror="this.remove()">`).join("")}</div>`}).join("");
    $("mebody").innerHTML=`<div class="mcal">${head}${grid}</div><div class="meday">${meSel&&by[meSel]?AXIS+dayBlock(meSel,by[meSel]):'<div class="msg" style="padding-top:8px">Pick a day you played to see its sessions.</div>'}</div>`;
    $("mebody").querySelectorAll(".mcal .d").forEach(c=>c.onclick=()=>{meSel=c.dataset.k; const d=new Date(meSel+"T00:00");
      if(d.getMonth()!==mo) meMonth=new Date(d.getFullYear(),d.getMonth(),1); renderMe()});
  } else {
    const days=Object.keys(by).sort().reverse();
    const mx=Math.max(1,...Object.values(r.days));
    const mini=["S","M","T","W","T","F","S"].map(x=>`<span class="hd">${x}</span>`).join("")+cells.map(d=>{const k=isoDay(d), v=r.days[k]||0, l=v?Math.min(4,1+Math.floor(3.999*v/mx)):0;
      return `<i class="${d.getMonth()!==mo?"o ":""}${l?"l"+l+" ":""}${k===today?"td":""}" data-k="${k}" title="${esc(fmtDay(d))}${v?": "+fmtDur(v):""}">${d.getDate()}</i>`}).join("");
    const rank=r.games.slice(0,5).map((x,i)=>{const m=myGame(x); return `<div class="rk"${m.id?` data-id="${esc(m.id)}"`:""}><span class="x">${i+1}</span><img src="${esc(m.cover)}" alt="" onerror="this.style.visibility='hidden'"><span class="n">${esc(m.name)}</span><b>${fmtDur(x.secs)}</b></div>`}).join("");
    $("mebody").innerHTML=`<div class="melist"><div>${AXIS}${days.map(k=>`<div data-day="${k}">${dayBlock(k,by[k])}</div>`).join("")}</div>
      <div><div class="mmini">${mini}</div><div class="psec" style="margin-top:14px">Most played</div>${rank}</div></div>`;
    $("mebody").querySelectorAll(".mmini i[data-k]").forEach(c=>c.onclick=()=>{const t=$("mebody").querySelector(`[data-day="${c.dataset.k}"]`); if(t) t.scrollIntoView({block:"start",behavior:"smooth"})});
  }
  $("mebody").querySelectorAll("[data-id]").forEach(c=>c.onclick=()=>openGame(c.dataset.id));
  // you
  const mine=[...PL.online,...PL.offline].find(p=>me.has(p.name.toLowerCase()));
  if(mine){const pips=Array.from({length:7},(_,i)=>`<i class="${i<(mine.rank||0)?"f":""}"></i>`).join("");
    $("mecard").innerHTML=`<div class="mecard" title="Open your player card"><img src="${esc(bigAvatar(mine.avatar))}" alt="" onerror="this.style.visibility='hidden'"><div style="min-width:0">
      <div class="n">${esc(mine.name)} ${esc(mine.flag||"")}</div>${mine.level?`<div class="lv">${esc(mine.level)}</div><span class="pips">${pips}</span>`:""}</div></div>`;
    $("mecard").firstChild.onclick=()=>openPlayer(mine.name);
  } else $("mecard").innerHTML=`<div class="mecard" style="cursor:default"><div class="msg">${S.settings.username?esc(S.settings.username)+" isn't on Dreamcast Now's list right now.":"Set your name in Settings › Online profiles to see your player card here."}</div></div>`;
  // friends
  const fr=S.settings.friends||[]; $("mefrn").textContent=fr.length?String(fr.length):"";
  const box=$("mefriends"); box.innerHTML="";
  if(!fr.length) box.innerHTML='<div class="msg" style="padding:2px 0 4px">Star players on their card (☆ Add to friends) to keep them here.</div>';
  fr.map(n=>{const [p,on]=findPlayer(n); return [n,p,on]}).sort((a,b)=>(b[2]-a[2])||(!!b[1]-!!a[1])).forEach(([n,p,on])=>{
    const d=document.createElement("div"); d.className="p fr";
    d.innerHTML=`<span class="dot${on?" on":""}"></span><img class="av" src="${esc(p?p.avatar:"")}" alt="" onerror="this.style.visibility='hidden'"><div style="min-width:0"><div class="n">${esc(n)} ${esc(p&&p.flag||"")}</div><div class="a">${esc(p?p.activity:"Not seen this week")}</div></div>`;
    if(p) d.onclick=()=>openPlayer(n); else d.style.cursor="default";
    box.append(d);
  });
}
$("meprev").onclick=()=>{meMonth=new Date(meMonth.getFullYear(),meMonth.getMonth()-1,1); renderMe()};
$("menext").onclick=()=>{meMonth=new Date(meMonth.getFullYear(),meMonth.getMonth()+1,1); renderMe()};
document.querySelectorAll("#meview button").forEach(b=>b.onclick=()=>{meView=b.dataset.v; localStorage.setItem("meview",meView); renderMe()});
// ---- Games ----
let GL={games:[]}, EV=[], evAt=0, gfilter="online", gper="week", gmode=localStorage.getItem("gmode")||"grid", gtimer=null;
const STATUS_RANK={online:0,wip:1,offline:2}, esc=x=>String(x==null?"":x).replace(/[&<>"]/g,c=>({"&":"&amp;","<":"&lt;",">":"&gt;",'"':"&quot;"}[c]));
const PH_COLORS=["#c0532b","#2f6fd0","#1f8a70","#8e44ad","#b8860b","#c0392b","#16738f","#6d4c41"];
function phColor(n){let h=0; for(const c of n) h=(h*31+c.charCodeAt(0))>>>0; return `linear-gradient(140deg,${PH_COLORS[h%8]},${PH_COLORS[(h>>3)%8]})`}
function coverHtml(g){
  const ph=`<div class="ph" style="background:${phColor(g.name)}">${esc(g.name)}</div>`;
  return g.cover?`${ph}<img src="${esc(g.cover)}" alt="" onerror="this.remove()">`:ph;
}
function openExt(url){ if(/^https?:\/\//.test(url)) window.open(url,"_blank","noopener") }
document.addEventListener("click",e=>{const a=e.target.closest("a[data-ext]"); if(a){e.preventDefault(); openExt(a.href)}});
function nextEventFor(id){const now=Date.now(); return EV.find(e=>e.game===id&&!e.tba&&new Date(e.end)>now)}
function fmtTime(d){return d.toLocaleTimeString([], {hour:"numeric",minute:"2-digit"})}
function fmtDay(d){return d.toLocaleDateString([], {weekday:"short",month:"short",day:"numeric"})}
function evWhen(e){const d=new Date(e.start), now=new Date();
  if(d<=now) return "On now";
  const days=Math.round((new Date(d.toDateString())-new Date(now.toDateString()))/864e5);
  return (days===0?"Tonight ":days===1?"Tomorrow ":d.toLocaleDateString([], {weekday:"short"})+" ")+fmtTime(d)}
function trackedDays(){ if(!GL.tracking_since) return 0; return Math.min(30,Math.floor((Date.now()-new Date(GL.tracking_since+"T00:00"))/864e5)+1) }
function perLabel(){ if(gper==="week") return "this week"; const n=trackedDays(); return n>=30?"this month":n>1?`in ${n} days`:"today" }
function statText(g){ const n=g[gper]||0; return g.status==="online"?(n?`${n} player${n===1?"":"s"} ${perLabel()}`:""):(g.status==="wip"?"Being revived":"") }
function card(g,rank){
  const ev=nextEventFor(g.id), off=g.status==="offline";
  return `<div class="gc${off?" off":""}" data-id="${esc(g.id)}"><div class="cov">${coverHtml(g)}
    ${rank?`<span class="badge rank">${rank}</span>`:""}${g.now?`<span class="badge live">● ${g.now} playing</span>`:""}
    ${off?'<span class="badge offb">OFFLINE</span>':ev?`<span class="badge ev">${esc(evWhen(ev))}</span>`:""}</div>
    <div class="nm">${esc(g.name)}</div><div class="gn">${esc(g.genre||"")}${g.players?" · "+g.players+"P":""}</div><div class="st">${esc(statText(g))}</div></div>`;
}
function row(g){
  const ev=nextEventFor(g.id), off=g.status==="offline";
  const meta=[g.genre,g.players?g.players+" players":"",g.net,g.host].filter(Boolean).join(" · ");
  return `<div class="gl-row${off?" off":""}" data-id="${esc(g.id)}"><div class="cov">${coverHtml(g)}</div>
    <div class="bd"><div class="nm">${esc(g.name)}</div><div class="mt">${off?'<span class="pill off">OFFLINE</span>':ev?`<span class="pill ev">${esc(evWhen(ev))}</span>`:""}${esc(meta)}</div></div>
    <div class="pop">${g.now?`<b>● ${g.now} playing</b><br>`:""}${esc(statText(g))}</div></div>`;
}
function renderGames(){
  const q=$("gsearch").value.trim().toLowerCase(), all=GL.games||[];
  document.querySelectorAll("#gseg button").forEach(b=>{
    const n=all.filter(g=>b.dataset.f==="all"||g.status===b.dataset.f).length;
    b.textContent=b.textContent.split(" · ")[0]+" · "+n; b.style.display=(b.dataset.f==="wip"&&!n)?"none":""});
  document.querySelectorAll("#gview button").forEach(b=>b.classList.toggle("on",b.dataset.m===gmode));
  const pm=$("gper").querySelector('[data-p="month"]'), td=trackedDays(); pm.textContent=td>=30?"This month":td>1?`Last ${td} days`:"Today";
  let arr=all.filter(g=>(gfilter==="all"||g.status===gfilter)&&(!q||[g.name,g.genre||"",...(g.aka||[])].some(n=>n.toLowerCase().includes(q))));
  const byPop=(a,b)=>((a.kind==="app")-(b.kind==="app"))||(b.now-a.now)||(b[gper]-a[gper])||(b.week-a.week)||(STATUS_RANK[a.status]-STATUS_RANK[b.status])||a.name.localeCompare(b.name);
  arr.sort(gfilter==="online"?byPop:(a,b)=>(STATUS_RANK[a.status]-STATUS_RANK[b.status])||a.name.localeCompare(b.name));
  const showTop=gfilter==="online"&&!q&&GL.popularity;
  $("gtop").style.display=$("gallt").style.display=showTop?"":"none";
  if(showTop){
    const top=all.filter(g=>g.status==="online"&&g.kind!=="app"&&g[gper]>0).sort((a,b)=>(b[gper]-a[gper])||(b.now-a.now)).slice(0,6);
    $("toprow").innerHTML=top.map((g,i)=>card(g,i+1)).join("")||'<div class="empty" style="padding:20px">No one played yet</div>';
    $("gnote").textContent=gper==="month"&&td<30?`This PC has counted ${td} day${td===1?"":"s"} so far; it adds up while DreamDial is open`:"Players seen on Dreamcast Now";
  }
  const g=$("ggrid"); g.classList.toggle("list",gmode==="list");
  g.innerHTML=arr.length?arr.map(x=>gmode==="list"?row(x):card(x)).join(""):`<div class="empty" style="grid-column:1/-1">${q?"No game matches":"No games here"}</div>`;
  document.querySelectorAll("#gp-games [data-id]").forEach(c=>c.onclick=()=>openGame(c.dataset.id));
  $("gfoot").textContent=(GL.popularity?"Player counts from Dreamcast Now":"Dreamcast Now unreachable: no player counts")+(GL.updated?" · games list from "+GL.updated:"");
}
function openGame(id){
  const g=(GL.games||[]).find(x=>x.id===id); if(!g) return;
  const evs=EV.filter(e=>e.game===id&&!e.tba&&new Date(e.end)>new Date()).slice(0,4);
  const st={online:'<span class="on">Online</span>',wip:'<span>Being revived</span>',offline:'<span class="off">Offline</span>'}[g.status]||"";
  const td=trackedDays();
  $("gmbody").innerHTML=`<div class="gmh"><div class="cov">${coverHtml(g)}</div><div style="min-width:0">
      <h3>${esc(g.name)}</h3><div class="gn">${esc(g.genre||"")}</div>
      <div class="chips">${st}${g.players?`<span>${g.players} players</span>`:""}${g.net?`<span>${esc(g.net)}</span>`:""}${g.host?`<span>Server: ${esc(g.host)}</span>`:""}</div>
      ${g.features?`<div class="msg">${esc(g.features)}</div>`:""}${g.note?`<div class="msg" style="margin-top:4px">${esc(g.note)}</div>`:""}</div></div>
    ${g.status!=="offline"?`<div class="gstats"><div><b>${g.now||0}</b>playing now</div><div><b>${g.day||0}</b>today</div><div><b>${g.week||0}</b>this week</div><div><b>${g.month||0}</b>${td>=30?"this month":td>1?"last "+td+" days":"today"}</div></div>`:""}
    ${(()=>{const m=myFor(g); return m?`<div class="myline">You played <b>${fmtDur(m.secs)}</b> over ${m.sessions} session${m.sessions===1?"":"s"} · last on ${esc(fmtDay(new Date(m.last*1000)))}</div>`:""})()}
    ${(()=>{const gp=gamePlayers(g).slice(0,14); return gp.length?`<div class="psec" style="margin-top:12px">Players seen recently</div><div class="gpl" style="margin-top:0">${gp.map(([p,on])=>`<div data-pl="${esc(p.name)}">${on?'<span class="on"></span>':""}<img src="${esc(p.avatar)}" alt="" onerror="this.style.visibility='hidden'">${esc(p.name)}</div>`).join("")}</div>`:""})()}
    ${evs.length?`<div class="gmev">${evs.map(e=>`<div data-s="${esc(e.start)}"><b>${esc(new Date(e.start)<=new Date()?"On now":fmtDay(new Date(e.start))+", "+fmtTime(new Date(e.start)))}</b> · ${esc(e.title)}</div>`).join("")}</div>`:""}`;
  $("gmodal").classList.add("on");
  $("gmbody").querySelectorAll("[data-pl]").forEach(d=>d.onclick=()=>{closeGame(); openPlayer(d.dataset.pl)});
  $("gmbody").querySelectorAll(".gmev div").forEach(d=>d.onclick=()=>{closeGame(); showCalDay(new Date(d.dataset.s))});
}
function closeGame(){$("gmodal").classList.remove("on")}
$("gmx").onclick=closeGame; $("gmodal").onclick=e=>{if(e.target===$("gmodal")) closeGame()};
document.addEventListener("keydown",e=>{if(e.key==="Escape") closeGame()});
async function loadGames(){
  const r=await api("/api/games").catch(e=>null);
  if(r&&r.games){GL=r; renderGames()}
  else $("ggrid").innerHTML='<div class="empty">Couldn\'t load the games list</div>';
}
async function loadEvents(){
  evAt=Date.now();
  const r=await api("/api/events").catch(e=>({}));
  EV=r.events||[]; renderGames();
}
$("gsearch").oninput=renderGames;
document.querySelectorAll("#gseg button").forEach(b=>b.onclick=()=>{
  gfilter=b.dataset.f; document.querySelectorAll("#gseg button").forEach(x=>x.classList.toggle("on",x===b)); renderGames()});
document.querySelectorAll("#gper button").forEach(b=>b.onclick=()=>{
  gper=b.dataset.p; document.querySelectorAll("#gper button").forEach(x=>x.classList.toggle("on",x===b)); renderGames()});
document.querySelectorAll("#gview button").forEach(b=>b.onclick=()=>{gmode=b.dataset.m; localStorage.setItem("gmode",gmode); renderGames()});
let gpage="games";
function showGPage(p){
  gpage=p; localStorage.setItem("gpage",p); document.querySelectorAll("#gtabs button").forEach(x=>x.classList.toggle("on",x.dataset.p===p));
  document.querySelectorAll(".gpage").forEach(x=>x.classList.toggle("on",x.id==="gp-"+p));
  if(p==="cal") renderCal();
  if(p==="me") loadMe();
}
document.querySelectorAll("#gtabs button").forEach(b=>b.onclick=()=>showGPage(b.dataset.p));
{const p=localStorage.getItem("gpage"); showGPage(p&&$("gp-"+p)?p:"me"); if(gpage!=="me") loadMe()}

// ---- Calendar ----
let calMonth=new Date(new Date().getFullYear(),new Date().getMonth(),1), calSel=new Date(new Date().toDateString()), CAL={}, calList=[];
const SERIES={"Game Night":"#f0661c","Game Night UK":"#2f6fd0","Fraggin' Friday":"#c0392b","Phantasy Star Online":"#1f8a70"};
const EXTRA=["#8e44ad","#b8860b","#16738f","#6d4c41"];
const series=e=>e.title.split(":")[0].trim();
function seriesColor(name){ if(SERIES[name]) return SERIES[name]; let h=0; for(const c of name) h=(h*31+c.charCodeAt(0))>>>0; return EXTRA[h%EXTRA.length]}
function evLabel(e){ if(e.tba) return series(e)+" · TBA"; return e.title.includes(":")?e.title.split(":").slice(1).join(":").trim():e.title}
function gridStart(m){const d=new Date(m); d.setDate(1-d.getDay()); return d}
function shortTime(d){return fmtTime(d).replace(":00","").replace(/\s?([AP])\.?M\.?/i,(x,p)=>p.toLowerCase())}
async function loadCal(m){
  const key=m.toISOString(); if(CAL[key]&&Date.now()-CAL[key].at<600000) return CAL[key].events;
  const a=gridStart(m), b=new Date(a); b.setDate(a.getDate()+42);
  const r=await api(`/api/events?from=${encodeURIComponent(a.toISOString())}&to=${encodeURIComponent(b.toISOString())}`).catch(e=>({error:String(e)}));
  if(r.error&&!(r.events||[]).length) return null;
  CAL[key]={at:Date.now(),events:r.events||[]}; return CAL[key].events;
}
function dayKey(d){return d.getFullYear()+"-"+(d.getMonth()+1)+"-"+d.getDate()}
function fitCells(){   // hide the chips that don't fit a day box, say "+N more" instead
  document.querySelectorAll("#calgrid .cell").forEach(c=>{
    const chips=[...c.querySelectorAll(".chip")]; chips.forEach(x=>x.style.display="");
    let more=c.querySelector(".more"); if(more) more.remove();
    c.classList.remove("tight");
    if(c.scrollHeight>c.clientHeight+1) c.classList.add("tight");   // first: one line per event
    let hidden=0;
    while(c.scrollHeight>c.clientHeight+1 && hidden<chips.length){
      chips[chips.length-1-hidden].style.display="none"; hidden++;
      more=c.querySelector(".more")||c.appendChild(Object.assign(document.createElement("div"),{className:"more"}));
      more.textContent=`+${hidden} more`;
    }
  });
}
async function renderCal(){
  const m=calMonth, key=m.toISOString(); $("caltitle").textContent=m.toLocaleDateString([], {month:"long",year:"numeric"});
  drawCal(m, CAL[key]?CAL[key].events:[]);          // the month right away; events fill in when they arrive
  if(!CAL[key]) $("dayev").innerHTML='<div class="empty">Loading events…</div>';
  const evs=await loadCal(m);
  if(m!==calMonth) return;
  if(!evs){$("dayev").innerHTML='<div class="empty">Couldn\'t reach the Dreamcast Live calendar (no internet, or the site is down). Events show up here when it\'s back.</div>'; return}
  drawCal(m, evs);
}
function drawCal(m, evs){
  const grid=$("calgrid"), now=new Date();
  calList=evs.filter(e=>!(e.tba&&new Date(e.end)<now));       // past "TBA" repeats: we don't know what happened
  const byDay={}; calList.forEach(e=>{const k=dayKey(new Date(e.start)); (byDay[k]=byDay[k]||[]).push(e)});
  const start=gridStart(m), today=dayKey(now), seen=new Set(); let html="";
  for(let i=0;i<42;i++){
    const d=new Date(start); d.setDate(start.getDate()+i); const k=dayKey(d), list=byDay[k]||[];
    list.forEach(e=>seen.add(series(e)));
    const chips=list.map(e=>`<div class="chip${e.tba?" tba":""}" style="--c:${seriesColor(series(e))}" title="${esc(fmtTime(new Date(e.start))+" "+(e.tba?series(e)+" (game not announced yet)":e.title))}"><b>${esc(shortTime(new Date(e.start)))}</b> ${esc(evLabel(e))}</div>`).join("");
    html+=`<div class="cell${d.getMonth()!==m.getMonth()?" out":""}${k===today?" today":""}${k===dayKey(calSel)?" sel":""}" data-d="${d.toISOString()}">
      <div class="dn"><span>${d.getDate()}</span></div>${chips}</div>`;
  }
  grid.innerHTML=html; fitCells();
  $("legend").innerHTML=[...seen].map(n=>`<span style="--c:${seriesColor(n)}">${esc(n)}</span>`).join("");
  grid.querySelectorAll(".cell").forEach(c=>c.onclick=()=>{
    calSel=new Date(new Date(c.dataset.d).toDateString());
    grid.querySelectorAll(".cell.sel").forEach(x=>x.classList.remove("sel")); c.classList.add("sel");
    renderDay(byDay[dayKey(calSel)]||[])});
  renderDay(byDay[dayKey(calSel)]||[]);
}
function renderDay(list){
  const d=calSel, days=Math.round((d-new Date(new Date().toDateString()))/864e5);
  $("caldayt").textContent=(days===0?"Today · ":days===1?"Tomorrow · ":"")+d.toLocaleDateString([], {weekday:"long",month:"long",day:"numeric"});
  const byId=Object.fromEntries((GL.games||[]).map(g=>[g.id,g]));
  $("dayev").innerHTML=list.length?list.map(e=>{const s=new Date(e.start), en=new Date(e.end), g=byId[e.game], live=s<=new Date()&&en>new Date();
    const about=[e.about,e.where].filter(Boolean).join("\n");
    return `<div class="de${e.tba?" tba":""}" style="--c:${seriesColor(series(e))}"><div class="tm">${e.all_day?"All day":esc(fmtTime(s)+" – "+fmtTime(en))}${live?' · <span style="color:var(--green)">ON NOW</span>':""}</div>
      <div class="t">${esc(e.tba?series(e):e.title)}</div>
      ${e.tba?'<div class="d">Every week. The game isn\'t announced yet.</div>':about?`<div class="d">${linkify(about)}</div>`:""}
      ${g?`<div class="gl" data-g="${esc(g.id)}">${g.cover?`<img src="${esc(g.cover)}" alt="">`:""}<span>${esc(g.name)} →</span></div>`:""}</div>`}).join("")
    :'<div class="empty">Nothing planned this day</div>';
  $("dayev").querySelectorAll(".gl").forEach(x=>x.onclick=()=>openGame(x.dataset.g));
}
function linkify(text){   // escaped text with web addresses as links that open in the browser
  return text.split(/(https?:\/\/[^\s<>"']+[^\s<>"'.,;:!?)])/).map((part,i)=>i%2
    ?`<a class="lk" href="${esc(part)}" data-ext title="${esc(part)}">${esc(part.replace(/^https?:\/\/(www\.)?/,""))}</a>`:esc(part)).join("");
}
function showCalDay(d){
  calSel=new Date(d.toDateString()); calMonth=new Date(d.getFullYear(),d.getMonth(),1); showGPage("cal");
}
$("calprev").onclick=()=>{calMonth=new Date(calMonth.getFullYear(),calMonth.getMonth()-1,1); renderCal()};
$("calnext").onclick=()=>{calMonth=new Date(calMonth.getFullYear(),calMonth.getMonth()+1,1); renderCal()};
$("caltoday").onclick=()=>{const n=new Date(); calMonth=new Date(n.getFullYear(),n.getMonth(),1); calSel=new Date(n.toDateString()); renderCal()};
let fitT=null; addEventListener("resize",()=>{clearTimeout(fitT); fitT=setTimeout(()=>{if(gpage==="cal") fitCells()},120)});

document.querySelectorAll(".nav button").forEach(t=>t.onclick=()=>{
  document.querySelectorAll(".nav button").forEach(x=>x.classList.toggle("on",x===t));
  document.querySelectorAll(".view").forEach(v=>v.classList.toggle("on",v.id==="v-"+t.dataset.v));
  if(t.dataset.v==="sylverant" && (!$("sylframe").src || !$("syldown").hidden)) openSyl(sylUrl);
  if(t.dataset.v==="vmu") loadVmu();
  clearInterval(gtimer);
  if(t.dataset.v==="games"){
    const refresh=()=>{loadGames(); if(Date.now()-evAt>600000) loadEvents(); if(gpage==="me") loadMe()};
    refresh(); gtimer=setInterval(refresh,60000);
    if(gpage==="cal") renderCal();
  }
});
if(location.hash.length>1){const b=document.querySelector(`.nav button[data-v="${location.hash.slice(1)}"]`); if(b) b.click();}
</script>
</body></html>
"""

if __name__ == "__main__":
    main()
