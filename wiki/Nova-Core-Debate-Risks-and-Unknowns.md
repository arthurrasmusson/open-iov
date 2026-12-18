# Nova-Core Adoption Debate: Strategic Risks, Freedoms and Unknowns

> Part 2 of 3 in the [Nova-Core Adoption Debate](Nova-Core-Adoption-Debate.md).
> Examines the **freedoms Open-IOV could lose** under `nova-core`, the
> **steel-man risks of staying standalone C**, a full **Known-Known /
> Known-Unknown / Unknown-Unknown** register, and **the questions we are not
> asking yet**.

---

## 1. Freedoms We Currently Have That `nova-core` Could Constrain

| Current Open-IOV Freedom | Why It Matters | How `nova-core` Adoption Could Constrain It | Mitigation |
|---|---|---|---|
| **1. Unrestricted Consumer GPU Support (No SR-IOV / No License)** | Open-IOV runs on consumer GeForce RTX 2080/3090/5090 cards that lack SR-IOV VFs and commercial vGPU FSP fuses. | Upstream `nova-core/vgpu.rs` currently gates vGPU mode on `sriov_get_totalvfs() >= 2` and FSP PRC `VgpuMode::Enabled`. If upstream narrows `nova-core`'s vGPU auxiliary device to SR-IOV datacenter cards, consumer vGPU would be locked out. | Require `"nova-core.vgsp"` to register on **all** GSP-capable GPUs regardless of SR-IOV state; retain standalone fallback if upstream refuses. |
| **2. Rapid Physical GSP-RM Firmware Adaptation** | We shipped R570–R620+ translation, GB10B 2 MiB splits, and R620 display bridges in days. | `nova-core/core/guidelines.rst` forbids leaking firmware specifics to 2nd-level drivers; every new physical RM control or quirk requires upstream `nova-core` review and merge. | Negotiate a vGPU control/channel extension surface in `nova-core`, or keep standalone path for out-of-tree rapid prototyping. |
| **3. Experimental Host Video Output (`8000:00:00.0`)** | Allows unmodified stock host `nvidia.ko` + `nvidia-modeset` + `nvidia-drm` alongside KVM guests (297/297 3-hour 3-OS soak). | `nova-core` intends host display to run on `nova-drm` (open-source Mesa/NVK), NOT stock `nvidia.ko`. Coexisting `nova-drm` + `vgsp` is cleaner long-term, but stock host `nvidia.ko` coexistence (CUDA + proprietary OpenGL/DLSS on host) may not be welcomed upstream. | Keep `VGSP_EXP_HOST_VIDEO` strictly dual-gated (OFF by default) and evaluate `nova-drm` + `vgsp` coexistence separately. |
| **4. Control Over Boot Timing, Clock Boost & Quiesce** | Custom P0 boost (`PERF_BOOST_SET_2X`, Tegra BPMP clocks), ECC/FRTS placement, and 11–229 ms clean host rebind without reboot. | Under `nova-core`, `nova-core` owns clocks, power management, WPR2 layout, and reset sequences; bugs or conservative power caps in `nova-core` directly throttle `vGSP` guests. | Expose explicit performance-state & clean-reset contracts in `nova_core_vgpu_ops` and gate adoption on paired A/B benchmarks. |
| **5. Single-Language C Build on Every Linux 6.6+ Distro** | `vgsp-dkms` builds cleanly with plain `gcc` on Ubuntu 24.04 (`6.8`), EL10 (`6.12`), and DGX OS (`7.0`) with zero Rust toolchain dependency. | Hard-requiring `nova-core` or mandatory Rust imposes `CONFIG_RUST=y` and exact `rustc`/bindgen version coupling across distros. | Make both `CONFIG_VFIO_VGSP_NOVA_CORE` and `CONFIG_VFIO_VGSP_RUST` cleanly configurable with verified C fallback. |
| **6. Full Observability & Debug Velocity** | Direct access to physical `BAR0`, `cmdq`/`statq`, `loginit`/`logrm`, and register dumps lets us root-cause subtle soak bugs in hours (e.g. Cycle #6, #14, #24, #66, #204). | Strict encapsulation inside `nova-core` can hide low-level GSP ring/register state during bring-up unless `nova-core` exports equivalent debugfs telemetry. | Require `nova-core` debugfs log buffers (`loginit`/`logintr`/`logrm` — already present in `gsp.rs`!) plus RPC tracepoints. |

---

## 2. The Other Side: Risks of Staying Standalone C

Intellectual honesty requires steel-manning the **opposite** argument. Staying
purely standalone C carries serious real-world risks too:

1. **Upstream Linux NACK Risk on Duplicate PCI/GSP Ownership:**
   * Linux DRM & VFIO maintainers strongly resist two mainline drivers claiming
     the exact same PCI class (`10de:*`) and re-implementing VBIOS parsing,
     FWSEC/FSP secure boot, Falcon loaders, and GSP-RM firmware version tables.
   * Submitting a standalone C driver *without* demonstrating how it composes
     with `nova-core` invites an immediate "why didn't you build on `nova-core`?"
     objection on `dri-devel@` and `kvm@`.
2. **Per-Generation Physical Booter Maintenance Debt:**
   * Every new NVIDIA silicon generation (Ampere `GA10x`, Ada `AD10x`, Hopper
     `GH100`, Blackwell `GB20x`, Rubin) changes VBIOS descriptors, FSP/SEC2 boot
     handshakes, WPR2/MMU_LOCK placement, and GSP firmware ABIs.
   * Maintaining a standalone physical booter across 6+ GPU generations and 5+
     firmware branches consumes engineering time that could otherwise go into
     **multi-tenant isolation, scheduling fairness, Windows WDDM, and live
     migration** — the parts unique to `vGSP`.
3. **Embedded Firmware Hex Headers Block Mainline Merge:**
   * Standalone Turing boot currently carries 5 legacy hex arrays
     (`gsp_phys_booter_*_img.h`, etc., ~8.7k lines) that mainline Linux will
     never accept; `nova-core` already loads all boot firmware cleanly via
     `request_firmware()`. (Note: we can and should also migrate the standalone
     path to `request_firmware()` regardless.)
4. **Lost Ecosystem Coexistence with `nova-drm`:**
   * Once `nova-drm` + Mesa NVK mature on Linux `7.4+`, users will expect a
     Linux host running `nova-drm` to seamlessly spin up mediated `vgsp` KVM
     guests on the same GPU **without** unbinding the host display driver or
     using kprobe hacks. Only `nova-core`'s sibling `auxiliary_bus` model
     (`nova-core.nova-drm` + `nova-core.vgsp`) enables native upstream
     coexistence!
5. **Memory-Safety Audit Burden on Untrusted Guest Inputs:**
   * Guest-supplied GSP-RM RPC payloads and GMMU page tables cross a security
     trust boundary. Staying 100% C means every bounds check, integer overflow
     guard, and lifetime invariant relies on manual code review and fuzzing
     rather than compiler-enforced Rust slice/ownership invariants.

---

## 3. Known Knowns, Known Unknowns, and Unknown Unknowns

### 3.1 Known Knowns (Verified Against Code & Silicon)
* Upstream `nova-core` (`v7.4-rc7`) boots GSP and reads `Spec` +
  `GetGspStaticInfo` + creates `GpuMm` (`drm_buddy`), and explicitly plans a
  2nd-level vGPU manager + C API wrapper (`Documentation/gpu/nova/core/todo.rst`).
* Upstream `nova-core` does **not** yet implement RM client/device/channel/GR/CE
  APIs, `GB10B` SoC support, or non-SR-IOV vGPU enablement.
* Open-IOV's `feat/nova-core-adoption` auxiliary-bus client (`nova-core.vgsp`)
  compiles with `0` `W=1` warnings, `0` `checkpatch.pl --strict` issues, passes
  live Linux `7.0` `auxiliary_bus` bind/detach, and preserves **zero regression**
  on 2× DGX Spark (`DeepSeek-V4.1-Flash-1017` `TP=2` `64.43 tok/s` code,
  `39,659 GFLOP/s` 2-VM, `faults=0/0`).

### 3.2 Known Unknowns (Must Be Answered by RFC & Community Review)
* **Upstream maintainer verdict:** Will VFIO (`Alex Williamson`, `Jason
  Gunthorpe`) and DRM (`Danilo Krummrich`, `Dave Airlie`) welcome a C 2nd-level
  VFIO driver over a `nova-core` C wrapper, or require a Rust 2nd-level driver,
  or prefer a standalone `drivers/vfio/pci/vgsp/` for v1?
* **Timeline of `nova-core`'s RM/FIFO/GR/CE APIs:** Will the missing APIs land
  in 2027 (Linux `7.6`–`7.8`) or take 2+ years?
* **Consumer GPU policy inside `nova-core`:** Will upstream `nova-core` accept
  registering `"nova-core.vgsp"` on non-SR-IOV consumer GeForce GPUs, or
  restrict `nova-core`'s vGPU interface to SR-IOV hardware?
* **Simultaneous `nova-drm` + `vgsp` VRAM/channel sharing:** Can `nova-core`'s
  `GpuMm` and scheduler safely multiplex host `nova-drm` and guest `vgsp`
  simultaneously without priority inversion or reset-domain collisions?

### 3.3 Unknown Unknowns (Risk Discovery Radar)
* **Future firmware cryptographic / Confidential Computing coupling:** Future
  NVIDIA GSP firmware could bind guest channel authorization or attestation
  chains to 1st-level boot parameters (`SetRegistry` / `SetSystemInfo` /
  `VgpuMode`) set inside `nova-core` before `vgsp` even probes!
* **Subtle lock/reclaim inversions across Rust ↔ C kernel boundaries:** Mixing
  Rust `PinInit`/drop-order lifetimes in `nova-core` with VFIO mdev
  `vfio_device_ops` close/reset/FLR callbacks and KVM `mmu_notifier` paths may
  surface lock-ordering constraints not visible until live multi-VM `kill -9`
  and PCI FLR stress testing.
* **Out-of-tree vs. mainline divergence drift:** Maintaining both a standalone
  LTS DKMS backend and an upstream `nova-core` backend risks "two-driver drift"
  unless the seam (`struct nova_core_vgpu_ops`) stays narrow and tested in CI on
  every commit.

---

## 4. Questions We Are Not Asking Yet

Before committing to either upstream path, the community should explicitly ask:

1. **Governance & review bottleneck:** If a critical consumer-GPU regression or
   new guest driver ABI hits Open-IOV users, who controls the merge button on
   the 1st-level driver — Open-IOV maintainers, or upstream `nova-core`
   maintainers whose primary mandate is `nova-drm` and enterprise SR-IOV?
2. **Reset & fault blast radius:** When one untrusted KVM guest triggers a
   fatal GPU/MMU fault on a card shared with `nova-core` + `nova-drm`, who owns
   channel recovery vs. full GPU reset — and can a guest crash take down the
   host's `nova-drm` desktop?
3. **What is the minimum viable upstream wedge?** Should Open-IOV upstream a
   small, clean **Turing-only** v1 RFC first (either standalone or on
   `nova-core`), OR submit the `nova-core` vGPU auxiliary-bus C-API patch first
   as a standalone enabler?
4. **Cross-vendor generality (`AMDGPU` / `Intel` / `Open-IOV`):** Open-IOV's
   long-term vision is an independent, hypervisor-neutral mediated GPU IP block.
   Does deep coupling to `nova-core` help or hurt keeping `vgsp`'s VFIO/mdev
   isolation core cleanly factored?
5. **Distro adoption lag:** Even if `vgsp` merges into Linux `7.6` via
   `nova-core`, Ubuntu 24.04 LTS and RHEL 10 users will stay on `6.8`–`6.12`
   for years. How long must we support the standalone DKMS backend regardless?

---

Next: **[Part 3 — Systematic Scoring Model & Recommendation](Nova-Core-Debate-Scoring-and-Recommendation.md)** ·
Previous: **[Part 1 — Hard Blockers & Firmware Evolution](Nova-Core-Debate-Blockers-and-Gaps.md)** ·
Back: **[Nova-Core Adoption Debate Hub](Nova-Core-Adoption-Debate.md)**
