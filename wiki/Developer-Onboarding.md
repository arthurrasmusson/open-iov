# Developer Onboarding and Contributing

> **Welcome, contributors.** Open-IOV is an independent, permissively licensed
> systems project spanning Linux kernel development (`VFIO`/`mdev`/MMU), GPU
> architectures (Turing & Blackwell), firmware reverse engineering, AI
> inference infrastructure, and high-assurance virtualization. This page is
> your fast, practical on-ramp from first clone to merged pull request.
> Canonical sources: [`../CONTRIBUTING.md`](../CONTRIBUTING.md) and
> [`../docs/07-developers/onboarding-and-standards.md`](../docs/07-developers/onboarding-and-standards.md).

Status: **2026-12-08 (`master @ a224386c`)**.

---

## 1. Ten-Minute First Build & Verification

You do **not** need a physical GPU or root access to build `vgsp.ko`, run the
rootless regression suite, or experiment with `risc-v-gsp-rm-debugger`:

```bash
# Clone from GitHub or the self-hosted cgit mirror:
git clone https://github.com/arthurrasmusson/open-iov.git
# Mirror: git clone https://git.vgpu.io/open-iov.git
cd open-iov

# Build host kernel module (x86_64 Linux 6.8 native mdev OR aarch64 Linux 7.0 mdev_compat)
make kernel

# Build userspace management library & host regression tests
make userspace

# Run rootless static + unit acceptance suite (32/32 assertions)
make test-fast

# Optional: build zero-coroutine io_uring vhost-user-blk daemon
make -C tools/vhost-blk-uring
```

---

## 2. Where You Can Make Immediate Impact

| Discipline | Starting Files & Docs | High-Value Open Contributions |
|---|---|---|
| **Kernel & Security Hardening** | `kernel/gsp_rm_emulation.c`, `kernel/gsp_phys_verbatim.c`, [`../docs/05-operations/05-gpubreach-audit.md`](../docs/05-operations/05-gpubreach-audit.md) | Adversarial fuzzing of guest GSP-RM RPCs, pushbuffer sanitizers, and GMMU page-table mirrors; strict fault containment & per-channel reset recovery |
| **MMU & Multi-Tenancy** | `kernel/bar1_mmu.c`, [`GMMU-Multi-Tenant-Protection.md`](GMMU-Multi-Tenant-Protection.md) | Hard concurrent VRAM quotas, fair-share cross-VM GPU scheduling, two-VM contention benchmarks, KV-cache / PagedAttention partitioning |
| **GPU & Driver Porting** | [`Hardware-Software-Matrix.md`](Hardware-Software-Matrix.md), [`../docs/06-portability/03-device-validation-and-porting-sequence.md`](../docs/06-portability/03-device-validation-and-porting-sequence.md) | Bringing up Ampere (`GA102`/`GA104`), Ada Lovelace (`AD102`), Hopper (`GH100`), Grace-Blackwell (`GB200`/`GB300`), and wiring runtime YAML profile loading |
| **Windows Guests & DirectX** | [`DirectX.md`](DirectX.md), `kernel/bar_emulation.c` | Unmodified Windows WDDM `nvlddmkm.sys` bring-up, VBIOS/ROM provisioning, DirectX 11/12 validation |
| **P2PDMA, RDMA & AI Infrastructure** | [`P2PDMA-and-RoCE-RDMA.md`](P2PDMA-and-RoCE-RDMA.md), [`Vhost-Blk-Uring-Storage.md`](Vhost-Blk-Uring-Storage.md), `tools/vhost-blk-uring/` | Guest `CU_DEVICE_ATTRIBUTE_DMA_BUF_SUPPORTED=1` for discrete-VRAM PCI P2PDMA / `ibv_reg_dmabuf_mr`; vLLM/SGLang/TensorRT-LLM & `io_uring` benchmark automation |
| **Hypervisor Transports** | `kernel/main.c`, `kernel/mdev_compat.c`, [`Virtual-IO-Internals.md`](Virtual-IO-Internals.md) | Xen (`xen-pci` + Grant Tables + Event Channels), Qubes OS Air, OpenXT Argo, Cloud Hypervisor / crosvm validation |
| **Firmware Runtime Tooling** | [`Riscv-GSP-RM-Debugger.md`](Riscv-GSP-RM-Debugger.md) | Advancing the standalone GSP simulator boot ladder (`B3`/`B4`), new-version triage automation |
| **Documentation & Testing** | `docs/`, `wiki/`, `tests/acceptance/`, `wiki/diagrams/` | Hardware reports, PlantUML diagrams (`make -C wiki/diagrams`), regression tests (`userspace/tests/test_vgsp_regressions.c`) |

