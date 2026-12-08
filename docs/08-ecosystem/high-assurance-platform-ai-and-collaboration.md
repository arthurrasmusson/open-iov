# High Assurance Platform + AI and Collaboration

> **High Assurance Platform + AI:** a concrete, buildable compartmentalized
> architecture that Open-IOV exists to enable, and how we collaborate across
> open-source communities, hypervisor maintainers, AI infrastructure teams,
> hardware vendors, and commercial partners.

Status: **2026-12-08 (`master @ a224386c`)** - GPU execution inside isolated
Linux VMs is now proven end to end at bare-metal parity across both x86_64
Turing (`TU104`) and aarch64 Blackwell (`DGX Spark GB10`), including 2-node
`DeepSeek-V4.1-Flash-1017` (`TP=2`) inference. Multi-tenant enforcement,
adversarial hardening, Xen/Qubes transports, and TrenchBoot attestation are the
next platform milestones.

---

## 1. Motivation

An autonomous AI agent harness (coding agents, browser/computer-use agents,
tool-calling orchestrators) is an **untrusted, capability-constrained
workload**: it executes generated code, parses untrusted network inputs, and
holds working credentials. Meanwhile, local model servers hold proprietary
weights, user context, and KV caches that must not leak to compromised agent
processes or external cloud endpoints.

**High Assurance Platform + AI** defines a compartmentalized deployment model
where:

* **Inference runs locally**, inside its own hardware-isolated VM backed by a
  real GPU (`vgsp.ko` mdev);
* **Agents run in their own VMs**, strictly separated from model weights, KV
  caches, and user desktop data;
* **Infrastructure and user VMs** (desktop, networking, storage) run in
  separate compartments, receiving GPU acceleration only where policy permits;
* **The platform boot chain is attestable** (via measured boot / TrenchBoot) so
  workloads and remote parties can verify platform integrity;
* **Nothing in the stack requires vendor forks or patches**: stock NVIDIA
  drivers, stock vLLM/SGLang/TensorRT-LLM servers, and unmodified hypervisors.

Open-IOV (`vgsp.ko`) is the independent GPU virtualization IP block inside this
architecture.

---

## 2. Architecture

```
┌──────────────────────────────────────────────────────────────────────────┐
│ HIGH ASSURANCE NODE: One or More GPUs, Hardware-Isolated Compartments   │
│                                                                          │
│  ┌─────────────────┐     ┌──────────────────┐    ┌───────────────────┐   │
│  │ Agent VM(s)     │     │ Inference VM     │    │ Desktop / Infra   │   │
│  │ capability-     │────▶│ vLLM / SGLang /  │    │ desktop, net,     │   │
│  │ constrained     │ MAC │ TensorRT-LLM     │    │ storage VMs       │   │
│  │ untrusted code  │ API │ Open-IOV vgsp    │    │ optional vGPU     │   │
│  │                 │     │ (96–103% BM)     │    │ via Open-IOV      │   │
│  └─────────────────┘     └────────┬─────────┘    └───────────────────┘   │
│                                   │                                      │
│  ┌────────────────────────────────┴───────────────────────────────────┐  │
│  │ Hypervisor: KVM/VFIO today · Xen + Argo/OpenXT / Qubes OS Air      │  │
│  │  • Platform IOMMU / ARM SMMUv3 per-VM DMA isolation                │  │
│  │  • Flask-XSM / HMX mandatory access control (Xen/OpenXT target)    │  │
│  │  • TrenchBoot measured boot: firmware → hypervisor → OS            │  │
│  │  • Open-IOV vgsp.ko: per-VM mdev, disjoint GMMU PDBs & TSGs        │  │
│  └────────────────────────────────────────────────────────────────────┘  │
└──────────────────────────────────────────────────────────────────────────┘
```

### 2.1 Roles and Trust Boundaries

| Component | Trust Level | Isolation Mechanism |
|---|---|---|
| **Agent VM** | Untrusted | KVM/Xen CPU + Stage-2/EPT memory isolation; MAC-controlled inference API only |
| **Inference VM** | High (holds weights & KV cache) | Dedicated mdev, disjoint host GMMU page directory (PDB), IOMMU/SMMU DMA containment |
| **GPU-Owning Relay Domain** (Xen optional) | High | Owns physical PCIe GPU (`xen-pci`), serves mediated vGPUs to peer domains |
| **Desktop / Infra VMs** | Medium | Optional OpenGL/Vulkan/CUDA mdev; zero visibility into inference VM weights or KV cache |
| **Hypervisor** | TCB | KVM/QEMU today; Xen + Argo/OpenXT / Qubes OS Air targets |
| **Open-IOV (`vgsp.ko`)** | TCB-adjacent | Fail-closed validation boundary; undergoing security hardening & formal audit roadmap |

### 2.2 Data Flow & Multi-Node Scale

1. An agent VM submits an inference request to the Inference VM over a local,
   policy-controlled channel (never leaving the node if egress is disabled).
2. Unmodified vLLM / SGLang / TensorRT-LLM inside the Inference VM executes
   prefill and decode on physical silicon through `vgsp.ko`, keeping KV-cache
   connectors (such as LMCache or Inferra) intact.
