#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""SIP ATA line: a minimal SIP server + RTP G.711u endpoint, so any SIP ATA (configured by
ataprov.py, or by hand) can be the line interface instead of the inducer + Apple modem.

Standard parts only (works with any SIP ATA): SIP over UDP (RFC 3261, the subset one call needs:
REGISTER, OPTIONS, INVITE / re-INVITE, ACK, CANCEL, BYE, plus our own BYE), SDP offer/answer with
PCMU (payload 0) only, RTP (RFC 3550). No transcoding and no audio processing: µ-law bytes in and out.

Timing: the ATA's 8 kHz clock is the master. read() hands out what the ATA sent (lost packets are
filled with silence so the timeline stays locked); write() packs our samples into 20 ms packets as
soon as there are enough. The engine reads one block and writes one block, so our send rate follows
the ATA's clock automatically.

Test without a modem (touch-tone phone on the ATA's Phone 1):
    python3 src/hw/sipline.py --test        # answer, play a tone, record what the phone sends
"""
import argparse, os, random, re, select, socket, sys, threading, time
from collections import Counter

import numpy as np

HW = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HW)
sys.path.insert(0, os.path.dirname(HW))
from sim import mulaw  # noqa: E402

FS = 8000
BLOCK = 80
PCMU = 0
CN = 13
SILENCE = 0xFF                          # µ-law code for 0


def log(msg):
    print(f"[{time.strftime('%H:%M:%S')}] {msg}", flush=True)


def local_ip_towards(host):
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        s.connect((host, 9)); return s.getsockname()[0]
    finally:
        s.close()


# ----------------------------------------------------------------------------- SIP message helpers
COMPACT = {"v": "via", "f": "from", "t": "to", "i": "call-id", "m": "contact", "l": "content-length",
           "c": "content-type", "k": "supported"}


class Msg:
    """a parsed SIP request or response; headers kept in order, names lower-case, repeats allowed"""
    def __init__(self, raw: bytes):
        head, _, body = raw.partition(b"\r\n\r\n")
        lines = head.decode("utf-8", "replace").split("\r\n")
        self.first = lines[0]
        self.headers = []
        for ln in lines[1:]:
            if ln[:1] in (" ", "\t") and self.headers:          # folded header line
                n, v = self.headers[-1]; self.headers[-1] = (n, v + " " + ln.strip()); continue
            n, _, v = ln.partition(":")
            n = n.strip().lower()
            self.headers.append((COMPACT.get(n, n), v.strip()))
        self.body = body.decode("utf-8", "replace")
        p = self.first.split(" ", 2)
        self.is_request = not p[0].startswith("SIP/")
        self.method = p[0] if self.is_request else None
        self.uri = p[1] if self.is_request else None
        self.code = int(p[1]) if not self.is_request else None

    def get(self, name, default=""):
        for n, v in self.headers:
            if n == name: return v
        return default

    def all(self, name):
        return [v for n, v in self.headers if n == name]

    @property
    def call_id(self): return self.get("call-id")

    @property
    def cseq(self):
        n, _, m = self.get("cseq").partition(" ")
        return int(n or 0), m.strip()


def tag_of(hdr):
    m = re.search(r";\s*tag=([^;>\s]+)", hdr)
    return m.group(1) if m else None


def uri_of(hdr):
    m = re.search(r"<([^>]+)>", hdr)
    return (m.group(1) if m else hdr.split(";")[0]).strip()


def user_of(uri):
    m = re.match(r"sips?:([^@;>]+)@", uri)
    return m.group(1) if m else ""


def parse_sdp(body):
    """-> (ip, port, [payload types]) of the first audio stream, or None"""
    ip, port, pts = None, None, []
    for ln in body.splitlines():
        if ln.startswith("c=IN IP4 ") and port is None:          # session-level, or before the m= line
            ip = ln.split()[2]
        elif ln.startswith("m=audio ") and port is None:
            f = ln.split()
            port, pts = int(f[1]), [int(x) for x in f[3:] if x.isdigit()]
        elif ln.startswith("c=IN IP4 ") and port is not None:
            ip = ln.split()[2]                                    # media-level overrides
    return (ip, port, pts) if port is not None else None


# ----------------------------------------------------------------------------- RTP
class Rtp:
    """one RTP stream, PCMU only. Receive thread fills rx; send() packs whole packets."""
    def __init__(self, bind_ip, port, ptime_ms=20):
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.sock.bind((bind_ip, port))
        self.port = port
        self.spp = FS * ptime_ms // 1000                         # samples per packet
        self.remote = None
        self.lock = threading.Condition()
        self.rx = bytearray()
        self.tx = bytearray()
        self.seq, self.ts, self.ssrc = random.randrange(65536), random.randrange(2**32), random.randrange(2**32)
        self.first_tx = True
        self.closed = False
        # receive statistics (also tell whether the ATA is configured right)
        self.st = Counter()
        self.pt = Counter()
        self.sizes = Counter()
        self.last_seq = self.last_ts = None
        self.jitter = 0.0                                        # RFC 3550 interarrival jitter, samples
        self.max_jitter = 0.0
        self.last_transit = None
        self.gap_max_ms = 0.0
        self.last_arrival = None
        # arrival hiccups, logged with their place in the received stream (= sample time in call-rx.wav /
        # line-rx.wav, which start where the softmodem's reads start) to line them up with line events
        self.appended = self.dropped = 0                         # samples queued / flushed so far
        self.gaps, self.jit_armed, self.events_logged = 0, True, 0
        self.t_first = None
        threading.Thread(target=self._rx_loop, daemon=True).start()

    def _rx_loop(self):
        while not self.closed:
            r, _, _ = select.select([self.sock], [], [], 0.2)
            if not r: continue
            try:
                pkt, addr = self.sock.recvfrom(2048)
            except OSError:
                return
            self._packet(pkt, addr)

    def _packet(self, pkt, addr):
        now = time.monotonic()
        if len(pkt) < 12 or pkt[0] >> 6 != 2:
            self.st["bad"] += 1; return
        cc, ext, pt = pkt[0] & 0x0F, pkt[0] & 0x10, pkt[1] & 0x7F
        seq = int.from_bytes(pkt[2:4], "big"); ts = int.from_bytes(pkt[4:8], "big")
        off = 12 + 4 * cc
        if ext and len(pkt) >= off + 4:
            off += 4 + 4 * int.from_bytes(pkt[off + 2:off + 4], "big")
        payload = pkt[off:]
        if pkt[0] & 0x20 and payload:                            # padding
            payload = payload[:-payload[-1]]
        self.pt[pt] += 1
        if self.remote is None:
            self.remote = addr
        if self.t_first is None:
            self.t_first = now
        if self.last_arrival is not None:
            gap = (now - self.last_arrival) * 1000
            self.gap_max_ms = max(self.gap_max_ms, gap)
            if gap > self.GAP_LOG_MS:
                self.gaps += 1
                self._event(f"RTP arrival gap {gap:.0f} ms (seq {int.from_bytes(pkt[2:4], 'big')})")
        self.last_arrival = now
        if pt != PCMU:
            return                                               # CN (silence suppression on?) or events
        self.st["pkts"] += 1
        self.sizes[len(payload)] += 1
        fill = 0
        if self.last_seq is not None:
            d = (seq - self.last_seq) & 0xFFFF
            if d == 0 or d > 0x8000:
                self.st["late"] += 1; return                    # duplicate / out of order: drop
            if d > 1:
                self.st["lost"] += d - 1
                fill = min((ts - self.last_ts - len(payload)) & 0xFFFFFFFF, FS // 5)   # keep the timeline, max 200 ms
        transit = now * FS - ts
        if self.last_transit is not None:
            dd = abs(transit - self.last_transit)
            dd = min(dd, 2**31)                                  # timestamp wrap: ignore
            self.jitter += (dd - self.jitter) / 16
            self.max_jitter = max(self.max_jitter, self.jitter)
            if self.jit_armed and self.jitter > self.JIT_LOG_MS * 8:
                self.jit_armed = False
                self._event(f"RTP jitter up to {self.jitter / 8:.1f} ms")
            elif self.jitter < self.JIT_LOG_MS * 4:
                self.jit_armed = True
        self.last_transit, self.last_seq, self.last_ts = transit, seq, ts
        with self.lock:
            if fill: self.rx += bytes([SILENCE]) * fill
            self.rx += payload
            self.appended += fill + len(payload)
            self.lock.notify_all()

    GAP_LOG_MS = 40.0                    # 2 packets: a single late packet is normal
    JIT_LOG_MS = 3.0                     # logged on the way up, re-armed below half of it
    MAX_EVENTS = 40

    def _event(self, what):
        """log an arrival hiccup with its place in the received stream (skips the pre-answer backlog)"""
        self.events_logged += 1
        if self.events_logged > self.MAX_EVENTS:
            if self.events_logged == self.MAX_EVENTS + 1: log("RTP: further arrival hiccups not logged (see the summary)")
            return
        with self.lock:
            pos = self.appended - self.dropped
        log(f"{what} at rx stream {pos / FS:.2f} s")

    def read_ulaw(self, n, timeout=1.0):
        """n µ-law bytes, or None if nothing came for `timeout` s (or closed)"""
        end = time.monotonic() + timeout
        with self.lock:
            while len(self.rx) < n:
                left = end - time.monotonic()
                if self.closed or left <= 0: return None
                self.lock.wait(left)
            out = bytes(self.rx[:n]); del self.rx[:n]
            return out

    def backlog(self):
        """received samples not read yet (each one is delay added to the call)"""
        with self.lock:
            return len(self.rx)

    def flush(self):
        """drop what is waiting in rx -> samples dropped"""
        with self.lock:
            n = len(self.rx); del self.rx[:]
            self.dropped += n
            return n

    def write_ulaw(self, data):
        self.tx += data
        while len(self.tx) >= self.spp and self.remote:
            payload = bytes(self.tx[:self.spp]); del self.tx[:self.spp]
            hdr = bytes([0x80, (0x80 if self.first_tx else 0) | PCMU]) + self.seq.to_bytes(2, "big") \
                + self.ts.to_bytes(4, "big") + self.ssrc.to_bytes(4, "big")
            try:
                self.sock.sendto(hdr + payload, self.remote)
            except OSError as e:
                self.st["tx_err"] += 1
                if self.st["tx_err"] == 1: log(f"RTP send error: {e}")
            self.first_tx = False
            self.seq = (self.seq + 1) & 0xFFFF
            self.ts = (self.ts + self.spp) & 0xFFFFFFFF
            self.st["tx"] += 1

    def report(self):
        secs = (self.last_arrival - self.t_first) if self.t_first and self.last_arrival else 0
        s = (f"RTP rx {self.st['pkts']} pkts in {secs:.1f} s, lost {self.st['lost']}, late {self.st['late']}, "
             f"jitter {self.jitter / 8:.2f} ms (max {self.max_jitter / 8:.2f}), longest gap {self.gap_max_ms:.0f} ms "
             f"({self.gaps} over {self.GAP_LOG_MS:.0f} ms), "
             f"sizes {dict(self.sizes)}, payload types {dict(self.pt)}; tx {self.st['tx']} pkts")
        warn = []
        if self.pt.get(CN): warn.append("comfort-noise packets seen: silence suppression is ON in the ATA")
        other = set(self.pt) - {PCMU, CN}
        if other: warn.append(f"non-PCMU payload types {sorted(other)} (DTMF events / wrong codec?)")
        if self.sizes and set(self.sizes) != {self.spp}:
            warn.append(f"packet sizes {sorted(self.sizes)} bytes, expected {self.spp} (ATA ptime not 20 ms?)")
        return s, warn

    def close(self):
        self.closed = True
        with self.lock: self.lock.notify_all()
        try: self.sock.close()
        except OSError: pass


# ----------------------------------------------------------------------------- SIP server (one call)
class SipServer:
    """Answers one call at a time. Events: on_call(number, call) when a call is answered,
    on_end(reason) when it ends. call.rtp is the media stream."""
    T1 = 0.5

    def __init__(self, ip="0.0.0.0", port=5060, rtp_port=40000, me=None, on_call=None, on_end=None):
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.sock.bind((ip, port))
        self.port, self.rtp_port, self.me = port, rtp_port, me
        self.on_call, self.on_end = on_call, on_end
        self.call = None                 # dict for the current dialog
        self.lock = threading.Lock()
        self.closed = False
        self.sdp_ver = 1
        threading.Thread(target=self._loop, daemon=True).start()
        threading.Thread(target=self._retransmit, daemon=True).start()

    # --- plumbing
    def _send(self, text, addr):
        try:
            self.sock.sendto(text.encode(), addr)
        except OSError as e:
            log(f"SIP send to {addr} failed: {e}")

    def _loop(self):
        while not self.closed:
            r, _, _ = select.select([self.sock], [], [], 0.2)
            if not r: continue
            try:
                raw, addr = self.sock.recvfrom(65535)
            except OSError:
                return
            if raw.strip() == b"":
                continue                                         # keep-alive CRLF
            try:
                m = Msg(raw)
            except Exception as e:                               # noqa: BLE001 - never let one bad packet kill the server
                log(f"unparseable SIP from {addr}: {e}"); continue
            try:
                self._handle(m, addr)
            except Exception as e:                               # noqa: BLE001
                log(f"error handling {m.first!r}: {e!r}")

    def _my_ip(self, addr):
        return self.me or local_ip_towards(addr[0])

    def _response(self, req, code, reason, addr, to_tag=None, extra=(), body="", ctype="application/sdp"):
        h = [f"SIP/2.0 {code} {reason}"]
        h += [f"Via: {v}" for v in req.all("via")]
        h.append(f"From: {req.get('from')}")
        to = req.get("to")
        if to_tag and not tag_of(to): to += f";tag={to_tag}"
        h.append(f"To: {to}")
        h.append(f"Call-ID: {req.call_id}")
        h.append(f"CSeq: {req.get('cseq')}")
        h.append(f"Contact: <sip:dreampi@{self._my_ip(addr)}:{self.port}>")
        h.append("User-Agent: DreamPi softmodem")
        h += list(extra)
        if body: h.append(f"Content-Type: {ctype}")
        h.append(f"Content-Length: {len(body.encode())}")
        return "\r\n".join(h) + "\r\n\r\n" + body

    def _sdp(self, addr):
        ip = self._my_ip(addr)
        self.sdp_ver += 1
        return (f"v=0\r\no=dreampi 1 {self.sdp_ver} IN IP4 {ip}\r\ns=DreamPi\r\nc=IN IP4 {ip}\r\nt=0 0\r\n"
                f"m=audio {self.rtp_port} RTP/AVP 0\r\na=rtpmap:0 PCMU/8000\r\na=ptime:20\r\na=sendrecv\r\n")

    # --- requests from the ATA
    def _handle(self, m, addr):
        if not m.is_request:
            if self.call and m.call_id == self.call["id"] and m.cseq[1] == "BYE":
                log(f"ATA answered our BYE: {m.code}")
            return
        meth = m.method
        if meth == "REGISTER":
            exp = m.get("expires", "3600")
            self._send(self._response(m, 200, "OK", addr, to_tag="reg",
                                      extra=[f"Contact: {m.get('contact')}", f"Expires: {exp}"]), addr)
            log(f"REGISTER from {addr[0]} ({uri_of(m.get('to'))}) accepted")
        elif meth == "OPTIONS":
            self._send(self._response(m, 200, "OK", addr, to_tag="opt",
                                      extra=["Allow: INVITE, ACK, CANCEL, BYE, OPTIONS, REGISTER"]), addr)
        elif meth == "INVITE":
            self._invite(m, addr)
        elif meth == "ACK":
            with self.lock:
                if self.call and m.call_id == self.call["id"]:
                    if self.call["ok_pending"]:
                        self.call["ok_pending"] = None
                        if not self.call["acked"]:
                            self.call["acked"] = True
                            log("call established (ACK)")
        elif meth == "CANCEL":
            self._send(self._response(m, 200, "OK", addr), addr)
            with self.lock:
                c = self.call
                if c and m.call_id == c["id"] and not c["acked"]:
                    self._send(self._response(c["invite"], 487, "Request Terminated", addr, to_tag=c["tag"]), addr)
                    self._end_locked("caller cancelled")
        elif meth == "BYE":
            self._send(self._response(m, 200, "OK", addr), addr)
            with self.lock:
                if self.call and m.call_id == self.call["id"]:
                    self._end_locked("caller hung up")
        else:
            self._send(self._response(m, 501, "Not Implemented", addr), addr)

    def _invite(self, m, addr):
        sdp = parse_sdp(m.body)
        with self.lock:
            c = self.call
            if c and m.call_id == c["id"]:                       # retransmission or re-INVITE
                if tag_of(m.get("to")) is None:                  # retransmitted initial INVITE: resend our answer
                    if c["ok_pending"]: self._send(c["ok_pending"][0], addr)
                    return
                if not sdp or PCMU not in sdp[2]:
                    log(f"re-INVITE without PCMU ({sdp and sdp[2]}): refused (fax/T.38 switch?)")
                    self._send(self._response(m, 488, "Not Acceptable Here", addr), addr); return
                c["rtp"].remote = (sdp[0], sdp[1])
                ok = self._response(m, 200, "OK", addr, body=self._sdp(addr))
                c["ok_pending"] = [ok, addr, time.monotonic(), self.T1]
                self._send(ok, addr)
                log(f"re-INVITE accepted, media {sdp[0]}:{sdp[1]} (offer {sdp[2]})")
                return
            if c:
                self._send(self._response(m, 486, "Busy Here", addr, to_tag="busy"), addr)
                log("second call while busy: 486"); return
            if not sdp or PCMU not in sdp[2]:
                self._send(self._response(m, 488, "Not Acceptable Here", addr, to_tag="nocodec"), addr)
                log(f"INVITE without PCMU in the offer ({sdp and sdp[2]}): 488. Set the ATA to G711u."); return
            number = user_of(m.uri) or user_of(uri_of(m.get("to")))
            self._send(self._response(m, 100, "Trying", addr), addr)
            rtp = Rtp("0.0.0.0", self.rtp_port)
            rtp.remote = (sdp[0], sdp[1])
            tag = f"{random.randrange(16**8):08x}"
            ok = self._response(m, 200, "OK", addr, to_tag=tag, body=self._sdp(addr))
            self.call = dict(id=m.call_id, invite=m, addr=addr, tag=tag, rtp=rtp, acked=False,
                             ok_pending=[ok, addr, time.monotonic(), self.T1], number=number,
                             cseq=random.randrange(1, 1000), ended=None)
            self._send(ok, addr)
            log(f"INVITE from {addr[0]}: number {number!r}, ATA media {sdp[0]}:{sdp[1]}, offer {sdp[2]} -> answered")
        if self.on_call:
            threading.Thread(target=self.on_call, args=(number, self.call), daemon=True).start()

    def _retransmit(self):
        """resend a 200 OK until its ACK arrives (RFC 3261 13.3.1.4: T1 doubling to T2 = 4 s, 64*T1 total)"""
        while not self.closed:
            time.sleep(0.1)
            with self.lock:
                c = self.call
                p = c and c["ok_pending"]
                if not p: continue
                text, addr, t0, due = p[:4]
                iv = p[4] if len(p) > 4 else self.T1
                age = time.monotonic() - t0
                if age > 64 * self.T1:
                    c["ok_pending"] = None
                    if not c["acked"]: self._end_locked("no ACK from the ATA")
                    continue
                if age >= due:                                   # p = [text, addr, t0, next due (s), interval]
                    self._send(text, addr)
                    iv = min(2 * iv, 4.0)
                    p[3:] = [due + iv, iv]

    # --- ending
    def _end_locked(self, why):
        c = self.call
        if not c or c["ended"]: return
        c["ended"] = why
        c["rtp"].closed = True
        with c["rtp"].lock: c["rtp"].lock.notify_all()
        self.call = None
        log(f"call ended: {why}")
        if self.on_end:
            threading.Thread(target=self.on_end, args=(why, c), daemon=True).start()

    def hang_up(self, why="we hung up"):
        """send BYE to the ATA (the phone hears the line go dead / busy)"""
        with self.lock:
            c = self.call
            if not c: return
            inv, addr = c["invite"], c["addr"]
            c["cseq"] += 1
            target = uri_of(inv.get("contact")) or inv.uri
            ip = self._my_ip(addr)
            to_hdr = inv.get("to")
            if not tag_of(to_hdr): to_hdr += f";tag={c['tag']}"
            bye = "\r\n".join([
                f"BYE {target} SIP/2.0",
                f"Via: SIP/2.0/UDP {ip}:{self.port};branch=z9hG4bK{random.randrange(16**10):010x};rport",
                "Max-Forwards: 70",
                f"From: {to_hdr}",
                f"To: {inv.get('from')}",
                f"Call-ID: {c['id']}",
                f"CSeq: {c['cseq']} BYE",
                "User-Agent: DreamPi softmodem",
                "Content-Length: 0"]) + "\r\n\r\n"
            self._send(bye, addr)
            self._end_locked(why)

    def close(self):
        self.hang_up("server stopping")
        self.closed = True
        try: self.sock.close()
        except OSError: pass


# ----------------------------------------------------------------------------- line source for LineEngine
class SipLine:
    """Line source like AppleLine: read() -> (rx block float64, None), write(tx block).
    The ATA did the dial tone and digit collection; the call is already answered at the SIP level,
    so the softmodem may start (see _SipAnswer)."""
    realtime = True
    rt = None

    def __init__(self, call, server, answer_delay=2.0):
        self.call, self.server, self.rtp = call, server, call["rtp"]
        self.number = call["number"]
        self._started = False
        self.answer = _SipAnswer(self, answer_delay)

    MAX_BACKLOG = 2 * BLOCK                  # samples queued before the answer that we still keep

    def drop_backlog(self, why):
        """Before the softmodem answers the line carries nothing we need. Audio left queued here (we
        were busy for a moment) would be delay for the whole call - and worse, catching up would send
        the ATA a burst that its jitter buffer keeps (2026-12-05: a 1 s stall gave a 965 ms echo)."""
        n = self.rtp.backlog()
        if n > self.MAX_BACKLOG:
            self.rtp.flush()
            log(f"dropped {n / FS * 1000:.0f} ms of queued ATA audio ({why}) so it adds no delay")

    def read(self):
        if not self._started:
            self._started = True
            self.drop_backlog("before the first block")
        b = self.rtp.read_ulaw(BLOCK, timeout=2.0)
        return None if b is None else (mulaw.decode(np.frombuffer(b, np.uint8)), None)

    noise_rms = 0.0                          # experiment (--add-noise): white noise added before the mu-law encode
    _nacc = None

    def write(self, tx):
        if self.noise_rms > 0:
            if self._nacc is None: self._nacc = [np.random.default_rng(), 0.0, 0.0, 0]
            rng = self._nacc[0]
            c = mulaw.encode(tx + rng.normal(0.0, self.noise_rms, len(tx)))
            err = mulaw.decode(c).astype(float) - tx
            self._nacc[1] += float(np.sum(err ** 2)); self._nacc[2] += float(np.sum(np.asarray(tx, float) ** 2)); self._nacc[3] += len(tx)
            self.rtp.write_ulaw(c.tobytes()); return
        self.rtp.write_ulaw(mulaw.encode(tx).tobytes())

    def close(self):
        if self._nacc and self._nacc[3]:
            _, e2, s2, n = self._nacc
            log(f"added noise: asked {20*np.log10(self.noise_rms/32124):.1f} dBFS, effective after mu-law "
                f"{10*np.log10(e2/n/32124**2):.1f} dBFS, our signal {10*np.log10(s2/n/32124**2):.1f} dBFS "
                f"-> signal/noise {10*np.log10(s2/e2):.1f} dB (whole call)")
        self.server.hang_up("call over")
        s, warn = self.rtp.report()
        log(s)
        for w in warn: log("WARNING: " + w)
        self.rtp.close()


class _SipAnswer:
    """same interface as DreamcastAnswer: silence for answer_delay s after the SIP answer, then the
    softmodem starts (ANSam). Hang-up = BYE from the ATA."""
    def __init__(self, line, delay):
        self.line, self.delay, self.state = line, delay, "answered"

    def poll(self, n): pass
    def tx(self, rx, n): return np.zeros(BLOCK)

    def ready(self, n):
        if self.state != "answer" and n >= self.delay * FS:
            self.state = "answer"
            self.line.drop_backlog("at the answer")
            log(f"answering: ATA audio queued on our side {self.line.rtp.backlog() / FS * 1000:.0f} ms")
        return self.state == "answer"

    def hung_up(self):
        return bool(self.line.call["ended"])

    @property
    def hangup_why(self):
        # "Dreamcast hung up" is the shared wording for a normal end (the GUI keys on it, like the
        # Apple-modem path); anything else the ATA reports is a real problem and is shown as one.
        why = self.line.call["ended"]
        if why in ("caller hung up", "caller cancelled"):
            return f"Dreamcast hung up (ATA: {why})"
        return f"ATA ended the call ({why})"


# ----------------------------------------------------------------------------- test mode
def test_mode(a):
    sys.path.insert(0, HW)
    from captures import run_dir
    from sim import wavio
    done = threading.Event()

    def on_call(number, call):
        out = run_dir("sipline", "test")
        log(f"answering number {number!r}: playing 2 s tone / 1 s silence; speak or press keys. Hang up to end.")
        rtp, rx_all = call["rtp"], []
        t = np.arange(FS * 3) / FS
        amp = 32767 * 0.6134 * 10 ** (a.level / 20)               # same dBm0 scale as line.dial_tone
        pattern = np.where(t < 2.0, amp * np.sin(2 * np.pi * a.freq * t), 0.0)
        pos = 0
        while True:
            b = rtp.read_ulaw(BLOCK, timeout=2.0)
            if b is None: break
            rx_all.append(mulaw.decode(np.frombuffer(b, np.uint8)))
            i = (pos + np.arange(BLOCK)) % len(pattern); pos = (pos + BLOCK) % len(pattern)
            rtp.write_ulaw(mulaw.encode(pattern[i]).tobytes())
            if a.secs and len(rx_all) * BLOCK >= a.secs * FS:
                server.hang_up("test time over"); break
        rx = np.concatenate(rx_all) if rx_all else np.zeros(0)
        wavio.write(os.path.join(out, "rx.wav"), rx)
        s, warn = rtp.report()
        log(s)
        for w in warn: log("WARNING: " + w)
        if len(rx):
            log(f"received {len(rx) / FS:.1f} s of audio, peak {np.max(np.abs(rx)):.0f}, saved {out}/rx.wav")
        rtp.close()
        if not a.forever: done.set()

    server = SipServer(port=a.sip_port, rtp_port=a.rtp_port, on_call=on_call)
    log(f"SIP server listening on UDP {a.sip_port} (RTP {a.rtp_port}). Pick up the phone on the ATA and dial any number.")
    try:
        while not done.wait(0.5): pass
    except KeyboardInterrupt:
        pass
    server.close()


if __name__ == "__main__":
    ap = argparse.ArgumentParser()
    ap.add_argument("--test", action="store_true", help="answer one call with a test tone and record it")
    ap.add_argument("--forever", action="store_true", help="with --test: keep answering calls")
    ap.add_argument("--secs", type=float, default=0, help="with --test: hang up after this many seconds")
    ap.add_argument("--freq", type=float, default=1004.0)
    ap.add_argument("--level", type=float, default=-13.0, help="tone level, dBm0")
    ap.add_argument("--sip-port", type=int, default=5060)
    ap.add_argument("--rtp-port", type=int, default=40000)
    a = ap.parse_args()
    if a.test:
        test_mode(a)
    else:
        ap.print_help()
