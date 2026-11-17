# Final deliverable video: recording recipe and guest readiness

> Operational recipe for the one-command final video take.  The harness is
> ready; the video is publishable only when the GL and CUDA gates below are
> green.  The fallback path records an honest desktop but is deliberately
> marked **not publishable** because its GL is software.

## 1. What the video must show

Inside the guest, on the real NVIDIA 570.144 driver, with no software
rendering in any GL segment:

1. XFCE desktop (session start visible);
2. a terminal with `nvidia-smi` (RTX 2080 SUPER, 570.144);
3. GZDoom launched from the desktop and visibly rendering on the GPU;
4. `glxgears` visibly rendering in the desktop;
5. Chrome with GPU acceleration visible (`chrome://gpu`);
6. the CUDA battery running in a terminal, with honest results.

CUDA runs **last**: it is the highest-risk leg (the current UVM semaphore
hang can wedge the guest), so a hang cannot destroy the GL/Chrome evidence.

## 2. Capture path decision

| Item | Decision |
|---|---|
| Display | Prefer a healthy **Xorg + NVIDIA** X server (`VIDEO_X_MODE=auto`); otherwise the working **Xvfb :0 1280x800x24 + XFCE** desktop. |
| Capture | Guest-side `ffmpeg -f x11grab` at **30 fps**, `1280x800`, `-draw_mouse 0`, H.264 ultrafast CRF16 to **Matroska** (`/tmp/final-video-raw.mkv`). Matroska survives a truncated take; MP4 does not. |
| Why not QMP screendump | QMP `screendump` works at 1280x800, but the guest's virtio-gpu KMS mode set fails `ENOSPC`, so the QEMU scanout cannot show an XFCE desktop. `--capture qmp` exists for the day the desktop is on the QEMU display; it is not the default. |
| Final encode | Host `ffmpeg` -> **1280x800@30, H.264 High, CRF18, yuv420p, faststart**, no audio, chapters from scene markers. |
| Resolution override | `VIDEO_GEOM=1920x1080` is supported only after `xrandr`/`glxinfo` confirm the mode; the default stays 1280x800 because it is the known-good capture and QMP mode. |
| Pull | `tools/guest-diag/qga_fetch.py` over the QGA socket (scp is unreliable in this harness). |

### Exact guest capture command

```bash
# inside the guest, as root; DISPLAY is :0 (Xvfb or Xorg)
ffmpeg -hide_banner -loglevel warning -nostdin -y \
  -f x11grab -draw_mouse 0 -framerate 30 -video_size 1280x800 \
  -i :0.0+0,0 \
  -c:v libx264 -preset ultrafast -crf 16 -pix_fmt yuv420p \
  -g 30 -keyint_min 30 -sc_threshold 0 -threads 2 -t 600 \
  -f matroska /tmp/final-video-raw.mkv
```

### Exact host encode command

```bash
ffmpeg -y -i raw.mkv -vf "fps=30,format=yuv420p" \
  -c:v libx264 -preset slow -crf 18 -profile:v high -level 4.1 \
  -movflags +faststart -an final.mp4
```

## 3. One-command use

The live stack must already be up (`tools/guest-diag/cycle-r1780.sh`) and the
guest booted with QGA at `/tmp/qemu-guest-agent.sock`.  The orchestrator never
starts/stops/kills QEMU, never touches the mdev/modules/driver, and never
reboots.

```bash
cd open-iov

# final take (auto: Xorg+NVIDIA if healthy, else the honest Xvfb fallback)
bash tools/guest-diag/final-video-record.sh --mode auto --scene all

# rehearsal / honest fallback (software GL is marked NOT publishable)
bash tools/guest-diag/final-video-record.sh --mode xvfb --scene all

# once the GL gate is green, validate the shim before the take
bash tools/guest-diag/final-video-record.sh --probe-gl --scene all

# Chrome is not installed in the current guest image; install it once
bash tools/guest-diag/final-video-record.sh --install-chrome --scene all

# publish only after a PASS and human approval (explicit flag)
bash tools/guest-diag/final-video-record.sh --publish --scene all
```

Outputs land in `/tmp/opencode/final-video-<stamp>/`:

| File | Meaning |
|---|---|
| `raw.mkv` | guest capture (kept by default; `--clean` removes it) |
| `final.mp4` | deliverable (1280x800@30, CRF18, faststart, chapters) |
| `markers.log` | `MARK <epoch_ms> <event>` scene timeline |
| `CHECKLIST.txt` | PASS/FAIL checklist and `FINAL_READY` |
| `SHA256SUMS` | sha256 + md5 + size of `final.mp4` |
| `nvsmi.log`, `glxgears.log`, `gzdoom-*.log`, `chrome.log`, `cuda-battery.log` | content evidence |

