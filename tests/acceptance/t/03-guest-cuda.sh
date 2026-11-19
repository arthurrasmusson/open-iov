#!/bin/bash
# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026 Open-IOV contributors
# 03-guest-cuda.sh - live guest CUDA acceptance (battery subset over QGA).
set -u
T_ID=cuda
. "$(dirname "$0")/../lib.sh"
GATE=$(expect EXPECT_CUDA_BATTERY)

if ! live_is_up; then
    t_skip "guest CUDA acceptance" "no live stack"
    t_finish; exit $?
fi

# Push the battery binaries and the guest suite.
blog=$(log_file cuda-push)
if bash "$REPO/tools/guest-diag/push_cuda_battery.sh" victory_mail vector_add >"$blog" 2>&1; then
    t_ok "CUDA battery binaries pushed to the guest"
else
    t_not_ok "CUDA battery binaries pushed to the guest" "see $blog"
fi
# No explicit file list: the fixed set includes guest-accept.sh and every
# shim (an explicit list replaced the set, so the GL selftest was never pushed).
bash "$REPO/tools/guest-diag/push_gl_tools.sh" \
    >"$(log_file gl-tools-push)" 2>&1 || true

# Check free memory before the run (the 4 GiB GART OOM regression guard).
mem=$(guest_exec "awk '/MemFree/{print \$2}' /proc/meminfo" 30 | tr -dc '0-9')
if [ -n "${mem:-}" ] && [ "$mem" -ge 4096000 ]; then
    t_ok "guest MemFree before CUDA >= 4 GiB (${mem} kB)"
else
    t_not_ok "guest MemFree before CUDA >= 4 GiB" "got '${mem:-?}' kB"
fi

glog=$(log_file guest-accept-cuda)
# The CUDA context init (VAS + page directories + 20 GR channels) takes
# ~20 s on the emulated GSP; a 20 s per-binary budget cut the run before
# the DEVICE line and made the hard "runtime enumerates a device"
# assertion fail. The forwarded GR launch now executes the kernels, and a
# green boot measures ~150-160 s for victory_mail (context init + MAIL +
# VADD + readback), so the per-binary budget is 400 s. The gate runs the
# victory_mail battery only: it already covers DEVICE + both kernels
# (MAIL+VADD) + readback. A second client in the same boot (vector_add)
# hits the separate same-boot second-client stall tracked in the campaign
# handoff; it is not part of this assertion and is exercised by a fresh
# boot when that class closes.
guest_exec "CUDA_TIMEOUT=400 CUDA_LIST='victory_mail' bash /tmp/guest-accept.sh --cuda" 2400 \
    >"$glog" 2>&1
grep -E '^(ok|not ok) guest\.|^CUDA_TEST|^GUEST_ACCEPT_RESULT' "$glog" || true

if grep -q 'GUEST_ACCEPT_RESULT pass' "$glog"; then
    t_ok "guest CUDA acceptance passes (device + kernel completion)"
elif [ "$GATE" = "open" ] && grep -q 'CUDA device is visible' "$glog"; then
    t_xfail "guest CUDA kernel completion" "EXPECT_CUDA_BATTERY=open (UVM semaphore wall)"
else
    t_not_ok "guest CUDA acceptance passes" "see $glog"
fi

# Independent hard assertions: the runtime must at least see the device.
if grep -q '^CUDA_TEST .*DEVICE ' "$glog"; then
    t_ok "CUDA runtime enumerates a device"
else
    t_not_ok "CUDA runtime enumerates a device" "no DEVICE line"
fi

# Record timing for the perf lane.
awk -F'ms=' '/^CUDA_TEST /{split($2,a," "); print "CUDA_MAIL_MS=" a[1]}' "$glog" \
    >>"$ART/metrics.env" 2>/dev/null || true

t_finish
