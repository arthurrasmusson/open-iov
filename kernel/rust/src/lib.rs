// SPDX-License-Identifier: GPL-2.0
//! Memory-safe `#![no_std]` isolation core for Open-IOV `vgsp.ko`.
//!
//! Isolates the highest-risk untrusted-guest parsing and tenant-boundary
//! invariants from the C VFIO/mdev kernel shell:
//!
//! - [`rpc`]: Guest GSP-RM RPC envelope and control-header bounds validation.
//! - [`gmmu`]: GMMU VER2 (49-bit Turing/Ampere) and VER3 (57-bit Blackwell)
//!   PTE decoding, kind sanitization, and tenant aperture/slice clamping.
//! - [`vram`]: Disjoint per-mdev VRAM quota and non-overlapping interval
//!   allocation with explicit pairwise non-overlap invariant checks.
//! - [`nova_abi`]: Typed `#[repr(C)]` validation and chipset mapping matching
//!   `kernel/include/vgsp_nova_core_abi.h` and upstream `nova-core`.
//!
//! Per `Documentation/gpu/nova/guidelines.rst`, all `unsafe` code is strictly
//! confined to thin `extern "C"` FFI entry points validating raw pointers
//! before delegating to safe Rust functions.

#![cfg_attr(feature = "kernel-obj", no_std)]
#![deny(clippy::arithmetic_side_effects)]
#![warn(missing_docs)]

pub mod gmmu;
pub mod nova_abi;
pub mod rpc;
pub mod vram;

/// Standard Linux negative errno constants returned across the C FFI boundary.
pub const EINVAL: i32 = -22;
/// Out-of-space errno (`-ENOSPC`).
pub const ENOSPC: i32 = -28;
/// Permission / tenant-boundary violation errno (`-EACCES`).
pub const EACCES: i32 = -13;
/// Not-found errno (`-ENOENT`).
pub const ENOENT: i32 = -2;

#[cfg(all(not(test), feature = "kernel-obj"))]
#[panic_handler]
fn vgsp_rs_panic(_info: &core::panic::PanicInfo<'_>) -> ! {
    // Kernel builds compile with `-C panic=abort` and avoid panicking paths
    // via checked arithmetic; trap cleanly if ever reached.
    loop {
        core::hint::spin_loop();
    }
}
