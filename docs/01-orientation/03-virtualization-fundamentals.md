# Virtualization Fundamentals

> **First-principles theory and hardware primitives.** This chapter builds a
> rigorous mental model of system and I/O virtualization, from Popek and
> Goldberg's classical requirements through hardware-assisted CPU/memory/IOMMU
> extensions to the device-virtualization taxonomy that motivates Open-IOV's
> **virtual GSP (vGSP)** architecture.
>
> Next steps in the progressive-disclosure chain:
> [Virtual I/O Internals](../../wiki/Virtual-IO-Internals.md) (VFIO, `mdev`,
> IOMMUFD, EPT traps, `irqfd`/`ioeventfd`) →
> [System Overview](../03-architecture/01-system-overview.md) (how `vgsp.ko`
> applies these primitives to NVIDIA GPUs).

---

## 1. Classical Virtualization Theory

System virtualization rests on formal properties established half a century ago
that still govern every modern hypervisor (KVM, Xen, Hyper-V, ESXi) and every
virtualized accelerator.

### 1.1 Popek and Goldberg Requirements (1974)

In *Formal Requirements for Virtualizable Third Generation Architectures*
(CACM, 1974), Gerald J. Popek and Robert P. Goldberg defined a **Virtual Machine
Monitor (VMM)** by three properties:

1. **Equivalence (Fidelity):** Any program running under the VMM exhibits
   behavior essentially identical to running on bare hardware (modulo timing
   and resource availability).
2. **Resource Control (Safety):** The VMM retains complete control over
   virtualized physical resources; no guest may directly modify allocation or
   escape its isolation boundary.
3. **Efficiency:** A statistically dominant subset of guest instructions
   executes directly on the physical processor without VMM intervention.

Their **Virtualization Theorem** states that a classical *trap-and-emulate* VMM
can be constructed for an ISA if and only if the set of **sensitive
instructions** (instructions that observe or modify hardware configuration,
privilege state, or translation tables) is a subset of the **privileged
instructions** (instructions that trap when executed in user/guest mode).

### 1.2 Why Classical x86 Failed: and How Hardware Extensions Fixed It

Legacy x86 violated Popek–Goldberg: 17 sensitive instructions (such as `POPF`,
`SGDT`, `SIDT`, `SMSW`) silently behaved differently or leaked host state
instead of trapping at ring 1/3. Three historical responses shaped modern
systems:

* **Dynamic Binary Translation (DBT)**: VMware Workstation and IBM DAISY
  rewrote guest kernel basic blocks at runtime to intercept non-trapping
  sensitive instructions. As Adams and Agesen demonstrated in *A Comparison of
  Software and Hardware Techniques for x86 Virtualization* (ASPLOS 2006), early
  hardware virtualization extensions without hardware MMU virtualization could
  even *lose* to software binary translation because shadow-page-table exits
  dominated total cost.
* **Paravirtualization**: *Xen and the Art of Virtualization* (Barham et al.,
  SOSP 2003) modified the guest OS kernel to replace sensitive instructions and
  page-table mutations with explicit **hypercalls** and ring buffers (grant
  tables + event channels), delivering near-native performance before hardware
  extensions existed, at the cost of requiring guest OS modifications.
* **Hardware-Assisted Virtualization**: Intel VT-x (`VMX`), AMD-V (`SVM`), and
  ARMv8+ Virtualization Extensions (`EL2`) introduced orthogonal root/non-root
  execution modes, hardware-assisted two-stage address translation, and
  virtualized interrupt delivery so **unmodified** guest operating systems run
  at native CPU speed.

### 1.3 Foundational Literature

