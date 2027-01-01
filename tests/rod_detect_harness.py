#!/usr/bin/env python3
"""The detection overlay, with the real rod: memory only while there are boxes,
and the right picture at every step.

Runs inside the private user/mount/net namespace set up by test-rod-detect.sh,
with 8 MB of /dev/shm: "tmpfs", "ramfs" (cannot give memory back), "own" (a
section of its own in the config, before other elements) or "two" (an overlay on
each stream). A stand-in for rvd answers on rvd.sock with the boxes a case sets.
"""
import ctypes
import json
import os
import signal
import socket
import struct
import subprocess
import sys
import threading
import time

W, H = 640, 360
SIZE = W * H * 4
SHM = "/dev/shm/rss_osd_osd_1_detect"
MAIN = "/dev/shm/rss_osd_osd_0_detect"
FULL = 2 * SIZE // 1024
CASE = sys.argv[1]
WORK = os.environ["WORK"]
CONF = WORK + "/raptor.conf"
LOG = WORK + "/rod.log"
BOX = {"x0": 100, "y0": 80, "x1": 300, "y1": 200}
GREEN = b"\x00\xff\x00\xff"

boxes = []
failed = []
shown = b""
blanks = 0
asked = 0
pool = 0


def check(name, ok, detail=""):
    print("  %s  %s%s" % ("PASS" if ok else "FAIL", name, "" if ok else ": %s" % (detail,)), flush=True)
    if not ok:
        failed.append(name)


def recv_exact(conn, n):
    buf = b""
    while len(buf) < n:
        part = conn.recv(n - len(buf))
        if not part:
            return None
        buf += part
    return buf


def rvd():
    global asked, pool
    srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    srv.bind("/run/rss/rvd.sock")
    srv.listen(8)
    while True:
        conn, _ = srv.accept()
        try:
            with conn:
                head = recv_exact(conn, LEN.size)
                req = head and recv_exact(conn, LEN.unpack(head)[0])
                if not req:
                    continue
                resp = {"status": "ok"}
                req = json.loads(req)
                pool = req.get("pool_kb", pool)
                if req.get("cmd") == "ivs-detections":
                    now = list(boxes)
                    resp.update(count=len(now), detections=now)
                    asked += 1
                body = json.dumps(resp).encode()
                conn.sendall(LEN.pack(len(body)) + body)
        except OSError:
            pass  # rod gave up on a late answer, or was killed


def ask_rod(cmd, **args):
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as s:
        s.settimeout(5)
        try:
            s.connect("/run/rss/rod.sock")
            body = json.dumps({"cmd": cmd, **args}).encode()
            s.sendall(LEN.pack(len(body)) + body)
            head = recv_exact(s, LEN.size)
            return json.loads(recv_exact(s, LEN.unpack(head)[0]))["status"] if head else None
        except OSError as e:
            return str(e)


def held_kb(path=SHM):
    return os.stat(path).st_blocks // 2


def screen():
    """rvd's other half: it copies the active picture when the dirty flag is up,
    and shows that until the next time. The flag goes down first, as in rvd."""
    global shown, blanks
    while True:
        time.sleep(0.03)
        try:
            with open(SHM, "r+b") as f:
                width, height, _, size, active, dirty = struct.unpack("<4I2i", f.read(24))
                if not dirty or (width, height, size) != (W, H, SIZE):
                    continue
                f.seek(20)
                f.write(struct.pack("<i", 0))
                f.seek(4096 + active * SIZE)
                shown = f.read(SIZE)
                blanks += blank()
        except (OSError, struct.error):
            pass


def wait(cond, t=8.0):
    end = time.time() + t
    while time.time() < end:
        try:
            if cond():
                return True
        except (OSError, struct.error):
            pass
        time.sleep(0.05)
    return False


def polls(n):
    """Until rod has asked for boxes n times from now, and has dealt with the last"""
    end = asked + n + 1
    wait(lambda: asked >= end or rod.poll() is not None)


def child(argv, **kw):
    """Gone with this process, however that ends"""
    return subprocess.Popen(argv, preexec_fn=lambda: libc.prctl(1, signal.SIGKILL), **kw)  # PR_SET_PDEATHSIG


def start():
    global rod
    log = open(LOG, "ab")
    rod = child([os.environ["ROD_BIN"], "-f", "-c", CONF], stdout=log, stderr=log)


def fill(leave=64):
    st = os.statvfs("/dev/shm")
    with open("/dev/shm/filler", "wb") as f:
        f.write(b"x" * (st.f_bavail * st.f_bsize - leave * 1024))


def writer():
    """Another daemon: its file is created empty, and takes its memory page by page"""
    code = ("import mmap, os, time\n"
            "while True:\n"
            "    fd = os.open('/dev/shm/rss_ring_test', os.O_CREAT | os.O_TRUNC | os.O_RDWR)\n"
            "    os.ftruncate(fd, 400 << 10)\n"
            "    m = mmap.mmap(fd, 400 << 10)\n"
            "    for at in range(0, 400 << 10, 4096):\n"
            "        m[at] = 1\n"
            "        time.sleep(0.0005)\n"
            "    m.close()\n"
            "    os.close(fd)\n"
            "    os.unlink('/dev/shm/rss_ring_test')\n")
    return child([sys.executable, "-c", code])


