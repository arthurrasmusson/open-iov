// SPDX-License-Identifier: GPL-2.0
//! Disjoint per-mdev VRAM quota and non-overlapping FB interval allocator.
//!
//! Enforces strict pairwise non-overlap between active tenant VRAM slices and
//! checked alignment/bounds arithmetic across up to [`MAX_TENANTS`] concurrent
//! mediated devices.

use crate::{EINVAL, ENOENT, ENOSPC};

/// Maximum concurrent vGPU tenants tracked by the interval table.
pub const MAX_TENANTS: usize = 32;

/// One allocated tenant VRAM slice `[base, base + size)`.
#[repr(C)]
#[derive(Debug, Clone, Copy, Default, PartialEq, Eq)]
pub struct VramSlice {
    /// Opaque tenant identifier (non-zero when active).
    pub owner_id: u64,
    /// Inclusive physical FB byte offset.
    pub base: u64,
    /// Slice length in bytes.
    pub size: u64,
    /// True while allocated to `owner_id`.
    pub active: bool,
}

/// Fixed-capacity `#![no_std]` disjoint VRAM interval allocator.
#[repr(C)]
#[derive(Debug, Clone, Copy)]
pub struct VramPool {
    /// Inclusive pool start offset in physical FB.
    pub pool_base: u64,
    /// Total pool size in bytes.
    pub pool_size: u64,
    /// Active tenant slices.
    pub slices: [VramSlice; MAX_TENANTS],
}

impl VramPool {
    /// Create a new empty VRAM pool spanning `[pool_base, pool_base + pool_size)`.
    pub const fn new(pool_base: u64, pool_size: u64) -> Self {
        Self {
            pool_base,
            pool_size,
            slices: [VramSlice {
                owner_id: 0,
                base: 0,
                size: 0,
                active: false,
            }; MAX_TENANTS],
        }
    }

    /// Return the total allocated VRAM bytes across all active tenants.
    pub fn used_bytes(&self) -> u64 {
        let mut total = 0u64;
        for s in &self.slices {
            if s.active {
                total = total.saturating_add(s.size);
            }
        }
        total
    }

    /// Verify that all active slices stay within `[pool_base, pool_base + pool_size)`
    /// and are strictly pairwise disjoint.
    pub fn invariant_disjoint(&self) -> bool {
        let Some(pool_end) = self.pool_base.checked_add(self.pool_size) else {
            return false;
        };
        for i in 0..MAX_TENANTS {
            let a = &self.slices[i];
            if !a.active {
                continue;
            }
            let Some(a_end) = a.base.checked_add(a.size) else {
                return false;
            };
            if a.size == 0 || a.base < self.pool_base || a_end > pool_end {
                return false;
            }
            for j in (i.saturating_add(1))..MAX_TENANTS {
                let b = &self.slices[j];
                if !b.active {
                    continue;
                }
                let Some(b_end) = b.base.checked_add(b.size) else {
                    return false;
                };
                if a.base < b_end && b.base < a_end {
                    return false;
                }
            }
        }
        true
    }

    fn overlaps(&self, base: u64, end: u64) -> Option<u64> {
        let mut max_end = None;
        for s in &self.slices {
            if !s.active {
                continue;
            }
            let Some(s_end) = s.base.checked_add(s.size) else {
                return Some(u64::MAX);
            };
            if base < s_end && s.base < end {
                max_end = Some(match max_end {
                    Some(cur) if cur >= s_end => cur,
                    _ => s_end,
                });
            }
        }
        max_end
    }

    /// Allocate an `align`-aligned disjoint VRAM slice for `owner_id`.
    pub fn alloc(&mut self, owner_id: u64, size: u64, align: u64) -> Result<u64, i32> {
        if owner_id == 0 || size == 0 {
            return Err(EINVAL);
        }
        let align = if align == 0 { 4096 } else { align };
        if !align.is_power_of_two() {
            return Err(EINVAL);
        }
        let pool_end = self.pool_base.checked_add(self.pool_size).ok_or(EINVAL)?;
        let free_slot = self
            .slices
            .iter()
            .position(|s| !s.active)
            .ok_or(ENOSPC)?;

        let mask = align.wrapping_sub(1);
        let mut cand = self.pool_base.checked_add(mask).ok_or(ENOSPC)? & !mask;
        loop {
            let end = cand.checked_add(size).ok_or(ENOSPC)?;
            if end > pool_end {
                return Err(ENOSPC);
            }
            match self.overlaps(cand, end) {
                None => {
                    self.slices[free_slot] = VramSlice {
                        owner_id,
                        base: cand,
                        size,
                        active: true,
                    };
                    debug_assert!(self.invariant_disjoint());
                    return Ok(cand);
                }
                Some(conflict_end) => {
                    cand = conflict_end.checked_add(mask).ok_or(ENOSPC)? & !mask;
                }
            }
        }
    }

