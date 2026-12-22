#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Combine a call's two mono recordings into one stereo WAV: left = line (what the Apple modem
heard: the Dreamcast, plus the echo of our own signal), right = what SoftV90 sent.
Played normally you hear both modems together; on headphones each one is in its own ear.

    python3 src/hw/combine.py line-rx.wav softv90-tx.wav both.wav
"""
import sys
import wave

import numpy as np


def read_mono(path):
    with wave.open(path, "rb") as w:
        if w.getnchannels() != 1 or w.getsampwidth() != 2:
            raise ValueError(f"{path}: expected 16-bit mono")
        return np.frombuffer(w.readframes(w.getnframes()), "<i2"), w.getframerate()


def combine(rx_path, tx_path, out_path):
    rx, fs = read_mono(rx_path)
    tx, fs2 = read_mono(tx_path)
    if fs != fs2:
        raise ValueError("sample rates differ")
    n = max(len(rx), len(tx))
    st = np.zeros((n, 2), "<i2")
    st[:len(rx), 0] = rx
    st[:len(tx), 1] = tx
    with wave.open(out_path, "wb") as w:
        w.setnchannels(2)
        w.setsampwidth(2)
        w.setframerate(fs)
        w.writeframes(st.tobytes())


if __name__ == "__main__":
    if len(sys.argv) != 4:
        sys.exit(__doc__)
    combine(*sys.argv[1:])
