#!/bin/bash
# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026 Open-IOV contributors
# 00-static.sh - repo hygiene, firmware identity, syntax checks.  No root, no
# hardware; this is the pre-commit / fast-lane gate.
set -u
T_ID=static
. "$(dirname "$0")/../lib.sh"

FW="$REPO/firmware/57X-GSP/570.144/gsp-570.144.fwimage.bin"
if [ -f "$FW" ]; then
    t_ok "GSP 570.144 firmware present"
    md5=$(md5sum "$FW" | cut -d' ' -f1)
    if [ "$md5" = "13ce12a392a31eeb79a2e6ebd3a4a93a" ]; then
        t_ok "GSP 570.144 firmware md5 matches the pinned image"
    else
        t_not_ok "GSP 570.144 firmware md5 matches the pinned image" "got $md5"
    fi
else
    t_not_ok "GSP 570.144 firmware present" "missing $FW"
fi

for f in kernel/Makefile userspace/Makefile \
         scripts/vgpu_vm.py scripts/stack_manager.sh \
         tools/guest-diag/cycle-r1780.sh \
         tools/guest-diag/push_gl_tools.sh \
         tools/guest-diag/final-video-record.sh \
         tests/acceptance/run.sh; do
    [ -e "$REPO/$f" ] && t_ok "required file: $f" || t_not_ok "required file: $f" "missing"
done

# Shell syntax of the suite plus the live harness scripts we depend on.
bad=0
for f in "$HERE"/run.sh "$HERE"/lib.sh "$HERE"/expectations.env \
         "$REPO"/tools/guest-diag/cycle-r1780.sh \
         "$REPO"/tools/guest-diag/push_gl_tools.sh \
         "$REPO"/tools/guest-diag/push_cuda_battery.sh \
         "$REPO"/tools/guest-diag/cuda-battery.sh \
         "$REPO"/tools/guest-diag/final-video-scene.sh \
         "$REPO"/tools/guest-diag/final-video-record.sh \
         "$REPO"/scripts/vgpu_vm.py; do
    [ -f "$f" ] || continue
    case "$f" in *.py) python3 -m py_compile "$f" 2>/dev/null || bad=$((bad + 1)) ;;
                  *) bash -n "$f" 2>/dev/null || bad=$((bad + 1)) ;; esac
done
[ "$bad" -eq 0 ] && t_ok "suite and live-harness scripts parse" || \
    t_not_ok "suite and live-harness scripts parse" "$bad file(s) failed"

# Python sources of the live harness compile.
bad=0
for f in "$REPO"/scripts/vgpu_vm.py "$REPO"/tools/guest-diag/qga_fetch.py \
         "$REPO"/tools/guest-diag/scrub_pin_qmp.py; do
    [ -f "$f" ] || continue
    python3 -m py_compile "$f" 2>/dev/null || bad=$((bad + 1))
done
[ "$bad" -eq 0 ] && t_ok "host python harness compiles" || \
    t_not_ok "host python harness compiles" "$bad file(s) failed"

# The expectations file must name every gate the tests branch on.
. "$HERE/expectations.env" 2>/dev/null || true
for k in EXPECT_GL_PIXELS EXPECT_CUDA_BATTERY EXPECT_X_DDX; do
    case "$(eval "printf '%s' \"\${$k:-}\"")" in
        open|closed) t_ok "expectation $k is set" ;;
        *) t_not_ok "expectation $k is set" "missing or invalid" ;;
    esac
done

# Performance thresholds must be numeric (nightly lane uses them).
for k in PERF_GSP_ARM_MS_MAX PERF_CUDA_MAIL_MS_MAX PERF_GL_FRAME_MS_MAX; do
    v=$(eval "printf '%s' \"\${$k:-}\"")
    case "$v" in ''|*[!0-9]*) t_not_ok "perf threshold $k is numeric" "got '$v'" ;;
                  *) t_ok "perf threshold $k is numeric ($v)" ;; esac
done

rm -rf "$REPO/scripts/__pycache__" "$REPO/tools/guest-diag/__pycache__" 2>/dev/null || true
t_finish
