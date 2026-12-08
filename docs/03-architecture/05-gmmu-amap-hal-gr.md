# GMMU, AMAPlib, HALs, Runlists, and GR

> The engine side: how addresses translate, how work is scheduled, and what
> "GR" actually is. Read this when you need to know what the guest's work
> *means*.

## 1. GMMU: the GPU memory management unit

The GMMU translates GPU virtual addresses (VAs) used by hardware engines into
physical addresses (VRAM offsets, coherent system memory, or peer memory).
Open-IOV implements native walkers and host VAS mirrors for **two GMMU
generations** (both vendor-internal hardware formats observed and verified live
on silicon; not vendor-guaranteed stable across future architectures):

![The Three MMUs in Open-IOV: CPU MMU, GPU GMMU (VER2 & VER3), and Platform IOMMU/SMMU](../../wiki/diagrams/rendered/Open-IOV-Three-MMU-Address-Translation.png)

### 1.1 Turing VER2 (4-Level, 49-bit VA: Observed on TU104 / `570.144`)

| Level | HW Name | Entries | VA Bits | Entry Size | Notes |
|---|---|---|---|---|---|
| 0 | `PDE3` | 4 | `48:47` | 8 B | Root directory base (PDB) |
| 1 | `PDE2` | 512 | `46:38` | 8 B | Pointer PDE |
| 2 | `PDE1` | 512 | `37:29` | 8 B | Pointer PDE (`NO_ATS` set here) |
| 3 | `PDE0` | 256 | `28:21` | 16 B dual / 8 B leaf | Dual BIG (64 KiB PT) + SMALL (4 KiB PT), or 2 MiB leaf (`bit 0 = 1`) |
| 4 | `PTE` | 32 / 512 | `20:16` / `20:12` | 8 B | Leaf PTE: `VID` PA in `32:8 << 12`, `SYS` PA in `53:8 << 12` |

* **Sparse PTEs (DXVK / Vulkan):** Turing encodes sparse tiles as
  `VALID = 0, VOL = 1` (`0x8ULL`) across 4 KiB, 64 KiB, and 2 MiB shapes so
  unbound reads return zero and writes drop silently in hardware rather than
  raising `FAULT_PTE` (`038e573b`).
* **Host Demand-Paged BAR1 GMMU (`kernel/bar1_mmu.c`):** Guest CPU accesses to
  PCI BAR1 fault into a `VM_PFNMAP` VMA whose `.fault` handler walks the
  guest's Turing VER2 BAR1 `PDB3`, inserts host PFNs (`VIDMEM` shadow / pinned
  `SYSMEM` / shared zero sparse page), and zaps VMAs on `MMU_INVALIDATE`
  coordinated by monotonic `bar1_epoch` against the GDDR6 PMA residency table.
* **Coherent Host PMA GDDR6 VRAM (`gsp_phys_gddr6_vram=1`):** Guest `VIDMEM`
  pages above `gsp_phys_gddr6_min_off` (`32 MiB`) are promoted into real
  physical host GDDR6 (`[0x04000000, gsp_fw_rsvd_start)`) with L2-cacheable
  `VIDMEM` leaf PTEs (`300.6 GB/s` D2D) and per-64 KiB residency tracking
  (`SYSMEM` / `GDDR6` / `BAR1_PIN` / `PT_PIN`). Setting
  `bDisableCompbitBacking = 1` in `MEMSYS_GET_STATIC_CONFIG` routes 3D OpenGL/
  Vulkan surfaces directly into uncompressed physical GDDR6 (`ed723114`).

### 1.2 Blackwell VER3 (5-Level, 57-bit VA: Observed on DGX Spark GB10 / `580.178.04`–`580.196.07`)

| Level | HW Name | VA Bits | Role |
|---|---|---|---|
| 0 | `PDE4` | `56:48` | 57-bit top root (accepts 1-entry 8 B roots on `COPY_SERVER_PDES`) |
| 1–3 | `PDE3..PDE1` | `47:21` | Intermediate 9-bit page directories |
| 4 | `PDE0` (`PD0.big` / `PD0.small`) | `28:21` | 2 MiB huge-leaf PTE (`PD0.big`) or pointer to 4 KiB / 64 KiB PT |
| 5 | `PTE` | `20:12` | Leaf PTE carrying Blackwell Page Control Flags (`PCF`) |

Key Blackwell VER3 observations proven on live GB10 silicon (`0e1b9619`,
`8676b681`, `0a1c4976`, `44743f20`, `3fa61e99`, `a5174935`):
* **0FB Coherent Unified Memory:** GB10 has no discrete GDDR VRAM; all guest
  and host GPU allocations live in coherent unified LPDDR5X (`SYSMEM_COH` /
  `SYSMEM_NON_COH`) mapped through ARM SMMUv3.
