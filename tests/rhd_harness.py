#!/usr/bin/env python3
"""Client-handling harness for rhd, against the real daemon.

Runs inside the private user/mount/net namespace set up by test-rhd.sh.
The legs with 4K-sized snapshots, from cameras that encrypt slowly, run after
those listed here and say themselves what they are for.
Legs, in the order they run:
  https: a handshake that never finishes, a TLS client that stops reading
         a stream, one that stops reading a snapshot, and one that sends
         data while frames are being written to it
  http:  connections that never send a request while real clients arrive
"""
import json
import os
import re
import signal
import socket
import ssl
import subprocess
import sys
import threading
import time

OUT = os.environ.get("RHD_OUT", "asan-out")
WORK = os.environ.get("RHD_TEST_WORK", "/tmp/rhd-test")
RHD_BIN = os.environ.get("RHD_BIN", os.path.join(OUT, "rhd"))
PORT = 18080

PASS = 0
FAILED = []
ENV = dict(os.environ, ASAN_OPTIONS="abort_on_error=0:detect_leaks=1:halt_on_error=1",
           UBSAN_OPTIONS="print_stacktrace=1", TSAN_OPTIONS="halt_on_error=0")
SAN_MARKERS = ("ERROR: AddressSanitizer", "WARNING: ThreadSanitizer", "ERROR: LeakSanitizer",
               "runtime error:")


def check(name, ok, detail=""):
    global PASS
    if ok:
        PASS += 1
        print("  ok   " + name, flush=True)
    else:
        FAILED.append(name)
        print("  FAIL " + name + (" -- " + detail if detail else ""), flush=True)


def skip(name, why):
    print("  SKIP " + name + " -- " + why, flush=True)


