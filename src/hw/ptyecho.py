#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Loopback peer for pppbridge tests: echo every byte read from the pty back to it.
usage: pppbridge.py --peer-cmd 'python3 src/hw/ptyecho.py {tty}'"""
import os, sys, tty

fd = os.open(sys.argv[1], os.O_RDWR | os.O_NOCTTY)
tty.setraw(fd)
try:
    while True:
        b = os.read(fd, 4096)
        if not b:
            break
        os.write(fd, b)
except (OSError, KeyboardInterrupt):
    pass