| Paper / Resource | Core Contribution Relevant to Open-IOV |
|---|---|
| Popek & Goldberg (1974), *Formal Requirements for Virtualizable Third Generation Architectures* | Fidelity, resource control, and efficiency: the exact criteria Open-IOV applies to the GPU interface |
| Goldberg (1974), *Survey of Virtual Machine Research* | Formalizes instruction/device simulation vs. direct execution and software filtering for resource safety |
| Ford et al. (1996), *Microkernels Meet Recursive Virtual Machines* (Fluke) | Cleanly layered, composable VM interfaces where each layer pays overhead only for newly mediated operations |
| Sugerman, Venkitachalam & Lim (2001), *Virtualizing I/O Devices on VMware Workstation's Hosted VMM* | Demonstrates that hosted I/O virtualization can match native throughput once per-operation exit/copy overhead is removed |
| Barham et al. (2003), *Xen and the Art of Virtualization* (SOSP) | Clean separation of control plane vs. high-throughput shared-ring data plane (grant tables, event channels) |
| Adams & Agesen (2006), *A Comparison of Software and Hardware Techniques for x86 Virtualization* (ASPLOS) | Proves why MMU virtualization dominates total overhead: directly echoed in GPU GMMU mirroring and 2 MiB huge-leaf PTEs |
| Ebcioglu et al. (2001), *Dynamic Binary Translation and Optimization* (DAISY) | Adaptive translation tradeoffs: motivating Open-IOV's rule against software emulation of GPU compute |

---

## 2. Hardware-Assisted Virtualization Primitives

Modern hosts combine four hardware subsystems to run unmodified guests safely
and fast. All four are **vendor-documented, standardized interfaces** with
long-term architectural compatibility guarantees:

### 2.1 CPU Virtualization (VT-x / AMD-V / ARM EL2)
Hardware introduces a hypervisor execution mode (VMX root / ARM `EL2`) distinct
from guest kernel/user rings (`VMX non-root` / `EL1`+`EL0`). Privileged traps
cause controlled **VM exits** (e.g., MMIO access to a virtual device register),
while normal compute instructions execute directly on physical cores at native
frequency. See the [Linux KVM API documentation](https://docs.kernel.org/virt/kvm/api.html).

### 2.2 Two-Stage Memory Virtualization (EPT / NPT / ARM Stage-2)
To eliminate expensive software shadow page tables on the CPU, hardware walks
two page tables in silicon:
* **Stage 1 (Guest OS):** Guest Virtual Address (`GVA`) → Guest Physical Address (`GPA`).
* **Stage 2 (Hypervisor - Intel EPT, AMD NPT, ARM Stage-2):** `GPA` → Host Physical Address (`HPA`).

A missing Stage-2 entry raises an **EPT violation / Stage-2 fault** into KVM.
Hypervisors exploit this intentionally for **trapped MMIO**: leaving a virtual
PCI BAR unmapped in Stage-2 causes every guest register read/write to exit cleanly
to the device mediator, while mapping bulk memory regions directly (`mmap`) lets
guest loads/stores execute with zero VM exits.

### 2.3 Platform I/O Memory Management Unit (IOMMU / ARM SMMUv3)
CPU Stage-2 tables only govern *CPU* memory accesses. Without an IOMMU, a DMA-capable
PCIe device assigned to a guest could read or overwrite arbitrary host physical
RAM. The platform IOMMU (Intel **VT-d**, AMD **AMD-Vi**, ARM **SMMUv3**)
intercepts every device DMA transaction on the PCIe/SoC fabric, translating
**I/O Virtual Addresses (`IOVA`)** to **Host Physical Addresses (`HPA`)**
scoped strictly to that device's translation domain (keyed by PCI Requester ID
or StreamID/PASID).

