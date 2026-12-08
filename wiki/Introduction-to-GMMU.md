# Introduction to GMMU

> **GPU address translation from first principles: across Turing VER2 (4-level
> 49-bit) and Blackwell VER3 (5-level 57-bit).** Explains how the CPU MMU, GPU
> GMMU, and platform IOMMU/SMMU compose in Open-IOV, how `vgsp.ko` mirrors guest
> page tables at up to 128 GiB scale with 2 MiB huge-leaf PTEs, and how
> `kernel/bar1_mmu.c` demand-pages PCI BAR1. Canonical sources:
> [`../docs/03-architecture/05-gmmu-amap-hal-gr.md`](../docs/03-architecture/05-gmmu-amap-hal-gr.md)
> and [`../docs/03-architecture/14-multi-tenant-gmmu-protection.md`](../docs/03-architecture/14-multi-tenant-gmmu-protection.md).

Status: **2026-12-08 (`master @ a224386c`)**.

![The Three MMUs in Open-IOV: CPU MMU, GPU GMMU (VER2 and VER3), and Platform IOMMU/SMMU](diagrams/rendered/Open-IOV-Three-MMU-Address-Translation.png)

---

## 1. The Three MMUs in a Virtualized GPU Stack

| Property | CPU MMU (Standardized) | GPU GMMU (Observed Vendor HW) | Platform IOMMU / ARM SMMUv3 (Standardized) |
|---|---|---|---|
| **Translates** | Process VA → GPA (Stage 1) → HPA (Stage 2 EPT/NPT) | Engine GPU VA → GPU PA (GDDR6 / sysmem / peer) | Device DMA `IOVA` → Host Physical Address (`HPA`) |
| **Lives in** | CPU core | GPU silicon | Host chipset (Intel VT-d / AMD-Vi) or SoC (ARM SMMUv3) |
| **Programmed by** | Guest OS + KVM | Guest `nvidia.ko` (guest PDBs) mirrored by `vgsp.ko` into disjoint host PDBs | Host Linux kernel via [VFIO](https://docs.kernel.org/driver-api/vfio.html) / [IOMMUFD](https://docs.kernel.org/userspace-api/iommufd.html) |
| **Isolation scope** | Process ↔ Process & VM ↔ VM (CPU) | GPU Context ↔ GPU Context (disjoint PDBs) | VM/Device ↔ VM/Device (hardware DMA boundary) |

**The Key Architectural Invariant:** When `vgsp.ko` mirrors a guest's GMMU page
tables into a host hardware VAS, **every guest GPU virtual address stays
identical** inside the host VAS. Guest shaders, QMDs, textures, and CUDA Graphs
execute verbatim on physical silicon with zero pointer patching, while the host
controls every underlying physical page mapping and IOMMU/SMMU translation.

---

## 2. Turing GMMU VER2 (4-Level, 49-Bit VA)

> **Observed hardware format:** Verified on Turing `TU104` with stock NVIDIA
> `570.144` (2026-10..12); vendor-internal format, not guaranteed stable across
> future architectures.

| Depth | HW Level | VA Bits | Index Bits | Entry Size | Role |
|---|---|---|---|---|---|
| 0 | `PDE3` | `48:47` | 2 | 8 B | Root directory base (PDB) |
| 1 | `PDE2` | `46:38` | 9 | 8 B | Pointer PDE |
| 2 | `PDE1` | `37:29` | 9 | 8 B | Pointer PDE (`NO_ATS` bit 5) |
| 3 | `PDE0` | `28:21` | 8 | 16 B dual / 8 B leaf | Dual BIG (64 KiB) + SMALL (4 KiB) PDE, or 2 MiB leaf (`bit 0 = 1`) |
| 4 | `PTE` | `20:16` / `20:12` | 5 / 9 | 8 B | Leaf PTE: `valid` (0), `aperture` (2:1 - 0=VID, 1=PEER, 2=SYS_COH, 3=SYS_NCOH), `vol` (3), `ro` (6), `VID PA` (`32:8 << 12`), `SYS PA` (`53:8 << 12`), `kind` (`63:56`) |

* **Turing Sparse PTEs (`038e573b`):** Encoded as `VALID = 0, VOL = 1`
  (`0x8ULL`) across 4 KiB, 64 KiB, and 2 MiB shapes so Vulkan/DXVK unbound
  sparse tiles drop writes silently instead of raising `FAULT_PTE`.
* **Host Demand-Paged BAR1 GMMU (`kernel/bar1_mmu.c`, `bar1_mmu=1`):** Guest
  CPU accesses to PCI BAR1 fault into a `VM_PFNMAP` VMA whose `.fault` handler
  walks the guest's Turing VER2 BAR1 `PDB3`, inserts the backing host PFN
  (emulated vidmem shadow / pinned guest sysmem / shared zero sparse page), and
  zaps all BAR1 VMAs on `MMU_INVALIDATE`.
* **Coherent Host PMA GDDR6 (`gsp_phys_gddr6_vram=1`):** Guest `VIDMEM` pages
  above `32 MiB` are backed by real physical host GDDR6 (`300.6 GB/s` D2D) in
  64 KiB coherence blocks (`SYSMEM`/`GDDR6`/`BAR1_PIN`/`PT_PIN`), demoting
  transparently back to SYSMEM on host/BAR1 CPU faults (`bar1_epoch`).
  `verbatim_sanitize_kind()` preserves uncompressed Turing kinds (`0x00..0x06`,
  `0x0f`) and remaps compressed kinds `0x08..0x0e` when `bDisableCompbitBacking=1`.

---

## 3. Blackwell GMMU VER3 (5-Level, 57-Bit VA)

> **Observed hardware format:** Verified on DGX Spark `GB10 / GB20B` (`SM 12.1`)
> with stock NVIDIA `580.178.04` / `580.196.07` (2026-12); vendor-internal
> format.

| Depth | HW Level | VA Bits | Role |
|---|---|---|---|
| 0 | `PDE4` | `56:48` | 57-bit top root (accepts 1-entry 8 B roots on `COPY_SERVER_PDES`) |
| 1–3 | `PDE3..PDE1` | `47:21` | Intermediate 9-bit page directories |
| 4 | `PDE0` (`PD0.big` / `PD0.small`) | `28:21` | **2 MiB huge-leaf PTE (`PD0.big`)** or pointer to 4 KiB / 64 KiB PT |
| 5 | `PTE` | `20:12` | Leaf PTE carrying Blackwell Page Control Flags (`PCF`) |

* **0FB Coherent Unified Memory:** GB10 has no discrete GDDR VRAM; every guest
  and host GPU page lives in coherent unified LPDDR5X mapped through ARM SMMUv3.
* **Blackwell `PCF` L2-Bypass (`0e1b9619`):** `NV_MMU_VER3_PTE_PCF[0]` controls
  L2 caching (`PRIVILEGE_RW_ATOMIC_UNCACHED_ACE -> 0x1d`, `REGULAR_UNCACHED ->
  0x0d`; GR0 buffers `MAIN=0x09d`, `PATCH=0x08d`). Missing uncached ACE on GR0
  buffers trapped FECS method `0x7d` output inside GB10's 24 MiB L2 cache away
  from GSP RISC-V.
* **2 MiB Huge-Leaf PTEs + Contiguous SMMUv3 `sg_table` (`0a1c4976`, `44743f20`,
  `3fa61e99`):** When guest RAM is backed by 2 MiB THP shared `tmpfs`, `vgsp.ko`
  coalesces all 512 × 4 KiB pages of a full 2 MiB window into one
  `dma_map_sgtable()` call and one Blackwell `PD0.big` 2 MiB leaf PTE: scaling
  VAS mirroring to **128 GiB** (`65,536` windows, 65,536-bucket O(1) ownership
  hash, pinned guest PT cache `pt_cache_ht`, segregated `GSP_VERBATIM_AP_PT`
  unmaps).
* **Blackwell Sparse PTEs (`8676b681`):** Encoded as `PCF = 1` (`0x8ULL`).

---

## 4. Isolation Properties & Open Hardening

* **Proven hardware boundary:** Disjoint per-context GMMU Page Directories
  (`PDB`s) separate GPU contexts; neither VER2 nor VER3 PTEs carry a tenant ACL
  bit, so multi-tenant isolation relies on **topology** (disjoint host PDBs +
  disjoint backing allocations + platform IOMMU/SMMU domains).
* **Active hardening:** Formal adversarial fuzzing of guest PT updates,
  verification of `read_only` bit enforcement across workloads, and hard
  concurrent multi-VM VRAM quotas remain active work
  ([`GMMU-Multi-Tenant-Protection.md`](GMMU-Multi-Tenant-Protection.md)).

---

## 5. Related Pages

* [`GMMU-Multi-Tenant-Protection.md`](GMMU-Multi-Tenant-Protection.md): multi-tenant isolation & PagedAttention protection design.
* [`Execution-Plane.md`](Execution-Plane.md): VAS mirroring, `pte_smart`, and pinned PT cache (`pt_cache_ht`).
* [`UVM-in-the-Guest.md`](UVM-in-the-Guest.md): how `nvidia-uvm.ko` builds and invalidates page trees.
* [`P2PDMA-and-RoCE-RDMA.md`](P2PDMA-and-RoCE-RDMA.md) & [`Vhost-Blk-Uring-Storage.md`](Vhost-Blk-Uring-Storage.md): how 2 MiB THP guest RAM composes GMMU, SMMUv3, RoCE, and `vhost-blk-uring`.
