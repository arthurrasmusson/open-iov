# Nova-Core Adoption Debate

> **Independent architectural decision hub (reviewed 18 December 2026).**
> This page indexes Open-IOV's complete, two-sided analysis of whether
> `vgsp.ko` should adopt upstream Linux [`nova-core`](https://docs.kernel.org/gpu/nova/index.html)
> (`drivers/gpu/nova-core/`) as its 1st-level physical GPU/GSP owner — and
> which isolation-critical components (if any) should move to Rust — ahead of
> our upcoming upstream Linux kernel submission.

![Open-IOV vGSP + Upstream Linux nova-core Architecture](../assets/nova-core-architecture.svg)

---

## 1. The Decision Question

Upstream Linux `v7.4-rc7` defines `nova-core` (written in Rust) as the
1st-level PCI/GSP core driver intended to serve 2nd-level consumers such as
`nova-drm` and a VFIO vGPU manager over the Linux `auxiliary_bus`. Today,
Open-IOV `vgsp.ko` (`v1.0.5`) already ships a production-tested, standalone C
implementation validated across Turing (`TU104`: 297/297-cycle 3-hour 3-OS
soak, `0` faults) and Blackwell (`GB10`: 2× DGX Spark `DeepSeek-V4.1-Flash-1017`
`TP=2` + 2-VM `39,659 GFLOP/s` multi-tenant, `0` faults).

Adopting `nova-core` is **not** a free win, nor is rejecting it cost-free:

* **Going with `nova-core`** aligns with Linux DRM/VFIO layering, eliminates
  duplicated VBIOS/FWSEC/Falcon/FSP/GSP-boot maintenance across future GPUs,
  and removes standalone embedded firmware hex headers — **but** introduces
  dependency on unfinished upstream APIs, Linux `7.4+` / `CONFIG_RUST` floors,
  potential loss of agility when physical GSP-RM firmware changes, and risk to
  non-SR-IOV consumer GeForce cards (`nova-core`'s current `vgpu.rs` checks
  `sriov_get_totalvfs() >= 2` and FSP PRC `VgpuMode::Enabled`).
* **Staying standalone C** preserves 100% velocity, full consumer-card freedom,
  unrestricted physical GSP-RM extensibility, and LTS Linux `6.6`–`7.3` + `GB10`
  support today — **but** carries long-term per-GPU booter maintenance debt and
  faces higher upstream LKML review friction if DRM maintainers object to a
  second GSP booter in mainline.

We keep **both** tracks 100% clean and verified while soliciting community and
maintainer review before choosing our upstream submission track.

---

## 2. Source Code, PRs, and Upstream References

| Artifact | Link | Role |
|---|---|---|
| **Tracking Issue (#10)** | [arthurrasmusson/open-iov#10](https://github.com/arthurrasmusson/open-iov/issues/10) | Community RFE & maintainer discussion (`@DemiMarie`) |
| **PR #1 — `nova-core` Auxiliary-Bus Client** | [`feat/nova-core-adoption`](https://github.com/arthurrasmusson/open-iov/tree/feat/nova-core-adoption) | Non-fork 2nd-level `auxiliary_driver` (`nova-core.vgsp`) + firmware-independent C ABI + companion Linux `v7.4-rc7` RFC patch + live `auxiliary_bus` mock test |
| **Code inside PR #1** | [`kernel/include/vgsp_nova_core_abi.h`](https://github.com/arthurrasmusson/open-iov/blob/feat/nova-core-adoption/kernel/include/vgsp_nova_core_abi.h) · [`kernel/vgsp_nova_core.c`](https://github.com/arthurrasmusson/open-iov/blob/feat/nova-core-adoption/kernel/vgsp_nova_core.c) · [`patches/nova-core/0001-...patch`](https://github.com/arthurrasmusson/open-iov/blob/feat/nova-core-adoption/patches/nova-core/0001-gpu-nova-core-add-C-API-and-auxiliary-device-for-2nd-level-vGPU-drivers.patch) · [`kernel/tests/nova_core_mock.c`](https://github.com/arthurrasmusson/open-iov/blob/feat/nova-core-adoption/kernel/tests/nova_core_mock.c) | Exact implementation audited against `checkpatch.pl --strict` (0/0/0), 8-way `W=1` (0/0), `make test-fast` (51/51), live Linux `7.0` `auxiliary_bus` bind, and 2× DGX Spark A/B |
| **PR #2 — Follow-Up Incremental Rust Isolation Core** | `feat/rust-isolation-components` (stacked on PR #1) | Opt-in `#![no_std]` Rust crate (`CONFIG_VFIO_VGSP_RUST`) + C FFI for untrusted-guest RPC validation, GMMU PTE checks, and disjoint VRAM interval allocation |
| **Upstream `nova-core` (`v7.4-rc7`)** | [docs.kernel.org/gpu/nova](https://docs.kernel.org/gpu/nova/index.html) · [drivers/gpu/nova-core/](https://github.com/torvalds/linux/tree/master/drivers/gpu/nova-core) · [core/guidelines.rst](https://docs.kernel.org/gpu/nova/core/guidelines.html) · [core/todo.rst](https://docs.kernel.org/gpu/nova/core/todo.html) | Ground-truth upstream `NovaCoreApi`, `VgpuManager`, `Gsp`, `GpuMm`, and open External API TODOs |
| **Architecture & Readiness Pages** | [Nova-Core Integration](Nova-Core-Integration.md) · [Upstream Readiness](Upstream-Readiness.md) | Implementation walkthrough & live upstream acceptance gate ledger (`docs/upstream.md`) |

---

## 3. Index of Deep-Dive Analysis Sub-Pages & Section Shortcuts

| Sub-Page | Summary of Content | Direct Section Shortcuts |
|---|---|---|
| **[1. Hard Blockers, Firmware Evolution & Performance](Nova-Core-Debate-Blockers-and-Gaps.md)** | Hard blockers preventing exclusive `nova-core` adoption today (`v7.4-rc7`), whether `nova-core`'s firmware-hiding rule blocks future physical GSP-RM extensions, and hot-path execution/interrupt/MMU performance constraints. | [Hard Blockers Today](Nova-Core-Debate-Blockers-and-Gaps.md#1-hard-blockers-preventing-exclusive-nova-core-adoption-today-v74-rc7) · [Future GSP-RM Firmware Evolution & Extensibility](Nova-Core-Debate-Blockers-and-Gaps.md#2-future-gsp-rm-firmware-evolution-does-nova-core-block-us) · [Execution-Plane Performance & Interrupt Ownership](Nova-Core-Debate-Blockers-and-Gaps.md#3-execution-plane-performance-latency-and-interrupt-ownership) · [Architecture & Portability Gaps](Nova-Core-Debate-Blockers-and-Gaps.md#4-hardware-lts-and-portability-gaps) |
| **[2. Strategic Risks, Lost Freedoms & Unknowns](Nova-Core-Debate-Risks-and-Unknowns.md)** | Every freedom Open-IOV currently enjoys that `nova-core` could constrain (consumer cards, iteration speed, host video, WDDM), the steel-man risks of staying standalone C, and a rigorous Known-Known / Known-Unknown / Unknown-Unknown audit ("what questions are we not even asking?"). | [Freedoms We Could Lose](Nova-Core-Debate-Risks-and-Unknowns.md#1-freedoms-we-currently-have-that-nova-core-could-constrain) · [Risks of Staying Standalone (Both Sides)](Nova-Core-Debate-Risks-and-Unknowns.md#2-the-other-side-risks-of-staying-standalone-c) · [Known Knowns, Known Unknowns & Unknown Unknowns](Nova-Core-Debate-Risks-and-Unknowns.md#3-known-knowns-known-unknowns-and-unknown-unknowns) · [Questions We Are Not Asking Yet](Nova-Core-Debate-Risks-and-Unknowns.md#4-questions-we-are-not-asking-yet) |
| **[3. Systematic Scoring Model & Recommendation](Nova-Core-Debate-Scoring-and-Recommendation.md)** | Transparent 10-criterion weighted scoring matrix (100 points total) comparing 4 architectural options, sensitivity analysis across upstream timelines, and our falsifiable recommendation + fallback triggers. | [Weighted Evaluation Criteria](Nova-Core-Debate-Scoring-and-Recommendation.md#1-weighted-scoring-criteria-100-total) · [4-Option Quantitative Scorecard](Nova-Core-Debate-Scoring-and-Recommendation.md#2-four-option-weighted-scorecard) · [Sensitivity Analysis](Nova-Core-Debate-Scoring-and-Recommendation.md#3-sensitivity-analysis-what-flips-the-winner) · [Recommendation & Exit Ramps](Nova-Core-Debate-Scoring-and-Recommendation.md#4-recommendation-and-decision-gates) |

---

## 4. Executive Summary of the Recommendation

Under our 10-criterion weighted scoring model ([full scorecard](Nova-Core-Debate-Scoring-and-Recommendation.md#2-four-option-weighted-scorecard)):

1. **Option 3 — Dual-Backend `nova-core` Auxiliary-Bus Client + Standalone C Fallback + Opt-In Rust Isolation Core (`8.78 / 10.00`)** scores highest across both immediate delivery and long-term upstream alignment.
2. **Option 2 — Pure C Standalone (`8.08 / 10.00`)** is our rock-solid fallback if upstream `nova-core` timelines stall or if upstream policies threaten consumer GeForce freedom.
3. **Option 4 — Full Rust Rewrite on `nova-core` (`4.61 / 10.00`)** and **Option 1 — Exclusive `nova-core` Drop-Standalone Today (`3.64 / 10.00`)** are **blocked today** by unfinished `nova-core` APIs, missing `GB10B` / LTS support, and severe regressions to live workloads.

**Actionable posture:** Keep **both** `master` (pure C) and `feat/nova-core-adoption` + `feat/rust-isolation-components` (dual-backend + opt-in Rust) 100% green and verified, solicit thorough architectural review from `@DemiMarie`, community contributors, and VFIO/DRM maintainers, and choose the exact upstream submission path based on evidence rather than hype.
