# Contributing to Open-IOV

Thank you for contributing to **Open-IOV** (`vgsp.ko` and supporting tooling).
Open-IOV is transitioning toward a **stabilizing primary branch (`master`)**
with upcoming **release-candidate (`rc/*`) stabilization branches**. Protecting
working graphics and compute functionality while pushing performance toward
native hardware capability requires disciplined branching, testing, and review.

> **Core rule:** All feature, performance, and bug-fix development happens in
> **feature branches** — never directly on `master` or an `rc/*` branch. Every
> change must add or update automated tests and pass **both** graphics and
> compute regression gates before merging.

---

## 1. Branching and Stabilization Model

| Branch pattern | Purpose | Merge policy |
|---|---|---|
| `master` | **Stabilizing integration branch.** Always buildable, clean, and verified across graphics + compute. | Merge only from reviewed feature/fix branches after all existing and new tests pass with zero regressions. No direct experimental commits. |
| `rc/<version>` | **Release-candidate stabilization branches** cut off `master` ahead of tagged releases (e.g. `rc/1.0`). | Bug fixes, stability fixes, and test/doc hardening only. No new features or risky architectural changes. Fixes cherry-picked/merged back to `master`. |
| `feat/<topic>` | New features, performance optimizations, hardware/version support (e.g. `feat/gddr6-vram-backing`, `feat/p0-clocks`). | Branch from latest `master`. Keep commits atomic, include automated tests, pass full regression suite before merge. |
| `fix/<topic>` | Targeted bug fixes and regression fixes. | Branch from `master` (or `rc/<version>` for RC fixes). Include a regression test proving the failure is fixed. |
| `docs/<topic>` | Documentation-only updates. | Branch from `master`. Verify all internal links and public-safety rules. |

### Typical workflow

```bash
# 1. Start from a clean, up-to-date master
git checkout master
git pull --ff-only
git checkout -b feat/<short-descriptive-name>

# 2. Implement in small, logical commits and add/update tests for the change
make kernel userspace
make tests

# 3. Run both graphics and compute verification gates (see Section 2)

# 4. Rebase or merge latest master cleanly, re-verify tests, then merge to master
```

---

## 2. Testing and Merge Gates (Zero Regressions)

Every improvement must preserve **both** graphics and compute APIs on an
**unmodified guest NVIDIA driver** running on **pure Open-IOV `vgsp`** (no
`virtio-vga`, `llvmpipe`, `virgl`, or software-rendering fallbacks).

Before merging a feature branch into `master`, verify:

1. **Build & host tests pass:**
   - `make kernel` builds `kernel/vgsp.ko` cleanly with zero new warnings.
   - `make userspace` and `make tests` pass.
   - Clean module load/unload lifecycle (including WPR2 teardown and host driver
     rebind when exercising the physical backend).
2. **New tests added for your change:**
   - Every bug fix must add a regression check that would have caught the bug.
   - Every performance enhancement must include an A/B measurement (same host,
     same guest, same workload) and a threshold/smoke check in the test suite.
3. **Pure-`vgsp` / anti-fallback check:**
   - Guest `lspci` exposes only the `vgsp` NVIDIA GPU (no virtual GPU fallback),
     `/sys/class/drm` exposes only `nvidia`, `glxinfo -B` reports NVIDIA
     hardware OpenGL, and `vulkaninfo --summary` reports only the discrete
     NVIDIA GPU.
4. **Graphics APIs verified (OpenGL 4.6 + Vulkan 1.4):**
   - Native OpenGL rendering (e.g. `glxinfo`, GZDoom OpenGL >= 60 FPS).
   - Native Vulkan rendering (e.g. `vulkaninfo`, GZDoom Vulkan >= 60 FPS,
     DXVK-Native / Half-Life 2 >= 60 FPS with zero MMU faults and zero
     watchdogs).
5. **Compute APIs verified (CUDA + PyTorch + vLLM):**
   - Full CUDA 12.x battery passes bit-exact (`rc=0`, `bad=0`, `STATUS OK`)
     with zero GPU faults, zero watchdogs, and no startup stalls.
   - PyTorch cuBLAS correctness (`max_abs_err < 1e-3`), FP16 GEMM throughput,
     and memory bandwidth (D2D / H2D / D2H) meet expected hardware ranges.
   - vLLM inference loads promptly and sustains expected token throughput with
     coherent output and zero MMU faults or watchdogs.
6. **Zero regressions across APIs:**
   - A compute optimization must not break OpenGL/Vulkan or virtual display
     capture (`gsp-phys-bar1`).
   - A graphics optimization must not regress CUDA multi-stream execution,
     UVM memory management, or vLLM stability.

See [docs/07-developers/04-testing-and-ci.md](docs/07-developers/04-testing-and-ci.md)
and [docs/05-operations/01-performance-correctness-security.md](docs/05-operations/01-performance-correctness-security.md)
for the detailed verification ladder and metrics.

---

## 3. Coding, Documentation, and Safety Standards

- **Never patch guest drivers or firmware.** All interoperability belongs in
  the host `vgsp.ko` module and clean-room configuration profiles.
- **Guard new behavior cleanly.** Significant architectural changes (memory
  backing, clock management, scheduler/verbatim paths) should expose a clean
  module parameter so A/B measurements and fail-safe bisecting remain trivial.
- **No private or vendor-proprietary material in commits or tracked docs.**
  Describe protocols, register layouts, behaviors, and measured evidence in
  your own words. Never commit firmware binaries, decompiled dumps, VM disk
  images, or local workspace paths. See
  [docs/09-reference/legal-and-licensing.md](docs/09-reference/legal-and-licensing.md).
