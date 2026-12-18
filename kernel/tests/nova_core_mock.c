// SPDX-License-Identifier: GPL-2.0
/*
 * Test-only mock upstream nova-core auxiliary-bus provider (nova_core_mock.ko).
 *
 * Registers a real Linux auxiliary_device ("nova-core.vgsp.0") implementing
 * struct nova_core_vgpu_ops so vgsp.ko's 2nd-level auxiliary_driver
 * (kernel/vgsp_nova_core.c) can be live-tested on kernels without
 * CONFIG_NOVA_CORE without touching any physical GPU hardware.
 *
 * Built only via `make tests`; never shipped in vgsp.ko or DKMS packages.
 */

#define pr_fmt(fmt) "nova-core-mock: " fmt

#include <linux/auxiliary_bus.h>
#include <linux/errno.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/string.h>

#include "vgsp_nova_core_abi.h"

struct mock_nova_state {
	struct nova_core_vgpu_auxdev aux;
	u64 vram_cursor;
	u64 vram_end;
	u32 bar0_regs[64];
	u64 rpc_count;
};

static struct platform_device *mock_parent;
static struct mock_nova_state *mock_state;

static int mock_get_spec(struct auxiliary_device *adev,
			 struct nova_core_vgpu_spec *out)
{
	if (!out)
		return -EINVAL;
	memset(out, 0, sizeof(*out));
	out->architecture = NOVA_VGPU_ARCH_TURING;
	out->chipid = NOVA_VGPU_CHIPID_TU104;
	out->rev_major = 0xa;
	out->rev_minor = 0x1;
	out->sriov_total_vfs = 0;
	out->vgpu_mode_enabled = 0;
	out->bar1_size = 256ULL << 20;
	return 0;
}

static int mock_get_static_info(struct auxiliary_device *adev,
				struct nova_core_vgpu_static_info *out)
{
	if (!out)
		return -EINVAL;
	memset(out, 0, sizeof(*out));
	strscpy((char *)out->gpu_name, "NVIDIA GeForce RTX 2080 SUPER (mock)",
		sizeof(out->gpu_name));
	strscpy((char *)out->gpu_short_name, "TU104-mock",
		sizeof(out->gpu_short_name));
	out->gpu_gid[0] = 0xde;
	out->gpu_gid[1] = 0xad;
	out->gpu_gid[2] = 0xbe;
	out->gpu_gid[3] = 0xef;
	out->bar1_pde_base = 0x1ff000000ULL;
	out->total_fb_end = 0x200000000ULL;
	out->nr_fb_regions = 1;
	out->fb_regions[0].start = 0x04000000ULL;
	out->fb_regions[0].end = 0x1e3600000ULL;
	out->vram_size = out->fb_regions[0].end - out->fb_regions[0].start;
	return 0;
}

static int mock_vram_alloc(struct auxiliary_device *adev,
			   __u64 size, __u64 align, __u64 *fb_off_out)
{
	struct nova_core_vgpu_auxdev *nadev = to_nova_core_vgpu_auxdev(adev);
	struct mock_nova_state *st = nadev->nova_priv;
	u64 a = align ? align : 4096ULL;
	u64 off;

	if (!st || !size || !fb_off_out)
		return -EINVAL;
	off = ALIGN(st->vram_cursor, a);
	if (off + size > st->vram_end)
		return -ENOSPC;
	st->vram_cursor = off + size;
	*fb_off_out = off;
	return 0;
}

static void mock_vram_free(struct auxiliary_device *adev,
			   __u64 fb_off, __u64 size)
{
	(void)adev;
	(void)fb_off;
	(void)size;
}

static int mock_gsp_rpc(struct auxiliary_device *adev,
			__u32 function, const void *req, size_t req_len,
			void *rsp, size_t *rsp_len)
{
	struct nova_core_vgpu_auxdev *nadev = to_nova_core_vgpu_auxdev(adev);
	struct mock_nova_state *st = nadev->nova_priv;

	if (!st)
		return -ENODEV;
	st->rpc_count++;
	if (rsp && rsp_len && *rsp_len >= sizeof(__u32)) {
		*(__u32 *)rsp = function;
		*rsp_len = sizeof(__u32);
	}
	(void)req;
	(void)req_len;
	return 0;
}

