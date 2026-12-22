# SPDX-License-Identifier: MPL-2.0
"""Spectrogram / PSD / constellation plots (headless). CLI: python -m sim.plots spec in.wav out.png"""
import sys

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt
import numpy as np

from . import FS, wavio


def spectrogram(x, path, nfft=256):
    fig, ax = plt.subplots(figsize=(10, 4))
    ax.specgram(x, NFFT=nfft, Fs=FS, noverlap=nfft * 3 // 4, cmap="magma")
    ax.set_xlabel("time (s)")
    ax.set_ylabel("Hz")
    fig.savefig(path, dpi=120, bbox_inches="tight")
    plt.close(fig)


def psd(x, path, nfft=512):
    fig, ax = plt.subplots(figsize=(8, 4))
    ax.psd(x, NFFT=nfft, Fs=FS)
    fig.savefig(path, dpi=120, bbox_inches="tight")
    plt.close(fig)


def constellation(points, path, lim=None):
    p = np.asarray(points)
    fig, ax = plt.subplots(figsize=(5, 5))
    ax.plot(p.real, p.imag, ".", ms=2)
    ax.set_aspect("equal")
    ax.grid(True, alpha=0.3)
    if lim:
        ax.set_xlim(-lim, lim)
        ax.set_ylim(-lim, lim)
    fig.savefig(path, dpi=120, bbox_inches="tight")
    plt.close(fig)


if __name__ == "__main__":
    kind, src, dst = sys.argv[1:4]
    {"spec": spectrogram, "psd": psd}[kind](wavio.read(src), dst)
