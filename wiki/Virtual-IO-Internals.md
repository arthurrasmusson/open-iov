# Virtual I/O Internals

> **Deep dive into Linux VFIO, mediated devices (`mdev`), IOMMUFD, SR-IOV,
> SIOV, and hypervisor memory/interrupt plumbing.** This page builds directly
> on [`Virtualization-Fundamentals.md`](Virtualization-Fundamentals.md) and
> explains the exact kernel and VMM mechanisms `vgsp.ko` (and any modern
> virtualized PCIe/vGPU device) uses on Linux `6.8` through `7.0`.

Status: **2026-12-08 (`master @ a224386c`)**. Every kernel UAPI ioctl, VFIO
struct, and IOMMU primitive documented here is a **standardized Linux kernel /
QEMU interface** with upstream compatibility guarantees (links provided inline);
Open-IOV implementation anchors in `kernel/` are explicitly noted alongside.

![VFIO Mediated Device (mdev) Lifecycle and Host/Guest Trap vs. Direct-Map Path](diagrams/rendered/Open-IOV-VFIO-Mdev-Lifecycle.png)

---

## 1. Comparison of Shared Virtual I/O Assistance Modes

| Dimension | VFIO Mediated Device (`mdev`) | SR-IOV (Hardware VF) | SIOV (Scalable I/O) | Open-IOV vGSP (`vgsp.ko` over `mdev`) |
|---|---|---|---|---|
| **Hardware partitioning silicon** | Not required | Required (PCIe SR-IOV PF/VF) | Required (PASID + shared WQ) | **Not required** (standard consumer/SoC GPUs) |
| **Host visibility into guest work** | Full (parent driver mediates control/submission) | Minimal (VF talks directly to silicon) | High (host composes control plane) | **Full** (GSP-RM RPC + VAS mirror + sanitizer) |
| **Memory isolation primitive** | Platform IOMMU/SMMU + parent GMMU mediation | Platform IOMMU per VF Requester ID + firmware GMMU | IOMMU PASID + firmware GMMU | **Platform IOMMU/SMMU + disjoint host GMMU PDBs** |
| **PCI Requester IDs** | Shared parent RID (isolated via parent DMA map) | Distinct RID per VF | Shared RID + distinct PASID | Parent RID + per-mdev VFIO DMA pin domain |
| **Dynamic monitoring & error containment** | Deep (per-channel/per-RPC telemetry) | Coarse | Deep | **Deep** (per-RPC, per-lane, zero-fault telemetry) |
| **Scheduling flexibility** | Software-defined policy | Firmware/hardware-defined | Software + hardware hybrid | **Host TSGs + physical GSP-RM runlists** |

---

## 2. Core VFIO Architecture (All Modes)

