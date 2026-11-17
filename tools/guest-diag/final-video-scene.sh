#!/bin/bash
# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026 Open-IOV contributors
#
# final-video-scene.sh - run INSIDE the guest: deterministic scene driver for
# the final Open-IOV vGPU deliverable video.
#
# The host-side orchestrator (final-video-record.sh) starts the guest-side
# capture, calls `all` (or one step), then stops the capture and pulls the
# files over QGA.  Every step is idempotent, bounded and safe:
#   * never touches QEMU, the mdev, the kernel modules or the NVIDIA driver;
#   * only stops scene processes by exact name (gzdoom, gz_view, glxgears,
#     chrome, xfce4-terminal, light-locker, screensavers);
#   * backgrounds every GUI process and uses `timeout` for anything that can
#     block in a GPU wait.
#
# X server policy: use a healthy Xorg+NVIDIA X server when one exists
# (VIDEO_X_MODE=auto), otherwise start Xvfb on the first free display.  The
# video is honest about the mode: the Xvfb fallback is a working desktop but
# its GL is Mesa llvmpipe and the host checklist marks it NOT publishable.
#
# Commands:
#   preflight          print environment/versions, do not start X
#   x-server-up        start/reuse the X server only
#   x-session-up       start/reuse XFCE (WM + desktop)
#   desktop            scene: XFCE desktop
#   nvsmi              scene: terminal with nvidia-smi
#   gz-start           scene: launch GZDoom from a desktop launcher
#   gz-move            walk/turn GZDoom (native/software modes)
#   gz-stop            stop GZDoom/gz_view
#   glxgears           scene: glxgears window
#   chrome             scene: Chrome chrome://gpu window
#   cuda               scene: CUDA battery terminal
#   suite              scene: Open-IOV acceptance suite in a terminal (TAP)
#   all                full scene in video order (CUDA last, highest risk)
#   record-start       start the guest ffmpeg x11grab capture
#   record-stop        stop/finalize the capture
#   probe-gl           run gz_es_selftest (only when the GL gate is green)
#   prep-services      stop non-essential background services for the take
#   install-launchers  install the GZDoom desktop launcher
#   stop               stop scene processes (leaves X and the recording alone)
#   status             print current scene state
#
# Environment (all overridable):
#   VIDEO_GEOM=1280x800     capture geometry (1920x1080 only when verified)
#   CAPTURE_FPS=30          x11grab frame rate
#   VIDEO_X_MODE=auto       auto|xorg|xvfb
#   DESKTOP_SECS=8          desktop segment length
#   NVSMI_HOLD=25           nvidia-smi terminal hold
#   GZ_SECS=40              GZDoom segment length
#   GLXGEARS_SECS=25        glxgears segment length
#   CHROME_SECS=25          Chrome segment length
#   CUDA_SECS=120           CUDA battery wall-clock budget
#   CUDA_HOLD=20            post-battery terminal hold
#   SUITE_SECS=150          acceptance-suite terminal budget
#   SUITE_HOLD=20           post-suite terminal hold
#   GZ_MODE=auto            auto|native|shim|software
#   GZ_PROBE=0              1 = allow gz_es_selftest in gz-start
#
# Outputs (pulled by the host orchestrator):
#   /tmp/final-video-raw.mkv        guest capture (Matroska, truncation-safe)
#   /tmp/final-video-markers.log    MARK <epoch_ms> <event> [detail]
#   /tmp/final-video-scene.log      scene log
#   /tmp/final-video-mode           X mode / renderer / GZ mode
#   /tmp/nvsmi.log                  nvidia-smi output
#   /tmp/glxgears.log               glxgears -info output
#   /tmp/gzdoom-*.log               GZDoom output
#   /tmp/chrome.log                 Chrome GPU log
#   /tmp/cuda-battery.log           CUDA battery output
set -u

export HOME="${HOME:-/root}"
export PATH="/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin"
umask 022

