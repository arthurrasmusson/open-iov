# Open-IOV Documentation

> **One independent IP block for NVIDIA GPU virtualization.**
> Unmodified host drivers. Unmodified guest drivers. No firmware patches.
> No hypervisor forks. No licenses to buy.

Welcome to the authoritative documentation tree for **Open-IOV (`vgsp.ko`)**.
This page is organized using **progressive disclosure**: start with the
architecture and verified status below, then follow the curated reading track
matched to your discipline, from first-principles virtualization theory to
kernel lock DAGs, 5-level Blackwell GMMU page tables, multi-node ConnectX-7
RoCE, and zero-coroutine `io_uring` virtual storage.

> **Interface Stability Discipline.** Throughout this documentation tree, we
> explicitly distinguish **vendor-documented / standardized stable interfaces**
> (carrying compatibility guarantees, e.g., Linux VFIO/mdev UAPI, PCIe/MSI-X,
> IOMMU/SMMUv3, VirtIO/`vhost-user`, `io_uring`, CUDA/OpenGL/Vulkan APIs) from
> **observed-but-not-guaranteed vendor-internal behaviour** (e.g., GSP-RM RPC
> wire formats, control IDs, GMMU encodings, and class methods observed on
> specific dated driver builds such as `570.144` or `580.178.04`/`580.196.07`).

---

## 1. What is Open-IOV?

Open-IOV is an open-source virtualization layer for NVIDIA GPUs. It runs
**completely unmodified, stock NVIDIA Linux and Windows drivers inside virtual
machines** with hardware-accelerated **CUDA, PyTorch, vLLM, Direct3D 11/12,
OpenGL 4.6, Vulkan 1.4, and DXVK** on hardware you already own, without
proprietary vGPU licenses, without patching the guest driver, host driver, or
GPU firmware, and without forking QEMU, KVM, or Xen.

It achieves this through a single standalone host kernel module (**`vgsp.ko`**)
built on one principle:

> **Emulate the interface. Pass through the work. Never patch anyone.**

* **Control Plane (Emulated + Dual-Mode GSP-RM):** Since Turing, NVIDIA's
  driver manages the GPU by talking to RISC-V **GPU System Processor (GSP)**
  firmware (`GSP-RM`) over shared-memory message queues. `vgsp.ko` emulates the
  virtual PCIe device, BARs, MSI-X, and GSP-RM server interface toward the
  guest, while independently booting and acting as a physical GSP-RM client on
  host silicon.
* **Execution Plane (Verbatim on Real Silicon):** `vgsp.ko` mirrors guest GMMU
  page tables (4-level Turing VER2 or 5-level Blackwell VER3 with 2 MiB
  huge-leaf PTEs) onto host hardware virtual address spaces, backs guest
  allocations from coherent physical **GDDR6 VRAM** (Turing host PMA) or
  **0FB unified LPDDR5X** (Blackwell GB10), and replays guest pushbuffers
  verbatim on physical GR0 (up to 128 lanes) and CE (32 lanes) hardware
  channels at full P0 boost clocks.

![Open-IOV End-to-End Dual-Architecture System Map](../wiki/diagrams/rendered/Open-IOV-System-Architecture.png)

For the full component and concurrency view, see
[`03-architecture/09-full-system-picture.md`](03-architecture/09-full-system-picture.md)
and
[`03-architecture/10-interaction-and-scheduling.md`](03-architecture/10-interaction-and-scheduling.md).

---

## 2. Where Is the Project Today? (`v1.0.5`, 2026-12-17)

A dated operational snapshot is maintained in
[`../STATE-CURRENT.md`](../STATE-CURRENT.md).