    /// Release all slices owned by `owner_id`, returning bytes freed.
    pub fn free_owner(&mut self, owner_id: u64) -> Result<u64, i32> {
        if owner_id == 0 {
            return Err(EINVAL);
        }
        let mut freed = 0u64;
        let mut found = false;
        for s in &mut self.slices {
            if s.active && s.owner_id == owner_id {
                freed = freed.saturating_add(s.size);
                *s = VramSlice::default();
                found = true;
            }
        }
        if !found {
            return Err(ENOENT);
        }
        Ok(freed)
    }
}

/// C FFI: initialize a [`VramPool`].
///
/// # Safety
/// `pool` must point to valid writable memory for a [`VramPool`].
#[no_mangle]
pub unsafe extern "C" fn vgsp_rs_vram_init(
    pool: *mut VramPool,
    pool_base: u64,
    pool_size: u64,
) -> i32 {
    if pool.is_null() || pool_size == 0 || pool_base.checked_add(pool_size).is_none() {
        return EINVAL;
    }
    // SAFETY: caller guarantees valid writable pointer.
    unsafe { *pool = VramPool::new(pool_base, pool_size) };
    0
}

/// C FFI: allocate a disjoint slice from [`VramPool`].
///
/// # Safety
/// `pool` and `out_base` must be valid writable pointers.
#[no_mangle]
pub unsafe extern "C" fn vgsp_rs_vram_alloc(
    pool: *mut VramPool,
    owner_id: u64,
    size: u64,
    align: u64,
    out_base: *mut u64,
) -> i32 {
    if pool.is_null() || out_base.is_null() {
        return EINVAL;
    }
    // SAFETY: caller guarantees valid exclusive pointer.
    let p = unsafe { &mut *pool };
    match p.alloc(owner_id, size, align) {
        Ok(base) => {
            // SAFETY: caller guarantees valid writable pointer.
            unsafe { *out_base = base };
            0
        }
        Err(e) => e,
    }
}

/// C FFI: free all slices owned by `owner_id`.
///
/// # Safety
/// `pool` must be a valid exclusive pointer.
#[no_mangle]
pub unsafe extern "C" fn vgsp_rs_vram_free(pool: *mut VramPool, owner_id: u64) -> i32 {
    if pool.is_null() {
        return EINVAL;
    }
    // SAFETY: caller guarantees valid exclusive pointer.
    let p = unsafe { &mut *pool };
    match p.free_owner(owner_id) {
        Ok(_) => 0,
        Err(e) => e,
    }
}

/// C FFI: check pairwise non-overlap invariant (`1` = valid, `0` = violated).
///
/// # Safety
/// `pool` must be a valid readable pointer.
#[no_mangle]
pub unsafe extern "C" fn vgsp_rs_vram_check_disjoint(pool: *const VramPool) -> i32 {
    if pool.is_null() {
        return 0;
    }
    // SAFETY: caller guarantees valid readable pointer.
    if unsafe { (*pool).invariant_disjoint() } {
        1
    } else {
        0
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn enforces_disjoint_slices_reuse_and_overcommit_rejection() {
        let mut pool = VramPool::new(0x0400_0000, 6u64 << 30);
        let a = pool.alloc(1, 2u64 << 30, 1u64 << 21).unwrap();
        let b = pool.alloc(2, 4u64 << 30, 1u64 << 21).unwrap();
        assert_eq!(a, 0x0400_0000);
        assert_eq!(b, 0x0400_0000 + (2u64 << 30));
        assert!(pool.invariant_disjoint());
        assert_eq!(pool.used_bytes(), 6u64 << 30);

        // Overcommit must fail with -ENOSPC.
        assert_eq!(pool.alloc(3, 1u64 << 30, 1u64 << 21), Err(ENOSPC));

        // Free tenant 1 and reuse its exact 2 GiB slot cleanly.
        assert_eq!(pool.free_owner(1).unwrap(), 2u64 << 30);
        let c = pool.alloc(3, 2u64 << 30, 1u64 << 21).unwrap();
        assert_eq!(c, a);
        assert!(pool.invariant_disjoint());
    }
}