def make_cert():
    cert = os.path.join(WORK, "rhd.pem")
    key = os.path.join(WORK, "rhd.key")
    subprocess.run(["openssl", "req", "-x509", "-newkey", "ec", "-pkeyopt",
                    "ec_paramgen_curve:prime256v1", "-nodes", "-days", "2", "-subj", "/CN=rhd",
                    "-keyout", key, "-out", cert], check=True, timeout=30,
                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    return cert, key


def slow_sockets(kbps):
    """Environment that makes rhd's writes to sockets take as long as encrypting
    them at kbps KB/s would: this host does it hundreds of times faster than a camera"""
    shim = os.path.join(WORK, "slow_socket_shim.so")
    if not os.path.exists(shim):
        src = os.path.join(os.path.dirname(os.path.abspath(__file__)), "slow_socket_shim.c")
        subprocess.run(["cc", "-shared", "-fPIC", "-O2", "-o", shim, src, "-ldl", "-lpthread"],
                       check=True, timeout=60)
    libs = subprocess.run(["ldd", RHD_BIN], capture_output=True, text=True).stdout
    san = re.search(r"=> (\S*lib[at]san\S*)", libs)  # wants to be the first one loaded
    return {"LD_PRELOAD": " ".join(([san.group(1)] if san else []) + [shim]),
            "SLOW_SOCKET_KBPS": str(kbps)}


class Rhd:
    def __init__(self, name, http_extra="", jpeg_kb=0):
        self.log = os.path.join(WORK, name + ".rhd.log")
        conf = os.path.join(WORK, name + ".conf")
        with open(conf, "w") as f:
            f.write("[log]\nlevel = debug\n\n[http]\nport = %d\nexif_timestamp = false\n"
                    "sign_snapshots = false\n%s\n" % (PORT, http_extra))
        rings = [os.path.join(OUT, "create_rings"), "--skip-video"]
        if jpeg_kb:
            rings += ["--jpeg-kb", str(jpeg_kb)]
        self.rings = subprocess.Popen(rings, stdout=subprocess.DEVNULL,
                                      stderr=subprocess.STDOUT, env=ENV)
        time.sleep(1.0)
        self.proc = subprocess.Popen([RHD_BIN, "-c", conf, "-f", "-d"],
                                     stdout=open(self.log, "w"), stderr=subprocess.STDOUT,
                                     env=self.env())
        deadline = time.time() + 20
        while time.time() < deadline:
            try:
                socket.create_connection(("127.0.0.1", PORT), timeout=0.5).close()
                break
            except OSError:
                time.sleep(0.2)
        else:
            self.stop()
            raise SystemExit("rhd did not start:\n" + self.logtext())
        time.sleep(0.5)

    def env(self):
        return ENV

    def logtext(self):
        with open(self.log, errors="replace") as f:
            return f.read()

    def stop(self):
        self.proc.terminate()
        try:
            self.proc.wait(15)
        except subprocess.TimeoutExpired:
            self.proc.kill()
            self.proc.wait()
        self.rings.terminate()
        self.rings.wait()
        return self.proc.returncode

    def sanitizer_report(self):
        text = self.logtext()
        for m in SAN_MARKERS:
            i = text.find(m)
            if i >= 0:
                return text[max(0, i - 200):i + 1800]
        return None


class SlowRhd(Rhd):
    def __init__(self, kbps, *args, **kwargs):
        self.kbps = kbps
        super().__init__(*args, **kwargs)

    def env(self):
        return dict(ENV, **slow_sockets(self.kbps))


def ctl(*args, timeout=5):
    """raptorctl rhd <args>; returns (parsed json or None, seconds taken)."""
    t0 = time.time()
    try:
        r = subprocess.run([os.path.join(OUT, "raptorctl"), "rhd", *args], capture_output=True,
                           timeout=timeout, env=ENV)
        out = r.stdout.decode(errors="replace")
    except subprocess.TimeoutExpired:
        return None, time.time() - t0
    try:
        return json.loads(out[out.index("{"):]), time.time() - t0
    except ValueError:
        return None, time.time() - t0


def client_count():
    r, _ = ctl("clients")
    return None if r is None else r.get("count")


def raw_conn(rcvbuf=None):
    s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    if rcvbuf:
        s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, rcvbuf)
    s.settimeout(5)
    s.connect(("127.0.0.1", PORT))
    return s


def tls_conn(rcvbuf=None):
    ctx = ssl.create_default_context()
    ctx.check_hostname = False
    ctx.verify_mode = ssl.CERT_NONE
    return ctx.wrap_socket(raw_conn(rcvbuf), server_hostname="rhd")


def tls_get(path, timeout=5):
    """One whole GET /snap over TLS; returns the status line, or the error."""
    try:
        s = tls_conn()
        s.settimeout(timeout)
        s.sendall(("GET %s HTTP/1.0\r\n\r\n" % path).encode())
        d = b""
        while b"\r\n" not in d:
            c = s.recv(4096)
            if not c:
                break
            d += c
        s.close()
        return d.split(b"\r\n")[0].decode(errors="replace")
    except (OSError, ssl.SSLError) as e:
        return "error: %s" % e


def count_frames(stamps, stop, s):
    try:
        while not stop.is_set():
            d = s.recv(65536)
            if not d:
                break
            stamps.append((time.time(), d.count(b"--raptorframe")))
    except (OSError, ssl.SSLError):
        pass


def frames_between(stamps, t0, t1):
    return sum(n for t, n in list(stamps) if t0 <= t <= t1)


def wait_for(fn, timeout, step=0.25):
    end = time.time() + timeout
    while time.time() < end:
        if fn():
            return True
        time.sleep(step)
    return fn()


