#!/bin/sh
# rvd restarts, cleanly and killed, under the daemons that read its rings:
# the client of each has to have its video again. Everything runs in a
# private user, mount and network namespace (own ports, /dev/shm, /run).
#
# Prerequisites: ./build-asan.sh (asan-out/rvd, rwd, rsr, rsp, rhd, rcd),
# ffprobe, openssl and python3; for rcd also ffmpeg.
#
# Usage: ./tests/test-video-restart.sh
#        VIDEO_ONLY=rwd,snap ./tests/test-video-restart.sh

set -e

RAPTOR_DIR="$(cd "$(dirname "$0")/.." && pwd)"
OUT="${VIDEO_OUT:-$RAPTOR_DIR/asan-out}"

for f in rvd rwd rsr rsp rhd rcd; do
    if [ ! -x "$OUT/$f" ]; then
        echo "ERROR: $OUT/$f missing -- run ./build-asan.sh first"
        exit 1
    fi
done

for t in ffprobe openssl python3; do
    if ! command -v "$t" > /dev/null; then
        echo "SKIP: no $t"
        exit 0
    fi
done

if ! unshare -Urmn true 2>/dev/null; then
    echo "SKIP: unshare -Urmn unavailable (no unprivileged userns?)"
    exit 0
fi

WORK="${TMPDIR:-/tmp}/video-suite.$$"
mkdir -p "$WORK"
trap 'rm -rf "$WORK"' EXIT

echo "=== rvd restarts under its readers ==="
VIDEO_OUT="$OUT" VIDEO_TEST_WORK="$WORK" \
    unshare -Urmn sh -c '
mount -t tmpfs none /dev/shm && mount -t tmpfs none /run && mkdir -p /run/rss &&
ip link set lo up && exec python3 "$1"' sh "$RAPTOR_DIR/tests/video_harness.py"
