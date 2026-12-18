// SPDX-License-Identifier: GPL-2.0
//! GMMU VER2 (Turing/Ampere 49-bit) and VER3 (Blackwell 57-bit) PTE decoder,
//! kind sanitizer, and tenant aperture/slice bounds validator.

use crate::{EACCES, EINVAL};

/// Decoded GMMU aperture classification.
#[repr(u32)]
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum GmmuAperture {
    /// Local physical video memory (GDDR6/6X/7).
    VidMem = 0,
    /// Peer GPU memory (rejected for unprivileged guests).
    Peer = 1,
    /// Coherent system memory (host/guest RAM).
    SysMemCoh = 2,
    /// Non-coherent system memory.
    SysMemNcoh = 3,
}

impl GmmuAperture {
    fn from_raw(raw: u32) -> Result<Self, i32> {
        match raw {
            0 => Ok(Self::VidMem),
            1 => Ok(Self::Peer),
            2 => Ok(Self::SysMemCoh),
            3 => Ok(Self::SysMemNcoh),
            _ => Err(EINVAL),
        }
    }
}

/// Decoded and tenant-validated GMMU leaf PTE.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct ValidatedPte {
    /// Physical address (FB offset for `VidMem`, guest/system PA for `SysMem*`).
    pub phys_addr: u64,
    /// Verified aperture.
    pub aperture: GmmuAperture,
    /// Sanitized PTE kind (`0x0f` = `SMSKED_MESSAGE` preserved).
    pub kind: u8,
}

/// Sanitize a Turing/Ampere VER2 PTE kind, preserving `SMSKED_MESSAGE` (`0x0f`).
pub fn sanitize_ver2_kind(kind: u8) -> u8 {
    match kind {
        0x00 | 0x01 | 0x02 | 0x03 | 0x04 | 0x05 | 0x06 | 0x0f => kind,
        0x08 | 0x09 => 0x06,
        0x0a => 0x02,
        0x0b => 0x01,
        0x0c => 0x03,
        0x0d => 0x04,
        0x0e => 0x05,
        _ => 0x06,
    }
}

/// Decode and validate a GMMU VER2 or VER3 leaf PTE against tenant boundaries.
///
/// - Rejects invalid PTEs (`bit 0 == 0`) with `-EINVAL`.
/// - Rejects `Peer` aperture (`1`) with `-EACCES`.
/// - For `VidMem`: verifies `phys_addr` + `4096` falls strictly inside
///   `[slice_base, slice_base + slice_size]`.
/// - For `SysMem*`: verifies `phys_addr` + `4096` falls strictly below
///   `sys_limit` (when `sys_limit != 0`).
pub fn validate_leaf_pte(
    is_ver3: bool,
    pte: u64,
    slice_base: u64,
    slice_size: u64,
    sys_limit: u64,
) -> Result<ValidatedPte, i32> {
    if (pte & 1) == 0 {
        return Err(EINVAL);
    }

    let raw_ap = ((pte >> 1) & 0x3) as u32;
    let aperture = GmmuAperture::from_raw(raw_ap)?;
    if aperture == GmmuAperture::Peer {
        return Err(EACCES);
    }

    let (phys_addr, kind) = if is_ver3 {
        // Blackwell VER3: PA stored at bits 51:12 (shifted by 12), kind at 59:52.
        let pa = if aperture == GmmuAperture::VidMem {
            pte & 0x0000_00ff_ffff_f000u64
        } else {
            pte & 0x000f_ffff_ffff_f000u64
        };
        let k = ((pte >> 52) & 0xff) as u8;
        (pa, k)
    } else {
        // Turing/Ampere VER2: page number in bits 53:8 -> byte address = (bits 53:8) << 12
        // (lower 4 bits of bits 53:8 are page-aligned).
        let pfn = (pte >> 8) & 0x0000_3fff_ffff_ffffu64;
        let pa = pfn.checked_shl(12).ok_or(EINVAL)?;
        let raw_k = ((pte >> 56) & 0xff) as u8;
        (pa, sanitize_ver2_kind(raw_k))
    };

    let page_end = phys_addr.checked_add(4096).ok_or(EACCES)?;
    match aperture {
        GmmuAperture::VidMem => {
            let slice_end = slice_base.checked_add(slice_size).ok_or(EINVAL)?;
            if slice_size == 0 || phys_addr < slice_base || page_end > slice_end {
                return Err(EACCES);
            }
        }
        GmmuAperture::SysMemCoh | GmmuAperture::SysMemNcoh => {
            if sys_limit != 0 && page_end > sys_limit {
                return Err(EACCES);
            }
        }
        GmmuAperture::Peer => return Err(EACCES),
    }

    Ok(ValidatedPte {
        phys_addr,
        aperture,
        kind,
    })
}

/// C FFI entry point for [`validate_leaf_pte`].
///
/// # Safety
/// `out_pa` and `out_ap`, when non-null, must point to valid writable storage.
#[no_mangle]
pub unsafe extern "C" fn vgsp_rs_gmmu_validate_pte(
    is_ver3: bool,
    pte: u64,
    slice_base: u64,
    slice_size: u64,
    sys_limit: u64,
    out_pa: *mut u64,
    out_ap: *mut u32,
) -> i32 {
    match validate_leaf_pte(is_ver3, pte, slice_base, slice_size, sys_limit) {
        Ok(v) => {
            if !out_pa.is_null() {
                // SAFETY: caller guarantees valid writable pointer when non-null.
                unsafe { *out_pa = v.phys_addr };
            }
            if !out_ap.is_null() {
                // SAFETY: caller guarantees valid writable pointer when non-null.
                unsafe { *out_ap = v.aperture as u32 };
            }
            0
        }
        Err(e) => e,
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn validates_ver2_vidmem_and_sysmem_ptes() {
        // VER2 VidMem at 0x0500_0000 inside [0x0400_0000, +2 GiB)
        let pte = 1u64 | (0u64 << 1) | ((0x0500_0000u64 >> 12) << 8) | (0x0fu64 << 56);
        let v = validate_leaf_pte(false, pte, 0x0400_0000, 2u64 << 30, 0).unwrap();
        assert_eq!(v.phys_addr, 0x0500_0000);
        assert_eq!(v.aperture, GmmuAperture::VidMem);
        assert_eq!(v.kind, 0x0f);

        // Out-of-slice VidMem must be rejected with -EACCES.
        let bad_pte = 1u64 | (0u64 << 1) | ((0x0200_0000u64 >> 12) << 8);
        assert_eq!(
            validate_leaf_pte(false, bad_pte, 0x0400_0000, 2u64 << 30, 0),
            Err(EACCES)
        );
    }

    #[test]
    fn validates_ver3_sysmem_and_rejects_peer() {
        // VER3 SysMemCoh at 0x1_2345_0000 under 128 GiB limit.
        let pte = 1u64 | (2u64 << 1) | 0x1_2345_0000u64 | (0x0fu64 << 52);
        let v = validate_leaf_pte(true, pte, 0, 0, 128u64 << 30).unwrap();
        assert_eq!(v.phys_addr, 0x1_2345_0000);
        assert_eq!(v.aperture, GmmuAperture::SysMemCoh);
        assert_eq!(v.kind, 0x0f);

        // Peer aperture must be rejected with -EACCES.
        let peer_pte = 1u64 | (1u64 << 1) | 0x1000_0000u64;
        assert_eq!(validate_leaf_pte(true, peer_pte, 0, 0, 0), Err(EACCES));
    }
}
