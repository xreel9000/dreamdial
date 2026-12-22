#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Writes fuzz/vmu-seeds/ (starting inputs for build/fuzz_vmu)."""
import os

out = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "fuzz", "vmu-seeds")
saves = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "tests", "vmu-saves")
os.makedirs(out, exist_ok=True)
upload = (b"XyZ\r\nContent-Disposition: form-data; name=\"vmFile\"\r\n\r\n"
          b"filename=A\nfs=600\ntm=20261210213045\ntp=1\n\nAZOLYNdnETmP6ci3\r\nXyZ--\r\n")
seeds = {
    "get": b"GET / HTTP/1.0\r\n\r\n",
    "getok": b"GET /?m=ok HTTP/1.0\r\nHost: vmu.local\r\n\r\n",
    "icon": b"GET /icon/ANIMSAVE.gif HTTP/1.0\r\n\r\n",
    "dl": b"GET /dl/MYGAME.VMI HTTP/1.0\r\n\r\n",
    "head": b"HEAD /uploads/ICONDATA.VMS HTTP/1.0\r\n\r\n",
    "confirm": b"GET /delete?f=ANIMSAVE HTTP/1.0\r\n\r\n",
    "upload": b"POST /upload HTTP/1.0\r\nContent-Type: multipart/form-data; boundary=XyZ\r\n"
              b"Content-Length: %d\r\n\r\n" % len(upload) + upload,
    "upload-form": b"POST /upload.php HTTP/1.0\r\nContent-Type: application/x-www-form-urlencoded\r\n"
                   b"Content-Length: 40\r\n\r\nvmFile=filename%3DX%0Afs%3D9%0A%0AAZOLYN",
    "postdel": b"POST /delete HTTP/1.0\r\nContent-Length: 10\r\n\r\nf=ANIMSAVE",
    "up": b"Ufilename=X\nfs=10\ntp=1\ntm=202612102130451\n\nAZOLYNdnETmP6ci3Sze9IyXB==",
}
with open(os.path.join(saves, "ANIMSAVE.VMS"), "rb") as f:
    seeds["vms"] = b"V" + f.read()[:2200]
with open(os.path.join(saves, "ICONDATA.VMS"), "rb") as f:
    seeds["icondata"] = b"V" + f.read()
for name, data in seeds.items():
    with open(os.path.join(out, name), "wb") as f:
        f.write(data)
print("wrote %d seeds" % len(seeds))