def https_legs():
    print("-- https", flush=True)
    cert, key = make_cert()
    d = Rhd("https", "https = true\ncert = %s\nkey = %s\n" % (cert, key), jpeg_kb=100)

    # A ClientHello that never completes must not stop anyone else
    victim = tls_conn()
    victim.settimeout(5)
    victim.sendall(b"GET /mjpeg HTTP/1.0\r\n\r\n")
    stamps, stop = [], threading.Event()
    th = threading.Thread(target=count_frames, args=(stamps, stop, victim), daemon=True)
    th.start()
    time.sleep(2)
    hello = b"\x16\x03\x01\x02\x00\x01\x00\x01\xfc\x03\x03"
    attackers = [raw_conn() for _ in range(3)]
    t0 = time.time()
    for i, b in enumerate(hello):
        for a in attackers:
            try:
                a.sendall(bytes([b]))
            except OSError:
                pass
        if i == 3:
            _, took = ctl("status")
            check("status answers while 3 handshakes dribble (%.1fs)" % took, took < 2.0)
            line = tls_get("/snap", timeout=4)
            check("a real TLS client is served while 3 handshakes dribble (%s)" % line,
                  line.startswith("HTTP/1.1 200"))
        time.sleep(0.8)
    t1 = time.time()
    got = frames_between(stamps, t0 + 0.5, t1)
    check("MJPEG stream keeps flowing while handshakes dribble (%d frames in %.1fs)"
          % (got, t1 - t0), got >= 3)
    for a in attackers:
        a.close()
    stop.set()
    victim.close()
    th.join(5)

    # Handshakes that hold every slot give way to a real client
    held = [raw_conn() for _ in range(8)]
    time.sleep(1.5)
    line = tls_get("/snap", timeout=4)
    check("a real TLS client is served while 8 handshakes hold the slots (%s)" % line,
          line.startswith("HTTP/1.1 200"))
    for a in held:
        a.close()
    check("the slots come back once the handshakes are gone",
          wait_for(lambda: client_count() == 0, 8))

    # A stream client that stops reading is dropped, not waited for
    slow = tls_conn(rcvbuf=2048)
    slow.sendall(b"GET /mjpeg HTTP/1.0\r\n\r\n")
    check("stalled TLS stream client is dropped", wait_for(lambda: client_count() == 0, 25))
    slow.close()

    # So is one that stops reading a snapshot, and the loop runs meanwhile
    try:
        with open("/proc/sys/net/ipv4/tcp_wmem", "w") as f:
            f.write("4096 4096 16384")
        wmem = True
    except OSError:
        wmem = False
    if wmem:
        snap = tls_conn(rcvbuf=2048)
        snap.sendall(b"GET /snap HTTP/1.0\r\n\r\n")
        time.sleep(0.7)
        _, took = ctl("status")
        check("status answers while a snapshot client does not read (%.1fs)" % took, took < 1.0)
        check("snapshot client that does not read is dropped",
              wait_for(lambda: client_count() == 0, 10))
        snap.close()
    else:
        skip("snapshot client that does not read", "tcp_wmem not writable")

    # Data from a streaming client while its frames are written
    talker = tls_conn()
    talker.settimeout(5)
    talker.sendall(b"GET /mjpeg HTTP/1.0\r\n\r\n")
    stamps, stop = [], threading.Event()
    th = threading.Thread(target=count_frames, args=(stamps, stop, talker), daemon=True)
    th.start()
    t0 = time.time()
    try:
        while time.time() - t0 < 4:
            talker.sendall(b"x" * 64)
            time.sleep(0.02)
    except (OSError, ssl.SSLError):
        pass
    stop.set()
    talker.close()
    th.join(5)
    time.sleep(0.5)

    rc = d.stop()
    rep = d.sanitizer_report()
    check("no sanitizer report from the https daemon", rep is None, rep or "")
    check("https daemon exits cleanly (rc=%s)" % rc, rc == 0)