SCENELOG=/tmp/final-video-scene.log
MARKERS=/tmp/final-video-markers.log
MODEFILE=/tmp/final-video-mode
DISPLAYFILE=/tmp/final-video-display
RAWFILE=/tmp/final-video-raw.mkv
FFLOG=/tmp/final-video-ffmpeg.log
UNIT=final-video-ffmpeg
GEOM="${VIDEO_GEOM:-1280x800}"
CAPFPS="${CAPTURE_FPS:-30}"
XMODE="${VIDEO_X_MODE:-auto}"
XDISPLAY="${XDISPLAY:-}"
WAD="${WAD:-/usr/share/games/doom/freedoom2.wad}"
GZDOOM_BIN="${GZDOOM_BIN:-/opt/gzdoom/gzdoom}"
FONT="${FONT:-Monospace 16}"

log() { printf '%s %s\n' "$(date +%H:%M:%S)" "$*"; }
mark() { printf 'MARK %s %s\n' "$(date +%s%3N)" "$*" >>"$MARKERS"; log "MARK $*"; }
have() { command -v "$1" >/dev/null 2>&1; }
count() { pgrep -c -x "$1" 2>/dev/null || true; }

display_ok() {
    [ -n "$XDISPLAY" ] || return 1
    DISPLAY="$XDISPLAY" timeout 5 xdpyinfo >/dev/null 2>&1
}

xorg_healthy() {
    DISPLAY=:0 timeout 5 xdpyinfo >/dev/null 2>&1 || return 1
    pgrep -x Xorg >/dev/null 2>&1 || return 1
    local r
    r=$(DISPLAY=:0 timeout 15 glxinfo -B 2>/dev/null |
        sed -n 's/^ *OpenGL renderer string: //p' | head -1)
    [ -n "$r" ] || return 1
    case "$r" in
        *llvmpipe*|*softpipe*|*swrast*|*softpipe*) return 1 ;;
    esac
    return 0
}

gl_renderer() {
    [ -n "$XDISPLAY" ] || return 1
    DISPLAY="$XDISPLAY" timeout 15 glxinfo -B 2>/dev/null |
        sed -n 's/^ *OpenGL renderer string: //p' | head -1
}

start_xvfb() {   # start_xvfb <display-number>
    local n="$1" d=":$1" i
    pkill -x Xvfb 2>/dev/null || true
    sleep 1
    rm -f "/tmp/.X${n}-lock" "/tmp/.X11-unix/X${n}"
    nohup Xvfb "$d" -screen 0 "${GEOM}x24" -nolisten tcp -ac \
        >"/tmp/final-video-xvfb-${n}.log" 2>&1 &
    for i in $(seq 1 20); do
        DISPLAY="$d" timeout 2 xdpyinfo >/dev/null 2>&1 && {
            XDISPLAY="$d"
            XMODE=xvfb
            return 0
        }
        sleep 0.5
    done
    return 1
}

x_server_up() {
    if [ -z "$XDISPLAY" ] && [ -f "$DISPLAYFILE" ]; then
        XDISPLAY=$(cat "$DISPLAYFILE" 2>/dev/null || true)
    fi
    case "$XMODE" in
        xorg)
            if ! xorg_healthy; then
                log "XORG_REQUIRED_BUT_NOT_HEALTHY"
                return 1
            fi
            XDISPLAY=:0
            XMODE=xorg
            ;;
        xvfb)
            if display_ok && pgrep -x Xvfb >/dev/null 2>&1; then
                XMODE=xvfb
            elif DISPLAY=:0 timeout 5 xdpyinfo >/dev/null 2>&1 &&
                 pgrep -x Xorg >/dev/null 2>&1; then
                start_xvfb 1 || return 1
            else
                start_xvfb 0 || start_xvfb 1 || return 1
            fi
            ;;
        auto|*)
            if xorg_healthy; then
                XDISPLAY=:0
                XMODE=xorg
            elif display_ok; then
                if pgrep -x Xvfb >/dev/null 2>&1; then
                    XMODE=xvfb
                else
                    XMODE=xorg
                fi
            else
                start_xvfb 0 || start_xvfb 1 || return 1
            fi
            ;;
    esac
    echo "$XDISPLAY" >"$DISPLAYFILE"
    log "X_SERVER display=$XDISPLAY mode=$XMODE"
    return 0
}

