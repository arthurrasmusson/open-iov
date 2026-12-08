# Virtualization Fundamentals

> **First-principles foundation.** Before diving into VFIO file descriptors,
> GPU Memory Management Units, or GSP-RM RPCs, this page explains *why* system
> and I/O virtualization work the way they do, from Popek & Goldberg's 1974
> virtualization theorem through hardware CPU/memory/IOMMU extensions to the
> device-virtualization taxonomy that motivates Open-IOV's **virtual GSP
> (vGSP)** architecture. Canonical source:
> [`../docs/01-orientation/03-virtualization-fundamentals.md`](../docs/01-orientation/03-virtualization-fundamentals.md).

Status: **2026-12-08 (`master @ a224386c`)**. All hardware and kernel
primitives below are **vendor-documented / standardized stable interfaces**
with explicit architectural compatibility guarantees.

---

## 1. Classical Virtualization Theory

In 1974, Gerald J. Popek and Robert P. Goldberg (*Formal Requirements for
Virtualizable Third Generation Architectures*) defined a Virtual Machine
Monitor (VMM) by three formal properties that still govern every modern
hypervisor and virtual GPU:

1. **Equivalence (Fidelity):** Software running inside a VM behaves identically
   to running on bare hardware (modulo timing and allocated capacity).
2. **Resource Control (Safety):** The VMM retains exclusive authority over
   physical resources; no guest may escape its isolation domain.
3. **Efficiency:** The overwhelming majority of guest instructions execute
   directly on physical silicon without VMM intervention.

Their **Virtualization Theorem** states that classical *trap-and-emulate*
works if and only if every **sensitive instruction** (observing or altering
privilege, configuration, or address translation) is also a **privileged
instruction** that traps in guest mode. Legacy x86 violated that theorem,
leading historically to **dynamic binary translation** (VMware Workstation,
IBM DAISY) and **paravirtualization** (Xen SOSP 2003: explicit hypercalls,
grant tables, and event channels requiring guest OS changes) before hardware
vendors added native virtualization extensions.

### Foundational Papers

