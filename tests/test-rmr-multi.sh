#!/bin/bash
#
# test-rmr-multi.sh -- rmr recording a front and a rear camera together
#
# The mock rvd publishes "main" (front); rcd with a fake EthCam module
# (tests/fake_ethcam.py) publishes "s1_main" (rear). rmr records both
# with [recording] streams = main, s1_main:R in mode both, signed, with
# SEI timecodes, GPS records from rtd's NMEA replay and audio. Checks:
# segment and clip files pair (X.mp4 + X_R.mp4) and verify, no frame is
# lost on either track, the front keeps recording while the rear camera
# is gone and the rear resumes when it returns, every closed file has
# its one catalog line (index/), which a catalog-rebuild leaves as it is,
# a file left open by a SIGKILL gets its line at a start half a second
# later, unasked,
# and a legacy one-stream config keeps its file names and status fields.
#
# Requires: asan-out (./build-asan.sh), python3, ffmpeg with libx264.

set -u
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
RAPTOR_DIR="$(dirname "$SCRIPT_DIR")"
OUT="$RAPTOR_DIR/asan-out"
WORK=$(mktemp -d /tmp/test-rmr-multi.XXXXXX)
PASS=0
FAIL=0
PIDS=()
FAKE_PID=
RMR_PID=

pass() { echo "  PASS  $1"; PASS=$((PASS + 1)); }
fail() { echo "  FAIL  $1"; FAIL=$((FAIL + 1)); }

cleanup() {
	for p in "${PIDS[@]}"; do
		kill "$p" 2> /dev/null
	done
	for _ in $(seq 30); do
		alive=0
		for p in "${PIDS[@]}"; do
			kill -0 "$p" 2> /dev/null && alive=1
		done
		[ $alive = 0 ] && break
		sleep 0.1
	done
	for p in "${PIDS[@]}"; do
		kill -9 "$p" 2> /dev/null
	done
	wait 2> /dev/null
	rm -rf "${WORK:?}"
}
trap cleanup EXIT

for t in python3 ffmpeg; do
	if ! command -v "$t" > /dev/null; then
		echo "test-rmr-multi: $t not installed, skipping"
		exit 0
	fi
done
for b in create_rings rvd rcd rtd rmr raptorctl rverify; do
	if [ ! -x "$OUT/$b" ]; then
		echo "test-rmr-multi: run ./build-asan.sh first"
		exit 1
	fi
done

ffmpeg -v error -f lavfi -i testsrc=size=320x240:rate=30 -frames:v 240 -c:v libx264 \
	-bf 0 -x264-params keyint=30:scenecut=0 -f h264 "$WORK/clip.h264" || exit 1

mkdir -p /var/run/rss 2> /dev/null || { sudo mkdir -p /var/run/rss && sudo chmod 1777 /var/run/rss; }
for d in rvd rcd rtd rmr create_rings; do
	pkill -f "asan-out/$d" 2> /dev/null
done
sleep 0.5
rm -f /var/run/rss/*.pid /var/run/rss/*.sock /dev/shm/rss_ring_* /dev/shm/rss_osd_* 2> /dev/null

python3 - "$WORK/drive.nmea" << 'NMEA_EOF'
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

base_conf() { # storage_dir
	# rmr will not create a directory on the root filesystem; where /tmp is
	# not its own mount (cloud VMs), clips would never open
	mkdir -p "$1/clips"
	cat << EOF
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
gop = 25

[stream1]
width = 640
height = 360
fps = 25
bitrate = 500000
codec = h264

[audio]
enabled = true
sample_rate = 16000
codec = l16

[osd]
enabled = false

[ircut]
enabled = false

[motion]
enabled = false

[cameras]
enabled = true
iface =
dhcp = false
power_gpio = -1

[camera1]
enabled = true
ip = 127.0.0.12
slot = 1
codec = h264
sub = false

[telematics]
gps_replay = $WORK/drive.nmea
set_clock = false

[recording]
enabled = true
audio = true
storage_path = $1
segment_seconds = 10
sei_timecode = true
sign = true
sign_key = $WORK/sign.key
prebuffer_sec = 2
clip_length_sec = 60
EOF
}

base_conf "$WORK/rec" > "$WORK/multi.conf"
printf 'mode = both\nstreams = main, s1_main:R\n\n[log]\nlevel = debug\n' >> "$WORK/multi.conf"
base_conf "$WORK/legacy" > "$WORK/legacy.conf"
printf 'mode = continuous\nstream = 0\n\n[log]\nlevel = debug\n' >> "$WORK/legacy.conf"
mkdir -p "$WORK/rec" "$WORK/legacy"

start() { # name args...
	local name=$1
	shift
	"$@" > "$WORK/$name.log" 2>&1 &
	PIDS+=($!)
	LAST_PID=$!
}

fake_start() {
	python3 "$SCRIPT_DIR/fake_ethcam.py" --ip 127.0.0.12 --h264 "$WORK/clip.h264" \
		>> "$WORK/fake.log" 2>&1 &
	PIDS+=($!)
	FAKE_PID=$!
	for _ in $(seq 50); do
		grep -q "fake ethcam" "$WORK/fake.log" && return 0
		sleep 0.1
	done
	return 1
}

status() { "$OUT/raptorctl" rmr status 2> /dev/null; }
# st_get <python expression over d>
st_get() {
	status | python3 -c "
import json, sys
try:
    d = json.load(sys.stdin)
    print($1)
except Exception:
    print('')" 2> /dev/null
}
wait_for() { # seconds python-condition
	for _ in $(seq $(($1 * 5))); do
		[ "$(st_get "$2")" = "True" ] && return 0
		sleep 0.2
	done
	return 1
}

# Closed pairs: base names with both X.mp4 and X_R.mp4, neither open now
closed_pairs() { # dir
	local open
	open=$(st_get "' '.join(t['file'] for t in d['tracks']) + ' ' + ' '.join(t['clip'] for t in d['tracks'])")
	python3 - "$1" "$open" << 'PY_EOF'
import os, sys
root, open_files = sys.argv[1], set(sys.argv[2].split())
files = set()
for dp, _, names in os.walk(root):
    for n in names:
        if n.endswith(".mp4"):
            files.add(os.path.join(dp, n))
# names sort by time: anything at or past an open file of the same
# directory may still be written (a track can rotate before the other)
def closed(f):
    d = os.path.dirname(f)
    return all(f < o for o in open_files if os.path.dirname(o) == d)
for f in sorted(files):
    if f.endswith("_R.mp4"):
        continue
    r = f[:-4] + "_R.mp4"
    if r in files and closed(f) and closed(r):
        print(f)
PY_EOF
}

verify() { # file -> "ok" or a reason
	local out
	out=$("$OUT/rverify" -t -g -k "$WORK/sign.key.pub" "$1" 2>&1)
	local rc=$?
	echo "$out" > "$1.rverify"
	if [ $rc -ne 0 ] || ! echo "$out" | grep -q "RESULT: VERIFIED"; then
		echo "rverify rc=$rc"
		return
	fi
	if echo "$out" | grep -q "not cleanly closed"; then
		echo "not cleanly closed"
		return
	fi
	local tc
	tc=$(echo "$out" | sed -n 's/^timecodes: \([0-9]*\) frames.*/\1/p')
	[ "${tc:-0}" -gt 0 ] || { echo "no timecodes"; return; }
	local gps
	gps=$(echo "$out" | sed -n 's/^gps records: \([0-9]*\).*/\1/p')
	[ "${gps:-0}" -gt 0 ] || { echo "no gps records"; return; }
	echo ok
}

