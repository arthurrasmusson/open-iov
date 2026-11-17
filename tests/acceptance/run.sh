#!/bin/bash
# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026 Open-IOV contributors
#
# run.sh - Open-IOV acceptance / regression runner.
#
# Lanes (keep development fast; the live lane is opt-in and never disturbs a
# running campaign):
#   fast      static hygiene + full build + syntax checks        (~2-5 min)
#   live      one GSP boot + guest CUDA/GL acceptance            (~15-30 min)
#   nightly   live + performance + soak                          (~60-120 min)
#
# Usage:
#   tests/acceptance/run.sh [--lane fast|live|nightly] [--json FILE]
#                           [--list] [--keep-live] [--module KO]
#                           [--params FILE] [--verbose]
#
# Exit code: 0 when every assertion passed (XFAIL/SKIP are green), 1 on a
# failure, 2 on a runner error.  Live tests acquire the project live lock;
# if another campaign holds it the live lane reports SKIP instead of racing.
set -u

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO="$(cd "$HERE/../.." && pwd)"
LANE=fast
JSON=""
LIST=0
KEEP_LIVE=0
VERBOSE=0
export MODULE_UNDER_TEST=""
export PARAMS_UNDER_TEST=""
while [ $# -gt 0 ]; do
    case "$1" in
        --lane) LANE="${2:-}"; shift 2 ;;
        --json) JSON="${2:-}"; shift 2 ;;
        --list) LIST=1; shift ;;
        --keep-live) KEEP_LIVE=1; shift ;;
        --module) export MODULE_UNDER_TEST="${2:-}"; shift 2 ;;
        --params) export PARAMS_UNDER_TEST="${2:-}"; shift 2 ;;
        --verbose) VERBOSE=1; shift ;;
        -h|--help) sed -n '2,24p' "$0"; exit 0 ;;
        *) echo "unknown argument: $1" >&2; exit 2 ;;
    esac
done

case "$LANE" in
    fast)    TESTS="00-static.sh 01-build.sh" ;;
    live)    TESTS="02-host-boot.sh 03-guest-cuda.sh 04-guest-gl.sh" ;;
    nightly) TESTS="00-static.sh 01-build.sh 02-host-boot.sh 03-guest-cuda.sh 04-guest-gl.sh 05-perf.sh 06-soak.sh" ;;
    all)     TESTS="00-static.sh 01-build.sh 02-host-boot.sh 03-guest-cuda.sh 04-guest-gl.sh 05-perf.sh 06-soak.sh" ;;
    *) echo "invalid lane: $LANE" >&2; exit 2 ;;
esac

if [ "$LIST" = "1" ]; then
    for t in $TESTS; do echo "$t"; done
    exit 0
fi

export ART_DIR="${ART_DIR:-$REPO/artifacts/acceptance/$(date -u +%Y%m%dT%H%M%SZ)}"
mkdir -p "$ART_DIR"
export OPEN_IOV_ROOT="$REPO"
export LIVE_LOCK="${LIVE_LOCK:-/tmp/opencode/vgpu-live.lock}"
case "$LANE" in nightly|all) export ACCEPT_NIGHTLY=1 ;; *) export ACCEPT_NIGHTLY=0 ;; esac

# shellcheck disable=SC1091
. "$HERE/lib.sh"

RUNLOG="$ART_DIR/run.log"
: >"$RUNLOG"
say() { printf '%s\n' "$*" | tee -a "$RUNLOG"; }

say "# Open-IOV acceptance lane=$LANE $(date -Is)"
say "# repo=$REPO artifacts=$ART_DIR"

# Live lane must own the live stack.  A busy lock means a campaign is running:
# report SKIP and leave it alone (tests never slow down development).
LOCK_HELD=0
if printf '%s\n' "$TESTS" | grep -qE '0[2-6]-'; then
    mkdir -p "$(dirname "$LIVE_LOCK")" 2>/dev/null || true
    exec 9>>"$LIVE_LOCK" 2>/dev/null || true
    if flock -n 9; then
        LOCK_HELD=1
    else
        say "# live lane SKIP: $LIVE_LOCK is held by a running campaign"
        for t in $TESTS; do
            case "$t" in
                0[2-6]-*) say "ok ${t%.sh}.1 - live lane # SKIP live stack busy" ;;
            esac
        done
        [ -n "$JSON" ] && printf '{"lane":"%s","skipped":"live-busy","artifacts":"%s"}\n' "$LANE" "$ART_DIR" >"$JSON"
        exit 0
    fi
fi

FAILED=0
TOTAL=0
NOTOK=0
for t in $TESTS; do
    f="$HERE/t/$t"
    [ -x "$f" ] || [ -f "$f" ] || { say "not ok $t.0 - missing test file"; FAILED=1; continue; }
    say "# ---- $t ----"
    tlog="$ART_DIR/${t%.sh}.tap"
    if [ "$VERBOSE" = "1" ]; then
        bash "$f" 2>&1 | tee "$tlog" | tee -a "$RUNLOG"
        rc=${PIPESTATUS[0]}
    else
        bash "$f" >"$tlog" 2>&1
        rc=$?
        grep -E '^(ok|not ok) ' "$tlog" >>"$RUNLOG" 2>/dev/null || true
    fi
    n=$(grep -cE '^(ok|not ok) ' "$tlog" 2>/dev/null || true)
    bad=$(grep -cE '^not ok ' "$tlog" 2>/dev/null || true)
    n=${n:-0}; bad=${bad:-0}
    TOTAL=$((TOTAL + n))
    NOTOK=$((NOTOK + bad))
    [ "$rc" -ne 0 ] && FAILED=1
    say "# $t: $n assertion(s), $bad failed (rc=$rc, log $tlog)"
done

# A failed test may leave the stack it started running; tear down ours only.
if [ -f "$ART_DIR/.started-live" ]; then
    STARTED_LIVE=1
    if [ "$KEEP_LIVE" = "1" ]; then
        say "# --keep-live: leaving the cycle up (mdev $(mdev_count), qemu pid $(qemu_pid 2>/dev/null || echo -))"
    else
        say "# teardown: removing the stack this run started"
        live_teardown
        live_teardown_log=$(log_file teardown)
        { qemu_alive && echo "qemu still alive"; vgsp_loaded && echo "vgsp still loaded"; } >"$live_teardown_log" 2>&1 || true
        if qemu_alive || vgsp_loaded; then
            say "not ok teardown.1 - stack cleanup incomplete (see $live_teardown_log)"
            NOTOK=$((NOTOK + 1)); TOTAL=$((TOTAL + 1)); FAILED=1
        else
            say "ok teardown.1 - live stack removed"
            TOTAL=$((TOTAL + 1))
        fi
    fi
fi

say "# ---- summary: $TOTAL assertion(s), $NOTOK failed, artifacts $ART_DIR ----"
if [ -n "$JSON" ]; then
    mkdir -p "$(dirname "$JSON")" 2>/dev/null || true
    printf '{"lane":"%s","total":%d,"failed":%d,"result":"%s","artifacts":"%s","timestamp":"%s"}\n' \
        "$LANE" "$TOTAL" "$NOTOK" "$([ "$NOTOK" -eq 0 ] && echo pass || echo fail)" \
        "$ART_DIR" "$(date -u +%Y-%m-%dT%H:%M:%SZ)" >"$JSON"
fi
[ "$FAILED" -eq 0 ] || exit 1
exit 0
