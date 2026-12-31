#!/bin/bash
#
# test-all.sh -- Run the full raptor test suite
#
# Stages:
#   1. Build (ASAN or TSAN)
#   2. Sibling repo tests (raptor-ipc, raptor-common)
#   3. Unit tests (host x86, ASAN)
#   4. Integration tests (daemons + curl/ffprobe), then the ric
#      behavior suite (stub rvd + fake sysfs GPIO, test-ric.sh),
#      the rac beep suite, the audio-ring readers across a restart of
#      rad, the rsd and rwd security suites, the rhd
#      client-handling suite, the S31raptor hook suite, the pre-auth parser fuzzers, and the
#      net-fallback suite
#   5. Leak/race detection (lifecycle soak)
#
# Each stage after the build belongs to exactly one group (STAGE_GROUPS
# below; --list prints it). --group runs stages 0 and 1, then that
# group's stages; without it every group runs, one after another, as
# before. Run groups side by side only on separate machines (CI's
# runners): on one host they share rings, sockets and ports.
#
# Usage:
#   ./tests/test-all.sh                   # quick pass (~2 min)
#   ./tests/test-all.sh --soak 300        # with 5-min leak soak
#   ./tests/test-all.sh --tsan            # TSAN instead of ASAN
#   ./tests/test-all.sh --tsan --soak 300 # full TSAN soak
#   ./tests/test-all.sh --group ric       # one group
#   ./tests/test-all.sh --list            # the groups and their stages
#
# CI (tests.yml): one job per sanitizer and group,
#   ./tests/test-all.sh [--tsan] --group <group> --soak 300
#

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
RAPTOR_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"

SOAK=0
SAN_MODE="asan"
VERBOSE=""
GROUP="all"
LIST=0

# Every stage after the build, in run order: group, stage function
# (stage_<name>), what it is. The run and --list both read this table,
# so a stage is in exactly one group.
STAGE_GROUPS="
core      siblings      sibling repo tests (raptor-ipc, raptor-common, raptor-hal)
core      unit          unit tests
core      integration   integration tests
ric       ric           ric behavior suite
media     rac           rac beep suite
media     rcd           rcd external cameras
media     rmr           rmr front + rear recording
media     audio         audio across a restart of rad
security  rsd           rsd security suite
security  rwd           rwd security suite
security  rhd           rhd client handling suite
security  s31raptor     S31raptor hooks
stress    fuzz          fuzz (pre-auth parsers)
stress    net_fallback  net fallback (IPv6-first, IPv4 fallback)
soak      leak          leak/race check
"
GROUPS_KNOWN="$(echo "$STAGE_GROUPS" | awk 'NF && !seen[$1]++ {printf "%s ", $1}')all"

while [ $# -gt 0 ]; do
    case "$1" in
        --soak) SOAK="$2"; shift 2 ;;
        --tsan) SAN_MODE="tsan"; shift ;;
        --verbose|-v) VERBOSE="--verbose"; shift ;;
        --group) GROUP="${2:-}"; shift; [ $# -gt 0 ] && shift ;;
        --list) LIST=1; shift ;;
        -h|--help)
            echo "Usage: $0 [--soak <seconds>] [--tsan] [--verbose] [--group <$(echo "$GROUPS_KNOWN" | tr ' ' '|')>] [--list]"
            exit 0
            ;;
        *) echo "Unknown option: $1"; exit 1 ;;
    esac
done

if [ "$LIST" = 1 ]; then
    echo "$STAGE_GROUPS" | awk 'NF { g = $1; s = $2; $1 = ""; $2 = ""; sub(/^ +/, ""); printf "%-9s %-13s %s\n", g, s, $0 }'
    exit 0
fi

case " $GROUPS_KNOWN " in
    *" $GROUP "*) ;;
    *) echo "Unknown group: $GROUP (one of: $GROUPS_KNOWN)"; exit 1 ;;
esac

PASS=0
FAIL=0
TOTAL_START=$(date +%s)

stage_pass() {
    PASS=$((PASS + 1))
    echo ""
    echo "  >> PASS: $1"
    echo ""
}

stage_fail() {
    FAIL=$((FAIL + 1))
    echo ""
    echo "  >> FAIL: $1"
    echo ""
}

UNIT_SAN="address"
if [ "$SAN_MODE" = "tsan" ]; then
    UNIT_SAN="thread"
fi

# ── Stage 2: Sibling repo tests ──

