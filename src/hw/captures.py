# SPDX-License-Identifier: MPL-2.0
"""Where live runs keep their files: <project>/captures/ (not /tmp, which a reboot empties: the
2026-11-29 Lenovo V.42 / V.42bis / latency recordings were lost that way).

    captures/2026-11-29/105430-pppbridge-lenovo/call-rx.wav, call-tx.wav, call-both.wav,
                                                 call-applemodem.log, call.log (console), ...

One new folder per run, so nothing is overwritten. captures/ is not in git (several MB per call);
copy the calls worth keeping into recordings/NN-name/ as before. Under sudo, give_back() hands the
files to the user who ran sudo, so they can be moved or deleted without root.
"""
import atexit
import os
import time

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
CAPTURES = os.path.join(ROOT, "captures")


def run_dir(tool, tag=""):
    """a new folder captures/<date>/<HHMMSS>-<tool>[-<tag>] (created; owner fixed at exit)"""
    name = time.strftime("%H%M%S") + f"-{tool}" + (f"-{tag}" if tag else "")
    d = os.path.join(CAPTURES, time.strftime("%Y-%m-%d"), name)
    k = 2
    while os.path.exists(d):                        # two runs in the same second
        d = os.path.join(CAPTURES, time.strftime("%Y-%m-%d"), f"{name}-{k}"); k += 1
    os.makedirs(d)
    give_back_at_exit(d)
    return d


def run_prefix(tool, tag=""):
    """file prefix inside a new run folder: <folder>/call  (-> call-rx.wav, call.log, ...)"""
    return os.path.join(run_dir(tool, tag), "call")


def tool_dir(tool):
    """a fixed folder captures/<tool> for tools that compare runs by label (staircase, noisefloor)"""
    d = os.path.join(CAPTURES, tool)
    os.makedirs(d, exist_ok=True)
    give_back_at_exit(d)
    return d


def give_back(path):
    """sudo runs: chown path (recursively) and its parents up to captures/ to the sudo user"""
    uid, gid = os.environ.get("SUDO_UID"), os.environ.get("SUDO_GID")
    if os.geteuid() != 0 or not uid:
        return
    uid, gid = int(uid), int(gid or uid)
    path = os.path.abspath(path)
    for top, dirs, files in os.walk(path):
        for n in [top] + [os.path.join(top, f) for f in dirs + files]:
            try: os.lchown(n, uid, gid)
            except OSError: pass
    p = os.path.dirname(path)
    while p.startswith(CAPTURES):
        try: os.lchown(p, uid, gid)
        except OSError: pass
        if p == CAPTURES: break
        p = os.path.dirname(p)


_registered = set()


def give_back_at_exit(path):
    if path not in _registered:
        _registered.add(path)
        atexit.register(give_back, path)
