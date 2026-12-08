# Projects

> **The Open-IOV ecosystem and related open-source virtualization, GPU, and AI
> infrastructure projects.** Open-IOV is designed as a modular IP block that
> composes cleanly with hypervisors, shared-memory display relays, inference
> engines, and community hardware ports.

Status: **2026-12-08**.

---

## 1. Core Open-IOV & Community Implementations

| Project | Language / Focus | Description & Links |
|---|---|---|
| **Open-IOV (`vgsp.ko`)** | C (Linux kernel GPL-2.0) + BSD-3-Clause tooling | Primary host VFIO `mdev` vGSP driver supporting unmodified NVIDIA Linux drivers on Turing (`x86_64`, `570.144`) and Blackwell DGX Spark GB10 (`aarch64`, Linux `7.0`, `580.196.07`), plus `tools/vhost-blk-uring`. [GitHub](https://github.com/arthurrasmusson/open-iov) · [git.vgpu.io Mirror](https://git.vgpu.io/open-iov.git/) |
| **Open-IOV RTX 3090 Rust Fork (`open-iov-3090-rs`)** | Rust | Community Rust fork by **Luke Hubbard** extending Open-IOV vGSP to **NVIDIA RTX 3090 (Ampere `GA102`)**. [GitHub (`luke/open-iov-3090-rs`)](https://github.com/luke/open-iov-3090-rs) · [YouTube Demo](https://www.youtube.com/watch?v=V_0X4VxchyA) |
| **`risc-v-gsp-rm-debugger`** | Python / QEMU RISC-V / C SDK | In-tree host-side firmware runtime debugger and standalone GSP simulator for off-hardware firmware analysis, hooks, watchpoints, and version triage. [`Riscv-GSP-RM-Debugger.md`](Riscv-GSP-RM-Debugger.md) |
| **`vhost-blk-uring`** | C (zero-dependency `io_uring`) | In-tree multi-queue Linux `io_uring` `vhost-user-blk` daemon bypassing QEMU's coroutine block layer for high-IOPS random 4 KiB NVMe workloads (up to 351k IOPS inside KVM guests). [`Vhost-Blk-Uring-Storage.md`](Vhost-Blk-Uring-Storage.md) |

---

## 2. Display Relay & ABI-Isolation Companion Projects

| Project | Role | Details & Links |
|---|---|---|
| **Looking Glass (KVMFR / LGMP)** | Zero-copy host display presentation | Streams guest GPU frames to the host desktop over Inter-VM Shared Memory (`IVSHMEM`) / Looking Glass Memory Protocol (`LGMP`) without a physical display attached to the guest GPU; extensible over RDMA via Telescope. [`Looking-Glass-KVMFR.md`](Looking-Glass-KVMFR.md) · [looking-glass.io](https://looking-glass.io/) · [LGMP on GitHub](https://github.com/gnif/LGMP) |
| **LIME (LIME Is Mediated Emulation)** | Virtualized ABI isolation concept | Mediated execution concept combining GPU virtualization, VirtIO-FS (`virtiofsd-rs`), and KVMFR to run applications against versioned guest OS/ABI environments without host ABI lock-in. [`LIME-Is-Mediated-Emulation.md`](LIME-Is-Mediated-Emulation.md) |

---

## 3. Hypervisors & High-Assurance Virtualization Ecosystem

Open-IOV is built to attach cleanly to open hypervisors without requiring
hypervisor forks:

* **[KVM (Kernel-based Virtual Machine)](https://docs.kernel.org/virt/kvm/api.html) & [QEMU](https://www.qemu.org/docs/master/)**: Reference Type-2/kernel hypervisor and VMM transport for Open-IOV (`vfio-pci`, `mdev`, `IOMMUFD`, `vhost-user`, `IVSHMEM`).
* **[Xen Project](https://xenbits.xen.org/docs/)** - Target Type-1 hypervisor with strong domain isolation ([Grant Tables](https://wiki.xenproject.org/wiki/Grant_Table), [Event Channels](https://wiki.xenproject.org/wiki/Event_Channel_Internals), [Xen PCI Passthrough](https://wiki.xenproject.org/wiki/Xen_PCI_Passthrough)).
* **[Qubes OS](https://www.qubes-os.org/doc/) / Qubes Air**: Security-by-compartmentalization desktop and edge architecture; key target for [`High-Assurance-Platform-AI-and-Collaboration.md`](High-Assurance-Platform-AI-and-Collaboration.md).
* **[OpenXT](https://openxt.org/) (Argo, vGlass, Surfman)** - High-assurance Xen client hypervisor with Hypervisor-Mediated Exchange (`Argo`) and Flask-XSM mandatory access control ([vGlass](https://gitlab.com/vglass), [Surfman](https://github.com/OpenXT/surfman)).
* **[TrenchBoot](https://trenchboot.org/)**: Open-source measured/attested boot framework from hardware root of trust through hypervisor to OS.
* **[Cloud Hypervisor](https://github.com/cloud-hypervisor/cloud-hypervisor) & [crosvm](https://crosvm.dev/)**: Rust-based VMMs consuming standard Linux VFIO and `vhost-user` interfaces.
* **[libvirt](https://libvirt.org/formatdomain.html#host-device-assignment)**: Standard VM lifecycle orchestrator supporting VFIO `mdev` attachment via `<hostdev type='mdev'>`.

---

## 4. AI Infrastructure & GPU Software Ecosystem

* **[vLLM](https://docs.vllm.ai/)**, **[SGLang](https://docs.sglang.ai/)**, & **[NVIDIA TensorRT-LLM](https://nvidia.github.io/TensorRT-LLM/)** - Unmodified LLM serving stacks running inside Open-IOV VMs (verified up to 104/439 tok/s CUDA Graphs on TU104 and 96%–103% bare-metal prefill / 113%–144% decode on 2× DGX Spark `DeepSeek-V4.1-Flash` `TP=2`).
* **[LMCache](https://lmcache.ai/)** & **[Inferra (LightBits Labs)](https://lightbits.ai/)** - KV-cache tiering and inference-storage integration layers designed to compose with virtualized GPU serving.
* **[NVIDIA Open GPU Kernel Modules](https://github.com/NVIDIA/open-gpu-kernel-modules)**: Upstream open-source kernel driver (`nvidia.ko`, `nvidia-uvm.ko`, `nvidia-modeset.ko`) run completely unmodified inside Open-IOV guests.
* **[Nouveau](https://nouveau.freedesktop.org/) & [Mesa NVK](https://docs.mesa3d.org/drivers/nvk.html)**: Open-source NVIDIA graphics/Vulkan drivers and MME/hardware documentation in the broader Linux graphics ecosystem.
* **vGPU Unlock** - Adjacent historical community research on PCI ID mediation (retained for reference on [`VGPU Unlock`](https://open-iov.org/index.php/VGPU_Unlock); architecturally distinct from Open-IOV's clean-room GSP-RM mediation).

---

## 5. Authoritative External Documentation & Specifications

* **Linux Kernel APIs:** [VFIO](https://docs.kernel.org/driver-api/vfio.html) · [VFIO Mediated Devices (`mdev`)](https://docs.kernel.org/driver-api/vfio-mediated-device.html) · [IOMMUFD](https://docs.kernel.org/userspace-api/iommufd.html) · [PCI P2PDMA](https://docs.kernel.org/driver-api/pci/p2pdma.html) · [DMA-BUF](https://docs.kernel.org/driver-api/dma-buf.html) · [`io_uring`](https://docs.kernel.org/userspace-api/io_uring.html) · [KVM API](https://docs.kernel.org/virt/kvm/api.html) · [DRM / GPU Driver Developer's Guide](https://docs.kernel.org/gpu/index.html)
* **QEMU Documentation:** [QEMU System Manual](https://www.qemu.org/docs/master/) · [`vhost-user` Protocol](https://www.qemu.org/docs/master/interop/vhost-user.html) · [IVSHMEM](https://www.qemu.org/docs/master/system/devices/ivshmem.html) · [QMP Reference](https://www.qemu.org/docs/master/interop/qemu-qmp-ref.html)
* **Xen Documentation:** [Xen Technical Documentation](https://xenbits.xen.org/docs/) · [Grant Tables](https://wiki.xenproject.org/wiki/Grant_Table) · [Event Channels](https://wiki.xenproject.org/wiki/Event_Channel_Internals)
* **NVIDIA Documentation:** [CUDA Toolkit Documentation](https://docs.nvidia.com/cuda/) · [GPUDirect RDMA](https://docs.nvidia.com/cuda/gpudirect-rdma/) · [Open GPU Kernel Modules](https://github.com/NVIDIA/open-gpu-kernel-modules)

---

## 6. Historical Archive Note

Documentation from earlier 2021–2023 initiatives (including LibVF.IO and
Linux-GVM pages) is retained strictly in the archived History section of
[`README.md`](README.md) for historical reference and is not part of the active
Open-IOV stack.
