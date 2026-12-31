#!/bin/sh
# rad restarts, cleanly and after a kill, under each daemon that reads its
# audio ring (rwd, rmr, rsr, rsp, rac): the sound has to come back by itself.
# Everything runs in a private user, mount and network namespace (own ports,
# /dev/shm, /run).
#
# Prerequisites: ./build-asan.sh, openssl, python3 and ffprobe (with SRT).
#
# Usage: ./tests/test-audio-restart.sh [reader...]

set -e

RAPTOR_DIR="$(cd "$(dirname "$0")/.." && pwd)"
OUT="${AUDIO_OUT:-$RAPTOR_DIR/asan-out}"

for f in rwd rmr rsr rsp rac create_rings; do
    if [ ! -x "$OUT/$f" ]; then
        echo "ERROR: $OUT/$f missing -- run ./build-asan.sh first"
        exit 1
    fi
done

if ! unshare -Urmn true 2>/dev/null; then
    echo "SKIP: unshare -Urmn unavailable (no unprivileged userns?)"
    exit 0
fi

WORK="$(mktemp -d "${TMPDIR:-/tmp}/audio-restart.XXXXXX")"
trap 'rm -rf "$WORK"' EXIT

echo "=== audio across a restart of rad ==="
AUDIO_OUT="$OUT" AUDIO_TEST_WORK="$WORK" \
    unshare -Urmn sh -c '
mount -t tmpfs none /dev/shm && mount -t tmpfs none /run && mkdir -p /run/rss &&
ip link set lo up && exec timeout 600 python3 "$@"' sh "$RAPTOR_DIR/tests/audio_harness.py" "$@"
