# Nova-Core Integration

**Branch `feat/nova-core-adoption`, reviewed 18 December 2026.** This page
documents Open-IOV's design and implementation for using upstream Linux
[`nova-core`](https://docs.kernel.org/gpu/nova/index.html) (`drivers/gpu/nova-core/`)
as a **1st-level physical GPU/GSP owner** while keeping `vgsp.ko` as a
**2nd-level VFIO mediated vGPU driver** (a user, never a fork, of `nova-core`).

Canonical engineering specification:
[17-nova-core-integration.md (`feat/nova-core-adoption`)](https://github.com/arthurrasmusson/open-iov/blob/feat/nova-core-adoption/docs/03-architecture/17-nova-core-integration.md) ·
Upstream readiness ledger: [Upstream Readiness](Upstream-Readiness.md) ·
Tracking issue: [GitHub Issue #10](https://github.com/arthurrasmusson/open-iov/issues/10).

![Open-IOV vGSP + Upstream Linux nova-core Architecture](../assets/nova-core-architecture.svg)

---

## 1. How `vgsp.ko` Uses Upstream `nova-core`

Upstream Linux `v7.4-rc7` defines `nova-core` (Rust) as the 1st-level PCI driver
that boots the GSP, owns VBIOS/Devinit/FWSEC/Falcon/FSP initialization, runs
the GSP command queue (`Cmdq`), manages physical VRAM (`GpuMm` buddy
allocator), and publishes child devices on the Linux **`auxiliary_bus`**.
Today `nova-core` publishes `"nova-core.nova-drm"` for its DRM peer.

In `feat/nova-core-adoption`, `vgsp.ko` attaches symmetrically as a sibling
2nd-level auxiliary-bus driver:

* **Firmware-version-independent C ABI** (`kernel/include/vgsp_nova_core_abi.h`):
  matches upstream `include/uapi/drm/nova_drm.h` (`drm_nova_architecture` and
  `drm_nova_chipid` enums) and defines `struct nova_core_vgpu_ops` (`get_spec`,
  `get_static_info`, `vram_alloc`/`vram_free`, `gsp_rpc`, `bar0_read32`/`write32`,
  `register_event_cb`/`unregister_event_cb`) without leaking GSP-RM firmware
  version details across the boundary.
* **Auxiliary-bus client** (`kernel/vgsp_nova_core.c`, gated by
  `CONFIG_VFIO_VGSP_NOVA_CORE`, default `y`): registers `auxiliary_driver`
  `"nova-core.vgsp"`, exposes `vgsp_phys_backend=auto|standalone|nova-core`,
  refuses to unbind an active `nova-core` PCI driver, and reports live provider
  telemetry in `/sys/kernel/debug/vgsp/gsp-phys-state`.
* **Companion upstream RFC patch**
  (`patches/nova-core/0001-gpu-nova-core-add-C-API-and-auxiliary-device-for-2nd-level-vGPU-drivers.patch`):
  shows the minimal ~270-line addition to upstream `drivers/gpu/nova-core/`
  fulfilling the three `External APIs` tasks in upstream
  `Documentation/gpu/nova/core/todo.rst`.
* **Test-only live `auxiliary_bus` mock provider** (`kernel/tests/nova_core_mock.c`):
  registers a real `"nova-core.vgsp.0"` auxiliary device on Linux's live
  `auxiliary_bus` so probe/ops/state/remove are exercised on kernels without
  `CONFIG_NOVA_CORE`.

---

## 2. Benefits, Drawbacks, and Upstream Tradeoffs

| Dimension | Benefits of Adopting `nova-core` | Drawbacks / Risks to Weigh |
|---|---|---|
| **Upstream Linux alignment** | Matches Linux DRM/VFIO 1st-level / 2nd-level architecture (`nova-core` + `nova-drm` + `vgsp`); removes duplicated VBIOS/FWSEC/Falcon/GSP-boot code and legacy embedded hex headers from `vgsp`. | Upstream `nova-core` (`v7.4-rc7`) has not yet implemented Client/Device RM alloc, FIFO/chid, GR golden ctx, CE, VFN IRQ, or the C API wrapper (`todo.rst`), so `vgsp` cannot drop its standalone backend yet. |
| **Hardware & LTS coverage** | Future GPUs added to `nova-core` (Ada, Hopper, `GB20x`, Rubin) bring GSP boot and firmware-version handling automatically. | Production Linux `6.6`–`7.3` LTS kernels (Ubuntu 24.04 `6.8`, EL10 `6.12`, DGX OS `7.0`) do not ship `CONFIG_NOVA_CORE`, and `nova-core` does not yet support Blackwell `GB10B` (`0x2e12`). |
| **Language & safety** | Clear seam for incremental Rust adoption on untrusted-guest boundaries without a risky full rewrite. | Cross-language Rust/C FFI needs upstream maintainer consensus (C wrapper vs Rust 2nd-level client) and adds `CONFIG_RUST` toolchain requirements when Rust paths are enabled. |
| **Performance** | Control-plane lifecycle, static info, and buddy VRAM slicing sit off the hot path. | Must keep the verbatim execution hot path (`5 µs` kernel launch, `300+ GB/s` GDDR6 D2D) lock-light and zero-copy rather than adding per-submission RPC hops. |

**Fallback discipline:** Because `vgsp_phys_backend=auto` preserves the
standalone backend with zero regressions, Open-IOV keeps **both** the clean
pure-C `master` path and the `nova-core` + Rust path ready for upstream Linux
evaluation.

---

## 3. Proposed Incremental Rust Components (Follow-Up PR)

We propose targeting four isolated, guest-facing components for a follow-up
Rust PR (`CONFIG_VFIO_VGSP_RUST`, `#![no_std]` with C fallback):

1. **Guest GSP-RM RPC header & control allowlist validator** (`gsp_rm_emulation.c`) — bounds-checked parsing of untrusted guest RPC envelopes across R570–R620.
2. **GMMU VER2/VER3 PTE decoder & tenant ownership validator** (`gsp_phys_verbatim.c`, `bar1_mmu.c`) — pure bitfield/range checking enforcing tenant VRAM/sysmem boundaries.
3. **Per-mdev VRAM quota & disjoint FB interval allocator** (`main.c`, `gsp_phys_booter.c`) — small state machine with explicit non-overlap invariants.
4. **Typed Rust 2nd-level `nova-core` auxiliary client** (`vgsp_nova_core`) — direct `nova_core::api::NovaCoreApi` consumer when `CONFIG_RUST=y`.

Reviewer feedback is specifically requested on which of these components belong
in Rust versus C for an initial upstream Linux submission.

---

## 4. Related Pages

* [Upstream Readiness](Upstream-Readiness.md)
* [The Host Module (vgsp.ko)](Host-Module.md)
* [System Overview](System-Overview.md)
* [GMMU Multi-Tenant Protection](GMMU-Multi-Tenant-Protection.md)