echo "=== rmr multi-stream ==="
fake_start || { echo "fake module did not start"; exit 1; }
start rings "$OUT/create_rings" --skip-video
sleep 0.5
start rvd "$OUT/rvd" -c "$WORK/multi.conf" -f -d
start rcd "$OUT/rcd" -c "$WORK/multi.conf" -f -d
RCD_PID=$LAST_PID
start rtd "$OUT/rtd" -c "$WORK/multi.conf" -f -d
RTD_PID=$LAST_PID
sleep 1
start rmr "$OUT/rmr" -c "$WORK/multi.conf" -f -d
RMR_PID=$LAST_PID

if wait_for 15 "len(d['tracks']) == 2 and all(t['frames'] > 0 for t in d['tracks'])"; then
	pass "both tracks recording"
else
	fail "both tracks recording: $(status)"
fi
[ "$(st_get "d['tracks'][1]['tag']")" = "R" ] && pass "rear track tagged R" || fail "rear tag"
[ "$(st_get "d['file'] == d['tracks'][0]['file']")" = "True" ] &&
	pass "top-level status describes the first track" || fail "top-level file field"

PAIR=
for _ in $(seq 150); do
	PAIR=$(closed_pairs "$WORK/rec" | grep -v '/clips/' | head -1)
	[ -n "$PAIR" ] && break
	sleep 0.2
done
if [ -n "$PAIR" ]; then
	pass "segment pair $(basename "$PAIR") + $(basename "${PAIR%.mp4}")_R.mp4"
	R=$(verify "$PAIR")
	[ "$R" = ok ] && pass "front segment verifies (signed, timecodes, gps)" || fail "front segment: $R"
	R=$(verify "${PAIR%.mp4}_R.mp4")
	[ "$R" = ok ] && pass "rear segment verifies (signed, timecodes, gps)" || fail "rear segment: $R"
	if command -v ffprobe > /dev/null; then
		for f in "$PAIR" "${PAIR%.mp4}_R.mp4"; do
			S=$(ffprobe -v quiet -show_entries stream=codec_type -of csv=p=0 "$f" | sort | tr '\n' ' ')
			[ "$S" = "audio video " ] && pass "$(basename "$f") has audio and video" ||
				fail "$(basename "$f") streams: '$S'"
		done
	fi
else
	fail "no closed segment pair: $(find "$WORK/rec" -name '*.mp4' | sort | tr '\n' ' ')"
fi
# A front file can lack a rear (the rear starts later); a rear file
# always takes the name of the front file of its period.
orphans() { # dir [find args]
	local dir=$1
	shift
	for r in $(find "$dir" -path '*/clips' -prune -o -name '*_R.mp4' "$@" -print); do
		[ -e "${r%_R.mp4}.mp4" ] || printf '%s ' "$(basename "$r")"
	done
}
ORPH=$(orphans "$WORK/rec")
[ -z "$ORPH" ] && pass "every rear segment pairs a front one" || fail "rear orphans: $ORPH"

LOST=$(st_get "[t['frames_lost'] for t in d['tracks']]")
[ "$LOST" = "[0, 0]" ] && pass "no frames lost on either track" || fail "frames lost: $LOST"

echo "--- event clip ---"
ev() { "$OUT/raptorctl" -j "{\"daemon\":\"rmr\",\"cmd\":\"$1\"}" > /dev/null 2>&1; }
ev start
if wait_for 5 "all(t['clip'] for t in d['tracks'])"; then
	pass "start opens a clip on both tracks"
else
	fail "clips open: $(status)"
fi
sleep 3
ev stop
wait_for 5 "not any(t['clip'] for t in d['tracks'])" || fail "clips still open after stop"
CLIP=$(closed_pairs "$WORK/rec/clips" | head -1)
if [ -n "$CLIP" ]; then
	pass "clip pair $(basename "$CLIP") + $(basename "${CLIP%.mp4}")_R.mp4"
	R=$(verify "$CLIP")
	[ "$R" = ok ] && pass "front clip verifies" || fail "front clip: $R"
	R=$(verify "${CLIP%.mp4}_R.mp4")
	[ "$R" = ok ] && pass "rear clip verifies" || fail "rear clip: $R"
	# The pre-buffer replay ends with the frame that opened the clip;
	# writing that frame again as live doubled it at the join
	DUP=$(for f in "$CLIP" "${CLIP%.mp4}_R.mp4"; do
		ffprobe -v error -select_streams v -show_entries packet=dts -of csv=p=0 "$f" | uniq -d | head -1
	done)
	[ -z "$DUP" ] && pass "no frame written twice where the pre-roll meets the live frames" ||
		fail "repeated video DTS in the clip: $(echo $DUP)"
else
	fail "no clip pair: $(find "$WORK/rec/clips" -name '*.mp4' 2> /dev/null | tr '\n' ' ')"
fi

echo "--- simulated drive: an impact makes a clip ---"
kill "$RTD_PID"
wait "$RTD_PID" 2> /dev/null
sed 's|^gps_replay = .*|sim = true\nsim_fix_after_s = 1\nsim_impact_every_s = 8\nimpact_clip_sec = 3|' \
	"$WORK/multi.conf" > "$WORK/sim.conf"
touch "$WORK/.sim"
start rtd-sim "$OUT/rtd" -c "$WORK/sim.conf" -f -d
RTD_PID=$LAST_PID
if wait_for 15 "all(t['clip'] for t in d['tracks'])"; then
	pass "a simulated impact opens a clip on both tracks"
else
	fail "no clip from a simulated impact: $(status)"
fi
wait_for 10 "not any(t['clip'] for t in d['tracks'])" || fail "impact clip still open"
kill "$RTD_PID"
wait "$RTD_PID" 2> /dev/null
start rtd "$OUT/rtd" -c "$WORK/multi.conf" -f -d
RTD_PID=$LAST_PID
grep -q "simulated drive" "$WORK/rtd-sim.log" && grep -q "impact: " "$WORK/rtd-sim.log" &&
	pass "rtd logs the simulated impact" || fail "rtd-sim log: $(tail -3 "$WORK/rtd-sim.log")"
