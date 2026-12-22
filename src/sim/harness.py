# SPDX-License-Identifier: MPL-2.0
"""Deterministic duplex test harness.

An endpoint is any object with `process(rx_block) -> tx_block` (equal-length float arrays).
The same interface is used by the hardware audio backend, so modem code is sim/hw agnostic.
"""
import numpy as np

from .channel import Channel, ChannelConfig


class Result:
    def __init__(self, a_tx, a_rx, b_tx, b_rx):
        self.a_tx, self.a_rx, self.b_tx, self.b_rx = a_tx, a_rx, b_tx, b_rx


def run_duplex(server, client, cfg: ChannelConfig, n_samples, block=80):
    """Run server (A) and client (B) through the channel for n_samples at 8 kHz."""
    ch = Channel(cfg)
    a_rx = np.zeros(block)
    b_rx = np.zeros(block)
    rec = {k: [] for k in ("a_tx", "a_rx", "b_tx", "b_rx")}
    for _ in range(0, n_samples, block):
        a_tx = np.asarray(server.process(a_rx), dtype=np.float64)
        b_tx = np.asarray(client.process(b_rx), dtype=np.float64)
        a_rx, b_rx = ch.process(a_tx, b_tx)
        for k, v in zip(rec, (a_tx, a_rx, b_tx, b_rx)):
            rec[k].append(v)
    return Result(**{k: np.concatenate(v)[:n_samples] for k, v in rec.items()})


class Silence:
    def process(self, rx):
        return np.zeros(len(rx))


class Tone:
    def __init__(self, freq, amp=8000.0, fs=8000):
        self.f, self.amp, self.fs, self.n = freq, amp, fs, 0

    def process(self, rx):
        t = (self.n + np.arange(len(rx))) / self.fs
        self.n += len(rx)
        return self.amp * np.sin(2 * np.pi * self.f * t)
