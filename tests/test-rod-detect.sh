#!/bin/sh
# The detection overlay's memory and pictures, with the real rod and a stand-in
# for rvd. Runs in a private user, mount and network namespace (own /dev/shm, /run).
#
# Prerequisites: ./build-asan.sh (asan-out/rod), python3 and a TrueType font.
#
# Usage: ./tests/test-rod-detect.sh

set -e

RAPTOR_DIR="$(cd "$(dirname "$0")/.." && pwd)"
ROD_BIN="${ROD_BIN:-$RAPTOR_DIR/asan-out/rod}"

if [ ! -x "$ROD_BIN" ]; then
    echo "ERROR: $ROD_BIN missing -- run ./build-asan.sh first"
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

WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT
export ROD_BIN ROD_TEST_FONT WORK

echo "=== rod detection overlay suite ==="
for case in tmpfs ramfs own two; do
    rm -f "$WORK"/*
    unshare -Urmn sh -c '
[ "$2" = ramfs ] && fs=ramfs || fs=tmpfs
mount -t $fs -o size=8m none /dev/shm && mount -t tmpfs none /run && mkdir -p /run/rss &&
exec timeout 120 python3 -B "$1" "$2"' sh "$RAPTOR_DIR/tests/rod_detect_harness.py" "$case"
done
