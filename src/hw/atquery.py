#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Ask an AT modem what it is and which voice-mode features it supports (read-only queries,
the modem stays on-hook). Run:  sudo python3 src/hw/atquery.py [--tty /dev/ttyACM0] [extra AT cmds...]"""
import argparse, os, select, termios, time, tty

ap = argparse.ArgumentParser()
ap.add_argument("--tty", default="/dev/ttyACM0")
ap.add_argument("extra", nargs="*", help="additional commands to send, e.g. AT+VTR=?")
ARGS = ap.parse_args()

CMDS = ["ATZ", "ATE0V1", "ATI0", "ATI1", "ATI2", "ATI3", "ATI4", "ATI5", "ATI6", "ATI7",
        "AT+GMI", "AT+GMM", "AT+GMR", "AT+FCLASS=?",
        "AT+FCLASS=8",                                    # voice mode for the queries below
        "AT+VSM=?", "AT+VLS=?", "AT+VTR=?", "AT+VTD=?", "AT+VIT=?", "AT+VSD=?",
        "AT+VGT=?", "AT+VGR=?", "AT+VRA=?", "AT+VRN=?", "AT+VEM=?", "AT+VDR=?", "AT+VDT=?",
        "AT+FCLASS=0", "ATZ"] + ARGS.extra


def main():
    fd = os.open(ARGS.tty, os.O_RDWR | os.O_NOCTTY)
    tty.setraw(fd)
    a = termios.tcgetattr(fd); a[4] = a[5] = termios.B115200
    termios.tcsetattr(fd, termios.TCSANOW, a)
    for c in CMDS:
        os.write(fd, (c + "\r").encode())
        buf, end = b"", time.time() + 3
        while time.time() < end and not any(k in buf for k in (b"OK", b"ERROR")):
            r, _, _ = select.select([fd], [], [], 0.1)
            if r: buf += os.read(fd, 4096)
        print(f"{c:14s} -> {' | '.join(buf.decode(errors='replace').split())}")
    os.close(fd)


if __name__ == "__main__":
    main()
