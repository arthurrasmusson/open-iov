// SPDX-License-Identifier: GPL-2.0
/*
 * Upstream Linux nova-core 2nd-level auxiliary-bus client for vgsp.ko.
 *
 * When upstream nova-core owns the physical NVIDIA GPU (1st-level PCI driver
 * handling Falcon/FWSEC/SEC2/FSP boot, GSP-RM Cmdq, GpuMm buddy VRAM, and
 * interrupt tree), nova-core publishes an auxiliary device ("nova-core.vgsp")
 * exposing struct nova_core_vgpu_ops.  This file binds to that auxiliary
 * device as a cooperative 2nd-level user — never forking nova-core and never
 * unbinding it from the PCI device.
 *
 * On kernels without nova-core (e.g. Linux 6.6-7.3 LTS / DGX OS 7.0), mode
 * "auto" leaves the auxiliary driver idle and allows vgsp's built-in
 * standalone physical backend to operate unchanged.
 */

#define pr_fmt(fmt) "vgsp-nova: " fmt

#include <linux/auxiliary_bus.h>
#include <linux/device.h>
#include <linux/errno.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/pci.h>
#include <linux/seq_file.h>
#include <linux/string.h>

#include "gsp_phys_gpu.h"
#include "vgsp_nova_core.h"
#include "vgsp_rust_iso.h"

static char *vgsp_phys_backend_param = "auto";
module_param_named(vgsp_phys_backend, vgsp_phys_backend_param, charp, 0444);
MODULE_PARM_DESC(vgsp_phys_backend,
		 "Physical GPU provider policy: auto (default), standalone, or nova-core");

struct vgsp_nova_core_client {
	struct mutex lock; /* serializes auxdev bind/remove and ops calls */
	bool drv_registered;
	bool bound;
	struct auxiliary_device *adev;
	struct pci_dev *pdev;
	const struct nova_core_vgpu_ops *ops;
	struct nova_core_vgpu_spec spec;
	struct nova_core_vgpu_static_info static_info;
	enum vgsp_gpu_arch arch;
	u64 rpc_calls;
	u64 vram_allocs;
	u64 vram_frees;
};

static struct vgsp_nova_core_client nova_client = {
	.lock = __MUTEX_INITIALIZER(nova_client.lock),
	.arch = VGSP_ARCH_TU104,
};

enum vgsp_phys_backend_mode vgsp_nova_core_mode(void)
{
	if (!vgsp_phys_backend_param || !*vgsp_phys_backend_param)
		return VGSP_BACKEND_MODE_AUTO;
	if (strcmp(vgsp_phys_backend_param, "standalone") == 0)
		return VGSP_BACKEND_MODE_STANDALONE;
	if (strcmp(vgsp_phys_backend_param, "nova-core") == 0 ||
	    strcmp(vgsp_phys_backend_param, "nova_core") == 0)
		return VGSP_BACKEND_MODE_NOVA_CORE;
	return VGSP_BACKEND_MODE_AUTO;
}

const char *vgsp_nova_core_mode_name(void)
{
	switch (vgsp_nova_core_mode()) {
	case VGSP_BACKEND_MODE_STANDALONE:
		return "standalone";
	case VGSP_BACKEND_MODE_NOVA_CORE:
		return "nova-core";
	case VGSP_BACKEND_MODE_AUTO:
	default:
		return "auto";
	}
}

