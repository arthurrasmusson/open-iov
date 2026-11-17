#!/bin/bash
# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026 Open-IOV contributors
#
# final-video-record.sh - host-side one-command orchestrator for the final
# Open-IOV vGPU deliverable video.
#
# It assumes the live stack is already up (cycle-r1780.sh) and the guest is
# booted with QGA at /tmp/qemu-guest-agent.sock.  It never starts, stops or
# kills QEMU, never touches the mdev/modules/driver, and never reboots.
#
# What it does:
#   1. host + guest preflight (QGA, nvidia-smi, X/GL renderer, tools);
#   2. pushes the guest scene/battery scripts and the CUDA battery binaries;
#   3. optionally stops non-essential guest services and installs Chrome;
#   4. starts the guest ffmpeg x11grab capture (or QMP screendump);
#   5. runs the deterministic scene (desktop, nvidia-smi, GZDoom, glxgears,
#      Chrome, CUDA battery - CUDA last because it is the highest-risk leg);
#   6. stops the capture, pulls the raw file + logs over QGA;
#   7. encodes 1280x800@30 H.264 CRF18 faststart with chapters, verifies
#      resolution/fps/duration/unique frames/black intervals and content;
#   8. prints a PASS/FAIL checklist and the exact publish command.
#
# Usage:
#   bash tools/guest-diag/final-video-record.sh
#   bash tools/guest-diag/final-video-record.sh --mode auto --scene all
#   bash tools/guest-diag/final-video-record.sh --mode xvfb --no-prepare
#   bash tools/guest-diag/final-video-record.sh --probe-gl --install-chrome
#   bash tools/guest-diag/final-video-record.sh --publish   # explicit
#
# Options:
#   --mode auto|xorg|xvfb   X server policy (default auto)
#   --capture x11grab|qmp   capture path (default x11grab)
#   --scene all|LIST        all (default) or comma-separated steps
#   --out DIR               output directory (default /tmp/opencode/final-video-<stamp>)
#   --prepare|--no-prepare  push/prepare guest (default prepare)
#   --probe-gl              run gz_es_selftest before the take (GL gate must be green)
#   --install-chrome        install google-chrome in the guest (needs guest network)
#   --publish               upload after a PASS (explicit; never automatic)
#   --keep-raw              keep the raw capture (default)
#   --clean                 remove the raw capture after encoding
set -uo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
REPO="$(cd "$HERE/../.." && pwd)"
VMEXEC=(sudo python3 "$REPO/scripts/vgpu_vm.py")
STAMP=$(date +%Y%m%d-%H%M%S)
OUTDIR="${OUTDIR:-/tmp/opencode/final-video-$STAMP}"
MODE="auto"
CAPTURE="x11grab"
SCENES="all"
PREPARE=1
PROBE_GL=0
INSTALL_CHROME=0
PUBLISH=0
KEEP_RAW=1

while [ "$#" -gt 0 ]; do
    case "$1" in
        --mode) MODE="${2:-}"; shift 2 ;;
        --capture) CAPTURE="${2:-}"; shift 2 ;;
        --scene) SCENES="${2:-}"; shift 2 ;;
        --out) OUTDIR="${2:-}"; shift 2 ;;
        --prepare) PREPARE=1; shift ;;
        --no-prepare) PREPARE=0; shift ;;
        --probe-gl) PROBE_GL=1; shift ;;
        --install-chrome) INSTALL_CHROME=1; shift ;;
        --publish) PUBLISH=1; shift ;;
        --keep-raw) KEEP_RAW=1; shift ;;
        --clean) KEEP_RAW=0; shift ;;
        -h|--help)
            sed -n '2,45p' "$0" | sed 's/^# \{0,1\}//'
            exit 0
            ;;
        *)
            echo "unknown option: $1" >&2
            exit 2
            ;;
    esac
done

case "$MODE" in auto|xorg|xvfb) ;; *) echo "--mode must be auto|xorg|xvfb" >&2; exit 2 ;; esac
case "$CAPTURE" in x11grab|qmp) ;; *) echo "--capture must be x11grab|qmp" >&2; exit 2 ;; esac

