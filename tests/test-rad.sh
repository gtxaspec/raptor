#!/bin/sh
# Behavioral tests of rad's speaker playback loop: the real rad on the mock
# HAL, fed by ao_producer, with the frames that reach ao_send_frame counted.
#
# Prerequisites: ./build-asan.sh (asan-out/rad, asan-out/ao_producer)
#
# Usage:
#   ./tests/test-rad.sh

set -e

RAPTOR_DIR="$(cd "$(dirname "$0")/.." && pwd)"
OUT="$RAPTOR_DIR/asan-out"
WORK="${TMPDIR:-/tmp}/rad-test.$$"
COUNT_FILE="$WORK/ao_count"
RAD_LOG="$WORK/rad.log"
PRODUCER_LOG="$WORK/producer.log"
FRAMES=50
PASS=0
FAIL=0
rad_pid=""
producer_pid=""

for bin in rad ao_producer; do
    if [ ! -x "$OUT/$bin" ]; then
        echo "ERROR: $OUT/$bin missing -- run ./build-asan.sh first"
        exit 1
    fi
done

if [ -e /dev/shm/rss_ring_speaker ]; then
    echo "ERROR: /dev/shm/rss_ring_speaker already exists -- another producer running?"
    exit 1
fi

mkdir -p /var/run/rss 2> /dev/null || { sudo mkdir -p /var/run/rss && sudo chmod 1777 /var/run/rss; }
rm -f /var/run/rss/rad.pid /var/run/rss/rad.sock
mkdir -p "$WORK"

cat > "$WORK/rad.conf" << 'CONF'
[audio]
enabled = true
sample_rate = 16000
codec = l16
ao_enabled = true
CONF

ok() {
    PASS=$((PASS + 1))
    echo "  ok    $1"
}

bad() {
    FAIL=$((FAIL + 1))
    echo "  FAIL  $1"
}

stop_daemons() {
    for pid in $producer_pid $rad_pid; do
        kill "$pid" 2> /dev/null || true
        wait "$pid" 2> /dev/null || true
    done
    producer_pid=""
    rad_pid=""
}

cleanup() {
    stop_daemons
    rm -rf "$WORK"
}
trap cleanup EXIT

start_rad() {
    rm -f "$COUNT_FILE" "$RAD_LOG"
    RAPTOR_MOCK_AO_COUNT_FILE="$COUNT_FILE" \
        "$OUT/rad" -c "$WORK/rad.conf" -f -d > "$RAD_LOG" 2>&1 &
    rad_pid=$!
}

# start_producer <once|finished|recreate>
start_producer() {
    "$OUT/ao_producer" "$1" "$FRAMES" > "$PRODUCER_LOG" 2>&1 &
    producer_pid=$!
}

# wait_producer_log <text>: up to 30 s
wait_producer_log() {
    i=0
    while ! grep -q "$1" "$PRODUCER_LOG"; do
        i=$((i + 1))
        [ "$i" -lt 300 ] || return 1
        sleep 0.1
    done
}

# Frames that reached the speaker so far
played() {
    cat "$COUNT_FILE" 2> /dev/null || echo 0
}

# Stop rad and the producer, and fail the leg on a sanitizer report
end_leg() {
    stop_daemons
    if grep -q "Sanitizer" "$RAD_LOG"; then
        bad "rad ran clean under the sanitizer"
        grep -A20 "Sanitizer" "$RAD_LOG" | head -40
    fi
}

# A producer recreates "speaker" while rad is attached: rad has to reopen it,
# play the new ring's frames and stop reporting the old mapping's overflow.

echo "=== rad playback: speaker ring recreated under rad ==="

start_rad
start_producer recreate

if wait_producer_log "recreated ring: published"; then
    ok "producer published to both rings"
else
    bad "producer published to both rings"
fi

if grep -q "^recreated ring: reader" "$PRODUCER_LOG"; then
    ok "rad reopened the recreated ring"
else
    bad "rad reopened the recreated ring"
fi

sleep 0.5
n=$(played)
if [ "$n" -ge $((2 * FRAMES)) ]; then
    ok "frames of both rings were played ($n)"
else
    bad "frames of both rings were played ($n of $((2 * FRAMES)))"
fi

before=$(grep -c "ao ring_read: -75" "$RAD_LOG") || true
sleep 1
after=$(grep -c "ao ring_read: -75" "$RAD_LOG") || true
if [ "$before" = "$after" ]; then
    ok "no more -75 lines ($after in all)"
else
    bad "-75 lines keep coming ($before, one second later $after)"
fi

end_leg

# A ring whose producer has stopped is left in place: rad stays attached to
# it, neither reopening it nor playing its last frame again.

echo "=== rad playback: finished speaker ring left alone ==="

start_rad
start_producer once

if wait_producer_log "first ring: published"; then
    ok "producer published $FRAMES frames"
else
    bad "producer published $FRAMES frames"
fi

sleep 0.3
first=$(played)
connects=$(grep -c "speaker ring connected" "$RAD_LOG") || true
sleep 3
later=$(played)
reconnects=$(($(grep -c "speaker ring connected" "$RAD_LOG") - connects))

# The producer waits for rad to attach, so every frame is played, once
if [ "$first" -le "$FRAMES" ] && [ "$first" -gt 0 ]; then
    ok "frames played once ($first of $FRAMES)"
else
    bad "frames played once ($first of $FRAMES)"
fi

if [ "$later" = "$first" ]; then
    ok "nothing played from the idle ring ($later after 3 s)"
else
    bad "idle ring replays ($first, 3 s later $later)"
fi

# One ring, one attach: not one every 500 ms
if [ "$connects" -eq 1 ] && [ "$reconnects" -eq 0 ]; then
    ok "rad stayed attached to the quiet ring"
else
    bad "rad reattached to the quiet ring ($connects attaches, $reconnects more in 3 s)"
fi

# Staying attached must end with the ring: its producer goes (and unlinks
# it), a new one creates the next
kill "$producer_pid"
wait "$producer_pid" || true
start_producer once
if wait_producer_log "first ring: published" && grep -q "^first ring: reader" "$PRODUCER_LOG"; then
    ok "rad left the unlinked ring for the new one"
else
    bad "rad left the unlinked ring for the new one"
fi
sleep 0.5
n=$(played)
if [ "$n" -ge $((2 * FRAMES)) ]; then
    ok "the new ring was played ($n in all)"
else
    bad "the new ring was played ($n of $((2 * FRAMES)) in all)"
fi

end_leg

# -- A ring that finished before rad came --
#
# Its newest frame is old audio: rad must not start with it.

echo "=== rad playback: speaker ring finished before rad started ==="

start_producer finished
if wait_producer_log "first ring: published"; then
    ok "producer published $FRAMES frames with no reader"
else
    bad "producer published $FRAMES frames with no reader"
fi
start_rad
i=0
while ! grep -q "speaker ring connected" "$RAD_LOG" && [ "$i" -lt 100 ]; do
    i=$((i + 1))
    sleep 0.1
done
sleep 1
n=$(played)
if grep -q "speaker ring connected" "$RAD_LOG" && [ "$n" -eq 0 ]; then
    ok "nothing played from the finished ring"
else
    bad "old audio played from the finished ring ($n frames)"
fi

end_leg

echo "rad suite: $PASS passed, $FAIL failed"
[ "$FAIL" -eq 0 ]
