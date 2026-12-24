#!/bin/bash
#
# test-rcd-rtsp.sh -- rcd's rtsp driver against raptor's own rsd
#
# A fake camera is ringfeed playing clips into the main (H.264) and sub
# (H.265) rings and rsd serving them over RTSP with Digest auth. rcd pulls
# both as camera1 and camera2 into s1_main and s2_main. The test checks the
# rings decode and carry stream info, rsd re-serves rcd's ring, a camera
# that goes away is noticed and comes back, packet loss is dropped and
# counted, a hung camera is noticed, and a wrong login is reported.
#
# Runs in a private user, mount and network namespace (its own ports,
# /dev/shm and /run). Requires: asan-out (./build-asan.sh), python3, ffmpeg
# with libx264 and libx265.

set -u
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
RAPTOR_DIR="$(dirname "$SCRIPT_DIR")"
OUT="${RCD_OUT:-$RAPTOR_DIR/asan-out}"

if [ -z "${RCD_RTSP_NS:-}" ]; then
	for t in python3 ffmpeg ffprobe; do
		command -v "$t" > /dev/null || { echo "test-rcd-rtsp: $t not installed, skipping"; exit 0; }
	done
	for f in rcd rsd ringdump raptorctl ringfeed; do
		[ -e "$OUT/$f" ] || { echo "test-rcd-rtsp: run ./build-asan.sh first ($f)"; exit 1; }
	done
	if ! unshare -Urmn true 2> /dev/null; then
		echo "SKIP: unshare -Urmn unavailable"
		exit 0
	fi
	exec unshare -Urmn env RCD_RTSP_NS=1 RCD_RTSP_KEEP="${RCD_RTSP_KEEP:-}" sh -c 'mount -t tmpfs none /dev/shm &&
		mount -t tmpfs none /run && mkdir -p /run/rss && mkdir -p /var/run/rss 2>/dev/null;
		ip link set lo up && exec bash "$0"' "$0"
fi

WORK=$(mktemp -d /tmp/test-rcd-rtsp.XXXXXX)
PASS=0
FAIL=0
PIDS=()
pass() { echo "  PASS  $1"; PASS=$((PASS + 1)); }
fail() { echo "  FAIL  $1"; FAIL=$((FAIL + 1)); }
cleanup() {
	for p in "${PIDS[@]}"; do kill "$p" 2> /dev/null; done
	wait 2> /dev/null
	if [ -n "${RCD_RTSP_KEEP:-}" ]; then echo "kept $WORK"; else rm -rf "${WORK:?}"; fi
}
trap cleanup EXIT
export ASAN_OPTIONS="log_path=$WORK/asan:detect_leaks=1"

# ── clips, framed for ringfeed: [u32 len][u8 key][i64 pts_us][access unit] ──
ffmpeg -v error -f lavfi -i testsrc=size=320x240:rate=25 -frames:v 250 -pix_fmt yuv420p \
	-c:v libx264 -bf 0 -g 25 -x264-params repeat-headers=1 -f h264 "$WORK/a.h264" || exit 1
ffmpeg -v error -f lavfi -i testsrc=size=320x240:rate=15 -frames:v 150 -pix_fmt yuv420p \
	-c:v libx265 -x265-params log-level=error:bframes=0:keyint=15:repeat-headers=1 -f hevc "$WORK/b.hevc" || exit 1
