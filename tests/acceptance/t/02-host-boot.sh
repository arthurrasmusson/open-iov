#!/bin/bash
# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026 Open-IOV contributors
# 02-host-boot.sh - the live host gate: GSP boot, mdev, QEMU, GR lane arm,
# guest agent, real NVIDIA adapter in the guest and the kernel unit tests.
set -u
T_ID=hostboot
. "$(dirname "$0")/../lib.sh"

if [ "${LIVE_BUSY:-0}" = "1" ]; then
    t_skip "host boot + GSP ladder" "live stack busy"
    t_finish; exit $?
fi

if live_is_up; then
    t_info "" "reusing the live stack already up"
    STARTED_LIVE=0
else
    if start_cycle boot "${PARAMS_UNDER_TEST:-$REPO/tests/acceptance/params-test.txt}" \
                    "${MODULE_UNDER_TEST:-$REPO/kernel/vgsp.ko}"; then
        t_ok "GSP boot + mdev + QEMU cycle comes up"
    else
        t_not_ok "GSP boot + mdev + QEMU cycle comes up" "see $ART/cycle-boot.log"
        t_finish; exit $?
    fi
fi

# The cycle script arms the physical GR/RM ladder; stage 4 is the acceptance
# rung (171 RPCs on a healthy boot).
ladder="$ART/cycle-boot-ladder.txt"
[ -f "$ladder" ] || ladder="$REPO/tests/acceptance/cycle-boot-ladder.txt"
# The cycle prints "GR lane armed (ladder stage 4; ...)" and the ladder log
# carries "ladder at stage 4"; accept both wordings (the cycle only prints its
# line after reading the ladder file's stage-4 line).
if grep -qE 'ladder (at )?stage 4' "$ART/cycle-boot.log" "$ladder" 2>/dev/null; then
    t_ok "real GSP-RM ladder reaches stage 4 (GR lane armed)"
else
    t_not_ok "real GSP-RM ladder reaches stage 4 (GR lane armed)" "see $ART/cycle-boot.log"
fi

if vgsp_loaded; then t_ok "vgsp module loaded"; else t_not_ok "vgsp module loaded"; fi
n=$(mdev_count)
[ "$n" -ge 1 ] && t_ok "mdev device present ($n)" || t_not_ok "mdev device present" "count=$n"
if qemu_alive; then t_ok "QEMU alive (pid $(qemu_pid))"; else t_not_ok "QEMU alive"; fi

state=$(debugfs_read gsp-phys-state)
if printf '%s' "$state" | grep -q 'work_gr'; then
    t_ok "debugfs gsp-phys-state reports work_gr counters"
    printf '%s\n' "$state" | grep -E 'work_gr|guest_ram:' >"$ART/gsp-state.txt" 2>/dev/null || true
else
    t_not_ok "debugfs gsp-phys-state reports work_gr counters"
fi

# Guest must answer and see the real 570.144 adapter.
if guest_exec "echo ACCEPT_READY" 60 | grep -q ACCEPT_READY; then
    t_ok "guest agent answers"
else
    t_not_ok "guest agent answers" "QGA exec failed"
fi
adapter=$(guest_exec "nvidia-smi -L 2>&1 | head -2" 60)
if printf '%s' "$adapter" | grep -qi 'GPU 0:.*RTX 2080'; then
    t_ok "guest enumerates the real RTX 2080 Super adapter"
else
    t_not_ok "guest enumerates the real RTX 2080 Super adapter" "$adapter"
fi
drv=$(guest_exec "nvidia-smi --query-gpu=driver_version --format=csv,noheader 2>/dev/null | head -1" 60)
if printf '%s' "$drv" | grep -q '^570\.'; then
    t_ok "guest runs the stock 570.x NVIDIA driver ($drv)"
else
    t_not_ok "guest runs the stock 570.x NVIDIA driver" "got '$drv'"
fi

# Kernel unit tests: the self-test module runs its assertions on init and
# prints ALL TESTS PASSED.  It links against vgsp exports, so run it here.
ktlog=$(log_file kernel-unit)
dmesg_before=$(as_root dmesg | wc -l)
if as_root insmod "$REPO/kernel/tests/gsp_emulation_test.ko" >>"$ktlog" 2>&1; then
    as_root rmmod gsp_emulation_test 2>/dev/null || true
    as_root dmesg | tail -n +$((dmesg_before + 1)) >"$ktlog" 2>/dev/null || true
    if grep -q 'ALL TESTS PASSED' "$ktlog"; then
        t_ok "kernel GSP emulation unit tests pass"
    else
        t_not_ok "kernel GSP emulation unit tests pass" "see $ktlog"
    fi
else
    as_root dmesg | tail -n 200 >"$ktlog" 2>/dev/null || true
    t_not_ok "kernel GSP emulation unit tests load/run" "see $ktlog"
fi

# Userspace legacy VFIO test: only meaningful when its device node exists.
if [ -e /dev/vfio/gsp-vgpu ]; then
    ulog=$(log_file userspace-unit)
    if timeout 120 sudo -n "$REPO/userspace/tests/test_vgpu_userspace" >"$ulog" 2>&1; then
        t_ok "userspace VFIO unit tests pass"
    else
        t_not_ok "userspace VFIO unit tests pass" "see $ulog"
    fi
else
    t_skip "userspace VFIO unit tests" "/dev/vfio/gsp-vgpu not exposed by the mdev flow"
fi

t_finish
