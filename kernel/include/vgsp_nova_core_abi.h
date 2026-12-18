/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Clean-room C ABI contract between upstream Linux nova-core (1st-level PCI
 * and GSP-RM owner, drivers/gpu/nova-core/) and 2nd-level VFIO mediated vGPU
 * drivers such as vgsp.ko over the Linux auxiliary bus.
 *
 * Strictly firmware-version-independent per Documentation/gpu/nova/core/guidelines.rst:
 * no GSP-RM wire structure versions leak across this boundary.
 */
#ifndef _VGSP_NOVA_CORE_ABI_H_
#define _VGSP_NOVA_CORE_ABI_H_

#include <linux/types.h>
#ifdef __KERNEL__
#include <linux/auxiliary_bus.h>
#endif

#define VGSP_NOVA_CORE_ABI_VERSION	1u
#define VGSP_NOVA_CORE_MOD_NAME		"nova-core"
#define VGSP_NOVA_CORE_AUX_NAME		"vgsp"
#define VGSP_NOVA_CORE_MAX_FB_REGIONS	8u

/*
 * Architecture IDs matching upstream include/uapi/drm/nova_drm.h
 * (enum drm_nova_architecture).
 */
enum nova_core_vgpu_arch {
	NOVA_VGPU_ARCH_TURING		= 0x16,
	NOVA_VGPU_ARCH_AMPERE		= 0x17,
	NOVA_VGPU_ARCH_HOPPER		= 0x18,
	NOVA_VGPU_ARCH_ADA		= 0x19,
	NOVA_VGPU_ARCH_BLACKWELL_GB10X	= 0x1a,
	NOVA_VGPU_ARCH_BLACKWELL_GB20X	= 0x1b,
};

/*
 * Chipset IDs matching upstream include/uapi/drm/nova_drm.h
 * (enum drm_nova_chipid).
 */
enum nova_core_vgpu_chipid {
	NOVA_VGPU_CHIPID_TU102		= 0x162,
	NOVA_VGPU_CHIPID_TU104		= 0x164,
	NOVA_VGPU_CHIPID_TU106		= 0x166,
	NOVA_VGPU_CHIPID_TU117		= 0x167,
	NOVA_VGPU_CHIPID_TU116		= 0x168,
	NOVA_VGPU_CHIPID_GA100		= 0x170,
	NOVA_VGPU_CHIPID_GA102		= 0x172,
	NOVA_VGPU_CHIPID_GA103		= 0x173,
	NOVA_VGPU_CHIPID_GA104		= 0x174,
	NOVA_VGPU_CHIPID_GA106		= 0x176,
	NOVA_VGPU_CHIPID_GA107		= 0x177,
	NOVA_VGPU_CHIPID_GH100		= 0x180,
	NOVA_VGPU_CHIPID_AD102		= 0x192,
	NOVA_VGPU_CHIPID_AD103		= 0x193,
	NOVA_VGPU_CHIPID_AD104		= 0x194,
	NOVA_VGPU_CHIPID_AD106		= 0x196,
	NOVA_VGPU_CHIPID_AD107		= 0x197,
	NOVA_VGPU_CHIPID_GB100		= 0x1a0,
	NOVA_VGPU_CHIPID_GB102		= 0x1a2,
	NOVA_VGPU_CHIPID_GB202		= 0x1b2,
	NOVA_VGPU_CHIPID_GB203		= 0x1b3,
	NOVA_VGPU_CHIPID_GB205		= 0x1b5,
	NOVA_VGPU_CHIPID_GB206		= 0x1b6,
	NOVA_VGPU_CHIPID_GB207		= 0x1b7,
};

/**
 * struct nova_core_vgpu_spec - GPU silicon identity reported by nova-core.
 * @architecture: Architecture ID (enum nova_core_vgpu_arch).
 * @chipid: Chipset ID (enum nova_core_vgpu_chipid).
 * @rev_major: Major silicon revision from NV_PMC_BOOT_42.
 * @rev_minor: Minor silicon revision from NV_PMC_BOOT_42.
 * @sriov_total_vfs: Total SR-IOV VFs detected by VgpuManager (0 if none).
 * @vgpu_mode_enabled: Non-zero if FSP PRC vGPU mode was enabled at boot.
 * @bar1_size: Length of PCI VRAM aperture (BAR1), in bytes.
 */
struct nova_core_vgpu_spec {
	__u32 architecture;
	__u32 chipid;
	__u8 rev_major;
	__u8 rev_minor;
	__u16 sriov_total_vfs;
	__u32 vgpu_mode_enabled;
	__u64 bar1_size;
};

/**
 * struct nova_core_vgpu_fb_region - One usable physical FB (VRAM) range.
 * @start: Inclusive physical FB byte offset.
 * @end: Exclusive physical FB byte offset.
 */
struct nova_core_vgpu_fb_region {
	__u64 start;
	__u64 end;
};

