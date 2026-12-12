# Open-IOV (`vgsp.ko`)

**Open-IOV** is an open-source, clean-room virtualization layer for NVIDIA GPUs.
It runs **completely unmodified, stock NVIDIA Linux and Windows drivers inside
virtual machines** with hardware-accelerated **CUDA, PyTorch, vLLM, Direct3D
11/12, OpenGL 4.6, Vulkan 1.4, and DXVK**, on hardware you already own,
**without proprietary vGPU licenses, without guest driver patches, without host
driver patches, without firmware patches, and without hypervisor forks**.

> **Emulate the interface. Pass through the work. Never patch anyone.**

Instead of emulating a GPU in software or modifying vendor drivers, Open-IOV
adds a single standalone Linux host kernel module (**`vgsp.ko`**) implementing
NVIDIA's **GPU System Processor (GSP)** and **GSP-RM** firmware interface over
VFIO mediated devices (`mdev`), while mediating memory translation, enforcing
per-tenant VRAM budgets and post-teardown zero-scrub, and executing guest
command streams verbatim on physical host silicon at full P0 boost clocks.

---

## Current Status (`v1.0.1`, 2026-12-11)

Open-IOV **`1.0.1`** extends the `1.0.0` baseline (end-to-end validated on
Turing Linux + Windows 10 WDDM and 2× DGX Spark Blackwell GB10, pure `-vga none`)
with **in-tree C support for NVIDIA GeForce RTX 3090 (`GA102`) and RTX 5090
(`GB202`)** ported from the community Rust implementation
[`luke/open-iov-rs`](https://github.com/luke/open-iov-rs) (currently
**Experimental — community physical hardware validation needed**; see
[`docs/06-portability/04-rtx-3090-5090-testing-guide.md`](docs/06-portability/04-rtx-3090-5090-testing-guide.md)),
plus a multi-VM VFIO close/teardown race fix in `gsp-sema-svc`:

| Platform | Host / Guest Stack | Validated Workloads & Headline Results |
|---|---|---|
| **x86_64 Turing (`TU104`) — Linux**<br/>RTX 2080 SUPER Max-Q (`Reference`) | Linux `6.8`, native `mdev.ko`<br/>Stock guest NVIDIA `570.144` (CUDA `12.8`) | **300.6–318.3 GB/s** physical GDDR6 D2D · **21.79 TFLOPS** FP16 GEMM · **104 / 439 tok/s** vLLM Qwen2.5-0.5B (B=1/B=4 CUDA Graphs) · **15/15 PASS** CUDA battery · **~244 FPS** DOOM OpenGL 4.6 · **~89 FPS** DOOM Vulkan 1.4 · **93–114 FPS** Half-Life 2 (DXVK-Native, 1080p) · **Multi-tenant PASS** (6/6 sysfs VRAM budget, `leaked_words=0` zero-scrub, 2-VM concurrent `4,482–10,101 GFLOP/s` & noisy-neighbor containment) · 0 faults · 229 ms clean host rebind |
| **x86_64 Turing (`TU104`) — Windows 10**<br/>RTX 2080 SUPER Max-Q (`Supported`) | Linux `6.8` host + Looking Glass KVMFR<br/>Stock signed WHQL `572.83` (`nvlddmkm.sys`, WDDM) | **Direct3D 11 & 12, OpenGL 4.6, Vulkan 1.4, CUDA 12.8** · **Unigine Heaven 4.0** D3D11 (`60–77 FPS`) & OpenGL (`38+ FPS`) · **Crysis Remastered (Medium)** full Windows desktop launch through Mission 1 intro, HALO drop, splashdown & Lingshan beach gameplay (`~70–75 FPS` menu/cutscenes, `RESTART LEVEL` stress-tested, `0` GPU/MMU faults) · 128 GR0 lanes + user COPY1/async-CE physical promotion · physical GDDR6 PMA coherence |
| **aarch64 Blackwell (`GB10 / GB20B`)**<br/>NVIDIA DGX Spark SM 12.1 (`Supported`) | Linux `7.0`, in-module `mdev_compat.c`, Secure Boot MOK-signed<br/>Stock guest NVIDIA `580.196.07` (CUDA `13.0`) | **glmark2 1,556** (3,139 FPS phong) · **vkmark 1,204** (1,276 FPS effect2d) · Geometry & Mesh Shaders · **64.65–67.28 TFLOPS** FP8 GEMM (101% BM) · **385 FPS** simultaneous OpenGL + Vulkan + PyTorch · **11 ms** clean host rebind |
| **Multi-Node 2× DGX Spark (`TP=2`)**<br/>Dual-Rail ConnectX-7 RoCE + `vhost-blk-uring` | 117 GiB 2 MiB THP guest RAM · `nvidia-vgpu-gb10-128g` · VFIO ConnectX-7 (`216.85 Gb/s`) | **DeepSeek-V4.1-Flash (`TP=2`):** 8k/32k prefill **96%–103%** of bare metal (`588–737` / `674–706 tok/s`, peak `772.8`) · C=1/C=2 decode **113%–144%** BM (`12.77–16.15` / `11.73` / `18.54 tok/s`) · `vhost-blk-uring` **179k–351k** random 4 KiB IOPS · `smoke.py` **3/3 PASS** · 0 faults / 0 XIDs |
| **x86_64 Ampere (`GA102`) — RTX 3090**<br/>`10de:2204`, `24 GiB` GDDR6X (`Experimental`) | In-tree `vgsp.ko` (`v1.0.1`), `570.144`<br/>Ported from [`luke/open-iov-rs`](https://github.com/luke/open-iov-rs) | FWSEC V3 RSA3K PKC BROM + `nvfw` Booter Load/Unload + `CORE_RESUME`, `0xc56f/0xc7b5/0xc797/0xc7c0`, `ga102-2g..20g` profiles, `32 GiB` Host PMA, ReBAR `256 MiB` BAR1 clamp — **awaiting community physical RTX 3090 validation** ([testing guide](docs/06-portability/04-rtx-3090-5090-testing-guide.md)) |
| **x86_64 Blackwell PCIe (`GB202`) — RTX 5090**<br/>`10de:2b85`, `32 GiB` GDDR7 (`Experimental`) | In-tree `vgsp.ko` (`v1.0.1`), `570.144`<br/>Ported from [`luke/open-iov-rs`](https://github.com/luke/open-iov-rs) | FSP EMEM ch0 COT v2 (`fmc-570.144.bin` ECDSA P-384), `0xca6f/0xcab5/0xcd97/0xcdc0`, 5-level 57-bit GMMU v3 over discrete GDDR7 Host PMA, `XAL_EP_BAR0_WINDOW` (`0x10fd40`), `gb202-4g..28g` profiles — **awaiting community physical RTX 5090 validation** ([testing guide](docs/06-portability/04-rtx-3090-5090-testing-guide.md)) |

**Multi-tenant hardening & honest boundaries in `v1.0.0`:** `vgsp.ko` enforces
global sysfs VRAM budget accounting across mixed mdev sizes (rejecting
overcommit), per-tenant physical GDDR6 PMA / VAS / TSG isolation, synchronous
post-teardown VRAM zero-scrubbing (`leaked_words=0` verified across sequential
tenants), and noisy-neighbor containment (verified under 32-stream stress).
Independent third-party security auditing and adversarial RPC/pushbuffer/GMMU
fuzzing remain recommended before exposing hosts to hostile untrusted
multi-tenant guests; guest `CU_DEVICE_ATTRIBUTE_DMA_BUF_SUPPORTED` is currently
`0` (not needed for 0FB unified-memory RoCE); Xen/Qubes transports and broader
Ampere/Ada/Hopper/Blackwell PCIe profiles are post-`1.0.0` milestones. See
[`STATE-CURRENT.md`](STATE-CURRENT.md) and
[`docs/04-implementation/01-known-knowns-and-unknowns.md`](docs/04-implementation/01-known-knowns-and-unknowns.md).

---

## Start Here (Progressive Disclosure)

Jump directly to the entry point built for your role:

* **New to Open-IOV or evaluating it?** Start at the documentation front door:
  **[docs/README.md](docs/README.md)** or browse the live wiki at
  **[open-iov.org](https://open-iov.org/)** and the technical launch article at
  **[vgpu.io/blog/open-iov-vgsp](https://vgpu.io/blog/open-iov-vgsp/)**.
* **Want first-principles theory first?** Read
  [Virtualization Fundamentals](docs/01-orientation/03-virtualization-fundamentals.md)
  and [Virtual I/O Internals](wiki/Virtual-IO-Internals.md).
* **Want it running on your machine?** Follow
  [Install and First Run](docs/02-getting-started/01-install-and-first-run.md)
  and the live hardware safety checklist in
  [Engineering Operations (Part II)](docs/eng-ops.md).
* **Kernel / hypervisor / MMU engineer?** Read
  [System Overview](docs/03-architecture/01-system-overview.md),
  [Host Module (`vgsp.ko`)](docs/03-architecture/06-host-module-and-hybrid-model.md),
  [GMMU, AMAPlib, HALs, Runlists & GR](docs/03-architecture/05-gmmu-amap-hal-gr.md),
  and [The vGSP Execution Plane](docs/03-architecture/13-vexecution-plane.md).
* **AI / vLLM / RDMA / storage infrastructure engineer?** Read
  [P2PDMA, DMA-BUF, and RoCE RDMA](docs/03-architecture/15-p2pdma-and-roce-rdma.md),
  [High-IOPS Virtual Storage (`vhost-blk-uring`)](docs/03-architecture/16-vhost-blk-uring-storage.md),
  [`tools/vhost-blk-uring/README.md`](tools/vhost-blk-uring/README.md), and
  [Multi-Tenant GMMU Protection](docs/03-architecture/14-multi-tenant-gmmu-protection.md).
* **Firmware / reverse-engineering specialist?** Read
  [GSP and GSP-RM](docs/03-architecture/03-gsp-and-gsp-rm.md) and
  [risc-v-gsp-rm-debugger User Guide](docs/05-operations/04-risc-v-gsp-rm-debugger-user-guide.md).
* **Want to contribute code, tests, or a new GPU port?** Read
  [CONTRIBUTING.md](CONTRIBUTING.md),
  [Developer Onboarding and Standards](docs/07-developers/onboarding-and-standards.md),
  and the [Hardware and Software Matrix](docs/06-portability/hardware-software-matrix.md).

---

## Quick Start (`v1.0.1` Build & Host Verification)

```bash
# Clone release tag 1.0.1 from GitHub or the self-hosted mirror:
git clone --branch 1.0.1 https://github.com/arthurrasmusson/open-iov.git
# Mirror: git clone --branch 1.0.1 https://git.vgpu.io/open-iov.git
cd open-iov

# Build host kernel module (works on x86_64 Linux 6.8 and aarch64 Linux 7.0)
make kernel

# Run fast rootless static & regression tests (40/40 assertions)
make test-fast

# Optional: build zero-coroutine io_uring vhost-user-blk daemon
make -C tools/vhost-blk-uring
```

For supervised physical-GPU claim, mdev creation, QEMU launch (`-vga none`),
stock guest NVIDIA driver setup (Linux `570.144` / Windows 10 WHQL `572.83` +
Looking Glass on Turing; Linux `580.196.07` on DGX Spark GB10), Secure Boot MOK
signing on Linux 7.0, multi-tenant validation (`tools/test_multi_tenant.py`),
and clean host driver hand-back, follow
[docs/02-getting-started/01-install-and-first-run.md](docs/02-getting-started/01-install-and-first-run.md)
and [docs/eng-ops.md](docs/eng-ops.md) (Part II).

---

## Repository Layout

| Path | Contents |
|---|---|
| `kernel/` | `vgsp.ko`; standalone host VFIO mdev driver: virtual PCIe device, BAR0/1/3 & demand-paged BAR1 GMMU (`bar1_mmu.c`), GSP/GSP-RM control plane (`gsp_emulation.c`, `gsp_rm_emulation.c`), verbatim execution plane (`gsp_phys_verbatim.c`, `gsp_sema_service.c`), physical Turing & Blackwell backend (`gsp_phys_gpu.c`, `gsp_phys_booter.c`), Linux 7.0 mdev shim (`mdev_compat.c`) |
| `tools/vhost-blk-uring/` | Zero-dependency, multi-queue Linux `io_uring` `vhost-user-blk` daemon bypassing QEMU's coroutine block layer (up to 351k random 4 KiB IOPS) |
| `tools/` | Guest diagnostics, acceptance harnesses, site publisher (`tools/site/`), firmware analysis helpers |
| `userspace/` | `libiov.so` management library, examples, host regression tests (`userspace/tests/`) |
| `tests/acceptance/` | Fast, live, and nightly TAP acceptance suites |
| `debug/risc-v-gsp-rm-vm/` | `risc-v-gsp-rm-debugger`: host-side RISC-V firmware runtime workbench (dev-only) |
| `docs/` | **Canonical documentation tree** (front door: [`docs/README.md`](docs/README.md)) |
| `wiki/` | Curated public wiki sources + PlantUML architecture diagrams (`wiki/diagrams/`) published to [open-iov.org](https://open-iov.org/) |
| `scripts/` | Build, stack management, GB20B firmware bundle extraction, link checking |
| `config/` | Hardware, driver-version, and profile configuration schemas |
| `SBOM.md`, `sbom/` | Human-readable and CycloneDX 1.6 software bill of materials |

Not tracked in git by design: proprietary NVIDIA firmware blobs, decompiled
firmware output, VM disk images/ISOs, Ghidra databases, and local analysis
material.

---

## Ecosystem & Related Projects

Open-IOV is built as an independent IP block designed to compose cleanly with
KVM/QEMU, Xen, Qubes OS / Qubes Air, OpenXT / Argo, TrenchBoot, Looking Glass
KVMFR, vLLM, SGLang, TensorRT-LLM, and **High Assurance Platform + AI**
architectures where untrusted AI-agent harnesses and local inference servers
share physical silicon across hardware-enforced VM boundaries.

* **Live Wiki & Architecture Portal:** [open-iov.org](https://open-iov.org/)
* **Ecosystem & Community Projects:** [open-iov.org/index.php/Projects](https://open-iov.org/index.php/Projects)
* **GitHub Repository:** [github.com/arthurrasmusson/open-iov](https://github.com/arthurrasmusson/open-iov)
* **Self-Hosted Git Mirror:** [git.vgpu.io/open-iov.git](https://git.vgpu.io/open-iov.git/)
* **Discord Community:** [discord.gg/Rb9K9DYxKK](https://discord.gg/Rb9K9DYxKK)

---

## License

* **BSD 3-Clause** ([`LICENSE`](LICENSE)) for userspace libraries, tools (including `tools/vhost-blk-uring/`), scripts, configuration, and tooling.
* **GPL-2.0** for Linux kernel modules (`kernel/**`) linking GPL-only kernel exports (`VFIO`, `mdev`, `IOMMU`). Per-file SPDX identifiers govern.
* **CC-BY-4.0** for published documentation on [open-iov.org](https://open-iov.org/).
* Unmodified NVIDIA software and firmware are never redistributed. See [`docs/09-reference/legal-and-licensing.md`](docs/09-reference/legal-and-licensing.md).
