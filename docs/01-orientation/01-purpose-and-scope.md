# Purpose and Scope

> Read this first. It defines what Open-IOV is for, what it is not for, and how
> we will judge whether we are succeeding.

## 1. Mission

**Make NVIDIA GPUs fully virtualizable, by anyone, for any hypervisor, without
modifying NVIDIA software, firmware or hardware.**

Concretely, Open-IOV builds an independent, maintained IP block that:

* presents a virtual NVIDIA GPU to a guest operating system,
* lets the guest run the **stock NVIDIA driver** (Linux and Windows),
* supports **compute (CUDA)** first, then **3D graphics** and **video**,
* runs on ordinary NVIDIA GPUs already deployed in the field,
* isolates guests from each other and from the host,
* and does not require a license key, a proprietary host service, a patched
  guest driver, or a specific hypervisor.

## 2. What problem are we solving?

Today there are four ways to use an NVIDIA GPU with virtual machines, and all
of them have a hard limitation:

| Approach | Limitation |
|---|---|
| Discrete device assignment (VFIO passthrough) | One GPU per VM. Complex, fragile for laptops and consumer PCs. No sharing. |
| NVIDIA proprietary vGPU | Requires a license. Requires a vendor host stack. Driver-version locked. Windows/Linux only where the vendor ships builds. |
| Software emulation of a GPU (e.g. QEMU's virtual GPUs, virgl) | No real CUDA. No real 3D performance. Not usable for AI. |
| Cloud-only inference | Needs an external service. Unacceptable for secure edge, offline, or private data. |

Open-IOV occupies the gap: **real GPU acceleration, multiple VMs, stock
drivers, no license.**

## 3. Scope

### In scope

* **Host-side virtualization of NVIDIA GPUs** for Linux hosts via VFIO/mdev
  (KVM now; Xen and others later), as a self-contained kernel module plus a
  small userspace library.
* **Full guest-visible device emulation**: PCI configuration space, BARs
  (MMIO register space, VRAM aperture, instance memory), MSI-X, doorbells,
  power management stubs.
* **GSP and GSP-RM interface emulation**: firmware boot handshake, message
  queues, RPC transport, resource-manager controls, object model, event
  channels, and the pieces of the hosted resource manager the guest depends on.
* **A memory model** that connects guest GPU address spaces to real GPU memory
  and to guest system memory, including page tables and fault handling.
* **Compute forwarding**: taking the work the guest submits (channels, push
  buffers, runlists, compute commands) and executing it on the physical GPU in
  a way that is correct, isolated and fast.
* **Graphics and video forwarding** (later phase, same architecture).
* **Guest support**: Linux (x86_64 and aarch64) and Windows (x86_64).
* **Host support**: Linux (`x86_64` Turing and `aarch64` Blackwell GB10 live today), KVM/VFIO today, Xen/Argo/OpenXT/Qubes OS Air on the roadmap.
* **Hardware portability**: Turing (`TU104`, Reference) and Blackwell SoC (`GB10 / GB20B`, Supported) today; community RTX 3090 Ampere fork (`luke/open-iov-3090-rs`); Ampere, Ada Lovelace, Hopper, and Grace-Blackwell targets via an evolving profile/adaptation layer.

### Out of scope (non-goals)

* **Replacing bare-metal datacenter continuous batching where VM boundaries are unnecessary.** Bare-metal vLLM/SGLang continuous batching remains the default for single-trust-domain centralized clusters. Open-IOV serves workloads that require **hardware-enforced VM isolation** alongside near-native GPU acceleration: AI-agent compartments, multi-tenant inference isolation, Linux/Windows desktop and workstation compute, and multi-node virtualized serving (where 2× DGX Spark DeepSeek-V4.1-Flash `TP=2` now runs at 96%–103% of bare-metal prefill and 113%–144% of bare-metal decode).
* **Forking or patching the NVIDIA driver**, in guest or host.
* **Forking or patching GPU firmware.**
* **Forking or patching hypervisors** (QEMU, KVM, Xen, Argo, OpenXT, ...) to
  make the device work.
* **Anti-cheat / DRM circumvention**, cloud-gaming-specifically defeating
  vendor licensing checks for their own products. We interoperate; we do not
  counterfeit. (We do not need a license for *our* device, because it is our
  device.)
* **Emulating GPU instruction execution in software.** Software emulation of
  CUDA kernels is 100–1000× too slow; work must run on real silicon.

## 4. Value

For **users**: GPU acceleration in VMs on hardware you own, with no per-VM fee,
on Windows and Linux, across generations of GPUs.

For **integrators and hypervisor projects**: a GPU component that behaves like
any other virtual device, enabling security models that were previously
impossible (see **High Assurance Platform + AI** in
[`../08-ecosystem/high-assurance-platform-ai-and-collaboration.md`](../08-ecosystem/high-assurance-platform-ai-and-collaboration.md)).

For **the wider ecosystem**: an independent, permissively licensed
implementation of a previously single-vendor interface, with public
documentation of the protocol, the firmware and the architecture: a public
good that outlives any one vendor's product decisions.

## 5. Model of multi-tenancy

Open-IOV is built for **multiple independent tenants on one GPU**:

* Each VM gets its own mediated device instance (mdev) and its own
  guest-visible GPU.
* Memory is isolated by the platform IOMMU: a tenant's device can only reach
  *that tenant's* memory.
* Interrupts are delivered per instance; no shared vectors.
* The host module holds no tenant-secret state; everything is per-VM.
* Scheduling between tenants is explicit policy (time-sliced now; MIG-backed
  partitioning later where hardware supports it).
* The security posture is *fail closed*: if the isolation assumptions cannot be
  verified at run time, the device refuses to start.

How this is enforced and audited is documented in
[`../05-operations/01-performance-correctness-security.md`](../05-operations/01-performance-correctness-security.md).

## 6. How we judge success

We evaluate the project on five axes; each has a dedicated methodology
document:

1. **Initialization**: the guest driver loads, probes, and initializes to the
   same point it does on bare metal: `nvidia-smi`, CUDA runtime, `cuInit`,
   context creation, module load.
2. **Runtime** - the guest *runs* real work: CUDA kernels with correct results,
   OpenGL/Vulkan rendering, encode/decode; repeated, sustained, resilient.
3. **Interoperability** - no changes required anywhere: guest driver builds,
   host driver builds, firmware, hypervisor, device model software. Both host
   and guest firmware interfaces are honored.
4. **Stability** - crash-free under stress: start/stop cycles, VM kill, guest
   driver reload, host driver reload, suspend/resume, migration.
5. **Performance and security**: within an agreed factor of native for the
   supported cases, with isolation that survives adversarial review.

## 7. Where we are, and where we need improvement (2026-12-08)

* **Working today (`master @ a224386c`)**:
  * **Dual-architecture host & guest support:** Reference `x86_64` Turing TU104
    (Linux `6.8`, stock guest `570.144`) and Supported `aarch64` Blackwell GB10
    / DGX Spark SM 12.1 (Linux `7.0` via in-module `mdev_compat.c`, MOK-signed,
    stock guest `580.196.07`).
  * **Real physical memory & clocks:** Host demand-paged BAR1 GMMU
    (`kernel/bar1_mmu.c`), coherent host PMA physical **GDDR6 VRAM** on Turing
    (`300.6 GB/s`), 5-level 57-bit Blackwell **GMMU v3** with 2 MiB `PD0.big`
    huge-leaf PTEs and ARM SMMUv3 `sg_table` up to 128 GiB on GB10, P0 boost
    clocks (`PERF_BOOST_SET_2X` / Tegra BPMP), and clean 11–229 ms GSP-RM
    suspend/hand-back to the stock host `nvidia` driver.
  * **Verbatim compute & 3D graphics:** 28 GR0 / 32 CE hardware lanes, shared
    host TSGs, 64-deep GB10B pipelining, and zero-`vfio_dma_rw` pinned hot
    paths delivering 15/15 CUDA 12.8 PASS, PyTorch (`21.79 TFLOPS` TU104 /
    `67.3 TFLOPS` FP8 GB10), vLLM CUDA Graphs (`104/439 tok/s` TU104), OpenGL
    4.6 (`~244 FPS` DOOM TU104 / `glmark2` 1,556 GB10), Vulkan 1.4 (`~89 FPS`
    DOOM TU104 / `vkmark` 1,204 GB10), Half-Life 2 DXVK-Native (`93–114 FPS`),
    zero-copy 1080p60 virtual display capture, and simultaneous 3D + compute
    coexistence with zero faults.
  * **Multi-node inference & high-IOPS virtual storage:** 2× DGX Spark
    `DeepSeek-V4.1-Flash-1017` (`TP=2`) over VFIO dual-rail ConnectX-7 RoCE
    (`216.85 Gb/s`) + `tools/vhost-blk-uring` (`179k–351k` random 4 KiB IOPS)
    achieving 96%–103% of bare-metal prefill and 113%–144% of bare-metal decode.
* **Needs improvement (active frontiers)**:
  * **Security & adversarial hardening** before untrusted multi-tenant
    production (RPC/pushbuffer/GMMU fuzzing, strict fault containment and
    channel-reset recovery, formal security audit).
  * **Strict multi-tenant enforcement** (hard concurrent VRAM quotas, fair-share
    GPU scheduling, and complete multi-tenant GMMU policy enforcement across
    simultaneous VMs).
  * **Discrete-VRAM `dma-buf` / PCI P2PDMA export** (`CU_DEVICE_ATTRIBUTE_DMA_BUF_SUPPORTED`
    is currently `0`; unified-memory RoCE already runs at 100% bare metal).
  * **Windows WDDM / DirectX guests**, **non-KVM hypervisor transports**
    (Xen, Qubes OS Air, OpenXT/Argo), **NVENC/NVDEC video**, and **broader GPU
    profiles** (Ampere, Ada, Hopper, Blackwell).
  Each gap is tracked in
  [`../04-implementation/01-known-knowns-and-unknowns.md`](../04-implementation/01-known-knowns-and-unknowns.md)
  and [`../04-implementation/03-execution-frontier.md`](../04-implementation/03-execution-frontier.md).

## 8. Guiding principles

1. **Own the interface, not a snapshot of it.** Every emulated interface is
   described by a version-agnostic model plus per-version configuration; new
   versions are added by measurement, not by rewriting.
2. **Emulate the interface, pass through the work.** Anything that must be fast
   runs on real hardware; everything the guest can observe is virtual.
3. **No patches anywhere.** If a change is needed in someone else's software,
   firmware or hardware, our design is wrong.
4. **Make the invisible visible.** Instrument everything; keep
   `dmesg`-readable telemetry for every decision the emulation makes.
5. **Fail closed, fail loudly.** Isolation failures stop the device; protocol
   surprises are logged with enough context to reproduce them.
6. **Document for the next person.** A feature is not done until a newcomer can
   understand and maintain it from these docs alone.
7. **Permissive and portable by design** (BSD-3-Clause): adoption is a feature.
