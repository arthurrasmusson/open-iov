# LIME Is Mediated Emulation

> **Ecosystem concept project** (listed under [`Projects.md`](Projects.md)).
> **LIME (LIME Is Mediated Emulation)** is an architectural pattern for running
> full-performance guest-OS applications (such as Win64 / DirectX binaries)
> inside lightweight, hardware-isolated VMs backed by GPU virtualization
> (`vgsp.ko` / VFIO `mdev`), shared filesystems (`virtiofsd-rs`), and
> zero-copy framebuffer presentation ([`Looking-Glass-KVMFR.md`](Looking-Glass-KVMFR.md)).

Status: **2026-12-08** (conceptual / ecosystem integration pattern; depends on
Open-IOV's upcoming [`DirectX.md`](DirectX.md) / Windows WDDM milestone for
Win64 workloads).

---

## 1. Design Motivation: Escaping Host ABI Lock-In

Traditional operating systems sit on a tradeoff between two extremes:
1. **Strict long-term ABI preservation** (e.g., Win32/Win64) keeps decades-old
   applications running, at the cost of freezing kernel and driver
   architecture.
2. **Evolving kernel/userland architectures** allow clean microkernel or
   compartmentalized designs, at the cost of breaking compatibility with
   existing binary ecosystems.

Compatibility translation layers such as [Wine](https://www.winehq.org/),
[Proton](https://github.com/ValveSoftware/Proton/), and
[DXVK](https://github.com/doitsujin/dxvk) translate API calls in userspace,
which works remarkably well for many titles but still requires tracking
shifting OS, DirectX, and Win64 ABI internals.

**LIME** offers a complementary, VM-native pattern: treat an entire versioned
OS/ABI environment: kernel, stock vendor GPU driver, and runtime libraries - 
as an isolated, declaratively provisioned runtime backed by mediated hardware:

* **Mediated GPU (`vgsp.ko` / VFIO `mdev`):** Runs unmodified vendor drivers
  with real hardware 3D and compute acceleration and per-VM resource bounds.
* **Shared Filesystem ([`virtiofsd` (Rust)](https://gitlab.com/virtio-fs/virtiofsd)):**
  Shares host directories directly into the guest via FUSE/DAX with far higher
  stability under sustained Windows read/write load than legacy C daemons.
* **Zero-Copy Display ([`Looking-Glass-KVMFR.md`](Looking-Glass-KVMFR.md)):**
  Presents guest-rendered frames onto the host compositor via `IVSHMEM` /
  `KVMFR` without video-encode latency.

---

## 2. Target Use Cases

* **Seamless Compartmentalized Applications:** Similar in spirit to Qubes OS
  seamless AppVMs, extended with full hardware GPU acceleration so untrusted
  desktop applications, games, or AI tools execute inside isolated VMs while
  rendering seamlessly on the host desktop.
* **Multi-ABI Orchestration:** Running Linux, Windows, or legacy versioned
  ABI environments side-by-side on one host with NUMA-aware vCPU and vGPU
  allocation.
* **Quality of Service (QoS):** Pairing VFIO `mdev` GPU resource partitioning
  with Linux `cgroups` for CPU/RAM so no single virtualized application can
  starve peer workloads.

---

## 3. Practical Implementation Notes

* **Filesystem quirks in Windows guests:** Some application stores (such as
  Steam) resist installing directly onto network/VirtIO-FS secondary drives
  compared to raw/block virtual disks; pairing a lightweight `vhost-user-blk`
  disk (see [`Vhost-Blk-Uring-Storage.md`](Vhost-Blk-Uring-Storage.md)) with
  `virtiofsd` for shared user files avoids store restrictions.
* **Relation to Open-IOV:** LIME is an ecosystem orchestration pattern that
  consumes Open-IOV's standard VFIO `mdev` interface once Windows WDDM guests
  ([`DirectX.md`](DirectX.md)) come online; Open-IOV itself remains strictly a
  host GPU virtualization layer.

## 4. Related Pages

* [`Projects.md`](Projects.md): full ecosystem & related projects index.
* [`Looking-Glass-KVMFR.md`](Looking-Glass-KVMFR.md): shared-memory framebuffer relay.
* [`DirectX.md`](DirectX.md): Open-IOV's Windows WDDM / DirectX roadmap.
* [`High-Assurance-Platform-AI-and-Collaboration.md`](High-Assurance-Platform-AI-and-Collaboration.md): compartmentalized AI & workstation architectures.