stage_siblings() {
    echo "=== Stage 2: Sibling repo tests ==="
    for repo in raptor-ipc raptor-common raptor-hal; do
        REPO_DIR="$RAPTOR_DIR/../$repo"
        if [ -d "$REPO_DIR/tests" ]; then
            if (cd "$REPO_DIR/tests" && make clean > /dev/null 2>&1 && make tests SAN="$UNIT_SAN" > /dev/null 2>&1 && ./tests 2>/dev/null); then
                stage_pass "$repo tests ($UNIT_SAN)"
            else
                stage_fail "$repo tests ($UNIT_SAN)"
            fi
        else
            echo "  $repo/tests not found, skipping"
        fi
    done
}

# ── Stage 3: Unit tests ──

stage_unit() {
    echo "=== Stage 3: Unit tests ==="
    if (cd "$RAPTOR_DIR/tests" && make clean > /dev/null 2>&1 && make tests SAN="$UNIT_SAN" > /dev/null 2>&1 && ./tests 2>/dev/null); then
        stage_pass "unit tests ($UNIT_SAN)"
    else
        stage_fail "unit tests ($UNIT_SAN)"
    fi
}

# ── Stage 4: Integration tests, then the daemon suites ──

stage_integration() {
    echo "=== Stage 4: Integration tests ==="
    if "$SCRIPT_DIR/test-integration.sh"; then
        stage_pass "integration tests"
    else
        stage_fail "integration tests"
    fi
}

# A suite script, its pass/fail named as in the summary.
run_suite() {
    if "$SCRIPT_DIR/$1"; then
        stage_pass "$2"
    else
        stage_fail "$2"
    fi
}

stage_ric() { run_suite test-ric.sh "ric behavior suite"; }
stage_rac() { run_suite test-rac.sh "rac beep suite"; }
stage_rcd() { run_suite test-rcd.sh "rcd external cameras"; }
stage_rmr() { run_suite test-rmr-multi.sh "rmr front + rear recording"; }
stage_audio() { run_suite test-audio-restart.sh "audio across a restart of rad"; }
stage_rsd() { run_suite test-rsd.sh "rsd security suite"; }
stage_rwd() { run_suite test-rwd.sh "rwd security suite"; }
stage_rhd() { run_suite test-rhd.sh "rhd client handling suite"; }
stage_s31raptor() { run_suite test-s31raptor.sh "S31raptor hooks"; }
stage_fuzz() { run_suite test-fuzz.sh "fuzz (pre-auth parsers)"; }
stage_net_fallback() { run_suite test-net-fallback.sh "net fallback (IPv6-first, IPv4 fallback)"; }

# ── Stage 5: Leak / race detection ──

stage_leak() {
    echo "=== Stage 5: Leak/race detection ==="
    LEAK_ARGS=""
    if [ "$SAN_MODE" = "tsan" ]; then
        LEAK_ARGS="--tsan"
    fi
    if [ "$SOAK" -gt 0 ]; then
        LEAK_ARGS="$LEAK_ARGS --duration $SOAK"
    fi
    if [ -n "$VERBOSE" ]; then
        LEAK_ARGS="$LEAK_ARGS $VERBOSE"
    fi
    # shellcheck disable=SC2086  # LEAK_ARGS is a word list
    if "$SCRIPT_DIR/test-leak.sh" $LEAK_ARGS; then
        stage_pass "leak/race check"
    else
        stage_fail "leak/race check"
    fi
}

# Every stage function is in the table once: a new stage with no group,
# or one listed twice, would otherwise run in no CI job or in two.
for fn in $(declare -F | awk '$3 ~ /^stage_/ && $3 != "stage_pass" && $3 != "stage_fail" { print substr($3, 7) }'); do
    n=$(echo "$STAGE_GROUPS" | awk -v s="$fn" '$2 == s' | wc -l)
    if [ "$n" -ne 1 ]; then
        echo "stage_$fn is in STAGE_GROUPS $n times, not once"
        exit 1
    fi
done

echo "========================================"
echo " raptor test suite ($SAN_MODE, group $GROUP)"
echo "========================================"
echo ""

# ── Stage 0: Hand-written JSON gate ──
#
# Structured formats are built by serializers, never string assembly:
# a "%s" into a JSON literal is one edit away from injection, and the
# safety of today's literal requires provenance reasoning no reviewer
# should have to repeat. Production C carries exactly two documented
# exemptions -- raptorctl_help.c prints example -j syntax (display
# text, not construction) and raptor-ipc's transport error frame
# (rss_ctrl.c, a dependency-free layer emitting a constant shape with
# one integer). Anything else is a failure, not a style note.

