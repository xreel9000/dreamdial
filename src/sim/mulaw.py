# SPDX-License-Identifier: MPL-2.0
"""G.711 mu-law codec (vectorised). Linear samples are int16-scale."""
import numpy as np

BIAS = 0x84
CLIP = 32635


def decode(codes):
    u = ~np.asarray(codes, dtype=np.uint8)
    sign = (u & 0x80) != 0
    exp = ((u >> 4) & 7).astype(np.int32)
    mant = (u & 0x0F).astype(np.int32)
    mag = (((mant << 3) + BIAS) << exp) - BIAS
    return np.where(sign, -mag, mag).astype(np.float64)


def encode(x):
    x = np.rint(np.asarray(x, dtype=np.float64)).astype(np.int32)
    sign = x < 0
    mag = np.minimum(np.abs(x), CLIP) + BIAS
    _, e = np.frexp(mag.astype(np.float64))  # bit_length of mag
    exp = np.clip(e - 8, 0, 7)
    mant = (mag >> (exp + 3)) & 0x0F
    byte = (sign.astype(np.int32) << 7) | (exp << 4) | mant
    return (~byte & 0xFF).astype(np.uint8)


def quantize(x):
    """Round linear samples to the nearest mu-law level."""
    return decode(encode(x))


# All 255 distinct non-negative/negative output levels, sorted (code 0x7F and 0xFF both = 0).
LEVELS = np.unique(decode(np.arange(256)))
