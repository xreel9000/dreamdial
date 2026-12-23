#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""update_check.py - the update check's version numbers and notes (feeds_update.c).

    python3 -I tests/update_check.py build/feeds_tool
"""
import json
import subprocess
import sys
import tempfile

tool = sys.argv[1]
checks = fails = 0


def check(ok, what):
    global checks, fails
    checks += 1
    if not ok:
        fails += 1
        print("FAIL:", what)


def run(*a):
    p = subprocess.run([tool, *a], capture_output=True, text=True, timeout=30)
    check(p.returncode == 0 and not p.stderr, "clean run of %r: %s" % (a, p.stderr[:300]))
    return p.stdout.strip()


# oldest to newest: every pair is compared both ways
ORDER = ["0.1-alpha", "0.1-beta", "v0.1-beta.2", "0.1beta10", "0.1-rc1", "0.1", "0.1.1", "0.2-beta1", "v0.2", "0.10", "1.0"]
for i, a in enumerate(ORDER):
    for j, b in enumerate(ORDER):
        check(run("vercmp", a, b) == "1 1 %d" % ((i > j) - (i < j)), "%s against %s" % (a, b))
check(run("vercmp", "v0.2", "0.2.0") == "1 1 0", "0.2 is 0.2.0")
for bad in ("", "latest", "0.", "0.2-", "0.2-beta1x", "0.2 beta", "1.2.3.4.5", "9999999", "0.2<b>", "-1", "0.2-beta-", "v"):
    check(run("vercmp", bad, "0.1") == "0 1 0", "not a version: %r" % bad)


def newest(rel, have="0.1"):
    with tempfile.NamedTemporaryFile("w", suffix=".json") as f:
        json.dump(rel, f)
        f.flush()
        return json.loads(run("newest", f.name, have))


def note(body):
    return newest([{"tag_name": "v0.2", "body": body}])["note"]


r = newest([{"tag_name": "v0.2", "body": "two"}, {"tag_name": "v0.3-beta", "prerelease": True, "body": "three"},
            {"tag_name": "v9", "draft": True}, {"tag_name": "nightly"}, 5, {"tag_name": 7}])
check(r == {"latest": "0.3-beta", "note": "three", "cmp": 1}, "the highest version wins, no drafts: %r" % r)
check(newest([]) is None and newest({"message": "Not Found"}) is None and newest([{"tag_name": "x"}]) is None, "none")
check(newest([{"tag_name": "v0.1"}])["cmp"] == 0, "the same version isn't newer")
check(note("## What's new\r\n\r\n- **Added** modem `support`, see [the guide](https://evil.example/x)\r\n- more")
      == "Added modem support, see the guide", "the first real line, as plain text")
check(note("![pic](x)\n<!-- hi -->\n---\n\n**Full Changelog**: https://x\n") == "", "nothing worth showing")
check(note(None) == "" and note("") == "", "no text")
check("\x1b" not in note("a\x1b[31mred\x07 b") and note("a\tb\x00c").startswith("ab"), "no control characters")
long = note("word " * 100)
check(len(long) <= 160 and long.endswith("word..."), "long notes are cut at a word: %r" % long)
long = note("\u00e9" * 300)
check(len(long.encode()) <= 160 and set(long[:-3]) == {"\u00e9"}, "and not inside a character")
check(note("[broken](never closed") and note("]]]](((") is not None, "odd brackets")

print("update_check: %d checks, %d failed" % (checks, fails))
sys.exit(1 if fails else 0)
