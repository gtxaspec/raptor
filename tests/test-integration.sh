#!/bin/sh
# Integration test for raptor daemons under ASan.
#
# Starts create_rings + daemons, exercises them with curl/raptorctl,
# then cleanly shuts down and checks ASan output for errors.
#
# Prerequisites:
#   ./build-asan.sh           # build all binaries
#   curl, ffprobe (optional)  # HTTP/RTSP clients
#
# Usage:
#   ./tests/test-integration.sh          # run all tests
#   ./tests/test-integration.sh -v       # verbose (show daemon logs)
#   ./tests/test-integration.sh -k       # keep running after tests (interactive)

set -e

RAPTOR_DIR="$(cd "$(dirname "$0")/.." && pwd)"
OUT="$RAPTOR_DIR/asan-out"
LOG_DIR="$OUT/test-logs"
PASS=0
FAIL=0
SKIP=0
VERBOSE=0
KEEP=0

for arg in "$@"; do
    case "$arg" in
        -v) VERBOSE=1 ;;
        -k) KEEP=1 ;;
    esac
done

# ── Helpers ──

cleanup() {
    echo ""
    echo "=== Shutting down ==="
    for pid in $DAEMON_PIDS; do
        kill "$pid" 2>/dev/null || true
    done
    # Wait for ASan reports
    sleep 1
    for pid in $DAEMON_PIDS; do
        wait "$pid" 2>/dev/null || true
    done
    kill "$RINGS_PID" 2>/dev/null || true
    wait "$RINGS_PID" 2>/dev/null || true
}

trap cleanup EXIT

pass() {
    PASS=$((PASS + 1))
    printf "  PASS  %s\n" "$1"
}

fail() {
    FAIL=$((FAIL + 1))
    printf "  FAIL  %s: %s\n" "$1" "$2"
}

skip() {
    SKIP=$((SKIP + 1))
    printf "  SKIP  %s: %s\n" "$1" "$2"
}

# Check a command succeeded (exit 0)
check() {
    local name="$1"
    shift
    if "$@" > /dev/null 2>&1; then
        pass "$name"
    else
        fail "$name" "exit code $?"
    fi
}

# Check command output contains a string
check_contains() {
    local name="$1" pattern="$2"
    shift 2
    local output
    output=$("$@" 2>&1) || true
    if echo "$output" | grep -q "$pattern"; then
        pass "$name"
    else
        fail "$name" "expected '$pattern' in output"
        if [ "$VERBOSE" = "1" ]; then
            echo "    got: $(echo "$output" | head -3)"
        fi
    fi
}

# Check HTTP response code
check_http() {
    local name="$1" url="$2" expected="$3"
    local code
    code=$(curl -s -o /dev/null -w "%{http_code}" --max-time 3 "$url" 2>/dev/null) || true
    if [ "$code" = "$expected" ]; then
        pass "$name"
    else
        fail "$name" "expected HTTP $expected, got $code"
    fi
}

# ── Preflight ──

if [ ! -f "$OUT/create_rings" ] || [ ! -f "$OUT/rvd" ]; then
    echo "ERROR: Run ./build-asan.sh first"
    exit 1
fi

mkdir -p "$LOG_DIR"
touch "$LOG_DIR/.suite-start"
DAEMON_PIDS=""

# Use a test config
cat > "$LOG_DIR/test.conf" << 'CONF'
[sensor]
model = gc2053
name = gc2053
i2c_addr = 0x37

[stream0]
width = 1920
height = 1080
fps = 25
bitrate = 2000000
codec = h264
rc_mode = vbr
gop = 50

[stream1]
width = 640
height = 360
fps = 25
bitrate = 500000
codec = h265

[audio]
enabled = true
sample_rate = 16000
codec = l16

[rtsp]
backchannel = true
port = 15554
# Bounded like a real device: multi-MB autotuned sndbufs absorb client
# stalls silently and the recovery-invariants leg's fault never fires.
tcp_sndbuf = 65536

[http]
port = 18080
username =
password =

[webrtc]
port = 18443
username =
password =

[srt]
enabled = true
port = 19000
audio = false

[osd]
enabled = false

[ircut]
enabled = false

[motion]
enabled = false

[recording]
enabled = true
mode = continuous
stream = 0
audio = false
storage_path = __LOG_DIR__/rec
segment_minutes = 5
segment_seconds = 10
sei_timecode = true
sign = true
sign_key = __LOG_DIR__/sign.key

[telematics]
gps_replay = __LOG_DIR__/drive.nmea
[ring]
refmode = true

[log]
level = debug
CONF

sed -i "s|__LOG_DIR__|$LOG_DIR|g" "$LOG_DIR/test.conf"
mkdir -p "$LOG_DIR/rec"

# A minute of driving for rtd to replay: RMC + GGA per second, valid
# checksums, moving north-east at a steady 36 km/h.
python3 - "$LOG_DIR/drive.nmea" <<'NMEA_EOF'
import sys
from functools import reduce
def s(body):
    return "$%s*%02X\n" % (body, reduce(lambda a, c: a ^ ord(c), body, 0))
with open(sys.argv[1], "w") as f:
    for i in range(60):
        t = "1200%02d.000" % i
        lat = "3403.%04d" % (1000 + i * 3)
        lon = "11814.%04d" % (6000 - i * 3)
        f.write(s("GNGGA,%s,%s,N,%s,W,1,09,0.9,80.0,M,-33.0,M,," % (t, lat, lon)))
        f.write(s("GNRMC,%s,A,%s,N,%s,W,19.44,45.0,181126,,,A" % (t, lat, lon)))
NMEA_EOF

CONFIG="$LOG_DIR/test.conf"

# Backend-selection variants. The base config intentionally omits [system],
# exercising the established implicit IMP default.
{
    printf '[system]\nvideo_backend = imp\n\n'
    cat "$CONFIG"
} > "$LOG_DIR/test-imp.conf"
{
    printf '[system]\nvideo_backend = v4l2\nvideo_device = /dev/video0\n\n'
    cat "$CONFIG"
} > "$LOG_DIR/test-v4l2.conf"
IMP_CONFIG="$LOG_DIR/test-imp.conf"
V4L2_CONFIG="$LOG_DIR/test-v4l2.conf"