def failclosed_legs():
    """https = true with no usable certificate: serve nothing rather than plaintext."""
    print("-- https without a usable certificate", flush=True)
    conf = os.path.join(WORK, "failclosed.conf")
    log = os.path.join(WORK, "failclosed.rhd.log")
    with open(conf, "w") as f:
        f.write("[log]\nlevel = warn\n\n[http]\nport = %d\nhttps = true\n"
                "cert = %s/missing.pem\nkey = %s/missing.key\nusername = u\npassword = p\n"
                % (PORT, WORK, WORK))
    proc = subprocess.Popen([RHD_BIN, "-c", conf, "-f"], stdout=open(log, "w"),
                            stderr=subprocess.STDOUT, env=ENV)
    listened = False
    end = time.time() + 8
    while time.time() < end and proc.poll() is None:
        try:
            socket.create_connection(("127.0.0.1", PORT), timeout=0.3).close()
            listened = True
            break
        except OSError:
            time.sleep(0.2)
    try:
        rc = proc.wait(5)
    except subprocess.TimeoutExpired:
        proc.kill()
        rc = proc.wait()
    text = open(log, errors="replace").read()
    check("rhd refuses to start", rc not in (0, None) and not listened, "rc=%s listened=%s" % (rc, listened))
    check("the reason is logged", "refusing to serve HTTP in the clear" in text, text[-300:])


def fetch(path, ver=None, rcvbuf=None, chunk=65536):
    """The body of one GET, over TLS of version ver if given: (body, its Content-Length)"""
    s = raw_conn(rcvbuf)
    if ver:
        ctx = ssl.create_default_context()
        ctx.check_hostname = False
        ctx.verify_mode = ssl.CERT_NONE
        ctx.minimum_version = ctx.maximum_version = ver
        s = ctx.wrap_socket(s, server_hostname="rhd")
    s.sendall(("GET %s HTTP/1.0\r\n\r\n" % path).encode())
    d = bytearray()
    try:
        while True:
            got = s.recv(chunk)
            if not got:
                break
            d += got
    except (OSError, ssl.SSLError):
        pass
    s.close()
    head, _, body = bytes(d).partition(b"\r\n\r\n")
    m = re.search(rb"Content-Length: (\d+)", head)
    return body, int(m.group(1)) if m else -1


def big_picture_legs(tls):
    """A snapshot the size of a 4K one, from a camera that sends 4 MB/s, leaves in
    many steps: it arrives whole, also where the socket keeps filling up, and holds up
    neither itself nor the sound."""
    print("-- %s, 1.2 MB pictures" % ("https" if tls else "http"), flush=True)
    conf = ""
    if tls:
        conf = "https = true\ncert = %s\nkey = %s\n" % make_cert()
    d = SlowRhd(4000, "big-" + ("https" if tls else "http"), conf, jpeg_kb=1200)
    vers = [ssl.TLSVersion.TLSv1_2, ssl.TLSVersion.TLSv1_3] if tls else [None]

    listener = tls_conn() if tls else raw_conn()
    listener.sendall(b"GET /audio HTTP/1.0\r\n\r\n")
    sound, stop = [], threading.Event()

    def listen():
        try:
            while not stop.is_set():
                got = listener.recv(65536)
                if not got:
                    break
                sound.append((time.time(), len(got)))
        except (OSError, ssl.SSLError):
            pass

    th = threading.Thread(target=listen, daemon=True)
    th.start()
    time.sleep(1)
    for ver in vers:
        name = ver.name if ver else "plain"
        body, want = fetch("/snap", ver)
        check("%s: a snapshot arrives whole (%d of %d bytes)" % (name, len(body), want),
              want > 1200000 and len(body) == want and body.endswith(b"\xff\xd9"))
        ok, sizes = True, []
        for chunk in (1000, 5000, 20000):
            body2, want = fetch("/snap", ver, rcvbuf=4096, chunk=chunk)
            sizes.append(len(body2))
            ok = ok and body2 == body
        check("%s: so it does through a socket that keeps filling up (%s)" % (name, sizes), ok)
    t0, n0 = time.time(), sum(n for _, n in sound)
    for _ in range(10):
        fetch("/snap", vers[-1])
    took, got = time.time() - t0, sum(n for _, n in sound) - n0
    # 16 kHz L16, two frames of 20 ms every 40 ms at best
    check("the audio ring stays open beside snapshots",
          "audio ring idle" not in d.logtext(), d.logtext()[-600:])
    check("the sound goes on beside snapshots (%d bytes in %.1fs)" % (got, took),
          got > 0.7 * 32000 * took)

    # RAD restarts while three clients keep asking for snapshots
    def ask():
        while not stop.is_set():
            fetch("/snap", vers[-1])

    asking = [threading.Thread(target=ask, daemon=True) for _ in range(3)]
    for t in asking:
        t.start()
    time.sleep(1)
    d.rings.send_signal(signal.SIGUSR1)
    time.sleep(1)  # what was queued has arrived
    t0, n0 = time.time(), sum(n for _, n in sound)
    back = wait_for(lambda: sum(n for _, n in sound) - n0 > 32000, 8)
    check("the sound comes back beside snapshots when RAD has restarted (%.1fs)"
          % (time.time() - t0), back)
    stop.set()
    for t in asking:
        t.join(10)
    listener.close()
    th.join(5)

    viewer = tls_conn() if tls else raw_conn()
    viewer.sendall(b"GET /mjpeg?stream=1 HTTP/1.0\r\n\r\n")
    time.sleep(0.5)
    t0 = time.time()
    body2, want = fetch("/snap", vers[-1])
    took = time.time() - t0
    check("a snapshot beside an MJPEG viewer is whole, and in time (%d of %d bytes in %.1fs)"
          % (len(body2), want, took), body2 == body and took < 1.5)
    viewer.close()

    rc = d.stop()
    rep = d.sanitizer_report()
    check("no sanitizer report from the daemon", rep is None, rep or "")
    check("the daemon exits cleanly (rc=%s)" % rc, rc == 0)