x_session_up() {
    x_server_up || return 1
    export DISPLAY="$XDISPLAY"
    xset s off 2>/dev/null || true
    xset -dpms 2>/dev/null || true
    xset s noblank 2>/dev/null || true
    pkill -x light-locker 2>/dev/null || true
    pkill -x gnome-screensaver 2>/dev/null || true
    pkill -x xscreensaver 2>/dev/null || true
    pkill -x nm-applet 2>/dev/null || true
    pkill -x xfce4-notifyd 2>/dev/null || true
    if ! pgrep -x xfce4-session >/dev/null 2>&1; then
        nohup env DISPLAY="$XDISPLAY" HOME="$HOME" \
            dbus-launch --exit-with-session startxfce4 \
            >/tmp/final-video-xfce.log 2>&1 &
    fi
    local i
    for i in $(seq 1 40); do
        pgrep -x xfwm4 >/dev/null 2>&1 &&
            pgrep -x xfdesktop >/dev/null 2>&1 && break
        sleep 0.5
    done
    if ! pgrep -x xfwm4 >/dev/null 2>&1; then
        nohup env DISPLAY="$XDISPLAY" xfwm4 --replace \
            >/tmp/final-video-xfwm4.log 2>&1 &
    fi
    if ! pgrep -x xfdesktop >/dev/null 2>&1; then
        nohup env DISPLAY="$XDISPLAY" xfdesktop \
            >/tmp/final-video-xfdesktop.log 2>&1 &
    fi
    sleep 2
    xsetroot -solid '#20303f' 2>/dev/null || true
    pkill -x light-locker 2>/dev/null || true
    write_mode
    log "X_SESSION wm=$(pgrep -x xfwm4 >/dev/null 2>&1 && echo OK || echo MISSING) desktop=$(pgrep -x xfdesktop >/dev/null 2>&1 && echo OK || echo MISSING)"
    return 0
}

term() {   # term <title> <shell command>
    local title="$1" cmd="$2"
    nohup env DISPLAY="$XDISPLAY" HOME="$HOME" \
        xfce4-terminal --display="$XDISPLAY" --title "$title" --maximize \
        --font="$FONT" --hide-menubar --hide-toolbar \
        -x bash -lc "$cmd" >/tmp/final-video-term.log 2>&1 &
    sleep 1
}

write_mode() {
    {
        echo "XMODE=$XMODE"
        echo "XDISPLAY=$XDISPLAY"
        echo "GL_RENDERER=$(gl_renderer 2>/dev/null || echo unknown)"
        echo "GZ_MODE=${GZ_MODE_REPORTED:-unknown}"
        echo "GEOM=$GEOM"
        echo "CAPFPS=$CAPFPS"
    } >"$MODEFILE"
}

preflight() {
    log "PREFLIGHT host=$(hostname) date=$(date -Is)"
    echo "--- nvidia-smi"
    timeout 25 nvidia-smi --query-gpu=name,driver_version,memory.total,memory.used --format=csv,noheader 2>&1 || echo NVSMI_FAIL
    echo "--- X"
    if display_ok; then
        echo "X_OK display=$XDISPLAY"
        echo "GL_RENDERER=$(gl_renderer 2>/dev/null || echo unknown)"
    else
        echo "X_NOT_UP"
    fi
    echo "--- tools"
    for f in "$GZDOOM_BIN" "$WAD" /usr/bin/glxgears /usr/bin/glxinfo /usr/bin/ffmpeg \
             /usr/bin/ffprobe /usr/bin/xdotool /usr/bin/xdpyinfo /usr/bin/xsetroot \
             /usr/bin/gtk-launch /tmp/gzdoom_pbuf_run.sh /tmp/gz_es.so /tmp/gz_view \
             /tmp/gz_es_selftest /tmp/cuda-battery.sh; do
        [ -e "$f" ] && echo "HAVE $f" || echo "MISSING $f"
    done
    if have google-chrome; then
        echo "HAVE google-chrome $(google-chrome --version 2>/dev/null | head -1)"
    else
        echo "MISSING google-chrome"
    fi
    echo "--- capture"
    ffmpeg -hide_banner -devices 2>/dev/null | grep -q x11grab &&
        echo "HAVE ffmpeg x11grab" || echo "MISSING ffmpeg x11grab"
    ffmpeg -hide_banner -encoders 2>/dev/null | grep -q libx264 &&
        echo "HAVE libx264" || echo "MISSING libx264"
    echo "--- disk"
    df -h /tmp | tail -1
    echo "--- processes"
    echo "Xorg=$(count Xorg) Xvfb=$(count Xvfb) xfwm4=$(count xfwm4) gzdoom=$(count gzdoom)"
    log "PREFLIGHT_DONE"
}

