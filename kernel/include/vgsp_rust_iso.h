/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Opt-in C <-> #![no_std] Rust isolation-core FFI boundary for vgsp.ko.
 *
 * When CONFIG_VFIO_VGSP_RUST (VGSP_RUST=1) is enabled, untrusted-guest RPC
 * envelope checks, GMMU VER2/VER3 PTE validation, disjoint VRAM interval
 * allocation, and nova-core ABI validation call directly into the compiled
 * Rust object (kernel/rust/src/).  When disabled (default VGSP_RUST=0 for
 * gcc-only LTS DKMS builds), identical inline C helpers provide zero-overhead
 * fallback.
 */
#ifndef _VGSP_RUST_ISO_H_
#define _VGSP_RUST_ISO_H_

#include <linux/errno.h>
#include <linux/types.h>
#include "vgsp_nova_core_abi.h"

#define VGSP_ISO_VRAM_MAX_TENANTS	32u

struct vgsp_iso_vram_slice {
	u64 owner_id;
	u64 base;
	u64 size;
	bool active;
};

struct vgsp_iso_vram_pool {
	u64 pool_base;
	u64 pool_size;
	struct vgsp_iso_vram_slice slices[VGSP_ISO_VRAM_MAX_TENANTS];
};

#if IS_ENABLED(CONFIG_VFIO_VGSP_RUST)

int vgsp_rs_rpc_validate_ctrl(u32 msg_len, u32 hdr_len, u32 params_size,
			      u32 max_payload, u32 *out_payload_len);
int vgsp_rs_gmmu_validate_pte(bool is_ver3, u64 pte, u64 slice_base,
			      u64 slice_size, u64 sys_limit,
			      u64 *out_pa, u32 *out_ap);
int vgsp_rs_vram_init(struct vgsp_iso_vram_pool *pool,
		      u64 pool_base, u64 pool_size);
int vgsp_rs_vram_alloc(struct vgsp_iso_vram_pool *pool, u64 owner_id,
		       u64 size, u64 align, u64 *out_base);
int vgsp_rs_vram_free(struct vgsp_iso_vram_pool *pool, u64 owner_id);
int vgsp_rs_vram_check_disjoint(const struct vgsp_iso_vram_pool *pool);
int vgsp_rs_nova_validate_spec(u32 abi_version,
			       const struct nova_core_vgpu_spec *spec,
			       u32 *out_arch);
int vgsp_rs_nova_validate_static_info(const struct nova_core_vgpu_static_info *info,
				      u64 *out_sum_bytes);

static inline bool vgsp_rust_iso_enabled(void)
{
	return true;
}

static inline int vgsp_iso_rpc_validate_ctrl(u32 msg_len, u32 hdr_len,
					     u32 params_size, u32 max_payload,
					     u32 *out_payload_len)
{
	return vgsp_rs_rpc_validate_ctrl(msg_len, hdr_len, params_size,
					 max_payload, out_payload_len);
}

static inline int vgsp_iso_nova_validate_spec(u32 abi_version,
					      const struct nova_core_vgpu_spec *spec,
					      u32 *out_arch)
{
	return vgsp_rs_nova_validate_spec(abi_version, spec, out_arch);
}

static inline int
vgsp_iso_nova_validate_static_info(const struct nova_core_vgpu_static_info *info,
				   u64 *out_sum_bytes)
{
	return vgsp_rs_nova_validate_static_info(info, out_sum_bytes);
}

#else /* !CONFIG_VFIO_VGSP_RUST */

static inline bool vgsp_rust_iso_enabled(void)
{
	return false;
}

static inline int vgsp_iso_rpc_validate_ctrl(u32 msg_len, u32 hdr_len,
					     u32 params_size, u32 max_payload,
					     u32 *out_payload_len)
{
	u32 cap = (!max_payload || max_payload > (1024u * 1024u)) ?
		  (1024u * 1024u) : max_payload;

	if (hdr_len != 24u && hdr_len != 40u)
		return -EINVAL;
	if (msg_len < hdr_len || params_size > (msg_len - hdr_len) ||
	    params_size > cap)
		return -EINVAL;
	if (out_payload_len)
		*out_payload_len = params_size;
	return 0;
}

static inline int vgsp_iso_nova_validate_spec(u32 abi_version,
					      const struct nova_core_vgpu_spec *spec,
					      u32 *out_arch)
{
	u32 arch;

	if (!spec || abi_version != VGSP_NOVA_CORE_ABI_VERSION)
		return -EINVAL;
	switch (spec->architecture) {
	case NOVA_VGPU_ARCH_TURING:
		arch = 0u;
		break;
	case NOVA_VGPU_ARCH_AMPERE:
		arch = 1u;
		break;
	case NOVA_VGPU_ARCH_BLACKWELL_GB10X:
		arch = 2u;
		break;
	case NOVA_VGPU_ARCH_BLACKWELL_GB20X:
		arch = 3u;
		break;
	default:
		return -EINVAL;
	}
	if (out_arch)
		*out_arch = arch;
	return 0;
}

static inline int
vgsp_iso_nova_validate_static_info(const struct nova_core_vgpu_static_info *info,
				   u64 *out_sum_bytes)
{
	u64 sum = 0;
	u32 i;

	if (!info || info->nr_fb_regions > VGSP_NOVA_CORE_MAX_FB_REGIONS)
		return -EINVAL;
	for (i = 0; i < info->nr_fb_regions; i++) {
		u64 start = info->fb_regions[i].start;
		u64 end = info->fb_regions[i].end;
		u64 len;

		if (end < start)
			return -EINVAL;
		if (info->total_fb_end && end > info->total_fb_end)
			return -EINVAL;
		len = end - start;
		if (sum + len < sum)
			return -EINVAL;
		sum += len;
	}
	if (out_sum_bytes)
		*out_sum_bytes = sum;
	return 0;
}

#endif /* CONFIG_VFIO_VGSP_RUST */

#endif /* _VGSP_RUST_ISO_H_ */
