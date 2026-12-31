#!/usr/bin/env python3
"""Security behavior harness for rsd against the real daemon.

Runs inside the private user/mount/net namespace set up by test-rsd.sh, so
every port, /dev/shm and /run is ours. create_rings supplies the video and
audio rings; each leg starts its own rsd with the config it needs.
"""
import os
import re
import select
import signal
import socket
import ssl
import subprocess
import sys
import time

OUT = os.environ.get("RSD_OUT", "asan-out")
WORK = os.environ.get("RSD_TEST_WORK", "/tmp/rsd-test")
PORT = 15554

PASS = 0
FAILED = []
LOGS = []
SHARED = [None]  # the create_rings every leg but the last shares


def check(name, ok, detail=""):
    global PASS
    if ok:
        PASS += 1
        print("  ok   " + name)
    else:
        FAILED.append(name)
        print("  FAIL " + name + (" -- " + detail if detail else ""))


class Lab:
    """One rsd instance with its own config, on top of the shared rings."""

    def __init__(self, name, rtsp_extra="", wait=True, level="debug"):
        self.name = name
        self.conf = os.path.join(WORK, name + ".conf")
        self.log = os.path.join(WORK, name + ".log")
        self.asan = os.path.join(WORK, name + ".asan")
        LOGS.append(self.log)
        with open(self.conf, "w") as f:
            f.write("[rtsp]\nport = %d\n%s\n[log]\nlevel = %s\n" % (PORT, rtsp_extra, level))
        env = dict(os.environ,
                   ASAN_OPTIONS="abort_on_error=0:detect_leaks=1:log_path=" + self.asan,
                   TSAN_OPTIONS="log_path=" + self.asan,
                   UBSAN_OPTIONS="print_stacktrace=1")
        self.rsd = subprocess.Popen([os.path.join(OUT, "rsd"), "-c", self.conf, "-f"] + (["-d"] if level == "debug" else []),
                                    stdout=open(self.log, "w"), stderr=subprocess.STDOUT, env=env)
        if not wait:
            return
        for _ in range(100):
            try:
                socket.create_connection(("127.0.0.1", PORT), timeout=0.2).close()
                break
            except OSError:
                time.sleep(0.1)
        time.sleep(0.5)

    def alive(self):
        return self.rsd.poll() is None

    def log_text(self):
        with open(self.log, errors="replace") as f:
            return f.read()

    def finish(self):
        """Stop rsd; the sanitizers and a clean exit are checks of every leg."""
        alive = self.alive()
        clean = True
        if alive:
            self.rsd.send_signal(signal.SIGTERM)
            try:
                self.rsd.wait(10)
            except subprocess.TimeoutExpired:
                clean = False
                self.rsd.kill()
                self.rsd.wait()
        reports = [f for f in os.listdir(WORK) if f.startswith(self.name + ".asan")]
        check(self.name + ": rsd alive at the end", alive)
        check(self.name + ": rsd exits on SIGTERM", clean)
        check(self.name + ": no sanitizer report", not reports,
              ", ".join(reports))
        for f in reports:  # WORK is removed at the end of the suite
            with open(os.path.join(WORK, f), errors="replace") as r:
                print("--- " + f + "\n" + r.read())


class Rtsp:
    def __init__(self, rcvbuf=None, timeout=3):
        self.s = socket.socket()
        if rcvbuf:
            self.s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, rcvbuf)
        self.s.settimeout(timeout)
        self.s.connect(("127.0.0.1", PORT))
        self.cseq = 0
        self.buf = b""

    def close(self):
        self.s.close()

    def send(self, method, uri, extra=""):
        self.cseq += 1
        if not uri.startswith("rtsp://") and uri != "*":
            uri = "rtsp://127.0.0.1:%d%s" % (PORT, uri)
        self.s.sendall(("%s %s RTSP/1.0\r\nCSeq: %d\r\n%s\r\n" %
                        (method, uri, self.cseq, extra)).encode())

    def reply(self, timeout=3):
        """Next RTSP response, skipping interleaved frames (kept in self.skipped). None on
        timeout or close."""
        self.skipped = b""
        end = time.time() + timeout
        while time.time() < end:
            while len(self.buf) >= 4 and self.buf[:1] == b"$":
                n = 4 + int.from_bytes(self.buf[2:4], "big")
                if len(self.buf) < n:
                    break
                self.skipped += self.buf[:n]
                self.buf = self.buf[n:]
            if self.buf[:5] == b"RTSP/" and b"\r\n\r\n" in self.buf:
                head, _, rest = self.buf.partition(b"\r\n\r\n")
                m = re.search(rb"Content-Length: (\d+)", head)
                need = int(m.group(1)) if m else 0
                if len(rest) >= need:
                    self.buf = rest[need:]
                    return head.decode(errors="replace") + "\r\n\r\n" + rest[:need].decode(errors="replace")
            try:
                self.s.settimeout(max(0.05, end - time.time()))
                d = self.s.recv(65536)
            except (socket.timeout, OSError):
                return None
            if not d:
                return None
            self.buf += d
        return None

    def req(self, method, uri, extra="", timeout=3):
        self.send(method, uri, extra)
        return self.reply(timeout)

    def media_frames(self, seconds):
        """RTP packets seen on interleaved channel 0 within the time (stops at the first)."""
        end = time.time() + seconds
        n = 0
        while time.time() < end and not n:
            while len(self.buf) >= 4 and self.buf[:1] == b"$":
                ln = 4 + int.from_bytes(self.buf[2:4], "big")
                if len(self.buf) < ln:
                    break
                if self.buf[1] == 0:
                    n += 1
                self.buf = self.buf[ln:]
            if n:
                break
            try:
                self.s.settimeout(max(0.05, end - time.time()))
                d = self.s.recv(65536)
            except (socket.timeout, OSError):
                break
            if not d:
                break
            self.buf += d
        return n

    def closed_within(self, seconds):
        """True once the server has ended the connection (EOF or reset)."""
        end = time.time() + seconds
        while time.time() < end:
            r, _, _ = select.select([self.s], [], [], 0.2)
            if r:
                try:
                    if not self.s.recv(65536):
                        return True
                except OSError:
                    return True
        return False


