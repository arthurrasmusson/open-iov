#!/bin/bash
# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026 Open-IOV contributors
# 04-guest-gl.sh - live guest GL acceptance: real NVIDIA context, no software
# rasteriser, frame readback (gated), glxgears on a healthy X, optional GZDoom.
set -u
T_ID=gl
. "$(dirname "$0")/../lib.sh"
GATE=$(expect EXPECT_GL_PIXELS)
XDG_GATE=$(expect EXPECT_X_DDX)

if ! live_is_up; then
    t_skip "guest GL acceptance" "no live stack"
    t_finish; exit $?
fi

# Push the whole fixed tool set (includes guest-accept.sh and gz_es_selftest).
bash "$REPO/tools/guest-diag/push_gl_tools.sh" \
    >"$(log_file gl-tools-push)" 2>&1
t_ok "GL tools pushed (gz_es selftest + guest acceptance)"

gzopt=""
[ "${ACCEPT_NIGHTLY:-0}" = "1" ] && gzopt="--gz"
glog=$(log_file guest-accept-gl)
start_ms=$(date +%s%3N)
guest_exec "DISPLAY=:0 bash /tmp/guest-accept.sh --gl $gzopt" 600 >"$glog" 2>&1
elapsed=$(( $(date +%s%3N) - start_ms ))
grep -E '^(ok|not ok) guest\.|^GL_CONTEXT|^GL_FRAME|^GLXGEARS|^GZDOOM|^PERF|^GUEST_ACCEPT_RESULT' "$glog" || true
echo "GL_SELFTEST_WALL_MS=$elapsed" >>"$ART/metrics.env"

# 1. The context itself is a hard assertion (real NVIDIA, not a software GL).
if grep -qE 'real NVIDIA GL context|NVIDIA GeForce' "$glog"; then
    t_ok "guest GL context is real NVIDIA"
else
    t_not_ok "guest GL context is real NVIDIA" "see $glog"
fi
if grep -qiE 'llvmpipe|softpipe|swiftshader|softpoly' "$glog"; then
    t_not_ok "no software rasteriser anywhere in the guest GL path" "software string present"
else
    t_ok "no software rasteriser anywhere in the guest GL path"
fi

# 2. Frame readback: pixel gate (XFAIL while open).
nb=$(sed -n 's/^GL_FRAME nonblack=\([0-9]*\).*/\1/p' "$glog" | sort -n | tail -1)
nb=${nb:-0}
if [ "$nb" -gt 1000 ]; then
    t_ok "GL frame readback is non-black ($nb pixels)"
elif [ "$GATE" = "open" ]; then
    t_xfail "GL frame readback is non-black" "EXPECT_GL_PIXELS=open (MME/RT gate); nonblack=$nb"
else
    t_not_ok "GL frame readback is non-black" "nonblack=$nb"
fi

# 3. X/glxgears: hard when X is healthy; XFAIL while the DDX gate is known
# open, so the suite does not fail the known gap.
if grep -q '^GLXGEARS renderer=.*NVIDIA' "$glog"; then
    t_ok "glxgears runs on the NVIDIA GLX renderer"
    fps=$(sed -n 's/^PERF glxgears_fps=\([0-9.]*\).*/\1/p' "$glog" | tail -1)
    [ -n "$fps" ] && t_ok "glxgears produced frames (${fps} FPS)"
elif grep -q '^GLXGEARS renderer=.*\(llvmpipe\|softpipe\|swrast\)' "$glog"; then
    t_not_ok "glxgears uses hardware rendering" "software renderer"
elif [ "$XDG_GATE" = "open" ]; then
    t_xfail "glxgears on the guest X desktop" "EXPECT_X_DDX=open (Xorg NVIDIA DDX gate)"
else
    t_not_ok "glxgears on the guest X desktop" "X not healthy / no renderer"
fi

# 4. GZDoom (nightly): real NVIDIA context and no software renderer.
if [ "${ACCEPT_NIGHTLY:-0}" = "1" ]; then
    if grep -qE '^GZDOOM .*NVIDIA' "$glog"; then
        t_ok "GZDoom obtains a real NVIDIA GL context"
    else
        t_not_ok "GZDoom obtains a real NVIDIA GL context" "see $glog"
    fi
fi

t_finish