def lost_ring_leg():
    """RVD restarts while two clients that read nothing keep a snapshot of jpeg0
    draining: whoever watches jpeg1 has pictures again soon after it is back"""
    print("-- https, RVD restarts beside stalled snapshots", flush=True)
    d = Rhd("lost", "https = true\ncert = %s\nkey = %s\n" % make_cert(), jpeg_kb=1200)
    pictures, stop = [], threading.Event()
    viewer = tls_conn()
    viewer.sendall(b"GET /mjpeg?stream=1 HTTP/1.0\r\n\r\n")

    def watch():
        try:
            while not stop.is_set():
                if b"raptorframe" in viewer.recv(65536):
                    pictures.append(time.time())
        except (OSError, ssl.SSLError):
            pass

    def stall():
        while not stop.is_set():
            try:
                s = tls_conn(rcvbuf=2048)
                s.sendall(b"GET /snap HTTP/1.0\r\n\r\n")
                stop.wait(4)
                s.close()
            except (OSError, ssl.SSLError):
                stop.wait(0.2)

    threads = [threading.Thread(target=f, daemon=True) for f in (watch, stall, stall)]
    for t in threads:
        t.start()
        time.sleep(1)
    before = len(pictures)
    d.rings.terminate()
    d.rings.wait()
    time.sleep(3)
    d.rings = subprocess.Popen(d.rings.args, stdout=subprocess.DEVNULL, stderr=subprocess.STDOUT,
                               env=ENV)
    t0 = time.time()
    back = wait_for(lambda: pictures and pictures[-1] > t0 + 0.2, 12)
    check("an MJPEG viewer has pictures again when RVD has restarted (%d before, %.1fs)"
          % (before, time.time() - t0), before > 0 and back)
    stop.set()
    viewer.close()
    for t in threads:
        t.join(10)
    rc = d.stop()
    rep = d.sanitizer_report()
    check("no sanitizer report from the daemon", rep is None, rep or "")
    check("the daemon exits cleanly (rc=%s)" % rc, rc == 0)


