#!/usr/bin/env python3
"""SoftV90 <-> pppd over a pseudo-terminal: the line engine (line.py) answers the Dreamcast, and once
phase 4 reaches DATA, pppd is started on the pty slave. Upstream characters (Dreamcast -> us) are
written to the pty master; whatever pppd writes is queued as downstream async characters. No AT layer:
the pty is a plain 8-bit byte pipe, pppd does the async HDLC framing itself.

  Live (root; Apple modem + Dreamcast on the inducer):
      sudo python3 src/hw/pppbridge.py
  Offline replay of a recorded call (pppd needs root for /dev/ppp):
      sudo python3 src/hw/pppbridge.py --replay recordings/10-dreamcast-clean-connect-36k
  Offline without pppd/root (any command that talks on the tty, {tty} = slave path):
      python3 src/hw/pppbridge.py --replay recordings/10-dreamcast-clean-connect-36k --peer-cmd 'cat {tty}'

In a replay the Dreamcast cannot hear pppd (the recording is fixed), so expect pppd to receive the
Dreamcast's LCP Configure-Requests and answer them (Conf-Req + Conf-Ack queued downstream), and LCP to
never come up. pppd is not given a default route or NAT here; dreampi-linux does that.
"""
import argparse, os, shlex, signal, subprocess, sys, termios, tty

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from line import FS, AppleLine, LineConfig, LineEngine, ReplayLine, dtmf_selftest, log  # noqa: E402

PPP_PROTO = {0xC021: "LCP", 0xC023: "PAP", 0xC223: "CHAP", 0x8021: "IPCP", 0x0021: "IP", 0x80FD: "CCP",
             0x8057: "IPV6CP"}
LCP_CODE = {1: "Conf-Req", 2: "Conf-Ack", 3: "Conf-Nak", 4: "Conf-Rej", 5: "Term-Req", 6: "Term-Ack",
            7: "Code-Rej", 8: "Proto-Rej", 9: "Echo-Req", 10: "Echo-Reply"}


def fcs16_ok(f):
    v = 0xFFFF
    for c in f:
        v ^= c
        for _ in range(8):
            v = (v >> 1) ^ 0x8408 if v & 1 else v >> 1
    return v == 0xF0B8


def describe_frame(f):
    """f = unescaped HDLC frame incl. FCS. Handles address/control and protocol field compression."""
    body = f[:-2]
    if body[:2] == b"\xff\x03":
        body = body[2:]
    if body and body[0] & 1:                             # PFC: one-byte protocol
        proto, body = body[0], body[1:]
    else:
        proto, body = int.from_bytes(body[:2], "big"), body[2:]
    what = PPP_PROTO.get(proto, f"proto 0x{proto:04x}")
    if proto in (0xC021, 0x8021, 0x80FD) and len(body) >= 2:
        what += f" {LCP_CODE.get(body[0], body[0])} id {body[1]}"
    elif proto == 0x0021 and len(body) >= 20:
        what += f" {'.'.join(map(str, body[12:16]))} -> {'.'.join(map(str, body[16:20]))} ({len(body)} B)"
    return what


class HdlcSniffer:
    """Watches one direction of the async PPP byte stream; logs the first frames and counts FCS results."""
    def __init__(self, name, log_frames=20):
        self.name, self.left = name, log_frames
        self.frame, self.esc, self.in_frame = bytearray(), False, False
        self.good = self.bad = self.bytes = 0
        self.kinds = {}

    def feed(self, data):
        self.bytes += len(data)
        for c in data:
            if c == 0x7E:
                if self.in_frame and len(self.frame) >= 4:
                    self._frame(bytes(self.frame))
                self.frame, self.esc, self.in_frame = bytearray(), False, True
            elif self.in_frame:
                if c == 0x7D:
                    self.esc = True
                    continue
                self.frame.append(c ^ 0x20 if self.esc else c)
                self.esc = False
                if len(self.frame) > 4000:
                    self.in_frame = False

    def _frame(self, f):
        if not fcs16_ok(f):
            self.bad += 1
            return
        self.good += 1
        what = describe_frame(f)
        key = what.split(" id ")[0]
        self.kinds[key] = self.kinds.get(key, 0) + 1
        if self.left > 0:
            self.left -= 1
            log(f"  {self.name}: {what}")

    def summary(self):
        kinds = ", ".join(f"{k} x{v}" for k, v in self.kinds.items())
        return f"{self.name}: {self.bytes} bytes, frames ok {self.good} / bad FCS {self.bad}" + (f" ({kinds})" if kinds else "")


