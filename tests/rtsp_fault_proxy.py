#!/usr/bin/env python3
"""rtsp_fault_proxy.py -- a TCP proxy between an RTSP client and server that
damages the interleaved media on its way to the client.

  rtsp_fault_proxy.py LISTEN_PORT SERVER_PORT [--drop N] [--stall-after S]

--drop N         drop every Nth RTP packet on channel 0 (a packet-loss link)
--stall-after S  stop forwarding media S seconds into the stream, keeping the
                 connection open (a camera that hangs)
--skip A:S       A seconds in, leave out the frames of S seconds and renumber the
                 rest, as a server that throws away frames before it packs them
--cut-first S    close the first connection after S seconds of media
--dump FILE      write every RTP packet on channel 0, as forwarded, to FILE as
                 [u16 big-endian length][packet] (test vectors for depacketizers)

RTSP replies pass through untouched. One client at a time; prints
"proxy ready" once listening.
"""

import argparse
import socket
import threading
import time


def pump_up(src, dst):
    try:
        while True:
            d = src.recv(65536)
            if not d:
                break
            dst.sendall(d)
    except OSError:
        pass
    for s in (src, dst):
        try:
            s.shutdown(socket.SHUT_RDWR)
        except OSError:
            pass


def pump_down(src, dst, drop, stall_after, dump=None, skip=None, cut=0):
    buf = b""
    skipping, skipped, last_ts = False, 0, None
    n = 0
    start = None
    try:
        while True:
            d = src.recv(65536)
            if not d:
                break
            buf += d
            out = b""
            while buf:
                if buf[0:1] == b"$":
                    if len(buf) < 4:
                        break
                    ln = 4 + ((buf[2] << 8) | buf[3])
                    if len(buf) < ln:
                        break
                    frame, buf = buf[:ln], buf[ln:]
                    if start is None:
                        start = time.monotonic()
                    if stall_after and time.monotonic() - start > stall_after:
                        continue
                    if cut and time.monotonic() - start > cut:
                        raise OSError("cut")
                    if frame[1] == 0 and skip and len(frame) >= 16:
                        if frame[8:12] != last_ts:  # a frame starts
                            t = time.monotonic() - start
                            skipping = skip[0] <= t < skip[0] + skip[1]
                        last_ts = frame[8:12]
                        if skipping:
                            skipped += 1
                            continue
                        seq = (((frame[6] << 8) | frame[7]) - skipped) & 0xFFFF
                        frame = frame[:6] + bytes((seq >> 8, seq & 0xFF)) + frame[8:]
                    if frame[1] == 0:
                        n += 1
                        if drop and n % drop == 0:
                            continue
                        if dump:
                            dump.write(frame[2:4] + frame[4:])
                    out += frame
                else:
                    end = buf.find(b"\r\n\r\n")
                    if end < 0:
                        break
                    head = buf[: end + 4]
                    clen = 0
                    for line in head.split(b"\r\n"):
                        if line.lower().startswith(b"content-length:"):
                            clen = int(line.split(b":", 1)[1])
                    if len(buf) < end + 4 + clen:
                        break
                    out += buf[: end + 4 + clen]
                    buf = buf[end + 4 + clen :]
            if out:
                dst.sendall(out)
    except OSError:
        pass
    for s in (src, dst):
        try:
            s.shutdown(socket.SHUT_RDWR)
        except OSError:
            pass


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("listen", type=int)
    ap.add_argument("server", type=int)
    ap.add_argument("--drop", type=int, default=0)
    ap.add_argument("--stall-after", type=float, default=0)
    ap.add_argument("--skip", help="A:S, in seconds")
    ap.add_argument("--cut-first", type=float, default=0)
    ap.add_argument("--dump")
    a = ap.parse_args()
    skip = tuple(float(x) for x in a.skip.split(":")) if a.skip else None
    cut = a.cut_first
    ls = socket.socket()
    ls.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    ls.bind(("127.0.0.1", a.listen))
    ls.listen(4)
    print("proxy ready", flush=True)
    while True:
        c, _ = ls.accept()
        s = socket.create_connection(("127.0.0.1", a.server))
        threading.Thread(target=pump_up, args=(c, s), daemon=True).start()
        threading.Thread(
            target=pump_down,
            args=(s, c, a.drop, a.stall_after, open(a.dump, "ab", buffering=0) if a.dump else None, skip, cut),
            daemon=True,
        ).start()
        cut = 0


if __name__ == "__main__":
    main()
