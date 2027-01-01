#!/usr/bin/env python3
"""Security behavior harness for rwd: DTLS pinning, CORS, stalled signaling and
WebTorrent offer authentication, against the real daemon.

Runs inside the private user/mount/net namespace set up by test-rwd.sh, so
every port, /dev/shm and /run is ours. A fake WebSocket tracker (TLS) stands
in for the WebTorrent tracker; `openssl s_client` plays the DTLS peer behind
a UDP relay that owns the ICE source address.
"""
import hashlib
import hmac
import http.client as httpc
import json
import linecache
import os
import re
import select
import signal
import socket
import ssl
import struct
import subprocess
import sys
import threading
import time

OUT = os.environ.get("RWD_OUT", "asan-out")
WORK = os.environ.get("RWD_TEST_WORK", "/tmp/rwd-test")
UDP_PORT = 8443
HTTP_PORT = 8554
TRACKER_PORT = 9443

PASS = 0
FAILED = []


def check(name, ok, detail=""):
    global PASS
    if ok:
        PASS += 1
        print("  ok   " + name)
    else:
        FAILED.append(name)
        print("  FAIL " + name + (" -- " + detail if detail else ""))


def sh(*cmd):
    subprocess.run(cmd, check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


def make_cert(name):
    cert = os.path.join(WORK, name + ".pem")
    key = os.path.join(WORK, name + ".key")
    sh("openssl", "req", "-x509", "-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:prime256v1",
       "-nodes", "-days", "2", "-subj", "/CN=" + name, "-keyout", key, "-out", cert)
    out = subprocess.run(["openssl", "x509", "-in", cert, "-noout", "-fingerprint", "-sha256"],
                         check=True, capture_output=True, text=True).stdout
    fp = "sha-256 " + out.split("=", 1)[1].strip()
    return cert, key, fp


ZERO_FP = "sha-256 " + ":".join(["00"] * 32)

OFFER = (
    "v=0\r\no=- 1 1 IN IP4 127.0.0.1\r\ns=-\r\nt=0 0\r\na=group:BUNDLE 0 1\r\n"
    "m=video 9 UDP/TLS/RTP/SAVPF 96\r\nc=IN IP4 0.0.0.0\r\n"
    "a=ice-ufrag:{ufrag}\r\na=ice-pwd:attackerpwdattackerpwd00\r\n"
    "a=fingerprint:{fp}\r\na=setup:actpass\r\na=mid:0\r\na=recvonly\r\na=rtcp-mux\r\n"
    "a=rtpmap:96 H264/90000\r\n"
    "a=fmtp:96 level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=42e01f\r\n"
    "m=audio 9 UDP/TLS/RTP/SAVPF 111 0\r\nc=IN IP4 0.0.0.0\r\na=mid:1\r\na=sendrecv\r\n"
    "a=rtcp-mux\r\na=rtpmap:111 opus/48000/2\r\n{cands}")


def offer(ufrag="atk1", fp=ZERO_FP, cands=""):
    return OFFER.format(ufrag=ufrag, fp=fp, cands=cands)


class Daemon:
    def __init__(self, name, maxc=2, auth="", extra="", https=False):
        self.log = os.path.join(WORK, name + ".rwd.log")
        conf = os.path.join(WORK, name + ".conf")
        cert, key, _ = make_cert("rwd-" + name)
        with open(conf, "w") as f:
            f.write("[webrtc]\nenabled = true\nudp_port = %d\nhttp_port = %d\n"
                    "max_clients = %d\ncert = %s\nkey = %s\nlocal_ip = 127.0.0.1\n"
                    "https = %s\n%s\n\n%s\n\n[log]\nlevel = debug\n"
                    % (UDP_PORT, HTTP_PORT, maxc, cert, key, "true" if https else "false",
                       auth, extra))
        env = dict(os.environ)
        env["ASAN_OPTIONS"] = "abort_on_error=0:detect_leaks=1:halt_on_error=1"
        env["UBSAN_OPTIONS"] = "print_stacktrace=1"
        self.rings = subprocess.Popen([os.path.join(OUT, "create_rings")],
                                      stdout=subprocess.DEVNULL, stderr=subprocess.STDOUT,
                                      env=env)
        time.sleep(1.0)
        self.proc = subprocess.Popen([os.path.join(OUT, "rwd"), "-c", conf, "-f", "-d"],
                                     stdout=open(self.log, "w"), stderr=subprocess.STDOUT,
                                     env=env)
        deadline = time.time() + 20
        while time.time() < deadline:
            try:
                socket.create_connection(("127.0.0.1", HTTP_PORT), timeout=0.5).close()
                break
            except OSError:
                time.sleep(0.2)
        else:
            self.stop()
            raise SystemExit("rwd did not start:\n" + self.logtext())
        time.sleep(0.5)

    def alive(self):
        return self.proc.poll() is None

    def logtext(self):
        with open(self.log, errors="replace") as f:
            return f.read()

    def stop(self):
        self.proc.terminate()
        try:
            self.proc.wait(10)
        except subprocess.TimeoutExpired:
            self.proc.kill()
        self.rings.terminate()
        self.rings.wait()
        return self.proc.returncode

    def sanitizer_report(self):
        i = self.logtext().find("ERROR: AddressSanitizer")
        return None if i < 0 else self.logtext()[i:i + 1500]


def http_request(method, path, body=None, headers=None, tls=False):
    if tls:
        c = httpc.HTTPSConnection("127.0.0.1", HTTP_PORT, timeout=10,
                                  context=ssl._create_unverified_context())
    else:
        c = httpc.HTTPConnection("127.0.0.1", HTTP_PORT, timeout=10)
    h = {"Content-Type": "application/sdp"}
    h.update(headers or {})
    c.request(method, path, body=body, headers=h)
    r = c.getresponse()
    data = r.read().decode(errors="replace")
    hdrs = {k.lower(): v for k, v in r.getheaders()}
    c.close()
    return r.status, hdrs, data



def whip(sdp, headers=None, tls=False):
    st, hdrs, body = http_request("POST", "/whip", sdp, headers, tls)
    if st != 201:
        return st, None
    return st, {
        "ufrag": re.search(r"a=ice-ufrag:(\S+)", body).group(1),
        "pwd": re.search(r"a=ice-pwd:(\S+)", body).group(1),
        "id": hdrs["location"].rsplit("/", 1)[1],
    }


def stun_request(local_ufrag, local_pwd, remote_ufrag="atk1"):
    txid = os.urandom(12)
    user = (local_ufrag + ":" + remote_ufrag).encode()
    attrs = struct.pack("!HH", 0x0006, len(user)) + user + b"\0" * ((4 - len(user) % 4) % 4)
    hdr = struct.pack("!HHI", 0x0001, len(attrs) + 24, 0x2112A442) + txid
    mi = hmac.new(local_pwd.encode(), hdr + attrs, hashlib.sha1).digest()
    attrs += struct.pack("!HH", 0x0008, 20) + mi
    return struct.pack("!HHI", 0x0001, len(attrs), 0x2112A442) + txid + attrs, txid


def stun_ping(sock, info, timeout=1.0):
    req, txid = stun_request(info["ufrag"], info["pwd"])
    sock.sendto(req, ("127.0.0.1", UDP_PORT))
    sock.settimeout(timeout)
    end = time.time() + timeout
    while time.time() < end:
        try:
            data, _ = sock.recvfrom(4096)
        except socket.timeout:
            return False
        if data[:2] == b"\x01\x01" and data[8:20] == txid:
            return True
    return False


def dtls_peer(info, cert=None, key=None, seconds=6, port=40001, until_rtp=False, on_rtp=None,
              until=lambda: False, rtcp=None):
    """Run an openssl DTLS client behind a relay that owns the ICE address.
    Returns the number of RTP/SRTCP packets the camera sent afterwards;
    on_rtp() is given each one, and until() ends it early. `rtcp` is sent to
    the camera about 200 times a second."""
    cam = ("127.0.0.1", UDP_PORT)
    up = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    up.bind(("127.0.0.1", port))
    down = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    down.bind(("127.0.0.1", port + 1))
    if not stun_ping(up, info):
        up.close()
        down.close()
        return -1
    cmd = ["openssl", "s_client", "-dtls1_2", "-connect", "127.0.0.1:%d" % (port + 1),
           "-use_srtp", "SRTP_AES128_CM_SHA1_80", "-quiet"]
    if cert:
        cmd += ["-cert", cert, "-key", key]
    ossl = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                            stderr=subprocess.STDOUT)
    peer = None
    rtp = 0
    end = time.time() + seconds
    last_stun = time.time()
    while time.time() < end:
        if rtcp:
            up.sendto(rtcp, cam)
        r, _, _ = select.select([up, down], [], [], 0.005 if rtcp else 0.2)
        for s in r:
            data, src = s.recvfrom(4096)
            if s is down:
                peer = src
                up.sendto(data, cam)
            elif 20 <= data[0] <= 25:
                if peer:
                    down.sendto(data, peer)
            elif 128 <= data[0] <= 191:
                rtp += 1
                if on_rtp:
                    on_rtp(data)
        if until() or (until_rtp and rtp):
            break
        if time.time() - last_stun > 2:
            up.sendto(stun_request(info["ufrag"], info["pwd"])[0], cam)
            last_stun = time.time()
    ossl.kill()
    ossl.wait()
    up.close()
    down.close()
    return rtp