Publish (after human approval; the upload script verifies checksums):

```bash
~/.claude/skills/files-upload/upload.sh \
  open-iov-final-video-$(date +%Y%m%d) \
  /tmp/opencode/final-video-<stamp>/final.mp4 \
  /tmp/opencode/final-video-<stamp>/SHA256SUMS \
  /tmp/opencode/final-video-<stamp>/CHECKLIST.txt
```

## 4. Scene timeline and markers

`final-video-scene.sh all` writes `MARK <epoch_ms> <event>` to
`/tmp/final-video-markers.log`.  The host turns `SCENE_START`/`SCENE_END`
pairs into MP4 chapters.

| Scene | Default length | What is on screen |
|---|---|---|
| `desktop` | 8 s | XFCE session start, panel, wallpaper |
| `nvsmi` | 29 s | terminal: `nvidia-smi`, query CSV, `-L` |
| `gzdoom` | 45 s | GZDoom window, GPU rendering, motion |
| `glxgears` | 25 s | `glxgears -info` window |
| `chrome` | 35 s | Chrome `chrome://gpu` |
| `cuda` | 125 s | terminal: bounded CUDA battery + post `nvidia-smi` |

All lengths are environment-overridable (`DESKTOP_SECS`, `NVSMI_HOLD`,
`GZ_SECS`, `GLXGEARS_SECS`, `CHROME_SECS`, `CUDA_SECS`, `CUDA_HOLD`).

## 5. Guest-side scripts

| Script | Runs | Purpose |
|---|---|---|
| `tools/guest-diag/final-video-scene.sh` | guest | X server/session, scene steps, markers, capture start/stop, service prep, launcher install |
| `tools/guest-diag/gzdoom-gpu-run.sh` | guest | choose native NVIDIA GLX / `gz_es.so`+`gz_view` shim / honest software; detach |
| `tools/guest-diag/cuda-battery.sh` | guest | bounded battery with per-kernel timeout and `BATTERY_SUMMARY` |
| `tools/guest-diag/final-video-record.sh` | host | preflight, push, record, pull, encode, verify, checklist, optional publish |
| `tools/guest-diag/push_cuda_battery.sh` | host | QGA base64 push of the battery binaries |

`push_gl_tools.sh` pushes the three guest scripts to `/tmp` with the existing
GL tools; the guest `/tmp` is wiped on boot, so the orchestrator pushes after
every VM start.

## 6. Guest inventory (verified offline, 2026-11-17)

Read-only mount of the guest qcow2 root partition; no guest writes.

| Area | Verified |
|---|---|
| OS | Ubuntu 24.04.5 LTS (noble), kernel 6.8.0-149-generic (boot partition) |
| XFCE | `xfce4` 4.18, `xfce4-session` 4.18.3, `xfwm4` 4.18.0, `xfdesktop4` 4.18.1, `xfce4-terminal` 1.1.3 |
| Display manager | `lightdm` 1.30.0 installed but **not enabled**; `gdm3` 46.2 installed; default target `multi-user.target`; no autologin |
| X server | `xserver-xorg-core` 21.1.12; `Xvfb` 21.1.12; `xorg.conf` uses the NVIDIA DDX, `BusID PCI:1:0:0`, `UseDisplayDevice None`, `AllowEmptyInitialConfiguration True`, `UseSysmemPixmapAccel False`, `Virtual 1920x1080`; `xorg.conf.d/99-noscanout.conf` duplicates the layout |
| NVIDIA | 570.144 (`.run` installer), `nvidia-smi` 570.144, `libcuda.so.570.144`, `libEGL_nvidia.so.570.144`, `libGLX_nvidia.so.570.144`; DKMS modules for 6.8.0-146 and 6.8.0-149 |
| GL tools | `mesa-utils` 9.0.0-2 (`glxinfo`, `glxgears`), `eglinfo` 1.5.0; Mesa 25.2.8 |
| Capture | `ffmpeg`/`ffprobe` 6.1.1-3ubuntu5, x11grab + libx264 present |
| Desktop tools | `xdotool` 3.20160805.1, `x11-utils` 7.7+6build2, `x11-xserver-utils` 7.7+10build2, `xwd`, `xsetroot`, `gtk-launch`, `xfconf-query` |
| GZDoom | g4.14.2 at `/opt/gzdoom/gzdoom`; Freedoom WADs at `/usr/share/games/doom/freedoom1.wad` and `freedoom2.wad` |
| CUDA toolkit | **absent** in the guest; battery binaries are statically linked and pushed from `tools/cuda-ab/run/` |
| Chrome | **absent** (no `google-chrome`, no Chromium); host has `google-chrome-stable_156.0.8078.47-1_amd64.deb`; guest is missing `fonts-liberation` and `xdg-utils` (apt install resolves them) |
| Screen recorders | no OBS, recordmydesktop, simplescreenrecorder or kazam; ffmpeg is the recorder |
| Screen lock | `light-locker` installed and autostarted system-wide; the scene kills it and disables DPMS |
| Background load | `snapd`, `unattended-upgrades`, `apt-daily*`, `packagekit`, `ModemManager`, `avahi`, `cups`, `whoopsie`, `apport`, `pollinate`, `ua-timer`, `fwupd`, `lxd-installer`, `sysstat`, `open-vm-tools`, `bluetooth`, `wpa_supplicant`, `evolution-data-server` are enabled; `prep-services` stops them for the take |
| Guest user | `ubuntu` uid 1000; root is used by QGA; no autologin |
| Disk | 48 GiB root, 21 GiB used, 27 GiB free |
| `/tmp` pushed | GL tools from the last boot (`gz_es.so`, `gz_view`, `gz_es_selftest`, `gzdoom_pbuf_run.sh`, `mission-gz.sh`, `gl_frames`, `sdl_cap.so`, `10_nvidia.json`); no battery, no final-video scripts until the orchestrator pushes them |