def shortages():
    with open(LOG) as f:
        return f.read().count("no memory in /dev/shm")


def blank():
    return len(shown) == SIZE and not shown.strip(b"\0")


def boxed():
    """The outline's corner and edge, and nothing inside"""
    p = shown
    at = lambda x, y: p[(y * W + x) * 4:][:4]
    return len(p) == SIZE and at(100, 80) == GREEN and at(200, 80) == GREEN and at(200, 140) == b"\0" * 4


def main():
    with open(CONF, "w") as f:
        size = (W, H) if CASE == "two" else (1920, 1080)
        f.write("[stream0]\nwidth = %d\nheight = %d\n[stream1]\nwidth = %d\nheight = %d\n"
                "[osd]\nfont = %s\n[motion]\nenabled = true\n" % (*size, W, H, os.environ["ROD_TEST_FONT"]))
        if CASE in ("own", "two"):
            f.write("[osd.detect]\ntype = overlay\nsub_only = %s\n" % ("true" if CASE == "own" else "false"))
    threading.Thread(target=rvd, daemon=True).start()
    threading.Thread(target=screen, daemon=True).start()
    try:
        {"tmpfs": tmpfs, "ramfs": ramfs, "own": own, "two": two}[CASE]()
        rod.send_signal(signal.SIGTERM)
        try:
            code = rod.wait(10)
        except subprocess.TimeoutExpired:
            code = "timeout"
        check("rod stops cleanly", code == 0, code)
    finally:
        rod.kill()
    with open(LOG) as f:
        log = f.read()
    check("no sanitizer report", "Sanitizer" not in log, "")
    if failed:
        print(log[-4000:])
    print("%d failed" % len(failed))
    return 1 if failed else 0


def ramfs():
    """No fallocate: the memory stays, and the boxes come and go all the same"""
    start()
    for n in ("a box", "the next box"):
        boxes.append(BOX)
        check("ramfs, %s: drawn" % n, wait(boxed))
        boxes.clear()
        check("ramfs, %s goes: a blank picture" % n, wait(blank))
    check("ramfs: no shortage", shortages() == 0, shortages())


def again(sig):
    rod.send_signal(sig)
    rod.wait()
    start()


def own():
    """Created before the others in the config's order, it must not take their memory"""
    start()
    check("own section: no memory", wait(lambda: blanks and held_kb() <= 8), "see the log")
    fill(1700)
    again(signal.SIGTERM)
    polls(3)
    check("own section, started again with 1700 kB: rod runs on", rod.poll() is None, rod.returncode)
    check("own section, started again with 1700 kB: said once", shortages() == 1, shortages())
    check("own section: the other elements are there", os.path.exists("/dev/shm/rss_osd_osd_1_privacy"))
    os.unlink("/dev/shm/filler")
    boxes.append(BOX)
    check("own section: the box with room again", wait(boxed))


def two():
    """With room for one of them only"""
    both = lambda: (held_kb(MAIN), held_kb())
    start()
    check("two overlays: no memory", wait(lambda: blanks and max(both()) <= 8), "see the log")
    boxes.append(BOX)
    check("two overlays, a box: both have their memory", wait(lambda: boxed() and min(both()) >= FULL), "")
    boxes.clear()
    check("two overlays, the box goes: no memory", wait(lambda: max(both()) <= 8), both())

    fill(2500)
    boxes.append(BOX)
    polls(3)
    check("room for one, a box: rod runs on", rod.poll() is None, rod.returncode)
    check("room for one, a box: one has its memory", sorted(k >= FULL for k in both()) == [False, True], both())
    check("room for one, disable: answered", ask_rod("disable") == "ok" and ask_rod("enable") == "ok")
    boxes.clear()
    check("room for one, the box goes: no memory", wait(lambda: max(both()) <= 8), both())

    for sig in (signal.SIGTERM, signal.SIGKILL):
        name = "room for one, started again after %s: " % sig.name
        again(sig)
        polls(3)
        check(name + "rod runs on", rod.poll() is None, rod.returncode)
        boxes.append(BOX)
        polls(2)
        check(name + "and with a box", rod.poll() is None, rod.returncode)
        check(name + "and with disable", ask_rod("disable") == "ok" and ask_rod("enable") == "ok")
        boxes.clear()
        polls(2)
    os.unlink("/dev/shm/filler")
    boxes.append(BOX)
    check("two overlays with room again: both have their memory", wait(lambda: boxed() and min(both()) >= FULL), "")
    check("two overlays: rod runs on", rod.poll() is None, rod.returncode)


