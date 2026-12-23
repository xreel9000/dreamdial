# SPDX-License-Identifier: MPL-2.0
"""Makes a console .exe a windowed one: no command window when double-clicked
(PE optional header, Subsystem 3 -> 2; the build itself stays a console
program for the tests).   windowed.py PROGRAM.exe"""
import struct
import sys

p = sys.argv[1]
b = bytearray(open(p, "rb").read())
pe = struct.unpack_from("<I", b, 0x3C)[0]
assert b[pe:pe + 4] == b"PE\0\0"
off = pe + 24 + 68                      # Subsystem in the optional header
assert struct.unpack_from("<H", b, off)[0] in (2, 3)
struct.pack_into("<H", b, off, 2)
open(p, "wb").write(bytes(b))
