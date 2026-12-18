# Upstream Linux Kernel Submission Readiness (`vgsp`)

> **Living readiness ledger** tracking how ready Open-IOV `vgsp.ko` is before
> submitting our upstream Linux kernel RFC / patch series to `kvm@vger.kernel.org`,
> `nova-gpu@lists.linux.dev`, `dri-devel@lists.freedesktop.org`,
> `nouveau@lists.freedesktop.org`, `linux-pci@vger.kernel.org`, and
> `linux-kernel@vger.kernel.org`.
>
> **Updated:** 2026-12-18 (`v1.0.5` baseline on `master`; adopted Option 3 track
> on `feat/nova-core-adoption` PR #12 + stacked `feat/rust-isolation-components`
> PR #13).

---

## 1. Two Parallel Upstream Tracks (Option 3 Adopted, Pure-C Retained as Fallback)

Based on the weighted 10-criterion analysis in the
[Nova-Core Adoption Debate](https://open-iov.org/index.php/Nova-Core_Adoption_Debate)
(**Option 3: `8.78 / 10.00`** vs. Option 2 Pure-C `8.08`, Option 4 Full Rust
`4.61`, Option 1 Exclusive `nova-core` `3.64`), Open-IOV has **adopted Option 3
(Track B)** as its target upstream architecture while keeping **Track A (pure-C
`master`)** 100% green as our immediate shipping and fallback baseline:

| Track | Branch / Status | 1st-Level GPU/GSP Owner | Language Boundary | Best Fit |
|---|---|---|---|---|
| **Track B (Adopted - Option 3): `nova-core` 2nd-Level User + Optional Rust Isolation Core** | `feat/nova-core-adoption` (PR #12) + `feat/rust-isolation-components` (PR #13) | Upstream `drivers/gpu/nova-core/` via Linux `auxiliary_bus` (`nova-core.vgsp`), with standalone fallback when `nova-core` is absent | C VFIO/mdev shell + firmware-independent C ABI (`include/linux/nova_core_vgpu.h`) + optional `#![no_std]` Rust isolation core (`CONFIG_VFIO_VGSP_RUST`) | Long-term upstream Linux `7.4+` alignment with `nova-core` & `nova-drm`, eliminating duplicated GSP boot code and adding memory-safe parsing/validation |
| **Track A (Fallback - Option 2): Pure-C Standalone VFIO Driver** | `master` (`v1.0.5` + EL10 RPM + upstream docs) | Self-contained `drivers/vfio/pci/vgsp/` (`request_firmware()`) | 100% C (Linux `6.6` to `7.4+`) | Immediate shipping on LTS kernels (`6.6` to `7.3`) & `GB10` SoCs; zero dependency on unfinished `nova-core` RM/FIFO/GR/CE APIs |

**Decision rule:** Track B (PR #12 + PR #13) is our adopted upstream architecture
and is open for feedback on Issue
[#10](https://github.com/arthurrasmusson/open-iov/issues/10), PR
[#12](https://github.com/arthurrasmusson/open-iov/pull/12), and PR
[#13](https://github.com/arthurrasmusson/open-iov/pull/13). If upstream
`nova-core` gaps or ecosystem constraints ever stall upstream progress, Track A
(`master`) remains 100% clean and ready to go upstream directly in C.

---

## 2. Hard Upstream Acceptance Gates (Current Assessment)

| # | Upstream Kernel Gate | Current State (`2026-12-18`) | Track A (Pure C `master`) | Track B (`nova-core` + Rust) | Remaining Pre-Patch-Series Action |
|---|---|---|---|---|---|
| 1 | `W=1` compiler warnings (`DEBUG={0,1}`) | **0 warnings, 0 errors** across all configs (4-way on `master`, 8-way on `feat/nova-core-adoption`, Rust-enabled `W=1` on `feat/rust-isolation-components`) | **READY** | **READY** | None |
| 2 | `scripts/checkpatch.pl --strict` | **0 errors, 0 warnings, 0 checks** on all new/modified kernel code; **0 errors** across entire `kernel/` tree (`13,479` lines) | **READY** | **READY** | Address residual pre-existing line-length/deep-indent warnings when decomposing monoliths |
| 3 | `SPDX-License-Identifier: GPL-2.0` & `MODULE_*` metadata | 100% compliant (`//` in `.c`, `/* */` in `.h`), deduplicated `MODULE_*` | **READY** | **READY** | None |
| 4 | Release attack surface (`VGSP_DEBUG=0` & `elf-audit`) | **`ELF AUDIT PASS`**: `0` forbidden debug/fault hooks, `61` (`master`) / `62` (`nova-core`) operational params | **READY** | **READY** | Further prune bring-up params to minimal documented sysfs/module ABI for upstream v1 |
| 5 | `EXPORT_SYMBOL` hygiene | Pruned `206 -> 12` `EXPORT_SYMBOL_GPL` | **READY** | **READY** | Prune remaining out-of-tree test exports for upstream in-tree submission |
| 6 | `Kconfig` / `Makefile` / `MAINTAINERS` / `Documentation/` | Modern `CONFIG_VFIO_VGSP` (`DEBUG`, `MIGRATION`, `NOVA_CORE`, `RUST`, `EXP_HOST_VIDEO`); `docs/upstream.md` + Nova-Core integration docs | **READY FOR RFC** | **READY FOR RFC** | Add in-tree `Documentation/driver-api/vfio-vgsp.rst`, `Documentation/ABI/testing/sysfs-driver-vgsp`, and `MAINTAINERS` patch in v1 series |
| 7 | Firmware loading (`request_firmware()` only, zero embedded hex arrays) | GSP ELF uses `request_firmware()`, **but** 5 legacy Turing booter/registry hex headers (`gsp_phys_booter_*_img.h`, `gsp_phys_gsp_rm_boot_img.h`, `gsp_phys_sec2_bl.h`, `gsp_phys_registry_img.h`) still exist in-tree for standalone Turing boot | **BLOCKER FOR MERGE** (OK for initial architecture RFC) | **SOLVED on `nova-core` path** (`nova-core` loads all firmware via `request_firmware()`) | Replace remaining 5 standalone hex headers with `request_firmware()` from `linux-firmware` (`nvidia/tu102/gsp/booter_*.bin`) before non-RFC patch v1 |
| 8 | Out-of-tree `LINUX_VERSION_CODE` `#ifdef`s | Isolated primarily in `include/vgsp_compat.h` & `mdev_compat.c` | **NEEDS STRIP IN UPSTREAM SERIES** | **NEEDS STRIP IN UPSTREAM SERIES** | Strip `LINUX_VERSION_CODE` and `mdev_compat.c` when formatting patches against `linux-next` (keep in out-of-tree DKMS repo) |
| 9 | Monolith decomposition for reviewable patch series | `gsp_sema_service.c` (~68k LOC) & `gsp_phys_booter.c` (~69k LOC) exceed LKML per-patch review size | **REQUIRED FOR PATCH v1** (OK for architecture RFC) | **PARTIALLY REDUCED** (`nova-core` removes Falcon/FWSEC/VBIOS/GSP-boot from `vgsp`; Rust PR isolates RPC/GMMU/VRAM units) | Split into `<2,500`-line bisectable compilation units targeting a focused Turing v1 RFC (~15k to 25k LOC) |
| 10 | `sparse` (`C=1`) endianness / `__iomem` / `__user` audit | `sparse` not yet run in CI | **PENDING** | **PENDING** | Install `sparse`, fix all `__le32`/`__le64`/`__iomem`/`__user` annotations |
| 11 | Multi-hour silicon verification & zero regressions | **100% PASS**: Turing `TU104` 3-hour 297/297-cycle 3-OS soak (`0` faults, `0` unexpected `journalctl -k -p warning`), `EXP=0` 2-VM MT + clean rebind, 2x DGX Spark `GB10` 4-phase soak (`DeepSeek-V4.1-Flash-1017` `TP=2`, 2-VM `39,659.2 GFLOP/s` Jain `0.941`, `faults=0/0`), live `auxiliary_bus` bind/detach | **VERIFIED** | **VERIFIED** (see PR #12 / PR #13 test matrix) | Re-verify after monolith split & `request_firmware()` migration |

---

## 3. Honest Readiness Verdict (2026-12-18)

* **Ready NOW for an Upstream Architecture RFC (`[RFC]` cover letter + design questions to VFIO, DRM, and `nova-core` maintainers):** **YES (100% ready on both tracks).**
  The critical questions (subsystem placement `drivers/vfio/pci/vgsp/` vs `drivers/gpu/`, 2nd-level `nova-core` auxiliary-bus C API `include/linux/nova_core_vgpu.h` vs standalone C driver, Rust vs C boundary for isolation-critical code, and Turing-first v1 scoping) should be resolved with maintainers *before* spending weeks decomposing 140k lines into a final patchset.
* **Ready for a final mergeable `[PATCH v1]` pull request to `linux-next`:** **NOT YET: 4 well-scoped engineering tasks remain** (tracked in section 2, rows 7 to 10):
  1. Remove the 5 remaining embedded hex firmware headers on the standalone path in favor of `request_firmware()` (already eliminated when running over `nova-core`).
  2. Strip `LINUX_VERSION_CODE` / `mdev_compat.c` in the upstream patch branch (kept only in the out-of-tree DKMS tree).
  3. Run and clear `sparse` (`C=1`).
  4. Decompose `gsp_phys_booter.c` and `gsp_sema_service.c` into reviewable `<2,500`-line patches for a focused Turing v1 series (followed by Ampere/Blackwell/GB10/migration).

---

## 4. Target Upstream Maintainers & Lists (Verified Against `torvalds/linux v7.4-rc7` `MAINTAINERS`)

| Subsystem | Maintainers / Lists |
|---|---|
| **VFIO / mdev** | Alex Williamson `<alex@shazbot.org>`, Jason Gunthorpe `<jgg@nvidia.com>`, Kevin Tian `<kevin.tian@intel.com>`, Kirti Wankhede `<kwankhede@nvidia.com>`, `kvm@vger.kernel.org` |
| **DRM / `nova-core` / Rust** | Danilo Krummrich `<dakr@kernel.org>`, Alexandre Courbot `<acourbot@nvidia.com>`, Alice Ryhl `<aliceryhl@google.com>`, Dave Airlie `<airlied@redhat.com>`, Simona Vetter `<simona.vetter@ffwll.ch>`, Lyude Paul `<lyude.paul@maintainer.cc>`, `nova-gpu@lists.linux.dev`, `dri-devel@lists.freedesktop.org`, `nouveau@lists.freedesktop.org` |
| **PCI / LKML** | Bjorn Helgaas `<bhelgaas@google.com>`, `linux-pci@vger.kernel.org`, `linux-kernel@vger.kernel.org` |

See also:
* [Nova-Core Adoption Debate](https://open-iov.org/index.php/Nova-Core_Adoption_Debate) (weighted 10-criterion scoring model and formal Option 3 recommendation)
* [Nova-Core Integration](https://open-iov.org/index.php/Nova-Core_Integration) (PR #12: `https://github.com/arthurrasmusson/open-iov/pull/12`)
* [Rust Isolation Components](https://open-iov.org/index.php/Rust_Isolation_Components) (PR #13: `https://github.com/arthurrasmusson/open-iov/pull/13`)
* [Upstream Readiness](https://open-iov.org/index.php/Upstream_Readiness)
