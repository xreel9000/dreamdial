#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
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
import getpass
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
# Archived: this file lives in archive/python-app; the shared files (web page, games.json,
# logos, native windows) stay in dreamdial/ for the C app.
ROOT = os.path.normpath(os.path.join(HERE, "..", ".."))
APP = os.path.join(ROOT, "dreamdial")
BACKEND = os.path.join(HERE, "dreamdial_engine.py")   # Python engine: only for the softmodem now
_EXE = ".exe" if os.name == "nt" else ""
# The C engine (../dreamdial-core, `make -C dreamdial-core`): hardware modems, no root needed.
# A packaged app puts it next to this file.
CORE_CANDIDATES = (os.path.join(APP, "dreamdial-core" + _EXE),
                   os.path.join(ROOT, "dreamdial-core", "build", "dreamdial-core" + _EXE))
PPPBRIDGE = os.path.join(ROOT, "src", "hw", "pppbridge.py")
APPLE_MODEM = ("05ac", "1401")
# Native windows (native/, built with `make -C native`): the modern interface in a plain
# WebKitGTK window, and the legacy interface (C + IUP).
WEB_APP = os.path.join(APP, "native", "dreamdial-web" + _EXE)
LEGACY_APP = os.path.join(APP, "native", "dreamdial-legacy" + _EXE)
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
    "dcnow": True, "fixes": True, "download_shaper": False, "port_forwarding": False,
    "pap": False, "verbose": False, "theme": "console",
    "discord": False, "discord_app_id": "",
    "device": "", "username": "", "email": "", "modem": "auto", "handshake_sound": True,
    "listen_always": False, "record_calls": False, "data_only": False,
    "vmu_dead_sites": False,   # one call: in-game browser links (web pages) open VMU Cloud; off at hang-up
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
        games = GAMES.load_games(os.path.join(CONFIG_DIR, "games.json"), os.path.join(APP, "games.json"))
        games_txt = "%d games, updated %s" % (len(games["games"]), games.get("updated", "?"))
    except Exception:
        games_txt = "?"
    dcnat = os.path.join(APP, "dcnat.txt")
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


def _pci_name(vid, did, want_vendor):
    """'<vendor> <device>' from pci.ids, '' when not there ('<vendor> PCI modem' if want_vendor)."""
    for p in ("/usr/share/hwdata/pci.ids", "/usr/share/misc/pci.ids", "/usr/share/pci.ids"):
        try:
            f = open(p, encoding="utf-8", errors="replace")
        except OSError:
            continue
        ven = ""
        with f:
            for line in f:
                line = line.rstrip("\r\n")
                if not ven:
                    if line[:4].lower() == "%04x" % vid and line[4:5] == " ":
                        ven = line[6:].strip()
                    continue
                if line[:1] not in ("\t", "#"):
                    break                           # next vendor: device not listed
                if line[:1] == "\t" and line[1:2] != "\t" and line[5:6] == " ":
                    try:
                        if int(line[1:5], 16) == did:
                            return "%s %s" % (ven, line[7:].strip())
                    except ValueError:
                        pass
        return "%s PCI modem" % ven if ven and want_vendor else ""
    return ""


