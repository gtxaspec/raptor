#!/usr/bin/env python3
"""rad restarts under the daemons that read its audio ring: rwd, rmr, rsr, rsp
and rac, each the real program with a real client or file behind it.

Runs inside the private user/mount/net namespace set up by test-audio-restart.sh.
One create_rings publishes the video rings and stays; another one stands in for
rad. That one ends cleanly, which removes its ring, or is killed, which leaves
the ring's file for the next one to recreate the ring in. Either way the sound
has to come back by itself.
"""
import os
import re
import struct
import subprocess
import sys
import tempfile
import threading
import time

import rwd_harness as rwd

OUT = os.environ.get("AUDIO_OUT", "asan-out")
WORK = os.environ.get("AUDIO_TEST_WORK", "/tmp/audio-test")
ENV = dict(os.environ, ASAN_OPTIONS="abort_on_error=0:detect_leaks=1:halt_on_error=1",
           UBSAN_OPTIONS="print_stacktrace=1", RINGS_AUDIO_CLOCK="1")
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


def rings(*args):
    p = subprocess.Popen([os.path.join(OUT, "create_rings"), *args], stdout=subprocess.DEVNULL,
                         stderr=subprocess.STDOUT, env=ENV)
    PROCS.append(p)
    time.sleep(1)
    return p


class Reader:
    """A daemon of ours; units() counts what of its sound has arrived so far."""
    codec = "l16"
    step = 25  # half a second of 20 ms frames
    env = ENV
    down = 1  # seconds from a kill of rad to the next one

    def __init__(self, conf):
        self.log = os.path.join(WORK, self.name + ".log")
        path = os.path.join(WORK, self.name + ".conf")
        with open(path, "w") as f:
            f.write(conf + "\n[log]\nlevel = debug\n")
        self.spawn([os.path.join(OUT, self.name), "-c", path, "-f", "-d"])

    def spawn(self, cmd, stdout=None):
        with open(self.log, "w") as log:
            self.proc = subprocess.Popen(cmd, stdout=stdout or log, stderr=log, env=self.env)
        PROCS.append(self.proc)

    def plays(self, seconds=12):
        n0 = self.units()
        return wait_for(lambda: self.units() - n0 >= self.step, seconds)

    def leave(self):
        pass

    def timing(self):
        pass

    def beside(self):
        pass

    def stop(self):
        self.leave()
        self.proc.terminate()
        try:
            return self.proc.wait(15)
        except subprocess.TimeoutExpired:
            self.proc.kill()
            return "none, killed"


class Probed(Reader):
    """What ffprobe reads as an audio packet, from a stream it has open"""
    def probe(self, *args):
        self.got = 0
        self.picture = None
        self.apart = 0
        self.client = subprocess.Popen(
            ["ffprobe", "-v", "error", "-show_entries", "packet=codec_type,pts_time", "-of", "csv=p=0",
             "-probesize", "32768", "-analyzeduration", "0", *args],
            stdout=subprocess.PIPE, stderr=open(self.log + ".client", "w"), text=True)
        PROCS.append(self.client)
        threading.Thread(target=self.count, daemon=True).start()

    def count(self):
        for line in self.client.stdout:
            kind, pts = line.strip().split(",")[:2]
            self.got += kind == "audio"
            if pts == "N/A":
                continue
            if kind == "video":
                self.picture = float(pts)
            elif self.picture is not None:
                self.apart = max(self.apart, float(pts) - self.picture, key=abs)

    def beside(self):
        check(self.name + ": every sound packet is beside the picture", abs(self.apart) < 0.7,
              "%.2f s" % self.apart)

    def units(self):
        return self.got

    def leave(self):
        self.client.kill()
        self.client.wait()


class Rsr(Probed):
    name = "rsr"
    down = 8  # it closes a silent ring and looks for a new one
    codec = "aac"  # MPEG-TS carries no PCM

    def __init__(self):
        super().__init__("[srt]\nenabled = true\nport = 9000\n")
        time.sleep(2)
        self.probe("srt://127.0.0.1:9000?streamid=main")