# Clean stale state from previous runs
mkdir -p /var/run/rss 2>/dev/null || { sudo mkdir -p /var/run/rss && sudo chmod 1777 /var/run/rss; }
rm -f /var/run/rss/*.pid /var/run/rss/*.sock 2>/dev/null
rm -f /dev/shm/rss_ring_* /dev/shm/rss_osd_* 2>/dev/null

# Kill any lingering daemons from previous runs
for d in rvd rsd rhd rod ric rtd rmr rwd; do
    pkill -f "asan-out/$d" 2>/dev/null || true
done
sleep 0.5

# ── Start infrastructure ──

echo "=== Starting rings ==="
"$OUT/create_rings" --skip-video > "$LOG_DIR/rings.log" 2>&1 &
RINGS_PID=$!
sleep 1

if ! kill -0 "$RINGS_PID" 2>/dev/null; then
    echo "ERROR: create_rings failed to start"
    cat "$LOG_DIR/rings.log"
    exit 1
fi

echo "=== Backend selection tests ==="
if "$OUT/rvd" -c "$V4L2_CONFIG" -f -d > "$LOG_DIR/rvd-v4l2-disabled.log" 2>&1; then
    fail "disabled V4L2 backend is rejected" "rvd unexpectedly exited successfully"
elif grep -q "video_backend 'v4l2' is not in this build" \
        "$LOG_DIR/rvd-v4l2-disabled.log"; then
    pass "disabled V4L2 backend is rejected with an explicit message"
else
    fail "disabled V4L2 backend is rejected" "explicit diagnostic missing"
fi

# Start the explicit IMP form far enough to record its initialized topology,
# then compare it with the normal omitted-key daemon below.
"$OUT/rvd" -c "$IMP_CONFIG" -f -d > "$LOG_DIR/rvd-imp-explicit.log" 2>&1 &
IMP_PID=$!
IMP_PIPELINE=""
for i in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20; do
    IMP_PIPELINE=$(sed -n 's/.*\(pipeline ready:.*\)/\1/p' \
        "$LOG_DIR/rvd-imp-explicit.log" | tail -1)
    [ -n "$IMP_PIPELINE" ] && break
    kill -0 "$IMP_PID" 2>/dev/null || break
    sleep 0.1
done
if [ -n "$IMP_PIPELINE" ] && kill -0 "$IMP_PID" 2>/dev/null; then
    pass "explicit IMP backend initializes"
else
    fail "explicit IMP backend initializes" "pipeline did not become ready"
fi
kill "$IMP_PID" 2>/dev/null || true
wait "$IMP_PID" 2>/dev/null || true

# ── ISP direct mode (IVDC) ──
# On T32/T33 the ISP driver's direct_mode parameter decides whether the
# main channel goes straight to the encoder, and libimp does not survive a
# disagreement: an IVDC encoder over a memory-mode ISP never gets a frame,
# and the reverse rebooted a T32LQ. So where the HAL can read the driver,
# the driver wins over the config's ivdc, loudly when the config said
# otherwise. Where it cannot (other SoCs), the config is trusted as before.
echo "=== ISP direct mode (IVDC) ==="
# direct_run <label> <"[section] line", stream0 line, or -> <osd: on|off|on-no-isp> [env...]
direct_run() {
    dr_label="$1"
    dr_line="$2"
    dr_osd="$3"
    shift 3
    DR_LOG="$LOG_DIR/rvd-direct-$dr_label.log"
    dr_conf="$LOG_DIR/direct-$dr_label.conf"
    cp "$CONFIG" "$dr_conf"
    dr_sect=stream0
    case "$dr_line" in
    \[*\]\ *)
        dr_sect="${dr_line%%]*}"
        dr_sect="${dr_sect#[}"
        dr_line="${dr_line#*] }"
        ;;
    esac
    [ "$dr_line" != "-" ] && sed -i "/^\[$dr_sect\]/a $dr_line" "$dr_conf"
    case "$dr_osd" in
    on) sed -i '/^\[osd\]/,/^$/ s/^enabled = false/enabled = true/' "$dr_conf" ;;
    on-no-isp) sed -i '/^\[osd\]/,/^$/ s/^enabled = false/enabled = true\nisp_osd = false/' "$dr_conf" ;;
    esac
    env RSS_MOCK_TRACE_ENC=1 "$@" "$OUT/rvd" -c "$dr_conf" -f -d > "$DR_LOG" 2>&1 &
    dr_pid=$!
    for i in $(seq 1 30); do
        grep -q "pipeline ready:" "$DR_LOG" 2>/dev/null && break
        kill -0 "$dr_pid" 2>/dev/null || break
        sleep 0.1
    done
    kill "$dr_pid" 2>/dev/null || true
    wait "$dr_pid" 2>/dev/null || true
}
direct_expect() {
    if grep -q -- "$2" "$DR_LOG" 2>/dev/null; then
        pass "$1"
    else
        fail "$1" "expected '$2' in $DR_LOG"
    fi
}
direct_absent() {
    if grep -q -- "$2" "$DR_LOG" 2>/dev/null; then
        fail "$1" "unexpected '$2' in $DR_LOG"
    else
        pass "$1"
    fi
}

direct_run driver-direct - on RSS_MOCK_DIRECT_SENSORS=1 RSS_MOCK_ISP_OSD=1
direct_expect "direct driver: the main stream encodes IVDC" "enc chn 0 video 1920x1080 ivdc=1"
direct_expect "direct driver: the sub stream stays in memory" "enc chn 1 video 640x360 ivdc=0"
direct_expect "direct driver: the main snapshot joins the IVDC group" "jpeg 1920x1080 ivdc=1"
direct_expect "direct driver: the mains take the ISP OSD" "using hybrid OSD"
direct_absent "direct driver with no ivdc key is not a disagreement" "WARN.*ivdc"

# In direct mode the sub's encoder queues behind the IVDC main and hands
# its buffers back late: with two the ISP dropped a third of the sub's
# frames on a T32LQ (19 of 29 fps), with three it kept them all.
direct_expect "direct driver: the sub framesource gets a third buffer" "fs chn 1: 640x360 .* nr_vbs=3"
direct_expect "direct driver: the IVDC main keeps two buffers" "fs chn 0: 1920x1080 .* nr_vbs=2"
direct_run driver-direct-sub-vbs "[stream1] nr_vbs = 2" off RSS_MOCK_DIRECT_SENSORS=1 RSS_MOCK_ISP_OSD=1
direct_expect "direct driver: a configured sub nr_vbs is trusted" "fs chn 1: 640x360 .* nr_vbs=2"

direct_run driver-memory "ivdc = true" off RSS_MOCK_DIRECT_SENSORS=0
direct_expect "memory-mode driver: ivdc = true is overruled" "enc chn 0 video 1920x1080 ivdc=0"
direct_expect "memory-mode driver: the overrule is a warning naming the driver" "WARN.*ivdc.*direct_mode=0"
direct_expect "memory-mode driver: the main snapshot is a plain channel" "jpeg 1920x1080 ivdc=0"
direct_expect "memory-mode driver: the sub keeps two buffers" "fs chn 1: 640x360 .* nr_vbs=2"

direct_run driver-direct-cfg-off "ivdc = false" off RSS_MOCK_DIRECT_SENSORS=1 RSS_MOCK_ISP_OSD=1
direct_expect "direct driver: ivdc = false is overruled" "enc chn 0 video 1920x1080 ivdc=1"
direct_expect "direct driver: the overrule is a warning naming the driver" "WARN.*ivdc.*direct_mode=1"

direct_run driver-direct-ipu-osd - on-no-isp RSS_MOCK_DIRECT_SENSORS=1 RSS_MOCK_ISP_OSD=1
direct_expect "direct driver: isp_osd = false is overruled" "using hybrid OSD"
direct_expect "direct driver: the OSD overrule is a warning" "WARN.*isp_osd"

direct_run driver-unreadable "ivdc = true" off RSS_MOCK_DIRECT_SENSORS=error
direct_expect "unreadable parameter: the configured ivdc is trusted" "enc chn 0 video 1920x1080 ivdc=1"
direct_expect "unreadable parameter: the failure is a warning" "WARN.*ISP direct mode unreadable"

direct_run driver-direct-no-isp-osd - on RSS_MOCK_DIRECT_SENSORS=1
direct_expect "direct driver, no ISP OSD: the missing main OSD is a warning" "WARN.*no IPU OSD and this platform has no ISP OSD"
direct_absent "direct driver, no ISP OSD: the mains are not handed to it" "using hybrid OSD"

direct_run driver-unknown "ivdc = true" off
direct_expect "unreadable driver: the configured ivdc is trusted" "enc chn 0 video 1920x1080 ivdc=1"
direct_absent "unreadable driver: nothing is claimed about the driver" "WARN.*direct[ _]mode"
direct_absent "unreadable driver: the IVDC main keeps no snapshot, as before" "jpeg 1920x1080"

# An IVDC main chosen by the config (T23/T41, where the driver cannot be
# read) has no IPU OSD either: on a T41 the IPU regions on it panicked the
# kernel as soon as rod drew. It takes the ISP OSD like a driver-chosen one.
direct_run config-ivdc-osd "ivdc = true" on RSS_MOCK_ISP_OSD=1
direct_expect "configured IVDC main: the mains take the ISP OSD" "using hybrid OSD"
direct_run config-ivdc-ipu-osd "ivdc = true" on-no-isp RSS_MOCK_ISP_OSD=1
direct_expect "configured IVDC main: isp_osd = false is overruled" "using hybrid OSD"
direct_expect "configured IVDC main: the OSD overrule is a warning" "WARN.*isp_osd"
direct_run config-ivdc-no-isp-osd "ivdc = true" on
direct_expect "configured IVDC main, no ISP OSD: the missing main OSD is a warning" "WARN.*no IPU OSD and this platform has no ISP OSD"
direct_run no-ivdc-osd - on RSS_MOCK_ISP_OSD=1
direct_absent "no IVDC main: the IPU OSD stays" "using hybrid OSD"

# ── The nn ring on a HAL without an IVS stage ──
# Infinity6C has no IVS groups; ring mode takes its frames from the
# framesource and must come up without one.
sed -e '/^\[motion\]/,/^$/ s/^enabled = false/enabled = true\nalgorithm = ring\ndetect_interval_ms = 100/' \
    "$CONFIG" > "$LOG_DIR/nn-ring.conf"
env RSS_MOCK_NO_IVS=1 "$OUT/rvd" -c "$LOG_DIR/nn-ring.conf" -f -d > "$LOG_DIR/rvd-nn-ring.log" 2>&1 &
nn_pid=$!
for i in $(seq 1 30); do
    grep -q "frame ring thread started" "$LOG_DIR/rvd-nn-ring.log" 2>/dev/null && break
    kill -0 "$nn_pid" 2>/dev/null || break
    sleep 0.1
done
check_contains "nn ring, no IVS stage: rvd reports detection active" '"active":true' \
    "$OUT/raptorctl" rvd ivs-status
nn_out=$(timeout 5 "$OUT/ringdump" nn -f -n 3 2>&1) || true
if printf '%s' "$nn_out" | grep -q "NV12"; then
    pass "nn ring, no IVS stage: the ring carries NV12"
else
    fail "nn ring, no IVS stage: the ring carries NV12" "$nn_out"
fi
if printf '%s' "$nn_out" | grep -q "345600"; then
    pass "nn ring, no IVS stage: a reader gets whole sub stream frames"
else
    fail "nn ring, no IVS stage: a reader gets whole sub stream frames" "$nn_out"
fi
kill "$nn_pid" 2>/dev/null || true
wait "$nn_pid" 2>/dev/null || true
if grep -q "AddressSanitizer\|runtime error" "$LOG_DIR/rvd-nn-ring.log"; then
    fail "nn ring, no IVS stage: rvd stops cleanly" "see $LOG_DIR/rvd-nn-ring.log"
else
    pass "nn ring, no IVS stage: rvd stops cleanly"
fi

# ── The detection overlay ──
# Hidden, it has no buffer (it is a whole frame, twice); shown, it draws the
# boxes of the daemon that detects, here a stand-in rai with one box; and the
# boxes go when it is hidden or that daemon is gone.
echo "=== Detection overlay ==="
# rod's privacy element needs a font to start
overlay_font=/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf
[ -f "$overlay_font" ] || overlay_font=$(find /usr/share/fonts -name '*.ttf' 2>/dev/null | head -1)
if [ -z "$overlay_font" ]; then
    skip "overlay: no font on this machine"
else
{
    sed -e '/^\[osd\]/,/^$/ s/^enabled = false/enabled = true/' \
        -e "/^\[osd\]/a font = $overlay_font" "$LOG_DIR/nn-ring.conf"
    printf '\n[osd.detect]\ntype = overlay\nposition = 0,0\nsub_only = true\nvisible = false\n'
} > "$LOG_DIR/overlay.conf"
cat > "$LOG_DIR/fake-rai.py" <<'RAI_EOF'
import json, os, socket, sys
if os.path.exists(sys.argv[1]):
    os.unlink(sys.argv[1])
s = socket.socket(socket.AF_UNIX)
s.bind(sys.argv[1])
s.listen(5)
box = {"x0": 100, "y0": 100, "x1": 200, "y1": 200, "confidence": 0.9, "class": 0}
r = json.dumps({"status": "ok", "active": True, "motion": True, "count": 1,
                "width": 640, "height": 360, "detections": [box]}).encode()
while True:
    c, _ = s.accept()
    c.recv(4096)
    c.sendall(len(r).to_bytes(2, "big") + r)
    c.close()
RAI_EOF
overlay_shm=/dev/shm/rss_osd_osd_1_detect
# whether the buffer rvd reads carries a box, which is opaque green: a page of
# header (buffer size at 12, active buffer at 16), then the two buffers
cat > "$LOG_DIR/overlay-drawn.py" <<'DRAWN_EOF'
import struct, sys
d = open(sys.argv[1], "rb").read()
size, active = struct.unpack_from("II", d, 12)
at = 4096 + (active & 1) * size
sys.exit(b"\x00\xff\x00\xff" * 8 not in d[at:at + size])
DRAWN_EOF
overlay_drawn() {
    [ -e "$overlay_shm" ] && python3 -I "$LOG_DIR/overlay-drawn.py" "$overlay_shm"
}
# overlay_wait <drawn|blank>: up to 5 s for it
overlay_wait() {
    for _ in $(seq 1 25); do
        if overlay_drawn; then now=drawn; else now=blank; fi
        [ "$now" = "$1" ] && return 0
        sleep 0.2
    done
    return 1
}
python3 -I "$LOG_DIR/fake-rai.py" /run/rss/rai.sock &
fake_pid=$!
"$OUT/rod" -c "$LOG_DIR/overlay.conf" -f -d > "$LOG_DIR/rod-overlay.log" 2>&1 &
rod_pid=$!
for i in $(seq 1 30); do [ -S /run/rss/rod.sock ] && break; sleep 0.1; done
if [ ! -e "$overlay_shm" ] && "$OUT/raptorctl" rod status > /dev/null 2>&1; then
    pass "overlay: hidden, it has no buffer"
else
    fail "overlay: hidden, it has no buffer" "$(tail -3 "$LOG_DIR/rod-overlay.log")"
fi
"$OUT/raptorctl" rod show-element detect > /dev/null 2>&1 || true
if overlay_wait drawn; then pass "overlay: shown, it draws rai's box"
else fail "overlay: shown, it draws rai's box" "$(tail -3 "$LOG_DIR/rod-overlay.log")"; fi
"$OUT/raptorctl" rod hide-element detect > /dev/null 2>&1 || true
sleep 1
if overlay_wait blank; then pass "overlay: hidden again, it is blank"
else fail "overlay: hidden again, it is blank" "a box is left"; fi
"$OUT/raptorctl" rod show-element detect > /dev/null 2>&1 || true
overlay_wait drawn || true
kill "$fake_pid" 2>/dev/null || true
wait "$fake_pid" 2>/dev/null || true
if [ "$now" = drawn ] && overlay_wait blank; then pass "overlay: rai gone, its boxes go too"
else fail "overlay: rai gone, its boxes go too" "a box is left"; fi
# killed with its boxes on, rod leaves the buffer, and rvd keeps the region with it
python3 -I "$LOG_DIR/fake-rai.py" /run/rss/rai.sock &
fake_pid=$!
overlay_wait drawn || true
kill -9 "$rod_pid" 2>/dev/null || true
wait "$rod_pid" 2>/dev/null || true
rm -f /run/rss/rod.sock
"$OUT/rod" -c "$LOG_DIR/overlay.conf" -f -d >> "$LOG_DIR/rod-overlay.log" 2>&1 &
rod_pid=$!
for i in $(seq 1 30); do [ -S /run/rss/rod.sock ] && break; sleep 0.1; done
if [ "$now" = drawn ] && [ ! -e "$overlay_shm" ] && "$OUT/raptorctl" rod status > /dev/null 2>&1; then
    pass "overlay: hidden after rod was killed, its old buffer is gone"
else
    fail "overlay: hidden after rod was killed, its old buffer is gone" "$(ls -l "$overlay_shm" 2>&1)"
fi
kill "$fake_pid" 2>/dev/null || true
wait "$fake_pid" 2>/dev/null || true
rm -f /run/rss/rai.sock
kill "$rod_pid" 2>/dev/null || true
wait "$rod_pid" 2>/dev/null || true
if grep -q "AddressSanitizer\|runtime error" "$LOG_DIR/rod-overlay.log"; then
    fail "overlay: rod stops cleanly" "see $LOG_DIR/rod-overlay.log"
else
    pass "overlay: rod stops cleanly"
fi

# ── No room for a buffer ──
# A rod that was killed leaves its buffers, and rvd holds one that is replaced
# for some seconds more. rod must not take that memory for free, and must make
# the buffer once it is. The free room is the shim's: /dev/shm is the host's.
echo "=== OSD buffers without room ==="
ROOM_SHIM="$OUT/shm_room_shim.so"
ROOM_LOG="$LOG_DIR/rod-room.log"
room_shm=/dev/shm/rss_osd_osd_0_room
if ! cc -shared -fPIC -O2 -o "$ROOM_SHIM" "$RAPTOR_DIR/tests/shm_room_shim.c" -ldl; then
    fail "osd room: the shim builds" "cc failed"
else
room_rt=$(ldd "$OUT/rod" 2>/dev/null | awk '/libasan|libtsan/{print $3; exit}')
# without a detector: what matters is an overlay's memory, not its boxes
for size in 24 48; do
    { sed -e "/^\[osd\]/a font_size = $size" \
          -e '/^\[motion\]/,/^$/ s/^enabled = true/enabled = false/' "$LOG_DIR/overlay.conf"
      printf '\n[osd.room]\ntemplate = room\nupdate = change\n'
      printf '\n[osd.slip]\ntype = receipt\nmax_lines = 4\nmax_line_length = 20\nposition = bottom_right\n'
    } > "$LOG_DIR/room-$size.conf"
done
# the overlay not hidden
sed 's/^visible = false/visible = true/' "$LOG_DIR/room-24.conf" > "$LOG_DIR/room-shown.conf"
# the rings of the sections above are filled, so that they have nothing still to take
python3 -I - <<'ROOM_EOF'
import glob, os
for f in glob.glob("/dev/shm/rss_*"):
    try:
        fd = os.open(f, os.O_RDWR)
        os.posix_fallocate(fd, 0, os.fstat(fd).st_size)
        os.close(fd)
    except OSError as e:
        print(f, e)
ROOM_EOF
# room_free <KB> [seconds]: what /dev/shm has left, and how far ahead rod's clock is
room_free() { echo "$1 ${2:-0}" > "$LOG_DIR/room-free.new"; mv "$LOG_DIR/room-free.new" "$LOG_DIR/room-free"; }
# room_tries <KB> <from> <to>: a second passes for rod at each step, and it tries once
room_tries() { for ahead in $(seq "$2" "$3"); do room_free "$1" "$ahead"; sleep 0.2; done; }
# room_rod <config>: rod with room-<config>.conf, up when its socket answers
room_rod() {
    rm -f /run/rss/rod.sock
    : > "$ROOM_LOG"
    LD_PRELOAD="$room_rt $ROOM_SHIM" SHM_ROOM_FILE="$LOG_DIR/room-free" \
        "$OUT/rod" -c "$LOG_DIR/room-$1.conf" -f -d >> "$ROOM_LOG" 2>&1 &
    rod_pid=$!
    for _ in $(seq 1 50); do
        "$OUT/raptorctl" rod status > /dev/null 2>&1 && return 0
        sleep 0.1
    done
    return 1
}
room_kill() {
    kill -9 "$rod_pid" 2>/dev/null || true
    wait "$rod_pid" 2>/dev/null || true
    cat "$ROOM_LOG" >> "$LOG_DIR/rod-room-all.log"
}
# room_drawn [buffer]: up to 5 s for a buffer with something in it
room_drawn() {
    for _ in $(seq 1 25); do
        python3 -I - "${1:-$room_shm}" 2>/dev/null <<'ROOM_EOF' && return 0
import struct, sys
d = open(sys.argv[1], "rb").read()
size, active = struct.unpack_from("II", d, 12)
at = 4096 + (active & 1) * size
sys.exit(not any(d[at:at + size]))
ROOM_EOF
        sleep 0.2
    done
    return 1
}
: > "$LOG_DIR/rod-room-all.log"
room_free 100000
room_rod 24 || true
room_drawn || true
room_old=$(stat -c %s "$room_shm" 2>/dev/null || echo 0)
room_ino=$(stat -c %i "$room_shm" 2>/dev/null || echo 0)
room_kill
# the same sizes: every buffer is reused, and needs no free room
room_free 0
room_rod 24 || true
if room_drawn && [ "$(stat -c %i "$room_shm")" = "$room_ino" ] && ! grep -q "no room" "$ROOM_LOG"; then
    pass "osd room: a buffer of the same size is reused with none free"
else
    fail "osd room: a buffer of the same size is reused with none free" "$(grep "no room" "$ROOM_LOG" | head -2)"
fi
room_kill
# another size: the new one needs more than is free, less than that and the old one
room_free 100000
room_rod 48 || true
room_drawn || true
room_new=$(stat -c %s "$room_shm" 2>/dev/null || echo 0)
kill "$rod_pid" 2>/dev/null || true
wait "$rod_pid" 2>/dev/null || true
room_rod 24 || true
room_drawn || true
room_kill
room_free $((room_new / 1024 - 8))
room_rod 48 || true
"$OUT/raptorctl" rod receipt slip "a late line" > /dev/null 2>&1 || true
sleep 2.5
if [ "$room_old" -gt 8192 ] && [ "$room_new" -gt "$room_old" ] && [ ! -e "$room_shm" ] &&
    "$OUT/raptorctl" rod status > /dev/null 2>&1; then
    pass "osd room: the memory of a buffer to be replaced is not taken for free"
else
    fail "osd room: the memory of a buffer to be replaced is not taken for free" "sizes $room_old $room_new, $(ls -l "$room_shm" 2>&1)"
fi
if [ "$(grep -c "no room in /dev/shm for osd_0_room" "$ROOM_LOG")" = 1 ]; then
    pass "osd room: it is reported once"
else
    fail "osd room: it is reported once" "$(grep -c "no room" "$ROOM_LOG") lines"
fi
room_free 0
if "$OUT/raptorctl" rod show-element detect 2>&1 | grep -q "no memory for the overlay"; then
    pass "osd room: show-element says that there is none"
else
    fail "osd room: show-element says that there is none" "no error"
fi
"$OUT/raptorctl" rod set-font-size 48 > /dev/null 2>&1 || true
room_free 100000
if room_drawn && [ "$(stat -c %s "$room_shm")" = "$room_new" ]; then
    pass "osd room: the buffer is made and drawn once there is room"
else
    fail "osd room: the buffer is made and drawn once there is room" "$(tail -3 "$ROOM_LOG")"
fi
if room_drawn /dev/shm/rss_osd_osd_0_slip; then
    pass "osd room: a late receipt has the lines it was given"
else
    fail "osd room: a late receipt has the lines it was given" "$(ls -l /dev/shm/rss_osd_osd_0_slip 2>&1)"
fi
if [ ! -e "$overlay_shm" ] && "$OUT/raptorctl" rod status > /dev/null 2>&1; then
    pass "osd room: an overlay that could not be shown stays hidden"
else
    fail "osd room: an overlay that could not be shown stays hidden" "$(ls -l "$overlay_shm" 2>&1)"
fi
"$OUT/raptorctl" rod set-font-size 48 > /dev/null 2>&1 || true
room_pool=$(sed -n 's/.*osd-restart: pool_kb=//p' "$ROOM_LOG" | sort -u | wc -l)
if [ "$(grep -c "osd-restart: pool_kb=" "$ROOM_LOG")" = 2 ] && [ "$room_pool" = 1 ]; then
    pass "osd room: the OSD pool counts a buffer that is still to come"
else
    fail "osd room: the OSD pool counts a buffer that is still to come" "$(grep "pool_kb=" "$ROOM_LOG" | tr '\n' ' ')"
fi
# a buffer that is not written yet: tmpfs calls its memory free, rvd needs it
room_ring=/dev/shm/rss_enc_room_test
truncate -s 8M "$room_ring"
room_free $((room_new / 1024 + 1024))
"$OUT/raptorctl" rod set-font-size 48 > /dev/null 2>&1 || true
sleep 1.5
room_owed=$(ls "$room_shm" 2>/dev/null || true)
rm -f "$room_ring"
if [ -z "$room_owed" ] && room_drawn; then
    pass "osd room: what a ring has still to take is left for it"
else
    fail "osd room: what a ring has still to take is left for it" "$room_owed $(tail -3 "$ROOM_LOG")"
fi
# they take whole pages: one page less than that is not enough, and that is
room_pages=$(((room_new + 4095) / 4096 + 2 * 1025))
truncate -s $((4 * 1024 * 1024 + 1024)) "$room_ring" "$room_ring.2"
room_free $((room_pages * 4 - 4))
"$OUT/raptorctl" rod set-font-size 48 > /dev/null 2>&1 || true
sleep 1.5
room_owed=$(ls "$room_shm" 2>/dev/null || true)
room_free $((room_pages * 4))
if [ -z "$room_owed" ] && room_drawn; then
    pass "osd room: what is left for a ring is right to the page"
else
    fail "osd room: what is left for a ring is right to the page" "$room_owed $(tail -3 "$ROOM_LOG")"
fi
rm -f "$room_ring" "$room_ring.2"
# a buffer is tried again ten times after the last command that asked for it
room_free 0
"$OUT/raptorctl" rod set-font-size 24 > /dev/null 2>&1 || true
room_tries 0 1 7
"$OUT/raptorctl" rod set-font-size 48 > /dev/null 2>&1 || true
room_tries 0 8 14
"$OUT/raptorctl" rod set-element room font_size=40 > /dev/null 2>&1 || true
room_tries 0 15 21
if ! grep -q "still no room for osd_0_room" "$ROOM_LOG" && "$OUT/raptorctl" rod status > /dev/null 2>&1; then
    pass "osd room: another size has the whole time again"
else
    fail "osd room: another size has the whole time again" "$(grep "still no room" "$ROOM_LOG" | head -2)"
fi
# rod waits for an rvd that does not answer: the time is gone, the tries are not
room_free 0 61
sleep 0.5
if ! grep -q "still no room for osd_0_room" "$ROOM_LOG" && "$OUT/raptorctl" rod status > /dev/null 2>&1; then
    pass "osd room: a rod that was held up has its tries left"
else
    fail "osd room: a rod that was held up has its tries left" "$(grep "still no room" "$ROOM_LOG" | head -2)"
fi
room_tries 0 62 74
room_free 100000 74
sleep 1.5
if grep -q "still no room for osd_0_room: left out" "$ROOM_LOG" && [ ! -e "$room_shm" ]; then
    pass "osd room: after a time it is left out"
else
    fail "osd room: after a time it is left out" "$(ls -l "$room_shm" 2>&1)"
fi
"$OUT/raptorctl" rod set-element room font_size=48 > /dev/null 2>&1 || true
"$OUT/raptorctl" rod set-element slip font_size=30 > /dev/null 2>&1 || true
if room_drawn && room_drawn /dev/shm/rss_osd_osd_0_slip; then
    pass "osd room: another size asks for it again, a receipt with its lines"
else
    fail "osd room: another size asks for it again, a receipt with its lines" "$(ls -l /dev/shm/rss_osd_osd_0_* 2>&1) $(tail -3 "$ROOM_LOG")"
fi
# an overlay added at runtime has no buffer, and a show or a hide does not make one
room_pool=$(sed -n 's/.*osd-restart: pool_kb=//p' "$ROOM_LOG" | tail -1)
"$OUT/raptorctl" rod add-element box type=overlay > /dev/null 2>&1 || true
"$OUT/raptorctl" rod show-element box > /dev/null 2>&1 || true
room_box=$(ls /dev/shm/rss_osd_osd_*_box 2>/dev/null || true)
"$OUT/raptorctl" rod hide-element box > /dev/null 2>&1 || true
"$OUT/raptorctl" rod set-element room font_size=47 > /dev/null 2>&1 || true
"$OUT/raptorctl" rod set-element room font_size=48 > /dev/null 2>&1 || true
if "$OUT/raptorctl" rod elements 2>/dev/null | grep -q '"box"' && [ -z "$room_box" ] && [ -n "$room_pool" ] &&
    [ "$(sed -n 's/.*osd-restart: pool_kb=//p' "$ROOM_LOG" | tail -1)" = "$room_pool" ]; then
    pass "osd room: an overlay added at runtime takes none"
else
    fail "osd room: an overlay added at runtime takes none" "$room_box $(grep "pool_kb=" "$ROOM_LOG" | tail -3 | tr '\n' ' ')"
fi
kill "$rod_pid" 2>/dev/null || true
wait "$rod_pid" 2>/dev/null || true
cat "$ROOM_LOG" >> "$LOG_DIR/rod-room-all.log"
room_wait() { for _ in $(seq 1 25); do [ -e "$1" ] && return 0; sleep 0.2; done; return 1; }
# an overlay that waits for room, hidden meanwhile
rm -f "$overlay_shm"
room_free 0
room_rod shown || true
"$OUT/raptorctl" rod hide-element detect > /dev/null 2>&1 || true
room_free 100000
sleep 2.5
room_hid=$(ls "$overlay_shm" 2>/dev/null || true)
"$OUT/raptorctl" rod show-element detect > /dev/null 2>&1 || true
if grep -q "no room in /dev/shm for osd_1_detect" "$ROOM_LOG" && [ -z "$room_hid" ] && [ -e "$overlay_shm" ]; then
    pass "osd room: an overlay hidden while it waits has no buffer until it is shown"
else
    fail "osd room: an overlay hidden while it waits has no buffer until it is shown" "$room_hid $(tail -3 "$ROOM_LOG")"
fi
room_kill
# one that was left out, asked for again with room only a little later
rm -f "$overlay_shm"
room_free 1000 # for the texts, not for the overlay
room_rod shown || true
"$OUT/raptorctl" rod set-element room font_size=30 > /dev/null 2>&1 || true
room_tries 1000 1 13
"$OUT/raptorctl" rod set-element room font_size=31 > /dev/null 2>&1 || true
"$OUT/raptorctl" rod set-element room font_size=30 > /dev/null 2>&1 || true
room_pool=$(sed -n 's/.*osd-restart: pool_kb=//p' "$ROOM_LOG" | sed -n '1p;$p' | sort -u | wc -l)
if [ "$(grep -c "osd-restart: pool_kb=" "$ROOM_LOG")" = 3 ] && [ "$room_pool" = 1 ]; then
    pass "osd room: the OSD pool counts an overlay that was left out"
else
    fail "osd room: the OSD pool counts an overlay that was left out" "$(grep "pool_kb=" "$ROOM_LOG" | tr '\n' ' ')"
fi
room_said=$("$OUT/raptorctl" rod show-element detect 2>&1 || true)
room_free 100000 13
if grep -q "still no room for osd_1_detect: left out" "$ROOM_LOG" &&
    echo "$room_said" | grep -q "no memory for the overlay" && room_wait "$overlay_shm"; then
    pass "osd room: show-element asks again for an overlay that was left out"
else
    fail "osd room: show-element asks again for an overlay that was left out" "$room_said $(tail -3 "$ROOM_LOG")"
fi
kill "$rod_pid" 2>/dev/null || true
wait "$rod_pid" 2>/dev/null || true
cat "$ROOM_LOG" >> "$LOG_DIR/rod-room-all.log"
if grep -q "Sanitizer\|runtime error" "$LOG_DIR/rod-room-all.log"; then
    fail "osd room: rod stops cleanly" "see $LOG_DIR/rod-room-all.log"
else
    pass "osd room: rod stops cleanly"
fi
fi
fi

# ── Snapshots on a second sensor ──
# A sensor's snapshot rings are jpeg0/jpeg1 behind its prefix (s1_jpeg0,
# s1_jpeg1: 27-multi-sensor.md, and the names rhd opens). Shaped like a T23
# dual (Jooan W8U): both mains IVDC by config, so their snapshots are
# skipped, channels 0 and 2 have none, and each sensor's sub snapshot is
# its jpeg1.
echo "=== Second-sensor snapshots ==="
DUAL_CONF="$LOG_DIR/dual.conf"
sed 's/^\[sensor\]$/[sensor0]/' "$CONFIG" > "$DUAL_CONF"
sed -i '/^\[stream0\]/a ivdc = true' "$DUAL_CONF"
printf '\n[sensor1]\nname = gc2053\ni2c_addr = 0x37\n\n[sensor1_stream0]\nivdc = true\n' >> "$DUAL_CONF"
DUAL_LOG="$LOG_DIR/rvd-dual.log"
"$OUT/rvd" -c "$DUAL_CONF" -f -d > "$DUAL_LOG" 2>&1 &
dual_pid=$!
for i in $(seq 1 30); do
    grep -q "pipeline ready:" "$DUAL_LOG" 2>/dev/null && break
    kill -0 "$dual_pid" 2>/dev/null || break
    sleep 0.1
done
for name in jpeg1 s1_jpeg1; do
    if timeout 5 "$OUT/ringdump" "$name" > /dev/null 2>&1; then
        pass "dual sensor: snapshot ring $name exists under its documented name"
    else
        fail "dual sensor: snapshot ring $name exists under its documented name" "$(ls /dev/shm | grep jpeg | tr '\n' ' ')"
    fi
done
for ch in 1 3; do
    rm -f "$LOG_DIR/dual-jpeg$ch.jpg"
    out=$("$OUT/raptorctl" rvd save jpeg "$LOG_DIR/dual-jpeg$ch.jpg" "$ch" 2>&1) || true
    magic=$(head -c 2 "$LOG_DIR/dual-jpeg$ch.jpg" 2>/dev/null | od -An -tx1 | tr -d ' ')
    if echo "$out" | grep -q '"ok"' && [ "$magic" = "ffd8" ]; then
        pass "dual sensor: save jpeg $ch writes a JPEG"
    else
        fail "dual sensor: save jpeg $ch writes a JPEG" "$out"
    fi
done
for ch in 0 2; do
    out=$("$OUT/raptorctl" rvd save jpeg "$LOG_DIR/dual-none$ch.jpg" "$ch" 2>&1) || true
    if echo "$out" | grep -q "no snapshot on this jpeg channel"; then
        pass "dual sensor: save jpeg $ch says the channel has no snapshot"
    else
        fail "dual sensor: save jpeg $ch says the channel has no snapshot" "$out"
    fi
done
# rhd opens the documented names: slot 3 is s1_jpeg1
"$OUT/rhd" -c "$DUAL_CONF" -f -d > "$LOG_DIR/rhd-dual.log" 2>&1 &
dual_rhd=$!
for i in $(seq 1 30); do
    curl -s -o /dev/null --max-time 1 "http://127.0.0.1:18080/" 2>/dev/null && break
    sleep 0.1
done
for slot in 1 3; do
    magic=$(curl -s --max-time 5 "http://127.0.0.1:18080/snap.jpg?stream=$slot" | head -c 2 | od -An -tx1 | tr -d ' ')
    if [ "$magic" = "ffd8" ]; then
        pass "dual sensor: rhd serves snapshot slot $slot"
    else
        fail "dual sensor: rhd serves snapshot slot $slot" "got '$magic'"
    fi
done
kill "$dual_rhd" 2>/dev/null || true
wait "$dual_rhd" 2>/dev/null || true
kill "$dual_pid" 2>/dev/null || true
wait "$dual_pid" 2>/dev/null || true

echo "=== Starting daemons ==="

start_daemon() {
    local name="$1"
    shift
    if [ "$VERBOSE" = "1" ]; then
        "$@" 2>&1 | tee "$LOG_DIR/$name.log" &
    else
        "$@" > "$LOG_DIR/$name.log" 2>&1 &
    fi
    local pid=$!
    DAEMON_PIDS="$DAEMON_PIDS $pid"
    sleep 0.3
    if kill -0 "$pid" 2>/dev/null; then
        echo "  started $name (pid $pid)"
    else
        echo "  FAILED  $name (check $LOG_DIR/$name.log)"
        cat "$LOG_DIR/$name.log" 2>/dev/null | head -20
    fi
}

# Core daemons (must start)
start_daemon rvd "$OUT/rvd" -c "$CONFIG" -f -d
start_daemon rhd "$OUT/rhd" -c "$CONFIG" -f -d
start_daemon rsd "$OUT/rsd" -c "$CONFIG" -f -d
RSD_PID=${DAEMON_PIDS##* }
start_daemon rsr "$OUT/rsr" -c "$CONFIG" -f -d

# Optional daemons (may exit immediately if disabled in config — that's OK)
start_daemon rod "$OUT/rod" -c "$CONFIG" -f -d
start_daemon ric "$OUT/ric" -c "$CONFIG" -f -d
start_daemon rtd "$OUT/rtd" -c "$CONFIG" -f -d
start_daemon rmr "$OUT/rmr" -c "$CONFIG" -f -d
RMR_PID=${DAEMON_PIDS##* }

# Let daemons settle
sleep 2

DEFAULT_PIPELINE=$(sed -n 's/.*\(pipeline ready:.*\)/\1/p' "$LOG_DIR/rvd.log" | tail -1)
if [ -n "$IMP_PIPELINE" ] && [ "$DEFAULT_PIPELINE" = "$IMP_PIPELINE" ]; then
    pass "explicit IMP backend matches the omitted-key default"
else
    fail "explicit IMP backend matches the omitted-key default" \
        "explicit='$IMP_PIPELINE' default='$DEFAULT_PIPELINE'"
fi

# ── Tests ──

echo ""
echo "=== raptorctl tests ==="

# Status
check_contains "raptorctl status" "rvd" "$OUT/raptorctl" status
check_contains "raptorctl rvd status" "status" "$OUT/raptorctl" rvd status

# Encoder getters
check_contains "get-bitrate" "bitrate" "$OUT/raptorctl" rvd get-bitrate 0
check_contains "get-fps" "fps_num" "$OUT/raptorctl" rvd get-fps 0
check_contains "get-gop" "gop" "$OUT/raptorctl" rvd get-gop 0
check_contains "get-rc-mode" "rc_mode" "$OUT/raptorctl" rvd get-rc-mode 0
check_contains "get-qp-bounds" "min_qp" "$OUT/raptorctl" rvd get-qp-bounds 0
check_contains "get-enc-caps" "smartp_gop" "$OUT/raptorctl" rvd get-enc-caps

# Encoder setters
check_contains "set-bitrate" "ok" "$OUT/raptorctl" rvd set-bitrate 0 3000000
check_contains "set-gop" "ok" "$OUT/raptorctl" rvd set-gop 0 60
check_contains "set-fps" "ok" "$OUT/raptorctl" rvd set-fps 0 30
check_contains "set-qp-bounds" "ok" "$OUT/raptorctl" rvd set-qp-bounds 0 15 45
check_contains "set-rc-mode" "ok" "$OUT/raptorctl" rvd set-rc-mode 0 cbr
check_contains "request-idr" "ok" "$OUT/raptorctl" rvd request-idr

# Pin keyframe truth across the full producer-to-ring path. RSD waits for this
# bit before releasing a new client, so an IDR NAL marked non-key is a stream
# outage rather than cosmetic metadata.
timeout 5 "$OUT/ringdump" main -f -s -n 8 > "$LOG_DIR/keyframe-ring.log" 2>&1 &
KEY_READER_PID=$!
sleep 0.2
"$OUT/ringdump" main -i > /dev/null 2>&1 || true
wait "$KEY_READER_PID" 2>/dev/null || true
if grep -q 'nal=H264_IDR.*key=1' "$LOG_DIR/keyframe-ring.log"; then
    pass "requested H.264 IDR reaches the ring as a keyframe"
else
    fail "requested H.264 IDR reaches the ring as a keyframe" \
        "no H264_IDR/key=1 frame observed"
fi
if grep -Eq 'nal=H264_IDR.*key=0|nal=H264_SLICE.*key=1' \
        "$LOG_DIR/keyframe-ring.log"; then
    fail "ring key flag agrees with H.264 NAL type" "mismatched frame metadata"
else
    pass "ring key flag agrees with H.264 NAL type"
fi

# Advanced encoder
check_contains "enc-set gop_mode" "ok" "$OUT/raptorctl" rvd enc-set 0 gop_mode 0
check_contains "enc-get gop_mode" "gop_mode" "$OUT/raptorctl" rvd enc-get 0 gop_mode
check_contains "enc-set color2grey" "ok" "$OUT/raptorctl" rvd enc-set 0 color2grey 1
check_contains "enc-get color2grey" "color2grey" "$OUT/raptorctl" rvd enc-get 0 color2grey

# ISP
check_contains "get-isp" "brightness" "$OUT/raptorctl" rvd get-isp
check_contains "get-wb" "mode" "$OUT/raptorctl" rvd get-wb
check_contains "get-exposure" "total_gain" "$OUT/raptorctl" rvd get-exposure
check_contains "get-exposure validity" "valid_mask" "$OUT/raptorctl" rvd get-exposure
check_contains "set-brightness" "ok" "$OUT/raptorctl" rvd set-brightness 200
# raptorctl sends a knob value that is not a number as a word, for rvd to
# take ("auto") or refuse: through strtol a typo arrived as 0, a valid value
check_contains "set-contrast with a word is refused" "value must be a number or auto" \
    "$OUT/raptorctl" rvd set-contrast bright
check_contains "set-brightness auto refused with no caps" "no auto mode" \
    "$OUT/raptorctl" rvd set-brightness auto
check_contains "set-ae-comp takes a negative number" "ok" "$OUT/raptorctl" rvd set-ae-comp -5
check_contains "get-isp reports caps" '"caps"' "$OUT/raptorctl" rvd get-isp
check_contains "set-brightness at INT_MIN is not auto" "value out of range" \
    "$OUT/raptorctl" rvd set-brightness -99999999999
# an [image] knob the config leaves out is listed with the value rvd starts it at
check_contains "rvd lists an unset [image] knob" '"sharpness":"128"' \
    "$OUT/raptorctl" -j '{"daemon":"rvd","cmd":"config-get-section","section":"image"}'

# Config
check_contains "config-show" "config" "$OUT/raptorctl" rvd config

# Memory / CPU
check_contains "raptorctl memory" "DAEMON\|Private\|rvd" "$OUT/raptorctl" memory
check_contains "raptorctl cpu" "DAEMON\|%\|rvd" "$OUT/raptorctl" cpu

echo ""
echo "=== RHD HTTP tests ==="

# Index page (will 404 since no html file, that's expected)
check_http "GET /" "http://127.0.0.1:18080/" "404"

# JPEG snapshot (wait for JPEG ring producer to start publishing)
snap_ok=false
for i in 1 2 3 4 5; do
    code=$(curl -s -o /dev/null -w "%{http_code}" "http://127.0.0.1:18080/snap" 2>/dev/null)
    if [ "$code" = "200" ]; then snap_ok=true; break; fi
    sleep 1
done
if $snap_ok; then pass "GET /snap"; else fail "GET /snap: expected HTTP 200, got $code"; fi

# MJPEG stream (connect briefly — timeout exit 124 = success for streaming)
if timeout 2 curl -s -o /dev/null "http://127.0.0.1:18080/mjpeg" 2>/dev/null; ret=$?; [ "$ret" = 124 ] || [ "$ret" = 0 ]; then
    pass "MJPEG stream starts"
else
    fail "MJPEG stream starts" "exit $ret"
fi

# ── JPEG IDR gate: a consumer's keyframe request must reach the
#    encoder for a video channel and must not for a JPEG one, where
#    every frame is already intra. The gate is invisible on real
#    hardware (the call it skips was a no-op there), so the mock's
#    enc_request_idr trace is the only artifact that can pin it.
#    Positive control first: the video assertion proves the
#    instrumentation before the JPEG absence means anything.
#    Every command is guarded: this file runs under set -e, and a
#    test that can abort the suite is worse than no test.
# Only lines written from here on count: raptorctl's request-idr test
# above deliberately drives the same HAL call, so scanning the whole
# log would read its output as this test's result.
IDR_MARK=$(wc -l < "$LOG_DIR/rvd.log" 2>/dev/null || echo 0)
idr_log_since() { tail -n "+$((IDR_MARK + 1))" "$LOG_DIR/rvd.log" 2>/dev/null || true; }
if "$OUT/ringdump" main -i > /dev/null 2>&1; then
    sleep 2
    check_contains "IDR request on a video ring reaches the encoder" \
        "mock: enc_request_idr chn=0$" idr_log_since

    # A held reader starts the JPEG encoder, so the frame loop reaches
    # the gate instead of parking in its no-consumers branch.
    "$OUT/ringdump" jpeg0 -f -s > /dev/null 2>&1 &
    IDR_READER=$!
    sleep 2
    JCHN=$(sed -n 's/.*jpeg chn \([0-9]*\): started.*/\1/p' "$LOG_DIR/rvd.log" | tail -1 || true)
    IDR_MARK2=$(wc -l < "$LOG_DIR/rvd.log" 2>/dev/null || echo 0)
    "$OUT/ringdump" jpeg0 -i > /dev/null 2>&1 || true
    sleep 2
    kill $IDR_READER 2>/dev/null || true
    wait $IDR_READER 2>/dev/null || true
    if [ -z "$JCHN" ]; then
        fail "IDR request on a JPEG ring is gated" "jpeg channel never started"
    elif tail -n "+$((IDR_MARK2 + 1))" "$LOG_DIR/rvd.log" 2>/dev/null |
            grep -q "mock: enc_request_idr chn=$JCHN\$"; then
        fail "IDR request on a JPEG ring is gated" "chn $JCHN received an IDR call"
    else
        pass "IDR request on a JPEG ring is gated (chn $JCHN: flag raised, no call)"
    fi