mkdir -p "$OUTDIR"
LOG="$OUTDIR/orchestrator.log"
exec > >(tee -a "$LOG") 2>&1

note() { printf '[%s] %s\n' "$(date +%H:%M:%S)" "$*"; }
warn() { printf '[%s] WARN: %s\n' "$(date +%H:%M:%S)" "$*"; }
die()  { printf '[%s] FATAL: %s\n' "$(date +%H:%M:%S)" "$*" >&2; exit 1; }

CHECKS=()
check() {
    local status="$1" name="$2" detail="$3"
    CHECKS+=("$status|$name|$detail")
    printf '[%s] %-26s %s\n' "$status" "$name" "$detail"
}

run_gx() {   # run_gx <timeout> <output-file> <guest command>
    local timeout="$1" out="$2" cmd="$3"
    "${VMEXEC[@]}" exec --timeout "$timeout" "$cmd" >"$out" 2>&1
    return $?
}

FETCH_ERRORS=0
fetch() {    # fetch <guest path> <host path> [timeout]
    local t="${3:-300}"
    timeout "$t" python3 "$HERE/qga_fetch.py" "$1" "$2" >>"$OUTDIR/fetch.log" 2>&1
}

fetch_optional() {
    if [ "$FETCH_ERRORS" -ge 3 ]; then
        warn "skipping fetch (3 failures already): $1"
        return 0
    fi
    if ! fetch "$1" "$2" 60; then
        FETCH_ERRORS=$((FETCH_ERRORS + 1))
        warn "fetch failed: $1"
    fi
}

# ---------------------------------------------------------------------------
# 1. Host preflight
# ---------------------------------------------------------------------------
note "host preflight"
[ -S /tmp/qemu-guest-agent.sock ] || die "QGA socket missing: /tmp/qemu-guest-agent.sock"
[ -S /tmp/qemu-qmp.sock ] || warn "QMP socket missing: /tmp/qemu-qmp.sock"
sudo -n true 2>/dev/null || die "sudo without a password is required for the QGA socket"

QPID=""
if [ -r /tmp/qemu-harness.pid ]; then
    QPID=$(sudo cat /tmp/qemu-harness.pid 2>/dev/null | tr -dc '0-9')
fi
if [ -n "$QPID" ] && [ -d "/proc/$QPID" ] &&
   [ "$(cat "/proc/$QPID/comm" 2>/dev/null)" = "qemu-system-x86" ]; then
    note "QEMU pid $QPID (left untouched)"
else
    warn "QEMU pidfile missing or foreign; continuing (QGA is the authority)"
fi

if run_gx 20 "$OUTDIR/qga-ping.txt" "echo QGA_OK"; then
    grep -q QGA_OK "$OUTDIR/qga-ping.txt" || die "QGA did not answer"
    note "QGA OK"
else
    die "QGA exec failed (guest wedged?)"
fi

if run_gx 30 "$OUTDIR/nvidia-smi-pre.txt" \
    "nvidia-smi --query-gpu=name,driver_version,memory.total --format=csv,noheader"; then
    note "nvidia-smi: $(head -1 "$OUTDIR/nvidia-smi-pre.txt")"
else
    warn "nvidia-smi preflight failed"
fi