| Area | State | Verified Evidence (`v1.0.5`) |
|---|---|---|
| Emulated PCIe device, BARs, MSI-X, VFIO mdev & DKMS packaging | ✅ Working | Native `mdev.ko` on Linux `6.8` (`x86_64`), self-contained `kernel/mdev_compat.c` on Linux `7.0` (`aarch64`, Secure Boot MOK-signed), cross-arch `vgsp-dkms_1.0.5_all.deb`, `47/47` `make test-fast` PASS, `0` `W=1` / `checkpatch.pl` errors |
| GSP boot & GSP-RM control plane | ✅ Working | Dual-mode Turing FWSEC/Booter (`570.144`..`620.85.02` Linux / `572.83`..`621.47` Windows) + Blackwell SEC2 EMEM COT v2 (`580.178.04`/`580.196.07`/`620.85.02`), pinned `cmdq`, `CONTINUATION_RECORD` (fn 71), clean host rebind without reboot |
| Memory translation & physical VRAM | ✅ Working | Host demand-paged BAR1 GMMU (`bar1_mmu.c`), Turing coherent host PMA **GDDR6** (`300.6–318.3 GB/s`), Blackwell 5-level 57-bit **GMMU v3** + atomic 2 MiB `PD0.big` huge-leaf PTE splits + ARM SMMUv3 `sg_table` up to **128 GiB** |
| CUDA compute & AI frameworks | ✅ Working | TU104: **15/15 PASS** CUDA `12.8`/`13.5` (`bad=0`), PyTorch **21.79 TFLOPS** FP16, vLLM **104 / 439 tok/s** CUDA Graphs. GB10: PyTorch **64.65–67.28 TFLOPS** FP8 (**101.1%** BM), BF16 **36.58 TFLOPS** (**99.6%** BM) |
| Linux OpenGL 4.6, Vulkan 1.4 & DXVK-Native | ✅ Working | TU104 (`-vga none`, 1080p): DOOM OpenGL **~244 FPS**, DOOM Vulkan **~89 FPS**, Half-Life 2 DXVK **93–114 FPS**, zero-copy 1080p60 BAR1 virtual display. GB10: `glmark2` **1,556** (3,139 FPS peak), `vkmark` **1,204** (1,276 FPS peak), Geometry & Mesh Shaders, simultaneous 3D + PyTorch (`0` faults) |
| Windows 10 guests (WDDM / Direct3D 11 & 12 / OpenGL / Vulkan / CUDA) | ✅ Working | Stock signed WHQL `572.83` & `621.47` (`nvlddmkm.sys`) on TU104 + Looking Glass KVMFR (`-vga none`, physical GDDR6 PMA): **Unigine Heaven 4.0** D3D11 (`60–77 FPS`) & OpenGL (`38+ FPS`), **Crysis Remastered** full Mission 1 gameplay & `RESTART LEVEL` with **0 graphical glitches and 0 GPU/MMU faults** |
| Experimental Host Video Output (dual-gated, OFF by default) | 🧪 Experimental (opt-in) | `VGSP_EXP_HOST_VIDEO=1` + `vgsp_exp_host_video=1` exposes virtual `8000:00:00.0` for stock unmodified host `nvidia` + `nvidia-modeset` + `nvidia-drm`. Verified in a **3-hour 297/297-cycle simultaneous 3-OS soak** (Host `620.73.04-open` BenQ `2560x1440@60.5Hz` Reverse PRIME + Win10 `621.47` + Linux `620.85.02`, `0` faults, `0` unexpected kernel warnings) and on 2× DGX Spark `GB10` (`580.178.04` host+VM coexistence + 90-min `TP=2` soak, `0` faults). See [`10-post-1.0/host-video-output-design.md`](10-post-1.0/host-video-output-design.md) |
| Multi-tenant isolation, VRAM quotas & zero-scrub | ✅ Working | `test_multi_tenant.py` **ALL PASS** on TU104 (`EXP=0`: 6/6 sysfs, `leaked_words=0`, 2-VM Jain `0.996`, 32-stream containment, clean rebind) & GB10 (5/5 sysfs, `leaked_words=0`, 2-VM `39,375.7 GFLOP/s` / `444.16 GB/s` D2D / Jain `0.941`, `0` faults). Independent formal security audit & adversarial fuzzing remain recommended before hostile untrusted multi-tenancy |
| Multi-node RoCE & high-IOPS virtual storage | ✅ Working | 2× DGX Spark `DeepSeek-V4.1-Flash-1017` (`TP=2`, dual-rail ConnectX-7 VFIO RoCE **`216.85 Gb/s`** = 100% BM, `tools/vhost-blk-uring` **179k–351k** 4 KiB IOPS): 90-min `EXP=0` (49/49) & 90-min `EXP=1` (49/49, `pp32k` up to `2999.7 tok/s`), `0` faults on both nodes |
| Discrete-VRAM `dma-buf` / PCI P2PDMA export | 🟡 Roadmap | 0FB unified-memory RoCE (`B12X_ROCENANTE` / `NCCL 2.30.7`) runs at 100% bare metal; guest `CU_DEVICE_ATTRIBUTE_DMA_BUF_SUPPORTED` is currently `0` |
| Non-KVM hypervisor transports (Xen / Qubes / OpenXT) | 🔴 Roadmap | Emulation core is transport-independent; KVM/VFIO is reference today |