def status(r):
    return r.split("\r\n")[0] if r else "NO REPLY"


def ok(r):
    return bool(r) and r.startswith("RTSP/1.0 200")


def session_id(r):
    m = re.search(r"Session: *([0-9]+)", r or "")
    return m.group(1) if m else None


def play_tcp(c, path="/stream0", rcvbuf_ok=True):
    """DESCRIBE, SETUP (TCP interleaved) and PLAY a video-only session."""
    c.req("DESCRIBE", path, "Accept: application/sdp\r\n")
    r = c.req("SETUP", path + "/video", "Transport: RTP/AVP/TCP;unicast;interleaved=0-1\r\n")
    sid = session_id(r)
    return r, c.req("PLAY", path, "Session: %s\r\n" % sid)


TRACK_CH = {"video": 0, "audio": 2}


def play_tracks(c, tracks, path="/stream0"):
    """DESCRIBE, SETUP (TCP interleaved, TRACK_CH) of each track, and PLAY: its reply and the session id."""
    c.req("DESCRIBE", path, "Accept: application/sdp\r\n")
    sid = None
    for t in tracks:
        r = c.req("SETUP", "%s/%s" % (path, t), "Transport: RTP/AVP/TCP;unicast;interleaved=%d-%d\r\n%s" %
                  (TRACK_CH[t], TRACK_CH[t] + 1, "Session: %s\r\n" % sid if sid else ""))
        sid = sid or session_id(r)
    return c.req("PLAY", path, "Session: %s\r\n" % sid), sid


def leg_stalled_player():
    print("== stalled TCP player")
    lab = Lab("stall", "tcp_sndbuf = 4096\nsend_timeout = 5\n")
    a = Rtsp(rcvbuf=2048)
    b = Rtsp()
    _, r = play_tcp(a)
    check("stall: player starts", ok(r), status(r))
    check("stall: bystander answered before the stall", ok(b.req("OPTIONS", "*")))
    time.sleep(3)  # A reads nothing; its send thread parks in write()
    a.send("OPTIONS", "*")  # the control plane now has a request from the stalled client
    time.sleep(0.5)
    t0 = time.time()
    r = b.req("OPTIONS", "*", timeout=1.5)
    check("stall: existing client answered while a player is stalled", ok(r), status(r))
    try:
        n = Rtsp(timeout=2)
        r = n.req("OPTIONS", "*", timeout=1.5)
        n.close()
    except OSError as e:
        r = None
    check("stall: new client answered while a player is stalled", ok(r), status(r))
    time.sleep(6)  # past send_timeout; reading earlier would count as progress
    check("stall: the stalled player is dropped", a.closed_within(10))
    check("stall: the drop is logged", "not reading" in lab.log_text())
    check("stall: bystander still answered after the drop", ok(b.req("OPTIONS", "*")))
    lab.finish()


def leg_alias_gate():
    print("== endpoint alias gate")
    lab = Lab("alias", "endpoint_main = camA\n")
    c = Rtsp()
    check("alias: DESCRIBE of the default path is refused",
          status(c.req("DESCRIBE", "/stream0", "Accept: application/sdp\r\n")).startswith("RTSP/1.0 404"))
    c.close()

    c = Rtsp()
    r = c.req("SETUP", "/stream0/video", "Transport: RTP/AVP/TCP;unicast;interleaved=0-1\r\n")
    check("alias: SETUP without DESCRIBE cannot use the default path",
          status(r).startswith("RTSP/1.0 404"), status(r))
    r = c.req("SETUP", "/stream0/trackID=0", "Transport: RTP/AVP/TCP;unicast;interleaved=0-1\r\n")
    check("alias: SETUP of a trackID control cannot use the default path either",
          status(r).startswith("RTSP/1.0 404"), status(r))
    r = c.req("PLAY", "/stream0")
    check("alias: PLAY without a session starts nothing", not ok(r), status(r))
    check("alias: no media reaches the bypassing client", not c.media_frames(1.5))
    c.close()

    c = Rtsp()
    r = c.req("DESCRIBE", "/camA", "Accept: application/sdp\r\n")
    check("alias: DESCRIBE of the alias works", ok(r), status(r))
    r = c.req("SETUP", "/camA/video", "Transport: RTP/AVP/TCP;unicast;interleaved=0-1\r\n")
    check("alias: SETUP of the alias works", ok(r), status(r))
    sid = session_id(r)
    r = c.req("SETUP", "/stream0/video", "Transport: RTP/AVP/TCP;unicast;interleaved=2-3\r\nSession: %s\r\n" % sid)
    check("alias: a later SETUP naming the default path is refused", status(r).startswith("RTSP/1.0 404"), status(r))
    r = c.req("PLAY", "/stream0", "Session: %s\r\n" % sid)
    check("alias: PLAY naming the default path is refused", status(r).startswith("RTSP/1.0 404"), status(r))
    r = c.req("PLAY", "/camA", "Session: %s\r\n" % sid)
    check("alias: PLAY of the alias works", ok(r), status(r))
    check("alias: media flows on the alias", c.media_frames(3))
    c.close()
    lab.finish()