# ── fake WebSocket tracker ──

def ws_frame(payload):
    n = len(payload)
    if n < 126:
        return bytes([0x81, n]) + payload
    return bytes([0x81, 126]) + struct.pack("!H", n) + payload


def ws_read(conn):
    def exact(n):
        d = b""
        while len(d) < n:
            c = conn.recv(n - len(d))
            if not c:
                raise OSError("closed")
            d += c
        return d
    hdr = exact(2)
    n = hdr[1] & 0x7F
    if n == 126:
        n = struct.unpack("!H", exact(2))[0]
    if hdr[1] & 0x80:
        mask = exact(4)
        data = bytearray(exact(n))
        for i in range(n):
            data[i] ^= mask[i % 4]
        return bytes(data)
    return exact(n)


def is_wire_id(v):
    """A 20-byte binary string, as trackers require for every identifier."""
    return isinstance(v, str) and len(v) == 20 and all(ord(c) < 256 for c in v)


class Tracker:
    """Accepts one camera at a time; `send(msg)` queues a frame for it and
    answers received from the camera land in `answers`. Like the public
    trackers it relays only an offer's or answer's type and sdp, and notes in
    `bad_ids` any message whose identifiers are not 20-byte binary strings."""

    def __init__(self, cert, key):
        self.ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        self.ctx.load_cert_chain(cert, key)
        self.ls = socket.socket()
        self.ls.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.ls.bind(("127.0.0.1", TRACKER_PORT))
        self.ls.listen(4)
        self.ls.settimeout(0.5)
        self.stop_ev = threading.Event()
        self.conn = None
        self.connected = threading.Event()
        self.accepted = 0
        self.announce = None
        self.answers = []
        self.bad_ids = []
        self.lock = threading.Lock()
        self.t = threading.Thread(target=self.run, daemon=True)
        self.t.start()

    def run(self):
        while not self.stop_ev.is_set():
            try:
                raw, _ = self.ls.accept()
            except socket.timeout:
                continue
            self.accepted += 1
            try:
                conn = self.ctx.wrap_socket(raw, server_side=True)
                req = b""
                while b"\r\n\r\n" not in req:
                    req += conn.recv(1024)
                conn.sendall(b"HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\n\r\n")
                self.announce = json.loads(ws_read(conn))
                self.check_ids(self.announce, ("info_hash", "peer_id"))
                self.conn = conn
                self.connected.set()
                conn.settimeout(0.5)
                while not self.stop_ev.is_set():
                    try:
                        msg = ws_read(conn)
                    except socket.timeout:
                        continue
                    m = json.loads(msg)
                    if "answer" in m:
                        self.check_ids(m, ("info_hash", "peer_id", "to_peer_id", "offer_id"))
                        m["answer"] = {k: m["answer"][k] for k in ("type", "sdp")
                                       if k in m["answer"]}
                    with self.lock:
                        self.answers.append(m)
            except (OSError, ssl.SSLError, ValueError):
                pass
            self.connected.clear()

    def check_ids(self, m, fields):
        for f in fields:
            if not is_wire_id(m.get(f)):
                self.bad_ids.append("%s=%r" % (f, m.get(f)))

    def send(self, obj):
        if "offer" in obj:
            obj = dict(obj, offer={k: obj["offer"][k] for k in ("type", "sdp")})
        with self.lock:
            self.conn.sendall(ws_frame(json.dumps(obj).encode()))

    def wait_answers(self, n, timeout):
        end = time.time() + timeout
        while time.time() < end:
            with self.lock:
                if len(self.answers) >= n:
                    return True
            time.sleep(0.1)
        return False

    def close(self):
        self.stop_ev.set()
        self.t.join(5)
        self.ls.close()