* **Blackwell `PCF` L2-Bypass Encoding:** `NV_MMU_VER3_PTE_PCF[0]` controls L2
  bypass (`PRIVILEGE_RW_ATOMIC_UNCACHED_ACE -> 0x1d`, `REGULAR_UNCACHED -> 0x0d`,
  `MAIN=0x09d`, `PATCH=0x08d`). Missing uncached ACE on GR0 context buffers
  trapped FECS method `0x7d` output in the 24 MiB L2 cache away from GSP RISC-V.
* **2 MiB Huge-Leaf PTEs + Contiguous SMMUv3 `sg_table`:** When a full 2 MiB
  guest window maps contiguous 2 MiB THP guest RAM with matching attributes,
  `vgsp.ko` coalesces all 512 × 4 KiB pages into a single `dma_map_sgtable()`
  mapping and one Blackwell `PD0.big` 2 MiB leaf PTE, scaling VAS mirroring up
  to **128 GiB** (65,536 windows, 65,536-bucket O(1) ownership hash, pinned
  guest PT cache `pt_cache_ht`).
* **Blackwell Sparse PTEs:** Encoded as `PCF = 1` (`0x8ULL`).
* **Blackwell `CA6F` (`0xca6f`) Ring-Wrap Tracking:** `BlackwellBControlGPFifo`
  removed hardware `GPGet` from `USERD` (`0x00..0x8b` reads `0`); `vgsp.ko`
  tracks ring progress from hardware tail-semaphore completions so channels wrap
  cleanly past entry 4,095 (delivering a 50×–64× 3D speedup).

### 1.3 What "Aperture" Means Across Both Platforms

* **System memory (`ADDR_SYSMEM = 1`):** Guest RAM pinned via VFIO and mapped
  into the host GPU's IOMMU/SMMUv3 domain (`dma_map_page` / `dma_map_sgtable`).
* **Video memory (`ADDR_FBMEM = 2`):** On Turing TU104, dynamically migrated
  between the per-mdev host shadow (`bars[1].vaddr`) and physical host PMA
  GDDR6 in 64 KiB blocks. On Blackwell GB10 (`0FB`), absent: all allocations
  use coherent unified sysmem.

## 2. AMAPlib and the HALs

NVIDIA's driver abstracts hardware in layers:

```
driver logic (memmgr, FIFO, engines)
   │
   ├─ HAL layer: per-generation C functions that program registers and formats
   │     e.g. gmmu HAL (page-table formats, invalidations),
   │          engine HALs (CE/GR methods), host HAL (doorbells/PUT)
   │
   └─ AMAPlib: the "address mapping" library shared by RM and simulations
         (DRAM swizzling, bank/channel mapping, physical-to-aperture rules)
```

Developers study two component families to understand these layers:

* **AMAPlib**: the shared "address mapping" component used by the RM and by
  hardware simulations: DRAM swizzling, bank/channel mapping, aperture rules.
* **The HALs**: per-generation C code that programs registers and formats
  page-table entries and engine commands.

Our knowledge of them comes from reverse engineering and decompilation of
driver and firmware behaviour, plus measurement of live devices. What is
published here is our observations, numeric IDs and layouts, which is what
another engineer needs.

Why we care:

* When we **populate page tables ourselves** (server-owned ranges), we must
  produce entries the hardware and the guest both accept: AMAPlib/HAL code is
  the specification.
* When we **forward work**, page tables we write must match what real engines
  expect, including big-page encodings and invalidation semantics.

## 3. Channels, GPFIFO, USERD, doorbells

A **channel** is a hardware execution context. Its components:

| Piece | Where | Purpose |
|---|---|---|
| **GPFIFO** | GPU memory (sysmem or vidmem) | ring of entries; each points to a push buffer |
| **Push buffer** | GPU memory | the actual method stream the engine executes |
| **USERD** | vidmem (per channel) | channel control block: PUT/GET pointers, doorbell-related state |
| **Instance block** | vidmem or sysmem | the hardware context (engine state, page directory base, etc.) |
| **Runlist / TSG** | scheduled by the host | the list of channels currently eligible to run |

The submission flow (what a driver does, and what the guest therefore does):

```
write methods into a push buffer          (CPU, via a mapping)
write a GPFIFO entry pointing at the push (CPU)
update the channel's PUT pointer          (CPU → USERD or doorbell register)
   ... the scheduler eventually runs the channel; the engine fetches the push
   ... on completion the engine writes the GET pointer and/or a semaphore
```

Two details that repeatedly matter in practice:

