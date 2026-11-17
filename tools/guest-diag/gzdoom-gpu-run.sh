#!/bin/bash
# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026 Open-IOV contributors
#
# gzdoom-gpu-run.sh - run INSIDE the guest: launch GZDoom on the best
# available GL path and detach, so the desktop launcher/terminal returns.
#
# Modes (GZ_MODE):
#   auto      native NVIDIA GLX if glxinfo says so; else the validated
#             gz_es.so + gz_view shim; else the software renderer (honest,
#             labelled, NOT acceptable for the final video)
#   native    X11 + GZDoom's OpenGL backend on the X server's GLX
#   shim      SDL offscreen + real NVIDIA EGL via gz_es.so, frames shown by
#             gz_view (the c1040/c1041 path; needs /tmp/gz_es_selftest.ok)
#   software  GZDoom software renderer (llvmpipe not used; labelled)
#
# The script never waits on GZDoom and never kills it; the scene driver owns
# the process lifetime.  It writes:
#   /tmp/gzdoom-mode       native|shim|software
#   /tmp/gzdoom-run.log    launcher log
#   /tmp/gzdoom-native.log | /tmp/gzdoom-egl.log | /tmp/gzdoom-sw.log
set -u

export HOME="${HOME:-/root}"
export PATH="/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin"
export DISPLAY="${DISPLAY:-:0}"

GZDOOM_BIN="${GZDOOM_BIN:-/opt/gzdoom/gzdoom}"
WAD="${WAD:-/usr/share/games/doom/freedoom2.wad}"
GZ_MODE="${GZ_MODE:-auto}"
GZ_SECS="${GZ_SECS:-120}"
GZ_ARGS="${GZ_ARGS:--playdemo demo1}"

log() { printf '%s %s\n' "$(date +%H:%M:%S)" "$*"; }

gl_renderer() {
    timeout 15 glxinfo -B 2>/dev/null |
        sed -n 's/^ *OpenGL renderer string: //p' | head -1
}

if [ ! -x "$GZDOOM_BIN" ]; then
    log "GZDOOM_MISSING $GZDOOM_BIN"
    echo "missing" >/tmp/gzdoom-mode
    exit 2
fi
if [ ! -f "$WAD" ]; then
    log "WAD_MISSING $WAD"
    echo "missing" >/tmp/gzdoom-mode
    exit 2
fi

RENDERER=$(gl_renderer)
case "$GZ_MODE" in
    auto)
        case "$RENDERER" in
            *NVIDIA*|*nvidia*)
                case "$RENDERER" in
                    *llvmpipe*|*softpipe*|*swrast*) GZ_MODE=software ;;
                    *) GZ_MODE=native ;;
                esac
                ;;
            *)
                if [ -f /tmp/gz_es_selftest.ok ] && [ -x /tmp/gz_view ] &&
                   [ -f /tmp/gzdoom_pbuf_run.sh ]; then
                    GZ_MODE=shim
                else
                    GZ_MODE=software
                fi
                ;;
        esac
        ;;
esac

echo "$GZ_MODE" >/tmp/gzdoom-mode
log "GZ_RUN mode=$GZ_MODE renderer=${RENDERER:-unknown} display=$DISPLAY"

case "$GZ_MODE" in
    native)
        nohup env DISPLAY="$DISPLAY" SDL_VIDEODRIVER=x11 \
            "$GZDOOM_BIN" -iwad "$WAD" \
            +set vid_fullscreen 0 +set vid_defwidth 1280 +set vid_defheight 720 \
            +set vid_preferbackend 0 +vid_rendermode 4 \
            -nosound -nomusic +map MAP01 \
            >/tmp/gzdoom-native.log 2>&1 &
        echo $! >/tmp/gzdoom.pid
        ;;
    shim)
        if [ ! -f /tmp/gzdoom_pbuf_run.sh ] || [ ! -x /tmp/gz_view ]; then
            log "GZ_SHIM_MISSING falling back to software"
            GZ_MODE=software
            echo "$GZ_MODE" >/tmp/gzdoom-mode
            nohup env DISPLAY="$DISPLAY" SDL_VIDEODRIVER=x11 \
                LIBGL_ALWAYS_SOFTWARE=1 GALLIUM_DRIVER=llvmpipe \
                "$GZDOOM_BIN" -iwad "$WAD" \
                +set vid_fullscreen 0 +set vid_defwidth 1280 +set vid_defheight 720 \
                +vid_rendermode 0 -nosound -nomusic +map MAP01 \
                >/tmp/gzdoom-sw.log 2>&1 &
            echo $! >/tmp/gzdoom.pid
        else
            GZ_EGL=1 GZ_DETACH=1 TIMEOUT="$GZ_SECS" \
                GZLOG=/tmp/gzdoom-egl.log GZ_ARGS="$GZ_ARGS" \
                bash /tmp/gzdoom_pbuf_run.sh >/tmp/gzdoom-shim.log 2>&1
            nohup env DISPLAY="$DISPLAY" /tmp/gz_view /dev/shm/gzframes.bin \
                >/tmp/gz_view.log 2>&1 &
            echo $! >/tmp/gz_view.pid
        fi
        ;;
    software)
        nohup env DISPLAY="$DISPLAY" SDL_VIDEODRIVER=x11 \
            LIBGL_ALWAYS_SOFTWARE=1 GALLIUM_DRIVER=llvmpipe \
            "$GZDOOM_BIN" -iwad "$WAD" \
            +set vid_fullscreen 0 +set vid_defwidth 1280 +set vid_defheight 720 \
            +vid_rendermode 0 -nosound -nomusic +map MAP01 \
            >/tmp/gzdoom-sw.log 2>&1 &
        echo $! >/tmp/gzdoom.pid
        ;;
    *)
        log "GZ_MODE_UNKNOWN $GZ_MODE"
        exit 2
        ;;
esac

# Give the renderer a moment to print its banner; never block on it.
sleep 3
case "$GZ_MODE" in
    native)
        grep -E 'GL_RENDERER|GL_VERSION|Using device' /tmp/gzdoom-native.log 2>/dev/null |
            tail -3 | tee -a /tmp/gzdoom-run.log || true
        ;;
    shim)
        grep -E '\[gzes\]|GL_RENDERER|GL_VERSION' /tmp/gzdoom-egl.log 2>/dev/null |
            tail -5 | tee -a /tmp/gzdoom-run.log || true
        ;;
    software)
        grep -iE 'render|software' /tmp/gzdoom-sw.log 2>/dev/null |
            tail -3 | tee -a /tmp/gzdoom-run.log || true
        ;;
esac
log "GZ_LAUNCHED mode=$GZ_MODE"
exit 0