def auth_tag(key, direction, offer_id, sdp):
    """HMAC-SHA256(key, dir \\n hex(offer_id bytes) \\n sdp-without-the-tag-line)"""
    oid_hex = offer_id.encode("latin-1").hex()
    msg = (direction + "\n" + oid_hex + "\n" + sdp).encode()
    return hmac.new(key.encode(), msg, hashlib.sha256).hexdigest()


def new_offer_id():
    return os.urandom(20).decode("latin-1")


def wt_offer(key, offer_id, sdp, auth="good", stream=None):
    if stream is not None:
        sdp += "a=x-raptor-stream:%d\r\n" % stream
    if auth == "good":
        sdp += "a=x-raptor-auth:%s\r\n" % auth_tag(key, "offer", offer_id, sdp)
    elif auth == "wrong":
        sdp += "a=x-raptor-auth:%s\r\n" % auth_tag("not-the-key", "offer", offer_id, sdp)
    return {"action": "announce", "peer_id": "-PY0001-" + "p" * 12, "offer_id": offer_id,
            "offer": {"type": "offer", "sdp": sdp}}


def answer_tag_ok(key, offer_id, sdp):
    m = re.search(r"a=x-raptor-auth:([0-9a-f]{64})\r\n", sdp)
    if not m:
        return False
    rest = sdp[:m.start()] + sdp[m.end():]
    return hmac.compare_digest(m.group(1), auth_tag(key, "answer", offer_id, rest))


def wt_effective_key(cfg):
    """rwd's share key for a configured one: 4 characters XOR-folded from it, '_', the key"""
    fold = [0x5a, 0xa5, 0x3c, 0xc3]
    for i, c in enumerate(cfg.encode()):
        fold[i & 3] ^= c
    cs = "abcdefghijklmnopqrstuvwxyz0123456789"
    return "".join(cs[f % 36] for f in fold) + "_" + cfg


def wt_extra(tls_verify="false", key="viewerkey-123"):
    return ("[webtorrent]\nenabled = true\ntracker = wss://127.0.0.1:%d\n"
            "stun_server = 127.0.0.1\nstun_port = 3479\ntls_verify = %s\nshare_key = %s\n"
            % (TRACKER_PORT, tls_verify, key))


def wait_log(d, text, timeout=10):
    """The daemon logs after it acts; under TSan that can trail the reply by seconds."""
    end = time.time() + timeout
    while time.time() < end:
        if text in d.logtext():
            return True
        time.sleep(0.2)
    return False


def share_key(d, timeout=10):
    end = time.time() + timeout
    while time.time() < end:
        m = re.search(r"share URL: \S+#key=(\S+)", d.logtext())
        if m:
            return m.group(1)
        time.sleep(0.2)
    return None


