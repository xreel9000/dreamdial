#!/usr/bin/env python3
"""Checks src/vmu.c against dreamdial/dreamdial_vmu.py byte for byte: icon GIFs,
the Dreamcast page, downloads and the VMI files it writes.

Usage: python3 -I tests/vmu_crosscheck.py build/test_vmu
Uses copies of the saves in ~/.local/share/dreamdial/vmu (if any) plus
synthetic ones (animated, game, ICONDATA_VMS mono + colour, transparency)."""
import datetime
import os
import random
import shutil
import struct
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "..", "dreamdial"))
import dreamdial_vmu as V  # noqa: E402

tool = sys.argv[1]
work = os.path.join("build", "vmu-cross")
shutil.rmtree(work, ignore_errors=True)
os.makedirs(work)
real = os.path.expanduser("~/.local/share/dreamdial/vmu")
copied = 0
if os.path.isdir(real):
    for f in os.listdir(real):
        if f.upper().endswith((".VMS", ".VMI")):
            shutil.copy(os.path.join(real, f), work)
            copied += 1

store = V.VmuStore(work)
rnd = random.Random(56)


def header(short, long, frames, speed, pal):
    h = bytearray(0x80)
    h[0:16] = short.ljust(16)
    h[16:48] = long.ljust(32)
    h[48:64] = b"crosscheck".ljust(16)
    struct.pack_into("<HHH", h, 0x40, frames, speed, 0)
    for i, c in enumerate(pal):
        struct.pack_into("<H", h, 0x60 + 2 * i, c)
    return bytes(h)


pal = [0x0000] + [0xF000 | rnd.randrange(0x1000) for _ in range(15)]
when = datetime.datetime(2026, 12, 10, 21, 30, 45)
# animated data save, 3 frames, transparent colour 0
icons = bytes(rnd.randrange(256) for _ in range(512 * 3))
store.add(header(b"ANIM", b"Animated \x82\xa0 sjis \x81\x40 & <x>", 3, 7, pal) + icons + bytes(1024), "ANIMSAVE", when)
# game file: header in block 2, single frame, odd speed
store.add(bytes(512) + header(b"GAME", b"A game", 1, 0, pal) + icons[:512] + bytes(600), "MYGAME", when, game=True)
# 16 frames with long random pixels (LZW table resets at scale 2)
store.add(header(b"BIG", b"Many frames", 16, 1, pal) + bytes(rnd.randrange(256) for _ in range(512 * 16)), "BIGANIM",
          when - datetime.timedelta(days=3))
# ICONDATA_VMS: mono only, then mono + colour
mono = bytearray(0x18 + 128)
mono[0:16] = b"Mono icon".ljust(16)
struct.pack_into("<II", mono, 0x10, 0x18, 0)
mono[0x18:] = bytes(rnd.randrange(256) for _ in range(128))
store.add(bytes(mono) + bytes(512), "ICONDATA_VMS", when - datetime.timedelta(hours=1))
col = bytearray(0x18 + 128 + 32 + 512)
col[0:16] = b"Colour icon".ljust(16)
struct.pack_into("<II", col, 0x10, 0x18, 0x18 + 128)
for i, c in enumerate(pal):
    struct.pack_into("<H", col, 0x18 + 128 + 2 * i, c)
col[0x18 + 128 + 32:] = icons[:512]
store.add(bytes(col), "ICONDATA_VMS", when - datetime.timedelta(hours=2))
# no icon at all
store.add(header(b"NOICON", b"", 0, 0, pal) + bytes(400), "NOICON", when - datetime.timedelta(hours=3))

fails = 0
checked = 0


def same(what, a, b):
    global fails, checked
    checked += 1
    if a != b:
        fails += 1
        n = next((i for i in range(min(len(a), len(b))) if a[i] != b[i]), min(len(a), len(b)))
        print("MISMATCH %s: python %d bytes, C %d bytes, first difference at %d" % (what, len(a), len(b), n))
        print("  python: %r" % a[max(0, n - 40):n + 40])
        print("  C:      %r" % b[max(0, n - 40):n + 40])


def run(*args):
    return subprocess.run([tool] + list(args), capture_output=True, check=True).stdout


