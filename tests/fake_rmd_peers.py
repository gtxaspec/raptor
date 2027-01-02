#!/usr/bin/env python3
"""fake_rmd_peers.py DIR -- the daemons rmd talks to, for test-rmd.sh

Answers on rai.sock with the boxes in DIR/boxes (a line "class:label:x0:x1:y1",
and ":id" for a numbered object, on a 1000x500 picture; no file, no answer), and on rmr.sock at once,
or not at all while DIR/deaf is there. DIR/log has each command and when it came:
"seconds socket command".
"""
import json, os, socket, sys, threading, time

work = sys.argv[1]
log = open(os.path.join(work, "log"), "a", buffering=1)


def read(conn, n):
    data = b""
    while len(data) < n:
        part = conn.recv(n - len(data))
        if not part:
            raise OSError("closed")
        data += part
    return data


def rai(cmd):
    try:
        with open(os.path.join(work, "boxes")) as f:
            rows = [r.strip().split(":") for r in f if r.strip()]
    except FileNotFoundError:
        return None
    now = time.monotonic_ns() // 1000
    if cmd == "ivs-status":
        return {"status": "ok", "active": True, "motion": bool(rows), "persons": len(rows), "timestamp": now}
    boxes = [{"x0": int(a), "y0": 0, "x1": int(b), "y1": int(y), "confidence": 0.9, "class": int(c), "label": name}
             | ({"id": int(i[0])} if i else {})
             for c, name, a, b, y, *i in rows]
    rai.last = now if boxes else getattr(rai, "last", 0)
    return {"status": "ok", "width": 1000, "height": 500, "timestamp": rai.last, "detections": boxes}


def rmr(cmd):
    return None if os.path.exists(os.path.join(work, "deaf")) else {"status": "ok"}


def answer(conn, name, reply):
    try:
        with conn:
            text = read(conn, int.from_bytes(read(conn, 2), "big")).decode()
            log.write("%.3f %s %s\n" % (time.monotonic(), name, text))
            r = reply(json.loads(text)["cmd"])
            if r is None:
                time.sleep(3)
                return
            out = json.dumps(r).encode()
            conn.sendall(len(out).to_bytes(2, "big") + out)
    except OSError:
        pass


def serve(name, reply):
    path = "/var/run/rss/%s.sock" % name
    if os.path.exists(path):
        os.unlink(path)
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.bind(path)
    s.listen(16)
    while True:
        conn, _ = s.accept()
        threading.Thread(target=answer, args=(conn, name, reply), daemon=True).start()


threading.Thread(target=serve, args=("rai", rai), daemon=True).start()
serve("rmr", rmr)
