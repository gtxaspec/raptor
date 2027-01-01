#!/usr/bin/env python3
"""rvd restarts under the daemons that read its rings, each the real program
with a real client that stays: rwd (WebRTC), rsr (SRT), rsp (RTMP) and rhd
(MJPEG and snapshots).

Runs inside the private user/mount/net namespace set up by
test-video-restart.sh. rvd runs on the mock HAL. It is stopped cleanly, which
removes its rings, or killed, which leaves the ring files for the next rvd to
recreate the rings in. Either way the client's video has to come back.
"""
import http.client
import os
import re
import select
import shutil
import signal
import socket
import subprocess
import sys
import threading
import time

import rwd_harness as rwd

OUT = os.environ.get("VIDEO_OUT", "asan-out")
WORK = os.environ.get("VIDEO_TEST_WORK", "/tmp/video-test")
# TSan reports races on the flags of a client that connects or leaves, which
# have nothing to do with the rings: test-rwd.sh has the check for those
ENV = dict(os.environ, ASAN_OPTIONS="abort_on_error=0:detect_leaks=1:halt_on_error=1",
           UBSAN_OPTIONS="print_stacktrace=1", TSAN_OPTIONS="report_bugs=0",
           RSS_MOCK_FRAMESOURCE="1")
CONF = """[sensor]
model = gc2053
name = gc2053
i2c_addr = 0x37

[stream0]
width = 1920
height = 1080
fps = 25
bitrate = 2000000
codec = h264
gop = 500

[stream1]
width = 640
height = 360
fps = 25
bitrate = 500000
codec = h264
gop = 50

[ring]
refmode = true

[jpeg]
enabled = true
fps = 5

[audio]
enabled = false

%s
[log]
level = debug
"""
PASS = 0
FAILED = []
PROCS = []


def check(name, ok, detail=""):
    global PASS
    if ok:
        PASS += 1
        print("  ok   " + name, flush=True)
    else:
        FAILED.append(name)
        print("  FAIL " + name + (" -- " + detail if detail else ""), flush=True)


def wait_for(cond, seconds):
    end = time.time() + seconds
    while time.time() < end:
        if cond():
            return True
        time.sleep(0.05)
    return cond()


def spawn(name, conf, log):
    path = os.path.join(WORK, name + ".conf")
    with open(path, "w") as f:
        f.write(conf)
    with open(log, "a") as out:
        p = subprocess.Popen([os.path.join(OUT, name), "-c", path, "-f", "-d"], stdout=out,
                             stderr=out, env=ENV)
    PROCS.append(p)
    return p


def start_rvd(codec="h264", gop=500, on_demand=False, refmode=True, conf=CONF):
    """The GOP is longer than any wait here: no keyframe comes by itself"""
    conf = conf.replace("codec = h264", "codec = " + codec) % ""
    conf = conf.replace("gop = 500", "gop = %d" % gop)
    if not refmode:
        conf = conf.replace("refmode = true", "refmode = false\nmain_slots = 8")
    if on_demand:
        conf = conf.replace("[stream0]\n", "[stream0]\non_demand = true\n")
    p = spawn("rvd", conf, os.path.join(WORK, "rvd.log"))
    wait_for(lambda: os.path.exists("/dev/shm/rss_ring_main"), 20)
    return p


class Reader:
    """A daemon and its client; frames counts the video frames the client got"""
    section = ""
    step = 25

    def __init__(self):
        self.log = os.path.join(WORK, self.name + ".log")
        open(self.log, "w").close()
        self.frames = 0
        self.before()
        self.proc = spawn(self.name, CONF % self.section, self.log)
        self.connect()

    def before(self):
        pass

    def logtext(self):
        with open(self.log, errors="replace") as f:
            return f.read()

    def plays(self, seconds):
        n0 = self.frames
        return wait_for(lambda: self.frames - n0 >= self.step, seconds)

    def cpu(self, seconds):
        """The share of a core the daemon takes"""
        def ticks():
            with open("/proc/%d/stat" % self.proc.pid) as f:
                return sum(map(int, f.read().rsplit(")", 1)[1].split()[11:13]))
        t, n = time.time(), ticks()
        time.sleep(seconds)
        return (ticks() - n) / os.sysconf("SC_CLK_TCK") / (time.time() - t)

    def stop(self):
        self.leave()
        self.proc.terminate()
        try:
            return self.proc.wait(15)
        except subprocess.TimeoutExpired:
            self.proc.kill()
            return "none, killed"