# ---------------------------------------------------------------------------
# 2. Prepare the guest (push tools, battery, services, launchers, Chrome)
# ---------------------------------------------------------------------------
if [ "$PREPARE" = 1 ]; then
    note "pushing guest tools"
    bash "$HERE/push_gl_tools.sh" >"$OUTDIR/push-gl-tools.log" 2>&1 ||
        warn "push_gl_tools.sh reported an error (see push-gl-tools.log)"
    note "pushing CUDA battery"
    bash "$HERE/push_cuda_battery.sh" >"$OUTDIR/push-cuda-battery.log" 2>&1 ||
        warn "push_cuda_battery.sh reported an error (see push-cuda-battery.log)"

    run_gx 120 "$OUTDIR/prep-services.txt" \
        "bash /tmp/final-video-scene.sh prep-services" || warn "prep-services failed"
    run_gx 60 "$OUTDIR/install-launchers.txt" \
        "bash /tmp/final-video-scene.sh install-launchers" || warn "install-launchers failed"

    if [ "$PROBE_GL" = 1 ]; then
        note "probing the GPU GL path (bounded; may leave a D-state process if the GR gate is open)"
        run_gx 90 "$OUTDIR/probe-gl.txt" \
            "bash /tmp/final-video-scene.sh probe-gl" || warn "probe-gl failed (software fallback)"
    fi

    if run_gx 20 "$OUTDIR/chrome-check.txt" "command -v google-chrome"; then
        note "Chrome present"
    elif [ "$INSTALL_CHROME" = 1 ]; then
        note "installing Chrome in the guest (needs guest network)"
        run_gx 600 "$OUTDIR/chrome-install.txt" \
            "timeout 540 bash -lc 'wget -q -O /tmp/google-chrome.deb https://dl.google.com/linux/direct/google-chrome-stable_current_amd64.deb && apt-get update && DEBIAN_FRONTEND=noninteractive apt-get install -y /tmp/google-chrome.deb'" ||
            warn "Chrome install failed (see chrome-install.txt)"
    else
        warn "Chrome missing; pass --install-chrome or install it before the final take"
    fi

    run_gx 60 "$OUTDIR/x-server-up.txt" \
        "VIDEO_X_MODE=$MODE bash /tmp/final-video-scene.sh x-server-up" ||
        warn "x-server-up failed"
    run_gx 60 "$OUTDIR/x-session-up.txt" \
        "bash /tmp/final-video-scene.sh x-session-up" ||
        warn "x-session-up failed"
fi

# ---------------------------------------------------------------------------
# 3. Guest preflight and mode
# ---------------------------------------------------------------------------
note "guest preflight"
run_gx 90 "$OUTDIR/preflight.txt" "bash /tmp/final-video-scene.sh preflight" ||
    warn "guest preflight returned nonzero"
sed -n '1,80p' "$OUTDIR/preflight.txt"

run_gx 15 "$OUTDIR/mode.txt" "cat /tmp/final-video-mode 2>/dev/null || true" || true
XMODE=$(sed -n 's/^XMODE=//p' "$OUTDIR/mode.txt" | head -1)
GL_RENDERER=$(sed -n 's/^GL_RENDERER=//p' "$OUTDIR/mode.txt" | head -1)
GEOM=$(sed -n 's/^GEOM=//p' "$OUTDIR/mode.txt" | head -1)
GEOM="${GEOM:-1280x800}"
note "X mode=${XMODE:-unknown} renderer=${GL_RENDERER:-unknown} geom=${GEOM}"

# ---------------------------------------------------------------------------
# 4. Start capture
# ---------------------------------------------------------------------------
QMP_PID=""
if [ "$CAPTURE" = "qmp" ]; then
    note "starting QMP screendump capture (15 fps)"
    mkdir -p "$OUTDIR/qmp"
    rm -f /tmp/final-video-stop
    python3 "$HERE/qmp_record.py" --out "$OUTDIR/qmp" --fps 15 \
        --until-file /tmp/final-video-stop >"$OUTDIR/qmp-record.log" 2>&1 &
    QMP_PID=$!
    sleep 3
    FIRST=$(find "$OUTDIR/qmp" -name 'f*.ppm' 2>/dev/null | head -1)
    if [ -z "$FIRST" ]; then
        die "QMP screendump produced no frames; use --capture x11grab"
    fi
    note "QMP first frame: $FIRST"
    YAVG=$(ffmpeg -v error -i "$FIRST" -vf "signalstats,metadata=print:key=lavfi.signalstats.YAVG" -f null - 2>&1 |
        sed -n 's/.*YAVG=//p' | head -1)
    if [ -n "${YAVG:-}" ] && awk -v y="$YAVG" 'BEGIN{exit !(y<5)}'; then
        die "QMP first frame is black (YAVG=$YAVG); use --capture x11grab"
    fi
else
    note "starting guest x11grab capture"
    run_gx 60 "$OUTDIR/record-start.txt" \
        "bash /tmp/final-video-scene.sh record-start" ||
        die "record-start failed (see record-start.txt)"
    grep -q RECORDING "$OUTDIR/record-start.txt" ||
        die "guest did not report RECORDING"