frame() { # in fmt fps out
	ffprobe -v error -f "$2" -show_entries packet=size,flags -of csv=p=0 "$1" > "$WORK/pk"
	python3 -I - "$1" "$WORK/pk" "$3" "$4" << 'PY'
import struct, sys
es = open(sys.argv[1], "rb").read()
fps = int(sys.argv[3]); pos = 0
with open(sys.argv[4], "wb") as o:
    for i, line in enumerate(open(sys.argv[2])):
        size, flags = line.strip().split(",")[:2]
        size = int(size)
        o.write(struct.pack("<IBq", size, 1 if "K" in flags else 0, i * 1000000 // fps))
        o.write(es[pos:pos + size]); pos += size
assert pos == len(es)
PY
}
frame "$WORK/a.h264" h264 25 "$WORK/a.frm" || exit 1
frame "$WORK/b.hevc" hevc 15 "$WORK/b.frm" || exit 1
# still noise: keyframes over 1 MB, the frames between them tiny
ffmpeg -v error -f lavfi -i "color=gray:size=1920x1080:rate=5,noise=alls=100" -frames:v 1 -pix_fmt yuv420p \
	"$WORK/noise.png" || exit 1
ffmpeg -v error -loop 1 -framerate 5 -i "$WORK/noise.png" -frames:v 10 -pix_fmt yuv420p \
	-c:v libx264 -preset ultrafast -qp 14 -bf 0 -g 5 -x264-params repeat-headers=1 -f h264 "$WORK/big.h264" || exit 1
frame "$WORK/big.h264" h264 5 "$WORK/big.frm" || exit 1

# ringfeed frees nothing when it is stopped early
ASAN_OPTIONS="log_path=$WORK/asan:detect_leaks=0" "$OUT/ringfeed" 600 main:0:320:240:25:64:2048:"$WORK/a.frm" sub:1:320:240:15:64:1024:"$WORK/b.frm" \
	> "$WORK/ringfeed.log" 2>&1 &
PIDS+=($!)
FEED_PID=$!
sleep 1

cat > "$WORK/cam.conf" << EOF
[rtsp]
port = 18554
username = nvr
password = t3st-only
[log]
level = info
EOF
cam_start() {
	"$OUT/rsd" -c "$WORK/cam.conf" -f > "$WORK/rsd.log" 2>&1 &
	PIDS+=($!)
	CAM_PID=$!
	for _ in $(seq 50); do
		(echo > /dev/tcp/127.0.0.1/18554) 2> /dev/null && return 0
		sleep 0.1
	done
	return 1
}
cam_start || { echo "fake camera (rsd) did not start"; cat "$WORK/rsd.log"; exit 1; }

python3 -u "$SCRIPT_DIR/rtsp_fault_proxy.py" 18555 18554 --drop 50 > "$WORK/proxy-drop.log" 2>&1 &
PIDS+=($!)
python3 -u "$SCRIPT_DIR/rtsp_fault_proxy.py" 18556 18554 --stall-after 3 > "$WORK/proxy-stall.log" 2>&1 &
PIDS+=($!)
python3 -u "$SCRIPT_DIR/rtsp_fault_proxy.py" 18557 18554 --skip 3:1 > "$WORK/proxy-skip.log" 2>&1 &
PIDS+=($!)
python3 -u "$SCRIPT_DIR/rtsp_fault_proxy.py" 18558 18554 --cut-first 0.7 > "$WORK/proxy-cut.log" 2>&1 &
PIDS+=($!)

# camera1 and camera2 straight from rsd; a camera through the lossy proxy
# would take a third slot, so loss and stalls are run on camera1 later
cat > "$WORK/raptor.conf" << EOF
[cameras]
enabled = true
iface =
dhcp = false
power_cycle = false
power_gpio = -1

[camera1]
enabled = true
type = rtsp
url = rtsp://nvr:t3st-only@127.0.0.1:18554/stream0
slot = 1
sub = false

[camera2]
enabled = true
type = rtsp
url = rtsp://nvr:t3st-only@127.0.0.1:18554/stream1
slot = 2
sub = false
EOF

rcd_start() {
	"$OUT/rcd" -c "$WORK/raptor.conf" -f -d >> "$WORK/rcd.log" 2>&1 &
	PIDS+=($!)
	RCD_PID=$!
}
rcd_start

ctl() { "$OUT/raptorctl" rcd "$@" 2> /dev/null; }
cam_field() { # camera field
	ctl status | python3 -c "
import json, sys
d = json.load(sys.stdin)
c = [c for c in d['cameras'] if c['camera'] == $1][0]
v = c
for k in '$2'.split('.'):
    v = v[int(k)] if isinstance(v, list) else v[k]
print(v)" 2> /dev/null
}
wait_state() { # camera state seconds
	for _ in $(seq $(($3 * 10))); do
		[ "$(cam_field "$1" state)" = "$2" ] && return 0
		sleep 0.1
	done
	return 1
}
decode() { # ring codec frames fields
	"$OUT/ringdump" "$1" -d -s -n "$3" 2> /dev/null | ffprobe -v quiet -f "$2" -count_frames \
		-select_streams v:0 -show_entries "stream=$4" -of csv=p=0 -
}

echo "=== rcd rtsp ==="
if wait_state 1 streaming 10; then pass "camera1 streaming (Digest login)"; else fail "camera1 streaming"; tail -20 "$WORK/rcd.log"; fi
if wait_state 2 streaming 10; then pass "camera2 streaming"; else fail "camera2 streaming"; fi
sleep 4

HDR=$("$OUT/ringdump" s1_main 2>&1)
echo "$HDR" | grep -q "320x240" && pass "s1_main stream info 320x240" || fail "s1_main stream info: $(echo "$HDR" | head -5)"
if echo "$HDR" | grep -q "drop_source=0 drop_publish=0"; then
	pass "s1_main no lost frames"
else
	fail "s1_main lost frames: $(echo "$HDR" | grep -i 'seq\|drop')"
fi
N=$(decode s1_main h264 60 codec_name,width,height,nb_read_frames)
case "$N" in
h264,320,240,*) pass "s1_main decodes ($N)" ;;
*) fail "s1_main decodes: '$N'" ;;
esac
N=$(decode s2_main hevc 30 codec_name,width,height,nb_read_frames)
case "$N" in
hevc,320,240,*) pass "s2_main decodes h265 ($N)" ;;
*) fail "s2_main decodes h265: '$N'" ;;
esac
FPS=$(cam_field 1 streams.0.fps)
[ "$FPS" = "25" ] && pass "camera1 frame rate 25" || fail "camera1 frame rate: $FPS"
FPS=$(cam_field 2 streams.0.fps)
[ "$FPS" = "15" ] && pass "camera2 frame rate 15" || fail "camera2 frame rate: $FPS"
[ "$(cam_field 1 streams.0.dropped)" = "0" ] && pass "camera1 no dropped units" || fail "camera1 dropped units"

