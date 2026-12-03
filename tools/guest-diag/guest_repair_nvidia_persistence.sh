#!/bin/bash
# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026 Open-IOV contributors
#
# guest_repair_nvidia_persistence.sh - offline guest-rootfs repair for the
# vGPU boot-lottery crash.
#
# Observed (2026-11-26): on some boots the guest's first NVIDIA adapter open
# happens at ~9.4 s from nvidia-smi -pm 1, run by a custom
# nvidia-persistence.service. In that window the guest driver can fault in
# nv_get_firmware (vfree on a bad pointer), which either panics the guest
# (free_swap_cache / kmalloc Oops in interrupt) or leaves Xorg without a
# NVIDIA device ("NO_XORG", GZDoom hangs in pipe_read). The same file content
# is intact on disk (dpkg md5 and the embedded firmware payload were checked);
# the crash is a timing/lottery window, not a corrupt rootfs. Persistence mode
# is not needed for the desktop/GL deliverable, and Xorg opens the device later
# (after the GSP-RM bring-up storm), so disabling the early open removes the
# window.
#
# Usage: sudo tools/guest-diag/guest_repair_nvidia_persistence.sh <disk.qcow2>
#   (QEMU must not be running; the image is mounted read-write via qemu-nbd)
set -euo pipefail

DISK="${1:-${GUEST_DISK:-}}"
if [ -z "$DISK" ] || [ ! -f "$DISK" ]; then
    echo "usage: $0 <guest-disk.qcow2>   (QEMU stopped)" >&2
    exit 2
fi

NBD=/dev/nbd0
MNT=$(mktemp -d /tmp/guest-repair.XXXXXX)
cleanup() {
    mountpoint -q "$MNT" && umount "$MNT" || true
    qemu-nbd --disconnect "$NBD" >/dev/null 2>&1 || true
    rmdir "$MNT" 2>/dev/null || true
}
trap cleanup EXIT

modprobe nbd max_part=8 2>/dev/null || true
qemu-nbd --disconnect "$NBD" >/dev/null 2>&1 || true
qemu-nbd --connect="$NBD" "$DISK" -f qcow2
sleep 1
mount "${NBD}p1" "$MNT"

WANT="$MNT/etc/systemd/system/multi-user.target.wants/nvidia-persistence.service"
if [ -e "$WANT" ]; then
    rm -f "$WANT"
    echo "disabled nvidia-persistence.service"
else
    echo "nvidia-persistence.service already disabled"
fi

# Keep the reason next to the unit for the next agent/operator.
if [ -f "$MNT/etc/systemd/system/nvidia-persistence.service" ]; then
    mkdir -p "$MNT/etc/systemd/system/nvidia-persistence.service.d"
    cat > "$MNT/etc/systemd/system/nvidia-persistence.service.d/open-iov-defer.conf" <<'EOF'
[Unit]
# Open-IOV: the early nvidia-smi -pm 1 adapter open at ~9 s is the vGPU
# boot-lottery window (nv_get_firmware vfree Oops / guest panic). Leave
# persistence off; Xorg opens the device after the GSP-RM bring-up.
EOF
    echo "wrote open-iov-defer.conf drop-in"
fi

sync
echo "guest repair complete: $DISK"
