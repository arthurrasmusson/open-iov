// SPDX-License-Identifier: GPL-2.0
//! Typed Rust validation matching `kernel/include/vgsp_nova_core_abi.h` and
//! upstream `include/uapi/drm/nova_drm.h` (`torvalds/linux v7.4-rc7`).

use crate::EINVAL;

/// Expected ABI version (`VGSP_NOVA_CORE_ABI_VERSION`).
pub const NOVA_ABI_VERSION: u32 = 1;
/// Maximum FB regions in `NovaCoreVgpuStaticInfo`.
pub const MAX_FB_REGIONS: usize = 8;

/// `vgsp_gpu_arch` numeric equivalents.
pub const VGSP_ARCH_TU104: u32 = 0;
/// Ampere `GA10x`.
pub const VGSP_ARCH_GA102: u32 = 1;
/// Blackwell SoC `GB10B`.
pub const VGSP_ARCH_GB10B: u32 = 2;
/// Blackwell PCIe `GB20x`.
pub const VGSP_ARCH_GB202: u32 = 3;

/// C-layout mirror of `struct nova_core_vgpu_spec`.
#[repr(C)]
#[derive(Debug, Clone, Copy, Default)]
pub struct NovaCoreVgpuSpec {
    /// Architecture ID (`enum drm_nova_architecture`).
    pub architecture: u32,
    /// Chipset ID (`enum drm_nova_chipid`).
    pub chipid: u32,
    /// Major silicon revision.
    pub rev_major: u8,
    /// Minor silicon revision.
    pub rev_minor: u8,
    /// Total SR-IOV VFs (0 on consumer GeForce cards).
    pub sriov_total_vfs: u16,
    /// Non-zero if FSP PRC vGPU mode is enabled.
    pub vgpu_mode_enabled: u32,
    /// PCI BAR1 VRAM aperture size in bytes.
    pub bar1_size: u64,
}

/// C-layout mirror of `struct nova_core_vgpu_fb_region`.
#[repr(C)]
#[derive(Debug, Clone, Copy, Default)]
pub struct NovaCoreVgpuFbRegion {
    /// Inclusive start FB byte offset.
    pub start: u64,
    /// Exclusive end FB byte offset.
    pub end: u64,
}

/// C-layout mirror of `struct nova_core_vgpu_static_info`.
#[repr(C)]
#[derive(Debug, Clone, Copy)]
pub struct NovaCoreVgpuStaticInfo {
    /// NUL-terminated full GPU marketing name.
    pub gpu_name: [u8; 64],
    /// NUL-terminated short GPU name.
    pub gpu_short_name: [u8; 64],
    /// 16-byte SHA-1 GPU identifier.
    pub gpu_gid: [u8; 16],
    /// Physical FB address of BAR1 PDE base.
    pub bar1_pde_base: u64,
    /// Exclusive end of physical FB address space.
    pub total_fb_end: u64,
    /// Total usable VRAM size in bytes.
    pub vram_size: u64,
    /// Valid entries in `fb_regions` (`<= 8`).
    pub nr_fb_regions: u32,
    /// Alignment padding (zero).
    pub pad: u32,
    /// Usable physical FB regions.
    pub fb_regions: [NovaCoreVgpuFbRegion; MAX_FB_REGIONS],
}

/// Validate a `NovaCoreVgpuSpec` and map it to `enum vgsp_gpu_arch`.
pub fn validate_spec(abi_version: u32, spec: &NovaCoreVgpuSpec) -> Result<u32, i32> {
    if abi_version != NOVA_ABI_VERSION {
        return Err(EINVAL);
    }
    let arch = match spec.architecture {
        0x16 => VGSP_ARCH_TU104,
        0x17 => VGSP_ARCH_GA102,
        0x1a => VGSP_ARCH_GB10B,
        0x1b => VGSP_ARCH_GB202,
        _ => return Err(EINVAL),
    };
    Ok(arch)
}

