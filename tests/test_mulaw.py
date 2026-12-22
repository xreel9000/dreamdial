# SPDX-License-Identifier: MPL-2.0
import numpy as np

from sim import mulaw


def test_known_values():
    assert mulaw.decode([0xFF])[0] == 0
    assert mulaw.decode([0x80])[0] == 32124
    assert mulaw.decode([0x00])[0] == -32124


def test_all_codes_idempotent():
    levels = mulaw.decode(np.arange(256))
    assert np.array_equal(mulaw.quantize(levels), levels)


def test_error_bound():
    x = np.linspace(-32000, 32000, 20001)
    err = np.abs(mulaw.quantize(x) - x)
    # step size is at most 1024 at the top segment, so error <= 512 (+ rounding)
    assert err.max() <= 513
    small = np.abs(x) < 100
    assert err[small].max() <= 5


def test_level_count():
    assert len(mulaw.LEVELS) == 255
