# Graphical target and Looking Glass readiness plan (prepared, not executed)

Status: **plan only**. This document is written ahead of the video gate and
must not be executed until a real engine pixel store into the guest surface
has been proven (`globjprobe2 WINDOW nonblack>0`, then GZDoom on X11 with
native guest NVIDIA GL). No host reboot, module rebind or graphical.target
switch is part of the current campaign step.

## 1. Target shape

* Host: Intel iGPU owns the GNOME session on `graphical.target`; the NVIDIA
  discrete GPU stays bound to `vgsp` (no host `nvidia` modeset, no display
  manager on it).
* Guest: Ubuntu 24.04, stock NVIDIA 570.144, one `vgsp` mdev, X11 + xfce,
  native GL through the vGPU.
* Display path: host `looking-glass-client` reads a KVMFR shared region; the
  guest `looking-glass-server` writes the NVIDIA-rendered frames and
  receives input/clipboard through SPICE (`spice-vdagent` + QEMU spice
  port). Keyboard/mouse and clipboard are guest-visible; the host never
  reads guest memory outside the KVMFR region.

## 2. Host preparation (when approved)

1. Confirm the iGPU (i915) drives the panel and the discrete GPU is not
   bound to `nvidia`/`nvidia_drm`; keep `nvidia-persistenced` stopped.
2. Reserve the NVIDIA GPU for `vgsp` at boot: `vfio`, `vfio_iommu_type1`,
   `vfio_pci`, `mdev`; `vgsp` loaded with the campaign parameters; an mdev
   created by a systemd unit after the module is up.
3. Build/load KVMFR (the campaign already uses a 128 MiB `kvmfr-<uuid>`
   ivshmem-plain region and a 2 MiB `kvmsr` region at `/dev/shm`). Add the
   host client user to the KVMFR group and pin the region path per mdev.
4. Keep `graphical.target` default; switch only after the guest video gate
   is green and a one-cycle rollback is rehearsed.

## 3. QEMU/guest shape

* One QEMU, one mdev, one KVMFR region; QMP and QGA sockets as today.
* Add a SPICE display/agent (`-spice port=...,agent-mouse=on` and the
  virtio-serial agent port) for input/clipboard; keep the existing
  `display=off` vfio device.
* Guest: install/launch `looking-glass-server` against the ivshmem region
  and the NVIDIA display; enable `spice-vdagentd`; verify clipboard both
  ways and pointer capture.
* Keep the X config, `nvrm_clslog` preload and the MODENUM 2 gate exactly as
  in the campaign recipe; no software renderer and no guest driver patch
  beyond the runtime `gate-init.gdb` A083/VGPUAPI patches.

## 4. Gates and rollback

* Gate A (blocking): engine pixel store into the guest surface; GZDoom 60 fps
  capture uploaded and checksum-verified.
* Gate B: Looking Glass client shows the same GZDoom window, frames > 0 for
  20-40 s, input and clipboard work.
* Rollback: stop the guest, remove the mdev, unload `vgsp`, restore the host
  `nvidia` binding, return to the previous target; no host reboot unless a
  named human approves it after session notes are updated with the reason and
  the post-reboot steps.

## 5. Explicit non-goals for this plan

* No host-native GPU acceleration for the guest (post-1.0, not a design
  input).
* No fabricated/black frames and no software rendering in the proof.
* No change to the merge gate: `b1-sa-stub`, `vid76-bar1` and
  `campaign/r76` merge only after the video/readiness gate is green.
