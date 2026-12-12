"""
dreampi_vmu.py - VMU save manager for dreampi-linux.

Keeps Dreamcast saves in a folder on the PC and serves a page the Dreamcast
web browser (Planetweb / Dream Passport) can open while it's dialled in, to
back saves up from the VMU and write them back.

Formats (all Sega's):
  .VMS  the raw save file, as stored on the VMU
  .VMI  108-byte descriptor the browser downloads first; it names the .VMS
  .DCI  a VMU directory entry + the file, used by emulators and DreamShell
Browser uploads arrive as a form field holding a query-string header line, a
blank line, and the file in base64 with a shuffled alphabet. The decoding
follows dreamcast-cloud-vmu (Robert Dale Smith) and dreamuploader (ticky),
both MIT.

The folder layout (NAME.VMS + NAME.VMI) is the same as dreamcast-cloud-vmu's
uploads/ folder, so saves can be copied between the two.

Standard library only. dreampi_linux.py (root, while dialled in) and
dreampi_gui.py (your user) both load this file.
"""

import base64
import datetime
import email.parser
import email.policy
import html
import logging
import math
import os
import re
import socket
import struct
import threading
import time
import urllib.parse
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

log = logging.getLogger("dreampi.vmu")

BLOCK = 512
VMU_BLOCKS = 200            # user blocks on a standard VMU
MAX_SAVE = VMU_BLOCKS * BLOCK
HOSTNAMES = ("vmu.local", "vmu.dreampi", "dreampi.vmu")

VMS_MIME = "application/x-dreamcast-vms"
VMI_MIME = "application/x-dreamcast-vms-info"

# The browser's base64 uses its own alphabet order.
_DC_B64 = bytes.maketrans(
    b"AZOLYNdnETmP6ci3Sze9IyXBhDgfQq7l5batM4rpKJj8CusxRF+k2V0wUGo1vWH/=",
    b"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/=")

WEEKDAYS = ("Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat")


def default_dir():
    """~/.local/share/dreampi-linux/vmu for the real user, even under sudo."""
    home = os.path.expanduser("~")
    sudo_user = os.environ.get("SUDO_USER")
    if os.geteuid() == 0 and sudo_user:
        import pwd
        try:
            home = pwd.getpwnam(sudo_user).pw_dir
        except KeyError:
            pass
        return os.path.join(home, ".local", "share", "dreampi-linux", "vmu")
    data = os.environ.get("XDG_DATA_HOME") or os.path.join(home, ".local", "share")
    return os.path.join(data, "dreampi-linux", "vmu")


def sjis(b):
    """Text field from a save (Shift-JIS, padded with NULs or spaces)."""
    return b.split(b"\0", 1)[0].decode("shift_jis", "replace").replace("　", " ").strip()


def fixed(s, n):
    if isinstance(s, str):
        s = s.encode("shift_jis", "replace")
    return s[:n].ljust(n, b"\0")


# --------------------------------------------------------------------------- #
# VMI
# --------------------------------------------------------------------------- #

VMI_STRUCT = struct.Struct("<I32s32sH6BHH8s12sHHI")   # 108 bytes
MODE_PROTECT = 0x01
MODE_GAME = 0x02


def vmi_checksum(resource):
    r = fixed(resource, 4)
    return struct.unpack("<I", bytes(a & b for a, b in zip(r, b"SEGA")))[0]


def make_vmi(resource, vmu_name, size, when, game=False, protected=False,
             description=b"", copyright=b"DreamPi for Linux"):
    mode = (MODE_GAME if game else 0) | (MODE_PROTECT if protected else 0)
    return VMI_STRUCT.pack(
        vmi_checksum(resource), fixed(description, 32), fixed(copyright, 32),
        when.year, when.month, when.day, when.hour, when.minute, when.second,
        (when.weekday() + 1) % 7,       # VMI: 0 = Sunday
        0, 1, fixed(resource, 8), fixed(vmu_name, 12), mode, 0, size)


