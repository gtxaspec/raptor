#!/bin/sh
# Privacy across restarts: rvd, rad and rod on the mock HAL are killed and
# started again while privacy is on, as S31raptor does after a crash and on a
# restart. Runs in a private user, mount and network namespace.
#
# Prerequisites: ./build-asan.sh
#
# Usage: ./tests/test-privacy.sh

set -e

RAPTOR_DIR="$(cd "$(dirname "$0")/.." && pwd)"
OUT="${RVD_OUT:-$RAPTOR_DIR/asan-out}"

for f in rvd rad rod raptorctl ringdump; do
    if [ ! -x "$OUT/$f" ]; then
        echo "ERROR: $OUT/$f missing -- run ./build-asan.sh first"
        exit 1
    fi
done

if ! unshare -Urmn true 2>/dev/null; then
    echo "SKIP: unshare -Urmn unavailable (no unprivileged userns?)"
    exit 0
fi

if [ -z "$PRIVACY_INNER" ]; then
    PRIVACY_INNER=1 RVD_OUT="$OUT" exec unshare -Urmn sh -c '
mount -t tmpfs none /dev/shm && mount -t tmpfs none /run && mkdir -p /run/rss &&
exec sh "$0"' "$0"
fi

WORK="${TMPDIR:-/tmp}/rss-privacy.$$"
mkdir -p "$WORK"
RVD="" RAD="" ROD="" DONE=""
cleanup() {
    for p in $RVD $RAD $ROD; do kill "$p" 2>/dev/null || true; done
    wait
    if [ -z "$DONE" ]; then
        echo "privacy: ended early, after the last check above"
        head -60 "$WORK"/san* 2>/dev/null || true
    fi
    rm -rf "$WORK"
}
trap cleanup EXIT

# rod does not start without a font
FONT=$(find /usr/share/fonts -name '*.ttf' 2>/dev/null | head -n 1)

cat > "$WORK/raptor.conf" <<EOF
[sensor]
model = gc2053
name = gc2053
i2c_addr = 0x37

[stream0]
width = 1920
height = 1080

[stream1]
enabled = true
width = 640
height = 360

[audio]
enabled = true
codec = l16
sample_rate = 16000

[audio2]
codec = l16

[stream2]
enabled = true
ring = aux
width = 1280
height = 720

[osd]
enabled = true
font = $FONT

[log]
level = debug
EOF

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
not() { ! "$@"; }

export ASAN_OPTIONS="abort_on_error=0:detect_leaks=1:log_path=$WORK/san"
export TSAN_OPTIONS="log_path=$WORK/san"
export RSS_MOCK_TONE=1 # the microphone hears something
export RSS_MOCK_FRAMESOURCE=1 RSS_MOCK_TRACE_COVER=1

# "-k": under ASan a TERM that meets the leak check at a program's end can hang it for
# good on a busy machine
ctl() { timeout -k 2 20 "$OUT/raptorctl" "$@" 2>/dev/null; }
wait_for() {
    n=0
    while [ $n -lt 100 ]; do
        "$@" > /dev/null 2>&1 && return 0
        n=$((n + 1))
        sleep 0.1
    done
    echo "  (gave up on: $*)"
}
start_rvd() {
    "$OUT/rvd" -c "$WORK/raptor.conf" -f -d > "$WORK/rvd.log" 2>&1 &
    RVD=$!
    wait_for ctl rvd status
}
start_rad() {
    "$OUT/rad" -c "$WORK/raptor.conf" -f -d > "$WORK/rad.log" 2>&1 &
    RAD=$!
    wait_for ctl rad status
}
start_rod() {
    "$OUT/rod" -c "$WORK/raptor.conf" -f -d > "$WORK/rod.log" 2>&1 &
    ROD=$!
    wait_for ctl rod elements
}
# As after a crash: what the daemon left behind is still there
crash() {
    kill -9 "$1" 2>/dev/null || true
    wait "$1" 2>/dev/null || true
}
restart_rvd() { crash "$RVD"; start_rvd; }
restart_rad() { crash "$RAD"; rm -f /dev/shm/rss_ring_audio; start_rad; }
# Without its overlay files, as after S31raptor's stop: rvd has them mapped, and dies if it
# reads one that the new rod has just cut to nothing
restart_rod() { crash "$ROD"; rm -f /dev/shm/rss_osd_*; start_rod; }

# What the encoder of main (0) or sub (1) started under, in rvd's last run
covered() { grep -q "mock: encoder $1 starts covered" "$WORK/rvd.log"; }
# A restart of rvd with the first three frames of main and of its snapshots. The readers
# are there before the rings: a first frame does not stay in them for long.
first_frames() {
    OUT="$OUT" timeout -k 2 20 sh -c 'until "$OUT/ringdump" "$0" -f -d -n 3; do sleep 0.01; done' "$1" \
        > "$WORK/first.$1" 2>/dev/null
}
restart_rvd_watched() {
    crash "$RVD"
    rm -f /dev/shm/rss_ring_main /dev/shm/rss_ring_jpeg0
    first_frames main &
    r1=$!
    first_frames jpeg0 &
    r2=$!
    start_rvd
    wait "$r1" "$r2" || true
}
# The scene is in them: the mock fills those of main with 0xAB and 0xCD, and puts one
# 0xAB in a snapshot
scene_first() {
    [ -s "$WORK/first.$1" ] || { echo "  (no frame at all)"; return 2; }
    [ "$(LC_ALL=C tr -cd '\253\315' < "$WORK/first.$1" | wc -c)" -gt "$2" ]
}
no_scene_first() { scene_first "$@" && return 1; [ $? -eq 1 ]; }
key_first() { [ "$(od -An -tx1 -N5 "$WORK/first.main" | tr -d ' ')" = 0000000167 ]; } # an SPS
# [stream2] has no OSD group: while it is private its encoder rests, whoever reads
extra_runs() {
    timeout -k 2 5 "$OUT/ringdump" aux -f -n 3 2>&1 | grep -q 'len='
}
muted() { ctl rad status | grep -q '"muted":true'; }
# Half a second of audio has a sample other than 0. From the oldest frame in the
# ring, which after a restart is the first one ever sent; "-s" is from now on.
heard() {
    timeout -k 2 10 "$OUT/ringdump" "${RING:-audio}" -d -n 25 $1 > "$WORK/pcm" 2>/dev/null || true
    [ -s "$WORK/pcm" ] || { echo "  (no audio at all)"; return 2; }
    [ "$(tr -d '\0' < "$WORK/pcm" | wc -c)" -gt 0 ]
}
silent() { heard $1 && return 1; [ $? -eq 1 ]; }
text_visible() {
    ctl rod elements | tr '{' '\n' | grep '"name":"privacy"' | grep -q '"visible":true'
}