# ── scenarios ──

def scenario_dtls():
    print("DTLS peer certificate is pinned to the offer fingerprint")
    good_cert, good_key, good_fp = make_cert("peer-good")
    other_cert, other_key, _ = make_cert("peer-other")

    d = Daemon("dtls-nocert")
    st, info = whip(offer(fp=good_fp))
    rtp = dtls_peer(info)
    log = d.logtext()
    check("no certificate: no SRTP stack", "SRTP stack ready" not in log)
    check("no certificate: refusal logged", "peer presented no certificate" in log)
    check("no certificate: no media", rtp == 0, "rtp=%s" % rtp)
    d.stop()

    d = Daemon("dtls-wrong")
    st, info = whip(offer(fp=good_fp))
    rtp = dtls_peer(info, other_cert, other_key)
    log = d.logtext()
    check("wrong certificate: no SRTP stack", "SRTP stack ready" not in log)
    check("wrong certificate: mismatch logged", "peer fingerprint mismatch" in log)
    check("wrong certificate: no media", rtp == 0, "rtp=%s" % rtp)
    d.stop()

    d = Daemon("dtls-right")
    st, info = whip(offer(fp=good_fp))
    rtp = dtls_peer(info, good_cert, good_key, seconds=12, until_rtp=True)
    log = d.logtext()
    check("matching certificate: fingerprint verified", "peer fingerprint verified" in log)
    check("matching certificate: SRTP stack up", "SRTP stack ready" in log)
    check("matching certificate: media flows", rtp > 0, "rtp=%s" % rtp)
    d.stop()


def scenario_cors():
    print("cross-origin access only with credentials")
    d = Daemon("cors-open")
    st, hdrs, _ = http_request("OPTIONS", "/whip")
    check("no credentials: no CORS on preflight", "access-control-allow-origin" not in hdrs)
    st, hdrs, _ = http_request("POST", "/whip", offer())
    check("no credentials: no CORS on POST", "access-control-allow-origin" not in hdrs)
    d.stop()
    d = Daemon("cors-auth", auth="username = u\npassword = p")
    st, hdrs, _ = http_request("OPTIONS", "/whip")
    check("credentials: CORS offered", hdrs.get("access-control-allow-origin") == "*")
    st, hdrs, _ = http_request("POST", "/whip", offer())
    check("credentials: unauthenticated POST refused", st == 401)
    d.stop()


def scenario_wt_auth(cert, key):
    print("WebTorrent offers must carry the share key, in tracker wire form")
    tr = Tracker(cert, key)
    d = Daemon("wt-auth", extra=wt_extra())
    sk = share_key(d)
    check("share key announced", sk is not None)
    check("camera reached the tracker", tr.connected.wait(10))
    ann = tr.announce or {}
    check("announce ids are 20-byte binary strings", not tr.bad_ids, ", ".join(tr.bad_ids))
    want_ih = hashlib.sha256(("raptor:" + (sk or "")).encode()).digest()[:20].decode("latin-1")
    check("info_hash is SHA-256(raptor:key) cut to 20 bytes", ann.get("info_hash") == want_ih)
    check("peer_id is Azureus-style -RP0001-",
          str(ann.get("peer_id", "")).startswith("-RP0001-"))

    sdp = offer(ufrag="wtpeer")
    tr.send(wt_offer(sk, new_offer_id(), sdp, auth="none"))
    check("offer without auth gets no answer", not tr.wait_answers(1, 3))
    check("missing auth logged", wait_log(d, "not authenticated with the share key"))
    tr.send(wt_offer(sk, new_offer_id(), sdp, auth="wrong"))
    check("offer with a wrong key gets no answer", not tr.wait_answers(1, 3))
    tr.send(wt_offer(sk, "s0_" + "x" * 10, sdp))
    check("13-character offer_id gets no answer", not tr.wait_answers(1, 3))
    check("bad offer_id logged", wait_log(d, "offer_id is not a 20-byte binary string"))

    oid = new_offer_id()
    good = wt_offer(sk, oid, sdp, stream=1)
    tr.send(good)
    check("authenticated offer is answered", tr.wait_answers(1, 5))
    if tr.answers:
        a = tr.answers[0]
        check("answer ids are 20-byte binary strings", not tr.bad_ids, ", ".join(tr.bad_ids))
        check("answer echoes the offer_id", a.get("offer_id") == oid)
        check("answer's SDP proves the camera knows the key",
              answer_tag_ok(sk, oid, a["answer"]["sdp"]))
    check("stream chosen in the SDP is served", wait_log(d, "(stream 1)"))
    tr.send(good)
    check("replayed offer is not answered twice", not tr.wait_answers(2, 3))
    check("replay logged", wait_log(d, "offer_id already used"))
    check("daemon healthy", d.alive() and d.sanitizer_report() is None, str(d.sanitizer_report()))
    d.stop()
    tr.close()