SIMCLIP=$(closed_pairs "$WORK/rec/clips" | while read -r f; do [ "$f" -nt "$WORK/.sim" ] && echo "$f"; done | head -1)
if [ -n "$SIMCLIP" ]; then
	R=$(verify "$SIMCLIP")
	[ "$R" = ok ] && pass "impact clip verifies" || fail "impact clip: $R"
	grep -qE "^ +[0-9-]+ [0-9:]+ +51\.47[0-9]+ +-0\.00" "$SIMCLIP.rverify" &&
		pass "impact clip carries the simulated route" || fail "no simulated fix in $(basename "$SIMCLIP")"
else
	fail "no impact clip pair"
fi

echo "--- rear camera unplugged ---"
kill "$FAKE_PID"
wait "$FAKE_PID" 2> /dev/null
if wait_for 10 "not d['tracks'][1]['active']"; then
	pass "rear track goes idle"
else
	fail "rear track still active: $(status)"
fi
F0=$(st_get "d['tracks'][0]['file'] + ' ' + str(d['tracks'][0]['frames'])")
D0=$(st_get "d['tracks'][0]['dropped']")
sleep 4
F1=$(st_get "d['tracks'][0]['file'] + ' ' + str(d['tracks'][0]['frames'])")
if [ "${F0% *}" != "${F1% *}" ] || [ "${F1##* }" -gt "${F0##* }" ]; then
	pass "front keeps recording without the rear ($F0 -> $F1)"
else
	fail "front stalled: $F0 -> $F1"
fi
[ "$(st_get "d['tracks'][0]['frames_lost']")" = "0" ] && [ "$(st_get "d['tracks'][0]['dropped']")" = "$D0" ] &&
	pass "front loses nothing while the rear is gone" || fail "front lost frames: $(status)"

fake_start || fail "fake restart"
touch "$WORK/.rear-back"
sleep 0.1
if wait_for 20 "d['tracks'][1]['active'] and d['tracks'][1]['frames'] > 0 and d['tracks'][1]['file'] != ''"; then
	pass "rear track resumes"
else
	fail "rear track resumes: $(status)"
fi
NEWR=
for _ in $(seq 100); do
	NEWR=$(find "$WORK/rec" -path '*/clips' -prune -o -name '*_R.mp4' -newer "$WORK/.rear-back" -print | head -1)
	[ -n "$NEWR" ] && break
	sleep 0.2
done
[ -n "$NEWR" ] && pass "rear writes again ($(basename "$NEWR"))" || fail "no rear file after the camera returned"
LOST=$(st_get "[t['frames_lost'] for t in d['tracks']]")
[ "$LOST" = "[0, 0]" ] && pass "no frames lost across the rear outage" || fail "frames lost: $LOST"
PAIR2=
for _ in $(seq 150); do
	for f in $(closed_pairs "$WORK/rec" | grep -v '/clips/'); do
		[ "${f%.mp4}_R.mp4" -nt "$WORK/.rear-back" ] && PAIR2=$f && break
	done
	[ -n "$PAIR2" ] && break
	sleep 0.2
done
if [ -n "$PAIR2" ]; then
	R=$(verify "${PAIR2%.mp4}_R.mp4")
	[ "$R" = ok ] && pass "segments pair again after the outage ($(basename "$PAIR2"))" ||
		fail "rear segment after the outage: $R"
else
	fail "no segment pair after the outage"
fi

echo "--- lock ---"
rm -rf "$WORK/rec/locked"
LOCKR=$("$OUT/raptorctl" -j '{"daemon":"rmr","cmd":"lock"}' 2> /dev/null)
echo "$LOCKR" | python3 -c 'import json,sys; d=json.load(sys.stdin); sys.exit(0 if d.get("locked",0) >= 2 else 1)' &&
	pass "lock answers with the files it moved ($LOCKR)" || fail "lock: $LOCKR"