for e in store.entries():
    stem = e["id"]
    vms, vmi = store.load(stem)
    info = V.vms_info(vms, vmi["game"], vmi["vmu_name"])
    for scale, bg in ((1, None), (2, V.PAGE_BG), (2, None), (3, (1, 2, 3))):
        py = V.icon_gif(info, scale, bg) or b""
        c = run("gif", work, stem, str(scale), "-1" if bg is None else "0x%02X%02X%02X" % bg)
        same("gif %s x%d bg=%s" % (stem, scale, bg), py, c)
    for ext in ("VMS", "VMI"):
        c = run("get", work, "/dl/%s.%s" % (stem, ext))
        body = c.split(b"\r\n\r\n", 1)[1]
        same("download %s.%s" % (stem, ext), store.export(stem, ext.lower())[2], body)

same("page", V.dc_page(store), run("page", work))
same("page with message", V.dc_page(store, "Saved to the PC."),
     run("get", work, "/?m=ok").split(b"\r\n\r\n", 1)[1])
for e in store.entries()[:3]:
    same("confirm %s" % e["id"], V.dc_confirm_page(store, e["id"]),
         run("get", work, "/delete?f=" + e["id"]).split(b"\r\n\r\n", 1)[1])

# VMI written by C (test_vmu's unit run leaves build/vmu-test) vs make_vmi
cdir = os.path.join("build", "vmu-test", "nested", "vmu")
cs = V.VmuStore(cdir)
for e in cs.entries():
    vms, vmi = cs.load(e["id"])
    info = V.vms_info(vms, vmi["game"], vmi["vmu_name"])
    desc = (info["long"] or info["short"] or vmi["vmu_name"]).encode("shift_jis", "replace")
    py = V.make_vmi(e["id"], vmi["vmu_name"], len(vms), vmi["when"], vmi["game"], vmi["protected"], desc)
    with open(os.path.join(cdir, e["id"] + ".VMI"), "rb") as f:
        same("VMI written by C for %s" % e["id"], py, f.read())

# VMU folders: the page groups saves by VMU (sorted by name, then id), then Unsorted
first = store.entries()[:2]
hunter = store.create_vmu("PSO - Hunter", "blue")
odd = store.create_vmu("  zeta \u00e9  two  spaces ", "red")
store.create_vmu("Empty one")
for e in first:
    vms, vmi = store.load(e["id"])
    store.add(vms, vmi["vmu_name"], vmi["when"], vmi["game"], vmi["protected"], vmu=hunter)
vms, vmi = store.load(first[0]["id"])
store.add(vms, vmi["vmu_name"], vmi["when"], vmi["game"], vmi["protected"], vmu=odd)
os.makedirs(os.path.join(work, "Nameless"))
with open(os.path.join(work, "Nameless", "vmu.json"), "w") as f:
    f.write('{"name": 5}')
os.makedirs(os.path.join(work, "not-a-vmu"))            # no vmu.json: ignored
same("page with VMUs", V.dc_page(store), run("page", work))
for v in store.vmus():
    for e in store.entries(v["id"]):
        for ext in ("VMS", "VMI"):
            body = run("get", work, "/dl/%s.%s" % (e["id"], ext)).split(b"\r\n\r\n", 1)[1]
            same("download %s.%s" % (e["id"], ext), store.export(e["stem"], ext.lower(), v["id"])[2], body)
        same("confirm %s" % e["id"], V.dc_confirm_page(store, e["id"]),
             run("get", work, "/delete?f=" + e["id"]).split(b"\r\n\r\n", 1)[1])
        gif = run("get", work, "/icon/%s.gif" % e["id"]).split(b"\r\n\r\n", 1)[1]
        same("icon %s" % e["id"], store.icon(e["stem"], 2, V.PAGE_BG, v["id"]) or b"", gif)
for bad in ("/dl/../x.VMI", "/dl/%s/../%s.VMI" % (hunter, first[0]["id"]), "/dl/nope/X.VMI", "/dl/a/b/c.VMI"):
    got = run("get", work, bad)
    same("refused %s" % bad, b"404", got.split(b" ", 2)[1])

print("vmu_crosscheck: %d comparisons (%d real save files), %d mismatched" % (checked, copied, fails))
sys.exit(1 if fails else 0)
