# P2PDMA and RoCE RDMA

> **Scope.** How Open-IOV achieves **100% bare-metal RoCE v2 RDMA and multi-node
> tensor-parallel LLM collectives** inside KVM guests, uniting `vgsp.ko` with
> dual-rail VFIO ConnectX-7 HCAs over shared 2 MiB THP guest RAM, and clearly
> separating live unified-memory (`0FB`) RDMA from our discrete-VRAM PCI P2PDMA
> / `dma-buf` roadmap.
> Canonical source:
> [`../docs/03-architecture/15-p2pdma-and-roce-rdma.md`](../docs/03-architecture/15-p2pdma-and-roce-rdma.md).
> For the companion high-IOPS virtual storage daemon (`tools/vhost-blk-uring`),
> see [`Vhost-Blk-Uring-Storage.md`](Vhost-Blk-Uring-Storage.md).

Status: **2026-12-08 (`master @ a224386c`)**.

![Open-IOV P2PDMA and Multi-Node RoCE RDMA Architecture: 2x DGX Spark GB10, TP=2](diagrams/rendered/Open-IOV-P2PDMA-and-RoCE-RDMA.png)

---

## 1. Interface Stability & Standards Boundary

| Interface | Stability Guarantee | Source / Observed Build |
|---|---|---|
| [Linux PCI P2PDMA](https://docs.kernel.org/driver-api/pci/p2pdma.html) & [DMA-BUF](https://docs.kernel.org/driver-api/dma-buf.html) | **Standard Linux kernel API** | Upstream Linux `6.8`–`7.0` (`CONFIG_PCI_P2PDMA=y`, `CONFIG_DMABUF_MOVE_NOTIFY=y`) |
| [Linux VFIO](https://docs.kernel.org/driver-api/vfio.html) & SR-IOV (`vfio-pci`) | **Standard Linux kernel API** | ConnectX-7 passthrough & SR-IOV (`totalvfs=8`) |
| [Linux Transparent Huge Pages](https://docs.kernel.org/admin-guide/mm/transhuge.html) | **Standard Linux MM interface** | `shmem_enabled=always`, `tmpfs huge=always` (`align=2M`, `prealloc=on`) |
| RDMA Verbs (`ibv_reg_mr`, `ibv_reg_dmabuf_mr`) & [NVIDIA GPUDirect RDMA](https://docs.nvidia.com/cuda/gpudirect-rdma/) | **Standardized / vendor-documented** | RDMA-Core + `NCCL 2.30.7` + `B12X_ROCENANTE` |
| Blackwell GB10B 2 MiB `PD0.big` PTE, 64-slot `VA_PB_TAIL`, `0x2080e0af` GPC lock | **Observed, not vendor-guaranteed** | Observed on DGX Spark GB10 / NVIDIA `580.178.04` & `580.196.07` (2026-12) |

---

## 2. Unified-Memory (`0FB`) Coherent RDMA (Live at 100.0% Bare Metal)

Running distributed tensor-parallel inference (`DeepSeek-V4.1-Flash-1017`,
`TP=2` across two NVIDIA DGX Spark nodes) requires the virtual GPU and RDMA
NICs inside each KVM guest to operate over the exact same physical memory with
**zero redundant copies**:

1. **2 MiB THP Shared `tmpfs` Guest RAM (`117 GiB` / `116 GiB`, `align=2M`,
   `prealloc=on`):** Preserves 2 MiB physical contiguity end-to-end across both
   the GPU's SMMUv3 / Blackwell 5-level GMMU (`PD0.big` 2 MiB huge-leaf PTEs)
   and the VFIO ConnectX-7 HCAs.
2. **Dual-Rail VFIO ConnectX-7 QSFP HCAs (`0000:01:00.1` `rocep1s0f1` &
   `0002:01:00.1` `roceP2p1s0f1`):** Passed directly into each guest (or via
   SR-IOV VFs; hardware supports `totalvfs=8`) alongside `vgsp.ko`'s
   `nvidia-vgpu-gb10-128g` mdev, giving hardware-direct RoCE v2 WQEs and
   doorbells with zero hypervisor data-path exits.
3. **Coherent Unified Memory Registration:** Because GB10 is a coherent `0FB`
   unified-memory SoC, **`B12X_ROCENANTE`** (`cudaHostGetDevicePointer` +
   `ibv_reg_mr`) and **`NCCL 2.30.7`** register shared guest RAM directly with
   the ConnectX-7 HCA while `vgsp.ko` maps those exact 2 MiB pages into the
   GPU VAS.

### Measured Multi-Node RDMA & Collective Performance (`master @ a224386c`)

| Metric (2× DGX Spark GB10, 0 GPU/MMU faults) | Measured in `vGSP` VMs | Bare Metal / Reference |
|---|---|---|
| Dual-rail ConnectX-7 RoCE (`ib_write_bw -x 3`) | **`216.85 Gb/s`** aggregate | **`216.85 Gb/s`** (**100.0%**) |
| `NCCL 2.30.7` 8 MB AllReduce | **`17.92 GB/s`** | Hardware line rate |
| 2-VM `B12X_ROCENANTE` eager collectives (`8 KB` / `143 KB` / `1 MB`) | **`172.5` / `170.0` / `164.5 µs`** | **12.5×** faster than pre-pin (`2,156.7 µs`) |
| 2-VM `B12X_ROCENANTE` `CUDAGraph(80x)` | **`1.55 ms`** for all 80 TP=2 ops (`19.4` / `35.0` / `100.0 µs/op`) | Sub-20 µs/op small collectives |

---

## 3. Honest Current State of Guest `dma-buf` & Discrete-VRAM PCI P2PDMA

* **Current limitation:** Inside the guest today,
  **`CU_DEVICE_ATTRIBUTE_DMA_BUF_SUPPORTED` reports `0`**. Neither
  `B12X_ROCENANTE` nor `NCCL 2.30.7` on unified memory requires `dma-buf`,
  which is why 2× DGX Spark RoCE already achieves 100.0% bare-metal bandwidth.
* **Host readiness:** Host Linux kernels already enable `CONFIG_PCI_P2PDMA=y`
  and `CONFIG_DMABUF_MOVE_NOTIFY=y`, and `vgsp.ko` advertises
  `TU104_CE_CAPS0_P2P`, `NV50_P2P` (`0x503b`), and `NV50_THIRD_PARTY_P2P`
  (`0x503c`) at the RM class level.
* **Discrete-VRAM GPUDirect RDMA roadmap (`ibv_reg_dmabuf_mr`):** Supporting
  zero-copy NIC-to-GDDR6/HBM transfers on discrete PCIe GPUs requires wiring
  guest `dma-buf` export (`cuMemGetHandleForAddressRange`) to host Linux PCI
  P2PDMA (`pci_p2pdma_*`) and IOMMUFD peer BAR mappings with strict per-VM
  IOMMU containment so each guest NIC can only reach physical VRAM slices
  owned by its own mdev.

---

## 4. End-to-End Composition With `vhost-blk-uring` Storage

When running disk-backed 100+ GiB models such as `DeepSeek-V4.1-Flash-1017`,
`vgsp.ko`, VFIO ConnectX-7 RoCE, and [`vhost-blk-uring`](Vhost-Blk-Uring-Storage.md)
all operate over the same 2 MiB THP shared guest RAM backing file:

![Combined Multi-Node AI Inference Datapath: 2x DGX Spark with vGSP, ConnectX-7 RoCE and vhost-blk-uring](diagrams/rendered/Open-IOV-P2PDMA-RoCE-and-Storage-Datapath.png)

---

## 5. Related Pages

* [`Vhost-Blk-Uring-Storage.md`](Vhost-Blk-Uring-Storage.md): zero-coroutine multi-queue `io_uring` `vhost-user-blk` storage daemon & `a224386c` kernel scheduling optimizations.
* [`Performance.md`](Performance.md): full Turing + Blackwell benchmark tables.
* [`Execution-Plane.md`](Execution-Plane.md): pinned USERD/GPFIFO hot paths & 64-deep pipelining.
* [`GMMU-Multi-Tenant-Protection.md`](GMMU-Multi-Tenant-Protection.md): hardware isolation across co-resident tenants.
* [`../docs/03-architecture/15-p2pdma-and-roce-rdma.md`](../docs/03-architecture/15-p2pdma-and-roce-rdma.md): full architectural specification.