def list_modems():
    """Modems the system sees, like dreamdial-core's plat_usb_modems (Settings > Modem > Detect):
    USB devices with a communications interface or a tty, the Apple USB Modem, and PCI class
    07 03 (modem) or 07 00 named "modem". [{name, id, port, bus, driver}]"""
    out = []
    root = "/sys/bus/usb/devices"
    try:
        devs = sorted(os.listdir(root))
    except OSError:
        devs = []
    for d in devs:
        if d.startswith(".") or ":" in d:
            continue
        dev = os.path.join(root, d)
        try:
            vid, pid = int(_sysfs(dev + "/idVendor"), 16), int(_sysfs(dev + "/idProduct"), 16)
        except ValueError:
            continue
        comm, port = False, ""
        try:
            itfs = [f for f in os.listdir(dev) if f.startswith(d + ":")]
        except OSError:
            itfs = []
        for itf in sorted(itfs):
            if _sysfs(os.path.join(dev, itf, "bInterfaceClass")) == "02":
                comm = True
            try:
                ttys = sorted(t for t in os.listdir(os.path.join(dev, itf, "tty")) if not t.startswith("."))
            except OSError:
                ttys = []
            if ttys and not port:
                port = "/dev/" + ttys[0]
        apple = (vid, pid) == (0x05AC, 0x1401)
        if not (comm or apple):
            continue
        prod, mfr = _sysfs(dev + "/product"), _sysfs(dev + "/manufacturer")
        name = "%s %s" % (mfr, prod) if prod and mfr and not prod.startswith(mfr) else (prod or "USB modem")
        out.append(dict(name=name, id="%04X:%04X" % (vid, pid), port=port, bus="USB",
                        driver=bool(port) or apple))
    root = "/sys/bus/pci/devices"
    try:
        devs = sorted(os.listdir(root))
        ttys = [t for t in os.listdir("/sys/class/tty") if not t.startswith(".")]
    except OSError:
        devs, ttys = [], []
    for d in devs:
        dev = os.path.join(root, d)
        try:
            cls = int(_sysfs(dev + "/class"), 16) >> 8
            vid, did = int(_sysfs(dev + "/vendor"), 16), int(_sysfs(dev + "/device"), 16)
        except ValueError:
            continue
        if cls not in (0x0703, 0x0700):
            continue
        name = _pci_name(vid, did, cls == 0x0703)
        if cls == 0x0700 and "modem" not in name.lower():
            continue                                # a plain serial card
        real, port = os.path.realpath(dev) + "/", ""
        for t in sorted(ttys):                      # its tty sits somewhere below it
            if os.path.realpath("/sys/class/tty/" + t).startswith(real):
                port = "/dev/" + t
                break
        out.append(dict(name=name or "PCI modem", id="%04X:%04X" % (vid, did), port=port, bus="PCI",
                        driver=bool(port) or os.path.exists(dev + "/driver")))
    return out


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
                         "its MAC address or its ID, or paste the ID copied from your other PC.")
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
    data = GAMES.load_games(os.path.join(CONFIG_DIR, "games.json"), os.path.join(APP, "games.json"))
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
    games = GAMES.load_games(os.path.join(CONFIG_DIR, "games.json"), os.path.join(APP, "games.json"))["games"]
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
        self.settings["vmu_dead_sites"] = False   # one call only: never carried over from a closed app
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
            if self.connected_since and self.settings.get("vmu_dead_sites"):   # one call only: off at hang-up
                self.settings["vmu_dead_sites"] = False
                try:
                    save_settings(self.settings)
                except OSError:
                    pass
                self.tell_dead_sites()
                self.set_info("dead_sites", "off")
                self.add_log("$ in-game browser redirect off (the call ended)\n")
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
        # download shaper (experimental, off by default): downloads at 0.85 x the line speed
        args += ["--shape", "0.85" if s["download_shaper"] else "0"]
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
                args += ["--captures-dir", os.path.normpath(os.path.join(ROOT, "captures"))]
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
        if s["vmu_dead_sites"]:
            args.append("--dead-sites-to-vmu")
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
        # download shaper (experimental, off by default): downloads at 0.85 x the line speed
        args += ["--shape", "0.85" if s["download_shaper"] else "0"]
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
        if s["vmu_dead_sites"]:
            args.append("--dead-sites-to-vmu")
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
            self.add_log("$ starting the SoftV90 engine as root (%s)\n" % mode)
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

    def tell_dead_sites(self):
        """The in-game browser redirect switch, live: both engines read 'dead-sites 0/1' on stdin."""
        if self.running():
            try:
                self.proc.stdin.write("dead-sites %d\n" % (1 if self.settings.get("vmu_dead_sites") else 0))
                self.proc.stdin.flush()
            except (OSError, ValueError):
                pass

    def update_settings(self, new):
        was_dead = self.settings.get("vmu_dead_sites")
        for k, v in new.items():
            if k in DEFAULTS and isinstance(v, type(DEFAULTS[k])):
                if isinstance(v, list):
                    v = [x.strip()[:64] for x in v if isinstance(x, str) and x.strip()][:500]
                self.settings[k] = v.strip() if isinstance(v, str) else v
        try:
            save_settings(self.settings)
        except OSError:
            pass
        if self.settings.get("vmu_dead_sites") != was_dead:
            self.tell_dead_sites()
            self.add_log("$ in-game browser redirect on (until hang-up)\n" if self.settings["vmu_dead_sites"]
                         else "$ in-game browser redirect off\n")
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

    def _send(self, code, body, ctype="application/json", download=None, cache=False):
        data = body if isinstance(body, bytes) else json.dumps(body).encode()
        self.send_response(code)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(data)))
        self.send_header("Cache-Control", "private, max-age=3600" if cache else "no-store")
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
                f = os.path.join(APP, name)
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
        if path == "/api/modems":
            return self._send(200, {"modems": list_modems()})
        if path == "/api/vmu":
            return self._send(200, VMU_STORE.overview())
        m = re.fullmatch(r"/vmu-art/vmu-([a-z]+)\.png", path)
        if m and m.group(1) in VMU.VMU_COLOURS:
            with open(os.path.join(APP, "web", "vmu", "vmu-%s.png" % m.group(1)), "rb") as fh:
                return self._send(200, fh.read(), "image/png", cache=True)
        m = re.fullmatch(r"/vmu/icon/((?:[A-Za-z0-9_\-]+/)?[A-Za-z0-9_\-]+)\.gif", path)
        if m:
            vmu, stem = VMU.split_id(m.group(1))
            gif = VMU_STORE.icon(stem, vmu=vmu) if stem else None
            return self._send(200, gif, "image/gif") if gif else self._send(404, {"error": "no icon"})
        m = re.fullmatch(r"/vmu/file/((?:[A-Za-z0-9_\-]+/)?[A-Za-z0-9_\-]+)\.(vms|vmi|dci)", path)
        if m:
            vmu, stem = VMU.split_id(m.group(1))
            got = VMU_STORE.export(stem, m.group(2), vmu) if stem else None
            if not got:
                return self._send(404, {"error": "no such save"})
            name, mime, data = got
            return self._send(200, data, mime, download=name)
        m = re.fullmatch(r"/vmu/image/([A-Za-z0-9_\-]+)\.bin", path)
        if m:
            if VMU_STORE.vmu_meta(m.group(1)) is None:
                return self._send(404, {"error": "no such VMU"})
            try:
                name, data = VMU_STORE.export_image(m.group(1))
            except ValueError as e:
                return self._send(409, {"error": str(e)})
            return self._send(200, data, "application/octet-stream", download=name)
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
            vmu = str(body.get("vmu") or "")
            if vmu and VMU_STORE.vmu_meta(vmu) is None:
                return self._send(200, {"added": [], "errors": ["That VMU is gone."]})
            # whole-VMU files (.bin/.vmu/.dcm) each become a new VMU
            images = [f for f in files if os.path.splitext(f[0])[1].lower() in (".bin", ".vmu", ".dcm")]
            files = [f for f in files if f not in images]
            added, errors = VMU_STORE.import_files(files, vmu) if files else ([], [])
            vmus = []
            for name, data in images:
                try:
                    vid, got, errs = VMU_STORE.import_image(name, data)
                    vmus.append(vid)
                    added += got
                    errors += ["%s: %s" % (name, e) for e in errs]
                except ValueError as e:
                    errors.append("%s: %s" % (name, e))
            return self._send(200, {"added": added, "errors": errors, "vmus": vmus})
        if path == "/api/vmu/delete":
            vmu, stem = VMU.split_id(body.get("id"))
            return self._send(200, {"ok": bool(stem) and VMU_STORE.delete(stem, vmu)})
        if path == "/api/vmu/new":
            return self._send(200, {"id": VMU_STORE.create_vmu(body.get("name"), body.get("colour"))})
        if path == "/api/vmu/edit":
            size = body.get("size")
            err = VMU_STORE.edit_vmu(str(body.get("vmu") or ""), name=body.get("name"),
                                     colour=body.get("colour"),
                                     size=size if isinstance(size, int) and not isinstance(size, bool) else
                                     (None if size is None else -1))
            return self._send(200, {"error": err} if err else {"ok": True})
        if path == "/api/vmu/remove":
            try:
                return self._send(200, {"ok": VMU_STORE.remove_vmu(str(body.get("vmu") or ""))})
            except PermissionError:
                return self._send(200, {"error": "DreamDial isn't allowed to change its folder (%s): it's "
                                        "owned by another user, probably root. Fix it with: sudo chown -R %s "
                                        "\"%s\"" % (body.get("vmu"), getpass.getuser(), VMU_STORE.path)})
            except OSError as e:
                return self._send(200, {"error": str(e)})
        if path == "/api/vmu/transfer":
            return self._send(200, VMU_STORE.transfer(body.get("id"), str(body.get("to") or ""),
                                                      body.get("mode"), bool(body.get("replace"))))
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