prep_services() {
    log "PREP_SERVICES start"
    local s
    for s in snapd.service snapd.socket snapd.seeded.service snapd.apparmor.service \
             snapd.autoimport.service snapd.core-fixup.service \
             unattended-upgrades.service apt-daily.timer apt-daily-upgrade.timer \
             packagekit.service packagekit-offline-update.service \
             ModemManager.service avahi-daemon.service avahi-daemon.socket \
             cups.service cups-browsed.service cups.path cups.socket \
             whoopsie.path apport.service pollinate.service ua-timer.timer \
             fwupd-refresh.timer lxd-installer.socket sysstat.service \
             open-vm-tools.service bluetooth.service wpa_supplicant.service \
             evolution-data-server.service; do
        systemctl stop "$s" 2>/dev/null || true
    done
    timeout 60 cloud-init status --wait >/dev/null 2>&1 || true
    log "PREP_SERVICES_DONE"
}

install_launchers() {
    local dirs="/usr/share/applications /root/.local/share/applications /root/Desktop"
    local d
    [ -d /home/ubuntu ] && dirs="$dirs /home/ubuntu/.local/share/applications /home/ubuntu/Desktop"
    for d in $dirs; do
        mkdir -p "$d" 2>/dev/null || true
    done
    local desktop
    desktop='[Desktop Entry]
Type=Application
Name=GZDoom (vGPU)
Comment=GZDoom on the real NVIDIA 570.144 vGPU
Exec=bash /tmp/gzdoom-gpu-run.sh
Icon=applications-games
Terminal=false
Categories=Game;'
    for d in $dirs; do
        printf '%s\n' "$desktop" >"$d/GZDoom-vGPU.desktop" 2>/dev/null || true
        chmod 644 "$d/GZDoom-vGPU.desktop" 2>/dev/null || true
        [ "$d" = /home/ubuntu/Desktop ] || [ "$d" = /home/ubuntu/.local/share/applications ] && \
            chown ubuntu:ubuntu "$d/GZDoom-vGPU.desktop" 2>/dev/null || true
    done
    update-desktop-database /usr/share/applications >/dev/null 2>&1 || true
    if display_ok; then
        local p
        for p in /desktop-icons/file-icons/show-filesystem \
                 /desktop-icons/file-icons/show-home \
                 /desktop-icons/file-icons/show-trash; do
            DISPLAY="$XDISPLAY" xfconf-query -c xfce4-desktop -p "$p" -n -t bool -s true \
                >/dev/null 2>&1 || \
            DISPLAY="$XDISPLAY" xfconf-query -c xfce4-desktop -p "$p" -s true \
                >/dev/null 2>&1 || true
        done
        DISPLAY="$XDISPLAY" xfdesktop --reload >/dev/null 2>&1 || true
    fi
    log "LAUNCHERS_INSTALLED"
}