CUR=$(st_get "d['tracks'][0]['file']")
case "$CUR" in
	*/locked/*) pass "the open front segment is now in the locked tree" ;;
	*) fail "front segment not moved: $CUR" ;;
esac
RT=$(find "$WORK/rec/locked" -name '*_R.mp4' | wc -l)
FT=$(find "$WORK/rec/locked" -name '*.mp4' ! -name '*_R.mp4' | wc -l)
[ "$FT" -ge 1 ] && [ "$RT" -ge 1 ] && pass "front and rear files are locked ($FT/$RT)" || fail "locked files: front $FT rear $RT"
"$OUT/raptorctl" -j '{"daemon":"rmr","cmd":"lock"}' > /dev/null 2>&1
[ "$(find "$WORK/rec/locked" -name '*.mp4' | wc -l)" -eq $((FT + RT)) ] && pass "a second lock moves nothing twice" || fail "second lock changed the tree"
LP=
for _ in $(seq 150); do
	for f in $(closed_pairs "$WORK/rec/locked"); do LP=$f; break; done
	[ -n "$LP" ] && break
	sleep 0.2
done
if [ -n "$LP" ]; then
	R=$(verify "$LP")
	[ "$R" = ok ] && pass "a segment closed after its move still verifies" || fail "locked segment: $R"
else
	fail "no locked segment closed: $(find "$WORK/rec/locked" -name '*.mp4' | tr '\n' ' ')"
fi

echo "--- timelapse ---"
"$OUT/raptorctl" rmr timelapse-enable > /dev/null 2>&1
TLF=0
for _ in $(seq 50); do
	"$OUT/raptorctl" rmr timelapse-snap > /dev/null 2>&1
	TLF=$("$OUT/raptorctl" rmr timelapse-status 2> /dev/null |
		python3 -c 'import json,sys; print(json.load(sys.stdin).get("frames_total", 0))' 2> /dev/null)
	[ "${TLF:-0}" -ge 2 ] && break
	sleep 0.2
done
"$OUT/raptorctl" rmr timelapse-disable > /dev/null 2>&1
[ "${TLF:-0}" -ge 2 ] && pass "a timelapse file of $TLF frames, closed" || fail "timelapse frames: $TLF"

echo "--- events ---"
# FIELDS SECONDS_AGO: rmr's answer to an event that began then
send_event() {
	"$OUT/raptorctl" -j "{\"daemon\":\"rmr\",\"cmd\":\"event\",$1,\"start_us\":$(python3 -c "
import time
print(time.clock_gettime_ns(time.CLOCK_MONOTONIC) // 1000 - $2 * 1000000)")}" 2>&1 | tr -d ' \n'
}
E1=$(send_event '"event":"motion","stream":"sub","length_us":3000000,"value":50,"step":2000,"s":[50,13]' 4)
E2=$(send_event '"event":"alert","stream":"sub","length_us":2000000,"value":91,"class":"person","zone":["gate 1"]' 4)
[ "$E1$E2" = '{"status":"ok"}{"status":"ok"}' ] && pass "rmr takes a motion and an alert" || fail "events: $E1 $E2"
E3=$(send_event '"event":"motion","stream":"sub","length_us":60000000,"value":50' 4)
case "$E3" in *'"status":"error"'*) pass "an event that ends in the future is refused" ;; *) fail "a future event: $E3" ;; esac

echo "--- catalog rebuild ---"
# Every line rmr wrote agrees with what its file says: a rebuild fixes none
"$OUT/raptorctl" rmr catalog-rebuild > /dev/null 2>&1
CR=
for _ in $(seq 150); do
	CR=$("$OUT/raptorctl" rmr catalog-status 2> /dev/null | python3 -c '
import json, sys
d = json.load(sys.stdin)
r = d.get("last_result")
if d.get("job") == "idle" and r:
    print("result=%s fixed=%d errors=%d added=%d removed=%d" % (r["result"], r["fixed"], r["errors"], r["added"], r["removed"]))' 2> /dev/null)
	[ -n "$CR" ] && break
	sleep 0.2
done
case "$CR" in
	"result=ok fixed=0 errors=0 "*) pass "catalog-rebuild fixes no line rmr wrote ($CR)" ;;
	*) fail "catalog-rebuild: ${CR:-no result} $("$OUT/raptorctl" rmr catalog-status 2> /dev/null)" ;;
esac

EV_NOW=$(date +%s)
E4=$(send_event '"event":"detect","stream":"sub","length_us":0,"value":77,"class":"dog"' 0)
kill "$RMR_PID"
wait "$RMR_PID" 2> /dev/null
RC=$?
[ $RC -eq 0 ] && pass "rmr exits cleanly" || fail "rmr exit status $RC"
BAD=
for f in $(find "$WORK/rec" -name '*.mp4' -newer "$WORK/.rear-back"); do
	R=$(verify "$f")
	case "$R" in ok | "no gps records" | "no timecodes") ;; *) BAD="$BAD $(basename "$f"):$R" ;; esac
done
[ -z "$BAD" ] && pass "files closed at shutdown verify" || fail "shutdown files:$BAD"

echo "--- catalog ---"
# Every file rmr closed has one line, with its size: segments and clips
# on both tracks, the locked files at their locked/ path, the timelapse
# file. A clip's line gives its content: from its first frame (the
# pre-roll's timecode) for as long as it plays.
CAT=$(python3 - "$WORK/rec" << 'PY_EOF'
import datetime, glob, os, re, sys
root = sys.argv[1]
lines = {}
for idx in glob.glob(os.path.join(root, "index", "*.idx")):
    for l in open(idx):
        f = l.rstrip("\n").split(" ")
        if l.endswith("\n") and len(f) == 7:
            lines.setdefault(f[6], []).append(f)
bad, kinds, tags, locked = [], set(), set(), 0
for dp, _, names in os.walk(root):
    for n in names:
        if not n.endswith(".mp4"):
            continue
        full = os.path.join(dp, n)
        rel = os.path.relpath(full, root)
        got = lines.get(rel, [])
        if len(got) != 1 or int(got[0][2]) != os.path.getsize(full):
            bad.append("%s:%s" % (rel, [g[2] for g in got]))
            continue
        kinds.add(got[0][3])
        tags.add(got[0][5])
        locked += rel.startswith("locked/")
        tc = full + ".rverify"
        if got[0][3] != "clip" or not os.path.exists(tc):
            continue
        m = re.search(r"timecodes: \d+ frames, (\S+)Z \.\. (\S+)Z", open(tc).read())
        if not m:
            continue
        t = [datetime.datetime.strptime(x, "%Y-%m-%dT%H:%M:%S.%f").replace(
            tzinfo=datetime.timezone.utc).timestamp() for x in m.groups()]
        start, length = int(got[0][0]) / 1e6, int(got[0][1]) / 1e6
        if abs(start - t[0]) > 0.1 or abs(length - (t[1] - t[0])) > 0.2:
            bad.append("%s: line %.3f+%.3f, file %.3f..%.3f" % (rel, start, length, t[0], t[1]))
        else:
            kinds.add("clip-content")
print("bad=%s kinds=%s tags=%s locked=%d" % (" ".join(bad) or "-", ",".join(sorted(kinds)),
                                            ",".join(sorted(tags)), locked))
PY_EOF
)
case "$CAT" in
	"bad=- "*) pass "one line per closed file, with its size ($CAT)" ;;
	*) fail "catalog lines: $CAT" ;;
esac
for want in segment clip timelapse clip-content; do
	echo "$CAT" | grep -qE "kinds=([a-z-]+,)*$want(,|$| )" && pass "catalog: $want lines" ||
		fail "catalog: no $want line ($CAT)"
done
# The rebuild kept the first two, and the stop wrote the one still queued
EV=$(cat "$WORK"/rec/index/*.idx | grep -E '^[0-9]+ [0-9]+ [a-z]')
[ "$(echo "$EV" | cut -d' ' -f2-)" = "3000000 motion sub 50 step=2000 s=50,13
2000000 alert sub 91 class=person zone=gate%201
0 detect sub 77 class=dog" ] && pass "catalog: the events, once each" || fail "events: $E4 $EV"
EV_AT=$(echo "$EV" | tail -1 | cut -c1-10)
[ $((EV_AT - EV_NOW)) -ge 0 ] 2> /dev/null && [ $((EV_AT - EV_NOW)) -le 2 ] &&
	pass "an event's start is in UTC" || fail "event start $EV_AT, sent at $EV_NOW"
echo "$CAT" | grep -q "tags=-,R " && pass "catalog: lines of both tracks" || fail "catalog tags: $CAT"
echo "$CAT" | grep -qE "locked=[1-9]" && pass "catalog: the locked files' locked/ lines" ||
	fail "catalog: no locked/ line ($CAT)"

echo "--- segments rmr never closed: indexed after a restart, unasked ---"
# A SIGKILL (a crash, a power cut) leaves the open files with no line;
# the count at the next start finds them and indexes them itself, even
# when that start comes within the 5 s a job passes over a fresh file
start rmr-killed "$OUT/rmr" -c "$WORK/multi.conf" -f -d
RMR_PID=$LAST_PID
wait_for 15 "len(d['tracks']) == 2 and all(t['file'] and t['frames'] > 0 for t in d['tracks'])" ||
	fail "rmr not recording again: $(status)"
KILLED=$(st_get "' '.join(t['file'] for t in d['tracks'])")
sleep 2
kill -9 "$RMR_PID"
wait "$RMR_PID" 2> /dev/null
sleep 0.5 # restarted at once: a watch loop restarts rmr 0-5 s after it dies
start rmr-after "$OUT/rmr" -c "$WORK/multi.conf" -f -d
RMR_PID=$LAST_PID
CS=
for _ in $(seq 150); do
	CS=$("$OUT/raptorctl" rmr catalog-status 2> /dev/null | python3 -c '
import json, sys
d = json.load(sys.stdin)
r = d.get("last_result")
if d.get("job") == "idle" and r and r["job"] == "index":
    print("result=%s added=%d unindexed=%d" % (r["result"], r["added"], d["unindexed_files"]))' 2> /dev/null)
	[ -n "$CS" ] && break
	sleep 0.2
done
case "$CS" in
	"result=ok added="[1-9]*" unindexed=0") pass "the count at start indexed what the kill left ($CS)" ;;
	*) fail "no index after the restart: ${CS:-none} $("$OUT/raptorctl" rmr catalog-status 2> /dev/null)" ;;
esac
MISS=
for f in $KILLED; do
	rel=${f#"$WORK/rec/"}
	grep -qh " $rel\$" "$WORK"/rec/index/*.idx || MISS="$MISS $rel"
done
[ -n "$KILLED" ] && [ -z "$MISS" ] && pass "the killed segments have their lines ($(echo $KILLED | wc -w))" ||
	fail "killed segments with no line:$MISS (killed: $KILLED)"
kill "$RMR_PID"
wait "$RMR_PID" 2> /dev/null

echo "--- legacy single stream ---"
start rmr-legacy "$OUT/rmr" -c "$WORK/legacy.conf" -f -d
RMR_PID=$LAST_PID
wait_for 10 "d['frames'] > 0" || fail "legacy rmr not recording: $(status)"
KEYS=$(st_get "','.join(sorted(k for k in d if k != 'tracks'))")
WANT="bytes,clip,dropped,enabled,file,frames,frames_lost,gps,io_peak_kb,io_pending_kb,mode,recording,sei_timecode,sign,stalled,storage_path,timelapse"
[ "$KEYS" = "$WANT" ] && pass "legacy status fields: the old set plus enabled and stalled" || fail "status fields: $KEYS"
[ "$(st_get "d['stalled'] or d['tracks'][0]['stalled']")" = "False" ] &&
	pass "a recorder writing reads stalled false" || fail "stalled while writing: $(status)"
[ "$(st_get "len(d['tracks']) == 1 and d['tracks'][0]['ring'] == 'main' and d['tracks'][0]['tag'] == ''")" = "True" ] &&
	pass "legacy config records one untagged main track" || fail "legacy tracks: $(status)"
sleep 1
kill "$RMR_PID"
wait "$RMR_PID" 2> /dev/null
NAMES=$(find "$WORK/legacy" -name '*.mp4' -printf '%f\n')
if [ -n "$NAMES" ] && ! echo "$NAMES" | grep -qvE '^[0-9]{2}-[0-9]{2}-[0-9]{2}\.mp4$'; then
	pass "legacy file names HH-MM-SS.mp4 ($(echo "$NAMES" | tr '\n' ' '))"
else
	fail "legacy file names: $(echo "$NAMES" | tr '\n' ' ')"
fi

echo "--- clip pre-roll on a slow card: the main loop never waits ---"
# The streams here total ~93 KB/s, written twice while a clip is open; a
# card at 260 KB/s keeps up with that. A 5 s pre-roll (~550 KB) replayed
# in one go into the 256 KB writer blocked the main loop until the card
# took it -- over a second of rings unread. Replayed as the writer has
# room, the loop never waits and the clip still gets all of it.
SHIM="$OUT/slow_write_shim.so"
if cc -shared -fPIC -O2 -o "$SHIM" "$SCRIPT_DIR/slow_write_shim.c" -ldl -lpthread; then
	ASAN_RT="$(ldd "$OUT/rmr" 2> /dev/null | awk '/libasan|libtsan/{print $3; exit}')"
	mkdir -p "$WORK/slow"
	base_conf "$WORK/slow" | sed 's/^prebuffer_sec = .*/prebuffer_sec = 5/' > "$WORK/slow.conf"
	printf 'mode = both\nstreams = main, s1_main:R\nwrite_buffer_kb = 256\n\n[log]\nlevel = debug\n' >> "$WORK/slow.conf"
	LD_PRELOAD="$ASAN_RT $SHIM" SLOW_WRITE_KBPS=${SLOW_KBPS:-260} start rmr-slow "$OUT/rmr" -c "$WORK/slow.conf" -f -d
	RMR_PID=$LAST_PID
	wait_for 10 "len(d['tracks']) == 2 and all(t['frames'] > 0 for t in d['tracks'])" || fail "slow rmr not recording: $(status)"
	sleep 8 # a full pre-roll
	T0=$(date +%s.%N)
	ev start
	sleep 8
	ev stop
	T1=$(date +%s.%N)
	wait_for 15 "not any(t['clip'] for t in d['tracks'])" || fail "slow clip still open"
	echo "  info  segment card drops: $(st_get "[t['card_drops'] for t in d['tracks']]")"
	kill "$RMR_PID"
	wait "$RMR_PID" 2> /dev/null
	STALL=$(grep -o "main loop stalled [0-9]* ms" "$WORK/rmr-slow.log" | head -3 | tr '\n' ' ')
	[ -z "$STALL" ] && pass "the main loop never waits while the clip replays its pre-roll" ||
		{ fail "main loop waited on the writer: $STALL"
		  grep -E "stalled|motion clip|pre-roll|behind|clip closed" "$WORK/rmr-slow.log" | sed 's/^/        /' | head -14; }
	C=$(closed_pairs "$WORK/slow/clips" | head -1)
	if [ -n "$C" ]; then
		R=$(verify "$C")
		[ "$R" = ok ] && pass "slow-card clip verifies" || fail "slow-card clip: $R"
		D=$(ffprobe -v quiet -show_entries format=duration -of csv=p=0 "$C")
		python3 -c "import sys; sys.exit(0 if float('$D') >= $T1 - $T0 + 4 else 1)" &&
			pass "slow-card clip carries its pre-roll (${D%.*} s for $(python3 -c "print(round($T1 - $T0))") s open)" ||
			fail "slow-card clip ${D} s, open $(python3 -c "print(round($T1 - $T0, 1))") s: pre-roll missing"
	else
		fail "no slow-card clip pair"
	fi