def leg_uri_resolution():
    print("== stream resolution of request URIs")
    lab = Lab("resolve")
    c = Rtsp()
    r = c.req("DESCRIBE", "/stream1/", "Accept: application/sdp\r\n")
    check("resolve: a Content-Base style trailing slash names its own stream",
          ok(r) and "b=AS:1000" in r, status(r))
    c.close()

    c = Rtsp()
    r = c.req("SETUP", "/nothing/here/video", "Transport: RTP/AVP/TCP;unicast;interleaved=0-1\r\n")
    check("resolve: SETUP of an unknown path is refused", status(r).startswith("RTSP/1.0 404"), status(r))
    r = c.req("SETUP", "/stream0/video", "Transport: RTP/AVP/TCP;unicast;interleaved=0-1\r\n")
    check("resolve: SETUP without DESCRIBE works on a default path", ok(r), status(r))
    c.close()
    c = Rtsp()
    r = c.req("SETUP", "/stream0/trackID=0", "Transport: RTP/AVP/TCP;unicast;interleaved=0-1\r\n")
    check("resolve: a trackID control resolves to its stream", ok(r), status(r))
    r = c.req("SETUP", "/stream0/trackID=1", "Transport: RTP/AVP/TCP;unicast;interleaved=2-3\r\nSession: %s\r\n" % session_id(r))
    check("resolve: and so does a second track of the same stream", ok(r), status(r))
    c.close()
    c = Rtsp()
    r = c.req("SETUP", "/stream0/video", "Transport: RTP/AVP/TCP;unicast;interleaved=0-1\r\n")
    sid = session_id(r)
    r = c.req("SETUP", "/stream1/video", "Transport: RTP/AVP/TCP;unicast;interleaved=2-3\r\nSession: %s\r\n" % sid)
    check("resolve: a later SETUP naming another stream is refused", status(r).startswith("RTSP/1.0 404"), status(r))
    r = c.req("PLAY", "/stream1", "Session: %s\r\n" % sid)
    check("resolve: PLAY naming another stream is refused", status(r).startswith("RTSP/1.0 404"), status(r))
    r = c.req("PLAY", "/stream0/", "Session: %s\r\n" % sid)
    check("resolve: PLAY on the trailing-slash form works", ok(r), status(r))
    check("resolve: media flows", c.media_frames(3))
    c.close()
    lab.finish()


def leg_userinfo():
    print("== credentials in the request URI")
    lab = Lab("userinfo")
    c = Rtsp()
    base = "rtsp://admin:pa55@127.0.0.1:%d/stream0" % PORT
    c.req("DESCRIBE", base, "Accept: application/sdp\r\n")
    r = c.req("SETUP", base + "/video", "Transport: RTP/AVP/TCP;unicast;interleaved=0-1\r\n")
    r = c.req("PLAY", base, "Session: %s\r\n" % session_id(r))
    m = re.search(r"RTP-Info: *(.*)", r or "")
    info = m.group(1).strip() if m else ""
    check("userinfo: PLAY answered", ok(r), status(r))
    check("userinfo: RTP-Info url carries no credentials",
          bool(info) and "@" not in info and "pa55" not in info, info)
    check("userinfo: RTP-Info url is the plain URL",
          info.startswith("url=rtsp://127.0.0.1:%d/stream0/video;" % PORT), info)
    c.close()
    lab.finish()