class PtyBridge:
    """Owns the pty and the peer process (pppd). Hooked into LineEngine through its callbacks."""
    def __init__(self, peer_argv, max_queue, start_timeout=5.0):
        self.master, self.slave = os.openpty()
        tty.setraw(self.slave)
        a = termios.tcgetattr(self.slave)
        a[4] = a[5] = termios.B115200
        termios.tcsetattr(self.slave, termios.TCSANOW, a)
        os.set_blocking(self.master, False)
        self.path = os.ttyname(self.slave)
        self.peer_argv = [x.replace("{tty}", self.path) for x in peer_argv]
        self.max_queue, self.start_timeout = max_queue, start_timeout
        self.proc, self.pending, self.data_n = None, b"", None
        self.up, self.down = HdlcSniffer("upstream (Dreamcast -> pppd)"), HdlcSniffer("downstream (pppd -> Dreamcast)")

    # The peer is started once the Dreamcast is talking PPP (first good upstream frame), or after
    # start_timeout s of data mode, as DreamPi waits after CONNECT. (The first live calls failed for a
    # different reason: Python stalls underran the playback and shifted the echo; see applemodem --pipe.)
    def _start(self, why):
        log(f"{why}; starting peer on {self.path}: {' '.join(self.peer_argv)}")
        self.proc = subprocess.Popen(self.peer_argv)

    # --- LineEngine callbacks
    def on_data_mode(self, eng):
        self.data_n = eng.n
        if self.start_timeout <= 0:
            self._start("data mode")

    def on_upstream(self, eng, data):
        self.up.feed(data)
        if self.proc is None:
            if self.up.good:
                self._start("first PPP frame from the Dreamcast")
            return                                         # it repeats its Conf-Req; pppd catches the next
        try:
            os.write(self.master, data)
        except BlockingIOError:
            log(f"pty full, dropped {len(data)} upstream bytes")

    def on_block(self, eng):
        if self.data_n is not None and (eng.n - self.data_n) % (5 * FS) == 0 and eng.n > self.data_n:
            u = eng.link.sess.p4().up_info()
            log(f"upstream {u['rate']} bit/s: SNR {u['snr']:.1f} dB, shell errors {u['bad_frames']}, {u['chars']} chars "
                f"(no stop bit {u['framing']}), PPP frames ok {self.up.good} / bad {self.up.bad}; "
                f"downstream {eng.link.down_bytes} B")
        if self.proc is None:
            if self.data_n is not None and eng.n - self.data_n >= self.start_timeout * FS:
                self._start(f"no PPP frame from the Dreamcast after {self.start_timeout:.0f} s")
            return
        if self.proc.poll() is not None:
            eng.stop(f"peer exited ({self.proc.returncode})")
            return
        if len(self.pending) < 4096:
            try:
                self.pending += os.read(self.master, 4096)
            except (BlockingIOError, OSError):
                pass
        room = self.max_queue - eng.link.queued()
        if self.pending and room > 0:
            n = eng.link.write(self.pending[:room])
            self.down.feed(self.pending[:n])
            self.pending = self.pending[n:]

    def close(self):
        if self.proc and self.proc.poll() is None:
            self.proc.send_signal(signal.SIGHUP)          # pppd: modem hangup -> exits
            try: self.proc.wait(timeout=3)
            except subprocess.TimeoutExpired:
                self.proc.terminate()
                try: self.proc.wait(timeout=3)
                except subprocess.TimeoutExpired: self.proc.kill()
        for fd in (self.master, self.slave):
            try: os.close(fd)
            except OSError: pass