else
	fail "slow write shim did not build"
fi

echo "--- slow flushes with a clip open: the segments drop nothing ---"
# An SD card's fdatasync takes 200-500 ms; with a clip open rmr flushes
# four files a second. Run on the writer thread, those flushes left it
# no time to write, the 256 KB writer filled and the continuous segments
# dropped fragments; on their own thread they cost the writes nothing.
SHIM="$OUT/slow_write_shim.so"
if cc -shared -fPIC -O2 -o "$SHIM" "$SCRIPT_DIR/slow_write_shim.c" -ldl -lpthread; then
	ASAN_RT="$(ldd "$OUT/rmr" 2> /dev/null | awk '/libasan|libtsan/{print $3; exit}')"
	mkdir -p "$WORK/slowsync"
	base_conf "$WORK/slowsync" > "$WORK/slowsync.conf"
	printf 'mode = both\nstreams = main, s1_main:R\nwrite_buffer_kb = 256\nsync_interval_ms = 1000\n\n[log]\nlevel = debug\n' >> "$WORK/slowsync.conf"
	LD_PRELOAD="$ASAN_RT $SHIM" SLOW_SYNC_MS=${SLOW_SYNC_MS:-300} start rmr-slowsync "$OUT/rmr" -c "$WORK/slowsync.conf" -f -d
	RMR_PID=$LAST_PID
	wait_for 10 "len(d['tracks']) == 2 and all(t['frames'] > 0 for t in d['tracks'])" || fail "slow-sync rmr not recording: $(status)"
	sleep 3
	ev start
	sleep 8
	ev stop
	wait_for 15 "not any(t['clip'] for t in d['tracks'])" || fail "slow-sync clip still open"
	sleep 2
	DROPS=$(st_get "[t['card_drops'] for t in d['tracks']]")
	LOST=$(st_get "[t['frames_lost'] for t in d['tracks']]")
	[ "$DROPS" = "[0, 0]" ] && pass "no segment fragment dropped behind ${SLOW_SYNC_MS:-300} ms flushes" ||
		fail "segment card drops behind slow flushes: $DROPS"
	[ "$LOST" = "[0, 0]" ] && pass "no frame lost behind slow flushes" || fail "frames lost: $LOST"
	kill "$RMR_PID"
	wait "$RMR_PID" 2> /dev/null
	C=$(closed_pairs "$WORK/slowsync/clips" | head -1)
	if [ -n "$C" ]; then
		R=$(verify "$C")
		[ "$R" = ok ] && pass "clip written behind slow flushes verifies" || fail "slow-flush clip: $R"
	else
		fail "no clip pair behind slow flushes"
	fi
	S=$(closed_pairs "$WORK/slowsync" | grep -v /clips/ | head -1)
	R=$([ -n "$S" ] && verify "$S")
	case "$R" in
	ok) pass "segment written behind slow flushes verifies" ;;
	*) fail "slow-flush segment: ${S:-none} $R" ;;
	esac