probe_gl() {
    mark PROBE_GL_START
    if [ ! -x /tmp/gz_es_selftest ] || [ ! -f /tmp/gz_es.so ]; then
        log "PROBE_GL_MISSING"
        mark PROBE_GL_END rc=missing
        return 1
    fi
    log "PROBE_GL start (bounded 60s; a D-state process here means the GR gate is open)"
    timeout -k 5 60 /tmp/gz_es_selftest /tmp/gz_es.so >/tmp/gz_es_selftest.log 2>&1
    local rc=$?
    if [ "$rc" -eq 0 ]; then
        touch /tmp/gz_es_selftest.ok
        log "PROBE_GL_OK"
    else
        rm -f /tmp/gz_es_selftest.ok
        log "PROBE_GL_FAIL rc=$rc"
    fi
    tail -5 /tmp/gz_es_selftest.log 2>/dev/null || true
    mark PROBE_GL_END rc="$rc"
    return "$rc"
}

desktop() {
    mark SCENE_START desktop
    x_session_up || { mark SCENE_END desktop; return 1; }
    sleep "${DESKTOP_SECS:-8}"
    mark SCENE_END desktop
}

nvsmi() {
    mark SCENE_START nvsmi
    x_session_up || { mark SCENE_END nvsmi; return 1; }
    term "nvidia-smi - RTX 2080 SUPER / 570.144 (real vGPU)" \
        "clear; echo '=== nvidia-smi (guest vGPU, real NVIDIA driver) ==='; nvidia-smi | tee /tmp/nvsmi.log; echo; nvidia-smi --query-gpu=name,driver_version,memory.total,memory.used,utilization.gpu --format=csv | tee -a /tmp/nvsmi.log; echo; nvidia-smi -L | tee -a /tmp/nvsmi.log; echo; echo 'real NVIDIA 570.144 in the guest vGPU'; sleep ${NVSMI_HOLD:-25}"
    sleep $(( ${NVSMI_HOLD:-25} + 4 ))
    DISPLAY="$XDISPLAY" xdotool search --name "nvidia-smi - RTX" windowclose \
        >/dev/null 2>&1 || true
    mark SCENE_END nvsmi
}

gz_start() {
    mark SCENE_START gzdoom
    x_session_up || { mark SCENE_END gzdoom; return 1; }
    install_launchers
    rm -f /tmp/gzdoom-mode /tmp/gzdoom-run.log
    term "Launch GZDoom (vGPU desktop launcher)" \
        "gtk-launch GZDoom-vGPU || bash /tmp/gzdoom-gpu-run.sh; sleep 2"
    local i
    for i in $(seq 1 30); do
        [ -f /tmp/gzdoom-mode ] && break
        sleep 1
    done
    if [ ! -f /tmp/gzdoom-mode ]; then
        log "GZ_MODE_FILE_MISSING direct-launch"
        nohup env DISPLAY="$XDISPLAY" bash /tmp/gzdoom-gpu-run.sh \
            >/tmp/gzdoom-run.log 2>&1 &
        sleep 5
    fi
    GZ_MODE_REPORTED=$(cat /tmp/gzdoom-mode 2>/dev/null || echo unknown)
    for i in $(seq 1 20); do
        DISPLAY="$XDISPLAY" xdotool search --class gzdoom >/dev/null 2>&1 && break
        DISPLAY="$XDISPLAY" xdotool search --name "GZDoom -> real NVIDIA" \
            >/dev/null 2>&1 && break
        sleep 1
    done
    local w
    if [ "$GZ_MODE_REPORTED" = native ] || [ "$GZ_MODE_REPORTED" = software ]; then
        w=$(DISPLAY="$XDISPLAY" xdotool search --class gzdoom 2>/dev/null | head -1)
        [ -n "$w" ] && DISPLAY="$XDISPLAY" xdotool set_window \
            --name "GZDoom - Freedoom Phase 2 ($GZ_MODE_REPORTED; NVIDIA 570.144)" \
            "$w" >/dev/null 2>&1 || true
    else
        w=$(DISPLAY="$XDISPLAY" xdotool search --name "GZDoom -> real NVIDIA" \
            2>/dev/null | head -1)
        [ -n "$w" ] && DISPLAY="$XDISPLAY" xdotool set_window \
            --name "GZDoom - Freedoom Phase 2 (GPU frames; NVIDIA 570.144)" \
            "$w" >/dev/null 2>&1 || true
    fi
    write_mode
    if [ "$GZ_MODE_REPORTED" = shim ] && [ -f /dev/shm/gzframes.bin ]; then
        local nb
        nb=$(od -An -tu4 -j16 -N4 /dev/shm/gzframes.bin 2>/dev/null | tr -d ' ')
        echo "${nb:-0}" >/tmp/gzdoom-nonblack
        log "GZ_NONBLACK=${nb:-unknown}"
    fi
    log "GZ_MODE=$GZ_MODE_REPORTED"
    mark GZ_MODE "$GZ_MODE_REPORTED"
    return 0
}