---

## 3. Branching, Testing & Zero-Regression Merge Rules

Every contribution follows the workflow defined in [`../CONTRIBUTING.md`](../CONTRIBUTING.md):

1. **Feature branches only:** Branch from up-to-date `master` (`feat/<topic>`,
   `fix/<topic>`, `docs/<topic>`). Never push experimental commits directly to
   `master` or `rc/*`.
2. **No patches anywhere:** Guest drivers, host drivers, GPU firmware, and
   hypervisors stay 100% unmodified. Pure `-vga none` anti-fallback discipline
   applies to all live verification.
3. **Tests with every change:**
   * `make kernel`, `make userspace`, and `make test-fast` (32/32 assertions)
     must pass with zero new warnings.
   * Bug fixes add a regression check; performance optimizations include an
     apples-to-apples A/B benchmark (same host, same guest, same workload).
   * Compute changes must not regress OpenGL/Vulkan/virtual display; graphics
     changes must not regress CUDA/UVM/PyTorch/vLLM.
4. **Live physical-backend safety:** Follow
   [`../docs/eng-ops.md`](../docs/eng-ops.md) (Part II): supervised cycles
   only, verify clean GSP-RM suspend & host `nvidia` rebind, never enable
   `gsp_phys_repower`.
5. **Clean-room discipline & licensing:** Commit only original code,
   observations, layouts, and measured evidence. Never commit vendor firmware
   blobs, decompiled dumps, or VM disk images. Kernel code (`kernel/**`) uses
   `SPDX-License-Identifier: GPL-2.0`; userspace, tools, and scripts use
   `SPDX-License-Identifier: BSD-3-Clause`.

---

## 4. Key Kernel Engineering Invariants

Learned directly from real hardware bugs and enforced in code review:

* **Never call `virt_to_phys()` on `vmalloc`/`ioremap` memory:** Always use
  `is_vmalloc_addr() ? vmalloc_to_pfn() : virt_to_phys() >> PAGE_SHIFT`
  (`nv_vgpu_mmap_virt_to_pfn`).
* **Never call `vfio_dma_rw()` inside `vm_ops->fault` or under BAR1/verbatim
  locks:** Preserve the strict acyclic lock DAG documented in
  `kernel/bar1_mmu.c` and [`Host-Module.md`](Host-Module.md).
* **Always use `dma_addr_t` for DMA/IOVA addresses:** Never truncate to `u32`
  (ARM SMMUv3 and x86_64 IOMMU IOVAs routinely exceed 4 GiB).
* **Balance every reference count and unwind every init path:** Unbalanced
  `pci_dev_get`, `eventfd_ctx_fdget`, `vfio_pin_pages`, or kthread handles
  wedge `rmmod vgsp`.
* **Document *why* alongside hardware quirks:** Record the exact observed
  driver/firmware version and date next to any vendor-internal offset or
  workaround.

---

## 5. Community & Communication Channels

* **GitHub (PRs, issues, discussions):** [github.com/arthurrasmusson/open-iov](https://github.com/arthurrasmusson/open-iov)
* **Self-hosted Git Mirror:** [git.vgpu.io/open-iov.git](https://git.vgpu.io/open-iov.git/)
* **Discord:** [Open-IOV Discord](https://discord.gg/Rb9K9DYxKK)
* **Ecosystem & Community Forks:** [`Projects.md`](Projects.md) (including Luke Hubbard's Rust RTX 3090 fork)
* **Documentation Standards & Testing:** [`../docs/07-developers/onboarding-and-standards.md`](../docs/07-developers/onboarding-and-standards.md) · [`../docs/07-developers/04-testing-and-ci.md`](../docs/07-developers/04-testing-and-ci.md)