enum vgsp_gpu_arch
vgsp_nova_core_arch_from_spec(const struct nova_core_vgpu_spec *spec)
{
	if (!spec)
		return VGSP_ARCH_TU104;

	switch (spec->architecture) {
	case NOVA_VGPU_ARCH_TURING:
		return VGSP_ARCH_TU104;
	case NOVA_VGPU_ARCH_AMPERE:
		return VGSP_ARCH_GA102;
	case NOVA_VGPU_ARCH_BLACKWELL_GB20X:
		return VGSP_ARCH_GB202;
	case NOVA_VGPU_ARCH_BLACKWELL_GB10X:
		return VGSP_ARCH_GB10B;
	default:
		break;
	}

	switch (spec->chipid) {
	case NOVA_VGPU_CHIPID_GA100:
	case NOVA_VGPU_CHIPID_GA102:
	case NOVA_VGPU_CHIPID_GA103:
	case NOVA_VGPU_CHIPID_GA104:
	case NOVA_VGPU_CHIPID_GA106:
	case NOVA_VGPU_CHIPID_GA107:
		return VGSP_ARCH_GA102;
	case NOVA_VGPU_CHIPID_GB202:
	case NOVA_VGPU_CHIPID_GB203:
	case NOVA_VGPU_CHIPID_GB205:
	case NOVA_VGPU_CHIPID_GB206:
	case NOVA_VGPU_CHIPID_GB207:
		return VGSP_ARCH_GB202;
	case NOVA_VGPU_CHIPID_GB100:
	case NOVA_VGPU_CHIPID_GB102:
		return VGSP_ARCH_GB10B;
	default:
		return VGSP_ARCH_TU104;
	}
}

bool vgsp_nova_core_pdev_uses_nova(const struct pci_dev *pdev)
{
	struct device_driver *drv;

	if (!pdev)
		return false;
	drv = READ_ONCE(pdev->dev.driver);
	if (!drv || !drv->name)
		return false;
	return strcmp(drv->name, VGSP_NOVA_CORE_MOD_NAME) == 0 ||
	       strcmp(drv->name, "nova_core") == 0;
}

bool vgsp_nova_core_is_bound(void)
{
	bool bound;

	mutex_lock(&nova_client.lock);
	bound = nova_client.bound;
	mutex_unlock(&nova_client.lock);
	return bound;
}

bool vgsp_nova_core_is_bound_for(const struct pci_dev *pdev)
{
	bool match;

	if (!pdev)
		return false;
	mutex_lock(&nova_client.lock);
	match = nova_client.bound && nova_client.pdev == pdev;
	mutex_unlock(&nova_client.lock);
	return match;
}

struct pci_dev *vgsp_nova_core_parent_pdev_get(void)
{
	struct pci_dev *pdev = NULL;

	mutex_lock(&nova_client.lock);
	if (nova_client.bound && nova_client.pdev)
		pdev = pci_dev_get(nova_client.pdev);
	mutex_unlock(&nova_client.lock);
	return pdev;
}

enum vgsp_gpu_arch vgsp_nova_core_arch(void)
{
	enum vgsp_gpu_arch arch;

	mutex_lock(&nova_client.lock);
	arch = nova_client.bound ? nova_client.arch : VGSP_ARCH_TU104;
	mutex_unlock(&nova_client.lock);
	return arch;
}

int vgsp_nova_core_get_spec(struct nova_core_vgpu_spec *out)
{
	int ret = -ENODEV;

	if (!out)
		return -EINVAL;
	mutex_lock(&nova_client.lock);
	if (nova_client.bound) {
		*out = nova_client.spec;
		ret = 0;
	}
	mutex_unlock(&nova_client.lock);
	return ret;
}

int vgsp_nova_core_get_static_info(struct nova_core_vgpu_static_info *out)
{
	int ret = -ENODEV;

	if (!out)
		return -EINVAL;
	mutex_lock(&nova_client.lock);
	if (nova_client.bound) {
		*out = nova_client.static_info;
		ret = 0;
	}
	mutex_unlock(&nova_client.lock);
	return ret;
}

int vgsp_nova_core_vram_alloc(u64 size, u64 align, u64 *fb_off_out)
{
	int ret = -ENODEV;

	if (!size || !fb_off_out)
		return -EINVAL;
	mutex_lock(&nova_client.lock);
	if (nova_client.bound && nova_client.ops) {
		if (!nova_client.ops->vram_alloc) {
			ret = -EOPNOTSUPP;
		} else {
			ret = nova_client.ops->vram_alloc(nova_client.adev,
							  size, align,
							  fb_off_out);
			if (!ret)
				nova_client.vram_allocs++;
		}
	}
	mutex_unlock(&nova_client.lock);
	return ret;
}