gz_move() {
    local n="${1:-1}" i w
    if [ "$(cat /tmp/gzdoom-mode 2>/dev/null || echo unknown)" = shim ]; then
        log "GZ_MOVE demo-playback (offscreen EGL path)"
        return 0
    fi
    w=$(DISPLAY="$XDISPLAY" xdotool search --class gzdoom 2>/dev/null | head -1)
    [ -n "$w" ] && {
        DISPLAY="$XDISPLAY" xdotool windowactivate "$w" >/dev/null 2>&1 || true
        DISPLAY="$XDISPLAY" xdotool windowfocus "$w" >/dev/null 2>&1 || true
    }
    for i in $(seq 1 "$n"); do
        DISPLAY="$XDISPLAY" xdotool keydown w 2>/dev/null || true
        sleep 1.2
        DISPLAY="$XDISPLAY" xdotool keyup w 2>/dev/null || true
        DISPLAY="$XDISPLAY" xdotool key Right 2>/dev/null || true
        sleep 0.6
        DISPLAY="$XDISPLAY" xdotool keydown a 2>/dev/null || true
        sleep 0.6
        DISPLAY="$XDISPLAY" xdotool keyup a 2>/dev/null || true
        DISPLAY="$XDISPLAY" xdotool key Left 2>/dev/null || true
        sleep 0.4
    done
    mark GZ_MOVE_DONE
}

gz_stop() {
    pkill -x gzdoom 2>/dev/null || true
    pkill -x gz_view 2>/dev/null || true
    sleep 1
    pkill -9 -x gzdoom 2>/dev/null || true
    pkill -9 -x gz_view 2>/dev/null || true
    mark SCENE_END gzdoom
}

glxgears() {
    mark SCENE_START glxgears
    x_session_up || { mark SCENE_END glxgears; return 1; }
    nohup env DISPLAY="$XDISPLAY" /usr/bin/glxgears -info -geometry 1180x680 \
        >/tmp/glxgears.log 2>&1 &
    sleep 2
    local w
    w=$(DISPLAY="$XDISPLAY" xdotool search --name glxgears 2>/dev/null | head -1)
    [ -n "$w" ] && {
        DISPLAY="$XDISPLAY" xdotool windowsize "$w" 1180 680 >/dev/null 2>&1 || true
        DISPLAY="$XDISPLAY" xdotool windowmove "$w" 50 60 >/dev/null 2>&1 || true
        DISPLAY="$XDISPLAY" xdotool windowactivate "$w" >/dev/null 2>&1 || true
    }
    sleep "${GLXGEARS_SECS:-25}"
    pkill -x glxgears 2>/dev/null || true
    mark SCENE_END glxgears
}