class Rsp(Probed):
    name = "rsp"
    codec = "aac"  # sent as it is, and "l16" goes through the encoder
    down = 8  # it asks about a silent ring after 2 s

    def __init__(self):
        self.log = os.path.join(WORK, "rsp.log")
        self.serve()
        time.sleep(1)
        super().__init__("[push]\nenabled = true\nurl = rtmp://127.0.0.1:1935/live/x\n"
                         "reconnect_ms = 1000\n")

    def serve(self):
        self.probe("-listen", "1", "rtmp://127.0.0.1:1935/live/x")


class Rwd(Reader):
    name = "rwd"
    # TSan reports races on the flags of a client that connects or leaves,
    # which have nothing to do with the audio ring
    env = dict(ENV, TSAN_OPTIONS="report_bugs=0")

    def __init__(self):
        cert, key, _ = rwd.make_cert("rwd")
        super().__init__("[webrtc]\nenabled = true\nudp_port = %d\nhttp_port = %d\ncert = %s\n"
                         "key = %s\nlocal_ip = 127.0.0.1\nhttps = false\naudio_mode = pcmu\n"
                         % (rwd.UDP_PORT, rwd.HTTP_PORT, cert, key))
        wait_for(lambda: "http" in self.logtext().lower(), 20)
        time.sleep(1)
        cert, key, fp = rwd.make_cert("peer")
        self.got = 0
        self.rtp = []
        _, info = rwd.whip(rwd.offer(fp=fp))
        self.gone = False
        self.peer = threading.Thread(target=rwd.dtls_peer, args=(info, cert, key, 600),
                                     kwargs={"on_rtp": self.count, "until": lambda: self.gone},
                                     daemon=True)
        self.peer.start()

    def logtext(self):
        with open(self.log, errors="replace") as f:
            return f.read()

    def leave(self):
        self.gone = True
        self.peer.join()

    def count(self, packet):
        if packet[1] & 0x7f == 0:  # PCMU, which L16 goes out as
            self.got += 1
            self.rtp.append((time.time(), struct.unpack(">I", packet[4:8])[0]))

    def timing(self):
        """A player that sees the timestamps go back conceals part of the sound from then on."""
        gaps = [(b[0] - a[0], ((b[1] - a[1]) & 0xffffffff) / 8000)
                for a, b in zip(self.rtp, self.rtp[1:])]
        gone, counted = max(gaps, default=(0, 1))
        check("rwd: its timestamps count the time without rad", abs(gone - counted) < 0.5,
              "%.1f s for %.1f s" % (counted, gone))

    def units(self):
        return self.got


class Rmr(Reader):
    name = "rmr"
    down = 8  # as rsr

    def __init__(self):
        self.dir = tempfile.mkdtemp(prefix="rec-", dir=WORK)
        super().__init__("[audio]\nenabled = true\n\n[recording]\nenabled = true\naudio = true\n"
                         "storage_path = %s\nsegment_seconds = 86400\nmode = continuous\nstream = 0\n"
                         % self.dir)

    def units(self):
        """Audio samples in the segment being written, in frames of 20 ms"""
        n = 0
        for d, _, files in os.walk(self.dir):
            for f in files:
                if f.endswith(".mp4"):
                    out = subprocess.run(
                        ["ffprobe", "-v", "quiet", "-select_streams", "a", "-count_packets",
                         "-show_entries", "stream=nb_read_packets", "-of", "csv=p=0",
                         os.path.join(d, f)], capture_output=True, text=True).stdout
                    n += sum(int(x) for x in re.findall(r"\d+", out))
        return n

    def beside(self):
        end = {}
        for d, _, files in os.walk(self.dir):
            for kind in "av":
                out = subprocess.run(
                    ["ffprobe", "-v", "quiet", "-select_streams", kind, "-show_entries",
                     "packet=pts_time", "-of", "csv=p=0", os.path.join(d, files[0])],
                    capture_output=True, text=True).stdout if files else ""
                for pts in re.findall(r"[\d.]+", out):
                    end[kind] = float(pts)
        apart = end.get("a", 99) - end["v"]
        check("rmr: the sound ends beside the picture", abs(apart) < 0.7, "%.2f s" % apart)