3. For multi-node serving (validated on 2× DGX Spark running
   `DeepSeek-V4.1-Flash-1017` `TP=2`), peer Inference VMs communicate over
   VFIO-assigned ConnectX-7 RoCE at 100% bare-metal line rate (`216.85 Gb/s`)
   and read disk-backed model tables via `vhost-blk-uring` at up to `351k`
   random 4 KiB IOPS: see
   [`../03-architecture/15-p2pdma-and-roce-rdma.md`](../03-architecture/15-p2pdma-and-roce-rdma.md) and [`../03-architecture/16-vhost-blk-uring-storage.md`](../03-architecture/16-vhost-blk-uring-storage.md).

---

## 3. Why This Requires Open-IOV

* **Discrete PCIe passthrough** locks an entire GPU to a single VM: unable to
  serve an inference VM alongside a desktop or secondary agent compartment.
* **Container/process sharing** shares a single host kernel and NVIDIA driver
  instance: failing VM-level threat models against untrusted agent code.
* **Proprietary vGPU stacks** are closed-source, per-VM licensed, and cannot be
  independently audited or shipped inside sovereign open-source platforms.
* **Software / VirGL emulation** lacks native CUDA, PyTorch, and full-speed
  NVIDIA Vulkan/OpenGL execution.

---

## 4. Platform Roadmap (2026-12-08)

| Milestone | Status | Notes |
|---|---|---|
| Bare-metal-class CUDA, PyTorch, vLLM, OpenGL 4.6 & Vulkan 1.4 in isolated Linux VMs | ✅ **Live** (`2026-12-05`..`08`) | Validated on x86_64 Turing (`570.144`) and aarch64 Blackwell GB10 (`580.196.07`), including 2× DGX Spark `DeepSeek-V4.1-Flash` `TP=2` at 96%–103% BM prefill & 113%–144% BM decode |
| Security hardening & adversarial fuzzing of host/guest boundary | 🟡 **Active** | RPC/pushbuffer/GMMU fuzzing, strict channel-reset fault containment, formal audit |
| Hard multi-tenant VRAM quotas, fair-share GPU scheduling & per-tenant KV-cache isolation | 🟡 **Active** | Multi-mdev coexistence works; strict enforcement design in [`../03-architecture/14-multi-tenant-gmmu-protection.md`](../03-architecture/14-multi-tenant-gmmu-protection.md) |
| Windows WDDM / DirectX guests | 🔴 **Target (next)** | Unmodified `nvlddmkm.sys` bring-up |
| Xen / OpenXT (Argo) / Qubes OS Air transport backends | 🔴 **Planned** | Transport layer is deliberately isolated from emulation core |
| Measured boot-to-inference chain (TrenchBoot) | 🔴 **Planned** | End-to-end platform attestation |

---

## 5. Collaboration Models

* **Open-source hypervisor & OS projects:** Adopt BSD-3-Clause code directly
  (kernel modules GPL-2.0). Bring your transport, IRQ, and MAC policy
  requirements (Xen grant tables/event channels, Qubes Air, OpenXT Argo, Cloud
  Hypervisor) as upstream design inputs.
* **AI infrastructure & inference teams:** Build and benchmark isolated vLLM,
  SGLang, TensorRT-LLM, and KV-connector deployments on `vgsp.ko` +
  `vhost-blk-uring`.
* **Commercial partners & integrators:** Ship Open-IOV in products with zero
  license fees or restrictive CLAs, sponsor specific GPU/driver-version support,
  or co-develop upstream.
* **Hardware vendors:** Nothing is required from you; test hardware and public
  traces accelerate profile verification.
* **Security researchers & auditors:** Our attack surface and audit notes
  ([`../05-operations/05-gpubreach-audit.md`](../05-operations/05-gpubreach-audit.md))
  are public. Break the boundary and help harden it: findings and fixes are
  published with full credit.

---

## 6. Ecosystem Relationships

| Project | Role & Link |
|---|---|
| **[KVM](https://docs.kernel.org/virt/kvm/api.html) + [QEMU](https://www.qemu.org/docs/master/) + [VFIO](https://docs.kernel.org/driver-api/vfio.html)** | Reference hypervisor & transport stack today |
| **[Xen Project](https://xenbits.xen.org/docs/)** | Target type-1 hypervisor (`xen-pci`, Grant Tables, Event Channels) |
| **[Qubes OS](https://www.qubes-os.org/doc/) / Qubes Air** | Security-by-compartmentalization; Open-IOV enables per-compartment GPU compute |
| **[OpenXT](https://openxt.org/) / Argo** | Hypervisor-mediated exchange (HMX) & Flask-XSM mandatory access control |
| **[TrenchBoot](https://trenchboot.org/)** | Measured/attested boot from firmware through hypervisor to OS |
| **[Looking Glass (KVMFR / LGMP)](https://looking-glass.io/)** | Zero-copy shared-memory host display presentation |
| **[vLLM](https://docs.vllm.ai/) / [SGLang](https://docs.sglang.ai/) / [TensorRT-LLM](https://nvidia.github.io/TensorRT-LLM/)** | Unmodified inference servers isolated cleanly inside Open-IOV VMs |
| **[luke/open-iov-3090-rs](https://github.com/luke/open-iov-3090-rs)** | Community Rust fork adding NVIDIA RTX 3090 (Ampere GA102) support |

See [`../../CONTRIBUTING.md`](../../CONTRIBUTING.md) and
[`../07-developers/onboarding-and-standards.md`](../07-developers/onboarding-and-standards.md)
to join the engineering effort.
