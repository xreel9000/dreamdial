# SPDX-License-Identifier: MPL-2.0
"""Minimal stand-in for pppd on a tty (no root): answers each LCP Configure-Request with a Configure-Ack
and sends one Configure-Request of its own, logging what it received to argv[2].
Usage: python3 fake_ppp_peer.py <tty> <received.bin>"""
import os, sys, time


def fcs16(data):
    v = 0xFFFF
    for c in data:
        v ^= c
        for _ in range(8):
            v = (v >> 1) ^ 0x8408 if v & 1 else v >> 1
    return v ^ 0xFFFF


def hdlc(payload):
    f = payload + fcs16(payload).to_bytes(2, "little")
    out = bytearray(b"\x7e")
    for c in f:
        if c < 0x20 or c in (0x7E, 0x7D):
            out += bytes((0x7D, c ^ 0x20))
        else:
            out.append(c)
    return bytes(out + b"\x7e")


def main():
    fd = os.open(sys.argv[1], os.O_RDWR | os.O_NOCTTY)
    log = open(sys.argv[2], "wb")
    os.write(fd, hdlc(b"\xff\x03\xc0\x21\x01\x01\x00\x0a\x05\x06\x12\x34\x56\x78"))   # our Conf-Req (magic)
    buf, end = b"", time.time() + 30
    while time.time() < end:
        try:
            d = os.read(fd, 4096)
        except OSError:
            break
        if not d:
            break
        log.write(d); log.flush()
        buf += d
        while buf.count(b"\x7e") >= 2:
            i = buf.index(b"\x7e"); j = buf.index(b"\x7e", i + 1)
            raw, buf = buf[i + 1:j], buf[j:]
            f, esc = bytearray(), False
            for c in raw:
                if c == 0x7D: esc = True; continue
                f.append(c ^ 0x20 if esc else c); esc = False
            if len(f) > 8 and f[:5] == b"\xff\x03\xc0\x21\x01":       # Conf-Req -> Conf-Ack, same body
                os.write(fd, hdlc(b"\xff\x03\xc0\x21\x02" + bytes(f[5:-2])))


if __name__ == "__main__":
    main()