def scenario_wt_nul(cert, key):
    """Ids are 20 random bytes, so 1 in 13 holds a 0x00. cJSON strings end at
    a NUL: rwd used to announce a truncated info_hash (the room a viewer can
    never find) and drop offers whose offer_id held one. The share key here
    hashes to an info_hash that starts with 0x00."""
    print("WebTorrent ids holding 0x00 bytes travel whole")
    # rwd prefixes a configured key with 4 characters folded from it; this
    # one's effective key hashes to an info_hash starting with 0x00
    cfg = "nulkey-0619"
    sk_want = wt_effective_key(cfg)
    want_ih = hashlib.sha256(("raptor:" + sk_want).encode()).digest()[:20].decode("latin-1")
    check("the test key's info_hash starts with 0x00", want_ih[:1] == "\x00")
    tr = Tracker(cert, key)
    d = Daemon("wt-nul", extra=wt_extra(key=cfg))
    sk = share_key(d)
    check("share key is the folded configured key", sk == sk_want, "%r" % sk)
    check("camera reached the tracker", tr.connected.wait(10))
    ann = tr.announce or {}
    check("announced info_hash is all 20 bytes, 0x00 included",
          ann.get("info_hash") == want_ih, repr(ann.get("info_hash")))

    oid = "\x00" + os.urandom(9).decode("latin-1") + "\x00" + os.urandom(8).decode("latin-1") + "\x00"
    pid = "-PY0001-\x00" + "q" * 11
    msg = wt_offer(sk, oid, offer(ufrag="nulpeer"))
    msg["peer_id"] = pid
    tr.send(msg)
    check("offer whose offer_id holds 0x00 is answered", tr.wait_answers(1, 5),
          d.logtext()[-300:])
    if tr.answers:
        a = tr.answers[0]
        check("answer ids are 20-byte binary strings", not tr.bad_ids, ", ".join(tr.bad_ids))
        check("answer echoes the offer_id, 0x00 bytes included", a.get("offer_id") == oid,
              repr(a.get("offer_id")))
        check("answer's to_peer_id is the viewer's, 0x00 included", a.get("to_peer_id") == pid,
              repr(a.get("to_peer_id")))
        check("answer's info_hash is all 20 bytes", a.get("info_hash") == want_ih)
        check("answer's SDP proves the camera knows the key",
              answer_tag_ok(sk, oid, a["answer"]["sdp"]))
    check("daemon healthy", d.alive() and d.sanitizer_report() is None, str(d.sanitizer_report()))
    d.stop()
    tr.close()


def scenario_wt_tls(cert, key):
    print("WebTorrent tracker TLS fails closed")
    tr = Tracker(cert, key)
    sh("mount", "-t", "tmpfs", "none", "/etc/ssl/certs")
    try:
        d = Daemon("wt-nocabundle", extra=wt_extra(tls_verify="true"))
        end = time.time() + 20
        while time.time() < end and "refusing unverified" not in d.logtext():
            time.sleep(0.3)
        log = d.logtext()
        check("missing CA bundle refuses the connection", "refusing unverified tracker TLS" in log)
        check("the tracker never got a TLS session or announce", tr.announce is None)
        d.stop()
    finally:
        sh("umount", "/etc/ssl/certs")
    tr.close()


def scenario_wt_key():
    print("WebTorrent share key length")
    d = Daemon("wt-shortkey", extra=wt_extra(key="abc1234"))
    time.sleep(2)
    log = d.logtext()
    check("7-character key rejected", "share_key must be at least 8 characters" in log)
    d.stop()


def scenario_wt_race(cert, key):
    print("WebTorrent offers racing WHIP posts")
    tr = Tracker(cert, key)
    d = Daemon("wt-race", maxc=1, extra=wt_extra())
    sk = share_key(d)
    tr.connected.wait(10)
    cands = "".join("a=candidate:%d 1 UDP 2122260223 127.0.0.1 %d typ host\r\n" % (i, 41000 + i)
                    for i in range(16))
    stop = threading.Event()

    def poster():
        body = offer(ufrag="whip").encode()
        req = (b"POST /whip HTTP/1.1\r\nHost: x\r\nContent-Type: application/sdp\r\n"
               b"Content-Length: %d\r\n\r\n" % len(body)) + body
        while not stop.is_set():
            try:
                s = socket.create_connection(("127.0.0.1", HTTP_PORT), timeout=3)
                s.sendall(req)
                s.recv(8192)
                s.close()
            except OSError:
                time.sleep(0.05)

    ths = [threading.Thread(target=poster, daemon=True) for _ in range(2)]
    for t in ths:
        t.start()
    n = 0
    end = time.time() + 25
    while time.time() < end and d.alive():
        n += 1
        oid = new_offer_id()
        try:
            tr.send(wt_offer(sk, oid, offer(ufrag="wt%d" % n, cands=cands)))
        except OSError:
            break
        time.sleep(0.02)
    stop.set()
    for t in ths:
        t.join(5)
    alive = d.alive()
    d.stop()
    rep = d.sanitizer_report()
    check("no use-after-free under concurrent offers", alive and rep is None,
          (rep or "rwd died")[:600])
    tr.close()


def stun_rate(info, seconds):
    """Fraction of STUN checks (one per 250 ms) the media loop answers."""
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.bind(("127.0.0.1", 0))
    ok = n = 0
    end = time.time() + seconds
    while time.time() < end:
        t0 = time.time()
        ok += stun_ping(sock, info, timeout=0.25)
        n += 1
        time.sleep(max(0, 0.25 - (time.time() - t0)))
    sock.close()
    return ok / max(n, 1)


