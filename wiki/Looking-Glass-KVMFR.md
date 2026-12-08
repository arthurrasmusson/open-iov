# Looking Glass KVMFR

> **Zero-copy shared-memory display relay for virtualized GPUs.** Listed under
> [`Projects.md`](Projects.md) as a key companion project for presenting
> guest-rendered Open-IOV frames directly on a host desktop with sub-frame
> latency and no physical monitor attached to the guest GPU.

Status: **2026-12-08**.

---

## 1. What Looking Glass Does

[Looking Glass](https://looking-glass.io/) is an open-source application that
streams rendered framebuffer output from a KVM virtual machine to a window on
the host display using **shared memory** rather than network video encoding.
In an Open-IOV deployment where the host desktop runs on an integrated GPU
(e.g., Intel UHD `i915` on `graphical.target`) while `vgsp.ko` mediates the
dedicated NVIDIA GPU into one or more guest VMs, Looking Glass provides the
interactive low-latency display path (alongside Open-IOV's zero-copy host
`gsp-phys-bar1` `mmap()` capture path; see
[`Virtual-Display.md`](Virtual-Display.md)).

---

## 2. Looking Glass Memory Protocol (LGMP) & IVSHMEM

[LGMP (`gnif/LGMP`)](https://github.com/gnif/LGMP) is a lockless shared-memory
frame-relay protocol built atop QEMU's
[Inter-VM Shared Memory Device (`IVSHMEM`)](https://www.qemu.org/docs/master/system/devices/ivshmem.html)
and the Linux `kvmfr` kernel module:

* The host allocates a shared memory region (`/dev/shm/looking-glass` or
  `/dev/kvmfr0`) exposed to the guest as a PCI `ivshmem-plain` device.
* The guest capture daemon copies rendered desktop frames into the shared
  framebuffer ring and signals frame-ready metadata.
* The host `looking-glass-client` reads frames directly from host RAM and
  presents them on the host display GPU (OpenGL/EGL/Wayland/X11) while
  forwarding mouse, keyboard, and clipboard input over SPICE (`vdagent`).

---

## 3. Xen & Networked RDMA Extensions

* **Xen Grant Tables:** On Xen hypervisors, LGMP can be adapted by replacing
  QEMU `IVSHMEM` with [Xen Grant Tables](https://wiki.xenproject.org/wiki/Grant_Table)
  for zero-copy cross-domain framebuffer sharing and
  [Xen Event Channels](https://wiki.xenproject.org/wiki/Event_Channel_Internals)
  for frame-ready notifications.
* **Telescope RDMA Proxy:** The [Telescope Looking Glass Proxy](https://telescope-proj.github.io/lgproxy/)
  explores extending LGMP framebuffers across high-bandwidth networks via
  Remote Direct Memory Access (RDMA).

---

## 4. Open-IOV Integration Notes

For host `graphical.target` preparation (keeping host GNOME/Xorg strictly on
the Intel iGPU with `nvidia-smi` at `0 MiB` free for `vgsp.ko`) and Looking
Glass readiness checks, see
[`Virtual-Display.md`](Virtual-Display.md) and
[`../docs/05-operations/08-graphical-target-looking-glass.md`](../docs/05-operations/08-graphical-target-looking-glass.md).

## 5. Links & References

* [Looking Glass Project & Quickstart Guide](https://looking-glass.io/docs/stable/)
* [LGMP Protocol Repository](https://github.com/gnif/LGMP)
* [QEMU IVSHMEM Device Documentation](https://www.qemu.org/docs/master/system/devices/ivshmem.html)
* [`Projects.md`](Projects.md) · [`Virtual-Display.md`](Virtual-Display.md)
