# SPDX-License-Identifier: MPL-2.0
"""Link metrics: BER, throughput, delay/gain-aligned SNR."""
import numpy as np


def bit_error_rate(tx_bits, rx_bits):
    n = min(len(tx_bits), len(rx_bits))
    if n == 0:
        return 1.0
    return float(np.mean(np.asarray(tx_bits[:n]) != np.asarray(rx_bits[:n])))


def throughput_bps(n_bits, n_samples, fs=8000):
    return n_bits * fs / n_samples


def align(ref, rx, max_delay=200):
    """Find the delay of rx relative to ref (rx[d:] ~ g*ref). Returns (delay, gain)."""
    n = len(ref)
    best = (0, 0.0, -1.0)
    for d in range(max_delay + 1):
        a, b = ref[: n - d], rx[d:n]
        c = np.dot(a, b)
        e = np.sqrt(np.dot(a, a) * np.dot(b, b)) + 1e-12
        if abs(c) / e > best[2]:
            best = (d, c / (np.dot(a, a) + 1e-12), abs(c) / e)
    return best[0], best[1]


def snr_db(ref, rx, max_delay=200):
    """SNR of rx versus a delayed, scaled copy of ref (best least-squares fit)."""
    d, g = align(ref, rx, max_delay)
    n = len(ref) - d
    err = rx[d:d + n] - g * ref[:n]
    return 10 * np.log10(np.sum((g * ref[:n]) ** 2) / (np.sum(err ** 2) + 1e-12))