---

## 3. Reading Tracks by Role (Progressive Disclosure)

Choose the track that matches what you need to understand or build:

| Stakeholder / Persona | Recommended Sequence |
|---|---|
| **Evaluators, CTOs & AI Infrastructure Leads** | [Purpose & Scope](01-orientation/01-purpose-and-scope.md) → [AI Edge & Ecosystem](01-orientation/02-the-ai-edge-and-ecosystem.md) → [System Overview](03-architecture/01-system-overview.md) → [P2PDMA & RoCE RDMA](03-architecture/15-p2pdma-and-roce-rdma.md) → [`vhost-blk-uring` Storage](03-architecture/16-vhost-blk-uring-storage.md) → [Performance, Correctness & Security](05-operations/01-performance-correctness-security.md) |
| **Users & Operators** | [Install and First Run](02-getting-started/01-install-and-first-run.md) → [Hardware & Software Matrix](06-portability/hardware-software-matrix.md) → [Engineering Operations (Part II)](eng-ops.md) → [Glossary & FAQ](09-reference/glossary-and-faq.md) |
| **Virtualization & Hypervisor Engineers (KVM / QEMU / Xen)** | [Virtualization Fundamentals](01-orientation/03-virtualization-fundamentals.md) → [Virtual I/O Internals](../wiki/Virtual-IO-Internals.md) → [Host Module (`vgsp.ko`)](03-architecture/06-host-module-and-hybrid-model.md) → [Interaction & Scheduling](03-architecture/10-interaction-and-scheduling.md) → [High Assurance Platform + AI](08-ecosystem/high-assurance-platform-ai-and-collaboration.md) |
| **Kernel, MMU & GPU Systems Engineers** | [GMMU, AMAPlib, HALs & GR](03-architecture/05-gmmu-amap-hal-gr.md) → [The vGSP Execution Plane](03-architecture/13-vexecution-plane.md) → [Physical GPU Integration](03-architecture/08-physical-gpu-integration.md) → [UVM in the Guest](03-architecture/04-uvm.md) → [P2PDMA & RoCE RDMA](03-architecture/15-p2pdma-and-roce-rdma.md) → [`vhost-blk-uring` Storage](03-architecture/16-vhost-blk-uring-storage.md) |
| **Firmware & Reverse-Engineering Specialists** | [GSP and GSP-RM](03-architecture/03-gsp-and-gsp-rm.md) → [Driver Lifecycle Field Guide](03-architecture/07-driver-lifecycle-field-guide.md) → [risc-v-gsp-rm-debugger User Guide](05-operations/04-risc-v-gsp-rm-debugger-user-guide.md) → [Defensive Operations Runbook](RUNBOOK.md) |
| **Security Auditors & High-Assurance Architects** | [Multi-Tenant GMMU Protection](03-architecture/14-multi-tenant-gmmu-protection.md) → [GPUBreach Audit](05-operations/05-gpubreach-audit.md) → [Performance, Correctness & Security](05-operations/01-performance-correctness-security.md) → [High Assurance Platform + AI](08-ecosystem/high-assurance-platform-ai-and-collaboration.md) |
| **Open-Source Contributors & Port Authors** | [`CONTRIBUTING.md`](../CONTRIBUTING.md) → [Developer Onboarding & Standards](07-developers/onboarding-and-standards.md) → [Testing & CI](07-developers/04-testing-and-ci.md) → [Device Validation & Porting Sequence](06-portability/03-device-validation-and-porting-sequence.md) |