/// Validate `NovaCoreVgpuStaticInfo` FB regions for strict monotonicity/bounds.
pub fn validate_static_info(info: &NovaCoreVgpuStaticInfo) -> Result<u64, i32> {
    let nr = info.nr_fb_regions as usize;
    if nr > MAX_FB_REGIONS {
        return Err(EINVAL);
    }
    let mut summed = 0u64;
    for r in info.fb_regions.iter().take(nr) {
        if r.end < r.start {
            return Err(EINVAL);
        }
        if info.total_fb_end != 0 && r.end > info.total_fb_end {
            return Err(EINVAL);
        }
        let len = r.end.checked_sub(r.start).ok_or(EINVAL)?;
        summed = summed.checked_add(len).ok_or(EINVAL)?;
    }
    Ok(summed)
}

/// C FFI: validate `nova-core` ABI version + `NovaCoreVgpuSpec`.
///
/// # Safety
/// `spec` must be a valid readable pointer; `out_arch`, if non-null, must be writable.
#[no_mangle]
pub unsafe extern "C" fn vgsp_rs_nova_validate_spec(
    abi_version: u32,
    spec: *const NovaCoreVgpuSpec,
    out_arch: *mut u32,
) -> i32 {
    if spec.is_null() {
        return EINVAL;
    }
    // SAFETY: caller guarantees valid readable pointer.
    match validate_spec(abi_version, unsafe { &*spec }) {
        Ok(arch) => {
            if !out_arch.is_null() {
                // SAFETY: caller guarantees valid writable pointer when non-null.
                unsafe { *out_arch = arch };
            }
            0
        }
        Err(e) => e,
    }
}

/// C FFI: validate `NovaCoreVgpuStaticInfo` FB region integrity.
///
/// # Safety
/// `info` must be a valid readable pointer; `out_sum_bytes`, if non-null, writable.
#[no_mangle]
pub unsafe extern "C" fn vgsp_rs_nova_validate_static_info(
    info: *const NovaCoreVgpuStaticInfo,
    out_sum_bytes: *mut u64,
) -> i32 {
    if info.is_null() {
        return EINVAL;
    }
    // SAFETY: caller guarantees valid readable pointer.
    match validate_static_info(unsafe { &*info }) {
        Ok(sum) => {
            if !out_sum_bytes.is_null() {
                // SAFETY: caller guarantees valid writable pointer when non-null.
                unsafe { *out_sum_bytes = sum };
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
    fn validates_spec_and_rejects_bad_abi_or_arch() {
        let mut s = NovaCoreVgpuSpec {
            architecture: 0x16,
            chipid: 0x164,
            bar1_size: 256 << 20,
            ..Default::default()
        };
        assert_eq!(validate_spec(NOVA_ABI_VERSION, &s), Ok(VGSP_ARCH_TU104));
        assert_eq!(validate_spec(NOVA_ABI_VERSION + 1, &s), Err(EINVAL));
        s.architecture = 0x1b;
        assert_eq!(validate_spec(NOVA_ABI_VERSION, &s), Ok(VGSP_ARCH_GB202));
        s.architecture = 0xff;
        assert_eq!(validate_spec(NOVA_ABI_VERSION, &s), Err(EINVAL));
    }

    #[test]
    fn validates_static_info_fb_regions() {
        let mut info = NovaCoreVgpuStaticInfo {
            gpu_name: [0; 64],
            gpu_short_name: [0; 64],
            gpu_gid: [0; 16],
            bar1_pde_base: 0x1ff00_0000,
            total_fb_end: 0x2_0000_0000,
            vram_size: 0x1_df60_0000,
            nr_fb_regions: 1,
            pad: 0,
            fb_regions: [NovaCoreVgpuFbRegion::default(); MAX_FB_REGIONS],
        };
        info.fb_regions[0] = NovaCoreVgpuFbRegion {
            start: 0x0400_0000,
            end: 0x1_e360_0000,
        };
        assert_eq!(validate_static_info(&info), Ok(0x1_df60_0000));

        // Inverted region must fail.
        info.fb_regions[0] = NovaCoreVgpuFbRegion {
            start: 0x2000_0000,
            end: 0x1000_0000,
        };
        assert_eq!(validate_static_info(&info), Err(EINVAL));
    }
}