# rsd's Digest nonces last 60 s: a session's keepalives must log in again
S1=$(cam_field 1 sessions)
sleep 65
if [ "$(cam_field 1 state)" = streaming ] && [ "$(cam_field 1 sessions)" = "$S1" ]; then
	pass "session outlives the login nonce (65 s, keepalives re-authenticate)"
	if grep -q "camera1: main: login renewed" "$WORK/rcd.log"; then
		pass "the login was renewed on a keepalive's 401"
	else
		fail "no login renewal in rcd's log"
	fi
else
	fail "session outlives the login nonce ($(cam_field 1 state), $(cam_field 1 error))"
fi

# the camera goes away and comes back
S0=$(cam_field 1 sessions)
kill "$CAM_PID"
wait "$CAM_PID" 2> /dev/null
if wait_state 1 error 8; then pass "camera loss detected ($(cam_field 1 error))"; else fail "camera loss detected"; fi
cam_start || fail "fake camera restart"
if wait_state 1 streaming 15 && [ "$(cam_field 1 sessions)" -gt "$S0" ]; then
	pass "camera1 reconnects"
else
	fail "camera1 reconnects ($(cam_field 1 state), $(cam_field 1 error))"
fi

# rsd, restarted while s1_main exists, serves rcd's ring as stream2: the round trip
sleep 2
N=$(timeout 10 ffprobe -v quiet -rtsp_transport tcp -count_frames -read_intervals "%+3" \
	-select_streams v:0 -show_entries stream=codec_name,width,nb_read_frames -of csv=p=0 \
	"rtsp://nvr:t3st-only@127.0.0.1:18554/stream2")
case "$N" in
h264,320,*) pass "rsd re-serves s1_main ($N)" ;;
*) fail "rsd re-serves s1_main: '$N'" ;;
esac

# packet loss, a hung camera and a wrong login, each on camera1
reconfig() { # url
	kill "$RCD_PID"
	wait "$RCD_PID" 2> /dev/null
	python3 -I - "$WORK/raptor.conf" "$1" << 'PY'
import re, sys
p, url = sys.argv[1], sys.argv[2]
s = open(p).read()
s = re.sub(r"(\[camera1\][^\[]*?url = )\S+", lambda m: m.group(1) + url, s, count=1)
open(p, "w").write(s)
PY
	rcd_start
}

reconfig "rtsp://nvr:t3st-only@127.0.0.1:18555/stream0"
wait_state 1 streaming 10 || fail "streaming through the lossy proxy"
sleep 4
DROP=$(cam_field 1 streams.0.dropped)
[ "${DROP:-0}" -gt 0 ] && pass "lost packets drop their units ($DROP)" || fail "lost packets not dropped"
PUB=$("$OUT/ringdump" s1_main 2>&1 | sed -n 's/.*drop_publish=\([0-9]*\).*/\1/p')
[ "${PUB:-0}" -gt 0 ] && pass "dropped units counted in the ring's drop_publish ($PUB)" || fail "drops not counted in the ring"

# a camera that throws away a second of frames: no packet is missing
reconfig "rtsp://nvr:t3st-only@127.0.0.1:18557/stream0"
wait_state 1 streaming 10 || fail "streaming through the skipping proxy"
sleep 5
SRC=$("$OUT/ringdump" s1_main 2>&1 | sed -n 's/.*drop_source=\([0-9]*\).*/\1/p')
if [ "${SRC:-0}" -ge 20 ] && [ "$SRC" -le 30 ] && [ "$(cam_field 1 streams.0.dropped)" = 0 ]; then
	pass "a second of frames the camera skipped is counted (drop_source $SRC)"
