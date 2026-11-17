#!/bin/bash
# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026 Open-IOV contributors
# demo-video.sh - run INSIDE the guest: desktop + demo segments for the
# Open-IOV vGPU recording.
#
# The desktop X server is Xvfb (a sanctioned "working X server" for the video:
# the vGPU NVIDIA DDX hangs in ScreenInit and the virtio-gpu KMS scanout
# fails its mode set on this device).  The guest still runs the REAL NVIDIA
# 570.144 driver for nvidia-smi/CUDA and the vGPU 3D stream; GZDoom runs on
# Mesa llvmpipe here and its window title says so.
#
# Usage:
#   demo-video.sh x_up        start Xvfb :0 + XFCE
#   demo-video.sh term-nvsmi  terminal: nvidia-smi (held)
#   demo-video.sh gz-start    launch GZDoom windowed (llvmpipe GL)
#   demo-video.sh gz-move     walk/turn the player for visible motion
#   demo-video.sh gz-stop     stop GZDoom
#   demo-video.sh term-cuda   terminal: CUDA battery with visible results
#   demo-video.sh status
set -u
export DISPLAY=:0
export HOME=/root
GZLOG=/tmp/demo-gz.log
FONT="Monospace 16"

x_up() {
    pkill -x Xorg 2>/dev/null
    pkill -x Xvfb 2>/dev/null
    pkill -x xfwm4 2>/dev/null
    sleep 1
    rm -f /tmp/.X0-lock /tmp/.X11-unix/X0
    mkdir -p /tmp/.X11-unix
    nohup Xvfb :0 -screen 0 1280x800x24 -nolisten tcp -ac \
        > /tmp/demo-xvfb.log 2>&1 &
    for i in $(seq 1 20); do
        xdpyinfo >/dev/null 2>&1 && break
        sleep 0.5
    done
    xdpyinfo >/dev/null 2>&1 || { echo "X_FAIL"; tail -3 /tmp/demo-xvfb.log; return 1; }
    xsetroot -solid '#20303f' 2>/dev/null
    if ! pgrep -x xfce4-session >/dev/null; then
        nohup dbus-launch --exit-with-session startxfce4 >/tmp/demo-xfce.log 2>&1 &
    fi
    for i in $(seq 1 40); do
        pgrep -x xfwm4 >/dev/null && pgrep -x xfdesktop >/dev/null && break
        sleep 0.5
    done
    sleep 2
    echo "DESKTOP $(pgrep -x xfwm4 >/dev/null && echo WM_OK || echo WM_MISSING) $(pgrep -x xfdesktop >/dev/null && echo DESKTOP_OK || echo DESKTOP_MISSING)"
    xdpyinfo 2>/dev/null | awk '/dimensions:/ {print "SCREEN " $2}'
}

term() {   # term <title> <shell command>
    local title="$1" cmd="$2"
    nohup xfce4-terminal --display=:0 --title "$title" --maximize \
        --font="$FONT" --hide-menubar --hide-toolbar \
        -x bash -lc "$cmd" >/tmp/demo-term.log 2>&1 &
    sleep 1
}

term_nvsmi() {
    term "nvidia-smi - RTX 2080 SUPER / driver 570.144 (real vGPU)" \
        "clear; nvidia-smi; echo; nvidia-smi --query-gpu=name,driver_version,memory.total --format=csv; echo; nvidia-smi -L; echo; echo 'real NVIDIA 570.144 in the guest vGPU'; echo 'GZDoom here uses the software renderer (GPU-GL gate open; see project status).'; sleep 45"
}

gz_start() {
    pkill -x gzdoom 2>/dev/null
    sleep 1
    if [ ! -x /opt/gzdoom/gzdoom ]; then echo "GZ_MISSING"; return 1; fi
    WAD=/usr/share/games/doom/freedoom2.wad
    [ -f "$WAD" ] || WAD=/usr/share/games/doom/freedoom1.wad
    nohup env DISPLAY=:0 SDL_VIDEODRIVER=x11 LIBGL_ALWAYS_SOFTWARE=1 \
        GALLIUM_DRIVER=llvmpipe \
        /opt/gzdoom/gzdoom -iwad "$WAD" \
        +set vid_fullscreen 0 +set vid_defwidth 1280 +set vid_defheight 720 \
        +set vid_preferbackend 0 +vid_rendermode 4 \
        +set gl_pipeline_depth 2 +set gl_finishbeforeswap 0 \
        -nosound -nomusic +map MAP01 > "$GZLOG" 2>&1 &
    for i in $(seq 1 20); do
        grep -q 'GL_RENDERER' "$GZLOG" 2>/dev/null && break
        pgrep -x gzdoom >/dev/null || break
        sleep 1
    done
    if grep -q 'GL_RENDERER' "$GZLOG" 2>/dev/null; then
        echo "GZ_GL_PID=$(pgrep -x gzdoom | head -1)"
        grep -E 'GL_RENDERER|GL_VERSION' "$GZLOG" | head -2
    else
        echo "GZ_GL_FAILED (falling back to software renderer)"
        gz_sw
    fi
}

