#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""
dreamdial_engine.py - run DreamPi-style Dreamcast dial-up on an ordinary Linux PC.

A single-file, dependency-free port of the core of DreamPi
(https://github.com/Kazade/dreampi, MIT licence, (c) 2015 Luke Benstead).

What it does:
  1. finds the USB voice modem and plays a dial tone down the line
  2. listens for the Dreamcast dialling (DTMF digits)
  3. answers the call and hands the line to pppd
  4. NATs the Dreamcast's traffic out through this PC's internet connection
  5. like DreamPi: DNS for the revival servers, Dreamcast Now status, the
     dcnatrules server redirects, the dcgamespy / dc2k2 / dcvoip packet fixes,
     and (optionally) UPnP port forwarding
  6. on Ctrl+C, removes everything it changed

Needs: python3, pppd, and iptables or nft. Run as root:
    sudo python3 dreamdial_engine.py
"""

import argparse
import errno
import fcntl
import hashlib
import ipaddress
import logging
import math
import os
import random
import re
import shlex
import select
import shutil
import signal
import socket
import struct
import subprocess
import sys
import termios
import threading
import time
import tty
import urllib.parse
import urllib.request
import uuid
import xml.etree.ElementTree as ET

log = logging.getLogger("dreampi")

# DNS servers DreamPi's dnsmasq forwards to (they redirect the old Dreamcast
# game hostnames to the revival servers).
DEFAULT_DNS = ["46.101.91.123", "209.50.50.129"]

# Candidate private /30 links between this PC and the Dreamcast.
LINK_CANDIDATES = [
    ("10.250.250.1", "10.250.250.2"),
    ("172.31.250.1", "172.31.250.2"),
    ("192.168.250.1", "192.168.250.2"),
]

LOG_FILE = "/tmp/dreamdial.log"   # full debug log of the last run


def load_vmu_module():
    """dreamdial_vmu.py from next to this file (we run with python -I, so it
    isn't on sys.path). Returns None if it's missing."""
    import importlib.util
    path = os.path.join(os.path.dirname(os.path.abspath(__file__)), "dreamdial_vmu.py")
    if not os.path.isfile(path):
        return None
    spec = importlib.util.spec_from_file_location("dreamdial_vmu", path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod
SERIAL_SPEED = 57600         # DreamPi caps at 56k; irrelevant for USB CDC-ACM
DIGIT_TIMEOUT = 2.0           # seconds of silence that ends a dialled number
ANSWER_DELAY = 8.0            # DreamPi waits this long after the number before ATA
POST_CONNECT_DELAY = 5.0      # DreamPi waits this long after CONNECT before pppd
BLIND_ANSWER_WINDOW = 20      # data-only modems: ATA lasts this long (S7), then answer again

DLE = 0x10
ETX = 0x03

# Voice-mode events a modem reports as <DLE><code> (ITU V.253).
DLE_EVENTS = {
    "b": "busy tone", "c": "fax calling tone", "d": "dial tone detected",
    "e": "data calling tone", "h": "line went on-hook", "H": "line went off-hook",
    "l": "loop current interrupted", "L": "loop current restored",
    "o": "receive buffer overrun", "q": "quiet/silence", "s": "silence",
    "u": "transmit buffer underrun (dial tone stuttered)",
    "/": "start of DTMF tone", "~": "end of DTMF tone",
}


class Stop(Exception):
    """Raised from the signal handler to unwind and clean up."""


GUI_MODE = False


def status(key, value=""):
    """Machine-readable status line for dreamdial_gui.py (only in --gui mode)."""
    if GUI_MODE:
        print("@@%s %s" % (key, value), flush=True)


class DeadSites:
    """In-game browser redirect (--dead-sites-to-vmu, or the GUI's live 'dead-sites 0/1' line): while on,
    every web page (TCP port 80, any address) the Dreamcast opens goes to the VMU page, and names the real
    DNS says don't exist (NXDOMAIN) get our address. Game servers use other ports and aren't touched."""
    on = False
    listeners = []          # fn(on), called on every change

    @classmethod
    def set(cls, on):
        on = bool(on)
        if on == cls.on:
            return
        cls.on = on
        log.info("In-game browser redirect %s", "on: web pages open the VMU page" if on else "off")
        for fn in cls.listeners:
            try:
                fn(on)
            except Exception:
                log.exception("in-game browser redirect switch failed")


def watch_gui_stdin():
    """In --gui mode the GUI stops us by writing 'stop' or closing our stdin.
    (We run as root, so the GUI can't signal us directly.) It also sends 'dead-sites 0/1'."""
    def reader():
        for line in sys.stdin:
            if line.strip() == "stop":
                break
            if line.startswith("dead-sites "):
                DeadSites.set(line.strip().endswith("1"))
        os.kill(os.getpid(), signal.SIGTERM)
    threading.Thread(target=reader, daemon=True).start()


# --------------------------------------------------------------------------- #
# Serial port (raw termios, no pyserial needed)
# --------------------------------------------------------------------------- #

class SerialPort:
    BAUD = {57600: termios.B57600, 115200: termios.B115200}

    def __init__(self, path, speed=SERIAL_SPEED):
        self.path = path
        self.fd = os.open(path, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
        try:
            fcntl.ioctl(self.fd, termios.TIOCEXCL)  # keep other programs off it
        except OSError:
            pass
        tty.setraw(self.fd)
        attrs = termios.tcgetattr(self.fd)
        attrs[2] |= termios.CLOCAL | termios.CREAD | termios.HUPCL
        baud = self.BAUD.get(speed, termios.B57600)
        attrs[4] = attrs[5] = baud
        termios.tcsetattr(self.fd, termios.TCSANOW, attrs)
        termios.tcflush(self.fd, termios.TCIOFLUSH)

    def release_exclusive(self):
        try:
            fcntl.ioctl(self.fd, termios.TIOCNXCL)
        except OSError:
            pass

    def read(self, timeout=0.0):
        r, _, _ = select.select([self.fd], [], [], timeout)
        if not r:
            return b""
        try:
            return os.read(self.fd, 4096)
        except OSError as e:
            if e.errno in (errno.EAGAIN, errno.EWOULDBLOCK):
                return b""
            raise

    def write(self, data):
        view = memoryview(data)
        deadline = time.monotonic() + 5
        while view:
            try:
                n = os.write(self.fd, view)
                view = view[n:]
            except OSError as e:
                if e.errno not in (errno.EAGAIN, errno.EWOULDBLOCK):
                    raise
                if time.monotonic() > deadline:
                    raise IOError("write to modem timed out")
                select.select([], [self.fd], [], 0.1)

    def close(self):
        if self.fd is not None:
            self.release_exclusive()
            try:
                os.close(self.fd)
            finally:
                self.fd = None


# --------------------------------------------------------------------------- #
# Modem
# --------------------------------------------------------------------------- #

# North American Precise Tone Plan (ITU-T E.300 Suppl. 3): dial tone is 350 Hz +
# 440 Hz, continuous, -13 dBm0 per tone (tolerance +/-0.5% frequency, +/-1.5 dB).
# dBm0 -> 8-bit PCM assumes the modem's full scale equals G.711's, where a 0 dBm0
# sine peaks at 0.6134 of full scale. The level is adjustable (--tone-level)
# because the modem's real analog gain isn't documented.
DIAL_TONE_FREQS = (350.0, 440.0)
DIAL_TONE_DBM0 = -13.0
DBM0_FULL_SCALE = 0.6134

# Dial tones by region (ITU-T E.180 / E.300 Suppl.), all continuous; same list as dreamdial-core
# (src/modem.c). Every frequency completes whole cycles in one second, so the tone loops seamlessly.
# A one-tone region plays 3 dB louder by default so the total power matches two tones.
DIAL_TONE_REGIONS = {
    "north-america": ("North America (350 + 440 Hz)", (350.0, 440.0)),
    "uk": ("United Kingdom (350 + 450 Hz)", (350.0, 450.0)),
    "europe": ("Europe (425 Hz)", (425.0,)),
    "france": ("France (440 Hz)", (440.0,)),
    "japan": ("Japan (400 Hz)", (400.0,)),
}
DIAL_TONE_DEFAULT = "north-america"


def dial_tone_region(name):
    """Region key for a --dial-tone value. 'standard' is the old name of north-america, and
    'recording' (DreamPi's recorded tone, no longer included) falls back to it too."""
    if name in ("standard", "recording", None, ""):
        return DIAL_TONE_DEFAULT
    return name if name in DIAL_TONE_REGIONS else None


def make_dial_tone(dbm0=DIAL_TONE_DBM0, freqs=DIAL_TONE_FREQS):
    """Dial tone, 8-bit unsigned PCM at 8 kHz, one second (loops seamlessly)."""
    amp = 127.5 * DBM0_FULL_SCALE * 10 ** (dbm0 / 20.0)
    out = bytearray(8000)
    for i in range(8000):
        v = 128 + sum(amp * math.sin(2 * math.pi * f * i / 8000.0) for f in freqs)
        out[i] = min(255, max(0, int(round(v))))
    return bytes(out).replace(bytes([DLE]), bytes([DLE + 1]))


def load_dial_tone(region=DIAL_TONE_DEFAULT, dbm0=None):
    """The region's dial tone. dbm0 = level per tone; None = the standard -13 dBm0 (+3 dB for a
    one-tone region)."""
    label, freqs = DIAL_TONE_REGIONS[dial_tone_region(region) or DIAL_TONE_DEFAULT]
    if dbm0 is None:
        dbm0 = DIAL_TONE_DBM0 + (3.0 if len(freqs) == 1 else 0.0)
    log.info("Dial tone: %s at %.1f dBm0%s", label, dbm0, " per tone" if len(freqs) > 1 else "")
    return make_dial_tone(dbm0, freqs)


SILENCE = bytes([128]) * 8000


# Microsoft Unimodem diagnostic keys (AT#UD on Conexant/Rockwell); values are hex.
UNIMODEM_DIAG = {
    0x10: ("Receive level", "-%d dBm"),
    0x11: ("Transmit level", "-%d dBm"),
    0x12: ("Noise level", "-%d dBm"),
    0x16: ("Round trip delay", "%d ms"),
    0x26: ("Initial TX rate", "%d bps"),
    0x27: ("Initial RX rate", "%d bps"),
    0x30: ("Carrier losses", "%d"),
    0x31: ("Rate renegotiations", "%d"),
    0x32: ("Retrains requested", "%d"),
    0x33: ("Retrains granted", "%d"),
    0x34: ("Final TX rate", "%d bps"),
    0x35: ("Final RX rate", "%d bps"),
    0x42: ("EC link timeouts", "%d"),
    0x43: ("EC link NAKs", "%d"),
    0x60: ("Termination cause", "0x%X"),
}


def decode_unimodem_diag(lines):
    """Pick the well-known fields out of 'DIAG <2A4D3263 key=val ...>' lines."""
    out = []
    for m in re.finditer(r"\b([0-9A-Fa-f]{1,2})=([0-9A-Fa-f]+)\b", " ".join(lines)):
        key, val = int(m.group(1), 16), int(m.group(2), 16)
        if key in UNIMODEM_DIAG:
            name, fmt = UNIMODEM_DIAG[key]
            out.append("%s: %s" % (name, fmt % val))
    return out


class Modem:
    FINAL = (b"OK", b"ERROR", b"CONNECT", b"VCON", b"NO CARRIER", b"BUSY", b"NO DIALTONE")

    def __init__(self, path, dial_tone=True, tone_source=DIAL_TONE_DEFAULT, tone_dbm0=None):
        self.path = path
        self.port = None
        self.tone = load_dial_tone(tone_source, tone_dbm0) if dial_tone else SILENCE
        self.tone_pos = 0
        self.tone_sent_until = 0.0
        self.in_voice_tx = False

    # -- low level --
    def open(self):
        self.close()
        log.info("Opening modem %s", self.path)
        self.port = SerialPort(self.path)

    def close(self):
        if self.port:
            self.port.close()
            self.port = None

    def command(self, cmd, timeout=10.0, ignore=()):
        """Send an AT command, return the response line that ended it."""
        if isinstance(cmd, str):
            cmd = cmd.encode()
        log.debug(">> %s", cmd.decode())
        self.port.read(0)  # drop stale input
        self.port.write(cmd + b"\r")
        buf = b""
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            buf += self.port.read(0.1)
            # Only finished lines: the last piece is still arriving (or empty). Matching it
            # early cut "CONNECT 33600" down to "CONNECT" and lost the line speed.
            for line in re.split(rb"[\r\n]+", buf)[:-1]:
                line = line.strip()
                for word in self.FINAL:
                    if line.startswith(word) and word not in ignore:
                        log.debug("<< %s", line.decode(errors="replace"))
                        if word in (b"OK", b"CONNECT", b"VCON"):
                            return line
                        raise IOError("%s -> %s" % (cmd.decode(), line.decode(errors="replace")))
        raise IOError("%s -> timeout" % cmd.decode())

    def escape_to_command_mode(self):
        time.sleep(1.2)
        self.port.write(b"+++")
        time.sleep(1.2)
        self.port.read(0.2)

    def reset(self):
        for attempt in range(3):
            try:
                self.command("ATZ0", timeout=3)
                time.sleep(1)
                self.command("AT&F0")
                self.command("ATE0W2")
                return
            except IOError as e:
                log.debug("reset attempt %d failed: %s", attempt + 1, e)
                self.escape_to_command_mode()
                try:
                    self.command("ATH0", timeout=3)
                except IOError:
                    pass
        raise IOError("modem is not responding to AT commands")

    def hang_up(self):
        try:
            self.command("ATH0", timeout=3)
        except IOError:
            self.escape_to_command_mode()
            try:
                self.command("ATH0", timeout=3)
            except IOError:
                log.warning("Modem did not acknowledge hang-up")

    def query(self, cmd, timeout=5.0):
        """Send an AT command, return all response lines (without the final OK)."""
        log.debug(">> %s", cmd)
        self.port.read(0)
        self.port.write(cmd.encode() + b"\r")
        buf = b""
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            buf += self.port.read(0.1)
            lines = [l.strip().decode(errors="replace") for l in re.split(rb"[\r\n]+", buf) if l.strip()]
            if lines and lines[-1] == "OK":
                return lines[:-1]
            if lines and lines[-1] == "ERROR":
                raise IOError("%s -> ERROR" % cmd)
        raise IOError("%s -> timeout" % cmd)

    def log_diagnostics(self):
        """Log the modem's report on the call that just ended (before reset() wipes it)."""
        for cmd in ("AT#UD", "ATI11"):
            try:
                lines = self.query(cmd)
            except IOError as e:
                log.debug("%s", e)
                continue
            if not lines:
                continue
            log.info("Modem diagnostics (%s):", cmd)
            for line in lines:
                log.info("  %s", line)
            for line in decode_unimodem_diag(lines):
                log.info("  %s", line)
            return
        log.info("Modem gave no call diagnostics")

    # -- voice mode: dial tone + DTMF listening --
    def start_dial_tone(self):
        self.reset()
        self.command("AT+FCLASS=8")      # voice mode
        self.command("AT+VLS=1")         # off-hook, line to phone jack
        self.command("AT+VSM=1,8000")    # 8-bit unsigned PCM, 8 kHz
        self.command("AT+VTX")           # start transmitting audio
        self.in_voice_tx = True
        self.tone_sent_until = time.monotonic()

    def feed_dial_tone(self):
        """Keep ~500 ms of audio queued in the modem, in 50 ms chunks."""
        now = time.monotonic()
        if self.tone_sent_until < now:
            self.tone_sent_until = now
        while self.tone_sent_until < now + 0.5:
            chunk = self.tone[self.tone_pos:self.tone_pos + 400]
            self.tone_pos = (self.tone_pos + 400) % len(self.tone)
            self.port.write(chunk)
            self.tone_sent_until += 0.05

    def stop_dial_tone(self):
        if not self.in_voice_tx:
            return
        self.in_voice_tx = False
        try:
            self.port.write(bytes([DLE, ETX]))   # end of voice transmission
            time.sleep(0.5)
            self.port.read(0.2)
        except IOError:
            pass
        self.hang_up()
        self.reset()

    def supports_voice(self):
        """True if AT+FCLASS=? lists class 8 (V.253 voice): needed to play a dial tone and hear the
        Dreamcast's digits. Without it the modem can only answer blind (data-only mode)."""
        try:
            self.reset()
            self.port.read(0)
            self.port.write(b"AT+FCLASS=?\r")
            buf, deadline = b"", time.monotonic() + 3
            while time.monotonic() < deadline and b"OK" not in buf and b"ERROR" not in buf:
                buf += self.port.read(0.1)
        except IOError:
            return False
        classes = buf.split(b"OK")[0].decode(errors="replace")
        log.info("Modem classes (AT+FCLASS=?): %s", " ".join(classes.split()) or "none reported")
        return bool(re.search(r"(^|[^0-9.])8([^0-9.]|$)", classes))

    def answer_blind(self):
        """Data-only modems (no voice mode): no dial tone, no digits to hear. Keep answering so the
        answer tone is on the line whenever the Dreamcast (set to blind dial) picks up and dials;
        each ATA waits BLIND_ANSWER_WINDOW s for a carrier, then gives up (NO CARRIER) and we answer
        again. Returns once a call CONNECTs."""
        status("state", "listening")
        log.info("Data-only mode: answering every %d s until the Dreamcast calls "
                 "(it must be set to blind dial)", BLIND_ANSWER_WINDOW)
        tries = 0
        while True:
            self.reset()
            self.command("ATS7=%d" % BLIND_ANSWER_WINDOW)
            try:
                line = self.command("ATA", timeout=BLIND_ANSWER_WINDOW + 15, ignore=(b"OK",))
                log.info("Modem: %s", line.decode(errors="replace"))
                return line
            except IOError as e:
                tries += 1
                log.log(logging.INFO if tries % 6 == 0 else logging.DEBUG,
                        "No caller yet (%s), answering again", e)
                self.hang_up()
                time.sleep(0.3)

    def answer(self):
        self.reset()
        # Some modems say OK before CONNECT; only CONNECT means success.
        line = self.command("ATA", timeout=60, ignore=(b"OK",))
        log.info("Modem: %s", line.decode(errors="replace"))
        return line


def probe_modem(path):
    try:
        p = SerialPort(path)
    except OSError as e:
        log.debug("%s: %s", path, e)
        return False
    try:
        p.write(b"AT\r")
        buf = b""
        deadline = time.monotonic() + 2
        while time.monotonic() < deadline:
            buf += p.read(0.1)
            if b"OK" in buf:
                return True
        return False
    except OSError:
        return False
    finally:
        p.close()


def find_modem():
    candidates = []
    for name in sorted(os.listdir("/dev")):
        if re.match(r"tty(ACM|USB)\d+$", name):
            candidates.append("/dev/" + name)
    for path in candidates:
        log.info("Probing %s ...", path)
        if probe_modem(path):
            return path
    return None


# --------------------------------------------------------------------------- #
# SoftV90: the Apple USB Modem (a plain line interface) + our own V.90 modem
# (../src/hw/pppbridge.py: dial tone, DTMF, answer, V.90/V.42/V.42bis, pppd on a pty)
# --------------------------------------------------------------------------- #

PPPBRIDGE = os.path.join(os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", ".."), "src", "hw", "pppbridge.py")
APPLE_MODEM = ("05ac", "1401")


def apple_modem_present():
    base = "/sys/bus/usb/devices"
    try:
        names = os.listdir(base)
    except OSError:
        return False
    for name in names:
        try:
            with open(os.path.join(base, name, "idVendor")) as f:
                vid = f.read().strip()
            with open(os.path.join(base, name, "idProduct")) as f:
                pid = f.read().strip()
        except OSError:
            continue
        if (vid, pid) == APPLE_MODEM:
            return True
    return False


def softv90_available():
    return os.path.exists(PPPBRIDGE) and apple_modem_present()


# pppbridge log line -> (GUI state, log level). Everything else goes to the debug log.
SOFTV90_EVENTS = [
    ("Start a dial-up on the Dreamcast now", "listening"),
    ("start a dial-up on the phone port of the ATA now", "listening"),
    ("ATA call for number", "answering"),
    ("no INVITE from the ATA", None), ("INVITE without PCMU", None),
    ("still off-hook from the last call", "hangup_wait"),
    ("call dropped: saved", None),
    ("renegotiation", None), ("RETRAIN", None), ("after retrain", None), ("upstream collapsed", None), ("glitch compensation", None), ("TEST:", None), ("loop current back", None), ("CAPTURE DROPOUT", None), ("USB capture packets", None),
    ("Dreamcast off-hook", None),
    ("Hearing digits", None),
    ("Dialed number:", "answering"),
    ("SoftV90 answering", None),
    ("SoftV90: DATA MODE", "connected"),
    ("client CP:", None),
    ("V.42: ", None),
    ("call over", None),
    ("call ended", None),
    ("local  IP address", None), ("remote IP address", None), ("Connection terminated", None),
]


# pppbridge's "call ended: <why>" -> what to tell the player. A normal hang-up is not a drop.
# Every line type words a normal hang-up as "Dreamcast hung up ..." (Apple: loop current, ATA: SIP BYE).
SOFTV90_NORMAL_END = ("Dreamcast hung up", "interrupted", "terminated", "terminal closed", "never picked up")
SOFTV90_DROP_HINTS = [
    ("renegotiation timeout", "the line got noisy and the modems could not retrain"),
    ("phase 2 failed", "the line got noisy and the modems could not retrain"),
    ("cleardown", "the Dreamcast's modem ended the connection"),
    ("timeout", "the modems stopped hearing each other"),
]


def softv90_drop_text(why):
    """None for a normal hang-up, else a short explanation for the GUI."""
    if not why or any(k in why for k in SOFTV90_NORMAL_END):
        return None
    hint = next((h for k, h in SOFTV90_DROP_HINTS if k in why), why)
    return "Call dropped: %s." % hint


SOFTV90_ERR = re.compile(r"\b(error|failed|could not)\b|LIBUSB_ERROR|Traceback|Exception", re.I)


class SoftV90Call:
    """One call through pppbridge.py (it exits when the call ends). Runs as a child process so
    the DSP code stays separate from DreamPi's networking; DreamPi's NAT, DNS proxy, Dreamcast
    Now, packet fixes and VMU page keep running around it."""

    def __init__(self, local_ip, dc_ip, dns, verbose, use_pap, dial_tone=True, listen=None,
                 listen_always=False, record_calls=False, tone_region=DIAL_TONE_DEFAULT, tone_dbm0=None,
                 ata_host=None, down_max=0):
        peer = ["pppd", "{tty}", str(SERIAL_SPEED), "nodetach", "local", "logfd", "2", "unit", "77",
                "%s:%s" % (local_ip, dc_ip), "noproxyarp", "nodefaultroute", "noccp", "nopersist",
                "maxfail", "1", "noipv6",
                # dead-session check (Dreamcast silent ~30-40 s -> hang up); adaptive = no extra traffic in play
                "lcp-echo-interval", "10", "lcp-echo-failure", "3", "lcp-echo-adaptive"]
        for server in dns:
            peer += ["ms-dns", server]
        peer += ["auth", "require-pap"] if use_pap else ["noauth"]
        if verbose:
            peer += ["debug"]
        day = str(24 * 3600)
        # record_calls: keep the last 30 min of line audio (int16 ring, ~58 MB) and save it after every call
        # to captures/<date>/<time>-pppbridge-dreamcast/; otherwise 30 s, saved only when a call drops
        self.argv = [sys.executable, "-u", "-I", PPPBRIDGE, "--no-record", "--ring", "1800" if record_calls else "30",
                     "--wait", day, "--secs", day,
                     "--local-ip", local_ip, "--dc-ip", dc_ip,
                     "--peer-cmd", " ".join(shlex_quote(x) for x in peer)]
        if ata_host:                      # phone adapter: it plays the dial tone and collects the digits
            self.argv += ["--line", "ata", "--ata-host", ata_host]
        elif not dial_tone:
            self.argv.append("--no-dial-tone")
        else:
            self.argv += ["--dial-tone", tone_region]
            if tone_dbm0 is not None:
                self.argv += ["--tone-level", str(tone_dbm0)]
        if down_max and down_max <= 33600:        # V.90's lowest rates are above this: V.34 only
            self.argv.append("--v34-only")
        elif down_max:
            self.argv += ["--down-max", str(down_max)]
        if listen:
            self.argv += ["--listen", listen] + (["--listen-always"] if listen_always else [])
        if record_calls:
            self.argv.append("--ring-save-always")
        # developer tests: extra pppbridge options from a file next to this script (read at every call)
        extra = os.path.join(os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "dreamdial"), "softv90-test-args.txt")
        if os.path.exists(extra):
            with open(extra) as f:
                opts = shlex.split(" ".join(l for l in f.read().splitlines() if not l.lstrip().startswith("#")))
            if opts:
                log.warning("softv90: TEST OPTIONS from %s: %s", os.path.basename(extra), " ".join(opts))
                self.argv += opts
        self.proc = None
        self.connected = False
        self.end_reason = None            # pppbridge's "call ended: <why>"
        self.answered = False             # the Dreamcast dialled and we started answering
        self.last_speed = None

    def run(self, on_connect, on_disconnect):
        """Blocks until the call (or the wait for one) ends. Returns pppbridge's exit code."""
        log.debug("softv90: %s", " ".join(self.argv))
        self.proc = subprocess.Popen(self.argv, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                     text=True, bufsize=1, start_new_session=True)
        try:
            for line in self.proc.stdout:
                line = line.rstrip()
                msg = re.sub(r"^\[\s*[\d.]+s\]\s*", "", line)
                hit = next(((key, st) for key, st in SOFTV90_EVENTS if key in msg), None)
                important = hit or SOFTV90_ERR.search(msg) or not line.startswith("[")
                log.log(logging.INFO if important else logging.DEBUG, "softv90: %s", msg)
                if msg.startswith("call ended: "):
                    self.end_reason = msg[len("call ended: "):]
                if hit and hit[1]:
                    if hit[1] == "connected" and not self.connected:
                        self.connected = True
                        d = re.search(r"downstream (\d+) bit/s(?:, upstream (\d+) bit/s)?", msg)
                        if d:                      # modem-style result line, easy to spot in the log
                            log.info("CONNECT %s%s", d.group(1), " / %s" % d.group(2) if d.group(2) else "")
                        if d and d.group(2):
                            self.last_speed = "downstream %s upstream %s" % (d.group(1), d.group(2))
                            status("speed", "%s / %s bit/s" % (d.group(1), d.group(2)))
                        elif d:                    # upstream not settled yet: the 5 s stats line fills it in
                            self.last_speed = "downstream %s" % d.group(1)
                            status("speed", "%s / ? bit/s" % d.group(1))
                        on_connect()
                    elif hit[1] != "connected":
                        self.answered = self.answered or hit[1] == "answering"
                        status("state", hit[1])
                if self.last_speed and "upstream" not in self.last_speed:
                    m = re.match(r"upstream (\d+) bit/s: SNR", msg)
                    if m and m.group(1) != "0":
                        self.last_speed += " upstream %s" % m.group(1)
                        status("speed", "%s / %s bit/s" % (self.last_speed.split()[1], m.group(1)))
                m = re.search(r"renegotiation #\d+ DONE: back in data mode, downstream (\d+) bit/s", msg)
                if m:                              # the speed shown follows rate renegotiations
                    up = re.search(r"upstream (\d+)", self.last_speed or "")
                    status("speed", "%s / %s bit/s" % (m.group(1), up.group(1) if up else "?"))
                    log.info("CONNECT %s / %s (after speed change)", m.group(1), up.group(1) if up else "?")
                m = re.search(r"back in DATA MODE after retrain #\d+, downstream (\d+) bit/s(?:, upstream (\d+) bit/s)?", msg)
                if m:                              # ... and retrains (both directions can change)
                    up = m.group(2) or (re.search(r"upstream (\d+)", self.last_speed or "") or [None, "?"])[1]
                    self.last_speed = "downstream %s upstream %s" % (m.group(1), up)
                    log.info("CONNECT %s / %s (after retrain)", m.group(1), up)
                    status("speed", "%s / %s bit/s" % (m.group(1), up))
        except BaseException:
            self.stop()                    # Stop/Ctrl+C: end the call cleanly before cleanup
            raise
        finally:
            code = self.proc.wait()
            if self.connected:
                on_disconnect()
        return code

    def stop(self):
        """Ask pppbridge to end the call cleanly (it hangs up and stops pppd)."""
        if self.proc and self.proc.poll() is None:
            try:
                os.killpg(self.proc.pid, signal.SIGINT)
                self.proc.wait(8)
            except (OSError, subprocess.TimeoutExpired):
                try:
                    os.killpg(self.proc.pid, signal.SIGKILL)
                except OSError:
                    pass


def shlex_quote(s):
    import shlex
    return shlex.quote(s)


# --------------------------------------------------------------------------- #
# Host networking (all temporary, undone in cleanup)
# --------------------------------------------------------------------------- #

def run(cmd, check=True, quiet=False):
    log.debug("$ %s", " ".join(cmd))
    res = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    if check and res.returncode != 0:
        if not quiet:
            log.warning("command failed: %s\n%s", " ".join(cmd), res.stderr.strip())
        raise subprocess.CalledProcessError(res.returncode, cmd, res.stdout, res.stderr)
    return res


def pick_link(local_ip=None, dc_ip=None):
    if local_ip and dc_ip:
        return local_ip, dc_ip
    used = []
    out = run(["ip", "-4", "route", "show", "table", "all"], check=False).stdout
    for line in out.splitlines():
        tok = line.split()
        if not tok:
            continue
        dest = tok[1] if tok[0] in ("local", "broadcast", "unicast") and len(tok) > 1 else tok[0]
        if dest == "default":
            continue
        try:
            used.append(ipaddress.ip_network(dest, strict=False))
        except ValueError:
            pass
    for a, b in LINK_CANDIDATES:
        net = ipaddress.ip_network(a + "/30", strict=False)
        if not any(net.overlaps(u) for u in used):
            return a, b
    raise SystemExit("Could not find a free private subnet; use --local-ip/--dc-ip")


class HostNet:
    def __init__(self, dc_ip):
        self.dc_ip = dc_ip
        self.undo = []   # list of callables, run in reverse
        self.use_iptables = False
        self.dnat_accept_added = False

    def _add(self, undo_fn):
        self.undo.append(undo_fn)

    def setup(self):
        self._enable_forwarding()
        if shutil.which("iptables") and self._iptables_works():
            self.use_iptables = True
            self._setup_iptables()
        elif shutil.which("nft"):
            self._setup_nft()
        else:
            raise SystemExit("Need iptables or nft to share the internet connection")
        if run(["systemctl", "is-active", "--quiet", "firewalld"], check=False).returncode == 0:
            self._setup_firewalld()

    def teardown(self):
        while self.undo:
            fn = self.undo.pop()
            try:
                fn()
            except Exception as e:
                log.warning("cleanup step failed: %s", e)

    # ip_forward
    def _enable_forwarding(self):
        path = "/proc/sys/net/ipv4/ip_forward"
        with open(path) as f:
            old = f.read().strip()
        if old != "1":
            with open(path, "w") as f:
                f.write("1")
            log.info("Enabled IPv4 forwarding (will restore to %s on exit)", old)

            def restore():
                with open(path, "w") as f:
                    f.write(old)
            self._add(restore)

    # iptables
    def _iptables_works(self):
        return run(["iptables", "-t", "nat", "-S", "POSTROUTING"], check=False).returncode == 0

    def _ipt(self, table, chain, rule, optional=False, append=False):
        op = "-A" if append else "-I"
        try:
            run(["iptables", "-t", table, op, chain] + rule, quiet=optional)
        except subprocess.CalledProcessError:
            if optional:
                log.debug("optional rule skipped: %s %s %s", table, chain, rule)
                return
            raise
        self._add(lambda: run(["iptables", "-t", table, "-D", chain] + rule, check=False))

    def _setup_iptables(self):
        dc = self.dc_ip
        self._ipt("nat", "POSTROUTING", ["-s", dc, "!", "-d", dc, "-j", "MASQUERADE"])
        self._ipt("filter", "FORWARD", ["-d", dc, "-m", "conntrack",
                                        "--ctstate", "ESTABLISHED,RELATED", "-j", "ACCEPT"])
        self._ipt("filter", "FORWARD", ["-s", dc, "-j", "ACCEPT"])
        # From DreamPi: stop games like PowerSmash sending doubled SYNs.
        # Inserted after the ACCEPT so they end up above it.
        syn = ["-s", dc, "-p", "tcp", "--syn", "--sport", "3200:3205",
               "-m", "recent", "--name", "dreamdial_syn", "--rsource", "--rdest"]
        self._ipt("filter", "FORWARD", syn + ["--set"], optional=True)
        self._ipt("filter", "FORWARD", syn + ["--update", "--seconds", "1",
                                              "--hitcount", "1", "-j", "DROP"], optional=True)
        # From DreamPi: the Dreamcast sends TTL 30, which is too low for some routes.
        self._ipt("mangle", "FORWARD", ["-s", dc, "-j", "TTL", "--ttl-set", "64"],
                  optional=True, append=True)
        log.info("Added temporary iptables NAT rules for %s", dc)

    # nft (fallback when there is no iptables)
    def _setup_nft(self):
        dc = self.dc_ip
        ruleset = """
table ip dreamdial {
    chain postrouting {
        type nat hook postrouting priority srcnat; policy accept;
        ip saddr %(dc)s ip daddr != %(dc)s masquerade
    }
    chain forward {
        type filter hook forward priority filter - 5; policy accept;
        ip saddr %(dc)s accept
        ip daddr %(dc)s ct state established,related accept
    }
    chain input {
        type filter hook input priority filter - 5; policy accept;
        ip saddr %(dc)s udp dport 53 accept
    }
}
""" % {"dc": dc}
        subprocess.run(["nft", "-f", "-"], input=ruleset, text=True, check=True)
        self._add(lambda: run(["nft", "delete", "table", "ip", "dreamdial"], check=False))
        # Optional, from DreamPi: raise the Dreamcast's TTL of 30 to 64.
        run(["nft", "insert", "rule", "ip", "dreamdial", "forward",
             "ip", "saddr", dc, "ip", "ttl", "set", "64"], check=False, quiet=True)
        log.info("Added temporary nft table dreamdial for %s", dc)

    # firewalld (runtime-only changes)
    def _setup_firewalld(self):
        dc = self.dc_ip
        fw = ["firewall-cmd"]
        zone = run(fw + ["--get-default-zone"], check=False).stdout.strip() or "public"
        if run(fw + ["--zone", zone, "--query-masquerade"], check=False).returncode != 0:
            run(fw + ["--zone", zone, "--add-masquerade"], check=False)
            self._add(lambda: run(fw + ["--zone", zone, "--remove-masquerade"], check=False))
        run(fw + ["--zone", "trusted", "--add-source", dc + "/32"], check=False)
        self._add(lambda: run(fw + ["--zone", "trusted", "--remove-source", dc + "/32"], check=False))
        log.info("firewalld: temporary runtime rules added (zone %s)", zone)

    # --- extras (iptables only) ---
    def _need_iptables(self, what):
        if not self.use_iptables:
            log.warning("%s needs iptables; skipped", what)
            return False
        return True

    def allow_dns(self, local_ip):
        """Let the Dreamcast reach our DNS proxy even if the host firewall
        blocks incoming traffic."""
        if self.use_iptables:
            self._ipt("filter", "INPUT", ["-s", self.dc_ip, "-d", local_ip, "-p", "udp",
                                          "--dport", "53", "-j", "ACCEPT"])

    def allow_tcp(self, local_ip, port):
        """Same, for a TCP service of ours (the VMU page)."""
        if self.use_iptables:
            self._ipt("filter", "INPUT", ["-s", self.dc_ip, "-d", local_ip, "-p", "tcp",
                                          "--dport", str(port), "-j", "ACCEPT"])

    def web_to_local(self, on, local_ip, port):
        """In-game browser redirect: the Dreamcast's TCP port 80 connections (any address) -> our VMU page."""
        if not self._need_iptables("In-game browser redirect"):
            return
        rule = ["-s", self.dc_ip, "-p", "tcp", "--dport", "80", "!", "-d", local_ip,
                "-j", "DNAT", "--to-destination", "%s:%d" % (local_ip, port)]
        if on and not getattr(self, "web_redirect_on", False):
            run(["iptables", "-t", "nat", "-I", "PREROUTING"] + rule, check=False)
            self.web_redirect_on = True
            if not getattr(self, "web_redirect_undo", False):     # cleanup at exit, if still on then
                self.web_redirect_undo = True
                self._add(lambda: self.web_redirect_on and
                          run(["iptables", "-t", "nat", "-D", "PREROUTING"] + rule, check=False))
        elif not on and getattr(self, "web_redirect_on", False):
            run(["iptables", "-t", "nat", "-D", "PREROUTING"] + rule, check=False)
            self.web_redirect_on = False

    def add_packet_fixes(self, queue):
        """Send the packets DreamPi's dcgamespy/dc2k2/dcvoip handle to our
        NFQUEUE. --queue-bypass lets traffic through if the handler isn't running."""
        if not self._need_iptables("Packet fixes"):
            return False
        dc = self.dc_ip
        q = ["-j", "NFQUEUE", "--queue-num", str(queue), "--queue-bypass"]
        rules = [
            ["-s", dc, "-p", "tcp", "--tcp-flags", "ALL", "SYN,PSH"],            # dcgamespy
            ["-d", dc, "-p", "tcp", "--dport", "5011", "--tcp-flags", "PSH", "PSH"],  # dc2k2
            ["-s", dc, "-p", "udp", "--sport", "1285", "--dport", "1285"],        # dcvoip out
            ["-d", dc, "-p", "udp", "--sport", "1285", "--dport", "1285"],        # dcvoip in
        ]
        before = len(self.undo)
        for r in rules:
            self._ipt("mangle", "FORWARD", r + q, optional=True, append=True)
        if len(self.undo) == before:
            log.warning("Packet fixes unavailable (kernel lacks NFQUEUE support?)")
            return False
        return True

    def add_redirects(self, entries):
        """DreamPi's dcnatrules: send traffic for dead server IPs to new ones."""
        if not self._need_iptables("Server redirects"):
            return
        for old, new, port, proto in entries:
            rule = ["-s", self.dc_ip, "-d", old, "-p", proto]
            if port:
                rule += ["--dport", port, "-j", "DNAT", "--to-destination", "%s:%s" % (new, port)]
            else:
                rule += ["-j", "DNAT", "--to-destination", new]
            self._ipt("nat", "PREROUTING", rule, optional=True)
        log.info("Added %d server redirects", len(entries))

    def add_port_forwards(self, lan_iface, ports):
        """Forward game ports arriving on the LAN interface to the Dreamcast."""
        if not self._need_iptables("Port forwarding"):
            return False
        if not self.dnat_accept_added:
            self._ipt("filter", "FORWARD", ["-d", self.dc_ip, "-m", "conntrack",
                                            "--ctstate", "DNAT", "-j", "ACCEPT"])
            self.dnat_accept_added = True
        for port, proto, _game in ports:
            self._ipt("nat", "PREROUTING", ["-i", lan_iface, "-p", proto.lower(),
                                            "--dport", port_spec(port), "-j", "DNAT",
                                            "--to-destination", self.dc_ip], optional=True)
        return True


class ModemManagerGuard:
    """ModemManager probes USB modems and will fight us for the port."""

    def __init__(self):
        self.stopped = False

    def __enter__(self):
        if run(["systemctl", "is-active", "--quiet", "ModemManager"], check=False).returncode == 0:
            log.info("Stopping ModemManager while DreamDial runs (restarted on exit)")
            run(["systemctl", "stop", "ModemManager"], check=False)
            self.stopped = True
            time.sleep(1)
        return self

    def __exit__(self, *exc):
        if self.stopped:
            run(["systemctl", "start", "ModemManager"], check=False)
            log.info("Restarted ModemManager")


# --------------------------------------------------------------------------- #
# DNS: tiny forwarding proxy (replaces DreamPi's dnsmasq). Seeing the queries
# is what lets Dreamcast Now know which game is being played.
# --------------------------------------------------------------------------- #

IP_FREEBIND = 15  # bind to the PPP address before the interface exists


def dns_qname(msg):
    """Return the first question's name from a DNS message, or None."""
    try:
        off, labels = 12, []
        while True:
            n = msg[off]
            if n == 0:
                return ".".join(labels).lower()
            if n & 0xC0:
                return None
            labels.append(msg[off + 1:off + 1 + n].decode("ascii", "replace"))
            off += 1 + n
    except IndexError:
        return None


def dns_query_a(name, server, timeout=3.0):
    """Minimal A-record lookup against a specific server. Returns an IP string or None."""
    qid = random.randint(0, 0xFFFF)
    q = struct.pack("!HHHHHH", qid, 0x0100, 1, 0, 0, 0)
    for label in name.split("."):
        q += bytes([len(label)]) + label.encode()
    q += b"\x00" + struct.pack("!HH", 1, 1)
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.settimeout(timeout)
    try:
        s.sendto(q, (server, 53))
        resp = s.recv(2048)
    except OSError:
        return None
    finally:
        s.close()
    try:
        rid, _flags, qd, an = struct.unpack_from("!HHHH", resp)
        if rid != qid:
            return None
        off = 12

        def skip_name(o):
            while True:
                n = resp[o]
                if n == 0:
                    return o + 1
                if n & 0xC0:
                    return o + 2
                o += 1 + n
        for _ in range(qd):
            off = skip_name(off) + 4
        for _ in range(an):
            off = skip_name(off)
            rtype, _cls, _ttl, rdlen = struct.unpack_from("!HHIH", resp, off)
            off += 10
            if rtype == 1 and rdlen == 4:
                return socket.inet_ntoa(resp[off:off + 4])
            off += rdlen
    except (struct.error, IndexError):
        pass
    return None


def dns_local_answer(msg, ip):
    """Reply to a query with one A record (or no records for other types)."""
    off = 12
    while msg[off] != 0:
        off += 1 + msg[off]
    qend = off + 5
    qtype = struct.unpack_from("!H", msg, off + 1)[0]
    question = msg[12:qend]
    answers = b""
    if qtype in (1, 255):
        answers = struct.pack("!HHHIH", 0xC00C, 1, 1, 60, 4) + socket.inet_aton(ip)
    rd = struct.unpack_from("!H", msg, 2)[0] & 0x0100
    return (struct.pack("!HHHHHH", struct.unpack_from("!H", msg)[0], 0x8480 | rd, 1,
                        1 if answers else 0, 0, 0) + question + answers)


class DnsProxy(threading.Thread):
    def __init__(self, listen_ip, upstreams, on_query=None, local_names=None, dead_to=None):
        super().__init__(daemon=True)
        self.dead_to = dead_to                 # IP for NXDOMAIN names while DeadSites.on (None = never)
        self.upstreams = upstreams
        self.on_query = on_query
        self.local_names = local_names or {}   # name -> IP we answer ourselves
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.sock.setsockopt(socket.SOL_IP, IP_FREEBIND, 1)
        self.sock.bind((listen_ip, 53))
        self.sock.settimeout(0.5)
        self.running = True

    def run(self):
        while self.running:
            try:
                msg, client = self.sock.recvfrom(4096)
            except socket.timeout:
                continue
            except OSError:
                break
            threading.Thread(target=self._handle, args=(msg, client), daemon=True).start()

    def _handle(self, msg, client):
        name = dns_qname(msg)
        if name and self.on_query:
            try:
                self.on_query(name)
            except Exception:
                log.exception("DNS query hook failed")
        if name in self.local_names:
            try:
                self.sock.sendto(dns_local_answer(msg, self.local_names[name]), client)
            except (OSError, IndexError, struct.error):
                pass
            return
        for server in self.upstreams:
            s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
            s.settimeout(2.5)
            try:
                s.sendto(msg, (server, 53))
                reply = s.recv(4096)
                if (self.dead_to and DeadSites.on and name and "." in name and len(reply) > 3
                        and reply[3] & 0x0F == 3):     # NXDOMAIN: the site is gone -> VMU page
                    log.info("In-game browser redirect: %s no longer exists, sent to the VMU page", name)
                    reply = dns_local_answer(msg, self.dead_to)
                self.sock.sendto(reply, client)
                return
            except OSError:
                continue
            finally:
                s.close()
        log.warning("DNS lookup for %s failed on all upstream servers", name)

    def stop(self):
        self.running = False
        self.sock.close()


# --------------------------------------------------------------------------- #
# Dreamcast Now (https://dreamcast.online/now) - same protocol as DreamPi's dcnow.py
# --------------------------------------------------------------------------- #

def dcnow_id_arg(v):
    v = v.strip().lower()
    if not re.fullmatch(r"[0-9a-f]{64}", v):
        raise argparse.ArgumentTypeError("a Dreamcast Now ID is 64 hex digits")
    return v


class DreamcastNow:
    API = "https://dcnow-2016.appspot.com/api/update/{mac}/"
    INTERVAL = 15
    # Hostnames shared by several games: report once per session (as DreamPi does).
    SHARED_DOMAINS = ("gameloft", "onsen0.overworks.isao.net")

    def __init__(self, enabled=True, dcnow_id=None):
        self.enabled = enabled
        mac = "%012X" % uuid.getnode()
        self.mac_hash = dcnow_id or hashlib.sha256(":".join(mac[i:i + 2] for i in range(0, 12, 2))
                                                   .encode()).hexdigest()
        self.latest_domain = None
        self.sent_shared = set()
        self.stop_event = threading.Event()
        self.thread = None

    def saw_query(self, domain):
        if "appspot" not in domain:
            self.latest_domain = domain

    def go_online(self):
        if not self.enabled:
            return
        self.stop_event.clear()
        self.sent_shared.clear()
        self.latest_domain = None
        self.thread = threading.Thread(target=self._run, daemon=True)
        self.thread.start()
        # only the 6 characters Dreamcast Now shows publicly anyway (Unnamed_xxxxxx):
        # the full ID is enough to change this profile's name on the site
        log.info("Dreamcast Now: online (id %s...)", self.mac_hash[:6])
        status("dcnow", "online")

    def go_offline(self):
        if self.thread:
            self.stop_event.set()
            self.thread.join(5)
            self.thread = None
            log.info("Dreamcast Now: offline")
            status("dcnow", "offline")

    def _post(self):
        data = {}
        domain = self.latest_domain
        if domain:
            shared = next((d for d in self.SHARED_DOMAINS if d in domain), None)
            if shared is None or shared not in self.sent_shared:
                if shared:
                    self.sent_shared.add(shared)
                data["dns_query"] = hashlib.sha256(domain.encode()).hexdigest()
                log.debug("Dreamcast Now: reporting %s", domain)
        req = urllib.request.Request(
            self.API.format(mac=self.mac_hash),
            data=urllib.parse.urlencode(data).encode(),
            headers={"User-Agent": "Mozilla/4.0 (compatible; MSIE 5.5; Windows NT), Dreamcast Now"})
        urllib.request.urlopen(req, timeout=15).read()

    def _run(self):
        failing = 0                       # a single slow answer is normal for the site: say so after 2 in a row
        while not self.stop_event.is_set():
            try:
                self._post()
                if failing >= 2:
                    log.info("Dreamcast Now: updates working again")
                failing = 0
            except Exception as e:
                failing += 1
                if failing == 2:
                    log.info("Dreamcast Now updates failing (2 in a row): %s", e)
                else:
                    log.debug("Dreamcast Now update failed: %s", e)
            self.stop_event.wait(self.INTERVAL)


# --------------------------------------------------------------------------- #
# Packet fixes: pure-Python NFQUEUE re-implementation of DreamPi's ARM helpers
#   dcgamespy - clear PSH on the Dreamcast's SYN+PSH packets (GameSpy games)
#   dc2k2     - NBA 2K2 challenge: write the server's IP into the payload
#   dcvoip    - Planet Ring voice chat: write real IPs into the payload
# --------------------------------------------------------------------------- #

def inet_checksum(data):
    if len(data) % 2:
        data += b"\x00"
    s = sum(struct.unpack("!%dH" % (len(data) // 2), data))
    while s >> 16:
        s = (s & 0xFFFF) + (s >> 16)
    return ~s & 0xFFFF


def fix_l4_checksum(pkt, ihl, proto):
    total = struct.unpack_from("!H", pkt, 2)[0]
    seg_len = total - ihl
    csum_off = ihl + (16 if proto == 6 else 6)
    pkt[csum_off:csum_off + 2] = b"\x00\x00"
    pseudo = bytes(pkt[12:20]) + struct.pack("!BBH", 0, proto, seg_len)
    c = inet_checksum(pseudo + bytes(pkt[ihl:ihl + seg_len]))
    if proto == 17 and c == 0:
        c = 0xFFFF
    struct.pack_into("!H", pkt, csum_off, c)


def fix_ip_checksum(pkt, ihl):
    pkt[10:12] = b"\x00\x00"
    struct.pack_into("!H", pkt, 10, inet_checksum(bytes(pkt[:ihl])))


def dreamcast_packet_fix(raw, dc_ip, public_ip):
    """Return the modified packet, or None if unchanged."""
    pkt = bytearray(raw)
    if len(pkt) < 20:
        return None
    ihl = (pkt[0] & 0x0F) * 4
    proto = pkt[9]
    from_dc = bytes(pkt[12:16]) == dc_ip
    changed = False
    if proto == 6 and len(pkt) >= ihl + 20:
        flags = pkt[ihl + 13]
        if from_dc:
            if flags & 0x08 and flags & 0x02:            # dcgamespy
                pkt[ihl + 13] = flags & 0xF7
                changed = True
        else:                                            # dc2k2
            thl = (pkt[ihl + 12] >> 4) * 4
            seg_len = struct.unpack_from("!H", pkt, 2)[0] - ihl
            off = ihl + thl
            if (off + 5 < seg_len and flags & 0x08 and flags & 0x10
                    and len(pkt) > off + 4 and pkt[off] == 1):
                pkt[off + 1:off + 5] = pkt[12:16]
                changed = True
        if changed:
            fix_l4_checksum(pkt, ihl, 6)
    elif proto == 17 and len(pkt) >= ihl + 8:            # dcvoip
        n = struct.unpack_from("!H", pkt, ihl + 4)[0] - 4
        off = {60: 0x46, 28: 0x2A}.get(n)
        if off is not None and len(pkt) >= off + 4:
            if from_dc:
                if public_ip:
                    pkt[off:off + 4] = public_ip
                    changed = True
            else:
                pkt[off:off + 4] = pkt[12:16]
                changed = True
            if changed:
                fix_ip_checksum(pkt, ihl)
                fix_l4_checksum(pkt, ihl, 17)
    return bytes(pkt) if changed else None


class NFQueue(threading.Thread):
    """Minimal NFQUEUE client speaking nfnetlink directly (no libnetfilter_queue)."""
    NETLINK_NETFILTER = 12
    SUBSYS_QUEUE = 3
    MSG_PACKET, MSG_VERDICT, MSG_CONFIG = 0, 1, 2
    NLM_F_REQUEST, NLM_F_ACK = 1, 4
    NLMSG_ERROR = 2
    CFG_CMD, CFG_PARAMS = 1, 2
    CMD_BIND = 1
    A_PACKET_HDR, A_VERDICT_HDR, A_PAYLOAD = 1, 2, 10
    NF_ACCEPT = 1

    def __init__(self, queue_num, handler):
        super().__init__(daemon=True)
        self.queue = queue_num
        self.handler = handler
        self.seq = 0
        self.running = True
        self.sock = socket.socket(socket.AF_NETLINK, socket.SOCK_RAW, self.NETLINK_NETFILTER)
        self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 1 << 20)
        self.sock.bind((0, 0))
        self._config(struct.pack("!BBH", self.CMD_BIND, 0, socket.AF_INET), self.CFG_CMD)
        self._config(struct.pack("!IB", 0xFFFF, 2), self.CFG_PARAMS)   # copy whole packet

    def _msg(self, msg_type, flags, attrs):
        body = struct.pack("BB", socket.AF_UNSPEC, 0) + struct.pack("!H", self.queue)
        for atype, data in attrs:
            body += struct.pack("HH", 4 + len(data), atype) + data
            body += b"\x00" * (-len(data) % 4)
        self.seq += 1
        hdr = struct.pack("IHHII", 16 + len(body), (self.SUBSYS_QUEUE << 8) | msg_type,
                          flags, self.seq, 0)
        return hdr + body

    def _config(self, data, attr):
        self.sock.send(self._msg(self.MSG_CONFIG, self.NLM_F_REQUEST | self.NLM_F_ACK,
                                 [(attr, data)]))
        resp = self.sock.recv(4096)
        mtype = struct.unpack_from("H", resp, 4)[0]
        if mtype == self.NLMSG_ERROR:
            err = struct.unpack_from("i", resp, 16)[0]
            if err:
                raise OSError(-err, "NFQUEUE config failed: " + os.strerror(-err))

    def run(self):
        self.sock.settimeout(0.5)
        while self.running:
            try:
                buf = self.sock.recv(1 << 17)
            except socket.timeout:
                continue
            except OSError as e:
                if e.errno == errno.ENOBUFS:
                    continue
                break
            off = 0
            while off + 16 <= len(buf):
                mlen, mtype = struct.unpack_from("IH", buf, off)
                if mlen < 16:
                    break
                if mtype == (self.SUBSYS_QUEUE << 8) | self.MSG_PACKET:
                    self._packet(buf[off + 20:off + mlen])
                off += (mlen + 3) & ~3

    def _packet(self, attrs):
        pid, payload, off = None, None, 0
        while off + 4 <= len(attrs):
            alen, atype = struct.unpack_from("HH", attrs, off)
            if alen < 4:
                break
            atype &= 0x3FFF
            data = attrs[off + 4:off + alen]
            if atype == self.A_PACKET_HDR:
                pid = struct.unpack_from("!I", data)[0]
            elif atype == self.A_PAYLOAD:
                payload = data
            off += (alen + 3) & ~3
        if pid is None:
            return
        new = None
        if payload:
            try:
                new = self.handler(payload)
            except Exception:
                log.exception("packet fix failed")
        out = [(self.A_VERDICT_HDR, struct.pack("!II", self.NF_ACCEPT, pid))]
        if new is not None:
            out.append((self.A_PAYLOAD, new))
        try:
            self.sock.send(self._msg(self.MSG_VERDICT, self.NLM_F_REQUEST, out))
        except OSError as e:
            log.warning("NFQUEUE verdict failed: %s", e)

    def stop(self):
        self.running = False
        self.join(2)
        self.sock.close()


def nfqueue_selftest_child():
    """Runs inside a throwaway network namespace (see nfqueue_selftest).
    Queues a UDP packet on loopback, rewrites its payload, checks it arrives."""
    subprocess.run(["ip", "link", "set", "lo", "up"], check=True)
    subprocess.run(["iptables", "-t", "mangle", "-A", "INPUT", "-p", "udp", "--dport", "9",
                    "-j", "NFQUEUE", "--queue-num", "1"], check=True,
                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)

    def rewrite(p):
        b = bytearray(p)
        ihl = (b[0] & 0x0F) * 4
        b[ihl + 8:ihl + 13] = b"HELLO"
        b[ihl + 6:ihl + 8] = b"\x00\x00"   # no UDP checksum (loopback's is partial)
        return bytes(b)
    q = NFQueue(1, rewrite)
    q.start()
    r = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    r.bind(("127.0.0.1", 9))
    r.settimeout(2)
    socket.socket(socket.AF_INET, socket.SOCK_DGRAM).sendto(b"world", ("127.0.0.1", 9))
    try:
        ok = r.recv(64) == b"HELLO"
    except socket.timeout:
        ok = False
    sys.exit(0 if ok else 1)


def nfqueue_selftest():
    """True if the kernel accepts packets rewritten through our NFQUEUE client.
    If it doesn't, enabling the fixes would drop game traffic instead of fixing it."""
    if not shutil.which("unshare"):
        return True   # can't test; behave like DreamPi and enable them
    try:
        res = subprocess.run(["unshare", "-n", sys.executable, "-I", os.path.abspath(__file__),
                              "--_nfqueue-selftest"], timeout=15,
                             stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        return res.returncode == 0
    except (OSError, subprocess.TimeoutExpired):
        return False


# --------------------------------------------------------------------------- #
# dcnatrules: redirects from dead game-server IPs to their replacements
# --------------------------------------------------------------------------- #

DCNAT_URL = "https://shumania.ddns.net/dnat.txt"


def load_redirects():
    cache = os.path.join(os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "dreamdial"), "dcnat.txt")
    text = None
    try:
        with urllib.request.urlopen(DCNAT_URL, timeout=5) as r:
            text = r.read().decode("utf-8", "replace")
        try:
            with open(cache, "w") as f:
                f.write(text)
        except OSError:
            pass
    except Exception as e:
        log.info("Could not download server redirect list (%s)", e)
        try:
            with open(cache) as f:
                text = f.read()
            log.info("Using cached redirect list")
        except OSError:
            return []
    entries = []
    for line in text.splitlines():
        parts = line.split()
        if len(parts) < 2:
            continue
        try:
            ipaddress.ip_address(parts[0])
            new = ipaddress.ip_address(parts[1])
        except ValueError:
            continue
        if new.is_private:
            continue   # only reachable through DreamPi's DCNet VPN
        port = parts[2] if len(parts) > 2 and parts[2].isdigit() else None
        proto = parts[3].lower() if len(parts) > 3 and parts[3].lower() in ("tcp", "udp") else "tcp"
        entries.append((parts[0], str(new), port, proto))
    return entries


# --------------------------------------------------------------------------- #
# UPnP port forwarding (stdlib-only IGD client), same port list as DreamPi
# --------------------------------------------------------------------------- #

GAME_PORTS = [
    (1028, "UDP", "Planet Ring"),
    (1285, "UDP", "Planet Ring"),
    (3512, "TCP", "The Next Tetris: Online Edition"),
    (3512, "UDP", "The Next Tetris: Online Edition"),
    (6001, "UDP", "Ooga Booga"),
    (6500, "UDP", "PBA Tour Bowling 2001 / Starlancer"),
    (7648, "UDP", "Planet Ring"),
    (7980, "UDP", "Alien Front Online"),
    (9789, "UDP", "ChuChu Rocket!"),
    (13139, "UDP", "PBA Tour Bowling 2001"),
    (13713, "UDP", "World Series Baseball 2K2"),
    (17219, "TCP", "Worms World Party"),
    (37171, "UDP", "World Series Baseball 2K2"),
    (47624, "TCP", "PBA Tour Bowling 2001 / Starlancer"),
    ((2300, 2400), "TCP", "PBA Tour Bowling 2001 / Starlancer"),
    ((2300, 2400), "UDP", "PBA Tour Bowling 2001 / Starlancer"),
]


def port_spec(port):
    return "%d:%d" % port if isinstance(port, tuple) else str(port)


def expand_ports(port):
    return range(port[0], port[1] + 1) if isinstance(port, tuple) else [port]


def lan_route():
    """(interface, our LAN IP) used for internet traffic."""
    out = run(["ip", "-4", "route", "get", "1.1.1.1"], check=False).stdout
    dev = re.search(r"\bdev (\S+)", out)
    src = re.search(r"\bsrc (\S+)", out)
    return (dev.group(1) if dev else None, src.group(1) if src else None)


class UPnP:
    SERVICES = ("WANIPConnection", "WANPPPConnection")

    def __init__(self):
        self.control_url = None
        self.service_type = None
        self.added = []

    def discover(self, timeout=3.0):
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        s.settimeout(timeout)
        locations = []
        try:
            for st in ("urn:schemas-upnp-org:device:InternetGatewayDevice:1",
                       "urn:schemas-upnp-org:device:InternetGatewayDevice:2"):
                req = ("M-SEARCH * HTTP/1.1\r\nHOST: 239.255.255.250:1900\r\n"
                       'MAN: "ssdp:discover"\r\nMX: 2\r\nST: %s\r\n\r\n' % st)
                s.sendto(req.encode(), ("239.255.255.250", 1900))
            end = time.monotonic() + timeout
            while time.monotonic() < end:
                try:
                    data = s.recv(4096).decode("utf-8", "replace")
                except socket.timeout:
                    break
                m = re.search(r"^location:\s*(\S+)", data, re.I | re.M)
                if m and m.group(1) not in locations:
                    locations.append(m.group(1))
        finally:
            s.close()
        for loc in locations:
            try:
                with urllib.request.urlopen(loc, timeout=5) as r:
                    root = ET.fromstring(r.read())
            except Exception:
                continue
            base = loc
            for el in root.iter():
                if el.tag.endswith("URLBase") and el.text:
                    base = el.text.strip()
            for svc in root.iter():
                if not svc.tag.endswith("}service") and svc.tag != "service":
                    continue
                fields = {c.tag.split("}")[-1]: (c.text or "").strip() for c in svc}
                stype = fields.get("serviceType", "")
                if any(n in stype for n in self.SERVICES) and fields.get("controlURL"):
                    self.service_type = stype
                    self.control_url = urllib.parse.urljoin(base, fields["controlURL"])
                    return True
        return False

    def _soap(self, action, args):
        body = "".join("<%s>%s</%s>" % (k, v, k) for k, v in args)
        env = ('<?xml version="1.0"?><s:Envelope xmlns:s="http://schemas.xmlsoap.org/soap/envelope/" '
               's:encodingStyle="http://schemas.xmlsoap.org/soap/encoding/"><s:Body>'
               '<u:%s xmlns:u="%s">%s</u:%s></s:Body></s:Envelope>'
               % (action, self.service_type, body, action))
        req = urllib.request.Request(self.control_url, data=env.encode(), headers={
            "Content-Type": 'text/xml; charset="utf-8"',
            "SOAPAction": '"%s#%s"' % (self.service_type, action)})
        with urllib.request.urlopen(req, timeout=5) as r:
            r.read()

    def add(self, port, proto, client, desc):
        self._soap("AddPortMapping", [
            ("NewRemoteHost", ""), ("NewExternalPort", port), ("NewProtocol", proto),
            ("NewInternalPort", port), ("NewInternalClient", client), ("NewEnabled", 1),
            ("NewPortMappingDescription", desc), ("NewLeaseDuration", 0)])
        self.added.append((port, proto))

    def remove_all(self):
        for port, proto in self.added:
            try:
                self._soap("DeletePortMapping", [("NewRemoteHost", ""),
                                                 ("NewExternalPort", port), ("NewProtocol", proto)])
            except Exception:
                pass
        if self.added:
            log.info("Removed %d UPnP port mappings from the router", len(self.added))
        self.added = []


def setup_port_forwarding(net, upnp):
    iface, lan_ip = lan_route()
    if not iface or not lan_ip:
        log.warning("Port forwarding: could not find the LAN interface")
        return
    if not net.add_port_forwards(iface, GAME_PORTS):
        return
    log.info("Port forwarding: game ports on %s now go to the Dreamcast", iface)
    if not upnp.discover():
        log.info("Port forwarding: no UPnP router found; forward the ports to %s "
                 "on your router manually if a game needs them", lan_ip)
        return
    ok = fail = 0
    for port, proto, game in GAME_PORTS:
        for p in expand_ports(port):
            try:
                upnp.add(p, proto, lan_ip, "DreamDial: %s" % game)
                ok += 1
            except Exception:
                fail += 1
    log.info("Port forwarding: router accepted %d UPnP mappings (%d refused)", ok, fail)


# --------------------------------------------------------------------------- #
# Main loop
# --------------------------------------------------------------------------- #

def listen_for_dial(modem):
    """Play dial tone until the Dreamcast dials a number. Returns the digits."""
    modem.start_dial_tone()
    log.info("Waiting for the Dreamcast to dial... (dial tone is playing)")
    status("state", "listening")
    digits = ""
    last_digit = None
    pending_dle = False
    heard_tone = False
    last_status = time.monotonic()
    while True:
        modem.feed_dial_tone()
        data = modem.port.read(0.02)
        if data:
            log.debug("modem -> %r", data)
        for b in data:
            if pending_dle:
                pending_dle = False
                ch = chr(b)
                if ch in "0123456789*#":
                    if not digits:
                        log.info("Hearing digits...")
                    digits += ch
                    last_digit = time.monotonic()
                elif b != DLE:
                    # The modem hears its own dial tone every few seconds; say so once.
                    level = logging.DEBUG if ch == "d" and heard_tone else logging.INFO
                    heard_tone = heard_tone or ch == "d"
                    log.log(level, "Modem reports: %s", DLE_EVENTS.get(ch, "event <DLE>%r" % ch))
            elif b == DLE:
                pending_dle = True
            elif digits and chr(b) in "0123456789*#":
                # Some modems send further digits without a DLE prefix.
                digits += chr(b)
                last_digit = time.monotonic()
        if time.monotonic() - last_status > 30:
            last_status = time.monotonic()
            log.info("Still waiting (no digits heard yet)")
        if digits and time.monotonic() - last_digit > DIGIT_TIMEOUT:
            if digits in ("*70", "*69"):
                log.info("Heard prefix %s, still listening", digits)
                digits = ""
                continue
            return digits


# Download shaper for hardware modems. A modem has its own send buffer, and the serial link to it is
# faster than the phone line, so during a download the queue builds up inside the modem where nothing
# can manage it, and a game packet waits behind seconds of web page. Cake on the ppp interface, set
# just under the line rate, keeps that queue in the kernel instead (same idea as pppbridge's --shape).
# A hardware modem on our side is an analog modem, so the link is V.34 at most: 33.6k each way.
SHAPE_DEFAULT = 0.85
SHAPE_MAX_RATE = 33600
SHAPE_FALLBACK_RATE = 28800   # CONNECT gave no line speed (or the serial port speed instead)


def connect_line_rate(line):
    """Line speed from a CONNECT result ('CONNECT 31200/ARQ/V34/LAPM' -> 31200). None when the
    modem gave none, or gave a serial port speed (57600, 115200) rather than the line speed."""
    if isinstance(line, bytes):
        line = line.decode(errors="replace")
    m = re.match(r"\s*CONNECT\s+(\d+)", line or "")
    if not m:
        return None
    rate = int(m.group(1))
    return rate if 1200 <= rate <= SHAPE_MAX_RATE else None


def shaper_bandwidth(connect_line, fraction):
    """bit/s to give cake, and the line rate it was taken from."""
    rate = connect_line_rate(connect_line) or SHAPE_FALLBACK_RATE
    return int(rate * fraction), rate


def find_ppp_dev(local_ip):
    """The ppp interface that has our end of the link (None until pppd has set it up)."""
    try:
        out = subprocess.run(["ip", "-o", "-4", "addr", "show"], capture_output=True, text=True,
                             timeout=2).stdout
    except (OSError, subprocess.SubprocessError):
        return None
    for ln in out.splitlines():
        f = ln.split()
        if len(f) > 3 and f[1].startswith("ppp") and f[3].split("/")[0] == local_ip:
            return f[1]
    return None


def start_shaper(connect_line, fraction, local_ip, pppd):
    """Waits (in the background) for pppd to bring the link up, then puts cake on it. The qdisc goes
    away with the interface when the call ends."""
    if fraction <= 0:
        return
    if not shutil.which("tc"):
        log.warning("Download shaper off: 'tc' is missing (Arch: pacman -S iproute2)")
        return
    bw, rate = shaper_bandwidth(connect_line, fraction)
    if connect_line_rate(connect_line) is None:
        log.info("Modem didn't report the line speed, shaping as if %d bit/s", rate)

    def run():
        deadline = time.monotonic() + 60
        while time.monotonic() < deadline and pppd.poll() is None:
            dev = find_ppp_dev(local_ip)
            if dev:
                r = subprocess.run(["tc", "qdisc", "replace", "dev", dev, "root", "cake", "bandwidth",
                                    "%dbit" % bw, "besteffort", "overhead", "10"],
                                   capture_output=True, text=True, timeout=5)
                if r.returncode == 0:
                    log.info("Download shaper on %s: %d bit/s (%.2f x line %d)", dev, bw, fraction, rate)
                else:
                    log.warning("Download shaper failed: %s", r.stderr.strip())
                return
            time.sleep(0.5)
    threading.Thread(target=run, daemon=True).start()


def run_ppp(modem, local_ip, dc_ip, dns, verbose, use_pap):
    args = ["pppd", modem.path, str(SERIAL_SPEED),
            "nodetach", "modem", "unit", "77",
            "%s:%s" % (local_ip, dc_ip),
            "noproxyarp", "nodefaultroute", "noccp", "nopersist", "maxfail", "1",
            "lcp-echo-interval", "10", "lcp-echo-failure", "3", "lcp-echo-adaptive"]
    for server in dns:
        args += ["ms-dns", server]
    if use_pap:
        args += ["auth", "require-pap"]
    else:
        args += ["noauth"]
    if verbose:
        args += ["debug"]
    log.info("Starting pppd")
    # Let pppd open the port while we still hold it, so the line isn't dropped.
    modem.port.release_exclusive()
    proc = subprocess.Popen(args)
    time.sleep(2)
    modem.close()
    return proc


class PapSecrets:
    """Temporary /etc/ppp/pap-secrets accepting any login (DreamPi's setup)."""
    PATH = "/etc/ppp/pap-secrets"

    def __init__(self, enabled):
        self.enabled = enabled
        self.backup = None
        self.existed = False

    def __enter__(self):
        if self.enabled:
            self.existed = os.path.exists(self.PATH)
            if self.existed:
                with open(self.PATH) as f:
                    self.backup = f.read()
            with open(self.PATH, "w") as f:
                f.write('# temporary, written by dreamdial_engine.py\n*\t*\t""\t*\n')
            os.chmod(self.PATH, 0o600)
        return self

    def __exit__(self, *exc):
        if self.enabled:
            if self.existed:
                with open(self.PATH, "w") as f:
                    f.write(self.backup)
            else:
                os.remove(self.PATH)


NFQUEUE_NUM = 4277


def start_services(opts, net, local_ip, dc_ip, dcnow, upnp):
    """Start the DreamPi extras. Returns (dns servers to give the Dreamcast, threads)."""
    threads = []
    upstream = opts.dns or DEFAULT_DNS

    # VMU saves page for the Dreamcast's browser (http://vmu.local)
    local_names = {}
    if not opts.no_vmu:
        vmu = load_vmu_module()
        if vmu is None:
            log.warning("dreamdial_vmu.py is missing; VMU saves page disabled")
        else:
            try:
                store = vmu.VmuStore(opts.vmu_dir or vmu.default_dir())
                store.ensure()
                web = vmu.VmuWebServer(local_ip, store, allow_ip=dc_ip,
                                       on_change=lambda what: status("vmu", what))
                web.start()
                threads.append(web)
                net.allow_tcp(local_ip, web.port)
                local_names = {name: local_ip for name in vmu.HOSTNAMES}
                DeadSites.listeners.append(lambda on, p=web.port: net.web_to_local(on, local_ip, p))
                url = web.url if not opts.no_dns_proxy else "http://%s%s/" % (
                    local_ip, "" if web.port == 80 else ":%d" % web.port)
                log.info("VMU saves page: %s in the Dreamcast's browser (saves in %s)",
                         url, store.path)
                status("vmu_url", url)
            except OSError as e:
                log.warning("VMU saves page unavailable: %s", e)

    # DNS proxy (lets us see lookups for Dreamcast Now and in the log)
    dns_for_dc = upstream
    if not opts.no_dns_proxy:
        def on_query(name):
            log.info("Dreamcast looked up %s", name)
            status("dns", name)
            dcnow.saw_query(name)
        try:
            proxy = DnsProxy(local_ip, upstream, on_query, local_names, dead_to=local_ip if local_names else None)
            proxy.start()
            threads.append(proxy)
            net.allow_dns(local_ip)
            dns_for_dc = [local_ip]
            log.info("DNS proxy on %s -> %s", local_ip, ", ".join(upstream))
        except OSError as e:
            log.warning("DNS proxy unavailable (%s); Dreamcast will use %s directly "
                        "(Dreamcast Now can't see which game is played)", e, ", ".join(upstream))

    if opts.dead_sites_to_vmu:
        DeadSites.set(True)
    elif DeadSites.on and DeadSites.listeners:     # switched on before the services were up
        DeadSites.on = False
        DeadSites.set(True)

    # dcnatrules
    if not opts.no_redirects:
        entries = load_redirects()
        if entries:
            net.add_redirects(entries)

    # dcgamespy / dc2k2 / dcvoip
    fixes = not opts.no_fixes
    if fixes and not nfqueue_selftest():
        if not os.path.isdir("/lib/modules/" + os.uname().release):
            log.warning("Game packet fixes disabled: your kernel was updated but the PC wasn't "
                        "restarted, so the needed kernel modules can't load. Restart the PC "
                        "to get them back (GameSpy SYN / NBA 2K2 / Planet Ring voice fixes).")
        else:
            log.warning("Game packet fixes disabled: this kernel dropped a test packet rewritten "
                        "via NFQUEUE (GameSpy SYN / NBA 2K2 / Planet Ring voice fixes won't run)")
        status("fixes", "off")
        fixes = False
    if fixes:
        public = dns_query_a("myip.opendns.com", "208.67.222.222")
        if public:
            # not the address itself: people share screenshots of the log
            log.info("Found your public IP (for Planet Ring voice chat)")
        else:
            log.info("Could not find public IP; Planet Ring voice chat runs one-way")
        dc_bytes = socket.inet_aton(dc_ip)
        pub_bytes = socket.inet_aton(public) if public else None
        try:
            q = NFQueue(NFQUEUE_NUM, lambda p: dreamcast_packet_fix(p, dc_bytes, pub_bytes))
            if net.add_packet_fixes(NFQUEUE_NUM):
                q.start()
                threads.append(q)
                log.info("Game packet fixes active (GameSpy SYN, NBA 2K2, Planet Ring voice)")
                status("fixes", "on")
            else:
                q.sock.close()
        except OSError as e:
            log.warning("Game packet fixes unavailable: %s", e)

    if opts.port_forwarding:
        setup_port_forwarding(net, upnp)

    return dns_for_dc, threads


def run_softv90(opts, net, local_ip, dc_ip, dcnow, upnp, threads):
    """The softmodem call loop (one pppbridge.py run per call): Apple USB Modem, or a phone adapter (ATA)."""
    if opts.modem == "ata":
        log.info("Using the phone adapter at %s with SoftV90 (our V.90 software modem)", opts.ata_host)
        status("modem", "Phone adapter at %s (softmodem)" % opts.ata_host)
    else:
        log.info("Using the Apple USB Modem with SoftV90 (our V.90 software modem)")
        status("modem", "Apple USB Modem (softmodem)")
    log.info("PPP link: PC %s <-> Dreamcast %s", local_ip, dc_ip)
    net.setup()
    dns, more = start_services(opts, net, local_ip, dc_ip, dcnow, upnp)
    threads.extend(more)
    log.info("Ready." if GUI_MODE else "Ready. Press Ctrl+C to stop.")

    def connected():
        log.info("Dreamcast connected - have fun!")
        status("state", "connected")
        dcnow.go_online()

    def disconnected():
        dcnow.go_offline()

    while True:
        call = SoftV90Call(local_ip, dc_ip, dns, opts.verbose, opts.pap, dial_tone=not opts.no_dial_tone,
                           listen=opts.listen, listen_always=opts.listen_always, record_calls=opts.record_calls,
                           tone_region=opts.dial_tone, tone_dbm0=opts.tone_level,
                           ata_host=opts.ata_host if opts.modem == "ata" else None, down_max=opts.down_max)
        t0 = time.monotonic()
        code = call.run(connected, disconnected)
        if call.connected:
            dropped = softv90_drop_text(call.end_reason)
            if dropped:
                log.warning("%s (%s) Ready for the next one.", dropped, call.end_reason)
                status("dropped", dropped)
            else:
                log.info("Call ended, ready for the next one")
                status("state", "ended")
        elif call.answered and softv90_drop_text(call.end_reason):
            failed = softv90_drop_text(call.end_reason).replace("Call dropped", "Couldn't connect", 1)
            log.warning("%s (%s) Ready for the next one.", failed, call.end_reason)
            status("dropped", failed)
        elif code != 0:
            log.warning("SoftV90 stopped with exit code %d (see the log above)", code)
            if time.monotonic() - t0 < 10:
                status("error", "SoftV90 could not start - see the log")
                raise Stop()
        time.sleep(1)


def main():
    ap = argparse.ArgumentParser(description="DreamDial engine: DreamPi-style dial-up for a regular Linux PC")
    ap.add_argument("--modem", choices=("auto", "at", "softv90", "ata"), default="auto",
                    help="at = voice modem with AT commands; softv90 = Apple USB Modem + our own V.90 "
                         "software modem (up to 48k on the Dreamcast); ata = phone adapter (SIP ATA, see "
                         "--ata-host) + the softmodem; auto = softv90 if the Apple modem is plugged in, else at")
    ap.add_argument("--ata-host", metavar="IP",
                    help="ata: the phone adapter's address (it must send its calls to this PC, port 5060)")
    ap.add_argument("--down-max", type=int, default=0, metavar="BPS",
                    help="softmodem: highest download speed to offer, e.g. 44000 (V.90); 33600 = V.34 only, no V.90 "
                         "(0 = whatever the line allows)")
    ap.add_argument("--listen", metavar="FIFO",
                    help="softv90: write the call's dial tone + handshake audio (8 kHz mono s16le) to this "
                         "FIFO, like an old modem speaker (the GUI plays it)")
    ap.add_argument("--listen-always", action="store_true",
                    help="softv90: keep that modem speaker on for the whole call, not just the handshake "
                         "(hear retrains and renegotiations)")
    ap.add_argument("--record-calls", action="store_true",
                    help="softv90: save the line audio of every call (its last 30 min) and its logs to "
                         "captures/<date>/ for diagnosis")
    ap.add_argument("--device", help="modem device (default: auto-detect ttyACM*/ttyUSB*)")
    ap.add_argument("--no-dial-tone", action="store_true",
                    help="send silence instead of a dial tone (Dreamcast set to blind dial)")
    ap.add_argument("--data-only", action="store_true",
                    help="at: don't use voice mode even if the modem has it: no dial tone, answer blind "
                         "every %d s (the Dreamcast must be set to blind dial). Automatic for modems "
                         "without voice (AT+FCLASS=? has no 8)" % BLIND_ANSWER_WINDOW)
    ap.add_argument("--dial-tone", default=DIAL_TONE_DEFAULT, metavar="REGION",
                    help="dial tone of a region: %s (default %s)" % (", ".join(DIAL_TONE_REGIONS), DIAL_TONE_DEFAULT))
    ap.add_argument("--tone-level", type=float, default=None, metavar="DBM0",
                    help="dial tone level per tone (default -13, the standard; one-tone regions +3 dB)")
    ap.add_argument("--shape", type=float, default=0.0, metavar="FRACTION",
                    help="hardware modems: shape downloads to FRACTION x the line speed so game packets "
                         "don't wait behind a download (default %(default)s, 0 = off)")
    ap.add_argument("--dns", action="append", help="upstream DNS server (repeatable)")
    ap.add_argument("--local-ip", help="PC side of the PPP link")
    ap.add_argument("--dc-ip", help="Dreamcast side of the PPP link")
    ap.add_argument("--pap", action="store_true",
                    help="require PAP login like DreamPi does (temporarily edits /etc/ppp/pap-secrets)")
    ap.add_argument("--port-forwarding", action="store_true",
                    help="forward game ports to the Dreamcast, incl. UPnP on your router "
                         "(like DreamPi's --enable-port-forwarding)")
    ap.add_argument("--no-dcnow", action="store_true",
                    help="don't report online status to Dreamcast Now")
    ap.add_argument("--dcnow-id", metavar="ID", type=dcnow_id_arg,
                    help="report to Dreamcast Now with this ID instead of this PC's own "
                         "(e.g. your Raspberry Pi DreamPi's, to show up as the same player)")
    ap.add_argument("--no-fixes", action="store_true",
                    help="disable the GameSpy / NBA 2K2 / Planet Ring packet fixes")
    ap.add_argument("--no-redirects", action="store_true",
                    help="disable the dcnatrules server redirects")
    ap.add_argument("--no-dns-proxy", action="store_true",
                    help="give the Dreamcast the upstream DNS servers directly")
    ap.add_argument("--no-vmu", action="store_true",
                    help="don't serve the VMU saves page (http://vmu.local) to the Dreamcast")
    ap.add_argument("--dead-sites-to-vmu", action="store_true",
                    help="in-game browser redirect: web pages (and dead sites) open the VMU page")
    ap.add_argument("--vmu-dir", metavar="DIR",
                    help="folder for VMU saves (default ~/.local/share/dreamdial/vmu)")
    ap.add_argument("-v", "--verbose", action="store_true")
    ap.add_argument("--gui", action="store_true", help=argparse.SUPPRESS)
    opts = ap.parse_args()
    tone_region = dial_tone_region(opts.dial_tone)
    if tone_region is None:
        ap.error("--dial-tone: %s" % ", ".join(DIAL_TONE_REGIONS))
    if opts.dial_tone == "recording":
        print("Note: DreamPi's recorded dial tone is no longer included; using north-america", file=sys.stderr)
    opts.dial_tone = tone_region

    fmt = logging.Formatter("%(asctime)s %(levelname)-7s %(message)s", datefmt="%H:%M:%S")
    console = logging.StreamHandler()
    console.setFormatter(fmt)
    console.setLevel(logging.DEBUG if opts.verbose else logging.INFO)
    root_log = logging.getLogger()
    root_log.setLevel(logging.DEBUG)
    root_log.addHandler(console)
    # Always keep a full debug log of the last run, for troubleshooting.
    try:
        fh = logging.FileHandler(LOG_FILE, mode="w")
        os.chmod(LOG_FILE, 0o644)
        fh.setFormatter(fmt)
        fh.setLevel(logging.DEBUG)
        root_log.addHandler(fh)
    except OSError:
        pass

    if os.geteuid() != 0:
        sys.exit("Run as root: sudo python3 %s" % sys.argv[0])
    for tool in ("pppd", "ip"):
        if not shutil.which(tool):
            sys.exit("Missing '%s'. Install it (Arch: pacman -S ppp, Debian/Ubuntu: apt install ppp)" % tool)

    global GUI_MODE
    GUI_MODE = opts.gui
    if GUI_MODE:
        watch_gui_stdin()
        status("state", "starting")
        status("dcnow_id", DreamcastNow(dcnow_id=opts.dcnow_id).mac_hash)

    # After a kernel update without a restart the running kernel can't load modules any
    # more; PPP is usually a module, so every call would connect and then fail in pppd.
    if not os.path.isdir("/lib/modules/" + os.uname().release) and \
            not os.path.isdir("/sys/module/ppp_generic"):
        log.error("Your kernel was updated but the PC wasn't restarted, so PPP (ppp_generic) "
                  "can't load and the Dreamcast couldn't get online. Restart the PC first.")
        sys.exit(1)

    def on_signal(signum, frame):
        raise Stop()
    for s in (signal.SIGINT, signal.SIGTERM, signal.SIGHUP):
        signal.signal(s, on_signal)

    local_ip, dc_ip = pick_link(opts.local_ip, opts.dc_ip)
    net = HostNet(dc_ip)
    dcnow = DreamcastNow(enabled=not opts.no_dcnow, dcnow_id=opts.dcnow_id)
    upnp = UPnP()
    threads = []
    modem = None
    pppd = None

    softv90 = opts.modem in ("softv90", "ata") or (opts.modem == "auto" and not opts.device and softv90_available())
    if opts.modem == "ata" and not opts.ata_host:
        sys.exit("--modem ata needs --ata-host (the phone adapter's address)")
    if opts.modem in ("softv90", "ata") and not os.path.exists(PPPBRIDGE):
        sys.exit("SoftV90 needs the rest of the project: %s is missing" % PPPBRIDGE)

    with ModemManagerGuard(), PapSecrets(opts.pap):
        try:
            if softv90:
                run_softv90(opts, net, local_ip, dc_ip, dcnow, upnp, threads)
                raise Stop()
            path = opts.device or find_modem()
            if not path:
                status("error", "No modem found")
                sys.exit("No modem found. Plug it in, or pass --device /dev/ttyACM0")
            log.info("Using modem %s", path)
            status("modem", path)
            log.info("PPP link: PC %s <-> Dreamcast %s", local_ip, dc_ip)
            net.setup()
            dns, threads = start_services(opts, net, local_ip, dc_ip, dcnow, upnp)

            modem = Modem(path, dial_tone=not opts.no_dial_tone,
                          tone_source=opts.dial_tone, tone_dbm0=opts.tone_level)
            modem.open()
            data_only = opts.data_only
            if not data_only and not modem.supports_voice():
                log.warning("This modem has no voice mode: it can't play a dial tone or hear the number. "
                            "Using data-only mode (set the Dreamcast to blind dial)")
                data_only = True
            log.info("Ready." if GUI_MODE else "Ready. Press Ctrl+C to stop.")
            while True:
                modem.open()
                if data_only:
                    connect = modem.answer_blind()
                else:
                    number = listen_for_dial(modem)
                    log.info("Dreamcast dialled %s", number)
                    status("state", "answering")
                    modem.stop_dial_tone()
                    time.sleep(ANSWER_DELAY)
                    try:
                        connect = modem.answer()
                    except IOError as e:
                        log.warning("Could not answer (%s), back to listening", e)
                        status("dropped", "Couldn't answer the call (%s)." % e)
                        modem.hang_up()
                        continue
                time.sleep(POST_CONNECT_DELAY)
                pppd = run_ppp(modem, local_ip, dc_ip, dns, opts.verbose, opts.pap)
                start_shaper(connect, opts.shape, local_ip, pppd)
                log.info("Dreamcast connected - have fun!")
                status("state", "connected")
                dcnow.go_online()
                code = pppd.wait()
                pppd = None
                dcnow.go_offline()
                log.info("Call ended (pppd exit %d), resetting modem", code)
                status("state", "ended")
                modem.open()
                try:
                    modem.log_diagnostics()   # before ATH0, which may clear the report
                except IOError as e:
                    log.debug("diagnostics failed: %s", e)
                modem.hang_up()
                time.sleep(1)
        except Stop:
            log.info("Stopping...")
        finally:
            # Don't let a second Ctrl+C interrupt the cleanup.
            for s in (signal.SIGINT, signal.SIGTERM, signal.SIGHUP):
                signal.signal(s, signal.SIG_IGN)
            if pppd and pppd.poll() is None:
                pppd.terminate()
                try:
                    pppd.wait(5)
                except subprocess.TimeoutExpired:
                    pppd.kill()
            dcnow.go_offline()
            for t in threads:
                try:
                    t.stop()
                except Exception:
                    pass
            if modem:
                try:
                    if modem.port is None:
                        modem.open()
                    if modem.in_voice_tx:
                        modem.port.write(bytes([DLE, ETX]))
                        time.sleep(0.5)
                    modem.hang_up()
                except Exception:
                    pass
                modem.close()
            upnp.remove_all()
            net.teardown()
            log.info("Cleaned up. Bye!")
            status("state", "stopped")


if __name__ == "__main__":
    if sys.argv[1:] == ["--_nfqueue-selftest"]:
        nfqueue_selftest_child()
    main()
