# Host graphical.target and Looking Glass readiness (plan, 2026-11-29; prepared 2026-12-03)

Status: **prepared and verified — the switch takes effect on the next boot,
which requires explicit human approval.** The 2026-12-03 video gate is met
(a 1080p60 virtual display; `wiki/Graphics-Execution.md` §71), so this page
moves from plan to prepared state. The host preparation below is applied and
verified; the reboot itself is **READY — awaiting explicit human `yes/no`**
per the `AGENTS.md` reboot-approval HardRule. Do not reboot or change the
boot target without that approval.

## Target

* The Intel iGPU drives the host's GNOME session on `graphical.target`.
* The NVIDIA GPU (`0000:01:00.0`) is reserved for `vgsp` and its mdev: it
  must not be a display provider for GNOME, and the NVIDIA kernel modules
  stay loaded only for the physical GPU backing the emulated vGPU.
* The guest keeps its own X11 desktop and renders through the emulated vGPU.
  The guest's Looking Glass server writes frames to the KVMFR ivshmem
  region; the host's Looking Glass client (running on the Intel iGPU)
  displays them.
* SPICE carries control surfaces (keyboard/mouse/clipboard) to the guest;
  the QEMU launch already has the guest agent; add a SPICE port and the
  vdagent channel for the control path.

## Current measured state (2026-12-03)

* Host kernel 6.8.0-151; no reboot yet (uptime ~5 d 6 h at this check).
* NVIDIA apt driver loaded for the physical GPU; `vgsp` unloaded; no mdev;
  no QEMU; GPU 0 MiB (~52 °C).
* **Video gate met:** the 12-03 pivot (host demand-paged BAR1 GMMU + verbatim
  GL/CE plane + zero-copy BAR1 capture) delivers a 1080p60 virtual display —
  GZDoom MAP01 94.23 fps mean, capture 60.00 fps, 0/1800 black frames; DOOM 1
  E1M1 + post-Doom CUDA 12.8 on one boot. See `wiki/Graphics-Execution.md`
  §71 and `wiki/Virtual-Display.md` §5.5.
* **Host preparation applied (2026-12-03):** `systemctl set-default
  graphical.target`; `gpu-manager.service` masked;
  `/etc/X11/xorg.conf.d/10-intel-only.conf` written (`AutoAddGPU false`,
  `Driver "modesetting"`, `BusID "PCI:0:2:0"`). A live 4 s Intel-only Xorg
  check (`:9`) bound `card1`/`i915`, enabled glamor on the Intel UHD, logged
  `0` `(EE)`, and kept `nvidia-smi` at `0 MiB`.
* **Remaining blockers:** the reboot to activate `graphical.target` (needs
  human approval), and the host `looking-glass-client` binary is broken on
  Ubuntu 24.04 (`libbfd-2.38-system.so => not found`) — rebuild it before the
  Looking Glass step. `scripts/looking_glass_readiness.sh` reports
  `READINESS: not ready` only because KVMFR is absent while idle.

## Host preparation (applied 2026-12-03; verify before the reboot)

1. **Inventory.** `lspci -nnk` must show an Intel VGA device with `i915`
   (or `xe`) and the NVIDIA GPU at `01:00.0`. Confirm the motherboard
   firmware has the iGPU enabled and the primary display output wired to it.
2. **GNOME on Intel.** Install/confirm `gdm3`, `gnome-shell` and the Intel
   Mesa stack. Do not add the NVIDIA GPU as a PRIME provider for the GNOME
   session; GNOME must start on the Intel connector.
3. **NVIDIA for vgsp.** Keep the apt NVIDIA driver for the physical GPU
   (`nvidia`, `nvidia_modeset`, `nvidia_uvm`). The host does not need
   `nvidia-drm.modeset=1` for the vGPU path; leave the NVIDIA DRM device
   out of the GNOME seat.
4. **Boot target.** Set `systemctl set-default graphical.target` only after
   the Intel GNOME session has been verified in a rescue/alternate target.
5. **KVMFR.** The QEMU launcher already creates `kvmfr-<uuid>` and
   `kvmsr-<uuid>` in `/dev/shm` (128 MiB + 2 MiB). Keep those sizes for the
   guest server; the host client opens the same region.
6. **SPICE.** Add to the QEMU command line:
   `-spice port=5930,addr=127.0.0.1,disable-ticketing=on` and
   `-device virtio-serial-pci -chardev spicevmc,id=vdagent,name=vdagent
   -device virtserialport,chardev=vdagent,name=com.redhat.spice.0`.
   Install `spice-vdagent` in the guest for the control channel.
7. **Looking Glass.** Build/install the Looking Glass client on the host
   (Intel iGPU EGL/OpenGL) and the Looking Glass server in the guest. The
   guest server must capture the vGPU's X screen; the host client uses the
   KVMFR region. Do not use a software GL renderer for either side.

## Reboot checklist (human approval required; do not run unattended)

1. Save state: session notes, evidence dir, current module sha and
   params, QEMU/mdev UUIDs.
2. Stop the guest by exact QEMU PID, remove the mdev, `rmmod vgsp`, verify
   `/dev/shm` empty and GPU 0 MiB.
3. Confirm `graphical.target` and the Intel GNOME session are configured.
4. Reboot **only with explicit approval**.
5. After boot: `uname -r`, `lspci -nnk` (Intel bound, NVIDIA present),
   `nvidia-smi` (GPU 0 MiB), GNOME running on the Intel connector.
6. Load the campaign stack (`scripts/stack_manager.sh load-stack` or the
   cycle script), create the mdev, launch QEMU with KVMFR + SPICE.
7. Start the guest Looking Glass server, then the host client; verify a
   non-black guest desktop and input through SPICE.
8. Only then run the GZDoom video gate and upload.

## Readiness checker

`scripts/looking_glass_readiness.sh` is read-only: it reports the iGPU,
i915/xe binding, NVIDIA state, `vgsp`/mdev, KVMFR files, Looking Glass and
SPICE binaries, and the current boot target. It exits non-zero while any
item is missing. It never changes the host.

```sh
scripts/looking_glass_readiness.sh
```