else
	fail "slow write shim did not build"
fi

echo "--- a card gone under the page cache: noticed by the default periodic sync ---"
# After a card is pulled, write() still succeeds into the page cache; only a
# sync reports the loss. With no sync_interval_ms in the config, a failing
# sync must end the segment within the default interval (10 s), not when
# the segment closes (here 300 s) or the filesystem driver gives up.
SHIM="$OUT/slow_write_shim.so"
if cc -shared -fPIC -O2 -o "$SHIM" "$SCRIPT_DIR/slow_write_shim.c" -ldl -lpthread; then
	ASAN_RT="$(ldd "$OUT/rmr" 2> /dev/null | awk '/libasan|libtsan/{print $3; exit}')"
	mkdir -p "$WORK/gone"
	base_conf "$WORK/gone" | sed 's/^segment_seconds = .*/segment_seconds = 300/' > "$WORK/gone.conf"
	printf 'mode = continuous\nstream = 0\n\n[log]\nlevel = debug\n' >> "$WORK/gone.conf"
	LD_PRELOAD="$ASAN_RT $SHIM" SYNC_FAIL_FLAG="$WORK/card-gone" start rmr-gone "$OUT/rmr" -c "$WORK/gone.conf" -f -d
	RMR_PID=$LAST_PID
	wait_for 10 "len(d['tracks']) == 1 and d['tracks'][0]['frames'] > 0" || fail "card-gone rmr not recording: $(status)"
	sleep 2
	touch "$WORK/card-gone"
	T0=$(date +%s)
	for _ in $(seq 75); do
		grep -q "recording write failed" "$WORK/rmr-gone.log" && break
		sleep 0.2
	done
	if grep -q "recording write failed" "$WORK/rmr-gone.log"; then
		pass "a failing card ends the segment within the default sync interval ($(($(date +%s) - T0)) s)"
	else
		fail "no write failure logged 15 s after the card failed"
	fi
	wait_for 5 "d['recording'] and d['stalled']" &&
		pass "status says stalled while the card fails" || fail "not stalled on a failing card: $(status)"
	# a sync queued after the failure, running clean, clears it: one tick
	rm -f "$WORK/card-gone"
	T0=$(date +%s)
	if wait_for 30 "d['recording'] and not d['stalled']"; then
		pass "stalled clears once a later sync runs clean ($(($(date +%s) - T0)) s)"
	else
		fail "still stalled 30 s after the card came back: $(status)"
	fi
	kill "$RMR_PID"
	wait "$RMR_PID" 2> /dev/null
	rm -f "$WORK/card-gone"
else
	fail "slow write shim did not build"
fi