def pppd_argv(a):
    argv = ["pppd", "{tty}", "115200", "nodetach", "local", "logfd", "2",
            f"{a.local_ip}:{a.dc_ip}", "noproxyarp", "nodefaultroute", "noccp", "nopersist", "maxfail", "1",
            "lcp-echo-interval", "0", "noipv6"]
    for d in a.dns:
        argv += ["ms-dns", d]
    argv += ["noauth"]
    if a.debug:
        argv += ["debug"]
    return argv + a.pppd_opt


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--replay", help="recording directory (line-rx.wav + softv90-tx.wav) instead of the live line")
    ap.add_argument("--fast", action="store_true", help="replay: run as fast as possible (default: real time)")
    ap.add_argument("--peer-cmd", help="run this instead of pppd ({tty} = pty slave path)")
    ap.add_argument("--local-ip", default="192.168.1.98")
    ap.add_argument("--dc-ip", default="192.168.1.99")
    ap.add_argument("--dns", action="append", default=[], help="ms-dns for the Dreamcast (repeatable)")
    ap.add_argument("--nat", action="store_true",
                    help="live: share this PC's internet with the Dreamcast (temporary NAT rules from "
                         "dreampi-linux, removed on exit); default DNS = DreamPi's servers")
    ap.add_argument("--pppd-opt", action="append", default=[], help="extra pppd option (repeatable)")
    ap.add_argument("--no-debug", dest="debug", action="store_false", help="no pppd debug log")
    ap.add_argument("--max-queue", type=int, default=512,
                    help="downstream bytes allowed in SoftV90's queue (latency: 512 B ~ 0.1 s at 48k)")
    ap.add_argument("--start-timeout", type=float, default=5.0,
                    help="start pppd at the first upstream PPP frame, or after this many s of data mode "
                         "(0 = at once, as the first live call did)")
    ap.add_argument("--secs", type=float, default=600.0, help="max call length after answering")
    ap.add_argument("--wait", type=float, default=180.0, help="live: max seconds to wait for the Dreamcast")
    ap.add_argument("--gain", type=float, default=2.0)
    ap.add_argument("--max-pwr", type=float, default=-6.5)
    ap.add_argument("--down-max", type=int, default=0)
    ap.add_argument("--up-max", type=int, default=14,
                    help="manual upstream ceiling, units of 2400 bit/s (default 14 = 33 600: the line probe "
                         "and the client's symbol rate decide per call)")
    ap.add_argument("--up3429", dest="up3429", action="store_true", default=True, help=argparse.SUPPRESS)
    ap.add_argument("--no-up3429", dest="up3429", action="store_false",
                    help="do not let the client choose 3429 baud upstream")
    ap.add_argument("--no-dial-tone", action="store_true")
    ap.add_argument("--am-arg", action="append", default=[])
    ap.add_argument("--out", default="/tmp/pppbridge", help="prefix for recordings and logs")
    ap.add_argument("--no-record", dest="record", action="store_false")
    a = ap.parse_args()
    hostnet = None
    if a.nat:
        import logging
        sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "dreampi-linux"))
        import dreampi_linux as DL
        logging.basicConfig(level=logging.INFO, format="[nat] %(message)s")
        if not a.dns:
            a.dns = list(DL.DEFAULT_DNS)

    cfg = LineConfig(gain=a.gain, max_pwr=a.max_pwr, down_max=a.down_max, up_max=a.up_max, up3429=a.up3429, wait=a.wait,
                     dial_tone=not a.no_dial_tone, am_args=a.am_arg, out=a.out)
    peer = shlex.split(a.peer_cmd) if a.peer_cmd else pppd_argv(a)
    if peer[0] == "pppd" and os.geteuid() != 0:
        sys.exit("pppd needs root (/dev/ppp): run with sudo, or use --peer-cmd for a dry run")
    if not a.replay:
        if os.geteuid() != 0:
            sys.exit("the live line needs root (USB): run with sudo")
        if not dtmf_selftest():
            sys.exit("DTMF self-test failed")

    if a.replay:
        line = ReplayLine(a.replay, pace=not a.fast)
        if a.down_max == 0 and "10-dreamcast" in a.replay:
            cfg.down_max = 40000                       # recording 10 was made with a 40 000 cap
    else:
        line = AppleLine(cfg, a.secs)
    br = PtyBridge(peer, a.max_queue, a.start_timeout)
    eng = LineEngine(line, cfg, a.secs, on_data_mode=br.on_data_mode, on_upstream=br.on_upstream,
                     on_block=br.on_block, record=a.record and not a.replay)
    signal.signal(signal.SIGINT, lambda *_: eng.stop("interrupted"))
    signal.signal(signal.SIGTERM, lambda *_: eng.stop("terminated"))
    signal.signal(signal.SIGHUP, lambda *_: eng.stop("terminal closed"))
    why = "error"
    try:
        if a.nat and not a.replay:
            hostnet = DL.HostNet(a.dc_ip)
            hostnet.setup()
            log(f"NAT up for {a.dc_ip}, DNS {' '.join(a.dns)}")
        why = eng.run()
    finally:
        br.close()
        if hostnet:
            hostnet.teardown()
            log("NAT rules removed")
        if eng.record:
            eng.save()                    # first: the call recording must survive whatever follows
    log(f"call ended: {why}")
    if eng.link:
        log(f"SoftV90: {eng.link.up_bytes} bytes upstream, {eng.link.down_bytes} bytes queued downstream, "
            f"{eng.link.sess.txq()['sent'] if eng.link.sess.info()['stage'] == 4 else 0} sent")
    log(br.up.summary())
    log(br.down.summary())
    return 0


if __name__ == "__main__":
    sys.exit(main())
