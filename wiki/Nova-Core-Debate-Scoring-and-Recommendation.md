# Nova-Core Adoption Debate: Systematic Scoring Model and Recommendation

> Part 3 of 3 in the [Nova-Core Adoption Debate](Nova-Core-Adoption-Debate.md).
> Defines a transparent, reproducible **10-criterion weighted scoring model**
> comparing all four architectural options, runs sensitivity analysis, and states
> our falsifiable engineering recommendation and fallback gates.

---

## 1. Weighted Scoring Criteria (100% Total)

Every criterion is scored **0–10** (`0` = fatal blocker / unusable, `5` =
acceptable with notable tradeoffs, `10` = best-in-class) based on concrete
evidence from `v1.0.5` silicon testing and upstream `torvalds/linux v7.4-rc7`:

| # | Criterion | Weight | What High Score Means |
|---|---|---:|---|
| 1 | **Upstream Linux Acceptance Probability** | **15%** | Aligns with VFIO & DRM maintainer expectations (`nova-core` layering, `request_firmware`, clean reviewability). |
| 2 | **Consumer GPU Freedom & Zero Lock-In** | **15%** | Works on consumer GeForce RTX 20/30/40/50 cards with zero SR-IOV/license gating and zero vendor veto over consumer features. |
| 3 | **Live Functionality & Completeness Today (2026–2027)** | **15%** | Runs CUDA, Direct3D 11/12, OpenGL 4.6, Vulkan 1.4, NVENC/NVDEC, multi-VM, and `DeepSeek-V4.1-Flash` `TP=2` *right now* with `0` faults. |
| 4 | **Future Physical GSP-RM Firmware Extensibility** | **12%** | Ability to adapt quickly when NVIDIA changes GSP firmware, adds classes/controls, or ships new guest driver epochs (`R620+`). |
| 5 | **Execution-Plane Performance & Latency** | **10%** | Preserves `5 µs` kernel launch, `<50 µs` Vulkan RTT, `300+ GB/s` GDDR6 D2D, and zero-copy host/guest execution. |
| 6 | **Development & Iteration Velocity** | **10%** | Fast bugfix/feature turnaround without being stalled by multi-release external API negotiations. |
| 7 | **Long-Term Maintenance & Technical Debt** | **8%** | Avoids duplicating per-GPU VBIOS/FWSEC/Falcon/FSP booters across Ada, Hopper, Blackwell, and Rubin. |
| 8 | **LTS Kernel & Distro Portability (`6.6`–`7.3` + `GB10`)** | **6%** | Works out-of-the-box via DKMS `.deb`/`.rpm` on Ubuntu 24.04 (`6.8`), EL10 (`6.12`), and DGX OS (`7.0`). |
| 9 | **Memory Safety & Multi-Tenant Isolation Hardening** | **5%** | Compiler-enforced bounds/lifetime safety on untrusted guest RPC & GMMU boundaries. |
| 10 | **Native Host + Guest Coexistence** | **4%** | Clean path for host desktop/compute + isolated KVM guests on one physical GPU. |

---

## 2. Four-Option Quantitative Scorecard

