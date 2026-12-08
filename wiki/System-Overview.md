# System Overview

> **Start here for the architecture.** One cohesive page explaining how
> Open-IOV (`vgsp.ko`) runs **stock, unmodified NVIDIA drivers inside VMs**
> across both **x86_64 Turing (`570.144`)** and **aarch64 Blackwell DGX Spark
> GB10 (`580.196.07`)** at near-bare-metal speed. Canonical sources:
> [`../docs/03-architecture/01-system-overview.md`](../docs/03-architecture/01-system-overview.md),
> [`../docs/03-architecture/09-full-system-picture.md`](../docs/03-architecture/09-full-system-picture.md),
> and [`../docs/03-architecture/10-interaction-and-scheduling.md`](../docs/03-architecture/10-interaction-and-scheduling.md).

Status: **2026-12-08 (`master @ a224386c`)**.

![Open-IOV End-to-End Dual-Architecture System Map](diagrams/rendered/Open-IOV-System-Architecture.png)

---

## 1. The Core Principle

**Emulate the interface. Pass through the work. Never patch anyone.**

A virtual GPU is a **mediated passthrough** device. The guest runs completely
stock NVIDIA software (`nvidia.ko`, `nvidia-uvm.ko`, `nvidia-modeset.ko`,
`libcuda.so`, `libGLX_nvidia`, `nvidia_icd`) and believes it owns a real GPU
System Processor (GSP). The host runs a single standalone kernel module
(**`vgsp.ko`**) that splits responsibility cleanly across two planes:

| Plane | What It Owns | State (2026-12-08) |
|---|---|---|
| **Emulated Control Plane** | Virtual PCIe config space, BAR0/1/3 shadows, MSI-X (`eventfd`/`irqfd`), GSP boot handshakes (Turing FWSEC/Booter & Blackwell SEC2 COT v2), non-contiguous sysmem `cmdq`/`statq` + `CONTINUATION_RECORD` (fn 71), emulated display/KMS (`NVA083`/`NVA080`) | `[live]` on x86_64 Linux 6.8 & aarch64 Linux 7.0 |
| **Translation & Coherence Layer** | Host demand-paged BAR1 GMMU (`bar1_mmu.c`, Turing), per-VAS GMMU mirrors (4-level 49-bit Turing VER2 & 5-level 57-bit Blackwell VER3 with 2 MiB `PD0.big` huge-leaf PTEs + ARM SMMUv3 `sg_table`), 64 KiB coherent Host PMA **GDDR6** residency (TU104) or **0FB unified LPDDR5X** (GB10), sparse PTEs | `[live]` up to 8 GiB (TU104) / 128 GiB (GB10) |
| **Verbatim Execution Plane (vEP)** | Dedicated `gsp-verbatim` polling kthread (`11–20 µs`), zero-`vfio_dma_rw` pinned USERD/GPFIFO/PT caches, **28 GR0 + 32 CE** physical hardware lanes, shared host TSG + ContextShare, **64-deep GPFIFO pipelining** (GB10B), `NV902D` Z-clear guard, `CA6F` ring-wrap tracking, hardware non-stall IRQ wakeup | `[live]` bare-metal parity across CUDA, PyTorch, vLLM, OpenGL 4.6, Vulkan 1.4, DXVK |
| **Physical Backend Plane** | Exclusive physical GPU claim (with platform D0 power lock), real GSP-RM session, P0 boost (`PERF_BOOST_SET_2X` / Tegra BPMP + `0x2080e0af`), eager GB10B golden GR0 init (ELPG intact), clean `11–229 ms` suspend & host `nvidia` rebind | `[live]` zero reboot on clean cycles |

---

## 2. Why Firmware-Interface Mediation Makes This Practical

Since Turing, NVIDIA's driver no longer programs most GPU management silicon
directly: it boots an embedded RISC-V processor (**GSP**) and talks to
**GSP-RM** over shared-memory queues using a compact RPC protocol. That design
gives Open-IOV three structural advantages:

1. **Small control surface:** Emulating the firmware RPC contract is orders of
   magnitude cleaner and more durable across generations than shadowing
   thousands of shifting silicon registers ([`GSP-and-GSP-RM.md`](GSP-and-GSP-RM.md)).
2. **Same-VA verbatim execution:** Mirroring guest GMMU page tables into
   disjoint host hardware VASes backed by physical GDDR6 or IOMMU/SMMU-mapped
   2 MiB guest RAM lets guest shaders, QMDs, textures, and pushbuffers execute
   **verbatim** on real silicon without rewriting pointers or patching binaries
   ([`Introduction-to-GMMU.md`](Introduction-to-GMMU.md),
   [`Execution-Plane.md`](Execution-Plane.md)).