void vgsp_nova_core_vram_free(u64 fb_off, u64 size)
{
	if (!size)
		return;
	mutex_lock(&nova_client.lock);
	if (nova_client.bound && nova_client.ops && nova_client.ops->vram_free) {
		nova_client.ops->vram_free(nova_client.adev, fb_off, size);
		nova_client.vram_frees++;
	}
	mutex_unlock(&nova_client.lock);
}

int vgsp_nova_core_gsp_rpc(u32 function, const void *req, size_t req_len,
			   void *rsp, size_t *rsp_len)
{
	int ret = -ENODEV;

	mutex_lock(&nova_client.lock);
	if (nova_client.bound && nova_client.ops) {
		if (!nova_client.ops->gsp_rpc) {
			ret = -EOPNOTSUPP;
		} else {
			ret = nova_client.ops->gsp_rpc(nova_client.adev,
						       function, req, req_len,
						       rsp, rsp_len);
			if (!ret)
				nova_client.rpc_calls++;
		}
	}
	mutex_unlock(&nova_client.lock);
	return ret;
}

int vgsp_nova_core_bar0_read32(u32 offset, u32 *val_out)
{
	int ret = -ENODEV;

	if (!val_out)
		return -EINVAL;
	mutex_lock(&nova_client.lock);
	if (nova_client.bound && nova_client.ops) {
		if (!nova_client.ops->bar0_read32)
			ret = -EOPNOTSUPP;
		else
			ret = nova_client.ops->bar0_read32(nova_client.adev,
							   offset, val_out);
	}
	mutex_unlock(&nova_client.lock);
	return ret;
}

int vgsp_nova_core_bar0_write32(u32 offset, u32 val)
{
	int ret = -ENODEV;

	mutex_lock(&nova_client.lock);
	if (nova_client.bound && nova_client.ops) {
		if (!nova_client.ops->bar0_write32)
			ret = -EOPNOTSUPP;
		else
			ret = nova_client.ops->bar0_write32(nova_client.adev,
							    offset, val);
	}
	mutex_unlock(&nova_client.lock);
	return ret;
}

int vgsp_nova_core_register_event_cb(nova_core_vgpu_event_fn cb, void *priv)
{
	int ret = -ENODEV;

	if (!cb)
		return -EINVAL;
	mutex_lock(&nova_client.lock);
	if (nova_client.bound && nova_client.ops) {
		const struct nova_core_vgpu_ops *ops = nova_client.ops;

		if (!ops->register_event_cb)
			ret = -EOPNOTSUPP;
		else
			ret = ops->register_event_cb(nova_client.adev, cb,
						     priv);
	}
	mutex_unlock(&nova_client.lock);
	return ret;
}

void vgsp_nova_core_unregister_event_cb(void *priv)
{
	mutex_lock(&nova_client.lock);
	if (nova_client.bound && nova_client.ops &&
	    nova_client.ops->unregister_event_cb)
		nova_client.ops->unregister_event_cb(nova_client.adev, priv);
	mutex_unlock(&nova_client.lock);
}