def tmpfs():
    global shown
    start()
    check("nothing detected: no memory", wait(lambda: blanks and held_kb() <= 8), "see the log")
    boxes.append(BOX)
    check("a box: drawn", wait(boxed))
    check("a box: both pictures have their memory", held_kb() >= FULL, held_kb())
    polls(2)
    check("a box that stays: still drawn", boxed())
    boxes.clear()
    check("the box goes: a blank picture", wait(blank))
    check("the box goes: the memory too", wait(lambda: held_kb() <= 8), held_kb())
    boxes.append(BOX)
    check("the next box: drawn", wait(boxed))

    seen = blanks  # the box is drawn again half a second later, so count them
    check("disable with a box: answered", ask_rod("disable") == "ok")
    check("disable with a box: a blank picture", wait(lambda: blanks > seen))
    check("enable: answered", ask_rod("enable") == "ok")
    check("enable: the box again", wait(boxed))

    rod.kill()
    rod.wait()
    boxes.clear()
    start()
    check("killed with a box and started again: a blank picture", wait(blank))
    check("killed with a box and started again: no memory", wait(lambda: held_kb() <= 8), held_kb())

    for n in (1, 2):
        fill()
        boxes.append(BOX)
        polls(3)
        check("/dev/shm full: rod runs on", rod.poll() is None, "exit %s" % rod.returncode)
        check("/dev/shm full: no box, no memory", held_kb() <= 8, held_kb())
        check("/dev/shm full: said once each time", shortages() == n, shortages())
        if n == 1:
            check("/dev/shm full, disable: answered", ask_rod("disable") == "ok")
            check("/dev/shm full, disable: rod runs on", rod.poll() is None, rod.returncode)
            check("/dev/shm full, enable: answered", ask_rod("enable") == "ok")
        os.unlink("/dev/shm/filler")
        check("room again: the box is drawn", wait(boxed))
        boxes.clear()
        check("and goes again", wait(lambda: blank() and held_kb() <= 8), held_kb())

    # Killed with a box and no room but what the overlay holds, and rvd has the file open
    boxes.append(BOX)
    wait(boxed)
    fill()
    said = shortages()
    with open(SHM, "rb"):
        rod.kill()
        rod.wait()
        shown = b""
        start()
        check("killed with a box, /dev/shm full: the box is drawn again", wait(boxed))
        check("killed with a box, /dev/shm full: no shortage", shortages() == said, shortages() - said)
    os.unlink("/dev/shm/filler")
    boxes.clear()
    wait(lambda: blank() and held_kb() <= 8)

    # A restart creates the overlay anew, and its memory may be gone by then
    for how, sig, leave in (("stopped", signal.SIGTERM, 1536), ("killed", signal.SIGKILL, 64)):
        name = "%s with %d kB left in /dev/shm and started again" % (how, leave)
        said = shortages()
        fill(leave)
        again(sig)
        boxes.append(BOX)
        polls(3)
        check(name + ": rod runs on", rod.poll() is None, "exit %s" % rod.returncode)
        check(name + ": said once", shortages() == said + 1, shortages() - said)
        os.unlink("/dev/shm/filler")
        check(name + ": the box with room again", wait(boxed))
        boxes.clear()
        check(name + ": and goes again", wait(lambda: blank() and held_kb() <= 8))

    # Another daemon that needs what is left: rod may not take all of it, not for a moment
    fill(1700)
    other = writer()
    boxes.append(BOX)
    polls(5)
    check("no room for a box: another daemon writes on", other.poll() is None, other.returncode)
    boxes.clear()
    again(signal.SIGTERM)
    polls(5)
    ask_rod("set-font-size", value=24)
    check("no room at a start: the OSD pool is sized for the boxes", pool > FULL // 2, pool)
    check("no room at a start: another daemon writes on", other.poll() is None, other.returncode)
    other.kill()
    other.wait()
    os.unlink("/dev/shm/filler")
    wait(lambda: blank() and held_kb() <= 8)

    # Or that has a file and has not written to all of it yet
    with open("/dev/shm/rss_ring_test", "w+b") as f:
        f.truncate(1000 << 10)
        fill(2200)
        said = shortages()
        boxes.append(BOX)
        polls(3)
        check("room that a ring needs: no box, no memory", held_kb() <= 8, held_kb())
        check("room that a ring needs: said once", shortages() == said + 1, shortages() - said)
        try:
            wrote = os.pwrite(f.fileno(), b"x" * (1000 << 10), 0)
        except OSError as e:
            wrote = e
        check("room that a ring needs: it is there", wrote == 1000 << 10, wrote)
    os.unlink("/dev/shm/rss_ring_test")
    check("room that a ring gave back: the box is drawn", wait(boxed))
    boxes.clear()
    wait(lambda: blank() and held_kb() <= 8)
    os.unlink("/dev/shm/filler")

    # A text element may have the overlay's name. It is drawn every second.
    check("a text named detect: answered", ask_rod("remove-element", name="detect") == "ok"
          and ask_rod("add-element", name="detect", type="text", template="%time%") == "ok")
    time.sleep(1.5)
    held = held_kb()
    fill()
    polls(3)
    check("a text named detect, /dev/shm full: rod runs on", rod.poll() is None, rod.returncode)
    check("a text named detect keeps its memory", held_kb() >= held > 8, (held, held_kb()))
    os.unlink("/dev/shm/filler")


rod = None
libc = ctypes.CDLL(None)
LEN = struct.Struct(">H")
sys.exit(main())
