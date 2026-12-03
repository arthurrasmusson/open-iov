# Host graphical.target and Looking Glass readiness (plan, 2026-11-29)

Status: **plan only — do not reboot or change the host boot target without
explicit human approval.** The video gate (guest X11 + GZDoom, non-black) is
not green yet; this page records the target design and the exact checks a
later session must pass before the host leaves the current multi-user state.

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

## Current measured state (2026-11-29)

* Host kernel 6.8.0-151; never rebooted this session.
* NVIDIA apt driver loaded for the physical GPU; `vgsp` unloaded; no mdev;
  no QEMU; GPU 0 MiB.
* Guest 6.8.0-149; the virtual display path now reaches
  `NVA080 SET_SURFACE_PROPERTIES` and the host records/captures the guest
  X surface (`/sys/kernel/debug/vgsp-disp/surface`).
* Video gate not green: the physical GR block is not fetched (`GP_GET`
  frozen; `ch_rel` is host-authored), the guest GL context pages resolve
  inside the external A080 surface range, and no A080 surface page changes
  during a GL run; see `wiki/Virtual-Display.md` §7.2.

## Host preparation (after human approval, before the reboot)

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