/**
 * struct nova_core_vgpu_static_info - Firmware-independent GSP static info.
 * @gpu_name: NUL-terminated full GPU marketing name.
 * @gpu_short_name: NUL-terminated short GPU name.
 * @gpu_gid: 16-byte SHA-1 GPU identifier reported by GSP-RM.
 * @bar1_pde_base: Physical FB address of the BAR1 page directory base.
 * @total_fb_end: Exclusive end of the physical FB address space.
 * @vram_size: Total usable VRAM size in bytes across @fb_regions.
 * @nr_fb_regions: Number of valid entries in @fb_regions (<= 8).
 * @pad: Reserved alignment padding, must be zero.
 * @fb_regions: Usable FB ranges excluding GSP WPR2/carveout regions.
 */
struct nova_core_vgpu_static_info {
	__u8 gpu_name[64];
	__u8 gpu_short_name[64];
	__u8 gpu_gid[16];
	__u64 bar1_pde_base;
	__u64 total_fb_end;
	__u64 vram_size;
	__u32 nr_fb_regions;
	__u32 pad;
	struct nova_core_vgpu_fb_region fb_regions[VGSP_NOVA_CORE_MAX_FB_REGIONS];
};

/**
 * typedef nova_core_vgpu_event_fn - Async GSP event callback from nova-core.
 * @priv: Caller-supplied private context pointer.
 * @event_id: Firmware-independent event identifier.
 * @payload: Optional event payload bytes (read-only during callback).
 * @payload_len: Byte length of @payload.
 */
typedef void (*nova_core_vgpu_event_fn)(void *priv, __u32 event_id,
					const void *payload,
					__u32 payload_len);

#ifdef __KERNEL__
/**
 * struct nova_core_vgpu_ops - C operations table exposed by nova-core.
 * @abi_version: Must equal VGSP_NOVA_CORE_ABI_VERSION.
 * @get_spec: Query GPU chipset/arch/BAR1 metadata (required).
 * @get_static_info: Query GSP static info & usable FB regions (required).
 * @vram_alloc: Allocate a disjoint VRAM slice from nova-core GpuMm (optional).
 * @vram_free: Release a VRAM slice back to nova-core GpuMm (optional).
 * @gsp_rpc: Submit a serialized GSP-RM RPC over nova-core's Cmdq (optional).
 * @bar0_read32: Mediated 32-bit BAR0 register read (optional).
 * @bar0_write32: Mediated 32-bit BAR0 register write (optional).
 * @register_event_cb: Subscribe to async GSP notifications (optional).
 * @unregister_event_cb: Unsubscribe from async GSP notifications (optional).
 *
 * Locking & lifetime: ops remain valid for the entire probe..remove lifetime
 * of the owning auxiliary_device. Callers must not invoke ops after remove()
 * returns. Sleeping is permitted in get_spec, get_static_info, vram_alloc,
 * vram_free, and gsp_rpc.
 */
struct nova_core_vgpu_ops {
	__u32 abi_version;
	int (*get_spec)(struct auxiliary_device *adev,
			struct nova_core_vgpu_spec *out);
	int (*get_static_info)(struct auxiliary_device *adev,
			       struct nova_core_vgpu_static_info *out);
	int (*vram_alloc)(struct auxiliary_device *adev,
			  __u64 size, __u64 align, __u64 *fb_off_out);
	void (*vram_free)(struct auxiliary_device *adev,
			  __u64 fb_off, __u64 size);
	int (*gsp_rpc)(struct auxiliary_device *adev,
		       __u32 function,
		       const void *req, size_t req_len,
		       void *rsp, size_t *rsp_len);
	int (*bar0_read32)(struct auxiliary_device *adev,
			   __u32 offset, __u32 *val_out);
	int (*bar0_write32)(struct auxiliary_device *adev,
			    __u32 offset, __u32 val);
	int (*register_event_cb)(struct auxiliary_device *adev,
				 nova_core_vgpu_event_fn cb, void *priv);
	void (*unregister_event_cb)(struct auxiliary_device *adev, void *priv);
};

/**
 * struct nova_core_vgpu_auxdev - Auxiliary device created by nova-core.
 * @adev: Embedded Linux auxiliary_device ("nova-core.vgsp.<id>").
 * @ops: Pointer to nova-core's immutable C operations table.
 * @nova_priv: Opaque nova-core handle (e.g. pinned NovaCoreApi reference).
 */
struct nova_core_vgpu_auxdev {
	struct auxiliary_device adev;
	const struct nova_core_vgpu_ops *ops;
	void *nova_priv;
};

static inline struct nova_core_vgpu_auxdev *
to_nova_core_vgpu_auxdev(struct auxiliary_device *adev)
{
	return container_of(adev, struct nova_core_vgpu_auxdev, adev);
}
#endif /* __KERNEL__ */

#endif /* _VGSP_NOVA_CORE_ABI_H_ */
