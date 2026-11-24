#!/bin/bash
# mode-even-gate.sh - GUEST side: deterministic even nvClip modeNum gate.
#
# The first X server of a boot settles its shared screens[0].modeNum at an
# odd value (the GL client's __GL_DEV_MODESWITCH_TEST_COMPLETE bit); a
# restarted X server starts even and stays even.  This gate starts the
# tty-owned NoScanout X used by the campaign, verifies the shared word, and
# restarts X until it is even.  It then optionally runs a command as the
# first GL client, with DISPLAY exported, and prints the evidence lines.
#
# One mdev, stock guest driver, no software rasteriser, no guest memory
# writes: the word is only sampled through /proc/<Xorg>/fd.
#
# Usage (guest, as root):
#   mode-even-gate.sh [tag] [command ...]
# Env:
#   CFG   X config (default /etc/X11/xorg.conf)
#   DISP  X display (default :1)
#   VT    VT to own (default 2)
#   SETTLE_SECONDS  wait after X socket before sampling (default 12)
#   MAX_RESTARTS    restart attempts (default 4)
#
# Output contract (stdout):
#   X_START <uptime>
#   MODE <n>
#   X_RESTART <n> <before> -> <after>
#   X_EVEN <pid> <mode>
#   X_ODD <mode>            (gate failure; exit 20)
set -u
TAG="${1:-mn}"
shift || true
CMD=("$@")
CFG="${CFG:-/etc/X11/xorg.conf}"
DISP="${DISP:-:1}"
VT="${VT:-2}"
SETTLE_SECONDS="${SETTLE_SECONDS:-12}"
MAX_RESTARTS="${MAX_RESTARTS:-4}"
WORK=/tmp/$TAG
mkdir -p "$WORK"
SUMMARY=$WORK/summary.txt
: > "$SUMMARY"
say() { echo "$*" | tee -a "$SUMMARY"; }

# The campaign boots are only reliable after a settled system; the first X
# of an early boot is the one that is most likely to fail ScreenInit.
UP=$(cut -d' ' -f1 /proc/uptime | cut -d. -f1)
while [ "$UP" -lt 240 ]; do sleep 5; UP=$(cut -d' ' -f1 /proc/uptime | cut -d. -f1); done
say "UPTIME_OK $UP"

mode() { /tmp/guest_mode.sh 2>/dev/null; }

start_x() {
    openvt -c "$VT" -- /usr/bin/Xorg "$DISP" -keeptty -noreset -ac \
        -config "$CFG" -logfile "$WORK/X.log" >>"$WORK/openvt.log" 2>&1 &
    for _ in $(seq 1 150); do
        [ -S "/tmp/.X11-unix/X${DISP#:}" ] && return 0
        sleep 0.2
    done
    return 1
}

kill_x() {
    pkill -x Xorg 2>/dev/null
    for _ in $(seq 1 40); do pgrep -x Xorg >/dev/null || break; sleep 0.25; done
}

kill_x
start_x || { say "X_SOCKET_FAIL"; exit 21; }
say "X_START $(cut -d' ' -f1 /proc/uptime)"
sleep "$SETTLE_SECONDS"
M=$(mode)
say "MODE $M"
n=0
while [ "$M" != "MODENUM 2" ] && [ "$M" != "MODENUM 4" ] && [ $n -lt "$MAX_RESTARTS" ]; do
    n=$((n+1))
    say "X_RESTART $n $M"
    kill_x
    start_x || { say "X_SOCKET_FAIL $n"; exit 21; }
    sleep 4
    M=$(mode)
    say "X_RESTART $n $M"
done
if [ "$M" != "MODENUM 2" ] && [ "$M" != "MODENUM 4" ]; then
    say "X_ODD $M"
    exit 20
fi
XPID=$(pgrep -x Xorg | head -1)
say "X_EVEN $XPID $M"

if [ "${#CMD[@]}" -gt 0 ]; then
    export DISPLAY="$DISP"
    "${CMD[@]}"
    say "CMD_RC $?"
    say "MODE_AFTER $(mode)"
fi
exit 0
