#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Checks src/services/vmu*.c against archive/python-app/dreamdial_vmu.py byte for byte: icon GIFs,
the Dreamcast page, downloads and the VMI files it writes.

Usage: python3 -I tests/vmu_crosscheck.py build/test_vmu
Uses copies of the saves in ~/.local/share/dreamdial/vmu (if any) plus
synthetic ones (animated, game, ICONDATA_VMS mono + colour, transparency)."""
import datetime
import json
import os
import random
import shutil
import struct
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "..", "archive", "python-app"))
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
same("page with message", V.dc_page(store, "Backed up SONIC.").replace(b"", b""),
     run("get", work, "/?m=ok&s=SONIC").split(b"\r\n\r\n", 1)[1])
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

# ---- the Dreamcast's POSTs: the real Python page server against C, on two copies ----
import base64
import http.client
import threading

TO_DC = bytes.maketrans(b"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/=",
                        b"AZOLYNdnETmP6ci3Sze9IyXBhDgfQq7l5batM4rpKJj8CusxRF+k2V0wUGo1vWH/=")


def vmfile(name, data, game=False):
    return (b"filename=%s\nfs=%d\ntm=20261210213045\ntp=%d\n\n" % (name, len(data), 1 if game else 0)
            + base64.b64encode(data).translate(TO_DC))


def multipart(fields):
    out = b""
    for k, v in fields:
        out += b"--XyZ\r\nContent-Disposition: form-data; name=\"%s\"\r\n\r\n%s\r\n" % (k, v)
    return out + b"--XyZ--\r\n"


wp, wc = os.path.join("build", "vmu-cross-py"), os.path.join("build", "vmu-cross-c")
for d in (wp, wc):
    shutil.rmtree(d, ignore_errors=True)
    shutil.copytree(work, d)
pstore = V.VmuStore(wp)
srv = V.VmuWebServer("127.0.0.1", pstore, ports=(0,))
srv.start()


def py_req(method, target, ctype=None, body=b""):
    c = http.client.HTTPConnection("127.0.0.1", srv.port, timeout=10)
    c.request(method, target, body=body if method == "POST" else None,
              headers={"Content-Type": ctype} if ctype else {})
    r = c.getresponse()
    out = r.status, r.getheader("Location"), r.read()
    c.close()
    return out


def c_req(method, target, ctype=None, body=b""):
    if method == "GET":
        raw = run("get", wc, target)
    else:
        bf = os.path.join("build", "vmu-cross-body")
        with open(bf, "wb") as f:
            f.write(body)
        raw = run("post", wc, target, ctype, bf)
    head, data = raw.split(b"\r\n\r\n", 1)
    lines = head.decode("latin-1").split("\r\n")
    loc = next((x.split(": ", 1)[1] for x in lines if x.lower().startswith("location:")), None)
    return int(lines[0].split()[1]), loc, data


def both(what, method, target, ctype=None, body=b""):
    p, c = py_req(method, target, ctype, body), c_req(method, target, ctype, body)
    same(what + " (status, location)", repr(p[:2]).encode(), repr(c[:2]).encode())
    same(what, p[2], c[2])
    return p[1]


MP = "multipart/form-data; boundary=XyZ"
FORM = "application/x-www-form-urlencoded"
data1 = header(b"POST", b"Posted save", 1, 0, pal) + icons[:512] + bytes(500)
both("whole: new VMU", "POST", "/whole", FORM, b"mode=new&name=My+%22new%22+VMU%21&colour=red")
new_id = "My-new-VMU"
both("whole: pick existing", "POST", "/whole", FORM, b"mode=old&vmu=" + hunter.encode())
both("whole: existing gone -> new", "POST", "/whole", FORM, b"mode=old&vmu=nope&name=&colour=bad")
steps = [
    ("upload into new VMU", [(b"to", new_id.encode()), (b"w", b"1"), (b"vmFile", vmfile(b"POSTED", data1))]),
    ("upload same again", [(b"to", new_id.encode()), (b"w", b"1"), (b"vmFile", vmfile(b"POSTED", data1))]),
    ("upload same name, new data", [(b"to", new_id.encode()), (b"vmFile", vmfile(b"POSTED", data1[:-1] + b"x"))]),
    ("upload game", [(b"to", new_id.encode()), (b"vmFile", vmfile(b"MYGAME2", bytes(512) + data1, True))]),
    ("upload second game", [(b"to", new_id.encode()), (b"vmFile", vmfile(b"MYGAME3", bytes(512) + data1, True))]),
    ("upload too big for 200", [(b"to", hunter.encode()), (b"vmFile", vmfile(b"HUGE", bytes(512 * 199)))]),
    ("upload to a gone VMU", [(b"to", b"gone"), (b"vmFile", vmfile(b"LOST", data1))]),
    ("upload, no VMU", [(b"vmFile", vmfile(b"PLAIN & <x>", data1))]),
    ("upload, bad to", [(b"to", b"../x"), (b"vmFile", vmfile(b"BAD", data1))]),
    ("upload broken", [(b"to", new_id.encode()), (b"vmFile", b"filename=X\n\nAAAAA")]),
]
for what, fields in steps:
    both(what, "POST", "/upload", MP, multipart(fields))

# What a Dreamcast browser may send instead of an option's value: its text.
for body in (b"mode=new&name=Label+red&colour=Red", b"mode=new&name=Label+pink&colour=PINK",
             b"mode=new&name=Label+clear&colour=Clear", b"mode=new&name=Value+rose&colour=rose",
             b"mode=old&vmu=pso+-+HUNTER", b"mode=old&vmu=Nobody&name=No+match&colour=Smoke"):
    both("whole: %s" % body.decode(), "POST", "/whole", FORM, body)
for what, fields in [("upload to a VMU by name", [(b"to", b"PSO - Hunter"), (b"vmFile", vmfile(b"BYNAME", data1))]),
                     ("upload, Unsorted label", [(b"to", b"Unsorted"), (b"vmFile", vmfile(b"UNSORT", data1))])]:
    both(what, "POST", "/upload", MP, multipart(fields))
for vid, want in (("Label-red", "red"), ("Label-pink", "rose"), ("Label-clear", "crystal"), ("Value-rose", "rose"),
                  ("No-match", "smoke")):
    cm = json.load(open(os.path.join(wc, vid, "vmu.json"))) if os.path.exists(os.path.join(wc, vid, "vmu.json")) else {}
    same("colour of %s" % vid, (pstore.vmu_meta(vid) or {}).get("colour", "?").encode(), cm.get("colour", "?").encode())
    same("colour of %s is %s" % (vid, want), want.encode(), cm.get("colour", "?").encode())
same("upload by name landed in the VMU", b"True",
     str(any(e["stem"] == "BYNAME" for e in pstore.entries(hunter))).encode())
gone_one = pstore.entries(new_id)[0]["id"]
both("delete in a VMU", "POST", "/delete", FORM, b"f=" + gone_one.encode())
for target in ["/", "/v/", "/v/" + new_id, "/v/" + hunter, "/v/nope", "/v/a.b", "/whole", "/whole?v=" + new_id,
               "/whole?v=nope", "/whole?c=red", "/whole?c=Red", "/whole?c=nope", "/whole?c=rose&v=", "/whole?v=" + new_id + "&m=same&s=POSTED", "/v/" + new_id + "&m=name&s=POSTED",
               "/v/%s?m=full&s=HUGE" % hunter, "/v/?m=gone&s=LOST", "/v/?m=ok&s=%3Cscript%3E", "/?m=del",
               "/pic/blue.gif", "/pic/unsorted.gif", "/pic/nope.gif", "/pic/../x.gif",
               "/delete?f=" + pstore.entries(hunter)[0]["id"]]:
    both("GET " + target, "GET", target)
srv.stop()

print("vmu_crosscheck: %d comparisons (%d real save files), %d mismatched" % (checked, copied, fails))
sys.exit(1 if fails else 0)
