# System Overview

> **The architectural map to read before diving into any subsystem.**
> Explains how `vgsp.ko` virtualizes NVIDIA GPUs across **x86_64 Turing** and
> **aarch64 Blackwell GB10** using one principle: **emulate the interface, pass
> through the work, never patch anyone.**

Status: **2026-12-08 (`master @ a224386c`)**.

![Open-IOV End-to-End Dual-Architecture System Map](../../wiki/diagrams/rendered/Open-IOV-System-Architecture.png)

---

## 1. The Core Architectural Principle

> **Emulate the interface. Pass through the work. Never patch anyone.**

A virtual GPU is a **mediated passthrough** device. The guest must see a
faithful NVIDIA GPU with a real GPU System Processor (GSP) running NVIDIA's
Resource Manager (`GSP-RM`), while the host must execute the guest's compute
and 3D command streams directly on physical silicon, because emulating shaders
or tensor operations in software is orders of magnitude too slow.

| Plane | Responsibility | Implementation in `vgsp.ko` (2026-12-08) |
|---|---|---|
| **Emulated Control Plane** | Everything the guest OS & driver observe for discovery, boot, and resource management | PCIe config space & capabilities · BAR0 register shadow · MSI-X + `eventfd`/`irqfd` · GSP boot handshakes (Turing FWSEC/Booter & Blackwell SEC2 EMEM COT v2) · Non-contiguous sysmem `cmdq`/`statq` + pinned `cmdq` header + `CONTINUATION_RECORD` (fn 71) · Emulated display/KMS (`NVA083`/`NVA080`) |
| **Translation & Coherence Layer** | Keeping guest GPU virtual addresses valid without touching guest shaders or pointers | Host demand-paged BAR1 GMMU (`bar1_mmu.c`, Turing VER2) · Per-VAS GMMU mirror (4-level 49-bit Turing VER2 & 5-level 57-bit Blackwell VER3 with 2 MiB `PD0.big` huge-leaf PTEs + ARM SMMUv3 `sg_table`) · 64 KiB coherent host PMA GDDR6 residency state machine (TU104) or 0FB coherent unified LPDDR5X (GB10) · Sparse PTE mirroring |
| **Verbatim Execution Plane (vEP)** | Zero-patch, bare-metal-speed compute and 3D execution on physical silicon | Dedicated `gsp-verbatim` polling kthread (`11–20 µs`) · Zero-`vfio_dma_rw` pinned USERD (`0.22 µs`), GPFIFO (`0.62 µs`), and PT cache (`pt_cache_ht`) · 28 GR0 + 32 CE physical hardware lanes · Shared host TSG + ContextShare · 64-deep GB10B GPFIFO pipelining · Engine-authored release semaphores + GB10B hardware non-stall IRQ wakeup |
| **Physical Backend Plane** | Exclusive ownership of host silicon via its own real GSP-RM session | Claims physical GPU with platform D0 power lock · Boots real GSP firmware (`570.144` TU104 or `580.178.04` GB10) · Enables P0 boost (`PERF_BOOST_SET_2X` / Tegra BPMP + `0x2080e0af`) · Eager GB10B golden GR0 init (ELPG intact) · Clean 11–229 ms GSP-RM suspend & host `nvidia` rebind |

---

## 2. Why Firmware-Interface Mediation Works

Since the Turing generation, NVIDIA's kernel driver (`nvidia.ko`) no longer
programs most GPU management hardware directly; it boots a signed RISC-V
microcontroller (**GSP**) inside the GPU and becomes an **RM client** talking
to **GSP-RM** over shared-memory message queues.

That architectural shift gives Open-IOV three decisive properties:

1. **Small, observable control boundary:** Instead of shadowing thousands of
   shifting hardware registers per GPU family, `vgsp.ko` mediates a compact
   shared-memory RPC protocol (`GSP_RM_ALLOC`, `GSP_RM_CONTROL`,
   `SET_PAGE_DIRECTORY`, `COPY_SERVER_PDES`, `UNLOADING_GUEST_DRIVER`).
2. **Same-VA verbatim execution:** Because GPU engines address memory through
   the **GMMU**, mirroring the guest's page tables into a disjoint host
   hardware VAS backed by physical GDDR6 or IOMMU/SMMU-mapped guest pages allows
   guest shaders, QMDs, textures, and pushbuffers to run **verbatim** with zero
   binary translation.
3. **Dual-architecture portability:** The exact same architecture bridged from
   discrete `x86_64` Turing (`TU104`, Linux `6.8`, `570.144`) to unified-memory
   `aarch64` Blackwell (`DGX Spark GB10`, Linux `7.0`, `580.196.07`) in a
   single codebase.

---

## 3. Host Module Subsystem Map (`kernel/`)

