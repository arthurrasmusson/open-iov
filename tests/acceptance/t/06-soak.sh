#!/bin/bash
# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026 Open-IOV contributors
# 06-soak.sh - nightly soak: repeated CUDA/GL work with stability, memory and
# dmesg assertions.  Bounded (ITERS x work) so it stays inside the nightly lane.
set -u
T_ID=soak
. "$(dirname "$0")/../lib.sh"
GATE_CUDA=$(expect EXPECT_CUDA_BATTERY)
ITERS="${SOAK_ITERS:-3}"

if ! live_is_up; then
    t_skip "soak" "no live stack"
    t_finish; exit $?
fi

dmesg_mark=$(as_root dmesg | wc -l)
slog=$(log_file soak)
: >"$slog"

for i in $(seq 1 "$ITERS"); do
    t_info "" "soak iteration $i/$ITERS"
    guest_exec "CUDA_TIMEOUT=20 CUDA_LIST='victory_mail vector_add' bash /tmp/guest-accept.sh --cuda --gl" 600 \
        >>"$slog" 2>&1
    sleep 3
done

passes=$(grep -c 'GUEST_ACCEPT_RESULT pass' "$slog" || true)
timeouts=$(grep -c 'kernel completes # timeout' "$slog" || true)
if [ "$passes" -ge "$ITERS" ]; then
    t_ok "soak: $passes/$ITERS guest acceptance iterations pass"
elif [ "$GATE_CUDA" = "open" ]; then
    t_xfail "soak: guest CUDA iterations complete" "$passes/$ITERS pass, $timeouts timeouts (gate open)"
else
    t_not_ok "soak: guest acceptance iterations pass" "$passes/$ITERS"
fi

# Memory must not run away across the soak (the GART/OOM class).
mem=$(guest_exec "awk '/MemFree/{print \$2}' /proc/meminfo" 30 | tr -dc '0-9')
if [ -n "${mem:-}" ] && [ "$mem" -ge 2048000 ]; then
    t_ok "guest MemFree after soak >= 2 GiB (${mem} kB)"
else
    t_not_ok "guest MemFree after soak >= 2 GiB" "got '${mem:-?}' kB"
fi

# Guest must not have OOM-killed anything or faulted.
gdmesg=$(guest_exec "dmesg -T 2>/dev/null | tail -400" 60)
if printf '%s' "$gdmesg" | grep -qE 'Out of memory|BUG:|kernel panic'; then
    printf '%s\n' "$gdmesg" >"$(log_file soak-guest-dmesg)"
    t_not_ok "guest dmesg clean (no OOM/BUG/panic)" "see $(log_file soak-guest-dmesg)"
else
    t_ok "guest dmesg clean (no OOM/BUG/panic)"
fi

# Host must not have faulted; WEDGE-RECOVER is an expected repair path.
as_root dmesg | tail -n +$((dmesg_mark + 1)) >"$(log_file soak-host-dmesg)"
if grep -qE 'Oops|BUG:|kernel panic|hung task' "$(log_file soak-host-dmesg)"; then
    t_not_ok "host dmesg clean during soak" "see $(log_file soak-host-dmesg)"
else
    t_ok "host dmesg clean during soak"
fi

if qemu_alive && vgsp_loaded; then
    t_ok "live stack survived the soak"
else
    t_not_ok "live stack survived the soak" "qemu/vgsp gone"
fi
if guest_exec "echo SOAK_ALIVE" 60 | grep -q SOAK_ALIVE; then
    t_ok "guest agent answers after soak"
else
    t_not_ok "guest agent answers after soak"
fi

# Repeated timings must not drift pathologically.
times=$(sed -n 's/^CUDA_TEST victory_mail rc=0 ms=\([0-9]*\).*/\1/p' "$slog" | sort -n)
if [ -n "$times" ]; then
    first=$(printf '%s\n' "$times" | head -1)
    last=$(printf '%s\n' "$times" | tail -1)
    if [ "$first" -gt 0 ] && [ "$last" -le $((first * 3 + 5000)) ]; then
        t_ok "CUDA timing stable across soak (first ${first} ms, last ${last} ms)"
    else
        t_not_ok "CUDA timing stable across soak" "first ${first} ms, last ${last} ms"
    fi
else
    t_skip "CUDA timing stability" "gate open / no completed run"
fi

t_finish
