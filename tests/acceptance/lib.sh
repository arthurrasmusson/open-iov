#!/bin/bash
# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026 Open-IOV contributors
#
# lib.sh - shared helpers for the Open-IOV acceptance suite.
#
# Every test file sources this, sets T_ID, calls t_ok/t_not_ok/t_skip/
# t_xfail per assertion and finishes with t_finish.  Output is TAP so the
# runner and any CI adapter can consume it.  Live helpers never reboot,
# never kill a foreign QEMU and never disturb a live campaign: the runner
# holds /tmp/opencode/vgpu-live.lock for the whole live lane and records
# whether it owns the stack (STARTED_LIVE=1) before touching it.

set -u

REPO="${OPEN_IOV_ROOT:-$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)}"
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ART="${ART_DIR:-$REPO/artifacts/acceptance/$(date -u +%Y%m%dT%H%M%SZ)}"
LIVE_LOCK="${LIVE_LOCK:-/tmp/opencode/vgpu-live.lock}"
QEMU_PIDFILE=/tmp/qemu-harness.pid
STARTED_LIVE="${STARTED_LIVE:-0}"
LIVE_BUSY="${LIVE_BUSY:-0}"
T_ID="${T_ID:-test}"
tap_i=0
tap_fail=0
mkdir -p "$ART"

t_ok()     { tap_i=$((tap_i + 1)); printf 'ok %s.%d - %s\n' "$T_ID" "$tap_i" "$1"; }
t_not_ok() { tap_i=$((tap_i + 1)); tap_fail=$((tap_fail + 1));
             printf 'not ok %s.%d - %s # %s\n' "$T_ID" "$tap_i" "$1" "${2:-failed}"; }
t_skip()   { tap_i=$((tap_i + 1)); printf 'ok %s.%d - %s # SKIP %s\n' "$T_ID" "$tap_i" "$1" "${2:-}"; }
t_xfail()  { tap_i=$((tap_i + 1)); printf 'ok %s.%d - %s # XFAIL known gap: %s\n' "$T_ID" "$tap_i" "$1" "${2:-}"; }
t_info()   { printf '# %s.%s %s\n' "$T_ID" "${1:-}" "${2:-}"; }

t_finish() {
    printf '# %s: %d assertions, %d failed\n' "$T_ID" "$tap_i" "$tap_fail"
    [ "$tap_fail" -eq 0 ]
}

# ---- expectations ----------------------------------------------------------
# Known-open gates live in expectations.env (EXPECT_GL_PIXELS=open|closed,
# EXPECT_CUDA_BATTERY=open|closed, EXPECT_X_DDX=open|closed).  While open,
# the corresponding pixel/battery assertion reports XFAIL (suite stays green
# for the known gap) instead of PASS.  When the gate lands, flip the flag in
# the same commit that closes it; the assertion then becomes a hard PASS/FAIL
# regression guard.
expect() {
    local key="$1"
    [ -f "$HERE/expectations.env" ] || { echo open; return; }
    # shellcheck disable=SC1091
    ( . "$HERE/expectations.env"; eval "printf '%s' \"\${$key:-open}\"" )
}

# ---- generic helpers -------------------------------------------------------
have_cmd() { command -v "$1" >/dev/null 2>&1; }

log_file() { printf '%s/%s.log' "$ART" "$1"; }

as_root() {
    if [ "$(id -u)" -eq 0 ]; then "$@"; else sudo -n "$@"; fi
}

# ---- live stack helpers ----------------------------------------------------
qemu_pid() {
    # QEMU daemonize creates the pidfile root-owned 0600; a non-root runner
    # must read it through sudo or every live assertion (and the teardown
    # kill) fails even though the stack is healthy.
    if [ -r "$QEMU_PIDFILE" ]; then
        tr -dc '0-9' <"$QEMU_PIDFILE"
    else
        as_root cat "$QEMU_PIDFILE" 2>/dev/null | tr -dc '0-9'
    fi
}

