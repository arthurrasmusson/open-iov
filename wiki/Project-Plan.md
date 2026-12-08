# Project Plan

> **Phases, exit gates, active workstreams, and how to help move Open-IOV from
> `v1.0.0-prerelease` to hardened production readiness.**
> [`Project-Goals.md`](Project-Goals.md) states *why*;
> [`Project-Status.md`](Project-Status.md) states *where we are*; this page
> states *what comes next and what closes each gate*.

Status: **2026-12-08 (`master @ a224386c`, `v1.0.0-prerelease`)**. Tags:
`[done]`, `[active]`, `[ahead]`.

---

## 1. Engineering Gate Discipline

1. **Every milestone has an objective acceptance signal** (zero faults, bit-exact
   outputs, `-vga none` anti-fallback proof, clean host rebind).
2. **Five-rung evaluation ladder:** Initialization → Runtime Start → Execution →
   Sustained → Multi-Tenant.
3. **Zero regressions across compute and graphics** ([`../CONTRIBUTING.md`](../CONTRIBUTING.md)):
   every feature branch adds automated tests and must keep `make test-fast`
   (32/32) plus both graphics and compute gates green.
4. **Honest stability boundaries:** Document vendor-internal observed behaviors
   with exact dates and driver versions; graduate bring-up module parameters
   into clean configuration only after validation.

---

## 2. Roadmap Phases (2026-12-08)

| Phase | Deliverables | Exit Gate | State |
|---|---|---|---|
| **P0: Virtual Device & GSP Control Plane** | VFIO `mdev` device, PCIe/BAR0/MSI-X, GSP boot & GSP-RM RPC emulation, stock driver probe | Driver-API smoke green (Rung 2) | `[done]` |
| **P1: Compute Execution & Bare-Metal Parity** | Verbatim CUDA/CE lanes, physical GDDR6 PMA / 0FB unified 2 MiB huge-leaf PTEs, P0 boost, pinned hot paths, 64-deep pipelining, multi-node RoCE & `vhost-blk-uring` | 15/15 CUDA + PyTorch + vLLM + 2-node DeepSeek bare-metal parity, `0` faults | `[done]` |
| **P2: 3D Graphics & Zero-Copy Virtual Display** | Host demand-paged BAR1 GMMU, physical GDDR6 3D VRAM, OpenGL 4.6, Vulkan 1.4, DXVK-Native, 1080p60 zero-copy capture, same-boot 3D + CUDA coexistence | 1080p60 virtual display + DOOM GL/VK + HL2 + GB10 `glmark2`/`vkmark` + triple coexistence, `0` faults | `[done]` |
| **P3: Multi-Architecture Linux (`x86_64` + `aarch64`)** | DGX Spark Blackwell GB10 (`GB20B`, Linux `7.0` `mdev_compat.c`, MOK Secure Boot, SEC2 COT v2, 5-level GMMU v3, `CA6F` wrap) | Full 3D + compute + 11 ms clean rebind on `aarch64` | `[done]` |
| **P4: Security Hardening & Multi-Tenant Enforcement** | Adversarial RPC/pushbuffer/GMMU fuzzing, strict per-channel fault reset, hard concurrent VRAM quotas, fair-share GPU scheduling, multi-VM 3D (M-GL5), formal security audit | Clean security audit + two-VM contention & isolation gates green (Rung 5) | `[active]` (top priority) |
| **P5: Windows Guests, Discrete `dma-buf`, Video & Hypervisors** | Stock Windows WDDM / DirectX 11/12 (`nvlddmkm.sys`), guest `dma-buf` / PCI P2PDMA export, NVENC/NVDEC, Xen / Qubes OS Air / OpenXT (Argo) transports, live migration | Per-platform evaluation ladder green with published evidence | `[ahead]` |
| **P6: Broader GPU Matrix & Profile Runtime** | Declarative runtime profile loading (`config/`), native `vgsp.ko` support across Ampere, Ada Lovelace, Hopper, and Grace-Blackwell (`GB200`/`GB300`) | Verified hardware matrix entries per GPU/driver anchor | `[active]` (ongoing) |

---

## 3. Ranked Next Priorities (`v1.0.0-prerelease` → `v1.0.0`)

1. **Community `v1.0.0-prerelease` testing & bug triage:** Gather cross-kernel,
   cross-hardware, and workload-diversity reports from external developers and
   testers across Turing, Blackwell GB10, and new GPU candidates.
2. **Host/guest boundary hardening (P4):** Fuzz `gsp_rm_emulation.c` RPC
   decoders, `bar1_mmu.c` walks, and `gsp_phys_verbatim.c` sanitizers; harden
   channel/engine fault containment so a misbehaving guest never impacts peers.
3. **Strict multi-tenant quotas & fair-share scheduling (P4):** Enforce per-mdev
   VRAM caps and fair-share runlist scheduling across concurrent compute + 3D
   VMs (closing M-GL5 and Rung 5).
4. **Windows WDDM / DirectX bring-up (P5):** Boot unmodified Windows 11 guest
   with signed `nvlddmkm.sys`, VBIOS provisioning, Direct3D 11/12, and Looking
   Glass KVMFR.
5. **Discrete-VRAM `dma-buf` / PCI P2PDMA (P5):** Expose guest
   `CU_DEVICE_ATTRIBUTE_DMA_BUF_SUPPORTED = 1` for zero-copy discrete
   GPUDirect RDMA over `ibv_reg_dmabuf_mr`.
6. **GPU portability & Xen/Qubes transports (P5/P6):** Expand native `vgsp.ko`
   profiles across Ampere/Ada/Hopper/Blackwell (collaborating alongside
   community work like `luke/open-iov-3090-rs`) and implement the Xen
   device-model / Grant-Table / Event-Channel transport backend.

---

## 4. How to Contribute to the Plan

See [`Developer-Onboarding.md`](Developer-Onboarding.md) and
[`../CONTRIBUTING.md`](../CONTRIBUTING.md) for contribution tracks, build/test
commands, and hardware porting evidence checklists.