class Probed(Reader):
    def probe(self, *args):
        self.pts = self.back = 0
        self.client = subprocess.Popen(
            ["ffprobe", "-v", "error", "-select_streams", "v", "-show_entries", "packet=pts_time",
             "-of", "csv=p=0", "-probesize", "32768", "-analyzeduration", "0", *args],
            stdout=subprocess.PIPE, stderr=open(self.log + ".client", "w"), text=True)
        PROCS.append(self.client)
        threading.Thread(target=self.count, args=(self.client,), daemon=True).start()

    def count(self, client):
        for line in client.stdout:
            if client is not self.client:
                return  # another one is counted now
            try:
                pts = float(line.strip().rstrip(","))
                self.back = max(self.back, self.pts - pts)
                self.pts = pts
            except ValueError:
                pass
            self.frames += 1

    def leave(self):
        self.client.kill()
        self.client.wait()


class Rsr(Probed):
    name = "rsr"
    ring = "main"
    section = "[srt]\nenabled = true\nport = 9000\naudio = false\n"

    def connect(self):
        time.sleep(2)
        self.probe("srt://127.0.0.1:9000?streamid=" + self.ring)


class Rsp(Probed):
    name = "rsp"
    section = ("[push]\nenabled = true\nurl = rtmp://127.0.0.1:1935/live/x\naudio = false\n"
               "reconnect_ms = 1000\n")

    def before(self):
        self.probe("-listen", "1", "rtmp://127.0.0.1:1935/live/x")
        time.sleep(1)

    def connect(self):
        pass


class Mjpeg(Reader):
    name = "rhd"
    section = "[http]\nport = 18080\nhttps = false\n"
    url = "/mjpeg"
    step = 3
    patience = 30  # longer than any wait here

    def connect(self):
        wait_for(self.listens, 20)
        self.gone = False
        self.peer = threading.Thread(target=self.watch, daemon=True)
        self.peer.start()

    def listens(self):
        try:
            socket.create_connection(("127.0.0.1", 18080), 1).close()
            return True
        except OSError:
            return False

    def watch(self):
        while not self.gone:
            try:
                c = http.client.HTTPConnection("127.0.0.1", 18080, timeout=self.patience)
                c.request("GET", self.url)
                r = c.getresponse()
                if self.url != "/mjpeg":
                    self.frames += r.status == 200 and r.read()[:2] == b"\xff\xd8"
                    time.sleep(0.2)
                    continue
                while not self.gone:
                    d = r.read1(65536)
                    if not d:
                        break
                    self.frames += d.count(b"\xff\xd8\xff")
            except OSError:
                if self.url == "/mjpeg":
                    return  # the client that stays, and no other
                time.sleep(0.2)

    def leave(self):
        self.gone = True
        self.peer.join()


class Snap(Mjpeg):
    url = "/snap.jpg"
    patience = 3