* **Popek & Goldberg (1974)** ([Formal Requirements for Virtualizable Third Generation Architectures](https://en.wikipedia.org/wiki/Popek_and_Goldberg_virtualization_requirements)) formalizes fidelity, safety, and efficiency.
* **Goldberg (1974)** ([Survey of Virtual Machine Research](https://inst.eecs.berkeley.edu/~cs252/sp17/papers/goldberg-vm-survey.pdf)) distinguishes instruction simulation from software-filtered direct execution.
* **Ford et al. (1996)** ([Microkernels Meet Recursive Virtual Machines (Fluke)](https://www.flux.utah.edu/download?uid=106)) composable VM interfaces paying overhead only for newly mediated semantics.
* **Sugerman, Venkitachalam & Lim (2001)** ([Virtualizing I/O Devices on VMware Workstation's Hosted VMM](https://www.usenix.org/legacy/events/usenix01/sugerman.html)) proves hosted I/O virtualization matches native throughput once per-operation exits and copies are eliminated.
* **Barham et al. (2003)** ([Xen and the Art of Virtualization (SOSP)](https://www.cl.cam.ac.uk/research/srg/netos/papers/2003-xensosp.pdf)) establishes the clean split between control plane and shared-ring data plane.
* **Adams & Agesen (2006)** ([A Comparison of Software and Hardware Techniques for x86 Virtualization (ASPLOS)](https://www.vmware.com/pdf/asplos235_adams.pdf)) proves why MMU virtualization dominates performance, directly echoed by Open-IOV's GMMU VAS mirroring and 2 MiB huge-leaf PTEs.

---

## 2. The Four Hardware Virtualization Pillars

Modern Linux/KVM and Xen hosts compose four standardized hardware mechanisms:

| Pillar | Hardware / Kernel Primitive | Role in Open-IOV (`vgsp.ko`) | Authoritative Documentation |
|---|---|---|---|
| **CPU Virtualization** | Intel VT-x (`VMX`), AMD-V (`SVM`), ARMv8+ `EL2` | Runs unmodified guest kernels and userspace natively; traps sensitive MMIO cleanly via VM exits | [Linux KVM API](https://docs.kernel.org/virt/kvm/api.html) |
| **Two-Stage Memory Translation** | Intel EPT, AMD NPT, ARM Stage-2 (`GVA → GPA → HPA`) | Direct-maps guest RAM (2 MiB THP) with zero exits; selectively traps emulated BAR0 MMIO and BAR1 demand faults (`bar1_mmu.c`) | [KVM MMU Docs](https://docs.kernel.org/virt/kvm/x86/mmu.html) |
| **Platform IOMMU / SMMU** | Intel VT-d, AMD-Vi, ARM SMMUv3, `virtio-iommu-pci` | Enforces per-VM DMA isolation (`IOVA → HPA`) for physical GPU DMA and VFIO-assigned ConnectX-7 NICs | [Linux VFIO](https://docs.kernel.org/driver-api/vfio.html) · [IOMMUFD](https://docs.kernel.org/userspace-api/iommufd.html) |
| **Interrupt Virtualization** | PCIe MSI-X, KVM `irqfd`/`ioeventfd`, Xen Event Channels | Delivers lockless completion wakeups from `vgsp.ko` and `vhost-blk-uring` directly into guest vCPUs | [QEMU Docs](https://www.qemu.org/docs/master/) · [Xen Event Channels](https://wiki.xenproject.org/wiki/Event_Channel_Internals) |

---

## 3. Device Virtualization Taxonomy: Where Open-IOV Fits

| Approach | How It Works | Guest Driver | Multi-VM Sharing | Performance | Lock-in / Hardware Requirement |
|---|---|---|---|---|---|
| **Full Device Emulation** | Trap every register and simulate device behavior in software | Stock | High | Very low (unusable for CUDA / 3D) | None |
| **Paravirtualization (VirtIO / VirGL / Xen PV)** | Shared ring buffers with custom guest driver (`virtio-blk`, `virtio-gpu`) | Custom guest driver | High | High for block/net; no native CUDA / NV Vulkan ICD | Cannot run stock NVIDIA CUDA/GL/VK |
| **Direct VFIO Passthrough** | Assign entire physical PCIe function exclusively to one VM | Unmodified stock | None (1 GPU = 1 VM) | ~100% native | Sacrifices sharing and host usability |
| **SR-IOV** | Hardware replicates PF into hardware VFs with separate PCI Requester IDs | Stock (VF-aware) | Hardware-capped | Near-native | Hardware-gated & frequently license-locked on GPUs (standard on NICs) |
| **SIOV** | Hardware PASID shared workqueues + software-composed virtual devices | Stock (SIOV-aware) | High | Near-native | Requires PASID/SIOV silicon |
| **VFIO Mediated Device (`mdev`)** | Host parent driver composes virtual PCIe devices over VFIO UAPI | Unmodified stock | Software-defined | Depends on mediation boundary | Works on standard silicon without SR-IOV |
| **Open-IOV vGSP (`vgsp.ko`)** | **VFIO `mdev` + GSP-RM Firmware-Interface Mediation + Verbatim GMMU Execution** | **100% unmodified stock NVIDIA driver** | **Per-VM mdev + disjoint host VAS & TSG** | **96%–103% BM prefill; 300.6 GB/s GDDR6; 244 FPS GL** | **Zero vendor licenses; zero patches; x86_64 Turing & aarch64 Blackwell GB10** |

---

## 4. Why GSP-RM Mediation Solves GPU Virtualization Cleanly

Earlier mediated GPU projects had to intercept hundreds of generation-specific
hardware registers directly against silicon. Since Turing, NVIDIA's driver
instead boots an embedded RISC-V **GPU System Processor (GSP)** and manages
the GPU over a compact shared-memory RPC interface (**GSP-RM**).

Open-IOV applies Popek–Goldberg directly at that boundary:
* **Emulate the interface:** `vgsp.ko` answers the GSP boot handshake, RPC
  message queues, BAR0 registers, and display controls so stock `nvidia.ko`
  initializes identically to bare metal.
* **Pass through the work:** `vgsp.ko` mirrors guest GMMU page tables (4-level
  Turing VER2 or 5-level Blackwell VER3 with 2 MiB huge-leaf PTEs) into host
  hardware VASes backed by real physical GDDR6 or coherent LPDDR5X, and replays
  guest pushbuffers **verbatim** on physical GR0 and CE engines at full P0
  boost clocks.

---

## 5. Continue Reading (Progressive Disclosure)

1. [`Virtual-IO-Internals.md`](Virtual-IO-Internals.md): deep dive into VFIO containers, groups, `mdev` callbacks, region overlays, EPT traps, `irqfd`/`ioeventfd`, SR-IOV, and SIOV.
2. [`System-Overview.md`](System-Overview.md): how `vgsp.ko` assembles these primitives end to end.
3. [`Introduction-to-GMMU.md`](Introduction-to-GMMU.md): how CPU MMU, GPU GMMU, and platform IOMMU/SMMU compose across Turing and Blackwell.
4. [`GSP-and-GSP-RM.md`](GSP-and-GSP-RM.md): the firmware control plane that makes unmodified drivers possible.
5. [`P2PDMA-and-RoCE-RDMA.md`](P2PDMA-and-RoCE-RDMA.md) & [`Vhost-Blk-Uring-Storage.md`](Vhost-Blk-Uring-Storage.md): scaling beyond one VM with VFIO ConnectX-7 RoCE and zero-coroutine `io_uring` virtual storage.
