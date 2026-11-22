#!/bin/bash
# win-host.sh - host driver: boot the vGPU, run the guest WIN gate + GZDoom
# capture, then pull the mp4 and logs back through the guest->host upload sink.
set -u
TAG="${1:-w1}"
HERE=/tmp/opencode/vdisp
REPO=/home/rmcore/Git/integdev_gpu_drv/open-iov
MODULE="${MODULE:-/tmp/opencode/wt-vdisp/kernel/vgsp.ko}"
ARGS="${ARGS:-$HERE/params-vdisp.txt}"
EVID=/home/rmcore/Git/integdev_gpu_drv/backups/evidence-20261122-vdisp
LOCK=/tmp/opencode/vgpu-live.lock
PORT="${PORT:-8901}"
VMEXEC=(sudo python3 "$REPO/scripts/vgpu_vm.py")
mkdir -p "$EVID"

exec 9>"$LOCK"
if ! flock -n 9; then echo "FATAL: live lock held" >&2; exit 2; fi
if [ -d /sys/module/vgsp ]; then echo "FATAL: vgsp loaded" >&2; exit 3; fi

echo "[win $TAG] module sha=$(sha256sum "$MODULE" | cut -d' ' -f1)"
INSMOD_PARAMS="$ARGS" MDEV_TYPE="${MDEV_TYPE:-nvidia-nvidia-vgpu-turing-2g}" \
    bash "$REPO/tools/guest-diag/cycle-r1780.sh" "$TAG" "$MODULE" \
    2>&1 | tee /tmp/opencode/run/cycle-$TAG.log
if ! sudo cat /tmp/qemu-harness.pid >/dev/null 2>&1; then echo "FATAL: no QEMU" >&2; exit 4; fi

gexec() { sudo "${VMEXEC[@]}" exec --timeout "${1:-60}" "$2"; }
push() {
    local src=$1 dst=$2 b64
    b64=$(base64 -w0 "$src")
    gexec 180 "echo '$b64' | base64 -d > '$dst' && chmod +x '$dst'" >/dev/null || {
        echo "FATAL: push $src" >&2; exit 5; }
    echo "[win $TAG] pushed $dst"
}
push /tmp/opencode/xorg.conf.guest-noscanout /etc/X11/xorg.conf
push "$REPO/tools/guest-diag/guest_mode.sh" /tmp/guest_mode.sh
push /tmp/opencode/globjprobe /tmp/globjprobe2
push /tmp/opencode/glburn /tmp/glburn
push /tmp/opencode/sdl_cap.so /tmp/sdl_cap.so
push /tmp/opencode/guest_upload.py /tmp/guest_upload.py
push /tmp/opencode/win-run.sh /tmp/win-run.sh

echo "[win $TAG] run guest gate"
gexec 1200 "bash /tmp/win-run.sh $TAG" > "$EVID/$TAG-summary-host.log" 2>&1
echo "[win $TAG] guest rc=$?"

# Upload sink: the guest reaches the host at 10.0.2.2 (QEMU user net).
rm -rf "$EVID/$TAG-pull"; mkdir -p "$EVID/$TAG-pull"
mkfifo /tmp/opencode/sink-$TAG.ctl 2>/dev/null || true
python3 /tmp/opencode/upload_sink.py "$PORT" "$EVID/$TAG-pull" \
    < /tmp/opencode/sink-$TAG.ctl > /tmp/opencode/sink-$TAG.log 2>&1 &
SINK=$!
exec 8>/tmp/opencode/sink-$TAG.ctl
sleep 1
gexec 300 "cd /tmp/$TAG && for f in gzdoom-x11-vgpu.mp4 summary.txt gz.log obj.log ffmpeg.log; do if [ -f \$f ]; then python3 /tmp/guest_upload.py 10.0.2.2 $PORT /tmp/$TAG/\$f; else echo UPLOAD-MISS \$f; fi; done; echo UPLOADS-DONE"
sleep 2
echo quit >&8
exec 8>&-
wait $SINK 2>/dev/null
cat /tmp/opencode/sink-$TAG.log

for f in "$EVID/$TAG-pull"/*; do
    [ -f "$f" ] || continue
    echo "[win $TAG] pulled $(basename "$f") size=$(stat -c %s "$f") sha256=$(sha256sum "$f" | cut -d' ' -f1)"
    cp "$f" "$EVID/$TAG-$(basename "$f")" 2>/dev/null || true
done

sudo dmesg -T > "$EVID/$TAG-host-dmesg.log" 2>&1 || true
grep -aE "vgsp|GR LAUNCH|GR-PHASE|MME|surface" "$EVID/$TAG-host-dmesg.log" | tail -600 > "$EVID/$TAG-host-vgsp.log" || true
echo "[win $TAG] evidence: $EVID/$TAG-*"
tail -60 "$EVID/$TAG-summary.txt" 2>/dev/null
exit 0
