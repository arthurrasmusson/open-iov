# P2PDMA, DMA-BUF, and RoCE RDMA

> **Scope.** How Open-IOV scales GPU virtualization to **multi-node, bare-metal-parity
> distributed AI inference and HPC collectives** inside KVM guests: covering
> unified-memory (`0FB`) zero-copy RoCE v2 RDMA with VFIO-assigned ConnectX-7
> NICs alongside `vgsp.ko`, how 2 MiB THP shared guest RAM preserves physical
> contiguity across Blackwell GMMU and ARM SMMUv3, and the exact current
> boundary and roadmap for discrete-VRAM PCIe Peer-to-Peer DMA (`P2PDMA`) and
> guest `dma-buf`.
>
> For the companion high-IOPS virtual NVMe storage subsystem that eliminated
> disk-backed prefill bottlenecks (`tools/vhost-blk-uring`, commit `a224386c`),
> see [`16-vhost-blk-uring-storage.md`](16-vhost-blk-uring-storage.md).

Status: **2026-12-08 (`master @ a224386ce0ae72a16937f1de2385badd60d6281e`)**.

![Open-IOV P2PDMA and Multi-Node RoCE RDMA Architecture: 2x DGX Spark GB10, TP=2](../../wiki/diagrams/rendered/Open-IOV-P2PDMA-and-RoCE-RDMA.png)

---

## 1. Interface Stability & Standards Boundary

Multi-node GPU + RDMA virtualization combines standardized Linux, VFIO, and
InfiniBand/RoCE interfaces with dated, observed GPU hardware behavior:

| Surface | Stability Class | Reference / Observed Version |
|---|---|---|
| Linux PCI P2PDMA (`CONFIG_PCI_P2PDMA`) | **Standard Linux kernel API** | [Linux PCI P2PDMA docs](https://docs.kernel.org/driver-api/pci/p2pdma.html) |
| Linux `dma-buf` & `move_notify` (`CONFIG_DMABUF_MOVE_NOTIFY`) | **Standard Linux kernel API** | [Linux DMA-BUF docs](https://docs.kernel.org/driver-api/dma-buf.html) |
| Linux VFIO PCIe Passthrough & SR-IOV (`vfio-pci`, `sriov_numvfs`) | **Standard Linux kernel API** | [Linux VFIO docs](https://docs.kernel.org/driver-api/vfio.html) |
| RDMA Verbs (`ibv_reg_mr`, `ibv_reg_dmabuf_mr`) & RoCE v2 | **Standardized userspace/wire API** | RDMA-Core / [NVIDIA GPUDirect RDMA](https://docs.nvidia.com/cuda/gpudirect-rdma/) |
| Linux Transparent Huge Pages (`shmem_enabled=always`, `tmpfs huge=always`) | **Standard Linux MM interface** | [Linux THP docs](https://docs.kernel.org/admin-guide/mm/transhuge.html) |
| Blackwell GB10B 2 MiB `PD0.big` PTE, 64-slot `VA_PB_TAIL`, `0x2080e0af` GPC lock | **Observed, not vendor-guaranteed** | Observed on DGX Spark GB10 / NVIDIA `580.178.04` & `580.196.07` (2026-12) |

---

## 2. How Multi-Node GPU + RoCE RDMA Works Inside an Open-IOV Guest

Distributed tensor-parallel LLM serving (`DeepSeek-V4.1-Flash-1017`, `TP=2`
across two NVIDIA DGX Spark nodes) requires GPU compute and RDMA networking
inside each KVM guest to operate coherently over the same physical memory with
zero redundant copies:

1. **The Mediated Virtual GPU (`vgsp.ko` mdev - `nvidia-vgpu-gb10-128g`):**
   Exposes Blackwell GB10 (`SM 12.1`, `0FB` coherent unified memory) to the
   stock unmodified guest NVIDIA driver (`580.196.07`) with a 128 GiB VAS
   mirror (65,536 windows, lazy 4 KiB PTs, 2 MiB `PD0.big` huge-leaf PTEs,
   and contiguous ARM SMMUv3 `sg_table` mappings).
2. **Dual Physical ConnectX-7 QSFP HCAs (`0000:01:00.1` `rocep1s0f1` &
   `0002:01:00.1` `roceP2p1s0f1`):** Assigned directly to the KVM guest via
   standard VFIO PCIe passthrough, or via SR-IOV Virtual Functions on
   multi-VM hosts (ConnectX-7 hardware exposes `totalvfs=8`), giving the
   guest hardware-direct RoCE v2 RDMA WQEs and doorbells with **zero
   hypervisor data-path exits**.
3. **2 MiB THP-Backed Shared Guest RAM (`tmpfs`, `align=2M`, `prealloc=on`):**
   Backing guest RAM (`117 GiB` on `spark-0`, `116 GiB` on `spark-1`) with
   contiguous 2 MiB hugepages preserves 2 MiB physical contiguity end-to-end
   across all DMA engines:
   * `vgsp.ko` collapses 512 × 4 KiB guest pages into **one** ARM SMMUv3
     `sg_table` segment and **one** Blackwell `PD0.big` 2 MiB huge-leaf PTE
     (`gsp_phys_verb_gb10b_huge=1`, preserving guest `SYS_MEM_NON_COHERENT` /
     `SYS_MEM_COHERENT` + `PCF` attributes via `gsp_phys_verb_gb10b_pte_mode=1`).
   * The VFIO-assigned ConnectX-7 HCA maps the exact same guest physical pages
     into its host SMMUv3 domain for zero-copy RDMA writes and reads.
   * When paired with [`vhost-blk-uring`](16-vhost-blk-uring-storage.md),
     NVMe `O_DIRECT` DMA also targets the same shared `tmpfs` backing file with
     zero bounce copies.

---

## 3. Unified-Memory (`0FB`) RDMA vs. Discrete-VRAM PCI P2PDMA & `dma-buf`

Understanding the exact distinction between **unified-memory (`0FB`) RDMA**
and **discrete-VRAM PCI P2PDMA / `dma-buf`** is essential for infrastructure
engineers evaluating Open-IOV:

### 3.1 Live Today at 100.0% Bare Metal: Unified-Memory (`0FB`) Coherent RDMA

On NVIDIA DGX Spark GB10 (`0FB`), GPU-accessible memory and CPU/NIC-accessible
memory live in the same hardware-coherent LPDDR5X fabric:

* **`B12X_ROCENANTE`** (using `cudaHostGetDevicePointer` + `ibv_reg_mr`) and
  **`NCCL 2.30.7`** register shared guest RAM directly with the VFIO-assigned
  ConnectX-7 HCAs while `vgsp.ko` maps those exact 2 MiB physical pages into
  the GPU's 5-level Blackwell GMMU v3.
* Because neither the GPU nor the NIC ever bounces through host shadow buffers,
  both RoCE bandwidth and collective throughput match physical hardware.
* Pinned USERD (`0.22 µs`) and pinned GPFIFO (`0.62 µs`) hot paths in
  `vgsp.ko` eliminated the submission-latency overhead that previously inflated
  small eager RDMA collectives, cutting 2-VM `B12X_ROCENANTE` eager latency by
  **12.5×**, while **64-deep GPFIFO pipelining** and idle-spin elimination
  (`a224386c`) keep shared-TDP SoC clocks clean during concurrent GPU + RDMA
  execution.

### 3.2 Honest Current Limitation & Roadmap: Discrete-VRAM PCI P2PDMA & Guest `dma-buf`

On discrete PCIe GPUs with dedicated onboard VRAM (GDDR6 / HBM, such as Turing
TU104 or PCIe Ampere/Hopper/Blackwell cards), GPUDirect RDMA between a NIC and
GPU VRAM follows a different kernel path:

* **Current state:**
  * Host Linux kernels on DGX Spark ship with `CONFIG_PCI_P2PDMA=y` and
    `CONFIG_DMABUF_MOVE_NOTIFY=y`.
  * `vgsp.ko` advertises `TU104_CE_CAPS0_P2P`, `NV50_P2P` (`0x503b`), and
    `NV50_THIRD_PARTY_P2P` (`0x503c`) at the RM class level.
  * Inside the guest today, however, **`CU_DEVICE_ATTRIBUTE_DMA_BUF_SUPPORTED`
    reports `0`**. Neither `B12X_ROCENANTE` nor `NCCL 2.30.7` on unified
    memory requires `dma-buf`, which is why 2× DGX Spark RoCE already runs at
    100.0% bare-metal line rate.
* **Roadmap for discrete-VRAM GPUDirect RDMA (`ibv_reg_dmabuf_mr` / PCI P2PDMA):**
  1. Expose guest `dma-buf` export (`cuMemGetHandleForAddressRange`) for
     mdev-owned VRAM allocations.
  2. Back exported handles on the host with Linux PCI P2PDMA (`pci_p2pdma_*`)
     and IOMMUFD peer BAR mappings (`VFIO_IOMMU_MAP_DMA` / `IOMMUFD_CMD_IOAS_MAP`)
     between the mdev's physical GPU BAR1 slice and the VM's VFIO NIC.
  3. Enforce strict per-VM IOMMU containment so a guest-assigned NIC can DMA
     *only* into physical VRAM ranges owned by that exact VM's mdev (matching
     the tenant boundary enforced by `vgsp.ko`'s GMMU isolation in
     [`14-multi-tenant-gmmu-protection.md`](14-multi-tenant-gmmu-protection.md)).

---

## 4. Measured Multi-Node RDMA & Collective Results (2026-12-08, `master @ a224386c`)

| Benchmark (2× DGX Spark GB10, `nvidia 580.196.07` guest / `580.178.04` host) | Bare Metal | `vGSP` VMs (`master @ a224386c`) | `vGSP` / Bare Metal |
|---|---|---|---|
| Dual-rail ConnectX-7 RoCE (`ib_write_bw -x 3`, aggregate) | `216.85 Gb/s` | **`216.85 Gb/s`** | **100.0%** |
| `NCCL 2.30.7` 8 MB AllReduce (2-VM over dual ConnectX-7) | - | **`17.92 GB/s`** | Hardware line rate |
| 2-VM `B12X_ROCENANTE` eager collectives (`8 KB` / `143 KB` / `1 MB`) | - | **`172.5` / `170.0` / `164.5 µs`** (12.5× faster than pre-pin `2,156.7 µs`) | 0 faults |
| 2-VM `B12X_ROCENANTE` `CUDAGraph(80x)` (80 TP=2 decode collectives) | - | **`1.55 ms` total** (`19.4` / `35.0` / `100.0 µs/op`) | Sub-20 µs/op small collectives |
| End-to-end 2× DGX Spark `DeepSeek-V4.1-Flash-1017` (`TP=2`) Prefill `8k` / `32k` | `624–728` / `688 tok/s` | **`596–737`** / **`674–706 tok/s`** | **96%–103%** (with [`vhost-blk-uring`](16-vhost-blk-uring-storage.md)) |
| End-to-end 2× DGX Spark `DeepSeek-V4.1-Flash-1017` (`TP=2`) `C=1` Code / Prose Decode | `9.55` / `8.15 tok/s` | **`12.77`** / **`11.73 tok/s`** | **134%–144%** |

---

## 5. End-to-End Composition With Virtual Storage

In real 100+ GiB LLM deployments, RDMA collectives and high-IOPS NVMe reads
share the exact same 2 MiB THP guest RAM file. The combined system view below
shows how `vgsp.ko`, VFIO ConnectX-7 RoCE, and `tools/vhost-blk-uring` compose
on a 2× DGX Spark node pair:

![Combined Multi-Node AI Inference Datapath: vGSP, Dual ConnectX-7 RoCE, and vhost-blk-uring](../../wiki/diagrams/rendered/Open-IOV-P2PDMA-RoCE-and-Storage-Datapath.png)

---

## 6. Related Documentation

* [`16-vhost-blk-uring-storage.md`](16-vhost-blk-uring-storage.md): Zero-coroutine multi-queue `io_uring` `vhost-user-blk` storage daemon (`tools/vhost-blk-uring`, commit `a224386c`) and companion `vgsp.ko` scheduling fixes.
* [`13-vexecution-plane.md`](13-vexecution-plane.md): Verbatim execution plane, pinned USERD/GPFIFO/PT caches, and 64-deep pipelining.
* [`05-gmmu-amap-hal-gr.md`](05-gmmu-amap-hal-gr.md): Blackwell 5-level GMMU v3 and 2 MiB `PD0.big` huge-leaf PTEs.
* [`14-multi-tenant-gmmu-protection.md`](14-multi-tenant-gmmu-protection.md): Hardware isolation model across co-resident tenants.