## 7. Gates and honest status

The harness is ready; the final video is **not** publishable until all of
these are true:

1. **Xorg + NVIDIA DDX green.** The last guest Xorg log (2026-11-17 08:24)
   shows `modeset(G0): failed to set mode: No space left on device`,
   `NVIDIA(0): WAIT (...)` loops and `Failed to idle DMA`.  The working
   desktop is Xvfb; its GL is Mesa llvmpipe and the checklist marks it
   `FINAL_READY=NO`.
2. **GPU GL draws retire.** The `gz_es.so` shim creates a real
   `4.6.0 NVIDIA 570.144` context and the shim FBO, but the guest self-test
   reads `nonblack=0` until the GR/MME gate (per-draw macro body / channel
   release) closes.  `--probe-gl` is the bounded check; do not run it
   repeatedly while the gate is open (a D-state GL process can wedge the
   guest).
3. **CUDA battery green.** The current guest UVM path hangs in
   `uvm_tracker_wait_for_entry`/`uvm_push_end_and_wait`; the battery reports
   `BATTERY_RESULT NOT_GREEN` and the checklist fails.  Never fake it.
4. **Chrome installed + GPU.** The current guest image has no Chrome.  Use
   `--install-chrome` (guest network) or install it before the take; the
   checklist treats Chrome as a WARN because the mandate says "ideally".

## 8. Go/no-go checklist for the final run

Run the orchestrator and require every line below:

```text
[PASS] QGA/QMP sockets present; QEMU pid left untouched
[PASS] guest nvidia-smi 570.144 / RTX 2080 SUPER
[PASS] X mode=xorg renderer=NVIDIA ...        (not Xvfb/llvmpipe)
[PASS] GZDoom native NVIDIA GLX or shim nonblack>1000
[PASS] glxgears GL_RENDERER = NVIDIA ...
[PASS] Chrome log shows NVIDIA/ANGLE, no SwiftShader   (WARN if Chrome absent)
[PASS] CUDA battery BATTERY_RESULT GREEN, pass=6 fail=0 timeout=0
[PASS] video 1280x800, 30/1 fps, duration >= 120 s, unique frames >= 300
[PASS] black intervals <= 2
[PASS] raw_fps 30/1 (a 15 fps capture is a WARN: the final duplicates frames)
[PASS] sha256/md5 printed and recorded in SHA256SUMS
FINAL_READY=YES
```

If `FINAL_READY=NO`, do not publish.  The most likely reasons are the GL gate
(`x_server`/`gzdoom` FAIL), the CUDA battery (`cuda_battery` FAIL), or a
missing Chrome (WARN only).

## 9. Safety and recovery

* Never kill QEMU, never remove the mdev, never reload the modules, never
  reboot from this harness.
* The scene only stops scene processes by exact name; it leaves X, XFCE and
  the recording unit alone.
* If the guest wedges during CUDA, the QGA fetch fails; the raw Matroska is
  still on the guest disk.  Recover it only after the human stops QEMU by its
  exact pidfile PID, by mounting the qcow2 read-only with `qemu-nbd` and
  copying `/tmp/final-video-raw.mkv`.  Never mount a disk that a live QEMU
  still has open.
* A GL process in the GR wait may be unkillable in D state; do not SIGKILL it
  repeatedly.  Use a natural exit or accept that the guest may need a fresh
  boot.