* **The push buffer format** is a sequence of method/data pairs preceded by
  *incrementing-method headers* that encode the method offset (`address >> 2`),
  a subchannel and a count. A decoder for this format is the first tool you
  need to read a trace (our `scan_seq` module parameter found UVM's pushes by
  searching for the decoded data pattern).
* **Engine classes** are the vocabulary of pushes: `TURING_DMA_COPY_A`
  (0xc5b5) for copy engines, `TURING_CHANNEL_GPFIFO_A` (0xc46f) for channel
  objects, `GP100_UVM_SW` (0xc076) for UVM's software object, etc.

## 4. Runlist and scheduling

The GPU schedules channels through a **runlist**: a list of channel
descriptors the scheduler walks, giving each channel a time slice. A **TSG**
(Time-Slice Group) bundles channels that share a scheduling slot: this is the
mechanism for fair sharing and for interleaving contexts.

For virtualization this is a focal point:

* In an alternative implementation, the host vGPU manager owns the runlist and interleaves
  guest channels with host channels.
* In our target architecture, *we* own the schedule: guest channels must be
  mapped onto real GPU scheduling primitives with correct isolation (a guest
  must never observe or influence another guest's channels).
* The guest driver observes scheduling only indirectly: PUT/GET progress,
  semaphores, and fault timing. Faithful *semantics* (not exact timing) is the
  requirement.

## 5. GR: the graphics/compute engine

**GR** is the engine that executes shaders: both graphics pipelines and CUDA
compute kernels. It is the reason a GPU is a GPU.

What GR needs to run work:

* **A context** (the "golden context" + per-context state): register state,
  memory layout, page directory, shader code.
* **A channel** with a push buffer that issues *method* calls to GR:
  loading shader code, binding surfaces, launching grids (`QMD`s in modern
  architectures), and signaling completion.
* **Memory** containing the shader binary (SASS), kernel parameters,
  descriptors and data.
* **Interrupts/semaphores** to signal completion and errors.

For CUDA specifically:

```
cuLaunchKernel
   → CUDA driver builds a GR push (grid config, QMD, parameters)
   → submits on the process's GR channel
   → GR executes the shader on real hardware
   → completion semaphore / event; UVM handles memory effects
```

**Consequence for Open-IOV:** CUDA kernel execution is *real hardware
execution*. No emulation of GR can be correct and fast enough; the only viable
path is forwarding the guest's GR work to real hardware (see
[`06-host-module-and-hybrid-model.md`](06-host-module-and-hybrid-model.md) and
the challenges document). This is also why "CUDA works" is a much stronger
statement than "`nvidia-smi` works".

## 6. Copy engines (CE) and other engines

* **CE (copy engines)**: DMA between memory regions; also used for UVM's
  internal work (page tables, memsets, semaphores). UVM cannot even initialize
  without working CE channels, which is why our CE capability reporting was
  the first big unblock (`CE_GET_PHYSICAL_CAPS`, `CE_GET_CE_PCE_MASK`).
* **SEC2**: secure copy engine used by UVM for protected operations.
* **NVENC/NVDEC/NVJPG/OFA**: video and image engines; roadmap for graphics
  and video phases.

Engine types are enumerated by the client during init (`FIFO_GET_DEVICE_INFO_TABLE`)
and reported in engine/capability queries. A guest's channel is bound to one
engine type (e.g. `COPY0 = 0x9`, `GR = 0x1`).

**Engine inventory is a correctness surface, not just data.** The userspace
driver builds its per-engine records from the device/engine information the
kernel driver reports, and filters them against the class list; a missing or
zeroed record is not ignored - it becomes an allocation with class `0` and the
whole context setup rolls back. This was exactly the CUDA bring-up blocker
until the engine inventory was completed: the async copy engine (COPY14,
engine descriptor `0x793ceb0e`, instance 14) was absent from the emulated
engine list, while a bare-metal oracle reports it as the seventh engine
alongside GR and CE0..4; it is now included. See
[`../../userspace/cuda/docs/05-570.144-decompilation.md`](../../userspace/cuda/docs/05-570.144-decompilation.md)
section 3.7 for the record layout the driver's engine walker consumes.

## 7. Practical reading list inside this repository

| Topic | Where |
|---|---|
| Page-table formats and HAL concepts | this tree's architecture notes plus the decompiled analysis notes |
| Class/method definitions (classes, methods, notifications) | our decompilation notes and reformatted tables in `wiki/` |
| Channel allocation parameter structures | reformatted in the field guide and in the reference wiki pages |
| GMMU controls and static info | `wiki/Address-Reference.md`, `wiki/RPC-Message-Format.md` |
| Notification formats | the reference wiki pages |
| Firmware structure and dispatchers | `wiki/GSP-570.144W-Firmware-Analysis.md` |

**Rule:** tracked documentation describes components and behaviour, with our
own observations, IDs and layouts.
