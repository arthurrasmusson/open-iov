# FAQ

> **Scope.** The questions Open-IOV is asked most, answered directly with dated
> evidence and links to canonical documentation. Condensed from
> [`../docs/09-reference/glossary-and-faq.md`](../docs/09-reference/glossary-and-faq.md);
> the docs tree wins on disagreement.

Status: **`v1.0.0` (2026-12-11)**.

---

## 1. Project & Architecture

**What does Open-IOV (`vgsp.ko`) actually do?**
Open-IOV is an open-source Linux host VFIO mediated-device (`mdev`) driver that
runs **completely unmodified, stock NVIDIA Linux and Windows drivers inside
virtual machines** on hardware you already own, with hardware-accelerated CUDA,
PyTorch, vLLM, Direct3D 11/12, OpenGL 4.6, Vulkan 1.4, and DXVK, without
proprietary vGPU licenses, without guest/host driver patches, without firmware
patches, and without hypervisor forks. See [`System-Overview.md`](System-Overview.md).

**Is this a replacement for vLLM on bare metal?**
No. Continuous batching on a bare-metal host remains the right answer when
workloads share one trust domain. Open-IOV exists for GPU compute and graphics
*inside isolated virtual machines*: multi-tenant AI clusters, High Assurance
Platform + AI agent isolation, Linux/Windows virtual workstations, and
sovereign open infrastructure.

**Does the guest driver, host driver, firmware, or hypervisor need any patch?**
No. That is a hard project rule: zero guest driver patches, zero host driver
patches, zero firmware patches, and zero hypervisor forks.

**How does it work on Linux 7.0 if upstream Linux removed `mdev`?**
On Linux `6.8` (`x86_64`), `vgsp.ko` uses the kernel's native `mdev.ko`. On
Linux `7.0` (`aarch64` DGX Spark), `vgsp.ko` compiles its own self-contained
`kernel/mdev_compat.c` shim implementing the standard VFIO `mdev` sysfs and
device-lifecycle ABI with zero host kernel patches (MOK-signed under Secure
Boot).

---

## 2. Current Capability & Performance (`v1.0.0`)

**Does CUDA, PyTorch, and vLLM actually execute on real silicon today?**
Yes, end to end, with zero faults and verified outputs on two architectures:
* **Turing `TU104` (RTX 2080 SUPER Max-Q, `x86_64`, stock `570.144` Linux /
  `572.83` Windows 10):** `15/15 PASS` CUDA 12.8 (`bad=0`), `300.6–318.3 GB/s`
  physical GDDR6 D2D, `21.79 TFLOPS` FP16 GEMM, `104.0 / 439.0 tok/s` vLLM
  `Qwen2.5-0.5B` with CUDA Graphs enabled, plus Windows 10 CUDA 12.8.
* **Blackwell `GB10` (NVIDIA DGX Spark, `aarch64`, Linux `7.0`, stock
  `580.196.07`):** `64.65–67.28 TFLOPS` FP8 GEMM (`101.1%` bare metal),
  `36.58 TFLOPS` BF16 (`99.6%` bare metal), and simultaneous OpenGL + Vulkan +
  PyTorch CUDA Graphs in one VM with `0` faults.

**Can I run real Direct3D, OpenGL, Vulkan, and 3D games inside the guest?**
Yes, on pure `-vga none` guests (zero VirtIO/QXL/software-rendering fallback):
* **Turing `TU104` — Linux (1080p):** DOOM OpenGL 4.6 (`~244 FPS`), DOOM Vulkan
  1.4 (`~89 FPS`), Half-Life 2 via DXVK-Native (`93–114 FPS`), captured
  zero-copy from BAR1 at 1080p60 (`Virtual-Display.md`).
* **Turing `TU104` — Windows 10 WDDM (`572.83` + Looking Glass KVMFR):**
  Direct3D 11 & 12, OpenGL 4.6, Vulkan 1.4; **Unigine Heaven 4.0** D3D11
  (`60–77 FPS`) & OpenGL (`38+ FPS`); **Crysis Remastered (Medium)** full
  desktop-to-Mission-1 beach gameplay & `RESTART LEVEL` with `0` graphical
  glitches and `0` faults.
* **Blackwell `GB10` (`1280×720`):** `glmark2` score `1,556` (`3,139 FPS`
  phong), `vkmark` score `1,204` (`1,276 FPS` effect2d), Geometry & Mesh
  Shaders, all coexisting with live PyTorch.
See [`Graphics-Execution.md`](Graphics-Execution.md), [`DirectX.md`](DirectX.md),
[`OpenGL.md`](OpenGL.md), and [`Vulkan.md`](Vulkan.md).