void vgsp_nova_core_state_show(struct seq_file *m)
{
	mutex_lock(&nova_client.lock);
	if (nova_client.bound) {
		seq_printf(m,
			   "backend: mode=%s active=nova-core nova_core_bound=1 abi=%u rust_iso=%u chipid=0x%x arch=%s vram_mb=%llu bar1_mb=%llu rpcs=%llu vram_alloc=%llu/%llu\n",
			   vgsp_nova_core_mode_name(),
			   nova_client.ops->abi_version,
			   vgsp_rust_iso_enabled() ? 1u : 0u,
			   nova_client.spec.chipid,
			   vgsp_arch_name(nova_client.arch),
			   (unsigned long long)(nova_client.static_info.vram_size >> 20),
			   (unsigned long long)(nova_client.spec.bar1_size >> 20),
			   (unsigned long long)nova_client.rpc_calls,
			   (unsigned long long)nova_client.vram_allocs,
			   (unsigned long long)nova_client.vram_frees);
	} else {
		seq_printf(m,
			   "backend: mode=%s active=%s nova_core_bound=0 drv_registered=%u abi=%u rust_iso=%u\n",
			   vgsp_nova_core_mode_name(),
			   gsp_phys_gpu_claimed() ? "standalone" : "none",
			   nova_client.drv_registered ? 1u : 0u,
			   VGSP_NOVA_CORE_ABI_VERSION,
			   vgsp_rust_iso_enabled() ? 1u : 0u);
	}
	mutex_unlock(&nova_client.lock);
}

static int vgsp_nova_core_probe(struct auxiliary_device *adev,
				const struct auxiliary_device_id *id)
{
	struct nova_core_vgpu_auxdev *nadev = to_nova_core_vgpu_auxdev(adev);
	const struct nova_core_vgpu_ops *ops = nadev->ops;
	struct nova_core_vgpu_spec spec;
	struct nova_core_vgpu_static_info info;
	struct pci_dev *pdev = NULL;
	int ret;

	if (!ops || ops->abi_version != VGSP_NOVA_CORE_ABI_VERSION) {
		dev_err(&adev->dev,
			"incompatible nova-core vGPU ABI (got %u, expected %u)\n",
			ops ? ops->abi_version : 0u,
			VGSP_NOVA_CORE_ABI_VERSION);
		return -EINVAL;
	}
	if (!ops->get_spec || !ops->get_static_info) {
		dev_err(&adev->dev,
			"nova-core vGPU ops missing required get_spec/get_static_info\n");
		return -EINVAL;
	}

	if (adev->dev.parent && dev_is_pci(adev->dev.parent)) {
		pdev = to_pci_dev(adev->dev.parent);
		if (!gsp_phys_bdf_matches(pdev)) {
			dev_info(&adev->dev,
				 "skipping %s (does not match gsp_phys_bdf=%s)\n",
				 pci_name(pdev), gsp_phys_bdf_filter());
			return -ENODEV;
		}
	}

	memset(&spec, 0, sizeof(spec));
	memset(&info, 0, sizeof(info));

	ret = ops->get_spec(adev, &spec);
	if (ret) {
		dev_err(&adev->dev, "nova-core get_spec failed: %d\n", ret);
		return ret;
	}
	ret = ops->get_static_info(adev, &info);
	if (ret) {
		dev_err(&adev->dev, "nova-core get_static_info failed: %d\n",
			ret);
		return ret;
	}
	if (vgsp_iso_nova_validate_spec(ops->abi_version, &spec, NULL)) {
		dev_err(&adev->dev,
			"nova-core spec rejected by isolation validator (arch=0x%x chipid=0x%x)\n",
			spec.architecture, spec.chipid);
		return -EINVAL;
	}
	if (vgsp_iso_nova_validate_static_info(&info, NULL)) {
		dev_err(&adev->dev,
			"nova-core static_info FB regions rejected by isolation validator\n");
		return -EINVAL;
	}
	if (info.nr_fb_regions > VGSP_NOVA_CORE_MAX_FB_REGIONS)
		info.nr_fb_regions = VGSP_NOVA_CORE_MAX_FB_REGIONS;
	info.gpu_name[sizeof(info.gpu_name) - 1] = '\0';
	info.gpu_short_name[sizeof(info.gpu_short_name) - 1] = '\0';

	mutex_lock(&nova_client.lock);
	if (nova_client.bound) {
		mutex_unlock(&nova_client.lock);
		dev_warn(&adev->dev,
			 "vgsp already bound to a nova-core device; ignoring %s\n",
			 dev_name(&adev->dev));
		return -EBUSY;
	}
	nova_client.adev = adev;
	nova_client.pdev = pdev ? pci_dev_get(pdev) : NULL;
	nova_client.ops = ops;
	nova_client.spec = spec;
	nova_client.static_info = info;
	nova_client.arch = vgsp_nova_core_arch_from_spec(&spec);
	nova_client.rpc_calls = 0;
	nova_client.vram_allocs = 0;
	nova_client.vram_frees = 0;
	nova_client.bound = true;
	mutex_unlock(&nova_client.lock);

	dev_info(&adev->dev,
		 "attached to upstream nova-core (%s, chipid=0x%x arch=%s vram=%llu MiB bar1=%llu MiB sriov_vfs=%u)\n",
		 info.gpu_name[0] ? (const char *)info.gpu_name : "NVIDIA GPU",
		 spec.chipid, vgsp_arch_name(nova_client.arch),
		 (unsigned long long)(info.vram_size >> 20),
		 (unsigned long long)(spec.bar1_size >> 20),
		 spec.sriov_total_vfs);
	return 0;
}

