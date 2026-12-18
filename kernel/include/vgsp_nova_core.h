/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Internal vgsp.ko interface for consuming upstream Linux nova-core as a
 * 2nd-level auxiliary-bus client (no fork of nova-core).
 */
#ifndef _VGSP_NOVA_CORE_H_
#define _VGSP_NOVA_CORE_H_

#include <linux/types.h>
#include <linux/seq_file.h>
#include "nvidia-vgpu-vfio.h"
#include "vgsp_nova_core_abi.h"

struct pci_dev;

/**
 * enum vgsp_phys_backend_mode - Selected physical GPU provider policy.
 * @VGSP_BACKEND_MODE_AUTO: Attach to nova-core if bound; otherwise allow
 *                          standalone PCI backend when gsp_phys_gpu=1.
 * @VGSP_BACKEND_MODE_STANDALONE: Use built-in standalone PCI backend only.
 * @VGSP_BACKEND_MODE_NOVA_CORE: Require upstream nova-core auxiliary device
 *                               (refuse standalone PCI unbind/claim).
 */
enum vgsp_phys_backend_mode {
	VGSP_BACKEND_MODE_AUTO = 0,
	VGSP_BACKEND_MODE_STANDALONE = 1,
	VGSP_BACKEND_MODE_NOVA_CORE = 2,
};

#if IS_ENABLED(CONFIG_VFIO_VGSP_NOVA_CORE)

int vgsp_nova_core_init(void);
void vgsp_nova_core_exit(void);

enum vgsp_phys_backend_mode vgsp_nova_core_mode(void);
const char *vgsp_nova_core_mode_name(void);

bool vgsp_nova_core_is_bound(void);
bool vgsp_nova_core_is_bound_for(const struct pci_dev *pdev);
bool vgsp_nova_core_pdev_uses_nova(const struct pci_dev *pdev);
struct pci_dev *vgsp_nova_core_parent_pdev_get(void);
enum vgsp_gpu_arch vgsp_nova_core_arch(void);
enum vgsp_gpu_arch vgsp_nova_core_arch_from_spec(const struct nova_core_vgpu_spec *spec);

int vgsp_nova_core_get_spec(struct nova_core_vgpu_spec *out);
int vgsp_nova_core_get_static_info(struct nova_core_vgpu_static_info *out);
int vgsp_nova_core_vram_alloc(u64 size, u64 align, u64 *fb_off_out);
void vgsp_nova_core_vram_free(u64 fb_off, u64 size);
int vgsp_nova_core_gsp_rpc(u32 function, const void *req, size_t req_len,
			   void *rsp, size_t *rsp_len);
int vgsp_nova_core_bar0_read32(u32 offset, u32 *val_out);
int vgsp_nova_core_bar0_write32(u32 offset, u32 val);
int vgsp_nova_core_register_event_cb(nova_core_vgpu_event_fn cb, void *priv);
void vgsp_nova_core_unregister_event_cb(void *priv);
void vgsp_nova_core_state_show(struct seq_file *m);

#else /* !CONFIG_VFIO_VGSP_NOVA_CORE */

static inline int vgsp_nova_core_init(void)
{
	return 0;
}

static inline void vgsp_nova_core_exit(void)
{
}

static inline enum vgsp_phys_backend_mode vgsp_nova_core_mode(void)
{
	return VGSP_BACKEND_MODE_STANDALONE;
}

static inline const char *vgsp_nova_core_mode_name(void)
{
	return "standalone";
}

static inline bool vgsp_nova_core_is_bound(void)
{
	return false;
}

static inline bool vgsp_nova_core_is_bound_for(const struct pci_dev *pdev)
{
	return false;
}

static inline bool vgsp_nova_core_pdev_uses_nova(const struct pci_dev *pdev)
{
	return false;
}

static inline struct pci_dev *vgsp_nova_core_parent_pdev_get(void)
{
	return NULL;
}

static inline enum vgsp_gpu_arch vgsp_nova_core_arch(void)
{
	return VGSP_ARCH_TU104;
}

static inline enum vgsp_gpu_arch
vgsp_nova_core_arch_from_spec(const struct nova_core_vgpu_spec *spec)
{
	return VGSP_ARCH_TU104;
}

static inline int vgsp_nova_core_get_spec(struct nova_core_vgpu_spec *out)
{
	return -EOPNOTSUPP;
}

static inline int
vgsp_nova_core_get_static_info(struct nova_core_vgpu_static_info *out)
{
	return -EOPNOTSUPP;
}

static inline int vgsp_nova_core_vram_alloc(u64 size, u64 align,
					    u64 *fb_off_out)
{
	return -EOPNOTSUPP;
}

static inline void vgsp_nova_core_vram_free(u64 fb_off, u64 size)
{
}

static inline int vgsp_nova_core_gsp_rpc(u32 function, const void *req,
					 size_t req_len, void *rsp,
					 size_t *rsp_len)
{
	return -EOPNOTSUPP;
}

static inline int vgsp_nova_core_bar0_read32(u32 offset, u32 *val_out)
{
	return -EOPNOTSUPP;
}

static inline int vgsp_nova_core_bar0_write32(u32 offset, u32 val)
{
	return -EOPNOTSUPP;
}

static inline int vgsp_nova_core_register_event_cb(nova_core_vgpu_event_fn cb,
						   void *priv)
{
	return -EOPNOTSUPP;
}

static inline void vgsp_nova_core_unregister_event_cb(void *priv)
{
}

static inline void vgsp_nova_core_state_show(struct seq_file *m)
{
	seq_puts(m, "backend: mode=standalone active=standalone nova_core_compiled=0\n");
}

#endif /* CONFIG_VFIO_VGSP_NOVA_CORE */

#endif /* _VGSP_NOVA_CORE_H_ */