- **Update documentation with behavior changes.** Every behavioral or
  parameter change must update the corresponding document under `docs/` or
  `wiki/` as part of the same feature branch.
- **Hardware safety on live physical-backend runs.** Follow the supervised
  cycle rules, clean-release checklist, and power-management invariants in
  [docs/eng-ops.md](docs/eng-ops.md) (Part II) and
  [docs/RUNBOOK.md](docs/RUNBOOK.md). Never enable `gsp_phys_repower`.
- **Licensing:** Project code is BSD-3-Clause; kernel modules (`kernel/`) are
  GPL-2.0 (`SPDX-License-Identifier: GPL-2.0`). See [LICENSE](LICENSE).

---

## 4. Essential Reading for Contributors

Read these documents to understand the architecture, engineering practices,
debugging tools, and operational discipline before making substantial changes:

### Orientation & Getting Started
- [docs/README.md](docs/README.md) — Documentation front door, current status,
  and progressive-disclosure reading order.
- [docs/01-orientation/01-purpose-and-scope.md](docs/01-orientation/01-purpose-and-scope.md) —
  Mission, scope, non-goals, multi-tenancy model, and success criteria.
- [docs/02-getting-started/01-install-and-first-run.md](docs/02-getting-started/01-install-and-first-run.md) —
  Build order, load order, guest driver setup, and troubleshooting index.

### Architecture & Implementation
- [docs/03-architecture/01-system-overview.md](docs/03-architecture/01-system-overview.md) —
  System layers and the "emulate the interface, pass through the work" model.
- [docs/03-architecture/03-gsp-and-gsp-rm.md](docs/03-architecture/03-gsp-and-gsp-rm.md) —
  GSP boot handshake, msgq transport, RPC protocol, and client/server split.
- [docs/03-architecture/04-uvm.md](docs/03-architecture/04-uvm.md) —
  UVM registration, channels, semaphores, trackers, and page trees.
- [docs/03-architecture/05-gmmu-amap-hal-gr.md](docs/03-architecture/05-gmmu-amap-hal-gr.md) —
  GMMU page tables/PTE encoding, channels, GPFIFO, USERD, GR, and CE engines.
- [docs/03-architecture/06-host-module-and-hybrid-model.md](docs/03-architecture/06-host-module-and-hybrid-model.md) —
  `vgsp.ko` subsystems, BAR shadows, memory model, and module parameters.
- [docs/03-architecture/07-driver-lifecycle-field-guide.md](docs/03-architecture/07-driver-lifecycle-field-guide.md) —
  Observed guest driver init sequence, RPC/control IDs, and log signatures.
- [docs/03-architecture/08-physical-gpu-integration.md](docs/03-architecture/08-physical-gpu-integration.md)
  and [docs/03-architecture/11-physical-backend-guest-wiring.md](docs/03-architecture/11-physical-backend-guest-wiring.md) —
  Physical GPU claim/boot lifecycle and guest-to-physical execution wiring.
- [docs/03-architecture/13-vexecution-plane.md](docs/03-architecture/13-vexecution-plane.md)
  and [docs/03-architecture/14-multi-tenant-gmmu-protection.md](docs/03-architecture/14-multi-tenant-gmmu-protection.md) —
  Verbatim execution plane and multi-tenant GMMU isolation design.
- [docs/04-implementation/01-known-knowns-and-unknowns.md](docs/04-implementation/01-known-knowns-and-unknowns.md)
  and [docs/04-implementation/05-graphics-execution-plan.md](docs/04-implementation/05-graphics-execution-plan.md) —
  Current implementation reality, open unknowns, and graphics milestones.

### Development Practices, Operations & Tooling
- [docs/07-developers/onboarding-and-standards.md](docs/07-developers/onboarding-and-standards.md) —
  Repo map, coding standards, style, and landing changes.
- [docs/07-developers/02-development-and-analysis-environment.md](docs/07-developers/02-development-and-analysis-environment.md) —
  Full development, analysis, and reverse-engineering toolchain map.
- [docs/07-developers/04-testing-and-ci.md](docs/07-developers/04-testing-and-ci.md) —
  Automated test suites, CI workflows, and regression requirements.
- [docs/eng-ops.md](docs/eng-ops.md) —
  Engineering operations framework (tooling admission, value measurement, and
  Part II live physical-backend hard rules).
- [docs/RUNBOOK.md](docs/RUNBOOK.md) —
  Defensive operations, incident triage, and version/device change playbooks.
- [docs/05-operations/01-performance-correctness-security.md](docs/05-operations/01-performance-correctness-security.md)
  and [docs/05-operations/02-debugging-and-maintenance-workflows.md](docs/05-operations/02-debugging-and-maintenance-workflows.md) —
  Evaluation ladder, metrics, security model, and live debugging workflows.
- [docs/05-operations/03-risc-v-gsp-rm-vm.md](docs/05-operations/03-risc-v-gsp-rm-vm.md)
  and [docs/05-operations/04-risc-v-gsp-rm-debugger-user-guide.md](docs/05-operations/04-risc-v-gsp-rm-debugger-user-guide.md) —
  RISC-V GSP-RM firmware runtime debugger for dynamic firmware verification.
- [docs/06-portability/hardware-software-matrix.md](docs/06-portability/hardware-software-matrix.md)
  and [docs/06-portability/03-device-validation-and-porting-sequence.md](docs/06-portability/03-device-validation-and-porting-sequence.md) —
  Supported host/guest/GPU matrix and device validation sequence.
- [docs/09-reference/glossary-and-faq.md](docs/09-reference/glossary-and-faq.md)
  and [docs/09-reference/legal-and-licensing.md](docs/09-reference/legal-and-licensing.md) —
  Terminology, FAQ, and licensing / clean-room boundaries.
