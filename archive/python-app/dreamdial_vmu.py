# SPDX-License-Identifier: MPL-2.0
"""
dreamdial_vmu.py - VMU save manager for dreamdial.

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

Standard library only. dreamdial_engine.py (root, while dialled in) and
dreamdial_gui.py (your user) both load this file.
"""

import base64
import datetime
import email.parser
import email.policy
import html
import json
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
HOSTNAMES = ("vmu.local", "vmu", "vmu.dreampi", "dreampi.vmu")

VMS_MIME = "application/x-dreamcast-vms"
VMI_MIME = "application/x-dreamcast-vms-info"

# The browser's base64 uses its own alphabet order.
_DC_B64 = bytes.maketrans(
    b"AZOLYNdnETmP6ci3Sze9IyXBhDgfQq7l5batM4rpKJj8CusxRF+k2V0wUGo1vWH/=",
    b"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/=")

WEEKDAYS = ("Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat")


def default_dir():
    """~/.local/share/dreamdial/vmu for the real user, even under sudo."""
    home = os.path.expanduser("~")
    sudo_user = os.environ.get("SUDO_USER")
    if os.geteuid() == 0 and sudo_user:
        import pwd
        try:
            home = pwd.getpwnam(sudo_user).pw_dir
        except KeyError:
            pass
        return os.path.join(home, ".local", "share", "dreamdial", "vmu")
    data = os.environ.get("XDG_DATA_HOME") or os.path.join(home, ".local", "share")
    return os.path.join(data, "dreamdial", "vmu")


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


# the copyright field (unused by the Dreamcast) marks a save that came without its .VMI
NO_VMI_MARK = b"DreamDial (no VMI)"     # vmu.c NO_VMI_MARK


def make_vmi(resource, vmu_name, size, when, game=False, protected=False,
             description=b"", copyright=b"DreamDial"):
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
            "size": size, "no_vmi": copyr.split(b"\0", 1)[0] == NO_VMI_MARK}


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
# Whole VMU images: 256 blocks of 512 bytes (raw .bin/.vmu; .dcm = the same,
# byte-swapped in 32-bit words like a DCI). Block 255 = root, 254 = FAT
# (256 little-endian u16: 0xFFFC free, 0xFFFA end of chain), 253..241 =
# directory (32-byte entries laid out like a DCI header). A mini-game starts
# at block 0; data files are placed from the top of the user area down.
# --------------------------------------------------------------------------- #

IMAGE_SIZE = 256 * BLOCK
FAT_FREE, FAT_END = 0xFFFC, 0xFFFA
ROOT_BLOCK, FAT_BLOCK, DIR_BLOCK, DIR_BLOCKS = 255, 254, 253, 13


def _image_ok(d):
    root = d[ROOT_BLOCK * BLOCK:]
    return (root[:16] == b"\x55" * 16 and
            struct.unpack_from("<HH", root, 0x46) == (FAT_BLOCK, 1) and
            struct.unpack_from("<HH", root, 0x4A) == (DIR_BLOCK, DIR_BLOCKS))


