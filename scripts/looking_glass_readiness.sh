#!/bin/bash
# Read-only readiness check for the host graphical.target + Looking Glass
# plan (docs/05-operations/08-graphical-target-looking-glass.md).
# Never changes the host, never reboots, never loads/unloads modules.
set -u
fail=0
say() { printf '%-34s %s\n' "$1" "$2"; }
ok()  { say "$1" "OK: $2"; }
bad() { say "$1" "MISSING: $2"; fail=1; }

echo "== host =="
say "kernel" "$(uname -r)"
say "default target" "$(systemctl get-default 2>/dev/null || echo unknown)"

echo "== GPUs =="
intel=$(lspci -nnk 2>/dev/null | awk '/VGA compatible controller|Display controller/ && /Intel/ {print; getline; if ($0 ~ /Kernel driver in use/) print}' )
if [ -n "$intel" ]; then ok "Intel GPU" "$(echo "$intel" | head -1)"; else bad "Intel GPU" "no Intel VGA/display controller in lspci"; fi
if lspci -nnk 2>/dev/null | grep -A2 '10de:' | grep -q 'Kernel driver in use: nvidia'; then
    ok "NVIDIA driver" "nvidia bound"
else
    bad "NVIDIA driver" "no NVIDIA GPU bound to nvidia"
fi
if command -v nvidia-smi >/dev/null 2>&1; then
    smi=$(nvidia-smi --query-gpu=name,memory.used --format=csv,noheader 2>/dev/null | head -1)
    if [ -n "$smi" ] && ! printf '%s' "$smi" | grep -qi 'Failed to initialize'; then
        say "nvidia-smi" "$smi"
    elif compgen -G "/sys/bus/mdev/devices/*" >/dev/null; then
        say "nvidia-smi" "GPU in use by the active vgsp mdev (expected during a cycle)"
    else
        bad "nvidia-smi" "NVML cannot see the physical GPU"
    fi
fi

echo "== vgsp =="
if [ -d /sys/module/vgsp ]; then ok "vgsp" "loaded"; else say "vgsp" "not loaded (expected until a vGPU cycle)"; fi
if compgen -G "/sys/bus/mdev/devices/*" >/dev/null; then say "mdev" "$(ls /sys/bus/mdev/devices | tr '\n' ' ')"; else say "mdev" "none (expected until a vGPU cycle)"; fi

echo "== KVMFR =="
if compgen -G "/dev/shm/kvmfr-*" >/dev/null; then ok "KVMFR" "$(ls /dev/shm/kvmfr-* | head -1)"; else bad "KVMFR" "no /dev/shm/kvmfr-* (created by the QEMU cycle)"; fi

echo "== Looking Glass / SPICE =="
for b in looking-glass-client looking-glass-server lg-client; do
    if command -v "$b" >/dev/null 2>&1; then ok "$b" "$(command -v "$b")"; fi
done
if command -v looking-glass-client >/dev/null 2>&1 || command -v lg-client >/dev/null 2>&1; then :; else bad "Looking Glass client" "not installed on the host"; fi
if command -v spice-vdagent >/dev/null 2>&1; then ok "spice-vdagent" "$(command -v spice-vdagent)"; else say "spice-vdagent" "not installed on the host (guest package is separate)"; fi
if command -v qemu-system-x86_64 >/dev/null 2>&1 && qemu-system-x86_64 -spice help 2>&1 | grep -qi 'spice'; then ok "QEMU SPICE" "available"; else bad "QEMU SPICE" "qemu -spice not available"; fi

echo
if [ "$fail" = 0 ]; then echo "READINESS: ready for the approved reboot checklist"; else echo "READINESS: not ready (see MISSING)"; fi
exit "$fail"