class Rwd(Reader):
    name = "rwd"

    def before(self):
        cert, key, _ = rwd.make_cert("rwd")
        self.section = ("[webrtc]\nenabled = true\nudp_port = %d\nhttp_port = %d\ncert = %s\n"
                        "key = %s\nlocal_ip = 127.0.0.1\nhttps = false\n"
                        % (rwd.UDP_PORT, rwd.HTTP_PORT, cert, key))

    def connect(self):
        wait_for(lambda: "video reader[0] started" in self.logtext(), 20)
        time.sleep(1)
        self.gone = False
        self.peer = threading.Thread(target=self.watch, daemon=True)
        self.peer.start()

    def watch(self, stream=0):
        """A DTLS client behind a relay that owns the ICE address"""
        cert, key, fp = rwd.make_cert("peer")
        _, _, answer = rwd.http_request("POST", "/whip?stream=%d" % stream, rwd.offer(fp=fp))
        info = {k: re.search(r"a=ice-%s:(\S+)" % k, answer).group(1) for k in ("ufrag", "pwd")}
        cam = ("127.0.0.1", rwd.UDP_PORT)
        up, down = (socket.socket(socket.AF_INET, socket.SOCK_DGRAM) for _ in "ud")
        up.bind(("127.0.0.1", 0))
        down.bind(("127.0.0.1", 0))
        rwd.stun_ping(up, info)
        ossl = subprocess.Popen(
            ["openssl", "s_client", "-dtls1_2", "-connect", "127.0.0.1:%d" % down.getsockname()[1],
             "-use_srtp", "SRTP_AES128_CM_SHA1_80", "-quiet", "-cert", cert, "-key", key],
            stdin=subprocess.PIPE, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        PROCS.append(ossl)
        peer, pinged = None, 0
        while not self.gone:
            if time.time() - pinged > 2:
                up.sendto(rwd.stun_request(info["ufrag"], info["pwd"])[0], cam)
                pinged = time.time()
            for s in select.select([up, down], [], [], 0.2)[0]:
                data, src = s.recvfrom(4096)
                if s is down:
                    peer = src
                    up.sendto(data, cam)
                elif 20 <= data[0] <= 25 and peer:
                    down.sendto(data, peer)
                elif 128 <= data[0] <= 191 and data[1] == 96 | 0x80:
                    self.frames += 1  # the marker ends a frame
        ossl.kill()
        ossl.wait()
        up.close()
        down.close()

    def leave(self):
        self.gone = True
        self.peer.join()


READERS = {"rwd": Rwd, "rsr": Rsr, "rsp": Rsp, "mjpeg": Mjpeg, "snap": Snap}


def leg(what, cls, killed):
    how = "rvd was killed" if killed else "a clean restart of rvd"
    print("-- %s, %s" % (what, how), flush=True)
    rvd = start_rvd()
    time.sleep(2)
    r = cls()
    check(what + ": has video", r.plays(20))
    time.sleep(3)  # rings count their frames from 1: the old position is well ahead

    (rvd.kill if killed else rvd.terminate)()
    rvd.wait()
    check("%s: the ring's file %s" % (what, "is left" if killed else "is gone"),
          os.path.exists("/dev/shm/rss_ring_main") == killed)
    time.sleep(1)
    rvd = start_rvd()
    n, pts = r.frames, getattr(r, "pts", 0)
    check("%s: has video again after %s" % (what, how), r.plays(12), "%d frames" % (r.frames - n))
    if what in ("rsr", "rsp"):
        check(what + ": the video's time goes on", pts < r.pts < pts + 20,
              "%s, then %s" % (pts, r.pts))
    cpu = r.cpu(2)
    check("%s: does not spin" % what, cpu < 0.6, "%.2f of a core" % cpu)

    rc = r.stop()
    check("%s: exits cleanly" % what, rc == 0, "rc=%s" % rc)
    log = r.logtext()
    i = log.find("ERROR: AddressSanitizer")
    check(what + ": no sanitizer report", i < 0 and "runtime error:" not in log, log[i:i + 1500])
    rvd.terminate()
    rvd.wait()


def quiet_ring(ran):
    """One thread of rwd reads the rings of both viewers"""
    what = "quiet ring" if ran else "empty ring"
    print("-- rwd, a second viewer on a ring " + ("that stands still" if ran else "without a frame"),
          flush=True)
    conf = CONF.replace("[stream1]\n", "[stream1]\non_demand = true\n")
    rvd = start_rvd(gop=25, conf=conf)
    time.sleep(2)
    if ran:  # rsr's client makes the stream run, and it stops when rsr is gone
        q = type("Sub", (Rsr,), {"ring": "sub"})()
        check(what + ": the stream ran", q.plays(20))
        q.stop()
        time.sleep(3)
    r = Rwd()
    check(what + ": has video before", r.plays(20))
    other = threading.Thread(target=r.watch, args=(1,), daemon=True)
    other.start()
    check(what + ": the second viewer is connected",
          wait_for(lambda: r.logtext().count("DTLS: handshake complete") >= 2, 20))
    time.sleep(1)
    n = r.frames
    time.sleep(6)
    check(what + ": the first viewer keeps the video", r.frames - n >= 120,
          "%d frames in 6 s" % (r.frames - n))
    rc = r.stop()
    other.join()
    check(what + ": rwd exits cleanly", rc == 0, r.logtext()[-600:])
    rvd.terminate()
    rvd.wait()


def late(cls):
    """A daemon that stands still right after it opened the new ring reads a late frame first.
    The ring holds all frames of that time."""
    conf = CONF.replace("refmode = true", "refmode = false\nmain_slots = 64")
    print("-- %s, late to the first frame of the new ring" % cls.name, flush=True)
    rvd = start_rvd(gop=1, conf=conf)
    time.sleep(2)
    r = cls()
    check(r.name + ", late: has video", r.plays(20))
    time.sleep(1)
    clock, pts = time.time(), r.pts
    rvd.terminate()
    rvd.wait()
    time.sleep(4)  # the old ring is closed as idle, so the next one opened is the new one
    stopped = []

    def stop_at_open():
        end = time.time() + 15
        while time.time() < end:
            with open("/proc/%d/maps" % r.proc.pid) as f:
                if "rss_ring_main" in f.read():
                    r.proc.send_signal(signal.SIGSTOP)
                    stopped.append(True)
                    return

    watcher = threading.Thread(target=stop_at_open, daemon=True)
    watcher.start()
    rvd = start_rvd(gop=1, conf=conf)
    watcher.join()
    time.sleep(1.5)
    r.proc.send_signal(signal.SIGCONT)
    check(r.name + ", late: has video again", stopped and r.plays(12))
    time.sleep(2)
    clock, pts = time.time() - clock, r.pts - pts
    check(r.name + ", late: the video's time keeps to the clock", abs(pts - clock) < 0.5,
          "%.1f s in %.1f s" % (pts, clock))
    check(r.name + ", late: exits cleanly", r.stop() == 0, r.logtext()[-600:])
    rvd.terminate()
    rvd.wait()


def fast_clock(cls):
    """rvd's clock runs ahead of the system's: a ring that is opened again must not take that back"""
    print("-- %s, rvd's clock runs fast" % cls.name, flush=True)
    ENV["RSS_MOCK_CLOCK_PERCENT"] = "150"
    rvd = start_rvd(gop=25)
    time.sleep(2)
    r = cls()
    check(r.name + ", fast clock: has video", r.plays(20))
    for paused in (True, False):
        how = "rvd stood still" if paused else "rvd killed"
        time.sleep(10)
        if paused:
            rvd.send_signal(signal.SIGSTOP)
            time.sleep(3)
            rvd.send_signal(signal.SIGCONT)
        else:
            rvd.kill()
            rvd.wait()
            time.sleep(1)
            rvd = start_rvd(gop=25)
        check("%s, fast clock: has video again, %s" % (r.name, how), r.plays(12))
        time.sleep(1)
        check("%s, fast clock: the time does not go back, %s" % (r.name, how), r.back == 0,
              "%.2f s" % r.back)
    del ENV["RSS_MOCK_CLOCK_PERCENT"]
    check(r.name + ", fast clock: exits cleanly", r.stop() == 0, r.logtext()[-600:])
    rvd.terminate()
    rvd.wait()


def other_codec():
    """rsr names the codec in the program table of each client"""
    print("-- rsr, rvd comes back with another codec", flush=True)
    rvd = start_rvd()
    time.sleep(2)
    r = Rsr()
    check("another codec: has video before", r.plays(20))
    first = r.client
    rvd.terminate()
    rvd.wait()
    rvd = start_rvd("h265", gop=25)  # rsr does not ask for one when a client joins
    # The next client may come before rsr has the new ring, and go with the first
    end, n = time.time() + 20, 0
    while r.frames - n < r.step and time.time() < end:
        if r.client is not first:
            r.leave()
        r.probe("srt://127.0.0.1:9000?streamid=main")
        n = r.frames
        wait_for(lambda: r.frames - n >= r.step or r.client.poll() is not None, 12)
    check("another codec: the next client has video", r.frames - n >= r.step)
    check("another codec: the client from before is disconnected",
          wait_for(lambda: first.poll() is not None, 5))
    first.kill()
    first.wait()
    check("another codec: rsr exits cleanly", r.stop() == 0, r.logtext()[-600:])
    rvd.terminate()
    rvd.wait()


def on_demand():
    """Such a stream has no frame until a reader is registered with the new ring"""
    print("-- rsr, a stream on demand", flush=True)
    rvd = start_rvd(on_demand=True)
    time.sleep(2)
    r = Rsr()
    check("on demand: has video before", r.plays(20))
    for killed, away in ((True, 0.3), (True, 3), (False, 4)):
        how = "%s, %s s away" % ("killed" if killed else "stopped", away)
        (rvd.kill if killed else rvd.terminate)()
        rvd.wait()
        cpu = r.cpu(away)
        check("on demand: does not spin, rvd %s" % how, cpu < 0.5, "%.2f of a core" % cpu)
        rvd = start_rvd(on_demand=True)
        check("on demand: has video again, rvd %s" % how, r.plays(12))
    n = r.logtext().count("is back")
    check("on demand: each return is logged once", n == 3, "%d times" % n)
    check("on demand: rsr exits cleanly", r.stop() == 0, r.logtext()[-600:])
    rvd.terminate()
    rvd.wait()


def external():
    """rcd makes its ring first and sets the codec with the first keyframe"""
    print("-- rsr and rsp on a camera of rcd", flush=True)
    clip = os.path.join(WORK, "clip.")
    for lib, ext in (("libx264", "h264"), ("libx265", "hevc")):
        subprocess.run(["ffmpeg", "-v", "error", "-y", "-f", "lavfi", "-i",
                        "testsrc=size=320x240:rate=30", "-frames:v", "240", "-bf", "0", "-c:v", lib,
                        "-g", "60", "-f", ext, clip + ext], stderr=subprocess.DEVNULL, check=True)
    fake = os.path.join(os.path.dirname(os.path.abspath(__file__)), "fake_ethcam.py")
    with open(os.path.join(WORK, "fake.log"), "w") as out:
        PROCS.append(subprocess.Popen([sys.executable, fake, "--ip", "127.0.0.13", "--h264",
                                       clip + "h264", "--h265", clip + "hevc"],
                                      stdout=out, stderr=out))
    time.sleep(1)
    conf = ("[cameras]\nenabled = true\niface =\ndhcp = false\npower_gpio = -1\n"
            "[camera1]\nenabled = true\nip = 127.0.0.13\nslot = 1\ncodec = h265\nsub = false\n"
            "[log]\nlevel = debug\n")

    def start_rcd():
        p = spawn("rcd", conf, os.path.join(WORK, "rcd.log"))
        wait_for(lambda: os.path.exists("/dev/shm/rss_ring_s1_main"), 20)
        return p
    rcd = start_rcd()
    time.sleep(3)
    for cls in (Rsr, Rsp):
        r = type(cls.__name__, (cls,), {"ring": "s1_main", "section": cls.section.replace(
            "enabled = true\n", "enabled = true\nstream = 2\n")})()
        what = "external camera, " + r.name
        check(what + ": has video", r.plays(20))
        for killed in (True, False):
            how = "killed" if killed else "stopped"
            (rcd.kill if killed else rcd.terminate)()
            rcd.wait()
            time.sleep(3)
            pts = r.pts
            rcd = start_rcd()
            check("%s: has video again, rcd %s" % (what, how), r.plays(12))
            check("%s: the video's time goes on, rcd %s" % (what, how), pts < r.pts < pts + 20,
                  "%s, then %s" % (pts, r.pts))
        check(what + ": the client was not disconnected", r.client.poll() is None)
        check(what + ": H.264 is not claimed", "H.264" not in r.logtext())
        check(what + ": exits cleanly", r.stop() == 0, r.logtext()[-600:])
    rcd.terminate()
    rcd.wait()


def other_ring():
    """A daemon that read the frames in place needs a buffer now"""
    print("-- rsp, rvd comes back without refmode", flush=True)
    rvd = start_rvd()
    time.sleep(2)
    r = Rsp()
    check("without refmode: has video before", r.plays(20))
    rvd.terminate()
    rvd.wait()
    rvd = start_rvd(refmode=False)
    check("without refmode: has video again", r.plays(12))
    cpu = r.cpu(2)
    check("without refmode: does not spin", cpu < 0.6, "%.2f of a core" % cpu)
    check("without refmode: rsp exits cleanly", r.stop() == 0, r.logtext()[-600:])
    rvd.terminate()
    rvd.wait()


def main():
    os.makedirs(WORK, exist_ok=True)
    rwd.WORK = WORK
    only = os.environ.get("VIDEO_ONLY", "").split(",")
    protocols = subprocess.run(["ffprobe", "-v", "error", "-protocols"], capture_output=True,
                               text=True).stdout.split()
    for what, cls in READERS.items():
        if only != [""] and what not in only:
            continue
        if what == "rsr" and "srt" not in protocols:
            print("SKIP: rsr, ffprobe has no SRT")
            continue
        for killed in (False, True):
            leg(what, cls, killed)
        if what == "rsr":
            other_codec()
            on_demand()
            late(Rsr)
            fast_clock(Rsr)
        if what == "rwd":
            quiet_ring(False)
            if "srt" in protocols:
                quiet_ring(True)
        if what == "rsp":
            other_ring()
            late(Rsp)
            fast_clock(Rsp)
    if only == [""] or "rcd" in only:
        encoders = subprocess.run(["ffmpeg", "-v", "error", "-encoders"], capture_output=True,
                                  text=True).stdout if shutil.which("ffmpeg") else ""
        if "srt" in protocols and "libx264" in encoders and "libx265" in encoders:
            external()
        else:
            print("SKIP: rcd, needs ffmpeg with libx264, libx265 and SRT")
    print("%d passed, %d failed" % (PASS, len(FAILED)))
    for n in FAILED:
        print("  failed: " + n)
    sys.exit(1 if FAILED else 0)


if __name__ == "__main__":
    try:
        main()
    finally:
        for p in PROCS:
            if p.poll() is None:
                p.kill()