fi

# ---------------------------------------------------------------------------
# 5. Run the scene
# ---------------------------------------------------------------------------
if [ "$SCENES" = "all" ]; then
    note "running the full scene (CUDA last)"
    run_gx 420 "$OUTDIR/scene-all.log" "bash /tmp/final-video-scene.sh all" ||
        warn "scene returned nonzero (see scene-all.log)"
else
    IFS=',' read -r -a SCENE_ARR <<<"$SCENES"
    for s in "${SCENE_ARR[@]}"; do
        [ -n "$s" ] || continue
        note "running scene step: $s"
        run_gx 420 "$OUTDIR/scene-$s.log" "bash /tmp/final-video-scene.sh $s" ||
            warn "scene step $s returned nonzero"
    done
fi

# ---------------------------------------------------------------------------
# 6. Stop capture
# ---------------------------------------------------------------------------
if [ "$CAPTURE" = "qmp" ]; then
    note "stopping QMP capture"
    touch /tmp/final-video-stop
    wait "$QMP_PID" 2>/dev/null || true
else
    note "stopping guest capture"
    run_gx 90 "$OUTDIR/record-stop.txt" \
        "bash /tmp/final-video-scene.sh record-stop" ||
        warn "record-stop failed (guest may be wedged)"
    sed -n '1,20p' "$OUTDIR/record-stop.txt" 2>/dev/null || true
fi

# ---------------------------------------------------------------------------
# 7. Fetch files
# ---------------------------------------------------------------------------
note "fetching capture and logs"
RAW="$OUTDIR/raw.mkv"
if [ "$CAPTURE" = "x11grab" ]; then
    fetch /tmp/final-video-raw.mkv "$RAW" || die "could not fetch /tmp/final-video-raw.mkv"
else
    RAW=""
fi
fetch_optional /tmp/final-video-markers.log "$OUTDIR/markers.log"
fetch_optional /tmp/final-video-scene.log "$OUTDIR/scene.log"
fetch_optional /tmp/final-video-mode "$OUTDIR/mode-guest.txt"
fetch_optional /tmp/final-video-ffmpeg.log "$OUTDIR/ffmpeg-guest.log"
fetch_optional /tmp/nvsmi.log "$OUTDIR/nvsmi.log"
fetch_optional /tmp/glxgears.log "$OUTDIR/glxgears.log"
fetch_optional /tmp/gzdoom-native.log "$OUTDIR/gzdoom-native.log"
fetch_optional /tmp/gzdoom-egl.log "$OUTDIR/gzdoom-egl.log"
fetch_optional /tmp/gzdoom-sw.log "$OUTDIR/gzdoom-sw.log"
fetch_optional /tmp/gzdoom-run.log "$OUTDIR/gzdoom-run.log"
fetch_optional /tmp/gzdoom-mode "$OUTDIR/gzdoom-mode.txt"
fetch_optional /tmp/gzdoom-nonblack "$OUTDIR/gzdoom-nonblack.txt"
fetch_optional /tmp/chrome.log "$OUTDIR/chrome.log"
fetch_optional /tmp/cuda-battery.log "$OUTDIR/cuda-battery.log"

# ---------------------------------------------------------------------------
# 8. Encode
# ---------------------------------------------------------------------------
FINAL="$OUTDIR/final.mp4"
if [ "$CAPTURE" = "x11grab" ]; then
    [ -s "$RAW" ] || die "raw capture is empty or missing"
    note "encoding $FINAL (1280x800@30, H.264 CRF18, faststart)"
    ffmpeg -y -hide_banner -loglevel warning -i "$RAW" \
        -vf "fps=30,format=yuv420p" \
        -c:v libx264 -preset slow -crf 18 -profile:v high -level 4.1 \
        -movflags +faststart -an "$FINAL" ||
        die "host encode failed"
else
    note "encoding QMP frames to $FINAL"
    ffmpeg -y -hide_banner -loglevel warning -framerate 15 -start_number 1 \
        -i "$OUTDIR/qmp/f%06d.ppm" -vf "fps=30,format=yuv420p" \
        -c:v libx264 -preset slow -crf 18 -profile:v high -level 4.1 \
        -movflags +faststart -an "$FINAL" ||
        die "QMP encode failed"
