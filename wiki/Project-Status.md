# Project Status

> **The honest, dated state of Open-IOV (`vgsp.ko`).** Every working claim
> below maps to reproducible evidence on `master @ a224386c`, and every open
> limitation is stated plainly. Canonical sources:
> [`../STATE-CURRENT.md`](../STATE-CURRENT.md),
> [`../docs/README.md`](../docs/README.md), and
> [`../docs/04-implementation/01-known-knowns-and-unknowns.md`](../docs/04-implementation/01-known-knowns-and-unknowns.md).

Status: **2026-12-08 (`master @ a224386ce0ae72a16937f1de2385badd60d6281e`)**,
mirrored identically on [GitHub](https://github.com/arthurrasmusson/open-iov)
and [git.vgpu.io](https://git.vgpu.io/open-iov.git/). Tags: `[live]` verified
with stock unmodified guest drivers; `[wip]` active engineering; `[target]`
next milestone; `[planned]` roadmap.

---

## 1. Milestone Ladder (2026-12-08)

| Area | State | Verified Evidence (`master @ a224386c`) |
|---|---|---|
| **Emulated vGPU Device (PCIe, BARs, MSI-X, VFIO `mdev`)** | `[live]` | Native `mdev.ko` on Linux `6.8` (`x86_64`) and self-contained `kernel/mdev_compat.c` on Linux `7.0` (`aarch64`, Secure Boot MOK-signed) |
| **Dual-Mode GSP Boot & GSP-RM Control Plane** | `[live]` | Turing FWSEC/Booter (`570.144`) + Blackwell SEC2 EMEM COT v2 (`580.178.04`/`580.196.07`), pinned `cmdq` header, `CONTINUATION_RECORD` (fn 71), 24-slot reply headroom, clean `11–229 ms` host rebind |
| **Memory Translation & Physical VRAM** | `[live]` | Turing: host demand-paged BAR1 GMMU (`bar1_mmu.c`) + coherent Host PMA **GDDR6** (`300.6 GB/s` D2D). Blackwell GB10: 5-level 57-bit **GMMU v3** + 2 MiB `PD0.big` huge-leaf PTEs + ARM SMMUv3 `sg_table` up to **128 GiB** |
| **CUDA Compute & AI Frameworks (Turing `TU104`, `x86_64`)** | `[live]` | Stock `570.144` / CUDA `12.8`: **15/15 PASS** compute battery (`bad=0`), PyTorch **21.79 TFLOPS** FP16 (FP32 `max_abs_err=3.815e-05`), vLLM `Qwen2.5-0.5B` CUDA Graphs **104.0 / 439.0 tok/s** (B=1/B=4), 0 faults |
| **OpenGL 4.6, Vulkan 1.4 & DXVK (Turing `TU104`, `x86_64`)** | `[live]` | Pure `-vga none`, `1920×1080`: DOOM OpenGL **~244 FPS**, DOOM Vulkan **~89 FPS**, Half-Life 2 DXVK-Native **93–114 FPS**, zero-copy `1080p60` BAR1 virtual display (`0/17,323` black frames), same-boot 3D + CUDA coexistence |
| **Blackwell GB10 / DGX Spark (`aarch64`, Linux `7.0`)** | `[live]` | Stock `580.196.07` / CUDA `13.0`, P0 `2418 MHz`: OpenGL `glmark2` **1,556** (3,139 FPS peak), Vulkan `vkmark` **1,204** (1,276 FPS peak), Geometry & Mesh Shaders, PyTorch SM 12.1 FP8 **64.65–67.28 TFLOPS** (101% BM), simultaneous triple coexistence (`0` faults), `11 ms` clean host rebind |
| **Multi-Node 2× DGX Spark `DeepSeek-V4.1-Flash` (`TP=2`)** | `[live]` | Dual-rail VFIO ConnectX-7 RoCE (**`216.85 Gb/s`** = 100% BM) + **`tools/vhost-blk-uring`** (`179k–351k` 4 KiB IOPS) + 64-deep GB10B pipelining: 8k/32k prefill **96%–103%** BM (`596–737` / `674–706 tok/s`, peak `772.8`), C=1/C=2 decode **113%–144%** BM (`12.77` / `11.73` / `18.54 tok/s`), `smoke.py` **3/3 PASS**, `0` GPU/MMU faults |
| **Community RTX 3090 Support (`GA102`)** | `[live]` (fork) | Community Rust fork by Luke Hubbard ([`luke/open-iov-3090-rs`](https://github.com/luke/open-iov-3090-rs)), see [`Projects.md`](Projects.md) |
| **Host Automated Regression Suite** | `[live]` | `make test-fast` **32 / 32 PASSED** (x86_64 Linux 6.8 + aarch64 Linux 7.0 clean builds) |
| **Security Hardening & Formal Audit** | `[wip]` | Required before untrusted multi-tenant production: adversarial RPC/pushbuffer/GMMU fuzzing, strict channel-reset fault containment, independent security audit |
| **Multi-Tenant VRAM Quotas & Fair-Share Scheduling** | `[wip]` | Multi-mdev coexistence works; hard concurrent VRAM quotas, fair-share cross-VM scheduling, and multi-VM 3D (M-GL5) are active work |
| **Discrete-VRAM `dma-buf` / PCI P2PDMA Export** | `[wip]` | Unified-memory RoCE (`B12X_ROCENANTE` / `NCCL 2.30.7`) runs at 100% BM; guest `CU_DEVICE_ATTRIBUTE_DMA_BUF_SUPPORTED` is currently `0` |
| **Windows Guests (WDDM / DirectX 11/12)** | `[target]` | Next major OS bring-up target ([`DirectX.md`](DirectX.md)) |
| **Xen / Qubes OS Air / OpenXT (Argo) Transports** | `[planned]` | Emulation core is transport-independent; KVM/VFIO is reference today |
| **NVENC / NVDEC Video & Live Migration** | `[planned]` | Hardware video engines and live VM migration protocol ([`Migration-Protocol.md`](Migration-Protocol.md)) |

---

## 2. How to Verify It Yourself

* **Build & rootless verification (2 minutes):** `git clone https://github.com/arthurrasmusson/open-iov.git && cd open-iov && make kernel userspace && make test-fast` (32/32 PASS).
* **Full supervised VM walkthrough:** [`Install-and-First-Run.md`](Install-and-First-Run.md) (covers both Turing `x86_64` and DGX Spark GB10 `aarch64`).
* **Uncut 1080p60 showcase captures (SHA-256 verified):**
  * Turing TU104 (CUDA + PyTorch + vLLM + DOOM GL/VK + Half-Life 2): [`files.vgpu.io/files/open-iov-vgsp-1080p60-showcase-20261205`](https://files.vgpu.io/files/open-iov-vgsp-1080p60-showcase-20261205)
  * Blackwell DGX Spark GB10 (`glmark2` + `vkmark` + simultaneous triple coexistence): [`files.vgpu.io/files/open-iov-vgsp-gb10-spark-1080p60-20261207`](https://files.vgpu.io/files/open-iov-vgsp-gb10-spark-1080p60-20261207)

---

## 3. Related Pages

* [`Project-Goals.md`](Project-Goals.md) · [`Project-Plan.md`](Project-Plan.md) · [`Performance.md`](Performance.md)
* [`Hardware-Software-Matrix.md`](Hardware-Software-Matrix.md) · [`P2PDMA-and-RoCE-RDMA.md`](P2PDMA-and-RoCE-RDMA.md) · [`Vhost-Blk-Uring-Storage.md`](Vhost-Blk-Uring-Storage.md)
* [`Developer-Onboarding.md`](Developer-Onboarding.md) · [`FAQ.md`](FAQ.md)