---

## 4. Complete Document Index

### Orientation & First Principles
| # | Document | Focus |
|---|---|---|
| 1 | [Purpose and Scope](01-orientation/01-purpose-and-scope.md) | Mission, non-goals, multi-tenancy model, success axes |
| 2 | [The AI Edge, Multi-Tenancy, and the Ecosystem](01-orientation/02-the-ai-edge-and-ecosystem.md) | Industry context, AI-agent isolation, High Assurance Platform + AI |
| 3 | [Virtualization Fundamentals](01-orientation/03-virtualization-fundamentals.md) | Classical virtualization theory, VT-x/EL2, EPT/Stage-2, IOMMU/SMMU, device virtualization taxonomy |
| 4 | [Install and First Run](02-getting-started/01-install-and-first-run.md) | Build, load, mdev, QEMU, stock guest drivers (x86_64 Turing & aarch64 GB10) |

### Architecture & Subsystems
| # | Document | Focus |
|---|---|---|
| 5 | [System Overview](03-architecture/01-system-overview.md) | Dual-architecture map, control vs. execution split, module overview |
| 6 | [The Full System Picture](03-architecture/09-full-system-picture.md) | End-to-end visual component and trust-boundary diagrams |
| 7 | [Interaction and Scheduling](03-architecture/10-interaction-and-scheduling.md) | Internal threads (`gsp_emu_N`, `gsp-verbatim`, `gsp-sema-svc`, `bar1_mmu`), lock DAG, latency budgets |
| 8 | [The Guest Stack and CUDASW](03-architecture/02-guest-stack-and-cudasw.md) | Unmodified guest kernel + userspace (`libcuda`, `libGLX`, `nvidia_icd`) |
| 9 | [GSP and GSP-RM](03-architecture/03-gsp-and-gsp-rm.md) | FWSEC/Booter & SEC2 COT v2 boot, sysmem msgq, `CONTINUATION_RECORD`, dual-mode server/client |
| 10 | [UVM: Unified Memory in the Guest](03-architecture/04-uvm.md) | Registration, channel manager, tracking semaphores, page trees |
| 11 | [GMMU, AMAPlib, HALs, Runlists, and GR](03-architecture/05-gmmu-amap-hal-gr.md) | Turing VER2 (4-level 49-bit) & Blackwell VER3 (5-level 57-bit), 2 MiB huge leaves, `CA6F`, BAR1 GMMU |
| 12 | [The Host Module and the Hybrid Model](03-architecture/06-host-module-and-hybrid-model.md) | `vgsp.ko` code map, GDDR6 PMA coherence, `bar1_mmu.c`, `mdev_compat.c` |
| 13 | [Driver Lifecycle Field Guide](03-architecture/07-driver-lifecycle-field-guide.md) | Observed boot-to-CUDA RPC & control IDs, log signatures |
| 14 | [Physical GPU Integration](03-architecture/08-physical-gpu-integration.md) | Physical claim, P0 boost / Tegra BPMP, GDDR6 PMA, clean suspend/rebind |
| 15 | [Physical Backend Guest Wiring](03-architecture/11-physical-backend-guest-wiring.md) | Connecting guest emulation to the live physical GSP-RM session |
| 16 | [The vGSP Execution Plane (vEP)](03-architecture/13-vexecution-plane.md) | Verbatim GR0/CE lanes, pinned USERD/GPFIFO/PT fast paths, 64-deep pipelining |
| 17 | [Multi-Tenant GMMU Protection](03-architecture/14-multi-tenant-gmmu-protection.md) | Per-VM & per-tenant isolation design, PagedAttention / KV-cache separation |
| 17a | [Open KV Cache GPU isolation profile](03-architecture/17-vllm-fort-interface-contract.md) | Experimental direct control ABI for connector providers: host ioctl, guest PCI transport, GB10 guards and limitations |
| 18 | [P2PDMA, DMA-BUF, and RoCE RDMA](03-architecture/15-p2pdma-and-roce-rdma.md) | Dual-rail VFIO ConnectX-7 RoCE (`216.85 Gb/s`), 2 MiB THP shared RAM, unified-memory vs. discrete `dma-buf`/P2PDMA |
| 19 | [High-IOPS Virtual Storage (`vhost-blk-uring`)](03-architecture/16-vhost-blk-uring-storage.md) | Zero-coroutine multi-queue `io_uring` `vhost-user-blk` daemon (`tools/vhost-blk-uring`, `a224386c`) & `vgsp.ko` scheduling |
| 20 | [Host VF Acceleration (Deferred Future Goal)](03-architecture/12-host-vf-acceleration-future-goal.md) | Deferred research record (not on active critical path) |