fi

# Chapters from the scene markers (best effort).
T0=$(awk '$1=="MARK" && $3=="RECORD_START"{print $2; exit}' "$OUTDIR/markers.log" 2>/dev/null || true)
if [ -n "${T0:-}" ]; then
    awk -v t0="$T0" '
        $1=="MARK" && $3=="SCENE_START" {name=$4; start=$2}
        $1=="MARK" && $3=="SCENE_END" && name==$4 {
            s=(start-t0)/1000; e=($2-t0)/1000;
            if (s<0) s=0; if (e>s) printf "%s\t%d\t%d\n", name, s, e;
            name=""
        }
    ' "$OUTDIR/markers.log" >"$OUTDIR/chapters.tsv" 2>/dev/null || true
    if [ -s "$OUTDIR/chapters.tsv" ]; then
        {
            echo ";FFMETADATA1"
            while IFS=$'\t' read -r name s e; do
                case "$name" in
                    desktop) title="Desktop" ;;
                    nvsmi) title="nvidia-smi (real 570.144)" ;;
                    gzdoom) title="GZDoom" ;;
                    glxgears) title="glxgears" ;;
                    chrome) title="Chrome GPU" ;;
                    cuda) title="CUDA battery" ;;
                    *) title="$name" ;;
                esac
                echo "[CHAPTER]"
                echo "TIMEBASE=1/1000"
                echo "START=$s"
                echo "END=$e"
                echo "title=$title"
            done <"$OUTDIR/chapters.tsv"
        } >"$OUTDIR/chapters.txt"
        ffmpeg -y -hide_banner -loglevel warning -i "$FINAL" \
            -f ffmetadata -i "$OUTDIR/chapters.txt" \
            -map_metadata 1 -map_chapters 1 -codec copy "$OUTDIR/final-chapters.mp4" &&
            mv "$OUTDIR/final-chapters.mp4" "$FINAL" ||
            warn "chapter remux failed (video is still valid)"
    fi
fi

# ---------------------------------------------------------------------------
# 9. Verify
# ---------------------------------------------------------------------------
note "verifying $FINAL"
WIDTH=$(ffprobe -v error -select_streams v:0 -show_entries stream=width -of csv=p=0 "$FINAL" 2>/dev/null | head -1)
HEIGHT=$(ffprobe -v error -select_streams v:0 -show_entries stream=height -of csv=p=0 "$FINAL" 2>/dev/null | head -1)
FPS=$(ffprobe -v error -select_streams v:0 -show_entries stream=avg_frame_rate -of csv=p=0 "$FINAL" 2>/dev/null | head -1)
DUR=$(ffprobe -v error -show_entries format=duration -of csv=p=0 "$FINAL" 2>/dev/null | head -1)
FRAMES=$(ffprobe -v error -count_frames -select_streams v:0 -show_entries stream=nb_read_frames -of csv=p=0 "$FINAL" 2>/dev/null | head -1)
[ -n "$FRAMES" ] && [ "$FRAMES" != "N/A" ] || FRAMES=$(ffprobe -v error -select_streams v:0 -show_entries stream=nb_frames -of csv=p=0 "$FINAL" 2>/dev/null | head -1)
UNIQ=$(ffmpeg -v error -i "$FINAL" -map 0:v -f framemd5 - 2>/dev/null |
    awk -F, '!/^#/ {gsub(/ /,"",$6); print $6}' | sort -u | wc -l)
RAWFPS=""
if [ -n "${RAW:-}" ] && [ -f "$RAW" ]; then
    RAWFPS=$(ffprobe -v error -select_streams v:0 -show_entries stream=avg_frame_rate -of csv=p=0 "$RAW" 2>/dev/null | head -1)
fi
BLACK=$(ffmpeg -v info -i "$FINAL" -vf "blackdetect=d=0.5:pix_th=0.10" -an -f null - 2>&1 |
    grep -c blackdetect || true)
