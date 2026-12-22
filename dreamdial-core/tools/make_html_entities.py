#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Writes src/services/html_entities.h: what Python's html.unescape() knows (the HTML5
named references, the replacements for bad numeric ones, the code points it
drops), so the C GUI decodes web pages exactly as dreamdial_gui.py does.

    python3 -I tools/make_html_entities.py > src/services/html_entities.h"""
import html
import html.entities


def c_str(s):
    """Every byte as \\xNN: a hex digit right after an escape would join it."""
    return '"' + "".join("\\x%02x" % b for b in s.encode("utf-8")) + '"'


def c_name(s):
    assert all(0x20 < ord(c) < 0x7F and c not in '"\\?' for c in s), s
    return '"' + s + '"'


names = sorted(html.entities.html5)
print("/* html_entities.h - made by tools/make_html_entities.py from Python's html module.")
print(" * HTML_ENTITIES: name (with its ';' when it has one) -> UTF-8, sorted by name (strcmp).")
print(" * HTML_BAD_REFS: numeric references html.unescape replaces; HTML_DROPPED_REFS: ones it drops. */")
print("#ifndef DPC_HTML_ENTITIES_H\n#define DPC_HTML_ENTITIES_H\n")
print("#include <stdint.h>\n")
print("typedef struct { const char *name, *text; } html_entity;")
print("static const html_entity HTML_ENTITIES[] = {")
for n in names:
    print("    {%s, %s}," % (c_name(n), c_str(html.entities.html5[n])))
print("};\n#define HTML_N_ENTITIES (sizeof HTML_ENTITIES / sizeof HTML_ENTITIES[0])\n")
bad = html._invalid_charrefs
print("typedef struct { uint32_t code; const char *text; } html_bad_ref;")
print("static const html_bad_ref HTML_BAD_REFS[] = {")
for k in sorted(bad):
    print("    {0x%X, %s}," % (k, c_str(bad[k])))
print("};\n#define HTML_N_BAD_REFS (sizeof HTML_BAD_REFS / sizeof HTML_BAD_REFS[0])\n")
print("static const uint32_t HTML_DROPPED_REFS[] = {")
cps = sorted(html._invalid_codepoints)
for i in range(0, len(cps), 10):
    print("    " + ", ".join("0x%X" % c for c in cps[i:i + 10]) + ",")
print("};\n#define HTML_N_DROPPED_REFS (sizeof HTML_DROPPED_REFS / sizeof HTML_DROPPED_REFS[0])\n")
print("#endif")