qemu_alive() {
    local p
    p=$(qemu_pid) || return 1
    [ -n "$p" ] && [ -r "/proc/$p/comm" ] && [ "$(cat "/proc/$p/comm")" = "qemu-system-x86" ]
}

vgsp_loaded() { [ -d /sys/module/vgsp ]; }

mdev_count() {
    local n=0 m
    for m in /sys/bus/mdev/devices/*; do [ -d "$m" ] && n=$((n + 1)); done
    echo "$n"
}

live_is_up() { qemu_alive && vgsp_loaded; }

debugfs_read() { as_root cat "/sys/kernel/debug/vgsp/$1" 2>/dev/null; }

guest_exec() {
    local cmd="$1" tmo="${2:-120}"
    # vgpu_vm.py defaults to a 30 s guest wait; the caller's budget must be
    # forwarded or long legs (CUDA battery, GL selftest) are cut at 30 s.
    timeout -k 5 "$tmo" sudo -n env VGPU_VM_DEBUG=0 \
        python3 "$REPO/scripts/vgpu_vm.py" exec --timeout "$tmo" "$cmd" 2>&1
}

guest_push_file() {
    local f="$1"
    bash "$REPO/tools/guest-diag/push_gl_tools.sh" "$f" >/dev/null 2>&1
}

# start_cycle <tag> [params-file] [module]
# Launches the standard r1780 cycle (GSP boot + mdev + QEMU + GR lane).
# Caller must hold LIVE_LOCK (run.sh does).  Sets STARTED_LIVE=1 on success.
start_cycle() {
    local tag="$1" params="${2:-$REPO/tests/acceptance/params-test.txt}"
    local module="${3:-$REPO/kernel/vgsp.ko}"
    local out
    out=$(log_file "cycle-$tag")
    local t0 t1
    t0=$(date +%s%3N)
    ( cd "$REPO" && INSMOD_PARAMS="$params" \
        timeout -k 10 1800 bash tools/guest-diag/cycle-r1780.sh "$tag" "$module" ) \
        >"$out" 2>&1
    local rc=$?
    t1=$(date +%s%3N)
    if [ $rc -eq 0 ] && grep -q 'GR lane armed' "$out"; then
        STARTED_LIVE=1
        echo 1 >"$ART/.started-live"
        echo "GSP_ARM_MS=$((t1 - t0))" >>"$ART/metrics.env"
        t_info "cycle" "cycle $tag up in $((t1 - t0)) ms (log $out)"
        return 0
    fi
    t_info "cycle" "cycle $tag failed (rc=$rc, log $out)"
    return 1
}

# live_teardown - remove only the stack this suite started.
live_teardown() {
    [ "$STARTED_LIVE" = "1" ] || return 0
    local p
    p=$(qemu_pid) || p=""
    if [ -n "$p" ] && [ -r "/proc/$p/comm" ] && [ "$(cat "/proc/$p/comm")" = "qemu-system-x86" ]; then
        as_root kill -TERM "$p" 2>/dev/null || true
        local i
        for i in $(seq 1 20); do [ -d "/proc/$p" ] || break; sleep 0.5; done
        [ -d "/proc/$p" ] && as_root kill -KILL "$p" 2>/dev/null || true
    fi
    as_root rm -f "$QEMU_PIDFILE" /tmp/qemu-qmp.sock /tmp/qemu-guest-agent.sock 2>/dev/null || true
    local m
    for m in /sys/bus/mdev/devices/*; do
        [ -d "$m" ] && echo 1 | as_root tee "$m/remove" >/dev/null 2>&1 || true
    done
    as_root rmmod vgsp 2>/dev/null || true
    as_root rm -f /dev/shm/vgpu-guest-ram /dev/shm/kvmfr-* /dev/shm/kvmsr-* 2>/dev/null || true
    STARTED_LIVE=0
    rm -f "$ART/.started-live"
}
