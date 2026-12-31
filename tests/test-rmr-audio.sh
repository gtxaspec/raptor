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
# A killed rad leaves the file of its ring behind, and rmr attaches that again
# every few seconds. create_rings --audio-only, killed with SIGKILL, stands in
# for it. Checks: the dead ring's last frame is not taken for sound, the dead
# ring cuts no file and asks for no keyframe, a clip opened over it gets its
# first sound beside the picture once rad is back, and after rad comes back
# with another format no file has sound of two formats.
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
RAD_PID=
RMR_PID=

pass() { echo "  PASS  $1"; PASS=$((PASS + 1)); }
fail() { echo "  FAIL  $1"; FAIL=$((FAIL + 1)); }

stop_pid() { # pid -> its exit status
	[ -n "$1" ] || return 0
	kill "$1" 2> /dev/null
	wait "$1" 2> /dev/null
}
trap 'stop_pid "$RMR_PID"; stop_pid "$RINGS_PID"; stop_pid "$RAD_PID"' EXIT

conf() { # leg mode audio_enabled [segment_seconds]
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
segment_seconds = ${4:-600}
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

# The audio ring alone, from a producer of its own, as rad's is
rad() { # [codec]
	"$OUT/create_rings" --audio-only "$@" >> "$WORK/rad-$LEG.log" 2>&1 &
	RAD_PID=$!
}

rad_kill() { # the file of its ring stays in /dev/shm
	kill -9 "$RAD_PID"
	wait "$RAD_PID" 2> /dev/null
	RAD_PID=
}

# The next rad. The dead ring's file goes first: a ring made anew in that file
# while rmr has it attached is another fault, and not what these legs are for.
rad_back() { # [codec]
	rm -f /dev/shm/rss_ring_audio
	rad "$@"
}

# name [dead]: video and audio rings from two producers, then rmr, mode both;
# with "dead", rad is killed before rmr starts. A keyframe every 0.4 s, so that
# a file opens soon after it is asked for. These legs count files: the
# segments are a day long, and a leg waits when the day's boundary would fall
# inside it.
leg_rad() {
	local left=$((86400 - $(date +%s) % 86400))
	[ $left -gt 60 ] || sleep $left
	echo "--- $1 ---"
	LEG=$1
	rm -rf "${WORK:?}/$1" "$WORK/rad-$1.log"
	conf "$1" both true 86400
	"$OUT/create_rings" --no-audio --gop 10 --log-idr > "$WORK/rings-$1.log" 2>&1 &
	RINGS_PID=$!
	rad
	sleep 1
	[ -z "${2:-}" ] || rad_kill
	"$OUT/rmr" -c "$WORK/$1.conf" -f -d > "$WORK/rmr-$1.log" 2>&1 &
	RMR_PID=$!
}

leg_stop() { # -> rmr's exit status
	local rc
	stop_pid "$RMR_PID"
	rc=$?
	RMR_PID=
	stop_pid "$RINGS_PID"
	RINGS_PID=
	stop_pid "$RAD_PID"
	RAD_PID=
	rm -f /dev/shm/rss_ring_audio # what a killed producer left
	if grep -q "Sanitizer\|runtime error:" "$WORK/rmr-$LEG.log"; then
		fail "$LEG: sanitizer report"
		grep -A20 "Sanitizer\|runtime error" "$WORK/rmr-$LEG.log" | head -40
	fi
	return $rc
}

leg_end() {
	leg_stop && pass "$LEG: rmr exits cleanly" || fail "$LEG: rmr exit status"
}

# A leg that must act within a moment of rmr's, the two seconds for which it
# keeps a dead ring attached or closed, returns 2 when it came too late. That
# says nothing about rmr: the leg is run again, three times at most.
in_time() { # leg function
	local n
	for n in 1 2 3; do
		"$1"
		[ $? = 2 ] || return 0
		leg_stop || fail "$LEG: rmr exit status"
		echo "  note  $LEG: missed its moment (try $n)"
	done
	fail "$LEG: missed its moment three times: timing, not rmr"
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

wait_log() { # seconds pattern [count]: rmr has logged the line, count times
	for _ in $(seq $(($1 * 10))); do
		[ "$(grep -c "$2" "$WORK/rmr-$LEG.log")" -ge "${3:-1}" ] && return 0
		sleep 0.1
	done
	return 1
}

# in_window what from until: in rmr's log, after the first line with "from", a
# line with "what" comes before any with "until". Tells that the leg did what
# it set out to do at the moment it meant to.
in_window() {
	awk -v w="$1" -v f="$2" -v u="$3" '
		!on { on = index($0, f) > 0; next }
		index($0, u) { exit }
		index($0, w) { ok = 1; exit }
		END { exit !ok }' "$WORK/rmr-$LEG.log"
}

idrs() { grep -c "IDR requested" "$WORK/rings-$LEG.log"; }

# What makes rmr ask for a keyframe on a machine too slow for it: a ring that
# lapped it, a writer that fell behind. True when the leg had none of it.
no_idr_cause() {
	[ "$(st_get "d['dropped'] + d['frames_lost']")" = 0 ] && ! grep -q \
		"main loop stalled\|storage behind\|frame overwritten\|video ring active" \
		"$WORK/rmr-$LEG.log"
}

# "v_start v_end a_start a_end behind first" of a file, or "video only". behind
# is how far, reading the file from its start, the picture gets ahead of the
# sound; first is how far ahead of the first sound the picture before it is.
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
seen, behind, shown, first = 0.0, 0.0, 0.0, None
for pos, start, end, video in sorted([x + (True,) for x in v] + [x + (False,) for x in a]):
    if video:
        behind = max(behind, end - seen)
        shown = max(shown, end)
    else:
        seen = max(seen, end)
        if first is None:
            first = shown - start
print("%.2f %.2f %.2f %.2f %.2f %.2f" % (min(x[1] for x in v), max(x[2] for x in v),
                                         min(x[1] for x in a), max(x[2] for x in a), behind, first))'
}

# holds "file" "python condition over vs ve as_ ae behind first"
holds() {
	[ -n "$1" ] || return 1
	probe "$1" | python3 -c "
import sys
try:
    vs, ve, as_, ae, behind, first = map(float, sys.stdin.read().split())
except ValueError:
    sys.exit(1)
sys.exit(0 if $2 else 1)"
}

segments() { find "$WORK/$LEG" -path '*/clips' -prune -o -name '*.mp4' -print | sort; }
clips() { find "$WORK/$LEG/clips" -name '*.mp4' | sort; }
newest_clip() { clips | tail -1; }

# "codec rate sizes" of a file's audio track: every size its packets have. The
# producer's frames are all of one size, another for each codec.
audio_fmt() {
	ffprobe -v quiet -select_streams a:0 -show_entries stream=codec_name,sample_rate \
		-show_entries packet=size -of json "$1" |
		python3 -c '
import json, sys
d = json.load(sys.stdin)
s = (d.get("streams") or [{}])[0]
sizes = sorted({int(p["size"]) for p in d.get("packets", [])})
print(s.get("codec_name"), s.get("sample_rate"), ",".join(map(str, sizes)))'
}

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

rad_dead_at_start() {
	leg_rad rad-dead-at-start dead
	wait_for 15 "d['frames'] > 0" || fail "$LEG: not recording"
	ctl start > /dev/null # a clip, while rmr has the dead ring from its start
	wait_for 5 "d['tracks'][0]['clip'] != ''" || fail "$LEG: no clip opened"
	in_window "motion clip started" "audio: codec=" "audio ring idle" || return 2
	sleep 1
	ctl stop > /dev/null
	wait_for 5 "d['tracks'][0]['clip'] == ''" || fail "$LEG: clip still open"
	wait_log 8 "audio ring attached (late)" || fail "$LEG: rmr did not attach the dead ring"
	leg_end
	grep -q "audio ring live" "$WORK/rmr-$LEG.log" &&
		fail "a dead ring's last frame is taken for sound at startup" ||
		pass "a dead ring is no sound at startup"
	SOUND=
	for f in $(segments) $(clips); do
		[ "$(probe "$f")" = "video only" ] || SOUND="$SOUND $(basename "$f"): $(probe "$f")"
	done
	[ -z "$SOUND" ] && pass "and its last frame is in no file" ||
		fail "a dead ring's frame in a file:$SOUND"
	return 0
}
in_time rad_dead_at_start

rad_is_killed() {
	leg_rad rad-is-killed
	wait_for 15 "d['frames'] > 0" || fail "$LEG: not recording"
	sleep 3
	rad_kill
	wait_log 6 "audio ring idle" || fail "$LEG: rmr kept the dead ring"
	local idrs0 cause=
	idrs0=$(idrs)
	ctl pause > /dev/null # a new segment and a clip, opened while the ring is closed
	ctl resume > /dev/null
	ctl start > /dev/null
	wait_log 6 "audio ring attached (late)" || fail "$LEG: the dead ring was not attached again"
	in_window "recording segment:" "audio ring idle" "audio ring attached (late)" &&
		in_window "motion clip started" "audio ring idle" "audio ring attached (late)" ||
		return 2
	wait_log 12 "audio ring attached (late)" 3 || fail "$LEG: the dead ring was not attached again"
	sleep 1
	ctl stop > /dev/null
	wait_for 5 "d['tracks'][0]['clip'] == ''" || fail "$LEG: clip still open"
	sleep 0.5
	no_idr_cause || cause=yes
	idrs0=$(($(idrs) - idrs0))
	leg_end
	FILES="$(segments | wc -l) segments, $(clips | wc -l) clips"
	[ "$FILES" = "2 segments, 1 clips" ] && ! grep -q "audio arrived" "$WORK/rmr-$LEG.log" &&
		pass "a dead ring does not cut the recording" || fail "with a dead ring: $FILES"
	if [ "$idrs0" = 0 ]; then
		pass "nor asks for a keyframe"
	elif [ -n "$cause" ]; then
		echo "  note  $idrs0 keyframes asked for, rmr was behind: not judged"
	else
		fail "$idrs0 keyframes asked for while rad was down"
	fi
	return 0
}
in_time rad_is_killed

clip_while_rad_is_down() {
	leg_rad clip-while-rad-is-down
	wait_for 15 "d['frames'] > 0" || fail "$LEG: not recording"
	sleep 7
	rad_kill
	wait_log 8 "audio ring attached (late)" || fail "$LEG: rmr did not attach the dead ring"
	ctl start > /dev/null
	wait_for 5 "d['tracks'][0]['clip'] != ''" || fail "$LEG: no clip opened"
	in_window "motion clip started" "audio ring attached (late)" "audio ring idle" || return 2
	sleep 0.5
	rad_back # while rmr has the dead ring attached; after that is as good
	wait_log 12 "audio ring live" 2 || fail "$LEG: no sound from the new rad"
	sleep 4
	ctl stop > /dev/null
	wait_for 5 "d['tracks'][0]['clip'] == ''" || fail "$LEG: clip still open"
	sleep 0.5
	leg_end
	[ "$(clips | wc -l)" = 1 ] || fail "$LEG: $(clips | wc -l) clips"
	CLIP=$(newest_clip)
	holds "$CLIP" "ve > 9 and as_ > 7 and first < 1" &&
		pass "a clip's first sound after rad is back is beside its picture" ||
		fail "clip, first sound: $(probe "$CLIP")"
	holds "$CLIP" "abs(ve - ae) < 0.5" && pass "and ends with it" ||
		fail "clip, end of sound: $(probe "$CLIP")"
	return 0
}
in_time clip_while_rad_is_down

leg_rad rad-changes-format
wait_for 15 "d['frames'] > 0" || fail "$LEG: not recording"
sleep 7
ctl start > /dev/null
wait_for 5 "d['tracks'][0]['clip'] != ''" || fail "$LEG: no clip opened"
SEG=$(st_get "d['file']")
CLIP=$(st_get "d['tracks'][0]['clip']")
sleep 2
rad_kill
wait_log 6 "audio ring idle" || fail "$LEG: rmr kept the dead ring"
rad_back opus # while rmr has the ring closed; before that is as good
wait_for 10 "d['frames'] > 0 and d['file'] not in ('', '$SEG') and d['tracks'][0]['clip'] not in ('', '$CLIP')" &&
	pass "files with a track of the old format give way to new ones" ||
	fail "still in the files of the old format"
sleep 3
ctl stop > /dev/null
wait_for 5 "d['tracks'][0]['clip'] == ''" || fail "$LEG: clip still open"
sleep 0.5
leg_end
MIXED=
for f in $(segments) $(clips); do
	case "$(audio_fmt "$f")" in *,*) MIXED="$MIXED $(basename "$f"): $(audio_fmt "$f")" ;; esac
done
[ -z "$MIXED" ] && pass "no file has sound of two formats" || fail "two formats in one file:$MIXED"
[ "$(audio_fmt "$SEG") / $(audio_fmt "$CLIP")" = "pcm_s16be 16000 640 / pcm_s16be 16000 640" ] &&
	pass "the old files keep their format" ||
	fail "old files: $(audio_fmt "$SEG") / $(audio_fmt "$CLIP")"
NEW="$(audio_fmt "$(segments | tail -1)") / $(audio_fmt "$(newest_clip)")"
[ "$NEW" = "opus 48000 80 / opus 48000 80" ] && pass "the new files have the new one" ||
	fail "new files: $NEW"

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
