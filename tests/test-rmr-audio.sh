#!/bin/bash
#
# test-rmr-audio.sh -- rmr and an audio ring that comes late or goes away
#
# rad publishes its ring a moment after rmr starts, and again after every
# restart of its own. create_rings --hold-audio stands in for it: the ring
# exists only while a file does, and like rad's it is there before its
# stream parameters are. Checks: the first segment has sound, one opened
# without it ends at the next keyframe with no frame lost, a camera with
# [audio] off does not wait, and a motion clip has the sound of its
# pre-roll, beside its picture and never from before the ring went away. A
# clip already open when the ring comes is replaced by one with the track.
#
# Runs in a private user, mount and network namespace (own /dev/shm, /run).
# Requires: asan-out (./build-asan.sh), python3, ffprobe.
#
# Usage: ./tests/test-rmr-audio.sh

set -u
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
RAPTOR_DIR="$(dirname "$SCRIPT_DIR")"
OUT="${RMR_OUT:-$RAPTOR_DIR/asan-out}"

if [ -z "${RMR_AUDIO_NS:-}" ]; then
	for t in python3 ffprobe; do
		if ! command -v "$t" > /dev/null; then
			echo "SKIP: $t not installed"
			exit 0
		fi
	done
	for b in create_rings rmr raptorctl; do
		if [ ! -x "$OUT/$b" ]; then
			echo "ERROR: $OUT/$b missing -- run ./build-asan.sh first"
			exit 1
		fi
	done
	if ! unshare -Urmn true 2> /dev/null; then
		echo "SKIP: unshare -Urmn unavailable (no unprivileged userns?)"
		exit 0
	fi
	WORK=$(mktemp -d "${TMPDIR:-/tmp}/test-rmr-audio.XXXXXX")
	trap 'rm -rf "${WORK:?}"' EXIT
	export RMR_AUDIO_NS=1 WORK
	unshare -Urmn sh -c 'mount -t tmpfs none /dev/shm && mount -t tmpfs none /run &&
		mkdir -p /run/rss && exec bash "$0"' "$SCRIPT_DIR/$(basename "$0")"
	exit
fi

PASS=0
FAIL=0
RINGS_PID=
RMR_PID=

pass() { echo "  PASS  $1"; PASS=$((PASS + 1)); }
fail() { echo "  FAIL  $1"; FAIL=$((FAIL + 1)); }

stop_pid() { # pid -> its exit status
	[ -n "$1" ] || return 0
	kill "$1" 2> /dev/null
	wait "$1" 2> /dev/null
}
trap 'stop_pid "$RMR_PID"; stop_pid "$RINGS_PID"' EXIT

conf() { # leg mode audio_enabled
	mkdir -p "$WORK/$1/clips"
	cat > "$WORK/$1.conf" << EOF
[audio]
enabled = $3

[recording]
enabled = true
audio = true
mode = $2
stream = 0
storage_path = $WORK/$1
segment_seconds = 600
prebuffer_sec = 5
clip_length_sec = 60

[log]
level = debug
EOF
}

leg() { # name mode audio_enabled: fresh rings without audio, then rmr
	echo "--- $1 ---"
	LEG=$1
	AUDIO="$WORK/$1.audio"
	conf "$1" "$2" "$3"
	"$OUT/create_rings" --hold-audio "$AUDIO" > "$WORK/rings-$1.log" 2>&1 &
	RINGS_PID=$!
	sleep 1
	"$OUT/rmr" -c "$WORK/$1.conf" -f -d > "$WORK/rmr-$1.log" 2>&1 &
	RMR_PID=$!
}

leg_end() {
	stop_pid "$RMR_PID" && pass "$LEG: rmr exits cleanly" || fail "$LEG: rmr exit status"
	RMR_PID=
	stop_pid "$RINGS_PID"
	RINGS_PID=
	if grep -q "Sanitizer\|runtime error:" "$WORK/rmr-$LEG.log"; then
		fail "$LEG: sanitizer report"
		grep -A20 "Sanitizer\|runtime error" "$WORK/rmr-$LEG.log" | head -40
	fi
}

ctl() { "$OUT/raptorctl" -j "{\"daemon\":\"rmr\",\"cmd\":\"$1\"}" 2> /dev/null; }

st_get() { # python expression over d
	ctl status | python3 -c "
import json, sys
try:
    d = json.load(sys.stdin)
    print($1)
except Exception:
    print('')" 2> /dev/null
}

wait_for() { # seconds python-condition
	for _ in $(seq $(($1 * 10))); do
		[ "$(st_get "$2")" = "True" ] && return 0
		sleep 0.1
	done
	return 1
}

wait_log() { # seconds pattern
	for _ in $(seq $(($1 * 10))); do
		grep -q "$2" "$WORK/rmr-$LEG.log" && return 0
		sleep 0.1
	done
	return 1
}

# "v_start v_end a_start a_end behind" of a file, or "video only". behind is
# how far, reading the file from its start, the picture gets ahead of the sound.
probe() {
	ffprobe -v quiet -show_entries stream=index,codec_type \
		-show_entries packet=stream_index,pts_time,duration_time,pos -of json "$1" |
		python3 -c '
import json, sys
d = json.load(sys.stdin)
kind = {s["index"]: s["codec_type"] for s in d["streams"]}
pk = {"video": [], "audio": []}
for p in d["packets"]:
    t = float(p["pts_time"])
    pk[kind[p["stream_index"]]].append((int(p["pos"]), t, t + float(p.get("duration_time", 0))))
v, a = pk["video"], pk["audio"]
if "audio" not in kind.values() or not a:
    print("video only")
    sys.exit()
seen, behind = 0.0, 0.0
for pos, start, end, video in sorted([x + (True,) for x in v] + [x + (False,) for x in a]):
    if video:
        behind = max(behind, end - seen)
    else:
        seen = max(seen, end)
print("%.2f %.2f %.2f %.2f %.2f" % (min(x[1] for x in v), max(x[2] for x in v),
                                    min(x[1] for x in a), max(x[2] for x in a), behind))'
}