def parse_vmu_image(data):
    """The saves in a whole-VMU file, as dicts like parse_dci's."""
    if len(data) != IMAGE_SIZE:
        raise ValueError("not a VMU file (a VMU file is exactly 128 KB)")
    if not _image_ok(data):
        data = _swap32(data)                       # .dcm (Nexus)
        if not _image_ok(data):
            raise ValueError("not a VMU file (no VMU file system in it)")
    fat = struct.unpack_from("<256H", data, FAT_BLOCK * BLOCK)
    saves = []
    for b in range(DIR_BLOCK, DIR_BLOCK - DIR_BLOCKS, -1):
        for i in range(BLOCK // 32):
            e = data[b * BLOCK + i * 32:b * BLOCK + i * 32 + 32]
            if e[0] not in (0x33, 0xCC):
                continue
            first, = struct.unpack_from("<H", e, 2)
            size, = struct.unpack_from("<H", e, 24)
            chain, blk = [], first
            while blk < 256 and len(chain) < size:
                if blk in chain:
                    break
                chain.append(blk)
                blk = fat[blk]
            if not size or len(chain) != size:
                raise ValueError("damaged VMU file (a save's blocks are missing)")
            name = e[4:16].split(b"\0", 1)[0].decode("ascii", "replace")
            t = [_unbcd(x) for x in e[16:23]]
            try:
                when = datetime.datetime(t[0] * 100 + t[1], t[2], t[3], t[4], t[5], t[6])
            except ValueError:
                when = datetime.datetime.now()
            saves.append({"vms": b"".join(data[c * BLOCK:(c + 1) * BLOCK] for c in chain),
                          "vmu_name": name, "when": when, "game": e[0] == 0xCC,
                          "protected": e[1] == 0xFF})
    return saves


def make_vmu_image(saves, now=None):
    """A raw 128 KB VMU file holding saves (dicts with vms, vmu_name, when,
    game, protected). 200 user blocks, or 241 if it needs the extra ones."""
    need = sum(math.ceil(len(x["vms"]) / BLOCK) for x in saves)
    if need > 241:
        raise ValueError("too big for one VMU (%d blocks, a VMU holds at most 241)" % need)
    if len(saves) > DIR_BLOCKS * BLOCK // 32:
        raise ValueError("too many saves for one VMU")
    if sum(1 for x in saves if x["game"]) > 1:
        raise ValueError("a VMU holds only one mini-game")
    user = VMU_BLOCKS if need <= VMU_BLOCKS else 241
    img = bytearray(IMAGE_SIZE)
    fat = [FAT_FREE] * 256
    fat[ROOT_BLOCK] = fat[FAT_BLOCK] = FAT_END
    for b in range(DIR_BLOCK, DIR_BLOCK - DIR_BLOCKS, -1):
        fat[b] = b - 1 if b > DIR_BLOCK - DIR_BLOCKS + 1 else FAT_END
    now = now or datetime.datetime.now()
    stamp = bytes([_bcd(now.year // 100), _bcd(now.year % 100), _bcd(now.month), _bcd(now.day),
                   _bcd(now.hour), _bcd(now.minute), _bcd(now.second), now.weekday()])
    root = bytearray(BLOCK)
    root[:16] = b"\x55" * 16
    root[0x30:0x38] = stamp
    struct.pack_into("<12H", root, 0x40, 255, 0, 255, FAT_BLOCK, 1, DIR_BLOCK, DIR_BLOCKS,
                     0, user, 31, 0, 128)
    img[ROOT_BLOCK * BLOCK:] = root
    top, slot = user - 1, 0
    for x in sorted(saves, key=lambda x: not x["game"]):        # the mini-game first
        vms = x["vms"] + b"\0" * (-len(x["vms"]) % BLOCK)
        n = len(vms) // BLOCK
        if x["game"]:
            blocks = list(range(n))                              # blocks 0.. in a row
        else:
            blocks = list(range(top, top - n, -1))
            top -= n
        for k, blk in enumerate(blocks):
            img[blk * BLOCK:(blk + 1) * BLOCK] = vms[k * BLOCK:(k + 1) * BLOCK]
            fat[blk] = blocks[k + 1] if k + 1 < n else FAT_END
        w = x["when"]
        entry = struct.pack("<BBH12s8BHH4s", 0xCC if x["game"] else 0x33,
                            0xFF if x["protected"] else 0x00, blocks[0], fixed(x["vmu_name"], 12),
                            _bcd(w.year // 100), _bcd(w.year % 100), _bcd(w.month), _bcd(w.day),
                            _bcd(w.hour), _bcd(w.minute), _bcd(w.second), w.weekday(),
                            n, 1 if x["game"] else 0, b"\0" * 4)
        at = (DIR_BLOCK - slot // 16) * BLOCK + (slot % 16) * 32
        img[at:at + 32] = entry
        slot += 1
    if top < sum(math.ceil(len(x["vms"]) / BLOCK) for x in saves if x["game"]) - 1:
        raise ValueError("doesn't fit in one VMU")
    struct.pack_into("<256H", img, FAT_BLOCK * BLOCK, *fat)
    return bytes(img)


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
    try:
        vms = base64.b64decode(raw + b"=" * (-len(raw) % 4))
    except (ValueError, base64.binascii.Error):
        raise ValueError("the save data was damaged (bad base64)")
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

# A "VMU" is a subfolder of the store with a vmu.json (name, colour, size); its
# saves are NAME.VMS + NAME.VMI inside it, the same layout as the top folder.
# Saves in the top folder are "Unsorted". Save ids: "STEM" (Unsorted) or
# "VMUID/STEM".
VMU_META = "vmu.json"
VMU_COLOURS = ("white", "red", "blue", "green", "yellow", "black", "crystal", "smoke", "aqua", "rose")   # the common colours first
VMU_COLOUR_LABELS = ("White", "Red", "Blue", "Green", "Yellow", "Black", "Clear", "Smoke", "Aqua", "Pink")


def _ascii_lower(t):
    return re.sub(r"[A-Z]", lambda m: m.group().lower(), t)


def vmu_colour(c):
    """A colour from a form: its value, or the label the Dreamcast's browser may
    send instead (any case). Unknown = white."""
    if not isinstance(c, str):
        return "white"
    for v, label in zip(VMU_COLOURS, VMU_COLOUR_LABELS):
        if _ascii_lower(c) in (v, _ascii_lower(label)):
            return v
    return "white"


VMU_SIZES = (200, 241, 0)      # 0 = no limit; 241 = a VMU with its 41 extra blocks unlocked
VMU_NAME_MAX = 24


def clean_vmu_name(name):
    """Printable ASCII only (the Dreamcast's page is Shift-JIS), one space between words."""
    name = re.sub(r"[^\x20-\x7E]", "", str(name or ""))
    return re.sub(r"\s+", " ", name).strip()[:VMU_NAME_MAX].strip()


def free_vmu_name(metas):
    """'VMU n' for a new VMU: n = how many there are + 1, moved up past names
    already in use (after a delete, count + 1 can be taken)."""
    names = {m["name"].lower() for m in metas}
    n = len(metas) + 1
    while "vmu %d" % n in names:
        n += 1
    return "VMU %d" % n


def split_id(sid):
    """'STEM' or 'VMUID/STEM' -> (vmu, stem); (None, None) if malformed."""
    parts = str(sid or "").split("/")
    if len(parts) == 1:
        parts = [""] + parts
    if len(parts) != 2 or (len(str(sid).split("/")) == 2 and not parts[0]) \
            or (parts[0] and not VmuStore.valid_stem(parts[0])) or not VmuStore.valid_stem(parts[1]):
        return None, None
    return parts[0], parts[1]


def join_id(vmu, stem):
    return "%s/%s" % (vmu, stem) if vmu else stem


class VmuStore:
    def __init__(self, path):
        self.path = path
        self.lock = threading.RLock()
        self._icons = {}

    def ensure(self):
        os.makedirs(self.path, exist_ok=True)

    # ---- folders ----
    def _dir(self, vmu=""):
        """The folder for a VMU id ('' = the top folder, Unsorted); None if there's no such VMU."""
        if not vmu:
            return self.path
        if not self.valid_stem(vmu):
            return None
        d = os.path.join(self.path, vmu)
        return d if os.path.isfile(os.path.join(d, VMU_META)) else None

    def _files(self, vmu=""):
        d = self._dir(vmu)
        try:
            return os.listdir(d) if d else []
        except OSError:
            return []

    def _find(self, stem, ext, vmu=""):
        want = (stem + ext).upper()
        d = self._dir(vmu)
        for f in self._files(vmu):
            if f.upper() == want:
                return os.path.join(d, f)
        return None

    @staticmethod
    def valid_stem(stem):
        return bool(re.fullmatch(r"[A-Za-z0-9_\-]{1,32}", stem or ""))

    # ---- saves ----
    def load(self, stem, vmu=""):
        """(vms bytes, vmi dict) or None."""
        if not self.valid_stem(stem):
            return None
        vmi_p, vms_p = self._find(stem, ".VMI", vmu), self._find(stem, ".VMS", vmu)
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

    def entries(self, vmu=""):
        out = []
        for f in self._files(vmu):
            if not f.upper().endswith(".VMI"):
                continue
            stem = f[:-4]
            got = self.load(stem, vmu)
            if not got:
                continue
            vms, vmi = got
            info = vms_info(vms, vmi["game"], vmi["vmu_name"])
            kind = ("icon" if vmi["vmu_name"].upper() == "ICONDATA_VMS"
                    else "game" if vmi["game"] else "data")
            out.append({
                "id": join_id(vmu, stem), "stem": stem, "vmu": vmu,
                "vmu_name": vmi["vmu_name"], "type": kind,
                "protected": vmi["protected"], "no_vmi": vmi["no_vmi"],
                "short": info["short"], "long": info["long"],
                "blocks": math.ceil(len(vms) / BLOCK), "size": len(vms),
                "frames": len(info["frames"]),
                "date": vmi["when"].strftime("%Y-%m-%d %H:%M"),
                "weekday": WEEKDAYS[(vmi["when"].weekday() + 1) % 7],
                "sort": vmi["when"].timestamp(), "mtime": vmi["mtime"],
            })
        out.sort(key=lambda e: (-e["sort"], e["stem"]))     # newest first; same time: by file name (as vmu.c)
        return out

    def icon(self, stem, scale=1, bg=None, vmu=""):
        got = self.load(stem, vmu)
        if not got:
            return None
        vms, vmi = got
        key = (vmu, stem, vmi["mtime"], scale, bg)
        if key not in self._icons:
            if len(self._icons) > 500:
                self._icons.clear()
            self._icons[key] = icon_gif(vms_info(vms, vmi["game"], vmi["vmu_name"]), scale, bg)
        return self._icons[key]

    def _write(self, name, data, vmu=""):
        d = self._dir(vmu)
        path = os.path.join(d, name)
        tmp = path + ".tmp"
        with open(tmp, "wb") as f:
            f.write(data)
        self._own(tmp, d)
        os.chmod(tmp, 0o644)
        os.replace(tmp, path)

    @staticmethod
    def _own(path, like):
        """Running as root (dreamdial_engine.py): give path to the owner of folder like,
        so the PC app (not root) can still change or delete it."""
        if os.geteuid() == 0:
            st = os.stat(like)
            os.chown(path, st.st_uid, st.st_gid)

    def _new_stem(self, vmu_name, vmu=""):
        base = re.sub(r"[^A-Z0-9]", "", vmu_name.upper())[:8] or "SAVE"
        taken = {f[:-4].upper() for f in self._files(vmu) if f.upper().endswith((".VMI", ".VMS"))}
        if base not in taken:
            return base
        for n in range(1, 10 ** 6):
            s = "%s%d" % (base[:8 - len(str(n))], n)
            if s not in taken:
                return s
        raise ValueError("too many saves with this name")

    def _check_room(self, vmu, vmu_name, blocks, game, replacing=None):
        """For a VMU (not Unsorted): ValueError if a save can't go in. replacing =
        the stem of a save with the same file name that will be replaced."""
        if not vmu:
            return
        meta = self.vmu_meta(vmu)
        if meta is None:
            raise ValueError("that VMU is gone")
        here = [e for e in self.entries(vmu) if e["stem"] != replacing]
        if any(e["vmu_name"] == vmu_name for e in here):
            raise ValueError("%s already has a save named %s" % (meta["name"], vmu_name))
        if game and any(e["type"] == "game" for e in here):
            raise ValueError("%s already has a mini-game; a VMU holds only one" % meta["name"])
        used = sum(e["blocks"] for e in here)
        if meta["size"] and used + blocks > meta["size"]:
            raise ValueError("doesn't fit: needs %d block%s, %s has %d free" % (
                blocks, "" if blocks == 1 else "s", meta["name"], max(0, meta["size"] - used)))

    def add(self, vms, vmu_name, when, game=False, protected=False, vmu="", replacing=None, no_vmi=False):
        """Store one save (in a VMU: checked for room, name clash and the one
        mini-game rule). Returns its id."""
        if not vms or len(vms) > MAX_SAVE:
            raise ValueError("save is empty or too large")
        vmu_name = re.sub(r"[^\x20-\x7E]", "_", vmu_name or "")[:12] or "SAVE"
        info = vms_info(vms, game, vmu_name)
        desc = (info["long"] or info["short"] or vmu_name).encode("shift_jis", "replace")
        with self.lock:
            if vmu and self._dir(vmu) is None:
                raise ValueError("that VMU is gone")
            self._check_room(vmu, vmu_name, math.ceil(len(vms) / BLOCK), game, replacing)
            self.ensure()
            stem = self._new_stem(vmu_name, vmu)
            self._write(stem + ".VMS", vms, vmu)
            self._write(stem + ".VMI", make_vmi(stem, vmu_name, len(vms), when, game,
                                                protected, desc, NO_VMI_MARK if no_vmi else b"DreamDial"), vmu)
            if replacing:
                self.delete(replacing, vmu)
        log.info("VMU: stored %s (%s, %d blocks)", vmu_name, join_id(vmu, stem), math.ceil(len(vms) / BLOCK))
        return join_id(vmu, stem)

    def delete(self, stem, vmu=""):
        if not self.valid_stem(stem):
            return False
        gone = False
        with self.lock:
            for ext in (".VMI", ".VMS", ".gif"):
                p = self._find(stem, ext, vmu)
                if p:
                    os.remove(p)
                    gone = True
        return gone

    def import_files(self, files, vmu=""):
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
                    added.append(self.add(d["vms"], d["vmu_name"], d["when"], d["game"], d["protected"], vmu))
                elif ".VMS" in parts:
                    vms = parts[".VMS"][1]
                    if ".VMI" in parts:
                        v = parse_vmi(parts[".VMI"][1])
                        added.append(self.add(vms, v["vmu_name"] or stem, v["when"] or datetime.datetime.now(),
                                              v["game"], v["protected"], vmu))
                    else:
                        # no VMI: guess, and mark it (shown on the save) until its .VMI is added.
                        # Game files have their header in the second block.
                        game = not looks_like_header(vms, 0) and looks_like_header(vms, BLOCK)
                        added.append(self.add(vms, stem[:12], datetime.datetime.now(), game, False, vmu,
                                              no_vmi=True))
                elif ".VMI" in parts:
                    got = self._attach_vmi(vmu, stem, parts[".VMI"][1])
                    if got:
                        added.append(got)
                    else:
                        errors.append("%s: add its .VMS first, then this .VMI" % parts[".VMI"][0])
                else:
                    for n, _ in parts.values():
                        errors.append("%s: not a VMU save (.VMS, .VMI or .DCI)" % n)
            except (ValueError, struct.error, OSError) as e:
                first = next(iter(parts.values()))[0]
                errors.append("%s: %s" % (first, e))
        return added, errors

    def _attach_vmi(self, vmu, key, data):
        """A .VMI added on its own: the save in this VMU that came without it (marked
        no_vmi, named after the file, same size) gets its real name, date and flags
        back. Returns its new id, or None when no save is waiting for it."""
        v = parse_vmi(data)         # ValueError: "VMI file too short"
        res = data[80:88].split(b"\0", 1)[0].decode("ascii", "replace").upper()
        for e in self.entries(vmu):
            if (not e["no_vmi"] or e["size"] != v["size"] or
                    e["vmu_name"].upper() not in (key.upper(), res)):
                continue
            vms, old = self.load(e["stem"], vmu)
            raw = data[88:100].split(b"\0", 1)[0]
            name = "".join(chr(b) for b in raw) or old["vmu_name"]
            return self.add(vms, name, v["when"] or old["when"], v["game"], v["protected"], vmu,
                            replacing=e["stem"])
        return None

    def export(self, stem, fmt, vmu=""):
        """(filename, mime, bytes) for 'vms', 'vmi' or 'dci'."""
        got = self.load(stem, vmu)
        if not got:
            return None
        vms, vmi = got
        if fmt == "vms":
            return stem + ".VMS", VMS_MIME, vms
        if fmt == "vmi":
            with open(self._find(stem, ".VMI", vmu), "rb") as f:
                return stem + ".VMI", VMI_MIME, f.read()
        if fmt == "dci":
            name = re.sub(r"[^A-Za-z0-9_\-]", "_", vmi["vmu_name"]) or stem
            return name + ".DCI", "application/octet-stream", make_dci(
                vms, vmi["vmu_name"], vmi["when"], vmi["game"], vmi["protected"])
        return None

    def import_image(self, filename, data):
        """A whole-VMU file from the PC becomes a new VMU named after the file.
        Returns (vmu id, ids added, error strings)."""
        saves = parse_vmu_image(data)
        used = sum(math.ceil(len(x["vms"]) / BLOCK) for x in saves)
        stem = os.path.splitext(os.path.basename(filename))[0]
        name = clean_vmu_name(re.sub(r"[_]+", " ", stem)) or "Imported VMU"
        with self.lock:
            vid = self.create_vmu(name, "white")
            if used > VMU_BLOCKS:
                self.edit_vmu(vid, size=241 if used <= 241 else 0)
            added, errors = [], []
            for x in saves:
                try:
                    added.append(self.add(x["vms"], x["vmu_name"], x["when"], x["game"],
                                          x["protected"], vid))
                except ValueError as e:
                    errors.append("%s: %s" % (x["vmu_name"], e))
        return vid, added, errors

    def export_image(self, vmu):
        """(filename, bytes) of a VMU as one raw VMU file, or raises ValueError."""
        meta = self.vmu_meta(vmu)
        if meta is None:
            raise ValueError("that VMU is gone")
        saves = []
        for e in self.entries(vmu):
            got = self.load(e["stem"], vmu)
            if got:
                vms, vmi = got
                saves.append({"vms": vms, "vmu_name": vmi["vmu_name"], "when": vmi["when"],
                              "game": vmi["game"], "protected": vmi["protected"]})
        name = re.sub(r"[^A-Za-z0-9_\-]", "_", meta["name"]).strip("_") or "VMU"
        return name + ".bin", make_vmu_image(saves)

    # ---- VMUs ----
    def vmu_meta(self, vmu):
        """{'id', 'name', 'colour', 'size'} or None."""
        d = self._dir(vmu) if vmu else None
        if not d:
            return None
        try:
            with open(os.path.join(d, VMU_META), encoding="utf-8") as f:
                m = json.load(f)
            if not isinstance(m, dict):
                m = {}
        except (OSError, ValueError):
            m = {}
        size = m.get("size")
        return {"id": vmu,
                "name": clean_vmu_name(m.get("name") if isinstance(m.get("name"), str) else "") or vmu,
                "colour": m.get("colour") if m.get("colour") in VMU_COLOURS else "white",
                "size": size if size in VMU_SIZES else VMU_BLOCKS}

    def vmus(self):
        """All VMUs, by name (then id)."""
        try:
            names = os.listdir(self.path)
        except OSError:
            names = []
        out = [m for m in (self.vmu_meta(n) for n in names if self.valid_stem(n)) if m]
        out.sort(key=lambda m: (m["name"].lower(), m["id"]))
        return out

    def overview(self):
        """Everything the app's VMU tab shows."""
        vmus = []
        for m in self.vmus():
            saves = self.entries(m["id"])
            vmus.append(dict(m, saves=saves, blocks=sum(e["blocks"] for e in saves)))
        unsorted = self.entries()
        every = [e for v in vmus for e in v["saves"]] + unsorted
        return {"dir": self.path, "vmus": vmus, "unsorted": unsorted,
                "saves": every, "blocks": sum(e["blocks"] for e in every)}

    def _write_meta(self, vmu, meta):
        d = os.path.join(self.path, vmu)
        tmp = os.path.join(d, VMU_META + ".tmp")
        with open(tmp, "w", encoding="utf-8") as f:
            json.dump({"name": meta["name"], "colour": meta["colour"], "size": meta["size"]}, f)
        self._own(tmp, d)
        os.replace(tmp, os.path.join(d, VMU_META))

    def create_vmu(self, name, colour="white"):
        """New empty VMU. Returns its id (a folder name made from the name)."""
        name = clean_vmu_name(name) or "VMU"
        colour = vmu_colour(colour)
        base = re.sub(r"-+", "-", re.sub(r"[^A-Za-z0-9_\-]", "-", name)).strip("-")[:24] or "VMU"
        with self.lock:
            self.ensure()
            vid, n = base, 1
            while os.path.exists(os.path.join(self.path, vid)):
                n += 1
                vid = "%s-%d" % (base, n)
            os.makedirs(os.path.join(self.path, vid))
            self._own(os.path.join(self.path, vid), self.path)
            self._write_meta(vid, {"name": name, "colour": colour, "size": VMU_BLOCKS})
        log.info("VMU: new VMU %s (%s)", name, vid)
        return vid

    def edit_vmu(self, vmu, name=None, colour=None, size=None):
        """Change a VMU's name, colour or size. Returns an error string or None."""
        with self.lock:
            meta = self.vmu_meta(vmu)
            if meta is None:
                return "That VMU is gone."
            if name is not None:
                meta["name"] = clean_vmu_name(name) or meta["name"]
            if colour is not None:
                if colour not in VMU_COLOURS:
                    return "Unknown colour."
                meta["colour"] = colour
            if size is not None:
                if size not in VMU_SIZES:
                    return "Unknown size."
                used = sum(e["blocks"] for e in self.entries(vmu))
                if size and used > size:
                    return "Move %d blocks of saves out first: this one has %d." % (used - size, used)
                meta["size"] = size
            self._write_meta(vmu, meta)
        return None

    def remove_vmu(self, vmu):
        """Delete a VMU; its saves move to Unsorted. False if there's no such VMU."""
        with self.lock:
            if self.vmu_meta(vmu) is None:
                return False
            for e in self.entries(vmu):
                vms, vmi = self.load(e["stem"], vmu)
                self.add(vms, vmi["vmu_name"], vmi["when"], vmi["game"], vmi["protected"], no_vmi=vmi["no_vmi"])
                self.delete(e["stem"], vmu)
            d = os.path.join(self.path, vmu)
            os.remove(os.path.join(d, VMU_META))
            try:
                os.rmdir(d)
            except OSError:
                pass        # something else was in there: leave the folder
        log.info("VMU: removed VMU %s", vmu)
        return True

    def transfer(self, sid, to, mode="move", replace=False):
        """Move or copy a save to a VMU ('' = Unsorted).
        -> {"id": new id} | {"clash": the save already there} | {"error": text}"""
        vmu, stem = split_id(sid)
        if stem is None or mode not in ("move", "copy"):
            return {"error": "Bad request."}
        if to and self._dir(to) is None:
            return {"error": "That VMU is gone."}
        if to == vmu:
            return {"id": sid}
        with self.lock:
            got = self.load(stem, vmu)
            if not got:
                return {"error": "That save is gone."}
            vms, vmi = got
            clash = None
            if to:
                clash = next((e for e in self.entries(to) if e["vmu_name"] == vmi["vmu_name"]), None)
                if clash and not replace:
                    return {"clash": clash}
            try:
                new = self.add(vms, vmi["vmu_name"], vmi["when"], vmi["game"], vmi["protected"], to,
                               replacing=clash["stem"] if clash else None, no_vmi=vmi["no_vmi"])
            except (ValueError, OSError) as e:
                return {"error": str(e)[:1].upper() + str(e)[1:] + "."}
            if mode == "move":
                self.delete(stem, vmu)
        return {"id": new}


# --------------------------------------------------------------------------- #
# The page the Dreamcast's browser sees (layout after dreamcast-cloud-vmu)
# --------------------------------------------------------------------------- #

IP_FREEBIND = 15
PAGE_BG = (0xF0, 0xFF, 0xFF)


def _e(s):
    return html.escape(s, quote=True)


def _dc_rows(entries):
    rows = []
    for n, e in enumerate(entries):
        bg = " bgcolor='#eeeeee'" if n % 2 == 0 else ""
        title = e["long"] or e["short"] or e["vmu_name"]
        kind = {"icon": "ICON", "game": "GAME", "data": "DATA"}[e["type"]]
        # like dreamcast-cloud-vmu: the icon is a plain link to the .VMI and the button jumps
        # there too; the Dreamcast's browser then asks which VMU to save to
        icon = ("<a href='/dl/%s.VMI'><img src='/icon/%s.gif' width='64' height='64' alt='' border='0'></a>"
                % (e["id"], e["id"]) if e["frames"] else "&nbsp;")
        rows.append(
            "<table width='598' cellspacing='0' cellpadding='2' border='0'><tr%s>"
            "<td width='68' align='center'>%s</td>"
            "<td><table width='100%%' cellspacing='0' cellpadding='0' border='0'>"
            "<tr><td>%s <font size='2' color='#666666'>%s</font></td></tr>"
            "<tr><td><strong>%s</strong> <font size='2'>%s</font></td></tr>"
            "<tr><td><font size='2'>%s (%s) &nbsp; %d block%s</font></td></tr>"
            "</table></td>"
            "<td width='110' align='right'>"
            "<form><input type='button' value='Save to VMU' onclick='window.location.href=\"/dl/%s.VMI\"'></form>"
            "<form method='get' action='/delete'><input type='hidden' name='f' value='%s'>"
            "<input type='submit' value='Delete'></form>"
            "</td></tr></table>" % (
                bg, icon, _e(title), kind, _e(e["vmu_name"]), _e(e["short"]),
                e["date"], e["weekday"], e["blocks"], "" if e["blocks"] == 1 else "s",
                e["id"], e["id"]))
    return rows


# The page is the same byte for byte in dreamdial-core/src/vmu.c (checked by
# dreamdial-core/tests/vmu_crosscheck.py): change both together.
DC_PICS = os.path.join(os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "dreamdial"), "web", "vmu", "dc")
DC_COLOUR_LABELS = VMU_COLOUR_LABELS
_DC_HEAD = ("<html><head><meta http-equiv='Content-Type' content='text/html; charset=Shift_JIS'>"
            "<title>DreamDial VMU Cloud</title></head>"
            "<body bgcolor='#f0ffff' text='#000000' link='#0000cc' vlink='#0000cc'><center>")
_DC_TAIL = "</center></body></html>"


def dc_pic(name):
    """The GIF for /pic/NAME.gif (a VMU colour or 'unsorted'), or None."""
    if name not in VMU_COLOURS and name != "unsorted":
        return None
    try:
        with open(os.path.join(DC_PICS, "vmu-%s.gif" % name), "rb") as f:
            return f.read()
    except OSError:
        return None


def _pl(n, word):
    return "%d %s%s" % (n, word, "" if n == 1 else "s")


def _dc_meter(used, size, width, height):
    """A storage bar made of table cells (no images)."""
    if not size:
        return ("<table width='%d' cellspacing='0' cellpadding='0' border='0'><tr>"
                "<td bgcolor='#9a978f' height='%d'></td></tr></table>" % (width, height))
    fill = min(width, (2 * width * used + size) // (2 * size))
    colour = "#d8232c" if used >= size else "#e0a800" if used * 100 > size * 85 else "#2fa84f"
    cells = ""
    if fill:
        cells += "<td width='%d' bgcolor='%s' height='%d'></td>" % (fill, colour, height)
    if width - fill:
        cells += "<td width='%d' bgcolor='#cfcfcf' height='%d'></td>" % (width - fill, height)
    return "<table width='%d' cellspacing='0' cellpadding='0' border='0'><tr>%s</tr></table>" % (width, cells)


def _dc_title(summary):
    return ("<table width='598' cellpadding='4' cellspacing='0'><tr><td>"
            "<font size='6'><b>Dream<font color='#f0661c'>Dial</font> VMU Cloud</b></font><br>"
            "<font size='2'>Saves kept on your PC: %s.</font></td></tr></table>" % summary)


def _dc_message(message):
    return ("<table width='598' cellpadding='4'><tr><td bgcolor='#ffffcc'>%s</td></tr></table>" % _e(message)
            if message else "")


def _dc_upload(metas, to, whole_link):
    # No drop-down: the Dreamcast's browser sends the preselected item whatever
    # you pick. A VMU's own page backs up into it; the main page into Unsorted.
    sel = "<input type='hidden' name='to' value='%s'>" % to if to else ""
    link = ""
    if metas and whole_link:
        link += "<font size='2'>This goes to Unsorted. To back up into a VMU, open it below first.</font><br>"
    if whole_link:
        link += "<font size='2'><a href='/whole'>Make a new VMU</a> &nbsp;(then add your saves to it one at a time)</font>"
    return ("<table width='598' bgcolor='#dcdcdc' cellspacing='4' cellpadding='4'><tr><td>"
            "<form method='post' action='/upload' enctype='multipart/form-data'>"
            "<b>Back up a save:</b> <input type='vmfile' name='vmFile'>%s "
            "<input type='submit' value='Upload to PC'></form>%s</td></tr></table><br>" % (sel, link))


def _dc_blocks(used, size):
    return "%d / %d blocks" % (used, size) if size else "%d blocks, no limit" % used


def dc_message(code, save, vmu_name):
    """The note shown after an upload (a code from dc_upload) or a delete."""
    save = save if re.fullmatch(r"[\x20-\x7E]{1,12}", save or "") else "the save"
    if code == "ok":
        return "Backed up %s to %s." % (save, vmu_name) if vmu_name else "Backed up %s." % save
    return {
        "same": "%s is already here and unchanged: skipped." % save,
        "name": "%s already has a save named %s, so this one went to Unsorted." % (vmu_name, save),
        "game": "%s already has a mini-game, so this one went to Unsorted." % vmu_name,
        "full": "%s doesn't have room for %s, so it went to Unsorted." % (vmu_name, save),
        "gone": "That VMU is gone, so %s went to Unsorted." % save,
        "del": "Deleted.",
    }.get(code, "")


def dc_page(store, message=""):
    """The home page: VMU pictures (or, with no VMUs yet, the saves themselves)."""
    metas = store.vmus()
    vmus = [(m, store.entries(m["id"])) for m in metas]
    unsorted = store.entries()
    total = sum(len(es) for _, es in vmus) + len(unsorted)
    if not vmus:
        rows = "".join(_dc_rows(unsorted)) or "<p>No saves yet. Upload one from your VMU above.</p>"
        return (_DC_HEAD + _dc_title(_pl(total, "save")) + _dc_message(message)
                + _dc_upload([], "", True) + rows + _DC_TAIL).encode("shift_jis", "replace")
    cells = []
    for m, es in vmus:
        used = sum(e["blocks"] for e in es)
        cells.append("<td width='25%%'><a href='/v/%s'><img src='/pic/%s.gif' width='40' height='58' border='0' alt=''>"
                     "<br>%s</a><center>%s</center><font size='2'>%s &middot; %s</font></td>" % (
                         m["id"], m["colour"], _e(m["name"]), _dc_meter(used, m["size"], 100, 6),
                         _pl(len(es), "save") if es else "empty", _dc_blocks(used, m["size"])))
    cells.append("<td width='25%%'><a href='/v/'><img src='/pic/unsorted.gif' width='40' height='58' border='0' alt=''>"
                 "<br>Unsorted</a><br><font size='2'>%s</font></td>" % (_pl(len(unsorted), "save") if unsorted else "empty"))
    tiles = "<table width='598' cellspacing='6' cellpadding='2'>"
    for i in range(0, len(cells), 4):
        tiles += "<tr align='center' valign='top'>" + "".join(cells[i:i + 4]) + "</tr>"
    tiles += "</table>"
    return (_DC_HEAD + _dc_title("%s, %s" % (_pl(len(vmus), "VMU"), _pl(total, "save"))) + _dc_message(message)
            + _dc_upload(metas, "", True) + tiles + _DC_TAIL).encode("shift_jis", "replace")


def dc_vmu_page(store, vmu, code="", save=""):
    """One VMU's saves (vmu '' = Unsorted). None if that VMU is gone."""
    metas = store.vmus()
    if not metas:
        return dc_page(store, dc_message(code, save, ""))
    meta = store.vmu_meta(vmu) if vmu else None
    if vmu and meta is None:
        return None
    es = store.entries(vmu)
    used = sum(e["blocks"] for e in es)
    if meta:
        sub = ("%s, %d of %d blocks used" % (_pl(len(es), "save"), used, meta["size"]) if meta["size"]
               else "%s, %s, no limit" % (_pl(len(es), "save"), _pl(used, "block")))
        head = ("<td width='52'><img src='/pic/%s.gif' width='40' height='58' alt=''></td>"
                "<td><font size='5'><b>%s</b></font><br>%s<font size='2'>%s</font></td>" % (
                    meta["colour"], _e(meta["name"]), _dc_meter(used, meta["size"], 260, 8), sub))
    else:
        head = ("<td width='52'><img src='/pic/unsorted.gif' width='40' height='58' alt=''></td>"
                "<td><font size='5'><b>Unsorted</b></font><br><font size='2'>%s that aren't in any VMU</font></td>"
                % _pl(len(es), "save"))
    others = ["<a href='/v/%s'>%s</a>" % (m["id"], _e(m["name"])) for m in metas if m["id"] != vmu]
    if vmu:
        others.append("<a href='/v/'>Unsorted</a>")
    rows = "".join(_dc_rows(es)) or "<p>No saves here yet.</p>"
    return (_DC_HEAD
            + "<table width='598' cellpadding='4' cellspacing='0'><tr>%s"
              "<td align='right' valign='top'><a href='/'>&lt; All VMUs</a></td></tr></table>" % head
            + _dc_message(dc_message(code, save, meta["name"] if meta else ""))
            + _dc_upload(metas, vmu, False) + rows
            + "<br><table width='598'><tr><td><font size='2'>Other VMUs: %s</font></td></tr></table>" % " | ".join(others)
            + _DC_TAIL).encode("shift_jis", "replace")


def vmu_by_id_or_name(store, v):
    """A VMU picked on a Dreamcast page: the form sends its id, but some browsers
    send an option's text instead, so a VMU's name works too. Not found = ""."""
    if not v or (VmuStore.valid_stem(v) and store.vmu_meta(v)):
        return v
    want = v.encode("latin-1").lower()
    return next((m["id"] for m in store.vmus() if m["name"].encode("utf-8").lower() == want), "")


def dc_whole_start(store, message="", want=None):
    """Make a new VMU, step 1: colour and name. No drop-downs or radio buttons
    (the Dreamcast's browser sends the preselected one): the colour is picked
    with links (?c=)."""
    metas = store.vmus()
    taken = [m["colour"] for m in metas]
    pick = next((c for c in VMU_COLOURS if c not in taken), VMU_COLOURS[0])
    if want in VMU_COLOURS:
        pick = want
    swatches = "".join("<td%s><a href='/whole?c=%s'><img src='/pic/%s.gif' width='28' height='41' border='0' alt=''></a>"
                       "<br><font size='1'>%s</font></td>" % (" bgcolor='#f0661c'" if c == pick else "", c, c, label)
                       for c, label in zip(VMU_COLOURS, DC_COLOUR_LABELS))
    return (_DC_HEAD
            + "<table width='598' cellpadding='4' cellspacing='0'><tr><td><font size='5'><b>Make a new VMU</b></font><br>"
              "<font size='2'>Pick its colour and name, then add your saves to it one at a time.</font></td>"
              "<td align='right' valign='top'><a href='/'>&lt; Cancel</a></td></tr></table>"
            + _dc_message(message)
            + "<table width='598' bgcolor='#dcdcdc' cellspacing='0' cellpadding='8'>"
              "<tr><td><b>Its colour</b> <font size='2'>(click one):</font>"
              "<table cellspacing='2' cellpadding='3'><tr align='center'>%s</tr></table>"
              "<form method='post' action='/whole'><input type='hidden' name='mode' value='new'>"
              "<input type='hidden' name='colour' value='%s'>"
              "Name: <input type='text' name='name' value='%s' size='20' maxlength='24'> "
              "<input type='submit' value='Create VMU'></form></td></tr>"
              "</table><br>"
              "<table width='598'><tr><td><font size='2'>New VMUs hold 200 blocks, like a real one. You can change that, "
              "the name and colour later in DreamDial on the PC.</font></td></tr></table>"
              % (swatches, pick, free_vmu_name(metas))
            + _DC_TAIL).encode("shift_jis", "replace")


def dc_upload(store, d, to):
    """A save from the Dreamcast into VMU to ('' = Unsorted). Never overwrites:
    a name clash, a full VMU or a second mini-game puts it in Unsorted instead.
    Returns (code, id or None)."""
    blocks = math.ceil(len(d["vms"]) / BLOCK)
    name = re.sub(r"[^\x20-\x7E]", "_", d["vmu_name"] or "")[:12] or "SAVE"
    code = "ok"
    if to:
        meta = store.vmu_meta(to)
        if meta is None:
            code = "gone"
        else:
            here = store.entries(to)
            same = [e for e in here if e["vmu_name"] == name]
            if same:
                got = store.load(same[0]["stem"], to)
                if got and got[0] == d["vms"]:
                    return "same", None
                code = "name"
            elif d["game"] and any(e["type"] == "game" for e in here):
                code = "game"
            elif meta["size"] and sum(e["blocks"] for e in here) + blocks > meta["size"]:
                code = "full"
    sid = store.add(d["vms"], name, d["when"], d["game"], d["protected"], to if code == "ok" else "")
    return code, sid


def dc_redirect(to, whole, code, save):
    """Where the browser goes after an upload: the VMU's page (whole = the old
    "add saves" page, now that page too)."""
    q = "m=%s&s=%s" % (code, urllib.parse.quote(save, safe=""))
    return "/v/%s?%s" % (to, q)


def dc_confirm_page(store, sid):
    vmu, stem = split_id(sid)
    got = store.load(stem, vmu) if stem else None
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
        "<td><form method='get' action='/v/%s'><input type='submit' value='Cancel'></form></td></tr></table>"
        "</td></tr></table></center></body></html>" % (
            _e(info["long"] or info["short"] or vmi["vmu_name"]), _e(vmi["vmu_name"]), _e(sid), vmu)
    ).encode("shift_jis", "replace")


class _DcHandler(BaseHTTPRequestHandler):
    server_version = "DreamDial-VMU"
    protocol_version = "HTTP/1.0"   # old browsers; one request per connection

    def log_message(self, fmt, *a):
        log.debug("VMU web: %s " + fmt, self.client_address[0], *a)

    def _allowed(self):
        allow = self.server.allow_ip
        return allow is None or self.client_address[0] == allow

    def _send(self, code, body, ctype="text/html; charset=Shift_JIS", extra=(), cache=False):
        self.send_response(code)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(body)))
        if cache:           # the VMU pictures: kept by the browser, so pages load quicker over dial-up
            self.send_header("Cache-Control", "max-age=86400")
        else:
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
        code, save = (q.get("m") or [""])[0], (q.get("s") or [""])[0]
        if path in ("/", "/index.html", "/index.php"):
            return self._send(200, dc_page(store, dc_message(code, save, "")))
        m = re.fullmatch(r"/v/([A-Za-z0-9_\-]*)", path)
        if m:
            page = dc_vmu_page(store, m.group(1), code, save)
            return self._send(200, page) if page else self._send(404, dc_page(store, "That VMU is gone."))
        if path == "/whole":
            vmu = (q.get("v") or [""])[0]
            if not vmu:
                return self._send(200, dc_whole_start(store, "", (q.get("c") or [""])[0]))
            page = dc_vmu_page(store, vmu, code, save) if VmuStore.valid_stem(vmu) else None   # old links
            return self._send(200, page) if page else self._send(200, dc_whole_start(store, "That VMU is gone."))
        m = re.fullmatch(r"/pic/([a-z]+)\.gif", path)
        if m:
            gif = dc_pic(m.group(1))
            return self._send(200, gif, "image/gif", cache=True) if gif else self._send(404, b"", "image/gif")
        m = re.fullmatch(r"/icon/((?:[A-Za-z0-9_\-]+/)?[A-Za-z0-9_\-]+)\.gif", path)
        if m:
            vmu, stem = split_id(m.group(1))
            gif = store.icon(stem, 2, PAGE_BG, vmu) if stem else None
            return self._send(200, gif, "image/gif") if gif else self._send(404, b"", "image/gif")
        m = re.fullmatch(r"/(?:dl|uploads)/((?:[A-Za-z0-9_\-]+/)?[A-Za-z0-9_\-]+)\.(VMI|VMS)", path, re.I)
        if m:
            vmu, stem = split_id(m.group(1))
            got = store.export(stem, m.group(2).lower(), vmu) if stem else None
            if not got:
                return self._send(404, dc_page(store, "That save is gone."))
            name, mime, data = got
            log.info("VMU: Dreamcast downloading %s", name)
            return self._send(200, data, mime)
        if path == "/delete":
            return self._send(200, dc_confirm_page(store, (q.get("f") or [""])[0]))
        # any other page (a game's old home page sent here, a typo) opens the
        # home page; a missing picture or file stays a 404
        if not path.lower().endswith((".gif", ".jpg", ".jpeg", ".png", ".vms", ".vmi", ".dci", ".bin")):
            return self._send(200, dc_page(store, dc_message("", "", "")))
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
            to = vmu_by_id_or_name(store, (fields.get("to") or b"").decode("latin-1"))
            try:
                d = decode_upload(payload)
                code, sid = dc_upload(store, d, to)
            except (ValueError, OSError, base64.binascii.Error) as e:
                log.warning("VMU: upload failed: %s", e)
                return self._send(200, dc_page(store, "Upload failed: %s" % e))
            if sid and self.server.on_change:
                self.server.on_change("uploaded " + sid)
            name = re.sub(r"[^\x20-\x7E]", "_", d["vmu_name"] or "")[:12] or "SAVE"
            return self._redirect(dc_redirect(to, fields.get("w") == b"1", code, name))
        if path == "/whole":
            mode = (fields.get("mode") or b"").decode("latin-1")
            vmu = vmu_by_id_or_name(store, (fields.get("vmu") or b"").decode("latin-1"))
            if mode == "old" and vmu and store.vmu_meta(vmu):
                return self._redirect("/v/" + vmu)
            colour = (fields.get("colour") or b"").decode("latin-1")
            log.debug("VMU web: new VMU, colour %r from the form", colour)
            vid = store.create_vmu((fields.get("name") or b"").decode("latin-1"), colour)
            if self.server.on_change:
                self.server.on_change("new VMU " + vid)
            return self._redirect("/v/" + vid)
        if path in ("/delete", "/delete.php"):
            sid = (fields.get("f") or fields.get("file") or b"").decode("latin-1")
            vmu, stem = split_id(sid)
            if stem and store.delete(stem, vmu):
                log.info("VMU: Dreamcast deleted %s", sid)
                if self.server.on_change:
                    self.server.on_change("deleted " + sid)
            return self._redirect("/v/%s?m=del" % (vmu or ""))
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