3. **Hypervisor neutrality:** `vgsp.ko` attaches through standard Linux
   [VFIO](https://docs.kernel.org/driver-api/vfio.html) /
   [VFIO-mdev](https://docs.kernel.org/driver-api/vfio-mediated-device.html)
   today (with in-module `kernel/mdev_compat.c` for Linux 7.0), keeping the
   emulation core independent of QEMU/KVM so Xen, Qubes Air, and OpenXT
   transports can attach without forks ([`Virtual-IO-Internals.md`](Virtual-IO-Internals.md)).

---

## 3. End-to-End Runtime Flows

* **Control Plane (Guest RM ioctl → Reply):** Guest `nvidia.ko` writes an RPC
  into guest sysmem `cmdq` and rings a BAR0 doorbell → `gsp_emu_N` reads from
  the pinned `cmdq` header (zero `vfio_dma_rw` idle) → serves locally or
  forwards sequence-checked to physical GSP-RM → writes reply into `statq`
  (24-slot reply headroom) → `eventfd` → KVM `irqfd` → Guest MSI-X.
* **Data Plane (CUDA / OpenGL / Vulkan / DXVK):** Guest writes pushbuffer +
  GPFIFO entry + `USERD GP_PUT` and rings BAR0 doorbell → `gsp-verbatim` wakes
  in `<2 µs`, reads pinned `USERD` (`0.22 µs`) and `GPFIFO` (`0.62 µs`),
  fast-skip syncs the mirrored VAS (`pt_cache_ht` / `pte_smart`), submits
  verbatim to a physical GR0/CE lane (up to 64-deep on GB10B) → hardware
  executes at P0 boost clocks and writes completion semaphores → hardware
  non-stall IRQ / MSI-X wakes the guest in `11–20 µs`.
* **Zero-Copy Display & Multi-Node I/O:** Rendered Turing frames are captured
  zero-copy via read-only `mmap()` of `/sys/kernel/debug/vgsp/gsp-phys-bar1`
  (or Looking Glass KVMFR). Multi-node DGX Spark VMs pair 2 MiB THP shared RAM
  with VFIO ConnectX-7 RoCE (`216.85 Gb/s`) and `tools/vhost-blk-uring`
  (`179k–351k` 4 KiB IOPS) for 96%–103% bare-metal prefill and 113%–144% decode
  ([`P2PDMA-and-RoCE-RDMA.md`](P2PDMA-and-RoCE-RDMA.md),
  [`Vhost-Blk-Uring-Storage.md`](Vhost-Blk-Uring-Storage.md)).

---

## 4. What Runs Today & Honest Remaining Work

* **Verified live (`master @ a224386c`, zero faults, pure `-vga none`):**
  * **Turing TU104 (`570.144`):** `300.6 GB/s` GDDR6 D2D, `21.79 TFLOPS` FP16,
    `104 / 439 tok/s` vLLM CUDA Graphs, `15/15` CUDA 12.8 PASS, `~244 FPS` DOOM
    OpenGL, `~89 FPS` DOOM Vulkan, `93–114 FPS` Half-Life 2 DXVK-Native,
    1080p60 zero-copy virtual display.
  * **Blackwell GB10 (`580.196.07`, Linux 7.0 `aarch64`):** `glmark2` 1,556
    (3,139 FPS peak), `vkmark` 1,204 (1,276 FPS peak), Geometry & Mesh Shaders,
    `64.65–67.28 TFLOPS` FP8 (101% BM), simultaneous triple coexistence, 2-node
    `DeepSeek-V4.1-Flash` `TP=2` bare-metal parity.
* **Open frontiers:** Adversarial security hardening & fuzzing before untrusted
  multi-tenant production, strict concurrent VRAM quotas & fair-share GPU
  scheduling, discrete-VRAM `dma-buf` / PCI P2PDMA export, Windows WDDM /
  DirectX guests, and Xen / Qubes Air transports.

---

## 5. Progressive-Disclosure Next Steps

* **New to virtualization theory?** [`Virtualization-Fundamentals.md`](Virtualization-Fundamentals.md) → [`Virtual-IO-Internals.md`](Virtual-IO-Internals.md)
* **Control plane & firmware:** [`GSP-and-GSP-RM.md`](GSP-and-GSP-RM.md) · [`Driver-Lifecycle-Field-Guide.md`](Driver-Lifecycle-Field-Guide.md)
* **Host kernel internals & concurrency:** [`Host-Module.md`](Host-Module.md) · [`Physical-GPU-Backend.md`](Physical-GPU-Backend.md)
* **Execution, MMUs & graphics:** [`Execution-Plane.md`](Execution-Plane.md) · [`Introduction-to-GMMU.md`](Introduction-to-GMMU.md) · [`Graphics-Execution.md`](Graphics-Execution.md) · [`Virtual-Display.md`](Virtual-Display.md)
* **Multi-node AI & storage:** [`P2PDMA-and-RoCE-RDMA.md`](P2PDMA-and-RoCE-RDMA.md) · [`Vhost-Blk-Uring-Storage.md`](Vhost-Blk-Uring-Storage.md) · [`Performance.md`](Performance.md)
* **Security & isolation:** [`GMMU-Multi-Tenant-Protection.md`](GMMU-Multi-Tenant-Protection.md) · [`High-Assurance-Platform-AI-and-Collaboration.md`](High-Assurance-Platform-AI-and-Collaboration.md)