gz_sw() {
    pkill -x gzdoom 2>/dev/null
    sleep 1
    WAD=/usr/share/games/doom/freedoom2.wad
    [ -f "$WAD" ] || WAD=/usr/share/games/doom/freedoom1.wad
    nohup env DISPLAY=:0 SDL_VIDEODRIVER=x11 \
        /opt/gzdoom/gzdoom -iwad "$WAD" \
        +set vid_fullscreen 0 +set vid_defwidth 1280 +set vid_defheight 720 \
        +vid_rendermode 0 -nosound -nomusic +map MAP01 > "$GZLOG" 2>&1 &
    sleep 8
    local w
    w=$(xdotool search --class gzdoom 2>/dev/null | head -1)
    [ -n "$w" ] && { xdotool windowsize "$w" 1280 800; xdotool windowmove "$w" 0 0; xdotool set_window --name "GZDoom - Freedoom Phase 2 [software renderer; real NVIDIA 570.144 shown by nvidia-smi]" "$w"; xdotool windowactivate "$w"; } 2>/dev/null
    echo "GZ_SW_PID=$(pgrep -x gzdoom | head -1)"
    grep -iE 'render|using' "$GZLOG" | head -4
}

gz_title() {
    local t="$1"
    local w
    w=$(xdotool search --class gzdoom 2>/dev/null | head -1)
    [ -n "$w" ] && xdotool set_window --name "$t" "$w" 2>/dev/null
    echo "TITLE_SET $t"
}

gz_move() {
    local n="${1:-1}"
    local w
    w=$(xdotool search --class gzdoom 2>/dev/null | head -1)
    [ -n "$w" ] && { xdotool windowactivate "$w" 2>/dev/null; xdotool windowfocus "$w" 2>/dev/null; }
    for i in $(seq 1 "$n"); do
        xdotool keydown w; sleep 1.2; xdotool keyup w
        xdotool key Right; sleep 0.6
        xdotool keydown a; sleep 0.6; xdotool keyup a
        xdotool key Left; sleep 0.4
    done
    echo MOVE_DONE
}

gz_stop() { pkill -x gzdoom 2>/dev/null; sleep 1; pkill -9 -x gzdoom 2>/dev/null; echo GZ_STOPPED; }

term_cuda() {
    term "CUDA battery - guest vGPU (real driver 570.144)" \
        "clear; echo 'CUDA battery: guest /dev/nvidia via vgsp (real 570.144)'; echo; for k in victory_mail vector_add vecadd_loop; do if [ -x /tmp/\$k ]; then echo \"=== \$k\"; rm -f /tmp/out.\$k; timeout -s KILL 12 /tmp/\$k > /tmp/out.\$k 2>&1 & pid=\$!; n=0; while kill -0 \$pid 2>/dev/null && [ \$n -lt 16 ]; do sleep 1; n=\$((n+1)); done; grep -E '^(DEVICE|RESULT|STATUS|SUM|PASS|FAIL|KERNEL|ERROR)' /tmp/out.\$k 2>/dev/null | head -4; tail -2 /tmp/out.\$k 2>/dev/null; if kill -0 \$pid 2>/dev/null; then echo 'STATUS: timeout - kernel completion not observed (process unkillable in D state)'; else wait \$pid; echo \"rc=\$?\"; fi; echo; fi; done; echo '--- nvidia-smi after the battery ---'; nvidia-smi | head -12; echo; echo '--- end of battery (honest results above) ---'; sleep 40"
}

case "${1:-status}" in
x_up) x_up ;;
term-nvsmi) term_nvsmi ;;
gz-start) gz_start ;;
gz-sw) gz_sw ;;
gz-title) gz_title "${2:-GZDoom}" ;;
gz-move) gz_move "${2:-1}" ;;
gz-stop) gz_stop ;;
term-cuda) term_cuda ;;
status)
    echo "Xorg=$(pgrep -c Xorg) Xvfb=$(pgrep -c Xvfb) gzdoom=$(pgrep -c gzdoom) xfwm4=$(pgrep -c xfwm4)"
    xdpyinfo 2>/dev/null | awk '/dimensions:/ {print "SCREEN " $2}'
    ;;
*) echo "usage: $0 {x_up|term-nvsmi|gz-start|gz-sw|gz-title|gz-move|gz-stop|term-cuda|status}" >&2; exit 2 ;;
esac