def hold_connections(stop, tls_drip=False, body_drip=False):
    """Keep stalled signaling connections open until stop is set."""
    socks = []
    while not stop.is_set():
        try:
            s = socket.create_connection(("127.0.0.1", HTTP_PORT), timeout=2)
            if body_drip:
                s.sendall(b"POST /whip HTTP/1.1\r\nHost: x\r\nContent-Type: application/sdp\r\n"
                          b"Content-Length: 16000\r\n\r\nv=0\r\n")
            if tls_drip:
                s.sendall(b"\x16\x03\x01")
            socks.append(s)
        except OSError:
            pass
        for s in socks:
            try:
                if body_drip:
                    s.send(b"a")
                elif tls_drip:
                    s.send(b"\x02")
            except OSError:
                pass
        time.sleep(0.4)
    for s in socks:
        s.close()


def scenario_stall():
    print("a stalled signaling connection does not stop media")
    for name, https, kw in (("tls-idle", True, {}), ("tls-drip", True, {"tls_drip": True}),
                            ("body-drip", False, {"body_drip": True})):
        d = Daemon("stall-" + name, https=https)
        st, info = whip(offer(ufrag="viewer"), tls=https)
        check(name + ": viewer session created", st == 201, "status %s" % st)
        if st != 201:
            d.stop()
            continue
        base = stun_rate(info, 2)
        stop = threading.Event()
        t = threading.Thread(target=hold_connections, args=(stop,), kwargs=kw)
        t.start()
        under = stun_rate(info, 8)
        stop.set()
        t.join()
        check(name + ": STUN answered before the attack", base >= 0.9, "%.2f" % base)
        check(name + ": STUN answered during the attack", under >= 0.9, "%.2f" % under)
        time.sleep(6)  # the stalled requests' deadline
        st2, _ = whip(offer(ufrag="after"), tls=https)
        check(name + ": signaling serves again afterwards", st2 == 201, "status %s" % st2)
        check(name + ": rwd alive, no sanitizer report",
              d.alive() and not d.sanitizer_report())
        d.stop()
    log = open(os.path.join(WORK, "stall-tls-idle.rwd.log"), errors="replace").read()
    check("busy workers are logged once", log.count("requests in progress") >= 1)


def scenario_missing_cert():
    print("no usable certificate: serve nothing, and say so in the exit status")
    conf = os.path.join(WORK, "nocert.conf")
    log = os.path.join(WORK, "nocert.rwd.log")
    with open(conf, "w") as f:
        f.write("[webrtc]\nenabled = true\nudp_port = %d\nhttp_port = %d\n"
                "cert = %s/missing.pem\nkey = %s/missing.key\nlocal_ip = 127.0.0.1\n\n"
                "[log]\nlevel = warn\n" % (UDP_PORT, HTTP_PORT, WORK, WORK))
    rings = subprocess.Popen([os.path.join(OUT, "create_rings")], stdout=subprocess.DEVNULL,
                             stderr=subprocess.STDOUT)
    time.sleep(1.0)
    proc = subprocess.Popen([os.path.join(OUT, "rwd"), "-c", conf, "-f"],
                            stdout=open(log, "w"), stderr=subprocess.STDOUT)
    listened = False
    end = time.time() + 8
    while time.time() < end and proc.poll() is None:
        try:
            socket.create_connection(("127.0.0.1", HTTP_PORT), timeout=0.3).close()
            listened = True
            break
        except OSError:
            time.sleep(0.2)
    try:
        rc = proc.wait(5)
    except subprocess.TimeoutExpired:
        proc.kill()
        rc = proc.wait()
    rings.terminate()
    rings.wait()
    text = open(log, errors="replace").read()
    check("missing certificate: nothing listens", not listened)
    check("missing certificate: the start fails with a non-zero status", rc not in (0, None),
          "rc=%s" % rc)
    check("missing certificate: the reason is logged", "DTLS init failed" in text, text[-300:])