echo "=== privacy across restarts ==="
start_rvd
start_rad
[ -z "$FONT" ] || start_rod
check "main and sub start open at first" not covered '[01]'
check "the extra stream runs" extra_runs
check "the microphone is heard" heard
RING=audio2 check "and in audio2" heard -s

ctl rod privacy on > /dev/null
sleep 0.2
check "privacy mutes the microphone" silent -s
RING=audio2 check "and audio2" silent -s

restart_rvd
check "main starts covered after rvd was killed" covered 0
check "sub starts covered after rvd was killed" covered 1
check "the extra stream rests after rvd was killed" not extra_runs

restart_rad
check "rad says muted after it was killed" muted
check "the microphone is silent after rad was killed" silent
ctl rad audio-restart > /dev/null
check "the microphone is silent after audio-restart" silent
ctl rad ai-disable > /dev/null
ctl rad ai-enable > /dev/null
check "the microphone is silent after ai-disable and ai-enable" silent

if [ -n "$FONT" ]; then
    restart_rod
    check "the privacy text shows after rod was killed" text_visible
else
    echo "  skip the privacy text (no font for rod)"
fi

ctl rod privacy off > /dev/null
check "privacy off opens the microphone" heard
check "privacy off hides the text" not text_visible
restart_rvd
restart_rad
check "privacy stays off after a restart" not covered '[01]'
check "the microphone is heard after a restart" heard

# Privacy switched on while the input is down holds when it comes back
ctl rad ai-disable > /dev/null
ctl rod privacy on > /dev/null
ctl rad ai-enable > /dev/null
check "the microphone comes back silent under privacy" silent
ctl rod privacy off > /dev/null

ctl rvd privacy on 1 > /dev/null
restart_rvd
check "one private stream starts covered again" covered 1
check "main starts open beside it" not covered 0
check "and the extra stream runs" extra_runs
ctl rvd privacy off > /dev/null

ctl rvd privacy on 4 > /dev/null
restart_rvd
check "an extra stream private alone rests again" not extra_runs
check "main and sub start open beside it" not covered '[01]'

# With the OSD off nothing can be hidden, and privacy off still ends it all
crash "$RVD"
sed -i '/^\[osd\]$/,$ s/^enabled = true/enabled = false/' "$WORK/raptor.conf"
start_rvd
check "with the OSD off the microphone stays muted" muted
check "and rvd says that nothing is hidden" grep -q "no picture is hidden" "$WORK/rvd.log"
ctl rvd privacy on > "$WORK/answer"
check "privacy on hides nothing then, and says so" grep -q '"off","off","off"' "$WORK/answer"
check "and leaves the microphone muted" muted
check "and the state as it was" grep -qx stream2 /run/rss/privacy
ctl rvd privacy off > /dev/null
check "privacy off opens it" not muted
check "and leaves no state behind" not test -e /run/rss/privacy
sed -i '/^\[osd\]$/,$ s/^enabled = false/enabled = true/' "$WORK/raptor.conf"

# The one private stream is gone from the config
echo stream7 > /run/rss/privacy
restart_rvd
check "a state that fits no stream is reported" grep -q "no picture is hidden" "$WORK/rvd.log"
ctl rvd privacy off > /dev/null

# The ISP's mask in place of main's cover
export RSS_MOCK_ISP_OSD=1
sed -i 's/^\[osd\]$/&\nisp_osd = true/' "$WORK/raptor.conf"
printf '[jpeg]\nidle = false\n' >> "$WORK/raptor.conf"
restart_rvd_watched
check "main starts without the ISP's mask" not covered 0
check "and shows the scene from its first frame" scene_first main 200
check "and in its first snapshots" scene_first jpeg0 0
ctl rvd privacy on > /dev/null
restart_rvd_watched
check "main starts under the ISP's mask after rvd was killed" covered 0
check "the frames before the mask is drawn are dropped" no_scene_first main 200
check "and the ring starts with a keyframe" key_first
check "the snapshots before it are dropped too" no_scene_first jpeg0 0
sed -i 's/^\[stream0\]$/&\non_demand = true/' "$WORK/raptor.conf"
restart_rvd
timeout -k 2 5 "$OUT/ringdump" main -f -n 3 > /dev/null 2>&1 || true
check "and so does a main on demand" covered 0
ctl rvd privacy off > /dev/null

for p in $RVD $RAD $ROD; do kill "$p" 2>/dev/null || true; done
wait
RVD="" RAD="" ROD=""
if ls "$WORK"/san* > /dev/null 2>&1; then
    check "no sanitizer report" false
    head -60 "$WORK"/san*
else
    check "no sanitizer report" true
fi

DONE=1
echo "privacy: $PASS passed, $FAIL failed"
[ "$FAIL" -eq 0 ]