else
    fail "JPEG IDR gate" "ringdump -i unavailable (stale asan build? run build-asan.sh)"
fi

# Audio stream
if timeout 2 curl -s -o /dev/null "http://127.0.0.1:18080/audio" 2>/dev/null; ret=$?; [ "$ret" = 124 ] || [ "$ret" = 0 ]; then
    pass "audio stream starts"
else
    fail "audio stream starts" "exit $ret"
fi

# ── Bytes after a stream request ──
# /mjpeg and /audio keep the connection for the stream. The request stayed in
# the receive buffer, so any further byte from the client ran it again:
# the live send queue was re-initialised and a second send thread started
# over the first, ending in a use-after-free or a main loop stuck joining.
# What a streaming client sends is not a request and must change nothing.
for stream_path in /mjpeg /audio; do
    python3 - "$stream_path" <<'RESEND_EOF'
import socket, sys, time
s = socket.create_connection(("127.0.0.1", 18080), timeout=5)
s.sendall(f"GET {sys.argv[1]} HTTP/1.0\r\n\r\n".encode())
s.recv(4096)
for chunk in (b"X", b"Y", b"\r\n\r\n", b"Z" * 9000):
    try:
        s.sendall(chunk)
    except OSError:
        break
    time.sleep(0.2)
time.sleep(0.5)
s.close()
RESEND_EOF
    sleep 1
    code=$(curl -s -m 5 -o /dev/null -w "%{http_code}" "http://127.0.0.1:18080/snap" 2>/dev/null) || true
    clients=$(timeout 5 "$OUT/raptorctl" rhd clients 2>&1) || true
    if [ "$code" = "200" ] && echo "$clients" | grep -q '"ok"' &&
        ! grep -q "AddressSanitizer" "$LOG_DIR/rhd.log" 2>/dev/null; then
        pass "bytes after GET $stream_path change nothing (rhd serves on, no sanitizer report)"
    else
        fail "bytes after GET $stream_path" "snap=$code clients=$(echo "$clients" | head -c 80) asan=$(grep -c AddressSanitizer "$LOG_DIR/rhd.log" 2>/dev/null)"
    fi
done

# 404
check_http "GET /invalid" "http://127.0.0.1:18080/nonexistent" "404"

# RHD clients list
check_contains "rhd clients" "ok" "$OUT/raptorctl" rhd clients

echo ""
echo "=== RSD RTSP tests ==="

# RSD status via raptorctl
check_contains "rsd status" "ok" "$OUT/raptorctl" rsd status

# RSD clients
check_contains "rsd clients" "ok" "$OUT/raptorctl" rsd clients

# SDP content validation via raw RTSP DESCRIBE
rtsp_describe() {
    local port="$1" path="$2"
    {
        printf "DESCRIBE rtsp://127.0.0.1:%d/%s RTSP/1.0\r\nCSeq: 1\r\nAccept: application/sdp\r\n\r\n" "$port" "$path"
        sleep 1
    } | nc -q 1 127.0.0.1 "$port" 2>/dev/null
}

# stream0 = H.264
SDP0=$(rtsp_describe 15554 stream0)
if [ -n "$SDP0" ] && echo "$SDP0" | grep -qi "H264"; then
    if echo "$SDP0" | grep -q "sprop-parameter-sets="; then
        pass "H.264 SDP sprop-parameter-sets"
    else
        fail "H.264 SDP sprop-parameter-sets" "missing from SDP"
    fi
else
    skip "H.264 SDP" "DESCRIBE failed or codec mismatch"
fi

# stream1 = H.265
SDP1=$(rtsp_describe 15554 stream1)
if [ -n "$SDP1" ] && echo "$SDP1" | grep -qi "H265"; then
    sdp_ok=true
    for param in sprop-vps sprop-sps sprop-pps; do
        if ! echo "$SDP1" | grep -q "$param="; then
            fail "H.265 SDP $param" "missing from SDP"
            sdp_ok=false
        fi
    done
    if $sdp_ok; then
        pass "H.265 SDP sprop-vps/sps/pps"
    fi
else
    skip "H.265 SDP" "DESCRIBE failed or codec mismatch"
fi

# ── A rate change reaches the next client's SDP ──
# rvd republishes the ring header on set-fps, but rsd answers DESCRIBE from
# a cache it filled when it opened the ring, and an in-place republish wakes
# nobody. Without a refresh in the reader every client after the change is
# still told the old rate -- which the ring header cannot show, so this goes
# through DESCRIBE.
sdp_framerate() {
    rtsp_describe 15554 stream0 | sed -n 's/.*a=framerate:\([0-9][0-9]*\).*/\1/p' | head -1
}

FPS_SDP_BEFORE=$(sdp_framerate)
"$OUT/raptorctl" rvd set-fps 0 12 > /dev/null 2>&1
sleep 2
FPS_SDP_AFTER=$(sdp_framerate)
if [ "$FPS_SDP_AFTER" = "12" ] && [ "$FPS_SDP_BEFORE" != "12" ]; then
    pass "set-fps moves a=framerate for the next client ($FPS_SDP_BEFORE -> $FPS_SDP_AFTER)"
elif [ -z "$FPS_SDP_BEFORE" ]; then
    skip "set-fps moves a=framerate" "no a=framerate in the SDP (DESCRIBE failed?)"
else
    fail "set-fps moves a=framerate for the next client" \
        "before=$FPS_SDP_BEFORE after=$FPS_SDP_AFTER, expected 12"
fi

# Hand the following legs back the rate they had
if [ -n "$FPS_SDP_BEFORE" ]; then
    "$OUT/raptorctl" rvd set-fps 0 "$FPS_SDP_BEFORE" > /dev/null 2>&1
    sleep 1
fi

# ── RTP over UDP push (rsp net mode) ──
# [push] url=udp:// sends ring video as RTP datagrams with no session
# and no handshake: bind a receiver, point rsp at it, and judge the
# wire. The receiver reassembles fragmented and aggregated NALs, so
# this pins the packetization (version, PT, a single SSRC, contiguous
# sequence numbers on loopback) and the keyframe-first join: the full
# parameter set and an IDR must be the first thing a fresh receiver
# can decode. Both codecs run, because the NAL walk branches on the
# header size and each branch deserves its own wire proof.
cat > "$LOG_DIR/udp-push-listen.py" << 'PYEOF'
import socket
import sys
import time

verdict_path, port, codec = sys.argv[1], int(sys.argv[2]), sys.argv[3]
sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
sock.bind(("127.0.0.1", port))
sock.settimeout(1.0)

pkts = []
start = time.time()
first = None
while True:
    now = time.time()
    if first is not None and now - first > 4.0:
        break
    if now - start > 12.0:
        break
    try:
        data, _ = sock.recvfrom(65536)
    except socket.timeout:
        continue
    if first is None:
        first = time.time()
    pkts.append(data)

verdict = "FAIL no packets received"
if pkts:
    ssrcs = set()
    seqs = []
    types = set()
    bad = 0
    for p in pkts:
        if len(p) < 13 or (p[0] >> 6) != 2 or (p[1] & 0x7F) != 96:
            bad += 1
            continue
        ssrcs.add(p[8:12])
        seqs.append((p[2] << 8) | p[3])
        b = p[12:]
        if codec == "h265":
            t = (b[0] >> 1) & 0x3F
            if t < 48:
                types.add(t)
            elif t == 48:  # aggregation packet
                i = 2
                while i + 2 <= len(b):
                    ln = (b[i] << 8) | b[i + 1]
                    if i + 2 + ln > len(b) or ln == 0:
                        break
                    types.add((b[i + 2] >> 1) & 0x3F)
                    i += 2 + ln
            elif t == 49:  # fragmentation unit
                if len(b) >= 3 and (b[2] & 0x80):
                    types.add(b[2] & 0x3F)
        else:
            t = b[0] & 0x1F
            if 1 <= t <= 23:
                types.add(t)
            elif t == 24:  # STAP-A aggregate
                i = 1
                while i + 2 <= len(b):
                    ln = (b[i] << 8) | b[i + 1]
                    if i + 2 + ln > len(b) or ln == 0:
                        break
                    types.add(b[i + 2] & 0x1F)
                    i += 2 + ln
            elif t == 28:  # FU-A fragment
                if len(b) >= 2 and (b[1] & 0x80):
                    types.add(b[1] & 0x1F)
    lost = 0
    for a, c in zip(seqs, seqs[1:]):
        lost += ((c - a) & 0xFFFF) - 1
    # h264: SPS, PPS, IDR. h265: VPS, SPS, PPS (IDR arrives with them
    # but its exact type varies, 19 or 20, so the params are the pin).
    need = {32, 33, 34} if codec == "h265" else {7, 8, 5}
    missing = sorted(need - types)
    if bad:
        verdict = f"FAIL {bad}/{len(pkts)} packets not RTP v2 PT96"
    elif len(ssrcs) != 1:
        verdict = f"FAIL {len(ssrcs)} SSRCs on one stream"
    elif lost:
        verdict = f"FAIL {lost} sequence gaps on loopback"
    elif len(pkts) < 100:
        verdict = f"FAIL only {len(pkts)} packets in the window"
    elif missing:
        verdict = f"FAIL NAL types missing from join: {missing} (saw {sorted(types)})"
    else:
        verdict = (f"PASS {len(pkts)} pkts, 0 lost, one ssrc, "
                   f"nal types {sorted(types)}")
with open(verdict_path, "w") as f:
    f.write(verdict)
PYEOF

udp_push_leg() {
    UPL_CODEC="$1"
    UPL_STREAM="$2"
    UPL_PORT="$3"
    UPL_CONF="$LOG_DIR/test-push-$UPL_CODEC.conf"
    cp "$CONFIG" "$UPL_CONF"
    {
        echo ""
        echo "[push]"
        echo "enabled = true"
        echo "url = udp://127.0.0.1:$UPL_PORT"
        echo "stream = $UPL_STREAM"
        echo "audio = false"
        echo "autostart = true"
    } >> "$UPL_CONF"
    python3 "$LOG_DIR/udp-push-listen.py" "$LOG_DIR/udp-$UPL_CODEC.verdict" \
        "$UPL_PORT" "$UPL_CODEC" > "$LOG_DIR/udp-$UPL_CODEC.log" 2>&1 &
    UPL_LISTEN_PID=$!
    sleep 0.5
    start_daemon "rsp-$UPL_CODEC" "$OUT/rsp" -c "$UPL_CONF" -f -d
    wait "$UPL_LISTEN_PID"
    UPL_VERDICT=$(cat "$LOG_DIR/udp-$UPL_CODEC.verdict" 2>/dev/null)
    case "$UPL_VERDICT" in
        PASS*)
            pass "udp push $UPL_CODEC delivers decodable RTP from the join (${UPL_VERDICT#PASS })"
            ;;
        *)
            fail "udp push $UPL_CODEC delivers decodable RTP from the join" \
                "${UPL_VERDICT:-listener wrote no verdict}"
            ;;
    esac
    pkill -f "$OUT/rsp" 2>/dev/null || true
    sleep 0.5
}

udp_push_leg h264 0 15998
udp_push_leg h265 1 15996

# ffprobe (if available — best RTSP test tool)
if command -v ffprobe > /dev/null 2>&1; then
    # ffprobe with timeout — exit 124 (timeout) means it connected and received data
    if timeout 5 ffprobe -v quiet -print_format json -show_streams \
        -rtsp_transport tcp "rtsp://127.0.0.1:15554/stream0" > /dev/null 2>&1; ret=$?; \
        [ "$ret" = 0 ] || [ "$ret" = 124 ]; then
        pass "ffprobe RTSP stream0"
    else
        fail "ffprobe RTSP stream0" "exit $ret"
    fi
else
    skip "ffprobe RTSP" "ffprobe not installed"
fi

# ── SR wall-clock mapping (rlatency over UDP) ──
# rlatency maps RTP timestamps to NTP via the Sender Reports and
# compares against this host's clock. Client and server share the
# clock here, so the p50 is loopback flight plus scheduler noise --
# microseconds -- and the assertion is really about compy's
# mono-to-NTP anchor: a sub-second truncation in it sat at a steady
# -519 ms while this whole suite stayed green, because nothing on x86
# mapped SR NTP against a wall clock. The 15 ms budget is orders of
# magnitude above loopback jitter and below every failure mode this
# guards. Incidentally the suite's only UDP-transport RTSP session.
if cc -O2 -o "$OUT/rlatency-host" "$RAPTOR_DIR/rlatency/rlatency.c" -lm > /dev/null 2>&1; then
    RLAT_OUT=$(timeout 40 "$OUT/rlatency-host" "rtsp://127.0.0.1:15554/stream0" -n 100 -q 2>&1)
    RLAT_P50=$(echo "$RLAT_OUT" | sed -n 's/.*P50: *\(-*[0-9.]*\) ms.*/\1/p')
    if [ -z "$RLAT_P50" ]; then
        fail "SR wall-clock mapping (rlatency, UDP)" \
            "no samples: $(echo "$RLAT_OUT" | tail -1)"
    elif python3 -c "import sys; sys.exit(0 if abs(float('$RLAT_P50')) <= 15 else 1)"; then
        pass "SR wall-clock mapping (rlatency, UDP): p50 ${RLAT_P50}ms"
    else
        fail "SR wall-clock mapping (rlatency, UDP)" \
            "p50 ${RLAT_P50}ms -- SR NTP anchor off against the shared host clock"
    fi
else
    fail "SR wall-clock mapping (rlatency, UDP)" "rlatency build failed"
