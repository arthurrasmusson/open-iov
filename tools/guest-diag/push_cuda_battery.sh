#!/bin/bash
# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026 Open-IOV contributors
#
# push_cuda_battery.sh - push the CUDA battery binaries from
# tools/cuda-ab/run/ into the running guest's /tmp over QGA.
#
# scp over the SSH hostfwd is not reliable in this harness (the banner
# exchange hangs), so this uses the established guest-exec + base64 chunks
# mechanism from scripts/vgpu_vm.py.  The binaries are statically linked
# against the CUDA runtime; the guest needs no toolkit.
#
# Usage:
#   bash tools/guest-diag/push_cuda_battery.sh [--dry-run] [binary ...]
# Env:
#   CUDA_BATTERY_LIST  override the default six-binary list
#   PUSH_CHUNK          base64 characters per guest-exec call (default 70000)
set -u

HERE="$(cd "$(dirname "$0")" && pwd)"
REPO="$(cd "$HERE/../.." && pwd)"
RUN="$HERE/../cuda-ab/run"
VMEXEC=(sudo python3 "$REPO/scripts/vgpu_vm.py")
DEST="${DEST:-/tmp}"
CHUNK="${PUSH_CHUNK:-70000}"
DEFAULT_LIST="vector_add vecadd_loop victory_mail victory_saxpy victory_reduce victory_matmul"

DRY=0
if [ "${1:-}" = "--dry-run" ]; then
    DRY=1
    shift
fi
if [ "$#" -gt 0 ]; then
    LIST="$*"
else
    LIST="${CUDA_BATTERY_LIST:-$DEFAULT_LIST}"
fi

if [ "$DRY" != "1" ] && ! sudo -n true 2>/dev/null; then
    echo "push_cuda_battery: sudo without a password is required for the QGA socket" >&2
    exit 2
fi

rc=0
for k in $LIST; do
    bin="$RUN/$k"
    if [ ! -x "$bin" ]; then
        echo "PUSH-SKIP missing $bin" >&2
        rc=1
        continue
    fi
    if [ "$DRY" = "1" ]; then
        echo "PUSH-DRY $bin -> $DEST/$k ($(stat -c%s "$bin") bytes)"
        continue
    fi
    b64=$(base64 -w0 "$bin")
    total=${#b64}
    off=0
    ok=1
    "${VMEXEC[@]}" exec "rm -f '$DEST/$k.b64'" >/dev/null 2>&1 || true
    while [ "$off" -lt "$total" ]; do
        chunk=${b64:$off:$CHUNK}
        if ! "${VMEXEC[@]}" exec "echo -n '$chunk' >> '$DEST/$k.b64'" \
            >/dev/null 2>&1; then
            echo "PUSH-FAIL $k (chunk at $off)" >&2
            ok=0
            rc=1
            break
        fi
        off=$((off + CHUNK))
    done
    [ "$ok" -eq 1 ] || continue
    out=$("${VMEXEC[@]}" exec \
        "base64 -d '$DEST/$k.b64' > '$DEST/$k' && chmod +x '$DEST/$k' && rm -f '$DEST/$k.b64' && echo PUSH_OK" \
        2>&1) || true
    case "$out" in
        *PUSH_OK*)
            echo "PUSHED $k ($(stat -c%s "$bin") bytes)"
            ;;
        *)
            echo "PUSH-FAIL $k (decode/chmod)" >&2
            rc=1
            ;;
    esac
done
exit "$rc"
