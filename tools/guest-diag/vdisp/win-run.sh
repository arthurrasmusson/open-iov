#!/bin/bash
# win-run.sh - GUEST side: proven no-scanout X + even-modeNum gate + GZDoom
# on X11 with a guest virtual-display capture sink (sdl_cap.so reads the real
# GL back buffer at swap; ffmpeg encodes it).  One mdev, native GL only.
set -u
TAG="${1:-w1}"
DISP=:0
CFG="${CFG:-/etc/X11/xorg.conf}"
WORK=/tmp/$TAG
mkdir -p "$WORK"
SUMMARY=$WORK/summary.txt
: > "$SUMMARY"
say() { echo "$*" | tee -a "$SUMMARY"; }

say "modeset=$(grep -c 'nvidia-drm.modeset=1' /proc/cmdline)"
UP=$(cut -d' ' -f1 /proc/uptime | cut -d. -f1)
while [ "$UP" -lt 240 ]; do sleep 5; UP=$(cut -d' ' -f1 /proc/uptime | cut -d. -f1); done
say "uptime_ok $UP"

start_x() {
    local unit="xorgv$1"
    pkill -x Xorg 2>/dev/null
    for i in $(seq 1 40); do pgrep -x Xorg >/dev/null || break; sleep 0.25; done
    systemctl reset-failed "$unit" 2>/dev/null
    systemd-run --unit="$unit" --collect --setenv=HOME=/root \
        /usr/bin/Xorg "$DISP" -config "$CFG" -logfile "$WORK/X-$1.log" \
        >/dev/null 2>&1
    sleep 6
    timeout 10 env DISPLAY="$DISP" xdpyinfo >/dev/null 2>&1 && return 0
    return 1
}

X_OK=0
for try in 1 2 3 4 5; do
    if start_x "$try"; then
        M=$(/tmp/guest_mode.sh --pid "$(pgrep -x Xorg | head -1)" 2>/dev/null)
        say "x_try=$try $M"
        if [ "$M" = "MODENUM 2" ] || [ "$M" = "MODENUM 0" ] || [ "$M" = "MODENUM 4" ]; then
            X_OK=1
            say "x_even_gate=PASS try=$try $M"
            break
        fi
        say "x_odd_restart try=$try $M"
    else
        say "x_screeninit_fail try=$try"
    fi
    sleep 2
done
[ "$X_OK" = "1" ] || { say "FINAL=FAIL x_gate"; exit 20; }
say "X_PID=$(pgrep -x Xorg | head -1)"

# Keep-alive provider so later clients keep the GLX screen device.
setsid env DISPLAY="$DISP" timeout 400 /tmp/glburn 380 >"$WORK/burn.log" 2>&1 </dev/null &
BURN=$!
sleep 1

# Buffer/FBO gate as a later client (keep-alive makes this reliable).
DISPLAY="$DISP" timeout 60 /tmp/globjprobe2 >"$WORK/obj.log" 2>&1
say "OBJ_RC=$?"
sed 's/^/OBJ /' "$WORK/obj.log" | tee -a "$SUMMARY"
say "MODE_AFTER_OBJ $(/tmp/guest_mode.sh 2>/dev/null)"

BUFFER_OK=$(grep -c 'BUFFER_DATA err=0x0' "$WORK/obj.log")
MAP_OK=$(grep -c 'MAP_RANGE ptr=0x' "$WORK/obj.log")
NONBLACK=$(sed -n 's/.*PROBE WINDOW nonblack=\([0-9]*\).*/\1/p' "$WORK/obj.log" | tail -1)
say "GATE buffer_ok=$BUFFER_OK map_ok=$MAP_OK probe_nonblack=${NONBLACK:-0}"
if [ "$BUFFER_OK" = "0" ] || [ "$MAP_OK" = "0" ]; then
    say "FINAL=FAIL vbo_gate"
    kill "$BURN" 2>/dev/null
    exit 21
fi

# --- Guest virtual-display capture: real GL back buffer at swap -> mp4.
FIFO=$WORK/cap.fifo
rm -f "$FIFO"; mkfifo "$FIFO"
ffmpeg -hide_banner -loglevel warning -f rawvideo -pix_fmt rgba \
    -video_size 1280x720 -framerate 20 -i "$FIFO" \
    -c:v libx264 -preset ultrafast -crf 20 -pix_fmt yuv420p \
    -movflags +faststart "$WORK/gzdoom-x11-vgpu.mp4" \
    >"$WORK/ffmpeg.log" 2>&1 &
FF=$!
sleep 1

say "GZ_START $(date +%s)"
setsid env DISPLAY="$DISP" SDL_VIDEODRIVER=x11 \
    LD_PRELOAD=/tmp/sdl_cap.so GZCAP_FIFO="$FIFO" GZCAP_W=1280 GZCAP_H=720 \
    stdbuf -oL -eL timeout 90 /opt/gzdoom/gzdoom \
    -iwad /usr/share/games/doom/freedoom2.wad -nosound -nomusic \
    -width 1280 -height 720 \
    +set vid_fullscreen 0 +set vid_defwidth 1280 +set vid_defheight 720 \
    +set vid_preferbackend 0 +vid_rendermode 4 +map MAP01 \
    >"$WORK/gz.log" 2>&1 </dev/null &
GZ=$!
sleep 4
say "GZ_PID=$GZ"
for t in 5 10 20 40 60; do
    sleep 5
    say "t=$t gz=$(kill -0 "$GZ" 2>/dev/null && echo Y || echo N) mode=$(/tmp/guest_mode.sh 2>/dev/null) size=$(stat -c %s "$WORK/gzdoom-x11-vgpu.mp4" 2>/dev/null || echo 0)"
done
kill -TERM "$GZ" 2>/dev/null
sleep 3
kill -TERM "$FF" 2>/dev/null
sleep 2
kill -KILL "$GZ" "$FF" 2>/dev/null
kill "$BURN" 2>/dev/null
say "MP4_SIZE=$(stat -c %s "$WORK/gzdoom-x11-vgpu.mp4" 2>/dev/null || echo 0)"
say "GZ_TAIL_BEGIN"
tail -30 "$WORK/gz.log" | tee -a "$SUMMARY"
say "GZ_TAIL_END"
say "FINAL=DONE"
exit 0