chrome() {
    mark SCENE_START chrome
    x_session_up || { mark SCENE_END chrome; return 1; }
    if ! have google-chrome; then
        log "CHROME_MISSING"
        mark CHROME_MISSING
        mark SCENE_END chrome
        return 0
    fi
    rm -rf /tmp/chrome-final-video
    nohup env DISPLAY="$XDISPLAY" google-chrome \
        --no-sandbox --disable-dev-shm-usage \
        --user-data-dir=/tmp/chrome-final-video \
        --no-first-run --no-default-browser-check \
        --disable-session-crashed-bubble \
        --use-gl=angle --use-angle=gl --ignore-gpu-blocklist \
        --enable-gpu-rasterization --enable-zero-copy \
        --enable-logging=stderr --log-level=0 --v=1 \
        --new-window chrome://gpu >/tmp/chrome.log 2>&1 &
    sleep 10
    local w
    w=$(DISPLAY="$XDISPLAY" xdotool search --name "chrome://gpu" 2>/dev/null | head -1)
    [ -n "$w" ] && {
        DISPLAY="$XDISPLAY" xdotool windowsize "$w" 1200 740 >/dev/null 2>&1 || true
        DISPLAY="$XDISPLAY" xdotool windowmove "$w" 40 30 >/dev/null 2>&1 || true
        DISPLAY="$XDISPLAY" xdotool windowactivate "$w" >/dev/null 2>&1 || true
    }
    sleep "${CHROME_SECS:-25}"
    pkill -x chrome 2>/dev/null || true
    mark SCENE_END chrome
}

suite() {
    mark SCENE_START suite
    x_session_up || { mark SCENE_END suite; return 1; }
    if [ ! -x /tmp/guest-accept.sh ]; then
        log "GUEST_ACCEPT_MISSING"
        mark SUITE_MISSING
        mark SCENE_END suite
        return 0
    fi
    term "Open-IOV acceptance suite - guest (CUDA + GL)" \
        "clear; echo '=== Open-IOV guest acceptance suite: CUDA + GL + GZDoom ==='; bash /tmp/guest-accept.sh --cuda --gl --gz | tee /tmp/guest-accept.log; echo; echo '--- end of suite (TAP above; real NVIDIA 570.144) ---'; sleep ${SUITE_HOLD:-20}"
    sleep $(( ${SUITE_SECS:-150} + 5 ))
    DISPLAY="$XDISPLAY" xdotool search --name "acceptance suite" windowclose \
        >/dev/null 2>&1 || true
    mark SCENE_END suite
}

cuda() {
    mark SCENE_START cuda
    x_session_up || { mark SCENE_END cuda; return 1; }
    if [ ! -x /tmp/cuda-battery.sh ]; then
        log "CUDA_BATTERY_MISSING"
        mark CUDA_MISSING
        mark SCENE_END cuda
        return 0
    fi
    term "CUDA battery - guest vGPU (real driver 570.144)" \
        "clear; echo '=== CUDA battery: guest /dev/nvidia via vgsp (real 570.144) ==='; bash /tmp/cuda-battery.sh | tee /tmp/cuda-battery.log; echo; echo '--- nvidia-smi after the battery ---'; nvidia-smi | head -15; echo; echo '--- end of battery (honest results above) ---'; sleep ${CUDA_HOLD:-20}"
    sleep $(( ${CUDA_SECS:-120} + 5 ))
    DISPLAY="$XDISPLAY" xdotool search --name "CUDA battery" windowclose \
        >/dev/null 2>&1 || true
    mark SCENE_END cuda
}

stop_scene() {
    local p
    for p in gzdoom gz_view glxgears chrome; do
        pkill -x "$p" 2>/dev/null || true
    done
    sleep 1
    for p in gzdoom gz_view glxgears chrome; do
        pkill -9 -x "$p" 2>/dev/null || true
    done
    pkill -x xfce4-terminal 2>/dev/null || true
    log "SCENE_STOPPED"
}