| Subsystem | Source Files | Responsibility |
|---|---|---|
| VFIO / mdev parent & PCI config | `kernel/main.c`, `kernel/mdev_compat.c`, `kernel/bar_init.c`, `kernel/ioctl.c` | mdev lifecycle (native `mdev.ko` on 6.8; in-module `mdev_compat.c` on Linux 7.0), PCIe config & capabilities, profile registration (`turing-2g/4g`, `gb10-4g..128g`) |
| BAR0/BAR3 & MSI-X | `kernel/bar_emulation.c`, `kernel/irq.c` | BAR0 shadow registers, doorbells, GB10B `CPU_INTR` W1C/W1S non-stall IRQs, `eventfd` MSI-X injection |
| Demand-paged BAR1 GMMU | `kernel/bar1_mmu.c` | Turing `VM_PFNMAP` fault handler walking guest BAR1 `PDB3`, `MMU_INVALIDATE` zap, `bar1_epoch` GDDR6 coherence, read-only `gsp-phys-bar1` mmap |
| Emulated GSP-RM control plane | `kernel/gsp_emulation.c`, `kernel/gsp_rm_emulation.c`, `kernel/gsp_display_engine.c` | Guest boot handshake (FWSEC/Booter & SEC2 COT v2), pinned `cmdq` header, `CONTINUATION_RECORD` (fn 71), RM controls/objects, `NVA083`/`NVA080` display & modeset engine |
| Verbatim execution plane | `kernel/gsp_phys_verbatim.c`, `kernel/gsp_sema_service.c` | Dedicated `gsp-verbatim` kthread, pinned USERD/GPFIFO/PT caches, 4-level/5-level VAS mirror, 2 MiB huge-leaf PTEs, 65,536-bucket ownership hash, 28 GR0 / 32 CE lanes, 64-deep pipelining, `NV902D` Z-clear guard, `CA6F` ring wrap, UVM CE bootstrap pump |
| Physical GPU backend | `kernel/gsp_phys_gpu.c`, `kernel/gsp_phys_boot.c`, `kernel/gsp_phys_booter.c`, `kernel/gsp_phys_fwsec.c`, `kernel/gsp_phys_vbios.c` | Platform D0 lock, real FWSEC/Booter & SEC2 COT v2 boot, physical GSP-RM client, P0 boost & Tegra BPMP, Host PMA GDDR6 arena, eager GB10B golden GR0, clean suspend/rebind |
| Companion host I/O | `tools/vhost-blk-uring/vhost_blk_uring.c` | Zero-coroutine multi-queue `io_uring` `vhost-user-blk` daemon (179k–351k random 4 KiB IOPS for disk-backed LLM tables) |

---

## 4. End-to-End Data Flows

1. **Control Plane (Guest RM ioctl → Reply):** Guest `nvidia.ko` writes an RPC
   element into guest sysmem `cmdq` and rings a BAR0 doorbell → `gsp_emu_N`
   reads from the pinned `cmdq` header (zero `vfio_dma_rw` when idle) → serves
   locally or forwards sequence-checked to physical GSP-RM → writes reply into
   `statq` (24-slot reply headroom) → signals `eventfd` → KVM `irqfd` → Guest
   MSI-X.
2. **Compute & 3D Data Plane (Guest Submission → Physical Execution):** Guest
   `libcuda` / `libnvidia-glcore` / `nvidia_icd` writes pushbuffers, updates
   `USERD GP_PUT`, and rings a BAR0 doorbell → `gsp-verbatim` wakes in `<2 µs`,
   reads pinned `USERD` (`0.22 µs`) and `GPFIFO` (`0.62 µs`), fast-skip syncs
   the mirrored VAS (`pt_cache_ht` / `pte_smart`), submits verbatim to a
   physical GR0 or CE hardware lane (up to 64-deep pipelined on GB10B) →
   hardware executes at P0 boost clocks and authors release semaphores →
   non-stall IRQ / MSI-X wakes the guest in `11–20 µs`.
3. **Zero-Copy Virtual Display (Turing):** Rendered frames land in guest
   `NVA080` BAR1 surface memory; a host reader `mmap()`s
   `/sys/kernel/debug/vgsp/gsp-phys-bar1` read-only, de-tiles TU104 512 B GOBs,
   and feeds Intel VA-API 1080p60 or Looking Glass KVMFR with zero
   `glReadPixels`.
4. **Multi-Node AI Inference (2× DGX Spark):** 2 MiB THP shared `tmpfs` guest
   RAM simultaneously serves `vgsp.ko` (2 MiB `PD0.big` + SMMUv3 `sg_table`),
   VFIO-assigned dual-rail ConnectX-7 RoCE (`216.85 Gb/s`), and
   `vhost-blk-uring` (`179k–351k` 4 KiB `O_DIRECT` IOPS).

---

## 5. Deep-Dive Navigation

* **Theory & VFIO internals:** [`../01-orientation/03-virtualization-fundamentals.md`](../01-orientation/03-virtualization-fundamentals.md) · [`../../wiki/Virtual-IO-Internals.md`](../../wiki/Virtual-IO-Internals.md)
* **Control plane & firmware:** [`03-gsp-and-gsp-rm.md`](03-gsp-and-gsp-rm.md) · [`07-driver-lifecycle-field-guide.md`](07-driver-lifecycle-field-guide.md)
* **Memory & MMUs:** [`05-gmmu-amap-hal-gr.md`](05-gmmu-amap-hal-gr.md) · [`04-uvm.md`](04-uvm.md) · [`14-multi-tenant-gmmu-protection.md`](14-multi-tenant-gmmu-protection.md)
* **Execution, scheduling & backend:** [`06-host-module-and-hybrid-model.md`](06-host-module-and-hybrid-model.md) · [`08-physical-gpu-integration.md`](08-physical-gpu-integration.md) · [`10-interaction-and-scheduling.md`](10-interaction-and-scheduling.md) · [`13-vexecution-plane.md`](13-vexecution-plane.md)
* **Multi-node P2PDMA, RoCE & virtual storage:** [`15-p2pdma-and-roce-rdma.md`](15-p2pdma-and-roce-rdma.md) · [`16-vhost-blk-uring-storage.md`](16-vhost-blk-uring-storage.md)
