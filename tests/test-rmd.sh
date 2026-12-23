#!/bin/bash
#
# test-rmd.sh -- rmd between a detector and rmr, both stand-ins
#
# tests/fake_rmd_peers.py answers for rai and rmr. The test checks that an
# object in view reaches rmr as an event, that a detector or an rmr that does
# not answer holds rmd up no longer than one command, and that a stop ends the
# recording before anything else.
#
# Requires: asan-out (./build-asan.sh), python3.

set -u
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
RAPTOR_DIR="$(dirname "$SCRIPT_DIR")"
OUT="$RAPTOR_DIR/asan-out"
WORK=$(mktemp -d /tmp/test-rmd.XXXXXX)
PASS=0
FAIL=0
PEERS=""
RMD=""

check() { # what, command...
	local what=$1
	shift
	if "$@"; then
		echo "  PASS  $what"
		PASS=$((PASS + 1))
	else
		echo "  FAIL  $what"
		FAIL=$((FAIL + 1))
		tail -n 5 "$WORK/log" | cut -c1-200
	fi
}

cleanup() {
	[ -n "$RMD" ] && kill "$RMD" 2> /dev/null
	[ -n "$PEERS" ] && kill "$PEERS" 2> /dev/null
	wait 2> /dev/null
	rm -f /var/run/rss/rai.sock /var/run/rss/rmr.sock
	rm -rf "${WORK:?}"
}
trap cleanup EXIT

if ! command -v python3 > /dev/null; then
	echo "test-rmd: python3 not installed, skipping"
	exit 0
fi
if [ ! -x "$OUT/rmd" ]; then
	echo "test-rmd: run ./build-asan.sh first"
	exit 1
fi

mkdir -p /var/run/rss 2> /dev/null || { sudo mkdir -p /var/run/rss && sudo chmod 1777 /var/run/rss; }
rm -f /var/run/rss/rmd.pid /var/run/rss/rmd.sock

cat > "$WORK/raptor.conf" << EOF
[motion]
enabled = true
algorithm = ring
poll_interval_ms = 200
alert_classes = person
zone0 = 50,0 100,0 100,100 50,100
zone0_name = gate 1
[rai]
enabled = true
EOF

start_rmd() {
	"$OUT/rmd" -c "$WORK/raptor.conf" -f -d > "$WORK/rmd.out" 2>&1 &
	RMD=$!
	sleep 1.5
}

stop_rmd() { # sets TOOK, milliseconds
	local t0
	t0=$(date +%s%3N)
	RC=127
	kill "$RMD" && wait "$RMD" && RC=0
	TOOK=$(($(date +%s%3N) - t0))
	RMD=""
}

boxes() { # line...
	printf '%s\n' "$@" > "$WORK/boxes.new"
	mv "$WORK/boxes.new" "$WORK/boxes"
}

events() { grep -c ' rmr .*"cmd": *"event"' "$WORK/log"; }

# the longest time without a poll, up to now, milliseconds
gap() {
	awk -v now="$(python3 -c 'import time; print(time.monotonic())')" '
		/ rai .*ivs-status/ { if (t && $1 - t > m) m = $1 - t; t = $1 }
		END { if (t && now - t > m) m = now - t; printf "%d\n", m * 1000 }' "$WORK/log"
}

boxes
python3 "$SCRIPT_DIR/fake_rmd_peers.py" "$WORK" &
PEERS=$!
sleep 0.5

echo "--- an object in view"
start_rmd
boxes "0:person:600:800:400" "1:car:0:200:400"
sleep 1
stop_rmd
check "rmd stops, with no sanitizer report ($RC)" test "$RC" -eq 0
check "a person in a zone is an alert" \
	grep -qE '"event": *"alert".*"value": *90,"class": *"person","zone": *\["gate 1"\]' "$WORK/log"
check "a car in none is a detect" grep -qE '"event": *"detect".*"class": *"car"}' "$WORK/log"
check "one event each ($(events))" test "$(events)" -eq 2
check "the recording is stopped before the events" \
	awk '/"stop"/ && !e { s = 1 } /"event"/ { e = 1 } END { exit !(s && e) }' "$WORK/log"

echo "--- objects with a number"
boxes
: > "$WORK/log"
start_rmd
boxes 0:person:600:800:400:4 0:person:0:200:400:5 0:person:0:200:400:0
sleep 1
stop_rmd
check "two people are two events ($(events))" test "$(events)" -eq 2
check "each with its number" \
	awk '/"event".*"id": *4,/ { a = 1 } /"event".*"id": *5}/ { b = 1 } END { exit !(a && b) }' "$WORK/log"

echo "--- rmr does not answer"
boxes
: > "$WORK/log"
start_rmd
boxes 0:a:0:9:9 1:b:0:9:9 2:c:0:9:9 3:d:0:9:9 4:e:0:9:9 5:f:0:9:9
sleep 0.6
boxes
sleep 2
touch "$WORK/deaf"
sleep 11
G=$(gap)
check "six events that end at once hold a poll up for one command ($G ms)" test "$G" -gt 0 -a "$G" -lt 1800
rm "$WORK/deaf"
sleep 1.5
check "the rest goes out when rmr is back ($(events))" test "$(events)" -eq 6
boxes 0:a:0:9:9 1:b:0:9:9 2:c:0:9:9 3:d:0:9:9
sleep 1
touch "$WORK/deaf"
stop_rmd
# two seconds for the recording and one for an event; four events alone would be four
check "a stop takes no longer for four events than for one ($TOOK ms)" test "$TOOK" -lt 3900
check "it says that all four are lost" grep -q "4 event(s) lost" "$WORK/rmd.out"
rm "$WORK/deaf"

echo "--- the detector does not answer"
rm "$WORK/boxes"
: > "$WORK/log"
start_rmd
sleep 3
check "it is asked once a poll" \
	test "$(grep -c ivs-status "$WORK/log")" -ge 2 -a "$(grep -c ivs-detections "$WORK/log")" -eq 0
stop_rmd

echo
echo "test-rmd: $PASS passed, $FAIL failed"
[ "$FAIL" -eq 0 ]