The four options evaluated:
* **Opt 1 — Exclusive `nova-core` Today:** Drop standalone physical backend immediately; depend solely on upstream `nova-core`.
* **Opt 2 — Pure C Standalone Only:** Keep `master` purely standalone C; never integrate with `nova-core` or Rust.
* **Opt 3 — Dual-Backend `nova-core` Client + Standalone Fallback + Opt-In Rust Isolation (PR #1 + PR #2):** Attach as 2nd-level `"nova-core.vgsp"` auxiliary driver when available; retain zero-regression standalone fallback for LTS/`GB10`/unblocked firmware work; incrementally move untrusted-guest RPC/GMMU/VRAM validators to opt-in `#![no_std]` Rust.
* **Opt 4 — Full Rust Rewrite on `nova-core`:** Rewrite the entire ~140k-line `vgsp.ko` in Rust on top of `nova-core`.

| Criterion (Weight) | Opt 1: Exclusive `nova-core` | Opt 2: Pure C Standalone | Opt 3: Dual-Backend + Opt-In Rust | Opt 4: Full Rust Rewrite | Rationale |
|---|---:|---:|---:|---:|---|
| 1. Upstream Acceptance (15%) | 7 | 5 | **9** | 8 | Opt 3 answers DRM's `nova-core` layering *and* ships a working driver; Opt 2 risks NACK for duplicating GSP boot; Opt 1/4 lack working RM/GR/CE APIs today. |
| 2. Consumer GPU Freedom (15%) | 2 | **10** | **9** | 4 | Opt 1/4 inherit `nova-core/vgpu.rs` SR-IOV gating risk unless changed upstream; Opt 2 & Opt 3 guarantee consumer GeForce operation unconditionally. |
| 3. Live Completeness Today (15%) | 0 | **10** | **10** | 1 | Opt 1 cannot run any workload on `v7.4-rc7` (hard blocker B1–B4); Opt 2 & Opt 3 pass 3h 3-OS TU104 & 2× DGX Spark `TP=2` soaks today. |
| 4. Future GSP-RM Extensibility (12%) | 3 | **9** | **8** | 4 | Opt 1/4 are gated by `nova-core`'s opaque API rule (`guidelines.rst`); Opt 3 retains full agility while contributing clean abstractions upstream. |
| 5. Performance & Latency (10%) | 4 | **9** | **9** | 5 | Opt 2 & Opt 3 keep direct hot-path submission & non-stall IRQs (`0` regression proven on `GB10`); Opt 1/4 risk GIN/Cmdq indirection latency. |
| 6. Iteration Velocity (10%) | 3 | **9** | **8** | 2 | Opt 4 stalls feature delivery for 6–12+ months during rewrite; Opt 3 keeps daily iteration fast with modest dual-seam upkeep. |
| 7. Long-Term Maintenance (8%) | 8 | 4 | **7** | 8 | Opt 1/4 avoid duplicate booters; Opt 2 must maintain every future GPU booter alone; Opt 3 pays a small seam cost now to shed booter debt on `7.4+`. |
| 8. LTS & Distro Portability (6%) | 0 | **10** | **10** | 1 | Only Opt 2 & Opt 3 work on Ubuntu `6.8`, EL10 `6.12`, and DGX OS `7.0` (`GB10`). |
| 9. Memory Safety / Isolation (5%) | 7 | 5 | **8** | **10** | Opt 3 puts Rust directly on the highest-risk untrusted-guest surfaces (RPC, GMMU PTE, VRAM allocator) without rewriting stable VFIO/BAR/MMU plumbing. |
| 10. Host + Guest Coexistence (4%) | 6 | 7 | **9** | 7 | Opt 3 supports both `VGSP_EXP_HOST_VIDEO` today and native `nova-core.nova-drm` + `nova-core.vgsp` coexistence on `7.4+`. |
| **WEIGHTED TOTAL (/ 10.00)** | **3.64** | **8.08** | **8.78** | **4.61** | **Clear winner: Option 3 (`+0.70` over Opt 2, `+4.17` over Opt 4, `+5.14` over Opt 1).** |

---

## 3. Sensitivity Analysis (What Flips the Winner?)

A scoring model is only honest if you show **what evidence would change the
ranking**:

* **Scenario A — Upstream `nova-core` maintainers reject non-SR-IOV consumer
  vGPU or refuse a vGPU RM control/non-stall-IRQ API:**
  Option 3's upstream-acceptance advantage collapses (`9 -> 5`) while Option 2's
  simplicity wins on maintenance (`+0.4`) and velocity (`+0.3`). **Decision
  flip:** fall back cleanly to **Option 2 (Pure C Standalone `master`)** for
  upstream VFIO submission (`drivers/vfio/pci/vgsp/`) and focus on migrating
  standalone booters to `request_firmware()`.
* **Scenario B — Upstream `nova-core` lands Client/Device/FIFO/GR/CE/VFN APIs +
  `GB10B` + non-SR-IOV `"nova-core.vgsp"` by Linux `7.8`:**
  Option 3 smoothly graduates: Linux `7.8+` builds default to `nova-core` while
  out-of-tree DKMS keeps standalone for LTS `6.6`–`7.3` until those LTS
  branches age out — **zero rewrite required**.
* **Scenario C — VFIO & DRM maintainers explicitly request Rust for the
  2nd-level vGPU driver in mainline:**
  Because PR #2 (`feat/rust-isolation-components`) already introduces the
  `#![no_std]` Rust isolation crate on the exact trust boundaries (RPC, GMMU,
  VRAM, `nova-core` bindings), we can expand Rust coverage incrementally module
  by module with live silicon regression gates at every commit — never a
  big-bang rewrite.

---

## 4. Recommendation and Decision Gates

**Recommendation:** **Adopt Option 3 (Dual-Backend `nova-core` Auxiliary-Bus
Client + Standalone C Fallback + Opt-In Incremental Rust Isolation Core)** as
our primary upstream RFC proposal, **while keeping pure-C `master` 100% clean
and upstream-ready** as our guaranteed Option 2 fallback.

### Explicit Go / No-Go Gates Before Merging to `master` or Committing Upstream Track
1. **Zero regression on live silicon (PASSED on `feat/nova-core-adoption`):**
   * `checkpatch.pl --strict` `0/0/0`, 8-way `W=1` `0/0`, `elf-audit` PASS,
     `make test-fast` 51/51 PASS.
   * Live Linux `7.0` `auxiliary_bus` bind/ops/fail-closed/detach PASS.
   * 2× DGX Spark `GB10` `EXP=0` 2-VM MT (`39,659 GFLOP/s`, Jain `0.941`,
     `leaked_words=0`) + `EXP=1` `DeepSeek-V4.1-Flash-1017` `TP=2` (`64.43 tok/s`
     code, `50.71` prose, `61.64` C=2, `4×64K` resident soak PASS, `faults=0/0`).
2. **Community & Reviewer Feedback Window:**
   * Collect architectural review from `@DemiMarie` (Issue #10), community
     contributors (PR #1, PR #2, and Discord `#general`), and GA104/latency PR
     authors (`Lukx19`).
3. **Upstream RFC Trigger:**
   * If feedback validates Option 3 (or clarifies exact Rust/C boundaries),
     send the upstream LKML RFC covering the dual-backend `nova-core` + VFIO
     architecture.
   * If feedback uncovers hard blockers or no consensus on `nova-core`
     consumer-card freedom, proceed upstream directly with clean pure-C
     `master` (Option 2) so Open-IOV's upstream momentum never stalls!

---

Previous: **[Part 2 — Strategic Risks, Freedoms & Unknowns](Nova-Core-Debate-Risks-and-Unknowns.md)** ·
Back: **[Nova-Core Adoption Debate Hub](Nova-Core-Adoption-Debate.md)**
