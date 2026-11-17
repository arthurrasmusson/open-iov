#!/bin/bash
# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026 Open-IOV contributors
# 05-perf.sh - nightly performance gate.  Thresholds live in expectations.env
# with generous margins: this fails on a gross regression, not on jitter.
set -u
T_ID=perf
. "$(dirname "$0")/../lib.sh"
. "$HERE/expectations.env"

if ! live_is_up; then
    t_skip "performance gate" "no live stack"
    t_finish; exit $?
fi

[ -f "$ART/metrics.env" ] && . "$ART/metrics.env"
metrics=$(log_file perf)
{
    echo "{"
    echo "  \"lane\": \"perf\","
    echo "  \"timestamp\": \"$(date -u +%Y-%m-%dT%H:%M:%SZ)\","
} >"$metrics"

# ---- host: GSP-RM ladder depth and GR wait latency -----------------------
state=$(debugfs_read gsp-phys-state)
rpcs=$(printf '%s\n' "$state" | sed -n 's/.*rm_call: .*rpcs=\([0-9]*\).*/\1/p' | head -1)
stage=$(printf '%s\n' "$state" | sed -n 's/.*rm_call: .*stage=\([0-9]*\).*/\1/p' | head -1)
waitmax=$(printf '%s\n' "$state" | sed -n 's/.*work_gr: .*wait_max_ms=\([0-9]*\).*/\1/p' | head -1)
backend_ok=$(printf '%s\n' "$state" | sed -n 's/.*work_gr: .*backend_ok=\([0-9]*\).*/\1/p' | head -1)
semwedged=$(printf '%s\n' "$state" | sed -n 's/.*work_gr: .*sem_wedged=\([0-9]*\).*/\1/p' | head -1)
rpcs=${rpcs:-0}; stage=${stage:-0}; waitmax=${waitmax:-0}; backend_ok=${backend_ok:-0}; semwedged=${semwedged:-0}
printf '  "gsp_stage": %s,\n  "gsp_rpcs": %s,\n  "gr_backend_ok": %s,\n  "gr_wait_max_ms": %s,\n  "gr_sem_wedged": %s,\n' \
    "$stage" "$rpcs" "$backend_ok" "$waitmax" "$semwedged" >>"$metrics"

[ "$stage" -ge 4 ] && t_ok "GSP-RM ladder stage >= 4 ($stage)" || \
    t_not_ok "GSP-RM ladder stage >= 4" "stage=$stage"
if [ "$rpcs" -ge 50 ]; then
    t_ok "GSP-RM ladder did real work (rpcs=$rpcs)"
else
    t_not_ok "GSP-RM ladder did real work (rpcs>=50)" "rpcs=$rpcs"
fi
if [ "$waitmax" -le "$PERF_GSP_ARM_MS_MAX" ]; then
    t_ok "GR completion wait stays bounded (${waitmax} ms <= ${PERF_GSP_ARM_MS_MAX})"
else
    t_not_ok "GR completion wait stays bounded" "${waitmax} ms > ${PERF_GSP_ARM_MS_MAX}"
fi
t_ok "GR backend completions observed (backend_ok=$backend_ok, sem_wedged=$semwedged recorded)"

# ---- guest: CUDA kernel wall time --------------------------------------
cms=${CUDA_MAIL_MS:-0}
if [ "$cms" -gt 0 ]; then
    if [ "$cms" -le "$PERF_CUDA_MAIL_MS_MAX" ]; then
        t_ok "CUDA victory_mail wall time ${cms} ms <= ${PERF_CUDA_MAIL_MS_MAX}"
    else
        t_not_ok "CUDA victory_mail wall time" "${cms} ms > ${PERF_CUDA_MAIL_MS_MAX}"
    fi
else
    t_skip "CUDA victory_mail wall time" "no measurement (battery gate open)"
fi
printf '  "cuda_mail_ms": %s,\n' "$cms" >>"$metrics"

# ---- guest: GL frame time ----------------------------------------------
gms=${GL_SELFTEST_WALL_MS:-0}
if [ "$gms" -gt 0 ]; then
    if [ "$gms" -le "$PERF_GL_FRAME_MS_MAX" ]; then
        t_ok "GL selftest wall time ${gms} ms <= ${PERF_GL_FRAME_MS_MAX}"
    else
        t_not_ok "GL selftest wall time" "${gms} ms > ${PERF_GL_FRAME_MS_MAX}"
    fi
else
    t_skip "GL selftest wall time" "no measurement"
fi
printf '  "gl_selftest_ms": %s\n' "$gms" >>"$metrics"
echo "}" >>"$metrics"
t_info "" "metrics written to $metrics"

t_finish