# holds "file" "python condition over vs ve as_ ae behind"
holds() {
	[ -n "$1" ] || return 1
	probe "$1" | python3 -c "
import sys
try:
    vs, ve, as_, ae, behind = map(float, sys.stdin.read().split())
except ValueError:
    sys.exit(1)
sys.exit(0 if $2 else 1)"
}

segments() { find "$WORK/$LEG" -path '*/clips' -prune -o -name '*.mp4' -print | sort; }
newest_clip() { find "$WORK/$LEG/clips" -name '*.mp4' | sort | tail -1; }

make_clip() { # seconds: records one and waits until it is closed
	ctl start > /dev/null
	wait_for 5 "d['tracks'][0]['clip'] != ''" || fail "$LEG: no clip opened"
	sleep "$1"
	ctl stop > /dev/null
	wait_for 5 "d['tracks'][0]['clip'] == ''" || fail "$LEG: clip still open"
	sleep 0.5
}

leg started-before-rad continuous true
sleep 1
touch "$AUDIO"
wait_for 10 "d['frames'] > 100" || fail "$LEG: not recording"
leg_end
FIRST=$(segments | head -1)
holds "$FIRST" "as_ < 0.2 and abs(ve - ae) < 0.5" &&
	pass "the first segment has its sound" ||
	fail "first segment: $(probe "$FIRST")"

leg rad-comes-later both true
wait_for 15 "d['frames'] > 0" && pass "recording starts without the ring" || fail "$LEG: not recording"
touch "$AUDIO"
wait_for 10 "len(d['file']) > 0 and d['frames'] > 0 and '$(st_get "d['file']")' != d['file']" &&
	pass "the silent segment gives way to a new one" || fail "still in the silent segment"
sleep 7 # a full pre-roll
[ "$(st_get "[d['dropped'], d['frames_lost']]")" = "[0, 0]" ] &&
	pass "no frame lost at the change" || fail "frames lost: $(ctl status)"
make_clip 2
leg_end
[ "$(probe "$(segments | head -1)")" = "video only" ] && pass "the first segment is video only" ||
	fail "first segment: $(probe "$(segments | head -1)")"
holds "$(segments | tail -1)" "as_ < 0.2 and abs(ve - ae) < 0.5" &&
	pass "the next segment has its sound" || fail "next segment: $(probe "$(segments | tail -1)")"
CLIP=$(newest_clip)
holds "$CLIP" "ve > 5 and as_ < 0.2 and abs(ve - ae) < 0.5" &&
	pass "the clip has sound from its first picture" || fail "clip: $(probe "$CLIP")"
holds "$CLIP" "behind < 3" && pass "the pre-roll's sound is beside its picture" ||
	fail "clip, picture ahead of the sound: $(probe "$CLIP")"

leg rad-restarts both true
touch "$AUDIO"
wait_for 15 "d['frames'] > 0" || fail "$LEG: not recording"
sleep 7
rm "$AUDIO"
wait_log 6 "audio ring idle" || fail "$LEG: rmr kept the dead ring"
sleep 1
touch "$AUDIO"
wait_log 6 "audio ring attached (late)" || fail "$LEG: rmr did not find the new ring"
make_clip 3
leg_end
CLIP=$(newest_clip)
holds "$CLIP" "as_ > 2 and abs(ve - ae) < 0.5" &&
	pass "no sound from before the restart in the pre-roll" || fail "clip: $(probe "$CLIP")"

leg clip-before-rad both true
wait_for 15 "d['frames'] > 0" || fail "$LEG: not recording"
sleep 4
ctl start > /dev/null
wait_for 5 "d['tracks'][0]['clip'] != ''" || fail "$LEG: no clip opened"
CLIP=$(st_get "d['tracks'][0]['clip']")
sleep 2
touch "$AUDIO"
wait_for 10 "d['tracks'][0]['clip'] not in ('', '$CLIP')" &&
	pass "the silent clip gives way to a new one" || fail "still in the silent clip"
sleep 3
ctl stop > /dev/null
wait_for 5 "d['tracks'][0]['clip'] == ''" || fail "$LEG: clip still open"
sleep 0.5
leg_end
[ "$(probe "$CLIP")" = "video only" ] && pass "the first clip is video only" ||
	fail "first clip: $(probe "$CLIP")"
CLIP=$(newest_clip)
holds "$CLIP" "ve > 5 and as_ > 2 and abs(ve - ae) < 0.5" &&
	pass "the new clip has the pre-roll again, and sound from when it came" ||
	fail "new clip: $(probe "$CLIP")"

leg audio-off continuous false
T0=$(date +%s%N)
wait_for 10 "d['frames'] > 0" || fail "$LEG: not recording"
MS=$((($(date +%s%N) - T0) / 1000000))
[ $MS -lt 4000 ] && pass "no wait with [audio] off ($MS ms)" || fail "started after $MS ms with [audio] off"
leg_end

if [ $FAIL -ne 0 ] && [ -n "${RMR_AUDIO_KEEP:-}" ]; then
	cp -r "$WORK" "$RMR_AUDIO_KEEP"
	echo "kept logs in $RMR_AUDIO_KEEP"
fi
echo "=== Results: $PASS passed, $FAIL failed ==="
[ $FAIL -eq 0 ]