* **Linux VFIO & IOMMUFD:** Linux exposes safe userspace/VMM device assignment
  and IOMMU domain management via
  [VFIO](https://docs.kernel.org/driver-api/vfio.html) and
  [IOMMUFD](https://docs.kernel.org/userspace-api/iommufd.html).
* **Guest-visible IOMMU (`virtio-iommu` / vIOMMU):** On platforms like DGX Spark
  `aarch64`, `virtio-iommu-pci` gives the guest OS its own DMA translation table
  layered cleanly beneath host ARM SMMUv3 enforcement.

### 2.4 Interrupt Virtualization (MSI-X, `irqfd`, `ioeventfd`, Event Channels)
Legacy level-triggered PCI INTx interrupts require costly shared-line exits.
Modern virtual devices use **MSI-X** (Message Signaled Interrupts Extended: 
memory writes to dedicated vector addresses) combined with kernel fast paths:
* **`irqfd` / `eventfd` (KVM):** A host kernel driver (such as `vgsp.ko`) or
  userspace daemon (such as `vhost-blk-uring`) signals an `eventfd`, and KVM
  injects the corresponding MSI-X vector directly into the guest's virtual APIC
  / GIC without bouncing through QEMU userspace.
* **`ioeventfd` (KVM):** Guest MMIO doorbell writes to a registered address
  signal a host `eventfd` directly from KVM without blocking the vCPU in QEMU.
* **Xen Event Channels:** In Xen architectures, asynchronous bitmask-backed
  [event channels](https://wiki.xenproject.org/wiki/Event_Channel_Internals)
  provide the analogous hypervisor-mediated notification primitive alongside
  [grant tables](https://wiki.xenproject.org/wiki/Grant_Table) for inter-domain
  shared memory.

---

## 3. Device Virtualization Taxonomy: Where Open-IOV Fits

Every approach to virtualizing I/O devices and GPUs sits on a spectrum trading
off **guest compatibility**, **performance**, **sharing density**, and **vendor
hardware/license lock-in**:

| Model | Mechanism | Guest Driver | Multi-VM Sharing | Performance | Lock-in / Hardware Requirement |
|---|---|---|---|---|---|
| **Full Device Emulation** | Trap every register & emulate hardware logic in software (e.g., QEMU Bochs VGA) | Stock | High | Very low (unusable for CUDA / 3D) | None |
| **Paravirtualization (VirtIO / VirGL / Xen PV)** | Virtualized ring-buffer protocol (`virtio-gpu`, `virtio-blk`, `vhost-user`) | Custom paravirt guest driver required | High | High for block/net; no native CUDA / NVIDIA ICD | Requires guest driver; cannot run stock NVIDIA CUDA/GL/VK |
| **Direct VFIO PCIe Passthrough** | Bind entire physical PCIe function to `vfio-pci` and hand exclusively to one VM | Unmodified stock | None (1 GPU = 1 VM) | ~100% native | Cannot share one GPU across VMs or host |
| **SR-IOV (Single-Root I/O Virtualization)** | Hardware replicates PCIe Physical Function (PF) into multiple hardware Virtual Functions (VFs), each with its own Requester ID | Stock (VF-aware) | Hardware-capped | Near-native | Hardware-gated & frequently vendor-license-locked on GPUs (standard on NICs like ConnectX-7) |
| **SIOV (Scalable I/O Virtualization)** | Hardware PASID-tagged shared workqueues + software-composed virtual devices | Stock (SIOV-aware) | High | Near-native | Requires PASID/SIOV silicon support |
| **VFIO Mediated Device (`mdev`)** | Host parent driver composes software-defined virtual PCIe functions over VFIO UAPI, trapping control paths and passing through or mediating data paths | Unmodified stock | Software-defined | Depends on mediation boundary | Works on standard silicon without SR-IOV; requires a parent driver |
| **Open-IOV vGSP (`vgsp.ko`)** | **VFIO `mdev` + Firmware-Interface Mediation:** emulates NVIDIA's GSP-RM control plane while mirroring GMMU VASes and replaying guest pushbuffers verbatim on physical GR0/CE lanes | **100% unmodified stock NVIDIA driver** | **Per-VM mdev & disjoint host VAS/TSG** | **96%–103% BM prefill; 300.6 GB/s GDDR6; 244 FPS GL** | **Zero vendor licenses; zero patches; works on consumer & SoC GPUs** |

---

## 4. Why Firmware-Interface Mediation Changes Everything for GPUs

Historically, mediated GPU virtualization (such as Intel GVT-g on legacy Gen9
i915) had to shadow hundreds of shifting hardware MMIO registers and per-generation
command parsers directly against bare silicon. That created immense maintenance
fragility across hardware generations.

Starting with Turing (2018), NVIDIA moved GPU resource management off the host
CPU driver and onto an embedded RISC-V microcontroller inside the GPU: the
**GPU System Processor (GSP)** running **GSP-RM**. As a result:

1. **The management boundary is a message queue, not register lore.** The stock
   guest driver communicates with GSP-RM over non-contiguous shared-memory
   command/status rings using structured RPCs (`GSP_RM_ALLOC`, `GSP_RM_CONTROL`,
   `SET_PAGE_DIRECTORY`, etc.).
2. **The data plane is virtualized through the GMMU.** Once guest GPU page
   tables (4-level VER2 on Turing or 5-level VER3 on Blackwell) are mirrored
   onto a host physical VAS backed by physical GDDR6 or coherent 2 MiB unified
   memory, the guest's own shaders, tensors, descriptors, and pushbuffers execute
   **verbatim** on physical silicon at their native guest virtual addresses: no
   binary translation, no shader patching, no guest awareness.
3. **The Popek–Goldberg criteria hold at the GPU boundary:**
   * *Fidelity:* Stock `nvidia.ko`, `nvidia-uvm.ko`, `libcuda.so`, `libGLX_nvidia`,
     and `nvidia_icd` run completely unmodified.
   * *Resource Control:* The host module owns the physical GPU, physical GMMU
     directories, physical memory backing, and VFIO/IOMMU pin bounds.
   * *Efficiency:* Compute kernels, 3D pipelines, and DMA copies execute directly
     on physical SMs and Copy Engines at P0 boost clocks with pinned
     zero-`vfio_dma_rw` hot paths and 64-deep GPFIFO pipelining.

---

## 5. External Authoritative References

* **Linux Kernel Virtualization & I/O Docs:**
  * [VFIO - "Virtual Function I/O"](https://docs.kernel.org/driver-api/vfio.html)
  * [VFIO Mediated Devices (`mdev`)](https://docs.kernel.org/driver-api/vfio-mediated-device.html)
  * [IOMMUFD Userspace API](https://docs.kernel.org/userspace-api/iommufd.html)
  * [Linux KVM API](https://docs.kernel.org/virt/kvm/api.html)
  * [PCI Peer-to-Peer DMA Support](https://docs.kernel.org/driver-api/pci/p2pdma.html)
* **Hypervisor & VMM References:**
  * [QEMU Documentation](https://www.qemu.org/docs/master/) (VFIO, `vhost-user`, IVSHMEM, QMP)
  * [Xen Project Documentation](https://xenbits.xen.org/docs/) (Grant Tables, Event Channels, PCI Passthrough)
  * [Microsoft Hyper-V Top-Level Functional Specification (TLFS)](https://learn.microsoft.com/en-us/virtualization/hyper-v-on-windows/tlfs/tlfs)
  * [Windows IOMMU-Based GPU Isolation](https://learn.microsoft.com/en-us/windows-hardware/drivers/display/iommu-based-gpu-isolation)

## 6. Continue Reading

* [Virtual I/O Internals](../../wiki/Virtual-IO-Internals.md): deep dive into VFIO containers, groups, region overlays, EPT faults, `mdev`, SR-IOV, and SIOV.
* [System Overview](../03-architecture/01-system-overview.md): how Open-IOV applies these fundamentals in `vgsp.ko`.
* [GMMU, AMAPlib, HALs, Runlists, and GR](../03-architecture/05-gmmu-amap-hal-gr.md): GPU address translation across Turing VER2 and Blackwell VER3.