record_start() {
    x_server_up || return 1
    systemctl stop "$UNIT" 2>/dev/null || true
    systemctl reset-failed "$UNIT" 2>/dev/null || true
    rm -f "$RAWFILE" "$MARKERS" "$FFLOG"
    : >"$MARKERS"
    local xauth=()
    [ -n "${XAUTHORITY:-}" ] && xauth=(--setenv=XAUTHORITY="$XAUTHORITY")
    systemd-run --unit="$UNIT" --collect \
        --property=StandardOutput=append:"$FFLOG" \
        --property=StandardError=append:"$FFLOG" \
        --setenv=DISPLAY="$XDISPLAY" "${xauth[@]}" \
        /usr/bin/ffmpeg -hide_banner -loglevel warning -nostdin -y \
        -f x11grab -draw_mouse 0 -framerate "$CAPFPS" -video_size "$GEOM" \
        -i "${XDISPLAY}.0+0,0" \
        -c:v libx264 -preset ultrafast -crf 16 -pix_fmt yuv420p \
        -g 30 -keyint_min 30 -sc_threshold 0 -threads 2 -t 600 \
        -f matroska "$RAWFILE" || {
            log "RECORD_START_FAILED"
            cat "$FFLOG" 2>/dev/null || true
            return 1
        }
    sleep 2
    if ! systemctl is-active --quiet "$UNIT"; then
        log "RECORD_START_FAILED unit inactive"
        cat "$FFLOG" 2>/dev/null || true
        return 1
    fi
    mark RECORD_START
    echo "RECORDING unit=$UNIT file=$RAWFILE geom=$GEOM fps=$CAPFPS display=$XDISPLAY"
}

record_stop() {
    if systemctl is-active --quiet "$UNIT"; then
        systemctl stop "$UNIT" 2>/dev/null || true
        local i
        for i in $(seq 1 30); do
            systemctl is-active --quiet "$UNIT" || break
            sleep 1
        done
        if systemctl is-active --quiet "$UNIT"; then
            systemctl kill -s KILL "$UNIT" 2>/dev/null || true
        fi
    fi
    systemctl reset-failed "$UNIT" 2>/dev/null || true
    mark RECORD_STOP
    ls -l "$RAWFILE" 2>/dev/null || true
    ffprobe -v error -show_entries format=duration,size \
        -show_entries stream=width,height,r_frame_rate,avg_frame_rate,nb_frames \
        -of default=noprint_wrappers=1 "$RAWFILE" 2>/dev/null || true
}

status() {
    echo "XMODE=$XMODE XDISPLAY=$XDISPLAY"
    echo "Xorg=$(count Xorg) Xvfb=$(count Xvfb) xfwm4=$(count xfwm4) xfdesktop=$(count xfdesktop)"
    echo "gzdoom=$(count gzdoom) gz_view=$(count gz_view) glxgears=$(count glxgears) chrome=$(count chrome)"
    systemctl is-active "$UNIT" 2>/dev/null || true
    [ -f "$RAWFILE" ] && ls -l "$RAWFILE"
    [ -f "$MODEFILE" ] && cat "$MODEFILE"
}

all() {
    exec > >(tee -a "$SCENELOG") 2>&1
    log "ALL start geom=$GEOM fps=$CAPFPS xmode=$XMODE"
    stop_scene
    x_server_up || { mark FAIL x_server; return 1; }
    desktop
    nvsmi
    gz_start
    sleep "${GZ_SECS:-40}"
    gz_move 1
    sleep 5
    gz_stop
    glxgears
    chrome
    suite
    cuda
    stop_scene
    write_mode
    mark ALL_DONE
    log "ALL done"
}

case "${1:-status}" in
    preflight) preflight ;;
    x-server-up) x_server_up ;;
    x-session-up) x_session_up ;;
    desktop) desktop ;;
    nvsmi) nvsmi ;;
    gz-start) gz_start ;;
    gz-move) gz_move "${2:-1}" ;;
    gz-stop) gz_stop ;;
    glxgears) glxgears ;;
    chrome) chrome ;;
    cuda) cuda ;;
    suite) suite ;;
    all) all ;;
    record-start) record_start ;;
    record-stop) record_stop ;;
    probe-gl) probe_gl ;;
    prep-services) prep_services ;;
    install-launchers) install_launchers ;;
    stop) stop_scene ;;
    status) status ;;
    *)
        echo "usage: $0 {preflight|x-server-up|x-session-up|desktop|nvsmi|gz-start|gz-move|gz-stop|glxgears|chrome|cuda|suite|all|record-start|record-stop|probe-gl|prep-services|install-launchers|stop|status}" >&2
        exit 2
        ;;
esac