echo "=== Stage 0: Hand-written JSON gate ==="
# Single source: the conformity hooks run this same script on staged
# diffs and push ranges, so the rule cannot drift between suite,
# hooks and CI.
if "$RAPTOR_DIR/tools/conformity/json-gate.sh" --tree \
    "$RAPTOR_DIR" "$RAPTOR_DIR/../raptor-common" "$RAPTOR_DIR/../raptor-ipc" \
    "$RAPTOR_DIR/../raptor-hal"; then
    stage_pass "hand-written JSON gate"
else
    stage_fail "hand-written JSON gate"
    exit 1
fi

# ── Stage 1: Build ──

echo "=== Stage 1: Build ($SAN_MODE) ==="

# Reuse the tree only when it is genuinely the tree this run wants:
# the right sanitizer, and newer than every source that feeds it. The
# old check was bare file existence, so `--tsan` after an asan build
# printed "[cached]" and ran asan binaries under a tsan banner, and
# editing a daemon then running the suite tested the previous build.
BUILD_CACHED=0
if [ -f "$RAPTOR_DIR/asan-out/.build-ok" ] && [ -f "$RAPTOR_DIR/asan-out/rsd" ] &&
   [ -f "$RAPTOR_DIR/asan-out/create_rings" ]; then
    # build-asan.sh already stamps asan-out/.sanitizer (ASan/TSan) so it
    # can clean dep libs across a switch; read that rather than writing
    # a second stamp in a different vocabulary.
    WANT_SAN=ASan
    [ "$SAN_MODE" = "tsan" ] && WANT_SAN=TSan
    HAVE_SAN=$(cat "$RAPTOR_DIR/asan-out/.sanitizer" 2>/dev/null || echo unknown)
    if [ "$HAVE_SAN" != "$WANT_SAN" ]; then
        echo "  asan-out/ was built with '$HAVE_SAN', this run wants '$WANT_SAN' — rebuilding"
    else
        # Generated sources are excluded by name (build-asan.sh writes
        # rss_build_info.c, tests/Makefile seds sdp_parse.c out of
        # rwd_sdp.c) -- both are rewritten every build and would pin the
        # verdict to "stale" forever. Missing a future generated file
        # only costs a rebuild: this check fails safe.
        # -newer against the binary, first hit wins. No pipe into head:
        # this script runs under `set -o pipefail`, and head closing the
        # pipe early would abort the suite rather than answer the
        # question.
        NEWER=$(find "$RAPTOR_DIR" "$RAPTOR_DIR/../raptor-ipc" "$RAPTOR_DIR/../raptor-common" \
            \( -name '*.c' -o -name '*.h' \) -newer "$RAPTOR_DIR/asan-out/rsd" \
            -not -path '*/asan-out/*' -not -path '*/.git/*' \
            -not -name 'rss_build_info.c' -not -name 'sdp_parse.c' \
            -print -quit 2>/dev/null || true)
        if [ -n "$NEWER" ]; then
            echo "  $(basename "$NEWER") is newer than the build — rebuilding"
        else
            echo "  binaries current for $SAN_MODE, skipping build"
            stage_pass "build ($SAN_MODE) [cached]"
            BUILD_CACHED=1
        fi
    fi
fi

if [ "$BUILD_CACHED" = 1 ]; then
    :
elif [ "$SAN_MODE" = "tsan" ]; then
    if (cd "$RAPTOR_DIR" && ./build-asan.sh tsan); then
        stage_pass "build (tsan)"
    else
        stage_fail "build (tsan)"
        echo "Build failed — cannot continue."
        exit 1
    fi
else
    if (cd "$RAPTOR_DIR" && ./build-asan.sh); then
        stage_pass "build (asan)"
    else
        stage_fail "build (asan)"
        echo "Build failed — cannot continue."
        exit 1
    fi
fi

# ── The stages of the group, in table order ──

while read -r stage_group stage_name _; do
    [ -n "$stage_group" ] || continue
    if [ "$GROUP" = "all" ] || [ "$GROUP" = "$stage_group" ]; then
        "stage_$stage_name" </dev/null
    fi
done <<< "$STAGE_GROUPS"

# ── Summary ──

TOTAL_END=$(date +%s)
ELAPSED=$((TOTAL_END - TOTAL_START))

echo "========================================"
echo " Results: $PASS passed, $FAIL failed"
echo " Time:    ${ELAPSED}s"
echo " Mode:    $SAN_MODE"
echo " Group:   $GROUP"
if [ "$SOAK" -gt 0 ]; then
    echo " Soak:    ${SOAK}s"
fi
echo "========================================"

if [ "$FAIL" -gt 0 ]; then
    exit 1
fi