echo "--- front and rear, a card failing only at sync, segments shorter than the sync ---"
# Five-second segments and a ten-second sync: half the files are never
# synced by a tick, and a file can close before its sync has failed. A
# failure is seen all the same, once its file has closed, on both tracks;
# segments and clips each, with "pause" and "resume" between.
SHIM="$OUT/slow_write_shim.so"
if cc -shared -fPIC -O2 -o "$SHIM" "$SCRIPT_DIR/slow_write_shim.c" -ldl -lpthread; then
	ASAN_RT="$(ldd "$OUT/rmr" 2> /dev/null | awk '/libasan|libtsan/{print $3; exit}')"
	mkdir -p "$WORK/fr"
	base_conf "$WORK/fr" | sed 's/^segment_seconds = .*/segment_seconds = 5/' > "$WORK/fr.conf"
	printf 'mode = both\nstreams = main, s1_main:R\nsync_interval_ms = 10000\n\n[log]\nlevel = debug\n' >> "$WORK/fr.conf"
	LD_PRELOAD="$ASAN_RT $SHIM" SLOW_SYNC_MS=800 SYNC_FAIL_FLAG="$WORK/fr-fail" \
		start rmr-fr "$OUT/rmr" -c "$WORK/fr.conf" -f -d
	RMR_PID=$LAST_PID
	both_stalled="d['stalled'] and all(t['stalled'] for t in d['tracks'])"
	none_stalled="not d['stalled'] and not any(t['stalled'] for t in d['tracks'])"
	wait_for 15 "len(d['tracks']) == 2 and all(t['frames'] > 50 for t in d['tracks']) and $none_stalled" ||
		fail "front-rear rmr not recording: $(status)"
	touch "$WORK/fr-fail"
	T0=$(date +%s)
	if wait_for 25 "d['recording'] and $both_stalled"; then
		pass "a card failing at sync: both tracks stalled ($(($(date +%s) - T0)) s)"
	else
		fail "front and rear not stalled on a card failing at sync: $(status)"
	fi
	HOLD=0
	for _ in $(seq 30); do
		[ "$(st_get "$both_stalled")" = "True" ] && HOLD=$((HOLD + 1))
		sleep 0.5
	done
	[ $HOLD -eq 30 ] && pass "stays stalled while the card fails, through rotations (15 s)" ||
		fail "stalled flapped while the card failed: $HOLD of 30 samples"
	"$OUT/raptorctl" rmr pause > /dev/null 2>&1
	wait_for 5 "not d['recording'] and $none_stalled" && pass "both after pause, no event: not stalled" ||
		fail "both after pause: $(status)"
	ev start
	wait_for 15 "d['clip'] and all(t['clip'] for t in d['tracks']) and $both_stalled" &&
		pass "clips on a card failing at sync: both tracks stalled" || fail "clips not stalled: $(status)"
	ev stop
	wait_for 5 "not d['clip'] and $none_stalled" && pass "the clip over: not stalled" ||
		fail "stalled after the clip: $(status)"
	"$OUT/raptorctl" rmr resume > /dev/null 2>&1
	wait_for 5 "d['recording'] and $both_stalled" &&
		pass "resume on a failing card: stalled" || fail "resume: $(status)"
	rm -f "$WORK/fr-fail"
	T0=$(date +%s)
	if wait_for 30 "d['recording'] and $none_stalled"; then
		pass "the card back: both tracks clear ($(($(date +%s) - T0)) s)"
	else
		fail "still stalled 30 s after the card came back: $(status)"
	fi
	"$OUT/raptorctl" rmr disable > /dev/null 2>&1
	E5=$(send_event '"event":"motion","stream":"sub","length_us":0,"value":50' 0)
	case "$E5" in *'"recordingisoff"'*) pass "no event is taken with recording off" ;; *) fail "an event with recording off: $E5" ;; esac
	kill "$RMR_PID"
	wait "$RMR_PID" 2> /dev/null

	echo "--- only the rear's files fail: the rear alone is stalled, and not once it is gone ---"
	LD_PRELOAD="$ASAN_RT $SHIM" SLOW_SYNC_MS=800 SYNC_FAIL_FLAG="$WORK/fr-fail" SYNC_FAIL_MATCH=_R.mp4 \
		start rmr-rear "$OUT/rmr" -c "$WORK/fr.conf" -f -d
	RMR_PID=$LAST_PID
	wait_for 15 "len(d['tracks']) == 2 and all(t['frames'] > 50 for t in d['tracks']) and $none_stalled" ||
		fail "rear-fail rmr not recording: $(status)"
	touch "$WORK/fr-fail"
	wait_for 25 "d['stalled'] and d['tracks'][1]['stalled']" &&
		[ "$(st_get "d['tracks'][0]['stalled']")" = "False" ] &&
		pass "the rear's card failing: the rear stalled, the front not" ||
		fail "rear-only failure: $(status)"
	kill "$FAKE_PID"
	wait "$FAKE_PID" 2> /dev/null
	wait_for 15 "not d['tracks'][1]['active'] and $none_stalled" &&
		pass "the rear gone: nothing stalled (no frames to write)" || fail "rear gone: $(status)"
	rm -f "$WORK/fr-fail"
	fake_start || fail "fake restart"
	kill "$RMR_PID"
	wait "$RMR_PID" 2> /dev/null

	echo "--- sync_interval_ms = 0: only the close syncs ---"
	mkdir -p "$WORK/nosync"
	base_conf "$WORK/nosync" | sed 's/^segment_seconds = .*/segment_seconds = 5/' > "$WORK/nosync.conf"
	printf 'mode = continuous\nstream = 0\nsync_interval_ms = 0\n\n[log]\nlevel = debug\n' >> "$WORK/nosync.conf"
	LD_PRELOAD="$ASAN_RT $SHIM" SYNC_FAIL_FLAG="$WORK/nosync-fail" start rmr-nosync "$OUT/rmr" -c "$WORK/nosync.conf" -f -d
	RMR_PID=$LAST_PID
	wait_for 15 "d['frames'] > 50 and not d['stalled']" || fail "no-sync rmr not recording: $(status)"
	touch "$WORK/nosync-fail"
	wait_for 20 "d['recording'] and d['stalled']" && pass "no periodic sync: a failed close fsync stalls" ||
		fail "no periodic sync, failing close not stalled: $(status)"
	rm -f "$WORK/nosync-fail"
	T0=$(date +%s)
	if wait_for 20 "d['recording'] and not d['stalled']"; then
		pass "no periodic sync: a later clean close clears it ($(($(date +%s) - T0)) s)"
	else
		fail "no periodic sync: still stalled 20 s after the card came back: $(status)"
	fi
	kill "$RMR_PID"
	wait "$RMR_PID" 2> /dev/null

	echo "--- a full card with no loop limit: recording stops, stalled ---"
	mkdir -p "$WORK/full"
	base_conf "$WORK/full" > "$WORK/full.conf"
	printf 'mode = continuous\nstream = 0\nsync_interval_ms = 2000\n\n[log]\nlevel = debug\n' >> "$WORK/full.conf"
	LD_PRELOAD="$ASAN_RT $SHIM" WRITE_FAIL_FLAG="$WORK/full-fail" start rmr-full "$OUT/rmr" -c "$WORK/full.conf" -f -d
	RMR_PID=$LAST_PID
	wait_for 15 "d['frames'] > 50 and not d['stalled']" || fail "full-card rmr not recording: $(status)"
	touch "$WORK/full-fail"
	wait_for 15 "not d['recording'] and d['stalled']" && pass "stopped on a full card: stalled" ||
		fail "full card: $(status)"
	rm -f "$WORK/full-fail"
	"$OUT/raptorctl" rmr resume > /dev/null 2>&1
	wait_for 15 "d['recording'] and not d['stalled']" && pass "resumed with room: not stalled" ||
		fail "resumed with room: $(status)"
	kill "$RMR_PID"
	wait "$RMR_PID" 2> /dev/null
else
	fail "slow write shim did not build"
fi

echo "--- no writable storage: standing by, stalled while recording is wanted ---"
# a path under a regular file: no mkdir can make it, so no root can be
# writable whoever runs the test
touch "$WORK/nowhere"
base_conf "$WORK/nw" | sed "s#$WORK/nw#$WORK/nowhere/sub#g" > "$WORK/nowhere.conf"
printf 'mode = continuous\nstream = 0\n\n[log]\nlevel = debug\n' >> "$WORK/nowhere.conf"
start rmr-nowhere "$OUT/rmr" -c "$WORK/nowhere.conf" -f -d
RMR_PID=$LAST_PID
if wait_for 10 "d['enabled'] and d['stalled'] and d['tracks'][0]['stalled']"; then
	pass "no storage: status says stalled"
else
	fail "no storage, not stalled: $(status)"
fi
"$OUT/raptorctl" rmr pause > /dev/null 2>&1
wait_for 5 "not d['stalled']" && pass "paused on purpose: not stalled" ||
	fail "pause reads as stalled: $(status)"
"$OUT/raptorctl" rmr resume > /dev/null 2>&1
wait_for 5 "d['recording'] and d['stalled']" && pass "resumed with no storage: stalled again" ||
	fail "resume with no storage: $(status)"