def scenario_old_region():
    """With [ring] refmode the frames are in /dev/shm/rss_enc_<ring>, and rvd
    makes that file anew when it restarts an encoder. A reader that keeps the
    old one mapped keeps its memory from the system."""
    print("rvd's old frame regions are not kept without a viewer")
    cert, key, fp = make_cert("peer-region")
    conf = os.path.join(WORK, "region.conf")
    log = os.path.join(WORK, "region.rwd.log")
    with open(conf, "w") as f:
        f.write("[sensor]\nmodel = gc2053\nname = gc2053\ni2c_addr = 0x37\n\n"
                "[stream0]\nwidth = 1920\nheight = 1080\nfps = 25\nbitrate = 2000000\n"
                "codec = h264\ngop = 500\n\n"
                "[stream1]\nwidth = 640\nheight = 360\nfps = 25\nbitrate = 500000\n"
                "codec = h264\ngop = 500\n\n"
                "[ring]\nrefmode = true\n\n"
                "[webrtc]\nenabled = true\nudp_port = %d\nhttp_port = %d\nmax_clients = 2\n"
                "cert = %s\nkey = %s\nlocal_ip = 127.0.0.1\nhttps = false\n\n"
                "[log]\nlevel = debug\n" % (UDP_PORT, HTTP_PORT, cert, key))
    env = dict(os.environ, RSS_MOCK_FRAMESOURCE="1",
               ASAN_OPTIONS="abort_on_error=0:detect_leaks=1:halt_on_error=1")
    procs = {}
    ports = iter(range(40001, 40100, 10))

    def start(name, out):
        procs[name] = subprocess.Popen([os.path.join(OUT, name), "-c", conf, "-f", "-d"],
                                       stdout=out, stderr=subprocess.STDOUT, env=env)

    def text():
        with open(log, errors="replace") as f:
            return f.read()

    def wait_for(cond, timeout=10):
        end = time.time() + timeout
        while not cond() and time.time() < end:
            time.sleep(0.05)
        return cond()

    def regions():
        """The frame regions rwd has mapped: (current, deleted)"""
        with open("/proc/%d/maps" % procs["rwd"].pid) as f:
            maps = [line for line in f if "/rss_enc_" in line]
        old = sum("(deleted)" in line for line in maps)
        return len(maps) - old, old

    def region_files():
        return {os.stat("/dev/shm/" + f).st_ino for f in os.listdir("/dev/shm")
                if f.startswith("rss_enc_")}

    def replaced(act):
        """Do act(), and wait until both region files are new ones"""
        before = region_files()
        act()
        return wait_for(lambda: len(region_files() - before) == 2
                        and not region_files() & before, 20)

    def rvd_ctl(*cmd):
        sh("timeout", "20", os.path.join(OUT, "raptorctl"), "rvd", *cmd)

    def restart():
        return replaced(lambda: rvd_ctl("osd-restart"))

    def next_rvd(stop):
        def act():
            stop(procs["rvd"])
            procs["rvd"].wait()
            start("rvd", rvd_log)
        return replaced(act)

    def viewer(stream, until_rtp=True):
        st, hdrs, body = http_request("POST", "/whip?stream=%d" % stream, offer(fp=fp))
        if st != 201:
            return 0
        info = {"ufrag": re.search(r"a=ice-ufrag:(\S+)", body).group(1),
                "pwd": re.search(r"a=ice-pwd:(\S+)", body).group(1)}
        rtp = dtls_peer(info, cert, key, 15, next(ports), until_rtp)
        http_request("DELETE", "/whip/" + hdrs["location"].rsplit("/", 1)[1])
        return rtp

    def watch():
        """A viewer of main who stays 15 seconds, and whether they have video"""
        seen = len(text())
        t = threading.Thread(target=viewer, args=(0, False))
        t.start()
        return t, wait_for(lambda: "client[0] keyframe" in text()[seen:])

    rvd_log = open(os.path.join(WORK, "region.rvd.log"), "w")
    rwd_log = open(log, "w")
    try:
        start("rvd", rvd_log)
        wait_for(lambda: os.path.exists("/dev/shm/rss_ring_sub"), 20)
        start("rwd", rwd_log)
        wait_for(lambda: "video reader[1] started" in text(), 20)
        check("nobody watches: no region mapped", wait_for(lambda: regions() == (0, 0)),
              "%d current, %d old" % regions())
        done = restart()
        check("encoder restart: no old region mapped",
              done and wait_for(lambda: regions() == (0, 0), 3),
              "restarted: %s, %d current, %d old" % ((done,) + regions()))

        # The keyframe interval is 20 s: these need the one they ask for, the
        # second and third within the two seconds between a reader's requests
        took = []
        for stream in (0, 1, 0, 0):
            t0 = time.time()
            rtp = viewer(stream)
            took.append(round(time.time() - t0, 1) if rtp > 0 else None)
        check("viewers who come later have video at once",
              None not in took and max(took) < 6, "first packet after %s s" % took)
        check("the viewers have left: no region mapped", wait_for(lambda: regions() == (0, 0)),
              "%d current, %d old" % regions())

        t, video = watch()
        watched = regions()
        done = restart()
        alone = wait_for(lambda: regions() == (1, 0), 5)
        check("a viewer on main across a restart: main's new region alone is mapped",
              video and watched == (1, 0) and done and alone,
              "video: %s, restarted: %s, before %s, after %s" % (video, done, watched, regions()))
        t.join()

        # rwd sees H.265 with one viewer, and H.264 with the next
        rvd_ctl("set-codec", "0", "h265")
        viewer(0)
        rvd_ctl("set-codec", "0", "h264")
        rtp = viewer(0)
        check("a codec that changed while nobody watched: the next viewer has video",
              rtp > 0 and "disconnecting WebRTC client" not in text(), "rtp=%s" % rtp)

        for how, stop in (("killed", subprocess.Popen.kill),
                          ("stopped", subprocess.Popen.terminate)):
            done = next_rvd(stop)
            rtp = viewer(0)
            check("rvd %s and started again: the next viewer has video" % how,
                  done and rtp > 0, "started: %s, rtp=%s" % (done, rtp))

        t, video = watch()
        with open(conf) as f:
            was = f.read()
        with open(conf, "w") as f:
            f.write(was.replace("codec = h264", "codec = h265", 1))
        done = next_rvd(subprocess.Popen.terminate)
        check("rvd comes back with another codec: the viewer who watches is disconnected",
              video and done and wait_for(lambda: "disconnecting WebRTC client" in text()),
              "video: %s, started: %s" % (video, done))
        t.join()
        check("rwd and rvd run on", all(p.poll() is None for p in procs.values()), text()[-600:])
    finally:
        for p in procs.values():
            p.terminate()
            try:
                p.wait(10)
            except subprocess.TimeoutExpired:
                p.kill()
                p.wait()
        rvd_log.close()
        rwd_log.close()
    with open(rvd_log.name, errors="replace") as f:
        logs = text() + f.read()
    check("rvd's old regions: no sanitizer report", "ERROR: AddressSanitizer" not in logs,
          logs[-600:])