class Rac(Reader):
    name = "rac"
    step = 25 * 640

    def __init__(self):
        self.got = 0
        self.log = os.path.join(WORK, "rac.log")
        self.spawn([os.path.join(OUT, "rac"), "record", "-"], stdout=subprocess.PIPE)
        threading.Thread(target=self.count, daemon=True).start()

    def count(self):
        while True:
            data = os.read(self.proc.stdout.fileno(), 65536)
            if not data:
                break
            self.got += len(data)

    def units(self):
        return self.got


READERS = {c.name: c for c in (Rwd, Rmr, Rsr, Rsp, Rac)}


def leg(cls, killed):
    how = "rad was killed" if killed else "rad's restart"
    print("-- %s, %s" % (cls.name, how), flush=True)
    rad = rings("--skip-video", cls.codec)
    r = cls()
    down = r.down if killed else 1
    check(cls.name + ": has sound", r.plays(20))
    time.sleep(5)  # the longer the old ring ran, the further ahead is a position kept from it

    (rad.kill if killed else rad.terminate)()
    rad.wait()
    time.sleep(1)
    if down > 1:
        n0 = r.units()
        time.sleep(down - 1)
        check(cls.name + ": sends no old sound while rad is down", r.units() == n0,
              "%d frames" % (r.units() - n0))
    if killed:
        check(cls.name + ": the ring file of a killed rad stays",
              os.path.exists("/dev/shm/rss_ring_audio"))
    rad = rings("--skip-video", cls.codec)
    check("%s: has sound again after %s" % (cls.name, how), r.plays())
    r.timing()
    r.beside()

    rc = r.stop()
    check("%s: exits cleanly (rc=%s)" % (cls.name, rc), rc == 0)
    with open(r.log, errors="replace") as f:
        log = f.read()
    i = log.find("Sanitizer")
    check(cls.name + ": no sanitizer report", i < 0, log[max(i - 40, 0):i + 1500])
    rad.terminate()
    rad.wait()


def late(cls):
    """One that begins beside the ring of a rad that is gone, and hears the next one later"""
    print("-- %s, begun while rad is down" % cls.name, flush=True)
    rad = rings("--skip-video", cls.codec)
    rad.kill()
    rad.wait()
    time.sleep(3)
    r = cls()
    time.sleep(4)
    rad = rings("--skip-video", cls.codec)
    check(cls.name + ": has sound once rad is there", r.plays())
    time.sleep(3)
    r.beside()
    r.stop()
    rad.terminate()
    rad.wait()


def reconnect():
    """rsp's server leaves and comes back, while rad runs"""
    print("-- rsp, its server comes back", flush=True)
    rad = rings("--skip-video", "l16")
    r = Rsp()
    check("rsp: has sound from the encoder", r.plays(20))
    time.sleep(5)
    for _ in range(2):
        r.leave()
        time.sleep(1)
        r.serve()
        check("rsp: has sound at the server's return", r.plays(20))
        time.sleep(3)
        r.beside()
    r.stop()
    rad.terminate()
    rad.wait()


def main():
    os.makedirs(WORK, exist_ok=True)
    rwd.WORK = WORK
    names = sys.argv[1:] or list(READERS)
    video = rings("--no-audio")
    for n in names:
        for killed in (False, True):
            leg(READERS[n], killed)
        if n in ("rmr", "rsr", "rsp"):
            late(READERS[n])
        if n == "rsp":
            reconnect()
    video.terminate()
    video.wait()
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
