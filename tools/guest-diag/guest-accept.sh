#!/bin/bash
# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026 Open-IOV contributors
#
# guest-accept.sh - run INSIDE the guest: the guest-side acceptance suite.
# It is the same suite the final video shows running in a terminal.
#
#   bash /tmp/guest-accept.sh [--cuda] [--gl] [--gz] [--quick]
#
# Coverage:
#   * real NVIDIA adapter + stock driver version (nvidia-smi)
#   * CUDA device visibility and kernel completion (battery binaries in /tmp)
#   * real NVIDIA GL context through the gz_es shim (desktop 4.x, no
#     llvmpipe/softpipe/swiftshader) and frame readback (nonblack count)
#   * glxgears/glxinfo on :0 when an X server is healthy (renderer + FPS)
#   * optional short GZDoom EGL run (--gz) with renderer + frame count
#
# Output is TAP plus machine-readable measurement lines (GL_FRAME, PERF).
# Exit 0 when every assertion passed; 1 otherwise.  It never reboots, never
# kills the driver and never touches QEMU.
set -u
export PATH="/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin"

CUDA_DIR="${CUDA_DIR:-/tmp}"
CUDA_TIMEOUT="${CUDA_TIMEOUT:-20}"
CUDA_LIST="${CUDA_LIST:-victory_mail vector_add}"
DO_CUDA=0 DO_GL=0 DO_GZ=0
for a in "$@"; do
    case "$a" in
        --cuda) DO_CUDA=1 ;;
        --gl) DO_GL=1 ;;
        --gz) DO_GZ=1 ;;
        --quick) DO_CUDA=1; DO_GL=1 ;;
        *) ;;
    esac
done
[ "$DO_CUDA$DO_GL$DO_GZ" = "000" ] && { DO_CUDA=1; DO_GL=1; }

i=0 fail=0
ok()    { i=$((i + 1)); printf 'ok guest.%d - %s\n' "$i" "$1"; }
notok() { i=$((i + 1)); fail=$((fail + 1)); printf 'not ok guest.%d - %s # %s\n' "$i" "$1" "${2:-failed}"; }
skip()  { i=$((i + 1)); printf 'ok guest.%d - %s # SKIP %s\n' "$i" "$1" "${2:-}"; }
say()   { printf '%s\n' "$*"; }

say "=== Open-IOV guest acceptance $(date -Is) ==="

# ---- 1. adapter + driver ------------------------------------------------
smi=$(nvidia-smi 2>&1)
# The table-header line ("NVIDIA-SMI 570.144 | Driver Version ...") also
# matches the name pattern; query the real adapter name first.
name=$(nvidia-smi --query-gpu=name --format=csv,noheader 2>/dev/null | head -1)
[ -n "$name" ] || name=$(printf '%s\n' "$smi" | sed -n 's/.*| *\(NVIDIA[^|]*\) *|.*/\1/p' | grep -v '^NVIDIA-SMI' | head -1)
drv=$(nvidia-smi --query-gpu=driver_version --format=csv,noheader 2>/dev/null | head -1)
cudaver=$(printf '%s\n' "$smi" | sed -n 's/.*CUDA Version: *\([0-9.]*\).*/\1/p' | head -1)
say "ADAPTER name=$name driver=$drv cuda=$cudaver"
if printf '%s' "$smi" | grep -qi 'NVIDIA'; then ok "nvidia-smi sees the NVIDIA adapter ($name)"; else notok "nvidia-smi sees the NVIDIA adapter" "$smi"; fi
case "$drv" in 570.*) ok "stock NVIDIA driver version is 570.x ($drv)" ;; '') notok "stock NVIDIA driver version" "no version" ;; *) notok "stock NVIDIA driver version is 570.x" "$drv" ;; esac
if printf '%s' "$name" | grep -qi 'RTX 2080'; then ok "adapter is the RTX 2080 Super"; else notok "adapter is the RTX 2080 Super" "$name"; fi

# ---- 2. CUDA functional -------------------------------------------------
cuda_dev=0
if [ "$DO_CUDA" = "1" ]; then
    for k in $CUDA_LIST; do
        bin="$CUDA_DIR/$k"
        if [ ! -x "$bin" ]; then skip "CUDA $k" "missing $bin"; continue; fi
        out="$CUDA_DIR/accept.out.$k"
        rcfile="$out.rc"
        rm -f "$rcfile"
        start_ms=$(date +%s%3N)
        # Never block the suite on a battery test: a UVM/GR wait can leave the
        # process in D state where even SIGKILL is unreapable (c899 class).
        # Run it in the background and poll a wall-clock budget instead.
        ( timeout -s KILL "$CUDA_TIMEOUT" "$bin" >"$out" 2>&1; echo $? >"$rcfile" ) &
        n=0
        while [ ! -f "$rcfile" ] && [ "$n" -lt $((CUDA_TIMEOUT + 8)) ]; do
            sleep 1
            n=$((n + 1))
        done
        if [ -f "$rcfile" ]; then rc=$(cat "$rcfile"); else rc=137; fi
        ms=$(( $(date +%s%3N) - start_ms ))
        dev=$(grep -m1 '^DEVICE ' "$out" || true)
        [ -n "$dev" ] && cuda_dev=1
        say "CUDA_TEST $k rc=$rc ms=$ms $(printf '%s' "$dev" | head -c 120)"
        if [ "$rc" -eq 137 ] || [ "$rc" -eq 124 ]; then
            notok "CUDA $k kernel completes" "timeout ${CUDA_TIMEOUT}s (UVM/GR wait)"
        elif grep -q '^STATUS OK' "$out"; then
            ok "CUDA $k completes (STATUS OK, ${ms} ms)"
        else
            notok "CUDA $k completes (STATUS OK)" "rc=$rc; $(tail -1 "$out")"
        fi
    done
    [ "$cuda_dev" = "1" ] && ok "CUDA device is visible to the runtime" || notok "CUDA device is visible to the runtime"
