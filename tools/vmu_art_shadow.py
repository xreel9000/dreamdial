#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Bake the drop shadow into the VMU pictures for dreamdial/web/vmu/.

The app used a CSS drop-shadow filter, but WebKitGTK's GPU path flickered random
colours with it, so the shadow is drawn into the PNG instead (same look).
Usage: vmu_art_shadow.py SRC_DIR [OUT_DIR]   (SRC_DIR holds vmu-<colour>.png cut-outs)
"""
import glob
import os
import sys

from PIL import Image, ImageFilter

W, H = 256, 368                 # every picture is fitted into this box first
PAD_X, PAD_TOP, PAD_BOTTOM = 14, 6, 22
OFFSET_Y, BLUR, ALPHA = 10, 6, 0.30   # about 0 4px 5px rgba(0,0,0,.28) at the tile size

src = sys.argv[1]
out = sys.argv[2] if len(sys.argv) > 2 else os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "dreamdial", "web", "vmu")
for f in sorted(glob.glob(os.path.join(src, "vmu-*.png"))):
    im = Image.open(f).convert("RGBA")
    im.thumbnail((W, H), Image.LANCZOS)
    pic = Image.new("RGBA", (W, H))
    pic.paste(im, ((W - im.width) // 2, (H - im.height) // 2))
    cw, ch = W + 2 * PAD_X, H + PAD_TOP + PAD_BOTTOM
    a = pic.getchannel("A").point(lambda v: int(v * ALPHA))
    sh = Image.new("RGBA", (cw, ch), (0, 0, 0, 0))
    mask = Image.new("L", (cw, ch), 0)
    mask.paste(a, (PAD_X, PAD_TOP + OFFSET_Y))
    sh.putalpha(mask.filter(ImageFilter.GaussianBlur(BLUR)))
    sh.alpha_composite(pic, (PAD_X, PAD_TOP))
    dst = os.path.join(out, os.path.basename(f))
    sh.save(dst, optimize=True)
    print(os.path.basename(f), sh.size, os.path.getsize(dst))
