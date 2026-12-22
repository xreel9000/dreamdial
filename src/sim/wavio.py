# SPDX-License-Identifier: MPL-2.0
"""8 kHz mono 16-bit WAV helpers."""
import wave

import numpy as np

from . import FS


def write(path, x):
    x = np.clip(np.rint(np.asarray(x)), -32768, 32767).astype("<i2")
    with wave.open(str(path), "wb") as w:
        w.setnchannels(1)
        w.setsampwidth(2)
        w.setframerate(FS)
        w.writeframes(x.tobytes())


def read(path):
    with wave.open(str(path), "rb") as w:
        assert w.getnchannels() == 1 and w.getsampwidth() == 2
        assert w.getframerate() == FS, f"expected {FS} Hz, got {w.getframerate()}"
        return np.frombuffer(w.readframes(w.getnframes()), dtype="<i2").astype(np.float64)