def slow_camera_leg():
    """A camera that takes longer than RHD_SEND_TIMEOUT_MS to encrypt one picture"""
    print("-- https, 1.2 MB pictures at 250 KB/s", flush=True)
    d = SlowRhd(250, "slow", "https = true\ncert = %s\nkey = %s\n" % make_cert(), jpeg_kb=1200)
    t0 = time.time()
    body, want = fetch("/snap", ssl.TLSVersion.TLSv1_3)
    check("a client that takes all it gets is not cut off (%d of %d bytes in %.1fs)"
          % (len(body), want, time.time() - t0), want > 1200000 and len(body) == want)
    rc = d.stop()
    rep = d.sanitizer_report()
    check("no sanitizer report from the daemon", rep is None, rep or "")
    check("the daemon exits cleanly (rc=%s)" % rc, rc == 0)


def http_legs():
    print("-- http", flush=True)
    d = Rhd("http")
    idle = [raw_conn() for _ in range(8)]
    time.sleep(1.5)
    check("8 idle connections hold every slot", client_count() == 8)
    t0 = time.time()
    s = raw_conn()
    s.sendall(b"GET /snap HTTP/1.0\r\n\r\n")
    first = b""
    try:
        first = s.recv(100)
    except OSError as e:
        first = str(e).encode()
    line = first.split(b"\r\n")[0].decode(errors="replace")
    check("a real client is served while 8 idle ones hold the slots (%s)" % line,
          line.startswith("HTTP/1.1 200"))
    s.close()
    check("the oldest idle connection was evicted for it",
          re.search(r"\[WARN *\] .*evicted", d.logtext()) is not None and closed(idle[0]))
    # Whoever is left is cut by the first-request deadline
    left = [c for c in idle if not closed(c)]
    for c in left:
        c.settimeout(8)
    ok = True
    for c in left:
        try:
            ok = ok and c.recv(10) == b""
        except OSError:
            ok = False
    took = time.time() - t0
    check("idle connections are cut within the first-request deadline (%.1fs)" % took,
          ok and took < 6.5)
    for c in idle:
        c.close()

    # A stream is not an idle connection, whatever its age
    stream = raw_conn()
    stream.sendall(b"GET /mjpeg HTTP/1.0\r\n\r\n")
    idle = [raw_conn() for _ in range(7)]
    time.sleep(1.5)
    s = raw_conn()
    s.sendall(b"GET /snap HTTP/1.0\r\n\r\n")
    line = s.recv(100).split(b"\r\n")[0].decode(errors="replace")
    st, _ = ctl("status")
    check("an MJPEG stream keeps its slot when a newcomer evicts an idle one (%s)" % line,
          line.startswith("HTTP/1.1 200") and st is not None and st.get("mjpeg") == 1)
    for c in idle + [s, stream]:
        c.close()

    rc = d.stop()
    rep = d.sanitizer_report()
    check("no sanitizer report from the http daemon", rep is None, rep or "")
    check("http daemon exits cleanly (rc=%s)" % rc, rc == 0)


def closed(c):
    c.settimeout(0.05)
    try:
        return c.recv(10) == b""
    except socket.timeout:
        return False
    except OSError:
        return True


def main():
    os.makedirs(WORK, exist_ok=True)
    which = sys.argv[1] if len(sys.argv) > 1 else "all"
    if which in ("all", "https"):
        https_legs()
    if which in ("all", "http"):
        http_legs()
    if which in ("all", "big"):
        big_picture_legs(True)
        big_picture_legs(False)
        lost_ring_leg()
        slow_camera_leg()
    if which in ("all", "failclosed"):
        failclosed_legs()
    print("%d passed, %d failed" % (PASS, len(FAILED)))
    for n in FAILED:
        print("  FAILED: " + n)
    sys.exit(1 if FAILED else 0)


if __name__ == "__main__":
    main()