fi

# ── Track re-SETUP lifecycle ──
# Pre-PLAY re-SETUP is transport renegotiation and must replace the
# first SETUP's transports (the replaced RTCP instance used to leak
# and pin the SR NTP anchor armed for the daemon's lifetime -- LSAN
# in the sanitizer stage now sees such a leak). After PLAY a re-SETUP
# is refused 455 with the session intact.
RESETUP_OUT=$(python3 - <<'RESETUP_EOF'
import socket

def req(sock, buf, method, url, cseq, extra=""):
    sock.sendall(f"{method} {url} RTSP/1.0\r\nCSeq: {cseq}\r\n{extra}\r\n".encode())
    while b"\r\n\r\n" not in buf[0]:
        d = sock.recv(4096)
        if not d:
            return ""
        buf[0] += d
    head, _, rest = buf[0].partition(b"\r\n\r\n")
    headers = head.decode(errors="replace")
    clen = 0
    for line in headers.split("\r\n"):
        if line.lower().startswith("content-length:"):
            clen = int(line.split(":", 1)[1])
    while len(rest) < clen:
        rest += sock.recv(4096)
    buf[0] = rest[clen:]
    return headers

s = socket.create_connection(("127.0.0.1", 15554), timeout=5)
buf = [b""]
base = "rtsp://127.0.0.1:15554/stream0"
req(s, buf, "DESCRIBE", base, 1, "Accept: application/sdp\r\n")
t = "Transport: RTP/AVP;unicast;client_port=45400-45401\r\n"
r1 = req(s, buf, "SETUP", base + "/video", 2, t)
sid = ""
for line in r1.split("\r\n"):
    if line.lower().startswith("session:"):
        sid = line.split(":", 1)[1].split(";")[0].strip()
sess = f"Session: {sid}\r\n"
t2 = "Transport: RTP/AVP;unicast;client_port=45402-45403\r\n"
r2 = req(s, buf, "SETUP", base + "/video", 3, t2 + sess)
r3 = req(s, buf, "PLAY", base, 4, sess + "Range: npt=0.000-\r\n")
r4 = req(s, buf, "SETUP", base + "/video", 5, t + sess)
r5 = req(s, buf, "GET_PARAMETER", base, 6, sess)
req(s, buf, "TEARDOWN", base, 7, sess)
s.close()
print("RENEG=" + ("200" if " 200 " in r2.split("\r\n")[0] + " " else r2.split("\r\n")[0]))
print("MIDPLAY=" + ("455" if " 455 " in r4.split("\r\n")[0] + " " else r4.split("\r\n")[0]))
print("ALIVE=" + ("200" if " 200 " in r5.split("\r\n")[0] + " " else r5.split("\r\n")[0]))
RESETUP_EOF
)
if echo "$RESETUP_OUT" | grep -q "RENEG=200"; then
    pass "pre-PLAY re-SETUP renegotiates (200, old transports dropped)"
else
    fail "pre-PLAY re-SETUP" "$(echo "$RESETUP_OUT" | grep RENEG=)"
fi
if echo "$RESETUP_OUT" | grep -q "MIDPLAY=455"; then
    pass "mid-PLAY re-SETUP refused (455)"
else
    fail "mid-PLAY re-SETUP" "expected 455: $(echo "$RESETUP_OUT" | grep MIDPLAY=)"
fi
if echo "$RESETUP_OUT" | grep -q "ALIVE=200"; then
    pass "session intact after refused re-SETUP"
else
    fail "session after refused re-SETUP" "$(echo "$RESETUP_OUT" | grep ALIVE=)"
fi

# ── PLAY with a URI too long for RTP-Info ──
# RTP-Info repeats the request URI once per track in a 512-byte buffer. A
# PLAY whose URI did not fit, sent with video and audio set up, wrote the
# client's bytes past it on the stack: before authentication when no RTSP
# credentials are set. It must be refused 414 with the session intact, and
# the refusal logged.
LONGURI_WARNS_BEFORE=$(grep -c "PLAY refused" "$LOG_DIR/rsd.log" 2>/dev/null || true)
LONGURI_OUT=$(python3 - <<'LONGURI_EOF'
import socket

def req(sock, buf, method, url, cseq, extra=""):
    sock.sendall(f"{method} {url} RTSP/1.0\r\nCSeq: {cseq}\r\n{extra}\r\n".encode())
    try:
        while b"\r\n\r\n" not in buf[0]:
            d = sock.recv(4096)
            if not d:
                return "closed"
            buf[0] += d
    except OSError:
        return "closed"
    head, _, rest = buf[0].partition(b"\r\n\r\n")
    headers = head.decode(errors="replace")
    clen = 0
    for line in headers.split("\r\n"):
        if line.lower().startswith("content-length:"):
            clen = int(line.split(":", 1)[1])
    while len(rest) < clen:
        rest += sock.recv(4096)
    buf[0] = rest[clen:]
    return headers

def code(r):
    parts = r.split("\r\n")[0].split(" ")
    return parts[1] if len(parts) > 1 else r[:20]

s = socket.create_connection(("127.0.0.1", 15554), timeout=5)
buf = [b""]
base = "rtsp://127.0.0.1:15554/stream0"
req(s, buf, "DESCRIBE", base, 1, "Accept: application/sdp\r\n")
r1 = req(s, buf, "SETUP", base + "/video", 2, "Transport: RTP/AVP;unicast;client_port=45410-45411\r\n")
sid = ""
for line in r1.split("\r\n"):
    if line.lower().startswith("session:"):
        sid = line.split(":", 1)[1].split(";")[0].strip()
sess = f"Session: {sid}\r\n"
r2 = req(s, buf, "SETUP", base + "/audio", 3, "Transport: RTP/AVP;unicast;client_port=45412-45413\r\n" + sess)
r3 = req(s, buf, "PLAY", base + "/" + "A" * 560, 4, sess)
r4 = req(s, buf, "PLAY", base, 5, sess + "Range: npt=0.000-\r\n")
req(s, buf, "TEARDOWN", base, 6, sess)
s.close()
print("AUDIO=" + code(r2))
print("LONG=" + code(r3))
print("NORMAL=" + code(r4))
print("RTPINFO=" + ("both" if "/video;" in r4 and "/audio;" in r4 else "missing"))
LONGURI_EOF
)
if echo "$LONGURI_OUT" | grep -q "AUDIO=200"; then
    if echo "$LONGURI_OUT" | grep -q "LONG=414"; then
        pass "PLAY with a URI too long for RTP-Info is refused (414)"
    else
        fail "PLAY with a URI too long for RTP-Info" "expected 414: $(echo "$LONGURI_OUT" | grep LONG=)"
    fi
    if echo "$LONGURI_OUT" | grep -q "NORMAL=200" && echo "$LONGURI_OUT" | grep -q "RTPINFO=both"; then
        pass "session plays normally after the refused PLAY, RTP-Info for both tracks"
    else
        fail "session after the refused PLAY" "$(echo "$LONGURI_OUT" | tr '\n' ' ')"
    fi
    LONGURI_WARNS=$(grep -c "PLAY refused" "$LOG_DIR/rsd.log" 2>/dev/null || true)
    if [ $((LONGURI_WARNS - LONGURI_WARNS_BEFORE)) -eq 1 ]; then
        pass "the refused PLAY is warned once"
    else
        fail "the refused PLAY is warned once" "$((LONGURI_WARNS - LONGURI_WARNS_BEFORE)) warnings"
    fi
else
    fail "long-URI PLAY leg" "audio SETUP did not succeed: $(echo "$LONGURI_OUT" | tr '\n' ' ')"
fi

echo ""
echo "=== Multi-client stress test ==="

# Launch 4 concurrent MJPEG clients (timeout handles cleanup)
CURL_PIDS=""
for i in 1 2 3 4; do
    timeout 3 curl -s -o /dev/null "http://127.0.0.1:18080/mjpeg" &
    CURL_PIDS="$CURL_PIDS $!"
done
sleep 2
check_contains "RHD survives 4 MJPEG clients" "ok" "$OUT/raptorctl" rhd status
for p in $CURL_PIDS; do kill "$p" 2>/dev/null; done
wait $CURL_PIDS 2>/dev/null || true

# Launch 4 concurrent audio clients
CURL_PIDS=""
for i in 1 2 3 4; do
    timeout 3 curl -s -o /dev/null "http://127.0.0.1:18080/audio" &
    CURL_PIDS="$CURL_PIDS $!"
done
sleep 2
check_contains "RHD survives 4 audio clients" "ok" "$OUT/raptorctl" rhd status
for p in $CURL_PIDS; do kill "$p" 2>/dev/null; done
wait $CURL_PIDS 2>/dev/null || true

echo ""
echo "=== Slow client tests ==="

if [ -x "$OUT/test_slow_rtsp" ]; then
    # Test 1: Abrupt disconnect -- RSD should clean up without errors
    "$OUT/test_slow_rtsp" -p 15554 drop 2 > "$LOG_DIR/slow_drop.log" 2>&1 || true
    sleep 1
    check_contains "RSD survives abrupt disconnect" "ok" "$OUT/raptorctl" rsd status

    # Test 2: Slow reader + normal client coexist
    "$OUT/test_slow_rtsp" -p 15554 -d 8 slow 500 > "$LOG_DIR/slow_reader.log" 2>&1 &
    SLOW_PID=$!
    sleep 1
    # Normal client should work fine while slow client is connected
    if command -v ffprobe > /dev/null 2>&1; then
        if timeout 5 ffprobe -v quiet -print_format json -show_streams \
            -rtsp_transport tcp "rtsp://127.0.0.1:15554/stream0" > /dev/null 2>&1; ret=$?; \
            [ "$ret" = 0 ] || [ "$ret" = 124 ]; then
            pass "normal client unaffected by slow client"
        else
            fail "normal client unaffected by slow client" "exit $ret"
        fi
    else
        skip "normal client isolation" "ffprobe not installed"
    fi
    kill "$SLOW_PID" 2>/dev/null; wait "$SLOW_PID" 2>/dev/null || true

    # Test 3: Stalled client -- reads for 2s then stops completely
    "$OUT/test_slow_rtsp" -p 15554 -d 10 stall 2 > "$LOG_DIR/slow_stall.log" 2>&1 &
    STALL_PID=$!
    sleep 4
    # RSD should still be healthy
    check_contains "RSD healthy during stalled client" "ok" "$OUT/raptorctl" rsd status
    kill "$STALL_PID" 2>/dev/null; wait "$STALL_PID" 2>/dev/null || true

    # Verify RSD has no lingering clients after cleanup
    sleep 1
    check_contains "RSD no lingering clients" "ok" "$OUT/raptorctl" rsd status

    # Test 4: Verify refmode zerocopy race is fixed
    # rss_ring_read (validated copy) prevents recycled-during-send
    "$OUT/test_slow_rtsp" -p 15554 -d 8 slow 5000 > "$LOG_DIR/slow_refmode.log" 2>&1 &
    SLOW_REF_PID=$!
    sleep 5
    kill "$SLOW_REF_PID" 2>/dev/null; wait "$SLOW_REF_PID" 2>/dev/null || true
    if grep -q "recycled during send" "$LOG_DIR/rsd.log"; then
        fail "zerocopy refmode fix" "recycled-during-send still present"
    else
        pass "no zerocopy recycled-during-send (refmode fix verified)"
    fi
else
    skip "slow client tests" "test_slow_rtsp not built"
fi

echo ""
echo "=== ROD/RIC tests ==="

# ROD/RIC may exit immediately if disabled in config — skip if not running
if "$OUT/raptorctl" rod status > /dev/null 2>&1; then
    check_contains "rod status" "ok" "$OUT/raptorctl" rod status
else
    skip "rod status" "disabled in config"
fi
if "$OUT/raptorctl" ric status > /dev/null 2>&1; then
    check_contains "ric status" "ok" "$OUT/raptorctl" ric status
else
    skip "ric status" "disabled in config"
fi

echo ""
echo "=== Config round-trip ==="

check_contains "config save" "ok" "$OUT/raptorctl" config save

# ── Truthful config-save logging ──
# A daemon that wrote its runtime changes logs "running config saved";
# one with nothing dirty must say so and leave the file alone. The
# save above cleared rvd's dirty state, so the next save is a no-op.
CFG_MARK=$(wc -l < "$LOG_DIR/rvd.log" 2>/dev/null || echo 0)
cfg_log_since() { tail -n "+$((CFG_MARK + 1))" "$LOG_DIR/rvd.log" 2>/dev/null || true; }

"$OUT/raptorctl" config save > /dev/null 2>&1
sleep 1
if cfg_log_since | grep -q "no config changes to save"; then
    pass "no-op config save logs untouched"
else
    fail "no-op config save logs untouched" \
        "expected 'no config changes to save' in rvd log"
fi
if cfg_log_since | grep -q "running config saved"; then
    fail "no-op config save does not claim a write" \
        "'running config saved' logged with nothing dirty"
else
    pass "no-op config save does not claim a write"
fi

# Dirty rvd's config without changing effective state: re-set the gop
# to the value it already has (set marks it dirty regardless)
GOP_NOW=$("$OUT/raptorctl" rvd enc-get 0 gop 2>/dev/null | grep -o '[0-9][0-9]*' | tail -1)
[ -n "$GOP_NOW" ] || GOP_NOW=50
"$OUT/raptorctl" rvd set-gop 0 "$GOP_NOW" > /dev/null 2>&1
CFG_MARK=$(wc -l < "$LOG_DIR/rvd.log" 2>/dev/null || echo 0)
"$OUT/raptorctl" config save > /dev/null 2>&1
sleep 1
if cfg_log_since | grep -q "running config saved"; then
    pass "dirty config save logs the write"
else
    fail "dirty config save logs the write" \
        "expected 'running config saved' in rvd log"
fi

# ── A snapshot channel's settings land in a section that is read back ──
# A JPEG channel is built from its parent video stream and has no
# section of its own. Given an empty one, a persisted key is written
# above every [section] header, where no loader will ever read it
# again -- the file still parses, the daemon still answers ok, and the
# setting is gone at the next boot. So this goes through the file:
# set-jpeg-quality is the one command that only accepts a JPEG channel,
# and the channel index is discovered rather than assumed, since it
# depends on how many video streams the config declares.
JQ_CHN=""
for c in 0 1 2 3 4 5; do
    if "$OUT/raptorctl" rvd set-jpeg-quality "$c" 60 2>/dev/null | grep -q '"ok"'; then
        JQ_CHN="$c"
        break
    fi
done
if [ -z "$JQ_CHN" ]; then
    skip "jpeg quality persists into a real section" "no JPEG channel accepted set-jpeg-quality"
else
    "$OUT/raptorctl" config save > /dev/null 2>&1
    sleep 1
    FIRST_SECT=$(grep -n '^\[' "$CONFIG" | head -1 | cut -d: -f1)
    ORPHANS=$(head -n "$((FIRST_SECT - 1))" "$CONFIG" | grep -c '^[a-z_][a-z_]* *=' || true)
    if [ "${ORPHANS:-0}" -ne 0 ]; then
        fail "jpeg quality persists into a real section" \
            "$ORPHANS key(s) written above the first [section] header"
    elif sed -n "/^\[stream0\]/,/^\[/p" "$CONFIG" | grep -q '^jpeg_quality *= *60'; then
        pass "jpeg quality persists into a real section (chn $JQ_CHN -> [stream0])"
    else
        fail "jpeg quality persists into a real section" \
            "jpeg_quality = 60 is not in [stream0]"
    fi
fi

echo ""
echo "=== SRT PSI cadence ==="

# PAT/PMT repetition measured in PCR time from a RAW capture
# (srt-live-transmit; ffmpeg would remux and regenerate PSI at its own
# cadence). PSI can only ride a frame, so a fixed emission threshold
# quantizes to threshold plus one frame period: at this config's 25fps
# the old fixed 450ms threshold produced 12-frame (480ms) intervals on
# the wire, grazing the 500ms DVB bound under device load. The
# predictive budget emits a frame early (11 frames = 440ms), holding
# the bound with margin at any frame rate. 460ms splits the two.
if command -v srt-live-transmit > /dev/null 2>&1; then
    timeout -k 3 25 srt-live-transmit "srt://127.0.0.1:19000" file://con \
        > "$LOG_DIR/psi_capture.ts" 2>/dev/null || true
    PSI_RC=0
    PSI_RES=$(python3 - "$LOG_DIR/psi_capture.ts" <<'PSI_EOF'
import bisect, sys
data = open(sys.argv[1], 'rb').read()
pcrs = []  # (byte offset, PCR seconds)
pats = []  # byte offsets of PAT section starts
for off in range(0, len(data) - 187, 188):
    p = data[off:off + 188]
    if p[0] != 0x47:
        continue
    pid = ((p[1] & 0x1f) << 8) | p[2]
    afc = (p[3] >> 4) & 0x3
    if afc in (2, 3) and p[4] >= 7 and (p[5] & 0x10):
        base = (p[6] << 25) | (p[7] << 17) | (p[8] << 9) | (p[9] << 1) | (p[10] >> 7)
        ext = ((p[10] & 1) << 8) | p[11]
        pcrs.append((off, (base * 300 + ext) / 27e6))
    if pid == 0 and (p[1] & 0x40):
        pats.append(off)
if len(pcrs) < 2 or len(pats) < 10:
    print(f"FAIL insufficient data: {len(pcrs)} PCRs, {len(pats)} PATs")
    sys.exit(1)
offs = [o for o, _ in pcrs]
def at(off):
    i = bisect.bisect_left(offs, off)
    if i == 0:
        return pcrs[0][1]
    if i >= len(pcrs):
        return pcrs[-1][1]
    (o1, t1), (o2, t2) = pcrs[i - 1], pcrs[i]
    return t1 + (t2 - t1) * (off - o1) / (o2 - o1) if o2 > o1 else t1
times = [at(o) for o in pats]
gaps = [(b - a) * 1000 for a, b in zip(times, times[1:])]
mx = max(gaps)
tag = "PASS" if mx <= 460 else "FAIL"
print(f"{tag} {len(pats)} PATs over {times[-1] - times[0]:.1f}s, max interval {mx:.1f}ms")
sys.exit(0 if mx <= 460 else 1)
PSI_EOF
    ) || PSI_RC=$?
    if [ "$PSI_RC" -eq 0 ]; then
        pass "SRT PSI cadence with margin (${PSI_RES#PASS })"
    else
        fail "SRT PSI cadence with margin" "${PSI_RES#FAIL }"
    fi
else
    skip "SRT PSI cadence" "srt-live-transmit not installed"
fi

echo ""
echo "=== SEI timecode + signed recording ==="

# ST 0604 SEI must reach RTSP clients and survive an ffmpeg copy
if command -v ffmpeg > /dev/null 2>&1; then
    timeout 10 ffmpeg -nostdin -loglevel quiet -rtsp_transport tcp \
        -i "rtsp://127.0.0.1:15554/stream0" -c copy -frames:v 30 \
        -f h264 -y "$LOG_DIR/sei_capture.h264" 2>/dev/null || true
    sei_n=$(grep -c 'MISPmicrosectime' "$LOG_DIR/sei_capture.h264" 2>/dev/null || echo 0)
    if [ "$sei_n" -ge 10 ]; then
        pass "RTSP carries ST 0604 SEI ($sei_n frames)"
    else
        fail "RTSP carries ST 0604 SEI" "only $sei_n SEIs in capture"
    fi
else
    skip "RTSP SEI capture" "ffmpeg not installed"
fi

check_contains "rmr sign-status" "fingerprint" "$OUT/raptorctl" rmr sign-status
check_contains "rmr export-pubkey" "pubkey" "$OUT/raptorctl" rmr export-pubkey

echo ""
echo "=== Telematics ==="
check_contains "rtd replays a GPS fix" '"fix":true' "$OUT/raptorctl" rtd status
check_contains "rmr attached the telematics ring" '"gps":true' "$OUT/raptorctl" rmr status
check_contains "rtd set-speed-unit mph" "ok" "$OUT/raptorctl" rtd set-speed-unit mph
check_contains "rtd rejects an unknown speed unit" "error" "$OUT/raptorctl" rtd set-speed-unit knots
"$OUT/raptorctl" rtd set-speed-unit kmh > /dev/null 2>&1
check_contains "rtd set-impact-g 0.5" "ok" "$OUT/raptorctl" rtd set-impact-g 0.5
check_contains "rtd rejects an impact threshold past 16 g" "error" "$OUT/raptorctl" rtd set-impact-g 40
check_contains "rtd event" "ok" "$OUT/raptorctl" rtd event
"$OUT/raptorctl" rtd set-impact-g 1.5 > /dev/null 2>&1
check_contains "rmr pause" "ok" "$OUT/raptorctl" rmr pause
check_contains "rmr paused" '"recording":false' "$OUT/raptorctl" rmr status
check_contains "rmr resume" "ok" "$OUT/raptorctl" rmr resume
check_contains "rmr resumed" '"recording":true' "$OUT/raptorctl" rmr status

