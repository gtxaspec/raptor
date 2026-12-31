#!/usr/bin/env python3
"""Which overlays rod has rvd show, against the real rod.

Runs inside the private user/mount/net namespace set up by test-rod.sh.
A stand-in for rvd answers on rvd.sock and keeps what osd-show told it.
Legs: what is shown at the start, detection boxes that come and go, elements
shown, hidden and removed by command, "disable" and "enable", a rod that is
restarted alone, regions rvd has not picked up yet, an rvd that takes
connections and does not answer, and elements removed while rvd hangs or
refuses.
"""
import json
import os
import socket
import struct
import subprocess
import sys
import threading
import time

OUT = os.environ.get("ROD_OUT", "asan-out")
WORK = os.environ.get("ROD_TEST_WORK", "/tmp/rod-test")
ROD_BIN = os.environ.get("ROD_BIN", os.path.join(OUT, "rod"))
FONT = os.environ["ROD_TEST_FONT"]
SOCK = "/var/run/rss/%s.sock"

PASS = 0
FAILED = []
ENV = dict(os.environ, ASAN_OPTIONS="abort_on_error=0:detect_leaks=1:halt_on_error=1",
           UBSAN_OPTIONS="print_stacktrace=1", TSAN_OPTIONS="halt_on_error=0")
SAN_MARKERS = ("ERROR: AddressSanitizer", "WARNING: ThreadSanitizer", "ERROR: LeakSanitizer",
               "runtime error:")
CONF = """[osd]
font = %s
[motion]
enabled = %s
[stream0]
width = 1280
height = 720
[stream1]
enabled = true
width = 640
height = 360
[osd.time]
template = %%time%%
[osd.up]
template = %%uptime%%
position = top_right
visible = %s
[osd.mine]
type = overlay
sub_only = true
"""


def check(name, ok, detail=""):
    global PASS
    if ok:
        PASS += 1
        print("  ok   " + name, flush=True)
    else:
        FAILED.append(name)
        print("  FAIL " + name + (" -- " + detail if detail else ""), flush=True)


def send(sock, obj):
    b = json.dumps(obj, separators=(",", ":")).encode()
    sock.sendall(struct.pack(">H", len(b)) + b)


def receive(sock):
    n = struct.unpack(">H", sock.recv(2, socket.MSG_WAITALL))[0]
    return json.loads(sock.recv(n, socket.MSG_WAITALL))


def ctl(obj, timeout=10):
    with socket.socket(socket.AF_UNIX) as s:
        s.settimeout(timeout)
        s.connect(SOCK % "rod")
        send(s, obj)
        return receive(s)


class Rvd(threading.Thread):
    """rvd's side of rvd.sock. A region is shown until rvd is told otherwise."""

    def __init__(self):
        super().__init__(daemon=True)
        self.shown = {}
        self.told = 0
        self.asked = 0         # osd-show, whatever came of it
        self.boxes = 0
        self.regions = True   # False: "region not active", as before rvd has found them
        self.silent = False
        self.listener = socket.socket(socket.AF_UNIX)
        self.listener.bind(SOCK % "rvd")
        self.listener.listen(8)

    def answer(self, j):
        if j["cmd"] == "ivs-detections":
            box = {"x0": 10, "y0": 10, "x1": 60, "y1": 60}
            return {"status": "ok", "count": self.boxes, "detections": [box] * self.boxes}
        if j["cmd"] == "ivs-status":
            return {"status": "ok", "active": True}
        if j["cmd"] == "osd-show":
            self.asked += 1
            if not self.regions:
                return {"status": "error", "reason": "region not active"}
            self.told += 1
            self.shown["%d/%s" % (j["stream"], j["region"])] = bool(j["show"])
        return {"status": "ok"}

    def run(self):
        while True:
            c, _ = self.listener.accept()
            with c:
                c.settimeout(3)
                try:
                    j = receive(c)
                    if self.silent:
                        self.asked += j["cmd"] == "osd-show"
                        time.sleep(1.2)
                    else:
                        send(c, self.answer(j))
                except (OSError, struct.error, ValueError):
                    pass


def wait_for(cond, timeout=6):
    end = time.time() + timeout
    while time.time() < end:
        if cond():
            return True
        time.sleep(0.05)
    return False


def quiet(rvd, seconds=1.5):
    """Wait until rod has asked rvd nothing for a while: what it asks next is counted."""
    asked, since = rvd.asked, time.time()
    while time.time() - since < seconds:
        time.sleep(0.05)
        if rvd.asked != asked:
            asked, since = rvd.asked, time.time()

def expect(rvd, name, region, shown):
    ok = wait_for(lambda: rvd.shown.get(region, True) == shown)
    check(name, ok, "%s is %s" % (region, "hidden" if shown else "shown"))


class Rod:
    def __init__(self, name, motion=True, visible=False):
        self.log = os.path.join(WORK, name + ".log")
        conf = os.path.join(WORK, name + ".conf")
        with open(conf, "w") as f:
            f.write(CONF % (FONT, str(motion).lower(), str(visible).lower()))
        self.proc = subprocess.Popen([ROD_BIN, "-c", conf, "-f", "-d"],
                                     stdout=open(self.log, "w"), stderr=subprocess.STDOUT,
                                     env=ENV)

        def up():
            try:
                return ctl({"cmd": "status"})
            except OSError:
                return False
        if not wait_for(up, 20):
            raise SystemExit("rod did not start:\n" + self.logtext())

    def logtext(self):
        with open(self.log, errors="replace") as f:
            return f.read()

    def stop(self, name):
        self.proc.terminate()
        try:
            self.proc.wait(15)
        except subprocess.TimeoutExpired:
            self.proc.kill()
            self.proc.wait()
        report = [m for m in SAN_MARKERS if m in self.logtext()]
        check(name + ": no sanitizer report", not report, self.logtext()[-1500:])


