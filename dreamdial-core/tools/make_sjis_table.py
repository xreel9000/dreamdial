#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Writes src/services/sjis_table.h: Shift-JIS two-byte codes -> Unicode, taken from
Python's own "shift_jis" codec (what dreamdial_vmu.py uses), so the C GUI
shows save names exactly as the Python one does.

    python3 -I tools/make_sjis_table.py > src/services/sjis_table.h"""
LEADS = list(range(0x81, 0xA0)) + list(range(0xE0, 0xEB))
print("/* sjis_table.h - made by tools/make_sjis_table.py from Python's shift_jis codec.")
print(" * SJIS_PAIR[lead row][trail - 0x40]; rows: leads 0x81-0x9F, then 0xE0-0xEA.")
print(" * 0 = not a character (Python decodes it as U+FFFD and goes on with the next byte). */")
print("#ifndef DPC_SJIS_TABLE_H\n#define DPC_SJIS_TABLE_H\n")
print("#include <stdint.h>\n")
print("#define SJIS_TRAILS (0xFC - 0x40 + 1)")
print("static const uint16_t SJIS_PAIR[%d][SJIS_TRAILS] = {" % len(LEADS))
for lead in LEADS:
    row = []
    for t in range(0x40, 0xFD):
        try:
            s = bytes([lead, t]).decode("shift_jis")
            row.append(ord(s) if len(s) == 1 and ord(s) < 0x10000 else 0)
        except UnicodeDecodeError:
            row.append(0)
    print("    { /* 0x%02X */" % lead)
    for i in range(0, len(row), 12):
        print("        " + ", ".join("0x%04X" % v for v in row[i:i + 12]) + ",")
    print("    },")
print("};\n\n#endif")