else
    skip "CUDA functional" "not requested"
fi

# ---- 3. GL context + frame ---------------------------------------------
if [ "$DO_GL" = "1" ]; then
    if [ -x /tmp/gz_es_selftest ]; then
        glout=$(timeout -s KILL 90 /tmp/gz_es_selftest 2>&1)
        rc=$?
        rend=$(printf '%s\n' "$glout" | sed -n 's/.*renderer=\([^ ]*\).*/\1/p' | head -1)
        say "GL_CONTEXT rc=$rc renderer=$rend"
        if printf '%s' "$glout" | grep -qE 'version=[34]\.[0-9]+\.?[0-9]* NVIDIA'; then
            ok "real NVIDIA GL context ($rend)"
        else
            notok "real NVIDIA GL context" "no NVIDIA version string"
        fi
        if printf '%s' "$glout" | grep -qiE 'llvmpipe|softpipe|swiftshader|softpoly'; then
            notok "no software rasteriser in the GL path" "software renderer string present"
        else
            ok "no software rasteriser in the GL path"
        fi
        nb=$(printf '%s\n' "$glout" | sed -n 's/.*nonblack=\([0-9]*\).*/\1/p' | sort -n | tail -1)
        nb=${nb:-0}
        say "GL_FRAME nonblack=$nb"
        if [ "$nb" -gt 1000 ]; then
            ok "GL frame readback is non-black ($nb pixels)"
        else
            notok "GL frame readback is non-black" "nonblack=$nb"
        fi
    else
        skip "GL context/frame" "gz_es_selftest not pushed"
    fi

    # glxgears on a healthy X: renderer + FPS (informational + assertion)
    if [ -n "${DISPLAY:-}" ] && timeout 5 xdpyinfo >/dev/null 2>&1; then
        gx=$(timeout -s KILL 20 glxgears -info 2>&1)
        grend=$(printf '%s\n' "$gx" | sed -n 's/^GL_RENDERER = //p' | head -1)
        [ -z "$grend" ] && grend=$(printf '%s\n' "$gx" | sed -n 's/.*GL_RENDERER[:=] *//p' | head -1)
        fps=$(printf '%s\n' "$gx" | sed -n 's/^\([0-9]*\) frames in \([0-9.]*\) seconds = \([0-9.]*\) FPS/\3/p' | tail -1)
        say "GLXGEARS renderer=$grend fps=${fps:-0}"
        case "$grend" in
            *NVIDIA*) ok "glxgears runs on the NVIDIA GLX renderer" ;;
            *llvmpipe*|*softpipe*|*swrast*) notok "glxgears uses hardware rendering" "$grend" ;;
            '') skip "glxgears renderer" "no renderer line" ;;
            *) notok "glxgears runs on the NVIDIA GLX renderer" "$grend" ;;
        esac
        [ -n "$fps" ] && say "PERF glxgears_fps=$fps"
    else
        skip "glxgears on :0" "no healthy X server"
    fi
else
    skip "GL functional" "not requested"
fi

# ---- 4. optional GZDoom EGL run ----------------------------------------
if [ "$DO_GZ" = "1" ] && [ -x /opt/gzdoom/gzdoom ]; then
    gzlog=/tmp/guest-accept-gz.log
    GZ_EGL=1 TIMEOUT="${GZ_TIMEOUT:-25}" GZLOG="$gzlog" \
        timeout -s KILL $(( ${GZ_TIMEOUT:-25} + 30 )) bash /tmp/gzdoom_pbuf_run.sh >/dev/null 2>&1
    rend=$(grep -m1 'GL_RENDERER' "$gzlog" 2>/dev/null)
    say "GZDOOM ${rend:-no-renderer-line}"
    if printf '%s' "$rend" | grep -qi 'NVIDIA'; then ok "GZDoom obtains a real NVIDIA GL context"; else notok "GZDoom obtains a real NVIDIA GL context" "$rend"; fi
    if grep -qiE 'llvmpipe|softpipe|swiftshader|softpoly' "$gzlog" 2>/dev/null; then
        notok "GZDoom uses no software renderer" "software string present"
    else
        ok "GZDoom uses no software renderer"
    fi
else
    [ "$DO_GZ" = "1" ] && skip "GZDoom EGL" "gzdoom not installed"
fi

say "GUEST_ACCEPT_RESULT $([ "$fail" -eq 0 ] && echo pass || echo fail) assertions=$i failed=$fail"
[ "$fail" -eq 0 ]