static int mock_bar0_read32(struct auxiliary_device *adev,
			    __u32 offset, __u32 *val_out)
{
	struct nova_core_vgpu_auxdev *nadev = to_nova_core_vgpu_auxdev(adev);
	struct mock_nova_state *st = nadev->nova_priv;
	u32 idx = offset >> 2;

	if (!st || !val_out || idx >= ARRAY_SIZE(st->bar0_regs))
		return -EINVAL;
	*val_out = st->bar0_regs[idx];
	return 0;
}

static int mock_bar0_write32(struct auxiliary_device *adev,
			     __u32 offset, __u32 val)
{
	struct nova_core_vgpu_auxdev *nadev = to_nova_core_vgpu_auxdev(adev);
	struct mock_nova_state *st = nadev->nova_priv;
	u32 idx = offset >> 2;

	if (!st || idx >= ARRAY_SIZE(st->bar0_regs))
		return -EINVAL;
	st->bar0_regs[idx] = val;
	return 0;
}

static const struct nova_core_vgpu_ops mock_ops = {
	.abi_version = VGSP_NOVA_CORE_ABI_VERSION,
	.get_spec = mock_get_spec,
	.get_static_info = mock_get_static_info,
	.vram_alloc = mock_vram_alloc,
	.vram_free = mock_vram_free,
	.gsp_rpc = mock_gsp_rpc,
	.bar0_read32 = mock_bar0_read32,
	.bar0_write32 = mock_bar0_write32,
};

static void mock_aux_release(struct device *dev)
{
	struct auxiliary_device *adev = to_auxiliary_dev(dev);
	struct nova_core_vgpu_auxdev *nadev = to_nova_core_vgpu_auxdev(adev);
	struct mock_nova_state *st = container_of(nadev,
						  struct mock_nova_state, aux);

	kfree(st);
}

static int __init nova_core_mock_init(void)
{
	struct mock_nova_state *st;
	int ret;

	mock_parent = platform_device_register_simple("nova_core_mock_bus",
						      0, NULL, 0);
	if (IS_ERR(mock_parent)) {
		ret = PTR_ERR(mock_parent);
		mock_parent = NULL;
		return ret;
	}

	st = kzalloc(sizeof(*st), GFP_KERNEL);
	if (!st) {
		platform_device_unregister(mock_parent);
		mock_parent = NULL;
		return -ENOMEM;
	}

	st->vram_cursor = 0x04000000ULL;
	st->vram_end = 0x1e3600000ULL;
	st->aux.ops = &mock_ops;
	st->aux.nova_priv = st;
	st->aux.adev.name = VGSP_NOVA_CORE_AUX_NAME;
	st->aux.adev.id = 0;
	st->aux.adev.dev.parent = &mock_parent->dev;
	st->aux.adev.dev.release = mock_aux_release;

	ret = auxiliary_device_init(&st->aux.adev);
	if (ret) {
		kfree(st);
		platform_device_unregister(mock_parent);
		mock_parent = NULL;
		return ret;
	}

	ret = __auxiliary_device_add(&st->aux.adev, VGSP_NOVA_CORE_MOD_NAME);
	if (ret) {
		auxiliary_device_uninit(&st->aux.adev);
		platform_device_unregister(mock_parent);
		mock_parent = NULL;
		return ret;
	}

	mock_state = st;
	pr_info("registered mock auxiliary device %s.%s.0\n",
		VGSP_NOVA_CORE_MOD_NAME, VGSP_NOVA_CORE_AUX_NAME);
	return 0;
}

static void __exit nova_core_mock_exit(void)
{
	if (mock_state) {
		auxiliary_device_delete(&mock_state->aux.adev);
		auxiliary_device_uninit(&mock_state->aux.adev);
		mock_state = NULL;
	}
	if (mock_parent) {
		platform_device_unregister(mock_parent);
		mock_parent = NULL;
	}
	pr_info("unregistered mock auxiliary device\n");
}

module_init(nova_core_mock_init);
module_exit(nova_core_mock_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Open-IOV Contributors");
MODULE_DESCRIPTION("Test-only mock nova-core auxiliary-bus provider for vgsp");