SIZE=$(stat -c%s "$FINAL" 2>/dev/null || echo 0)
SHA256=$(sha256sum "$FINAL" | awk '{print $1}')
MD5=$(md5sum "$FINAL" | awk '{print $1}')
{
    echo "sha256  $SHA256  $(basename "$FINAL")"
    echo "md5     $MD5  $(basename "$FINAL")"
    echo "size    $SIZE"
} >"$OUTDIR/SHA256SUMS"

check INFO "video" "${WIDTH}x${HEIGHT} fps=${FPS} dur=${DUR}s frames=${FRAMES} unique=${UNIQ} black_intervals=${BLACK} size=${SIZE}"
if [ -n "$RAWFPS" ]; then
    check INFO "raw_fps" "$RAWFPS"
    case "$RAWFPS" in
        30/1|30.0|30) ;;
        *) check WARN "raw_fps" "guest capture is $RAWFPS; final 30 fps duplicates frames" ;;
    esac
fi
check INFO "sha256" "$SHA256"
check INFO "md5" "$MD5"

if [ "${WIDTH}x${HEIGHT}" = "$GEOM" ]; then
    check PASS "resolution" "$GEOM"
else
    check FAIL "resolution" "expected $GEOM, got ${WIDTH}x${HEIGHT}"
fi
case "$FPS" in
    30/1|30.0|30) check PASS "fps" "$FPS" ;;
    *) check WARN "fps" "expected 30/1, got ${FPS:-unknown}" ;;
esac
awk -v d="${DUR:-0}" 'BEGIN{exit !(d>=120)}' &&
    check PASS "duration" "${DUR}s (>=120s)" ||
    check FAIL "duration" "${DUR}s (<120s)"
if [ "${UNIQ:-0}" -ge 300 ]; then
    check PASS "unique_frames" "$UNIQ"
else
    check FAIL "unique_frames" "$UNIQ (<300; capture may be static/black)"
fi
if [ "${BLACK:-0}" -le 2 ]; then
    check PASS "black_intervals" "$BLACK"
else
    check WARN "black_intervals" "$BLACK (check the video)"
fi

# Content checks from the pulled guest logs.
if [ -f "$OUTDIR/nvsmi.log" ] && grep -q '570\.144' "$OUTDIR/nvsmi.log" &&
   grep -qi 'RTX 2080 SUPER' "$OUTDIR/nvsmi.log"; then
    check PASS "nvidia-smi" "570.144 / RTX 2080 SUPER"
else
    check FAIL "nvidia-smi" "missing 570.144 or RTX 2080 SUPER in nvsmi.log"
fi

if [ -f "$OUTDIR/glxgears.log" ] && grep -qi 'GL_RENDERER.*NVIDIA' "$OUTDIR/glxgears.log" &&
   ! grep -Eqi 'llvmpipe|softpipe|swrast' "$OUTDIR/glxgears.log"; then
    check PASS "glxgears" "NVIDIA GL renderer"
else
    check FAIL "glxgears" "not NVIDIA (llvmpipe/softpipe/swrast or missing)"
fi

GZMODE=$(cat "$OUTDIR/gzdoom-mode.txt" 2>/dev/null || echo unknown)
if [ "$GZMODE" = "native" ] &&
   grep -qi 'GL_RENDERER.*NVIDIA' "$OUTDIR/gzdoom-native.log" 2>/dev/null; then
    check PASS "gzdoom" "native NVIDIA GLX"
elif [ "$GZMODE" = "shim" ] &&
     grep -qi 'renderer=NVIDIA' "$OUTDIR/gzdoom-egl.log" 2>/dev/null &&
     ! grep -Eqi 'llvmpipe|softpipe|swiftshader|softpoly' "$OUTDIR/gzdoom-egl.log" 2>/dev/null; then
    GZNB=$(cat "$OUTDIR/gzdoom-nonblack.txt" 2>/dev/null || echo 0)
    if [ "${GZNB:-0}" -gt 1000 ]; then
        check PASS "gzdoom" "NVIDIA EGL shim + gz_view (nonblack=$GZNB)"
    else
        check FAIL "gzdoom" "NVIDIA EGL shim but frames are black (nonblack=$GZNB; GR gate open)"
    fi