def scenario_idle_close():
    """The video reader closes a ring that stands still while somebody watches.
    The main thread asks for keyframes through the same ring when a client
    does. ThreadSanitizer reports the pointer in any run if one of them has no
    lock; AddressSanitizer sees the ring only if a request falls into the few
    microseconds of a close."""
    print("a ring that stands still is closed while its viewer asks for keyframes")
    cert, key, fp = make_cert("peer-idle")
    conf = os.path.join(WORK, "idle.conf")
    log = os.path.join(WORK, "idle.rwd.log")
    with open(conf, "w") as f:
        f.write("[sensor]\nmodel = gc2053\nname = gc2053\ni2c_addr = 0x37\n\n"
                "[webrtc]\nenabled = true\nudp_port = %d\nhttp_port = %d\nmax_clients = 2\n"
                "cert = %s\nkey = %s\nlocal_ip = 127.0.0.1\nhttps = false\n\n"
                "[log]\nlevel = debug\n" % (UDP_PORT, HTTP_PORT, cert, key))
    env = dict(os.environ, RSS_MOCK_FRAMESOURCE="1", TSAN_OPTIONS="halt_on_error=0:exitcode=0",
               ASAN_OPTIONS="abort_on_error=0:detect_leaks=1:halt_on_error=1")

    def text():
        with open(log, errors="replace") as f:
            return f.read()

    def wait_for(cond, timeout=20):
        end = time.time() + timeout
        while not cond() and time.time() < end:
            time.sleep(0.05)
        return cond()

    def start(name, out):
        return subprocess.Popen([os.path.join(OUT, name), "-c", conf, "-f", "-d"], stdout=out,
                                stderr=subprocess.STDOUT, env=env)

    with open(log, "w") as out:
        rvd = start("rvd", subprocess.DEVNULL)
        wait_for(lambda: os.path.exists("/dev/shm/rss_ring_main"))
        rwd = start("rwd", out)
    try:
        wait_for(lambda: "video reader[0] started" in text())
        time.sleep(1)
        _, info = whip(offer(fp=fp))
        pli = struct.pack("!BBH", 0x81, 206, 2) + b"\0" * 24
        got = []
        done = threading.Event()
        t = threading.Thread(target=dtls_peer, args=(info, cert, key, 60, 40201), kwargs={
            "on_rtp": got.append, "until": done.is_set, "rtcp": pli})
        t.start()
        video = wait_for(lambda: len(got) > 50, 10)
        rvd.send_signal(signal.SIGSTOP)
        closed = wait_for(lambda: text().count("idle, closing ring") >= 3, 10)
        rvd.send_signal(signal.SIGCONT)
        seen = len(got)
        check("idle ring: closed under a viewer, who has video again after",
              video and closed and wait_for(lambda: len(got) > seen + 50, 5),
              "video: %s, closed: %s, packets: %d, then %d" % (video, closed, seen, len(got)))
        done.set()
        t.join()
        check("idle ring: rwd runs on", rwd.poll() is None, text()[-600:])
    finally:
        rvd.send_signal(signal.SIGCONT)
        for p in (rwd, rvd):
            p.terminate()
            try:
                p.wait(10)
            except subprocess.TimeoutExpired:
                p.kill()
                p.wait()
    reports = re.split(r"(?=WARNING: ThreadSanitizer|ERROR: AddressSanitizer)", text())[1:]
    # Other flags of the threads race too: count the ring and its pointer
    bad = [r for r in reports if "AddressSanitizer" in r
           or re.search(r"#\d+ (rss_ring_close|rss_ring_request_idr) ", r)
           or any("video_rings" in linecache.getline(f, int(n))
                  for f, n in re.findall(r"#0 \S+ (\S+?):(\d+)", r))]
    check("idle ring: no race on it or its pointer", not bad, "".join(bad)[:1500])


def main():
    os.makedirs(WORK, exist_ok=True)
    cert, key, _ = make_cert("tracker")
    only = os.environ.get("RWD_ONLY", "").split(",")
    for sc in (scenario_dtls, scenario_cors, scenario_wt_key, scenario_stall,
               scenario_missing_cert):
        if only == [""] or sc.__name__[9:] in only:
            sc()
    for sc in (scenario_wt_auth, scenario_wt_nul, scenario_wt_tls, scenario_wt_race):
        if only == [""] or sc.__name__[9:] in only:
            sc(cert, key)
    if only == [""] or "old_region" in only:
        scenario_old_region()
    if only == [""] or "idle_close" in only:
        scenario_idle_close()
    print("%d passed, %d failed" % (PASS, len(FAILED)))
    for f in FAILED:
        print("  failed: " + f)
    sys.exit(1 if FAILED else 0)


if __name__ == "__main__":
    main()