kill "$RMR_PID"
wait "$RMR_PID" 2> /dev/null
# Motion and both: waiting for a trigger wants nothing yet; a trigger
# with nowhere to write is stalled, and its end is not
for m in motion both; do
	base_conf "$WORK/nw" | sed "s#$WORK/nw#$WORK/nowhere/sub#g" > "$WORK/nowhere-$m.conf"
	printf 'mode = %s\nstream = 0\n\n[log]\nlevel = debug\n' "$m" >> "$WORK/nowhere-$m.conf"
	start "rmr-nowhere-$m" "$OUT/rmr" -c "$WORK/nowhere-$m.conf" -f -d
	RMR_PID=$LAST_PID
	wait_for 10 "d['enabled']" || fail "$m rmr not up: $(status)"
	[ "$m" = both ] && "$OUT/raptorctl" rmr pause > /dev/null 2>&1
	sleep 2
	NOW="$m$([ "$m" = both ] && echo ' after pause')"
	[ "$(st_get "d['stalled']")" = "False" ] && pass "no storage, $NOW, no event: not stalled" ||
		fail "no storage, $NOW, no event, stalled: $(status)"
	ev start
	wait_for 5 "d['stalled']" && pass "no storage, $NOW, an event: stalled" ||
		fail "no storage, $NOW, an event, not stalled: $(status)"
	ev stop
	wait_for 5 "not d['stalled']" && pass "no storage, $NOW, the event over: not stalled" ||
		fail "no storage, $NOW, the event over, stalled: $(status)"
	kill "$RMR_PID"
	wait "$RMR_PID" 2> /dev/null
done

echo "--- segments shorter than the sync interval: a failed open clears all the same ---"
# A failed open stays reported until a sync queued after it runs clean,
# whichever file it is for. With five-second segments (rmr's shortest) and
# a six-second sync no file lives through two ticks.
mkdir -p "$WORK/short/sub"
base_conf "$WORK/short/sub" | sed 's/^segment_seconds = .*/segment_seconds = 5/' > "$WORK/short.conf"
printf 'mode = continuous\nstream = 0\nsync_interval_ms = 6000\n\n[log]\nlevel = debug\n' >> "$WORK/short.conf"
start rmr-short "$OUT/rmr" -c "$WORK/short.conf" -f -d
RMR_PID=$LAST_PID
# frames flowing, so the next rotation (and its failed open) comes in time
wait_for 15 "d['frames'] > 50 and not d['stalled']" || fail "short-segment rmr not recording: $(status)"
mv "$WORK/short/sub" "$WORK/short/old"
touch "$WORK/short/sub"
wait_for 25 "d['recording'] and d['stalled']" &&
	pass "a segment that cannot open: stalled" || fail "not stalled on a failed open: $(status)"
rm -f "$WORK/short/sub"
mkdir -p "$WORK/short/sub"
T0=$(date +%s)
if wait_for 30 "d['recording'] and not d['stalled']"; then
	pass "stalled clears with five-second segments ($(($(date +%s) - T0)) s)"
else
	fail "still stalled 30 s after the storage came back: $(status)"
fi
kill "$RMR_PID"
wait "$RMR_PID" 2> /dev/null

echo "--- rear stream info published after rmr attached ---"
kill "$FAKE_PID" "$RCD_PID" 2> /dev/null
wait "$FAKE_PID" "$RCD_PID" 2> /dev/null
rm -f /dev/shm/rss_ring_s1_* "$WORK"/fake.log
ffmpeg -v error -f lavfi -i testsrc=size=320x240:rate=30 -frames:v 240 -c:v libx265 \
	-x265-params keyint=30:scenecut=0:bframes=0:log-level=error -f hevc "$WORK/clip.hevc" || exit 1
python3 "$SCRIPT_DIR/fake_ethcam.py" --ip 127.0.0.12 --h264 "$WORK/clip.h264" --h265 "$WORK/clip.hevc" --delay 2 \
	>> "$WORK/fake.log" 2>&1 &
PIDS+=($!)
for _ in $(seq 50); do
	grep -q "fake ethcam" "$WORK/fake.log" && break
	sleep 0.1
done
mkdir -p "$WORK/late"
# H.265: an unset header reads as codec 0 (H.264), which never matches
base_conf "$WORK/late" | sed '/^\[camera1\]/,/^\[/ s/^codec = h264$/codec = h265/' > "$WORK/late.conf"
printf 'mode = continuous\nstreams = main, s1_main:R\n\n[log]\nlevel = debug\n' >> "$WORK/late.conf"
start rcd-late "$OUT/rcd" -c "$WORK/late.conf" -f -d
for _ in $(seq 50); do
	[ -e /dev/shm/rss_ring_s1_main ] && break
	sleep 0.1
done
start rmr-late "$OUT/rmr" -c "$WORK/late.conf" -f -d
RMR_PID=$LAST_PID
if wait_for 15 "len(d['tracks']) == 2 and all(t['frames'] > 0 for t in d['tracks'])"; then
	pass "rear track records once its stream info arrives"
else
	fail "rear track after late stream info: $(status)"
fi
kill "$RMR_PID"
wait "$RMR_PID" 2> /dev/null
R=$(find "$WORK/late" -name '*_R.mp4' | head -1)
V=$([ -n "$R" ] && verify "$R")
case "$V" in
ok | "no gps records") pass "late rear file verifies" ;;
*) fail "late rear file: ${R:-none} $V" ;;
esac
[ -n "$R" ] && [ "$(ffprobe -v quiet -select_streams v -show_entries stream=codec_name,width -of csv=p=0 "$R")" = "hevc,320" ] &&
	pass "late rear file is H.265 320 wide" || fail "late rear codec: $( [ -n "$R" ] && ffprobe -v quiet -select_streams v -show_entries stream=codec_name,width -of csv=p=0 "$R")"

echo "--- no writable storage: standby without stall warnings ---"
base_conf /proc/rmr-no-such-dir > "$WORK/standby.conf"
printf 'mode = continuous\nstream = 0\n\n[log]\nlevel = debug\n' >> "$WORK/standby.conf"
start rmr-standby "$OUT/rmr" -c "$WORK/standby.conf" -f -d
RMR_PID=$LAST_PID
sleep 4
kill "$RMR_PID"
wait "$RMR_PID" 2> /dev/null
if grep -q "standing by" "$WORK/rmr-standby.log" && ! grep -q "main loop stalled" "$WORK/rmr-standby.log"; then
	pass "standby sleeps without stall warnings"
else
	fail "standby: $(grep -c 'main loop stalled' "$WORK/rmr-standby.log") stall warnings"
fi

for l in "$WORK"/rmr*.log; do
	if grep -q "ERROR: AddressSanitizer\|runtime error:\|LeakSanitizer\|WARNING: ThreadSanitizer" "$l"; then
		fail "sanitizer report in $(basename "$l")"
		grep -A20 "Sanitizer\|runtime error" "$l" | head -40
	fi
done
grep -q "Sanitizer\|runtime error:" "$WORK"/rmr*.log || pass "no sanitizer reports"

if [ $FAIL -ne 0 ] && [ -n "${RMR_MULTI_KEEP:-}" ]; then
	cp -r "$WORK" "$RMR_MULTI_KEEP"
	echo "kept logs in $RMR_MULTI_KEEP"
fi
echo "=== Results: $PASS passed, $FAIL failed ==="
[ $FAIL -eq 0 ]