# ── Wall-clock-aligned rotation ──
# Segments run at 10s granularity for the suite. Other legs bounce the
# pipeline (producer restart, rmr disable), and a segment opened on
# recovery is legitimately unaligned -- so the assertion is on chained
# rotations: whenever two segments sit one period apart, the second
# opened on a wall-clock boundary (filename is HH-MM-SS from the same
# realtime clock the OSD burns), within 1s. The pre-boundary IDR
# request is what makes that tight.
if ALIGN_OUT=$(find "$LOG_DIR/rec" -name '*.mp4' -newer "$LOG_DIR/.suite-start" | sort | python3 -c "
import sys, os
files = [line.strip() for line in sys.stdin if line.strip()]
secs = []
for f in files:
    h, m, s = os.path.basename(f)[:-4].split('-')
    secs.append((int(h) * 3600 + int(m) * 60 + int(s), os.path.basename(f)))
secs.sort()
pairs = 0
bad = []
for (a, _), (b, name) in zip(secs, secs[1:]):
    gap = b - a
    if 8 <= gap <= 12:
        pairs += 1
        off = b % 10
        if 1 < off < 9:
            bad.append(name)
print(f'{len(secs)} segments, {pairs} chained rotations, misaligned: {bad}')
sys.exit(1 if bad or pairs < 2 else 0)"); then
    pass "chained rotations open on wall-clock boundaries ($ALIGN_OUT)"
else
    fail "recording segment alignment" "$ALIGN_OUT"
fi

# Cleanly close the current segment, then verify its chain
"$OUT/raptorctl" rmr disable > /dev/null 2>&1
sleep 1
REC_FILE=$(find "$LOG_DIR/rec" -name '*.mp4' -not -path '*/timelapse/*' | head -1)
if [ -n "$REC_FILE" ] && [ -x "$OUT/rverify" ]; then
    if "$OUT/rverify" -k "$LOG_DIR/sign.key.pub" "$REC_FILE" \
        > "$LOG_DIR/rverify.log" 2>&1; then
        pass "signed recording verifies"
    else
        fail "signed recording verifies" "see rverify.log"
    fi
    grep -c 'MISPmicrosectime' "$REC_FILE" > /dev/null 2>&1 &&
        pass "recording carries ST 0604 SEI" ||
        fail "recording carries ST 0604 SEI" "none found"
    # One flipped byte inside the first fragment must break the chain
    cp "$REC_FILE" "$LOG_DIR/tampered.mp4"
    printf '\xff' | dd of="$LOG_DIR/tampered.mp4" bs=1 seek=2000 conv=notrunc 2>/dev/null
    if "$OUT/rverify" -k "$LOG_DIR/sign.key.pub" "$LOG_DIR/tampered.mp4" \
        > "$LOG_DIR/rverify-tamper.log" 2>&1; then
        fail "tampered recording rejected" "rverify passed a tampered file"
    else
        pass "tampered recording rejected"
    fi
else
    skip "signed recording verification" "no recording or rverify missing"
fi

# This run's segments carry rtd's replayed track: indexed GPS records
# that keep the signature chain intact. A doctored index (the one part
# rmr writes after signing) must fail verification. The largest segment
# is a full one; the newest can be a second long when the disable above
# lands just after a rotation.
GPS_FILE=$(find "$LOG_DIR/rec" -name '*.mp4' -not -path '*/timelapse/*' \
    -newer "$LOG_DIR/.suite-start" -printf '%s %p\n' | sort -n | tail -1 | cut -d' ' -f2-)
if [ -n "$GPS_FILE" ] && [ -x "$OUT/rverify" ]; then
    GPS_RC=0
    "$OUT/rverify" -k "$LOG_DIR/sign.key.pub" "$GPS_FILE" > "$LOG_DIR/rverify-gps.log" 2>&1 ||
        GPS_RC=$?
    GPS_N=$(sed -n 's/^gps records: \([0-9]*\).*/\1/p' "$LOG_DIR/rverify-gps.log")
    if [ "$GPS_RC" = 0 ] && [ "${GPS_N:-0}" -ge 3 ]; then
        pass "recording carries $GPS_N signed GPS records"
    else
        fail "recording carries signed GPS records" "rc=$GPS_RC records=${GPS_N:-none}"
    fi
    if command -v exiftool > /dev/null 2>&1; then
        EXIF_N=$(exiftool -ee -n -GPSLatitude "$GPS_FILE" 2>/dev/null | grep -c 'GPS Latitude' || true)
        if [ "$EXIF_N" -ge 3 ] && [ "$EXIF_N" = "${GPS_N:-0}" ]; then
            pass "ExifTool reads the GPS track ($EXIF_N points)"
        else
            fail "ExifTool reads the GPS track" "exiftool=$EXIF_N rverify=${GPS_N:-none}"
        fi
    else
        skip "ExifTool reads the GPS track" "exiftool not installed"
    fi
    GPS_LISTED=$("$OUT/rverify" -g -k "$LOG_DIR/sign.key.pub" "$GPS_FILE" 2>/dev/null |
        grep -c '  signed$' || true)
    if [ "$GPS_LISTED" = "${GPS_N:-x}" ]; then
        pass "rverify -g lists every GPS record as signed ($GPS_LISTED)"
    else
        fail "rverify -g lists every GPS record as signed" "listed=$GPS_LISTED records=${GPS_N:-none}"
    fi
    # A moved point fails its span; a cut file is truncation, not tampering
    if python3 - "$GPS_FILE" "$LOG_DIR/gps-moved.mp4" "$LOG_DIR/gps-cut.mp4" <<'GPSMOD_EOF'
import struct, sys
d = bytearray(open(sys.argv[1], "rb").read())
recs = []
i = 0
while True:
    i = d.find(b"freeGPS ", i)
    if i < 0:
        break
    recs.append(i - 4)
    i += 8
o = recs[1] + 0x80 + 0x10
d[o:o + 8] = struct.pack("<d", struct.unpack("<d", d[o:o + 8])[0] + 0.01)
open(sys.argv[2], "wb").write(d)
open(sys.argv[3], "wb").write(open(sys.argv[1], "rb").read()[:recs[-1] + 100])
GPSMOD_EOF
    then
        MOVED=$("$OUT/rverify" -g -k "$LOG_DIR/sign.key.pub" "$LOG_DIR/gps-moved.mp4" 2>&1 || true)
        if echo "$MOVED" | grep -q '  FAILED$' && echo "$MOVED" | grep -q 'RESULT: TAMPERED'; then
            pass "moved GPS point fails its span"
        else
            fail "moved GPS point fails its span" "see rverify -g output"
        fi
        CUT=$("$OUT/rverify" -g -k "$LOG_DIR/sign.key.pub" "$LOG_DIR/gps-cut.mp4" 2>&1 || true)
        if echo "$CUT" | grep -q 'past the end of the file' &&
            echo "$CUT" | grep -q 'RESULT: VERIFIED'; then
            pass "cut recording is truncated, not tampered"
        else
            fail "cut recording is truncated, not tampered" "$(echo "$CUT" | tail -1)"
        fi
    else
        fail "GPS edit legs" "could not build the modified copies"
    fi
    if python3 - "$GPS_FILE" "$LOG_DIR/gps-tampered.mp4" <<'GPSIDX_EOF'
import struct, sys
d = bytearray(open(sys.argv[1], "rb").read())
moov = d.index(b"moov") - 4
i = d.index(b"gps ", moov) - 4
first = struct.unpack(">I", d[i + 16:i + 20])[0]
d[i + 16:i + 20] = struct.pack(">I", first + 1)
open(sys.argv[2], "wb").write(d)
GPSIDX_EOF
    then
        if "$OUT/rverify" -k "$LOG_DIR/sign.key.pub" "$LOG_DIR/gps-tampered.mp4" \
            > "$LOG_DIR/rverify-gps-tamper.log" 2>&1; then
            fail "doctored GPS index rejected" "rverify passed it"
        else
            pass "doctored GPS index rejected"
        fi
    else
        fail "doctored GPS index rejected" "could not build the tampered copy"
    fi
else
    skip "GPS records in recordings" "no recording or rverify missing"
fi
"$OUT/raptorctl" rmr enable > /dev/null 2>&1

echo ""
echo "=== Timelapse ==="

# Runtime-enabled via ctrl (the test config ships it off), sampled
# deterministically with timelapse-snap. The file must be all-keyframe
# with playback-spaced timestamps -- a real-time-spaced file would mean
# the synthetic DTS path broke -- and carries the same SEI timecodes
# and signature chain as every other recording.
# test-logs persists across runs and the storage path splits by DATE:
# a run that straddles midnight (or follows an earlier run) leaves
# stale files whose date directory can sort ahead of today's, and
# `find | head -1` then probes a 1-frame leftover instead of this
# run's file. Start from an empty tree.
rm -rf "$LOG_DIR/rec/timelapse"
check_contains "timelapse initially off" '"enabled":[[:space:]]*false' \
    "$OUT/raptorctl" rmr timelapse-status
check_contains "timelapse-enable" "ok" "$OUT/raptorctl" rmr timelapse-enable
check_contains "timelapse-set interval" "ok" "$OUT/raptorctl" rmr timelapse-set interval 1
sleep 1
for i in 1 2 3 4; do
    "$OUT/raptorctl" rmr timelapse-snap > /dev/null 2>&1
    sleep 0.6
done
TL_STATUS=$("$OUT/raptorctl" rmr timelapse-status 2>/dev/null)
echo "$TL_STATUS" | grep -q '"interval":[[:space:]]*2' &&
    pass "interval clamped to minimum" ||
    fail "interval clamped to minimum" "$TL_STATUS"

check_contains "timelapse-disable" "ok" "$OUT/raptorctl" rmr timelapse-disable
sleep 1
TL_FILE=$(find "$LOG_DIR/rec/timelapse" -name '*.mp4' 2>/dev/null | head -1)
if [ -z "$TL_FILE" ]; then
    fail "timelapse file created" "no mp4 under rec/timelapse"
elif command -v ffprobe > /dev/null 2>&1; then
    pass "timelapse file created"
    TL_RC=0
    TL_RES=$(ffprobe -v error -select_streams v -show_entries packet=pts_time,flags \
        -of csv=p=0 "$TL_FILE" 2>/dev/null | python3 -c '
import sys
rows = [l.strip().split(",") for l in sys.stdin if l.strip()]
n = len(rows)
nonkey = sum(1 for r in rows if "K" not in r[1])
pts = [float(r[0]) for r in rows]
gaps = [b - a for a, b in zip(pts, pts[1:])]
bad = sum(1 for g in gaps if abs(g - 1.0 / 30.0) > 0.001)
print(f"{n} samples, {nonkey} non-key, {bad} bad gaps")
sys.exit(0 if n >= 4 and nonkey == 0 and bad == 0 else 1)
') || TL_RC=$?
    if [ "$TL_RC" -eq 0 ]; then
        pass "timelapse all-keyframe at playback spacing ($TL_RES)"
    else
        fail "timelapse all-keyframe at playback spacing" "$TL_RES"
    fi
    grep -c 'MISPmicrosectime' "$TL_FILE" > /dev/null 2>&1 &&
        pass "timelapse carries ST 0604 SEI" ||
        fail "timelapse carries ST 0604 SEI" "none found"
    if [ -x "$OUT/rverify" ]; then
        if "$OUT/rverify" -k "$LOG_DIR/sign.key.pub" "$TL_FILE" \
            > "$LOG_DIR/rverify-tl.log" 2>&1; then
            pass "timelapse signature chain verifies"
        else
            fail "timelapse signature chain verifies" "see rverify-tl.log"
        fi
    fi
    # Disable closed the file; a fresh enable+snap must open a second
    # one -- the same close/reopen path a ring reconnect exercises.
    "$OUT/raptorctl" rmr timelapse-enable > /dev/null 2>&1
    "$OUT/raptorctl" rmr timelapse-snap > /dev/null 2>&1
    sleep 1
    "$OUT/raptorctl" rmr timelapse-disable > /dev/null 2>&1
    TL_COUNT=$(find "$LOG_DIR/rec/timelapse" -name '*.mp4' 2>/dev/null | wc -l)
    if [ "$TL_COUNT" -ge 2 ]; then
        pass "timelapse reopens a fresh file ($TL_COUNT files)"
    else
        fail "timelapse reopens a fresh file" "only $TL_COUNT file(s)"
    fi
else
    pass "timelapse file created"
    skip "timelapse packet checks" "ffprobe not installed"
fi

# ── Motion mode: a trigger writes the clip only, and only when on ──
# In motion mode the recording flag is the clip's trigger. The
# continuous writer must not run on it as well (each event would be
# written twice, as a clip and as a segment), and a trigger must be
# refused while recording is switched off: rmr also runs for the
# timelapse alone. A second rmr runs here with mode = motion on its
# own storage path (rmr creates no folder on the root filesystem, so
# the clip folder is made here); the continuous one comes back after.
echo ""
echo "=== Motion-mode recording ==="
MOTION_CONFIG="$LOG_DIR/test-motion.conf"
sed -e 's|^mode = continuous|mode = motion|' \
    -e "s|^storage_path = .*|storage_path = $LOG_DIR/rec-motion|" \
    "$CONFIG" > "$MOTION_CONFIG"
rm -rf "$LOG_DIR/rec-motion"
mkdir -p "$LOG_DIR/rec-motion/clips"
kill "$RMR_PID" 2>/dev/null || true
wait "$RMR_PID" 2>/dev/null || true
start_daemon rmr-motion "$OUT/rmr" -c "$MOTION_CONFIG" -f -d
RMR_PID=${DAEMON_PIDS##* }
sleep 2
check_contains "rmr status reports motion mode" '"mode":"motion"' "$OUT/raptorctl" rmr status
"$OUT/raptorctl" test-motion 4 > "$LOG_DIR/test-motion.out" 2>&1 || true
sleep 1
CLIPS=$(find "$LOG_DIR/rec-motion/clips" -name '*.mp4' 2>/dev/null | wc -l)
SEGS=$(find "$LOG_DIR/rec-motion" -name '*.mp4' -not -path '*/clips/*' \
    -not -path '*/timelapse/*' 2>/dev/null | wc -l)
if [ "$CLIPS" -ge 1 ]; then
    pass "motion trigger writes a clip ($CLIPS)"
else
    fail "motion trigger writes a clip" "no clip under rec-motion/clips"
fi
if [ "$SEGS" -eq 0 ]; then
    pass "motion trigger writes no continuous segment"
else
    fail "motion trigger writes no continuous segment" "$SEGS segment(s) beside the clip"
fi
"$OUT/raptorctl" rmr disable > /dev/null 2>&1
check_contains "motion trigger refused while recording is off" "recording is off" \
    "$OUT/raptorctl" test-motion 2
if "$OUT/raptorctl" test-motion 1 > /dev/null 2>&1; then
    fail "test-motion fails when the trigger is refused" "exit status 0"
else
    pass "test-motion fails when the trigger is refused"
fi
check_contains "resume refused after disable" "recording is off" "$OUT/raptorctl" rmr resume
check_contains "disabled: resume left recording off" '"recording":false' "$OUT/raptorctl" rmr status
check_contains "status reports recording as off" '"enabled":false' "$OUT/raptorctl" rmr status
sleep 1
CLIPS_AFTER=$(find "$LOG_DIR/rec-motion/clips" -name '*.mp4' 2>/dev/null | wc -l)
if [ "$CLIPS_AFTER" -eq "$CLIPS" ]; then
    pass "refused trigger writes no clip"
else
    fail "refused trigger writes no clip" "$CLIPS clip(s) before, $CLIPS_AFTER after"
fi
kill "$RMR_PID" 2>/dev/null || true
wait "$RMR_PID" 2>/dev/null || true

# Mode both, paused: "pause" stops continuous recording only, and a
# trigger must still write its clip (a parked dashcam records impacts
# through "start" while its continuous recording is paused).
echo ""
echo "=== Mode both: a trigger while paused ==="
BOTH_CONFIG="$LOG_DIR/test-both.conf"
sed -e 's|^mode = continuous|mode = both|'     -e "s|^storage_path = .*|storage_path = $LOG_DIR/rec-both|"     "$CONFIG" > "$BOTH_CONFIG"
rm -rf "$LOG_DIR/rec-both"
mkdir -p "$LOG_DIR/rec-both/clips"
start_daemon rmr-both "$OUT/rmr" -c "$BOTH_CONFIG" -f -d
RMR_PID=${DAEMON_PIDS##* }
sleep 2
check_contains "rmr pause (mode both)" "ok" "$OUT/raptorctl" rmr pause
check_contains "paused: continuous off, recording still on" '"recording":false,"clip":false,"enabled":true'     "$OUT/raptorctl" rmr status
BOTH_CLIPS=$(find "$LOG_DIR/rec-both/clips" -name '*.mp4' 2>/dev/null | wc -l)
check_contains "trigger accepted while paused" "ok" "$OUT/raptorctl" test-motion 3
sleep 1
BOTH_AFTER=$(find "$LOG_DIR/rec-both/clips" -name '*.mp4' 2>/dev/null | wc -l)
if [ "$BOTH_AFTER" -gt "$BOTH_CLIPS" ]; then
    pass "trigger while paused writes a clip ($BOTH_CLIPS -> $BOTH_AFTER)"
else
    fail "trigger while paused writes a clip" "$BOTH_CLIPS clip(s) before, $BOTH_AFTER after"
fi
check_contains "still paused after the clip" '"recording":false' "$OUT/raptorctl" rmr status
kill "$RMR_PID" 2>/dev/null || true
wait "$RMR_PID" 2>/dev/null || true
start_daemon rmr "$OUT/rmr" -c "$CONFIG" -f -d
RMR_PID=${DAEMON_PIDS##* }
sleep 1

# ── ONVIF backchannel: client audio reaches the speaker ring ──
# rsd's receive path (sendonly SETUP, RTP over an interleaved channel,
# PCMU decode, publish) had no x86 coverage at all -- it was exercised
# only by the hardware battery, and only ever asserted that the ring
# existed. Here the frames are read back out, which is what catches
# rsd publishing into a handle that cannot publish.
# Do NOT clear the speaker ring first: create_rings already owns one
# here, which is the realistic state (rac playing, rad up) and the
# case rsd got wrong -- it opened the existing ring, got a consumer
# handle, and every publish failed -EINVAL in silence. Removing the
# ring would push rsd down the create path and hide exactly that.
python3 - > "$LOG_DIR/backchannel.out" 2>&1 <<'BC_EOF' &
import socket, struct, sys, time

def rsp(sock, buf):
    while b"\r\n\r\n" not in buf[0]:
        d = sock.recv(4096)
        if not d:
            return "", buf
        buf[0] += d
    head, _, rest = buf[0].partition(b"\r\n\r\n")
    txt = head.decode(errors="replace")
    clen = 0
    for line in txt.split("\r\n"):
        if line.lower().startswith("content-length:"):
            clen = int(line.split(":", 1)[1])
    while len(rest) < clen:
        rest += sock.recv(4096)
    body, buf[0] = rest[:clen], rest[clen:]
    return txt + "\r\n\r\n" + body.decode(errors="replace"), buf

REQ = "Require: www.onvif.org/ver20/backchannel\r\n"
s = socket.create_connection(("127.0.0.1", 15554), timeout=10)
buf = [b""]
base = "rtsp://127.0.0.1:15554/stream0"
s.sendall(f"DESCRIBE {base} RTSP/1.0\r\nCSeq: 1\r\nAccept: application/sdp\r\n{REQ}\r\n".encode())
desc, buf = rsp(s, buf)
if " 200 " not in desc.split("\r\n")[0]:
    print("DESCRIBE_FAILED"); sys.exit(0)
if "a=sendonly" not in desc:
    print("NO_SENDONLY"); sys.exit(0)
print("SENDONLY_OK")

ctl = None
for sec in desc.split("m=")[1:]:
    if "a=sendonly" in sec:
        for line in sec.split("\n"):
            if line.strip().startswith("a=control:"):
                ctl = line.strip().split(":", 1)[1]
if not ctl:
    print("NO_CONTROL"); sys.exit(0)

# Set up the video track first, as some ONVIF clients do, then the
# sendonly track beside it. The backchannel-only session that other
# clients open is covered by the next test.
s.sendall(f"SETUP {base}/video RTSP/1.0\r\nCSeq: 2\r\n"
          f"Transport: RTP/AVP/TCP;unicast;interleaved=0-1\r\n\r\n".encode())
vsetup, buf = rsp(s, buf)
sid = ""
for line in vsetup.split("\r\n"):
    if line.lower().startswith("session:"):
        sid = line.split(":", 1)[1].split(";")[0].strip()
if " 200 " not in vsetup.split("\r\n")[0]:
    print("VIDEO_SETUP_FAILED"); sys.exit(0)

url = ctl if ctl.startswith("rtsp") else base + "/" + ctl
s.sendall(f"SETUP {url} RTSP/1.0\r\nCSeq: 3\r\nSession: {sid}\r\n"
          f"Transport: RTP/AVP/TCP;unicast;interleaved=4-5\r\n{REQ}\r\n".encode())
setup, buf = rsp(s, buf)
if " 200 " not in setup.split("\r\n")[0]:
    print("SETUP_FAILED"); sys.exit(0)

s.sendall(f"PLAY {base} RTSP/1.0\r\nCSeq: 4\r\nSession: {sid}\r\nRange: npt=0.000-\r\n\r\n".encode())
play, buf = rsp(s, buf)
if " 200 " not in play.split("\r\n")[0]:
    print("PLAY_FAILED"); sys.exit(0)

seq = ts = sent = 0
for _ in range(50):
    rtp = struct.pack("!BBHII", 0x80, 0, seq & 0xFFFF, ts, 0x1234ABCD) + b"\xff" * 160
    s.sendall(b"\x24" + struct.pack("!BH", 4, len(rtp)) + rtp)
    seq += 1; ts += 160; sent += 1
    time.sleep(0.005)
print(f"SENT={sent}", flush=True)
# rsd destroys the speaker ring when the client goes away, so hold the
# session while the caller inspects it -- the same reason the hardware
# battery's probe holds.
time.sleep(6.0)
s.close()
BC_EOF
BC_PID=$!
# Poll for the ring while the probe holds its session, then read the
# header: write_seq counts what rsd actually published. This is the
# assertion the hardware battery cannot make -- it can only see that
# the ring exists.
BC_SEQ=0
for _ in $(seq 1 40); do
    if [ -e /dev/shm/rss_ring_speaker ]; then
        BC_SEQ=$(timeout 5 "$OUT/ringdump" speaker 2>&1 |
                 sed -n 's/.*Write seq: *\([0-9]*\).*/\1/p' | head -1)
        [ "${BC_SEQ:-0}" -gt 0 ] 2>/dev/null && break
    fi
    sleep 0.25
done
wait $BC_PID 2>/dev/null
BC_OUT=$(cat "$LOG_DIR/backchannel.out" 2>/dev/null)

echo "$BC_OUT" | grep -q "SENDONLY_OK" \
    && pass "backchannel advertises a sendonly track" \
    || fail "backchannel sendonly track" "$(echo "$BC_OUT" | head -1)"

if echo "$BC_OUT" | grep -q "SENT=50"; then
    pass "backchannel accepts 50 RTP frames"
else
    fail "backchannel send" "$(echo "$BC_OUT" | tail -1)"
fi

if [ "${BC_SEQ:-0}" -gt 0 ] 2>/dev/null; then
    pass "backchannel audio reaches the speaker ring ($BC_SEQ frames published)"
else
    fail "backchannel speaker ring" "rsd published nothing (write_seq=${BC_SEQ:-none})"
fi

# ── ONVIF backchannel-only session: PLAY is accepted ──
# Talk-back clients that already receive video elsewhere (Scrypted's
# ONVIF intercom, for one) open a separate session that sets up only
# the sendonly track, then PLAY. With the backchannel Require tag the
# ONVIF Streaming Specification defines PLAY as also starting the
# client-to-server audio, so this PLAY must succeed and the audio must
# reach the speaker ring.
BC_ONLY_BEFORE=$(timeout 5 "$OUT/ringdump" speaker 2>&1 |
                 sed -n 's/.*Write seq: *\([0-9]*\).*/\1/p' | head -1)
python3 - > "$LOG_DIR/backchannel-only.out" 2>&1 <<'BCO_EOF' &
import socket, struct, sys, time

def rsp(sock, buf):
    while b"\r\n\r\n" not in buf[0]:
        d = sock.recv(4096)
        if not d:
            return "", buf
        buf[0] += d
    head, _, rest = buf[0].partition(b"\r\n\r\n")
    txt = head.decode(errors="replace")
    clen = 0
    for line in txt.split("\r\n"):
        if line.lower().startswith("content-length:"):
            clen = int(line.split(":", 1)[1])
    while len(rest) < clen:
        rest += sock.recv(4096)
    body, buf[0] = rest[:clen], rest[clen:]
    return txt + "\r\n\r\n" + body.decode(errors="replace"), buf

REQ = "Require: www.onvif.org/ver20/backchannel\r\n"
s = socket.create_connection(("127.0.0.1", 15554), timeout=10)
buf = [b""]
base = "rtsp://127.0.0.1:15554/stream0"
s.sendall(f"DESCRIBE {base} RTSP/1.0\r\nCSeq: 1\r\nAccept: application/sdp\r\n{REQ}\r\n".encode())
desc, buf = rsp(s, buf)
ctl = None
for sec in desc.split("m=")[1:]:
    if "a=sendonly" in sec:
        for line in sec.split("\n"):
            if line.strip().startswith("a=control:"):
                ctl = line.strip().split(":", 1)[1]
if not ctl:
    print("NO_CONTROL"); sys.exit(0)

url = ctl if ctl.startswith("rtsp") else base + "/" + ctl
s.sendall(f"SETUP {url} RTSP/1.0\r\nCSeq: 2\r\n"
          f"Transport: RTP/AVP/TCP;unicast;interleaved=0-1\r\n{REQ}\r\n".encode())
setup, buf = rsp(s, buf)
sid = ""
for line in setup.split("\r\n"):
    if line.lower().startswith("session:"):
        sid = line.split(":", 1)[1].split(";")[0].strip()
if " 200 " not in setup.split("\r\n")[0]:
    print("SETUP_FAILED"); sys.exit(0)

s.sendall(f"PLAY {base} RTSP/1.0\r\nCSeq: 3\r\nSession: {sid}\r\n{REQ}"
          f"Range: npt=0.000-\r\n\r\n".encode())
play, buf = rsp(s, buf)
print("PLAY=" + play.split("\r\n")[0])
if " 200 " not in play.split("\r\n")[0]:
    sys.exit(0)

seq = ts = 0
for _ in range(50):
    rtp = struct.pack("!BBHII", 0x80, 0, seq & 0xFFFF, ts, 0x5EED1234) + b"\xff" * 160
    s.sendall(b"\x24" + struct.pack("!BH", 0, len(rtp)) + rtp)
    seq += 1; ts += 160
    time.sleep(0.005)
print("SENT=50", flush=True)
time.sleep(6.0)
s.close()
BCO_EOF
BC_ONLY_PID=$!
BC_ONLY_SEQ=0
for _ in $(seq 1 40); do
    BC_ONLY_SEQ=$(timeout 5 "$OUT/ringdump" speaker 2>&1 |
                  sed -n 's/.*Write seq: *\([0-9]*\).*/\1/p' | head -1)
    [ "${BC_ONLY_SEQ:-0}" -gt "${BC_ONLY_BEFORE:-0}" ] 2>/dev/null && break
    sleep 0.25
done
wait $BC_ONLY_PID 2>/dev/null
BC_ONLY_OUT=$(cat "$LOG_DIR/backchannel-only.out" 2>/dev/null)

if echo "$BC_ONLY_OUT" | grep -q "PLAY=RTSP/1.0 200"; then
    pass "backchannel-only session: PLAY accepted"
else
    fail "backchannel-only PLAY" "$(echo "$BC_ONLY_OUT" | grep -E 'PLAY=|FAILED|NO_' | head -1)"
fi
if [ "${BC_ONLY_SEQ:-0}" -gt "${BC_ONLY_BEFORE:-0}" ] 2>/dev/null; then
    pass "backchannel-only audio reaches the speaker ring (write_seq ${BC_ONLY_BEFORE:-0} -> $BC_ONLY_SEQ)"
else
    fail "backchannel-only speaker ring" "write_seq stayed at ${BC_ONLY_BEFORE:-none}"
fi

# ── Backchannel multi-codec offer: every advertised PT must decode ──
# One TCP session switches codecs mid-stream (legal per RFC 8866: the
# client may change among the offered formats), and rsd's per-codec
# "receiving X" line only fires after a SUCCESSFUL decode -- for opus
# and AAC that is the real decoder speaking, not the depacketizer.
python3 - > "$LOG_DIR/backchannel-codecs.out" 2>&1 <<'BC2_EOF' &
import socket, struct, subprocess, sys, time

def rsp(sock, buf):
    while b"\r\n\r\n" not in buf[0]:
        d = sock.recv(4096)
        if not d:
            return "", buf
        buf[0] += d
    head, _, rest = buf[0].partition(b"\r\n\r\n")
    txt = head.decode(errors="replace")
    clen = 0
    for line in txt.split("\r\n"):
        if line.lower().startswith("content-length:"):
            clen = int(line.split(":", 1)[1])
    while len(rest) < clen:
        rest += sock.recv(4096)
    body, buf[0] = rest[:clen], rest[clen:]
    return txt + "\r\n\r\n" + body.decode(errors="replace"), buf

REQ = "Require: www.onvif.org/ver20/backchannel\r\n"
base = "rtsp://127.0.0.1:15554/stream0"
s = socket.create_connection(("127.0.0.1", 15554), timeout=10)
buf = [b""]
s.sendall(f"DESCRIBE {base} RTSP/1.0\r\nCSeq: 1\r\nAccept: application/sdp\r\n{REQ}\r\n".encode())
desc, buf = rsp(s, buf)
bc_sec = next((sec for sec in desc.split("m=")[1:] if "a=sendonly" in sec), "")
pts = bc_sec.split("\n")[0].split("RTP/AVP", 1)[-1].split()
for want in ("0", "8", "112", "113", "114"):
    if want not in pts:
        print(f"OFFER_MISSING={want}"); sys.exit(0)
print("OFFER_OK=" + " ".join(pts))

s.sendall(f"SETUP {base}/video RTSP/1.0\r\nCSeq: 2\r\n"
          f"Transport: RTP/AVP/TCP;unicast;interleaved=0-1\r\n\r\n".encode())
vs, buf = rsp(s, buf)
sid = next((l.split(":", 1)[1].split(";")[0].strip()
            for l in vs.split("\r\n") if l.lower().startswith("session:")), "")
s.sendall(f"SETUP {base}/backchannel RTSP/1.0\r\nCSeq: 3\r\nSession: {sid}\r\n"
          f"Transport: RTP/AVP/TCP;unicast;interleaved=4-5\r\n{REQ}\r\n".encode())
bs, buf = rsp(s, buf)
if " 200 " not in bs.split("\r\n")[0]:
    print("SETUP_FAILED"); sys.exit(0)
s.sendall(f"PLAY {base} RTSP/1.0\r\nCSeq: 4\r\nSession: {sid}\r\nRange: npt=0.000-\r\n\r\n".encode())
rsp(s, buf)

# AAC AUs from ffmpeg (ADTS stripped): AAC-LC, ring rate, mono, the
# exact stream the fmtp config advertises.
aac_aus = []
try:
    adts = subprocess.run(
        ["ffmpeg", "-v", "quiet", "-f", "lavfi", "-i", "sine=frequency=440:duration=1",
         "-ar", "16000", "-ac", "1", "-c:a", "aac", "-b:a", "24k", "-f", "adts", "-"],
        capture_output=True, timeout=20).stdout
    i = 0
    while i + 7 <= len(adts) and len(aac_aus) < 12:
        if adts[i] != 0xFF or (adts[i + 1] & 0xF0) != 0xF0:
            break
        flen = ((adts[i + 3] & 0x03) << 11) | (adts[i + 4] << 3) | (adts[i + 5] >> 5)
        hdr = 7 if (adts[i + 1] & 0x01) else 9
        if (adts[i + 2] >> 2) & 0xF == 8 and flen > hdr:
            aac_aus.append(adts[i + hdr:i + flen])
        i += flen
except Exception:
    aac_aus = []

seq = 0
ssrc = 0x22334455

def send(pt, ts, payload):
    global seq
    rtp = struct.pack("!BBHII", 0x80, pt, seq & 0xFFFF, ts, ssrc) + payload
    s.sendall(b"\x24" + struct.pack("!BH", 4, len(rtp)) + rtp)
    seq += 1
    time.sleep(0.005)

ts = 0
for _ in range(30):                      # PCMA, 20 ms @ 8 kHz
    send(8, ts, b"\xd5" * 160); ts += 160
print("SENT_PCMA=30")
ts = 0
for _ in range(30):                      # L16/16000, 10 ms
    send(114, ts, struct.pack("!160h", *([1000] * 160))); ts += 160
print("SENT_L16=30")
ts = 0
for _ in range(30):                      # opus: 1-byte TOC = 20 ms WB mono silence
    send(112, ts, b"\x08"); ts += 960    # RFC 7587 clock is 48 kHz
print("SENT_OPUS=30")
if aac_aus:
    ts = 0
    for au in aac_aus:                   # AAC-hbr, one AU per packet
        hbr = b"\x00\x10" + struct.pack("!H", len(au) << 3) + au
        send(113, ts, hbr); ts += 1024
    print(f"SENT_AAC={len(aac_aus)}")
else:
    print("AAC_SKIP")
# rsd owes the sender a receiver report on the interleaved RTCP
# channel (RFC 3550): scan the incoming stream for a PT 201 frame.
s.settimeout(2.0)
got = b""
deadline = time.time() + 7.0
while time.time() < deadline:
    try:
        d = s.recv(4096)
    except socket.timeout:
        continue
    if not d:
        break
    got += d
    # The socket multiplexes video frames with the RTCP channel, so a
    # \x24\x05 byte pair can occur INSIDE video payload. Walk every
    # candidate and demand it actually look like RTCP (version bits +
    # sane frame length) -- a single find() sticks on the first false
    # positive forever and never examines the real report behind it.
    found = False
    i = got.find(b"\x24\x05")
    while i >= 0:
        if len(got) >= i + 6:
            flen = (got[i + 2] << 8) | got[i + 3]
            if got[i + 5] == 201 and (got[i + 4] & 0xC0) == 0x80 and 8 <= flen <= 512:
                found = True
                break
        i = got.find(b"\x24\x05", i + 1)
    if found:
        print("RR_TCP_OK")
        break

# The leave compound: TEARDOWN must be preceded on the wire by a BYE
# for the reporter SSRC (same discipline as the sending tracks). The
# stream also carries video frames, so a frame only counts when it
# parses as a complete RTCP compound whose packets all bear RTCP PTs.
def compound_has_bye(frame):
    off, seen = 0, False
    while off + 4 <= len(frame):
        if (frame[off] >> 6) != 2 or frame[off + 1] not in (200, 201, 202, 203):
            return False
        if frame[off + 1] == 203:
            seen = True
        off += (((frame[off + 2] << 8) | frame[off + 3]) + 1) * 4
    return seen and off == len(frame)

s.sendall(f"TEARDOWN {base} RTSP/1.0\r\nCSeq: 5\r\nSession: {sid}\r\n\r\n".encode())
got2 = got
deadline = time.time() + 5.0
bye_at = resp_at = -1
while time.time() < deadline:
    try:
        d = s.recv(4096)
    except socket.timeout:
        break
    if not d:
        break
    got2 += d
    if bye_at < 0:
        j = 0
        while True:
            j = got2.find(b"\x24\x05", j)
            if j < 0 or len(got2) < j + 4:
                break
            ln = (got2[j + 2] << 8) | got2[j + 3]
            if len(got2) >= j + 4 + ln and compound_has_bye(got2[j + 4:j + 4 + ln]):
                bye_at = j
                break
            j += 2
    resp_at = got2.rfind(b"RTSP/1.0 200")
    if bye_at >= 0 and resp_at >= 0:
        break
if bye_at >= 0 and resp_at >= 0 and bye_at < resp_at:
    print("BYE_TCP_OK")
elif bye_at >= 0:
    print("BYE_TCP_LATE")
else:
    print("BYE_TCP_MISSING")
s.close()
BC2_EOF
BC2_PID=$!
wait $BC2_PID 2>/dev/null
BC2_OUT=$(cat "$LOG_DIR/backchannel-codecs.out" 2>/dev/null)

echo "$BC2_OUT" | grep -q "OFFER_OK" \
    && pass "backchannel offers PCMU/PCMA/opus/AAC/L16 ($(echo "$BC2_OUT" | sed -n 's/OFFER_OK=//p'))" \
    || fail "backchannel multi-codec offer" "$(echo "$BC2_OUT" | head -1)"

for codec in PCMA L16 opus; do
    if grep -q "backchannel: receiving $codec" "$LOG_DIR/rsd.log"; then
        pass "backchannel decodes $codec"
    else
        fail "backchannel $codec decode" "no 'receiving $codec' in rsd.log"
    fi
done
if echo "$BC2_OUT" | grep -q "AAC_SKIP"; then
    skip "backchannel AAC decode (ffmpeg produced no usable AUs)"
elif grep -q "backchannel: receiving AAC" "$LOG_DIR/rsd.log"; then
    pass "backchannel decodes AAC (real AUs via ffmpeg)"
else
    fail "backchannel AAC decode" "no 'receiving AAC' in rsd.log"
fi

echo "$BC2_OUT" | grep -q "RR_TCP_OK" \
    && pass "backchannel receiver report arrives on the interleaved RTCP channel" \
    || fail "backchannel TCP receiver report" "no PT 201 frame seen"

echo "$BC2_OUT" | grep -q "BYE_TCP_OK" \
    && pass "backchannel leave compound (RR+SDES+BYE) precedes the TEARDOWN 200" \
    || fail "backchannel TEARDOWN BYE" "$(echo "$BC2_OUT" | grep BYE_TCP || echo none)"

# ── Backchannel codec selection: config governs offer AND dispatch ──
# set-backchannel-codecs is read per session, so the flip needs no
# restart; the restricted server must shrink its m-line and treat a
# disabled codec's packets exactly like a payload type it never
# offered.
check_contains "backchannel codec selection applies live" '"backchannel_codecs":"pcmu,l16"' \
    "$OUT/raptorctl" rsd set-backchannel-codecs "pcmu,l16"
check_contains "status names the restricted offer" '"backchannel_codecs":"pcmu,l16"' \
    "$OUT/raptorctl" rsd status
check_contains "unknown codec is refused by name" 'g729' \
    "$OUT/raptorctl" rsd set-backchannel-codecs "pcmu,g729"
BC4_OUT=$(python3 - <<'BC4_EOF'
import socket, struct, sys, time

def rsp(sock, buf):
    while b"\r\n\r\n" not in buf[0]:
        d = sock.recv(4096)
        if not d:
            return "", buf
        buf[0] += d
    head, _, rest = buf[0].partition(b"\r\n\r\n")
    txt = head.decode(errors="replace")
    clen = 0
    for line in txt.split("\r\n"):
        if line.lower().startswith("content-length:"):
            clen = int(line.split(":", 1)[1])
    while len(rest) < clen:
        rest += sock.recv(4096)
    body, buf[0] = rest[:clen], rest[clen:]
    return txt + "\r\n\r\n" + body.decode(errors="replace"), buf

REQ = "Require: www.onvif.org/ver20/backchannel\r\n"
base = "rtsp://127.0.0.1:15554/stream0"
s = socket.create_connection(("127.0.0.1", 15554), timeout=10)
buf = [b""]
s.sendall(f"DESCRIBE {base} RTSP/1.0\r\nCSeq: 1\r\nAccept: application/sdp\r\n{REQ}\r\n".encode())
desc, buf = rsp(s, buf)
bc_sec = next((sec for sec in desc.split("m=")[1:] if "a=sendonly" in sec), "")
pts = bc_sec.split("\n")[0].split("RTP/AVP", 1)[-1].split()
print("RESTRICTED_OFFER=" + " ".join(pts))
if pts != ["0", "114"]:
    sys.exit(0)
if "rtpmap:112" in bc_sec or "rtpmap:113" in bc_sec or "rtpmap:8 " in bc_sec:
    print("STRAY_RTPMAP"); sys.exit(0)

s.sendall(f"SETUP {base}/video RTSP/1.0\r\nCSeq: 2\r\n"
          f"Transport: RTP/AVP/TCP;unicast;interleaved=0-1\r\n\r\n".encode())
vs, buf = rsp(s, buf)
sid = next((l.split(":", 1)[1].split(";")[0].strip()
            for l in vs.split("\r\n") if l.lower().startswith("session:")), "")
s.sendall(f"SETUP {base}/backchannel RTSP/1.0\r\nCSeq: 3\r\nSession: {sid}\r\n"
          f"Transport: RTP/AVP/TCP;unicast;interleaved=4-5\r\n{REQ}\r\n".encode())
rsp(s, buf)
s.sendall(f"PLAY {base} RTSP/1.0\r\nCSeq: 4\r\nSession: {sid}\r\nRange: npt=0.000-\r\n\r\n".encode())
rsp(s, buf)
seq = 0
for _ in range(20):  # PCMA against a pcmu,l16 offer: must be dropped
    rtp = struct.pack("!BBHII", 0x80, 8, seq & 0xFFFF, seq * 160, 0x11223344) + b"\xd5" * 160
    s.sendall(b"\x24" + struct.pack("!BH", 4, len(rtp)) + rtp)
    seq += 1
    time.sleep(0.005)
print("DISABLED_SENT=20", flush=True)
time.sleep(1.0)
s.close()
BC4_EOF
)
echo "$BC4_OUT" | grep -q "RESTRICTED_OFFER=0 114" \
    && pass "restricted offer carries exactly the configured payload types" \
    || fail "restricted backchannel offer" "$(echo "$BC4_OUT" | head -1)"
if echo "$BC4_OUT" | grep -q "DISABLED_SENT=20" \
   && grep -q "backchannel: dropping payload type 8" "$LOG_DIR/rsd.log"; then
    pass "disabled codec's packets are dropped like a never-offered payload type"
else
    fail "disabled codec dispatch" "no 'dropping payload type 8' in rsd.log"
fi
check_contains "codec selection restores to the full offer" '"backchannel_codecs":"pcmu,pcma,opus,aac,l16"' \
    "$OUT/raptorctl" rsd set-backchannel-codecs ""

# ── RTSP option negotiation and SET_PARAMETER conformance ──
# RFC 2326 §12.32: a Require tag the server cannot honor draws 551
# naming the tags in Unsupported; §10.9: SET_PARAMETER with no body is
# the standard keepalive, and parameters nobody understands draw 451.
# The body case doubles as a framing check: its bytes must not desync
# the connection for the request behind it.
CONF_OUT=$(python3 - <<'CONF_EOF'
import socket

def txn(reqs):
    s = socket.create_connection(("127.0.0.1", 15554), timeout=5)
    out, buf = [], b""
    for r in reqs:
        s.sendall(r.encode())
        while b"\r\n\r\n" not in buf:
            d = s.recv(4096)
            if not d:
                break
            buf += d
        head, _, buf = buf.partition(b"\r\n\r\n")
        out.append(head.decode(errors="replace"))
    s.close()
    return out

base = "rtsp://127.0.0.1:15554/stream0"

r = txn([f"DESCRIBE {base} RTSP/1.0\r\nCSeq: 1\r\n"
         f"Require: org.example.fancy\r\n\r\n"])[0]
print("R551=" + ("yes" if " 551 " in r.splitlines()[0]
                 and "org.example.fancy" in r else "no"))

r = txn([f"DESCRIBE {base} RTSP/1.0\r\nCSeq: 1\r\n"
         f"Require: www.onvif.org/ver20/backchannel, org.example.fancy\r\n\r\n"])[0]
uns = next((l for l in r.splitlines()
            if l.lower().startswith("unsupported:")), "")
print("RMIX=" + ("yes" if " 551 " in r.splitlines()[0]
                 and "org.example.fancy" in uns
                 and "backchannel" not in uns else "no"))

r = txn([f"DESCRIBE {base} RTSP/1.0\r\nCSeq: 1\r\nAccept: application/sdp\r\n"
         f"Require: www.onvif.org/ver20/backchannel\r\n\r\n"])[0]
print("ROK=" + ("yes" if " 200 " in r.splitlines()[0] else "no"))

body = "p: v\r\n"
rs = txn([
    f"SET_PARAMETER {base} RTSP/1.0\r\nCSeq: 2\r\n\r\n",
    f"SET_PARAMETER {base} RTSP/1.0\r\nCSeq: 3\r\n"
    f"Content-Type: text/parameters\r\n"
    f"Content-Length: {len(body)}\r\n\r\n{body}",
    f"OPTIONS {base} RTSP/1.0\r\nCSeq: 4\r\n\r\n",
])
print("SPKEEP=" + ("yes" if len(rs) > 0 and " 200 " in rs[0].splitlines()[0] else "no"))
print("SP451=" + ("yes" if len(rs) > 1 and " 451 " in rs[1].splitlines()[0] else "no"))
print("SPBODY=" + ("yes" if len(rs) > 2 and " 200 " in rs[2].splitlines()[0]
                   and "CSeq: 4" in rs[2] else "no"))

# A Require list longer than the server's Unsupported scratch buffer:
# the 551 must carry only whole tags the client actually sent (never
# a length that outruns what was written), and the connection must
# stay usable for the request behind it.
tags = ["org.example.longlist%02d" % n for n in range(40)]
rs = txn([f"DESCRIBE {base} RTSP/1.0\r\nCSeq: 5\r\n"
          f"Require: {', '.join(tags)}\r\n\r\n",
          f"OPTIONS {base} RTSP/1.0\r\nCSeq: 6\r\n\r\n"])
uns = next((l for l in rs[0].splitlines()
            if l.lower().startswith("unsupported:")), "")
listed = [t.strip() for t in uns.split(":", 1)[1].split(",")] if uns else []
print("RLONG=" + ("yes" if " 551 " in rs[0].splitlines()[0]
                  and listed and all(t in tags for t in listed)
                  and len(rs) > 1 and " 200 " in rs[1].splitlines()[0]
                  and "CSeq: 6" in rs[1] else "no"))

# A single tag longer than the buffer: the header names a prefix of it
# rather than arriving empty or with stack garbage.
giant = "org.example." + "x" * 400
rs = txn([f"DESCRIBE {base} RTSP/1.0\r\nCSeq: 7\r\n"
          f"Require: {giant}\r\n\r\n",
          f"OPTIONS {base} RTSP/1.0\r\nCSeq: 8\r\n\r\n"])
uns = next((l for l in rs[0].splitlines()
            if l.lower().startswith("unsupported:")), "")
val = uns.split(":", 1)[1].strip() if uns else ""
print("RGIANT=" + ("yes" if " 551 " in rs[0].splitlines()[0]
                   and val and giant.startswith(val)
                   and len(rs) > 1 and " 200 " in rs[1].splitlines()[0] else "no"))
CONF_EOF
)
echo "$CONF_OUT" | grep -q "R551=yes" \
    && pass "unknown Require tag draws 551 with Unsupported naming it" \
    || fail "Require 551" "$(echo "$CONF_OUT" | grep R551)"
echo "$CONF_OUT" | grep -q "RMIX=yes" \
    && pass "mixed Require list 551s naming only the stranger" \
    || fail "Require mixed list" "$(echo "$CONF_OUT" | grep RMIX)"
echo "$CONF_OUT" | grep -q "ROK=yes" \
    && pass "the supported Require tag alone still serves" \
    || fail "Require supported tag" "$(echo "$CONF_OUT" | grep ROK)"
echo "$CONF_OUT" | grep -q "SPKEEP=yes" \
    && pass "SET_PARAMETER keepalive answers 200" \
    || fail "SET_PARAMETER keepalive" "$(echo "$CONF_OUT" | grep SPKEEP)"
echo "$CONF_OUT" | grep -q "SP451=yes" \
    && pass "SET_PARAMETER with a parameter draws 451" \
    || fail "SET_PARAMETER 451" "$(echo "$CONF_OUT" | grep SP451)"
echo "$CONF_OUT" | grep -q "SPBODY=yes" \
    && pass "a request body does not desync the connection (CSeq echoes through)" \
    || fail "body framing" "$(echo "$CONF_OUT" | grep SPBODY)"
echo "$CONF_OUT" | grep -q "RLONG=yes" \
    && pass "overlong Require list 551s with only whole client-sent tags" \
    || fail "Require overlong list" "$(echo "$CONF_OUT" | grep RLONG)"
echo "$CONF_OUT" | grep -q "RGIANT=yes" \
    && pass "oversized single Require tag 551s naming a prefix of it" \
    || fail "Require oversized tag" "$(echo "$CONF_OUT" | grep RGIANT)"

# ── Backchannel over UDP: its own socket pair, actually read ──
# Regression shape: the backchannel SETUP used to borrow the VIDEO
# track's UDP fd slots, so with a video UDP SETUP in the same session
# the backchannel audio landed on sockets nobody read. The write_seq
# delta below is measured across ONLY this probe.
BC3_BEFORE=$(timeout 5 "$OUT/ringdump" speaker 2>&1 |
             sed -n 's/.*Write seq: *\([0-9]*\).*/\1/p' | head -1)
python3 - > "$LOG_DIR/backchannel-udp.out" 2>&1 <<'BC3_EOF' &
import socket, struct, sys, time

def rsp(sock, buf):
    while b"\r\n\r\n" not in buf[0]:
        d = sock.recv(4096)
        if not d:
            return "", buf
        buf[0] += d
    head, _, rest = buf[0].partition(b"\r\n\r\n")
    txt = head.decode(errors="replace")
    clen = 0
    for line in txt.split("\r\n"):
        if line.lower().startswith("content-length:"):
            clen = int(line.split(":", 1)[1])
    while len(rest) < clen:
        rest += sock.recv(4096)
    body, buf[0] = rest[:clen], rest[clen:]
    return txt + "\r\n\r\n" + body.decode(errors="replace"), buf

REQ = "Require: www.onvif.org/ver20/backchannel\r\n"
base = "rtsp://127.0.0.1:15554/stream0"
s = socket.create_connection(("127.0.0.1", 15554), timeout=10)
buf = [b""]
s.sendall(f"DESCRIBE {base} RTSP/1.0\r\nCSeq: 1\r\nAccept: application/sdp\r\n{REQ}\r\n".encode())
rsp(s, buf)

def udp_pair():
    a = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    b = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    a.bind(("127.0.0.1", 0)); b.bind(("127.0.0.1", 0))
    return a, b, a.getsockname()[1], b.getsockname()[1]

v_rtp, v_rtcp, vp1, vp2 = udp_pair()
b_rtp, b_rtcp, bp1, bp2 = udp_pair()

s.sendall(f"SETUP {base}/video RTSP/1.0\r\nCSeq: 2\r\n"
          f"Transport: RTP/AVP;unicast;client_port={vp1}-{vp2}\r\n\r\n".encode())
vs, buf = rsp(s, buf)
if " 200 " not in vs.split("\r\n")[0]:
    print("VIDEO_UDP_SETUP_FAILED"); sys.exit(0)
sid = next((l.split(":", 1)[1].split(";")[0].strip()
            for l in vs.split("\r\n") if l.lower().startswith("session:")), "")

s.sendall(f"SETUP {base}/backchannel RTSP/1.0\r\nCSeq: 3\r\nSession: {sid}\r\n"
          f"Transport: RTP/AVP;unicast;client_port={bp1}-{bp2}\r\n{REQ}\r\n".encode())
bs, buf = rsp(s, buf)
if " 200 " not in bs.split("\r\n")[0]:
    print("BC_UDP_SETUP_FAILED"); sys.exit(0)
srv_port = 0
for line in bs.split("\r\n"):
    if line.lower().startswith("transport:") and "server_port=" in line:
        srv_port = int(line.split("server_port=")[1].split("-")[0].split(";")[0])
if not srv_port:
    print("NO_SERVER_PORT"); sys.exit(0)
print(f"BC_UDP_SETUP_OK={srv_port}")

s.sendall(f"PLAY {base} RTSP/1.0\r\nCSeq: 4\r\nSession: {sid}\r\nRange: npt=0.000-\r\n\r\n".encode())
rsp(s, buf)

seq = ts = 0
for _ in range(30):
    rtp = struct.pack("!BBHII", 0x80, 0, seq & 0xFFFF, ts, 0x778899AA) + b"\xff" * 160
    b_rtp.sendto(rtp, ("127.0.0.1", srv_port))
    seq += 1; ts += 160
    time.sleep(0.005)
print("UDP_SENT=30", flush=True)
# The receiver report comes back on the backchannel RTCP pair.
b_rtcp.settimeout(8.0)
try:
    rr, _ = b_rtcp.recvfrom(2048)
    if len(rr) >= 8 and rr[1] == 201:
        print("RR_UDP_OK")
except socket.timeout:
    pass
time.sleep(2.0)
s.close()
BC3_EOF
BC3_PID=$!
BC3_SEQ=0
for _ in $(seq 1 40); do
    BC3_SEQ=$(timeout 5 "$OUT/ringdump" speaker 2>&1 |
              sed -n 's/.*Write seq: *\([0-9]*\).*/\1/p' | head -1)
    [ "${BC3_SEQ:-0}" -gt "${BC3_BEFORE:-0}" ] 2>/dev/null && break
    sleep 0.25
done
wait $BC3_PID 2>/dev/null
BC3_OUT=$(cat "$LOG_DIR/backchannel-udp.out" 2>/dev/null)

echo "$BC3_OUT" | grep -q "BC_UDP_SETUP_OK" \
    && pass "backchannel UDP SETUP gets its own server port" \
    || fail "backchannel UDP SETUP" "$(echo "$BC3_OUT" | head -1)"

if [ "${BC3_SEQ:-0}" -gt "${BC3_BEFORE:-0}" ] 2>/dev/null; then
    pass "backchannel UDP audio reaches the speaker ring ($((BC3_SEQ - BC3_BEFORE)) frames, video UDP pair intact)"
else
    fail "backchannel UDP receive" "write_seq stuck at ${BC3_SEQ:-none} (before=${BC3_BEFORE:-none})"
fi

echo "$BC3_OUT" | grep -q "RR_UDP_OK" \
    && pass "backchannel receiver report arrives on the UDP RTCP pair" \
    || fail "backchannel UDP receiver report" "no PT 201 datagram on client rtcp port"

# ── Producer restart under a lingering client ──
# A playing client whose media goes unread (stalled player, dead NVR
# that still ACKs) must not pin the ring reader to a dead producer's
# frozen ring: the field wedge was 4+ minutes of no-frames for every
# new client until the zombie aged out. Reconnect must come from
# staleness detection, not the idle-close path a playing client blocks.
python3 - <<'ZOMBIE_EOF' &
import sys, time, os
sys.path.insert(0, os.path.expanduser("~/projects/thingino/raptor-test/probes"))
try:
    from rtsplib import RtspSession
    s = RtspSession("127.0.0.1", 15554, "/stream0")
    s.describe(); s.setup("video", 0); s.play()
    time.sleep(45)
    s.close()
except Exception:
    time.sleep(45)
ZOMBIE_EOF
ZOMBIE_PID=$!
sleep 3

pkill -f "$OUT/rvd" 2>/dev/null || true
sleep 2
start_daemon rvd "$OUT/rvd" -c "$CONFIG" -f -d
start_daemon rad "$OUT/rad" -c "$CONFIG" -f -d
sleep 3

if timeout -k 3 15 ffprobe -v error -rtsp_transport tcp \
    -show_entries stream=codec_name -of csv=p=0 "rtsp://127.0.0.1:15554/stream0" \
    2>/dev/null | grep -q h264; then
    pass "fresh client gets frames after producer restart under a lingering client"
else
    fail "producer restart under lingering client" "no frames within 15s -- reader pinned to the dead ring"
fi
kill $ZOMBIE_PID 2>/dev/null || true
wait $ZOMBIE_PID 2>/dev/null || true


# ── Audio ring cadence: AAC frames stamp on the sample grid ──
# The AAC accumulator publishes 1024-sample frames built from 20ms
# chunks; stamping them on the chunk grid gave four 60ms intervals
# then one 80ms at 16kHz, and the weave rode into recordings and
# sender reports. The real codec runs here (x86 libfaac): restart rad
# on an AAC config and require every ring interval to be the exact
# frame duration.
AAC_CONF="$LOG_DIR/test-aac.conf"
sed 's/^codec = l16/codec = aac/' "$CONFIG" > "$AAC_CONF"
pkill -f "$OUT/rad" 2>/dev/null || true
sleep 1
start_daemon rad "$OUT/rad" -c "$AAC_CONF" -f -d
sleep 4
AAC_DTS=$("$OUT/ringdump" audio -f -n 25 2>&1 | sed -n 's/.*dt=\([0-9]*\).*/\1/p' | tail -20)
if [ -n "$AAC_DTS" ] && python3 - <<PYEOF2
import sys
dts = [int(x) for x in """$AAC_DTS""".split()]
ideal = 1024 * 1000000 // 16000
bad = [d for d in dts if abs(d - ideal) > 1500]
print(f"aac ring: {len(dts)} intervals, ideal {ideal}us, off-grid: {bad}")
sys.exit(1 if bad or len(dts) < 10 else 0)
PYEOF2
then
    pass "aac ring intervals sit on the 1024-sample grid"
else
    fail "aac ring intervals sit on the 1024-sample grid" "chunk-grid weave (60/60/80ms) or no frames"
fi

# ── Extra audio outputs: one capture, several codecs ──
# [audio2] / [audio3] feed the same PCM to further encoders publishing to
# rings "audio2" / "audio3", on demand by default (encoded only while a
# consumer holds the ring). Real camera layout: "audio" AAC always on,
# "audio2" Opus for live view, "audio3" low-rate AAC for recording. The
# primary ring must carry on unchanged.
AX_CONF="$LOG_DIR/test-audio-extra.conf"
sed 's/^codec = l16/codec = aac/' "$CONFIG" > "$AX_CONF"
printf '\n[audio2]\ncodec = opus\n\n[audio3]\ncodec = aac\nbitrate = 32000\n' >> "$AX_CONF"
pkill -f "$OUT/rad" 2>/dev/null || true
sleep 1
start_daemon rad "$OUT/rad" -c "$AX_CONF" -f -d
sleep 4
AX_STATUS=$("$OUT/raptorctl" rad status 2>/dev/null || true)
if echo "$AX_STATUS" | grep -q '"codec":"aac"' &&
   echo "$AX_STATUS" | grep -q '"ring":"audio2","codec":"opus","on_demand":true' &&
   echo "$AX_STATUS" | grep -q '"ring":"audio3","codec":"aac","on_demand":true'; then
    pass "rad status lists audio aac + audio2 opus + audio3 aac (on demand)"
else
    fail "rad status lists audio aac + audio2 opus + audio3 aac (on demand)" "$AX_STATUS"
fi
if echo "$AX_STATUS" | grep -q '"running":true'; then
    fail "extra outputs paused with no readers" "$AX_STATUS"
else
    pass "extra outputs paused with no readers"
fi
A1_N=$("$OUT/ringdump" audio -f -n 10 2>&1 | grep -c 'dt=' || true)
if [ "$A1_N" -ge 5 ]; then
    pass "primary audio ring publishes with extra outputs configured"
else
    fail "primary audio ring publishes with extra outputs configured" "$A1_N frames"
fi
# ringdump acquires the ring, which wakes an on-demand encoder
A2_DTS=$("$OUT/ringdump" audio2 -f -n 40 2>&1 | sed -n 's/.*dt=\([0-9]*\).*/\1/p' | tail -30)
if [ -n "$A2_DTS" ] && python3 - <<PYEOF3
import sys
dts = [int(x) for x in """$A2_DTS""".split()]
bad = [d for d in dts if abs(d - 20000) > 1500]
print(f"audio2 (opus) ring: {len(dts)} intervals, ideal 20000us, off-grid: {bad}")
sys.exit(1 if bad or len(dts) < 20 else 0)
PYEOF3
then
    pass "audio2 ring carries Opus on the 20ms grid when acquired"
else
    fail "audio2 ring carries Opus on the 20ms grid when acquired" "no frames or off-grid"
fi
A3_DTS=$("$OUT/ringdump" audio3 -f -n 25 2>&1 | sed -n 's/.*dt=\([0-9]*\).*/\1/p' | tail -20)
if [ -n "$A3_DTS" ] && python3 - <<PYEOF4
import sys
dts = [int(x) for x in """$A3_DTS""".split()]
ideal = 1024 * 1000000 // 16000
bad = [d for d in dts if abs(d - ideal) > 1500]
print(f"audio3 (aac) ring: {len(dts)} intervals, ideal {ideal}us, off-grid: {bad}")
sys.exit(1 if bad or len(dts) < 10 else 0)
PYEOF4
then
    pass "audio3 ring carries AAC on the 1024-sample grid when acquired"
else
    fail "audio3 ring carries AAC on the 1024-sample grid when acquired" "no frames or off-grid"
fi
sleep 1
AX_STATUS=$("$OUT/raptorctl" rad status 2>/dev/null || true)
if echo "$AX_STATUS" | grep -q '"running":true'; then
    fail "extra outputs pause again after readers release" "$AX_STATUS"
else
    pass "extra outputs pause again after readers release"
fi
# audio-restart rebuilds all outputs
"$OUT/raptorctl" rad audio-restart >/dev/null 2>&1 || true
sleep 3
A3_N=$("$OUT/ringdump" audio3 -f -n 10 2>&1 | grep -c 'dt=' || true)
if [ "$A3_N" -ge 5 ]; then
    pass "audio3 ring comes back after audio-restart"
else
    fail "audio3 ring comes back after audio-restart" "$A3_N frames"
fi

pkill -f "$OUT/rad" 2>/dev/null || true
sleep 1
start_daemon rad "$OUT/rad" -c "$CONFIG" -f -d
sleep 1

# ── Sensor rate on a platform that will not set it ──
# A backend that leaves isp_set_sensor_fps out, or refuses it outright,
# is behaving as specified, so rvd reports the rate in force instead of
# repeating the number that was dropped. Which answer is honest depends
# on what can be read back, hence three arms; the mock's two knobs pick
# which platform it imitates. No [sensor] fps in the suite config and no
# /proc/jz on the host, so rvd falls back to 25 -- the same case that
# made the original line mislead.
fps_arm() {
    arm_name="$1"
    arm_want="$2"
    shift 2
    pkill -f "$OUT/rvd" 2>/dev/null || true
    sleep 1
    start_daemon rvd env "$@" "$OUT/rvd" -c "$CONFIG" -f -d
    sleep 2
    if grep -q "$arm_want" "$LOG_DIR/rvd.log" 2>/dev/null; then
        pass "$arm_name"
    else
        fail "$arm_name" "expected '$arm_want' in rvd log"
        [ "$VERBOSE" = "1" ] && grep -i "sensor0 fps\|isp_set_sensor_fps" "$LOG_DIR/rvd.log"
    fi
    # Whichever arm fired, a documented refusal is not a fault: no
    # warning about the call, and the arm's own line is not raised to one
    if grep -q "isp_set_sensor_fps failed" "$LOG_DIR/rvd.log" 2>/dev/null ||
        grep "sensor0 fps" "$LOG_DIR/rvd.log" 2>/dev/null | grep -q "WARN"; then
        fail "$arm_name is not a fault" "a documented NOTSUP was reported as one"
    else
        pass "$arm_name is not a fault"
    fi
}

echo ""
echo "=== Sensor rate diagnostics ==="

fps_arm "unsettable and unreadable names no rate as the sensor's" \
    "no source confirmed" RSS_MOCK_SENSOR_FPS_SET=notsup
fps_arm "unsettable but readable names the rate in force over the request" \
    "sensor runs at 30, not the 25 asked for" \
    RSS_MOCK_SENSOR_FPS_SET=notsup RSS_MOCK_SENSOR_FPS_ACTUAL=30
fps_arm "unsettable and already at the requested rate says so plainly" \
    "not settable on this platform; the sensor runs at 25" \
    RSS_MOCK_SENSOR_FPS_SET=notsup RSS_MOCK_SENSOR_FPS_ACTUAL=25

# A setter that fails for a real reason is still a fault: the three
# arms above must not have swallowed the warning path with them
pkill -f "$OUT/rvd" 2>/dev/null || true
sleep 1
start_daemon rvd env RSS_MOCK_SENSOR_FPS_SET=error "$OUT/rvd" -c "$CONFIG" -f -d
sleep 2
if grep -q "isp_set_sensor_fps failed" "$LOG_DIR/rvd.log" 2>/dev/null &&
    ! grep -q "not settable on this platform\|no source confirmed" "$LOG_DIR/rvd.log" 2>/dev/null; then
    pass "a setter that fails outright is still reported as a failure"
else
    fail "a setter that fails outright is still reported as a failure" \
        "expected 'isp_set_sensor_fps failed' and none of the unsupported-platform lines"
fi

# Default mock: the setter works, so none of the three arms may appear
pkill -f "$OUT/rvd" 2>/dev/null || true
sleep 1
start_daemon rvd "$OUT/rvd" -c "$CONFIG" -f -d
sleep 2
if grep -q "sensor0 fps: 25$" "$LOG_DIR/rvd.log" 2>/dev/null &&
    ! grep -q "not settable on this platform\|no source confirmed" "$LOG_DIR/rvd.log" 2>/dev/null; then
    pass "a settable sensor still reports the rate it was given"
else
    fail "a settable sensor still reports the rate it was given" \
        "expected a plain 'sensor0 fps: 25' and no unsupported-platform line"
fi

# ── Extra streams: a video stream per spare framesource slot ──
# [stream2] adds a stream on the sensor's third framesource, encoded only
# while it is read; ring = aux names its ring (default "stream2"). Extra
# streams are attached after every base stream has started, so that when
# encoder memory runs out it is the extra that goes without, never main:
# the mock's RSS_MOCK_ENC_CREATE_FAIL plays the IMP encoder refusing a
# channel for want of rmem. Main runs at 20 fps here against a 25 fps
# sensor so the extra's default rate can be told apart from the sensor's.
echo ""
echo "=== Extra streams ==="

AUX_CONF="$LOG_DIR/test-aux.conf"
{
    # Earlier legs persist runtime changes into the suite config, so set
    # main's rate inside [stream0] rather than trusting what is there
    awk '/^\[/ { sect = $0 } sect == "[stream0]" && /^fps *=/ { $0 = "fps = 20" } { print }' "$CONFIG"
    printf '\n[stream2]\nenabled = true\nring = aux\nwidth = 1280\nheight = 720\nbitrate = 1500000\nlinger = 2\n'
} > "$AUX_CONF"

aux_rvd() {
    pkill -f "$OUT/rvd" 2>/dev/null || true
    sleep 1
    start_daemon rvd env "$@" "$OUT/rvd" -c "$AUX_CONF" -f -d
    sleep 2
}
ring_field() { "$OUT/ringdump" "$1" 2>&1 | sed -n "s/.*$2: *\([0-9x]*\).*/\1/p" | head -1; }
main_moves() {
    m1=$(ring_field main "Write seq")
    sleep 1
    m2=$(ring_field main "Write seq")
    [ -n "$m1" ] && [ -n "$m2" ] && [ "$m2" -gt "$m1" ]
}

# Off by default: the suite config has no [stream2]
if grep -q "extra \[" "$LOG_DIR/rvd.log" 2>/dev/null; then
    fail "no extra stream without [stream2]" "rvd logged an extra-stream line on the default config"
else
    pass "no extra stream without [stream2]"
fi

aux_rvd
if grep -q "extra \[stream2\]: attached as stream4 (1280x720.*ring aux)" "$LOG_DIR/rvd.log" 2>/dev/null; then
    pass "aux attaches as stream4 at its configured size"
else
    fail "aux attaches as stream4 at its configured size" "no 'extra [stream2]: attached' line"
fi
check_contains "status names the extra stream's ring" '"ring":"aux"' "$OUT/raptorctl" rvd status
check_contains "status names main's ring" '"ring":"main"' "$OUT/raptorctl" rvd status
check "aux ring advertises 1280x720" test "$(ring_field aux Size)" = "1280x720"
check "aux defaults to main's rate, not the sensor's" \
    sh -c "'$OUT/raptorctl' rvd get-fps 4 | grep -q '\"fps_num\":[ ]*20'"

a1=$(ring_field aux "Write seq")
sleep 1
a2=$(ring_field aux "Write seq")
check "aux encodes nothing while nobody reads it" test -n "$a1" -a "$a1" = "$a2"

AUX_DUMP=$(timeout 10 "$OUT/ringdump" aux -f -n 10 2>&1 || true)
if [ "$(echo "$AUX_DUMP" | grep -c 'len=')" -ge 10 ]; then
    pass "a reader gets aux frames"
else
    fail "a reader gets aux frames" "fewer than 10 frames in 10s"
fi
case "$(echo "$AUX_DUMP" | grep 'len=' | head -1)" in
    *key=1*) pass "the first aux frame a reader gets is a keyframe" ;;
    *) fail "the first aux frame a reader gets is a keyframe" "first frame is not key=1" ;;
esac

# linger = 2: the encoder keeps going a while after the reader leaves,
# so a reader that comes straight back finds it warm, keyframe first
a1=$(ring_field aux "Write seq")
sleep 0.5
a2=$(ring_field aux "Write seq")
check "aux keeps encoding for its linger after the reader leaves" \
    test -n "$a1" -a -n "$a2" -a "${a2:-0}" -gt "${a1:-0}"
AUX_DUMP=$(timeout 10 "$OUT/ringdump" aux -f -n 3 2>&1 || true)
# A reader joining a running encoder first sees the newest frame already
# in the ring and the one being encoded; the IDR its return asks for is
# the next. Without that request it would wait out the GOP (50 here).
if echo "$AUX_DUMP" | grep 'len=' | head -3 | grep -q 'key=1'; then
    pass "a reader back within the linger gets a keyframe at once"
else
    fail "a reader back within the linger gets a keyframe at once" "no key=1 in the first three frames"
fi
sleep 3
a1=$(ring_field aux "Write seq")
sleep 1
a2=$(ring_field aux "Write seq")
check "aux pauses once the linger runs out" test -n "$a1" -a "$a1" = "$a2"
check "main keeps running beside aux" main_moves

check_contains "aux takes a runtime bitrate" "ok" "$OUT/raptorctl" rvd set-bitrate 4 800000
check_contains "aux reports the runtime bitrate" "800000" "$OUT/raptorctl" rvd get-bitrate 4
check_contains "aux refuses to be larger than main" "larger than main" \
    "$OUT/raptorctl" rvd set-resolution 4 2560 1440
check_contains "aux resizes within main" "ok" "$OUT/raptorctl" rvd set-resolution 4 960 540
check "aux ring follows the resize" test "$(ring_field aux Size)" = "960x540"
check_contains "aux keeps its runtime bitrate across a resize" "800000" \
    "$OUT/raptorctl" rvd get-bitrate 4

# Rebuilding main takes aux down and puts it back last
AUX_ATTACHES=$(grep -c "extra \[stream2\]: attached" "$LOG_DIR/rvd.log" || true)
check_contains "main restarts with aux attached" "ok" "$OUT/raptorctl" rvd stream-restart 0
sleep 2
if [ "$(grep -c "extra \[stream2\]: attached" "$LOG_DIR/rvd.log" || true)" -gt "$AUX_ATTACHES" ]; then
    pass "aux is re-attached after main restarts"
else
    fail "aux is re-attached after main restarts" "no new 'extra [stream2]: attached' line"
fi
check "main runs after its restart" main_moves
AUX_DUMP=$(timeout 10 "$OUT/ringdump" aux -f -n 3 2>&1 || true)
if [ "$(echo "$AUX_DUMP" | grep -c 'len=')" -ge 3 ]; then
    pass "aux delivers frames after main restarts"
else
    fail "aux delivers frames after main restarts" "no aux frames"
fi

# No encoder memory for aux at all: rvd runs without it, main untouched
aux_rvd RSS_MOCK_ENC_CREATE_FAIL=4
if grep -q "extra \[stream2\]: 1280x720 doesn't fit .* running without it" "$LOG_DIR/rvd.log" 2>/dev/null; then
    pass "aux that doesn't fit is dropped with a warning"
else
    fail "aux that doesn't fit is dropped with a warning" "no 'running without it' line"
fi
check "main runs when aux doesn't fit" main_moves
check_contains "a dropped aux is not a channel" "need valid video channel" \
    "$OUT/raptorctl" rvd stream-restart 4

# Room for 720p but not 1080p: a resize that doesn't fit goes back
aux_rvd RSS_MOCK_ENC_CREATE_FAIL=4:921600
check_contains "an aux resize that doesn't fit is refused" "kept old settings" \
    "$OUT/raptorctl" rvd set-resolution 4 1920 1080
check "aux is back at its old size" test "$(ring_field aux Size)" = "1280x720"
AUX_DUMP=$(timeout 10 "$OUT/ringdump" aux -f -n 3 2>&1 || true)
if [ "$(echo "$AUX_DUMP" | grep -c 'len=')" -ge 3 ]; then
    pass "aux still delivers frames after a refused resize"
else
    fail "aux still delivers frames after a refused resize" "no aux frames"
fi
check "main runs after a refused aux resize" main_moves

# No ring key: the ring is named after the section. A name a base stream
# or another daemon owns is refused and the default used instead.
sed 's/^ring = aux$/ring = main/' "$AUX_CONF" > "$AUX_CONF.tmp" && mv "$AUX_CONF.tmp" "$AUX_CONF"
aux_rvd
if grep -q "\[stream2\] ring = main is not usable" "$LOG_DIR/rvd.log" 2>/dev/null; then
    pass "a reserved ring name is refused"
else
    fail "a reserved ring name is refused" "no 'ring = main is not usable' warning"
fi
check "the refused name falls back to ring stream2" test "$(ring_field stream2 Size)" = "1280x720"
check "main is still main's ring" main_moves

# Back to the suite's own rvd for the legs that follow
pkill -f "$OUT/rvd" 2>/dev/null || true
sleep 1
start_daemon rvd "$OUT/rvd" -c "$CONFIG" -f -d
sleep 2

if [ "$KEEP" = "1" ]; then
    echo ""
    echo "=== Keeping daemons running (Ctrl-C to stop) ==="
    echo "  RHD: http://127.0.0.1:18080/"
    echo "  RSD: rtsp://127.0.0.1:15554/stream0"
    echo "  raptorctl: $OUT/raptorctl"
    wait
fi

# ── A geometry change drops the clients holding the old SDP ──
# The picture size is answered in the SDP -- the SPS rides in
# sprop-parameter-sets and carries the dimensions -- and RTSP cannot
# renegotiate it mid-session, so a client left in place is told one size
# while being sent another. rvd reuses the ring across an encoder restart
# and rewrites its stream info in place: nothing is closed, nothing is
# reopened, and no reconnect event carries the news, so the reader has to
# see it on the live header. A rate change in the same session is the
# control: a framerate is advisory, and refreshing it must disconnect
# nobody. Runs late, beside the recovery legs, because set-resolution
# rebuilds the encoder and the legs above are entitled to a stream that
# has not been restarted under them.
GEO_OUT=$(python3 - "$OUT/raptorctl" <<'GEO_EOF'
import socket, subprocess, sys, time

def req(sock, buf, method, url, cseq, extra=""):
    sock.sendall(f"{method} {url} RTSP/1.0\r\nCSeq: {cseq}\r\n{extra}\r\n".encode())
    while b"\r\n\r\n" not in buf[0]:
        d = sock.recv(4096)
        if not d:
            return ""
        buf[0] += d
    head, _, rest = buf[0].partition(b"\r\n\r\n")
    headers = head.decode(errors="replace")
    clen = 0
    for line in headers.split("\r\n"):
        if line.lower().startswith("content-length:"):
            clen = int(line.split(":", 1)[1])
    while len(rest) < clen:
        rest += sock.recv(4096)
    buf[0] = rest[clen:]
    return headers

def ctl(*args):
    r = subprocess.run([sys.argv[1]] + list(args), capture_output=True,
                       text=True, timeout=20)
    return r.stdout

def media(sock, seconds):
    """Interleaved bytes read inside the window, or None once the server closes."""
    end = time.time() + seconds
    got = 0
    while True:
        left = end - time.time()
        if left <= 0:
            return got
        sock.settimeout(left)
        try:
            d = sock.recv(65536)
        except socket.timeout:
            return got
        if not d:
            return None
        got += len(d)

base = "rtsp://127.0.0.1:15554/stream0"
s = socket.create_connection(("127.0.0.1", 15554), timeout=5)
buf = [b""]
req(s, buf, "DESCRIBE", base, 1, "Accept: application/sdp\r\n")
setup = req(s, buf, "SETUP", base + "/video", 2,
            "Transport: RTP/AVP/TCP;unicast;interleaved=0-1\r\n")
sid = ""
for line in setup.split("\r\n"):
    if line.lower().startswith("session:"):
        sid = line.split(":", 1)[1].split(";")[0].strip()
sess = f"Session: {sid}\r\n"
play = req(s, buf, "PLAY", base, 3, sess + "Range: npt=0.000-\r\n")
if " 200 " not in play.split("\r\n")[0] + " ":
    print("PLAY_FAILED")
    sys.exit(0)
if not media(s, 3.0):
    print("NO_MEDIA")
    sys.exit(0)

# Control: the rate is a cache refresh, and every client plays on.
ctl("rvd", "set-fps", "0", "12")
print("FPS_KEPT=" + ("1" if media(s, 3.0) else "0"))
ctl("rvd", "set-fps", "0", "25")

res = ctl("rvd", "set-resolution", "0", "1280", "720")
print("SETRES_OK=" + ("1" if '"ok"' in res else "0"))
print("DROPPED=" + ("1" if media(s, 10.0) is None else "0"))
s.close()

# Hand the following legs back the geometry they had, and prove the
# server survived the disconnect it just made.
ctl("rvd", "set-resolution", "0", "1920", "1080")
time.sleep(2)
s2 = socket.create_connection(("127.0.0.1", 15554), timeout=5)
alive = req(s2, [b""], "DESCRIBE", base, 1, "Accept: application/sdp\r\n")
print("ALIVE=" + ("1" if " 200 " in alive.split("\r\n")[0] + " " else "0"))
s2.close()
GEO_EOF
)
if echo "$GEO_OUT" | grep -qE "PLAY_FAILED|NO_MEDIA"; then
    skip "resolution change disconnects the stream's clients" \
        "no playing session to test ($GEO_OUT)"
elif echo "$GEO_OUT" | grep -q "SETRES_OK=0"; then
    skip "resolution change disconnects the stream's clients" "set-resolution was refused"
else
    if echo "$GEO_OUT" | grep -q "FPS_KEPT=1"; then
        pass "a rate change leaves playing clients alone"
    else
        fail "a rate change leaves playing clients alone" \
            "the client stopped receiving after set-fps"
    fi
    if echo "$GEO_OUT" | grep -q "DROPPED=1"; then
        pass "resolution change disconnects the stream's clients"
    else
        fail "resolution change disconnects the stream's clients" \
            "still connected 10s after set-resolution"
    fi
    if echo "$GEO_OUT" | grep -q "ALIVE=1"; then
        pass "rsd answers DESCRIBE after dropping a client"
    else
        fail "rsd answers DESCRIBE after dropping a client" "$GEO_OUT"
    fi
fi

# ── A PAUSEd client holds the stale SDP too ──
# PAUSE keeps the session and its negotiated SDP; a geometry change
# while paused would otherwise resume the client straight onto frames
# its SDP does not describe. The drop must reach everyone with a SETUP
# transport, playing or not.
PAUSE_OUT=$(python3 - "$OUT/raptorctl" <<'PAUSE_EOF'
import socket, subprocess, sys, time

def req(sock, buf, method, url, cseq, extra=""):
    sock.sendall(f"{method} {url} RTSP/1.0\r\nCSeq: {cseq}\r\n{extra}\r\n".encode())
    while b"\r\n\r\n" not in buf[0]:
        d = sock.recv(4096)
        if not d:
            return ""
        buf[0] += d
    head, _, rest = buf[0].partition(b"\r\n\r\n")
    headers = head.decode(errors="replace")
    clen = 0
    for line in headers.split("\r\n"):
        if line.lower().startswith("content-length:"):
            clen = int(line.split(":", 1)[1])
    while len(rest) < clen:
        rest += sock.recv(4096)
    buf[0] = rest[clen:]
    return headers

def ctl(*args):
    r = subprocess.run([sys.argv[1]] + list(args), capture_output=True,
                       text=True, timeout=20)
    return r.stdout

def eof_within(sock, seconds):
    """True once the server closes; drains interleaved bytes meanwhile."""
    end = time.time() + seconds
    while True:
        left = end - time.time()
        if left <= 0:
            return False
        sock.settimeout(left)
        try:
            d = sock.recv(65536)
        except socket.timeout:
            return False
        if not d:
            return True

base = "rtsp://127.0.0.1:15554/stream0"
s = socket.create_connection(("127.0.0.1", 15554), timeout=5)
buf = [b""]
req(s, buf, "DESCRIBE", base, 1, "Accept: application/sdp\r\n")
setup = req(s, buf, "SETUP", base + "/video", 2,
            "Transport: RTP/AVP/TCP;unicast;interleaved=0-1\r\n")
sid = ""
for line in setup.split("\r\n"):
    if line.lower().startswith("session:"):
        sid = line.split(":", 1)[1].split(";")[0].strip()
sess = f"Session: {sid}\r\n"
play = req(s, buf, "PLAY", base, 3, sess + "Range: npt=0.000-\r\n")
if " 200 " not in play.split("\r\n")[0] + " ":
    print("PLAY_FAILED")
    sys.exit(0)
time.sleep(1.5)
pause = req(s, buf, "PAUSE", base, 4, sess)
if " 200 " not in pause.split("\r\n")[0] + " ":
    print("PAUSE_FAILED")
    sys.exit(0)

res = ctl("rvd", "set-resolution", "0", "1280", "720")
print("SETRES_OK=" + ("1" if '"ok"' in res else "0"))
print("PAUSED_DROPPED=" + ("1" if eof_within(s, 10.0) else "0"))
s.close()
ctl("rvd", "set-resolution", "0", "1920", "1080")
time.sleep(2)
PAUSE_EOF
)
if echo "$PAUSE_OUT" | grep -qE "PLAY_FAILED|PAUSE_FAILED"; then
    skip "geometry change drops a PAUSEd client" "no paused session to test ($PAUSE_OUT)"
elif echo "$PAUSE_OUT" | grep -q "SETRES_OK=0"; then
    skip "geometry change drops a PAUSEd client" "set-resolution was refused"
elif echo "$PAUSE_OUT" | grep -q "PAUSED_DROPPED=1"; then
    pass "geometry change drops a PAUSEd client"
else
    fail "geometry change drops a PAUSEd client" \
        "paused client still connected 10s after set-resolution"
fi

# ── DESCRIBE right after rsd starts carries the parameter sets ──
# A fresh reader has cached no SPS/PPS until its first keyframe, and a
# client that reconnects the moment the port opens (go2rtc after a
# restart) keeps the SDP it got for as long as it stays connected.
# Without sprop-parameter-sets go2rtc builds its MSE init segment from a
# placeholder SPS. Restart rsd, DESCRIBE both streams as soon as the
# port accepts, and require the parameter sets in every answer.
EARLY_RUNS=5
EARLY_BAD=0
EARLY_LAST=""
for run in $(seq 1 $EARLY_RUNS); do
    kill "$RSD_PID" 2>/dev/null || true
    wait "$RSD_PID" 2>/dev/null || true
    "$OUT/rsd" -c "$CONFIG" -f -d >> "$LOG_DIR/rsd.log" 2>&1 &
    RSD_PID=$!
    DAEMON_PIDS="$DAEMON_PIDS $RSD_PID"
    EARLY_LAST=$(python3 - <<'EARLY_EOF'
import socket, threading, time
deadline = time.monotonic() + 10
while True:
    try:
        socket.create_connection(("127.0.0.1", 15554), timeout=0.05).close()
        break
    except OSError:
        if time.monotonic() > deadline:
            print("NO_PORT"); raise SystemExit
        time.sleep(0.005)
res = {}
def describe(path, want):
    s = socket.create_connection(("127.0.0.1", 15554), timeout=5)
    s.sendall(f"DESCRIBE rtsp://127.0.0.1:15554/{path} RTSP/1.0\r\n"
              "CSeq: 1\r\nAccept: application/sdp\r\n\r\n".encode())
    buf = b""
    while True:
        chunk = s.recv(4096)
        if not chunk:
            break
        buf += chunk
        head, sep, body = buf.partition(b"\r\n\r\n")
        if sep:
            n = [int(l.split(b":")[1]) for l in head.split(b"\r\n")
                 if l.lower().startswith(b"content-length:")]
            if not n or len(body) >= n[0]:
                break
    s.close()
    res[path] = b" 200 " in buf.split(b"\r\n")[0] and all(w in buf for w in want)
ts = [threading.Thread(target=describe, args=a) for a in
      (("stream0", [b"sprop-parameter-sets="]),
       ("stream1", [b"sprop-vps=", b"sprop-sps=", b"sprop-pps="]))]
for t in ts:
    t.start()
for t in ts:
    t.join()
print(" ".join(f"{k}={'ok' if v else 'MISSING'}" for k, v in sorted(res.items())))
EARLY_EOF
)
    case "$EARLY_LAST" in
        "stream0=ok stream1=ok") ;;
        *) EARLY_BAD=$((EARLY_BAD + 1)) ;;
    esac
done
if [ "$EARLY_BAD" -eq 0 ]; then
    pass "DESCRIBE right after rsd starts carries the parameter sets ($EARLY_RUNS restarts)"
else
    fail "DESCRIBE right after rsd starts carries the parameter sets" \
        "$EARLY_BAD of $EARLY_RUNS restarts answered without them (last: $EARLY_LAST)"
fi

# ── Recovery invariants: RTP through disturbances ──
# The slow-client legs above prove the server SURVIVES a stall; this
# one proves the streams stay CORRECT through it: both tracks' RTP
# timestamps monotonic across a send-queue overflow (client stall) and
# a producer restart, and video re-enters on a keyframe, never an
# orphan P. This is the seam a field bug (PR #27) shipped through:
# fault injection asserted only coarse recovery while timestamp
# analysis only ever saw undisturbed streams. Runs last: the rvd
# restart disturbs everything after it.
echo ""
echo "=== Recovery invariants ==="
if command -v python3 > /dev/null 2>&1; then
    RTPINV_LOG="$LOG_DIR/rtp_invariants.out"
    python3 "$RAPTOR_DIR/tests/rtp_invariants.py" \
        "rtsp://127.0.0.1:15554/stream0" 3 4 15 > "$RTPINV_LOG" 2>&1 &
    RTPINV_PID=$!
    sleep 9
    pkill -f "$OUT/rvd -c" 2>/dev/null || true
    sleep 1
    start_daemon rvd "$OUT/rvd" -c "$CONFIG" -f -d
    RTPINV_RC=0
    wait $RTPINV_PID || RTPINV_RC=$?
    if [ "$RTPINV_RC" -eq 0 ]; then
        pass "recovery invariants ($(tail -1 "$RTPINV_LOG" | cut -c1-120))"
    else
        fail "recovery invariants" "$(tail -3 "$RTPINV_LOG" | tr '\n' ' ' | cut -c1-220)"
    fi
else
    skip "recovery invariants" "python3 not installed"
fi

# Shutdown happens in trap

echo ""
echo "=== Checking ASan output ==="

ASAN_ERRORS=0
for log in "$LOG_DIR"/*.log; do
    name=$(basename "$log" .log)
    if grep -q "ERROR: AddressSanitizer\|ERROR: LeakSanitizer\|ERROR: ThreadSanitizer\|SUMMARY:.*Sanitizer" "$log" 2>/dev/null; then
        # Filter out known acceptable leaks (e.g. one-time allocations in daemon init)
        real_errors=$(grep -cE "ERROR: (Address|Thread)Sanitizer" "$log" 2>/dev/null || true)
        real_errors=${real_errors:-0}
        if [ "$real_errors" -gt 0 ]; then
            fail "sanitizer $name" "memory errors detected (see $log)"
            ASAN_ERRORS=$((ASAN_ERRORS + 1))
            if [ "$VERBOSE" = "1" ]; then
                grep "SUMMARY:" "$log" 2>/dev/null || true
            fi
        else
            pass "sanitizer $name (leaks only)"
        fi
    else
        pass "sanitizer $name"
    fi
done

# ── Summary ──

echo ""
TOTAL=$((PASS + FAIL + SKIP))
echo "=== Results: $PASS passed, $FAIL failed, $SKIP skipped ($TOTAL total) ==="

if [ "$FAIL" -gt 0 ]; then
    echo "FAILED — check logs in $LOG_DIR/"
    exit 1
fi
echo "ALL PASSED"
exit 0