### Implementation Reality, Operations, Portability & Developers
| # | Document | Focus |
|---|---|---|
| 20 | [Known-Knowns and Known-Unknowns](04-implementation/01-known-knowns-and-unknowns.md) | Verified ground truth vs. open engineering frontiers |
| 21 | [Practical Challenges and Adversarial Interoperability](04-implementation/02-practical-challenges-and-adversarial-interop.md) | Clean-room no-patch discipline and version survival |
| 22 | [The Execution Frontier](04-implementation/03-execution-frontier.md) | Compute & graphics execution chain, observables, open frontiers |
| 23 | [Real-Render Walls (Historical Ledger)](04-implementation/04-real-render-walls.md) | Measured Vulkan/Xorg wall ledger (resolved Dec 3–7; kept as engineering record) |
| 24 | [Graphics Execution Plan](04-implementation/05-graphics-execution-plan.md) | M-GL milestone ladder (M-GL1..4/6 met; multi-tenant M-GL5 open) |
| 25 | [Performance, Correctness, and Security Evaluation](05-operations/01-performance-correctness-security.md) | Five-rung ladder, A/B methodology, verified TU104 & GB10 benchmarks, threat model |
| 26 | [Debugging and Maintenance Workflows](05-operations/02-debugging-and-maintenance-workflows.md) | Captures, telemetry, gdbstub, firmware/driver/HW upgrade playbooks |
| 27 | [risc-v-gsp-rm-debugger Overview](05-operations/03-risc-v-gsp-rm-vm.md) & [User Guide](05-operations/04-risc-v-gsp-rm-debugger-user-guide.md) | Host-side RISC-V firmware runtime workbench (dev-only) |
| 28 | [GPUBreach-Class Audit](05-operations/05-gpubreach-audit.md) | Threat model & host-boundary security audit |
| 29 | [Guest Frame Path, Looking Glass & Host Display](05-operations/06-guest-frame-path-and-looking-glass.md) & [Host `graphical.target` Guide](05-operations/08-graphical-target-looking-glass.md) | Zero-copy BAR1 capture, Looking Glass KVMFR, Intel-only host display |
| 30 | [Defensive Operations Runbook](RUNBOOK.md) & [Engineering Operations](eng-ops.md) | Incident playbooks, tooling admission rules, Part II live hardware safety |
| 31 | [Hardware and Software Matrix](06-portability/hardware-software-matrix.md), [Device Porting Sequence](06-portability/03-device-validation-and-porting-sequence.md) & [RTX 3090/5090 Testing Guide](06-portability/04-rtx-3090-5090-testing-guide.md) | Reference / Supported / Experimental platforms, porting workflow & 3090/5090 physical bring-up steps |
| 32 | [Developer Onboarding & Standards](07-developers/onboarding-and-standards.md), [Dev Environment](07-developers/02-development-and-analysis-environment.md), [Testing & CI](07-developers/04-testing-and-ci.md) | Contributor pathways, coding rules, test pyramid |
| 33 | [High Assurance Platform + AI and Collaboration](08-ecosystem/high-assurance-platform-ai-and-collaboration.md) | Compartmentalized AI edge architecture & collaboration models |
| 34 | [Glossary and FAQ](09-reference/glossary-and-faq.md) & [Legal and Licensing](09-reference/legal-and-licensing.md) | Terminology, common questions, BSD-3-Clause / GPL-2.0 / CC-BY-4.0 policy |

