#!/bin/sh
# End-to-end for the wedged-encoder recovery in rvd.
#
# RSS_MOCK_ENC_POLL_FAIL makes the mock HAL's enc_poll fail with immediate
# hard errors on stream0's channel after a short healthy window — the mock
# stand-in for the T41 live-fps wedge (channel stops delivering, enc_poll
# errors instantly, ring write_seq freezes, viewers go black until the
# channel is recreated).
#
# Scenario A ([rvd] enc_recovery = true, the default): the encoder thread
# trips the recovery flag, the frame-loop main thread recreates the channel
# through the same primitives a manual stream-restart runs, and frames
# reappear in the ring.
#
# Scenario B (enc_recovery = false): the wedge persists — warn only, no
# recovery, no new frames.
#
# Runs in a private user, mount and network namespace, same as
# test-rvd-extra.sh; run against the TSan build as well as the ASan one.
#
# Usage: ./tests/test-rvd-enc-recovery.sh

set -e

RAPTOR_DIR="$(cd "$(dirname "$0")/.." && pwd)"
OUT="${RVD_OUT:-$RAPTOR_DIR/asan-out}"

for f in rvd ringdump; do
    if [ ! -x "$OUT/$f" ]; then
        echo "ERROR: $OUT/$f missing -- run ./build-asan.sh first"
        exit 1
    fi
done

if ! unshare -Urmn true 2>/dev/null; then
    # No user namespaces (sandboxed CI, containers): run directly. The
    # caller's /dev/shm is then shared, so stale ring SHM from earlier
    # runs must go first — rss_ring_create reuses an existing mapping
    # rather than replacing it, and a stale main ring would masquerade
    # as "recovered frames". Only safe where no raptor daemons run.
    NO_NS=1
    for f in /dev/shm/rss_ring_main /dev/shm/rss_ring_sub /dev/shm/rss_ring_jpeg0 \
             /dev/shm/rss_ring_jpeg1 /dev/shm/rss_ring_audio /dev/shm/rss_ring_speaker \
             /run/rss/rvd.sock; do
        rm -f "$f" 2>/dev/null || true
    done
fi

if [ -z "$RVD_RECOV_INNER" ] && [ -z "${NO_NS:-}" ]; then
    RVD_RECOV_INNER=1 RVD_OUT="$OUT" exec unshare -Urmn sh -c '
mount -t tmpfs none /dev/shm && mount -t tmpfs none /run && mkdir -p /run/rss &&
exec sh "$0" "$@"' "$0" "$@"
fi

WORK="${TMPDIR:-/tmp}/rvd-recov.$$"
mkdir -p "$WORK"
PIDS=""
cleanup() {
    for p in $PIDS; do kill "$p" 2>/dev/null || true; done
    rm -rf "$WORK"
}
trap cleanup EXIT

PASS=0
FAIL=0
check() {
    name=$1
    shift
    if "$@"; then
        PASS=$((PASS + 1))
        echo "  ok   $name"
    else
        FAIL=$((FAIL + 1))
        echo "  FAIL $name"
    fi
}

start_rvd() {
    rec=$1
    cat > "$WORK/rvd.conf" <<EOF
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
gop = 50

[stream1]
width = 640
height = 360
fps = 25
bitrate = 500000
codec = h264

[rvd]
enc_recovery = $rec

[log]
level = debug
EOF
    ASAN_OPTIONS="abort_on_error=0:detect_leaks=1:log_path=$WORK/san" \
        TSAN_OPTIONS="log_path=$WORK/san" \
        "$OUT/rvd" -c "$WORK/rvd.conf" -f -d > "$WORK/rvd.log" 2>&1 &
    RVD=$!
    PIDS="$RVD"
    for _ in $(seq 1 100); do
        [ -e /dev/shm/rss_ring_main ] && break
        sleep 0.1
    done
}

stop_rvd() {
    kill "$RVD" 2>/dev/null || true
    wait "$RVD" 2>/dev/null || true
    PIDS=""
}

echo "=== scenario A: recovery enabled (default) ==="
# One-shot wedge on channel 0: 25 healthy polls (~1s of 25fps stream), then
# 100000 immediate hard failures (never self-heals; only a recreate fixes it).
RSS_MOCK_ENC_POLL_FAIL="0:25:100000" start_rvd true

# Wedge fires ~1s after stream start; thread trips at 20 consecutive
# failures, main loop recovers within its 100ms tick. Give it 8s, waiting
# for the completion line (implies every earlier step happened).
for _ in $(seq 1 80); do
    grep -q "stream-restart: channel 0 complete" "$WORK/rvd.log" && break
    sleep 0.1
done

check "encoder thread flagged the wedge" \
    grep -q "encoder wedged (20 consecutive poll failures)" "$WORK/rvd.log"
check "main thread ran the recovery" \
    grep -q "recovering wedged encoder channel" "$WORK/rvd.log"
check "channel recreate completed" \
    grep -q "stream-restart: channel 0 (jpeg=" "$WORK/rvd.log"
check "recovery completed" \
    grep -q "stream-restart: channel 0 complete" "$WORK/rvd.log"

# Frame-flow measurement: ringdump -f -s follows frames starting at the
# newest (skips ring history), so the count is live frames only. ringdump
# without -f prints just the header and exits.
frames=$(timeout 3 "$OUT/ringdump" main -f -s -n 1000 2>&1 >/dev/null | grep -c '^#') || true
check "frames flow after recovery ($frames frames)" [ "$frames" -ge 50 ]

stop_rvd
check "no sanitizer report (A)" sh -c "ls '$WORK'/san* >/dev/null 2>&1 && exit 1 || exit 0"
if ls "$WORK"/san* >/dev/null 2>&1; then
    cat "$WORK"/san* | head -80
fi
rm -f "$WORK"/san*

echo "=== scenario B: enc_recovery = false ==="
# Count large enough that the mock wedge never expires inside the test
# window — like the real wedge, it ends only if the channel is recreated.
RSS_MOCK_ENC_POLL_FAIL="0:25:2000000000" start_rvd false

# Wedge fires ~1s in; observe 6s of wedged operation.
sleep 7

if grep -q "recovering wedged encoder channel" "$WORK/rvd.log"; then
    check "no recovery when disabled" false
else
    check "no recovery when disabled" true
fi
check "warn-only signature still present" \
    grep -q "enc_poll failing (chn 0" "$WORK/rvd.log"
# Live-frame check with -f -s (follow from newest): a frozen writer never
# advances write_seq, so the follower gets nothing to print in the window.
frames=$(timeout 3 "$OUT/ringdump" main -f -s -n 1000 2>&1 >/dev/null | grep -c '^#') || true
check "ring stays frozen when disabled ($frames frames)" [ "$frames" -lt 10 ]

stop_rvd
check "no sanitizer report (B)" sh -c "ls '$WORK'/san* >/dev/null 2>&1 && exit 1 || exit 0"
if ls "$WORK"/san* >/dev/null 2>&1; then
    cat "$WORK"/san* | head -80
fi

echo
echo "$PASS checks passed, $FAIL failed"
[ "$FAIL" -eq 0 ]
