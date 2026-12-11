# Project Plan

> **Phases, exit gates, active workstreams, and the post-`1.0.0` roadmap.**
> [`Project-Goals.md`](Project-Goals.md) states *why*;
> [`Project-Status.md`](Project-Status.md) states *where we are*; this page
> states *what has shipped in `1.0.0` and what comes next*.

Status: **`v1.0.0` (2026-12-11)**. Tags:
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
| **P4: Multi-Tenant Enforcement & Windows 10 WDDM (`v1.0.0`)** | Global sysfs VRAM budgets, post-teardown zero-scrub (`leaked_words=0`), 2-VM concurrent isolation & noisy-neighbor containment, stock Windows 10 WHQL `572.83` (D3D11/12, GL, VK, CUDA, Looking Glass, Unigine Heaven & Crysis Remastered) | `test_multi_tenant.py` ALL PASS + Windows 10 Crysis Remastered glitch-free `0` faults + `make test-fast` 36/36 | `[done]` |
| **P5: Formal Security Audit, Discrete `dma-buf`, Video & Hypervisors** | Independent security audit & adversarial RPC/pushbuffer/GMMU fuzzing, multi-VM 3D (M-GL5), Windows 11 / Blackwell WDDM, guest `dma-buf` / PCI P2PDMA export, NVENC/NVDEC, Xen / Qubes OS Air / OpenXT (Argo) transports, live migration | Clean third-party audit + per-platform ladder green with published evidence | `[active]` |
| **P6: Broader GPU Matrix & Profile Runtime** | Declarative runtime profile loading (`config/`), native `vgsp.ko` support across Ampere, Ada Lovelace, Hopper, and Grace-Blackwell (`GB200`/`GB300`) | Verified hardware matrix entries per GPU/driver anchor | `[active]` (ongoing) |

---

## 3. Ranked Next Priorities (Post-`v1.0.0`)

1. **Formal security audit & continuous adversarial fuzzing (P5):** Independent
   third-party audit plus continuous fuzzing of `gsp_rm_emulation.c` RPC
   decoders, `bar1_mmu.c` walks, and `gsp_phys_verbatim.c` sanitizers for
   hostile untrusted multi-tenancy.
2. **Multi-VM 3D & Windows 11 / Blackwell WDDM (P5):** Extend verified Windows
   10 Turing WDDM and 2-VM Linux compute isolation to Windows 11, Blackwell
   Windows, mixed-OS co-residency, and multi-VM 3D graphics (M-GL5).
3. **Discrete-VRAM `dma-buf` / PCI P2PDMA (P5):** Expose guest
   `CU_DEVICE_ATTRIBUTE_DMA_BUF_SUPPORTED = 1` for zero-copy discrete
   GPUDirect RDMA over `ibv_reg_dmabuf_mr`.
4. **GPU portability & Xen/Qubes transports (P5/P6):** Expand native `vgsp.ko`
   profiles across Ampere/Ada/Hopper/Blackwell (collaborating alongside
   community work like `luke/open-iov-rs`) and implement the Xen
   device-model / Grant-Table / Event-Channel transport backend.

---

## 4. How to Contribute to the Plan

See [`Developer-Onboarding.md`](Developer-Onboarding.md) and
[`../CONTRIBUTING.md`](../CONTRIBUTING.md) for contribution tracks, build/test
commands, and hardware porting evidence checklists.