---

## 5. How Open-IOV Compares

| Property | Proprietary vGPU | VFIO Passthrough | Software / VirGL GPU | **Open-IOV (`vgsp.ko`)** |
|---|---|---|---|---|
| Guest driver | Vendor vGPU build | Stock driver | Paravirt / Mesa | **Unmodified stock NVIDIA driver** |
| Guest CUDA / PyTorch / vLLM | Yes (licensed) | Yes (1 VM only) | No native CUDA | **Yes (bare-metal parity verified)** |
| Guest OpenGL 4.6 / Vulkan 1.4 / Direct3D 11 & 12 | Yes (licensed) | Yes (1 VM only) | Limited / no NV ICD | **Yes (Linux GL/VK/DXVK + Win10 D3D11/12/GL/VK)** |
| Multi-VM GPU sharing | Yes (per-VM fee) | No (1 VM = 1 GPU) | Yes | **Yes (sysfs VRAM quotas, zero-scrub, 2-VM verified)** |
| Host / guest / firmware patches | Vendor stack | None | Guest paravirt driver | **None** |
| License | Commercial / closed | Free | Open | **BSD-3-Clause (kernel GPL-2.0)** |

---

## 6. Authoritative External References

Open-IOV builds strictly atop documented, standardized host and hypervisor
interfaces:

* **Linux Kernel:** [VFIO](https://docs.kernel.org/driver-api/vfio.html) · [VFIO Mediated Devices (`mdev`)](https://docs.kernel.org/driver-api/vfio-mediated-device.html) · [IOMMUFD](https://docs.kernel.org/userspace-api/iommufd.html) · [PCI P2PDMA](https://docs.kernel.org/driver-api/pci/p2pdma.html) · [DMA-BUF](https://docs.kernel.org/driver-api/dma-buf.html) · [KVM API](https://docs.kernel.org/virt/kvm/api.html) · [`io_uring`](https://docs.kernel.org/userspace-api/io_uring.html) · [Transparent Huge Pages](https://docs.kernel.org/admin-guide/mm/transhuge.html) · [Kernel Module Signing](https://docs.kernel.org/admin-guide/module-signing.html)
* **QEMU:** [QEMU System Documentation](https://www.qemu.org/docs/master/) · [`vhost-user` Protocol](https://www.qemu.org/docs/master/interop/vhost-user.html) · [IVSHMEM](https://www.qemu.org/docs/master/system/devices/ivshmem.html) · [QMP Reference](https://www.qemu.org/docs/master/interop/qemu-qmp-ref.html)
* **Xen Project:** [Xen Documentation](https://xenbits.xen.org/docs/) · [Xen Grant Tables](https://wiki.xenproject.org/wiki/Grant_Table) · [Xen Event Channels](https://wiki.xenproject.org/wiki/Event_Channel_Internals) · [Xen PCI Passthrough](https://wiki.xenproject.org/wiki/Xen_PCI_Passthrough)
* **NVIDIA:** [Open GPU Kernel Modules](https://github.com/NVIDIA/open-gpu-kernel-modules) · [CUDA Driver & Runtime Documentation](https://docs.nvidia.com/cuda/) · [GPUDirect RDMA](https://docs.nvidia.com/cuda/gpudirect-rdma/)

---

## 7. License

Open-IOV is **BSD 3-Clause** ([`../LICENSE`](../LICENSE)) for userspace
libraries, tools, scripts, and configuration, **GPL-2.0** for Linux kernel
modules (`kernel/**`), and **CC-BY-4.0** for published wiki documentation on
[open-iov.org](https://open-iov.org/). See
[`09-reference/legal-and-licensing.md`](09-reference/legal-and-licensing.md).
