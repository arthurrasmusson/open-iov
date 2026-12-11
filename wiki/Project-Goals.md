# Project Goals

> **Mission, scope, and the dated status of every goal.** Condensed from
> [`../docs/01-orientation/01-purpose-and-scope.md`](../docs/01-orientation/01-purpose-and-scope.md)
> and [`../docs/README.md`](../docs/README.md).

Status: **`v1.0.0` (2026-12-11)**. Tags:
`[live]` verified with unmodified guest drivers; `[wip]` active engineering;
`[target]` next milestone; `[planned]` roadmap; `[non-goal]` out of scope.

---

## 1. Mission

**Make NVIDIA GPUs fully virtualizable, by anyone, for any hypervisor, without
modifying NVIDIA software, firmware, or hardware.**

> ***Emulate the interface. Pass through the work. Never patch anyone.***

Concretely, Open-IOV delivers a single standalone host kernel module
(`vgsp.ko`) and companion BSD-3-Clause tooling that:
* presents a standard VFIO mediated virtual NVIDIA GPU (`mdev`) to each VM;
* runs **stock, unmodified NVIDIA drivers** inside Linux (and target Windows) guests;
* delivers real physical silicon compute (CUDA, PyTorch, vLLM), 3D graphics
  (OpenGL 4.6, Vulkan 1.4, DXVK), and eventually video (NVENC/NVDEC);
* scales from laptops and workstations to multi-node AI inference servers;
* isolates guests via platform IOMMU/SMMU and disjoint GPU GMMU directories;
* requires zero proprietary vGPU licenses, zero host/guest driver patches, and
  zero hypervisor forks.

---

## 2. Goals and Current Status (2026-12-08)

| Goal | Acceptance Definition | Status (2026-12-08) |
|---|---|---|
| **Stock guest driver init** | Unmodified `nvidia.ko` probes, initializes, and runs `nvidia-smi` cleanly | `[live]`: Turing `TU104` (`570.144`, `x86_64`) & Blackwell `GB10` (`580.196.07`, `aarch64`, Linux `7.0`) |
| **CUDA compute & AI frameworks** | Full CUDA battery, PyTorch GEMM/bandwidth, and vLLM CUDA Graphs execute on physical silicon with zero faults | `[live]` - TU104: 15/15 CUDA (`bad=0`), `21.79 TFLOPS`, `300.6 GB/s` GDDR6, vLLM `104/439 tok/s`; GB10: `67.3 TFLOPS` FP8 (`101%` BM) |
| **OpenGL 4.6, Vulkan 1.4 & DXVK** | Stock NVIDIA OpenGL & Vulkan ICDs render real hardware pixels (`-vga none`, zero software fallback) | `[live]` - TU104: `~244 FPS` DOOM GL, `~89 FPS` DOOM VK, `93–114 FPS` Half-Life 2 DXVK, 1080p60 virtual display; GB10: `glmark2` 1,556, `vkmark` 1,204, Geometry & Mesh Shaders, triple coexistence |
| **Bare-metal-class multi-node AI inference** | Distributed tensor-parallel LLM serving inside VMs matches bare-metal throughput | `[live]`; 2× DGX Spark `DeepSeek-V4.1-Flash` (`TP=2`, dual CX-7 RoCE `216.85 Gb/s` + `vhost-blk-uring` up to `351k` IOPS): **96%–103%** BM prefill, **113%–144%** BM decode, `0` faults |
| **Security hardening & audit** | Host/guest boundary withstands adversarial RPC, pushbuffer, and GMMU fuzzing | `[wip]`: top pre-production priority; formal fuzzing, strict fault containment, and third-party audit active |
| **Multi-tenant enforcement** | Multiple VMs share one GPU with hard VRAM quotas, zero-scrub, and noisy-neighbor containment | `[live]` on TU104 (`test_multi_tenant.py` 6/6 sysfs, `leaked_words=0`, 2-VM `10,101 GFLOP/s`, 32-stream containment PASS); formal audit & multi-VM 3D active ([`GMMU-Multi-Tenant-Protection.md`](GMMU-Multi-Tenant-Protection.md)) |
| **Discrete-VRAM `dma-buf` / PCI P2PDMA** | Guest `CU_DEVICE_ATTRIBUTE_DMA_BUF_SUPPORTED=1` for discrete GPUDirect RDMA | `[wip]`: unified-memory RoCE already 100% BM ([`P2PDMA-and-RoCE-RDMA.md`](P2PDMA-and-RoCE-RDMA.md)) |
| **Windows guests (WDDM / DirectX)** | Stock signed `nvlddmkm.sys` runs DirectX 11/12, OpenGL, Vulkan & CUDA in Windows VMs | `[live]`: Windows 10 WHQL `572.83` + Looking Glass on TU104 (Unigine Heaven D3D11/GL + Crysis Remastered Medium, `0` glitches, `0` faults; [`DirectX.md`](DirectX.md)) |
| **Broader GPU & driver portability** | Ampere, Ada Lovelace, Hopper, Blackwell via declarative profiles + verified ladder | `[wip]`: Turing + Blackwell GB10 live in `master`; community RTX 3090 Rust fork (`luke/open-iov-rs`) |
| **Hypervisor portability** | KVM today; Xen, Qubes OS Air, OpenXT (Argo), Cloud Hypervisor without core forks | `[planned]`: transport boundary isolated from emulation core |
| **Video (NVENC/NVDEC) & Live Migration** | Hardware video engines and stateful VM migration | `[planned]`, see [`Migration-Protocol.md`](Migration-Protocol.md) |

---

## 3. Non-Goals

* **Forking or patching** guest drivers, host drivers, GPU firmware, or hypervisors.
* **Emulating GPU compute in software** or claiming software-rendered (`llvmpipe`/`virgl`) frames as vGPU rendering.
* **Anti-cheat / DRM circumvention** or counterfeiting vendor license servers: Open-IOV implements its own open virtual device and interoperates cleanly with standard interfaces.

## 4. Related Pages

* [`Project-Status.md`](Project-Status.md) · [`Project-Plan.md`](Project-Plan.md) · [`Performance.md`](Performance.md)
* [`High-Assurance-Platform-AI-and-Collaboration.md`](High-Assurance-Platform-AI-and-Collaboration.md) · [`Developer-Onboarding.md`](Developer-Onboarding.md)