**How fast is it compared to bare metal on multi-node LLM serving?**
On **2× DGX Spark** running **DeepSeek-V4.1-Flash (`TP=2`)** over
dual-rail VFIO ConnectX-7 RoCE (`216.85 Gb/s` = `100.0%` BM) and
`tools/vhost-blk-uring` (`179k–351k` random 4 KiB `O_DIRECT` IOPS), same-day
A/B benchmarks measure **96%–103%** of bare-metal prefill (`8k: 588–737 tok/s`,
`32k: 674–706 tok/s`, peak `772.8`), **113%–144%** of bare-metal decode
(`C=1` code `12.77–16.15`, prose `11.73`, `C=2` code `18.54 tok/s`), `smoke.py`
`3/3 PASS`, and `0` faults / `0` XIDs. See [`Performance.md`](Performance.md),
[`P2PDMA-and-RoCE-RDMA.md`](P2PDMA-and-RoCE-RDMA.md), and
[`Vhost-Blk-Uring-Storage.md`](Vhost-Blk-Uring-Storage.md).

**Is it ready for untrusted multi-tenant production hosting today?**
**`v1.0.0` includes verified multi-tenant isolation controls** — global sysfs
VRAM budget enforcement (overcommit rejected), per-tenant GDDR6 PMA / VAS / TSG
isolation, synchronous post-teardown VRAM zero-scrub (`leaked_words=0`), 2-VM
concurrent execution (`10,101 GFLOP/s`), and 32-stream noisy-neighbor fault
containment (`tools/test_multi_tenant.py` ALL PASS). Before exposing hosts to
**hostile untrusted** multi-tenant guests, however, independent third-party
security auditing and continuous adversarial RPC/pushbuffer/GMMU fuzzing remain
recommended.

---

## 3. Compatibility & Roadmap

**Which GPUs are supported?**
* **In-tree `v1.0.0`:** Turing `TU104` (RTX 2080 / 2080 SUPER / 2080 Ti,
  `Reference` — Linux & Windows 10) and Blackwell `GB10 / GB20B` (DGX Spark
  `aarch64`, `Supported`).
* **Community fork:** RTX 3090 (Ampere `GA102`) in Rust by Luke Hubbard
  ([`luke/open-iov-rs`](https://github.com/luke/open-iov-rs)).
* **Targets (help wanted!):** Ampere, Ada Lovelace, Hopper, and additional
  Blackwell cards. See [`Hardware-Software-Matrix.md`](Hardware-Software-Matrix.md).

**Does it support Windows guests (WDDM / DirectX)?**
**Yes!** Open-IOV `1.0.0` runs completely unmodified, WHQL-signed NVIDIA
Windows 10 drivers (`572.83` `nvlddmkm.sys`) with Direct3D 11 & 12, OpenGL 4.6,
Vulkan 1.4, CUDA 12.8, and Looking Glass KVMFR on Turing `TU104` (verified with
Unigine Heaven and Crysis Remastered on Medium settings with `0` glitches and
`0` faults). See [`DirectX.md`](DirectX.md).

**Does it support Xen / Qubes OS Air / OpenXT (Argo)?**
Designed for them. The emulation core is decoupled from the KVM/VFIO transport;
Xen (`xen-pci`, Grant Tables, Event Channels) and Qubes/OpenXT transports are
roadmap targets. See [`High-Assurance-Platform-AI-and-Collaboration.md`](High-Assurance-Platform-AI-and-Collaboration.md).

**What about GPUDirect RDMA (`dma-buf` / PCI P2PDMA)?**
On unified-memory (`0FB`) DGX Spark GB10, `B12X_ROCENANTE` and `NCCL 2.30.7`
already achieve `100.0%` bare-metal dual-rail ConnectX-7 RoCE (`216.85 Gb/s`)
over 2 MiB THP shared guest RAM without needing `dma-buf`. Inside the guest
today, `CU_DEVICE_ATTRIBUTE_DMA_BUF_SUPPORTED` is `0`; wiring guest `dma-buf`
export to host Linux PCI P2PDMA for discrete-VRAM GPUs is on the roadmap
([`P2PDMA-and-RoCE-RDMA.md`](P2PDMA-and-RoCE-RDMA.md)).

---

## 4. Legal, Licensing & Contributing

**How is this legal and license-clean?**
Open-IOV's own code is **BSD-3-Clause** for userspace libraries, tools
(including `tools/vhost-blk-uring/`), scripts, and configuration, and
**GPL-2.0** for Linux kernel modules (`kernel/**`) linking GPL-only exports.
Wiki documentation on `open-iov.org` is **CC-BY-4.0**. Unmodified NVIDIA
drivers and firmware are never redistributed.

**Can my company use this commercially?**
Yes, under BSD-3-Clause / GPL-2.0 with zero licensing fees. See
[`High-Assurance-Platform-AI-and-Collaboration.md`](High-Assurance-Platform-AI-and-Collaboration.md).

**How can I test, report bugs, or help add a new GPU?**
Open-IOV `1.0.0` actively welcomes developers, security auditors, and testers
across Linux, Windows, compute, graphics, storage, networking, and new GPU
ports. Start at [`Developer-Onboarding.md`](Developer-Onboarding.md),
[`Install-and-First-Run.md`](Install-and-First-Run.md), and our
[GitHub repository](https://github.com/arthurrasmusson/open-iov) /
[Discord](https://discord.gg/Rb9K9DYxKK).
