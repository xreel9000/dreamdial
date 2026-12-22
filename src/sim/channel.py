# SPDX-License-Identifier: MPL-2.0
"""Duplex telephone channel between a server (A, digital end) and a client (B, analog end).

    A.tx --> [codec] -> loop -> + noise -> B.rx     (downstream, V.90 PCM direction)
    B.tx --> loop -> + noise -> [codec] -> A.rx     (upstream)

Hybrid echo: each end's transmit leaks into its own receive (ERL, short delay).
Everything is stateful and block-processed, so results do not depend on block size.
"""
from dataclasses import dataclass, field
from typing import Optional

import numpy as np
from scipy import signal

from . import FS, mulaw


@dataclass
class EchoConfig:
    erl_db: float = 30.0   # echo return loss
    delay: int = 4         # samples


@dataclass
class PathConfig:
    loss_db: float = 0.0
    noise_dbfs: Optional[float] = None  # rms noise power in dBFS (full-scale sine = -3.01)
    codec: Optional[str] = None         # None (linear 16-bit) or "mulaw"


@dataclass
class ChannelConfig:
    down: PathConfig = field(default_factory=PathConfig)
    up: PathConfig = field(default_factory=PathConfig)
    bandlimit: bool = True              # 300-3400 Hz elliptic bandpass on each direction
    echo_a: Optional[EchoConfig] = None  # leak of A.tx into A.rx
    echo_b: Optional[EchoConfig] = None  # leak of B.tx into B.rx
    dc_offset: float = 0.0
    delay: int = 0                      # bulk one-way propagation delay, samples (each direction)
    seed: int = 0

    # presets -----------------------------------------------------------
    @classmethod
    def ideal(cls):
        return cls(bandlimit=False)

    @classmethod
    def pi_direct(cls):
        """Pi codec straight to the client: linear 16-bit both ways, short loop."""
        return cls(down=PathConfig(1.0, -70.0), up=PathConfig(1.0, -70.0),
                   echo_a=EchoConfig(20.0, 2), echo_b=EchoConfig(20.0, 2))

    @classmethod
    def pstn_good(cls):
        return cls(down=PathConfig(3.0, -65.0, "mulaw"), up=PathConfig(6.0, -62.0, "mulaw"),
                   echo_a=EchoConfig(28.0, 6), echo_b=EchoConfig(25.0, 3))

    @classmethod
    def pstn_poor(cls):
        return cls(down=PathConfig(8.0, -52.0, "mulaw"), up=PathConfig(10.0, -50.0, "mulaw"),
                   echo_a=EchoConfig(18.0, 8), echo_b=EchoConfig(15.0, 3))


def noise_dbfs_for_snr(signal_dbfs, snr_db):
    return signal_dbfs - snr_db


def rms_dbfs(x):
    x = np.asarray(x, dtype=np.float64)
    r = np.sqrt(np.mean(x * x))
    return 20 * np.log10(max(r, 1e-12) / 32768.0)


def _bandpass_sos():
    return signal.ellip(4, 0.5, 40, [300, 3400], btype="bandpass", fs=FS, output="sos")


class _Direction:
    def __init__(self, path: PathConfig, bandlimit: bool):
        self.path = path
        self.sos = _bandpass_sos() if bandlimit else None
        self.zi = np.zeros((self.sos.shape[0], 2)) if bandlimit else None
        self.gain = 10 ** (-path.loss_db / 20)

    def loop(self, x):
        if self.sos is not None:
            x, self.zi = signal.sosfilt(self.sos, x, zi=self.zi)
        return x * self.gain


class _Echo:
    def __init__(self, cfg: EchoConfig):
        self.gain = 10 ** (-cfg.erl_db / 20)
        self.delay = cfg.delay
        self.hist = np.zeros(cfg.delay)

    def process(self, tx):
        buf = np.concatenate([self.hist, tx])
        out = buf[: len(tx)] * self.gain
        self.hist = buf[len(tx):]
        return out


class Channel:
    def __init__(self, cfg: ChannelConfig):
        self.cfg = cfg
        self.rng = np.random.default_rng(cfg.seed)
        self.down = _Direction(cfg.down, cfg.bandlimit)
        self.up = _Direction(cfg.up, cfg.bandlimit)
        self.echo_a = _Echo(cfg.echo_a) if cfg.echo_a else None
        self.echo_b = _Echo(cfg.echo_b) if cfg.echo_b else None
        self.delay_down = _Echo(EchoConfig(0.0, cfg.delay)) if cfg.delay else None
        self.delay_up = _Echo(EchoConfig(0.0, cfg.delay)) if cfg.delay else None

    def _noise(self, path: PathConfig, n):
        if path.noise_dbfs is None:
            return 0.0
        sigma = 32768.0 * 10 ** (path.noise_dbfs / 20)
        return self.rng.normal(0.0, sigma, n)

    @staticmethod
    def _finish(x, codec):
        if codec == "mulaw":
            return mulaw.quantize(x)
        return np.clip(np.rint(x), -32768, 32767)

    def process(self, a_tx, b_tx):
        """One block each way. Returns (a_rx, b_rx)."""
        a_tx = np.asarray(a_tx, dtype=np.float64)
        b_tx = np.asarray(b_tx, dtype=np.float64)
        n = len(a_tx)
        assert len(b_tx) == n

        # downstream: A codec -> loop -> noise + B hybrid echo
        a_sent = mulaw.quantize(a_tx) if self.cfg.down.codec == "mulaw" else a_tx
        if self.delay_down:
            a_sent = self.delay_down.process(a_sent)
        b_rx = self.down.loop(a_sent) + self._noise(self.cfg.down, n)
        if self.echo_b:
            b_rx = b_rx + self.echo_b.process(b_tx)

        # upstream: B loop -> noise -> A codec, + A hybrid echo
        b_sent = self.delay_up.process(b_tx) if self.delay_up else b_tx
        a_rx = self.up.loop(b_sent) + self._noise(self.cfg.up, n)
        if self.echo_a:
            a_rx = a_rx + self.echo_a.process(a_tx)

        a_rx = self._finish(a_rx + self.cfg.dc_offset, self.cfg.up.codec)
        b_rx = self._finish(b_rx + self.cfg.dc_offset, None)
        return a_rx, b_rx