def main():
    rvd = Rvd()
    rvd.start()

    rod = Rod("start")
    expect(rvd, "an element with visible = false is left out", "0/up", False)
    expect(rvd, "on the sub stream as well", "1/up", False)
    expect(rvd, "the layer of the boxes is left out while there are none", "1/detect", False)
    time.sleep(1)
    check("a visible element stays", rvd.shown.get("0/time", True))
    check("an overlay somebody else draws stays", rvd.shown.get("1/mine", True))
    told = rvd.told
    time.sleep(2)
    check("rvd is not told again what it knows", rvd.told == told, "%d more" % (rvd.told - told))

    rvd.boxes = 2
    expect(rvd, "boxes: their layer is shown", "1/detect", True)
    rvd.boxes = 0
    expect(rvd, "no boxes any more: left out again", "1/detect", False)

    ctl({"cmd": "show-element", "name": "up"})
    expect(rvd, "show-element", "0/up", True)
    ctl({"cmd": "hide-element", "name": "time"})
    expect(rvd, "hide-element", "0/time", False)
    ctl({"cmd": "show-element", "name": "time"})
    expect(rvd, "show-element after it", "0/time", True)
    ctl({"cmd": "disable"})
    expect(rvd, "disable leaves the elements out", "0/time", False)
    ctl({"cmd": "enable"})
    expect(rvd, "enable brings them back", "0/time", True)
    ctl({"cmd": "remove-element", "name": "up"})
    expect(rvd, "a removed element is left out", "1/up", False)
    rod.stop("start")

    # rvd goes on with what the last rod told it
    rvd.shown["0/up"] = rvd.shown["1/up"] = False
    rod = Rod("restarted", visible=True)
    expect(rvd, "a rod restarted alone says show as well", "1/up", True)

    # Without a pause rod would wait a second for each osd-show, one after another
    rvd.silent = True
    asked = rvd.asked
    ctl({"cmd": "hide-element", "name": "time"})
    time.sleep(7)
    asked = rvd.asked - asked
    check("rod leaves an rvd that hangs alone for a while", asked <= 3, "asked %d times" % asked)
    check("rod answers meanwhile", ctl({"cmd": "status"}).get("status") == "ok")
    # Stream 1: what rod sent to stream 0 while rvd hung may still be read from the queue
    rvd.silent = False
    expect(rvd, "a hide that rvd did not answer is sent again", "1/time", False)
    rod.stop("restarted")

    rvd.shown.clear()
    rvd.regions = False
    rod = Rod("early")
    time.sleep(2.5)
    rvd.regions = True
    expect(rvd, "a refusal before rvd has the region is tried again", "1/up", False)
    rod.stop("early")

    rvd.shown.clear()
    rod = Rod("nomotion", motion=False)
    expect(rvd, "without [motion]: visible = false is left out", "0/up", False)
    time.sleep(1)
    check("without [motion]: nothing is said about boxes", "1/detect" not in rvd.shown)
    rod.stop("nomotion")

    # The element is gone from rod after the command: rod has to come back to its regions.
    # One removal for each rod: rod_remove_element() closes fd 0, and from the second removal
    # on that is the connection of the caller.
    text = ("0/time", "1/time", "0/up", "1/up")
    rvd.shown.clear()
    rod = Rod("removed", motion=False, visible=True)
    wait_for(lambda: all(r in rvd.shown for r in text))
    rvd.silent = True
    asked = rvd.asked
    ctl({"cmd": "remove-element", "name": "up"})
    time.sleep(5)
    asked = rvd.asked - asked
    check("removed while rvd hangs: rod leaves rvd alone for a while", asked <= 3,
          "asked %d times" % asked)
    check("removed while rvd hangs: rod answers meanwhile",
          ctl({"cmd": "status"}).get("status") == "ok")
    # Stream 1 was not asked for at all while rvd hung
    rvd.silent = False
    expect(rvd, "removed while rvd hung: left out once rvd answers", "1/up", False)
    expect(rvd, "on the main stream as well", "0/up", False)
    rod.stop("removed")

    rvd.shown.clear()
    rod = Rod("readded", motion=False, visible=True)
    wait_for(lambda: all(r in rvd.shown for r in text))
    rvd.silent = True
    ctl({"cmd": "remove-element", "name": "time"})
    # An rvd that hung may still do what it did not answer
    rvd.shown["0/time"] = rvd.shown["1/time"] = False
    ctl({"cmd": "add-element", "name": "time", "template": "%time%"})
    rvd.silent = False
    expect(rvd, "removed and added again while rvd hung: shown", "1/time", True)
    time.sleep(4)
    check("the hide of the removed one does not come after that",
          rvd.shown["0/time"] and rvd.shown["1/time"])
    rod.stop("readded")

    # Two streams: asked when the element goes, once more, and no more after that
    rvd.shown.clear()
    rod = Rod("refused", motion=False, visible=True)
    wait_for(lambda: all(r in rvd.shown for r in text))
    quiet(rvd)
    rvd.regions = False
    asked = rvd.asked
    ctl({"cmd": "remove-element", "name": "time"})
    time.sleep(7.5)
    asked = rvd.asked - asked
    check("removed while rvd refuses: asked once more and then let be", asked == 4,
          "asked %d times" % asked)
    rvd.regions = True
    rod.stop("refused")

    print("Results: %d passed, %d failed" % (PASS, len(FAILED)))
    return 1 if FAILED else 0


if __name__ == "__main__":
    sys.exit(main())
