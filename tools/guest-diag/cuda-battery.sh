#!/bin/bash
# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026 Open-IOV contributors
#
# cuda-battery.sh - run INSIDE the guest: bounded CUDA battery for the final
# video.  The binaries are statically linked against the CUDA runtime and are
# pushed to /tmp by tools/guest-diag/push_cuda_battery.sh; the guest needs no
# CUDA toolkit, only the real 570.144 libcuda.so.
#
# Every kernel is bounded by CUDA_TIMEOUT seconds.  A kernel that never
# completes is reported as TIMEOUT (rc=137) and may leave a D-state process;
# the battery continues, because the video must show the honest result.
#
# Usage: cuda-battery.sh [binary ...]
# Env:   CUDA_TIMEOUT=20  CUDA_DIR=/tmp
set -u

CUDA_TIMEOUT="${CUDA_TIMEOUT:-20}"
CUDA_DIR="${CUDA_DIR:-/tmp}"
DEFAULT_LIST="vector_add vecadd_loop victory_mail victory_saxpy victory_reduce victory_matmul"

if [ "$#" -gt 0 ]; then
    LIST="$*"
else
    LIST="$DEFAULT_LIST"
fi

pass=0
fail=0
timeout_n=0
missing=0
total=0

echo "CUDA battery start $(date -Is)"
echo "device: $(nvidia-smi --query-gpu=name,driver_version --format=csv,noheader 2>/dev/null | head -1)"
echo "timeout per kernel: ${CUDA_TIMEOUT}s"
echo

for k in $LIST; do
    bin="$CUDA_DIR/$k"
    if [ ! -x "$bin" ]; then
        echo "=== $k SKIP (missing $bin)"
        missing=$((missing + 1))
        continue
    fi
    total=$((total + 1))
    echo "=== $k"
    rm -f "$CUDA_DIR/out.$k"
    timeout -s KILL "$CUDA_TIMEOUT" "$bin" >"$CUDA_DIR/out.$k" 2>&1 &
    tpid=$!
    n=0
    limit=$((CUDA_TIMEOUT + 5))
    while kill -0 "$tpid" 2>/dev/null && [ "$n" -lt "$limit" ]; do
        sleep 1
        n=$((n + 1))
    done
    if kill -0 "$tpid" 2>/dev/null; then
        rc=137
        kill -9 "$tpid" 2>/dev/null || true
    else
        wait "$tpid"
        rc=$?
    fi
    echo "rc=$rc"
    grep -E '^(DEVICE|RESULT|STATUS|SUM|PASS|FAIL|KERNEL|ERROR)' \
        "$CUDA_DIR/out.$k" 2>/dev/null | head -6 || true
    tail -2 "$CUDA_DIR/out.$k" 2>/dev/null || true
    if [ "$rc" -eq 137 ] || [ "$rc" -eq 124 ]; then
        echo "TIMEOUT: kernel completion not observed within ${CUDA_TIMEOUT}s"
        timeout_n=$((timeout_n + 1))
    elif [ "$rc" -eq 0 ]; then
        if grep -Eqi '^(PASS|RESULT|SUM|STATUS: *PASS)' "$CUDA_DIR/out.$k" 2>/dev/null; then
            pass=$((pass + 1))
        else
            echo "NO_PASS_LINE: rc=0 but no PASS/RESULT/SUM line"
            fail=$((fail + 1))
        fi
    else
        fail=$((fail + 1))
    fi
    echo
done

echo "BATTERY_SUMMARY pass=$pass fail=$fail timeout=$timeout_n missing=$missing total=$total"
if [ "$pass" -eq "$total" ] && [ "$total" -gt 0 ] &&
   [ "$fail" -eq 0 ] && [ "$timeout_n" -eq 0 ] && [ "$missing" -eq 0 ]; then
    echo "BATTERY_RESULT GREEN"
    exit 0
fi
echo "BATTERY_RESULT NOT_GREEN"
exit 1