def parse_vmi(data):
    if len(data) < VMI_STRUCT.size:
        raise ValueError("VMI file too short")
    (_ck, desc, copyr, year, month, day, hour, minute, second, _wd, _ver, _num,
     resource, name, mode, _unk, size) = VMI_STRUCT.unpack_from(data)
    try:
        when = datetime.datetime(year, month, day, hour, minute, second)
    except ValueError:
        when = None
    return {"description": desc, "copyright": copyr, "when": when,
            "resource": resource.split(b"\0", 1)[0].decode("ascii", "replace"),
            "vmu_name": name.split(b"\0", 1)[0].decode("ascii", "replace"),
            "game": bool(mode & MODE_GAME), "protected": bool(mode & MODE_PROTECT),
            "size": size}


# --------------------------------------------------------------------------- #
# DCI (emulators, DreamShell): 32-byte directory entry + file, words byte-swapped
# --------------------------------------------------------------------------- #

def _swap32(data):
    data = data + b"\0" * (-len(data) % 4)
    out = bytearray(len(data))
    out[0::4], out[1::4], out[2::4], out[3::4] = data[3::4], data[2::4], data[1::4], data[0::4]
    return bytes(out)


def _bcd(n):
    return ((n // 10) << 4) | (n % 10)


def _unbcd(b):
    return (b >> 4) * 10 + (b & 0x0F)


def make_dci(vms, vmu_name, when, game=False, protected=False):
    vms = vms + b"\0" * (-len(vms) % BLOCK)
    entry = struct.pack("<BBH12s8BHH4s", 0xCC if game else 0x33, 0xFF if protected else 0x00, 0,
                        fixed(vmu_name, 12),
                        _bcd(when.year // 100), _bcd(when.year % 100), _bcd(when.month),
                        _bcd(when.day), _bcd(when.hour), _bcd(when.minute), _bcd(when.second),
                        when.weekday(),            # VMU filesystem: 0 = Monday
                        len(vms) // BLOCK, 1 if game else 0, b"\0" * 4)
    return entry + _swap32(vms)


def parse_dci(data):
    if len(data) < 32 + BLOCK:
        raise ValueError("DCI file too short")
    ftype, prot = data[0], data[1]
    if ftype not in (0x33, 0xCC):
        raise ValueError("not a DCI save (unknown file type 0x%02X)" % ftype)
    name = data[4:16].split(b"\0", 1)[0].decode("ascii", "replace")
    t = [_unbcd(b) for b in data[16:23]]
    try:
        when = datetime.datetime(t[0] * 100 + t[1], t[2], t[3], t[4], t[5], t[6])
    except ValueError:
        when = datetime.datetime.now()
    blocks = struct.unpack_from("<H", data, 24)[0]
    vms = _swap32(data[32:])[:blocks * BLOCK] if blocks else _swap32(data[32:])
    return {"vms": vms, "vmu_name": name, "when": when, "game": ftype == 0xCC,
            "protected": prot == 0xFF}


# --------------------------------------------------------------------------- #
# VMS header: descriptions and icon
# --------------------------------------------------------------------------- #

def vms_info(vms, game=False, vmu_name=""):
    """Descriptions plus icon frames (lists of 1024 palette indices) and the
    palette as (r, g, b, transparent) tuples."""
    info = {"short": "", "long": "", "app": "", "frames": [], "palette": [], "speed": 0}
    if vmu_name.upper() == "ICONDATA_VMS":
        # Icon shown in the Dreamcast's memory card menu. Mono icon always, colour optional.
        if len(vms) < 0x18:
            return info
        info["short"] = sjis(vms[:16])
        mono, color = struct.unpack_from("<II", vms, 0x10)
        if color and color + 32 + 512 <= len(vms):
            info["palette"] = _palette(vms[color:color + 32])
            info["frames"] = [_nibbles(vms[color + 32:color + 32 + 512])]
        elif mono and mono + 128 <= len(vms):
            info["palette"] = [(255, 255, 255, False), (0, 0, 0, False)]
            info["frames"] = [[(vms[mono + i // 8] >> (7 - i % 8)) & 1 for i in range(1024)]]
        return info
    hdr = BLOCK if game else 0
    if len(vms) < hdr + 0x80:
        return info
    info["short"] = sjis(vms[hdr:hdr + 16])
    info["long"] = sjis(vms[hdr + 16:hdr + 48])
    info["app"] = sjis(vms[hdr + 48:hdr + 64])
    count, speed = struct.unpack_from("<HH", vms, hdr + 0x40)
    info["speed"] = speed
    count = max(0, min(count, (len(vms) - hdr - 0x80) // 512, 16))
    if count:
        info["palette"] = _palette(vms[hdr + 0x60:hdr + 0x80])
        info["frames"] = [_nibbles(vms[hdr + 0x80 + i * 512:hdr + 0x80 + (i + 1) * 512])
                          for i in range(count)]
    return info


def looks_like_header(vms, hdr):
    """Plausible VMS file header at this offset?"""
    if len(vms) < hdr + 0x80:
        return False
    count, _speed, eyecatch = struct.unpack_from("<HHH", vms, hdr + 0x40)
    text = vms[hdr:hdr + 48]
    return count <= 16 and eyecatch <= 3 and all(b == 0 or b >= 0x20 for b in text)


def _palette(raw):
    out = []
    for (c,) in struct.iter_unpack("<H", raw):   # ARGB4444
        a, r, g, b = (c >> 12) & 15, (c >> 8) & 15, (c >> 4) & 15, c & 15
        out.append((r * 17, g * 17, b * 17, a == 0))
    return out


def _nibbles(raw):
    px = []
    for byte in raw:
        px += (byte >> 4, byte & 15)               # high nibble = left pixel
    return px


def icon_gif(info, scale=1, bg=None):
    """GIF89a of the save's icon (animated if it has frames), or None."""
    frames, pal = info["frames"], info["palette"]
    if not frames or not pal:
        return None
    pal = (pal + [(0, 0, 0, True)] * 16)[:16]
    trans = next((i for i, p in enumerate(pal) if p[3]), None)
    if bg is not None and trans is not None:
        # Flatten onto a background colour (old browsers draw transparency badly).
        pal = [(bg[0], bg[1], bg[2], False) if p[3] else p for p in pal]
        trans = None
    elif trans is not None:
        frames = [[trans if pal[i][3] else i for i in f] for f in frames]
    size = 32 * scale
    out = bytearray(b"GIF89a" + struct.pack("<HHBBB", size, size, 0xF3, 0, 0))
    for r, g, b, _t in pal:
        out += bytes((r, g, b))
    if len(frames) > 1:
        out += b"\x21\xFF\x0BNETSCAPE2.0\x03\x01\x00\x00\x00"
    # Speed is in 1/30 s units on the console; GIF delays are 1/100 s.
    delay = max(6, round((info.get("speed") or 10) * 100 / 30)) if len(frames) > 1 else 0
    for f in frames:
        if scale > 1:
            rows = [f[y * 32:(y + 1) * 32] for y in range(32)]
            f = [p for row in rows for _ in range(scale) for p in row for _ in range(scale)]
        packed = (2 << 2) | (1 if trans is not None else 0)
        out += struct.pack("<BBBBHBB", 0x21, 0xF9, 4, packed, delay, trans or 0, 0)
        out += struct.pack("<BHHHHB", 0x2C, 0, 0, size, size, 0)
        out += bytes((4,))
        data = _lzw(f, 4)
        for i in range(0, len(data), 255):
            chunk = data[i:i + 255]
            out += bytes((len(chunk),)) + chunk
        out += b"\0"
    out += b"\x3B"
    return bytes(out)


def _lzw(pixels, min_size):
    clear, eoi = 1 << min_size, (1 << min_size) + 1
    out, acc, nbits = bytearray(), 0, 0
    size = min_size + 1

    def emit(code):
        nonlocal acc, nbits
        acc |= code << nbits
        nbits += size
        while nbits >= 8:
            out.append(acc & 0xFF)
            acc >>= 8
            nbits -= 8

    table, nxt = {}, eoi + 1
    emit(clear)
    prefix = pixels[0]
    for k in pixels[1:]:
        key = (prefix, k)
        if key in table:
            prefix = table[key]
            continue
        emit(prefix)
        if nxt < 4096:
            if nxt >= (1 << size) and size < 12:
                size += 1
            table[key] = nxt
            nxt += 1
        else:
            emit(clear)
            table, nxt, size = {}, eoi + 1, min_size + 1
        prefix = k
    emit(prefix)
    if nxt >= (1 << size) and size < 12:
        size += 1
    emit(eoi)
    if nbits:
        out.append(acc & 0xFF)
    return bytes(out)


# --------------------------------------------------------------------------- #
# Browser uploads
# --------------------------------------------------------------------------- #

def fix_dream_passport_multipart(ctype, body):
    """Dream Passport writes boundary lines without the leading '--'."""
    m = re.search(rb'boundary="?([^";]+)"?', ctype)
    if not m:
        return body
    b = m.group(1)
    lines = body.split(b"\n")
    if any(l.strip() in (b"--" + b, b"--" + b + b"--") for l in lines):
        return body
    return b"\n".join((b"--" + l) if l.strip() in (b, b + b"--") else l for l in lines)


def parse_form(ctype, body):
    """Form fields as {name: bytes} for multipart or urlencoded bodies."""
    ctype_b = ctype.encode("latin-1", "replace")
    if ctype.lower().startswith("multipart/"):
        body = fix_dream_passport_multipart(ctype_b, body)
        msg = email.parser.BytesParser(policy=email.policy.compat32).parsebytes(
            b"Content-Type: " + ctype_b + b"\r\n\r\n" + body)
        fields = {}
        for part in (msg.get_payload() if msg.is_multipart() else []):
            name = part.get_param("name", header="content-disposition")
            if name:
                payload = part.get_payload(decode=True)
                fields[str(name)] = payload if payload is not None else b""
        return fields
    pairs = urllib.parse.parse_qsl(body.decode("latin-1"), keep_blank_values=True,
                                   encoding="latin-1")
    return {k: v.encode("latin-1") for k, v in pairs}


def decode_upload(text):
    """The browser's vmfile payload -> dict(vms, vmu_name, when, game)."""
    text = text.replace(b"\r\n", b"\n").replace(b"\r", b"\n").lstrip(b"\n")
    if b"\n\n" in text:
        head, body = text.split(b"\n\n", 1)
    else:
        head, _, body = text.partition(b"\n")
    hdr = dict(urllib.parse.parse_qsl(b"&".join(head.split(b"\n")).decode("latin-1"),
                                      keep_blank_values=True, encoding="latin-1"))
    name = hdr.get("filename", "").strip()
    if not name:
        raise ValueError("the upload didn't include a file name")
    raw = b"".join(body.split()).translate(_DC_B64)
    raw = raw.rstrip(b"=")
    vms = base64.b64decode(raw + b"=" * (-len(raw) % 4))
    try:
        fs = int(hdr.get("fs") or 0)
    except ValueError:
        fs = 0
    if 0 < fs <= len(vms):
        vms = vms[:fs]
    if len(vms) < BLOCK:
        raise ValueError("the save data was too short (%d bytes)" % len(vms))
    if len(vms) > MAX_SAVE:
        raise ValueError("the save data was too large")
    m = re.fullmatch(r"(\d{4})(\d{2})(\d{2})(\d{2})(\d{2})(\d{2})\d?", hdr.get("tm", ""))
    when = None
    if m:
        try:
            when = datetime.datetime(*map(int, m.groups()))
        except ValueError:
            pass
    return {"vms": vms, "vmu_name": name[:12], "when": when or datetime.datetime.now(),
            "game": hdr.get("tp") == "1", "protected": False}


# --------------------------------------------------------------------------- #
# The folder of saves
# --------------------------------------------------------------------------- #

class VmuStore:
    def __init__(self, path):
        self.path = path
        self.lock = threading.Lock()
        self._icons = {}

    def ensure(self):
        os.makedirs(self.path, exist_ok=True)

    def _files(self):
        try:
            return os.listdir(self.path)
        except OSError:
            return []

    def _find(self, stem, ext):
        want = (stem + ext).upper()
        for f in self._files():
            if f.upper() == want:
                return os.path.join(self.path, f)
        return None

    @staticmethod
    def valid_stem(stem):
        return bool(re.fullmatch(r"[A-Za-z0-9_\-]{1,32}", stem or ""))

    def load(self, stem):
        """(vms bytes, vmi dict) or None."""
        if not self.valid_stem(stem):
            return None
        vmi_p, vms_p = self._find(stem, ".VMI"), self._find(stem, ".VMS")
        if not vmi_p or not vms_p:
            return None
        try:
            with open(vmi_p, "rb") as f:
                vmi = parse_vmi(f.read())
            with open(vms_p, "rb") as f:
                vms = f.read()
        except (OSError, ValueError):
            return None
        if vmi["when"] is None:
            vmi["when"] = datetime.datetime.fromtimestamp(os.path.getmtime(vmi_p))
        vmi["mtime"] = os.path.getmtime(vms_p)
        return vms, vmi

    def entries(self):
        out = []
        for f in self._files():
            if not f.upper().endswith(".VMI"):
                continue
            stem = f[:-4]
            got = self.load(stem)
            if not got:
                continue
            vms, vmi = got
            info = vms_info(vms, vmi["game"], vmi["vmu_name"])
            kind = ("icon" if vmi["vmu_name"].upper() == "ICONDATA_VMS"
                    else "game" if vmi["game"] else "data")
            out.append({
                "id": stem, "vmu_name": vmi["vmu_name"], "type": kind,
                "protected": vmi["protected"], "short": info["short"], "long": info["long"],
                "blocks": math.ceil(len(vms) / BLOCK), "size": len(vms),
                "frames": len(info["frames"]),
                "date": vmi["when"].strftime("%Y-%m-%d %H:%M"),
                "weekday": WEEKDAYS[(vmi["when"].weekday() + 1) % 7],
                "sort": vmi["when"].timestamp(), "mtime": vmi["mtime"],
            })
        out.sort(key=lambda e: e["sort"], reverse=True)
        return out

    def icon(self, stem, scale=1, bg=None):
        got = self.load(stem)
        if not got:
            return None
        vms, vmi = got
        key = (stem, vmi["mtime"], scale, bg)
        if key not in self._icons:
            if len(self._icons) > 500:
                self._icons.clear()
            self._icons[key] = icon_gif(vms_info(vms, vmi["game"], vmi["vmu_name"]), scale, bg)
        return self._icons[key]

    def _write(self, name, data):
        path = os.path.join(self.path, name)
        tmp = path + ".tmp"
        with open(tmp, "wb") as f:
            f.write(data)
        if os.geteuid() == 0:
            # Running as root (dreampi_linux.py): keep the files owned by the folder's owner.
            st = os.stat(self.path)
            os.chown(tmp, st.st_uid, st.st_gid)
        os.chmod(tmp, 0o644)
        os.replace(tmp, path)

    def _new_stem(self, vmu_name):
        base = re.sub(r"[^A-Z0-9]", "", vmu_name.upper())[:8] or "SAVE"
        taken = {f[:-4].upper() for f in self._files() if f.upper().endswith((".VMI", ".VMS"))}
        if base not in taken:
            return base
        for n in range(1, 10 ** 6):
            s = "%s%d" % (base[:8 - len(str(n))], n)
            if s not in taken:
                return s
        raise ValueError("too many saves with this name")

    def add(self, vms, vmu_name, when, game=False, protected=False):
        """Store one save. Returns its id (the file stem)."""
        if not vms or len(vms) > MAX_SAVE:
            raise ValueError("save is empty or too large")
        vmu_name = re.sub(r"[^\x20-\x7E]", "_", vmu_name or "")[:12] or "SAVE"
        info = vms_info(vms, game, vmu_name)
        desc = (info["long"] or info["short"] or vmu_name).encode("shift_jis", "replace")
        with self.lock:
            self.ensure()
            stem = self._new_stem(vmu_name)
            self._write(stem + ".VMS", vms)
            self._write(stem + ".VMI", make_vmi(stem, vmu_name, len(vms), when, game,
                                                protected, desc))
        log.info("VMU: stored %s (%s, %d blocks)", vmu_name, stem, math.ceil(len(vms) / BLOCK))
        return stem

    def delete(self, stem):
        if not self.valid_stem(stem):
            return False
        gone = False
        with self.lock:
            for ext in (".VMI", ".VMS", ".gif"):
                p = self._find(stem, ext)
                if p:
                    os.remove(p)
                    gone = True
        return gone

    def import_files(self, files):
        """files: [(filename, bytes)] from the PC. Takes .DCI files and
        .VMS (+ matching .VMI). Returns (ids added, error strings)."""
        added, errors = [], []
        by_stem = {}
        for name, data in files:
            stem, ext = os.path.splitext(os.path.basename(name))
            by_stem.setdefault(stem.upper(), {})[ext.upper()] = (name, data)
        for stem, parts in by_stem.items():
            try:
                if ".DCI" in parts:
                    d = parse_dci(parts[".DCI"][1])
                    added.append(self.add(d["vms"], d["vmu_name"], d["when"], d["game"], d["protected"]))
                elif ".VMS" in parts:
                    vms = parts[".VMS"][1]
                    if ".VMI" in parts:
                        v = parse_vmi(parts[".VMI"][1])
                        added.append(self.add(vms, v["vmu_name"] or stem, v["when"] or datetime.datetime.now(),
                                              v["game"], v["protected"]))
                    else:
                        # No VMI: guess. Game files have their header in the second block.
                        game = not looks_like_header(vms, 0) and looks_like_header(vms, BLOCK)
                        added.append(self.add(vms, stem[:12], datetime.datetime.now(), game))
                elif ".VMI" in parts:
                    errors.append("%s: needs its .VMS file too" % parts[".VMI"][0])
                else:
                    for n, _ in parts.values():
                        errors.append("%s: not a VMU save (.VMS, .VMI or .DCI)" % n)
            except (ValueError, struct.error, OSError) as e:
                first = next(iter(parts.values()))[0]
                errors.append("%s: %s" % (first, e))
        return added, errors

    def export(self, stem, fmt):
        """(filename, mime, bytes) for 'vms', 'vmi' or 'dci'."""
        got = self.load(stem)
        if not got:
            return None
        vms, vmi = got
        if fmt == "vms":
            return stem + ".VMS", VMS_MIME, vms
        if fmt == "vmi":
            with open(self._find(stem, ".VMI"), "rb") as f:
                return stem + ".VMI", VMI_MIME, f.read()
        if fmt == "dci":
            name = re.sub(r"[^A-Za-z0-9_\-]", "_", vmi["vmu_name"]) or stem
            return name + ".DCI", "application/octet-stream", make_dci(
                vms, vmi["vmu_name"], vmi["when"], vmi["game"], vmi["protected"])
        return None


# --------------------------------------------------------------------------- #
# The page the Dreamcast's browser sees (layout after dreamcast-cloud-vmu)
# --------------------------------------------------------------------------- #

IP_FREEBIND = 15
PAGE_BG = (0xF0, 0xFF, 0xFF)


def _e(s):
    return html.escape(s, quote=True)


def dc_page(store, message=""):
    rows = []
    entries = store.entries()
    used = sum(e["blocks"] for e in entries)
    for n, e in enumerate(entries):
        bg = " bgcolor='#eeeeee'" if n % 2 == 0 else ""
        title = e["long"] or e["short"] or e["vmu_name"]
        kind = {"icon": "ICON", "game": "GAME", "data": "DATA"}[e["type"]]
        icon = ("<img src='/icon/%s.gif' width='64' height='64' alt='' border='0'>" % e["id"]
                if e["frames"] else "&nbsp;")
        rows.append(
            "<table width='598' cellspacing='0' cellpadding='2' border='0'><tr%s>"
            "<td width='68' align='center'>%s</td>"
            "<td><table width='100%%' cellspacing='0' cellpadding='0' border='0'>"
            "<tr><td>%s <font size='2' color='#666666'>%s</font></td></tr>"
            "<tr><td><strong>%s</strong> <font size='2'>%s</font></td></tr>"
            "<tr><td><font size='2'>%s (%s) &nbsp; %d block%s</font></td></tr>"
            "</table></td>"
            "<td width='70' align='right'>"
            "<form method='get' action='/dl/%s.VMI'><input type='submit' value='Save'></form>"
            "<form method='get' action='/delete'><input type='hidden' name='f' value='%s'>"
            "<input type='submit' value='Delete'></form>"
            "</td></tr></table>" % (
                bg, icon, _e(title), kind, _e(e["vmu_name"]), _e(e["short"]),
                e["date"], e["weekday"], e["blocks"], "" if e["blocks"] == 1 else "s",
                e["id"], e["id"]))
    if not rows:
        rows.append("<p>No saves yet. Upload one from your VMU above.</p>")
    msg = ("<table width='598' cellpadding='4'><tr><td bgcolor='#ffffcc'>%s</td></tr></table>" % _e(message)
           if message else "")
    return (
        "<html><head><meta http-equiv='Content-Type' content='text/html; charset=Shift_JIS'>"
        "<title>DreamPi VMU</title></head>"
        "<body bgcolor='#f0ffff' text='#000000' link='#0000cc' vlink='#0000cc'>"
        "<center><table width='598' cellpadding='4' cellspacing='0'><tr><td>"
        "<h1><font size='7' color='#f0661c'>DreamPi VMU</font></h1>"
        "<font size='2'>Saves kept on your PC. %d save%s, %d blocks.</font>"
        "</td></tr></table>%s"
        "<table width='598' bgcolor='#dcdcdc' cellspacing='4' cellpadding='4'><tr><td>"
        "<form method='post' action='/upload' enctype='multipart/form-data'>"
        "<b>Back up a save:</b> <input type='vmfile' name='vmFile'> "
        "<input type='submit' value='Upload'></form>"
        "</td></tr></table><br>%s"
        "</center></body></html>" % (
            len(entries), "" if len(entries) == 1 else "s", used, msg, "".join(rows))
    ).encode("shift_jis", "replace")


def dc_confirm_page(store, stem):
    got = store.load(stem)
    if not got:
        return dc_page(store, "That save is gone.")
    vms, vmi = got
    info = vms_info(vms, vmi["game"], vmi["vmu_name"])
    return (
        "<html><head><meta http-equiv='Content-Type' content='text/html; charset=Shift_JIS'>"
        "<title>Delete save?</title></head><body bgcolor='#f0ffff'><center>"
        "<table width='598' cellpadding='8'><tr><td bgcolor='#dcdcdc' align='center'>"
        "<p>Delete <b>%s</b> (%s) from the PC?</p>"
        "<table><tr><td><form method='post' action='/delete'><input type='hidden' name='f' value='%s'>"
        "<input type='submit' value='Delete'></form></td>"
        "<td><form method='get' action='/'><input type='submit' value='Cancel'></form></td></tr></table>"
        "</td></tr></table></center></body></html>" % (
            _e(info["long"] or info["short"] or vmi["vmu_name"]), _e(vmi["vmu_name"]), _e(stem))
    ).encode("shift_jis", "replace")


class _DcHandler(BaseHTTPRequestHandler):
    server_version = "DreamPi-VMU"
    protocol_version = "HTTP/1.0"   # old browsers; one request per connection

    def log_message(self, fmt, *a):
        log.debug("VMU web: %s " + fmt, self.client_address[0], *a)

    def _allowed(self):
        allow = self.server.allow_ip
        return allow is None or self.client_address[0] == allow

    def _send(self, code, body, ctype="text/html; charset=Shift_JIS", extra=()):
        self.send_response(code)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-cache")
        self.send_header("Pragma", "no-cache")
        for k, v in extra:
            self.send_header(k, v)
        self.end_headers()
        if self.command != "HEAD":
            self.wfile.write(body)

    def _redirect(self, where="/"):
        self._send(302, b"<a href='/'>Continue</a>", extra=(("Location", where),))

    def do_HEAD(self):
        self.do_GET()

    def do_GET(self):
        if not self._allowed():
            return self._send(403, b"forbidden", "text/plain")
        url = urllib.parse.urlparse(self.path)
        path, q = url.path, urllib.parse.parse_qs(url.query)
        store = self.server.store
        if path in ("/", "/index.html", "/index.php"):
            msg = {"ok": "Saved to the PC.", "del": "Deleted."}.get((q.get("m") or [""])[0], "")
            return self._send(200, dc_page(store, msg))
        m = re.fullmatch(r"/icon/([A-Za-z0-9_\-]+)\.gif", path)
        if m:
            gif = store.icon(m.group(1), 2, PAGE_BG)
            return self._send(200, gif, "image/gif") if gif else self._send(404, b"", "image/gif")
        m = re.fullmatch(r"/(?:dl|uploads)/([A-Za-z0-9_\-]+)\.(VMI|VMS)", path, re.I)
        if m:
            got = store.export(m.group(1), m.group(2).lower())
            if not got:
                return self._send(404, dc_page(store, "That save is gone."))
            name, mime, data = got
            log.info("VMU: Dreamcast downloading %s", name)
            return self._send(200, data, mime)
        if path == "/delete":
            return self._send(200, dc_confirm_page(store, (q.get("f") or [""])[0]))
        self._send(404, dc_page(store, "Page not found."))

    def do_POST(self):
        if not self._allowed():
            return self._send(403, b"forbidden", "text/plain")
        path = urllib.parse.urlparse(self.path).path
        store = self.server.store
        try:
            length = int(self.headers.get("Content-Length") or 0)
        except ValueError:
            length = 0
        if length <= 0 or length > 1024 * 1024:
            return self._send(400, dc_page(store, "Upload was empty or too large."))
        body = self.rfile.read(length)
        fields = parse_form(self.headers.get("Content-Type", ""), body)
        if path in ("/upload", "/upload.php"):
            payload = fields.get("vmFile") or fields.get("vmfile") or b""
            try:
                d = decode_upload(payload)
                stem = store.add(d["vms"], d["vmu_name"], d["when"], d["game"], d["protected"])
            except (ValueError, OSError, base64.binascii.Error) as e:
                log.warning("VMU: upload failed: %s", e)
                return self._send(200, dc_page(store, "Upload failed: %s" % e))
            if self.server.on_change:
                self.server.on_change("uploaded " + stem)
            return self._redirect("/?m=ok")
        if path in ("/delete", "/delete.php"):
            stem = (fields.get("f") or fields.get("file") or b"").decode("latin-1")
            if store.delete(stem):
                log.info("VMU: Dreamcast deleted %s", stem)
                if self.server.on_change:
                    self.server.on_change("deleted " + stem)
            return self._redirect("/?m=del")
        self._send(404, dc_page(store, "Page not found."))


class _Server(ThreadingHTTPServer):
    daemon_threads = True
    allow_reuse_address = True

    def server_bind(self):
        # Bind to the PPP address before the link (and its interface) exists.
        self.socket.setsockopt(socket.SOL_IP, IP_FREEBIND, 1)
        super().server_bind()


class VmuWebServer(threading.Thread):
    """The Dreamcast-facing page, on the PC's end of the PPP link."""

    def __init__(self, listen_ip, store, allow_ip=None, ports=(80, 8056), on_change=None):
        super().__init__(daemon=True)
        last = None
        for port in ports:
            try:
                self.httpd = _Server((listen_ip, port), _DcHandler)
                break
            except OSError as e:
                last = e
        else:
            raise last
        self.httpd.store = store
        self.httpd.allow_ip = allow_ip
        self.httpd.on_change = on_change
        self.port = self.httpd.server_address[1]
        self.url = "http://%s%s/" % (HOSTNAMES[0], "" if self.port == 80 else ":%d" % self.port)

    def run(self):
        self.httpd.serve_forever(poll_interval=0.5)

    def stop(self):
        self.httpd.shutdown()
        self.httpd.server_close()