else
	fail "frames the camera skipped: drop_source ${SRC:-?}, dropped $(cam_field 1 streams.0.dropped)"
fi

# a first session under a second: the next one is a restart of the clock all the same
reconfig "rtsp://nvr:t3st-only@127.0.0.1:18558/stream0"
for _ in $(seq 100); do [ "$(cam_field 1 sessions)" = 2 ] && break; sleep 0.1; done
R=$(cam_field 1 streams.0.camera_restarts)
if [ "$(cam_field 1 sessions)" = 2 ] && [ "$R" = 1 ]; then
	pass "a short first session restarts the camera's clock"
else
	fail "after a short first session: sessions $(cam_field 1 sessions), camera_restarts ${R:-?}"
fi

reconfig "rtsp://nvr:t3st-only@127.0.0.1:18556/stream0"
if wait_state 1 streaming 10 && wait_state 1 error 10; then
	pass "hung camera detected ($(cam_field 1 error))"
else
	fail "hung camera detected ($(cam_field 1 state))"
fi

reconfig "rtsp://nvr:wrong@127.0.0.1:18554/stream0"
sleep 3
ERR=$(cam_field 1 error)
case "$ERR" in
*"login refused"*) pass "wrong login reported ($ERR)" ;;
*) fail "wrong login reported: '$ERR'" ;;
esac
grep -q "t3st-only\|wrong@" "$WORK/rcd.log" && fail "credentials in rcd's log" || pass "no credentials in rcd's log"

# a keyframe larger than the ring is counted, and the small frames still arrive;
# the camera announces 25 fps and sends 5, which is not a loss
kill "$CAM_PID" "$FEED_PID" 2> /dev/null
wait "$CAM_PID" "$FEED_PID" 2> /dev/null
"$OUT/ringfeed" 60 main:0:1920:1080:25:16:16384:"$WORK/big.frm" > "$WORK/ringfeed-big.log" 2>&1 &
PIDS+=($!)
sleep 1
cam_start || fail "fake camera restart, large keyframes"
sed -i '/^\[camera2\]/,$d; s/^sub = false/&\nmain_frame_kb = 8192\nmain_data_mb = 1/' "$WORK/raptor.conf"
reconfig "rtsp://nvr:t3st-only@127.0.0.1:18554/stream0"
wait_state 1 streaming 10 || fail "streaming with large keyframes"
sleep 4
KEYS=$(cam_field 1 streams.0.keyframes)
DROP=$(cam_field 1 streams.0.dropped)
FRAMES=$(cam_field 1 streams.0.frames)
if [ "$KEYS" = 0 ] && [ "${DROP:-0}" -gt 0 ]; then
	pass "keyframes over the ring size counted as dropped ($DROP)"
else
	fail "keyframes over the ring size: keyframes ${KEYS:-?}, dropped ${DROP:-?}"
fi
PUB=$("$OUT/ringdump" s1_main 2>&1 | sed -n 's/.*drop_publish=\([0-9]*\).*/\1/p')
[ "${PUB:-0}" -gt 0 ] && pass "and in the ring's drop_publish ($PUB)" || fail "refused frames not counted in the ring"
[ "${FRAMES:-0}" -gt 0 ] && pass "frames that fit are still published ($FRAMES)" || fail "no frame published"
SRC=$("$OUT/ringdump" s1_main 2>&1 | sed -n 's/.*drop_source=\([0-9]*\).*/\1/p')
FPS=$(cam_field 1 streams.0.fps)
[ "$FPS" = 25 ] && [ "$SRC" = 0 ] && pass "a camera below its announced rate loses nothing" || fail "announced $FPS fps, 5 sent: drop_source=${SRC:-?}"
N=$(grep -c "the ring refused it" "$WORK/rcd.log")
[ "$N" -ge 1 ] && [ "$N" -le 2 ] && pass "refused frames logged, not once each ($N)" || fail "refused frames logged $N times"

kill "$RCD_PID" "$CAM_PID" 2> /dev/null
wait "$RCD_PID" "$CAM_PID" 2> /dev/null
sleep 0.5
if ls "$WORK"/asan.* > /dev/null 2>&1; then
	fail "sanitizer reports"
	head -40 "$WORK"/asan.*
else
	pass "no sanitizer reports"
fi

echo
echo "Results: $PASS passed, $FAIL failed"
[ "$FAIL" = 0 ]