def make_cert(name):
    cert = os.path.join(WORK, name + ".pem")
    key = os.path.join(WORK, name + ".key")
    subprocess.run(["openssl", "req", "-x509", "-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:prime256v1",
                    "-nodes", "-days", "2", "-subj", "/CN=" + name, "-keyout", key, "-out", cert],
                   check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    return cert, key


class Rtsps(Rtsp):
    """An RTSPS client; raw() reaches the socket under the TLS layer."""

    def __init__(self, timeout=3):
        raw = socket.create_connection(("127.0.0.1", PORT), timeout=timeout)
        ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
        ctx.check_hostname = False
        ctx.verify_mode = ssl.CERT_NONE
        self.s = ctx.wrap_socket(raw)
        self.cseq = 0
        self.buf = b""

    def raw(self, data):
        socket.socket.send(self.s, data)

    def closed_within(self, seconds):
        end = time.time() + seconds
        self.s.settimeout(0.2)
        while time.time() < end:
            try:
                if not self.s.recv(65536):
                    return True
            except ssl.SSLWantReadError:
                continue
            except socket.timeout:
                continue
            except OSError:
                return True
        return False


def leg_tls_stalls():
    print("== RTSPS handshake and record stalls")
    cert, key = make_cert("rtsps")
    lab = Lab("tls", "tls = true\ntls_cert = %s\ntls_key = %s\n" % (cert, key), level="warn")
    t0 = time.time()
    c = Rtsps()
    check("tls: baseline RTSPS OPTIONS", ok(c.req("OPTIONS", "*")))
    c.close()
    silent = [socket.create_connection(("127.0.0.1", PORT)) for _ in range(3)]
    time.sleep(0.3)
    t0 = time.time()
    try:
        c = Rtsps(timeout=8)
        r = c.req("OPTIONS", "*", timeout=8)
        c.close()
    except (OSError, ssl.SSLError):
        r = None
    took = time.time() - t0
    check("tls: silent connections do not delay a real client", ok(r) and took < 3, "%s after %.1fs" % (status(r), took))
    time.sleep(5.5)
    cut = 0
    for s in silent:
        s.settimeout(0.5)
        try:
            if s.recv(1) == b"":
                cut += 1
        except OSError:
            cut += 1
        s.close()
    check("tls: a connection that never finishes its handshake is cut", cut == 3, "%d of 3" % cut)
    check("tls: the cut handshake is logged", "TLS handshake from" in lab.log_text() and "timed out" in lab.log_text())

    a = Rtsps()
    check("tls: half-record peer completes the handshake", ok(a.req("OPTIONS", "*")))
    a.raw(b"\x17\x03\x03\x40\x00")  # a record header promising 16 KiB, then nothing
    time.sleep(0.5)
    b = Rtsps()
    t0 = time.time()
    r = b.req("OPTIONS", "*", timeout=3)
    check("tls: half-sent record does not stop other clients", ok(r) and time.time() - t0 < 2.5, status(r))
    check("tls: the half-record peer is dropped", a.closed_within(12))
    check("tls: dropped half record is logged", "TLS record" in lab.log_text())
    b.close()

    flood = [socket.create_connection(("127.0.0.1", PORT)) for _ in range(10)]
    time.sleep(0.3)
    t0 = time.time()
    try:
        d = Rtsps(timeout=8)
        r = d.req("OPTIONS", "*", timeout=8)
        d.close()
    except (OSError, ssl.SSLError):
        r = None
    check("tls: a real client gets a handshake slot although silent connections fill them all",
          ok(r) and time.time() - t0 < 3, "%s after %.1fs" % (status(r), time.time() - t0))
    for s in flood:
        s.close()

    def opt(cseq, pad):
        return ("OPTIONS * RTSP/1.0\r\nCSeq: %d\r\nX-Pad: %s\r\n\r\n" % (cseq, "a" * pad)).encode()

    e = Rtsps()
    e.s.sendall(opt(1, 2450) + opt(2, 2450))
    r1 = e.reply(3)
    r2 = e.reply(3)
    check("tls: a request held back by the library after one read is still answered",
          ok(r1) and ok(r2), "%s / %s" % (status(r1), status(r2)))
    e.close()
    lab.finish()


def leg_tls_fail_closed():
    print("== tls = true without a usable certificate")
    missing = os.path.join(WORK, "no-such.pem")
    lab = Lab("failclosed", "tls = true\ntls_cert = %s\ntls_key = %s\n" % (missing, missing), wait=False)
    try:
        rc = lab.rsd.wait(8)
    except subprocess.TimeoutExpired:
        rc = None
    check("failclosed: rsd refuses to start", rc not in (None, 0), "exit %s" % rc)
    check("failclosed: the reason is logged", "refusing to serve RTSP in the clear" in lab.log_text())
    for port in (PORT, 554, 322):
        try:
            socket.create_connection(("127.0.0.1", port), timeout=1).close()
            served = True
        except OSError:
            served = False
        check("failclosed: nothing listens on %d" % port, not served)
    if rc is None:
        lab.rsd.kill()
        lab.rsd.wait()


def leg_request_framing():
    print("== interleaved frames and pipelined requests")
    lab = Lab("framing")
    rtcp = b"$\x01\x00\x08" + b"\x80\xc9\x00\x01\x00\x00\x00\x01"  # a 12-byte frame: an empty receiver report

    def opt(cseq):
        return ("OPTIONS rtsp://127.0.0.1:%d/stream0 RTSP/1.0\r\nCSeq: %d\r\n\r\n" % (PORT, cseq)).encode()

    c = Rtsp()
    c.s.sendall(rtcp + opt(1))
    check("framing: a request after a short interleaved frame is answered", ok(c.reply(2)))
    c.s.sendall(rtcp + rtcp + opt(2))
    check("framing: a request after two frames is answered", ok(c.reply(2)))
    c.close()

    c = Rtsp()
    c.s.sendall(opt(1) + opt(2) + opt(3))
    got = [c.reply(2) for _ in range(3)]
    check("framing: three requests in one segment are all answered", all(ok(r) for r in got),
          ", ".join(status(r) for r in got))
    seqs = [re.search(r"CSeq: *(\d+)", r or "") for r in got]
    check("framing: the answers keep the request order",
          [m.group(1) if m else None for m in seqs] == ["1", "2", "3"])
    c.s.sendall(opt(4)[:20])
    time.sleep(0.2)
    c.s.sendall(opt(4)[20:] + rtcp)
    check("framing: a request split across segments is answered once complete", ok(c.reply(2)))
    c.close()

    c = Rtsp()
    c.s.sendall(b"NOT-RTSP at all\r\n\r\n")
    r = c.reply(2)
    check("framing: an unparseable request draws 400", status(r).startswith("RTSP/1.0 400"), status(r))
    check("framing: and the connection is closed", c.closed_within(3))
    c.close()

    d = Rtsp()
    check("framing: the daemon still answers", ok(d.req("OPTIONS", "*")))
    d.close()
    lab.finish()


def leg_slots():
    print("== idle connections and the client slots")
    lab = Lab("slots", "preauth_timeout = 3\nmax_clients = 4\n", level="warn")
    silent = [socket.create_connection(("127.0.0.1", PORT)) for _ in range(4)]
    time.sleep(0.5)
    n = Rtsp()
    r = n.req("OPTIONS", "*", timeout=2)
    check("slots: a real client gets in although silent sockets fill every slot", ok(r), status(r))
    check("slots: the eviction is logged", "slots full" in lab.log_text())
    time.sleep(4)
    check("slots: a client that got a request accepted outlives the pre-auth allowance",
          ok(n.req("OPTIONS", "*", timeout=2)))
    gone = 0
    for s in silent:
        s.settimeout(0.5)
        try:
            if s.recv(1) == b"":
                gone += 1
        except OSError:
            gone += 1
    check("slots: every silent connection is closed", gone == 4, "%d of 4" % gone)
    check("slots: the timeout is logged", "no accepted request from" in lab.log_text())
    n.close()
    lab.finish()

    print("== unauthenticated connections with credentials configured")
    lab = Lab("slotsauth", "username = cam\npassword = secret\npreauth_timeout = 3\n", level="warn")
    c = Rtsp()
    r = c.req("OPTIONS", "*", timeout=2)
    check("slotsauth: a request without credentials is challenged", status(r).startswith("RTSP/1.0 401"), status(r))
    check("slotsauth: the challenged connection is dropped at the allowance", c.closed_within(6))
    lab.finish()


def leg_setup_failure():
    print("== a refused SETUP leaves the session alone")
    lab = Lab("setupfail")
    c = Rtsp()
    r, p = play_tcp(c)
    sid = session_id(r)
    check("setupfail: session plays", ok(p) and c.media_frames(3))
    check("setupfail: PAUSE", ok(c.req("PAUSE", "/stream0", "Session: %s\r\n" % sid)))
    r = c.req("SETUP", "/stream0/video", "Transport: RTP/AVP;unicast\r\nSession: %s\r\n" % sid)
    check("setupfail: UDP SETUP without client_port is refused", status(r).startswith("RTSP/1.0 400"), status(r))
    r = c.req("PLAY", "/stream0", "Session: %s\r\n" % sid)
    check("setupfail: PLAY still works on the transport set up before", ok(r), status(r))
    check("setupfail: media flows again", c.media_frames(3))
    c.close()
    lab.finish()


def rtcp_missing(c, seconds, channels):
    """Those of the interleaved channels on which no RTCP packet came in time."""
    missing = set(channels)
    t0 = time.time()
    while missing and time.time() - t0 < seconds:
        while len(c.buf) >= 4 and c.buf[:1] == b"$":
            ln = 4 + int.from_bytes(c.buf[2:4], "big")
            if len(c.buf) < ln:
                break
            ch, c.buf = c.buf[1], c.buf[ln:]
            missing.discard(ch)
        try:
            c.s.settimeout(0.2)
            d = c.s.recv(65536)
        except (socket.timeout, OSError):
            continue
        if not d:
            break
        c.buf += d
    return missing


def pause_and_play(c, sid):
    """PAUSE and PLAY in one write; True when both are answered 200."""
    c.cseq += 2
    c.s.sendall("".join("%s rtsp://127.0.0.1:%d/stream0 RTSP/1.0\r\nCSeq: %d\r\nSession: %s\r\n\r\n" %
                        (m, PORT, n, sid) for m, n in (("PAUSE", c.cseq - 1), ("PLAY", c.cseq))).encode())
    return ok(c.reply()) and ok(c.reply())


def leg_resume_mid_frame():
    print("== PAUSE and PLAY while a frame is still going out")
    lab = Lab("resume", "tcp_sndbuf = 4096\n")
    for tracks in (("video",), ("video", "audio")):
        name = "+".join(tracks)
        c = Rtsp(rcvbuf=2048, timeout=5)
        r, sid = play_tracks(c, tracks)
        check("resume: %s plays" % name, ok(r) and c.media_frames(3), status(r))
        resumed = 0
        for _ in range(3):
            time.sleep(2)  # reads nothing: the send thread parks in the middle of a frame
            resumed += pause_and_play(c, sid) and bool(c.media_frames(3))
        check("resume: %s flows again after each PAUSE and PLAY" % name, resumed == 3, "%d of 3" % resumed)
        c.close()
        # The first sender report of a track is due a second after PLAY (with the first
        # frame sent from then on), not five seconds after its last one: PLAY comes right
        # after a report here, so that one of the old rhythm would be too late. A client with
        # room to receive, as rsd's replies can take seconds to fit into the small buffer.
        c = Rtsp(timeout=5)
        r, sid = play_tracks(c, tracks)
        for t in tracks:
            seen = not rtcp_missing(c, 8, [TRACK_CH[t] + 1])
            again = pause_and_play(c, sid)
            check("resume: %s, a sender report of the %s soon after PLAY" % (name, t),
                  seen and again and not rtcp_missing(c, 4, [TRACK_CH[t] + 1]),
                  "none in 4 s" if seen and again else "no report before it, or PLAY refused")
        c.close()
    lab.finish()


def rtp_times(c, seconds, done=lambda times: False):
    """The RTP timestamps on interleaved channels 0 and 2, in order: {channel: [timestamp, ...]}.
    Reads for the given time, or until done(them) holds."""
    out = {0: [], 2: []}
    end = time.time() + seconds
    while time.time() < end and not done(out):
        while len(c.buf) >= 4 and c.buf[:1] == b"$":
            ln = 4 + int.from_bytes(c.buf[2:4], "big")
            if len(c.buf) < ln:
                break
            ch, pkt, c.buf = c.buf[1], c.buf[4:ln], c.buf[ln:]
            if ch in out and len(pkt) >= 12:
                out[ch].append(int.from_bytes(pkt[4:8], "big"))
        try:
            c.s.settimeout(max(0.05, end - time.time()))
            d = c.s.recv(65536)
        except (socket.timeout, OSError):
            continue
        if not d:
            break
        c.buf += d
    return out


def pause(c, sid):
    """PAUSE; the RTP timestamps of all that came before its reply and just after it."""
    c.req("PAUSE", "/stream0", "Session: %s\r\n" % sid)
    c.buf = c.skipped + c.buf
    return rtp_times(c, 0.3)


def leg_resume_rtptime():
    print("== the rtptime of a PLAY is where its media starts")
    clock = {"video": 90000, "audio": 16000}  # the shared rings carry L16 at 16 kHz
    lab = Lab("rtptime")
    for tracks in (("video", "audio"), ("audio",)):
        name = "+".join(tracks)
        c = Rtsp(timeout=5)
        r, sid = play_tracks(c, tracks)
        last = {}
        wrong = []
        # the first PLAY, four after a PAUSE, and one while playing
        for n, step in enumerate(["first"] + ["resume"] * 4 + ["again"]):
            if step == "resume":
                for ch, ts in pause(c, sid).items():
                    last[ch] = ts[-1] if ts else last.get(ch)
            if step != "first":
                r = c.req("PLAY", "/stream0", "Session: %s\r\n" % sid)
            starts = [int(x) for x in re.findall(r"rtptime=(\d+)", r or "")]
            # Video waits for a keyframe, one every 2 s, and audio for the video. While
            # playing, frames from before the PLAY may come first.
            want = [(TRACK_CH[t], x) for t, x in zip(tracks, starts)]
            times = rtp_times(c, 8, lambda got: all(x in got[ch] if step == "again" else len(got[ch]) > 2
                                                    for ch, x in want))
            for track, start in zip(tracks, starts):
                ts = times[TRACK_CH[track]]
                before = last.get(TRACK_CH[track])
                hit = start in ts if step == "again" else ts[:1] == [start]
                back = [b for a, b in zip([before] + ts, ts) if a is not None and (b - a) & 0x80000000]
                if not hit or back:
                    wrong.append("PLAY %d %s: declared %d, first %s%s" %
                                 (n + 1, track, start, ts[:1], ", goes back" if back else ""))
                # a second after the last packet; a frame or two may have been dropped at the PAUSE
                gap = ((start - before) & 0xffffffff) / clock[track] if step == "resume" and before is not None else 1
                if not 0.99 < gap < 1.5:
                    wrong.append("PLAY %d %s: declared %.2f s after the last packet" % (n + 1, track, gap))
                if ts:
                    last[TRACK_CH[track]] = ts[-1]
            if len(starts) != len(tracks):
                wrong.append("PLAY %d: %s" % (n + 1, status(r)))
        check("rtptime: %s starts where each PLAY says, a second on after a PAUSE, and never goes back" % name, not wrong, "; ".join(wrong))
        c.close()
    lab.finish()


def leg_resume_opus():
    print("== a resumed Opus track goes on a second later, on its own clock")
    stop_rings(SHARED[0])  # this leg needs an Opus ring at a rate that is not its RTP clock, as rad makes it
    rings = start_rings("--audio-rate", "16000", "opus")
    lab = Lab("opus")
    c = Rtsp(timeout=5)
    r, sid = play_tracks(c, ("audio",))
    sent = rtp_times(c, 5, lambda got: len(got[2]) > 10)[2]
    sent += pause(c, sid)[2]
    r = c.req("PLAY", "/stream0", "Session: %s\r\n" % sid)
    start = re.search(r"rtptime=(\d+)", r or "")
    step = ((int(start.group(1)) - sent[-1]) & 0xffffffff) / 48000 if start and sent else None
    # a frame or two may have been dropped at the PAUSE
    check("opus: the declared start is a second after the last packet", step is not None and 0.99 < step < 1.5,
          "%s s" % step)
    first = rtp_times(c, 5, lambda got: got[2])[2][:1]
    check("opus: and that is where it starts", start is not None and first == [int(start.group(1))], "first %s" % first)
    c.close()
    lab.finish()
    stop_rings(rings)


def start_rings(*args):
    p = subprocess.Popen([os.path.join(OUT, "create_rings")] + list(args),
                         stdout=open(os.path.join(WORK, "rings.log"), "a"),
                         stderr=subprocess.STDOUT)
    time.sleep(1.5)
    return p


def stop_rings(p):
    p.terminate()
    try:
        p.wait(10)
    except subprocess.TimeoutExpired:
        p.kill()
        p.wait()


def leg_describe_params():
    print("== DESCRIBE waits for the parameter sets without blocking the loop")
    stop_rings(SHARED[0])  # this leg needs rings that withhold their keyframes
    release = os.path.join(WORK, "release-idr")
    if os.path.exists(release):
        os.unlink(release)
    rings = start_rings("--hold-idr", release)
    lab = Lab("descp")
    a = Rtsp(timeout=5)
    t0 = time.time()
    a.send("DESCRIBE", "/stream0", "Accept: application/sdp\r\n")
    a.send("OPTIONS", "*")  # pipelined behind the parked DESCRIBE
    time.sleep(0.3)
    b = Rtsp()
    t1 = time.time()
    r = b.req("OPTIONS", "*", timeout=1)
    check("descp: another client's OPTIONS answered while a DESCRIBE waits", ok(r) and time.time() - t1 < 0.5, status(r))
    r = Rtsp(timeout=2).req("OPTIONS", "*", timeout=1)
    check("descp: a new client is accepted while a DESCRIBE waits", ok(r), status(r))
    check("descp: the DESCRIBE has not been answered yet", a.reply(0.3) is None)
    open(release, "w").close()
    r = a.reply(1.5)
    waited = time.time() - t0
    check("descp: DESCRIBE answered once the reader has the parameter sets",
          ok(r) and "sprop-parameter-sets=" in r and waited < 1.9, "%.2fs %s" % (waited, status(r)))
    r = a.reply(1)
    check("descp: the request pipelined behind it is answered after it", ok(r) and "Public:" in r, status(r))
    a.close()
    b.close()
    lab.finish()
    stop_rings(rings)

    print("== DESCRIBE deadline answers without the parameter sets")
    os.unlink(release)
    rings = start_rings("--hold-idr", release)
    lab = Lab("descd")
    a = Rtsp(timeout=6)
    t0 = time.time()
    a.send("DESCRIBE", "/stream0", "Accept: application/sdp\r\n")
    r = Rtsp().req("OPTIONS", "*", timeout=1)
    check("descd: loop answers others while the DESCRIBE waits", ok(r), status(r))
    r = a.reply(5)
    waited = time.time() - t0
    check("descd: DESCRIBE answered at the deadline", ok(r) and 1.8 < waited < 3.5, "%.2fs %s" % (waited, status(r)))
    check("descd: the SDP carries no parameter sets", r is not None and "sprop-parameter-sets=" not in r)
    check("descd: the timeout is logged", "no parameter sets after" in lab.log_text())
    a.close()
    lab.finish()
    stop_rings(rings)


def digest_answer(chal, method, uri, user, pw, nc=None, cnonce=None):
    """A Digest Authorization value for the challenge: qop=auth when nc is given."""
    import hashlib
    md5 = lambda x: hashlib.md5(x.encode()).hexdigest()
    realm = re.search(r'realm="([^"]*)"', chal).group(1)
    nonce = re.search(r'nonce="([^"]*)"', chal).group(1)
    ha1, ha2 = md5("%s:%s:%s" % (user, realm, pw)), md5("%s:%s" % (method, uri))
    if nc is None:
        return 'Digest username="%s", realm="%s", nonce="%s", uri="%s", response="%s"' % (
            user, realm, nonce, uri, md5("%s:%s:%s" % (ha1, nonce, ha2)))
    resp = md5("%s:%s:%s:%s:auth:%s" % (ha1, nonce, nc, cnonce, ha2))
    return ('Digest username="%s", realm="%s", nonce="%s", uri="%s", response="%s", '
            'qop=auth, nc=%s, cnonce="%s"' % (user, realm, nonce, uri, resp, nc, cnonce))


def leg_describe_params_auth():
    print("== An authenticated DESCRIBE that waits for the parameter sets")
    release = os.path.join(WORK, "release-idr-auth")
    if os.path.exists(release):
        os.unlink(release)
    rings = start_rings("--hold-idr", release)
    lab = Lab("descauth", "username = cam\npassword = secret\n")
    uri = "rtsp://127.0.0.1:%d/stream0" % PORT
    a = Rtsp(timeout=5)
    chal = a.req("OPTIONS", "*") or ""
    qop = 'qop="auth"' in chal
    form = "qop=auth" if qop else "the RFC 2069 form"
    check("descauth: the challenge carries a nonce", "nonce=" in chal, status(chal))
    auth = digest_answer(chal, "DESCRIBE", uri, "cam", "secret",
                         *(("00000001", "descauth1") if qop else ()))
    extra = "Accept: application/sdp\r\nAuthorization: %s\r\n" % auth
    a.send("DESCRIBE", "/stream0", extra)
    check("descauth: the DESCRIBE waits for the parameter sets", a.reply(0.4) is None)
    open(release, "w").close()
    r = a.reply(2)
    # rsd dispatches a parked request again until it can answer; a second
    # auth check would take a qop answer's counter for a replay
    check("descauth: the waiting DESCRIBE is answered once ready (%s)" % form,
          ok(r) and "sprop-parameter-sets=" in r, status(r))
    if qop:
        a.send("DESCRIBE", "/stream0", extra)
        r = a.reply(2)
        check("descauth: the same qop answer sent again is a replay (401)",
              r is not None and " 401 " in r.split("\r\n")[0], status(r))
    a.close()
    lab.finish()
    stop_rings(rings)


def video_packets(c, seconds):
    """(rtp timestamp, first NAL type) of each RTP packet on interleaved channel 0.
    The NAL type is the fragment's for FU-A and the first aggregated unit's for STAP-A."""
    out = []
    end = time.time() + seconds
    while time.time() < end:
        while len(c.buf) >= 4 and c.buf[:1] == b"$":
            ln = 4 + int.from_bytes(c.buf[2:4], "big")
            if len(c.buf) < ln:
                break
            pkt, c.buf = c.buf[4:ln], c.buf[ln:]
            ch = None
            if len(pkt) >= 13:
                hl = 12 + 4 * (pkt[0] & 0x0F)
                if pkt[0] & 0x10 and len(pkt) >= hl + 4:
                    hl += 4 + 4 * int.from_bytes(pkt[hl + 2:hl + 4], "big")
                pl = pkt[hl:]
                if pl:
                    t = pl[0] & 0x1F
                    if t == 28 and len(pl) > 1:
                        t = pl[1] & 0x1F if pl[1] & 0x80 else -1  # continuation fragments: -1
                    elif t == 24 and len(pl) > 3:
                        t = pl[3] & 0x1F
                    ch = (int.from_bytes(pkt[4:8], "big"), t)
            if ch:
                out.append(ch)
        try:
            c.s.settimeout(max(0.05, end - time.time()))
            d = c.s.recv(65536)
        except (socket.timeout, OSError):
            continue
        if not d:
            break
        c.buf += d
    return out


def leg_reader_overflow():
    print("== a reader that falls behind the ring holds video until a keyframe")
    stop_rings(SHARED[0])  # its own rings: an earlier leg may have replaced the shared ones
    rings = start_rings()
    lab = Lab("ovf")
    a = Rtsp(timeout=5)
    _, r = play_tcp(a)
    check("ovf: player starts", ok(r), status(r))
    before = video_packets(a, 2.5)
    check("ovf: video flows before the stall", any(t in (1, 5) for _, t in before))
    # create_rings writes 25 fps into a 16-slot ring with an IDR every 50
    # frames: 3 s stopped is ~75 frames, so the reader returns to an overflow.
    lab.rsd.send_signal(signal.SIGSTOP)
    time.sleep(3)
    lab.rsd.send_signal(signal.SIGCONT)
    after = video_packets(a, 4)
    gap = None
    prev = before[-1][0] if before else None
    for i, (ts, _) in enumerate(after):
        if prev is not None and ((ts - prev) & 0xFFFFFFFF) > 90000 and ((ts - prev) & 0xFFFFFFFF) < 0x80000000:
            gap = i
            break
        prev = ts
    check("ovf: the stall shows as a timestamp gap", gap is not None)
    first = next((t for _, t in after[gap:] if t in (1, 5)), None) if gap is not None else None
    check("ovf: the first picture after the gap is a keyframe", first == 5, "slice type %s" % first)
    check("ovf: the overflow is logged", "EOVERFLOW" in lab.log_text())
    a.close()
    lab.finish()
    stop_rings(rings)


def main():
    os.makedirs(WORK, exist_ok=True)
    SHARED[0] = rings = start_rings()
    legs = [leg_stalled_player, leg_alias_gate, leg_uri_resolution, leg_userinfo, leg_tls_stalls, leg_tls_fail_closed, leg_request_framing, leg_slots, leg_setup_failure, leg_resume_mid_frame, leg_resume_rtptime, leg_resume_opus, leg_describe_params, leg_describe_params_auth, leg_reader_overflow]
    only = sys.argv[1:]
    try:
        for leg in legs:
            if not only or leg.__name__ in only:
                leg()
    finally:
        stop_rings(rings)
    print("\n%d checks passed, %d failed" % (PASS, len(FAILED)))
    for f in FAILED:
        print("  FAILED: " + f)
    if FAILED:
        for log in LOGS:
            print("--- tail of " + os.path.basename(log))
            with open(log, errors="replace") as f:
                print("".join(f.readlines()[-30:]))
    return 1 if FAILED else 0


if __name__ == "__main__":
    sys.exit(main())