# Our own windows (plain WebKitGTK window, legacy app). When the last one closes, DreamDial
# quits at once instead of waiting for the idle timeout (a browser tab has no process to watch).
FRONTENDS = set()
WINDOW_GONE = threading.Event()


def _launch(cmd, env):
    # secrets go through the environment, not the command line (other users can read that in ps)
    proc = subprocess.Popen(cmd, env=dict(os.environ, **env), stdout=subprocess.DEVNULL,
                            stderr=subprocess.DEVNULL, start_new_session=True)
    FRONTENDS.add(proc)
    WINDOW_GONE.clear()

    def reap():                                   # collect it when it closes
        code = proc.wait()
        FRONTENDS.discard(proc)
        # exit code 3 = the plain window couldn't load WebKitGTK: open_frontend opens another
        if code != 3 and not FRONTENDS:
            WINDOW_GONE.set()
    threading.Thread(target=reap, daemon=True).start()
    return proc


def _icon():
    for name in ("logo.svg", "logo.png", "logo-dreamcast.svg"):
        f = os.path.join(APP, name)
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
            "Comment=DreamPi and dial-up ISP for desktop\nIcon=%s\nExec=%s %s\n"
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
            WINDOW_GONE.wait(1)
            if WINDOW_GONE.is_set() and not FRONTENDS:
                print("UI window closed.")
                break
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

# The page lives in web/index.html, shared with the C backend (dreamdial-core serves the same file).
with open(os.path.join(APP, "web", "index.html"), encoding="utf-8") as _f:
    PAGE = _f.read()

if __name__ == "__main__":
    main()
