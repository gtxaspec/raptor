#!/bin/sh
# Behavior suite for the overlays rod has rvd show and leave out, with the
# real rod and a stand-in for rvd. Runs in a private user, mount and network
# namespace (own /dev/shm, /run).
#
# Prerequisites: ./build-asan.sh (asan-out/rod), python3 and a TrueType font.
#
# Usage: ./tests/test-rod.sh

set -e

RAPTOR_DIR="$(cd "$(dirname "$0")/.." && pwd)"
OUT="${ROD_OUT:-$RAPTOR_DIR/asan-out}"

if [ ! -x "$OUT/rod" ]; then
    echo "ERROR: $OUT/rod missing -- run ./build-asan.sh first"
    exit 1
fi

if ! unshare -Urmn true 2>/dev/null; then
    echo "SKIP: unshare -Urmn unavailable (no unprivileged userns?)"
    exit 0
fi

ROD_TEST_FONT="$(find /usr/share/fonts -name '*.ttf' 2>/dev/null | sort | head -1)"
if [ -z "$ROD_TEST_FONT" ]; then
    echo "SKIP: no TrueType font under /usr/share/fonts"
    exit 0
fi
export ROD_TEST_FONT

WORK="${TMPDIR:-/tmp}/rod-suite.$$"
mkdir -p "$WORK"
trap 'rm -rf "$WORK"' EXIT

echo "=== rod overlay suite ==="
ROD_OUT="$OUT" ROD_TEST_WORK="$WORK" \
    unshare -Urmn sh -c '
mount -t tmpfs none /dev/shm && mount -t tmpfs none /run && mkdir -p /run/rss &&
exec timeout 120 python3 "$1"' sh "$RAPTOR_DIR/tests/rod_harness.py"