static void vgsp_nova_core_remove(struct auxiliary_device *adev)
{
	struct pci_dev *old_pdev = NULL;

	mutex_lock(&nova_client.lock);
	if (nova_client.bound && nova_client.adev == adev) {
		old_pdev = nova_client.pdev;
		nova_client.bound = false;
		nova_client.adev = NULL;
		nova_client.pdev = NULL;
		nova_client.ops = NULL;
		memset(&nova_client.spec, 0, sizeof(nova_client.spec));
		memset(&nova_client.static_info, 0,
		       sizeof(nova_client.static_info));
	}
	mutex_unlock(&nova_client.lock);

	if (old_pdev)
		pci_dev_put(old_pdev);

	dev_info(&adev->dev, "detached from upstream nova-core\n");
}

static const struct auxiliary_device_id vgsp_nova_core_id_table[] = {
	{ .name = VGSP_NOVA_CORE_MOD_NAME "." VGSP_NOVA_CORE_AUX_NAME },
	{ .name = "nova_core." VGSP_NOVA_CORE_AUX_NAME },
	{ }
};
MODULE_DEVICE_TABLE(auxiliary, vgsp_nova_core_id_table);

static struct auxiliary_driver vgsp_nova_core_driver = {
	.name = "vgsp-nova-core",
	.probe = vgsp_nova_core_probe,
	.remove = vgsp_nova_core_remove,
	.id_table = vgsp_nova_core_id_table,
};

int vgsp_nova_core_init(void)
{
	enum vgsp_phys_backend_mode mode = vgsp_nova_core_mode();
	int ret;

	if (mode == VGSP_BACKEND_MODE_STANDALONE) {
		pr_info("vgsp_phys_backend=standalone: skipping nova-core auxiliary driver\n");
		return 0;
	}

	ret = auxiliary_driver_register(&vgsp_nova_core_driver);
	if (ret) {
		pr_err("failed to register nova-core auxiliary driver: %d\n",
		       ret);
		return ret;
	}

	mutex_lock(&nova_client.lock);
	nova_client.drv_registered = true;
	mutex_unlock(&nova_client.lock);

	pr_info("registered auxiliary driver '%s.%s' (mode=%s, bound=%u)\n",
		VGSP_NOVA_CORE_MOD_NAME, VGSP_NOVA_CORE_AUX_NAME,
		vgsp_nova_core_mode_name(),
		vgsp_nova_core_is_bound() ? 1u : 0u);
	return 0;
}

void vgsp_nova_core_exit(void)
{
	bool registered;

	mutex_lock(&nova_client.lock);
	registered = nova_client.drv_registered;
	nova_client.drv_registered = false;
	mutex_unlock(&nova_client.lock);

	if (registered)
		auxiliary_driver_unregister(&vgsp_nova_core_driver);
}
