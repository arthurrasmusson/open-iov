# Rust Isolation Components

**Follow-up branch `feat/rust-isolation-components` (stacked on
`feat/nova-core-adoption`), reviewed 18 December 2026.** This page explains
Open-IOV's opt-in `#![no_std]` Rust isolation core (`CONFIG_VFIO_VGSP_RUST` /
`VGSP_RUST=1`), why these exact four components were chosen first, what stays
in C and why, and how reviewers can guide further Rust vs. C boundaries before
upstream Linux submission.

Related pages:
[Nova-Core Adoption Debate](Nova-Core-Adoption-Debate.md) ·
[Nova-Core Integration](Nova-Core-Integration.md) ·
[Upstream Readiness](Upstream-Readiness.md) ·
[GMMU Multi-Tenant Protection](GMMU-Multi-Tenant-Protection.md) ·
[GitHub Issue #10](https://github.com/arthurrasmusson/open-iov/issues/10).

![Open-IOV vGSP — Incremental no_std Rust Isolation Boundary](../assets/rust-isolation-architecture.svg)

---

## 1. Why Incremental Rust on Trust Boundaries (Not a Big-Bang Rewrite)?

Rewriting ~140,000 lines of silicon-validated C (`vgsp.ko`) in Rust all at once
would stall bugfixes and hardware bring-up for 6–12+ months while introducing
regression risk across Turing, Ampere, Blackwell `GB10`, and Windows WDDM.
Conversely, leaving untrusted guest-RAM parsers and tenant-isolation arithmetic
in raw C leaves avoidable memory-safety review burden on the highest-risk trust
boundaries.

`feat/rust-isolation-components` implements the pragmatic middle ground:

* **Opt-in (`VGSP_RUST=0` default, `VGSP_RUST=1` opt-in):** LTS distributions
  without `CONFIG_RUST` (`Ubuntu 24.04 6.8`, `EL10 6.12`, `DGX OS 7.0`) keep
  building with plain `gcc` via identical C fallbacks in
  `kernel/include/vgsp_rust_iso.h`.
* **Zero-`unsafe` business logic:** Per upstream
  [`Documentation/gpu/nova/guidelines.rst`](https://docs.kernel.org/gpu/nova/guidelines.html),
  every line of business logic in `kernel/rust/src/` is safe `#![no_std]` Rust
  with `#![deny(clippy::arithmetic_side_effects)]`; `unsafe` is strictly
  confined to thin `extern "C"` pointer-validation shims.
* **Kernel-safe codegen verified by `objdump`:** Built with
  `--target=x86_64-unknown-none` (`-C panic=abort -C code-model=kernel -C
  no-redzone=yes`), producing **zero SSE/XMM/AVX instructions** and linking
  cleanly into `vgsp.ko` with `0` `W=1` warnings and `ELF AUDIT PASS`.

---

## 2. The Four Components Converted in PR #2 (`kernel/rust/src/`)

| Module | C Counterpart | Trust-Boundary Invariants Enforced in Rust | Exported C FFI |
|---|---|---|---|
| **`rpc.rs`** | `kernel/gsp_rm_emulation.c` | Validates R570 (`24 B`) and R620 (`40 B`) `GSP_RM_CONTROL` headers with checked subtraction/addition (`msg_len >= hdr_len`, `params_size <= avail`, hard `1 MiB` payload cap). | `vgsp_rs_rpc_validate_ctrl()` |
| **`gmmu.rs`** | `kernel/gsp_phys_verbatim.c`, `kernel/bar1_mmu.c` | Decodes VER2 (49-bit Turing/Ampere) and VER3 (57-bit Blackwell) leaf PTEs, preserves `SMSKED_MESSAGE` (`0x0f`), rejects `Peer` aperture (`-EACCES`), and enforces tenant `VidMem` slice and `SysMem` bounds. | `vgsp_rs_gmmu_validate_pte()` |
| **`vram.rs`** | `kernel/main.c`, `kernel/gsp_phys_booter.c` | Fixed-capacity 32-tenant `#![no_std]` disjoint FB interval allocator with explicit pairwise non-overlap invariant checker (`invariant_disjoint()`), checked power-of-two alignment, and overcommit rejection (`-ENOSPC`). | `vgsp_rs_vram_{init,alloc,free,check_disjoint}()` |
| **`nova_abi.rs`** | `kernel/vgsp_nova_core.c` | Typed `#[repr(C)]` validation of `nova_core_vgpu_spec` (exact ABI version + `drm_nova_architecture` mapping) and `nova_core_vgpu_static_info` (monotonic non-overflowing FB regions). | `vgsp_rs_nova_validate_{spec,static_info}()` |

---

## 3. What Intentionally Stays in C (and Why)

* **Linux VFIO / mdev / MMU plumbing** (`main.c`, `mdev_compat.c`, `bar1_mmu.c`
  `VM_PFNMAP` fault handler, `ioctl.c`, `irq.c`): Mature kernel C UAPI whose
  Rust abstractions do not exist on Linux `6.6`–`7.0`.
* **Verbatim hardware submission hot path** (`gsp_phys_verbatim.c`): Keep zero
  per-submission FFI overhead until Rust kernel DMA/MMIO abstractions mature
  and paired latency A/B benchmarks prove parity (`5 µs` launch, `<50 µs`
  Vulkan RTT).
* **Experimental host video kprobes** (`vgsp_host_video.c`): Dual-gated OFF by
  default and inherently tied to Linux `kprobe`/`vmf_insert_pfn_prot` C hooks.

---

## 4. Verification & Build Commands

```bash
# 1. Offline Rust unit & invariant suite (7/7 PASS, 0 external crates)
cd kernel/rust && cargo test --offline

# 2. Build real Linux kernel vgsp.ko linking #![no_std] Rust core (0 W=1 warnings, 0 SSE/XMM)
make -C kernel clean
make -C kernel VGSP_RUST=1 VGSP_NOVA_CORE=1 VGSP_DEBUG=0 W=1 -j$(nproc)
make -C kernel VGSP_RUST=1 VGSP_DEBUG=0 elf-audit

# 3. Full fast acceptance suite (verifies both VGSP_RUST=0 and VGSP_RUST=1 builds + cargo test)
make test-fast
```

**Questions for reviewers (`@DemiMarie` & community):**
1. Are these four boundaries (`rpc.rs`, `gmmu.rs`, `vram.rs`, `nova_abi.rs`)
   the right initial Rust wedge, or would you prioritize a different boundary
   (e.g., BAR0 trap dispatch or pushbuffer method scanning)?
2. For an upstream Linux RFC, would maintainers prefer pure C `master` first,
   the `nova-core` auxiliary client + Rust isolation core, or a native Rust
   2nd-level `nova-core` crate using `kernel::auxiliary` directly once
   `nova-core`'s RM/FIFO/GR/CE APIs land?
