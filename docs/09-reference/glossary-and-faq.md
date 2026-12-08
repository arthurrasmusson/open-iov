# Glossary and FAQ

Status: **2026-12-08 (`master @ a224386c`)**.

## Glossary

| Term | Meaning |
|---|---|
| **0FB (Zero Framebuffer)** | Unified-memory SoC GPU architecture (such as NVIDIA DGX Spark GB10 / GB20B) with no discrete GDDR VRAM; CPU and GPU share coherent LPDDR5X mapped via ARM SMMUv3 and 5-level Blackwell GMMU v3. |
| **AMAPlib** | Address-mapping component describing DRAM swizzling, bank/channel mapping, and memory-kind aperture rules. |
| **BAR0 / BAR1 / BAR3** | PCI BAR windows of the GPU: register interface (`16 MiB` TU104 / `64 MiB` GB10B), VRAM aperture (`256 MiB` TU104, served by demand-paged BAR1 GMMU in `kernel/bar1_mmu.c`), and instance/PRAMIN window. |
| **BPMP (Tegra)** | Boot and Power Management Processor on NVIDIA Grace-Blackwell SoCs; `vgsp.ko` requests Fmax GPU/interconnect clocks via Tegra BPMP on GB10B claim (`9f1a48c4`). |
| **`CA6F` (`0xca6f`)** | `BlackwellBControlGPFifo` channel class (observed on NVIDIA `580.x` / GB10B). Drops hardware `GPGet` from USERD; `vgsp.ko` tracks ring wrap from hardware tail-semaphore completions (`a5174935`). |
| **CE (Copy Engine)** | Hardware DMA engine used by CUDA/OpenGL/Vulkan transfers and by UVM for page-table updates and semaphore bookkeeping (`0xc5b5` Turing / `0xcab5` Blackwell). |
| **COT v2 (`NVDM_TYPE_COT`)** | Chain-of-Trust v2 SEC2 EMEM boot protocol used on Blackwell GB10B (`0x14`) replacing Turing's FWSEC/Booter sequence. |
| **CUDASW** | User-space NVIDIA software layers between applications and the kernel driver (`libcuda.so`, `libcudart`, JIT/fatbin loader, `libGLX_nvidia`, `nvidia_icd`). |
| **DMA-BUF (`dma-buf`)** | Standard Linux kernel cross-device buffer sharing framework ([kernel docs](https://docs.kernel.org/driver-api/dma-buf.html)). |
| **Doorbell** | MMIO register written to notify the GPU (or `vgsp.ko`) of newly appended RPCs or GPFIFO work; wakes `gsp-verbatim` in `<2 µs`. |
| **Engram Tables** | Disk-backed lookup tables used by `DeepSeek-V4.1-Flash` (`~190 GiB`, issuing `~374k` random 4 KiB `O_DIRECT` reads per 8k prefill); accelerated 6×–12× in KVM VMs by `tools/vhost-blk-uring`. |
| **FWSEC** | Firmware security stage of the Turing GSP boot sequence (`570.144`). |
| **GB10 / GB20B** | NVIDIA Blackwell SoC (`10de:2e12`, SM `12.1`, 48 SMs, 24 MiB L2, 0FB unified LPDDR5X) shipping in NVIDIA DGX Spark (`aarch64`). |
| **GMMU** | GPU Memory Management Unit: 4-level 49-bit VER2 on Turing (`TU104`), 5-level 57-bit VER3 on Blackwell (`GB10B`). |
| **GPFIFO** | GPU FIFO: per-channel ring of entries pointing to command push buffers. |
| **GR (GR0)** | Graphics and Compute execution engine running shaders, rasterization, and CUDA grids (`0xc597`/`0xc5c0` Turing; `0xce97`/`0xcec0` Blackwell). |
| **GSP / GSP-RM** | Embedded RISC-V (`RV64IMAC`) GPU System Processor running NVIDIA's firmware Resource Manager. |
| **High Assurance Platform + AI** | Compartmentalized virtualization architecture pairing Open-IOV `vgsp.ko` with hypervisor MAC, measured boot (TrenchBoot), and isolated AI agent / inference VMs. |
| **IOMMU / SMMUv3 / IOMMUFD** | Platform DMA translation & isolation hardware (Intel VT-d, AMD-Vi, ARM SMMUv3) managed via Linux VFIO / [IOMMUFD](https://docs.kernel.org/userspace-api/iommufd.html). |
| **`io_uring`** | High-performance asynchronous Linux submission/completion ring I/O interface powering `tools/vhost-blk-uring`. |
| **KVMFR / Looking Glass** | Shared-memory (`IVSHMEM`) zero-copy host framebuffer relay for presenting guest GPU output on the host desktop ([looking-glass.io](https://looking-glass.io/)). |
| **`mdev` / `mdev_compat.c`** | Linux [VFIO Mediated Device](https://docs.kernel.org/driver-api/vfio-mediated-device.html) subsystem; `kernel/mdev_compat.c` provides an in-module bus/sysfs shim on Linux `7.0` kernels built without `CONFIG_VFIO_MDEV`. |
| **MSGQ (`cmdq` / `statq`)** | Non-contiguous shared-memory ring pair carrying GSP-RM RPC requests and replies (`CONTINUATION_RECORD` fn `71` for >64 KiB payloads). |
| **P2PDMA (PCI Peer-to-Peer DMA)** | Linux kernel framework allowing PCIe devices to DMA directly to/from peer BAR memory ([kernel docs](https://docs.kernel.org/driver-api/pci/p2pdma.html)). |
| **PBDMA** | Push-Buffer DMA front-end unit that fetches GPFIFO entries and dispatches method streams to GR/CE engines. |
| **PCF (Page Control Flags)** | Blackwell GMMU v3 leaf-PTE attribute bits controlling L2 caching/bypass (`UNCACHED_ACE`) and sparse tiles (`PCF = 1 -> 0x8`). |
| **PDB / PDE / PTE** | Page Directory Base / Page Directory Entry / Page Table Entry. |
| **PMA (Host Physical Memory Arena)** | Host-owned lower physical GDDR6 region (`[0x04000000, gsp_fw_rsvd_start)`) used by `vgsp.ko` on Turing to back guest `VIDMEM` at `300.6 GB/s`. |
| **QMD** | Queue Meta Data: per-launch descriptor consumed by the GR engine to dispatch a CUDA compute grid. |
| **RoCE (RDMA over Converged Ethernet)** | Low-latency RDMA transport over Ethernet (e.g., dual-rail ConnectX-7 VFIO passthrough at `216.85 Gb/s` across 2× DGX Spark). |
| **TSG / ContextShare** | Time-Slice Group and ContextShare bundling sibling channels/CUDA streams that share a hardware scheduling slot and local-memory window. |
| **USERD** | Per-channel control block containing `GP_PUT` / `GP_GET` ring cursors (pinned in `vgsp.ko` for `0.22 µs` reads). |
| **UVM** | NVIDIA Unified Virtual Memory kernel module (`nvidia-uvm.ko`). |
| **Verbatim Execution Plane (vEP)** | `kernel/gsp_phys_verbatim.c`: mirrors guest GMMU VASes onto host physical channels and replays guest pushbuffers verbatim on 28 GR0 / 32 CE hardware lanes. |
| **`vhost-blk-uring`** | `tools/vhost-blk-uring/`: zero-dependency, multi-queue Linux `io_uring` `vhost-user-blk` daemon delivering up to `351k` random 4 KiB IOPS inside KVM guests. |
| **WPR / WPR2** | Write-Protected Region reserved for signed GSP firmware (in GDDR6 on Turing; in sysmem on 0FB GB10B). |

---

## FAQ

**Does the guest driver, host driver, firmware, or hypervisor need to be patched?**
No. That is an absolute project rule: unmodified stock NVIDIA drivers run in
the guest (`570.144` on Turing `x86_64`, `580.196.07` on DGX Spark GB10
`aarch64`), unmodified distribution drivers remain on the host, unmodified
signed firmware boots the GPU, and unmodified KVM/QEMU runs the VM (`-vga none`).

**Do CUDA, PyTorch, vLLM, OpenGL 4.6, and Vulkan 1.4 actually run on real silicon?**
Yes, end to end with zero GPU/MMU faults on both Turing (`TU104`) and
Blackwell (`DGX Spark GB10`). On Turing (RTX 2080 SUPER Max-Q, 2 GiB vGPU):
15/15 CUDA 12.8 PASS, PyTorch **21.79 TFLOPS** FP16 & **300.6 GB/s** physical
GDDR6 D2D, vLLM CUDA Graphs **104 / 439 tok/s**, DOOM OpenGL **~244 FPS**,
DOOM Vulkan **~89 FPS**, and Half-Life 2 DXVK-Native **93–114 FPS** at 1080p.
On DGX Spark GB10 (`aarch64`, Linux `7.0`): `glmark2` **1,556** (3,139 FPS
peak), `vkmark` **1,204** (1,276 FPS peak), PyTorch SM 12.1 FP8 **64.65–67.28
TFLOPS** (**101.1%** bare metal), and simultaneous OpenGL + Vulkan + PyTorch.

**How fast is it compared to bare metal on real multi-node LLM inference?**
On **2× DGX Spark** running **DeepSeek-V4.1-Flash-1017 (`TP=2`)** over
dual-rail VFIO ConnectX-7 RoCE (`216.85 Gb/s` = 100% BM) + `vhost-blk-uring`
(`179k–351k` random 4 KiB IOPS, `master @ a224386c`), same-day A/B benchmarks
measure **96%–103%** of bare-metal prefill (`8k: 596–737 tok/s`, `32k: 674–706
tok/s`, peak `772.8`), **113%–144%** of bare-metal decode (`C=1` code `12.77`,
prose `11.73`, `C=2` code `18.54 tok/s`), `smoke.py` **3/3 PASS**, and **0
faults / 0 XIDs**. See
[`../03-architecture/15-p2pdma-and-roce-rdma.md`](../03-architecture/15-p2pdma-and-roce-rdma.md) and [`../03-architecture/16-vhost-blk-uring-storage.md`](../03-architecture/16-vhost-blk-uring-storage.md).

**Is it ready for untrusted multi-tenant production hosting today?**
**Not yet.** While KVM + IOMMU/SMMU isolate guest RAM and multi-mdev
coexistence works, `vgsp.ko` still requires adversarial fuzzing of guest GSP-RM
RPCs, pushbuffer sanitizers, and GMMU mirrors, strict channel-reset fault
containment, hard concurrent VRAM quotas, fair-share GPU scheduling, and a
formal security audit before exposing hosts to untrusted multi-tenant guests.

**Which GPUs are supported?**
In-tree `master`: **Turing `TU104`** (RTX 2080 / 2080 SUPER / 2080 Ti,
Reference) and **Blackwell `GB10 / GB20B`** (DGX Spark `aarch64`, Supported).
In the community: **RTX 3090 (Ampere `GA102`)** via Luke Hubbard's Rust fork
([`luke/open-iov-3090-rs`](https://github.com/luke/open-iov-3090-rs)). See
[`../06-portability/hardware-software-matrix.md`](../06-portability/hardware-software-matrix.md).

**What about Windows guests, Xen / Qubes OS, and discrete `dma-buf` / P2PDMA?**
* **Windows (WDDM / DirectX 11/12):** Next target; same unmodified-driver
  architecture (`../../wiki/DirectX.md`).
* **Xen / Qubes OS Air / OpenXT (Argo):** Target hypervisor transports; the
  emulation core is transport-independent.
* **Guest `dma-buf`:** Currently `CU_DEVICE_ATTRIBUTE_DMA_BUF_SUPPORTED = 0`
  (not required on 0FB unified-memory RoCE with `B12X_ROCENANTE` or `NCCL 2.30.7`;
  needed for discrete-VRAM GPUDirect RDMA over `ibv_reg_dmabuf_mr`).

**How is Open-IOV licensed? Can companies use it commercially?**
Yes, with zero fees. Reusable userspace code, tools (`tools/vhost-blk-uring/`),
scripts, and configuration are **BSD-3-Clause**; Linux kernel modules
(`kernel/**`) are **GPL-2.0**; published documentation on `open-iov.org` is
**CC-BY-4.0**. NVIDIA software and firmware are never redistributed. See
[`legal-and-licensing.md`](legal-and-licensing.md).

**How do I contribute or report issues?**
Read [`../../CONTRIBUTING.md`](../../CONTRIBUTING.md) and
[`../07-developers/onboarding-and-standards.md`](../07-developers/onboarding-and-standards.md),
run `make kernel && make test-fast`, and join the community on
[GitHub](https://github.com/arthurrasmusson/open-iov) or
[Discord](https://discord.gg/Rb9K9DYxKK).