else
    check FAIL "gzdoom" "mode=${GZMODE} (software or missing NVIDIA renderer)"
fi

if [ -f "$OUTDIR/chrome.log" ] && grep -qi 'NVIDIA' "$OUTDIR/chrome.log" &&
   ! grep -qi 'SwiftShader' "$OUTDIR/chrome.log"; then
    check PASS "chrome" "NVIDIA/ANGLE in chrome.log"
elif [ -f "$OUTDIR/chrome.log" ]; then
    check WARN "chrome" "no NVIDIA marker (Chrome is optional; inspect chrome://gpu)"
else
    check WARN "chrome" "Chrome missing/skipped (optional)"
fi

if [ -f "$OUTDIR/cuda-battery.log" ] &&
   grep -q 'BATTERY_RESULT GREEN' "$OUTDIR/cuda-battery.log"; then
    check PASS "cuda_battery" "$(grep 'BATTERY_SUMMARY' "$OUTDIR/cuda-battery.log" | tail -1)"
elif [ -f "$OUTDIR/cuda-battery.log" ]; then
    check FAIL "cuda_battery" "$(grep 'BATTERY_SUMMARY' "$OUTDIR/cuda-battery.log" | tail -1)"
else
    check FAIL "cuda_battery" "no cuda-battery.log (battery missing or guest wedged)"
fi

if [ "$XMODE" = "xorg" ] && echo "${GL_RENDERER:-}" | grep -qi 'NVIDIA'; then
    check PASS "x_server" "Xorg + NVIDIA (${GL_RENDERER})"
else
    check FAIL "x_server" "mode=${XMODE:-unknown} renderer=${GL_RENDERER:-unknown} (GL gate open / software fallback)"
fi

# Final readiness: hard checks only (Chrome is a WARN).
FAILS=$(printf '%s\n' "${CHECKS[@]}" | grep -c '^FAIL|' || true)
if [ "${FAILS:-0}" -eq 0 ]; then
    FINAL_READY=YES
else
    FINAL_READY=NO
fi

{
    echo "FINAL_READY=$FINAL_READY"
    echo "OUTDIR=$OUTDIR"
    echo "FINAL=$FINAL"
    printf '%s\n' "${CHECKS[@]}"
} >"$OUTDIR/CHECKLIST.txt"

note "checklist written to $OUTDIR/CHECKLIST.txt"
echo
echo "================ FINAL VIDEO CHECKLIST ================"
printf '%s\n' "${CHECKS[@]}" | awk -F'|' '{printf "[%s] %-16s %s\n", $1, $2, $3}'
echo "-------------------------------------------------------"
echo "FINAL_READY=$FINAL_READY"
echo "video: $FINAL"
echo "sha256: $SHA256"
echo "md5:    $MD5"
echo "======================================================="

# ---------------------------------------------------------------------------
# 10. Publish (explicit only)
# ---------------------------------------------------------------------------
PUBLISH_CMD="$HOME/.claude/skills/files-upload/upload.sh open-iov-final-video-$(date +%Y%m%d) \"$FINAL\" \"$OUTDIR/SHA256SUMS\" \"$OUTDIR/CHECKLIST.txt\""
if [ "$PUBLISH" = 1 ]; then
    if [ "$FINAL_READY" = "YES" ]; then
        note "publishing (explicit --publish)"
        bash "$HOME/.claude/skills/files-upload/upload.sh" \
            "open-iov-final-video-$(date +%Y%m%d)" \
            "$FINAL" "$OUTDIR/SHA256SUMS" "$OUTDIR/CHECKLIST.txt" ||
            warn "upload failed"
    else
        warn "not publishing: FINAL_READY=NO"
    fi
else
    echo
    echo "To publish after human approval:"
    echo "  $PUBLISH_CMD"
fi

if [ "$KEEP_RAW" = 0 ] && [ -n "$RAW" ] && [ -f "$RAW" ]; then
    note "removing raw capture (--clean)"
    rm -f "$RAW"
fi

[ "$FINAL_READY" = "YES" ] && exit 0 || exit 1