Linux [VFIO (`Documentation/driver-api/vfio.rst`)](https://docs.kernel.org/driver-api/vfio.html)
and its modern successor [IOMMUFD (`Documentation/userspace-api/iommufd.rst`)](https://docs.kernel.org/userspace-api/iommufd.html)
allow a userspace VMM (QEMU, Cloud Hypervisor, crosvm) to expose PCIe or
mediated devices to a guest VM safely through an IOMMU.

### 2.1 Groups, Containers, and IOMMU Binding

1. **IOMMU Groups:** An IOMMU group is the smallest set of physical devices
   that the platform IOMMU (Intel VT-d, AMD-Vi, ARM SMMUv3) can isolate from
   one another. Every device in a group bound to `vfio-pci` (or an `mdev`
   isolated group) exposes a character node `/dev/vfio/<group_id>`.
2. **VFIO Container (or IOMMUFD):** Opening `/dev/vfio/vfio` creates a
   **container** representing a single IOMMU address-space domain for a VM.
   QEMU binds each group into the container via
   `ioctl(group_fd, VFIO_GROUP_SET_CONTAINER, &container_fd)`.
3. **Programming the IOMMU:** QEMU selects the IOMMU driver via
   `ioctl(container_fd, VFIO_SET_IOMMU, VFIO_TYPE1_IOMMU)` (or `VFIO_TYPE1v2_IOMMU`
   / `IOMMUFD` `vfio_cdev`). Once configured, every group added to the container
   inherits the same DMA translation table.
4. **DMA Mapping (`VFIO_IOMMU_MAP_DMA` / `UNMAP_DMA`):** QEMU's
   `MemoryListener` watches guest RAM regions and issues `VFIO_IOMMU_MAP_DMA`
   to pin guest RAM pages and install `IOVA (GPA) → HPA` mappings in the
   IOMMU. When guest RAM is backed by 2 MiB THP shared `tmpfs` (`align=2M`),
   contiguous 2 MiB ranges map cleanly without 4 KiB page fragmentation.
   In `vgsp.ko`, `VFIO_IOMMU_UNMAP_DMA` invokes `gsp_phys_verbatim_dma_unmap()`,
   which checks the O(1) 65,536-bucket `verbatim_page_ht` ownership hash before
   acquiring any lock and segregates 4 KiB page-table unmaps
   (`GSP_VERBATIM_AP_PT`) from data windows (`94b4dbdf`, `a5174935`).

### 2.2 The VFIO Device File Descriptor & Region Overlays

After the container is active, QEMU acquires a device fd via
`ioctl(group_fd, VFIO_GROUP_GET_DEVICE_FD, "<bdf-or-uuid>")`. The device fd
exposes PCIe BARs, PCI config space, and optional vendor-defined regions as
disjoint file-offset intervals discovered through standard UAPI ioctls
([`include/uapi/linux/vfio.h`](https://github.com/torvalds/linux/blob/master/include/uapi/linux/vfio.h)):

| IOCTL | Purpose | How `vgsp.ko` Implements It (`kernel/main.c`, `kernel/ioctl.c`) |
|---|---|---|
| `VFIO_DEVICE_GET_INFO` | Reports `VFIO_DEVICE_FLAGS_PCI`, `VFIO_DEVICE_FLAGS_RESET`, `num_regions`, `num_irqs` | Advertises standard PCI device + reset + BAR0/1/3/Config regions + INTx/MSI/MSI-X |
| `VFIO_DEVICE_GET_REGION_INFO` | Per-region `size`, `offset`, `flags` (`READ`, `WRITE`, `MMAP`, sparse mmap caps) | BAR0 trapped (`READ|WRITE`, no direct mmap on GB10B); BAR1 `MMAP` (`VM_PFNMAP` demand-paged GMMU via `bar1_mmu.c`); PCI config trapped |
| `VFIO_DEVICE_GET_IRQ_INFO` | Per-IRQ type (`INTX`, `MSI`, `MSIX`, `ERR`, `REQ`) vector counts & flags | Advertises MSI-X vectors matching TU104 (`0x68`) or GB10B (`0xb0`) capability layout |
| `VFIO_DEVICE_SET_IRQS` | Binds KVM `eventfd`s to device interrupt vectors | Stores `eventfd_ctx` refs (`kernel/irq.c`), signaled locklessly by `gsp_emu_N` and `gsp-verbatim` |
| `VFIO_DEVICE_RESET` | Resets virtual device cleanly on guest reboot / FLR | Quiesces verbatim lanes, unpins cached pages, resets emulated GSP-RM state |

### 2.3 Trapped MMIO (EPT / Stage-2 Faults) vs. Direct `mmap()` Regions

Every region exposed by a VFIO device chooses one of two host-kernel execution
paths (or mixes them per sub-page via **sparse mmap** region capabilities):

* **Trapped (Emulated) Region:** QEMU registers an I/O `MemoryRegion` with no
  host RAM backing. Guest reads/writes cause a CPU **EPT violation / ARM
  Stage-2 fault** → KVM exits to QEMU → QEMU invokes `pread()`/`pwrite()` on
  the VFIO device fd → `vgsp.ko` handles the register access in
  `kernel/bar_emulation.c` (e.g., BAR0 doorbells waking `gsp-verbatim` in
  `<2 µs`, or `CPU_INTR` W1C/W1S registers).
* **Direct-Mapped (`MMAP`) Region:** QEMU maps the VFIO region offset via
  `mmap()` and installs the resulting HVA into KVM's Stage-2 tables. Guest
  accesses execute at native memory speed with zero VM exits.
* **Demand-Paged `VM_PFNMAP` (`kernel/bar1_mmu.c`):** On Turing TU104, `vgsp.ko`
  combines the best of both worlds for BAR1: QEMU `mmap()`s BAR1, and
  `vgsp.ko` attaches a `VM_PFNMAP` `.fault` handler. The first guest access to a
  BAR1 page faults once into `bar1_mmu.c`, which walks the guest's Turing VER2
  BAR1 `PDB3`, inserts the backing host PFN via `vmf_insert_pfn()` (demoting a
  64 KiB GDDR6 PMA block to SYSMEM if needed), and leaves all subsequent
  accesses zero-exit until `MMU_INVALIDATE` zaps the VMA!

### 2.4 Interrupts and Signaling (`irqfd` & `ioeventfd`)

* **Host → Guest (`irqfd`):** QEMU attaches a KVM `irqfd` to an `eventfd` and
  hands that `eventfd` to `vgsp.ko` via `VFIO_DEVICE_SET_IRQS`. When `vgsp.ko`
  calls `eventfd_signal()`, KVM injects the MSI-X interrupt directly into the
  guest virtual APIC / GICv3 without waking QEMU.
* **Guest → Host (`ioeventfd`):** Used heavily by paravirtual devices like
  `vhost-user-blk` (`tools/vhost-blk-uring`) so guest virtqueue kicks signal a
  host daemon's `kick_fd` directly from KVM, and suppressed completely during
  high-IOPS bursts via `VIRTIO_RING_F_EVENT_IDX`!

---

## 3. Mediated Device (`mdev`) Internals & Linux 7.0 `mdev_compat.c`

Linux's [VFIO Mediated Device framework (`Documentation/driver-api/vfio-mediated-device.rst`)](https://docs.kernel.org/driver-api/vfio-mediated-device.html)
decouples virtual device lifecycle from physical PCIe SR-IOV hardware:

1. **Parent Registration:** `vgsp.ko` binds (or attaches to) the physical
   parent GPU (`10de:1ed3` TU104 or `10de:2e12` GB10B) and calls
   `mdev_register_parent()`, advertising named mdev profiles under
   `/sys/bus/pci/devices/<bdf>/mdev_supported_types/` (e.g.,
   `nvidia-vgpu-turing-2g`, `nvidia-vgpu-turing-4g`,
   `nvidia-vgpu-gb10-{4g,8g,16g,128g}`).
2. **Instance Creation:** Writing a UUID to
   `.../mdev_supported_types/<type>/create` instantiates a mediated device
   under `/sys/bus/mdev/devices/<UUID>/`, invokes `vgsp.ko`'s `.probe()`
   callback, and allocates an isolated `struct nv_vgpu_device` with its own
   PCIe config space, BAR shadows, GSP-RM context, and VFIO ops.
3. **Linux 7.0 Compatibility (`kernel/mdev_compat.c`):** Some distribution
   kernels (notably DGX Spark's `aarch64` Linux `7.0.0-1019-nvidia`) enable
   `CONFIG_VFIO` and `CONFIG_IOMMUFD` but omit `CONFIG_VFIO_MDEV`. Rather than
   requiring users to recompile or downgrade their host kernel, `vgsp.ko`
   automatically compiles `kernel/mdev_compat.c` when
   `!IS_ENABLED(CONFIG_VFIO_MDEV)` (empty TU on Linux `6.8`), providing a
   self-contained `mdev` bus/sysfs/VFIO bridge complete with `-EBUSY`
   protection on `remove_store()` while QEMU still holds an open VFIO device fd
   (`5d7e3389`, `0e1b9619`).

---

## 4. Two-Level MMU Isolation: Platform IOMMU + GPU GMMU

A shared virtual GPU requires **two orthogonal MMUs** working in concert (see
[`Introduction-to-GMMU.md`](Introduction-to-GMMU.md) for the full bit-level
breakdown):

* **Platform IOMMU / ARM SMMUv3:** Guarantees that any DMA issued by the
  physical GPU (or a VFIO-assigned NIC like ConnectX-7) on behalf of VM A can
  reach **only** physical RAM belonging to VM A's VFIO container.
* **GPU GMMU (Turing 4-Level VER2 / Blackwell 5-Level VER3):** Guarantees that
  within the GPU, each context and each VM operates inside its own disjoint
  Page Directory Base (`PDB`), preventing cross-context VRAM/sysmem access.

**Peer-to-Peer (P2P) DMA & ACS Caveat:** On PCIe root complexes and switches,
Peer-to-Peer DMA between two devices behind the same bridge can bypass the
host IOMMU unless **PCIe Access Control Services (ACS)** redirects upstream
transactions through the IOMMU. Always verify IOMMU group separation before
assigning peer devices to distinct untrusted VMs; see
[`P2PDMA-and-RoCE-RDMA.md`](P2PDMA-and-RoCE-RDMA.md) for how Open-IOV
composes `vgsp.ko` with dual-rail ConnectX-7 RoCE.

---

## 5. SR-IOV, SIOV, and Xen Equivalents

* **SR-IOV (`PCI-SIG`):** Hardware replicates PCIe configuration spaces and
  BARs into Virtual Functions (VFs). Open-IOV uses SR-IOV/VFIO natively for
  companion networking hardware (e.g., ConnectX-7 `totalvfs=8` for RoCE), while
  providing GPU virtualization on silicon where GPU SR-IOV is absent or
  license-gated.
* **SIOV (Scalable I/O Virtualization):** Uses PCIe **PASID** (Process Address
  Space ID) to tag shared hardware workqueues so one physical device serves
  hundreds of lightweight software-composed virtual devices over `IOMMUFD`.
* **Xen Equivalents:** On Xen hypervisors, QEMU/VFIO `mdev` maps conceptually
  to a Xen device model + [Xen PCI Passthrough](https://wiki.xenproject.org/wiki/Xen_PCI_Passthrough)
  for the GPU-owning relay domain, using [Xen Grant Tables](https://wiki.xenproject.org/wiki/Grant_Table)
  for cross-domain page sharing and [Xen Event Channels](https://wiki.xenproject.org/wiki/Event_Channel_Internals)
  in place of KVM `irqfd`/`ioeventfd`.

---

## 6. Authoritative Upstream References

* [Linux Kernel VFIO Documentation](https://docs.kernel.org/driver-api/vfio.html) & [`include/uapi/linux/vfio.h`](https://github.com/torvalds/linux/blob/master/include/uapi/linux/vfio.h)
* [Linux Kernel VFIO Mediated Devices (`mdev`)](https://docs.kernel.org/driver-api/vfio-mediated-device.html) & [`samples/vfio-mdev/`](https://elixir.bootlin.com/linux/latest/source/samples/vfio-mdev)
* [Linux Kernel IOMMUFD Userspace API](https://docs.kernel.org/userspace-api/iommufd.html)
* [Linux Kernel PCI P2PDMA](https://docs.kernel.org/driver-api/pci/p2pdma.html) & [DMA-BUF](https://docs.kernel.org/driver-api/dma-buf.html)
* [QEMU System & VFIO Documentation](https://www.qemu.org/docs/master/) & [`vhost-user` Protocol Specification](https://www.qemu.org/docs/master/interop/vhost-user.html)
* [Xen Project Documentation](https://xenbits.xen.org/docs/)

## 7. Related Wiki Pages

* [`Virtualization-Fundamentals.md`](Virtualization-Fundamentals.md): first-principles virtualization theory.
* [`Host-Module.md`](Host-Module.md): how `vgsp.ko` implements VFIO, `bar1_mmu.c`, `mdev_compat.c`, and internal threads.
* [`Introduction-to-GMMU.md`](Introduction-to-GMMU.md) & [`GMMU-Multi-Tenant-Protection.md`](GMMU-Multi-Tenant-Protection.md): GPU MMU translation and isolation.
* [`P2PDMA-and-RoCE-RDMA.md`](P2PDMA-and-RoCE-RDMA.md) & [`Vhost-Blk-Uring-Storage.md`](Vhost-Blk-Uring-Storage.md): multi-node RoCE RDMA and zero-coroutine `io_uring` `vhost-user-blk`.
