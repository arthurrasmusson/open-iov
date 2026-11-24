#!/bin/bash
# fast-gl.sh - one-boot GL param matrix for the vGPU campaign.
# Usage: fast-gl.sh <tag> <module.ko> <params-file> "<combo>[;<combo>...]"
# Combo: "k=v,k=v" (module params writable under /sys/module/vgsp/parameters).
# Boots once, pushes tools, runs the guest GL selftest (45 s cap) per combo,
# captures the guest frame + the host journal window, then tears the stack
# down (exact-PID QEMU kill, mdev remove, rmmod vgsp, /dev/shm clean).
set -u
REPO=/home/rmcore/Git/integdev_gpu_drv/open-iov
TAG="${1:?tag}"; MOD="${2:-$REPO/kernel/vgsp.ko}"
PARAMS="${3:-$REPO/tests/acceptance/params-gl-r78.txt}"; COMBOS="${4:?combo}"
EV="$REPO/backups/evidence-20261002-victory/r1780/r63/fast-$TAG"
mkdir -p "$EV"
export VGPU_VM_DEBUG=0

log() { echo "[fast-gl $TAG] $*"; }

gexec() {
    local cmd="$1" tmo="${2:-90}"
    timeout -k 5 "$tmo" sudo -n env VGPU_VM_DEBUG=0 \
        python3 "$REPO/scripts/vgpu_vm.py" exec --timeout "$tmo" "$cmd" 2>&1
}

cleanup() {
    local qpid
    qpid=$(sudo cat /tmp/qemu-harness.pid 2>/dev/null | tr -dc '0-9')
    if [ -n "$qpid" ] && [ "$(cat "/proc/$qpid/comm" 2>/dev/null)" = "qemu-system-x86" ]; then
        sudo kill -TERM "$qpid" 2>/dev/null
        for i in $(seq 1 20); do [ -d "/proc/$qpid" ] || break; sleep 0.5; done
        [ -d "/proc/$qpid" ] && sudo kill -KILL "$qpid" 2>/dev/null
    fi
    sudo rm -f /tmp/qemu-harness.pid
    for m in /sys/bus/mdev/devices/*; do
        [ -d "$m" ] && echo 1 | sudo tee "$m/remove" >/dev/null 2>&1
    done
    sudo rmmod vgsp 2>/dev/null
    for i in $(seq 1 20); do [ -d /sys/module/vgsp ] || break; sleep 0.5; done
    sudo rm -f /dev/shm/kvmfr-* /dev/shm/kvmsr-* /dev/shm/vgpu-guest-ram
}
trap cleanup EXIT INT TERM

log "boot ($MOD)"
( cd "$REPO" && INSMOD_PARAMS="$PARAMS" timeout -k 10 1800 \
    bash tools/guest-diag/cycle-r1780.sh "$TAG" "$MOD" ) >"$EV/cycle.log" 2>&1
if ! grep -q 'guest agent up' "$EV/cycle.log"; then
    log "boot/agent FAILED - see $EV/cycle.log"; exit 1
fi
log "push tools"
bash "$REPO/tools/guest-diag/push_gl_tools.sh" >"$EV/tools.log" 2>&1

i=0
for combo in ${COMBOS//;/ }; do
    i=$((i+1)); R="$EV/run$i"; mkdir -p "$R"
    echo "$combo" >"$R/combo.env"
    log "run $i: $combo"
    oldifs=$IFS; IFS=','
    for kv in $combo; do
        IFS='='; set -- $kv; IFS=','
        [ -w "/sys/module/vgsp/parameters/$1" ] || { log "param $1 not writable"; continue; }
        echo "$2" | sudo tee "/sys/module/vgsp/parameters/$1" >/dev/null
    done
    IFS=$oldifs
    ep=$(date +%s)
    gexec "DISPLAY=:0 timeout -s KILL 45 /tmp/gz_es_selftest" 70 >"$R/gl.log" 2>&1
    journalctl -k --since "@$ep" >"$R/journal.log" 2>/dev/null
    grep -hE 'GL_CONTEXT|GL_FRAME|GLXGEARS' "$R/gl.log" | tail -5 >"$R/frame.log"
    grep -hE 'GL-WIN-SELECT|3D mark admitted|RT0-SYNTH|3D chunk launch|MME-|GR-PHASE|GUEST GR LAUNCH OK|GUEST-WIT retire changed|RB-SNAP|RB-REPLAY-EXEC|Illegal Instruction|SHADER-EXC' \
        "$R/journal.log" | tail -80 >"$R/decisive.log"
    log "run $i frame: $(tr '\n' ' ' <"$R/frame.log")"
    grep -qE 'nonblack=[1-9]' "$R/frame.log" && log "run $i FRAME GREEN"
done
log "done - $EV"
