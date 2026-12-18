# Upstream Linux `nova-core` Integration Architecture

> **Status:** Implemented on branch `feat/nova-core-adoption` (PR open for
> architectural and community review; see GitHub Issue
> [#10](https://github.com/arthurrasmusson/open-iov/issues/10) and
> [`../upstream.md`](../upstream.md)).
> **Design rule:** `vgsp.ko` is a **2nd-level user** (never a fork) of upstream
> Linux `drivers/gpu/nova-core/`.

![Open-IOV vGSP + Upstream Linux nova-core Architecture](../../assets/nova-core-architecture.svg)

---

## 1. Upstream `nova-core` Ground Truth (`torvalds/linux v7.4-rc7`)

Per upstream [`Documentation/gpu/nova/index.rst`](https://docs.kernel.org/gpu/nova/index.html)
and [`Documentation/gpu/nova/core/guidelines.rst`](https://docs.kernel.org/gpu/nova/core/guidelines.html):

> *"nova-core, as the 1st level driver, provides an abstraction around the GPU's
> hardware and firmware interfaces providing a common base for 2nd level
> drivers, such as the vGPU manager VFIO driver and the nova-drm driver."*

Auditing upstream `torvalds/linux` (`v7.4-rc7`, `drivers/gpu/nova-core/` and
`drivers/gpu/drm/nova/`) establishes what exists today and what remains on
`Documentation/gpu/nova/core/todo.rst`:

| Capability | Upstream `nova-core` (`v7.4-rc7`) | Needed by `vgsp.ko` |
|---|---|---|
| PCI device probe, BAR0/BAR1 mapping, `NV_PMC_BOOT_42` `Spec` (`TU102`–`GB207`) | **Implemented** (`driver.rs`, `gpu.rs`) | Consumed via `get_spec()` |
| VBIOS, Devinit, FWSEC, Falcon/SEC2/FSP boot, GSP-RM `Cmdq` boot & clean unload | **Implemented** (`vbios.rs`, `fsp.rs`, `falcon.rs`, `gsp/boot.rs`) | Replaces duplicated standalone boot code |
| `GetGspStaticInfo` (`gpu_name`, `gpu_gid`, `bar1_pde_base`, `usable_fb_regions`) | **Implemented** (`gsp/commands.rs`, `api.rs`) | Consumed via `get_static_info()` |
| `GpuMm` (`drm_buddy`) VRAM allocator & `BarUser` BAR1 interface | **Implemented** (`gpu.rs`, `mm.rs`) | Consumed via `vram_alloc()` / `vram_free()` |
| GIN CPU interrupt tree & GSP event IRQ subtree | **Implemented** (`irq.rs`, `gpu.rs`) | Consumed via `register_event_cb()` |
| SR-IOV / FSP PRC `VgpuManager` detection | **Implemented** (`vgpu.rs`) | Reported in `nova_core_vgpu_spec` |
| Auxiliary-bus child registration | **Implemented for `nova-core.nova-drm` only** (`driver.rs`) | Companion RFC patch registers `nova-core.vgsp` |
| Firmware-version-independent C API (`nova-core C API` in `todo.rst`) | **Planned TODO** (`External APIs`) | Defined in `vgsp_nova_core_abi.h` + companion patch `api_c.rs` |
| Client/Device RM alloc, FIFO/chid, GR golden ctx, CE, VFN IRQ APIs | **Planned TODO** (`todo.rst`) | Required before retiring standalone path on `7.4+` |
| Blackwell `GB10B` (`0x2e12` DGX Spark SoC, 0FB unified memory) | **Not yet in `Chipset` enum** (`gpu.rs`) | Handled by standalone fallback until upstream adds `GB10B` |
| Linux `6.6`–`7.3` LTS kernels & distros with `CONFIG_RUST=n` | **`CONFIG_NOVA_CORE` absent** | Handled seamlessly by `vgsp_phys_backend=auto` |

---

## 2. Implementation in `vgsp.ko` (Zero Fork of `nova-core`)

`vgsp.ko` never copies or forks `nova-core` code. Instead, it attaches as a
standard Linux **`auxiliary_driver`** matching `"nova-core.vgsp"`:

1. **Firmware-independent C ABI (`kernel/include/vgsp_nova_core_abi.h`):**
   * Uses the exact `enum drm_nova_architecture` (`0x16`–`0x1b`) and
     `enum drm_nova_chipid` (`0x162`–`0x1b7`) constants from upstream
     `include/uapi/drm/nova_drm.h`.
   * Exposes `struct nova_core_vgpu_ops` (`abi_version`, `get_spec`,
     `get_static_info`, `vram_alloc`, `vram_free`, `gsp_rpc`, `bar0_read32`,
     `bar0_write32`, `register_event_cb`, `unregister_event_cb`) embedded in
     `struct nova_core_vgpu_auxdev`.
   * Strictly honors `Documentation/gpu/nova/core/guidelines.rst`: **no
     GSP-RM firmware version details leak across the boundary**.
2. **2nd-level auxiliary-bus client (`kernel/vgsp_nova_core.c` / `.h`):**
   * Controlled by `CONFIG_VFIO_VGSP_NOVA_CORE` (`default y`, `depends on
     AUXILIARY_BUS`; compile-time switch `VGSP_NOVA_CORE=1|0`) and runtime
     module parameter `vgsp_phys_backend=auto|standalone|nova-core`.
   * **`auto` (default):** registers `auxiliary_driver` `"nova-core.vgsp"`. If
     `nova-core` binds the GPU, `vgsp.ko` uses `nova-core` as its 1st-level
     provider and refuses to unbind `nova-core` from PCI. If `nova-core` is
     absent, `vgsp.ko` transparently uses the built-in standalone backend when
     `gsp_phys_gpu=1`.
   * **`nova-core`:** strictly fail-closed; refuses any standalone PCI unbind
     unless `"nova-core.vgsp"` is bound.
   * **`standalone`:** skips auxiliary-driver registration and uses the
     built-in standalone PCI backend unconditionally.
   * Reports live provider state in `/sys/kernel/debug/vgsp/gsp-phys-state`
     (`backend: mode=... active=nova-core|standalone|none ...`).
3. **Companion upstream RFC patch (`patches/nova-core/0001-gpu-nova-core-add-C-API-and-auxiliary-device-for-2nd-level-vGPU-drivers.patch`):**
   * ~270-line clean RFC patch against `torvalds/linux v7.4-rc7` adding
     `include/linux/nova_core_vgpu.h`, `drivers/gpu/nova-core/api_c.rs`, and the
     `"nova-core.vgsp"` auxiliary registration in `drivers/gpu/nova-core/driver.rs`.
4. **Live `auxiliary_bus` verification without hardware disruption (`kernel/tests/nova_core_mock.c`):**
   * Test-only mock provider module (never shipped in `vgsp.ko` or DKMS) that
     registers a real `"nova-core.vgsp.0"` auxiliary device on Linux's live
     `auxiliary_bus` so `vgsp_nova_core_probe()` / ops / `gsp-phys-state` /
     `vgsp_nova_core_remove()` are exercised end-to-end on real kernels.

---

## 3. Thorough Analysis: Benefits, Drawbacks & Impact on Project Goals

### 3.1 Benefits of Adopting Upstream `nova-core`
1. **Aligns directly with upstream Linux DRM & VFIO architecture:** Linux
   maintainers created `nova-core` specifically so `nova-drm` and a 2nd-level
   VFIO vGPU manager share one PCI owner and one GSP-RM boot/firmware stack
   instead of duplicating VBIOS, FWSEC, Falcon, FSP, and GSP firmware-version
   workarounds across multiple drivers.
2. **Eliminates standalone firmware-packaging blockers:** Relying on
   `nova-core` immediately removes the 5 legacy Turing embedded hex firmware
   headers (`gsp_phys_booter_*_img.h`, etc.) and tens of thousands of lines of
   chip-bringup code from the upstream `vgsp` submission, shrinking review
   surface dramatically.
3. **Future GPU families "for free":** Every new architecture (Ada, Hopper,
   Blackwell `GB20x`, Rubin) added to `nova-core` automatically brings VBIOS,
   Devinit, FSP/SEC2 boot, and GSP-RM version translation to `vgsp.ko` without
   re-implementing booters per generation.
4. **Clean host/guest coexistence on mainline Linux:** Because `nova-core`
   owns the single physical PCI function and exposes sibling auxiliary devices
   (`nova-core.nova-drm` and `nova-core.vgsp`), host graphics and mediated
   vGPUs can eventually share one upstream ownership model without kprobe BAR
   redirection hacks.

### 3.2 Drawbacks, Risks & Potential Issues
1. **Upstream `nova-core` APIs are incomplete today (`v7.4-rc7`):**
   `nova-core` boots GSP and queries static info, but Client/Device RM alloc,
   FIFO/chid, GR golden context, CE, VFN IRQ, and the C FFI wrapper are still
   open items in `Documentation/gpu/nova/core/todo.rst`. Depending exclusively
   on `nova-core` today would **break** live CUDA, Direct3D 11/12, OpenGL, and
   Vulkan execution until those APIs land upstream.
2. **Kernel & toolchain floor (`Linux 7.4+` + `CONFIG_RUST=y`):**
   Production Open-IOV users currently run Ubuntu 24.04 (`6.8`), Enterprise
   Linux 10 (`6.12`), and DGX OS (`7.0`), none of which ship `CONFIG_NOVA_CORE`.
   Dropping the standalone backend would break DKMS `.deb`/`.rpm` users on all
   current LTS distributions.
3. **Missing `GB10B` (`DGX Spark`) support in `nova-core`:**
   Upstream `drivers/gpu/nova-core/gpu.rs` does not yet include `GB10B`
   (`0x2e12`, unified 0FB LPDDR5X, ARM SMMUv3, Tegra BPMP clocks), which is one
   of Open-IOV's primary validated AI inference platforms (`DeepSeek-V4.1-Flash`
   `TP=2`).
4. **Cross-language ABI & maintenance risk:**
   Maintaining a Rust-to-C FFI boundary (`api_c.rs` <-> `vgsp_nova_core_abi.h`)
   requires agreement from `nova-core` maintainers on whether the 2nd-level vGPU
   driver should consume a C wrapper (as `todo.rst` currently specifies) or be
   written partially/fully in Rust to import `nova_core::api::NovaCoreApi`
   directly without a C shim.
5. **Latency sensitivity on the execution plane:**
   Open-IOV's verbatim submission path achieves `5 µs` null-kernel launch and
   `300+ GB/s` GDDR6 D2D. Any abstraction layer across `nova-core` must keep
   the hot doorbell/GPFIFO/PTE-mirror path lock-light and zero-copy, using
   `nova-core` primarily for control-plane lifecycle, VRAM slicing, and GSP
   transport rather than interposing per-draw overhead.

### 3.3 Impact on Open-IOV Project Goals & Upstream Push Strategy
* **Goal — unmodified stock guest drivers & hardware you own:** Preserved 100%.
  Keeping `vgsp_phys_backend=auto` ensures zero disruption to Linux `6.6`–`7.3`
  and `GB10` users while making `vgsp.ko` ready for `nova-core` on Linux `7.4+`.
* **Goal — upstream Linux inclusion:** Strengthens our upstream RFC by showing
  maintainers a working, concrete 2nd-level `nova-core` client rather than an
  abstract proposal — **while keeping pure-C `master` 100% clean** as a fallback
  if `nova-core` API timelines or drawbacks would otherwise stall upstreaming.

---

## 4. Proposed Incremental Rust Conversion Candidates (Follow-Up PR #2)

Rather than a risky big-bang rewrite of 140k+ lines of hardware-validated C, we
propose converting the **highest-leverage, untrusted-guest-facing isolation
boundaries** incrementally into a `#![no_std]` Rust library (`kernel/rust/`,
opt-in via `CONFIG_VFIO_VGSP_RUST` with identical C fallback for non-Rust
kernels):

| Priority | Component | Current C Site | Why Rust Helps Most |
|---|---|---|---|
| **1 (Highest)** | Guest GSP-RM RPC header & control allowlist validator | `kernel/gsp_rm_emulation.c` | Untrusted guest-RAM bytes parsed on every RPC; Rust slices + checked arithmetic eliminate bounds/overflow bugs and header-length confusion across R570–R620 |
| **2 (High)** | GMMU VER2/VER3 PTE decoder & tenant ownership validator | `kernel/gsp_phys_verbatim.c`, `kernel/bar1_mmu.c` | Pure bitfield/range logic enforcing tenant memory isolation (aperture checks, page-size bounds, `SMSKED_MESSAGE` / physical-range clamping) |
| **3 (High)** | Per-mdev VRAM quota & disjoint FB interval allocator | `kernel/main.c`, `kernel/gsp_phys_booter.c` | Small, self-contained state machine ideal for invariant checks & property testing (zero-overlap proof between tenant VRAM slices) |
| **4 (Medium)** | Native Rust 2nd-level `nova-core` auxiliary client | `kernel/vgsp_nova_core.c` | Directly imports `nova_core::api::NovaCoreApi` on `CONFIG_RUST=y` kernels, avoiding a C wrapper if upstream prefers pure-Rust 2nd-level drivers |

**Keep in C (for now):** hot-path KVM/VFIO/IOMMU/MMU plumbing (`bar1_mmu.c`
`VM_PFNMAP` fault handler, `mdev_compat.c`, `vgsp_host_video.c` kprobes) where
Linux kernel C APIs are mature and Rust abstractions do not yet exist in LTS
kernels.
